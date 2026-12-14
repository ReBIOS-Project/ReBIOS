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
#include <uacpi/acpi.h>
#include <uacpi/namespace.h>
#include <uacpi/platform/types.h>
#include <uacpi/status.h>
#include <uacpi/tables.h>
#include <uacpi/types.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <virt/rtc.h>
#include <core.h>
#include <handoff.h>
#include <hw/acpi.h>
#include <hw/cmos.h>
#include <hw/isa.h>
#include <hw/power.h>
#include <lib/log.h>
#include <lib/spinlock.h>
#include <lib/time.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/cpu.h>
#include <sys/efi_runtime.h>
#include <sys/smp.h>
#include <sys/x86.h>
#include <virt/hpet.h>
#include <virt/hv_timer.h>
#include <virt/io.h>
#include <virt/irq.h>
#include <virt/layout.h>
#include <virt/vcpu.h>
#include <virt/virt.h>

// The guest's RTC and CMOS RAM, as the ICH10 has them (datasheet 319973-003,
// 13.6): the machine's RTC keeps the time, unless the firmware says it has
// none or it does not count, while the RAM, the extended bank, and the NMI
// mask bit of the index are the guest's own, so that the guest cannot touch
// the firmware's settings. While the guest's index selects one of the
// machine's time, alarm, or date alarm registers, the machine's index selects
// it too, and the vCPUs that access the data port reach it themselves, without
// exits, until the index moves on or the AML needs the ports. The interrupts
// are the hypervisor's, whose registers A, B, and C are the guest's own, and
// the machine's RTC interrupts nothing, as some machines' RTCs fail to deliver
// them. Without a working RTC, an MC146818 is emulated.

// The first FADT with the CMOS RTC Not Present flag, ACPI 5.0's.
#define FADT_REVISION_NO_CMOS_RTC 5

#define PORT_FIRST 0x70
#define PORT_COUNT 8
// 74h-77h alias 70h-73h, but the standard index reads back from 74h alone,
// without its NMI mask bit (13.6.1).
#define OFFSET_INDEX 0
#define OFFSET_TARGET 1
#define OFFSET_EXT_INDEX 2
#define OFFSET_EXT_TARGET 3
#define OFFSET_ALIAS 4
#define INDEX_MASK 0x7f
#define BANK_SIZE 128

#define REG_SECONDS 0x00
#define REG_SECONDS_ALARM 0x01
#define REG_MINUTES 0x02
#define REG_MINUTES_ALARM 0x03
#define REG_HOURS 0x04
#define REG_HOURS_ALARM 0x05
#define REG_DAY_OF_WEEK 0x06
#define REG_DAY 0x07
#define REG_MONTH 0x08
#define REG_YEAR 0x09
#define REG_A 0x0a
#define REG_B 0x0b
#define REG_C 0x0c
#define REG_D 0x0d
#define CLOCK_REGS 0x0e

#define A_UIP 0x80
#define A_DV_MASK 0x70
#define A_DV_NORMAL 0x20
#define A_RS_MASK 0x0f
#define B_SET 0x80
#define B_PIE 0x40
#define B_AIE 0x20
#define B_UIE 0x10
#define B_BINARY 0x04
#define B_24_HOUR 0x02
#define B_DSE 0x01
// What of register B the machine's RTC gets: how it counts, and not what it
// interrupts.
#define B_MACHINE (B_SET | B_BINARY | B_24_HOUR | B_DSE)
#define C_IRQF 0x80
#define C_PF 0x40
#define C_AF 0x20
#define C_UF 0x10
#define D_VRT 0x80
#define D_DATE_ALARM 0x3f
#define HOURS_PM 0x80
// An alarm byte with both top bits set matches any value (MC146818).
#define ALARM_ANY 0xc0

// The PC/AT's CMOS RAM, as BIOSes keep it.
#define RAM_SHUTDOWN_STATUS 0x0f
#define RAM_EQUIPMENT 0x14
#define RAM_BASE_MEMORY 0x15
#define RAM_EXT_MEMORY 0x17
#define RAM_CHECKSUM 0x2e
#define RAM_EXT_MEMORY_POST 0x30
#define RAM_CENTURY 0x32
#define RAM_CHECKSUM_FIRST 0x10
#define RAM_CHECKSUM_LAST 0x2d
#define EQUIPMENT_FPU 0x02
#define BASE_MEMORY_KIB 640
#define EXT_MEMORY_KIB_MAX 0xffff
// The shutdown status, which a BIOS reads at its reset vector, with which
// SeaBIOS's handle_resume() goes on to the OS's waking vector.
#define SHUTDOWN_S3_RESUME 0xfe

// The update starts within this of UIP's rise (13.6.2.1).
#define UIP_US 244
// How long an update may hold the time registers, and the seconds of the
// machine's RTC may take to change after rtc_sample().
#define UPDATE_WAIT_US 2500
#define COUNT_WAIT_MS 1100
// The 32.768 kHz oscillator's ticks of the shortest periodic interrupt rates.
#define OSCILLATOR_HZ 32768
// Whole steps of the emulated clock's updates, as their alarms need, while
// interrupts want them, else a leap.
#define STEPS_MAX 4
// The machine's seconds are watched while the guest's update or alarm
// interrupts want them, as Linux 7.3's HPET emulation of the RTC's watches
// them, at 64 Hz (arch/x86/kernel/hpet.c, DEFAULT_RTC_INT_FREQ), and each
// millisecond from shortly before the next update, once one was seen; a watch
// that has seen none for this long after starts again.
#define WATCH_HZ 64
#define WATCH_NEAR_US 1000
#define WATCH_LOST_MS 50

