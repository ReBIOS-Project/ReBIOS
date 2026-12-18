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
#include <uacpi/acpi.h>
#include <uacpi/event.h>
#include <uacpi/kernel_api.h>
#include <uacpi/namespace.h>
#include <uacpi/notify.h>
#include <uacpi/platform/types.h>
#include <uacpi/resources.h>
#include <uacpi/status.h>
#include <uacpi/tables.h>
#include <uacpi/types.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <virt/vacpi.h>
#include <csm/e820.h>
#include <hw/acpi.h>
#include <hw/i8042.h>
#include <hw/pci_cfg.h>
#include <hw/pci_host.h>
#include <hw/pci_regs.h>
#include <hw/pm_timer.h>
#include <hw/power.h>
#include <lib/aml.h>
#include <lib/heap.h>
#include <lib/log.h>
#include <lib/printf.h>
#include <lib/spinlock.h>
#include <lib/time.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/cpu.h>
#include <sys/mm.h>
#include <sys/x86.h>
#include <virt/devmem.h>
#include <virt/guest_mem.h>
#include <virt/hpet.h>
#include <virt/hypercall.h>
#include <virt/io.h>
#include <virt/irq.h>
#include <virt/isa_ports.h>
#include <virt/layout.h>
#include <virt/pci_plan.h>
#include <virt/pci_virt.h>
#include <virt/rtc.h>
#include <virt/sleep.h>
#include <virt/vcpu.h>
#include <virt/vga.h>
#include <virt/virt.h>

// The mailbox the guest's AML calls the firmware's methods through: a header,
// argument slots, and the result's data, which it rings by writing
// MAILBOX_RING to the hypercall port.
#define MBX_FUNCTION 0x00
#define MBX_INDEX 0x04
#define MBX_ARGC 0x08
#define MBX_STATUS 0x0c
#define MBX_RTYPE 0x10
#define MBX_RLENGTH 0x14
#define MBX_RINT 0x18
#define MBX_ELEMENT 0x1c
#define MBX_SLOTS 0x40
#define MBX_SLOT_COUNT 7
#define MBX_SLOT_SIZE 0x210
#define MBX_SLOT_TYPE 0x00
#define MBX_SLOT_LENGTH 0x04
#define MBX_SLOT_INT 0x08
#define MBX_SLOT_DATA 0x10
#define MBX_SLOT_DATA_SIZE 0x200
#define MBX_RDATA 0x1000
#define MBX_RDATA_SIZE 0x1000
// Arguments of more than a slot holds, one at a time, each taken out as its
// stub puts it there (FUNCTION_TAKE), and results of more than MBX_RDATA
// holds; the bytes of a package argument's strings pass through the start of
// MBX_BIG on their way into its serialisation.
#define MBX_BIG 0x2000
#define MBX_BIG_SIZE 0x10000
#define MBX_RBIG 0x12000
#define MBX_RBIG_SIZE 0x10000
#define MBX_SCRATCH_SIZE 0x1000
#define MBX_SIZE 0x22000

// The hypercall port's byte that rings the mailbox, as firmware's AML writes a
// command for its SMM handler to its SMI command port.
#define MAILBOX_RING 0x52

#define FUNCTION_CALL 1
#define FUNCTION_ELEMENT 2
#define FUNCTION_NOTIFICATION 3
#define FUNCTION_TAKE 4

// Where the guest's call of a firmware method is.
#define CALL_NONE 0
#define CALL_RUNNING 1
#define CALL_DONE 2

// ObjectType() numbering, which the results use too.
#define TYPE_NONE 0
#define TYPE_INTEGER 1
#define TYPE_STRING 2
#define TYPE_BUFFER 3
#define TYPE_PACKAGE 4
// An element of a package argument that SERP cannot carry.
#define TYPE_REFUSED 0xff

// GELT's second index when the element is not in a nested package.
#define ELEMENT_NONE 0xffff

// Arguments CALL takes besides the method's index and argument count.
#define CALL_ARGS 5

// The errors and the masked capabilities in the first DWORD of an _OSC's
// result, ACPI 6.6, 6.2.12.
#define OSC_ERRORS 0x0000000e
#define OSC_MASKED 0x00000010
#define OSC_DWORDS_MAX 16

// The PM1 bits the guest sees: the power button, the RTC's alarm, and the wake
// (ACPI 6.6, 4.8.3.1.1, Table 4.11).
#define PM1_PWRBTN 0x0100
#define PM1_RTC 0x0400
#define PM1_WAK 0x8000
#define PM1_CNT_SCI_EN 0x0001
#define PM1_CNT_SLP_TYP_SHIFT 10
#define PM1_CNT_SLP_EN 0x2000
#define SLP_TYP_S3 3
#define SLP_TYP_S5 5

// What a control-method power button's Notify() says of a press (ACPI 6.6,
// Table 5.231).
#define NOTIFY_POWER_BUTTON_PRESSED 0x80

#define QUEUE_SIZE 128
#define MAX_PATH_DEPTH 32
#define MAX_PACKAGE 255

#define PS2_PORT_FIRST 0x60
#define PS2_PORT_LAST 0x64

// The FADT's fields, ACPI 1.0b, Table 5-6.
#define FADT_FIRMWARE_CTRL 36
#define FADT_DSDT 40
#define FADT_INT_MODEL 44
#define FADT_SCI_INT 46
#define FADT_PM1A_EVT_BLK 56
#define FADT_PM1A_CNT_BLK 64
#define FADT_PM_TMR_BLK 76
#define FADT_GPE0_BLK 80
#define FADT_GPE1_BLK 84
#define FADT_PM1_EVT_LEN 88
#define FADT_PM1_CNT_LEN 89
#define FADT_PM_TM_LEN 91
#define FADT_GPE0_BLK_LEN 92
#define FADT_GPE1_BLK_LEN 93
#define FADT_GPE1_BASE 94
#define FADT_P_LVL2_LAT 96
#define FADT_P_LVL3_LAT 98
#define FADT_DAY_ALRM 106
#define FADT_MON_ALRM 107
#define FADT_CENTURY 108
#define FADT_FLAGS 112
#define FADT_WBINVD ((uint32_t)1 << 0)
#define FADT_PROC_C1 ((uint32_t)1 << 2)
#define FADT_PWR_BUTTON ((uint32_t)1 << 4)
#define FADT_SLP_BUTTON ((uint32_t)1 << 5)
#define FADT_FIX_RTC ((uint32_t)1 << 6)
#define FADT_TMR_VAL_EXT ((uint32_t)1 << 8)

// What the hypervisor makes of a firmware method's result for the guest.
#define FILTER_NONE 0
#define FILTER_CST 1
#define FILTER_CSD 2
#define FILTER_BIF 3

struct method {
    uacpi_namespace_node *node;
    size_t args;
    int filter;
    // The C-states the guest got from the last _CST, and of how many.
    size_t states_given;
    size_t states_total;
    bool unbuilt_shown;
};

struct notification {
    uint32_t target;
    uint32_t value;
};

struct path {
    char segs[MAX_PATH_DEPTH][4];
    size_t count;
};

// A host bridge of the firmware's that the guest has as a device below its one
// host bridge, at its port's address.
struct merged {
    uacpi_namespace_node *node;
    char name[4];
    uint32_t adr;
};

// The guest's GPE blocks are the machine's FADT blocks, numbered and placed as
// they are: status bytes, then as many enable bytes, from a GPE number.
#define GPE_BLOCKS 2
struct gpe_block {
    uint16_t port;
    uint8_t bytes;
    uint16_t base;
};

// A device that a GPE wakes the machine for, as its _PRW has it, and the PCI
// function it is, if it is one.
struct wake_gpe {
    uint16_t gpe;
    uacpi_namespace_node *device;
    bool pci;
    struct pci_cfg_addr addr;
};

// The text of a _UID that is a 32-bit integer, as ACPI 1.0's are.
#define UID_TEXT 11

// A device of the guest's namespace that has a _HID or a _CID, with its _UID
// as text, as an OS compares them. Where it shares one of its IDs with another
// device, the guest gets a _UID that no such device has (ACPI 6.6, 6.1.12),
// its own where it has one.
struct uid_device {
    uacpi_namespace_node *node;
    uacpi_id_string *hid;
    uacpi_pnp_id_list *cids;
    uacpi_id_string *uid;
    // ReBIOS's own device, where node is NULL.
    const char *own_path;
    const char *own_hid;
    char own_uid[UID_TEXT];
    bool given;
    uint32_t given_uid;
};

static struct {
    bool active;
    uintptr_t mailbox;
    bool sci;
    uint32_t sci_gsi;
    uint16_t pm1_evt;
    uint16_t pm1_cnt;
    struct gpe_block gpe_blocks[GPE_BLOCKS];
    size_t gpe_block_count;
    bool pm1;
    bool gpe;
    bool power_button;
    bool rtc_event;

    uint16_t pm1_sts;
    uint16_t pm1_en;
    uint16_t slp_typ;
    // The guest's GPEs, by number: its own, which the notifications the
    // firmware's AML sends raise, is the first that no _PRW names; the others
    // stand for the machine's, whose status the guest sees only for what woke
    // the machine, and whose enables say what may wake it.
    uint16_t gpe_count;
    uint16_t own_gpe;
    uint8_t *gpe_sts;
    uint8_t *gpe_en;
    struct wake_gpe *wakes;
    size_t wake_count;
    size_t wake_capacity;
    // The GPEs armed for the machine's sleep, and those of them that ran for
    // the hypervisor before.
    uint8_t *gpe_armed;
    uint8_t *gpe_runtime;

    struct method *methods;
    size_t method_count;
    size_t method_capacity;
    uacpi_namespace_node **targets;
    size_t target_count;
    size_t target_capacity;
    uacpi_namespace_node **hidden;
    size_t hidden_count;
    size_t hidden_capacity;
    uint16_t links;
    // The host bridge of the guest's bus 0, and the others merged below it.
    uacpi_namespace_node *primary;
    struct merged *merged;
    size_t merged_count;
    // What the guest lacks with what is below it: host bridges without a port,
    // and the devices ReBIOS gives it its own of or keeps from it.
    uacpi_namespace_node **dropped;
    size_t dropped_count;
    size_t dropped_capacity;
    // The processor devices that the guest has as Processor objects, and those
    // it has as they are.
    size_t processors_made;
    size_t processors_kept;
    // Devices in the guest's namespace, including those without a _HID
    // or _CID. An _EJD can name one that comes later in the DSDT.
    uacpi_namespace_node **devices;
    size_t device_count;
    size_t device_capacity;
    struct uid_device *uid_devices;
    size_t uid_device_count;
    size_t uid_device_capacity;

    struct notification queue[QUEUE_SIZE];
    uint32_t queue_head;
    size_t queue_count;
    bool dropping;
    uacpi_object *last;
    // The arguments of the call under way taken out of MBX_BIG.
    uint8_t *taken[MBX_SLOT_COUNT];
    uint32_t taken_length[MBX_SLOT_COUNT];
    struct spinlock lock;

    uacpi_handle call_work;
    // Taken where a call starts, and by what reads its result or stages its
    // arguments, which wait for no call to run.
    struct spinlock call_lock;
    _Atomic(uint32_t) call;
    size_t call_index;
    uint32_t call_argc;
    // The CPU whose guest made the call, which waits for it.
    _Atomic(struct cpu *) call_cpu;
} vacpi;

// Not mirrored: what only the firmware's own OSPM, the hypervisor, runs, the
// operating system provides, or the hypervisor replaces.
static const char *const left_out_methods[] = {
    "_INI", "_REG", "_PTS", "_WAK", "_GTS", "_BFS", "_TTS", "_PIC", "_OSI",
    "_OS_", "_REV", "_PRT", "_DEP", "_GLK", "_GPE", NULL
};
static const char *const left_out_names[] = {
    "_S0_", "_S1_", "_S2_", "_S3_", "_S4_", "_S5_", "_PRT", "_DEP", "_GPE",
    "_OS_", "_REV", "_GL_", NULL
};
// The guest manages the processors' power as on the machine, but for telling
// the firmware so, which the hypervisor did (hw/acpi_cpu.c).
static const char *const left_out_processor[] = {
    "_PDC", "_OSC", NULL
};
// The processors' C-states, CPPC, and throttling, which the guest reads from
// the firmware each time, without what it cannot use.
static const char *const processor_live[] = {
    "_CST", "_LPI", "_CSD", "_CPC", "_TSS", "_PTC", "_TSD", NULL
};
static const char *const processor_device_ids[] = {
    "ACPI0007", NULL
};
// Methods that return the same thing every time, by the specification, and
// become names.
static const char *const constant_methods[] = {
    "_HID", "_CID", "_UID", "_ADR", "_SUN", "_CLS", "_HRV", "_SUB", "_DDN",
    "_STR", "_MLS", "_PXM", "_SEG", "_BBN", "_UPC", "_PLD", "_RMV",
    "_PR0", "_PR1", "_PR2", "_PR3", "_PRE", "_AL0", "_AL1", "_AL2", "_AL3",
    "_AL4", "_AL5", "_AL6", "_AL7", "_AL8", "_AL9", "_PSL", "_TZD", "_EDL",
    "_CCA", NULL
};
// What a host bridge has that the device the guest has in its place does not.
static const char *const left_out_merged[] = {
    "_HID", "_CID", "_UID", "_ADR", "_SEG", "_BBN", "_CRS", "_PRS", "_SRS",
    "_DIS", "_CBA", "_OSC", NULL
};
static bool name_in(const char name[static 4], const char *const *list) {
    for (size_t i = 0; list[i] != NULL; i++) {
        if (memcmp(name, list[i], 4) == 0) {
            return true;
        }
    }
    return false;
}

static bool hex_digit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F');
}

// _Lxx, _Exx, _Qxx: the firmware's event handlers.
static bool event_method(const char name[static 4]) {
    return name[0] == '_' && (name[1] == 'L' || name[1] == 'E' || name[1] == 'Q')
        && hex_digit(name[2]) && hex_digit(name[3]);
}

static bool is_hidden(uacpi_namespace_node *node) {
    for (size_t i = 0; i < vacpi.hidden_count; i++) {
        if (vacpi.hidden[i] == node) {
            return true;
        }
    }
    return false;
}

static const struct merged *merged_of(uacpi_namespace_node *node) {
    for (size_t i = 0; i < vacpi.merged_count; i++) {
        if (vacpi.merged[i].node == node) {
            return &vacpi.merged[i];
        }
    }
    return NULL;
}

static bool is_dropped(uacpi_namespace_node *node) {
    for (size_t i = 0; i < vacpi.dropped_count; i++) {
        if (vacpi.dropped[i] == node) {
            return true;
        }
    }
    return false;
}

// Where a node is in the guest's namespace: its hidden ancestors' children sit
// in their parents', and host bridges the guest has below its own are there.
// False for hidden nodes themselves, and for what the guest does not have.
static bool guest_path(uacpi_namespace_node *node, struct path *out) {
    if (is_hidden(node)) {
        return false;
    }
    char rev[MAX_PATH_DEPTH][4];
    size_t count = 0;
    uacpi_namespace_node *root = uacpi_namespace_root();
    uacpi_namespace_node *n = node;
    while (n != NULL && n != root) {
        if (is_dropped(n)) {
            return false;
        }
        const struct merged *m = merged_of(n);
        if (!is_hidden(n)) {
            if (count == MAX_PATH_DEPTH) {
                return false;
            }
            uacpi_object_name name = uacpi_namespace_node_name(n);
            memcpy(rev[count++], m != NULL ? m->name : name.text, 4);
        }
        n = m != NULL ? vacpi.primary : uacpi_namespace_node_parent(n);
    }
    for (size_t i = 0; i < count; i++) {
        memcpy(out->segs[i], rev[count - 1 - i], 4);
    }
    out->count = count;
    return true;
}

static void emit_path(struct aml *a, const struct path *p) {
    aml_name_segs(a, true, (const char (*)[4])p->segs, p->count);
}

static void helper(struct aml *a, const char *name) {
    char path[24] = "\\_SB.RBMB.";
    memcpy(path + 10, name, 4);
    path[14] = '\0';
    aml_name(a, path);
}

static void emit_seg(struct aml *a, const char name[static 4]) {
    aml_bytes(a, name, 4);
}

// EisaId("PNPxxxx").
static uint32_t eisa_id(const char *id) {
    uint32_t vendor = (uint32_t)(id[0] - '@') << 10 | (uint32_t)(id[1] - '@') << 5
                    | (uint32_t)(id[2] - '@');
    uint32_t product = 0;
    for (size_t i = 3; i < 7; i++) {
        char c = id[i];
        product = product << 4 | (uint32_t)(c <= '9' ? c - '0' : c - 'A' + 10);
    }
    return (vendor >> 8 | (vendor & 0xff) << 8) | (product >> 8 | (product & 0xff) << 8) << 16;
}

// Constants, from what evaluating the firmware's objects gave. References
// become the referenced object's name.
static void emit_data(struct aml *a, uacpi_object *obj, uacpi_namespace_node *scope) {
    uint64_t value;
    uacpi_data_view view;
    uacpi_object_array package;
    if (uacpi_object_is_aml_namepath(obj)) {
        uacpi_namespace_node *node;
        struct path p;
        if (uacpi_object_resolve_as_aml_namepath(obj, scope, &node) == UACPI_STATUS_OK
         && guest_path(node, &p)) {
            emit_path(a, &p);
        } else {
            aml_int(a, 0);
        }
        return;
    }
    switch (uacpi_object_get_type(obj)) {
        case UACPI_OBJECT_INTEGER: {
            uacpi_object_get_integer(obj, &value);
            aml_int(a, (uint32_t)value);
            break;
        }
        case UACPI_OBJECT_STRING: {
            uacpi_object_get_string(obj, &view);
            aml_string(a, view.const_text, (uint32_t)view.length);
            break;
        }
        case UACPI_OBJECT_BUFFER: {
            uacpi_object_get_buffer(obj, &view);
            aml_buffer(a, view.const_bytes, (uint32_t)view.length);
            break;
        }
        case UACPI_OBJECT_PACKAGE: {
            uacpi_object_get_package(obj, &package);
            size_t count = package.count < MAX_PACKAGE ? (uint32_t)package.count : MAX_PACKAGE;
            aml_begin(a, AML_PACKAGE);
            aml_byte(a, (uint8_t)count);
            for (size_t i = 0; i < count; i++) {
                emit_data(a, package.objects[i], scope);
            }
            aml_end(a);
            break;
        }
        default: {
            aml_int(a, 0);
            break;
        }
    }
}

static uint32_t method_add(uacpi_namespace_node *node, size_t args) {
    vacpi.methods = heap_grow(
        vacpi.methods, vacpi.method_count, &vacpi.method_capacity, sizeof(struct method), 64
    );
    vacpi.methods[vacpi.method_count] = (struct method){
        .node = node, .args = args, .filter = FILTER_NONE, .states_given = SIZE_MAX,
        .states_total = SIZE_MAX
    };
    return vacpi.method_count++;
}

static void target_add(uacpi_namespace_node *node) {
    vacpi.targets = heap_grow(
        vacpi.targets, vacpi.target_count, &vacpi.target_capacity, sizeof(uacpi_namespace_node *),
        64
    );
    vacpi.targets[vacpi.target_count++] = node;
}

static void hidden_add(uacpi_namespace_node *node) {
    vacpi.hidden = heap_grow(
        vacpi.hidden, vacpi.hidden_count, &vacpi.hidden_capacity, sizeof(uacpi_namespace_node *),
        64
    );
    vacpi.hidden[vacpi.hidden_count++] = node;
}

static void dropped_add(uacpi_namespace_node *node) {
    vacpi.dropped = heap_grow(
        vacpi.dropped, vacpi.dropped_count, &vacpi.dropped_capacity,
        sizeof(uacpi_namespace_node *), 64
    );
    vacpi.dropped[vacpi.dropped_count++] = node;
}

static void put_args(struct aml *a, size_t args) {
    for (size_t k = 0; k < args; k++) {
        helper(a, "PUTA");
        aml_int(a, k);
        aml_arg(a, k);
    }
}

static void acquire(struct aml *a) {
    aml_op(a, AML_ACQUIRE);
    helper(a, "MBXM");
    aml_word(a, 0xffff);
}

static void release(struct aml *a) {
    aml_op(a, AML_RELEASE);
    helper(a, "MBXM");
}

// If (Local) { Store (DerefOf (Index (Package (1) {}, Zero)), Local) }: where
// the firmware's method failed, as the status in local says, the guest's fails
// too, as its own interpreter would have failed on the firmware's code, on the
// reference to an uninitialised element (ACPI 6.6, 19.6.30). It comes after
// the mailbox's mutex is released, which the error leaves free then.
static void fail_if(struct aml *a, size_t local) {
    aml_begin(a, AML_IF);
    aml_local(a, local);
    aml_op(a, AML_STORE);
    aml_op(a, AML_DEREF_OF);
    aml_op(a, AML_INDEX);
    aml_begin(a, AML_PACKAGE);
    aml_byte(a, 1);
    aml_end(a);
    aml_byte(a, AML_ZERO);
    aml_byte(a, AML_ZERO);
    aml_local(a, local);
    aml_end(a);
}

static bool crs_replaced(uacpi_namespace_node *device);
static bool resource_name(const char name[static 4]);
static bool template_object(uacpi_object **obj, bool to_guest);

// What the guest has in the place of an object of the firmware's, if anything
// else: nothing for the identity of a host bridge below its own, and bus 0 of
// segment 0 for its own. Returns whether it is something else.
static bool bit_get(const uint8_t *bits, size_t n) {
    return (bits[n / 8] >> (n % 8) & 1) != 0;
}

static void bit_set(uint8_t *bits, size_t n, bool on) {
    uint8_t mask = (uint8_t)((uint32_t)1 << (n % 8));
    bits[n / 8] = on ? (uint8_t)(bits[n / 8] | mask) : (uint8_t)(bits[n / 8] & ~mask);
}

// The bytes each of the guest's GPE bitmaps takes.
static size_t gpe_bytes(void) {
    return ((size_t)vacpi.gpe_count + 7) / 8;
}

// Whether one of the guest's GPE blocks has the GPE.
static bool gpe_in_blocks(uint64_t gpe) {
    for (size_t i = 0; i < vacpi.gpe_block_count; i++) {
        const struct gpe_block *b = &vacpi.gpe_blocks[i];
        if (gpe >= b->base && gpe < b->base + 8 * (uint64_t)b->bytes) {
            return true;
        }
    }
    return false;
}

// The GPE that a _PRW's package gives as a number of the FADT's blocks, not as
// one of a GPE block device's (ACPI 6.6, 7.3.13).
static bool prw_gpe(uacpi_object *prw, uint64_t *gpe) {
    uacpi_object_array package;
    return uacpi_object_get_package(prw, &package) == UACPI_STATUS_OK
        && package.count >= 2
        && uacpi_object_get_type(package.objects[0]) == UACPI_OBJECT_INTEGER
        && uacpi_object_get_integer(package.objects[0], gpe) == UACPI_STATUS_OK;
}

// A device's _PRW, as a name, where the guest has the GPE it gives, by the
// same number.
static void emit_prw(struct aml *a, uacpi_namespace_node *node) {
    uacpi_object *prw;
    if (uacpi_eval(node, NULL, NULL, &prw) != UACPI_STATUS_OK || prw == NULL) {
        return;
    }
    uint64_t gpe;
    if (prw_gpe(prw, &gpe) && gpe_in_blocks(gpe) && gpe != vacpi.own_gpe) {
        aml_op(a, AML_NAME);
        emit_seg(a, "_PRW");
        emit_data(a, prw, uacpi_namespace_node_parent(node));
    } else {
        const char *path = acpi_path(uacpi_namespace_node_parent(node));
        printf("Guest DSDT: %s wakes nothing, as its _PRW gives no GPE the guest has\n", path);
        acpi_path_free(path);
    }
    uacpi_object_unref(prw);
}

static bool same_text(const char *x, const char *y) {
    size_t i = 0;
    while (x[i] != '\0' && x[i] == y[i]) {
        i++;
    }
    return x[i] == y[i];
}

// A device's IDs: its _HID, then its _CID's.
static size_t uid_id_count(const struct uid_device *d) {
    if (d->node == NULL) {
        return 1;
    }
    return (d->hid != NULL ? 1 : 0) + (d->cids != NULL ? d->cids->num_ids : 0);
}

static const char *uid_id(const struct uid_device *d, size_t index) {
    if (d->node == NULL) {
        return d->own_hid;
    }
    if (d->hid != NULL) {
        if (index == 0) {
            return d->hid->value;
        }
        index--;
    }
    return d->cids->ids[index].value;
}

// NULL where the device has no _UID.
static const char *uid_text(const struct uid_device *d) {
    if (d->node == NULL) {
        return d->own_uid;
    }
    return d->uid != NULL ? d->uid->value : NULL;
}

// NULL where the devices share no ID.
static const char *uid_shared_id(const struct uid_device *x, const struct uid_device *y) {
    for (size_t i = 0; i < uid_id_count(x); i++) {
        for (size_t j = 0; j < uid_id_count(y); j++) {
            if (same_text(uid_id(x, i), uid_id(y, j))) {
                return uid_id(x, i);
            }
        }
    }
    return NULL;
}

// The _UID that the guest gets for a device in place of the firmware's, or
// where the firmware gives none: false where it gets the firmware's.
static bool uid_given(uacpi_namespace_node *device, uint32_t *uid) {
    for (size_t i = 0; i < vacpi.uid_device_count; i++) {
        const struct uid_device *d = &vacpi.uid_devices[i];
        if (d->node == device) {
            *uid = d->given_uid;
            return d->given;
        }
    }
    return false;
}

static bool from_vista_on(uacpi_namespace_node *device);
static void emit_sta_from_vista(struct aml *a, uacpi_namespace_node *sta);
static bool child_named(uacpi_namespace_node *parent, const char *name);
static uacpi_object *bif_for_guest(uacpi_object *bix);

