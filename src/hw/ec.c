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
#include <uacpi/event.h>
#include <uacpi/internal/context.h>
#include <uacpi/internal/mutex.h>
#include <uacpi/internal/namespace.h>
#include <uacpi/internal/types.h>
#include <uacpi/kernel_api.h>
#include <uacpi/namespace.h>
#include <uacpi/opregion.h>
#include <uacpi/platform/types.h>
#include <uacpi/resources.h>
#include <uacpi/status.h>
#include <uacpi/tables.h>
#include <uacpi/types.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <hw/ec.h>
#include <hw/acpi.h>
#include <hw/pci_cfg.h>
#include <hw/pci_regs.h>
#include <lib/log.h>
#include <lib/time.h>
#include <lib/util.h>
#include <sys/x86.h>

// EC_SC status bits and commands, ACPI 6.6, 12.2.1 and 12.3.
#define EC_OBF 0x01
#define EC_IBF 0x02
#define EC_SCI_EVT 0x20
#define EC_RD 0x80
#define EC_WR 0x81
#define EC_QR 0x84

// As long as the slowest controllers take to answer a byte.
#define EC_TIMEOUT_NS ((uint64_t)500000000)
// Queries in a row before the SCI_EVT flag counts as stuck.
#define EC_QUERY_LIMIT 64

// Milliseconds, as Linux 7.3.8's EC driver waits for the Global Lock (ec.c,
// ACPI_EC_UDELAY_GLK), and forever for the controller's own lock.
#define EC_GLOBAL_LOCK_TIMEOUT 1000
#define EC_LOCK_FOREVER 0xffff

#define EC_HID "PNP0C09"

// The Device/Port Types of the PCI Express Capabilities register, as Linux
// 7.3.8 names them (include/uapi/linux/pci_regs.h).
#define PCI_EXP_TYPE_ROOT_PORT 0x4
#define PCI_EXP_TYPE_UPSTREAM 0x5
#define PCI_EXP_TYPE_DOWNSTREAM 0x6
#define PCI_EXP_TYPE_PCIE_BRIDGE 0x8
#define PCI_EXP_TYPE_NONE (-1)

// How Linux 7.3.8 ranks device objects of the same _ADR, -1 for one it passes
// over (drivers/acpi/glue.c, find_child_checks()).
#define CHILD_PASSED (-1)
#define CHILD_MIN 1
#define CHILD_MID 2
#define CHILD_MAX 3

static struct {
    uacpi_namespace_node *node;
    uint16_t data;
    uint16_t command;
    bool global_lock;
    unsigned int ports;
    uacpi_handle query_work;
    // One transaction with the controller at a time.
    uacpi_handle lock;
    // A work item must not be scheduled again before its handler runs.
    bool query_pending;
    // The handler on the namespace's root, from before it was loaded.
    bool early;
} ec;

static bool wait_status(uint8_t mask, uint8_t value) {
    uintptr_t start = time_ns();
    while ((inb(ec.command) & mask) != value) {
        if (time_ns() - start > EC_TIMEOUT_NS) {
            return false;
        }
        cpu_relax();
    }
    return true;
}

static bool send_command(uint8_t command) {
    if (!wait_status(EC_IBF, 0)) {
        return false;
    }
    outb(ec.command, command);
    return true;
}

static bool send_data(uint8_t value) {
    if (!wait_status(EC_IBF, 0)) {
        return false;
    }
    outb(ec.data, value);
    return true;
}

static bool receive_data(uint8_t *value) {
    if (!wait_status(EC_OBF, EC_OBF)) {
        return false;
    }
    *value = inb(ec.data);
    return true;
}

static bool ec_read(uint8_t address, uint8_t *value) {
    return send_command(EC_RD) && send_data(address) && receive_data(value);
}

static bool ec_write(uint8_t address, uint8_t value) {
    return send_command(EC_WR) && send_data(address) && send_data(value) && wait_status(EC_IBF, 0);
}

