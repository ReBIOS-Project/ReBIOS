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
#include <virt/profile.h>
#include <core.h>
#include <handoff.h>
#include <lib/log.h>
#include <lib/time.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/cpu.h>
#include <sys/mm.h>
#include <sys/x86.h>
#include <virt/run.h>
#include <virt/vcpu.h>
#include <virt/virt.h>

#define PERIOD_NS ((uint64_t)10000000000)

// VMX's basic exit reasons are below 0x100, as are SVM's exit codes but those
// from 0x400 on, nested page faults and AVIC's, which go to slots from 0x100.
#define SLOTS 0x200
#define PAGES 64
#define TOP 8
#define HYPERCALLS 8

// VMX's and SVM's HLT and MWAIT, whose time is the guest's idling, not the
// hypervisor's.
#define VMX_HLT 12
#define VMX_MWAIT 36
#define SVM_HLT 0x78
#define SVM_MWAIT 0x8b

struct counters {
    uint64_t exits[SLOTS];
    uint64_t cycles[SLOTS];
};

struct page_count {
    _Atomic(uint64_t) page;
    _Atomic(size_t) count;
};

bool profile_on;

static struct counters now;
static struct counters before;
static uint32_t *ports;
static uint32_t *ports_before;
static struct page_count pages[PAGES];
static uint64_t hypercalls[HYPERCALLS];
static uint64_t hypercalls_before[HYPERCALLS];
static const char *hypercall_names[HYPERCALLS] = {
    "debug output", "CSM return", "reset", "call32 init", "call32 enter", "call32 return",
    "USB disk", "PnP nodes"
};
static uint64_t last_report;

// VMX's basic exit reasons (SDM 325462-093 Vol. 3D, Table C-1).
static const char *vmx_names[] = {
    [0] = "exception or NMI", [1] = "interrupt", [2] = "triple fault", [3] = "INIT",
    [4] = "SIPI", [5] = "I/O SMI", [6] = "other SMI", [7] = "interrupt window",
    [8] = "NMI window", [9] = "task switch", [10] = "CPUID", [11] = "GETSEC", [12] = "HLT",
    [13] = "INVD", [14] = "INVLPG", [15] = "RDPMC", [16] = "RDTSC", [17] = "RSM",
    [18] = "VMCALL", [19] = "VMCLEAR", [20] = "VMLAUNCH", [21] = "VMPTRLD", [22] = "VMPTRST",
    [23] = "VMREAD", [24] = "VMRESUME", [25] = "VMWRITE", [26] = "VMXOFF", [27] = "VMXON",
    [28] = "CR access", [29] = "MOV DR", [30] = "I/O", [31] = "RDMSR", [32] = "WRMSR",
    [33] = "invalid guest state", [34] = "MSR loading", [36] = "MWAIT", [37] = "monitor trap",
    [39] = "MONITOR", [40] = "PAUSE", [41] = "machine check", [43] = "TPR below threshold",
    [44] = "APIC access", [45] = "EOI", [46] = "GDTR or IDTR access",
    [47] = "LDTR or TR access", [48] = "EPT violation", [49] = "EPT misconfiguration",
    [50] = "INVEPT", [51] = "RDTSCP", [52] = "preemption timer", [53] = "INVVPID",
    [54] = "WBINVD", [55] = "XSETBV", [56] = "APIC write", [57] = "RDRAND", [58] = "INVPCID",
    [59] = "VMFUNC", [60] = "ENCLS", [61] = "RDSEED", [62] = "PML full", [63] = "XSAVES",
    [64] = "XRSTORS", [65] = "PCONFIG", [66] = "SPP", [67] = "UMWAIT", [68] = "TPAUSE",
    [69] = "LOADIWKEY", [70] = "ENCLV", [72] = "ENQCMD PASID", [73] = "ENQCMDS PASID",
    [74] = "bus lock", [75] = "instruction timeout", [76] = "SEAMCALL", [77] = "TDCALL",
    [78] = "RDMSRLIST", [79] = "WRMSRLIST", [80] = "URDMSR", [81] = "UWRMSR",
    [84] = "RDMSR immediate", [85] = "WRMSRNS immediate"
};

