/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * dcpx_txq.h: the pure parts of the no-wait mode of a dcpext session (DCPX_F_NOWAIT): the deferred A2I out slot and the quiet log ring.
 * Pure: no MMIO, no clock of its own (the caller passes the time in microseconds), no printing.
 *
 * Out slot: a frame that finds the A2I mailbox full is queued (depth DCPX_TXQ_DEPTH) instead of waited for; the next service call sends the
 * queue first, in order. A head frame that is still not out DCPX_TXQ_CEIL_US after it was queued marks the queue dead (the session is dead
 * then): the bound is a clock reading compared at service calls, not a sleep.
 * Log ring: the lines a session would print go into DCPX_LRING_LINES slots of DCPX_LRING_LEN bytes (longer lines are cut); total counts every
 * line ever put, so a reader sees the lines that were overwritten as a number. A line equal to the newest kept one is not stored again: its repeat
 * count grows and the reader sees ` (x<n>)` after it (n = the copies after the first), so one flooding line cannot push the others out.
 */
#ifndef DCPX_TXQ_H
#define DCPX_TXQ_H

#include "types.h"

#define DCPX_TXQ_DEPTH   4
#define DCPX_TXQ_CEIL_US 200000u
#define DCPX_LRING_LINES 64
#define DCPX_LRING_LEN   160

struct dcpx_txq_ent {
    u64 msg, t_us; /* the mailbox message and the time it was queued */
    u32 ep;
};

/* all zero is the empty, live queue */
struct dcpx_txq {
    struct dcpx_txq_ent q[DCPX_TXQ_DEPTH];
    u32 head, n;
    u32 deferred; /* frames that were queued */
    u32 late;     /* of those, frames sent by a later drain */
    u32 refused;  /* frames refused: queue full or dead */
    bool dead;
};

/* queue one frame; false when the queue is full or dead (nothing queued; counted in refused) */
bool dcpx_txq_put(struct dcpx_txq *q, u32 ep, u64 msg, u64 now_us);
bool dcpx_txq_pending(const struct dcpx_txq *q);

/* Send the queue in order. try(ctx, ep, msg) sends one frame when the mailbox has room and says whether it did; the first refusal ends the
 * pass. Returns the number of frames sent, or -1 when the queue is dead (already, or because the head has waited DCPX_TXQ_CEIL_US). */
int dcpx_txq_drain(struct dcpx_txq *q, u64 now_us, bool (*try)(void *ctx, u32 ep, u64 msg), void *ctx);

struct dcpx_lring {
    char line[DCPX_LRING_LINES][DCPX_LRING_LEN];
    u32 rep[DCPX_LRING_LINES]; /* repeats of the line in that slot, collapsed into it */
    u32 total;                 /* lines ever put, repeats included */
    u32 used;                  /* slots ever filled (a collapsed line fills none) */
    char view[DCPX_LRING_LEN + 16]; /* the line with its suffix, written by dcpx_lring_get (not reentrant) */
};

/* true when the line was equal to the newest kept one (after the cut to DCPX_LRING_LEN - 1) and only counted */
bool dcpx_lring_put(struct dcpx_lring *r, const char *s);
/* lines kept, and the i-th of them, 0 = oldest; NULL past the end */
u32 dcpx_lring_kept(const struct dcpx_lring *r);
const char *dcpx_lring_get(const struct dcpx_lring *r, u32 i);

#endif
