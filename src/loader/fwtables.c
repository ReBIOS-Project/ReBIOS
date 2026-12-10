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
#include <uacpi/acpi.h>
#include <loader/fwtables.h>
#include <handoff.h>
#include <hw/acpi.h>
#include <hw/smbios.h>
#include <lib/log.h>
#include <lib/util.h>
#include <loader/efi_glue.h>
#include <loader/loader.h>
#include <memory.h>

// Far beyond any revision's RSDP, so that a corrupt length cannot send the
// checksum on through whatever follows it.
#define RSDP_MAX_SIZE 4096

// ACPI 6.6, 5.2.9.
#define FADT_PREFERRED_PM_PROFILE 45
// Microsoft's SPCR (table revision 4) and DBG2 (2023-04-10) specifications.
#define SPCR_INTERFACE_TYPE 36
#define SPCR_BASE_ADDRESS 40
#define SPCR_UART_CLOCK 76
#define SPCR_CLOCK_REVISION 3
#define DBG2_DEVICE_OFFSET 36
#define DBG2_DEVICE_COUNT 40
#define DBG2_DEVICE_LENGTH 1
#define DBG2_DEVICE_PORT_TYPE 12
#define DBG2_DEVICE_PORT_SUBTYPE 14
#define DBG2_DEVICE_BASE_OFFSET 18
#define DBG2_DEVICE_MIN_LENGTH 22
#define DBG2_PORT_SERIAL 0x8000
// A Generic Address Structure: its address space, register width and offset,
// access size, and address (ACPI 6.6, 5.2.3.2).
#define GAS_SIZE 12
#define GAS_SPACE 0
#define GAS_BIT_WIDTH 1
#define GAS_BIT_OFFSET 2
#define GAS_ACCESS_SIZE 3
#define GAS_ADDRESS 4
#define GAS_SPACE_SYSTEM_IO 1
#define GAS_ACCESS_BYTE 1
// What 16550s and 16450s a table may name: the full one, the subset that
// DBGP's revision 1 describes, and one with its parameters in the GAS, as
// DBG2's Table 3 has them, which the SPCR's revisions after 1 share. Its
// revision 1 has only the first two.
#define UART_FULL_16550 0x0000
#define UART_16550_SUBSET 0x0001
#define UART_16550_GAS 0x0012

struct smbios3_entry {
    char anchor[5];
    uint8_t checksum;
    uint8_t length;
    uint8_t major;
    uint8_t minor;
    uint8_t docrev;
    uint8_t revision;
    uint8_t reserved;
    uint32_t table_max_size;
    uint64_t table_address;
} __attribute__((packed));

_Static_assert(
    sizeof(struct smbios3_entry) == 0x18,
    "The SMBIOS 3.0 entry point's layout is not the one the firmware writes."
);

#define SMBIOS_END_OF_TABLE 127
#define SMBIOS_TYPE_FIRMWARE 0
#define SMBIOS_FIRMWARE_RELEASE_DATE 0x08
#define SMBIOS_TYPE_SYSTEM 1
#define SMBIOS_SYSTEM_MANUFACTURER 0x04
#define SMBIOS_SYSTEM_PRODUCT_NAME 0x05
#define SMBIOS_SYSTEM_VERSION 0x06
#define SMBIOS_TYPE_BASEBOARD 2
#define SMBIOS_BASEBOARD_MANUFACTURER 0x04
#define SMBIOS_BASEBOARD_PRODUCT 0x05
#define SMBIOS_TYPE_ENCLOSURE 3
#define SMBIOS_ENCLOSURE_TYPE 0x05
#define SMBIOS_ENCLOSURE_TYPE_MASK 0x7f

static const struct efi_guid acpi_20_guid = EFI_ACPI_20_TABLE_GUID;
static const struct efi_guid acpi_10_guid = EFI_ACPI_10_TABLE_GUID;
static const struct efi_guid smbios_guid = EFI_SMBIOS_TABLE_GUID;
static const struct efi_guid smbios3_guid = EFI_SMBIOS3_TABLE_GUID;

