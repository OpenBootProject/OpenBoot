/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* ANS_GSTAT_SUM=1: the status words of the native NVMe driver (include/ans_native.h, ANSN_GSTAT) without filling the log ring.
 *
 * The driver writes its running counts whenever they have changed and the adapter has been idle for two ticks. In a game that is five rounds of a dozen words
 * a second: 3.6 KB/s into a ring of 64 KB, which then reaches back 13 to 19 s (seen 2026-12-24). Here the counts are kept and said in one line a minute, the
 * values of the last whole round. What somebody looks for after a fault is still written at once:
 *   - the words 0..7 and 31 (start, stop, crash, refused WRITEs, the dump of a crashed coprocessor), and every word while no start has returned 0;
 *   - the counts that should stand still or say that something came late: 11 completions that only the tick found, 15 BUSY answers, 18 the high-water marks,
 *     19 loops that ended by their cap, 20 failed commands. Each at most once a second; the value a second held back is said after it;
 *   - a request that stands: three heartbeats (word 15, bit 31) in a row with a command in flight and the head of the completion queue at the same place. Two could
 *     be chance under a steady load, the queue is a ring;
 *   - slow READs: a round whose READs took ANS_GSTAT_SLOW_US or more on average. The driver tells sums only: one slow READ among many quick ones is not seen.
 * A crash and a stop say the counts once more first. `monitor nvme` shows the newest ones at any time, and how long ago the driver wrote its last word: the ring no
 * longer dates that after a freeze. */
#ifndef ANS_GSTAT_H
#define ANS_GSTAT_H

#include "ans_native.h"
#include "types.h"

#define ANS_GSTAT_FIRST_S 5u     /* the first line of counts after a start */
#define ANS_GSTAT_EVERY_S 60u    /* the next ones */
#define ANS_GSTAT_SLOW_US 10000u /* in a game a round's READs took 0.18 ms on average in the middle and 3.4 ms at most (215 rounds, 2026-12-24) */
#define ANS_GSTAT_LINE 480u      /* holds the longest line: every count and the heartbeat with eight digits */

struct ans_gstat {
    u32 v[ANSN_GSTAT_SLOTS];  /* the newest value of each running count; 15: the BUSY answers, the heartbeat is hb */
    u64 at[ANSN_GSTAT_SLOTS]; /* when a count was last said at once */
    u32 have, said, owed;     /* a bit a count: told since the start; said at once before; to be said when its second is over */
    u32 last;                 /* the word before this one: a round goes upwards, so a lower one begins the next */
    u32 hb, hb_same;          /* the newest heartbeat, 0: none; how often in a row the queue's head had not moved */
    u32 done, writes, lat;    /* completions, WRITEs and READ time at the end of the last round with READs */
    u64 hb_at, hb_since;      /* the newest heartbeat; the first one with this queue head */
    u64 hb_said, slow_said;   /* when these two were last said, 0: never */
    u64 sum_at;               /* when the next line of counts is due */
    bool run, news, base;     /* a start returned 0; a count was told since the last line of counts; done/writes/lat hold a round */
};

/* Both write at most one line, with its newline, into `out` and return its length (0: nothing to say). `now` in ticks of `freq` a second.
 * ans_gstat_sum comes first, with the word that is about to be taken: the line of counts when it is due. */
int ans_gstat_sum(struct ans_gstat *g, u32 slot, u64 now, u64 freq, char *out, u32 max);
int ans_gstat_word(struct ans_gstat *g, u32 slot, u32 val, u64 now, u64 freq, char *out, u32 max);

/* one word of the guest: into the log ring by these rules */
void ans_gstat_log(u32 slot, u32 val, u64 now, u64 freq);
/* the newest counts and the age of the last word, one line for `monitor nvme` */
int ans_gstat_now(u64 now, u64 freq, char *out, u32 max);

#endif
