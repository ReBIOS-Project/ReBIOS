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
#include <csm/csm_boot.h>
#include <core.h>
#include <csm/csm.h>
#include <csm/e820.h>
#include <csm/mptable.h>
#include <csm/pir.h>
#include <handoff.h>
#include <hw/acpi_irq.h>
#include <hw/pci_cfg.h>
#include <hw/pci_enum.h>
#include <hw/pci_regs.h>
#include <hw/smbios.h>
#include <iommu/dma.h>
#include <lib/heap.h>
#include <lib/log.h>
#include <lib/printf.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/mm.h>
#include <virt/acpi_save.h>
#include <virt/cbtable.h>
#include <virt/guest_acpi.h>
#include <virt/guest_mem.h>
#include <virt/hypercall.h>
#include <virt/irq.h>
#include <virt/layout.h>
#include <virt/pci_plan.h>
#include <virt/vcpu.h>
#include <virt/vga.h>
#include <virt/vgabios.h>

extern const uint8_t seabios_csm[];
extern const uint8_t seabios_csm_end[];
extern const uint8_t csm_thunk_start[];
extern const uint8_t csm_thunk_halt[];
extern const uint8_t csm_thunk_entry[];
extern const uint8_t csm_thunk_end[];

// The guest's first MiB while it runs the CSM16. The thunk and its stack sit
// between the CSM16's stack, which grows down from 0x7000, and where boot
// sectors load, at 0x7c00; the tables follow, then the CSM16's temporary low
// memory.
#define THUNK_BASE 0x7000
#define THUNK_STACK_TOP 0x7c00
#define INIT_TABLE 0x8000
#define OPROM_TABLE 0x8100
#define E820_TABLE 0x8400
#define BBS_TABLE 0x9000
#define BOOT_TABLE 0xa000
#define MP_TABLE 0xd000
#define PIR_TABLE 0xe000
#define LEGACY_TABLE_SIZE 0x1000
#define BOOT_ORDER 0xf000
#define TABLES_END 0x10000
#define FLOPPY_A (TABLES_END - HANDOFF_FLOPPY_MODEL_MAX)
#define FLOPPY_B (FLOPPY_A - HANDOFF_FLOPPY_MODEL_MAX)
#define LOW_PMM_BASE 0x10000
#define LOW_PMM_SIZE 0x80000
#define ROM_AREA_BASE 0xc0000
#define BIOS_BASE 0xf0000
#define ROM_AREA_END 0x100000
#define OPTION_ROM_ALIGN 2048
// Compatibility16GetTableAddress()'s region of the 0xE0000 block (Intel CSM
// Specification 0.98, 3.3.3).
#define TABLE_REGION_E0000 0x2

// Well above the 2 MiB the CSM16 keeps after boot, the rest being its scratch
// memory while it starts up.
#define HIGH_PMM_SIZE ((uint32_t)8 << 20)
#define HIGH_PMM_ALIGN 0x10000

_Static_assert(
    E820_TABLE + E820_MAX_ENTRIES * sizeof(struct e820_entry) <= BBS_TABLE,
    "The E820 table overlaps the BBS table."
);
_Static_assert(
    BBS_TABLE + CSM_BBS_MAX_ENTRIES * sizeof(struct csm_bbs_entry) <= BOOT_TABLE,
    "The BBS table overlaps the boot table."
);
_Static_assert(
    BOOT_TABLE + sizeof(struct csm_boot_table) <= MP_TABLE, "The boot table overlaps the MP table."
);
_Static_assert(
    PIR_TABLE + LEGACY_TABLE_SIZE <= BOOT_ORDER,
    "The PCI IRQ routing table overlaps the boot order list."
);

#define STAGE_INITIALIZE 0
#define STAGE_DISPATCH_OPROM 1
#define STAGE_UPDATE_BBS 2
#define STAGE_PREPARE_TO_BOOT 3
#define STAGE_BOOT 4
#define STAGE_VBIOS_SPACE 5

