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
#include <uacpi/namespace.h>
#include <uacpi/status.h>
#include <uacpi/types.h>
#include <uacpi/uacpi.h>
#include <virt/pci_plan.h>
#include <core.h>
#include <handoff.h>
#include <hw/pci_cfg.h>
#include <hw/pci_enum.h>
#include <hw/pci_host.h>
#include <hw/pci_regs.h>
#include <lib/heap.h>
#include <lib/log.h>
#include <lib/printf.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/cpu.h>
#include <sys/mm.h>

#define DEVICES 32
#define PORT_FUNCTIONS 8
#define NO_ROOT UINT32_MAX

#define ELEMENT_BAR 0
#define ELEMENT_ROM 1
#define ELEMENT_LOW_WINDOW 2
#define ELEMENT_PREF_WINDOW 3
#define ELEMENT_HIGH_WINDOW 4
#define ELEMENT_LFB 5
#define ELEMENT_VF_BAR 6

// Where in a root bus or bridge an element goes: its memory window, or its one
// prefetchable window, below or above 4 GiB. A root bus has one region for
// each side of 4 GiB, so no SIDE_PREF.
#define SIDE_MEMORY 0
#define SIDE_PREF 1
#define SIDE_HIGH 2
#define SIDES 3

#define NO_CONTAINER UINT32_MAX
// Below this, the top of the guest's RAM is where its PCI memory starts at the
// latest, as the processor's and chipset's fixed ranges are above.
#define TOP_AREA ((uint64_t)0xf0000000)
// A PC's I/O APIC, HPET, local APIC, and firmware flash are from here on, and
// PCI memory below.
#define PLATFORM_BASE ((uint64_t)0xfec00000)
// The guest's PCI memory below 4 GiB starts no lower, which leaves it RAM
// there.
#define HOLE_FLOOR ((uint64_t)0xc0000000)
// Room in each root bus's region below 4 GiB for what the guest's operating
// system places there itself, such as the windows Linux 7.3.8 gives each
// bridge with a hotplug slot, 2 MiB of each kind of memory apiece
// (drivers/pci/pci.c, DEFAULT_HOTPLUG_MMIO_SIZE and
// DEFAULT_HOTPLUG_MMIO_PREF_SIZE).
#define SLACK_LOW ((uint64_t)64 << 20)
// Room above 4 GiB after a root bus's larger BARs, for what 64-bit operating
// systems place there themselves: Linux 7.3.8 tries 64-bit BARs and bridge
// windows above 4 GiB first (drivers/pci/bus.c, pci_bus_alloc_resource()).
#define SLACK_HIGH ((uint64_t)16 << 30)

// A BAR, an expansion ROM, a bridge's window, the emulated VGA's linear
// framebuffer, or a VF BAR's memory for all of its VFs, in the memory of the
// root bus or bridge it is behind.
struct element {
    uint32_t function;
    uint8_t kind;
    uint8_t bar;
    size_t side;
    size_t size;
    uint64_t align;
    // From the start of the region or window it is in.
    size_t offset;
};

// A root bus's or a bridge's elements, by side.
struct container {
    struct element *elements;
    size_t count;
    size_t capacity;
    size_t size[SIDES];
    uint64_t align[SIDES];
    uintptr_t base[SIDES];
    bool placed[SIDES];
};

struct gap {
    uintptr_t base;
    uintptr_t end;
};

static struct pci_plan plan;
static bool made;

static void element_add(struct container *c, struct element e) {
    c->elements = heap_grow(c->elements, c->count, &c->capacity, sizeof(struct element), 8);
    c->elements[c->count++] = e;
}

static bool goes_before(const struct element *a, const struct element *b) {
    if (a->align != b->align) {
        return a->align > b->align;
    }
    return a->size > b->size;
}

// The container's elements of one side, largest alignment first, each at the
// lowest offset that those before it leave free, so that the smaller ones fill
// what the alignment of the larger ones leaves between them.
static void pack(struct container *c, size_t side) {
    for (size_t i = 1; i < c->count; i++) {
        struct element e = c->elements[i];
        size_t j = i;
        while (j > 0 && goes_before(&e, &c->elements[j - 1])) {
            c->elements[j] = c->elements[j - 1];
            j--;
        }
        c->elements[j] = e;
    }
    size_t size = 0;
    uint64_t max_align = 0;
    for (size_t i = 0; i < c->count; i++) {
        struct element *e = &c->elements[i];
        if (e->side != side) {
            continue;
        }
        size_t offset = 0;
        for (size_t j = 0; j < i; ) {
            const struct element *o = &c->elements[j];
            if (o->side == side && o->offset < offset + e->size && offset < o->offset + o->size) {
                offset = align_up(o->offset + o->size, e->align);
                j = 0;
            } else {
                j++;
            }
        }
        e->offset = offset;
        if (offset + e->size > size) {
            size = offset + e->size;
        }
        if (e->align > max_align) {
            max_align = e->align;
        }
    }
    c->size[side] = size;
    c->align[side] = max_align;
}

// A window in a bridge's parent for what the bridge has on one side.
static void window_add(
    struct container *parent,
    struct container *c,
    size_t function,
    uint8_t kind,
    size_t side_inside,
    size_t side
) {
    if (c->size[side_inside] == 0) {
        return;
    }
    uint64_t align = c->align[side_inside] > PCI_MEMORY_GRANULE
                   ? c->align[side_inside]
                   : PCI_MEMORY_GRANULE;
    struct element child = {
        function, kind, 0, side, align_up(c->size[side_inside], PCI_MEMORY_GRANULE), align, 0
    };
    element_add(parent, child);
}

// Whether b is a bridge between f and its root bus.
static bool bridge_above(const struct pci_enum_function *b, const struct pci_enum_function *f) {
    for (const struct pci_enum_function *p = f->parent; p != NULL; p = p->parent) {
        if (p == b) {
            return true;
        }
    }
    return false;
}

// A bridge's window on a side, false where it is closed.
static bool side_window(
    const struct pci_enum_function *b,
    size_t side,
    uint64_t *base,
    uint64_t *last
) {
    *base = side == SIDE_PREF ? b->pref_base : b->mem_base;
    *last = side == SIDE_PREF ? b->pref_limit : b->mem_limit;
    return *last >= *base;
}

// The side of a bridge above what keeps its host addresses whose window holds
// it on the host.
static size_t fixed_side(const struct pci_enum_function *b, const struct pci_plan_fixed *fixed) {
    const struct pci_enum_bar *bar = &fixed->function->bars[fixed->bar];
    uint64_t base;
    uint64_t last;
    if (side_window(b, SIDE_PREF, &base, &last) && bar->base >= base
     && bar->base + bar->size - 1 <= last) {
        return SIDE_PREF;
    }
    return SIDE_MEMORY;
}

