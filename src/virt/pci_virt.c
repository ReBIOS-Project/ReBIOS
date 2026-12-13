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
#include <virt/pci_virt.h>
#include <hw/lapic.h>
#include <hw/pci_cfg.h>
#include <hw/pci_enum.h>
#include <hw/pci_regs.h>
#include <hw/power.h>
#include <iommu/remap.h>
#include <lib/heap.h>
#include <lib/log.h>
#include <lib/printf.h>
#include <lib/spinlock.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/cpu.h>
#include <sys/mm.h>
#include <sys/x86.h>
#include <virt/gpt.h>
#include <virt/guest_mem.h>
#include <virt/io.h>
#include <virt/irq.h>
#include <virt/layout.h>
#include <virt/mmio.h>
#include <virt/pci_plan.h>
#include <virt/pci_port.h>
#include <virt/vcpu.h>
#include <virt/vga.h>
#include <virt/vlapic.h>

#define CONFIG_PORTS 8

#define FUNCTION_SIZE ((uint32_t)0x1000)
#define BUS_SIZE ((uint64_t)0x100000)

// PCI Local Bus Specification 3.0, 6.1 and 6.2.5, and PCI-to-PCI Bridge
// Architecture Specification 1.1, 3.2.
#define BAR_ADDRESS ((uint32_t)0xfffffff0)
#define WINDOW_ADDRESS ((uint32_t)0xfff0)
// The latency timer of a bridge's bus number register is the hardware's.
#define BUS_NUMBERS_VIRTUAL ((uint32_t)0x00ffffff)

// How many resets of one function the log tells of.
#define RESETS_LOGGED 4
// How many watches of one function, and their ends, the log tells of.
#define WATCHES_LOGGED 4

// PCI Express Base Specification 6.0, 7.8.6: the capability header, then a
// capability and a control register for each of up to six BARs. A control
// register's bits 2:0 are its BAR's index, the first's bits 7:5 how many BARs
// the capability has, and bits 13:8 its size, encoding e meaning 1 MiB << e;
// the capability register's bits 31:4 offer encodings 0 to 27, and the control
// register's bits 31:16 those from 28 on.
#define REBAR_SIZE ((uint32_t)0x34)
#define REBAR_PAIR ((uint32_t)8)
#define REBAR_INDEX ((uint32_t)0x7)
#define REBAR_PAIRS ((uint32_t)0xe0)
#define REBAR_PAIRS_SHIFT 5
#define REBAR_SIZE_SHIFT 8
#define REBAR_SIZE_FIELD ((uint32_t)0x3f00)
#define REBAR_ENCODING_BASE 20
#define REBAR_CAPABILITY_SHIFT 4
#define REBAR_CAPABILITY_SIZES 28
#define REBAR_CONTROL_SHIFT 16
#define REBAR_LAST 43

// The SR-IOV capability's registers (Single Root I/O Virtualization and
// Sharing Specification 1.1, 3.3), the System Page Size of 4 KiB that a
// physical function keeps on the host, and how often the log tells of one
// function's VFs coming and going.
#define SRIOV_SIZE ((uint32_t)0x40)
#define SRIOV_PAGE_4K ((uint32_t)1)
#define VFS_ON (PCI_SRIOV_CTRL_VFE | PCI_SRIOV_CTRL_MSE)
#define VF_CHANGES_LOGGED 8

#define BAR_COUNT 6
#define ROM_INDEX 6

// PCI Local Bus Specification 3.0, 6.8.1: MSI's Message Control register and
// the registers after it, where the address is 64 bits wide.
#define MSI_MMC_SHIFT 1
#define MSI_MME_SHIFT 4

// A memory BAR or expansion ROM BAR as the guest has it.
#define BAR_TRAPS 4

struct bar_trap {
    size_t offset;
    size_t size;
    int region;
};

// Ports of an I/O BAR that another module has.
struct io_trap {
    struct io_trap *next;
    size_t bar;
    uint16_t offset;
    size_t count;
    pci_virt_io_access access;
    void *ctx;
    // Its number for io_move(), and where the BAR decodes for it, 0 for
    // nowhere.
    size_t handler;
    uint16_t base;
};

struct vfunction;
struct vbar;

// Pages of a watched BAR between its traps, whose region stands in for them
// until the guest's first access: where they begin, from the BAR's first page.
struct watch_gap {
    struct vfunction *vf;
    struct vbar *b;
    int region;
    uint64_t offset;
};

struct vbar {
    uint8_t kind;
    // The read-only type bits of its (lower) register.
    uint8_t type_bits;
    size_t size;
    uint64_t host;
    uint64_t guest;
    bool enabled;
    // Where the guest's range maps to the host's, 0 if nowhere.
    uint64_t mapped;
    // The pages holding ranges of it that the guest reaches through the
    // hypervisor's regions, by offset: an MSI-X table's, and other modules'.
    struct bar_trap traps[BAR_TRAPS];
    size_t trap_count;
    // Those of one smaller than a page reach the page's other residents too,
    // so it has only this, for the whole of it.
    const struct mmio_ops *sub_page_ops;
    void *sub_page_ctx;
    // Whether a watch has it, its pages before each trap and after the last
    // reaching the watch's regions rather than the host's: their b is NULL
    // until the first watch registers them.
    bool watched;
    struct watch_gap gaps[BAR_TRAPS + 1];
};

// A function's MSI as the guest programs it. The function sends a message of
// the hypervisor's on the slot's vectors, which delivery turns back into the
// guest's.
struct vmsi {
    bool wide;
    // MSI Enable and Multiple Message Enable as the guest wrote them.
    uint16_t control;
    uint32_t address;
    _Atomic(uint32_t) upper;
    uint32_t data;
    // The guest's address and data for the processor that takes one.
    _Atomic(uint64_t) message;
    struct irq_slot slot;
};

// An MSI-X table entry as the guest programs it, and whether its slot and the
// hypervisor's message are live at the function, unmasked.
struct vmsix_entry {
    uint32_t address;
    _Atomic(uint32_t) upper;
    uint32_t data;
    uint32_t control;
    _Atomic(uint64_t) message;
    bool armed;
    struct irq_slot slot;
};

// A function's MSI-X. Its table's pages are the hypervisor's, which keeps the
// guest's entries and gives the function messages of its own for those the
// guest has unmasked while it has MSI-X enabled.
struct vmsix {
    bool enabled;
    size_t count;
    // The table's host address, and that of the first page it is on.
    uintptr_t table;
    uintptr_t page;
    struct vmsix_entry *entries;
};

struct vfunction;

// A physical function's SR-IOV capability as the guest has it, as Single Root
// I/O Virtualization and Sharing Specification 1.1, 3.3, defines it. Its
// control and NumVFs are the host's, which takes the guest's writes as they
// are; its System Page Size and VF BARs are the guest's own, the host's at 4
// KiB and where enumeration or ReBIOS put them. Each VF the guest enables is a
// function of its own, whose BARs are its slices of the VF BARs.
struct viov {
    // VF Enable and VF MSE as the guest last set them.
    uint32_t control;
    uint32_t page_size;
    // A 64-bit VF BAR at the index of its lower register, and one VF's size of
    // it on the host, which its VF Resizable BAR capability can change.
    uint64_t guest[PCI_SRIOV_NUM_BARS];
    uint8_t type_bits[PCI_SRIOV_NUM_BARS];
    uint64_t vf_size[PCI_SRIOV_NUM_BARS];
    // Its VFs, total_vfs of them once it first enabled any, count of them
    // enabled, at the routing ID offsets the host gave them.
    struct vfunction *vfs;
    struct pci_enum_function *functions;
    size_t count;
    uint16_t offset;
    uint16_t stride;
    size_t changes_logged;
};

struct vfunction {
    struct pci_enum_function *f;
    bool hidden;
    // A physical function's SR-IOV, NULL for the others; a VF's physical
    // function, and whether the guest reached its configuration space since
    // its enable, which reads its capabilities and maps its memory.
    struct viov *iov;
    struct vfunction *pf;
    bool ready;
    const struct pci_virt_hook *hook;
    void *hook_ctx;
    struct vmsi msi;
    struct vmsix msix;
    // A 64-bit BAR at the index of its lower register; a ROM at ROM_INDEX.
    struct vbar bars[BAR_COUNT + 1];
    uint32_t bus_numbers;
    uintptr_t mem_base;
    uintptr_t mem_limit;
    uintptr_t pref_base;
    uintptr_t pref_limit;
    bool pref_64;
    // Where its I/O BARs below 1000h are, whose ports the guest is given: 0
    // for the others.
    uint16_t legacy_io[BAR_COUNT];
    struct io_trap *io_traps;
    // A bridge's bus numbers and memory window registers as the host has them,
    // which the guest's writes do not reach.
    uint32_t host_buses;
    uint32_t host_windows[4];
    // Whether it is a bridge above the device that owns the legacy VGA
    // resources, and its VGA Enable bit as the guest has it while the VGA is
    // emulated and as the firmware left it.
    bool vga_path;
    bool vga_enable;
    bool vga_firmware;
    // Whether its MSI-X entries go back to the function once it decodes memory
    // again, after a reset took them away.
    bool msix_rearm;
    size_t resets_logged;
    size_t resizes_logged;
    // Whether a watch waits for the guest's first access to its BARs, which
    // calls watch_seen(), and where it has the ports of its I/O BARs: 0 for
    // none. Changed under virt.lock, and the ports with the other vCPUs out of
    // the guest too.
    _Atomic(bool) watching;
    void (*watch_seen)(void);
    uint16_t watch_io[BAR_COUNT];
    size_t watches_logged;
};

static struct {
    bool on;
    // The guest's configuration address, which never reaches the hardware: the
    // hypervisor makes every data access itself.
    uint32_t config_address;
    struct spinlock lock;
    struct vfunction *functions;
    size_t count;
    // The physical functions with VFs.
    struct vfunction **pfs;
    size_t pf_count;
    // The guest-physical addresses the processor implements.
    uint64_t address_limit;
    // The devices whose own VGA the legacy ports and the window at A0000h
    // reach, or NULL, and what runs when either changes.
    _Atomic(const struct pci_enum_function *) vga_ports;
    _Atomic(const struct pci_enum_function *) vga_window;
    void (*vga_changed)(void);
    // Whether either changed since vga_changed() last ran.
    _Atomic(bool) vga_change;
} virt;

// A guest page where BARs smaller than a page share it, or sit at another
// offset than in their host pages, so that no one host page can back it: the
// hypervisor reaches each of them for the guest.
#define PAGE_RESIDENTS 16
#define SHARED_PAGES 64

struct resident {
    struct vfunction *vf;
    size_t index;
};

struct shared_page {
    // 0 when unused.
    uint64_t page;
    int region;
    size_t count;
    struct resident residents[PAGE_RESIDENTS];
};

static struct shared_page shared_pages[SHARED_PAGES];

static uint16_t requester(const struct pci_enum_function *f) {
    return (uint16_t)(f->addr.bus << 8 | f->addr.device << 3 | f->addr.function);
}

static uint32_t all_ones(size_t size) {
    return size == 4 ? (uint32_t)0xffffffff : ((uint32_t)1 << (8 * size)) - 1;
}

// In the topology's order.
static uint32_t addr_key(struct pci_cfg_addr a) {
    return (uint32_t)a.segment << 16 | (uint32_t)a.bus << 8 | (uint32_t)a.device << 3 | a.function;
}

static struct vfunction *vfunction_find(struct pci_cfg_addr a) {
    uint32_t key = addr_key(a);
    uint32_t low = 0;
    uint32_t high = virt.count;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        uint32_t mkey = addr_key(virt.functions[mid].f->addr);
        if (mkey == key) {
            return &virt.functions[mid];
        }
        if (mkey < key) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return NULL;
}

// The functions in turn, each physical function's enabled VFs after it, from
// *cursor 0 on: NULL after the last.
static struct vfunction *each_function(uint64_t *cursor) {
    size_t i = (size_t)(*cursor >> 32);
    size_t k = (size_t)(uint32_t)*cursor;
    for (; i < virt.count; i++, k = 0) {
        struct vfunction *vf = &virt.functions[i];
        if (k == 0) {
            *cursor = (uint64_t)i << 32 | 1;
            return vf;
        }
        if (vf->iov != NULL && k <= vf->iov->count) {
            *cursor = (uint64_t)i << 32 | (k + 1);
            return &vf->iov->vfs[k - 1];
        }
    }
    *cursor = (uint64_t)i << 32;
    return NULL;
}

static uint64_t bar_mask(const struct vbar *b) {
    return ~(b->size - 1);
}

// The guest's pages for the BAR at guest, which must sit at the same offset in
// its page as the host's BAR does in the host's, as whole pages map.
static bool mappable(const struct vbar *b, uint64_t guest) {
    uintptr_t base = page_down(guest);
    uintptr_t end = page_up(guest + b->size);
    return ((guest ^ b->host) & (PAGE_SIZE - 1)) == 0 && end > base && end <= virt.address_limit
        && layout_mmio_free(base, end - base);
}

static void map_pages(uintptr_t guest, uintptr_t host, uintptr_t end) {
    if (end > guest) {
        gpt_map(guest, host, end - guest, GPT_RWX, MT_UC);
    }
}

static uintptr_t trap_start(const struct vbar *b, uint64_t at, size_t i) {
    return page_down(at + b->traps[i].offset);
}

static uintptr_t trap_end(const struct vbar *b, uint64_t at, size_t i) {
    return page_up(at + b->traps[i].offset + b->traps[i].size);
}

// Around the pages the guest reaches through the hypervisor, if any: none
// while a watch has the BAR.
static void map(const struct vbar *b) {
    if (b->watched) {
        return;
    }
    uintptr_t base = page_down(b->mapped);
    uintptr_t end = page_up(b->mapped + b->size);
    uint64_t host = page_down(b->host);
    uintptr_t at = base;
    for (size_t i = 0; i < b->trap_count; i++) {
        map_pages(at, host + (at - base), trap_start(b, b->mapped, i));
        if (trap_end(b, b->mapped, i) > at) {
            at = trap_end(b, b->mapped, i);
        }
    }
    map_pages(at, host + (at - base), end);
}

// Each of the hypervisor's regions to its pages of the BAR at at, or nowhere.
static void traps_move(const struct vbar *b, uint64_t at) {
    for (size_t i = 0; i < b->trap_count; i++) {
        uintptr_t start = trap_start(b, at, i);
        mmio_move(
            b->traps[i].region, at != 0 ? start : 0, at != 0 ? trap_end(b, at, i) - start : 0
        );
    }
}

// The watch's regions to the pages of the BAR at at that no trap has, while it
// watches the BAR, or nowhere.
static void watch_move(struct vbar *b, uint64_t at) {
    if (b->gaps[0].b == NULL) {
        return;
    }
    for (size_t n = 0; n <= BAR_TRAPS; n++) {
        struct watch_gap *g = &b->gaps[n];
        uintptr_t start = 0;
        uintptr_t end = 0;
        if (b->watched && at != 0 && n <= b->trap_count) {
            start = n == 0 ? page_down(at) : trap_end(b, at, n - 1);
            end = n == b->trap_count ? page_up(at + b->size) : trap_start(b, at, n);
        }
        if (end > start) {
            g->offset = start - page_down(at);
            mmio_move(g->region, start, end - start);
        } else {
            mmio_move(g->region, 0, 0);
        }
    }
}

// The hypervisor's mapping of the BAR's host pages, for the accesses it
// carries out while a watch has the BAR: false where it cannot be.
static bool watch_reach(const struct vbar *b) {
    if (b->host == 0) {
        return false;
    }
    uintptr_t host = page_down(b->host);
    uintptr_t end = page_up(b->host + b->size);
    if (end > (uint64_t)1 << 48) {
        return false;
    }
    mm_map_device(host, end - host);
    return true;
}

static bool overlaps(const struct vbar *b, uintptr_t base, uintptr_t end) {
    return b->mapped != 0 && page_down(b->mapped) < end && page_up(b->mapped + b->size) > base;
}

static bool sub_page(const struct vbar *b) {
    return b->size < PAGE_SIZE;
}

static bool page_arbitrate(uintptr_t page);

// What else is mapped in [base, end), which an unmapping there took away.
static void map_again(uintptr_t base, uintptr_t end) {
    uint64_t cursor = 0;
    for (struct vfunction *vf; (vf = each_function(&cursor)) != NULL; ) {
        for (size_t k = 0; k <= BAR_COUNT; k++) {
            struct vbar *b = &vf->bars[k];
            if (!overlaps(b, base, end)) {
                continue;
            }
            if (sub_page(b)) {
                page_arbitrate(page_down(b->mapped));
            } else {
                map(b);
            }
        }
    }
}

// The lower register's address bits all ones, or a 64-bit BAR's upper
// register's, as the guest sizes the BAR, a register at a time, which it may
// do with the memory decoding on.
static bool sizing(const struct vbar *b) {
    uint64_t mask = bar_mask(b);
    return (uint32_t)b->guest == ((uint32_t)mask & BAR_ADDRESS)
        || (b->kind == PCI_ENUM_BAR_MEM64 && (uint32_t)(b->guest >> 32) == (uint32_t)(mask >> 32));
}

static void bar_log(const struct vbar *b, const char *what) {
    uint64_t cursor = 0;
    for (const struct vfunction *vf; (vf = each_function(&cursor)) != NULL; ) {
        if (b < vf->bars || b > &vf->bars[BAR_COUNT]) {
            continue;
        }
        struct pci_cfg_addr a = vf->f->addr;
        size_t k = (unsigned int)(b - vf->bars);
        char name[8] = "ROM";
        if (k != ROM_INDEX) {
            snprintf(name, sizeof(name), "BAR%zu", k);
        }
        printf(
            "PCI " PCI_CFG_ADDR_FMT " %s at %#llx: %s\n",
            PCI_CFG_ADDR_ARGS(a), name, (unsigned long long)b->guest, what
        );
        return;
    }
}

