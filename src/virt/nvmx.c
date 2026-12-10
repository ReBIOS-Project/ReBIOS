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

#include <stdalign.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <virt/nvmx.h>
#include <core.h>
#include <handoff.h>
#include <hw/lapic.h>
#include <lib/heap.h>
#include <lib/log.h>
#include <lib/spinlock.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/cpu.h>
#include <sys/fixup.h>
#include <sys/mm.h>
#include <sys/smp.h>
#include <sys/x86.h>
#include <virt/cpuid.h>
#include <virt/event.h>
#include <virt/exit.h>
#include <virt/gpt.h>
#include <virt/guest_mem.h>
#include <virt/insn.h>
#include <virt/irq.h>
#include <virt/mmio.h>
#include <virt/pmu.h>
#include <virt/vcpu.h>
#include <virt/virt.h>
#include <virt/vlapic.h>
#include <virt/vmx.h>

// The guest's VMCS regions hold the revision identifier and the VMX-abort
// indicator where the processor's do (SDM 325462-093 Vol. 3C, 27.2), then
// ReBIOS's own: the launch state, and the fields in the order of the table
// below. Software is not to read or write them otherwise.
#define VMCS12_SHADOW ((uint32_t)1 << 31)
#define VMCS12_LAUNCHED 8
#define VMCS12_FIELDS 16
#define VMCS12_SIZE 4096

// VM-instruction error numbers (SDM 325462-093 Vol. 3C, Table 33-1).
#define ERROR_VMCALL_IN_ROOT 1
#define ERROR_VMCLEAR_ADDRESS 2
#define ERROR_VMCLEAR_VMXON 3
#define ERROR_VMLAUNCH_NOT_CLEAR 4
#define ERROR_VMRESUME_NOT_LAUNCHED 5
#define ERROR_ENTRY_CONTROLS 7
#define ERROR_VMPTRLD_ADDRESS 9
#define ERROR_VMPTRLD_VMXON 10
#define ERROR_VMPTRLD_REVISION 11
#define ERROR_UNSUPPORTED_FIELD 12
#define ERROR_ENTRY_HOST_STATE 8
#define ERROR_VMXON_IN_ROOT 15
#define ERROR_ENTRY_MOV_SS 26
#define ERROR_INVALID_OPERAND 28

// Qualifications of entries failing on the guest state (SDM 325462-093 Vol.
// 3C, 29.8): the default, and the VMCS link pointer.
#define QUAL_GUEST_STATE 0
#define QUAL_LINK_POINTER 4

#define MSR_LIST_MAX 512
#define MSR_IA32_SYSENTER_CS 0x174
#define MSR_IA32_SYSENTER_ESP 0x175
#define MSR_IA32_SYSENTER_EIP 0x176
#define MSR_IA32_SMM_MONITOR_CTL 0x9b
#define MSR_FS_BASE 0xc0000100
#define MSR_GS_BASE 0xc0000101

#define VMX_RESULT_FLAGS \
    (RFLAGS_CF | RFLAGS_PF | RFLAGS_AF | RFLAGS_ZF | RFLAGS_SF | RFLAGS_OF)

#define NO_VMCS (~(uint64_t)0)

// Field encodings: access type, index, type, and width (SDM 325462-093 Vol.
// 3C, 27.11.2).
#define FIELD_HIGH ((uint32_t)1)
#define FIELD_INDEX(field) ((field) >> 1 & 0x1ff)
#define FIELD_TYPE(field) ((field) >> 10 & 3)
#define FIELD_WIDTH(field) ((field) >> 13 & 3)
#define FIELD_RESERVED ((uint32_t)0xffff9000)
#define FIELD_TYPE_EXIT_INFO 1
#define FIELD_TYPE_GUEST 2
#define FIELD_WIDTH_16 0
#define FIELD_WIDTH_64 1
#define FIELD_WIDTH_32 2

#define VMCS_CR3_TARGET0 0x6008

// The CET MSR a VMCS switches besides IA32_S_CET, and IA32_S_CET's SUPPRESS
// and TRACKER (SDM 325462-093 Vol. 4, Table 2-2).
#define MSR_IA32_INTERRUPT_SSP_TABLE_ADDR 0x6a8
#define S_CET_SUPPRESS ((uint64_t)1 << 10)
#define S_CET_TRACKER ((uint64_t)1 << 11)

// The protection keys of supervisor pages, and the speculation controls (SDM
// 325462-093 Vol. 4, Table 2-2).
#define MSR_IA32_PKRS 0x6e1
#define MSR_IA32_SPEC_CTRL 0x48
// UINV, the user-interrupt notification vector, in IA32_UINTR_MISC (SDM
// 325462-093 Vol. 4, Table 2-2).
#define MSR_IA32_UINTR_MISC 0x988
#define UINTR_MISC_UINV ((uint64_t)0xff << 32)

// The access-rights bits that are not reserved (SDM 325462-093 Vol. 3C, Table
// 27-2).
#define AR_WRITABLE ((uint64_t)0x1f0ff)

// The fields the guest's VMCSs have: the controls of what it is offered, and
// all of the guest state, host state, and exit information.
static const uint16_t fields[] = {
    0x0000, 0x0002, 0x0004, 0x0006, 0x0008, 0x000a, 0x0800, 0x0802, 0x0804, 0x0806,
    0x0808, 0x080a, 0x080c, 0x080e, 0x0810, 0x0812, 0x0814, 0x0c00, 0x0c02, 0x0c04,
    0x0c06, 0x0c08, 0x0c0a, 0x0c0c, 0x2000, 0x2002, 0x2004, 0x2006, 0x2008,
    0x200a, 0x200e, 0x2010, 0x2012, 0x2014, 0x2016, 0x2018, 0x201a, 0x202c,
    0x2032, 0x201c, 0x201e, 0x2020, 0x2022, 0x2024, 0x2026, 0x2028, 0x202a, 0x2030,
    0x2034, 0x2040, 0x2042, 0x204a, 0x204c, 0x204e, 0x2044, 0x2052, 0x2400, 0x2402,
    0x2404, 0x2406, 0x2800, 0x2802, 0x2804, 0x2806, 0x2808, 0x280a, 0x280c, 0x280e,
    0x2810, 0x2816, 0x2818, 0x281a, 0x281c, 0x281e, 0x2820, 0x2822, 0x2824, 0x2826,
    0x2828, 0x282e, 0x2830, 0x2c00, 0x2c02, 0x2c04, 0x2c06, 0x2c08, 0x2c0a,
    0x2c0c, 0x2c0e, 0x2c10, 0x2c12, 0x2c14, 0x2c16, 0x2c1a, 0x4000, 0x4002,
    0x4004, 0x4006, 0x4008, 0x400a, 0x400c, 0x400e, 0x4010, 0x4012, 0x4014,
    0x4016, 0x4018, 0x401a, 0x401c, 0x401e, 0x4020, 0x4022, 0x4400, 0x4402,
    0x4404, 0x4406, 0x4408, 0x440a, 0x440c, 0x440e, 0x4800, 0x4802, 0x4804,
    0x4806, 0x4808, 0x480a, 0x480c, 0x480e, 0x4810, 0x4812, 0x4814, 0x4816,
    0x4818, 0x481a, 0x481c, 0x481e, 0x4820, 0x4822, 0x4824, 0x4826, 0x4828,
    0x482a, 0x482e, 0x4c00, 0x6000, 0x6002, 0x6004, 0x6006, 0x6008, 0x600a,
    0x600c, 0x600e, 0x6400, 0x6402, 0x6404, 0x6406, 0x6408, 0x640a, 0x6800,
    0x6802, 0x6804, 0x6806, 0x6808, 0x680a, 0x680c, 0x680e, 0x6810, 0x6812,
    0x6814, 0x6816, 0x6818, 0x681a, 0x681c, 0x681e, 0x6820, 0x6822, 0x6824,
    0x6826, 0x6828, 0x682a, 0x682c, 0x6c00, 0x6c02, 0x6c04, 0x6c06, 0x6c08,
    0x6c0a, 0x6c0c, 0x6c0e, 0x6c10, 0x6c12, 0x6c14, 0x6c16, 0x6c18, 0x6c1a,
    0x6c1c, 0x2812, 0x4024
};

#define FIELD_COUNT ARRAY_COUNT(fields)
#define MAX_INDEX 64

_Static_assert(
    VMCS12_FIELDS + FIELD_COUNT * 8 <= VMCS12_SIZE, "The VMCS12's fields run past its region."
);

// By width, type, and index: the slot plus one, or 0 where there is no such
// field.
static uint8_t field_slots[4][4][MAX_INDEX];

// A shadow of one of the guest's EPTs: what it and the hypervisor's EPT make
// of the guest's guest's addresses, filled in as the processor misses them.
struct ept02 {
    uint64_t eptp12;
    uint64_t *root;
};

#define EPT02_ROOTS 4

// An EPT02 leaf that took write access while the guest logs page
// modifications: where it is, what it holds, and where the guest's EPT entry
// that it was made from is, and what that held.
struct pml_watch {
    uint64_t *slot;
    uint64_t leaf;
    const _Atomic(uint64_t) *entry12;
    uint64_t made_from;
};

#define PML_WATCHED 128

// VMCS01's VPID is 1. VPIDs tag translations per logical processor, so every
// vCPU's VMCS02 may share one.
#define VPID02 2

// VMX as the guest gets it.
struct nvmx {
    bool vmxon;
    uint64_t vmxon_ptr;
    uint64_t current;
    // The current VMCS's data, which the processor may keep in itself while it
    // is active (SDM 325462-093 Vol. 3C, 27.11.1): a copy of its region, in
    // cache12, which writes to the region in the guest's memory do not reach,
    // as Linux 7.3.8's KVM keeps cached_vmcs12. What VM entry checks of it
    // then holds for as long as the guest's guest runs. NULL while no VMCS is
    // current.
    uint8_t *vmcs12;
    uint8_t *cache12;
    // The current VMCS's region in the guest's memory, where its data go back
    // as it stops being current.
    uint8_t *region12;
    // Whether the current VMCS is a shadow VMCS, which no entry takes.
    bool current_shadow;
    // VMCS02, which runs the guest's guest, while VMCS01 is the vCPU's, and
    // VMCS01 while VMCS02 is.
    struct vmx_vmcs other;
    bool created;
    bool in_l2;
    // Whether the entry under way is a VMLAUNCH, which only launches the VMCS
    // once it gets past the guest state.
    bool launching;
    // Whether the guest's VMLAUNCH or VMRESUME waits for the entry into
    // VMCS02.
    bool run_pending;
    // The shadow VMCS that serves the guest's VMREADs and VMWRITEs.
    uintptr_t shadow;
    // VMCS02's VM-exit MSR-store list: IA32_TSC, while the guest's own list
    // has it.
    alignas(16) uint64_t tsc_store[2];
    bool tsc_stored;
    // While the guest's guest runs with the VMX-preemption timer: the TSC,
    // shifted by the timer's rate, at which it expires.
    uint64_t timer_deadline;
    // The guest's MSR bitmap with the hypervisor's intercepts added.
    uint8_t *msr_bitmap;
    // The guest's virtual-APIC page and posted-interrupt descriptor for its
    // guest, the APIC-access address VMCS02 has for it, and whether EPT02 maps
    // the page behind the local APICs' pages, which only that address then
    // gives a meaning.
    uint8_t *vapic;
    uint32_t *pid;
    uintptr_t apic_access02;
    bool ept02_apic;
    // While the guest's guest processes posted interrupts, their notification
    // vector, else -1, and whether a notification came for the hypervisor to
    // process.
    _Atomic(int) pi_vector;
    _Atomic(bool) pi_pending;
    // While its guest runs with IPI virtualisation: VMCS02's shadow of the
    // guest's PID-pointer table, and the shadow PID that is VMCS02's
    // posted-interrupt descriptor, else NULL, both under ipiv_lock.
    struct ipiv_table *ipiv_table;
    struct ipiv_slot *ipiv_live;
    // The activity state the guest's guest waits in here, and the vector of
    // the start-up IPI that ends the wait for one, else -1.
    _Atomic(int) inactive;
    _Atomic(int) sipi;
    struct ept02 ept02[EPT02_ROOTS];
    struct ept02 *current02;
    size_t ept02_pages;
    unsigned int ept02_next;
    struct pml_watch pml_watch[PML_WATCHED];
    size_t pml_watched;
    // The shadow of the guest's SPP table for its guest, with the SPPTP it
    // shadows.
    uint64_t *sppt02;
    uint64_t sppt12;
    // The guest's VPID whose translations VPID02 holds.
    uint16_t vpid12;
    // An exit of the guest's guest that what the hypervisor carried out for it
    // raised, for the next entry.
    bool pending;
    uint32_t pending_reason;
    uint32_t pending_info;
    uint32_t pending_error;
    uint64_t pending_qual;
    uintptr_t pending_gpa;
    uintptr_t pending_linear;
};

static void ipiv_leave(struct vcpu *v, struct nvmx *n, bool entered);

bool nvmx_enabled;
// How many vCPUs are in VMX operation.
static _Atomic(size_t) vmxon_count;

// The guest's VMX capability MSRs on a processor: the processor's allowed
// settings where ReBIOS emulates them. Their allowed 0-settings are the
// processor's, so that the guest's controls are the processor's to take. Each
// processor has its own, as a hybrid processor's cores may differ.
struct nvmx_caps {
    // The processor's VMCS revision identifier, which the guest's VMCSs take
    // (SDM 325462-093 Vol. 3D, A.1).
    uint32_t revision;
    uint64_t cap_basic;
    // The secondary VM-exit controls the guest may set.
    uint64_t cap_exit2;
    uint64_t cap_pin, cap_proc, cap_exit, cap_entry;
    uint64_t cap_true_pin, cap_true_proc, cap_true_exit, cap_true_entry;
    uint64_t cap_proc2, cap_proc3, cap_misc;
    uint64_t cap_cr0_fixed0, cap_cr0_fixed1, cap_cr4_fixed0, cap_cr4_fixed1;
    uint64_t cap_vmcs_enum;
    uint64_t cap_ept_vpid;
    uint64_t cap_vmfunc;
    // The CR3-target values the processor has, of the four the guest may get.
    unsigned int cr3_targets;
    // The VMX-preemption timer counts TSC >> timer_rate.
    unsigned int timer_rate;
    // Whether the guest has APX, and its VMCSs the processor's extended
    // instruction information with it (Intel APX 355828-009, 3.1.4.4.1).
    bool apx_info;
    // Whether VMCS shadowing serves the guest, and its bitmaps.
    bool shadowing;
    uint8_t *vmread_bitmap;
    uint8_t *vmwrite_bitmap;
    // What the shadow VMCS holds, and of it what the guest writes there.
    uint16_t shadow_loaded[48];
    size_t shadow_loaded_count;
    uint16_t shadow_stored[48];
    size_t shadow_stored_count;
    // MAXPHYADDR (SDM 325462-093 Vol. 3C, 31.3.1).
    unsigned int phys_width;
    // The largest pages EPT02 maps: 2 MiB, or 1 GiB.
    size_t ept02_level_max;
};

// The processor's own, none at all where the hypervisor uses SVM.
static const struct nvmx_caps *nc(void) {
    static const struct nvmx_caps none;
    const struct nvmx_caps *c = this_cpu()->nvmx;
    return c != NULL ? c : &none;
}

// An APIC-access address nothing maps, for where the guest's maps to nothing.
static uintptr_t access_nowhere;
// The EPT02 tables each vCPU may have, of the heap's part for them.
static unsigned int ept02_budget;

// What the default1 classes of the controls the old capability MSRs report as
// fixed (SDM 325462-093 Vol. 3D, A.2).
#define PIN_DEFAULT1 ((uint32_t)0x00000016)
#define PROC_DEFAULT1 ((uint32_t)0x0401e172)
#define EXIT_DEFAULT1 ((uint32_t)0x00036dff)
#define ENTRY_DEFAULT1 ((uint32_t)0x000011ff)

#define PIN_EMULATED \
    (PIN_EXT_INTR_EXITING | PIN_NMI_EXITING | PIN_VIRTUAL_NMIS | PIN_PREEMPTION_TIMER \
   | PIN_POSTED_INTR | PIN_DEFAULT1)
#define PROC_EMULATED \
    (PROC_INTR_WINDOW_EXITING | PROC_TSC_OFFSETTING | PROC_HLT_EXITING | PROC_INVLPG_EXITING \
   | PROC_MWAIT_EXITING | PROC_RDPMC_EXITING | PROC_RDTSC_EXITING | PROC_CR3_LOAD_EXITING \
   | PROC_CR3_STORE_EXITING | PROC_CR8_LOAD_EXITING | PROC_CR8_STORE_EXITING | PROC_TPR_SHADOW \
   | PROC_NMI_WINDOW_EXITING | PROC_MOV_DR_EXITING | PROC_UNCOND_IO_EXITING | PROC_IO_BITMAPS \
   | PROC_MONITOR_TRAP_FLAG | PROC_MSR_BITMAPS | PROC_MONITOR_EXITING | PROC_PAUSE_EXITING \
   | PROC_SECONDARY_CONTROLS | PROC_TERTIARY_CONTROLS | PROC_DEFAULT1)
#define PROC2_EMULATED \
    (PROC2_VIRT_APIC_ACCESSES | PROC2_EPT | PROC2_DESC_TABLE_EXITING \
   | PROC2_RDTSCP | PROC2_VIRT_X2APIC | PROC2_VPID \
   | PROC2_WBINVD_EXITING | PROC2_UNRESTRICTED_GUEST | PROC2_APIC_REG_VIRT \
   | PROC2_VIRT_INTR_DELIVERY | PROC2_PAUSE_LOOP_EXITING | PROC2_RDRAND_EXITING \
   | PROC2_INVPCID | PROC2_VMFUNC | PROC2_VMCS_SHADOWING \
   | PROC2_RDSEED_EXITING | PROC2_PML | PROC2_XSAVES \
   | PROC2_MBEC | PROC2_TSC_SCALING | PROC2_USER_WAIT_PAUSE \
   | PROC2_BUS_LOCK_DETECTION | PROC2_EPT_VE | PROC2_SPP \
   | PROC2_INSTRUCTION_TIMEOUT)
#define PROC3_EMULATED \
    (PROC3_HLAT | PROC3_EPT_PAGING_WRITE | PROC3_GUEST_PAGING_VERIFY | PROC3_IPI_VIRT \
   | PROC3_MSR_LIST | PROC3_SPEC_CTRL_VIRT | PROC3_APIC_TIMER_VIRT)
// HLATP's reserved bits besides those past the physical-address width (SDM
// 325462-093 Vol. 3C, 29.2.1.1).
#define HLATP_RESERVED ((uint64_t)0xfe7)
#define EXIT_EMULATED \
    (EXIT_SAVE_DEBUG_CONTROLS | EXIT_HOST_ADDR_SPACE_SIZE | EXIT_ACK_INTR_ON_EXIT \
   | EXIT_SAVE_PAT | EXIT_LOAD_PAT | EXIT_SAVE_EFER \
   | EXIT_LOAD_EFER | EXIT_SAVE_PREEMPTION_TIMER | EXIT_LOAD_PERF_GLOBAL_CTRL \
   | EXIT_SAVE_PERF_GLOBAL_CTRL | EXIT_CLEAR_LBR_CTL | EXIT_CLEAR_UINV \
   | EXIT_LOAD_CET_STATE | EXIT_LOAD_PKRS | EXIT_ACTIVATE_SECONDARY \
   | EXIT_CLEAR_BNDCFGS | EXIT_DEFAULT1)
#define ENTRY_EMULATED \
    (ENTRY_LOAD_DEBUG_CONTROLS | ENTRY_IA32E_MODE_GUEST | ENTRY_LOAD_PAT | ENTRY_LOAD_EFER \
   | ENTRY_LOAD_PERF_GLOBAL_CTRL | ENTRY_LOAD_UINV | ENTRY_LOAD_CET_STATE | ENTRY_LOAD_LBR_CTL \
   | ENTRY_LOAD_PKRS | ENTRY_LOAD_FRED | ENTRY_LOAD_SPEC_CTRL | ENTRY_LOAD_BNDCFGS \
   | ENTRY_DEFAULT1)

// IA32_VMX_BASIC (SDM 325462-093 Vol. 3D, A.1): the processor's VMCS revision
// identifier, the size of ReBIOS's VMCSs, write-back memory, the information
// of INS and OUTS exits, the TRUE capability MSRs, whether exceptions can be
// injected without their error codes, and the nested-exception support that
// comes with FRED.
#define BASIC_REVISION ((uint64_t)0x7fffffff)
#define BASIC_SIZE_SHIFT 32
#define BASIC_MEMTYPE_WB ((uint64_t)6 << 50)
#define BASIC_INS_OUTS ((uint64_t)1 << 54)
#define BASIC_TRUE_CONTROLS ((uint64_t)1 << 55)
#define BASIC_NO_ERROR_CODE ((uint64_t)1 << 56)
#define BASIC_NESTED_EXCEPTION ((uint64_t)1 << 58)

// IA32_VMX_MISC (SDM 325462-093 Vol. 3D, A.6): the VMX-preemption timer's
// rate, exits store EFER.LMA in the IA-32e mode guest control, the HLT
// activity state, the CR3-target values, and VMWRITE writes the exit
// information too.
#define MISC_TIMER_RATE ((uint64_t)0x1f)
#define MISC_STORE_LMA ((uint64_t)1 << 5)
#define MISC_ACTIVITY_HLT ((uint64_t)1 << 6)
#define MISC_ACTIVITY_SHUTDOWN ((uint64_t)1 << 7)
#define MISC_ACTIVITY_WAIT_SIPI ((uint64_t)1 << 8)
#define MISC_PT ((uint64_t)1 << 14)
#define MISC_CR3_TARGETS_SHIFT 16
#define MISC_CR3_TARGETS_MASK ((uint64_t)0x1ff)
#define MISC_VMWRITE_ANY ((uint64_t)1 << 29)
#define MISC_ZERO_LENGTH_INJECTION ((uint64_t)1 << 30)

// VM function 0 (SDM 325462-093 Vol. 3C, 28.5.7.3) and its EPTP list's size.
#define VMFUNC_EPTP_SWITCHING ((uint64_t)1 << 0)
#define EPTP_LIST_ENTRIES 512

#define CPUID_7_1_EAX_LAM ((uint32_t)1 << 26)

// What the guest is offered of IA32_VMX_EPT_VPID_CAP, with the HLAT prefix
// size where it is offered HLAT.
#define CAP_EPT_OFFERED \
    (EPT_CAP_EXEC_ONLY | EPT_CAP_WALK_4 | EPT_CAP_WALK_5 | EPT_CAP_UC | EPT_CAP_WB \
   | EPT_CAP_2M | EPT_CAP_1G | EPT_CAP_INVEPT | EPT_CAP_AD | EPT_CAP_ADVANCED_INFO \
   | EPT_CAP_SHADOW_STACK | EPT_CAP_INVEPT_SINGLE | EPT_CAP_INVEPT_ALL)
#define CAP_VPID_OFFERED \
    (VPID_CAP_INVVPID | VPID_CAP_INVVPID_ADDRESS | VPID_CAP_INVVPID_SINGLE | VPID_CAP_INVVPID_ALL \
   | VPID_CAP_INVVPID_GLOBALS)

static int field_slot(uint32_t field);

static void shadowing_init(struct nvmx_caps *c, uint64_t misc);
static void shadow_load(struct vcpu *v, struct nvmx *n, bool all);
static void shadow_store(struct vcpu *v, struct nvmx *n);
static void shadow_unload(void);
static void shadow_update(struct vcpu *v, struct nvmx *n, uint32_t field);

// A capability MSR: allowed 0-settings low, allowed 1-settings high.
static uint64_t capability(uint64_t hardware, uint32_t emulated, uint32_t required) {
    uint32_t allowed1 = (uint32_t)(hardware >> 32) & emulated;
    uint32_t allowed0 = ((uint32_t)hardware | required) & allowed1;
    return (uint64_t)allowed1 << 32 | allowed0;
}

void nvmx_init(void) {
    if (!virt_vmx) {
        return;
    }
    nvmx_enabled = true;

    for (size_t i = 0; i < FIELD_COUNT; i++) {
        uint32_t field = fields[i];
        field_slots[FIELD_WIDTH(field)][FIELD_TYPE(field)][FIELD_INDEX(field)] = (uint8_t)(i + 1);
    }
    ept02_budget = core_handoff->nested_heap_size / PAGE_SIZE / smp_cpu_count();
    nvmx_cpu_init(this_cpu());

    for (size_t msr = MSR_IA32_VMX_BASIC; msr <= MSR_IA32_VMX_EXIT_CTLS2; msr++) {
        virt_intercept_msr(msr, true, true);
    }
    printf("Nested VMX for the guest\n");
}

void nvmx_cpu_init(struct cpu *cpu) {
    if (!nvmx_enabled) {
        return;
    }
    struct nvmx_caps *c = kmalloc(sizeof(struct nvmx_caps));
    *c = (struct nvmx_caps){ 0 };
    // field_slot() below reads the processor's own.
    cpu->nvmx = c;
    c->apx_info = (cpuid_xcr0_allowed() & XCR0_APX) != 0;

    uint64_t basic = vmx_capability(MSR_IA32_VMX_BASIC);
    c->revision = (uint32_t)(basic & BASIC_REVISION);
    c->cap_basic = c->revision | (uint64_t)VMCS12_SIZE << BASIC_SIZE_SHIFT | BASIC_MEMTYPE_WB
                 | BASIC_INS_OUTS | BASIC_TRUE_CONTROLS | (basic & BASIC_NO_ERROR_CODE);
    if (vmx_fred_switched()) {
        c->cap_basic |= basic & BASIC_NESTED_EXCEPTION;
    }

    c->cap_true_pin = capability(vmx_capability(MSR_IA32_VMX_TRUE_PINBASED_CTLS), PIN_EMULATED, 0);
    c->cap_true_proc = capability(
        vmx_capability(MSR_IA32_VMX_TRUE_PROCBASED_CTLS), PROC_EMULATED, 0
    );
    // The tertiary controls' capability MSR has allowed 1-settings alone (SDM
    // 325462-093 Vol. 3D, A.3.4).
    c->cap_proc3 = vmx_capability(MSR_IA32_VMX_PROCBASED_CTLS3) & PROC3_EMULATED;
    if (c->cap_proc3 == 0) {
        c->cap_true_proc &= ~((uint64_t)PROC_TERTIARY_CONTROLS << 32);
    }
    c->cap_true_exit = capability(vmx_capability(MSR_IA32_VMX_TRUE_EXIT_CTLS), EXIT_EMULATED, 0);
    c->cap_true_entry = capability(
        vmx_capability(MSR_IA32_VMX_TRUE_ENTRY_CTLS), ENTRY_EMULATED, 0
    );
    // The CET state the guest's VMCSs load is the guest's own in VMCS01
    // (vmx.c).
    if (!vmx_cet_switched()) {
        c->cap_true_exit &= ~((uint64_t)EXIT_LOAD_CET_STATE << 32);
        c->cap_true_entry &= ~((uint64_t)ENTRY_LOAD_CET_STATE << 32);
    }
    // IA32_PKRS is the guest's own in the processor, which VMCS02 loads for
    // the guest's guests.
    if (!vmx_pkrs_switched()) {
        c->cap_true_exit &= ~((uint64_t)EXIT_LOAD_PKRS << 32);
        c->cap_true_entry &= ~((uint64_t)ENTRY_LOAD_PKRS << 32);
    }
    // Likewise IA32_BNDCFGS, where the guest gets MPX.
    if (!vmx_mpx_passthrough()) {
        c->cap_true_exit &= ~((uint64_t)EXIT_CLEAR_BNDCFGS << 32);
        c->cap_true_entry &= ~((uint64_t)ENTRY_LOAD_BNDCFGS << 32);
    }
    // Likewise IA32_LBR_CTL.
    if (!vmx_lbr_switched()) {
        c->cap_true_exit &= ~((uint64_t)EXIT_CLEAR_LBR_CTL << 32);
        c->cap_true_entry &= ~((uint64_t)ENTRY_LOAD_LBR_CTL << 32);
    }
    // Likewise UINV.
    if (!vmx_uinv_switched()) {
        c->cap_true_exit &= ~((uint64_t)EXIT_CLEAR_UINV << 32);
        c->cap_true_entry &= ~((uint64_t)ENTRY_LOAD_UINV << 32);
    }
    // FRED's state is the guest's own in the processor, which VMCS02 loads and
    // saves for the guest's guests.
    if (vmx_fred_switched()) {
        c->cap_exit2 = vmx_exit2_capability() & (EXIT2_SAVE_FRED | EXIT2_LOAD_FRED);
    } else {
        c->cap_true_entry &= ~((uint64_t)ENTRY_LOAD_FRED << 32);
    }
    // Likewise IA32_SPEC_CTRL.
    if (vmx_spec_ctrl_switched()) {
        c->cap_exit2 |= EXIT2_LOAD_SPEC_CTRL;
    } else {
        c->cap_true_entry &= ~((uint64_t)ENTRY_LOAD_SPEC_CTRL << 32);
    }
    // VMCS02 marks the exits that leave its guest's shadow stacks prematurely
    // busy, where the guest has CET.
    if ((cpuid_cr4_allowed() & CR4_CET) != 0) {
        c->cap_exit2 |= vmx_exit2_capability() & EXIT2_PREMATURELY_BUSY_SS;
    }
    if (c->cap_exit2 == 0) {
        c->cap_true_exit &= ~((uint64_t)EXIT_ACTIVATE_SECONDARY << 32);
    }
    // Likewise IA32_PERF_GLOBAL_CTRL.
    if (!vmx_perf_global_switched()) {
        uint32_t exit = EXIT_LOAD_PERF_GLOBAL_CTRL | EXIT_SAVE_PERF_GLOBAL_CTRL;
        c->cap_true_exit &= ~((uint64_t)exit << 32);
        c->cap_true_entry &= ~((uint64_t)ENTRY_LOAD_PERF_GLOBAL_CTRL << 32);
    }
    c->cap_pin = capability(c->cap_true_pin, PIN_EMULATED, PIN_DEFAULT1);
    c->cap_proc = capability(c->cap_true_proc, PROC_EMULATED, PROC_DEFAULT1);
    c->cap_exit = capability(c->cap_true_exit, EXIT_EMULATED, EXIT_DEFAULT1);
    c->cap_entry = capability(c->cap_true_entry, ENTRY_EMULATED, ENTRY_DEFAULT1);
    c->cap_proc2 = capability(vmx_capability(MSR_IA32_VMX_PROCBASED_CTLS2), PROC2_EMULATED, 0);
    uint64_t ept_vpid = vmx_capability(MSR_IA32_VMX_EPT_VPID_CAP);
    c->cap_ept_vpid = ept_vpid & CAP_EPT_OFFERED;
    if ((c->cap_proc3 & PROC3_HLAT) != 0) {
        c->cap_ept_vpid |= ept_vpid & EPT_CAP_HLAT_PREFIX;
    }
    // VMCS02 needs a VPID of its own for the guest's.
    if (vmx_vpid_usable()) {
        c->cap_ept_vpid |= ept_vpid & CAP_VPID_OFFERED;
    } else {
        c->cap_proc2 &= ~((uint64_t)PROC2_VPID << 32);
    }
    // Only the processor's advanced information tells EPT02's fetches and
    // shadow-stack accesses at user-mode linear addresses from others.
    if ((ept_vpid & EPT_CAP_ADVANCED_INFO) == 0) {
        c->cap_proc2 &= ~((uint64_t)PROC2_MBEC << 32);
        c->cap_ept_vpid &= ~EPT_CAP_SHADOW_STACK;
    }
    // EPTP switching is the hypervisor's to carry out, on EPT02.
    if ((c->cap_proc2 >> 32 & PROC2_EPT) != 0) {
        c->cap_vmfunc = VMFUNC_EPTP_SWITCHING;
    }
    c->phys_width = cpuid(0x80000008, 0).eax & 0xff;
    if ((c->cap_proc2 >> 32 & PROC2_VIRT_APIC_ACCESSES) != 0 && access_nowhere == 0) {
        access_nowhere = (uintptr_t)page_alloc(1);
    }
    c->ept02_level_max = (ept_vpid & EPT_CAP_1G) != 0 ? 2 : 1;

    uint64_t misc = vmx_capability(MSR_IA32_VMX_MISC);
    c->cr3_targets = (unsigned int)(misc >> MISC_CR3_TARGETS_SHIFT & MISC_CR3_TARGETS_MASK);
    if (c->cr3_targets > 4) {
        c->cr3_targets = 4;
    }
    c->timer_rate = (unsigned int)(misc & MISC_TIMER_RATE);
    c->cap_misc = c->timer_rate | MISC_STORE_LMA
                | MISC_ACTIVITY_HLT | MISC_ACTIVITY_SHUTDOWN
                | MISC_ACTIVITY_WAIT_SIPI | (uint64_t)c->cr3_targets << MISC_CR3_TARGETS_SHIFT
                | MISC_VMWRITE_ANY | (misc & MISC_ZERO_LENGTH_INJECTION);
    // Its own Intel PT keeps working in VMX operation, paused while its guests
    // run.
    if (vmx_pt_passthrough()) {
        c->cap_misc |= MISC_PT;
    }

    c->cap_cr0_fixed0 = vmx_capability(MSR_IA32_VMX_CR0_FIXED0);
    c->cap_cr0_fixed1 = vmx_capability(MSR_IA32_VMX_CR0_FIXED1);
    c->cap_cr4_fixed0 = vmx_capability(MSR_IA32_VMX_CR4_FIXED0);
    // Only the CR4 bits of features the guest gets may be 1 in VMX operation.
    c->cap_cr4_fixed1 = vmx_capability(MSR_IA32_VMX_CR4_FIXED1) & (cpuid_cr4_allowed() | CR4_VMXE);

    shadowing_init(c, misc);

    uint32_t max_index = 0;
    for (size_t i = 0; i < FIELD_COUNT; i++) {
        if (field_slot(fields[i]) >= 0 && FIELD_INDEX(fields[i]) > max_index) {
            max_index = FIELD_INDEX(fields[i]);
        }
    }
    c->cap_vmcs_enum = max_index << 1;
}

