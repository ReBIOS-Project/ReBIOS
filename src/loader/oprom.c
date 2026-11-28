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
#include <efi.h>
#include <loader/oprom.h>
#include <handoff.h>
#include <hw/pci_regs.h>
#include <lib/log.h>
#include <lib/util.h>
#include <loader/efi_glue.h>
#include <loader/loader.h>
#include <loader/pci_io.h>
#include <loader/pci_rom.h>
#include <memory.h>

// What a stopped driver may turn off, and the legacy image needs.
#define DECODE_ATTRIBUTES \
    (EFI_PCI_IO_ATTRIBUTE_IO | EFI_PCI_IO_ATTRIBUTE_MEMORY | EFI_PCI_IO_ATTRIBUTE_BUS_MASTER)

struct found_rom {
    const struct pci_io_device *dev;
    const void *image;
    size_t size;
};

static struct efi_guid pci_io_guid = EFI_PCI_IO_PROTOCOL_GUID;

// The PCI I/O handle and protocol of each function whose legacy image is kept.
static efi_handle rom_handles[HANDOFF_MAX_PCI_ROMS];
static struct efi_pci_io_protocol *rom_ios[HANDOFF_MAX_PCI_ROMS];

static void sort_by_address(struct found_rom *roms, size_t count) {
    for (size_t i = 1; i < count; i++) {
        struct found_rom rom = roms[i];
        struct handoff_pci_address address = rom.dev->address;
        size_t j = i;
        for (; j > 0 && handoff_pci_address_compare(roms[j - 1].dev->address, address) > 0; j--) {
            roms[j] = roms[j - 1];
        }
        roms[j] = rom;
    }
}

void oprom_collect(void) {
    struct handoff_video *video = &loader_handoff->video;
    size_t dev_count;
    struct found_rom *roms;
    size_t count = 0;

    loader_handoff->pci_rom_count = 0;
    memset(loader_handoff->pci_roms, 0, sizeof(loader_handoff->pci_roms));

    struct pci_io_device *devices = pci_io_devices(&dev_count);
    if (devices == NULL) {
        return;
    }
    efi_status status = efi_bs->allocate_pool(
        EFI_LOADER_DATA, dev_count * sizeof(struct found_rom), (void **)&roms
    );
    if (status != EFI_SUCCESS) {
        printf("Cannot allocate memory to list the option ROMs\n");
        efi_bs->free_pool(devices);
        return;
    }

    for (size_t i = 0; i < dev_count; i++) {
        const struct pci_io_device *dev = &devices[i];
        if (dev->io->rom_image == NULL
         || dev->io->rom_size == 0
         || dev->base_class == PCI_BASE_CLASS_DISPLAY
         || (video->vga_present && handoff_pci_address_equal(dev->address, video->vga_device))) {
            continue;
        }
        bool legacy = pci_rom_find_legacy_image(
            dev->io->rom_image, dev->io->rom_size, dev->vendor_id, dev->device_id,
            &roms[count].image, &roms[count].size
        );
        if (legacy) {
            roms[count].dev = dev;
            count++;
        }
    }

    // Sorted before any are dropped, so that neither depends on the firmware's
    // handle order.
    sort_by_address(roms, count);
    for (size_t i = HANDOFF_MAX_PCI_ROMS; i < count; i++) {
        printf(
            "Too many option ROMs, skipping that of " HANDOFF_PCI_ADDRESS_FMT " (%04x:%04x)\n",
            HANDOFF_PCI_ADDRESS_ARGS(roms[i].dev->address), roms[i].dev->vendor_id,
            roms[i].dev->device_id
        );
    }
    if (count > HANDOFF_MAX_PCI_ROMS) {
        count = HANDOFF_MAX_PCI_ROMS;
    }

    // One allocation for all of them, as the hypervisor's memory ranges are
    // few.
    size_t pages = 0;
    for (size_t i = 0; i < count; i++) {
        pages += EFI_SIZE_TO_PAGES(roms[i].size);
    }
    uintptr_t at = count > 0 ? loader_alloc_reserved(pages, 0) : 0;
    if (count > 0 && at == 0) {
        printf("Cannot allocate %llu pages for the option ROMs\n", (unsigned long long)pages);
        count = 0;
    }

    for (size_t i = 0; i < count; i++) {
        const struct pci_io_device *dev = roms[i].dev;
        struct handoff_pci_rom *rom = &loader_handoff->pci_roms[i];
        uint64_t space = align_up(roms[i].size, EFI_PAGE_SIZE);

        memcpy((void *)(uintptr_t)at, roms[i].image, roms[i].size);
        memset((uint8_t *)(uintptr_t)at + roms[i].size, 0, space - roms[i].size);

        rom->address = dev->address;
        rom->vendor_id = dev->vendor_id;
        rom->device_id = dev->device_id;
        rom->base_class = dev->base_class;
        rom->subclass = dev->subclass;
        rom->prog_if = dev->prog_if;
        rom->size = roms[i].size;
        rom->image = at;
        rom_handles[i] = dev->handle;
        rom_ios[i] = dev->io;

        printf(
            "Option ROM of " HANDOFF_PCI_ADDRESS_FMT " (%04x:%04x), %zu bytes\n",
            HANDOFF_PCI_ADDRESS_ARGS(dev->address), dev->vendor_id, dev->device_id, roms[i].size
        );
        at += space;
    }
    loader_handoff->pci_rom_count = (uint32_t)count;

    efi_bs->free_pool(roms);
    efi_bs->free_pool(devices);
}

