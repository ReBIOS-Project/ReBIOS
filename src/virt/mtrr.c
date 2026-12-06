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
#include <virt/mtrr.h>
#include <lib/util.h>
#include <sys/x86.h>
#include <virt/pci_plan.h>
#include <virt/vcpu.h>
#include <virt/virt.h>

// SDM 325462-093 Vol. 4, Table 2-2.
#define MSR_MTRRCAP 0xfe
#define MSR_PHYSBASE0 0x200
#define MSR_VARIABLE_END 0x220
#define MSR_FIX64K_00000 0x250
#define MSR_FIX16K_80000 0x258
#define MSR_FIX16K_A0000 0x259
#define MSR_FIX4K_C0000 0x268
#define MSR_FIX4K_F8000 0x26f
#define MSR_DEF_TYPE 0x2ff

// SDM 325462-093 Vol. 3A, 14.11.1 and 14.11.2: the variable ranges' count,
// fixed ranges, and write-combining; the default type's register.
#define MTRRCAP_FIX ((uint32_t)1 << 8)
#define MTRRCAP_WC ((uint32_t)1 << 10)
#define DEF_TYPE_FE ((uint32_t)1 << 10)
#define DEF_TYPE_E ((uint32_t)1 << 11)
#define DEF_TYPE_RESERVED (~(uint64_t)0xcff)
#define PHYSBASE_RESERVED_LOW ((uint64_t)0xf00)
#define PHYSMASK_VALID ((uint64_t)1 << 11)
#define PHYSMASK_RESERVED_LOW ((uint64_t)0x7ff)

#define FIXED_WB ((uint64_t)0x0606060606060606)
#define FIXED_UC 0

#define FIXED_VGA 2

// The memory types the MTRRs take (SDM 325462-093 Vol. 3A, 14.11.2.1).
static bool type_valid(uint8_t type) {
    return type == MT_UC || type == MT_WC || type == MT_WT || type == MT_WP || type == MT_WB;
}

static int fixed_index(uint32_t msr) {
    switch (msr) {
        case MSR_FIX64K_00000: {
            return 0;
        }
        case MSR_FIX16K_80000: {
            return 1;
        }
        case MSR_FIX16K_A0000: {
            return 2;
        }
        default: {
            if (msr >= MSR_FIX4K_C0000 && msr <= MSR_FIX4K_F8000) {
                return 3 + (int)(msr - MSR_FIX4K_C0000);
            }
            return -1;
        }
    }
}

void mtrr_init(void) {
    virt_intercept_msr(MSR_MTRRCAP, true, true);
    virt_intercept_msr(MSR_DEF_TYPE, true, true);
    // Those beyond the guest's count too, which the host may have.
    for (size_t msr = MSR_PHYSBASE0; msr < MSR_VARIABLE_END; msr++) {
        virt_intercept_msr(msr, true, true);
    }
    virt_intercept_msr(MSR_FIX64K_00000, true, true);
    virt_intercept_msr(MSR_FIX16K_80000, true, true);
    virt_intercept_msr(MSR_FIX16K_A0000, true, true);
    for (size_t msr = MSR_FIX4K_C0000; msr <= MSR_FIX4K_F8000; msr++) {
        virt_intercept_msr(msr, true, true);
    }
}

void mtrr_vcpu_init(struct vcpu *v) {
    // Bits MAXPHYADDR-1:12 of the vCPU's own processor, which this runs on.
    unsigned int bits = cpuid(0x80000000, 0).eax >= 0x80000008
                      ? cpuid(0x80000008, 0).eax & 0xff
                      : 36;
    v->mtrr_address_mask = (((uint64_t)1 << bits) - 1) & ~(uint64_t)0xfff;
    v->mtrr_def_type = DEF_TYPE_E | DEF_TYPE_FE | MT_WB;
    for (size_t i = 0; i < MTRR_FIXED_COUNT; i++) {
        v->mtrr_fixed[i] = FIXED_WB;
    }
    v->mtrr_fixed[FIXED_VGA] = FIXED_UC;
    for (size_t i = 0; i < 2 * MTRR_VARIABLE_COUNT; i++) {
        v->mtrr_variable[i] = 0;
    }
    // The PCI hole in the largest aligned pieces that fit.
    const struct pci_plan *plan = pci_plan();
    uintptr_t base = plan != NULL ? plan->tolud : FOUR_GIB;
    for (size_t n = 0; base < FOUR_GIB && n < MTRR_VARIABLE_COUNT; n++) {
        size_t size = base & -base;
        while (base + size > FOUR_GIB) {
            size >>= 1;
        }
        v->mtrr_variable[2 * n] = base | MT_UC;
        v->mtrr_variable[2 * n + 1] = (~(size - 1) & v->mtrr_address_mask) | PHYSMASK_VALID;
        base += size;
    }
}

bool mtrr_rdmsr(struct vcpu *v, uint32_t msr, uint64_t *value, bool *fault) {
    *fault = false;
    int fixed = fixed_index(msr);
    if (msr == MSR_MTRRCAP) {
        *value = MTRR_VARIABLE_COUNT | MTRRCAP_FIX | MTRRCAP_WC;
    } else if (msr == MSR_DEF_TYPE) {
        *value = v->mtrr_def_type;
    } else if (fixed >= 0) {
        *value = v->mtrr_fixed[fixed];
    } else if (msr >= MSR_PHYSBASE0 && msr < MSR_VARIABLE_END) {
        size_t i = msr - MSR_PHYSBASE0;
        if (i < 2 * MTRR_VARIABLE_COUNT) {
            *value = v->mtrr_variable[i];
        } else {
            *fault = true;
        }
    } else {
        return false;
    }
    return true;
}

bool mtrr_wrmsr(struct vcpu *v, uint32_t msr, uint64_t value, bool *fault) {
    *fault = false;
    int fixed = fixed_index(msr);
    if (msr == MSR_MTRRCAP) {
        *fault = true;
    } else if (msr == MSR_DEF_TYPE) {
        if ((value & DEF_TYPE_RESERVED) != 0 || !type_valid((uint8_t)value)) {
            *fault = true;
        } else {
            v->mtrr_def_type = value;
        }
    } else if (fixed >= 0) {
        for (size_t b = 0; b < 8; b++) {
            if (!type_valid((uint8_t)(value >> (8 * b)))) {
                *fault = true;
            }
        }
        if (!*fault) {
            v->mtrr_fixed[fixed] = value;
        }
    } else if (msr >= MSR_PHYSBASE0 && msr < MSR_VARIABLE_END) {
        size_t i = msr - MSR_PHYSBASE0;
        bool is_mask = i % 2 != 0;
        uint64_t reserved = is_mask
                          ? PHYSMASK_RESERVED_LOW | ~(v->mtrr_address_mask | PHYSMASK_VALID)
                          : PHYSBASE_RESERVED_LOW | ~(v->mtrr_address_mask | 0xff);
        if (i >= 2 * MTRR_VARIABLE_COUNT || (value & reserved) != 0
         || (!is_mask && !type_valid((uint8_t)value))) {
            *fault = true;
        } else {
            v->mtrr_variable[i] = value;
        }
    } else {
        return false;
    }
    return true;
}
