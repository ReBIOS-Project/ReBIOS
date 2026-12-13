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
#include <virt/pci_quirks.h>
#include <hw/pci_cfg.h>
#include <hw/pci_enum.h>
#include <hw/pci_regs.h>
#include <lib/heap.h>
#include <lib/log.h>
#include <lib/spinlock.h>
#include <lib/util.h>
#include <sys/mm.h>
#include <sys/x86.h>
#include <virt/gpt.h>
#include <virt/io.h>
#include <virt/mmio.h>
#include <virt/pci_virt.h>
#include <virt/vcpu.h>
#include <virt/vga.h>

// NVIDIA's GPUs copy their configuration space into BAR 0: its first 256 bytes
// at 1800h on the NV04 family, all of it at 88000h from the NV40 family on and
// at 92000h from Hopper on (Linux 7.3.8's nouveau,
// drivers/gpu/drm/nouveau/nvkm/subdev/pci/nv04.c, nv40.c, and gh100.c), and
// that of their audio function, 1, at 8A000h from GT215 on (envytools f102b82,
// rnndb/bus/pci.xml). The copies take writes, to the BARs too
// (NV_PCFG_XVE_REGISTER_WR_MAP in NVIDIA's open-gpu-kernel-modules). BAR 0 is
// also behind the address and data registers at 8 and Ch of the I/O BAR 5,
// while the registers at 0 and 4 have their bit 0 set, and behind the VGA
// ports: CR38h's bit 0 turns 3D0h to 3D3h on, and its bits 3-1 give which
// register those are, the offset in BAR 0, the data there, or the data in
// parts (envytools f102b82, docs/hw/display/nv3/pcrtc.rst and
// docs/hw/bus/prma.rst).
#define NVIDIA_COPY_NV04 0x1800
#define NVIDIA_COPY_NV40 0x88000
#define NVIDIA_COPY_AUDIO 0x8a000
#define NVIDIA_COPY_HOPPER 0x92000
#define NVIDIA_VGA_PORT 0x3d0
#define NVIDIA_VGA_MODE 0x38
#define NVIDIA_VGA_OFFSET 3
#define NVIDIA_VGA_DATA_WHOLE 5
#define NVIDIA_VGA_DATA_PARTS 7
#define NVIDIA_WINDOW_BAR 5
#define NVIDIA_WINDOW_MASTER 0x0
#define NVIDIA_WINDOW_ENABLE 0x4
#define NVIDIA_WINDOW_ADDRESS 0x8
#define NVIDIA_WINDOW_DATA 0xc
#define NVIDIA_WINDOW_PORTS 16

// AMD's GPUs copy theirs among their registers: at F00h, read-only, where the
// I/O BAR is BAR 1, on the Rage 128 and the first Radeons (RAGE 128 PRO
// Register Reference Guide, RRG-G04500-C rev. 1.01, COMMAND and MEM_BASE); at
// 5000h, and that of function 1 at 5400h, on the X1600 and the X1900 (M56
// Register Reference Guide, RRG-216M56-03oOEM, MEM_BASE_LO and
// F1_REG_BASE_LO); and at 4000h from the HD 2000 on, of the function that
// MM_CFGREGS_CNTL selects, with writes only while its MM_WR_TO_CFG_EN is set
// (Linux 7.3.8's radeon, drivers/gpu/drm/radeon/r600.c, and amdgpu,
// drivers/gpu/drm/amd/include/asic_reg/bif/bif_5_0_sh_mask.h). From Vega on
// they are in the space that PCIE_INDEX and PCIE_DATA, and PCIE_INDEX2 and
// PCIE_DATA2, reach, and take writes: each function's 1000h after the last
// one's from 10140000h on, at 10100000h that of the bridge above them, and
// from 10160000h on those of function 0's VFs, up to 16 (amdgpu's
// drivers/gpu/drm/amd/amdgpu/nbio_v7_4.c and
// drivers/gpu/drm/amd/include/asic_reg/nbio/nbio_4_3_0_offset.h).
#define ATI_COPY_F00 0xf00
#define ATI_COPY_4000 0x4000
#define ATI_COPY_5000 0x5000
#define ATI_COPY_5000_SIZE 0x400
#define ATI_COPY_5400 0x5400
#define ATI_COPY_PCIE 0x10140000
#define ATI_COPY_PCIE_STEP 0x1000
#define ATI_COPY_PCIE_BRIDGE 0x10100000
#define ATI_COPY_PCIE_VF 0x10160000
#define ATI_COPY_PCIE_VFS 16
#define ATI_MM_CFGREGS_CNTL 0x544c
#define ATI_MM_CFG_FUNC_SEL ((uint32_t)0x7)
#define ATI_MM_WR_TO_CFG_EN ((uint32_t)0x8)

// Their registers are in BAR 5 or BAR 2, all of them also behind MM_INDEX and
// MM_DATA, and the first 256 bytes are the I/O BAR's ports too.
#define ATI_MM_INDEX 0x0
#define ATI_MM_DATA 0x4
#define ATI_PCIE_INDEX 0x30
#define ATI_PCIE_DATA 0x34
#define ATI_PCIE_INDEX2 0x38
#define ATI_PCIE_DATA2 0x3c
#define ATI_IO_BAR_OLD 1
#define ATI_IO_BAR 4
#define ATI_REGISTERS_BAR_OLD 2
#define ATI_REGISTERS_BAR 5

// Some of their registers give a BAR's address, read-only, or one in the BAR,
// as a second aperture is in its second half: these up to the X1900
// (RRG-G04500-C rev. 1.01, CONFIG_APER_0_BASE, CONFIG_APER_1_BASE, and
// CONFIG_REG_1_BASE), and CONFIG_F0_BASE from the HD 2000 on (M76 Register
// Reference Guide, 42590 rev. 1.01o).
#define ATI_CONFIG_APER_0_BASE 0x100
#define ATI_CONFIG_APER_1_BASE 0x104
#define ATI_CONFIG_REG_1_BASE 0x10c
#define ATI_CONFIG_F0_BASE 0x542c

// The Mach64, which CONFIG_CHIP_ID at E0h of the I/O BAR tells by giving the
// device ID, has no such copy: its video BIOS takes BAR 0's address from
// CONFIG_CNTL at DCh, whose bits 13-4 are the address's bits 31-22, read-only
// on PCI (mach64 Register Reference Guide, ATI-264VT and 3D RAGE, RRG-G02700,
// CONFIG_CNTL and CONFIG_CHIP_ID). From the CT on, it is in register block 0
// too, at 400h of BAR 2 where there is one, else 400h below the end of BAR 0's
// 8 MiB aperture, the size on PCI, and at BFC00h while CONFIG_CNTL's
// CFG_MEM_VGA_AP_EN is set; on the GX and CX, it is not (RRG-G02700, 2-1 and
// CONFIG_CNTL, and mach64 Register Reference Guide, RRG-S00700-05, 3-1).
// X.Org's driver reads it there (xf86-video-mach64's atiprobe.c).
#define MACH64_CONFIG 0xdc
#define MACH64_REGISTERS_BAR 2
#define MACH64_BLOCK_0 0x400
#define MACH64_APERTURE 0x800000
#define MACH64_BLOCK_SIZE 0x400
#define MACH64_VGA_APERTURE ((uint32_t)0x4)
#define MACH64_VGA_BLOCK_0 0xbfc00
#define MACH64_CHIP_ID 0xe0
#define MACH64_LOCATION ((uint32_t)0x3ff0)
#define MACH64_LOCATION_SHIFT 18