// Whether a driver manages the function, which its Start() opens the PCI I/O
// protocol by driver for (UEFI 2.11, 7.3, OpenProtocol()).
static bool driven(efi_handle handle) {
    struct efi_open_protocol_information_entry *entries;
    size_t count;
    efi_status status = efi_bs->open_protocol_information(handle, &pci_io_guid, &entries, &count);
    if (status != EFI_SUCCESS) {
        return false;
    }
    bool by_driver = false;
    for (size_t i = 0; i < count; i++) {
        by_driver = by_driver || (entries[i].attributes & EFI_OPEN_PROTOCOL_BY_DRIVER) != 0;
    }
    efi_bs->free_pool(entries);
    return by_driver;
}

void oprom_exit_boot_services(void) {
    if (loader_handoff->pci_rom_count != 0
     && efi_bs->hdr.revision < EFI_1_10_SYSTEM_TABLE_REVISION) {
        printf("Cannot stop the UEFI drivers of cards with legacy ROMs before EFI 1.10\n");
        return;
    }
    for (size_t i = 0; i < loader_handoff->pci_rom_count; i++) {
        struct handoff_pci_address address = loader_handoff->pci_roms[i].address;
        struct efi_pci_io_protocol *io = rom_ios[i];
        if (!driven(rom_handles[i])) {
            continue;
        }
        uint64_t attributes;
        efi_status status = io->attributes(io, EFI_PCI_IO_ATTRIBUTE_OPERATION_GET, 0, &attributes);
        if (status != EFI_SUCCESS) {
            attributes = 0;
        }
        attributes &= DECODE_ATTRIBUTES;
        // EDK II returns EFI_NOT_FOUND where no Stop() reported success, as
        // where the driver stopped at its children's Stop(), so a driver left
        // holding the function is what tells.
        status = efi_bs->disconnect_controller(rom_handles[i], NULL, NULL);
        if (driven(rom_handles[i])) {
            printf(
                "Cannot stop the UEFI driver of " HANDOFF_PCI_ADDRESS_FMT ", status %#llx, so "
                "its legacy ROM finds the device as that driver has it\n",
                HANDOFF_PCI_ADDRESS_ARGS(address), (unsigned long long)status
            );
            continue;
        }
        if (status != EFI_SUCCESS) {
            printf(
                "PCI " HANDOFF_PCI_ADDRESS_FMT ": DisconnectController() returned %#llx, but no "
                "driver manages it any more\n",
                HANDOFF_PCI_ADDRESS_ARGS(address), (unsigned long long)status
            );
        }
        if (attributes != 0) {
            status = io->attributes(io, EFI_PCI_IO_ATTRIBUTE_OPERATION_ENABLE, attributes, NULL);
            if (status != EFI_SUCCESS) {
                printf(
                    "Cannot restore the decoding of " HANDOFF_PCI_ADDRESS_FMT " after stopping "
                    "its UEFI driver\n",
                    HANDOFF_PCI_ADDRESS_ARGS(address)
                );
            }
        }
        printf(
            "PCI " HANDOFF_PCI_ADDRESS_FMT ": its UEFI driver stopped, before its legacy ROM "
            "runs\n",
            HANDOFF_PCI_ADDRESS_ARGS(address)
        );
    }
}
