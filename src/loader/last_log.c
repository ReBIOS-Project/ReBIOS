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
#include <efi.h>
#include <loader/last_log.h>
#include <handoff.h>
#include <lib/log.h>
#include <lib/printf.h>
#include <lib/reed_solomon.h>
#include <lib/util.h>
#include <loader/config.h>
#include <loader/efi_glue.h>
#include <loader/files.h>
#include <loader/kept.h>
#include <memory.h>
#include <sys/cache.h>

#define FILE_NAME "rebios-last.log"
// The most logs that one search tells apart: a start without save_log leaves
// the last one with it where it was.
#define FOUND_MAX 8
// More than the core saves in EFI variables (virt/log_save.c), so as to refuse
// what a firmware gets wrong.
#define VARIABLES_MAX 0x1000000
#define ATTRIBUTES \
    (EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS)
// QueryVariableInfo() came with UEFI 2.0, and older firmware's table ends
// before it.
#define QUERY_VARIABLE_INFO_END \
    (offsetof(struct efi_runtime_services, query_variable_info) + sizeof(efi_query_variable_info))
// Linux 7.3.8 keeps at least this much of the variable store free, a figure
// from Samsung, some of whose machines stop starting with less
// (arch/x86/platform/efi/quirks.c, efi_query_variable_store()).
#define STORE_RESERVE 5120
// More than the store has room for once dummies filled it down to
// STORE_RESERVE, as only the room that collecting its garbage gives takes it.
#define COLLECTING_SIZE (STORE_RESERVE + 1024)
#define DUMMIES_MAX 1000
// A dummy's name in UTF-16 characters, its NUL included.
#define DUMMY_NAME_LEN 16

static uint16_t old_variable[] = HANDOFF_LOG_VARIABLE;
static uint16_t old_end_variable[] = HANDOFF_LOG_END_VARIABLE;
static struct efi_guid guid = HANDOFF_VARIABLE_GUID;

struct found {
    uintptr_t page;
    struct efi_time started;
    uint64_t count;
};

static struct found found[FOUND_MAX];
static size_t found_count;
// Logs whose header a search finds in free memory, but the rest of whose area
// is not free, and the first of them.
static size_t partial_count;
static uintptr_t partial_page;

// Whether a start began after b's, by their clocks.
static bool later(const struct efi_time *a, const struct efi_time *b) {
    uint64_t date_a = (uint64_t)a->year << 40 | (uint64_t)a->month << 32 | (uint64_t)a->day << 24
                    | (uint64_t)a->hour << 16 | (uint64_t)a->minute << 8 | a->second;
    uint64_t date_b = (uint64_t)b->year << 40 | (uint64_t)b->month << 32 | (uint64_t)b->day << 24
                    | (uint64_t)b->hour << 16 | (uint64_t)b->minute << 8 | b->second;
    return date_a != date_b ? date_a > date_b : a->nanosecond > b->nanosecond;
}

// Notes a log kept at page, whole in free memory up to end, or else one that
// is not.
static bool note(uintptr_t page, uint64_t end, void *ctx) {
    (void)ctx;
    struct handoff_log header;
    size_t parity_at = offsetof(struct handoff_log, parity);
    if (found_count == FOUND_MAX || !kept_header(page, HANDOFF_LOG_MAGIC, &header, parity_at)) {
        return false;
    }
    if (end - page >= HANDOFF_KEPT_SIZE) {
        found[found_count++] = (struct found){
            .page = page, .started = header.started, .count = header.count
        };
    } else if (partial_count++ == 0) {
        partial_page = page;
    }
    return false;
}

// What memory holds where a kept area would be at base.
static const char *area_state(uint64_t base) {
    if (!kept_free(base, HANDOFF_KEPT_SIZE)) {
        return "the firmware uses part of that memory now";
    }
    const uint8_t *at = (const uint8_t *)(uintptr_t)base;
    bool zeros = true;
    bool ones = true;
    for (size_t i = 0; i < HANDOFF_KEPT_SIZE && (zeros || ones); i++) {
        zeros = zeros && at[i] == 0;
        ones = ones && at[i] == UINT8_MAX;
    }
    if (zeros) {
        return "it reads as zeros, as where firmware clears memory over a restart";
    }
    return ones ? "it reads as all ones" : "it holds other data";
}

