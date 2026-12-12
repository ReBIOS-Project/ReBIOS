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

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <efi.h>
#include <uacpi/sleep.h>
#include <uacpi/status.h>
#include <hw/power.h>
#include <hw/acpi.h>
#include <hw/i8042.h>
#include <hw/pci_cfg.h>
#include <lib/log.h>
#include <lib/time.h>
#include <sys/efi_runtime.h>
#include <sys/x86.h>

#define RESET_WAIT_US 100000
// How long the keyboard controller gets to take the command, as Linux 7.3.8's
// kb_wait() gives it (arch/x86/kernel/reboot.c).
#define KBC_WAIT_POLLS 0x10000
#define KBC_POLL_US 2

// What Linux 7.3.8 writes to the reset control register: a hard reset, and for
// a cold one, the power cycled.
#define RST_CNT_WARM (RST_CNT_SYS_RST | RST_CNT_RST_CPU)
#define RST_CNT_COLD (RST_CNT_SYS_RST | RST_CNT_RST_CPU | RST_CNT_FULL_RST)
#define RST_CNT_SETUP_US 50

static _Atomic(void (*)(void)) keeper;

void power_set_keeper(void (*keep)(void)) {
    atomic_store_explicit(&keeper, keep, memory_order_release);
}

static void keep(void) {
    void (*keep_state)(void) = atomic_exchange_explicit(&keeper, NULL, memory_order_acq_rel);
    if (keep_state != NULL) {
        keep_state();
    }
}

// Asks the reset control register at CF9h, where the configuration ports
// beside it answer, as Linux 7.3.8 does.
static void chipset_reset(uint8_t code) {
    if (!pci_cfg_ports_answer()) {
        return;
    }
    uint8_t other = (uint8_t)(inb(RST_CNT) & ~code);
    outb(RST_CNT, (uint8_t)(other | RST_CNT_SYS_RST));
    time_udelay(RST_CNT_SETUP_US);
    outb(RST_CNT, (uint8_t)(other | code));
    time_udelay(RESET_WAIT_US);
}

// ACPI's reset register, then the keyboard controller's reset line where there
// is a controller, then the reset control register, as Linux 7.3.8 restarts.
// The firmware's service comes after them, as a Dell Inspiron 7700's jumps to
// address 2 by now. A warm reset asks the reset control register first, as a
// PC's resets keep its power, which a firmware's may not: an ASRock X570 PG4's
// ACPI register, an SMI, turned the machine off and on.
void power_reset(bool warm) {
    printf("Resetting the machine%s\n", warm ? "" : ", asking for its power to be cycled");
    keep();
    log_keep();
    if (warm) {
        chipset_reset(RST_CNT_WARM);
    }
    if (acpi_init()) {
        uacpi_reboot();
        time_udelay(RESET_WAIT_US);
    }
    if (i8042_present()) {
        for (size_t i = 0; i < KBC_WAIT_POLLS; i++) {
            if ((inb(I8042_PORT_COMMAND) & I8042_STATUS_INPUT_FULL) == 0) {
                break;
            }
            time_udelay(KBC_POLL_US);
        }
        outb(I8042_PORT_COMMAND, I8042_COMMAND_PULSE_RESET);
        time_udelay(RESET_WAIT_US);
    }
    chipset_reset(warm ? RST_CNT_WARM : RST_CNT_COLD);
    efi_runtime_reset_system(warm ? EFI_RESET_WARM : EFI_RESET_COLD);
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) null_idt = { 0, 0 };
    asm volatile (
        "lidtq %[null_idt]\n\t"
        "int3"
        :
        : [null_idt] "m"(null_idt)
        : "memory"
    );
    x86_halt_forever();
}

// ACPI's S5, as Linux 7.3.8 powers off. The firmware's service comes after it,
// for the reason it does in power_reset().
void power_off(void) {
    printf("Powering the machine off\n");
    keep();
    log_keep();
    if (acpi_init()) {
        // A _PTS that fails stops nothing, as Linux 7.3.8 ignores what the
        // preparation returns (acpi_sleep_prepare()); a missing \_S5 leaves no
        // sleep type to enter.
        uacpi_status status = uacpi_prepare_for_sleep_state(UACPI_SLEEP_STATE_S5);
        if (status != UACPI_STATUS_OK) {
            printf(
                "Preparing for ACPI S5 failed, entering it all the same: %s\n",
                uacpi_status_to_string(status)
            );
        }
        status = uacpi_enter_sleep_state(UACPI_SLEEP_STATE_S5);
        printf("Cannot enter ACPI S5: %s\n", uacpi_status_to_string(status));
    }
    efi_runtime_reset_system(EFI_RESET_SHUTDOWN);
    panic("Cannot power the machine off\n");
}