#define SECONDS_PER_DAY 86400
#define EPOCH_WEEKDAY 4

// The firmware's clocks, which count while the machine sleeps.
#define FIRMWARE_CLOCK_NONE 0
#define FIRMWARE_CLOCK_TAD 1
#define FIRMWARE_CLOCK_GET_TIME 2

#define KEPT_ATTRIBUTES \
    (EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS)

struct civil {
    int64_t year;
    unsigned int month;
    unsigned int day;
    unsigned int hour;
    unsigned int minute;
    unsigned int second;
    unsigned int weekday;
};

static struct spinlock lock;
static bool real;
static uint8_t century;
static uint8_t day_alarm_index;
static uint8_t month_alarm_index;
static uint8_t index;
static uint8_t ext_index;
static uint8_t ram[BANK_SIZE];
static uint8_t ext_ram[BANK_SIZE];
// Both banks as the next start finds them, as ram_keep() last kept them or
// ram_init() set them up.
static uint8_t kept[HANDOFF_CMOS_SIZE];
static uint16_t kept_name[] = HANDOFF_CMOS_VARIABLE;
static struct efi_guid kept_guid = HANDOFF_VARIABLE_GUID;

// Whether the firmware's ACPI lists the machine's RTC.
static bool listed;
static uint8_t sampled_seconds;
static uint64_t sampled_tsc;
static bool sampled;

// The emulated clock: its time and date registers, counting from second_tsc
// unless stopped, each as the guest wrote it or the clock's last update left
// it, as an MC146818 keeps them, its day of the week, 0 for Sunday, its own;
// and its other registers.
static struct civil clock;
static uint64_t second_tsc;
static uint8_t reg_a = A_DV_NORMAL;
static uint8_t reg_b = B_24_HOUR;
static uint8_t reg_c;
static uint8_t date_alarm;
static uint8_t alarms[3];
static uint64_t periodic_tsc;
static struct hv_timer timer;

// The look at the machine's time: the seconds it last saw, or -1, and their
// time of day, when it last looked, when the watch looks next, and, once it
// saw an update just after a look, when the next may come at the earliest.
static int watched_second = -1;
static unsigned int watched_time;
static uint64_t watched_tsc;
static uint64_t watch_tsc;
static uint64_t update_from_tsc;
static bool update_known;

// What rtc_sleep() read of the firmware's clock, and when.
static unsigned int sleep_clock;
static int64_t sleep_time;
static uint64_t sleep_tsc;

// Howard Hinnant's days_from_civil() and civil_from_days().
static int64_t days_from_civil(int64_t y, unsigned int m, unsigned int d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned int yoe = (unsigned int)(y - era * 400);
    unsigned int doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    unsigned int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static void civil_from_days(int64_t z, int64_t *y, unsigned int *m, unsigned int *d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned int doe = (unsigned int)(z - era * 146097);
    unsigned int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    unsigned int doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned int mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int64_t)yoe + era * 400 + (*m <= 2);
}

static int64_t days_of(int64_t s) {
    return s >= 0 ? s / SECONDS_PER_DAY : (s - SECONDS_PER_DAY + 1) / SECONDS_PER_DAY;
}

static struct civil civil_from_seconds(int64_t s) {
    int64_t days = days_of(s);
    int64_t in_day = s - days * SECONDS_PER_DAY;
    struct civil c;
    civil_from_days(days, &c.year, &c.month, &c.day);
    c.hour = (unsigned int)(in_day / 3600);
    c.minute = (unsigned int)(in_day / 60 % 60);
    c.second = (unsigned int)(in_day % 60);
    c.weekday = (unsigned int)(((days + EPOCH_WEEKDAY) % 7 + 7) % 7);
    return c;
}

static int64_t seconds_from_civil(const struct civil *c) {
    int64_t days = days_from_civil(c->year, c->month, c->day);
    return days * SECONDS_PER_DAY + (int64_t)c->hour * 3600 + (int64_t)c->minute * 60
         + c->second;
}

// Moves the clock on by n seconds, as its updates do: its date as a valid
// one's, and its day of the week by the days that pass.
static void clock_add(int64_t n) {
    int64_t before = seconds_from_civil(&clock);
    unsigned int weekday = clock.weekday;
    clock = civil_from_seconds(before + n);
    int64_t days = days_of(before + n) - days_of(before);
    clock.weekday = (unsigned int)(((int64_t)weekday + days % 7 + 7) % 7);
}

// A register's value in the clock's data mode, and back, as an MC146818 keeps
// no check of what it is given.
static uint8_t encode(unsigned int value) {
    if ((reg_b & B_BINARY) != 0) {
        return (uint8_t)value;
    }
    return (uint8_t)((value / 10 % 10) << 4 | value % 10);
}

static unsigned int decode(uint8_t value) {
    if ((reg_b & B_BINARY) != 0) {
        return value;
    }
    return (unsigned int)(value >> 4) * 10 + (value & 0x0f);
}

static uint8_t encode_hours(unsigned int hour) {
    if ((reg_b & B_24_HOUR) != 0) {
        return encode(hour);
    }
    unsigned int twelve = hour % 12 != 0 ? hour % 12 : 12;
    return (uint8_t)(encode(twelve) | (hour >= 12 ? HOURS_PM : 0));
}

static unsigned int decode_hours(uint8_t value) {
    if ((reg_b & B_24_HOUR) != 0) {
        return decode(value);
    }
    unsigned int twelve = decode(value & (uint8_t)~HOURS_PM) % 12;
    return twelve + ((value & HOURS_PM) != 0 ? 12 : 0);
}

