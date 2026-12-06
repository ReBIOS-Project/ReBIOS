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

#ifndef VIRT__IRQ_H
#define VIRT__IRQ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/cpu.h>
#include <virt/vcpu.h>

struct remap_target;

// The host's interrupts reach the guest through its virtual 8259s and I/O
// APICs: puts the host in APIC mode for good, masks its 8259s, and routes the
// ISA IRQs as the MADT has them. Needs vioapic_init().
void irq_init(void);
// After the machine slept: its 8259s masked again, and the guest's as a reset
// and its BIOS leave them, with nothing of its own interrupts in service.
// After vioapic_wake().
void irq_wake(void);

// Whether the hypervisor takes the host's interrupts on a vector, and one it
// took, which it EOIs.
bool irq_host_vector(uint8_t vector);
void irq_host_interrupt(uint8_t vector);

// A GSI PCI devices interrupt on, as the ACPI namespace has it in APIC mode.
struct irq_pci_line {
    uint32_t gsi;
    bool level;
    bool active_low;
};

// Has the guest's 8259s see each GSI PCI devices use on an ISA IRQ: one of
// those neither ISA devices (isa_claimed, bit n for the host's IRQ n, and
// those irq_present_isa() gave), the SCI, nor the hypervisor's own devices
// use, in turn, so that as few GSIs share one as can be. Before the guest
// runs.
void irq_route_pci(const struct irq_pci_line *lines, size_t count, uint16_t isa_claimed);

// The ISA IRQ the guest's 8259s see a GSI's interrupts on, or -1.
int irq_isa_irq(uint32_t gsi);
// The GSI of one of the host's ISA IRQs, as the MADT overrides it, or
// UINT32_MAX.
uint32_t irq_isa_gsi(unsigned int irq);
// The guest's I/O APIC entry that a GSI's interrupts reach, and the GSI whose
// interrupts reach an entry of the guest's: the same GSI, but for lines that
// irq_present_isa() moved.
uint32_t irq_guest_gsi(uint32_t gsi);
uint32_t irq_host_gsi(uint32_t guest_gsi);
// The host's ISA IRQ whose interrupts the guest sees on an ISA IRQ of its own,
// or that IRQ where none are.
unsigned int irq_host_isa_irq(unsigned int irq);

// Has the guest see a GSI's interrupts on an ISA IRQ, at its 8259 input and at
// the I/O APIC entry that the MADT gives the IRQ, as an ISA device's are: the
// line the guest saw there goes where the GSI's was. Keeps the IRQ from PCI,
// for a device without a line, gsi UINT32_MAX, too. False where another device
// was put on the IRQ first, or where either line is the SCI's, the
// hypervisor's, or one it drives. Before irq_give_device_lines().
bool irq_present_isa(uint32_t gsi, unsigned int irq);
// Where irq_present_isa() put a line that is level triggered or active low,
// unlike an ISA IRQ's, on an ISA IRQ: the guest's entry for it and its MPS
// INTI flags (ACPI 6.6, Table 5.26), which the guest's MADT and MP table give
// that IRQ, as firmware gives them where a line is not wired as ISA has it.
// False otherwise.
bool irq_isa_override(unsigned int irq, uint32_t *gsi, uint16_t *flags);

// After the guest changed an I/O APIC entry.
void irq_gsi_changed(uint32_t gsi);
// After the guest's HPET took IRQs 0 and 8 or gave them back to the 8254 and
// the RTC (hpet_replaces_pit()).
void irq_hpet_route_changed(void);

// Whether the guest's 8259 interrupts the vCPU, through LINT0 or an I/O APIC
// ExtINT entry, and the interrupt acknowledge that answers it.
bool irq_extint_pending(struct vcpu *v);
uint8_t irq_extint_acknowledge(void);
// Whether an I/O APIC entry delivers the 8259's interrupts.
bool irq_extint_routed(void);
// Whether the 8259's output, which reaches every LINT0, is asserted.
bool irq_pic_output(void);
// Whether IRQ 0 goes through the 8259 and is in service there.
bool irq_tick_in_service(void);

