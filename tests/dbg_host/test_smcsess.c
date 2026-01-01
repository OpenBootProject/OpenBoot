// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* smc_session.c: the pure SMC session source (adopt the trackpad AFE session, refuse, or run the AFE's own recipe when
 * allowed and the AFE never started) and the iop-smc-nub window check, against fake_mbox.c. This file may hold the literal
 * INITIALIZE word as the expected value (test files are not in the check_cpuperf_nowrite rule-3 list). */
#include "dbg_test.h"
#include "fake_mbox.h"
#include "smc_session.h"
#include "smc_xport_mbox.h"

#define RB SMC_SESS_REGION_PA_T6050
#define RS SMC_SESS_REGION_SZ_T6050
#define INIT_WORD 0x17ULL      /* SMC INITIALIZE without ID, as the smc.c glue passes it (ui_mtp_core.c:480 with id 0) */
#define WIN_GOOD 0x28de8c000ULL /* the window of 2026-10-30 (design D 21.1 F-S1) */
#define MAX_STEPS 20000u

static void setup(struct fake_mbox *f, struct smc_mbox_xport *t, u64 step)
{
    fake_mbox_init(f, step);
    CHECK(smc_mbox_xport_init(t, fake_mbox_io(f)) != NULL);
}

static struct smc_afe_snap snap(u8 state, u8 next_id, u64 win)
{
    struct smc_afe_snap a = {.state = state, .next_id = next_id, .win = win};
    return a;
}

/* Steps until the session leaves PENDING (or MAX_STEPS); t_log[i] = fake clock at the step that committed log entry i
 * (the step reads the clock once before it posts). Returns the number of steps taken. */
static u32 drive(struct smc_session *s, struct fake_mbox *f, u64 *t_log, u32 nt)
{
    u32 n = 0, seen = f->nlog;
    while (n < MAX_STEPS && smc_sess_step(s) == SMC_SESS_ST_PENDING) {
        n++;
        if (f->nlog != seen) {
            if (t_log && seen < nt)
                t_log[seen] = f->now;
            seen = f->nlog;
        }
    }
    if (t_log && f->nlog != seen && seen < nt)
        t_log[seen] = f->now;
    return n;
}

static u32 count_calls(const struct fake_mbox *f, int kind, u32 off)
{
    u32 c = 0;
    for (u32 i = 0; i < f->ncalls && i < FAKE_MBOX_CALL_MAX; i++)
        if (f->calls[i].kind == kind && f->calls[i].off == off)
            c++;
    return c;
}

TEST(sess_constants)
{
    CHECK_EQ(SMC_SESS_REGION_PA_T6050, 0x28de00000ULL);
    CHECK_EQ(SMC_SESS_REGION_SZ_T6050, 0x140000ULL);
    CHECK_EQ(SMC_SESS_WIN_CHECK_LEN, 64);
    CHECK_EQ(SMC_SESS_PAGE, 0x4000);
    CHECK_EQ(SMC_SESS_W_AP_PWR_ON, 0x00b0000000000020ULL);
    CHECK_EQ(SMC_SESS_W_START_EP20, 0x0050002000000002ULL);
    CHECK_EQ(SMC_SESS_T_STARTEP_US, 20000);
    CHECK_EQ(SMC_SESS_T_INIT_US, 80000);
    CHECK_EQ(SMC_SESS_T_WINDOW_US, 3000000);
}

