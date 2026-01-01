/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The main core's side of the debug link (spec 5.9): main loop, mailbox commands, checkpoint, park. */

#ifndef DBG_MAIN_H
#define DBG_MAIN_H

#include "dbg/dbg_mbox.h"
#include "types.h"

struct exc_info;

/* Replaces the proxy loop: ui_tick, the mailbox, the checkpoint. Returns only when a `sideload image` has armed next_stage (and stopped the debug
 * core): openboot_main then runs its next-stage tail, the shutdowns and the jump to the relocation stub. */
void dbg_main_loop(void);

/* Runs the request the debug side posted, if any. */
void dbg_mbox_service(void);

/* Publishes the main core's pc, sp, fp and lr and bumps main_hb, so the debug side can tell a live
 * main core from a stuck one. */
void main_checkpoint(void);

/* The mailbox, or NULL until the DBG region is accepted: it may overlap live memory before that. */
volatile struct dbg_mbox *dbg_main_mbox(void);

/* One tick of the main core's heartbeat (mb->main_hb), for a command that waits on an event (cpuperf bias) so the debug core's stall check sees a live core. */
void dbg_main_heartbeat(void);

/* Writes the mailbox's main_stage (DBG_STAGE_*); nothing while the DBG region is not accepted. */
void dbg_main_set_stage(u32 stage);

/* Sets the mailbox's guest_off (the guest did SYSTEM_OFF); nothing while the DBG region is not accepted. Callable from any core. */
void dbg_main_set_guest_off(void);

/* The G-TS sweep switch of the mailbox (gts_enable) and its host marker (gts_host, DBG_GTS_HOST_*); callable from any core. Without the mailbox (the DBG region is not accepted) the
 * switch reads as the image's default: on in a CPUPERF_GTS_AUTO image, off otherwise, and the marker is not written. */
bool dbg_main_gts_enabled(void);
void dbg_main_gts_host(u32 host);
/* The guard-request words of the mailbox (guard_req, guard_ack; cpuperf_greq.h) for the guard's host; false, nothing set, while the DBG region is not accepted. Callable from any core. */
bool dbg_main_greq_words(u64 **req, u64 **ack);

/* One more WDT re-disarm made by the EL2 tick (mbox wdt_redisarm_tick); callable from any core, nothing without the mailbox. */
void dbg_main_wdt_redisarm_tick(void);

/* Publishes the fault frame, sets PARKED and waits for events forever (DC-16). */
void dbg_main_fault_park(struct exc_info *ctx) __attribute__((noreturn));

#endif
