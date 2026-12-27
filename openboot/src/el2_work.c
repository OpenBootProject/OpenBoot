/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "el2_work.h"
#include "dbg/dbg_mbox.h"
#ifdef INPUT_SVC_TICK
#include "el2_input_svc.h"
#endif
#if EL2_WORK_TICK_HOSTED
#include "wdt.h"
#endif
#ifdef TICK_CONSOLE
#include "el2_con_relay.h"
#endif
#ifdef TICK_STATUS
#include "el2_tick_status.h"
#endif
#ifdef CRUMB_FOLLOW
#include "el2_crumb_follow.h"
#endif
#include "el2_lat.h"
#if defined(TB_SVC_PWR) && !defined(DBG_HOST)
#include "tbsvc/tbsvc_hpm_el2.h"
#endif
#ifndef DBG_HOST
#include "dbg/dbg_config.h" /* MEMDVFS */
#endif
#include "memdvfs.h"
#ifndef DBG_HOST
#include "../build/build_cfg.h" /* RELEASE */
#include "dbg/dbg_config.h"     /* PMP_M5C */
#if defined(PMP_M5C) && !defined(RELEASE)
#include "soc/t6050/pmp_m5c.h"
#define EL2_WORK_PMP_SVC 1
#endif
#endif
#ifndef DBG_HOST
#include "smp.h"
#include "utils.h"
#ifdef WLAN_BOOT
#include "wlan_boot.h"
#endif
#ifdef SMC_TELEM
#include "el2_floor_lease.h"
#endif
#endif

/* without CPUPERF_GUARD and INPUT_SVC=tick el2_work.h makes el2_work_tick a macro and this unit is empty */
#if defined(CPUPERF_GUARD) || EL2_WORK_TICK_HOSTED

static u32 g_live; /* 1 once any vCPU has entered el2_work_tick */

u32 el2_work_gts_host(bool boot_cpu)
{
    if (__atomic_load_n(&g_live, __ATOMIC_RELAXED))
        return DBG_GTS_HOST_TICK;
    return boot_cpu ? DBG_GTS_HOST_MAIN : DBG_GTS_HOST_SVC;
}

static void work_body(u64 now_us)
{
    if (!__atomic_load_n(&g_live, __ATOMIC_RELAXED))
        __atomic_store_n(&g_live, 1, __ATOMIC_RELAXED); /* before item 1: a round it publishes is a tick's */
    cpuperf_tick_hook();
#ifdef INPUT_SVC_TICK
    el2_input_svc_tick();
#endif
#if EL2_WORK_TICK_HOSTED
    wdt_tick_check(now_us / 1000);
#endif
#if defined(SMC_TELEM) && !defined(DBG_HOST)
    el2_floor_lease_tick(now_us / 1000); /* 10. SMC_TELEM=1: the GPU clock-floor lease (floor_lease.h); one load unless the driver has registered */
#endif
#if defined(TB_SVC_PWR) && !defined(DBG_HOST)
    tbsvc_hpm_el2_work(); /* 9. TB_SVC_PWR=1: the visits of the HPM jobs (SPMI transfers of ENABLE / DISABLE / SERVICE, a few register accesses each; tbsvc_hpm_el2.c) */
#endif
    memdvfs_tick(now_us / 1000); /* 7. MEMDVFS=1: the load-following CLPC floor (memdvfs.h); nothing without the flag */
#if defined(WLAN_BOOT) && !defined(DBG_HOST)
    wlan_boot_poll(now_us); /* 8. WLAN_BOOT=1: the N1 diagnostics poll (wlan_boot.h): a time gate, a try-lock, read-only; nothing before the hand-over */
#endif
#ifdef EL2_WORK_PMP_SVC
    pmp_svc_tick(now_us / 1000); /* 6. the standing PMP service of a PMP start image (dbg_main.c): gate, try-lock, bounded */
#endif
#ifdef TICK_STATUS
    el2_tick_status_tick(now_us / 1000);
#endif
#ifdef CRUMB_FOLLOW
    el2_crumb_follow_tick(now_us / 1000);
#endif
#ifdef TICK_CONSOLE
    el2_con_relay_tick();
#endif
    (void)now_us;
}

/* each call timed: the cost of the tick's work is the one number that says whether 18 vCPUs and a 10 ms tick leave the guest its time (all-cores plan T5, Review Focus 5) */
static void work_timed(u64 now_us, u32 row)
{
#ifndef DBG_HOST
    u64 t0 = get_ticks();

    work_body(now_us);
    el2_lat_note(&el2_lat_rows[row < EL2_LAT_ROWS ? row : EL2_LAT_HELPER_ROW].work, ticks_to_usecs(get_ticks() - t0));
#else
    (void)row;
    work_body(now_us);
#endif
}

void el2_work_tick(u64 now_us)
{
#ifndef DBG_HOST
    work_timed(now_us, (u32)smp_id());
#else
    work_timed(now_us, 0);
#endif
}

void el2_work_tick_helper(u64 now_us)
{
    work_timed(now_us, EL2_LAT_HELPER_ROW);
}

#ifdef DBG_HOST
void el2_work_reset(void)
{
    g_live = 0;
}
#endif

#endif
