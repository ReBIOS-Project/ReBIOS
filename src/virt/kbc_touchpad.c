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

// Parts of this file are derived from Linux 7.3.8's alps.c and elantech.c, in
// drivers/input/mouse/, which tell ALPS's and Elantech's touchpads apart:
//
// Copyright (c) 2003 Neil Brown <neilb@cse.unsw.edu.au>
// Copyright (c) 2003-2005 Peter Osterlund <petero2@telia.com>
// Copyright (c) 2004 Dmitry Torokhov <dtor@mail.ru>
// Copyright (c) 2005 Vojtech Pavlik <vojtech@suse.cz>
// Copyright (c) 2009 Sebastian Kapfer <sebastian_kapfer@gmx.net>
// Copyright (C) 2007-2009 Arjan Opmeer <arjan@opmeer.net>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <virt/kbc_touchpad.h>
#include <hw/i8042.h>
#include <lib/util.h>
#include <memory.h>
#include <virt/kbc_aux.h>

// A mouse, or a touchpad not told from one.
#define KIND_MOUSE 0
#define KIND_SYNAPTICS 1
#define KIND_ALPS 2
#define KIND_ELANTECH 3
// Another touchpad whose driver takes no mouse's packets between the
// touchpad's own in its vendor's mode.
#define KIND_OTHER 4

#define FORMAT_MOUSE 0
#define FORMAT_SYNAPTICS 1
#define FORMAT_ELANTECH 2
#define FORMAT_OTHER 3

// The buttons in a mouse's packet, and in both halves of Synaptics' absolute
// ones.
#define BUTTONS 0x07
#define SYNAPTICS_BUTTONS 0x03
// The overflow bits of a mouse's packet, which tell the halves of Synaptics'
// absolute ones apart.
#define MARKS 0xc0
#define SYNAPTICS_FIRST_HALF 0x80
#define SYNAPTICS_SIZE 6
#define HALF_SIZE 3

// Synaptics' special commands: four resolutions encode a byte, which a status
// command after them takes for a query, and a sample rate of 20 for the mode
// byte (Synaptics' PS/2 TouchPad Interfacing Guide 511-000275-01 Rev. B, 4.3
// and 4.4). Elantech's queries have the same form, or, for its newer
// touchpads, that of a command that mice do not know with the query as its
// argument, which FocalTech's touchpads are put in their own mode with too.
#define SLICES 4
#define SYNAPTICS_MODE_RATE 20
#define SYNAPTICS_MODE_ABSOLUTE 0x80
#define SYNAPTICS_ANSWER 0x47
#define CUSTOM_COMMAND 0xf8
#define ELANTECH_VERSION_QUERY 0x01
#define ELANTECH_CAPABILITIES_QUERY 0x02
#define ELANTECH_HAS_TRACKPOINT 0x80
// The versions of Elantech's firmware whose packets have 4 bytes, rather than
// 6.
#define ELANTECH_OLD_VERSION_END 0x020030
#define ELANTECH_OLD_VERSION 0x020600
// The part of the version that tells the generations of 6-byte packets apart,
// the first whose drivers know a trackpoint's, and what keeps its drivers from
// that.
#define ELANTECH_BODY(version) ((version) >> 16 & 0x0f)
#define ELANTECH_BODY_3 5
#define ELANTECH_CRC 0x4000
// The bytes of a trackpoint's packet, with the signs of its movement in the
// first, and their opposites in those after it.
#define TRACKPOINT_MOVE_MAX 127
#define TRACKPOINT_LEFT 0x10
#define TRACKPOINT_DOWN 0x20
#define TRACKPOINT_OPPOSITE 0x80
#define TRACKPOINT_MARK_AT 3
#define TRACKPOINT_MARK_MASK 0x0f
#define TRACKPOINT_MARK 0x06
#define TRACKPOINT_MARK_LEFT 0x10
#define TRACKPOINT_MARK_DOWN 0x20
// The answer to Cypress's query for its ID.
#define CYPRESS_ID_FIRST 0x33
#define CYPRESS_ID_SECOND 0xcc

