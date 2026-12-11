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
#include <virt/vcpu.h>
#include <hw/acpi.h>
#include <hw/lapic.h>
#include <lib/heap.h>
#include <lib/log.h>
#include <lib/printf.h>
#include <lib/spinlock.h>
#include <lib/time.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/cpu.h>
#include <sys/fixup.h>
#include <sys/smp.h>
#include <sys/thread.h>
#include <sys/x86.h>
#include <virt/cpuid.h>
#include <virt/event.h>
#include <virt/ferr.h>
#include <virt/gpt.h>
#include <virt/hv_timer.h>
#include <virt/insn.h>
#include <virt/log_save.h>
#include <virt/mmio.h>
#include <virt/msr.h>
#include <virt/mtrr.h>
#include <virt/nsvm.h>
#include <virt/nvmx.h>
#include <virt/pci_virt.h>
#include <virt/pit.h>
#include <virt/pmu.h>
#include <virt/profile.h>
#include <virt/rtc.h>
#include <virt/sleep.h>
#include <virt/svm.h>
#include <virt/usb.h>
#include <virt/usb_disk.h>
#include <virt/vacpi.h>
#include <virt/vga.h>
#include <virt/virt.h>
#include <virt/vlapic.h>
#include <virt/vmx.h>

#define MSR_DR1_ADDR_MASK 0xc0011019
#define MSR_DR0_ADDR_MASK 0xc0011027

#define DR6_BS ((uint64_t)1 << 14)
// The bits FRED's event data for a debug exception has where DR6 does: B3-B0,
// BD, and BS (SDM 325462-093 Vol. 3A, 8.3.2.1).
#define DR6_FRED_DATA ((uint64_t)0x600f)
#define DR7_GD ((uint32_t)1 << 13)

// XSAVE's standard format: its header, and APX's state component, R16 to R31
// (Intel APX 355828-009, 3.1.4.3.2).
#define XSAVE_HEADER 512
#define XSAVE_HEADER_SIZE 64
#define XSAVE_APX_OFFSET 960
#define XSAVE_APX_SIZE 128

// Exits that keep a CPU from the guest for longer than this get reported.
#define WATCHDOG_NS ((uint32_t)5000000)
#define WATCHDOG_REPORT_NS ((uint64_t)1000000000)

struct vcpu *vcpu_create(struct cpu *cpu) {
    struct vcpu *v = kmalloc(sizeof(struct vcpu));
    v->cpu = cpu;
    atomic_store_explicit(&v->sipi, VCPU_SIPI_RUNNING, memory_order_release);
    cpu->vcpu = v;
    if (virt_vmx) {
        vmx_vcpu_init(v);
    } else {
        svm_vcpu_init(v);
    }
    vlapic_create(v);
    mtrr_vcpu_init(v);
    msr_vcpu_init(v);
    nvmx_vcpu_init(v);
    nsvm_vcpu_init(v);
    return v;
}

void vcpu_power_on(struct vcpu *v) {
    atomic_store_explicit(&v->sipi, VCPU_SIPI_RUNNING, memory_order_release);
    // The guest's guest goes with the power-on, as the processor leaves guest
    // mode at a reset.
    nvmx_vcpu_leave(v);
    nsvm_vcpu_leave(v);
    if (virt_vmx) {
        vmx_vcpu_power_on(v);
    } else {
        svm_vcpu_power_on(v);
    }
    vlapic_power_on(v);
    mtrr_vcpu_init(v);
    msr_vcpu_init(v);
    nvmx_vcpu_power_on(v);
    nsvm_vcpu_power_on(v);
    v->fetched_count = 0;
    v->redeliver = 0;
    v->injecting = false;
    v->nmi_pending = false;
    v->nmi_sources = 0;
    v->stepping = false;
    v->step_tf = false;
    v->step_flags_loaded = false;
    v->ferr = false;
    v->ferr_step = false;
    v->db_pending = 0;
    v->mmio_retry = false;
    v->io_retry = false;
    v->exit_after_turn = false;
    v->threads_after = 0;
    v->threads_due = 0;
    v->monitor_line = NULL;
    v->mwait_deadline = 0;
    v->call32_entered = false;
    // The I/O bitmaps vmx_vcpu_power_on() and svm_vcpu_power_on() set.
    v->rtc_lent = false;
    v->rtc_bitmaps = false;
    if (v->cpu->bsp) {
        vcpu_set_reset_state(v);
    }
}

static struct spinlock world_lock;
static _Atomic(struct cpu *) world_owner;
// Odd while the others are paused.
static _Atomic(uint64_t) world_epoch;
// Whether the pausing processor had interrupts on, which it has off until it
// resumes the others, so that a thread pausing them stays on the processor it
// paused them from.
static bool world_interrupts;

// Each vCPU says which pause it stays out of the guest for, so that one that
// comes from waiting for a start-up IPI meanwhile, which counts as out of the
// guest, says so only for itself.
static void service_pause(struct vcpu *v) {
    for (;;) {
        uint64_t epoch = atomic_load_explicit(&world_epoch, memory_order_seq_cst);
        if ((epoch & 1) == 0
         || atomic_load_explicit(&world_owner, memory_order_acquire) == v->cpu) {
            return;
        }
        atomic_store_explicit(&v->paused_epoch, epoch, memory_order_release);
        while (atomic_load_explicit(&world_epoch, memory_order_acquire) == epoch) {
            cpu_relax();
        }
    }
}

void vcpu_serve_pause(void) {
    // One waiting for a start-up IPI stays out of the guest, and no pause
    // waits for it.
    struct vcpu *v = this_cpu()->vcpu;
    if (atomic_load_explicit(&v->sipi, memory_order_acquire) != VCPU_SIPI_WAITING) {
        service_pause(v);
    }
}

// Whether the vCPU stays out of the guest for the pause of epoch: it said so,
// or it waits for a start-up IPI, after which it sees to the pause before it
// enters the guest.
static bool out_for(const struct cpu *cpu, uint64_t epoch) {
    const struct vcpu *v = cpu->vcpu;
    if (v == NULL || !atomic_load_explicit(&cpu->online, memory_order_acquire)) {
        return true;
    }
    return atomic_load_explicit(&v->paused_epoch, memory_order_acquire) == epoch
        || atomic_load_explicit(&v->sipi, memory_order_seq_cst) == VCPU_SIPI_WAITING;
}

void vcpu_pause_others(void) {
    bool interrupts = (read_rflags() & RFLAGS_IF) != 0;
    cli();
    struct cpu *self = this_cpu();
    // Another pause may come first, which this one must not hold up.
    while (!spinlock_try(&world_lock)) {
        service_pause(self->vcpu);
        cpu_relax();
    }
    world_interrupts = interrupts;
    atomic_store_explicit(&world_owner, self, memory_order_relaxed);
    uint64_t epoch = atomic_fetch_add_explicit(&world_epoch, 1, memory_order_seq_cst) + 1;
    for (size_t i = 0; i < smp_cpu_count(); i++) {
        struct cpu *cpu = smp_cpu(i);
        if (cpu != self && !out_for(cpu, epoch)) {
            vcpu_kick(cpu);
        }
    }
    // Each in turn, as each may go into or out of waiting for a start-up IPI
    // meanwhile.
    for (size_t i = 0; i < smp_cpu_count(); i++) {
        struct cpu *cpu = smp_cpu(i);
        while (cpu != self && !out_for(cpu, epoch)) {
            cpu_relax();
        }
    }
}

void vcpu_resume_others(void) {
    bool interrupts = world_interrupts;
    atomic_store_explicit(&world_owner, NULL, memory_order_relaxed);
    atomic_fetch_add_explicit(&world_epoch, 1, memory_order_seq_cst);
    spinlock_release(&world_lock);
    if (interrupts) {
        sti();
    }
}

