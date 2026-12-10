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

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <hw/lapic.h>
#include <lib/log.h>
#include <lib/time.h>
#include <lib/util.h>
#include <sys/cpu.h>
#include <sys/fixup.h>
#include <sys/smp.h>
#include <sys/x86.h>

#define IPI_TIMEOUT_NS ((uint64_t)100000000)

// The divide configuration register's value for dividing by 1.
#define TIMER_DIVIDE_BY_1 0xb
#define TIMER_MEASURE_US 5000

#define MSR_IA32_BIOS_SIGN_ID 0x8b
// AMD's Interrupt Pending and CMP-Halt Register: SmiOnCmpHalt and
// C1eOnCmpHalt.
#define MSR_INTERRUPT_PENDING 0xc0010055
#define INTERRUPT_PENDING_C1E ((uint64_t)3 << 27)

// The Extended APIC Feature register's ExtApicIdCap and the Extended APIC
// Control register's ExtApicIdEn (PPR 57238 rev. 0.49, APICx400 and APICx410).
#define EXT_APIC_ID ((uint32_t)1 << 2)

// The mode lapic_host_choose() chose for every local APIC.
static bool host_x2apic;

// The microcode that family 6 models need for a working TSC-deadline mode,
// from Linux 7.3.8's deadline_match[] (arch/x86/kernel/apic/apic.c), whose
// first match counts.
struct deadline_microcode {
    uint8_t model;
    uint8_t first_stepping;
    uint8_t last_stepping;
    uint32_t revision;
};

static const struct deadline_microcode deadline_microcode[] = {
    // Haswell-EP and -EX
    { 0x3f, 0x2, 0x2, 0x3a },
    { 0x3f, 0x4, 0x4, 0x0f },
    // Broadwell-X
    { 0x4f, 0x0, 0xf, 0x0b000020 },
    // Broadwell-DE
    { 0x56, 0x2, 0x2, 0x00000011 },
    { 0x56, 0x3, 0x3, 0x0700000e },
    { 0x56, 0x4, 0x4, 0x0f00000c },
    { 0x56, 0x5, 0x5, 0x0e000003 },
    // Skylake-X
    { 0x55, 0x3, 0x3, 0x01000136 },
    { 0x55, 0x4, 0x4, 0x02000014 },
    { 0x55, 0x5, 0xf, 0 },
    // Haswell
    { 0x3c, 0x0, 0xf, 0x22 },
    { 0x45, 0x0, 0xf, 0x20 },
    { 0x46, 0x0, 0xf, 0x17 },
    // Broadwell
    { 0x3d, 0x0, 0xf, 0x25 },
    { 0x47, 0x0, 0xf, 0x17 },
    // Skylake
    { 0x4e, 0x0, 0xf, 0xb2 },
    { 0x5e, 0x0, 0xf, 0xb2 },
    // Kaby Lake
    { 0x8e, 0x0, 0xf, 0x52 },
    { 0x9e, 0x0, 0xf, 0x52 }
};

// Whether the TSC-deadline mode can be trusted with the microcode the
// processor runs, which IA32_BIOS_SIGN_ID gives once cleared and filled by
// CPUID (SDM 325462-093 Vol. 3A, 12.11.7.1).
static bool deadline_microcode_ok(void) {
    if (x86_cpu_vendor() != X86_CPU_VENDOR_INTEL) {
        return true;
    }
    struct x86_cpu_signature s = x86_cpu_signature();
    if (s.family != 6) {
        return true;
    }
    size_t count = ARRAY_COUNT(deadline_microcode);
    for (size_t i = 0; i < count; i++) {
        const struct deadline_microcode *d = &deadline_microcode[i];
        if (s.model != d->model || s.stepping < d->first_stepping
         || s.stepping > d->last_stepping) {
            continue;
        }
        uint64_t signature;
        if (!wrmsr_safe(MSR_IA32_BIOS_SIGN_ID, 0)) {
            return true;
        }
        cpuid(1, 0);
        if (!rdmsr_safe(MSR_IA32_BIOS_SIGN_ID, &signature) || signature >> 32 >= d->revision) {
            return true;
        }
        printf(
            "Local APIC timer: no TSC-deadline mode, as microcode %#llx is older than %#x\n",
            (unsigned long long)(signature >> 32), d->revision
        );
        return false;
    }
    return true;
}

