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
#include <virt/gpt.h>
#include <iommu/dma.h>
#include <lib/spinlock.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/mm.h>
#include <sys/ptable.h>
#include <sys/smp.h>
#include <sys/x86.h>
#include <virt/mtrr.h>
#include <virt/vcpu.h>
#include <virt/vmx.h>

// What a closed A20 gate folds, up to where a legacy guest reaches.
#define A20_BIT ((uint64_t)0x100000)
#define A20_LIMIT ((uint64_t)0x100000000)

_Atomic(uint64_t) gpt_generation;

// What a leaf keeps in the bits both formats leave to software (SDM 325462-093
// Vol. 3C, Tables 31-3, 31-5, and 31-7; APM 24593 rev. 3.46, Figure 5-23):
// that ReBIOS maps uncacheable memory there, and the type the guest's MTRRs
// give it. The memory type the processor gets is what the two make of it
// (leaf_type()).
#define LEAF_HOST_UC ((uint64_t)1 << 52)
#define LEAF_GUEST_SHIFT 53
#define LEAF_GUEST_TYPE ((uint64_t)7 << LEAF_GUEST_SHIFT)

// CPUID.01H:EDX's self-snoop (SDM 325462-093 Vol. 1, Table 21-10).
#define CPUID_1_EDX_SS ((uint32_t)1 << 27)

static bool use_ept;
static bool have_huge_pages;
static bool can_track_dirty;
static bool track_dirty;
static uint64_t *root;
// The processor's view while the guest's A20 gate is closed: below A20_LIMIT,
// every odd MiB is the even one before it, and above it, root's own tables.
// Made when first needed, it has below A20_LIMIT only the 2 MiB regions, an
// even MiB each with the odd one after it, that the guest reached since, as
// filling all of them at once would keep the processor from the guest too
// long.
#define A20_REGION (2 * A20_BIT)
static uint64_t *masked_root;
static uint64_t a20_filled[A20_LIMIT / A20_REGION / 64];
static _Atomic(bool) masked;
static struct spinlock gpt_lock;
// The guest's MTRRs, once its boot processor has any; until then, write-back
// is all they give.
static struct mtrr_state guest_types;
static bool guest_types_set;
// Whether the guest's memory types apply to its RAM, which ReBIOS reaches as
// write-back too: everywhere on AMD's processors, whose nested paging keeps
// such accesses coherent (APM 24593 rev. 3.46, 15.25.9), and on Intel's only
// where every processor snoops itself, the rule of Linux 7.3.8's KVM
// (vmx_ignore_guest_pat()), as Linux 7.3.8 trusts no self-snoop on the models
// it names (check_memory_type_self_snoop_errata()).
static bool guest_ram_types = true;

static bool entry_present(uint64_t e) {
    if (use_ept) {
        return (e & (EPT_R | EPT_W | EPT_X)) != 0;
    }
    return (e & PTE_P) != 0;
}

static bool entry_large(uint64_t e) {
    return (e & (use_ept ? EPT_LARGE : PTE_PS)) != 0;
}

static uint64_t table_entry(uintptr_t table, size_t level) {
    (void)level;
    if (use_ept) {
        return table | EPT_R | EPT_W | EPT_X;
    }
    return table | PTE_P | PTE_W | PTE_U;
}

// The memory type the processor gets for a leaf that ReBIOS maps as host and
// the guest's MTRRs give guest: the guest's for RAM, where guest_ram_types,
// else write-back, its PAT then ignored on Intel's; and for uncacheable memory
// the guest's write-combining at most, as Linux 7.3.8's KVM keeps devices'
// memory uncacheable (vmx_get_mt_mask()), machine checks being what caching it
// brings.
static uint8_t leaf_type(uint8_t host, uint8_t guest, bool *ignore_pat) {
    *ignore_pat = false;
    if (host != MT_WB) {
        return guest == MT_WC ? MT_WC : MT_UC;
    }
    if (!guest_ram_types) {
        *ignore_pat = use_ept;
        return MT_WB;
    }
    return guest;
}