// Whether the function decodes the space, as its command register says: its
// BARs there answer nothing while it does not (PCI Local Bus Specification
// 3.0, 6.2.2), and its ROM only while it decodes memory and the ROM is enabled
// too (PCI Local Bus Specification 3.0, 6.2.5.2).
static bool decodes(const struct pci_enum_function *f, uint16_t space) {
    return (pci_cfg_read(f->addr, PCI_COMMAND, 2) & space) != 0;
}

// Whether the function's memory decodes for the guest: a VF's while the guest
// has VF Enable and VF MSE set in its PF and has reached the VF since, as a
// VF's Memory Space Enable is read-only zero (Single Root I/O Virtualization
// and Sharing Specification 1.1, 3.3.3.4 and 3.4.1.3).
static bool memory_decoded(const struct vfunction *vf) {
    if (vf->pf != NULL) {
        return vf->ready && (vf->pf->iov->control & VFS_ON) == VFS_ON;
    }
    return decodes(vf->f, PCI_COMMAND_MEMORY);
}

// The control register that turns the function's memory decoding on at the
// host, and its bit: for a VF, its PF's VF MSE.
static struct pci_cfg_addr memory_switch(
    const struct vfunction *vf,
    uint32_t *reg,
    size_t *size,
    uint32_t *bit
) {
    if (vf->pf != NULL) {
        *reg = vf->pf->f->sriov_ext_cap + PCI_SRIOV_CTRL;
        *size = 2;
        *bit = PCI_SRIOV_CTRL_MSE;
        return vf->pf->f->addr;
    }
    *reg = PCI_COMMAND;
    *size = 2;
    *bit = PCI_COMMAND_MEMORY;
    return vf->f->addr;
}

// Whether the function decodes memory on the host.
static bool host_memory(const struct vfunction *vf) {
    uint32_t reg;
    size_t size;
    uint32_t bit;
    struct pci_cfg_addr a = memory_switch(vf, &reg, &size, &bit);
    return (pci_cfg_read(a, reg, size) & bit) != 0;
}

// Turns the function's memory decoding on at the host, for the hypervisor to
// reach its BARs, and returns what memory_release() puts back.
static uint32_t memory_hold(const struct vfunction *vf) {
    uint32_t reg;
    size_t size;
    uint32_t bit;
    struct pci_cfg_addr a = memory_switch(vf, &reg, &size, &bit);
    uint32_t old = pci_cfg_read(a, reg, size);
    pci_cfg_write(a, reg, size, old | bit);
    return old;
}

static void memory_release(const struct vfunction *vf, uint32_t old) {
    uint32_t reg;
    size_t size;
    uint32_t bit;
    struct pci_cfg_addr a = memory_switch(vf, &reg, &size, &bit);
    pci_cfg_write(a, reg, size, old);
}

// A BAR smaller than a page sits wherever the guest has nothing else, as the
// hypervisor reaches it where its page cannot be the host's.
static void sub_page_update(const struct vfunction *vf, struct vbar *b, bool is_rom) {
    uint64_t want = 0;
    if (b->guest != 0 && (!is_rom || b->enabled) && !sizing(b) && memory_decoded(vf)) {
        uintptr_t page = page_down(b->guest);
        if (b->host == 0) {
            bar_log(b, "in no place, as the host has it nowhere");
        } else if (page + PAGE_SIZE <= virt.address_limit && layout_mmio_free(page, PAGE_SIZE)) {
            want = b->guest;
        } else {
            bar_log(b, "in no place, as the guest has something else there");
        }
    }
    if (want == b->mapped) {
        return;
    }
    uint64_t old = b->mapped;
    b->mapped = want;
    if (want == 0 && b->trap_count != 0) {
        mmio_move(b->traps[0].region, 0, 0);
    }
    bool reached = false;
    if (old != 0) {
        reached = page_arbitrate(page_down(old));
    }
    if (want != 0 && page_down(want) != page_down(old)) {
        reached = page_arbitrate(page_down(want));
    }
    if (want != 0 && reached) {
        bar_log(b, "reached through the hypervisor");
    }
    gpt_flush();
}

// Takes the BAR's pages from the guest, and gives back what else is mapped
// there.
static void bar_unmap(struct vbar *b) {
    if (b->mapped == 0) {
        return;
    }
    uintptr_t base = page_down(b->mapped);
    uintptr_t end = page_up(b->mapped + b->size);
    b->mapped = 0;
    gpt_map(base, 0, end - base, 0, 0);
    map_again(base, end);
}

// Follows the guest's address and enables for the BAR. Where the guest puts it
// somewhere it cannot map, such as at the size mask while it sizes the BAR, or
// the host has it nowhere, as the firmware and ReBIOS left it unassigned, it
// is in no place, and the guest's accesses there decode nothing.
static void bar_update(const struct vfunction *vf, struct vbar *b, bool is_rom) {
    if (sub_page(b)) {
        sub_page_update(vf, b, is_rom);
        return;
    }
    uint64_t want = 0;
    if (b->guest != 0 && (!is_rom || b->enabled) && memory_decoded(vf)) {
        if (b->host == 0) {
            if (!sizing(b)) {
                bar_log(b, "in no place, as the host has it nowhere");
            }
        } else if (mappable(b, b->guest)) {
            want = b->guest;
        } else if (!sizing(b)) {
            bar_log(b, "in no place, as the guest has something else there");
        }
    }
    if (want == b->mapped) {
        return;
    }
    bar_unmap(b);
    if (want != 0) {
        b->mapped = want;
        map(b);
    }
    traps_move(b, want);
    watch_move(b, want);
    gpt_flush();
}

// The register at reg, if the hypervisor keeps it: its BAR, and whether it is
// the upper half of a 64-bit one.
static struct vbar *bar_at(struct vfunction *vf, uint32_t reg, bool *upper) {
    unsigned int bars = vf->f->header_type == PCI_HEADER_TYPE_BRIDGE ? 2 : BAR_COUNT;
    uint32_t rom = vf->f->header_type == PCI_HEADER_TYPE_BRIDGE
                 ? PCI_ROM_ADDRESS1
                 : PCI_ROM_ADDRESS;
    *upper = false;
    if (vf->pf != NULL) {
        return NULL;
    }
    if (reg == rom) {
        return vf->bars[ROM_INDEX].kind == PCI_ENUM_BAR_MEM32 ? &vf->bars[ROM_INDEX] : NULL;
    }
    if (reg < PCI_BASE_ADDRESS_0 || reg >= PCI_BASE_ADDRESS_0 + 4 * bars) {
        return NULL;
    }
    size_t i = (reg - PCI_BASE_ADDRESS_0) / 4;
    struct vbar *b = &vf->bars[i];
    if (b->kind == PCI_ENUM_BAR_MEM32 || b->kind == PCI_ENUM_BAR_MEM64) {
        return b;
    }
    if (i > 0 && vf->bars[i - 1].kind == PCI_ENUM_BAR_MEM64) {
        *upper = true;
        return &vf->bars[i - 1];
    }
    return NULL;
}

static bool is_bridge(const struct vfunction *vf) {
    return vf->f->header_type == PCI_HEADER_TYPE_BRIDGE;
}

static bool window_reg(const struct vfunction *vf, uint32_t reg) {
    return is_bridge(vf)
        && (reg == PCI_MEMORY_BASE || reg == PCI_PREF_MEMORY_BASE || reg == PCI_PREF_BASE_UPPER32
         || reg == PCI_PREF_LIMIT_UPPER32);
}

static uint32_t window_word(uintptr_t address) {
    return (uint32_t)(address >> 16) & WINDOW_ADDRESS;
}

// A memory BAR's register, or its lower one, as the host has it: a ROM that
// the host has nowhere stays off, whatever the guest enables.
static uint32_t bar_host_word(const struct vfunction *vf, size_t k, uint32_t *reg) {
    const struct vbar *b = &vf->bars[k];
    if (k == ROM_INDEX) {
        *reg = is_bridge(vf) ? PCI_ROM_ADDRESS1 : PCI_ROM_ADDRESS;
        bool enabled = b->enabled && b->host != 0;
        return ((uint32_t)b->host & PCI_ROM_ADDRESS_MASK)
             | (enabled ? PCI_ROM_ADDRESS_ENABLE : 0);
    }
    *reg = vf->f->bars[k].reg;
    return ((uint32_t)b->host & BAR_ADDRESS) | b->type_bits;
}

// The dword at reg of a register the hypervisor keeps.
static uint32_t kept_read(struct vfunction *vf, uint32_t reg) {
    bool upper;
    struct vbar *b = bar_at(vf, reg, &upper);
    if (b != NULL) {
        if (b == &vf->bars[ROM_INDEX]) {
            return ((uint32_t)b->guest & PCI_ROM_ADDRESS_MASK & (uint32_t)bar_mask(b))
                 | (b->enabled ? PCI_ROM_ADDRESS_ENABLE : 0);
        }
        if (upper) {
            return (uint32_t)((b->guest & bar_mask(b)) >> 32);
        }
        return ((uint32_t)b->guest & BAR_ADDRESS & (uint32_t)bar_mask(b)) | b->type_bits;
    }
    switch (reg) {
        case PCI_PRIMARY_BUS: {
            return (vf->bus_numbers & BUS_NUMBERS_VIRTUAL)
                 | (pci_cfg_read(vf->f->addr, reg, 4) & ~BUS_NUMBERS_VIRTUAL);
        }
        case PCI_MEMORY_BASE: {
            return window_word(vf->mem_base) | window_word(vf->mem_limit) << 16;
        }
        case PCI_PREF_MEMORY_BASE: {
            uint32_t width = vf->pref_64 ? PCI_PREF_RANGE_TYPE_64 : 0;
            return (window_word(vf->pref_base) | width)
                 | (window_word(vf->pref_limit) | width) << 16;
        }
        case PCI_PREF_BASE_UPPER32: {
            return vf->pref_64 ? (uint32_t)(vf->pref_base >> 32) : 0;
        }
        default: {
            return vf->pref_64 ? (uint32_t)(vf->pref_limit >> 32) : 0;
        }
    }
}

static void kept_write(struct vfunction *vf, uint32_t reg, uint32_t value) {
    bool upper;
    struct vbar *b = bar_at(vf, reg, &upper);
    if (b != NULL) {
        if (b == &vf->bars[ROM_INDEX]) {
            b->guest = value & PCI_ROM_ADDRESS_MASK & (uint32_t)bar_mask(b);
            b->enabled = (value & PCI_ROM_ADDRESS_ENABLE) != 0;
            // The function decodes its ROM where the host has it.
            uint32_t host_reg;
            pci_cfg_write(vf->f->addr, reg, 4, bar_host_word(vf, ROM_INDEX, &host_reg));
            bar_update(vf, b, true);
        } else if (upper) {
            b->guest = (b->guest & (uint64_t)0xffffffff) | ((uint64_t)value << 32 & bar_mask(b));
            bar_update(vf, b, false);
        } else {
            b->guest = (b->guest & ~(uint64_t)0xffffffff) | (value & BAR_ADDRESS & bar_mask(b));
            bar_update(vf, b, false);
        }
        return;
    }
    switch (reg) {
        case PCI_PRIMARY_BUS: {
            pci_cfg_write(vf->f->addr, reg + 3, 1, value >> 24);
            break;
        }
        case PCI_MEMORY_BASE: {
            vf->mem_base = (uint64_t)(value & WINDOW_ADDRESS) << 16;
            vf->mem_limit = (uint64_t)(value >> 16 & WINDOW_ADDRESS) << 16
                          | (PCI_MEMORY_GRANULE - 1);
            break;
        }
        case PCI_PREF_MEMORY_BASE: {
            vf->pref_base = (vf->pref_base & ~(uint64_t)0xffffffff)
                          | (uint64_t)(value & WINDOW_ADDRESS) << 16;
            vf->pref_limit = (vf->pref_limit & ~(uint64_t)0xffffffff)
                           | (uint64_t)(value >> 16 & WINDOW_ADDRESS) << 16
                           | (PCI_MEMORY_GRANULE - 1);
            break;
        }
        case PCI_PREF_BASE_UPPER32: {
            if (vf->pref_64) {
                vf->pref_base = (vf->pref_base & (uint64_t)0xffffffff) | (uint64_t)value << 32;
            }
            break;
        }
        default: {
            if (vf->pref_64) {
                vf->pref_limit = (vf->pref_limit & (uint64_t)0xffffffff) | (uint64_t)value << 32;
            }
            break;
        }
    }
}

static bool is_kept(struct vfunction *vf, uint32_t reg) {
    bool upper;
    return bar_at(vf, reg, &upper) != NULL || window_reg(vf, reg)
        || (is_bridge(vf) && reg == PCI_PRIMARY_BUS);
}

// The VGA Enable bit in the value of an access that reaches it on a bridge
// above the emulated VGA's device, else 0. The guest has its own bit there,
// set as firmware sets it on the bridges above the VGA it starts: Windows 7
// does not start a VGA device behind a bridge without it, and Linux 7.3.8's
// VGA arbiter gives such a device no legacy resources. The hardware's bit
// stays as the firmware left it, as the hypervisor answers the legacy ranges
// itself where the guest's bits route them, or the guest's while they route
// them to another device's own VGA (vga_route_update()).
static uint32_t vga_enable_bit(const struct vfunction *vf, uint32_t offset, size_t size) {
    if (vf == NULL || !vf->vga_path || !vga_emulated() || offset > PCI_BRIDGE_CONTROL
     || offset + size <= PCI_BRIDGE_CONTROL) {
        return 0;
    }
    return (uint32_t)PCI_BRIDGE_CTL_VGA << (8 * (PCI_BRIDGE_CONTROL - offset));
}

static uint32_t msi_data_reg(const struct vfunction *vf) {
    return vf->f->msi_cap + (vf->msi.wide ? PCI_MSI_DATA_64 : PCI_MSI_DATA_32);
}

// Whether the guest has its own of the MSI register at reg.
static bool msi_reg(const struct vfunction *vf, uint32_t reg) {
    uint32_t cap = vf->f->msi_cap;
    return cap != 0
        && (reg == cap || reg == cap + PCI_MSI_ADDRESS_LO || reg == msi_data_reg(vf)
         || (vf->msi.wide && reg == cap + PCI_MSI_ADDRESS_HI));
}

static uint32_t msi_read(struct vfunction *vf, uint32_t reg) {
    uint32_t cap = vf->f->msi_cap;
    if (reg == cap) {
        uint32_t hardware = pci_cfg_read(vf->f->addr, reg, 4);
        return (hardware & ~((uint32_t)(PCI_MSI_FLAGS_ENABLE | PCI_MSI_FLAGS_QSIZE) << 16))
             | (uint32_t)vf->msi.control << 16;
    }
    if (reg == cap + PCI_MSI_ADDRESS_LO) {
        return vf->msi.address;
    }
    return reg == msi_data_reg(vf)
         ? vf->msi.data
         : atomic_load_explicit(&vf->msi.upper, memory_order_relaxed);
}

// What a guest's message does where it goes: an interrupt, or a write of its
// data, as a function's message anywhere else is a memory write.
static void deliver_message(uint32_t upper, uint32_t address, uint32_t data) {
    if (upper == 0 && (address & MSI_ADDRESS_MASK) == MSI_ADDRESS_BASE) {
        vlapic_deliver_msi(address, data);
        return;
    }
    guest_mem_phys_write((uint64_t)upper << 32 | address, &data, sizeof(uint32_t));
}

// A function sending a multiple message's index puts it in the data's low bits
// (PCI Local Bus Specification 3.0, 6.8.3.4).
static void msi_taken(void *ctx, size_t index) {
    struct vfunction *vf = ctx;
    uint64_t message = atomic_load_explicit(&vf->msi.message, memory_order_acquire);
    uint32_t data = ((uint32_t)message & ~(vf->msi.slot.count - (uint32_t)1)) | (uint32_t)index;
    deliver_message(
        atomic_load_explicit(&vf->msi.upper, memory_order_relaxed), (uint32_t)(message >> 32), data
    );
}

// Where the IOMMUs send a guest's message that a slot backs: posted to the one
// vCPU it reaches where they can do what delivering it does, else to the slot,
// whose taking delivers it.
static void message_route(struct irq_slot *s, uint32_t upper, uint32_t address, uint32_t data) {
    if (!s->remapped || !remap_posting()) {
        return;
    }
    struct remap_target target;
    bool post = upper == 0 && vlapic_post_target(address, data, s->count, &target);
    irq_slot_route(s, post ? &target : NULL, (uint8_t)(data & ~(uint32_t)(s->count - 1)));
}

