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

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <uacpi/acpi.h>
#include <uacpi/status.h>
#include <uacpi/tables.h>
#include <hw/ioapic.h>
#include <core.h>
#include <hw/acpi.h>
#include <lib/heap.h>
#include <lib/log.h>
#include <lib/spinlock.h>
#include <memory.h>
#include <sys/mm.h>

#define IOAPIC_REGSEL 0x00
#define IOAPIC_WINDOW 0x10
#define IOAPIC_EOI 0x40

static struct ioapic *ioapics;
static size_t count;

// The index register can be 8 bits wide (Intel 319973-003, 13.5.2).
static void reg_select(struct ioapic *io, uint32_t reg) {
    *(volatile uint8_t *)(uintptr_t)(io->base + IOAPIC_REGSEL) = (uint8_t)reg;
}

static uint32_t reg_read(struct ioapic *io, uint32_t reg) {
    reg_select(io, reg);
    return *(volatile uint32_t *)(uintptr_t)(io->base + IOAPIC_WINDOW);
}

static void reg_write(struct ioapic *io, uint32_t reg, uint32_t value) {
    reg_select(io, reg);
    *(volatile uint32_t *)(uintptr_t)(io->base + IOAPIC_WINDOW) = value;
}

uint64_t ioapic_rte_read(struct ioapic *io, uint32_t pin) {
    spinlock_acquire(&io->lock);
    uint64_t low = reg_read(io, IOAPIC_REG_REDIR(pin));
    uint64_t high = reg_read(io, IOAPIC_REG_REDIR(pin) + 1);
    spinlock_release(&io->lock);
    return high << 32 | low;
}

void ioapic_rte_write(struct ioapic *io, uint32_t pin, uint64_t rte) {
    spinlock_acquire(&io->lock);
    reg_write(io, IOAPIC_REG_REDIR(pin) + 1, (uint32_t)(rte >> 32));
    reg_write(io, IOAPIC_REG_REDIR(pin), (uint32_t)rte);
    if (io->rtes != NULL && pin < io->pins) {
        io->rtes[pin] = rte;
    }
    spinlock_release(&io->lock);
}

void ioapic_resume(void) {
    for (size_t i = 0; i < count; i++) {
        struct ioapic *io = &ioapics[i];
        spinlock_acquire(&io->lock);
        reg_write(io, IOAPIC_REG_ID, io->id_reg);
        spinlock_release(&io->lock);
        for (size_t pin = 0; pin < io->pins; pin++) {
            ioapic_rte_write(io, (uint32_t)pin, io->rtes[pin]);
        }
    }
}

void ioapic_eoi(struct ioapic *io, uint8_t vector) {
    if ((io->version & 0xff) >= IOAPIC_VERSION_EOI) {
        *(volatile uint32_t *)(uintptr_t)(io->base + IOAPIC_EOI) = vector;
    }
}

size_t ioapic_count(void) {
    return count;
}

struct ioapic *ioapic_get(size_t index) {
    return index < count ? &ioapics[index] : NULL;
}

struct ioapic *ioapic_for_gsi(uint32_t gsi, uint32_t *pin) {
    for (size_t i = 0; i < count; i++) {
        if (gsi >= ioapics[i].gsi_base && gsi - ioapics[i].gsi_base < ioapics[i].pins) {
            *pin = gsi - ioapics[i].gsi_base;
            return &ioapics[i];
        }
    }
    return NULL;
}

// A remote IRR that an interrupt the firmware never acknowledged left set,
// which blocks the pin: an EOI ends it while the entry reads as level
// triggered, or else a change to edge does, as Linux 7.3.8's
// clear_IO_APIC_pin() clears it.
static void remote_irr_clear(struct ioapic *io, uint32_t pin, uint32_t low) {
    reg_write(io, IOAPIC_REG_REDIR(pin), low | (uint32_t)IOAPIC_RTE_LEVEL);
    if ((io->version & 0xff) >= IOAPIC_VERSION_EOI) {
        *(volatile uint32_t *)(uintptr_t)(io->base + IOAPIC_EOI) = low & IOAPIC_RTE_VECTOR_MASK;
    } else {
        reg_write(io, IOAPIC_REG_REDIR(pin), low & ~(uint32_t)IOAPIC_RTE_LEVEL);
    }
    reg_write(io, IOAPIC_REG_REDIR(pin), low);
}

static bool interrupt_mode(uint32_t low) {
    uint32_t mode = low & IOAPIC_RTE_DELIVERY_MASK;
    return mode == IOAPIC_RTE_DELIVERY_FIXED || mode == IOAPIC_RTE_DELIVERY_LOWEST
        || mode == IOAPIC_RTE_DELIVERY_NMI || mode == IOAPIC_RTE_DELIVERY_EXTINT;
}

