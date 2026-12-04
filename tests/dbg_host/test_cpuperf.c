// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* test_cpuperf.c: launch and runtime policy, vCPU0 dead-man. Fake PSC words, fake
 * clock, no hardware. The fake PSC starts at [4:0] = 6, 2, 2 (cluster 0 at idx 4, clusters 1 and 2
 * at idx 0), the boot state of design D§5.4.3. */
#include "dbg_test.h"
#include "cpuperf_policy.h"
#include "cpuperf_psc.h"
#include "soc/t6050/cpuperf_t6050.h"
#include "fake_psc.h"
#include <string.h>

#define PA0 0x210e20020ULL
#define PA1 0x211e20020ULL
#define PA2 0x212e20020ULL

struct fclk {
    u64 t;
    u64 step;
    u32 calls;
};

static u64 fclk_now(void *ctx)
{
    struct fclk *c = ctx;
    u64 t = c->t;
    c->t += c->step;
    c->calls++;
    return t;
}

static void fake_boot(struct fake_psc *f)
{
    fake_psc_init(f);
    fake_psc_word_at(f, PA1)->val = 2;
    fake_psc_word_at(f, PA2)->val = 2;
}

static void guard_mode(struct guard_state *g, enum guard_mode m, u8 c0, u8 c1, u8 c2)
{
    memset(g, 0, sizeof(*g));
    g->mode = m;
    g->cap[0] = c0;
    g->cap[1] = c1;
    g->cap[2] = c2;
    g->cap[3] = GUARD_CAP_NONE;
}

static void g_normal(struct guard_state *g) { guard_mode(g, GUARD_NORMAL, 4, 4, 4); }
static void g_passive(struct guard_state *g) { guard_mode(g, GUARD_CTRL, 2, 2, 2); }
static void g_hard(struct guard_state *g) { guard_mode(g, GUARD_EMERG, 0, 0, 0); }

/* A policy that passes every launch condition of step `step`. */
static void pol_ready(struct cpuperf_policy *p, const struct psc_io *io, u8 step)
{
    cpuperf_policy_init(p, cpuperf_t6050, CPUPERF_NCLUSTERS, io);
    p->write_build = true;
    p->convention_ok = true;
    p->svc_present = true;
    p->p_raise_allowed = true;
    p->launch_step = step;
}

static u8 low5(u64 v) { return (u8)(v & 0x1f); }

static void steps(struct fake_psc *f, struct cpuperf_policy *p, const struct guard_state *g, int n);

/* L1 applied on the boot fake: cluster 1 raised to idx 4. */
static void launched_l1(struct fake_psc *f, struct cpuperf_policy *p, struct fclk *clk)
{
    struct guard_state g;
    fake_boot(f);
    pol_ready(p, fake_psc_io(f), 1);
    g_normal(&g);
    memset(clk, 0, sizeof(*clk));
    clk->step = 1;
    CHECK_EQ(cpuperf_launch_apply(p, &g, fclk_now, clk), CPF_OK);
    CHECK_EQ(cpuperf_raised_mask(p), 0x2);
}

TEST(why_strings)
{
    CHECK_STR(cpuperf_why_str(CPF_OK), "ok");
    CHECK_STR(cpuperf_why_str(CPF_NO_WRITE_BUILD), "no-write-build");
    CHECK_STR(cpuperf_why_str(CPF_CONVENTION), "convention");
    CHECK_STR(cpuperf_why_str(CPF_NOT_ARMED), "not-armed");
    CHECK_STR(cpuperf_why_str(CPF_NO_SVC), "no-service-core");
    CHECK_STR(cpuperf_why_str(CPF_MCC_CTRL), "mcc_ctrl");
    CHECK_STR(cpuperf_why_str(CPF_STEP0), "launch-0");
    CHECK_STR(cpuperf_why_str((enum cpuperf_why)99), "?");
}