// The function's MSI after the guest changed it: off at the function while its
// vectors move, then on with the hypervisor's message, its Multiple Message
// Enable cut to what it can send.
static void msi_update(struct vfunction *vf) {
    struct vmsi *m = &vf->msi;
    struct pci_cfg_addr a = vf->f->addr;
    uint32_t cap = vf->f->msi_cap;
    atomic_store_explicit(
        &m->message, (uint64_t)m->address << 32 | (m->data & 0xffff), memory_order_release
    );
    uint16_t hardware = (uint16_t)pci_cfg_read(a, cap + PCI_MSI_FLAGS, 2);
    unsigned int capable = (hardware >> MSI_MMC_SHIFT) & 7;
    unsigned int enable = (m->control & PCI_MSI_FLAGS_QSIZE) >> MSI_MME_SHIFT;
    if (enable > capable) {
        enable = capable;
    }
    uint16_t control = (uint16_t)((hardware & ~(PCI_MSI_FLAGS_ENABLE | PCI_MSI_FLAGS_QSIZE))
                                | enable << MSI_MME_SHIFT);
    size_t count = (uint32_t)1 << enable;
    if ((m->control & PCI_MSI_FLAGS_ENABLE) == 0) {
        pci_cfg_write(a, cap + PCI_MSI_FLAGS, 2, control);
        irq_slot_free(&m->slot);
        return;
    }
    if (m->slot.cpu == NULL || m->slot.count != count) {
        pci_cfg_write(a, cap + PCI_MSI_FLAGS, 2, control);
        if (!irq_slot_place(&m->slot, vlapic_msi_target(m->address), count)) {
            printf(
                "PCI " PCI_CFG_ADDR_FMT ": no room for %zu MSI vectors\n",
                PCI_CFG_ADDR_ARGS(a), count
            );
            return;
        }
        uint32_t address;
        uint32_t data;
        irq_slot_message(&m->slot, &address, &data);
        pci_cfg_write(a, cap + PCI_MSI_ADDRESS_LO, 4, address);
        if (m->wide) {
            pci_cfg_write(a, cap + PCI_MSI_ADDRESS_HI, 4, 0);
        }
        pci_cfg_write(a, msi_data_reg(vf), 2, data);
    }
    uint32_t upper = atomic_load_explicit(&m->upper, memory_order_relaxed);
    message_route(&m->slot, upper, m->address, m->data);
    pci_cfg_write(a, cap + PCI_MSI_FLAGS, 2, control | PCI_MSI_FLAGS_ENABLE);
}

static void msi_write(struct vfunction *vf, uint32_t reg, uint32_t value) {
    uint32_t cap = vf->f->msi_cap;
    if (reg == cap) {
        vf->msi.control = (uint16_t)(value >> 16) & (PCI_MSI_FLAGS_ENABLE | PCI_MSI_FLAGS_QSIZE);
    } else if (reg == cap + PCI_MSI_ADDRESS_LO) {
        vf->msi.address = value & ~(uint32_t)3;
    } else if (reg == msi_data_reg(vf)) {
        vf->msi.data = value & 0xffff;
    } else {
        atomic_store_explicit(&vf->msi.upper, value, memory_order_relaxed);
    }
    msi_update(vf);
}

static void msix_taken(void *ctx, size_t index) {
    (void)index;
    struct vmsix_entry *e = ctx;
    uint64_t message = atomic_load_explicit(&e->message, memory_order_acquire);
    deliver_message(
        atomic_load_explicit(&e->upper, memory_order_relaxed), (uint32_t)(message >> 32),
        (uint32_t)message
    );
}

// The function's entry after the guest changed it or MSI-X Enable: masked at
// the function while it gets its vector and the hypervisor's message.
static void msix_sync(struct vfunction *vf, size_t i) {
    struct vmsix *x = &vf->msix;
    struct vmsix_entry *e = &x->entries[i];
    uint64_t at = x->table + (uint64_t)i * PCI_MSIX_ENTRY_SIZE;
    atomic_store_explicit(&e->message, (uint64_t)e->address << 32 | e->data, memory_order_release);
    uint32_t control = (uint32_t)mmio_read_host(at + PCI_MSIX_ENTRY_VECTOR_CTRL, 4);
    if (!x->enabled || (e->control & PCI_MSIX_ENTRY_CTRL_MASKBIT) != 0) {
        if (e->armed) {
            mmio_write_host(
                at + PCI_MSIX_ENTRY_VECTOR_CTRL, 4, control | PCI_MSIX_ENTRY_CTRL_MASKBIT
            );
            e->armed = false;
        }
        irq_slot_free(&e->slot);
        return;
    }
    if (e->slot.cpu == NULL) {
        struct pci_cfg_addr a = vf->f->addr;
        if (!irq_slot_place(&e->slot, vlapic_msi_target(e->address), 1)) {
            printf(
                "PCI " PCI_CFG_ADDR_FMT ": no room for MSI-X entry %zu\n",
                PCI_CFG_ADDR_ARGS(a), i
            );
            return;
        }
        uint32_t address;
        uint32_t data;
        irq_slot_message(&e->slot, &address, &data);
        mmio_write_host(at + PCI_MSIX_ENTRY_LOWER_ADDR, 4, address);
        mmio_write_host(at + PCI_MSIX_ENTRY_UPPER_ADDR, 4, 0);
        mmio_write_host(at + PCI_MSIX_ENTRY_DATA, 4, data);
    }
    uint32_t upper = atomic_load_explicit(&e->upper, memory_order_relaxed);
    message_route(&e->slot, upper, e->address, e->data);
    if (!e->armed) {
        mmio_write_host(
            at + PCI_MSIX_ENTRY_VECTOR_CTRL, 4, control & ~PCI_MSIX_ENTRY_CTRL_MASKBIT
        );
        e->armed = true;
    }
}

// The table's pages: entries the guest's, anything else the function's.
static uint64_t msix_read(struct vcpu *v, void *ctx, uint64_t offset, size_t size) {
    (void)v;
    struct vfunction *vf = ctx;
    struct vmsix *x = &vf->msix;
    uintptr_t hpa = x->page + offset;
    uint64_t at = hpa - x->table;
    if (at >= (uint64_t)x->count * PCI_MSIX_ENTRY_SIZE) {
        return mmio_read_host(hpa, size);
    }
    spinlock_acquire(&virt.lock);
    const struct vmsix_entry *e = &x->entries[at / PCI_MSIX_ENTRY_SIZE];
    uint32_t upper = atomic_load_explicit(&e->upper, memory_order_relaxed);
    uint32_t words[] = { e->address, upper, e->data, e->control };
    spinlock_release(&virt.lock);
    uint64_t value = 0;
    memcpy(&value, (const uint8_t *)words + at % PCI_MSIX_ENTRY_SIZE, size);
    return value;
}

static void msix_write(struct vcpu *v, void *ctx, uint64_t offset, size_t size, uint64_t value) {
    (void)v;
    struct vfunction *vf = ctx;
    struct vmsix *x = &vf->msix;
    uintptr_t hpa = x->page + offset;
    uint64_t at = hpa - x->table;
    if (at >= (uint64_t)x->count * PCI_MSIX_ENTRY_SIZE) {
        mmio_write_host(hpa, size, value);
        return;
    }
    spinlock_acquire(&virt.lock);
    size_t i = (unsigned int)(at / PCI_MSIX_ENTRY_SIZE);
    struct vmsix_entry *e = &x->entries[i];
    uint32_t upper = atomic_load_explicit(&e->upper, memory_order_relaxed);
    uint32_t words[] = { e->address, upper, e->data, e->control };
    memcpy((uint8_t *)words + at % PCI_MSIX_ENTRY_SIZE, &value, size);
    e->address = words[0] & ~(uint32_t)3;
    atomic_store_explicit(&e->upper, words[1], memory_order_relaxed);
    e->data = words[2];
    e->control = words[3];
    msix_sync(vf, i);
    spinlock_release(&virt.lock);
}

static const struct mmio_ops msix_ops = { .read = msix_read, .write = msix_write };

struct shared_target {
    struct vfunction *vf;
    uintptr_t hpa;
    bool msix;
    const struct mmio_ops *ops;
    void *ctx;
    uint64_t offset;
};

// The BAR of the page an access falls in, if any, found under the lock, which
// msix_read() and msix_write() take themselves.
static bool shared_target(
    const struct shared_page *sp,
    uint64_t offset,
    size_t size,
    struct shared_target *t
) {
    bool found = false;
    spinlock_acquire(&virt.lock);
    uintptr_t gpa = sp->page + offset;
    for (size_t i = 0; i < sp->count && !found; i++) {
        struct vfunction *vf = sp->residents[i].vf;
        const struct vbar *b = &vf->bars[sp->residents[i].index];
        if (gpa >= b->mapped && gpa + size <= b->mapped + b->size) {
            *t = (struct shared_target){
                vf, b->host + (gpa - b->mapped), b->trap_count != 0, b->sub_page_ops,
                b->sub_page_ctx, gpa - b->mapped
            };
            found = true;
        }
    }
    spinlock_release(&virt.lock);
    return found;
}

static uint64_t shared_read(struct vcpu *v, void *ctx, uint64_t offset, size_t size) {
    struct shared_target t;
    if (!shared_target(ctx, offset, size, &t)) {
        return size == 8 ? UINT64_MAX : all_ones(size);
    }
    if (t.ops != NULL) {
        return t.ops->read(v, t.ctx, t.offset, size);
    }
    if (t.msix) {
        return msix_read(v, t.vf, t.hpa - t.vf->msix.page, size);
    }
    return mmio_read_host(t.hpa, size);
}

static void shared_write(struct vcpu *v, void *ctx, uint64_t offset, size_t size, uint64_t value) {
    struct shared_target t;
    if (!shared_target(ctx, offset, size, &t)) {
        return;
    }
    if (t.ops != NULL) {
        t.ops->write(v, t.ctx, t.offset, size, value);
    } else if (t.msix) {
        msix_write(v, t.vf, t.hpa - t.vf->msix.page, size, value);
    } else {
        mmio_write_host(t.hpa, size, value);
    }
}

static const struct mmio_ops shared_ops = { .read = shared_read, .write = shared_write };

static struct shared_page *shared_find(uint64_t page) {
    for (size_t i = 0; i < SHARED_PAGES; i++) {
        if (shared_pages[i].page == page) {
            return &shared_pages[i];
        }
    }
    return NULL;
}

static struct shared_page *shared_take(uintptr_t page) {
    for (size_t i = 0; i < SHARED_PAGES; i++) {
        struct shared_page *sp = &shared_pages[i];
        if (sp->page != 0) {
            continue;
        }
        if (sp->region < 0) {
            sp->region = mmio_register(page, PAGE_SIZE, &shared_ops, sp);
            if (sp->region < 0) {
                return NULL;
            }
        } else {
            mmio_move(sp->region, page, PAGE_SIZE);
        }
        sp->page = page;
        return sp;
    }
    return NULL;
}

// What the guest reaches in a page holding BARs smaller than a page: the host
// page where one BAR alone is there, at its host offset, else each of them
// through the hypervisor, which it returns whether it does. An MSI-X table's
// region stands in for a host page.
static bool page_arbitrate(uintptr_t page) {
    struct resident found[PAGE_RESIDENTS];
    size_t n = 0;
    for (size_t i = 0; i < virt.count; i++) {
        struct vfunction *vf = &virt.functions[i];
        for (size_t k = 0; k <= BAR_COUNT && n < PAGE_RESIDENTS; k++) {
            const struct vbar *b = &vf->bars[k];
            if (b->size != 0 && sub_page(b) && b->mapped != 0 && page_down(b->mapped) == page) {
                found[n++] = (struct resident){ vf, k };
            }
        }
    }
    struct shared_page *sp = shared_find(page);
    struct vbar *only = n == 1 ? &found[0].vf->bars[found[0].index] : NULL;
    bool direct = only != NULL && only->sub_page_ops == NULL
               && ((only->mapped ^ only->host) & (PAGE_SIZE - 1)) == 0;
    gpt_map(page, 0, PAGE_SIZE, 0, 0);
    if (n == 0 || direct) {
        if (sp != NULL) {
            mmio_move(sp->region, 0, 0);
            sp->page = 0;
        }
        if (direct && only->trap_count != 0) {
            mmio_move(only->traps[0].region, page, PAGE_SIZE);
        } else if (direct) {
            gpt_map(page, page_down(only->host), PAGE_SIZE, GPT_RWX, MT_UC);
        }
        return false;
    }

    for (size_t i = 0; i < n; i++) {
        struct vbar *b = &found[i].vf->bars[found[i].index];
        if (b->trap_count != 0) {
            mmio_move(b->traps[0].region, 0, 0);
        }
    }
    if (sp == NULL) {
        sp = shared_take(page);
    }
    if (sp == NULL) {
        printf("PCI: no room to reach the BARs at %#llx\n", (unsigned long long)page);
        return false;
    }
    memcpy(sp->residents, found, n * sizeof(struct resident));
    sp->count = n;
    return true;
}

// MSI-X Enable as the guest sets it: the entries it unmasked get their vectors
// before the function may send, and lose them after it may not.
static void msix_control(struct vfunction *vf, uint32_t value) {
    struct vmsix *x = &vf->msix;
    struct pci_cfg_addr a = vf->f->addr;
    uint32_t reg = vf->f->msix_cap;
    bool enable = (value >> 16 & PCI_MSIX_FLAGS_ENABLE) != 0;
    if (enable == x->enabled) {
        pci_cfg_write(a, reg, 4, value);
        return;
    }
    x->enabled = enable;
    if (!enable) {
        pci_cfg_write(a, reg, 4, value);
    }
    for (size_t i = 0; i < x->count; i++) {
        msix_sync(vf, i);
    }
    if (enable) {
        pci_cfg_write(a, reg, 4, value);
    }
}

// Disabled, as after a reset, every entry masked at the function, the guest's
// entries what the function held. Memory decoding is on meanwhile.
static void msix_init(struct vfunction *vf) {
    struct pci_enum_function *f = vf->f;
    struct vmsix *x = &vf->msix;
    uint32_t control = pci_cfg_read(f->addr, f->msix_cap + PCI_MSIX_FLAGS, 2);
    uint32_t table = pci_cfg_read(f->addr, f->msix_cap + PCI_MSIX_TABLE, 4);
    unsigned int bir = table & PCI_MSIX_TABLE_BIR;
    struct vbar *b = bir < BAR_COUNT ? &vf->bars[bir] : NULL;
    x->count = (control & PCI_MSIX_FLAGS_QSIZE) + 1;
    uint64_t offset = table & ~PCI_MSIX_TABLE_BIR;
    // A table in a BAR the host has nowhere is nowhere to the guest either.
    if (b == NULL || b->size == 0 || b->host == 0
     || offset + (uint64_t)x->count * PCI_MSIX_ENTRY_SIZE > b->size) {
        x->count = 0;
        return;
    }
    // Without a region of its own, the guest has the table as it is. A VF
    // enabled again takes the region and entries it had.
    int region = b->trap_count != 0 ? b->traps[0].region : mmio_register(0, 0, &msix_ops, vf);
    if (region < 0) {
        x->count = 0;
        return;
    }
    pci_cfg_write(f->addr, f->msix_cap + PCI_MSIX_FLAGS, 2, control & ~PCI_MSIX_FLAGS_ENABLE);
    x->enabled = false;
    x->table = b->host + offset;
    x->page = page_down(x->table);
    mm_map_device(x->page, page_up(x->table + (uint64_t)x->count * PCI_MSIX_ENTRY_SIZE) - x->page);
    if (x->entries == NULL) {
        x->entries = kmalloc(x->count * sizeof(struct vmsix_entry));
    }
    uint32_t command = memory_hold(vf);
    for (size_t i = 0; i < x->count; i++) {
        struct vmsix_entry *e = &x->entries[i];
        uint64_t at = x->table + (uint64_t)i * PCI_MSIX_ENTRY_SIZE;
        e->address = (uint32_t)mmio_read_host(at + PCI_MSIX_ENTRY_LOWER_ADDR, 4);
        uint32_t upper = (uint32_t)mmio_read_host(at + PCI_MSIX_ENTRY_UPPER_ADDR, 4);
        atomic_store_explicit(&e->upper, upper, memory_order_relaxed);
        e->data = (uint32_t)mmio_read_host(at + PCI_MSIX_ENTRY_DATA, 4);
        e->control = (uint32_t)mmio_read_host(at + PCI_MSIX_ENTRY_VECTOR_CTRL, 4);
        mmio_write_host(
            at + PCI_MSIX_ENTRY_VECTOR_CTRL, 4, e->control | PCI_MSIX_ENTRY_CTRL_MASKBIT
        );
        e->armed = false;
        e->slot = (struct irq_slot){ .taken = msix_taken, .ctx = e, .requester = requester(f) };
    }
    memory_release(vf, command);
    b->traps[0] = (struct bar_trap){ offset, (uint64_t)x->count * PCI_MSIX_ENTRY_SIZE, region };
    b->trap_count = 1;
}

static void msi_init(struct vfunction *vf) {
    struct vmsi *m = &vf->msi;
    struct pci_cfg_addr a = vf->f->addr;
    uint32_t cap = vf->f->msi_cap;
    uint16_t control = (uint16_t)pci_cfg_read(a, cap + PCI_MSI_FLAGS, 2);
    m->wide = (control & PCI_MSI_FLAGS_64BIT) != 0;
    // Disabled, as after a reset: the guest enables what it uses.
    m->control = control & PCI_MSI_FLAGS_QSIZE;
    pci_cfg_write(a, cap + PCI_MSI_FLAGS, 2, control & ~PCI_MSI_FLAGS_ENABLE);
    m->address = pci_cfg_read(a, cap + PCI_MSI_ADDRESS_LO, 4);
    uint32_t upper = m->wide ? pci_cfg_read(a, cap + PCI_MSI_ADDRESS_HI, 4) : 0;
    atomic_store_explicit(&m->upper, upper, memory_order_relaxed);
    m->data = pci_cfg_read(a, msi_data_reg(vf), 2);
    m->slot = (struct irq_slot){ .taken = msi_taken, .ctx = vf, .requester = requester(vf->f) };
}

static bool in_rebar(const struct vfunction *vf, uint32_t offset) {
    uint32_t cap = vf->f->rebar_ext_cap;
    return cap != 0 && offset >= cap && offset < cap + REBAR_SIZE;
}

// The largest encoding of the BAR's size that the host has room for at the
// BAR's base: the firmware's size, from before ReBIOS shrank it, or its own.
static unsigned int rebar_most(const struct vfunction *vf, size_t index) {
    if (index >= BAR_COUNT || vf->bars[index].size < ((size_t)1 << REBAR_ENCODING_BASE)) {
        return 0;
    }
    const struct pci_enum_bar *bar = &vf->f->bars[index];
    size_t room = bar->room > bar->size ? bar->room : bar->size;
    return (unsigned int)(63 - __builtin_clzll(room)) - REBAR_ENCODING_BASE;
}

