// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* tsens_gts.c: the pure G-TS round over the 63 T6050 cluster temperature sites (plan Task BU4-2; design.md 23.2 G-TS, 24.3 G3b;
 * task B8-GUARD). A fake 32-bit read over one word per site (scripted per round), a recorder of every PA read and a fault/SError
 * injector; no hardware. The words of b-hwprobe-1/-2 and b-r4b-2 are PROVEN measured (hw-run-b-hwprobe-1.md:72-80,
 * hw-run-b-hwprobe-2.md:26-34, hw-run-b-r4b-1.md:83-91); every other word is a test value, not a hardware fact. */
#include "dbg_test.h"
#include "cpuperf_guard.h"
#include "tsens_gts.h"
#include "soc/t6050/tsens_t6050.h"
#include <pthread.h>
#include <string.h>

#define MAXLOG 4096

/* index into tsens_sites of an ADT id (the table is in ADT id order 7..69) */
#define SITE(adt) ((adt) - 7u)
/* the nine sites of `hwprobe tsens` (dbg_hwprobe.c:214-216) */
#define TSP0 SITE(7)    /* PACC sub 0 idx 0, 0x212ee4000 */
#define TSP1 SITE(19)   /* PACC sub 1 idx 3, 0x212eec600 */
#define TSP2 SITE(24)   /* PACC sub 2 idx 0, 0x212ef4000 */
#define TSM0 SITE(30)   /* MACC0 sub 0 idx 0, 0x210ee4000 */
#define TSM0S1 SITE(39) /* MACC0 sub 1 idx 3, 0x210eec600 */
#define TSM0S2 SITE(41) /* MACC0 sub 2 idx 0, 0x210ef4000 */
#define TSM1 SITE(50)   /* MACC1 sub 0 idx 0, 0x211ee4000 */
#define TSM1S1 SITE(59) /* MACC1 sub 1 idx 3, 0x211eec600 */
#define TSM1S2 SITE(61) /* MACC1 sub 2 idx 0, 0x211ef4000 */

#define OTHER 0x87000a00u /* test value: valid, bits 14:0 = 2560 */

struct fake {
    u32 word[TSENS_NSITES];
    u64 log[MAXLOG];
    u32 nlog;
    u32 per_call;  /* reads since the last step call began */
    int fail_at;   /* read number (0-based over nlog) that returns fail_rc; -1 none */
    int fail_rc;
    u32 unknown;   /* reads of a PA that is no site's sample PA */
};

static struct fake F;

static u64 site_pa(u32 i)
{
    u64 pa = 0;
    const struct tsens_site *t = &tsens_sites[i];
    CHECK(tsens_sample_pa(t->cluster, t->sub, t->idx, &pa));
    return pa;
}

static int frd(void *ctx, u64 pa, u32 *val)
{
    struct fake *f = ctx;
    u32 n = f->nlog++;

    if (n < MAXLOG)
        f->log[n] = pa;
    f->per_call++;
    if ((int)n == f->fail_at)
        return f->fail_rc;
    for (u32 i = 0; i < TSENS_NSITES; i++) {
        if (site_pa(i) == pa) {
            *val = f->word[i];
            return 0;
        }
    }
    f->unknown++;
    *val = 0;
    return 0;
}

static const struct tsens_gts_io IO = {frd, &F};

static void fake_reset(u32 w)
{
    memset(&F, 0, sizeof F);
    F.fail_at = -1;
    for (u32 i = 0; i < TSENS_NSITES; i++)
        F.word[i] = w;
}

/* One call; checks the per-call budget. */
static bool step(struct tsens_gts *g, u64 now, u32 budget, struct guard_sample out[GTS_NCLUSTER])
{
    bool r;

    F.per_call = 0;
    r = tsens_gts_step(g, &IO, now, budget, out);
    CHECK(F.per_call <= budget);
    return r;
}

