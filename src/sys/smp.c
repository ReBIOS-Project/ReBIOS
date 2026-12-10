// SPDX-License-Identifier: GPL-2.0-only
//
// This file is part of ReBIOS.
// Copyright (C) 2026 Mintsuki and contributors
//
// ReBIOS is free software: you can redistribute it and/or modify it under the
// terms of the GNU General Public License version 2 as published by the Free
// Software Foundation.
//
// ReBIOS is distributed in the hope that it will be useful, but WITHOUT ANY
// WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
// FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
// details.
//
// You should have received a copy of the GNU General Public License along with
// ReBIOS. If not, see <https://www.gnu.org/licenses/>.

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <efi.h>
#include <uacpi/acpi.h>
#include <uacpi/status.h>
#include <uacpi/tables.h>
#include <sys/smp.h>
#include <core.h>
#include <handoff.h>
#include <hw/acpi.h>
#include <hw/lapic.h>
#include <hw/lapic_legacy.h>
#include <lib/heap.h>
#include <lib/log.h>
#include <lib/time.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/cpu.h>
#include <sys/mm.h>
#include <sys/simd.h>
#include <sys/x86.h>
#include <virt/cpuid.h>
#include <virt/gpt.h>
#include <virt/mwait.h>
#include <virt/nsvm.h>
#include <virt/nvmx.h>
#include <virt/pci_virt.h>
#include <virt/pmu.h>
#include <virt/sleep.h>
#include <virt/vcpu.h>
#include <virt/vga.h>
#include <virt/virt.h>
#include <virt/vlapic.h>

// How long each processor gets to start.
#define AP_START_TIMEOUT_NS ((uint64_t)1000000000)
// How long one may take to get ready once started.
#define AP_READY_TIMEOUT_NS ((uint64_t)1000000000)
#define INIT_DELAY_US 10000
#define SIPI_DELAY_US 200

extern const uint8_t ap_boot_start[];
extern const uint8_t ap_boot_gdt[];
extern const uint8_t ap_boot_gdtr[];
extern const uint8_t ap_boot_pm32[];
extern const uint8_t ap_boot_pm32_ptr[];
extern const uint8_t ap_boot_lm64[];
extern const uint8_t ap_boot_lm64_ptr[];
extern const uint8_t ap_boot_params[];
extern const uint8_t ap_boot_end[];

// The layouts ap_boot.S expects.
struct ap_boot_params {
    uint64_t cr3;
    uint64_t cr4;
    uint64_t efer;
    uint64_t table;
    uint32_t count;
    uint32_t reserved;
    uint64_t stack_offset;
    uint64_t entry;
};
_Static_assert(
    sizeof(struct ap_boot_params) == 56, "The PARAM_SIZE of ap_boot.S, 56, is out of date."
);

struct ap_boot_entry {
    uint32_t apic_id;
    // IA32_MISC_ENABLE's bits that the start-up code clears, as the firmware
    // set them, bit 34 as bit 2.
    uint32_t misc_enable;
    uint64_t cpu;
};
_Static_assert(
    offsetof(struct ap_boot_entry, misc_enable) == 4,
    "The ENTRY_MISC_ENABLE of ap_boot.S, 4, is out of date."
);
_Static_assert(
    sizeof(struct ap_boot_entry) == 16, "The ENTRY_SIZE of ap_boot.S, 16, is out of date."
);

static struct cpu **cpus;
static size_t cpu_count;
static _Atomic(uint32_t) aps_started;
// Whether an APIC ID reaches Fh, which local APICs that match four bits of
// APIC IDs take for a broadcast.
static bool long_ids;
// The other processors' entries in the start trampoline's table.
static struct ap_boot_entry *ap_table;

size_t smp_cpu_count(void) {
    return cpu_count;
}

uint64_t smp_misc_enable_firmware(const struct cpu *cpu) {
    uint32_t bits = ap_table[cpu->index - 1].misc_enable;
    return (bits & MISC_ENABLE_LIMIT_CPUID)
         | (uint64_t)(bits & (uint32_t)(MISC_ENABLE_XD_DISABLE >> 32)) << 32;
}

