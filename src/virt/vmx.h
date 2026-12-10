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

#ifndef VIRT__VMX_H
#define VIRT__VMX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdnoreturn.h>
#include <sys/cpu.h>
#include <virt/vcpu.h>

// VMCS field encodings (SDM 325462-093 Vol. 3D, Appendix B).
#define VMCS_VPID 0x0000
#define VMCS_EPTP_INDEX 0x0004
#define VMCS_HLAT_PREFIX_SIZE 0x0006
#define VMCS_VIRTUAL_TIMER_VECTOR 0x000a
#define VMCS_POSTED_INTR_NV 0x0002
#define VMCS_LAST_PID_POINTER_INDEX 0x0008
#define VMCS_GUEST_ES_SEL 0x0800
#define VMCS_GUEST_CS_SEL 0x0802
#define VMCS_GUEST_SS_SEL 0x0804
#define VMCS_GUEST_DS_SEL 0x0806
#define VMCS_GUEST_FS_SEL 0x0808
#define VMCS_GUEST_GS_SEL 0x080a
#define VMCS_GUEST_LDTR_SEL 0x080c
#define VMCS_GUEST_TR_SEL 0x080e
#define VMCS_GUEST_INTR_STATUS 0x0810
#define VMCS_GUEST_PML_INDEX 0x0812
#define VMCS_GUEST_UINV 0x0814
#define VMCS_HOST_ES_SEL 0x0c00
#define VMCS_HOST_CS_SEL 0x0c02
#define VMCS_HOST_SS_SEL 0x0c04
#define VMCS_HOST_DS_SEL 0x0c06
#define VMCS_HOST_FS_SEL 0x0c08
#define VMCS_HOST_GS_SEL 0x0c0a
#define VMCS_HOST_TR_SEL 0x0c0c

#define VMCS_IO_BITMAP_A 0x2000
#define VMCS_IO_BITMAP_B 0x2002
#define VMCS_MSR_BITMAP 0x2004
#define VMCS_EXIT_MSR_STORE_ADDR 0x2006
#define VMCS_EXIT_MSR_LOAD_ADDR 0x2008
#define VMCS_ENTRY_MSR_LOAD_ADDR 0x200a
#define VMCS_PML_ADDRESS 0x200e
#define VMCS_TSC_OFFSET 0x2010
#define VMCS_VIRTUAL_APIC_ADDR 0x2012
#define VMCS_APIC_ACCESS_ADDR 0x2014
#define VMCS_POSTED_INTR_DESC 0x2016
#define VMCS_VMFUNC_CONTROLS 0x2018
#define VMCS_EPT_POINTER 0x201a
#define VMCS_EOI_EXIT0 0x201c
#define VMCS_EOI_EXIT1 0x201e
#define VMCS_EOI_EXIT2 0x2020
#define VMCS_EOI_EXIT3 0x2022
#define VMCS_EPTP_LIST 0x2024
#define VMCS_VMREAD_BITMAP 0x2026
#define VMCS_VMWRITE_BITMAP 0x2028
#define VMCS_VE_INFO_ADDR 0x202a
#define VMCS_SPPTP 0x2030
#define VMCS_XSS_EXIT_BITMAP 0x202c
#define VMCS_TSC_MULTIPLIER 0x2032
#define VMCS_TERTIARY_CONTROLS 0x2034
#define VMCS_HLATP 0x2040
#define VMCS_SPEC_CTRL_MASK 0x204a
#define VMCS_SPEC_CTRL_SHADOW 0x204c
#define VMCS_GUEST_DEADLINE_SHADOW 0x204e
#define VMCS_PID_POINTER_TABLE 0x2042
#define VMCS_EXIT_CONTROLS2 0x2044
#define VMCS_INJECTED_EVENT_DATA 0x2052
#define VMCS_GUEST_PHYS_ADDR 0x2400
#define VMCS_MSR_DATA 0x2402
#define VMCS_ORIGINAL_EVENT_DATA 0x2404
// Intel APX 355828-009, 3.1.4.4.1.
#define VMCS_EXIT_EXT_INSTR_INFO 0x2406
#define VMCS_LINK_POINTER 0x2800
#define VMCS_GUEST_DEBUGCTL 0x2802
#define VMCS_GUEST_PAT 0x2804
#define VMCS_GUEST_EFER 0x2806
// IA32_FRED_CONFIG, RSP1 to RSP3, STKLVLS, and SSP1 to SSP3, 2 encodings
// apart, of the guest and of the host (SDM 325462-093 Vol. 3D, Tables B-4 and
// B-5).
#define VMCS_GUEST_FRED 0x281a
#define VMCS_GUEST_SPEC_CTRL 0x282e
#define VMCS_GUEST_DEADLINE 0x2830
#define VMCS_HOST_FRED 0x2c08
#define VMCS_HOST_SPEC_CTRL 0x2c1a
#define VMCS_FRED_FIELDS 8
#define VMCS_GUEST_PERF_GLOBAL_CTRL 0x2808
#define VMCS_GUEST_PDPTE0 0x280a
#define VMCS_GUEST_PDPTE1 0x280c
#define VMCS_GUEST_PDPTE2 0x280e
#define VMCS_GUEST_PDPTE3 0x2810
#define VMCS_GUEST_BNDCFGS 0x2812
#define VMCS_GUEST_RTIT_CTL 0x2814
#define VMCS_GUEST_LBR_CTL 0x2816
#define VMCS_GUEST_PKRS 0x2818
#define VMCS_HOST_PAT 0x2c00
#define VMCS_HOST_EFER 0x2c02
#define VMCS_HOST_PERF_GLOBAL_CTRL 0x2c04
#define VMCS_HOST_PKRS 0x2c06

