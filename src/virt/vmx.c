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
#include <stdnoreturn.h>
#include <virt/vmx.h>
#include <lib/heap.h>
#include <lib/log.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/cpu.h>
#include <sys/fixup.h>
#include <sys/mm.h>
#include <sys/x86.h>
#include <virt/cpuid.h>
#include <virt/event.h>
#include <virt/exit.h>
#include <virt/ferr.h>
#include <virt/gpt.h>
#include <virt/guest_mem.h>
#include <virt/insn.h>
#include <virt/mmio.h>
#include <virt/mwait.h>
#include <virt/nvmx.h>
#include <virt/profile.h>
#include <virt/rtc.h>
#include <virt/run.h>
#include <virt/task.h>
#include <virt/vcpu.h>
#include <virt/vga.h>
#include <virt/vgabios.h>
#include <virt/virt.h>
#include <virt/vlapic.h>

#define EPTP_WALK_4 (3 << 3)
#define EPTP_DIRTY (1 << 6)

// What a processor's VMX has, from its own capability MSRs and CPUID, and the
// controls the hypervisor switches with it: each processor reads its own, as a
// hybrid processor's cores may differ.
struct vmx_caps {
    uint64_t vmx_basic;
    uint64_t pin_cap, proc_cap, proc2_cap, proc3_cap, exit_cap, entry_cap;
    uint64_t ept_vpid_cap;
    bool pt_passthrough;
    bool mpx_passthrough;
    bool perf_global_switched;
    bool perf_global_saved;
    bool cet_controls;
    bool lbr_switched;
    uint64_t exit2_cap;
    uint64_t cr0_fixed0, cr0_fixed1, cr4_fixed0, cr4_fixed1;
};

// The processor's own, none at all where the hypervisor uses SVM.
static const struct vmx_caps *vc(void) {
    static const struct vmx_caps none;
    const struct vmx_caps *c = this_cpu()->vmx;
    return c != NULL ? c : &none;
}

#define VMX_ENTER_FAILED 1
#define VMX_ENTER_KICKED 2

int vmx_enter(struct vcpu_gprs *gprs, bool launched);
void vmx_exit_entry(void);
extern const uint8_t vmx_enter_restart[];
extern const uint8_t vmx_enter_restart_end[];

static uint64_t vmread(uint32_t field) {
    uint64_t value;
    bool ok;
    asm volatile (
        "vmreadq %[field], %[value]\n\t"
        "setab %[ok]"
        : [value] "=r"(value), [ok] "=qm"(ok)
        : [field] "r"((uint64_t)field)
        : "cc"
    );
    if (!ok) {
        panic("VMREAD of field %#x failed\n", field);
    }
    return value;
}

static void vmwrite(uint32_t field, uint64_t value) {
    bool ok;
    asm volatile (
        "vmwriteq %[value], %[field]\n\t"
        "setab %[ok]"
        : [ok] "=qm"(ok)
        : [value] "r"(value), [field] "r"((uint64_t)field)
        : "cc"
    );
    if (!ok) {
        uint64_t error;
        asm volatile (
            "vmreadq %[field], %[error]"
            : [error] "=r"(error)
            : [field] "r"((uint64_t)VMCS_VM_INSTR_ERROR)
            : "cc"
        );
        panic(
            "VMWRITE of %#llx to field %#x failed, error %llu\n",
            (unsigned long long)value, field, (unsigned long long)error
        );
    }
}

// A field by its slot in the cache.
static uint32_t slot_field(size_t slot) {
    return (uint32_t)((slot >> 7 & 3) << 13 | (slot >> 5 & 3) << 10 | (slot & 31) << 1);
}

uint64_t vmx_read_fill(struct vmx_vmcs_cache *c, size_t slot, uint32_t field) {
    uint64_t value = vmread(field);
    c->values[slot] = value;
    c->valid[slot / 64] |= (uint64_t)1 << (slot % 64);
    return value;
}

uint64_t vmx_read_vmcs(uint32_t field) {
    return vmread(field);
}

void vmx_write_vmcs(uint32_t field, uint64_t value) {
    vmwrite(field, value);
}

static void cache_flush(struct vmx_vmcs_cache *c) {
    uint32_t words = c->dirty_words;
    c->dirty_words = 0;
    while (words != 0) {
        size_t w = (unsigned int)__builtin_ctz(words);
        words &= words - 1;
        uint64_t dirty = c->dirty[w];
        c->dirty[w] = 0;
        while (dirty != 0) {
            size_t slot = w * 64 + (unsigned int)__builtin_ctzll(dirty);
            dirty &= dirty - 1;
            vmwrite(slot_field(slot), c->values[slot]);
        }
    }
}

static void cache_forget(struct vmx_vmcs_cache *c, uint32_t field) {
    size_t slot = vmx_cache_slot(field);
    c->valid[slot / 64] &= ~((uint64_t)1 << (slot % 64));
}

// A VM exit changes the guest state and the exit information, types 2 and 1:
// for each width, the lower half of its second word of slots and the upper
// half of its first. Of the controls, it clears the injected event's valid bit
// and may set the IA-32e mode guest entry control (SDM 325462-093 Vol. 3C,
// 30.2).
static void cache_exited(struct vmx_vmcs_cache *c) {
    for (size_t w = 0; w < VMX_CACHE_SLOTS / 64; w += 2) {
        c->valid[w] &= (uint64_t)0xffffffff;
        c->valid[w + 1] &= ~(uint64_t)0xffffffff;
    }
    cache_forget(c, VMCS_ENTRY_INTR_INFO);
    cache_forget(c, VMCS_ENTRY_CONTROLS);
}

static bool control_allowed(uint64_t cap, uint32_t bits) {
    return ((cap >> 32) & bits) == bits;
}

// Bits the CPU fixes to 1 are set, those it cannot set are dropped, but those
// required are checked first.
static uint32_t adjust_controls(uint64_t cap, uint32_t want, uint32_t require, const char *name) {
    if (!control_allowed(cap, require)) {
        panic("VMX lacks required %s controls %#x\n", name, require & ~(uint32_t)(cap >> 32));
    }
    return ((want | require) & (uint32_t)(cap >> 32)) | (uint32_t)cap;
}

const char *vmx_unusable(bool *in_setup) {
    *in_setup = true;
    if ((cpuid(1, 0).ecx & ((uint32_t)1 << 5)) == 0) {
        return "the processor shows no VMX";
    }
    uint64_t feature_control = rdmsr(MSR_IA32_FEATURE_CONTROL);
    if ((feature_control & FEATURE_CONTROL_LOCK) != 0
     && (feature_control & FEATURE_CONTROL_VMX_OUTSIDE_SMX) == 0) {
        return "VMX is disabled by the firmware";
    }

    *in_setup = false;
    bool true_ctls = ((rdmsr(MSR_IA32_VMX_BASIC) >> 55) & 1) != 0;
    uint32_t proc_msr = true_ctls ? MSR_IA32_VMX_TRUE_PROCBASED_CTLS : MSR_IA32_VMX_PROCBASED_CTLS;
    if (!control_allowed(rdmsr(proc_msr), PROC_SECONDARY_CONTROLS)) {
        return "VMX lacks secondary controls";
    }
    uint64_t proc2 = rdmsr(MSR_IA32_VMX_PROCBASED_CTLS2);
    if (!control_allowed(proc2, PROC2_EPT | PROC2_UNRESTRICTED_GUEST)) {
        return "VMX lacks EPT or unrestricted guest support";
    }
    uint64_t ept_needed = EPT_CAP_WALK_4 | EPT_CAP_WB | EPT_CAP_2M | EPT_CAP_INVEPT
                        | EPT_CAP_INVEPT_ALL;
    if ((rdmsr(MSR_IA32_VMX_EPT_VPID_CAP) & ept_needed) != ept_needed) {
        return "VMX lacks required EPT capabilities";
    }
    return NULL;
}