// Whether the BAR of f at b keeps its host address with fixed's.
static bool fixed_member(
    const struct pci_plan_fixed *fixed,
    const struct pci_enum_function *f,
    size_t b
) {
    if (fixed == NULL || f != fixed->function) {
        return false;
    }
    const struct pci_enum_bar *bar = &f->bars[b];
    if (f->parent == NULL) {
        return b == fixed->bar || bar->prefetchable;
    }
    uint64_t base;
    uint64_t last;
    bool open = side_window(f->parent, fixed_side(f->parent, fixed), &base, &last);
    return open && bar->base >= base && bar->base + bar->size - 1 <= last;
}

// A container's side as the host has it from base, size bytes, for what keeps
// its host addresses.
static void host_layout(
    const struct pci_enum_topology *t,
    struct container *c,
    size_t side,
    uintptr_t base,
    size_t size
) {
    for (size_t i = 0; i < c->count; i++) {
        struct element *e = &c->elements[i];
        const struct pci_enum_function *f = &t->functions[e->function];
        if (e->side != side) {
            continue;
        }
        uintptr_t host = 0;
        if (e->kind == ELEMENT_BAR) {
            host = page_down(f->bars[e->bar].base);
        } else if (e->kind == ELEMENT_VF_BAR) {
            host = f->vf_bars[e->bar].base;
        } else if (e->kind == ELEMENT_PREF_WINDOW) {
            host = f->pref_base;
        } else if (e->kind == ELEMENT_LOW_WINDOW) {
            host = f->mem_base;
        }
        if (host < base || host - base + e->size > size) {
            printf(
                "PCI " PCI_CFG_ADDR_FMT ": memory outside the window kept at its host addresses "
                "at 0x%llx\n",
                PCI_CFG_ADDR_ARGS(f->addr), (unsigned long long)base
            );
            continue;
        }
        e->offset = host - base;
    }
    c->size[side] = size;
}

static bool is_bridge(const struct pci_enum_function *f) {
    return f->header_type == PCI_HEADER_TYPE_BRIDGE && f->secondary_bus > f->addr.bus;
}

// The last bus number the function's bus or, for a bridge, the buses behind it
// take.
static uint8_t last_bus(const struct pci_enum_function *f) {
    bool bridge = (f->header_type == PCI_HEADER_TYPE_BRIDGE
                || f->header_type == PCI_HEADER_TYPE_CARDBUS) && f->secondary_bus > f->addr.bus;
    return bridge && f->subordinate_bus > f->addr.bus ? f->subordinate_bus : f->addr.bus;
}

static size_t root_index(const struct pci_enum_topology *t, const struct pci_enum_function *f) {
    for (size_t r = 0; r < t->root_bus_count; r++) {
        if (t->root_buses[r].segment == f->addr.segment && t->root_buses[r].bus == f->addr.bus) {
            return r;
        }
    }
    return NO_ROOT;
}

// The root bus whose hierarchy the function is in.
static size_t root_of(const struct pci_enum_topology *t, const struct pci_enum_function *f) {
    while (f->parent != NULL) {
        f = f->parent;
    }
    return root_index(t, f);
}

static uint32_t depth_of(const struct pci_enum_topology *t, const struct pci_enum_function *f) {
    size_t depth = 0;
    while (f->parent != NULL && depth < t->function_count) {
        f = f->parent;
        depth++;
    }
    return depth;
}

// Only a bridge's prefetchable window can lie above 4 GiB, and only if the
// bridge decodes 64-bit addresses there, as the 64-bit prefetchable window of
// a port does.
static bool path_reaches_high(
    const struct pci_enum_topology *t,
    const struct pci_enum_function *f,
    bool prefetchable
) {
    for (const struct pci_enum_function *b = f->parent; b != NULL; b = b->parent) {
        if (!prefetchable
         || (pci_cfg_read(b->addr, PCI_PREF_MEMORY_BASE, 4) & 0xf) != PCI_PREF_RANGE_TYPE_64) {
            return false;
        }
    }
    return prefetchable || root_of(t, f) == plan.primary;
}

// Whether what is prefetchable below 4 GiB can be in the bridge's prefetchable
// window, as firmware puts it: the bridge and those above it need to have one,
// which reads as 0 where they do not, and not need it above 4 GiB, and so the
// port above them, which always has one. The bridge is NULL for what is on a
// root bus, high_windows[n + r] whether root bus r needs its port's above 4
// GiB.
static bool pref_window_low(
    const struct pci_enum_topology *t,
    const struct pci_enum_function *bridge,
    size_t root,
    const bool *high_windows
) {
    bool port = root != plan.primary;
    if (port && high_windows[t->function_count + root]) {
        return false;
    }
    if (bridge == NULL) {
        return port;
    }
    for (const struct pci_enum_function *b = bridge; b != NULL; b = b->parent) {
        if (high_windows[b - t->functions]
         || pci_cfg_read(b->addr, PCI_PREF_MEMORY_BASE, 4) == 0) {
            return false;
        }
    }
    return true;
}

// Whether the host bridge of the function's root bus forwards size bytes from
// base to it, as it does for what the firmware assigned, and not for what a
// sizing left in a register it never assigned. Without host bridges known,
// anything goes.
static bool routed(const struct pci_enum_function *f, uintptr_t base, size_t size) {
    while (f->parent != NULL) {
        f = f->parent;
    }
    const struct pci_host *host = pci_host_scan();
    for (size_t i = 0; i < host->bridge_count; i++) {
        const struct pci_host_bridge *hb = &host->bridges[i];
        if (hb->segment != f->addr.segment || hb->bus != f->addr.bus) {
            continue;
        }
        for (size_t w = 0; w < hb->window_count; w++) {
            if (base >= hb->windows[w].base && base + size <= hb->windows[w].end) {
                return true;
            }
        }
        return false;
    }
    return true;
}

static bool bar_high(
    const struct pci_enum_topology *t,
    const struct pci_enum_function *f,
    const struct pci_enum_bar *bar
) {
    return bar->size > PCI_PLAN_LOW_BAR_MAX && bar->kind == PCI_ENUM_BAR_MEM64
        && path_reaches_high(t, f, bar->prefetchable);
}

