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

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <virt/pic.h>
#include <hw/isa.h>

#define ICW1 0x10
#define ICW1_IC4 0x01
#define ICW1_SNGL 0x02
#define ICW4_AEOI 0x02
#define ICW4_SFNM 0x10
#define OCW3 0x08
#define OCW3_RIS 0x01
#define OCW3_RR 0x02
#define OCW3_P 0x04
#define OCW3_SMM 0x20
#define OCW3_ESMM 0x40
#define POLL_INTERRUPT 0x80

#define DEFAULT_IRQ 7

// Inputs that cannot be level-triggered: IRQs 0, 1, and 2, and 8 and 13.
#define ELCR_MASTER_WRITABLE 0xf8
#define ELCR_SLAVE_WRITABLE 0xde

#define OCW2_ROTATE_AEOI_CLEAR 0
#define OCW2_EOI 1
#define OCW2_NOP 2
#define OCW2_SPECIFIC_EOI 3
#define OCW2_ROTATE_AEOI_SET 4
#define OCW2_ROTATE_EOI 5
#define OCW2_SET_PRIORITY 6
#define OCW2_ROTATE_SPECIFIC_EOI 7

struct chip {
    uint8_t isr;
    uint8_t imr;
    // The input lines' levels.
    uint8_t lines;
    // Edge-triggered inputs that rose since their last acknowledge.
    uint8_t edges;
    // Lines a pulse raised, which their acknowledge lowers.
    uint8_t pulses;
    // Inputs acknowledged since their lines last rose.
    uint8_t acked;
    uint8_t elcr;
    uint8_t elcr_writable;
    uint8_t base;
    // The input with the lowest priority.
    uint8_t lowest;
    // The initialisation command word expected next, or 0.
    uint8_t init_step;
    bool icw4;
    bool single;
    bool read_isr;
    bool poll;
    bool special_mask;
    bool auto_eoi;
    bool rotate_auto_eoi;
    bool special_nested;
};

static struct chip chips[2];

// Inputs request while high: level-triggered ones for as long as that,
// edge-triggered ones from a rising edge on, as they must stay high until
// acknowledged.
static uint8_t irr(const struct chip *c) {
    return c->lines & (c->elcr | c->edges);
}

static unsigned int priority(const struct chip *c, unsigned int irq) {
    return (irq - c->lowest - 1) & 7;
}

// The input of highest priority among bits, or -1: the lowest bit set once
// they are rotated so that bit 0 is the input of highest priority.
static int highest(const struct chip *c, uint8_t bits) {
    if (bits == 0) {
        return -1;
    }
    unsigned int first = (c->lowest + 1) & 7;
    uint32_t rotated = ((uint32_t)bits >> first | (uint32_t)bits << (8 - first)) & 0xff;
    return (int)(((unsigned int)__builtin_ctz(rotated) + first) & 7);
}

// The input the chip interrupts for, or -1.
static int request(const struct chip *c) {
    int irq = highest(c, irr(c) & ~c->imr);
    if (irq < 0) {
        return -1;
    }
    uint8_t in_service = c->isr;
    if (c->special_mask) {
        in_service &= ~c->imr;
    }
    // In the special fully nested mode, the slave in service does not lock the
    // slave's further requests out.
    if (c == &chips[0] && c->special_nested && irq == ISA_IRQ_CASCADE) {
        in_service &= ~((uint32_t)1 << ISA_IRQ_CASCADE);
    }
    int current = highest(c, in_service);
    if (current >= 0 && priority(c, (unsigned int)current) <= priority(c, (unsigned int)irq)) {
        return -1;
    }
    return irq;
}

static void set_line(struct chip *c, unsigned int irq, bool level) {
    uint8_t mask = (uint32_t)1 << irq;
    if (level && (c->lines & mask) == 0) {
        c->edges |= mask;
        c->acked &= ~mask;
    }
    c->lines = level ? c->lines | mask : c->lines & ~mask;
}

static void update(void) {
    set_line(&chips[0], ISA_IRQ_CASCADE, request(&chips[1]) >= 0);
}

