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

#ifndef LOADER__CONFIG_H
#define LOADER__CONFIG_H

#include <stdbool.h>
#include <stdint.h>
#include <handoff.h>

#define CONFIG_VGABIOS_MAX 256
#define CONFIG_BOOT_DRIVE_MAX 256

struct config {
    bool serial;
    uint16_t serial_port;
    uint32_t serial_baud;
    bool verbose;
    // NUL-terminated, empty when unset.
    uint16_t vgabios[CONFIG_VGABIOS_MAX];
    bool vga_specified;
    struct handoff_pci_address vga_device;
    // One of the HANDOFF_VGA_EMULATION_* and HANDOFF_VGA_SCALING_* values.
    uint8_t vga_emulation;
    uint8_t vga_scaling;
    uint8_t vga_scale;
    // One of the HANDOFF_VGA_FILTER_* values.
    uint8_t vga_filter;
    bool profile;
    bool cpuid_limit;
    bool igpu_stolen_remap;
    bool legacy_usb;
    // One of the HANDOFF_SAVE_LOG_* values.
    uint8_t save_log;
    bool save_acpi;
    bool pci_high_windows;
    bool hpet;
    // NUL-terminated: "self", "auto", or a drive's device path or part of its
    // model; empty when unset, which is "self".
    char boot_drive[CONFIG_BOOT_DRIVE_MAX];
    // The ISA IRQs PCI interrupts may go to, in order; none: the defaults.
    size_t pci_irq_count;
    uint8_t pci_irqs[HANDOFF_MAX_PCI_IRQS];
    bool legacy_io_specified;
    struct handoff_pci_address legacy_io_device;
    size_t legacy_port_count;
    struct {
        uint16_t first;
        uint16_t last;
    } legacy_ports[HANDOFF_MAX_LEGACY_PORTS];
    bool isa_dma_slave_specified;
    uint8_t isa_dma_slave_channel;
    uint16_t isa_dma_slave_port;
};

// The configuration in effect, filled in by config_load().
extern struct config config;

// Sets the defaults, then applies the first configuration source found.
void config_load(void);

// Copies what the core needs into the handoff.
void config_to_handoff(struct handoff_config *out);

#endif