// As bar_high(), for VF BAR b's memory for all of the function's VFs.
static bool vf_bar_high(
    const struct pci_enum_topology *t,
    const struct pci_enum_function *f,
    size_t b
) {
    const struct pci_enum_bar *bar = &f->vf_bars[b];
    return pci_enum_vf_span(f, b) > PCI_PLAN_LOW_BAR_MAX && bar->kind == PCI_ENUM_BAR_MEM64
        && path_reaches_high(t, f, bar->prefetchable);
}

// A BAR smaller than a page gets a page of its own, at the same offset in it
// as in the host's page, as the guest's page maps the host's.
static size_t element_size(size_t size) {
    return size < PAGE_SIZE ? PAGE_SIZE : size;
}

// The highest address of the gaps where size bytes aligned to align fit, taken
// out of them.
static bool take_top(struct gap *gaps, size_t *count, size_t size, uint64_t align, uint64_t *at) {
    for (size_t i = *count; i-- > 0; ) {
        if (gaps[i].end - gaps[i].base < size) {
            continue;
        }
        uintptr_t base = align_down(gaps[i].end - size, align);
        if (base < gaps[i].base) {
            continue;
        }
        uintptr_t end = base + size;
        if (end < gaps[i].end) {
            memmove(&gaps[i + 2], &gaps[i + 1], (*count - i - 1) * sizeof(struct gap));
            gaps[i + 1] = (struct gap){ end, gaps[i].end };
            (*count)++;
        }
        gaps[i].end = base;
        *at = base;
        return true;
    }
    return false;
}

// Segment 0's bus 0, or else its lowest root bus, or else the first.
static size_t primary_root(const struct pci_enum_topology *t) {
    for (size_t r = 0; r < t->root_bus_count; r++) {
        if (t->root_buses[r].segment == 0) {
            return r;
        }
    }
    return 0;
}

// The last bus number below each root bus.
static void root_ends(const struct pci_enum_topology *t, uint8_t *ends) {
    for (size_t r = 0; r < t->root_bus_count; r++) {
        ends[r] = t->root_buses[r].bus;
    }
    for (size_t i = 0; i < t->function_count; i++) {
        size_t r = root_of(t, &t->functions[i]);
        uint8_t last = last_bus(&t->functions[i]);
        if (r != NO_ROOT && last > ends[r]) {
            ends[r] = last;
        }
    }
}

static void mark(bool *used, size_t first, size_t last) {
    for (size_t bus = first; bus <= last; bus++) {
        used[bus] = true;
    }
}

static bool numbers_free(const bool *used, size_t base, size_t count) {
    if (base + count > PCI_BUSES) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        if (used[base + i]) {
            return false;
        }
    }
    return true;
}

// The guest's bus numbers: segment 0's are its own but for the root bus that
// is the guest's bus 0, and the root buses of other segments, with the buses
// below them, take the lowest numbers in a row that segment 0 leaves free.
// Gives each root bus's guest number, -1 where it has none, and returns the
// highest in use.
static uint8_t number_buses(
    const struct pci_enum_topology *t,
    const uint8_t *ends,
    int *guest_roots
) {
    bool used[PCI_BUSES];
    memset(used, 0, PCI_BUSES * sizeof(bool));
    for (size_t i = 0; i < t->function_count; i++) {
        const struct pci_enum_function *f = &t->functions[i];
        if (f->addr.segment == 0) {
            mark(used, f->addr.bus, f->addr.bus);
            if (last_bus(f) != f->addr.bus) {
                mark(used, f->secondary_bus, last_bus(f));
            }
        }
    }
    // Firmware may give a host bridge a bus with nothing on it.
    const struct pci_host *host = pci_host_scan();
    for (size_t i = 0; i < host->bridge_count; i++) {
        if (host->bridges[i].segment == 0) {
            mark(used, host->bridges[i].bus, host->bridges[i].bus);
        }
    }

    const struct pci_enum_root_bus *primary = &t->root_buses[plan.primary];
    for (size_t r = 0; r < t->root_bus_count; r++) {
        const struct pci_enum_root_bus *rb = &t->root_buses[r];
        guest_roots[r] = rb->segment == 0 ? rb->bus : -1;
    }
    if (primary->segment == 0 && primary->bus != 0) {
        plan.buses[0].bus = primary->bus;
        plan.buses[primary->bus].present = false;
        guest_roots[plan.primary] = 0;
        used[0] = true;
    }

    // The guest's bus 0 first, should it be of another segment.
    for (size_t k = 0; k <= t->root_bus_count; k++) {
        size_t r = k == 0 ? plan.primary : k - 1;
        const struct pci_enum_root_bus *rb = &t->root_buses[r];
        if (rb->segment == 0 || (k != 0 && r == plan.primary)) {
            continue;
        }
        size_t count = (size_t)ends[r] - rb->bus + 1;
        size_t base = r == plan.primary ? 0 : 1;
        while (r != plan.primary && base < PCI_BUSES && !numbers_free(used, base, count)) {
            base++;
        }
        if (base == PCI_BUSES) {
            printf(
                "PCI root bus %04x:%02x: no room for its %zu buses among the guest's bus "
                "numbers\n",
                rb->segment, rb->bus, count
            );
            continue;
        }
        for (size_t i = 0; i < count; i++) {
            plan.buses[base + i] = (struct pci_plan_bus){
                true, rb->segment, (uint8_t)(rb->bus + i)
            };
        }
        mark(used, base, base + count - 1);
        guest_roots[r] = (int)base;
    }

    uint8_t last = 0;
    for (size_t bus = 0; bus < PCI_BUSES; bus++) {
        if (used[bus]) {
            last = (uint8_t)bus;
        }
    }
    return last;
}

// The device numbers of the guest's bus 0 that its functions leave free, and
// the devices below its host bridge in the firmware's namespace where firmware
// is true, lowest first. Device 0 is the host bridge's to software.
static size_t free_devices(const struct pci_enum_topology *t, bool firmware, uint8_t *devices) {
    bool taken[DEVICES];
    memset(taken, 0, DEVICES * sizeof(bool));
    taken[0] = true;
    const struct pci_enum_root_bus *primary = &t->root_buses[plan.primary];
    for (size_t i = 0; i < t->function_count; i++) {
        const struct pci_enum_function *f = &t->functions[i];
        if (f->addr.segment == primary->segment && f->addr.bus == primary->bus) {
            taken[f->addr.device] = true;
        }
    }
    const struct pci_host *host = pci_host_scan();
    for (size_t i = 0; i < host->bridge_count && firmware; i++) {
        const struct pci_host_bridge *hb = &host->bridges[i];
        if (hb->segment != primary->segment || hb->bus != primary->bus) {
            continue;
        }
        uacpi_namespace_node *iter = NULL;
        while (uacpi_namespace_node_next_typed(hb->node, &iter, UACPI_OBJECT_DEVICE_BIT)
            == UACPI_STATUS_OK) {
            uint64_t adr;
            bool known = uacpi_eval_simple_integer(iter, "_ADR", &adr) == UACPI_STATUS_OK;
            if (known && adr >> 16 < DEVICES) {
                taken[adr >> 16] = true;
            }
        }
    }
    size_t count = 0;
    for (size_t device = 0; device < DEVICES; device++) {
        if (!taken[device]) {
            devices[count++] = (uint8_t)device;
        }
    }
    return count;
}