static bool stopped(void) {
    return (reg_b & B_SET) != 0 || (reg_a & A_DV_MASK) != A_DV_NORMAL;
}

static bool alarm_matches(void) {
    const struct civil *c = &clock;
    uint8_t now[] = { encode(c->second), encode(c->minute), encode_hours(c->hour) };
    for (size_t i = 0; i < 3; i++) {
        if ((alarms[i] & ALARM_ANY) != ALARM_ANY && alarms[i] != now[i]) {
            return false;
        }
    }
    uint8_t day = date_alarm & D_DATE_ALARM;
    return day == 0 || decode(day) == c->day;
}

static uint64_t periodic_period(void) {
    unsigned int rs = reg_a & A_RS_MASK;
    if (rs == 0) {
        return 0;
    }
    // Rates 1 and 2 are 8's and 9's.
    unsigned int tap = rs <= 2 ? rs + 7 : rs;
    return time_tsc_hz() * ((uint64_t)1 << (tap - 1)) / OSCILLATOR_HZ;
}

static bool irq_wanted(void) {
    return ((reg_c & C_PF) != 0 && (reg_b & B_PIE) != 0)
        || ((reg_c & C_AF) != 0 && (reg_b & B_AIE) != 0)
        || ((reg_c & C_UF) != 0 && (reg_b & B_UIE) != 0);
}

// Where the guest's HPET has the legacy replacement route, its timer 1 has IRQ
// 8, and the RTC interrupts nothing (IA-PC HPET Specification 1.0a, 2.4.2.1).
static void update_line(void) {
    bool wanted = irq_wanted();
    reg_c = (uint8_t)((reg_c & ~C_IRQF) | (wanted ? C_IRQF : 0));
    if (!hpet_replaces_pit()) {
        irq_isa_set(ISA_IRQ_RTC, wanted);
    }
}

void rtc_hpet_route_changed(void) {
    spinlock_acquire(&lock);
    if (hpet_replaces_pit()) {
        irq_isa_set(ISA_IRQ_RTC, false);
    } else {
        update_line();
    }
    spinlock_release(&lock);
}

// Brings the clock to now, its updates setting UF, and AF where the alarm
// matched.
static void advance(uint64_t now) {
    uint64_t hz = time_tsc_hz();
    if (real) {
        // The machine's RTC keeps the time, which the watch follows.
    } else if (stopped()) {
        second_tsc = now;
    } else if (now >= second_tsc + hz) {
        uint64_t elapsed = (now - second_tsc) / hz;
        second_tsc += elapsed * hz;
        if (elapsed <= STEPS_MAX) {
            for (size_t i = 0; i < elapsed; i++) {
                clock_add(1);
                if (alarm_matches()) {
                    reg_c |= C_AF;
                }
            }
        } else {
            clock_add((int64_t)elapsed);
            if (alarm_matches()) {
                reg_c |= C_AF;
            }
        }
        reg_c |= C_UF;
    }
    uint64_t period = periodic_period();
    if (period != 0 && now >= periodic_tsc + period) {
        periodic_tsc += (now - periodic_tsc) / period * period;
        reg_c |= C_PF;
    }
}

static void schedule(uint64_t now) {
    uint64_t deadline = 0;
    uint64_t period = periodic_period();
    if ((reg_b & B_PIE) != 0 && period != 0) {
        deadline = periodic_tsc + period;
    }
    if ((reg_b & (B_AIE | B_UIE)) != 0 && !stopped()) {
        uint64_t next = real ? watch_tsc : second_tsc + time_tsc_hz();
        if (deadline == 0 || next < deadline) {
            deadline = next;
        }
    }
    if (deadline != 0 && deadline <= now) {
        deadline = now + 1;
    }
    hv_timer_set(&timer, deadline);
}

// A time of day in seconds, from registers in the format register B sets.
static unsigned int time_of_day(uint8_t second, uint8_t minute, uint8_t hour) {
    return decode_hours(hour) % 24 * 3600 + decode(minute) % 60 * 60 + decode(second) % 60;
}

// Whether the alarm, as the guest set it in the machine's registers, matches a
// time of day, on the machine's date: each byte equal, or with both top bits
// set, any (MC146818); and the date alarm, any where 0 (ICH10 319973-003,
// 13.6.2.4), and the firmware's day and month alarms.
static bool machine_alarm_matches(const uint8_t alarm[static 3], unsigned int time) {
    uint8_t now[] = {
        encode(time % 60), encode(time / 60 % 60), encode_hours(time / 3600)
    };
    for (size_t i = 0; i < 3; i++) {
        if ((alarm[i] & ALARM_ANY) != ALARM_ANY && alarm[i] != now[i]) {
            return false;
        }
    }
    uint8_t dates[][2] = { { day_alarm_index, REG_DAY }, { month_alarm_index, REG_MONTH } };
    for (size_t i = 0; i < ARRAY_COUNT(dates); i++) {
        if (dates[i][0] == 0) {
            continue;
        }
        uint8_t date = cmos_read(dates[i][0]);
        if (dates[i][0] == REG_D) {
            date &= D_DATE_ALARM;
        }
        if (date != 0 && (date & ALARM_ANY) != ALARM_ANY && date != cmos_read(dates[i][1])) {
            return false;
        }
    }
    return true;
}

