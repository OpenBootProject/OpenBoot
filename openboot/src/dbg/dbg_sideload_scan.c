/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* The verification of the sideload window (dbg_sideload.h struct dbg_sideload_scan): every page of the main core's candidate block touched under the guard. Its own
 * object because the native image (DBG_GADGET=0) runs it without the gadget's TADFU target. */

#include "dbg/dbg_guard.h"
#include "dbg/dbg_hw.h"
#include "dbg/dbg_sideload.h"
#include "dbg/dbg_util.h"

/* A guarded read and write-back of the one byte at `at`: false, with *esr the fault's ESR_EL2, when either faults. */
bool dbg_sideload_probe_byte(u64 at, u64 *esr)
{
    u8 b;

    if (dbg_mem_read(at, &b, 1) || dbg_mem_write(at, &b, 1)) {
        *esr = dbg_guard_last_esr();
        return false;
    }
    return true;
}

void dbg_sideload_scan_begin(struct dbg_sideload *t, u64 base, u64 size)
{
    t->scan = (struct dbg_sideload_scan){.state = DBG_SIDELOAD_V_SCANNING, .base = base, .end = base + size, .next = base & ~(DBG_SIDELOAD_PROBE_PAGE - 1)};
    if (t->scan.end < base || t->scan.end > 1ULL << 48) /* wraps, or past the 48-bit address space (the page loop could wrap): nothing to probe */
        t->scan.end = base;
    dbg_sideload_set_window(t, 0, 0);
}

static void scan_close_run(struct dbg_sideload_scan *s, u64 hi)
{
    if (s->in_run && hi > s->run_lo && hi - s->run_lo > s->best_hi - s->best_lo) {
        s->best_lo = s->run_lo;
        s->best_hi = hi;
    }
    s->in_run = false;
}

bool dbg_sideload_scan_step(struct dbg_sideload *t, u32 max_pages)
{
    struct dbg_sideload_scan *s = &t->scan;

    if (s->state != DBG_SIDELOAD_V_SCANNING)
        return s->state == DBG_SIDELOAD_V_DONE;
    for (u32 i = 0; i < max_pages && s->next < s->end; i++, s->next += DBG_SIDELOAD_PROBE_PAGE) {
        u64 at = s->next < s->base ? s->base : s->next, esr = 0;

        s->pages++;
        if (dbg_sideload_probe_byte(at, &esr)) {
            if (!s->in_run) {
                s->in_run = true;
                s->run_lo = at;
            }
            continue;
        }
        scan_close_run(s, at);
        if (!s->bad_pages++) {
            s->bad_first = at;
            s->bad_esr = esr;
        }
    }
    if (s->next < s->end)
        return false;
    scan_close_run(s, s->end);
    s->state = DBG_SIDELOAD_V_DONE;
    dbg_sideload_set_window(t, s->best_lo, s->best_hi - s->best_lo);
    return true;
}