bool vcpu_pause_pending(void) {
    uint64_t epoch = atomic_load_explicit(&world_epoch, memory_order_acquire);
    return (epoch & 1) != 0
        && atomic_load_explicit(&world_owner, memory_order_acquire) != this_cpu();
}

bool vcpu_others_paused(void) {
    return atomic_load_explicit(&world_owner, memory_order_relaxed) == this_cpu();
}

void vcpu_step_done(struct vcpu *v) {
    if (ferr_stepping(v)) {
        ferr_step_done(v);
    } else {
        mmio_step_done(v);
    }
}

bool vcpu_can_single_step(void) {
    return !virt_vmx || vmx_monitor_trap_supported();
}

uint64_t vcpu_debugctl(struct vcpu *v) {
    if (virt_vmx) {
        return vmx_read(VMCS_GUEST_DEBUGCTL);
    }
    return svm_caps()->lbr_virtualisation ? v->vmcb->save.dbgctl : rdmsr(MSR_IA32_DEBUGCTL);
}

static void set_guest_debugctl(struct vcpu *v, uint64_t value) {
    if (virt_vmx) {
        vmx_write(VMCS_GUEST_DEBUGCTL, value);
    } else if (svm_caps()->lbr_virtualisation) {
        v->vmcb->save.dbgctl = value;
    } else {
        wrmsr(MSR_IA32_DEBUGCTL, value);
    }
}

// The faults a stepped instruction may raise, which SVM intercepts so that the
// step ends there.
#define STEP_EXCEPTIONS \
    ((uint32_t)1 << 0 | (uint32_t)1 << 1 | (uint32_t)1 << 5 | (uint32_t)1 << 6 \
   | (uint32_t)1 << 7 | (uint32_t)1 << 11 | (uint32_t)1 << 12 | (uint32_t)1 << 13 \
   | (uint32_t)1 << 14 | (uint32_t)1 << 16 | (uint32_t)1 << 17 | (uint32_t)1 << 19 \
   | (uint32_t)1 << 21)

void vcpu_single_step(struct vcpu *v, bool on) {
    if (virt_vmx) {
        uint64_t controls = vmx_read(VMCS_PROC_CONTROLS);
        vmx_write(
            VMCS_PROC_CONTROLS,
            on ? controls | PROC_MONITOR_TRAP_FLAG : controls & ~(uint64_t)PROC_MONITOR_TRAP_FLAG
        );
        return;
    }
    // SVM has no monitor trap flag: a single-step #DB instead.
    struct vmcb *vmcb = v->vmcb;
    if (on) {
        v->step_tf = (vmcb->save.rflags & RFLAGS_TF) != 0;
        v->step_dr6 = vmcb->save.dr6;
        v->step_exceptions = vmcb->control.intercept_exceptions;
        // The guest's BTF would let the instruction run on to the next branch
        // (APM 24593 rev. 3.45, 13.1.6.2).
        v->step_debugctl = vcpu_debugctl(v);
        if ((v->step_debugctl & DEBUGCTL_BTF) != 0) {
            set_guest_debugctl(v, v->step_debugctl & ~(uint64_t)DEBUGCTL_BTF);
        }
        vmcb->save.rflags |= RFLAGS_TF;
        vmcb->control.intercept_exceptions |= STEP_EXCEPTIONS;
        return;
    }
    if (!v->step_tf && !v->step_flags_loaded) {
        vmcb->save.rflags &= ~(uint64_t)RFLAGS_TF;
    }
    if ((v->step_debugctl & DEBUGCTL_BTF) != 0) {
        set_guest_debugctl(v, v->step_debugctl);
    }
    vmcb->save.dr6 = v->step_dr6;
    vmcb->control.intercept_exceptions = v->step_exceptions;
}

// An interrupt pending at VM entry would be delivered before the instruction
// (SDM 325462-093 Vol. 3C, 28.5.2). VM entry takes blocking by STI only with
// IF set, where no blocking by MOV SS, which blocks as much, is there already
// (29.3.1.5).
void vcpu_interrupt_shadow(struct vcpu *v) {
    if (!virt_vmx) {
        v->vmcb->control.interrupt_shadow |= 1;
        return;
    }
    uint64_t intr = vmx_read(VMCS_GUEST_INTERRUPTIBILITY);
    if ((vcpu_rflags(v) & RFLAGS_IF) != 0 && (intr & INTERRUPTIBILITY_MOV_SS) == 0) {
        vmx_write(VMCS_GUEST_INTERRUPTIBILITY, intr | INTERRUPTIBILITY_STI);
    }
}

void vcpu_ss_shadow(struct vcpu *v) {
    if (!virt_vmx) {
        v->vmcb->control.interrupt_shadow |= 1;
        return;
    }
    uint64_t intr = vmx_read(VMCS_GUEST_INTERRUPTIBILITY);
    vmx_write(
        VMCS_GUEST_INTERRUPTIBILITY,
        (intr & ~(uint64_t)INTERRUPTIBILITY_STI) | INTERRUPTIBILITY_MOV_SS
    );
}

int vcpu_shadow(struct vcpu *v) {
    if (!virt_vmx) {
        return (v->vmcb->control.interrupt_shadow & 1) != 0 ? VCPU_SHADOW_STI : VCPU_SHADOW_NONE;
    }
    uint64_t intr = vmx_read(VMCS_GUEST_INTERRUPTIBILITY);
    if ((intr & INTERRUPTIBILITY_MOV_SS) != 0) {
        return VCPU_SHADOW_SS;
    }
    return (intr & INTERRUPTIBILITY_STI) != 0 ? VCPU_SHADOW_STI : VCPU_SHADOW_NONE;
}

void vcpu_shadow_end(struct vcpu *v) {
    if (!virt_vmx) {
        v->vmcb->control.interrupt_shadow = 0;
        return;
    }
    uint64_t intr = vmx_read(VMCS_GUEST_INTERRUPTIBILITY);
    if ((intr & (INTERRUPTIBILITY_STI | INTERRUPTIBILITY_MOV_SS)) != 0) {
        vmx_write(
            VMCS_GUEST_INTERRUPTIBILITY,
            intr & ~(uint64_t)(INTERRUPTIBILITY_STI | INTERRUPTIBILITY_MOV_SS)
        );
    }
}

static void tick_return_check(struct vcpu *v) {
    if (pit_tick_returning(v->cpu) && event_interruptible(v)) {
        pit_tick_returned();
    }
}

// The microseconds of TSC ticks.
static uint64_t ticks_us(uint64_t ticks) {
    return mul_div(ticks, 1000000, time_tsc_hz());
}

// Reports, at most once a second for each CPU, an exit that kept the CPU from
// the guest for longer than the hypervisor means to, as that delays its
// interrupts: the trapped port or emulated page it reached, and how much of
// the time went to the threads' turn and to the hypervisor's timers, from
// their TSC ticks.
static void watchdog(struct vcpu *v, uint64_t turn_ticks, uint64_t timer_ticks) {
    struct cpu *cpu = v->cpu;
    uint64_t now = time_ns();
    uint64_t held = now - cpu->slice_start;
    if (cpu->slice_start == 0 || held < WATCHDOG_NS || now < cpu->watchdog_next) {
        return;
    }
    cpu->watchdog_next = now + WATCHDOG_REPORT_NS;
    uint32_t reason = atomic_load_explicit(&v->last_exit, memory_order_relaxed);
    uint64_t turn = ticks_us(turn_ticks);
    uint64_t timers = ticks_us(timer_ticks);
    char at[32] = "";
    if (v->exit_at_port) {
        snprintf(at, sizeof(at), " at port %#x", v->exit_port);
    } else if (v->exit_at_page) {
        snprintf(at, sizeof(at), " at %#llx", (unsigned long long)v->exit_gpa);
    }
    printf(
        "Exit %#x%s kept CPU %u from the guest for %llu us, %llu of them in the threads' turn "
        "and %llu in the hypervisor's timers\n",
        reason, at, cpu->index, (unsigned long long)(held / 1000), (unsigned long long)turn,
        (unsigned long long)timers
    );
}

