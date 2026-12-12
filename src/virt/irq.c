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
#include <uacpi/acpi.h>
#include <uacpi/namespace.h>
#include <uacpi/status.h>
#include <uacpi/tables.h>
#include <uacpi/utilities.h>
#include <virt/irq.h>
#include <core.h>
#include <handoff.h>
#include <hw/acpi.h>
#include <hw/acpi_irq.h>
#include <hw/ioapic.h>
#include <hw/isa.h>
#include <hw/lapic.h>
#include <iommu/iommu_tables.h>
#include <iommu/remap.h>
#include <lib/heap.h>
#include <lib/log.h>
#include <lib/spinlock.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/cpu.h>
#include <sys/smp.h>
#include <sys/x86.h>
#include <virt/hpet.h>
#include <virt/io.h>
#include <virt/pic.h>
#include <virt/pit.h>
#include <virt/vcpu.h>
#include <virt/vioapic.h>
#include <virt/vlapic.h>

// The highest APIC ID an 8-bit destination names alone, FFh being the
// broadcast (SDM 325462-093 Vol. 3A, 13.6.2.1).
#define XAPIC_MAX_ID 0xfe

// The ISA IRQs of the devices the hypervisor provides: the PIT, the keyboard
// controller's keyboard and mouse ports, the cascade, the RTC, and FERR#.
#define HYPERVISOR_IRQS \
    ((uint32_t)1 << 0 | (uint32_t)1 << 1 | (uint32_t)1 << 2 | (uint32_t)1 << 8 \
   | (uint32_t)1 << 12 | (uint32_t)1 << 13)

// The ISA IRQs the legacy BIOS unmasks for its floppy and ATA drivers,
// whatever the machine has (SeaBIOS 1.17.0's floppy_setup() and ata_setup()),
// whose handlers only acknowledge them: a PCI device's level interrupt there
// would come back at once, for good.
#define LEGACY_BIOS_IRQS ((uint32_t)1 << 6 | (uint32_t)1 << 14)

// The order free ISA IRQs go to PCI in, those period BIOSes gave it first.
static const uint8_t pci_irqs[] = { 11, 10, 9, 5, 15, 14, 7, 6, 4, 3 };
#define PERIOD_PCI_IRQS 4

// The vectors the host's interrupts for the 8259s arrive on: those guests
// never use, of exceptions, but #MC's and #SX's, which the host takes as
// exceptions. The cascade has no source, nor IRQ 13 (FERR#).
static const uint8_t irq_vectors[ISA_IRQS] = {
    0x10, 0x11, 0, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c,
    0, 0x1d, 0x1f
};

#define OWNER_NONE 0
// The guest's I/O APIC entry, as it is.
#define OWNER_MIRROR 1
#define OWNER_PIC 2
// The hypervisor's own, on VLAPIC_DEVICE_VECTOR.
#define OWNER_HYPERVISOR 3

struct route {
    struct ioapic *io;
    uint32_t pin;
    // The 8259 input it feeds, or -1.
    int irq;
    // The host's ISA IRQ, as the MADT has it, or -1.
    int host_irq;
    // The guest's I/O APIC entry it reaches.
    uint32_t guest_gsi;
    bool level;
    bool active_low;
    int owner;
    // A level-triggered line the 8259 path took, held masked at the host until
    // the guest is done with it.
    bool asserted;
    // A level-triggered interrupt of the guest's own entry, held likewise
    // until the guest's EOI, which its Remote IRR shows.
    bool held;
    uint64_t host_rte;
    // A host line the hypervisor took, the handler its interrupts call.
    void (*handler)(void *ctx);
    void *handler_ctx;
    // A line the hypervisor drives for the guest, its level, and, for the
    // guest's level-triggered I/O APIC entry, its Remote IRR.
    bool virtual_line;
    bool virtual_asserted;
    bool virtual_held;
    // What a guest's edge-triggered entry last saw.
    bool virtual_edge_seen;
    // Whether the line reaches the guest: a PCI device's, or one of a legacy
    // device the guest gets, while those of ISA IRQs nobody gave stay masked.
    bool given;
    // The vector the host's entry has while it mirrors the guest's, and the
    // hypervisor's own while it has the line.
    struct irq_slot slot;
    struct irq_slot own;
};

// The vectors slots get, none of which the hypervisor uses itself.
#define SLOT_FIRST 0x20
#define SLOT_END 0xf0

static struct route *routes;
static size_t route_count;
// The levels irq_isa_set() gave the ISA lines of devices the hypervisor
// provides, bit n for IRQ n.
static uint16_t isa_levels;
// The ISA IRQs irq_present_isa() gave devices, which PCI's stay off.
static uint16_t presented;
// Per processor, the slot each vector belongs to, and where the next search
// for room starts, so that a vector freed is the last to be used again.
static _Atomic(struct irq_slot *) (*slot_table)[256];
static uint8_t *slot_next;
// The slot that last had each vector, for the message it may still bring.
static _Atomic(struct irq_slot *) (*slot_retired)[256];
static struct spinlock slot_lock;
static struct spinlock lock;
static struct cpu *bsp;
static _Atomic(bool) extint_asserted;
// The 8259's output rose since the LINT0 entries last saw it.
static _Atomic(bool) lint0_edge;
// The processor an unmasked I/O APIC ExtINT entry sends the 8259's interrupts
// to, if any.
static _Atomic(struct cpu *) extint_target;
// The 8259 inputs of the lines that the 8259 path took asserted, and maybe of
// others, which resample() looks at.
static uint32_t asserted_inputs;

// The 8259's output, which reaches every processor's LINT0: entries that ask
// for an NMI or a vector take its rising edges, from low or through a pulse's
// new edge, as Linux 7.3.8's KVM has the PIT's ticks take them for old Linux's
// NMI watchdog (arch/x86/kvm/i8254.c, pit_do_work()).
static void extint_follow(bool rose) {
    bool now = pic_output();
    bool was = atomic_exchange_explicit(&extint_asserted, now, memory_order_acq_rel);
    if (now && (!was || rose)) {
        atomic_store_explicit(&lint0_edge, true, memory_order_release);
    }
}

