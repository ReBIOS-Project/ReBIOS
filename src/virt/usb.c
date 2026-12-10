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
#include <tendril/glue.h>
#include <tendril/hid.h>
#include <tendril/tendril.h>
#include <virt/usb.h>
#include <core.h>
#include <handoff.h>
#include <hw/pci_cfg.h>
#include <hw/pci_enum.h>
#include <hw/pci_regs.h>
#include <lib/heap.h>
#include <lib/log.h>
#include <lib/time.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/cpu.h>
#include <sys/mm.h>
#include <sys/smp.h>
#include <sys/thread.h>
#include <sys/x86.h>
#include <virt/hv_timer.h>
#include <virt/kbc.h>
#include <virt/layout.h>
#include <virt/usb_controller.h>
#include <virt/usb_disk.h>
#include <virt/usb_legacy.h>
#include <virt/vacpi.h>
#include <virt/vcpu.h>

// USB legacy support, as a BIOS's is to a PC: the hypervisor has the machine's
// controllers until the OS takes them, with their keyboards and mice feeding
// the 8042 and their disks the legacy BIOS. All of Tendril runs in one thread,
// on one processor at a time, an idle one where there is one, whose waits
// leave the guest its time.

#define MAX_CONTROLLERS 16
#define MAX_KEYBOARDS 8

#define UHCI_BAR 4

// Enough for a controller's rings and scratchpad, and a transfer's bounce
// buffer, each; devices reach it where the guest's memory map keeps it for
// them.
#define POOL_EACH ((size_t)4 << 20)
#define POOL_ALIGN ((uint32_t)1 << 21)

// Without interrupts it all goes by polling, seldom with nothing to look
// after.
#define POLL_NS ((uint64_t)4000000)
#define POLL_IDLE_NS ((uint64_t)50000000)
// What the guest gets between slices of work under way, a slice being
// CPU_SLICE_NS long. The library's waits go by the clock, so that they take no
// longer for it.
#define WORK_GAP_NS ((uint64_t)3000000)

// The span of a PS/2 mouse's counts an absolute pointer's range is made into.
#define ABSOLUTE_SPAN 2048

// Linux 7.3.8's drivers/usb/host/pci-quirks.c, usb_disable_xhci_ports().
#define INTEL_XUSB2PR 0xd0
#define INTEL_USB3_PSSEN 0xd8

static struct usb_controller controllers[MAX_CONTROLLERS];
static size_t controller_count;
static struct thread thread;
static _Atomic(bool) started;
static struct hv_timer tick;
static uint64_t tick_wake;
static _Atomic(bool) all_ready;
// The thread did not get to the end of its work in its last slice.
static _Atomic(bool) mid_work;
// A processor runs the thread, which any one may, one at a time.
static _Atomic(bool) running;
// The processor that ran the last slice, whose timer brings the next
// (usb_keeper_deadline()). The boot processor's brings it too, a poll's span
// later where another keeps it, in case that one stops taking turns, as one
// that waits for a start-up IPI does.
static _Atomic(struct cpu *) keeper;
#define KEEPER_SLACK_NS POLL_IDLE_NS
// What the machine's sleep asks of the thread, between its polls: the
// controllers it drives suspended before, and resumed after, then polled as
// ever until their devices are ready again, as at the guest's start, within as
// long as a disk may take to be ready (Tendril's docs/API.md,
// tendril_hc_ready()).
#define SLEEP_NONE 0
#define SLEEP_SUSPEND 1
#define SLEEP_SUSPENDED 2
#define SLEEP_RESUME 3
#define SLEEP_SETTLING 4
#define SETTLE_NS ((uint64_t)15000000000)
static _Atomic(int) sleep_step;
static uint64_t settle_deadline;

static uint8_t *pool;
static uintptr_t pool_bus;
static size_t pool_pages;
static uint8_t *pool_used;

struct usb_hid {
    struct tendril_hid *hid;
    struct usb_hid *next;
    // The buttons it holds, as its last event gave them.
    uint32_t buttons;
    bool placed;
    int32_t x;
    int32_t y;
};