// Says why there is no log to write, on the screen and in the file, so that no
// file of an earlier start's stands in for it.
static void none_found(void) {
    char why[256];
    int written;
    if (config.save_log == HANDOFF_SAVE_LOG_EFI) {
        written = snprintf(
            why, sizeof(why), "No EFI variables hold it either: the firmware may refuse them.\n"
        );
    } else if (partial_count != 0) {
        written = snprintf(
            why, sizeof(why),
            "Its log starts at %#llx, but the firmware uses part of the memory after that now.\n",
            (unsigned long long)partial_page
        );
    } else {
        // Where the last start most likely put it, after the ACPI tables with
        // save_acpi (loader/acpi_save.c).
        uint64_t tables = config.save_acpi ? kept_place(HANDOFF_KEPT_SIZE, 0, 0) : 0;
        uint64_t area = kept_place(HANDOFF_KEPT_SIZE, tables, tables != 0 ? HANDOFF_KEPT_SIZE : 0);
        if (area != 0) {
            written = snprintf(
                why, sizeof(why),
                "No free memory below 4 GiB holds its log. At %#llx, where this start keeps its "
                "log, as the last start most likely did, %s.\n",
                (unsigned long long)area, area_state(area)
            );
        } else {
            written = snprintf(why, sizeof(why), "No free memory below 4 GiB holds its log.\n");
        }
    }
    if (written < 0 || (size_t)written >= sizeof(why)) {
        return;
    }
    static const char first[] = "ReBIOS found no log of its last start to write here: save_log "
                                "was off then, the machine was turned off since, or its memory "
                                "or EFI variables did not keep the log.\n";
    log_notice("No log from ReBIOS's last start for %s\n", FILE_NAME);
    log_notice("%s", why);
    char text[sizeof(first) + sizeof(why)];
    memcpy(text, first, sizeof(first) - 1);
    memcpy(text + sizeof(first) - 1, why, (size_t)written);
    char where[256] = FILE_NAME;
    efi_status status;
    const char *failed = files_write_beside(
        FILE_NAME, text, sizeof(first) - 1 + (size_t)written, where, sizeof(where), &status
    );
    if (failed != NULL) {
        log_notice(
            "Cannot write why to %s: %s, status %#llx\n",
            where, failed, (unsigned long long)status
        );
    }
}

// Corrects the blocks of the log kept at page that hold its count bytes, and
// adds the number of bytes corrected to *corrected, and that of blocks past
// correcting to *failed.
static void correct(uintptr_t page, uint64_t count, size_t *corrected, size_t *failed) {
    uint8_t *text = (uint8_t *)page + HANDOFF_KEPT_DATA;
    uint8_t *parity = (uint8_t *)page + HANDOFF_KEPT_PARITY;
    uint64_t head = count < HANDOFF_LOG_HEAD_SIZE ? count : HANDOFF_LOG_HEAD_SIZE;
    uint64_t ring = count - head < HANDOFF_LOG_TAIL_SIZE ? count - head : HANDOFF_LOG_TAIL_SIZE;
    size_t head_blocks = (size_t)(head + REED_SOLOMON_BLOCK - 1) / REED_SOLOMON_BLOCK;
    size_t ring_blocks = (size_t)(ring + REED_SOLOMON_BLOCK - 1) / REED_SOLOMON_BLOCK;
    size_t ring_first = HANDOFF_LOG_HEAD_SIZE / REED_SOLOMON_BLOCK;
    reed_solomon_decode_blocks(text, parity, head_blocks, corrected, failed);
    reed_solomon_decode_blocks(
        text + HANDOFF_LOG_HEAD_SIZE, parity + ring_first * REED_SOLOMON_PARITY, ring_blocks,
        corrected, failed
    );
}

// The file holds text alone, whatever memory or the variables held.
static void text_only(char *text, size_t size) {
    for (size_t i = 0; i < size; i++) {
        if ((text[i] < 0x20 || text[i] > 0x7e) && text[i] != '\n' && text[i] != '\t') {
            text[i] = '?';
        }
    }
}

