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

#ifndef VIRT__MSR_H
#define VIRT__MSR_H

#include <stdbool.h>
#include <stdint.h>

struct vcpu;

// Clears the CPUID limit and the XD disable Intel's firmware may have set in
// the boot processor's IA32_MISC_ENABLE, before anything reads CPUID's leaves
// past 2, as Linux 7.3.8's intel_unlock_cpuid_leafs() does; the AP start-up
// code clears them on the other processors. Each keeps what its firmware set.
void msr_misc_enable_clear(void);

// The guest gets copies of the MSRs, or of their bits, that would change the
// processor under the hypervisor too. Needs virt_init(), cpu_tables_load(),
// and msr_misc_enable_clear().
void msr_init(void);
void msr_vcpu_init(struct vcpu *v);
// Reads what each processor has of the MSRs the guest gets as it first starts,
// with the intercepts it needs, and sets it up as it starts: on AMD's Zen, the
// TSC held at P0's current frequency.
void msr_cpu_init(void);

// Whether msr is one the guest has a copy of; fault is set if the access
// raises #GP.
bool msr_rdmsr(struct vcpu *v, uint32_t msr, uint64_t *value, bool *fault);
bool msr_wrmsr(struct vcpu *v, uint32_t msr, uint64_t value, bool *fault);

// Turns AMD's counters whose host/guest-only field the guest set on or off for
// the vCPU's mode, as it enters or leaves its guest's guest or its EFER.SVME
// changes.
void msr_amd_counters_mode(struct vcpu *v);

// The bits of the guest's AMD HWCR that what ReBIOS carries out follows:
// MONITOR and MWAIT disabled, #GP on single I/O accesses to ports CF8h-CFFh,
// FERR# on x87 errors with CR0.NE set, and no 32-bit address wrap. False on
// Intel's processors.
bool msr_monitor_disabled(struct vcpu *v);
bool msr_config_io_faults(struct vcpu *v);
bool msr_ferr_on_ne(struct vcpu *v);
bool msr_wrap32_disabled(struct vcpu *v);

// Whether the guest's accesses to an MSR no module handles reach the
// processor: for MSRs the hypervisor knows, of the processor's model, as safe
// to give the guest; the others raise #GP as on a processor without them. The
// init lets the boot processor's reach it without exits, once the modules have
// chosen theirs (after nvmx_init()), but for those that the processors started
// after it lack.
bool msr_allowed(uint32_t msr);
void msr_allowed_init(void);

#endif
