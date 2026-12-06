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
#include <virt/isa_dma.h>
#include <core.h>
#include <handoff.h>
#include <lib/log.h>
#include <lib/spinlock.h>
#include <sys/x86.h>
#include <virt/io.h>
#include <virt/vcpu.h>

// The PC/AT's two 8237s and their page registers, as the ICH10 has them
// (datasheet 319973-003, 13.2): every PC has them, but no device of the
// guest's does DMA through them, so their counts never run, no channel ever
// requests, and none reaches its terminal count.

// The first controller's registers, aliased 10h up, and the second's, one at
// each even port, aliased at the odd one after it (Table 13-2).
#define FIRST_BASE 0x00
#define FIRST_COUNT 0x20
#define SECOND_BASE 0xc0
#define SECOND_COUNT 0x20
#define REGISTER_MASK 0x0f
// The page registers, aliased 90h up, but at 92h, port 92h's.
#define PAGES_BASE 0x80
#define PAGES_COUNT 0x20
#define PAGES_ALIAS_SKIP 0x92

#define REG_COMMAND 0x08
#define REG_REQUEST 0x09
#define REG_SINGLE_MASK 0x0a
#define REG_MODE 0x0b
#define REG_CLEAR_FLIP_FLOP 0x0c
#define REG_MASTER_CLEAR 0x0d
#define REG_CLEAR_MASK 0x0e
#define REG_ALL_MASK 0x0f
#define CHANNEL_MASK 0x03
#define SINGLE_MASK_SET 0x04
#define ALL_MASK_BITS 0x0f
#define CHANNELS 4

struct controller {
    uint16_t address[CHANNELS];
    uint16_t count[CHANNELS];
    uint8_t mode[CHANNELS];
    uint8_t command;
    uint8_t mask;
    // The high byte of an address or count comes next.
    bool high;
};

static struct spinlock lock;
static struct controller controllers[2];
static uint8_t pages[16];

// isa_dma_slave: a channel of the first controller whose programming goes on
// to a PCI card's Distributed DMA slave channel (Intel's DDMA; ESS Solo-1
// data sheet SAM0090-012398, p. 31), which then does the transfers. Its
// registers are an 8237's of one channel: the address a dword at 0h, the count
// a word at 4h, the command and status at 8h, the mode at Bh, the master clear
// at Dh, the mask at Fh.
#define SLAVE_ADDRESS 0x0
#define SLAVE_COUNT 0x4
#define SLAVE_STATUS 0x8
#define SLAVE_MODE 0xb
#define SLAVE_MASTER_CLEAR 0xd
#define SLAVE_MASK 0xf
#define SLAVE_REQUESTS 0xf0
#define SLAVE_TERMINALS 0x0f
#define STATUS_REQUEST_SHIFT 4
#define MODE_CHANNEL 0x03
#define NO_SLAVE 0xff

static uint16_t slave_port;
static uint8_t slave_channel = NO_SLAVE;
// The current address or count read from the slave at a low byte's read, whose
// high byte the next read returns.
static uint16_t slave_latch;

// The page register of each of the first controller's channels: 87h, 83h, 81h
// and 82h.
static const uint8_t channel_pages[CHANNELS] = { 0x7, 0x3, 0x1, 0x2 };

static bool slave_has(const struct controller *c, uint8_t channel) {
    return c == &controllers[0] && channel == slave_channel;
}

static void slave_address(void) {
    struct controller *c = &controllers[0];
    outl(
        slave_port + SLAVE_ADDRESS,
        (uint32_t)pages[channel_pages[slave_channel]] << 16 | c->address[slave_channel]
    );
}

static void slave_mask(void) {
    outb(slave_port + SLAVE_MASK, (uint8_t)(controllers[0].mask >> slave_channel & 1));
}

// A master clear leaves the slave's command register 0, as the 8237's: the
// guest's command writes are not passed on, as a DDMA slave takes some of
// its bits otherwise (the Solo-1 transfers nothing with its bit 2 set).
static void slave_master_clear(void) {
    outb(slave_port + SLAVE_MASTER_CLEAR, 0);
    slave_mask();
}

static void master_clear(struct controller *c) {
    c->command = 0;
    c->high = false;
    c->mask = ALL_MASK_BITS;
}

static uint8_t controller_read(struct controller *c, uint8_t reg) {
    if (reg < REG_COMMAND && slave_has(c, reg / 2)) {
        // The slave's current address and count, which its transfers move.
        if (!c->high) {
            slave_latch = (reg & 1) != 0 ? inw(slave_port + SLAVE_COUNT)
                                         : (uint16_t)inl(slave_port + SLAVE_ADDRESS);
        }
        uint8_t byte = (uint8_t)(c->high ? slave_latch >> 8 : slave_latch);
        c->high = !c->high;
        return byte;
    }
    if (reg < REG_COMMAND) {
        uint16_t *word = (reg & 1) != 0 ? &c->count[reg / 2] : &c->address[reg / 2];
        uint8_t byte = (uint8_t)(c->high ? *word >> 8 : *word);
        c->high = !c->high;
        return byte;
    }
    switch (reg) {
        case REG_COMMAND: {
            // The status: nothing requested, nothing at its terminal count,
            // but on the slave's channel, as the slave has it.
            if (c != &controllers[0] || slave_channel == NO_SLAVE) {
                return 0;
            }
            uint8_t status = inb(slave_port + SLAVE_STATUS);
            uint8_t bit = (uint8_t)(1 << slave_channel);
            return (uint8_t)(((status & SLAVE_TERMINALS) != 0 ? bit : 0)
                | ((status & SLAVE_REQUESTS) != 0 ? bit << STATUS_REQUEST_SHIFT : 0));
        }
        case REG_ALL_MASK: {
            return c->mask;
        }
        default: {
            return 0xff;
        }
    }
}