static void acknowledge(struct chip *c, unsigned int irq) {
    uint8_t mask = (uint32_t)1 << irq;
    c->edges &= ~mask;
    c->acked |= mask;
    if ((c->pulses & mask) != 0) {
        c->pulses &= ~mask;
        c->lines &= ~mask;
    }
    if (!c->auto_eoi) {
        c->isr |= mask;
    } else if (c->rotate_auto_eoi) {
        c->lowest = (uint8_t)irq;
    }
}

void pic_reset(void) {
    for (size_t i = 0; i < 2; i++) {
        chips[i] = (struct chip){ .imr = 0xff, .lowest = 7 };
    }
    chips[0].elcr_writable = ELCR_MASTER_WRITABLE;
    chips[1].elcr_writable = ELCR_SLAVE_WRITABLE;
}

static void command(struct chip *c, uint8_t value) {
    if ((value & ICW1) != 0) {
        c->init_step = 2;
        c->icw4 = (value & ICW1_IC4) != 0;
        c->single = (value & ICW1_SNGL) != 0;
        // What ICW1 resets, which the IS bits, a poll, and rotation in the
        // automatic EOI mode are not among (ICH10 datasheet 319973-003,
        // 5.8.2.1): edge-triggered inputs need a new edge.
        c->edges = 0;
        c->imr = 0;
        c->lowest = 7;
        c->read_isr = false;
        c->special_mask = false;
        if (!c->icw4) {
            c->auto_eoi = false;
            c->special_nested = false;
        }
        return;
    }
    if ((value & OCW3) != 0) {
        if ((value & OCW3_P) != 0) {
            c->poll = true;
        }
        if ((value & OCW3_RR) != 0) {
            c->read_isr = (value & OCW3_RIS) != 0;
        }
        if ((value & OCW3_ESMM) != 0) {
            c->special_mask = (value & OCW3_SMM) != 0;
        }
        return;
    }

    size_t level = value & 7;
    switch (value >> 5) {
        case OCW2_ROTATE_AEOI_CLEAR: {
            c->rotate_auto_eoi = false;
            break;
        }
        case OCW2_ROTATE_AEOI_SET: {
            c->rotate_auto_eoi = true;
            break;
        }
        case OCW2_EOI:
        case OCW2_ROTATE_EOI: {
            // A masked IS bit stays set in the special mask mode.
            int irq = highest(c, c->special_mask ? c->isr & ~c->imr : c->isr);
            if (irq >= 0) {
                c->isr &= ~((uint32_t)1 << irq);
                if (value >> 5 == OCW2_ROTATE_EOI) {
                    c->lowest = (uint8_t)irq;
                }
            }
            break;
        }
        case OCW2_SPECIFIC_EOI:
        case OCW2_ROTATE_SPECIFIC_EOI: {
            c->isr &= ~((uint32_t)1 << level);
            if (value >> 5 == OCW2_ROTATE_SPECIFIC_EOI) {
                c->lowest = (uint8_t)level;
            }
            break;
        }
        case OCW2_SET_PRIORITY: {
            c->lowest = (uint8_t)level;
            break;
        }
        default: {
            break;
        }
    }
}

static void data(struct chip *c, uint8_t value) {
    switch (c->init_step) {
        case 2: {
            c->base = value & 0xf8;
            if (!c->single) {
                c->init_step = 3;
            } else if (c->icw4) {
                c->init_step = 4;
            } else {
                c->init_step = 0;
            }
            break;
        }
        case 3: {
            // The cascade is fixed: the slave on the master's IRQ 2.
            c->init_step = c->icw4 ? 4 : 0;
            break;
        }
        case 4: {
            c->auto_eoi = (value & ICW4_AEOI) != 0;
            c->special_nested = (value & ICW4_SFNM) != 0;
            c->init_step = 0;
            break;
        }
        default: {
            c->imr = value;
            break;
        }
    }
}

static void elcr_write(struct chip *c, uint8_t value) {
    c->elcr = value & c->elcr_writable;
}