static bool emit_replaced(struct aml *a, uacpi_namespace_node *node, const char name[static 4]) {
    if (memcmp(name, "_PRW", 4) == 0) {
        emit_prw(a, node);
        return true;
    }
    uacpi_namespace_node *parent = uacpi_namespace_node_parent(node);
    uint32_t uid;
    if (memcmp(name, "_UID", 4) == 0 && uid_given(parent, &uid)) {
        aml_name_int(a, "_UID", uid);
        return true;
    }
    if (memcmp(name, "_STA", 4) == 0 && from_vista_on(parent)) {
        emit_sta_from_vista(a, node);
        return true;
    }
    if (merged_of(parent) != NULL && name_in(name, left_out_merged)) {
        return true;
    }
    bool numbers = memcmp(name, "_SEG", 4) == 0 || memcmp(name, "_BBN", 4) == 0;
    if (vacpi.primary == NULL || parent != vacpi.primary || !numbers) {
        return false;
    }
    aml_op(a, AML_NAME);
    emit_seg(a, name);
    aml_int(a, 0);
    return true;
}

// A stub that returns what the firmware's method, or name, of the index gives,
// for up to CALL_ARGS arguments.
static void emit_call_stub(struct aml *a, const char name[static 4], size_t index, size_t args) {
    aml_begin(a, AML_METHOD);
    emit_seg(a, name);
    aml_byte(a, (uint8_t)args);
    aml_op(a, AML_RETURN);
    helper(a, "CALL");
    aml_int(a, index);
    aml_int(a, args);
    for (size_t k = 0; k < CALL_ARGS; k++) {
        if (k < args) {
            aml_arg(a, k);
        } else {
            aml_int(a, 0);
        }
    }
    aml_end(a);
}

// A Generic Register Descriptor's address space, register width, and address
// (ACPI 6.6, 6.4.3.7): false for other objects.
#define REGISTER_TAG 0x82
#define REGISTER_SIZE 15
#define SPACE_SYSTEM_IO 0x01
#define SPACE_FFH 0x7f

static bool register_of(uacpi_object *obj, uint8_t *space, uint8_t *bits, uint64_t *address) {
    uacpi_data_view view;
    if (uacpi_object_get_type(obj) != UACPI_OBJECT_BUFFER
     || uacpi_object_get_string_or_buffer(obj, &view) != UACPI_STATUS_OK
     || view.length < REGISTER_SIZE
     || view.const_bytes[0] != REGISTER_TAG) {
        return false;
    }
    *space = view.const_bytes[3];
    *bits = view.const_bytes[4];
    memcpy(address, view.const_bytes + 7, sizeof(uint64_t));
    return true;
}

// Whether the guest reaches a register itself: through MWAIT or an MSR, or at
// ports it gets.
static bool register_reached(uacpi_object *obj) {
    uint8_t space;
    uint8_t bits;
    uint64_t address;
    if (!register_of(obj, &space, &bits, &address)) {
        return false;
    }
    if (space == SPACE_FFH) {
        return true;
    }
    size_t bytes = bits > 8 ? bits / 8 : 1;
    if (space != SPACE_SYSTEM_IO || address > (uint64_t)UINT16_MAX + 1 - bytes) {
        return false;
    }
    for (size_t i = 0; i < bytes; i++) {
        if (virt_io_intercepted((uint16_t)(address + i))) {
            return false;
        }
    }
    return true;
}

// Whether the guest can enter a state of _CST, in the shape Linux 7.3.8's
// acpi_processor_evaluate_cst() takes: through MWAIT or a port it gets, and
// past C1 only where cpu_deep_idle_safe() holds.
static bool cst_state_usable(uacpi_object *state, bool deep) {
    uacpi_object_array fields;
    uint64_t type;
    return uacpi_object_get_package(state, &fields) == UACPI_STATUS_OK
        && fields.count == 4
        && uacpi_object_get_integer(fields.objects[1], &type) == UACPI_STATUS_OK
        && register_reached(fields.objects[0])
        && (type <= 1 || deep);
}

// _CST with the C-states that the guest can enter, their count first. NULL for
// none.
static uacpi_object *cst_usable(uacpi_object *cst) {
    uacpi_object_array top;
    if (uacpi_object_get_package(cst, &top) != UACPI_STATUS_OK || top.count < 2) {
        return NULL;
    }
    bool deep = cpu_deep_idle_safe();
    uacpi_object **kept = kmalloc(top.count * sizeof(uacpi_object *));
    size_t count = 0;
    for (size_t i = 1; i < top.count; i++) {
        if (cst_state_usable(top.objects[i], deep)) {
            kept[++count] = top.objects[i];
        }
    }
    uacpi_object *usable = NULL;
    if (count != 0) {
        kept[0] = uacpi_object_create_integer(count);
        uacpi_object_array array = { .objects = kept, .count = count + 1 };
        usable = kept[0] != NULL ? uacpi_object_create_package(array) : NULL;
        uacpi_object_unref(kept[0]);
    }
    kfree(kept);
    return usable;
}

// _LPI, whole, where cpu_deep_idle_safe() holds and the guest reaches every
// state's entry method, as its states refer to each other by their indexes.
static bool lpi_usable(uacpi_object *lpi) {
    uacpi_object_array top;
    if (!cpu_deep_idle_safe() || uacpi_object_get_package(lpi, &top) != UACPI_STATUS_OK
     || top.count < 3) {
        return false;
    }
    for (size_t i = 3; i < top.count; i++) {
        uacpi_object_array state;
        if (uacpi_object_get_package(top.objects[i], &state) != UACPI_STATUS_OK
         || state.count < 7) {
            return false;
        }
        uacpi_object *entry = state.objects[6];
        if (uacpi_object_get_type(entry) != UACPI_OBJECT_INTEGER && !register_reached(entry)) {
            return false;
        }
    }
    return true;
}

// _CPC, whole, where the guest reaches each of its registers, but for those at
// address 0, which stand for none (ACPI 6.6, 8.4.6.1).
static bool cpc_usable(uacpi_object *cpc) {
    uacpi_object_array top;
    if (uacpi_object_get_package(cpc, &top) != UACPI_STATUS_OK) {
        return false;
    }
    for (size_t i = 0; i < top.count; i++) {
        uint8_t space;
        uint8_t bits;
        uint64_t address;
        if (uacpi_object_get_type(top.objects[i]) == UACPI_OBJECT_INTEGER
         || (register_of(top.objects[i], &space, &bits, &address) && address == 0)) {
            continue;
        }
        if (!register_reached(top.objects[i])) {
            return false;
        }
    }
    return true;
}

// Whether the guest reaches the processor's throttling registers, its _PTC's,
// which the rest of its T-states stand or fall with.
static bool processor_ptc_usable(uacpi_namespace_node *processor) {
    uacpi_object *ptc = NULL;
    if (uacpi_eval(processor, "_PTC", NULL, &ptc) != UACPI_STATUS_OK || ptc == NULL) {
        return false;
    }
    uacpi_object_array registers;
    bool usable = uacpi_object_get_package(ptc, &registers) == UACPI_STATUS_OK
               && registers.count == 2
               && register_reached(registers.objects[0])
               && register_reached(registers.objects[1]);
    uacpi_object_unref(ptc);
    return usable;
}

// An empty package, for a result the guest cannot have otherwise.
static uacpi_object *empty_package(void) {
    uacpi_object_array none = { .objects = NULL, .count = 0 };
    return uacpi_object_create_package(none);
}

// C1 through HLT alone, as the guest has it without _CST (ACPI 6.6, 8.4.1.1),
// for where none of the firmware's C-states is usable.
static uacpi_object *cst_c1_only(void) {
    static const uint8_t halt[REGISTER_SIZE + 2] = {
        REGISTER_TAG, REGISTER_SIZE - 3, 0, SPACE_FFH, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x79, 0
    };
    uacpi_data_view view = { .const_bytes = halt, .length = sizeof(halt) };
    uacpi_object *fields[4] = {
        uacpi_object_create_buffer(view), uacpi_object_create_integer(1),
        uacpi_object_create_integer(1), uacpi_object_create_integer(1000)
    };
    uacpi_object_array state_fields = { .objects = fields, .count = 4 };
    uacpi_object *top[2] = { uacpi_object_create_integer(1), NULL };
    bool made = top[0] != NULL;
    for (size_t i = 0; i < 4; i++) {
        made = made && fields[i] != NULL;
    }
    top[1] = made ? uacpi_object_create_package(state_fields) : NULL;
    uacpi_object_array all = { .objects = top, .count = 2 };
    uacpi_object *cst = top[1] != NULL ? uacpi_object_create_package(all) : NULL;
    for (size_t i = 0; i < 4; i++) {
        uacpi_object_unref(fields[i]);
    }
    uacpi_object_unref(top[0]);
    uacpi_object_unref(top[1]);
    return cst;
}

// The guest's _CST: the firmware's, without the states the guest cannot use,
// or C1 alone where none is left. The log shows the first processor's at the
// start, and any processor's whenever they change.
static uacpi_object *cst_for_guest(struct method *m, uacpi_object *cst) {
    static bool shown;
    uacpi_object_array all = { .objects = NULL, .count = 0 };
    uacpi_object_get_package(cst, &all);
    size_t total = all.count != 0 ? all.count - 1 : 0;
    uacpi_object *usable = cst_usable(cst);
    size_t given = 0;
    if (usable != NULL) {
        uacpi_object_array kept = { .objects = NULL, .count = 0 };
        uacpi_object_get_package(usable, &kept);
        given = kept.count != 0 ? kept.count - 1 : 0;
    } else {
        usable = cst_c1_only();
    }
    bool first = m->states_given == SIZE_MAX;
    bool changed = given != m->states_given || total != m->states_total;
    m->states_given = given;
    m->states_total = total;
    if (!changed || (first && shown)) {
        return usable;
    }
    shown = true;
    const char *path = acpi_path(uacpi_namespace_node_parent(m->node));
    const char *why = "";
    if (given == 0) {
        why = ", C1 through HLT in their place";
    } else if (!cpu_deep_idle_safe()) {
        why = ", only C1, as the local APIC timer or the TSC stops in the others";
    }
    printf("The guest gets %zu of the %zu C-states in %s's _CST%s\n", given, total, path, why);
    acpi_path_free(path);
    return usable;
}

// The fields of a _CSD dependency, and the one naming its C-state by its index
// among _CST's states, from 0 (ACPI 6.6, 8.4.1.2).
#define CSD_FIELDS 6
#define CSD_INDEX 5

// The guest's _CSD: each dependency's C-state renumbered among the states the
// guest gets, as dropping some moves those after them, and dependencies of the
// states it does not get left out. *renumbered_any, where given, tells whether
// a dependency's C-state took another number.
static uacpi_object *csd_for_guest(
    uacpi_namespace_node *processor,
    uacpi_object *csd,
    bool *renumbered_any
) {
    uacpi_object *cst = NULL;
    uacpi_object_array states;
    uacpi_object_array deps;
    if (uacpi_eval(processor, "_CST", NULL, &cst) != UACPI_STATUS_OK || cst == NULL
     || uacpi_object_get_package(cst, &states) != UACPI_STATUS_OK || states.count < 2
     || uacpi_object_get_package(csd, &deps) != UACPI_STATUS_OK) {
        uacpi_object_unref(cst);
        return empty_package();
    }
    bool deep = cpu_deep_idle_safe();
    size_t total = states.count - 1;
    size_t *renumbered = kmalloc(total * sizeof(size_t));
    size_t kept = 0;
    for (size_t i = 0; i < total; i++) {
        renumbered[i] = cst_state_usable(states.objects[i + 1], deep) ? kept++ : SIZE_MAX;
    }
    uacpi_object **entries = kmalloc((deps.count + 1) * sizeof(uacpi_object *));
    size_t count = 0;
    for (size_t d = 0; d < deps.count; d++) {
        uacpi_object_array fields;
        uint64_t index;
        if (uacpi_object_get_package(deps.objects[d], &fields) != UACPI_STATUS_OK
         || fields.count < CSD_FIELDS
         || uacpi_object_get_integer(fields.objects[CSD_INDEX], &index) != UACPI_STATUS_OK
         || index >= total
         || renumbered[index] == SIZE_MAX) {
            continue;
        }
        uacpi_object **copy = kmalloc(fields.count * sizeof(uacpi_object *));
        memcpy(copy, fields.objects, fields.count * sizeof(uacpi_object *));
        copy[CSD_INDEX] = uacpi_object_create_integer(renumbered[index]);
        uacpi_object_array dep = { .objects = copy, .count = fields.count };
        entries[count] = copy[CSD_INDEX] != NULL ? uacpi_object_create_package(dep) : NULL;
        uacpi_object_unref(copy[CSD_INDEX]);
        kfree(copy);
        if (entries[count] != NULL) {
            count++;
        }
        if (renumbered_any != NULL && renumbered[index] != index) {
            *renumbered_any = true;
        }
    }
    uacpi_object_array all = { .objects = entries, .count = count };
    uacpi_object *usable = uacpi_object_create_package(all);
    for (size_t e = 0; e < count; e++) {
        uacpi_object_unref(entries[e]);
    }
    kfree(entries);
    kfree(renumbered);
    uacpi_object_unref(cst);
    return usable;
}

// The processor's _CST when the guest's namespace is made, read once for its
// _CST and _CSD alike: whether the guest gets them.
static struct {
    uacpi_namespace_node *processor;
    bool given;
    size_t states_given;
    size_t states_total;
} cst_seen;

static bool processor_cst_given(uacpi_namespace_node *processor) {
    if (cst_seen.processor == processor) {
        return cst_seen.given;
    }
    cst_seen.processor = processor;
    cst_seen.given = false;
    uacpi_namespace_node *cst_node;
    uacpi_object *cst = NULL;
    if (uacpi_namespace_node_find(processor, "_CST", &cst_node) != UACPI_STATUS_OK
     || uacpi_eval(cst_node, NULL, NULL, &cst) != UACPI_STATUS_OK
     || cst == NULL) {
        return false;
    }
    struct method seen = {
        .node = cst_node, .args = 0, .filter = FILTER_CST, .states_given = SIZE_MAX,
        .states_total = SIZE_MAX
    };
    uacpi_object *usable = cst_for_guest(&seen, cst);
    cst_seen.given = seen.states_given != 0;
    cst_seen.states_given = seen.states_given;
    cst_seen.states_total = seen.states_total;
    uacpi_object_unref(usable);
    uacpi_object_unref(cst);
    return cst_seen.given;
}

// The first processor's _CSD as the guest gets it, where that differs from the
// firmware's.
static void show_csd(uacpi_namespace_node *processor, uacpi_namespace_node *node) {
    static bool shown;
    uacpi_object *csd = NULL;
    if (shown || uacpi_eval(node, NULL, NULL, &csd) != UACPI_STATUS_OK || csd == NULL) {
        uacpi_object_unref(csd);
        return;
    }
    shown = true;
    bool renumbered = false;
    uacpi_object *given = csd_for_guest(processor, csd, &renumbered);
    uacpi_object_array all = { .objects = NULL, .count = 0 };
    uacpi_object_array kept = { .objects = NULL, .count = 0 };
    uacpi_object_get_package(csd, &all);
    if (given != NULL) {
        uacpi_object_get_package(given, &kept);
    }
    if (kept.count != all.count || renumbered) {
        const char *path = acpi_path(processor);
        printf(
            "The guest gets %zu of the %zu C-state dependencies in %s's _CSD%s\n",
            kept.count, all.count, path, renumbered ? ", their C-states renumbered" : ""
        );
        acpi_path_free(path);
    }
    uacpi_object_unref(given);
    uacpi_object_unref(csd);
}

static bool object_usable(uacpi_namespace_node *node, bool (*usable)(uacpi_object *obj)) {
    uacpi_object *obj = NULL;
    if (uacpi_eval(node, NULL, NULL, &obj) != UACPI_STATUS_OK || obj == NULL) {
        return false;
    }
    bool given = usable(obj);
    uacpi_object_unref(obj);
    return given;
}

// A processor's C-state, CPPC, or throttling object, which the guest's stub
// reads from the firmware each time, where the guest can use what it holds
// when the namespace is made.
static void emit_live(struct aml *a, uacpi_namespace_node *node, const char name[static 4]) {
    uacpi_namespace_node *processor = uacpi_namespace_node_parent(node);
    int filter = FILTER_NONE;
    bool given;
    if (memcmp(name, "_CST", 4) == 0) {
        given = processor_cst_given(processor);
        filter = FILTER_CST;
    } else if (memcmp(name, "_CSD", 4) == 0) {
        given = processor_cst_given(processor);
        filter = FILTER_CSD;
        if (given) {
            show_csd(processor, node);
        }
    } else if (memcmp(name, "_LPI", 4) == 0) {
        given = object_usable(node, lpi_usable);
    } else if (memcmp(name, "_CPC", 4) == 0) {
        given = object_usable(node, cpc_usable);
    } else {
        given = processor_ptc_usable(processor);
    }
    if (!given) {
        return;
    }
    size_t index = method_add(node, 0);
    vacpi.methods[index].filter = filter;
    if (filter == FILTER_CST) {
        vacpi.methods[index].states_given = cst_seen.states_given;
        vacpi.methods[index].states_total = cst_seen.states_total;
    }
    emit_call_stub(a, name, index, 0);
}

static bool guest_device(uacpi_namespace_node *node) {
    for (size_t i = 0; i < vacpi.device_count; i++) {
        if (vacpi.devices[i] == node) {
            return true;
        }
    }
    return false;
}

// The guest has an EC's children one level higher and some host bridges
// below its own. A relative name can change when its owner alone moves.
static bool ejd_moved(uacpi_namespace_node *node) {
    while (node != NULL) {
        if (is_hidden(node) || merged_of(node) != NULL) {
            return true;
        }
        node = uacpi_namespace_node_parent(node);
    }
    return false;
}

// Windows 2000 stops with 0xA5/0x0B if it cannot resolve an _EJD. Look
// up the name relative to its owner without evaluating the target.
static bool ejd_for_guest(uacpi_namespace_node *node, const char *name, struct path *path) {
    uacpi_namespace_node *scope = uacpi_namespace_node_parent(node);
    uacpi_namespace_node *target;
    uacpi_object_type type;
    uacpi_status status = uacpi_namespace_node_resolve_from_aml_namepath(scope, name, &target);
    if (status == UACPI_STATUS_OK) {
        status = uacpi_namespace_node_type(target, &type);
    }
    if (status != UACPI_STATUS_OK) {
        // An internal error does not mean the target is missing.
        bool keep = status != UACPI_STATUS_NOT_FOUND && status != UACPI_STATUS_INVALID_ARGUMENT;
        const char *source = acpi_path(node);
        printf(
            "Guest DSDT: %s %s (%s): %s (%u)\n", keep ? "keeping" : "leaving out",
            source, name, uacpi_status_to_string(status), (unsigned int)status
        );
        acpi_path_free(source);
        return keep;
    }

    const char *reason;
    if (name[0] == '\0') {
        reason = "empty device name";
    } else if (type != UACPI_OBJECT_DEVICE) {
        reason = "target is not a device";
    } else if (!guest_device(target)) {
        reason = "target is not a guest device";
    } else if (ejd_moved(target) || (name[0] != '\\' && ejd_moved(scope))) {
        if (guest_path(target, path)) {
            return true;
        }
        reason = "no guest path";
    } else {
        return true;
    }
    const char *source = acpi_path(node);
    printf("Guest DSDT: leaving out %s (%s): %s\n", source, name, reason);
    acpi_path_free(source);
    return false;
}

// _EJD is evaluated once, at table load, and names a device by a string
// (ACPI 6.6, 6.3.2).
static void emit_ejd(struct aml *a, uacpi_namespace_node *node, size_t args) {
    if (args != 0) {
        const char *source = acpi_path(node);
        printf("Guest DSDT: leaving out %s: method takes arguments\n", source);
        acpi_path_free(source);
        return;
    }
    uacpi_object *obj = NULL;
    uacpi_data_view view;
    struct path path = { 0 };
    uacpi_status status = uacpi_eval_simple_string(node, NULL, &obj);
    if (status == UACPI_STATUS_OK) {
        status = uacpi_object_get_string(obj, &view);
    }
    if (status != UACPI_STATUS_OK) {
        const char *source = acpi_path(node);
        printf(
            "Guest DSDT: leaving out %s (no device name): %s (%u)\n",
            source, uacpi_status_to_string(status), (unsigned int)status
        );
        acpi_path_free(source);
    } else if (ejd_for_guest(node, view.const_text, &path)) {
        aml_op(a, AML_NAME);
        emit_seg(a, "_EJD");
        if (path.count == 0) {
            aml_string(a, view.const_text, view.length);
        } else {
            // Give the guest the absolute name where either end moved.
            aml_byte(a, AML_STRING_PREFIX);
            for (size_t i = 0; i < path.count; i++) {
                aml_byte(a, i == 0 ? '\\' : '.');
                emit_seg(a, path.segs[i]);
            }
            aml_byte(a, 0);
        }
    }
    uacpi_object_unref(obj);
}

static void emit_method(
    struct aml *a,
    uacpi_namespace_node *node,
    const char name[static 4],
    bool in_processor
) {
    if (in_processor && name_in(name, processor_live)) {
        emit_live(a, node, name);
        return;
    }
    if (in_processor && memcmp(name, "_TPC", 4) == 0
     && !processor_ptc_usable(uacpi_namespace_node_parent(node))) {
        return;
    }
    if (name_in(name, left_out_methods)
     || event_method(name)
     || (in_processor && name_in(name, left_out_processor))
     || (memcmp(name, "_CRS", 4) == 0 && crs_replaced(uacpi_namespace_node_parent(node))) != 0) {
        return;
    }
    if (emit_replaced(a, node, name)) {
        return;
    }
    uacpi_namespace_node_info *info;
    if (uacpi_get_namespace_node_info(node, &info) != UACPI_STATUS_OK) {
        return;
    }
    size_t args = info->num_params;
    uacpi_free_namespace_node_info(info);
    uacpi_namespace_node *scope = uacpi_namespace_node_parent(node);

    if (memcmp(name, "_EJD", 4) == 0) {
        emit_ejd(a, node, args);
        return;
    }
    if (args == 0 && name_in(name, constant_methods)) {
        uacpi_object *obj;
        if (uacpi_eval(node, NULL, NULL, &obj) == UACPI_STATUS_OK && obj != NULL) {
            aml_op(a, AML_NAME);
            emit_seg(a, name);
            emit_data(a, obj, scope);
            uacpi_object_unref(obj);
        }
        return;
    }

    size_t index = method_add(node, args);
    if (args <= CALL_ARGS) {
        emit_call_stub(a, name, index, args);
        // A battery that has only ACPI 4.0's _BIX also gets the _BIF of ACPI
        // 1.0, which operating systems before ACPI 4.0 read (ACPI 6.6,
        // 10.2.2.2 and 10.2.2.3).
        if (memcmp(name, "_BIX", 4) == 0 && args == 0 && !child_named(scope, "_BIF")) {
            size_t bif = method_add(node, 0);
            vacpi.methods[bif].filter = FILTER_BIF;
            emit_call_stub(a, "_BIF", bif, 0);
            const char *path = acpi_path(scope);
            printf("%s has only _BIX: the guest gets a _BIF built from it too\n", path);
            acpi_path_free(path);
        }
        return;
    }
    aml_begin(a, AML_METHOD);
    emit_seg(a, name);
    aml_byte(a, (uint8_t)args);
    // Too many arguments for CALL to pass on.
    acquire(a);
    put_args(a, args);
    aml_op(a, AML_STORE);
    helper(a, "RCAL");
    aml_int(a, index);
    aml_int(a, args);
    aml_local(a, 0);
    aml_op(a, AML_STORE);
    helper(a, "MCST");
    aml_local(a, 1);
    release(a);
    fail_if(a, 1);
    aml_op(a, AML_RETURN);
    aml_local(a, 0);
    aml_end(a);
}

static void emit_name(struct aml *a, uacpi_namespace_node *node, const char name[static 4]) {
    if (name_in(name, left_out_names)
     || (memcmp(name, "_CRS", 4) == 0 && crs_replaced(uacpi_namespace_node_parent(node))) != 0) {
        return;
    }
    if (emit_replaced(a, node, name)) {
        return;
    }
    if (memcmp(name, "_EJD", 4) == 0) {
        emit_ejd(a, node, 0);
        return;
    }
    uacpi_object *obj;
    if (uacpi_eval(node, NULL, NULL, &obj) != UACPI_STATUS_OK || obj == NULL) {
        return;
    }
    if (resource_name(name) && !template_object(&obj, true)) {
        uacpi_object_unref(obj);
        return;
    }
    uacpi_namespace_node *scope = uacpi_namespace_node_parent(node);
    aml_op(a, AML_NAME);
    emit_seg(a, name);
    emit_data(a, obj, scope);
    // A battery's _BIX given as data, which its _BIF is built from too.
    if (memcmp(name, "_BIX", 4) == 0 && !child_named(scope, "_BIF")) {
        uacpi_object *bif = bif_for_guest(obj);
        if (bif != NULL) {
            aml_op(a, AML_NAME);
            emit_seg(a, "_BIF");
            emit_data(a, bif, scope);
            uacpi_object_unref(bif);
            const char *path = acpi_path(scope);
            printf("%s has only _BIX: the guest gets a _BIF built from it too\n", path);
            acpi_path_free(path);
        }
    }
    uacpi_object_unref(obj);
}