static struct {
    int stage;
    struct csm_compat16_table *compat16;
    uintptr_t image_base;
    size_t bbs_count;
    // Option ROMs handled so far, the VBIOS coming first when there is one.
    uint32_t roms_done;
    // Where the ROM being run sits, and where the next one goes.
    uint32_t rom_at;
    uintptr_t rom_end;
    // Where the legacy BIOS's code begins from the boot on.
    uintptr_t code_base;
    // The emulated VGA's video BIOS's space in the CSM16's own segment, 0 for
    // none, and whether the CSM16 was asked for it.
    uintptr_t vbios_space;
    bool vbios_space_asked;
    // The image of the card's own VBIOS where the video BIOS runs from that
    // space: where it goes, once the CSM16 is ready to boot.
    const uint8_t *card;
    size_t card_size;
    uintptr_t card_at;
} csm;

static uint32_t e820_build(void) {
    struct e820_map *map = kmalloc(sizeof(struct e820_map));

    if (!layout_e820(map)) {
        printf("The guest's memory map lost ranges that did not fit\n");
    }
    printf("Guest memory map:\n");
    e820_log(map);

    memcpy(layout_low(E820_TABLE), map->entries, map->count * sizeof(struct e820_entry));
    size_t count = map->count;
    kfree(map);
    return count;
}

// The firmware's SMBIOS tables need not be in memory the guest sees, so the
// guest gets a copy, at the top of its RAM, the structure table right after
// the longest entry point there is. Returns the copy's entry point.
static uint32_t smbios_copy(size_t *table_length) {
    *table_length = 0;
    if (core_handoff->smbios_entry == 0) {
        return 0;
    }
    const struct smbios_entry32 *entry = (const void *)(uintptr_t)core_handoff->smbios_entry;
    size_t entry_length = entry->length;
    size_t length = entry->table_length;
    uintptr_t table = entry->table_address;
    if (entry_length > SMBIOS_ENTRY32_MAX_LENGTH) {
        printf("SMBIOS entry point of %zu bytes\n", entry_length);
        return 0;
    }

    size_t size = SMBIOS_ENTRY32_MAX_LENGTH + length;
    uintptr_t base = layout_take(size, 16, E820_RESERVED);
    if (base == 0) {
        printf("No room in the guest's memory for the SMBIOS tables\n");
        return 0;
    }
    uint8_t *copy = kmalloc(size);
    memcpy(copy, entry, entry_length);
    memcpy(copy + SMBIOS_ENTRY32_MAX_LENGTH, (const void *)(uintptr_t)table, length);
    struct smbios_entry32 *copy_entry = (struct smbios_entry32 *)copy;
    copy_entry->table_address = (uint32_t)(base + SMBIOS_ENTRY32_MAX_LENGTH);
    smbios_entry32_checksum(copy_entry);
    guest_mem_phys_write(base, copy, size);
    kfree(copy);
    *table_length = length;
    return base;
}

// The upper memory no option ROM or the CSM16 uses reads as absent, as on a PC
// whose BIOS shadows only its ROMs, for memory managers to map their own
// there. The CSM16 marks where its data begins with an option ROM header.
static void free_uma_absent(void) {
    uintptr_t end = csm.rom_end;
    while (end < BIOS_BASE) {
        const uint8_t *header = layout_low(end);
        if (header[0] == 0x55 && header[1] == 0xaa) {
            break;
        }
        end += OPTION_ROM_ALIGN;
    }
    if (end >= BIOS_BASE) {
        printf("No end found to the free upper memory, keeping it as RAM\n");
        return;
    }
    uintptr_t start = page_up(csm.rom_end);
    end = page_down(end);
    if (start < end) {
        printf(
            "Upper memory %#llx-%#llx is free, and absent\n",
            (unsigned long long)start, (unsigned long long)(end - 1)
        );
        layout_absent(start, end - start);
    }
}