static void *config_table_find(const struct efi_guid *guid) {
    for (size_t i = 0; i < efi_st->number_of_table_entries; i++) {
        struct efi_configuration_table *entry = &efi_st->configuration_table[i];
        if (memcmp(&entry->vendor_guid, guid, sizeof(struct efi_guid)) == 0) {
            return entry->vendor_table;
        }
    }
    return NULL;
}

// Returns why the RSDP is invalid, or NULL.
static const char *rsdp_check(const struct acpi_rsdp *rsdp) {
    if (memcmp(rsdp->signature, "RSD PTR ", sizeof(rsdp->signature)) != 0) {
        return "bad signature";
    }
    if (checksum8(rsdp, ACPI_RSDP_V1_SIZE) != 0) {
        return "bad checksum";
    }
    if (rsdp->revision >= 2) {
        if (rsdp->length < sizeof(struct acpi_rsdp) || rsdp->length > RSDP_MAX_SIZE) {
            return "bad length";
        }
        if (checksum8(rsdp, rsdp->length) != 0) {
            return "bad extended checksum";
        }
    }
    return NULL;
}

static uint64_t rsdp_find(const struct efi_guid *guid, const char *version) {
    const struct acpi_rsdp *rsdp = config_table_find(guid);
    if (rsdp == NULL) {
        return 0;
    }
    const char *problem = rsdp_check(rsdp);
    if (problem != NULL) {
        printf(
            "Ignoring the ACPI %s RSDP at %#llx: %s\n",
            version, (unsigned long long)(uintptr_t)rsdp, problem
        );
        return 0;
    }
    printf(
        "ACPI RSDP revision %u at %#llx\n",
        rsdp->revision, (unsigned long long)(uintptr_t)rsdp
    );
    return (uintptr_t)rsdp;
}

// Returns why the entry point is invalid, or NULL.
static const char *smbios2_check(const struct smbios_entry32 *eps) {
    size_t intermediate = offsetof(struct smbios_entry32, intermediate_anchor);
    if (memcmp(eps->anchor, "_SM_", sizeof(eps->anchor)) != 0) {
        return "bad anchor";
    }
    if (eps->length < SMBIOS_ENTRY32_MIN_LENGTH || eps->length > SMBIOS_ENTRY32_MAX_LENGTH) {
        return "bad length";
    }
    if (checksum8(eps, eps->length) != 0) {
        return "bad checksum";
    }
    int anchor = memcmp(eps->intermediate_anchor, "_DMI_", sizeof(eps->intermediate_anchor));
    if (anchor != 0) {
        return "bad intermediate anchor";
    }
    uint8_t sum = checksum8((const uint8_t *)eps + intermediate, SMBIOS_ENTRY32_INTERMEDIATE_SIZE);
    if (sum != 0) {
        return "bad intermediate checksum";
    }
    return NULL;
}

// Returns why the entry point is invalid, or NULL.
static const char *smbios3_check(const struct smbios3_entry *eps) {
    if (memcmp(eps->anchor, "_SM3_", sizeof(eps->anchor)) != 0) {
        return "bad anchor";
    }
    if (eps->length < sizeof(struct smbios3_entry)) {
        return "bad length";
    }
    if (checksum8(eps, eps->length) != 0) {
        return "bad checksum";
    }
    return NULL;
}

static void smbios_log(const char *how, const struct smbios_entry32 *eps) {
    printf(
        "SMBIOS %u.%u, 32-bit entry point %s %#llx, structure table at %#llx (%u bytes, %u "
        "structure%s)\n",
        eps->major, eps->minor,
        how, (unsigned long long)(uintptr_t)eps,
        (unsigned long long)eps->table_address, eps->table_length,
        eps->struct_count, eps->struct_count == 1 ? "" : "s"
    );
}