TEST(window_ok_cases)
{
    CHECK(smc_window_ok(0x28de8c000ULL, 64, RB, RS));
    CHECK(smc_window_ok(0x28de00000ULL, 64, RB, RS));
    CHECK(smc_window_ok(0x28df3ffc0ULL, 64, RB, RS));
    CHECK(!smc_window_ok(0x28df3ffc1ULL, 64, RB, RS)); /* region end */
    CHECK(!smc_window_ok(0x28de8bfc1ULL, 64, RB, RS)); /* crosses the 16 KiB page */
    CHECK(!smc_window_ok(0x28ddfffc0ULL, 64, RB, RS)); /* below the region */
    CHECK(!smc_window_ok(0, 64, RB, RS));
    CHECK(!smc_window_ok(0x28de8c000ULL, 0, RB, RS));
    CHECK(!smc_window_ok(0xffffffffffffffc1ULL, 64, RB, RS)); /* pa + len wraps */
    CHECK(!smc_window_ok(0x28c600000ULL, 64, RB, RS));        /* the old /arm-io/smc reg answer */
    CHECK(!smc_window_ok(0x28c050000ULL, 64, RB, RS));        /* the old SRAM answer */
    CHECK(!smc_window_ok(0x28de8c000ULL, 64, RB, 0));         /* empty region */
    CHECK(!smc_window_ok(0xfffffffffffff000ULL, 64, 0xffffffffffffe000ULL, 0x4000)); /* rbase + rsize wraps */
    CHECK(smc_window_ok(0x28de8c000ULL, 0x4000, RB, RS));     /* a whole page */
    CHECK(!smc_window_ok(0x28de8c000ULL, 0x4001, RB, RS));
    /* cases where only one rule refuses (the page rule does not mask them) */
    CHECK(!smc_window_ok(0, 64, 0, 0x140000));                /* pa 0 inside a region at 0 */
    CHECK(smc_window_ok(0x40, 64, 0, 0x140000));
    CHECK(!smc_window_ok(0xffffffffffffc000ULL, 0x4000, 0xffffffffffff0000ULL, 0xffff)); /* pa + len wraps to 0 */
    CHECK(!smc_window_ok(0x28df3ffc0ULL, 64, RB, RS - 1));    /* ends one byte past a region that is not page aligned */
    CHECK(smc_window_ok(0x28df3ffbfULL, 64, RB, RS - 1));
}

TEST(sess_adopt_sends_nothing)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    setup(&f, &t, 1000);
    struct smc_afe_snap a = snap(SMC_AFE_DONE, 3, WIN_GOOD);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, false, INIT_WORD), SMC_SESS_ST_OK);
    CHECK_EQ(s.st, SMC_SESS_ST_OK);
    CHECK_EQ(s.why, SMC_SESS_OK);
    CHECK_EQ(s.src, SMC_SESS_SRC_AFE);
    CHECK_EQ(s.first_id, 3);
    CHECK_EQ(s.win, WIN_GOOD);
    CHECK_EQ(s.posted, 0);
    CHECK_EQ(f.ncalls, 0);
    /* allow_own does not change adoption */
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_OK);
    CHECK_EQ(s.src, SMC_SESS_SRC_AFE);
    CHECK_EQ(smc_sess_step(&s), SMC_SESS_ST_OK);
    CHECK_EQ(f.ncalls, 0);
}

TEST(sess_adopt_id_wraps)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    setup(&f, &t, 1000);
    struct smc_afe_snap a = snap(SMC_AFE_DONE, 0x13, WIN_GOOD);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, false, INIT_WORD), SMC_SESS_ST_OK);
    CHECK_EQ(s.first_id, 3);
    a.next_id = 0xff;
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, false, INIT_WORD), SMC_SESS_ST_OK);
    CHECK_EQ(s.first_id, 15);
    CHECK_EQ(f.ncalls, 0);
}

TEST(sess_adopt_bad_window)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    setup(&f, &t, 1000);
    struct smc_afe_snap a = snap(SMC_AFE_DONE, 3, 0x28c050000ULL);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_FAIL);
    CHECK_EQ(s.why, SMC_SESS_WINDOW);
    CHECK_EQ(s.src, SMC_SESS_SRC_NONE);
    CHECK_EQ(s.win, 0x28c050000ULL);
    CHECK_EQ(f.ncalls, 0);
    a.win = 0; /* an AFE that reached DONE with no window is refused too */
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_FAIL);
    CHECK_EQ(s.why, SMC_SESS_WINDOW);
    CHECK_EQ(smc_sess_step(&s), SMC_SESS_ST_FAIL);
    CHECK_EQ(f.ncalls, 0);
}