struct cpu *smp_cpu(size_t index) {
    return index < cpu_count ? cpus[index] : NULL;
}

struct cpu *smp_cpu_by_apic_id(uint32_t apic_id) {
    for (size_t i = 0; i < cpu_count; i++) {
        if (cpus[i]->apic_id == apic_id) {
            return cpus[i];
        }
    }
    return NULL;
}

bool smp_long_apic_ids(void) {
    return long_ids;
}

static void ap_main(struct cpu *cpu) {
    cpu_tables_load(cpu, virt_vmx);
    // Before the boot processor starts the next processor, whose INIT and
    // SIPIs this one takes too while it matches four bits of APIC IDs.
    if (long_ids) {
        lapic_host_long_ids();
    }
    atomic_store_explicit(&cpu->online, true, memory_order_release);
    atomic_fetch_add_explicit(&aps_started, 1, memory_order_release);

    lapic_legacy_init();
    lapic_host_init(VLAPIC_SPURIOUS_VECTOR, VLAPIC_TIMER_VECTOR);
    virt_cpu_init();
    simd_cpu_init(cpu);
    cpuid_cpu_init(cpu);
    gpt_cpu_init();
    mwait_cpu_init(cpu);
    nvmx_cpu_init(cpu);
    nsvm_cpu_init(cpu);
    vlapic_cpu_init(cpu);
    pci_virt_cpu_init(cpu);
    pmu_cpu_init(cpu);
    vga_cpu_init();
    struct vcpu *v = vcpu_create(cpu);
    atomic_store_explicit(&cpu->ready, true, memory_order_release);
    vcpu_wait_for_sipi(v);
    vcpu_run(v);
}

// Whether INIT and SIPI can reach the APIC ID alone, sent once
// lapic_host_init() has the local APIC in the mode lapic_host_choose() chose:
// xAPIC mode broadcasts to ID FFh and cannot name IDs above it, x2APIC mode
// broadcasts to FFFFFFFFh, so an entry with such an ID would reset every
// processor. Linux 7.3.8 ignores them too (acpi_parse_lapic(),
// acpi_parse_x2apic(), apic_id_valid()).
static bool reachable(uint32_t id) {
    return lapic_host_x2apic() ? id != UINT32_MAX : id < 0xff;
}

static void add_id(uint32_t *ids, size_t *count, uint32_t id) {
    if (!reachable(id)) {
        printf("Not starting the processor with APIC ID %#x, which no IPI can name alone\n", id);
        return;
    }
    for (size_t i = 0; i < *count; i++) {
        if (ids[i] == id) {
            return;
        }
    }
    ids[(*count)++] = id;
}

// The APIC IDs of the enabled processors the MADT lists, but the calling one.
static uint32_t madt_aps(uint32_t **ids_out) {
    *ids_out = NULL;
    struct uacpi_table table;
    if (!acpi_tables_ready()
     || uacpi_table_find_by_signature(ACPI_MADT_SIGNATURE, &table) != UACPI_STATUS_OK) {
        printf("No MADT, so no other processors\n");
        return 0;
    }
    const uint8_t *madt = table.ptr;
    size_t length = table.hdr->length;
    uint32_t self = lapic_cpu_apic_id();

    // At most one processor per entry.
    uint32_t *ids = kmalloc(length / sizeof(struct acpi_entry_hdr) * sizeof(uint32_t));
    size_t count = 0;
    size_t offset = sizeof(struct acpi_madt);
    const struct acpi_entry_hdr *hdr;
    while ((hdr = acpi_madt_next(madt, length, &offset)) != NULL) {
        uint32_t id;
        uint32_t uid;
        uint32_t flags;
        if (acpi_madt_processor(hdr, &id, &uid, &flags) && (flags & ACPI_PIC_ENABLED) != 0
         && id != self) {
            add_id(ids, &count, id);
        }
    }
    uacpi_table_unref(&table);
    *ids_out = ids;
    return count;
}