/* Each refusal in order: every earlier condition passes, this one fails; no write. */
TEST(launch_refusals)
{
    struct {
        u8 step;
        bool wb, conv;
        enum guard_mode gm;
        bool svc, praise;
        enum cpuperf_why why;
        bool owned;
    } cs[] = {
        {0, false, false, GUARD_DISARMED, false, false, CPF_STEP0, false},
        {3, true, true, GUARD_NORMAL, true, true, CPF_STEP0, true},
        {1, false, false, GUARD_DISARMED, false, false, CPF_NO_WRITE_BUILD, false},
        {1, true, false, GUARD_DISARMED, false, false, CPF_CONVENTION, false},
        {1, true, true, GUARD_DISARMED, false, false, CPF_NOT_ARMED, false},
        {1, true, true, GUARD_CTRL, false, false, CPF_NOT_ARMED, true},
        {1, true, true, GUARD_EMERG, false, false, CPF_NOT_ARMED, true},
        {1, true, true, GUARD_NORMAL, false, false, CPF_NO_SVC, true},
        {2, true, true, GUARD_NORMAL, true, false, CPF_MCC_CTRL, true},
    };
    for (u32 i = 0; i < sizeof(cs) / sizeof(cs[0]); i++) {
        struct fake_psc f;
        struct cpuperf_policy p;
        struct guard_state g;
        struct fclk clk = {0, 1, 0};
        fake_boot(&f);
        cpuperf_policy_init(&p, cpuperf_t6050, CPUPERF_NCLUSTERS, fake_psc_io(&f));
        p.launch_step = cs[i].step;
        p.write_build = cs[i].wb;
        p.convention_ok = cs[i].conv;
        p.svc_present = cs[i].svc;
        p.p_raise_allowed = cs[i].praise;
        guard_mode(&g, cs[i].gm, 4, 4, 4);
        u8 t[4] = {9, 9, 9, 9};
        CHECK_EQ(cpuperf_launch_plan(&p, cs[i].gm, t), cs[i].why);
        CHECK_EQ(cpuperf_launch_apply(&p, &g, fclk_now, &clk), cs[i].why);
        CHECK_EQ(f.nw, 0);
        CHECK_EQ(p.owned, cs[i].owned);
        CHECK_EQ(cpuperf_raised_mask(&p), 0);
        /* the boot indices were read; a refused plan keeps every cluster where it is */
        CHECK_EQ(p.st[0].boot_idx, 4);
        CHECK_EQ(p.st[1].boot_idx, 0);
        CHECK_EQ(p.st[2].boot_idx, 0);
        for (int c = 0; c < 3; c++)
            CHECK_EQ(p.st[c].target, p.st[c].boot_idx);
    }
}

TEST(launch_plan_targets)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct guard_state g;
    struct fclk clk = {0, 1, 0};
    u8 t[4];
    fake_boot(&f);
    pol_ready(&p, fake_psc_io(&f), 1);
    p.write_build = false; /* apply only reads the boot indices */
    g_normal(&g);
    cpuperf_launch_apply(&p, &g, fclk_now, &clk);
    p.write_build = true;
    CHECK_EQ(cpuperf_launch_plan(&p, GUARD_NORMAL, t), CPF_OK);
    CHECK_EQ(t[0], 4);
    CHECK_EQ(t[1], 4);
    CHECK_EQ(t[2], 0); /* L1: the P cluster keeps its boot index */
    p.launch_step = 2;
    CHECK_EQ(cpuperf_launch_plan(&p, GUARD_NORMAL, t), CPF_OK);
    CHECK_EQ(t[0], 4);
    CHECK_EQ(t[1], 4);
    CHECK_EQ(t[2], 4);
    CHECK_EQ(f.nw, 0);
}

TEST(launch_l1_cluster1_only)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct fclk clk;
    launched_l1(&f, &p, &clk);
    CHECK_EQ(f.nw, 1);
    CHECK_EQ(f.wlog[0].pa, PA1);
    CHECK_EQ(low5(f.wlog[0].v), 6);
    CHECK_EQ(f.wlog[0].v, 0x2000006ULL); /* (2 & ~0x1f) | 6 | BIT25 */
    /* cluster 0: read, NOOP, no write */
    CHECK_EQ(fake_psc_writes_of(&f, PA0), 0);
    CHECK_EQ(p.st[0].at_idx, 4);
    CHECK_EQ(p.st[0].raised, 0);
    /* cluster 2: only the boot read */
    CHECK_EQ(fake_psc_writes_of(&f, PA2), 0);
    CHECK_EQ(fake_psc_reads_of(&f, PA2), 1);
    CHECK_EQ(p.st[2].target, 0);
    CHECK_EQ(p.st[1].raised, 1);
    CHECK_EQ(p.st[1].cur_idx, 4);
    CHECK_EQ(p.st[1].writes, 1);
    CHECK(p.owned);
    /* order: the three boot reads come before cluster 1's begin */
    CHECK_EQ(f.rlog[0], PA0);
    CHECK_EQ(f.rlog[1], PA1);
    CHECK_EQ(f.rlog[2], PA2);
    CHECK_EQ(f.rlog[3], PA1);
}

TEST(launch_l2_order)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct guard_state g;
    struct fclk clk = {0, 1, 0};
    fake_boot(&f);
    pol_ready(&p, fake_psc_io(&f), 2);
    g_normal(&g);
    CHECK_EQ(cpuperf_launch_apply(&p, &g, fclk_now, &clk), CPF_OK);
    CHECK_EQ(f.nw, 2);
    CHECK_EQ(f.wlog[0].pa, PA1);
    CHECK_EQ(low5(f.wlog[0].v), 6);
    CHECK_EQ(f.wlog[1].pa, PA2);
    CHECK_EQ(low5(f.wlog[1].v), 6);
    CHECK_EQ(cpuperf_raised_mask(&p), 0x6);
    /* cluster 0 was visited between them (NOOP) */
    u32 i1 = 0, i0 = 0, i2 = 0;
    for (u32 i = 3; i < f.nr; i++) {
        if (f.rlog[i] == PA1 && !i1)
            i1 = i;
        if (f.rlog[i] == PA0 && !i0)
            i0 = i;
        if (f.rlog[i] == PA2 && !i2)
            i2 = i;
    }
    CHECK(i1 && i0 && i2);
    CHECK(i1 < i0 && i0 < i2);
}