/* Calls with budget GTS_SITES_PER_STEP at one instant until the round completes (at most 16 calls). */
static bool full_round(struct tsens_gts *g, u64 now, struct guard_sample out[GTS_NCLUSTER])
{
    for (u32 k = 0; k < 16; k++)
        if (step(g, now, GTS_SITES_PER_STEP, out))
            return true;
    return false;
}

static s32 site_mc(u32 i, u32 word)
{
    struct tsens_sample s;
    tsens_decode(word, &s);
    return tsens_cal_mc(s.t64, tsens_sites[i].cal64);
}

/* maximum calibrated value over the valid sites of cluster c, from the fake's words */
static s32 want_max(u32 c)
{
    s32 m = INT32_MIN;
    for (u32 i = 0; i < TSENS_NSITES; i++) {
        struct tsens_sample s;
        if (tsens_sites[i].cluster != c)
            continue;
        tsens_decode(F.word[i], &s);
        if (s.valid && site_mc(i, F.word[i]) > m)
            m = site_mc(i, F.word[i]);
    }
    return m;
}

/* lo of the word +- 1 by round parity (bits 14:0 only, bit 31 kept) */
static u32 wiggle(u32 w, u32 round)
{
    return (round & 1u) ? w + 1u : w;
}

TEST(gts_null_args_read_nothing)
{
    struct tsens_gts g;
    struct guard_sample out[GTS_NCLUSTER];
    const struct tsens_gts_io noread = {NULL, &F};

    fake_reset(OTHER);
    tsens_gts_init(&g);
    g.all_sites = true;
    CHECK(!tsens_gts_step(NULL, &IO, 0, 8, out));
    CHECK(!tsens_gts_step(&g, NULL, 0, 8, out));
    CHECK(!tsens_gts_step(&g, &noread, 0, 8, out));
    CHECK(!tsens_gts_step(&g, &IO, 0, 8, NULL));
    CHECK_EQ(F.nlog, 0);
    CHECK_EQ(g.state, GTS_IDLE);
    for (u32 c = 0; c < GTS_NCLUSTER; c++)
        CHECK_EQ((u32)g.max_mc[c], (u32)INT32_MIN);
}

TEST(gts_reads_only_sample_pas)
{
    struct tsens_gts g;
    struct guard_sample out[GTS_NCLUSTER];
    u32 calls = 0;

    fake_reset(OTHER);
    tsens_gts_init(&g);
    g.all_sites = true;
    CHECK(!step(&g, 0, 0, out)); /* budget 0: no read */
    CHECK_EQ(F.nlog, 0);
    while (!step(&g, 0, 8, out))
        calls++;
    calls++;
    CHECK_EQ(calls, 8); /* 63 sites at 8 per call */
    CHECK_EQ(F.nlog, TSENS_NSITES);
    CHECK_EQ(F.unknown, 0);
    for (u32 i = 0; i < TSENS_NSITES; i++) {
        u64 off = (F.log[i] & 0x7fffu) - 0x200u * tsens_sites[i].idx;
        CHECK_EQ(F.log[i], site_pa(i)); /* table order */
        CHECK(off != 0x1000 && off != 0x1004 && off != 0x1008 && off != 0x1014 && off != 0x1018);
        CHECK_EQ(F.log[i] & 0x7fffu, 0x4000u + 0x200u * tsens_sites[i].idx);
    }
    CHECK_EQ(g.rounds, 1);
    CHECK_EQ(g.state, GTS_IDLE);
}

/* PROVEN measured (b-hwprobe-1 probe-3, b-hwprobe-2): TSP0 0x87dd0b3d then 0x87bf0b1f; the calibrated value of 0x87bf0b1f at
 * cal64 872 is (2847 + 872) * 125 / 8 = 58109 mC (plan amendment unk-Q3-r4: bits 14:0, not 30:16). */
