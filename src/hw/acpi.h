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

#ifndef HW__ACPI_H
#define HW__ACPI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <uacpi/acpi.h>
#include <uacpi/status.h>
#include <uacpi/types.h>

// Where the RSDP's fields and a table header's are, by uACPI's layouts of
// them, and an ACPI 1.0 RSDP's size, that of what comes before the length.
#define ACPI_RSDP_CHECKSUM offsetof(struct acpi_rsdp, checksum)
#define ACPI_RSDP_OEM_ID offsetof(struct acpi_rsdp, oemid)
#define ACPI_RSDP_REVISION offsetof(struct acpi_rsdp, revision)
#define ACPI_RSDP_RSDT offsetof(struct acpi_rsdp, rsdt_addr)
#define ACPI_RSDP_XSDT offsetof(struct acpi_rsdp, xsdt_addr)
#define ACPI_RSDP_V1_SIZE offsetof(struct acpi_rsdp, length)
#define ACPI_SDT_LENGTH offsetof(struct acpi_sdt_hdr, length)
#define ACPI_SDT_REVISION offsetof(struct acpi_sdt_hdr, revision)
#define ACPI_SDT_CHECKSUM offsetof(struct acpi_sdt_hdr, checksum)
#define ACPI_SDT_HEADER_SIZE sizeof(struct acpi_sdt_hdr)

// The first bytes of the resource descriptors that ReBIOS reads and writes
// (ACPI 6.6, 6.4), by uACPI's names of them: a small item's name and its
// length, which bits 2:0 give, and a large item's name, whose length is in the
// 16 bits after the first byte.
#define ACPI_TAG_IO (ACPI_RESOURCE_IO << ACPI_SMALL_ITEM_NAME_IDX | 7)
#define ACPI_TAG_FIXED_IO (ACPI_RESOURCE_FIXED_IO << ACPI_SMALL_ITEM_NAME_IDX | 3)
#define ACPI_TAG_END (ACPI_RESOURCE_END_TAG << ACPI_SMALL_ITEM_NAME_IDX | 1)
#define ACPI_TAG_MEMORY24 (ACPI_LARGE_ITEM | ACPI_RESOURCE_MEMORY24)
#define ACPI_TAG_MEMORY32 (ACPI_LARGE_ITEM | ACPI_RESOURCE_MEMORY32)
#define ACPI_TAG_FIXED_MEMORY32 (ACPI_LARGE_ITEM | ACPI_RESOURCE_FIXED_MEMORY32)
#define ACPI_TAG_ADDRESS16 (ACPI_LARGE_ITEM | ACPI_RESOURCE_ADDRESS16)
#define ACPI_TAG_ADDRESS32 (ACPI_LARGE_ITEM | ACPI_RESOURCE_ADDRESS32)
#define ACPI_TAG_ADDRESS64 (ACPI_LARGE_ITEM | ACPI_RESOURCE_ADDRESS64)
#define ACPI_TAG_ADDRESS64_EXTENDED (ACPI_LARGE_ITEM | ACPI_RESOURCE_ADDRESS64_EXTENDED)
#define ACPI_TAG_EXTENDED_IRQ (ACPI_LARGE_ITEM | ACPI_RESOURCE_EXTENDED_IRQ)

// Sets up table access, switches the platform to ACPI mode, then loads the
// namespace, without initialising any device. Returns false if there is no
// usable ACPI; table access may still work if only the namespace failed, which
// acpi_tables_ready() tells.
bool acpi_init(void);
bool acpi_tables_ready(void);

// Serialises the hypervisor's use of uACPI across processors, outside the work
// it defers: GPE methods and Notify() handlers, which run in a thread once
// acpi_namespace_start() is done, and before that when this is released.
void acpi_lock(void);
void acpi_unlock(void);

// Initialises the namespace where the hypervisor runs the firmware's ACPI,
// then its embedded controller, so that _INI and _REG have run before anything
// evaluates the namespace's devices, as Linux 7.3.8's acpi_bus_init() has them
// run before its device scan. Needs acpi_init() and pci_cfg_init().
void acpi_namespace_init(void);

// Puts the firmware in APIC mode, enables the GPEs that have methods, and
// starts the thread that runs the deferred work. Needs acpi_namespace_init()
// and irq_init().
void acpi_namespace_start(void);