// One transaction with the controller at a time, and the Global Lock with it
// where the EC's _GLK asks for it, as firmware outside the OS uses the
// controller too (ACPI 6.6, 6.5.7 and 12.7), taken as Linux 7.3.8's
// acpi_ec_transaction() and acpi_ec_space_handler() take them: but where this
// thread holds the Global Lock already, as AML accessing a field whose
// LockRule is Lock does, which uacpi_acquire_global_lock() would wait on
// itself for: uACPI's internal headers give its mutex and owner. Whether it
// took the Global Lock goes in *global.
static bool ec_lock(uint32_t *seq, bool *global) {
    uacpi_kernel_wait_for_semaphore(ec.lock, EC_LOCK_FOREVER);
    uacpi_mutex *mutex = g_uacpi_rt_ctx.global_lock_mutex;
    *global = ec.global_lock && mutex != NULL && !uacpi_this_thread_owns_aml_mutex(mutex);
    if (*global && uacpi_acquire_global_lock(EC_GLOBAL_LOCK_TIMEOUT, seq) != UACPI_STATUS_OK) {
        uacpi_kernel_signal_semaphore(ec.lock);
        printf(
            "Embedded controller: the global lock stayed taken for %u ms\n",
            EC_GLOBAL_LOCK_TIMEOUT
        );
        return false;
    }
    return true;
}

static void ec_unlock(uint32_t seq, bool global) {
    if (global) {
        uacpi_release_global_lock(seq);
    }
    uacpi_kernel_signal_semaphore(ec.lock);
}

static uacpi_status region_handler(uacpi_region_op op, uacpi_handle op_data) {
    switch (op) {
        case UACPI_REGION_OP_ATTACH:
        case UACPI_REGION_OP_DETACH: {
            return UACPI_STATUS_OK;
        }
        case UACPI_REGION_OP_READ:
        case UACPI_REGION_OP_WRITE: {
            uacpi_region_rw_data *rw = op_data;
            // No controller found yet.
            if (ec.command == 0) {
                return UACPI_STATUS_NO_HANDLER;
            }
            if (rw->offset + rw->byte_width > 0x100) {
                return UACPI_STATUS_INVALID_ARGUMENT;
            }
            uint32_t seq = 0;
            bool global;
            if (!ec_lock(&seq, &global)) {
                return UACPI_STATUS_HARDWARE_TIMEOUT;
            }
            uint64_t value = op == UACPI_REGION_OP_READ ? 0 : rw->value;
            bool ok = true;
            for (size_t i = 0; i < rw->byte_width && ok; i++) {
                uint8_t address = (uint8_t)(rw->offset + i);
                uint8_t byte = (uint8_t)(value >> (8 * i));
                ok = op == UACPI_REGION_OP_READ
                   ? ec_read(address, &byte)
                   : ec_write(address, byte);
                if (!ok) {
                    printf("Embedded controller timed out at %#x\n", address);
                }
                value |= (uint64_t)byte << (8 * i);
            }
            ec_unlock(seq, global);
            if (!ok) {
                return UACPI_STATUS_HARDWARE_TIMEOUT;
            }
            if (op == UACPI_REGION_OP_READ) {
                rw->value = value;
            }
            return UACPI_STATUS_OK;
        }
        default: {
            return UACPI_STATUS_INVALID_ARGUMENT;
        }
    }
}

static bool query(uint8_t *value) {
    uint32_t seq = 0;
    bool global;
    if (!ec_lock(&seq, &global)) {
        return false;
    }
    bool ok = send_command(EC_QR) && receive_data(value);
    ec_unlock(seq, global);
    return ok;
}