// The option ROMs, the emulated VGA's video BIOS in its space, and what the
// CSM16 keeps read-only from the end of its low memory zone, which it reports
// as that of the free upper memory, are locked as a BIOS locks its shadow RAM.
static void lock_roms(void) {
    uintptr_t roms_end = page_up(csm.rom_end);
    if (roms_end > ROM_AREA_BASE) {
        printf(
            "Option ROMs %#x-%#llx are read-only\n",
            ROM_AREA_BASE, (unsigned long long)(roms_end - 1)
        );
        layout_read_only(ROM_AREA_BASE, roms_end - ROM_AREA_BASE);
    }
    if (csm.card != NULL) {
        size_t size = page_up(VGABIOS_ROM_SIZE);
        printf(
            "The emulated VGA's video BIOS %#llx-%#llx is read-only\n",
            (unsigned long long)csm.vbios_space, (unsigned long long)(csm.vbios_space + size - 1)
        );
        layout_read_only(csm.vbios_space, size);
    }
    uintptr_t start = csm.compat16->uma_address + csm.compat16->uma_size;
    start = page_up(start);
    csm.code_base = csm.image_base;
    if (start >= roms_end && start < ROM_AREA_END) {
        printf(
            "Legacy BIOS %#llx-%#x is read-only\n",
            (unsigned long long)start, ROM_AREA_END - 1
        );
        layout_read_only(start, ROM_AREA_END - start);
        csm.code_base = start;
    }
}

bool csm_boot_begun(void) {
    return csm.code_base != 0;
}

bool csm_boot_bios_code(uintptr_t gpa) {
    return csm.code_base != 0 && gpa >= csm.code_base && gpa < ROM_AREA_END;
}

bool csm_boot_thunk_code(uintptr_t gpa) {
    return gpa >= THUNK_BASE && gpa - THUNK_BASE < (uintptr_t)(csm_thunk_end - csm_thunk_start);
}

// Sets up the call the thunk makes next: function in AX, its table in ES:BX.
static void csm_call(struct vcpu *v, uint16_t function, uintptr_t table) {
    struct vcpu_segment es = { (uint16_t)(table >> 4), 0x93, 0xffff, table & ~(uint32_t)0xf };
    vcpu_set_seg(v, VCPU_SEG_ES, &es);
    v->gprs.rax = function;
    v->gprs.rbx = table & 0xf;
    vcpu_set_rip(v, 0);
}

// The CSM16 learns where the boot table is here, before PrepareToBoot uses it.
static void update_bbs(struct vcpu *v) {
    csm.stage = STAGE_UPDATE_BBS;
    csm_call(v, CSM_COMPAT16_UPDATE_BBS, BOOT_TABLE);
}

// The CSM16 is asked for the emulated VGA's video BIOS's space in the 0xE0000
// block, whole pages, which it takes from its own low memory zone, and which
// are locked as the option ROMs are.
static void ask_vbios_space(struct vcpu *v) {
    csm.vbios_space_asked = true;
    csm.stage = STAGE_VBIOS_SPACE;
    v->gprs.rax = CSM_COMPAT16_GET_TABLE_ADDRESS;
    v->gprs.rbx = TABLE_REGION_E0000;
    v->gprs.rcx = page_up(VGABIOS_ROM_SIZE);
    v->gprs.rdx = PAGE_SIZE;
    vcpu_set_rip(v, 0);
}

// The emulated VGA's video BIOS as an option ROM. The image of the card's own
// VBIOS, where there is one that fits in room bytes, goes at address as it is,
// where drivers read their card's tables (without them, AMD's Windows 7 driver
// gave an Acer Aspire 3's Vega 3 Code 43), and the video BIOS runs from the
// space the CSM16 gave it in its own segment (vgabios_segment()), the option
// ROMs coming after the image, as after a VBIOS on a PC; where the CSM16 gave
// none, the video BIOS goes after the image. It is the host's VGA device's,
// where there is one.
static const struct handoff_pci_rom *emulated_vbios(uintptr_t address, size_t room) {
    static struct handoff_pci_rom rom;
    if (rom.size != 0) {
        return &rom;
    }
    const struct handoff *h = core_handoff;
    const uint8_t *card = NULL;
    size_t card_size = 0;
    if (h->video.vbios_present) {
        card = (const uint8_t *)(uintptr_t)h->video.vbios.image;
        card_size = h->video.vbios.size;
    }
    size_t size;
    uint8_t *image;
    if (card != NULL && csm.vbios_space != 0 && card_size <= room) {
        csm.card = card;
        csm.card_size = card_size;
        csm.card_at = address;
        size = VGABIOS_ROM_SIZE;
        image = page_alloc(page_count(size));
        vgabios_rom_fill(image, csm.vbios_space, NULL, 0);
    } else {
        if (card != NULL && !vgabios_card_fits(card_size, room)) {
            card = NULL;
            card_size = 0;
        }
        size = vgabios_rom_size(card_size);
        image = page_alloc(page_count(size));
        vgabios_rom_fill(image, address, card, card_size);
    }
    if (card != NULL) {
        printf(
            "The card's VBIOS image is at %#llx as it is, and the emulated VGA's video BIOS, "
            "which runs instead, at %#llx\n",
            (unsigned long long)address, (unsigned long long)vgabios_segment() << 4
        );
    }
    if (h->video.vga_present) {
        rom.address = h->video.vga_device;
        rom.vendor_id = h->video.vga_vendor_id;
        rom.device_id = h->video.vga_device_id;
    }
    rom.base_class = 0x03;
    rom.size = size;
    rom.image = (uint64_t)(uintptr_t)image;
    return &rom;
}

