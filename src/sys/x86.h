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

#ifndef SYS__X86_H
#define SYS__X86_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdnoreturn.h>

#define CR0_PE ((uint32_t)1 << 0)
#define CR0_MP ((uint32_t)1 << 1)
#define CR0_EM ((uint32_t)1 << 2)
#define CR0_TS ((uint32_t)1 << 3)
#define CR0_ET ((uint32_t)1 << 4)
#define CR0_NE ((uint32_t)1 << 5)
#define CR0_WP ((uint32_t)1 << 16)
#define CR0_AM ((uint32_t)1 << 18)
#define CR0_NW ((uint32_t)1 << 29)
#define CR0_CD ((uint32_t)1 << 30)
#define CR0_PG ((uint32_t)1 << 31)

#define CR4_VME ((uint32_t)1 << 0)
#define CR4_PVI ((uint32_t)1 << 1)
#define CR4_TSD ((uint32_t)1 << 2)
#define CR4_DE ((uint32_t)1 << 3)
#define CR4_PSE ((uint32_t)1 << 4)
#define CR4_PAE ((uint32_t)1 << 5)
#define CR4_MCE ((uint32_t)1 << 6)
#define CR4_PGE ((uint32_t)1 << 7)
#define CR4_PCE ((uint32_t)1 << 8)
#define CR4_OSFXSR ((uint32_t)1 << 9)
#define CR4_OSXMMEXCPT ((uint32_t)1 << 10)
#define CR4_UMIP ((uint32_t)1 << 11)
#define CR4_LA57 ((uint32_t)1 << 12)
#define CR4_VMXE ((uint32_t)1 << 13)
#define CR4_SMXE ((uint32_t)1 << 14)
#define CR4_FSGSBASE ((uint32_t)1 << 16)
#define CR4_PCIDE ((uint32_t)1 << 17)
#define CR4_OSXSAVE ((uint32_t)1 << 18)
#define CR4_KL ((uint32_t)1 << 19)
#define CR4_SMEP ((uint32_t)1 << 20)
#define CR4_SMAP ((uint32_t)1 << 21)
#define CR4_PKE ((uint32_t)1 << 22)
#define CR4_CET ((uint32_t)1 << 23)
#define CR4_PKS ((uint32_t)1 << 24)
#define CR4_UINTR ((uint32_t)1 << 25)
#define CR4_LASS ((uint32_t)1 << 27)
#define CR4_LAM_SUP ((uint32_t)1 << 28)
#define CR4_FRED ((uint64_t)1 << 32)

#define XCR0_SSE ((uint64_t)1 << 1)
#define XCR0_AVX ((uint64_t)1 << 2)
#define XCR0_ZMM_HI256 ((uint64_t)1 << 6)
#define XCR0_APX ((uint64_t)1 << 19)

#define CR3_LAM_U57 ((uint64_t)1 << 61)
#define CR3_LAM_U48 ((uint64_t)1 << 62)

#define MSR_IA32_TSC 0x10
#define MSR_IA32_APIC_BASE 0x1b
#define MSR_IA32_FEATURE_CONTROL 0x3a
#define MSR_IA32_TSC_ADJUST 0x3b
#define MSR_IA32_XAPIC_DISABLE_STATUS 0xbd
#define MSR_IA32_ARCH_CAPABILITIES 0x10a
#define MSR_IA32_MCG_CAP 0x179
#define MSR_IA32_CLOCK_MODULATION 0x19a
#define MSR_IA32_MISC_ENABLE 0x1a0
#define MSR_IA32_DEBUGCTL 0x1d9
#define MSR_IA32_PAT 0x277
#define MSR_IA32_PERF_GLOBAL_CTRL 0x38f
#define MSR_IA32_RTIT_STATUS 0x571
#define MSR_IA32_U_CET 0x6a0
#define MSR_IA32_S_CET 0x6a2
#define MSR_IA32_TSC_DEADLINE 0x6e0
#define MSR_EFER 0xc0000080
#define MSR_AMD_NODE_ID 0xc001100c

#define APIC_BASE_BSP ((uint64_t)1 << 8)
#define APIC_BASE_EXTD ((uint64_t)1 << 10)
#define APIC_BASE_EN ((uint64_t)1 << 11)
#define APIC_BASE_ADDRESS ((uint64_t)0x000ffffffffff000)

