// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* test_cpuplan.c: the interlock-safe transition planner, the DVFS status decode and the taken/not-taken verdict (cpuperf_plan.c). The
 * simulator below states the hardware facts of runs cpu-raise-4/5/6 on its own (not through plan_rules): a request that violates one is a
 * refusal, and the property test checks that the planner never issues one, from every start state to every wanted state. */
#include "dbg_test.h"
#include "cpuperf_plan.h"

#define UNK PLAN_IDX_UNKNOWN

/* the facts: c1 (index 1) to idx >= 4 refused while c0 is at idx >= 4; P to idx >= 16 refused unless both M clusters are at idx 0;
 * a jump larger than 4 is unknown territory and counts as refused. Lowering is never refused. */
static bool hw_refuses(const u8 cur[3], u32 i, u8 idx)
{
    if (idx <= cur[i])
        return false;
    if (idx - cur[i] > 4)
        return true;
    if (i == 1 && idx >= 4 && cur[0] >= 4)
        return true;
    if (i == 2 && idx >= 16 && (cur[0] != 0 || cur[1] != 0))
        return true;
    return false;
}

static void mk(struct plan_cl cl[3], const u8 cur[3], const u8 want[3])
{
    for (int i = 0; i < 3; i++) {
        cl[i].cur = cur[i];
        cl[i].want = want[i];
        cl[i].is_p = i == 2;
        cl[i].drop_only = false;
        cl[i].inflight = false;
    }
}

/* Runs the planner to a fixpoint with an instantaneous cluster; returns the number of steps, -1 on a refused request, -2 on a repeated
 * idx, -3 when it does not converge. */
static int run_to_fixpoint(u8 cur[3], const u8 want[3], u32 *maxcur_during_c0_park)
{
    struct plan_cl cl[3];
    u32 steps = 0;

    (void)maxcur_during_c0_park;
    for (;;) {
        struct plan_step st;
        u8 old;

        mk(cl, cur, want);
        st = plan_next(&plan_rules_t6050, cl, 3);
        if (st.kind == PLAN_NONE)
            break;
        if (st.cl >= 3)
            return -2;
        old = cur[st.cl];
        if (st.idx == old)
            return -2;
        if (hw_refuses(cur, st.cl, st.idx))
            return -1;
        if (st.kind == PLAN_LOWER && st.idx != want[st.cl])
            return -4;
        cur[st.cl] = st.idx;
        if (++steps > 60)
            return -3;
    }
    return (int)steps;
}

TEST(plan_status_decode)
{
    struct dvfs_status s;

    dvfs_status_decode(0xc6, &s); /* cpu-raise-2e probe-after-3: TGT = CUR = 6 */
    CHECK_EQ(s.tgt, 6);
    CHECK_EQ(s.cur, 6);
    CHECK(!s.busy);
    CHECK_EQ(dvfs_status_settled_idx(&s, 15), 4);
    dvfs_status_decode(0x80000000ULL | 0xa5, &s);
    CHECK(s.busy);
    CHECK_EQ(dvfs_status_settled_idx(&s, 15), UNK);
    CHECK_EQ(dvfs_status_cur_idx(&s, 15), 3);
    dvfs_status_decode(0x2c6, &s); /* CUR 22 is outside any table */
    CHECK_EQ(dvfs_status_cur_idx(&s, 20), UNK);
    dvfs_status_decode((6u << 5) | 5u, &s); /* TGT moved, CUR not yet */
    CHECK_EQ(dvfs_status_settled_idx(&s, 15), UNK);
    CHECK_EQ(dvfs_status_cur_idx(&s, 15), 4);
    dvfs_status_decode(0x21, &s); /* CUR = 1: not a table state */
    CHECK_EQ(dvfs_status_cur_idx(&s, 15), UNK);
}

