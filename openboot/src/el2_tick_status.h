/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The 10 s tick status line (TICK_STATUS=1, all-cores plan T10): the one line a run with no monitor judges the guest by. It goes into the lifeline ring (and from there to ch-0
 * through the relay), every 10000 ms, from whichever vCPU's tick finds it due. hw-run's `give` mode parses it (tools/hw-run/cpu-native-check.py STATUS_RE). */
#ifndef EL2_TICK_STATUS_H
#define EL2_TICK_STATUS_H

#include "types.h"

struct el2_tick_status {
    u32 t_s;        /* seconds since the counter's zero */
    u32 cpus;       /* the guest's CPU count */
    u32 on;         /* vCPUs that have started */
    u64 ticks_min;  /* the fewest ticks any started vCPU has taken */
    u64 work_max_us; /* the longest el2_work_tick call of any vCPU or the launch helper (el2_lat.h) */
    u32 gts;        /* G-TS rounds */
    const char *guard; /* DISARMED, NORMAL, CTRL, EMERG */
    s32 t_mc;       /* the guard's effective temperature in m degC */
    u64 cppc_rd;    /* reads of the CPPC window by the guest */
    u32 cppc_cpus;  /* bit i: CPU i enabled CPPC */
    u32 deadman;
    const char *claim; /* none, ok, err: the obhid claim */
    const char *mtfw;  /* none, ok, corrupt: the trackpad firmware */
};

/* pure: the line without a trailing newline; returns the length it needs (snprintf's rule), the buffer holds a NUL terminated prefix when cap > 0 */
int el2_tick_status_fmt(char *buf, u32 cap, const struct el2_tick_status *st);

/* The console lock's try-lock result of one status line: true when the line may be written, otherwise it counts a skip (the line of that period is dropped, the next period tries again). */
bool tick_status_admit(bool got_lock, u32 *skips);
u32 el2_tick_status_skips(void);

/* The tick's call: now_ms from the counter. Due every 10000 ms (one vCPU wins the due time with a compare-and-swap), a stable read of the status pages or nothing. */
void el2_tick_status_tick(u64 now_ms);

#endif