static void refusal(const struct smc_afe_snap *a, bool use_mx, bool allow_own, u8 why)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    setup(&f, &t, 1000);
    CHECK_EQ(smc_sess_begin(&s, use_mx ? &t : NULL, a, RB, RS, allow_own, INIT_WORD), SMC_SESS_ST_FAIL);
    CHECK_EQ(s.st, SMC_SESS_ST_FAIL);
    CHECK_EQ(s.why, why);
    CHECK_EQ(s.src, SMC_SESS_SRC_NONE);
    CHECK_EQ(s.posted, 0);
    for (u32 i = 0; i < 100; i++)
        CHECK_EQ(smc_sess_step(&s), SMC_SESS_ST_FAIL);
    CHECK_EQ(s.why, why);
    CHECK_EQ(f.ncalls, 0);
    CHECK_EQ(f.nlog, 0);
}

TEST(sess_refusals_touch_nothing)
{
    struct smc_afe_snap fail = snap(SMC_AFE_FAIL, 3, WIN_GOOD);
    struct smc_afe_snap busy = snap(SMC_AFE_BUSY, 3, WIN_GOOD);
    struct smc_afe_snap st7 = snap(7, 3, WIN_GOOD);
    struct smc_afe_snap off = snap(SMC_AFE_OFF, 0, 0);
    struct smc_afe_snap done = snap(SMC_AFE_DONE, 3, WIN_GOOD);
    refusal(&fail, true, false, SMC_SESS_AFE_FAIL);
    refusal(&fail, true, true, SMC_SESS_AFE_FAIL);
    refusal(&busy, true, false, SMC_SESS_AFE_BUSY);
    refusal(&busy, true, true, SMC_SESS_AFE_BUSY);
    refusal(&st7, true, true, SMC_SESS_AFE_BUSY);
    refusal(&off, true, false, SMC_SESS_AFE_OFF);
    refusal(NULL, true, true, SMC_SESS_TAKEN);
    refusal(&done, false, true, SMC_SESS_MBOX);
    refusal(&off, false, true, SMC_SESS_MBOX);
}

TEST(sess_region_first)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    setup(&f, &t, 1000);
    struct smc_afe_snap a = snap(SMC_AFE_DONE, 3, WIN_GOOD);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, 0x28de04000ULL, RS, false, INIT_WORD), SMC_SESS_ST_FAIL);
    CHECK_EQ(s.why, SMC_SESS_REGION);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, 0x100000ULL, false, INIT_WORD), SMC_SESS_ST_FAIL);
    CHECK_EQ(s.why, SMC_SESS_REGION);
    /* the region is checked before the AFE state: an own-recipe boot with a wrong region posts nothing */
    struct smc_afe_snap off = snap(SMC_AFE_OFF, 0, 0);
    CHECK_EQ(smc_sess_begin(&s, &t, &off, RB, 0x100000ULL, true, INIT_WORD), SMC_SESS_ST_FAIL);
    CHECK_EQ(s.why, SMC_SESS_REGION);
    struct smc_afe_snap failed = snap(SMC_AFE_FAIL, 3, 0);
    CHECK_EQ(smc_sess_begin(&s, &t, &failed, 0, 0, true, INIT_WORD), SMC_SESS_ST_FAIL);
    CHECK_EQ(s.why, SMC_SESS_REGION);
    CHECK_EQ(smc_sess_step(&s), SMC_SESS_ST_FAIL);
    CHECK_EQ(f.ncalls, 0);
}