// Brings register C's UF and AF to the machine's time, as its updates set them
// whatever the interrupts: an update since the last look sets UF, and AF where
// the time it left, or one of those between, matched the alarm, as the
// emulated clock steps them. False while an update holds the time, which ends
// within 2 ms (13.6.2.1).
static bool catch_up(uint64_t now) {
    uint64_t hz = time_tsc_hz();
    if ((cmos_read(REG_A) & A_UIP) != 0) {
        return false;
    }
    uint8_t second = cmos_read(REG_SECONDS);
    unsigned int time = time_of_day(second, cmos_read(REG_MINUTES), cmos_read(REG_HOURS));
    if (watched_second >= 0 && second != watched_second) {
        reg_c |= C_UF;
        uint8_t alarm[3];
        for (size_t i = 0; i < 3; i++) {
            alarm[i] = cmos_read((uint8_t)(REG_SECONDS_ALARM + 2 * i));
        }
        unsigned int elapsed = (time + SECONDS_PER_DAY - watched_time) % SECONDS_PER_DAY;
        unsigned int first = elapsed >= 1 && elapsed <= STEPS_MAX ? 1 : elapsed;
        for (unsigned int k = first; k <= elapsed; k++) {
            if (machine_alarm_matches(alarm, (watched_time + k) % SECONDS_PER_DAY)) {
                reg_c |= C_AF;
            }
        }
        // The update came after the last look, which places the next one where
        // that look was recent.
        update_known = now - watched_tsc <= 2 * (hz / WATCH_HZ);
        update_from_tsc = watched_tsc + hz - hz / 1000000 * WATCH_NEAR_US;
    } else if (update_known && now >= update_from_tsc + hz / 1000 * WATCH_LOST_MS) {
        update_known = false;
    }
    watched_second = second;
    watched_time = time;
    watched_tsc = now;
    return true;
}

// Before a read of register C: the machine's time where an update may have
// come since the last look.
static void catch_up_for_c(uint64_t now) {
    if (stopped()) {
        return;
    }
    if (watched_second < 0 || !update_known || now >= update_from_tsc) {
        catch_up(now);
    }
}

// The watch's next look: soon while an update holds the time, else just before
// the next update where its time is known, else at 64 Hz.
static void watch(uint64_t now) {
    uint64_t hz = time_tsc_hz();
    uint64_t near = hz / 1000000 * WATCH_NEAR_US;
    if (!catch_up(now)) {
        watch_tsc = now + near;
    } else if (!update_known) {
        watch_tsc = now + hz / WATCH_HZ;
    } else if (now < update_from_tsc) {
        watch_tsc = update_from_tsc;
    } else {
        watch_tsc = now + near;
    }
}

static bool watching(void) {
    return real && (reg_b & (B_AIE | B_UIE)) != 0 && !stopped();
}

static void timer_fired(void *ctx) {
    (void)ctx;
    spinlock_acquire(&lock);
    uint64_t now = rdtsc();
    advance(now);
    if (watching() && now >= watch_tsc) {
        watch(now);
    }
    update_line();
    schedule(now);
    spinlock_release(&lock);
}

static uint8_t clock_read(uint8_t reg) {
    uint64_t now = rdtsc();
    advance(now);
    struct civil c = clock;
    switch (reg) {
        case REG_SECONDS: {
            return encode(c.second);
        }
        case REG_MINUTES: {
            return encode(c.minute);
        }
        case REG_HOURS: {
            return encode_hours(c.hour);
        }
        case REG_DAY_OF_WEEK: {
            return encode(c.weekday + 1);
        }
        case REG_DAY: {
            return encode(c.day);
        }
        case REG_MONTH: {
            return encode(c.month);
        }
        case REG_YEAR: {
            return encode((unsigned int)(c.year % 100));
        }
        case REG_SECONDS_ALARM: {
            return alarms[0];
        }
        case REG_MINUTES_ALARM: {
            return alarms[1];
        }
        case REG_HOURS_ALARM: {
            return alarms[2];
        }
        case REG_A: {
            uint64_t left = second_tsc + time_tsc_hz() - now;
            bool soon = !stopped() && left < time_tsc_hz() / 1000000 * UIP_US;
            return (uint8_t)(reg_a | (soon ? A_UIP : 0));
        }
        case REG_B: {
            return reg_b;
        }
        case REG_C: {
            uint8_t value = reg_c;
            reg_c = 0;
            update_line();
            schedule(now);
            return value;
        }
        case REG_D: {
            return (uint8_t)(D_VRT | date_alarm);
        }
        default: {
            return encode((unsigned int)(c.year / 100));
        }
    }
}

static void clock_write(uint8_t reg, uint8_t value) {
    uint64_t now = rdtsc();
    advance(now);
    struct civil c = clock;
    switch (reg) {
        case REG_SECONDS: {
            c.second = decode(value) % 60;
            break;
        }
        case REG_MINUTES: {
            c.minute = decode(value) % 60;
            break;
        }
        case REG_HOURS: {
            c.hour = decode_hours(value) % 24;
            break;
        }
        case REG_DAY_OF_WEEK: {
            c.weekday = (decode(value) + 6) % 7;
            break;
        }
        case REG_DAY: {
            unsigned int day = decode(value);
            c.day = day >= 1 && day <= 31 ? day : 1;
            break;
        }
        case REG_MONTH: {
            unsigned int month = decode(value);
            c.month = month >= 1 && month <= 12 ? month : 1;
            break;
        }
        case REG_YEAR: {
            c.year = c.year / 100 * 100 + decode(value) % 100;
            break;
        }
        case REG_SECONDS_ALARM:
        case REG_MINUTES_ALARM:
        case REG_HOURS_ALARM: {
            alarms[(reg - REG_SECONDS_ALARM) / 2] = value;
            schedule(now);
            return;
        }
        case REG_A: {
            bool was_stopped = stopped();
            reg_a = value & (uint8_t)~A_UIP;
            if (was_stopped && !stopped()) {
                second_tsc = now;
            }
            periodic_tsc = now;
            update_line();
            schedule(now);
            return;
        }
        case REG_B: {
            bool was_stopped = stopped();
            reg_b = value;
            if (was_stopped && !stopped()) {
                second_tsc = now;
            }
            // Setting SET ends UIE, as on the MC146818.
            if ((reg_b & B_SET) != 0) {
                reg_b &= (uint8_t)~B_UIE;
            }
            update_line();
            schedule(now);
            return;
        }
        case REG_C: {
            return;
        }
        case REG_D: {
            date_alarm = value & D_DATE_ALARM;
            return;
        }
        default: {
            c.year = (int64_t)decode(value) * 100 + c.year % 100;
            break;
        }
    }
    clock = c;
}

