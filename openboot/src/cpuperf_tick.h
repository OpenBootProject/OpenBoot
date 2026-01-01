/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The runtime of the CPU performance work hosted on the per-vCPU EL2 tick, and the dead-man judged by whichever vCPU ticks
 * (design.md section 26, task B8-TICK). Pure: types.h and the cpuperf headers only; reads no clock (now is an argument), touches
 * no MMIO of its own (every PSC access goes through the policy's struct psc_io, every SMC word through the engine), no printf,
 * no floating point. Cross-core order uses __atomic builtins only (rules R1-R5 in cpuperf_policy.h).
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a
 * native Windows driver.
 *
 * Two hosts of one state (struct cpuperf_svc):
 *   svc host   the EL2 service core calls cpuperf_svc_poll once per input_poll_once (cpuperf_svc_hook); every vCPU tick only
 *              judges the dead-man (cpuperf_tick_run with tick_host false).
 *   tick host  (CPUPERF_TICK_HOSTED) no service core is needed: every vCPU tick judges the dead-man and then tries the step
 *              (cpuperf_tick_run with tick_host true); cpuperf_svc_hook is an empty inline (cpuperf_hooks.h).
 * The step: a gate (no step started less than CPUPERF_TICK_GATE_US ago), one try-lock (ACQUIRE exchange; a held lock is BUSY,
 * nothing waits), the gate again under the lock, the stamp, exactly one cpuperf_svc_poll (one engine action of the guard
 * round, at most one guard_step, one PSC sequencer action, one publish), the RELEASE store of the lock.
 * The dead-man: no completed guard round (struct cpuperf_svc round_ok_ms) for more than CPUPERF_DEADMAN_MS. Judged outside
 * the lock (a vCPU stuck inside the step must not stop it), claimed by one compare-and-swap per CPUPERF_TICK_JUDGE_MS, then
 * cpuperf_deadman unchanged (latch, fence, index 0 for each cluster of the dead-man mask). */
#ifndef CPUPERF_TICK_H
#define CPUPERF_TICK_H

#include "types.h"
#include "cpuperf_policy.h"
#include "cpuperf_svc.h"

/* The host switch (design.md 26.6): this stream's CPUPERF_HOST=tick (build/dbg_cfg.h CPUPERF_TICK_HOST) or the svc-tick
 * branch's INPUT_SVC=tick (-DINPUT_SVC_TICK=1). Include dbg/dbg_config.h first in firmware code. */
#if defined(CPUPERF_TICK_HOST) || defined(INPUT_SVC_TICK)
#define CPUPERF_TICK_HOSTED 1
#else
#define CPUPERF_TICK_HOSTED 0
#endif

#define CPUPERF_TICK_GATE_US 2000u /* design value (26.2 T1-b): at most 500 steps per second over all vCPUs */
#define CPUPERF_TICK_JUDGE_MS 10u  /* one judging vCPU per EL2 tick period (EL2_TICK_MS) */

enum { CPUPERF_TICK_RAN, CPUPERF_TICK_GATED, CPUPERF_TICK_BUSY, CPUPERF_TICK_OFF };

struct cpuperf_tick {
    u32 lock;       /* 0 free, 1 held: taken only by an ACQUIRE exchange, freed only by a RELEASE store (rule R2) */
    u64 last_us;    /* clock of the start of the last step, 0 none; written by the lock holder, read by the gate (relaxed) */
    u64 judge_ms;   /* clock of the last claimed judgement, 0 none; changed only by compare-and-swap (rule R5) */
    u32 notes_lock; /* the deferred-console-notes drain: 0 free, 1 a drainer runs; try-lock only, never a wait (owner review 2026-11-15) */
    u32 runs, gated, busy, judged; /* counters, __atomic relaxed */
};

/* All zero: unlocked, no step, no judgement. */
void cpuperf_tick_init(struct cpuperf_tick *t);

/* One vCPU's go at the step. CPUPERF_TICK_OFF (nothing touched, not counted) unless owner = CPUPERF_OWNER_SVC; GATED when a
 * step started less than CPUPERF_TICK_GATE_US before now_us (signed: a start stamped after this vCPU's clock read also
 * closes it), before and again after taking the lock; BUSY when the lock is held; else RAN: last_us = now_us, one
 * cpuperf_svc_poll(s, now_us / 1000), the lock released. */
u32 cpuperf_tick_step(struct cpuperf_tick *t, struct cpuperf_svc *s, u64 now_us);

/* The dead-man judgement of one vCPU tick, both hosts, no lock. false (no PSC access) unless owner = CPUPERF_OWNER_SVC,
 * the policy's dead-man mask is not 0, now_ms - round_ok_ms > CPUPERF_DEADMAN_MS (a round at or after now_ms is fresh), no
 * judgement was claimed in the CPUPERF_TICK_JUDGE_MS before now_ms (signed, as the gate) and this vCPU's compare-and-swap of
 * judge_ms wins. Then cpuperf_deadman(pol, now_ms, round_ok_ms) and its result. */
bool cpuperf_tick_deadman(struct cpuperf_tick *t, struct cpuperf_svc *s, u64 now_ms);

/* The park-path drop (design.md 26.4 correction, task B8-TICK-fix1): paths after the hand-over on which no vCPU ticks again
 * (el2_fatal and guest_reset_hold through fatal_latch_or_park and halt_park, the NVMe S1-dead wfe loop, nvme_s1_halt). With
 * tick_host false (the service core still runs and judges) nothing happens and false is returned. With tick_host true and
 * owner = CPUPERF_OWNER_SVC and a non-empty dead-man mask: cpuperf_deadman as if the window had elapsed (latch, fence,
 * psc_begin idx 0 for every cluster of the mask; no print, no wait, no lock, no spin; a BUSY cluster is retried on the next
 * call), true. Idempotent; safe from any number of parking cores and while another vCPU holds the step lock. */
bool cpuperf_tick_park(struct cpuperf_svc *s, bool tick_host);

/* One vCPU tick: the judgement first (*dropped, may be NULL), then, only when tick_host, the step. Returns the step's result,
 * CPUPERF_TICK_OFF in the svc host. */
u32 cpuperf_tick_run(struct cpuperf_tick *t, struct cpuperf_svc *s, bool tick_host, u64 now_us, bool *dropped);

/* After cpuperf_tick_run, on every vCPU (owner review 2026-11-15): a RAN step (the step lock is already released when
 * cpuperf_tick_step returns - never print inside it) drains the deferred console notes (cpuperf_notes_drain: policy
 * events, guard transitions/steps, fan switches/targets), one drainer at a time: t->notes_lock is a try-lock, and the
 * console itself is admitted by cpuperf_notes_admit (a try-lock: the drain's printfs could spin on a console lock a
 * hung core holds, so the drain never starts without it). No wait, no sleep anywhere: a busy drainer or a busy console
 * keeps every record for the next RAN step. Returns true when it drained. GATED/BUSY/OFF: nothing. */
bool cpuperf_tick_after(struct cpuperf_tick *t, u32 rc);

#endif