// Runs the _Qxx method of each event the EC has pending, 0 meaning none.
static void query_work(uacpi_handle ctx) {
    (void)ctx;
    ec.query_pending = false;
    for (size_t i = 0; i < EC_QUERY_LIMIT; i++) {
        if ((inb(ec.command) & EC_SCI_EVT) == 0) {
            return;
        }
        uint8_t q;
        if (!query(&q) || q == 0) {
            return;
        }
        static const char hex[] = "0123456789ABCDEF";
        char method[] = { '_', 'Q', hex[q >> 4], hex[q & 0xf], '\0' };
        uacpi_status status = uacpi_execute(ec.node, method, NULL);
        if (status != UACPI_STATUS_OK) {
            printf(
                "Embedded controller event %#x: %s %s\n",
                q, method, uacpi_status_to_string(status)
            );
        }
    }
    printf("Embedded controller events keep coming, %u in a row\n", EC_QUERY_LIMIT);
}

// The EC's GPE is edge-triggered, ACPI 6.6, 12.6.
static uacpi_interrupt_ret gpe_handler(
    uacpi_handle ctx,
    uacpi_namespace_node *gpe_device,
    uacpi_u16 idx
) {
    (void)ctx;
    (void)gpe_device;
    (void)idx;
    if (!ec.query_pending) {
        ec.query_pending = true;
        uacpi_kernel_schedule_work(UACPI_WORK_GPE_EXECUTION, ec.query_work, query_work, NULL);
    }
    return UACPI_INTERRUPT_HANDLED | UACPI_GPE_REENABLE;
}