// Runs the next option ROM that fits, or moves on to the boot.
static void next_rom(struct vcpu *v) {
    const struct handoff *h = core_handoff;
    bool video = vga_emulated() || (h->video.vbios_present && h->video.vbios_trusted);
    size_t rom_count = h->pci_rom_count + (video ? 1 : 0);
    // Option ROMs go up to the start of the CSM16's upper memory area (Intel
    // CSM Specification 0.98, 3.3.2.1, UmaAddress), which SeaBIOS gives as
    // where its own low memory zone's allocations begin, the 0xE0000 block's
    // free part included.
    uint32_t rom_max = csm.compat16->uma_address;
    if (rom_max <= ROM_AREA_BASE || rom_max > BIOS_BASE) {
        printf(
            "The CSM16's upper memory area starts at %#x, so option ROMs end at %#llx\n",
            rom_max, (unsigned long long)csm.image_base
        );
        rom_max = (uint32_t)csm.image_base;
    }
    size_t room = rom_max > csm.rom_end ? rom_max - csm.rom_end : 0;
    if (video && csm.roms_done == 0 && vga_emulated() && h->video.vbios_present
     && !csm.vbios_space_asked && h->video.vbios.size <= room) {
        ask_vbios_space(v);
        return;
    }

    for (; csm.roms_done < rom_count; csm.roms_done++) {
        const struct handoff_pci_rom *rom;
        bool emulated = video && csm.roms_done == 0 && vga_emulated();
        if (video && csm.roms_done == 0) {
            room = rom_max > csm.rom_end ? rom_max - csm.rom_end : 0;
            rom = emulated ? emulated_vbios(csm.rom_end, room) : &h->video.vbios;
        } else {
            rom = &h->pci_roms[csm.roms_done - (video ? 1 : 0)];
        }
        // The video BIOS in its space needs room only for the card's image.
        bool apart = emulated && csm.card != NULL;
        uintptr_t place = apart ? csm.vbios_space : csm.rom_end;
        size_t needs = apart ? csm.card_size : rom->size;

        int bus = pci_plan_guest_bus(rom->address.segment, rom->address.bus);
        if (bus < 0) {
            printf(
                "Not running the option ROM of " HANDOFF_PCI_ADDRESS_FMT
                ", which the guest does not have\n",
                HANDOFF_PCI_ADDRESS_ARGS(rom->address)
            );
            if (apart) {
                csm.card = NULL;
            }
            continue;
        }
        if (csm.rom_end > rom_max || needs > rom_max - csm.rom_end) {
            printf(
                "No room for the option ROM of %02x:%02x.%x, %zu bytes at %#llx\n",
                rom->address.bus, rom->address.devfn >> 3, rom->address.devfn & 7, needs,
                (unsigned long long)csm.rom_end
            );
            if (apart) {
                csm.card = NULL;
            }
            continue;
        }

        memcpy(layout_low(place), (const void *)(uintptr_t)rom->image, rom->size);
        uintptr_t run_at = emulated ? (uintptr_t)vgabios_segment() << 4 : csm.rom_end;
        struct csm_oprom_params params = {
            .compat16 = csm.compat16,
            .segment = (uint16_t)(run_at >> 4),
            .address = rom->address,
            .bbs_table = BBS_TABLE,
            .bbs_entry_count = csm.bbs_count
        };
        params.address.segment = 0;
        params.address.bus = (uint8_t)bus;
        csm_fill_oprom_table(layout_low(OPROM_TABLE), &params);
        printf(
            "Running the option ROM of %02x:%02x.%x (%04x:%04x) at %#llx\n",
            rom->address.bus, rom->address.devfn >> 3, rom->address.devfn & 7, rom->vendor_id,
            rom->device_id, (unsigned long long)run_at
        );
        csm.rom_at = (uint32_t)run_at;
        csm.stage = STAGE_DISPATCH_OPROM;
        csm_call(v, CSM_COMPAT16_DISPATCH_OPROM, OPROM_TABLE);
        return;
    }

    update_bbs(v);
}

