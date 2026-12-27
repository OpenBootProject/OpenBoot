/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * dcpx_txq.h: the pure parts of the no-wait mode of a dcpext session (DCPX_F_NOWAIT): the deferred A2I out slot and the quiet log ring.
 * Pure: no MMIO, no clock of its own (the caller passes the time in microseconds), no printing.
 *
 * Out slot: a frame that finds the A2I mailbox full is queued (depth DCPX_TXQ_DEPTH) instead of waited for; the next service call sends the
 * queue first, in order. An endpoint's ring doorbell is a hint: the DCP reads the ring up to the write pointer in the shared header and does not
 * look at the doorbell's argument (firmware 1317.60.10: a second doorbell of an endpoint is dropped while one is pending), so a doorbell that
 * waits takes the newer one's place instead of a second slot (dcpx_txq_bell).
 * A head frame that is still not out DCPX_TXQ_CEIL_US after it was queued is counted as a stall (a clock reading compared at service calls, not
 * a sleep). A stall does not end the session: the frames stay queued, the commands have their own bounds.
 * Log ring: the lines a session would print go into DCPX_LRING_LINES slots of DCPX_LRING_LEN bytes (longer lines are cut); total counts every
 * line ever put, so a reader sees the lines that were overwritten as a number. A line equal to the newest kept one is not stored again: its repeat
 * count grows and the reader sees ` (x<n>)` after it (n = the copies after the first), so one flooding line cannot push the others out.
 */
#ifndef DCPX_TXQ_H
#define DCPX_TXQ_H

#include "types.h"

#define DCPX_TXQ_DEPTH   256 /* more than the log lines the DCP can have out without their acknowledgement */
#define DCPX_TXQ_PASS    32  /* frames one drain sends at most */
#define DCPX_TXQ_RESERVE 8   /* free slots the service wants before it takes another message */
#define DCPX_TXQ_CEIL_US 200000u
#define DCPX_LRING_LINES 64
#define DCPX_LRING_LEN   160

struct dcpx_txq_ent {
    u64 msg, t_us; /* the mailbox message and the time it was queued */
    u32 ep;
};

/* all zero is the empty queue */
struct dcpx_txq {
    struct dcpx_txq_ent q[DCPX_TXQ_DEPTH];
    u32 head, n;
    u32 deferred; /* frames that were queued */
    u32 late;     /* of those, frames sent by a later drain */
    u32 refused;  /* frames refused: queue full */
    u32 merged;   /* doorbells that took the place of a waiting one */
    u32 stalls;   /* times the head waited DCPX_TXQ_CEIL_US */
    bool stalled; /* it does now */
};

/* queue one frame; false when the queue is full (nothing queued; counted in refused) */
bool dcpx_txq_put(struct dcpx_txq *q, u32 ep, u64 msg, u64 now_us);
/* the same for a ring doorbell: a waiting message of this endpoint with the same type (bits 48 and up) gets the new argument */
bool dcpx_txq_bell(struct dcpx_txq *q, u32 ep, u64 msg, u64 now_us);
u32 dcpx_txq_room(const struct dcpx_txq *q);
bool dcpx_txq_pending(const struct dcpx_txq *q);

/* Send the queue in order. try(ctx, ep, msg) sends one frame when the mailbox has room and says whether it did; the first refusal ends the
 * pass, and so does DCPX_TXQ_PASS. Returns the number of frames sent. */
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
