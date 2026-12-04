/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tsens_gts.h: G-TS, the thermal guard's source on the T6050 cluster temperature sensors (design.md 23.2 G-TS and rules G1-G6,
 * 24.2, 24.3 G3b; plan Task BU4-2; task B8-GUARD). One pure, bounded step function reads the 63 sites of tsens_t6050.c through an
 * injected 32-bit read, reduces them per cluster to a calibrated maximum and hands three struct guard_sample per completed round
 * to the guard; a seqlock record carries a completed round from the reading core (the debug core, plan BU4-3) to the guard host.
 *
 * Pure: types.h, tsens_t6050.h and cpuperf_guard.h only; no clock (now_ms is an argument), no MMIO of its own (every load goes
 * through io->rd32), no printf, no floating point. __atomic builtins only in tsens_gts_publish / tsens_gts_consume.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC / thermal zone with EL2-backed registers),
 * later a native Windows driver.
 *
 * Labels (design 24.1, 26/27, 29):
 *   PROVEN  site PAs base + 0x8000*sub + 0x4000 + 0x200*idx (PMP 0x1012908-0x1012918, regions of class 0x10649b0; design 20.1 X1,
 *           24.1 Y8); valid = bit 31; value = bits 14:0 in 1/64 C (Y8); cal64 per site from the ADT row (tsens_t6050.c);
 *           site-to-cluster map (PMP static device records, tsens_t6050.h); the nine sites of `hwprobe tsens` read without a fault,
 *           valid, 46.6-59.6 C by this decode at idle (runs b-hwprobe-1/-2/-3, b-r4b-2: hw-run-b-hwprobe-1.md:72-80,
 *           hw-run-b-r4b-1.md:83-91).
 *   INFERRED  the unit 1/64 C; that bits 14:0 + cal64 is the scale of Apple's 110/125 C trips (design 27.2: the guard reads hot by
 *           K/64 = 7.5-13.5 C if the trip field is bits 30:16; ruling R5-1 keeps this, the hotter, decode).
 *   UNRESOLVED  U-B30 (are the words refreshed inside one boot; Y9 says latched, so G3b keeps a latched block from ever arming);
 *           U-B33 (rise under load); U-B29 (reads with a guest; a fault ends the reads, G4); U-B45 (the 54 sites no run has read);
 *           site-to-core map U-B36 (not needed: caps are per cluster).
 * Rules: G3 (RETIRED after hardware run 2026-11-13, image 59b0f8a: "a site identical for GTS_SITE_STALE_ROUNDS rounds while a sibling
 * changed makes the cluster missing" fired on real, steady sensors at 57-60 C and tripped the guard within minutes; a frozen site now only keeps
 * its last word in the cluster maximum, and a cluster is missing only when ALL its read sites stayed identical for GTS_FRESH_MS, i.e. G3b), G3b (a cluster whose words did not change within GTS_FRESH_MS is not fresh = missing; a cluster that never
 * changed is never fresh), G4 (a cluster with no valid site is missing; a fault or SError on any load ends the reads until
 * tsens_gts_init, and every GTS_ROUND_MS a round with all three clusters missing follows), G5 (no store: struct tsens_gts_io has
 * no write member). A missing cluster is hot for an armed guard (cpuperf_guard.h rule 1) and keeps a disarmed guard disarmed. */
#ifndef TSENS_GTS_H
#define TSENS_GTS_H

#include "types.h"
#include "cpuperf_guard.h"
#include "soc/t6050/tsens_t6050.h"

#define GTS_NCLUSTER 3u           /* out[] order = TSENS_MACC0, TSENS_MACC1, TSENS_PACC (tsens_t6050.h) */
#define GTS_ROUND_MS 1000u        /* a round starts at most every 1000 ms (design 23.2 G-TS) */
#define GTS_FRESH_MS 30000u       /* design 24.3 G3b; 30 s since the steady-sensor hang of 59b0f8a (was 5 s); a block that never changes is still never fresh; UNRESOLVED U-B30 */
#define GTS_SITE_STALE_ROUNDS 30u /* design 23.2 G3: only counted now (same_rounds), no longer makes a cluster missing */
#define GTS_SITES_PER_STEP 8u     /* default budget of one step */

enum gts_state { GTS_IDLE = 0, GTS_READING = 1, GTS_DEAD = 2 };
enum gts_why { GTS_WHY_NONE = 0, GTS_WHY_FAULT = 1, GTS_WHY_SERROR = 2 };