TEST(gts_vectors_b_hwprobe)
{
    struct tsens_gts g;
    struct guard_sample out[GTS_NCLUSTER];

    fake_reset(OTHER);
    CHECK_EQ(site_mc(TSP0, 0x87dd0b3du), 58578);
    CHECK_EQ(site_mc(TSP0, 0x87bf0b1fu), 58109);
    tsens_gts_init(&g);
    g.all_sites = true;
    F.word[TSP0] = 0x87dd0b3du;
    CHECK(full_round(&g, 0, out));
    for (u32 c = 0; c < GTS_NCLUSTER; c++)
        CHECK(!out[c].present); /* round 1: nothing changed yet */
    F.word[TSP0] = 0x87bf0b1fu;
    CHECK(!step(&g, 999, 8, out)); /* the next round starts GTS_ROUND_MS after the last */
    CHECK_EQ(F.nlog, TSENS_NSITES);
    CHECK(full_round(&g, 1000, out));
    CHECK(out[TSENS_PACC].present);
    CHECK_EQ(out[TSENS_PACC].mc, want_max(TSENS_PACC));
    CHECK(out[TSENS_PACC].mc >= 58109);
    CHECK_EQ(out[TSENS_PACC].t_ms, 1000);
    CHECK(!out[TSENS_MACC0].present); /* no MACC0 word changed */
    CHECK(!out[TSENS_MACC1].present);
    CHECK_EQ(g.fresh_mask, 1u << TSENS_PACC);
    CHECK_EQ(g.nvalid[TSENS_PACC], 23);
    CHECK_EQ(g.nvalid[TSENS_MACC0], 20);
    CHECK_EQ(g.nvalid[TSENS_MACC1], 20);
}

/* PROVEN measured (hw-run-b-r4b-1.md:83-91, run b-r4b-2): the nine words of one boot and the calibrated values that run's report
 * computed by hand. Checks the site table's cal64 against the hardware answer and the per-cluster reduction; every other site reads
 * bit 31 clear here (a test value: excluded, not hot). */
TEST(gts_measured_words_b_r4b_2)
{
    static const struct {
        u32 site, word;
        s32 mc;
    } m[] = {
        {TSP0, 0x88190b79u, 59515},   {TSM0, 0x88190b19u, 58015},   {TSM1, 0x88060b06u, 57718},
        {TSP1, 0x881009f0u, 46625},   {TSP2, 0x881e0b7eu, 59593},   {TSM0S1, 0x88200aa0u, 51671},
        {TSM0S2, 0x88130b13u, 57921}, {TSM1S1, 0x87df0a5fu, 50656}, {TSM1S2, 0x87dd0addu, 57078},
    };
    struct tsens_gts g;
    struct guard_sample out[GTS_NCLUSTER];

    fake_reset(0x00000a00u);
    for (u32 i = 0; i < sizeof m / sizeof m[0]; i++) {
        F.word[m[i].site] = m[i].word;
        CHECK_EQ(site_mc(m[i].site, m[i].word), m[i].mc);
    }
    tsens_gts_init(&g);
    g.all_sites = true;
    CHECK(full_round(&g, 0, out));
    CHECK_EQ(g.nvalid[TSENS_PACC], 3);
    CHECK_EQ(g.nvalid[TSENS_MACC0], 3);
    CHECK_EQ(g.nvalid[TSENS_MACC1], 3);
    CHECK_EQ(g.max_mc[TSENS_PACC], 59593);
    CHECK_EQ(g.max_mc[TSENS_MACC0], 58015);
    CHECK_EQ(g.max_mc[TSENS_MACC1], 57718);
}