// RDMSR is an exit when the hypervisor itself runs nested.
static uint64_t apic_base(void) {
    uintptr_t base = this_cpu()->apic_base;
    return base != 0 ? base : rdmsr(MSR_IA32_APIC_BASE);
}

static volatile uint32_t *xapic_reg(uint32_t reg) {
    return (volatile uint32_t *)(uintptr_t)((apic_base() & APIC_BASE_ADDRESS) + reg);
}

// A WRMSR to an x2APIC register may complete before older stores are globally
// visible, which MFENCE then LFENCE prevent (SDM 325462-093 Vol. 3A, 13.12.3;
// APM 24593 rev. 3.46, 16.11.2).
static void x2apic_write(uint32_t msr, uint64_t value) {
    asm volatile (
        "mfence\n\t"
        "lfence"
        :
        :
        : "memory"
    );
    wrmsr(msr, value);
}

uint32_t lapic_read(uint32_t reg) {
    if (lapic_x2apic()) {
        return (uint32_t)rdmsr(MSR_X2APIC_FIRST + (reg >> 4));
    }
    return *xapic_reg(reg);
}

void lapic_write(uint32_t reg, uint32_t value) {
    if (lapic_x2apic()) {
        x2apic_write(MSR_X2APIC_FIRST + (reg >> 4), value);
        return;
    }
    *xapic_reg(reg) = value;
}

bool lapic_x2apic(void) {
    uintptr_t base = apic_base();
    return (base & (APIC_BASE_EN | APIC_BASE_EXTD)) == (APIC_BASE_EN | APIC_BASE_EXTD);
}

uint32_t lapic_cpu_apic_id(void) {
    if ((apic_base() & APIC_BASE_EN) != 0) {
        uint32_t id = lapic_read(APIC_ID);
        return lapic_x2apic() ? id : id >> 24;
    }
    if (cpuid(0, 0).eax >= 0xb) {
        struct cpuid_regs topology = cpuid(0xb, 0);
        if (topology.ebx != 0) {
            return topology.edx;
        }
    }
    return cpuid(1, 0).ebx >> 24;
}

bool lapic_x2apic_supported(void) {
    return (cpuid(1, 0).ecx & ((uint32_t)1 << 21)) != 0;
}

bool lapic_xapic_disable_status(void) {
    if (cpuid(0, 0).eax < 7 || (cpuid(7, 0).edx & ((uint32_t)1 << 29)) == 0) {
        return false;
    }
    uint64_t caps;
    return rdmsr_safe(MSR_IA32_ARCH_CAPABILITIES, &caps)
        && (caps & ARCH_CAPABILITIES_XAPIC_DISABLE_STATUS) != 0;
}

bool lapic_xapic_locked(void) {
    uint64_t status;
    return lapic_xapic_disable_status() && rdmsr_safe(MSR_IA32_XAPIC_DISABLE_STATUS, &status)
        && (status & LEGACY_XAPIC_DISABLED) != 0;
}

void lapic_host_long_ids(void) {
    if (lapic_x2apic() || (lapic_read(APIC_VERSION) & APIC_VERSION_EXT_SPACE) == 0
     || (lapic_read(APIC_EXT_FEATURE) & EXT_APIC_ID) == 0) {
        return;
    }
    lapic_write(APIC_EXT_CONTROL, lapic_read(APIC_EXT_CONTROL) | EXT_APIC_ID);
}

