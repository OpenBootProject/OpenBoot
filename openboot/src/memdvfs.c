/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See memdvfs.h. */
#ifndef DBG_HOST
#include "dbg/dbg_config.h" /* MEMDVFS */
#endif
#include "memdvfs.h"

u32 memdvfs_floor_of(u32 level)
{
    return level >= 2 ? MEMDVFS_FLOOR_BUSY : level == 1 ? MEMDVFS_FLOOR_MID : MEMDVFS_FLOOR_IDLE;
}

u32 memdvfs_level_of(u32 running, u32 p_running)
{
    return running >= 2 || p_running >= 1 ? 2 : running;
}

u32 memdvfs_step(u32 level, u32 want_in, u64 now_ms, u64 *hold_ms)
{
    u32 want = want_in >= 2 ? 2 : want_in;

    if (want >= level) { /* up at once; at the wanted level the quiet second starts over */
        *hold_ms = now_ms + MEMDVFS_HOLD_MS;
        return want;
    }
    if (now_ms < *hold_ms)
        return level;
    *hold_ms = now_ms + MEMDVFS_HOLD_MS;
    return level - 1;
}

u32 memdvfs_gpu_running(u32 running, u32 gpu_irqs)
{
    return gpu_irqs >= MEMDVFS_GPU_IRQS && running < 2 ? 2 : running;
}

volatile u32 memdvfs_gpu_irq_count;

#if defined(MEMDVFS) && !defined(DBG_HOST)
#include "adt.h"
#include "soc/t6050/cpuperf_t6050.h"
#include "devident.h"
#include "el2_vcpu.h"
#include "iodev.h"
#include "lifeline.h"
#include "quirk_ids.h"
#include "smp.h"
#include "utils.h"

_Static_assert(MAX_CPUS <= 32, "g_pmask holds one bit per CPU");
static u32 g_live;
static u32 g_pmask; /* bit n: vCPU n is a P core (ADT /cpus/cpun cluster-id names a cluster with is_p); set once by memdvfs_boot before g_live */
static u64 g_due_ms, g_hold_ms;
static u32 g_level = 2, g_ups, g_downs;
#ifdef MEMDVFS_GPU
static u32 g_gpu_irqs_seen;
#endif
#ifdef TICK_STATUS
static u64 g_line_ms;
#endif

/* The P cores by the ADT, the way el2_cppc.c maps a CPU to its cluster. A CPU without a cluster-id is not a P core (the floor then follows the vCPU count alone). */
static u32 p_cpu_mask(void)
{
    u32 m = 0;

    for (u32 i = 0; adt && i < MAX_CPUS; i++) {
        char path[24];
        u32 id = 0;
        int node;

        snprintf(path, sizeof path, "/cpus/cpu%u", i);
        node = adt_path_offset(adt, path);
        if (node >= 0 && ADT_GETPROP(adt, node, "cluster-id", &id) >= 0 && id < CPUPERF_NCLUSTERS && cpuperf_t6050[id].is_p)
            m |= 1u << i;
    }
    return m;
}

void memdvfs_boot(void)
{
    if (!quirk_on(QUIRK_PMC_DVFS_VOTER) || __atomic_load_n(&g_live, __ATOMIC_RELAXED))
        return;
    g_pmask = p_cpu_mask();
    /* the vote first, then the voters: the PMC never resolves a rail from an enabled CLPC voter with no vote in it */
    write32(MEMDVFS_PMC_CLPC_FLOOR, MEMDVFS_FLOOR_BUSY);
    set32(MEMDVFS_PMC_EN_DCS, MEMDVFS_VOTERS);
    set32(MEMDVFS_PMC_EN_SOC, MEMDVFS_VOTERS);
    printf("memdvfs: floor 0x%08x, voters dcs=0x%08x soc=0x%08x, state dcs=0x%08x soc=0x%08x, P cpus 0x%08x\n", read32(MEMDVFS_PMC_CLPC_FLOOR),
           read32(MEMDVFS_PMC_EN_DCS), read32(MEMDVFS_PMC_EN_SOC), read32(MEMDVFS_PMC_STATE_DCS), read32(MEMDVFS_PMC_STATE_SOC), g_pmask);
    __atomic_store_n(&g_live, 1, __ATOMIC_RELEASE);
}

void memdvfs_stop(void)
{
    if (__atomic_exchange_n(&g_live, 0, __ATOMIC_ACQ_REL))
        write32(MEMDVFS_PMC_CLPC_FLOOR, MEMDVFS_FLOOR_BUSY);
}

void memdvfs_tick(u64 now_ms)
{
    u64 due = __atomic_load_n(&g_due_ms, __ATOMIC_RELAXED);
    u32 running = 0, p_running = 0, level;

    if (!__atomic_load_n(&g_live, __ATOMIC_ACQUIRE) || now_ms < due ||
        !__atomic_compare_exchange_n(&g_due_ms, &due, now_ms + MEMDVFS_PERIOD_MS, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return; /* the one vCPU that took this period goes on: nothing below is shared with another */
    for (int i = 0; i < MAX_CPUS; i++) { /* the live run state: the summary rows are snapshots and lag (run memdvfs-pol1 saw 1 of 17) */
        const struct el2_vcpu *v = el2_vcpu_ptr[i];

        if (v && __atomic_load_n(&v->run, __ATOMIC_RELAXED) == EL2_VCPU_ON) {
            running++;
            p_running += (g_pmask >> i) & 1u;
        }
    }
#ifdef MEMDVFS_GPU
    {
        const u32 c = __atomic_load_n(&memdvfs_gpu_irq_count, __ATOMIC_RELAXED);

        running = memdvfs_gpu_running(running, c - g_gpu_irqs_seen);
        g_gpu_irqs_seen = c;
    }
#endif
    level = memdvfs_step(g_level, memdvfs_level_of(running, p_running), now_ms, &g_hold_ms);
    if (level != g_level) {
        if (level > g_level)
            g_ups++;
        else
            g_downs++;
        g_level = level;
        write32(MEMDVFS_PMC_CLPC_FLOOR, memdvfs_floor_of(level));
    }
#ifdef TICK_STATUS
    if (now_ms >= g_line_ms) { /* test builds: one line every 2 s into the ring */
        char line[200];
        int n = snprintf(line, sizeof line - 1, "memdvfs: t=%lu run=%u p=%u level=%u floor=0x%08x ups=%u downs=%u state dcs=0x%08x soc=0x%08x", now_ms,
                         running, p_running, g_level, read32(MEMDVFS_PMC_CLPC_FLOOR), g_ups, g_downs, read32(MEMDVFS_PMC_STATE_DCS),
                         read32(MEMDVFS_PMC_STATE_SOC));

        g_line_ms = now_ms + 2000;
        if (n > 0 && n < (int)sizeof line - 1) {
            line[n] = '\n';
            if (iodev_console_trylock()) {
                lifeline_log_write(line, (size_t)n + 1);
                iodev_console_unlock();
            }
        }
    }
#endif
}
#endif