static uint64_t leaf_entry(
    uintptr_t hpa,
    uint32_t prot,
    uint8_t host,
    uint8_t guest,
    size_t level
) {
    if (prot == 0) {
        return 0;
    }
    bool ignore_pat;
    uint8_t memtype = leaf_type(host, guest, &ignore_pat);
    uint64_t kept = (host != MT_WB ? LEAF_HOST_UC : 0) | (uint64_t)guest << LEAF_GUEST_SHIFT;

    if (use_ept) {
        uint64_t e = hpa | (uint64_t)memtype << EPT_MEMTYPE_SHIFT | kept;
        if (ignore_pat) {
            e |= EPT_IPAT;
        }
        if ((prot & GPT_R) != 0) {
            e |= EPT_R;
        }
        if ((prot & GPT_W) != 0) {
            e |= EPT_R | EPT_W;
        }
        if ((prot & GPT_X) != 0) {
            e |= EPT_X;
        }
        if (level > 0) {
            e |= EPT_LARGE;
        }
        return e;
    }

    // Nested paging uses the AMD64 page table format, where guest accesses
    // count as user accesses.
    uint64_t e = hpa | PTE_P | PTE_U | kept;
    if ((prot & GPT_W) != 0) {
        e |= PTE_W;
    }
    if (level > 0) {
        e |= PTE_PS;
    }

    // Indices into GPT_HOST_PAT.
    uint64_t pat = level > 0 ? PTE_PAT_LARGE : PTE_PAT_4K;
    switch (memtype) {
        case MT_WB: {
            break;
        }
        case MT_WC: {
            e |= PTE_PWT;
            break;
        }
        case MT_WP: {
            e |= pat | PTE_PWT;
            break;
        }
        case MT_WT: {
            e |= pat | PTE_PCD | PTE_PWT;
            break;
        }
        default: {
            e |= PTE_PCD | PTE_PWT;
            break;
        }
    }
    return e;
}

uint64_t gpt_npt_leaf(uintptr_t hpa, uint32_t prot, uint8_t memtype, size_t level) {
    return leaf_entry(hpa, prot, MT_WB, memtype, level);
}

bool gpt_guest_ram_types(void) {
    return guest_ram_types;
}

// The access rights of a leaf, ReBIOS's memory type for it, and the guest's
// MTRRs' type, to split it into smaller ones.
static void leaf_decode(uint64_t e, uint32_t *prot, uint8_t *host, uint8_t *guest) {
    *host = (e & LEAF_HOST_UC) != 0 ? MT_UC : MT_WB;
    *guest = (uint8_t)((e & LEAF_GUEST_TYPE) >> LEAF_GUEST_SHIFT);
    if (use_ept) {
        *prot = 0;
        if ((e & EPT_R) != 0) {
            *prot |= GPT_R;
        }
        if ((e & EPT_W) != 0) {
            *prot |= GPT_W;
        }
        if ((e & EPT_X) != 0) {
            *prot |= GPT_X;
        }
        return;
    }

    *prot = GPT_R | GPT_X;
    if ((e & PTE_W) != 0) {
        *prot |= GPT_W;
    }
}

// What ptable gives the leaves it makes: prot, with ReBIOS's memory type and
// the guest's above it.
static uint64_t leaf_attributes(uint32_t prot, uint8_t host, uint8_t guest) {
    return prot | (uint64_t)host << 32 | (uint64_t)guest << 40;
}

static uint64_t format_leaf(uintptr_t hpa, uint64_t attributes, size_t level) {
    return leaf_entry(
        hpa, (uint32_t)attributes, (uint8_t)(attributes >> 32), (uint8_t)(attributes >> 40), level
    );
}

static uint64_t format_leaf_attributes(uint64_t e, size_t level) {
    (void)level;
    uint32_t prot;
    uint8_t host;
    uint8_t guest;
    leaf_decode(e, &prot, &host, &guest);
    return leaf_attributes(prot, host, guest);
}

// The type the guest's MTRRs give gpa, and in *end where the range from gpa
// that they give it ends, up to limit. Needs gpt_lock once the guest runs.
static uint8_t guest_type(uintptr_t gpa, uintptr_t limit, uintptr_t *end) {
    if (!guest_types_set) {
        *end = limit;
        return MT_WB;
    }
    return mtrr_type(&guest_types, gpa, limit, end);
}

static const struct ptable_format table_format = {
    entry_present, entry_large, table_entry, format_leaf, format_leaf_attributes, NULL
};

