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

#ifndef VIRT__VLAPIC_H
#define VIRT__VLAPIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <virt/vcpu.h>

struct remap_target;

// Vectors the hypervisor takes its own interrupts on at the processor's local
// APIC, which guests use for none of their MSIs and I/O APIC entries: from the
// first, one for each of AMD's extended LVT entries.
#define VLAPIC_EILVT_VECTOR 0xf0
#define VLAPIC_PERF_VECTOR 0xf8
#define VLAPIC_THERMAL_VECTOR 0xf9
#define VLAPIC_NESTED_POSTED_VECTOR 0xfa
#define VLAPIC_POSTED_VECTOR 0xfb
#define VLAPIC_DEVICE_VECTOR 0xfc
#define VLAPIC_KICK_VECTOR 0xfd
#define VLAPIC_TIMER_VECTOR 0xfe
#define VLAPIC_SPURIOUS_VECTOR 0xff

// Where the guest's local APICs are until it moves them, as on a PC.
#define VLAPIC_DEFAULT_BASE ((uint64_t)0xfee00000)

// Each vCPU's local APIC is emulated, on the processor's, which the hypervisor
// keeps for itself: x2APIC mode where the processor has it, xAPIC mode always.
// Needs virt_init().
void vlapic_init(void);
// What the processor's local APIC has, read on it.
void vlapic_cpu_init(struct cpu *cpu);
// What depends on every processor's, once they all started.
void vlapic_cpus_started(void);

// A vCPU's local APIC: the boot processor's as a legacy BIOS hands it over,
// set up as the processor's local APIC is when this is called, the others' as
// after INIT.
void vlapic_create(struct vcpu *v);
// The vCPU's local APIC as at power-on, as at its creation.
void vlapic_power_on(struct vcpu *v);
// The state INIT leaves the local APIC in.
void vlapic_reset(struct vcpu *v);

// The local APIC's MSRs: return false for others, and set *fault where the
// access raises #GP.
bool vlapic_rdmsr(struct vcpu *v, uint32_t msr, uint64_t *value, bool *fault);
bool vlapic_wrmsr(struct vcpu *v, uint32_t msr, uint64_t value, bool *fault);

// Whether the CPUID APIC flag shows.
bool vlapic_enabled(struct vcpu *v);
// The guest-physical page of the vCPU's local APIC in xAPIC mode.
uint64_t vlapic_page(struct vcpu *v);
// The TPR as CR8 reads and writes it, in bits 3:0 (SDM 325462-093 Vol. 3A,
// 13.8.6.1).
uint32_t vlapic_cr8(struct vcpu *v);
void vlapic_set_cr8(struct vcpu *v, uint32_t value);
// The page VMX virtualises the local APIC's page on, or 0.
uintptr_t vlapic_access_address(void);
// Whether host memory is the page the processor virtualises the local APIC's
// page on, which only VMCS01's controls give a meaning.
bool vlapic_access_page(uintptr_t hpa);

// A fixed interrupt for the vCPU, from any processor.
void vlapic_accept(struct vcpu *v, uint8_t vector, bool level);
// An interrupt the hypervisor sends as an I/O APIC entry would, to the vCPUs
// an 8-bit destination names, or to one of them for lowest priority.
void vlapic_deliver_external(uint32_t dest, bool logical, uint8_t vector, bool level, bool lowest);
// An interrupt message as an I/O APIC entry or an MSI the guest programmed
// says it, mode as the interrupt command register has it, to the vCPUs an
// 8-bit destination names: fixed, or lowest priority, NMI, and INIT.
void vlapic_deliver_message(
    uint32_t dest,
    bool logical,
    uint32_t mode,
    uint8_t vector,
    bool level
);
// A message-signalled interrupt the guest programmed, as the APIC bus takes
// it.
void vlapic_deliver_msi(uint32_t address, uint32_t data);
// Where the IOMMUs can post such a message's count vectors to, doing what
// vlapic_deliver_msi() does, or false; and whether the vCPU changed what
// decides that since the last call.
bool vlapic_post_target(
    uint32_t address,
    uint32_t data,
    size_t count,
    struct remap_target *target
);
bool vlapic_post_changed(struct vcpu *v);
// The notification of a posted-interrupt descriptor, as the vCPU's local APIC
// sends it: a fixed interrupt to the descriptor's physical destination.
void vlapic_notify(struct vcpu *from, uint32_t destination, uint8_t vector);
// The processor of the first vCPU an 8-bit destination names, or NULL.
struct cpu *vlapic_target(uint32_t dest, bool logical);
struct cpu *vlapic_msi_target(uint32_t address);
// The processor's timer, which is the hypervisor's, fired.
void vlapic_timer_fired(struct vcpu *v);
// Carries out what is due on the vCPU's local APIC timer, and arms the
// processor's for what comes next of that and, on the boot processor, of the
// hypervisor's own timers.
void vlapic_timer_program(struct vcpu *v);
// Arms the processor's timer for the end of its slice too, while threads run.
void vlapic_timer_slice(struct vcpu *v);
// The IA32_TSC_DEADLINE MSR, as the guest's TSC has it.
uint64_t vlapic_tsc_deadline(struct vcpu *v);
void vlapic_tsc_deadline_set(struct vcpu *v, uint64_t deadline);
// The vCPU's TSC offset changed, under the deadline where the guest's TSC has
// it.
void vlapic_tsc_offset_changed(struct vcpu *v);
// The processor's thermal interrupt, which the vCPU's thermal entry asks for,
// came.
void vlapic_thermal_fired(struct vcpu *v);
// The processor's performance monitoring interrupt, which the vCPU's entry for
// it asks for, came.
void vlapic_perf_fired(struct vcpu *v);
// The processor's interrupt for one of its extended LVT entries, which the
// vCPU's entry asks for, came.
void vlapic_eilvt_fired(struct vcpu *v, size_t entry);