static void caps_read(struct vmx_caps *c) {
    c->vmx_basic = rdmsr(MSR_IA32_VMX_BASIC);
    bool true_ctls = ((c->vmx_basic >> 55) & 1) != 0;
    c->pin_cap = rdmsr(true_ctls ? MSR_IA32_VMX_TRUE_PINBASED_CTLS : MSR_IA32_VMX_PINBASED_CTLS);
    c->proc_cap = rdmsr(
        true_ctls ? MSR_IA32_VMX_TRUE_PROCBASED_CTLS : MSR_IA32_VMX_PROCBASED_CTLS
    );
    c->exit_cap = rdmsr(true_ctls ? MSR_IA32_VMX_TRUE_EXIT_CTLS : MSR_IA32_VMX_EXIT_CTLS);
    c->entry_cap = rdmsr(true_ctls ? MSR_IA32_VMX_TRUE_ENTRY_CTLS : MSR_IA32_VMX_ENTRY_CTLS);
    c->cr0_fixed0 = rdmsr(MSR_IA32_VMX_CR0_FIXED0);
    c->cr0_fixed1 = rdmsr(MSR_IA32_VMX_CR0_FIXED1);
    c->cr4_fixed0 = rdmsr(MSR_IA32_VMX_CR4_FIXED0);
    c->cr4_fixed1 = rdmsr(MSR_IA32_VMX_CR4_FIXED1);

    c->proc2_cap = rdmsr(MSR_IA32_VMX_PROCBASED_CTLS2);
    // The allowed 1-settings alone (SDM 325462-093 Vol. 3D, A.3.4).
    if (control_allowed(c->proc_cap, PROC_TERTIARY_CONTROLS)) {
        c->proc3_cap = rdmsr(MSR_IA32_VMX_PROCBASED_CTLS3);
    }
    c->ept_vpid_cap = rdmsr(MSR_IA32_VMX_EPT_VPID_CAP);

    // Where Intel PT may trace in VMX operation, its output can go through
    // EPT, and exits and entries can switch it off and on again (SDM
    // 325462-093 Vol. 3C, 36.5); the controls exist only where it does.
    c->pt_passthrough = (rdmsr(MSR_IA32_VMX_MISC) & VMX_MISC_PT) != 0
                     && control_allowed(c->proc2_cap, PROC2_PT_USE_GPA)
                     && control_allowed(c->exit_cap, EXIT_CLEAR_RTIT_CTL)
                     && control_allowed(c->entry_cap, ENTRY_LOAD_RTIT_CTL);
    // With supervisor MPX on and BNDPRESERVE clear, the hypervisor's own
    // branches would reset the guest's bounds registers (SDM 325462-093 Vol.
    // 1, E.5.3), unless exits clear IA32_BNDCFGS and entries load it again
    // (E.5.7).
    c->mpx_passthrough = control_allowed(c->exit_cap, EXIT_CLEAR_BNDCFGS)
                      && control_allowed(c->entry_cap, ENTRY_LOAD_BNDCFGS);
    // The guest's counters count only the guest: exits clear
    // IA32_PERF_GLOBAL_CTRL, which architectural performance monitoring has
    // from version 2 (SDM 325462-093 Vol. 3B, 22.2.2), and entries load the
    // guest's again (SDM 325462-093 Vol. 3C, 30.5.1 and 29.3.2.1), saved by
    // exits where they can (SDM 325462-093 Vol. 3C, 30.3.1).
    c->perf_global_switched = cpuid(0, 0).eax >= 0xa
                           && (cpuid(0xa, 0).eax & 0xff) >= 2
                           && control_allowed(c->exit_cap, EXIT_LOAD_PERF_GLOBAL_CTRL)
                           && control_allowed(c->entry_cap, ENTRY_LOAD_PERF_GLOBAL_CTRL);
    c->perf_global_saved = c->perf_global_switched
                        && control_allowed(c->exit_cap, EXIT_SAVE_PERF_GLOBAL_CTRL);
    // IA32_VMX_EXIT_CTLS2 exists where the secondary VM-exit controls do (SDM
    // 325462-093 Vol. 3D, A.4.2).
    if (control_allowed(c->exit_cap, EXIT_ACTIVATE_SECONDARY)) {
        c->exit2_cap = rdmsr(MSR_IA32_VMX_EXIT_CTLS2);
    }
    c->cet_controls = control_allowed(c->exit_cap, EXIT_LOAD_CET_STATE)
                   && control_allowed(c->entry_cap, ENTRY_LOAD_CET_STATE);
    // Architectural LBRs (SDM 325462-093 Vol. 3B, 20.1; Vol. 3C, 29.3.2.1,
    // 30.3.1, and 30.5.1).
    bool arch_lbr = cpuid(0, 0).eax >= 0x1c && (cpuid(7, 0).edx & CPUID_7_EDX_ARCH_LBR) != 0;
    c->lbr_switched = arch_lbr && control_allowed(c->exit_cap, EXIT_CLEAR_LBR_CTL)
                   && control_allowed(c->entry_cap, ENTRY_LOAD_LBR_CTL);
}

// The processor's own, read on it.
static void caps_take(void) {
    struct vmx_caps *c = kmalloc(sizeof(struct vmx_caps));
    *c = (struct vmx_caps){ 0 };
    caps_read(c);
    this_cpu()->vmx = c;
}

bool vmx_supported(void) {
    bool in_setup;
    const char *unusable = vmx_unusable(&in_setup);
    if (unusable != NULL) {
        printf("Not using VMX: %s\n", unusable);
        return false;
    }

    caps_take();

    cpu_nmi_restart((uintptr_t)vmx_enter_restart, (uintptr_t)vmx_enter_restart_end);
    return true;
}

bool vmx_secondary_allowed(uint32_t control) {
    return control_allowed(vc()->proc2_cap, control);
}

bool vmx_pin_allowed(uint32_t control) {
    return control_allowed(vc()->pin_cap, control);
}

bool vmx_tertiary_allowed(uint64_t control) {
    return (vc()->proc3_cap & control) == control;
}

uint64_t vmx_capability(uint32_t msr) {
    const struct vmx_caps *caps = vc();
    switch (msr) {
        case MSR_IA32_VMX_BASIC: {
            return caps->vmx_basic;
        }
        case MSR_IA32_VMX_TRUE_PINBASED_CTLS: {
            return caps->pin_cap;
        }
        case MSR_IA32_VMX_TRUE_PROCBASED_CTLS: {
            return caps->proc_cap;
        }
        case MSR_IA32_VMX_PROCBASED_CTLS2: {
            return caps->proc2_cap;
        }
        case MSR_IA32_VMX_PROCBASED_CTLS3: {
            return caps->proc3_cap;
        }
        case MSR_IA32_VMX_TRUE_EXIT_CTLS: {
            return caps->exit_cap;
        }
        case MSR_IA32_VMX_TRUE_ENTRY_CTLS: {
            return caps->entry_cap;
        }
        case MSR_IA32_VMX_EPT_VPID_CAP: {
            return caps->ept_vpid_cap;
        }
        case MSR_IA32_VMX_CR0_FIXED1: {
            return caps->cr0_fixed1;
        }
        case MSR_IA32_VMX_CR4_FIXED1: {
            return caps->cr4_fixed1;
        }
        default: {
            return rdmsr(msr);
        }
    }
}

bool vmx_monitor_trap_supported(void) {
    return control_allowed(vc()->proc_cap, PROC_MONITOR_TRAP_FLAG);
}

bool vmx_ept_huge_pages(void) {
    return (vc()->ept_vpid_cap & EPT_CAP_1G) != 0;
}

bool vmx_ept_dirty_flags(void) {
    return (vc()->ept_vpid_cap & EPT_CAP_AD) != 0;
}

bool vmx_pt_passthrough(void) {
    return vc()->pt_passthrough;
}

bool vmx_mpx_passthrough(void) {
    return vc()->mpx_passthrough;
}

bool vmx_perf_global_switched(void) {
    return vc()->perf_global_switched;
}

bool vmx_perf_global_saved(void) {
    return vc()->perf_global_saved;
}

bool vmx_cet_switched(void) {
    return vc()->cet_controls && (cpuid_cr4_allowed() & CR4_CET) != 0;
}

bool vmx_fred_switched(void) {
    const struct vmx_caps *caps = vc();
    return control_allowed(caps->entry_cap, ENTRY_LOAD_FRED)
        && (caps->exit2_cap & EXIT2_SAVE_FRED) != 0
        && (cpuid_cr4_allowed() & CR4_FRED) != 0;
}

bool vmx_pkrs_switched(void) {
    const struct vmx_caps *caps = vc();
    return control_allowed(caps->entry_cap, ENTRY_LOAD_PKRS)
        && control_allowed(caps->exit_cap, EXIT_LOAD_PKRS)
        && (cpuid_cr4_allowed() & CR4_PKS) != 0;
}

bool vmx_lbr_switched(void) {
    return vc()->lbr_switched;
}

bool vmx_uinv_switched(void) {
    const struct vmx_caps *caps = vc();
    return control_allowed(caps->entry_cap, ENTRY_LOAD_UINV)
        && control_allowed(caps->exit_cap, EXIT_CLEAR_UINV)
        && (cpuid_cr4_allowed() & CR4_UINTR) != 0;
}

bool vmx_spec_ctrl_switched(void) {
    const struct vmx_caps *caps = vc();
    return control_allowed(caps->entry_cap, ENTRY_LOAD_SPEC_CTRL)
        && (caps->exit2_cap & EXIT2_LOAD_SPEC_CTRL) != 0;
}

uint64_t vmx_exit2_capability(void) {
    return vc()->exit2_cap;
}

bool vmx_vpid_usable(void) {
    const struct vmx_caps *caps = vc();
    return control_allowed(caps->proc2_cap, PROC2_VPID)
        && (caps->ept_vpid_cap & (VPID_CAP_INVVPID | VPID_CAP_INVVPID_ALL))
            == (VPID_CAP_INVVPID | VPID_CAP_INVVPID_ALL);
}

void vmx_invept_all(void) {
    struct {
        uint64_t eptp;
        uint64_t reserved;
    } desc = { 0, 0 };
    asm volatile (
        "invept %[desc], %[type]"
        :
        : [desc] "m"(desc), [type] "r"((uint64_t)2)
        : "cc", "memory"
    );
}

void vmx_invvpid(unsigned int type, uint16_t vpid, uintptr_t address) {
    static const uint64_t types[] = {
        VPID_CAP_INVVPID_ADDRESS, VPID_CAP_INVVPID_SINGLE,
        VPID_CAP_INVVPID_ALL, VPID_CAP_INVVPID_GLOBALS
    };
    if (type > 3 || (vc()->ept_vpid_cap & types[type]) == 0) {
        type = 2;
    }
    struct {
        uint64_t vpid;
        uintptr_t address;
    } desc = { vpid, address };
    asm volatile (
        "invvpid %[desc], %[type]"
        :
        : [desc] "m"(desc), [type] "r"((uint64_t)type)
        : "cc", "memory"
    );
}

