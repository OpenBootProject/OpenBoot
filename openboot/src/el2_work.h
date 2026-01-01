/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The EL2 work of the production image runs from one place, the per-vCPU CNTHP tick of whichever vCPU ticks (el2_guest.c tick()): el2_work_tick. No core of
 * its own hosts any of it (all-cores plan, task T1). In order, every call:
 *   1. cpuperf_tick_hook: the G-TS sweep, the dead-man judgement and, in a tick-host image, the gated try-locked guard/CPPC/fans step (cpuperf_hooks.h);
 *   2. el2_input_svc_tick (INPUT_SVC=tick): the gated try-locked MTP rounds and the USBPT PHY-kick poll;
 *   3. wdt_tick_check (tick-hosted images): the 1 Hz re-disarm of a still-armed SoC watchdog, in every boot (no debug core is needed for it).
 *   4. el2_tick_status_tick (TICK_STATUS=1 test builds): the 10 s status line into the lifeline ring;
 *   5. el2_con_relay_tick (TICK_CONSOLE=1): the TX-only relay of the lifeline ring to native ch-0 while the port is latched native (all-cores plan T10).
 *   8. wlan_boot_poll (WLAN_BOOT=1): the N1 diagnostics poll after the firmware hand-over (wlan_boot.h), time-gated, try-locked, read-only.
 * Each part takes its own gate and try-lock; this function holds no lock, prints nothing, waits for nothing and spins on nothing. A service-core image
 * (INPUT_SVC=core, CPUPERF_HOST=svc) keeps today's hosts: only item 1's dead-man runs here, items 2 and 3 are absent. An image with neither CPUPERF_GUARD nor
 * INPUT_SVC=tick has nothing to run, and el2_work_tick is then a macro that evaluates nothing. */
#ifndef EL2_WORK_H
#define EL2_WORK_H

#include "cpuperf_hooks.h"
#include "types.h"

#if defined(INPUT_SVC_TICK) || (defined(CPUPERF_GUARD) && CPUPERF_TICK_HOSTED)
#define EL2_WORK_TICK_HOSTED 1
#else
#define EL2_WORK_TICK_HOSTED 0
#endif

#if defined(CPUPERF_GUARD) || EL2_WORK_TICK_HOSTED
/* now_us: the counter in microseconds, read by the caller (the tick) */
void el2_work_tick(u64 now_us);
/* the same work for the launch helper (a guest core that serves until it becomes a vCPU): its time is counted in its own row of the latency counters (el2_lat.h) */
void el2_work_tick_helper(u64 now_us);

/* The value of the mailbox word gts_host for a G-TS round published by the calling core: DBG_GTS_HOST_TICK once any vCPU has entered el2_work_tick (every round
 * after the launch comes from there), else DBG_GTS_HOST_MAIN on the boot core (hold, menu, probe), else DBG_GTS_HOST_SVC. */
u32 el2_work_gts_host(bool boot_cpu);
#else
#define el2_work_tick(now_us) ((void)0)
#define el2_work_tick_helper(now_us) ((void)0)
#endif

#endif
