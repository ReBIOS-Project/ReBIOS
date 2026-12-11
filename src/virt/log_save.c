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
#include <virt/log_save.h>
#include <core.h>
#include <handoff.h>
#include <lib/heap.h>
#include <lib/log.h>
#include <lib/spinlock.h>
#include <lib/time.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/efi_runtime.h>
#include <sys/mm.h>
#include <sys/x86.h>
#include <virt/hv_timer.h>
#include <virt/vcpu.h>

// Each save is a write of the firmware's flash, a firmware call that cannot be
// cut short and may take tens of milliseconds or more: so it runs only on a
// processor whose vCPU is idle, waiting while none is, once every 10 seconds
// at most, and 360 times at most a boot, but for the last before a panic, a
// reset, or the power going off, which runs where that happens. A save under
// way finishes, if the vCPU gets work meanwhile. Where the firmware writes its
// flash in System Management Mode, every processor waits for the save, as the
// processors that an SMI brings in leave it together (edk2-stable202611,
// UefiCpuPkg/PiSmmCpuDxeSmm/MpService.c, SmiRendezvous()): a cost that this
// debugging aid takes on. Every write takes new room in the variable store, so
// each save writes only the text that the log gained since the last, in
// variables of its own (handoff.h). Firmware gives the room back as it
// collects the store's garbage, which rewrites the whole store
// (edk2-stable202611, MdeModulePkg/Universal/Variable/RuntimeDxe/Variable.c,
// Reclaim()): EDK2's before ExitBootServices() alone, and others also where a
// write does not fit, as Linux 7.3.8 has them do
// (arch/x86/platform/efi/quirks.c, efi_query_variable_store()). The loader
// asks for that at each start that deleted an earlier start's log
// (loader/last_log.c), and here only the last save asks for it, the others
// stopping where too little room is left.
#define SAVE_INTERVAL_S 10
#define SAVE_LIMIT 360
// Room in the store that the others leave for the last save.
#define LAST_ROOM 8192
// The least room worth a variable, but for the last save's.
#define SAVE_MIN 1024
// Linux 7.3.8 keeps at least this much of the variable store free, a figure
// from Samsung, some of whose machines stop starting with less
// (arch/x86/platform/efi/quirks.c, efi_query_variable_store()).
#define STORE_RESERVE 5120
#define ATTRIBUTES \
    (EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS)

static uint16_t dummy_name[] = u"ReBIOSDummy";
static struct efi_guid guid = HANDOFF_VARIABLE_GUID;
static const char gap[] = "[...]\n";
static struct hv_timer timer;
// A variable's data, LOG_SAVED_START bytes at most.
static char *text;
// Taken around each save, which runs on the boot processor at times and on any
// before a reset or power off: how much of the log the variables hold, how
// many there are, and whether a last save ran, after which the periodic ones
// stop, so that none writes the flash while the machine resets.
static struct spinlock save_lock;
static size_t saved_count;
static size_t variables;
static bool finished;
static size_t saves;
// Whether the timer brought a save that no idle processor has made yet.
static _Atomic(bool) due;

// How many bytes, want at most, a variable named name_size bytes may hold with
// kept bytes of the store left for later, in *size, as Linux 7.3.8's
// efi_query_variable_store() decides, the name counted with the data: 0 where
// the write would leave less than STORE_RESERVE free; in *full, whether the
// store's room, rather than the largest variable it takes, keeps that below
// want. With collect, where a write of want bytes would leave too little, a
// write too large to fit, which fails, first has the firmware collect the
// store's garbage, where it does that after ExitBootServices().
static efi_status room(
    size_t name_size,
    size_t want,
    size_t kept,
    bool wait,
    bool collect,
    size_t *size,
    bool *full
) {
    uint64_t storage, remaining, max_size;
    efi_status status = efi_runtime_query_variable_info(
        ATTRIBUTES, &storage, &remaining, &max_size, wait
    );
    uint64_t taken = (uint64_t)name_size + kept + STORE_RESERVE;
    if (status == EFI_SUCCESS && collect && remaining < want + taken) {
        printf(
            "The log's last save has the firmware collect its variable store's garbage, with "
            "%llu of %llu bytes free\n",
            (unsigned long long)remaining, (unsigned long long)storage
        );
        size_t dummy_size = (size_t)remaining + 1024;
        void *dummy = kmalloc(dummy_size);
        if (dummy != NULL) {
            memset(dummy, 0, dummy_size);
            status = efi_runtime_set_variable(
                dummy_name, &guid, ATTRIBUTES, dummy_size, dummy, wait
            );
            if (status == EFI_SUCCESS) {
                efi_runtime_set_variable(dummy_name, &guid, ATTRIBUTES, 0, NULL, wait);
            }
            kfree(dummy);
        }
        status = efi_runtime_query_variable_info(
            ATTRIBUTES, &storage, &remaining, &max_size, wait
        );
    }
    *size = 0;
    *full = false;
    if (status != EFI_SUCCESS || max_size <= name_size) {
        return status;
    }
    if (remaining <= taken) {
        *full = true;
        return EFI_SUCCESS;
    }
    uint64_t fits = remaining - taken;
    *full = fits < want;
    if (fits > max_size - name_size) {
        fits = max_size - name_size;
    }
    *size = fits < want ? (size_t)fits : want;
    return EFI_SUCCESS;
}