// While the guest runs, work that it does not wait on waits between its turns
// 99 times as long as its last turn took: a hundredth of the processor.
#define THREADS_SHARE 99

// Interrupts on for threads, so that an interrupt preempts whatever thread
// runs then, or keeps the next from starting, for the guest (sys/thread.c). A
// vCPU's wait has SVM's global interrupt flag on already; from an exit it goes
// on here. In the threads' turn, an interrupt ends the slice too. Returns
// whether the processor was taking interrupts, for window_close().
static bool window_open(struct vcpu *v, bool waiting, bool turn) {
    struct cpu *cpu = v->cpu;
    bool taking = atomic_load_explicit(&cpu->taking_interrupts, memory_order_relaxed);
    if (!waiting && !virt_vmx) {
        asm volatile ("stgi" ::: "memory");
    }
    atomic_store_explicit(&cpu->taking_interrupts, true, memory_order_relaxed);
    cpu->threads_turn = turn;
    sti();
    return taking;
}

static void window_close(struct vcpu *v, bool waiting, bool taking) {
    struct cpu *cpu = v->cpu;
    cli();
    cpu->threads_turn = false;
    atomic_store_explicit(&cpu->taking_interrupts, taking, memory_order_relaxed);
    if (!waiting && !virt_vmx) {
        asm volatile ("clgi" ::: "memory");
    }
}

// In an interrupt window, the end of the slice for the threads that the guest
// does not wait on, which the timer's interrupt preempts.
static void slice_arm(struct vcpu *v) {
    cli();
    vlapic_timer_slice(v);
    sti();
}

void vcpu_thread_run(struct vcpu *v, struct thread *t) {
    bool taking = window_open(v, false, false);
    thread_run(t);
    window_close(v, false, taking);
}

void vcpu_acpi_slice(struct vcpu *v) {
    bool taking = window_open(v, false, false);
    acpi_slice();
    window_close(v, false, taking);
}

// Another processor whose vCPU is idle, if any.
static struct cpu *idle_elsewhere(void) {
    for (size_t i = 0; i < smp_cpu_count(); i++) {
        struct cpu *cpu = smp_cpu(i);
        if (cpu != this_cpu() && atomic_load_explicit(&cpu->online, memory_order_acquire)
         && atomic_load_explicit(&cpu->idle, memory_order_acquire)) {
            return cpu;
        }
    }
    return NULL;
}

// Wakes another processor whose vCPU is idle, if any, for work that it may
// take: whether there is one. The work is there before the processor is seen
// asleep, which looks for it after it says so.
static bool hand_off(void) {
    struct cpu *other = idle_elsewhere();
    if (other == NULL) {
        return false;
    }
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&other->asleep, memory_order_seq_cst)) {
        vcpu_wake(other);
    }
    return true;
}

void vcpu_wake_idle(void) {
    hand_off();
}

// The threads' turn, in an interrupt window: the TSC ticks of the work that
// shares the processor with the guest, for the watchdog.
static uint64_t threads_turn(struct vcpu *v, bool waiting) {
    // A save of the log, a write of the firmware's flash that cannot be cut
    // short, waits for a processor whose vCPU is idle (virt/log_save.c).
    if (waiting) {
        log_save_run();
    }
    struct cpu *cpu = v->cpu;
    bool aml = acpi_working();
    bool usb = usb_working();
    bool draw = vga_redrawing();
    if (!aml && !usb && !draw) {
        return 0;
    }
    // What the guest waits on goes first, from a slice of its own, and runs
    // until it yields or an interrupt preempts it for the guest, as the guest
    // does nothing else meanwhile. The rest, a frame being drawn among it,
    // waits for its share, and an exit that used up the slice leaves it none:
    // it goes on at an exit that leaves some, or while the guest waits.
    bool aml_asked = aml && vacpi_call_waits(cpu);
    bool usb_asked = usb && cpu->bsp && usb_disk_busy();
    if (!waiting && (aml_asked || usb_asked)) {
        cpu_slice_start();
    }
    bool shared = waiting || (!cpu_slice_over() && rdtsc() >= v->threads_after);
    if (!aml_asked && !usb_asked && !shared) {
        return 0;
    }
    bool taking = window_open(v, waiting, true);
    if (usb_asked) {
        usb_slice(true);
    }
    if (aml_asked) {
        acpi_slice();
    }
    // Work that may run anywhere goes to an idle processor where there is one,
    // rather than into the share of one whose guest runs, a frame's parts
    // seeing to that themselves (virt/vga.c).
    bool aml_here = aml && !aml_asked;
    bool aml_away = aml_here && !acpi_bsp_bound();
    bool usb_here = usb && !usb_asked;
    if (!waiting && (aml_away || usb_here) && hand_off()) {
        aml_here = aml_here && !aml_away;
        usb_here = false;
    }
    uint64_t start = rdtsc();
    bool rest = shared && !cpu_slice_over();
    if (rest) {
        slice_arm(v);
    }
    if (rest && draw) {
        vga_slice();
    }
    if (rest && aml_here) {
        acpi_slice();
    }
    if (rest && usb_here && !cpu_slice_over()) {
        usb_slice(waiting);
    }
    window_close(v, waiting, taking);
    // A turn while the guest waits counts too, for the share to hold as soon
    // as the guest runs again.
    if (!rest) {
        return 0;
    }
    uint64_t now = rdtsc();
    v->threads_after = now + (now - start) * THREADS_SHARE;
    return now - start;
}

void vcpu_before_entry(struct vcpu *v) {
    // The guest would draw over a panic's message.
    if (log_panicked()) {
        x86_halt_forever();
    }
    sleep_check(v);
    // Breakpoints only an instruction that completes reports.
    v->db_pending = 0;
    profile_entry(v);
    service_pause(v);
    ferr_follow(v);
    uint64_t turn_ticks = threads_turn(v, false);
    // A pause that an interrupt in a thread brought.
    service_pause(v);
    // The processor's timer brings the next turn of threads with work left on
    // it: the boot processor's for GPE methods, and for the AML and USB
    // threads' other work where no processor is idle to take it, and any
    // processor's with a part left in the frame being drawn. A guest idling in
    // MWAIT may well not exit before then. A turn that never came is due at
    // once.
    v->threads_due = 0;
    bool kept = false;
    if (v->cpu->bsp && (acpi_working() || usb_working())) {
        kept = (acpi_working() && acpi_bsp_bound()) || idle_elsewhere() == NULL;
    }
    if (kept || vga_redrawing()) {
        v->threads_due = v->threads_after != 0 ? v->threads_after : rdtsc();
    }
    uint64_t modulation = atomic_load_explicit(&v->cpu->clock_modulation, memory_order_acquire);
    if (modulation != v->cpu->clock_modulation_set) {
        v->cpu->clock_modulation_set = modulation;
        if (!wrmsr_safe(MSR_IA32_CLOCK_MODULATION, modulation)) {
            printf(
                "CPU %u refuses IA32_CLOCK_MODULATION %#llx\n",
                v->cpu->index, (unsigned long long)modulation
            );
        }
    }
    // Before the flush below, which the display's remapping may need.
    vga_refresh();
    nvmx_wait(v);
    // VMX operation blocks INIT, which its guest's exits take, and SVM's
    // global interrupt flag holds it. An instruction being stepped finishes
    // first, as INIT comes at an instruction boundary, the others staying
    // paused for an MMIO step until then.
    if (!nvmx_holds_init(v) && !nsvm_holds_init(v) && !v->stepping
     && atomic_exchange_explicit(&v->cpu->init_pending, false, memory_order_acquire)) {
        vcpu_init_signal(v);
    }
    uint64_t generation = atomic_load_explicit(&gpt_generation, memory_order_acquire);
    if (v->gpt_generation != generation) {
        v->gpt_generation = generation;
        if (virt_vmx) {
            nvmx_gpt_changed(v);
            vmx_load_gpt_root(v);
            vmx_invept_all();
        } else {
            v->vmcb->control.n_cr3 = gpt_root();
            svm_flush_guest_tlb(v);
            nsvm_gpt_changed(v);
        }
    }
    tick_return_check(v);
    uint64_t timer_ticks = 0;
    if (v->cpu->bsp) {
        timer_ticks = hv_timer_run();
    }
    watchdog(v, turn_ticks, timer_ticks);
    v->exit_at_port = false;
    v->exit_at_page = false;
    vlapic_timer_program(v);
    cpu_slice_end();
    if (vlapic_post_changed(v)) {
        pci_virt_repost();
    }
    vlapic_prepare_entry(v);
    if (nvmx_before_entry(v) || nsvm_before_entry(v)) {
        return;
    }
    // A stepped instruction is to run, not an event's handler.
    if (v->stepping) {
        event_hold(v);
    } else {
        event_entry(v);
    }
    vlapic_before_entry(v);
    rtc_before_entry(v);
}