static void lint0_follow(void) {
    if (!atomic_exchange_explicit(&lint0_edge, false, memory_order_acq_rel)) {
        return;
    }
    for (size_t i = 0; i < smp_cpu_count(); i++) {
        struct vcpu *v = smp_cpu(i)->vcpu;
        if (v != NULL) {
            vlapic_lint0_rose(v);
        }
    }
}

static void override(const struct acpi_madt_interrupt_source_override *iso) {
    if (iso->bus != 0 || iso->source >= ISA_IRQS || iso->gsi >= route_count
     || routes[iso->gsi].io == NULL) {
        printf(
            "Ignoring the override of bus %u source %u to GSI %u\n",
            iso->bus, iso->source, iso->gsi
        );
        return;
    }
    // The source leaves the GSI of its own number.
    for (size_t gsi = 0; gsi < route_count; gsi++) {
        if (routes[gsi].irq == iso->source) {
            routes[gsi].irq = -1;
            routes[gsi].host_irq = -1;
        }
    }
    struct route *r = &routes[iso->gsi];
    r->irq = iso->source;
    r->host_irq = iso->source;
    // What conforms to ISA is active high and edge-triggered, and a reserved
    // value means active low or level-triggered, as Linux 7.3.8's
    // irq_active_low() and irq_is_level() take them.
    uint16_t polarity = iso->flags & ACPI_MADT_POLARITY_MASK;
    uint16_t triggering = iso->flags & ACPI_MADT_TRIGGERING_MASK;
    r->active_low = polarity != ACPI_MADT_POLARITY_CONFORMING
                 && polarity != ACPI_MADT_POLARITY_ACTIVE_HIGH;
    r->level = triggering != ACPI_MADT_TRIGGERING_CONFORMING
            && triggering != ACPI_MADT_TRIGGERING_EDGE;
    printf(
        "ISA IRQ %u is GSI %u, active %s, %s-triggered\n",
        iso->source, iso->gsi, r->active_low ? "low" : "high", r->level ? "level" : "edge"
    );
}

static void mirror_taken(void *ctx, size_t index);

static void routes_init(void) {
    for (size_t i = 0; i < ioapic_count(); i++) {
        struct ioapic *io = ioapic_get(i);
        if (io->gsi_base + io->pins > route_count) {
            route_count = io->gsi_base + io->pins;
        }
    }
    routes = kmalloc(route_count * sizeof(struct route));
    for (size_t gsi = 0; gsi < route_count; gsi++) {
        routes[gsi] = (struct route){
            .irq = -1, .host_irq = -1, .guest_gsi = (uint32_t)gsi, .host_rte = IOAPIC_RTE_MASKED
        };
        routes[gsi].slot = (struct irq_slot){ .taken = mirror_taken, .ctx = &routes[gsi] };
        uint32_t pin;
        struct ioapic *io = ioapic_for_gsi(gsi, &pin);
        if (io != NULL) {
            routes[gsi].io = io;
            routes[gsi].pin = pin;
            routes[gsi].slot.requester = remap_requester(IOMMU_TABLES_SPECIAL_IOAPIC, io->id);
            routes[gsi].own.requester = routes[gsi].slot.requester;
        }
    }
    for (size_t irq = 0; irq < ISA_IRQS && (uint32_t)irq < route_count; irq++) {
        if (irq != ISA_IRQ_CASCADE && routes[irq].io != NULL) {
            routes[irq].irq = irq;
            routes[irq].host_irq = irq;
        }
    }

    struct uacpi_table table;
    if (!acpi_tables_ready()
     || uacpi_table_find_by_signature(ACPI_MADT_SIGNATURE, &table) != UACPI_STATUS_OK) {
        return;
    }
    const uint8_t *madt = table.ptr;
    size_t length = table.hdr->length;
    size_t offset = sizeof(struct acpi_madt);
    const struct acpi_entry_hdr *hdr;
    while ((hdr = acpi_madt_next(madt, length, &offset)) != NULL) {
        if (hdr->type == ACPI_MADT_ENTRY_TYPE_INTERRUPT_SOURCE_OVERRIDE
         && hdr->length >= sizeof(struct acpi_madt_interrupt_source_override)) {
            struct acpi_madt_interrupt_source_override iso;
            memcpy(&iso, hdr, sizeof(struct acpi_madt_interrupt_source_override));
            override(&iso);
        }
    }
    uacpi_table_unref(&table);

    // The SCI conforms to ACPI rather than ISA.
    uint32_t sci;
    bool active_low;
    bool level;
    if (acpi_irq_sci(&sci, &active_low, &level)) {
        uint32_t gsi = sci < ISA_IRQS ? irq_isa_gsi(sci) : sci;
        if (gsi < route_count && routes[gsi].io != NULL
         && (routes[gsi].active_low != active_low || routes[gsi].level != level)) {
            routes[gsi].active_low = active_low;
            routes[gsi].level = level;
            printf(
                "The SCI is GSI %u, active %s, %s-triggered\n",
                gsi, active_low ? "low" : "high", level ? "level" : "edge"
            );
        }
    }
}

bool irq_host_vector(uint8_t vector) {
    for (size_t irq = 0; irq < ISA_IRQS; irq++) {
        if (irq_vectors[irq] != 0 && irq_vectors[irq] == vector) {
            return true;
        }
    }
    return false;
}

// Whether the host's line reaches the guest: a given one, and those of IRQs 0
// and 8 while the guest's HPET routes its first timers there in place of the
// 8254's and the RTC's interrupts (IA-PC HPET Specification 1.0a, 2.4.2.1).
static bool reaches_guest(uint32_t gsi, const struct route *r) {
    if (r->given) {
        return true;
    }
    return hpet_replaces_pit()
        && (gsi == irq_isa_gsi(ISA_IRQ_TIMER) || gsi == irq_isa_gsi(ISA_IRQ_RTC));
}