#define VMCS_PIN_CONTROLS 0x4000
#define VMCS_PROC_CONTROLS 0x4002
#define VMCS_EXCEPTION_BITMAP 0x4004
#define VMCS_PF_ERROR_MASK 0x4006
#define VMCS_PF_ERROR_MATCH 0x4008
#define VMCS_CR3_TARGET_COUNT 0x400a
#define VMCS_EXIT_CONTROLS 0x400c
#define VMCS_EXIT_MSR_STORE_COUNT 0x400e
#define VMCS_EXIT_MSR_LOAD_COUNT 0x4010
#define VMCS_ENTRY_CONTROLS 0x4012
#define VMCS_ENTRY_MSR_LOAD_COUNT 0x4014
#define VMCS_ENTRY_INTR_INFO 0x4016
#define VMCS_ENTRY_EXCEPTION_ERROR 0x4018
#define VMCS_ENTRY_INSTR_LEN 0x401a
#define VMCS_TPR_THRESHOLD 0x401c
#define VMCS_PROC_CONTROLS2 0x401e
#define VMCS_PLE_GAP 0x4020
#define VMCS_PLE_WINDOW 0x4022
#define VMCS_INSTRUCTION_TIMEOUT 0x4024
#define VMCS_VM_INSTR_ERROR 0x4400
#define VMCS_EXIT_REASON 0x4402
#define VMCS_EXIT_INTR_INFO 0x4404
#define VMCS_EXIT_INTR_ERROR 0x4406
#define VMCS_IDT_VECTORING_INFO 0x4408
#define VMCS_IDT_VECTORING_ERROR 0x440a
#define VMCS_EXIT_INSTR_LEN 0x440c
#define VMCS_EXIT_INSTR_INFO 0x440e
#define VMCS_GUEST_ES_LIMIT 0x4800
#define VMCS_GUEST_CS_LIMIT 0x4802
#define VMCS_GUEST_SS_LIMIT 0x4804
#define VMCS_GUEST_DS_LIMIT 0x4806
#define VMCS_GUEST_FS_LIMIT 0x4808
#define VMCS_GUEST_GS_LIMIT 0x480a
#define VMCS_GUEST_LDTR_LIMIT 0x480c
#define VMCS_GUEST_TR_LIMIT 0x480e
#define VMCS_GUEST_GDTR_LIMIT 0x4810
#define VMCS_GUEST_IDTR_LIMIT 0x4812
#define VMCS_GUEST_ES_AR 0x4814
#define VMCS_GUEST_CS_AR 0x4816
#define VMCS_GUEST_SS_AR 0x4818
#define VMCS_GUEST_DS_AR 0x481a
#define VMCS_GUEST_FS_AR 0x481c
#define VMCS_GUEST_GS_AR 0x481e
#define VMCS_GUEST_LDTR_AR 0x4820
#define VMCS_GUEST_TR_AR 0x4822
#define VMCS_GUEST_INTERRUPTIBILITY 0x4824
#define VMCS_GUEST_ACTIVITY_STATE 0x4826
#define VMCS_GUEST_SMBASE 0x4828
#define VMCS_GUEST_SYSENTER_CS 0x482a
#define VMCS_PREEMPTION_TIMER 0x482e
#define VMCS_HOST_SYSENTER_CS 0x4c00

#define VMCS_CR0_MASK 0x6000
#define VMCS_CR4_MASK 0x6002
#define VMCS_CR0_SHADOW 0x6004
#define VMCS_CR4_SHADOW 0x6006
#define VMCS_EXIT_QUALIFICATION 0x6400
#define VMCS_GUEST_LINEAR_ADDR 0x640a
#define VMCS_GUEST_CR0 0x6800
#define VMCS_GUEST_CR3 0x6802
#define VMCS_GUEST_CR4 0x6804
#define VMCS_GUEST_ES_BASE 0x6806
#define VMCS_GUEST_CS_BASE 0x6808
#define VMCS_GUEST_SS_BASE 0x680a
#define VMCS_GUEST_DS_BASE 0x680c
#define VMCS_GUEST_FS_BASE 0x680e
#define VMCS_GUEST_GS_BASE 0x6810
#define VMCS_GUEST_LDTR_BASE 0x6812
#define VMCS_GUEST_TR_BASE 0x6814
#define VMCS_GUEST_GDTR_BASE 0x6816
#define VMCS_GUEST_IDTR_BASE 0x6818
#define VMCS_GUEST_DR7 0x681a
#define VMCS_GUEST_RSP 0x681c
#define VMCS_GUEST_RIP 0x681e
#define VMCS_GUEST_RFLAGS 0x6820
#define VMCS_GUEST_PENDING_DBG 0x6822
#define VMCS_GUEST_SYSENTER_ESP 0x6824
#define VMCS_GUEST_SYSENTER_EIP 0x6826
#define VMCS_GUEST_S_CET 0x6828
#define VMCS_GUEST_SSP 0x682a
#define VMCS_GUEST_INTR_SSP_TABLE 0x682c
#define VMCS_HOST_CR0 0x6c00
#define VMCS_HOST_CR3 0x6c02
#define VMCS_HOST_CR4 0x6c04
#define VMCS_HOST_FS_BASE 0x6c06
#define VMCS_HOST_GS_BASE 0x6c08
#define VMCS_HOST_TR_BASE 0x6c0a
#define VMCS_HOST_GDTR_BASE 0x6c0c
#define VMCS_HOST_IDTR_BASE 0x6c0e
#define VMCS_HOST_SYSENTER_ESP 0x6c10
#define VMCS_HOST_SYSENTER_EIP 0x6c12
#define VMCS_HOST_RSP 0x6c14
#define VMCS_HOST_RIP 0x6c16
#define VMCS_HOST_S_CET 0x6c18
#define VMCS_HOST_SSP 0x6c1a
#define VMCS_HOST_INTR_SSP_TABLE 0x6c1c

