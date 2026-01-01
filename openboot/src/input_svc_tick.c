/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "input_svc_tick.h"
#include "el2_obhid.h"
#include "input_ring.h"

/* Signed: another vCPU may have stamped a run after this one read its clock, and the gate must stay closed then. */
static bool gate_closed(u64 last, u64 now, u64 period)
{
    return last && (s64)(now - last) < (s64)period;
}

u32 input_svc_tick_run(struct input_svc_tick *t, struct input_status *s, const struct input_svc_ops *ops, u64 period_ticks)
{
    struct input_ext *e = &s->ext;
    u64 now = ops->now(), last = __atomic_load_n(&t->last, __ATOMIC_RELAXED), end, svc_end, gap;
    u32 rounds = 0, more = 0;

    if (gate_closed(last, now, period_ticks)) {
        __atomic_fetch_add(&e->tick.gated, 1, __ATOMIC_RELAXED);
        return INPUT_SVC_TICK_GATED;
    }
    if (__atomic_exchange_n(&t->lock, 1, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&e->tick.busy, 1, __ATOMIC_RELAXED);
        return INPUT_SVC_TICK_BUSY;
    }
    /* another vCPU may have run between the first look and the lock */
    now = ops->now();
    last = __atomic_load_n(&t->last, __ATOMIC_RELAXED);
    if (gate_closed(last, now, period_ticks)) {
        __atomic_store_n(&t->lock, 0, __ATOMIC_RELEASE);
        __atomic_fetch_add(&e->tick.gated, 1, __ATOMIC_RELAXED);
        return INPUT_SVC_TICK_GATED;
    }
    gap = last ? now - last : 0; /* the gate is open, so now >= last + period */
    __atomic_store_n(&t->last, now, __ATOMIC_RELAXED);
    do {
        more = ops->round(ops->ctx);
        rounds++;
    } while (more && rounds < INPUT_SVC_TICK_ROUNDS);
    svc_end = ops->now();
    if (more)
        e->tick.bound++;
    ops->late(ops->ctx);
    end = ops->now();
    s->core_hb++;
    s->core_hb_t = end;
    input_svc_account(&e->core, svc_end - now, gap, 0);
    e->tick.runs++;
    e->tick.ticks_sum += end - now;
    if (end - now > e->tick.ticks_max)
        e->tick.ticks_max = end - now > 0xffffffffu ? 0xffffffffu : (u32)(end - now);
    __atomic_store_n(&t->lock, 0, __ATOMIC_RELEASE);
    return INPUT_SVC_TICK_RAN;
}

int input_svc_claim_inline(struct input_svc_tick *t, struct input_status *s, u64 (*now)(void), u64 bound_ticks)
{
    u64 start = now();
    u8 exp = OBHID_REQ_RAISED;

    for (;;) {
        if (!__atomic_exchange_n(&t->lock, 1, __ATOMIC_ACQUIRE)) {
            bool took = el2_obhid_claim_take(s); /* false: another claimant withdrew the shared request, no claim */

            __atomic_store_n(&t->lock, 0, __ATOMIC_RELEASE);
            return took ? 0 : OBHID_CLAIM_BUSY;
        }
        if ((s64)(now() - start) >= (s64)bound_ticks)
            break;
    }
    /* withdraw as claim_wait does: if a run took it first (TAKEN) the claim stands, its HANDED store follows */
    if (__atomic_compare_exchange_n(&s->claim_req, &exp, OBHID_REQ_NONE, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return OBHID_CLAIM_BUSY;
    return exp == OBHID_REQ_TAKEN ? 0 : OBHID_CLAIM_BUSY;
}
