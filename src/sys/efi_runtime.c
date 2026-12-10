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
#include <sys/efi_runtime.h>
#include <core.h>
#include <lib/log.h>
#include <lib/spinlock.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/cpu.h>
#include <sys/fixup.h>
#include <sys/mm.h>
#include <sys/smp.h>
#include <sys/x86.h>

// Every SSE exception masked, as the processor's reset leaves MXCSR.
#define MXCSR_RESET 0x1f80
// QueryVariableInfo() came with UEFI 2.0, and older firmware's table ends
// before it.
#define QUERY_VARIABLE_INFO_END \
    (offsetof(struct efi_runtime_services, query_variable_info) + sizeof(efi_query_variable_info))

static struct spinlock lock;
// Whether a page fault in the services ended a call to them, which leaves them
// unusable, as Linux 7.3.8 takes them to be (quirks.c,
// efi_crash_gracefully_on_page_fault()).
static _Atomic(bool) broken;
static uint8_t *fpu_area;
// Whether the processor that makes the call saves the state with XSAVE.
static bool fpu_xsave;
// XCR0 as the guest has it, while a call runs.
static uint64_t fpu_xcr0;

// The core never asks for virtual addresses (UEFI 2.11, 8.4.1), so the
// services run at the physical addresses that its identity map gives them.
static struct efi_runtime_services *services(void) {
    return (struct efi_runtime_services *)(uintptr_t)core_handoff->efi_rt;
}

void efi_runtime_init(void) {
    if (fpu_area != NULL) {
        return;
    }
    // The largest area of any processor's, any of which may make a call, as
    // the guest's XSETBV changes how much is in use.
    size_t size = 0;
    for (size_t i = 0; i < smp_cpu_count(); i++) {
        if (smp_cpu(i)->simd_area_size > size) {
            size = smp_cpu(i)->simd_area_size;
        }
    }
    fpu_area = page_alloc(page_count(size));
    if (fpu_area != NULL) {
        memset(fpu_area, 0, page_count(size) * PAGE_SIZE);
    }
}

// The guest's x87, SSE, and AVX state stays in the processor while the
// hypervisor runs, and the firmware's code may use those registers, so they
// are saved around each call, and the firmware gets their reset values.
static bool begin(bool wait) {
    if (fpu_area == NULL || services() == NULL) {
        return false;
    }
    if (wait) {
        spinlock_acquire(&lock);
    } else if (!spinlock_try(&lock)) {
        return false;
    }
    fpu_xsave = (read_cr4() & CR4_OSXSAVE) != 0;
    if (fpu_xsave) {
        // XSAVE takes only the state XCR0 enables, which may leave out the SSE
        // state the firmware's code may change.
        fpu_xcr0 = xgetbv(0);
        if ((fpu_xcr0 & XCR0_SSE) == 0) {
            xsetbv_safe(0, fpu_xcr0 | XCR0_SSE);
        }
        xsave(fpu_area, ~(uint64_t)0);
    } else {
        fxsave(fpu_area);
    }
    fninit();
    ldmxcsr(MXCSR_RESET);
    return true;
}

static void end(void) {
    if (fpu_xsave) {
        xrstor(fpu_area, ~(uint64_t)0);
        if ((fpu_xcr0 & XCR0_SSE) == 0) {
            xsetbv_safe(0, fpu_xcr0);
        }
    } else {
        fxrstor(fpu_area);
    }
    spinlock_release(&lock);
}

// Runs call(ctx), which calls a service, and ends it with EFI_ABORTED if the
// firmware's code takes a page fault (sys/cpu.c, firmware_fault()).
static efi_status guarded(efi_status (*call)(void *ctx), void *ctx) {
    struct cpu_resume resume;
    if (cpu_resume_save(&resume) != 0) {
        atomic_store_explicit(&broken, true, memory_order_release);
        // A panic's processor may hold the log's lock.
        if (!log_panicked()) {
            printf(
                "The firmware's runtime services took a page fault at %#llx, and are not called "
                "again\n",
                (unsigned long long)this_cpu()->firmware_fault
            );
        }
        return EFI_ABORTED;
    }
    this_cpu()->firmware_resume = &resume;
    efi_status status = call(ctx);
    this_cpu()->firmware_resume = NULL;
    return status;
}

struct query_variable_info_args {
    uint32_t attributes;
    uint64_t *storage;
    uint64_t *remaining;
    uint64_t *max_size;
};

static efi_status query_variable_info(void *ctx) {
    const struct query_variable_info_args *a = ctx;
    return services()->query_variable_info(a->attributes, a->storage, a->remaining, a->max_size);
}

struct set_variable_args {
    uint16_t *name;
    struct efi_guid *guid;
    uint32_t attributes;
    size_t size;
    void *data;
};

static efi_status set_variable(void *ctx) {
    const struct set_variable_args *a = ctx;
    return services()->set_variable(a->name, a->guid, a->attributes, a->size, a->data);
}

static efi_status get_time(void *ctx) {
    return services()->get_time(ctx, NULL);
}

static efi_status reset_system(void *ctx) {
    services()->reset_system(*(const uint32_t *)ctx, EFI_SUCCESS, 0, NULL);
    return EFI_DEVICE_ERROR;
}

efi_status efi_runtime_query_variable_info(
    uint32_t attributes,
    uint64_t *storage,
    uint64_t *remaining,
    uint64_t *max_size,
    bool wait
) {
    const struct efi_runtime_services *rt = services();
    if (rt == NULL
     || rt->hdr.revision < EFI_2_00_SYSTEM_TABLE_REVISION
     || rt->hdr.header_size < QUERY_VARIABLE_INFO_END
     || atomic_load_explicit(&broken, memory_order_acquire)) {
        return EFI_UNSUPPORTED;
    }
    if (!begin(wait)) {
        return EFI_NOT_READY;
    }
    struct query_variable_info_args args = { attributes, storage, remaining, max_size };
    efi_status status = guarded(query_variable_info, &args);
    end();
    return status;
}

efi_status efi_runtime_set_variable(
    uint16_t *name,
    struct efi_guid *guid,
    uint32_t attributes,
    size_t size,
    void *data,
    bool wait
) {
    if (atomic_load_explicit(&broken, memory_order_acquire)) {
        return EFI_UNSUPPORTED;
    }
    if (!begin(wait)) {
        return EFI_NOT_READY;
    }
    struct set_variable_args args = { name, guid, attributes, size, data };
    efi_status status = guarded(set_variable, &args);
    end();
    return status;
}

efi_status efi_runtime_get_time(struct efi_time *time) {
    if (atomic_load_explicit(&broken, memory_order_acquire)) {
        return EFI_UNSUPPORTED;
    }
    if (!begin(true)) {
        return EFI_NOT_READY;
    }
    efi_status status = guarded(get_time, time);
    end();
    return status;
}

// With the guest gone, its registers are not kept, nor are other calls waited
// for.
void efi_runtime_reset_system(uint32_t type) {
    if (services() != NULL && !atomic_load_explicit(&broken, memory_order_acquire)) {
        guarded(reset_system, &type);
    }
}