#define LEGACY_XAPIC_DISABLED ((uint64_t)1 << 0)
#define ARCH_CAPABILITIES_XAPIC_DISABLE_STATUS ((uint64_t)1 << 21)

#define DEBUGCTL_LBR ((uint64_t)1 << 0)
#define DEBUGCTL_BTF ((uint64_t)1 << 1)
#define DEBUGCTL_BLCKDB ((uint64_t)1 << 2)
#define DEBUGCTL_TR ((uint64_t)1 << 6)

// SDM 325462-093 Vol. 4, Table 2-2: IA32_U_CET and IA32_S_CET, and
// IA32_LBR_CTL.
#define CET_SH_STK_EN ((uint64_t)1 << 0)
#define CET_ENDBR_EN ((uint64_t)1 << 2)
#define LBR_CTL_LBREN ((uint64_t)1 << 0)

// SDM 325462-093 Vol. 4, Tables 2-2 and 2-3.
#define MISC_ENABLE_LIMIT_CPUID ((uint64_t)1 << 22)
#define MISC_ENABLE_XD_DISABLE ((uint64_t)1 << 34)

// SDM 325462-093 Vol. 3C, Tables 36-6 and 36-7.
#define RTIT_CTL_TRACEEN ((uint32_t)1 << 0)
#define RTIT_STATUS_ERROR ((uint32_t)1 << 4)

#define EFER_SCE ((uint32_t)1 << 0)
#define EFER_LME ((uint32_t)1 << 8)
#define EFER_LMA ((uint32_t)1 << 10)
#define EFER_NXE ((uint32_t)1 << 11)
#define EFER_SVME ((uint32_t)1 << 12)
#define EFER_LMSLE ((uint32_t)1 << 13)
#define EFER_FFXSR ((uint32_t)1 << 14)
#define EFER_TCE ((uint32_t)1 << 15)
#define EFER_INTWB ((uint32_t)1 << 18)
#define EFER_UAIE ((uint32_t)1 << 20)
#define EFER_AIBRSE ((uint32_t)1 << 21)

#define RFLAGS_CF ((uint32_t)1 << 0)
#define RFLAGS_FIXED ((uint32_t)1 << 1)
#define RFLAGS_PF ((uint32_t)1 << 2)
#define RFLAGS_AF ((uint32_t)1 << 4)
#define RFLAGS_ZF ((uint32_t)1 << 6)
#define RFLAGS_SF ((uint32_t)1 << 7)
#define RFLAGS_TF ((uint32_t)1 << 8)
#define RFLAGS_IF ((uint32_t)1 << 9)
#define RFLAGS_DF ((uint32_t)1 << 10)
#define RFLAGS_OF ((uint32_t)1 << 11)
#define RFLAGS_IOPL ((uint32_t)3 << 12)
#define RFLAGS_NT ((uint32_t)1 << 14)
#define RFLAGS_RF ((uint32_t)1 << 16)
#define RFLAGS_VM ((uint32_t)1 << 17)
#define RFLAGS_AC ((uint32_t)1 << 18)
#define RFLAGS_VIF ((uint32_t)1 << 19)
#define RFLAGS_VIP ((uint32_t)1 << 20)
#define RFLAGS_ID ((uint32_t)1 << 21)

#define CPUID_1_ECX_TSC_DEADLINE ((uint32_t)1 << 24)
#define CPUID_1_EDX_ACPI ((uint32_t)1 << 22)
#define CPUID_7_EBX_TSC_ADJUST ((uint32_t)1 << 1)
#define CPUID_7_EBX_MPX ((uint32_t)1 << 14)
#define CPUID_7_EBX_PT ((uint32_t)1 << 25)
#define CPUID_7_EDX_ARCH_LBR ((uint32_t)1 << 19)
#define CPUID_D_1_EAX_XSAVES ((uint32_t)1 << 3)
#define CPUID_80000001_EDX_NX ((uint32_t)1 << 20)
#define CPUID_80000001_EDX_PAGE1GB ((uint32_t)1 << 26)

