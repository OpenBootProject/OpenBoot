/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "el2_tick_status.h"

#ifdef DBG_HOST
#include <stdio.h>
#else
#include "utils.h"
#endif

int el2_tick_status_fmt(char *buf, u32 cap, const struct el2_tick_status *st)
{
    return snprintf(buf, cap,
                    "el2: tick status t=%u cpus=%u on=%u ticks_min=%llu work_max=%llu gts=%u guard=%s t_mc=%d cppc_rd=%llu cppc_cpus=0x%x deadman=%u claim=%s mtfw=%s",
                    st->t_s, st->cpus, st->on, (unsigned long long)st->ticks_min, (unsigned long long)st->work_max_us, st->gts, st->guard, (int)st->t_mc,
                    (unsigned long long)st->cppc_rd, st->cppc_cpus, st->deadman, st->claim, st->mtfw);
}

bool tick_status_admit(bool got_lock, u32 *skips)
{
    if (!got_lock)
        (*skips)++;
    return got_lock;
}

#ifndef DBG_HOST
#include "cpuperf_boot.h"
#include "el2_lat.h"
#include "iodev.h"
#include "cpuperf_status.h"
#include "el2_input_svc.h"
#include "el2_vcpu.h"
#include "input_status.h"
#include "lifeline.h"
#include "smp.h"
#include "uefi_launch.h"
#include "utils.h"

#define TICK_STATUS_PERIOD_MS 10000u

static u64 g_due_ms;
static u32 g_skips;

u32 el2_tick_status_skips(void)
{
    return __atomic_load_n(&g_skips, __ATOMIC_RELAXED);
}

static const char *guard_name(u32 m)
{
    static const char *const n[] = {"DISARMED", "NORMAL", "CTRL", "EMERG"};
    return m < sizeof n / sizeof n[0] ? n[m] : "?";
}

void el2_tick_status_tick(u64 now_ms)
{
    struct el2_tick_status st = {0};
    const struct cpuperf_status *pg = cpuperf_boot_page();
    const struct input_status *in = el2_input_svc_status();
    u64 due = __atomic_load_n(&g_due_ms, __ATOMIC_RELAXED);
    u32 seq, on = 0;
    char line[240];
    int n;

    if (now_ms < due || !__atomic_compare_exchange_n(&g_due_ms, &due, now_ms + TICK_STATUS_PERIOD_MS, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;
    st.t_s = (u32)(now_ms / 1000);
    st.cpus = uefi_guest_cpus();
    st.ticks_min = ~0ULL;
    for (int i = 0; i < MAX_CPUS; i++) {
        u32 s = __atomic_load_n(&el2_vcpu_sums[i].state, __ATOMIC_RELAXED);

        if (s == EL2_SUM_ON || s == EL2_SUM_WFI) {
            u64 t = __atomic_load_n(&el2_vcpu_sums[i].ticks, __ATOMIC_RELAXED);

            on++;
            if (t < st.ticks_min)
                st.ticks_min = t;
        }
    }
    st.on = on;
    for (u32 i = 0; i < EL2_LAT_ROWS; i++) { /* the longest tick work of any row, read once each */
        u64 mx = __atomic_load_n(&el2_lat_rows[i].work.max_us, __ATOMIC_RELAXED);

        if (mx > st.work_max_us)
            st.work_max_us = mx;
    }
    if (!on)
        st.ticks_min = 0;
    do { /* the page is a seqlock: a read that raced a publish is taken again, a few times at most */
        static const int tries = 4;
        int k = 0;

        seq = __atomic_load_n(&pg->seq, __ATOMIC_ACQUIRE);
        st.gts = pg->gts_rounds;
        st.guard = guard_name(pg->guard_mode);
        st.t_mc = pg->t_eff_mc;
        st.cppc_rd = pg->cppc_reads;
        st.cppc_cpus = 0;
        for (u32 i = 0; i < CPUPERF_STATUS_CPUS; i++)
            st.cppc_cpus |= (pg->cppc_flags[i] & 1u) << i;
        st.deadman = pg->deadman;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (seq == __atomic_load_n(&pg->seq, __ATOMIC_RELAXED) && !(seq & 1u))
            break;
        if (++k >= tries)
            break;
    } while (1);
    st.claim = !in || !in->claimed ? "none" : in->claim_rc ? "err" : "ok";
    st.mtfw = in ? input_mtfw_name(in->mtfw) : "none";
    n = el2_tick_status_fmt(line, sizeof line - 1, &st);
    if (n > 0 && n < (int)sizeof line - 1) {
        line[n] = '\n';
        /* the ring is written under the console lock, as printf's lines are (try-lock: the tick never waits) */
        if (tick_status_admit(iodev_console_trylock(), &g_skips)) {
            lifeline_log_write(line, (size_t)n + 1);
            iodev_console_unlock();
        }
    }
}
#endif