void vmx_cpu_init(void) {
    // Each of the other processors, as the boot processor was, by its own.
    struct cpu *cpu = this_cpu();
    if (cpu->vmx == NULL) {
        bool in_setup;
        const char *unusable = vmx_unusable(&in_setup);
        if (unusable != NULL) {
            panic(
                "The processor with APIC ID %#x cannot run the guest: %s\n",
                cpu->apic_id, unusable
            );
        }
        caps_take();
    }
    const struct vmx_caps *caps = vc();
    uint64_t feature_control = rdmsr(MSR_IA32_FEATURE_CONTROL);
    if ((feature_control & FEATURE_CONTROL_LOCK) == 0) {
        wrmsr(
            MSR_IA32_FEATURE_CONTROL,
            feature_control | FEATURE_CONTROL_LOCK | FEATURE_CONTROL_VMX_OUTSIDE_SMX
        );
    }

    write_cr0((read_cr0() | caps->cr0_fixed0) & caps->cr0_fixed1);
    write_cr4((read_cr4() | caps->cr4_fixed0 | CR4_VMXE) & caps->cr4_fixed1);

    if (cpu->virt_area == NULL) {
        cpu->virt_area = page_alloc(1);
    }
    uint32_t *vmxon_region = cpu->virt_area;
    vmxon_region[0] = (uint32_t)caps->vmx_basic & 0x7fffffff;
    uintptr_t pa = (uintptr_t)vmxon_region;
    bool ok;
    asm volatile (
        "vmxon %[pa]\n\t"
        "setab %[ok]"
        : [ok] "=qm"(ok)
        : [pa] "m"(pa)
        : "cc", "memory"
    );
    if (!ok) {
        panic("VMXON failed\n");
    }

    vmx_invept_all();
    if (vmx_vpid_usable()) {
        vmx_invvpid(2, 0, 0);
    }
}

// An unusable segment keeps its other fields beside the bit, as the processor
// saves SS's DPL with it and VM entry checks CS's DPL against it (SDM
// 325462-093 Vol. 3C, 29.3.1.2 and 30.3.2), as Linux 7.3.8's
// vmx_segment_access_rights() keeps them.
static uint32_t seg_to_ar(uint32_t attrib) {
    uint32_t ar = (attrib & 0xff) | ((attrib & 0xf00) << 4);
    return (attrib & VCPU_SEG_UNUSABLE) != 0 ? ar | 0x10000 : ar;
}

static uint32_t ar_to_seg(uint32_t ar) {
    uint32_t attrib = (ar & 0xff) | ((ar >> 4) & 0xf00);
    return (ar & 0x10000) != 0 ? attrib | VCPU_SEG_UNUSABLE : attrib;
}

static const uint32_t seg_sel_fields[] = {
    VMCS_GUEST_ES_SEL, VMCS_GUEST_CS_SEL, VMCS_GUEST_SS_SEL, VMCS_GUEST_DS_SEL,
    VMCS_GUEST_FS_SEL, VMCS_GUEST_GS_SEL, VMCS_GUEST_LDTR_SEL,
    VMCS_GUEST_TR_SEL
};

static const uint32_t seg_base_fields[] = {
    VMCS_GUEST_ES_BASE, VMCS_GUEST_CS_BASE, VMCS_GUEST_SS_BASE,
    VMCS_GUEST_DS_BASE, VMCS_GUEST_FS_BASE, VMCS_GUEST_GS_BASE,
    VMCS_GUEST_LDTR_BASE, VMCS_GUEST_TR_BASE, VMCS_GUEST_GDTR_BASE,
    VMCS_GUEST_IDTR_BASE
};

static const uint32_t seg_limit_fields[] = {
    VMCS_GUEST_ES_LIMIT, VMCS_GUEST_CS_LIMIT, VMCS_GUEST_SS_LIMIT,
    VMCS_GUEST_DS_LIMIT, VMCS_GUEST_FS_LIMIT, VMCS_GUEST_GS_LIMIT,
    VMCS_GUEST_LDTR_LIMIT, VMCS_GUEST_TR_LIMIT, VMCS_GUEST_GDTR_LIMIT,
    VMCS_GUEST_IDTR_LIMIT
};

static const uint32_t seg_ar_fields[] = {
    VMCS_GUEST_ES_AR, VMCS_GUEST_CS_AR, VMCS_GUEST_SS_AR, VMCS_GUEST_DS_AR,
    VMCS_GUEST_FS_AR, VMCS_GUEST_GS_AR, VMCS_GUEST_LDTR_AR, VMCS_GUEST_TR_AR
};

uint16_t vmx_seg_selector(size_t reg) {
    return reg < VCPU_SEG_GDTR ? (uint16_t)vmx_read(seg_sel_fields[reg]) : 0;
}

uint64_t vmx_seg_base(size_t reg) {
    return vmx_read(seg_base_fields[reg]);
}

uint32_t vmx_seg_limit(size_t reg) {
    return (uint32_t)vmx_read(seg_limit_fields[reg]);
}

uint32_t vmx_seg_attrib(size_t reg) {
    return reg < VCPU_SEG_GDTR ? ar_to_seg((uint32_t)vmx_read(seg_ar_fields[reg])) : 0;
}

void vmx_get_seg(size_t reg, struct vcpu_segment *seg) {
    seg->base = vmx_read(seg_base_fields[reg]);
    seg->limit = vmx_read(seg_limit_fields[reg]);
    if (reg >= VCPU_SEG_GDTR) {
        seg->selector = 0;
        seg->attrib = 0;
        return;
    }
    seg->selector = vmx_read(seg_sel_fields[reg]);
    seg->attrib = ar_to_seg(vmx_read(seg_ar_fields[reg]));
}

void vmx_set_seg(size_t reg, const struct vcpu_segment *seg) {
    vmx_write(seg_base_fields[reg], seg->base);
    vmx_write(seg_limit_fields[reg], seg->limit);
    if (reg >= VCPU_SEG_GDTR) {
        return;
    }
    vmx_write(seg_sel_fields[reg], seg->selector);
    vmx_write(seg_ar_fields[reg], seg_to_ar(seg->attrib));
}

void vmx_set_seg_real(size_t reg, uint16_t selector) {
    vmx_write(seg_sel_fields[reg], selector);
    vmx_write(seg_base_fields[reg], (uint64_t)selector << 4);
}

uint64_t vmx_cr0_mask(void) {
    const struct vmx_caps *caps = vc();
    // PE and PG are the guest's with unrestricted guest; the other fixed bits,
    // NE above all, are the host's to keep.
    return (caps->cr0_fixed0 | ~caps->cr0_fixed1) & ~(uint64_t)(CR0_PE | CR0_PG);
}

uint64_t vmx_cr4_mask(void) {
    const struct vmx_caps *caps = vc();
    // Those of features the guest does not get too, whose writes fault.
    return caps->cr4_fixed0 | ~caps->cr4_fixed1 | ~cpuid_cr4_allowed();
}

uint64_t vmx_cr0_real(uint64_t guest_cr0) {
    const struct vmx_caps *caps = vc();
    return (guest_cr0 | (caps->cr0_fixed0 & ~(uint64_t)(CR0_PE | CR0_PG)))
         & (caps->cr0_fixed1 | CR0_PE | CR0_PG);
}

uint64_t vmx_cr4_real(uint64_t guest_cr4) {
    const struct vmx_caps *caps = vc();
    return (guest_cr4 | caps->cr4_fixed0) & caps->cr4_fixed1;
}

// The hypervisor's own, but for the stack, which the entry stub writes.
static void write_host_state(struct cpu *cpu) {
    vmx_write(VMCS_HOST_CR0, read_cr0());
    vmx_write(VMCS_HOST_CR3, read_cr3());
    vmx_write(VMCS_HOST_CR4, read_cr4());
    vmx_write(VMCS_HOST_CS_SEL, CPU_GDT_CODE);
    vmx_write(VMCS_HOST_SS_SEL, CPU_GDT_DATA);
    vmx_write(VMCS_HOST_DS_SEL, CPU_GDT_DATA);
    vmx_write(VMCS_HOST_ES_SEL, CPU_GDT_DATA);
    vmx_write(VMCS_HOST_FS_SEL, 0);
    vmx_write(VMCS_HOST_GS_SEL, 0);
    vmx_write(VMCS_HOST_TR_SEL, CPU_GDT_TSS);
    vmx_write(VMCS_HOST_FS_BASE, 0);
    vmx_write(VMCS_HOST_GS_BASE, 0);
    vmx_write(VMCS_HOST_TR_BASE, (uint64_t)(uintptr_t)&cpu->tss);
    vmx_write(VMCS_HOST_GDTR_BASE, (uint64_t)(uintptr_t)cpu->gdt);
    vmx_write(VMCS_HOST_IDTR_BASE, cpu_idt_base());
    vmx_write(VMCS_HOST_SYSENTER_CS, 0);
    vmx_write(VMCS_HOST_SYSENTER_ESP, 0);
    vmx_write(VMCS_HOST_SYSENTER_EIP, 0);
    vmx_write(VMCS_HOST_EFER, rdmsr(MSR_EFER));
    vmx_write(VMCS_HOST_PAT, GPT_HOST_PAT);
    if (vc()->perf_global_switched) {
        vmx_write(VMCS_HOST_PERF_GLOBAL_CTRL, 0);
    }
    vmx_write(VMCS_HOST_RIP, (uint64_t)(uintptr_t)vmx_exit_entry);
}