static void ept02_drop_all(struct nvmx *n);

void nvmx_vcpu_init(struct vcpu *v) {
    if (!nvmx_enabled) {
        return;
    }
    struct nvmx *n = kmalloc(sizeof(struct nvmx));
    *n = (struct nvmx){ .current = NO_VMCS, .cache12 = kmalloc(VMCS12_SIZE) };
    if (nc()->shadowing) {
        n->shadow = vmx_shadow_vmcs_create();
    }
    v->nvmx = n;
    nvmx_vcpu_power_on(v);
}

void nvmx_vcpu_power_on(struct vcpu *v) {
    const struct nvmx_caps *caps = nc();
    struct nvmx *n = v->nvmx;
    if (n == NULL) {
        return;
    }
    ept02_drop_all(n);
    ipiv_leave(NULL, n, false);
    *n = (struct nvmx){
        .current = NO_VMCS, .cache12 = n->cache12, .pi_vector = -1, .sipi = -1,
        .shadow = n->shadow, .msr_bitmap = n->msr_bitmap, .other = n->other,
        .created = n->created
    };
    if (n->created) {
        vmx_vmcs_reset(v, &n->other);
    }
    if (caps->shadowing) {
        vmx_write(VMCS_VMREAD_BITMAP, (uint64_t)(uintptr_t)caps->vmread_bitmap);
        vmx_write(VMCS_VMWRITE_BITMAP, (uint64_t)(uintptr_t)caps->vmwrite_bitmap);
    }
}

void nvmx_vcpu_leave(struct vcpu *v) {
    struct nvmx *n = v->nvmx;
    if (n != NULL && n->in_l2) {
        vmx_vmcs_swap_lost(v, &n->other);
        n->in_l2 = false;
    }
}

// Fields that exist only where the guest is offered what they are for (SDM
// 325462-093 Vol. 3D, Appendix B).
static bool field_offered(uint32_t field) {
    const struct nvmx_caps *caps = nc();
    uint32_t pin = (uint32_t)(caps->cap_true_pin >> 32);
    uint32_t proc = (uint32_t)(caps->cap_true_proc >> 32);
    uint32_t proc2 = (uint32_t)(caps->cap_proc2 >> 32);
    switch (field) {
        case VMCS_PREEMPTION_TIMER: {
            return (pin & PIN_PREEMPTION_TIMER) != 0;
        }
        case VMCS_POSTED_INTR_NV:
        case VMCS_POSTED_INTR_DESC: {
            return (pin & PIN_POSTED_INTR) != 0;
        }
        case VMCS_VIRTUAL_APIC_ADDR:
        case VMCS_TPR_THRESHOLD: {
            return (proc & PROC_TPR_SHADOW) != 0;
        }
        case VMCS_APIC_ACCESS_ADDR: {
            return (proc2 & PROC2_VIRT_APIC_ACCESSES) != 0;
        }
        case VMCS_TERTIARY_CONTROLS: {
            return (proc & PROC_TERTIARY_CONTROLS) != 0;
        }
        case VMCS_MSR_DATA: {
            return (caps->cap_proc3 & PROC3_MSR_LIST) != 0;
        }
        case VMCS_SPEC_CTRL_MASK:
        case VMCS_SPEC_CTRL_SHADOW: {
            return (caps->cap_proc3 & PROC3_SPEC_CTRL_VIRT) != 0;
        }
        case VMCS_VIRTUAL_TIMER_VECTOR:
        case VMCS_GUEST_DEADLINE_SHADOW:
        case VMCS_GUEST_DEADLINE: {
            return (caps->cap_proc3 & PROC3_APIC_TIMER_VIRT) != 0;
        }
        case VMCS_HLATP:
        case VMCS_HLAT_PREFIX_SIZE: {
            return (caps->cap_proc3 & PROC3_HLAT) != 0;
        }
        case VMCS_PID_POINTER_TABLE:
        case VMCS_LAST_PID_POINTER_INDEX: {
            return (caps->cap_proc3 & PROC3_IPI_VIRT) != 0;
        }
        case VMCS_GUEST_SPEC_CTRL: {
            return ((uint32_t)(caps->cap_true_entry >> 32) & ENTRY_LOAD_SPEC_CTRL) != 0;
        }
        case VMCS_HOST_SPEC_CTRL: {
            return (caps->cap_exit2 & EXIT2_LOAD_SPEC_CTRL) != 0;
        }
        case VMCS_PML_ADDRESS:
        case VMCS_GUEST_PML_INDEX: {
            return (proc2 & PROC2_PML) != 0;
        }
        case VMCS_XSS_EXIT_BITMAP: {
            return (proc2 & PROC2_XSAVES) != 0;
        }
        case VMCS_INSTRUCTION_TIMEOUT: {
            return (proc2 & PROC2_INSTRUCTION_TIMEOUT) != 0;
        }
        case VMCS_VMFUNC_CONTROLS: {
            return (proc2 & PROC2_VMFUNC) != 0;
        }
        case VMCS_VMREAD_BITMAP:
        case VMCS_VMWRITE_BITMAP: {
            return (proc2 & PROC2_VMCS_SHADOWING) != 0;
        }
        case VMCS_EPTP_LIST: {
            return (proc2 & PROC2_VMFUNC) != 0 && (caps->cap_vmfunc & VMFUNC_EPTP_SWITCHING) != 0;
        }
        case VMCS_TSC_MULTIPLIER: {
            return (proc2 & PROC2_TSC_SCALING) != 0;
        }
        case VMCS_EPTP_INDEX:
        case VMCS_VE_INFO_ADDR: {
            return (proc2 & PROC2_EPT_VE) != 0;
        }
        case VMCS_SPPTP: {
            return (proc2 & PROC2_SPP) != 0;
        }
        case VMCS_EXIT_EXT_INSTR_INFO: {
            return caps->apx_info;
        }
        case VMCS_PLE_GAP:
        case VMCS_PLE_WINDOW: {
            return (proc2 & PROC2_PAUSE_LOOP_EXITING) != 0;
        }
        case VMCS_GUEST_INTR_STATUS:
        case VMCS_EOI_EXIT0:
        case VMCS_EOI_EXIT1:
        case VMCS_EOI_EXIT2:
        case VMCS_EOI_EXIT3: {
            return (proc2 & PROC2_VIRT_INTR_DELIVERY) != 0;
        }
        case VMCS_GUEST_S_CET:
        case VMCS_GUEST_SSP:
        case VMCS_GUEST_INTR_SSP_TABLE: {
            return ((uint32_t)(caps->cap_true_entry >> 32) & ENTRY_LOAD_CET_STATE) != 0;
        }
        case VMCS_HOST_S_CET:
        case VMCS_HOST_SSP:
        case VMCS_HOST_INTR_SSP_TABLE: {
            return ((uint32_t)(caps->cap_true_exit >> 32) & EXIT_LOAD_CET_STATE) != 0;
        }
        // SDM 325462-093 Vol. 3D, Table B-2.
        case VMCS_GUEST_UINV: {
            return ((uint32_t)(caps->cap_true_entry >> 32) & ENTRY_LOAD_UINV) != 0
                || ((uint32_t)(caps->cap_true_exit >> 32) & EXIT_CLEAR_UINV) != 0;
        }
        case VMCS_GUEST_LBR_CTL: {
            return ((uint32_t)(caps->cap_true_entry >> 32) & ENTRY_LOAD_LBR_CTL) != 0
                || ((uint32_t)(caps->cap_true_exit >> 32) & EXIT_CLEAR_LBR_CTL) != 0;
        }
        case VMCS_GUEST_PKRS: {
            return ((uint32_t)(caps->cap_true_entry >> 32) & ENTRY_LOAD_PKRS) != 0;
        }
        case VMCS_GUEST_BNDCFGS: {
            return ((uint32_t)(caps->cap_true_entry >> 32) & ENTRY_LOAD_BNDCFGS) != 0
                || ((uint32_t)(caps->cap_true_exit >> 32) & EXIT_CLEAR_BNDCFGS) != 0;
        }
        case VMCS_HOST_PKRS: {
            return ((uint32_t)(caps->cap_true_exit >> 32) & EXIT_LOAD_PKRS) != 0;
        }
        case VMCS_EXIT_CONTROLS2: {
            return ((uint32_t)(caps->cap_true_exit >> 32) & EXIT_ACTIVATE_SECONDARY) != 0;
        }
        case VMCS_INJECTED_EVENT_DATA:
        case VMCS_ORIGINAL_EVENT_DATA: {
            return vmx_fred_switched();
        }
        case VMCS_GUEST_PERF_GLOBAL_CTRL: {
            return ((uint32_t)(caps->cap_true_entry >> 32) & ENTRY_LOAD_PERF_GLOBAL_CTRL) != 0
                || ((uint32_t)(caps->cap_true_exit >> 32) & EXIT_SAVE_PERF_GLOBAL_CTRL) != 0;
        }
        case VMCS_HOST_PERF_GLOBAL_CTRL: {
            return ((uint32_t)(caps->cap_true_exit >> 32) & EXIT_LOAD_PERF_GLOBAL_CTRL) != 0;
        }
        default: {
            uint32_t guest = (field - VMCS_GUEST_FRED) / 2;
            uint32_t host = (field - VMCS_HOST_FRED) / 2;
            if (field % 2 == 0 && guest < VMCS_FRED_FIELDS) {
                return ((uint32_t)(caps->cap_true_entry >> 32) & ENTRY_LOAD_FRED) != 0
                    || (caps->cap_exit2 & EXIT2_SAVE_FRED) != 0;
            }
            if (field % 2 == 0 && host < VMCS_FRED_FIELDS) {
                return (caps->cap_exit2 & EXIT2_LOAD_FRED) != 0;
            }
            return true;
        }
    }
}

static int field_slot(uint32_t field) {
    if ((field & FIELD_RESERVED) != 0) {
        return -1;
    }
    if ((field & FIELD_HIGH) != 0 && FIELD_WIDTH(field) != FIELD_WIDTH_64) {
        return -1;
    }
    if (FIELD_INDEX(field) >= MAX_INDEX) {
        return -1;
    }
    if (field >= VMCS_CR3_TARGET0 && field < VMCS_CR3_TARGET0 + 8
     && (field - VMCS_CR3_TARGET0) / 2 >= nc()->cr3_targets) {
        return -1;
    }
    if (!field_offered(field & ~FIELD_HIGH)) {
        return -1;
    }
    return field_slots[FIELD_WIDTH(field)][FIELD_TYPE(field)][FIELD_INDEX(field)] - 1;
}

static uint64_t *field_in(uint8_t *vmcs, int slot) {
    return (uint64_t *)(vmcs + VMCS12_FIELDS + (size_t)slot * 8);
}

static uint64_t *field_at(const struct nvmx *n, int slot) {
    return field_in(n->vmcs12, slot);
}

static bool long_mode_64(struct vcpu *v) {
    struct vcpu_segment cs;
    vcpu_get_seg(v, VCPU_SEG_CS, &cs);
    return (vcpu_efer(v) & EFER_LMA) != 0 && (cs.attrib & VCPU_SEG_L) != 0;
}

// Instruction information, as APX's extended field has it, with 5-bit register
// numbers (Intel APX 355828-009, Table 3.11).
#define INFO_SCALE(info) ((info) & 3)
#define INFO_ADDRESS_SIZE(info) ((info) >> 2 & 3)
#define INFO_REGISTER ((uint64_t)1 << 4)
#define INFO_SEGMENT(info) ((info) >> 7 & 7)
#define INFO_NO_INDEX ((uint64_t)1 << 10)
#define INFO_NO_BASE ((uint64_t)1 << 11)
#define INFO_REG1(info) ((info) >> 16 & 31)
#define INFO_INDEX(info) ((info) >> 24 & 31)
#define INFO_BASE(info) ((info) >> 32 & 31)
#define INFO_REG2(info) ((info) >> 40 & 31)

// The instruction information of the exit at hand: the processor's extended
// field where it has APX, which a hypervisor giving its guest APX reads, else
// the field it extends (SDM 325462-093 Vol. 3C, Tables 30-14 and 30-15) laid
// out alike (Intel APX 355828-009, 3.1.4.4.1).
static uint64_t exit_instr_info(void) {
    if (nc()->apx_info) {
        return vmx_read(VMCS_EXIT_EXT_INSTR_INFO);
    }
    uint64_t info = vmx_read(VMCS_EXIT_INSTR_INFO);
    return (info & 3) | (info >> 7 & 3) << 2 | (info >> 10 & 1) << 4
         | (info >> 15 & 7) << 7 | (info >> 22 & 1) << 10 | (info >> 27 & 1) << 11
         | (info >> 3 & 15) << 16 | (info >> 18 & 15) << 24 | (info >> 23 & 15) << 32
         | (info >> 28 & 15) << 40;
}

// The linear address of a VMX instruction's memory operand, which it reads or
// writes, or false with the fault raised.
static bool operand_address(
    struct vcpu *v,
    uint64_t info,
    size_t size,
    bool write,
    uint64_t *linear
) {
    uintptr_t address = vmx_read(VMCS_EXIT_QUALIFICATION);
    if ((info & INFO_NO_BASE) == 0) {
        address += vcpu_gpr(v, INFO_BASE(info));
    }
    if ((info & INFO_NO_INDEX) == 0) {
        address += vcpu_gpr(v, INFO_INDEX(info)) << INFO_SCALE(info);
    }
    switch (INFO_ADDRESS_SIZE(info)) {
        case 0: {
            address &= 0xffff;
            break;
        }
        case 1: {
            address &= 0xffffffff;
            break;
        }
        default: {
            break;
        }
    }
    return insn_segment_linear(v, (int)INFO_SEGMENT(info), address, size, write, linear);
}

static bool read_operand64(struct vcpu *v, uint64_t info, uint64_t *value) {
    uintptr_t linear;
    return operand_address(v, info, 8, false, &linear) && mmio_read_linear(v, linear, value, 8);
}

// VMsucceed, VMfailInvalid, and VMfailValid (SDM 325462-093 Vol. 3C, 33.2).
static void result(struct vcpu *v, uint64_t flags) {
    vcpu_set_rflags(v, (vcpu_rflags(v) & ~(uint64_t)VMX_RESULT_FLAGS) | flags);
    vcpu_skip_instruction(v);
}

static void succeed(struct vcpu *v) {
    result(v, 0);
}

static void fail(struct vcpu *v, uint32_t error) {
    struct nvmx *n = v->nvmx;
    if (n->vmcs12 == NULL) {
        result(v, RFLAGS_CF);
        return;
    }
    *field_at(n, field_slot(VMCS_VM_INSTR_ERROR)) = error;
    result(v, RFLAGS_ZF);
}

static void fail_invalid(struct vcpu *v) {
    result(v, RFLAGS_CF);
}

bool nvmx_vmcall(struct vcpu *v) {
    struct nvmx *n = v->nvmx;
    if (n == NULL || !n->vmxon) {
        return false;
    }
    struct vcpu_segment cs;
    vcpu_get_seg(v, VCPU_SEG_CS, &cs);
    bool compatibility = (vcpu_efer(v) & EFER_LMA) != 0 && (cs.attrib & VCPU_SEG_L) == 0;
    if ((vcpu_rflags(v) & RFLAGS_VM) != 0 || compatibility) {
        vcpu_inject_exception(v, 6, false, 0);
    } else if (vcpu_cpl(v) > 0) {
        vcpu_inject_exception(v, 13, true, 0);
    } else {
        // Without the dual-monitor treatment of SMIs and SMM, which the guest
        // is not offered.
        fail(v, ERROR_VMCALL_IN_ROOT);
    }
    return true;
}

// The physical addresses a VMX instruction takes, 4 KiB-aligned within the
// processor's physical-address width.
static bool valid_address(uintptr_t addr) {
    return (addr & 0xfff) == 0 && (addr >> nc()->phys_width) == 0;
}

// The VMCS at addr, whose region is at region, made current: its data copied
// to cache12.
static void current_load(struct nvmx *n, uint64_t addr, uint8_t *region) {
    memcpy(n->cache12, region, VMCS12_SIZE);
    n->current = addr;
    n->region12 = region;
    n->vmcs12 = n->cache12;
}

// The current VMCS no longer current, its data back in its region, where there
// is one.
static void current_release(struct nvmx *n) {
    if (n->vmcs12 != NULL) {
        memcpy(n->region12, n->vmcs12, VMCS12_SIZE);
    }
    n->current = NO_VMCS;
    n->region12 = NULL;
    n->vmcs12 = NULL;
}

static void vmxon(struct vcpu *v, struct nvmx *n, uint64_t info) {
    const struct nvmx_caps *caps = nc();
    if (n->vmxon) {
        fail(v, ERROR_VMXON_IN_ROOT);
        return;
    }
    uint64_t cr0 = vcpu_cr0(v);
    uint64_t cr4 = vcpu_cr4(v);
    if ((cr0 & caps->cap_cr0_fixed0) != caps->cap_cr0_fixed0
     || (cr0 & ~caps->cap_cr0_fixed1) != 0
     || (cr4 & caps->cap_cr4_fixed0) != caps->cap_cr4_fixed0
     || (cr4 & ~caps->cap_cr4_fixed1) != 0) {
        vcpu_inject_exception(v, 13, true, 0);
        return;
    }
    uintptr_t addr;
    if (!read_operand64(v, info, &addr)) {
        return;
    }
    uint8_t *region = valid_address(addr) ? guest_mem_page(addr) : NULL;
    if (region == NULL || *(volatile uint32_t *)region != caps->revision) {
        fail_invalid(v);
        return;
    }
    n->vmxon = true;
    atomic_fetch_add_explicit(&vmxon_count, 1, memory_order_release);
    n->vmxon_ptr = addr;
    n->current = NO_VMCS;
    n->region12 = NULL;
    n->vmcs12 = NULL;
    // Outside VMX operation, the guest's VMREAD and VMWRITE are to fault.
    if (caps->shadowing) {
        vmx_write(VMCS_PROC_CONTROLS2, vmx_read(VMCS_PROC_CONTROLS2) | PROC2_VMCS_SHADOWING);
    }
    succeed(v);
}

static void vmxoff(struct vcpu *v, struct nvmx *n) {
    shadow_store(v, n);
    shadow_unload();
    if (nc()->shadowing) {
        vmx_write(
            VMCS_PROC_CONTROLS2, vmx_read(VMCS_PROC_CONTROLS2) & ~(uint64_t)PROC2_VMCS_SHADOWING
        );
    }
    n->vmxon = false;
    atomic_fetch_sub_explicit(&vmxon_count, 1, memory_order_release);
    current_release(n);
    ept02_drop_all(n);
    vmx_invept_all();
    succeed(v);
}

static void vmclear(struct vcpu *v, struct nvmx *n, uint64_t info) {
    uintptr_t addr;
    if (!read_operand64(v, info, &addr)) {
        return;
    }
    uint8_t *region = valid_address(addr) ? guest_mem_page(addr) : NULL;
    if (region == NULL) {
        fail(v, ERROR_VMCLEAR_ADDRESS);
        return;
    }
    if (addr == n->vmxon_ptr) {
        fail(v, ERROR_VMCLEAR_VMXON);
        return;
    }
    if (addr == n->current) {
        shadow_store(v, n);
        shadow_unload();
        *(uint32_t *)(n->vmcs12 + VMCS12_LAUNCHED) = 0;
        current_release(n);
    } else {
        *(volatile uint32_t *)(region + VMCS12_LAUNCHED) = 0;
    }
    succeed(v);
}

static void vmptrld(struct vcpu *v, struct nvmx *n, uint64_t info) {
    uintptr_t addr;
    if (!read_operand64(v, info, &addr)) {
        return;
    }
    uint8_t *region = valid_address(addr) ? guest_mem_page(addr) : NULL;
    if (region == NULL) {
        fail(v, ERROR_VMPTRLD_ADDRESS);
        return;
    }
    if (addr == n->vmxon_ptr) {
        fail(v, ERROR_VMPTRLD_VMXON);
        return;
    }
    // Shadow VMCSs need VMCS shadowing (SDM 325462-093 Vol. 3C, 27.2).
    uint32_t revision = *(volatile uint32_t *)region;
    bool shadow = (revision & VMCS12_SHADOW) != 0;
    if ((revision & ~VMCS12_SHADOW) != nc()->revision
     || (shadow && (nc()->cap_proc2 >> 32 & PROC2_VMCS_SHADOWING) == 0)) {
        fail(v, ERROR_VMPTRLD_REVISION);
        return;
    }
    if (addr != n->current) {
        shadow_store(v, n);
        current_release(n);
        current_load(n, addr, region);
        shadow_load(v, n, true);
    }
    n->current_shadow = shadow;
    succeed(v);
}

static void vmptrst(struct vcpu *v, struct nvmx *n, uint64_t info) {
    uintptr_t linear;
    if (!operand_address(v, info, 8, true, &linear)
     || !mmio_write_linear(v, linear, &n->current, 8)) {
        return;
    }
    succeed(v);
}

// Outside 64-bit mode, VMREAD and VMWRITE take 32-bit operands (SDM 325462-093
// Vol. 3C, 33.3). They access a VMCS region given, while their failures go to
// the current VMCS.
static void vmread_in(struct vcpu *v, uint8_t *vmcs, uint64_t info) {
    bool wide = long_mode_64(v);
    uint32_t field = (uint32_t)vcpu_gpr(v, INFO_REG2(info));
    int slot = wide && (vcpu_gpr(v, INFO_REG2(info)) >> 32) != 0 ? -1 : field_slot(field);
    if (slot < 0) {
        fail(v, ERROR_UNSUPPORTED_FIELD);
        return;
    }
    uint64_t value = *field_in(vmcs, slot);
    if ((field & FIELD_HIGH) != 0) {
        value >>= 32;
    }
    if (!wide) {
        value &= 0xffffffff;
    }
    if ((info & INFO_REGISTER) != 0) {
        vcpu_set_gpr(v, INFO_REG1(info), value);
    } else {
        uintptr_t linear;
        size_t size = wide ? 8 : 4;
        if (!operand_address(v, info, size, true, &linear)
         || !mmio_write_linear(v, linear, &value, size)) {
            return;
        }
    }
    succeed(v);
}

// Returns whether it wrote the field, then in *written.
static bool vmwrite_in(struct vcpu *v, uint8_t *vmcs, uint64_t info, uint32_t *written) {
    bool wide = long_mode_64(v);
    uint64_t value = 0;
    if ((info & INFO_REGISTER) != 0) {
        value = vcpu_gpr(v, INFO_REG1(info));
    } else {
        uintptr_t linear;
        size_t size = wide ? 8 : 4;
        if (!operand_address(v, info, size, false, &linear)
         || !mmio_read_linear(v, linear, &value, size)) {
            return false;
        }
    }
    if (!wide) {
        value &= 0xffffffff;
    }
    uint32_t field = (uint32_t)vcpu_gpr(v, INFO_REG2(info));
    int slot = wide && (vcpu_gpr(v, INFO_REG2(info)) >> 32) != 0 ? -1 : field_slot(field);
    if (slot < 0) {
        fail(v, ERROR_UNSUPPORTED_FIELD);
        return false;
    }
    // Some processors drop the access rights' reserved bits on VMWRITE, as
    // Linux 7.3.8's KVM finds, which the shadow VMCS serving the guest's
    // VMREADs of them then does: so do its other reads.
    if (field >= VMCS_GUEST_ES_AR && field <= VMCS_GUEST_TR_AR) {
        value &= AR_WRITABLE;
    }
    uint64_t *at = field_in(vmcs, slot);
    if ((field & FIELD_HIGH) != 0) {
        *at = (*at & 0xffffffff) | value << 32;
    } else {
        switch (FIELD_WIDTH(field)) {
            case FIELD_WIDTH_16: {
                value &= 0xffff;
                break;
            }
            case FIELD_WIDTH_32: {
                value &= 0xffffffff;
                break;
            }
            default: {
                break;
            }
        }
        *at = value;
    }
    *written = field;
    succeed(v);
    return true;
}

static void vmread(struct vcpu *v, struct nvmx *n, uint64_t info) {
    if (n->vmcs12 == NULL) {
        fail_invalid(v);
        return;
    }
    vmread_in(v, n->vmcs12, info);
}

static void vmwrite(struct vcpu *v, struct nvmx *n, uint64_t info) {
    if (n->vmcs12 == NULL) {
        fail_invalid(v);
        return;
    }
    uint32_t field;
    if (vmwrite_in(v, n->vmcs12, info, &field)) {
        shadow_update(v, n, field);
    }
}

static uint64_t get12(const struct nvmx *n, uint32_t field) {
    return *field_at(n, field_slot(field));
}

static void set12(struct nvmx *n, uint32_t field, uint64_t value) {
    *field_at(n, field_slot(field)) = value;
}

// The guest state VMCS12 and VMCS02 hold alike, but for DR7, IA32_DEBUGCTL,
// IA32_PAT, and IA32_EFER, which the controls decide on.
static const uint16_t guest_fields[] = {
    VMCS_GUEST_ES_SEL, VMCS_GUEST_CS_SEL, VMCS_GUEST_SS_SEL, VMCS_GUEST_DS_SEL,
    VMCS_GUEST_FS_SEL, VMCS_GUEST_GS_SEL, VMCS_GUEST_LDTR_SEL,
    VMCS_GUEST_TR_SEL, VMCS_GUEST_ES_LIMIT, VMCS_GUEST_CS_LIMIT,
    VMCS_GUEST_SS_LIMIT, VMCS_GUEST_DS_LIMIT, VMCS_GUEST_FS_LIMIT,
    VMCS_GUEST_GS_LIMIT, VMCS_GUEST_LDTR_LIMIT, VMCS_GUEST_TR_LIMIT,
    VMCS_GUEST_GDTR_LIMIT, VMCS_GUEST_IDTR_LIMIT, VMCS_GUEST_ES_AR,
    VMCS_GUEST_CS_AR, VMCS_GUEST_SS_AR, VMCS_GUEST_DS_AR, VMCS_GUEST_FS_AR,
    VMCS_GUEST_GS_AR, VMCS_GUEST_LDTR_AR, VMCS_GUEST_TR_AR,
    VMCS_GUEST_INTERRUPTIBILITY, VMCS_GUEST_ACTIVITY_STATE,
    VMCS_GUEST_SYSENTER_CS, VMCS_GUEST_CR0, VMCS_GUEST_CR3, VMCS_GUEST_CR4,
    VMCS_GUEST_ES_BASE, VMCS_GUEST_CS_BASE, VMCS_GUEST_SS_BASE,
    VMCS_GUEST_DS_BASE, VMCS_GUEST_FS_BASE, VMCS_GUEST_GS_BASE,
    VMCS_GUEST_LDTR_BASE, VMCS_GUEST_TR_BASE, VMCS_GUEST_GDTR_BASE,
    VMCS_GUEST_IDTR_BASE, VMCS_GUEST_RSP, VMCS_GUEST_RIP, VMCS_GUEST_RFLAGS,
    VMCS_GUEST_PENDING_DBG, VMCS_GUEST_SYSENTER_ESP, VMCS_GUEST_SYSENTER_EIP
};

// The controls VMCS02 takes from VMCS12 as they are.
static const uint16_t control_fields[] = {
    VMCS_EXCEPTION_BITMAP, VMCS_PF_ERROR_MASK, VMCS_PF_ERROR_MATCH,
    VMCS_CR3_TARGET_COUNT, VMCS_ENTRY_INTR_INFO, VMCS_ENTRY_EXCEPTION_ERROR,
    VMCS_ENTRY_INSTR_LEN, VMCS_CR0_MASK, VMCS_CR4_MASK, VMCS_CR0_SHADOW,
    VMCS_CR4_SHADOW
};

// The exit information VMCS12 gets from VMCS02 for exits the processor itself
// made; the I/O RCX, RSI, RDI, and RIP fields, which only SMIs fill (SDM
// 325462-093 Vol. 3C, 27.9.1), stay zero.
static const uint16_t exit_fields[] = {
    VMCS_EXIT_INTR_INFO, VMCS_EXIT_INTR_ERROR, VMCS_IDT_VECTORING_INFO,
    VMCS_IDT_VECTORING_ERROR, VMCS_EXIT_INSTR_LEN, VMCS_EXIT_INSTR_INFO,
    VMCS_GUEST_LINEAR_ADDR, VMCS_GUEST_PHYS_ADDR
};