void lapic_send_ipi(uint32_t dest, uint32_t command) {
    if (lapic_x2apic()) {
        x2apic_write(MSR_X2APIC_ICR, (uint64_t)dest << 32 | command);
        return;
    }
    // Interrupts off from the wait to the command, as Linux 7.3.8's
    // default_send_IPI_single_phys() has them: an IPI that a handler sends, or
    // the code that a thread's preemption goes back to, between the two writes
    // would otherwise take this one's destination.
    bool interrupts = (read_rflags() & RFLAGS_IF) != 0;
    cli();
    uint64_t deadline = time_ns() + IPI_TIMEOUT_NS;
    while ((*xapic_reg(APIC_ICR_LOW) & ICR_PENDING) != 0) {
        if (time_ns() > deadline) {
            printf("Local APIC %#x: an earlier IPI is still pending\n", lapic_cpu_apic_id());
            break;
        }
        cpu_relax();
    }
    *xapic_reg(APIC_ICR_HIGH) = dest << 24;
    *xapic_reg(APIC_ICR_LOW) = command;
    if (interrupts) {
        sti();
    }
    while ((*xapic_reg(APIC_ICR_LOW) & ICR_PENDING) != 0) {
        if (time_ns() > deadline) {
            printf("Local APIC %#x: IPI %#x not taken\n", lapic_cpu_apic_id(), command);
            return;
        }
        cpu_relax();
    }
}

void lapic_eoi(void) {
    lapic_write(APIC_EOI, 0);
}

void lapic_host_choose(bool x2apic_wanted) {
    host_x2apic = lapic_xapic_locked() || lapic_x2apic()
               || (x2apic_wanted && lapic_x2apic_supported());
    printf("Local APICs: %s mode\n", host_x2apic ? "x2APIC" : "xAPIC");
}

bool lapic_host_x2apic(void) {
    return host_x2apic;
}

bool lapic_high_requested(void) {
    // IRR's last register holds vectors E0h to FFh (SDM 325462-093 Vol. 3A,
    // 13.8.4).
    uint32_t reg = APIC_IRR + 0x70;
    if (host_x2apic) {
        return (uint32_t)rdmsr(MSR_X2APIC_FIRST + (reg >> 4)) != 0;
    }
    return *xapic_reg(reg) != 0;
}

// Where the firmware left the boot processor's local APIC in x2APIC mode,
// lapic_host_choose() chose it, so the APIC only ever enters x2APIC mode here,
// which keeps its registers (SDM 325462-093 Vol. 3A, 13.12.5). A processor
// whose local APIC cannot run in the mode chosen for all cannot run the guest.
static void host_mode(void) {
    uint64_t base = rdmsr(MSR_IA32_APIC_BASE);
    if (host_x2apic && !lapic_x2apic_supported()) {
        panic(
            "The processor with APIC ID %#x cannot run the guest: its local APIC has no x2APIC "
            "mode, which the others run in\n",
            this_cpu()->apic_id
        );
    }
    if (!host_x2apic && (base & APIC_BASE_EN) != 0 && (base & APIC_BASE_EXTD) != 0) {
        panic(
            "The processor with APIC ID %#x cannot run the guest: its local APIC is in x2APIC "
            "mode, where the others run in xAPIC mode\n",
            this_cpu()->apic_id
        );
    }
    if ((base & APIC_BASE_EN) == 0) {
        base = (base | APIC_BASE_EN) & ~APIC_BASE_EXTD;
        wrmsr(MSR_IA32_APIC_BASE, base);
    }
    if (host_x2apic && (base & APIC_BASE_EXTD) == 0) {
        wrmsr(MSR_IA32_APIC_BASE, base | APIC_BASE_EXTD);
    }
}

uint64_t lapic_timer_to_tsc(uint64_t ticks) {
    return mul_div(ticks, time_tsc_hz(), this_cpu()->timer_hz);
}

uint64_t lapic_timer_from_tsc(uint64_t tsc) {
    return mul_div(tsc, this_cpu()->timer_hz, time_tsc_hz());
}

