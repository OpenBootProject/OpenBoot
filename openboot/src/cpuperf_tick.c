/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Tick-hosted runtime and the any-vCPU dead-man (cpuperf_tick.h; design.md section 26, task B8-TICK).
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a
 * native Windows driver. */
#include "cpuperf_tick.h"
#include "cpuperf_boot.h" /* cpuperf_notes_drain */

void cpuperf_tick_init(struct cpuperf_tick *t)
{
    *t = (struct cpuperf_tick){0};
}

static void count(u32 *c)
{
    __atomic_fetch_add(c, 1u, __ATOMIC_RELAXED);
}

/* Signed: another vCPU may have stamped a start after this one read its clock, and the window must stay closed then. */
static bool within(u64 last, u64 now, u64 period)
{
    return last && (s64)(now - last) < (s64)period;
}

u32 cpuperf_tick_step(struct cpuperf_tick *t, struct cpuperf_svc *s, u64 now_us)
{
    if (__atomic_load_n(&s->owner, __ATOMIC_ACQUIRE) != CPUPERF_OWNER_SVC)
        return CPUPERF_TICK_OFF;
    if (within(__atomic_load_n(&t->last_us, __ATOMIC_RELAXED), now_us, CPUPERF_TICK_GATE_US)) {
        count(&t->gated);
        return CPUPERF_TICK_GATED;
    }
    if (__atomic_exchange_n(&t->lock, 1u, __ATOMIC_ACQUIRE)) {
        count(&t->busy);
        return CPUPERF_TICK_BUSY;
    }
    /* another vCPU may have run between the first look and the lock */
    if (within(__atomic_load_n(&t->last_us, __ATOMIC_RELAXED), now_us, CPUPERF_TICK_GATE_US)) {
        __atomic_store_n(&t->lock, 0u, __ATOMIC_RELEASE);
        count(&t->gated);
        return CPUPERF_TICK_GATED;
    }
    __atomic_store_n(&t->last_us, now_us, __ATOMIC_RELAXED);
    cpuperf_svc_poll(s, now_us / 1000u);
    count(&t->runs);
    __atomic_store_n(&t->lock, 0u, __ATOMIC_RELEASE);
    return CPUPERF_TICK_RAN;
}

bool cpuperf_tick_after(struct cpuperf_tick *t, u32 rc)
{
    if (rc != CPUPERF_TICK_RAN)
        return false;
    if (__atomic_exchange_n(&t->notes_lock, 1u, __ATOMIC_ACQUIRE))
        return false; /* another vCPU is draining; no wait, the records keep until the next RAN step */
    if (!cpuperf_notes_admit()) { /* the console is busy (or the MMU is off): refuse, keep every record */
        __atomic_store_n(&t->notes_lock, 0u, __ATOMIC_RELEASE);
        return false;
    }
    cpuperf_notes_drain(); /* the printfs re-enter the console lock recursively (same core): no spin */
    cpuperf_notes_release();
    __atomic_store_n(&t->notes_lock, 0u, __ATOMIC_RELEASE);
    return true;
}

bool cpuperf_tick_deadman(struct cpuperf_tick *t, struct cpuperf_svc *s, u64 now_ms)
{
    if (!s->pol || __atomic_load_n(&s->owner, __ATOMIC_ACQUIRE) != CPUPERF_OWNER_SVC)
        return false;
    if (!cpuperf_deadman_mask(s->pol))
        return false;
    u64 ok = __atomic_load_n(&s->round_ok_ms, __ATOMIC_RELAXED);
    if (ok >= now_ms || now_ms - ok <= CPUPERF_DEADMAN_MS)
        return false;
    u64 j = __atomic_load_n(&t->judge_ms, __ATOMIC_RELAXED);
    if (within(j, now_ms, CPUPERF_TICK_JUDGE_MS))
        return false; /* another vCPU judges this period */
    if (!__atomic_compare_exchange_n(&t->judge_ms, &j, now_ms, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return false;
    count(&t->judged);
    return cpuperf_deadman(s->pol, now_ms, ok);
}

bool cpuperf_tick_park(struct cpuperf_svc *s, bool tick_host)
{
    if (!tick_host || !s->pol || __atomic_load_n(&s->owner, __ATOMIC_ACQUIRE) != CPUPERF_OWNER_SVC)
        return false;
    u64 ok = __atomic_load_n(&s->round_ok_ms, __ATOMIC_RELAXED);
    return cpuperf_deadman(s->pol, ok + CPUPERF_DEADMAN_MS + 1u, ok);
}

u32 cpuperf_tick_run(struct cpuperf_tick *t, struct cpuperf_svc *s, bool tick_host, u64 now_us, bool *dropped)
{
    bool d = cpuperf_tick_deadman(t, s, now_us / 1000u);
    if (dropped)
        *dropped = d;
    return tick_host ? cpuperf_tick_step(t, s, now_us) : (u32)CPUPERF_TICK_OFF;
}