// S3's GPUs hold the linear address window's BAR in CR59h, bits 31-24, and
// CR5Ah, bits 23-16, too: what is written to one of the registers is written
// to the other. Their registers are in a memory BAR as well, a copy of their
// configuration space first, then the VGA's at their ports (ViRGE Integrated
// 3D Accelerator, DB019-B, Linear Address Window Position Registers, Base
// Address 0, and Table 15-1): 16 MiB into BAR 0, or from the Savage4 on, at
// its start (Linux 7.3.8's drivers/video/fbdev/savage/savagefb.h).
#define S3_LINEAR_HIGH 0x59
#define S3_LINEAR_LOW 0x5a
// CR53's MMIO SELECT of 10b or 11b puts the ViRGE's registers from 8000h on at
// A8000h, or at B8000h with its MMIO WIN set (DB019-B, 15.1.1 and Extended
// Memory Control 1 Register (CR53)), but the Trio64V+'s only from 8100h on
// (Trio64V+ Integrated Graphics/Video Accelerator, DB018-A, 15.3.1).
#define S3_MEMORY_CONTROL 0x53
#define S3_MMIO_SELECT ((uint8_t)0x18)
#define S3_MMIO_OLD ((uint8_t)0x10)
#define S3_MMIO_WINDOW ((uint8_t)0x20)
#define S3_OLD_MMIO 0xa8000
#define S3_OLD_MMIO_HIGH 0xb8000
#define S3_OLD_MMIO_REGISTERS 0x8000
#define S3_COPY 0x1008000
#define S3_COPY_SAVAGE4 0x8000
#define S3_COPY_SIZE 0x44

// The ViRGE's registers are 32 MiB further on too, for big-endian processors,
// their bytes swapped as CR54's bits 1-0 say: none, within each word, all of a
// dword's, or by the byte enables, a dword's all and a word's within it
// (DB019-B, 15.1.2 and Extended Memory Control 2 Register (CR54)).
#define S3_BIG_ENDIAN 0x2000000
#define S3_BYTE_SWAP 0x54
#define S3_SWAP_WORDS 1
#define S3_SWAP_DWORDS 2
#define S3_SWAP_ENABLES 3

// Intel's GPUs copy BAR 0's address, read-only, to 9124h of its registers from
// Gen7 on (IVB PRM Vol. 1 Part 6, 1.1.17, and TGL PRM Vol. 2c Part 2,
// GTTMMADR_LSB).
#define INTEL_GTTMMADR 0x9124

// The RTL8168's ERI registers in its BAR 2, through which Windows' driver
// writes the MSI-X table: the data at ERIDR, then the address at ERIAR with
// ERIAR_MSIX as its type and ERIAR_FLAG to write, which reads back flipped
// once done. The address is a dword's (ERIAR_ADDR_BYTE_ALIGN in Linux 7.3.8's
// drivers/net/ethernet/realtek/r8169_main.c): one that is not reaches no
// entry, its write dropped and its read 0.
#define RTL8168_DEVICE_ID 0x8168
#define RTL8168_BAR 2
#define RTL8168_ERIDR 0x70
#define RTL8168_ERIAR 0x74
#define RTL8168_ERIAR_FLAG ((uint32_t)0x80000000)
#define RTL8168_ERIAR_TYPE ((uint32_t)0x7fff0000)
#define RTL8168_ERIAR_MSIX ((uint32_t)0x00010000)
#define RTL8168_ERIAR_OFFSET ((uint32_t)0x00000fff)

// The VGA's CRTC index ports, each with its data port after it.
#define CRTC_INDEX_MONO 0x3b4
#define CRTC_INDEX 0x3d4

// Which of a card's address spaces something is in: its registers, or what
// AMD's PCIE_INDEX and PCIE_DATA reach.
#define SPACE_REGISTERS 0
#define SPACE_PCIE 1

// Whether a card has a copy where others of its vendor do.
#define COPY_UNKNOWN 0
#define COPY_ABSENT 1
#define COPY_PRESENT 2

// A copy of f's configuration space on a card, or of its VF vf - 1 where vf is
// not 0.
struct copy {
    int space;
    uint32_t start;
    uint32_t size;
    const struct pci_enum_function *f;
    size_t vf;
    bool writable;
    // MM_CFGREGS_CNTL gives its function, and whether it takes writes.
    bool selected;
    _Atomic(int) state;
};

// A register that gives an address in a memory BAR, or the upper half of one.
struct held {
    uint32_t at;
    unsigned int bar;
    bool high;
};

// An address register, what the guest last wrote there, and its data register.
struct window {
    int space;
    uint32_t address_at;
    uint32_t data_at;
    uint32_t address;
};

#define CARD_WINDOWS 3

struct card {
    struct card *next;
    const struct pci_enum_function *f;
    // The BAR that its registers are in, and where that is: 0 for nowhere.
    unsigned int bar;
    uintptr_t registers;
    struct copy *copies;
    size_t copy_count;
    size_t copy_capacity;
    struct window windows[CARD_WINDOWS];
    size_t window_count;
    const struct held *held;
    size_t held_count;
    // Carries out an access to the VGA ports while they are the card's: false
    // for ports that tell nothing of its configuration space. NULL for none.
    bool (*vga)(struct card *card, uint16_t port, size_t size, bool in, uint32_t *value);
    uint8_t crtc_index;
    // The page of the legacy VGA window that its registers take while the
    // window reaches it, 0 for none, and what an access there does.
    uint64_t window;
    // Whether a copy of its configuration space shows there, as COPY_*.
    _Atomic(int) window_copy;
    uint64_t (*window_access)(
        struct card *card,
        uint64_t offset,
        size_t size,
        bool write,
        uint64_t value
    );
    // NVIDIA's CR38h and offset in BAR 0 of the VGA ports, and registers of
    // the I/O BAR 5.
    uint8_t vga_mode;
    uint32_t vga_offset;
    uint32_t window_master;
    uint32_t window_enable;
    uint32_t window_address;
};

// Trapped pages of a card's registers, from the one at start on.
struct pages {
    struct card *card;
    uint32_t start;
};

// Where an access to a card's registers leads, directly or through a window.
struct place {
    int space;
    uint32_t at;
    const struct window *window;
};

struct rtl8168 {
    struct pci_cfg_addr addr;
    uintptr_t host;
    bool msix;
    uint32_t address;
    uint32_t data;
};

static struct card *cards;

static struct spinlock window_lock;
// The page of the legacy VGA window that exits, rather than reaching the
// host's 1:1, for the card the window reaches, and where no VGA is emulated,
// its region: one more than its number, 0 for none yet.
static uint64_t window_page;
static struct card *window_card;
static int window_region;

static uint64_t window_read(struct vcpu *v, void *ctx, uint64_t offset, size_t size) {
    (void)v;
    (void)ctx;
    return pci_quirks_window(window_page + offset, size, false, 0);
}

static void window_write(struct vcpu *v, void *ctx, uint64_t offset, size_t size, uint64_t value) {
    (void)v;
    (void)ctx;
    pci_quirks_window(window_page + offset, size, true, value);
}

static const struct mmio_ops window_ops = { .read = window_read, .write = window_write };

// The page that the registers of the card the window reaches take exits, and
// no other: as the guest routes the window to another device, or as a card
// moves its registers. That has ReBIOS carry out the guest's accesses to the
// video memory there, an exception to its rule against reading video memory,
// as those registers give a BAR's address.
static void window_update(void) {
    spinlock_acquire(&window_lock);
    const struct pci_enum_function *f = pci_virt_vga_window();
    struct card *card = cards;
    while (card != NULL && (card->f != f || card->window_access == NULL || card->window == 0)) {
        card = card->next;
    }
    uint64_t page = card != NULL ? card->window : 0;
    uint64_t was = window_page;
    window_card = card;
    window_page = page;
    if (page != was && vga_emulated()) {
        vga_window_take(page);
    } else if (page != was) {
        if (window_region == 0) {
            window_region = mmio_register(0, 0, &window_ops, NULL) + 1;
        }
        if (was != 0) {
            gpt_map(was, was, PAGE_SIZE, GPT_RWX, MT_UC);
        }
        if (page != 0) {
            gpt_map(page, 0, PAGE_SIZE, 0, 0);
        }
        if (window_region > 0) {
            mmio_move(window_region - 1, page, page != 0 ? PAGE_SIZE : 0);
        }
        gpt_flush();
    }
    spinlock_release(&window_lock);
}

// The card's registers take the page of the legacy VGA window while the window
// reaches it, or none for 0.
static void window_take(struct card *card, uint64_t page) {
    if (card->window != page) {
        card->window = page;
        window_update();
    }
}

uint64_t pci_quirks_window(uint64_t address, size_t size, bool write, uint64_t value) {
    uint64_t page = page_down(address);
    struct card *card = window_card;
    if (card != NULL && page == window_page && card->f == pci_virt_vga_window()) {
        return card->window_access(card, address - page, size, write, value);
    }
    if (write) {
        mmio_write_host(address, size, value);
        return 0;
    }
    return mmio_read_host(address, size);
}