// How often in a row a driver sends a scaling or wrap command, and a disable
// command, to put a touchpad in a mode of its vendor's or to ask what it is,
// where a mouse's driver sends it once.
#define KNOCKS 3
#define DISABLE_KNOCKS 4
// The acknowledgement and the three bytes of a status command's answer.
#define STATUS_SIZE 4

// Linux 7.3.8's alps_model_data: the E7 report, and what a packet's first byte
// is under a mask.
struct alps_model {
    uint8_t e7[3];
    uint8_t first;
    uint8_t mask;
    // The model's packets may have another device's 3-byte ones inside.
    bool interleaved;
};

static const struct alps_model alps_models[] = {
    { { 0x20, 0x02, 0x0e }, 0xf8, 0xf8, false },
    { { 0x22, 0x02, 0x0a }, 0xf8, 0xf8, false },
    { { 0x22, 0x02, 0x14 }, 0xff, 0xff, false },
    { { 0x32, 0x02, 0x14 }, 0xf8, 0xf8, false },
    { { 0x33, 0x02, 0x0a }, 0x88, 0xf8, false },
    { { 0x52, 0x01, 0x14 }, 0xff, 0xff, true },
    { { 0x53, 0x02, 0x0a }, 0xf8, 0xf8, false },
    { { 0x53, 0x02, 0x14 }, 0xf8, 0xf8, false },
    { { 0x60, 0x03, 0xc8 }, 0xf8, 0xf8, false },
    { { 0x62, 0x02, 0x14 }, 0xcf, 0xcf, true },
    { { 0x63, 0x02, 0x0a }, 0xf8, 0xf8, false },
    { { 0x63, 0x02, 0x14 }, 0xf8, 0xf8, false },
    { { 0x63, 0x02, 0x28 }, 0xf8, 0xf8, false },
    { { 0x63, 0x02, 0x3c }, 0x8f, 0x8f, false },
    { { 0x63, 0x02, 0x50 }, 0xef, 0xef, false },
    { { 0x63, 0x02, 0x64 }, 0xf8, 0xf8, false },
    { { 0x63, 0x03, 0xc8 }, 0xf8, 0xf8, false },
    { { 0x73, 0x00, 0x0a }, 0xf8, 0xf8, false },
    { { 0x73, 0x00, 0x14 }, 0xff, 0xff, false },
    { { 0x73, 0x02, 0x0a }, 0xf8, 0xf8, false },
    { { 0x73, 0x02, 0x14 }, 0xf8, 0xf8, false },
    { { 0x73, 0x02, 0x50 }, 0xcf, 0xcf, false }
};

static int kind;
static int format;
static bool alps_interleaved;
static size_t alps_size;
static uint8_t alps_first;
static uint8_t alps_mask;
static bool elantech_knock;
static uint32_t elantech_version;
static bool elantech_trackpoint;
static uint8_t elantech_first;
static uint8_t e7_report[3];

// Synaptics' absolute mode, and the overflow bits its packets begin with.
static bool absolute;
static uint8_t synaptics_start = SYNAPTICS_FIRST_HALF;

// The command that takes the byte to come as its argument, or 0, the command
// before and how often in a row it came, and the resolutions in a row.
static uint8_t argument_of;
static uint8_t repeated;
static size_t repeats;
static uint8_t sliced;
static size_t slices;
static bool wrapped;
static bool knocked;
// The last packet after a pause began with an overflow, as a mouse's rarely
// does, which barely starts to move then.
static bool odd_start;

// The status command whose answer comes.
static bool status_due;
static uint8_t status_knock;
static bool status_sliced;
static uint8_t status_query;
static uint8_t status[STATUS_SIZE];
static size_t status_count;

static uint8_t buttons_held;
static uint8_t buttons_toggled;

static void alps_found(uint8_t first, uint8_t mask, size_t size, bool interleaved) {
    kind = KIND_ALPS;
    alps_interleaved = interleaved;
    alps_first = first;
    alps_mask = mask;
    alps_size = size;
}