static void patch32(uint8_t *page, const uint8_t *field, uint64_t value) {
    write_le32(page + (field - ap_boot_start), (uint32_t)value);
}

void smp_boot_page_find(void) {
    if (core_handoff->ap_boot != 0) {
        return;
    }
    // The first such page in the map's order, as Linux takes the start of the
    // first boot services region below 1 MiB, but never page 0, the null
    // pointer to the hypervisor; nothing with the runtime attribute, which the
    // firmware still owns.
    for (size_t i = 0; ; i++) {
        const struct efi_memory_descriptor *d = handoff_efi_desc(core_handoff, i);
        if (d == NULL) {
            break;
        }
        uint64_t end;
        bool boot_services = d->type == EFI_BOOT_SERVICES_CODE
                          || d->type == EFI_BOOT_SERVICES_DATA;
        if (!boot_services || (d->attribute & EFI_MEMORY_RUNTIME) != 0
         || !handoff_efi_desc_end(d, &end)) {
            continue;
        }
        uint64_t page = d->physical_start > PAGE_SIZE ? page_up(d->physical_start) : PAGE_SIZE;
        if (page + PAGE_SIZE <= end && page + PAGE_SIZE <= ONE_MIB) {
            core_handoff->ap_boot = page;
            printf(
                "The page at %#llx, below 1 MiB, which boot services used, takes the start "
                "trampoline\n",
                (unsigned long long)page
            );
            return;
        }
    }
    printf(
        "No page below 1 MiB takes the start trampoline, so the other processors do not start, "
        "and the guest gets no S3\n"
    );
}

void smp_init(void) {
    struct cpu *bsp = this_cpu();
    bsp->apic_id = lapic_cpu_apic_id();
    atomic_store_explicit(&bsp->online, true, memory_order_release);

    uint32_t *ids;
    size_t count = madt_aps(&ids);
    if (count != 0 && core_handoff->ap_boot == 0) {
        printf("Not starting the %zu other processors without a page below 1 MiB\n", count);
        count = 0;
    }
    cpus = kmalloc((count + 1) * sizeof(struct cpu *));
    cpus[0] = bsp;
    long_ids = bsp->apic_id >= 0xf;
    for (size_t i = 0; i < count; i++) {
        cpus[i + 1] = cpu_area_alloc(i + 1, ids[i], false);
        long_ids = long_ids || ids[i] >= 0xf;
    }
    kfree(ids);
    cpu_count = count + 1;
    if (long_ids) {
        lapic_host_long_ids();
    }
}

// Puts the start trampoline in its page for the count processors of table,
// each of which starts entry with its table entry's pointer as the argument,
// on a stack that ends stack_offset past that pointer; returns the page.
static uintptr_t trampoline_install(
    const struct ap_boot_entry *table,
    size_t count,
    uint64_t stack_offset,
    uintptr_t entry
) {
    uintptr_t page = core_handoff->ap_boot;
    uint8_t *code = (uint8_t *)page;
    memcpy(code, ap_boot_start, ap_boot_end - ap_boot_start);
    patch32(code, ap_boot_gdtr + 2, page + (ap_boot_gdt - ap_boot_start));
    patch32(code, ap_boot_pm32_ptr, page + (ap_boot_pm32 - ap_boot_start));
    patch32(code, ap_boot_lm64_ptr, page + (ap_boot_lm64 - ap_boot_start));
    struct ap_boot_params params = {
        .cr3 = read_cr3(),
        .cr4 = CR4_PAE | (read_cr4() & CR4_LA57),
        .efer = rdmsr(MSR_EFER) & (EFER_LME | EFER_NXE),
        .table = (uint64_t)(uintptr_t)table,
        .count = (uint32_t)count,
        .stack_offset = stack_offset,
        .entry = entry
    };
    memcpy(code + (ap_boot_params - ap_boot_start), &params, sizeof(struct ap_boot_params));
    atomic_thread_fence(memory_order_seq_cst);
    return page;
}