// Pin-based controls (SDM 325462-093 Vol. 3C, Table 27-5).
#define PIN_EXT_INTR_EXITING ((uint32_t)1 << 0)
#define PIN_NMI_EXITING ((uint32_t)1 << 3)
#define PIN_VIRTUAL_NMIS ((uint32_t)1 << 5)
#define PIN_PREEMPTION_TIMER ((uint32_t)1 << 6)
#define PIN_POSTED_INTR ((uint32_t)1 << 7)

// Primary processor-based controls (SDM 325462-093 Vol. 3C, Table 27-6).
#define PROC_INTR_WINDOW_EXITING ((uint32_t)1 << 2)
#define PROC_TSC_OFFSETTING ((uint32_t)1 << 3)
#define PROC_HLT_EXITING ((uint32_t)1 << 7)
#define PROC_INVLPG_EXITING ((uint32_t)1 << 9)
#define PROC_MWAIT_EXITING ((uint32_t)1 << 10)
#define PROC_RDPMC_EXITING ((uint32_t)1 << 11)
#define PROC_RDTSC_EXITING ((uint32_t)1 << 12)
#define PROC_CR3_LOAD_EXITING ((uint32_t)1 << 15)
#define PROC_CR3_STORE_EXITING ((uint32_t)1 << 16)
#define PROC_TERTIARY_CONTROLS ((uint32_t)1 << 17)
#define PROC_CR8_LOAD_EXITING ((uint32_t)1 << 19)
#define PROC_CR8_STORE_EXITING ((uint32_t)1 << 20)
#define PROC_TPR_SHADOW ((uint32_t)1 << 21)
#define PROC_NMI_WINDOW_EXITING ((uint32_t)1 << 22)
#define PROC_MOV_DR_EXITING ((uint32_t)1 << 23)
#define PROC_UNCOND_IO_EXITING ((uint32_t)1 << 24)
#define PROC_IO_BITMAPS ((uint32_t)1 << 25)
#define PROC_MONITOR_TRAP_FLAG ((uint32_t)1 << 27)
#define PROC_MSR_BITMAPS ((uint32_t)1 << 28)
#define PROC_MONITOR_EXITING ((uint32_t)1 << 29)
#define PROC_PAUSE_EXITING ((uint32_t)1 << 30)
#define PROC_SECONDARY_CONTROLS ((uint32_t)1 << 31)

// Secondary processor-based controls (SDM 325462-093 Vol. 3C, Table 27-7).
#define PROC2_VIRT_APIC_ACCESSES ((uint32_t)1 << 0)
#define PROC2_EPT ((uint32_t)1 << 1)
#define PROC2_DESC_TABLE_EXITING ((uint32_t)1 << 2)
#define PROC2_RDTSCP ((uint32_t)1 << 3)
#define PROC2_VIRT_X2APIC ((uint32_t)1 << 4)
#define PROC2_VPID ((uint32_t)1 << 5)
#define PROC2_WBINVD_EXITING ((uint32_t)1 << 6)
#define PROC2_UNRESTRICTED_GUEST ((uint32_t)1 << 7)
#define PROC2_APIC_REG_VIRT ((uint32_t)1 << 8)
#define PROC2_VIRT_INTR_DELIVERY ((uint32_t)1 << 9)
#define PROC2_PAUSE_LOOP_EXITING ((uint32_t)1 << 10)
#define PROC2_RDRAND_EXITING ((uint32_t)1 << 11)
#define PROC2_INVPCID ((uint32_t)1 << 12)
#define PROC2_VMFUNC ((uint32_t)1 << 13)
#define PROC2_VMCS_SHADOWING ((uint32_t)1 << 14)
#define PROC2_RDSEED_EXITING ((uint32_t)1 << 16)
#define PROC2_PML ((uint32_t)1 << 17)
#define PROC2_EPT_VE ((uint32_t)1 << 18)
#define PROC2_CONCEAL_VMX_FROM_PT ((uint32_t)1 << 19)
#define PROC2_XSAVES ((uint32_t)1 << 20)
#define PROC2_MBEC ((uint32_t)1 << 22)
#define PROC2_SPP ((uint32_t)1 << 23)
#define PROC2_PT_USE_GPA ((uint32_t)1 << 24)
#define PROC2_TSC_SCALING ((uint32_t)1 << 25)
#define PROC2_USER_WAIT_PAUSE ((uint32_t)1 << 26)
#define PROC2_BUS_LOCK_DETECTION ((uint32_t)1 << 30)
#define PROC2_INSTRUCTION_TIMEOUT ((uint32_t)1 << 31)