static uint64_t smbios2_use(const struct smbios_entry32 *eps) {
    uintptr_t eps_addr = (uintptr_t)eps;
    uintptr_t table = eps->table_address;
    // A 1Eh-byte entry point goes to a copy with its BCD revision, past that
    // length, and the length that 2.2 corrected, from which SeaBIOS's checks
    // take the intermediate checksum's size.
    size_t size = eps->length > sizeof(struct smbios_entry32)
                ? eps->length
                : sizeof(struct smbios_entry32);
    if (eps->length == size && eps_addr + size <= FOUR_GIB
     && table + eps->table_length <= FOUR_GIB) {
        smbios_log("at", eps);
        return eps_addr;
    }

    uintptr_t copy = efi_glue_alloc_pages_typed(
        EFI_SIZE_TO_PAGES(size + eps->table_length), UINT32_MAX, EFI_RUNTIME_SERVICES_DATA
    );
    if (copy == 0) {
        printf("Cannot allocate memory below 4GiB for the SMBIOS tables\n");
        return 0;
    }
    struct smbios_entry32 *new_eps = (struct smbios_entry32 *)(uintptr_t)copy;
    memcpy(new_eps, eps, size);
    memcpy((uint8_t *)new_eps + size, (const void *)(uintptr_t)table, eps->table_length);
    new_eps->length = (uint8_t)size;
    new_eps->table_address = copy + size;
    smbios_entry32_checksum(new_eps);
    smbios_log("copied to", new_eps);
    return copy;
}

struct smbios_walk {
    size_t length;
    size_t count;
    uint32_t largest;
    bool truncated;
};

// Structures that would end beyond the 16-bit length of a 2.x entry point are
// left out, with those after them, and the ones kept then fit its 16-bit
// structure count and maximum structure size as well.
static void smbios_walk(const uint8_t *table, size_t max_size, struct smbios_walk *walk) {
    memset(walk, 0, sizeof(struct smbios_walk));

    size_t off = 0;
    while (max_size - off >= 4) {
        uint8_t type = table[off];
        size_t length = table[off + 1];
        if (length < 4 || length > max_size - off) {
            break;
        }

        uintptr_t end = off + length;
        while (end + 1 < max_size && (table[end] != 0 || table[end + 1] != 0)) {
            end++;
        }
        if (end + 1 >= max_size) {
            break;
        }
        end += 2;

        if (end > UINT16_MAX) {
            walk->truncated = true;
            break;
        }
        walk->length = end;
        walk->count++;
        if (end - off > walk->largest) {
            walk->largest = end - off;
        }
        if (type == SMBIOS_END_OF_TABLE) {
            break;
        }
        off = end;
    }
}

static uint64_t smbios3_synthesise(const struct smbios3_entry *eps3) {
    uintptr_t table = eps3->table_address;
    size_t max_size = eps3->table_max_size;

    struct smbios_walk walk;
    smbios_walk((const uint8_t *)(uintptr_t)table, max_size, &walk);
    if (walk.count == 0) {
        printf(
            "The SMBIOS structure table at %#llx holds no structures\n",
            (unsigned long long)table
        );
        return 0;
    }
    if (walk.truncated) {
        printf(
            "Cutting the SMBIOS structure table to %zu bytes and %zu structure%s to fit a 32-bit "
            "entry point\n",
            walk.length, walk.count, walk.count == 1 ? "" : "s"
        );
    }

    uintptr_t addr = efi_glue_alloc_pages_typed(
        EFI_SIZE_TO_PAGES(sizeof(struct smbios_entry32) + walk.length), UINT32_MAX,
        EFI_RUNTIME_SERVICES_DATA
    );
    if (addr == 0) {
        printf("Cannot allocate memory below 4GiB for the SMBIOS tables\n");
        return 0;
    }

    struct smbios_entry32 *eps = (struct smbios_entry32 *)(uintptr_t)addr;
    memset(eps, 0, sizeof(struct smbios_entry32));
    memcpy(eps->anchor, "_SM_", sizeof(eps->anchor));
    eps->length = sizeof(struct smbios_entry32);
    eps->major = eps3->major;
    eps->minor = eps3->minor;
    eps->max_struct_size = walk.largest;
    memcpy(eps->intermediate_anchor, "_DMI_", sizeof(eps->intermediate_anchor));
    eps->table_length = walk.length;
    eps->table_address = addr + sizeof(struct smbios_entry32);
    eps->struct_count = walk.count;
    eps->bcd_revision = (eps3->major % 10) << 4 | eps3->minor % 10;
    memcpy(
        (uint8_t *)eps + sizeof(struct smbios_entry32), (const void *)(uintptr_t)table, walk.length
    );
    smbios_entry32_checksum(eps);
    smbios_log("synthesised at", eps);
    return addr;
}