static bool clock_register(uint8_t reg) {
    if (reg < CLOCK_REGS) {
        return true;
    }
    return reg == century || reg == day_alarm_index || reg == month_alarm_index;
}

// Of the machine's clock registers, those the guest reaches through the lent
// port: all but A, B, and C, whose interrupt parts are the hypervisor's.
static bool lent_register(uint8_t reg) {
    return clock_register(reg) && reg != REG_A && reg != REG_B && reg != REG_C;
}

// Registers A, B, and C beside the machine's clock: A's update in progress and
// divider the machine's, its rate the guest's; B the guest's, how it counts
// the machine's too; C the hypervisor's flags.
static uint8_t machine_read(uint8_t reg) {
    uint64_t now = rdtsc();
    advance(now);
    if (reg == REG_A) {
        return (uint8_t)((cmos_read(REG_A) & (A_UIP | A_DV_MASK)) | (reg_a & A_RS_MASK));
    }
    if (reg == REG_B) {
        return reg_b;
    }
    catch_up_for_c(now);
    uint8_t value = reg_c;
    reg_c = 0;
    update_line();
    schedule(now);
    return value;
}

// A stop or start of the machine's counting, or of its time's format, which
// its seconds are watched afresh after.
static void look_afresh(uint64_t now) {
    watched_second = -1;
    update_known = false;
    watch_tsc = now;
}

static void machine_write(uint8_t reg, uint8_t value) {
    uint64_t now = rdtsc();
    advance(now);
    if (reg == REG_A) {
        uint8_t a = cmos_read(REG_A);
        cmos_write(REG_A, (uint8_t)((a & A_RS_MASK) | (value & A_DV_MASK)));
        if (((reg_a ^ value) & A_DV_MASK) != 0) {
            look_afresh(now);
        }
        reg_a = value & (uint8_t)~A_UIP;
        periodic_tsc = now;
    } else if (reg == REG_B) {
        uint8_t was = reg_b;
        reg_b = value;
        // Setting SET ends UIE, as on the MC146818.
        if ((reg_b & B_SET) != 0) {
            reg_b &= (uint8_t)~B_UIE;
        }
        cmos_write(REG_B, reg_b & B_MACHINE);
        if (((was ^ reg_b) & B_MACHINE) != 0) {
            look_afresh(now);
        } else if ((was & (B_UIE | B_AIE)) == 0 && (reg_b & (B_UIE | B_AIE)) != 0) {
            watch_tsc = now;
        }
    } else {
        return;
    }
    update_line();
    schedule(now);
}

// The RAM, or the emulated clock's registers.
static uint8_t standard_read(uint8_t reg) {
    if (!clock_register(reg)) {
        return ram[reg];
    }
    return clock_read(reg);
}

static void standard_write(uint8_t reg, uint8_t value) {
    if (!clock_register(reg)) {
        ram[reg] = value;
    } else {
        clock_write(reg, value);
    }
}

// The vCPU reaches the machine's data port itself from its next entry on,
// unless cmos_reclaims() moves on from count first.
static void lend(struct vcpu *v, uint64_t count) {
    v->rtc_lent = true;
    v->rtc_reclaims = count;
}

// The lending ended: every vCPU in the guest with the port leaves it, and the
// others see the end at their next entries.
static void reclaimed(void) {
    struct cpu *self = this_cpu();
    for (size_t i = 0; i < smp_cpu_count(); i++) {
        struct cpu *cpu = smp_cpu(i);
        if (cpu != self && cpu->vcpu != NULL
         && atomic_load_explicit(&cpu->vcpu->rtc_in_guest, memory_order_seq_cst)) {
            vcpu_kick(cpu);
        }
    }
    for (size_t i = 0; i < smp_cpu_count(); i++) {
        struct cpu *cpu = smp_cpu(i);
        if (cpu == self || cpu->vcpu == NULL) {
            continue;
        }
        while (atomic_load_explicit(&cpu->vcpu->rtc_in_guest, memory_order_acquire)) {
            cpu_relax();
        }
    }
}

void rtc_before_entry(struct vcpu *v) {
    bool lent = v->rtc_lent;
    if (lent) {
        // A reclaimer that counts after this waits for the vCPU to leave the
        // guest, and the count of one before shows here.
        atomic_store_explicit(&v->rtc_in_guest, true, memory_order_seq_cst);
        if (cmos_reclaims() != v->rtc_reclaims) {
            v->rtc_lent = lent = false;
            atomic_store_explicit(&v->rtc_in_guest, false, memory_order_release);
        }
    }
    if (lent != v->rtc_bitmaps) {
        v->rtc_bitmaps = lent;
        vcpu_set_io_bitmaps(v, lent);
    }
}