static void vmclear(uintptr_t pa) {
    bool ok;
    asm volatile (
        "vmclear %[pa]\n\t"
        "setab %[ok]"
        : [ok] "=qm"(ok)
        : [pa] "m"(pa)
        : "cc", "memory"
    );
    if (!ok) {
        panic("VMCLEAR failed\n");
    }
}

static void vmptrld(uintptr_t pa) {
    bool ok;
    asm volatile (
        "vmptrld %[pa]\n\t"
        "setab %[ok]"
        : [ok] "=qm"(ok)
        : [pa] "m"(pa)
        : "cc", "memory"
    );
    if (!ok) {
        panic("VMPTRLD failed\n");
    }
}

static struct vmx_vmcs_cache *cache_alloc(void) {
    struct vmx_vmcs_cache *c = page_alloc(page_count(sizeof(struct vmx_vmcs_cache)));
    memset(c, 0, sizeof(struct vmx_vmcs_cache));
    return c;
}

void vmx_vmcs_create(struct vcpu *v, struct vmx_vmcs *vmcs) {
    vmcs->cache = cache_alloc();
    vmcs->vmcs = page_alloc(1);
    vmcs->pa = (uintptr_t)vmcs->vmcs;
    vmx_vmcs_reset(v, vmcs);
}

void vmx_vmcs_reset(struct vcpu *v, struct vmx_vmcs *vmcs) {
    const struct vmx_caps *caps = vc();
    memset(vmcs->cache, 0, sizeof(struct vmx_vmcs_cache));
    vmcs->launched = false;
    vmclear(vmcs->pa);
    *(uint32_t *)vmcs->vmcs = (uint32_t)caps->vmx_basic & 0x7fffffff;
    vmclear(vmcs->pa);
    vmptrld(vmcs->pa);
    write_host_state(v->cpu);
    if (caps->pt_passthrough) {
        vmwrite(VMCS_GUEST_RTIT_CTL, 0);
    }
    if (caps->mpx_passthrough) {
        vmwrite(VMCS_GUEST_BNDCFGS, 0);
    }
    if (caps->perf_global_switched) {
        vmwrite(VMCS_GUEST_PERF_GLOBAL_CTRL, 0);
    }
    vmptrld(v->vmcs_pa);
}

uint64_t vmx_shadow_vmcs_create(void) {
    uint32_t *region = page_alloc(1);
    region[0] = ((uint32_t)vc()->vmx_basic & 0x7fffffff) | (uint32_t)1 << 31;
    uintptr_t pa = (uintptr_t)region;
    vmclear(pa);
    return pa;
}

void vmx_other_vmcs(struct vcpu *v, uintptr_t pa) {
    cache_flush(v->vmcs_cache);
    vmptrld(pa);
}

uint64_t vmx_other_read(uint32_t field) {
    return vmread(field);
}

void vmx_other_write(uint32_t field, uint64_t value) {
    vmwrite(field, value);
}

void vmx_own_vmcs(struct vcpu *v) {
    vmptrld(v->vmcs_pa);
}

void vmx_vmcs_swap(struct vcpu *v, struct vmx_vmcs *other) {
    cache_flush(v->vmcs_cache);
    struct vmx_vmcs current = {
        .vmcs = v->vmcs,
        .pa = v->vmcs_pa,
        .launched = v->vmx_launched,
        .cache = v->vmcs_cache
    };
    v->vmcs = other->vmcs;
    v->vmcs_pa = other->pa;
    v->vmx_launched = other->launched;
    v->vmcs_cache = other->cache;
    *other = current;
    vmptrld(v->vmcs_pa);
}

void vmx_vmcs_swap_lost(struct vcpu *v, struct vmx_vmcs *other) {
    struct vmx_vmcs current = {
        .vmcs = v->vmcs,
        .pa = v->vmcs_pa,
        .launched = false,
        .cache = v->vmcs_cache
    };
    memset(current.cache, 0, sizeof(struct vmx_vmcs_cache));
    memset(other->cache, 0, sizeof(struct vmx_vmcs_cache));
    v->vmcs = other->vmcs;
    v->vmcs_pa = other->pa;
    v->vmx_launched = false;
    v->vmcs_cache = other->cache;
    *other = current;
}

void vmx_vcpu_init(struct vcpu *v) {
    v->vmcs_cache = cache_alloc();
    v->vmcs = page_alloc(1);
    v->vmcs_pa = (uintptr_t)v->vmcs;
    vmx_vcpu_power_on(v);
}

void vmx_cpu_off(void) {
    struct vcpu *v = this_cpu()->vcpu;
    if (v != NULL) {
        vmclear(v->vmcs_pa);
        v->vmx_launched = false;
    }
    asm volatile ("vmxoff" ::: "cc", "memory");
    write_cr4(read_cr4() & ~CR4_VMXE);
}

