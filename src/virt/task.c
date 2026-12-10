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
#include <virt/task.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/x86.h>
#include <virt/guest_mem.h>
#include <virt/pmu.h>
#include <virt/vcpu.h>
#include <virt/vmx.h>

// The 32-bit and 16-bit TSS, SDM 325462-093 Vol. 3A, Figures 10-2 and 10-10.
#define TSS32_CR3 0x1c
#define TSS32_EIP 0x20
#define TSS32_EFLAGS 0x24
#define TSS32_GPRS 0x28
#define TSS32_SEGS 0x48
#define TSS32_LDT 0x60
#define TSS32_TRAP 0x64
#define TSS32_SIZE 0x68
#define TSS16_IP 0x0e
#define TSS16_FLAGS 0x10
#define TSS16_GPRS 0x12
#define TSS16_SEGS 0x22
#define TSS16_LDT 0x2a
#define TSS16_SIZE 0x2c

#define DESC_TYPE_MASK ((uint32_t)0xf)
#define DESC_TYPE_BUSY ((uint32_t)0x2)
#define DESC_TYPE_32BIT ((uint32_t)0x8)
#define DESC_TYPE_LDT ((uint32_t)0x2)
#define DESC_S ((uint32_t)1 << 4)
#define DESC_P ((uint32_t)1 << 7)
#define DESC_CODE ((uint32_t)1 << 3)
// Readable for code, writable for data.
#define DESC_RW ((uint32_t)1 << 1)
#define DESC_CONFORMING ((uint32_t)1 << 2)
// Expand-down for data.
#define DESC_EXPAND_DOWN ((uint32_t)1 << 2)
#define DESC_ACCESSED ((uint32_t)1 << 0)
#define DESC_G ((uint32_t)1 << 11)

#define SELECTOR_TI ((uint32_t)1 << 2)
#define SELECTOR_RPL ((uint32_t)3)

// The EFLAGS bits that are not reserved (SDM 325462-093 Vol. 1, Figure 3-8).
#define EFLAGS_DEFINED ((uint32_t)0x3f7fd5)

// DR6's task switch flag (SDM 325462-093 Vol. 3B, 20.2.3).
#define DR6_BT ((uint64_t)1 << 15)

// The segment registers in the order both TSS formats keep them.
static const size_t tss_segs[] = {
    VCPU_SEG_ES, VCPU_SEG_CS, VCPU_SEG_SS, VCPU_SEG_DS, VCPU_SEG_FS, VCPU_SEG_GS
};

struct desc {
    uint32_t lo;
    uint32_t hi;
};

static uint32_t desc_attrib(struct desc d) {
    return ((d.hi >> 8) & 0xff) | ((d.hi >> 12) & 0xf00);
}

static uintptr_t desc_base(struct desc d) {
    return (d.lo >> 16) | (d.hi & 0xff) << 16 | (d.hi & 0xff000000);
}

static uint32_t desc_limit(struct desc d) {
    uint32_t limit = (d.lo & 0xffff) | (d.hi & 0xf0000);
    if ((desc_attrib(d) & DESC_G) != 0) {
        limit = limit << 12 | 0xfff;
    }
    return limit;
}

struct switcher {
    struct vcpu *v;
    const struct task_event *event;
    // Whether an exception is already on its way to the guest.
    bool faulted;
    struct vcpu_segment ldtr;
};

// The exception classes of SDM 325462-093 Vol. 3A, Table 7-4.
static bool contributory(uint8_t vector) {
    return vector == 0 || (vector >= VECTOR_TS && vector <= VECTOR_GP) || vector == VECTOR_CP;
}

static bool page_fault_class(uint8_t vector) {
    return vector == VECTOR_PF || vector == VECTOR_VE;
}

// An exception while the switch delivers a hardware exception, before the
// commit point or after it, interrupts that delivery, which makes it a double
// fault or a shutdown as SDM 325462-093 Vol. 3A, Table 7-5 says.
static void deliver(struct switcher *s, uint8_t vector, uint32_t error, uintptr_t linear) {
    if (s->faulted) {
        return;
    }
    s->faulted = true;
    const struct task_event *e = s->event;
    if (e != NULL && e->exception) {
        bool serious = contributory(vector) || page_fault_class(vector);
        if (e->vector == VECTOR_DF && serious) {
            vmx_shutdown("A double fault's task switch faulted");
        }
        if ((contributory(e->vector) && contributory(vector))
         || (page_fault_class(e->vector) && serious)) {
            vcpu_inject_exception(s->v, VECTOR_DF, true, 0);
            return;
        }
    }
    if (vector == VECTOR_PF) {
        vcpu_inject_page_fault(s->v, linear, error);
    } else {
        vcpu_inject_exception(s->v, vector, true, error);
    }
}