TEST(launch_l2_mcc_ctrl_refused)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct guard_state g;
    struct fclk clk = {0, 1, 0};
    fake_boot(&f);
    pol_ready(&p, fake_psc_io(&f), 2);
    p.p_raise_allowed = false;
    g_normal(&g);
    CHECK_EQ(cpuperf_launch_apply(&p, &g, fclk_now, &clk), CPF_MCC_CTRL);
    CHECK_EQ(f.nw, 0);
    CHECK(p.owned); /* lowering is never refused for this reason */
}

TEST(policy_busy_timeout_faults_cluster)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct guard_state g;
    struct fclk clk = {1000, 7, 0};
    fake_boot(&f);
    fake_psc_word_at(&f, PA1)->busy_reads = 1000;
    pol_ready(&p, fake_psc_io(&f), 1);
    g_normal(&g);
    CHECK_EQ(cpuperf_launch_apply(&p, &g, fclk_now, &clk), CPF_OK);
    CHECK_EQ(p.st[1].fault, 1);
    CHECK_EQ(p.st[1].faults, 1);
    CHECK_EQ(p.st[1].raised, 0);
    CHECK_EQ(p.st[1].cur_idx, 0); /* an unconfirmed raise is not held */
    CHECK_EQ(cpuperf_raised_mask(&p), 0);
    /* the spin gave up once 400 us of fake time had passed, not earlier, not much later */
    u64 spent = clk.t - 1000;
    CHECK(spent >= 400);
    CHECK(spent <= 400 + 3 * 7);
    CHECK(fake_psc_word_at(&f, PA1)->busy_left > 900);
    /* cluster 0 was still handled after the fault (NOOP) */
    CHECK_EQ(p.st[0].at_idx, 4);
    CHECK_EQ(p.st[0].fault, 0);
    /* the unconfirmed write lands late: the runtime holds cur_idx (0), not the planned target (4),
     * so the faulted cluster gets the drop back to its boot index */
    fake_psc_word_at(&f, PA1)->busy_left = 0;
    CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 6);
    steps(&f, &p, &g, 9);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 2);
    CHECK_EQ(fake_psc_writes_of(&f, PA1), 2);
}

TEST(launch_mismatch_faults_cluster)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct guard_state g;
    struct fclk clk = {0, 1, 0};
    fake_boot(&f);
    fake_psc_word_at(&f, PA1)->mismatch = true;
    pol_ready(&p, fake_psc_io(&f), 1);
    g_normal(&g);
    CHECK_EQ(cpuperf_launch_apply(&p, &g, fclk_now, &clk), CPF_OK);
    CHECK_EQ(p.st[1].fault, 1);
    CHECK_EQ(cpuperf_raised_mask(&p), 0);
}

TEST(launch_bad_boot_word_faults_without_write)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct guard_state g;
    struct fclk clk = {0, 1, 0};
    fake_boot(&f);
    fake_psc_word_at(&f, PA1)->forced_low5 = 17; /* outside [2, 16] */
    pol_ready(&p, fake_psc_io(&f), 1);
    g_normal(&g);
    CHECK_EQ(cpuperf_launch_apply(&p, &g, fclk_now, &clk), CPF_OK);
    CHECK_EQ(f.nw, 0);
    CHECK_EQ(p.st[1].fault, 1);
    CHECK_EQ(p.st[1].boot_idx, CPUPERF_IDX_UNKNOWN);
    CHECK_EQ(fake_psc_reads_of(&f, PA1), 1);
}

/* Runs runtime steps and checks that each makes at most one PSC access. */
static void steps(struct fake_psc *f, struct cpuperf_policy *p, const struct guard_state *g, int n)
{
    for (int i = 0; i < n; i++) {
        u32 r = f->nr, w = f->nw;
        cpuperf_runtime_step(p, g);
        CHECK(f->nr - r <= 1);
        CHECK(f->nw - w <= 1);
    }
}

TEST(runtime_passive_caps_all)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct fclk clk;
    struct guard_state g;
    launched_l1(&f, &p, &clk);
    g_passive(&g);
    u32 w0 = f.nw;
    for (int i = 0; i < 12; i++) {
        u32 r = f.nr, w = f.nw;
        cpuperf_runtime_step(&p, &g);
        CHECK_EQ(f.nr - r, 1); /* exactly one begin or check */
        CHECK(f.nw - w <= 1);
    }
    CHECK_EQ(low5(fake_psc_word_at(&f, PA0)->val), 4);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 4);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA2)->val), 2);
    CHECK_EQ(f.nw - w0, 2);
    CHECK_EQ(fake_psc_writes_of(&f, PA2), 0);
    CHECK_EQ(p.st[0].at_idx, 2);
    CHECK_EQ(p.st[1].at_idx, 2);
    CHECK_EQ(p.st[0].fault + p.st[1].fault + p.st[2].fault, 0);
    /* back to NORMAL: both E clusters return to idx 4 (cur_idx 4 for cluster 0, target 4 for 1) */
    g_normal(&g);
    steps(&f, &p, &g, 12);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA0)->val), 6);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 6);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA2)->val), 2);
    CHECK_EQ(p.st[0].reassert + p.st[1].reassert, 0);
}

