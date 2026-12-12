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

// rebios.ini's vga_60hz: a real VGA's 400-line modes, the text modes and mode
// 13h among them, scan 449 lines at 31.5 kHz, 70 Hz, which many capture
// devices, KVMs and some monitors do not take. Where the guest's timing is
// that, the card gets 640x480's instead: 525 lines (59.94 Hz), both syncs
// negative, and the 25.175 MHz dot clock with 8-dot characters where the mode
// had 28.322 MHz with 9-dot ones. The 400 lines shown stay; the 80 added are
// border. The guest reads back what it wrote.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <virt/vga60.h>
#include <lib/log.h>
#include <lib/spinlock.h>
#include <sys/x86.h>
#include <virt/io.h>

#define PORT_MISC_WRITE 0x3c2
#define PORT_SEQ 0x3c4
#define PORT_MISC_READ 0x3cc
#define PORT_CRTC_MONO 0x3b4
#define PORT_CRTC_COLOUR 0x3d4

#define CRTC_COUNT 0x19
#define CRTC_VTOTAL 0x06
#define CRTC_OVERFLOW 0x07
#define CRTC_MAX_SCAN 0x09
#define CRTC_VRS 0x10
#define CRTC_VRE 0x11
#define CRTC_VBS 0x15
#define CRTC_VBE 0x16
#define VRE_PROTECT 0x80

#define MISC_COLOUR 0x01
#define MISC_CLOCK 0x0c
#define MISC_CLOCK_28 0x04
#define MISC_SYNC_NEG 0xc0
#define SEQ_CLOCKING 0x01
#define SEQ_8DOT 0x01

static struct {
    struct spinlock lock;
    // As the guest wrote them. What the card has is read from it each time:
    // the VGA registers have other ways in (a 3dfx card's I/O BAR mirrors
    // them), which programs and video BIOS VESA code use behind the traps.
    uint8_t misc;
    uint8_t seq_index, seq1;
    uint8_t crtc_index;
    uint8_t crtc[CRTC_COUNT];
    bool fixed;
} s;

static bool rewritten(uint8_t index) {
    return index == CRTC_VTOTAL || index == CRTC_OVERFLOW || index == CRTC_MAX_SCAN
        || index == CRTC_VRS || index == CRTC_VRE || index == CRTC_VBS || index == CRTC_VBE;
}

static uint16_t crtc_port(void) {
    return (s.misc & MISC_COLOUR) ? PORT_CRTC_COLOUR : PORT_CRTC_MONO;
}

static uint8_t crtc_in(uint8_t index) {
    outb(crtc_port(), index);
    return inb(crtc_port() + 1);
}

static void crtc_out(uint8_t index, uint8_t value) {
    outb(crtc_port(), index);
    outb(crtc_port() + 1, value);
}

// Brings the card's registers to what the guest's call for.
static void sync(void) {
    uint8_t want[CRTC_COUNT];
    for (size_t i = 0; i < CRTC_COUNT; i++) {
        want[i] = s.crtc[i];
    }
    uint8_t misc = s.misc;
    uint8_t seq1 = s.seq1;
    unsigned vtotal = s.crtc[CRTC_VTOTAL] | (s.crtc[CRTC_OVERFLOW] & 0x01) << 8
                    | (s.crtc[CRTC_OVERFLOW] & 0x20) << 4;
    bool fix = vtotal == 0x1bf;
    if (fix) {
        want[CRTC_VTOTAL] = 0x0b;                                   // 20Bh: 525 lines
        want[CRTC_OVERFLOW] = (s.crtc[CRTC_OVERFLOW] & 0x52) | 0x2c; // VT9, VBS8, VRS8
        want[CRTC_MAX_SCAN] = s.crtc[CRTC_MAX_SCAN] & ~0x20;        // VBS9 off
        want[CRTC_VRS] = 0xea;                                      // 1EAh
        want[CRTC_VRE] = (s.crtc[CRTC_VRE] & 0xf0) | 0x0c;
        want[CRTC_VBS] = 0xe7;                                      // 1E7h
        want[CRTC_VBE] = 0x04;
        misc |= MISC_SYNC_NEG;
        if ((misc & MISC_CLOCK) == MISC_CLOCK_28) {
            misc &= ~MISC_CLOCK;
            seq1 |= SEQ_8DOT;
        }
    }
    if (fix != s.fixed) {
        printf("vga_60hz: %s\n", fix ? "449 lines (70 Hz) run as 525 (60 Hz)" : "the guest's own timing");
        s.fixed = fix;
    }
    // The clock and the character width change with the sequencer held.
    outb(PORT_SEQ, SEQ_CLOCKING);
    uint8_t hw_seq1 = inb(PORT_SEQ + 1);
    uint8_t hw_misc = inb(PORT_MISC_READ);
    if (misc != hw_misc || seq1 != hw_seq1) {
        outb(PORT_SEQ, 0x00);
        outb(PORT_SEQ + 1, 0x01);
        if (seq1 != hw_seq1) {
            outb(PORT_SEQ, SEQ_CLOCKING);
            outb(PORT_SEQ + 1, seq1);
        }
        if (misc != hw_misc) {
            outb(PORT_MISC_WRITE, misc);
        }
        outb(PORT_SEQ, 0x00);
        outb(PORT_SEQ + 1, 0x03);
    }
    outb(PORT_SEQ, s.seq_index);
    // CR0-CR7 take writes only with CR11's protect bit off.
    uint8_t vre = want[CRTC_VRE];
    bool change = false;
    for (size_t i = 0; i < CRTC_COUNT; i++) {
        if (rewritten((uint8_t)i) && want[i] != crtc_in((uint8_t)i)) {
            change = true;
        }
    }
    if (change) {
        crtc_out(CRTC_VRE, vre & ~VRE_PROTECT);
        for (size_t i = 0; i < CRTC_COUNT; i++) {
            if (rewritten((uint8_t)i) && i != CRTC_VRE) {
                crtc_out((uint8_t)i, want[i]);
            }
        }
        crtc_out(CRTC_VRE, vre);
        outb(crtc_port(), s.crtc_index);
    }
}

