/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* cpuperf_gts_host.h: the G-TS temperature sweep (tsens_gts.h) as one core-agnostic EL2 periodic-tick function, the ONLY producer of the G-TS carrier in the image.
 *
 * Why it is not on the debug core: a DARK boot (no host at power-on, the maintainer's normal unattended boot) never starts the debug core, so a sweep there leaves the guard
 * without a temperature, and the vCPU dead-man then drops every cluster to idx 0. The sweep is therefore driven from the EL2 tick, whichever boot it is.
 *
 * Hosting: cpuperf_gts_host_step touches no per-core state. It takes a try-lock (a second caller returns at once), reads at most GTS_SITES_PER_STEP words, publishes a
 * completed round through the seqlock carrier g_gts_pub and returns. It is called from three places, on every boot stage: cpuperf_probe_ui_tick (the main core's UI loop:
 * hold, menu, probe), cpuperf_svc_hook (the EL2 service core after launch, once per input poll and also while parked after the obhid claim) and, in a tick-host image
 * (CPUPERF_TICK_HOSTED, no service core), cpuperf_tick_hook, the CNTHP tick of every vCPU. The service core is temporary: the production goal is ALL cores to the guest OS
 * with EL2 working off interrupts.
 * EXIT PATH: the CNTHP call in cpuperf_tick_hook is already there; when the service core goes away it is the only caller left, with no change to this unit (the lock makes
 * concurrent ticks harmless; the cost of a tick is the step budget of GTS_SITES_PER_STEP 32-bit loads, one round per GTS_ROUND_MS).
 *
 * Loads only (G5: no store of any kind). Only the nine sites of tsens_site_proven are ever loaded: cpuperf_gts_pa_ok refuses every other address before the glue is called.
 * The glue (cpuperf_gts_hw.c; recorders in the host test) owns the load itself, the enable word and the first-sweep line.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC / thermal zone with EL2-backed registers), later a native Windows driver. */
#ifndef CPUPERF_GTS_HOST_H
#define CPUPERF_GTS_HOST_H

#include "types.h"

struct tsens_gts_pub;
/* The seqlock carrier the guard host (cpuperf_svc.c) consumes; written only by cpuperf_gts_host_step. */
extern struct tsens_gts_pub g_gts_pub;

/* One tick of the sweep at now_ms (a monotonic millisecond clock, the guard host's own). Does nothing while the sweep is off (cpuperf_gts_hw_enabled) or while another
 * caller is inside the sweep. The first time it runs with the sweep on it calls cpuperf_gts_hw_started once. */
void cpuperf_gts_host_step(u64 now_ms);

/* true only for the sample address of one of the nine sites that hardware runs read without a fault (tsens_site_proven). */
bool cpuperf_gts_pa_ok(u64 pa);

/* The glue, defined in cpuperf_gts_hw.c in the image and by recorders in the host test. */
/* One 32-bit load of pa (already checked by cpuperf_gts_pa_ok). 0: *val set; 1: synchronous fault; 2: an SError became pending during the access (sticky). */
int cpuperf_gts_hw_rd32(u64 pa, u32 *val);
/* The sweep switch: the mailbox word gts_enable (`cpuperf gts on|off`; 1 from the start in a CPUPERF_GTS_AUTO image). */
bool cpuperf_gts_hw_enabled(void);
/* The sweep begins (once per boot): the console line. */
void cpuperf_gts_hw_started(void);
/* A round was completed and published, by the calling core: the mailbox word gts_host (DBG_GTS_HOST_MAIN on the boot core, DBG_GTS_HOST_SVC elsewhere) names the core that
 * ran the latest round, so a debug read shows who sweeps now (the main core in hold/menu/probe, the service core after launch). */
void cpuperf_gts_hw_round(void);

#ifdef DBG_HOST
/* host tests only: back to the state of a fresh boot */
void cpuperf_gts_host_reset(void);
#endif

#endif