static uint32_t low_bits(size_t size) {
    return (uint32_t)(((uint64_t)1 << (8 * size)) - 1);
}

static bool is_memory(const struct pci_enum_bar *b) {
    return (b->kind == PCI_ENUM_BAR_MEM32 || b->kind == PCI_ENUM_BAR_MEM64) && b->base != 0;
}

// A memory BAR's address as the guest has it.
static uint64_t guest_bar(const struct pci_enum_function *f, unsigned int bar) {
    uint32_t reg = PCI_BASE_ADDRESS_0 + 4 * bar;
    uint64_t base = pci_virt_config_read(f->addr, reg, 4) & ~(uint32_t)0xf;
    if (f->bars[bar].kind == PCI_ENUM_BAR_MEM64) {
        base |= (uint64_t)pci_virt_config_read(f->addr, reg + 4, 4) << 32;
    }
    return base;
}

// A dword of the card's registers, through its I/O BAR at port, or through
// memory for 0.
static uint32_t card_in(const struct card *card, uint16_t port, uint32_t at) {
    return port != 0
         ? inl((uint16_t)(port + at))
         : (uint32_t)mmio_read_host(card->registers + at, 4);
}

static void card_out(const struct card *card, uint16_t port, uint32_t at, uint32_t value) {
    if (port != 0) {
        outl((uint16_t)(port + at), value);
    } else {
        mmio_write_host(card->registers + at, 4, value);
    }
}

// ReBIOS's own look at a dword of the card's, the way the guest's access came:
// through a window, which the guest keeps its other processors from meanwhile,
// and which gets back what the guest has there, or directly for NULL.
static uint32_t card_look(
    const struct card *card,
    uint16_t port,
    const struct window *w,
    uint32_t at
) {
    if (w == NULL) {
        return card_in(card, port, at);
    }
    uint32_t was = card_in(card, port, w->address_at);
    card_out(card, port, w->address_at, at);
    uint32_t value = card_in(card, port, w->data_at);
    card_out(card, port, w->address_at, was);
    return value;
}

// Whether the card has the copy, which starts with the vendor's ID: the device
// ID can be another than the function's, as a bridge between an NVIDIA GPU and
// an AGP bus gives its own there (envytools f102b82, docs/hw/bus/pci.rst). A
// card that does not answer yet is asked again.
static bool copy_there(
    const struct card *card,
    uint16_t port,
    const struct window *w,
    struct copy *c
) {
    int state = atomic_load_explicit(&c->state, memory_order_relaxed);
    if (state != COPY_UNKNOWN) {
        return state == COPY_PRESENT;
    }
    struct pci_cfg_addr of = c->f->addr;
    if (c->vf != 0) {
        // A VF's IDs read as all ones (Single Root I/O Virtualization and
        // Sharing Specification 1.1, 3.4.1.1 and 3.4.1.2), so its revision and
        // class tell it, once it is there.
        if (!pci_virt_vf(c->f->addr, c->vf - 1, &of)) {
            return false;
        }
        uint32_t class = card_look(card, port, w, c->start + PCI_CLASS_REVISION);
        state = class == pci_virt_config_read(of, PCI_CLASS_REVISION, 4)
              ? COPY_PRESENT
              : COPY_ABSENT;
    } else {
        uint32_t ids = card_look(card, port, w, c->start);
        if (ids == UINT32_MAX) {
            return false;
        }
        state = (ids & 0xffff) == c->f->vendor_id ? COPY_PRESENT : COPY_ABSENT;
    }
    atomic_store_explicit(&c->state, state, memory_order_relaxed);
    if (state == COPY_PRESENT) {
        printf(
            "PCI " PCI_CFG_ADDR_FMT ": the copy of " PCI_CFG_ADDR_FMT "'s configuration space at "
            "%#x of its registers is the guest's\n",
            PCI_CFG_ADDR_ARGS(card->f->addr), PCI_CFG_ADDR_ARGS(of), c->start
        );
    }
    return state == COPY_PRESENT;
}

static struct copy *copy_at(const struct card *card, const struct place *p, size_t size) {
    for (size_t i = 0; i < card->copy_count; i++) {
        struct copy *c = &card->copies[i];
        if (c->space == p->space && p->at >= c->start && p->at - c->start + size <= c->size) {
            return c;
        }
    }
    return NULL;
}

// The function whose configuration space the copy is of, and whether the copy
// takes writes: false where there is none, as a VF that is not enabled.
static bool copy_of(
    const struct card *card,
    uint16_t port,
    const struct window *w,
    const struct copy *c,
    struct pci_cfg_addr *addr,
    bool *writable
) {
    *addr = c->f->addr;
    *writable = c->writable;
    if (c->selected) {
        uint32_t control = card_look(card, port, w, ATI_MM_CFGREGS_CNTL);
        addr->function = (uint8_t)(control & ATI_MM_CFG_FUNC_SEL);
        *writable = (control & ATI_MM_WR_TO_CFG_EN) != 0;
    }
    return c->vf == 0 || pci_virt_vf(c->f->addr, c->vf - 1, addr);
}

static const struct held *held_at(const struct card *card, const struct place *p) {
    for (size_t i = 0; p->space == SPACE_REGISTERS && i < card->held_count; i++) {
        if (card->held[i].at == (p->at & ~(uint32_t)3)) {
            return &card->held[i];
        }
    }
    return NULL;
}

// Turns what the register gives into the guest's: false where it gives no
// address in the BAR, as other cards' register there.
static bool held_translate(const struct card *card, const struct held *h, uint32_t *value) {
    const struct pci_enum_bar *b = &card->f->bars[h->bar];
    if (!is_memory(b)) {
        return false;
    }
    if (h->high) {
        if (*value != (uint32_t)((uint64_t)b->base >> 32)) {
            return false;
        }
        *value = (uint32_t)(guest_bar(card->f, h->bar) >> 32);
        return true;
    }
    uint32_t into = *value - (uint32_t)b->base;
    if (into >= b->size) {
        return false;
    }
    *value = (uint32_t)guest_bar(card->f, h->bar) + into;
    return true;
}

// Where an access within a dword of the registers leads.
static struct place place_of(const struct card *card, uint32_t at, size_t size) {
    struct place p = { SPACE_REGISTERS, at, NULL };
    // MM_DATA can reach PCIE_DATA in turn.
    for (size_t step = 0; step < 2; step++) {
        for (size_t i = 0; i < card->window_count && p.space == SPACE_REGISTERS; i++) {
            const struct window *w = &card->windows[i];
            if (p.at >= w->data_at && p.at + size <= w->data_at + 4) {
                // The card ignores the address's bits 1-0, which a Rage 128
                // Pro's video BIOS sets.
                uint32_t address = w->address & ~(uint32_t)3;
                p = (struct place){ w->space, address + (p.at - w->data_at), w };
                break;
            }
        }
    }
    return p;
}

// What the guest reads within a dword of the registers, where the card gave
// value.
static uint32_t registers_read(
    const struct card *card,
    uint16_t port,
    uint32_t at,
    size_t size,
    uint32_t value
) {
    struct place p = place_of(card, at, size);
    struct copy *c = copy_at(card, &p, size);
    struct pci_cfg_addr addr;
    bool writable;
    if (c != NULL && copy_there(card, port, p.window, c)
     && copy_of(card, port, p.window, c, &addr, &writable)) {
        uint32_t offset = p.at - c->start;
        return pci_virt_config_kept(addr, offset, size)
             ? pci_virt_config_read(addr, offset, size)
             : value;
    }
    const struct held *h = held_at(card, &p);
    if (h != NULL) {
        uint32_t whole = size == 4 ? value : card_look(card, port, p.window, h->at);
        if (held_translate(card, h, &whole)) {
            return (whole >> (8 * (p.at & 3))) & low_bits(size);
        }
    }
    return value;
}