void vcpu_set_io_bitmaps(struct vcpu *v, bool lent) {
    if (virt_vmx) {
        vmx_set_io_bitmaps(lent);
    } else {
        svm_set_io_bitmaps(v, lent);
    }
}

void vcpu_kick(struct cpu *cpu) {
    if (cpu == this_cpu() || !atomic_load_explicit(&cpu->online, memory_order_acquire)) {
        return;
    }
    // One waiting for a start-up IPI catches up before it enters the guest.
    struct vcpu *v = cpu->vcpu;
    if (v == NULL || atomic_load_explicit(&v->sipi, memory_order_acquire) == VCPU_SIPI_WAITING) {
        return;
    }
    // Its vCPU has something to run, which leaves the processor no longer idle
    // at once.
    atomic_store_explicit(&cpu->idle, false, memory_order_seq_cst);
    vcpu_wake(cpu);
}

// Interrupts always make the guest exit, and one pending at an entry makes it
// exit at once, as one ends a halt.
void vcpu_wake(struct cpu *cpu) {
    if (cpu == this_cpu() || !atomic_load_explicit(&cpu->online, memory_order_acquire)) {
        return;
    }
    if (!atomic_exchange_explicit(&cpu->kick, true, memory_order_acq_rel)) {
        lapic_send_ipi(cpu->apic_id, ICR_DELIVERY_FIXED | VLAPIC_KICK_VECTOR);
    }
}

void vcpu_log_reset(const char *how) {
    struct cpu *cpu = this_cpu();
    struct vcpu *v = cpu->vcpu;
    if (v == NULL) {
        printf("The guest resets the machine through %s\n", how);
        return;
    }
    bool nested = nvmx_in_l2(v) || nsvm_in_l2(v);
    printf(
        "The guest resets the machine through %s, from CPU %u at %04x:%llx%s\n",
        how, cpu->index, vcpu_seg_selector(v, VCPU_SEG_CS), (unsigned long long)vcpu_rip(v),
        nested ? ", which runs a guest of its own" : ""
    );
}

void vcpu_init_all(void) {
    for (size_t i = 0; i < smp_cpu_count(); i++) {
        struct cpu *cpu = smp_cpu(i);
        struct vcpu *to = cpu->vcpu;
        if (to == NULL
         || atomic_load_explicit(&to->sipi, memory_order_acquire) != VCPU_SIPI_RUNNING) {
            continue;
        }
        atomic_store_explicit(&cpu->init_pending, true, memory_order_release);
        vcpu_kick(cpu);
    }
}

void vcpu_exit_soon(struct vcpu *v) {
    struct cpu *cpu = v->cpu;
    if (!atomic_exchange_explicit(&cpu->kick, true, memory_order_acq_rel)) {
        lapic_send_ipi(cpu->apic_id, ICR_DELIVERY_FIXED | VLAPIC_KICK_VECTOR);
    }
}

void vcpu_exit_after_turn(struct vcpu *v) {
    v->exit_after_turn = true;
}

void vcpu_wait(
    struct vcpu *v,
    bool (*ends)(struct vcpu *v),
    void (*idle)(struct vcpu *v),
    bool spin
) {
    struct cpu *cpu = v->cpu;
    // SVM's host takes interrupts and NMIs only with GIF set.
    if (!virt_vmx) {
        asm volatile ("stgi" ::: "memory");
    }
    atomic_store_explicit(&cpu->taking_interrupts, true, memory_order_relaxed);
    vlapic_halt(v, true);
    for (;;) {
        // Each look at whether the wait ends starts a slice, so that the work
        // done meanwhile holds that up no longer than an exit holds the guest.
        // The processor is idle again for each, as what made another count it
        // out, ahead of the look, may not end the wait.
        cpu_slice_start();
        atomic_store_explicit(&cpu->idle, true, memory_order_seq_cst);
        atomic_store_explicit(&cpu->kicked, false, memory_order_seq_cst);
        atomic_store_explicit(&cpu->asleep, false, memory_order_relaxed);
        service_pause(v);
        tick_return_check(v);
        if (cpu->bsp) {
            hv_timer_run();
        }
        vlapic_timer_program(v);
        if (ends(v) || sleep_requested()) {
            break;
        }
        if (log_panicked()) {
            x86_halt_forever();
        }
        threads_turn(v, true);
        // What interrupts brought while the threads ran.
        vlapic_timer_program(v);
        if (ends(v)) {
            break;
        }
        vga_refresh();
        // Work under way goes on while the guest waits, the AML thread on any
        // processor it may run on, the USB thread on any.
        atomic_store_explicit(&cpu->asleep, true, memory_order_seq_cst);
        bool aml = acpi_working() && (cpu->bsp || !acpi_bsp_bound());
        if (spin || vga_redrawing() || aml || usb_working()) {
            atomic_store_explicit(&cpu->asleep, false, memory_order_relaxed);
            asm volatile (
                "sti\n\t"
                "nop\n\t"
                "cli"
                :
                :
                : "memory"
            );
            cpu_relax();
        } else if (idle != NULL) {
            idle(v);
        } else {
            cpu_halt();
        }
    }
    vlapic_halt(v, false);
    atomic_store_explicit(&cpu->asleep, false, memory_order_relaxed);
    atomic_store_explicit(&cpu->idle, false, memory_order_relaxed);
    atomic_store_explicit(&cpu->taking_interrupts, false, memory_order_relaxed);
    if (!virt_vmx) {
        asm volatile ("clgi" ::: "memory");
    }
}

void vcpu_halt(struct vcpu *v) {
    vcpu_skip_instruction(v);
    vcpu_wait(v, event_halt_ends, NULL, false);
}

void vcpu_run(struct vcpu *v) {
    if (virt_vmx) {
        vmx_run(v);
    }
    svm_run(v);
}

uint64_t vcpu_rip(struct vcpu *v) {
    return virt_vmx ? vmx_read(VMCS_GUEST_RIP) : v->vmcb->save.rip;
}

void vcpu_set_rip(struct vcpu *v, uintptr_t rip) {
    if (virt_vmx) {
        vmx_write(VMCS_GUEST_RIP, rip);
    } else {
        v->vmcb->save.rip = rip;
    }
}

uint64_t vcpu_rsp(struct vcpu *v) {
    return virt_vmx ? vmx_read(VMCS_GUEST_RSP) : v->vmcb->save.rsp;
}

void vcpu_set_rsp(struct vcpu *v, uintptr_t rsp) {
    if (virt_vmx) {
        vmx_write(VMCS_GUEST_RSP, rsp);
    } else {
        v->vmcb->save.rsp = rsp;
    }
}