// What the host's entry for a GSI is to hold, and who owns it, given the
// guest's I/O APIC entry for the route, where it has one (have).
static uint64_t desired(uint32_t gsi, struct route *r, bool have, uint64_t vrte, int *owner) {
    uint64_t rte;
    if (r->handler != NULL && irq_slot_fixed(&r->own, bsp, VLAPIC_DEVICE_VECTOR)) {
        *owner = OWNER_HYPERVISOR;
        return irq_slot_rte(&r->own, r->level, r->active_low);
    }
    // A line the hypervisor drives has none at the host.
    if (r->virtual_line || !reaches_guest(gsi, r)) {
        *owner = OWNER_NONE;
        return IOAPIC_RTE_MASKED;
    }
    // The guest's entry, on a vector of the hypervisor's, to the processor of
    // the first vCPU it names: delivery follows the guest's entry.
    bool mirror = have && (vrte & IOAPIC_RTE_MASKED) == 0
               && (vrte & IOAPIC_RTE_DELIVERY_MASK) != IOAPIC_RTE_DELIVERY_EXTINT;
    if (mirror && r->slot.cpu == NULL) {
        uint32_t destination = (uint32_t)(vrte >> IOAPIC_RTE_DEST_SHIFT);
        bool logical = (vrte & IOAPIC_RTE_LOGICAL) != 0;
        mirror = irq_slot_place(&r->slot, vlapic_target(destination, logical), 1);
    }
    if (mirror) {
        *owner = OWNER_MIRROR;
        uint64_t host = irq_slot_rte(
            &r->slot, (vrte & IOAPIC_RTE_LEVEL) != 0, (vrte & IOAPIC_RTE_ACTIVE_LOW) != 0
        );
        if (r->held) {
            host |= IOAPIC_RTE_MASKED;
        }
        return host;
    }
    // While the guest has any 8259 input unmasked, its masked inputs latch
    // requests as well. An edge-triggered one stays even while every input is
    // masked, as an 8259's IRR latches an edge whether or not the input is
    // masked (ICH10 datasheet 319973-003, Table 5-14), where the host's entry
    // would drop it: an edge that comes while software masks them all, as
    // around each of Plan 9's BIOS calls, interrupts once the input is
    // unmasked. A level-triggered one leaves, and the host's entry sees its
    // level again when the 8259s take it back.
    bool taken = pic_in_use() || (r->irq >= 0 && !pic_level_triggered((unsigned int)r->irq));
    if (r->irq >= 0 && irq_vectors[r->irq] != 0 && taken && bsp->apic_id <= XAPIC_MAX_ID
     && irq_slot_fixed(&r->own, bsp, irq_vectors[r->irq])) {
        *owner = OWNER_PIC;
        // The guest's ELCR says how its 8259 senses the line, the MADT the
        // line's polarity.
        rte = irq_slot_rte(&r->own, pic_level_triggered((unsigned int)r->irq), r->active_low);
        if (r->asserted) {
            rte |= IOAPIC_RTE_MASKED;
        }
        return rte;
    }
    *owner = OWNER_NONE;
    return IOAPIC_RTE_MASKED;
}

// Level-triggered lines the 8259 path took get a fresh look once the guest is
// done with them: acknowledged, then unmasked and out of service. If still
// asserted, they interrupt again when unmasked at the host. Whether it lowered
// any.
static bool resample(void) {
    uint32_t done = pic_served() & asserted_inputs;
    if (done == 0) {
        return false;
    }
    // Lowering an input changes no input's acknowledgement, mask, or service,
    // so one pass over the routes finds every line to lower.
    uint32_t deasserted = 0;
    uint32_t still = 0;
    for (size_t gsi = 0; gsi < route_count; gsi++) {
        struct route *r = &routes[gsi];
        if (!r->asserted || r->virtual_line) {
            continue;
        }
        uint32_t input = (uint32_t)1 << r->irq;
        if ((done & input) != 0) {
            r->asserted = false;
            deasserted |= input;
        } else {
            still |= input;
        }
    }
    asserted_inputs = still;
    for (size_t irq = 0; irq < ISA_IRQS; irq++) {
        if ((deasserted & (uint32_t)1 << irq) != 0) {
            pic_set_irq(irq, false);
        }
    }
    return deasserted != 0;
}

// Where a line the hypervisor drives reaches the guest: its I/O APIC entry
// (vrte, where it has one), while unmasked, else its 8259.
static void virtual_deliver(struct route *r, bool have, uint64_t vrte) {
    bool apic = have && (vrte & IOAPIC_RTE_MASKED) == 0
             && (vrte & IOAPIC_RTE_DELIVERY_MASK) != IOAPIC_RTE_DELIVERY_EXTINT;
    if (r->irq >= 0) {
        pic_set_irq((unsigned int)r->irq, !apic && r->virtual_asserted);
    }
    if (!apic) {
        r->virtual_held = false;
        r->virtual_edge_seen = r->virtual_asserted;
        return;
    }
    uint32_t mode = (uint32_t)(vrte & IOAPIC_RTE_DELIVERY_MASK);
    bool level = (vrte & IOAPIC_RTE_LEVEL) != 0;
    bool send = level
              ? r->virtual_asserted && !r->virtual_held
              : r->virtual_asserted && !r->virtual_edge_seen;
    r->virtual_edge_seen = r->virtual_asserted;
    if (!send || (mode != IOAPIC_RTE_DELIVERY_FIXED && mode != IOAPIC_RTE_DELIVERY_LOWEST)) {
        return;
    }
    r->virtual_held = level;
    vlapic_deliver_external(
        (uint32_t)(vrte >> IOAPIC_RTE_DEST_SHIFT), (vrte & IOAPIC_RTE_LOGICAL) != 0, (uint8_t)vrte,
        level, mode == IOAPIC_RTE_DELIVERY_LOWEST
    );
}