// Tertiary processor-based VM-execution controls (SDM 325462-093 Vol. 3C,
// Table 27-8).
#define PROC3_HLAT ((uint64_t)1 << 1)
#define PROC3_EPT_PAGING_WRITE ((uint64_t)1 << 2)
#define PROC3_GUEST_PAGING_VERIFY ((uint64_t)1 << 3)
#define PROC3_IPI_VIRT ((uint64_t)1 << 4)
#define PROC3_MSR_LIST ((uint64_t)1 << 6)
#define PROC3_SPEC_CTRL_VIRT ((uint64_t)1 << 7)
#define PROC3_APIC_TIMER_VIRT ((uint64_t)1 << 8)

// Primary VM-exit controls (SDM 325462-093 Vol. 3C, Table 27-14).
#define EXIT_SAVE_DEBUG_CONTROLS ((uint32_t)1 << 2)
#define EXIT_HOST_ADDR_SPACE_SIZE ((uint32_t)1 << 9)
#define EXIT_LOAD_PERF_GLOBAL_CTRL ((uint32_t)1 << 12)
#define EXIT_ACK_INTR_ON_EXIT ((uint32_t)1 << 15)
#define EXIT_SAVE_PAT ((uint32_t)1 << 18)
#define EXIT_LOAD_PAT ((uint32_t)1 << 19)
#define EXIT_SAVE_EFER ((uint32_t)1 << 20)
#define EXIT_LOAD_EFER ((uint32_t)1 << 21)
#define EXIT_SAVE_PREEMPTION_TIMER ((uint32_t)1 << 22)
#define EXIT_CLEAR_BNDCFGS ((uint32_t)1 << 23)
#define EXIT_CONCEAL_VMX_FROM_PT ((uint32_t)1 << 24)
#define EXIT_CLEAR_RTIT_CTL ((uint32_t)1 << 25)
#define EXIT_CLEAR_LBR_CTL ((uint32_t)1 << 26)
#define EXIT_CLEAR_UINV ((uint32_t)1 << 27)
#define EXIT_LOAD_CET_STATE ((uint32_t)1 << 28)
#define EXIT_LOAD_PKRS ((uint32_t)1 << 29)
#define EXIT_SAVE_PERF_GLOBAL_CTRL ((uint32_t)1 << 30)
#define EXIT_ACTIVATE_SECONDARY ((uint32_t)1 << 31)

// Secondary VM-exit controls (SDM 325462-093 Vol. 3C, Table 27-15).
#define EXIT2_SAVE_FRED ((uint64_t)1 << 0)
#define EXIT2_LOAD_FRED ((uint64_t)1 << 1)
#define EXIT2_LOAD_SPEC_CTRL ((uint64_t)1 << 2)
#define EXIT2_PREMATURELY_BUSY_SS ((uint64_t)1 << 3)

// VM-entry controls (SDM 325462-093 Vol. 3C, Table 27-17).
#define ENTRY_LOAD_DEBUG_CONTROLS ((uint32_t)1 << 2)
#define ENTRY_IA32E_MODE_GUEST ((uint32_t)1 << 9)
#define ENTRY_SMM ((uint32_t)1 << 10)
#define ENTRY_LOAD_PERF_GLOBAL_CTRL ((uint32_t)1 << 13)
#define ENTRY_LOAD_PAT ((uint32_t)1 << 14)
#define ENTRY_LOAD_EFER ((uint32_t)1 << 15)
#define ENTRY_LOAD_BNDCFGS ((uint32_t)1 << 16)
#define ENTRY_CONCEAL_VMX_FROM_PT ((uint32_t)1 << 17)
#define ENTRY_LOAD_RTIT_CTL ((uint32_t)1 << 18)
#define ENTRY_LOAD_UINV ((uint32_t)1 << 19)
#define ENTRY_LOAD_CET_STATE ((uint32_t)1 << 20)
#define ENTRY_LOAD_LBR_CTL ((uint32_t)1 << 21)
#define ENTRY_LOAD_PKRS ((uint32_t)1 << 22)
#define ENTRY_LOAD_FRED ((uint32_t)1 << 23)
#define ENTRY_LOAD_SPEC_CTRL ((uint32_t)1 << 24)

// Guest segment access rights (SDM 325462-093 Vol. 3C, Table 27-2).
#define VMX_AR_L ((uint32_t)1 << 13)

