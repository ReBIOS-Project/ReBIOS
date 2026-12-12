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
#include <core.h>
#include <csm/csm_boot.h>
#include <handoff.h>
#include <hw/acpi.h>
#include <hw/ioapic.h>
#include <hw/lapic.h>
#include <hw/lapic_legacy.h>
#include <hw/pci_assign.h>
#include <hw/pci_cfg.h>
#include <hw/pci_enum.h>
#include <hw/pci_regs.h>
#include <virt/io.h>
#include <hw/pm_timer.h>
#include <hw/tsc.h>
#include <hw/usb_handoff.h>
#include <iommu/dma.h>
#include <iommu/remap.h>
#include <lib/log.h>
#include <lib/spinlock.h>
#include <lib/time.h>
#include <lib/util.h>
#include <sys/cpu.h>
#include <sys/mm.h>
#include <sys/simd.h>
#include <sys/smp.h>
#include <sys/x86.h>
#include <virt/a20.h>
#include <virt/cbtable.h>
#include <virt/cpuid.h>
#include <virt/ferr.h>
#include <virt/gpt.h>
#include <virt/hpet.h>
#include <virt/igfx.h>
#include <virt/io.h>
#include <virt/irq.h>
#include <virt/isa_dma.h>
#include <virt/isa_ports.h>
#include <virt/kbc.h>
#include <virt/layout.h>
#include <virt/log_save.h>
#include <virt/msr.h>
#include <virt/mtrr.h>
#include <virt/mwait.h>
#include <virt/nsvm.h>
#include <virt/nvmx.h>
#include <virt/ospm.h>
#include <virt/pci_plan.h>
#include <virt/pci_quirks.h>
#include <virt/pci_virt.h>
#include <virt/pit.h>
#include <virt/pmu.h>
#include <virt/profile.h>
#include <virt/rcba.h>
#include <virt/rtc.h>
#include <virt/tco.h>
#include <virt/usb.h>
#include <virt/vacpi.h>
#include <virt/vcpu.h>
#include <virt/vga.h>
#include <virt/vioapic.h>
#include <virt/virt.h>
#include <virt/vlapic.h>

struct handoff *core_handoff;

// The ISA-compatible ports a sound card of the time decodes: Sound Blaster at
// 220h-280h, MPU-401 at 300h-330h, OPL3, the game port.
static const struct {
    uint16_t first;
    uint16_t last;
} default_legacy_ports[] = {
    { 0x220, 0x29f }, { 0x300, 0x33f }, { 0x388, 0x38b }, { 0x201, 0x201 }
};

// Where legacy VGA decoding goes down another branch of the chipset than the
// legacy_io card's, two of its root ports would claim the VGA ports 3B0h-3DFh:
// the VGA one by its VGA Enable, the card's by its I/O window, open down to 0.
// Which gets them is undefined; on Intel's 200 series, a mode set to the VGA
// card's ports went to the sound card's bridge. There, the card's bridge where
// the branches part, the gate, keeps the window it had, and is opened down to 0
// only for each access the guest makes to a legacy_port.
static struct {
    struct pci_cfg_addr addr;
    uint32_t io_base;           // PCI_IO_BASE byte as set up, and opened
    uint32_t io_upper;          // PCI_IO_BASE_UPPER16, for 32-bit decode
    bool io32;
    struct spinlock lock;
} legacy_gate;

static void legacy_gate_set(bool open) {
    pci_cfg_write(legacy_gate.addr, PCI_IO_BASE, 1, open ? legacy_gate.io_base & 0x0f : legacy_gate.io_base);
    if (legacy_gate.io32) {
        pci_cfg_write(legacy_gate.addr, PCI_IO_BASE_UPPER16, 2,
            open ? 0 : legacy_gate.io_upper & 0xffff);
    }
}

static void legacy_gate_access(
    struct vcpu *v,
    void *ctx,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    (void)v;
    uint16_t port = (uint16_t)((uintptr_t)ctx + offset);
    spinlock_acquire(&legacy_gate.lock);
    legacy_gate_set(true);
    switch (size) {
        case 1: {
            if (in) {
                *value = inb(port);
            } else {
                outb(port, (uint8_t)*value);
            }
            break;
        }
        case 2: {
            if (in) {
                *value = inw(port);
            } else {
                outw(port, (uint16_t)*value);
            }
            break;
        }
        default: {
            if (in) {
                *value = inl(port);
            } else {
                outl(port, *value);
            }
            break;
        }
    }
    legacy_gate_set(false);
    spinlock_release(&legacy_gate.lock);
}