TEST(runtime_hard_drops_all_including_cluster0)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct fclk clk;
    struct guard_state g;
    launched_l1(&f, &p, &clk);
    g_hard(&g);
    steps(&f, &p, &g, 12);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA0)->val), 2);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 2);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA2)->val), 2);
    CHECK_EQ(fake_psc_writes_of(&f, PA0), 1);
    CHECK_EQ(fake_psc_writes_of(&f, PA1), 2); /* launch raise, then the drop */
    CHECK_EQ(fake_psc_writes_of(&f, PA2), 0);
    /* a NULL guard counts as HARD */
    launched_l1(&f, &p, &clk);
    steps(&f, &p, NULL, 12);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA0)->val), 2);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 2);
}

TEST(runtime_reassert_after_external_change)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct fclk clk;
    struct guard_state g;
    launched_l1(&f, &p, &clk);
    g_normal(&g);
    steps(&f, &p, &g, 6); /* every cluster confirmed where it is: no write */
    CHECK_EQ(f.nw, 1);
    struct fake_psc_word *w1 = fake_psc_word_at(&f, PA1);
    w1->val = (w1->val & ~0x1fULL) | 2; /* something else moved cluster 1 to idx 0 */
    steps(&f, &p, &g, 6);
    CHECK_EQ(f.nw, 2);
    CHECK_EQ(f.wlog[1].pa, PA1);
    CHECK_EQ(low5(f.wlog[1].v), 6);
    CHECK_EQ(p.st[1].reassert, 1);
    CHECK_EQ(p.st[0].reassert, 0);
    CHECK_EQ(p.st[1].fault, 0);
    CHECK_EQ(low5(w1->val), 6);
}

TEST(runtime_pending_three_polls_faults)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct fclk clk;
    struct guard_state g;
    launched_l1(&f, &p, &clk);
    fake_psc_word_at(&f, PA0)->busy_reads = 3;
    g_passive(&g);
    cpuperf_runtime_step(&p, &g); /* cluster 0 begin(2) */
    CHECK_EQ(p.st[0].pending, 1);
    cpuperf_runtime_step(&p, &g); /* PENDING 1 */
    cpuperf_runtime_step(&p, &g); /* PENDING 2 */
    CHECK_EQ(p.st[0].fault, 0);
    CHECK_EQ(p.st[0].pending, 1);
    cpuperf_runtime_step(&p, &g); /* PENDING 3: fault */
    CHECK_EQ(p.st[0].fault, 1);
    CHECK_EQ(p.st[0].pending, 0);
    CHECK_EQ(p.st[0].faults, 1);
    /* two PENDINGs then DONE is fine */
    launched_l1(&f, &p, &clk);
    fake_psc_word_at(&f, PA0)->busy_reads = 2;
    cpuperf_runtime_step(&p, &g);
    cpuperf_runtime_step(&p, &g);
    cpuperf_runtime_step(&p, &g);
    cpuperf_runtime_step(&p, &g); /* DONE */
    CHECK_EQ(p.st[0].fault, 0);
    CHECK_EQ(p.st[0].pending, 0);
    CHECK_EQ(p.st[0].at_idx, 2);
}

TEST(policy_fault_allows_only_drop)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct fclk clk;
    struct guard_state g;
    launched_l1(&f, &p, &clk);
    /* fault cluster 0 at runtime: its PASSIVE write does not take */
    fake_psc_word_at(&f, PA0)->mismatch = true;
    g_passive(&g);
    cpuperf_runtime_step(&p, &g); /* begin(2) */
    cpuperf_runtime_step(&p, &g); /* MISMATCH */
    CHECK_EQ(p.st[0].fault, 1);
    fake_psc_word_at(&f, PA0)->mismatch = false;
    fake_psc_word_at(&f, PA0)->val = 0x2; /* now at idx 0, below its cur_idx 4 */
    /* NORMAL: desired 4 != 0, the faulted cluster is never written nor read */
    g_normal(&g);
    u32 w = fake_psc_writes_of(&f, PA0), r = fake_psc_reads_of(&f, PA0);
    steps(&f, &p, &g, 9);
    CHECK_EQ(fake_psc_writes_of(&f, PA0), w);
    CHECK_EQ(fake_psc_reads_of(&f, PA0), r);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA0)->val), 2);
    /* HARD: the drop to idx 0 is written */
    fake_psc_word_at(&f, PA0)->val = 0x6;
    g_hard(&g);
    steps(&f, &p, &g, 9);
    CHECK_EQ(fake_psc_writes_of(&f, PA0), w + 1);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA0)->val), 2);
}

