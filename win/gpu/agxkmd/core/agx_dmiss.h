// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md 17 (119): DisplayMode 2 miss counters, one window per second. Pure logic (host-tested, test_dmiss).
 *
 * What the KMD can see of a frame DWM did not give us, and of a frame we did not show:
 * - an empty tick: a refresh period of our vsync grid without a PresentDisplayOnly call between two periods that had one (dxgkrnl's BLTQUEUE releases DWM's present
 *   only at our vsync, so a period without one is a DWM frame that never came; gaps longer than AGX_DMISS_GAP_MAX ticks count as idle);
 * - a count slip: dxgkrnl's vsync count floor(QPC * hz / qpf) at our tick did not move by exactly one (our tick crossed dxgkrnl's boundary: DWM drops or doubles);
 * - the tick's lateness against its grid target (the timer's quantum), the present's arrival after the tick, the DDI's own time, the present-to-progress time;
 * - a coalesced frame: a DWM present that replaced the pending one before it left (dropped by us), by reason;
 * - the DCP's cadence: the flips' "done" times (gone) on our grid: their drift (us of phase per s) is the beat between the panel and our 120.000 Hz grid. */
#ifndef AGX_DMISS_H
#define AGX_DMISS_H

#include "agx_dflip.h"

#define AGX_DMISS_GAP_MAX 3u /* a run of up to this many ticks without a present between two presents is a miss; longer is idle */

enum agx_dmiss_why {
    AGX_DMISS_COAL_INFLIGHT = 0, /* the flip before was still at the DCP (not gone) when the next present came */
    AGX_DMISS_COAL_TICK = 1,     /* the pending frame waited for the next tick (the tick latch) */
    AGX_DMISS_COAL_OTHER = 2,
};

struct agx_dmiss {
    /* the window (reset by agx_dmiss_reset) */
    uint32_t ticks, presents, empty, idle, multi, slip0, slip2, posts;
    uint32_t coal[3];
    int32_t late_min_us, late_max_us;
    int64_t late_sum_us;
    uint32_t arr_max_us, ddi_max_us, prog_max_us, progs;
    uint64_t ddi_sum_us, prog_sum_us;
    struct agx_dflip_drift gone;
    uint32_t g2g_n, g2g_min_us, g2g_max_us;
    uint64_t g2g_sum_us;
    /* across windows */
    uint32_t since_tick; /* presents since the last tick */
    uint32_t gap;        /* ticks in a row without a present */
    _Bool seen;          /* a present came since the last idle gap */
    _Bool have_count;
    uint64_t last_count;
    int64_t gone_prev_ns;
};

void agx_dmiss_init(struct agx_dmiss *m);
/* at every tick: count = dxgkrnl's vsync count now, step = the count step expected (1 + ticks the grid skipped), late_us = now minus the tick's grid target */
void agx_dmiss_tick(struct agx_dmiss *m, uint64_t count, uint32_t step, int64_t late_us);
/* at every PresentDisplayOnly that carries rectangles: after_us = its entry after the last tick, ddi_us = the DDI's own time */
void agx_dmiss_present(struct agx_dmiss *m, uint64_t after_us, uint64_t ddi_us);
void agx_dmiss_progress(struct agx_dmiss *m, uint64_t us);
void agx_dmiss_coalesce(struct agx_dmiss *m, enum agx_dmiss_why why);
void agx_dmiss_post(struct agx_dmiss *m);
/* a flip done (gone) at t_ns (ns since the grid's tick 0) */
void agx_dmiss_gone(struct agx_dmiss *m, int64_t t_ns, uint32_t hz);
/* anything to report in the window (presents, empty ticks, slips or coalesced frames) */
_Bool agx_dmiss_active(const struct agx_dmiss *m);
/* the per-second lines (a: ticks, presents, empty ticks, count slips, tick lateness; b: arrival, DDI and progress times, coalesced frames, posts; c: the gone cadence);
 * each returns the length written (0 on a bad buffer) */
uint32_t agx_dmiss_line_a(char *buf, uint32_t n, const struct agx_dmiss *m);
uint32_t agx_dmiss_line_b(char *buf, uint32_t n, const struct agx_dmiss *m);
uint32_t agx_dmiss_line_c(char *buf, uint32_t n, const struct agx_dmiss *m, uint32_t hz);
/* a new window; the run state (gap, the last count, the last gone) is kept */
void agx_dmiss_reset(struct agx_dmiss *m);

/* DISPLAY.md 17 (119): the rows a present reads from DWM's source. TRUE and [*y0, *y1) when every rectangle is inside w x h and not empty (the worker then reads the
 * source only there); FALSE when any is not (the source is locked whole, as before). */
_Bool agx_dmiss_band(const struct agx_fb_rect *r, uint32_t n, uint32_t w, uint32_t h, uint32_t *y0, uint32_t *y1);

#endif