// What the guest reads of a Resizable BAR capability: only the sizes the host
// has room for at each BAR's base, which pci_enum_rebar_resize() carries out.
static uint32_t rebar_read(const struct vfunction *vf, uint32_t offset, size_t size) {
    struct pci_cfg_addr a = vf->f->addr;
    uint32_t cap = vf->f->rebar_ext_cap;
    uint32_t reg = offset & ~(uint32_t)3;
    uint32_t value = pci_cfg_read(a, reg, 4);
    uint32_t at = reg - cap;
    if (at >= 4 && at - 4 < REBAR_SIZE - 4) {
        bool control = (at - 4) % REBAR_PAIR != 0;
        uint32_t control_reg = control ? reg : reg + 4;
        uint32_t index = pci_cfg_read(a, control_reg, 4) & REBAR_INDEX;
        unsigned int most = rebar_most(vf, index);
        for (size_t e = most + 1; e <= REBAR_LAST; e++) {
            if (control && e >= REBAR_CAPABILITY_SIZES) {
                value &= ~((uint32_t)1 << (e - REBAR_CAPABILITY_SIZES + REBAR_CONTROL_SHIFT));
            } else if (!control && e < REBAR_CAPABILITY_SIZES) {
                value &= ~((uint32_t)1 << (e + REBAR_CAPABILITY_SHIFT));
            }
        }
    }
    return (value >> (8 * (offset & 3))) & all_ones(size);
}

// A guest's change of a Resizable BAR's size, which the host takes where it
// has room for it at the BAR's base, the guest's copy of the BAR then of the
// new size, its address's bits below the size clear, as the hardware's are;
// any other, and writes to the read-only registers, change nothing.
static void rebar_write(struct vfunction *vf, uint32_t offset, size_t size, uint32_t value) {
    struct pci_cfg_addr a = vf->f->addr;
    uint32_t reg = offset & ~(uint32_t)3;
    uint32_t at = reg - vf->f->rebar_ext_cap;
    if (at < 8 || (at - 4) % REBAR_PAIR == 0) {
        return;
    }
    unsigned int shift = 8 * (offset & 3);
    uint32_t mask = all_ones(size) << shift;
    uint32_t old = pci_cfg_read(a, reg, 4);
    uint32_t now = (old & ~mask) | ((value << shift) & mask);
    unsigned int from = (old & REBAR_SIZE_FIELD) >> REBAR_SIZE_SHIFT;
    unsigned int to = (now & REBAR_SIZE_FIELD) >> REBAR_SIZE_SHIFT;
    size_t index = old & REBAR_INDEX;
    if (to == from) {
        return;
    }
    size_t bytes = to <= REBAR_LAST ? (size_t)1 << (to + REBAR_ENCODING_BASE) : 0;
    if (index >= BAR_COUNT || bytes == 0 || to > rebar_most(vf, index)
     || !pci_enum_rebar_resize(vf->f, index, bytes)) {
        if (vf->resizes_logged < RESETS_LOGGED) {
            vf->resizes_logged++;
            printf(
                "PCI " PCI_CFG_ADDR_FMT " BAR%zu: a resize to 0x%llx refused, as the host has no "
                "room for it\n",
                PCI_CFG_ADDR_ARGS(a), index, (unsigned long long)bytes
            );
        }
        return;
    }
    struct vbar *b = &vf->bars[index];
    bar_unmap(b);
    traps_move(b, 0);
    watch_move(b, 0);
    gpt_flush();
    b->size = vf->f->bars[index].size;
    b->guest &= bar_mask(b);
    if (b->gaps[0].b != NULL) {
        watch_reach(b);
    }
    bar_update(vf, b, false);
}

// Whether offset is in the function's SR-IOV capability, which a physical
// function with VFs has as the guest's.
static bool in_sriov(const struct vfunction *vf, uint32_t offset) {
    uint32_t cap = vf->f->sriov_ext_cap;
    return vf->iov != NULL && offset >= cap && offset < cap + SRIOV_SIZE;
}

// The VF BAR whose register is VF BAR i, if implemented: b its index, that of
// a 64-bit one's lower register, and whether i is its upper one.
static bool vf_bar_at(const struct vfunction *pf, size_t i, size_t *b, bool *upper) {
    const struct pci_enum_function *f = pf->f;
    *b = i;
    *upper = false;
    if (pci_enum_vf_span(f, i) != 0) {
        return true;
    }
    if (i > 0 && f->vf_bars[i - 1].kind == PCI_ENUM_BAR_MEM64 && pci_enum_vf_span(f, i - 1) != 0) {
        *b = i - 1;
        *upper = true;
        return true;
    }
    return false;
}

// One VF's memory of VF BAR b as the guest sizes it, as the host's at 4 KiB
// would be at the guest's System Page Size: a multiple of it, as Single Root
// I/O Virtualization and Sharing Specification 1.1, 3.3.13, asks. With other
// than one bit set, which the specification leaves undefined, 4 KiB.
static uint64_t vf_guest_size(const struct vfunction *pf, size_t b) {
    uint64_t size = pf->iov->vf_size[b];
    uint32_t pages = pf->iov->page_size;
    uint64_t page = PAGE_SIZE;
    if (pages != 0 && (pages & (pages - 1)) == 0) {
        page <<= __builtin_ctz(pages);
    }
    return size > page ? size : page;
}

// Where VF k's memory of VF BAR b is for the guest: 0 where the guest has the
// VF BAR nowhere.
static uint64_t vf_guest_base(const struct vfunction *pf, size_t b, size_t k) {
    uint64_t size = vf_guest_size(pf, b);
    uint64_t base = pf->iov->guest[b] & ~(size - 1);
    return base != 0 ? base + k * size : 0;
}

static uint32_t vf_bar_read(const struct vfunction *pf, size_t i) {
    size_t b;
    bool upper;
    if (!vf_bar_at(pf, i, &b, &upper)) {
        return 0;
    }
    uint64_t address = pf->iov->guest[b] & ~(vf_guest_size(pf, b) - 1);
    if (upper) {
        return (uint32_t)(address >> 32);
    }
    return ((uint32_t)address & BAR_ADDRESS) | pf->iov->type_bits[b];
}

static void vf_bar_write(struct vfunction *pf, size_t i, uint32_t value) {
    size_t b;
    bool upper;
    if (!vf_bar_at(pf, i, &b, &upper)) {
        return;
    }
    struct viov *iov = pf->iov;
    uint64_t mask = ~(vf_guest_size(pf, b) - 1);
    if (upper) {
        iov->guest[b] = (iov->guest[b] & (uint64_t)0xffffffff) | ((uint64_t)value << 32 & mask);
    } else {
        iov->guest[b] = (iov->guest[b] & ~(uint64_t)0xffffffff) | (value & BAR_ADDRESS & mask);
    }
    for (size_t k = 0; k < iov->count; k++) {
        struct vfunction *vf = &iov->vfs[k];
        vf->bars[b].guest = vf_guest_base(pf, b, k);
        bar_update(vf, &vf->bars[b], false);
    }
}

// VF k as its PF's routing ID offsets place it, for the guest to reach, which
// makes it ready; its BARs its slices of the VF BARs, mapped from then on, but
// for those past the room the host has for the VF BAR. A VF enabled again
// keeps what it had of the hypervisor's.
static void vf_place(struct vfunction *pf, size_t k) {
    struct viov *iov = pf->iov;
    struct vfunction *vf = &iov->vfs[k];
    struct pci_enum_function *f = &iov->functions[k];
    uint16_t rid = (uint16_t)(requester(pf->f) + iov->offset + k * iov->stride);
    f->addr = (struct pci_cfg_addr){
        pf->f->addr.segment, (uint8_t)(rid >> 8), (rid >> 3) & 0x1f, rid & 7
    };
    if (vf->f == NULL) {
        *vf = (struct vfunction){ .f = f, .pf = pf };
    }
    vf->ready = false;
    for (size_t b = 0; b < PCI_SRIOV_NUM_BARS; b++) {
        const struct pci_enum_bar *bar = &pf->f->vf_bars[b];
        struct vbar *v = &vf->bars[b];
        if (pci_enum_vf_span(pf->f, b) == 0) {
            continue;
        }
        uint64_t size = iov->vf_size[b];
        bool room = bar->base != 0 && (k + 1) * size <= pci_enum_vf_span(pf->f, b);
        v->kind = bar->kind;
        v->type_bits = iov->type_bits[b];
        v->size = size;
        v->host = room ? bar->base + k * size : 0;
        v->guest = vf_guest_base(pf, b, k);
    }
}

// The first time since its enable that the guest reaches a VF, which it may
// once the VF had time to start (Single Root I/O Virtualization and Sharing
// Specification 1.1, 3.3.3.1): its capabilities, its MSI and MSI-X as after a
// reset, and its memory.
static void vf_ready(struct vfunction *vf) {
    pci_enum_vf_read(vf->f, vf->pf->f);
    if (vf->f->msi_cap != 0) {
        msi_init(vf);
    }
    vf->msix.count = 0;
    if (vf->f->msix_cap != 0) {
        msix_init(vf);
    }
    vf->ready = true;
    for (size_t b = 0; b < BAR_COUNT; b++) {
        if (vf->bars[b].size != 0) {
            bar_update(vf, &vf->bars[b], false);
        }
    }
}

// The VF at a, made ready, or NULL where no physical function has one enabled
// there.
static struct vfunction *vf_find(struct pci_cfg_addr a) {
    uint16_t rid = (uint16_t)(a.bus << 8 | a.device << 3 | a.function);
    for (size_t i = 0; i < virt.pf_count; i++) {
        struct vfunction *pf = virt.pfs[i];
        struct viov *iov = pf->iov;
        if (iov->count == 0 || pf->f->addr.segment != a.segment) {
            continue;
        }
        uint16_t delta = (uint16_t)(rid - requester(pf->f) - iov->offset);
        size_t k = iov->stride != 0 ? delta / iov->stride : 0;
        bool on = iov->stride != 0 ? delta % iov->stride == 0 : delta == 0;
        if (!on || k >= iov->count) {
            continue;
        }
        struct vfunction *vf = &iov->vfs[k];
        if (!vf->ready) {
            vf_ready(vf);
        }
        return vf;
    }
    return NULL;
}

static void vfs_log(struct vfunction *pf, const char *what, size_t count) {
    struct viov *iov = pf->iov;
    if (iov->changes_logged >= VF_CHANGES_LOGGED) {
        return;
    }
    iov->changes_logged++;
    printf("PCI " PCI_CFG_ADDR_FMT ": %zu VFs %s", PCI_CFG_ADDR_ARGS(pf->f->addr), count, what);
    if (iov->count != 0) {
        printf(", the first at " PCI_CFG_ADDR_FMT, PCI_CFG_ADDR_ARGS(iov->functions[0].addr));
    }
    printf("\n");
}

// The VFs that VF Enable rising brings: as many as NumVFs, up to TotalVFs.
// Where the guest's System Page Size is larger than 4 KiB, each VF's memory
// past the host's reads as nothing.
static void vfs_enable(struct vfunction *pf) {
    struct viov *iov = pf->iov;
    const struct pci_enum_function *f = pf->f;
    uint32_t cap = f->sriov_ext_cap;
    size_t count = pci_cfg_read(f->addr, cap + PCI_SRIOV_NUM_VF, 2);
    if (count > f->total_vfs) {
        count = f->total_vfs;
    }
    iov->offset = (uint16_t)pci_cfg_read(f->addr, cap + PCI_SRIOV_VF_OFFSET, 2);
    iov->stride = (uint16_t)pci_cfg_read(f->addr, cap + PCI_SRIOV_VF_STRIDE, 2);
    if (iov->vfs == NULL && count != 0) {
        iov->vfs = kmalloc(f->total_vfs * sizeof(struct vfunction));
        iov->functions = kmalloc(f->total_vfs * sizeof(struct pci_enum_function));
    }
    for (size_t k = 0; k < count; k++) {
        vf_place(pf, k);
    }
    iov->count = count;
    vfs_log(pf, "enabled", count);
    for (size_t b = 0; b < PCI_SRIOV_NUM_BARS && count != 0; b++) {
        if (pci_enum_vf_span(f, b) != 0 && vf_guest_size(pf, b) > iov->vf_size[b]) {
            vfs_log(pf, "with a System Page Size larger than their memory", count);
            break;
        }
    }
}

// The VFs going as VF Enable falls, or as a reset took them: their messages
// stop, and their memory is unmapped.
static void vfs_disable(struct vfunction *pf) {
    struct viov *iov = pf->iov;
    for (size_t k = 0; k < iov->count; k++) {
        struct vfunction *vf = &iov->vfs[k];
        if (vf->ready) {
            vf->ready = false;
            irq_slot_free(&vf->msi.slot);
            vf->msix.enabled = false;
            for (size_t i = 0; i < vf->msix.count; i++) {
                vf->msix.entries[i].armed = false;
                irq_slot_free(&vf->msix.entries[i].slot);
            }
        }
        for (size_t b = 0; b < BAR_COUNT; b++) {
            if (vf->bars[b].size != 0) {
                bar_update(vf, &vf->bars[b], false);
            }
        }
    }
    size_t count = iov->count;
    iov->count = 0;
    if (count != 0) {
        vfs_log(pf, "disabled", count);
    }
}

// What the host's SR-IOV capability holds of ReBIOS's: its VF BARs where
// enumeration or ReBIOS put them, and the System Page Size of 4 KiB.
static void iov_host_set(const struct vfunction *pf) {
    const struct pci_enum_function *f = pf->f;
    uint32_t cap = f->sriov_ext_cap;
    if (pci_cfg_read(f->addr, cap + PCI_SRIOV_SYS_PGSIZE, 4) != SRIOV_PAGE_4K) {
        pci_cfg_write(f->addr, cap + PCI_SRIOV_SYS_PGSIZE, 4, SRIOV_PAGE_4K);
    }
    for (size_t b = 0; b < PCI_SRIOV_NUM_BARS; b++) {
        const struct pci_enum_bar *bar = &f->vf_bars[b];
        if (pci_enum_vf_span(f, b) == 0 || bar->base == 0) {
            continue;
        }
        uint32_t reg = cap + PCI_SRIOV_BAR + 4 * (uint32_t)b;
        uint32_t low = ((uint32_t)bar->base & BAR_ADDRESS) | pf->iov->type_bits[b];
        if (bar->kind == PCI_ENUM_BAR_MEM64
         && pci_cfg_read(f->addr, reg + 4, 4) != (uint32_t)(bar->base >> 32)) {
            pci_cfg_write(f->addr, reg + 4, 4, (uint32_t)(bar->base >> 32));
        }
        if (pci_cfg_read(f->addr, reg, 4) != low) {
            pci_cfg_write(f->addr, reg, 4, low);
        }
    }
}

// SR-IOV Control as the guest writes it, which the host takes as it is: the
// VFs VF Enable brings get functions of their own after it rises, those it
// takes lose them before it falls, and VF MSE maps and unmaps their memory.
static void iov_control(struct vfunction *pf, uint32_t control) {
    struct viov *iov = pf->iov;
    bool was = (iov->control & PCI_SRIOV_CTRL_VFE) != 0;
    bool now = (control & PCI_SRIOV_CTRL_VFE) != 0;
    if (was && !now) {
        vfs_disable(pf);
    }
    if (!was && now) {
        iov_host_set(pf);
    }
    pci_cfg_write(pf->f->addr, pf->f->sriov_ext_cap + PCI_SRIOV_CTRL, 2, control);
    iov->control = control & VFS_ON;
    if (!was && now) {
        vfs_enable(pf);
        return;
    }
    for (size_t k = 0; k < iov->count; k++) {
        struct vfunction *vf = &iov->vfs[k];
        for (size_t b = 0; b < BAR_COUNT; b++) {
            if (vf->bars[b].size != 0) {
                bar_update(vf, &vf->bars[b], false);
            }
        }
    }
}

static uint32_t iov_read(const struct vfunction *pf, uint32_t offset, size_t size) {
    uint32_t reg = offset & ~(uint32_t)3;
    uint32_t at = reg - pf->f->sriov_ext_cap;
    uint32_t value;
    if (at >= PCI_SRIOV_BAR && at < PCI_SRIOV_BAR + 4 * PCI_SRIOV_NUM_BARS) {
        value = vf_bar_read(pf, (at - PCI_SRIOV_BAR) / 4);
    } else if (at == PCI_SRIOV_SYS_PGSIZE) {
        value = pf->iov->page_size;
    } else {
        value = pci_cfg_read(pf->f->addr, reg, 4);
    }
    return (value >> (8 * (offset & 3))) & all_ones(size);
}

// The System Page Size and VF BARs are the guest's own, the System Page Size
// written only while VF Enable is clear, as the specification asks (3.3.13).
// The rest is the host's, which takes the guest's writes, the status bits
// clearing where written as ones.
static void iov_write(struct vfunction *pf, uint32_t offset, size_t size, uint32_t value) {
    struct viov *iov = pf->iov;
    uint32_t reg = offset & ~(uint32_t)3;
    uint32_t at = reg - pf->f->sriov_ext_cap;
    unsigned int shift = 8 * (offset & 3);
    uint32_t mask = all_ones(size) << shift;
    uint32_t bits = (value << shift) & mask;
    if (at >= PCI_SRIOV_BAR && at < PCI_SRIOV_BAR + 4 * PCI_SRIOV_NUM_BARS) {
        size_t i = (at - PCI_SRIOV_BAR) / 4;
        vf_bar_write(pf, i, (vf_bar_read(pf, i) & ~mask) | bits);
    } else if (at == PCI_SRIOV_SYS_PGSIZE) {
        if ((iov->control & PCI_SRIOV_CTRL_VFE) == 0) {
            iov->page_size = (iov->page_size & ~mask) | bits;
        }
    } else if (at == PCI_SRIOV_CTRL) {
        if ((mask & 0xffff) != 0) {
            uint32_t control = pci_cfg_read(pf->f->addr, reg, 2);
            iov_control(pf, (control & ~mask) | (bits & 0xffff));
        }
        if ((mask >> 16) != 0) {
            pci_cfg_write(pf->f->addr, reg + PCI_SRIOV_STATUS - PCI_SRIOV_CTRL, 2, bits >> 16);
        }
    } else {
        pci_cfg_write(pf->f->addr, offset, size, value);
    }
}