// The guest's R16 to R31 stay in the processor while the hypervisor, which
// never uses them, runs, and XSAVE saves them through the guest's XCR0 with no
// APX instruction (Intel APX 355828-009, 3.1.4.1.2 and 3.1.4.3.3). False where
// the guest has not enabled them, as nothing can name them then.
static bool egprs_save(uint8_t *area) {
    if ((cpuid_xcr0_allowed() & XCR0_APX) == 0 || (xgetbv(0) & XCR0_APX) == 0) {
        return false;
    }
    memset(area + XSAVE_HEADER, 0, XSAVE_HEADER_SIZE);
    xsave(area, XCR0_APX);
    uint64_t state = read_le64(area + XSAVE_HEADER);
    if ((state & XCR0_APX) == 0) {
        memset(area + XSAVE_APX_OFFSET, 0, XSAVE_APX_SIZE);
    }
    return true;
}

uint64_t vcpu_gpr(struct vcpu *v, unsigned int reg) {
    if (reg == 4) {
        return vcpu_rsp(v);
    }
    if (reg < 16) {
        return ((const uint64_t *)&v->gprs)[reg];
    }
    alignas(64) uint8_t area[XSAVE_APX_OFFSET + XSAVE_APX_SIZE];
    uint64_t value = 0;
    if (egprs_save(area)) {
        value = read_le64(area + XSAVE_APX_OFFSET + (reg - 16) * 8);
    }
    return value;
}

void vcpu_set_gpr(struct vcpu *v, unsigned int reg, uint64_t value) {
    if (reg == 4) {
        vcpu_set_rsp(v, value);
        return;
    }
    if (reg < 16) {
        ((uint64_t *)&v->gprs)[reg] = value;
        return;
    }
    alignas(64) uint8_t area[XSAVE_APX_OFFSET + XSAVE_APX_SIZE];
    if (!egprs_save(area)) {
        return;
    }
    write_le64(area + XSAVE_APX_OFFSET + (reg - 16) * 8, value);
    write_le64(area + XSAVE_HEADER, XCR0_APX);
    xrstor(area, XCR0_APX);
}

uint64_t vcpu_rflags(struct vcpu *v) {
    return virt_vmx ? vmx_read(VMCS_GUEST_RFLAGS) : v->vmcb->save.rflags;
}

void vcpu_set_rflags(struct vcpu *v, uint64_t rflags) {
    if (virt_vmx) {
        vmx_write(VMCS_GUEST_RFLAGS, rflags);
    } else {
        v->vmcb->save.rflags = rflags;
    }
}

#define CR0_DEFINED \
    (CR0_PE | CR0_MP | CR0_EM | CR0_TS | CR0_ET | CR0_NE | CR0_WP | CR0_AM | CR0_NW | CR0_CD \
   | CR0_PG)

uint64_t vcpu_cr0_written(uint64_t value) {
    return (value & CR0_DEFINED) | CR0_ET;
}

uint64_t vcpu_cr0(struct vcpu *v) {
    if (virt_vmx) {
        uint64_t mask = vmx_cr0_mask();
        return (vmx_read(VMCS_GUEST_CR0) & ~mask) | (v->cr0_shadow & mask);
    }
    return svm_guest_cr0(v);
}

uint64_t vcpu_cr3(struct vcpu *v) {
    return virt_vmx ? vmx_read(VMCS_GUEST_CR3) : v->vmcb->save.cr3;
}

uint64_t vcpu_cr4(struct vcpu *v) {
    if (virt_vmx) {
        uint64_t mask = vmx_cr4_mask();
        return (vmx_read(VMCS_GUEST_CR4) & ~mask) | (v->cr4_shadow & mask);
    }
    return v->vmcb->save.cr4;
}

// User addresses clear bit 63 (SDM 325462-093 Vol. 3A, 4.4.1). Upper Address
// Ignore takes bits 63:57 of DS and ES accesses for bit 56's.
uint64_t vcpu_untagged(struct vcpu *v, size_t reg, uintptr_t linear) {
    if (!virt_vmx && (reg == VCPU_SEG_DS || reg == VCPU_SEG_ES)
     && (vcpu_efer(v) & EFER_UAIE) != 0) {
        return (uint64_t)((int64_t)(linear << 7) >> 7);
    }
    int bit;
    if (linear >> 63 != 0) {
        if ((vcpu_cr4(v) & CR4_LAM_SUP) == 0) {
            return linear;
        }
        bit = (vcpu_cr4(v) & CR4_LA57) != 0 ? 56 : 47;
    } else if ((vcpu_cr3(v) & CR3_LAM_U57) != 0) {
        bit = 56;
    } else if ((vcpu_cr3(v) & CR3_LAM_U48) != 0) {
        bit = 47;
    } else {
        return linear;
    }
    uint64_t metadata = (((uint64_t)1 << 63) - 1) & ~(((uint64_t)2 << bit) - 1);
    return (linear >> bit & 1) != 0 ? linear | metadata : linear & ~metadata;
}

uint64_t vcpu_efer(struct vcpu *v) {
    if (virt_vmx) {
        return vmx_read(VMCS_GUEST_EFER);
    }
    return (v->vmcb->save.efer & ~(uint64_t)EFER_SVME) | (nsvm_svme(v) ? EFER_SVME : 0);
}

static struct vmcb_seg *svm_seg(struct vcpu *v, size_t reg) {
    struct vmcb_save *s = &v->vmcb->save;
    switch (reg) {
        case VCPU_SEG_ES: {
            return &s->es;
        }
        case VCPU_SEG_CS: {
            return &s->cs;
        }
        case VCPU_SEG_SS: {
            return &s->ss;
        }
        case VCPU_SEG_DS: {
            return &s->ds;
        }
        case VCPU_SEG_FS: {
            return &s->fs;
        }
        case VCPU_SEG_GS: {
            return &s->gs;
        }
        case VCPU_SEG_LDTR: {
            return &s->ldtr;
        }
        case VCPU_SEG_TR: {
            return &s->tr;
        }
        case VCPU_SEG_GDTR: {
            return &s->gdtr;
        }
        default: {
            return &s->idtr;
        }
    }
}

uint16_t vcpu_seg_selector(struct vcpu *v, size_t reg) {
    return virt_vmx ? vmx_seg_selector(reg) : svm_seg(v, reg)->selector;
}

uint64_t vcpu_seg_base(struct vcpu *v, size_t reg) {
    return virt_vmx ? vmx_seg_base(reg) : svm_seg(v, reg)->base;
}

uint32_t vcpu_seg_limit(struct vcpu *v, size_t reg) {
    return virt_vmx ? vmx_seg_limit(reg) : svm_seg(v, reg)->limit;
}

uint32_t vcpu_seg_attrib(struct vcpu *v, size_t reg) {
    return virt_vmx ? vmx_seg_attrib(reg) : svm_seg(v, reg)->attrib;
}

unsigned int vcpu_cpl(struct vcpu *v) {
    if (virt_vmx) {
        return (vmx_seg_attrib(VCPU_SEG_SS) >> 5) & 3;
    }
    // SVM's is the VMCB's CPL field, not a segment's DPL, but for real and
    // virtual-8086 mode, where the processor takes 0 and 3 (APM 24593 rev.
    // 3.46, 15.5.1).
    const struct vmcb_save *s = &v->vmcb->save;
    if ((s->cr0 & CR0_PE) == 0) {
        return 0;
    }
    if ((s->rflags & RFLAGS_VM) != 0) {
        return 3;
    }
    return s->cpl;
}