void gpt_init(bool ept, bool huge_pages, bool dirty_flags) {
    use_ept = ept;
    have_huge_pages = huge_pages;
    can_track_dirty = dirty_flags;
    root = page_alloc(1);
}

uintptr_t gpt_root(void) {
    return (uintptr_t)(atomic_load_explicit(&masked, memory_order_acquire) ? masked_root : root);
}

// The masked view's entry for a page of an even MiB, which also stands for the
// page a MiB above it.
static void mirror(uintptr_t gpa, uint64_t entry) {
    uint64_t *table = ptable_table_for(&table_format, masked_root, gpa, 0);
    size_t i = x86_level_index(gpa, 0);
    table[i] = entry;
    table[i + 256] = entry;
}

static bool region_filled(uintptr_t gpa) {
    size_t region = gpa / A20_REGION;
    return ((a20_filled[region / 64] >> (region % 64)) & 1) != 0;
}

// Under gpt_lock.
static void fill_region(uintptr_t gpa) {
    uintptr_t base = align_down(gpa, A20_REGION);
    for (uintptr_t at = base; at < base + A20_BIT; at += PAGE_SIZE) {
        uintptr_t hpa;
        uint32_t prot;
        uint8_t memtype;
        uintptr_t end;
        if (gpt_translate(at, &hpa, &prot, &memtype)) {
            mirror(at, leaf_entry(hpa, prot, memtype, guest_type(at, at + PAGE_SIZE, &end), 0));
        }
    }
    size_t region = base / A20_REGION;
    a20_filled[region / 64] |= (uint64_t)1 << (region % 64);
}

static void share_upper(void) {
    for (size_t i = 1; i < 512; i++) {
        masked_root[i] = root[i];
    }
    uint64_t *pdpt = (uint64_t *)(uintptr_t)(root[0] & PTE_ADDRESS);
    uint64_t *masked_pdpt = ptable_table_for(&table_format, masked_root, 0, 2);
    for (size_t i = A20_LIMIT / x86_level_size(2); i < 512; i++) {
        masked_pdpt[i] = pdpt[i];
    }
}

void gpt_map(uintptr_t gpa, uintptr_t hpa, size_t size, uint32_t prot, uint8_t memtype) {
    dma_map(gpa, hpa, size, prot);

    spinlock_acquire(&gpt_lock);

    size_t max_level = 1;
    if ((prot & GPT_DIRTY) != 0) {
        max_level = 0;
    } else if (have_huge_pages) {
        max_level = 2;
    }
    // ReBIOS's own type is the one of uncacheable memory or write-back.
    uint8_t host = memtype == MT_WB ? MT_WB : MT_UC;
    // In runs of one type of the guest's MTRRs each, for leaves to have one.
    for (uintptr_t at = gpa; at < gpa + size; ) {
        uintptr_t end;
        uint8_t guest = guest_type(at, gpa + size, &end);
        ptable_map(
            &table_format, root, at, hpa + (at - gpa), end - at,
            leaf_attributes(prot, host, guest), max_level
        );
        at = end;
    }

    if (masked_root != NULL) {
        for (size_t at = 0; at < size && gpa + at < A20_LIMIT; at += PAGE_SIZE) {
            if (((gpa + at) & A20_BIT) == 0 && region_filled(gpa + at)) {
                uintptr_t end;
                uint8_t guest = guest_type(gpa + at, gpa + at + PAGE_SIZE, &end);
                mirror(gpa + at, leaf_entry(hpa + at, prot, host, guest, 0));
            }
        }
        if (gpa + size > A20_LIMIT) {
            share_upper();
        }
    }

    spinlock_release(&gpt_lock);
}