// False where the guest's write within a dword of the registers is the card's
// to take.
static bool registers_write(
    struct card *card,
    uint16_t port,
    uint32_t at,
    size_t size,
    uint32_t value
) {
    struct place p = place_of(card, at, size);
    for (size_t i = 0; i < card->window_count && p.space == SPACE_REGISTERS; i++) {
        struct window *w = &card->windows[i];
        if (p.at >= w->address_at && p.at + size <= w->address_at + 4) {
            unsigned int shift = 8 * (unsigned int)(p.at - w->address_at);
            uint32_t mask = low_bits(size) << shift;
            w->address = (w->address & ~mask) | ((value << shift) & mask);
            return false;
        }
    }
    struct copy *c = copy_at(card, &p, size);
    struct pci_cfg_addr addr;
    bool writable;
    if (c != NULL && copy_there(card, port, p.window, c)
     && copy_of(card, port, p.window, c, &addr, &writable)) {
        uint32_t offset = p.at - c->start;
        if (!pci_virt_config_kept(addr, offset, size)) {
            return false;
        }
        if (writable) {
            pci_virt_config_write(addr, offset, size, value);
        }
        return true;
    }
    const struct held *h = held_at(card, &p);
    uint32_t whole = h != NULL ? card_look(card, port, p.window, h->at) : 0;
    if (h == NULL || !held_translate(card, h, &whole)) {
        return false;
    }
    // A write there would move the card's address, where it takes one at all.
    static _Atomic(bool) logged;
    if (!atomic_exchange_explicit(&logged, true, memory_order_relaxed)) {
        printf(
            "PCI " PCI_CFG_ADDR_FMT ": a write to its register at %#x, which gives a BAR's "
            "address, is dropped\n",
            PCI_CFG_ADDR_ARGS(card->f->addr), h->at
        );
    }
    return true;
}

// The bytes of an access from done on that are within one dword.
static size_t dword_part(uint64_t at, size_t size, size_t done) {
    size_t part = 4 - (size_t)((at + done) & 3);
    return part < size - done ? part : size - done;
}

static uint64_t pages_read(struct vcpu *v, void *ctx, uint64_t offset, size_t size) {
    (void)v;
    const struct pages *p = ctx;
    uint32_t at = p->start + (uint32_t)offset;
    // The card is read whatever the guest gets, as it may count on that.
    uint64_t value = mmio_read_host(p->card->registers + at, size);
    uint64_t given = 0;
    for (size_t done = 0, part; done < size; done += part) {
        part = dword_part(at, size, done);
        uint32_t bytes = (uint32_t)(value >> (8 * done)) & low_bits(part);
        bytes = registers_read(p->card, 0, at + (uint32_t)done, part, bytes);
        given |= (uint64_t)bytes << (8 * done);
    }
    return given;
}

static void pages_write(struct vcpu *v, void *ctx, uint64_t offset, size_t size, uint64_t value) {
    (void)v;
    const struct pages *p = ctx;
    uint32_t at = p->start + (uint32_t)offset;
    uintptr_t host = p->card->registers + at;
    bool taken[] = { false, false };
    size_t parts = 0;
    for (size_t done = 0, part; done < size; done += part, parts++) {
        part = dword_part(at, size, done);
        uint32_t bytes = (uint32_t)(value >> (8 * done)) & low_bits(part);
        taken[parts] = registers_write(p->card, 0, at + (uint32_t)done, part, bytes);
    }
    // What is all the card's reaches it whole.
    if (!taken[0] && !taken[1]) {
        mmio_write_host(host, size, value);
        return;
    }
    for (size_t n = 0; n < parts; n++) {
        if (!taken[n]) {
            mmio_write_host(host + 4 * n, 4, (uint32_t)(value >> (32 * n)));
        }
    }
}

static const struct mmio_ops pages_ops = { .read = pages_read, .write = pages_write };

// The card's registers from start on, mapped for ReBIOS: false where its BAR
// has none there.
static bool registers_map(const struct card *card, uint32_t start, size_t size) {
    if (card->registers == 0 || (uint64_t)start + size > card->f->bars[card->bar].size) {
        return false;
    }
    uintptr_t first = page_down(card->registers + start);
    mm_map_device(first, page_up(card->registers + start + size) - first);
    return true;
}

static void pages_trap(
    struct card *card,
    uint32_t start,
    size_t size,
    const struct mmio_ops *ops
) {
    if (!registers_map(card, start, size)) {
        return;
    }
    struct pages *p = kmalloc(sizeof(struct pages));
    *p = (struct pages){ .card = card, .start = (uint32_t)page_down(start) };
    if (!pci_virt_trap(card->f->addr, card->bar, start, size, ops, p)) {
        printf(
            "PCI " PCI_CFG_ADDR_FMT ": its registers at BAR%u+%#x may give the host's addresses\n",
            PCI_CFG_ADDR_ARGS(card->f->addr), card->bar, start
        );
    }
}

// Adds a copy, or gives false where the card tells that it has none there, so
// that its other registers in those pages do not exit.
static bool copy_add(struct card *card, struct copy copy) {
    if (copy.space == SPACE_REGISTERS && registers_map(card, copy.start, copy.size)) {
        copy_there(card, 0, NULL, &copy);
        if (copy.state == COPY_ABSENT) {
            return false;
        }
    }
    card->copies = heap_grow(
        card->copies, card->copy_count, &card->copy_capacity, sizeof(struct copy), 4
    );
    card->copies[card->copy_count++] = copy;
    return true;
}

static struct card *card_add(const struct pci_enum_function *f, unsigned int bar) {
    struct card *card = kmalloc(sizeof(struct card));
    card->f = f;
    card->bar = bar;
    card->registers = is_memory(&f->bars[bar]) ? f->bars[bar].base : 0;
    card->next = cards;
    cards = card;
    return card;
}

static void window_add(struct card *card, int space, uint32_t address_at, uint32_t data_at) {
    card->windows[card->window_count++] = (struct window){
        .space = space, .address_at = address_at, .data_at = data_at
    };
}

static uint32_t config_size(const struct pci_enum_function *f) {
    return f->pcie_cap != 0 ? PCI_CFG_SPACE_EXP_SIZE : PCI_CFG_SPACE_SIZE;
}

// Another function of f's device, or NULL.
static const struct pci_enum_function *sibling(const struct pci_enum_function *f, uint8_t n) {
    struct pci_cfg_addr addr = f->addr;
    addr.function = n;
    return pci_enum_find(addr);
}

static void nvidia_window(
    void *ctx,
    uint16_t base,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    struct card *card = ctx;
    bool data = (card->window_master & card->window_enable & 1) != 0
             && offset >= NVIDIA_WINDOW_DATA;
    uint32_t at = (card->window_address & ~(uint32_t)3) + (offset - (uint32_t)NVIDIA_WINDOW_DATA);
    if (!in && data && registers_write(card, 0, at, size, *value)) {
        return;
    }
    *value = io_native((uint16_t)(base + offset), size, in, *value);
    if (in) {
        if (data) {
            *value = registers_read(card, 0, at, size, *value);
        }
        return;
    }
    if (size == 4 && offset == NVIDIA_WINDOW_MASTER) {
        card->window_master = *value;
    } else if (size == 4 && offset == NVIDIA_WINDOW_ENABLE) {
        card->window_enable = *value;
    } else if (size == 4 && offset == NVIDIA_WINDOW_ADDRESS) {
        card->window_address = *value;
    }
}

// Follows a write to the CRTC's ports.
static void crtc_follow(struct card *card, uint16_t port, size_t size, uint32_t value) {
    if (port == CRTC_INDEX) {
        card->crtc_index = (uint8_t)value;
        port++;
        size--;
        value >>= 8;
    }
    if (port == CRTC_INDEX + 1 && size != 0 && card->crtc_index == NVIDIA_VGA_MODE) {
        card->vga_mode = (uint8_t)value;
    }
}

static bool nvidia_vga(struct card *card, uint16_t port, size_t size, bool in, uint32_t *value) {
    if (port < NVIDIA_VGA_PORT || port > CRTC_INDEX + 1) {
        return false;
    }
    uint32_t offset = port - (uint32_t)NVIDIA_VGA_PORT;
    bool whole = offset + size <= 4;
    bool data = whole
             && (card->vga_mode == NVIDIA_VGA_DATA_WHOLE
              || card->vga_mode == NVIDIA_VGA_DATA_PARTS);
    uint32_t at = (card->vga_offset & ~(uint32_t)3) + offset;
    if (in) {
        *value = io_native(port, size, true, 0);
        if (data) {
            *value = registers_read(card, 0, at, size, *value);
        }
        return true;
    }
    if (data && registers_write(card, 0, at, size, *value)) {
        return true;
    }
    if (whole && card->vga_mode == NVIDIA_VGA_OFFSET) {
        uint32_t mask = low_bits(size) << (8 * offset);
        card->vga_offset = (card->vga_offset & ~mask) | ((*value << (8 * offset)) & mask);
    }
    crtc_follow(card, port, size, *value);
    io_native(port, size, false, *value);
    return true;
}

