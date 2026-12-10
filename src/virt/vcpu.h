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

#ifndef VIRT__VCPU_H
#define VIRT__VCPU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdnoreturn.h>
#include <virt/mtrr.h>

// Indexed by the register numbers used in instruction encodings. The RSP slot
// is unused: the guest's RSP lives in the VMCS or VMCB.
struct vcpu_gprs {
    uint64_t rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
};

#define VCPU_SEG_ES 0
#define VCPU_SEG_CS 1
#define VCPU_SEG_SS 2
#define VCPU_SEG_DS 3
#define VCPU_SEG_FS 4
#define VCPU_SEG_GS 5
#define VCPU_SEG_LDTR 6
#define VCPU_SEG_TR 7
#define VCPU_SEG_GDTR 8
#define VCPU_SEG_IDTR 9

// Attributes are in the VMCB's packed form: descriptor bits 47:40 in bits 7:0
// and descriptor bits 55:52 in bits 11:8, plus VCPU_SEG_UNUSABLE.
#define VCPU_SEG_L ((uint32_t)1 << 9)
#define VCPU_SEG_DB ((uint32_t)1 << 10)
#define VCPU_SEG_UNUSABLE ((uint32_t)1 << 16)

struct vcpu_segment {
    uint16_t selector;
    uint32_t attrib;
    uint32_t limit;
    uintptr_t base;
};

// The processor's operating mode, short of the general registers.
struct vcpu_mode {
    uint64_t cr0;
    uint64_t cr3;
    uint64_t cr4;
    uint64_t efer;
    uint64_t rflags;
    struct vcpu_segment segs[VCPU_SEG_IDTR + 1];
};

#define VCPU_SIPI_RUNNING (-2)
#define VCPU_SIPI_WAITING (-1)

// The most of the guest's monitor line that the hypervisor keeps (mwait.c).
#define VCPU_MONITOR_LINE_MAX 256

struct cpu;
struct mmio_step;
struct run_state;
struct nsvm;
struct nvmx;
struct thread;
struct vlapic;
struct vmcb;
struct vmx_vmcs_cache;

struct vcpu {
    // Must come first: the entry stubs address it from the struct's start.
    struct vcpu_gprs gprs;

    struct cpu *cpu;

    // VMX.
    void *vmcs;
    uintptr_t vmcs_pa;
    bool vmx_launched;
    struct vmx_vmcs_cache *vmcs_cache;

    // SVM.
    struct vmcb *vmcb;
    uintptr_t vmcb_pa;
    // The VMCB as the last exit left it, for its clean bits.
    uint8_t *vmcb_seen;
    // Whether the vCPU is in the guest or entering it, for AVIC's doorbells.
    _Atomic(bool) in_guest;
    // The instruction bytes the processor fetched for the exit at hand, at
    // fetched_rip, if fetched_count is not 0.
    uint8_t fetched[15];
    size_t fetched_count;
    uint64_t fetched_rip;
    // The gpt_generation the vCPU's TLB is current with.
    uint64_t gpt_generation;
    // Whether the guest's RTC lets the vCPU reach the machine's RTC data port
    // itself, unless cmos_reclaims() moved on from rtc_reclaims, whether its
    // I/O bitmaps let it, and whether it is in the guest with them
    // (virt/rtc.c).
    bool rtc_lent;
    bool rtc_bitmaps;
    uint64_t rtc_reclaims;
    _Atomic(bool) rtc_in_guest;