static void misc_access(struct vcpu *v, void *ctx, uint16_t offset, size_t size, bool in,
                        uint32_t *value) {
    (void)v;
    (void)ctx;
    (void)offset;
    (void)size;
    spinlock_acquire(&s.lock);
    // 3CCh only reads the miscellaneous output register.
    if (in) {
        *value = s.misc;
    }
    spinlock_release(&s.lock);
}

static void misc_write_access(struct vcpu *v, void *ctx, uint16_t offset, size_t size, bool in,
                              uint32_t *value) {
    (void)v;
    (void)ctx;
    (void)offset;
    (void)size;
    spinlock_acquire(&s.lock);
    if (in) {
        // 3C2h reads input status 0
        *value = inb(PORT_MISC_WRITE);
    } else {
        s.misc = (uint8_t)*value;
        sync();
    }
    spinlock_release(&s.lock);
}

static void seq_access(struct vcpu *v, void *ctx, uint16_t offset, size_t size, bool in,
                       uint32_t *value) {
    (void)v;
    (void)ctx;
    (void)size;
    spinlock_acquire(&s.lock);
    if (offset == 0) {
        if (in) {
            *value = inb(PORT_SEQ);
        } else {
            s.seq_index = (uint8_t)*value;
            outb(PORT_SEQ, s.seq_index);
        }
    } else if ((s.seq_index & 0x07) == SEQ_CLOCKING) {
        if (in) {
            *value = s.seq1;
        } else {
            s.seq1 = (uint8_t)*value;
            sync();
        }
    } else if (in) {
        *value = inb(PORT_SEQ + 1);
    } else {
        outb(PORT_SEQ + 1, (uint8_t)*value);
    }
    spinlock_release(&s.lock);
}

static void crtc_access(struct vcpu *v, void *ctx, uint16_t offset, size_t size, bool in,
                        uint32_t *value) {
    (void)v;
    (void)size;
    uint16_t base = (uint16_t)(uintptr_t)ctx;
    spinlock_acquire(&s.lock);
    if (base != crtc_port()) {
        // Not where the CRTC is: as the card, which does not decode it.
        if (in) {
            *value = 0xff;
        }
    } else if (offset == 0) {
        if (in) {
            *value = inb(base);
        } else {
            s.crtc_index = (uint8_t)*value;
            outb(base, s.crtc_index);
        }
    } else {
        uint8_t index = s.crtc_index;
        if (index < CRTC_COUNT && rewritten(index)) {
            if (in) {
                *value = s.crtc[index];
            } else {
                // With CR11's protect bit on, CR0-CR7 keep their value, but CR7's line compare bit.
                uint8_t b = (uint8_t)*value;
                if ((s.crtc[CRTC_VRE] & VRE_PROTECT) && index <= 7) {
                    if (index == CRTC_OVERFLOW) {
                        s.crtc[index] = (s.crtc[index] & ~0x10) | (b & 0x10);
                    }
                } else {
                    s.crtc[index] = b;
                }
                sync();
            }
        } else if (in) {
            *value = inb(base + 1);
        } else {
            if (index < CRTC_COUNT) {
                s.crtc[index] = (uint8_t)*value;
            }
            outb(base + 1, (uint8_t)*value);
        }
    }
    spinlock_release(&s.lock);
}

void vga60_init(void) {
    s.misc = inb(PORT_MISC_READ);
    s.seq_index = inb(PORT_SEQ);
    outb(PORT_SEQ, SEQ_CLOCKING);
    s.seq1 = inb(PORT_SEQ + 1);
    outb(PORT_SEQ, s.seq_index);
    uint16_t crtc = crtc_port();
    s.crtc_index = inb(crtc);
    for (size_t i = 0; i < CRTC_COUNT; i++) {
        outb(crtc, (uint8_t)i);
        s.crtc[i] = inb(crtc + 1);
    }
    outb(crtc, s.crtc_index);

    static const struct io_handler misc_write = {
        .base = PORT_MISC_WRITE, .count = 1, .access = misc_write_access, .bytes = true
    };
    static const struct io_handler misc_read = {
        .base = PORT_MISC_READ, .count = 1, .access = misc_access, .bytes = true
    };
    static const struct io_handler seq = {
        .base = PORT_SEQ, .count = 2, .access = seq_access, .bytes = true
    };
    static const struct io_handler crtc_mono = {
        .base = PORT_CRTC_MONO, .count = 2, .access = crtc_access,
        .ctx = (void *)(uintptr_t)PORT_CRTC_MONO, .bytes = true
    };
    static const struct io_handler crtc_colour = {
        .base = PORT_CRTC_COLOUR, .count = 2, .access = crtc_access,
        .ctx = (void *)(uintptr_t)PORT_CRTC_COLOUR, .bytes = true
    };
    io_register(&misc_write);
    io_register(&misc_read);
    io_register(&seq);
    io_register(&crtc_mono);
    io_register(&crtc_colour);
    spinlock_acquire(&s.lock);
    sync();
    spinlock_release(&s.lock);
    printf("vga_60hz: the VGA's 400-line modes run at 60 Hz\n");
}