void csm_boot_returned(struct vcpu *v) {
    uint16_t status = (uint16_t)v->gprs.rsi;
    dma_report_faults();

    switch (csm.stage) {
        case STAGE_INITIALIZE: {
            printf("Legacy BIOS initialised, status %#x\n", status);
            next_rom(v);
            break;
        }
        case STAGE_DISPATCH_OPROM: {
            // What the ROM keeps once initialised, which may be less than it
            // was.
            size_t size = *(uint8_t *)layout_low(csm.rom_at + 2) * (uint32_t)512;
            printf("Option ROM done, status %#x, %zu bytes kept\n", status, size);
            if (csm.card != NULL && csm.rom_at == csm.vbios_space) {
                csm.rom_end = align_up(csm.card_at + csm.card_size, OPTION_ROM_ALIGN);
            } else {
                csm.rom_end = align_up(csm.rom_at + size, OPTION_ROM_ALIGN);
            }
            csm.roms_done++;
            next_rom(v);
            break;
        }
        case STAGE_UPDATE_BBS: {
            printf("Legacy BIOS has the BBS table, status %#x\n", status);
            csm.stage = STAGE_PREPARE_TO_BOOT;
            csm_call(v, CSM_COMPAT16_PREPARE_TO_BOOT, BOOT_TABLE);
            break;
        }
        case STAGE_PREPARE_TO_BOOT: {
            printf("Legacy BIOS ready to boot, status %#x\n", status);
            // Only now, as the CSM16 clears the option ROM area above the ROMs
            // it ran as it gets ready to boot, which is all of it where none
            // came after the image.
            if (csm.card != NULL) {
                memcpy(layout_low(csm.card_at), csm.card, csm.card_size);
            }
            free_uma_absent();
            lock_roms();
            csm.stage = STAGE_BOOT;
            csm_call(v, CSM_COMPAT16_BOOT, 0);
            break;
        }
        case STAGE_VBIOS_SPACE: {
            uintptr_t space = ((uintptr_t)vcpu_seg_selector(v, VCPU_SEG_DS) << 4)
                            + (uint16_t)v->gprs.rbx;
            size_t size = page_up(VGABIOS_ROM_SIZE);
            if (status == 0 && space % PAGE_SIZE == 0 && space >= ROM_AREA_BASE
             && space <= BIOS_BASE - size) {
                csm.vbios_space = space;
            } else {
                printf(
                    "The CSM16 gives the emulated VGA's video BIOS no space of its own, "
                    "status %#x\n",
                    status
                );
            }
            next_rom(v);
            break;
        }
        case STAGE_BOOT: {
            printf("The legacy BIOS found nothing to boot, status %#x\n", status);
            vcpu_set_rip(v, csm_thunk_halt - csm_thunk_start);
            break;
        }
    }
}

#define PCI_INTERRUPT_LINE_NONE 0xff

static bool same_function(struct pci_cfg_addr a, struct pci_cfg_addr b) {
    return a.segment == b.segment && a.bus == b.bus && a.device == b.device
        && a.function == b.function;
}

