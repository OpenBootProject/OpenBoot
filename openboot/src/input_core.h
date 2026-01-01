/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The built-in input core: the launch settles the MTP driver for a bounded time, then a second EL2 core services it while the guest
 * runs: one poll round every INPUT_POLL_US, waited out in wfi on the core's own CNTHP deadline (or by spinning if the wake came late
 * in the trial rounds). input_poll_once is the round on its own, for whoever owns the driver next. */

#ifndef INPUT_CORE_H
#define INPUT_CORE_H

#include "types.h"

/* Main core, before the launch's FD clean. Ticks the driver until input_settle_verdict says done or failed (or limit_ms passed), then
 * cuts the trackpad load and prints one `input: settled in ...` line. Returns the settle time in ms. service (may be NULL) runs once per pass of
 * the wait: the boot core's duty to a coprocessor the guest's tick does not serve yet. */
u32 input_settle(u32 limit_ms, void (*service)(void));

/* The core that would run the input loop: the highest started core below the debug core, never the boot core; -1 if none. Pure of the
 * launch state, so a guest CPU list built earlier can exclude it. */
int input_core_cpu(void);

/* Main core, after the `uefi: edid` line. Starts the loop on that core if this is an EL1 launch, the driver is in RUN and the core is
 * idle, and waits INPUT_HANDOVER_MS for it to take the call. Returns the cpu, or -1 if nothing was started or the core did not
 * answer in time (the state then stays STARTING and the core writes SERVICED itself if it starts late). Prints one `input:` line;
 * the main core touches no driver state after the call. */
int input_handover(bool el1_launch);

/* The input core's entry (input_loop.c). Never returns, prints nothing. It masks every exception, points VBAR_EL2 at input_vectors,
 * sets the state SERVICED and runs INPUT_IDLE_TRIALS rounds of input_poll_once with a wfi wait, whose longest gap picks the wait it
 * uses from then on (core.idle_mode). */
u64 input_core_main(u64 status, u64 a1, u64 a2, u64 a3) __attribute__((noreturn));

struct input_status;
/* One service round for a single owner at a time: ui_mtp_service on the current clock, the command ring, the heartbeat, and the core
 * block's accounting (gap_ticks and wakes describe the wait that came before this round). It does not wait. Any core may call it, but
 * never two at once. */
void input_poll_once(struct input_status *s, u64 gap_ticks, u32 wakes);

#endif
