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

#ifndef VIRT__MTRR_H
#define VIRT__MTRR_H

#include <stdbool.h>
#include <stdint.h>

#define MTRR_FIXED_COUNT 11
#define MTRR_VARIABLE_COUNT 8

struct vcpu;

// The guest gets MTRRs of its own, which describe its memory, not the host's.
// The processor applies no MTRRs to guest-physical addresses (SDM 325462-093
// Vol. 3C, 31.3.7.2; APM 24593 rev. 3.46, 15.25.9): the memory types of EPT's
// and nested paging's leaves stand for them, as both mean them to (gpt.c).
// Needs virt_init().
void mtrr_init(void);

// Write-back, as a BIOS leaves them, but for the VGA window and the PCI hole.
// Needs layout_init().
void mtrr_vcpu_init(struct vcpu *v);

// Whether msr is one of the MTRRs; fault is set if the access raises #GP.
bool mtrr_rdmsr(struct vcpu *v, uint32_t msr, uint64_t *value, bool *fault);
bool mtrr_wrmsr(struct vcpu *v, uint32_t msr, uint64_t value, bool *fault);

// The guest's MTRRs, as their memory types apply to its memory: the boot
// processor's, whose settings guests give every processor alike (SDM
// 325462-093 Vol. 3A, 14.11.8), and with AMD's write-back default from 4 GiB
// to tom2_wb, else 0 (APM 24593 rev. 3.46, 3.2.1).
struct mtrr_state {
    uint64_t def_type;
    uint64_t fixed[MTRR_FIXED_COUNT];
    uint64_t variable[2 * MTRR_VARIABLE_COUNT];
    uint64_t address_mask;
    uint64_t tom2_wb;
};

// The memory type that state gives gpa, as Linux 7.3.8 reads MTRRs
// (arch/x86/kernel/cpu/mtrr/generic.c), and in *end where the range from gpa
// that it gives the same type ends, up to limit.
uint8_t mtrr_type(const struct mtrr_state *state, uintptr_t gpa, uintptr_t limit, uintptr_t *end);

// After the guest changed v's MTRRs, or AMD's SYSCFG or TOP_MEM2 (msr.c):
// the boot processor's go to the guest's memory (gpt.c).
void mtrr_changed(struct vcpu *v);

#endif