static struct usb_hid *hids;
static struct tendril_hid *keyboards[MAX_KEYBOARDS];
static uint8_t leds;
static size_t hid_devices;

void *usb_dma_alloc(size_t size, size_t align, uintptr_t *bus) {
    size_t pages = page_count(size);
    size_t step = align > PAGE_SIZE ? align / PAGE_SIZE : 1;
    // The pool itself is aligned as far as anyone asks.
    for (size_t first = 0; first + pages <= pool_pages; first += step) {
        size_t n = 0;
        while (n < pages && pool_used[first + n] == 0) {
            n++;
        }
        if (n == pages) {
            memset(pool_used + first, 1, pages);
            *bus = pool_bus + first * PAGE_SIZE;
            return pool + first * PAGE_SIZE;
        }
    }
    return NULL;
}

void usb_dma_free(void *ptr, size_t size) {
    size_t first = (size_t)((uint8_t *)ptr - pool) / PAGE_SIZE;
    memset(pool_used + first, 0, page_count(size));
}

void *tendril_glue_alloc(size_t size) {
    return kmalloc(size);
}

void tendril_glue_free(void *ptr, size_t size) {
    (void)size;
    kfree(ptr);
}

void *tendril_glue_dma_alloc(void *ctx, size_t size, size_t align, bool dma32, uint64_t *dma) {
    // All of it is below 4 GiB.
    (void)ctx;
    (void)dma32;
    uintptr_t bus;
    void *ptr = usb_dma_alloc(size, align, &bus);
    if (ptr != NULL) {
        *dma = bus;
    }
    return ptr;
}

void tendril_glue_dma_free(void *ctx, void *ptr, size_t size) {
    (void)ctx;
    usb_dma_free(ptr, size);
}

// Anything else the library bounces: the IOMMU has device addresses only for
// the guest's memory, which the guest's addresses are.
size_t tendril_glue_dma_map(void *ctx, void *ptr, size_t size, int dir, uint64_t *dma) {
    (void)ctx;
    (void)dir;
    uint8_t *p = ptr;
    if (p < pool || p >= pool + pool_pages * PAGE_SIZE
     || size > (size_t)(pool + pool_pages * PAGE_SIZE - p)) {
        return 0;
    }
    *dma = pool_bus + (size_t)(p - pool);
    return size;
}

void tendril_glue_dma_unmap(void *ctx, void *ptr, size_t size, int dir, uint64_t dma) {
    (void)ctx;
    (void)ptr;
    (void)size;
    (void)dir;
    (void)dma;
}

void tendril_glue_dma_barrier(void) {
    asm volatile ("mfence" ::: "memory");
}

uint8_t tendril_glue_read8(void *ctx, uint32_t offset) {
    struct usb_controller *c = ctx;
    if (c->mmio == NULL) {
        return inb((uint16_t)(c->port + offset));
    }
    return *(volatile uint8_t *)(c->mmio + offset);
}

uint16_t tendril_glue_read16(void *ctx, uint32_t offset) {
    struct usb_controller *c = ctx;
    if (c->mmio == NULL) {
        return inw((uint16_t)(c->port + offset));
    }
    return *(volatile uint16_t *)(c->mmio + offset);
}

uint32_t tendril_glue_read32(void *ctx, uint32_t offset) {
    struct usb_controller *c = ctx;
    if (c->mmio == NULL) {
        return inl((uint16_t)(c->port + offset));
    }
    return *(volatile uint32_t *)(c->mmio + offset);
}

void tendril_glue_write8(void *ctx, uint32_t offset, uint8_t value) {
    struct usb_controller *c = ctx;
    asm volatile ("" ::: "memory");
    if (c->mmio == NULL) {
        outb((uint16_t)(c->port + offset), value);
    } else {
        *(volatile uint8_t *)(c->mmio + offset) = value;
    }
}