// Each line where its owner and the guest's entries now have it.
static void reroute(void) {
    // The 8259 inputs of the lines that leave the 8259 path asserted.
    uint32_t left = 0;
    struct cpu *was = atomic_load_explicit(&extint_target, memory_order_relaxed);
    atomic_store_explicit(&extint_target, NULL, memory_order_relaxed);
    for (size_t gsi = 0; gsi < route_count; gsi++) {
        struct route *r = &routes[gsi];
        uint64_t vrte;
        bool have = vioapic_rte(gsi, &vrte);
        if (have && (vrte & IOAPIC_RTE_MASKED) == 0
         && (vrte & IOAPIC_RTE_DELIVERY_MASK) == IOAPIC_RTE_DELIVERY_EXTINT) {
            struct cpu *target = smp_cpu_by_apic_id((uint32_t)(vrte >> IOAPIC_RTE_DEST_SHIFT));
            atomic_store_explicit(&extint_target, target, memory_order_relaxed);
        }
        // The guest's entry for the route: the one just read, where the guest
        // sees the line at its own GSI, as it mostly does.
        uint64_t guest_rte = vrte;
        bool guest_have = have;
        if (r->guest_gsi != gsi) {
            guest_have = vioapic_rte(r->guest_gsi, &guest_rte);
        }
        if (r->virtual_line) {
            virtual_deliver(r, guest_have, guest_rte);
        }
        if (r->io == NULL) {
            continue;
        }
        int owner;
        uint64_t rte = desired(gsi, r, guest_have, guest_rte, &owner);
        if (owner != OWNER_PIC && r->asserted) {
            r->asserted = false;
            if (r->irq >= 0) {
                left |= (uint32_t)1 << r->irq;
            }
        }
        // The lock held here keeps the route's slot as it is, and only one in
        // use has vectors to give back.
        if (owner != OWNER_MIRROR) {
            r->held = false;
            if (r->slot.cpu != NULL) {
                irq_slot_free(&r->slot);
            }
        }
        r->owner = owner;
        if (rte != r->host_rte) {
            ioapic_rte_write(r->io, r->pin, rte);
            r->host_rte = rte;
        }
    }

    // Each goes low, as resample() lowers it, unless another of its lines is
    // still asserted: nothing else would lower it.
    for (size_t gsi = 0; gsi < route_count; gsi++) {
        if (routes[gsi].asserted && routes[gsi].irq >= 0) {
            left &= ~((uint32_t)1 << routes[gsi].irq);
        }
    }
    for (size_t irq = 0; irq < ISA_IRQS; irq++) {
        if ((left & (uint32_t)1 << irq) != 0) {
            pic_set_irq(irq, false);
        }
    }

    extint_follow(false);
    if (atomic_load_explicit(&extint_target, memory_order_relaxed) != was) {
        vlapic_extint_moved();
    }
}

static void update(void) {
    resample();
    reroute();
}

// After the 8259s changed, on any processor.
static void kick_after_update(void) {
    lint0_follow();
    struct cpu *target = atomic_load_explicit(&extint_target, memory_order_relaxed);
    if (target == NULL) {
        target = bsp;
    }
    if (atomic_load_explicit(&extint_asserted, memory_order_acquire) && target != this_cpu()) {
        vcpu_kick(target);
    }
}

void irq_host_interrupt(uint8_t vector) {
    int irq = -1;
    for (size_t i = 0; i < ISA_IRQS; i++) {
        if (irq_vectors[i] == vector) {
            irq = i;
        }
    }

    spinlock_acquire(&lock);
    bool edge = false;
    bool level = false;
    for (size_t gsi = 0; gsi < route_count; gsi++) {
        struct route *r = &routes[gsi];
        if (r->irq != irq || r->owner != OWNER_PIC) {
            continue;
        }
        if ((r->host_rte & IOAPIC_RTE_LEVEL) == 0) {
            edge = true;
            continue;
        }
        // Masked before the EOI, as the line stays asserted until the guest
        // deals with its device.
        if (!r->asserted) {
            r->asserted = true;
            asserted_inputs |= (uint32_t)1 << irq;
            r->host_rte |= IOAPIC_RTE_MASKED;
            ioapic_rte_write(r->io, r->pin, r->host_rte);
            ioapic_eoi(r->io, (uint8_t)r->host_rte);
        }
        level = true;
    }
    if (edge && irq == ISA_IRQ_TIMER && pit_tick_held(pic_in_service(ISA_IRQ_TIMER))) {
        edge = false;
    }
    bool rose = false;
    if (edge) {
        rose = pic_pulse_irq((unsigned int)irq);
    }
    if (level) {
        pic_set_irq((unsigned int)irq, true);
    }
    lapic_eoi();
    extint_follow(rose);
    spinlock_release(&lock);
    kick_after_update();
}

// As a BIOS sets the ELCR for level-triggered sources, such as the SCI.
static void elcr_init(void) {
    uint16_t elcr = 0;
    for (size_t gsi = 0; gsi < route_count; gsi++) {
        if (routes[gsi].irq >= 0 && routes[gsi].level) {
            elcr |= (uint32_t)1 << routes[gsi].irq;
        }
    }
    pic_write(PIC_ELCR_MASTER, (uint8_t)elcr);
    pic_write(PIC_ELCR_SLAVE, (uint8_t)(elcr >> 8));
}

void irq_route_pci(const struct irq_pci_line *lines, size_t count, uint16_t isa_claimed) {
    uint16_t taken = HYPERVISOR_IRQS | LEGACY_BIOS_IRQS | presented;
    // The host's IRQs that devices claim, where the guest sees them.
    for (size_t irq = 0; irq < ISA_IRQS; irq++) {
        if ((isa_claimed & (uint32_t)1 << irq) == 0) {
            continue;
        }
        uint32_t gsi = irq_isa_gsi((unsigned int)irq);
        int seen = gsi != UINT32_MAX && routes[gsi].irq >= 0 ? routes[gsi].irq : (int)irq;
        taken |= (uint16_t)((uint32_t)1 << seen);
    }
    struct acpi_fadt *fadt;
    if (uacpi_table_fadt(&fadt) == UACPI_STATUS_OK && fadt->sci_int < ISA_IRQS) {
        taken |= (uint32_t)1 << fadt->sci_int;
    }
    // rebios.ini's pci_irqs, else the period order.
    const uint8_t *order = pci_irqs;
    size_t order_size = ARRAY_COUNT(pci_irqs);
    if (core_handoff->config.pci_irq_count != 0) {
        order = core_handoff->config.pci_irqs;
        order_size = core_handoff->config.pci_irq_count;
    }
    uint8_t pool[HANDOFF_MAX_PCI_IRQS];
    size_t pool_size = 0;
    for (size_t i = 0; i < order_size; i++) {
        if ((taken & ((uint32_t)1 << order[i])) == 0) {
            pool[pool_size++] = order[i];
        }
    }
    // With none free, PCI shares those it had of old, or those pci_irqs
    // names, whatever else they carry.
    if (pool_size == 0) {
        pool_size = order == pci_irqs ? PERIOD_PCI_IRQS : order_size;
        memcpy(pool, order, pool_size);
    }

    spinlock_acquire(&lock);
    unsigned int next = 0;
    for (size_t i = 0; i < count; i++) {
        uint32_t gsi = lines[i].gsi;
        if (gsi >= route_count || routes[gsi].io == NULL || routes[gsi].irq >= 0) {
            continue;
        }
        struct route *r = &routes[gsi];
        r->irq = pool[next++ % pool_size];
        r->given = true;
        r->level = lines[i].level;
        r->active_low = lines[i].active_low;
        printf("GSI %u is ISA IRQ %d for PCI\n", gsi, r->irq);
    }
    elcr_init();
    spinlock_release(&lock);
}