void vcpu_get_seg(struct vcpu *v, size_t reg, struct vcpu_segment *seg) {
    if (virt_vmx) {
        vmx_get_seg(reg, seg);
        return;
    }
    struct vmcb_seg *s = svm_seg(v, reg);
    seg->selector = s->selector;
    seg->attrib = s->attrib;
    seg->limit = s->limit;
    seg->base = s->base;
}

void vcpu_load_real_segment(struct vcpu *v, size_t reg, uint16_t selector) {
    if (virt_vmx) {
        vmx_set_seg_real(reg, selector);
        return;
    }
    struct vmcb_seg *s = svm_seg(v, reg);
    s->selector = selector;
    s->base = (uint64_t)selector << 4;
}

void vcpu_set_seg(struct vcpu *v, size_t reg, const struct vcpu_segment *seg) {
    if (virt_vmx) {
        vmx_set_seg(reg, seg);
        return;
    }
    struct vmcb_seg *s = svm_seg(v, reg);
    s->selector = seg->selector;
    s->attrib = (seg->attrib & VCPU_SEG_UNUSABLE) != 0 ? 0 : seg->attrib;
    s->limit = seg->limit;
    s->base = seg->base;
    if (reg == VCPU_SEG_SS) {
        v->vmcb->save.cpl = (seg->attrib >> 5) & 3;
    }
}

void vcpu_save_mode(struct vcpu *v, struct vcpu_mode *mode) {
    mode->cr0 = vcpu_cr0(v);
    mode->cr3 = vcpu_cr3(v);
    mode->cr4 = vcpu_cr4(v);
    mode->efer = vcpu_efer(v);
    mode->rflags = vcpu_rflags(v);
    for (size_t reg = VCPU_SEG_ES; reg <= VCPU_SEG_IDTR; reg++) {
        vcpu_get_seg(v, reg, &mode->segs[reg]);
    }
}

void vcpu_load_mode(struct vcpu *v, const struct vcpu_mode *mode) {
    for (size_t reg = VCPU_SEG_ES; reg <= VCPU_SEG_IDTR; reg++) {
        vcpu_set_seg(v, reg, &mode->segs[reg]);
    }
    vcpu_set_rflags(v, mode->rflags);

    if (virt_vmx) {
        v->cr0_shadow = mode->cr0;
        v->cr4_shadow = mode->cr4;
        vmx_write(VMCS_CR0_SHADOW, mode->cr0);
        vmx_write(VMCS_CR4_SHADOW, mode->cr4);
        vmx_write(VMCS_GUEST_CR0, vmx_cr0_real(mode->cr0));
        vmx_write(VMCS_GUEST_CR4, vmx_cr4_real(mode->cr4));
        vmx_write(VMCS_GUEST_CR3, mode->cr3);
        vmx_write(VMCS_GUEST_EFER, mode->efer);
        vmx_catch_mf(v);
        uint64_t entry = vmx_read(VMCS_ENTRY_CONTROLS) & ~(uint64_t)ENTRY_IA32E_MODE_GUEST;
        if ((mode->efer & EFER_LMA) != 0) {
            entry |= ENTRY_IA32E_MODE_GUEST;
        }
        vmx_write(VMCS_ENTRY_CONTROLS, entry);
        vmx_write(VMCS_GUEST_INTERRUPTIBILITY, 0);
        return;
    }

    struct vmcb_save *s = &v->vmcb->save;
    svm_set_cr0(v, mode->cr0);
    s->cr3 = mode->cr3;
    s->cr4 = mode->cr4;
    s->efer = mode->efer | EFER_SVME;
    nsvm_set_svme(v, (mode->efer & EFER_SVME) != 0);
    v->vmcb->control.interrupt_shadow = 0;
    svm_flush_guest_tlb(v);
}

bool vcpu_guest_tf(struct vcpu *v) {
    // SVM's stepping sets TF and clears BTF for itself, keeping the guest's
    // aside.
    if (!virt_vmx && v->stepping) {
        return v->step_tf && (v->step_debugctl & DEBUGCTL_BTF) == 0;
    }
    // With BTF, TF steps only branches (SDM 325462-093 Vol. 3B, 20.4.3; APM
    // 24593 rev. 3.45, 13.1.6.2), and the hypervisor carries out none for the
    // guest.
    return (vcpu_rflags(v) & RFLAGS_TF) != 0 && (vcpu_debugctl(v) & DEBUGCTL_BTF) == 0;
}

bool vcpu_step_tf(struct vcpu *v, bool branch) {
    return v->step_tf && (branch || (v->step_debugctl & DEBUGCTL_BTF) == 0);
}

void vcpu_debug_trap(struct vcpu *v, uint64_t dr6) {
    // A debug exception's exit takes DR6's bits as its qualification, leaving
    // DR6 alone (SDM 325462-093 Vol. 3C, 30.2.1).
    if (nvmx_exception(v, 1, false, 0, dr6)) {
        return;
    }
    // Injection leaves the debug registers and IA32_DEBUGCTL alone (SDM
    // 325462-093 Vol. 3C, 29.6.1.1), where delivering a debug exception sets
    // DR6's bits and clears DR7.GD (Vol. 3B, 20.2.4) and DEBUGCTL's LBR and
    // BTF (20.4.2 and 20.4.3; APM 24593 rev. 3.45, 13.1.6).
    if (virt_vmx) {
        // VMX switches DR7 but not DR6, so the processor's is the guest's.
        uint64_t value;
        asm volatile ("movq %%dr6, %[value]" : [value] "=r"(value));
        asm volatile ("movq %[value], %%dr6" :: [value] "r"(value | dr6));
        vmx_write(VMCS_GUEST_DR7, vmx_read(VMCS_GUEST_DR7) & ~(uint64_t)DR7_GD);
    } else {
        v->vmcb->save.dr6 |= dr6;
        v->vmcb->save.dr7 &= ~(uint64_t)DR7_GD;
    }
    uint64_t debugctl = vcpu_debugctl(v);
    if ((debugctl & (DEBUGCTL_LBR | DEBUGCTL_BTF)) != 0) {
        set_guest_debugctl(v, debugctl & ~(uint64_t)(DEBUGCTL_LBR | DEBUGCTL_BTF));
    }
    vcpu_inject_exception_data(v, 1, false, 0, dr6 & DR6_FRED_DATA);
}

void vcpu_step_trap(struct vcpu *v) {
    vcpu_debug_trap(v, DR6_BS);
}

// Neither VMX nor SVM switches DR0-DR3: the processor's are the guest's.
static uint64_t guest_dr(size_t n) {
    uint64_t value;
    switch (n) {
        case 0: {
            asm volatile ("movq %%dr0, %[value]" : [value] "=r"(value));
            break;
        }
        case 1: {
            asm volatile ("movq %%dr1, %[value]" : [value] "=r"(value));
            break;
        }
        case 2: {
            asm volatile ("movq %%dr2, %[value]" : [value] "=r"(value));
            break;
        }
        default: {
            asm volatile ("movq %%dr3, %[value]" : [value] "=r"(value));
            break;
        }
    }
    return value;
}

// The enabled breakpoints of the R/W kinds in kinds (as 1 << R/W) that a byte
// of [address, address + size) matches, as DR6's B0-B3 bits: LEN masks the low
// bits of the address (SDM 325462-093 Vol. 3B, 20.2.4 and 20.2.5), and so does
// an AMD address mask the bits it sets.
static uint64_t breakpoints_hit(
    struct vcpu *v,
    uintptr_t address,
    size_t size,
    unsigned int kinds
) {
    uint64_t dr7 = virt_vmx ? vmx_read(VMCS_GUEST_DR7) : v->vmcb->save.dr7;
    if ((dr7 & 0xff) == 0) {
        return 0;
    }
    static const unsigned int lengths[] = { 1, 2, 8, 4 };
    uint64_t hits = 0;
    for (size_t n = 0; n < 4; n++) {
        unsigned int rw = (dr7 >> (16 + 4 * n)) & 3;
        if (((dr7 >> (2 * n)) & 3) == 0 || (kinds & ((uint32_t)1 << rw)) == 0) {
            continue;
        }
        uint64_t ignored = lengths[(dr7 >> (18 + 4 * n)) & 3] - 1;
        if (n < virt_breakpoint_masks) {
            ignored |= (uint32_t)rdmsr(n == 0 ? MSR_DR0_ADDR_MASK : MSR_DR1_ADDR_MASK + n - 1);
        }
        uint64_t dr = guest_dr(n);
        for (size_t i = 0; i < size; i++) {
            if ((((address + i) ^ dr) & ~ignored) == 0) {
                hits |= (uint64_t)1 << n;
                break;
            }
        }
    }
    return hits;
}