static void nvidia_copy(struct card *card, uint32_t start, const struct pci_enum_function *f) {
    uint32_t size = start == NVIDIA_COPY_NV04 ? PCI_CFG_SPACE_SIZE : config_size(f);
    struct copy copy = { .start = start, .size = size, .f = f, .writable = true };
    if (copy_add(card, copy)) {
        pages_trap(card, start, size, &pages_ops);
    }
}

static void nvidia_add(const struct pci_enum_function *f) {
    struct card *card = card_add(f, 0);
    if (card->registers == 0) {
        return;
    }
    nvidia_copy(card, NVIDIA_COPY_NV04, f);
    nvidia_copy(card, NVIDIA_COPY_NV40, f);
    nvidia_copy(card, NVIDIA_COPY_HOPPER, f);
    const struct pci_enum_function *audio = sibling(f, 1);
    if (audio != NULL) {
        nvidia_copy(card, NVIDIA_COPY_AUDIO, audio);
    }
    pci_virt_trap_io(f->addr, NVIDIA_WINDOW_BAR, 0, NVIDIA_WINDOW_PORTS, nvidia_window, card);
    card->vga = nvidia_vga;
}

// CONFIG_CNTL with the guest's address where it gives the host's.
static uint32_t mach64_config(const struct pci_enum_function *f, uint32_t config) {
    uint32_t mask = ~((uint32_t)f->bars[0].size - 1);
    uint32_t address = (config & MACH64_LOCATION) << MACH64_LOCATION_SHIFT;
    if (!is_memory(&f->bars[0]) || (address & mask) != (uint32_t)f->bars[0].base) {
        return config;
    }
    address = (address & ~mask) | (uint32_t)guest_bar(f, 0);
    return (config & ~MACH64_LOCATION) | ((address >> MACH64_LOCATION_SHIFT) & MACH64_LOCATION);
}

// Register block 0 at BFC00h while CONFIG_CNTL, as the card has it, says.
static void mach64_follow(struct card *card, uint32_t config) {
    if (card->window_access != NULL) {
        window_take(card, (config & MACH64_VGA_APERTURE) != 0 ? page_down(MACH64_VGA_BLOCK_0) : 0);
    }
}

// CONFIG_CNTL through the I/O BAR.
static void mach64_access(
    void *ctx,
    uint16_t base,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    struct card *card = ctx;
    uint16_t config_port = (uint16_t)(base + MACH64_CONFIG);
    if (!in) {
        io_native((uint16_t)(base + offset), size, false, *value);
        mach64_follow(card, inl(config_port));
        return;
    }
    uint32_t config = mach64_config(card->f, inl(config_port));
    *value = (config >> (8 * (offset - MACH64_CONFIG))) & low_bits(size);
}

// An access to a page of register block 0 at host, CONFIG_CNTL at config in
// it. The page has the drawing engine's registers too.
static uint64_t mach64_block(
    struct card *card,
    uintptr_t host,
    uint64_t config,
    uint64_t offset,
    size_t size,
    bool write,
    uint64_t value
) {
    bool there = offset < config + 4 && offset + size > config;
    if (write) {
        mmio_write_host(host + offset, size, value);
        if (there) {
            mach64_follow(card, (uint32_t)mmio_read_host(host + config, 4));
        }
        return 0;
    }
    value = mmio_read_host(host + offset, size);
    if (!there) {
        return value;
    }
    uint64_t given = mach64_config(card->f, (uint32_t)mmio_read_host(host + config, 4));
    for (size_t i = 0; i < size; i++) {
        if (offset + i >= config && offset + i < config + 4) {
            uint64_t byte = (given >> (8 * (offset + i - config))) & 0xff;
            value = (value & ~((uint64_t)0xff << (8 * i))) | byte << (8 * i);
        }
    }
    return value;
}

// Where in its page register block 0 is.
static uint64_t mach64_block_in_page(const struct card *card) {
    return card->bar == MACH64_REGISTERS_BAR ? MACH64_BLOCK_0 : PAGE_SIZE - MACH64_BLOCK_SIZE;
}

static uint64_t mach64_page_read(struct vcpu *v, void *ctx, uint64_t offset, size_t size) {
    (void)v;
    const struct pages *p = ctx;
    uint64_t config = mach64_block_in_page(p->card) + MACH64_CONFIG;
    return mach64_block(p->card, p->card->registers + p->start, config, offset, size, false, 0);
}

static void mach64_page_write(
    struct vcpu *v,
    void *ctx,
    uint64_t offset,
    size_t size,
    uint64_t value
) {
    (void)v;
    const struct pages *p = ctx;
    uint64_t config = mach64_block_in_page(p->card) + MACH64_CONFIG;
    mach64_block(p->card, p->card->registers + p->start, config, offset, size, true, value);
}

static const struct mmio_ops mach64_page_ops = {
    .read = mach64_page_read, .write = mach64_page_write
};

static uint64_t mach64_window(
    struct card *card,
    uint64_t offset,
    size_t size,
    bool write,
    uint64_t value
) {
    uintptr_t host = page_down(MACH64_VGA_BLOCK_0);
    uint64_t config = MACH64_VGA_BLOCK_0 - host + MACH64_CONFIG;
    return mach64_block(card, host, config, offset, size, write, value);
}

// Where it has CONFIG_CNTL in memory: BAR 2, as X.Org's driver takes it where
// that has a page, else the end of the aperture where CONFIG_CNTL reads there
// as through the I/O BAR, which it does not on the GX and CX. The page exits,
// and without BAR 2 the rest of it is video memory, which ReBIOS then reads
// for the guest: an exception to its rule against reading video memory, as
// CONFIG_CNTL gives a BAR's address.
static void mach64_memory(struct card *card, uint32_t config) {
    const struct pci_enum_function *f = card->f;
    const struct pci_enum_bar *aux = &f->bars[MACH64_REGISTERS_BAR];
    uint32_t block;
    if (is_memory(aux) && aux->size >= PAGE_SIZE) {
        block = MACH64_BLOCK_0;
    } else {
        card->bar = 0;
        card->registers = is_memory(&f->bars[0]) ? f->bars[0].base : 0;
        block = MACH64_APERTURE - MACH64_BLOCK_SIZE;
        if (!registers_map(card, block + MACH64_CONFIG, 4)
         || mmio_read_host(card->registers + block + MACH64_CONFIG, 4) != config) {
            return;
        }
    }
    pages_trap(card, block + MACH64_CONFIG, 4, &mach64_page_ops);
    card->window_access = mach64_window;
    mm_map_device(page_down(MACH64_VGA_BLOCK_0), PAGE_SIZE);
    mach64_follow(card, config);
}

static bool mach64_add(const struct pci_enum_function *f) {
    const struct pci_enum_bar *io = &f->bars[ATI_IO_BAR_OLD];
    if (io->base == 0 || io->size < MACH64_CHIP_ID + 4
     || inw((uint16_t)(io->base + MACH64_CHIP_ID)) != f->device_id) {
        return false;
    }
    struct card *card = card_add(f, MACH64_REGISTERS_BAR);
    bool trapped = pci_virt_trap_io(
        f->addr, ATI_IO_BAR_OLD, MACH64_CONFIG, 4, mach64_access, card
    );
    if (trapped) {
        mach64_memory(card, inl((uint16_t)(io->base + MACH64_CONFIG)));
    }
    return trapped;
}

static void ati_ports(
    void *ctx,
    uint16_t base,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    struct card *card = ctx;
    if (!in && registers_write(card, base, offset, size, *value)) {
        return;
    }
    *value = io_native((uint16_t)(base + offset), size, in, *value);
    if (in) {
        *value = registers_read(card, base, offset, size, *value);
    }
}

static const struct held ati_held[] = {
    { ATI_CONFIG_APER_0_BASE, 0, false },
    { ATI_CONFIG_APER_1_BASE, 0, false },
    { ATI_CONFIG_REG_1_BASE, ATI_REGISTERS_BAR_OLD, false },
    { ATI_CONFIG_F0_BASE, 0, false }
};