// Basic exit reasons (SDM 325462-093 Vol. 3D, Appendix C).
#define EXIT_REASON_EXCEPTION_NMI 0
#define EXIT_REASON_EXTERNAL_INTR 1
#define EXIT_REASON_TRIPLE_FAULT 2
#define EXIT_REASON_INIT 3
#define EXIT_REASON_SIPI 4
#define EXIT_REASON_IO_SMI 5
#define EXIT_REASON_OTHER_SMI 6
#define EXIT_REASON_INTR_WINDOW 7
#define EXIT_REASON_NMI_WINDOW 8
#define EXIT_REASON_TASK_SWITCH 9
#define EXIT_REASON_CPUID 10
#define EXIT_REASON_GETSEC 11
#define EXIT_REASON_HLT 12
#define EXIT_REASON_INVD 13
#define EXIT_REASON_INVLPG 14
#define EXIT_REASON_RDPMC 15
#define EXIT_REASON_RDTSC 16
#define EXIT_REASON_RSM 17
#define EXIT_REASON_VMCALL 18
#define EXIT_REASON_VMCLEAR 19
#define EXIT_REASON_VMLAUNCH 20
#define EXIT_REASON_VMPTRLD 21
#define EXIT_REASON_VMPTRST 22
#define EXIT_REASON_VMREAD 23
#define EXIT_REASON_VMRESUME 24
#define EXIT_REASON_VMWRITE 25
#define EXIT_REASON_VMXOFF 26
#define EXIT_REASON_VMXON 27
#define EXIT_REASON_CR_ACCESS 28
#define EXIT_REASON_DR_ACCESS 29
#define EXIT_REASON_IO 30
#define EXIT_REASON_RDMSR 31
#define EXIT_REASON_WRMSR 32
#define EXIT_REASON_INVALID_GUEST_STATE 33
#define EXIT_REASON_MSR_LOADING 34
#define EXIT_REASON_MWAIT 36
#define EXIT_REASON_MONITOR_TRAP 37
#define EXIT_REASON_MONITOR 39
#define EXIT_REASON_PAUSE 40
#define EXIT_REASON_MACHINE_CHECK 41
#define EXIT_REASON_TPR_BELOW_THRESHOLD 43
#define EXIT_REASON_APIC_ACCESS 44
#define EXIT_REASON_VIRTUALIZED_EOI 45
#define EXIT_REASON_GDTR_IDTR 46
#define EXIT_REASON_LDTR_TR 47
#define EXIT_REASON_EPT_VIOLATION 48
#define EXIT_REASON_EPT_MISCONFIG 49
#define EXIT_REASON_INVEPT 50
#define EXIT_REASON_RDTSCP 51
#define EXIT_REASON_PREEMPTION_TIMER 52
#define EXIT_REASON_INVVPID 53
#define EXIT_REASON_WBINVD 54
#define EXIT_REASON_XSETBV 55
#define EXIT_REASON_APIC_WRITE 56
#define EXIT_REASON_RDRAND 57
#define EXIT_REASON_INVPCID 58
#define EXIT_REASON_VMFUNC 59
#define EXIT_REASON_RDSEED 61
#define EXIT_REASON_PML_FULL 62
#define EXIT_REASON_XSAVES 63
#define EXIT_REASON_XRSTORS 64
#define EXIT_REASON_SPP 66
#define EXIT_REASON_RDMSRLIST 78
#define EXIT_REASON_WRMSRLIST 79
#define EXIT_REASON_URDMSR 80
#define EXIT_REASON_UWRMSR 81
#define EXIT_REASON_RDMSR_IMM 84
#define EXIT_REASON_WRMSRNS_IMM 85

#define EXIT_REASON_BUSY_SHADOW_STACK ((uint32_t)1 << 25)
#define EXIT_REASON_ENTRY_FAILURE ((uint32_t)1 << 31)

// EPT violation exit qualification (SDM 325462-093 Vol. 3C, Table 30-7): the
// access, the rights the EPT entries gave (bits 6:3), whether the guest-linear
// address is known and was translated rather than a paging-structure entry's,
// what paging gave the linear address, IRET's NMI unblocking, whether it was a
// shadow-stack access and what supervisor shadow-stack control found in the
// entry that maps the page, and whether the processor made the access outside
// of any instruction.
#define EPT_QUAL_READ ((uint64_t)1 << 0)
#define EPT_QUAL_WRITE ((uint64_t)1 << 1)
#define EPT_QUAL_FETCH ((uint64_t)1 << 2)
#define EPT_QUAL_RIGHTS_SHIFT 3
#define EPT_QUAL_LINEAR ((uint64_t)1 << 7)
#define EPT_QUAL_TRANSLATION ((uint64_t)1 << 8)
#define EPT_QUAL_USER ((uint64_t)1 << 9)
#define EPT_QUAL_WRITABLE ((uint64_t)1 << 10)
#define EPT_QUAL_XD ((uint64_t)1 << 11)
#define EPT_QUAL_NMI_UNBLOCKED ((uint64_t)1 << 12)
#define EPT_QUAL_SHADOW_STACK ((uint64_t)1 << 13)
#define EPT_QUAL_SUPERVISOR_SHADOW_STACK ((uint64_t)1 << 14)
#define EPT_QUAL_GUEST_PAGING_VERIFY ((uint64_t)1 << 15)
#define EPT_QUAL_ASYNC ((uint64_t)1 << 16)

// IA32_VMX_EPT_VPID_CAP (SDM 325462-093 Vol. 3D, A.10).
#define EPT_CAP_EXEC_ONLY ((uint64_t)1 << 0)
#define EPT_CAP_WALK_4 ((uint64_t)1 << 6)
#define EPT_CAP_WALK_5 ((uint64_t)1 << 7)
#define EPT_CAP_UC ((uint64_t)1 << 8)
#define EPT_CAP_WB ((uint64_t)1 << 14)
#define EPT_CAP_2M ((uint64_t)1 << 16)
#define EPT_CAP_1G ((uint64_t)1 << 17)
#define EPT_CAP_INVEPT ((uint64_t)1 << 20)
#define EPT_CAP_AD ((uint64_t)1 << 21)
#define EPT_CAP_ADVANCED_INFO ((uint64_t)1 << 22)
#define EPT_CAP_SHADOW_STACK ((uint64_t)1 << 23)
#define EPT_CAP_INVEPT_SINGLE ((uint64_t)1 << 25)
#define EPT_CAP_INVEPT_ALL ((uint64_t)1 << 26)
#define EPT_CAP_HLAT_PREFIX ((uint64_t)0x3f << 48)
#define VPID_CAP_INVVPID ((uint64_t)1 << 32)
#define VPID_CAP_INVVPID_ADDRESS ((uint64_t)1 << 40)
#define VPID_CAP_INVVPID_SINGLE ((uint64_t)1 << 41)
#define VPID_CAP_INVVPID_ALL ((uint64_t)1 << 42)
#define VPID_CAP_INVVPID_GLOBALS ((uint64_t)1 << 43)

