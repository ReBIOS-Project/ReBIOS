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
#include <uacpi/acpi.h>
#include <uacpi/namespace.h>
#include <uacpi/platform/types.h>
#include <uacpi/resources.h>
#include <uacpi/status.h>
#include <uacpi/tables.h>
#include <uacpi/types.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <hw/acpi_irq.h>
#include <hw/acpi.h>
#include <hw/isa.h>
#include <hw/pci_cfg.h>
#include <hw/pci_enum.h>
#include <lib/heap.h>
#include <lib/log.h>
#include <lib/printf.h>
#include <lib/util.h>
#include <memory.h>

#define PCI_PINS 4
// Linux 7.3.8's penalties for the IRQs it could give a link device (ACPI 6.6,
// 6.2.14), drivers/acpi/pci_link.c.
#define LINK_POSSIBLE_MAX 16
#define PENALTY_PCI_POSSIBLE (16 * 16)
#define PENALTY_PCI_USING (16 * 16 * 16)
#define PENALTY_ISA_TYPICAL (16 * 16 * 16 * 16)
#define PENALTY_ISA_USED (16 * 16 * 16 * 16 * 16)
#define PENALTY_ISA_ALWAYS (16 * 16 * 16 * 16 * 16 * 16)
// The function number of every _PRT entry's Address: all functions, ACPI 6.6,
// 6.2.14.
#define PRT_ANY_FUNCTION ((uint32_t)0xffff)
#define ADDR_TEXT_SIZE 16

struct host_bridge {
    uacpi_namespace_node *node;
    uint16_t segment;
    uint8_t bus;
    bool present;
};

// A bus as the namespace describes it.
struct bus_info {
    uint16_t segment;
    uint8_t number;
    // Whether a host bridge has it: a pin its _PRT does not route goes no
    // further.
    bool root;
    uacpi_namespace_node *node;
    uacpi_pci_routing_table *prt;
};

struct lookup {
    struct host_bridge *host_bridges;
    size_t host_bridge_count;
    size_t host_bridge_capacity;
    // Each bus looked up has a function on it, if only a bridge, so there are
    // no more of them than functions.
    struct bus_info *buses;
    size_t bus_count;
};

struct link_search {
    size_t index;
    size_t position;
    struct acpi_irq_pci_route *route;
    bool found;
};

// The interrupt a link device is at, 0 where the firmware left it disabled,
// and the interrupts it can be at, of one descriptor's type, triggering, and
// polarity.
struct link {
    uacpi_namespace_node *node;
    uint32_t active;
    uint32_t possible[LINK_POSSIBLE_MAX];
    size_t possible_count;
    uint32_t type;
    uint8_t triggering;
    uint8_t polarity;
};

// The timer's, the keyboard's, and the cascade's IRQs always taken, the other
// ISA ones mostly, and 9 to 11 left for PCI.
static const uint32_t isa_penalty[ISA_IRQS] = {
    PENALTY_ISA_ALWAYS, PENALTY_ISA_ALWAYS, PENALTY_ISA_ALWAYS, PENALTY_ISA_TYPICAL,
    PENALTY_ISA_TYPICAL, PENALTY_ISA_TYPICAL, PENALTY_ISA_TYPICAL, PENALTY_ISA_TYPICAL,
    PENALTY_ISA_TYPICAL, 0, 0, 0, PENALTY_ISA_USED, PENALTY_ISA_USED, PENALTY_ISA_USED,
    PENALTY_ISA_USED
};

static struct acpi_irq_pci_route *routes;
static size_t route_count;
static bool routes_done;

static struct link *links;
static size_t link_count;
static bool links_done;

static uint16_t isa_claimed;
static bool isa_claimed_done;

static struct acpi_irq_device_line *device_lines;
static size_t device_line_count;
static size_t device_line_capacity;
static bool device_lines_done;

static bool namespace_loaded(void) {
    return uacpi_get_current_init_level() >= UACPI_INIT_LEVEL_NAMESPACE_LOADED;
}

static bool device_present(uacpi_namespace_node *node) {
    uacpi_u32 sta;
    return uacpi_eval_sta(node, &sta) == UACPI_STATUS_OK
        && (sta & ACPI_STA_RESULT_DEVICE_PRESENT) != 0;
}