void tendril_glue_write16(void *ctx, uint32_t offset, uint16_t value) {
    struct usb_controller *c = ctx;
    asm volatile ("" ::: "memory");
    if (c->mmio == NULL) {
        outw((uint16_t)(c->port + offset), value);
    } else {
        *(volatile uint16_t *)(c->mmio + offset) = value;
    }
}

void tendril_glue_write32(void *ctx, uint32_t offset, uint32_t value) {
    struct usb_controller *c = ctx;
    asm volatile ("" ::: "memory");
    if (c->mmio == NULL) {
        outl((uint16_t)(c->port + offset), value);
    } else {
        *(volatile uint32_t *)(c->mmio + offset) = value;
    }
}

uint8_t tendril_glue_pci_read8(void *ctx, uint16_t offset) {
    struct usb_controller *c = ctx;
    return (uint8_t)pci_cfg_read(c->f->addr, offset, 1);
}

uint16_t tendril_glue_pci_read16(void *ctx, uint16_t offset) {
    struct usb_controller *c = ctx;
    return (uint16_t)pci_cfg_read(c->f->addr, offset, 2);
}

uint32_t tendril_glue_pci_read32(void *ctx, uint16_t offset) {
    struct usb_controller *c = ctx;
    return pci_cfg_read(c->f->addr, offset, 4);
}

void tendril_glue_pci_write8(void *ctx, uint16_t offset, uint8_t value) {
    struct usb_controller *c = ctx;
    pci_cfg_write(c->f->addr, offset, 1, value);
}

void tendril_glue_pci_write16(void *ctx, uint16_t offset, uint16_t value) {
    struct usb_controller *c = ctx;
    pci_cfg_write(c->f->addr, offset, 2, value);
}

void tendril_glue_pci_write32(void *ctx, uint16_t offset, uint32_t value) {
    struct usb_controller *c = ctx;
    pci_cfg_write(c->f->addr, offset, 4, value);
}

bool tendril_glue_pci_find_read8(
    void *ctx,
    uint16_t vendor,
    uint16_t device,
    uint16_t offset,
    uint8_t *value
) {
    (void)ctx;
    const struct pci_enum_topology *t = pci_enum_topology();
    for (size_t i = 0; t != NULL && i < t->function_count; i++) {
        const struct pci_enum_function *f = &t->functions[i];
        if (f->vendor_id == vendor && f->device_id == device) {
            *value = (uint8_t)pci_cfg_read(f->addr, offset, 1);
            return true;
        }
    }
    return false;
}

uint64_t tendril_glue_time_ns(void) {
    return time_ns();
}

// One thread does all of it.
void tendril_glue_lock(void *ctx) {
    (void)ctx;
}

void tendril_glue_unlock(void *ctx) {
    (void)ctx;
}

void tendril_glue_log(int level, const char *message) {
    (void)level;
    printf("USB: %s\n", message);
}

static void hid_attach(struct tendril_hid *hid) {
    struct usb_hid *h = kmalloc(sizeof(struct usb_hid));
    h->hid = hid;
    h->next = hids;
    hids = h;
    tendril_hid_set_user(hid, h);
    hid_devices++;
    if ((tendril_hid_kinds(hid) & TENDRIL_HID_KEYBOARD) == 0) {
        return;
    }
    for (size_t i = 0; i < MAX_KEYBOARDS; i++) {
        if (keyboards[i] == NULL) {
            keyboards[i] = hid;
            tendril_hid_set_leds(hid, leds);
            break;
        }
    }
}

// The keys and buttons it still held came up before, as Tendril releases them
// (its docs/API.md, the HID class driver).
static void hid_detach(struct tendril_hid *hid) {
    struct usb_hid *h = tendril_hid_user(hid);
    for (size_t i = 0; i < MAX_KEYBOARDS; i++) {
        if (keyboards[i] == hid) {
            keyboards[i] = NULL;
        }
    }
    for (struct usb_hid **link = &hids; *link != NULL; link = &(*link)->next) {
        if (*link == h) {
            *link = h->next;
            break;
        }
    }
    kfree(h);
    hid_devices--;
}