void rtc_after_exit(struct vcpu *v) {
    if (v->rtc_lent) {
        atomic_store_explicit(&v->rtc_in_guest, false, memory_order_release);
    }
}

static void rtc_access(
    struct vcpu *v,
    void *ctx,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    (void)ctx;
    (void)size;
    uint8_t byte = 0xff;
    spinlock_acquire(&lock);
    switch (offset & ~OFFSET_ALIAS) {
        case OFFSET_INDEX: {
            if (!in) {
                index = (uint8_t)*value & INDEX_MASK;
                if (real && lent_register(index)) {
                    lend(v, cmos_lend(index));
                } else if (real) {
                    cmos_reclaim();
                }
            } else if ((offset & OFFSET_ALIAS) != 0) {
                byte = index;
            }
            break;
        }
        case OFFSET_TARGET: {
            byte = (uint8_t)*value;
            if (real && lent_register(index)) {
                lend(v, cmos_lent_io(index, in, &byte));
            } else if (real && clock_register(index) && in) {
                byte = machine_read(index);
            } else if (real && clock_register(index)) {
                machine_write(index, byte);
            } else if (in) {
                byte = standard_read(index);
            } else {
                standard_write(index, byte);
            }
            break;
        }
        case OFFSET_EXT_INDEX: {
            if (!in) {
                ext_index = (uint8_t)*value & INDEX_MASK;
            }
            break;
        }
        default: {
            if (in) {
                byte = ext_ram[ext_index];
            } else {
                ext_ram[ext_index] = (uint8_t)*value;
            }
            break;
        }
    }
    spinlock_release(&lock);
    if (in) {
        *value = (*value & ~(uint32_t)0xff) | byte;
    }
}

// The CMOS RTC's IDs, as Linux 7.3.8 takes them (include/linux/acpi.h,
// ACPI_CMOS_RTC_IDS).
static const char *const cmos_rtc_ids[] = { "PNP0B00", "PNP0B01", "PNP0B02", NULL };

// Whether the firmware's ACPI says the machine's RTC is at its legacy
// addresses: an FADT whose CMOS RTC Not Present flag is clear (ACPI 6.6, Table
// 5.11), as Linux 7.3.8 takes it (arch/x86/kernel/acpi/boot.c,
// acpi_parse_fadt()), or, on an FADT from before the flag, which came with
// revision 5 (Linux 7.3.8's include/acpi/actbl.h, ACPI_FADT_NO_CMOS_RTC), one
// of the RTC's devices in the namespace.
static bool firmware_lists(void) {
    struct acpi_fadt *fadt;
    if (!acpi_tables_ready() || uacpi_table_fadt(&fadt) != UACPI_STATUS_OK) {
        return false;
    }
    if (fadt->hdr.revision >= FADT_REVISION_NO_CMOS_RTC) {
        return (fadt->iapc_boot_arch & ACPI_IA_PC_NO_CMOS_RTC) == 0;
    }
    return acpi_has_device(cmos_rtc_ids);
}

// The machine's seconds, once no update holds them.
static uint8_t real_seconds(void) {
    uint64_t end = rdtsc() + time_tsc_hz() / 1000000 * UPDATE_WAIT_US;
    while ((cmos_read(REG_A) & A_UIP) != 0 && rdtsc() < end) {
        cpu_relax();
    }
    return cmos_read(REG_SECONDS);
}

void rtc_sample(void) {
    listed = firmware_lists();
    if (!listed) {
        return;
    }
    sampled_seconds = real_seconds();
    sampled_tsc = rdtsc();
    sampled = true;
}

// The firmware lists the RTC, and it reads back as one that runs: its RAM and
// time valid, its divider running, and its seconds counting.
static bool real_works(void) {
    if (!sampled) {
        return false;
    }
    uint8_t a = cmos_read(REG_A);
    uint8_t d = cmos_read(REG_D);
    if (d == 0xff || (d & D_VRT) == 0 || (a & A_DV_MASK) != A_DV_NORMAL) {
        return false;
    }
    uint64_t end = sampled_tsc + time_tsc_hz() / 1000 * COUNT_WAIT_MS;
    for (;;) {
        if (real_seconds() != sampled_seconds) {
            return true;
        }
        if (rdtsc() >= end) {
            return false;
        }
        time_udelay(1000);
    }
}

// Whether a firmware's time is one the emulated clock takes.
static bool civil_valid(const struct civil *c) {
    return c->year >= 1900 && c->year <= 2099 && c->month >= 1 && c->month <= 12 && c->day >= 1
        && c->day <= 31 && c->hour <= 23 && c->minute <= 59 && c->second <= 59;
}

static const char *const tad_ids[] = { "ACPI000E", NULL };

static uacpi_iteration_decision tad_found(
    void *user,
    uacpi_namespace_node *node,
    uacpi_u32 depth
) {
    (void)depth;
    *(uacpi_namespace_node **)user = node;
    return UACPI_ITERATION_DECISION_BREAK;
}