// The X1600's, the X1900's, and later GPUs' copies.
static void ati_copies(struct card *card) {
    const struct pci_enum_function *f = card->f;
    struct copy copy = {
        .start = ATI_COPY_5000, .size = ATI_COPY_5000_SIZE, .f = f, .writable = true
    };
    const struct pci_enum_function *second = sibling(f, 1);
    bool at_5000 = copy_add(card, copy);
    if (at_5000 && second != NULL) {
        copy = (struct copy){
            .start = ATI_COPY_5400, .size = PCI_CFG_SPACE_SIZE, .f = second, .writable = true
        };
        copy_add(card, copy);
    }
    copy = (struct copy){
        .start = ATI_COPY_4000, .size = config_size(f), .f = f, .selected = true
    };
    bool at_4000 = copy_add(card, copy);
    if (at_4000) {
        pages_trap(card, ATI_COPY_4000, copy.size, &pages_ops);
    }
    // With MM_CFGREGS_CNTL and CONFIG_F0_BASE.
    if (at_4000 || at_5000) {
        pages_trap(card, ATI_COPY_5000, PAGE_SIZE, &pages_ops);
    }

    window_add(card, SPACE_PCIE, ATI_PCIE_INDEX, ATI_PCIE_DATA);
    window_add(card, SPACE_PCIE, ATI_PCIE_INDEX2, ATI_PCIE_DATA2);
    for (size_t n = 0; n < 8; n++) {
        const struct pci_enum_function *of = sibling(f, (uint8_t)n);
        if (of != NULL) {
            copy = (struct copy){
                .space = SPACE_PCIE, .start = ATI_COPY_PCIE + (uint32_t)n * ATI_COPY_PCIE_STEP,
                .size = config_size(of), .f = of, .writable = true
            };
            copy_add(card, copy);
        }
    }
    if (f->parent != NULL) {
        copy = (struct copy){
            .space = SPACE_PCIE, .start = ATI_COPY_PCIE_BRIDGE, .size = config_size(f->parent),
            .f = f->parent, .writable = true
        };
        copy_add(card, copy);
    }
    for (size_t n = 0; n < f->total_vfs && n < ATI_COPY_PCIE_VFS; n++) {
        copy = (struct copy){
            .space = SPACE_PCIE, .start = ATI_COPY_PCIE_VF + (uint32_t)n * ATI_COPY_PCIE_STEP,
            .size = PCI_CFG_SPACE_EXP_SIZE, .f = f, .vf = n + 1, .writable = true
        };
        copy_add(card, copy);
    }
}

static void ati_add(const struct pci_enum_function *f) {
    bool old = f->bars[ATI_IO_BAR_OLD].kind == PCI_ENUM_BAR_IO;
    if (old && mach64_add(f)) {
        return;
    }
    bool bar_5 = is_memory(&f->bars[ATI_REGISTERS_BAR]);
    struct card *card = card_add(f, bar_5 ? ATI_REGISTERS_BAR : ATI_REGISTERS_BAR_OLD);
    card->held = ati_held;
    card->held_count = ARRAY_COUNT(ati_held);
    window_add(card, SPACE_REGISTERS, ATI_MM_INDEX, ATI_MM_DATA);
    if (old) {
        copy_add(card, (struct copy){ .start = ATI_COPY_F00, .size = PCI_CFG_SPACE_SIZE, .f = f });
        pci_virt_trap_io(f->addr, ATI_IO_BAR_OLD, 0, ATI_MM_DATA + 4, ati_ports, card);
    } else {
        ati_copies(card);
        pci_virt_trap_io(f->addr, ATI_IO_BAR, 0, ATI_PCIE_DATA2 + 4, ati_ports, card);
    }
    pages_trap(card, 0, PAGE_SIZE, &pages_ops);
}

static bool is_crtc(uint64_t port) {
    return (port & ~(uint64_t)1) == CRTC_INDEX_MONO || (port & ~(uint64_t)1) == CRTC_INDEX;
}

// The VGA's registers of an S3 GPU, at their ports where memory is 0, else
// from there on.
static uint8_t s3_in(uintptr_t memory, uint16_t port) {
    return memory == 0 ? inb(port) : (uint8_t)mmio_read_host(memory + port, 1);
}

static void s3_out(uintptr_t memory, uint16_t port, uint8_t value) {
    if (memory == 0) {
        outb(port, value);
    } else {
        mmio_write_host(memory + port, 1, value);
    }
}

// The bits of a BAR's address that the CRTC register the index is at holds, at
// shift from its bit 0, as held shows: 0 for none, as for other registers.
static uint32_t s3_linear(
    const struct card *card,
    uint8_t held,
    unsigned int *shift,
    unsigned int *bar
) {
    if (card->crtc_index != S3_LINEAR_HIGH && card->crtc_index != S3_LINEAR_LOW) {
        return 0;
    }
    *shift = card->crtc_index == S3_LINEAR_HIGH ? 24 : 16;
    for (*bar = 0; *bar < 2; (*bar)++) {
        const struct pci_enum_bar *b = &card->f->bars[*bar];
        uint32_t bits = ((uint32_t)0xff << *shift) & ~((uint32_t)b->size - 1);
        if (is_memory(b) && bits != 0
         && (((uint32_t)held << *shift) & bits) == ((uint32_t)b->base & bits)) {
            return bits;
        }
    }
    return 0;
}

static uint8_t s3_crtc_read(struct card *card, uintptr_t memory, uint16_t port) {
    uint8_t value = s3_in(memory, port);
    unsigned int shift = 0;
    unsigned int bar = 0;
    uint32_t bits = (port & 1) != 0 ? s3_linear(card, value, &shift, &bar) : 0;
    if (bits == 0) {
        return value;
    }
    uint32_t base = (uint32_t)guest_bar(card->f, bar);
    return (uint8_t)((((uint32_t)value << shift & ~bits) | (base & bits)) >> shift);
}

// Its registers in the legacy VGA window, as CR53 has them, unless the copy of
// its configuration space turned out not to show there.
static void s3_follow(struct card *card, uint8_t control) {
    if (card->window_access == NULL) {
        return;
    }
    uint64_t page = 0;
    bool absent = atomic_load_explicit(&card->window_copy, memory_order_relaxed) == COPY_ABSENT;
    if ((control & S3_MMIO_OLD) != 0 && !absent) {
        page = (control & S3_MMIO_WINDOW) != 0 ? S3_OLD_MMIO_HIGH : S3_OLD_MMIO;
    }
    window_take(card, page);
}

// The card keeps the host's address, and the guest's BAR takes the guest's.
static void s3_crtc_write(struct card *card, uintptr_t memory, uint16_t port, uint8_t value) {
    if ((port & 1) == 0) {
        card->crtc_index = value;
        s3_out(memory, port, value);
        return;
    }
    uint8_t held = s3_in(memory, port);
    unsigned int shift = 0;
    unsigned int bar = 0;
    uint32_t bits = s3_linear(card, held, &shift, &bar);
    if (bits != 0) {
        uint32_t base = (uint32_t)guest_bar(card->f, bar);
        uint32_t moved = (base & ~bits) | (((uint32_t)value << shift) & bits);
        if (moved != base) {
            pci_virt_config_write(card->f->addr, PCI_BASE_ADDRESS_0 + 4 * bar, 4, moved);
        }
        uint32_t kept = ((uint32_t)value << shift & ~bits) | ((uint32_t)held << shift & bits);
        value = (uint8_t)(kept >> shift);
    }
    s3_out(memory, port, value);
    // As the card took it: CR53 is locked without CR38h and CR39h.
    if (card->crtc_index == S3_MEMORY_CONTROL) {
        s3_follow(card, s3_in(memory, port));
    }
}

