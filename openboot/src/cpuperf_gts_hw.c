/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The hardware glue of the G-TS sweep (cpuperf_gts_host.h): a plain 32-bit device load of a proven site, the enable word and the first-sweep line. Loads only.
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC / thermal zone with EL2-backed registers), later a native Windows driver. */
#include "cpuperf_gts_host.h"
#include "arm_cpu_regs.h"
#include "dbg/dbg_main.h"
#include "el2_work.h"
#include "tsens_gts.h"
#include "utils.h"

#define ISR_A (1u << 8) /* ISR_EL1.A: an SError is pending */

/* This core has no guarded loader (the debug core's one survives a fault, a service core's vectors do not), so the nine sites are the whole safety of the load: the caller
 * passes only proven addresses. An SError that became pending during the load ends the reads like a fault; one that was already pending before it is not this load's. */
int cpuperf_gts_hw_rd32(u64 pa, u32 *val)
{
    u64 before = mrs(ISR_EL1) & ISR_A;

    *val = read32(pa);
    sysop("isb");
    if (!before && (mrs(ISR_EL1) & ISR_A))
        return 2;
    return 0;
}

bool cpuperf_gts_hw_enabled(void)
{
    return dbg_main_gts_enabled();
}

void cpuperf_gts_hw_started(void)
{
    printf("gts: first sweep starts now on the %s core, 9 proven sites (c0 0x210ee4000.. c1 0x211ee4000.. c2 0x212ee4000..), one round per %u ms\n", is_boot_cpu() ? "main" : "EL2 service",
           GTS_ROUND_MS);
}

void cpuperf_gts_hw_round(void)
{
#if CPUPERF_TICK_HOSTED
    dbg_main_gts_host(el2_work_gts_host(is_boot_cpu())); /* the boot core's UI loop before the launch, a vCPU's tick after it */
#else
    dbg_main_gts_host(is_boot_cpu() ? DBG_GTS_HOST_MAIN : DBG_GTS_HOST_SVC);
#endif
}