    // An event whose delivery an exit cut short, to deliver again, with its
    // error code, its event data for FRED, and, for VMX's software events,
    // instruction length: in the format VMX's interruption information and
    // SVM's events share.
    uint32_t redeliver;
    uint32_t redeliver_error;
    uint64_t redeliver_data;
    size_t redeliver_length;
    // Whether vcpu_inject_exception() set up an event for the coming entry.
    bool injecting;
    // Whether an NMI waits for the guest, and the NMI-source bitmap of those
    // it stands for (event.c).
    bool nmi_pending;
    uint16_t nmi_sources;
    struct vlapic *vlapic;
    struct nvmx *nvmx;
    struct nsvm *nsvm;
    // Whether the guest runs one instruction against emulated memory's values,
    // which mmio.c sets up, or ignoring an x87 error (ferr.c), and what SVM's
    // stepping changed.
    bool stepping;
    struct mmio_step *step;
    bool step_tf;
    // Whether the stepped instruction loaded RFLAGS, its trap flag included.
    bool step_flags_loaded;
    uint64_t step_dr6;
    uint32_t step_exceptions;
    uint64_t step_debugctl;
    // Whether FERR# reports an x87 error of its, whether an instruction steps
    // ignoring one, and the status word's flags put aside meanwhile.
    bool ferr;
    bool ferr_step;
    uint16_t ferr_flags;
    // DR6's B0-B3 bits for the guest's breakpoints that the accesses the
    // hypervisor carries out for it hit: a debug trap once the instruction, or
    // its string iteration, ends.
    uint64_t db_pending;
    // Set by an emulated device's write that it is not done with, which then
    // runs again once the guest took its events.
    bool mmio_retry;
    // A port's handler says the same of the access it was given, which is not
    // to happen yet, and a hypercall, that it set where the guest goes on.
    bool io_retry;
    // Set for work the hypervisor left for a later exit, which comes once the
    // guest has run as long as the hypervisor last did (vlapic.c).
    bool exit_after_turn;
    // By the TSC, until when threads that the guest does not wait on wait
    // while it runs, and when the processor's timer brings their next turn, 0
    // for none (vlapic.c).
    uint64_t threads_after;
    uint64_t threads_due;
    // The line the guest's MONITOR armed, as the hypervisor reaches it, or
    // NULL, and what it held then; while the vCPU waits in MWAIT, its hint,
    // its extensions, whether it is MWAITX, and MWAITX's deadline by the TSC,
    // or 0 (mwait.c).
    uint8_t *monitor_line;
    uint8_t monitor_copy[VCPU_MONITOR_LINE_MAX];
    uint32_t mwait_hint;
    uint32_t mwait_extensions;
    bool mwait_x;
    uint64_t mwait_deadline;

    // The guest's MTRRs: the default type, the fixed ranges, and the variable
    // ranges' bases and masks, whose address bits are the vCPU's processor's.
    uint64_t mtrr_def_type;
    uint64_t mtrr_fixed[MTRR_FIXED_COUNT];
    uint64_t mtrr_variable[2 * MTRR_VARIABLE_COUNT];
    uint64_t mtrr_address_mask;
    // The guest's copies of the IA32_MISC_ENABLE bits the processor's keep
    // clear (msr.c).
    uint64_t misc_enable;
    // The guest's IA32_MCG_CTL where the processor gets another (msr.c).
    uint64_t mcg_ctl;
    // Whether the guest turned CPUID faulting on, its HWCR's bits that are the
    // vCPU's own, and its Wrap32Dis (msr.c).
    bool cpuid_faulting;
    uint32_t hwcr_own;
    bool hwcr_wrap32_dis;
    // The guest's own AMD memory routing (msr.c): SYSCFG, the IORRs, the tops
    // of memory, and the configuration space window.
    uint64_t amd_syscfg;
    uint64_t amd_iorr[4];
    uint64_t amd_top_mem;
    uint64_t amd_top_mem2;
    uint64_t amd_mmio_cfg_base;
    // AMD's CPUID override MSRs, MSRC001_1002 to MSRC001_1005 (msr.c): the
    // processor's values, the guest's, and which ones the processor has.
    uint64_t amd_cpuid_hardware[4];
    uint64_t amd_cpuid[4];
    uint8_t amd_cpuid_present;
    // The guest's AMD core performance event selects (msr.c).
    uint64_t amd_perf_evt_sel[6];
    // The performance counters that count retired instructions, and those that
    // count retired branch instructions, as the guest has programmed them:
    // bits 0 to 30 the general ones, bit 31 fixed counter 0 (pmu.c).
    uint32_t pmu_instructions;
    uint32_t pmu_branches;
    // The guest's TSC is the processor's plus this, and its IA32_TSC_ADJUST is
    // its own (msr.c).
    uint64_t tsc_offset;
    uint64_t tsc_adjust;