void vmx_vcpu_power_on(struct vcpu *v) {
    const struct vmx_caps *caps = vc();
    struct cpu *cpu = v->cpu;

    *(uint32_t *)v->vmcs = (uint32_t)caps->vmx_basic & 0x7fffffff;
    vmclear(v->vmcs_pa);
    vmptrld(v->vmcs_pa);
    v->vmx_launched = false;

    // Interrupts and NMIs reach the hypervisor, which passes the guest's on.
    uint32_t pin_require = PIN_EXT_INTR_EXITING | PIN_NMI_EXITING | PIN_VIRTUAL_NMIS;
    vmx_write(VMCS_PIN_CONTROLS, adjust_controls(caps->pin_cap, 0, pin_require, "pin-based"));

    // CR8 is the virtual local APIC's TPR; the guest's TSC is offset (msr.c);
    // MONITOR and MWAIT are carried out in the hypervisor (mwait.c).
    uint32_t proc_require = PROC_HLT_EXITING | PROC_MWAIT_EXITING | PROC_MONITOR_EXITING
                          | PROC_IO_BITMAPS | PROC_MSR_BITMAPS | PROC_SECONDARY_CONTROLS
                          | PROC_TPR_SHADOW | PROC_TSC_OFFSETTING;
    vmx_write(
        VMCS_PROC_CONTROLS, adjust_controls(caps->proc_cap, 0, proc_require, "processor-based")
    );
    // RDMSRLIST and WRMSRLIST, which then exit at the MSRs the bitmaps trap
    // (SDM 325462-093 Vol. 3C, 28.1.3), where the guest's CPUID has them
    // (cpuid.c); IPI virtualisation joins them (vlapic.c).
    if (control_allowed(caps->proc_cap, PROC_TERTIARY_CONTROLS)) {
        vmx_write(VMCS_TERTIARY_CONTROLS, caps->proc3_cap & PROC3_MSR_LIST);
        if (vmx_tertiary_allowed(PROC3_MSR_LIST)) {
            vmx_write(VMCS_PROC_CONTROLS, vmx_read(VMCS_PROC_CONTROLS) | PROC_TERTIARY_CONTROLS);
        }
    }

    // What the guest's instructions need to work as they would without VMX.
    uint32_t proc2_want = PROC2_RDTSCP | PROC2_INVPCID | PROC2_XSAVES | PROC2_USER_WAIT_PAUSE;
    uint32_t proc2_require = PROC2_EPT | PROC2_UNRESTRICTED_GUEST;
    uint32_t exit_want = EXIT_SAVE_DEBUG_CONTROLS;
    uint32_t entry_want = ENTRY_LOAD_DEBUG_CONTROLS;
    // Intel PT's trace without the hypervisor's exits in it.
    if (caps->pt_passthrough) {
        proc2_require |= PROC2_PT_USE_GPA;
        proc2_want |= PROC2_CONCEAL_VMX_FROM_PT;
        exit_want |= EXIT_CLEAR_RTIT_CTL | EXIT_CONCEAL_VMX_FROM_PT;
        entry_want |= ENTRY_LOAD_RTIT_CTL | ENTRY_CONCEAL_VMX_FROM_PT;
    }
    if (caps->mpx_passthrough) {
        exit_want |= EXIT_CLEAR_BNDCFGS;
        entry_want |= ENTRY_LOAD_BNDCFGS;
    }
    if (caps->perf_global_switched) {
        exit_want |= EXIT_LOAD_PERF_GLOBAL_CTRL
                   | (caps->perf_global_saved ? EXIT_SAVE_PERF_GLOBAL_CTRL : 0);
        entry_want |= ENTRY_LOAD_PERF_GLOBAL_CTRL;
    }
    // The guest's CET state is the VMCS's, for the controls of its own VMX
    // that load it (nvmx.c): entries load it and exits save it (SDM 325462-093
    // Vol. 3C, 29.3.2.1, 29.3.2.3, 30.3.1, and 30.3.3), while the hypervisor
    // runs with CR4.CET clear, where it does nothing.
    if (vmx_cet_switched()) {
        entry_want |= ENTRY_LOAD_CET_STATE;
    }
    if (caps->lbr_switched) {
        exit_want |= EXIT_CLEAR_LBR_CTL;
        entry_want |= ENTRY_LOAD_LBR_CTL;
    }
    if (vmx_vpid_usable()) {
        proc2_require |= PROC2_VPID;
    }
    vmx_write(
        VMCS_PROC_CONTROLS2,
        adjust_controls(caps->proc2_cap, proc2_want, proc2_require, "secondary")
    );
    // XSAVES and XRSTORS exit for the IA32_XSS bits the bitmap has (SDM
    // 325462-093 Vol. 3C, 27.6.20): none.
    if ((vmx_read(VMCS_PROC_CONTROLS2) & PROC2_XSAVES) != 0) {
        vmx_write(VMCS_XSS_EXIT_BITMAP, 0);
    }

    uint32_t exit_require = EXIT_HOST_ADDR_SPACE_SIZE | EXIT_ACK_INTR_ON_EXIT | EXIT_SAVE_EFER
                          | EXIT_LOAD_EFER | EXIT_SAVE_PAT | EXIT_LOAD_PAT;
    vmx_write(
        VMCS_EXIT_CONTROLS, adjust_controls(caps->exit_cap, exit_want, exit_require, "VM-exit")
    );
    vmx_write(
        VMCS_ENTRY_CONTROLS,
        adjust_controls(caps->entry_cap, entry_want, ENTRY_LOAD_EFER | ENTRY_LOAD_PAT, "VM-entry")
    );

    vmx_write(VMCS_EXCEPTION_BITMAP, 0);
    vmx_write(VMCS_PF_ERROR_MASK, 0);
    vmx_write(VMCS_PF_ERROR_MATCH, 0);
    vmx_write(VMCS_CR3_TARGET_COUNT, 0);
    vmx_write(VMCS_EXIT_MSR_STORE_COUNT, 0);
    vmx_write(VMCS_EXIT_MSR_LOAD_COUNT, 0);
    vmx_write(VMCS_ENTRY_MSR_LOAD_COUNT, 0);
    vmx_write(VMCS_ENTRY_INTR_INFO, 0);
    // Exits save the guest's IA32_RTIT_CTL and IA32_BNDCFGS here for entries
    // to load (SDM 325462-093 Vol. 3C, 30.3.1).
    if (caps->pt_passthrough) {
        vmx_write(VMCS_GUEST_RTIT_CTL, 0);
    }
    if (caps->mpx_passthrough) {
        vmx_write(VMCS_GUEST_BNDCFGS, 0);
    }
    // IA32_LBR_CTL's reset value (SDM 325462-093 Vol. 4, Table 2-2).
    if (caps->lbr_switched) {
        vmx_write(VMCS_GUEST_LBR_CTL, 0);
    }
    // The SDM gives the CET state no value after a reset or INIT (325462-093
    // Vol. 3A, Table 12-1): clear, as Linux 7.3.8's KVM has it
    // (vmx_vcpu_reset()).
    if (vmx_cet_switched()) {
        vmx_write(VMCS_GUEST_S_CET, 0);
        vmx_write(VMCS_GUEST_SSP, 0);
        vmx_write(VMCS_GUEST_INTR_SSP_TABLE, 0);
    }
    // The guest's counters start as the firmware left them, and stop in the
    // hypervisor from now on.
    if (caps->perf_global_switched) {
        vmx_write(VMCS_GUEST_PERF_GLOBAL_CTRL, rdmsr(MSR_IA32_PERF_GLOBAL_CTRL));
        wrmsr(MSR_IA32_PERF_GLOBAL_CTRL, 0);
    }

    vmx_set_io_bitmaps(false);
    vmx_write(VMCS_MSR_BITMAP, virt_msr_bitmap());
    vmx_load_gpt_root(v);
    if (vmx_vpid_usable()) {
        vmx_write(VMCS_VPID, 1);
    }

    vmx_write(VMCS_CR0_MASK, vmx_cr0_mask());
    vmx_write(VMCS_CR4_MASK, vmx_cr4_mask());

    write_host_state(cpu);

    vmx_write(VMCS_LINK_POINTER, ~(uint64_t)0);
    vmx_write(VMCS_GUEST_DEBUGCTL, 0);
    vmx_write(VMCS_GUEST_DR7, 0x400);
    // The PAT's power-on value.
    vmx_write(VMCS_GUEST_PAT, (uint64_t)0x0007040600070406);
    vmx_write(VMCS_GUEST_SYSENTER_CS, 0);
    vmx_write(VMCS_GUEST_SYSENTER_ESP, 0);
    vmx_write(VMCS_GUEST_SYSENTER_EIP, 0);
    vmx_write(VMCS_GUEST_INTERRUPTIBILITY, 0);
    vmx_write(VMCS_GUEST_ACTIVITY_STATE, ACTIVITY_ACTIVE);
    vmx_write(VMCS_GUEST_PENDING_DBG, 0);
}

void vmx_async_access(uintptr_t gpa) {
    // Trace output there ends the guest's tracing with an operational error,
    // as output to restricted memory does (SDM 325462-093 Vol. 3C, 36.3.10).
    // Outside the guest IA32_RTIT_CTL is 0, which lets IA32_RTIT_STATUS be
    // written.
    uint64_t ctl = vc()->pt_passthrough ? vmx_read(VMCS_GUEST_RTIT_CTL) : 0;
    uint64_t status;
    if ((ctl & RTIT_CTL_TRACEEN) != 0 && rdmsr_safe(MSR_IA32_RTIT_STATUS, &status)) {
        wrmsr_safe(MSR_IA32_RTIT_STATUS, status | RTIT_STATUS_ERROR);
        vmx_write(VMCS_GUEST_RTIT_CTL, ctl & ~(uint64_t)RTIT_CTL_TRACEEN);
        return;
    }
    static _Atomic(unsigned int) reported;
    if (atomic_fetch_add_explicit(&reported, 1, memory_order_relaxed) < 8) {
        printf(
            "An access the processor made for the guest outside of any instruction reached %#llx, "
            "where it has no RAM\n",
            (unsigned long long)gpa
        );
    }
}

static void vmx_dump_guest(void) {
    printf(
        "Guest RIP %#llx RSP %#llx RFLAGS %#llx\n",
        (unsigned long long)vmx_read(VMCS_GUEST_RIP), (unsigned long long)vmx_read(VMCS_GUEST_RSP),
        (unsigned long long)vmx_read(VMCS_GUEST_RFLAGS)
    );
    printf(
        "Guest CR0 %#llx CR3 %#llx CR4 %#llx EFER %#llx entry controls %#llx\n",
        (unsigned long long)vmx_read(VMCS_GUEST_CR0),
        (unsigned long long)vmx_read(VMCS_GUEST_CR3),
        (unsigned long long)vmx_read(VMCS_GUEST_CR4),
        (unsigned long long)vmx_read(VMCS_GUEST_EFER),
        (unsigned long long)vmx_read(VMCS_ENTRY_CONTROLS)
    );
    static const char *names[] = { "ES", "CS", "SS", "DS", "FS", "GS", "LDTR", "TR" };
    for (size_t i = 0; i < 8; i++) {
        printf(
            "Guest %s sel %#llx base %#llx limit %#llx ar %#llx\n",
            names[i],
            (unsigned long long)vmx_read(seg_sel_fields[i]),
            (unsigned long long)vmx_read(seg_base_fields[i]),
            (unsigned long long)vmx_read(seg_limit_fields[i]),
            (unsigned long long)vmx_read(seg_ar_fields[i])
        );
    }
}

// The PDPTEs PAE paging takes from what cr3 points to: where checked, false,
// loading none, if one sets a bit it reserves, which MOV to CR0, CR3, or CR4
// refuses with #GP(0) (SDM 325462-093 Vol. 2B, MOV to/from Control Registers).
static bool load_pdptes(uint64_t cr3, bool checked) {
    uint64_t pdptes[4] = { 0 };
    guest_mem_phys_read(cr3 & 0xffffffe0, pdptes, sizeof(pdptes));
    for (size_t i = 0; checked && i < 4; i++) {
        if (!guest_mem_pdpte_valid(pdptes[i])) {
            return false;
        }
    }
    vmx_write(VMCS_GUEST_PDPTE0, pdptes[0]);
    vmx_write(VMCS_GUEST_PDPTE1, pdptes[1]);
    vmx_write(VMCS_GUEST_PDPTE2, pdptes[2]);
    vmx_write(VMCS_GUEST_PDPTE3, pdptes[3]);
    return true;
}

// PAE paging outside IA-32e mode, whose PDPTEs the processor holds.
static bool pae_paging(void) {
    return (vmx_read(VMCS_GUEST_CR0) & CR0_PG) != 0 && (vmx_read(VMCS_GUEST_CR4) & CR4_PAE) != 0
        && (vmx_read(VMCS_GUEST_EFER) & EFER_LMA) == 0;
}

// The bits whose change makes MOV to CR0 or CR4 load the PDPTEs (SDM
// 325462-093 Vol. 3A, 5.4.1).
#define PDPTE_CR0_BITS (CR0_PG | CR0_CD | CR0_NW)
#define PDPTE_CR4_BITS (CR4_PAE | CR4_PGE | CR4_PSE | CR4_SMEP)