/* One 32-bit load of pa. 0: *val set; 1: synchronous fault; 2: an SError is pending after the access (sticky). There is no write
 * member: G5 by construction. */
struct tsens_gts_io {
    int (*rd32)(void *ctx, u64 pa, u32 *val);
    void *ctx;
};

struct tsens_gts {
    u32 state, why, next, rounds; /* enum gts_state, enum gts_why, next site of the open round, completed rounds */
    u64 dead_pa;                  /* PA of the load that faulted (DEAD) */
    u64 round_start_ms;           /* start of the open round */
    u64 last_round_ms;            /* start of the last completed round; in DEAD the time of the last all-missing round */
    u32 raw[TSENS_NSITES], prev[TSENS_NSITES];
    u8 have[TSENS_NSITES], prev_have[TSENS_NSITES]; /* read in the open / the previous round */
    u16 same_rounds[TSENS_NSITES];                  /* consecutive compared rounds the site's word stayed identical (G3) */
    u64 first_change_ms[GTS_NCLUSTER], last_change_ms[GTS_NCLUSTER]; /* G3b; meaningful when bit c of ever_mask is set */
    s32 max_mc[GTS_NCLUSTER];     /* last completed round; INT32_MIN when no valid site */
    u32 nvalid[GTS_NCLUSTER];
    u32 fresh_mask;               /* bit c: cluster c fresh by G3b at the last completed round */
    u32 ever_mask;                /* bit c: a word of cluster c changed in some round (G3b's "first_change_ms != 0", also at 0 ms) */
    bool started;
    bool all_sites; /* false (zero, the default after tsens_gts_init): only the nine sites tsens_site_proven names are read, the other 54 are
                     * skipped without a load (U-B45: never read on hardware); true: all 63 (host tests, an explicit sweep) */
};

/* zero, state IDLE, max_mc INT32_MIN */
void tsens_gts_init(struct tsens_gts *g);

/* At most `budget` rd32 calls (budget 0 = no read). Returns true when this call completed a round (or, DEAD, when GTS_ROUND_MS
 * passed since the last returned round); out[0..2] then hold the round's samples, else out is untouched. g, io, io->rd32 or out
 * NULL: returns false, no read. A clock that went back (now_ms before the last round's start) starts a round at once. */
bool tsens_gts_step(struct tsens_gts *g, const struct tsens_gts_io *io, u64 now_ms, u32 budget,
                    struct guard_sample out[GTS_NCLUSTER]);

/* Seqlock carrier from the reading core to the guard host. One writer (tsens_gts_publish); any number of readers.
 * round counts publishes (1 = the first), DEAD periods included; fresh_mask, why and dead_pa are copies of the writer's struct
 * tsens_gts for the status page (beyond the plan's field list, task B8-GUARD ruling). Every field only through __atomic. */
struct tsens_gts_pub {
    u32 seq, round, state;
    s32 mc[GTS_NCLUSTER];
    u8 present[GTS_NCLUSTER];
    u64 t_ms[GTS_NCLUSTER];
    u32 fresh_mask, why;
    u64 dead_pa;
};

/* seq odd (relaxed), release fence, every field (relaxed), seq even (release). p, g or out NULL: nothing. */
void tsens_gts_publish(struct tsens_gts_pub *p, const struct tsens_gts *g, const struct guard_sample out[GTS_NCLUSTER]);

/* true and out filled when p holds a round newer than *last_round (then *last_round = that round); false otherwise (out and
 * *last_round untouched), also while the writer is mid-update (odd seq or seq changed during the copy). seq acquire, fields
 * relaxed, acquire fence, seq again. p, last_round or out NULL: false. */
bool tsens_gts_consume(const struct tsens_gts_pub *p, u32 *last_round, struct guard_sample out[GTS_NCLUSTER]);

/* The status fields published with a round (for the status page). */
struct tsens_gts_info {
    u32 round, state, fresh_mask, why;
    u64 dead_pa;
};
/* tsens_gts_consume, plus (info not NULL) the status fields of the same round, read inside the same seqlock pass. */
bool tsens_gts_consume_info(const struct tsens_gts_pub *p, u32 *last_round, struct guard_sample out[GTS_NCLUSTER],
                            struct tsens_gts_info *info);

#endif