// The structure table the firmware's identification strings are read from, the
// 3.x entry point's first, as Linux 7.3.8's dmi_scan_machine() prefers it.
static const uint8_t *smbios_structures(uint64_t *size) {
    const struct smbios3_entry *eps3 = config_table_find(&smbios3_guid);
    if (eps3 != NULL && smbios3_check(eps3) == NULL) {
        *size = eps3->table_max_size;
        return (const uint8_t *)(uintptr_t)eps3->table_address;
    }
    const struct smbios_entry32 *eps2 = config_table_find(&smbios_guid);
    if (eps2 != NULL && smbios2_check(eps2) == NULL) {
        *size = eps2->table_length;
        return (const uint8_t *)(uintptr_t)eps2->table_address;
    }
    return NULL;
}

// The firmware's first SMBIOS structure of type, and the first of the two NULs
// its strings end in.
static const uint8_t *smbios_structure(uint8_t type, const char **strings_end) {
    size_t max_size;
    const uint8_t *table = smbios_structures(&max_size);
    if (table == NULL) {
        return NULL;
    }

    size_t off = 0;
    while (max_size - off >= 4) {
        const uint8_t *structure = table + off;
        size_t length = structure[1];
        if (length < 4 || length > max_size - off) {
            return NULL;
        }
        uintptr_t end = off + length;
        while (end + 1 < max_size && (table[end] != 0 || table[end + 1] != 0)) {
            end++;
        }
        if (end + 1 >= max_size) {
            return NULL;
        }

        if (structure[0] == type) {
            *strings_end = (const char *)table + end;
            return structure;
        }
        if (structure[0] == SMBIOS_END_OF_TABLE) {
            return NULL;
        }
        off = end + 2;
    }
    return NULL;
}

const char *fwtables_smbios_string(uint8_t type, uint8_t offset) {
    const char *strings_end;
    const uint8_t *structure = smbios_structure(type, &strings_end);
    if (structure == NULL || offset >= structure[1]) {
        return NULL;
    }

    const char *string = (const char *)structure + structure[1];
    for (size_t s = structure[offset]; s > 1 && string < strings_end; s--) {
        while (*string != 0) {
            string++;
        }
        string++;
    }
    const char *nonblank = string;
    while (nonblank < strings_end && *nonblank == ' ') {
        nonblank++;
    }
    if (structure[offset] == 0 || nonblank >= strings_end || *nonblank == 0) {
        return "";
    }
    return string;
}

static bool root_sound(uintptr_t address, const char *signature) {
    const uint8_t *root = (const uint8_t *)address;
    if (root == NULL || memcmp(root, signature, 4) != 0) {
        return false;
    }
    uint32_t length = read_le32(root + ACPI_SDT_LENGTH);
    return length >= ACPI_SDT_HEADER_SIZE && checksum8(root, length) == 0;
}

// The XSDT wherever the RSDP gives one, else the RSDT, whatever their
// checksums say, as Linux 7.3.8 takes them (drivers/acpi/acpica/tbutils.c,
// acpi_tb_parse_root_table()), and NULL where the RSDP gives neither or the
// root is shorter than its header.
static const uint8_t *acpi_root(const struct acpi_rsdp *rsdp, size_t *entry_size) {
    uintptr_t address = rsdp->rsdt_addr;
    *entry_size = sizeof(uint32_t);
    if (rsdp->revision >= 2 && rsdp->xsdt_addr != 0) {
        address = (uintptr_t)rsdp->xsdt_addr;
        *entry_size = sizeof(uint64_t);
    }
    const uint8_t *root = (const uint8_t *)address;
    if (root == NULL || read_le32(root + ACPI_SDT_LENGTH) < ACPI_SDT_HEADER_SIZE) {
        return NULL;
    }
    return root;
}

const uint8_t *fwtables_acpi_root(size_t *entry_size) {
    const struct acpi_rsdp *rsdp = (const struct acpi_rsdp *)fwtables_acpi_rsdp();
    return rsdp != NULL ? acpi_root(rsdp, entry_size) : NULL;
}

