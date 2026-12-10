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
#include <virt/svm.h>
#include <hw/power.h>
#include <lib/heap.h>
#include <lib/log.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/cpu.h>
#include <sys/errata.h>
#include <sys/fixup.h>
#include <sys/mm.h>
#include <sys/x86.h>
#include <virt/cpuid.h>
#include <virt/event.h>
#include <virt/exit.h>
#include <virt/ferr.h>
#include <virt/gpt.h>
#include <virt/insn.h>
#include <virt/mmio.h>
#include <virt/msr.h>
#include <virt/mwait.h>
#include <virt/nsvm.h>
#include <virt/profile.h>
#include <virt/rtc.h>
#include <virt/run.h>
#include <virt/vcpu.h>
#include <virt/vga.h>
#include <virt/vgabios.h>
#include <virt/virt.h>
#include <virt/vlapic.h>

#define CPUID_80000001_ECX_OSVW ((uint32_t)1 << 9)
#define CPUID_80000008_EBX_INVLPGB ((uint32_t)1 << 3)
#define MSR_MCG_STATUS 0x17a
#define MCG_STATUS_MCIP ((uint64_t)1 << 2)
#define MSR_MC0_STATUS 0x401
#define MSR_MC0_ADDR 0x402
#define MCI_STATUS_OVER ((uint64_t)1 << 62)
#define MCI_STATUS_VAL ((uint64_t)1 << 63)
#define MCI_STATUS_ADDRV ((uint64_t)1 << 58)
#define MSR_OSVW_ID_LENGTH 0xc0010140
#define MSR_OSVW_STATUS 0xc0010141
#define OSVW_ERRATUM_383 3
#define ERRATUM_383_SIGNATURE ((uint64_t)0xb600000000010015)

#define CPUID_80000021_EAX_ERAPS ((uint32_t)1 << 24)

#define CLEAN_I ((uint32_t)1 << 0)
#define CLEAN_IOPM ((uint32_t)1 << 1)
#define CLEAN_ASID ((uint32_t)1 << 2)
#define CLEAN_NP ((uint32_t)1 << 4)
#define CLEAN_CRX ((uint32_t)1 << 5)
#define CLEAN_DRX ((uint32_t)1 << 6)
#define CLEAN_DT ((uint32_t)1 << 7)
#define CLEAN_SEG ((uint32_t)1 << 8)
#define CLEAN_LBR ((uint32_t)1 << 10)
#define CLEAN_AVIC ((uint32_t)1 << 11)

#define VMCB_AT(field) offsetof(struct vmcb, field)

// The state each VMCB clean bit covers (APM 24593 rev. 3.45, 15.15.3), as
// ranges of the VMCB, each group clean where the hypervisor left all of it as
// the last exit did. The TPR and CR2 groups, which entries often change, are
// always reloaded, as Linux 7.3.8's KVM does, and so is the CET group.
static const struct {
    uint16_t offset;
    uint16_t size;
    uint32_t bit;
} clean_ranges[] = {
    { VMCB_AT(control.intercept_cr), 0x18, CLEAN_I },
    { VMCB_AT(control.pause_filter_threshold), 4, CLEAN_I },
    { VMCB_AT(control.tsc_offset), 8, CLEAN_I },
    { VMCB_AT(control.iopm_base_pa), 16, CLEAN_IOPM },
    { VMCB_AT(control.guest_asid), 4, CLEAN_ASID },
    { VMCB_AT(control.np_enable), 8, CLEAN_NP },
    { VMCB_AT(control.n_cr3), 8, CLEAN_NP },
    { VMCB_AT(save.g_pat), 8, CLEAN_NP },
    { VMCB_AT(save.efer), 8, CLEAN_CRX },
    { VMCB_AT(save.cr4), 24, CLEAN_CRX },
    { VMCB_AT(save.dr7), 16, CLEAN_DRX },
    { VMCB_AT(save.gdtr), 16, CLEAN_DT },
    { VMCB_AT(save.idtr), 16, CLEAN_DT },
    { VMCB_AT(save.es), 64, CLEAN_SEG },
    { VMCB_AT(save.cpl), 1, CLEAN_SEG },
    { VMCB_AT(save.dbgctl), 40, CLEAN_LBR },
    { VMCB_AT(control.avic_apic_bar), 8, CLEAN_AVIC },
    { VMCB_AT(control.avic_backing_page), 8, CLEAN_AVIC },
    { VMCB_AT(control.avic_logical_table), 16, CLEAN_AVIC }
};

#define CLEAN_TRACKED \
    (CLEAN_I | CLEAN_IOPM | CLEAN_ASID | CLEAN_NP | CLEAN_CRX | CLEAN_DRX | CLEAN_DT | CLEAN_SEG \
   | CLEAN_LBR | CLEAN_AVIC)

// The ranges as the words of the VMCB they take, each with the bytes of it
// that one group's range takes and the group's bit, which every exit compares
// and copies.
#define CLEAN_WORDS_MAX 64

static struct {
    uint16_t word;
    uint32_t bit;
    uint64_t bytes;
} clean_words[CLEAN_WORDS_MAX];
static size_t clean_word_count;

static void clean_words_init(void) {
    for (size_t i = 0; i < ARRAY_COUNT(clean_ranges); i++) {
        size_t end = (size_t)clean_ranges[i].offset + clean_ranges[i].size;
        for (size_t at = clean_ranges[i].offset; at < end; at++) {
            size_t n = clean_word_count;
            if (n == 0 || clean_words[n - 1].word != at / 8
             || clean_words[n - 1].bit != clean_ranges[i].bit) {
                if (n == CLEAN_WORDS_MAX) {
                    panic("The VMCB's clean ranges take over %d words\n", CLEAN_WORDS_MAX);
                }
                clean_words[n].word = (uint16_t)(at / 8);
                clean_words[n].bit = clean_ranges[i].bit;
                clean_words[n].bytes = 0;
                clean_word_count = ++n;
            }
            clean_words[n - 1].bytes |= (uint64_t)0xff << (at % 8 * 8);
        }
    }
}

// Erratum 383 (Revision Guide for AMD Family 10h Processors 41322 rev. 3.92):
// page size changes under nested paging can leave duplicate TLB entries, which
// machine-check. The guide has hypervisors set MSRC001_1022 bit 47 and catch
// the machine check, whose signature means the guest's state is lost. OSVW
// says whether a processor has it; family 12h does too.
static bool erratum_383_present(void) {
    if ((cpuid(0x80000001, 0).ecx & CPUID_80000001_ECX_OSVW) != 0) {
        size_t length;
        uint64_t status;
        if (rdmsr_safe(MSR_OSVW_ID_LENGTH, &length) && length > OSVW_ERRATUM_383
         && rdmsr_safe(MSR_OSVW_STATUS, &status)) {
            return ((status >> OSVW_ERRATUM_383) & 1) != 0;
        }
    }
    struct x86_cpu_signature s = x86_cpu_signature();
    uint32_t model_stepping = s.model << 4 | s.stepping;
    return (s.family == 0x10 && model_stepping >= 0x21)
        || (s.family == 0x12 && model_stepping <= 0x10);
}