static bool on_path(const struct pci_enum_function *f, const struct pci_enum_function *b) {
    for (const struct pci_enum_function *p = f->parent; p != NULL; p = p->parent) {
        if (p == b) {
            return true;
        }
    }
    return false;
}

static bool forwards_vga(const struct pci_enum_function *b) {
    return (pci_cfg_read(b->addr, PCI_BRIDGE_CONTROL, 2) & PCI_BRIDGE_CTL_VGA) != 0;
}

// The bridge above f where legacy VGA decoding leaves f's path: the highest
// one that does not forward VGA, if some bridge off the path does. NULL where
// none does, as when the VGA is in the processor or on f's own branch.
static struct pci_enum_function *legacy_gate_bridge(struct pci_enum_function *f) {
    const struct pci_enum_topology *t = pci_enum_topology();
    bool vga_elsewhere = false;
    for (size_t i = 0; i < t->function_count; i++) {
        struct pci_enum_function *g = &t->functions[i];
        if (g->header_type == 1 && !on_path(f, g) && forwards_vga(g)) {
            vga_elsewhere = true;
            break;
        }
    }
    if (!vga_elsewhere) {
        return NULL;
    }
    struct pci_enum_function *gate = NULL;
    for (struct pci_enum_function *b = f->parent; b != NULL; b = b->parent) {
        if (!forwards_vga(b)) {
            gate = b;
        }
    }
    return gate;
}

// rebios.ini's legacy_io: a conventional PCI card behind PCI Express bridges
// gets the ISA-compatible ports it decodes only if every bridge above it
// forwards them, which their I/O windows, set up for the BARs, do not. Each
// one's window is opened down to 0, keeping its limit, and the guest is given
// the ports legacy_ports names, which the hypervisor otherwise keeps from it.
// The window also takes the platform's own ports in that range from the
// chipset (an Intel Z370's RTC reads FFh behind a root port's), which
// rtc_init() answers with the emulated RTC.
void pci_open_legacy_io(void) {
    const struct handoff_config *c = &core_handoff->config;
    if (!c->legacy_io_specified) {
        return;
    }
    const struct pci_enum_topology *t = pci_enum_topology();
    struct pci_enum_function *f = NULL;
    for (size_t i = 0; i < t->function_count; i++) {
        struct pci_enum_function *g = &t->functions[i];
        if (g->addr.segment == c->legacy_io_device.segment
         && g->addr.bus == c->legacy_io_device.bus
         && g->addr.device == c->legacy_io_device.devfn >> 3
         && g->addr.function == (c->legacy_io_device.devfn & 7)) {
            f = g;
            break;
        }
    }
    if (f == NULL) {
        printf("legacy_io: %02x:%02x.%x not found\n", c->legacy_io_device.bus,
            c->legacy_io_device.devfn >> 3, c->legacy_io_device.devfn & 7);
        return;
    }
    for (struct pci_enum_function *b = f->parent; b != NULL; b = b->parent) {
        if (b->io_limit < b->io_base) {
            printf("legacy_io: bridge %02x:%02x.%x has no I/O window\n",
                b->addr.bus, b->addr.device, b->addr.function);
            return;
        }
    }
    struct pci_enum_function *gate = legacy_gate_bridge(f);
    for (struct pci_enum_function *b = f->parent; b != NULL; b = b->parent) {
        uint32_t io = pci_cfg_read(b->addr, PCI_IO_BASE, 1);
        if (b == gate) {
            legacy_gate.addr = b->addr;
            legacy_gate.io_base = io;
            legacy_gate.io32 = (io & 0x0f) == 0x01;
            legacy_gate.io_upper = pci_cfg_read(b->addr, PCI_IO_BASE_UPPER16, 2);
            uint32_t control = pci_cfg_read(b->addr, PCI_BRIDGE_CONTROL, 2);
            pci_cfg_write(b->addr, PCI_BRIDGE_CONTROL, 2, control & ~(uint32_t)PCI_BRIDGE_CTL_ISA);
            printf("legacy_io: bridge %02x:%02x.%x opens I/O 0-%#x only for the card's ports, "
                "as VGA goes down another branch\n",
                b->addr.bus, b->addr.device, b->addr.function, b->io_limit);
            continue;
        }
        pci_cfg_write(b->addr, PCI_IO_BASE, 1, io & 0x0f);
        if ((io & 0x0f) == 0x01) {
            uint32_t upper = pci_cfg_read(b->addr, PCI_IO_BASE_UPPER16, 4);
            pci_cfg_write(b->addr, PCI_IO_BASE_UPPER16, 4, upper & 0xffff0000);
        }
        // With ISA Enable set, a bridge would not forward the upper 768
        // ports of each 1K block, where the sound ports lie.
        uint32_t control = pci_cfg_read(b->addr, PCI_BRIDGE_CONTROL, 2);
        pci_cfg_write(b->addr, PCI_BRIDGE_CONTROL, 2, control & ~(uint32_t)PCI_BRIDGE_CTL_ISA);
        b->io_base = 0;
        printf("legacy_io: bridge %02x:%02x.%x forwards I/O 0-%#x\n",
            b->addr.bus, b->addr.device, b->addr.function, b->io_limit);
    }
    size_t count = c->legacy_port_count != 0 ? c->legacy_port_count : ARRAY_COUNT(default_legacy_ports);
    for (size_t i = 0; i < count; i++) {
        uint16_t first = c->legacy_port_count != 0 ? c->legacy_ports[i].first : default_legacy_ports[i].first;
        uint16_t last = c->legacy_port_count != 0 ? c->legacy_ports[i].last : default_legacy_ports[i].last;
        if (gate != NULL) {
            struct io_handler handler = {
                .base = first,
                .count = (size_t)last - first + 1,
                .access = legacy_gate_access,
                .ctx = (void *)(uintptr_t)first
            };
            io_register(&handler);
        } else {
            io_pass(first, (size_t)last - first + 1);
        }
        printf("legacy_io: ports %#x-%#x go to the card%s\n", first, last,
            gate != NULL ? " through the gate" : "");
    }
}

