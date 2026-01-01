/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The rate limit of the on-screen event lines (usb_ev_core.h, hpm_arm.c): one gate per kind of event. The first event goes out at once; the ones that
 * follow within the window are held back and counted, and a summary is due when the window has passed: the screen's "Latest events" panel shows three
 * lines, and a storm must not push everything else out of it, nor be hidden behind its first line.
 *
 * Times are free-running u32 milliseconds; every comparison is a subtraction, so a wrap does no harm.
 */
#ifndef EV_GATE_H
#define EV_GATE_H

#include "stdbool.h"
#include "types.h"

#define EV_GATE_MIN_MS 2000 /* two lines of one kind are never closer than this to each other */

struct ev_gate {
    u32 last_ms; /* when the last line of this kind went out */
    u32 held;    /* events withheld since then, the newest included */
    bool used;   /* a line went out at least once */
};

/* An event of this kind happened: true to print it now, false when it was held back (counted). */
static inline bool ev_gate_admit(struct ev_gate *g, u32 now_ms)
{
    if (!g->held && (!g->used || now_ms - g->last_ms >= EV_GATE_MIN_MS)) {
        g->used = true;
        g->last_ms = now_ms;
        return true;
    }
    g->held++;
    return false;
}

/* The window of held events has passed: their count (the gate is open again and the summary line is the one that goes out), else 0. */
static inline u32 ev_gate_due(struct ev_gate *g, u32 now_ms)
{
    u32 held = g->held;

    if (!held || now_ms - g->last_ms < EV_GATE_MIN_MS)
        return 0;
    g->held = 0;
    g->last_ms = now_ms;
    return held;
}

#endif