static void hid_key(struct tendril_hid *hid, uint16_t key, bool pressed, uint8_t modifiers) {
    (void)hid;
    kbc_key(key, pressed, modifiers);
}

static int32_t absolute_counts(int32_t value, int32_t min, int32_t max) {
    int64_t span = (int64_t)max - min + 1;
    if (span <= 0) {
        return 0;
    }
    return (int32_t)(((int64_t)value - min) * ABSOLUTE_SPAN / span);
}

// The buttons any pointer holds, which the 8042's mouse reports as one, as
// keyboard controllers that merge mice report the OR of the buttons each last
// gave (Active PS/2 Multiplexing 1.1, 2.2).
static uint32_t hid_buttons(void) {
    uint32_t buttons = 0;
    for (const struct usb_hid *h = hids; h != NULL; h = h->next) {
        buttons |= h->buttons;
    }
    return buttons;
}

static void hid_pointer(struct tendril_hid *hid, const struct tendril_hid_pointer_event *event) {
    struct usb_hid *h = tendril_hid_user(hid);
    int32_t dx = event->dx;
    int32_t dy = event->dy;
    if (event->absolute) {
        int32_t x = absolute_counts(event->x, event->x_min, event->x_max);
        int32_t y = absolute_counts(event->y, event->y_min, event->y_max);
        dx = h->placed ? x - h->x : 0;
        dy = h->placed ? y - h->y : 0;
        h->placed = true;
        h->x = x;
        h->y = y;
    }
    h->buttons = event->buttons;
    kbc_pointer(dx, dy, event->wheel, hid_buttons());
}

static const struct tendril_hid_callbacks hid_callbacks = {
    .attach = hid_attach,
    .detach = hid_detach,
    .key = hid_key,
    .pointer = hid_pointer
};

static void leds_follow(void) {
    uint8_t now = kbc_leds();
    if (now == leds) {
        return;
    }
    leds = now;
    for (size_t i = 0; i < MAX_KEYBOARDS; i++) {
        if (keyboards[i] != NULL) {
            tendril_hid_set_leds(keyboards[i], now);
        }
    }
}

static void controller_let_go(struct usb_controller *c) {
    if (c->hc != NULL) {
        bool routes = c->type == TENDRIL_HC_XHCI && c->ports_to_ehci;
        tendril_hc_remove(c->hc);
        c->hc = NULL;
        if (routes) {
            pci_cfg_write(c->f->addr, INTEL_USB3_PSSEN, 4, 0);
            pci_cfg_write(c->f->addr, INTEL_XUSB2PR, 4, 0);
        }
    }
    atomic_store_explicit(&c->state, USB_CONTROLLER_STATE_RELEASED, memory_order_release);
    usb_legacy_disown(c);
    // An OS without xHCI's driver wants the ports its EHCI driver can reach,
    // as a BIOS's setting that leaves them to the OS gives it.
    if (c->type != TENDRIL_HC_EHCI) {
        return;
    }
    for (size_t i = 0; i < controller_count; i++) {
        struct usb_controller *x = &controllers[i];
        if (x->hc != NULL
         && (tendril_hc_quirks(x->hc) & TENDRIL_HC_QUIRK_INTEL_PORT_ROUTING) != 0) {
            x->ports_to_ehci = true;
            usb_release(x, "its ports go to the EHCI controller that the guest took");
        }
    }
}

// Its registers are its BAR's, all of it that is mapped, which Tendril keeps
// within where a broken controller's registers point past it (Tendril's
// docs/API.md, tendril_hc_add()).
static void controller_take(struct usb_controller *c) {
    struct tendril_hc_config config = {
        .type = c->type, .ctx = c, .pci = true, .irq = false, .quirks = 0,
        .regs_size = c->mmio != NULL ? c->mmio_size : c->port_count
    };
    int status = tendril_hc_add(&config, &c->hc);
    if (status != TENDRIL_OK) {
        printf(
            "USB: controller %02x:%02x.%x stays the guest's: %s\n",
            c->f->addr.bus, c->f->addr.device, c->f->addr.function, tendril_status_str(status)
        );
        controller_let_go(c);
        return;
    }
    atomic_store_explicit(&c->state, USB_CONTROLLER_STATE_OWNED, memory_order_release);
}

