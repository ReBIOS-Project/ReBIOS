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

#ifndef VIRT__KBC_TOUCHPAD_H
#define VIRT__KBC_TOUCHPAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define KBC_TOUCHPAD_TRACKPOINT_SIZE 6

// A byte that the guest sends the chipset's mouse, a command or an argument of
// one. What the guest asks it, and what it answers, tell what it is, and so
// how another mouse's packets can share its stream.
void kbc_touchpad_command(uint8_t byte);

// Whether the byte that comes is an argument of a vendor's command, whatever
// its value.
bool kbc_touchpad_argument_due(void);

// A byte of the mouse's answer to a command.
void kbc_touchpad_answer(uint8_t byte);

// How many bytes the packet with the first byte has, standard for a mouse's. A
// byte after a pause is certainly one's first.
size_t kbc_touchpad_packet(uint8_t first, bool after_pause, size_t standard);

// The byte at index in that packet, with the other mouse's buttons in it too.
uint8_t kbc_touchpad_merge(uint8_t byte, size_t index, uint8_t buttons);

// The buttons that the mouse's last packet had pressed.
uint8_t kbc_touchpad_buttons(void);

// Whether the guest can tell another mouse's packets between the mouse's own.
bool kbc_touchpad_shares(void);

// Whether another mouse's movement goes in packets of the touchpad's
// trackpoint.
bool kbc_touchpad_trackpoint(void);

// Such a packet, with the buttons pressed and as much of the movement, up for
// the y axis, as it has room for, which is taken from what it was.
void kbc_touchpad_trackpoint_packet(
    int32_t *dx,
    int32_t *dy,
    uint8_t buttons,
    uint8_t *packet
);

// Whether another mouse's packets may only come after a pause, as the mouse's
// own may hold other devices' inside them.
bool kbc_touchpad_after_pause_only(void);

// The mouse starts over, as after S3.
void kbc_touchpad_reset(void);

// The mouse announced itself, as when another was plugged in.
void kbc_touchpad_announced(void);

#endif