// The exceptions with selector error codes, which carry EXT where the switch
// delivers an event from outside the program (SDM 325462-093 Vol. 3A, 7.13).
static void fault(struct switcher *s, uint8_t vector, uint32_t error) {
    if (s->event != NULL && s->event->external) {
        error |= 1;
    }
    deliver(s, vector, error, 0);
}

static bool system_read(struct switcher *s, uintptr_t linear, void *buf, size_t len) {
    uint32_t pf_error;
    uintptr_t pf_linear;
    if (guest_mem_system_read(s->v, linear, buf, len, &pf_error, &pf_linear)) {
        return true;
    }
    deliver(s, VECTOR_PF, pf_error, pf_linear);
    return false;
}

static bool system_write(struct switcher *s, uintptr_t linear, const void *buf, size_t len) {
    uint32_t pf_error;
    uintptr_t pf_linear;
    if (guest_mem_system_write(s->v, linear, buf, len, &pf_error, &pf_linear)) {
        return true;
    }
    deliver(s, VECTOR_PF, pf_error, pf_linear);
    return false;
}

// Where a selector's descriptor is, in the GDT or the LDT the switch loaded.
static bool desc_linear(struct switcher *s, uint16_t selector, uint64_t *linear) {
    struct vcpu_segment table;
    if ((selector & SELECTOR_TI) != 0) {
        table = s->ldtr;
        if ((table.attrib & VCPU_SEG_UNUSABLE) != 0) {
            return false;
        }
    } else {
        vcpu_get_seg(s->v, VCPU_SEG_GDTR, &table);
    }
    uint32_t index = selector & ~(uint32_t)7;
    if ((uint64_t)index + 7 > table.limit) {
        return false;
    }
    *linear = table.base + index;
    return true;
}

static bool desc_read(struct switcher *s, uint16_t selector, struct desc *d, uint64_t *linear) {
    return desc_linear(s, selector, linear) && system_read(s, *linear, d, sizeof(struct desc));
}

static bool null_selector(uint16_t selector) {
    return (selector & ~SELECTOR_RPL) == 0 && (selector & SELECTOR_TI) == 0;
}

// The type in a TSS descriptor's second dword, busy or available.
static void tss_mark(struct switcher *s, uint16_t selector, bool busy) {
    struct desc d;
    uintptr_t linear;
    if (!desc_read(s, selector, &d, &linear)) {
        return;
    }
    if (busy) {
        d.hi |= DESC_TYPE_BUSY << 8;
    } else {
        d.hi &= ~(DESC_TYPE_BUSY << 8);
    }
    system_write(s, linear + 4, &d.hi, sizeof(uint32_t));
}

// The LDT a TSS's LDT selector names, from the GDT, or false where it does not
// name a present one.
static bool ldt_lookup(struct switcher *s, uint16_t selector, struct vcpu_segment *ldt) {
    struct vcpu_segment gdtr;
    vcpu_get_seg(s->v, VCPU_SEG_GDTR, &gdtr);
    uint32_t index = selector & ~(uint32_t)7;
    if ((selector & SELECTOR_TI) != 0 || (uint64_t)index + 7 > gdtr.limit) {
        return false;
    }
    struct desc d;
    if (!system_read(s, gdtr.base + index, &d, sizeof(struct desc))) {
        return false;
    }
    uint32_t attrib = desc_attrib(d);
    if ((attrib & DESC_S) != 0 || (attrib & DESC_TYPE_MASK) != DESC_TYPE_LDT
     || (attrib & DESC_P) == 0) {
        return false;
    }
    *ldt = (struct vcpu_segment){ selector, attrib, desc_limit(d), desc_base(d) };
    return true;
}

static struct vcpu_segment v86_segment(uint16_t selector) {
    return (struct vcpu_segment){ selector, 0xf3, 0xffff, (uint64_t)selector << 4 };
}