/* A dry store: rd64 from the fake, wr64 = psc_dry_wr64 (refuses and counts). */
struct dry_io {
    struct fake_psc *f;
    struct psc_dry dry;
};
static const struct psc_io *g_fake_io;
static u64 dry_rd64(void *ctx, u64 pa)
{
    struct dry_io *d = ctx;
    return g_fake_io->rd64(d->f, pa);
}
static int dry_wr64(void *ctx, u64 pa, u64 v)
{
    struct dry_io *d = ctx;
    return psc_dry_wr64(&d->dry, pa, v);
}

TEST(runtime_dry_counts_would_write)
{
    struct fake_psc f;
    struct dry_io d;
    struct cpuperf_policy p;
    struct guard_state g;
    struct fclk clk = {0, 1, 0};
    fake_boot(&f);
    memset(&d, 0, sizeof(d));
    d.f = &f;
    g_fake_io = fake_psc_io(&f);
    struct psc_io io = {dry_rd64, dry_wr64, &d};
    pol_ready(&p, &io, 1);
    p.write_build = false;
    g_normal(&g);
    CHECK_EQ(cpuperf_launch_apply(&p, &g, fclk_now, &clk), CPF_NO_WRITE_BUILD);
    CHECK(p.owned);
    g_passive(&g);
    steps(&f, &p, &g, 6);
    CHECK_EQ(f.nw, 0);
    CHECK(p.st[0].would_write > 0);
    CHECK_EQ(p.st[0].fault, 0);
    CHECK_EQ(p.st[1].would_write, 0); /* cluster 1 is at idx 0, below the cap */
    CHECK_EQ(d.dry.would_write, p.st[0].would_write);
    CHECK_EQ(d.dry.last_pa, PA0);
    CHECK_EQ(low5(d.dry.last_val), 4);
}

TEST(deadman_fires_after_5001ms)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct fclk clk;
    launched_l1(&f, &p, &clk);
    u32 w = f.nw;
    CHECK(cpuperf_deadman(&p, 105001, 100000));
    CHECK(p.deadman);
    CHECK_EQ(f.nw, w + 1);
    CHECK_EQ(f.wlog[w].pa, PA1);
    CHECK_EQ(low5(f.wlog[w].v), 2);
    CHECK_EQ(fake_psc_writes_of(&f, PA0), 0);
    CHECK_EQ(fake_psc_writes_of(&f, PA2), 0);
    /* the next tick finds it at idx 0: NOOP, no further write */
    CHECK(cpuperf_deadman(&p, 105011, 100000));
    CHECK_EQ(f.nw, w + 1);
}

TEST(deadman_busy_retried_next_tick)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct fclk clk;
    launched_l1(&f, &p, &clk);
    u32 w = f.nw;
    fake_psc_word_at(&f, PA1)->val |= PSC_BUSY;
    u32 r = f.nr;
    CHECK(cpuperf_deadman(&p, 200000, 0));
    CHECK_EQ(f.nw, w);
    CHECK_EQ(f.nr - r, 1); /* no spin */
    fake_psc_word_at(&f, PA1)->val &= ~PSC_BUSY;
    CHECK(cpuperf_deadman(&p, 200010, 0));
    CHECK_EQ(f.nw, w + 1);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 2);
}

TEST(deadman_not_at_5000ms)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct fclk clk;
    launched_l1(&f, &p, &clk);
    u32 r = f.nr, w = f.nw;
    CHECK(!cpuperf_deadman(&p, 105000, 100000));
    CHECK(!cpuperf_deadman(&p, 100000, 100000));
    CHECK(!p.deadman);
    CHECK_EQ(f.nr, r);
    CHECK_EQ(f.nw, w);
}

TEST(deadman_future_heartbeat_is_fresh)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct fclk clk;
    launched_l1(&f, &p, &clk);
    u32 r = f.nr, w = f.nw;
    CHECK(!cpuperf_deadman(&p, 100000, 100001));
    CHECK(!cpuperf_deadman(&p, 0, 0xffffffffffffffffULL));
    CHECK(!p.deadman);
    CHECK_EQ(f.nr, r);
    CHECK_EQ(f.nw, w);
}

TEST(deadman_idle_when_nothing_raised)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct guard_state g;
    struct fclk clk = {0, 1, 0};
    fake_boot(&f);
    pol_ready(&p, fake_psc_io(&f), 1);
    p.svc_present = false; /* plan refused: nothing raised, guard owns for lowering only */
    g_normal(&g);
    CHECK_EQ(cpuperf_launch_apply(&p, &g, fclk_now, &clk), CPF_NO_SVC);
    CHECK_EQ(cpuperf_raised_mask(&p), 0);
    u32 r = f.nr, w = f.nw;
    CHECK(!cpuperf_deadman(&p, 1000000, 0));
    CHECK(!p.deadman);
    CHECK_EQ(f.nr, r);
    CHECK_EQ(f.nw, w);
}