// The text of the log kept at page, of count bytes, in a pool allocation of
// *size bytes: its start, then the latest bytes of its ring, oldest first,
// with a mark where the bytes between them are lost, then end_len bytes of
// end.
static char *log_text(
    uintptr_t page,
    uint64_t count,
    const char *end,
    size_t end_len,
    size_t *size
) {
    static const char gap[] = "[...]\n";
    const char *text = (const char *)page + HANDOFF_KEPT_DATA;
    uint64_t head = count < HANDOFF_LOG_HEAD_SIZE ? count : HANDOFF_LOG_HEAD_SIZE;
    uint64_t ring = count - head;
    uint64_t kept = ring < HANDOFF_LOG_TAIL_SIZE ? ring : HANDOFF_LOG_TAIL_SIZE;
    size_t gap_len = ring > HANDOFF_LOG_TAIL_SIZE ? sizeof(gap) - 1 : 0;
    *size = (size_t)(head + gap_len + kept) + end_len;
    char *out = efi_glue_alloc_pool(*size != 0 ? *size : 1);
    if (out == NULL) {
        return NULL;
    }
    memcpy(out, text, head);
    memcpy(out + head, gap, gap_len);
    char *at = out + head + gap_len;
    uint64_t first = ring - kept;
    for (size_t i = 0; i < kept; i++) {
        at[i] = text[HANDOFF_LOG_HEAD_SIZE + (first + i) % HANDOFF_LOG_TAIL_SIZE];
    }
    text_only(out, *size - end_len);
    memcpy(out + *size - end_len, end, end_len);
    return out;
}

// Writes the log that f found out, with write, and marks it written either
// way.
static void take(const struct found *f, bool write) {
    size_t pages = page_count(HANDOFF_KEPT_SIZE);
    efi_physical_address taken = f->page;
    // The pages are the loader's while it reads them, so that writing the file
    // cannot take them.
    if (efi_bs->allocate_pages(EFI_ALLOCATE_ADDRESS, EFI_LOADER_DATA, pages, &taken)
     != EFI_SUCCESS) {
        return;
    }
    if (write) {
        size_t corrected = 0;
        size_t failed = 0;
        correct(f->page, f->count, &corrected, &failed);
        // What the restart did to the log ends it, as Linux 7.3.8's ramoops
        // ends its records (fs/pstore/ram_core.c).
        char end[160];
        size_t end_len = 0;
        if (corrected != 0 || failed != 0) {
            int written = snprintf(
                end, sizeof(end),
                "[Memory changed this log over the restart: %zu bytes corrected, %zu blocks of %d "
                "bytes past correcting]\n",
                corrected, failed, REED_SOLOMON_BLOCK
            );
            if (written > 0 && (size_t)written < sizeof(end)) {
                end_len = (size_t)written;
            }
        }
        size_t size;
        char *text = log_text(f->page, f->count, end, end_len, &size);
        if (text != NULL) {
            const struct efi_time *t = &f->started;
            char where[256] = FILE_NAME;
            efi_status status;
            const char *why = files_write_beside(
                FILE_NAME, text, size, where, sizeof(where), &status
            );
            if (why != NULL) {
                log_notice(
                    "Cannot write the log that ReBIOS kept last time to %s: %s, status %#llx\n",
                    where, why, (unsigned long long)status
                );
            } else {
                log_notice(
                    "Wrote the log that ReBIOS kept at its start of %04u-%02u-%02u "
                    "%02u:%02u:%02u to %s\n",
                    t->year, t->month, t->day, t->hour, t->minute, t->second, where
                );
            }
            efi_bs->free_pool(text);
        } else {
            log_notice("No memory to write the log that ReBIOS kept last time to %s\n", FILE_NAME);
        }
        if (corrected != 0 || failed != 0) {
            log_notice(
                "Memory changed that log over the restart: %zu bytes corrected, %zu blocks of %d "
                "bytes past correcting\n",
                corrected, failed, REED_SOLOMON_BLOCK
            );
        }
    }
    // Once is enough.
    struct handoff_log *log = (struct handoff_log *)f->page;
    memset(log->magic, 0, sizeof(log->magic));
    cache_write_back(log->magic, sizeof(log->magic));
    efi_bs->free_pages(f->page, pages);
}

