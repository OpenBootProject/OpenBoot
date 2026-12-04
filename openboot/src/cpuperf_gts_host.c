/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See cpuperf_gts_host.h. Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC / thermal zone with EL2-backed registers), later a
 * native Windows driver. */
#include "cpuperf_gts_host.h"
#include "tsens_gts.h"
#include "soc/t6050/tsens_t6050.h"

/* In .bss, not in the debug region: nothing here depends on the debug core, and a DARK boot has none. */
struct tsens_gts_pub g_gts_pub;
static struct tsens_gts g_gts;
static bool g_ready;
static u32 g_busy;

bool cpuperf_gts_pa_ok(u64 pa)
{
    for (u32 i = 0; i < TSENS_NSITES; i++) {
        const struct tsens_site *t = &tsens_sites[i];
        u64 p;

        if (tsens_site_proven(t->cluster, t->sub, t->idx) && tsens_sample_pa(t->cluster, t->sub, t->idx, &p) && p == pa)
            return true;
    }
    return false;
}

/* The only load path of the sweep. An address that is not a proven site is not loaded: the answer is a fault, which ends the reads for the boot (G4, sticky): the sweep then answers all-missing rounds, which
 * neither refresh the dead-man nor leave the armed guard unguarded (blind fallback, cpuperf_guard.h), so a table error can never become a load of a site no hardware run has read (U-B45). */
static int gts_rd32(void *ctx, u64 pa, u32 *val)
{
    (void)ctx;
    if (!cpuperf_gts_pa_ok(pa))
        return 1;
    return cpuperf_gts_hw_rd32(pa, val);
}

void cpuperf_gts_host_step(u64 now_ms)
{
    static const struct tsens_gts_io io = {gts_rd32, NULL};
    struct guard_sample out[GTS_NCLUSTER];

    if (!cpuperf_gts_hw_enabled())
        return;
    if (__atomic_exchange_n(&g_busy, 1u, __ATOMIC_ACQUIRE))
        return; /* another core is in the sweep */
    if (!g_ready) {
        tsens_gts_init(&g_gts); /* all_sites false: the nine sites of hardware runs b-hwprobe-1..3 and b-r4b-2 only */
        g_ready = true;
        cpuperf_gts_hw_started();
    }
    if (tsens_gts_step(&g_gts, &io, now_ms, GTS_SITES_PER_STEP, out)) {
        tsens_gts_publish(&g_gts_pub, &g_gts, out);
        cpuperf_gts_hw_round();
    }
    __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
}

#ifdef DBG_HOST
void cpuperf_gts_host_reset(void)
{
    g_ready = false;
    g_busy = 0;
    tsens_gts_init(&g_gts);
    __builtin_memset(&g_gts_pub, 0, sizeof g_gts_pub);
}
#endif