// What the processor does itself on a MOV to CR0 or CR4 that it carries out,
// from the old values to the new: paging with EFER.LME on activates long mode,
// and PAE paging outside long mode loads the PDPTEs CR3 points to. Returns
// false where the move raises #GP instead.
static bool vmx_paging_changed(uint64_t old0, uint64_t old4, uint64_t cr0, uint64_t cr4) {
    uint64_t efer = vmx_read(VMCS_GUEST_EFER);
    bool paging = (cr0 & CR0_PG) != 0;
    bool pae = (cr4 & CR4_PAE) != 0;
    bool long_mode = paging && (efer & EFER_LME) != 0;
    if (long_mode && !pae) {
        return false;
    }
    bool reload = ((cr0 ^ old0) & PDPTE_CR0_BITS) != 0 || ((cr4 ^ old4) & PDPTE_CR4_BITS) != 0;
    if (paging && pae && !long_mode && reload && !load_pdptes(vmx_read(VMCS_GUEST_CR3), true)) {
        return false;
    }
    uint64_t entry = vmx_read(VMCS_ENTRY_CONTROLS) & ~(uint64_t)ENTRY_IA32E_MODE_GUEST;
    if (long_mode) {
        efer |= EFER_LMA;
        entry |= ENTRY_IA32E_MODE_GUEST;
    } else {
        efer &= ~(uint64_t)EFER_LMA;
    }
    vmx_write(VMCS_GUEST_EFER, efer);
    vmx_write(VMCS_ENTRY_CONTROLS, entry);
    return true;
}

void vmx_set_io_bitmaps(bool lent) {
    uintptr_t bitmaps = lent ? virt_io_bitmap_lent() : virt_io_bitmap();
    vmx_write(VMCS_IO_BITMAP_A, bitmaps);
    vmx_write(VMCS_IO_BITMAP_B, bitmaps + PAGE_SIZE);
}

void vmx_load_gpt_root(struct vcpu *v) {
    uint64_t eptp = nvmx_ept_pointer(v);
    if (eptp == 0) {
        eptp = gpt_root() | EPTP_WALK_4 | EPTP_WB | (gpt_dirty_tracked() ? EPTP_DIRTY : 0);
    }
    vmx_write(VMCS_EPT_POINTER, eptp);
}

void vmx_load_guest_pdptes(void) {
    if (pae_paging()) {
        load_pdptes(vmx_read(VMCS_GUEST_CR3), false);
    }
}

bool vmx_load_guest_cr3(uint64_t cr3, bool checked) {
    if (pae_paging() && !load_pdptes(cr3, checked)) {
        return false;
    }
    vmx_write(VMCS_GUEST_CR3, cr3);
    // As MOV to CR3 drops the guest's translations.
    if (vmx_vpid_usable()) {
        vmx_invvpid(2, 0, 0);
    }
    return true;
}

void vmx_catch_mf(struct vcpu *v) {
    uint64_t bitmap = vmx_read(VMCS_EXCEPTION_BITMAP);
    uint64_t mf = (uint64_t)1 << VECTOR_MF;
    vmx_write(VMCS_EXCEPTION_BITMAP, ferr_catches(v) ? bitmap | mf : bitmap & ~mf);
}

void vmx_task_switched(struct vcpu *v, bool nmi) {
    v->cr0_shadow |= CR0_TS;
    vmx_write(VMCS_CR0_SHADOW, v->cr0_shadow);
    vmx_write(VMCS_GUEST_CR0, vmx_read(VMCS_GUEST_CR0) | CR0_TS);
    // The local breakpoints are the old task's.
    vmx_write(VMCS_GUEST_DR7, vmx_read(VMCS_GUEST_DR7) & ~(uint64_t)0x155);
    uint64_t intr = vmx_read(VMCS_GUEST_INTERRUPTIBILITY)
                  & ~(uint64_t)(INTERRUPTIBILITY_STI | INTERRUPTIBILITY_MOV_SS);
    if (nmi) {
        intr |= INTERRUPTIBILITY_NMI;
    }
    vmx_write(VMCS_GUEST_INTERRUPTIBILITY, intr);
}

// The source of a task switch, exit qualification bits 31:30, and, for task
// gates, the event the IDT delivered, which the switch consumes: SDM
// 325462-093 Vol. 3C, Table 30-2 and 28.4.2.
static void vmx_handle_task_switch(struct vcpu *v, uint64_t qual) {
    int source = (int)((qual >> 30) & 3);
    struct task_event event = { 0 };
    if (source == TASK_GATE) {
        uint32_t info = (uint32_t)vmx_read(VMCS_IDT_VECTORING_INFO);
        uint32_t type = info & ((uint32_t)7 << 8);
        event.vector = (uint8_t)info;
        event.exception = type == INTR_TYPE_HW_EXCEPTION;
        event.software = type == INTR_TYPE_SW_INTR || type == INTR_TYPE_PRIV_SW_EXCEPTION
                      || type == INTR_TYPE_SW_EXCEPTION;
        event.nmi = type == INTR_TYPE_NMI;
        event.external = type != INTR_TYPE_SW_INTR && type != INTR_TYPE_SW_EXCEPTION;
        event.error_valid = (info & INTR_INFO_ERROR_CODE) != 0;
        if (event.error_valid) {
            event.error = (uint32_t)vmx_read(VMCS_IDT_VECTORING_ERROR);
        }
        v->redeliver = 0;
    }
    task_switch(
        v, (uint16_t)qual, source, source == TASK_GATE ? &event : NULL,
        (unsigned int)vmx_read(VMCS_EXIT_INSTR_LEN)
    );
}

// The access types of control register exits' qualification (SDM 325462-093
// Vol. 3C, Table 30-3), whose register number APX widens to bits 12:8 (Intel
// APX 355828-009, Table 3.12).
#define CR_ACCESS_MOV_TO 0
#define CR_ACCESS_MOV_FROM 1
#define CR_ACCESS_CLTS 2
#define CR_ACCESS_LMSW 3

// The one MSR UWRMSR writes (SDM 325462-093 Vol. 2B, UWRMSR).
#define MSR_IA32_UARCH_MISC_CTL 0x1b01

// Whether the processor takes CR0 and CR4 values, the old ones then the new,
// as the guest sees them: the #GP(0) cases of MOV to CR0 and CR4 (SDM
// 325462-093 Vol. 2B, MOV to/from Control Registers, and Vol. 3A, 2.5) as
// Linux 7.3.8's KVM checks them (regs.c, kvm_set_cr0() and kvm_set_cr4()), but
// for the PDPTEs, which vmx_paging_changed() checks.
static bool cr_valid(uint64_t old0, uint64_t old4, uint64_t cr0, uint64_t cr4) {
    uint64_t efer = vmx_read(VMCS_GUEST_EFER);
    bool lma = (efer & EFER_LMA) != 0;
    bool code64 = lma && (vmx_read(VMCS_GUEST_CS_AR) & VMX_AR_L) != 0;
    // Reserved bits, invalid combinations, and the CR4 bits of features the
    // guest does not get.
    if ((cr0 >> 32) != 0
     || ((cr0 & CR0_PG) != 0 && (cr0 & CR0_PE) == 0)
     || ((cr0 & CR0_NW) != 0 && (cr0 & CR0_CD) == 0)
     || (cr4 & ~cpuid_cr4_allowed() & ~(uint64_t)CR4_VMXE) != 0) {
        return false;
    }
    // CET needs WP.
    if ((cr4 & CR4_CET) != 0 && (cr0 & CR0_WP) == 0) {
        return false;
    }
    // PCIDE only in IA-32e mode with paging, and from 0 only with CR3's PCID
    // 0.
    if ((cr4 & CR4_PCIDE) != 0
     && (!lma || (cr0 & CR0_PG) == 0
      || ((old4 & CR4_PCIDE) == 0 && (vmx_read(VMCS_GUEST_CR3) & 0xfff) != 0))) {
        return false;
    }
    // IA-32e mode keeps PAE and LA57, and 64-bit code paging.
    if (lma
     && ((cr4 & CR4_PAE) == 0 || ((cr4 ^ old4) & CR4_LA57) != 0
      || (code64 && (cr0 & CR0_PG) == 0))) {
        return false;
    }
    // Activating IA-32e mode takes CS.L clear and a 32-bit TSS.
    if ((efer & EFER_LME) != 0 && (cr0 & CR0_PG) != 0 && (old0 & CR0_PG) == 0) {
        uint64_t tr_type = vmx_read(VMCS_GUEST_TR_AR) & 0xf;
        if ((vmx_read(VMCS_GUEST_CS_AR) & VMX_AR_L) != 0 || tr_type == 1 || tr_type == 3) {
            return false;
        }
    }
    return true;
}