// A controller that does not suspend is stopped, and one that does not resume
// taken over again, as one that loses its state is (Tendril's docs/API.md,
// tendril_hc_resume()).
static void sleep_work(int step) {
    for (size_t i = 0; i < controller_count; i++) {
        struct usb_controller *c = &controllers[i];
        if (c->hc == NULL) {
            continue;
        }
        int status;
        if (step == SLEEP_SUSPEND) {
            // Its devices wake the machine where the guest enabled the GPE its
            // _PRW gives, as an OS driving it would have them.
            bool wake = vacpi_sleep_armed_for(c->f->addr);
            status = tendril_hc_suspend(c->hc, wake);
            if (wake && status == TENDRIL_OK) {
                printf(
                    "USB: controller %02x:%02x.%x's devices can wake the machine\n",
                    c->f->addr.bus, c->f->addr.device, c->f->addr.function
                );
            }
        } else {
            status = tendril_hc_resume(c->hc);
        }
        if (status == TENDRIL_OK) {
            continue;
        }
        printf(
            "USB: controller %02x:%02x.%x does not %s (%s), and is taken over again after "
            "waking\n",
            c->f->addr.bus, c->f->addr.device, c->f->addr.function,
            step == SLEEP_SUSPEND ? "suspend" : "resume", tendril_status_str(status)
        );
        tendril_hc_remove(c->hc);
        c->hc = NULL;
        atomic_store_explicit(&c->state, USB_CONTROLLER_STATE_WAITING, memory_order_release);
    }
    settle_deadline = time_ns() + SETTLE_NS;
    int done = step == SLEEP_SUSPEND ? SLEEP_SUSPENDED : SLEEP_SETTLING;
    atomic_store_explicit(&sleep_step, done, memory_order_release);
}

static void usb_main(void *arg) {
    (void)arg;
    tendril_hid_register(&hid_callbacks, 0);
    usb_disk_register();
    for (;;) {
        int step = atomic_load_explicit(&sleep_step, memory_order_acquire);
        if (step == SLEEP_SUSPEND || step == SLEEP_RESUME) {
            sleep_work(step);
            continue;
        }
        if (step == SLEEP_SUSPENDED) {
            thread_sleep(time_ns() + POLL_IDLE_NS);
            continue;
        }
        // What Tendril is asked from outside its callbacks can leave it work,
        // or arm timers, that only a poll after the call takes up (Tendril's
        // docs/API.md, Conventions): the asking comes before the polls.
        usb_disk_work();
        leds_follow();
        // EHCI controllers are taken before their UHCI and OHCI companions,
        // which have the ports until then and would take high-speed devices at
        // full speed (Tendril's docs/API.md, tendril_hc_add()), as Linux 7.3.8
        // loads ehci_pci before uhci_pci and ohci_pci (their MODULE_SOFTDEP).
        for (size_t i = 0; i < controller_count; i++) {
            struct usb_controller *c = &controllers[i];
            int state = atomic_load_explicit(&c->state, memory_order_acquire);
            if (c->type == TENDRIL_HC_EHCI && state == USB_CONTROLLER_STATE_WAITING
             && atomic_load_explicit(&c->release_why, memory_order_acquire) == NULL) {
                controller_take(c);
            }
        }
        uint64_t next = UINT64_MAX;
        bool ready = true;
        for (size_t i = 0; i < controller_count; i++) {
            struct usb_controller *c = &controllers[i];
            int state = atomic_load_explicit(&c->state, memory_order_acquire);
            if (state == USB_CONTROLLER_STATE_RELEASED) {
                continue;
            }
            const char *why = atomic_load_explicit(&c->release_why, memory_order_acquire);
            if (why != NULL) {
                printf(
                    "USB: the guest takes controller %02x:%02x.%x, as %s\n",
                    c->f->addr.bus, c->f->addr.device, c->f->addr.function, why
                );
                controller_let_go(c);
                continue;
            }
            if (state == USB_CONTROLLER_STATE_WAITING) {
                controller_take(c);
            }
            if (c->hc != NULL) {
                uint64_t deadline = tendril_hc_poll(c->hc);
                next = deadline < next ? deadline : next;
                ready = ready && tendril_hc_ready(c->hc);
            }
        }
        atomic_store_explicit(&all_ready, ready, memory_order_release);
        if (step == SLEEP_SETTLING && (ready || time_ns() > settle_deadline)) {
            if (!ready) {
                printf("USB: devices still not ready after waking, the guest goes on\n");
            }
            atomic_store_explicit(&sleep_step, SLEEP_NONE, memory_order_release);
        }
        uint64_t poll = time_ns() + (hid_devices != 0 || !ready ? POLL_NS : POLL_IDLE_NS);
        thread_sleep(next < poll ? next : poll);
    }
}