static uacpi_iteration_decision host_bridge_found(
    void *user,
    uacpi_namespace_node *node,
    uacpi_u32 depth
) {
    (void)depth;
    struct lookup *l = user;
    if (!uacpi_device_matches_pnp_id(node, acpi_host_bridge_ids)) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    uint64_t segment;
    uint64_t bus;
    if (!acpi_eval_optional(node, "_SEG", &segment, NULL)
     || !acpi_host_bridge_bus(node, &bus, NULL)) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }

    l->host_bridges = heap_grow(
        l->host_bridges, l->host_bridge_count, &l->host_bridge_capacity,
        sizeof(struct host_bridge), 8
    );
    // The low bits only, ACPI 6.6, 6.5.5 and 6.5.6.
    struct host_bridge *hb = &l->host_bridges[l->host_bridge_count++];
    *hb = (struct host_bridge){
        .node = node,
        .segment = (uint16_t)segment,
        .bus = (uint8_t)bus,
        .present = device_present(node)
    };

    const char *path = acpi_path(node);
    printf(
        "PCI host bridge %s: segment %04x, bus %02x%s\n",
        path, hb->segment, hb->bus, hb->present ? "" : ", not present"
    );
    acpi_path_free(path);
    return UACPI_ITERATION_DECISION_CONTINUE;
}

// Should the namespace give a bus to more than one host bridge, those not
// present make way for one that is.
static uacpi_namespace_node *host_bridge_node(
    const struct lookup *l,
    uint16_t segment,
    uint8_t bus
) {
    uacpi_namespace_node *first = NULL;
    for (size_t i = 0; i < l->host_bridge_count; i++) {
        const struct host_bridge *hb = &l->host_bridges[i];
        if (hb->segment != segment || hb->bus != bus) {
            continue;
        }
        if (hb->present) {
            return hb->node;
        }
        if (first == NULL) {
            first = hb->node;
        }
    }
    return first;
}

// The child device object with the address, a present one first, as with host
// bridges.
static uacpi_namespace_node *child_at(uacpi_namespace_node *parent, uint64_t adr) {
    uacpi_namespace_node *first = NULL;
    uacpi_namespace_node *iter = NULL;
    for (;;) {
        uacpi_status status = uacpi_namespace_node_next_typed(
            parent, &iter, UACPI_OBJECT_DEVICE_BIT
        );
        if (status != UACPI_STATUS_OK) {
            break;
        }
        uint64_t value;
        if (uacpi_eval_simple_integer(iter, "_ADR", &value) != UACPI_STATUS_OK || value != adr) {
            continue;
        }
        if (device_present(iter)) {
            return iter;
        }
        if (first == NULL) {
            first = iter;
        }
    }
    return first;
}

// The bus's device object is its host bridge, or else the child of the object
// of the bus above that has the address of the bus's bridge.
static struct bus_info *bus_get(
    struct lookup *l,
    uint16_t segment,
    uint8_t number,
    const struct pci_enum_function *bridge
) {
    for (size_t i = 0; i < l->bus_count; i++) {
        if (l->buses[i].segment == segment && l->buses[i].number == number) {
            return &l->buses[i];
        }
    }

    uacpi_namespace_node *node = host_bridge_node(l, segment, number);
    bool root = node != NULL;
    if (!root && bridge != NULL) {
        const struct bus_info *above = bus_get(
            l, bridge->addr.segment, bridge->addr.bus, bridge->parent
        );
        if (above->node != NULL) {
            uint64_t adr = (uint64_t)bridge->addr.device << 16 | bridge->addr.function;
            node = child_at(above->node, adr);
        }
    }

    struct bus_info *info = &l->buses[l->bus_count++];
    *info = (struct bus_info){
        .segment = segment,
        .number = number,
        .root = root,
        .node = node,
        .prt = NULL
    };
    if (node != NULL) {
        uacpi_status status = uacpi_get_pci_routing_table(node, &info->prt);
        if (status != UACPI_STATUS_OK) {
            info->prt = NULL;
            if (status != UACPI_STATUS_NOT_FOUND) {
                acpi_log_failure(node, "_PRT", status);
            }
        }
    }
    return info;
}