// The first port is the data register, the second the command and status
// register, ACPI 6.6, Table 12.19.
static uacpi_iteration_decision port_found(void *user, uacpi_resource *r) {
    (void)user;
    uint16_t port;
    if (r->type == UACPI_RESOURCE_TYPE_IO) {
        port = r->io.minimum;
    } else if (r->type == UACPI_RESOURCE_TYPE_FIXED_IO) {
        port = r->fixed_io.address;
    } else {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    if (ec.ports == 0) {
        ec.data = port;
    } else {
        ec.command = port;
    }
    ec.ports++;
    return ec.ports == 2 ? UACPI_ITERATION_DECISION_BREAK : UACPI_ITERATION_DECISION_CONTINUE;
}

static uacpi_iteration_decision device_found(
    void *user,
    uacpi_namespace_node *node,
    uacpi_u32 depth
) {
    (void)user;
    (void)depth;
    uacpi_u32 sta;
    if (uacpi_eval_sta(node, &sta) == UACPI_STATUS_OK
     && (sta & ACPI_STA_RESULT_DEVICE_PRESENT) == 0) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    ec.ports = 0;
    uacpi_for_each_device_resource(node, "_CRS", port_found, NULL);
    if (ec.ports < 2) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    ec.node = node;
    return UACPI_ITERATION_DECISION_BREAK;
}

// Without such a device, the ECDT can still name one.
static bool ecdt_find(void) {
    uacpi_table table;
    if (uacpi_table_find_by_signature(ACPI_ECDT_SIGNATURE, &table) != UACPI_STATUS_OK) {
        return false;
    }
    const struct acpi_ecdt *ecdt = table.ptr;
    bool found = false;
    if (ecdt->hdr.length > sizeof(struct acpi_ecdt)
     && ecdt->ec_control.address_space_id == UACPI_ADDRESS_SPACE_SYSTEM_IO
     && ecdt->ec_data.address_space_id == UACPI_ADDRESS_SPACE_SYSTEM_IO
     && uacpi_namespace_node_find(NULL, ecdt->ec_id, &ec.node) == UACPI_STATUS_OK) {
        ec.command = (uint16_t)ecdt->ec_control.address;
        ec.data = (uint16_t)ecdt->ec_data.address;
        found = true;
    }
    uacpi_table_unref(&table);
    return found;
}

// _GPE is an index into the FADT's GPE blocks, or a GPE block device and an
// index into it.
static bool gpe_find(uacpi_namespace_node **device, uacpi_u16 *idx) {
    uacpi_object *obj;
    if (uacpi_eval(ec.node, "_GPE", NULL, &obj) != UACPI_STATUS_OK) {
        return false;
    }
    bool found = false;
    uint64_t value;
    uacpi_object_array package;
    *device = NULL;
    if (uacpi_object_get_integer(obj, &value) == UACPI_STATUS_OK) {
        *idx = (uacpi_u16)value;
        found = true;
    } else if (uacpi_object_get_package(obj, &package) == UACPI_STATUS_OK && package.count == 2) {
        uacpi_namespace_node *node;
        bool resolved = uacpi_object_resolve_as_aml_namepath(package.objects[0], ec.node, &node)
                         == UACPI_STATUS_OK
                     && uacpi_object_get_integer(package.objects[1], &value) == UACPI_STATUS_OK;
        if (resolved) {
            *device = node;
            *idx = (uacpi_u16)value;
            found = true;
        }
    }
    uacpi_object_unref(obj);
    return found;
}

// A PCI function that a device object is the companion of, and its PCI Express
// Device/Port Type, PCI_EXP_TYPE_NONE where it has none.
struct pci_node {
    struct pci_cfg_addr addr;
    int type;
};

static bool has_object(uacpi_namespace_node *scope, const char *name) {
    uacpi_namespace_node *node;
    return uacpi_namespace_node_find(scope, name, &node) == UACPI_STATUS_OK;
}

static bool has_hid(uacpi_namespace_node *node) {
    uacpi_id_string *hid;
    if (uacpi_eval_hid(node, &hid) != UACPI_STATUS_OK) {
        return false;
    }
    uacpi_free_id_string(hid);
    return true;
}

// The children that Linux 7.3.8 makes devices of (drivers/acpi/scan.c,
// acpi_bus_check_add()).
static bool has_children(uacpi_namespace_node *node) {
    uacpi_namespace_node *child = NULL;
    uacpi_object_type_bits types = UACPI_OBJECT_DEVICE_BIT | UACPI_OBJECT_PROCESSOR_BIT
                                 | UACPI_OBJECT_THERMAL_ZONE_BIT | UACPI_OBJECT_POWER_RESOURCE_BIT;
    return uacpi_namespace_node_next_typed(node, &child, types) == UACPI_STATUS_OK;
}

// A display adapter's object, which Linux 7.3.8 prefers among those without
// _STA (drivers/acpi/scan.c, acpi_is_video_device()).
static bool video_device(uacpi_namespace_node *node) {
    return has_object(node, "_DOD") || has_object(node, "_DOS") || has_object(node, "_ROM")
        || (has_object(node, "_VPO") && has_object(node, "_GPD") && has_object(node, "_SPD"));
}

static int child_score(uacpi_namespace_node *node, bool bridge) {
    if (bridge && !has_children(node)) {
        return CHILD_PASSED;
    }
    if (!has_object(node, "_STA")) {
        return video_device(node) ? CHILD_MID : CHILD_MIN;
    }
    uacpi_u32 sta;
    uacpi_u32 there = ACPI_STA_RESULT_DEVICE_PRESENT | ACPI_STA_RESULT_DEVICE_FUNCTIONING;
    if (uacpi_eval_sta(node, &sta) != UACPI_STATUS_OK || (sta & there) == 0) {
        return CHILD_PASSED;
    }
    return has_hid(node) ? CHILD_MIN : CHILD_MAX;
}

// The child of the scope with the address that Linux 7.3.8 binds to a PCI
// function: the first, or where several have it, the first of the best rank
// (drivers/acpi/glue.c, acpi_find_child_device()).
static uacpi_namespace_node *child_at(uacpi_namespace_node *scope, uint64_t adr, bool bridge) {
    uacpi_namespace_node *best = NULL;
    int best_score = 0;
    uacpi_namespace_node *child = NULL;
    while (uacpi_namespace_node_next_typed(scope, &child, UACPI_OBJECT_DEVICE_BIT)
        == UACPI_STATUS_OK) {
        uint64_t value;
        if (uacpi_eval_simple_integer(child, "_ADR", &value) != UACPI_STATUS_OK || value != adr) {
            continue;
        }
        if (best == NULL) {
            best = child;
            continue;
        }
        if (best_score == 0) {
            best_score = child_score(best, bridge);
            if (best_score == CHILD_MAX) {
                break;
            }
        }
        int score = child_score(child, bridge);
        if (score > best_score) {
            best = child;
            best_score = score;
            if (score == CHILD_MAX) {
                break;
            }
        }
    }
    return best;
}

// The function's PCI Express Device/Port Type, which Linux 7.3.8 corrects
// where a port says it is of the kind of the port above it, whose type that is
// (drivers/pci/probe.c, set_pcie_port_type()).
static int pcie_type(struct pci_cfg_addr addr, int above) {
    if ((pci_cfg_read(addr, PCI_STATUS, 2) & PCI_STATUS_CAP_LIST) == 0) {
        return PCI_EXP_TYPE_NONE;
    }
    uint32_t offset = pci_cfg_read(addr, PCI_CAPABILITY_LIST, 1) & 0xfc;
    for (size_t i = 0; i < PCI_FIND_CAP_TTL && offset >= PCI_STD_HEADER_SIZEOF; i++) {
        uint32_t entry = pci_cfg_read(addr, offset, 2);
        if ((entry & 0xff) == PCI_CAP_ID_EXP) {
            int type = (int)((pci_cfg_read(addr, offset + PCI_EXP_FLAGS, 2) >> 4) & 0xf);
            bool above_downstream = above == PCI_EXP_TYPE_ROOT_PORT
                                 || above == PCI_EXP_TYPE_DOWNSTREAM
                                 || above == PCI_EXP_TYPE_PCIE_BRIDGE;
            if (type == PCI_EXP_TYPE_DOWNSTREAM && above_downstream) {
                return PCI_EXP_TYPE_UPSTREAM;
            }
            if (type == PCI_EXP_TYPE_UPSTREAM && above == PCI_EXP_TYPE_UPSTREAM) {
                return PCI_EXP_TYPE_DOWNSTREAM;
            }
            return type;
        }
        offset = (entry >> 8) & 0xfc;
    }
    return PCI_EXP_TYPE_NONE;
}

// Whether Linux 7.3.8's scan finds the function: one there, but for the first
// only where the first says it has more, ARI's functions left out
// (drivers/pci/probe.c, pci_scan_slot()).
static bool function_scanned(struct pci_cfg_addr addr) {
    if ((pci_cfg_read(addr, PCI_VENDOR_ID, 2) & 0xffff) == 0xffff) {
        return false;
    }
    if (addr.function == 0) {
        return true;
    }
    struct pci_cfg_addr first = addr;
    first.function = 0;
    return (pci_cfg_read(first, PCI_VENDOR_ID, 2) & 0xffff) != 0xffff
        && (pci_cfg_read(first, PCI_HEADER_TYPE, 1) & PCI_HEADER_TYPE_MFD) != 0;
}

// Whether the device object is the companion of a PCI function, as Linux 7.3.8
// binds them as it scans: a function that function_scanned() finds, below a
// PCI Express downstream port only device 0's (drivers/pci/probe.c,
// only_one_child()), and the object the child of its bus's object that
// child_at() gives, but a host bridge's child with a _HID at address 0
// (drivers/pci/pci-acpi.c, acpi_pci_find_companion()).
static bool pci_companion(uacpi_namespace_node *node, struct pci_node *found) {
    uacpi_namespace_node *parent = uacpi_namespace_node_parent(node);
    uint64_t adr;
    if (parent == NULL || uacpi_eval_simple_integer(node, "_ADR", &adr) != UACPI_STATUS_OK
     || (adr >> 16) > 31 || (adr & 0xffff) > 7) {
        return false;
    }
    struct pci_node above = { .type = PCI_EXP_TYPE_NONE };
    uint64_t segment;
    uint64_t bus;
    bool root = uacpi_device_matches_pnp_id(parent, acpi_host_bridge_ids);
    if (root) {
        uacpi_u32 sta;
        uacpi_u32 there = ACPI_STA_RESULT_DEVICE_PRESENT | ACPI_STA_RESULT_DEVICE_FUNCTIONING;
        if ((uacpi_eval_sta(parent, &sta) == UACPI_STATUS_OK && (sta & there) == 0)
         || !acpi_eval_optional(parent, "_SEG", &segment, NULL)
         || !acpi_host_bridge_bus(parent, &bus, NULL)) {
            return false;
        }
    } else {
        if (!pci_companion(parent, &above)) {
            return false;
        }
        uint32_t header = pci_cfg_read(above.addr, PCI_HEADER_TYPE, 1) & PCI_HEADER_TYPE_MASK;
        if (header != PCI_HEADER_TYPE_BRIDGE && header != PCI_HEADER_TYPE_CARDBUS) {
            return false;
        }
        segment = above.addr.segment;
        bus = pci_cfg_read(above.addr, PCI_SECONDARY_BUS, 1);
        bool downstream = above.type == PCI_EXP_TYPE_ROOT_PORT
                       || above.type == PCI_EXP_TYPE_DOWNSTREAM
                       || above.type == PCI_EXP_TYPE_PCIE_BRIDGE;
        if (downstream && (adr >> 16) != 0) {
            return false;
        }
    }
    struct pci_cfg_addr addr = {
        (uint16_t)segment, (uint8_t)bus, (uint8_t)(adr >> 16), (uint8_t)adr
    };
    if (!function_scanned(addr)) {
        return false;
    }
    uint32_t header = pci_cfg_read(addr, PCI_HEADER_TYPE, 1) & PCI_HEADER_TYPE_MASK;
    bool bridge = header == PCI_HEADER_TYPE_BRIDGE || header == PCI_HEADER_TYPE_CARDBUS;
    if (child_at(parent, adr, bridge) != node || (root && adr == 0 && has_hid(node))) {
        return false;
    }
    *found = (struct pci_node){ addr, pcie_type(addr, root ? PCI_EXP_TYPE_NONE : above.type) };
    return true;
}

// Linux 7.3.8's EC driver runs the _REG methods of the regions that its
// handler at the namespace's root covers in two steps: those in the EC's own
// scope, at any depth, with its orphan _REG, then, for each device that its
// _STA says present or functional, or that is a PCI function's companion,
// those directly in its scope, with its orphan _REG, an absent device's whole
// scope left alone (drivers/acpi/ec.c, ec_install_handlers() and
// acpi_ec_register_opregions(); drivers/acpi/scan.c, acpi_bus_attach()). uACPI
// runs all of them at once, and has no public call for one scope to a depth,
// so this reads its internal region state, as its do_run_reg() does.
struct reg_walk {
    size_t ran;
    size_t absent;
};

// _REG(EmbeddedControl, 1) of the scope: false where it has no such method.
static bool reg_run(uacpi_namespace_node *scope) {
    uacpi_namespace_node *reg;
    uacpi_object_type type;
    if (uacpi_namespace_node_find(scope, "_REG", &reg) != UACPI_STATUS_OK
     || uacpi_namespace_node_type(reg, &type) != UACPI_STATUS_OK
     || type != UACPI_OBJECT_METHOD) {
        return false;
    }
    uacpi_object *args[] = {
        uacpi_object_create_integer(UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER),
        uacpi_object_create_integer(ACPI_REG_CONNECT)
    };
    if (args[0] != NULL && args[1] != NULL) {
        uacpi_object_array array = { args, ARRAY_COUNT(args) };
        uacpi_status status = uacpi_execute(scope, "_REG", &array);
        if (status != UACPI_STATUS_OK) {
            const char *path = acpi_path(scope);
            printf("Embedded controller: %s._REG: %s\n", path, uacpi_status_to_string(status));
            acpi_path_free(path);
        }
    }
    for (size_t i = 0; i < ARRAY_COUNT(args); i++) {
        uacpi_object_unref(args[i]);
    }
    return true;
}

// An EmbeddedControl region whose handler is in and whose _REG has not run,
// kept alive while it runs, as _REG may take it away.
static uacpi_iteration_decision region_reg(
    void *user,
    uacpi_namespace_node *node,
    uacpi_u32 depth
) {
    (void)depth;
    struct reg_walk *walk = user;
    uacpi_object *object = uacpi_namespace_node_get_object(node);
    uacpi_operation_region *region = object != NULL ? object->op_region : NULL;
    uint8_t skip = UACPI_OP_REGION_STATE_REG_EXECUTED | UACPI_OP_REGION_STATE_DISCONNECTING;
    if (region == NULL || region->space != UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER
     || (region->state_flags & skip) != 0 || region->handler == NULL) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    uacpi_object_ref(object);
    if (reg_run(uacpi_namespace_node_parent(node))) {
        region->state_flags |= UACPI_OP_REGION_STATE_REG_EXECUTED;
        walk->ran++;
    }
    uacpi_object_unref(object);
    return UACPI_ITERATION_DECISION_CONTINUE;
}

// The regions of the scope to depth, then its _REG where none of its own
// regions is the EC's, which firmware may still wait on.
static void scope_reg(uacpi_namespace_node *scope, uacpi_u32 depth, struct reg_walk *walk) {
    uacpi_namespace_for_each_child(
        scope, region_reg, NULL, UACPI_OBJECT_OPERATION_REGION_BIT, depth, walk
    );
    uacpi_namespace_node *child = NULL;
    while (uacpi_namespace_node_next_typed(scope, &child, UACPI_OBJECT_OPERATION_REGION_BIT)
        == UACPI_STATUS_OK) {
        uacpi_object *object = uacpi_namespace_node_get_object(child);
        uacpi_operation_region *region = object != NULL ? object->op_region : NULL;
        if (region != NULL && region->space == UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER) {
            return;
        }
    }
    walk->ran += reg_run(scope);
}

static uacpi_iteration_decision device_reg(
    void *user,
    uacpi_namespace_node *node,
    uacpi_u32 depth
) {
    (void)depth;
    struct reg_walk *walk = user;
    uacpi_u32 status;
    uacpi_u32 there = ACPI_STA_RESULT_DEVICE_PRESENT | ACPI_STA_RESULT_DEVICE_FUNCTIONING;
    struct pci_node function;
    if (uacpi_eval_sta(node, &status) == UACPI_STATUS_OK && (status & there) == 0
     && !pci_companion(node, &function)) {
        walk->absent++;
        return UACPI_ITERATION_DECISION_NEXT_PEER;
    }
    if (node != ec.node) {
        scope_reg(node, 1, walk);
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static void reg_all(void) {
    struct reg_walk walk = { 0 };
    scope_reg(ec.node, UACPI_MAX_DEPTH_ANY, &walk);
    scope_reg(uacpi_namespace_root(), 1, &walk);
    uacpi_object_type_bits devices = UACPI_OBJECT_DEVICE_BIT | UACPI_OBJECT_PROCESSOR_BIT
                                   | UACPI_OBJECT_THERMAL_ZONE_BIT;
    uacpi_namespace_for_each_child(
        uacpi_namespace_root(), device_reg, NULL, devices, UACPI_MAX_DEPTH_ANY, &walk
    );
    printf(
        "Embedded controller: %zu _REG methods run, the scopes of %zu absent devices left alone\n",
        walk.ran, walk.absent
    );
}

void ec_early_init(void) {
    ec.lock = uacpi_kernel_create_semaphore(1);
    uacpi_table table;
    if (uacpi_table_find_by_signature(ACPI_ECDT_SIGNATURE, &table) == UACPI_STATUS_OK) {
        const struct acpi_ecdt *ecdt = table.ptr;
        if (ecdt->hdr.length > sizeof(struct acpi_ecdt)
         && ecdt->ec_control.address_space_id == UACPI_ADDRESS_SPACE_SYSTEM_IO
         && ecdt->ec_data.address_space_id == UACPI_ADDRESS_SPACE_SYSTEM_IO) {
            ec.command = (uint16_t)ecdt->ec_control.address;
            ec.data = (uint16_t)ecdt->ec_data.address;
        }
        uacpi_table_unref(&table);
    }
    // Before the namespace is loaded, uACPI runs no _REG for the handler.
    uacpi_status status = uacpi_install_address_space_handler(
        uacpi_namespace_root(), UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER, region_handler, NULL
    );
    ec.early = status == UACPI_STATUS_OK;
}

void ec_find(void) {
    uacpi_find_devices(EC_HID, device_found, NULL);
    if (ec.node == NULL) {
        ecdt_find();
    }
}

void ec_init(void) {
    if (ec.node == NULL) {
        return;
    }
    if (ec.lock == NULL) {
        ec.lock = uacpi_kernel_create_semaphore(1);
    }

    uint64_t glk;
    ec.global_lock = uacpi_eval_simple_integer(ec.node, "_GLK", &glk) == UACPI_STATUS_OK
                  && glk != 0;
    const char *path = acpi_path(ec.node);
    printf(
        "Embedded controller %s, data port %#x, command port %#x%s\n",
        path, ec.data, ec.command, ec.global_lock ? ", global lock" : ""
    );
    acpi_path_free(path);

    // Either way, _REG runs now.
    uacpi_status status = UACPI_STATUS_OK;
    if (ec.early) {
        reg_all();
    } else {
        status = uacpi_install_address_space_handler(
            ec.node, UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER, region_handler, NULL
        );
    }
    if (status != UACPI_STATUS_OK) {
        printf(
            "Cannot handle the embedded controller's space: %s\n",
            uacpi_status_to_string(status)
        );
    }

    uacpi_namespace_node *gpe_device;
    uacpi_u16 idx;
    if (!gpe_find(&gpe_device, &idx)) {
        printf("The embedded controller has no usable _GPE\n");
        return;
    }
    ec.query_work = uacpi_kernel_create_work_item();
    status = uacpi_install_gpe_handler(
        gpe_device, idx, UACPI_GPE_TRIGGERING_EDGE, gpe_handler, NULL
    );
    if (status != UACPI_STATUS_OK) {
        printf(
            "Cannot handle the embedded controller's GPE %#x: %s\n",
            idx, uacpi_status_to_string(status)
        );
        return;
    }
    // Events reach the handler once the GPE is enabled, which installing it
    // does not do, as Linux 7.3.8's EC driver enables it (ec.c,
    // acpi_ec_enable_gpe()), querying an event pending already, which the
    // enable may not signal.
    status = uacpi_enable_gpe(gpe_device, idx);
    if (status != UACPI_STATUS_OK) {
        printf(
            "Cannot enable the embedded controller's GPE %#x: %s\n",
            idx, uacpi_status_to_string(status)
        );
        return;
    }
    uacpi_event_info info;
    if (uacpi_gpe_info(gpe_device, idx, &info) == UACPI_STATUS_OK
     && (info & UACPI_EVENT_INFO_HW_STATUS) != 0) {
        ec.query_pending = true;
        uacpi_kernel_schedule_work(UACPI_WORK_GPE_EXECUTION, ec.query_work, query_work, NULL);
    }
    printf("Embedded controller events on GPE %#x\n", idx);
}