// What the banks hold of a machine check, for the log.
static void log_machine_check(void) {
    uint64_t banks = rdmsr(MSR_IA32_MCG_CAP) & 0xff;
    for (size_t i = 0; i < banks; i++) {
        uint64_t status = rdmsr(MSR_MC0_STATUS + 4 * (uint32_t)i);
        if ((status & MCI_STATUS_VAL) == 0) {
            continue;
        }
        uint64_t address = (status & MCI_STATUS_ADDRV) != 0
                         ? rdmsr(MSR_MC0_ADDR + 4 * (uint32_t)i)
                         : 0;
        printf(
            "Machine check in bank %zu: status %#llx, address %#llx\n",
            i, (unsigned long long)status, (unsigned long long)address
        );
    }
}

static void svm_machine_check(struct vcpu *v) {
    uint64_t status;
    if (rdmsr_safe(MSR_MC0_STATUS, &status)
     && (status & ~MCI_STATUS_OVER) == ERRATUM_383_SIGNATURE) {
        uint64_t banks = rdmsr(MSR_IA32_MCG_CAP) & 0xff;
        for (size_t i = 0; i < banks; i++) {
            wrmsr(MSR_MC0_STATUS + 4 * (uint32_t)i, 0);
        }
        wrmsr(MSR_MCG_STATUS, rdmsr(MSR_MCG_STATUS) & ~MCG_STATUS_MCIP);
        printf("AMD erratum 383: a TLB multimatch machine check lost the guest's state\n");
        power_reset(false);
    }
    // A guest without CR4.MCE shuts down instead, which the processor left to
    // the hypervisor (APM 24593 rev. 3.46, 15.12.18), after the log has the
    // banks.
    if ((v->vmcb->save.cr4 & CR4_MCE) == 0) {
        printf("Machine check in a guest without CR4.MCE\n");
        log_machine_check();
        if (!nsvm_shutdown(v)) {
            svm_shutdown(v, "Guest shutdown");
        }
        return;
    }
    // As the guest would have taken it without the intercept.
    vcpu_inject_exception(v, VECTOR_MC, false, 0);
}

void svm_enter(uintptr_t vmcb_pa, struct vcpu_gprs *gprs);

const char *svm_unusable(bool *in_setup) {
    *in_setup = true;
    if (cpuid(0x80000000, 0).eax < 0x8000000a
     || (cpuid(0x80000001, 0).ecx & ((uint32_t)1 << 2)) == 0) {
        return "the processor shows no SVM";
    }
    if ((rdmsr(MSR_VM_CR) & VM_CR_SVMDIS) != 0) {
        return "SVM is disabled by the firmware";
    }
    *in_setup = false;
    if ((cpuid(0x8000000a, 0).edx & SVM_FEATURE_NP) == 0) {
        return "SVM lacks nested paging";
    }
    return NULL;
}

static void caps_read(struct svm_caps *c) {
    uint32_t features = cpuid(0x8000000a, 0).edx;
    c->lbr_virtualisation = (features & SVM_FEATURE_LBRV) != 0;
    c->nrips = (features & SVM_FEATURE_NRIPS) != 0;
    c->flush_by_asid = (features & SVM_FEATURE_FLUSH_BY_ASID) != 0;
    c->vmcb_clean_bits = (features & SVM_FEATURE_VMCB_CLEAN) != 0;
    c->tlbictl = (features & SVM_FEATURE_TLBICTL) != 0;
    c->idle_hlt = (features & SVM_FEATURE_IDLE_HLT) != 0;
    struct cpuid_regs sizes = cpuid(0x80000008, 0);
    c->invlpgb = (sizes.ebx & CPUID_80000008_EBX_INVLPGB) != 0;
    c->invlpgb_count_max = sizes.edx & 0xffff;
    c->decode_assists = (features & SVM_FEATURE_DECODE_ASSISTS) != 0;
    c->vgif = (features & SVM_FEATURE_VGIF) != 0;
    c->vmcb_addr_check = (features & SVM_FEATURE_VMCB_ADDR_CHECK) != 0;
    c->svml = (features & SVM_FEATURE_SVML) != 0;
    c->vnmi = c->vgif && (features & SVM_FEATURE_VNMI) != 0;
    // AVIC serves only from Zen 4 on, with x2AVIC, as Linux 7.3.8's KVM has it
    // by default (arch/x86/kvm/svm/avic.c, avic_want_avic_enabled(), with
    // arch/x86/kernel/cpu/amd.c's Zen 4 models): Windows hangs at its logo
    // with AVIC on a Zen 3+ processor without x2AVIC.
    struct x86_cpu_signature signature = x86_cpu_signature();
    unsigned int zen = errata_amd_zen();
    c->divider_clear = zen == 1;
    // Not on the Zen 4 models whose virtualised VMLOAD and VMSAVE may reset
    // the machine, as Linux 7.3.8 has it (arch/x86/kernel/cpu/amd.c,
    // init_amd_zen4()).
    bool vls_broken = signature.family == 0x19
                   && ((signature.model >= 0x18 && signature.model <= 0x1f)
                    || (signature.model >= 0x60 && signature.model <= 0x7f));
    c->vls = (features & SVM_FEATURE_VLS) != 0 && !vls_broken;
    c->avic = (features & SVM_FEATURE_AVIC) != 0 && (features & SVM_FEATURE_X2AVIC) != 0
           && (zen == 4 || signature.family >= 0x1a);
    c->x2avic = c->avic && (features & SVM_FEATURE_X2AVIC) != 0;
    c->avic_ext_lvt_reads = c->avic && (features & SVM_FEATURE_EXT_LVT_AVIC_ACCESS) != 0;
    c->eraps = cpuid(0x80000000, 0).eax >= 0x80000021
            && (cpuid(0x80000021, 0).eax & CPUID_80000021_EAX_ERAPS) != 0;
    c->v_spec_ctrl = (features & SVM_FEATURE_V_SPEC_CTRL) != 0;
}

const struct svm_caps svm_caps_none;