// The time of the firmware's Time and Alarm Device, as its _GRT gives it (ACPI
// 6.6, 9.17.3).
static bool tad_time(struct civil *c) {
    uacpi_namespace_node *tad = NULL;
    acpi_lock();
    uacpi_find_devices_at(uacpi_namespace_root(), tad_ids, tad_found, &tad);
    uacpi_object *grt = NULL;
    bool got = false;
    if (tad != NULL) {
        uacpi_status status = uacpi_eval_typed(tad, "_GRT", NULL, UACPI_OBJECT_BUFFER_BIT, &grt);
        got = status == UACPI_STATUS_OK;
    }
    uacpi_data_view view = { .data = NULL, .length = 0 };
    if (got && uacpi_object_get_buffer(grt, &view) == UACPI_STATUS_OK && view.length >= 8
     && view.const_bytes[7] == 1) {
        c->year = view.const_bytes[0] | (unsigned int)view.const_bytes[1] << 8;
        c->month = view.const_bytes[2];
        c->day = view.const_bytes[3];
        c->hour = view.const_bytes[4];
        c->minute = view.const_bytes[5];
        c->second = view.const_bytes[6];
    } else {
        got = false;
    }
    if (grt != NULL) {
        uacpi_object_unref(grt);
    }
    acpi_unlock();
    return got && civil_valid(c);
}

// The time of the firmware's own clock: its Time and Alarm Device's, else its
// GetTime()'s; which of them gave it, else FIRMWARE_CLOCK_NONE.
static unsigned int firmware_time(int64_t *s) {
    struct civil c = { 0 };
    if (tad_time(&c)) {
        *s = seconds_from_civil(&c);
        return FIRMWARE_CLOCK_TAD;
    }
    struct efi_time t;
    if (efi_runtime_get_time(&t) != EFI_SUCCESS) {
        return FIRMWARE_CLOCK_NONE;
    }
    c = (struct civil){ t.year, t.month, t.day, t.hour, t.minute, t.second, 0 };
    if (!civil_valid(&c)) {
        return FIRMWARE_CLOCK_NONE;
    }
    *s = seconds_from_civil(&c);
    return FIRMWARE_CLOCK_GET_TIME;
}

// From the Time and Alarm Device, else the firmware's GetTime() of the
// loader's, else 2000's first second.
static void clock_start(void) {
    struct civil c = { 2000, 1, 1, 0, 0, 0, 0 };
    uint64_t tsc = rdtsc();
    const struct handoff *h = core_handoff;
    if (tad_time(&c)) {
        printf("The guest's RTC starts from the firmware's Time and Alarm Device\n");
    } else if (h->time_valid) {
        c = (struct civil){
            h->time_year, h->time_month, h->time_day, h->time_hour, h->time_minute,
            h->time_second, 0
        };
        tsc = h->time_tsc;
        printf("The guest's RTC starts from the firmware's GetTime()\n");
    } else {
        printf("The guest's RTC starts from 2000-01-01, as the firmware gave no time\n");
    }
    clock = civil_from_seconds(seconds_from_civil(&c));
    second_tsc = tsc;
    periodic_tsc = tsc;
    timer.fired = timer_fired;
    hv_timer_add(&timer);
}

// The interrupts beside the machine's clock: registers A and B as the
// machine's has them but for what they interrupt, which nothing does yet, and
// none that the machine's RTC raises.
static void machine_start(void) {
    reg_a = cmos_read(REG_A) & (uint8_t)~A_UIP;
    reg_b = cmos_read(REG_B) & B_MACHINE;
    cmos_write(REG_B, reg_b);
    cmos_read(REG_C);
    periodic_tsc = rdtsc();
    timer.fired = timer_fired;
    hv_timer_add(&timer);
}

// Both banks as an earlier start kept them, if one did, and then the PC/AT's
// CMOS RAM as a BIOS sets it up at each start: no shutdown status, as this
// start's memory is not the last one's, an FPU, a VGA, no floppies, the memory
// below and above 1 MiB, and the checksum over 10h-2Dh.
static void ram_init(void) {
    const struct handoff *h = core_handoff;
    if (h->cmos_valid) {
        memcpy(ram, h->cmos, BANK_SIZE);
        memcpy(ext_ram, h->cmos + BANK_SIZE, BANK_SIZE);
    }
    ram[RAM_SHUTDOWN_STATUS] = 0;
    ram[RAM_EQUIPMENT] = EQUIPMENT_FPU;
    ram[RAM_BASE_MEMORY] = (uint8_t)BASE_MEMORY_KIB;
    ram[RAM_BASE_MEMORY + 1] = (uint8_t)(BASE_MEMORY_KIB >> 8);
    uintptr_t extended = (layout_low_ram_end() - ONE_MIB) / 1024;
    if (extended > EXT_MEMORY_KIB_MAX) {
        extended = EXT_MEMORY_KIB_MAX;
    }
    ram[RAM_EXT_MEMORY] = ram[RAM_EXT_MEMORY_POST] = (uint8_t)extended;
    ram[RAM_EXT_MEMORY + 1] = ram[RAM_EXT_MEMORY_POST + 1] = (uint8_t)(extended >> 8);
    unsigned int sum = 0;
    for (size_t i = RAM_CHECKSUM_FIRST; i <= RAM_CHECKSUM_LAST; i++) {
        sum += ram[i];
    }
    ram[RAM_CHECKSUM] = (uint8_t)(sum >> 8);
    ram[RAM_CHECKSUM + 1] = (uint8_t)sum;
    // Where the machine's RTC keeps no century the guest finds, the firmware's
    // year gives it, else 20.
    unsigned int hundreds = h->time_valid ? h->time_year / 100 : 20;
    ram[RAM_CENTURY] = (uint8_t)((hundreds / 10) << 4 | hundreds % 10);
    memcpy(kept, ram, BANK_SIZE);
    memcpy(kept + BANK_SIZE, ext_ram, BANK_SIZE);
}