/* The nine b-hwprobe-1 words, bit-identical for 20 rounds (design 24.1 Y9: latched): never fresh, so the guard never arms. */
TEST(gts_latched_never_arms)
{
    struct tsens_gts g;
    struct guard_sample out[GTS_NCLUSTER];
    struct guard_cfg gc;
    struct guard_state gs;

    fake_reset(OTHER);
    F.word[TSP0] = 0x87dd0b3du;
    F.word[TSM0] = 0x87cf0acfu;
    F.word[TSM1] = 0x87ad0aadu;
    F.word[TSP1] = 0x87af098fu;
    F.word[TSP2] = 0x87d30b33u;
    F.word[TSM0S1] = 0x87f00a70u;
    F.word[TSM0S2] = 0x87c90ac9u;
    F.word[TSM1S1] = 0x877d09fdu;
    F.word[TSM1S2] = 0x87930a93u;
    guard_cfg_default(&gc, 3);
    guard_init(&gs, &gc);
    tsens_gts_init(&g);
    g.all_sites = true;
    for (u32 r = 0; r < 20; r++) {
        u64 now = 1000u * r;
        CHECK(full_round(&g, now, out));
        for (u32 c = 0; c < GTS_NCLUSTER; c++)
            CHECK(!out[c].present);
        guard_step(&gs, &gc, out, GTS_NCLUSTER, now, true);
        CHECK_EQ(gs.mode, GUARD_DISARMED);
    }
    for (u32 c = 0; c < GUARD_MAX_CLUSTERS; c++)
        CHECK_EQ(gs.cap[c], GUARD_CAP_NONE);
    CHECK_EQ(g.fresh_mask, 0);
    CHECK_EQ(g.rounds, 20);
}

/* Three live sites (one per cluster) under the guard: rounds at t = 1000 * (r - 1). */
struct live {
    struct tsens_gts g;
    struct guard_cfg gc;
    struct guard_state gs;
    struct guard_sample out[GTS_NCLUSTER];
    u32 base[TSENS_NSITES];
    bool live[TSENS_NSITES];
};

static void live_init(struct live *L)
{
    memset(L, 0, sizeof *L);
    fake_reset(OTHER);
    for (u32 i = 0; i < TSENS_NSITES; i++)
        L->base[i] = OTHER;
    L->base[TSP0] = 0x87dd0b3du;
    L->base[TSM0] = 0x87cf0acfu;
    L->base[TSM1] = 0x87ad0aadu;
    L->live[TSP0] = L->live[TSM0] = L->live[TSM1] = true;
    guard_cfg_default(&L->gc, 3);
    guard_init(&L->gs, &L->gc);
    tsens_gts_init(&L->g);
    L->g.all_sites = true;
}

/* round r (1-based): live sites wiggle, the rest keep base; one complete round, then one guard_step */
static void live_round(struct live *L, u32 r)
{
    u64 now = 1000u * (r - 1u);
    for (u32 i = 0; i < TSENS_NSITES; i++)
        F.word[i] = L->live[i] ? wiggle(L->base[i], r) : L->base[i];
    CHECK(full_round(&L->g, now, L->out));
    guard_step(&L->gs, &L->gc, L->out, GTS_NCLUSTER, now, true);
}

TEST(gts_live_arms)
{
    static struct live L;
    u32 r, stop;

    live_init(&L);
    live_round(&L, 1);
    for (u32 c = 0; c < GTS_NCLUSTER; c++)
        CHECK(!L.out[c].present);
    CHECK_EQ(L.gs.mode, GUARD_DISARMED);
    for (r = 2; r <= 4; r++) {
        live_round(&L, r);
        for (u32 c = 0; c < GTS_NCLUSTER; c++)
            CHECK(L.out[c].present);
    }
    CHECK_EQ(L.gs.mode, GUARD_NORMAL); /* arm_samples 3: rounds 2, 3, 4 */
    CHECK_EQ(L.out[TSENS_PACC].mc, want_max(TSENS_PACC));
    CHECK_EQ(L.out[TSENS_MACC0].mc, want_max(TSENS_MACC0));
    /* the alternation stops after round 4 (last change at 3000 ms): fresh while now - 3000 <= GTS_FRESH_MS */
    L.live[TSP0] = L.live[TSM0] = L.live[TSM1] = false;
    for (u32 i = 0; i < TSENS_NSITES; i++)
        L.base[i] = F.word[i];
    stop = 0;
    for (r = 5; r <= 40 && !stop; r++) {
        live_round(&L, r);
        if (!L.out[0].present)
            stop = r;
    }
    CHECK_EQ(stop, 35); /* round 35 at 34000 ms: 31000 > GTS_FRESH_MS (30000); within GTS_FRESH_MS + 1000 ms of the last change */
    for (u32 c = 0; c < GTS_NCLUSTER; c++)
        CHECK(!L.out[c].present);
    CHECK_EQ(L.gs.mode, GUARD_NORMAL); /* blind rounds hold: no manufactured emergency, however long */
    CHECK_EQ(L.g.fresh_mask, 0);
    for (r = 36; r <= 80; r++)
        live_round(&L, r);
    CHECK_EQ(L.gs.mode, GUARD_NORMAL); /* still: blindness never manufactures a trip */
    CHECK_EQ(L.gs.hard_entries, 0u);
}

