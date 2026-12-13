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

#ifndef VIRT__PCI_VIRT_H
#define VIRT__PCI_VIRT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <hw/pci_cfg.h>
#include <virt/mmio.h>

struct cpu;
struct pci_enum_function;

// Takes the guest's configuration space accesses over, through ports CF8h and
// CFCh and through the configuration space window where the plan puts it,
// gives the guest the plan's buses, ports, BARs, and bridge windows, the BARs
// mapped onto the host's. Needs layout_init().
void pci_virt_init(void);
// Refuses a processor started after the boot processor that does not reach all
// of the guest's memory, as laid out by the boot processor's, and keeps the
// guest's BARs to what every processor reaches.
void pci_virt_cpu_init(const struct cpu *cpu);
// Sends the legacy VGA ranges where the guest's PCI configuration routes them
// (vga_route()). After vga_init().
void pci_virt_vga_route(void);
// The devices whose own VGA the legacy VGA ports, and the window at A0000h,
// reach as the guest's PCI configuration routes them, or NULL. After
// pci_virt_vga_route().
const struct pci_enum_function *pci_virt_vga_ports(void);
const struct pci_enum_function *pci_virt_vga_window(void);
// Routes the legacy VGA ranges as pci_virt_vga_route() does, then has
// changed() run now and whenever either device changes, outside the
// hypervisor's locks. After vga_init().
void pci_virt_vga_follow(void (*changed)(void));

// Registers of a function that another module keeps: read gives the dword at
// the aligned reg, write merges the bytes of value under mask into it, and
// each returns false for a register that is not one of its own.
struct pci_virt_hook {
    bool (*read)(void *ctx, uint32_t reg, uint32_t *value);
    bool (*write)(void *ctx, uint32_t reg, uint32_t value, uint32_t mask);
};

// Hands the function's registers to hook before anything else, or no longer
// for NULL. After pci_virt_init().
void pci_virt_hook(struct pci_cfg_addr addr, const struct pci_virt_hook *hook, void *ctx);

// Gives every function back what the host had of it, its BARs, a bridge's
// buses and windows, and its MSI and MSI-X messages, after the machine slept,
// before anything reaches it: bridges come before what is behind them.
void pci_virt_resume(void);
// After the firmware's AML changed a function's power, which can leave it on
// the host without what the guest set up while the guest sees nothing to
// restore, as an Intel LPSS controller back from D3 through its _PS0 is left
// without its BAR: what it lost back, decoding as it did.
void pci_virt_power_changed(struct pci_cfg_addr addr);

// Hands the guest's accesses to the pages holding [offset, offset + size) of a
// memory BAR of the function to ops, wherever the guest puts the BAR, with
// offsets from the first of those pages. False where another range has any of
// those pages, an MSI-X table's among them, or where the BAR has as many
// ranges as it can take. The range of a BAR smaller than a page is all of it.
// After pci_virt_init().
bool pci_virt_trap(
    struct pci_cfg_addr addr,
    unsigned int bar,
    uint64_t offset,
    size_t size,
    const struct mmio_ops *ops,
    void *ctx
);
// Gives the guest the pages of the range at offset back, mapped as the rest of
// the BAR is.
void pci_virt_untrap(struct pci_cfg_addr addr, unsigned int bar, uint64_t offset);

// An access to a trapped port of an I/O BAR, which is at base: offset is from
// there, and value is in and out.
typedef void (*pci_virt_io_access)(
    void *ctx,
    uint16_t base,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
);

// Hands the guest's accesses to count ports from offset on of an I/O BAR of
// the function to access, wherever the guest puts the BAR. False where the
// function has no such ports. After pci_virt_init(), before the guest runs.
bool pci_virt_trap_io(
    struct pci_cfg_addr addr,
    unsigned int bar,
    uint16_t offset,
    size_t count,
    pci_virt_io_access access,
    void *ctx
);

// Watches the function's memory BARs but its ROM, and its I/O BARs, wherever
// the guest puts them, for the guest's first access to any of them, whatever
// it is: at that access, they become the guest's again, and seen() runs once,
// before the access goes on natively. Pages of them that another range has,
// such as an MSI-X table's, are not watched. Until the next call, it watches
// no more. After pci_virt_init(), outside the hypervisor's locks, as it may
// take the other vCPUs out of the guest.
void pci_virt_watch(struct pci_cfg_addr addr, void (*seen)(void));

// For a device's own copies of its configuration space: whether any of the
// size bytes at offset is of a register that the guest has its own of, the
// others being the device's, and what the guest reads from those bytes, or
// writes there, as through its configuration ports. After pci_virt_init().
bool pci_virt_config_kept(struct pci_cfg_addr addr, uint32_t offset, size_t size);
uint32_t pci_virt_config_read(struct pci_cfg_addr addr, uint32_t offset, size_t size);
void pci_virt_config_write(struct pci_cfg_addr addr, uint32_t offset, size_t size, uint32_t value);
// The address of the physical function's VF n, false where the guest has no
// such VF enabled, for its copies. After pci_virt_init().
bool pci_virt_vf(struct pci_cfg_addr pf, size_t n, struct pci_cfg_addr *vf);

// What the guest reads from the function's MSI-X table at offset from its
// start, or writes there, as through the table itself, for a device's other
// ways to it: false where the function has no such entry, or where the access
// is not naturally aligned, as one through the table is. After
// pci_virt_init().
bool pci_virt_msix_access(
    struct pci_cfg_addr addr,
    uint64_t offset,
    size_t size,
    bool write,
    uint64_t *value
);

// Routes the guest's messages again after its local APICs changed in a way
// that decides where they can be posted (vlapic_post_changed()).
void pci_virt_repost(void);

#endif