// What a write of CR0 or CR4 does, with the bits the host owns as the guest
// believes them.
static void cr_write(struct vcpu *v, unsigned int cr, uint64_t value) {
    uint64_t old0 = vcpu_cr0(v);
    uint64_t old4 = vcpu_cr4(v);
    if (!cr_valid(old0, old4, cr == 0 ? value : old0, cr == 4 ? value : old4)
     || !nvmx_cr_allowed(v, cr, value)) {
        vcpu_inject_exception(v, 13, true, 0);
        return;
    }
    if (cr == 0) {
        value = vcpu_cr0_written(value);
    }
    uint64_t real0 = vmx_read(VMCS_GUEST_CR0);
    uint64_t real4 = vmx_read(VMCS_GUEST_CR4);
    uint64_t cr0 = cr == 0 ? vmx_cr0_real(value) : real0;
    uint64_t cr4 = cr == 4 ? vmx_cr4_real(value) : real4;
    if (!vmx_paging_changed(real0, real4, cr0, cr4)) {
        vcpu_inject_exception(v, 13, true, 0);
        return;
    }
    if (cr == 0) {
        v->cr0_shadow = value;
        vmx_write(VMCS_CR0_SHADOW, value);
        vmx_write(VMCS_GUEST_CR0, cr0);
        vmx_catch_mf(v);
    } else {
        v->cr4_shadow = value;
        vmx_write(VMCS_CR4_SHADOW, value);
        vmx_write(VMCS_GUEST_CR4, cr4);
    }
    // The guest's translations go where the move would have dropped them (SDM
    // 325462-093 Vol. 3A, 5.10.4.1), as the processor did not carry it out.
    if (((real0 ^ cr0) & CR0_PG) != 0 || ((cr4 ^ real4) & (CR4_PGE | CR4_PAE)) != 0
     || ((real4 & ~cr4) & CR4_PCIDE) != 0 || ((cr4 & ~real4) & CR4_SMEP) != 0) {
        if (vmx_vpid_usable()) {
            vmx_invvpid(2, 0, 0);
        }
    }
    vcpu_skip_instruction(v);
}

// CR0 and CR4 writes trap through their guest/host masks; the other accesses
// only would where their exiting controls, which the hypervisor leaves clear,
// or masks covering CR0's low bits, made them.
static void vmx_handle_cr_access(struct vcpu *v, uint64_t qual) {
    unsigned int cr = qual & 15;
    unsigned int type = (qual >> 4) & 3;
    unsigned int reg = (qual >> 8) & 31;
    uint64_t cr0 = vcpu_cr0(v);
    switch (type) {
        case CR_ACCESS_MOV_TO: {
            uint64_t value = vcpu_gpr(v, reg);
            // Outside 64-bit mode the move takes the register's low 32 bits.
            if ((vmx_read(VMCS_GUEST_EFER) & EFER_LMA) == 0
             || (vmx_read(VMCS_GUEST_CS_AR) & VMX_AR_L) == 0) {
                value = (uint32_t)value;
            }
            if (cr == 0 || cr == 4) {
                cr_write(v, cr, value);
            } else if (cr == 3) {
                if (vmx_load_guest_cr3(value, true)) {
                    vcpu_skip_instruction(v);
                } else {
                    vcpu_inject_exception(v, 13, true, 0);
                }
            } else if (value >> 4 != 0) {
                vcpu_inject_exception(v, 13, true, 0);
            } else {
                vlapic_set_cr8(v, (uint32_t)value);
                vcpu_skip_instruction(v);
            }
            break;
        }
        case CR_ACCESS_MOV_FROM: {
            vcpu_set_gpr(v, reg, cr == 3 ? vmx_read(VMCS_GUEST_CR3) : vlapic_cr8(v));
            vcpu_skip_instruction(v);
            break;
        }
        case CR_ACCESS_CLTS: {
            cr_write(v, 0, cr0 & ~(uint64_t)CR0_TS);
            break;
        }
        default: {
            // LMSW loads MP, EM, and TS, and PE but never clears it (SDM
            // 325462-093 Vol. 2A, LMSW).
            uint64_t msw = (qual >> 16) & 0xf;
            cr_write(v, 0, (cr0 & ~(uint64_t)0xe) | (msw & 0xe) | ((cr0 | msw) & CR0_PE));
            break;
        }
    }
}

// The general register an exit's instruction information names, R16 to R31
// included in the extended field, which processors with APX fill in (Intel APX
// 355828-009, 3.1.4.4.1).
static unsigned int exit_register(void) {
    if ((cpuid_xcr0_allowed() & XCR0_APX) != 0) {
        return (vmx_read(VMCS_EXIT_EXT_INSTR_INFO) >> 16) & 31;
    }
    return (vmx_read(VMCS_EXIT_INSTR_INFO) >> 3) & 15;
}

// An entry of RDMSRLIST or WRMSRLIST whose MSR the bitmaps trap: the exit
// leaves RCX's bit for it set, has its MSR's address as the qualification, and
// WRMSRLIST's data in the MSR-data field (SDM 325462-093 Vol. 3C, 28.1.3 and
// 30.2.5). The entry is carried out here, and the instruction goes on with the
// rest when the guest runs it again, as after an interrupt between entries
// (SDM 325462-093 Vol. 2A, RDMSRLIST; Vol. 2D, WRMSRLIST).
static void vmx_handle_msr_list(struct vcpu *v, uint32_t msr, bool write) {
    uint64_t rcx = v->gprs.rcx;
    if (rcx == 0) {
        vcpu_skip_instruction(v);
        return;
    }
    if (write) {
        if (!exit_msr_write(v, msr, vmx_read(VMCS_MSR_DATA))) {
            vcpu_inject_exception(v, VECTOR_GP, true, 0);
            return;
        }
    } else {
        uint64_t value;
        uint64_t linear;
        uintptr_t ea = v->gprs.rdi + 8 * (uint64_t)__builtin_ctzll(rcx);
        if (!exit_msr_read(v, msr, &value)) {
            vcpu_inject_exception(v, VECTOR_GP, true, 0);
            return;
        }
        if (!insn_segment_linear(v, VCPU_SEG_DS, ea, sizeof(uint64_t), true, &linear)
         || !mmio_write_linear(v, linear, &value, sizeof(uint64_t))) {
            return;
        }
    }
    v->gprs.rcx = rcx & (rcx - 1);
    if (v->gprs.rcx == 0) {
        vcpu_skip_instruction(v);
    }
}

static void vmx_handle_io(struct vcpu *v, uint64_t qual) {
    size_t size = (qual & 7) + 1;
    bool in = ((qual >> 3) & 1) != 0;
    bool string = ((qual >> 4) & 1) != 0;
    uint16_t port = qual >> 16;

    if (string) {
        exit_string_io(v, port);
        return;
    }

    uint32_t value = (uint32_t)v->gprs.rax;
    exit_io(v, port, size, in, &value);
    if (v->io_retry) {
        v->io_retry = false;
        return;
    }
    if (in) {
        uint64_t mask = size == 4 ? (uint64_t)0xffffffff : ((uint64_t)1 << (size * 8)) - 1;
        if (size == 4) {
            v->gprs.rax = value;
        } else {
            v->gprs.rax = (v->gprs.rax & ~mask) | (value & mask);
        }
    }
    vcpu_skip_instruction(v);
    if (vga_port_emulated(port, size) || vgabios_port(port, size)) {
        run_begin(v);
    }
}

// The guest got where the processor cannot go on from, as a triple fault does:
// the machine resets, as a PC's chipset makes it.
noreturn void vmx_shutdown(const char *why) {
    bool shown = log_take_screen();
    printf("%s\n", why);
    vmx_dump_guest();
    virt_reset(shown);
}

// An event whose delivery reached emulated memory at gpa: the hypervisor
// delivers it itself where it can.
static void emulated_delivery(struct vcpu *v, uintptr_t gpa) {
    if (!event_deliver_real_mode(v)) {
        event_undeliverable(v, gpa);
    }
}