// In PIC mode, PCI devices interrupt on the ISA IRQs the hypervisor picks,
// which software finds in their Interrupt Line registers, as a BIOS writes
// them: PCI Local Bus Specification 3.0, 6.2.4.
static void pci_interrupts(void) {
    size_t count;
    const struct acpi_irq_pci_route *routes = acpi_irq_pci_routes(&count);
    struct irq_pci_line *lines = kmalloc(count * sizeof(struct irq_pci_line));
    for (size_t i = 0; i < count; i++) {
        lines[i] = (struct irq_pci_line){ routes[i].gsi, routes[i].level, routes[i].active_low };
    }
    irq_route_pci(lines, count, acpi_irq_isa_claimed());
    kfree(lines);

    const struct pci_enum_topology *topology = pci_enum_topology();
    for (size_t i = 0; i < topology->function_count; i++) {
        const struct pci_enum_function *f = &topology->functions[i];
        if (f->interrupt_pin == 0 || f->interrupt_pin > 4) {
            continue;
        }
        uint32_t line = PCI_INTERRUPT_LINE_NONE;
        for (size_t j = 0; j < count; j++) {
            if (same_function(routes[j].addr, f->addr) && irq_isa_irq(routes[j].gsi) >= 0) {
                line = (uint32_t)irq_isa_irq(routes[j].gsi);
            }
        }
        pci_cfg_write(f->addr, PCI_INTERRUPT_LINE, 1, line);
    }
}

#define PCI_DOMAIN "/pci@i0cf8"
#define PCI_DOMAIN_LENGTH 10

static bool hex_value(char c, unsigned int *digit) {
    if (c >= '0' && c <= '9') {
        *digit = (unsigned int)(c - '0');
    } else if (c >= 'a' && c <= 'f') {
        *digit = (unsigned int)(c - 'a' + 10);
    } else {
        return false;
    }
    return true;
}

// A hexadecimal number at *at, which moves past it.
static bool hex_number(const char *line, size_t length, size_t *at, uint32_t *n) {
    unsigned int digit;
    *n = 0;
    size_t first = *at;
    while (*at < length && *at - first < 8 && hex_value(line[*at], &digit)) {
        *n = *n << 4 | digit;
        (*at)++;
    }
    return *at != first;
}

// The legacy BIOS's name for the root bus whose numbers are at *at, which
// moves past them: that of the guest's bus 0, or of the port in the bus's
// place. Returns the name's length, or -1 where the guest has not the bus.
static int root_name(const char *line, size_t length, size_t *at, char *name, size_t size) {
    uint32_t segment;
    uint32_t bus;
    if (!hex_number(line, length, at, &segment) || *at >= length || line[*at] != ':') {
        return -1;
    }
    (*at)++;
    const struct pci_plan *plan = pci_plan();
    if (!hex_number(line, length, at, &bus) || plan == NULL) {
        return -1;
    }
    for (size_t r = 0; r < plan->root_count; r++) {
        const struct pci_plan_root *root = &plan->roots[r];
        if (root->segment != segment || root->bus != bus) {
            continue;
        }
        if (r == plan->primary) {
            return snprintf(name, size, PCI_DOMAIN);
        }
        for (size_t k = 0; k < plan->port_count; k++) {
            const struct pci_plan_port *port = &plan->ports[k];
            if (port->root == r && port->function == 0) {
                return snprintf(name, size, PCI_DOMAIN "/pci-bridge@%x", port->device);
            }
            if (port->root == r) {
                return snprintf(
                    name, size, PCI_DOMAIN "/pci-bridge@%x,%x",
                    port->device, port->function
                );
            }
        }
    }
    return -1;
}

// A line of the loader's boot order list as the guest has the PCI buses: the
// loader puts the numbers of a root bus other than segment 0's bus 0 after
// "/pci@i0cf8,". Returns the line's length, or 0 where it does not fit or the
// guest has not the root bus.
static size_t boot_order_line(const char *line, size_t length, char *out, size_t size) {
    char prefix[32];
    int prefix_length = 0;
    size_t at = PCI_DOMAIN_LENGTH + 1;
    if (length > at && memcmp(line, PCI_DOMAIN ",", at) == 0) {
        prefix_length = root_name(line, length, &at, prefix, sizeof(prefix));
        if (prefix_length <= 0 || (size_t)prefix_length >= sizeof(prefix)) {
            return 0;
        }
    } else {
        at = 0;
    }
    size_t total = (size_t)prefix_length + (length - at);
    if (total >= size) {
        return 0;
    }
    memcpy(out, prefix, (size_t)prefix_length);
    memcpy(out + prefix_length, line + at, length - at);
    return total;
}