// Step 9 loads every selector, step 14 the descriptors (SDM 325462-093 Vol.
// 3A, 10.3), so the registers the switch does not get to keep the new
// selectors with their old descriptors, as Linux 7.3.8's KVM leaves them.
static void set_selector(struct vcpu *v, size_t reg, uint16_t selector) {
    struct vcpu_segment seg;
    vcpu_get_seg(v, reg, &seg);
    seg.selector = selector;
    vcpu_set_seg(v, reg, &seg);
}

// Loads the descriptor of a segment register with the checks of SDM 325462-093
// Vol. 3A, Tables 7-6 and 10-1; data and non-conforming code against CPL and
// RPL both, as Linux 7.3.8's KVM and other segment loads check them. They come
// after the commit point, so the first failure raises its exception in the new
// task, and the registers after it are left.
static bool load_seg(struct switcher *s, size_t reg, uint16_t selector, unsigned int cpl) {
    if (s->faulted) {
        return false;
    }
    if (null_selector(selector)) {
        if (reg == VCPU_SEG_CS || reg == VCPU_SEG_SS) {
            fault(s, VECTOR_TS, 0);
            return false;
        }
        struct vcpu_segment seg = { selector, VCPU_SEG_UNUSABLE, 0, 0 };
        vcpu_set_seg(s->v, reg, &seg);
        return true;
    }
    struct desc d;
    uintptr_t linear;
    if (!desc_linear(s, selector, &linear)) {
        fault(s, VECTOR_TS, selector & ~SELECTOR_RPL);
        return false;
    }
    if (!system_read(s, linear, &d, sizeof(struct desc))) {
        return false;
    }
    uint32_t attrib = desc_attrib(d);
    unsigned int type = attrib & DESC_TYPE_MASK;
    unsigned int dpl = (attrib >> 5) & 3;
    unsigned int rpl = selector & SELECTOR_RPL;
    bool ok = (attrib & DESC_S) != 0;
    if (reg == VCPU_SEG_CS) {
        ok = ok && (type & DESC_CODE) != 0
          && ((type & DESC_CONFORMING) != 0 ? dpl <= rpl : dpl == rpl);
    } else if (reg == VCPU_SEG_SS) {
        ok = ok && (type & DESC_CODE) == 0 && (type & DESC_RW) != 0 && dpl == cpl && rpl == cpl;
    } else {
        bool readable = (type & DESC_CODE) == 0 || (type & DESC_RW) != 0;
        bool conforming = (type & DESC_CODE) != 0 && (type & DESC_CONFORMING) != 0;
        ok = ok && readable && (conforming || (dpl >= cpl && dpl >= rpl));
    }
    if (!ok) {
        fault(s, VECTOR_TS, selector & ~SELECTOR_RPL);
        return false;
    }
    if ((attrib & DESC_P) == 0) {
        fault(s, reg == VCPU_SEG_SS ? VECTOR_SS : VECTOR_NP, selector & ~SELECTOR_RPL);
        return false;
    }
    if ((type & DESC_ACCESSED) == 0) {
        d.hi |= DESC_ACCESSED << 8;
        attrib |= DESC_ACCESSED;
        system_write(s, linear + 4, &d.hi, sizeof(uint32_t));
    }
    struct vcpu_segment seg = { selector, attrib, desc_limit(d), desc_base(d) };
    vcpu_set_seg(s->v, reg, &seg);
    return true;
}

// LDTR first, which Table 10-1 checks before the other registers. A bad LDT
// leaves LDTR unusable, as VMX takes no LDTR with the TI flag set.
static void load_ldt(struct switcher *s, uint16_t selector) {
    s->ldtr = (struct vcpu_segment){ selector, VCPU_SEG_UNUSABLE, 0, 0 };
    if (!null_selector(selector) && !ldt_lookup(s, selector, &s->ldtr)) {
        s->ldtr = (struct vcpu_segment){ selector, VCPU_SEG_UNUSABLE, 0, 0 };
        fault(s, VECTOR_TS, selector & ~SELECTOR_RPL);
    }
    vcpu_set_seg(s->v, VCPU_SEG_LDTR, &s->ldtr);
}