// The leaves of the table at level under top that maps from base given the
// guest's types again, one whose range they give more than one type split, its
// accessed and dirty flags kept. In the masked view, folded, a page takes the
// type of the memory below A20 that it reaches. Needs gpt_lock.
static void retype(uint64_t *top, uint64_t *table, size_t level, uintptr_t base, bool folded) {
    uint64_t flags = use_ept ? EPT_ACCESSED | EPT_DIRTY : PTE_A | PTE_D;
    size_t size = x86_level_size(level);
    for (size_t i = 0; i < 512; i++) {
        _Atomic(uint64_t) *slot = (_Atomic(uint64_t) *)&table[i];
        uint64_t e = atomic_load_explicit(slot, memory_order_relaxed);
        if (!entry_present(e)) {
            continue;
        }
        uintptr_t gpa = base + i * size;
        if (level > 0 && !entry_large(e)) {
            retype(top, (uint64_t *)(uintptr_t)(e & PTE_ADDRESS), level - 1, gpa, folded);
            continue;
        }
        uint32_t prot;
        uint8_t host;
        uint8_t old;
        leaf_decode(e, &prot, &host, &old);
        uintptr_t hpa = x86_leaf_address(e, level);
        uintptr_t at = folded ? gpa & ~A20_BIT : gpa;
        uintptr_t end;
        uint8_t guest = guest_type(at, at + size, &end);
        if (end == at + size) {
            uint64_t leaf = leaf_entry(hpa, prot, host, guest, level);
            bool written;
            do {
                written = atomic_compare_exchange_weak_explicit(
                    slot, &e, leaf | (e & flags), memory_order_relaxed, memory_order_relaxed
                );
            } while (!written);
            continue;
        }
        for (at = gpa; at < gpa + size; at = end) {
            guest = guest_type(at, gpa + size, &end);
            ptable_map(
                &table_format, top, at, hpa + (at - gpa), end - at,
                leaf_attributes(prot, host, guest), level - 1
            );
        }
    }
}

// Needs gpt_lock.
static void retype_all(void) {
    retype(root, root, 3, 0, false);
    if (masked_root == NULL) {
        return;
    }
    // Its copies of root's entries above A20_LIMIT, as they are now.
    share_upper();
    // Its own tables below A20_LIMIT, whose upper half of each 2 MiB's pages
    // reaches the lower one's memory; above, root's own.
    uint64_t *pdpt = (uint64_t *)(uintptr_t)(masked_root[0] & PTE_ADDRESS);
    for (size_t i = 0; i < A20_LIMIT / x86_level_size(2); i++) {
        uint64_t e = pdpt[i];
        if (entry_present(e)) {
            uint64_t *table = (uint64_t *)(uintptr_t)(e & PTE_ADDRESS);
            retype(masked_root, table, 1, i * x86_level_size(2), true);
        }
    }
}

void gpt_guest_types(const struct mtrr_state *state) {
    spinlock_acquire(&gpt_lock);
    bool changed = !guest_types_set || memcmp(&guest_types, state, sizeof(struct mtrr_state)) != 0;
    if (changed) {
        guest_types = *state;
        guest_types_set = true;
        retype_all();
    }
    spinlock_release(&gpt_lock);
    if (changed) {
        gpt_flush();
    }
}

void gpt_cpu_init(void) {
    if (x86_cpu_vendor() != X86_CPU_VENDOR_INTEL) {
        return;
    }
    struct x86_cpu_signature s = x86_cpu_signature();
    bool errata = s.family == 6 && (s.model == 0x25 || s.model == 0x2c || s.model == 0x2a);
    if ((cpuid(1, 0).edx & CPUID_1_EDX_SS) != 0 && !errata) {
        return;
    }
    spinlock_acquire(&gpt_lock);
    bool changed = guest_ram_types;
    if (changed) {
        guest_ram_types = false;
        retype_all();
    }
    spinlock_release(&gpt_lock);
    if (changed) {
        gpt_flush();
    }
}

void gpt_mask_a20(bool on) {
    spinlock_acquire(&gpt_lock);
    if (on && masked_root == NULL) {
        masked_root = page_alloc(1);
        // All that real mode reaches with the gate closed.
        fill_region(0);
        share_upper();
    }
    atomic_store_explicit(&masked, on, memory_order_release);
    spinlock_release(&gpt_lock);
    gpt_flush();
}

bool gpt_a20_fill(uintptr_t gpa) {
    if (gpa >= A20_LIMIT || !atomic_load_explicit(&masked, memory_order_acquire)) {
        return false;
    }
    spinlock_acquire(&gpt_lock);
    // New entries where there were none need no flush.
    bool filled = !region_filled(gpa);
    if (filled) {
        fill_region(gpa);
    }
    spinlock_release(&gpt_lock);
    return filled;
}