// EPT paging-structure entries (SDM 325462-093 Vol. 3C, 31.3.2), whose dirty
// flags (31.3.5) and supervisor shadow-stack bits (31.3.3.2) the EPT pointer
// enables, and the bits reserved in those that reference tables, bit 7 aside.
#define EPT_R ((uint64_t)1 << 0)
#define EPT_W ((uint64_t)1 << 1)
#define EPT_X ((uint64_t)1 << 2)
#define EPT_MEMTYPE_SHIFT 3
#define EPT_IPAT ((uint64_t)1 << 6)
#define EPT_LARGE ((uint64_t)1 << 7)
#define EPT_ACCESSED ((uint64_t)1 << 8)
#define EPT_DIRTY ((uint64_t)1 << 9)
#define EPT_XU ((uint64_t)1 << 10)
#define EPT_VERIFY_GUEST_PAGING ((uint64_t)1 << 57)
#define EPT_PAGING_WRITE ((uint64_t)1 << 58)
#define EPT_SUPERVISOR_SHADOW_STACK ((uint64_t)1 << 60)
#define EPT_SPP ((uint64_t)1 << 61)
#define EPT_SUPPRESS_VE ((uint64_t)1 << 63)
#define EPT_TABLE_RESERVED ((uint64_t)0x78)

// The EPTP (SDM 325462-093 Vol. 3C, Table 27-9).
#define EPTP_LEVELS(eptp) ((int)((eptp) >> 3 & 7) + 1)
#define EPTP_AD ((uint64_t)1 << 6)
#define EPTP_SUPERVISOR_SHADOW_STACK ((uint64_t)1 << 7)
#define EPTP_RESERVED ((uint64_t)0xf00)
#define EPTP_UC 0
#define EPTP_WB 6

// APIC-access exit qualification: the page offset, and the access type (SDM
// 325462-093 Vol. 3C, Table 30-6).
#define APIC_ACCESS_OFFSET_MASK ((uint64_t)0xfff)
#define APIC_ACCESS_TYPE(qual) (((qual) >> 12) & 0xf)
#define APIC_ACCESS_DATA_READ 0
#define APIC_ACCESS_DATA_WRITE 1
#define APIC_ACCESS_LINEAR_ASYNC 4
#define APIC_ACCESS_PHYSICAL_ASYNC 11

// Event injection and exit interruption information fields.
#define INTR_INFO_VALID ((uint32_t)1 << 31)
#define INTR_INFO_ERROR_CODE ((uint32_t)1 << 11)
#define INTR_INFO_NMI_UNBLOCKED ((uint32_t)1 << 12)
#define INTR_INFO_NESTED_EXCEPTION ((uint32_t)1 << 13)
#define INTR_TYPE_EXT_INTR ((uint32_t)0 << 8)
#define INTR_TYPE_NMI ((uint32_t)2 << 8)
#define INTR_TYPE_HW_EXCEPTION ((uint32_t)3 << 8)
#define INTR_TYPE_SW_INTR ((uint32_t)4 << 8)
#define INTR_TYPE_PRIV_SW_EXCEPTION ((uint32_t)5 << 8)
#define INTR_TYPE_SW_EXCEPTION ((uint32_t)6 << 8)
#define INTR_TYPE_OTHER_EVENT ((uint32_t)7 << 8)

// Guest interruptibility state.
#define INTERRUPTIBILITY_STI ((uint32_t)1 << 0)
#define INTERRUPTIBILITY_MOV_SS ((uint32_t)1 << 1)
#define INTERRUPTIBILITY_SMI ((uint32_t)1 << 2)
#define INTERRUPTIBILITY_NMI ((uint32_t)1 << 3)

// Guest pending debug exceptions.
#define PENDING_DBG_ENABLED ((uint64_t)1 << 12)
#define PENDING_DBG_BS ((uint64_t)1 << 14)

// Guest activity states.
#define ACTIVITY_ACTIVE 0
#define ACTIVITY_HLT 1
#define ACTIVITY_SHUTDOWN 2
#define ACTIVITY_WAIT_SIPI 3

// Capability MSRs (SDM 325462-093 Vol. 3D, Appendix A).
#define MSR_IA32_VMX_BASIC 0x480
#define MSR_IA32_VMX_PINBASED_CTLS 0x481
#define MSR_IA32_VMX_PROCBASED_CTLS 0x482
#define MSR_IA32_VMX_EXIT_CTLS 0x483
#define MSR_IA32_VMX_ENTRY_CTLS 0x484
#define MSR_IA32_VMX_MISC 0x485
#define MSR_IA32_VMX_CR0_FIXED0 0x486
#define MSR_IA32_VMX_CR0_FIXED1 0x487
#define MSR_IA32_VMX_CR4_FIXED0 0x488
#define MSR_IA32_VMX_CR4_FIXED1 0x489
#define MSR_IA32_VMX_VMCS_ENUM 0x48a
#define MSR_IA32_VMX_PROCBASED_CTLS2 0x48b
#define MSR_IA32_VMX_EPT_VPID_CAP 0x48c
#define MSR_IA32_VMX_TRUE_PINBASED_CTLS 0x48d
#define MSR_IA32_VMX_TRUE_PROCBASED_CTLS 0x48e
#define MSR_IA32_VMX_TRUE_EXIT_CTLS 0x48f
#define MSR_IA32_VMX_TRUE_ENTRY_CTLS 0x490
#define MSR_IA32_VMX_VMFUNC 0x491
#define MSR_IA32_VMX_PROCBASED_CTLS3 0x492
#define MSR_IA32_VMX_EXIT_CTLS2 0x493