// Appends the variable's contents to text, at *len, room bytes at most.
// Returns whether the variable exists.
static bool append_variable(uint16_t *name, char *text, size_t *len, size_t room) {
    size_t size = 0;
    efi_status status = efi_rt->get_variable(name, &guid, NULL, &size, NULL);
    if (status != EFI_BUFFER_TOO_SMALL || size == 0) {
        return false;
    }
    if (size > room - *len
     || efi_rt->get_variable(name, &guid, NULL, &size, text + *len) != EFI_SUCCESS) {
        return true;
    }
    *len += size;
    return true;
}

// Writes the log that the last start kept in EFI variables with save_log =
// efi, or ReBIOS 0.7.0 to 0.11.0 did with save_log (handoff.h), out: false
// where there is none.
static bool variables_write(void) {
    char *text = efi_glue_alloc_pool(VARIABLES_MAX);
    if (text == NULL) {
        return false;
    }
    size_t len = 0;
    append_variable(old_variable, text, &len, VARIABLES_MAX);
    append_variable(old_end_variable, text, &len, VARIABLES_MAX);
    // The parts follow one another up to the first that is missing.
    uint16_t name[HANDOFF_LOG_PART_NAME_LEN];
    for (size_t part = 0; part < HANDOFF_LOG_PARTS; part++) {
        handoff_log_part_name(name, part);
        if (!append_variable(name, text, &len, VARIABLES_MAX)) {
            break;
        }
    }
    if (len == 0) {
        efi_bs->free_pool(text);
        return false;
    }
    text_only(text, len);
    char where[256] = FILE_NAME;
    efi_status status;
    const char *why = files_write_beside(FILE_NAME, text, len, where, sizeof(where), &status);
    if (why != NULL) {
        log_notice(
            "Cannot write the log that ReBIOS saved last time to %s: %s, status %#llx\n",
            where, why, (unsigned long long)status
        );
    } else {
        log_notice("Wrote the log that ReBIOS saved last time in EFI variables to %s\n", where);
    }
    efi_bs->free_pool(text);
    return true;
}

void last_log_write(void) {
    found_count = 0;
    partial_count = 0;
    kept_find(note, NULL);
    if (found_count == 0) {
        if (!variables_write()) {
            none_found();
        }
        return;
    }
    size_t latest = 0;
    for (size_t i = 1; i < found_count; i++) {
        if (later(&found[i].started, &found[latest].started)) {
            latest = i;
        }
    }
    for (size_t i = 0; i < found_count; i++) {
        take(&found[i], i == latest);
    }
}

void last_log_keep(void) {
    uint64_t area = kept_reserve(HANDOFF_KEPT_SIZE);
    if (area == 0) {
        log_notice("No memory to keep the log in for the next start\n");
        return;
    }
    struct handoff_log *log = (struct handoff_log *)(uintptr_t)area;
    memset(log, 0, sizeof(struct handoff_log));
    if (efi_rt->get_time(&log->started, NULL) != EFI_SUCCESS) {
        memset(&log->started, 0, sizeof(struct efi_time));
    }
    log_keep_in(log);
    printf(
        "The log is kept in memory at %#llx, %llu MiB, for the next start to write out\n",
        (unsigned long long)area, (unsigned long long)(HANDOFF_KEPT_SIZE >> 20)
    );
}

// Whether the variable exists, which reads nothing of it.
static bool variable_exists(uint16_t *name) {
    size_t size = 0;
    return efi_rt->get_variable(name, &guid, NULL, &size, NULL) == EFI_BUFFER_TOO_SMALL;
}

static bool variable_delete(uint16_t *name) {
    return variable_exists(name)
        && efi_rt->set_variable(name, &guid, ATTRIBUTES, 0, NULL) == EFI_SUCCESS;
}

// A dummy's name, ReBIOSDummy and its number in 4 decimal digits, as a log
// part's is (handoff.h).
static void dummy_name(uint16_t name[static DUMMY_NAME_LEN], size_t number) {
    static const uint16_t base[] = u"ReBIOSDummy";
    size_t len = ARRAY_COUNT(base) - 1;
    for (size_t i = 0; i < len; i++) {
        name[i] = base[i];
    }
    for (size_t i = 4; i-- > 0; ) {
        name[len + i] = (uint16_t)(u'0' + number % 10);
        number /= 10;
    }
    name[len + 4] = 0;
}