int irq_isa_irq(uint32_t gsi) {
    return gsi < route_count ? routes[gsi].irq : -1;
}

uint32_t irq_isa_gsi(unsigned int irq) {
    for (size_t gsi = 0; gsi < route_count; gsi++) {
        if (routes[gsi].host_irq == (int)irq) {
            return gsi;
        }
    }
    return UINT32_MAX;
}

// The line whose interrupts reach the guest's I/O APIC entry for a GSI.
static struct route *route_at(uint32_t guest_gsi) {
    if (guest_gsi < route_count && routes[guest_gsi].guest_gsi == guest_gsi) {
        return &routes[guest_gsi];
    }
    for (size_t gsi = 0; gsi < route_count; gsi++) {
        if (routes[gsi].guest_gsi == guest_gsi) {
            return &routes[gsi];
        }
    }
    return NULL;
}

uint32_t irq_guest_gsi(uint32_t gsi) {
    return gsi < route_count ? routes[gsi].guest_gsi : gsi;
}

uint32_t irq_host_gsi(uint32_t guest_gsi) {
    struct route *r = route_at(guest_gsi);
    return r != NULL ? (uint32_t)(r - routes) : guest_gsi;
}

unsigned int irq_host_isa_irq(unsigned int irq) {
    for (size_t gsi = 0; gsi < route_count; gsi++) {
        if (routes[gsi].irq == (int)irq && routes[gsi].host_irq >= 0) {
            return (unsigned int)routes[gsi].host_irq;
        }
    }
    return irq;
}

static uint32_t sci_gsi(void) {
    uint32_t sci;
    bool active_low;
    bool level;
    if (!acpi_irq_sci(&sci, &active_low, &level)) {
        return UINT32_MAX;
    }
    return sci < ISA_IRQS ? irq_isa_gsi(sci) : sci;
}

// Whether a line has to stay where the guest sees it: the SCI's, one the
// hypervisor takes or drives, or one of the hypervisor's own ISA IRQs.
static bool line_fixed(const struct route *r, uint32_t sci) {
    return (uint32_t)(r - routes) == sci || r->handler != NULL || r->virtual_line
        || (r->irq >= 0 && (HYPERVISOR_IRQS & (uint32_t)1 << r->irq) != 0);
}

void irq_line_wired(uint32_t gsi, bool level, bool active_low) {
    if (gsi >= route_count || routes[gsi].io == NULL) {
        return;
    }
    spinlock_acquire(&lock);
    routes[gsi].level = level;
    routes[gsi].active_low = active_low;
    update();
    spinlock_release(&lock);
    kick_after_update();
}

bool irq_isa_override(unsigned int irq, uint32_t *gsi, uint16_t *flags) {
    uint32_t entry = irq_isa_gsi(irq);
    bool found = false;
    spinlock_acquire(&lock);
    for (size_t i = 0; i < route_count; i++) {
        const struct route *r = &routes[i];
        if (r->irq != (int)irq || r->guest_gsi != entry || i == entry
         || (!r->level && !r->active_low)) {
            continue;
        }
        *gsi = entry;
        *flags = (r->active_low ? ACPI_MADT_POLARITY_ACTIVE_LOW : ACPI_MADT_POLARITY_ACTIVE_HIGH)
               | (r->level ? ACPI_MADT_TRIGGERING_LEVEL : ACPI_MADT_TRIGGERING_EDGE);
        found = true;
        break;
    }
    spinlock_release(&lock);
    return found;
}

bool irq_present_isa(uint32_t gsi, unsigned int irq) {
    if (irq >= ISA_IRQS || (HYPERVISOR_IRQS & (uint32_t)1 << irq) != 0
     || (presented & (uint32_t)1 << irq) != 0) {
        return false;
    }
    presented |= (uint16_t)((uint32_t)1 << irq);
    if (gsi == UINT32_MAX) {
        return true;
    }
    uint32_t entry = irq_isa_gsi(irq);
    if (gsi >= route_count || entry == UINT32_MAX) {
        return false;
    }
    uint32_t sci = sci_gsi();
    spinlock_acquire(&lock);
    struct route *p = &routes[gsi];
    struct route *t = route_at(entry);
    bool placed = t == p;
    if (!placed && t != NULL && !line_fixed(p, sci) && !line_fixed(t, sci)) {
        int irq_was = p->irq;
        uint32_t entry_was = p->guest_gsi;
        p->irq = (int)irq;
        p->guest_gsi = entry;
        t->irq = irq_was;
        t->guest_gsi = entry_was;
        placed = true;
        update();
        printf("The guest gets GSI %u at its GSI %u, ISA IRQ %u\n", gsi, entry, irq);
        printf(
            "The guest gets GSI %u at its GSI %u, ISA IRQ %d\n",
            (uint32_t)(t - routes), entry_was, irq_was
        );
    }
    spinlock_release(&lock);
    kick_after_update();
    return placed;
}

void irq_gsi_changed(uint32_t gsi) {
    spinlock_acquire(&lock);
    // An entry made edge-triggered clears its Remote IRR, which software uses
    // as an EOI where an I/O APIC has no EOI register, as Linux 7.3.8's KVM
    // has it (arch/x86/kvm/ioapic.c, ioapic_write_indirect()).
    uint64_t vrte;
    struct route *r = route_at(gsi);
    if (r != NULL && vioapic_rte(gsi, &vrte) && (vrte & IOAPIC_RTE_LEVEL) == 0) {
        r->held = false;
        r->virtual_held = false;
    }
    update();
    spinlock_release(&lock);
    kick_after_update();
}

void irq_hpet_route_changed(void) {
    spinlock_acquire(&lock);
    update();
    spinlock_release(&lock);
    kick_after_update();
}

bool irq_pic_output(void) {
    return atomic_load_explicit(&extint_asserted, memory_order_acquire);
}

bool irq_extint_routed(void) {
    return atomic_load_explicit(&extint_target, memory_order_acquire) != NULL;
}