static bool in_vf_rebar(const struct vfunction *vf, uint32_t offset) {
    uint32_t cap = vf->f->vf_rebar_ext_cap;
    return vf->iov != NULL && cap != 0 && offset >= cap && offset < cap + REBAR_SIZE;
}

// One VF's size of each VF BAR as the physical function's VF Resizable BAR
// capability sets it on the host, laid out as the Resizable BAR capability is
// (Linux 7.3.8's include/uapi/linux/pci_regs.h, PCI_VF_REBAR_CTRL).
static void vf_rebar_sizes(struct vfunction *pf) {
    const struct pci_enum_function *f = pf->f;
    uint32_t cap = f->vf_rebar_ext_cap;
    if (cap == 0) {
        return;
    }
    uint32_t first = pci_cfg_read(f->addr, cap + REBAR_PAIR, 4);
    size_t pairs = (first & REBAR_PAIRS) >> REBAR_PAIRS_SHIFT;
    for (size_t n = 0; n < pairs && n < BAR_COUNT; n++) {
        uint32_t control = pci_cfg_read(f->addr, cap + REBAR_PAIR * (uint32_t)(n + 1), 4);
        size_t b = control & REBAR_INDEX;
        unsigned int e = (control & REBAR_SIZE_FIELD) >> REBAR_SIZE_SHIFT;
        if (b < PCI_SRIOV_NUM_BARS && pci_enum_vf_span(f, b) != 0 && e <= REBAR_LAST) {
            pf->iov->vf_size[b] = (uint64_t)1 << (e + REBAR_ENCODING_BASE);
        }
    }
}

// Whether one VF's size of VF BAR b can be encoding e on the host: at least
// one VF's slice fits in the room the host has for the VF BAR, from a base
// aligned to it, as a BAR's must be.
static bool vf_rebar_fits(const struct vfunction *pf, size_t b, size_t e) {
    const struct pci_enum_function *f = pf->f;
    if (b >= PCI_SRIOV_NUM_BARS || e > REBAR_LAST || f->vf_bars[b].base == 0) {
        return false;
    }
    uint64_t size = (uint64_t)1 << (e + REBAR_ENCODING_BASE);
    return size <= pci_enum_vf_span(f, b) && (f->vf_bars[b].base & (size - 1)) == 0;
}

// What the guest reads of a VF Resizable BAR capability: only the sizes that
// vf_rebar_fits() lets the host take.
static uint32_t vf_rebar_read(const struct vfunction *pf, uint32_t offset, size_t size) {
    struct pci_cfg_addr a = pf->f->addr;
    uint32_t cap = pf->f->vf_rebar_ext_cap;
    uint32_t reg = offset & ~(uint32_t)3;
    uint32_t value = pci_cfg_read(a, reg, 4);
    uint32_t at = reg - cap;
    if (at >= 4 && at - 4 < REBAR_SIZE - 4) {
        bool control = (at - 4) % REBAR_PAIR != 0;
        uint32_t control_reg = control ? reg : reg + 4;
        size_t b = pci_cfg_read(a, control_reg, 4) & REBAR_INDEX;
        for (size_t e = 0; e <= REBAR_LAST; e++) {
            if (vf_rebar_fits(pf, b, e)) {
                continue;
            }
            if (control && e >= REBAR_CAPABILITY_SIZES) {
                value &= ~((uint32_t)1 << (e - REBAR_CAPABILITY_SIZES + REBAR_CONTROL_SHIFT));
            } else if (!control && e < REBAR_CAPABILITY_SIZES) {
                value &= ~((uint32_t)1 << (e + REBAR_CAPABILITY_SHIFT));
            }
        }
    }
    return (value >> (8 * (offset & 3))) & all_ones(size);
}

// A guest's change of one VF's size of a VF BAR, which the host takes while
// the guest has VF Enable clear and the size fits, as Linux 7.3.8's
// pci_iov_vf_bar_set_size() makes it with VF MSE clear; the VFs' slices are of
// the new size from their next enable on. Any other, and writes to the
// read-only registers, change nothing.
static void vf_rebar_write(struct vfunction *pf, uint32_t offset, size_t size, uint32_t value) {
    struct pci_cfg_addr a = pf->f->addr;
    uint32_t reg = offset & ~(uint32_t)3;
    uint32_t at = reg - pf->f->vf_rebar_ext_cap;
    if (at < 8 || (at - 4) % REBAR_PAIR == 0) {
        return;
    }
    unsigned int shift = 8 * (offset & 3);
    uint32_t mask = all_ones(size) << shift;
    uint32_t old = pci_cfg_read(a, reg, 4);
    uint32_t now = (old & ~mask) | ((value << shift) & mask);
    unsigned int to = (now & REBAR_SIZE_FIELD) >> REBAR_SIZE_SHIFT;
    size_t b = old & REBAR_INDEX;
    if (to == ((old & REBAR_SIZE_FIELD) >> REBAR_SIZE_SHIFT)) {
        return;
    }
    bool enabled = (pf->iov->control & PCI_SRIOV_CTRL_VFE) != 0;
    if (enabled || !vf_rebar_fits(pf, b, to)) {
        unsigned long long bytes = 0;
        if (to <= REBAR_LAST) {
            bytes = (unsigned long long)1 << (to + REBAR_ENCODING_BASE);
        }
        const char *why = enabled ? "its VFs are enabled" : "the host has no room for it";
        if (pf->resizes_logged < RESETS_LOGGED) {
            pf->resizes_logged++;
            printf(
                "PCI " PCI_CFG_ADDR_FMT " VF BAR%zu: a resize of its VFs' to 0x%llx refused, "
                "as %s\n",
                PCI_CFG_ADDR_ARGS(a), b, bytes, why
            );
        }
        return;
    }
    pci_cfg_write(a, reg, 4, (old & ~REBAR_SIZE_FIELD) | (now & REBAR_SIZE_FIELD));
    vf_rebar_sizes(pf);
    iov_host_set(pf);
}

// Whether a reset of the physical function took what its SR-IOV capability
// holds on the host: the VFs the guest enabled, the System Page Size, or VF
// BARs.
static bool iov_lost(const struct vfunction *pf) {
    const struct pci_enum_function *f = pf->f;
    uint32_t cap = f->sriov_ext_cap;
    if ((pf->iov->control & PCI_SRIOV_CTRL_VFE) != 0
     && (pci_cfg_read(f->addr, cap + PCI_SRIOV_CTRL, 2) & PCI_SRIOV_CTRL_VFE) == 0) {
        return true;
    }
    if (pci_cfg_read(f->addr, cap + PCI_SRIOV_SYS_PGSIZE, 4) != SRIOV_PAGE_4K) {
        return true;
    }
    for (size_t b = 0; b < PCI_SRIOV_NUM_BARS; b++) {
        const struct pci_enum_bar *bar = &f->vf_bars[b];
        uint32_t reg = cap + PCI_SRIOV_BAR + 4 * (uint32_t)b;
        if (pci_enum_vf_span(f, b) == 0 || bar->base == 0) {
            continue;
        }
        if ((pci_cfg_read(f->addr, reg, 4) & BAR_ADDRESS) != ((uint32_t)bar->base & BAR_ADDRESS)
         || (bar->kind == PCI_ENUM_BAR_MEM64
          && pci_cfg_read(f->addr, reg + 4, 4) != (uint32_t)(bar->base >> 32))) {
            return true;
        }
    }
    return false;
}

// After a reset of the physical function, which clears VF Enable, so that its
// VFs are gone, and puts the capability's registers back to their defaults
// (Single Root I/O Virtualization and Sharing Specification 1.1, 2.2.1 and
// 2.2.3): the guest's at theirs too, the host's as ReBIOS keeps them.
static void iov_repair(struct vfunction *pf) {
    struct viov *iov = pf->iov;
    vfs_disable(pf);
    iov->control = pci_cfg_read(pf->f->addr, pf->f->sriov_ext_cap + PCI_SRIOV_CTRL, 2) & VFS_ON;
    iov->page_size = SRIOV_PAGE_4K;
    for (size_t b = 0; b < PCI_SRIOV_NUM_BARS; b++) {
        iov->guest[b] = 0;
    }
    vf_rebar_sizes(pf);
    iov_host_set(pf);
}

// A physical function's SR-IOV capability with VFs, its VF BARs where the plan
// puts them for the guest.
static void iov_init(struct vfunction *vf, const struct pci_plan_function *pf) {
    const struct pci_enum_function *f = vf->f;
    uint32_t cap = f->sriov_ext_cap;
    if (cap == 0 || f->total_vfs == 0) {
        return;
    }
    struct viov *iov = kmalloc(sizeof(struct viov));
    iov->control = pci_cfg_read(f->addr, cap + PCI_SRIOV_CTRL, 2) & VFS_ON;
    iov->page_size = SRIOV_PAGE_4K;
    for (size_t b = 0; b < PCI_SRIOV_NUM_BARS; b++) {
        if (pci_enum_vf_span(f, b) != 0) {
            uint32_t reg = cap + PCI_SRIOV_BAR + 4 * (uint32_t)b;
            iov->type_bits[b] = (uint8_t)(pci_cfg_read(f->addr, reg, 4) & ~BAR_ADDRESS);
            iov->guest[b] = pf->vf_bars[b];
            iov->vf_size[b] = f->vf_bars[b].size;
        }
    }
    vf->iov = iov;
    vf_rebar_sizes(vf);
}

// The I/O BARs below 1000h, where ports are absent unless given.
#define LEGACY_PORTS_END 0x1000
#define IO_BAR_ADDRESS ((uint32_t)0xfffffffc)

// Where the function's I/O BAR decodes: 0 where it does not.
static uint16_t io_bar_base(const struct pci_enum_function *f, size_t i) {
    const struct pci_enum_bar *bar = &f->bars[i];
    if (bar->kind != PCI_ENUM_BAR_IO || bar->size == 0 || !decodes(f, PCI_COMMAND_IO)) {
        return 0;
    }
    uint32_t base = pci_cfg_read(f->addr, bar->reg, 4) & IO_BAR_ADDRESS;
    return base <= UINT16_MAX ? (uint16_t)base : 0;
}

// The same, if below 1000h.
static uint16_t legacy_io_base(const struct pci_enum_function *f, size_t i) {
    uint16_t base = io_bar_base(f, i);
    return base < LEGACY_PORTS_END ? base : 0;
}

static bool legacy_io_moved(const struct vfunction *vf) {
    for (size_t i = 0; i < vf->f->bar_count && i < BAR_COUNT; i++) {
        if (legacy_io_base(vf->f, i) != vf->legacy_io[i]) {
            return true;
        }
    }
    return false;
}

// Gives the guest the ports of the function's I/O BARs below 1000h, and takes
// back those of the ones that left.
static void legacy_io_update(struct vfunction *vf) {
    const struct pci_enum_function *f = vf->f;
    for (size_t i = 0; i < f->bar_count && i < BAR_COUNT; i++) {
        uint16_t base = legacy_io_base(f, i);
        if (base == vf->legacy_io[i]) {
            continue;
        }
        if (vf->legacy_io[i] != 0) {
            io_unpass(vf->legacy_io[i], (size_t)f->bars[i].size);
            printf(
                "PCI " PCI_CFG_ADDR_FMT " BAR%zu: ports %#x-%#llx are no longer the guest's\n",
                PCI_CFG_ADDR_ARGS(f->addr), i, vf->legacy_io[i],
                (unsigned long long)(vf->legacy_io[i] + f->bars[i].size - 1)
            );
        }
        if (base != 0) {
            io_pass(base, (size_t)f->bars[i].size);
            printf(
                "PCI " PCI_CFG_ADDR_FMT " BAR%zu: ports %#x-%#llx are the guest's\n",
                PCI_CFG_ADDR_ARGS(f->addr), i, base,
                (unsigned long long)(base + f->bars[i].size - 1)
            );
        }
        vf->legacy_io[i] = base;
    }
}

static void io_seen(void *ctx);

// Where a watch on the function has the ports of its I/O BAR: where the BAR
// decodes, while one watches it, else nowhere.
static uint16_t watch_io_base(const struct vfunction *vf, size_t i) {
    if (!atomic_load_explicit(&vf->watching, memory_order_relaxed)) {
        return 0;
    }
    return io_bar_base(vf->f, i);
}

static bool watch_io_moved(const struct vfunction *vf) {
    for (size_t i = 0; i < vf->f->bar_count && i < BAR_COUNT; i++) {
        if (watch_io_base(vf, i) != vf->watch_io[i]) {
            return true;
        }
    }
    return false;
}

// Moves the watch on the function's I/O BARs to where they decode, or ends it,
// with the other vCPUs out of the guest.
static void watch_io_update(struct vfunction *vf) {
    const struct pci_enum_function *f = vf->f;
    for (size_t i = 0; i < f->bar_count && i < BAR_COUNT; i++) {
        uint16_t base = watch_io_base(vf, i);
        if (base == vf->watch_io[i]) {
            continue;
        }
        if (vf->watch_io[i] != 0) {
            io_unwatch(vf->watch_io[i], (size_t)f->bars[i].size);
        }
        if (base != 0 && !io_watch(base, (size_t)f->bars[i].size, io_seen, vf)) {
            printf(
                "PCI " PCI_CFG_ADDR_FMT " BAR%zu: ports %#x-%#llx not watched, as too many are\n",
                PCI_CFG_ADDR_ARGS(f->addr), i, base,
                (unsigned long long)(base + f->bars[i].size - 1)
            );
            base = 0;
        }
        vf->watch_io[i] = base;
    }
}

static bool trap_io_moved(const struct vfunction *vf) {
    for (const struct io_trap *t = vf->io_traps; t != NULL; t = t->next) {
        if (io_bar_base(vf->f, t->bar) != t->base) {
            return true;
        }
    }
    return false;
}

// Moves the traps on the function's I/O BARs to where they decode, with the
// other vCPUs out of the guest.
static void trap_io_update(struct vfunction *vf) {
    for (struct io_trap *t = vf->io_traps; t != NULL; t = t->next) {
        t->base = io_bar_base(vf->f, t->bar);
        io_move(t->handler, (uint16_t)(t->base + t->offset), t->base != 0 ? t->count : 0);
    }
}

// After the guest wrote to the function's BARs or its command register, or a
// repair after a reset, outside virt.lock, as the other vCPUs may wait for it:
// where their ports moved, the guest's, a watch's, and a trap's, with those
// vCPUs out of the guest.
static void io_follow(struct vfunction *vf) {
    if (vf == NULL || (!legacy_io_moved(vf) && !watch_io_moved(vf) && !trap_io_moved(vf))) {
        return;
    }
    vcpu_pause_others();
    legacy_io_update(vf);
    watch_io_update(vf);
    trap_io_update(vf);
    vcpu_resume_others();
}

// The guest's first access to a watched function's BARs, from what. Once,
// whichever vCPUs make one meanwhile, the BARs are the guest's again before
// any of those accesses goes on, and the watch's caller hears of it. Its BARs'
// pages are mapped before the watch's regions leave them, so that an access
// meanwhile finds one or the other.
static void watch_end(struct vfunction *vf, const char *what) {
    spinlock_acquire(&virt.lock);
    bool was = atomic_exchange_explicit(&vf->watching, false, memory_order_relaxed);
    bool tell = was && vf->watches_logged < WATCHES_LOGGED;
    if (tell) {
        vf->watches_logged++;
    }
    for (size_t k = 0; k < BAR_COUNT; k++) {
        struct vbar *b = &vf->bars[k];
        if (!b->watched) {
            continue;
        }
        b->watched = false;
        if (b->mapped != 0) {
            map(b);
        }
        watch_move(b, 0);
    }
    gpt_flush();
    spinlock_release(&virt.lock);
    // Another vCPU's access to the ports waits here until they are the
    // guest's.
    if (watch_io_moved(vf)) {
        vcpu_pause_others();
        watch_io_update(vf);
        vcpu_resume_others();
    }
    if (tell) {
        printf(
            "PCI " PCI_CFG_ADDR_FMT ": the guest's first access to its BARs, at %s, ends the "
            "watch on them\n",
            PCI_CFG_ADDR_ARGS(vf->f->addr), what
        );
    }
    if (was) {
        vf->watch_seen();
    }
}

static void io_seen(void *ctx) {
    watch_end(ctx, "an I/O BAR");
}

// The access the instruction makes runs again natively once the watch ended.
static bool watch_fault(struct vcpu *v, void *ctx, uint64_t offset) {
    (void)v;
    struct watch_gap *g = ctx;
    size_t bar = (size_t)(g->b - g->vf->bars);
    uint64_t at = page_down(g->b->mapped) + g->offset + offset;
    char what[48];
    snprintf(what, sizeof(what), "BAR%zu at %#llx", bar, (unsigned long long)at);
    watch_end(g->vf, what);
    return true;
}

// An access that the hypervisor carries out itself, as one operand of an
// instruction that has another in emulated memory: once the watch ended, at
// the host's page, which the hypervisor maps.
static uintptr_t watch_access(struct watch_gap *g, uint64_t offset) {
    char what[48];
    snprintf(what, sizeof(what), "BAR%zu", (size_t)(g->b - g->vf->bars));
    watch_end(g->vf, what);
    return page_down(g->b->host) + g->offset + offset;
}

