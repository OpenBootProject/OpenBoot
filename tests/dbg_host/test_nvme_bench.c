// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* nvme_bench_core.c against a fake controller that behaves like the ANS where it matters for G2b run 1: a doorbell for a hardware tag that is
 * still live (not yet invalidated by the reap) is a "duplicate tag error" and kills the coprocessor. Completions arrive out of order and at
 * different speeds, through a 64-entry CQ with a phase bit that wraps; the host side uses the same nvme_cq_peek/advance as nvme_hw_reap. */
#include <string.h>
#include "dbg_test.h"
#include "vans_regs.h"
#include "nvme_bench_core.h"

#define CQN 64u

enum lat { LAT_RANDOM, LAT_FAST, LAT_BIMODAL, LAT_NEVER };

struct fctl {
    u64 clock, rng;
    enum lat lat;
    bool live[64];
    struct { bool used; u32 tag; u64 due; } pend[64];
    u32 rot;
    struct nvme_cqe ring[CQN];
    u32 tail, tphase, hhead, hphase, db_head; /* controller side tail, host side head, the CQ doorbell value */
    u32 dup_errors, inval_errors, submits, reaped, max_live, live_n;
    u32 since[64], min_reuse;                 /* submits since the tag was last reaped (reuse distance) */
    bool seen[64];
    bool crashed;
    u32 crash_after;                          /* crash once this many completions were reaped (0: never) */
    u32 ghost_tag, ghost_at;                  /* inject a completion for a tag nothing waits for after this many reaps (0: never) */
    bool ghost_done;
    u32 err_at;                               /* post the completion of this many reaps later with an error status (SC != 0), once (0: never) */
    bool err_done;
};

static u64 rnd(struct fctl *f)
{
    f->rng ^= f->rng << 13;
    f->rng ^= f->rng >> 7;
    f->rng ^= f->rng << 17;
    return f->rng;
}

static void f_init(struct fctl *f, enum lat lat)
{
    memset(f, 0, sizeof(*f));
    f->rng = 0x1234567ull;
    f->lat = lat;
    f->tphase = f->hphase = 1;
    f->min_reuse = ~0u;
}

static void f_submit(void *ctx, u32 slot, u64 lba, u32 pages)
{
    struct fctl *f = ctx;
    u32 tag = slot + VANS_HW_TAG_BASE, i;

    (void)lba;
    (void)pages;
    if (f->live[tag]) { /* "duplicate tag error for tag N" */
        f->dup_errors++;
        f->crashed = true;
        return;
    }
    if (f->seen[tag] && f->since[tag] < f->min_reuse)
        f->min_reuse = f->since[tag];
    for (i = 0; i < 64; i++)
        f->since[i]++;
    f->since[tag] = 0;
    f->live[tag] = true;
    f->live_n++;
    if (f->live_n > f->max_live)
        f->max_live = f->live_n;
    f->submits++;
    for (i = 0; i < 64 && f->pend[i].used; i++)
        ;
    f->pend[i].used = true;
    f->pend[i].tag = tag;
    switch (f->lat) {
    case LAT_FAST:    f->pend[i].due = f->clock; break;
    case LAT_BIMODAL: f->pend[i].due = f->clock + (rnd(f) % 8 == 0 ? 400 + rnd(f) % 400 : rnd(f) % 3); break;
    case LAT_NEVER:   f->pend[i].due = ~0ull; break;
    default:          f->pend[i].due = f->clock + 1 + rnd(f) % 300; break;
    }
}

static void f_post(struct fctl *f, u32 tag)
{
    struct nvme_cqe *c = &f->ring[f->tail];

    memset(c, 0, sizeof(*c));
    c->cid = (u16)tag;
    c->status = (u16)f->tphase; /* status field 0, phase bit */
    if (f->err_at && !f->err_done && f->reaped >= f->err_at) {
        c->status |= 1u << 1; /* status code 1: an error completion, still a completion */
        f->err_done = true;
    }
    f->tail++;
    if (f->tail == CQN) {
        f->tail = 0;
        f->tphase ^= 1;
    }
}

static u32 ring_used(const struct fctl *f)
{
    return (f->tail + CQN - f->db_head) % CQN;
}

