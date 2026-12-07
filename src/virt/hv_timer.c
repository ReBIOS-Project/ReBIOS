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
#include <virt/hv_timer.h>
#include <lib/log.h>
#include <sys/smp.h>
#include <sys/x86.h>
#include <virt/vcpu.h>

#define MAX_TIMERS 8

static struct hv_timer *timers[MAX_TIMERS];
static size_t timer_count;
// The earliest deadline, as the boot processor last worked it out, and whether
// a deadline changed since, each set raising it after its deadline.
static uint64_t earliest;
static _Atomic(bool) changed = true;

void hv_timer_add(struct hv_timer *timer) {
    if (timer_count == MAX_TIMERS) {
        panic("Too many hypervisor timers\n");
    }
    timers[timer_count++] = timer;
    atomic_store_explicit(&changed, true, memory_order_release);
}

void hv_timer_set(struct hv_timer *timer, uint64_t tsc) {
    atomic_store_explicit(&timer->deadline, tsc, memory_order_release);
    atomic_store_explicit(&changed, true, memory_order_release);
    vcpu_kick(smp_cpu(0));
}

void hv_timer_later(struct hv_timer *timer, uint64_t tsc) {
    uint64_t was = atomic_load_explicit(&timer->deadline, memory_order_acquire);
    // Still armed at was, the boot processor's timer comes by then.
    bool moved = was != 0 && tsc >= was;
    if (moved) {
        moved = atomic_compare_exchange_strong_explicit(
            &timer->deadline, &was, tsc, memory_order_acq_rel, memory_order_relaxed
        );
    }
    if (!moved) {
        hv_timer_set(timer, tsc);
        return;
    }
    atomic_store_explicit(&changed, true, memory_order_release);
}

// The flag is lowered before the deadlines are read, by a locked exchange that
// no read passes, so that a set while they are read raises it again.
uint64_t hv_timer_next(void) {
    if (!atomic_load_explicit(&changed, memory_order_acquire)) {
        return earliest;
    }
    atomic_exchange_explicit(&changed, false, memory_order_seq_cst);
    uint64_t next = 0;
    for (size_t i = 0; i < timer_count; i++) {
        uint64_t deadline = atomic_load_explicit(&timers[i]->deadline, memory_order_acquire);
        if (deadline != 0 && (next == 0 || deadline < next)) {
            next = deadline;
        }
    }
    earliest = next;
    return next;
}

uint64_t hv_timer_run(void) {
    uint64_t next = hv_timer_next();
    uint64_t now = rdtsc();
    if (next == 0 || next > now) {
        return 0;
    }
    for (size_t i = 0; i < timer_count; i++) {
        struct hv_timer *timer = timers[i];
        uint64_t deadline = atomic_load_explicit(&timer->deadline, memory_order_acquire);
        if (deadline == 0 || deadline > now) {
            continue;
        }
        // One set meanwhile, from another processor, stands.
        bool due = atomic_compare_exchange_strong_explicit(
            &timer->deadline, &deadline, 0, memory_order_acq_rel, memory_order_relaxed
        );
        if (due) {
            timer->fired(timer->ctx);
        }
    }
    // Those it ran have no deadline now.
    atomic_store_explicit(&changed, true, memory_order_relaxed);
    return rdtsc() - now;
}