// Linux 7.3.8's alps_identify(), from the reports after three 2:1 scaling
// commands and after three wrap commands, the latter all zeroes until it
// comes. A mouse's packets cannot be told from protocol 8's, and protocol 9 is
// one that Linux does not support.
static void alps_identify(const uint8_t *e7, const uint8_t *ec) {
    for (size_t i = 0; i < ARRAY_COUNT(alps_models); i++) {
        if (memcmp(e7, alps_models[i].e7, sizeof(alps_models[i].e7)) == 0) {
            alps_found(alps_models[i].first, alps_models[i].mask, 6, alps_models[i].interleaved);
            return;
        }
    }
    bool e7_73_03 = e7[0] == 0x73 && e7[1] == 0x03;
    uint8_t high = ec[1] & 0xf0;
    if (e7[0] == 0x73 && e7[1] == 0x02 && e7[2] == 0x64 && ec[2] == 0x8a) {
        alps_found(0x8f, 0x8f, 8, false);
    } else if (e7_73_03 && e7[2] == 0x50 && ec[0] == 0x73 && (ec[1] == 0x01 || ec[1] == 0x02)) {
        alps_found(0xc8, 0xd8, 6, false);
    } else if (ec[0] == 0x88 && (high == 0xb0 || high == 0xc0)) {
        alps_found(0x48, 0x48, 6, false);
    } else if (ec[0] == 0x88
            && (ec[1] == 0x08 || (ec[1] == 0x07 && ec[2] >= 0x90 && ec[2] <= 0x9d))) {
        alps_found(0x8f, 0x8f, 6, false);
    } else if (e7_73_03 && (e7[2] == 0x14 || e7[2] == 0x28 || e7[2] == 0xc8)) {
        kind = KIND_OTHER;
    }
}

// Linux 7.3.8's elantech_is_signature_valid(): mice that answer the knock too,
// such as Logitech's, answer with their sample rate.
static bool elantech_version_valid(const uint8_t *version) {
    static const uint8_t rates[] = { 200, 100, 80, 60, 40, 20, 10 };
    if (version[0] == 0) {
        return false;
    }
    if (version[1] == 0) {
        return true;
    }
    if ((version[0] & 0x0f) >= 0x06 && (version[1] & 0xaf) == 0x0f && version[2] < 40) {
        return true;
    }
    for (size_t i = 0; i < sizeof(rates); i++) {
        if (version[2] == rates[i]) {
            return false;
        }
    }
    return true;
}

static size_t elantech_size(void) {
    bool old = elantech_version < ELANTECH_OLD_VERSION_END
            || elantech_version == ELANTECH_OLD_VERSION;
    return old ? 4 : 6;
}

// What the answer to a status command after the guest's queries tells.
static void identify(const uint8_t *report) {
    static const uint8_t no_report[3] = { 0 };
    if (status_sliced) {
        if (elantech_knock && status_query == ELANTECH_VERSION_QUERY
         && elantech_version_valid(report)) {
            kind = KIND_ELANTECH;
            elantech_trackpoint = false;
            elantech_version = (uint32_t)report[0] << 16 | (uint32_t)report[1] << 8 | report[2];
        } else if (kind == KIND_ELANTECH && status_query == ELANTECH_CAPABILITIES_QUERY) {
            // Linux 7.3.8's elantech_packet_check_v3() and _v4().
            uint32_t body = ELANTECH_BODY(elantech_version);
            bool known = body > ELANTECH_BODY_3
                      || (body == ELANTECH_BODY_3 && (elantech_version & ELANTECH_CRC) == 0);
            elantech_trackpoint = known && (report[0] & ELANTECH_HAS_TRACKPOINT) != 0;
        } else if (report[1] == SYNAPTICS_ANSWER) {
            kind = KIND_SYNAPTICS;
        } else if (report[0] == CYPRESS_ID_FIRST && report[1] == CYPRESS_ID_SECOND) {
            kind = KIND_OTHER;
        }
        return;
    }
    switch (status_knock) {
        case KBC_AUX_SCALING_1_1: {
            elantech_knock = report[0] == 0x3c && report[1] == 0x03
                          && (report[2] == 0xc8 || report[2] == 0x00);
            break;
        }
        case KBC_AUX_SCALING_2_1: {
            memcpy(e7_report, report, sizeof(e7_report));
            alps_identify(e7_report, no_report);
            break;
        }
        case KBC_AUX_WRAP_OFF: {
            alps_identify(e7_report, report);
            break;
        }
        default: {
            break;
        }
    }
}