// Runs the deferred work's thread until this CPU's time slice is over, unless
// it has none, sleeps, or runs elsewhere, or needs the boot processor and this
// is another; whether the thread has work.
void acpi_slice(void);
bool acpi_working(void);
// Whether the thread's work needs the boot processor, as GPE methods do.
bool acpi_bsp_bound(void);
// Waits for the SCI handlers that are running, then for the deferred work,
// queued or under way, and what that work queues meanwhile, as uACPI's
// uacpi_kernel_wait_for_work_completion() has it.
void acpi_work_wait(void);
// Before the machine sleeps, as Linux 7.3.8's acpi_pm_freeze() does
// (drivers/acpi/sleep.c): the GPEs disabled, so that no more work comes, and
// the work done. After a sleep that did not happen, the GPEs enabled again, as
// its acpi_leave_sleep_state() has them.
void acpi_sleep_freeze(void);
void acpi_sleep_thaw(void);

// Whether the firmware shows a device with one of the IDs, a NULL-ended list,
// as present or functioning by its _STA.
bool acpi_has_device(const char *const *ids);

// Whether the firmware shows a device with one of the IDs, a NULL-ended list,
// and the ports of the first count I/O resources of each such device into
// ports, where a resource is a single port, a later device's over an earlier
// one's, as Linux 7.3.8's i8042 PNP probes take them; where none gives one, an
// element keeps what it held.
bool acpi_device_ports(const char *const *ids, uint16_t *ports, size_t count);

// Whether a device the firmware shows has the I/O port among its current
// resources.
bool acpi_claims_port(uint16_t port);
// Whether a system board device, PNP0C01 or PNP0C02, has all of [base, end) in
// one memory range of its current resources, as firmware reserves ECAM space
// (Linux 7.3.8's is_acpi_reserved()).
bool acpi_motherboard_reserves(uint64_t base, uint64_t end);
// The address of the HPET that an HPET table describes, false where it gives
// none that Linux 7.3.8 takes: one not in memory, at 0, or at
// 0xfed0000000000000, which broken firmware gives for 0xfed00000
// (arch/x86/kernel/acpi/boot.c, acpi_parse_hpet()).
bool acpi_hpet_address(const struct acpi_hpet *hpet, uint64_t *address);

// The SCI's interrupt as the FADT has it, which the caller connects to
// acpi_sci_interrupt(). Returns false if uACPI has no SCI handler.
bool acpi_sci_irq(uint32_t *irq);
void acpi_sci_interrupt(void *ctx);

// A namespace node's absolute path, for messages, "?" where uACPI cannot make
// it: acpi_path_free() takes it back.
const char *acpi_path(uacpi_namespace_node *node);
void acpi_path_free(const char *path);

// The PNP IDs of PCI host bridges, of PCI interrupt link devices, of
// motherboard resources, of TPMs, and of coreboot's table.
extern const char *const acpi_host_bridge_ids[];
extern const char *const acpi_link_ids[];
extern const char *const acpi_motherboard_ids[];
extern const char *const acpi_tpm_ids[];
extern const char *const acpi_coreboot_table_ids[];

// Logs that a node's object could not be evaluated.
void acpi_log_failure(uacpi_namespace_node *node, const char *name, uacpi_status status);
// An integer object that a node may lack, as a host bridge may lack _SEG and
// _BBN, 0 then, found telling which where it is not NULL. False, logged, where
// it cannot be evaluated.
bool acpi_eval_optional(
    uacpi_namespace_node *node,
    const char *name,
    uint64_t *value,
    bool *found
);
// The number of a PCI host bridge's bus, as Linux 7.3.8's acpi_pci_root_add()
// takes it (drivers/acpi/pci_root.c): where its _CRS's bus ranges start, the
// last one that has buses, else its _BBN, else 0, from_crs telling whether
// _CRS gave it where it is not NULL. False, logged, where _BBN cannot be
// evaluated.
bool acpi_host_bridge_bus(uacpi_namespace_node *node, uint64_t *bus, bool *from_crs);

// The MADT's interrupt controller structure at *offset, which moves past it:
// NULL past the last, or at one that is too short or runs past the table. The
// first is at sizeof(struct acpi_madt).
const struct acpi_entry_hdr *acpi_madt_next(const void *madt, size_t length, size_t *offset);

// The processor that a Processor Local APIC or x2APIC structure describes: its
// APIC ID, ACPI Processor UID, and flags. False for other structures.
bool acpi_madt_processor(
    const struct acpi_entry_hdr *entry,
    uint32_t *apic_id,
    uint32_t *uid,
    uint32_t *flags
);
// What a Local APIC NMI or Local x2APIC NMI structure says: the ACPI Processor
// UID of the processor it is for, whether it is for all of them instead, its
// LINTn pin, and its MPS INTI flags. False for other structures.
bool acpi_madt_lapic_nmi(
    const struct acpi_entry_hdr *entry,
    uint32_t *uid,
    bool *all,
    uint8_t *lint,
    uint16_t *flags
);

#endif