// Carries out an access that has one of the CRTC's ports among its bytes:
// false for others.
static bool s3_access(
    struct card *card,
    uintptr_t memory,
    uint16_t port,
    size_t size,
    bool in,
    uint64_t *value
) {
    if (!is_crtc(port) && !is_crtc(port + size - 1)) {
        return false;
    }
    uint64_t bytes = 0;
    for (size_t i = 0; i < size; i++) {
        uint16_t p = (uint16_t)(port + i);
        uint8_t byte = (uint8_t)(*value >> (8 * i));
        if (in) {
            byte = is_crtc(p) ? s3_crtc_read(card, memory, p) : s3_in(memory, p);
            bytes |= (uint64_t)byte << (8 * i);
        } else if (is_crtc(p)) {
            s3_crtc_write(card, memory, p, byte);
        } else {
            s3_out(memory, p, byte);
        }
    }
    if (in) {
        *value = bytes;
    }
    return true;
}

static bool s3_vga(struct card *card, uint16_t port, size_t size, bool in, uint32_t *value) {
    uint64_t wide = *value;
    bool done = s3_access(card, 0, port, size, in, &wide);
    *value = (uint32_t)wide;
    return done;
}

static uint64_t s3_page_read(struct vcpu *v, void *ctx, uint64_t offset, size_t size) {
    const struct pages *p = ctx;
    uintptr_t memory = p->card->registers + p->start;
    uint64_t value = 0;
    return s3_access(p->card, memory, (uint16_t)offset, size, true, &value)
         ? value
         : pages_read(v, ctx, offset, size);
}

static void s3_page_write(
    struct vcpu *v,
    void *ctx,
    uint64_t offset,
    size_t size,
    uint64_t value
) {
    const struct pages *p = ctx;
    uintptr_t memory = p->card->registers + p->start;
    if (!s3_access(p->card, memory, (uint16_t)offset, size, false, &value)) {
        pages_write(v, ctx, offset, size, value);
    }
}

static const struct mmio_ops s3_page_ops = { .read = s3_page_read, .write = s3_page_write };

// Its registers from 8000h on in the legacy VGA window, the copy of the
// configuration space first, where the window reaches the card: a card that
// has no copy there gives the page back to the card, its other registers there
// not to exit.
static uint64_t s3_window(
    struct card *card,
    uint64_t offset,
    size_t size,
    bool write,
    uint64_t value
) {
    int state = atomic_load_explicit(&card->window_copy, memory_order_relaxed);
    if (state == COPY_UNKNOWN) {
        uint32_t ids = (uint32_t)mmio_read_host(card->window, 4);
        uint32_t own = (uint32_t)card->f->device_id << 16 | card->f->vendor_id;
        if (ids != UINT32_MAX) {
            state = ids == own ? COPY_PRESENT : COPY_ABSENT;
        }
        atomic_store_explicit(&card->window_copy, state, memory_order_relaxed);
        if (state == COPY_ABSENT) {
            printf(
                "PCI " PCI_CFG_ADDR_FMT ": no copy of its configuration space among its "
                "registers at %#llx, which are the card's\n",
                PCI_CFG_ADDR_ARGS(card->f->addr), (unsigned long long)card->window
            );
        }
    }
    if (state != COPY_PRESENT) {
        uintptr_t host = card->window + offset;
        if (state == COPY_ABSENT) {
            window_take(card, 0);
        }
        if (write) {
            mmio_write_host(host, size, value);
            return 0;
        }
        return mmio_read_host(host, size);
    }
    if (s3_access(card, card->window, (uint16_t)offset, size, !write, &value)) {
        return value;
    }
    uint64_t given = 0;
    for (size_t done = 0, part; done < size; done += part) {
        part = dword_part(offset, size, done);
        uint32_t at = (uint32_t)(offset + done);
        uintptr_t host = card->window + at;
        uint32_t bytes = (uint32_t)(value >> (8 * done)) & low_bits(part);
        bool kept = at < S3_COPY_SIZE && pci_virt_config_kept(card->f->addr, at, part);
        if (write && kept) {
            pci_virt_config_write(card->f->addr, at, part, bytes);
        } else if (write) {
            mmio_write_host(host, part, bytes);
        } else if (kept) {
            given |= (uint64_t)pci_virt_config_read(card->f->addr, at, part) << (8 * done);
        } else {
            given |= mmio_read_host(host, part) << (8 * done);
        }
    }
    return given;
}

// CR54's swap, through the registers in memory.
static uint8_t s3_byte_swap(const struct pages *p) {
    uintptr_t memory = p->card->registers + p->start;
    uint8_t index = s3_in(memory, CRTC_INDEX);
    s3_out(memory, CRTC_INDEX, S3_BYTE_SWAP);
    uint8_t swap = s3_in(memory, CRTC_INDEX + 1) & 3;
    s3_out(memory, CRTC_INDEX, index);
    return swap;
}

// An access within a dword of the big-endian registers, of value there, as the
// same access to the little-endian ones, under CR54's swap: false where
// DB019-B leaves it open, a byte's as the byte enables swap. Done twice, it
// gives the access back.
static bool s3_swap(uint8_t swap, uint64_t *offset, size_t size, uint32_t *value) {
    uint64_t flip;
    switch (swap) {
        case S3_SWAP_WORDS: {
            flip = 1;
            break;
        }
        case S3_SWAP_DWORDS: {
            flip = 3;
            break;
        }
        case S3_SWAP_ENABLES: {
            if (size == 1) {
                return false;
            }
            flip = size - 1;
            break;
        }
        default: {
            return true;
        }
    }
    uint64_t first = (*offset ^ flip) & ~(uint64_t)(size - 1);
    uint32_t swapped = 0;
    for (size_t i = 0; i < size; i++) {
        uint64_t to = ((*offset + i) ^ flip) - first;
        swapped |= ((*value >> (8 * i)) & 0xff) << (8 * to);
    }
    *offset = first;
    *value = swapped;
    return true;
}

static void s3_swap_logged(const struct pages *p) {
    static _Atomic(bool) logged;
    if (!atomic_exchange_explicit(&logged, true, memory_order_relaxed)) {
        printf(
            "PCI " PCI_CFG_ADDR_FMT ": a byte of its big-endian registers, swapped by the "
            "byte enables, which DB019-B leaves open, is the card's\n",
            PCI_CFG_ADDR_ARGS(p->card->f->addr)
        );
    }
}

static uint64_t s3_big_endian_read(struct vcpu *v, void *ctx, uint64_t offset, size_t size) {
    const struct pages *p = ctx;
    uint8_t swap = s3_byte_swap(p);
    uint64_t value = 0;
    for (size_t done = 0, part; done < size; done += part) {
        part = dword_part(offset, size, done);
        uint64_t at = offset + done;
        uint32_t bytes = 0;
        if (!s3_swap(swap, &at, part, &bytes)) {
            s3_swap_logged(p);
            uintptr_t host = p->card->registers + p->start + S3_BIG_ENDIAN + offset + done;
            value |= mmio_read_host(host, part) << (8 * done);
            continue;
        }
        bytes = (uint32_t)s3_page_read(v, ctx, at, part);
        uint64_t back = offset + done;
        s3_swap(swap, &back, part, &bytes);
        value |= (uint64_t)bytes << (8 * done);
    }
    return value;
}

static void s3_big_endian_write(
    struct vcpu *v,
    void *ctx,
    uint64_t offset,
    size_t size,
    uint64_t value
) {
    const struct pages *p = ctx;
    uint8_t swap = s3_byte_swap(p);
    for (size_t done = 0, part; done < size; done += part) {
        part = dword_part(offset, size, done);
        uint64_t at = offset + done;
        uint32_t bytes = (uint32_t)(value >> (8 * done)) & low_bits(part);
        if (s3_swap(swap, &at, part, &bytes)) {
            s3_page_write(v, ctx, at, part, bytes);
        } else {
            s3_swap_logged(p);
            uintptr_t host = p->card->registers + p->start + S3_BIG_ENDIAN + offset + done;
            mmio_write_host(host, part, bytes);
        }
    }
}

static const struct mmio_ops s3_big_endian_ops = {
    .read = s3_big_endian_read, .write = s3_big_endian_write
};

