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

#ifndef VIRT__PCI_QUIRKS_H
#define VIRT__PCI_QUIRKS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Takes over the other ways some devices give their configuration space and
// MSI-X table, so that the guest finds there what the configuration ports and
// the table show it: the copies of it among the registers of NVIDIA's, AMD's,
// and S3's GPUs, what these and Intel's tell of their BARs' addresses besides,
// and the RTL8168's window onto its MSI-X table. Of every such device, whether
// or not its VBIOS runs. Needs pci_virt_init() and vga_init().
void pci_quirks_init(void);

// Carries out the guest's access to legacy VGA ports that reach a device's own
// VGA, where that tells of its configuration space there: false where it does
// not, the access being the caller's to make. value is in and out.
bool pci_quirks_vga(uint16_t port, size_t size, bool in, uint32_t *value);

// Carries out the guest's access to a page of the legacy VGA window that a
// card's registers take: what it reads.
uint64_t pci_quirks_window(uint64_t address, size_t size, bool write, uint64_t value);

#endif