// A port on the guest's bus 0 for every root bus but the primary that has
// guest bus numbers, its functions on the first device numbers free.
static void ports_make(
    const struct pci_enum_topology *t,
    const uint8_t *ends,
    const int *guest_roots
) {
    size_t wanted = 0;
    for (size_t r = 0; r < t->root_bus_count; r++) {
        wanted += r != plan.primary && guest_roots[r] >= 0;
    }
    plan.ports = kmalloc((wanted != 0 ? wanted : 1) * sizeof(struct pci_plan_port));
    plan.port_count = 0;
    if (wanted == 0) {
        return;
    }
    uint8_t devices[DEVICES];
    size_t device_count = free_devices(t, true, devices);
    if (device_count * PORT_FUNCTIONS < wanted) {
        device_count = free_devices(t, false, devices);
    }
    for (size_t r = 0; r < t->root_bus_count; r++) {
        const struct pci_enum_root_bus *rb = &t->root_buses[r];
        if (r == plan.primary || guest_roots[r] < 0) {
            continue;
        }
        size_t k = plan.port_count;
        if (k / PORT_FUNCTIONS >= device_count) {
            printf(
                "PCI root bus %04x:%02x: no device number left on the guest's bus 0 for its "
                "port\n",
                rb->segment, rb->bus
            );
            continue;
        }
        plan.ports[plan.port_count++] = (struct pci_plan_port){
            .root = r,
            .device = devices[k / PORT_FUNCTIONS],
            .function = (uint8_t)(k % PORT_FUNCTIONS),
            .secondary = (uint8_t)guest_roots[r],
            .subordinate = (uint8_t)(guest_roots[r] + (ends[r] - rb->bus))
        };
    }
}

// What the root bus's functions and bridges decode of I/O space, in a window
// of whole granules.
static void io_window(
    const struct pci_enum_topology *t,
    size_t root,
    uint32_t *base,
    uint32_t *limit
) {
    uint32_t low = UINT32_MAX;
    uint32_t high = 0;
    for (size_t i = 0; i < t->function_count; i++) {
        const struct pci_enum_function *f = &t->functions[i];
        if (root_of(t, f) != root) {
            continue;
        }
        for (size_t b = 0; b < f->bar_count && b < 6; b++) {
            const struct pci_enum_bar *bar = &f->bars[b];
            if (bar->kind != PCI_ENUM_BAR_IO || bar->size == 0 || bar->base == 0) {
                continue;
            }
            if (bar->base < low) {
                low = (uint32_t)bar->base;
            }
            if (bar->base + bar->size > high) {
                high = (uint32_t)(bar->base + bar->size);
            }
        }
        if (f->header_type == PCI_HEADER_TYPE_BRIDGE && f->io_limit >= f->io_base) {
            if (f->io_base < low) {
                low = f->io_base;
            }
            if (f->io_limit + 1 > high) {
                high = f->io_limit + 1;
            }
        }
    }
    if (high == 0) {
        *base = PCI_IO_GRANULE;
        *limit = PCI_IO_GRANULE - 1;
        return;
    }
    *base = align_down(low, PCI_IO_GRANULE);
    *limit = align_up(high, PCI_IO_GRANULE) - 1;
}

// A window from a range, closed where it is empty.
static void window_of(struct pci_plan_range r, uintptr_t *base, uint64_t *limit) {
    if (r.end == r.base) {
        *base = PCI_MEMORY_GRANULE;
        *limit = PCI_MEMORY_GRANULE - 1;
    } else {
        *base = r.base;
        *limit = r.end - 1;
    }
}

static void assign(const struct pci_enum_topology *t, struct container *containers, size_t index) {
    struct container *c = &containers[index];
    for (size_t i = 0; i < c->count; i++) {
        const struct element *e = &c->elements[i];
        if (!c->placed[e->side]) {
            continue;
        }
        uintptr_t base = c->base[e->side] + e->offset;
        if (e->kind == ELEMENT_LFB) {
            plan.lfb = base;
            continue;
        }
        const struct pci_enum_function *f = &t->functions[e->function];
        struct pci_plan_function *pf = &plan.functions[e->function];
        switch (e->kind) {
            case ELEMENT_BAR: {
                pf->bars[e->bar] = base + (f->bars[e->bar].base & (e->size - 1));
                break;
            }
            case ELEMENT_ROM: {
                pf->rom = base + (f->rom.base & (e->size - 1));
                break;
            }
            case ELEMENT_VF_BAR: {
                pf->vf_bars[e->bar] = base;
                break;
            }
            case ELEMENT_LOW_WINDOW: {
                pf->mem_base = base;
                pf->mem_limit = base + e->size - 1;
                containers[e->function].base[SIDE_MEMORY] = base;
                containers[e->function].placed[SIDE_MEMORY] = true;
                break;
            }
            default: {
                size_t side = e->kind == ELEMENT_PREF_WINDOW ? SIDE_PREF : SIDE_HIGH;
                pf->pref_base = base;
                pf->pref_limit = base + e->size - 1;
                containers[e->function].base[side] = base;
                containers[e->function].placed[side] = true;
                break;
            }
        }
    }
}

// The lowest base from at, of size and align, that no obstacle overlaps.
static uintptr_t high_base(
    const struct pci_plan_range *obstacles,
    size_t count,
    uint64_t at,
    size_t size,
    uint64_t align
) {
    uintptr_t base = align_up(at, align);
    for (size_t i = 0; i < count; i++) {
        if (obstacles[i].end > base && obstacles[i].base < base + size) {
            base = align_up(obstacles[i].end, align);
        }
    }
    return base;
}