// The processor's own, read on it.
static void caps_take(void) {
    struct svm_caps *c = kmalloc(sizeof(struct svm_caps));
    *c = (struct svm_caps){ 0 };
    caps_read(c);
    this_cpu()->svm = c;
    if (c->vmcb_clean_bits && clean_word_count == 0) {
        clean_words_init();
    }
}

bool svm_supported(void) {
    bool in_setup;
    const char *unusable = svm_unusable(&in_setup);
    if (unusable != NULL) {
        printf("Not using SVM: %s\n", unusable);
        return false;
    }

    caps_take();
    return true;
}

void svm_flush_guest_tlb(struct vcpu *v) {
    const struct svm_caps *caps = svm_caps();
    v->vmcb->control.tlb_control = caps->flush_by_asid ? SVM_TLB_FLUSH_ASID : SVM_TLB_FLUSH_ALL;
    if (caps->eraps) {
        v->vmcb->control.rap_control |= SVM_RAP_CLEAR;
    }
}

bool svm_huge_pages(void) {
    return (cpuid(0x80000001, 0).edx & ((uint32_t)1 << 26)) != 0;
}

void svm_cpu_init(void) {
    // Each of the other processors, as the boot processor was, by its own.
    struct cpu *cpu = this_cpu();
    if (cpu->svm == NULL) {
        bool in_setup;
        const char *unusable = svm_unusable(&in_setup);
        if (unusable != NULL) {
            panic(
                "The processor with APIC ID %#x cannot run the guest: %s\n",
                cpu->apic_id, unusable
            );
        }
        caps_take();
    }
    struct svm_caps *own = cpu->svm;
    // The INVLPGBs that the hypervisor issues for the guest follow this
    // processor's TCE, cleared so that they drop every cached upper-level
    // entry, as those of a guest with its TCE clear do (APM 24593 rev. 3.46,
    // 3.1.7). NXE is for the no-execute bits of the shadows of the guest's
    // nested page tables (nsvm.c).
    uint64_t nxe = (cpuid(0x80000001, 0).edx & CPUID_80000001_EDX_NX) != 0 ? EFER_NXE : 0;
    wrmsr(MSR_EFER, (rdmsr(MSR_EFER) & ~(uint64_t)EFER_TCE) | EFER_SVME | nxe);
    if (cpu->virt_area == NULL) {
        cpu->virt_area = page_alloc(1);
    }
    wrmsr(MSR_VM_HSAVE_PA, (uint64_t)(uintptr_t)cpu->virt_area);
    // INITs become #SX, which the guest's intercept or the host's handler
    // takes, rather than resetting the processor under the hypervisor.
    uint64_t vm_cr = rdmsr(MSR_VM_CR);
    own->firmware_vm_cr = vm_cr;
    if (!wrmsr_safe(MSR_VM_CR, vm_cr | VM_CR_R_INIT)) {
        printf("Cannot redirect INIT on this processor\n");
    }
    own->erratum_383 = erratum_383_present();
    uint64_t dc_cfg;
    if (own->erratum_383
     && (!rdmsr_safe(MSR_DC_CFG, &dc_cfg)
      || !wrmsr_safe(MSR_DC_CFG, dc_cfg | DC_CFG_ERRATUM_383))) {
        printf("Cannot work around AMD erratum 383 on this processor\n");
    } else if (own->erratum_383 && cpu->bsp) {
        printf("Working around AMD erratum 383\n");
    }
}

void svm_vcpu_init(struct vcpu *v) {
    v->vmcb = page_alloc(1);
    v->vmcb_pa = (uintptr_t)v->vmcb;
    svm_vcpu_power_on(v);
}

void svm_vcpu_power_on(struct vcpu *v) {
    memset(v->vmcb, 0, PAGE_SIZE);
    // Nothing of the VMCB is clean on its first VMRUN (APM 24593 rev. 3.45,
    // 15.15.3).
    if (v->vmcb_seen != NULL) {
        page_free(v->vmcb_seen, 1);
        v->vmcb_seen = NULL;
    }
    struct vmcb_control *c = &v->vmcb->control;
    // For the CR4 bits of features the guest does not get (cpuid.c).
    c->intercept_cr = SVM_INTERCEPT_CR4_WRITE;
    // INVLPGA too, which the processor would carry out for the guest whatever
    // its own EFER.SVME (nsvm.c), and CR0 writes that would clear NE
    // (svm_set_cr0()).
    c->intercept_misc1 = SVM_INTERCEPT_INTR | SVM_INTERCEPT_NMI | SVM_INTERCEPT_CR0_SEL_WRITE
                       | SVM_INTERCEPT_CPUID | SVM_INTERCEPT_INVD | SVM_INTERCEPT_INVLPGA
                       | SVM_INTERCEPT_IOIO | SVM_INTERCEPT_MSR | SVM_INTERCEPT_SHUTDOWN
                       | (svm_caps()->idle_hlt ? 0 : SVM_INTERCEPT_HLT);
    // Physical interrupts exit whatever the guest's IF, and CR8 is the virtual
    // local APIC's TPR.
    c->vintr = SVM_VINTR_MASKING;
    if (svm_caps()->vgif) {
        c->vintr |= SVM_VINTR_GIF_ENABLE | SVM_VINTR_GIF;
    }
    if (svm_caps()->vnmi) {
        c->vintr |= SVM_VINTR_NMI_ENABLE;
    }
    // MONITOR and MWAIT are carried out in the hypervisor (mwait.c), and so is
    // XSETBV, for XCR0 to take only the state components the guest gets, as
    // VMX has it exit unconditionally.
    c->intercept_misc2 = SVM_INTERCEPT_VMRUN | SVM_INTERCEPT_VMMCALL | SVM_INTERCEPT_VMLOAD
                       | SVM_INTERCEPT_VMSAVE | SVM_INTERCEPT_STGI | SVM_INTERCEPT_CLGI
                       | SVM_INTERCEPT_SKINIT | SVM_INTERCEPT_MONITOR | SVM_INTERCEPT_MWAIT
                       | SVM_INTERCEPT_XSETBV;
    c->intercept_misc3 = (svm_caps()->invlpgb ? SVM_INTERCEPT_INVLPGB : 0)
                       | (svm_caps()->idle_hlt ? SVM_INTERCEPT_IDLE_HLT : 0);
    // INITs raise #SX here, and the SVM instructions #GP while the guest's own
    // EFER.SVME is clear (nsvm.c).
    c->intercept_exceptions = (uint32_t)1 << VECTOR_GP | (uint32_t)1 << 30;
    if (svm_caps()->erratum_383) {
        c->intercept_exceptions |= (uint32_t)1 << VECTOR_MC;
    }
    c->iopm_base_pa = virt_io_bitmap();
    c->msrpm_base_pa = virt_msr_bitmap();
    c->guest_asid = 1;
    // Flush everything on the first VMRUN, then nothing.
    c->tlb_control = 1;
    if (svm_caps()->eraps) {
        c->rap_control = SVM_RAP_ALLOW_LARGER | SVM_RAP_CLEAR;
    }
    c->np_enable = SVM_NP_ENABLE | (svm_caps()->tlbictl ? SVM_NP_INVLPGB : 0);
    c->n_cr3 = gpt_root();
    // The guest's DebugCtl and last branch records, from the save area's
    // power-on zeros, are its own (APM 24593 rev. 3.45, 15.23.1).
    if (svm_caps()->lbr_virtualisation) {
        c->virt_ext |= SVM_VIRT_EXT_LBR;
    }
    // While the guest's EFER.SVME is set, its VMLOAD and VMSAVE run on the
    // processor (nsvm.c).
    if (svm_caps()->vls) {
        c->virt_ext |= SVM_VIRT_EXT_VLS;
    }
    // The guest's FRED MSRs, from the save area's zeros, are switched with the
    // VMCB, all but FRED_RSP0, which the host leaves alone (AMD 69191 rev.
    // 1.10).
    if (vcpu_fred()) {
        c->virt_ext |= SVM_VIRT_EXT_FRED;
    }

    struct vmcb_save *s = &v->vmcb->save;
    // The PAT's power-on value.
    s->g_pat = (uint64_t)0x0007040600070406;
    s->dr7 = 0x400;
    s->dr6 = 0xffff0ff0;
    // VMRUN requires SVME in the guest's EFER, which the guest is never shown.
    s->efer = EFER_SVME;
}