static const uacpi_pci_routing_table_entry *prt_find(
    const uacpi_pci_routing_table *prt,
    uint8_t device,
    uint8_t pin
) {
    if (prt == NULL) {
        return NULL;
    }
    uint32_t address = (uint32_t)device << 16 | PRT_ANY_FUNCTION;
    for (size_t i = 0; i < prt->num_entries; i++) {
        const uacpi_pci_routing_table_entry *entry = &prt->entries[i];
        if (entry->address == address && entry->pin == pin - 1) {
            return entry;
        }
    }
    return NULL;
}

// The pin of the bridge above that a device's pin reaches, PCI-to-PCI Bridge
// Architecture Specification 1.1, Table 9-1.
static uint8_t bridge_pin(uint8_t device, uint8_t pin) {
    return (uint8_t)((pin - 1 + device) % PCI_PINS + 1);
}

static void route_set(
    struct acpi_irq_pci_route *route,
    uint32_t gsi,
    uint8_t triggering,
    uint8_t polarity
) {
    route->gsi = gsi;
    route->level = triggering == UACPI_TRIGGERING_LEVEL;
    route->active_low = polarity == UACPI_POLARITY_ACTIVE_LOW;
}

static uacpi_iteration_decision link_resource(void *user, uacpi_resource *resource) {
    struct link_search *search = user;
    if (search->position++ != search->index) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    if (resource->type == UACPI_RESOURCE_TYPE_IRQ && resource->irq.num_irqs != 0) {
        route_set(
            search->route, resource->irq.irqs[0], resource->irq.triggering, resource->irq.polarity
        );
        search->found = true;
    } else if (resource->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ
            && resource->extended_irq.num_irqs != 0) {
        route_set(
            search->route, resource->extended_irq.irqs[0], resource->extended_irq.triggering,
            resource->extended_irq.polarity
        );
        search->found = true;
    }
    return UACPI_ITERATION_DECISION_BREAK;
}

