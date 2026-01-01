/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Interlock-safe transition planner, DVFS status decode and the taken/not-taken verdict; see cpuperf_plan.h. Shim reason: Windows has no
 * Apple DVFS driver; exit path: a native Windows driver. */
#include "cpuperf_plan.h"

/* PROBE ONLY (cpu-perf review 2026-11-18, item 4a): EXTRA_CFLAGS=-DCPUPERF_P_HIGH=20 lifts the "P idx >= 16 needs both M clusters parked at idx 0" rule above the P table, so
 * `cpuperf raise 2 18` with both M clusters at idx 14 tests whether the park is needed at all (hardware never showed it: headroom-2026-11-14 section 2). 16 = the shipped rule. */
#ifndef CPUPERF_P_HIGH
#define CPUPERF_P_HIGH 16
#endif
const struct plan_rules plan_rules_t6050 = {.m_high = 4, .p_high = CPUPERF_P_HIGH, .park = 0, .max_up = 4};
const struct verify_cfg verify_cfg_default = {.min_polls = 3, .latch_ms = 2, .settle_ms = 100};

void dvfs_status_decode(u64 word, struct dvfs_status *out)
{
    out->tgt = (u8)(word & 0x1fu);
    out->cur = (u8)((word >> 5) & 0x1fu);
    out->busy = ((word >> 31) & 1u) != 0;
}

u8 dvfs_status_cur_idx(const struct dvfs_status *s, u8 nstates)
{
    if (nstates == 0 || s->cur < 2 || s->cur > (u32)nstates + 1u)
        return PLAN_IDX_UNKNOWN;
    return (u8)(s->cur - 2u);
}

u8 dvfs_status_settled_idx(const struct dvfs_status *s, u8 nstates)
{
    if (s->busy || s->tgt != s->cur)
        return PLAN_IDX_UNKNOWN;
    return dvfs_status_cur_idx(s, nstates);
}

bool plan_raise_allowed(const struct plan_rules *r, const struct plan_cl cl[], u32 n, u32 i, u8 idx)
{
    if (i >= n)
        return false;
    if (cl[i].is_p) {
        if (idx < r->p_high)
            return true;
        for (u32 j = 0; j < n; j++) {
            if (j == i || cl[j].is_p)
                continue;
            if (cl[j].cur == PLAN_IDX_UNKNOWN || cl[j].cur > r->park)
                return false;
        }
        return true;
    }
    if (idx < r->m_high)
        return true;
    for (u32 j = 0; j < i; j++) {
        if (cl[j].is_p)
            continue;
        if (cl[j].cur == PLAN_IDX_UNKNOWN || cl[j].cur >= r->m_high)
            return false;
    }
    return true;
}

/* The first blocker of a raise that can be lowered to r->park now, or -1. */
static int parkable_blocker(const struct plan_rules *r, const struct plan_cl cl[], u32 n, u32 i, u8 idx)
{
    for (u32 j = 0; j < n; j++) {
        bool blocks;

        if (j == i || cl[j].is_p || cl[j].inflight || cl[j].cur == PLAN_IDX_UNKNOWN)
            continue;
        if (cl[i].is_p)
            blocks = idx >= r->p_high && cl[j].cur > r->park;
        else
            blocks = idx >= r->m_high && j < i && cl[j].cur >= r->m_high;
        if (!blocks || cl[j].cur <= r->park)
            continue;
        if (cl[j].drop_only && r->park != 0)
            continue;
        return (int)j;
    }
    return -1;
}

struct plan_step plan_next(const struct plan_rules *r, const struct plan_cl cl[], u32 n)
{
    struct plan_step none = {PLAN_NONE, 0, 0};
    bool any_inflight = false;

    if (n > PLAN_MAX_CL)
        n = PLAN_MAX_CL;
    for (u32 i = 0; i < n; i++) {
        if (cl[i].inflight)
            any_inflight = true;
        if (cl[i].inflight || cl[i].cur == PLAN_IDX_UNKNOWN || cl[i].cur <= cl[i].want)
            continue;
        if (cl[i].drop_only && cl[i].want != 0)
            continue;
        return (struct plan_step){PLAN_LOWER, (u8)i, cl[i].want}; /* lowering is never refused: first */
    }
    if (any_inflight)
        return none; /* a raise is judged against settled partners only */
    for (u32 k = n; k-- > 0;) { /* P first, then the later M cluster, then the earlier one */
        u8 idx;
        int b;

        if (cl[k].drop_only || cl[k].cur == PLAN_IDX_UNKNOWN || cl[k].cur >= cl[k].want)
            continue;
        idx = cl[k].want;
        if ((u32)idx > (u32)cl[k].cur + r->max_up)
            idx = (u8)(cl[k].cur + r->max_up);
        if (plan_raise_allowed(r, cl, n, k, idx))
            return (struct plan_step){PLAN_RAISE, (u8)k, idx};
        b = parkable_blocker(r, cl, n, k, idx);
        if (b >= 0)
            return (struct plan_step){PLAN_PARK, (u8)b, r->park};
        /* nothing can be done for this cluster now (a blocker is unknown or cannot be lowered): the next one may still go */
    }
    return none;
}

enum verify_res dvfs_verify(const struct verify_cfg *c, const struct dvfs_status *s, u8 idx, u32 polls, u32 elapsed_ms)
{
    u8 v = (u8)(idx + 2u);

    if (s->tgt == v) {
        if (!s->busy && s->cur == v)
            return VER_TAKEN;
        if (elapsed_ms < c->settle_ms)
            return VER_PENDING;
        return !s->busy && s->cur >= 2 && s->cur < s->tgt ? VER_HW_LIMITED : VER_NOT_TAKEN;
    }
    return polls >= c->min_polls && elapsed_ms >= c->latch_ms ? VER_NOT_TAKEN : VER_PENDING;
}