// Writes the text that the log gained since the last save in variables of
// their own, as far as the store has room: the last save takes the room that
// the others leave, and may have the firmware collect the store's garbage
// first, and where that room is short of the text, it keeps the text's end,
// where a panic says why.
static efi_status save(bool wait, bool last) {
    size_t kept = last ? 0 : LAST_ROOM;
    size_t gap_len = sizeof(gap) - 1;
    // Whether the last save left out text before what the next variable holds.
    bool skipped = false;
    while (saved_count < log_saved_count()) {
        if (variables == HANDOFF_LOG_PARTS) {
            return EFI_OUT_OF_RESOURCES;
        }
        uint16_t name[HANDOFF_LOG_PART_NAME_LEN];
        handoff_log_part_name(name, variables);
        // What the variable may need: the text so far, after a gap's mark.
        size_t pending = log_saved_count() - saved_count;
        size_t want = gap_len + pending < LOG_SAVED_START ? gap_len + pending : LOG_SAVED_START;
        size_t size;
        bool full;
        efi_status status = room(sizeof(name), want, kept, wait, last && wait, &size, &full);
        if (status != EFI_SUCCESS) {
            return status;
        }
        if (last && full && size > gap_len) {
            saved_count = log_saved_count() - (size - gap_len);
            skipped = true;
        } else if (size < SAVE_MIN && size < gap_len + pending) {
            return EFI_OUT_OF_RESOURCES;
        }
        size_t first;
        size_t len = log_saved_text(saved_count, text + gap_len, size - gap_len, &first, wait);
        // Marked where text is lost.
        char *data = text + gap_len;
        size_t data_len = len;
        if (first != saved_count || skipped) {
            memcpy(text, gap, gap_len);
            data = text;
            data_len += gap_len;
            skipped = false;
        }
        status = efi_runtime_set_variable(name, &guid, ATTRIBUTES, data_len, data, wait);
        if (status != EFI_SUCCESS) {
            return status;
        }
        saved_count = first + len;
        variables++;
    }
    return EFI_SUCCESS;
}

// Says on the screen too why the log is saved again only at the end, as what
// the next start writes out may otherwise end early without a word.
static void refused(efi_status status) {
    uint64_t storage = 0;
    uint64_t remaining = 0;
    uint64_t max_size = 0;
    efi_status queried = efi_runtime_query_variable_info(
        ATTRIBUTES, &storage, &remaining, &max_size, true
    );
    const char *why = "refuses it";
    if (status == EFI_OUT_OF_RESOURCES) {
        why = "has too little room left for it";
    }
    log_notice(
        "The log is saved again only at a panic or before a reset or power off: the "
        "firmware's variable store %s, status %#llx, with %llu of %llu bytes free and %llu at "
        "most for a variable (status %#llx)\n",
        why, (unsigned long long)status, (unsigned long long)remaining,
        (unsigned long long)storage, (unsigned long long)max_size, (unsigned long long)queried
    );
}

static void timer_fired(void *ctx) {
    (void)ctx;
    atomic_store_explicit(&due, true, memory_order_seq_cst);
    vcpu_wake_idle();
}

void log_save_run(void) {
    if (!atomic_load_explicit(&due, memory_order_acquire)
     || !atomic_exchange_explicit(&due, false, memory_order_acq_rel)) {
        return;
    }
    if (!spinlock_try(&save_lock)) {
        return;
    }
    if (finished) {
        spinlock_release(&save_lock);
        return;
    }
    efi_status status = EFI_SUCCESS;
    bool saved = log_saved_count() != saved_count;
    if (saved) {
        status = save(true, false);
    }
    spinlock_release(&save_lock);
    if (saved) {
        if (status != EFI_SUCCESS) {
            refused(status);
            return;
        }
        if (++saves == SAVE_LIMIT) {
            printf(
                "The log is saved again only at a panic or before a reset or power off, after "
                "%u saves\n",
                SAVE_LIMIT
            );
            return;
        }
    }
    hv_timer_set(&timer, rdtsc() + SAVE_INTERVAL_S * time_tsc_hz());
}

// A panic, which cannot wait, saves nothing while another save runs.
static void keep(bool wait) {
    if (wait) {
        spinlock_acquire(&save_lock);
    } else if (!spinlock_try(&save_lock)) {
        return;
    }
    if (log_saved_count() != saved_count) {
        save(wait, true);
    }
    finished = true;
    spinlock_release(&save_lock);
}

void log_save_start(void) {
    if (core_handoff->config.save_log != HANDOFF_SAVE_LOG_EFI) {
        return;
    }
    efi_runtime_init();
    text = page_alloc(page_count(LOG_SAVED_START));
    if (text == NULL) {
        printf("Cannot save the log: out of memory\n");
        return;
    }
    printf("The log is saved as it grows, in EFI variables from ReBIOSLog0000 on\n");
    timer.fired = timer_fired;
    hv_timer_add(&timer);
    hv_timer_set(&timer, rdtsc());
    log_set_keeper(keep);
}