static uacpi_iteration_decision link_possible(void *user, uacpi_resource *resource) {
    struct link *l = user;
    if (resource->type == UACPI_RESOURCE_TYPE_IRQ) {
        const uacpi_resource_irq *irq = &resource->irq;
        for (size_t i = 0; i < irq->num_irqs && l->possible_count < LINK_POSSIBLE_MAX; i++) {
            l->possible[l->possible_count++] = irq->irqs[i];
        }
        l->triggering = resource->irq.triggering;
        l->polarity = resource->irq.polarity;
    } else if (resource->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
        const uacpi_resource_extended_irq *x = &resource->extended_irq;
        for (size_t i = 0; i < x->num_irqs && l->possible_count < LINK_POSSIBLE_MAX; i++) {
            l->possible[l->possible_count++] = x->irqs[i];
        }
        l->triggering = x->triggering;
        l->polarity = x->polarity;
    } else {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    l->type = resource->type;
    return UACPI_ITERATION_DECISION_BREAK;
}

static uacpi_iteration_decision link_current(void *user, uacpi_resource *resource) {
    uint32_t *active = user;
    if (resource->type == UACPI_RESOURCE_TYPE_IRQ && resource->irq.num_irqs != 0) {
        *active = resource->irq.irqs[0];
    } else if (resource->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ
            && resource->extended_irq.num_irqs != 0) {
        *active = resource->extended_irq.irqs[0];
    } else {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    return UACPI_ITERATION_DECISION_BREAK;
}

static uint32_t link_active(uacpi_namespace_node *node) {
    uint32_t active = 0;
    uacpi_for_each_device_resource(node, "_CRS", link_current, &active);
    return active;
}

static uacpi_iteration_decision link_found(
    void *user,
    uacpi_namespace_node *node,
    uacpi_u32 depth
) {
    (void)depth;
    size_t *count = user;
    if (links != NULL) {
        struct link *l = &links[*count];
        *l = (struct link){ .node = node, .active = link_active(node) };
        uacpi_for_each_device_resource(node, "_PRS", link_possible, l);
        // A current IRQ it cannot take is no IRQ, as Linux 7.3.8 takes it,
        // where it has a list of those it can take at all.
        bool possible = l->possible_count == 0;
        for (size_t i = 0; i < l->possible_count; i++) {
            possible |= l->possible[i] == l->active;
        }
        if (!possible) {
            l->active = 0;
        }
    }
    (*count)++;
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static void links_find(void) {
    links_done = true;
    size_t count = 0;
    uacpi_find_devices_at(uacpi_namespace_root(), acpi_link_ids, link_found, &count);
    if (count == 0) {
        return;
    }
    links = kmalloc(count * sizeof(struct link));
    link_count = 0;
    uacpi_find_devices_at(uacpi_namespace_root(), acpi_link_ids, link_found, &link_count);
}

// PCI may share the SCI where it is level-triggered and active low, and the
// ISA IRQs devices use are taken, as Linux 7.3.8 has them
// (acpi_penalize_sci_irq() and pnpacpi_add_irqresource()).
static uint32_t link_penalty(uint32_t irq) {
    uint32_t penalty = 0;
    uint32_t sci;
    bool active_low;
    bool level;
    if (acpi_irq_sci(&sci, &active_low, &level) && sci == irq) {
        penalty += active_low && level ? PENALTY_PCI_USING : PENALTY_ISA_ALWAYS;
    }
    if (irq < ARRAY_COUNT(isa_penalty)) {
        penalty += isa_penalty[irq];
        if ((acpi_irq_isa_claimed() & ((uint32_t)1 << irq)) != 0) {
            penalty += PENALTY_ISA_USED;
        }
    }
    for (size_t i = 0; i < link_count; i++) {
        const struct link *l = &links[i];
        if (l->active != 0 && l->active == irq) {
            penalty += PENALTY_PCI_USING;
        }
        for (size_t j = 0; j < l->possible_count; j++) {
            if (l->possible[j] == irq) {
                penalty += PENALTY_PCI_POSSIBLE / (uint32_t)l->possible_count;
            }
        }
    }
    return penalty;
}

// A link the firmware left disabled gets the interrupt of those it can take
// that has the least penalty, searched from the last to favour 9 to 11 and
// those above 15, set with _SRS, the interrupt it is at read back from _CRS,
// as Linux 7.3.8's acpi_pci_link_allocate() and acpi_pci_link_set() give it
// one. One with an interrupt keeps it, as the guest never sees the host's
// routing.
static bool link_enable(struct link *l) {
    if (l->possible_count == 0) {
        return false;
    }
    uint32_t irq = l->possible[l->possible_count - 1];
    for (size_t i = l->possible_count; i-- > 0; ) {
        if (link_penalty(irq) > link_penalty(l->possible[i])) {
            irq = l->possible[i];
        }
    }
    if (link_penalty(irq) >= PENALTY_ISA_ALWAYS) {
        return false;
    }

    union {
        uacpi_resource resource;
        uint8_t bytes[sizeof(uacpi_resource) + sizeof(uint32_t)];
    } setting;
    memset(&setting, 0, sizeof(setting));
    uacpi_resource *r = &setting.resource;
    r->type = l->type;
    r->length = sizeof(setting);
    uint8_t sharing = l->triggering == UACPI_TRIGGERING_EDGE ? UACPI_EXCLUSIVE : UACPI_SHARED;
    if (l->type == UACPI_RESOURCE_TYPE_IRQ) {
        r->irq.triggering = l->triggering;
        r->irq.polarity = l->polarity;
        r->irq.sharing = sharing;
        r->irq.num_irqs = 1;
        r->irq.irqs[0] = (uint8_t)irq;
    } else {
        r->extended_irq.direction = UACPI_CONSUMER;
        r->extended_irq.triggering = l->triggering;
        r->extended_irq.polarity = l->polarity;
        r->extended_irq.sharing = sharing;
        r->extended_irq.num_irqs = 1;
        r->extended_irq.irqs[0] = irq;
    }
    uacpi_resources resources = { .length = sizeof(setting), .entries = r };
    uacpi_status status = uacpi_set_resources(l->node, &resources);
    if (status != UACPI_STATUS_OK) {
        acpi_log_failure(l->node, "_SRS", status);
        return false;
    }
    l->active = link_active(l->node);
    const char *path = uacpi_namespace_node_generate_absolute_path(l->node);
    printf("PCI link %s enabled at IRQ %u\n", path != NULL ? path : "?", l->active);
    acpi_path_free(path);
    return l->active != 0;
}

static bool link_interrupt(
    uacpi_namespace_node *link,
    uint32_t index,
    struct acpi_irq_pci_route *route
) {
    if (!links_done) {
        links_find();
    }
    for (size_t i = 0; i < link_count; i++) {
        if (links[i].node == link && links[i].active == 0 && !link_enable(&links[i])) {
            return false;
        }
    }
    uacpi_resources *resources;
    uacpi_status status = uacpi_get_current_resources(link, &resources);
    if (status != UACPI_STATUS_OK) {
        acpi_log_failure(link, "_CRS", status);
        return false;
    }
    struct link_search search = { .index = index, .route = route };
    uacpi_for_each_resource(resources, link_resource, &search);
    uacpi_free_resources(resources);
    return search.found;
}

// ACPI 6.6, 6.2.14: without a Source, the Source Index is the GSI.
static bool entry_resolve(
    const uacpi_pci_routing_table_entry *entry,
    struct acpi_irq_pci_route *route
) {
    if (entry->source == NULL) {
        // As PCI interrupt lines are.
        route_set(route, entry->index, UACPI_TRIGGERING_LEVEL, UACPI_POLARITY_ACTIVE_LOW);
        return true;
    }
    return link_interrupt(entry->source, entry->index, route);
}

static bool route_find(
    struct lookup *l,
    const struct pci_enum_function *f,
    struct acpi_irq_pci_route *route
) {
    const struct pci_enum_function *at = f;
    uint8_t device = f->addr.device;
    uint8_t pin = f->interrupt_pin;
    for (;;) {
        const struct bus_info *bus = bus_get(l, at->addr.segment, at->addr.bus, at->parent);
        const uacpi_pci_routing_table_entry *entry = prt_find(bus->prt, device, pin);
        if (entry != NULL) {
            return entry_resolve(entry, route);
        }
        if (bus->root || at->parent == NULL) {
            return false;
        }
        pin = bridge_pin(device, pin);
        at = at->parent;
        device = at->addr.device;
    }
}

static void format_addr(char *buf, size_t size, struct pci_cfg_addr addr) {
    if (addr.segment != 0) {
        snprintf(
            buf, size, "%04x:%02x:%02x.%x",
            addr.segment, addr.bus, addr.device, addr.function
        );
    } else {
        snprintf(buf, size, "%02x:%02x.%x", addr.bus, addr.device, addr.function);
    }
}

static void routes_find(void) {
    const struct pci_enum_topology *topology = pci_enum_scan();
    if (!namespace_loaded()) {
        printf("No ACPI namespace, so no PCI interrupt routes\n");
        return;
    }

    struct lookup l = {
        .host_bridges = NULL,
        .buses = kmalloc(topology->function_count * sizeof(struct bus_info))
    };
    uacpi_namespace_for_each_child(
        uacpi_namespace_root(), host_bridge_found, NULL, UACPI_OBJECT_DEVICE_BIT,
        UACPI_MAX_DEPTH_ANY, &l
    );

    routes = kmalloc(topology->function_count * sizeof(struct acpi_irq_pci_route));
    for (size_t i = 0; i < topology->function_count; i++) {
        const struct pci_enum_function *f = &topology->functions[i];
        if (f->interrupt_pin < 1 || f->interrupt_pin > PCI_PINS) {
            continue;
        }
        struct acpi_irq_pci_route route = { .addr = f->addr, .pin = f->interrupt_pin };
        char text[ADDR_TEXT_SIZE];
        format_addr(text, sizeof(text), f->addr);
        char pin = (char)('A' + f->interrupt_pin - 1);
        if (route_find(&l, f, &route)) {
            routes[route_count++] = route;
            printf(
                "PCI %s INT%c# is GSI %u, %s, active %s\n",
                text, pin, route.gsi, route.level ? "level" : "edge",
                route.active_low ? "low" : "high"
            );
        } else {
            printf("PCI %s INT%c# has no route\n", text, pin);
        }
    }

    for (size_t i = 0; i < l.bus_count; i++) {
        uacpi_free_pci_routing_table(l.buses[i].prt);
    }
    kfree(l.buses);
    kfree(l.host_bridges);
}

const struct acpi_irq_pci_route *acpi_irq_pci_routes(size_t *count) {
    if (!routes_done) {
        routes_done = true;
        routes_find();
    }
    *count = route_count;
    return routes;
}

static uacpi_iteration_decision claim_resource(void *user, uacpi_resource *resource) {
    uint16_t *claimed = user;
    if (resource->type == UACPI_RESOURCE_TYPE_IRQ) {
        for (size_t i = 0; i < resource->irq.num_irqs; i++) {
            if (resource->irq.irqs[i] < ISA_IRQS) {
                *claimed |= (uint16_t)((uint32_t)1 << resource->irq.irqs[i]);
            }
        }
    } else if (resource->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
        for (size_t i = 0; i < resource->extended_irq.num_irqs; i++) {
            if (resource->extended_irq.irqs[i] < ISA_IRQS) {
                *claimed |= (uint16_t)((uint32_t)1 << resource->extended_irq.irqs[i]);
            }
        }
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static uacpi_iteration_decision claim_device(
    void *user,
    uacpi_namespace_node *node,
    uacpi_u32 depth
) {
    (void)depth;
    if (uacpi_device_matches_pnp_id(node, acpi_link_ids)) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    uacpi_u32 sta;
    uacpi_status status = uacpi_eval_sta(node, &sta);
    if (status != UACPI_STATUS_OK) {
        acpi_log_failure(node, "_STA", status);
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    uacpi_u32 wanted = ACPI_STA_RESULT_DEVICE_PRESENT | ACPI_STA_RESULT_DEVICE_ENABLED;
    if ((sta & wanted) != wanted) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }

    uacpi_resources *resources;
    status = uacpi_get_current_resources(node, &resources);
    if (status != UACPI_STATUS_OK) {
        if (status != UACPI_STATUS_NOT_FOUND) {
            acpi_log_failure(node, "_CRS", status);
        }
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    uacpi_for_each_resource(resources, claim_resource, user);
    uacpi_free_resources(resources);
    return UACPI_ITERATION_DECISION_CONTINUE;
}

uint16_t acpi_irq_isa_claimed(void) {
    if (isa_claimed_done) {
        return isa_claimed;
    }
    isa_claimed_done = true;
    if (!namespace_loaded()) {
        printf("No ACPI namespace, so no ISA IRQs known to be in use\n");
        return isa_claimed;
    }
    uacpi_namespace_for_each_child(
        uacpi_namespace_root(), claim_device, NULL, UACPI_OBJECT_DEVICE_BIT, UACPI_MAX_DEPTH_ANY,
        &isa_claimed
    );

    char text[ISA_IRQS * 4 + 1];
    size_t length = 0;
    for (size_t irq = 0; irq < ISA_IRQS; irq++) {
        if ((isa_claimed & ((uint32_t)1 << irq)) != 0) {
            int n = snprintf(
                text + length, sizeof(text) - length, "%s%zu",
                length == 0 ? "" : ", ", irq
            );
            length += (size_t)n;
        }
    }
    if (length == 0) {
        printf("ACPI devices use no ISA IRQs\n");
    } else {
        printf("ACPI devices use ISA IRQs %s\n", text);
    }
    return isa_claimed;
}

// One of the PNP0xxx IDs of the legacy PC's devices and interrupt links, HID
// over I2C's aside.
static bool legacy_id(const uacpi_id_string *id) {
    static const char hid_over_i2c[] = "PNP0C50";
    if (id->size < 5 || memcmp(id->value, "PNP0", 4) != 0) {
        return false;
    }
    return id->size != sizeof(hid_over_i2c)
        || memcmp(id->value, hid_over_i2c, sizeof(hid_over_i2c)) != 0;
}

static bool legacy_device(uacpi_namespace_node *node) {
    bool legacy = false;
    uacpi_id_string *hid;
    if (uacpi_eval_hid(node, &hid) == UACPI_STATUS_OK) {
        legacy = legacy_id(hid);
        uacpi_free_id_string(hid);
    }
    uacpi_pnp_id_list *cids;
    if (!legacy && uacpi_eval_cid(node, &cids) == UACPI_STATUS_OK) {
        for (size_t i = 0; i < cids->num_ids && !legacy; i++) {
            legacy = legacy_id(&cids->ids[i]);
        }
        uacpi_free_pnp_id_list(cids);
    }
    return legacy;
}

static void device_line_add(
    uacpi_namespace_node *node,
    uint32_t line,
    bool gsi,
    uacpi_u8 triggering,
    uacpi_u8 polarity
) {
    device_lines = heap_grow(
        device_lines, device_line_count, &device_line_capacity,
        sizeof(struct acpi_irq_device_line), 8
    );
    device_lines[device_line_count++] = (struct acpi_irq_device_line){
        node, line, gsi, triggering == UACPI_TRIGGERING_LEVEL,
        polarity == UACPI_POLARITY_ACTIVE_LOW
    };
}

// Those an Extended Interrupt descriptor names for another interrupt
// controller than the APIC are left out.
static uacpi_iteration_decision line_resource(void *user, uacpi_resource *resource) {
    uacpi_namespace_node *node = user;
    if (resource->type == UACPI_RESOURCE_TYPE_IRQ) {
        const uacpi_resource_irq *irq = &resource->irq;
        for (size_t i = 0; i < irq->num_irqs; i++) {
            device_line_add(node, irq->irqs[i], false, irq->triggering, irq->polarity);
        }
    } else if (resource->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ
            && resource->extended_irq.direction == UACPI_CONSUMER
            && resource->extended_irq.source.length == 0) {
        const uacpi_resource_extended_irq *irq = &resource->extended_irq;
        for (size_t i = 0; i < irq->num_irqs; i++) {
            device_line_add(node, irq->irqs[i], true, irq->triggering, irq->polarity);
        }
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static uacpi_iteration_decision line_device(
    void *user,
    uacpi_namespace_node *node,
    uacpi_u32 depth
) {
    (void)user;
    (void)depth;
    uacpi_u32 sta;
    uacpi_u32 wanted = ACPI_STA_RESULT_DEVICE_PRESENT | ACPI_STA_RESULT_DEVICE_ENABLED;
    if (uacpi_eval_sta(node, &sta) != UACPI_STATUS_OK || (sta & wanted) != wanted
     || legacy_device(node)) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    uacpi_resources *resources;
    if (uacpi_get_current_resources(node, &resources) != UACPI_STATUS_OK) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    uacpi_for_each_resource(resources, line_resource, node);
    uacpi_free_resources(resources);
    return UACPI_ITERATION_DECISION_CONTINUE;
}

const struct acpi_irq_device_line *acpi_irq_device_lines(size_t *count) {
    if (!device_lines_done && namespace_loaded()) {
        device_lines_done = true;
        acpi_lock();
        uacpi_namespace_for_each_child(
            uacpi_namespace_root(), line_device, NULL, UACPI_OBJECT_DEVICE_BIT,
            UACPI_MAX_DEPTH_ANY, NULL
        );
        acpi_unlock();
    }
    *count = device_line_count;
    return device_lines;
}

bool acpi_irq_sci(uint32_t *irq, bool *active_low, bool *level) {
    // A hardware-reduced machine's FADT gives no SCI (ACPI 6.6, 5.2.9).
    struct acpi_fadt *fadt;
    if (!acpi_tables_ready() || uacpi_table_fadt(&fadt) != UACPI_STATUS_OK
     || (fadt->flags & ACPI_HW_REDUCED_ACPI) != 0) {
        return false;
    }
    *irq = fadt->sci_int;

    uint16_t flags = 0;
    struct uacpi_table table;
    if (uacpi_table_find_by_signature(ACPI_MADT_SIGNATURE, &table) == UACPI_STATUS_OK) {
        const uint8_t *madt = table.ptr;
        size_t length = table.hdr->length;
        size_t offset = sizeof(struct acpi_madt);
        const struct acpi_entry_hdr *hdr;
        while ((hdr = acpi_madt_next(madt, length, &offset)) != NULL) {
            if (hdr->type == ACPI_MADT_ENTRY_TYPE_INTERRUPT_SOURCE_OVERRIDE
             && hdr->length >= sizeof(struct acpi_madt_interrupt_source_override)) {
                struct acpi_madt_interrupt_source_override iso;
                memcpy(&iso, hdr, sizeof(struct acpi_madt_interrupt_source_override));
                if (iso.bus == 0 && iso.source == *irq) {
                    flags = iso.flags;
                }
            }
        }
        uacpi_table_unref(&table);
    }
    // The SCI is active low and level-triggered where no override says
    // otherwise, conforming to ACPI (ACPI 6.6, 5.2.9 and 5.2.12.5), and a
    // reserved value means so too, as Linux 7.3.8's acpi_sci_ioapic_setup(),
    // irq_active_low(), and irq_is_level() take them.
    *active_low = (flags & ACPI_MADT_POLARITY_MASK) != ACPI_MADT_POLARITY_ACTIVE_HIGH;
    *level = (flags & ACPI_MADT_TRIGGERING_MASK) != ACPI_MADT_TRIGGERING_EDGE;
    return true;
}