static void svm_dump_guest(struct vcpu *v) {
    struct vmcb_save *s = &v->vmcb->save;
    printf(
        "Guest RIP %#llx RSP %#llx RFLAGS %#llx CPL %u\n",
        (unsigned long long)s->rip, (unsigned long long)s->rsp, (unsigned long long)s->rflags,
        s->cpl
    );
    printf(
        "Guest CR0 %#llx CR3 %#llx CR4 %#llx EFER %#llx\n",
        (unsigned long long)s->cr0, (unsigned long long)s->cr3, (unsigned long long)s->cr4,
        (unsigned long long)s->efer
    );
    printf(
        "Guest CS sel %#x base %#llx limit %#x attrib %#x\n",
        s->cs.selector, (unsigned long long)s->cs.base, s->cs.limit, s->cs.attrib
    );
}

static void svm_handle_io(struct vcpu *v) {
    uint64_t info = v->vmcb->control.exitinfo1;
    bool in = (info & 1) != 0;
    bool string = ((info >> 2) & 1) != 0;
    size_t size = (info >> 4) & 7;
    uint16_t port = info >> 16;

    // SZ8, SZ16, and SZ32 are one-hot.
    switch (size) {
        case 2:
        case 4: {
            break;
        }
        default: {
            size = 1;
            break;
        }
    }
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
        if (size == 4) {
            v->gprs.rax = value;
        } else {
            uint64_t mask = ((uint64_t)1 << (size * 8)) - 1;
            v->gprs.rax = (v->gprs.rax & ~mask) | (value & mask);
        }
    }
    // Reported whether or not next RIP saving is supported.
    v->vmcb->save.rip = v->vmcb->control.exitinfo2;
    v->vmcb->control.interrupt_shadow = 0;
    v->vmcb->save.rflags &= ~(uint64_t)RFLAGS_RF;
    vcpu_step_boundary(v);
    if (vga_port_emulated(port, size) || vgabios_port(port, size)) {
        run_begin(v);
    }
}

// MOV to CR4, intercepted for the bits of features the guest does not get: the
// processor faults on what else the move refuses itself, before the intercept
// (APM 24593 rev. 3.45, Table 15-7). Decode assists give the source register
// (15.8.1), else the instruction does: 0F 22 /r, its ModRM.rm.
static void svm_handle_cr4_write(struct vcpu *v) {
    struct vmcb_control *c = &v->vmcb->control;
    bool assisted = svm_caps()->decode_assists && (c->exitinfo1 >> 63) != 0;
    // Without next RIP saving, its length comes from the instruction too.
    struct insn insn = { 0 };
    if (!assisted || !svm_caps()->nrips) {
        if (!insn_decode(v, &insn) || insn.opcode != (INSN_OPCODE_0F | 0x22)) {
            // One the hypervisor cannot read runs again.
            printf(
                "Cannot decode the CR4 write at %#llx\n",
                (unsigned long long)v->vmcb->save.rip
            );
            return;
        }
    }
    unsigned int reg = assisted ? c->exitinfo1 & 15 : (insn.modrm & 7) | (insn.rex & 1) << 3;
    uint64_t value = reg == 4 ? vcpu_rsp(v) : ((uint64_t *)&v->gprs)[reg];
    struct vcpu_segment cs;
    vcpu_get_seg(v, VCPU_SEG_CS, &cs);
    // Outside 64-bit mode the move takes the register's low 32 bits.
    if ((v->vmcb->save.efer & EFER_LMA) == 0 || (cs.attrib & VCPU_SEG_L) == 0) {
        value = (uint32_t)value;
    }
    if ((value & ~cpuid_cr4_allowed()) != 0) {
        vcpu_inject_exception(v, 13, true, 0);
        return;
    }
    // The guest's translations go, as the move would have dropped them.
    if (value != v->vmcb->save.cr4) {
        v->vmcb->save.cr4 = value;
        svm_flush_guest_tlb(v);
    }
    if (svm_caps()->nrips) {
        vcpu_skip_instruction(v);
    } else {
        vcpu_advance(v, insn.length);
    }
}

// Whether the guest's code is 64-bit.
static bool code64(struct vcpu *v) {
    struct vcpu_segment cs;
    vcpu_get_seg(v, VCPU_SEG_CS, &cs);
    return (v->vmcb->save.efer & EFER_LMA) != 0 && (cs.attrib & VCPU_SEG_L) != 0;
}

uint64_t svm_guest_cr0(struct vcpu *v) {
    if (nsvm_in_l2(v)) {
        return v->vmcb->save.cr0;
    }
    return (v->vmcb->save.cr0 & ~(uint64_t)CR0_NE) | (v->cr0_shadow & CR0_NE);
}

// The guest's #MF exits where ferr.c reports it as FERR#: while its NE is
// clear, and with it set where its HWCR's AllowFerrOnNe is.
static void mf_intercept(struct vcpu *v, struct vmcb *vmcb) {
    uint32_t mf = (uint32_t)1 << VECTOR_MF;
    if ((v->cr0_shadow & CR0_NE) == 0 || msr_ferr_on_ne(v)) {
        vmcb->control.intercept_exceptions |= mf;
    } else {
        vmcb->control.intercept_exceptions &= ~mf;
    }
}