// One at a time, each with INIT and SIPIs of its own (SDM 325462-093 Vol. 3A,
// 11.4.4.1): only the processors the MADT gives as enabled, as firmware marks
// disabled the local APICs that fault the machine when written to. Each finds
// its own area, so one late to start takes no other's.
static void start_each(uintptr_t page) {
    uint32_t vector = (uint32_t)(page >> 12);
    for (size_t i = 1; i < cpu_count; i++) {
        struct cpu *cpu = cpus[i];
        lapic_send_ipi(cpu->apic_id, ICR_DELIVERY_INIT | ICR_ASSERT);
        time_udelay(INIT_DELAY_US);
        lapic_send_ipi(cpu->apic_id, ICR_DELIVERY_STARTUP | vector);
        time_udelay(SIPI_DELAY_US);
        lapic_send_ipi(cpu->apic_id, ICR_DELIVERY_STARTUP | vector);
        uint64_t deadline = time_ns() + AP_START_TIMEOUT_NS;
        while (!atomic_load_explicit(&cpu->online, memory_order_acquire) && time_ns() < deadline) {
            cpu_relax();
        }
        // Each times its SIMD kernels alone.
        deadline = time_ns() + AP_READY_TIMEOUT_NS;
        while (atomic_load_explicit(&cpu->online, memory_order_acquire)
            && !atomic_load_explicit(&cpu->ready, memory_order_acquire)
            && time_ns() < deadline) {
            cpu_relax();
        }
    }
}

void smp_start_aps(void) {
    size_t count = cpu_count - 1;
    if (count == 0) {
        return;
    }
    if (read_cr3() >= FOUR_GIB) {
        panic("The page tables are beyond the other processors' reach\n");
    }
    ap_table = kmalloc(count * sizeof(struct ap_boot_entry));
    for (size_t i = 0; i < count; i++) {
        struct cpu *cpu = cpus[i + 1];
        ap_table[i] = (struct ap_boot_entry){ cpu->apic_id, 0, (uint64_t)(uintptr_t)cpu };
    }
    start_each(trampoline_install(ap_table, count, CPU_AREA_SIZE, (uintptr_t)ap_main));
    printf(
        "Started %u of %zu other processors\n",
        atomic_load_explicit(&aps_started, memory_order_acquire), count
    );
    for (size_t i = 1; i <= count; i++) {
        if (!atomic_load_explicit(&cpus[i]->online, memory_order_acquire)) {
            printf("Processor %#x did not start\n", cpus[i]->apic_id);
        }
    }
}

uintptr_t smp_trampoline_wake(void (*entry)(void *), uint8_t *stack, size_t size) {
    static struct ap_boot_entry wake;
    wake = (struct ap_boot_entry){ this_cpu()->apic_id, 0, (uint64_t)(uintptr_t)stack };
    return trampoline_install(&wake, 1, size, (uintptr_t)entry);
}

// Where a processor that waking restarts goes: what it had before sleeping,
// and its vCPU as a processor's after a reset, waiting for a start-up IPI.
static void ap_wake(struct cpu *cpu) {
    sleep_cpu_wake(cpu);
    atomic_store_explicit(&cpu->online, true, memory_order_release);
    struct vcpu *v = cpu->vcpu;
    vcpu_power_on(v);
    atomic_store_explicit(&cpu->ready, true, memory_order_release);
    vcpu_wait_for_sipi(v);
    vcpu_run(v);
}

void smp_restart_aps(void) {
    if (ap_table == NULL) {
        return;
    }
    for (size_t i = 1; i < cpu_count; i++) {
        atomic_store_explicit(&cpus[i]->online, false, memory_order_relaxed);
        atomic_store_explicit(&cpus[i]->ready, false, memory_order_relaxed);
    }
    start_each(trampoline_install(ap_table, cpu_count - 1, CPU_AREA_SIZE, (uintptr_t)ap_wake));
    for (size_t i = 1; i < cpu_count; i++) {
        if (!atomic_load_explicit(&cpus[i]->online, memory_order_acquire)) {
            printf("Processor %#x did not start again after waking\n", cpus[i]->apic_id);
        }
    }
}