// VMCS shadowing for the guest (SDM 325462-093 Vol. 3C, 27.10): where the
// processor has it, the guest's VMREADs and VMWRITEs of the fields its
// hypervisor uses most, as Linux 7.3.8's KVM chooses them, reach a shadow VMCS
// holding VMCS12's values instead of exiting. Writes of the access rights
// still exit, and the exit information is read there only where the
// processor's VMWRITE can load it (IA32_VMX_MISC bit 29).
static const uint16_t shadow_read_write[] = {
    VMCS_GUEST_INTR_STATUS, VMCS_GUEST_PML_INDEX, VMCS_HOST_FS_SEL,
    VMCS_HOST_GS_SEL, VMCS_PIN_CONTROLS, VMCS_PROC_CONTROLS,
    VMCS_EXCEPTION_BITMAP, VMCS_ENTRY_INTR_INFO, VMCS_ENTRY_EXCEPTION_ERROR,
    VMCS_ENTRY_INSTR_LEN, VMCS_TPR_THRESHOLD, VMCS_GUEST_INTERRUPTIBILITY,
    VMCS_PREEMPTION_TIMER, VMCS_GUEST_RIP, VMCS_GUEST_RSP, VMCS_GUEST_RFLAGS,
    VMCS_GUEST_CR0, VMCS_GUEST_CR3, VMCS_GUEST_CR4, VMCS_CR0_MASK,
    VMCS_CR0_SHADOW, VMCS_CR4_SHADOW, VMCS_HOST_FS_BASE, VMCS_HOST_GS_BASE
};
static const uint16_t shadow_read_only[] = {
    VMCS_GUEST_CS_AR, VMCS_GUEST_SS_AR
};
static const uint16_t shadow_exit_information[] = {
    VMCS_EXIT_REASON, VMCS_EXIT_QUALIFICATION, VMCS_EXIT_INTR_INFO,
    VMCS_EXIT_INTR_ERROR, VMCS_IDT_VECTORING_INFO, VMCS_IDT_VECTORING_ERROR,
    VMCS_EXIT_INSTR_LEN, VMCS_GUEST_LINEAR_ADDR, VMCS_GUEST_PHYS_ADDR
};

static void shadow_field(struct nvmx_caps *c, uint16_t field, bool written) {
    if (field_slot(field) < 0) {
        return;
    }
    c->vmread_bitmap[field >> 3] &= (uint8_t)~((uint32_t)1 << (field & 7));
    c->shadow_loaded[c->shadow_loaded_count++] = field;
    if (FIELD_WIDTH(field) == FIELD_WIDTH_64) {
        c->vmread_bitmap[(field | FIELD_HIGH) >> 3] &= (uint8_t)~((uint32_t)1
                                                               << ((field | FIELD_HIGH) & 7));
    }
    if (written) {
        c->vmwrite_bitmap[field >> 3] &= (uint8_t)~((uint32_t)1 << (field & 7));
        c->shadow_stored[c->shadow_stored_count++] = field;
    }
}

static void shadowing_init(struct nvmx_caps *c, uint64_t misc) {
    c->shadowing = vmx_secondary_allowed(PROC2_VMCS_SHADOWING);
    if (!c->shadowing) {
        return;
    }
    c->vmread_bitmap = page_alloc(1);
    c->vmwrite_bitmap = page_alloc(1);
    memset(c->vmread_bitmap, 0xff, PAGE_SIZE);
    memset(c->vmwrite_bitmap, 0xff, PAGE_SIZE);
    for (size_t i = 0; i < ARRAY_COUNT(shadow_read_write); i++) {
        shadow_field(c, shadow_read_write[i], true);
    }
    for (size_t i = 0; i < ARRAY_COUNT(shadow_read_only); i++) {
        shadow_field(c, shadow_read_only[i], false);
    }
    for (size_t i = 0; (misc & MISC_VMWRITE_ANY) != 0 && i < ARRAY_COUNT(shadow_exit_information);
         i++) {
        shadow_field(c, shadow_exit_information[i], false);
    }
}

static bool field_shadowed(uint32_t field) {
    const struct nvmx_caps *caps = nc();
    return caps->shadowing
        && (caps->vmread_bitmap[(field & 0x7fff) >> 3] & ((uint32_t)1 << (field & 7))) == 0;
}

// The guest's current VMCS for VMCS shadowing: its fields in the shadow VMCS,
// which the link pointer then names. After an exit, only those exits change:
// the rest change by the guest's own VMWRITEs, which go there.
static void shadow_load(struct vcpu *v, struct nvmx *n, bool all) {
    const struct nvmx_caps *caps = nc();
    if (!caps->shadowing) {
        return;
    }
    vmx_other_vmcs(v, n->shadow);
    for (size_t i = 0; i < caps->shadow_loaded_count; i++) {
        uint16_t field = caps->shadow_loaded[i];
        if (all || FIELD_TYPE(field) == FIELD_TYPE_EXIT_INFO
         || FIELD_TYPE(field) == FIELD_TYPE_GUEST || field == VMCS_ENTRY_INTR_INFO) {
            vmx_other_write(field, get12(n, field));
        }
    }
    vmx_own_vmcs(v);
    vmx_write(VMCS_LINK_POINTER, n->shadow);
}

// What the guest wrote through VMCS shadowing, into VMCS12.
static void shadow_store(struct vcpu *v, struct nvmx *n) {
    const struct nvmx_caps *caps = nc();
    if (!caps->shadowing || n->vmcs12 == NULL) {
        return;
    }
    vmx_other_vmcs(v, n->shadow);
    for (size_t i = 0; i < caps->shadow_stored_count; i++) {
        set12(n, caps->shadow_stored[i], vmx_other_read(caps->shadow_stored[i]));
    }
    vmx_own_vmcs(v);
}

// No current VMCS: VMCS shadowing then fails VMREAD and VMWRITE as they should
// (SDM 325462-093 Vol. 3C, 33.3).
static void shadow_unload(void) {
    if (nc()->shadowing) {
        vmx_write(VMCS_LINK_POINTER, ~(uint64_t)0);
    }
}

static void shadow_update(struct vcpu *v, struct nvmx *n, uint32_t field) {
    field &= ~FIELD_HIGH;
    if (field_shadowed(field)) {
        vmx_other_vmcs(v, n->shadow);
        vmx_other_write(field, get12(n, field));
        vmx_own_vmcs(v);
    }
}

static bool allowed(uint64_t value, uint64_t cap) {
    uint32_t required = (uint32_t)cap;
    uint32_t permitted = (uint32_t)(cap >> 32);
    return (value & required) == required && (value & ~(uint64_t)permitted) == 0;
}

static bool canonical(uintptr_t address) {
    unsigned int bits = (cpuid(0x80000008, 0).eax >> 8) & 0xff;
    return (uint64_t)((int64_t)(address << (64 - bits)) >> (64 - bits)) == address;
}

// IA32_S_CET without the bits the processor reserves, which a write in the
// hypervisor checks, the guest's value being the VMCS's (vmx.c).
static bool s_cet_valid(uint64_t value) {
    return wrmsr_safe(MSR_IA32_S_CET, value)
        && (value & (S_CET_SUPPRESS | S_CET_TRACKER)) != (S_CET_SUPPRESS | S_CET_TRACKER);
}

// IA32_PERF_GLOBAL_CTRL without the bits the processor reserves, which a write
// in the hypervisor checks, the hypervisor's own value, 0, which exits load
// (vmx.c), coming back at once.
static bool perf_global_valid(uint64_t value) {
    if (!wrmsr_safe(MSR_IA32_PERF_GLOBAL_CTRL, value)) {
        return false;
    }
    wrmsr(MSR_IA32_PERF_GLOBAL_CTRL, 0);
    return true;
}

// IA32_SPEC_CTRL without the bits the processor reserves, which a write in the
// hypervisor checks before the old value goes back, as Linux 7.3.8's KVM
// checks it (msrs.c, kvm_spec_ctrl_test_value()).
static bool spec_ctrl_valid(uint64_t value) {
    uint64_t old = rdmsr(MSR_IA32_SPEC_CTRL);
    if (!wrmsr_safe(MSR_IA32_SPEC_CTRL, value)) {
        return false;
    }
    wrmsr(MSR_IA32_SPEC_CTRL, old);
    return true;
}

// The FRED MSRs that the VMCS's FRED fields hold, in their order (SDM
// 325462-093 Vol. 4, Table 2-2).
static const uint32_t fred_msrs[VMCS_FRED_FIELDS] = {
    0x1d4, 0x1cd, 0x1ce, 0x1cf, 0x1d0, 0x1d1, 0x1d2, 0x1d3
};

static int fred_index(uint32_t msr) {
    for (size_t i = 0; i < VMCS_FRED_FIELDS; i++) {
        if (fred_msrs[i] == msr) {
            return (int)i;
        }
    }
    return -1;
}

// The checks on the FRED state an entry or exit loads (SDM 325462-093 Vol. 3C,
// 29.2.2 and 29.3.1.1): IA32_FRED_CONFIG without bits 2, 5:4, and 11, RSP1 to
// RSP3 64-byte aligned, and SSP1 to SSP3 8-byte aligned, all canonical.
static bool fred_state_valid(const struct nvmx *n, uint32_t base) {
    static const uint64_t reserved[VMCS_FRED_FIELDS] = {
        0x834, 0x3f, 0x3f, 0x3f, 0, 0x7, 0x7, 0x7
    };
    for (size_t i = 0; i < VMCS_FRED_FIELDS; i++) {
        uint64_t value = get12(n, base + 2 * (uint32_t)i);
        // IA32_FRED_STKLVLS has no checks.
        if (i != 4 && (!canonical(value) || (value & reserved[i]) != 0)) {
            return false;
        }
    }
    return true;
}

// The CET state that entries load and exits save (SDM 325462-093 Vol. 3C,
// 29.3.2 and 30.3), in the current VMCS.
struct cet_state {
    uint64_t s_cet;
    uint64_t ssp;
    uint64_t ssp_table;
};

static struct cet_state cet_read(void) {
    return (struct cet_state){
        vmx_read(VMCS_GUEST_S_CET), vmx_read(VMCS_GUEST_SSP), vmx_read(VMCS_GUEST_INTR_SSP_TABLE)
    };
}

static void cet_write(const struct cet_state *state) {
    vmx_write(VMCS_GUEST_S_CET, state->s_cet);
    vmx_write(VMCS_GUEST_SSP, state->ssp);
    vmx_write(VMCS_GUEST_INTR_SSP_TABLE, state->ssp_table);
}

// A list of MSR entries, 16 bytes each, its last byte within the address width
// too (SDM 325462-093 Vol. 3C, 29.2.1.2, 29.2.1.3).
static bool msr_list_valid(uintptr_t address, size_t count) {
    const struct nvmx_caps *caps = nc();
    return count == 0
        || ((address & 15) == 0 && (address >> caps->phys_width) == 0
         && ((address + count * 16 - 1) >> caps->phys_width) == 0);
}

// An entry in the guest's RAM, or NULL.
static uint8_t *msr_entry(uintptr_t address, size_t index) {
    uint64_t at = address + index * 16;
    uint8_t *page = guest_mem_page(page_down(at));
    return page == NULL ? NULL : page + (at & 0xfff);
}

static uint64_t proc2_12(const struct nvmx *n) {
    if ((get12(n, VMCS_PROC_CONTROLS) & PROC_SECONDARY_CONTROLS) == 0) {
        return 0;
    }
    return get12(n, VMCS_PROC_CONTROLS2);
}

// The guest's tertiary controls, all 0 unless it activates them (SDM
// 325462-093 Vol. 3C, 27.6.2).
static uint64_t proc3_12(const struct nvmx *n) {
    if ((get12(n, VMCS_PROC_CONTROLS) & PROC_TERTIARY_CONTROLS) == 0) {
        return 0;
    }
    return get12(n, VMCS_TERTIARY_CONTROLS);
}

// The guest's secondary VM-exit controls, all 0 unless it activates them (SDM
// 325462-093 Vol. 3C, 27.7.1).
static uint64_t exit2_12(const struct nvmx *n) {
    return (get12(n, VMCS_EXIT_CONTROLS) & EXIT_ACTIVATE_SECONDARY) != 0
         ? get12(n, VMCS_EXIT_CONTROLS2)
         : 0;
}

// TSC scaling counts only with TSC offsetting (SDM 325462-093 Vol. 3C, 28.3,
// RDTSC).
static bool tsc_scaled(const struct nvmx *n) {
    return (get12(n, VMCS_PROC_CONTROLS) & PROC_TSC_OFFSETTING) != 0
        && (proc2_12(n) & PROC2_TSC_SCALING) != 0;
}

static bool ept12(const struct nvmx *n) {
    return (proc2_12(n) & PROC2_EPT) != 0;
}

#define EPT_RIGHTS (EPT_R | EPT_W | EPT_X | EPT_XU)

// The page-modification log's entries (SDM 325462-093 Vol. 3C, 31.3.6).
#define PML_ENTRIES 512

// Whether VM entry takes the EPTP (SDM 325462-093 Vol. 3C, 29.2.1.1), whose
// bit 7 Table 27-9 gives supervisor shadow-stack control where the processor
// supports it.
static bool eptp_valid(uint64_t eptp) {
    const struct nvmx_caps *caps = nc();
    uint64_t type = eptp & 7;
    size_t levels = EPTP_LEVELS(eptp);
    return ((type == EPTP_UC && (caps->cap_ept_vpid & EPT_CAP_UC) != 0)
         || (type == EPTP_WB && (caps->cap_ept_vpid & EPT_CAP_WB) != 0))
        && ((levels == 4 && (caps->cap_ept_vpid & EPT_CAP_WALK_4) != 0)
         || (levels == 5 && (caps->cap_ept_vpid & EPT_CAP_WALK_5) != 0))
        && ((eptp & EPTP_AD) == 0 || (caps->cap_ept_vpid & EPT_CAP_AD) != 0)
        && ((eptp & EPTP_SUPERVISOR_SHADOW_STACK) == 0
         || (caps->cap_ept_vpid & EPT_CAP_SHADOW_STACK) != 0)
        && (eptp & EPTP_RESERVED) == 0
        && (eptp >> caps->phys_width) == 0;
}

// SDM 325462-093 Vol. 3C, 31.3.3.1.
static bool ept12_misconfigured(uint64_t e, size_t level, bool leaf, bool mbec, bool pw) {
    const struct nvmx_caps *caps = nc();
    if ((e & EPT_R) == 0) {
        if ((e & EPT_W) != 0 || (pw && leaf && (e & EPT_PAGING_WRITE) != 0)) {
            return true;
        }
        if ((caps->cap_ept_vpid & EPT_CAP_EXEC_ONLY) == 0
         && ((e & EPT_X) != 0 || (mbec && (e & EPT_XU) != 0))) {
            return true;
        }
    }
    if ((e & PTE_ADDRESS & ~(((uint64_t)1 << caps->phys_width) - 1)) != 0) {
        return true;
    }
    if (!leaf) {
        return (e & (EPT_TABLE_RESERVED | EPT_LARGE)) != 0;
    }
    uint64_t type = (e >> EPT_MEMTYPE_SHIFT) & 7;
    if (type == 2 || type == 3 || type == 7) {
        return true;
    }
    if ((level == 1 && (caps->cap_ept_vpid & EPT_CAP_2M) == 0)
     || (level == 2 && (caps->cap_ept_vpid & EPT_CAP_1G) == 0)) {
        return true;
    }
    return (e & PTE_ADDRESS & (x86_level_size(level) - 1)) != 0;
}

// Whether supervisor shadow-stack control decides the access (SDM 325462-093
// Vol. 3C, 31.3.3.2): the EPTP enables it, and the access is a shadow-stack
// access to a supervisor-mode linear address, which the advanced information
// that the control is offered with tells (Table 30-7).
static bool supervisor_shadow_stack(uint64_t eptp, uint64_t access) {
    uint64_t told = EPT_QUAL_SHADOW_STACK | EPT_QUAL_LINEAR | EPT_QUAL_TRANSLATION;
    return (eptp & EPTP_SUPERVISOR_SHADOW_STACK) != 0
        && (access & (told | EPT_QUAL_USER)) == told;
}

// What a walk of the guest's EPT made of an address of its guest.
struct ept12_walk {
    uintptr_t gpa;
    size_t level;
    // The entry that maps the page, 0 where the walk did not reach one.
    uint64_t leaf;
    // The rights of every entry used, ANDed.
    uint64_t rights;
    // The same of the entries that reference tables.
    uint64_t tables;
    // The access, as an EPT violation's qualification gives it, the way the
    // processor treats it.
    uint64_t access;
    // The entries used, by level, as the walk left them.
    uint64_t entry[5];
    // Where the entry that maps the page is.
    const _Atomic(uint64_t) *leaf_at;
    // Whether the entry that decides an EPT violation, the one not present or
    // the one that maps the page, suppresses #VE (SDM 325462-093 Vol. 3C,
    // 28.5.8.1).
    bool suppress_ve;
    // Whether a write that EPT write access refuses goes ahead by the guest's
    // sub-page write permissions.
    bool spp_write;
};

#define EPT12_MAPPED 0
#define EPT12_VIOLATION 1
#define EPT12_MISCONFIG 2
#define EPT12_PML_FULL 3
#define EPT12_SPP_MISS 4
#define EPT12_SPP_MISCONFIG 5

// The exit qualification's bit that tells an SPP miss from a misconfiguration
// (SDM 325462-093 Vol. 3C, 30.2.1), and the reserved bits of an SPPL4E,
// SPPL3E, or SPPL2E besides those past the physical-address width, and of an
// SPP vector (31.3.4.2).
#define QUAL_SPP_MISS ((uint64_t)1 << 11)
#define SPP_ENTRY_RESERVED ((uint64_t)0xffe)
#define SPP_VECTOR_RESERVED ((uint64_t)0xaaaaaaaaaaaaaaaa)

// Where nothing decodes, an entry reads as all ones, which is misconfigured.
static uint64_t *ept12_entry(uintptr_t gpa) {
    uint8_t *page = guest_mem_page(page_down(gpa));
    return page == NULL ? NULL : (uint64_t *)(page + (gpa & 0xff8));
}

// Page-modification logging (SDM 325462-093 Vol. 3C, 31.3.6) of an address of
// the guest's guest whose dirty flag the guest's EPT got.
static void pml_log(struct nvmx *n, uintptr_t gpa) {
    uint64_t index = get12(n, VMCS_GUEST_PML_INDEX);
    uint64_t at = get12(n, VMCS_PML_ADDRESS) + index * 8;
    uint8_t *page = guest_mem_page(page_down(at));
    if (page != NULL) {
        *(volatile uint64_t *)(page + (at & 0xfff)) = page_down(gpa);
    }
    set12(n, VMCS_GUEST_PML_INDEX, (index - 1) & 0xffff);
}

// An SPP vector of the guest's SPP table for a guest-physical address of its
// guest, walked as the processor walks it (SDM 325462-093 Vol. 3C, 31.3.4.2):
// EPT12_MAPPED, EPT12_SPP_MISS, or EPT12_SPP_MISCONFIG. What is not RAM reads
// as all ones.
static int spp12_walk(const struct nvmx *n, uintptr_t gpa, uint64_t *vector) {
    uint64_t table = get12(n, VMCS_SPPTP) & PTE_ADDRESS;
    for (size_t level = 3; ; level--) {
        uint64_t at = table + x86_level_index(gpa, level) * 8;
        const uint8_t *page = guest_mem_page(page_down(at));
        uint64_t e = ~(uint64_t)0;
        if (page != NULL) {
            e = *(const volatile uint64_t *)(page + (at & 0xfff));
        }
        if (level == 0) {
            *vector = e;
            return (e & SPP_VECTOR_RESERVED) != 0 ? EPT12_SPP_MISCONFIG : EPT12_MAPPED;
        }
        if ((e & 1) == 0) {
            return EPT12_SPP_MISS;
        }
        if ((e & SPP_ENTRY_RESERVED) != 0 || (e >> nc()->phys_width) != 0) {
            return EPT12_SPP_MISCONFIG;
        }
        table = e & PTE_ADDRESS;
    }
}

// The entry of VMCS02's EPT that maps a guest-physical address, or 0.
static uint64_t ept02_entry(const struct nvmx *n, uintptr_t gpa) {
    if (n->current02 == NULL) {
        return 0;
    }
    const uint64_t *table = n->current02->root;
    for (size_t l = EPTP_LEVELS(n->current02->eptp12); l-- > 0; ) {
        uint64_t e = table[x86_level_index(gpa, l)];
        if ((e & EPT_RIGHTS) == 0 || l == 0 || (e & EPT_LARGE) != 0) {
            return e;
        }
        table = (const uint64_t *)(uintptr_t)(e & PTE_ADDRESS);
    }
    return 0;
}

// What the guest's sub-page write permissions make of a data write that only
// EPT write access refuses, to a 4-KByte page whose EPT PTE has bit 61 (SDM
// 325462-093 Vol. 3C, 31.3.4): where EPT02 has the page with the bit, the
// processor checked the guest's vector there, which refused it.
static int spp_write(const struct nvmx *n, uintptr_t gpa) {
    uint64_t vector;
    if ((ept02_entry(n, gpa) & (EPT_R | EPT_SPP)) == (EPT_R | EPT_SPP)) {
        return EPT12_VIOLATION;
    }
    int walked = spp12_walk(n, gpa, &vector);
    if (walked != EPT12_MAPPED) {
        return walked;
    }
    return (vector >> (2 * ((gpa >> 7) & 31)) & 1) != 0 ? EPT12_MAPPED : EPT12_VIOLATION;
}

// VMCS02's shadow of the guest's SPP table, filled as its misses come: its
// root, which stays, and its other tables, which go with the guest's INVEPTs.
static uint64_t *sppt02_root(struct nvmx *n) {
    if (n->sppt02 == NULL) {
        n->sppt02 = page_alloc(1);
        n->ept02_pages++;
    }
    return n->sppt02;
}

static void sppt02_free(struct nvmx *n, uint64_t *table, size_t level) {
    for (size_t i = 0; i < 512; i++) {
        if ((table[i] & 1) == 0) {
            continue;
        }
        uint64_t *child = (uint64_t *)(uintptr_t)(table[i] & PTE_ADDRESS);
        if (level > 1) {
            sppt02_free(n, child, level - 1);
        }
        page_free(child, 1);
        n->ept02_pages--;
        table[i] = 0;
    }
}

static void sppt02_clear(struct nvmx *n) {
    if (n->sppt02 != NULL) {
        sppt02_free(n, n->sppt02, 3);
    }
}

static void sppt02_fill(struct nvmx *n, uintptr_t gpa, uint64_t vector) {
    uint64_t *table = sppt02_root(n);
    for (size_t level = 3; level > 0; level--) {
        uint64_t *slot = &table[x86_level_index(gpa, level)];
        if ((*slot & 1) == 0) {
            *slot = (uint64_t)(uintptr_t)page_alloc(1) | 1;
            n->ept02_pages++;
        }
        table = (uint64_t *)(uintptr_t)(*slot & PTE_ADDRESS);
    }
    table[x86_level_index(gpa, 0)] = vector;
}

// Whether a write is allowed: by the write access in the rights of every entry
// used, or, for a paging write where the guest's EPT paging-write control is
// on, by the paging-write access of the entry that maps the page and the write
// access of those that reference tables (SDM 325462-093 Vol. 3C, 31.3.3.2).
static bool paging_writable(
    const struct nvmx *n,
    uint64_t access,
    uint64_t rights,
    uint64_t tables,
    uint64_t leaf
) {
    if ((rights & EPT_W) != 0) {
        return true;
    }
    bool paging = (access & EPT_QUAL_LINEAR) != 0 && (access & EPT_QUAL_TRANSLATION) == 0;
    return paging && (proc3_12(n) & PROC3_EPT_PAGING_WRITE) != 0 && (tables & EPT_W) != 0
        && (leaf & EPT_PAGING_WRITE) != 0;
}

// SDM 325462-093 Vol. 3C, 31.3.2, 31.3.3, and 31.3.5: on an access that the
// guest's EPT allows, the walk sets its accessed and dirty flags, but where
// the page-modification log has no room left (SDM 325462-093 Vol. 3C, 31.3.6).
static int ept12_walk(struct nvmx *n, uintptr_t gpa, uint64_t access, struct ept12_walk *w) {
    uint64_t eptp = get12(n, VMCS_EPT_POINTER);
    bool mbec = (proc2_12(n) & PROC2_MBEC) != 0;
    bool pw = (proc3_12(n) & PROC3_EPT_PAGING_WRITE) != 0;
    bool ad = (eptp & EPTP_AD) != 0;
    size_t levels = EPTP_LEVELS(eptp);
    // With accessed and dirty flags, accesses to the guest's paging structures
    // are writes.
    if (ad && (access & EPT_QUAL_LINEAR) != 0 && (access & EPT_QUAL_TRANSLATION) == 0) {
        access |= EPT_QUAL_READ | EPT_QUAL_WRITE;
    }
    w->access = access;
    w->leaf = 0;
    w->rights = 0;
    w->suppress_ve = true;
    w->spp_write = false;
    if (levels == 4 && (gpa >> 48) != 0) {
        return EPT12_VIOLATION;
    }
    uint64_t *used[5] = { 0 };
    uint64_t rights = EPT_RIGHTS;
    uint64_t tables = EPT_RIGHTS;
    uintptr_t table = eptp & PTE_ADDRESS;
    size_t l;
    for (l = levels - 1; ; l--) {
        uint64_t *p = ept12_entry(table + x86_level_index(gpa, l) * 8);
        uint64_t e = p == NULL
                   ? ~(uint64_t)0
                   : atomic_load_explicit((_Atomic(uint64_t) *)p, memory_order_relaxed);
        if ((e & (EPT_R | EPT_W | EPT_X)) == 0 && !(mbec && (e & EPT_XU) != 0)) {
            w->suppress_ve = (e & EPT_SUPPRESS_VE) != 0;
            return EPT12_VIOLATION;
        }
        bool leaf = l == 0 || (l <= 2 && (e & EPT_LARGE) != 0);
        if (ept12_misconfigured(e, l, leaf, mbec, pw)) {
            return EPT12_MISCONFIG;
        }
        rights &= e;
        used[l] = p;
        w->entry[l] = e;
        if (leaf) {
            w->gpa = x86_leaf_address(e, l) | (gpa & (x86_level_size(l) - 1));
            w->level = l;
            w->leaf = e;
            w->leaf_at = (const _Atomic(uint64_t) *)p;
            w->suppress_ve = (e & EPT_SUPPRESS_VE) != 0;
            break;
        }
        tables &= e;
        table = e & PTE_ADDRESS;
    }
    w->rights = rights & (mbec ? EPT_RIGHTS : EPT_R | EPT_W | EPT_X);
    w->tables = tables;
    uint64_t fetch = mbec && (access & EPT_QUAL_USER) != 0 ? EPT_XU : EPT_X;
    if (supervisor_shadow_stack(eptp, access)) {
        // Read access in every entry, write access in those that reference
        // tables, and the bit in the leaf, whose own write access it does not
        // need.
        if ((rights & EPT_R) == 0 || (tables & EPT_W) == 0
         || (w->leaf & EPT_SUPERVISOR_SHADOW_STACK) == 0) {
            return EPT12_VIOLATION;
        }
    } else if (((access & EPT_QUAL_READ) != 0 && (rights & EPT_R) == 0)
            || ((access & EPT_QUAL_FETCH) != 0 && (rights & fetch) == 0)) {
        return EPT12_VIOLATION;
    } else if ((access & EPT_QUAL_WRITE) != 0
            && !paging_writable(n, access, rights, tables, w->leaf)) {
        // A data write, not one to the guest's guest's paging structures, to a
        // 4-KByte page that its sub-page write permissions may allow.
        bool paging = (access & EPT_QUAL_LINEAR) != 0 && (access & EPT_QUAL_TRANSLATION) == 0;
        if ((proc2_12(n) & PROC2_SPP) == 0 || paging || l != 0
         || (w->leaf & EPT_SPP) == 0) {
            return EPT12_VIOLATION;
        }
        int spp = spp_write(n, gpa);
        if (spp != EPT12_MAPPED) {
            return spp;
        }
        w->spp_write = true;
    }
    if (ad) {
        bool pml = (proc2_12(n) & PROC2_PML) != 0;
        bool updates = (access & EPT_QUAL_WRITE) != 0 && (w->entry[l] & EPT_DIRTY) == 0;
        for (size_t i = levels; i-- > l; ) {
            updates |= (w->entry[i] & EPT_ACCESSED) == 0;
        }
        if (pml && updates && get12(n, VMCS_GUEST_PML_INDEX) >= PML_ENTRIES) {
            return EPT12_PML_FULL;
        }
        for (size_t i = levels; i-- > l; ) {
            atomic_fetch_or_explicit(
                (_Atomic(uint64_t) *)used[i], EPT_ACCESSED, memory_order_relaxed
            );
            w->entry[i] |= EPT_ACCESSED;
        }
        w->leaf |= EPT_ACCESSED;
        if ((access & EPT_QUAL_WRITE) != 0) {
            uint64_t old = atomic_fetch_or_explicit(
                (_Atomic(uint64_t) *)used[l], EPT_DIRTY, memory_order_relaxed
            );
            w->leaf |= EPT_DIRTY;
            w->entry[l] |= EPT_DIRTY;
            if (pml && (old & EPT_DIRTY) == 0) {
                pml_log(n, gpa);
            }
        }
    }
    return EPT12_MAPPED;
}

// The qualification of an EPT violation of the guest's EPT: the access, the
// rights the guest's EPT gives, its leaf's supervisor shadow-stack bit where
// the control is on, and what else the guest is offered of it.
static uint64_t ept12_qual(const struct nvmx *n, uint64_t access, const struct ept12_walk *w) {
    uint64_t kept = EPT_QUAL_READ | EPT_QUAL_WRITE | EPT_QUAL_FETCH
                  | EPT_QUAL_LINEAR | EPT_QUAL_TRANSLATION | EPT_QUAL_NMI_UNBLOCKED
                  | EPT_QUAL_SHADOW_STACK | EPT_QUAL_GUEST_PAGING_VERIFY | EPT_QUAL_ASYNC;
    if ((nc()->cap_ept_vpid & EPT_CAP_ADVANCED_INFO) != 0) {
        kept |= EPT_QUAL_USER | EPT_QUAL_WRITABLE | EPT_QUAL_XD;
    }
    uint64_t rights = (w->rights & (EPT_R | EPT_W | EPT_X)) << EPT_QUAL_RIGHTS_SHIFT;
    if ((w->rights & EPT_XU) != 0) {
        rights |= (uint64_t)1 << (EPT_QUAL_RIGHTS_SHIFT + 3);
    }
    if ((get12(n, VMCS_EPT_POINTER) & EPTP_SUPERVISOR_SHADOW_STACK) != 0
     && (w->leaf & EPT_SUPERVISOR_SHADOW_STACK) != 0) {
        rights |= EPT_QUAL_SUPERVISOR_SHADOW_STACK;
    }
    return (access & kept) | rights;
}

// An EPT02 table: its page, then one with the guest's entry each of its
// entries was made from, where the guest's EPT has a table at its level.
static uint64_t *ept02_table(struct nvmx *n) {
    n->ept02_pages += 2;
    return page_alloc(2);
}

static void ept02_free(struct nvmx *n, uint64_t *table, size_t level) {
    n->pml_watched = 0;
    for (size_t i = 0; level > 0 && i < 512; i++) {
        uint64_t e = table[i];
        if ((e & EPT_RIGHTS) != 0 && (e & EPT_LARGE) == 0) {
            ept02_free(n, (uint64_t *)(uintptr_t)(e & PTE_ADDRESS), level - 1);
        }
    }
    page_free(table, 2);
    n->ept02_pages -= 2;
}

static void ept02_drop(struct nvmx *n, struct ept02 *r) {
    ept02_free(n, r->root, EPTP_LEVELS(r->eptp12) - 1);
    r->root = NULL;
    if (n->current02 == r) {
        n->current02 = NULL;
    }
}

// The processor may hold translations from the tables until an INVEPT, which
// is to come before the guest's guest runs again.
static void ept02_drop_all(struct nvmx *n) {
    for (size_t i = 0; i < EPT02_ROOTS; i++) {
        if (n->ept02[i].root != NULL) {
            ept02_drop(n, &n->ept02[i]);
        }
    }
    n->ept02_apic = false;
}