// The container of the root bus or bridge the display's VGA device is on, or
// else of the guest's bus 0.
static size_t vga_container(const struct pci_enum_topology *t, const uint32_t *parents) {
    const struct handoff_pci_address *vga = &core_handoff->video.vga_device;
    for (size_t i = 0; i < t->function_count; i++) {
        const struct pci_cfg_addr addr = t->functions[i].addr;
        if (addr.segment == vga->segment && addr.bus == vga->bus && addr.device == vga->devfn >> 3
         && addr.function == (vga->devfn & 7) && parents[i] != NO_CONTAINER) {
            return parents[i];
        }
    }
    return t->root_bus_count != 0 ? t->function_count + plan.primary : NO_CONTAINER;
}

static const struct pci_plan_port *port_of(size_t root) {
    for (size_t k = 0; k < plan.port_count; k++) {
        if (plan.ports[k].root == root) {
            return &plan.ports[k];
        }
    }
    return NULL;
}

// An element's bit among those of its function that the guest does without:
// one for each BAR, one for the ROM, and one for each VF BAR.
static uint32_t drop_bit(uint8_t kind, uint8_t bar) {
    switch (kind) {
        case ELEMENT_ROM: {
            return (uint32_t)1 << 6;
        }
        case ELEMENT_VF_BAR: {
            return (uint32_t)1 << (8 + bar);
        }
        default: {
            return (uint32_t)1 << bar;
        }
    }
}

static void larger_of(struct element *largest, const struct element *e) {
    if (largest->function == NO_CONTAINER || e->size > largest->size) {
        *largest = *e;
    }
}

// Counts e among what the guest may do without below 4 GiB, on a root bus it
// has and but for what keeps its host address: the largest of each root bus,
// and the largest over PCI_PLAN_LOW_BAR_MAX of all of them.
static void drop_consider(
    const struct pci_enum_topology *t,
    const struct pci_plan_fixed *fixed,
    const struct element *e,
    struct element *roots_largest,
    struct element *large
) {
    const struct pci_enum_function *f = &t->functions[e->function];
    size_t r = root_of(t, f);
    if (e->side == SIDE_HIGH || r >= plan.root_count
     || (r != plan.primary && port_of(r) == NULL)) {
        return;
    }
    if (fixed != NULL) {
        if (e->kind == ELEMENT_BAR && fixed_member(fixed, f, e->bar)) {
            return;
        }
        if (f->parent != NULL && bridge_above(f->parent, fixed->function)
         && e->side == fixed_side(f->parent, fixed)) {
            return;
        }
    }
    larger_of(&roots_largest[r], e);
    if (e->size > PCI_PLAN_LOW_BAR_MAX) {
        larger_of(large, e);
    }
}

static void drop_log(const struct pci_enum_function *f, const struct element *e) {
    char name[16] = "ROM";
    uint64_t size = f->rom.size;
    if (e->kind == ELEMENT_VF_BAR) {
        snprintf(name, sizeof(name), "VF BAR%u", (unsigned int)e->bar);
        size = pci_enum_vf_span(f, e->bar);
    } else if (e->kind == ELEMENT_BAR) {
        snprintf(name, sizeof(name), "BAR%u", (unsigned int)e->bar);
        size = f->bars[e->bar].size;
    }
    printf(
        "PCI " PCI_CFG_ADDR_FMT " %s: unassigned, as its 0x%llx bytes do not fit below 4 GiB with "
        "the rest\n",
        PCI_CFG_ADDR_ARGS(f->addr), name, (unsigned long long)size
    );
}