bool irq_extint_pending(struct vcpu *v) {
    if (!atomic_load_explicit(&extint_asserted, memory_order_acquire)) {
        return false;
    }
    return v->cpu == atomic_load_explicit(&extint_target, memory_order_relaxed)
        || vlapic_extint_open(v);
}

// An interrupt of a mirrored entry: level-triggered ones held masked at the
// host until the guest's EOI, before the processor's EOI lets the line in
// again. That EOI reaches the entry by its vector field, which AMD-Vi's
// remapping fills with an index instead: there the I/O APIC is told directly.
static void mirror_taken(void *ctx, size_t index) {
    (void)index;
    struct route *r = ctx;
    uint64_t vrte = 0;
    spinlock_acquire(&lock);
    bool deliver = r->owner == OWNER_MIRROR && vioapic_rte(r->guest_gsi, &vrte);
    bool level = deliver && (vrte & IOAPIC_RTE_LEVEL) != 0;
    if (level) {
        r->held = true;
        r->host_rte |= IOAPIC_RTE_MASKED;
        ioapic_rte_write(r->io, r->pin, r->host_rte);
        if ((uint8_t)r->host_rte != r->slot.vector) {
            ioapic_eoi(r->io, (uint8_t)r->host_rte);
        }
    }
    spinlock_release(&lock);
    if (deliver) {
        vlapic_deliver_message(
            (uint32_t)(vrte >> IOAPIC_RTE_DEST_SHIFT), (vrte & IOAPIC_RTE_LOGICAL) != 0,
            (uint32_t)(vrte & IOAPIC_RTE_DELIVERY_MASK), (uint8_t)vrte, level
        );
    }
}

void irq_mirror_eoi(uint8_t vector) {
    spinlock_acquire(&lock);
    bool released = false;
    for (size_t gsi = 0; gsi < route_count; gsi++) {
        struct route *r = &routes[gsi];
        uint64_t vrte;
        if (!vioapic_rte(r->guest_gsi, &vrte) || (uint8_t)vrte != vector) {
            continue;
        }
        if (r->held) {
            r->held = false;
            released = true;
        }
        if (r->virtual_held) {
            r->virtual_held = false;
            released = true;
        }
    }
    if (released) {
        update();
    }
    spinlock_release(&lock);
}

static void slot_release(struct irq_slot *s) {
    if (s->cpu == NULL) {
        return;
    }
    if (s->remapped) {
        remap_free(s->requester, s->remap, s->count);
        s->remapped = false;
        s->rte_set = false;
    }
    for (size_t i = 0; i < s->count; i++) {
        atomic_store_explicit(
            &slot_retired[s->cpu->index][s->vector + i], s, memory_order_release
        );
        atomic_store_explicit(
            &slot_table[s->cpu->index][s->vector + i], NULL, memory_order_release
        );
    }
    s->cpu = NULL;
}

// An aligned block of count free vectors on the processor.
static bool slot_room(struct cpu *cpu, size_t count, uint8_t *vector) {
    _Atomic(struct irq_slot *) *table = slot_table[cpu->index];
    unsigned int blocks = (SLOT_END - SLOT_FIRST) / count;
    size_t first = (slot_next[cpu->index] - SLOT_FIRST) / count;
    for (size_t n = 0; n < blocks; n++) {
        size_t base = SLOT_FIRST + (first + n) % blocks * count;
        bool free = true;
        for (size_t i = 0; i < count && free; i++) {
            free = atomic_load_explicit(&table[base + i], memory_order_relaxed) == NULL;
        }
        if (free) {
            *vector = (uint8_t)base;
            slot_next[cpu->index] = (uint8_t)(base + count >= SLOT_END
                                            ? SLOT_FIRST
                                            : base + count);
            return true;
        }
    }
    return false;
}

static bool slot_usable(struct cpu *cpu) {
    return cpu != NULL && cpu->vcpu != NULL && cpu->apic_id <= XAPIC_MAX_ID;
}

bool irq_slot_place(struct irq_slot *s, struct cpu *cpu, size_t count) {
    spinlock_acquire(&slot_lock);
    slot_release(s);
    struct cpu *where = NULL;
    uint8_t vector = 0;
    if (slot_usable(cpu) && slot_room(cpu, count, &vector)) {
        where = cpu;
    }
    for (size_t i = 0; where == NULL && i < smp_cpu_count(); i++) {
        struct cpu *c = smp_cpu(i);
        if (slot_usable(c) && slot_room(c, count, &vector)) {
            where = c;
        }
    }
    int remap = -1;
    if (where != NULL && remap_on() && (remap = remap_alloc(s->requester, count)) < 0) {
        where = NULL;
    }
    if (where != NULL) {
        s->cpu = where;
        s->vector = vector;
        s->count = (uint8_t)count;
        s->remapped = remap >= 0;
        s->remap = (uint16_t)remap;
        s->rte_set = false;
        for (size_t i = 0; i < count; i++) {
            atomic_store_explicit(&slot_table[where->index][vector + i], s, memory_order_release);
        }
    }
    spinlock_release(&slot_lock);
    return where != NULL;
}

bool irq_slot_fixed(struct irq_slot *s, struct cpu *cpu, uint8_t vector) {
    if (s->cpu == cpu && s->vector == vector && s->count == 1) {
        return true;
    }
    spinlock_acquire(&slot_lock);
    if (s->remapped) {
        remap_free(s->requester, s->remap, s->count);
        s->remapped = false;
    }
    int remap = remap_on() ? remap_alloc(s->requester, 1) : -1;
    bool ok = !remap_on() || remap >= 0;
    s->cpu = ok ? cpu : NULL;
    s->vector = vector;
    s->count = 1;
    s->remapped = remap >= 0;
    s->remap = (uint16_t)remap;
    s->rte_set = false;
    spinlock_release(&slot_lock);
    return ok;
}

void irq_slot_free(struct irq_slot *s) {
    spinlock_acquire(&slot_lock);
    slot_release(s);
    spinlock_release(&slot_lock);
}