// The EPTP of the shadow of VMCS12's EPT.
static uint64_t ept02_pointer(struct nvmx *n) {
    uint64_t eptp = get12(n, VMCS_EPT_POINTER);
    struct ept02 *r = NULL;
    for (size_t i = 0; i < EPT02_ROOTS && r == NULL; i++) {
        if (n->ept02[i].root != NULL && n->ept02[i].eptp12 == eptp) {
            r = &n->ept02[i];
        }
    }
    for (size_t i = 0; i < EPT02_ROOTS && r == NULL; i++) {
        if (n->ept02[i].root == NULL) {
            r = &n->ept02[i];
        }
    }
    if (r == NULL) {
        r = &n->ept02[n->ept02_next];
        n->ept02_next = (n->ept02_next + 1) % EPT02_ROOTS;
        ept02_drop(n, r);
        vmx_invept_all();
    }
    if (r->root == NULL) {
        r->eptp12 = eptp;
        r->root = ept02_table(n);
    }
    n->current02 = r;
    return (uint64_t)(uintptr_t)r->root | (uint64_t)(EPTP_LEVELS(eptp) - 1) << 3 | EPTP_WB
         | (eptp & (EPTP_AD | EPTP_SUPERVISOR_SHADOW_STACK));
}

// Whether the guest logs page modifications for its guest, with its EPT's
// accessed and dirty flags (SDM 325462-093 Vol. 3C, 31.3.6).
static bool pml_watching(const struct nvmx *n) {
    return (proc2_12(n) & PROC2_PML) != 0
        && (get12(n, VMCS_EPT_POINTER) & EPTP_AD) != 0;
}

// Takes the EPT02 leaves that took write access while the guest logged page
// modifications out, as long as they hold what they were given, for the next
// write to find the guest's dirty flag again.
static void pml_watch_drop(struct nvmx *n) {
    for (size_t i = 0; i < n->pml_watched; i++) {
        if (*n->pml_watch[i].slot == n->pml_watch[i].leaf) {
            *n->pml_watch[i].slot = 0;
        }
    }
    n->pml_watched = 0;
    vmx_invept_all();
}

// Keeps an EPT02 leaf that SLOT now holds, made from the walk W, where it
// gives write access while the guest logs page modifications.
static void pml_watch_add(struct nvmx *n, uint64_t *slot, const struct ept12_walk *w) {
    if ((*slot & (EPT_W | EPT_PAGING_WRITE | EPT_SPP)) == 0 || !pml_watching(n)) {
        return;
    }
    if (n->pml_watched == PML_WATCHED) {
        pml_watch_drop(n);
    }
    n->pml_watch[n->pml_watched++] = (struct pml_watch){
        .slot = slot, .leaf = *slot, .entry12 = w->leaf_at, .made_from = w->entry[w->level]
    };
}

// A VM entry while the guest logs page modifications: the EPT02 leaves that
// took write access from entries of the guest's EPT that read differently now,
// as where the guest cleared a dirty flag without an INVEPT, go, for its
// guest's next write to set the flag and log the page again, as KVM's nested
// EPT has it, rather than as a processor that keeps the translation may (SDM
// 325462-093 Vol. 3C, 31.3.5).
static void pml_watch_check(struct nvmx *n) {
    size_t kept = 0;
    bool dropped = false;
    for (size_t i = 0; i < n->pml_watched; i++) {
        struct pml_watch watch = n->pml_watch[i];
        if (*watch.slot != watch.leaf) {
            continue;
        }
        if (atomic_load_explicit(watch.entry12, memory_order_relaxed) == watch.made_from) {
            n->pml_watch[kept++] = watch;
        } else {
            *watch.slot = 0;
            dropped = true;
        }
    }
    n->pml_watched = kept;
    if (dropped) {
        vmx_invept_all();
    }
}

// An EPT02 leaf for the guest's mapping and the hypervisor's. With accessed
// and dirty flags, writes wait for the guest's dirty flag, which the leaf then
// takes as set until the guest's INVEPT, as a processor may (SDM 325462-093
// Vol. 3C, 31.3.5), but for the leaves that a VM entry checks while the guest
// logs page modifications (pml_watch_check()). Supervisor shadow-stack
// accesses, which write without the leaf's write access (31.3.3.2), are let
// through where the hypervisor's EPT has the page writable, and wait for the
// dirty flag as writes do. Devices' memory, which the hypervisor maps
// uncacheable, takes the guest's type only where that is uncacheable or
// write-combining (gpt.c), and RAM takes write-back where the guest's types do
// not apply to RAM (gpt_guest_ram_types()).
static uint64_t ept02_leaf(
    const struct nvmx *n,
    const struct ept12_walk *w,
    uintptr_t hpa,
    uint32_t prot,
    uint8_t memtype,
    size_t level
) {
    uint64_t eptp = get12(n, VMCS_EPT_POINTER);
    bool dirty = (eptp & EPTP_AD) == 0 || (w->leaf & EPT_DIRTY) != 0;
    uint64_t e = hpa & PTE_ADDRESS & ~(x86_level_size(level) - 1);
    if ((w->rights & EPT_R) != 0 && (prot & GPT_R) != 0) {
        e |= EPT_R;
    }
    if ((w->rights & EPT_W) != 0 && (prot & GPT_W) != 0 && (e & EPT_R) != 0 && dirty) {
        e |= EPT_W | EPT_DIRTY;
    }
    if ((eptp & EPTP_SUPERVISOR_SHADOW_STACK) != 0 && (w->leaf & EPT_SUPERVISOR_SHADOW_STACK) != 0
     && (w->tables & EPT_W) != 0 && (prot & GPT_W) != 0
     && (e & EPT_R) != 0 && dirty) {
        e |= EPT_SUPERVISOR_SHADOW_STACK | EPT_DIRTY;
    }
    // Paging writes where the guest's EPT allows them, as data writes are, and
    // its guest-paging verification, which the processor carries out on EPT02
    // (SDM 325462-093 Vol. 3C, 31.3.3.2).
    uint64_t proc3 = proc3_12(n);
    bool paging_write = (proc3 & PROC3_EPT_PAGING_WRITE) != 0 && (w->tables & EPT_W) != 0
                     && (w->leaf & EPT_PAGING_WRITE) != 0;
    if (paging_write && (prot & GPT_W) != 0 && (e & EPT_R) != 0 && dirty) {
        e |= EPT_PAGING_WRITE | EPT_DIRTY;
    }
    if ((proc3 & PROC3_GUEST_PAGING_VERIFY) != 0 && (w->leaf & EPT_VERIFY_GUEST_PAGING) != 0) {
        e |= EPT_VERIFY_GUEST_PAGING;
    }
    // Sub-page write permissions, which VMCS02's shadow of the guest's SPP
    // table carries, for its 4-KByte pages.
    bool spp = (proc2_12(n) & PROC2_SPP) != 0 && level == 0 && w->level == 0
            && (w->leaf & EPT_SPP) != 0;
    if (spp && (prot & GPT_W) != 0 && (e & EPT_R) != 0 && dirty) {
        e |= EPT_SPP | EPT_DIRTY;
    }
    if ((w->rights & EPT_X) != 0 && (prot & GPT_X) != 0) {
        e |= EPT_X;
    }
    if ((w->rights & EPT_XU) != 0 && (prot & GPT_X) != 0) {
        e |= EPT_XU;
    }
    if ((e & EPT_RIGHTS) == 0) {
        return 0;
    }
    uint64_t type = (w->leaf >> EPT_MEMTYPE_SHIFT) & 7;
    bool ipat = (w->leaf & EPT_IPAT) != 0;
    if (memtype != MT_WB && type != MT_UC && type != MT_WC) {
        type = MT_UC;
        ipat = false;
    } else if (memtype == MT_WB && !gpt_guest_ram_types()) {
        type = MT_WB;
        ipat = true;
    }
    e |= type << EPT_MEMTYPE_SHIFT | EPT_ACCESSED;
    if (ipat) {
        e |= EPT_IPAT;
    }
    if (level > 0) {
        e |= EPT_LARGE;
    }
    return e;
}

// Maps an address of the guest's guest in VMCS02's EPT02 as the walk of the
// guest's EPT found it and the hypervisor's EPT has the guest's memory, but
// for the page behind the guest's local APICs' pages, which is the guest's
// guest's only where it is VMCS02's APIC-access page. Returns the rights it
// got, its supervisor shadow-stack bit with them.
static uint64_t ept02_fill(struct nvmx *n, uintptr_t gpa, const struct ept12_walk *w) {
    const struct nvmx_caps *caps = nc();
    uintptr_t hpa;
    uint32_t prot;
    uint8_t memtype;
    size_t level;
    if (!gpt_translate_leaf(w->gpa, &hpa, &prot, &memtype, &level)) {
        return 0;
    }
    if (vlapic_access_page(page_down(hpa))) {
        if (page_down(hpa) != n->apic_access02) {
            return 0;
        }
        n->ept02_apic = true;
    }
    if (level > w->level) {
        level = w->level;
    }
    if (level > caps->ept02_level_max) {
        level = caps->ept02_level_max;
    }
    uint64_t leaf = ept02_leaf(n, w, hpa, prot, memtype, level);
    if (leaf == 0) {
        return 0;
    }
    size_t top = EPTP_LEVELS(n->current02->eptp12) - 1;
    if (n->ept02_pages + 2 * top > ept02_budget) {
        ept02_drop_all(n);
        vmx_invept_all();
        vmx_write(VMCS_EPT_POINTER, ept02_pointer(n));
    }
    uint64_t *table = n->current02->root;
    for (size_t l = top; l > 0; l--) {
        size_t i = x86_level_index(gpa, l);
        uint64_t *slot = &table[i];
        if (l >= w->level) {
            table[512 + i] = w->entry[l];
        }
        bool is_table = (*slot & EPT_RIGHTS) != 0 && (*slot & EPT_LARGE) == 0;
        if (l <= level && !is_table) {
            *slot = l == level ? leaf : ept02_leaf(n, w, hpa, prot, memtype, l);
            pml_watch_add(n, slot, w);
            return *slot & (EPT_RIGHTS | EPT_SUPERVISOR_SHADOW_STACK | EPT_PAGING_WRITE);
        }
        if (!is_table) {
            *slot = (uint64_t)(uintptr_t)ept02_table(n) | EPT_RIGHTS;
        }
        table = (uint64_t *)(uintptr_t)(*slot & PTE_ADDRESS);
    }
    leaf = ept02_leaf(n, w, hpa, prot, memtype, 0);
    table[x86_level_index(gpa, 0)] = leaf;
    table[512 + x86_level_index(gpa, 0)] = w->entry[0];
    pml_watch_add(n, &table[x86_level_index(gpa, 0)], w);
    return leaf & (EPT_RIGHTS | EPT_SUPERVISOR_SHADOW_STACK | EPT_PAGING_WRITE);
}

// Takes out of a shadow of the guest's EPT what the guest changed since it was
// made: the entries made from guest entries that read differently now, and
// what they lead to. Entries the guest added have no shadow yet.
static void ept02_sync(struct nvmx *n, uint64_t *table, uintptr_t gpa12, size_t level) {
    const _Atomic(uint64_t) *guest = (const _Atomic(uint64_t) *)(uintptr_t)guest_mem_page(gpa12);
    const uint64_t *made_from = table + 512;
    for (size_t i = 0; i < 512; i++) {
        uint64_t e = table[i];
        if ((e & EPT_RIGHTS) == 0) {
            continue;
        }
        uint64_t now = guest == NULL
                     ? ~made_from[i]
                     : atomic_load_explicit(&guest[i], memory_order_relaxed);
        bool below = level > 0 && (e & EPT_LARGE) == 0;
        if (now != made_from[i]) {
            if (below) {
                ept02_free(n, (uint64_t *)(uintptr_t)(e & PTE_ADDRESS), level - 1);
            }
            table[i] = 0;
        } else if (below && (now & EPT_LARGE) == 0) {
            // Below a large page of the guest's, the shadow's tables split it:
            // its entry here covers them.
            ept02_sync(n, (uint64_t *)(uintptr_t)(e & PTE_ADDRESS), now & PTE_ADDRESS, level - 1);
        }
    }
}

static void ept02_sync_root(struct nvmx *n, struct ept02 *r) {
    ept02_sync(n, r->root, r->eptp12 & PTE_ADDRESS, EPTP_LEVELS(r->eptp12) - 1);
}

// An EPT violation of the guest's leaves nothing cached for the address it was
// for (SDM 325462-093 Vol. 3C, 31.4.3.1), which may map elsewhere once the
// guest has seen to it.
static void ept02_forget(struct nvmx *n, uintptr_t gpa) {
    if (n->current02 == NULL) {
        return;
    }
    uint64_t *table = n->current02->root;
    for (size_t l = EPTP_LEVELS(n->current02->eptp12); l-- > 0; ) {
        uint64_t *slot = &table[x86_level_index(gpa, l)];
        if ((*slot & EPT_RIGHTS) == 0) {
            return;
        }
        if (l == 0 || (*slot & EPT_LARGE) != 0) {
            *slot = 0;
            return;
        }
        table = (uint64_t *)(uintptr_t)(*slot & PTE_ADDRESS);
    }
}

// Whether EPT02's leaf rights allow the access, EPT02's tables allowing all
// (SDM 325462-093 Vol. 3C, 31.3.3.2).
static bool ept02_allows(const struct nvmx *n, uint64_t rights, uint64_t access) {
    if (supervisor_shadow_stack(get12(n, VMCS_EPT_POINTER), access)) {
        return (rights & EPT_R) != 0 && (rights & EPT_SUPERVISOR_SHADOW_STACK) != 0;
    }
    uint64_t fetch = (proc2_12(n) & PROC2_MBEC) != 0 && (access & EPT_QUAL_USER) != 0
                   ? EPT_XU
                   : EPT_X;
    return ((access & EPT_QUAL_READ) == 0 || (rights & EPT_R) != 0)
        && ((access & EPT_QUAL_WRITE) == 0 || paging_writable(n, access, rights, EPT_W, rights))
        && ((access & EPT_QUAL_FETCH) == 0 || (rights & fetch) != 0);
}

// The checks on the controls ReBIOS does not leave to the processor's on
// VMCS02 (SDM 325462-093 Vol. 3C, 29.2.1).
static bool controls_valid(const struct nvmx *n) {
    const struct nvmx_caps *caps = nc();
    uint64_t pin = get12(n, VMCS_PIN_CONTROLS);
    uint64_t proc = get12(n, VMCS_PROC_CONTROLS);
    uint64_t proc2 = (proc & PROC_SECONDARY_CONTROLS) != 0 ? get12(n, VMCS_PROC_CONTROLS2) : 0;
    uint64_t exit = get12(n, VMCS_EXIT_CONTROLS);
    if (!allowed(pin, caps->cap_true_pin)
     || !allowed(proc, caps->cap_true_proc)
     || !allowed(exit, caps->cap_true_exit)
     || !allowed(get12(n, VMCS_ENTRY_CONTROLS), caps->cap_true_entry)
     || ((proc & PROC_SECONDARY_CONTROLS) != 0 && !allowed(proc2, caps->cap_proc2))) {
        return false;
    }
    if ((exit2_12(n) & ~caps->cap_exit2) != 0 || (proc3_12(n) & ~caps->cap_proc3) != 0) {
        return false;
    }
    if (get12(n, VMCS_CR3_TARGET_COUNT) > caps->cr3_targets
     || ((pin & PIN_VIRTUAL_NMIS) != 0 && (pin & PIN_NMI_EXITING) == 0)
     || ((proc & PROC_NMI_WINDOW_EXITING) != 0 && (pin & PIN_VIRTUAL_NMIS) == 0)
     || ((exit & EXIT_SAVE_PREEMPTION_TIMER) != 0 && (pin & PIN_PREEMPTION_TIMER) == 0)) {
        return false;
    }
    // VMCS02 has addresses and a notification vector of the hypervisor's, and
    // exits on and acknowledges interrupts for it anyway.
    bool bad_threshold = (proc2 & PROC2_VIRT_INTR_DELIVERY) == 0
                      && (get12(n, VMCS_TPR_THRESHOLD) >> 4) != 0;
    if ((proc & PROC_TPR_SHADOW) != 0
     && (!valid_address(get12(n, VMCS_VIRTUAL_APIC_ADDR)) || bad_threshold)) {
        return false;
    }
    if ((proc2 & PROC2_VIRT_APIC_ACCESSES) != 0
     && !valid_address(get12(n, VMCS_APIC_ACCESS_ADDR))) {
        return false;
    }
    if ((proc2 & PROC2_EPT_VE) != 0 && !valid_address(get12(n, VMCS_VE_INFO_ADDR))) {
        return false;
    }
    if ((proc2 & PROC2_SPP) != 0
     && ((proc2 & PROC2_EPT) == 0 || !valid_address(get12(n, VMCS_SPPTP)))) {
        return false;
    }
    uint64_t proc3 = proc3_12(n);
    if ((proc3 & (PROC3_HLAT | PROC3_EPT_PAGING_WRITE | PROC3_GUEST_PAGING_VERIFY)) != 0
     && (proc2 & PROC2_EPT) == 0) {
        return false;
    }
    if ((proc3 & PROC3_HLAT) != 0) {
        uint64_t hlatp = get12(n, VMCS_HLATP);
        if ((hlatp & HLATP_RESERVED) != 0 || !valid_address(hlatp & PTE_ADDRESS)) {
            return false;
        }
    }
    // The table's address and that of its last entry (SDM 325462-093 Vol. 3C,
    // 28.2.1.1).
    if ((proc3 & PROC3_IPI_VIRT) != 0) {
        uint64_t table = get12(n, VMCS_PID_POINTER_TABLE);
        uint64_t last = table + 8 * get12(n, VMCS_LAST_PID_POINTER_INDEX);
        if ((table & 7) != 0 || (table >> caps->phys_width) != 0
         || (last >> caps->phys_width) != 0) {
            return false;
        }
    }
    if ((proc3_12(n) & PROC3_APIC_TIMER_VIRT) != 0
     && ((proc2 & PROC2_VIRT_INTR_DELIVERY) == 0 || (proc & PROC_RDTSC_EXITING) != 0
      || (get12(n, VMCS_VIRTUAL_TIMER_VECTOR) >> 8) != 0)) {
        return false;
    }
    if ((proc2 & PROC2_VIRT_INTR_DELIVERY) != 0 && (pin & PIN_EXT_INTR_EXITING) == 0) {
        return false;
    }
    if ((pin & PIN_POSTED_INTR) != 0) {
        uint64_t desc = get12(n, VMCS_POSTED_INTR_DESC);
        if ((proc2 & PROC2_VIRT_INTR_DELIVERY) == 0 || (exit & EXIT_ACK_INTR_ON_EXIT) == 0
         || (get12(n, VMCS_POSTED_INTR_NV) >> 8) != 0 || (desc & 0x3f) != 0
         || (desc >> caps->phys_width) != 0) {
            return false;
        }
    }
    if ((proc2 & PROC2_EPT) != 0) {
        if (!eptp_valid(get12(n, VMCS_EPT_POINTER))) {
            return false;
        }
    } else if ((proc2 & (PROC2_UNRESTRICTED_GUEST | PROC2_PML | PROC2_MBEC)) != 0) {
        return false;
    }
    if ((proc2 & PROC2_PML) != 0 && !valid_address(get12(n, VMCS_PML_ADDRESS))) {
        return false;
    }
    if ((proc2 & PROC2_VMCS_SHADOWING) != 0
     && (!valid_address(get12(n, VMCS_VMREAD_BITMAP))
      || !valid_address(get12(n, VMCS_VMWRITE_BITMAP)))) {
        return false;
    }
    if ((proc2 & PROC2_VMFUNC) != 0) {
        uint64_t functions = get12(n, VMCS_VMFUNC_CONTROLS);
        if ((functions & ~caps->cap_vmfunc) != 0
         || ((functions & VMFUNC_EPTP_SWITCHING) != 0
          && ((proc2 & PROC2_EPT) == 0 || !valid_address(get12(n, VMCS_EPTP_LIST))))) {
            return false;
        }
    }
    if ((proc2 & PROC2_VPID) != 0 && get12(n, VMCS_VPID) == 0) {
        return false;
    }
    // An injected event's nested-exception bit is for hardware exceptions,
    // with the nested-exception support of IA32_VMX_BASIC[58] (SDM 325462-093
    // Vol. 3C, 29.2.1.3), which the guest has only where it has FRED, also
    // where the processor takes it.
    uint64_t injected = get12(n, VMCS_ENTRY_INTR_INFO);
    if ((injected & INTR_INFO_VALID) != 0 && (injected & INTR_INFO_NESTED_EXCEPTION) != 0
     && ((caps->cap_basic & BASIC_NESTED_EXCEPTION) == 0
      || (injected & ((uint32_t)7 << 8)) != INTR_TYPE_HW_EXCEPTION)) {
        return false;
    }
    if ((proc & PROC_IO_BITMAPS) != 0) {
        uintptr_t a = get12(n, VMCS_IO_BITMAP_A);
        uintptr_t b = get12(n, VMCS_IO_BITMAP_B);
        if (!valid_address(a) || !valid_address(b)) {
            return false;
        }
    }
    if ((proc & PROC_MSR_BITMAPS) != 0) {
        uintptr_t bitmap = get12(n, VMCS_MSR_BITMAP);
        if (!valid_address(bitmap)) {
            return false;
        }
    }
    return msr_list_valid(get12(n, VMCS_EXIT_MSR_STORE_ADDR), get12(n, VMCS_EXIT_MSR_STORE_COUNT))
        && msr_list_valid(get12(n, VMCS_EXIT_MSR_LOAD_ADDR), get12(n, VMCS_EXIT_MSR_LOAD_COUNT))
        && msr_list_valid(get12(n, VMCS_ENTRY_MSR_LOAD_ADDR), get12(n, VMCS_ENTRY_MSR_LOAD_COUNT));
}

// The checks on the host state, the address-space size among them (SDM
// 325462-093 Vol. 3C, 29.2.2 to 29.2.4), which the exits of the guest's guest
// load into VMCS01.
static bool host_state_valid(struct vcpu *v, const struct nvmx *n) {
    const struct nvmx_caps *caps = nc();
    uint64_t exit = get12(n, VMCS_EXIT_CONTROLS);
    bool host64 = (exit & EXIT_HOST_ADDR_SPACE_SIZE) != 0;
    uint64_t cr0 = get12(n, VMCS_HOST_CR0);
    uint64_t cr3 = get12(n, VMCS_HOST_CR3);
    uint64_t cr4 = get12(n, VMCS_HOST_CR4);
    unsigned int width = cpuid(0x80000008, 0).eax & 0xff;
    // CR3 has LAM's bits where the processor has LAM (SDM 325462-093 Vol. 3A,
    // 4.4.1).
    if ((cpuid(7, 1).eax & CPUID_7_1_EAX_LAM) != 0) {
        cr3 &= ~(CR3_LAM_U57 | CR3_LAM_U48);
    }
    if ((cr0 & caps->cap_cr0_fixed0) != caps->cap_cr0_fixed0 || (cr0 & ~caps->cap_cr0_fixed1) != 0
     || (cr4 & caps->cap_cr4_fixed0) != caps->cap_cr4_fixed0 || (cr4 & ~caps->cap_cr4_fixed1) != 0
     || ((cr4 & CR4_CET) != 0 && (cr0 & CR0_WP) == 0) || (cr3 >> width) != 0) {
        return false;
    }
    static const uint16_t selectors[] = {
        VMCS_HOST_ES_SEL, VMCS_HOST_CS_SEL, VMCS_HOST_SS_SEL, VMCS_HOST_DS_SEL,
        VMCS_HOST_FS_SEL, VMCS_HOST_GS_SEL, VMCS_HOST_TR_SEL
    };
    for (size_t i = 0; i < ARRAY_COUNT(selectors); i++) {
        if ((get12(n, selectors[i]) & 7) != 0) {
            return false;
        }
    }
    if (get12(n, VMCS_HOST_CS_SEL) == 0 || get12(n, VMCS_HOST_TR_SEL) == 0
     || (!host64 && get12(n, VMCS_HOST_SS_SEL) == 0)) {
        return false;
    }
    uintptr_t rip = get12(n, VMCS_HOST_RIP);
    if (host64 != ((vcpu_efer(v) & EFER_LMA) != 0)) {
        return false;
    }
    if (host64) {
        if ((cr4 & CR4_PAE) == 0 || !canonical(rip)) {
            return false;
        }
    } else if ((get12(n, VMCS_ENTRY_CONTROLS) & ENTRY_IA32E_MODE_GUEST) != 0
            || (cr4 & (CR4_PCIDE | CR4_FRED)) != 0
            || (rip >> 32) != 0) {
        return false;
    }
    static const uint16_t bases[] = {
        VMCS_HOST_FS_BASE, VMCS_HOST_GS_BASE, VMCS_HOST_TR_BASE,
        VMCS_HOST_GDTR_BASE, VMCS_HOST_IDTR_BASE, VMCS_HOST_SYSENTER_ESP,
        VMCS_HOST_SYSENTER_EIP
    };
    for (size_t i = 0; i < ARRAY_COUNT(bases); i++) {
        if (!canonical(get12(n, bases[i]))) {
            return false;
        }
    }
    if ((exit & EXIT_LOAD_EFER) != 0) {
        uint64_t efer = get12(n, VMCS_HOST_EFER);
        bool lma = (efer & EFER_LMA) != 0;
        bool lme = (efer & EFER_LME) != 0;
        if ((efer & ~(uint64_t)(EFER_SCE | EFER_LME | EFER_LMA | EFER_NXE)) != 0 || lma != host64
         || lme != host64) {
            return false;
        }
    }
    if ((exit & EXIT_LOAD_CET_STATE) != 0) {
        uint64_t s_cet = get12(n, VMCS_HOST_S_CET);
        uint64_t ssp = get12(n, VMCS_HOST_SSP);
        // Canonical for a 64-bit host, else within 32 bits.
        bool widths = host64 ? canonical(s_cet) && canonical(ssp) : ((s_cet | ssp) >> 32) == 0;
        if (!s_cet_valid(s_cet) || (ssp & 3) != 0 || !widths
         || !canonical(get12(n, VMCS_HOST_INTR_SSP_TABLE))) {
            return false;
        }
    }
    if ((exit & EXIT_LOAD_PERF_GLOBAL_CTRL) != 0
     && !perf_global_valid(get12(n, VMCS_HOST_PERF_GLOBAL_CTRL))) {
        return false;
    }
    if ((exit2_12(n) & EXIT2_LOAD_FRED) != 0 && !fred_state_valid(n, VMCS_HOST_FRED)) {
        return false;
    }
    if ((exit & EXIT_LOAD_PKRS) != 0 && (get12(n, VMCS_HOST_PKRS) >> 32) != 0) {
        return false;
    }
    if ((exit2_12(n) & EXIT2_LOAD_SPEC_CTRL) != 0
     && !spec_ctrl_valid(get12(n, VMCS_HOST_SPEC_CTRL))) {
        return false;
    }
    return (exit & EXIT_LOAD_PAT) == 0 || x86_pat_valid(get12(n, VMCS_HOST_PAT));
}

// The MSRs a VMCS switches are the current VMCS's, the others as RDMSR and
// WRMSR have them.
static bool msr_read(struct vcpu *v, uint32_t msr, uint64_t *value) {
    // FRED's state is in VMCS02's fields while it is current, and else the
    // processor's.
    int fred = vmx_fred_switched() && v->nvmx->in_l2 ? fred_index(msr) : -1;
    if (fred >= 0) {
        *value = vmx_read(VMCS_GUEST_FRED + 2 * (uint32_t)fred);
        return true;
    }
    switch (msr) {
        case MSR_EFER: {
            *value = vmx_read(VMCS_GUEST_EFER);
            return true;
        }
        case MSR_IA32_PAT: {
            *value = vmx_read(VMCS_GUEST_PAT);
            return true;
        }
        case MSR_IA32_DEBUGCTL: {
            *value = vmx_read(VMCS_GUEST_DEBUGCTL);
            return true;
        }
        case MSR_IA32_SYSENTER_CS: {
            *value = vmx_read(VMCS_GUEST_SYSENTER_CS);
            return true;
        }
        case MSR_IA32_SYSENTER_ESP: {
            *value = vmx_read(VMCS_GUEST_SYSENTER_ESP);
            return true;
        }
        case MSR_IA32_SYSENTER_EIP: {
            *value = vmx_read(VMCS_GUEST_SYSENTER_EIP);
            return true;
        }
        case MSR_IA32_S_CET: {
            if (!vmx_cet_switched()) {
                return exit_msr_read(v, msr, value);
            }
            *value = vmx_read(VMCS_GUEST_S_CET);
            return true;
        }
        case MSR_IA32_INTERRUPT_SSP_TABLE_ADDR: {
            if (!vmx_cet_switched()) {
                return exit_msr_read(v, msr, value);
            }
            *value = vmx_read(VMCS_GUEST_INTR_SSP_TABLE);
            return true;
        }
        case MSR_IA32_PERF_GLOBAL_CTRL: {
            if (!vmx_perf_global_switched()) {
                return exit_msr_read(v, msr, value);
            }
            *value = vmx_read(VMCS_GUEST_PERF_GLOBAL_CTRL);
            return true;
        }
        default: {
            return exit_msr_read(v, msr, value);
        }
    }
}

static bool msr_write(struct vcpu *v, uint32_t msr, uint64_t value) {
    // A write in the hypervisor checks the value, which VMCS02's entry
    // overwrites.
    int fred = vmx_fred_switched() && v->nvmx->in_l2 ? fred_index(msr) : -1;
    if (fred >= 0) {
        if (!wrmsr_safe(msr, value)) {
            return false;
        }
        vmx_write(VMCS_GUEST_FRED + 2 * (uint32_t)fred, value);
        return true;
    }
    switch (msr) {
        case MSR_EFER: {
            // WRMSR leaves LMA alone, and takes the bits that CPUID shows the
            // guest.
            uint64_t old = vmx_read(VMCS_GUEST_EFER);
            if ((value & ~cpuid_efer_allowed(v)) != 0) {
                return false;
            }
            vmx_write(VMCS_GUEST_EFER, (value & ~(uint64_t)EFER_LMA) | (old & EFER_LMA));
            return true;
        }
        case MSR_IA32_PAT: {
            if (!x86_pat_valid(value)) {
                return false;
            }
            vmx_write(VMCS_GUEST_PAT, value);
            return true;
        }
        case MSR_IA32_DEBUGCTL: {
            vmx_write(VMCS_GUEST_DEBUGCTL, value);
            return true;
        }
        case MSR_IA32_SYSENTER_CS: {
            vmx_write(VMCS_GUEST_SYSENTER_CS, value & 0xffffffff);
            return true;
        }
        case MSR_IA32_SYSENTER_ESP: {
            vmx_write(VMCS_GUEST_SYSENTER_ESP, value);
            return true;
        }
        case MSR_IA32_SYSENTER_EIP: {
            vmx_write(VMCS_GUEST_SYSENTER_EIP, value);
            return true;
        }
        // A write in the hypervisor checks the value, which the next entry
        // overwrites.
        case MSR_IA32_S_CET: {
            if (!vmx_cet_switched()) {
                return exit_msr_write(v, msr, value);
            }
            if (!wrmsr_safe(msr, value)) {
                return false;
            }
            vmx_write(VMCS_GUEST_S_CET, value);
            return true;
        }
        case MSR_IA32_INTERRUPT_SSP_TABLE_ADDR: {
            if (!vmx_cet_switched()) {
                return exit_msr_write(v, msr, value);
            }
            if (!wrmsr_safe(msr, value)) {
                return false;
            }
            vmx_write(VMCS_GUEST_INTR_SSP_TABLE, value);
            return true;
        }
        case MSR_IA32_PERF_GLOBAL_CTRL: {
            if (!vmx_perf_global_switched()) {
                return exit_msr_write(v, msr, value);
            }
            if (!perf_global_valid(value)) {
                return false;
            }
            vmx_write(VMCS_GUEST_PERF_GLOBAL_CTRL, value);
            return true;
        }
        default: {
            return exit_msr_write(v, msr, value);
        }
    }
}

