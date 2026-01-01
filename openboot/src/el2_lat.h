/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Latency counters of the EL2 tick (all-cores plan T5): how long one call of el2_work_tick takes (per vCPU and for the launch helper), and how late the guest's virtual
 * timer line is injected after it fired. Pure accounting: a counter has one writer (the core that owns the vCPU), the reader (monitor `el2 lat`, the tick status line)
 * reads each field once and tolerates a torn pair; no lock, no wait. */
#ifndef EL2_LAT_H
#define EL2_LAT_H

#include "types.h"

#define EL2_LAT_BUCKETS 5 /* <=10, <=50, <=200, <=1000, >1000 us */

struct el2_lat {
    u64 n, sum_us, max_us;
    u32 hist[EL2_LAT_BUCKETS];
};

/* the bucket of a latency in microseconds */
u32 el2_lat_bucket(u64 us);
void el2_lat_note(struct el2_lat *l, u64 us);
/* sum / n, 0 for an empty counter */
static inline u64 el2_lat_mean(const struct el2_lat *l)
{
    return l->n ? l->sum_us / l->n : 0;
}

/* The guard's reaction to a bias step: the time from the first guard round that saw the bias to the entry into CTRL or EMERG. 0 when either stamp is unset or the trip is
 * older than the bias. */
static inline u64 cpuperf_reaction_ms(u64 bias_ms, u64 trip_ms)
{
    return !bias_ms || !trip_ms || trip_ms < bias_ms ? 0 : trip_ms - bias_ms;
}

/* One row per CPU index: the tick work and the vtimer lead-in. Lives in the main image's .bss (el2_lat_rows), its address is in the debug mailbox (el2_lat). */
struct el2_lat_row {
    struct el2_lat work, vt;
};

#define EL2_LAT_ROWS       33 /* MAX_CPUS (smp_asm.h) cpu rows and the helper's */
#define EL2_LAT_HELPER_ROW 32

extern struct el2_lat_row el2_lat_rows[EL2_LAT_ROWS]; /* el2_work.c, not in a host build */

#endif