// Both banks for the next start, in an EFI variable, where the guest changed
// them since they were last kept, or since this start began: an exception, as
// it writes the firmware's flash although the user turned nothing on, so that
// the CMOS RAM lasts through a restart and a power off, as a PC's battery
// keeps it.
static void ram_keep(void) {
    uint8_t now[HANDOFF_CMOS_SIZE];
    spinlock_acquire(&lock);
    memcpy(now, ram, BANK_SIZE);
    memcpy(now + BANK_SIZE, ext_ram, BANK_SIZE);
    spinlock_release(&lock);
    now[RAM_SHUTDOWN_STATUS] = 0;
    if (memcmp(now, kept, sizeof(now)) == 0) {
        return;
    }
    efi_status status = efi_runtime_set_variable(
        kept_name, &kept_guid, KEPT_ATTRIBUTES, sizeof(now), now, true
    );
    if (status != EFI_SUCCESS) {
        printf(
            "The guest's CMOS RAM is not kept for the next start: status %#llx\n",
            (unsigned long long)status
        );
        return;
    }
    memcpy(kept, now, sizeof(kept));
    printf("The guest's CMOS RAM is kept for the next start\n");
}

void rtc_sleep(void) {
    ram_keep();
    if (real) {
        // The machine's alarm asserts IRQ 8 while the guest's AIE is set,
        // which its wake comes from (13.8.3.2, RTC_STS).
        spinlock_acquire(&lock);
        if ((reg_b & B_AIE) != 0) {
            cmos_write(REG_B, (uint8_t)((reg_b & B_MACHINE) | B_AIE));
        }
        spinlock_release(&lock);
        return;
    }
    sleep_clock = firmware_time(&sleep_time);
    sleep_tsc = rdtsc();
}

void rtc_wake(void) {
    ram[RAM_SHUTDOWN_STATUS] = SHUTDOWN_S3_RESUME;
    if (real) {
        // What the machine's RTC flagged while it slept is the guest's.
        spinlock_acquire(&lock);
        uint64_t now = rdtsc();
        reg_c |= cmos_read(REG_C) & (C_AF | C_UF);
        cmos_write(REG_B, reg_b & B_MACHINE);
        look_afresh(now);
        update_line();
        schedule(now);
        spinlock_release(&lock);
        return;
    }
    int64_t woken_time = 0;
    unsigned int clock_now = FIRMWARE_CLOCK_NONE;
    if (sleep_clock != FIRMWARE_CLOCK_NONE) {
        clock_now = firmware_time(&woken_time);
    }
    uint64_t now = rdtsc();
    if (clock_now == FIRMWARE_CLOCK_NONE || clock_now != sleep_clock) {
        printf(
            "The guest's RTC loses the time the machine slept, as the firmware has no clock to "
            "measure it with\n"
        );
        return;
    }
    // Less what the clock counted itself between the two readings, as the TSC
    // did.
    int64_t slept = woken_time - sleep_time - (int64_t)((now - sleep_tsc) / time_tsc_hz());
    spinlock_acquire(&lock);
    advance(now);
    bool counts = !stopped();
    if (counts && slept > 0) {
        // As one of its updates would, the alarm looked at once.
        clock_add(slept);
        if (alarm_matches()) {
            reg_c |= C_AF;
        }
        reg_c |= C_UF;
        update_line();
        schedule(now);
    }
    spinlock_release(&lock);
    if (!counts) {
        printf("The guest's RTC stays as it is across the sleep, as the guest stopped it\n");
        return;
    }
    printf(
        "The guest's RTC moves on by %lld s, the time the machine slept by the firmware's %s\n",
        (long long)(slept > 0 ? slept : 0),
        clock_now == FIRMWARE_CLOCK_TAD ? "Time and Alarm Device" : "GetTime()"
    );
}

void rtc_init(void) {
    // legacy_io opens a root port's I/O window down to 0, and that window takes
    // the RTC's ports 70h-77h from the chipset: they read back FFh while the
    // guest runs. Its RTC is then the emulated one.
    bool legacy_io = core_handoff->config.legacy_io_specified;
    real = !legacy_io && real_works();
    struct acpi_fadt *fadt;
    if (real && uacpi_table_fadt(&fadt) == UACPI_STATUS_OK) {
        century = fadt->century;
        day_alarm_index = fadt->day_alrm;
        month_alarm_index = fadt->mon_alrm;
    }
    if (real) {
        machine_start();
    } else {
        // Register D keeps the date alarm (13.6.2.4).
        century = RAM_CENTURY;
        day_alarm_index = REG_D;
        clock_start();
    }
    // For the firmware's GetTime() at S3, and its variables.
    efi_runtime_init();
    ram_init();
    power_set_keeper(ram_keep);
    if (core_handoff->cmos_valid) {
        printf("The guest's CMOS RAM is as an earlier start kept it\n");
    } else {
        printf("The guest's CMOS RAM starts as a BIOS sets it up, as no earlier start kept it\n");
    }
    const char *how = "keeps the machine's time";
    if (legacy_io) {
        how = "is emulated, as legacy_io takes the machine's ports";
    } else if (!real && listed) {
        how = "is emulated, as the machine's does not work";
    } else if (!real) {
        how = "is emulated, as the firmware's ACPI lists none";
    }
    printf("The guest's RTC %s\n", how);

    struct io_handler ports = { PORT_FIRST, PORT_COUNT, rtc_access, NULL, true };
    io_register(&ports);
    if (real) {
        cmos_set_reclaimer(reclaimed);
        virt_io_lend(PORT_FIRST + OFFSET_TARGET);
    }
}

void rtc_fadt_indexes(uint8_t *century_index, uint8_t *day_alarm, uint8_t *month_alarm) {
    *century_index = century;
    *day_alarm = day_alarm_index;
    *month_alarm = month_alarm_index;
}