#define VECTOR_DB 1
#define VECTOR_NMI 2
#define VECTOR_BP 3
#define VECTOR_OF 4
#define VECTOR_UD 6
#define VECTOR_DF 8
#define VECTOR_TS 10
#define VECTOR_NP 11
#define VECTOR_SS 12
#define VECTOR_GP 13
#define VECTOR_PF 14
#define VECTOR_MF 16
#define VECTOR_MC 18
#define VECTOR_VE 20
#define VECTOR_CP 21
#define VECTOR_SX 30

// The page fault's error code (SDM 325462-093 Vol. 3A, Figure 5-12).
#define PF_ERROR_P ((uint32_t)1 << 0)
#define PF_ERROR_W ((uint32_t)1 << 1)
#define PF_ERROR_U ((uint32_t)1 << 2)
#define PF_ERROR_RSVD ((uint32_t)1 << 3)
#define PF_ERROR_I ((uint32_t)1 << 4)
#define PF_ERROR_PK ((uint32_t)1 << 5)
#define PF_ERROR_HLAT ((uint32_t)1 << 7)

// The bits of paging-structure entries, which AMD's nested paging uses too,
// and whose address bits EPT's and the IOMMUs' tables share.
#define PTE_P ((uint64_t)1 << 0)
#define PTE_W ((uint64_t)1 << 1)
#define PTE_U ((uint64_t)1 << 2)
#define PTE_PWT ((uint64_t)1 << 3)
#define PTE_PCD ((uint64_t)1 << 4)
#define PTE_A ((uint64_t)1 << 5)
#define PTE_D ((uint64_t)1 << 6)
#define PTE_PS ((uint64_t)1 << 7)
#define PTE_PAT_4K ((uint64_t)1 << 7)
#define PTE_HLAT_RESTART ((uint64_t)1 << 11)
#define PTE_PAT_LARGE ((uint64_t)1 << 12)
#define PTE_PKEY_SHIFT 59
#define PTE_NX ((uint64_t)1 << 63)
#define PTE_ADDRESS ((uint64_t)0x000ffffffffff000)

// Memory types, as the MTRRs, the PAT, and EPT encode them (SDM 325462-093
// Vol. 3A, Tables 14-8 and 14-10).
#define MT_UC 0
#define MT_WC 1
#define MT_WT 4
#define MT_WP 5
#define MT_WB 6

struct cpuid_regs {
    uint32_t eax;
    uint32_t ebx;
    uint32_t ecx;
    uint32_t edx;
};

static inline struct cpuid_regs cpuid(uint32_t leaf, uint32_t subleaf) {
    struct cpuid_regs r;
    asm volatile (
        "cpuid"
        : [eax] "=a"(r.eax), [ebx] "=b"(r.ebx), [ecx] "=c"(r.ecx), [edx] "=d"(r.edx)
        : [leaf] "a"(leaf), [subleaf] "c"(subleaf)
    );
    return r;
}

// The vendors whose processors the hypervisor runs on, as CPUID's vendor
// string names them, "GenuineIntel" and "AuthenticAMD" in EBX, EDX, and ECX,
// and 0 for another's.
#define X86_CPU_VENDOR_INTEL 1
#define X86_CPU_VENDOR_AMD 2

static inline int x86_cpu_vendor(void) {
    struct cpuid_regs r = cpuid(0, 0);
    if (r.ebx == 0x756e6547 && r.edx == 0x49656e69 && r.ecx == 0x6c65746e) {
        return X86_CPU_VENDOR_INTEL;
    }
    if (r.ebx == 0x68747541 && r.edx == 0x69746e65 && r.ecx == 0x444d4163) {
        return X86_CPU_VENDOR_AMD;
    }
    return 0;
}

// CPUID leaf 1's display family, model, and stepping, which both vendors
// define alike: the extended model counts for base families 6 and 0Fh.
struct x86_cpu_signature {
    uint32_t family;
    uint32_t model;
    uint32_t stepping;
};

static inline struct x86_cpu_signature x86_cpu_signature(void) {
    uint32_t eax = cpuid(1, 0).eax;
    struct x86_cpu_signature s = { (eax >> 8) & 0xf, (eax >> 4) & 0xf, eax & 0xf };
    if (s.family == 6 || s.family == 0xf) {
        s.model |= ((eax >> 16) & 0xf) << 4;
    }
    if (s.family == 0xf) {
        s.family += (eax >> 20) & 0xff;
    }
    return s;
}