TEST(sess_own_words_and_gaps)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    u64 tl[4] = {0};
    setup(&f, &t, 1000);
    fake_mbox_push(&f, 0x20, WIN_GOOD, 150000); /* due after INITIALIZE (posted near t_on + 80000) */
    struct smc_afe_snap a = snap(SMC_AFE_OFF, 0, 0);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_PENDING);
    CHECK_EQ(s.src, SMC_SESS_SRC_OWN);
    CHECK_EQ(f.nlog, 0);
    CHECK_EQ(count_calls(&f, FM_RD32, SMC_MBOX_I2A_CTRL), 0);
    drive(&s, &f, tl, 4);
    CHECK_EQ(s.st, SMC_SESS_ST_OK);
    CHECK_EQ(s.why, SMC_SESS_OK);
    CHECK_EQ(s.src, SMC_SESS_SRC_OWN);
    CHECK_EQ(s.first_id, 1);
    CHECK_EQ(s.win, WIN_GOOD);
    CHECK_EQ(s.posted, 7);
    CHECK_EQ(f.nlog, 3);
    CHECK_EQ(f.log[0].ep, 0x00);
    CHECK_EQ(f.log[0].msg, 0x00b0000000000020ULL);
    CHECK_EQ(f.log[1].ep, 0x00);
    CHECK_EQ(f.log[1].msg, 0x0050002000000002ULL);
    CHECK_EQ(f.log[2].ep, 0x20);
    CHECK_EQ(f.log[2].msg, 0x0000000000000017ULL);
    CHECK_EQ(f.proto_err, 0);
    CHECK_EQ(f.bad_off, 0);
    CHECK_EQ(s.t_on_us, tl[0]);
    /* posted on the first step at or past the gap: one clock read per step, 1000 us apart, t_on on a step boundary, so the
     * step that sees exactly t_on + 20000 (+ 80000) posts (review task-BS-2 L-2: a `>` in place of `>=` posts 1 step late) */
    CHECK_EQ(tl[1], tl[0] + 20000);
    CHECK_EQ(tl[2], tl[0] + 80000);
    CHECK_EQ(s.dropped, 0);
}

TEST(sess_own_init_word_carries_id0)
{
    /* the glue passes INITIALIZE without an ID; a stray ID in the parameter is cleared to 0 */
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    setup(&f, &t, 1000);
    fake_mbox_push(&f, 0x20, WIN_GOOD, 150000);
    struct smc_afe_snap a = snap(SMC_AFE_OFF, 0, 0);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD | 0x5000), SMC_SESS_ST_PENDING);
    drive(&s, &f, NULL, 0);
    CHECK_EQ(s.st, SMC_SESS_ST_OK);
    CHECK_EQ(f.nlog, 3);
    CHECK_EQ(f.log[2].msg, 0x17ULL);
}

TEST(sess_own_no_pop_before_init)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    setup(&f, &t, 1000);
    fake_mbox_push(&f, 0x20, WIN_GOOD, 0); /* already waiting before begin */
    struct smc_afe_snap a = snap(SMC_AFE_OFF, 0, 0);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_PENDING);
    u32 n = 0;
    while (f.nlog < 3 && n++ < MAX_STEPS) {
        CHECK_EQ(smc_sess_step(&s), SMC_SESS_ST_PENDING);
        CHECK_EQ(count_calls(&f, FM_RD32, SMC_MBOX_I2A_CTRL), 0);
        CHECK_EQ(count_calls(&f, FM_RD64, SMC_MBOX_I2A_RECV0), 0);
        CHECK_EQ(count_calls(&f, FM_RD64, SMC_MBOX_I2A_RECV1), 0);
    }
    CHECK_EQ(f.nlog, 3);
    /* the third SEND1 store precedes the first I2A read */
    int s1 = fake_mbox_find(&f, FM_WR64, SMC_MBOX_A2I_SEND1, 0);
    s1 = fake_mbox_find(&f, FM_WR64, SMC_MBOX_A2I_SEND1, (u32)s1 + 1);
    s1 = fake_mbox_find(&f, FM_WR64, SMC_MBOX_A2I_SEND1, (u32)s1 + 1);
    CHECK(s1 >= 0);
    drive(&s, &f, NULL, 0);
    CHECK_EQ(s.st, SMC_SESS_ST_OK);
    CHECK_EQ(s.win, WIN_GOOD);
    int r = fake_mbox_find(&f, FM_RD32, SMC_MBOX_I2A_CTRL, 0);
    CHECK(r > s1);
}

TEST(sess_own_drops_other_ep)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    setup(&f, &t, 1000);
    fake_mbox_push(&f, 0x00, 0x00c0000000000001ULL, 0);
    fake_mbox_push(&f, 0x00, 0x00c0000000000002ULL, 0);
    fake_mbox_push(&f, 0x20, WIN_GOOD, 0);
    struct smc_afe_snap a = snap(SMC_AFE_OFF, 0, 0);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_PENDING);
    drive(&s, &f, NULL, 0);
    CHECK_EQ(s.st, SMC_SESS_ST_OK);
    CHECK_EQ(s.win, WIN_GOOD);
    CHECK_EQ(s.dropped, 2);
    CHECK_EQ(f.nlog, 3); /* nothing answers the dropped messages */
}