static void add(const struct acpi_madt_ioapic *entry) {
    uintptr_t base = entry->address;
    // A zero address is a field the firmware left unfilled, not an I/O APIC,
    // whose window would then be RAM at address 0.
    if (base == 0) {
        printf("I/O APIC %u at address 0 is left out\n", entry->id);
        return;
    }
    if (base + IOAPIC_MMIO_SIZE > core_handoff->map_top
     && !mm_map_device(base, IOAPIC_MMIO_SIZE)) {
        printf("I/O APIC %u at %#llx is out of reach\n", entry->id, (unsigned long long)base);
        return;
    }
    struct ioapic *io = &ioapics[count];
    *io = (struct ioapic){
        .base = base,
        .gsi_base = entry->gsi_base,
        .id = entry->id
    };
    io->id_reg = reg_read(io, IOAPIC_REG_ID);
    io->version = reg_read(io, IOAPIC_REG_VERSION);
    io->arbitration = reg_read(io, IOAPIC_REG_ARBITRATION);
    // An address that nothing decodes, and an I/O APIC whose GSIs another's
    // already has, are left out, as Linux 7.3.8 leaves them
    // (bad_ioapic_register(), mp_register_ioapic()).
    if (io->id_reg == UINT32_MAX && io->version == UINT32_MAX && io->arbitration == UINT32_MAX) {
        printf(
            "I/O APIC %u at %#llx reads all ones, so it is left out\n",
            entry->id, (unsigned long long)base
        );
        return;
    }
    io->pins = ((io->version >> 16) & 0xff) + 1;
    uint32_t gsi_last = entry->gsi_base + io->pins - 1;
    for (size_t i = 0; i < count; i++) {
        uint32_t other_last = ioapics[i].gsi_base + ioapics[i].pins - 1;
        if (entry->gsi_base <= other_last && ioapics[i].gsi_base <= gsi_last) {
            printf(
                "I/O APIC %u at %#llx has GSIs %u-%u, which I/O APIC %u has, so it is left out\n",
                entry->id, (unsigned long long)base, entry->gsi_base, gsi_last, ioapics[i].id
            );
            return;
        }
    }
    count++;

    // Other delivery modes, such as SMI, are the firmware's.
    uint32_t masked = 0;
    for (size_t i = 0; i < io->pins; i++) {
        uint32_t low = reg_read(io, IOAPIC_REG_REDIR(i));
        if (!interrupt_mode(low)) {
            continue;
        }
        if ((low & IOAPIC_RTE_MASKED) == 0) {
            reg_write(io, IOAPIC_REG_REDIR(i), low | (uint32_t)IOAPIC_RTE_MASKED);
            masked++;
            // Read back, as the pin stays live while the write is posted.
            low = reg_read(io, IOAPIC_REG_REDIR(i));
        }
        if ((low & IOAPIC_RTE_REMOTE_IRR) != 0) {
            remote_irr_clear(io, (uint32_t)i, low);
        }
    }
    // As masked, for sleeping to give back.
    uint64_t *rtes = kmalloc(io->pins * sizeof(uint64_t));
    for (size_t pin = 0; pin < io->pins; pin++) {
        rtes[pin] = ioapic_rte_read(io, (uint32_t)pin);
    }
    io->rtes = rtes;
    printf(
        "I/O APIC %u at %#llx, GSIs %u-%u: masked %u entries\n",
        entry->id, (unsigned long long)base, entry->gsi_base, entry->gsi_base + io->pins - 1,
        masked
    );
}

void ioapic_init(void) {
    struct uacpi_table table;
    if (!acpi_tables_ready()
     || uacpi_table_find_by_signature(ACPI_MADT_SIGNATURE, &table) != UACPI_STATUS_OK) {
        printf("No MADT, so no I/O APICs\n");
        return;
    }

    const uint8_t *madt = table.ptr;
    size_t length = table.hdr->length;
    // At most one I/O APIC per entry.
    ioapics = kmalloc(length / sizeof(struct acpi_madt_ioapic) * sizeof(struct ioapic));
    size_t offset = sizeof(struct acpi_madt);
    const struct acpi_entry_hdr *hdr;
    while ((hdr = acpi_madt_next(madt, length, &offset)) != NULL) {
        if (hdr->type == ACPI_MADT_ENTRY_TYPE_IOAPIC
         && hdr->length >= sizeof(struct acpi_madt_ioapic)) {
            struct acpi_madt_ioapic entry;
            memcpy(&entry, hdr, sizeof(struct acpi_madt_ioapic));
            add(&entry);
        }
    }
    uacpi_table_unref(&table);
}