static uint64_t watch_read(struct vcpu *v, void *ctx, uint64_t offset, size_t size) {
    (void)v;
    return mmio_read_host(watch_access(ctx, offset), size);
}

static void watch_write(struct vcpu *v, void *ctx, uint64_t offset, size_t size, uint64_t value) {
    (void)v;
    mmio_write_host(watch_access(ctx, offset), size, value);
}

static const struct mmio_ops watch_ops = {
    .read = watch_read, .write = watch_write, .fault = watch_fault
};

// The watch's regions for the BAR, which it keeps from the first watch on, and
// the hypervisor's mapping of its host pages: false where either cannot be.
static bool gaps_register(struct vfunction *vf, struct vbar *b) {
    if (!watch_reach(b)) {
        return false;
    }
    for (size_t n = 0; n <= BAR_TRAPS; n++) {
        struct watch_gap *g = &b->gaps[n];
        if (g->b != NULL) {
            continue;
        }
        int region = mmio_register(0, 0, &watch_ops, g);
        if (region < 0) {
            return false;
        }
        *g = (struct watch_gap){ vf, b, region, 0 };
    }
    return true;
}

static uint32_t function_read(struct pci_cfg_addr a, uint32_t offset, size_t size) {
    struct vfunction *vf = vfunction_find(a);
    if (vf == NULL && virt.pf_count != 0) {
        vf = vf_find(a);
    }
    if (vf != NULL && vf->hidden) {
        return all_ones(size);
    }
    if (vf != NULL && in_rebar(vf, offset)) {
        return rebar_read(vf, offset, size);
    }
    if (vf != NULL && in_sriov(vf, offset)) {
        return iov_read(vf, offset, size);
    }
    if (vf != NULL && in_vf_rebar(vf, offset)) {
        return vf_rebar_read(vf, offset, size);
    }
    uint32_t reg = offset & ~(uint32_t)3;
    uint32_t value;
    if (vf != NULL && vf->hook != NULL && vf->hook->read(vf->hook_ctx, reg, &value)) {
        return (value >> (8 * (offset & 3))) & all_ones(size);
    }
    if (vf != NULL && msi_reg(vf, reg)) {
        return (msi_read(vf, reg) >> (8 * (offset & 3))) & all_ones(size);
    }
    if (vf == NULL || offset >= PCI_STD_HEADER_SIZEOF || !is_kept(vf, reg)) {
        uint32_t vga = vga_enable_bit(vf, offset, size);
        value = pci_cfg_read(a, offset, size) & ~vga;
        return vga != 0 && vf->vga_enable ? value | vga : value;
    }
    return (kept_read(vf, reg) >> (8 * (offset & 3))) & all_ones(size);
}

static bool bar_lost(const struct vfunction *vf, size_t k) {
    const struct vbar *b = &vf->bars[k];
    if (b->size == 0) {
        return false;
    }
    uint32_t reg;
    uint32_t want = bar_host_word(vf, k, &reg);
    struct pci_cfg_addr a = vf->f->addr;
    return pci_cfg_read(a, reg, 4) != want
        || (b->kind == PCI_ENUM_BAR_MEM64
         && pci_cfg_read(a, reg + 4, 4) != (uint32_t)(b->host >> 32));
}

// What a reset of the function clears on the host that the guest's writes do
// not reach, as the hypervisor keeps the guest's copies: its memory BARs and
// their sizes, a bridge's bus numbers and memory windows, and the messages MSI
// and MSI-X send, which MSI's and MSI-X's enables going off show. After a
// D3hot to D0 transition with No_Soft_Reset clear (PCI Bus Power Management
// Interface Specification 1.2, 3.2.4 and 5.4.1), a function level reset, or a
// bus reset, the guest restores its own copies and turns decoding back on, as
// Linux 7.3.8's pci_restore_state() does, and the host's go back first.
// Whether they had to.
static bool reset_repair(struct vfunction *vf) {
    struct pci_cfg_addr a = vf->f->addr;
    // A VF's Vendor ID reads as all ones: it is there while VF Enable is set.
    bool present;
    if (vf->pf != NULL) {
        const struct pci_enum_function *pf = vf->pf->f;
        uint32_t control = pci_cfg_read(pf->addr, pf->sriov_ext_cap + PCI_SRIOV_CTRL, 2);
        present = (control & PCI_SRIOV_CTRL_VFE) != 0;
    } else {
        present = pci_cfg_read(a, PCI_VENDOR_ID, 2) != 0xffff;
    }
    if (!present) {
        return false;
    }
    bool lost = false;
    for (size_t k = 0; k <= BAR_COUNT && !lost && vf->pf == NULL; k++) {
        lost = bar_lost(vf, k);
    }
    bool iov_gone = vf->iov != NULL && iov_lost(vf);
    lost = lost || iov_gone;
    if (!lost && is_bridge(vf)) {
        lost = (pci_cfg_read(a, PCI_PRIMARY_BUS, 4) & BUS_NUMBERS_VIRTUAL) != vf->host_buses;
        for (size_t i = 0; i < ARRAY_COUNT(vf->host_windows) && !lost; i++) {
            lost = pci_cfg_read(a, PCI_MEMORY_BASE + 4 * (uint32_t)i, 4) != vf->host_windows[i];
        }
    }
    if (!lost && vf->f->msi_cap != 0 && vf->msi.slot.cpu != NULL
     && (vf->msi.control & PCI_MSI_FLAGS_ENABLE) != 0) {
        uint32_t flags = pci_cfg_read(a, vf->f->msi_cap + PCI_MSI_FLAGS, 2);
        lost = (flags & PCI_MSI_FLAGS_ENABLE) == 0;
    }
    if (!lost && vf->msix.count != 0 && vf->msix.enabled) {
        uint32_t flags = pci_cfg_read(a, vf->f->msix_cap + PCI_MSIX_FLAGS, 2);
        lost = (flags & PCI_MSIX_FLAGS_ENABLE) == 0;
    }
    if (!lost) {
        return false;
    }

    uint32_t command = pci_cfg_read(a, PCI_COMMAND, 2);
    uint32_t decode = PCI_COMMAND_IO | PCI_COMMAND_MEMORY;
    if ((command & decode) != 0) {
        pci_cfg_write(a, PCI_COMMAND, 2, command & ~decode);
    }
    pci_enum_rebar_restore(vf->f);
    for (size_t k = 0; k <= BAR_COUNT && vf->pf == NULL; k++) {
        const struct vbar *b = &vf->bars[k];
        if (b->size == 0) {
            continue;
        }
        uint32_t reg;
        uint32_t low = bar_host_word(vf, k, &reg);
        // The upper register first, as in rebar_resize().
        if (b->kind == PCI_ENUM_BAR_MEM64) {
            pci_cfg_write(a, reg + 4, 4, (uint32_t)(b->host >> 32));
        }
        pci_cfg_write(a, reg, 4, low);
    }
    if (is_bridge(vf)) {
        uint32_t buses = pci_cfg_read(a, PCI_PRIMARY_BUS, 4);
        pci_cfg_write(a, PCI_PRIMARY_BUS, 4, (buses & ~BUS_NUMBERS_VIRTUAL) | vf->host_buses);
        for (size_t i = 0; i < ARRAY_COUNT(vf->host_windows); i++) {
            pci_cfg_write(a, PCI_MEMORY_BASE + 4 * (uint32_t)i, 4, vf->host_windows[i]);
        }
    }
    if (vf->f->msi_cap != 0) {
        irq_slot_free(&vf->msi.slot);
        msi_update(vf);
    }
    for (size_t i = 0; i < vf->msix.count; i++) {
        vf->msix.entries[i].armed = false;
        irq_slot_free(&vf->msix.entries[i].slot);
    }
    vf->msix_rearm = vf->msix.count != 0;
    if (iov_gone) {
        iov_repair(vf);
    }
    if (vf->resets_logged < RESETS_LOGGED) {
        vf->resets_logged++;
        printf(
            "PCI " PCI_CFG_ADDR_FMT ": reset, its registers on the host set up again\n",
            PCI_CFG_ADDR_ARGS(a)
        );
    }
    return true;
}

// The MSI-X entries a reset took from the function, once it decodes memory to
// reach its table again.
static void msix_rearm(struct vfunction *vf) {
    if (!vf->msix_rearm || !host_memory(vf)) {
        return;
    }
    vf->msix_rearm = false;
    for (size_t i = 0; i < vf->msix.count; i++) {
        msix_sync(vf, i);
    }
}

// The function whose BAR or command register the guest wrote to, for
// io_follow(): NULL for other writes.
static struct vfunction *config_write(
    struct vfunction *vf,
    struct pci_cfg_addr a,
    uint32_t offset,
    size_t size,
    uint32_t value
) {
    uint32_t reg = offset & ~(uint32_t)3;
    unsigned int shift = 8 * (offset & 3);
    uint32_t mask = all_ones(size) << shift;
    if (vf != NULL && vf->hook != NULL
     && vf->hook->write(vf->hook_ctx, reg, value << shift, mask)) {
        return NULL;
    }
    if (vf != NULL && msi_reg(vf, reg)) {
        msi_write(vf, reg, (msi_read(vf, reg) & ~mask) | ((value << shift) & mask));
        return NULL;
    }
    if (vf != NULL && vf->msix.count != 0 && reg == vf->f->msix_cap) {
        msix_control(vf, (pci_cfg_read(a, reg, 4) & ~mask) | ((value << shift) & mask));
        return NULL;
    }
    if (vf == NULL || offset >= PCI_STD_HEADER_SIZEOF || !is_kept(vf, reg)) {
        uint32_t vga = vga_enable_bit(vf, offset, size);
        if (vga != 0) {
            vf->vga_enable = (value & vga) != 0;
            value = (value & ~vga) | (pci_cfg_read(a, offset, size) & vga);
        }
        pci_cfg_write(a, offset, size, value);
        bool bar = reg >= PCI_BASE_ADDRESS_0 && reg < PCI_BASE_ADDRESS_0 + 4 * BAR_COUNT;
        return bar || reg == PCI_COMMAND ? vf : NULL;
    }
    kept_write(vf, reg, (kept_read(vf, reg) & ~mask) | ((value << shift) & mask));
    return NULL;
}

// The kinds of the legacy VGA ranges' accesses, PCI_COMMAND_IO and
// PCI_COMMAND_MEMORY, that the guest's configuration routes to f: those that
// each bridge above it forwards, which its command register enables while its
// VGA Enable bit is set (PCI-to-PCI Bridge Architecture Specification 1.1,
// 3.2.5.18), and that its own command register enables (PCI Local Bus
// Specification 3.0, Table 6-1). A bridge above the emulated VGA's device has
// the guest's bit of its own, the others the host's, which the guest's writes
// reach. The plan's ports are not among them (pci_port_vga_decodes()).
static uint32_t vga_reach(const struct pci_enum_function *f) {
    uint32_t reach = pci_cfg_read(f->addr, PCI_COMMAND, 2)
                   & (PCI_COMMAND_IO | PCI_COMMAND_MEMORY);
    for (const struct pci_enum_function *b = f->parent; b != NULL; b = b->parent) {
        const struct vfunction *vf = vfunction_find(b->addr);
        bool forwards = vf != NULL && vf->vga_path && vga_emulated()
                      ? vf->vga_enable
                      : (pci_cfg_read(b->addr, PCI_BRIDGE_CONTROL, 2) & PCI_BRIDGE_CTL_VGA) != 0;
        if (!forwards) {
            reach = 0;
        }
        reach &= pci_cfg_read(b->addr, PCI_COMMAND, 2);
    }
    return reach;
}

// Whether f is a VGA device that the guest has.
static bool has_own_vga(const struct pci_enum_function *f) {
    const struct vfunction *vf = vfunction_find(f->addr);
    return f->base_class == PCI_BASE_CLASS_DISPLAY && f->subclass == PCI_SUBCLASS_DISPLAY_VGA
        && vf != NULL && !vf->hidden;
}

static bool same_root_bus(const struct pci_enum_function *a, const struct pci_enum_function *b) {
    while (a->parent != NULL) {
        a = a->parent;
    }
    while (b->parent != NULL) {
        b = b->parent;
    }
    return a->addr.segment == b->addr.segment && a->addr.bus == b->addr.bus;
}

// The device whose own VGA the legacy ranges of a kind reach where none is
// emulated, PCI_COMMAND_IO for the ports and PCI_COMMAND_MEMORY for the
// window: the chipset sends them to one host bus, the firmware's VGA's,
// whatever the plan's ports say.
static const struct pci_enum_function *vga_native(
    const struct pci_enum_function *card,
    uint32_t kind
) {
    if (card == NULL || (vga_reach(card) & kind) != 0) {
        return card;
    }
    const struct pci_enum_topology *t = pci_enum_topology();
    for (size_t i = 0; i < t->function_count; i++) {
        const struct pci_enum_function *f = &t->functions[i];
        if (has_own_vga(f) && same_root_bus(f, card) && (vga_reach(f) & kind) != 0) {
            return f;
        }
    }
    return NULL;
}

// Records whose own VGA the ports and the window reach, for vga_changes() to
// tell of a change.
static void vga_owners(
    const struct pci_enum_function *ports,
    const struct pci_enum_function *window
) {
    const struct pci_enum_function *ports_was = atomic_exchange_explicit(
        &virt.vga_ports, ports, memory_order_relaxed
    );
    const struct pci_enum_function *window_was = atomic_exchange_explicit(
        &virt.vga_window, window, memory_order_relaxed
    );
    if (ports != ports_was || window != window_was) {
        atomic_store_explicit(&virt.vga_change, true, memory_order_release);
    }
}

// Tells of a change of whose own VGA the legacy ranges reach, outside
// virt.lock, as what follows them may take the other vCPUs out of the guest.
static void vga_changes(void) {
    if (virt.vga_changed != NULL
     && atomic_exchange_explicit(&virt.vga_change, false, memory_order_acq_rel)) {
        virt.vga_changed();
    }
}

// What a route goes to, for the log.
static const char *route_name(
    int route,
    const struct pci_enum_function *other,
    char *buffer,
    size_t size
) {
    if (route == VGA_ROUTE_EMULATED) {
        return "the emulated VGA";
    }
    if (route == VGA_ROUTE_NONE) {
        return "nothing";
    }
    snprintf(buffer, size, PCI_CFG_ADDR_FMT "'s own VGA", PCI_CFG_ADDR_ARGS(other->addr));
    return buffer;
}

// The VGA Enable bits of the bridges above the emulated VGA's device: the
// guest's while the host routes the legacy ranges, else the firmware's.
static void vga_path_bits(bool guest) {
    for (const struct pci_enum_function *b = pci_enum_vga()->parent; b != NULL; b = b->parent) {
        const struct vfunction *vf = vfunction_find(b->addr);
        if (vf == NULL || !vf->vga_path) {
            continue;
        }
        bool enable = guest ? vf->vga_enable : vf->vga_firmware;
        uint32_t want = enable ? PCI_BRIDGE_CTL_VGA : 0;
        uint32_t control = pci_cfg_read(b->addr, PCI_BRIDGE_CONTROL, 2);
        if ((control & PCI_BRIDGE_CTL_VGA) != want) {
            pci_cfg_write(b->addr, PCI_BRIDGE_CONTROL, 2, (control & ~PCI_BRIDGE_CTL_VGA) | want);
        }
    }
}

// Where accesses of a kind go, as the emulated VGA's device and the host reach
// them.
static int route_of(uint32_t emulated, uint32_t host, uint32_t kind) {
    if ((emulated & kind) != 0) {
        return VGA_ROUTE_EMULATED;
    }
    if ((host & kind) != 0) {
        return VGA_ROUTE_HOST;
    }
    return VGA_ROUTE_NONE;
}

// The legacy VGA ranges go where the guest's configuration routes them: to the
// emulated VGA through its device; else to another VGA device's own below the
// same host bus, the host's bridges routing them there as the guest's do, the
// guest's VGA Enable bits on those above the emulated VGA's device meanwhile;
// else nowhere. Between host buses the chipset routes them, through no
// standard register. Under virt.lock.
static void vga_route_update(void) {
    static int ports_was = VGA_ROUTE_EMULATED;
    static int window_was = VGA_ROUTE_EMULATED;
    static const struct pci_enum_function *other_was;
    static const struct pci_enum_function *unreachable_was;
    const struct pci_enum_function *card = pci_enum_vga();
    if (card == NULL || !vga_emulated()) {
        vga_owners(vga_native(card, PCI_COMMAND_IO), vga_native(card, PCI_COMMAND_MEMORY));
        return;
    }
    uint32_t emulated = vga_reach(card) & pci_port_vga_decodes(card);
    uint32_t host = 0;
    const struct pci_enum_function *ports_of = NULL;
    const struct pci_enum_function *window_of = NULL;
    const struct pci_enum_function *other = NULL;
    const struct pci_enum_function *unreachable = NULL;
    const struct pci_enum_topology *t = pci_enum_topology();
    for (size_t i = 0; i < t->function_count; i++) {
        const struct pci_enum_function *f = &t->functions[i];
        if (f == card || !has_own_vga(f)) {
            continue;
        }
        uint32_t reach = vga_reach(f) & pci_port_vga_decodes(f) & ~emulated & ~host;
        if (reach == 0) {
            continue;
        }
        if (!same_root_bus(f, card)) {
            unreachable = f;
            continue;
        }
        host |= reach;
        other = f;
        if ((reach & PCI_COMMAND_IO) != 0) {
            ports_of = f;
        }
        if ((reach & PCI_COMMAND_MEMORY) != 0) {
            window_of = f;
        }
    }
    vga_owners(ports_of, window_of);
    int ports = route_of(emulated, host, PCI_COMMAND_IO);
    int window = route_of(emulated, host, PCI_COMMAND_MEMORY);
    bool to_host = ports == VGA_ROUTE_HOST || window == VGA_ROUTE_HOST;
    // The host's routing is the guest's before anything reaches it, and the
    // firmware's again once nothing does.
    if (to_host) {
        vga_path_bits(true);
    }
    vga_route(ports, window);
    if (!to_host) {
        vga_path_bits(false);
    }

    if (unreachable != NULL && unreachable != unreachable_was) {
        printf(
            "The guest routes the legacy VGA ranges to " PCI_CFG_ADDR_FMT "'s own VGA, below "
            "another host bus than the emulated VGA's device, through which no standard "
            "register routes them\n",
            PCI_CFG_ADDR_ARGS(unreachable->addr)
        );
    }
    unreachable_was = unreachable;
    if (ports != ports_was || window != window_was || (to_host && other != other_was)) {
        char ports_buffer[48];
        char window_buffer[48];
        printf(
            "The guest routes the legacy VGA ports to %s, and the window at A0000h to %s\n",
            route_name(ports, other, ports_buffer, sizeof(ports_buffer)),
            route_name(window, other, window_buffer, sizeof(window_buffer))
        );
    }
    ports_was = ports;
    window_was = window;
    other_was = other;
}