// The CSM16 copies the list while it initialises. A list too long for the
// tables loses its last lines.
static void boot_order(void) {
    const char *list = core_handoff->boot_order;
    char *to = layout_low(BOOT_ORDER);
    size_t room = FLOPPY_B - BOOT_ORDER - 1;
    size_t used = 0;
    size_t at = 0;
    while (at < HANDOFF_MAX_BOOT_ORDER && list[at] != 0) {
        size_t end = at;
        while (end < HANDOFF_MAX_BOOT_ORDER && list[end] != 0 && list[end] != '\n') {
            end++;
        }
        size_t n = boot_order_line(list + at, end - at, to + used, room - used);
        if (n != 0 && used + n + 1 <= room) {
            used += n;
            to[used++] = '\n';
        }
        at = end < HANDOFF_MAX_BOOT_ORDER && list[end] == '\n' ? end + 1 : end;
    }
    if (used == 0) {
        return;
    }
    to[used] = 0;
    csm.compat16->boot_order_pointer = BOOT_ORDER;
}

void csm_boot_start(struct vcpu *v) {
    const struct handoff *h = core_handoff;

    size_t image_size = (uint32_t)(seabios_csm_end - seabios_csm);
    if (image_size > ROM_AREA_END - ROM_AREA_BASE) {
        panic("The legacy BIOS image is %zu bytes, too large\n", image_size);
    }
    csm.image_base = ROM_AREA_END - image_size;
    memcpy(layout_low(csm.image_base), seabios_csm, image_size);
    layout_bios_flash(seabios_csm, image_size);
    csm.compat16 = csm_find_compat16_table(layout_low(csm.image_base), image_size);
    if (csm.compat16 == NULL) {
        panic("No CSM16 table in the legacy BIOS image\n");
    }

    uint8_t *thunk = layout_low(THUNK_BASE);
    memcpy(thunk, csm_thunk_start, csm_thunk_end - csm_thunk_start);
    uint16_t entry[] = {
        csm.compat16->compatibility16_call_offset, csm.compat16->compatibility16_call_segment
    };
    memcpy(thunk + (csm_thunk_entry - csm_thunk_start), entry, sizeof(entry));

    memset(layout_low(INIT_TABLE), 0, TABLES_END - INIT_TABLE);
    pci_interrupts();
    // The CSM16 copies them where legacy software looks for them.
    size_t mp_length = mptable_build(layout_low(MP_TABLE), LEGACY_TABLE_SIZE, MP_TABLE);
    size_t pir_length = pir_build(layout_low(PIR_TABLE), LEGACY_TABLE_SIZE);
    if (pir_length != 0) {
        csm.compat16->irq_routing_table_pointer = PIR_TABLE;
        csm.compat16->irq_routing_table_length = pir_length;
    }
    // The copies come before the map that shows them.
    uint8_t rsdp[GUEST_ACPI_RSDP_SIZE];
    bool acpi = guest_acpi_build(rsdp);
    size_t smbios_length;
    uint32_t smbios = smbios_copy(&smbios_length);
    size_t e820_count = e820_build();
    csm.compat16->e820_pointer = E820_TABLE;
    csm.compat16->e820_length = e820_count * sizeof(struct e820_entry);
    const struct pci_plan *plan = pci_plan();
    if (plan != NULL && plan->ecam != 0) {
        csm.compat16->pci_express_base = (uint32_t)plan->ecam;
    }
    if (csm.compat16->table_length >= offsetof(struct csm_compat16_table, boot_order_pointer)) {
        csm.compat16->hypervisor_interface = HYPERCALL_INTERFACE;
    } else {
        printf("The legacy BIOS predates the hypervisor's interface\n");
    }
    if (csm.compat16->table_length >= offsetof(struct csm_compat16_table, floppy_a_pointer)) {
        boot_order();
    } else {
        printf("The legacy BIOS takes no boot order, ordering by controller\n");
    }
    if (csm.compat16->table_length >= offsetof(struct csm_compat16_table, zip_mode)
     && h->config.floppy_a[0] != 0) {
        memcpy(layout_low(FLOPPY_A), h->config.floppy_a, HANDOFF_FLOPPY_MODEL_MAX);
        csm.compat16->floppy_a_pointer = FLOPPY_A;
    }
    if (csm.compat16->table_length >= offsetof(struct csm_compat16_table, floppy_b_pointer)) {
        csm.compat16->zip_mode = h->config.zip_mode + 1;
    }
    if (csm.compat16->table_length >= sizeof(struct csm_compat16_table)
     && h->config.floppy_b[0] != 0) {
        memcpy(layout_low(FLOPPY_B), h->config.floppy_b, HANDOFF_FLOPPY_MODEL_MAX);
        csm.compat16->floppy_b_pointer = FLOPPY_B;
    }
    bool rsdp_failed = acpi
                    && !csm_copy_rsdp(
                           layout_low(csm.image_base), csm.image_base, image_size, csm.compat16,
                           rsdp
                       );
    if (rsdp_failed) {
        printf("Cannot hand the ACPI RSDP to the legacy BIOS\n");
        acpi = false;
    }
    if (acpi) {
        acpi_save_guest(csm.compat16->acpi_rsd_ptr_pointer);
    }
    cbtable_build(acpi ? csm.compat16->acpi_rsd_ptr_pointer : 0);
    csm_compat16_table_checksum(csm.compat16);

    uint32_t high_pmm = layout_take(HIGH_PMM_SIZE, HIGH_PMM_ALIGN, E820_RAM);
    if (high_pmm == 0) {
        panic("No room below 4 GiB for the legacy BIOS's memory\n");
    }
    struct csm_init_params init = {
        .low_pmm = LOW_PMM_BASE,
        .low_pmm_size = LOW_PMM_SIZE,
        .high_pmm = high_pmm,
        .high_pmm_size = HIGH_PMM_SIZE,
        .thunk = THUNK_BASE,
        .thunk_size = TABLES_END - THUNK_BASE
    };
    csm_fill_init_table(layout_low(INIT_TABLE), &init);

    // At the guest's PCI addresses, which are all in segment 0.
    size_t entries = h->block_device_count != 0 ? h->block_device_count : 1;
    struct handoff_block_device *devices = kmalloc(entries * sizeof(struct handoff_block_device));
    for (size_t i = 0; i < h->block_device_count; i++) {
        devices[i] = h->block_devices[i];
        struct handoff_pci_address *a = &devices[i].address;
        int bus = pci_plan_guest_bus(a->segment, a->bus);
        a->segment = bus >= 0 ? 0 : UINT16_MAX;
        a->bus = bus >= 0 ? (uint8_t)bus : 0;
    }
    csm.bbs_count = csm_fill_bbs_table(
        layout_low(BBS_TABLE), CSM_BBS_MAX_ENTRIES, devices, h->block_device_count
    );
    kfree(devices);
    struct csm_boot_params boot = {
        .rsdp = acpi ? csm.compat16->acpi_rsd_ptr_pointer : 0,
        .smbios_entry = smbios,
        .smbios_table_length = smbios_length,
        .bbs_table = BBS_TABLE,
        .bbs_entry_count = csm.bbs_count,
        .mp_floating_pointer = mp_length != 0 ? MP_TABLE : 0,
        .e820_entry_count = e820_count
    };
    csm_fill_boot_table(layout_low(BOOT_TABLE), &boot);

    printf(
        "Legacy BIOS at %#llx, %zu bytes, entry %04x:%04x, high memory at %#x\n",
        (unsigned long long)csm.image_base, image_size, entry[1], entry[0], high_pmm
    );

    vcpu_set_real_mode(v, THUNK_BASE >> 4, 0);
    struct vcpu_segment stack = { THUNK_BASE >> 4, 0x93, 0xffff, THUNK_BASE };
    vcpu_set_seg(v, VCPU_SEG_SS, &stack);
    vcpu_set_rsp(v, THUNK_STACK_TOP - THUNK_BASE);
    csm.rom_end = ROM_AREA_BASE;
    csm.stage = STAGE_INITIALIZE;
    csm_call(v, CSM_COMPAT16_INITIALIZE_YOURSELF, INIT_TABLE);
}