// IA32_VMX_MISC: Intel PT can run in VMX operation (SDM 325462-093 Vol. 3D,
// A.6).
#define VMX_MISC_PT ((uint64_t)1 << 14)

#define FEATURE_CONTROL_LOCK ((uint32_t)1 << 0)
#define FEATURE_CONTROL_VMX_OUTSIDE_SMX ((uint32_t)1 << 2)

// The pages of the I/O bitmaps A and B, and of the MSR bitmaps (SDM 325462-093
// Vol. 3C, 27.6.4 and 27.6.9).
#define VMX_IO_BITMAP_PAGES 2
#define VMX_MSR_BITMAP_PAGES 1

struct vcpu_segment;
struct vcpu;
struct vmx_vmcs_cache;

// A VMCS of the vCPU's but its current one, as the vCPU keeps that.
struct vmx_vmcs {
    void *vmcs;
    uintptr_t pa;
    bool launched;
    struct vmx_vmcs_cache *cache;
};

// Why VMX cannot serve ReBIOS on this processor, or NULL, with in_setup true
// where the firmware's setup may give it, all without changing anything.
const char *vmx_unusable(bool *in_setup);
bool vmx_supported(void);
void vmx_cpu_init(void);
// Leaves VMX operation, the vCPU's VMCS cleared to memory first.
void vmx_cpu_off(void);
void vmx_vcpu_init(struct vcpu *v);
// The vCPU's VMCS set up anew, as at its creation.
void vmx_vcpu_power_on(struct vcpu *v);
noreturn void vmx_run(struct vcpu *v);
// Whether the guest's VMCS gets the secondary processor-based control.
bool vmx_secondary_allowed(uint32_t control);
// Whether the guest's VMCS gets the pin-based control.
bool vmx_pin_allowed(uint32_t control);
// Whether it gets the tertiary processor-based control.
bool vmx_tertiary_allowed(uint64_t control);
// A VMX capability MSR, the TRUE ones as the processor's controls are where it
// has none.
uint64_t vmx_capability(uint32_t msr);
// Another VMCS for the vCPU, with the hypervisor's host state alone.
void vmx_vmcs_create(struct vcpu *v, struct vmx_vmcs *vmcs);
// Sets such a VMCS up again as it was created, in the same page, as after a
// power-on, which may leave nothing of it in memory.
void vmx_vmcs_reset(struct vcpu *v, struct vmx_vmcs *vmcs);
// A shadow VMCS (SDM 325462-093 Vol. 3C, 27.10), cleared: its address.
uint64_t vmx_shadow_vmcs_create(void);
// Accesses to a VMCS other than the vCPU's, which is current again after.
void vmx_other_vmcs(struct vcpu *v, uintptr_t pa);
uint64_t vmx_other_read(uint32_t field);
void vmx_other_write(uint32_t field, uint64_t value);
void vmx_own_vmcs(struct vcpu *v);
// Makes another VMCS the vCPU's current one, the current one going into it.
void vmx_vmcs_swap(struct vcpu *v, struct vmx_vmcs *other);
// As vmx_vmcs_swap(), for a power-on, which sets the vCPU's VMCS up anew:
// neither VMCS is written, nor made current, and neither cache is kept, as
// neither's state may be in memory after a sleep.
void vmx_vmcs_swap_lost(struct vcpu *v, struct vmx_vmcs *other);

// Fields by width, type, and index (SDM 325462-093 Vol. 3C, Table 27-22);
// those ReBIOS uses all have an index below 32.
#define VMX_CACHE_SLOTS 512
#define VMX_FIELD_TYPE_HOST 3

// What the VMCS holds, as far as known, and what is still to be written to it:
// under nested virtualisation every VMREAD and VMWRITE traps, so each field is
// read at most once an exit, and the writes wait for the entry. The guest
// state and the exit information are known from the exit on; the controls stay
// known.
struct vmx_vmcs_cache {
    uint64_t values[VMX_CACHE_SLOTS];
    uint64_t valid[VMX_CACHE_SLOTS / 64];
    uint64_t dirty[VMX_CACHE_SLOTS / 64];
    // Which words of dirty have bits set.
    uint8_t dirty_words;
};

// The cache that keeps a field, or NULL: the host state is the hypervisor's
// own, written once, and by the entry stub. Inline, as every exit reads and
// writes a dozen or so fields, most named by constants, which this then
// compares at build time.
static inline struct vmx_vmcs_cache *vmx_cache_for(uint32_t field) {
    struct vcpu *v = this_cpu()->vcpu;
    if (v == NULL || (field >> 10 & 3) == VMX_FIELD_TYPE_HOST || (field & 1) != 0
     || (field >> 1 & 0x1ff) >= 32) {
        return NULL;
    }
    return v->vmcs_cache;
}

// A field's slot in the cache, by its width, type, and index.
static inline size_t vmx_cache_slot(uint32_t field) {
    return (field >> 13 & 3) << 7 | (field >> 10 & 3) << 5 | (field >> 1 & 31);
}

// A field the cache keeps but does not hold: read from the VMCS into its slot.
uint64_t vmx_read_fill(struct vmx_vmcs_cache *c, size_t slot, uint32_t field);
// A field the cache does not keep, read from or written to the VMCS at once.
uint64_t vmx_read_vmcs(uint32_t field);
void vmx_write_vmcs(uint32_t field, uint64_t value);