void pci_virt_vga_route(void) {
    spinlock_acquire(&virt.lock);
    vga_route_update();
    spinlock_release(&virt.lock);
    vga_changes();
}

// Whether a write to reg of vf can change where the legacy VGA ranges go: to
// the command register of a VGA device or a bridge, or a bridge's control.
static bool routes_vga(const struct vfunction *vf, uint32_t reg) {
    bool vga = vf->f->base_class == PCI_BASE_CLASS_DISPLAY
            && vf->f->subclass == PCI_SUBCLASS_DISPLAY_VGA;
    return (reg == PCI_COMMAND && (vga || is_bridge(vf)))
        || (reg == (PCI_BRIDGE_CONTROL & ~3) && is_bridge(vf));
}

// As config_write(), with what a reset of the function took away on the host
// set up again around the guest's writes to its command register.
static struct vfunction *function_write(
    struct pci_cfg_addr a,
    uint32_t offset,
    size_t size,
    uint32_t value
) {
    struct vfunction *vf = vfunction_find(a);
    if (vf == NULL && virt.pf_count != 0) {
        vf = vf_find(a);
    }
    if (vf != NULL && vf->hidden) {
        return NULL;
    }
    if (vf != NULL && in_rebar(vf, offset)) {
        rebar_write(vf, offset, size, value);
        return NULL;
    }
    if (vf != NULL && in_sriov(vf, offset)) {
        iov_write(vf, offset, size, value);
        return NULL;
    }
    if (vf != NULL && in_vf_rebar(vf, offset)) {
        vf_rebar_write(vf, offset, size, value);
        return NULL;
    }
    bool command = vf != NULL && (offset & ~(uint32_t)3) == PCI_COMMAND;
    if (command) {
        reset_repair(vf);
    }
    struct vfunction *wrote = config_write(vf, a, offset, size, value);
    if (vf != NULL && routes_vga(vf, offset & ~(uint32_t)3)) {
        vga_route_update();
    }
    if (command) {
        for (size_t k = 0; k <= BAR_COUNT; k++) {
            if (vf->bars[k].size != 0) {
                bar_update(vf, &vf->bars[k], k == ROM_INDEX);
            }
        }
        msix_rearm(vf);
    }
    return wrote;
}

// The guest's bus numbers are the PCI plan's: a port of the plan's, or a
// function of the host's, or nothing.
static uint32_t guest_read(
    uint8_t bus,
    uint8_t device,
    uint8_t function,
    uint32_t offset,
    size_t size
) {
    int port = bus == 0 ? pci_port_at(device, function) : -1;
    if (port >= 0) {
        return pci_port_read((size_t)port, offset, size);
    }
    const struct pci_plan_bus *b = &pci_plan()->buses[bus];
    if (!b->present) {
        return all_ones(size);
    }
    struct pci_cfg_addr a = { b->segment, b->bus, device, function };
    return function_read(a, offset, size);
}

// As function_write().
static struct vfunction *guest_write(
    uint8_t bus,
    uint8_t device,
    uint8_t function,
    uint32_t offset,
    size_t size,
    uint32_t value
) {
    int port = bus == 0 ? pci_port_at(device, function) : -1;
    if (port >= 0) {
        pci_port_write((size_t)port, offset, size, value);
        uint32_t reg = offset & ~(uint32_t)3;
        if (reg == PCI_COMMAND || reg == (PCI_BRIDGE_CONTROL & ~3)) {
            vga_route_update();
        }
        return NULL;
    }
    const struct pci_plan_bus *b = &pci_plan()->buses[bus];
    if (!b->present) {
        return NULL;
    }
    struct pci_cfg_addr a = { b->segment, b->bus, device, function };
    return function_write(a, offset, size, value);
}

// What the guest may write of the reset control register, whose RST_CPU's rise
// resets the machine, or with SYS_RST clear, is INIT#.
#define RST_CNT_WRITABLE (RST_CNT_SYS_RST | RST_CNT_RST_CPU | RST_CNT_FULL_RST)

static struct spinlock rst_cnt_lock;
static uint8_t rst_cnt;

static void rst_cnt_access(bool in, uint32_t *value) {
    spinlock_acquire(&rst_cnt_lock);
    if (in) {
        *value = (*value & ~(uint32_t)0xff) | rst_cnt;
        spinlock_release(&rst_cnt_lock);
        return;
    }
    uint8_t old = rst_cnt;
    uint8_t now = (uint8_t)*value & RST_CNT_WRITABLE;
    rst_cnt = now;
    spinlock_release(&rst_cnt_lock);
    if ((old & RST_CNT_RST_CPU) != 0 || (now & RST_CNT_RST_CPU) == 0) {
        return;
    }
    vcpu_log_reset("the reset control register at CF9h");
    if ((now & RST_CNT_SYS_RST) != 0) {
        power_reset((now & RST_CNT_FULL_RST) == 0);
    }
    vcpu_init_all();
}

// Only dword accesses to CF8h are the configuration address: the others, but
// for the reset control register, and data accesses with the address disabled,
// reach nothing, as on a chipset without other devices there.
static void config_ports(
    struct vcpu *v,
    void *ctx,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    (void)v;
    (void)ctx;
    uint16_t port = (uint16_t)(PCI_CFG_ADDRESS + offset);
    if (port == RST_CNT && size == 1) {
        rst_cnt_access(in, value);
        return;
    }
    spinlock_acquire(&virt.lock);
    if (port == PCI_CFG_ADDRESS && size == 4) {
        if (in) {
            *value = virt.config_address;
        } else {
            virt.config_address = *value & ~(uint32_t)3;
        }
        spinlock_release(&virt.lock);
        return;
    }
    uint32_t address = virt.config_address;
    unsigned int byte = (unsigned int)(port - PCI_CFG_DATA);
    if (port < PCI_CFG_DATA || (address & PCI_CFG_ENABLE) == 0 || byte + size > 4) {
        if (in) {
            *value = 0xffffffff;
        }
        spinlock_release(&virt.lock);
        return;
    }
    uint8_t bus = (uint8_t)(address >> 16);
    uint8_t device = (address >> 11) & 0x1f;
    uint8_t function = (address >> 8) & 7;
    // Bits 27:24 extend the register number where the chipset allows it.
    uint32_t reg = (address & 0xfc) | ((address >> 16) & 0xf00);
    struct vfunction *wrote = NULL;
    if (byte % size == 0) {
        if (in) {
            *value = guest_read(bus, device, function, reg + byte, size);
        } else {
            wrote = guest_write(bus, device, function, reg + byte, size, *value);
        }
    } else {
        uint32_t result = 0;
        for (size_t i = 0; i < size; i++) {
            uint32_t at = reg + byte + (uint32_t)i;
            if (in) {
                result |= guest_read(bus, device, function, at, 1) << (8 * i);
            } else {
                struct vfunction *vf = guest_write(
                    bus, device, function, at, 1, (*value >> (8 * i)) & 0xff
                );
                wrote = vf != NULL ? vf : wrote;
            }
        }
        if (in) {
            *value = result;
        }
    }
    spinlock_release(&virt.lock);
    io_follow(wrote);
    vga_changes();
}

static uint32_t ecam_reg(uint64_t offset) {
    return (uint32_t)(offset % FUNCTION_SIZE);
}

static uint8_t ecam_bus(uint64_t offset) {
    return (uint8_t)(offset / BUS_SIZE);
}

static uint8_t ecam_device(uint64_t offset) {
    return (uint8_t)((offset >> 15) & 0x1f);
}

static uint8_t ecam_function(uint64_t offset) {
    return (uint8_t)((offset >> 12) & 7);
}

static uint64_t ecam_read(struct vcpu *v, void *ctx, uint64_t offset, size_t size) {
    (void)v;
    (void)ctx;
    uint8_t bus = ecam_bus(offset);
    uint8_t device = ecam_device(offset);
    uint8_t function = ecam_function(offset);
    uint32_t reg = ecam_reg(offset);
    spinlock_acquire(&virt.lock);
    uint64_t value;
    if (size == 8) {
        value = guest_read(bus, device, function, reg, 4)
              | (uint64_t)guest_read(bus, device, function, reg + 4, 4) << 32;
    } else {
        value = guest_read(bus, device, function, reg, size);
    }
    spinlock_release(&virt.lock);
    return value;
}

static void ecam_write(struct vcpu *v, void *ctx, uint64_t offset, size_t size, uint64_t value) {
    (void)v;
    (void)ctx;
    uint8_t bus = ecam_bus(offset);
    uint8_t device = ecam_device(offset);
    uint8_t function = ecam_function(offset);
    uint32_t reg = ecam_reg(offset);
    spinlock_acquire(&virt.lock);
    struct vfunction *wrote;
    if (size == 8) {
        wrote = guest_write(bus, device, function, reg, 4, (uint32_t)value);
        struct vfunction *upper = guest_write(
            bus, device, function, reg + 4, 4, (uint32_t)(value >> 32)
        );
        wrote = upper != NULL ? upper : wrote;
    } else {
        wrote = guest_write(bus, device, function, reg, size, (uint32_t)value);
    }
    spinlock_release(&virt.lock);
    io_follow(wrote);
    vga_changes();
}

static const struct mmio_ops ecam_ops = { .read = ecam_read, .write = ecam_write };

// A bridge's bus numbers as the guest has them, where they are assigned.
static uint32_t guest_bus_numbers(const struct pci_enum_function *f, uint32_t value) {
    if (f->secondary_bus <= f->addr.bus) {
        return value;
    }
    uint32_t out = value & ~BUS_NUMBERS_VIRTUAL;
    for (size_t i = 0; i < 3; i++) {
        uint8_t host = (uint8_t)(value >> (8 * i));
        int guest = pci_plan_guest_bus(f->addr.segment, host);
        out |= (uint32_t)(guest >= 0 ? (uint8_t)guest : host) << (8 * i);
    }
    return out;
}

static void vfunction_init(
    struct vfunction *vf,
    struct pci_enum_function *f,
    const struct pci_plan_function *pf
) {
    *vf = (struct vfunction){ .f = f };
    // An AMD IOMMU's function, whose capability holds its registers' address.
    if (f->base_class == PCI_BASE_CLASS_SYSTEM && f->subclass == PCI_SUBCLASS_SYSTEM_IOMMU) {
        vf->hidden = true;
        return;
    }
    if (f->header_type != PCI_HEADER_TYPE_NORMAL && f->header_type != PCI_HEADER_TYPE_BRIDGE) {
        return;
    }
    if (f->msi_cap != 0) {
        msi_init(vf);
    }
    for (size_t i = 0; i < f->bar_count && i < BAR_COUNT; i++) {
        const struct pci_enum_bar *bar = &f->bars[i];
        if ((bar->kind != PCI_ENUM_BAR_MEM32 && bar->kind != PCI_ENUM_BAR_MEM64)
         || bar->size == 0) {
            continue;
        }
        vf->bars[i] = (struct vbar){
            .kind = bar->kind,
            .type_bits = (uint8_t)(pci_cfg_read(f->addr, bar->reg, 4)
                                 & ~BAR_ADDRESS),
            .size = bar->size, .host = bar->base, .guest = pf->bars[i]
        };
        // The hypervisor reaches it for the guest where no one page can.
        if (bar->size < PAGE_SIZE && bar->base != 0) {
            mm_map_device(page_down(bar->base), PAGE_SIZE);
        }
    }
    if (f->rom.kind == PCI_ENUM_BAR_MEM32 && f->rom.size != 0) {
        uint32_t reg = f->header_type == PCI_HEADER_TYPE_BRIDGE
                     ? PCI_ROM_ADDRESS1
                     : PCI_ROM_ADDRESS;
        vf->bars[ROM_INDEX] = (struct vbar){
            .kind = PCI_ENUM_BAR_MEM32,
            .size = f->rom.size,
            .host = f->rom.base,
            .guest = pf->rom,
            .enabled = (pci_cfg_read(f->addr, reg, 4) & PCI_ROM_ADDRESS_ENABLE) != 0
        };
        if (f->rom.size < PAGE_SIZE && f->rom.base != 0) {
            mm_map_device(page_down(f->rom.base), PAGE_SIZE);
        }
    }
    if (f->msix_cap != 0) {
        msix_init(vf);
    }
    if (f->header_type == PCI_HEADER_TYPE_NORMAL) {
        iov_init(vf, pf);
    }
    if (f->header_type == PCI_HEADER_TYPE_BRIDGE) {
        vf->bus_numbers = guest_bus_numbers(f, pci_cfg_read(f->addr, PCI_PRIMARY_BUS, 4));
        vf->mem_base = pf->mem_base;
        vf->mem_limit = pf->mem_limit;
        vf->pref_base = pf->pref_base;
        vf->pref_limit = pf->pref_limit;
        vf->pref_64 = (pci_cfg_read(f->addr, PCI_PREF_MEMORY_BASE, 4) & 0xf)
                   == PCI_PREF_RANGE_TYPE_64;
        vf->host_buses = pci_cfg_read(f->addr, PCI_PRIMARY_BUS, 4) & BUS_NUMBERS_VIRTUAL;
        for (size_t i = 0; i < ARRAY_COUNT(vf->host_windows); i++) {
            vf->host_windows[i] = pci_cfg_read(f->addr, PCI_MEMORY_BASE + 4 * (uint32_t)i, 4);
        }
    }
}

// Whether BAR i of an IDE function is one of a channel in compatibility mode,
// whose addresses are the PC/AT's ports whatever the BAR holds.
static bool ide_legacy_bar(const struct pci_enum_function *f, size_t i) {
    if (f->base_class != PCI_BASE_CLASS_STORAGE || f->subclass != PCI_SUBCLASS_STORAGE_IDE) {
        return false;
    }
    if (i < 2) {
        return (f->prog_if & PCI_IDE_PRIMARY_NATIVE) == 0;
    }
    return i < 4 && (f->prog_if & PCI_IDE_SECONDARY_NATIVE) == 0;
}

static const char *space_name(uint32_t space) {
    switch (space) {
        case PCI_COMMAND_IO: {
            return "I/O";
        }
        case PCI_COMMAND_MEMORY: {
            return "memory";
        }
        default: {
            return "I/O and memory";
        }
    }
}

// Turns the function's I/O and memory decoding on where it has addresses of
// that kind, as a BIOS's PCI setup does (SeaBIOS 1.17.0, src/fw/pciinit.c,
// pci_bios_init_device()), and off where one of its BARs of that kind has none
// for the guest, as Linux 7.3.8 enables no function with a BAR unassigned
// (drivers/pci/setup-res.c, pci_enable_resources()). A bridge has addresses
// where a window of its is open, and an IDE channel in compatibility mode has
// the PC/AT's, as Linux 7.3.8 gives it them (drivers/pci/probe.c,
// pci_setup_device()). What the guest has no bus for is none of its BIOS's to
// set up.
static void decoding_init(const struct vfunction *vf) {
    const struct pci_enum_function *f = vf->f;
    if ((f->header_type != PCI_HEADER_TYPE_NORMAL && f->header_type != PCI_HEADER_TYPE_BRIDGE)
     || pci_plan_guest_bus(f->addr.segment, f->addr.bus) < 0) {
        return;
    }
    uint32_t has = 0;
    uint32_t lacks = 0;
    size_t lacking[] = { 0, 0 };
    for (size_t i = 0; i < f->bar_count && i < BAR_COUNT; i++) {
        const struct pci_enum_bar *bar = &f->bars[i];
        uint32_t space = PCI_COMMAND_MEMORY;
        bool assigned = vf->bars[i].guest != 0 && vf->bars[i].host != 0;
        if (ide_legacy_bar(f, i)) {
            space = PCI_COMMAND_IO;
            assigned = true;
        } else if (bar->size == 0 || bar->kind == PCI_ENUM_BAR_NONE) {
            continue;
        } else if (bar->kind == PCI_ENUM_BAR_IO) {
            space = PCI_COMMAND_IO;
            assigned = bar->base != 0;
        }
        if (assigned) {
            has |= space;
        } else if ((lacks & space) == 0) {
            lacks |= space;
            lacking[space == PCI_COMMAND_IO ? 0 : 1] = i;
        }
    }
    if (f->header_type == PCI_HEADER_TYPE_BRIDGE) {
        if (f->io_limit >= f->io_base) {
            has |= PCI_COMMAND_IO;
        }
        if (vf->mem_limit >= vf->mem_base || vf->pref_limit >= vf->pref_base) {
            has |= PCI_COMMAND_MEMORY;
        }
    }

    uint32_t command = pci_cfg_read(f->addr, PCI_COMMAND, 2);
    uint32_t on = has & ~lacks & ~command;
    uint32_t off = lacks & command;
    if (on == 0 && off == 0) {
        return;
    }
    uint32_t now = (command | on) & ~off;
    pci_cfg_write(f->addr, PCI_COMMAND, 2, now);
    if (on != 0) {
        printf(
            "PCI " PCI_CFG_ADDR_FMT ": decoding %s, as a BIOS sets it up (command %#x)\n",
            PCI_CFG_ADDR_ARGS(f->addr), space_name(on), now
        );
    }
    for (size_t k = 0; k < 2; k++) {
        uint32_t space = k == 0 ? PCI_COMMAND_IO : PCI_COMMAND_MEMORY;
        if ((off & space) != 0) {
            printf(
                "PCI " PCI_CFG_ADDR_FMT ": not decoding %s, as its BAR%zu has no address for the "
                "guest (command %#x)\n",
                PCI_CFG_ADDR_ARGS(f->addr), space_name(space), lacking[k], now
            );
        }
    }
}