static uacpi_iteration_decision link_irq(void *user, uacpi_resource *r) {
    uint32_t *irq = user;
    if (r->type == UACPI_RESOURCE_TYPE_IRQ && r->irq.num_irqs != 0) {
        *irq = r->irq.irqs[0];
    } else if (r->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ && r->extended_irq.num_irqs != 0) {
        *irq = r->extended_irq.irqs[0];
    } else {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    return UACPI_ITERATION_DECISION_BREAK;
}

// _PRT, as the hypervisor routes: GSIs in APIC mode, and in PIC mode the ISA
// IRQs the guest's 8259s see them on, through a link device for each.
static void emit_prt(struct aml *a, uacpi_namespace_node *bridge) {
    uacpi_pci_routing_table *prt;
    if (uacpi_get_pci_routing_table(bridge, &prt) != UACPI_STATUS_OK) {
        return;
    }
    size_t count = prt->num_entries < MAX_PACKAGE ? (uint32_t)prt->num_entries : MAX_PACKAGE;
    uint32_t *gsis = kmalloc((count + 1) * sizeof(uint32_t));
    size_t pic_count = 0;
    for (size_t i = 0; i < count; i++) {
        const uacpi_pci_routing_table_entry *e = &prt->entries[i];
        gsis[i] = e->index;
        if (e->source != NULL) {
            gsis[i] = UINT32_MAX;
            uacpi_for_each_device_resource(e->source, "_CRS", link_irq, &gsis[i]);
        }
        if (gsis[i] != UINT32_MAX && irq_isa_irq(gsis[i]) >= 0) {
            pic_count++;
        }
    }

    aml_method(a, "_PRT", 0, 0);
    aml_begin(a, AML_IF);
    helper(a, "PICM");
    aml_op(a, AML_RETURN);
    aml_begin(a, AML_PACKAGE);
    size_t apic_count = 0;
    for (size_t i = 0; i < count; i++) {
        apic_count += gsis[i] != UINT32_MAX;
    }
    aml_byte(a, (uint8_t)apic_count);
    for (size_t i = 0; i < count; i++) {
        if (gsis[i] == UINT32_MAX) {
            continue;
        }
        aml_begin(a, AML_PACKAGE);
        aml_byte(a, 4);
        aml_int(a, prt->entries[i].address);
        aml_int(a, prt->entries[i].pin);
        aml_int(a, 0);
        aml_int(a, irq_guest_gsi(gsis[i]));
        aml_end(a);
    }
    aml_end(a);
    aml_end(a);
    aml_op(a, AML_RETURN);
    aml_begin(a, AML_PACKAGE);
    aml_byte(a, (uint8_t)pic_count);
    for (size_t i = 0; i < count; i++) {
        int irq = gsis[i] != UINT32_MAX ? irq_isa_irq(gsis[i]) : -1;
        if (irq < 0) {
            continue;
        }
        vacpi.links |= (uint16_t)((uint32_t)1 << irq);
        char link[] = "\\_SB.LI00";
        static const char hex[] = "0123456789ABCDEF";
        link[7] = hex[irq >> 4];
        link[8] = hex[irq & 0xf];
        aml_begin(a, AML_PACKAGE);
        aml_byte(a, 4);
        aml_int(a, prt->entries[i].address);
        aml_int(a, prt->entries[i].pin);
        aml_name(a, link);
        aml_int(a, 0);
        aml_end(a);
    }
    aml_end(a);
    aml_end(a);
    kfree(gsis);
    uacpi_free_pci_routing_table(prt);
}

static void emit_children(struct aml *a, uacpi_namespace_node *parent, bool in_processor);
static void emit_scopes(struct aml *a, uacpi_namespace_node *parent);

static const char *const ec_ids[] = { "PNP0C09", NULL };
static const char *const hpet_ids[] = { "PNP0103", NULL };
static const char *const power_button_ids[] = { "PNP0C0C", NULL };

// A producer's fixed window, readable and writable, uncached or cacheable.
#define ADDRESS_FIXED_PRODUCER 0x0c
#define MEMORY_RW 0x01
#define MEMORY_CACHEABLE 0x02
#define CRS_MAX 2048
#define CRS_RANGES 64
#define WINDOW_SIZE_MAX 46

// How the guest's _CRS of a device keeps the firmware's.
#define CRS_MOTHERBOARD 0
#define CRS_HOST_BRIDGE 1
#define CRS_MERGED 2

static uint64_t le(const uint8_t *p, size_t bytes) {
    uint64_t value = 0;
    for (size_t i = bytes; i-- > 0; ) {
        value = value << 8 | p[i];
    }
    return value;
}

static void put_le(uint8_t *p, uint64_t value, size_t bytes) {
    for (size_t i = 0; i < bytes; i++) {
        p[i] = (uint8_t)(value >> (8 * i));
    }
}

static size_t resource_size(const uint8_t *p, uint32_t left) {
    if ((p[0] & ACPI_LARGE_ITEM) == 0) {
        return 1 + (p[0] & (uint32_t)7);
    }
    return left < 3 ? left + 1 : 3 + (uint32_t)le(p + 1, 2);
}

// Where an address space descriptor of size bytes has its minimum, maximum,
// and length fields, each of width bytes, if it is one of the type: ACPI 6.6,
// 6.4.3.5.
static bool address_fields(
    const uint8_t *p,
    size_t size,
    uint8_t type,
    size_t *min,
    size_t *max,
    size_t *length,
    size_t *width
) {
    switch (p[0]) {
        case ACPI_TAG_ADDRESS16: {
            *min = 8;
            *max = 10;
            *length = 14;
            *width = 2;
            break;
        }
        case ACPI_TAG_ADDRESS32: {
            *min = 10;
            *max = 14;
            *length = 22;
            *width = 4;
            break;
        }
        case ACPI_TAG_ADDRESS64: {
            *min = 14;
            *max = 22;
            *length = 38;
            *width = 8;
            break;
        }
        case ACPI_TAG_ADDRESS64_EXTENDED: {
            *min = 16;
            *max = 24;
            *length = 40;
            *width = 8;
            break;
        }
        default: {
            return false;
        }
    }
    return size >= *length + *width && p[3] == type;
}

// The range an address space descriptor of size bytes and of the type
// describes, if it is one.
static bool address_range(
    const uint8_t *p,
    size_t size,
    uint8_t type,
    uint64_t *base,
    uint64_t *end
) {
    size_t min;
    size_t max;
    size_t length;
    size_t width;
    if (!address_fields(p, size, type, &min, &max, &length, &width)) {
        return false;
    }
    *base = le(p + min, width);
    *end = le(p + length, width) != 0 ? *base + le(p + length, width) : le(p + max, width) + 1;
    return true;
}

// The memory a descriptor of size bytes describes, if any.
static bool resource_memory(const uint8_t *p, size_t size, uint64_t *base, uint64_t *end) {
    uint64_t min;
    uint64_t max;
    size_t length;
    switch (p[0]) {
        case ACPI_TAG_MEMORY24: {
            if (size < 12) {
                return false;
            }
            min = le(p + 4, 2) << 8;
            max = le(p + 6, 2) << 8;
            length = le(p + 10, 2) << 8;
            break;
        }
        case ACPI_TAG_MEMORY32: {
            if (size < 20) {
                return false;
            }
            min = le(p + 4, 4);
            max = le(p + 8, 4);
            length = le(p + 16, 4);
            break;
        }
        case ACPI_TAG_FIXED_MEMORY32: {
            if (size < 12) {
                return false;
            }
            min = le(p + 4, 4);
            length = le(p + 8, 4);
            max = min + length;
            break;
        }
        default: {
            return address_range(p, size, UACPI_RANGE_MEMORY, base, end);
        }
    }
    *base = min;
    *end = length != 0 ? min + length : max + 1;
    return true;
}

static uint32_t put_window(uint8_t *out, uintptr_t base, uintptr_t end, bool high) {
    if (high) {
        uint8_t d[46] = {
            ACPI_TAG_ADDRESS64, 43, 0, UACPI_RANGE_MEMORY, ADDRESS_FIXED_PRODUCER,
            MEMORY_RW | MEMORY_CACHEABLE
        };
        put_le(d + 14, base, 8);
        put_le(d + 22, end - 1, 8);
        put_le(d + 38, end - base, 8);
        memcpy(out, d, sizeof(d));
        return sizeof(d);
    }
    uint8_t d[26] = {
        ACPI_TAG_ADDRESS32, 23, 0, UACPI_RANGE_MEMORY, ADDRESS_FIXED_PRODUCER, MEMORY_RW
    };
    put_le(d + 10, base, 4);
    put_le(d + 14, end - 1, 4);
    put_le(d + 22, end - base, 4);
    memcpy(out, d, sizeof(d));
    return sizeof(d);
}

// Whether a device's object by that name is a resource template, as its
// current and its possible resources are.
static bool resource_name(const char name[static 4]) {
    return memcmp(name, "_CRS", 4) == 0 || memcmp(name, "_PRS", 4) == 0;
}

// Adds delta to the addresses of a memory descriptor of size bytes at p.
static void memory_move(uint8_t *p, size_t size, uint64_t delta) {
    size_t min;
    size_t max;
    size_t length;
    size_t width;
    if (p[0] == ACPI_TAG_MEMORY32) {
        put_le(p + 4, le(p + 4, 4) + delta, 4);
        put_le(p + 8, le(p + 8, 4) + delta, 4);
    } else if (p[0] == ACPI_TAG_FIXED_MEMORY32) {
        put_le(p + 4, le(p + 4, 4) + delta, 4);
    } else if (address_fields(p, size, UACPI_RANGE_MEMORY, &min, &max, &length, &width)) {
        put_le(p + min, le(p + min, width) + delta, width);
        put_le(p + max, le(p + max, width) + delta, width);
    }
}

// An IRQ descriptor's ISA IRQs where the guest sees the host's, or the other
// way.
static uint16_t irqs_translate(uint16_t mask, bool to_guest) {
    uint16_t out = 0;
    for (size_t irq = 0; irq < 16; irq++) {
        if ((mask & (uint32_t)1 << irq) == 0) {
            continue;
        }
        unsigned int to = (unsigned int)irq;
        uint32_t gsi = irq_isa_gsi((unsigned int)irq);
        if (!to_guest) {
            to = irq_host_isa_irq((unsigned int)irq);
        } else if (gsi != UINT32_MAX && irq_isa_irq(gsi) >= 0) {
            to = (unsigned int)irq_isa_irq(gsi);
        }
        out |= (uint16_t)((uint32_t)1 << to);
    }
    return out;
}

// Moves the lines of an interrupt descriptor of size bytes at p where the
// guest sees the host's, or the other way: an IRQ descriptor's ISA IRQs, and
// an Extended Interrupt descriptor's GSIs, but for one whose resource source
// names another interrupt controller.
static void interrupts_move(uint8_t *p, size_t size, bool to_guest) {
    if ((p[0] & ACPI_LARGE_ITEM) == 0) {
        if (p[0] >> ACPI_SMALL_ITEM_NAME_IDX == ACPI_RESOURCE_IRQ && size >= 3) {
            put_le(p + 1, irqs_translate((uint16_t)le(p + 1, 2), to_guest), 2);
        }
        return;
    }
    if (p[0] != ACPI_TAG_EXTENDED_IRQ || size < 5 || size != 5 + 4 * (size_t)p[4]) {
        return;
    }
    for (size_t i = 0; i < p[4]; i++) {
        uint32_t gsi = (uint32_t)le(p + 5 + 4 * i, 4);
        put_le(p + 5 + 4 * i, to_guest ? irq_guest_gsi(gsi) : irq_host_gsi(gsi), 4);
    }
}

// A resource template with its memory where the guest finds the host's, and
// its interrupts where the guest sees them, or the other way, into out, which
// holds as many bytes as in; returns its size. The memory below 1 MiB, the
// guest's own, keeps its addresses. Memory that the guest has no place for is
// left out of what it gets, and memory the firmware has nothing at reaches it
// as the guest gave it.
static size_t template_translate(
    const uint8_t *in,
    size_t length,
    uint8_t *out,
    bool to_guest
) {
    size_t size = 0;
    uint32_t left = (uint32_t)length;
    while (left != 0) {
        size_t n = resource_size(in, left);
        if (n > left) {
            n = left;
        }
        memcpy(out + size, in, n);
        interrupts_move(out + size, n, to_guest);
        bool keep = true;
        uint64_t base;
        uint64_t end;
        if (in[0] != ACPI_TAG_MEMORY24 && in[0] != ACPI_TAG_END
         && resource_memory(in, n, &base, &end) && end > ONE_MIB) {
            uint64_t moved;
            bool found = to_guest
                       ? devmem_guest(base, end, true, &moved)
                       : devmem_host(base, end, &moved);
            if (found) {
                memory_move(out + size, n, moved - base);
            }
            keep = found || !to_guest;
        }
        if (keep) {
            size += n;
        }
        // ACPI 6.6, 6.4.2.9: an End Tag's checksum of 0 counts as valid.
        if (in[0] == ACPI_TAG_END && n >= 2) {
            out[size - 1] = 0;
            break;
        }
        in += n;
        left -= (uint32_t)n;
    }
    return size;
}

// Puts a resource template's translation, as above, in the place of the
// template: false where it cannot make one.
static bool template_object(uacpi_object **obj, bool to_guest) {
    uacpi_data_view view;
    if (*obj == NULL || uacpi_object_get_type(*obj) != UACPI_OBJECT_BUFFER
     || uacpi_object_get_buffer(*obj, &view) != UACPI_STATUS_OK || view.length == 0) {
        return true;
    }
    uint8_t *out = kmalloc(view.length);
    size_t size = template_translate(view.const_bytes, view.length, out, to_guest);
    uacpi_data_view translated = { .const_bytes = out, .length = size };
    uacpi_object *made = uacpi_object_create_buffer(translated);
    kfree(out);
    if (made == NULL) {
        return false;
    }
    uacpi_object_unref(*obj);
    *obj = made;
    return true;
}

static bool crs_replaced(uacpi_namespace_node *device) {
    return uacpi_device_matches_pnp_id(device, acpi_host_bridge_ids)
        || uacpi_device_matches_pnp_id(device, acpi_motherboard_ids);
}

// The legacy devices ReBIOS gives the guest, as an OS looks for them in the
// namespace, whatever the firmware says of the machine's: the 8259s with the
// ELCR, the 8254, the RTC, the speaker's port 61h, the 8237s and their page
// registers, the x87 error port, and the 8042's keyboard and mouse. ACPI 1.0's
// resources: IO (Decode16, base, base, 1, length) is 47h 01h base base 01h
// length, IRQNoFlags () is 22h and a mask, DMA () is 2Ah, a mask, and its
// flags.
static const uint8_t pic_crs[] = {
    0x47, 0x01, 0x20, 0x00, 0x20, 0x00, 0x01, 0x02, 0x47, 0x01, 0xa0, 0x00, 0xa0, 0x00, 0x01,
    0x02, 0x47, 0x01, 0xd0, 0x04, 0xd0, 0x04, 0x01, 0x02, 0x22, 0x04, 0x00, ACPI_TAG_END, 0x00
};
static const uint8_t timer_crs[] = {
    0x47, 0x01, 0x40, 0x00, 0x40, 0x00, 0x01, 0x04, 0x22, 0x01, 0x00, ACPI_TAG_END, 0x00
};
static const uint8_t rtc_crs[] = {
    0x47, 0x01, 0x70, 0x00, 0x70, 0x00, 0x01, 0x08, 0x22, 0x00, 0x01, ACPI_TAG_END, 0x00
};
static const uint8_t speaker_crs[] = {
    0x47, 0x01, 0x61, 0x00, 0x61, 0x00, 0x01, 0x01, ACPI_TAG_END, 0x00
};
// Channel 4, the cascade, in compatibility timing, 8- and 16-bit.
static const uint8_t dma_crs[] = {
    0x47, 0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x20, 0x47, 0x01, 0x81, 0x00, 0x81, 0x00, 0x01,
    0x0f, 0x47, 0x01, 0xc0, 0x00, 0xc0, 0x00, 0x01, 0x20, 0x2a, 0x10, 0x01, ACPI_TAG_END, 0x00
};
static const uint8_t fpu_crs[] = {
    0x47, 0x01, 0xf0, 0x00, 0xf0, 0x00, 0x01, 0x01, 0x22, 0x00, 0x20, ACPI_TAG_END, 0x00
};
static const uint8_t keyboard_crs[] = {
    0x47, 0x01, 0x60, 0x00, 0x60, 0x00, 0x01, 0x01, 0x47, 0x01, 0x64, 0x00, 0x64, 0x00, 0x01,
    0x01, 0x22, 0x02, 0x00, ACPI_TAG_END, 0x00
};
static const uint8_t mouse_crs[] = {
    0x22, 0x00, 0x10, ACPI_TAG_END, 0x00
};

struct legacy_device {
    const char *name;
    const char *hid;
    const uint8_t *crs;
    size_t size;
    // Its Plug and Play BIOS device type code: base type, sub-type, and
    // interface, from Microsoft's devids.txt, or for the coprocessor and the
    // speaker, which it leaves out, as PCI's class codes have them.
    uint8_t type[3];
};

static const struct legacy_device legacy_devices[] = {
    { "RPIC", "PNP0000", pic_crs, sizeof(pic_crs), { 0x08, 0x00, 0x01 } },
    { "RTMR", "PNP0100", timer_crs, sizeof(timer_crs), { 0x08, 0x02, 0x01 } },
    { "RRTC", "PNP0B00", rtc_crs, sizeof(rtc_crs), { 0x08, 0x03, 0x01 } },
    { "RSPK", "PNP0800", speaker_crs, sizeof(speaker_crs), { 0x04, 0x01, 0x00 } },
    { "RDMA", "PNP0200", dma_crs, sizeof(dma_crs), { 0x08, 0x01, 0x01 } },
    { "RFPU", "PNP0C04", fpu_crs, sizeof(fpu_crs), { 0x0b, 0x40, 0x00 } },
    { "RBKB", "PNP0303", keyboard_crs, sizeof(keyboard_crs), { 0x09, 0x00, 0x00 } },
    { "RBMS", "PNP0F13", mouse_crs, sizeof(mouse_crs), { 0x09, 0x02, 0x00 } }
};

// Whether a legacy device that ReBIOS gives the guest claims the I/O port.
static bool legacy_port(uint64_t port) {
    for (size_t i = 0; i < ARRAY_COUNT(legacy_devices); i++) {
        const uint8_t *p = legacy_devices[i].crs;
        uint32_t left = (uint32_t)legacy_devices[i].size;
        while (left != 0 && p[0] != ACPI_TAG_END) {
            size_t n = resource_size(p, left);
            if (p[0] == ACPI_TAG_IO && port >= le(p + 2, 2) && port < le(p + 2, 2) + p[7]) {
                return true;
            }
            p += n;
            left -= n;
        }
    }
    return false;
}

// The ports that a small I/O descriptor of size bytes claims at a fixed base,
// if it is one.
static bool fixed_ports(const uint8_t *p, size_t size, uint64_t *base, uint64_t *end) {
    if (p[0] == ACPI_TAG_IO && size >= 8 && le(p + 2, 2) == le(p + 4, 2)) {
        *base = le(p + 2, 2);
        *end = *base + p[7];
        return true;
    }
    if (p[0] == ACPI_TAG_FIXED_IO && size >= 4) {
        *base = le(p + 1, 2);
        *end = *base + p[3];
        return true;
    }
    return false;
}

// A _CRS being made, and the memory and I/O its descriptors describe, so that
// none from another host bridge repeats them.
struct crs {
    uint8_t *out;
    size_t size;
    size_t capacity;
    uint64_t bases[CRS_RANGES];
    uint64_t ends[CRS_RANGES];
    bool io[CRS_RANGES];
    size_t count;
};

static bool crs_repeats(const struct crs *c, bool io, uint64_t base, uint64_t end) {
    for (size_t i = 0; i < c->count; i++) {
        if (c->io[i] == io && base < c->ends[i] && end > c->bases[i]) {
            return true;
        }
    }
    return false;
}

static void crs_note(struct crs *c, bool io, uint64_t base, uint64_t end) {
    if (c->count < CRS_RANGES) {
        c->bases[c->count] = base;
        c->ends[c->count] = end;
        c->io[c->count] = io;
        c->count++;
    }
}

// A descriptor of the kind of in, for count of the ports it claimed from base.
static void crs_put_ports(struct crs *c, const uint8_t *in, uint64_t base, size_t count) {
    uint8_t d[8];
    size_t n;
    if (in[0] == ACPI_TAG_IO) {
        d[0] = ACPI_TAG_IO;
        d[1] = in[1];
        put_le(d + 2, base, 2);
        put_le(d + 4, base, 2);
        d[6] = 1;
        d[7] = (uint8_t)count;
        n = 8;
    } else {
        d[0] = ACPI_TAG_FIXED_IO;
        put_le(d + 1, base, 2);
        d[3] = (uint8_t)count;
        n = 4;
    }
    if (c->size + n <= c->capacity) {
        memcpy(c->out + c->size, d, n);
        c->size += n;
    }
}

// A motherboard device's claim of ports from base to end, but for those of the
// legacy devices ReBIOS gives the guest, which Windows XP would otherwise find
// in conflict with it: each run of the others in a descriptor of its own.
// False, and nothing put, where the claim has none of theirs.
static bool crs_put_unclaimed(struct crs *c, const uint8_t *in, uint64_t base, uint64_t end) {
    bool claimed = false;
    for (size_t port = base; port < end && !claimed; port++) {
        claimed = legacy_port(port);
    }
    if (!claimed) {
        return false;
    }
    size_t run = base;
    for (size_t port = base; port <= end; port++) {
        if (port < end && !legacy_port(port)) {
            continue;
        }
        if (port > run) {
            crs_put_ports(c, in, run, port - run);
        }
        run = port + 1;
    }
    return true;
}

// The guest's bus 0 has every bus number up to the last the guest has.
static void bus_range_widen(uint8_t *p, size_t size) {
    const struct pci_plan *plan = pci_plan();
    size_t min;
    size_t max;
    size_t length;
    size_t width;
    if (plan == NULL || !address_fields(p, size, UACPI_RANGE_BUS, &min, &max, &length, &width)) {
        return;
    }
    uint64_t last = le(p + max, width);
    if (plan->bus_end > last) {
        last = plan->bus_end;
    }
    put_le(p + min, 0, width);
    put_le(p + max, last, width);
    put_le(p + length, last + 1, width);
}

// What the guest's _CRS keeps of the device's: everything but a host bridge's
// memory windows above 1 MiB, which are the guest's PCI plan's, or a
// motherboard device's memory above 1 MiB, which the guest has nothing of
// there, but for the interrupt controllers' and, where the guest finds it,
// what the hypervisor answers in the block of ACPI devices' memory. Of a host
// bridge below the guest's, only its I/O windows and those below 1 MiB that
// the guest's has not already. False if the device has no _CRS.
static bool crs_copy(struct crs *c, uacpi_namespace_node *device, int kind) {
    uacpi_object *obj;
    if (uacpi_eval(device, "_CRS", NULL, &obj) != UACPI_STATUS_OK || obj == NULL) {
        return false;
    }
    uacpi_data_view view;
    if (uacpi_object_get_type(obj) != UACPI_OBJECT_BUFFER
     || uacpi_object_get_buffer(obj, &view) != UACPI_STATUS_OK) {
        uacpi_object_unref(obj);
        return false;
    }
    const uint8_t *in = view.const_bytes;
    uint32_t left = (uint32_t)view.length;
    while (left != 0 && in[0] != ACPI_TAG_END) {
        size_t n = resource_size(in, left);
        if (n > left) {
            break;
        }
        uint64_t base;
        uint64_t end;
        if (kind == CRS_MOTHERBOARD && fixed_ports(in, n, &base, &end)
         && crs_put_unclaimed(c, in, base, end)) {
            printf(
                "%.4s: ports %#x-%#x left to the guest's legacy devices where they claim them\n",
                uacpi_namespace_node_name(device).text, (unsigned int)base, (unsigned int)(end - 1)
            );
            in += n;
            left -= n;
            continue;
        }
        bool keep = kind != CRS_MERGED;
        bool io = false;
        bool ranged = true;
        uint64_t moved = 0;
        if (resource_memory(in, n, &base, &end)) {
            keep = end <= ONE_MIB || (kind == CRS_MOTHERBOARD && devmem_interrupts(base, end));
            if (!keep && kind == CRS_MOTHERBOARD && devmem_trapped_guest(base, end, &moved)) {
                keep = true;
            }
        } else if (address_range(in, n, UACPI_RANGE_IO, &base, &end)) {
            keep = true;
            io = true;
        } else {
            ranged = false;
        }
        if (kind == CRS_MERGED && ranged && crs_repeats(c, io, base, end)) {
            keep = false;
        }
        if (keep && c->size + n <= c->capacity) {
            memcpy(c->out + c->size, in, n);
            if (moved != 0) {
                memory_move(c->out + c->size, n, moved - base);
            }
            if (kind == CRS_HOST_BRIDGE && device == vacpi.primary) {
                bus_range_widen(c->out + c->size, n);
            }
            c->size += n;
            if (ranged && kind != CRS_MOTHERBOARD) {
                crs_note(c, io, base, end);
            }
        }
        in += n;
        left -= n;
    }
    uacpi_object_unref(obj);
    return true;
}

// The guest's _CRS of a host bridge or a motherboard device, from the
// firmware's. The guest's one host bridge has the windows of every root bus in
// the guest's PCI plan, and the other host bridges' I/O.
static void emit_crs(struct aml *a, uacpi_namespace_node *device) {
    const struct pci_plan *plan = pci_plan();
    bool bridge = uacpi_device_matches_pnp_id(device, acpi_host_bridge_ids);
    bool primary = bridge && plan != NULL && device == vacpi.primary;
    size_t roots = primary ? plan->root_count : 0;
    size_t merged = primary ? vacpi.merged_count : 0;
    struct crs c = { .capacity = CRS_MAX * (1 + merged) };
    c.out = kmalloc(c.capacity + 3 * WINDOW_SIZE_MAX * roots + 2);
    if (!crs_copy(&c, device, bridge ? CRS_HOST_BRIDGE : CRS_MOTHERBOARD)) {
        kfree(c.out);
        return;
    }
    for (size_t i = 0; i < merged; i++) {
        crs_copy(&c, vacpi.merged[i].node, CRS_MERGED);
    }
    for (size_t r = 0; r < roots; r++) {
        const struct pci_plan_root *root = &plan->roots[r];
        const struct pci_plan_range *ranges[3] = { &root->low, &root->pref, &root->high };
        for (size_t k = 0; k < 3; k++) {
            if (ranges[k]->end != ranges[k]->base) {
                c.size += put_window(c.out + c.size, ranges[k]->base, ranges[k]->end, k == 2);
            }
        }
    }
    c.out[c.size++] = ACPI_TAG_END;
    c.out[c.size++] = 0;
    aml_op(a, AML_NAME);
    emit_seg(a, "_CRS");
    aml_buffer(a, c.out, c.size);
    kfree(c.out);
}

static bool child_named(uacpi_namespace_node *parent, const char *name) {
    uacpi_namespace_node *child;
    return uacpi_namespace_node_find(parent, name, &child) == UACPI_STATUS_OK;
}

// The string that Windows Vista's _OSI answers true for, as later Windows and
// Linux 7.3.8's ACPICA do too (drivers/acpi/acpica/utosi.c).
#define OSI_VISTA "Windows 2006"

// Whether a device of the firmware's is there only for an OS that answers _OSI
// as Windows Vista does: one with a _HID that takes an interrupt outside the
// host bridge. Windows XP's ACPI driver arbitrates such a device's interrupt
// through the PCI interrupt routing that the host bridge gives it once
// started, and stops with bug check 0x7E before then. Firmware has devices for
// some Windows versions only alike, by _OSI. Hiding the device from earlier
// OSes is an exception to hiding nothing from the guest.
static bool from_vista_on(uacpi_namespace_node *device) {
    for (uacpi_namespace_node *n = uacpi_namespace_node_parent(device); n != NULL;
         n = uacpi_namespace_node_parent(n)) {
        if (n == vacpi.primary || merged_of(n) != NULL) {
            return false;
        }
    }
    if (!child_named(device, "_HID")
     || uacpi_device_matches_pnp_id(device, processor_device_ids)) {
        return false;
    }
    uint32_t irq = UINT32_MAX;
    uacpi_for_each_device_resource(device, "_CRS", link_irq, &irq);
    return irq != UINT32_MAX;
}

// _STA as the firmware's, or present where it has none, for an OS that answers
// _OSI as Windows Vista does, and not present for others, those without _OSI
// included.
static void emit_sta_from_vista(struct aml *a, uacpi_namespace_node *sta) {
    aml_method(a, "_STA", 0, 0);
    aml_begin(a, AML_IF);
    aml_op(a, AML_COND_REF_OF);
    aml_name(a, "\\_OSI");
    // No target.
    aml_byte(a, 0);
    aml_begin(a, AML_IF);
    aml_name(a, "\\_OSI");
    aml_string(a, OSI_VISTA, sizeof(OSI_VISTA) - 1);
    aml_op(a, AML_RETURN);
    uacpi_object_type type = UACPI_OBJECT_UNINITIALIZED;
    if (sta != NULL) {
        uacpi_namespace_node_type(sta, &type);
    }
    uint64_t value = 0x0f;
    if (type == UACPI_OBJECT_METHOD) {
        helper(a, "CALL");
        aml_int(a, method_add(sta, 0));
        aml_int(a, 0);
        for (size_t k = 0; k < CALL_ARGS; k++) {
            aml_int(a, 0);
        }
    } else {
        if (sta != NULL) {
            uacpi_eval_simple_integer(uacpi_namespace_node_parent(sta), "_STA", &value);
        }
        aml_int(a, (uint32_t)value);
    }
    aml_end(a);
    aml_end(a);
    aml_return_int(a, 0);
    aml_end(a);
}

static bool merged_name_free(const char name[static 4]) {
    char text[5];
    memcpy(text, name, 4);
    text[4] = '\0';
    if (child_named(vacpi.primary, text)) {
        return false;
    }
    for (size_t i = 0; i < vacpi.merged_count; i++) {
        if (memcmp(vacpi.merged[i].name, name, 4) == 0) {
            return false;
        }
    }
    return true;
}

static void bridge_log(uacpi_namespace_node *node, const char *what) {
    const char *path = acpi_path(node);
    printf("Guest ACPI: host bridge %s %s\n", path, what);
    acpi_path_free(path);
}

// The firmware's host bridges but the guest's are devices below it at their
// ports' addresses, under names its other children do not have, or are not the
// guest's at all where they have no port.
static void bridges_merge(void) {
    static const char hex[] = "0123456789ABCDEF";
    const struct pci_host *host = pci_host_scan();
    const struct pci_plan *plan = pci_plan();
    size_t count = host->bridge_count != 0 ? host->bridge_count : 1;
    vacpi.merged = kmalloc(count * sizeof(struct merged));
    if (plan == NULL || plan->root_count == 0) {
        return;
    }
    const struct pci_plan_root *primary = &plan->roots[plan->primary];
    for (size_t i = 0; i < host->bridge_count; i++) {
        const struct pci_host_bridge *hb = &host->bridges[i];
        if (hb->segment == primary->segment && hb->bus == primary->bus) {
            vacpi.primary = hb->node;
        }
    }
    for (size_t i = 0; i < host->bridge_count; i++) {
        const struct pci_host_bridge *hb = &host->bridges[i];
        const struct pci_plan_port *port = NULL;
        for (size_t k = 0; k < plan->port_count; k++) {
            const struct pci_plan_root *r = &plan->roots[plan->ports[k].root];
            if (r->segment == hb->segment && r->bus == hb->bus) {
                port = &plan->ports[k];
            }
        }
        if (hb->node == vacpi.primary) {
            continue;
        }
        if (port == NULL || vacpi.primary == NULL) {
            dropped_add(hb->node);
            bridge_log(hb->node, "left out, as the guest has not its bus");
            continue;
        }
        struct merged *m = &vacpi.merged[vacpi.merged_count];
        *m = (struct merged){
            .node = hb->node,
            .adr = (uint32_t)port->device << 16 | port->function
        };
        uacpi_object_name name = uacpi_namespace_node_name(hb->node);
        memcpy(m->name, name.text, 4);
        for (size_t n = 0; n < 256 && !merged_name_free(m->name); n++) {
            m->name[0] = 'R';
            m->name[1] = 'P';
            m->name[2] = hex[n >> 4];
            m->name[3] = hex[n & 0xf];
        }
        vacpi.merged_count++;
        bridge_log(hb->node, "below the guest's, at its port");
    }
}

// The machine's legacy devices, which the guest has ReBIOS's in place of, and
// its serial and parallel ports, which it has only where isa_ports gives them.
static const char *const legacy_ids[] = {
    "PNP0000", "PNP0001", "PNP0100", "PNP0101", "PNP0102", "PNP0B00", "PNP0B01", "PNP0B02",
    "ACPI000E", "PNP0200", "PNP0800", "PNP0C04", "PNP0700", "PNP0701", "PNPB02F", "PNPB006",
    NULL
};

// The devices the guest does not get, known before anything refers to them.
static uacpi_iteration_decision hide_found(
    void *user,
    uacpi_namespace_node *node,
    uacpi_u32 depth
) {
    (void)user;
    (void)depth;
    if (uacpi_device_matches_pnp_id(node, acpi_link_ids)
     || uacpi_device_matches_pnp_id(node, ec_ids)) {
        hidden_add(node);
    } else if (uacpi_device_matches_pnp_id(node, legacy_ids)
            || uacpi_device_matches_pnp_id(node, i8042_keyboard_ids)
            || uacpi_device_matches_pnp_id(node, i8042_mouse_ids)
            || (uacpi_device_matches_pnp_id(node, isa_ports_ids) && !isa_ports_shown(node))) {
        dropped_add(node);
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

// A device of the firmware's below the guest's host bridge where a port is,
// which the guest has instead.
static bool at_port(uacpi_namespace_node *node) {
    if (vacpi.primary == NULL || uacpi_namespace_node_parent(node) != vacpi.primary) {
        return false;
    }
    uint64_t adr;
    if (uacpi_eval_simple_integer(node, "_ADR", &adr) != UACPI_STATUS_OK) {
        return false;
    }
    for (size_t i = 0; i < vacpi.merged_count; i++) {
        if (vacpi.merged[i].adr == adr) {
            return true;
        }
    }
    return false;
}

static void emit_merged(struct aml *a, const struct merged *m) {
    target_add(m->node);
    aml_begin(a, AML_DEVICE);
    emit_seg(a, m->name);
    aml_op(a, AML_NAME);
    emit_seg(a, "_ADR");
    aml_int(a, m->adr);
    emit_children(a, m->node, false);
    if (child_named(m->node, "_PRT")) {
        emit_prt(a, m->node);
    }
    aml_end(a);
}

// The ID that a processor device has as a Processor object: its _UID, where a
// local APIC entry of the MADT, the one kind an OS of ACPI 1.0's time knows,
// gives the same as its processor's (ACPI 6.6, 5.2.12.2): false where none
// does.
static bool processor_object_id(uacpi_namespace_node *device, uint8_t *id) {
    uint64_t uid;
    struct uacpi_table table;
    if (uacpi_eval_simple_integer(device, "_UID", &uid) != UACPI_STATUS_OK || uid > UINT8_MAX
     || uacpi_table_find_by_signature(ACPI_MADT_SIGNATURE, &table) != UACPI_STATUS_OK) {
        return false;
    }
    bool found = false;
    size_t offset = sizeof(struct acpi_madt);
    const struct acpi_entry_hdr *hdr;
    while (!found && (hdr = acpi_madt_next(table.ptr, table.hdr->length, &offset)) != NULL) {
        found = hdr->type == ACPI_MADT_ENTRY_TYPE_LAPIC
             && hdr->length >= sizeof(struct acpi_madt_lapic)
             && ((const struct acpi_madt_lapic *)hdr)->uid == uid;
    }
    uacpi_table_unref(&table);
    *id = (uint8_t)uid;
    return found;
}

// Whether the object is the identity of a processor device that the guest has
// as a Processor object, which has none.
static bool processor_identity(uacpi_namespace_node *node) {
    uacpi_object_name name = uacpi_namespace_node_name(node);
    if (memcmp(name.text, "_HID", 4) != 0 && memcmp(name.text, "_CID", 4) != 0) {
        return false;
    }
    uacpi_namespace_node *device = uacpi_namespace_node_parent(node);
    uint8_t id;
    return uacpi_device_matches_pnp_id(device, processor_device_ids)
        && processor_object_id(device, &id);
}

// What the guest has of a device of the firmware's.
#define DEVICE_LEFT_OUT 0
// The devices in its scope, in its parent's.
#define DEVICE_SCOPE 1
#define DEVICE_PROCESSOR_OBJECT 2
#define DEVICE_AS_IS 3

static int device_fate(uacpi_namespace_node *node, uint8_t *id) {
    // One HPET is all an in-scope machine has.
    if (uacpi_device_matches_pnp_id(node, acpi_link_ids)
     || (hpet_any_hidden() && uacpi_device_matches_pnp_id(node, hpet_ids))) {
        return DEVICE_LEFT_OUT;
    }
    // The hypervisor drives the embedded controller.
    if (uacpi_device_matches_pnp_id(node, ec_ids)) {
        return DEVICE_SCOPE;
    }
    // The other host bridges are below the guest's, if anywhere.
    if (merged_of(node) != NULL || is_dropped(node) || at_port(node)) {
        return DEVICE_LEFT_OUT;
    }
    // The guest's namespace is ACPI 1.0's, whose processors are Processor
    // objects, all that an OS of its time knows.
    if (uacpi_device_matches_pnp_id(node, processor_device_ids) && processor_object_id(node, id)) {
        return DEVICE_PROCESSOR_OBJECT;
    }
    return DEVICE_AS_IS;
}

static void emit_object(struct aml *a, uacpi_namespace_node *node, bool in_processor) {
    if (uacpi_namespace_node_is_alias(node) || (in_processor && processor_identity(node))) {
        return;
    }
    uacpi_object_name name = uacpi_namespace_node_name(node);
    uacpi_object_type type;
    if (uacpi_namespace_node_type(node, &type) != UACPI_STATUS_OK) {
        return;
    }
    uacpi_object *obj;
    switch (type) {
        case UACPI_OBJECT_DEVICE: {
            uint8_t id;
            switch (device_fate(node, &id)) {
                case DEVICE_LEFT_OUT: {
                    return;
                }
                case DEVICE_SCOPE: {
                    emit_scopes(a, node);
                    return;
                }
                case DEVICE_PROCESSOR_OBJECT: {
                    target_add(node);
                    aml_begin(a, AML_PROCESSOR);
                    emit_seg(a, name.text);
                    aml_byte(a, id);
                    aml_dword(a, 0);
                    aml_byte(a, 0);
                    emit_children(a, node, true);
                    aml_end(a);
                    vacpi.processors_made++;
                    return;
                }
                default: {
                    break;
                }
            }
            bool processor = uacpi_device_matches_pnp_id(node, processor_device_ids);
            vacpi.processors_kept += processor ? 1 : 0;
            bool vista = from_vista_on(node);
            if (vista) {
                const char *path = acpi_path(node);
                printf(
                    "Guest DSDT: %s is there only for OSes that answer _OSI (\"" OSI_VISTA "\"), "
                    "as Windows Vista does: it takes an interrupt outside the host bridge, which "
                    "stops Windows XP's ACPI driver with 0x7E\n",
                    path
                );
                acpi_path_free(path);
            }
            target_add(node);
            aml_begin(a, AML_DEVICE);
            emit_seg(a, name.text);
            emit_children(a, node, processor);
            uint32_t uid;
            if (!child_named(node, "_UID") && uid_given(node, &uid)) {
                aml_name_int(a, "_UID", uid);
            }
            if (vista && !child_named(node, "_STA")) {
                emit_sta_from_vista(a, NULL);
            }
            if (node == vacpi.primary) {
                for (size_t i = 0; i < vacpi.merged_count; i++) {
                    emit_merged(a, &vacpi.merged[i]);
                }
            }
            if (crs_replaced(node) && child_named(node, "_CRS")) {
                emit_crs(a, node);
            }
            if (child_named(node, "_PRT")) {
                emit_prt(a, node);
            }
            aml_end(a);
            return;
        }
        case UACPI_OBJECT_PROCESSOR: {
            uacpi_processor_info info = { 0 };
            if (uacpi_eval(node, NULL, NULL, &obj) == UACPI_STATUS_OK && obj != NULL) {
                uacpi_object_get_processor_info(obj, &info);
                uacpi_object_unref(obj);
            }
            target_add(node);
            aml_begin(a, AML_PROCESSOR);
            emit_seg(a, name.text);
            aml_byte(a, info.id);
            aml_dword(a, 0);
            aml_byte(a, 0);
            emit_children(a, node, true);
            aml_end(a);
            return;
        }
        case UACPI_OBJECT_POWER_RESOURCE: {
            uacpi_power_resource_info info = { 0 };
            if (uacpi_eval(node, NULL, NULL, &obj) == UACPI_STATUS_OK && obj != NULL) {
                uacpi_object_get_power_resource_info(obj, &info);
                uacpi_object_unref(obj);
            }
            aml_begin(a, AML_POWER_RESOURCE);
            emit_seg(a, name.text);
            aml_byte(a, info.system_level);
            aml_word(a, info.resource_order);
            emit_children(a, node, false);
            aml_end(a);
            return;
        }
        case UACPI_OBJECT_THERMAL_ZONE: {
            target_add(node);
            aml_begin(a, AML_THERMAL_ZONE);
            emit_seg(a, name.text);
            emit_children(a, node, false);
            aml_end(a);
            return;
        }
        case UACPI_OBJECT_METHOD: {
            emit_method(a, node, name.text, in_processor);
            return;
        }
        case UACPI_OBJECT_INTEGER:
        case UACPI_OBJECT_STRING:
        case UACPI_OBJECT_BUFFER:
        case UACPI_OBJECT_PACKAGE: {
            if (in_processor && name_in(name.text, left_out_processor)) {
                return;
            }
            if (in_processor && name_in(name.text, processor_live)) {
                emit_live(a, node, name.text);
                return;
            }
            // The firmware changes a processor's _PPC and _TPC as it limits
            // the P-states and T-states, then notifies the processor, so the
            // guest reads them anew each time.
            bool limit = memcmp(name.text, "_PPC", 4) == 0
                      || (memcmp(name.text, "_TPC", 4) == 0
                       && processor_ptc_usable(uacpi_namespace_node_parent(node)));
            if (in_processor && limit) {
                emit_call_stub(a, name.text, method_add(node, 0), 0);
                return;
            }
            if (in_processor && memcmp(name.text, "_TPC", 4) == 0) {
                return;
            }
            emit_name(a, node, name.text);
            return;
        }
        default: {
            // Regions, fields, mutexes, and events stay the firmware's.
            return;
        }
    }
}

static void emit_children(struct aml *a, uacpi_namespace_node *parent, bool in_processor) {
    uacpi_namespace_node *iter = NULL;
    while (uacpi_namespace_node_next(parent, &iter) == UACPI_STATUS_OK) {
        emit_object(a, iter, in_processor);
    }
}

// The objects that the guest has in its namespace's scopes, as below a device
// whose scope it does not have.
#define SCOPE_TYPES \
    (UACPI_OBJECT_DEVICE_BIT | UACPI_OBJECT_PROCESSOR_BIT | UACPI_OBJECT_POWER_RESOURCE_BIT \
   | UACPI_OBJECT_THERMAL_ZONE_BIT)

static void emit_scopes(struct aml *a, uacpi_namespace_node *parent) {
    uacpi_namespace_node *iter = NULL;
    while (uacpi_namespace_node_next_typed(parent, &iter, SCOPE_TYPES) == UACPI_STATUS_OK) {
        emit_object(a, iter, false);
    }
}

static bool root_left_out(const char name[static 4]) {
    return memcmp(name, "_GPE", 4) == 0 || memcmp(name, "_GL_", 4) == 0
        || memcmp(name, "_OSI", 4) == 0 || memcmp(name, "_OS_", 4) == 0
        || memcmp(name, "_REV", 4) == 0;
}

static bool root_scope(const char name[static 4]) {
    return memcmp(name, "_SB_", 4) == 0 || memcmp(name, "_TZ_", 4) == 0
        || memcmp(name, "_PR_", 4) == 0 || memcmp(name, "_SI_", 4) == 0;
}

// The root's children: the predefined scopes as scopes, the rest as objects.
static void emit_root(struct aml *a) {
    uacpi_namespace_node *root = uacpi_namespace_root();
    uacpi_namespace_node *iter = NULL;
    while (uacpi_namespace_node_next(root, &iter) == UACPI_STATUS_OK) {
        uacpi_object_name name = uacpi_namespace_node_name(iter);
        if (root_left_out(name.text)) {
            continue;
        }
        if (root_scope(name.text)) {
            if (memcmp(name.text, "_SB_", 4) == 0 || memcmp(name.text, "_TZ_", 4) == 0) {
                target_add(iter);
            }
            aml_begin(a, AML_SCOPE);
            aml_byte(a, AML_ROOT_CHAR);
            emit_seg(a, name.text);
            emit_children(a, iter, false);
            aml_end(a);
            continue;
        }
        emit_object(a, iter, false);
    }
}

static void device_add(uacpi_namespace_node *node) {
    vacpi.devices = heap_grow(
        vacpi.devices, vacpi.device_count, &vacpi.device_capacity, sizeof(*vacpi.devices), 64
    );
    vacpi.devices[vacpi.device_count++] = node;
}

static void uid_device_add(uacpi_namespace_node *node) {
    uacpi_id_string *hid = NULL;
    uacpi_pnp_id_list *cids = NULL;
    if (uacpi_eval_hid(node, &hid) != UACPI_STATUS_OK) {
        hid = NULL;
    }
    if (uacpi_eval_cid(node, &cids) != UACPI_STATUS_OK) {
        cids = NULL;
    } else if (cids->num_ids == 0) {
        uacpi_free_pnp_id_list(cids);
        cids = NULL;
    }
    if (hid == NULL && cids == NULL) {
        return;
    }
    vacpi.uid_devices = heap_grow(
        vacpi.uid_devices, vacpi.uid_device_count, &vacpi.uid_device_capacity,
        sizeof(struct uid_device), 64
    );
    struct uid_device *d = &vacpi.uid_devices[vacpi.uid_device_count++];
    *d = (struct uid_device){ .node = node, .hid = hid, .cids = cids };
    if (uacpi_eval_uid(node, &d->uid) != UACPI_STATUS_OK) {
        d->uid = NULL;
    }
}

// The PCI interrupt links and legacy devices that ReBIOS gives the guest are
// the only ones it has of their IDs, the firmware's left out, so its mailbox
// is the one device of its own that shares an ID with the firmware's.
static void uid_device_add_own(const char *path, const char *hid, uint32_t uid) {
    vacpi.uid_devices = heap_grow(
        vacpi.uid_devices, vacpi.uid_device_count, &vacpi.uid_device_capacity,
        sizeof(struct uid_device), 64
    );
    struct uid_device *d = &vacpi.uid_devices[vacpi.uid_device_count++];
    *d = (struct uid_device){ .own_path = path, .own_hid = hid };
    snprintf(d->own_uid, sizeof(d->own_uid), "%u", (unsigned int)uid);
}

static void uid_collect_children(uacpi_namespace_node *parent);

// The devices emit_object() gives the guest, in its order. Collect their
// IDs too, but for processors, which keep the _UIDs that the MADT gives them.
static void uid_collect(uacpi_namespace_node *node) {
    uacpi_object_type type;
    if (uacpi_namespace_node_is_alias(node)
     || uacpi_namespace_node_type(node, &type) != UACPI_STATUS_OK) {
        return;
    }
    if (type == UACPI_OBJECT_PROCESSOR || type == UACPI_OBJECT_POWER_RESOURCE
     || type == UACPI_OBJECT_THERMAL_ZONE) {
        uid_collect_children(node);
        return;
    }
    if (type != UACPI_OBJECT_DEVICE) {
        return;
    }
    uint8_t id;
    switch (device_fate(node, &id)) {
        case DEVICE_LEFT_OUT: {
            return;
        }
        case DEVICE_SCOPE: {
            uacpi_namespace_node *iter = NULL;
            while (uacpi_namespace_node_next_typed(node, &iter, SCOPE_TYPES) == UACPI_STATUS_OK) {
                uid_collect(iter);
            }
            return;
        }
        case DEVICE_PROCESSOR_OBJECT: {
            uid_collect_children(node);
            return;
        }
        default: {
            break;
        }
    }
    device_add(node);
    if (!uacpi_device_matches_pnp_id(node, processor_device_ids)) {
        uid_device_add(node);
    }
    uid_collect_children(node);
    if (node == vacpi.primary) {
        for (size_t i = 0; i < vacpi.merged_count; i++) {
            device_add(vacpi.merged[i].node);
            uid_collect_children(vacpi.merged[i].node);
        }
    }
}

static void uid_collect_children(uacpi_namespace_node *parent) {
    uacpi_namespace_node *iter = NULL;
    while (uacpi_namespace_node_next(parent, &iter) == UACPI_STATUS_OK) {
        uid_collect(iter);
    }
}

static void uid_collect_root(void) {
    uacpi_namespace_node *root = uacpi_namespace_root();
    uacpi_namespace_node *iter = NULL;
    while (uacpi_namespace_node_next(root, &iter) == UACPI_STATUS_OK) {
        uacpi_object_name name = uacpi_namespace_node_name(iter);
        if (root_left_out(name.text)) {
            continue;
        }
        if (root_scope(name.text)) {
            uid_collect_children(iter);
        } else {
            uid_collect(iter);
        }
    }
}

// Whether a device that shares an ID with the one at the index has the _UID,
// as a number and as text, given it or its own, which those after the index
// are yet to be given.
static bool uid_used(size_t index, uint32_t number, const char *text) {
    const struct uid_device *d = &vacpi.uid_devices[index];
    for (size_t i = 0; i < vacpi.uid_device_count; i++) {
        const struct uid_device *other = &vacpi.uid_devices[i];
        if (i == index || uid_shared_id(d, other) == NULL) {
            continue;
        }
        if (other->given && i < index && other->given_uid == number) {
            return true;
        }
        if (!other->given && uid_text(other) != NULL && same_text(uid_text(other), text)) {
            return true;
        }
    }
    return false;
}

static void uid_give(size_t index) {
    struct uid_device *d = &vacpi.uid_devices[index];
    char text[UID_TEXT];
    for (size_t number = 0; ; number++) {
        snprintf(text, sizeof(text), "%zu", number);
        if (!uid_used(index, (uint32_t)number, text)) {
            d->given_uid = (uint32_t)number;
            break;
        }
    }
    // The device that kept the _UID it had, or else one it shares an ID with.
    const struct uid_device *other = NULL;
    for (size_t i = 0; i < index && uid_text(d) != NULL && other == NULL; i++) {
        const struct uid_device *o = &vacpi.uid_devices[i];
        if (!o->given && uid_shared_id(d, o) != NULL && uid_text(o) != NULL
         && same_text(uid_text(o), uid_text(d))) {
            other = o;
        }
    }
    for (size_t i = 0; i < vacpi.uid_device_count && other == NULL; i++) {
        if (i != index && uid_shared_id(d, &vacpi.uid_devices[i]) != NULL) {
            other = &vacpi.uid_devices[i];
        }
    }
    const char *path = d->node != NULL ? acpi_path(d->node) : d->own_path;
    const char *other_path = other->node != NULL ? acpi_path(other->node) : other->own_path;
    if (uid_text(d) != NULL) {
        printf(
            "Guest DSDT: %s gets _UID %u, as its _UID %s is that of %s, which shares %s with it\n",
            path, (unsigned int)d->given_uid, uid_text(d), other_path, uid_shared_id(d, other)
        );
    } else {
        printf(
            "Guest DSDT: %s gets _UID %u, as it has none and shares %s with %s\n",
            path, (unsigned int)d->given_uid, uid_shared_id(d, other), other_path
        );
    }
    if (d->node != NULL) {
        acpi_path_free(path);
    }
    if (other->node != NULL) {
        acpi_path_free(other_path);
    }
}

// Gives a _UID to each device that shares an ID with another and has none, or
// has the one that a device before it with that ID kept: the smallest number
// that no device with any of its IDs has.
static void uid_plan(void) {
    struct uid_device *devices = vacpi.uid_devices;
    size_t count = vacpi.uid_device_count;
    for (size_t i = 0; i < count; i++) {
        const char *uid = uid_text(&devices[i]);
        bool shares = false;
        bool taken = false;
        for (size_t j = 0; j < count; j++) {
            if (j == i || uid_shared_id(&devices[i], &devices[j]) == NULL) {
                continue;
            }
            shares = true;
            const char *other = uid_text(&devices[j]);
            if (j < i && !devices[j].given && uid != NULL && other != NULL
             && same_text(uid, other)) {
                taken = true;
            }
        }
        devices[i].given = shares && (uid == NULL || taken);
    }
    for (size_t i = 0; i < count; i++) {
        if (devices[i].given) {
            uid_give(i);
        }
    }
}

static void uid_devices_free(void) {
    for (size_t i = 0; i < vacpi.uid_device_count; i++) {
        struct uid_device *d = &vacpi.uid_devices[i];
        uacpi_free_id_string(d->hid);
        uacpi_free_pnp_id_list(d->cids);
        uacpi_free_id_string(d->uid);
    }
    vacpi.uid_device_count = 0;
}

// Store (Field, Local) and friends, by name.
static void store_names(struct aml *a, const char *src, size_t local) {
    aml_op(a, AML_STORE);
    aml_name(a, src);
    aml_local(a, local);
}

static void store_int_name(struct aml *a, uint32_t value, const char *dst) {
    aml_op(a, AML_STORE);
    aml_int(a, value);
    aml_name(a, dst);
}

// If (LEqual (Local, value)) {, closed by aml_end().
static void if_local_equals(struct aml *a, size_t local, uint32_t value) {
    aml_begin(a, AML_IF);
    aml_op(a, AML_LEQUAL);
    aml_local(a, local);
    aml_int(a, value);
}

// Index (Local, Add (Local, offset)): a byte of a buffer, as a target.
static void byte_at(struct aml *a, size_t buffer, size_t base, size_t offset) {
    aml_op(a, AML_INDEX);
    aml_local(a, buffer);
    aml_op(a, AML_ADD);
    aml_local(a, base);
    aml_int(a, offset);
    aml_byte(a, AML_ZERO);
    aml_byte(a, AML_ZERO);
}

// If (LGreater (Local, value)) {, closed by aml_end().
static void if_local_above(struct aml *a, size_t local, uint32_t value) {
    aml_begin(a, AML_IF);
    aml_op(a, AML_LGREATER);
    aml_local(a, local);
    aml_int(a, value);
}

// Store (value, Local).
static void store_int_local(struct aml *a, uint32_t value, size_t local) {
    aml_op(a, AML_STORE);
    aml_int(a, value);
    aml_local(a, local);
}

// The bytes a package element's data takes in SERP's serialisation, into
// Local6, Local4 holding the element and Local5 its type, which becomes
// TYPE_REFUSED for one it cannot carry: a string of more than MSCR holds, a
// buffer or package of more than an element's length takes, and what is not an
// integer, string, buffer, or package. Vista's interpreter counts an empty
// string as one less than none.
static void emit_element_size(struct aml *a) {
    store_int_local(a, 0, 6);
    if_local_equals(a, 5, TYPE_INTEGER);
    store_int_local(a, 4, 6);
    aml_end(a);
    if_local_equals(a, 5, TYPE_STRING);
    {
        aml_op(a, AML_STORE);
        aml_op(a, AML_SIZE_OF);
        aml_local(a, 4);
        aml_local(a, 6);
        if_local_equals(a, 6, UINT32_MAX);
        store_int_local(a, 0, 6);
        aml_end(a);
        if_local_above(a, 6, MBX_SCRATCH_SIZE);
        store_int_local(a, 0, 6);
        store_int_local(a, TYPE_REFUSED, 5);
        aml_end(a);
    }
    aml_end(a);
    if_local_equals(a, 5, TYPE_BUFFER);
    {
        aml_op(a, AML_STORE);
        aml_op(a, AML_SIZE_OF);
        aml_local(a, 4);
        aml_local(a, 6);
        if_local_above(a, 6, 0xffff);
        store_int_local(a, 0, 6);
        store_int_local(a, TYPE_REFUSED, 5);
        aml_end(a);
    }
    aml_end(a);
    if_local_equals(a, 5, TYPE_PACKAGE);
    {
        aml_op(a, AML_STORE);
        aml_name(a, "SERS");
        aml_local(a, 4);
        aml_local(a, 6);
        if_local_above(a, 6, 0xffff);
        store_int_local(a, 0, 6);
        store_int_local(a, TYPE_REFUSED, 5);
        aml_end(a);
    }
    aml_end(a);
    aml_begin(a, AML_IF);
    aml_op(a, AML_LOR);
    aml_op(a, AML_LLESS);
    aml_local(a, 5);
    aml_int(a, TYPE_INTEGER);
    aml_op(a, AML_LGREATER);
    aml_local(a, 5);
    aml_int(a, TYPE_PACKAGE);
    store_int_local(a, TYPE_REFUSED, 5);
    aml_end(a);
}

// SERS (package): the bytes of SERP's serialisation of it.
static void emit_sers(struct aml *a) {
    aml_method(a, "SERS", 1, 0);
    store_int_local(a, 4, 0);
    aml_op(a, AML_STORE);
    aml_op(a, AML_SIZE_OF);
    aml_arg(a, 0);
    aml_local(a, 1);
    store_int_local(a, 0, 2);
    aml_begin(a, AML_WHILE);
    aml_op(a, AML_LLESS);
    aml_local(a, 2);
    aml_local(a, 1);
    {
        aml_op(a, AML_STORE);
        aml_op(a, AML_DEREF_OF);
        aml_op(a, AML_INDEX);
        aml_arg(a, 0);
        aml_local(a, 2);
        aml_byte(a, AML_ZERO);
        aml_local(a, 4);
        aml_op(a, AML_STORE);
        aml_op(a, AML_OBJECT_TYPE);
        aml_local(a, 4);
        aml_local(a, 5);
        emit_element_size(a);
        aml_op(a, AML_ADD);
        aml_local(a, 0);
        aml_op(a, AML_ADD);
        aml_local(a, 6);
        aml_int(a, 4);
        aml_byte(a, AML_ZERO);
        aml_local(a, 0);
        aml_op(a, AML_INCREMENT);
        aml_local(a, 2);
    }
    aml_end(a);
    aml_op(a, AML_RETURN);
    aml_local(a, 0);
    aml_end(a);
}

// SERP (package): package arguments as their stubs pass them on, with which
// slot_object()'s package_parse() makes them again: the element count, a
// DWORD, then for each element its type, a byte, a byte of 0, its length, a
// word, then its bytes: an integer's four, a string's characters, which pass
// through MSCR as ACPI 1.0 has no conversion of a string to a buffer but a
// field's, a buffer's bytes, and a package's serialisation; TYPE_REFUSED with
// none for what it cannot carry.
static void emit_serp(struct aml *a) {
    aml_method(a, "SERP", 1, 0);
    aml_op(a, AML_STORE);
    aml_begin(a, AML_BUFFER);
    aml_name(a, "SERS");
    aml_arg(a, 0);
    aml_end(a);
    aml_local(a, 0);
    aml_op(a, AML_STORE);
    aml_op(a, AML_SIZE_OF);
    aml_arg(a, 0);
    aml_local(a, 1);
    // MAX_PACKAGE elements at most, in the count's first byte.
    aml_op(a, AML_STORE);
    aml_local(a, 1);
    aml_op(a, AML_INDEX);
    aml_local(a, 0);
    aml_int(a, 0);
    aml_byte(a, AML_ZERO);
    store_int_local(a, 4, 3);
    store_int_local(a, 0, 2);
    aml_begin(a, AML_WHILE);
    aml_op(a, AML_LLESS);
    aml_local(a, 2);
    aml_local(a, 1);
    {
        aml_op(a, AML_STORE);
        aml_op(a, AML_DEREF_OF);
        aml_op(a, AML_INDEX);
        aml_arg(a, 0);
        aml_local(a, 2);
        aml_byte(a, AML_ZERO);
        aml_local(a, 4);
        aml_op(a, AML_STORE);
        aml_op(a, AML_OBJECT_TYPE);
        aml_local(a, 4);
        aml_local(a, 5);
        emit_element_size(a);
        aml_op(a, AML_STORE);
        aml_local(a, 5);
        byte_at(a, 0, 3, 0);
        aml_op(a, AML_STORE);
        aml_op(a, AML_AND);
        aml_local(a, 6);
        aml_int(a, 0xff);
        aml_byte(a, AML_ZERO);
        byte_at(a, 0, 3, 2);
        aml_op(a, AML_STORE);
        aml_op(a, AML_SHIFT_RIGHT);
        aml_local(a, 6);
        aml_int(a, 8);
        aml_byte(a, AML_ZERO);
        byte_at(a, 0, 3, 3);
        if_local_equals(a, 5, TYPE_INTEGER);
        for (size_t i = 0; i < 4; i++) {
            aml_op(a, AML_STORE);
            aml_op(a, AML_AND);
            aml_op(a, AML_SHIFT_RIGHT);
            aml_local(a, 4);
            aml_int(a, 8 * i);
            aml_byte(a, AML_ZERO);
            aml_int(a, 0xff);
            aml_byte(a, AML_ZERO);
            byte_at(a, 0, 3, 4 + i);
        }
        aml_end(a);
        aml_begin(a, AML_ELSE);
        {
            // The element's data as a buffer, into Local4.
            if_local_equals(a, 5, TYPE_STRING);
            if_local_above(a, 6, 0);
            aml_op(a, AML_STORE);
            aml_local(a, 4);
            aml_name(a, "MSCR");
            store_names(a, "MSCR", 4);
            aml_end(a);
            aml_end(a);
            if_local_equals(a, 5, TYPE_PACKAGE);
            aml_op(a, AML_STORE);
            aml_name(a, "SERP");
            aml_local(a, 4);
            aml_local(a, 4);
            aml_end(a);
            store_int_local(a, 0, 7);
            aml_begin(a, AML_WHILE);
            aml_op(a, AML_LLESS);
            aml_local(a, 7);
            aml_local(a, 6);
            aml_op(a, AML_STORE);
            aml_op(a, AML_DEREF_OF);
            aml_op(a, AML_INDEX);
            aml_local(a, 4);
            aml_local(a, 7);
            aml_byte(a, AML_ZERO);
            aml_op(a, AML_INDEX);
            aml_local(a, 0);
            aml_op(a, AML_ADD);
            aml_op(a, AML_ADD);
            aml_local(a, 3);
            aml_int(a, 4);
            aml_byte(a, AML_ZERO);
            aml_local(a, 7);
            aml_byte(a, AML_ZERO);
            aml_byte(a, AML_ZERO);
            aml_op(a, AML_INCREMENT);
            aml_local(a, 7);
            aml_end(a);
        }
        aml_end(a);
        aml_op(a, AML_ADD);
        aml_local(a, 3);
        aml_op(a, AML_ADD);
        aml_local(a, 6);
        aml_int(a, 4);
        aml_byte(a, AML_ZERO);
        aml_local(a, 3);
        aml_op(a, AML_INCREMENT);
        aml_local(a, 2);
    }
    aml_end(a);
    aml_op(a, AML_RETURN);
    aml_local(a, 0);
    aml_end(a);
}

// MTAK (object, slot): an argument of more than its slot holds, into MBX_BIG
// for the hypervisor to take out, where it holds it.
static void emit_mtak(struct aml *a) {
    aml_method(a, "MTAK", 2, 0);
    aml_begin(a, AML_IF);
    aml_op(a, AML_LNOT);
    aml_op(a, AML_LGREATER);
    aml_op(a, AML_SIZE_OF);
    aml_arg(a, 0);
    aml_int(a, MBX_BIG_SIZE);
    aml_op(a, AML_STORE);
    aml_arg(a, 0);
    aml_name(a, "MBIG");
    aml_op(a, AML_STORE);
    aml_arg(a, 1);
    aml_name(a, "MIDX");
    store_int_name(a, FUNCTION_TAKE, "MFUN");
    store_int_name(a, MAILBOX_RING, "DOOR");
    aml_end(a);
    aml_end(a);
}

static void slot_name(char out[static 5], size_t slot, char kind) {
    out[0] = 'S';
    out[1] = (char)('0' + slot);
    out[2] = kind;
    switch (kind) {
        case 'D': {
            out[3] = 'T';
            break;
        }
        case 'L':
        case 'I': {
            out[3] = 'N';
            break;
        }
        default: {
            out[3] = 'Y';
            break;
        }
    }
    out[4] = '\0';
}

// PUTA (slot, object): an argument into its slot.
static void emit_puta(struct aml *a) {
    aml_method(a, "PUTA", 2, 0);
    aml_op(a, AML_STORE);
    aml_op(a, AML_OBJECT_TYPE);
    aml_arg(a, 1);
    aml_local(a, 0);
    for (size_t slot = 0; slot < MBX_SLOT_COUNT; slot++) {
        char type[5];
        char length[5];
        char integer[5];
        char data[5];
        slot_name(type, slot, 'T');
        slot_name(length, slot, 'L');
        slot_name(integer, slot, 'I');
        slot_name(data, slot, 'D');
        aml_begin(a, AML_IF);
        aml_op(a, AML_LEQUAL);
        aml_arg(a, 0);
        aml_int(a, slot);
        aml_op(a, AML_STORE);
        aml_local(a, 0);
        aml_name(a, type);
        if_local_equals(a, 0, TYPE_INTEGER);
        aml_op(a, AML_STORE);
        aml_arg(a, 1);
        aml_name(a, integer);
        aml_end(a);
        aml_begin(a, AML_IF);
        aml_op(a, AML_LOR);
        aml_op(a, AML_LEQUAL);
        aml_local(a, 0);
        aml_int(a, TYPE_STRING);
        aml_op(a, AML_LEQUAL);
        aml_local(a, 0);
        aml_int(a, TYPE_BUFFER);
        aml_op(a, AML_STORE);
        aml_op(a, AML_SIZE_OF);
        aml_arg(a, 1);
        aml_local(a, 1);
        // A driver's empty string has no data, not even its terminator:
        // Windows Vista's interpreter counts it as one less than none, and
        // faults on storing it to a field.
        aml_begin(a, AML_IF);
        aml_op(a, AML_LEQUAL);
        aml_local(a, 1);
        aml_int(a, UINT32_MAX);
        aml_op(a, AML_STORE);
        aml_int(a, 0);
        aml_local(a, 1);
        aml_end(a);
        aml_op(a, AML_STORE);
        aml_local(a, 1);
        aml_name(a, length);
        if_local_above(a, 1, MBX_SLOT_DATA_SIZE);
        aml_name(a, "MTAK");
        aml_arg(a, 1);
        aml_int(a, slot);
        aml_end(a);
        aml_begin(a, AML_ELSE);
        if_local_above(a, 1, 0);
        aml_op(a, AML_STORE);
        aml_arg(a, 1);
        aml_name(a, data);
        aml_end(a);
        aml_end(a);
        aml_end(a);
        if_local_equals(a, 0, TYPE_PACKAGE);
        aml_op(a, AML_STORE);
        aml_name(a, "SERP");
        aml_arg(a, 1);
        aml_local(a, 2);
        aml_op(a, AML_STORE);
        aml_op(a, AML_SIZE_OF);
        aml_local(a, 2);
        aml_local(a, 1);
        aml_op(a, AML_STORE);
        aml_local(a, 1);
        aml_name(a, length);
        if_local_above(a, 1, MBX_SLOT_DATA_SIZE);
        aml_name(a, "MTAK");
        aml_local(a, 2);
        aml_int(a, slot);
        aml_end(a);
        aml_begin(a, AML_ELSE);
        aml_op(a, AML_STORE);
        aml_local(a, 2);
        aml_name(a, data);
        aml_end(a);
        aml_end(a);
        aml_end(a);
    }
    aml_end(a);
}

// RRES (): the result the firmware's method gave, which the hypervisor put in
// the mailbox: an integer, a string, made a character at a time as ACPI 1.0
// has no conversion to one, a buffer, or nothing.
static void emit_rres(struct aml *a) {
    aml_method(a, "RRES", 0, 0);
    store_names(a, "MRTY", 0);
    if_local_equals(a, 0, TYPE_INTEGER);
    aml_op(a, AML_RETURN);
    aml_name(a, "MRIN");
    aml_end(a);

    store_names(a, "MRLN", 1);
    if_local_above(a, 1, MBX_RDATA_SIZE);
    store_names(a, "MRBG", 3);
    aml_end(a);
    aml_begin(a, AML_ELSE);
    store_names(a, "MRDT", 3);
    aml_end(a);
    aml_op(a, AML_STORE);
    aml_int(a, 0);
    aml_local(a, 4);

    if_local_equals(a, 0, TYPE_BUFFER);
    aml_op(a, AML_STORE);
    aml_begin(a, AML_BUFFER);
    aml_local(a, 1);
    aml_end(a);
    aml_local(a, 2);
    aml_begin(a, AML_WHILE);
    aml_op(a, AML_LLESS);
    aml_local(a, 4);
    aml_local(a, 1);
    aml_op(a, AML_STORE);
    aml_op(a, AML_DEREF_OF);
    aml_op(a, AML_INDEX);
    aml_local(a, 3);
    aml_local(a, 4);
    aml_byte(a, AML_ZERO);
    aml_op(a, AML_INDEX);
    aml_local(a, 2);
    aml_local(a, 4);
    aml_byte(a, AML_ZERO);
    aml_op(a, AML_INCREMENT);
    aml_local(a, 4);
    aml_end(a);
    aml_op(a, AML_RETURN);
    aml_local(a, 2);
    aml_end(a);

    if_local_equals(a, 0, TYPE_STRING);
    aml_op(a, AML_STORE);
    aml_string(a, "", 0);
    aml_local(a, 2);
    aml_begin(a, AML_WHILE);
    aml_op(a, AML_LLESS);
    aml_local(a, 4);
    aml_local(a, 1);
    aml_op(a, AML_STORE);
    aml_op(a, AML_DEREF_OF);
    aml_op(a, AML_INDEX);
    aml_local(a, 3);
    aml_local(a, 4);
    aml_byte(a, AML_ZERO);
    aml_local(a, 5);
    // Printable ASCII only, the rest becoming spaces.
    aml_begin(a, AML_IF);
    aml_op(a, AML_LOR);
    aml_op(a, AML_LLESS);
    aml_local(a, 5);
    aml_int(a, 0x20);
    aml_op(a, AML_LGREATER);
    aml_local(a, 5);
    aml_int(a, 0x7e);
    aml_op(a, AML_STORE);
    aml_int(a, 0x20);
    aml_local(a, 5);
    aml_end(a);
    aml_op(a, AML_CONCAT);
    aml_local(a, 2);
    aml_op(a, AML_DEREF_OF);
    aml_op(a, AML_INDEX);
    aml_name(a, "CHRS");
    aml_op(a, AML_SUBTRACT);
    aml_local(a, 5);
    aml_int(a, 0x20);
    aml_byte(a, AML_ZERO);
    aml_byte(a, AML_ZERO);
    aml_local(a, 2);
    aml_op(a, AML_INCREMENT);
    aml_local(a, 4);
    aml_end(a);
    aml_op(a, AML_RETURN);
    aml_local(a, 2);
    aml_end(a);

    if_local_equals(a, 0, TYPE_PACKAGE);
    aml_op(a, AML_RETURN);
    aml_begin(a, AML_PACKAGE);
    aml_byte(a, 0);
    aml_end(a);
    aml_end(a);

    aml_return_int(a, 0);
    aml_end(a);
}

// RPKG (Count): an empty package of Count elements, up to ACPI 1.0's 255, made
// by a branch per count, as ACPI 1.0 has no package of a size known only at
// run time.
static void emit_rpkg(struct aml *a) {
    aml_method(a, "RPKG", 1, 0);
    for (size_t count = 0; count < MAX_PACKAGE; count++) {
        aml_begin(a, AML_IF);
        aml_op(a, AML_LEQUAL);
        aml_arg(a, 0);
        aml_int(a, (uint32_t)count);
        aml_op(a, AML_RETURN);
        aml_begin(a, AML_PACKAGE);
        aml_byte(a, (uint8_t)count);
        aml_end(a);
        aml_end(a);
    }
    aml_op(a, AML_RETURN);
    aml_begin(a, AML_PACKAGE);
    aml_byte(a, MAX_PACKAGE);
    aml_end(a);
    aml_end(a);
}

// While (LLess (Local, Local)) {, closed by aml_end().
static void while_below(struct aml *a, size_t local, size_t limit) {
    aml_begin(a, AML_WHILE);
    aml_op(a, AML_LLESS);
    aml_local(a, local);
    aml_local(a, limit);
}

// Store (RPKG (Local), Local).
static void store_package(struct aml *a, size_t count, size_t local) {
    aml_op(a, AML_STORE);
    aml_name(a, "RPKG");
    aml_local(a, count);
    aml_local(a, local);
}

// RBLD (): the package that the firmware's method gave, as RCAL just reported
// it, rebuilt element by element through GELT, with the packages in it.
static void emit_rbld(struct aml *a) {
    aml_method(a, "RBLD", 0, 0);
    store_names(a, "MRLN", 0);
    store_package(a, 0, 1);
    aml_op(a, AML_STORE);
    aml_int(a, 0);
    aml_local(a, 2);
    while_below(a, 2, 0);
    aml_op(a, AML_STORE);
    aml_name(a, "GELT");
    aml_local(a, 2);
    aml_int(a, ELEMENT_NONE);
    aml_local(a, 3);

    aml_begin(a, AML_IF);
    aml_op(a, AML_LEQUAL);
    aml_name(a, "MRTY");
    aml_int(a, TYPE_PACKAGE);
    store_names(a, "MRLN", 4);
    store_package(a, 4, 3);
    aml_op(a, AML_STORE);
    aml_int(a, 0);
    aml_local(a, 5);
    while_below(a, 5, 4);
    aml_op(a, AML_STORE);
    aml_name(a, "GELT");
    aml_local(a, 2);
    aml_local(a, 5);
    aml_op(a, AML_INDEX);
    aml_local(a, 3);
    aml_local(a, 5);
    aml_byte(a, AML_ZERO);
    aml_op(a, AML_INCREMENT);
    aml_local(a, 5);
    aml_end(a);
    aml_end(a);

    aml_op(a, AML_STORE);
    aml_local(a, 3);
    aml_op(a, AML_INDEX);
    aml_local(a, 1);
    aml_local(a, 2);
    aml_byte(a, AML_ZERO);
    aml_op(a, AML_INCREMENT);
    aml_local(a, 2);
    aml_end(a);
    aml_op(a, AML_RETURN);
    aml_local(a, 1);
    aml_end(a);
}

static void emit_rcal(struct aml *a) {
    aml_method(a, "RCAL", 2, 0);
    aml_op(a, AML_STORE);
    aml_arg(a, 0);
    aml_name(a, "MIDX");
    aml_op(a, AML_STORE);
    aml_arg(a, 1);
    aml_name(a, "MARC");
    store_int_name(a, FUNCTION_CALL, "MFUN");
    store_int_name(a, MAILBOX_RING, "DOOR");
    // The call's status, which the element fetches of a package overwrite.
    aml_op(a, AML_STORE);
    aml_name(a, "MSTA");
    aml_name(a, "MCST");
    // A package comes back element by element.
    aml_begin(a, AML_IF);
    aml_op(a, AML_LEQUAL);
    aml_name(a, "MRTY");
    aml_int(a, TYPE_PACKAGE);
    aml_op(a, AML_RETURN);
    aml_name(a, "RBLD");
    aml_end(a);
    aml_op(a, AML_RETURN);
    aml_name(a, "RRES");
    aml_end(a);

    aml_method(a, "GELT", 2, 0);
    aml_op(a, AML_STORE);
    aml_op(a, AML_OR);
    aml_arg(a, 0);
    aml_op(a, AML_SHIFT_LEFT);
    aml_arg(a, 1);
    aml_int(a, 16);
    aml_byte(a, AML_ZERO);
    aml_byte(a, AML_ZERO);
    aml_name(a, "MELT");
    store_int_name(a, FUNCTION_ELEMENT, "MFUN");
    store_int_name(a, MAILBOX_RING, "DOOR");
    aml_op(a, AML_RETURN);
    aml_name(a, "RRES");
    aml_end(a);

    aml_method(a, "CALL", 2 + CALL_ARGS, 0);
    aml_op(a, AML_ACQUIRE);
    aml_name(a, "MBXM");
    aml_word(a, 0xffff);
    for (size_t k = 0; k < CALL_ARGS; k++) {
        aml_begin(a, AML_IF);
        aml_op(a, AML_LGREATER);
        aml_arg(a, 1);
        aml_int(a, k);
        aml_name(a, "PUTA");
        aml_int(a, k);
        aml_arg(a, 2 + k);
        aml_end(a);
    }
    aml_op(a, AML_STORE);
    aml_name(a, "RCAL");
    aml_arg(a, 0);
    aml_arg(a, 1);
    aml_local(a, 0);
    store_names(a, "MCST", 1);
    aml_op(a, AML_RELEASE);
    aml_name(a, "MBXM");
    fail_if(a, 1);
    aml_op(a, AML_RETURN);
    aml_local(a, 0);
    aml_end(a);
}

// The ISA IRQs of a device's IRQ and Extended Interrupt descriptors.
static uacpi_iteration_decision isa_irqs(void *user, uacpi_resource *r) {
    uint32_t *irqs = user;
    if (r->type == UACPI_RESOURCE_TYPE_IRQ) {
        for (size_t i = 0; i < r->irq.num_irqs; i++) {
            *irqs |= (uint32_t)1 << r->irq.irqs[i];
        }
    } else if (r->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
        for (size_t i = 0; i < r->extended_irq.num_irqs; i++) {
            int irq = irq_isa_irq(r->extended_irq.irqs[i]);
            if (irq >= 0) {
                *irqs |= (uint32_t)1 << irq;
            }
        }
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static uacpi_iteration_decision hpet_irqs(
    void *user,
    uacpi_namespace_node *node,
    uacpi_u32 depth
) {
    (void)depth;
    uacpi_for_each_device_resource(node, "_CRS", isa_irqs, user);
    return UACPI_ITERATION_DECISION_CONTINUE;
}

// Puts a legacy device's resources without the ISA IRQs in taken into a, or
// only sizes them where a is NULL, adding the IRQs it leaves out to left_out
// where that is not NULL; an IRQ descriptor left with none goes. Returns their
// size.
static size_t put_crs_without(
    struct aml *a,
    const uint8_t *crs,
    size_t size,
    uint32_t taken,
    uint32_t *left_out
) {
    size_t out = 0;
    uint32_t left = (uint32_t)size;
    while (left != 0) {
        size_t n = resource_size(crs, left);
        if ((crs[0] & ACPI_LARGE_ITEM) != 0
         || crs[0] >> ACPI_SMALL_ITEM_NAME_IDX != ACPI_RESOURCE_IRQ) {
            if (a != NULL) {
                aml_bytes(a, crs, n);
            }
            out += n;
        } else {
            uint32_t irqs = (uint32_t)le(crs + 1, 2);
            if (left_out != NULL) {
                *left_out |= irqs & taken;
            }
            if ((irqs & ~taken) != 0) {
                if (a != NULL) {
                    aml_byte(a, crs[0]);
                    aml_word(a, (uint16_t)(irqs & ~taken));
                    aml_bytes(a, crs + 3, n - 3);
                }
                out += n;
            }
        }
        crs += n;
        left -= (uint32_t)n;
    }
    return out;
}

static void emit_legacy_device(struct aml *a, const struct legacy_device *d, uint32_t taken) {
    uint32_t left_out = 0;
    size_t size = put_crs_without(NULL, d->crs, d->size, taken, &left_out);
    for (size_t irq = 0; irq < 16; irq++) {
        if ((left_out & ((uint32_t)1 << irq)) != 0) {
            printf("%s: IRQ %zu left to the HPET, which claims it\n", d->name, irq);
        }
    }
    aml_begin(a, AML_DEVICE);
    aml_name(a, d->name);
    aml_name_int(a, "_HID", eisa_id(d->hid));
    aml_op(a, AML_NAME);
    aml_name(a, "_CRS");
    aml_begin(a, AML_BUFFER);
    aml_int(a, (uint32_t)size);
    put_crs_without(a, d->crs, d->size, taken, NULL);
    aml_end(a);
    aml_end(a);
}

// Whether one of a host bridge's I/O windows holds the ports from first to
// last.
struct port_range {
    uint64_t first;
    uint64_t last;
    bool routed;
};

static uacpi_iteration_decision window_has_ports(void *user, uacpi_resource *r) {
    struct port_range *range = user;
    uint64_t minimum = UINT64_MAX;
    uint64_t maximum = 0;
    if (r->type == UACPI_RESOURCE_TYPE_ADDRESS16 && r->address16.common.type == UACPI_RANGE_IO) {
        minimum = r->address16.minimum;
        maximum = r->address16.maximum;
    } else if (r->type == UACPI_RESOURCE_TYPE_ADDRESS32
            && r->address32.common.type == UACPI_RANGE_IO) {
        minimum = r->address32.minimum;
        maximum = r->address32.maximum;
    } else if (r->type == UACPI_RESOURCE_TYPE_ADDRESS64
            && r->address64.common.type == UACPI_RANGE_IO) {
        minimum = r->address64.minimum;
        maximum = r->address64.maximum;
    }
    if (minimum > range->first || maximum < range->last) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    range->routed = true;
    return UACPI_ITERATION_DECISION_BREAK;
}

static bool routes_ports(uacpi_namespace_node *bridge, uint64_t first, uint64_t last) {
    struct port_range range = { first, last, false };
    uacpi_for_each_device_resource(bridge, "_CRS", window_has_ports, &range);
    return range.routed;
}

// Whether a host bridge routes every port of a legacy device's.
static bool routes_device(uacpi_namespace_node *bridge, const struct legacy_device *d) {
    const uint8_t *p = d->crs;
    uint32_t left = (uint32_t)d->size;
    while (left != 0 && p[0] != ACPI_TAG_END) {
        size_t n = resource_size(p, left);
        if (p[0] == ACPI_TAG_IO) {
            uint64_t base = le(p + 2, 2);
            if (!routes_ports(bridge, base, base + p[7] - 1)) {
                return false;
            }
        }
        p += n;
        left -= (uint32_t)n;
    }
    return true;
}

static uacpi_namespace_node *isa_bridge_below(const struct pci_host_bridge *bridge) {
    uacpi_namespace_node *iter = NULL;
    uacpi_object_type_bits devices = UACPI_OBJECT_DEVICE_BIT;
    while (uacpi_namespace_node_next_typed(bridge->node, &iter, devices) == UACPI_STATUS_OK) {
        uint64_t adr;
        if (uacpi_eval_simple_integer(iter, "_ADR", &adr) != UACPI_STATUS_OK) {
            continue;
        }
        struct pci_cfg_addr addr = {
            bridge->segment, bridge->bus, (uint8_t)(adr >> 16), (uint8_t)adr
        };
        if (pci_cfg_read(addr, PCI_CLASS_DEVICE, 2) == PCI_CLASS_BRIDGE_ISA) {
            return iter;
        }
    }
    return NULL;
}

// Where firmware has them: a host bridge's window gives its ports to what is
// below it alone, so Windows 7 starts no device with those ports beside it.
// Returns that host bridge, or NULL where none routes them.
static uacpi_namespace_node *ps2_parent(struct path *out) {
    const struct pci_host *host = pci_host_scan();
    for (size_t i = 0; i < host->bridge_count; i++) {
        const struct pci_host_bridge *bridge = &host->bridges[i];
        if (routes_ports(bridge->node, PS2_PORT_FIRST, PS2_PORT_LAST)) {
            uacpi_namespace_node *isa = isa_bridge_below(bridge);
            uacpi_namespace_node *named = isa != NULL ? isa : bridge->node;
            return guest_path(named, out) ? bridge->node : NULL;
        }
    }
    return NULL;
}

static void emit_legacy_devices(struct aml *a) {
    // Firmware that gives its HPET the IRQs that legacy replacement takes over
    // leaves them out of the 8254's and the RTC's resources, which Windows XP
    // otherwise finds in conflict with the HPET's (Code 12).
    uint32_t taken = 0;
    if (!hpet_any_hidden()) {
        uacpi_find_devices_at(uacpi_namespace_root(), hpet_ids, hpet_irqs, &taken);
    }
    // A device whose ports the host bridge's windows leave out goes outside
    // it, as firmware has it, where Windows XP otherwise finds them not
    // available (Code 12).
    struct path parent;
    uacpi_namespace_node *bridge = ps2_parent(&parent);
    bool inside[ARRAY_COUNT(legacy_devices)];
    bool outside = false;
    for (size_t i = 0; i < ARRAY_COUNT(legacy_devices); i++) {
        inside[i] = bridge != NULL && routes_device(bridge, &legacy_devices[i]);
        if (bridge != NULL && !inside[i]) {
            printf(
                "%s: under \\_SB, as the host bridge's windows leave its ports out\n",
                legacy_devices[i].name
            );
        }
        outside = outside || !inside[i];
    }
    if (bridge != NULL) {
        aml_begin(a, AML_SCOPE);
        emit_path(a, &parent);
        for (size_t i = 0; i < ARRAY_COUNT(legacy_devices); i++) {
            if (inside[i]) {
                emit_legacy_device(a, &legacy_devices[i], taken);
            }
        }
        aml_end(a);
    }
    if (outside) {
        aml_begin(a, AML_SCOPE);
        aml_name(a, "\\_SB");
        for (size_t i = 0; i < ARRAY_COUNT(legacy_devices); i++) {
            if (!inside[i]) {
                emit_legacy_device(a, &legacy_devices[i], taken);
            }
        }
        aml_end(a);
    }
}

// A Fixed Memory32 descriptor at p, read-only unless writable (ACPI 6.6,
// 6.4.3.4); returns its size.
static size_t put_fixed_memory32(uint8_t *p, uintptr_t base, size_t size, bool writable) {
    p[0] = ACPI_TAG_FIXED_MEMORY32;
    put_le(p + 1, 9, 2);
    p[3] = writable ? MEMORY_RW : 0;
    put_le(p + 4, base, 4);
    put_le(p + 8, size, 4);
    return 12;
}

// The hypercall port, which ACPI 6.6, 6.4.2.5 describes as a 16-bit decoded
// port of its own, at p; returns its size.
static size_t put_command_port(uint8_t *p) {
    p[0] = ACPI_TAG_IO;
    p[1] = 0x01;
    put_le(p + 2, HYPERCALL_PORT, 2);
    put_le(p + 4, HYPERCALL_PORT, 2);
    p[6] = 1;
    p[7] = 1;
    return 8;
}

// The memory the guest finds at addresses of ReBIOS's own rather than in a
// BAR, and the hypercall port, as a resource list, into crs, CLAIMS_MAX bytes;
// returns its size. An OS keeps clear of such memory and ports only once a
// motherboard resource claims them. Of the block of ACPI devices' memory, for
// ACPI only what no device's _CRS claims, as those devices claim theirs, but
// all of it for the Plug and Play BIOS, which shows none of them.
#define CLAIMS_MAX (8 + 5 * 12 + 2)
static size_t claims(uint8_t *crs, bool acpi) {
    size_t size = put_command_port(crs);
    size += put_fixed_memory32(crs + size, vacpi.mailbox, MBX_SIZE, true);
    uintptr_t devices_base;
    uintptr_t devices_end;
    bool devices = acpi
                 ? devmem_spare(&devices_base, &devices_end)
                 : devmem_range(0, &devices_base, &devices_end);
    if (devices && devices_end > devices_base) {
        size += put_fixed_memory32(crs + size, devices_base, devices_end - devices_base, true);
    }
    const struct pci_plan *plan = pci_plan();
    if (plan != NULL && plan->ecam != 0) {
        size_t ecam_size = ((size_t)plan->bus_end + 1) * ONE_MIB;
        size += put_fixed_memory32(crs + size, plan->ecam, ecam_size, true);
    }
    if (plan != NULL && plan->lfb != 0) {
        size += put_fixed_memory32(crs + size, plan->lfb, vga_lfb_size(), true);
    }
    uintptr_t flash_base;
    size_t flash_size;
    if (layout_bios_flash_range(&flash_base, &flash_size)) {
        size += put_fixed_memory32(crs + size, flash_base, flash_size, false);
    }
    crs[size++] = ACPI_TAG_END;
    crs[size++] = 0x00;
    return size;
}

#define MAILBOX_UID 0x5242

static void emit_mailbox_device(struct aml *a) {
    aml_begin(a, AML_SCOPE);
    aml_name(a, "\\_SB");
    aml_begin(a, AML_DEVICE);
    aml_name(a, "RBMB");
    aml_name_int(a, "_HID", eisa_id("PNP0C02"));
    aml_name_int(a, "_UID", MAILBOX_UID);
    uint8_t crs[CLAIMS_MAX];
    size_t crs_size = claims(crs, true);
    aml_op(a, AML_NAME);
    aml_name(a, "_CRS");
    aml_buffer(a, crs, crs_size);

    aml_op(a, AML_OPERATION_REGION);
    aml_name(a, "MBXR");
    aml_byte(a, AML_REGION_SYSTEM_MEMORY);
    aml_int(a, vacpi.mailbox);
    aml_int(a, MBX_SIZE);
    aml_begin(a, AML_FIELD);
    aml_name(a, "MBXR");
    aml_byte(a, AML_FIELD_DWORD_ACC);
    static const char *const header[] = {
        "MFUN", "MIDX", "MARC", "MSTA", "MRTY", "MRLN", "MRIN", "MELT"
    };
    for (size_t i = 0; i < 8; i++) {
        aml_field_unit(a, header[i], 32);
    }
    aml_field_unit(a, NULL, (MBX_SLOTS - 8 * 4) * 8);
    for (size_t slot = 0; slot < MBX_SLOT_COUNT; slot++) {
        char name[5];
        slot_name(name, slot, 'T');
        aml_field_unit(a, name, 32);
        slot_name(name, slot, 'L');
        aml_field_unit(a, name, 32);
        slot_name(name, slot, 'I');
        aml_field_unit(a, name, 32);
        aml_field_unit(a, NULL, 32);
        slot_name(name, slot, 'D');
        aml_field_unit(a, name, MBX_SLOT_DATA_SIZE * 8);
    }
    aml_field_unit(a, NULL, (MBX_RDATA - MBX_SLOTS - MBX_SLOT_COUNT * MBX_SLOT_SIZE) * 8);
    aml_field_unit(a, "MRDT", MBX_RDATA_SIZE * 8);
    aml_field_unit(a, "MBIG", MBX_BIG_SIZE * 8);
    aml_field_unit(a, "MRBG", MBX_RBIG_SIZE * 8);
    aml_end(a);
    aml_begin(a, AML_FIELD);
    aml_name(a, "MBXR");
    aml_byte(a, AML_FIELD_DWORD_ACC);
    aml_field_unit(a, NULL, MBX_BIG * 8);
    aml_field_unit(a, "MSCR", MBX_SCRATCH_SIZE * 8);
    aml_end(a);

    aml_op(a, AML_OPERATION_REGION);
    aml_name(a, "DBLR");
    aml_byte(a, AML_REGION_SYSTEM_IO);
    aml_int(a, HYPERCALL_PORT);
    aml_int(a, 1);
    aml_begin(a, AML_FIELD);
    aml_name(a, "DBLR");
    aml_byte(a, AML_FIELD_BYTE_ACC);
    aml_field_unit(a, "DOOR", 8);
    aml_end(a);

    aml_op(a, AML_MUTEX);
    aml_name(a, "MBXM");
    aml_byte(a, 0);
    aml_name_int(a, "PICM", 0);
    aml_name_int(a, "MCST", 0);

    aml_op(a, AML_NAME);
    aml_name(a, "CHRS");
    aml_begin(a, AML_PACKAGE);
    aml_byte(a, 0x7f - 0x20);
    for (size_t i = 0x20; i < 0x7f; i++) {
        char c = (char)i;
        aml_string(a, &c, 1);
    }
    aml_end(a);

    emit_sers(a);
    emit_serp(a);
    emit_mtak(a);
    emit_puta(a);
    emit_rres(a);
    emit_rpkg(a);
    emit_rbld(a);
    emit_rcal(a);
    aml_end(a);
    aml_end(a);
}

// A system device node's size, handle, product identifier, type code, and
// attributes, which its resource blocks follow (Plug and Play BIOS 1.0A, 4.2).
#define PNP_NODE_HEADER 12
// A device that can be neither configured nor disabled.
#define PNP_NODE_STATIC 0x0003
#define PNP_NODES_MAX 1024

struct pnp_nodes {
    uint8_t data[PNP_NODES_MAX];
    size_t size;
    size_t count;
    bool full;
};

// A system device node for a device with the resources crs, a list ended with
// an End tag, that can be neither configured nor disabled: it then has no
// possible resources to list, and nor does it list compatible IDs.
static void pnp_node_add(
    struct pnp_nodes *nodes,
    const char *id,
    const uint8_t *type,
    const uint8_t *crs,
    size_t crs_size
) {
    static const uint8_t no_lists[] = { ACPI_TAG_END, 0x00, ACPI_TAG_END, 0x00 };
    size_t size = PNP_NODE_HEADER + crs_size + sizeof(no_lists);
    // Handle FFh stands for no node.
    if (nodes->full || size > PNP_NODES_MAX - nodes->size || nodes->count >= UINT8_MAX) {
        nodes->full = true;
        return;
    }
    uint8_t *p = nodes->data + nodes->size;
    put_le(p, size, 2);
    p[2] = (uint8_t)nodes->count;
    put_le(p + 3, eisa_id(id), 4);
    memcpy(p + 7, type, 3);
    put_le(p + 10, PNP_NODE_STATIC, 2);
    memcpy(p + PNP_NODE_HEADER, crs, crs_size);
    memcpy(p + PNP_NODE_HEADER + crs_size, no_lists, sizeof(no_lists));
    nodes->size += size;
    nodes->count++;
}

void vacpi_pnp_nodes(uint32_t gpa) {
    struct hypercall_pnp_nodes call;
    if (!guest_mem_phys_read(gpa, &call, sizeof(struct hypercall_pnp_nodes))) {
        return;
    }
    struct pnp_nodes nodes = { .size = 0 };
    for (size_t i = 0; i < ARRAY_COUNT(legacy_devices); i++) {
        const struct legacy_device *d = &legacy_devices[i];
        pnp_node_add(&nodes, d->hid, d->type, d->crs, d->size);
    }
    // Other System Peripheral.
    static const uint8_t motherboard[] = { 0x08, 0x80, 0x00 };
    uint8_t crs[CLAIMS_MAX];
    size_t crs_size = claims(crs, false);
    pnp_node_add(&nodes, "PNP0C02", motherboard, crs, crs_size);

    call.length = 0;
    if (!nodes.full && nodes.size <= call.size
     && guest_mem_phys_write(call.buffer, nodes.data, nodes.size)) {
        call.length = (uint32_t)nodes.size;
    }
    guest_mem_phys_write(gpa, &call, sizeof(struct hypercall_pnp_nodes));
}

static void emit_links(struct aml *a) {
    if (vacpi.links == 0) {
        return;
    }
    aml_begin(a, AML_SCOPE);
    aml_name(a, "\\_SB");
    for (size_t irq = 0; irq < 16; irq++) {
        if ((vacpi.links & ((uint32_t)1 << irq)) == 0) {
            continue;
        }
        static const char hex[] = "0123456789ABCDEF";
        char name[] = "LI00";
        name[2] = hex[irq >> 4];
        name[3] = hex[irq & 0xf];
        aml_begin(a, AML_DEVICE);
        aml_name(a, name);
        aml_name_int(a, "_HID", eisa_id("PNP0C0F"));
        aml_name_int(a, "_UID", irq);
        aml_method(a, "_STA", 0, 0);
        aml_return_int(a, 0x0b);
        aml_end(a);
        // IRQ (Level, ActiveLow, Shared) {irq}: the ELCR has PCI's level.
        uint8_t crs[] = {
            0x23, (uint8_t)((uint32_t)1 << irq), (uint8_t)(((uint32_t)1 << irq) >> 8), 0x18, 0x79,
            0x00
        };
        aml_op(a, AML_NAME);
        aml_name(a, "_PRS");
        aml_buffer(a, crs, sizeof(crs));
        aml_op(a, AML_NAME);
        aml_name(a, "_CRS");
        aml_buffer(a, crs, sizeof(crs));
        aml_method(a, "_SRS", 1, 0);
        aml_end(a);
        aml_method(a, "_DIS", 0, 0);
        aml_end(a);
        aml_end(a);
    }
    aml_end(a);
}

static void emit_sleep_and_events(struct aml *a) {
    static const struct {
        const char *name;
        uint8_t slp_typ;
    } states[] = { { "\\_S0", 0 }, { "\\_S3", SLP_TYP_S3 }, { "\\_S5", SLP_TYP_S5 } };
    for (size_t i = 0; i < ARRAY_COUNT(states); i++) {
        if (states[i].slp_typ == SLP_TYP_S3 && !sleep_offered(SLEEP_S3)) {
            continue;
        }
        aml_op(a, AML_NAME);
        aml_name(a, states[i].name);
        aml_begin(a, AML_PACKAGE);
        aml_byte(a, 4);
        aml_int(a, states[i].slp_typ);
        aml_int(a, states[i].slp_typ);
        aml_int(a, 0);
        aml_int(a, 0);
        aml_end(a);
    }

    aml_method(a, "\\_PIC", 1, 0);
    aml_op(a, AML_STORE);
    aml_arg(a, 0);
    helper(a, "PICM");
    aml_end(a);

    // NTFY (target, value): a notification from the firmware's AML, to the
    // object the guest has where the firmware has its target.
    aml_begin(a, AML_SCOPE);
    aml_name(a, "\\_SB.RBMB");
    aml_method(a, "NTFY", 2, 0);
    for (size_t i = 0; i < vacpi.target_count; i++) {
        struct path p;
        if (!guest_path(vacpi.targets[i], &p)) {
            continue;
        }
        aml_begin(a, AML_IF);
        aml_op(a, AML_LEQUAL);
        aml_arg(a, 0);
        aml_int(a, i);
        aml_op(a, AML_NOTIFY);
        emit_path(a, &p);
        aml_arg(a, 1);
        aml_end(a);
    }
    aml_end(a);
    aml_end(a);

    // The guest's own GPE stays asserted while notifications wait, and its
    // _Lxx takes them all.
    static const char hex[] = "0123456789ABCDEF";
    char level[] = { '_', 'L', hex[vacpi.own_gpe >> 4 & 0xf], hex[vacpi.own_gpe & 0xf], 0 };
    aml_begin(a, AML_SCOPE);
    aml_name(a, "\\_GPE");
    aml_method(a, level, 0, 0);
    aml_op(a, AML_STORE);
    aml_int(a, 1);
    aml_local(a, 2);
    aml_begin(a, AML_WHILE);
    aml_local(a, 2);
    acquire(a);
    aml_op(a, AML_STORE);
    aml_int(a, FUNCTION_NOTIFICATION);
    helper(a, "MFUN");
    aml_op(a, AML_STORE);
    aml_int(a, MAILBOX_RING);
    helper(a, "DOOR");
    aml_op(a, AML_STORE);
    helper(a, "MRTY");
    aml_local(a, 2);
    aml_op(a, AML_STORE);
    helper(a, "MIDX");
    aml_local(a, 0);
    aml_op(a, AML_STORE);
    helper(a, "MRIN");
    aml_local(a, 1);
    release(a);
    aml_begin(a, AML_IF);
    aml_local(a, 2);
    helper(a, "NTFY");
    aml_local(a, 0);
    aml_local(a, 1);
    aml_end(a);
    aml_end(a);
    aml_end(a);
    aml_end(a);
}

static void sdt_ids(
    const char signature[static 4],
    char oem_id[static 6],
    char oem_table_id[static 8],
    uint32_t *oem_revision
) {
    memcpy(oem_id, "REBIOS", 6);
    memcpy(oem_table_id, "REBIOS  ", 8);
    *oem_revision = 1;
    uacpi_table table;
    if (uacpi_table_find_by_signature(signature, &table) == UACPI_STATUS_OK) {
        memcpy(oem_id, table.hdr->oemid, 6);
        memcpy(oem_table_id, table.hdr->oem_table_id, 8);
        *oem_revision = table.hdr->oem_revision;
        uacpi_table_unref(&table);
    }
}

static void mailbox_place(void);

uint8_t *vacpi_dsdt(size_t *length) {
    if (!vacpi.active) {
        return NULL;
    }
    mailbox_place();
    struct aml a;
    aml_init(&a);
    for (size_t i = 0; i < AML_SDT_HEADER_SIZE; i++) {
        aml_byte(&a, 0);
    }
    acpi_lock();
    uacpi_namespace_for_each_child(
        uacpi_namespace_root(), hide_found, NULL, UACPI_OBJECT_DEVICE_BIT, UACPI_MAX_DEPTH_ANY,
        NULL
    );
    bridges_merge();
    uid_device_add_own("\\_SB_.RBMB", "PNP0C02", MAILBOX_UID);
    uid_collect_root();
    uid_plan();
    emit_mailbox_device(&a);
    emit_root(&a);
    kfree(vacpi.devices);
    vacpi.devices = NULL;
    vacpi.device_count = 0;
    vacpi.device_capacity = 0;
    emit_legacy_devices(&a);
    emit_links(&a);
    emit_sleep_and_events(&a);
    uid_devices_free();
    acpi_unlock();

    char oem_id[6];
    char oem_table_id[8];
    uint32_t oem_revision;
    sdt_ids(ACPI_DSDT_SIGNATURE, oem_id, oem_table_id, &oem_revision);
    // Revision 1 keeps the guest's integers to 32 bits, as ACPI 1.0 has them.
    aml_table_header(a.data, a.size, "DSDT", 1, oem_id, oem_table_id, oem_revision);
    printf(
        "Guest DSDT: %zu bytes, %zu methods, %zu notification targets\n",
        a.size, vacpi.method_count, vacpi.target_count
    );
    if (vacpi.processors_made != 0 || vacpi.processors_kept != 0) {
        printf(
            "Guest DSDT: %zu processor devices as Processor objects, %zu as devices, as no local "
            "APIC entry of the MADT gives their _UID\n",
            vacpi.processors_made, vacpi.processors_kept
        );
    }
    *length = a.size;
    return a.data;
}

// The guest has no sleep state to resume from, and no firmware to share the
// global lock with.
void vacpi_facs(uint8_t facs[static VACPI_FACS_SIZE]) {
    memset(facs, 0, VACPI_FACS_SIZE);
    memcpy(facs, "FACS", 4);
    write_le32(facs + 4, VACPI_FACS_SIZE);
}

void vacpi_fadt(uint8_t fadt[static VACPI_FADT_SIZE], uint32_t facs, uint32_t dsdt) {
    memset(fadt, 0, VACPI_FADT_SIZE);
    write_le32(fadt + FADT_FIRMWARE_CTRL, facs);
    write_le32(fadt + FADT_DSDT, dsdt);
    // Dual 8259s or I/O APICs, the MADT telling which the guest has.
    fadt[FADT_INT_MODEL] = 1;
    uint32_t flags = FADT_WBINVD | FADT_PROC_C1 | FADT_SLP_BUTTON;
    // The guest's PM1 registers have the RTC's wake status and enable where
    // they follow the machine's, which have them only where its FADT says so
    // too (ACPI 6.6, Table 5.10).
    if (!vacpi.rtc_event) {
        flags |= FADT_FIX_RTC;
    }
    rtc_fadt_indexes(fadt + FADT_CENTURY, fadt + FADT_DAY_ALRM, fadt + FADT_MON_ALRM);
    struct acpi_fadt *host;
    if (uacpi_table_fadt(&host) == UACPI_STATUS_OK) {
        write_le16(fadt + FADT_SCI_INT, host->sci_int);
        // Whether the machine can dock, as the namespace the guest gets is the
        // firmware's: Windows stops at a dock device of a system that does not
        // claim to support docking (ACPI 6.6, Table 5.10).
        flags |= host->flags & (ACPI_DCK_CAP | ACPI_FIX_RTC);
    }
    if (vacpi.pm1) {
        write_le32(fadt + FADT_PM1A_EVT_BLK, vacpi.pm1_evt);
        write_le32(fadt + FADT_PM1A_CNT_BLK, vacpi.pm1_cnt);
        fadt[FADT_PM1_EVT_LEN] = 4;
        fadt[FADT_PM1_CNT_LEN] = 2;
    }
    if (pm_timer_port() != 0) {
        write_le32(fadt + FADT_PM_TMR_BLK, pm_timer_port());
        fadt[FADT_PM_TM_LEN] = 4;
        if (pm_timer_mask() == UINT32_MAX) {
            flags |= FADT_TMR_VAL_EXT;
        }
    }
    if (vacpi.gpe) {
        const struct gpe_block *gpe0 = &vacpi.gpe_blocks[0];
        write_le32(fadt + FADT_GPE0_BLK, gpe0->port);
        fadt[FADT_GPE0_BLK_LEN] = (uint8_t)(2 * gpe0->bytes);
    }
    if (vacpi.gpe_block_count > 1) {
        const struct gpe_block *gpe1 = &vacpi.gpe_blocks[1];
        write_le32(fadt + FADT_GPE1_BLK, gpe1->port);
        fadt[FADT_GPE1_BLK_LEN] = (uint8_t)(2 * gpe1->bytes);
        fadt[FADT_GPE1_BASE] = (uint8_t)gpe1->base;
    }
    if (!vacpi.power_button) {
        flags |= FADT_PWR_BUTTON;
    }
    // Neither C2 nor C3.
    write_le16(fadt + FADT_P_LVL2_LAT, 101);
    write_le16(fadt + FADT_P_LVL3_LAT, 1001);
    write_le32(fadt + FADT_FLAGS, flags);

    char oem_id[6];
    char oem_table_id[8];
    uint32_t oem_revision;
    sdt_ids(ACPI_FADT_SIGNATURE, oem_id, oem_table_id, &oem_revision);
    aml_table_header(fadt, VACPI_FADT_SIZE, "FACP", 1, oem_id, oem_table_id, oem_revision);
}

// Whether the guest's own GPE is enabled, under the lock.
static bool own_gpe_enabled(void) {
    return vacpi.gpe && bit_get(vacpi.gpe_en, vacpi.own_gpe);
}

// A GPE status byte, under the lock: the guest's own GPE while notifications
// wait.
static uint8_t gpe_status(size_t byte) {
    uint8_t status = vacpi.gpe_sts[byte];
    if (vacpi.queue_count != 0 && vacpi.own_gpe / 8 == byte) {
        status |= (uint8_t)((uint32_t)1 << (vacpi.own_gpe % 8));
    }
    return status;
}

static void sci_update(void) {
    if (!vacpi.sci) {
        return;
    }
    spinlock_acquire(&vacpi.lock);
    bool level = (vacpi.pm1_sts & vacpi.pm1_en & (PM1_PWRBTN | PM1_RTC)) != 0;
    for (size_t byte = 0; vacpi.gpe && byte < gpe_bytes() && !level; byte++) {
        level = (gpe_status(byte) & vacpi.gpe_en[byte]) != 0;
    }
    spinlock_release(&vacpi.lock);
    irq_virtual_line(vacpi.sci_gsi, level);
}

static void write_result(uacpi_object *obj, uint32_t status) {
    uint32_t header[] = { status, TYPE_NONE, 0, 0 };
    uacpi_data_view view = { 0 };
    uint64_t value;
    uacpi_object_array package;
    if (obj != NULL) {
        switch (uacpi_object_get_type(obj)) {
            case UACPI_OBJECT_INTEGER: {
                uacpi_object_get_integer(obj, &value);
                header[1] = TYPE_INTEGER;
                header[3] = (uint32_t)value;
                break;
            }
            case UACPI_OBJECT_STRING:
            case UACPI_OBJECT_BUFFER: {
                uacpi_object_get_string_or_buffer(obj, &view);
                bool string = uacpi_object_get_type(obj) == UACPI_OBJECT_STRING;
                header[1] = string ? TYPE_STRING : TYPE_BUFFER;
                // A string's size counts its terminator, which the guest's
                // RRES would make a space of.
                size_t length = 0;
                while (string && length < view.length && view.const_text[length] != '\0') {
                    length++;
                }
                if (string) {
                    view.length = length;
                }
                // mailbox_call() refuses more than MBX_RBIG holds.
                if (view.length > MBX_RBIG_SIZE) {
                    view.length = MBX_RBIG_SIZE;
                }
                header[2] = (uint32_t)view.length;
                break;
            }
            case UACPI_OBJECT_PACKAGE: {
                uacpi_object_get_package(obj, &package);
                header[1] = TYPE_PACKAGE;
                header[2] = (uint32_t)package.count;
                break;
            }
            default: {
                break;
            }
        }
    }
    guest_mem_phys_write(vacpi.mailbox + MBX_STATUS, header, sizeof(header));
    if (view.length != 0) {
        uintptr_t at = view.length > MBX_RDATA_SIZE ? MBX_RBIG : MBX_RDATA;
        guest_mem_phys_write(vacpi.mailbox + at, view.const_bytes, view.length);
    }
}

// How deep a package argument's packages nest, at most.
#define ARG_NESTING_MAX 8

// A package argument as SERP serialised it: its element count, a DWORD, then
// each element's type, a byte, a byte of 0, its length, a word, then its
// bytes, a nested package's being its own serialisation. NULL where it does
// not parse, or holds an element SERP refused.
static uacpi_object *package_parse(const uint8_t *data, size_t length, size_t depth) {
    if (depth == ARG_NESTING_MAX || length < 4) {
        return NULL;
    }
    uint32_t count = read_le32(data);
    if (count > MAX_PACKAGE) {
        return NULL;
    }
    uacpi_object **elements = kmalloc((count != 0 ? count : 1) * sizeof(uacpi_object *));
    if (elements == NULL) {
        return NULL;
    }
    size_t made = 0;
    size_t off = 4;
    bool parsed = true;
    while (made < count && parsed) {
        parsed = off + 4 <= length;
        uint8_t type = parsed ? data[off] : TYPE_REFUSED;
        size_t element_length = parsed ? (size_t)data[off + 2] | (size_t)data[off + 3] << 8 : 0;
        parsed = parsed && off + 4 + element_length <= length;
        uacpi_data_view view = { .const_bytes = data + off + 4, .length = element_length };
        uacpi_object *obj = NULL;
        if (parsed && type == TYPE_INTEGER && element_length == 4) {
            obj = uacpi_object_create_integer(read_le32(data + off + 4));
        } else if (parsed && type == TYPE_STRING) {
            obj = uacpi_object_create_string(view);
        } else if (parsed && type == TYPE_BUFFER) {
            obj = uacpi_object_create_buffer(view);
        } else if (parsed && type == TYPE_PACKAGE) {
            obj = package_parse(data + off + 4, element_length, depth + 1);
        }
        parsed = obj != NULL;
        if (parsed) {
            elements[made++] = obj;
        }
        off += 4 + element_length;
    }
    uacpi_object *pkg = NULL;
    if (parsed) {
        uacpi_object_array array = { .objects = elements, .count = made };
        pkg = uacpi_object_create_package(array);
    }
    for (size_t i = 0; i < made; i++) {
        uacpi_object_unref(elements[i]);
    }
    kfree(elements);
    return pkg;
}

// An argument the guest's AML put in a slot, or of more than the slot holds in
// MBX_BIG, which mailbox_take() took out, as a uACPI object: NULL for one the
// mailbox does not carry whole.
static uacpi_object *slot_object(size_t slot) {
    uintptr_t base = vacpi.mailbox + MBX_SLOTS + slot * MBX_SLOT_SIZE;
    uint32_t head[3];
    guest_mem_phys_read(base, head, sizeof(head));
    uint32_t type = head[0];
    size_t length = head[1];
    if (type == TYPE_INTEGER) {
        return uacpi_object_create_integer(head[2]);
    }
    if (type != TYPE_STRING && type != TYPE_BUFFER && type != TYPE_PACKAGE) {
        return uacpi_object_create_integer(0);
    }
    uint8_t data[MBX_SLOT_DATA_SIZE];
    const uint8_t *bytes = data;
    if (length <= MBX_SLOT_DATA_SIZE) {
        guest_mem_phys_read(base + MBX_SLOT_DATA, data, length);
    } else if (vacpi.taken[slot] != NULL && vacpi.taken_length[slot] == length) {
        bytes = vacpi.taken[slot];
    } else {
        return NULL;
    }
    uacpi_data_view view = { .const_bytes = bytes, .length = length };
    switch (type) {
        case TYPE_STRING: {
            return uacpi_object_create_string(view);
        }
        case TYPE_BUFFER: {
            return uacpi_object_create_buffer(view);
        }
        default: {
            return package_parse(bytes, length, 0);
        }
    }
}

// An argument of more than a slot holds, which its stub put in MBX_BIG, taken
// out before the next one takes its place there.
static void mailbox_take(uint32_t slot) {
    if (slot >= MBX_SLOT_COUNT) {
        return;
    }
    uint32_t length = 0;
    uintptr_t base = vacpi.mailbox + MBX_SLOTS + slot * MBX_SLOT_SIZE;
    guest_mem_phys_read(base + MBX_SLOT_LENGTH, &length, sizeof(uint32_t));
    kfree(vacpi.taken[slot]);
    vacpi.taken[slot] = NULL;
    vacpi.taken_length[slot] = 0;
    if (length <= MBX_SLOT_DATA_SIZE || length > MBX_BIG_SIZE) {
        return;
    }
    uint8_t *data = kmalloc(length);
    if (data == NULL || !guest_mem_phys_read(vacpi.mailbox + MBX_BIG, data, length)) {
        kfree(data);
        return;
    }
    vacpi.taken[slot] = data;
    vacpi.taken_length[slot] = length;
}

// The bytes of a refused template that the log shows.
#define REFUSED_TEMPLATE_SHOWN 64

// A port's template that the guest's _SRS cannot have, as its OS made it.
static void log_refused_template(uacpi_namespace_node *node, uacpi_data_view view) {
    static const char digits[] = "0123456789abcdef";
    char bytes[REFUSED_TEMPLATE_SHOWN * 3 + 1] = "";
    size_t shown = view.length < REFUSED_TEMPLATE_SHOWN ? view.length : REFUSED_TEMPLATE_SHOWN;
    for (size_t i = 0; i < shown; i++) {
        bytes[i * 3] = digits[view.const_bytes[i] >> 4];
        bytes[i * 3 + 1] = digits[view.const_bytes[i] & 0xf];
        bytes[i * 3 + 2] = i + 1 < shown ? ' ' : '\0';
    }
    const char *path = acpi_path(node);
    printf(
        "The guest's template for %s, of %zu bytes, takes a port of the log's UART or "
        "cannot be read whole: %s%s\n",
        path, view.length, bytes, shown < view.length ? " ..." : ""
    );
    acpi_path_free(path);
}

// Whether a port's _SRS template may reach the firmware.
static bool srs_settable(uacpi_namespace_node *node, uacpi_object *template) {
    uacpi_data_view view;
    bool settable = uacpi_object_get_type(template) != UACPI_OBJECT_BUFFER
                 || uacpi_object_get_string_or_buffer(template, &view) != UACPI_STATUS_OK
                 || isa_ports_settable(view.const_bytes, view.length);
    if (!settable) {
        log_refused_template(node, view);
    }
    return settable;
}

// Evaluates a method with the arguments in the slots, made anew for each
// evaluation, as the method may change them. A port's _SRS, port, gets the
// template that was checked, as the guest may change the mailbox meanwhile.
static uacpi_status eval_slots(
    uacpi_namespace_node *node,
    uint32_t argc,
    bool port,
    uacpi_object **ret
) {
    uacpi_object *args[MBX_SLOT_COUNT];
    bool whole = true;
    for (size_t i = 0; i < argc; i++) {
        args[i] = slot_object(i);
        whole = whole && args[i] != NULL;
    }
    if (!whole) {
        for (size_t i = 0; i < argc; i++) {
            uacpi_object_unref(args[i]);
        }
        return UACPI_STATUS_INVALID_ARGUMENT;
    }
    // The resources the guest sets, at the host's addresses.
    uacpi_object_name name = uacpi_namespace_node_name(node);
    bool srs = argc != 0 && memcmp(name.text, "_SRS", 4) == 0;
    if (srs && port && !srs_settable(node, args[0])) {
        for (size_t i = 0; i < argc; i++) {
            uacpi_object_unref(args[i]);
        }
        return UACPI_STATUS_DENIED;
    }
    if (srs) {
        template_object(&args[0], false);
    }
    uacpi_object_array array = { .objects = args, .count = argc };
    uacpi_status status = uacpi_eval(node, NULL, argc != 0 ? &array : NULL, ret);
    for (size_t i = 0; i < argc; i++) {
        uacpi_object_unref(args[i]);
    }
    return status;
}

// The DWORDs of an _OSC's result, false where it is not a buffer of at least
// count of them.
static bool osc_dwords(uacpi_object *obj, uint32_t *dwords, size_t count) {
    uacpi_data_view view;
    if (obj == NULL
     || uacpi_object_get_type(obj) != UACPI_OBJECT_BUFFER
     || uacpi_object_get_string_or_buffer(obj, &view) != UACPI_STATUS_OK
     || view.length < count * 4) {
        return false;
    }
    memcpy(dwords, view.const_bytes, count * 4);
    return true;
}

static bool is_primary_osc(uacpi_namespace_node *node) {
    uacpi_object_name name = uacpi_namespace_node_name(node);
    return vacpi.merged_count != 0 && memcmp(name.text, "_OSC", 4) == 0
        && uacpi_namespace_node_parent(node) == vacpi.primary;
}

// The guest's one host bridge stands for all of the firmware's, so its _OSC
// lets the guest take control only of what all of theirs do: the set bits of
// the DWORDs after the first, whose errors and masked capabilities it returns
// (ACPI 6.6, 6.2.12). One without an _OSC, or with an _OSC that fails, lets it
// take nothing. False where the result cannot be made.
static bool osc_merge(uacpi_object **ret, uint32_t argc) {
    uint32_t granted[OSC_DWORDS_MAX];
    uacpi_data_view view;
    if (*ret == NULL || uacpi_object_get_type(*ret) != UACPI_OBJECT_BUFFER
     || uacpi_object_get_string_or_buffer(*ret, &view) != UACPI_STATUS_OK || view.length < 8
     || view.length > sizeof(granted) || view.length % 4 != 0) {
        return true;
    }
    size_t count = view.length / 4;
    memcpy(granted, view.const_bytes, count * 4);
    if ((granted[0] & OSC_ERRORS) != 0) {
        return true;
    }
    uint32_t primary[OSC_DWORDS_MAX];
    memcpy(primary, granted, count * 4);
    for (size_t i = 0; i < vacpi.merged_count; i++) {
        uint32_t other[OSC_DWORDS_MAX];
        uacpi_namespace_node *osc;
        uacpi_status found = uacpi_namespace_node_find(vacpi.merged[i].node, "_OSC", &osc);
        uacpi_object *result = NULL;
        bool usable = found == UACPI_STATUS_OK
                   && eval_slots(osc, argc, false, &result) == UACPI_STATUS_OK
                   && osc_dwords(result, other, count)
                   && (other[0] & OSC_ERRORS) == 0;
        uacpi_object_unref(result);
        for (size_t d = 1; d < count; d++) {
            granted[d] &= usable ? other[d] : 0;
        }
    }
    for (size_t d = 1; d < count; d++) {
        if (granted[d] != primary[d]) {
            granted[0] |= OSC_MASKED;
        }
    }
    uacpi_object_unref(*ret);
    uacpi_data_view out = { .const_bytes = (const uint8_t *)granted, .length = count * 4 };
    *ret = uacpi_object_create_buffer(out);
    return *ret != NULL;
}

// The serial or parallel port whose _SRS or _DIS the method is, which
// isa_ports follows: NULL for other methods.
static uacpi_namespace_node *port_resources(uacpi_namespace_node *node) {
    uacpi_object_name name = uacpi_namespace_node_name(node);
    if (memcmp(name.text, "_SRS", 4) != 0 && memcmp(name.text, "_DIS", 4) != 0) {
        return NULL;
    }
    uacpi_namespace_node *device = uacpi_namespace_node_parent(node);
    return isa_ports_shown(device) ? device : NULL;
}

// Whether the guest's stubs can rebuild a result exactly: integers, strings
// and buffers that fit the mailbox, and packages of them, nested once at most,
// within ACPI 1.0's 255 elements. Object references, among others, have no
// ACPI 1.0 way to be made from what the mailbox carries.
static bool rebuildable(uacpi_object *obj, size_t depth) {
    uacpi_data_view view;
    uacpi_object_array package;
    switch (uacpi_object_get_type(obj)) {
        case UACPI_OBJECT_INTEGER: {
            return true;
        }
        case UACPI_OBJECT_STRING:
        case UACPI_OBJECT_BUFFER: {
            return uacpi_object_get_string_or_buffer(obj, &view) == UACPI_STATUS_OK
                && view.length <= MBX_RBIG_SIZE;
        }
        case UACPI_OBJECT_PACKAGE: {
            if (depth == 2 || uacpi_object_get_package(obj, &package) != UACPI_STATUS_OK
             || package.count > MAX_PACKAGE) {
                return false;
            }
            for (size_t i = 0; i < package.count; i++) {
                if (!rebuildable(package.objects[i], depth + 1)) {
                    return false;
                }
            }
            return true;
        }
        default: {
            return false;
        }
    }
}

// _BIF's fields, of a battery's _BIX, which has a revision ahead of them and
// the cycle count, accuracy, and sampling and averaging times between them
// (ACPI 6.6, 10.2.2.2 and 10.2.2.3).
static const uint8_t bix_bif_fields[] = { 1, 2, 3, 4, 5, 6, 7, 14, 15, 16, 17, 18, 19 };
#define BIX_FIELDS 20

// The _BIF built from a battery's _BIX, and an empty package in place of a
// _BIX with too few fields.
static uacpi_object *bif_for_guest(uacpi_object *bix) {
    uacpi_object_array fields = { .objects = NULL, .count = 0 };
    if (bix == NULL || uacpi_object_get_type(bix) != UACPI_OBJECT_PACKAGE
     || uacpi_object_get_package(bix, &fields) != UACPI_STATUS_OK || fields.count < BIX_FIELDS) {
        return empty_package();
    }
    uacpi_object *bif[ARRAY_COUNT(bix_bif_fields)];
    for (size_t i = 0; i < ARRAY_COUNT(bix_bif_fields); i++) {
        bif[i] = fields.objects[bix_bif_fields[i]];
    }
    uacpi_object_array array = { .objects = bif, .count = ARRAY_COUNT(bif) };
    return uacpi_object_create_package(array);
}

// What the guest gets of a method's result: filtered as its method says, and
// an empty package in place of one the guest cannot rebuild, which the log
// shows once.
static uacpi_object *result_for_guest(struct method *m, uacpi_object *ret) {
    uacpi_object *given = ret;
    if (m->filter == FILTER_CST) {
        given = cst_for_guest(m, ret);
    } else if (m->filter == FILTER_CSD) {
        given = csd_for_guest(uacpi_namespace_node_parent(m->node), ret, NULL);
    } else if (m->filter == FILTER_BIF) {
        given = bif_for_guest(ret);
    }
    if (given != ret) {
        uacpi_object_unref(ret);
    }
    if (given == NULL || uacpi_object_get_type(given) != UACPI_OBJECT_PACKAGE
     || rebuildable(given, 0)) {
        return given;
    }
    if (!m->unbuilt_shown) {
        m->unbuilt_shown = true;
        const char *path = acpi_path(m->node);
        printf(
            "%s returns a package that the guest cannot be given as it is, with object "
            "references, packages nested twice, or too many elements: it gets an empty one\n",
            path
        );
        acpi_path_free(path);
    }
    uacpi_object_unref(given);
    return empty_package();
}

static bool node_pci_addr(uacpi_namespace_node *node, struct pci_cfg_addr *addr);

// Methods that change a device's power, after which the PCI function it is may
// have lost on the host what the guest cannot see it lose, as an Intel LPSS
// controller that _PS0 brings back from D3 loses its BARs.
static const char *const power_methods[] = { "_PS0", "_PS1", "_PS2", "_RST", NULL };

static void power_changed(uacpi_namespace_node *method) {
    uacpi_object_name name = uacpi_namespace_node_name(method);
    struct pci_cfg_addr addr;
    if (name_in(name.text, power_methods)
     && node_pci_addr(uacpi_namespace_node_parent(method), &addr)) {
        pci_virt_power_changed(addr);
    }
}

static void mailbox_call(size_t index, uint32_t argc) {
    if (index >= vacpi.method_count || argc > MBX_SLOT_COUNT) {
        write_result(NULL, 1);
        return;
    }
    uacpi_namespace_node *node = vacpi.methods[index].node;
    uacpi_namespace_node *port = port_resources(node);
    uacpi_object *ret = NULL;
    uacpi_status status = eval_slots(node, argc, port != NULL, &ret);
    if (status == UACPI_STATUS_OK && is_primary_osc(node) && !osc_merge(&ret, argc)) {
        status = UACPI_STATUS_OUT_OF_MEMORY;
    }
    uacpi_object_name name = uacpi_namespace_node_name(node);
    if (status == UACPI_STATUS_OK && resource_name(name.text) && !template_object(&ret, true)) {
        status = UACPI_STATUS_OUT_OF_MEMORY;
    }
    uacpi_data_view view;
    bool bytes = status == UACPI_STATUS_OK && ret != NULL
              && uacpi_object_get_string_or_buffer(ret, &view) == UACPI_STATUS_OK;
    if (bytes && view.length > MBX_RBIG_SIZE) {
        status = UACPI_STATUS_INVALID_ARGUMENT;
        uacpi_object_unref(ret);
        ret = NULL;
    }
    if (status == UACPI_STATUS_OK && ret != NULL) {
        ret = result_for_guest(&vacpi.methods[index], ret);
        if (ret == NULL) {
            status = UACPI_STATUS_OUT_OF_MEMORY;
        }
    }
    if (status == UACPI_STATUS_OK && port != NULL) {
        isa_ports_changed(port);
    }
    if (status == UACPI_STATUS_OK) {
        power_changed(node);
    }
    if (status == UACPI_STATUS_INVALID_ARGUMENT) {
        const char *path = acpi_path(vacpi.methods[index].node);
        printf(
            "Guest call of %s: refused, as an argument or the result is more than the "
            "mailbox carries, 64 KiB, or a package that it cannot carry whole\n",
            path
        );
        acpi_path_free(path);
    } else if (status != UACPI_STATUS_OK) {
        const char *path = acpi_path(vacpi.methods[index].node);
        printf("Guest call of %s: %s\n", path, uacpi_status_to_string(status));
        acpi_path_free(path);
    }
    for (size_t i = 0; i < MBX_SLOT_COUNT; i++) {
        kfree(vacpi.taken[i]);
        vacpi.taken[i] = NULL;
        vacpi.taken_length[i] = 0;
    }
    if (vacpi.last != NULL) {
        uacpi_object_unref(vacpi.last);
    }
    vacpi.last = ret;
    write_result(ret, status != UACPI_STATUS_OK);
}

static void call_run(uacpi_handle ctx) {
    (void)ctx;
    mailbox_call(vacpi.call_index, vacpi.call_argc);
    atomic_store_explicit(&vacpi.call, CALL_DONE, memory_order_release);
}

static void mailbox_element(uint32_t element) {
    size_t i = element & 0xffff;
    size_t j = element >> 16;
    uacpi_object_array package;
    uacpi_object *obj = NULL;
    if (vacpi.last != NULL && uacpi_object_get_package(vacpi.last, &package) == UACPI_STATUS_OK
     && i < package.count) {
        obj = package.objects[i];
        if (j != ELEMENT_NONE) {
            uacpi_object_array inner;
            obj = uacpi_object_get_package(obj, &inner) == UACPI_STATUS_OK && j < inner.count
                ? inner.objects[j]
                : NULL;
        }
    }
    write_result(obj, obj == NULL);
}

static void mailbox_notification(void) {
    uint32_t header[] = { 0, TYPE_NONE, 0, 0 };
    uint32_t target = 0;
    spinlock_acquire(&vacpi.lock);
    if (vacpi.queue_count != 0) {
        struct notification *n = &vacpi.queue[vacpi.queue_head];
        target = n->target;
        header[1] = TYPE_INTEGER;
        header[3] = n->value;
        vacpi.queue_head = (vacpi.queue_head + 1) % QUEUE_SIZE;
        vacpi.queue_count--;
    }
    spinlock_release(&vacpi.lock);
    guest_mem_phys_write(vacpi.mailbox + MBX_INDEX, &target, sizeof(uint32_t));
    guest_mem_phys_write(vacpi.mailbox + MBX_STATUS, header, sizeof(header));
    sci_update();
}

bool vacpi_call_waits(const struct cpu *cpu) {
    return atomic_load_explicit(&vacpi.call, memory_order_acquire) == CALL_RUNNING
        && atomic_load_explicit(&vacpi.call_cpu, memory_order_relaxed) == cpu;
}

// The mailbox's function, which goes once done, so that a ring of the port
// that its AML did not make has nothing to do.
static void mailbox_ring(struct vcpu *v) {
    uint32_t header[8];
    if (!guest_mem_phys_read(vacpi.mailbox, header, sizeof(header))) {
        return;
    }
    switch (header[MBX_FUNCTION / 4]) {
        case FUNCTION_CALL: {
            // The AML thread runs the call on any CPU, as the guest's own OSPM
            // would, at each write of the guest's until an interrupt preempts
            // it, MBXM keeping to one call at a time: a write that finds the
            // call not done does not complete, so that the guest takes its
            // interrupts and writes again.
            uint32_t state = CALL_NONE;
            spinlock_acquire(&vacpi.call_lock);
            bool started = atomic_compare_exchange_strong_explicit(
                &vacpi.call, &state, CALL_RUNNING, memory_order_acquire, memory_order_relaxed
            );
            spinlock_release(&vacpi.call_lock);
            if (started) {
                atomic_store_explicit(&vacpi.call_cpu, v->cpu, memory_order_relaxed);
                vacpi.call_index = header[MBX_INDEX / 4];
                vacpi.call_argc = header[MBX_ARGC / 4];
                uacpi_kernel_schedule_work(
                    UACPI_WORK_NOTIFICATION, vacpi.call_work, call_run, NULL
                );
            }
            vcpu_acpi_slice(v);
            state = CALL_DONE;
            bool finished = atomic_compare_exchange_strong_explicit(
                &vacpi.call, &state, CALL_NONE, memory_order_acquire, memory_order_relaxed
            );
            if (!finished) {
                v->io_retry = true;
                return;
            }
            break;
        }
        // A call under way, which only a guest that does not keep to MBXM
        // would ring these meanwhile for, has its result and its arguments to
        // itself: there is no element, and nothing is taken.
        case FUNCTION_ELEMENT: {
            spinlock_acquire(&vacpi.call_lock);
            if (atomic_load_explicit(&vacpi.call, memory_order_acquire) == CALL_NONE) {
                mailbox_element(header[MBX_ELEMENT / 4]);
            } else {
                write_result(NULL, true);
            }
            spinlock_release(&vacpi.call_lock);
            break;
        }
        case FUNCTION_NOTIFICATION: {
            mailbox_notification();
            break;
        }
        case FUNCTION_TAKE: {
            spinlock_acquire(&vacpi.call_lock);
            if (atomic_load_explicit(&vacpi.call, memory_order_acquire) == CALL_NONE) {
                mailbox_take(header[MBX_INDEX / 4]);
            }
            spinlock_release(&vacpi.call_lock);
            break;
        }
        default: {
            return;
        }
    }
    uint32_t none = 0;
    guest_mem_phys_write(vacpi.mailbox + MBX_FUNCTION, &none, sizeof(uint32_t));
}

static void mailbox_place(void) {
    if (vacpi.mailbox != 0) {
        return;
    }
    vacpi.mailbox = layout_take(MBX_SIZE, PAGE_SIZE, E820_RESERVED);
    if (vacpi.mailbox == 0) {
        panic("No room in the guest's memory for its ACPI mailbox\n");
    }
    vacpi.call_work = uacpi_kernel_create_work_item();
}

// Until the guest takes the power button over, it powers the machine off, as
// the firmware's does outside ACPI mode.
static void power_button_pressed(bool guest) {
    if (!guest) {
        printf("Power button pressed, with no OS to take it\n");
        power_off();
    }
}

bool vacpi_guest_ospm(void) {
    spinlock_acquire(&vacpi.lock);
    bool ospm = own_gpe_enabled() || (vacpi.pm1_en & PM1_PWRBTN) != 0;
    spinlock_release(&vacpi.lock);
    return ospm;
}

static uacpi_status notify(uacpi_handle ctx, uacpi_namespace_node *node, uacpi_u64 value) {
    (void)ctx;
    // A control-method power button reaches the guest as a notification.
    if (value == NOTIFY_POWER_BUTTON_PRESSED
     && uacpi_device_matches_pnp_id(node, power_button_ids)) {
        spinlock_acquire(&vacpi.lock);
        bool guest = own_gpe_enabled();
        spinlock_release(&vacpi.lock);
        power_button_pressed(guest);
    }
    // The guest has the _OSC of the host bridges below its own in its own,
    // which 8 has the OS evaluate again, ACPI 6.6, 6.2.12.
    if (value == 8 && merged_of(node) != NULL) {
        node = vacpi.primary;
    }
    uint32_t target = UINT32_MAX;
    for (size_t i = 0; i < vacpi.target_count; i++) {
        if (vacpi.targets[i] == node) {
            target = i;
            break;
        }
    }
    if (target == UINT32_MAX) {
        const char *path = acpi_path(node);
        printf("Notify(%s, %#llx) has no target in the guest\n", path, (unsigned long long)value);
        acpi_path_free(path);
        return UACPI_STATUS_OK;
    }
    spinlock_acquire(&vacpi.lock);
    // An OS without ACPI never takes them.
    if (vacpi.queue_count == QUEUE_SIZE) {
        bool first = !vacpi.dropping;
        vacpi.dropping = true;
        spinlock_release(&vacpi.lock);
        if (first) {
            printf("The guest takes no notifications, dropping them\n");
        }
        return UACPI_STATUS_OK;
    }
    vacpi.dropping = false;
    struct notification *n = &vacpi.queue[(vacpi.queue_head + vacpi.queue_count) % QUEUE_SIZE];
    n->target = target;
    n->value = (uint32_t)value;
    vacpi.queue_count++;
    spinlock_release(&vacpi.lock);
    sci_update();
    return UACPI_STATUS_OK;
}

// The fixed power button.
static uacpi_interrupt_ret power_button(uacpi_handle ctx) {
    (void)ctx;
    spinlock_acquire(&vacpi.lock);
    bool guest = (vacpi.pm1_en & PM1_PWRBTN) != 0;
    vacpi.pm1_sts |= PM1_PWRBTN;
    spinlock_release(&vacpi.lock);
    power_button_pressed(guest);
    sci_update();
    return UACPI_INTERRUPT_HANDLED;
}

// The RTC's alarm, which the guest enabled.
static uacpi_interrupt_ret rtc_alarm(uacpi_handle ctx) {
    (void)ctx;
    spinlock_acquire(&vacpi.lock);
    vacpi.pm1_sts |= PM1_RTC;
    spinlock_release(&vacpi.lock);
    sci_update();
    return UACPI_INTERRUPT_HANDLED;
}

static uint32_t bytes_read(uint32_t reg, uint16_t offset, size_t size) {
    uint32_t mask = size == 4 ? (uint32_t)0xffffffff : ((uint32_t)1 << (8 * size)) - 1;
    return (uint32_t)((uint64_t)reg >> (8 * offset)) & mask;
}

// The guest's PM timer where the machine's fails its checks: the TSC, counted
// at the PM timer's rate, and as wide as the machine's.
static void pm_tmr_access(
    struct vcpu *v,
    void *ctx,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    (void)v;
    (void)ctx;
    if (in) {
        uint64_t ticks = mul_div(rdtsc(), PM_TIMER_HZ, time_tsc_hz());
        *value = bytes_read((uint32_t)ticks & pm_timer_mask(), offset, size);
    }
}

static void pm1_evt_access(
    struct vcpu *v,
    void *ctx,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    (void)v;
    (void)ctx;
    spinlock_acquire(&vacpi.lock);
    uint16_t was = vacpi.pm1_en;
    uint16_t cleared = 0;
    uint32_t reg = vacpi.pm1_sts | (uint32_t)vacpi.pm1_en << 16;
    if (in) {
        *value = bytes_read(reg, offset, size);
    } else {
        for (size_t i = 0; i < size; i++) {
            unsigned int at = offset + i;
            uint8_t b = (uint8_t)(*value >> (8 * i));
            if (at < 2) {
                cleared |= (uint16_t)((uint16_t)b << (8 * at));
                vacpi.pm1_sts &= (uint16_t)~((uint16_t)b << (8 * at));
            } else if (at < 4) {
                vacpi.pm1_en = (uint16_t)((vacpi.pm1_en & ~(0xff << (8 * (at - 2))))
                                        | (uint16_t)b << (8 * (at - 2)));
            }
        }
    }
    bool rtc = (vacpi.pm1_en & PM1_RTC) != 0;
    bool rtc_changed = ((was ^ vacpi.pm1_en) & PM1_RTC) != 0;
    spinlock_release(&vacpi.lock);
    if (in) {
        return;
    }
    // The machine's RTC is the guest's, whose alarm interrupts, and wakes the
    // machine, as the guest enables it, and whose status it clears.
    if ((cleared & PM1_RTC) != 0 && vacpi.rtc_event) {
        uacpi_clear_fixed_event(UACPI_FIXED_EVENT_RTC);
    }
    if (rtc_changed && vacpi.rtc_event) {
        if (rtc) {
            uacpi_enable_fixed_event(UACPI_FIXED_EVENT_RTC);
        } else {
            uacpi_disable_fixed_event(UACPI_FIXED_EVENT_RTC);
        }
    }
    sci_update();
}

static void pm1_cnt_access(
    struct vcpu *v,
    void *ctx,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    (void)v;
    (void)ctx;
    uint32_t reg = PM1_CNT_SCI_EN | (uint32_t)vacpi.slp_typ << PM1_CNT_SLP_TYP_SHIFT;
    if (in) {
        *value = bytes_read(reg, offset, size);
        return;
    }
    uint32_t mask = (size == 4 ? (uint32_t)0xffffffff : ((uint32_t)1 << (8 * size)) - 1)
                 << (8 * offset);
    uint32_t written = (reg & ~mask) | ((*value << (8 * offset)) & mask);
    vacpi.slp_typ = (uint16_t)((written >> PM1_CNT_SLP_TYP_SHIFT) & 7);
    if ((written & PM1_CNT_SLP_EN) == 0) {
        return;
    }
    if (vacpi.slp_typ == SLP_TYP_S5) {
        printf("The guest powers off\n");
        power_off();
    }
    if (vacpi.slp_typ == SLP_TYP_S3 && sleep_offered(SLEEP_S3)) {
        sleep_request(SLEEP_S3);
        return;
    }
    printf("The guest asked for sleep type %u, which it has no _Sx for\n", vacpi.slp_typ);
}

// A GPE block's bytes: its status bits clear where the guest writes 1s, but
// for its own GPE's, which stays set while notifications wait.
static void gpe_access(
    struct vcpu *v,
    void *ctx,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    (void)v;
    const struct gpe_block *b = &vacpi.gpe_blocks[(uintptr_t)ctx];
    spinlock_acquire(&vacpi.lock);
    uint32_t read = 0;
    for (size_t i = 0; i < size; i++) {
        unsigned int at = offset + i;
        bool enable = at >= b->bytes;
        size_t first = b->base + 8 * (size_t)(enable ? at - b->bytes : at);
        uint8_t written = (uint8_t)(*value >> (8 * i));
        for (size_t bit = 0; bit < 8; bit++) {
            size_t gpe = first + bit;
            if (in && enable) {
                read |= (uint32_t)bit_get(vacpi.gpe_en, gpe) << (8 * i + bit);
            } else if (in) {
                read |= (uint32_t)(gpe_status(gpe / 8) >> (gpe % 8) & 1) << (8 * i + bit);
            } else if (enable) {
                bit_set(vacpi.gpe_en, gpe, (written >> bit & 1) != 0);
            } else if ((written >> bit & 1) != 0) {
                bit_set(vacpi.gpe_sts, gpe, false);
            }
        }
    }
    if (in) {
        *value = read;
    }
    spinlock_release(&vacpi.lock);
    if (!in) {
        sci_update();
    }
}

static bool fadt_port(const struct acpi_gas *gas, uint16_t *port);

// One of the firmware's fixed hardware blocks, which stays the host's: the
// guest's own are the virtual ones.
static void block_fadt_ports(const struct acpi_gas *gas, size_t length) {
    uint16_t port;
    if (length != 0 && fadt_port(gas, &port)) {
        io_block(port, length);
    }
}

static bool fadt_port(const struct acpi_gas *gas, uint16_t *port) {
    if (gas->address == 0 || gas->address_space_id != UACPI_ADDRESS_SPACE_SYSTEM_IO
     || gas->address > 0xfffc) {
        return false;
    }
    *port = (uint16_t)gas->address;
    return true;
}

// The machine's FADT GPE block, which the guest has as it is.
static void gpe_block_add(const struct acpi_gas *gas, uint8_t length, uint16_t base) {
    uint16_t port;
    if (length != 0 && length % 2 == 0 && fadt_port(gas, &port)) {
        vacpi.gpe_blocks[vacpi.gpe_block_count++] = (struct gpe_block){
            .port = port, .bytes = (uint8_t)(length / 2), .base = base
        };
    }
}

// The PCI function a device of the namespace is, by its _ADR below a host
// bridge's node, or below a PCI-to-PCI bridge's on that bridge's secondary bus
// (ACPI 6.6, 6.1.1).
static bool node_pci_addr(uacpi_namespace_node *node, struct pci_cfg_addr *addr) {
    uint64_t adr;
    uacpi_namespace_node *parent = uacpi_namespace_node_parent(node);
    if (parent == NULL || uacpi_eval_simple_integer(node, "_ADR", &adr) != UACPI_STATUS_OK) {
        return false;
    }
    const struct pci_host *host = pci_host_scan();
    for (size_t i = 0; i < host->bridge_count; i++) {
        if (host->bridges[i].node == parent) {
            *addr = (struct pci_cfg_addr){
                host->bridges[i].segment, host->bridges[i].bus, (uint8_t)(adr >> 16),
                (uint8_t)adr
            };
            return true;
        }
    }
    struct pci_cfg_addr bridge;
    if (!node_pci_addr(parent, &bridge)) {
        return false;
    }
    uint32_t header = pci_cfg_read(bridge, PCI_HEADER_TYPE, 1) & PCI_HEADER_TYPE_MASK;
    if (header != PCI_HEADER_TYPE_BRIDGE) {
        return false;
    }
    uint8_t bus = (uint8_t)pci_cfg_read(bridge, PCI_SECONDARY_BUS, 1);
    *addr = (struct pci_cfg_addr){ bridge.segment, bus, (uint8_t)(adr >> 16), (uint8_t)adr };
    return true;
}

static uacpi_iteration_decision wake_found(
    void *user,
    uacpi_namespace_node *node,
    uacpi_u32 depth
) {
    (void)user;
    (void)depth;
    uacpi_object *prw;
    if (uacpi_eval(node, "_PRW", NULL, &prw) != UACPI_STATUS_OK || prw == NULL) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    uint64_t gpe;
    if (prw_gpe(prw, &gpe) && gpe_in_blocks(gpe)) {
        vacpi.wakes = heap_grow(
            vacpi.wakes, vacpi.wake_count, &vacpi.wake_capacity, sizeof(struct wake_gpe), 16
        );
        struct wake_gpe wake = { .gpe = (uint16_t)gpe, .device = node };
        wake.pci = node_pci_addr(node, &wake.addr);
        vacpi.wakes[vacpi.wake_count++] = wake;
    }
    uacpi_object_unref(prw);
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static bool gpe_wakes(size_t gpe) {
    for (size_t i = 0; i < vacpi.wake_count; i++) {
        if (vacpi.wakes[i].gpe == gpe) {
            return true;
        }
    }
    return false;
}

// The GPE bitmaps, the devices that GPEs wake, and the guest's own GPE: the
// first that no _PRW gives, which an _Lxx can name.
static void gpes_init(void) {
    for (size_t i = 0; i < vacpi.gpe_block_count; i++) {
        const struct gpe_block *b = &vacpi.gpe_blocks[i];
        uint32_t end = b->base + 8 * (uint32_t)b->bytes;
        vacpi.gpe_count = end > vacpi.gpe_count ? (uint16_t)end : vacpi.gpe_count;
    }
    size_t bytes = gpe_bytes();
    vacpi.gpe_sts = kmalloc(bytes);
    vacpi.gpe_en = kmalloc(bytes);
    vacpi.gpe_armed = kmalloc(bytes);
    vacpi.gpe_runtime = kmalloc(bytes);
    uacpi_namespace_for_each_child(
        uacpi_namespace_root(), wake_found, NULL, UACPI_OBJECT_DEVICE_BIT, UACPI_MAX_DEPTH_ANY,
        NULL
    );
    for (size_t gpe = 0; gpe < vacpi.gpe_count && gpe <= 0xff; gpe++) {
        if (gpe_in_blocks(gpe) && !gpe_wakes(gpe)) {
            vacpi.own_gpe = (uint16_t)gpe;
            return;
        }
    }
    printf("Guest ACPI: every GPE wakes a device, which leaves none for notifications\n");
    vacpi.gpe = false;
    vacpi.gpe_block_count = 0;
}

// Whether uACPI reports the flag of a GPE of the FADT's blocks, or of a fixed
// event's hardware status.
static bool gpe_has(uint16_t gpe, uacpi_event_info flag) {
    uacpi_event_info info = 0;
    return uacpi_gpe_info(NULL, gpe, &info) == UACPI_STATUS_OK && (info & flag) != 0;
}

static bool fixed_status(uacpi_fixed_event event) {
    uacpi_event_info info = 0;
    return uacpi_fixed_event_info(event, &info) == UACPI_STATUS_OK
        && (info & UACPI_EVENT_INFO_HW_STATUS) != 0;
}

void vacpi_sleep_arm(void) {
    if (!vacpi.gpe) {
        return;
    }
    spinlock_acquire(&vacpi.lock);
    memcpy(vacpi.gpe_armed, vacpi.gpe_en, gpe_bytes());
    spinlock_release(&vacpi.lock);
    bit_set(vacpi.gpe_armed, vacpi.own_gpe, false);
    memset(vacpi.gpe_runtime, 0, gpe_bytes());
    for (size_t gpe = 0; gpe < vacpi.gpe_count; gpe++) {
        if (!bit_get(vacpi.gpe_armed, gpe)) {
            continue;
        }
        // What setting a GPE up for wake takes from those the hypervisor's own
        // runs, vacpi_sleep_woken() gives back.
        bool runtime = gpe_has((uint16_t)gpe, UACPI_EVENT_INFO_ENABLED);
        bool set_up = false;
        for (size_t i = 0; i < vacpi.wake_count; i++) {
            if (vacpi.wakes[i].gpe == gpe) {
                uacpi_status status = uacpi_setup_gpe_for_wake(
                    NULL, (uint16_t)gpe, vacpi.wakes[i].device
                );
                set_up |= status == UACPI_STATUS_OK || status == UACPI_STATUS_ALREADY_EXISTS;
            }
        }
        if (!set_up || uacpi_enable_gpe_for_wake(NULL, (uint16_t)gpe) != UACPI_STATUS_OK) {
            printf("GPE %#zx cannot wake the machine, which the guest enabled it to\n", gpe);
            bit_set(vacpi.gpe_armed, gpe, false);
            continue;
        }
        bit_set(vacpi.gpe_runtime, gpe, runtime);
        printf("GPE %#zx wakes the machine, as the guest enabled it to\n", gpe);
    }
}

static bool same_function(struct pci_cfg_addr a, struct pci_cfg_addr b) {
    return a.segment == b.segment && a.bus == b.bus && a.device == b.device
        && a.function == b.function;
}

bool vacpi_sleep_armed_for(struct pci_cfg_addr addr) {
    for (size_t i = 0; vacpi.gpe && i < vacpi.wake_count; i++) {
        const struct wake_gpe *w = &vacpi.wakes[i];
        if (w->pci && same_function(w->addr, addr) && bit_get(vacpi.gpe_armed, w->gpe)) {
            return true;
        }
    }
    return false;
}

void vacpi_sleep_woken(bool slept) {
    uint16_t pm1 = 0;
    if (slept && vacpi.power_button && fixed_status(UACPI_FIXED_EVENT_POWER_BUTTON)) {
        pm1 |= PM1_PWRBTN;
    }
    if (slept && vacpi.rtc_event && fixed_status(UACPI_FIXED_EVENT_RTC)) {
        pm1 |= PM1_RTC;
    }
    spinlock_acquire(&vacpi.lock);
    vacpi.pm1_sts |= pm1;
    spinlock_release(&vacpi.lock);
    for (size_t gpe = 0; vacpi.gpe && gpe < vacpi.gpe_count; gpe++) {
        if (!bit_get(vacpi.gpe_armed, gpe)) {
            continue;
        }
        if (slept && gpe_has((uint16_t)gpe, UACPI_EVENT_INFO_HW_STATUS)) {
            spinlock_acquire(&vacpi.lock);
            bit_set(vacpi.gpe_sts, gpe, true);
            spinlock_release(&vacpi.lock);
            printf("GPE %#zx woke the machine\n", gpe);
        }
        uacpi_disable_gpe_for_wake(NULL, (uint16_t)gpe);
        if (bit_get(vacpi.gpe_runtime, gpe) && !gpe_has((uint16_t)gpe, UACPI_EVENT_INFO_ENABLED)) {
            uacpi_enable_gpe(NULL, (uint16_t)gpe);
        }
        bit_set(vacpi.gpe_armed, gpe, false);
    }
    // The guest's RTC_EN is in the RTC well, which a sleep keeps (Intel
    // 324645-006, 13.8.3.2), where the machine's may have been cleared as it
    // woke.
    spinlock_acquire(&vacpi.lock);
    bool rtc = (vacpi.pm1_en & PM1_RTC) != 0;
    spinlock_release(&vacpi.lock);
    if (slept && rtc && vacpi.rtc_event) {
        uacpi_enable_fixed_event(UACPI_FIXED_EVENT_RTC);
    }
}

void vacpi_wake(void) {
    spinlock_acquire(&vacpi.lock);
    vacpi.pm1_sts |= PM1_WAK;
    spinlock_release(&vacpi.lock);
}

// The hypercall port, where firmware has its SMI command port: virt/exit.c
// takes the legacy BIOS's hypercalls from it first, the guest's AML rings the
// mailbox there, and nothing else written there does anything, nor does it
// read but all ones.
static void command_access(
    struct vcpu *v,
    void *ctx,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    (void)ctx;
    (void)offset;
    (void)size;
    if (in) {
        *value = 0xffffffff;
    } else if ((uint8_t)*value == MAILBOX_RING && vacpi.mailbox != 0) {
        mailbox_ring(v);
    }
}

void vacpi_init(void) {
    struct io_handler command = {
        .base = HYPERCALL_PORT, .count = 1, .access = command_access, .bytes = true
    };
    io_register(&command);
    if (!acpi_init()) {
        return;
    }
    vacpi.active = true;

    // The guest's PM1 and GPE registers are where the host's are, trapped.
    struct acpi_fadt *fadt;
    if (uacpi_table_fadt(&fadt) == UACPI_STATUS_OK) {
        vacpi.pm1 = fadt_port(&fadt->x_pm1a_evt_blk, &vacpi.pm1_evt)
                 && fadt_port(&fadt->x_pm1a_cnt_blk, &vacpi.pm1_cnt);
        gpe_block_add(&fadt->x_gpe0_blk, fadt->gpe0_blk_len, 0);
        vacpi.gpe = vacpi.gpe_block_count != 0;
        if (vacpi.gpe) {
            gpe_block_add(&fadt->x_gpe1_blk, fadt->gpe1_blk_len, fadt->gpe1_base);
        }
        vacpi.power_button = vacpi.pm1 && (fadt->flags & ACPI_PWR_BUTTON) == 0;
        block_fadt_ports(&fadt->x_pm1a_evt_blk, fadt->pm1_evt_len);
        block_fadt_ports(&fadt->x_pm1b_evt_blk, fadt->pm1_evt_len);
        block_fadt_ports(&fadt->x_pm1a_cnt_blk, fadt->pm1_cnt_len);
        block_fadt_ports(&fadt->x_pm1b_cnt_blk, fadt->pm1_cnt_len);
        block_fadt_ports(&fadt->x_pm2_cnt_blk, fadt->pm2_cnt_len);
        block_fadt_ports(&fadt->x_gpe0_blk, fadt->gpe0_blk_len);
        block_fadt_ports(&fadt->x_gpe1_blk, fadt->gpe1_blk_len);
        if (fadt->smi_cmd != 0 && fadt->smi_cmd <= 0xffff) {
            io_block((uint16_t)fadt->smi_cmd, 1);
        }
        // The guest's PM timer is the machine's where it is sound.
        if (pm_timer_sound()) {
            io_pass(pm_timer_port(), 4);
        } else if (pm_timer_port() != 0) {
            struct io_handler tmr = {
                .base = pm_timer_port(), .count = 4, .access = pm_tmr_access
            };
            io_register(&tmr);
            printf("The guest's PM timer counts from the TSC\n");
        }
    }
    if (vacpi.pm1) {
        struct io_handler evt = { .base = vacpi.pm1_evt, .count = 4, .access = pm1_evt_access };
        struct io_handler cnt = { .base = vacpi.pm1_cnt, .count = 2, .access = pm1_cnt_access };
        io_register(&evt);
        io_register(&cnt);
    }
    acpi_lock();
    if (vacpi.gpe) {
        gpes_init();
    }
    acpi_unlock();
    for (size_t i = 0; i < vacpi.gpe_block_count; i++) {
        // Each register of the block is a byte (ACPI 6.6, 4.8.4.1), so the
        // bytes of a wider access that run past the block go to the ports they
        // are for.
        struct io_handler gpe = {
            .base = vacpi.gpe_blocks[i].port,
            .count = 2 * (size_t)vacpi.gpe_blocks[i].bytes,
            .access = gpe_access,
            .ctx = (void *)(uintptr_t)i,
            .bytes = true
        };
        io_register(&gpe);
    }

    uint32_t irq;
    if (acpi_sci_irq(&irq)) {
        uint32_t gsi = irq < 16 ? irq_isa_gsi(irq) : irq;
        if (gsi != UINT32_MAX) {
            vacpi.sci = true;
            vacpi.sci_gsi = gsi;
            irq_take_host_line(gsi, acpi_sci_interrupt, NULL);
        }
    }
    uint16_t gpe0 = vacpi.gpe ? vacpi.gpe_blocks[0].port : 0;
    printf(
        "Guest ACPI: SCI on GSI %d, PM1 at %#x/%#x, GPE0 at %#x, PM timer at %#x%s\n",
        vacpi.sci ? (int)vacpi.sci_gsi : -1, vacpi.pm1_evt, vacpi.pm1_cnt, gpe0, pm_timer_port(),
        vacpi.power_button ? ", power button" : ""
    );
    if (vacpi.gpe) {
        printf(
            "Guest ACPI: %u GPEs, as the machine numbers them, %zu devices' _PRW giving one, "
            "notifications on GPE %#x\n",
            vacpi.gpe_count, vacpi.wake_count, vacpi.own_gpe
        );
    }

    acpi_lock();
    uacpi_status status = uacpi_install_notify_handler(uacpi_namespace_root(), notify, NULL);
    if (status != UACPI_STATUS_OK) {
        printf(
            "The firmware's notifications do not reach the guest: %s\n",
            uacpi_status_to_string(status)
        );
    }
    if (vacpi.power_button) {
        status = uacpi_install_fixed_event_handler(
            UACPI_FIXED_EVENT_POWER_BUTTON, power_button, NULL
        );
        if (status != UACPI_STATUS_OK) {
            printf(
                "The power button does not reach the guest: %s\n",
                uacpi_status_to_string(status)
            );
        }
    }
    // Off until the guest enables it.
    if (vacpi.pm1) {
        status = uacpi_install_fixed_event_handler(UACPI_FIXED_EVENT_RTC, rtc_alarm, NULL);
        if (status == UACPI_STATUS_OK) {
            uacpi_disable_fixed_event(UACPI_FIXED_EVENT_RTC);
            vacpi.rtc_event = true;
        } else {
            printf(
                "The RTC's alarm does not reach the guest: %s\n",
                uacpi_status_to_string(status)
            );
        }
    }
    acpi_unlock();
}