const struct pci_plan *pci_plan_make(
    const struct pci_plan_range *obstacles,
    size_t count,
    size_t lfb_size,
    uint64_t high_floor,
    const struct pci_plan_fixed *fixed
) {
    const struct pci_enum_topology *t = pci_enum_topology();
    size_t n = t->function_count;
    uint32_t roots = t->root_bus_count;
    made = true;
    plan.functions = kmalloc((n != 0 ? n : 1) * sizeof(struct pci_plan_function));
    plan.roots = kmalloc((roots != 0 ? roots : 1) * sizeof(struct pci_plan_root));
    plan.root_count = roots;
    plan.high_floor = high_floor;
    plan.primary = primary_root(t);
    bool high_allowed = core_handoff->config.pci_high_windows != 0;
    for (size_t i = 0; i < n; i++) {
        plan.functions[i] = (struct pci_plan_function){
            .mem_base = PCI_MEMORY_GRANULE,
            .mem_limit = PCI_MEMORY_GRANULE - 1,
            .pref_base = PCI_MEMORY_GRANULE,
            .pref_limit = PCI_MEMORY_GRANULE - 1
        };
    }

    // The guest's bus numbers, and the ports in place of the root buses but
    // the primary.
    for (size_t bus = 0; bus < PCI_BUSES; bus++) {
        plan.buses[bus] = (struct pci_plan_bus){ true, 0, (uint8_t)bus };
    }
    uint8_t *ends = kmalloc((roots != 0 ? roots : 1) * sizeof(uint8_t));
    int *guest_roots = kmalloc((roots != 0 ? roots : 1) * sizeof(int));
    if (roots != 0) {
        root_ends(t, ends);
        plan.bus_end = number_buses(t, ends, guest_roots);
        ports_make(t, ends, guest_roots);
    }
    kfree(ends);
    kfree(guest_roots);

    uint32_t *parents = kmalloc((n != 0 ? n : 1) * sizeof(uint32_t));
    for (size_t i = 0; i < n; i++) {
        const struct pci_enum_function *f = &t->functions[i];
        uint32_t r = root_index(t, f);
        if (f->parent != NULL) {
            parents[i] = (uint32_t)(f->parent - t->functions);
        } else {
            parents[i] = r != NO_ROOT ? n + r : NO_CONTAINER;
        }
    }

    // What keeps its host addresses, on the guest's bus 0 only: the function
    // on the root bus it is on or behind.
    size_t fixed_top = NO_CONTAINER;
    if (fixed != NULL) {
        const struct pci_enum_function *top = fixed->function;
        while (top->parent != NULL) {
            top = top->parent;
        }
        if (root_of(t, top) == plan.primary) {
            fixed_top = (size_t)(top - t->functions);
        } else {
            printf(
                "PCI " PCI_CFG_ADDR_FMT ": cannot keep its host addresses off the guest's bus 0\n",
                PCI_CFG_ADDR_ARGS(fixed->function->addr)
            );
            fixed = NULL;
        }
    }

    // The bridges, and the ports, with something above 4 GiB behind them.
    bool *high_windows = kmalloc((n + roots != 0 ? n + roots : 1) * sizeof(bool));
    for (size_t i = 0; i < n + roots; i++) {
        high_windows[i] = false;
    }
    for (size_t i = 0; i < n && high_allowed; i++) {
        const struct pci_enum_function *f = &t->functions[i];
        for (size_t b = 0; b < 6 + PCI_SRIOV_NUM_BARS; b++) {
            bool high = b < 6
                      ? b < f->bar_count && bar_high(t, f, &f->bars[b])
                      : vf_bar_high(t, f, b - 6);
            if (!high) {
                continue;
            }
            for (const struct pci_enum_function *up = f->parent; up != NULL; up = up->parent) {
                high_windows[up - t->functions] = true;
            }
            size_t r = root_of(t, f);
            if (r != NO_ROOT) {
                high_windows[n + r] = true;
            }
        }
    }

    // The deepest bridges first, so that each window holds its bridges'.
    uint32_t *order = kmalloc((n != 0 ? n : 1) * sizeof(uint32_t));
    uint32_t *depths = kmalloc((n != 0 ? n : 1) * sizeof(uint32_t));
    uint32_t bridges = 0;
    for (size_t i = 0; i < n; i++) {
        if (is_bridge(&t->functions[i]) && parents[i] != NO_CONTAINER) {
            depths[i] = depth_of(t, &t->functions[i]);
            size_t j = bridges++;
            while (j > 0 && depths[order[j - 1]] < depths[i]) {
                order[j] = order[j - 1];
                j--;
            }
            order[j] = i;
        }
    }

    // What the room below 4 GiB cannot hold with the rest: what is over
    // PCI_PLAN_LOW_BAR_MAX first, the largest first, then the largest of the
    // root bus whose memory does not fit, as EDK II's PciBusDxe rejects the
    // device that takes the most of a root bridge's resources that do not fit,
    // and tries again (edk2-stable202611,
    // MdeModulePkg/Bus/Pci/PciBusDxe/PciLib.c,
    // PciHostBridgeResourceAllocator()).
    uint32_t *dropped = kmalloc((n != 0 ? n : 1) * sizeof(uint32_t));
    for (size_t i = 0; i < n; i++) {
        dropped[i] = 0;
    }
    bool first = true;
    uint64_t slack = SLACK_LOW;
    struct element *roots_largest = kmalloc((roots != 0 ? roots : 1) * sizeof(struct element));
    struct container *containers;
    struct gap *gaps;
    uint32_t *placing;
    uint64_t *piece_align;
    uint64_t *piece_size;
    bool *missed;
lay_out:;
    // The bridges' containers by function index, then the root buses'.
    containers = kmalloc((n + roots != 0 ? n + roots : 1) * sizeof(struct container));
    for (size_t i = 0; i < n + roots; i++) {
        containers[i] = (struct container){ .elements = NULL };
    }
    for (size_t r = 0; r < roots; r++) {
        roots_largest[r] = (struct element){ .function = NO_CONTAINER };
    }
    struct element large = { .function = NO_CONTAINER };
    for (size_t i = 0; i < n; i++) {
        const struct pci_enum_function *f = &t->functions[i];
        if (parents[i] == NO_CONTAINER) {
            continue;
        }
        struct container *c = &containers[parents[i]];
        bool pref_low = pref_window_low(t, f->parent, root_of(t, f), high_windows);
        for (size_t b = 0; b < f->bar_count && b < 6; b++) {
            const struct pci_enum_bar *bar = &f->bars[b];
            if ((bar->kind != PCI_ENUM_BAR_MEM32 && bar->kind != PCI_ENUM_BAR_MEM64)
             || bar->size == 0
             || bar->base == 0
             || (dropped[i] & drop_bit(ELEMENT_BAR, b)) != 0) {
                continue;
            }
            bool above = bar_high(t, f, bar);
            if (above && !high_allowed) {
                if (first) {
                    printf(
                        "PCI " PCI_CFG_ADDR_FMT " BAR%zu: its 0x%llx bytes go below 4 GiB for "
                        "the guest, as pci_high_windows is off\n",
                        PCI_CFG_ADDR_ARGS(f->addr), b, (unsigned long long)bar->size
                    );
                }
                above = false;
            }
            size_t side = SIDE_MEMORY;
            if (above) {
                side = SIDE_HIGH;
            } else if (fixed_member(fixed, f, b)) {
                side = f->parent != NULL ? fixed_side(f->parent, fixed) : SIDE_PREF;
            } else if (bar->prefetchable && pref_low) {
                side = SIDE_PREF;
            }
            size_t size = element_size(bar->size);
            struct element e = { i, ELEMENT_BAR, b, side, size, size, 0 };
            element_add(c, e);
            drop_consider(t, fixed, &e, roots_largest, &large);
        }
        if (f->rom.kind == PCI_ENUM_BAR_MEM32 && f->rom.size != 0 && f->rom.base != 0
         && routed(f, f->rom.base, f->rom.size) && (dropped[i] & drop_bit(ELEMENT_ROM, 0)) == 0) {
            size_t size = element_size(f->rom.size);
            struct element e = { i, ELEMENT_ROM, 0, SIDE_MEMORY, size, size, 0 };
            element_add(c, e);
            drop_consider(t, fixed, &e, roots_largest, &large);
        }
        // Firmware gives each VF BAR the memory of all of the function's VFs,
        // as EDK II's PciBusDxe does (InitialVFs, which is TotalVFs where
        // there is one root), its alignment one VF's.
        for (size_t b = 0; b < PCI_SRIOV_NUM_BARS; b++) {
            const struct pci_enum_bar *bar = &f->vf_bars[b];
            uint64_t span = pci_enum_vf_span(f, b);
            if (span == 0 || bar->base == 0 || (dropped[i] & drop_bit(ELEMENT_VF_BAR, b)) != 0) {
                continue;
            }
            bool above = vf_bar_high(t, f, b);
            if (above && !high_allowed) {
                if (first) {
                    printf(
                        "PCI " PCI_CFG_ADDR_FMT " VF BAR%zu: its 0x%llx bytes go below 4 GiB for "
                        "the guest, as pci_high_windows is off\n",
                        PCI_CFG_ADDR_ARGS(f->addr), b, (unsigned long long)span
                    );
                }
                above = false;
            }
            size_t side = SIDE_MEMORY;
            if (above) {
                side = SIDE_HIGH;
            } else if (bar->prefetchable && pref_low) {
                side = SIDE_PREF;
            }
            struct element e = { i, ELEMENT_VF_BAR, b, side, element_size(span), bar->size, 0 };
            element_add(c, e);
            drop_consider(t, fixed, &e, roots_largest, &large);
        }
    }
    // In the memory of what the VGA's card is on: an installed Windows 7 keeps
    // to 16 colours with the linear framebuffer in memory taken from RAM, and
    // on a root bus's when the card is behind a bridge.
    size_t lfb_container = lfb_size != 0 ? vga_container(t, parents) : NO_CONTAINER;
    if (lfb_container != NO_CONTAINER) {
        element_add(
            &containers[lfb_container],
            (struct element){ 0, ELEMENT_LFB, 0, SIDE_MEMORY, lfb_size, 2 * ONE_MIB, 0 }
        );
    }

    for (size_t k = 0; k < bridges; k++) {
        size_t i = order[k];
        struct container *c = &containers[i];
        pack(c, SIDE_MEMORY);
        pack(c, SIDE_PREF);
        pack(c, SIDE_HIGH);
        const struct pci_enum_function *b = &t->functions[i];
        struct container *parent = &containers[parents[i]];
        // A root bus has a region below 4 GiB, a port two windows, and the
        // guest's bus 0 a second one for what keeps its host addresses.
        bool on_primary = b->parent == NULL && root_of(t, b) == plan.primary;
        size_t low_to = SIDE_MEMORY;
        size_t pref_to = on_primary ? SIDE_MEMORY : SIDE_PREF;
        if (fixed != NULL && bridge_above(b, fixed->function)) {
            size_t side = fixed_side(b, fixed);
            uint64_t base;
            uint64_t last;
            side_window(b, side, &base, &last);
            host_layout(t, c, side, base, last - base + 1);
            size_t to = i == fixed_top ? SIDE_PREF : fixed_side(b->parent, fixed);
            if (side == SIDE_MEMORY) {
                low_to = to;
            } else {
                pref_to = to;
            }
        }
        window_add(parent, c, i, ELEMENT_LOW_WINDOW, SIDE_MEMORY, low_to);
        window_add(parent, c, i, ELEMENT_PREF_WINDOW, SIDE_PREF, pref_to);
        window_add(parent, c, i, ELEMENT_HIGH_WINDOW, SIDE_HIGH, SIDE_HIGH);
    }

    // The guest's PCI hole: what the obstacles leave between its floor, or
    // what keeps its host addresses below that, and the platform's ranges.
    gaps = kmalloc((count + 2 * roots + 4) * sizeof(struct gap));
    size_t gap_count = 0;
    uint64_t cursor = fixed != NULL && fixed->base < HOLE_FLOOR ? fixed->base : HOLE_FLOOR;
    for (size_t i = 0; i <= count; i++) {
        uintptr_t end = i < count ? obstacles[i].base : PLATFORM_BASE;
        if (end > PLATFORM_BASE) {
            end = PLATFORM_BASE;
        }
        if (end > cursor) {
            gaps[gap_count++] = (struct gap){ cursor, end };
        }
        if (i < count && obstacles[i].end > cursor) {
            cursor = obstacles[i].end;
        }
        if (cursor >= PLATFORM_BASE) {
            break;
        }
    }

    // The guest's configuration space window, where the host has one.
    bool ecam_present = false;
    for (size_t bus = 0; bus <= plan.bus_end && roots != 0; bus++) {
        const struct pci_plan_bus *b = &plan.buses[bus];
        if (b->present && pci_cfg_ecam_base(b->segment, b->bus) != 0) {
            ecam_present = true;
        }
    }
    size_t ecam_size = ((size_t)plan.bus_end + 1) * ONE_MIB;

    // The guest's bus 0's region below 4 GiB, the ports' windows there, and
    // the configuration space window, largest alignment first, from the top
    // down. Root buses that have no port are not the guest's.
    uint64_t high_cursor = high_floor;
    uint64_t address_limit = (uint64_t)1 << cpu_physical_address_bits();
    plan.tolud = FOUR_GIB;
    plan.ecam = 0;
    size_t ecam_piece = 2 * (size_t)roots;
    size_t pieces = ecam_piece + 1;
    placing = kmalloc(pieces * sizeof(uint32_t));
    piece_align = kmalloc(pieces * sizeof(uint64_t));
    piece_size = kmalloc(pieces * sizeof(uint64_t));
    missed = kmalloc(pieces * sizeof(bool));
    uint32_t placed = 0;
    for (size_t r = 0; r < roots; r++) {
        struct container *c = &containers[n + r];
        pack(c, SIDE_MEMORY);
        pack(c, SIDE_PREF);
        pack(c, SIDE_HIGH);
        plan.roots[r] = (struct pci_plan_root){
            .segment = t->root_buses[r].segment,
            .bus = t->root_buses[r].bus
        };
        piece_size[2 * r] = 0;
        piece_size[2 * r + 1] = 0;
        if (r != plan.primary && port_of(r) == NULL) {
            continue;
        }
        // Only where BARs are, as Windows XP fails to start with a window
        // above 4 GiB in its root bus's resources. Behind a port, the guest
        // reaches this region through the port's prefetchable window.
        if (c->size[SIDE_HIGH] != 0) {
            uint64_t align = c->align[SIDE_HIGH] > ONE_MIB ? c->align[SIDE_HIGH] : ONE_MIB;
            uintptr_t base = high_base(
                obstacles, count, high_cursor, c->size[SIDE_HIGH] + SLACK_HIGH, align
            );
            uint64_t end = base + c->size[SIDE_HIGH];
            if (address_limit > end) {
                end += address_limit - end < SLACK_HIGH ? address_limit - end : SLACK_HIGH;
            }
            c->base[SIDE_HIGH] = base;
            c->placed[SIDE_HIGH] = true;
            high_cursor = end;
            plan.roots[r].high = (struct pci_plan_range){ base, end };
        }
        for (size_t s = 0; s < 2; s++) {
            size_t side = s == 0 ? SIDE_MEMORY : SIDE_PREF;
            piece_size[2 * r + s] = align_up(c->size[side], ONE_MIB) + (s == 0 ? slack : 0);
            piece_align[2 * r + s] = c->align[side] > ONE_MIB ? c->align[side] : ONE_MIB;
        }
        if (fixed != NULL && r == plan.primary) {
            host_layout(t, c, SIDE_PREF, fixed->base, fixed->end - fixed->base);
            c->base[SIDE_PREF] = fixed->base;
            c->placed[SIDE_PREF] = true;
            plan.roots[r].pref = (struct pci_plan_range){ fixed->base, fixed->end };
            piece_size[2 * r + 1] = 0;
        }
    }
    piece_size[ecam_piece] = ecam_present ? ecam_size : 0;
    piece_align[ecam_piece] = ONE_MIB;
    for (size_t p = 0; p < pieces; p++) {
        if (piece_size[p] == 0) {
            continue;
        }
        size_t j = placed++;
        while (j > 0
            && (piece_align[placing[j - 1]] < piece_align[p]
             || (piece_align[placing[j - 1]] == piece_align[p]
              && piece_size[placing[j - 1]] < piece_size[p]))) {
            placing[j] = placing[j - 1];
            j--;
        }
        placing[j] = p;
    }
    size_t short_root = NO_ROOT;
    for (size_t p = 0; p < pieces; p++) {
        missed[p] = false;
    }
    for (size_t k = 0; k < placed; k++) {
        uint32_t p = placing[k];
        uint64_t at;
        if (!take_top(gaps, &gap_count, piece_size[p], piece_align[p], &at)) {
            missed[p] = true;
            if (p != ecam_piece && short_root == NO_ROOT) {
                short_root = p / 2;
            }
            continue;
        }
        if (at < plan.tolud) {
            plan.tolud = at;
        }
        if (p == ecam_piece) {
            plan.ecam = at;
            continue;
        }
        size_t r = p / 2;
        size_t side = p % 2 == 0 ? SIDE_MEMORY : SIDE_PREF;
        containers[n + r].base[side] = at;
        containers[n + r].placed[side] = true;
        struct pci_plan_range range = { at, at + piece_size[p] };
        if (side == SIDE_MEMORY) {
            plan.roots[r].low = range;
        } else {
            plan.roots[r].pref = range;
        }
    }
    struct element drop = large;
    if (short_root != NO_ROOT && large.function == NO_CONTAINER) {
        drop = roots_largest[short_root];
    }
    bool yields = slack != 0 && (short_root != NO_ROOT || missed[ecam_piece]);
    if (yields || (short_root != NO_ROOT && drop.function != NO_CONTAINER)) {
        // The operating system's room goes before any BAR does.
        if (yields) {
            slack = 0;
        } else {
            slack = SLACK_LOW;
            dropped[drop.function] |= drop_bit(drop.kind, drop.bar);
            drop_log(&t->functions[drop.function], &drop);
        }
        for (size_t i = 0; i < n + roots; i++) {
            kfree(containers[i].elements);
        }
        kfree(containers);
        kfree(gaps);
        kfree(placing);
        kfree(piece_align);
        kfree(piece_size);
        kfree(missed);
        first = false;
        goto lay_out;
    }
    if (slack == 0) {
        printf("PCI: the guest's BARs leave no room below 4 GiB for what its OS places there\n");
    }
    for (size_t p = 0; p < pieces; p++) {
        if (!missed[p]) {
            continue;
        }
        if (p == ecam_piece) {
            printf("PCI: no room below 4 GiB for the guest's configuration space window\n");
        } else {
            printf(
                "PCI root bus %04x:%02x: no room below 4 GiB for 0x%llx bytes of BARs\n",
                plan.roots[p / 2].segment, plan.roots[p / 2].bus, (unsigned long long)piece_size[p]
            );
        }
    }

    for (size_t i = 0; i < count; i++) {
        if (obstacles[i].base >= TOP_AREA && obstacles[i].base < plan.tolud) {
            plan.tolud = obstacles[i].base;
        }
    }
    if (fixed != NULL && fixed->base < plan.tolud) {
        plan.tolud = fixed->base;
    }
    if (plan.tolud > TOP_AREA && plan.ecam == 0 && placed == 0) {
        plan.tolud = TOP_AREA;
    }

    // From the root buses down, so that each window has its place first.
    for (size_t r = 0; r < roots; r++) {
        assign(t, containers, n + r);
    }
    for (size_t k = bridges; k-- > 0; ) {
        assign(t, containers, order[k]);
    }
    for (size_t k = 0; k < plan.port_count; k++) {
        struct pci_plan_port *port = &plan.ports[k];
        const struct pci_plan_root *pr = &plan.roots[port->root];
        window_of(pr->low, &port->mem_base, &port->mem_limit);
        window_of(
            pr->pref.end != pr->pref.base ? pr->pref : pr->high, &port->pref_base,
            &port->pref_limit
        );
        io_window(t, port->root, &port->io_base, &port->io_limit);
    }

    for (size_t i = 0; i < n + roots; i++) {
        kfree(containers[i].elements);
    }
    kfree(containers);
    kfree(high_windows);
    kfree(parents);
    kfree(order);
    kfree(depths);
    kfree(dropped);
    kfree(roots_largest);
    kfree(gaps);
    kfree(placing);
    kfree(piece_align);
    kfree(piece_size);
    kfree(missed);

    for (size_t r = 0; r < roots; r++) {
        const struct pci_plan_root *pr = &plan.roots[r];
        printf(
            "PCI root bus %04x:%02x: guest memory 0x%llx-0x%llx",
            pr->segment, pr->bus, (unsigned long long)pr->low.base, (unsigned long long)pr->low.end
        );
        if (pr->pref.end != pr->pref.base) {
            printf(
                ", prefetchable 0x%llx-0x%llx",
                (unsigned long long)pr->pref.base, (unsigned long long)pr->pref.end
            );
        }
        if (pr->high.end != pr->high.base) {
            printf(
                ", and 0x%llx-0x%llx",
                (unsigned long long)pr->high.base, (unsigned long long)pr->high.end
            );
        }
        printf("\n");
    }
    for (size_t k = 0; k < plan.port_count; k++) {
        const struct pci_plan_port *port = &plan.ports[k];
        const struct pci_plan_root *pr = &plan.roots[port->root];
        printf(
            "PCI root bus %04x:%02x: the guest's buses %02x-%02x, behind its port at 00:%02x.%x\n",
            pr->segment, pr->bus, port->secondary, port->subordinate, port->device, port->function
        );
    }
    if (plan.ecam != 0) {
        printf(
            "PCI: guest configuration space for buses 00-%02x at 0x%llx\n",
            plan.bus_end, (unsigned long long)plan.ecam
        );
    }
    printf("PCI: the guest's PCI hole starts at 0x%llx\n", (unsigned long long)plan.tolud);
    return &plan;
}

const struct pci_plan *pci_plan(void) {
    return made ? &plan : NULL;
}

int pci_plan_guest_bus(uint16_t segment, uint8_t bus) {
    if (!made) {
        return segment == 0 ? bus : -1;
    }
    for (size_t g = 0; g < PCI_BUSES; g++) {
        const struct pci_plan_bus *b = &plan.buses[g];
        if (b->present && b->segment == segment && b->bus == bus) {
            return (int)g;
        }
    }
    return -1;
}