static void argument(uint8_t command, uint8_t byte) {
    if (command == KBC_AUX_RESOLUTION) {
        sliced = (uint8_t)(sliced << 2 | (byte & 3));
        slices++;
        knocked = knocked || slices >= SLICES;
        return;
    }
    if (command == CUSTOM_COMMAND) {
        sliced = byte;
        slices = SLICES;
        knocked = true;
        kind = kind == KIND_MOUSE ? KIND_OTHER : kind;
        return;
    }
    if (kind == KIND_SYNAPTICS && byte == SYNAPTICS_MODE_RATE && slices >= SLICES) {
        absolute = (sliced & SYNAPTICS_MODE_ABSOLUTE) != 0;
        synaptics_start = SYNAPTICS_FIRST_HALF;
    }
    slices = 0;
}

bool kbc_touchpad_argument_due(void) {
    return argument_of == CUSTOM_COMMAND;
}

void kbc_touchpad_command(uint8_t byte) {
    if (wrapped && byte != KBC_AUX_WRAP_OFF && byte != KBC_AUX_RESET) {
        return;
    }
    uint8_t command = argument_of;
    argument_of = 0;
    status_due = false;
    // Arguments are lower than any command, but for vendors'.
    if (command != 0 && (byte < KBC_AUX_SCALING_1_1 || command == CUSTOM_COMMAND)) {
        argument(command, byte);
        return;
    }
    if (byte == KBC_AUX_STATUS) {
        status_due = true;
        status_count = 0;
        status_knock = repeats >= KNOCKS ? repeated : 0;
        status_sliced = slices >= SLICES;
        status_query = sliced;
    }
    repeats = byte == repeated ? repeats + 1 : 1;
    repeated = byte;
    bool knock = byte == KBC_AUX_SCALING_1_1 || byte == KBC_AUX_SCALING_2_1
              || byte == KBC_AUX_WRAP_OFF;
    knocked = knocked || (knock && repeats >= KNOCKS)
           || (byte == KBC_AUX_DISABLE && repeats >= DISABLE_KNOCKS);
    switch (byte) {
        case KBC_AUX_RESOLUTION:
        case KBC_AUX_SAMPLE_RATE: {
            argument_of = byte;
            return;
        }
        case CUSTOM_COMMAND: {
            argument_of = byte;
            break;
        }
        case KBC_AUX_WRAP_ON: {
            wrapped = true;
            break;
        }
        case KBC_AUX_WRAP_OFF: {
            wrapped = false;
            break;
        }
        case KBC_AUX_DEFAULTS:
        case KBC_AUX_RESET: {
            kbc_touchpad_reset();
            break;
        }
        default: {
            break;
        }
    }
    slices = 0;
}

void kbc_touchpad_answer(uint8_t byte) {
    if (!status_due) {
        // It does not take the command, and so no argument.
        argument_of = byte == I8042_DEVICE_ACK ? argument_of : 0;
        return;
    }
    status[status_count++] = byte;
    if (status_count == 1 && byte != I8042_DEVICE_ACK) {
        status_due = false;
    } else if (status_count == STATUS_SIZE) {
        status_due = false;
        identify(&status[1]);
    }
}

size_t kbc_touchpad_packet(uint8_t first, bool after_pause, size_t standard) {
    uint8_t marks = first & MARKS;
    format = FORMAT_MOUSE;
    switch (kind) {
        case KIND_SYNAPTICS: {
            if (!absolute || marks == 0) {
                return standard;
            }
            if (after_pause) {
                synaptics_start = marks;
            }
            // One that begins as a second half is one.
            format = marks == synaptics_start ? FORMAT_SYNAPTICS : FORMAT_OTHER;
            return format == FORMAT_SYNAPTICS ? SYNAPTICS_SIZE : HALF_SIZE;
        }
        case KIND_ALPS: {
            bool own = (first & alps_mask) == alps_first;
            if (!own && (after_pause || !alps_interleaved)) {
                return standard;
            }
            // Where it is not known to be, it may be the rest of one.
            format = FORMAT_OTHER;
            buttons_held = 0;
            return own ? alps_size : standard;
        }
        case KIND_ELANTECH: {
            if (!knocked) {
                return standard;
            }
            format = FORMAT_ELANTECH;
            return elantech_size();
        }
        case KIND_OTHER: {
            if (!knocked) {
                return standard;
            }
            format = FORMAT_OTHER;
            buttons_held = 0;
            return standard;
        }
        default: {
            if (after_pause) {
                odd_start = marks != 0;
            }
            if (!kbc_touchpad_shares()) {
                format = FORMAT_OTHER;
                buttons_held = 0;
            }
            return standard;
        }
    }
}