bool usb_ready(void) {
    return !atomic_load_explicit(&started, memory_order_relaxed)
        || atomic_load_explicit(&all_ready, memory_order_acquire);
}

void usb_kick(void) {
    thread_wake(&thread);
    vcpu_kick(smp_cpu(0));
}

void usb_release(struct usb_controller *c, const char *why) {
    const char *none = NULL;
    bool first = atomic_compare_exchange_strong_explicit(
        &c->release_why, &none, why, memory_order_acq_rel, memory_order_acquire
    );
    if (first) {
        usb_kick();
    }
}

struct usb_controller *usb_controller_of(const struct tendril_hc *hc) {
    for (size_t i = 0; i < controller_count; i++) {
        if (controllers[i].hc == hc) {
            return &controllers[i];
        }
    }
    return NULL;
}

static void controller_add(const struct pci_enum_function *f, int type) {
    if (controller_count == MAX_CONTROLLERS) {
        return;
    }
    struct usb_controller *c = &controllers[controller_count];
    c->f = f;
    c->type = type;
    size_t index = type == TENDRIL_HC_UHCI ? UHCI_BAR : 0;
    const struct pci_enum_bar *bar = &f->bars[index];
    if (bar->size == 0 || bar->base == 0) {
        return;
    }
    if (type == TENDRIL_HC_UHCI) {
        if (bar->kind != PCI_ENUM_BAR_IO) {
            return;
        }
        c->port = (uint16_t)bar->base;
        c->port_count = bar->size;
    } else {
        if (bar->kind == PCI_ENUM_BAR_IO) {
            return;
        }
        mm_map_device(bar->base, bar->size);
        c->mmio = (volatile uint8_t *)bar->base;
        c->mmio_size = bar->size;
    }
    controller_count++;
}

static void tick_fired(void *ctx) {
    (void)ctx;
}

void usb_init(void) {
    if (core_handoff->config.legacy_usb == 0) {
        return;
    }
    const struct pci_enum_topology *t = pci_enum_topology();
    for (size_t i = 0; t != NULL && i < t->function_count; i++) {
        const struct pci_enum_function *f = &t->functions[i];
        int type;
        uint32_t class_code = (uint32_t)f->base_class << 16 | (uint32_t)f->subclass << 8
                            | f->prog_if;
        if (f->base_class == PCI_BASE_CLASS_SERIAL && f->subclass == PCI_SUBCLASS_SERIAL_USB
         && tendril_pci_hc_type(class_code, &type)) {
            controller_add(f, type);
        }
    }
    if (controller_count == 0) {
        return;
    }

    size_t size = (controller_count + 1) * POOL_EACH;
    uintptr_t hpa;
    pool_bus = layout_take_reserved(size, POOL_ALIGN, &hpa);
    if (pool_bus == 0) {
        printf("USB: no memory for its devices to reach\n");
        controller_count = 0;
        return;
    }
    pool = (uint8_t *)hpa;
    pool_pages = size / PAGE_SIZE;
    pool_used = kmalloc(pool_pages);

    for (size_t i = 0; i < controller_count; i++) {
        struct usb_controller *c = &controllers[i];
        if (!usb_legacy_own(c)) {
            printf(
                "USB: controller %02x:%02x.%x stays the guest's\n",
                c->f->addr.bus, c->f->addr.device, c->f->addr.function
            );
            atomic_store_explicit(&c->state, USB_CONTROLLER_STATE_RELEASED, memory_order_relaxed);
        }
    }
    tick.fired = tick_fired;
    hv_timer_add(&tick);
}