uintptr_t gpt_cpu_gpa(uintptr_t gpa) {
    if (gpa < A20_LIMIT && atomic_load_explicit(&masked, memory_order_acquire)) {
        return gpa & ~A20_BIT;
    }
    return gpa;
}

bool gpt_translate_leaf(
    uintptr_t gpa,
    uint64_t *hpa,
    uint32_t *prot,
    uint8_t *memtype,
    size_t *level
) {
    size_t l;
    uint64_t e;
    if (ptable_leaf(&table_format, root, gpa, &l, &e) == NULL) {
        return false;
    }
    uint8_t host;
    uint8_t guest;
    leaf_decode(e, prot, &host, &guest);
    if (memtype != NULL) {
        *memtype = host;
    }
    if (level != NULL) {
        *level = l;
    }
    *hpa = x86_leaf_address(e, l) | (gpa & (x86_level_size(l) - 1));
    return true;
}

bool gpt_translate(uintptr_t gpa, uint64_t *hpa, uint32_t *prot, uint8_t *memtype) {
    return gpt_translate_leaf(gpa, hpa, prot, memtype, NULL);
}

void gpt_flush(void) {
    atomic_fetch_add_explicit(&gpt_generation, 1, memory_order_seq_cst);
    for (size_t i = 0; i < smp_cpu_count(); i++) {
        vcpu_kick(smp_cpu(i));
    }
}

bool gpt_track_dirty(void) {
    track_dirty = can_track_dirty;
    return track_dirty;
}

bool gpt_dirty_tracked(void) {
    return track_dirty;
}

// The entry of the 4 KiB leaf under top that maps gpa, if one does.
static uint64_t *page_entry(uint64_t *top, uintptr_t gpa) {
    size_t level;
    uint64_t e;
    uint64_t *entry = ptable_leaf(&table_format, top, gpa, &level, &e);
    return entry != NULL && level == 0 ? entry : NULL;
}

static bool take_dirty(uint64_t *e, bool clear) {
    uint64_t dirty = use_ept ? EPT_DIRTY : PTE_D;
    if (e == NULL
     || (atomic_load_explicit((_Atomic(uint64_t) *)e, memory_order_relaxed) & dirty) == 0) {
        return false;
    }
    if (clear) {
        atomic_fetch_and_explicit((_Atomic(uint64_t) *)e, ~dirty, memory_order_relaxed);
    }
    return true;
}

bool gpt_dirty(uintptr_t gpa, size_t size, uint64_t *bits, uintptr_t first, bool clear) {
    if (!track_dirty) {
        return false;
    }
    bool any = false;
    spinlock_acquire(&gpt_lock);
    for (size_t i = 0; i < size / PAGE_SIZE; i++) {
        uintptr_t at = gpa + i * PAGE_SIZE;
        bool dirty = take_dirty(page_entry(root, at), clear);
        // While the A20 gate is closed, the processor reaches an even MiB's
        // pages through the masked view's entries for them and the MiB above.
        if (masked_root != NULL && at < A20_LIMIT && (at & A20_BIT) == 0) {
            dirty |= take_dirty(page_entry(masked_root, at), clear);
            dirty |= take_dirty(page_entry(masked_root, at | A20_BIT), clear);
        }
        if (!dirty) {
            continue;
        }
        any = true;
        if (bits != NULL) {
            bits[(first + i) / 64] |= (uint64_t)1 << ((first + i) % 64);
        } else if (!clear) {
            break;
        }
    }
    spinlock_release(&gpt_lock);
    return any;
}

void gpt_mark_dirty(uintptr_t gpa, size_t size) {
    if (!track_dirty || size == 0) {
        return;
    }
    uint64_t dirty = use_ept ? EPT_DIRTY : PTE_D;
    spinlock_acquire(&gpt_lock);
    for (uintptr_t at = page_down(gpa); at < gpa + size; at += PAGE_SIZE) {
        uint64_t *e = page_entry(root, at);
        if (e != NULL) {
            atomic_fetch_or_explicit((_Atomic(uint64_t) *)e, dirty, memory_order_relaxed);
        }
    }
    spinlock_release(&gpt_lock);
}