bool fwtables_fadt_pm_profile(uint8_t *profile) {
    const struct acpi_rsdp *rsdp = (const struct acpi_rsdp *)(uintptr_t)loader_handoff->acpi_rsdp;
    if (rsdp == NULL) {
        return false;
    }
    size_t entry_size;
    const uint8_t *root = acpi_root(rsdp, &entry_size);
    if (root == NULL) {
        return false;
    }

    uint32_t length = read_le32(root + ACPI_SDT_LENGTH);
    for (size_t off = ACPI_SDT_HEADER_SIZE; off + entry_size <= length; off += entry_size) {
        uintptr_t address = 0;
        memcpy(&address, root + off, entry_size);
        const uint8_t *table = (const uint8_t *)address;
        if (table == NULL || memcmp(table, "FACP", 4) != 0) {
            continue;
        }
        uint32_t table_length = read_le32(table + ACPI_SDT_LENGTH);
        if (table_length <= FADT_PREFERRED_PM_PROFILE) {
            return false;
        }
        *profile = table[FADT_PREFERRED_PM_PROFILE];
        return true;
    }
    return false;
}

uintptr_t fwtables_acpi_rsdp(void) {
    const struct acpi_rsdp *rsdp = config_table_find(&acpi_20_guid);
    if (rsdp == NULL || rsdp_check(rsdp) != NULL) {
        rsdp = config_table_find(&acpi_10_guid);
        if (rsdp == NULL || rsdp_check(rsdp) != NULL) {
            return 0;
        }
    }
    return (uintptr_t)rsdp;
}

// A table the RSDP in the firmware's configuration tables leads to.
static const uint8_t *acpi_table(const char *signature) {
    const struct acpi_rsdp *rsdp = (const struct acpi_rsdp *)fwtables_acpi_rsdp();
    if (rsdp == NULL) {
        return NULL;
    }
    size_t entry_size;
    const uint8_t *root = acpi_root(rsdp, &entry_size);
    if (root == NULL) {
        return NULL;
    }
    uint32_t length = read_le32(root + ACPI_SDT_LENGTH);
    for (size_t off = ACPI_SDT_HEADER_SIZE; off + entry_size <= length; off += entry_size) {
        uintptr_t address = 0;
        memcpy(&address, root + off, entry_size);
        const uint8_t *table = (const uint8_t *)address;
        if (table == NULL || memcmp(table, signature, 4) != 0) {
            continue;
        }
        uint32_t table_length = read_le32(table + ACPI_SDT_LENGTH);
        if (table_length < ACPI_SDT_HEADER_SIZE || checksum8(table, table_length) != 0) {
            return NULL;
        }
        return table;
    }
    return NULL;
}

size_t fwtables_madt_processors(void) {
    const uint8_t *madt = acpi_table("APIC");
    if (madt == NULL) {
        return 0;
    }
    size_t length = read_le32(madt + ACPI_SDT_LENGTH);
    size_t offset = sizeof(struct acpi_madt);
    size_t count = 0;
    const struct acpi_entry_hdr *entry;
    while ((entry = acpi_madt_next(madt, length, &offset)) != NULL) {
        uint32_t id;
        uint32_t uid;
        uint32_t flags;
        if (acpi_madt_processor(entry, &id, &uid, &flags) && (flags & ACPI_PIC_ENABLED) != 0) {
            count++;
        }
    }
    return count;
}

static uint32_t table_length(const uint8_t *table) {
    return read_le32(table + ACPI_SDT_LENGTH);
}

// The port a Generic Address Structure gives, if it is the first of a UART's
// byte-wide registers: below 100h are the motherboard's fixed ports.
static uint16_t gas_port(const uint8_t *gas) {
    uint64_t address = read_le64(gas + GAS_ADDRESS);
    if (gas[GAS_SPACE] != GAS_SPACE_SYSTEM_IO || gas[GAS_BIT_WIDTH] != 8
     || gas[GAS_BIT_OFFSET] != 0 || gas[GAS_ACCESS_SIZE] > GAS_ACCESS_BYTE
     || address < 0x100 || address > 0xfff8) {
        return 0;
    }
    return (uint16_t)address;
}

