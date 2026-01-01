/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The two runtime hooks of the CPU performance work (design D§3, D§5.5, design.md section 26; , task B8-TICK).
 * Without CPUPERF_GUARD both are empty static inlines, so the default image calls nothing; with CPUPERF_GUARD=1 they are
 * defined in cpuperf_boot.c, except cpuperf_svc_hook in a tick-host image (CPUPERF_TICK_HOSTED), where it stays the empty
 * inline: the service core, if one still runs, never touches the state.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a native
 * Windows driver.
 *
 *   cpuperf_svc_hook   svc host: the EL2 service core, once per input_poll_once (after el2_usbpt_kick_poll): one acquire load of
 *                      the owner while the boot core still owns the state, else one cpuperf_svc_poll (no spin, no wait).
 *   cpuperf_tick_hook  every vCPU's tick(), both hosts: in a tick-host G-TS image first one cpuperf_gts_host_step (the CNTHP caller of the sweep; the try-lock
 *                      makes it cheap), then one acquire load of the owner while the boot core still owns the state;
 *                      else the dead-man judgement (no completed guard round for 5 s; cpuperf_tick_deadman) and, in the tick
 *                      host, one go at the gated, try-locked step (cpuperf_tick_step). No spin, no wait. */
#ifndef CPUPERF_HOOKS_H
#define CPUPERF_HOOKS_H

#include "dbg/dbg_config.h"
#include "types.h"
#ifdef CPUPERF_GUARD
#include "cpuperf_tick.h" /* CPUPERF_TICK_HOSTED; a default image includes nothing more than before */
#endif

#if defined(CPUPERF_GUARD) && !CPUPERF_TICK_HOSTED
void cpuperf_svc_hook(void);
#else
static inline void cpuperf_svc_hook(void)
{
}
#endif

#ifdef CPUPERF_GUARD
void cpuperf_tick_hook(void);
#else
static inline void cpuperf_tick_hook(void)
{
}
#endif

/* cpuperf_park_hook: every path after the hand-over on which no vCPU ticks again (design.md 26.4 correction): bounded, no print,
 * no wait; in a tick-host image it latches the dead-man and drops every raised cluster to idx 0 (cpuperf_tick_park). In a
 * service-core image it does nothing (that core keeps judging), so there it is the same empty inline as without CPUPERF_GUARD:
 * a write-class object such as nvme_s1.o, which calls it, then stays byte-identical to the one built without the CPU work
 * (tools/install/write-path-identity.sh). */
#if defined(CPUPERF_GUARD) && CPUPERF_TICK_HOSTED
void cpuperf_park_hook(void);
#else
static inline void cpuperf_park_hook(void)
{
}
#endif

#endif