// Compatibility format, fixed and edge-triggered to the processor (SDM
// 325462-093 Vol. 3A, 13.11). Where remapped, the entries say where the
// vectors are.
void irq_slot_message(struct irq_slot *s, uint32_t *address, uint32_t *data) {
    if (s->remapped) {
        irq_slot_route(s, NULL, 0);
        remap_message(s->requester, s->remap, address, data);
        return;
    }
    *address = MSI_ADDRESS_BASE | s->cpu->apic_id << MSI_ADDRESS_DEST_SHIFT;
    *data = s->vector;
}

void irq_slot_route(struct irq_slot *s, const struct remap_target *target, uint8_t vector) {
    for (size_t i = 0; s->remapped && i < s->count; i++) {
        uint16_t index = (uint16_t)(s->remap + i);
        if (target == NULL || !remap_post(s->requester, index, (uint8_t)(vector + i), target)) {
            remap_set(s->requester, index, s->cpu->apic_id, (uint8_t)(s->vector + i), false);
        }
    }
}

uint64_t irq_slot_rte(struct irq_slot *s, bool level, bool active_low) {
    if (s->remapped) {
        if (!s->rte_set || s->rte_level != level) {
            remap_set(s->requester, s->remap, s->cpu->apic_id, s->vector, level);
            s->rte_set = true;
            s->rte_level = level;
        }
        return remap_rte(s->requester, s->remap, s->vector, level, active_low);
    }
    return s->vector | (uint64_t)s->cpu->apic_id << IOAPIC_RTE_DEST_SHIFT
         | (level ? IOAPIC_RTE_LEVEL : 0) | (active_low ? IOAPIC_RTE_ACTIVE_LOW : 0);
}

bool irq_slot_interrupt(uint8_t vector) {
    size_t cpu = this_cpu()->index;
    struct irq_slot *s = atomic_load_explicit(&slot_table[cpu][vector], memory_order_acquire);
    // A function may have sent its message just before the guest masked it.
    if (s == NULL) {
        s = atomic_exchange_explicit(&slot_retired[cpu][vector], NULL, memory_order_acquire);
    }
    if (s == NULL) {
        return false;
    }
    s->taken(s->ctx, vector & (s->count - (uint32_t)1));
    lapic_eoi();
    return true;
}

bool irq_remote_irr(uint32_t gsi) {
    struct route *r = route_at(gsi);
    if (r == NULL) {
        return false;
    }
    return atomic_load_explicit((_Atomic(bool) *)&r->held, memory_order_acquire)
        || atomic_load_explicit((_Atomic(bool) *)&r->virtual_held, memory_order_acquire);
}

void irq_take_host_line(uint32_t gsi, void (*handler)(void *ctx), void *ctx) {
    if (gsi >= route_count || routes[gsi].io == NULL) {
        printf("No host line for GSI %u\n", gsi);
        return;
    }
    spinlock_acquire(&lock);
    routes[gsi].handler = handler;
    routes[gsi].handler_ctx = ctx;
    update();
    spinlock_release(&lock);
}

void irq_device_interrupt(void) {
    spinlock_acquire(&lock);
    for (size_t gsi = 0; gsi < route_count; gsi++) {
        struct route *r = &routes[gsi];
        if (r->handler == NULL) {
            continue;
        }
        // Masked while its handler runs, as a level-triggered line stays
        // asserted until the handler has dealt with its device.
        ioapic_rte_write(r->io, r->pin, r->host_rte | IOAPIC_RTE_MASKED);
        if ((r->host_rte & IOAPIC_RTE_LEVEL) != 0) {
            ioapic_eoi(r->io, (uint8_t)r->host_rte);
        }
    }
    lapic_eoi();
    spinlock_release(&lock);

    for (size_t gsi = 0; gsi < route_count; gsi++) {
        if (routes[gsi].handler != NULL) {
            routes[gsi].handler(routes[gsi].handler_ctx);
        }
    }

    spinlock_acquire(&lock);
    for (size_t gsi = 0; gsi < route_count; gsi++) {
        struct route *r = &routes[gsi];
        if (r->handler != NULL) {
            ioapic_rte_write(r->io, r->pin, r->host_rte);
        }
    }
    spinlock_release(&lock);
}

void irq_give_gsi(uint32_t gsi) {
    if (gsi >= route_count) {
        return;
    }
    spinlock_acquire(&lock);
    routes[gsi].given = true;
    update();
    spinlock_release(&lock);
    kick_after_update();
}

void irq_give_device_lines(void) {
    uint32_t sci = sci_gsi();
    size_t count;
    const struct acpi_irq_device_line *lines = acpi_irq_device_lines(&count);
    spinlock_acquire(&lock);
    for (size_t i = 0; i < count; i++) {
        const struct acpi_irq_device_line *l = &lines[i];
        uint32_t gsi = l->line;
        if (!l->gsi) {
            gsi = l->line < ISA_IRQS ? irq_isa_gsi(l->line) : UINT32_MAX;
        }
        if (gsi >= route_count || gsi == sci || routes[gsi].io == NULL) {
            continue;
        }
        struct route *r = &routes[gsi];
        if (r->irq >= 0 && (HYPERVISOR_IRQS & (uint32_t)1 << r->irq) != 0) {
            continue;
        }
        r->given = true;
        // An Extended Interrupt descriptor says how the 8259 path senses a
        // line in the ISA range, and the guest's ELCR follows, while the MADT
        // does for an IRQ descriptor's, as Linux 7.3.8's
        // acpi_dev_get_irqresource() takes them.
        if (l->gsi && r->irq >= 0) {
            r->level = l->level;
            r->active_low = l->active_low;
        }
        printf("GSI %u is %.4s's\n", gsi, uacpi_namespace_node_name(l->node).text);
    }
    update();
    spinlock_release(&lock);
    kick_after_update();
}

void irq_give_isa_line(unsigned int irq) {
    uint32_t gsi = irq_isa_gsi(irq);
    if (gsi != UINT32_MAX) {
        irq_give_gsi(gsi);
    }
}

void irq_virtual_line(uint32_t gsi, bool asserted) {
    if (gsi >= route_count) {
        return;
    }
    spinlock_acquire(&lock);
    struct route *r = &routes[gsi];
    r->virtual_line = true;
    r->virtual_asserted = asserted;
    update();
    spinlock_release(&lock);
    kick_after_update();
}

static bool isa_apic_entry(unsigned int irq, uint64_t *vrte) {
    uint32_t gsi = irq_isa_gsi(irq);
    return gsi != UINT32_MAX && vioapic_rte(gsi, vrte) && (*vrte & IOAPIC_RTE_MASKED) == 0
        && (*vrte & IOAPIC_RTE_DELIVERY_MASK) != IOAPIC_RTE_DELIVERY_EXTINT;
}