static void timer_measure(uint8_t timer_vector) {
    lapic_write(APIC_LVT_TIMER, APIC_LVT_MASKED | timer_vector);
    lapic_write(APIC_TIMER_INITIAL, UINT32_MAX);
    uint64_t start = rdtsc();
    time_udelay(TIMER_MEASURE_US);
    uint32_t left = lapic_read(APIC_TIMER_CURRENT);
    uint64_t elapsed = rdtsc() - start;
    lapic_write(APIC_TIMER_INITIAL, 0);
    struct cpu *cpu = this_cpu();
    cpu->timer_hz = (UINT32_MAX - left) * time_tsc_hz() / elapsed;
    cpu->timer_tsc_deadline = (cpuid(1, 0).ecx & CPUID_1_ECX_TSC_DEADLINE) != 0
                           && deadline_microcode_ok();
    // The others' where they differ from the boot processor's, by more than
    // the measurement's own spread.
    const struct cpu *bsp = smp_cpu(0);
    uint64_t spread = cpu->bsp ? 0 : bsp->timer_hz / 100;
    bool differs = !cpu->bsp
                && (cpu->timer_tsc_deadline != bsp->timer_tsc_deadline
                 || cpu->timer_hz > bsp->timer_hz + spread
                 || cpu->timer_hz < bsp->timer_hz - spread);
    if (cpu->bsp || differs) {
        printf(
            "Local APIC timer of processor %#x at %llu MHz%s\n",
            cpu->apic_id, (unsigned long long)(cpu->timer_hz / 1000000),
            cpu->timer_tsc_deadline ? ", with a TSC-deadline mode" : ""
        );
    }
}

void lapic_timer_arm(uint64_t tsc) {
    if (this_cpu()->timer_tsc_deadline) {
        wrmsr(MSR_IA32_TSC_DEADLINE, tsc);
        return;
    }
    if (tsc == 0) {
        lapic_write(APIC_TIMER_INITIAL, 0);
        return;
    }
    uint64_t now = rdtsc();
    uint64_t ticks = tsc > now ? lapic_timer_from_tsc(tsc - now) + 1 : 1;
    lapic_write(APIC_TIMER_INITIAL, ticks < UINT32_MAX ? (uint32_t)ticks : UINT32_MAX);
}

// AMD erratum 400 (41322 rev. 3.92): in C1E, which firmware may turn on as
// late as the switch to ACPI mode, a timer interrupt does not wake the
// processor, so the hypervisor's halts could sleep through its deadlines. C1E
// goes off instead, as Xen 4.22's disable_c1e() turns it off.
static void c1e_off(void) {
    uint64_t pending;
    if (x86_cpu_vendor() != X86_CPU_VENDOR_AMD || x86_cpu_signature().family != 0x10
     || !rdmsr_safe(MSR_INTERRUPT_PENDING, &pending) || (pending & INTERRUPT_PENDING_C1E) == 0) {
        return;
    }
    if (!wrmsr_safe(MSR_INTERRUPT_PENDING, pending & ~INTERRUPT_PENDING_C1E)) {
        printf("Local APIC %#x: C1E cannot be turned off\n", lapic_cpu_apic_id());
    }
}

void lapic_host_init(uint8_t spurious_vector, uint8_t timer_vector) {
    c1e_off();
    this_cpu()->apic_base = 0;
    host_mode();
    this_cpu()->apic_base = rdmsr(MSR_IA32_APIC_BASE);
    lapic_write(APIC_TPR, 0);
    lapic_write(APIC_SVR, APIC_SVR_ENABLED | spurious_vector);
    lapic_write(APIC_LVT_LINT0, APIC_LVT_MASKED);
    lapic_write(APIC_TIMER_INITIAL, 0);
    lapic_write(APIC_TIMER_DIVIDE, TIMER_DIVIDE_BY_1);
    const struct cpu *cpu = this_cpu();
    if (cpu->timer_hz == 0) {
        timer_measure(timer_vector);
    }
    if (cpu->timer_tsc_deadline) {
        wrmsr(MSR_IA32_TSC_DEADLINE, 0);
    }
    uint32_t mode = cpu->timer_tsc_deadline ? APIC_LVT_TIMER_TSC_DEADLINE : 0;
    lapic_write(APIC_LVT_TIMER, timer_vector | mode);
    // Before any WRMSR to the deadline (SDM 325462-093 Vol. 3A, 13.5.4.1).
    asm volatile ("mfence" ::: "memory");
    // In-service interrupts end one EOI each, highest first.
    for (size_t n = 0; n < 256; n++) {
        bool in_service = false;
        for (size_t reg = APIC_ISR; reg < APIC_ISR + 0x80; reg += 0x10) {
            in_service |= lapic_read(reg) != 0;
        }
        if (!in_service) {
            break;
        }
        lapic_eoi();
    }
}