void vcpu_data_access(struct vcpu *v, uintptr_t linear, size_t size, bool write) {
    // R/W 01 breaks on writes, 11 on reads and writes.
    v->db_pending |= breakpoints_hit(
        v, linear, size, write ? (uint32_t)1 << 1 | (uint32_t)1 << 3 : (uint32_t)1 << 3
    );
}

bool vcpu_breakpoints_armed(struct vcpu *v) {
    uint64_t dr7 = virt_vmx ? vmx_read(VMCS_GUEST_DR7) : v->vmcb->save.dr7;
    return (dr7 & 0xff) != 0;
}

bool vcpu_branches_recorded(struct vcpu *v) {
    if ((vcpu_debugctl(v) & (DEBUGCTL_LBR | DEBUGCTL_TR)) != 0) {
        return true;
    }
    return virt_vmx && vmx_lbr_switched() && (vmx_read(VMCS_GUEST_LBR_CTL) & LBR_CTL_LBREN) != 0;
}

// VMX switches IA32_S_CET where the guest has CET, and SVM likewise keeps it
// in the VMCB.
uint64_t vcpu_s_cet(struct vcpu *v) {
    if (virt_vmx) {
        return vmx_cet_switched() ? vmx_read(VMCS_GUEST_S_CET) : rdmsr(MSR_IA32_S_CET);
    }
    return v->vmcb->save.s_cet;
}

void vcpu_io_access(struct vcpu *v, uint16_t port, size_t size) {
    // R/W 10 breaks on I/O where CR4.DE says so.
    if ((vcpu_cr4(v) & CR4_DE) != 0) {
        v->db_pending |= breakpoints_hit(v, port, size, (uint32_t)1 << 2);
    }
}

void vcpu_debug_traps(struct vcpu *v, bool single_step) {
    uint64_t dr6 = v->db_pending | (single_step ? DR6_BS : 0);
    v->db_pending = 0;
    if (dr6 != 0) {
        vcpu_debug_trap(v, dr6);
    }
}

void vcpu_step_boundary(struct vcpu *v) {
    uint64_t dr6 = v->db_pending | (vcpu_guest_tf(v) ? DR6_BS : 0);
    if (nvmx_monitor_trap(v, dr6)) {
        v->db_pending = 0;
        return;
    }
    vcpu_debug_traps(v, vcpu_guest_tf(v));
}

bool vcpu_stepped(struct vcpu *v) {
    return vcpu_guest_tf(v) || nvmx_monitor_trap_flag(v);
}

void vcpu_advance(struct vcpu *v, size_t length) {
    uintptr_t rip = vcpu_rip(v);
    uint64_t next = rip + length;
    // Outside 64-bit mode RIP wraps at 4 GiB, as Linux 7.3.8's KVM has it
    // (vmx.c, skip_emulated_instruction()); a 32-bit guest with a wider one is
    // unpredictable on AMD's Family 19h (erratum 1393, 57095 rev. 1.05).
    if ((next >> 32) != (rip >> 32)) {
        struct vcpu_segment cs;
        vcpu_get_seg(v, VCPU_SEG_CS, &cs);
        if ((vcpu_efer(v) & EFER_LMA) == 0 || (cs.attrib & VCPU_SEG_L) == 0) {
            next = (uint32_t)next;
        }
    }
    // The instruction is done, so RF is clear (SDM 325462-093 Vol. 3B,
    // 20.3.1.1).
    uint64_t rflags = vcpu_rflags(v);
    if ((rflags & RFLAGS_RF) != 0) {
        vcpu_set_rflags(v, rflags & ~(uint64_t)RFLAGS_RF);
    }
    vcpu_set_rip(v, next);
    vcpu_shadow_end(v);
    pmu_retired(v, 1, 0);
    vcpu_step_boundary(v);
}

void vcpu_skip_instruction(struct vcpu *v) {
    if (virt_vmx) {
        vcpu_advance(v, (unsigned int)vmx_read(VMCS_EXIT_INSTR_LEN));
        return;
    }
    if (svm_caps()->nrips) {
        vcpu_advance(v, (unsigned int)(v->vmcb->control.nrip - v->vmcb->save.rip));
        return;
    }
    // One the hypervisor cannot read, as where another processor just changed
    // its mapping, runs again.
    size_t len = insn_length_intercepted(v);
    if (len == 0) {
        printf(
            "Cannot decode the intercepted instruction at %#llx\n",
            (unsigned long long)v->vmcb->save.rip
        );
        return;
    }
    vcpu_advance(v, len);
}

bool vcpu_fred(void) {
    return (cpuid_cr4_allowed() & CR4_FRED) != 0;
}

void vcpu_set_event_data(struct vcpu *v, uint64_t data) {
    if (!vcpu_fred()) {
        return;
    }
    if (virt_vmx) {
        vmx_write(VMCS_INJECTED_EVENT_DATA, data);
    } else {
        v->vmcb->control.eventinjdata = data;
    }
}

void vcpu_inject_exception_data(
    struct vcpu *v,
    uint8_t vector,
    bool has_error,
    uint32_t error,
    uint64_t data
) {
    // Breakpoints not yet reported are lost (SDM 325462-093 Vol. 3B,
    // 20.3.1.2).
    v->db_pending = 0;
    // Real mode exceptions push no error code.
    if ((vcpu_cr0(v) & CR0_PE) == 0) {
        has_error = false;
    }
    if (nvmx_exception(v, vector, has_error, error, data)
     || nsvm_exception(v, vector, has_error, error, data)) {
        return;
    }
    v->injecting = true;
    vcpu_set_event_data(v, data);

    if (virt_vmx) {
        uint32_t info = INTR_INFO_VALID | INTR_TYPE_HW_EXCEPTION | vector;
        if (has_error) {
            info |= INTR_INFO_ERROR_CODE;
            vmx_write(VMCS_ENTRY_EXCEPTION_ERROR, error);
        }
        vmx_write(VMCS_ENTRY_INTR_INFO, info);
        return;
    }

    uint64_t event = SVM_EVENT_VALID | SVM_EVENT_TYPE_EXCEPTION | vector;
    if (has_error) {
        event |= SVM_EVENT_ERROR_VALID | (uint64_t)error << 32;
    }
    v->vmcb->control.eventinj = event;
}

void vcpu_inject_exception(struct vcpu *v, uint8_t vector, bool has_error, uint32_t error) {
    vcpu_inject_exception_data(v, vector, has_error, error, 0);
}

void vcpu_inject_page_fault(struct vcpu *v, uintptr_t linear, uint32_t error) {
    // A page fault's exit takes the address as its qualification, leaving CR2
    // alone (SDM 325462-093 Vol. 3C, 30.2.1), and its intercept comes before
    // CR2 is written (APM 24593 rev. 3.46, 15.12.15).
    if (nvmx_exception(v, 14, true, error, linear)
     || nsvm_exception(v, 14, true, error, linear)) {
        return;
    }
    // VMX leaves CR2 as it is for the guest, and the host takes no page
    // faults.
    if (virt_vmx) {
        write_cr2(linear);
    } else {
        v->vmcb->save.cr2 = linear;
    }
    vcpu_inject_exception_data(v, 14, true, error, linear);
}

