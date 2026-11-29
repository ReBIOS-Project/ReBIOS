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

#ifndef VIRT__KBC_AUX_H
#define VIRT__KBC_AUX_H

// The commands of PS/2 mice, as Andries Brouwer's Keyboard scancodes v1.2g has
// them.
#define KBC_AUX_SCALING_1_1 0xe6
#define KBC_AUX_SCALING_2_1 0xe7
#define KBC_AUX_RESOLUTION 0xe8
#define KBC_AUX_STATUS 0xe9
#define KBC_AUX_STREAM 0xea
#define KBC_AUX_READ_DATA 0xeb
#define KBC_AUX_WRAP_OFF 0xec
#define KBC_AUX_WRAP_ON 0xee
#define KBC_AUX_REMOTE 0xf0
#define KBC_AUX_IDENTIFY 0xf2
#define KBC_AUX_SAMPLE_RATE 0xf3
#define KBC_AUX_ENABLE 0xf4
#define KBC_AUX_DISABLE 0xf5
#define KBC_AUX_DEFAULTS 0xf6
#define KBC_AUX_RESEND 0xfe
#define KBC_AUX_RESET 0xff

#endif
