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

#ifndef SYS__MM_H
#define SYS__MM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PAGE_SIZE 4096

void mm_init(uintptr_t base, size_t size);

// Zeroed, page aligned, physically contiguous. Panics when out of memory, as
// nothing the core allocates is optional.
void *page_alloc(size_t count);
// align is in bytes, a multiple of the page size.
void *page_alloc_aligned(size_t count, size_t align);
void page_free(void *pages, size_t count);

// Makes the hypervisor's accesses to [base, base + size) write-combining, as
// for a framebuffer, through the PAT entry the host programs for it.
void mm_write_combining(uintptr_t base, size_t size);
// Whether the processor has 1 GiB pages.
bool mm_gib_pages(void);
// Maps [base, base + size) for the hypervisor's accesses, uncached, wherever
// its identity map has nothing yet, such as registers of a device above the
// RAM it covers: its own pages alone, with 4 KiB pages but where a whole
// aligned 2 MiB or 1 GiB of it takes one larger page. False, and the log says
// so, if it cannot.
bool mm_map_device(uintptr_t base, size_t size);
// As mm_map_device() does, under the PML4 at top, with zeroed pages for new
// tables from alloc_table, which returns NULL when out of them. False if it
// did, or if the range is beyond the reach of 4-level paging.
bool mm_map_device_under(uint64_t *top, uintptr_t base, size_t size, void *(*alloc_table)(void));

#endif