static void isa_apic_deliver(uint64_t vrte) {
    vlapic_deliver_message(
        (uint32_t)(vrte >> IOAPIC_RTE_DEST_SHIFT), (vrte & IOAPIC_RTE_LOGICAL) != 0,
        (uint32_t)(vrte & IOAPIC_RTE_DELIVERY_MASK), (uint8_t)vrte, false
    );
}

bool irq_tick_in_service(void) {
    uint64_t vrte = 0;
    spinlock_acquire(&lock);
    bool in_service = !isa_apic_entry(ISA_IRQ_TIMER, &vrte) && pic_in_service(ISA_IRQ_TIMER);
    spinlock_release(&lock);
    return in_service;
}

void irq_isa_pulse(unsigned int irq) {
    spinlock_acquire(&lock);
    uint64_t vrte = 0;
    bool apic = isa_apic_entry(irq, &vrte);
    // The line reaches the 8259 as well as the I/O APIC, as on a PC.
    extint_follow(pic_pulse_irq(irq));
    spinlock_release(&lock);
    if (apic) {
        isa_apic_deliver(vrte);
    }
    kick_after_update();
}

void irq_isa_set(unsigned int irq, bool level) {
    if (irq >= ISA_IRQS) {
        return;
    }
    uint16_t bit = (uint16_t)((uint32_t)1 << irq);
    spinlock_acquire(&lock);
    bool rise = level && (isa_levels & bit) == 0;
    isa_levels = (uint16_t)(level ? isa_levels | bit : isa_levels & ~bit);
    uint64_t vrte = 0;
    bool apic = isa_apic_entry(irq, &vrte);
    pic_set_irq(irq, level);
    extint_follow(false);
    spinlock_release(&lock);
    if (apic && rise) {
        isa_apic_deliver(vrte);
    }
    kick_after_update();
}

uint8_t irq_extint_acknowledge(void) {
    spinlock_acquire(&lock);
    bool ticking = pic_in_service(ISA_IRQ_TIMER);
    uint8_t vector = pic_acknowledge();
    if (!ticking && pic_in_service(ISA_IRQ_TIMER)) {
        pit_tick_begun();
    }
    extint_follow(false);
    spinlock_release(&lock);
    lint0_follow();
    return vector;
}

static void pic_access(
    struct vcpu *v,
    void *ctx,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    (void)v;
    (void)size;
    uint16_t port = (uint16_t)((uint16_t)(uintptr_t)ctx + offset);
    spinlock_acquire(&lock);
    bool in_use = pic_in_use();
    uint16_t elcr = pic_elcr();
    if (in) {
        *value = (*value & ~(uint32_t)0xff) | pic_read(port);
    } else {
        bool ticking = pic_in_service(ISA_IRQ_TIMER);
        pic_write(port, (uint8_t)*value);
        if (ticking && !pic_in_service(ISA_IRQ_TIMER)) {
            pit_tick_ended();
        }
    }
    // The routes depend on the 8259s only through whether software uses them,
    // the ELCR, and the lines that resample() lowers, and an access changes no
    // input that the hypervisor drives: one that changes none of these, as an
    // EOI mostly does, leaves the routes as they are.
    if (resample() || pic_in_use() != in_use || pic_elcr() != elcr) {
        reroute();
    } else {
        extint_follow(false);
    }
    spinlock_release(&lock);
    kick_after_update();
}

// Whether the MADT says the machine has the PC/AT's 8259s, which then are to
// be masked for the I/O APICs (ACPI 6.6, Table 5.20).
static bool host_has_8259s(void) {
    struct uacpi_table table;
    if (!acpi_tables_ready()
     || uacpi_table_find_by_signature(ACPI_MADT_SIGNATURE, &table) != UACPI_STATUS_OK) {
        return false;
    }
    const struct acpi_madt *madt = table.ptr;
    bool pcat_compat = (madt->flags & ACPI_PCAT_COMPAT) != 0;
    uacpi_table_unref(&table);
    return pcat_compat;
}

void irq_init(void) {
    bsp = this_cpu();
    // The guest's 8259s stand in for the host's from now on.
    if (host_has_8259s()) {
        outb(PIC_MASTER_DATA, 0xff);
        outb(PIC_SLAVE_DATA, 0xff);
    }
    uacpi_status status = uacpi_set_interrupt_model(UACPI_INTERRUPT_MODEL_IOAPIC);
    if (status != UACPI_STATUS_OK) {
        printf("Cannot put the firmware in APIC mode: %s\n", uacpi_status_to_string(status));
    }

    routes_init();
    // Lines no ISA IRQ stands for are PCI devices', which the guest gets.
    for (size_t gsi = 0; gsi < route_count; gsi++) {
        routes[gsi].given = routes[gsi].irq < 0;
    }
    pic_reset();
    elcr_init();
    slot_table = kmalloc(smp_cpu_count() * sizeof(*slot_table));
    slot_retired = kmalloc(smp_cpu_count() * sizeof(*slot_retired));
    slot_next = kmalloc(smp_cpu_count());
    memset(slot_next, SLOT_FIRST, smp_cpu_count());

    static const uint16_t ports[] = { PIC_MASTER_CMD, PIC_SLAVE_CMD, PIC_ELCR_MASTER };
    for (size_t i = 0; i < ARRAY_COUNT(ports); i++) {
        struct io_handler handler = {
            .base = ports[i],
            .count = 2,
            .access = pic_access,
            .ctx = (void *)(uintptr_t)ports[i],
            .bytes = true
        };
        io_register(&handler);
    }
}

void irq_wake(void) {
    if (host_has_8259s()) {
        outb(PIC_MASTER_DATA, 0xff);
        outb(PIC_SLAVE_DATA, 0xff);
    }
    spinlock_acquire(&lock);
    for (size_t gsi = 0; gsi < route_count; gsi++) {
        struct route *r = &routes[gsi];
        r->asserted = false;
        r->held = false;
        r->virtual_held = false;
        r->virtual_edge_seen = false;
    }
    pic_reset();
    elcr_init();
    update();
    spinlock_release(&lock);
    kick_after_update();
}