// The store's room for a variable of ReBIOS's, as the firmware gives it before
// ExitBootServices(): room that collecting its garbage would give included.
static bool store_room(uint64_t *remaining, uint64_t *max_size) {
    uint64_t storage;
    return efi_rt->hdr.revision >= EFI_2_00_SYSTEM_TABLE_REVISION
        && efi_rt->hdr.header_size >= QUERY_VARIABLE_INFO_END
        && efi_rt->query_variable_info(ATTRIBUTES, &storage, remaining, max_size) == EFI_SUCCESS;
}

// The deleted log's variables keep their room taken until the firmware
// collects the store's garbage, which EDK II does before ExitBootServices()
// alone, for a write that does not fit, only where it fits once collected,
// keeping it (edk2-stable202611, MdeModulePkg/Universal/Variable/RuntimeDxe/
// Variable.c, UpdateVariable() and Reclaim()). So dummies fill the store down
// to STORE_RESERVE, collecting the garbage where it is in their way, then go,
// and one that only collected room takes has them collected too, and goes.
static void collect_garbage(void) {
    uint64_t remaining, max_size;
    uint16_t name[DUMMY_NAME_LEN];
    void *data;
    if (!store_room(&remaining, &max_size)) {
        printf("The firmware does not say how much room its variable store has for the log\n");
        return;
    }
    if (max_size < sizeof(name) + COLLECTING_SIZE
     || remaining < STORE_RESERVE + sizeof(name) + COLLECTING_SIZE) {
        return;
    }
    if (efi_bs->allocate_pool(EFI_LOADER_DATA, (size_t)max_size, &data) != EFI_SUCCESS) {
        printf("No memory to have the firmware collect its variable store's garbage\n");
        return;
    }
    memset(data, 0, (size_t)max_size);
    size_t dummies = 0;
    efi_status status = EFI_SUCCESS;
    while (dummies < DUMMIES_MAX && store_room(&remaining, &max_size)
        && remaining > STORE_RESERVE + sizeof(name) && max_size > sizeof(name)) {
        uint64_t size = remaining - STORE_RESERVE - sizeof(name);
        if (size > max_size - sizeof(name)) {
            size = max_size - sizeof(name);
        }
        dummy_name(name, dummies);
        status = efi_rt->set_variable(name, &guid, ATTRIBUTES, (size_t)size, data);
        if (status != EFI_SUCCESS) {
            break;
        }
        dummies++;
    }
    for (size_t i = 0; i < dummies; i++) {
        dummy_name(name, i);
        efi_rt->set_variable(name, &guid, ATTRIBUTES, 0, NULL);
    }
    if (dummies != 0) {
        dummy_name(name, 0);
        status = efi_rt->set_variable(name, &guid, ATTRIBUTES, COLLECTING_SIZE, data);
        if (status == EFI_SUCCESS) {
            efi_rt->set_variable(name, &guid, ATTRIBUTES, 0, NULL);
        }
    }
    efi_bs->free_pool(data);
    if (dummies == 0) {
        printf(
            "The firmware's variable store keeps its garbage, as the firmware refuses dummy "
            "variables, status %#llx\n",
            (unsigned long long)status
        );
    } else if (status != EFI_SUCCESS) {
        printf(
            "The firmware's variable store keeps its garbage, as the firmware took %zu dummy "
            "variables and then refused the one that only collected room fits, status %#llx\n",
            dummies, (unsigned long long)status
        );
    } else {
        printf(
            "Had the firmware collect its variable store's garbage for the log, through %zu "
            "dummy variables\n",
            dummies
        );
    }
}

void last_log_delete_variables(void) {
    size_t deleted = 0;
    deleted += variable_delete(old_variable) ? 1 : 0;
    deleted += variable_delete(old_end_variable) ? 1 : 0;
    // The parts follow one another up to the first that is missing.
    uint16_t name[HANDOFF_LOG_PART_NAME_LEN];
    for (size_t part = 0; part < HANDOFF_LOG_PARTS; part++) {
        handoff_log_part_name(name, part);
        if (!variable_delete(name)) {
            break;
        }
        deleted++;
    }
    if (deleted != 0) {
        printf("Deleted %zu EFI variables that an earlier start kept its log in\n", deleted);
    }
    if (deleted != 0 && config.save_log == HANDOFF_SAVE_LOG_EFI) {
        collect_garbage();
    }
}