// The entries an MSR-load list may not name (SDM 325462-093 Vol. 3C, 29.4).
static bool msr_loadable(uint32_t msr, uint32_t reserved) {
    return reserved == 0 && msr != MSR_FS_BASE && msr != MSR_GS_BASE && (msr >> 8) != 8
        && msr != MSR_IA32_SMM_MONITOR_CTL;
}

// The number of the entry that failed, from 1, or 0; past IA32_VMX_MISC's
// maximum, as Linux 7.3.8's KVM has it.
static uint64_t load_msr_list(struct vcpu *v, uintptr_t address, size_t count) {
    for (size_t i = 0; i < count; i++) {
        const uint8_t *entry = msr_entry(address, i);
        if (i == MSR_LIST_MAX || entry == NULL) {
            return i + 1;
        }
        uint32_t msr = *(const volatile uint32_t *)entry;
        uint32_t reserved = *(const volatile uint32_t *)(entry + 4);
        uint64_t value = *(const volatile uint64_t *)(entry + 8);
        if (!msr_loadable(msr, reserved) || !msr_write(v, msr, value)) {
            return i + 1;
        }
    }
    return 0;
}

// IA32_TSC as it was at the exit, the rest as they are. Longer lists than
// IA32_VMX_MISC's maximum are undefined (SDM 325462-093 Vol. 3C, A.6).
static void store_msr_list(struct vcpu *v, uintptr_t address, size_t count, uint64_t tsc) {
    for (size_t i = 0; i < count && i < MSR_LIST_MAX; i++) {
        uint8_t *entry = msr_entry(address, i);
        if (entry == NULL) {
            continue;
        }
        uint32_t msr = *(volatile uint32_t *)entry;
        uint64_t value = 0;
        if (msr == MSR_IA32_TSC) {
            value = tsc;
        } else {
            msr_read(v, msr, &value);
        }
        *(volatile uint64_t *)(entry + 8) = value;
    }
}

static bool msr_list_has(uintptr_t address, size_t count, uint32_t msr) {
    for (size_t i = 0; i < count && i < MSR_LIST_MAX; i++) {
        const uint8_t *entry = msr_entry(address, i);
        if (entry != NULL && *(const volatile uint32_t *)entry == msr) {
            return true;
        }
    }
    return false;
}

// The guest's bit for an MSR up to 1FFFH in VMX's layout (SDM 325462-093 Vol.
// 3C, 27.6.9), in place of the hypervisor's.
static void guest_msr_bit(uint8_t *merged, const uint8_t *bitmap, uint32_t msr, bool write) {
    unsigned int bit = (write ? 0x800 * 8 : 0) + msr;
    uint8_t mask = (uint8_t)((uint32_t)1 << (bit % 8));
    merged[bit / 8] = (uint8_t)((merged[bit / 8] & ~mask) | (bitmap[bit / 8] & mask));
}

// The MSR bitmap of the guest's guest: where the guest has its own, that with
// the hypervisor's intercepts added, as either may want the exits.
static void merge_msr_bitmap(struct nvmx *n, uint64_t proc, uint64_t proc2) {
    if (n->msr_bitmap == NULL) {
        n->msr_bitmap = page_alloc(VMX_MSR_BITMAP_PAGES);
    }
    if ((proc & PROC_MSR_BITMAPS) == 0) {
        memset(n->msr_bitmap, 0xff, PAGE_SIZE);
        return;
    }
    const uint8_t *own_msr = (const uint8_t *)virt_msr_bitmap();
    const uint8_t *bitmap = guest_mem_page(get12(n, VMCS_MSR_BITMAP));
    for (size_t i = 0; i < PAGE_SIZE; i++) {
        n->msr_bitmap[i] = bitmap == NULL ? 0xff : bitmap[i] | own_msr[i];
    }
    // With the guest's APIC-timer virtualisation, its guest's accesses to
    // IA32_TSC_DEADLINE reach VMCS02, not the MSR (SDM 325462-093 Vol. 3C,
    // 28.3).
    if (bitmap != NULL && (proc3_12(n) & PROC3_APIC_TIMER_VIRT) != 0) {
        guest_msr_bit(n->msr_bitmap, bitmap, MSR_IA32_TSC_DEADLINE, false);
        guest_msr_bit(n->msr_bitmap, bitmap, MSR_IA32_TSC_DEADLINE, true);
    }
    // The base bitmap intercepts the x2APIC MSRs, for the guest's local APIC,
    // but for those whose accesses the processor virtualises for the guest
    // (SDM 325462-093 Vol. 3C, 32.5), as Linux 7.3.8's KVM has them.
    if (bitmap == NULL || (proc2 & PROC2_VIRT_X2APIC) == 0) {
        return;
    }
    if ((proc2 & PROC2_APIC_REG_VIRT) != 0) {
        memcpy(
            n->msr_bitmap + MSR_X2APIC_FIRST / 8, bitmap + MSR_X2APIC_FIRST / 8,
            (MSR_X2APIC_LAST + 1 - MSR_X2APIC_FIRST) / 8
        );
    }
    guest_msr_bit(n->msr_bitmap, bitmap, MSR_X2APIC_TPR, false);
    guest_msr_bit(n->msr_bitmap, bitmap, MSR_X2APIC_TPR, true);
    if ((proc2 & PROC2_VIRT_INTR_DELIVERY) != 0) {
        guest_msr_bit(n->msr_bitmap, bitmap, MSR_X2APIC_EOI, true);
        guest_msr_bit(n->msr_bitmap, bitmap, MSR_X2APIC_SELF_IPI, true);
    }
    if ((proc3_12(n) & PROC3_IPI_VIRT) != 0) {
        guest_msr_bit(n->msr_bitmap, bitmap, MSR_X2APIC_ICR, true);
    }
}

// What VMCS02 takes from VMCS01, read while that is the current one.
struct l1_values {
    uint64_t exit_controls;
    uint64_t entry_controls;
    uint64_t dr7;
    uint64_t debugctl;
    uint64_t pat;
    uint64_t efer;
    uint64_t bndcfgs;
    uint64_t perf_global_ctrl;
    uint64_t lbr_ctl;
    struct cet_state cet;
};

// The posted-interrupt descriptor's requests, then its notification
// information: ON, SN, and the notification vector in one dword, the
// destination in the next (SDM 325462-093 Vol. 3C, Table 32-2); and the
// virtual-APIC page's VIRR.
#define PID_NOTIFICATION 8
#define PID_ON ((uint32_t)1 << 0)
#define PID_SN ((uint32_t)1 << 1)
#define PID_VECTOR_SHIFT 16
#define PID_VECTOR_MASK ((uint32_t)0xff << PID_VECTOR_SHIFT)
#define PID_SIZE 64
#define VAPIC_IRR 0x200

// Posted-interrupt processing of what a descriptor holds, as the processor
// does it on a notification (SDM 325462-093 Vol. 3C, 32.6), with VMCS02
// current.
static void posted_process(struct nvmx *n, uint32_t *pid) {
    atomic_fetch_and_explicit(
        (_Atomic(uint32_t) *)&pid[PID_NOTIFICATION], ~PID_ON, memory_order_seq_cst
    );
    int highest = -1;
    for (size_t i = 0; i < 8; i++) {
        uint32_t bits = atomic_exchange_explicit(
            (_Atomic(uint32_t) *)&pid[i], 0, memory_order_seq_cst
        );
        if (bits != 0) {
            uint32_t *irr = (uint32_t *)(n->vapic + VAPIC_IRR + i * 0x10);
            atomic_fetch_or_explicit((_Atomic(uint32_t) *)irr, bits, memory_order_seq_cst);
            highest = (int)(i * 32 + 31) - __builtin_clz(bits);
        }
    }
    uint64_t status = vmx_read(VMCS_GUEST_INTR_STATUS);
    if (highest > (int)(status & 0xff)) {
        vmx_write(VMCS_GUEST_INTR_STATUS, (status & ~(uint64_t)0xff) | (uint64_t)highest);
    }
}

// IPI virtualisation of the guest's guests (SDM 325462-093 Vol. 3C, 32.1.6).
// The guest's PID-pointer tables hold its physical addresses, and its PIDs
// notifications with its vectors to its APIC IDs, which the processor cannot
// take as they are: VMCS02 has a shadow of the guest's table, whose entries
// name PIDs of the hypervisor's that stand for the guest's, made as the IPIs
// that the shadow lacks entries for exit. The shadow PID of the guest's own
// descriptor for the guest's guest a vCPU runs is VMCS02's descriptor while it
// runs, whose notifications the processor processes itself. The others notify
// the processor they reach on VLAPIC_KICK_VECTOR, and the hypervisor posts
// what they hold in the guest's PIDs, notifying as those ask, as the processor
// would have posted it there; so does a vCPU's exit to the guest, for what its
// guest's guest posted.
#define IPIV_ENTRIES 512
#define IPIV_SLOTS_PER_CPU 64
// Interrupt command bits that make the processor leave an IPI to an APIC-write
// VM exit (SDM 325462-093 Vol. 3C, 32.4.3.2, 32.5).
#define ICR_NOT_VIRTUALISED \
    ((uint32_t)0xfff00000 | (uint32_t)3 << 16 | (uint32_t)1 << 13 | ICR_PENDING \
   | ICR_SHORTHAND_MASK | ICR_LEVEL | ICR_LOGICAL | ICR_DELIVERY_MASK)

struct ipiv_table;

struct ipiv_slot {
    // The guest's PID it stands for, and where that is, else NULL where the
    // slot is free.
    uint64_t pid12;
    uint32_t *pid12_host;
    uint32_t *pid;
    // How many shadow tables' entries name it, and the processor whose VMCS02
    // has it as its descriptor, else NULL.
    uint32_t refs;
    struct cpu *live;
    // The processor it notifies, which software posting needs.
    struct cpu *notified;
    // The table that dropped it while in use, which frees it once out of use,
    // and whether it goes once what it holds is posted.
    struct ipiv_table *retired;
    bool dying;
};

struct ipiv_table {
    bool used;
    uint64_t table12;
    // Where the guest's table is, by page.
    uint8_t *pages12[2];
    uint64_t *entries;
    // The slot each entry names, and the entries made.
    struct ipiv_slot *slots[IPIV_ENTRIES];
    uint16_t filled[IPIV_ENTRIES];
    size_t filled_count;
    // The vCPUs whose guests' guests run with it, and the slots it waits for
    // that to end to free.
    uint32_t users;
    size_t retired_count;
};

// The tables, one for each vCPU's guest's guest, and the slots, those in use
// listed.
static struct spinlock ipiv_lock;
static struct ipiv_table *ipiv_tables;
static struct ipiv_slot *ipiv_slots;
static size_t ipiv_slot_count;
static struct ipiv_slot **ipiv_used;
static _Atomic(size_t) ipiv_used_count;
static bool ipiv_short_logged;
static bool ipiv_memory_logged;

static void ipiv_prepare(void) {
    if (ipiv_tables != NULL) {
        return;
    }
    ipiv_slot_count = smp_cpu_count() * IPIV_SLOTS_PER_CPU;
    ipiv_tables = kmalloc(smp_cpu_count() * sizeof(struct ipiv_table));
    ipiv_slots = kmalloc(ipiv_slot_count * sizeof(struct ipiv_slot));
    ipiv_used = kmalloc(ipiv_slot_count * sizeof(struct ipiv_slot *));
    uint8_t *pids = page_alloc(ipiv_slot_count * PID_SIZE / PAGE_SIZE);
    for (size_t i = 0; i < ipiv_slot_count; i++) {
        ipiv_slots[i].pid = (uint32_t *)(pids + i * PID_SIZE);
    }
}

// As the processor's local APIC reads a destination (SDM 325462-093 Vol. 3C,
// 32.1.6.2).
static uint32_t host_destination(const struct cpu *cpu) {
    return lapic_host_x2apic() ? cpu->apic_id : (cpu->apic_id << 8) & 0xff00;
}

// Where a shadow PID's notifications go, keeping its ON bit.
static void slot_notify(struct ipiv_slot *slot, struct cpu *cpu, uint8_t vector) {
    slot->notified = cpu;
    atomic_store_explicit(
        (_Atomic(uint32_t) *)&slot->pid[PID_NOTIFICATION + 1], host_destination(cpu),
        memory_order_seq_cst
    );
    _Atomic(uint32_t) *info = (_Atomic(uint32_t) *)&slot->pid[PID_NOTIFICATION];
    uint32_t old = atomic_load_explicit(info, memory_order_relaxed);
    for (;;) {
        uint32_t new = (old & ~PID_VECTOR_MASK) | (uint32_t)vector << PID_VECTOR_SHIFT;
        bool set = atomic_compare_exchange_strong_explicit(
            info, &old, new, memory_order_seq_cst, memory_order_relaxed
        );
        if (set) {
            return;
        }
    }
}

// Takes what a shadow PID holds, as processing it would; returns whether it
// held any.
static bool slot_take(struct ipiv_slot *slot, uint32_t bits[static 8]) {
    atomic_fetch_and_explicit(
        (_Atomic(uint32_t) *)&slot->pid[PID_NOTIFICATION], ~PID_ON, memory_order_seq_cst
    );
    bool any = false;
    for (size_t i = 0; i < 8; i++) {
        bits[i] = atomic_exchange_explicit(
            (_Atomic(uint32_t) *)&slot->pid[i], 0, memory_order_seq_cst
        );
        any = any || bits[i] != 0;
    }
    return any;
}

// Posts interrupts in one of the guest's PIDs, then reads its notification
// information and sets ON where both ON and SN were clear, and where it set
// ON, sends the notification as the vCPU's local APIC (SDM 325462-093 Vol. 3C,
// 32.1.6.1).
static void post12(struct vcpu *from, uint32_t *pid, const uint32_t bits[static 8]) {
    for (size_t i = 0; i < 8; i++) {
        if (bits[i] != 0) {
            atomic_fetch_or_explicit((_Atomic(uint32_t) *)&pid[i], bits[i], memory_order_seq_cst);
        }
    }
    _Atomic(uint64_t) *info = (_Atomic(uint64_t) *)&pid[PID_NOTIFICATION];
    uint64_t old = atomic_load_explicit(info, memory_order_relaxed);
    for (;;) {
        if ((old & (PID_ON | PID_SN)) != 0) {
            return;
        }
        bool set = atomic_compare_exchange_strong_explicit(
            info, &old, old | PID_ON, memory_order_seq_cst, memory_order_relaxed
        );
        if (set) {
            break;
        }
    }
    vlapic_notify(from, (uint32_t)(old >> 32), (uint8_t)(old >> PID_VECTOR_SHIFT));
}

static struct ipiv_slot *slot_find(uint64_t pid12) {
    size_t count = atomic_load_explicit(&ipiv_used_count, memory_order_relaxed);
    for (size_t i = 0; i < count; i++) {
        if (ipiv_used[i]->pid12 == pid12) {
            return ipiv_used[i];
        }
    }
    return NULL;
}

static struct ipiv_slot *slot_alloc(uint64_t pid12, uint32_t *pid12_host) {
    for (size_t i = 0; i < ipiv_slot_count; i++) {
        struct ipiv_slot *slot = &ipiv_slots[i];
        if (slot->pid12_host != NULL) {
            continue;
        }
        slot->pid12 = pid12;
        slot->pid12_host = pid12_host;
        slot_notify(slot, this_cpu(), VLAPIC_KICK_VECTOR);
        size_t count = atomic_load_explicit(&ipiv_used_count, memory_order_relaxed);
        ipiv_used[count] = slot;
        atomic_store_explicit(&ipiv_used_count, count + 1, memory_order_release);
        return slot;
    }
    if (!ipiv_short_logged) {
        ipiv_short_logged = true;
        printf(
            "Nested VMX: the shadow PIDs ran out, IPIs to more of the guest's guests exit to be "
            "virtualised\n"
        );
    }
    return NULL;
}

static void slot_free(struct ipiv_slot *slot) {
    size_t count = atomic_load_explicit(&ipiv_used_count, memory_order_relaxed);
    for (size_t i = 0; i < count; i++) {
        if (ipiv_used[i] == slot) {
            ipiv_used[i] = ipiv_used[count - 1];
            atomic_store_explicit(&ipiv_used_count, count - 1, memory_order_release);
            break;
        }
    }
    if (slot->retired != NULL) {
        slot->retired->retired_count--;
    }
    uint32_t *pid = slot->pid;
    memset(pid, 0, PID_SIZE);
    *slot = (struct ipiv_slot){ .pid = pid };
}

// A slot that nothing names any more, and that no processor can be posting in:
// freed, but once what it holds is posted, which its notification is on the
// way for.
static void slot_release(struct ipiv_slot *slot) {
    uint32_t info = atomic_load_explicit(
        (_Atomic(uint32_t) *)&slot->pid[PID_NOTIFICATION], memory_order_seq_cst
    );
    if ((info & PID_ON) != 0) {
        slot->dying = true;
    } else {
        slot_free(slot);
    }
}

// An entry of the shadow dropped: its slot goes where nothing names it any
// more, once no processor runs a guest's guest with the table.
static void table_drop(struct ipiv_table *t, size_t k) {
    size_t index = t->filled[k];
    struct ipiv_slot *slot = t->slots[index];
    atomic_store_explicit((_Atomic(uint64_t) *)&t->entries[index], 0, memory_order_seq_cst);
    t->slots[index] = NULL;
    t->filled[k] = t->filled[--t->filled_count];
    if (--slot->refs != 0 || slot->live != NULL) {
        return;
    }
    if (t->users == 0) {
        slot_release(slot);
    } else if (slot->retired == NULL) {
        slot->retired = t;
        t->retired_count++;
    }
}

// No processor runs a guest's guest with the table any more.
static void table_quiet(struct ipiv_table *t) {
    for (size_t i = atomic_load_explicit(&ipiv_used_count, memory_order_relaxed); i-- > 0; ) {
        struct ipiv_slot *slot = ipiv_used[i];
        if (slot->retired != t) {
            continue;
        }
        slot->retired = NULL;
        t->retired_count--;
        if (slot->refs == 0 && slot->live == NULL) {
            slot_release(slot);
        }
    }
}

// The guest's entry of a table, as the processor reads it, where its page is
// RAM.
static uint64_t entry12(const struct ipiv_table *t, size_t index) {
    size_t offset = (t->table12 & 0xfff) + 8 * index;
    const uint8_t *page = t->pages12[offset / PAGE_SIZE];
    if (page == NULL) {
        return 0;
    }
    return atomic_load_explicit(
        (const _Atomic(uint64_t) *)(page + offset % PAGE_SIZE), memory_order_seq_cst
    );
}

// The shadow of a guest's table, which another that no processor runs a
// guest's guest with gives way to.
static struct ipiv_table *table_for(uint64_t table12) {
    struct ipiv_table *spare = NULL;
    for (size_t i = 0; i < smp_cpu_count(); i++) {
        struct ipiv_table *t = &ipiv_tables[i];
        if (t->used && t->table12 == table12) {
            return t;
        }
        if (t->users == 0 && (spare == NULL || !t->used)) {
            spare = t;
        }
    }
    // Each vCPU holds one at most.
    if (spare == NULL) {
        panic("No shadow PID-pointer table is free\n");
    }
    while (spare->filled_count != 0) {
        table_drop(spare, spare->filled_count - 1);
    }
    if (spare->entries == NULL) {
        spare->entries = page_alloc(1);
    }
    spare->used = true;
    spare->table12 = table12;
    uintptr_t page = page_down(table12);
    spare->pages12[0] = guest_mem_page(page);
    spare->pages12[1] = guest_mem_page(page + PAGE_SIZE);
    return spare;
}

// The shadow gets the guest's entry, where a slot is free for its PID.
static void table_fill(struct ipiv_table *t, size_t index, uint64_t pid12, uint32_t *pid12_host) {
    if (t->slots[index] != NULL) {
        if (t->slots[index]->pid12 == pid12) {
            return;
        }
        for (size_t k = 0; k < t->filled_count; k++) {
            if (t->filled[k] == index) {
                table_drop(t, k);
                break;
            }
        }
    }
    struct ipiv_slot *slot = slot_find(pid12);
    if (slot == NULL) {
        slot = slot_alloc(pid12, pid12_host);
        if (slot == NULL) {
            return;
        }
    }
    slot->refs++;
    slot->dying = false;
    t->slots[index] = slot;
    t->filled[t->filled_count++] = (uint16_t)index;
    atomic_store_explicit(
        (_Atomic(uint64_t) *)&t->entries[index], (uint64_t)(uintptr_t)slot->pid | 1,
        memory_order_seq_cst
    );
}

// At an entry of the guest's guest: VMCS02 gets the shadow of the guest's
// table, whose entries the guest changed since dropped, and the shadow of its
// guest's descriptor as its own, where the guest's has no SN set.
static void ipiv_enter(struct nvmx *n) {
    struct cpu *cpu = this_cpu();
    spinlock_acquire(&ipiv_lock);
    ipiv_prepare();
    struct ipiv_table *t = table_for(get12(n, VMCS_PID_POINTER_TABLE));
    for (size_t k = t->filled_count; k-- > 0; ) {
        size_t index = t->filled[k];
        if (entry12(t, index) != (t->slots[index]->pid12 | 1)) {
            table_drop(t, k);
        }
    }
    t->users++;
    n->ipiv_table = t;
    uint32_t info = PID_SN;
    if (n->pid != NULL) {
        info = atomic_load_explicit(
            (_Atomic(uint32_t) *)&n->pid[PID_NOTIFICATION], memory_order_seq_cst
        );
    }
    if ((info & PID_SN) == 0) {
        struct ipiv_slot *slot = slot_find(get12(n, VMCS_POSTED_INTR_DESC));
        if (slot != NULL && slot->live == NULL) {
            // A slot in use is not one to free once its bits are posted.
            slot->dying = false;
            slot->live = cpu;
            slot_notify(slot, cpu, VLAPIC_NESTED_POSTED_VECTOR);
            n->ipiv_live = slot;
            vmx_write(VMCS_POSTED_INTR_DESC, (uint64_t)(uintptr_t)slot->pid);
        }
    }
    spinlock_release(&ipiv_lock);
    uint64_t last = get12(n, VMCS_LAST_PID_POINTER_INDEX);
    vmx_write(VMCS_PID_POINTER_TABLE, (uint64_t)(uintptr_t)t->entries);
    vmx_write(VMCS_LAST_PID_POINTER_INDEX, last < IPIV_ENTRIES ? last : IPIV_ENTRIES - 1);
}

// What the shadow PIDs that no VMCS02 has hold, posted in the guest's, a batch
// at a time as the lock allows posting none.
#define IPIV_BATCH 16

static void ipiv_forward(struct vcpu *from) {
    for (size_t passes = 0; passes <= ipiv_slot_count / IPIV_BATCH; passes++) {
        uint32_t bits[IPIV_BATCH][8];
        uint32_t *pids[IPIV_BATCH];
        size_t count = 0;
        spinlock_acquire(&ipiv_lock);
        size_t i = 0;
        while (i < atomic_load_explicit(&ipiv_used_count, memory_order_relaxed)
            && count < IPIV_BATCH) {
            struct ipiv_slot *slot = ipiv_used[i];
            uint32_t info = atomic_load_explicit(
                (_Atomic(uint32_t) *)&slot->pid[PID_NOTIFICATION], memory_order_seq_cst
            );
            if (slot->live == NULL && (info & PID_ON) != 0 && slot_take(slot, bits[count])) {
                pids[count++] = slot->pid12_host;
            }
            if (slot->dying) {
                slot_free(slot);
            } else {
                i++;
            }
        }
        spinlock_release(&ipiv_lock);
        for (size_t k = 0; k < count; k++) {
            post12(from, pids[k], bits[k]);
        }
        if (count < IPIV_BATCH) {
            return;
        }
    }
}

// At an exit to the guest: its guest's guest's descriptor is the guest's
// again, and what was posted in its shadow is processed, as before the exit,
// or posted in the guest's, as from the vCPU; where it starts again, without a
// vCPU, dropped.
static void ipiv_leave(struct vcpu *v, struct nvmx *n, bool entered) {
    if (n->ipiv_table == NULL) {
        return;
    }
    uint32_t bits[8];
    uint32_t *pid12 = NULL;
    spinlock_acquire(&ipiv_lock);
    struct ipiv_slot *slot = n->ipiv_live;
    if (slot != NULL) {
        n->ipiv_live = NULL;
        slot->live = NULL;
        slot_notify(slot, this_cpu(), VLAPIC_KICK_VECTOR);
        if (entered) {
            posted_process(n, slot->pid);
        } else if (slot_take(slot, bits)) {
            pid12 = slot->pid12_host;
        }
        if (slot->refs == 0) {
            slot_free(slot);
        }
    }
    struct ipiv_table *t = n->ipiv_table;
    n->ipiv_table = NULL;
    if (--t->users == 0 && t->retired_count != 0) {
        table_quiet(t);
    }
    spinlock_release(&ipiv_lock);
    if (v == NULL) {
        return;
    }
    if (pid12 != NULL) {
        post12(v, pid12, bits);
    }
    ipiv_forward(v);
}

// A notification of the guest's for the descriptor of its guest's guest, whose
// shadow VMCS02 has: what the guest posted moves there, as processing the
// guest's would take it.
static bool ipiv_moved(struct nvmx *n) {
    if (atomic_load_explicit(&ipiv_used_count, memory_order_relaxed) == 0) {
        return false;
    }
    spinlock_acquire(&ipiv_lock);
    struct ipiv_slot *slot = n->ipiv_live;
    if (slot == NULL) {
        spinlock_release(&ipiv_lock);
        return false;
    }
    uint32_t *pid12 = slot->pid12_host;
    atomic_fetch_and_explicit(
        (_Atomic(uint32_t) *)&pid12[PID_NOTIFICATION], ~PID_ON, memory_order_seq_cst
    );
    for (size_t i = 0; i < 8; i++) {
        uint32_t bits = atomic_exchange_explicit(
            (_Atomic(uint32_t) *)&pid12[i], 0, memory_order_seq_cst
        );
        if (bits != 0) {
            atomic_fetch_or_explicit(
                (_Atomic(uint32_t) *)&slot->pid[i], bits, memory_order_seq_cst
            );
        }
    }
    uint32_t info = atomic_fetch_or_explicit(
        (_Atomic(uint32_t) *)&slot->pid[PID_NOTIFICATION], PID_ON, memory_order_seq_cst
    );
    if ((info & PID_ON) == 0 && slot->live != this_cpu()) {
        lapic_send_ipi(slot->live->apic_id, ICR_DELIVERY_FIXED | VLAPIC_NESTED_POSTED_VECTOR);
    }
    spinlock_release(&ipiv_lock);
    return true;
}

// An APIC-write exit for 300H of the guest's guest: an IPI the processor would
// have virtualised with the guest's table, but the shadow lacks the entry for,
// gets it, and is posted as the processor would have; any other is the guest's
// (SDM 325462-093 Vol. 3C, 32.1.6.2, 32.4.3.2, 32.5).
static bool ipiv_exit(struct vcpu *v, struct nvmx *n) {
    const struct nvmx_caps *caps = nc();
    if (n->vapic == NULL || n->ipiv_table == NULL) {
        return false;
    }
    uint32_t low = *(volatile uint32_t *)(n->vapic + 0x300);
    uint32_t dest = (proc2_12(n) & PROC2_VIRT_APIC_ACCESSES) != 0
                  ? *(volatile uint32_t *)(n->vapic + 0x310) >> 24
                  : *(volatile uint32_t *)(n->vapic + 0x304);
    if ((low & ICR_NOT_VIRTUALISED) != 0 || (low & ICR_VECTOR_MASK) < 16
     || dest > get12(n, VMCS_LAST_PID_POINTER_INDEX)) {
        return false;
    }
    uint64_t gpa = get12(n, VMCS_PID_POINTER_TABLE) + 8 * (uint64_t)dest;
    const uint8_t *page = guest_mem_page(page_down(gpa));
    uint64_t entry = 0;
    if (page != NULL) {
        entry = atomic_load_explicit(
            (const _Atomic(uint64_t) *)(page + (gpa & 0xfff)), memory_order_seq_cst
        );
    }
    uint64_t pid12 = entry & ~(uint64_t)1;
    uint8_t *pid_page = guest_mem_page(page_down(pid12));
    if (page == NULL
     || ((entry & 0x3f) == 1 && (entry >> caps->phys_width) == 0 && pid_page == NULL)) {
        if (!ipiv_memory_logged) {
            ipiv_memory_logged = true;
            printf(
                "Nested VMX: an IPI's PID-pointer table entry or PID at %#llx is not RAM, its "
                "APIC-write exit is the guest's\n",
                (unsigned long long)(page == NULL ? gpa : pid12)
            );
        }
        return false;
    }
    if ((entry & 0x3f) != 1 || (entry >> caps->phys_width) != 0) {
        return false;
    }
    uint32_t *pid = (uint32_t *)(pid_page + (pid12 & 0xfff));
    if (dest < IPIV_ENTRIES) {
        spinlock_acquire(&ipiv_lock);
        table_fill(n->ipiv_table, dest, pid12, pid);
        spinlock_release(&ipiv_lock);
    }
    uint32_t bits[8] = { 0 };
    bits[(low & ICR_VECTOR_MASK) / 32] = (uint32_t)1 << (low % 32);
    post12(v, pid, bits);
    return true;
}

// The controls VMCS02 virtualises the local APIC with: the guest's, on its
// pages, but for the vector its posted interrupts' notifications reach the
// processor with.
struct apic_controls {
    uint64_t pin;
    uint64_t proc;
    uint64_t proc2;
};

