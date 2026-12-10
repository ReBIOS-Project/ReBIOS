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
#include <loader/iommu_check.h>
#include <hw/acpi.h>
#include <hw/pci_regs.h>
#include <lib/log.h>
#include <lib/util.h>
#include <loader/efi_glue.h>
#include <loader/fwtables.h>
#include <loader/loader.h>
#include <loader/pci_io.h>
#include <memory.h>
#include <sys/x86.h>

// DMAR and IVRS have 12 more header bytes before their structures.
#define IOMMU_TABLE_HEADER_SIZE 48

#define DMAR_DRHD 0
#define DRHD_BASE 8
#define IVHD_10H 0x10
#define IVHD_11H 0x11
#define IVHD_40H 0x40
#define IVHD_BASE 8

#define VTD_CAP 0x08
#define VTD_ECAP 0x10
#define VTD_CAP_SAGAW_SHIFT 8
// 39-bit or 48-bit guest address widths, which take 3-level and 4-level
// tables.
#define VTD_SAGAW_3_OR_4_LEVELS ((uint32_t)0x6)
#define VTD_ECAP_QI ((uint64_t)1 << 1)

#define FOUND_NONE 0
#define FOUND_UNUSABLE 1
#define FOUND_USABLE 2

#define IGFX_DEVFN (2 << 3)
#define HOST_BRIDGE_GGC 0x52
// The memory size encodings the firmware picks when it allocates a shadow GTT
// for remapping.
#define GGC_MEMORY_VT_ENABLED 0x800

// Integrated graphics that malfunctions under DMA remapping, which Linux 7.3.8
// therefore leaves untranslated (drivers/iommu/intel/iommu.c,
// quirk_iommu_igfx() and quirk_calpella_no_shadow_gtt()). ReBIOS cannot: the
// guest's memory is not where the host's is, so the guest's driver would point
// it at the wrong memory.
static const uint16_t broadwell_igfx[] = {
    0x1602, 0x1606, 0x160a, 0x160b, 0x160d, 0x160e, 0x1612, 0x1616, 0x161a,
    0x161b, 0x161d, 0x161e, 0x1622, 0x1626, 0x162a, 0x162b, 0x162d, 0x162e,
    0x1632, 0x1636, 0x163a, 0x163b, 0x163d, 0x163e
};
// Linux 7.3.8 names the QM57 and QS57 chipsets it was seen with.
#define ARRANDALE_HOST_BRIDGE 0x0044
static const uint16_t calpella_host_bridges[] = {
    0x0040, 0x0062, 0x006a
};

// The ICH10's HD Audio controller, whose DMA Tylersburg's VTISOCHCTRL, in its
// System Management Registers' function, sends through the isochronous VT-d
// unit, unless bit 0 is set, with the TLB entries that bits 4:2 give, in
// fours. With none, the unit deadlocks under remapping, as Linux 7.3.8 checks
// (drivers/iommu/intel/iommu.c, check_tylersburg_isoch()) and then leaves the
// controller untranslated, which ReBIOS cannot do, as the guest's memory is
// not where the host's is.
#define ICH10_AZALIA 0x3a3e
#define TYLERSBURG_SMR 0x342e
#define VTISOCHCTRL 0x188
#define VTISOCHCTRL_NON_ISOCH ((uint32_t)1 << 0)
#define VTISOCHCTRL_TLB_ENTRIES ((uint32_t)0x1c)
#define ISOCH_TLB_ENTRIES_ADVISED 16

// Why the IOMMU that the firmware reports is of no use, the first reason
// found, for the notice.
static const char *unusable_why;

static void unusable(const char *why) {
    if (unusable_why == NULL) {
        unusable_why = why;
    }
}

// What the core needs of a VT-d unit, as boot services are the last chance to
// go back: queued invalidation, and second-stage tables of 3 or 4 levels.
static bool vtd_unit_usable(uintptr_t base) {
    if (base == 0) {
        printf("A VT-d unit has no register base\n");
        unusable("a VT-d unit has no register base");
        return false;
    }
    const volatile uint64_t *regs = (const volatile uint64_t *)(uintptr_t)base;
    uint64_t cap = regs[VTD_CAP / 8];
    uint64_t ecap = regs[VTD_ECAP / 8];
    if (cap == UINT64_MAX && ecap == UINT64_MAX) {
        printf("Nothing answers at the VT-d unit's registers, %#llx\n", (unsigned long long)base);
        unusable("nothing answers at a VT-d unit's registers");
        return false;
    }
    if (((cap >> VTD_CAP_SAGAW_SHIFT) & VTD_SAGAW_3_OR_4_LEVELS) != 0
     && (ecap & VTD_ECAP_QI) != 0) {
        return true;
    }
    printf(
        "The VT-d unit at %#llx lacks queued invalidation or 3 or 4-level tables, capabilities "
        "%#llx, extended %#llx\n",
        (unsigned long long)base, (unsigned long long)cap, (unsigned long long)ecap
    );
    unusable("a VT-d unit lacks queued invalidation, or 3 or 4-level tables");
    return false;
}