TEST(plan_verify_verdicts)
{
    struct dvfs_status s;
    const struct verify_cfg *c = &verify_cfg_default;

    dvfs_status_decode((8u << 5) | 8u, &s); /* idx 6 requested, taken */
    CHECK_EQ(dvfs_verify(c, &s, 6, 1, 0), VER_TAKEN);
    dvfs_status_decode((5u << 5) | 8u, &s); /* TGT latched, CUR on its way */
    CHECK_EQ(dvfs_verify(c, &s, 6, 1, 0), VER_PENDING);
    CHECK_EQ(dvfs_verify(c, &s, 6, 9, 99), VER_PENDING);
    CHECK_EQ(dvfs_verify(c, &s, 6, 9, 100), VER_HW_LIMITED); /* TGT accepted, CUR settled below it, not busy: native limiting */
    dvfs_status_decode((5u << 5) | 5u, &s); /* TGT stayed at the old value: the request was dropped */
    CHECK_EQ(dvfs_verify(c, &s, 6, 1, 0), VER_PENDING);
    CHECK_EQ(dvfs_verify(c, &s, 6, 2, 5), VER_PENDING); /* too few polls */
    CHECK_EQ(dvfs_verify(c, &s, 6, 3, 1), VER_PENDING); /* too early */
    CHECK_EQ(dvfs_verify(c, &s, 6, 3, 2), VER_NOT_TAKEN);
    dvfs_status_decode(0x80000000ULL | (8u << 5) | 8u, &s); /* TGT = CUR = idx + 2 but busy */
    CHECK_EQ(dvfs_verify(c, &s, 6, 5, 50), VER_PENDING);
}

TEST(plan_verify_hw_limited_vs_refused)
{
    struct dvfs_status s;
    const struct verify_cfg *c = &verify_cfg_default;

    dvfs_status_decode(0x1f0, &s); /* the HW word: TGT 16 (idx 14), CUR 15 (idx 13), not busy */
    CHECK_EQ(dvfs_verify(c, &s, 14, 5, 99), VER_PENDING);
    CHECK_EQ(dvfs_verify(c, &s, 14, 5, 100), VER_HW_LIMITED);
    dvfs_status_decode(0x232, &s); /* c2: TGT 18 (idx 16), CUR 17 (idx 15) */
    CHECK_EQ(dvfs_verify(c, &s, 16, 5, 100), VER_HW_LIMITED);
    dvfs_status_decode(0x80000000ULL | 0x1f0, &s); /* still busy after settle_ms: not a verdict about limiting, a refusal */
    CHECK_EQ(dvfs_verify(c, &s, 14, 5, 100), VER_NOT_TAKEN);
    dvfs_status_decode((17u << 5) | 16u, &s); /* TGT moved but CUR ABOVE it (a lowering that did not arrive): refused */
    CHECK_EQ(dvfs_verify(c, &s, 14, 5, 100), VER_NOT_TAKEN);
    dvfs_status_decode((1u << 5) | 16u, &s); /* CUR 1 is no table state */
    CHECK_EQ(dvfs_verify(c, &s, 14, 5, 100), VER_NOT_TAKEN);
    dvfs_status_decode((15u << 5) | 5u, &s); /* TGT stayed at the old value: dropped, never hw-limited */
    CHECK_EQ(dvfs_verify(c, &s, 14, 9, 5000), VER_NOT_TAKEN);
}

TEST(plan_lowering_first_and_never_refused)
{
    struct plan_cl cl[3];
    const u8 cur[3] = {14, 14, 18}, want[3] = {2, 14, 0};
    struct plan_step st;

    mk(cl, cur, want);
    st = plan_next(&plan_rules_t6050, cl, 3);
    CHECK_EQ(st.kind, PLAN_LOWER);
    CHECK_EQ(st.cl, 0);
    CHECK_EQ(st.idx, 2);
    cl[0].inflight = true;
    st = plan_next(&plan_rules_t6050, cl, 3); /* c0 in flight: the next lowering is c2's, concurrently */
    CHECK_EQ(st.kind, PLAN_LOWER);
    CHECK_EQ(st.cl, 2);
    CHECK_EQ(st.idx, 0);
}

TEST(plan_raise_waits_for_inflight_and_unknown_partner)
{
    struct plan_cl cl[3];
    const u8 cur[3] = {0, 0, 0}, want[3] = {0, 4, 0};
    struct plan_step st;

    mk(cl, cur, want);
    cl[2].inflight = true; /* anything in flight: no raise is judged against unsettled partners */
    st = plan_next(&plan_rules_t6050, cl, 3);
    CHECK_EQ(st.kind, PLAN_NONE);
    cl[2].inflight = false;
    cl[0].cur = UNK; /* the blocker's index is not known: c1 to 4 is not allowed and nothing can be parked */
    st = plan_next(&plan_rules_t6050, cl, 3);
    CHECK_EQ(st.kind, PLAN_NONE);
    cl[0].cur = 0;
    st = plan_next(&plan_rules_t6050, cl, 3);
    CHECK_EQ(st.kind, PLAN_RAISE);
    CHECK_EQ(st.cl, 1);
    CHECK_EQ(st.idx, 4);
}