static void apic_virtualisation(struct nvmx *n, struct apic_controls *c) {
    uint64_t pin = get12(n, VMCS_PIN_CONTROLS);
    uint64_t proc = get12(n, VMCS_PROC_CONTROLS);
    uint64_t proc2 = proc2_12(n);
    n->vapic = NULL;
    n->pid = NULL;
    n->apic_access02 = 0;
    int pi_vector = -1;
    if ((proc & PROC_TPR_SHADOW) != 0) {
        n->vapic = guest_mem_page(get12(n, VMCS_VIRTUAL_APIC_ADDR));
        // One the processor cannot take, to fail the entry.
        uintptr_t address = ~(uint64_t)0;
        if (n->vapic != NULL) {
            address = (uintptr_t)n->vapic;
        } else if ((proc & (PROC_CR8_LOAD_EXITING | PROC_CR8_STORE_EXITING))
                    == (PROC_CR8_LOAD_EXITING | PROC_CR8_STORE_EXITING)
                && (proc2
                  & (PROC2_VIRT_APIC_ACCESSES | PROC2_VIRT_X2APIC | PROC2_VIRT_INTR_DELIVERY))
                    == 0) {
            // Nothing uses the page then, which need not be RAM, as Linux
            // 7.3.8's KVM has it.
            c->proc &= ~(uint64_t)PROC_TPR_SHADOW;
        }
        vmx_write(VMCS_VIRTUAL_APIC_ADDR, address);
        vmx_write(VMCS_TPR_THRESHOLD, get12(n, VMCS_TPR_THRESHOLD));
    } else {
        // CR8 is the TPR of the guest's local APIC, which only the hypervisor
        // has.
        c->proc |= PROC_CR8_LOAD_EXITING | PROC_CR8_STORE_EXITING;
    }
    if ((proc2 & PROC2_VIRT_APIC_ACCESSES) != 0) {
        uintptr_t hpa;
        uint32_t prot;
        uint8_t memtype;
        n->apic_access02 = gpt_translate(get12(n, VMCS_APIC_ACCESS_ADDR), &hpa, &prot, &memtype)
                         ? hpa
                         : access_nowhere;
        vmx_write(VMCS_APIC_ACCESS_ADDR, n->apic_access02);
    } else if ((proc & PROC_TPR_SHADOW) == 0 && (proc2 & PROC2_EPT) == 0
            && vlapic_access_address() != 0) {
        // On the hypervisor's EPT, the guest's local APIC's page is the page
        // VMCS01 virtualises it on, which VMCS02 has every access to exit
        // from.
        c->proc2 |= PROC2_VIRT_APIC_ACCESSES;
        vmx_write(VMCS_APIC_ACCESS_ADDR, vlapic_access_address());
    }
    if (n->ept02_apic && !vlapic_access_page(n->apic_access02)) {
        ept02_drop_all(n);
        vmx_invept_all();
    }
    if ((proc2 & PROC2_VIRT_INTR_DELIVERY) != 0) {
        vmx_write(VMCS_GUEST_INTR_STATUS, get12(n, VMCS_GUEST_INTR_STATUS));
        for (size_t i = 0; i < 4; i++) {
            vmx_write(VMCS_EOI_EXIT0 + 2 * i, get12(n, VMCS_EOI_EXIT0 + 2 * i));
        }
    }
    if ((pin & PIN_POSTED_INTR) != 0) {
        uint64_t desc = get12(n, VMCS_POSTED_INTR_DESC);
        uint8_t *page = guest_mem_page(page_down(desc));
        if (page != NULL && n->vapic != NULL) {
            n->pid = (uint32_t *)(page + (desc & 0xfff));
            vmx_write(VMCS_POSTED_INTR_NV, VLAPIC_NESTED_POSTED_VECTOR);
            vmx_write(VMCS_POSTED_INTR_DESC, (uint64_t)(uintptr_t)n->pid);
            pi_vector = (int)get12(n, VMCS_POSTED_INTR_NV);
        } else {
            // Its notifications are the guest's interrupts then, as Linux
            // 7.3.8's KVM has it.
            c->pin &= ~(uint64_t)PIN_POSTED_INTR;
        }
    }
    atomic_store_explicit(&n->pi_vector, pi_vector, memory_order_seq_cst);
}

static void write_vmcs02(struct vcpu *v, struct nvmx *n, const struct l1_values *l1) {
    const struct nvmx_caps *caps = nc();
    uint64_t pin = get12(n, VMCS_PIN_CONTROLS);
    uint64_t proc = get12(n, VMCS_PROC_CONTROLS);
    uint64_t proc2 = (proc & PROC_SECONDARY_CONTROLS) != 0 ? get12(n, VMCS_PROC_CONTROLS2) : 0;
    uint64_t entry = get12(n, VMCS_ENTRY_CONTROLS);

    merge_msr_bitmap(n, proc, proc2);
    // The hypervisor takes the interrupts and NMIs, as it does for the guest.
    // The processor consults the guest's I/O bitmaps at each access (SDM
    // 325462-093 Vol. 3C, 27.6.4), which may change meanwhile: every access
    // exits, to have them read then.
    struct apic_controls c = {
        .pin = pin | PIN_EXT_INTR_EXITING | PIN_NMI_EXITING | PIN_VIRTUAL_NMIS,
        .proc = (proc & ~(uint64_t)PROC_IO_BITMAPS) | PROC_UNCOND_IO_EXITING | PROC_MSR_BITMAPS
              | PROC_SECONDARY_CONTROLS | PROC_TSC_OFFSETTING,
        // EPT02's dirty flags are not the guest's: its walks log for it. The
        // guest's shadow VMCS is in its own format, which the hypervisor
        // reads.
        .proc2 = (proc2 & ~(uint64_t)(PROC2_PML | PROC2_VMCS_SHADOWING | PROC2_EPT_VE)) | PROC2_EPT
    };
    if (!tsc_scaled(n)) {
        c.proc2 &= ~(uint64_t)PROC2_TSC_SCALING;
    }
    // The guest's guest's trace output goes through EPT02, into its own
    // memory.
    if (vmx_pt_passthrough()) {
        c.proc2 |= PROC2_PT_USE_GPA;
        if (vmx_secondary_allowed(PROC2_CONCEAL_VMX_FROM_PT)) {
            c.proc2 |= PROC2_CONCEAL_VMX_FROM_PT;
        }
    }
    apic_virtualisation(n, &c);
    vmx_write(VMCS_PIN_CONTROLS, c.pin);
    vmx_write(VMCS_PROC_CONTROLS, c.proc);
    vmx_write(VMCS_PROC_CONTROLS2, c.proc2);
    // The guest's instruction timeout, whose exits are its own (SDM 325462-093
    // Vol. 3C, 27.6.24 and 28.2).
    if ((proc2 & PROC2_INSTRUCTION_TIMEOUT) != 0) {
        vmx_write(VMCS_INSTRUCTION_TIMEOUT, get12(n, VMCS_INSTRUCTION_TIMEOUT));
    }
    // The guest's MSR-list instructions run as its guest's, against VMCS02's
    // MSR bitmap, and its virtualisation of IA32_SPEC_CTRL with its own mask
    // and shadow, which the processor's WRMSRs write.
    if (caps->cap_proc3 != 0) {
        vmx_write(VMCS_TERTIARY_CONTROLS, proc3_12(n));
    }
    if ((proc3_12(n) & PROC3_SPEC_CTRL_VIRT) != 0) {
        vmx_write(VMCS_SPEC_CTRL_MASK, get12(n, VMCS_SPEC_CTRL_MASK));
        vmx_write(VMCS_SPEC_CTRL_SHADOW, get12(n, VMCS_SPEC_CTRL_SHADOW));
    }
    // Its sub-page write permissions, through VMCS02's shadow of its SPP
    // table, which a new table starts again.
    if ((proc2 & PROC2_SPP) != 0) {
        if (get12(n, VMCS_SPPTP) != n->sppt12) {
            n->sppt12 = get12(n, VMCS_SPPTP);
            sppt02_clear(n);
            vmx_invept_all();
        }
        vmx_write(VMCS_SPPTP, (uint64_t)(uintptr_t)sppt02_root(n));
    }
    // Its HLAT paging, whose structures are its guest's, as EPT02 reaches
    // them.
    if ((proc3_12(n) & PROC3_HLAT) != 0) {
        vmx_write(VMCS_HLATP, get12(n, VMCS_HLATP));
        vmx_write(VMCS_HLAT_PREFIX_SIZE, get12(n, VMCS_HLAT_PREFIX_SIZE));
    }
    // Its IPI virtualisation, through VMCS02's shadow of its PID-pointer
    // table.
    if ((proc3_12(n) & PROC3_IPI_VIRT) != 0) {
        ipiv_enter(n);
    }
    // And its APIC-timer virtualisation, whose guest deadline is by the TSC
    // the guest reads, offset from the processor's.
    if ((caps->cap_proc3 & PROC3_APIC_TIMER_VIRT) != 0) {
        uint64_t deadline = 0;
        if ((proc3_12(n) & PROC3_APIC_TIMER_VIRT) != 0) {
            deadline = get12(n, VMCS_GUEST_DEADLINE);
            if (deadline != 0) {
                deadline -= v->tsc_offset;
                deadline = deadline != 0 ? deadline : 1;
            }
            vmx_write(VMCS_VIRTUAL_TIMER_VECTOR, get12(n, VMCS_VIRTUAL_TIMER_VECTOR));
            vmx_write(VMCS_GUEST_DEADLINE_SHADOW, get12(n, VMCS_GUEST_DEADLINE_SHADOW));
        }
        vmx_write(VMCS_GUEST_DEADLINE, deadline);
    }
    // VMCS02 loads and saves the guest's guest's FRED state, which is the
    // guest's own in VMCS01's.
    uint64_t exit_controls = l1->exit_controls;
    uint64_t entry_controls = (l1->entry_controls & ~(uint64_t)ENTRY_IA32E_MODE_GUEST)
                            | (entry & ENTRY_IA32E_MODE_GUEST);
    // The guest's prematurely busy shadow stack control marks its guest's
    // exits as the processor's (SDM 325462-093 Vol. 3C, 28.4.3).
    uint64_t exit2 = exit2_12(n) & EXIT2_PREMATURELY_BUSY_SS;
    if (vmx_fred_switched()) {
        entry_controls |= ENTRY_LOAD_FRED;
        exit2 |= EXIT2_SAVE_FRED;
    }
    if (exit2 != 0) {
        exit_controls |= EXIT_ACTIVATE_SECONDARY;
        vmx_write(VMCS_EXIT_CONTROLS2, exit2);
    }
    // VMCS02 runs the guest's guest with the IA32_LBR_CTL its entry loads, or
    // the guest's own, and its exits clear it, as VMCS01's do.
    if (vmx_lbr_switched()) {
        bool loaded = (entry & ENTRY_LOAD_LBR_CTL) != 0;
        vmx_write(VMCS_GUEST_LBR_CTL, loaded ? get12(n, VMCS_GUEST_LBR_CTL) : l1->lbr_ctl);
    }
    // Likewise its guest's IA32_PKRS, which the processor checks and every
    // VMCS02 exit saves (SDM 325462-093 Vol. 3C, 29.3.1.1 and 30.3.1).
    if (vmx_pkrs_switched()) {
        entry_controls |= ENTRY_LOAD_PKRS;
        bool loaded = (entry & ENTRY_LOAD_PKRS) != 0;
        vmx_write(VMCS_GUEST_PKRS, loaded ? get12(n, VMCS_GUEST_PKRS) : rdmsr(MSR_IA32_PKRS));
    }
    if (vmx_spec_ctrl_switched()) {
        entry_controls |= ENTRY_LOAD_SPEC_CTRL;
        bool loaded = (entry & ENTRY_LOAD_SPEC_CTRL) != 0;
        uint64_t spec_ctrl = loaded ? get12(n, VMCS_GUEST_SPEC_CTRL) : rdmsr(MSR_IA32_SPEC_CTRL);
        vmx_write(VMCS_GUEST_SPEC_CTRL, spec_ctrl);
    }
    // Likewise UINV.
    if (vmx_uinv_switched()) {
        entry_controls |= ENTRY_LOAD_UINV;
        bool loaded = (entry & ENTRY_LOAD_UINV) != 0;
        uint64_t uinv = (rdmsr(MSR_IA32_UINTR_MISC) & UINTR_MISC_UINV) >> 32;
        vmx_write(VMCS_GUEST_UINV, loaded ? get12(n, VMCS_GUEST_UINV) : uinv);
    }
    vmx_write(VMCS_EXIT_CONTROLS, exit_controls);
    vmx_write(VMCS_ENTRY_CONTROLS, entry_controls);
    for (size_t i = 0; i < ARRAY_COUNT(control_fields); i++) {
        vmx_write(control_fields[i], get12(n, control_fields[i]));
    }
    // The CR4 bits of features the guest does not get are the hypervisor's in
    // its guest too: their writes exit, and read as 0 where the guest's mask
    // leaves them.
    uint64_t hidden = ~cpuid_cr4_allowed() & ~(uint64_t)CR4_VMXE;
    uint64_t cr4_mask = get12(n, VMCS_CR4_MASK);
    vmx_write(VMCS_CR4_MASK, cr4_mask | hidden);
    vmx_write(VMCS_CR4_SHADOW, get12(n, VMCS_CR4_SHADOW) & ~(hidden & ~cr4_mask));
    for (size_t i = 0; i < caps->cr3_targets; i++) {
        vmx_write(VMCS_CR3_TARGET0 + 2 * i, get12(n, VMCS_CR3_TARGET0 + 2 * i));
    }
    // The offset is nvmx_tsc_offset()'s, which vmx_run() writes before each
    // entry.
    if (tsc_scaled(n)) {
        vmx_write(VMCS_TSC_MULTIPLIER, get12(n, VMCS_TSC_MULTIPLIER));
    }
    if ((proc2 & PROC2_PAUSE_LOOP_EXITING) != 0) {
        vmx_write(VMCS_PLE_GAP, get12(n, VMCS_PLE_GAP));
        vmx_write(VMCS_PLE_WINDOW, get12(n, VMCS_PLE_WINDOW));
    }
    // VMCS01's own bitmap has nothing for VMCS02's to add.
    if ((proc2 & PROC2_XSAVES) != 0) {
        vmx_write(VMCS_XSS_EXIT_BITMAP, get12(n, VMCS_XSS_EXIT_BITMAP));
    }
    // The guest's VM functions all exit, for the hypervisor to carry out.
    if ((proc2 & PROC2_VMFUNC) != 0) {
        vmx_write(VMCS_VMFUNC_CONTROLS, 0);
    }
    vmx_write(VMCS_MSR_BITMAP, (uint64_t)(uintptr_t)n->msr_bitmap);
    n->tsc_stored = msr_list_has(
        get12(n, VMCS_EXIT_MSR_STORE_ADDR), get12(n, VMCS_EXIT_MSR_STORE_COUNT), MSR_IA32_TSC
    );
    n->tsc_store[0] = MSR_IA32_TSC;
    vmx_write(VMCS_EXIT_MSR_STORE_ADDR, (uint64_t)(uintptr_t)n->tsc_store);
    vmx_write(VMCS_EXIT_MSR_STORE_COUNT, n->tsc_stored ? 1 : 0);
    vmx_write(VMCS_EXIT_MSR_LOAD_COUNT, 0);
    vmx_write(VMCS_ENTRY_MSR_LOAD_COUNT, 0);
    vmx_write(VMCS_LINK_POINTER, ~(uint64_t)0);
    // EPT02 shadows the guest's EPT where it has one, else the guest's guest
    // runs on the hypervisor's EPT as the guest does.
    vmx_load_gpt_root(v);
    // Without VPIDs of the guest's, the processor drops the guest's guest's
    // translations with each entry and exit, as VPID 0's; VPID02 holds those
    // of one of the guest's VPIDs at a time.
    if ((proc2 & PROC2_VPID) != 0) {
        uint16_t vpid = (uint16_t)get12(n, VMCS_VPID);
        vmx_write(VMCS_VPID, VPID02);
        if (vpid != n->vpid12) {
            vmx_invvpid(1, VPID02, 0);
            n->vpid12 = vpid;
        }
    }

    for (size_t i = 0; i < ARRAY_COUNT(guest_fields); i++) {
        vmx_write(guest_fields[i], get12(n, guest_fields[i]));
    }
    // What entries load without the controls for it (SDM 325462-093 Vol. 3C,
    // 29.3.2.1).
    bool debug = (entry & ENTRY_LOAD_DEBUG_CONTROLS) != 0;
    vmx_write(VMCS_GUEST_DR7, debug ? get12(n, VMCS_GUEST_DR7) : l1->dr7);
    vmx_write(VMCS_GUEST_DEBUGCTL, debug ? get12(n, VMCS_GUEST_DEBUGCTL) : l1->debugctl);
    vmx_write(VMCS_GUEST_PAT, (entry & ENTRY_LOAD_PAT) != 0 ? get12(n, VMCS_GUEST_PAT) : l1->pat);
    // The guest's guest runs with the IA32_BNDCFGS its entry loads, or the
    // guest's own, which the processor checks (SDM 325462-093 Vol. 3C,
    // 29.3.1.1 and 29.3.2.1).
    if (vmx_mpx_passthrough()) {
        bool loaded = (entry & ENTRY_LOAD_BNDCFGS) != 0;
        vmx_write(VMCS_GUEST_BNDCFGS, loaded ? get12(n, VMCS_GUEST_BNDCFGS) : l1->bndcfgs);
    }
    if (vmx_perf_global_switched()) {
        uint64_t perf = (entry & ENTRY_LOAD_PERF_GLOBAL_CTRL) != 0
                      ? get12(n, VMCS_GUEST_PERF_GLOBAL_CTRL)
                      : l1->perf_global_ctrl;
        vmx_write(VMCS_GUEST_PERF_GLOBAL_CTRL, perf);
    }
    if (vmx_cet_switched()) {
        struct cet_state cet = l1->cet;
        if ((entry & ENTRY_LOAD_CET_STATE) != 0) {
            cet.s_cet = get12(n, VMCS_GUEST_S_CET);
            cet.ssp = get12(n, VMCS_GUEST_SSP);
            cet.ssp_table = get12(n, VMCS_GUEST_INTR_SSP_TABLE);
        }
        cet_write(&cet);
    }
    // The guest's guest's FRED state is what the entry loads, or else the
    // guest's own, which the processor holds (SDM 325462-093 Vol. 3C,
    // 29.3.2.1); the event data goes with the event it injects.
    if (vmx_fred_switched()) {
        for (size_t i = 0; i < VMCS_FRED_FIELDS; i++) {
            uint32_t field = VMCS_GUEST_FRED + 2 * (uint32_t)i;
            bool loaded = (entry & ENTRY_LOAD_FRED) != 0;
            vmx_write(field, loaded ? get12(n, field) : rdmsr(fred_msrs[i]));
        }
        vmx_write(VMCS_INJECTED_EVENT_DATA, get12(n, VMCS_INJECTED_EVENT_DATA));
    }
    uint64_t efer = get12(n, VMCS_GUEST_EFER);
    if ((entry & ENTRY_LOAD_EFER) == 0) {
        efer = l1->efer & ~(uint64_t)(EFER_LMA | EFER_LME);
        if ((entry & ENTRY_IA32E_MODE_GUEST) != 0) {
            efer |= EFER_LMA;
            if ((get12(n, VMCS_GUEST_CR0) & CR0_PG) != 0) {
                efer |= EFER_LME;
            }
        }
    }
    vmx_write(VMCS_GUEST_EFER, efer);
    // The processor takes PAE paging's PDPTEs from VMCS02, which has EPT: the
    // guest's own with its EPT, else what CR3 points to (SDM 325462-093 Vol.
    // 3C, 29.3.2.4).
    vmx_write(VMCS_GUEST_CR3, get12(n, VMCS_GUEST_CR3));
    if ((proc2 & PROC2_EPT) != 0) {
        for (size_t i = 0; i < 4; i++) {
            vmx_write(VMCS_GUEST_PDPTE0 + 2 * i, get12(n, VMCS_GUEST_PDPTE0 + 2 * i));
        }
    } else {
        vmx_load_guest_pdptes();
    }
}

static void save_l2_state(struct nvmx *n) {
    for (size_t i = 0; i < ARRAY_COUNT(guest_fields); i++) {
        set12(n, guest_fields[i], vmx_read(guest_fields[i]));
    }
    uint64_t exit = get12(n, VMCS_EXIT_CONTROLS);
    if ((exit & EXIT_SAVE_DEBUG_CONTROLS) != 0) {
        set12(n, VMCS_GUEST_DR7, vmx_read(VMCS_GUEST_DR7));
        set12(n, VMCS_GUEST_DEBUGCTL, vmx_read(VMCS_GUEST_DEBUGCTL));
    }
    if ((exit & EXIT_SAVE_PAT) != 0) {
        set12(n, VMCS_GUEST_PAT, vmx_read(VMCS_GUEST_PAT));
    }
    if ((exit & EXIT_SAVE_PERF_GLOBAL_CTRL) != 0) {
        set12(n, VMCS_GUEST_PERF_GLOBAL_CTRL, vmx_read(VMCS_GUEST_PERF_GLOBAL_CTRL));
    }
    if ((exit2_12(n) & EXIT2_SAVE_FRED) != 0) {
        for (size_t i = 0; i < VMCS_FRED_FIELDS; i++) {
            uint32_t field = VMCS_GUEST_FRED + 2 * (uint32_t)i;
            set12(n, field, vmx_read(field));
        }
    }
    // Whatever the controls, where the processor has the one that loads it
    // (SDM 325462-093 Vol. 3C, 30.3.1 and 30.3.3).
    if (vmx_cet_switched()) {
        struct cet_state cet = cet_read();
        set12(n, VMCS_GUEST_S_CET, cet.s_cet);
        set12(n, VMCS_GUEST_SSP, cet.ssp);
        set12(n, VMCS_GUEST_INTR_SSP_TABLE, cet.ssp_table);
    }
    if (vmx_pkrs_switched()) {
        set12(n, VMCS_GUEST_PKRS, vmx_read(VMCS_GUEST_PKRS));
    }
    if (vmx_lbr_switched()) {
        set12(n, VMCS_GUEST_LBR_CTL, vmx_read(VMCS_GUEST_LBR_CTL));
    }
    if (vmx_mpx_passthrough()) {
        set12(n, VMCS_GUEST_BNDCFGS, vmx_read(VMCS_GUEST_BNDCFGS));
    }
    if (vmx_uinv_switched()) {
        set12(n, VMCS_GUEST_UINV, vmx_read(VMCS_GUEST_UINV));
    }
    if (vmx_spec_ctrl_switched()) {
        set12(n, VMCS_GUEST_SPEC_CTRL, vmx_read(VMCS_GUEST_SPEC_CTRL));
    }
    if ((proc3_12(n) & PROC3_SPEC_CTRL_VIRT) != 0) {
        set12(n, VMCS_SPEC_CTRL_SHADOW, vmx_read(VMCS_SPEC_CTRL_SHADOW));
    }
    uint64_t efer = vmx_read(VMCS_GUEST_EFER);
    if ((exit & EXIT_SAVE_EFER) != 0) {
        set12(n, VMCS_GUEST_EFER, efer);
    }
    // SDM 325462-093 Vol. 3C, 30.3.4.
    if (ept12(n)) {
        for (size_t i = 0; i < 4; i++) {
            set12(n, VMCS_GUEST_PDPTE0 + 2 * i, vmx_read(VMCS_GUEST_PDPTE0 + 2 * i));
        }
    }
    if ((proc2_12(n) & PROC2_VIRT_INTR_DELIVERY) != 0) {
        set12(n, VMCS_GUEST_INTR_STATUS, vmx_read(VMCS_GUEST_INTR_STATUS));
    }
    // As IA32_VMX_MISC bit 5 has it.
    uint64_t entry = get12(n, VMCS_ENTRY_CONTROLS) & ~(uint64_t)ENTRY_IA32E_MODE_GUEST;
    set12(n, VMCS_ENTRY_CONTROLS, entry | ((efer & EFER_LMA) != 0 ? ENTRY_IA32E_MODE_GUEST : 0));
}

static struct vcpu_segment host_segment(
    const struct nvmx *n,
    uint32_t selector_field,
    uint32_t attrib,
    uintptr_t base
) {
    struct vcpu_segment seg = {
        .selector = (uint16_t)get12(n, selector_field),
        .attrib = attrib,
        .limit = 0xffffffff,
        .base = base
    };
    if (seg.selector == 0) {
        seg.attrib = VCPU_SEG_UNUSABLE;
    }
    return seg;
}

// SDM 325462-093 Vol. 3C, 30.5.
static void load_l1_host_state(struct vcpu *v, struct nvmx *n, bool nmi) {
    uint64_t exit = get12(n, VMCS_EXIT_CONTROLS);
    bool host64 = (exit & EXIT_HOST_ADDR_SPACE_SIZE) != 0;
    uint64_t nmi_blocked = vmx_read(VMCS_GUEST_INTERRUPTIBILITY) & INTERRUPTIBILITY_NMI;

    struct vcpu_mode mode;
    // The bits a VM exit leaves alone.
    uint64_t kept = CR0_ET | CR0_CD | CR0_NW | (uint64_t)0xffffffff00000000 | (uint64_t)0x1ff80000
                  | (uint64_t)0x20000 | (uint64_t)0xffc0;
    mode.cr0 = (vcpu_cr0(v) & kept) | (get12(n, VMCS_HOST_CR0) & ~kept);
    mode.cr4 = get12(n, VMCS_HOST_CR4);
    if (host64) {
        mode.cr4 |= CR4_PAE;
    } else {
        mode.cr4 &= ~(uint64_t)CR4_PCIDE;
    }
    mode.cr3 = get12(n, VMCS_HOST_CR3);
    mode.efer = (exit & EXIT_LOAD_EFER) != 0 ? get12(n, VMCS_HOST_EFER) : vcpu_efer(v);
    mode.efer &= ~(uint64_t)(EFER_LMA | EFER_LME);
    if (host64) {
        mode.efer |= EFER_LMA | EFER_LME;
    }
    mode.rflags = RFLAGS_FIXED;

    uint32_t code = 0x9b | ((uint32_t)1 << 11) | (host64 ? VCPU_SEG_L : VCPU_SEG_DB);
    uint32_t data = 0x93 | ((uint32_t)1 << 11) | VCPU_SEG_DB;
    mode.segs[VCPU_SEG_CS] = host_segment(n, VMCS_HOST_CS_SEL, code, 0);
    mode.segs[VCPU_SEG_SS] = host_segment(n, VMCS_HOST_SS_SEL, data, 0);
    mode.segs[VCPU_SEG_DS] = host_segment(n, VMCS_HOST_DS_SEL, data, 0);
    mode.segs[VCPU_SEG_ES] = host_segment(n, VMCS_HOST_ES_SEL, data, 0);
    mode.segs[VCPU_SEG_FS] = host_segment(n, VMCS_HOST_FS_SEL, data, get12(n, VMCS_HOST_FS_BASE));
    mode.segs[VCPU_SEG_GS] = host_segment(n, VMCS_HOST_GS_SEL, data, get12(n, VMCS_HOST_GS_BASE));
    // 64-bit mode uses FS and GS bases however unusable.
    mode.segs[VCPU_SEG_FS].base = get12(n, VMCS_HOST_FS_BASE);
    mode.segs[VCPU_SEG_GS].base = get12(n, VMCS_HOST_GS_BASE);
    mode.segs[VCPU_SEG_TR] = (struct vcpu_segment){
        .selector = (uint16_t)get12(n, VMCS_HOST_TR_SEL),
        .attrib = 0x8b,
        .limit = 0x67,
        .base = get12(n, VMCS_HOST_TR_BASE)
    };
    mode.segs[VCPU_SEG_LDTR] = (struct vcpu_segment){ .attrib = VCPU_SEG_UNUSABLE };
    mode.segs[VCPU_SEG_GDTR] = (struct vcpu_segment){
        .limit = 0xffff, .base = get12(n, VMCS_HOST_GDTR_BASE)
    };
    mode.segs[VCPU_SEG_IDTR] = (struct vcpu_segment){
        .limit = 0xffff, .base = get12(n, VMCS_HOST_IDTR_BASE)
    };
    vcpu_load_mode(v, &mode);
    vmx_load_guest_cr3(mode.cr3, false);

    vcpu_set_rip(v, get12(n, VMCS_HOST_RIP));
    vcpu_set_rsp(v, get12(n, VMCS_HOST_RSP));
    vmx_write(VMCS_GUEST_DR7, 0x400);
    vmx_write(VMCS_GUEST_DEBUGCTL, 0);
    vmx_write(VMCS_GUEST_SYSENTER_CS, get12(n, VMCS_HOST_SYSENTER_CS));
    vmx_write(VMCS_GUEST_SYSENTER_ESP, get12(n, VMCS_HOST_SYSENTER_ESP));
    vmx_write(VMCS_GUEST_SYSENTER_EIP, get12(n, VMCS_HOST_SYSENTER_EIP));
    if ((exit & EXIT_LOAD_PAT) != 0) {
        vmx_write(VMCS_GUEST_PAT, get12(n, VMCS_HOST_PAT));
    }
    if ((exit & EXIT_LOAD_PERF_GLOBAL_CTRL) != 0) {
        vmx_write(VMCS_GUEST_PERF_GLOBAL_CTRL, get12(n, VMCS_HOST_PERF_GLOBAL_CTRL));
    }
    // The guest's FRED state is the processor's, which keeps its guest's but
    // where the exit loads it.
    if ((exit2_12(n) & EXIT2_LOAD_FRED) != 0) {
        for (size_t i = 0; i < VMCS_FRED_FIELDS; i++) {
            wrmsr(fred_msrs[i], get12(n, VMCS_HOST_FRED + 2 * (uint32_t)i));
        }
    }
    if ((exit & EXIT_LOAD_CET_STATE) != 0) {
        struct cet_state cet = {
            get12(n, VMCS_HOST_S_CET), get12(n, VMCS_HOST_SSP), get12(n, VMCS_HOST_INTR_SSP_TABLE)
        };
        cet_write(&cet);
    }
    // The guest's IA32_PKRS is the processor's, which keeps its guest's but
    // where the exit loads it.
    if ((exit & EXIT_LOAD_PKRS) != 0) {
        wrmsr(MSR_IA32_PKRS, get12(n, VMCS_HOST_PKRS));
    }
    // The guest's IA32_LBR_CTL, which VMCS01 holds while the hypervisor runs.
    if ((exit & EXIT_CLEAR_LBR_CTL) != 0) {
        vmx_write(VMCS_GUEST_LBR_CTL, 0);
    }
    // Likewise its IA32_BNDCFGS.
    if ((exit & EXIT_CLEAR_BNDCFGS) != 0) {
        vmx_write(VMCS_GUEST_BNDCFGS, 0);
    }
    if ((exit & EXIT_CLEAR_UINV) != 0) {
        wrmsr(MSR_IA32_UINTR_MISC, rdmsr(MSR_IA32_UINTR_MISC) & ~UINTR_MISC_UINV);
    }
    if ((exit2_12(n) & EXIT2_LOAD_SPEC_CTRL) != 0) {
        wrmsr(MSR_IA32_SPEC_CTRL, get12(n, VMCS_HOST_SPEC_CTRL));
    }
    // Exits keep NMI blocking but where NMIs cause them (SDM 325462-093 Vol.
    // 3C, 30.5.5).
    vmx_write(VMCS_GUEST_INTERRUPTIBILITY, nmi ? INTERRUPTIBILITY_NMI : nmi_blocked);
    vmx_write(VMCS_GUEST_ACTIVITY_STATE, ACTIVITY_ACTIVE);
    vmx_write(VMCS_GUEST_PENDING_DBG, 0);
}

// The guest's guest no longer processes posted interrupts. A notification the
// hypervisor has yet to process came before an exit, or, where the guest's
// guest could not take it, after an entry that failed or in an inactive state,
// is the guest's interrupt.
static void posted_leave(struct vcpu *v, struct nvmx *n, bool entered) {
    int vector = atomic_exchange_explicit(&n->pi_vector, -1, memory_order_seq_cst);
    if (atomic_exchange_explicit(&n->pi_pending, false, memory_order_seq_cst)) {
        if (entered && n->pid != NULL) {
            posted_process(n, n->pid);
        } else if (vector >= 0) {
            vlapic_accept(v, (uint8_t)vector, false);
        }
    }
    ipiv_leave(v, n, entered);
}

// What is left of the VMX-preemption timer of the guest's guest.
static uint64_t timer_left(const struct nvmx *n) {
    uint64_t now = rdtsc() >> nc()->timer_rate;
    return n->timer_deadline > now ? n->timer_deadline - now : 0;
}