// The event's error code on the new task's stack, with the checks of a push:
// #SS where the stack segment does not hold it, still part of the event's
// delivery (Intel's and AMD's processors raise #DF(0) for a #GP there).
static void push_error(struct switcher *s, uint32_t error, size_t size) {
    struct vcpu_segment ss;
    vcpu_get_seg(s->v, VCPU_SEG_SS, &ss);
    bool big = (ss.attrib & VCPU_SEG_DB) != 0;
    uintptr_t rsp = vcpu_rsp(s->v);
    uint32_t sp = big ? (uint32_t)rsp - size : (uint16_t)((uint16_t)rsp - size);
    uint64_t low = 0;
    uint64_t high = ss.limit;
    if ((ss.attrib & DESC_EXPAND_DOWN) != 0) {
        low = (uint64_t)ss.limit + 1;
        high = big ? 0xffffffff : 0xffff;
    }
    if (sp < low || (uint64_t)sp + size - 1 > high) {
        fault(s, VECTOR_SS, 0);
        return;
    }
    if (system_write(s, (ss.base + sp) & 0xffffffff, &error, size)) {
        vcpu_set_rsp(s->v, big ? sp : (rsp & ~(uint64_t)0xffff) | sp);
    }
}

void task_switch(
    struct vcpu *v,
    uint16_t selector,
    int source,
    const struct task_event *event,
    size_t length
) {
    struct switcher s = { .v = v, .event = event };
    struct vcpu_segment tr;
    vcpu_get_seg(v, VCPU_SEG_TR, &tr);

    // What VMX has checked: that the descriptor is in the GDT, a TSS of the
    // right busy state, present, and large enough.
    struct desc nd;
    uintptr_t nd_linear;
    if (!desc_read(&s, selector, &nd, &nd_linear)) {
        return;
    }
    uint32_t new_attrib = desc_attrib(nd);
    bool new32 = (new_attrib & DESC_TYPE_32BIT) != 0;
    uintptr_t new_base = desc_base(nd);
    uint32_t new_limit = desc_limit(nd);
    uint8_t image[TSS32_SIZE];
    if (!system_read(&s, new_base, image, new32 ? TSS32_SIZE : TSS16_SIZE)) {
        return;
    }

    uint32_t new_regs[8];
    uint32_t new_eip;
    uint32_t new_eflags;
    uint32_t cr3 = 0;
    uint16_t sels[6] = { 0 };
    uint16_t ldt;
    if (new32) {
        cr3 = read_le32(image + TSS32_CR3);
        new_eip = read_le32(image + TSS32_EIP);
        new_eflags = read_le32(image + TSS32_EFLAGS);
        memcpy(new_regs, image + TSS32_GPRS, sizeof(new_regs));
        for (size_t i = 0; i < 6; i++) {
            sels[i] = read_le16(image + TSS32_SEGS + i * 4);
        }
        ldt = read_le16(image + TSS32_LDT);
    } else {
        uint16_t words[2];
        memcpy(words, image + TSS16_IP, sizeof(words));
        new_eip = words[0];
        new_eflags = words[1];
        for (size_t i = 0; i < 8; i++) {
            new_regs[i] = read_le16(image + TSS16_GPRS + i * 2);
        }
        for (size_t i = 0; i < 4; i++) {
            sels[i] = read_le16(image + TSS16_SEGS + i * 2);
        }
        ldt = read_le16(image + TSS16_LDT);
    }
    new_eflags = (new_eflags & EFLAGS_DEFINED) | RFLAGS_FIXED;
    if (source == TASK_CALL || source == TASK_GATE) {
        new_eflags |= RFLAGS_NT;
    }
    bool v86 = (new_eflags & RFLAGS_VM) != 0;

    // The old task's state, as it resumes.
    uintptr_t rip = vcpu_rip(v);
    if (source != TASK_GATE || event->software) {
        rip += length;
    }
    uint32_t eflags = (uint32_t)vcpu_rflags(v);
    if (source == TASK_IRET) {
        eflags &= ~RFLAGS_NT;
    }
    uint64_t *gpr = &v->gprs.rax;
    uint32_t regs[8];
    for (size_t i = 0; i < 8; i++) {
        regs[i] = (uint32_t)(i == 4 ? vcpu_rsp(v) : gpr[i]);
    }
    bool old32 = (tr.attrib & DESC_TYPE_32BIT) != 0;
    if (old32) {
        uint8_t state[TSS32_LDT - TSS32_EIP];
        write_le32(state, (uint32_t)rip);
        write_le32(state + 4, eflags);
        memcpy(state + TSS32_GPRS - TSS32_EIP, regs, sizeof(regs));
        for (size_t i = 0; i < 6; i++) {
            struct vcpu_segment seg;
            vcpu_get_seg(v, tss_segs[i], &seg);
            write_le32(state + TSS32_SEGS - TSS32_EIP + i * 4, seg.selector);
        }
        if (!system_write(&s, tr.base + TSS32_EIP, state, sizeof(state))) {
            return;
        }
    } else {
        uint8_t state[TSS16_LDT - TSS16_IP];
        uint16_t words[] = { (uint16_t)rip, (uint16_t)eflags };
        memcpy(state, words, sizeof(words));
        for (size_t i = 0; i < 8; i++) {
            write_le16(state + TSS16_GPRS - TSS16_IP + i * 2, (uint16_t)regs[i]);
        }
        for (size_t i = 0; i < 4; i++) {
            struct vcpu_segment seg;
            vcpu_get_seg(v, tss_segs[i], &seg);
            write_le16(state + TSS16_SEGS - TSS16_IP + i * 2, seg.selector);
        }
        if (!system_write(&s, tr.base + TSS16_IP, state, sizeof(state))) {
            return;
        }
    }
    if (source == TASK_CALL || source == TASK_GATE) {
        if (!system_write(&s, new_base, &tr.selector, sizeof(uint16_t))) {
            return;
        }
    }

    // The commit point: what goes wrong from here on raises its exception in
    // the new task.
    struct vcpu_segment new_tr = { selector, new_attrib | DESC_TYPE_BUSY, new_limit, new_base };
    vcpu_set_seg(v, VCPU_SEG_TR, &new_tr);
    // As Linux 7.3.8's KVM has it, a CR3 whose PDPTEs PAE paging refuses stays
    // the old task's, with #GP (emulate.c, load_state_from_tss32()).
    if (new32 && (vcpu_cr0(v) & CR0_PG) != 0 && !vmx_load_guest_cr3(cr3, true)) {
        fault(&s, VECTOR_GP, 0);
    }
    vcpu_set_rflags(v, new_eflags);
    vcpu_set_rip(v, new_eip);
    for (size_t i = 0; i < 8; i++) {
        if (i == 4) {
            vcpu_set_rsp(v, new_regs[i]);
        } else {
            gpr[i] = new_regs[i];
        }
    }
    for (size_t i = 0; i < 6; i++) {
        set_selector(v, tss_segs[i], sels[i]);
    }
    load_ldt(&s, ldt);

    // The busy flags, SDM 325462-093 Vol. 3A, Table 10-2.
    if (source == TASK_JMP || source == TASK_IRET) {
        tss_mark(&s, tr.selector, false);
    }
    if (source != TASK_IRET) {
        tss_mark(&s, selector, true);
    }

    if (v86) {
        for (size_t i = 0; i < 6; i++) {
            struct vcpu_segment seg = v86_segment(sels[i]);
            vcpu_set_seg(v, tss_segs[i], &seg);
        }
    } else {
        // CS's RPL is the new CPL, which SS's checks need first. Where CS
        // loads but SS does not, SS gets the new CPL, which VMX takes from it.
        unsigned int cpl = sels[1] & SELECTOR_RPL;
        if (load_seg(&s, VCPU_SEG_CS, sels[1], cpl) && !load_seg(&s, VCPU_SEG_SS, sels[2], cpl)) {
            struct vcpu_segment ss = { sels[2], VCPU_SEG_UNUSABLE | cpl << 5, 0, 0 };
            vcpu_set_seg(v, VCPU_SEG_SS, &ss);
        }
        load_seg(&s, VCPU_SEG_DS, sels[3], cpl);
        load_seg(&s, VCPU_SEG_ES, sels[0], cpl);
        load_seg(&s, VCPU_SEG_FS, sels[4], cpl);
        load_seg(&s, VCPU_SEG_GS, sels[5], cpl);
    }

    vmx_task_switched(v, event != NULL && event->nmi);

    if (event != NULL && event->error_valid && !s.faulted) {
        push_error(&s, event->error, new32 ? 4 : 2);
    }

    // The T flag: a debug exception after the switch, before the new task's
    // first instruction (SDM 325462-093 Vol. 3B, 20.3.1.5).
    if (new32 && (image[TSS32_TRAP] & 1) != 0 && !s.faulted) {
        vcpu_debug_trap(v, DR6_BT);
    }
    // The CALL, JMP, IRET, or INT that made the switch is done, past the
    // commit point: a branch retired.
    if (source != TASK_GATE || event->software) {
        pmu_retired(v, 1, 1);
    }
}