TEST(sess_own_pop_bound)
{
    /* one step pops at most SMC_MBOX_SKIP_MAX + 1 messages; the window behind ten foreign ones arrives on a later step */
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    setup(&f, &t, 1000);
    for (u32 i = 0; i < 10; i++)
        fake_mbox_push(&f, 0x01, 0x1000 + i, 0);
    fake_mbox_push(&f, 0x20, WIN_GOOD, 0);
    struct smc_afe_snap a = snap(SMC_AFE_OFF, 0, 0);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_PENDING);
    while (f.nlog < 3 && smc_sess_step(&s) == SMC_SESS_ST_PENDING)
        ;
    CHECK_EQ(f.nlog, 3);
    CHECK_EQ(f.qhead, 0);
    CHECK_EQ(smc_sess_step(&s), SMC_SESS_ST_PENDING);
    CHECK_EQ(f.qhead, SMC_MBOX_SKIP_MAX + 1);
    CHECK_EQ(s.dropped, SMC_MBOX_SKIP_MAX + 1);
    CHECK_EQ(smc_sess_step(&s), SMC_SESS_ST_OK);
    CHECK_EQ(s.dropped, 10);
    CHECK_EQ(s.win, WIN_GOOD);
}

TEST(sess_own_timeout)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    setup(&f, &t, 1000);
    struct smc_afe_snap a = snap(SMC_AFE_OFF, 0, 0);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_PENDING);
    drive(&s, &f, NULL, 0);
    CHECK_EQ(s.st, SMC_SESS_ST_FAIL);
    CHECK_EQ(s.why, SMC_SESS_TIMEOUT);
    CHECK_EQ(f.nlog, 3);
    CHECK(f.now - s.t_on_us > SMC_SESS_T_WINDOW_US);
    CHECK(f.now - s.t_on_us <= SMC_SESS_T_WINDOW_US + 1000);
}

TEST(sess_own_full)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    setup(&f, &t, 1000);
    f.full = true;
    struct smc_afe_snap a = snap(SMC_AFE_OFF, 0, 0);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_PENDING);
    u64 t0 = s.t_begin_us;
    drive(&s, &f, NULL, 0);
    CHECK_EQ(s.st, SMC_SESS_ST_FAIL);
    CHECK_EQ(s.why, SMC_SESS_SEND);
    CHECK_EQ(f.nlog, 0);
    CHECK_EQ(f.n_wr64, 0);
    CHECK_EQ(s.posted, 0);
    CHECK(f.now - t0 > SMC_SESS_T_WINDOW_US);
    CHECK(f.now - t0 <= SMC_SESS_T_WINDOW_US + 1000);
    CHECK_EQ(count_calls(&f, FM_RD32, SMC_MBOX_I2A_CTRL), 0);
}

TEST(sess_own_full_then_free)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    u64 tl[4] = {0};
    setup(&f, &t, 1000);
    f.full = true;
    fake_mbox_push(&f, 0x20, WIN_GOOD, 0);
    struct smc_afe_snap a = snap(SMC_AFE_OFF, 0, 0);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_PENDING);
    u64 t0 = s.t_begin_us;
    u32 n = 0;
    while (f.now < t0 + 10000 && n++ < MAX_STEPS)
        CHECK_EQ(smc_sess_step(&s), SMC_SESS_ST_PENDING);
    CHECK_EQ(f.nlog, 0);
    CHECK(t.full >= 9);
    f.full = false;
    drive(&s, &f, tl, 4);
    CHECK_EQ(s.st, SMC_SESS_ST_OK);
    CHECK_EQ(f.nlog, 3);
    CHECK_EQ(f.log[0].msg, SMC_SESS_W_AP_PWR_ON);
    CHECK_EQ(f.log[1].msg, SMC_SESS_W_START_EP20);
    CHECK(tl[0] >= t0 + 10000);
    CHECK_EQ(s.t_on_us, tl[0]);
    CHECK(tl[1] >= tl[0] + 20000); /* the gaps run from the post, not from begin */
    CHECK(tl[2] >= tl[0] + 80000);
}