static void s3_add(const struct pci_enum_function *f) {
    struct card *card = card_add(f, 0);
    card->vga = s3_vga;
    // BAR 0 is the framebuffer too where it is the only one.
    uint32_t start = is_memory(&f->bars[1]) ? S3_COPY_SAVAGE4 : S3_COPY;
    struct copy copy = { .start = start, .size = S3_COPY_SIZE, .f = f, .writable = true };
    if (!copy_add(card, copy)) {
        return;
    }
    pages_trap(card, start, PAGE_SIZE, &s3_page_ops);
    if (start == S3_COPY && card->copies[0].state == COPY_PRESENT) {
        card->window_access = s3_window;
        mm_map_device(S3_OLD_MMIO, PAGE_SIZE);
        mm_map_device(S3_OLD_MMIO_HIGH, PAGE_SIZE);
        uintptr_t memory = card->registers + start;
        uint8_t index = s3_in(memory, CRTC_INDEX);
        s3_out(memory, CRTC_INDEX, S3_MEMORY_CONTROL);
        s3_follow(card, s3_in(memory, CRTC_INDEX + 1));
        s3_out(memory, CRTC_INDEX, index);
    }
    // The page there stands for the one at start, its bytes in another order.
    if (start == S3_COPY && registers_map(card, start + S3_BIG_ENDIAN, PAGE_SIZE)) {
        struct pages *p = kmalloc(sizeof(struct pages));
        *p = (struct pages){ .card = card, .start = start };
        pci_virt_trap(f->addr, 0, start + S3_BIG_ENDIAN, PAGE_SIZE, &s3_big_endian_ops, p);
    }
}

static const struct held intel_held[] = {
    { INTEL_GTTMMADR, 0, false },
    { INTEL_GTTMMADR + 4, 0, true }
};

static void intel_add(const struct pci_enum_function *f) {
    struct card *card = card_add(f, 0);
    if (!registers_map(card, INTEL_GTTMMADR, 8)) {
        return;
    }
    uint64_t held = card_in(card, 0, INTEL_GTTMMADR)
                  | (uint64_t)card_in(card, 0, INTEL_GTTMMADR + 4) << 32;
    if (held == card->registers) {
        card->held = intel_held;
        card->held_count = ARRAY_COUNT(intel_held);
        pages_trap(card, INTEL_GTTMMADR, 8, &pages_ops);
    }
}

static uint64_t rtl8168_read(struct vcpu *v, void *ctx, uint64_t offset, size_t size) {
    (void)v;
    const struct rtl8168 *r = ctx;
    uint64_t value = mmio_read_host(r->host + offset, size);
    if (r->msix && size == 4 && offset == RTL8168_ERIAR) {
        value = r->address ^ RTL8168_ERIAR_FLAG;
    } else if (r->msix && size == 4 && offset == RTL8168_ERIDR) {
        uint32_t at = r->address & RTL8168_ERIAR_OFFSET;
        uint64_t entry;
        if (at % 4 != 0) {
            value = 0;
        } else if (pci_virt_msix_access(r->addr, at, 4, false, &entry)) {
            value = entry;
        }
    }
    return value;
}

static void rtl8168_write(
    struct vcpu *v,
    void *ctx,
    uint64_t offset,
    size_t size,
    uint64_t value
) {
    (void)v;
    struct rtl8168 *r = ctx;
    if (size == 4 && offset == RTL8168_ERIDR) {
        r->data = (uint32_t)value;
    } else if (size == 4 && offset == RTL8168_ERIAR) {
        r->msix = ((uint32_t)value & RTL8168_ERIAR_TYPE) == RTL8168_ERIAR_MSIX;
        r->address = (uint32_t)value;
        if (r->msix && ((uint32_t)value & RTL8168_ERIAR_FLAG) != 0) {
            uint64_t entry = r->data;
            pci_virt_msix_access(r->addr, value & RTL8168_ERIAR_OFFSET, 4, true, &entry);
            return;
        }
    }
    mmio_write_host(r->host + offset, size, value);
}

static const struct mmio_ops rtl8168_ops = { .read = rtl8168_read, .write = rtl8168_write };

static void rtl8168_add(const struct pci_enum_function *f) {
    const struct pci_enum_bar *b = &f->bars[RTL8168_BAR];
    if (f->msix_cap == 0 || (b->kind != PCI_ENUM_BAR_MEM32 && b->kind != PCI_ENUM_BAR_MEM64)
     || b->base == 0 || b->size < RTL8168_ERIAR + 4) {
        return;
    }
    struct rtl8168 *r = kmalloc(sizeof(struct rtl8168));
    *r = (struct rtl8168){ .addr = f->addr, .host = b->base };
    mm_map_device(r->host, PAGE_SIZE);
    if (!pci_virt_trap(f->addr, RTL8168_BAR, RTL8168_ERIDR, 8, &rtl8168_ops, r)) {
        printf(
            "PCI %02x:%02x.%x: its MSI-X table stays reachable through its ERI registers\n",
            f->addr.bus, f->addr.device, f->addr.function
        );
    }
}

bool pci_quirks_vga(uint16_t port, size_t size, bool in, uint32_t *value) {
    const struct pci_enum_function *f = pci_virt_vga_ports();
    for (struct card *card = cards; f != NULL && card != NULL; card = card->next) {
        if (card->f == f) {
            return card->vga != NULL && card->vga(card, port, size, in, value);
        }
    }
    return false;
}

static void vga_access(
    struct vcpu *v,
    void *ctx,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    (void)v;
    uint16_t port = (uint16_t)((uintptr_t)ctx + offset);
    if (!pci_quirks_vga(port, size, in, value)) {
        *value = io_native(port, size, in, *value);
    }
}

// Where no VGA is emulated, the VGA ports that a card's handler has, which
// trap only while they reach a card with one: their handlers' numbers, and
// whether they trap.
static const struct {
    uint16_t base;
    size_t count;
} vga_ranges[] = {
    { CRTC_INDEX_MONO, 2 },
    { NVIDIA_VGA_PORT, CRTC_INDEX + 2 - NVIDIA_VGA_PORT }
};
static size_t vga_handlers[ARRAY_COUNT(vga_ranges)];
static bool vga_started;
static bool vga_trapped;
// Whether the guest runs, as after pci_quirks_init().
static bool vga_running;

static void vga_ports_add(void) {
    for (size_t i = 0; i < ARRAY_COUNT(vga_ranges); i++) {
        struct io_handler handler = {
            .base = vga_ranges[i].base, .count = 0, .access = vga_access,
            .ctx = (void *)(uintptr_t)vga_ranges[i].base
        };
        vga_handlers[i] = io_register(&handler);
    }
    vga_started = true;
}

// The VGA ports trap while they reach a card with a handler, with the other
// vCPUs out of the guest while it runs.
static void vga_ports_update(void) {
    const struct pci_enum_function *f = pci_virt_vga_ports();
    struct card *card = cards;
    while (card != NULL && (card->f != f || card->vga == NULL)) {
        card = card->next;
    }
    bool trap = card != NULL;
    if (!vga_started || trap == vga_trapped) {
        return;
    }
    if (vga_running) {
        vcpu_pause_others();
    }
    for (size_t i = 0; i < ARRAY_COUNT(vga_ranges); i++) {
        io_move(vga_handlers[i], vga_ranges[i].base, trap ? vga_ranges[i].count : 0);
    }
    vga_trapped = trap;
    if (vga_running) {
        vcpu_resume_others();
    }
}

// The guest routed the legacy VGA ranges anew.
static void vga_follow(void) {
    window_update();
    vga_ports_update();
}

void pci_quirks_init(void) {
    const struct pci_enum_topology *t = pci_enum_topology();
    bool vga = false;
    for (size_t i = 0; t != NULL && i < t->function_count; i++) {
        const struct pci_enum_function *f = &t->functions[i];
        if (f->vendor_id == PCI_VENDOR_ID_REALTEK && f->device_id == RTL8168_DEVICE_ID) {
            rtl8168_add(f);
        }
        if (f->base_class != PCI_BASE_CLASS_DISPLAY) {
            continue;
        }
        switch (f->vendor_id) {
            case PCI_VENDOR_ID_NVIDIA: {
                nvidia_add(f);
                vga = true;
                break;
            }
            case PCI_VENDOR_ID_ATI: {
                ati_add(f);
                break;
            }
            case PCI_VENDOR_ID_S3: {
                s3_add(f);
                vga = true;
                break;
            }
            case PCI_VENDOR_ID_INTEL: {
                intel_add(f);
                break;
            }
            default: {
                break;
            }
        }
    }
    // The emulated VGA has the ports where there is one.
    if (vga && !vga_emulated()) {
        vga_ports_add();
    }
    pci_virt_vga_follow(vga_follow);
    vga_running = true;
}
