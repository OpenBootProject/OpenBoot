/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See el2_floor_lease.h. Shim reason and exit path: floor_lease.h. */
#include "dbg/dbg_config.h"
#ifdef SMC_TELEM
#include "el2_floor_lease.h"
#include <stdio.h>
#include "cpuperf_boot.h"
#include "cpuperf_guard.h"
#include "cpuperf_status.h"
#include "el2_smctelem.h"
#include "floor_lease.h"
#include "memory.h"
#include "utils.h"

#define FLOOR_TICK_MS 100u

static struct floor_lease g_l;
static DECLARE_SPINLOCK(g_lock);
static u64 g_next_ms;

/* The driver maps its pool write-back cacheable, as EL2 does; the clean brings the word to memory, where the GPU firmware reads it. */
static u32 load(u64 a)
{
    return read32(a);
}

static void zero(u64 a)
{
    write32(a, 0);
    dc_civac_range((void *)(uintptr_t)a, 4);
    sysop("dsb sy");
}

static const struct fl_mem g_mem = {load, zero};

static u64 clock_ms(void)
{
    return ticks_to_msecs(get_ticks()); /* the clock of the telemetry page's stamps */
}

static struct fl_env env(u64 now_ms)
{
    const struct cpuperf_status *g = cpuperf_boot_page();
    struct fl_env e = {0};

    e.gpu_fresh = smct_gpu_hottest(el2_smct(), now_ms, FL_GPU_AGE_MS, &e.gpu_mc);
    e.guard_normal = __atomic_load_n(&g->guard_mode, __ATOMIC_ACQUIRE) == GUARD_NORMAL && __atomic_load_n(&g->t_eff_mc, __ATOMIC_RELAXED) != INT32_MAX;
    return e;
}

void el2_floor_lease_prepare(u64 pool, u64 len)
{
    fl_init(&g_l, pool, len);
}

u64 el2_floor_lease_addr(void)
{
    return (u64)(uintptr_t)&g_l;
}

u64 el2_floor_lease_hvc(u64 op, u64 a, u64 b)
{
    u64 now, rc;
    struct fl_env e;

    spin_lock(&g_lock);
    now = clock_ms(); /* under the lock: a caller that waited does not act on an old clock */
    e = env(now);
    rc = fl_call(&g_l, &g_mem, &e, now, op, a, b);
    spin_unlock(&g_lock);
    return rc;
}

void el2_floor_lease_tick(u64 now_ms)
{
    struct fl_env e;

    if (!__atomic_load_n(&g_l.addr, __ATOMIC_ACQUIRE) || now_ms < __atomic_load_n(&g_next_ms, __ATOMIC_RELAXED) || !spin_trylock(&g_lock))
        return;
    now_ms = clock_ms();
    __atomic_store_n(&g_next_ms, now_ms + FLOOR_TICK_MS, __ATOMIC_RELAXED);
    e = env(now_ms);
    (void)fl_check(&g_l, &g_mem, &e, now_ms);
    spin_unlock(&g_lock);
}

void el2_floor_lease_park(void)
{
    if (!spin_trylock(&g_lock)) /* the park loops come again */
        return;
    (void)fl_park(&g_l, &g_mem);
    spin_unlock(&g_lock);
}

void el2_floor_lease_notes(void)
{
    static u32 said;
    u32 n = __atomic_load_n(&g_l.cleared, __ATOMIC_ACQUIRE) + __atomic_load_n(&g_l.stray, __ATOMIC_ACQUIRE);

    if (n == said)
        return;
    printf("floorlease: EL2 wrote 0 to the GPU clock floor: %s (%u times, %u renewals)\n", fl_why_name(__atomic_load_n(&g_l.why, __ATOMIC_RELAXED)), n, g_l.renews);
    said = n;
}
#else
typedef int el2_floor_lease_not_built;
#endif