TEST(sess_own_full_mid_recipe)
{
    /* START_EP refused for a while: it is retried, never posted twice, and INITIALIZE still keeps its gap from ON */
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    u64 tl[4] = {0};
    setup(&f, &t, 1000);
    fake_mbox_push(&f, 0x20, WIN_GOOD, 0);
    struct smc_afe_snap a = snap(SMC_AFE_OFF, 0, 0);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_PENDING);
    while (f.nlog < 1)
        CHECK_EQ(smc_sess_step(&s), SMC_SESS_ST_PENDING);
    tl[0] = f.now;
    f.full = true;
    while (f.now < tl[0] + 50000)
        CHECK_EQ(smc_sess_step(&s), SMC_SESS_ST_PENDING);
    CHECK_EQ(f.nlog, 1);
    f.full = false;
    drive(&s, &f, tl, 4);
    CHECK_EQ(s.st, SMC_SESS_ST_OK);
    CHECK_EQ(f.nlog, 3);
    CHECK_EQ(f.log[1].msg, SMC_SESS_W_START_EP20);
    CHECK_EQ(f.log[2].ep, 0x20);
    CHECK(tl[2] >= tl[0] + 80000);
}

static void full_after_n_posts(u32 n_posts, u8 posted)
{
    /* the mailbox stays full after the n-th post: the 3 s bound from the ON post still ends the session, reason send */
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    setup(&f, &t, 1000);
    struct smc_afe_snap a = snap(SMC_AFE_OFF, 0, 0);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_PENDING);
    while (f.nlog < n_posts)
        CHECK_EQ(smc_sess_step(&s), SMC_SESS_ST_PENDING);
    f.full = true;
    drive(&s, &f, NULL, 0);
    CHECK_EQ(s.st, SMC_SESS_ST_FAIL);
    CHECK_EQ(s.why, SMC_SESS_SEND);
    CHECK_EQ(f.nlog, n_posts);
    CHECK_EQ(s.posted, posted);
    CHECK(f.now - s.t_on_us > SMC_SESS_T_WINDOW_US);
    CHECK(f.now - s.t_on_us <= SMC_SESS_T_WINDOW_US + 1000);
    CHECK_EQ(count_calls(&f, FM_RD32, SMC_MBOX_I2A_CTRL), 0);
}

TEST(sess_own_full_after_on)
{
    full_after_n_posts(1, 1);
}

TEST(sess_own_full_after_startep)
{
    full_after_n_posts(2, 3);
}

TEST(sess_own_window_outside)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    setup(&f, &t, 1000);
    fake_mbox_push(&f, 0x20, 0x28c050000ULL, 0);
    struct smc_afe_snap a = snap(SMC_AFE_OFF, 0, 0);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_PENDING);
    drive(&s, &f, NULL, 0);
    CHECK_EQ(s.st, SMC_SESS_ST_FAIL);
    CHECK_EQ(s.why, SMC_SESS_WINDOW);
    CHECK_EQ(s.win, 0x28c050000ULL);
    CHECK_EQ(f.nlog, 3);
}

static void after_end_is_inert(struct smc_session *s, struct fake_mbox *f)
{
    u32 nlog = f->nlog, ncalls = f->ncalls;
    u8 st = s->st, why = s->why;
    f->full = false;
    f->dead = false;
    fake_mbox_push(f, 0x20, WIN_GOOD, 0);
    for (u32 i = 0; i < 10000; i++)
        CHECK_EQ(smc_sess_step(s), st);
    CHECK_EQ(s->why, why);
    CHECK_EQ(f->nlog, nlog);
    CHECK_EQ(f->ncalls, ncalls);
}