// While the guest's NE is clear, its reads of CR0 exit, which show it so, and
// its writes, any of which may set it without changing the processor's CR0
// (APM 24593 rev. 3.46, Table 15-7).
void svm_set_cr0(struct vcpu *v, uint64_t value) {
    struct vmcb_control *c = &v->vmcb->control;
    uint32_t cr0 = SVM_INTERCEPT_CR0_READ | SVM_INTERCEPT_CR0_WRITE;
    v->cr0_shadow = value;
    v->vmcb->save.cr0 = value | CR0_NE;
    if ((value & CR0_NE) == 0) {
        c->intercept_cr |= cr0;
    } else {
        c->intercept_cr &= ~cr0;
    }
    mf_intercept(v, v->vmcb);
}

void svm_ferr_changed(struct vcpu *v) {
    mf_intercept(v, nsvm_vmcb01(v));
}

void svm_set_io_bitmaps(struct vcpu *v, bool lent) {
    v->vmcb->control.iopm_base_pa = lent ? virt_io_bitmap_lent() : virt_io_bitmap();
}

static void skip(struct vcpu *v, const struct insn *insn) {
    if (svm_caps()->nrips) {
        vcpu_skip_instruction(v);
    } else {
        vcpu_advance(v, insn->length);
    }
}

// MOV from CR0 and SMSW, which exit while the guest's NE is clear. Decode
// assists name MOV's destination (APM 24593 rev. 3.46, 15.8.1); SMSW, 0F 01
// /4, needs its ModRM, and stores 16 bits to memory, or as many as its
// register has (APM 24594 rev. 3.39, SMSW).
static void svm_handle_cr0_read(struct vcpu *v) {
    struct vmcb_control *c = &v->vmcb->control;
    bool assisted = svm_caps()->decode_assists && (c->exitinfo1 >> 63) != 0;
    struct insn insn = { 0 };
    bool decoded = (assisted && svm_caps()->nrips) || insn_decode(v, &insn);
    bool mov = assisted || insn.opcode == (INSN_OPCODE_0F | 0x20);
    bool smsw = !assisted && insn.opcode == (INSN_OPCODE_0F | 0x01);
    if (!decoded || (!mov && !smsw)) {
        // One the hypervisor cannot read runs again.
        printf("Cannot decode the CR0 read at %#llx\n", (unsigned long long)v->vmcb->save.rip);
        return;
    }
    uint64_t cr0 = svm_guest_cr0(v);
    unsigned int reg = assisted ? c->exitinfo1 & 15 : (insn.modrm & 7) | (insn.rex & 1) << 3;
    if (mov) {
        // Outside 64-bit mode the move writes the register's low 32 bits.
        vcpu_set_gpr(v, reg, code64(v) ? cr0 : (uint32_t)cr0);
    } else if ((insn.modrm & 0xc0) == 0xc0) {
        uint64_t value;
        switch (insn.operand_size) {
            case 8: {
                value = cr0;
                break;
            }
            case 4: {
                value = (uint32_t)cr0;
                break;
            }
            default: {
                value = (vcpu_gpr(v, reg) & ~(uint64_t)0xffff) | (uint16_t)cr0;
                break;
            }
        }
        vcpu_set_gpr(v, reg, value);
    } else {
        uint16_t msw = (uint16_t)cr0;
        uint64_t linear;
        if (!insn_mem_linear(v, &insn, &linear)
         || !mmio_write_linear(v, linear, &msw, sizeof(uint16_t))) {
            return;
        }
    }
    skip(v, &insn);
}

// MOV to CR0 and LMSW that change bits other than TS and MP, NE among them,
// and any CR0 write while the guest's NE is clear, CLTS too: the processor
// faults on what the write refuses itself before the intercept (APM 24593 rev.
// 3.46, Table 15-7), and turning paging on or off with EFER.LME set turns long
// mode on or off (14.6.1). Decode assists name MOV's source (15.8.1); LMSW, 0F
// 01 /6, loads its operand's bits 3:0, PE only to set it, and CLTS, 0F 06,
// clears TS (APM 24594 rev. 3.39, LMSW and CLTS).
static void svm_handle_cr0_write(struct vcpu *v) {
    struct vmcb_control *c = &v->vmcb->control;
    bool assisted = svm_caps()->decode_assists && (c->exitinfo1 >> 63) != 0;
    struct insn insn = { 0 };
    bool decoded = (assisted && svm_caps()->nrips) || insn_decode(v, &insn);
    bool mov = assisted || insn.opcode == (INSN_OPCODE_0F | 0x22);
    bool lmsw = !assisted && insn.opcode == (INSN_OPCODE_0F | 0x01);
    bool clts = !assisted && insn.opcode == (INSN_OPCODE_0F | 0x06);
    if (!decoded || (!mov && !lmsw && !clts)) {
        printf("Cannot decode the CR0 write at %#llx\n", (unsigned long long)v->vmcb->save.rip);
        return;
    }
    uint64_t old = svm_guest_cr0(v);
    unsigned int reg = assisted ? c->exitinfo1 & 15 : (insn.modrm & 7) | (insn.rex & 1) << 3;
    uint64_t value;
    if (mov) {
        value = vcpu_gpr(v, reg);
        if (!code64(v)) {
            value = (uint32_t)value;
        }
    } else if (clts) {
        value = old & ~(uint64_t)CR0_TS;
    } else {
        uint16_t source;
        uint64_t linear;
        if ((insn.modrm & 0xc0) == 0xc0) {
            source = (uint16_t)vcpu_gpr(v, reg);
        } else if (!insn_mem_linear(v, &insn, &linear)
                || !mmio_read_linear(v, linear, &source, sizeof(uint16_t))) {
            return;
        }
        value = (old & ~(uint64_t)(CR0_MP | CR0_EM | CR0_TS)) | (source & 0xf);
    }
    value = vcpu_cr0_written(value);
    struct vmcb_save *s = &v->vmcb->save;
    svm_set_cr0(v, value);
    if ((s->efer & EFER_LME) != 0 && ((old ^ value) & CR0_PG) != 0) {
        s->efer = (value & CR0_PG) != 0 ? s->efer | EFER_LMA : s->efer & ~(uint64_t)EFER_LMA;
    }
    // The guest's translations go, as the move would have dropped them.
    if (((old ^ value) & (CR0_PE | CR0_PG | CR0_WP | CR0_CD | CR0_NW)) != 0) {
        svm_flush_guest_tlb(v);
    }
    skip(v, &insn);
}