// The SPCR gives its UART's clock from its revision 3 on, 0 where unknown.
static uint16_t spcr_port(uint32_t *clock) {
    const uint8_t *spcr = acpi_table("SPCR");
    if (spcr == NULL || table_length(spcr) < SPCR_BASE_ADDRESS + GAS_SIZE) {
        return 0;
    }
    uint8_t type = spcr[SPCR_INTERFACE_TYPE];
    bool uart = type == UART_FULL_16550 || type == UART_16550_SUBSET
             || (spcr[ACPI_SDT_REVISION] > 1 && type == UART_16550_GAS);
    uint16_t port = uart ? gas_port(spcr + SPCR_BASE_ADDRESS) : 0;
    if (port != 0 && spcr[ACPI_SDT_REVISION] >= SPCR_CLOCK_REVISION
     && table_length(spcr) >= SPCR_UART_CLOCK + sizeof(uint32_t)) {
        *clock = read_le32(spcr + SPCR_UART_CLOCK);
    }
    return port;
}

static uint16_t dbg2_port(void) {
    const uint8_t *dbg2 = acpi_table("DBG2");
    if (dbg2 == NULL || table_length(dbg2) < DBG2_DEVICE_COUNT + sizeof(uint32_t)) {
        return 0;
    }
    uint32_t length = table_length(dbg2);
    uint32_t offset = read_le32(dbg2 + DBG2_DEVICE_OFFSET);
    uint32_t count = read_le32(dbg2 + DBG2_DEVICE_COUNT);
    for (size_t i = 0; i < count && offset <= length - DBG2_DEVICE_MIN_LENGTH; i++) {
        const uint8_t *device = dbg2 + offset;
        uint16_t size = read_le16(device + DBG2_DEVICE_LENGTH);
        uint16_t type = read_le16(device + DBG2_DEVICE_PORT_TYPE);
        uint16_t subtype = read_le16(device + DBG2_DEVICE_PORT_SUBTYPE);
        uint16_t base = read_le16(device + DBG2_DEVICE_BASE_OFFSET);
        if (size < DBG2_DEVICE_MIN_LENGTH || size > length - offset) {
            return 0;
        }
        bool uart = type == DBG2_PORT_SERIAL
                 && (subtype == UART_FULL_16550 || subtype == UART_16550_SUBSET
                  || subtype == UART_16550_GAS);
        if (uart && base <= size - GAS_SIZE) {
            uint16_t port = gas_port(device + base);
            if (port != 0) {
                return port;
            }
        }
        offset += size;
    }
    return 0;
}

uint16_t fwtables_serial_port(uint32_t *clock) {
    *clock = 0;
    uint16_t port = spcr_port(clock);
    return port != 0 ? port : dbg2_port();
}

bool fwtables_smbios_byte(uint8_t type, uint8_t offset, uint8_t *value) {
    const char *strings_end;
    const uint8_t *structure = smbios_structure(type, &strings_end);
    if (structure == NULL || offset >= structure[1]) {
        return false;
    }
    *value = structure[offset];
    return true;
}

static uint64_t smbios_find(void) {
    const struct smbios_entry32 *eps2 = config_table_find(&smbios_guid);
    if (eps2 != NULL) {
        const char *problem = smbios2_check(eps2);
        if (problem == NULL) {
            return smbios2_use(eps2);
        }
        printf(
            "Ignoring the SMBIOS 2.x entry point at %#llx: %s\n",
            (unsigned long long)(uintptr_t)eps2, problem
        );
    }

    const struct smbios3_entry *eps3 = config_table_find(&smbios3_guid);
    if (eps3 != NULL) {
        const char *problem = smbios3_check(eps3);
        if (problem == NULL) {
            return smbios3_synthesise(eps3);
        }
        printf(
            "Ignoring the SMBIOS 3.x entry point at %#llx: %s\n",
            (unsigned long long)(uintptr_t)eps3, problem
        );
    }

    return 0;
}