// The exit of the guest's guest to the guest, VMCS02 being the vCPU's current
// VMCS: what the processor recorded where it made the exit, else the exit's
// reason, qualification, and interruption information. An entry that fails on
// the guest state leaves the guest state, the rest of the exit information,
// the MSR-store area, and the event to inject alone (SDM 325462-093 Vol. 3C,
// 27.8.3, 29.8).
static void exit_to_l1(
    struct vcpu *v,
    struct nvmx *n,
    uint32_t reason,
    uint64_t qual,
    uint32_t intr_info,
    uint32_t intr_error,
    bool processor
) {
    const struct nvmx_caps *caps = nc();
    bool nmi = (reason & 0xffff) == EXIT_REASON_EXCEPTION_NMI
            && (intr_info & ((uint32_t)7 << 8)) == INTR_TYPE_NMI;
    bool failed = (reason & EXIT_REASON_ENTRY_FAILURE) != 0;
    // The inactive states block the notification's interrupt as any other.
    bool active = atomic_load_explicit(&n->inactive, memory_order_relaxed) == ACTIVITY_ACTIVE;
    posted_leave(v, n, !failed && active);
    if (!failed) {
        save_l2_state(n);
        // Every exit saves the guest deadline (SDM 325462-093 Vol. 3C,
        // 30.3.4).
        if ((caps->cap_proc3 & PROC3_APIC_TIMER_VIRT) != 0) {
            uint64_t deadline = vmx_read(VMCS_GUEST_DEADLINE);
            set12(n, VMCS_GUEST_DEADLINE, deadline != 0 ? deadline + v->tsc_offset : 0);
        }
        if ((proc3_12(n) & PROC3_APIC_TIMER_VIRT) != 0) {
            set12(n, VMCS_GUEST_DEADLINE_SHADOW, vmx_read(VMCS_GUEST_DEADLINE_SHADOW));
        }
        set12(
            n, VMCS_ENTRY_INTR_INFO, get12(n, VMCS_ENTRY_INTR_INFO) & ~(uint64_t)INTR_INFO_VALID
        );
        // An expired timer saves 0 (SDM 325462-093 Vol. 3C, 30.3.4).
        if ((get12(n, VMCS_EXIT_CONTROLS) & EXIT_SAVE_PREEMPTION_TIMER) != 0) {
            set12(
                n, VMCS_PREEMPTION_TIMER,
                (reason & 0xffff) == EXIT_REASON_PREEMPTION_TIMER ? 0 : timer_left(n)
            );
        }
    }
    set12(n, VMCS_EXIT_REASON, reason);
    set12(n, VMCS_EXIT_QUALIFICATION, qual);
    if (!failed && processor) {
        for (size_t i = 0; i < ARRAY_COUNT(exit_fields); i++) {
            set12(n, exit_fields[i], vmx_read(exit_fields[i]));
        }
        if (caps->apx_info) {
            set12(n, VMCS_EXIT_EXT_INSTR_INFO, vmx_read(VMCS_EXIT_EXT_INSTR_INFO));
        }
        if (vmx_fred_switched()) {
            set12(n, VMCS_ORIGINAL_EVENT_DATA, vmx_read(VMCS_ORIGINAL_EVENT_DATA));
        }
        if ((reason & 0xffff) == EXIT_REASON_WRMSRLIST
         && (get12(n, VMCS_PROC_CONTROLS) & PROC_MSR_BITMAPS) != 0) {
            set12(n, VMCS_MSR_DATA, vmx_read(VMCS_MSR_DATA));
        }
    } else if (!failed) {
        for (size_t i = 0; i < ARRAY_COUNT(exit_fields); i++) {
            set12(n, exit_fields[i], 0);
        }
        if (caps->apx_info) {
            set12(n, VMCS_EXIT_EXT_INSTR_INFO, 0);
        }
        set12(n, VMCS_EXIT_INTR_INFO, intr_info);
        set12(n, VMCS_EXIT_INTR_ERROR, intr_error);
        // An event the entry was to inject, or one an exit cut short, is the
        // guest's to inject again, as Linux 7.3.8's KVM has it.
        uint32_t injected = (uint32_t)vmx_read(VMCS_ENTRY_INTR_INFO);
        // With FRED, its event data goes with it (SDM 325462-093 Vol. 3C,
        // 29.6.1.1).
        uint64_t data = 0;
        if ((injected & INTR_INFO_VALID) != 0) {
            set12(n, VMCS_IDT_VECTORING_INFO, injected);
            set12(n, VMCS_IDT_VECTORING_ERROR, vmx_read(VMCS_ENTRY_EXCEPTION_ERROR));
            set12(n, VMCS_EXIT_INSTR_LEN, vmx_read(VMCS_ENTRY_INSTR_LEN));
            vmx_write(VMCS_ENTRY_INTR_INFO, 0);
            data = vmx_fred_switched() ? vmx_read(VMCS_INJECTED_EVENT_DATA) : 0;
        } else if ((v->redeliver & INTR_INFO_VALID) != 0) {
            set12(n, VMCS_IDT_VECTORING_INFO, v->redeliver);
            set12(n, VMCS_IDT_VECTORING_ERROR, v->redeliver_error);
            set12(n, VMCS_EXIT_INSTR_LEN, v->redeliver_length);
            data = v->redeliver_data;
        }
        if (vmx_fred_switched()) {
            set12(n, VMCS_ORIGINAL_EVENT_DATA, data);
        }
    }
    v->redeliver = 0;
    v->injecting = false;
    n->run_pending = false;
    atomic_store_explicit(&n->inactive, ACTIVITY_ACTIVE, memory_order_seq_cst);
    if (!failed) {
        // The processor stores its own TSC, which the guest reads offset.
        uint64_t tsc = (processor && n->tsc_stored ? n->tsc_store[1] : rdtsc()) + v->tsc_offset;
        store_msr_list(
            v, get12(n, VMCS_EXIT_MSR_STORE_ADDR), get12(n, VMCS_EXIT_MSR_STORE_COUNT), tsc
        );
    }

    uint64_t bndcfgs = vmx_mpx_passthrough() ? vmx_read(VMCS_GUEST_BNDCFGS) : 0;
    uint64_t pat = vmx_read(VMCS_GUEST_PAT);
    uint64_t efer = vmx_read(VMCS_GUEST_EFER);
    uint64_t perf = vmx_perf_global_switched() ? vmx_read(VMCS_GUEST_PERF_GLOBAL_CTRL) : 0;
    uint64_t lbr_ctl = vmx_lbr_switched() ? vmx_read(VMCS_GUEST_LBR_CTL) : 0;
    struct cet_state cet = vmx_cet_switched() ? cet_read() : (struct cet_state){ 0 };
    vmx_vmcs_swap(v, &n->other);
    n->in_l2 = false;
    n->launching = false;
    // The guest's guest's IA32_PAT, IA32_EFER, IA32_PERF_GLOBAL_CTRL,
    // IA32_BNDCFGS, and CET state stay loaded, but where the entry failed on
    // the guest state, before loading any (SDM 325462-093 Vol. 3C, 29.8), and
    // the exit loads the host's only where its controls say (30.5.1).
    bool loaded = !failed || (reason & 0xffff) != EXIT_REASON_INVALID_GUEST_STATE;
    if (loaded) {
        vmx_write(VMCS_GUEST_PAT, pat);
        vmx_write(VMCS_GUEST_EFER, efer);
    }
    if (vmx_perf_global_switched() && loaded) {
        vmx_write(VMCS_GUEST_PERF_GLOBAL_CTRL, perf);
    }
    if (vmx_cet_switched() && loaded) {
        cet_write(&cet);
    }
    if (vmx_lbr_switched() && loaded) {
        vmx_write(VMCS_GUEST_LBR_CTL, lbr_ctl);
    }
    if (vmx_mpx_passthrough() && loaded) {
        vmx_write(VMCS_GUEST_BNDCFGS, bndcfgs);
    }
    load_l1_host_state(v, n, nmi);
    // A failure here would be a VMX abort, which shuts the processor down.
    uint64_t failure = load_msr_list(
        v, get12(n, VMCS_EXIT_MSR_LOAD_ADDR), get12(n, VMCS_EXIT_MSR_LOAD_COUNT)
    );
    if (failure != 0) {
        printf("The guest's VM-exit MSR-load list failed\n");
    }
    vmx_load_gpt_root(v);
    shadow_load(v, n, false);
}

// An entry failing on the guest state, as the guest sees it: an exit with
// VMCS02 never entered.
static void entry_failure(struct vcpu *v, struct nvmx *n, uint32_t reason, uint64_t qual) {
    if (n->launching) {
        *(volatile uint32_t *)(n->vmcs12 + VMCS12_LAUNCHED) = 0;
    }
    exit_to_l1(v, n, EXIT_REASON_ENTRY_FAILURE | reason, qual, 0, 0, false);
}

// SDM 325462-093 Vol. 3C, 29.3.1.5: a VMCS other than the current one, a
// shadow VMCS exactly where VMCS shadowing is on.
static bool link_pointer_valid(const struct nvmx *n) {
    uintptr_t link = get12(n, VMCS_LINK_POINTER);
    if (link == NO_VMCS) {
        return true;
    }
    const uint8_t *region = valid_address(link) ? guest_mem_page(link) : NULL;
    if (region == NULL || link == n->current) {
        return false;
    }
    uint32_t shadow = (proc2_12(n) & PROC2_VMCS_SHADOWING) != 0 ? VMCS12_SHADOW : 0;
    return *(const volatile uint32_t *)region == (nc()->revision | shadow);
}

// The checks of SDM 325462-093 Vol. 3C, 29.3.1.5 on the activity states VMCS02
// does not enter, and so the processor's do not make: the guest's guest waits
// in them here, as they would block the hypervisor's interrupts too (SDM
// 325462-093 Vol. 3C, 28.2).
static bool inactive_valid(const struct nvmx *n, uint64_t activity) {
    if (activity < ACTIVITY_SHUTDOWN) {
        return true;
    }
    if ((get12(n, VMCS_GUEST_INTERRUPTIBILITY) & (INTERRUPTIBILITY_STI | INTERRUPTIBILITY_MOV_SS))
     != 0) {
        return false;
    }
    uint32_t injected = (uint32_t)get12(n, VMCS_ENTRY_INTR_INFO);
    if ((injected & INTR_INFO_VALID) == 0) {
        return true;
    }
    uint32_t type = injected & ((uint32_t)7 << 8);
    return activity == ACTIVITY_SHUTDOWN
        && (type == INTR_TYPE_NMI || (type == INTR_TYPE_HW_EXCEPTION && (injected & 0xff) == 18));
}

static void vmlaunch(struct vcpu *v, struct nvmx *n, bool resume) {
    const struct nvmx_caps *caps = nc();
    // A branch retired, whether the entry fails or not, as Linux 7.3.8's KVM
    // counts it (vmx/nested.c, nested_vmx_run()); a failure is an instruction
    // retired too.
    pmu_retired(v, 0, 1);
    // Nor with a shadow VMCS (SDM 325462-093 Vol. 3C, 29.1).
    if (n->vmcs12 == NULL || n->current_shadow) {
        fail_invalid(v);
        return;
    }
    shadow_store(v, n);
    if ((vmx_read(VMCS_GUEST_INTERRUPTIBILITY) & INTERRUPTIBILITY_MOV_SS) != 0) {
        fail(v, ERROR_ENTRY_MOV_SS);
        return;
    }
    uint32_t launched = *(volatile uint32_t *)(n->vmcs12 + VMCS12_LAUNCHED);
    if (!resume && launched != 0) {
        fail(v, ERROR_VMLAUNCH_NOT_CLEAR);
        return;
    }
    if (resume && launched == 0) {
        fail(v, ERROR_VMRESUME_NOT_LAUNCHED);
        return;
    }
    if (!controls_valid(n)) {
        fail(v, ERROR_ENTRY_CONTROLS);
        return;
    }
    if (!host_state_valid(v, n)) {
        fail(v, ERROR_ENTRY_HOST_STATE);
        return;
    }

    struct l1_values l1 = {
        .exit_controls = vmx_read(VMCS_EXIT_CONTROLS),
        .entry_controls = vmx_read(VMCS_ENTRY_CONTROLS),
        .dr7 = vmx_read(VMCS_GUEST_DR7),
        .debugctl = vmx_read(VMCS_GUEST_DEBUGCTL),
        .pat = vmx_read(VMCS_GUEST_PAT), .efer = vmx_read(VMCS_GUEST_EFER),
        .bndcfgs = vmx_mpx_passthrough() ? vmx_read(VMCS_GUEST_BNDCFGS) : 0,
        .perf_global_ctrl = vmx_perf_global_switched()
                          ? vmx_read(VMCS_GUEST_PERF_GLOBAL_CTRL)
                          : 0,
        .lbr_ctl = vmx_lbr_switched() ? vmx_read(VMCS_GUEST_LBR_CTL) : 0
    };
    if (vmx_cet_switched()) {
        l1.cet = cet_read();
    }
    if (!n->created) {
        vmx_vmcs_create(v, &n->other);
        n->created = true;
    }
    vmx_vmcs_swap(v, &n->other);
    n->in_l2 = true;
    n->launching = !resume;
    if (!resume) {
        *(volatile uint32_t *)(n->vmcs12 + VMCS12_LAUNCHED) = 1;
    }
    write_vmcs02(v, n, &l1);
    if (pml_watching(n)) {
        pml_watch_check(n);
    } else {
        n->pml_watched = 0;
    }
    if ((get12(n, VMCS_PIN_CONTROLS) & PIN_PREEMPTION_TIMER) != 0) {
        n->timer_deadline = (rdtsc() >> caps->timer_rate)
                          + (uint32_t)get12(n, VMCS_PREEMPTION_TIMER);
    }
    v->redeliver = 0;
    // What the guest injects goes before the hypervisor's own deliveries.
    v->injecting = (get12(n, VMCS_ENTRY_INTR_INFO) & INTR_INFO_VALID) != 0;
    n->run_pending = true;

    // The processor checks VMCS02's guest state, but for the CR4 bits of
    // features the guest does not get, the link pointer, and the activity
    // states it does not enter VMCS02 in (SDM 325462-093 Vol. 3C, 29.3.1.1,
    // 29.3.1.5).
    uint64_t cr4 = get12(n, VMCS_GUEST_CR4);
    if ((cr4 & caps->cap_cr4_fixed0) != caps->cap_cr4_fixed0
     || (cr4 & ~caps->cap_cr4_fixed1) != 0) {
        entry_failure(v, n, EXIT_REASON_INVALID_GUEST_STATE, QUAL_GUEST_STATE);
        return;
    }
    if (!link_pointer_valid(n)) {
        entry_failure(v, n, EXIT_REASON_INVALID_GUEST_STATE, QUAL_LINK_POINTER);
        return;
    }
    uint64_t activity = get12(n, VMCS_GUEST_ACTIVITY_STATE);
    if (activity > ACTIVITY_WAIT_SIPI || !inactive_valid(n, activity)) {
        entry_failure(v, n, EXIT_REASON_INVALID_GUEST_STATE, QUAL_GUEST_STATE);
        return;
    }
    uint64_t failed = load_msr_list(
        v, get12(n, VMCS_ENTRY_MSR_LOAD_ADDR), get12(n, VMCS_ENTRY_MSR_LOAD_COUNT)
    );
    if (failed != 0) {
        entry_failure(v, n, EXIT_REASON_MSR_LOADING, failed);
        return;
    }
    if (activity < ACTIVITY_SHUTDOWN) {
        return;
    }
    // An injected event leaves the guest's guest active (SDM 325462-093 Vol.
    // 3C, 29.7.2), else it waits here.
    if (v->injecting) {
        vmx_write(VMCS_GUEST_ACTIVITY_STATE, ACTIVITY_ACTIVE);
        return;
    }
    n->run_pending = false;
    atomic_store_explicit(&n->sipi, -1, memory_order_seq_cst);
    atomic_store_explicit(&n->inactive, (int)activity, memory_order_seq_cst);
}

static uint64_t operand_register(struct vcpu *v, uint64_t info) {
    uint64_t value = vcpu_gpr(v, INFO_REG2(info));
    return long_mode_64(v) ? value : value & 0xffffffff;
}

// The 128-bit descriptor INVEPT and INVVPID take.
static bool read_descriptor(struct vcpu *v, uint64_t info, uint64_t desc[static 2]) {
    uintptr_t linear;
    if (!operand_address(v, info, 16, false, &linear)
     || !mmio_read_linear(v, linear, &desc[0], 8)) {
        return false;
    }
    uintptr_t high = linear + 8;
    if (!long_mode_64(v)) {
        high &= 0xffffffff;
    }
    return mmio_read_linear(v, high, &desc[1], 8);
}

static void invept(struct vcpu *v, struct nvmx *n, uint64_t info) {
    const struct nvmx_caps *caps = nc();
    uint64_t type = operand_register(v, info);
    if (!(type == 1 && (caps->cap_ept_vpid & EPT_CAP_INVEPT_SINGLE) != 0)
     && !(type == 2 && (caps->cap_ept_vpid & EPT_CAP_INVEPT_ALL) != 0)) {
        fail(v, ERROR_INVALID_OPERAND);
        return;
    }
    uint64_t desc[2];
    if (!read_descriptor(v, info, desc)) {
        return;
    }
    if (type == 1) {
        if (!eptp_valid(desc[0])) {
            fail(v, ERROR_INVALID_OPERAND);
            return;
        }
        for (size_t i = 0; i < EPT02_ROOTS; i++) {
            struct ept02 *r = &n->ept02[i];
            if (r->root != NULL && ((r->eptp12 ^ desc[0]) & PTE_ADDRESS) == 0) {
                ept02_sync_root(n, r);
            }
        }
    } else {
        for (size_t i = 0; i < EPT02_ROOTS; i++) {
            if (n->ept02[i].root != NULL) {
                ept02_sync_root(n, &n->ept02[i]);
            }
        }
    }
    sppt02_clear(n);
    vmx_invept_all();
    succeed(v);
}

static void invvpid(struct vcpu *v, struct nvmx *n, uint64_t info) {
    static const uint64_t types[] = {
        VPID_CAP_INVVPID_ADDRESS, VPID_CAP_INVVPID_SINGLE, VPID_CAP_INVVPID_ALL,
        VPID_CAP_INVVPID_GLOBALS
    };
    uint64_t type = operand_register(v, info);
    if (type > 3 || (nc()->cap_ept_vpid & types[type]) == 0) {
        fail(v, ERROR_INVALID_OPERAND);
        return;
    }
    uint64_t desc[2];
    if (!read_descriptor(v, info, desc)) {
        return;
    }
    uint16_t vpid = (uint16_t)desc[0];
    if ((desc[0] >> 16) != 0 || (type != 2 && vpid == 0) || (type == 0 && !canonical(desc[1]))) {
        fail(v, ERROR_INVALID_OPERAND);
        return;
    }
    if (type == 2 || vpid == n->vpid12) {
        vmx_invvpid(type == 2 ? 1 : (unsigned int)type, VPID02, desc[1]);
    }
    succeed(v);
}

void nvmx_instruction(struct vcpu *v, uint32_t reason) {
    const struct nvmx_caps *caps = nc();
    struct nvmx *n = v->nvmx;
    // The processor raises these itself in real mode, virtual-8086 mode, and
    // compatibility mode, but not for the guest's CR4.VMXE, which only the
    // shadow has, nor for what the guest is not offered (SDM 325462-093 Vol.
    // 3C, 33.3).
    bool invept_offered = (caps->cap_proc2 >> 32 & PROC2_EPT) != 0
                       && (caps->cap_ept_vpid & EPT_CAP_INVEPT) != 0;
    bool invvpid_offered = (caps->cap_proc2 >> 32 & PROC2_VPID) != 0
                        && (caps->cap_ept_vpid & VPID_CAP_INVVPID) != 0;
    if (n == NULL
     || (vcpu_cr4(v) & CR4_VMXE) == 0
     || (reason != EXIT_REASON_VMXON && !n->vmxon)
     || (reason == EXIT_REASON_INVEPT && !invept_offered)
     || (reason == EXIT_REASON_INVVPID && !invvpid_offered)
     || reason == EXIT_REASON_VMFUNC
     || reason == EXIT_REASON_GETSEC) {
        vcpu_inject_exception(v, 6, false, 0);
        return;
    }
    if (vcpu_cpl(v) > 0) {
        vcpu_inject_exception(v, 13, true, 0);
        return;
    }
    uint64_t info = exit_instr_info();
    switch (reason) {
        case EXIT_REASON_VMXON: {
            vmxon(v, n, info);
            break;
        }
        case EXIT_REASON_VMXOFF: {
            vmxoff(v, n);
            break;
        }
        case EXIT_REASON_VMCLEAR: {
            vmclear(v, n, info);
            break;
        }
        case EXIT_REASON_VMPTRLD: {
            vmptrld(v, n, info);
            break;
        }
        case EXIT_REASON_VMPTRST: {
            vmptrst(v, n, info);
            break;
        }
        case EXIT_REASON_VMREAD: {
            vmread(v, n, info);
            break;
        }
        case EXIT_REASON_VMWRITE: {
            vmwrite(v, n, info);
            break;
        }
        case EXIT_REASON_VMLAUNCH:
        case EXIT_REASON_VMRESUME: {
            vmlaunch(v, n, reason == EXIT_REASON_VMRESUME);
            break;
        }
        case EXIT_REASON_INVEPT: {
            invept(v, n, info);
            break;
        }
        case EXIT_REASON_INVVPID: {
            invvpid(v, n, info);
            break;
        }
        default: {
            vcpu_inject_exception(v, 6, false, 0);
            break;
        }
    }
}

bool nvmx_in_l2(struct vcpu *v) {
    return v->nvmx != NULL && v->nvmx->in_l2;
}

// The guest's guest reads the guest's TSC, scaled and offset as VMCS12 says
// where it uses TSC offsetting (SDM 325462-093 Vol. 3C, 28.3, RDTSC), as Linux
// 7.3.8's KVM composes them (kvm_calc_nested_tsc_offset()).
uint64_t nvmx_tsc_offset(struct vcpu *v) {
    struct nvmx *n = v->nvmx;
    if (!nvmx_in_l2(v) || (get12(n, VMCS_PROC_CONTROLS) & PROC_TSC_OFFSETTING) == 0) {
        return v->tsc_offset;
    }
    uint64_t offset = v->tsc_offset;
    if (tsc_scaled(n)) {
        offset = (uint64_t)(((__int128)(int64_t)offset * get12(n, VMCS_TSC_MULTIPLIER)) >> 48);
    }
    return offset + get12(n, VMCS_TSC_OFFSET);
}

uint64_t nvmx_tsc(struct vcpu *v, uint64_t raw) {
    if (nvmx_in_l2(v) && tsc_scaled(v->nvmx)) {
        raw = (uint64_t)(((unsigned __int128)raw * get12(v->nvmx, VMCS_TSC_MULTIPLIER)) >> 48);
    }
    return raw + nvmx_tsc_offset(v);
}

bool nvmx_holds_init(struct vcpu *v) {
    return v->nvmx != NULL && v->nvmx->vmxon;
}

bool nvmx_any_vmx_operation(void) {
    return atomic_load_explicit(&vmxon_count, memory_order_acquire) != 0;
}

// What ends the guest's guest's wait: a start-up IPI, else INIT, the
// VMX-preemption timer, or an NMI not blocked (SDM 325462-093 Vol. 3C, 28.2,
// 29.7.1).
static bool inactive_ends(struct vcpu *v) {
    struct nvmx *n = v->nvmx;
    if (atomic_load_explicit(&n->inactive, memory_order_relaxed) == ACTIVITY_WAIT_SIPI) {
        return atomic_load_explicit(&n->sipi, memory_order_acquire) >= 0;
    }
    uint64_t pin = get12(n, VMCS_PIN_CONTROLS);
    bool nmi = event_nmi_waiting(v);
    bool nmi_blocked = (pin & PIN_VIRTUAL_NMIS) == 0
                    && (get12(n, VMCS_GUEST_INTERRUPTIBILITY) & INTERRUPTIBILITY_NMI) != 0;
    return atomic_load_explicit(&v->cpu->init_pending, memory_order_acquire)
        || (nmi && !nmi_blocked)
        || ((pin & PIN_PREEMPTION_TIMER) != 0 && timer_left(n) == 0);
}

void nvmx_wait(struct vcpu *v) {
    struct nvmx *n = v->nvmx;
    if (n == NULL
     || !n->in_l2
     || atomic_load_explicit(&n->inactive, memory_order_relaxed) == ACTIVITY_ACTIVE
     || inactive_ends(v)) {
        return;
    }
    // Nothing interrupts a halt when the timer expires.
    bool timer = atomic_load_explicit(&n->inactive, memory_order_relaxed) == ACTIVITY_SHUTDOWN
              && (get12(n, VMCS_PIN_CONTROLS) & PIN_PREEMPTION_TIMER) != 0;
    vcpu_wait(v, inactive_ends, NULL, timer);
}

bool nvmx_sipi(struct vcpu *v, uint8_t vector) {
    struct nvmx *n = v->nvmx;
    int none = -1;
    if (n == NULL
     || atomic_load_explicit(&n->inactive, memory_order_acquire) != ACTIVITY_WAIT_SIPI) {
        return false;
    }
    return atomic_compare_exchange_strong_explicit(
        &n->sipi, &none, vector, memory_order_acq_rel, memory_order_relaxed
    );
}

// The guest's I/O bitmaps, or else its unconditional I/O exiting, decide on
// I/O; an access wrapping past port FFFFh always exits (SDM 325462-093 Vol.
// 3C, 28.1.3).
static bool io_wanted(const struct nvmx *n, uint64_t proc, uint64_t qual) {
    if ((proc & PROC_IO_BITMAPS) == 0) {
        return (proc & PROC_UNCOND_IO_EXITING) != 0;
    }
    size_t size = (unsigned int)(qual & 7) + 1;
    unsigned int port = (unsigned int)(qual >> 16) & 0xffff;
    if (port + size > 0x10000) {
        return true;
    }
    for (size_t p = port; p < port + size; p++) {
        uintptr_t bitmap = get12(n, p < 0x8000 ? VMCS_IO_BITMAP_A : VMCS_IO_BITMAP_B);
        const uint8_t *page = guest_mem_page(bitmap);
        if (page == NULL || (page[(p & 0x7fff) / 8] >> (p % 8) & 1) != 0) {
            return true;
        }
    }
    return false;
}

// MSRs outside the bitmap's ranges always exit (SDM 325462-093 Vol. 3C,
// 27.6.9).
static bool msr_wanted(const struct nvmx *n, uint64_t proc, uint32_t msr, bool write) {
    if ((proc & PROC_MSR_BITMAPS) == 0) {
        return true;
    }
    size_t offset;
    if (msr <= 0x1fff) {
        offset = 0;
    } else if (msr >= 0xc0000000 && msr <= 0xc0001fff) {
        offset = 0x400;
    } else {
        return true;
    }
    const uint8_t *page = guest_mem_page(get12(n, VMCS_MSR_BITMAP));
    if (page == NULL) {
        return true;
    }
    unsigned int bit = msr & 0x1fff;
    return ((page[(write ? 0x800 : 0) + offset + bit / 8] >> (bit % 8)) & 1) != 0;
}

// Whether the guest asked for an exit of its guest's: VMCS02's controls are
// its own but for interrupts, NMIs, I/O, MSRs, and CR8, whose exits are the
// hypervisor's where the guest's controls do not take them, and EPT and the
// local APIC's page, which are the hypervisor's own.
static bool l1_wants(struct vcpu *v, const struct nvmx *n, uint32_t reason, uint64_t qual) {
    uint64_t proc = get12(n, VMCS_PROC_CONTROLS);
    switch (reason) {
        case EXIT_REASON_EXCEPTION_NMI: {
            uint32_t info = (uint32_t)vmx_read(VMCS_EXIT_INTR_INFO);
            return (info & ((uint32_t)7 << 8)) != INTR_TYPE_NMI;
        }
        case EXIT_REASON_EXTERNAL_INTR:
        case EXIT_REASON_EPT_VIOLATION:
        case EXIT_REASON_EPT_MISCONFIG: {
            return false;
        }
        case EXIT_REASON_APIC_ACCESS: {
            return (proc2_12(n) & PROC2_VIRT_APIC_ACCESSES) != 0;
        }
        case EXIT_REASON_INTR_WINDOW: {
            return (proc & PROC_INTR_WINDOW_EXITING) != 0;
        }
        case EXIT_REASON_NMI_WINDOW: {
            return (proc & PROC_NMI_WINDOW_EXITING) != 0;
        }
        case EXIT_REASON_MONITOR_TRAP: {
            // The guest's by its control or by the pending MTF exit it
            // injected (SDM 325462-093 Vol. 3C, 29.6.2).
            return !v->stepping;
        }
        case EXIT_REASON_IO: {
            return io_wanted(n, proc, qual);
        }
        case EXIT_REASON_RDMSR:
        case EXIT_REASON_WRMSR: {
            return msr_wanted(n, proc, (uint32_t)v->gprs.rcx, reason == EXIT_REASON_WRMSR);
        }
        case EXIT_REASON_RDMSR_IMM:
        case EXIT_REASON_WRMSRNS_IMM: {
            return msr_wanted(n, proc, (uint32_t)qual, reason == EXIT_REASON_WRMSRNS_IMM);
        }
        case EXIT_REASON_URDMSR:
        case EXIT_REASON_UWRMSR: {
            return msr_wanted(n, proc, (uint32_t)qual, reason == EXIT_REASON_UWRMSR);
        }
        case EXIT_REASON_RDMSRLIST:
        case EXIT_REASON_WRMSRLIST: {
            return msr_wanted(n, proc, (uint32_t)qual, reason == EXIT_REASON_WRMSRLIST);
        }
        case EXIT_REASON_CR_ACCESS: {
            unsigned int cr = qual & 15;
            bool to = ((qual >> 4) & 3) == 0;
            // MOV to CR4 exits for the guest where a bit its mask covers would
            // differ from its read shadow (SDM 325462-093 Vol. 3C, 28.1.3),
            // else for a bit of the hypervisor's.
            if (cr == 4 && to) {
                uint64_t value = vcpu_gpr(v, (qual >> 8) & 31);
                if (!long_mode_64(v)) {
                    value = (uint32_t)value;
                }
                return ((value ^ get12(n, VMCS_CR4_SHADOW)) & get12(n, VMCS_CR4_MASK)) != 0;
            }
            if (cr != 8) {
                return true;
            }
            return (proc & (to ? PROC_CR8_LOAD_EXITING : PROC_CR8_STORE_EXITING)) != 0;
        }
        default: {
            return true;
        }
    }
}

// The guest's guest's MOV to and from CR8, where the guest does not take them:
// the guest's local APIC's TPR.
static void cr8_access(struct vcpu *v, uint64_t qual) {
    unsigned int reg = (qual >> 8) & 31;
    if (((qual >> 4) & 3) == 0) {
        uint64_t value = vcpu_gpr(v, reg);
        if (value >> 4 != 0) {
            vcpu_inject_exception(v, 13, true, 0);
            return;
        }
        vlapic_set_cr8(v, (uint32_t)value);
    } else {
        vcpu_set_gpr(v, reg, vlapic_cr8(v));
    }
    vcpu_skip_instruction(v);
}