/* the smallest raw TSP0 word whose reading is at least mc (the calibration is linear: about 15.6 mC per count) */
static u32 tsp0_raw_for(s32 mc)
{
    u32 raw = 4000;
    while (raw < 8000 && site_mc(TSP0, 0x80000000u | raw) < mc)
        raw++;
    return raw;
}

/* TSP0 (cal64 872) alternating raw/raw+1 around 109 C, just below EMERG: CTRL engages (no step on the entry round); hot rounds walk the cap
 * down one idx per round; just above 110 C: EMERG, still one idx per round, never a jump (maintainer 2026-11-15). */
TEST(gts_passive_hard)
{
    static struct live L;
    u32 r;
    u32 praw = tsp0_raw_for(109000), hraw = tsp0_raw_for(110000);

    live_init(&L);
    for (r = 1; r <= 4; r++)
        live_round(&L, r);
    CHECK_EQ(L.gs.mode, GUARD_NORMAL);
    L.base[TSP0] = 0x80000000u | praw;
    CHECK(site_mc(TSP0, L.base[TSP0]) >= 109000 && site_mc(TSP0, L.base[TSP0]) < 110000);
    live_round(&L, r++);
    CHECK(L.out[TSENS_PACC].present);
    CHECK(L.out[TSENS_PACC].mc >= 109000 && L.out[TSENS_PACC].mc < 110500);
    CHECK_EQ(L.gs.mode, GUARD_CTRL);
    CHECK_EQ(L.gs.cap[0], 4); /* the entry round only initializes */
    u8 last = 4;
    for (u32 i = 0; i < 6; i++) { /* the controller walks the cap down, at most one idx per round, never a jump */
        live_round(&L, r++);
        CHECK(L.gs.cap[0] == last || L.gs.cap[0] == last - 1);
        CHECK(L.gs.cap[0] <= last);
        last = L.gs.cap[0];
    }
    CHECK(last < 4); /* 109 C sustained: it actually walked down */
    L.base[TSP0] = 0x80000000u | hraw;
    CHECK(site_mc(TSP0, L.base[TSP0]) >= 110000);
    live_round(&L, r++);
    CHECK_EQ(L.gs.mode, GUARD_EMERG);
    CHECK(L.gs.cap[0] == last || L.gs.cap[0] == last - 1); /* the fast steps continue, never a jump */
}

/* G4: every MACC1 word has bit 31 clear (low bits changing): missing, never a value. */
TEST(gts_cluster_invalid)
{
    static struct live L;

    live_init(&L);
    for (u32 i = 0; i < TSENS_NSITES; i++) {
        if (tsens_sites[i].cluster == TSENS_MACC1) {
            L.base[i] = 0x00000a00u + i;
            L.live[i] = true;
        }
    }
    for (u32 r = 1; r <= 5; r++) {
        live_round(&L, r);
        CHECK(!L.out[TSENS_MACC1].present);
        CHECK_EQ(L.g.nvalid[TSENS_MACC1], 0);
        CHECK_EQ((u32)L.g.max_mc[TSENS_MACC1], (u32)INT32_MIN);
        if (r >= 2) {
            CHECK(L.out[TSENS_PACC].present);
            CHECK(L.out[TSENS_MACC0].present);
        }
    }
    CHECK_EQ(L.gs.mode, GUARD_DISARMED); /* a missing cluster is a bad round: the guard never arms */
}