static void vmx_handle_exit(struct vcpu *v) {
    uint32_t reason = vmx_read(VMCS_EXIT_REASON);
    atomic_store_explicit(&v->last_exit, reason & 0xffff, memory_order_relaxed);
    profile_exit(v, reason & 0xffff);
    uint64_t qual = vmx_read(VMCS_EXIT_QUALIFICATION);
    if (!nvmx_in_l2(v)) {
        vlapic_vtimer_exited(v);
    }
    if (nvmx_l2_exit(v, reason, qual)) {
        return;
    }

    if ((reason & EXIT_REASON_ENTRY_FAILURE) != 0) {
        // A machine check during the entry is the guest's to handle; a state
        // the processor will not enter ends the guest as a triple fault does.
        if ((reason & 0xffff) == EXIT_REASON_MACHINE_CHECK) {
            vcpu_inject_exception(v, 18, false, 0);
            return;
        }
        printf(
            "VM entry failed, exit reason %#x, qualification %#llx\n",
            reason, (unsigned long long)qual
        );
        vmx_shutdown("The guest's state cannot be entered");
    }

    switch (reason & 0xffff) {
        case EXIT_REASON_EXCEPTION_NMI: {
            uint32_t info = (uint32_t)vmx_read(VMCS_EXIT_INTR_INFO);
            if ((info & ((uint32_t)7 << 8)) == INTR_TYPE_NMI) {
                event_nmi(v);
            } else if ((info & ((uint32_t)7 << 8)) == INTR_TYPE_HW_EXCEPTION) {
                // #MF is the hypervisor's while the guest's CR0.NE is clear;
                // any other is the guest's after all.
                uint32_t error = (uint32_t)vmx_read(VMCS_EXIT_INTR_ERROR);
                if ((info & 0xff) == VECTOR_MF && ferr_catches(v)) {
                    ferr_fault(v);
                } else if ((info & 0xff) == 14) {
                    vcpu_inject_page_fault(v, qual, error);
                } else {
                    vcpu_inject_exception_data(
                        v, (uint8_t)info, (info & INTR_INFO_ERROR_CODE) != 0, error,
                        (info & 0xff) == 1 ? qual : 0
                    );
                }
            }
            break;
        }
        case EXIT_REASON_EXTERNAL_INTR: {
            event_interrupt((uint8_t)vmx_read(VMCS_EXIT_INTR_INFO));
            break;
        }
        case EXIT_REASON_HLT: {
            vcpu_halt(v);
            break;
        }
        case EXIT_REASON_MONITOR: {
            mwait_monitor(v);
            break;
        }
        case EXIT_REASON_MWAIT: {
            mwait_wait(v);
            break;
        }
        case EXIT_REASON_INTR_WINDOW:
        case EXIT_REASON_NMI_WINDOW:
        case EXIT_REASON_TPR_BELOW_THRESHOLD: {
            break;
        }
        case EXIT_REASON_MONITOR_TRAP: {
            vcpu_step_done(v);
            break;
        }
        case EXIT_REASON_CPUID: {
            exit_cpuid(v);
            break;
        }
        case EXIT_REASON_VMCALL: {
            exit_vmcall(v);
            break;
        }
        case EXIT_REASON_CR_ACCESS: {
            vmx_handle_cr_access(v, qual);
            break;
        }
        case EXIT_REASON_TASK_SWITCH: {
            vmx_handle_task_switch(v, qual);
            break;
        }
        case EXIT_REASON_IO: {
            vmx_handle_io(v, qual);
            break;
        }
        case EXIT_REASON_RDMSR: {
            exit_rdmsr(v);
            break;
        }
        case EXIT_REASON_WRMSR: {
            exit_wrmsr(v);
            break;
        }
        // The immediate forms of RDMSR and WRMSRNS, which exit where the
        // implicit ones do, with the MSR's address as the exit qualification
        // (Intel APX 355828-009, 6.49.2.1).
        case EXIT_REASON_RDMSR_IMM:
        case EXIT_REASON_WRMSRNS_IMM: {
            bool write = (reason & 0xffff) == EXIT_REASON_WRMSRNS_IMM;
            exit_msr_register(v, (uint32_t)qual, exit_register(), write);
            break;
        }
        case EXIT_REASON_RDMSRLIST:
        case EXIT_REASON_WRMSRLIST: {
            vmx_handle_msr_list(v, (uint32_t)qual, (reason & 0xffff) == EXIT_REASON_WRMSRLIST);
            break;
        }
        // URDMSR and UWRMSR, which exit for the MSRs the bitmaps trap and for
        // those from 2000H to 3FFFH once the user-MSR bitmap lets them
        // through, reported as the immediate forms are (SDM 325462-093 Vol.
        // 3C, 28.1.3; Intel APX 355828-009, 6.68.2.1 and 6.69.2.1).
        case EXIT_REASON_URDMSR: {
            exit_msr_register(v, (uint32_t)qual, exit_register(), false);
            break;
        }
        case EXIT_REASON_UWRMSR: {
            if ((uint32_t)qual != MSR_IA32_UARCH_MISC_CTL) {
                vcpu_inject_exception(v, 13, true, 0);
                break;
            }
            exit_msr_register(v, (uint32_t)qual, exit_register(), true);
            break;
        }
        case EXIT_REASON_XSETBV: {
            exit_xsetbv(v);
            break;
        }
        case EXIT_REASON_INVD: {
            // Throwing away the host's dirty cache lines is not an option.
            wbinvd();
            vcpu_skip_instruction(v);
            break;
        }
        // An INIT, which the guest's VMX operation, an instruction being
        // stepped, and its guest's exit decide on from the next entry.
        case EXIT_REASON_INIT: {
            atomic_store_explicit(&v->cpu->init_pending, true, memory_order_release);
            break;
        }
        case EXIT_REASON_TRIPLE_FAULT: {
            vmx_shutdown("Guest triple fault");
        }
        case EXIT_REASON_GETSEC: {
            vcpu_inject_exception(v, 6, false, 0);
            break;
        }
        case EXIT_REASON_VMCLEAR:
        case EXIT_REASON_VMLAUNCH:
        case EXIT_REASON_VMPTRLD:
        case EXIT_REASON_VMPTRST:
        case EXIT_REASON_VMREAD:
        case EXIT_REASON_VMRESUME:
        case EXIT_REASON_VMWRITE:
        case EXIT_REASON_VMXOFF:
        case EXIT_REASON_VMXON:
        case EXIT_REASON_INVEPT:
        case EXIT_REASON_INVVPID:
        case EXIT_REASON_VMFUNC: {
            nvmx_instruction(v, reason & 0xffff);
            break;
        }
        case EXIT_REASON_APIC_ACCESS: {
            // What the processor does not virtualise of the local APIC's page
            // (SDM 325462-093 Vol. 3C, 32.4), which is the vCPU's own.
            uint64_t type = APIC_ACCESS_TYPE(qual);
            if (type == APIC_ACCESS_LINEAR_ASYNC || type == APIC_ACCESS_PHYSICAL_ASYNC) {
                vmx_async_access(vlapic_page(v));
                break;
            }
            if (type == APIC_ACCESS_DATA_READ || type == APIC_ACCESS_DATA_WRITE) {
                mmio_fault(v, vlapic_page(v) + (qual & APIC_ACCESS_OFFSET_MASK));
            } else if (event_cut_short(v)) {
                emulated_delivery(v, vlapic_page(v));
            } else {
                mmio_fetch(v, vlapic_page(v));
            }
            break;
        }
        case EXIT_REASON_VIRTUALIZED_EOI: {
            vlapic_eoi_exit(v, (uint8_t)qual);
            break;
        }
        case EXIT_REASON_APIC_WRITE: {
            vlapic_apic_write(v, (uint32_t)(qual & 0xff0));
            break;
        }
        case EXIT_REASON_EPT_VIOLATION: {
            uintptr_t gpa = vmx_read(VMCS_GUEST_PHYS_ADDR);
            if ((qual & EPT_QUAL_ASYNC) != 0) {
                vmx_async_access(gpa);
                break;
            }
            if (event_cut_short(v)) {
                emulated_delivery(v, gpa);
                break;
            }
            // An IRET that started with NMIs blocked unblocked them before the
            // exit: they are blocked again for it to run again (SDM 325462-093
            // Vol. 3C, 30.2.3).
            if ((qual & EPT_QUAL_NMI_UNBLOCKED) != 0) {
                vmx_write(
                    VMCS_GUEST_INTERRUPTIBILITY,
                    vmx_read(VMCS_GUEST_INTERRUPTIBILITY) | INTERRUPTIBILITY_NMI
                );
            }
            if ((qual & EPT_QUAL_FETCH) != 0) {
                mmio_fetch(v, gpa);
            } else {
                mmio_fault(v, gpa);
            }
            break;
        }
        case EXIT_REASON_EPT_MISCONFIG: {
            // Only the hypervisor's own EPT going wrong makes these.
            panic(
                "The EPT entry for %#llx is misconfigured\n",
                (unsigned long long)vmx_read(VMCS_GUEST_PHYS_ADDR)
            );
        }
        default: {
            // Instructions VMX makes exit, such as SEAMCALL and TDCALL, and
            // those of features the guest does not get, exist for it no more
            // than those features.
            static _Atomic(uint64_t) reported[2];
            unsigned int basic = reason & 0x7f;
            uint64_t bit = (uint64_t)1 << (basic % 64);
            uint64_t before = atomic_fetch_or_explicit(
                &reported[basic / 64], bit, memory_order_relaxed
            );
            if ((before & bit) == 0) {
                printf(
                    "Unexpected VM exit, reason %u, qualification %#llx: #UD for the guest\n",
                    reason, (unsigned long long)qual
                );
            }
            vcpu_inject_exception(v, 6, false, 0);
            break;
        }
    }
}

void vmx_run(struct vcpu *v) {
    asm volatile ("vmptrld %[vmcs_pa]" :: [vmcs_pa] "m"(v->vmcs_pa) : "cc", "memory");

    for (;;) {
        atomic_store_explicit(&v->cpu->kicked, false, memory_order_seq_cst);
        vcpu_before_entry(v);
        nvmx_arm_timer(v);
        vmx_write(VMCS_TSC_OFFSET, nvmx_tsc_offset(v));
        cache_flush(v->vmcs_cache);
        int result = vmx_enter(&v->gprs, v->vmx_launched);
        rtc_after_exit(v);
        if (result == VMX_ENTER_KICKED) {
            event_cancel(v);
            continue;
        }
        if (result == VMX_ENTER_FAILED) {
            uint64_t error = vmread(VMCS_VM_INSTR_ERROR);
            if (nvmx_entry_failed(v, (uint32_t)error)) {
                continue;
            }
            printf(
                "VM%s failed, VM-instruction error %llu\n",
                v->vmx_launched ? "RESUME" : "LAUNCH", (unsigned long long)error
            );
            vmx_dump_guest();
            panic("Cannot enter the guest\n");
        }
        cpu_guest_exited();
        cache_exited(v->vmcs_cache);
        // Only a VM entry that loaded the guest state and MSRs launches the
        // VMCS (SDM 325462-093 Vol. 3C, chapter 29).
        if ((vmx_read(VMCS_EXIT_REASON) & EXIT_REASON_ENTRY_FAILURE) == 0) {
            v->vmx_launched = true;
        }
        event_exit(v);
        vmx_handle_exit(v);
    }
}