TEST(runtime_unowned_does_nothing)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct guard_state g;
    fake_boot(&f);
    pol_ready(&p, fake_psc_io(&f), 1);
    g_hard(&g);
    /* never launched */
    for (int i = 0; i < 6; i++)
        cpuperf_runtime_step(&p, &g);
    CHECK_EQ(f.nr, 0);
    CHECK_EQ(f.nw, 0);
    /* launched with a disarmed guard: still not owned */
    struct fclk clk = {0, 1, 0};
    guard_mode(&g, GUARD_DISARMED, GUARD_CAP_NONE, GUARD_CAP_NONE, GUARD_CAP_NONE);
    CHECK_EQ(cpuperf_launch_apply(&p, &g, fclk_now, &clk), CPF_NOT_ARMED);
    CHECK(!p.owned);
    u32 r = f.nr;
    g_hard(&g);
    for (int i = 0; i < 6; i++)
        cpuperf_runtime_step(&p, &g);
    CHECK_EQ(f.nr, r);
    CHECK_EQ(f.nw, 0);
}

TEST(runtime_owns_on_arm_when_enabled)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct guard_state g;
    struct fclk clk = {0, 1, 0};
    fake_boot(&f);
    pol_ready(&p, fake_psc_io(&f), 1);
    p.own_on_arm = true;
    guard_mode(&g, GUARD_DISARMED, GUARD_CAP_NONE, GUARD_CAP_NONE, GUARD_CAP_NONE);
    CHECK_EQ(cpuperf_launch_apply(&p, &g, fclk_now, &clk), CPF_NOT_ARMED);
    CHECK(!p.owned);
    /* still DISARMED: nothing is owned, nothing is read */
    for (int i = 0; i < 6; i++)
        cpuperf_runtime_step(&p, &g);
    CHECK(!p.owned);
    CHECK_EQ(f.nw, 0);
    /* armed NORMAL at idle: ownership is taken, cluster 0 is at idx 4 = its cap, nothing is written */
    g_normal(&g);
    steps(&f, &p, &g, 12);
    CHECK(p.owned);
    CHECK_EQ(f.nw, 0);
    /* PASSIVE: cluster 0 (idx 4) is lowered to the passive cap 2, the clusters at idx 0 stay */
    g_passive(&g);
    steps(&f, &p, &g, 12);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA0)->val), 4);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 2);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA2)->val), 2);
    CHECK_EQ(f.nw, 1);
    /* HARD: every cluster to idx 0 */
    g_hard(&g);
    steps(&f, &p, &g, 12);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA0)->val), 2);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 2);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA2)->val), 2);
    CHECK_EQ(p.st[0].fault + p.st[1].fault + p.st[2].fault, 0);
}

TEST(policy_init_bad_args_inert)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct guard_state g;
    struct fclk clk = {0, 1, 0};
    fake_boot(&f);
    cpuperf_policy_init(&p, cpuperf_t6050, 5, fake_psc_io(&f));
    CHECK_EQ(p.ncl, 0);
    cpuperf_policy_init(&p, NULL, 3, fake_psc_io(&f));
    CHECK_EQ(p.ncl, 0);
    p.write_build = p.convention_ok = p.svc_present = true;
    p.launch_step = 1;
    g_hard(&g);
    cpuperf_launch_apply(&p, &g, fclk_now, &clk);
    cpuperf_runtime_step(&p, &g);
    CHECK(!cpuperf_deadman(&p, 1000000, 0));
    CHECK_EQ(f.nr, 0);
    CHECK_EQ(f.nw, 0);
}

TEST(deadman_covers_unconfirmed_raise)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct guard_state g;
    struct fclk clk = {0, 1, 0};
    fake_boot(&f);
    fake_psc_word_at(&f, PA1)->busy_reads = 1000;
    pol_ready(&p, fake_psc_io(&f), 1);
    g_normal(&g);
    CHECK_EQ(cpuperf_launch_apply(&p, &g, fclk_now, &clk), CPF_OK);
    CHECK_EQ(p.st[1].fault, 1);
    CHECK_EQ(p.st[1].raised, 0);
    CHECK_EQ(p.st[1].raise_issued, 1);
    fake_psc_word_at(&f, PA1)->busy_left = 0; /* the write lands late */
    u32 w = f.nw;
    CHECK(cpuperf_deadman(&p, 60000, 0));
    CHECK(p.deadman);
    CHECK_EQ(f.nw, w + 1);
    CHECK_EQ(f.wlog[w].pa, PA1);
    CHECK_EQ(low5(f.wlog[w].v), 2);
}