// SVM's exit codes (APM 24593 rev. 3.46, Appendix C), those from 400h at 100h
// on, as slot_of() puts them.
static const char *const svm_names[] = {
    [0x00] = "CR0 read", [0x10] = "CR0 write", [0x14] = "CR4 write", [0x60] = "interrupt",
    [0x61] = "NMI", [0x64] = "virtual interrupt", [0x65] = "CR0 selective write",
    [0x72] = "CPUID", [0x76] = "INVD", [0x78] = "HLT", [0x7a] = "INVLPGA", [0x7b] = "I/O",
    [0x7c] = "MSR", [0x7d] = "task switch", [0x7f] = "shutdown", [0x80] = "VMRUN",
    [0x81] = "VMMCALL", [0x82] = "VMLOAD", [0x83] = "VMSAVE", [0x84] = "STGI",
    [0x85] = "CLGI", [0x86] = "SKINIT", [0x8a] = "MONITOR", [0x8b] = "MWAIT",
    [0x8d] = "XSETBV", [0xa0] = "INVLPGB", [0xa1] = "illegal INVLPGB", [0xa4] = "TLBSYNC",
    [0xa6] = "idle HLT", [0x100] = "nested page fault", [0x101] = "AVIC IPI",
    [0x102] = "AVIC access", [0x107] = "PML full"
};

static const char *svm_name(unsigned int slot) {
    if (slot >= 0x40 && slot < 0x60) {
        return "exception";
    }
    return slot < ARRAY_COUNT(svm_names) ? svm_names[slot] : NULL;
}

static unsigned int slot_of(uint32_t reason) {
    if (virt_vmx) {
        return reason & 0xff;
    }
    return reason >= 0x400 ? 0x100 + (reason & 0xff) : reason & 0xff;
}

void profile_init(void) {
    if (core_handoff->config.profile == 0) {
        return;
    }
    size_t port_pages = page_count(0x10000 * sizeof(uint32_t));
    ports = page_alloc(port_pages);
    ports_before = page_alloc(port_pages);
    memset(ports, 0, 0x10000 * sizeof(uint32_t));
    memset(ports_before, 0, 0x10000 * sizeof(uint32_t));
    last_report = time_ns();
    profile_on = true;
    printf(
        "Profiling the guest's exits, every %llu s\n",
        (unsigned long long)(PERIOD_NS / 1000000000)
    );
}

void profile_exit(struct vcpu *v, uint32_t reason) {
    if (!profile_on) {
        return;
    }
    v->profile_slot = slot_of(reason);
    v->profile_tsc = rdtsc();
    atomic_fetch_add_explicit(
        (_Atomic(uint64_t) *)&now.exits[v->profile_slot], 1, memory_order_relaxed
    );
}

void profile_hypercall(uint32_t function) {
    if (profile_on && function < HYPERCALLS) {
        atomic_fetch_add_explicit(
            (_Atomic(uint64_t) *)&hypercalls[function], 1, memory_order_relaxed
        );
    }
}

void profile_io(uint16_t port) {
    if (profile_on) {
        atomic_fetch_add_explicit((_Atomic(uint32_t) *)&ports[port], 1, memory_order_relaxed);
    }
}

void profile_mmio(uintptr_t gpa) {
    if (!profile_on) {
        return;
    }
    uint64_t key = page_down(gpa) + 1;
    for (size_t i = 0; i < PAGES; i++) {
        struct page_count *p = &pages[(unsigned int)((key >> 12) + i) % PAGES];
        uint64_t seen = atomic_load_explicit(&p->page, memory_order_relaxed);
        if (seen == 0) {
            uint64_t expected = 0;
            bool taken = atomic_compare_exchange_strong_explicit(
                &p->page, &expected, key, memory_order_relaxed, memory_order_relaxed
            );
            seen = taken ? key : expected;
        }
        if (seen == key) {
            atomic_fetch_add_explicit(&p->count, 1, memory_order_relaxed);
            return;
        }
    }
}

