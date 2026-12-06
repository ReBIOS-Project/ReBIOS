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

#ifndef VIRT__PIC_H
#define VIRT__PIC_H

#include <stdbool.h>
#include <stdint.h>

// A cascaded pair of 8259A interrupt controllers with the PC's edge/level
// control registers, as a model the caller serialises.

#define PIC_MASTER_CMD 0x20
#define PIC_MASTER_DATA 0x21
#define PIC_SLAVE_CMD 0xa0
#define PIC_SLAVE_DATA 0xa1
#define PIC_ELCR_MASTER 0x4d0
#define PIC_ELCR_SLAVE 0x4d1

void pic_reset(void);
void pic_write(uint16_t port, uint8_t value);
uint8_t pic_read(uint16_t port);

// The level of an IRQ line.
void pic_set_irq(unsigned int irq, bool level);
// An edge on an IRQ line, which stays high until acknowledged, as the 8259A
// needs, and whether the master's INT output rose for it.
bool pic_pulse_irq(unsigned int irq);

// Whether the master's INT output is asserted, and the interrupt acknowledge
// that answers it: the vector, IRQ 7's when nothing requests.
bool pic_output(void);
uint8_t pic_acknowledge(void);

bool pic_in_service(unsigned int irq);
// The inputs whose requests software is done with: acknowledged since their
// lines last rose, then unmasked and out of service. The slave's are in the
// upper byte.
uint16_t pic_served(void);
// Whether the ELCR makes an input level-triggered.
bool pic_level_triggered(unsigned int irq);
// Both 8259s' ELCRs, the slave's in the upper byte.
uint16_t pic_elcr(void);
// Whether software has unmasked any of the master's inputs since it last
// masked them all.
bool pic_in_use(void);

#endif