// The single-step trap ends a step, and so does a fault, which goes on to the
// guest.
static void svm_step_exception(struct vcpu *v, unsigned int vector) {
    struct vmcb_control *c = &v->vmcb->control;
    // The guest's breakpoints its instruction hit, beside the step's own trap.
    if (vector == 1) {
        v->db_pending |= v->vmcb->save.dr6 & 0xf;
    }
    vcpu_step_done(v);
    if (vector == 1) {
        return;
    }
    bool has_error = vector == 8 || (vector >= 10 && vector <= 14) || vector == 17 || vector == 21;
    if (vector == 14) {
        vcpu_inject_page_fault(v, c->exitinfo2, (uint32_t)c->exitinfo1);
    } else {
        vcpu_inject_exception(v, (uint8_t)vector, has_error, (uint32_t)c->exitinfo1);
    }
}

// The machine resets, as a PC's chipset makes it.
noreturn void svm_shutdown(struct vcpu *v, const char *why) {
    bool shown = log_take_screen();
    printf("%s\n", why);
    svm_dump_guest(v);
    virt_reset(shown);
}

// INVLPGB's attributes in rAX: those it compares, and bits 11:5, which fault:
// nested translations where the guest is not shown them, the IOMMU's, which it
// cannot enable (EnhancedTlbi), and reserved ones. Of ECX, it defines only the
// count and, in bit 31, the stride (APM 24594 rev. 3.39, INVLPGB).
#define INVLPGB_PCID ((uint64_t)1 << 1)
#define INVLPGB_ASID ((uint64_t)1 << 2)
#define INVLPGB_NESTED ((uint64_t)1 << 5)
#define INVLPGB_FAULTING ((uint64_t)0xfe0)
#define INVLPGB_ECX ((uint32_t)0x8000ffff)

// The guest's INVLPGB faults as the guest's own EFER and CR4 say rather than
// as the processor sees them, with the SVME that VMRUN needs, and in its guest
// as its VMCB has it. It goes on to the processor with the ASID it is for
// (nsvm.c) but no PCID, which the host's CR4 does not enable, so it drops that
// ASID's translations of every PCID, as INVLPGB may.
static void exit_invlpgb(struct vcpu *v) {
    struct vmcb_save *s = &v->vmcb->save;
    if ((s->cr0 & CR0_PE) == 0 || (s->rflags & RFLAGS_VM) != 0 || !nsvm_tlbi_enabled(v)) {
        vcpu_inject_exception(v, 6, false, 0);
        return;
    }
    // One the hypervisor cannot read or finds changed, as where another
    // processor just remapped or rewrote it, runs again.
    struct insn insn;
    if (!insn_decode(v, &insn) || insn.opcode != (INSN_OPCODE_0F | 0x01) || insn.modrm != 0xfe) {
        printf("Cannot decode the INVLPGB at %#llx\n", (unsigned long long)s->rip);
        return;
    }
    uint64_t rax = v->gprs.rax;
    uint32_t ecx = (uint32_t)v->gprs.rcx & INVLPGB_ECX;
    uint32_t edx = (uint32_t)v->gprs.rdx;
    bool pse_paging = (s->cr0 & CR0_PG) != 0 && (s->cr4 & (CR4_PAE | CR4_PSE)) == CR4_PSE;
    if (s->cpl != 0) {
        vcpu_inject_exception(v, 13, true, 0);
        return;
    }
    uint64_t faulting = INVLPGB_FAULTING & ~(nsvm_invlpgb_nested() ? INVLPGB_NESTED : 0);
    if ((rax & faulting) != 0 || edx >> 28 != 0
     || ((edx >> 16) != 0 && (s->cr4 & CR4_PCIDE) == 0) || (edx & 0xffff) >= nsvm_invlpgb_asids(v)
     || (ecx & 0xffff) > svm_caps()->invlpgb_count_max || pse_paging) {
        if (!nsvm_invlpgb_illegal(v)) {
            vcpu_inject_exception(v, 13, true, 0);
        }
        return;
    }
    if (insn.address_size < 8) {
        rax &= insn.address_size == 4 ? 0xffffffff : 0xffff;
    }
    uint32_t asid;
    bool one = nsvm_invlpgb_asid(v, (rax & INVLPGB_ASID) != 0, edx & 0xffff, &asid);
    rax = (rax & ~(INVLPGB_PCID | INVLPGB_ASID)) | (one ? INVLPGB_ASID : 0);
    bool done = false;
    asm volatile (
        "1: invlpgb\n\t"
        "movb $1, %[done]\n\t"
        "2:\n\t"
        FIXUP_ENTRY("1b", "2b")
        : [done] "+r"(done)
        : [rax] "a"(rax), [ecx] "c"(ecx), [asid] "d"(asid)
        : "memory"
    );
    // A processor whose CPUID claims INVLPGB without having it, as Linux 7.3.8
    // finds of some of Zen 2's (arch/x86/kernel/cpu/amd.c, init_amd_zen2()),
    // has the guest's raise #UD, as on bare metal.
    if (!done) {
        vcpu_inject_exception(v, 6, false, 0);
        return;
    }
    if ((rax & INVLPGB_NESTED) != 0) {
        nsvm_invlpgb_nested_flush(v);
    }
    vcpu_advance(v, insn.length);
}

// Whether a #GP that interrupts the delivery of an exception makes a double
// fault: after a contributory exception or a page fault (APM 24593 rev. 3.46,
// 8.2.9 and Table 8-2).
static bool gp_double_faults(uint8_t first) {
    return first == 0 || (first >= 10 && first <= 14) || first == 21 || first == 29 || first == 30;
}

// Without the guest VMCB address check, VMRUN, VMLOAD, and VMSAVE raise #GP
// ahead of their intercepts at addresses the processor reserves, as Linux
// 7.3.8's KVM finds (svm.c, gp_interception()): such a #GP of a guest with
// EFER.SVME set, at CPL 0 with a page-aligned rAX, becomes the instruction's
// exit, whose emulation refuses the address where the #GP was the guest's.
static void svm_gp_erratum(struct vcpu *v) {
    struct vmcb_control *c = &v->vmcb->control;
    if (svm_caps()->vmcb_addr_check || c->exitcode != SVM_EXIT_EXCEPTION_BASE + VECTOR_GP
     || (c->exitintinfo & SVM_EVENT_VALID) != 0 || c->exitinfo1 != 0
     || !nsvm_svme(v) || v->vmcb->save.cpl != 0) {
        return;
    }
    struct insn insn;
    if (!insn_decode(v, &insn) || insn.opcode != (INSN_OPCODE_0F | 0x01)) {
        return;
    }
    uint64_t rax = v->gprs.rax;
    if (insn.address_size < 8) {
        rax &= insn.address_size == 4 ? 0xffffffff : 0xffff;
    }
    uint64_t code;
    switch (insn.modrm) {
        case 0xd8: {
            code = SVM_EXIT_VMRUN;
            break;
        }
        case 0xda: {
            code = SVM_EXIT_VMLOAD;
            break;
        }
        case 0xdb: {
            code = SVM_EXIT_VMSAVE;
            break;
        }
        default: {
            return;
        }
    }
    if ((rax & 0xfff) != 0) {
        return;
    }
    c->exitcode = code;
    c->exitinfo1 = 0;
    c->exitinfo2 = 0;
    c->nrip = v->vmcb->save.rip + insn.length;
}