void usb_start(void) {
    if (controller_count == 0) {
        return;
    }
    thread_init(&thread, usb_main, NULL);
    atomic_store_explicit(&started, true, memory_order_release);
}

void usb_slice(bool guest_waiting) {
    if (!atomic_load_explicit(&started, memory_order_acquire)
     || atomic_exchange_explicit(&running, true, memory_order_acquire)) {
        return;
    }
    if (guest_waiting && atomic_load_explicit(&mid_work, memory_order_relaxed)) {
        thread_wake(&thread);
    }
    uint64_t before = time_ns();
    if (atomic_load_explicit(&thread.wake, memory_order_acquire) <= before) {
        thread_run(&thread);
        bool more = atomic_load_explicit(&thread.wake, memory_order_acquire) <= time_ns();
        if (more) {
            atomic_store_explicit(&thread.wake, time_ns() + WORK_GAP_NS, memory_order_release);
        }
        atomic_store_explicit(&mid_work, more, memory_order_release);
    }
    // A timer brings the next one, as the guest may not. The boot processor's
    // tick moves later without its taking an exit for it.
    struct cpu *self = this_cpu();
    atomic_store_explicit(&keeper, self, memory_order_release);
    uint64_t now = time_ns();
    uint64_t wake = atomic_load_explicit(&thread.wake, memory_order_acquire);
    uint64_t at = self->bsp ? wake : wake + KEEPER_SLACK_NS;
    uint64_t armed = atomic_load_explicit(&tick.deadline, memory_order_acquire);
    if (at <= now || at != tick_wake || armed == 0) {
        tick_wake = at;
        uint64_t delay = at > now ? at - now : 0;
        uint64_t tsc = rdtsc() + delay * time_tsc_hz() / 1000000000;
        if (self->bsp) {
            hv_timer_set(&tick, tsc);
        } else {
            hv_timer_later(&tick, tsc);
        }
    }
    atomic_store_explicit(&running, false, memory_order_release);
}

// Has the thread carry out a step of the machine's sleep, the guest waiting.
static void sleep_ask(int step, int done) {
    if (!atomic_load_explicit(&started, memory_order_acquire)) {
        return;
    }
    atomic_store_explicit(&sleep_step, step, memory_order_release);
    while (atomic_exchange_explicit(&running, true, memory_order_acquire)) {
        cpu_relax();
    }
    while (atomic_load_explicit(&sleep_step, memory_order_acquire) != done) {
        thread_wake(&thread);
        thread_run(&thread);
    }
    atomic_store_explicit(&running, false, memory_order_release);
}

void usb_suspend(void) {
    sleep_ask(SLEEP_SUSPEND, SLEEP_SUSPENDED);
}

void usb_resume(void) {
    sleep_ask(SLEEP_RESUME, SLEEP_NONE);
}

uint64_t usb_keeper_deadline(const struct cpu *cpu) {
    if (!atomic_load_explicit(&started, memory_order_acquire)
     || atomic_load_explicit(&keeper, memory_order_acquire) != cpu) {
        return 0;
    }
    uint64_t now = time_ns();
    uint64_t tsc = rdtsc();
    uint64_t wake = atomic_load_explicit(&thread.wake, memory_order_acquire);
    return wake > now ? tsc + (wake - now) * time_tsc_hz() / 1000000000 : tsc;
}

bool usb_working(void) {
    return atomic_load_explicit(&started, memory_order_acquire)
        && (atomic_load_explicit(&mid_work, memory_order_acquire)
         || atomic_load_explicit(&thread.wake, memory_order_acquire) <= time_ns());
}