// Whether the table is a DMAR or IVRS describing remapping hardware, within
// its length, and whether the hypervisor can use all of it. Only virtual
// machines have the other processor vendor's IOMMU.
static int iommu_table_check(const uint8_t *table) {
    bool dmar = memcmp(table, "DMAR", 4) == 0;
    if (!dmar && memcmp(table, "IVRS", 4) != 0) {
        return FOUND_NONE;
    }
    if (dmar != (x86_cpu_vendor() == X86_CPU_VENDOR_INTEL)) {
        panic(
            "The firmware describes the other processor vendor's IOMMU in its %.4s table\n",
            (const char *)table
        );
    }
    size_t length = read_le32(table + ACPI_SDT_LENGTH);
    if (length < IOMMU_TABLE_HEADER_SIZE) {
        printf("The %.4s table is too short\n", (const char *)table);
        unusable(dmar ? "its DMAR table is too short" : "its IVRS table is too short");
        return FOUND_UNUSABLE;
    }
    // Linux 7.3.8 takes a DMAR whatever its checksum, as ACPICA only warns of
    // a wrong one (ACPI_CHECKSUM_ABORT), but refuses such an IVRS
    // (check_ivrs_checksum()).
    if (checksum8(table, length) != 0) {
        printf("The %.4s table's checksum is wrong\n", (const char *)table);
        if (!dmar) {
            unusable("its IVRS table's checksum is wrong");
            return FOUND_UNUSABLE;
        }
    }

    uint32_t units = 0;
    bool usable = true;
    for (size_t offset = IOMMU_TABLE_HEADER_SIZE; length - offset >= 4; ) {
        size_t entry_length = read_le16(table + offset + 2);
        if (entry_length < 4 || entry_length > length - offset) {
            break;
        }
        uint8_t type = table[offset];
        if (dmar && read_le16(table + offset) == DMAR_DRHD && entry_length >= DRHD_BASE + 8) {
            units++;
            usable &= vtd_unit_usable(read_le64(table + offset + DRHD_BASE));
        } else if (!dmar && (type == IVHD_10H || type == IVHD_11H || type == IVHD_40H)
                && entry_length >= IVHD_BASE + 8) {
            units++;
            if (read_le64(table + offset + IVHD_BASE) == 0) {
                printf("An AMD-Vi unit has no register base\n");
                unusable("an AMD-Vi unit has no register base");
                usable = false;
            }
        }
        offset += entry_length;
    }
    if (units == 0) {
        printf("The %.4s table describes no remapping hardware\n", (const char *)table);
        return FOUND_NONE;
    }
    return usable ? FOUND_USABLE : FOUND_UNUSABLE;
}

// Every table describing IOMMUs, all of which the hypervisor must be able to
// use.
static int sdt_find_iommu(const uint8_t *sdt, size_t entry_size) {
    size_t length = read_le32(sdt + ACPI_SDT_LENGTH);
    if (length < ACPI_SDT_HEADER_SIZE) {
        return FOUND_NONE;
    }
    int result = FOUND_NONE;
    for (size_t offset = ACPI_SDT_HEADER_SIZE; length - offset >= entry_size;
         offset += entry_size) {
        uintptr_t address = entry_size == 8 ? read_le64(sdt + offset) : read_le32(sdt + offset);
        const uint8_t *table = (const uint8_t *)(uintptr_t)address;
        int found = table != NULL ? iommu_table_check(table) : FOUND_NONE;
        if (found != FOUND_NONE) {
            printf(
                "IOMMU described by the %.4s table at %#llx\n",
                (const char *)table, (unsigned long long)address
            );
        }
        if (found == FOUND_UNUSABLE || (found == FOUND_USABLE && result == FOUND_NONE)) {
            result = found;
        }
    }
    return result;
}

// In the tables the core takes.
static int acpi_find_iommu(void) {
    size_t entry_size;
    const uint8_t *root = fwtables_acpi_root(&entry_size);
    if (root == NULL) {
        printf("No ACPI tables\n");
        return FOUND_NONE;
    }
    return sdt_find_iommu(root, entry_size);
}

static bool listed(uint16_t id, const uint16_t *ids, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (ids[i] == id) {
            return true;
        }
    }
    return false;
}

