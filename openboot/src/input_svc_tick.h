/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* INPUT_SVC=tick: the service work of the former EL2 service core (cpu16) runs from the per-vCPU EL2 tick instead. Every vCPU calls
 * input_svc_tick_run from its 10 ms tick. The run is never spun for and never queued:
 *   - gate: a run that started less than INPUT_SVC_TICK_PERIOD_US ago makes every other tick leave at once (counted: gated);
 *   - lock: one trylock; a vCPU that finds it held leaves (counted: busy), the next tick of any vCPU retries;
 *   - bound: at most INPUT_SVC_TICK_ROUNDS service rounds per run (each round is the old loop's round: at most 2 mailbox messages and 2
 *     DockChannel frames), then the vCPU returns to the guest; what is left waits for the next run (counted: bound);
 *   - time: the whole run is timed (tick.ticks_max/ticks_sum) and its start-to-start gap is the core block's gap_ticks_max. Nothing is
 *     compensated or hidden from the guest: the time is stolen from the vCPU that ticked.
 * Pure of the hardware: the clock and the work come through input_svc_ops, so the host tests link this file. */

#ifndef INPUT_SVC_TICK_H
#define INPUT_SVC_TICK_H

#include "input_ring.h"
#include "input_status.h"
#include "types.h"

/* Slack: the MTP DockChannel FIFO is 2 KiB (`fifo-size 0x800`), frames ~100-200 B at ~125 Hz for touch: 10-20 frames = 80-160 ms. The
 * tick is 10 ms on every vCPU (EL2_TICK_MS), so with 17 staggered vCPUs a run is possible every ~0.6 ms and with only vCPU0 every 10 ms.
 * A 2 ms period costs at most 500 runs/s in total and leaves 40 to 80 periods of slack; three rounds per run take up to 6 frames per
 * run, 600 per second even when only one vCPU ticks (touch needs ~125). */
#define INPUT_SVC_TICK_PERIOD_US 2000u
#define INPUT_SVC_TICK_ROUNDS 3u

enum { INPUT_SVC_TICK_RAN, INPUT_SVC_TICK_GATED, INPUT_SVC_TICK_BUSY };

struct input_svc_tick {
    u32 lock; /* 0 free, 1 held (trylock only) */
    u64 last; /* clock of the start of the last run, 0 = none yet */
};

struct input_svc_ops {
    u64 (*now)(void);            /* a monotonic tick count, never 0 */
    u32 (*round)(void *ctx);     /* one old-loop round of the MTP mailbox and DockChannel; nonzero when it found work */
    void (*late)(void *ctx);     /* what runs once per run after the rounds (the USBPT PHY-kick poll) */
    void *ctx;
};

/* One vCPU tick's go at the service run. Returns INPUT_SVC_TICK_RAN, _GATED or _BUSY. period_ticks is the gate in clock ticks. */
u32 input_svc_tick_run(struct input_svc_tick *t, struct input_status *s, const struct input_svc_ops *ops, u64 period_ticks);

/* The obhid claim of a tick image, taken on the claimant's own hvc (el2_obhid.c claim_wait). The caller has raised claim_req. With no core polling,
 * no host may exist to answer within 5 ms, so the claimant becomes the host for one take: it spins for the same try-lock a run takes (a running
 * round lasts well under a millisecond), then el2_obhid_claim_take under it and lets go. now is the counter, bound_ticks the 5 ms
 * (OBHID_CLAIM_SPIN_MS) in counter ticks. Returns 0 when the claim was taken, by this call or by a run that took it meanwhile; OBHID_CLAIM_BUSY
 * only after bound_ticks with the lock never won (or when another claimant withdrew the shared request), the request then withdrawn
 * (RAISED -> NONE) so that the runs go on servicing MTP. No print, no wfi. */
int input_svc_claim_inline(struct input_svc_tick *t, struct input_status *s, u64 (*now)(void), u64 bound_ticks);

#ifdef INPUT_SVC_TICK
#define INPUT_SVC_IS_TICK true
#else
#define INPUT_SVC_IS_TICK false
#endif

/* The service core a launch would start: input_pick_cpu in the `core` mode, none (-1) in the `tick` mode, where nothing is started or
 * withheld and the guest's list can reach the last core below the debug core. */
static inline int input_svc_pick_cpu(bool tick, int ncpus, int boot_idx, int dbg_idx, const bool *alive)
{
    return tick ? -1 : input_pick_cpu(ncpus, boot_idx, dbg_idx, alive);
}

#endif