TEST(runtime_after_deadman_keeps_drop)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct guard_state g;
    struct fclk clk;
    launched_l1(&f, &p, &clk);
    CHECK(cpuperf_deadman(&p, 106000, 100000));
    CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 2);
    u32 w = f.nw;
    g_normal(&g);
    steps(&f, &p, &g, 9);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 2);
    for (u32 k = w; k < f.nw; k++) {
        if (f.wlog[k].pa == PA1)
            CHECK_EQ(low5(f.wlog[k].v), 2);
        if (f.wlog[k].pa == PA0)
            CHECK_EQ(low5(f.wlog[k].v), 6);
    }
    CHECK_EQ(p.st[1].reassert, 0);
}

/* ---- final-review S-8: vCPU0's dead-man and the service core's runtime step on the same policy ----
 * A PSC io in front of the fake that runs the other core's code once, at one chosen access to one word: after the
 * word was read, just before a store reaches the word, or just after it. The read value or the store value of the
 * interrupted call is the one it had before the other core ran, as on hardware. */
enum race_at { RACE_OFF, RACE_AFTER_READ, RACE_BEFORE_STORE, RACE_AFTER_STORE };

struct race_io {
    struct fake_psc *f;
    const struct psc_io *in; /* the fake's io */
    struct psc_io io;        /* what the policy uses */
    enum race_at at;
    u64 pa;
    void (*other)(struct race_io *r);
    struct cpuperf_policy *p;
    const struct guard_state *g;
    u32 fired;
    u32 w_mark; /* f->nw when the other core started */
};

static void race_fire(struct race_io *r)
{
    r->at = RACE_OFF; /* once: the other core's own accesses do not trigger again */
    r->fired++;
    r->w_mark = r->f->nw;
    r->other(r);
}

static u64 race_rd64(void *ctx, u64 pa)
{
    struct race_io *r = ctx;
    u64 v = r->in->rd64(r->in->ctx, pa);
    if (r->at == RACE_AFTER_READ && pa == r->pa)
        race_fire(r);
    return v;
}

static int race_wr64(void *ctx, u64 pa, u64 v)
{
    struct race_io *r = ctx;
    if (r->at == RACE_BEFORE_STORE && pa == r->pa)
        race_fire(r);
    int rc = r->in->wr64(r->in->ctx, pa, v);
    if (r->at == RACE_AFTER_STORE && pa == r->pa)
        race_fire(r);
    return rc;
}

/* vCPU0: a tick with a heartbeat far older than CPUPERF_DEADMAN_MS. */
static void other_deadman(struct race_io *r)
{
    CHECK(cpuperf_deadman(r->p, 200000, 0));
}

/* The service core: one runtime step. */
static void other_runtime(struct race_io *r)
{
    cpuperf_runtime_step(r->p, r->g);
}

/* L1 launched through the race io (cluster 1 raised to idx 4), then a PASSIVE episode that leaves clusters 0 and 1 at
 * idx 2 (PSC 4), then the guard back in NORMAL: the next visit of cluster 1 writes idx 4 again. rr points at cluster 1. */
static void race_rig(struct race_io *r, struct fake_psc *f, struct cpuperf_policy *p, struct guard_state *g)
{
    struct fclk clk = {0, 1, 0};
    memset(r, 0, sizeof(*r));
    fake_boot(f);
    r->f = f;
    r->in = fake_psc_io(f);
    r->io.rd64 = race_rd64;
    r->io.wr64 = race_wr64;
    r->io.ctx = r;
    r->p = p;
    r->g = g;
    pol_ready(p, &r->io, 1);
    g_normal(g);
    CHECK_EQ(cpuperf_launch_apply(p, g, fclk_now, &clk), CPF_OK);
    CHECK_EQ(cpuperf_deadman_mask(p), 0x2);
    g_passive(g);
    steps(f, p, g, 12);
    CHECK_EQ(low5(fake_psc_word_at(f, PA1)->val), 4);
    CHECK_EQ(p->st[1].pending, 0);
    g_normal(g);
    p->rr = 1;
}

/* No store of an index other than 0 reached PA1 from write k on. */
static u32 pa1_raises_from(const struct fake_psc *f, u32 k)
{
    u32 n = 0;
    for (; k < f->nw && k < FAKE_PSC_WLOG_MAX; k++)
        n += f->wlog[k].pa == PA1 && low5(f->wlog[k].v) != 2;
    return n;
}

/* The dead-man fires after the service core read cluster 1's word for its NORMAL re-raise and before its store: the
 * service core re-checks the latch before the store and withholds it (no fault, no count); its next visit confirms 0. */
