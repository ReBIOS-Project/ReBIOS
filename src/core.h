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

#ifndef CORE_H
#define CORE_H

#include <stdnoreturn.h>
#include <handoff.h>

extern struct handoff *core_handoff;

// Opens the bridges above rebios.ini's legacy_io device to ISA ports, just
// before the legacy BIOS boots.
void pci_open_legacy_io(void);

// The hypervisor, which the loader calls once the firmware's boot services are
// gone, on the page tables it made.
noreturn void core_main(struct handoff *handoff);

#endif