static void bsp_main(void *arg) {
    (void)arg;
    struct cpu *cpu = this_cpu();

    msr_misc_enable_clear();
    acpi_init();
    pm_timer_init();
    tsc_calibrate();
    rtc_sample();
    pci_cfg_init();
    if (acpi_init()) {
        acpi_namespace_init();
    }
    pci_enum_scan();
    pci_enum_shrink_rebars(PCI_PLAN_LOW_BAR_MAX);
    pci_assign_unassigned_bars();
    vga_card_place();
    usb_handoff();
    igfx_scan();
    dma_init();

    if (!virt_init()) {
        panic("Neither VMX nor SVM is usable on this processor\n");
    }
    cpu_tables_load(cpu, virt_vmx);
    io_init();
    virt_cpu_init();
    simd_cpu_init(cpu);
    msr_init();
    pmu_cpu_init(cpu);
    cpuid_cpu_init(cpu);
    gpt_cpu_init();
    mwait_cpu_init(cpu);
    mtrr_init();

    rcba_find();
    cbtable_find();
    smp_boot_page_find();
    layout_init();
    pci_virt_init();
    // The USB pool takes the guest's memory first, as its 2 MiB alignment
    // would leave RAM between it and what layout_take() handed out before.
    usb_init();
    igfx_init();
    a20_init();
    vga_init();
    pci_quirks_init();
    rcba_init();
    tco_init();
    // The guest's boot processor gets its local APIC as a legacy BIOS hands it
    // over, the hypervisor the processor's.
    lapic_legacy_init();
    smp_init();
    vlapic_init();
    nvmx_init();
    nsvm_init();
    msr_allowed_init();
    lapic_host_init(VLAPIC_SPURIOUS_VECTOR, VLAPIC_TIMER_VECTOR);
    smp_start_aps();
    vga_cpus_started();
    vlapic_cpus_started();
    ioapic_init();
    remap_init(vlapic_avic_supported(), VLAPIC_KICK_VECTOR);
    vioapic_init();
    irq_init();
    // The legacy devices' emulations ask the namespace which real ones exist.
    if (acpi_init()) {
        acpi_namespace_start();
        pci_cfg_verify();
    }
    kbc_init();
    pit_init();
    rtc_init();
    isa_dma_init();
    ferr_init();
    isa_ports_init();
    hpet_init();
    irq_give_device_lines();
    vacpi_init();
    ospm_init();
    profile_init();

    struct vcpu *v = vcpu_create(cpu);
    csm_boot_start(v);
    igfx_switch_begin();
    dma_enable();
    igfx_switch_end();
    usb_start();
    log_save_start();
    log_hand_over_screen();
    vcpu_run(v);
}

void core_main(struct handoff *handoff) {
    core_handoff = handoff;

    printf(
        "ReBIOS core running, heap %#llx-%#llx\n",
        (unsigned long long)handoff->heap_base,
        (unsigned long long)(handoff->heap_base + handoff->heap_size)
    );

    mm_init(handoff->heap_base, handoff->heap_size);
    time_init(handoff->tsc_hz);

    struct cpu *bsp = cpu_area_alloc(0, 0, true);
    cpu_switch_stack(cpu_stack_top(bsp), bsp_main, handoff);
}