TEST(race_deadman_between_runtime_read_and_store)
{
    struct race_io r;
    struct fake_psc f;
    struct cpuperf_policy p;
    struct guard_state g;
    race_rig(&r, &f, &p, &g);
    u32 writes1 = p.st[1].writes;
    r.at = RACE_AFTER_READ;
    r.pa = PA1;
    r.other = other_deadman;
    cpuperf_runtime_step(&p, &g);
    CHECK_EQ(r.fired, 1);
    CHECK(p.deadman);
    CHECK_EQ(pa1_raises_from(&f, r.w_mark), 0);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 2);
    CHECK_EQ(p.st[1].fault, 0);
    CHECK_EQ(p.st[1].faults, 0);
    CHECK_EQ(p.st[1].writes, writes1);
    CHECK_EQ(p.st[1].pending, 0);
    u32 rd1 = fake_psc_reads_of(&f, PA1);
    cpuperf_runtime_step(&p, &g); /* the withheld cluster is visited next: begin(0) finds the drop, NOOP */
    CHECK_EQ(fake_psc_reads_of(&f, PA1), rd1 + 1);
    CHECK_EQ(p.st[1].at_idx, 0);
    steps(&f, &p, &g, 9);
    CHECK_EQ(pa1_raises_from(&f, r.w_mark), 0);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 2);
    CHECK_EQ(p.st[1].at_idx, 0);
    CHECK_EQ(p.st[1].fault, 0);
}

/* The service core resumes inside the dead-man's drop (after vCPU0 read cluster 1's word, before its store): the latch
 * is visible before the dead-man's first PSC access, so the service core drops too and never writes idx 4. */
TEST(race_runtime_inside_deadman_drop)
{
    struct race_io r;
    struct fake_psc f;
    struct cpuperf_policy p;
    struct guard_state g;
    race_rig(&r, &f, &p, &g);
    r.at = RACE_AFTER_READ;
    r.pa = PA1;
    r.other = other_runtime;
    u32 w = f.nw;
    CHECK(cpuperf_deadman(&p, 200000, 0));
    CHECK_EQ(r.fired, 1);
    CHECK_EQ(pa1_raises_from(&f, w), 0);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 2);
    steps(&f, &p, &g, 9);
    CHECK_EQ(pa1_raises_from(&f, w), 0);
    CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 2);
}

/* The one window left: the dead-man drops between the service core's latch re-check and its store, so that store (idx 4)
 * lands after the drop. The service core's next visits confirm it and drop it again; nothing raises it after that. The
 * same when the dead-man runs right after the store lands (the check then reads MISMATCH and faults, a fault only
 * drops). */
TEST(race_deadman_around_runtime_store_bounded)
{
    struct race_io r;
    struct fake_psc f;
    struct cpuperf_policy p;
    struct guard_state g;
    enum race_at at[2] = {RACE_BEFORE_STORE, RACE_AFTER_STORE};
    for (int k = 0; k < 2; k++) {
        race_rig(&r, &f, &p, &g);
        r.at = at[k];
        r.pa = PA1;
        r.other = other_deadman;
        cpuperf_runtime_step(&p, &g);
        CHECK_EQ(r.fired, 1);
        CHECK(p.deadman);
        /* before the store: the in-flight store is the only raise after the drop; after it: none */
        CHECK_EQ(pa1_raises_from(&f, r.w_mark), k == 0 ? 1u : 0u);
        /* within one round-robin cycle (cluster 1's check, clusters 2 and 0 with their check, cluster 1 again): the check
         * of the in-flight write, then the drop (or NOOP) */
        steps(&f, &p, &g, 6);
        CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 2);
        u32 w = f.nw;
        steps(&f, &p, &g, 9);
        CHECK_EQ(pa1_raises_from(&f, w), 0);
        CHECK_EQ(low5(fake_psc_word_at(&f, PA1)->val), 2);
        CHECK_EQ(p.st[1].reassert, 0);
    }
}

/* T8 review finding 3, kept as design D§5.4.1 states it ("a timeout or MISMATCH marks the cluster FAULT: EL2 stops writing
 * it, except the dead-man and HARD drops"): a faulted cluster whose late write landed above the PASSIVE cap is not
 * written in PASSIVE, and HARD drops it. */
TEST(runtime_faulted_above_passive_cap_waits_for_hard)
{
    struct fake_psc f;
    struct cpuperf_policy p;
    struct fclk clk;
    struct guard_state g;
    launched_l1(&f, &p, &clk);
    struct fake_psc_word *w1 = fake_psc_word_at(&f, PA1);
    w1->val = (w1->val & ~0x1fULL) | 2; /* something else moved cluster 1 to idx 0 */
    w1->busy_reads = 3;                  /* the re-assert stays BUSY past the two-poll bound */
    g_normal(&g);
    steps(&f, &p, &g, 9);
    CHECK_EQ(p.st[1].fault, 1);
    CHECK_EQ(low5(w1->val), 6); /* the re-assert landed late, at idx 4 */
    w1->busy_left = 0;
    u32 n = fake_psc_writes_of(&f, PA1);
    g_passive(&g);
    steps(&f, &p, &g, 9);
    CHECK_EQ(fake_psc_writes_of(&f, PA1), n);
    CHECK_EQ(low5(w1->val), 6);
    g_hard(&g);
    steps(&f, &p, &g, 9);
    CHECK_EQ(fake_psc_writes_of(&f, PA1), n + 1);
    CHECK_EQ(low5(w1->val), 2);
}