static inline uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    asm volatile ("rdmsr" : [lo] "=a"(lo), [hi] "=d"(hi) : [msr] "c"(msr) : "memory");
    return ((uint64_t)hi << 32) | lo;
}

static inline void wrmsr(uint32_t msr, uint64_t value) {
    asm volatile (
        "wrmsr"
        :
        : [msr] "c"(msr), [low] "a"((uint32_t)value), [high] "d"((uint32_t)(value >> 32))
        : "memory"
    );
}

static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    asm volatile ("rdtsc" : [lo] "=a"(lo), [hi] "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static inline void outb(uint16_t port, uint8_t value) {
    asm volatile ("outb %[value], %[port]" :: [value] "a"(value), [port] "Nd"(port) : "memory");
}

static inline void outw(uint16_t port, uint16_t value) {
    asm volatile ("outw %[value], %[port]" :: [value] "a"(value), [port] "Nd"(port) : "memory");
}

static inline void outl(uint16_t port, uint32_t value) {
    asm volatile ("outl %[value], %[port]" :: [value] "a"(value), [port] "Nd"(port) : "memory");
}

static inline uint8_t inb(uint16_t port) {
    uint8_t value;
    asm volatile ("inb %[port], %[value]" : [value] "=a"(value) : [port] "Nd"(port) : "memory");
    return value;
}

static inline uint16_t inw(uint16_t port) {
    uint16_t value;
    asm volatile ("inw %[port], %[value]" : [value] "=a"(value) : [port] "Nd"(port) : "memory");
    return value;
}

static inline uint32_t inl(uint16_t port) {
    uint32_t value;
    asm volatile ("inl %[port], %[value]" : [value] "=a"(value) : [port] "Nd"(port) : "memory");
    return value;
}

static inline uintptr_t read_cr0(void) {
    uintptr_t value;
    asm volatile ("movq %%cr0, %[value]" : [value] "=r"(value));
    return value;
}

static inline void write_cr0(uintptr_t value) {
    asm volatile ("movq %[value], %%cr0" :: [value] "r"(value) : "memory");
}

static inline uintptr_t read_cr2(void) {
    uintptr_t value;
    asm volatile ("movq %%cr2, %[value]" : [value] "=r"(value));
    return value;
}

static inline void write_cr2(uintptr_t value) {
    asm volatile ("movq %[value], %%cr2" :: [value] "r"(value) : "memory");
}

static inline uintptr_t read_cr3(void) {
    uintptr_t value;
    asm volatile ("movq %%cr3, %[value]" : [value] "=r"(value));
    return value;
}

static inline void write_cr3(uintptr_t value) {
    asm volatile ("movq %[value], %%cr3" :: [value] "r"(value) : "memory");
}

static inline uintptr_t read_cr4(void) {
    uintptr_t value;
    asm volatile ("movq %%cr4, %[value]" : [value] "=r"(value));
    return value;
}

static inline void write_cr4(uintptr_t value) {
    asm volatile ("movq %[value], %%cr4" :: [value] "r"(value) : "memory");
}

static inline uintptr_t read_dr6(void) {
    uintptr_t value;
    asm volatile ("movq %%dr6, %[value]" : [value] "=r"(value));
    return value;
}

static inline uintptr_t read_dr7(void) {
    uintptr_t value;
    asm volatile ("movq %%dr7, %[value]" : [value] "=r"(value));
    return value;
}

static inline void cpu_relax(void) {
    asm volatile ("pause" ::: "memory");
}

static inline uint64_t read_rflags(void) {
    uint64_t value;
    asm volatile (
        "pushfq\n\t"
        "popq %[value]"
        : [value] "=r"(value)
        :
        : "memory"
    );
    return value;
}

static inline void cli(void) {
    asm volatile ("cli" ::: "memory");
}

static inline void sti(void) {
    asm volatile ("sti" ::: "memory");
}

static inline void hlt(void) {
    asm volatile ("hlt" ::: "memory");
}