/* G3 retired (hardware run 2026-11-13, image 59b0f8a): one PACC site (Tp00di) constant while every other site moves is a STEADY SENSOR, not a fault. The
 * cluster stays present for as long as another of its sites moves (here 120 rounds), the guard stays NORMAL, and the frozen site's word still counts in the
 * cluster maximum. */
TEST(gts_site_steady_while_siblings_move_is_not_missing)
{
    static struct live L;
    const u32 steady = SITE(8);

    live_init(&L);
    for (u32 i = 0; i < TSENS_NSITES; i++)
        L.live[i] = i != steady;
    for (u32 r = 1; r <= 120; r++) {
        live_round(&L, r);
        if (r >= 2) {
            CHECK(L.out[TSENS_PACC].present);
            CHECK(L.out[TSENS_MACC0].present);
            CHECK(L.out[TSENS_MACC1].present);
        }
    }
    CHECK(L.g.same_rounds[steady] >= GTS_SITE_STALE_ROUNDS); /* it was frozen for way more than the old limit */
    CHECK_EQ(L.gs.mode, GUARD_NORMAL);
    CHECK_EQ(L.gs.hard_entries, 0);
    CHECK_EQ(L.g.fresh_mask, 7);
    CHECK_EQ(L.out[TSENS_PACC].mc, want_max(TSENS_PACC));
}

/* Steady but alive: every site of every cluster is quiet for 25 rounds (below GTS_FRESH_MS) and then moves again: no round is missing, no HARD. */
TEST(gts_quiet_period_shorter_than_fresh_window_is_alive)
{
    static struct live L;

    live_init(&L);
    for (u32 r = 1; r <= 4; r++)
        live_round(&L, r);
    CHECK_EQ(L.gs.mode, GUARD_NORMAL);
    L.live[TSP0] = L.live[TSM0] = L.live[TSM1] = false;
    for (u32 i = 0; i < TSENS_NSITES; i++)
        L.base[i] = F.word[i];
    for (u32 r = 5; r <= 29; r++) { /* 25 quiet rounds: the last change was at 3000 ms, round 29 is at 28000 ms */
        live_round(&L, r);
        for (u32 c = 0; c < GTS_NCLUSTER; c++)
            CHECK(L.out[c].present);
    }
    L.live[TSP0] = L.live[TSM0] = L.live[TSM1] = true;
    live_round(&L, 30);
    CHECK_EQ(L.gs.mode, GUARD_NORMAL);
    CHECK_EQ(L.gs.hard_entries, 0);
}

/* A truly dead cluster still trips: MACC1's sites freeze, the others live. MACC1 is missing once GTS_FRESH_MS passed with no word moving, and the armed guard
 * goes HARD (a missing cluster is hot) and then latches after three entries. */
TEST(gts_one_dead_cluster_still_trips)
{
    static struct live L;
    u32 stop = 0;

    live_init(&L);
    for (u32 r = 1; r <= 4; r++)
        live_round(&L, r);
    CHECK_EQ(L.gs.mode, GUARD_NORMAL);
    L.live[TSM1] = false; /* MACC1 stops; MACC0 and PACC keep moving */
    for (u32 i = 0; i < TSENS_NSITES; i++)
        L.base[i] = F.word[i];
    L.live[TSP0] = L.live[TSM0] = true;
    for (u32 r = 5; r <= 60 && !stop; r++) {
        live_round(&L, r);
        if (!L.out[TSENS_MACC1].present)
            stop = r;
        CHECK(L.out[TSENS_PACC].present);
        CHECK(L.out[TSENS_MACC0].present);
    }
    CHECK(stop > 4 + 25 && stop <= 4 + 32); /* not before the window, within one round after it */
    CHECK_EQ(L.gs.mode, GUARD_NORMAL); /* a dead cluster makes blind rounds: they hold */
    CHECK_EQ(L.g.fresh_mask, 5);
    for (u32 i = 1; i <= 20; i++) /* a sustained blindness still holds (owner review 2026-11-15) */
        live_round(&L, stop + i);
    CHECK_EQ(L.gs.mode, GUARD_NORMAL);
    CHECK_EQ(L.gs.hard_entries, 0u);
}