void pic_write(uint16_t port, uint8_t value) {
    switch (port) {
        case PIC_MASTER_CMD:
        case PIC_SLAVE_CMD: {
            command(&chips[port == PIC_SLAVE_CMD], value);
            break;
        }
        case PIC_MASTER_DATA:
        case PIC_SLAVE_DATA: {
            data(&chips[port == PIC_SLAVE_DATA], value);
            break;
        }
        case PIC_ELCR_MASTER:
        case PIC_ELCR_SLAVE: {
            elcr_write(&chips[port == PIC_ELCR_SLAVE], value);
            break;
        }
        default: {
            break;
        }
    }
    update();
}

uint8_t pic_read(uint16_t port) {
    uint8_t value = 0;
    switch (port) {
        case PIC_MASTER_CMD:
        case PIC_SLAVE_CMD: {
            struct chip *c = &chips[port == PIC_SLAVE_CMD];
            if (c->poll) {
                // An interrupt acknowledge, the slave's left for its own poll.
                c->poll = false;
                int irq = request(c);
                if (irq >= 0) {
                    acknowledge(c, (unsigned int)irq);
                    value = POLL_INTERRUPT | (uint8_t)irq;
                }
            } else {
                value = c->read_isr ? c->isr : irr(c);
            }
            break;
        }
        case PIC_MASTER_DATA:
        case PIC_SLAVE_DATA: {
            value = chips[port == PIC_SLAVE_DATA].imr;
            break;
        }
        case PIC_ELCR_MASTER:
        case PIC_ELCR_SLAVE: {
            value = chips[port == PIC_ELCR_SLAVE].elcr;
            break;
        }
        default: {
            break;
        }
    }
    update();
    return value;
}

void pic_set_irq(unsigned int irq, bool level) {
    set_line(&chips[irq >> 3], irq & 7, level);
    update();
}

bool pic_pulse_irq(unsigned int irq) {
    struct chip *c = &chips[irq >> 3];
    uint8_t mask = (uint32_t)1 << (irq & 7);
    bool before = pic_output();
    // A line an earlier pulse still holds falls first, as a counter's output
    // does between its ticks.
    bool fell = false;
    if ((c->pulses & mask) != 0) {
        c->lines &= ~mask;
        c->pulses &= ~mask;
        update();
        fell = !pic_output();
    }
    c->lines |= mask;
    c->edges |= mask;
    c->pulses |= mask;
    c->acked &= ~mask;
    update();
    return pic_output() && (!before || fell);
}

bool pic_output(void) {
    return request(&chips[0]) >= 0;
}

uint8_t pic_acknowledge(void) {
    struct chip *master = &chips[0];
    struct chip *slave = &chips[1];
    int irq = request(master);
    uint8_t vector;
    if (irq < 0) {
        // Nothing requests any more: the default IRQ 7, with no IS bit.
        vector = master->base + DEFAULT_IRQ;
    } else {
        acknowledge(master, (unsigned int)irq);
        if (irq == ISA_IRQ_CASCADE) {
            int slave_irq = request(slave);
            if (slave_irq < 0) {
                vector = slave->base + DEFAULT_IRQ;
            } else {
                acknowledge(slave, (unsigned int)slave_irq);
                vector = slave->base + (uint8_t)slave_irq;
            }
        } else {
            vector = master->base + (uint8_t)irq;
        }
    }
    update();
    return vector;
}

bool pic_in_service(unsigned int irq) {
    return ((chips[irq >> 3].isr >> (irq & 7)) & 1) != 0;
}

uint16_t pic_served(void) {
    uint32_t master = chips[0].acked & ~(uint32_t)chips[0].imr & ~(uint32_t)chips[0].isr;
    uint32_t slave = chips[1].acked & ~(uint32_t)chips[1].imr & ~(uint32_t)chips[1].isr;
    // The master's mask of the cascade masks every input of the slave.
    if ((chips[0].imr & ((uint32_t)1 << ISA_IRQ_CASCADE)) != 0) {
        slave = 0;
    }
    return (uint16_t)(master | slave << 8);
}

bool pic_level_triggered(unsigned int irq) {
    return ((chips[irq >> 3].elcr >> (irq & 7)) & 1) != 0;
}

uint16_t pic_elcr(void) {
    return (uint16_t)(chips[0].elcr | chips[1].elcr << 8);
}

bool pic_in_use(void) {
    return chips[0].imr != 0xff;
}