static inline uint64_t xgetbv(uint32_t index) {
    uint32_t lo, hi;
    asm volatile ("xgetbv" : [lo] "=a"(lo), [hi] "=d"(hi) : [index] "c"(index));
    return ((uint64_t)hi << 32) | lo;
}

// The state components of mask that XCR0 enables, saved to and restored from a
// 64-byte aligned XSAVE area in the standard format, the x87 pointers whole.
static inline void xsave(void *area, uint64_t mask) {
    asm volatile (
        "xsave64 (%[area])"
        :
        : [area] "r"(area), [low] "a"((uint32_t)mask), [high] "d"((uint32_t)(mask >> 32))
        : "memory"
    );
}

static inline void xrstor(const void *area, uint64_t mask) {
    asm volatile (
        "xrstor64 (%[area])"
        :
        : [area] "r"(area), [low] "a"((uint32_t)mask), [high] "d"((uint32_t)(mask >> 32))
        : "memory"
    );
}

// The x87 and SSE state, saved to and restored from a 16-byte aligned area of
// FXSAVE_SIZE bytes, the x87 pointers whole.
#define FXSAVE_SIZE 512

static inline void fxsave(void *area) {
    asm volatile ("fxsave64 (%[area])" :: [area] "r"(area) : "memory");
}

static inline void fxrstor(const void *area) {
    asm volatile ("fxrstor64 (%[area])" :: [area] "r"(area) : "memory");
}

static inline void fninit(void) {
    asm volatile ("fninit" ::: "memory");
}

static inline void ldmxcsr(uint32_t value) {
    asm volatile ("ldmxcsr %[value]" :: [value] "m"(value));
}

static inline void wbinvd(void) {
    asm volatile ("wbinvd" ::: "memory");
}

// Writes the cache line that holds p back to memory, if it changed, and
// invalidates it, in order with the stores and other flushes around it (SDM
// 325462-093 Vol. 2A, CLFLUSH).
static inline void clflush(const volatile void *p) {
    asm volatile ("clflush %[line]" :: [line] "m"(*(const volatile uint8_t *)p) : "memory");
}

static inline void invlpg(uintptr_t addr) {
    asm volatile ("invlpg (%[addr])" :: [addr] "r"(addr) : "memory");
}

// Whether each entry of a PAT value names a memory type that the PAT takes: 0,
// 1, 4, 5, 6, or 7 (SDM 325462-093 Vol. 3A, Table 14-10; APM 24593 rev. 3.46,
// 7.8.1).
static inline bool x86_pat_valid(uint64_t pat) {
    for (size_t i = 0; i < 8; i++) {
        uint8_t type = pat >> (i * 8);
        if (type > 7 || type == 2 || type == 3) {
            return false;
        }
    }
    return true;
}

// The bytes an entry of a paging structure at level maps: 4 KiB at level 0,
// the page table's, as in EPT's, nested paging's, and the IOMMUs' tables too.
static inline size_t x86_level_size(size_t level) {
    return (uint64_t)1 << (12 + 9 * level);
}

// The index of the entry for addr in a paging structure at level.
static inline size_t x86_level_index(uintptr_t addr, size_t level) {
    return (addr >> (12 + 9 * level)) & 511;
}

// The base of the page that a leaf entry at level maps.
static inline uintptr_t x86_leaf_address(uint64_t entry, size_t level) {
    return entry & PTE_ADDRESS & ~(x86_level_size(level) - 1);
}

// Both halves of 16 aligned bytes at once, as a device that reads them in one
// go sees them: a locked CMPXCHG16B, where a 16-byte atomic of the compiler's
// may take a lock that the device cannot see.
static inline void x86_store16(volatile void *p, uint64_t low, uint64_t high) {
    volatile uint64_t *q = p;
    uint64_t old_low = q[0];
    uint64_t old_high = q[1];
    bool stored;
    do {
        asm volatile (
            "lock cmpxchg16b %[q]\n\t"
            "setzb %[stored]"
            : [stored] "=qm"(stored), [q] "+m"(*q), [old_low] "+a"(old_low),
              [old_high] "+d"(old_high)
            : [low] "b"(low), [high] "c"(high)
            : "memory", "cc"
        );
    } while (!stored);
}

static inline noreturn void x86_halt_forever(void) {
    for (;;) {
        cli();
        hlt();
    }
}

#endif