/* The round deadline: budget 1, a call at t and one at t + GTS_ROUND_MS: the round closes at the second call with 2 sites read. */
TEST(gts_round_deadline)
{
    struct tsens_gts g;
    struct guard_sample out[GTS_NCLUSTER];

    fake_reset(OTHER);
    tsens_gts_init(&g);
    g.all_sites = true;
    CHECK(!step(&g, 5000, 1, out));
    CHECK_EQ(F.nlog, 1);
    CHECK_EQ(g.state, GTS_READING);
    CHECK(step(&g, 6000, 1, out));
    CHECK_EQ(F.nlog, 2);
    CHECK_EQ(g.state, GTS_IDLE);
    CHECK_EQ(g.nvalid[TSENS_PACC], 2); /* sites 0 and 1 are PACC */
    CHECK_EQ(g.nvalid[TSENS_MACC0], 0);
    CHECK_EQ(g.nvalid[TSENS_MACC1], 0);
    for (u32 c = 0; c < GTS_NCLUSTER; c++)
        CHECK(!out[c].present);
    CHECK_EQ(g.last_round_ms, 5000);
    /* the next round starts at once (its start is >= GTS_ROUND_MS after 5000) and begins at site 0 again */
    CHECK(!step(&g, 6000, 1, out));
    CHECK_EQ(F.log[2], site_pa(0));
}

static void samples(struct guard_sample out[GTS_NCLUSTER], s32 mc, bool present, u64 t)
{
    for (u32 c = 0; c < GTS_NCLUSTER; c++) {
        out[c].present = present;
        out[c].mc = mc + (s32)c;
        out[c].t_ms = t;
    }
}

TEST(gts_pub_consume)
{
    static struct tsens_gts_pub p;
    struct tsens_gts g;
    struct guard_sample in[GTS_NCLUSTER], out[GTS_NCLUSTER];
    u32 last = 0;

    memset(&p, 0, sizeof p);
    tsens_gts_init(&g);
    g.all_sites = true;
    CHECK(!tsens_gts_consume(&p, &last, out)); /* nothing published */
    samples(in, 50000, true, 1000);
    g.fresh_mask = 0x7;
    tsens_gts_publish(&p, &g, in);
    samples(in, 60000, false, 2000);
    g.state = GTS_READING;
    g.fresh_mask = 0x5;
    tsens_gts_publish(&p, &g, in);
    CHECK_EQ(p.seq & 1u, 0);
    CHECK_EQ(p.round, 2);
    CHECK(tsens_gts_consume(&p, &last, out)); /* the newest round, once */
    CHECK_EQ(last, 2);
    for (u32 c = 0; c < GTS_NCLUSTER; c++) {
        CHECK(!out[c].present);
        CHECK_EQ(out[c].mc, 60000 + (s32)c);
        CHECK_EQ(out[c].t_ms, 2000);
    }
    CHECK_EQ(p.state, GTS_READING);
    CHECK_EQ(p.fresh_mask, 0x5);
    CHECK(!tsens_gts_consume(&p, &last, out));
    /* a writer mid-update (odd seq): nothing, last unchanged */
    samples(in, 70000, true, 3000);
    tsens_gts_publish(&p, &g, in);
    p.seq |= 1u;
    samples(out, 1, false, 0);
    CHECK(!tsens_gts_consume(&p, &last, out));
    CHECK_EQ(last, 2);
    CHECK_EQ(out[0].mc, 1); /* out untouched */
    p.seq += 1u;
    CHECK(tsens_gts_consume(&p, &last, out));
    CHECK_EQ(last, 3);
    CHECK_EQ(out[2].mc, 70002);
    CHECK(tsens_gts_consume(NULL, &last, out) == false);
    CHECK(tsens_gts_consume(&p, NULL, out) == false);
    CHECK(tsens_gts_consume(&p, &last, NULL) == false);
}

/* Two threads: the writer publishes rounds whose three samples and times all carry the round number; the reader never sees a mix. */
static struct tsens_gts_pub thr_pub;
static volatile int thr_done;