// A #GP of a guest whose own EFER.SVME is clear: an SVM instruction's is #UD
// (APM 24594 rev. 3.39, VMRUN, VMLOAD, VMSAVE, STGI, CLGI, SKINIT, INVLPGA),
// but STGI's and SKINIT's where the processor has SVM-Lock, which the
// processor, finding EFER.SVME set as VMRUN needs it (APM 24593 rev. 3.46,
// 15.5.1), has as #GP outside CPL 0, before their intercepts (Table 15-7).
// Others are the guest's, or its hypervisor's where that intercepts them, but
// one that interrupts the delivery of an exception, which makes a double
// fault, or after one a shutdown (8.2.9).
static void exit_general_protection(struct vcpu *v) {
    struct vmcb_control *c = &v->vmcb->control;
    uint64_t event = c->exitintinfo;
    uint32_t error = (uint32_t)c->exitinfo1;
    if ((event & SVM_EVENT_VALID) == 0 && error == 0 && !nsvm_svme(v)) {
        // One the hypervisor cannot read, as where another processor just
        // remapped it, runs again.
        struct insn insn;
        if (!insn_decode(v, &insn)) {
            return;
        }
        bool lockable = svm_caps()->svml && (insn.modrm == 0xdc || insn.modrm == 0xde);
        if (insn.opcode == (INSN_OPCODE_0F | 0x01) && (insn.modrm & 0xf8) == 0xd8 && !lockable) {
            vcpu_inject_exception(v, VECTOR_UD, false, 0);
            return;
        }
    }
    uint8_t vector = VECTOR_GP;
    if ((event & SVM_EVENT_VALID) != 0 && (event & SVM_EVENT_TYPE_MASK) == SVM_EVENT_TYPE_EXCEPTION
     && !nsvm_intercepts_exception(v, VECTOR_GP)) {
        uint8_t first = (uint8_t)(event & SVM_EVENT_VECTOR_MASK);
        if (first == VECTOR_DF) {
            if (!nsvm_shutdown(v)) {
                svm_shutdown(v, "Guest shutdown");
            }
            return;
        }
        if (gp_double_faults(first)) {
            vector = VECTOR_DF;
            error = 0;
        }
    }
    vcpu_inject_exception(v, vector, true, error);
    // It takes the place of the event, but in an exit to the guest's
    // hypervisor, which carries that.
    if (v->injecting) {
        v->redeliver = 0;
    }
}