    // What the guest believes CR0 and CR4 hold, for the bits the host owns.
    uint64_t cr0_shadow;
    uint64_t cr4_shadow;

    // Whether the vCPU waits for a start-up IPI, VCPU_SIPI_WAITING, or runs,
    // VCPU_SIPI_RUNNING, or else, where the processor cannot wait for one in
    // the guest, the vector of the one passed on to it.
    _Atomic(int32_t) sipi;
    // Whether an INIT came, which a start-up IPI follows: the processor stays
    // out of the idle ones until the vCPU next halts.
    _Atomic(bool) starting;
    // The epoch of the last pause of the others' that the vCPU stayed out of
    // the guest for.
    _Atomic(uint64_t) paused_epoch;

    // The mode the legacy BIOS's 16-bit code was in when it last switched to
    // its 32-bit flat mode, for HYPERCALL_CALL32_*, and whether it did since
    // the vCPU powered on.
    bool call32_entered;
    struct vcpu_mode call32_saved;
    // For profile.c: the exit being handled, and when it began.
    unsigned int profile_slot;
    uint64_t profile_tsc;
    // The last exit's VMX basic exit reason or SVM exit code, for panics,
    // which another processor's may tell.
    _Atomic(uint32_t) last_exit;
    // What the exit being handled reached, for the watchdog: a trapped port,
    // or an emulated page at a guest-physical address.
    bool exit_at_port;
    uint16_t exit_port;
    bool exit_at_page;
    uint64_t exit_gpa;
    // Whether it stopped for the machine to sleep.
    _Atomic(bool) parked;
    // What runs keep (virt/run.c).
    struct run_state *run;
};

struct vcpu *vcpu_create(struct cpu *cpu);
// The vCPU as after a power-on reset, its allocations kept, for the guest's
// wake from a sleeping state; the boot processor's at its reset vector.
void vcpu_power_on(struct vcpu *v);
noreturn void vcpu_run(struct vcpu *v);

// Catches up with what changed while the vCPU was out of the guest, and sets
// up what it gets on entering it.
void vcpu_before_entry(struct vcpu *v);

// Makes the CPU's vCPU leave the guest, if it runs it, for vcpu_before_entry()
// to see what changed.
void vcpu_kick(struct cpu *cpu);
// Gives the vCPU the I/O bitmaps every vCPU shares, or those that let it reach
// the port virt_io_lend() gave, for its entries into the guest itself, not the
// guest's guest.
void vcpu_set_io_bitmaps(struct vcpu *v, bool lent);
// An interrupt of the hypervisor's own pending at the entry, which ends it
// right after any event it delivers.
void vcpu_exit_soon(struct vcpu *v);
// An exit once the guest has had a turn as long as the hypervisor's since its
// slice started, for work left to carry on with then.
void vcpu_exit_after_turn(struct vcpu *v);

// Interrupts the processor's halt, as one waiting for a start-up IPI is in.
void vcpu_wake(struct cpu *cpu);
// Wakes another processor whose vCPU is idle, where it sleeps, for work that
// waits for one.
void vcpu_wake_idle(void);

// INIT# from the chipset, which reaches every processor, as an INIT IPI does,
// and leaves one that waits for a start-up IPI waiting.
void vcpu_init_all(void);
// Logs that the guest resets the machine through how, from this processor's
// vCPU, where its code was and whether it ran a guest of its own.
void vcpu_log_reset(const char *how);

// Waits in the hypervisor, taking interrupts, until ends() holds: halted, or
// in idle() where given, or spinning where nothing would interrupt the halt in
// time.
void vcpu_wait(
    struct vcpu *v,
    bool (*ends)(struct vcpu *v),
    void (*idle)(struct vcpu *v),
    bool spin
);
// The guest's HLT, which waits in the hypervisor, as an interrupt that only
// becomes deliverable while the guest halts must end it.
void vcpu_halt(struct vcpu *v);