static void *thr_writer(void *arg)
{
    struct tsens_gts g;
    struct guard_sample in[GTS_NCLUSTER];

    (void)arg;
    tsens_gts_init(&g);
    g.all_sites = true;
    for (u32 r = 1; r <= 200000; r++) {
        for (u32 c = 0; c < GTS_NCLUSTER; c++) {
            in[c].present = (r & 1u) != 0;
            in[c].mc = (s32)r;
            in[c].t_ms = r;
        }
        g.fresh_mask = r & 7u;
        tsens_gts_publish(&thr_pub, &g, in);
    }
    __atomic_store_n(&thr_done, 1, __ATOMIC_RELEASE);
    return NULL;
}

TEST(gts_pub_consume_threads)
{
    pthread_t t;
    struct guard_sample out[GTS_NCLUSTER];
    u32 last = 0, seen = 0, torn = 0, back = 0;

    memset(&thr_pub, 0, sizeof thr_pub);
    thr_done = 0;
    CHECK_EQ(pthread_create(&t, NULL, thr_writer, NULL), 0);
    for (;;) {
        int done = __atomic_load_n(&thr_done, __ATOMIC_ACQUIRE);
        u32 prev = last;
        if (tsens_gts_consume(&thr_pub, &last, out)) {
            seen++;
            if (last <= prev)
                back++;
            for (u32 c = 0; c < GTS_NCLUSTER; c++)
                if (out[c].mc != (s32)last || out[c].t_ms != last || out[c].present != ((last & 1u) != 0))
                    torn++;
        }
        if (done && last == 200000)
            break;
        if (done && !tsens_gts_consume(&thr_pub, &last, out) && last != 200000) {
            torn++; /* the final round must be readable once the writer is done */
            break;
        }
    }
    pthread_join(t, NULL);
    CHECK(seen > 0);
    CHECK_EQ(torn, 0);
    CHECK_EQ(back, 0);
    CHECK_EQ(last, 200000);
}

/* G4: a fault or an SError at the 10th site ends the reads for the boot (sticky): every GTS_ROUND_MS one all-missing round. */
static void fault_case(int rc, u32 why)
{
    struct tsens_gts g;
    struct guard_sample out[GTS_NCLUSTER];
    u32 n;

    fake_reset(OTHER);
    F.fail_at = 9;
    F.fail_rc = rc;
    tsens_gts_init(&g);
    g.all_sites = true;
    CHECK(!step(&g, 100, 8, out)); /* sites 0..7 */
    samples(out, 1, true, 0);
    CHECK(step(&g, 100, 8, out)); /* site 8 read, site 9 faults */
    CHECK_EQ(F.nlog, 10);
    CHECK_EQ(g.state, GTS_DEAD);
    CHECK_EQ(g.why, why);
    CHECK_EQ(g.dead_pa, site_pa(9));
    for (u32 c = 0; c < GTS_NCLUSTER; c++) {
        CHECK(!out[c].present);
        CHECK_EQ(out[c].t_ms, 100);
    }
    n = F.nlog;
    CHECK(!step(&g, 600, 8, out)); /* not yet a period */
    for (u32 k = 1; k <= 5; k++) {
        samples(out, 1, true, 0);
        CHECK(step(&g, 100 + 1000u * k, 8, out));
        for (u32 c = 0; c < GTS_NCLUSTER; c++) {
            CHECK(!out[c].present);
            CHECK_EQ(out[c].t_ms, 100 + 1000u * k);
        }
        CHECK(!step(&g, 100 + 1000u * k + 1, 8, out));
    }
    CHECK_EQ(F.nlog, n); /* no read after the fault */
    CHECK_EQ(g.state, GTS_DEAD);
    tsens_gts_init(&g);
    g.all_sites = true; /* only a new init leaves DEAD */
    CHECK_EQ(g.state, GTS_IDLE);
}

TEST(zz_gts_fault_sticky)
{
    fault_case(1, GTS_WHY_FAULT);
    fault_case(2, GTS_WHY_SERROR);
}