// Whether the integrated graphics, if any, is one that remapping breaks.
static bool igfx_broken(uint16_t *igfx_id) {
    size_t count;
    struct pci_io_device *devices = pci_io_devices(&count);
    const struct pci_io_device *igfx = NULL;
    const struct pci_io_device *host_bridge = NULL;
    for (size_t i = 0; i < count; i++) {
        const struct pci_io_device *d = &devices[i];
        if (d->vendor_id != PCI_VENDOR_ID_INTEL || d->address.segment != 0
         || d->address.bus != 0) {
            continue;
        }
        if (d->address.devfn == IGFX_DEVFN && d->base_class == PCI_BASE_CLASS_DISPLAY) {
            igfx = d;
        } else if (d->address.devfn == 0) {
            host_bridge = d;
        }
    }

    bool broken = false;
    if (igfx != NULL) {
        *igfx_id = igfx->device_id;
        broken = listed(igfx->device_id, broadwell_igfx, ARRAY_COUNT(broadwell_igfx));
        if (host_bridge != NULL && host_bridge->device_id == ARRANDALE_HOST_BRIDGE) {
            broken = true;
        }
        bool calpella = host_bridge != NULL
                     && listed(
                            host_bridge->device_id, calpella_host_bridges,
                            ARRAY_COUNT(calpella_host_bridges)
                        );
        if (calpella) {
            uint16_t ggc;
            efi_status status = host_bridge->io->pci.read(
                host_bridge->io, EFI_PCI_IO_WIDTH_UINT16, HOST_BRIDGE_GGC, 1, &ggc
            );
            if (status == EFI_SUCCESS && (ggc & GGC_MEMORY_VT_ENABLED) == 0) {
                broken = true;
            }
        }
    }
    if (devices != NULL) {
        efi_bs->free_pool(devices);
    }
    return broken;
}

// Whether HD Audio's DMA goes through a Tylersburg's isochronous VT-d unit
// that has no TLB entries.
static bool azalia_isoch_broken(void) {
    size_t count;
    struct pci_io_device *devices = pci_io_devices(&count);
    bool azalia = false;
    const struct pci_io_device *smr = NULL;
    for (size_t i = 0; i < count; i++) {
        const struct pci_io_device *d = &devices[i];
        if (d->vendor_id != PCI_VENDOR_ID_INTEL) {
            continue;
        }
        if (d->device_id == ICH10_AZALIA) {
            azalia = true;
        } else if (d->device_id == TYLERSBURG_SMR && smr == NULL) {
            smr = d;
        }
    }

    bool broken = false;
    bool read = false;
    uint32_t control = 0;
    if (azalia && smr != NULL) {
        efi_status status = smr->io->pci.read(
            smr->io, EFI_PCI_IO_WIDTH_UINT32, VTISOCHCTRL, 1, &control
        );
        read = status == EFI_SUCCESS;
    }
    if (read && (control & VTISOCHCTRL_NON_ISOCH) == 0) {
        uint32_t entries = control & VTISOCHCTRL_TLB_ENTRIES;
        broken = entries == 0;
        if (!broken && entries != ISOCH_TLB_ENTRIES_ADVISED) {
            printf(
                "The VT-d unit for HD Audio's DMA has %u TLB entries, where %u are advised\n",
                entries, ISOCH_TLB_ENTRIES_ADVISED
            );
        }
    }
    if (devices != NULL) {
        efi_bs->free_pool(devices);
    }
    return broken;
}

bool iommu_check(void) {
    int found = acpi_find_iommu();
    uint16_t igfx_id;
    bool igfx = found == FOUND_USABLE && igfx_broken(&igfx_id);
    bool azalia = found == FOUND_USABLE && !igfx && azalia_isoch_broken();
    if (found == FOUND_USABLE && !igfx && !azalia) {
        return true;
    }

    if (igfx) {
        log_notice(
            "ReBIOS cannot run with this machine's integrated graphics, %04x:%04x, which\n"
            "malfunctions when the IOMMU remaps its memory accesses. If another\n"
            "graphics card is installed, disable the integrated graphics in the\n"
            "firmware setup.\n",
            PCI_VENDOR_ID_INTEL, igfx_id
        );
    } else if (azalia) {
        log_notice(
            "ReBIOS cannot run with this machine's firmware, which sends the onboard\n"
            "HD Audio's memory accesses through a VT-d unit it gives no TLB entries,\n"
            "so that the machine hangs once the IOMMU remaps them. Disabling the\n"
            "onboard audio in the firmware setup avoids this.\n"
        );
    } else if (found == FOUND_UNUSABLE) {
        log_notice("ReBIOS cannot use the IOMMU the firmware reports: %s.\n", unusable_why);
    } else {
        log_notice(
            "ReBIOS needs an IOMMU (Intel VT-d or AMD-Vi), but the firmware reports none.\n"
            "If the machine has one, enable it in the firmware setup.\n"
        );
    }
    efi_bs->stall(LOADER_NOTICE_SECONDS * 1000000);
    return false;
}