// Keeps every other vCPU out of the guest until vcpu_resume_others(), and
// whether vCPUs can be single-stepped and making them.
void vcpu_pause_others(void);
void vcpu_resume_others(void);
// Whether this processor has the others paused.
bool vcpu_others_paused(void);
// Whether another processor waits for this one to pause.
bool vcpu_pause_pending(void);
// Waits out another processor's pause of this one's guest, if any, as work
// that may take a while does between steps.
void vcpu_serve_pause(void);
bool vcpu_can_single_step(void);
void vcpu_single_step(struct vcpu *v, bool on);
// The guest's next instruction runs before any maskable interrupt it would
// otherwise take first.
void vcpu_interrupt_shadow(struct vcpu *v);
// The same for a load of SS by MOV or POP that the guest's last instruction
// made (SDM 325462-093 Vol. 3A, 7.8.3).
void vcpu_ss_shadow(struct vcpu *v);
// Which of those the guest's next instruction comes under, as VCPU_SHADOW_*,
// SVM's one shadow taken as STI's; and their end, once that instruction is
// done.
#define VCPU_SHADOW_NONE 0
#define VCPU_SHADOW_STI 1
#define VCPU_SHADOW_SS 2
int vcpu_shadow(struct vcpu *v);
void vcpu_shadow_end(struct vcpu *v);
// The end of a step, mmio.c's or ferr.c's.
void vcpu_step_done(struct vcpu *v);

uint64_t vcpu_rip(struct vcpu *v);
void vcpu_set_rip(struct vcpu *v, uintptr_t rip);
uint64_t vcpu_rsp(struct vcpu *v);
void vcpu_set_rsp(struct vcpu *v, uintptr_t rsp);
// The general register of the vCPU on this processor that an encoding numbers,
// APX's R16 to R31 included.
uint64_t vcpu_gpr(struct vcpu *v, unsigned int reg);
void vcpu_set_gpr(struct vcpu *v, unsigned int reg, uint64_t value);
uint64_t vcpu_rflags(struct vcpu *v);
void vcpu_set_rflags(struct vcpu *v, uint64_t rflags);
uint64_t vcpu_cr0(struct vcpu *v);
// What a write of value leaves in CR0: its reserved bits ignore writes, and ET
// reads as 1, as Linux 7.3.8's KVM has them (regs.c, kvm_set_cr0()).
uint64_t vcpu_cr0_written(uint64_t value);
uint64_t vcpu_cr3(struct vcpu *v);
uint64_t vcpu_cr4(struct vcpu *v);
uint64_t vcpu_efer(struct vcpu *v);
// A 64-bit mode data access's linear address through a segment, without the
// metadata LAM masks (SDM 325462-093 Vol. 3A, 4.4.2) or the bits Upper Address
// Ignore leaves out (APM 24593 rev. 3.45, 5.10.2).
uint64_t vcpu_untagged(struct vcpu *v, size_t reg, uintptr_t linear);
void vcpu_get_seg(struct vcpu *v, size_t reg, struct vcpu_segment *seg);
void vcpu_set_seg(struct vcpu *v, size_t reg, const struct vcpu_segment *seg);
// A segment register load in real or virtual-8086 mode: the selector, and the
// base its sixteenfold, the limit and attributes as they are.
void vcpu_load_real_segment(struct vcpu *v, size_t reg, uint16_t selector);
// One field of vcpu_get_seg()'s, read alone, as each costs a VMREAD with VMX,
// which traps under nested virtualisation.
uint16_t vcpu_seg_selector(struct vcpu *v, size_t reg);
uint64_t vcpu_seg_base(struct vcpu *v, size_t reg);
uint32_t vcpu_seg_limit(struct vcpu *v, size_t reg);
uint32_t vcpu_seg_attrib(struct vcpu *v, size_t reg);
// The guest's CPL, SS's DPL.
unsigned int vcpu_cpl(struct vcpu *v);
void vcpu_save_mode(struct vcpu *v, struct vcpu_mode *mode);
void vcpu_load_mode(struct vcpu *v, const struct vcpu_mode *mode);

