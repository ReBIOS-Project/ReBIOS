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

#ifndef VIRT__EVENT_H
#define VIRT__EVENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdnoreturn.h>
#include <virt/vcpu.h>

// Notes the event whose delivery the exit cut short, before the exit is
// handled.
void event_exit(struct vcpu *v);

// Sets up what the guest gets on the coming entry, after the exit is handled,
// or an entry that delivers nothing and asks for no window to deliver in.
void event_entry(struct vcpu *v);
void event_hold(struct vcpu *v);
// As event_entry(), delivering NMIs and interrupts only where told to, for an
// entry that runs the guest's guest: what it does not take as exits, the
// processor would deliver to it.
void event_entry_for(struct vcpu *v, bool nmis, bool interrupts);

// An NMI of the machine's that made the guest exit.
void event_nmi(struct vcpu *v);
// An NMI that a local APIC of the guest's sent the processor, with the vector
// that its message or LVT entry gave it, or none where negative.
void event_nmi_sent(struct cpu *cpu, int vector);
// The NMI-source bitmap's bit for an NMI of the vector, or of none where
// negative.
uint16_t event_nmi_source(int vector);
// Whether an NMI waits for the vCPU, its own or one that came to its
// processor.
bool event_nmi_waiting(struct vcpu *v);
// Makes the NMIs that came to the vCPU's processor the vCPU's own.
void event_nmi_collect(struct vcpu *v);
// Takes the vCPU's NMI for delivery, returning what the delivery reports of
// its sources.
uint64_t event_nmi_take(struct vcpu *v);

// Whether the guest can take an interrupt now.
bool event_interruptible(struct vcpu *v);

// Whether something ends a HLT: an NMI, an INIT, or an interrupt the guest
// takes; for a wait that masked interrupts end too, any interrupt.
bool event_halt_ends(struct vcpu *v);
bool event_wait_ends(struct vcpu *v, bool masked);

// Takes back what event_entry() set up, for an entry that did not happen.
void event_cancel(struct vcpu *v);

// Drops the events not yet delivered, as an INIT does: what the exit's handler
// injected, a delivery an exit cut short, and NMIs not yet taken, as Linux
// 7.3.8's KVM drops its queued exceptions, interrupts, and NMIs at an INIT
// (kvm_vcpu_reset()).
void event_drop(struct vcpu *v);

// An interrupt the processor took, which all make the guest exit.
void event_interrupt(uint8_t vector);

// Whether the exit cut an event's delivery short, so that what it reports
// happened delivering the event rather than running an instruction.
bool event_cut_short(struct vcpu *v);
// Delivers such an event, an interrupt or an exception, as a real-mode
// processor does, through what memory is to the hypervisor's emulation, as
// where it reached emulated memory: false where it cannot.
bool event_deliver_real_mode(struct vcpu *v);
// The same for the software interrupt or exception that the instruction of
// length bytes at RIP raises, its frame returning past the instruction: false
// outside real mode, or where it cannot.
bool event_raise_real_mode(struct vcpu *v, uint8_t vector, size_t length);
// Stops the machine for an event cut short at gpa that it cannot deliver.
noreturn void event_undeliverable(struct vcpu *v, uintptr_t gpa);

#endif