// SMBIOS's System Enclosure structure's type (DSP0134 3.9.0, 7.4.1), without
// its lock bit, or 0.
static uint8_t chassis_type(void) {
    const char *strings_end;
    const uint8_t *structure = smbios_structure(SMBIOS_TYPE_ENCLOSURE, &strings_end);
    if (structure == NULL || SMBIOS_ENCLOSURE_TYPE >= structure[1]) {
        return 0;
    }
    return structure[SMBIOS_ENCLOSURE_TYPE] & SMBIOS_ENCLOSURE_TYPE_MASK;
}

// The string at offset of SMBIOS's first structure of type, cut short to fit:
// System Information's (DSP0134 3.10.0, 7.2) or Baseboard Information's (7.3,
// Table 13), as Linux 7.3.8's dmi_decode() takes them.
static void dmi_copy(char out[static HANDOFF_DMI_MAX], uint8_t type, uint8_t offset) {
    const char *string = fwtables_smbios_string(type, offset);
    size_t len = 0;
    while (string != NULL && len < HANDOFF_DMI_MAX - 1 && string[len] != 0) {
        out[len] = string[len];
        len++;
    }
    out[len] = 0;
}

// The year of the firmware's release date, mm/dd/yy or mm/dd/yyyy (DSP0134
// 3.9.0, 7.1), read as Linux 7.3.8's dmi_get_date() reads it: the digits after
// the last slash, a one or two-digit year 19xx, but 20xx before 1996.
static uint16_t bios_year(void) {
    const char *date = fwtables_smbios_string(SMBIOS_TYPE_FIRMWARE, SMBIOS_FIRMWARE_RELEASE_DATE);
    if (date == NULL) {
        return 0;
    }
    const char *digits = NULL;
    for (const char *c = date; *c != 0; c++) {
        if (*c == '/') {
            digits = c + 1;
        }
    }
    if (digits == NULL) {
        return 0;
    }
    uint32_t year = 0;
    size_t count = 0;
    for (; digits[count] >= '0' && digits[count] <= '9' && year <= 9999; count++) {
        year = year * 10 + (uint32_t)(digits[count] - '0');
    }
    if (count != 0 && year < 100) {
        year += year < 96 ? 2000 : 1900;
    }
    return year > 9999 ? 0 : (uint16_t)year;
}

void fwtables_collect(void) {
    uint64_t rsdp = rsdp_find(&acpi_20_guid, "2.0");
    if (rsdp == 0) {
        rsdp = rsdp_find(&acpi_10_guid, "1.0");
    }
    if (rsdp == 0) {
        printf("No usable ACPI RSDP\n");
    }
    const struct acpi_rsdp *found = (const struct acpi_rsdp *)(uintptr_t)rsdp;
    size_t entry_size = 0;
    const uint8_t *root = found != NULL ? acpi_root(found, &entry_size) : NULL;
    if (root != NULL) {
        const char *signature = entry_size == sizeof(uint64_t) ? "XSDT" : "RSDT";
        if (!root_sound((uintptr_t)root, signature)) {
            printf(
                "The ACPI %s at %#llx has a bad signature or checksum\n",
                signature, (unsigned long long)(uintptr_t)root
            );
        }
    }
    loader_handoff->acpi_rsdp = rsdp;

    loader_handoff->smbios_entry = smbios_find();
    loader_handoff->bios_year = bios_year();
    loader_handoff->dmi_chassis_type = chassis_type();
    dmi_copy(loader_handoff->dmi_sys_vendor, SMBIOS_TYPE_SYSTEM, SMBIOS_SYSTEM_MANUFACTURER);
    dmi_copy(loader_handoff->dmi_product_name, SMBIOS_TYPE_SYSTEM, SMBIOS_SYSTEM_PRODUCT_NAME);
    dmi_copy(loader_handoff->dmi_product_version, SMBIOS_TYPE_SYSTEM, SMBIOS_SYSTEM_VERSION);
    dmi_copy(
        loader_handoff->dmi_board_vendor, SMBIOS_TYPE_BASEBOARD, SMBIOS_BASEBOARD_MANUFACTURER
    );
    dmi_copy(loader_handoff->dmi_board_name, SMBIOS_TYPE_BASEBOARD, SMBIOS_BASEBOARD_PRODUCT);
    if (loader_handoff->smbios_entry == 0) {
        printf("No usable SMBIOS entry point\n");
    }
}