static inline uint64_t vmx_read(uint32_t field) {
    struct vmx_vmcs_cache *c = vmx_cache_for(field);
    if (c == NULL) {
        return vmx_read_vmcs(field);
    }
    size_t slot = vmx_cache_slot(field);
    if ((c->valid[slot / 64] & (uint64_t)1 << (slot % 64)) == 0) {
        return vmx_read_fill(c, slot, field);
    }
    return c->values[slot];
}

static inline void vmx_write(uint32_t field, uint64_t value) {
    struct vmx_vmcs_cache *c = vmx_cache_for(field);
    if (c == NULL) {
        vmx_write_vmcs(field, value);
        return;
    }
    // VMWRITE ignores what does not fit the field.
    switch (field >> 13 & 3) {
        case 0: {
            value &= 0xffff;
            break;
        }
        case 2: {
            value &= 0xffffffff;
            break;
        }
        default: {
            break;
        }
    }
    size_t slot = vmx_cache_slot(field);
    uint64_t bit = (uint64_t)1 << (slot % 64);
    if ((c->valid[slot / 64] & bit) != 0 && c->values[slot] == value) {
        return;
    }
    c->values[slot] = value;
    c->valid[slot / 64] |= bit;
    c->dirty[slot / 64] |= bit;
    c->dirty_words |= (uint8_t)(1 << slot / 64);
}

bool vmx_ept_huge_pages(void);
bool vmx_ept_dirty_flags(void);
bool vmx_monitor_trap_supported(void);
void vmx_get_seg(size_t reg, struct vcpu_segment *seg);
void vmx_set_seg(size_t reg, const struct vcpu_segment *seg);
// A load in real or virtual-8086 mode: the selector and its sixteenfold base.
void vmx_set_seg_real(size_t reg, uint16_t selector);
// One field of vmx_get_seg()'s, read alone.
uint16_t vmx_seg_selector(size_t reg);
uint64_t vmx_seg_base(size_t reg);
uint32_t vmx_seg_limit(size_t reg);
uint32_t vmx_seg_attrib(size_t reg);
uint64_t vmx_cr0_mask(void);
uint64_t vmx_cr4_mask(void);
uint64_t vmx_cr0_real(uint64_t guest_cr0);
uint64_t vmx_cr4_real(uint64_t guest_cr4);

// The EPT the vCPU's current VMCS takes: the hypervisor's, or the shadow of
// the guest's EPT that runs its guest's guest.
void vmx_load_gpt_root(struct vcpu *v);
// The I/O bitmaps of the current VMCS: those every vCPU shares, or those that
// lend a port (virt_io_lend()).
void vmx_set_io_bitmaps(bool lent);
// INVEPT of every EPTP, and INVVPID of the type, or of all VPIDs but 0 where
// the processor lacks that type.
void vmx_invept_all(void);
void vmx_invvpid(unsigned int type, uint16_t vpid, uintptr_t address);
// Whether the hypervisor tags the guest's translations with VPIDs.
bool vmx_vpid_usable(void);
// Whether the guest gets Intel PT: its output through EPT, its tracing stopped
// at exits and resumed at entries.
bool vmx_pt_passthrough(void);
bool vmx_mpx_passthrough(void);
// Whether the guest's performance counters count only while it runs: exits
// clear IA32_PERF_GLOBAL_CTRL and entries load the guest's, which exits save
// where vmx_perf_global_saved().
bool vmx_perf_global_switched(void);
bool vmx_perf_global_saved(void);
// Whether the guest's CET state is in its VMCS, which entries load and exits
// save, where the guest has CET.
bool vmx_cet_switched(void);
// Whether VMCS02 can load the guest's guests' FRED state at entries and save
// it at exits, where the guest has FRED.
bool vmx_fred_switched(void);
// Likewise IA32_PKRS, which every exit saves, where the guest has PKS.
bool vmx_pkrs_switched(void);
// Whether the guest has architectural LBRs: exits clear IA32_LBR_CTL, saving
// the guest's, which entries load, so that the hypervisor's branches stay out
// of its records.
bool vmx_lbr_switched(void);
// Likewise UINV, which every exit saves, where the guest has user interrupts.
bool vmx_uinv_switched(void);
// Likewise IA32_SPEC_CTRL, which every exit saves.
bool vmx_spec_ctrl_switched(void);
// The secondary VM-exit controls the processor allows.
uint64_t vmx_exit2_capability(void);
// An access the processor made for the guest outside of any instruction that
// reached gpa, where the guest has no RAM.
void vmx_async_access(uintptr_t gpa);
// Loads the guest's CR3 as a MOV to CR3 would, for what the hypervisor carries
// out for the guest: the PDPTEs of PAE paging, and the guest's translations.
// Where checked, false, loading nothing, for PDPTEs the move refuses.
bool vmx_load_guest_cr3(uint64_t cr3, bool checked);
// PAE paging's PDPTEs from what the guest's CR3 points to, as VM entries load
// them without EPT.
void vmx_load_guest_pdptes(void);
// What a task switch does besides loading the new task: CR0.TS, DR7's local
// enables, and, for an NMI delivered through a task gate, blocking NMIs.
void vmx_task_switched(struct vcpu *v, bool nmi);
// Has #MF exit while the guest's CR0.NE is clear, for ferr.c: after any change
// of the guest's CR0.
void vmx_catch_mf(struct vcpu *v);
// Ends the guest where the processor cannot go on, as a triple fault does.
noreturn void vmx_shutdown(const char *why);

#endif