TEST(sess_each_word_once)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    struct smc_afe_snap a = snap(SMC_AFE_OFF, 0, 0);
    /* after OK */
    setup(&f, &t, 1000);
    fake_mbox_push(&f, 0x20, WIN_GOOD, 0);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_PENDING);
    drive(&s, &f, NULL, 0);
    CHECK_EQ(s.st, SMC_SESS_ST_OK);
    after_end_is_inert(&s, &f);
    /* after FAIL TIMEOUT */
    setup(&f, &t, 1000);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_PENDING);
    drive(&s, &f, NULL, 0);
    CHECK_EQ(s.why, SMC_SESS_TIMEOUT);
    after_end_is_inert(&s, &f);
    /* after FAIL SEND */
    setup(&f, &t, 1000);
    f.full = true;
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_PENDING);
    drive(&s, &f, NULL, 0);
    CHECK_EQ(s.why, SMC_SESS_SEND);
    after_end_is_inert(&s, &f);
    CHECK_EQ(f.nlog, 0);
}

TEST(sess_own_dead_mbox)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    struct smc_session s;
    setup(&f, &t, 1000);
    struct smc_afe_snap a = snap(SMC_AFE_OFF, 0, 0);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_PENDING);
    while (f.nlog < 3)
        CHECK_EQ(smc_sess_step(&s), SMC_SESS_ST_PENDING);
    f.dead = true;
    CHECK_EQ(smc_sess_step(&s), SMC_SESS_ST_FAIL);
    CHECK_EQ(s.why, SMC_SESS_MBOX);
    CHECK_EQ(t.dead, 1);
    CHECK_EQ(f.nlog, 3);
}

TEST(sess_null_session)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    setup(&f, &t, 1000);
    struct smc_afe_snap a = snap(SMC_AFE_DONE, 3, WIN_GOOD);
    CHECK_EQ(smc_sess_begin(NULL, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_FAIL);
    CHECK_EQ(smc_sess_step(NULL), SMC_SESS_ST_FAIL);
    CHECK_EQ(f.ncalls, 0);
}

/* review task-BS-2 L-1: a zeroed session that never went through smc_sess_begin (st 0 = PENDING, mx NULL) ends as FAIL mbox
 * instead of loading through a NULL transport; a begun session whose transport was taken away likewise. */
TEST(sess_step_unbegun)
{
    struct smc_session s = {0};
    CHECK_EQ(smc_sess_step(&s), SMC_SESS_ST_FAIL);
    CHECK_EQ(s.why, SMC_SESS_MBOX);
    CHECK_EQ(smc_sess_step(&s), SMC_SESS_ST_FAIL);

    struct fake_mbox f;
    struct smc_mbox_xport t;
    setup(&f, &t, 1000);
    struct smc_afe_snap a = snap(SMC_AFE_OFF, 0, 0);
    CHECK_EQ(smc_sess_begin(&s, &t, &a, RB, RS, true, INIT_WORD), SMC_SESS_ST_PENDING);
    u32 n = f.ncalls;
    s.mx = NULL;
    CHECK_EQ(smc_sess_step(&s), SMC_SESS_ST_FAIL);
    CHECK_EQ(s.why, SMC_SESS_MBOX);
    CHECK_EQ(f.ncalls, n);
    CHECK_EQ(f.nlog, 0);
}

TEST(why_names)
{
    CHECK_STR(smc_sess_why_str(SMC_SESS_OK), "ok");
    CHECK_STR(smc_sess_why_str(SMC_SESS_TAKEN), "taken");
    CHECK_STR(smc_sess_why_str(SMC_SESS_AFE_OFF), "afe-off");
    CHECK_STR(smc_sess_why_str(SMC_SESS_AFE_FAIL), "afe-fail");
    CHECK_STR(smc_sess_why_str(SMC_SESS_AFE_BUSY), "afe-busy");
    CHECK_STR(smc_sess_why_str(SMC_SESS_REGION), "region");
    CHECK_STR(smc_sess_why_str(SMC_SESS_MBOX), "mbox");
    CHECK_STR(smc_sess_why_str(SMC_SESS_SEND), "send");
    CHECK_STR(smc_sess_why_str(SMC_SESS_TIMEOUT), "timeout");
    CHECK_STR(smc_sess_why_str(SMC_SESS_WINDOW), "window");
    CHECK_STR(smc_sess_why_str(10), "?");
    CHECK_STR(smc_sess_why_str(255), "?");
}