static void f_drain(void *ctx)
{
    struct fctl *f = ctx;
    u32 n;

    f->clock++;
    for (n = 0; n < 64; n++) { /* start at a rotating index so due completions leave in no fixed order */
        u32 i = (f->rot + n * 7) % 64;

        if (f->pend[i].used && f->pend[i].due <= f->clock && ring_used(f) < CQN - 1) {
            f_post(f, f->pend[i].tag);
            f->pend[i].used = false;
        }
    }
    f->rot++;
    if (f->ghost_at && !f->ghost_done && f->reaped >= f->ghost_at && ring_used(f) < CQN - 1) {
        f_post(f, f->ghost_tag);
        f->ghost_done = true;
    }
}

static bool f_reap(void *ctx, struct nvme_cqe *c)
{
    struct fctl *f = ctx;

    if (!nvme_cq_peek(f->ring, f->hhead, f->hphase, c))
        return false;
    if (f->live[c->cid]) { /* TCB_INVAL: the tag is free for the next doorbell */
        f->live[c->cid] = false;
        f->live_n--;
        f->seen[c->cid] = true;
    } else {
        f->inval_errors++;
    }
    nvme_cq_advance(&f->hhead, &f->hphase, CQN);
    f->db_head = f->hhead;
    f->reaped++;
    if (f->crash_after && f->reaped >= f->crash_after)
        f->crashed = true;
    return true;
}

static bool f_crashed(void *ctx) { return ((struct fctl *)ctx)->crashed; }
static u64 f_now(void *ctx) { return ((struct fctl *)ctx)->clock; }

static struct bench_hw hw_of(struct fctl *f)
{
    struct bench_hw h = {.ctx = f, .submit = f_submit, .reap = f_reap, .drain = f_drain, .crashed = f_crashed, .now_us = f_now};

    return h;
}

static void sweep(enum lat lat)
{
    static const u32 depths[] = {1, 2, 4, 16, 24, 31, 32};

    for (u32 i = 0; i < sizeof(depths) / sizeof(depths[0]); i++) {
        struct fctl f;
        struct bench_run r;
        struct bench_hw h;

        f_init(&f, lat);
        h = hw_of(&f);
        CHECK(bench_run_reads(&h, &r, depths[i], 10000, 1, false, 1000000, 0x4F42414E53ull, 1000000));
        CHECK_EQ(f.dup_errors, 0);
        CHECK_EQ(f.inval_errors, 0);
        CHECK_EQ(r.done, 10000);
        CHECK_EQ(r.bad, 0);
        CHECK_EQ(f.submits, 10000);
        CHECK_EQ(f.reaped, 10000);
        CHECK(f.max_live <= depths[i]);
        CHECK_EQ(r.live, 0);
        /* a freed tag is not the next one handed out while others are free: the reuse distance is at least the number of free slots */
        if (depths[i] < 32)
            CHECK(f.min_reuse >= 32 - depths[i] - 1);
    }
}

TEST(bench_out_of_order_completions_never_reuse_a_live_tag) { sweep(LAT_RANDOM); }
TEST(bench_completions_faster_than_submissions) { sweep(LAT_FAST); }
TEST(bench_bimodal_latency_and_cq_wrap) { sweep(LAT_BIMODAL); }

TEST(bench_sequential_lbas_and_page_count_reach_the_hardware)
{
    struct fctl f;
    struct bench_run r;
    struct bench_hw h;

    f_init(&f, LAT_FAST);
    h = hw_of(&f);
    CHECK(bench_run_reads(&h, &r, 32, 256, 256, true, 1000000, 1, 1000000));
    CHECK_EQ(r.done, 256);
    CHECK_EQ(f.dup_errors, 0);
}

TEST(bench_a_completion_for_a_tag_nothing_waits_for_is_counted_and_not_freed)
{
    struct fctl f;
    struct bench_run r;
    struct bench_hw h;

    f_init(&f, LAT_RANDOM);
    f.ghost_tag = 20; /* hardware tag 20, slot 18: in flight or not, the controller model has no idea; run at depth 4 so slot 18 is idle */
    f.ghost_at = 500;
    h = hw_of(&f);
    CHECK(bench_run_reads(&h, &r, 4, 2000, 1, false, 1000000, 7, 1000000));
    CHECK_EQ(r.spurious, 1);
    CHECK_EQ(r.bad, 1);
    CHECK_EQ(r.done, 2000);
    CHECK_EQ(f.dup_errors, 0);
}