static void svm_handle_exit(struct vcpu *v) {
    struct vmcb_control *c = &v->vmcb->control;
    atomic_store_explicit(&v->last_exit, (uint32_t)c->exitcode, memory_order_relaxed);
    profile_exit(v, (uint32_t)c->exitcode);
    nsvm_sync_gif(v);
    // A step ends at its trap or at a fault of its instruction, not at an INIT
    // that SVM redirected, which waits for the step to end.
    uint64_t step_vector = c->exitcode - SVM_EXIT_EXCEPTION_BASE;
    bool step_exception = c->exitcode >= SVM_EXIT_EXCEPTION_BASE && step_vector < 32;
    if (v->stepping && step_exception && step_vector != VECTOR_SX) {
        svm_step_exception(v, (unsigned int)step_vector);
        return;
    }
    svm_gp_erratum(v);
    if (nsvm_l2_exit(v)) {
        return;
    }

    switch (c->exitcode) {
        case SVM_EXIT_INTR: {
            // Held while the host runs with GIF clear; the host's handlers
            // take them.
            atomic_store_explicit(&v->cpu->taking_interrupts, true, memory_order_relaxed);
            asm volatile (
                "stgi\n\t"
                "sti\n\t"
                "nop\n\t"
                "cli\n\t"
                "clgi"
                :
                :
                : "memory"
            );
            atomic_store_explicit(&v->cpu->taking_interrupts, false, memory_order_relaxed);
            break;
        }
        case SVM_EXIT_VINTR: {
            break;
        }
        case SVM_EXIT_NMI: {
            // Held while the host runs with GIF clear; the host's handler
            // takes it.
            asm volatile (
                "stgi\n\t"
                "nop\n\t"
                "clgi"
                :
                :
                : "memory"
            );
            break;
        }
        case SVM_EXIT_CPUID: {
            exit_cpuid(v);
            break;
        }
        case SVM_EXIT_XSETBV: {
            exit_xsetbv(v);
            break;
        }
        case SVM_EXIT_CR0_READ: {
            svm_handle_cr0_read(v);
            break;
        }
        case SVM_EXIT_CR0_WRITE:
        case SVM_EXIT_CR0_SEL_WRITE: {
            svm_handle_cr0_write(v);
            break;
        }
        case SVM_EXIT_CR4_WRITE: {
            svm_handle_cr4_write(v);
            break;
        }
        case SVM_EXIT_HLT:
        case SVM_EXIT_IDLE_HLT: {
            vcpu_halt(v);
            break;
        }
        case SVM_EXIT_MONITOR: {
            mwait_monitor(v);
            break;
        }
        case SVM_EXIT_MWAIT: {
            mwait_wait(v);
            break;
        }
        case SVM_EXIT_EXCEPTION_BASE + VECTOR_GP: {
            exit_general_protection(v);
            break;
        }
        case SVM_EXIT_EXCEPTION_BASE + VECTOR_MC: {
            svm_machine_check(v);
            break;
        }
        case SVM_EXIT_EXCEPTION_BASE + VECTOR_MF: {
            if (ferr_catches(v)) {
                ferr_fault(v);
            } else {
                vcpu_inject_exception(v, VECTOR_MF, false, 0);
            }
            break;
        }
        // An INIT, which the guest's global interrupt flag and its guest's
        // intercept decide on from the next entry.
        case SVM_EXIT_EXCEPTION_BASE + 30: {
            atomic_store_explicit(&v->cpu->init_pending, true, memory_order_release);
            break;
        }
        case SVM_EXIT_VMMCALL: {
            exit_vmcall(v);
            break;
        }
        case SVM_EXIT_IOIO: {
            svm_handle_io(v);
            break;
        }
        case SVM_EXIT_MSR: {
            if (c->exitinfo1 == 0) {
                exit_rdmsr(v);
            } else {
                exit_wrmsr(v);
            }
            break;
        }
        case SVM_EXIT_INVLPGB: {
            exit_invlpgb(v);
            break;
        }
        case SVM_EXIT_TLBSYNC: {
            nsvm_tlbsync(v);
            break;
        }
        case SVM_EXIT_INVD: {
            // Throwing away the host's dirty cache lines is not an option.
            wbinvd();
            vcpu_skip_instruction(v);
            break;
        }
        case SVM_EXIT_SHUTDOWN: {
            svm_shutdown(v, "Guest shutdown");
        }
        case SVM_EXIT_VMRUN:
        case SVM_EXIT_VMLOAD:
        case SVM_EXIT_VMSAVE:
        case SVM_EXIT_STGI:
        case SVM_EXIT_CLGI:
        case SVM_EXIT_SKINIT:
        case SVM_EXIT_INVLPGA: {
            nsvm_instruction(v, c->exitcode);
            break;
        }
        case SVM_EXIT_NPF: {
            // The hypervisor delivers an event whose delivery reached emulated
            // memory itself where it can.
            if (event_cut_short(v)) {
                if (!event_deliver_real_mode(v)) {
                    event_undeliverable(v, c->exitinfo2);
                }
                break;
            }
            // Only where they could all be fetched, or the instruction may be
            // longer.
            if (svm_caps()->decode_assists && (c->insn_len & 0xf) == sizeof(v->fetched)) {
                memcpy(v->fetched, c->insn_bytes, sizeof(v->fetched));
                v->fetched_count = sizeof(v->fetched);
                v->fetched_rip = v->vmcb->save.rip;
            }
            if ((c->exitinfo1 & NPF_ID) != 0) {
                mmio_fetch(v, c->exitinfo2);
            } else {
                mmio_fault(v, c->exitinfo2);
            }
            break;
        }
        case SVM_EXIT_AVIC_INCOMPLETE_IPI: {
            vlapic_avic_ipi_exit(v, c->exitinfo1, c->exitinfo2);
            break;
        }
        case SVM_EXIT_AVIC_NOACCEL: {
            vlapic_avic_access_exit(v, c->exitinfo1);
            break;
        }
        case SVM_EXIT_INVALID: {
            svm_shutdown(v, "The guest's state cannot be entered");
        }
        default: {
            // An exception the hypervisor did not ask for is the guest's after
            // all; other intercepts, of instructions, #UD.
            uint64_t code = c->exitcode;
            if (code >= SVM_EXIT_EXCEPTION_BASE && code < SVM_EXIT_EXCEPTION_BASE + 32) {
                unsigned int vector = (unsigned int)(code - SVM_EXIT_EXCEPTION_BASE);
                if (vector == 14) {
                    vcpu_inject_page_fault(v, c->exitinfo2, (uint32_t)c->exitinfo1);
                } else {
                    bool has_error = vector == 8 || (vector >= 10 && vector <= 14) || vector == 17
                                  || vector == 21;
                    vcpu_inject_exception_data(
                        v, (uint8_t)vector, has_error, (uint32_t)c->exitinfo1,
                        vector == 1 ? c->exitinfo2 : 0
                    );
                }
                break;
            }
            static _Atomic(unsigned int) reported;
            if (atomic_fetch_add_explicit(&reported, 1, memory_order_relaxed) < 8) {
                printf(
                    "Unexpected #VMEXIT, code %#llx, info %#llx %#llx: #UD for the guest\n",
                    (unsigned long long)code, (unsigned long long)c->exitinfo1,
                    (unsigned long long)c->exitinfo2
                );
            }
            vcpu_inject_exception(v, 6, false, 0);
            break;
        }
    }
}

// The groups the hypervisor did not change since the last exit, which the
// processor may then keep from it; none before the first.
static void clean_before_entry(struct vcpu *v) {
    struct vmcb_control *c = &v->vmcb->control;
    if (v->vmcb_seen == NULL) {
        c->vmcb_clean = 0;
        return;
    }
    const uint64_t *now = (const uint64_t *)v->vmcb;
    const uint64_t *seen = (const uint64_t *)v->vmcb_seen;
    uint32_t changed = 0;
    for (size_t i = 0; i < clean_word_count; i++) {
        size_t w = clean_words[i].word;
        if (((now[w] ^ seen[w]) & clean_words[i].bytes) != 0) {
            changed |= clean_words[i].bit;
        }
    }
    c->vmcb_clean = CLEAN_TRACKED & ~changed;
}

static void clean_after_exit(struct vcpu *v) {
    if (!svm_caps()->vmcb_clean_bits) {
        return;
    }
    if (v->vmcb_seen == NULL) {
        v->vmcb_seen = page_alloc(1);
    }
    const uint64_t *now = (const uint64_t *)v->vmcb;
    uint64_t *seen = (uint64_t *)v->vmcb_seen;
    for (size_t i = 0; i < clean_word_count; i++) {
        size_t w = clean_words[i].word;
        seen[w] = now[w];
    }
}

void svm_run(struct vcpu *v) {
    const struct svm_caps *caps = svm_caps();
    for (;;) {
        vcpu_before_entry(v);
        v->vmcb->save.rax = v->gprs.rax;
        v->vmcb->control.tsc_offset = nsvm_tsc_offset(v);
        nsvm_load_tsc_ratio(v);
        clean_before_entry(v);
        // Before the processor looks at the guest's interrupt requests.
        atomic_store_explicit(&v->in_guest, true, memory_order_seq_cst);
        if (caps->divider_clear) {
            asm volatile (
                "divl %[divisor]"
                :
                : [low] "a"(0), [high] "d"(0), [divisor] "r"(1)
                : "cc"
            );
        }
        svm_enter(v->vmcb_pa, &v->gprs);
        atomic_store_explicit(&v->in_guest, false, memory_order_release);
        rtc_after_exit(v);
        cpu_guest_exited();
        clean_after_exit(v);
        v->fetched_count = 0;
        v->gprs.rax = v->vmcb->save.rax;
        v->vmcb->control.tlb_control = 0;
        v->vmcb->control.rap_control &= (uint8_t)~SVM_RAP_CLEAR;
        // What it cut short comes back in EXITINTINFO.
        v->vmcb->control.eventinj = 0;
        vlapic_after_exit(v);
        event_exit(v);
        svm_handle_exit(v);
    }
}