// Advances RIP past the instruction that caused the current exit.
void vcpu_skip_instruction(struct vcpu *v);
// Moves past length bytes of instruction, as completing it does, with the
// single-step trap the guest's TF asks for.
void vcpu_advance(struct vcpu *v, size_t length);
// Whether the guest single-steps, and its trap after an instruction, or a
// string instruction's iteration, that the hypervisor carried out for it.
bool vcpu_guest_tf(struct vcpu *v);
// Whether the guest's TF asked for a trap after the instruction that SVM's
// stepping ran, as TF was as it began: with BTF only after a branch (SDM
// 325462-093 Vol. 3B, 20.4.3; APM 24593 rev. 3.46, 13.1.6.2).
bool vcpu_step_tf(struct vcpu *v, bool branch);
void vcpu_step_trap(struct vcpu *v);
// A debug trap with the given DR6 bits, as the processor raises one.
void vcpu_debug_trap(struct vcpu *v, uint64_t dr6);
// Where an access the hypervisor carries out for the guest meets the guest's
// data and I/O breakpoints.
void vcpu_data_access(struct vcpu *v, uintptr_t linear, size_t size, bool write);
void vcpu_io_access(struct vcpu *v, uint16_t port, size_t size);
// Whether the guest has any breakpoint enabled, which accesses carried out for
// it would have to be checked against.
bool vcpu_breakpoints_armed(struct vcpu *v);
// Whether the processor records the guest's branches: in LBRs, legacy or
// architectural, or as branch trace messages.
bool vcpu_branches_recorded(struct vcpu *v);
// The guest's IA32_DEBUGCTL: VMX switches it, as SVM does with LBR
// virtualisation; without, the processor's is the guest's.
uint64_t vcpu_debugctl(struct vcpu *v);
// The guest's IA32_S_CET.
uint64_t vcpu_s_cet(struct vcpu *v);
// The debug trap for the breakpoints those hit, and the single step asked for.
void vcpu_debug_traps(struct vcpu *v, bool single_step);
// After an instruction, or a string instruction's iteration, the hypervisor
// carried out: the trap the guest's TF asks for, or the MTF exit the guest
// asks its guest to make; and whether either stops the guest after each.
void vcpu_step_boundary(struct vcpu *v);
bool vcpu_stepped(struct vcpu *v);
void vcpu_inject_exception(struct vcpu *v, uint8_t vector, bool has_error, uint32_t error);
void vcpu_inject_page_fault(struct vcpu *v, uintptr_t linear, uint32_t error);
// An exception with the event data that FRED event delivery saves for it,
// which is a debug exception's DR6 bits and a page fault's address, the
// qualifications of their exits (SDM 325462-093 Vol. 3A, 8.3.2.1).
void vcpu_inject_exception_data(
    struct vcpu *v,
    uint8_t vector,
    bool has_error,
    uint32_t error,
    uint64_t data
);
// Whether the guest may have FRED, and the event data for the event the coming
// entry injects, which FRED event delivery saves (SDM 325462-093 Vol. 3C,
// 29.6.1.1; AMD 69191 rev. 1.10).
bool vcpu_fred(void);
void vcpu_set_event_data(struct vcpu *v, uint64_t data);

// The processor's state after a reset: real mode at F000:FFF0, CS's base at
// FFFF0000h.
void vcpu_set_reset_state(struct vcpu *v);
// Puts the vCPU in the state the processor has after INIT, in real mode at
// cs:ip, as for a start-up IPI or the reset vector.
void vcpu_set_real_mode(struct vcpu *v, uint16_t cs, uint16_t ip);

// Makes an application processor's vCPU wait for a start-up IPI, as after an
// INIT.
void vcpu_wait_for_sipi(struct vcpu *v);
// From an exit of v's, runs t, which the guest waits on, with interrupts on,
// so that any of them preempts it for the guest.
void vcpu_thread_run(struct vcpu *v, struct thread *t);
// From an exit of v's, runs the AML thread for a call that the guest waits on,
// as vcpu_thread_run() runs a thread.
void vcpu_acpi_slice(struct vcpu *v);
// An INIT for the vCPU, and a start-up IPI with its vector.
void vcpu_init_signal(struct vcpu *v);
void vcpu_startup(struct vcpu *v, uint8_t vector);

#endif