// Halted, as most processors wait out the guest's not starting them: the
// start-up IPI's sender wakes it.
void vcpu_wait_for_sipi(struct vcpu *v) {
    vcpu_set_real_mode(v, 0, 0);
    struct cpu *cpu = v->cpu;
    if (!virt_vmx) {
        asm volatile ("stgi" ::: "memory");
    }
    atomic_store_explicit(&cpu->taking_interrupts, true, memory_order_relaxed);
    atomic_store_explicit(&v->sipi, VCPU_SIPI_WAITING, memory_order_release);
    int32_t vector;
    for (;;) {
        cpu_slice_start();
        // Idle for each look, unless an INIT came, which a start-up IPI is
        // about to follow: then the processor waits for it alone.
        bool starting = atomic_load_explicit(&v->starting, memory_order_seq_cst);
        atomic_store_explicit(&cpu->idle, !starting, memory_order_seq_cst);
        atomic_store_explicit(&cpu->kicked, false, memory_order_seq_cst);
        atomic_store_explicit(&cpu->asleep, false, memory_order_relaxed);
        if ((vector = atomic_load_explicit(&v->sipi, memory_order_seq_cst)) >= 0) {
            break;
        }
        // Nothing runs after a panic, whose message stays the last.
        if (log_panicked()) {
            x86_halt_forever();
        }
        sleep_check(v);
        if (cpu->bsp) {
            // With interrupts on, for any of them to preempt the USB thread.
            sti();
            usb_slice(true);
            cli();
            hv_timer_run();
        }
        vlapic_timer_program(v);
        // The processor draws while it waits, the guest not running it, its
        // timer then bringing the next turn of the work it keeps.
        if (!starting) {
            vga_refresh();
            threads_turn(v, true);
            vlapic_timer_program(v);
        }
        // What interrupts brought while the threads ran, whose kick for a
        // start-up IPI would leave no trace for the halt.
        if (atomic_load_explicit(&v->sipi, memory_order_seq_cst) >= 0
         || atomic_load_explicit(&v->starting, memory_order_seq_cst) != starting) {
            continue;
        }
        atomic_store_explicit(&cpu->asleep, true, memory_order_seq_cst);
        bool aml = acpi_working() && (cpu->bsp || !acpi_bsp_bound());
        if (!starting && (vga_redrawing() || aml || usb_working())) {
            atomic_store_explicit(&cpu->asleep, false, memory_order_relaxed);
            cpu_relax();
        } else {
            cpu_halt();
        }
    }
    atomic_store_explicit(&cpu->asleep, false, memory_order_relaxed);
    atomic_store_explicit(&cpu->idle, false, memory_order_relaxed);
    atomic_store_explicit(&cpu->taking_interrupts, false, memory_order_relaxed);
    if (!virt_vmx) {
        asm volatile ("clgi" ::: "memory");
    }
    vcpu_startup(v, (uint8_t)vector);
    // A pause that began while it waited, which counted it out.
    service_pause(v);
}

void vcpu_init_signal(struct vcpu *v) {
    if (nsvm_init_signal(v)) {
        return;
    }
    event_drop(v);
    vlapic_reset(v);
    // Its local APIC software-disabled, the messages posted to it are routed
    // again.
    if (vlapic_post_changed(v)) {
        pci_virt_repost();
    }
    // The boot processor starts again at the reset vector with memory as it
    // was (SDM 325462-093 Vol. 3A, Table 12-1), where the legacy BIOS resumes
    // as the CMOS shutdown byte asks or resets the machine; the others wait
    // for a start-up IPI out of the guest.
    if (v->cpu->bsp) {
        vcpu_set_reset_state(v);
        return;
    }
    vcpu_wait_for_sipi(v);
}

void vcpu_startup(struct vcpu *v, uint8_t vector) {
    atomic_store_explicit(&v->starting, false, memory_order_relaxed);
    atomic_store_explicit(&v->sipi, VCPU_SIPI_RUNNING, memory_order_release);
    vcpu_set_real_mode(v, (uint16_t)vector << 8, 0);
}

void vcpu_set_reset_state(struct vcpu *v) {
    vcpu_set_real_mode(v, 0xf000, 0xfff0);
    // CS's base at reset, below the top of 4 GiB (SDM 325462-093 Vol. 3A,
    // 11.1.4).
    struct vcpu_segment code = { 0xf000, 0x9b, 0xffff, 0xffff0000 };
    vcpu_set_seg(v, VCPU_SEG_CS, &code);
}

void vcpu_set_real_mode(struct vcpu *v, uint16_t cs, uint16_t ip) {
    struct vcpu_segment code = { cs, 0x9b, 0xffff, (uint64_t)cs << 4 };
    struct vcpu_segment data = { 0, 0x93, 0xffff, 0 };
    struct vcpu_segment ldtr = { 0, 0x82, 0xffff, 0 };
    struct vcpu_segment tr = { 0, 0x8b, 0xffff, 0 };
    struct vcpu_segment table = { 0, 0, 0xffff, 0 };

    vcpu_set_seg(v, VCPU_SEG_CS, &code);
    vcpu_set_seg(v, VCPU_SEG_DS, &data);
    vcpu_set_seg(v, VCPU_SEG_ES, &data);
    vcpu_set_seg(v, VCPU_SEG_FS, &data);
    vcpu_set_seg(v, VCPU_SEG_GS, &data);
    vcpu_set_seg(v, VCPU_SEG_SS, &data);
    vcpu_set_seg(v, VCPU_SEG_LDTR, &ldtr);
    vcpu_set_seg(v, VCPU_SEG_TR, &tr);
    vcpu_set_seg(v, VCPU_SEG_GDTR, &table);
    vcpu_set_seg(v, VCPU_SEG_IDTR, &table);

    vcpu_set_rip(v, ip);
    vcpu_set_rsp(v, 0);
    vcpu_set_rflags(v, RFLAGS_FIXED);
    v->gprs = (struct vcpu_gprs){ 0 };
    v->redeliver = 0;

    v->cr0_shadow = CR0_ET;
    v->cr4_shadow = 0;
    if (virt_vmx) {
        vmx_write(VMCS_CR0_SHADOW, v->cr0_shadow);
        vmx_write(VMCS_CR4_SHADOW, v->cr4_shadow);
        vmx_write(VMCS_GUEST_CR0, vmx_cr0_real(v->cr0_shadow));
        vmx_write(VMCS_GUEST_CR4, vmx_cr4_real(v->cr4_shadow));
        vmx_write(VMCS_GUEST_CR3, 0);
        vmx_write(VMCS_GUEST_EFER, 0);
        vmx_catch_mf(v);
        vmx_write(
            VMCS_ENTRY_CONTROLS, vmx_read(VMCS_ENTRY_CONTROLS) & ~(uint64_t)ENTRY_IA32E_MODE_GUEST
        );
        vmx_write(VMCS_GUEST_INTERRUPTIBILITY, 0);
        vmx_write(VMCS_GUEST_ACTIVITY_STATE, ACTIVITY_ACTIVE);
        // INIT drops the processor's translations, which none of the VMCS
        // writes above do: a stale one from before can fault the guest's first
        // fetch once it turns paging back on.
        if (vmx_vpid_usable()) {
            vmx_invvpid(2, 0, 0);
        }
        return;
    }

    struct vmcb_save *s = &v->vmcb->save;
    svm_set_cr0(v, v->cr0_shadow);
    s->cr3 = 0;
    s->cr4 = 0;
    s->efer = EFER_SVME;
    nsvm_set_svme(v, false);
    s->cpl = 0;
    v->vmcb->control.interrupt_shadow = 0;
    svm_flush_guest_tlb(v);
}