// The vector of the interrupt the vCPU takes next, or -1, and taking it.
int vlapic_pending(struct vcpu *v);
void vlapic_take(struct vcpu *v, uint8_t vector);
// Taking it and ending it at once, as posted-interrupt processing does with
// its notification (SDM 325462-093 Vol. 3C, 32.6).
void vlapic_dismiss(struct vcpu *v, uint8_t vector);
// The priority class of a requested interrupt that only the TPR holds back, or
// -1.
int vlapic_tpr_held(struct vcpu *v);
// Both at once: vlapic_pending(), and where it is -1, vlapic_tpr_held() in
// held.
int vlapic_pending_held(struct vcpu *v, int *held);
// Whether the 8259's interrupts reach the vCPU through LINT0.
bool vlapic_extint_open(struct vcpu *v);
// The 8259's output rose at the vCPU's LINT0, which takes it as an NMI or a
// vector where its entry asks for one.
void vlapic_lint0_rose(struct vcpu *v);
// An NMI of the machine's, which came on its NMI pins.
void vlapic_machine_nmi(struct vcpu *v);

// Whether the processor delivers the vCPU's interrupts from its local APIC
// itself, which then only need putting in its registers.
bool vlapic_virtual_delivery(struct vcpu *v);
// The guest ended a level-triggered interrupt the processor delivered.
void vlapic_eoi_exit(struct vcpu *v, uint8_t vector);
// The guest wrote a register with side effects at a page offset, with the
// value already in place.
void vlapic_apic_write(struct vcpu *v, uint32_t offset);
// Whether AVIC may run the local APICs, once every processor started.
bool vlapic_avic_supported(void);
// AVIC's exits: an IPI it could not complete, and an access it does not
// accelerate (APM 24593 rev. 3.45, 15.29.9).
void vlapic_avic_ipi_exit(struct vcpu *v, uint64_t info1, uint64_t info2);
void vlapic_avic_access_exit(struct vcpu *v, uint64_t info1);
// The I/O APIC entry for the 8259 changed, which decides whether AVIC can run
// the local APICs.
void vlapic_extint_moved(void);
// Whether any vCPU has SVM of its own enabled changed, which AVIC cannot run
// with.
void vlapic_nested_changed(void);
// Before the vCPU's events are seen to, as its local APIC's mode may change.
void vlapic_prepare_entry(struct vcpu *v);
// The vCPU waits in the hypervisor for its HLT to end, or no longer does.
void vlapic_halt(struct vcpu *v, bool halting);
// On the boot processor, which the IOMMUs interrupt on VLAPIC_KICK_VECTOR for
// what they log: wakes the vCPUs they posted interrupts for while those did
// not run.
void vlapic_posted_log(void);

// The TPR, which the guest also changes through CR8 without exits, kept in
// step around entries.
void vlapic_before_entry(struct vcpu *v);
void vlapic_after_exit(struct vcpu *v);
// At each exit from VMCS01: takes back from the processor's guest timer the
// deadline it has, which the guest's writes and the timer's events change.
void vlapic_vtimer_exited(struct vcpu *v);

#endif