// A convertible EPT violation of the guest's guest, which the processor turns
// into a #VE where the guest's controls and its information area ask for one
// (SDM 325462-093 Vol. 3C, 28.5.8): the area filled, and the #VE delivered, or
// the exception's exit where the guest's exception bitmap takes it. False
// where the violation stays its VM exit.
static bool ve_raise(
    struct vcpu *v,
    struct nvmx *n,
    const struct ept12_walk *w,
    uint64_t qual,
    uint64_t qual12
) {
    bool delivering = (vmx_read(VMCS_IDT_VECTORING_INFO) & INTR_INFO_VALID) != 0;
    bool busy = (vmx_read(VMCS_EXIT_REASON) & EXIT_REASON_BUSY_SHADOW_STACK) != 0;
    if ((proc2_12(n) & PROC2_EPT_VE) == 0 || w->suppress_ve
     || (vmx_read(VMCS_GUEST_CR0) & CR0_PE) == 0 || delivering
     || busy || (qual & EPT_QUAL_ASYNC) != 0) {
        return false;
    }
    uintptr_t at = get12(n, VMCS_VE_INFO_ADDR);
    uint8_t *area = guest_mem_page(at);
    // Where nothing decodes, the dword at offset 4 reads as all ones.
    if (area == NULL || *(volatile uint32_t *)(area + 4) != 0) {
        return false;
    }
    *(volatile uint32_t *)area = EXIT_REASON_EPT_VIOLATION;
    *(volatile uint32_t *)(area + 4) = 0xffffffff;
    *(volatile uint64_t *)(area + 8) = qual12;
    *(volatile uint64_t *)(area + 16) = vmx_read(VMCS_GUEST_LINEAR_ADDR);
    *(volatile uint64_t *)(area + 24) = vmx_read(VMCS_GUEST_PHYS_ADDR);
    *(volatile uint16_t *)(area + 32) = (uint16_t)get12(n, VMCS_EPTP_INDEX);
    gpt_mark_dirty(at, 34);
    if ((get12(n, VMCS_EXCEPTION_BITMAP) >> VECTOR_VE & 1) != 0) {
        uint32_t info = INTR_INFO_VALID | INTR_TYPE_HW_EXCEPTION | VECTOR_VE;
        if ((qual & EPT_QUAL_NMI_UNBLOCKED) != 0) {
            info |= INTR_INFO_NMI_UNBLOCKED;
        }
        exit_to_l1(v, n, EXIT_REASON_EXCEPTION_NMI, 0, info, 0, false);
        return true;
    }
    // The faulting IRET leaves NMIs blocked.
    if ((qual & EPT_QUAL_NMI_UNBLOCKED) != 0) {
        vmx_write(
            VMCS_GUEST_INTERRUPTIBILITY,
            vmx_read(VMCS_GUEST_INTERRUPTIBILITY) | INTERRUPTIBILITY_NMI
        );
    }
    vcpu_inject_exception(v, VECTOR_VE, false, 0);
    return true;
}

// What the processor found missing in EPT02: the guest's to have exit where
// its EPT does not allow it, else mapped as the hypervisor's EPT has the
// guest's memory, or emulated where that is the hypervisor's own device.
static void ept_violation(struct vcpu *v, struct nvmx *n, uint64_t qual) {
    uintptr_t gpa = vmx_read(VMCS_GUEST_PHYS_ADDR);
    struct ept12_walk w;
    int walk_result = ept12_walk(n, gpa, qual, &w);
    // A guest-paging verification that failed on EPT02's copies of the guest's
    // bits failed on the guest's.
    if ((qual & EPT_QUAL_GUEST_PAGING_VERIFY) != 0 && walk_result == EPT12_MAPPED) {
        walk_result = EPT12_VIOLATION;
    }
    if (walk_result == EPT12_VIOLATION) {
        ept02_forget(n, gpa);
        uint64_t qual12 = ept12_qual(n, qual, &w);
        if (!ve_raise(v, n, &w, qual, qual12)) {
            exit_to_l1(v, n, EXIT_REASON_EPT_VIOLATION, qual12, 0, 0, true);
        }
        return;
    }
    if (walk_result == EPT12_PML_FULL) {
        exit_to_l1(v, n, EXIT_REASON_PML_FULL, qual & EPT_QUAL_NMI_UNBLOCKED, 0, 0, true);
        return;
    }
    if (walk_result == EPT12_SPP_MISS || walk_result == EPT12_SPP_MISCONFIG) {
        uint64_t miss = walk_result == EPT12_SPP_MISS ? QUAL_SPP_MISS : 0;
        exit_to_l1(v, n, EXIT_REASON_SPP, (qual & EPT_QUAL_NMI_UNBLOCKED) | miss, 0, 0, true);
        return;
    }
    // An IRET that started with NMIs blocked unblocked them before the exit:
    // they are blocked again for it to run again (SDM 325462-093 Vol. 3C,
    // 30.2.3).
    if ((qual & EPT_QUAL_NMI_UNBLOCKED) != 0) {
        vmx_write(
            VMCS_GUEST_INTERRUPTIBILITY,
            vmx_read(VMCS_GUEST_INTERRUPTIBILITY) | INTERRUPTIBILITY_NMI
        );
    }
    if (walk_result == EPT12_MISCONFIG) {
        exit_to_l1(v, n, EXIT_REASON_EPT_MISCONFIG, 0, 0, 0, true);
        return;
    }
    // A write that the guest's sub-page write permissions allow comes again,
    // for the processor to check against VMCS02's shadow of them.
    uint64_t rights = ept02_fill(n, gpa, &w);
    if (w.spp_write || ept02_allows(n, rights, w.access)) {
        return;
    }
    if ((qual & EPT_QUAL_ASYNC) != 0) {
        vmx_async_access(w.gpa);
        return;
    }
    if (event_cut_short(v)) {
        if (!event_deliver_real_mode(v)) {
            event_undeliverable(v, w.gpa);
        }
        return;
    }
    if ((qual & EPT_QUAL_FETCH) != 0) {
        mmio_fetch(v, w.gpa);
    } else {
        mmio_fault(v, w.gpa);
    }
}

// The guest's guest's VMFUNC, which exits for every function: EPTP switching
// carried out where the guest enables it and it makes no exit itself (SDM
// 325462-093 Vol. 3C, 28.5.7.3), else the guest's exit.
static bool eptp_switch(struct vcpu *v, struct nvmx *n) {
    uint64_t function = v->gprs.rax & 0xffffffff;
    uint64_t index = v->gprs.rcx & 0xffffffff;
    if (function != 0 || (get12(n, VMCS_VMFUNC_CONTROLS) & VMFUNC_EPTP_SWITCHING) == 0
     || index >= EPTP_LIST_ENTRIES) {
        return false;
    }
    uint64_t at = get12(n, VMCS_EPTP_LIST) + index * 8;
    const uint8_t *page = guest_mem_page(page_down(at));
    // Where nothing decodes, it reads as all ones, which is invalid.
    uint64_t eptp = page == NULL
                  ? ~(uint64_t)0
                  : *(const volatile uint64_t *)(page + (at & 0xfff));
    uint64_t current = get12(n, VMCS_EPT_POINTER);
    if (!eptp_valid(eptp) || EPTP_LEVELS(eptp) != EPTP_LEVELS(current)) {
        return false;
    }
    set12(n, VMCS_EPT_POINTER, eptp);
    // SDM 325462-093 Vol. 3C, 28.5.7.3.
    if ((proc2_12(n) & PROC2_EPT_VE) != 0) {
        set12(n, VMCS_EPTP_INDEX, index);
    }
    vmx_load_gpt_root(v);
    vcpu_skip_instruction(v);
    return true;
}

// The guest's guest's VMREAD or VMWRITE, which reaches the VMCS the link
// pointer names where the guest's VMCS shadowing and bitmaps let it (SDM
// 325462-093 Vol. 3C, 33.3), else exits.
static bool shadow_access(struct vcpu *v, struct nvmx *n, uint32_t reason) {
    if ((proc2_12(n) & PROC2_VMCS_SHADOWING) == 0) {
        return false;
    }
    uint64_t info = exit_instr_info();
    uint64_t field = operand_register(v, info);
    uintptr_t bitmap = get12(
        n, reason == EXIT_REASON_VMREAD ? VMCS_VMREAD_BITMAP : VMCS_VMWRITE_BITMAP
    );
    const uint8_t *page = guest_mem_page(bitmap);
    if ((field >> 15) != 0 || page == NULL || (page[field >> 3] >> (field & 7) & 1) != 0) {
        return false;
    }
    if (vcpu_cpl(v) > 0) {
        vcpu_inject_exception(v, 13, true, 0);
        return true;
    }
    uintptr_t link = get12(n, VMCS_LINK_POINTER);
    uint8_t *shadow = link == NO_VMCS ? NULL : guest_mem_page(link);
    if (shadow == NULL) {
        fail_invalid(v);
        return true;
    }
    uint32_t written;
    if (reason == EXIT_REASON_VMREAD) {
        vmread_in(v, shadow, info);
    } else {
        vmwrite_in(v, shadow, info, &written);
    }
    return true;
}

// An SPP miss or misconfiguration in VMCS02's shadow of the guest's SPP table:
// the guest's own where its table has the same (SDM 325462-093 Vol. 3C,
// 31.3.4.2), else the shadow takes the guest's vector and the write comes
// again, NMIs blocked again as for an EPT02 miss.
static void spp_event(struct vcpu *v, struct nvmx *n, uint64_t qual) {
    uintptr_t gpa = vmx_read(VMCS_GUEST_PHYS_ADDR);
    uint64_t vector;
    int walked = spp12_walk(n, gpa, &vector);
    if (walked != EPT12_MAPPED) {
        uint64_t miss = walked == EPT12_SPP_MISS ? QUAL_SPP_MISS : 0;
        exit_to_l1(v, n, EXIT_REASON_SPP, (qual & EPT_QUAL_NMI_UNBLOCKED) | miss, 0, 0, true);
        return;
    }
    sppt02_fill(n, gpa, vector);
    if ((qual & EPT_QUAL_NMI_UNBLOCKED) != 0) {
        vmx_write(
            VMCS_GUEST_INTERRUPTIBILITY,
            vmx_read(VMCS_GUEST_INTERRUPTIBILITY) | INTERRUPTIBILITY_NMI
        );
    }
}

bool nvmx_l2_exit(struct vcpu *v, uint32_t reason, uint64_t qual) {
    struct nvmx *n = v->nvmx;
    if (n == NULL || !n->in_l2) {
        return false;
    }
    n->run_pending = false;
    if ((reason & EXIT_REASON_ENTRY_FAILURE) != 0) {
        entry_failure(v, n, reason & 0xffff, qual);
        return true;
    }
    n->launching = false;
    if ((reason & 0xffff) == EXIT_REASON_EPT_VIOLATION && ept12(n)) {
        ept_violation(v, n, qual);
        return true;
    }
    // EPT02 is only a cache, made again from the guest's EPT and the
    // hypervisor's.
    if ((reason & 0xffff) == EXIT_REASON_EPT_MISCONFIG && ept12(n)) {
        printf(
            "EPT02 is misconfigured at %#llx, made again\n",
            (unsigned long long)vmx_read(VMCS_GUEST_PHYS_ADDR)
        );
        ept02_drop_all(n);
        vmx_load_gpt_root(v);
        vmx_invept_all();
        return true;
    }
    if ((reason & 0xffff) == EXIT_REASON_SPP && (proc2_12(n) & PROC2_SPP) != 0) {
        spp_event(v, n, qual);
        return true;
    }
    if ((reason & 0xffff) == EXIT_REASON_VMFUNC && eptp_switch(v, n)) {
        return true;
    }
    if ((reason & 0xffff) == EXIT_REASON_APIC_WRITE && qual == 0x300
     && (proc3_12(n) & PROC3_IPI_VIRT) != 0 && ipiv_exit(v, n)) {
        return true;
    }
    if (((reason & 0xffff) == EXIT_REASON_VMREAD || (reason & 0xffff) == EXIT_REASON_VMWRITE)
     && shadow_access(v, n, reason & 0xffff)) {
        return true;
    }
    if (!l1_wants(v, n, reason & 0xffff, qual)) {
        if ((reason & 0xffff) == EXIT_REASON_CR_ACCESS) {
            // A CR4 bit of a feature the guest's guest does not have either.
            if ((qual & 15) == 4) {
                vcpu_inject_exception(v, 13, true, 0);
            } else {
                cr8_access(v, qual);
            }
            return true;
        }
        return false;
    }
    // Without the guest's MSR bitmaps, which VMCS02's then trap all MSRs for,
    // its MSR-list exits have a qualification of 0 (SDM 325462-093 Vol. 3C,
    // 30.2.1).
    bool list = (reason & 0xffff) == EXIT_REASON_RDMSRLIST
             || (reason & 0xffff) == EXIT_REASON_WRMSRLIST;
    if (list && (get12(n, VMCS_PROC_CONTROLS) & PROC_MSR_BITMAPS) == 0) {
        qual = 0;
    }
    uint32_t info = (uint32_t)vmx_read(VMCS_EXIT_INTR_INFO);
    exit_to_l1(v, n, reason, qual, info, 0, true);
    return true;
}

bool nvmx_entry_failed(struct vcpu *v, uint32_t error) {
    struct nvmx *n = v->nvmx;
    if (n == NULL || !n->in_l2) {
        return false;
    }
    if (n->launching) {
        *(volatile uint32_t *)(n->vmcs12 + VMCS12_LAUNCHED) = 0;
    }
    posted_leave(v, n, false);
    vmx_vmcs_swap(v, &n->other);
    n->in_l2 = false;
    n->launching = false;
    n->run_pending = false;
    vmx_load_gpt_root(v);
    fail(v, error);
    return true;
}

// A wait of the guest's guest that ended for nothing it takes, as for a sleep
// the guest asked for: the entry gives way to the vCPU's next turn, which
// sleeps, or waits on.
static bool wait_ended(struct vcpu *v) {
    atomic_store_explicit(&v->cpu->kicked, true, memory_order_seq_cst);
    return true;
}

// The guest's INIT, and its NMIs and interrupts where VMCS12 exits on them,
// are exits of its guest's; else the guest's guest goes on, taking what the
// guest does not, but after the windows the guest asks for, as those exits
// come before NMIs and interrupts (SDM 325462-093 Vol. 3C, 28.2).
bool nvmx_before_entry(struct vcpu *v) {
    struct nvmx *n = v->nvmx;
    if (n == NULL || !n->in_l2) {
        return false;
    }
    // The instruction it came from is what the guest's guest was running.
    if (n->pending) {
        n->pending = false;
        exit_to_l1(
            v, n, n->pending_reason, n->pending_qual, n->pending_info, n->pending_error, false
        );
        set12(n, VMCS_GUEST_PHYS_ADDR, n->pending_gpa);
        set12(n, VMCS_GUEST_LINEAR_ADDR, n->pending_linear);
        // After exit_to_l1()'s shadow_load(), which took them as 0.
        shadow_update(v, n, VMCS_GUEST_PHYS_ADDR);
        shadow_update(v, n, VMCS_GUEST_LINEAR_ADDR);
        return false;
    }
    // A start-up IPI ends the wait for one (SDM 325462-093 Vol. 3C, 28.2).
    if (atomic_load_explicit(&n->inactive, memory_order_relaxed) == ACTIVITY_WAIT_SIPI) {
        int vector = atomic_exchange_explicit(&n->sipi, -1, memory_order_seq_cst);
        if (vector < 0) {
            return wait_ended(v);
        }
        exit_to_l1(v, n, EXIT_REASON_SIPI, (uint64_t)vector, 0, 0, false);
        return false;
    }
    // A stepped instruction is to run, not an event's handler or an exit for
    // the guest's hypervisor: they wait for the instruction boundary after it,
    // which the step's own exit brings.
    if (v->stepping) {
        event_hold(v);
        return true;
    }
    // The guest's events wait for an instruction boundary: past the delivery
    // of what its entry injects, or of what an exit cut short, as on hardware
    // and in Linux 7.3.8's KVM. An interrupt of the hypervisor's own then ends
    // the entry.
    bool waiting = n->run_pending || (v->redeliver & INTR_INFO_VALID) != 0;
    if (!waiting && atomic_exchange_explicit(&v->cpu->init_pending, false, memory_order_acquire)) {
        exit_to_l1(v, n, EXIT_REASON_INIT, 0, 0, 0, false);
        return false;
    }
    uint64_t pin = get12(n, VMCS_PIN_CONTROLS);
    uint64_t proc = get12(n, VMCS_PROC_CONTROLS);
    event_nmi_collect(v);
    // Without virtual NMIs, the guest's guest's blocking by NMI holds them
    // back, until an NMI window.
    bool nmi_held = false;
    if (!waiting && v->nmi_pending && (pin & PIN_NMI_EXITING) != 0) {
        if ((pin & PIN_VIRTUAL_NMIS) == 0
         && (vmx_read(VMCS_GUEST_INTERRUPTIBILITY) & INTERRUPTIBILITY_NMI) != 0) {
            nmi_held = true;
        } else {
            uint64_t sources = event_nmi_take(v);
            exit_to_l1(
                v, n, EXIT_REASON_EXCEPTION_NMI, sources, INTR_INFO_VALID | INTR_TYPE_NMI | 2, 0,
                false
            );
            return false;
        }
    }
    // The shutdown state blocks interrupts, but not the VMX-preemption timer's
    // exit, and an NMI the guest's guest takes leaves it (SDM 325462-093 Vol.
    // 3C, 28.2).
    if (atomic_load_explicit(&n->inactive, memory_order_relaxed) == ACTIVITY_SHUTDOWN) {
        if ((pin & PIN_PREEMPTION_TIMER) != 0 && timer_left(n) == 0) {
            exit_to_l1(v, n, EXIT_REASON_PREEMPTION_TIMER, 0, 0, 0, false);
            return false;
        }
        if (!v->nmi_pending) {
            return wait_ended(v);
        }
        atomic_store_explicit(&n->inactive, ACTIVITY_ACTIVE, memory_order_seq_cst);
        vmx_write(VMCS_GUEST_ACTIVITY_STATE, ACTIVITY_ACTIVE);
    }
    bool extint = (pin & PIN_EXT_INTR_EXITING) != 0 && irq_extint_pending(v);
    int vector = ((pin & PIN_EXT_INTR_EXITING) == 0 || extint) ? -1 : vlapic_pending(v);
    // The notification of the guest's posted interrupts, which the guest's
    // guest's processor takes instead of exiting (SDM 325462-093 Vol. 3C,
    // 32.6).
    if (vector >= 0 && vector == atomic_load_explicit(&n->pi_vector, memory_order_relaxed)) {
        vlapic_dismiss(v, (uint8_t)vector);
        atomic_store_explicit(&n->pi_pending, true, memory_order_seq_cst);
        vector = vlapic_pending(v);
    }
    if (waiting) {
        if (extint || vector >= 0 || (v->nmi_pending && (pin & PIN_NMI_EXITING) != 0)
         || atomic_load_explicit(&v->cpu->init_pending, memory_order_acquire)) {
            vcpu_exit_soon(v);
        }
    } else if (extint || vector >= 0) {
        uint32_t info = 0;
        if ((get12(n, VMCS_EXIT_CONTROLS) & EXIT_ACK_INTR_ON_EXIT) != 0) {
            if (extint) {
                vector = irq_extint_acknowledge();
            } else {
                vlapic_take(v, (uint8_t)vector);
            }
            info = INTR_INFO_VALID | INTR_TYPE_EXT_INTR | (uint32_t)vector;
        }
        exit_to_l1(v, n, EXIT_REASON_EXTERNAL_INTR, 0, info, 0, false);
        return false;
    }
    if (n->pid != NULL && atomic_exchange_explicit(&n->pi_pending, false, memory_order_seq_cst)) {
        posted_process(n, n->pid);
    }
    // A notification for VMCS02's shadow descriptor that came while the
    // hypervisor ran.
    if (n->ipiv_live != NULL) {
        uint32_t *pid = n->ipiv_live->pid;
        uint32_t info = atomic_load_explicit(
            (_Atomic(uint32_t) *)&pid[PID_NOTIFICATION], memory_order_seq_cst
        );
        if ((info & PID_ON) != 0) {
            posted_process(n, pid);
        }
    }
    uint64_t windows = PROC_INTR_WINDOW_EXITING | PROC_NMI_WINDOW_EXITING;
    vmx_write(VMCS_PROC_CONTROLS, vmx_read(VMCS_PROC_CONTROLS) & ~windows);
    event_entry_for(
        v, (pin & PIN_NMI_EXITING) == 0,
        (pin & PIN_EXT_INTR_EXITING) == 0 && (proc & PROC_INTR_WINDOW_EXITING) == 0
    );
    uint64_t wanted = proc & windows;
    if (nmi_held) {
        wanted |= PROC_NMI_WINDOW_EXITING;
    }
    vmx_write(VMCS_PROC_CONTROLS, vmx_read(VMCS_PROC_CONTROLS) | wanted);
    return true;
}

bool nvmx_rdmsr(struct vcpu *v, uint32_t msr, uint64_t *value, bool *fault) {
    const struct nvmx_caps *caps = nc();
    (void)v;
    *fault = false;
    if (!nvmx_enabled) {
        return false;
    }
    switch (msr) {
        case MSR_IA32_VMX_BASIC: {
            *value = caps->cap_basic;
            return true;
        }
        case MSR_IA32_VMX_PINBASED_CTLS: {
            *value = caps->cap_pin;
            return true;
        }
        case MSR_IA32_VMX_PROCBASED_CTLS: {
            *value = caps->cap_proc;
            return true;
        }
        case MSR_IA32_VMX_EXIT_CTLS: {
            *value = caps->cap_exit;
            return true;
        }
        case MSR_IA32_VMX_ENTRY_CTLS: {
            *value = caps->cap_entry;
            return true;
        }
        case MSR_IA32_VMX_MISC: {
            *value = caps->cap_misc;
            return true;
        }
        case MSR_IA32_VMX_CR0_FIXED0: {
            *value = caps->cap_cr0_fixed0;
            return true;
        }
        case MSR_IA32_VMX_CR0_FIXED1: {
            *value = caps->cap_cr0_fixed1;
            return true;
        }
        case MSR_IA32_VMX_CR4_FIXED0: {
            *value = caps->cap_cr4_fixed0;
            return true;
        }
        case MSR_IA32_VMX_CR4_FIXED1: {
            *value = caps->cap_cr4_fixed1;
            return true;
        }
        case MSR_IA32_VMX_VMCS_ENUM: {
            *value = caps->cap_vmcs_enum;
            return true;
        }
        case MSR_IA32_VMX_PROCBASED_CTLS2: {
            *value = caps->cap_proc2;
            return true;
        }
        case MSR_IA32_VMX_TRUE_PINBASED_CTLS: {
            *value = caps->cap_true_pin;
            return true;
        }
        case MSR_IA32_VMX_TRUE_PROCBASED_CTLS: {
            *value = caps->cap_true_proc;
            return true;
        }
        case MSR_IA32_VMX_TRUE_EXIT_CTLS: {
            *value = caps->cap_true_exit;
            return true;
        }
        case MSR_IA32_VMX_TRUE_ENTRY_CTLS: {
            *value = caps->cap_true_entry;
            return true;
        }
        // It exists only with EPT or VPIDs (SDM 325462-093 Vol. 3D, A.10).
        case MSR_IA32_VMX_EPT_VPID_CAP: {
            *fault = (caps->cap_proc2 >> 32 & (PROC2_EPT | PROC2_VPID)) == 0;
            *value = caps->cap_ept_vpid;
            return true;
        }
        // It exists only with VM functions (SDM 325462-093 Vol. 3D, A.11).
        case MSR_IA32_VMX_VMFUNC: {
            *fault = (caps->cap_proc2 >> 32 & PROC2_VMFUNC) == 0;
            *value = caps->cap_vmfunc;
            return true;
        }
        // It exists where the tertiary controls do (SDM 325462-093 Vol. 3D,
        // A.3.4).
        case MSR_IA32_VMX_PROCBASED_CTLS3: {
            *fault = (caps->cap_true_proc >> 32 & PROC_TERTIARY_CONTROLS) == 0;
            *value = caps->cap_proc3;
            return true;
        }
        // It exists where the secondary VM-exit controls do (SDM 325462-093
        // Vol. 3D, A.4.2).
        case MSR_IA32_VMX_EXIT_CTLS2: {
            *fault = ((uint32_t)(caps->cap_true_exit >> 32) & EXIT_ACTIVATE_SECONDARY) == 0;
            *value = caps->cap_exit2;
            return true;
        }
        default: {
            return false;
        }
    }
}

bool nvmx_wrmsr(struct vcpu *v, uint32_t msr, uint64_t value, bool *fault) {
    (void)v;
    (void)value;
    *fault = false;
    if (!nvmx_enabled || msr < MSR_IA32_VMX_BASIC || msr > MSR_IA32_VMX_EXIT_CTLS2) {
        return false;
    }
    // The capability MSRs are read-only.
    *fault = true;
    return true;
}

bool nvmx_cr_allowed(struct vcpu *v, unsigned int cr, uint64_t value) {
    const struct nvmx_caps *caps = nc();
    struct nvmx *n = v->nvmx;
    if (cr == 4 && (value & CR4_VMXE) != 0 && !nvmx_enabled) {
        return false;
    }
    if (n == NULL || !n->vmxon) {
        return true;
    }
    // VMX operation keeps CR0 and CR4 to the fixed bits (SDM 325462-093 Vol.
    // 3C, 26.8).
    if (cr == 0) {
        return (value & caps->cap_cr0_fixed0) == caps->cap_cr0_fixed0
            && (value & ~caps->cap_cr0_fixed1) == 0;
    }
    return (value & caps->cap_cr4_fixed0) == caps->cap_cr4_fixed0
        && (value & ~caps->cap_cr4_fixed1) == 0;
}

bool nvmx_ept_active(struct vcpu *v) {
    return v->nvmx != NULL && v->nvmx->in_l2 && ept12(v->nvmx);
}

// A prefix size other than 0 leaves to ordinary paging the addresses whose bit
// 63 is clear (SDM 325462-093 Vol. 3A, 5.5.1).
bool nvmx_hlat_root(struct vcpu *v, uintptr_t linear, uint64_t *hlatp) {
    struct nvmx *n = v->nvmx;
    if (n == NULL || !n->in_l2 || (proc3_12(n) & PROC3_HLAT) == 0
     || (get12(n, VMCS_HLAT_PREFIX_SIZE) != 0 && (linear >> 63) == 0)) {
        return false;
    }
    *hlatp = get12(n, VMCS_HLATP);
    return true;
}

bool nvmx_ept_translate(
    struct vcpu *v,
    uintptr_t gpa,
    uint64_t access,
    uintptr_t linear,
    uint64_t *out
) {
    struct nvmx *n = v->nvmx;
    if (n->pending) {
        return false;
    }
    struct ept12_walk w;
    int walk_result = ept12_walk(n, gpa, access, &w);
    if (walk_result == EPT12_MAPPED) {
        *out = w.gpa;
        return true;
    }
    n->pending = true;
    n->pending_info = 0;
    n->pending_error = 0;
    n->pending_gpa = gpa;
    n->pending_linear = (access & EPT_QUAL_LINEAR) != 0 ? linear : 0;
    if (walk_result == EPT12_MISCONFIG) {
        n->pending_reason = EXIT_REASON_EPT_MISCONFIG;
        n->pending_qual = 0;
    } else if (walk_result == EPT12_PML_FULL) {
        n->pending_reason = EXIT_REASON_PML_FULL;
        n->pending_qual = 0;
    } else {
        n->pending_reason = EXIT_REASON_EPT_VIOLATION;
        n->pending_qual = ept12_qual(n, w.access, &w);
    }
    return false;
}

bool nvmx_exit_pending(struct vcpu *v) {
    return v->nvmx != NULL && v->nvmx->pending;
}

// SDM 325462-093 Vol. 3C, 28.2: a page fault takes bit 14 of the bitmap where
// its error code matches, else the other way.
bool nvmx_exception(
    struct vcpu *v,
    uint8_t vector,
    bool has_error,
    uint32_t error,
    uint64_t qual
) {
    struct nvmx *n = v->nvmx;
    if (n == NULL || !n->in_l2) {
        return false;
    }
    if (n->pending) {
        return true;
    }
    bool exits = ((get12(n, VMCS_EXCEPTION_BITMAP) >> vector) & 1) != 0;
    if (vector == 14) {
        uint32_t mask = (uint32_t)get12(n, VMCS_PF_ERROR_MASK);
        uint32_t match = (uint32_t)get12(n, VMCS_PF_ERROR_MATCH);
        exits = exits == ((error & mask) == match);
    }
    if (!exits) {
        return false;
    }
    n->pending = true;
    n->pending_reason = EXIT_REASON_EXCEPTION_NMI;
    n->pending_info = INTR_INFO_VALID | INTR_TYPE_HW_EXCEPTION | vector;
    n->pending_error = 0;
    if (has_error) {
        n->pending_info |= INTR_INFO_ERROR_CODE;
        n->pending_error = error;
    }
    n->pending_qual = qual;
    n->pending_gpa = 0;
    n->pending_linear = 0;
    return true;
}

// The guest's interrupt with the notification vector of its guest's posted
// interrupts, while its guest runs, is a notification (SDM 325462-093 Vol. 3C,
// 32.6). The vCPU may leave its guest meanwhile and not see it.
bool nvmx_posted_notification(struct vcpu *v, uint8_t vector) {
    struct nvmx *n = v->nvmx;
    if (n == NULL || atomic_load_explicit(&n->pi_vector, memory_order_seq_cst) != vector) {
        return false;
    }
    if (ipiv_moved(n)) {
        return true;
    }
    atomic_store_explicit(&n->pi_pending, true, memory_order_seq_cst);
    bool taken = atomic_load_explicit(&n->pi_vector, memory_order_seq_cst) == vector
              || !atomic_exchange_explicit(&n->pi_pending, false, memory_order_seq_cst);
    if (taken && v->cpu != this_cpu()) {
        lapic_send_ipi(v->cpu->apic_id, ICR_DELIVERY_FIXED | VLAPIC_NESTED_POSTED_VECTOR);
    }
    return taken;
}

void nvmx_kicked(struct vcpu *v) {
    if (v != NULL && atomic_load_explicit(&ipiv_used_count, memory_order_relaxed) != 0) {
        ipiv_forward(v);
    }
}

bool nvmx_monitor_trap_flag(struct vcpu *v) {
    struct nvmx *n = v->nvmx;
    return n != NULL && n->in_l2 && (get12(n, VMCS_PROC_CONTROLS) & PROC_MONITOR_TRAP_FLAG) != 0;
}

// The processor did not run the instruction, which would have made the exit
// itself, leaving its debug traps pending (SDM 325462-093 Vol. 3C, 28.5.2):
// the pending debug exceptions field has DR6's B0-B3 and BS where DR6 does,
// and bit 12 for an enabled breakpoint (Table 27-4).
bool nvmx_monitor_trap(struct vcpu *v, uint64_t dr6) {
    if (!nvmx_monitor_trap_flag(v)) {
        return false;
    }
    struct nvmx *n = v->nvmx;
    if (n->pending) {
        return true;
    }
    uint64_t pending = dr6 & (PENDING_DBG_BS | 0xf);
    if ((dr6 & 0xf) != 0) {
        pending |= PENDING_DBG_ENABLED;
    }
    if (pending != 0) {
        vmx_write(VMCS_GUEST_PENDING_DBG, vmx_read(VMCS_GUEST_PENDING_DBG) | pending);
    }
    n->pending = true;
    n->pending_reason = EXIT_REASON_MONITOR_TRAP;
    n->pending_info = 0;
    n->pending_error = 0;
    n->pending_qual = 0;
    n->pending_gpa = 0;
    n->pending_linear = 0;
    return true;
}

void nvmx_arm_timer(struct vcpu *v) {
    struct nvmx *n = v->nvmx;
    if (n == NULL || !n->in_l2 || (get12(n, VMCS_PIN_CONTROLS) & PIN_PREEMPTION_TIMER) == 0) {
        return;
    }
    uint64_t pin = vmx_read(VMCS_PIN_CONTROLS) & ~(uint64_t)PIN_PREEMPTION_TIMER;
    if (!v->stepping) {
        pin |= PIN_PREEMPTION_TIMER;
        vmx_write(VMCS_PREEMPTION_TIMER, timer_left(n));
    }
    vmx_write(VMCS_PIN_CONTROLS, pin);
}

uint64_t nvmx_ept_pointer(struct vcpu *v) {
    if (!nvmx_ept_active(v)) {
        return 0;
    }
    return ept02_pointer(v->nvmx);
}

void nvmx_gpt_changed(struct vcpu *v) {
    if (v->nvmx != NULL) {
        ept02_drop_all(v->nvmx);
    }
}