static void vga_path_mark(void) {
    const struct pci_enum_function *f = pci_enum_vga();
    for (; f != NULL && f->parent != NULL; f = f->parent) {
        struct vfunction *vf = vfunction_find(f->parent->addr);
        if (vf != NULL) {
            vf->vga_path = true;
            vf->vga_enable = true;
            uint32_t control = pci_cfg_read(f->parent->addr, PCI_BRIDGE_CONTROL, 2);
            vf->vga_firmware = (control & PCI_BRIDGE_CTL_VGA) != 0;
        }
    }
}

// Where the processor's physical addresses end (SDM 325462-093 Vol. 3A,
// 5.1.4).
static uint64_t address_end(void) {
    uint32_t extended = cpuid(0x80000000, 0).eax;
    unsigned int bits = extended >= 0x80000008 ? cpuid(0x80000008, 0).eax & 0xff : 36;
    return (uint64_t)1 << bits;
}

void pci_virt_cpu_init(const struct cpu *cpu) {
    uint64_t end = address_end();
    uint64_t guest_end = layout_high_ram_end();
    const struct pci_plan *plan = pci_plan();
    for (size_t r = 0; plan != NULL && r < plan->root_count; r++) {
        const struct pci_plan_root *root = &plan->roots[r];
        const struct pci_plan_range *ranges[] = { &root->low, &root->pref, &root->high };
        for (size_t i = 0; i < ARRAY_COUNT(ranges); i++) {
            if (ranges[i]->end > guest_end) {
                guest_end = ranges[i]->end;
            }
        }
    }
    if (guest_end > end) {
        panic(
            "The processor with APIC ID %#x cannot run the guest: its physical addresses end at "
            "%#llx, below the guest's memory, which ends at %#llx\n",
            cpu->apic_id, (unsigned long long)end, (unsigned long long)guest_end
        );
    }
    // The guest's BARs move only where every processor reaches them.
    if (end < virt.address_limit) {
        virt.address_limit = end;
    }
}

void pci_virt_init(void) {
    const struct pci_enum_topology *t = pci_enum_topology();
    const struct pci_plan *plan = pci_plan();
    if (t == NULL || plan == NULL || virt.on) {
        return;
    }
    virt.on = true;
    pci_port_init();
    virt.address_limit = address_end();

    for (size_t i = 0; i < SHARED_PAGES; i++) {
        shared_pages[i].region = -1;
    }
    virt.count = t->function_count;
    virt.functions = kmalloc((virt.count != 0 ? virt.count : 1) * sizeof(struct vfunction));
    for (size_t i = 0; i < virt.count; i++) {
        vfunction_init(&virt.functions[i], &t->functions[i], &plan->functions[i]);
        if (!virt.functions[i].hidden) {
            decoding_init(&virt.functions[i]);
            legacy_io_update(&virt.functions[i]);
        }
    }
    vga_path_mark();
    for (size_t i = 0; i < virt.count; i++) {
        virt.pf_count += virt.functions[i].iov != NULL;
    }
    virt.pfs = kmalloc((virt.pf_count != 0 ? virt.pf_count : 1) * sizeof(struct vfunction *));
    for (size_t i = 0, n = 0; i < virt.count; i++) {
        if (virt.functions[i].iov != NULL) {
            virt.pfs[n++] = &virt.functions[i];
        }
    }
    uint32_t mapped = 0;
    for (size_t i = 0; i < virt.count; i++) {
        struct vfunction *vf = &virt.functions[i];
        for (size_t k = 0; k <= BAR_COUNT; k++) {
            if (vf->bars[k].size != 0) {
                bar_update(vf, &vf->bars[k], k == ROM_INDEX);
                mapped += vf->bars[k].mapped != 0;
            }
        }
    }

    struct io_handler ports = { PCI_CFG_ADDRESS, CONFIG_PORTS, config_ports, NULL, false };
    io_register(&ports);
    if (plan->ecam != 0) {
        size_t size = ((size_t)plan->bus_end + 1) * BUS_SIZE;
        mmio_register(plan->ecam, size, &ecam_ops, NULL);
        gpt_map(plan->ecam, 0, size, 0, 0);
    }
    gpt_flush();
    printf("PCI: %u of the guest's BARs mapped onto the host's\n", mapped);
}

// Under the lock, as configuration accesses of other processors call the hook
// with its context.
void pci_virt_hook(struct pci_cfg_addr addr, const struct pci_virt_hook *hook, void *ctx) {
    spinlock_acquire(&virt.lock);
    struct vfunction *vf = vfunction_find(addr);
    if (vf != NULL) {
        vf->hook_ctx = ctx;
        vf->hook = hook;
    }
    spinlock_release(&virt.lock);
}

bool pci_virt_trap(
    struct pci_cfg_addr addr,
    unsigned int bar,
    uint64_t offset,
    size_t size,
    const struct mmio_ops *ops,
    void *ctx
) {
    struct vfunction *vf = vfunction_find(addr);
    if (vf == NULL || bar >= BAR_COUNT) {
        return false;
    }
    struct vbar *b = &vf->bars[bar];
    if (b->size == 0 || b->trap_count == BAR_TRAPS || size == 0 || offset > b->size
     || size > b->size - offset) {
        return false;
    }
    if (sub_page(b)) {
        if (size != b->size || b->trap_count != 0 || b->sub_page_ops != NULL) {
            return false;
        }
        spinlock_acquire(&virt.lock);
        b->sub_page_ctx = ctx;
        b->sub_page_ops = ops;
        if (b->mapped != 0) {
            page_arbitrate(page_down(b->mapped));
            gpt_flush();
        }
        spinlock_release(&virt.lock);
        return true;
    }
    // Pages of their own, in order.
    unsigned int at = 0;
    for (; at < b->trap_count; at++) {
        if (page_up(b->traps[at].offset + b->traps[at].size) > page_down(offset)
         && b->traps[at].offset < page_up(offset + size)) {
            return false;
        }
        if (b->traps[at].offset > offset) {
            break;
        }
    }
    int region = mmio_register(0, 0, ops, ctx);
    if (region < 0) {
        return false;
    }
    spinlock_acquire(&virt.lock);
    for (size_t i = b->trap_count; i > at; i--) {
        b->traps[i] = b->traps[i - 1];
    }
    b->traps[at] = (struct bar_trap){ offset, size, region };
    b->trap_count++;
    if (b->mapped != 0) {
        uintptr_t start = trap_start(b, b->mapped, at);
        uintptr_t end = trap_end(b, b->mapped, at);
        gpt_map(start, 0, end - start, 0, 0);
        mmio_move(region, start, end - start);
        watch_move(b, b->mapped);
        gpt_flush();
    }
    spinlock_release(&virt.lock);
    return true;
}

static void io_trap_access(
    struct vcpu *v,
    void *ctx,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    (void)v;
    const struct io_trap *t = ctx;
    t->access(t->ctx, t->base, (uint16_t)(t->offset + offset), size, in, value);
}

bool pci_virt_trap_io(
    struct pci_cfg_addr addr,
    unsigned int bar,
    uint16_t offset,
    size_t count,
    pci_virt_io_access access,
    void *ctx
) {
    struct vfunction *vf = vfunction_find(addr);
    if (vf == NULL || bar >= vf->f->bar_count || vf->f->bars[bar].kind != PCI_ENUM_BAR_IO
     || offset + count > vf->f->bars[bar].size) {
        return false;
    }
    struct io_trap *t = kmalloc(sizeof(struct io_trap));
    *t = (struct io_trap){
        .next = vf->io_traps, .bar = bar, .offset = offset, .count = count, .access = access,
        .ctx = ctx, .base = io_bar_base(vf->f, bar)
    };
    struct io_handler handler = {
        .base = (uint16_t)(t->base + offset),
        .count = t->base != 0 ? count : 0,
        .access = io_trap_access,
        .ctx = t
    };
    t->handler = io_register(&handler);
    vf->io_traps = t;
    return true;
}

bool pci_virt_vf(struct pci_cfg_addr pf, size_t n, struct pci_cfg_addr *vf) {
    spinlock_acquire(&virt.lock);
    const struct vfunction *p = vfunction_find(pf);
    bool enabled = p != NULL && p->iov != NULL && n < p->iov->count;
    if (enabled) {
        uint16_t rid = (uint16_t)(requester(p->f) + p->iov->offset + n * p->iov->stride);
        *vf = (struct pci_cfg_addr){
            pf.segment, (uint8_t)(rid >> 8), (uint8_t)(rid >> 3 & 0x1f), (uint8_t)(rid & 7)
        };
    }
    spinlock_release(&virt.lock);
    return enabled;
}

const struct pci_enum_function *pci_virt_vga_ports(void) {
    return atomic_load_explicit(&virt.vga_ports, memory_order_relaxed);
}

const struct pci_enum_function *pci_virt_vga_window(void) {
    return atomic_load_explicit(&virt.vga_window, memory_order_relaxed);
}

void pci_virt_vga_follow(void (*changed)(void)) {
    spinlock_acquire(&virt.lock);
    virt.vga_changed = changed;
    vga_route_update();
    spinlock_release(&virt.lock);
    atomic_store_explicit(&virt.vga_change, false, memory_order_relaxed);
    changed();
}

// The command register and the I/O BARs are the device's, but what the guest
// writes there has the decoding follow.
static bool function_keeps(struct vfunction *vf, uint32_t offset, size_t size) {
    if (vf->hidden || in_rebar(vf, offset) || in_sriov(vf, offset) || in_vf_rebar(vf, offset)) {
        return true;
    }
    uint32_t reg = offset & ~(uint32_t)3;
    uint32_t value;
    if (vf->hook != NULL && vf->hook->read(vf->hook_ctx, reg, &value)) {
        return true;
    }
    // A capability's ID and next pointer are the device's.
    bool control = (offset & 3) + size > PCI_MSI_FLAGS;
    if (reg == vf->f->msi_cap || reg == vf->f->msix_cap) {
        return reg != 0 && control;
    }
    bool bar = reg >= PCI_BASE_ADDRESS_0 && reg < PCI_BASE_ADDRESS_0 + 4 * BAR_COUNT;
    return msi_reg(vf, reg) || reg == PCI_COMMAND || bar
        || (reg < PCI_STD_HEADER_SIZEOF && is_kept(vf, reg));
}

bool pci_virt_config_kept(struct pci_cfg_addr addr, uint32_t offset, size_t size) {
    spinlock_acquire(&virt.lock);
    struct vfunction *vf = vfunction_find(addr);
    if (vf == NULL && virt.pf_count != 0) {
        vf = vf_find(addr);
    }
    bool kept = vf != NULL && function_keeps(vf, offset, size);
    spinlock_release(&virt.lock);
    return kept;
}

uint32_t pci_virt_config_read(struct pci_cfg_addr addr, uint32_t offset, size_t size) {
    spinlock_acquire(&virt.lock);
    uint32_t value = function_read(addr, offset, size);
    spinlock_release(&virt.lock);
    return value;
}

void pci_virt_power_changed(struct pci_cfg_addr addr) {
    spinlock_acquire(&virt.lock);
    struct vfunction *vf = vfunction_find(addr);
    bool repaired = false;
    if (vf != NULL && !vf->hidden) {
        uint32_t command = pci_cfg_read(addr, PCI_COMMAND, 2);
        repaired = reset_repair(vf);
        if (repaired) {
            pci_cfg_write(addr, PCI_COMMAND, 2, command);
            for (size_t k = 0; k <= BAR_COUNT; k++) {
                if (vf->bars[k].size != 0) {
                    bar_update(vf, &vf->bars[k], k == ROM_INDEX);
                }
            }
            msix_rearm(vf);
        }
    }
    spinlock_release(&virt.lock);
    if (repaired) {
        io_follow(vf);
    }
}

void pci_virt_resume(void) {
    spinlock_acquire(&virt.lock);
    for (size_t i = 0; i < virt.count; i++) {
        struct vfunction *vf = &virt.functions[i];
        if (!vf->hidden) {
            reset_repair(vf);
        }
    }
    spinlock_release(&virt.lock);
}

void pci_virt_config_write(
    struct pci_cfg_addr addr,
    uint32_t offset,
    size_t size,
    uint32_t value
) {
    spinlock_acquire(&virt.lock);
    struct vfunction *wrote = function_write(addr, offset, size, value);
    spinlock_release(&virt.lock);
    io_follow(wrote);
    vga_changes();
}

bool pci_virt_msix_access(
    struct pci_cfg_addr addr,
    uint64_t offset,
    size_t size,
    bool write,
    uint64_t *value
) {
    struct vfunction *vf = vfunction_find(addr);
    if (vf == NULL || vf->msix.count == 0 || offset % size != 0
     || offset + size > (uint64_t)vf->msix.count * PCI_MSIX_ENTRY_SIZE) {
        return false;
    }
    uint64_t at = vf->msix.table + offset - vf->msix.page;
    if (write) {
        msix_write(NULL, vf, at, size, *value);
    } else {
        *value = msix_read(NULL, vf, at, size);
    }
    return true;
}

void pci_virt_untrap(struct pci_cfg_addr addr, unsigned int bar, uint64_t offset) {
    struct vfunction *vf = vfunction_find(addr);
    if (vf == NULL || bar >= BAR_COUNT) {
        return;
    }
    struct vbar *b = &vf->bars[bar];
    spinlock_acquire(&virt.lock);
    if (sub_page(b)) {
        b->sub_page_ops = NULL;
        if (b->mapped != 0) {
            page_arbitrate(page_down(b->mapped));
            gpt_flush();
        }
    }
    for (size_t at = 0; at < b->trap_count; at++) {
        if (b->traps[at].offset != offset) {
            continue;
        }
        mmio_move(b->traps[at].region, 0, 0);
        b->trap_count--;
        for (size_t i = at; i < b->trap_count; i++) {
            b->traps[i] = b->traps[i + 1];
        }
        if (b->mapped != 0) {
            map(b);
            watch_move(b, b->mapped);
            gpt_flush();
        }
        break;
    }
    spinlock_release(&virt.lock);
}

// The watch's regions are in place before the BAR's pages leave the guest, so
// that an access meanwhile finds one or the other.
void pci_virt_watch(struct pci_cfg_addr addr, void (*seen)(void)) {
    struct vfunction *vf = vfunction_find(addr);
    if (vf == NULL || vf->hidden) {
        return;
    }
    spinlock_acquire(&virt.lock);
    if (atomic_load_explicit(&vf->watching, memory_order_relaxed)) {
        spinlock_release(&virt.lock);
        return;
    }
    vf->watch_seen = seen;
    atomic_store_explicit(&vf->watching, true, memory_order_relaxed);
    for (size_t k = 0; k < BAR_COUNT; k++) {
        struct vbar *b = &vf->bars[k];
        if (b->size == 0) {
            continue;
        }
        if (sub_page(b)) {
            bar_log(b, "not watched, as it is smaller than a page");
            continue;
        }
        if (b->host == 0) {
            bar_log(b, "not watched, as the host has it nowhere");
            continue;
        }
        if (!gaps_register(vf, b)) {
            bar_log(b, "not watched, as the hypervisor cannot reach it for the guest");
            continue;
        }
        b->watched = true;
        if (b->mapped != 0) {
            watch_move(b, b->mapped);
            uintptr_t base = page_down(b->mapped);
            gpt_map(base, 0, page_up(b->mapped + b->size) - base, 0, 0);
        }
    }
    gpt_flush();
    bool tell = vf->watches_logged < WATCHES_LOGGED;
    spinlock_release(&virt.lock);
    vcpu_pause_others();
    watch_io_update(vf);
    vcpu_resume_others();
    if (tell) {
        printf(
            "PCI " PCI_CFG_ADDR_FMT ": watched for the guest's first access to its BARs\n",
            PCI_CFG_ADDR_ARGS(addr)
        );
    }
}

void pci_virt_repost(void) {
    spinlock_acquire(&virt.lock);
    uint64_t cursor = 0;
    for (struct vfunction *vf; (vf = each_function(&cursor)) != NULL; ) {
        struct vmsi *m = &vf->msi;
        if (vf->hidden) {
            continue;
        }
        if (m->slot.cpu != NULL) {
            uint32_t upper = atomic_load_explicit(&m->upper, memory_order_relaxed);
            message_route(&m->slot, upper, m->address, m->data);
        }
        for (size_t k = 0; k < vf->msix.count; k++) {
            struct vmsix_entry *e = &vf->msix.entries[k];
            if (e->slot.cpu != NULL) {
                uint32_t upper = atomic_load_explicit(&e->upper, memory_order_relaxed);
                message_route(&e->slot, upper, e->address, e->data);
            }
        }
    }
    spinlock_release(&virt.lock);
}
