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

#ifndef LOADER__OPROM_H
#define LOADER__OPROM_H

// Fills loader_handoff->pci_roms and pci_rom_count. Needs video_init() to have
// run.
void oprom_collect(void);

// Stops the UEFI drivers that manage the functions whose legacy images the
// guest runs, so that each image finds its device as no driver left it, its
// decoding kept. Just before ExitBootServices(), once nothing reads through
// them.
void oprom_exit_boot_services(void);

#endif