uint8_t kbc_touchpad_merge(uint8_t byte, size_t index, uint8_t buttons) {
    switch (format) {
        case FORMAT_MOUSE: {
            if (index != 0) {
                return byte;
            }
            buttons_held = byte & BUTTONS;
            return byte | (buttons & BUTTONS);
        }
        case FORMAT_SYNAPTICS: {
            // Both halves have the buttons, alike but for what else their
            // difference tells, which stays.
            if (index == 0) {
                buttons_held = byte & SYNAPTICS_BUTTONS;
                buttons_toggled = (uint8_t)(buttons & ~byte & SYNAPTICS_BUTTONS);
            }
            return index == 0 || index == HALF_SIZE ? byte ^ buttons_toggled : byte;
        }
        case FORMAT_ELANTECH: {
            // A packet is known as the trackpoint's once its buttons are past.
            if (index == 0) {
                elantech_first = byte;
            } else if (index == TRACKPOINT_MARK_AT && kbc_touchpad_trackpoint()
                    && (byte & TRACKPOINT_MARK_MASK) == TRACKPOINT_MARK) {
                buttons_held = elantech_first & BUTTONS;
            }
            return byte;
        }
        default: {
            return byte;
        }
    }
}

uint8_t kbc_touchpad_buttons(void) {
    return buttons_held;
}

bool kbc_touchpad_shares(void) {
    if (kind == KIND_SYNAPTICS || kind == KIND_ALPS) {
        return true;
    }
    if (kind == KIND_ELANTECH) {
        return !knocked || kbc_touchpad_trackpoint();
    }
    return !knocked || (kind == KIND_MOUSE && !odd_start);
}

bool kbc_touchpad_trackpoint(void) {
    return kind == KIND_ELANTECH && elantech_trackpoint && knocked;
}

static int32_t trackpoint_move(int32_t *move) {
    int32_t part = *move;
    if (part > TRACKPOINT_MOVE_MAX) {
        part = TRACKPOINT_MOVE_MAX;
    } else if (part < -TRACKPOINT_MOVE_MAX) {
        part = -TRACKPOINT_MOVE_MAX;
    }
    *move -= part;
    return part;
}

// As Linux 7.3.8's elantech_report_trackpoint() reads it.
void kbc_touchpad_trackpoint_packet(
    int32_t *dx,
    int32_t *dy,
    uint8_t buttons,
    uint8_t *packet
) {
    int32_t x = trackpoint_move(dx);
    int32_t y = trackpoint_move(dy);
    bool left = x < 0;
    bool down = y < 0;
    packet[0] = (uint8_t)((buttons & BUTTONS) | (left ? TRACKPOINT_LEFT : 0)
                        | (down ? TRACKPOINT_DOWN : 0));
    packet[1] = left ? 0 : TRACKPOINT_OPPOSITE;
    packet[2] = down ? 0 : TRACKPOINT_OPPOSITE;
    packet[TRACKPOINT_MARK_AT] = (uint8_t)(TRACKPOINT_MARK | (left ? 0 : TRACKPOINT_MARK_LEFT)
                                         | (down ? 0 : TRACKPOINT_MARK_DOWN));
    packet[4] = (uint8_t)x;
    packet[5] = (uint8_t)y;
}

bool kbc_touchpad_after_pause_only(void) {
    return kind == KIND_ALPS && alps_interleaved;
}

void kbc_touchpad_reset(void) {
    absolute = false;
    argument_of = 0;
    wrapped = false;
    knocked = false;
    odd_start = false;
    status_due = false;
    buttons_held = 0;
}

void kbc_touchpad_announced(void) {
    kbc_touchpad_reset();
    kind = KIND_MOUSE;
}