// The guest's EOI of a vector, which its level-triggered I/O APIC entries of
// the vector wait for, masked at the host, their Remote IRR set.
void irq_mirror_eoi(uint8_t vector);
bool irq_remote_irr(uint32_t gsi);

// A block of the hypervisor's vectors on one processor that interrupts the
// guest programmed arrive on, so that none lands on a vector the hypervisor
// uses: an MSI's, an MSI-X entry's, or an I/O APIC entry's.
struct irq_slot {
    // Where the block is, NULL if nowhere.
    struct cpu *cpu;
    uint8_t vector;
    // A power of two, which the block is aligned to.
    size_t count;
    // Whether interrupt remapping entries [remap, remap + count) back the
    // block, for messages carrying the requester ID requester (-1 where none
    // is known).
    bool remapped;
    uint16_t remap;
    int32_t requester;
    // Whether irq_slot_rte() set the remapping entry since it was allocated,
    // and for which trigger mode, as each rerouting asks for it again.
    bool rte_set;
    bool rte_level;
    // Called on the processor that took one of the vectors, before its EOI,
    // with the vector's index in the block.
    void (*taken)(void *ctx, size_t index);
    void *ctx;
};

// Gives the slot count vectors on a processor whose APIC ID a message in
// compatibility format can name, on cpu if it has room, freeing those the slot
// had; false where no processor has room.
bool irq_slot_place(struct irq_slot *s, struct cpu *cpu, size_t count);
void irq_slot_free(struct irq_slot *s);
// A vector the hypervisor keeps for a source of its own, outside the slots':
// false where interrupt remapping has no entry for it.
bool irq_slot_fixed(struct irq_slot *s, struct cpu *cpu, uint8_t vector);
// The message a source sends for the slot's first vector, which a source of
// several puts its vector's index in the low bits of data of.
void irq_slot_message(struct irq_slot *s, uint32_t *address, uint32_t *data);
// Where the IOMMUs send a remapped slot's messages: posted to a vCPU, as the
// vectors from vector on, where they can, or for NULL to the slot's own
// vectors, as irq_slot_message() has them.
void irq_slot_route(struct irq_slot *s, const struct remap_target *target, uint8_t vector);
// An I/O APIC entry for the slot's vector, with the line's trigger mode and
// polarity.
uint64_t irq_slot_rte(struct irq_slot *s, bool level, bool active_low);
// Whether a slot holds the vector the processor took, which it then took.
bool irq_slot_interrupt(uint8_t vector);

// Takes the host's line of a GSI for the hypervisor: its interrupts call
// handler on the boot processor, with the line masked until handler returns.
void irq_take_host_line(uint32_t gsi, void (*handler)(void *ctx), void *ctx);
// An interrupt on VLAPIC_DEVICE_VECTOR.
void irq_device_interrupt(void);

// An edge of an ISA device the hypervisor provides, which reaches the guest's
// I/O APIC entry for the IRQ, while unmasked, else its 8259 input. The host's
// line stays, for what else may drive it.
void irq_isa_pulse(unsigned int irq);
// A change of the level of such a device's line: its 8259 input has the level,
// and a rise reaches the I/O APIC entry for the IRQ, while unmasked.
void irq_isa_set(unsigned int irq, bool level);

// Lets the host's line reach the guest: one that an ISA IRQ stands for stays
// masked at the host unless a legacy device the guest gets has it.
void irq_give_gsi(uint32_t gsi);
// The trigger mode and polarity of a GSI's line, as a device's descriptor of
// it says.
void irq_line_wired(uint32_t gsi, bool level, bool active_low);
void irq_give_isa_line(unsigned int irq);

// Lets the lines of the namespace's devices that acpi_irq_device_lines() gives
// reach the guest, but for the hypervisor's ISA IRQs and the SCI. Before
// irq_route_pci(), which sets the guest's ELCR from them too.
void irq_give_device_lines(void);

// The level of a line the hypervisor drives for the guest on a GSI, which
// reaches the guest's I/O APIC entry or 8259 input for the GSI as a device's
// level-triggered line would.
void irq_virtual_line(uint32_t gsi, bool asserted);

#endif