static void controller_write(struct controller *c, uint8_t reg, uint8_t value) {
    if (reg < REG_COMMAND) {
        uint16_t *word = (reg & 1) != 0 ? &c->count[reg / 2] : &c->address[reg / 2];
        if (c->high) {
            *word = (uint16_t)((*word & 0x00ff) | (uint16_t)value << 8);
        } else {
            *word = (uint16_t)((*word & 0xff00) | value);
        }
        c->high = !c->high;
        if (slave_has(c, reg / 2)) {
            if ((reg & 1) != 0) {
                outw(slave_port + SLAVE_COUNT, *word);
            } else {
                slave_address();
            }
        }
        return;
    }
    switch (reg) {
        case REG_COMMAND: {
            c->command = value;
            break;
        }
        case REG_SINGLE_MASK: {
            uint8_t bit = (uint8_t)(1 << (value & CHANNEL_MASK));
            c->mask = (value & SINGLE_MASK_SET) != 0 ? c->mask | bit : c->mask & (uint8_t)~bit;
            break;
        }
        case REG_MODE: {
            c->mode[value & CHANNEL_MASK] = value;
            if (slave_has(c, value & CHANNEL_MASK)) {
                // The slave has one channel: its number is no part of the mode.
                outb(slave_port + SLAVE_MODE, (uint8_t)(value & ~MODE_CHANNEL));
            }
            break;
        }
        case REG_CLEAR_FLIP_FLOP: {
            c->high = false;
            break;
        }
        case REG_MASTER_CLEAR: {
            master_clear(c);
            if (c == &controllers[0] && slave_channel != NO_SLAVE) {
                slave_master_clear();
            }
            break;
        }
        case REG_CLEAR_MASK: {
            c->mask = 0;
            break;
        }
        case REG_ALL_MASK: {
            c->mask = value & ALL_MASK_BITS;
            break;
        }
        default: {
            // The request register, whose requests nothing serves.
            break;
        }
    }
    if ((reg == REG_SINGLE_MASK || reg == REG_CLEAR_MASK || reg == REG_ALL_MASK)
     && c == &controllers[0] && slave_channel != NO_SLAVE) {
        slave_mask();
    }
}

static void controller_access(
    struct vcpu *v,
    void *ctx,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    (void)v;
    (void)size;
    struct controller *c = ctx;
    // The second controller's registers are a port apart.
    uint8_t reg = c == &controllers[0] ? offset & REGISTER_MASK : (offset >> 1) & REGISTER_MASK;
    spinlock_acquire(&lock);
    if (in) {
        *value = (*value & ~(uint32_t)0xff) | controller_read(c, reg);
    } else {
        controller_write(c, reg, (uint8_t)*value);
    }
    spinlock_release(&lock);
}

static void pages_access(
    struct vcpu *v,
    void *ctx,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    (void)v;
    (void)size;
    uint16_t first = (uint16_t)(uintptr_t)ctx;
    uint8_t page = (uint8_t)((first + offset) & REGISTER_MASK);
    spinlock_acquire(&lock);
    if (in) {
        *value = (*value & ~(uint32_t)0xff) | pages[page];
    } else {
        pages[page] = (uint8_t)*value;
        if (slave_channel != NO_SLAVE && page == channel_pages[slave_channel]) {
            slave_address();
        }
    }
    spinlock_release(&lock);
}

void isa_dma_wake(void) {
    spinlock_acquire(&lock);
    master_clear(&controllers[0]);
    master_clear(&controllers[1]);
    if (slave_channel != NO_SLAVE) {
        slave_master_clear();
    }
    spinlock_release(&lock);
}

void isa_dma_init(void) {
    master_clear(&controllers[0]);
    master_clear(&controllers[1]);

    const struct handoff_config *config = &core_handoff->config;
    if (config->isa_dma_slave_specified) {
        slave_port = config->isa_dma_slave_port;
        slave_channel = config->isa_dma_slave_channel;
        slave_master_clear();
        printf(
            "isa_dma_slave: DMA channel %u goes to the DDMA slave at %#x\n",
            (unsigned)slave_channel, (unsigned)slave_port
        );
    }

    struct io_handler first = {
        FIRST_BASE, FIRST_COUNT, controller_access, &controllers[0], true
    };
    io_register(&first);
    struct io_handler second = {
        SECOND_BASE, SECOND_COUNT, controller_access, &controllers[1], true
    };
    io_register(&second);
    struct io_handler low_pages = {
        PAGES_BASE, PAGES_ALIAS_SKIP - PAGES_BASE, pages_access, (void *)(uintptr_t)PAGES_BASE,
        true
    };
    io_register(&low_pages);
    struct io_handler high_pages = {
        PAGES_ALIAS_SKIP + 1, PAGES_BASE + PAGES_COUNT - PAGES_ALIAS_SKIP - 1, pages_access,
        (void *)(uintptr_t)(PAGES_ALIAS_SKIP + 1), true
    };
    io_register(&high_pages);
}