TEST(plan_c1_high_parks_c0_first)
{
    struct plan_cl cl[3];
    const u8 cur[3] = {4, 0, 0}, want[3] = {4, 14, 0}; /* the boot state: c0 at 4, c1 wanted at 14 */
    struct plan_step st;

    mk(cl, cur, want);
    CHECK(!plan_raise_allowed(&plan_rules_t6050, cl, 3, 1, 4));
    CHECK(plan_raise_allowed(&plan_rules_t6050, cl, 3, 1, 3)); /* idx 3 with c0 at 4 was taken in cpu-raise-2e */
    st = plan_next(&plan_rules_t6050, cl, 3);
    CHECK_EQ(st.kind, PLAN_PARK);
    CHECK_EQ(st.cl, 0);
    CHECK_EQ(st.idx, 0);
}

TEST(plan_p_above_15_parks_both_m)
{
    struct plan_cl cl[3];
    const u8 cur[3] = {14, 14, 15}, want[3] = {14, 14, 18};
    struct plan_step st;

    mk(cl, cur, want);
    CHECK(plan_raise_allowed(&plan_rules_t6050, cl, 3, 2, 15));
    CHECK(!plan_raise_allowed(&plan_rules_t6050, cl, 3, 2, 16));
    st = plan_next(&plan_rules_t6050, cl, 3);
    CHECK_EQ(st.kind, PLAN_PARK);
    CHECK_EQ(st.cl, 0); /* the first blocker; c1 follows on the next call */
    CHECK_EQ(st.idx, 0);
}

TEST(plan_never_refused_from_every_state_to_every_wanted_state)
{
    static const u8 m[] = {0, 2, 3, 4, 5, 8, 12, 14};
    static const u8 p[] = {0, 4, 12, 15, 16, 18};
    u32 runs = 0, parks_seen = 0;

    for (u32 a = 0; a < sizeof m; a++)
        for (u32 b = 0; b < sizeof m; b++)
            for (u32 c = 0; c < sizeof p; c++)
                for (u32 wa = 0; wa < sizeof m; wa++)
                    for (u32 wb = 0; wb < sizeof m; wb++)
                        for (u32 wc = 0; wc < sizeof p; wc++) {
                            u8 cur[3] = {m[a], m[b], p[c]};
                            const u8 want[3] = {m[wa], m[wb], p[wc]};
                            int r = run_to_fixpoint(cur, want, NULL);

                            runs++;
                            if (r < 0) {
                                CHECK_EQ(r, 0); /* -1 refused, -2 repeat, -3 no convergence: names the failure */
                                return;
                            }
                            if (cur[0] != want[0] || cur[1] != want[1] || cur[2] != want[2]) {
                                CHECK_EQ(cur[0] * 10000 + cur[1] * 100 + cur[2], want[0] * 10000 + want[1] * 100 + want[2]);
                                return;
                            }
                            parks_seen += (m[a] >= 4 && m[wb] >= 4 && m[b] < m[wb]);
                        }
    CHECK_EQ(runs, 8u * 8 * 6 * 8 * 8 * 6);
    CHECK(parks_seen > 0);
}

TEST(plan_boot_state_to_full_load_order)
{
    /* c0 4, c1 0, P 0 -> M 14, 14, P 18: the documented order, step by step */
    u8 cur[3] = {4, 0, 0};
    const u8 want[3] = {14, 14, 18};
    struct plan_cl cl[3];
    struct plan_step st;
    char seq[64] = "";
    u32 n = 0;

    for (;;) {
        mk(cl, cur, want);
        st = plan_next(&plan_rules_t6050, cl, 3);
        if (st.kind == PLAN_NONE)
            break;
        CHECK(!hw_refuses(cur, st.cl, st.idx));
        CHECK(n + 4 < sizeof seq);
        seq[n++] = (char)('0' + st.cl);
        seq[n] = 0;
        cur[st.cl] = st.idx;
        CHECK(n < 40);
    }
    CHECK_EQ(cur[0], 14);
    CHECK_EQ(cur[1], 14);
    CHECK_EQ(cur[2], 18);
    /* P is served first (its step to 16 needs the M clusters at 0: c0 is parked, c1 is already there), then c1, then c0 */
    CHECK_STR(seq, "22202211110000"); /* P 0->4->8->12, park c0, P 12->16->18, c1 0->4->8->12->14, c0 0->4->8->12->14 */
}