static void report(uint64_t elapsed_ns) {
    uint64_t hz = time_tsc_hz();
    size_t total = 0;
    uint64_t cycles = 0;
    uint64_t idle = 0;
    unsigned int halt_slot = virt_vmx ? VMX_HLT : SVM_HLT;
    unsigned int mwait_slot = virt_vmx ? VMX_MWAIT : SVM_MWAIT;
    struct {
        unsigned int slot;
        uint64_t exits;
        uint64_t cycles;
    } top[TOP] = { 0 };
    for (size_t slot = 0; slot < SLOTS; slot++) {
        uint64_t exits = now.exits[slot] - before.exits[slot];
        uint64_t c = now.cycles[slot] - before.cycles[slot];
        total += exits;
        if (slot == halt_slot || slot == mwait_slot) {
            idle += c;
        } else {
            cycles += c;
        }
        for (size_t i = 0; i < TOP; i++) {
            if (c > top[i].cycles) {
                memmove(&top[i + 1], &top[i], (TOP - 1 - i) * sizeof(top[0]));
                top[i].slot = slot;
                top[i].exits = exits;
                top[i].cycles = c;
                break;
            }
        }
    }
    before = now;
    uint64_t ms = elapsed_ns / 1000000;
    uint64_t period = hz * ms / 1000 + 1;
    printf(
        "Profile: %llu exits/s, %llu.%llu%% of a processor in the hypervisor, %llu.%llu%% idle\n",
        (unsigned long long)(total * 1000 / (ms != 0 ? ms : 1)),
        (unsigned long long)(cycles * 100 / period),
        (unsigned long long)(cycles * 1000 / period % 10),
        (unsigned long long)(idle * 100 / period),
        (unsigned long long)(idle * 1000 / period % 10)
    );
    for (size_t i = 0; i < TOP && top[i].exits != 0; i++) {
        const char *name = NULL;
        if (!virt_vmx) {
            name = svm_name(top[i].slot);
        } else if (top[i].slot < ARRAY_COUNT(vmx_names)) {
            name = vmx_names[top[i].slot];
        }
        printf(
            "Profile:   %-20s 0x%03x %8llu/s %6llu us each\n",
            name != NULL ? name : "?",
            top[i].slot,
            (unsigned long long)(top[i].exits * 1000 / (ms != 0 ? ms : 1)),
            (unsigned long long)(top[i].cycles * 1000000 / hz / top[i].exits)
        );
    }
    for (size_t i = 0; i < HYPERCALLS; i++) {
        size_t count = hypercalls[i] - hypercalls_before[i];
        hypercalls_before[i] = hypercalls[i];
        if (count != 0) {
            printf(
                "Profile:   hypercall %-14s %8llu/s\n",
                hypercall_names[i] != NULL ? hypercall_names[i] : "?",
                (unsigned long long)count * 1000 / (ms != 0 ? ms : 1)
            );
        }
    }
    for (size_t n = 0; n < TOP; n++) {
        unsigned int best = 0;
        uint32_t most = 0;
        for (size_t port = 0; port < 0x10000; port++) {
            size_t count = ports[port] - ports_before[port];
            if (count > most) {
                most = count;
                best = port;
            }
        }
        if (most == 0) {
            break;
        }
        printf(
            "Profile:   port 0x%04x %8llu/s\n",
            best, (unsigned long long)most * 1000 / (ms != 0 ? ms : 1)
        );
        ports_before[best] = ports[best];
    }
    memcpy(ports_before, ports, 0x10000 * sizeof(uint32_t));
    run_report(ms);
    for (size_t i = 0; i < PAGES; i++) {
        size_t count = atomic_exchange_explicit(&pages[i].count, 0, memory_order_relaxed);
        if (count * 1000 / (ms != 0 ? ms : 1) >= 100) {
            uint64_t page = atomic_load_explicit(&pages[i].page, memory_order_relaxed) - 1;
            printf(
                "Profile:   page %#llx %8llu/s\n",
                (unsigned long long)page, (unsigned long long)count * 1000 / (ms != 0 ? ms : 1)
            );
        }
    }
}

void profile_entry(struct vcpu *v) {
    if (!profile_on) {
        return;
    }
    if (v->profile_tsc != 0) {
        atomic_fetch_add_explicit(
            (_Atomic(uint64_t) *)&now.cycles[v->profile_slot], rdtsc() - v->profile_tsc,
            memory_order_relaxed
        );
        v->profile_tsc = 0;
    }
    if (!v->cpu->bsp) {
        return;
    }
    uint64_t t = time_ns();
    if (t - last_report >= PERIOD_NS) {
        report(t - last_report);
        last_report = t;
    }
}