TEST(bench_stall_gives_up_and_says_where)
{
    struct fctl f;
    struct bench_run r;
    struct bench_hw h;

    f_init(&f, LAT_NEVER);
    h = hw_of(&f);
    CHECK(!bench_run_reads(&h, &r, 8, 100, 1, false, 1000000, 7, 50));
    CHECK_EQ(r.issued, 8);
    CHECK_EQ(r.done, 0);
    CHECK_EQ(r.inflight, 8);
    CHECK_EQ(r.live, 0xFF);
    CHECK_EQ(r.trail_n, 8);
    CHECK_EQ(r.trail[7], 9); /* the last submit: slot 7 = hardware tag 9 */
}

TEST(bench_crash_stops_the_run_and_the_trail_keeps_the_last_events)
{
    struct fctl f;
    struct bench_run r;
    struct bench_hw h;

    f_init(&f, LAT_FAST);
    f.crash_after = 100;
    h = hw_of(&f);
    CHECK(!bench_run_reads(&h, &r, 32, 10000, 1, false, 1000000, 7, 1000000));
    CHECK(r.done >= 100 && r.done < 10000);
    CHECK(r.trail_n > BENCH_TRAIL);
    for (u32 i = 0; i < BENCH_TRAIL; i++) /* every kept event is a submit (tag 2..33) or a reaped tag (0x80 | tag) */
        CHECK((r.trail[i] & 0x3F) >= 2 && (r.trail[i] & 0x3F) <= 33);
}

TEST(bench_the_duplicate_tag_model_is_live)
{
    /* the model itself: a doorbell for a live tag is an error (guards the tests above against a model that never fires) */
    struct fctl f;

    f_init(&f, LAT_NEVER);
    f_submit(&f, 29, 0, 1);
    CHECK_EQ(f.dup_errors, 0);
    f_submit(&f, 29, 0, 1); /* hardware tag 31 again */
    CHECK_EQ(f.dup_errors, 1);
    CHECK(f.crashed);
}

TEST(bench_a_clean_run_passes_the_verdict)
{
    struct fctl f;
    struct bench_run r;
    struct bench_hw h;
    struct bench_verdict v = {0};

    f_init(&f, LAT_RANDOM);
    h = hw_of(&f);
    CHECK(bench_run_reads(&h, &r, 32, 2000, 1, false, 1000000, 7, 1000000));
    bench_verdict_add(&v, &r);
    CHECK_EQ(v.runs, 1);
    CHECK(bench_verdict_pass(&v, 0, true));
}

TEST(bench_error_status_completions_finish_the_run_but_fail_the_verdict)
{
    /* every READ can complete with an error status and the run still ends fast with all ios done: the qd line alone proves nothing (review I2) */
    struct fctl f;
    struct bench_run r;
    struct bench_hw h;
    struct bench_verdict v = {0};

    f_init(&f, LAT_FAST);
    f.err_at = 10;
    h = hw_of(&f);
    CHECK(bench_run_reads(&h, &r, 32, 2000, 1, false, 1000000, 7, 1000000));
    CHECK_EQ(r.done, 2000);
    CHECK_EQ(r.bad, 1);
    bench_verdict_add(&v, &r);
    CHECK(!bench_verdict_pass(&v, 0, true));
}

TEST(bench_inval_failures_spurious_completions_and_a_failed_sart_probe_each_fail_the_verdict)
{
    struct bench_run clean = {0}, ghost = {0};
    struct bench_verdict v = {0}, g = {0}, none = {0};

    bench_verdict_add(&v, &clean);
    CHECK(bench_verdict_pass(&v, 0, true));
    CHECK(!bench_verdict_pass(&v, 1, true)); /* TCB_STAT != 0 after an INVAL in a run that otherwise passed */
    CHECK(!bench_verdict_pass(&v, 0, false)); /* sart el2-buf / guest-ram not both ok */
    ghost.spurious = ghost.bad = 1;
    bench_verdict_add(&g, &ghost);
    CHECK(!bench_verdict_pass(&g, 0, true));
    CHECK(!bench_verdict_pass(&none, 0, true)); /* no run reached the verdict: not a pass */
}
