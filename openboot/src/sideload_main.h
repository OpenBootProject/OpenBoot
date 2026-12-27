/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The main core's side of sideloading (sideload.h has the checks, dbg_sideload.c the data path, docs/debug-channel.md the trust model and the
 * hardware recipe): the window, the two monitor commands and the stop of the debug core. Main-core code, the boundary check exempts it.
 */

#ifndef SIDELOAD_MAIN_H
#define SIDELOAD_MAIN_H

#include "dbg/dbg_mbox.h"
#include "sideload.h"
#include "sideload_fault.h"
#include "sideload_rec.h"
#include "types.h"

/* Takes the window from the heap when the hold verdict is DEBUG (a host is present, the debug core will run): before dbg_prepare, which hands its
 * base and size to the debug core in the mailbox. Nothing otherwise: no host, no window. */
void sideload_window_init(void);
/* The window's base and size, 0, 0 when there is none. */
void sideload_window_get(u64 *base, u64 *size);
/* After dbg_prepare started the debug core (it asked for the proof of every page of the block, dbg_mbox.h DBG_SLV_*): waits for the core's answer, which is the longest
 * run of pages it can write, takes that as the window, or another heap block when the run is shorter than a full object (sl_verify_step), and prints the window it ends
 * with. Nothing without a window. */
void sideload_window_verify(void);

/* `sideload fd`: validates the bytes the host pushed (the FD package or a bare FD) and, unless the check-only flag is set, copies the FD to its
 * address. Returns 1 when the FD is staged and the caller launches it, 0 when only checked (msg says what would happen), < 0 when refused (msg says
 * why); msg is one line for the reply. *plan is the FD's plan when it returns 1. */
int sideload_fd_stage(const struct dbg_mbox_req *r, char *msg, u32 max, struct sl_fd_plan *plan);

/* `sideload image`: validates the image, builds the handover (the relocation stub, the zeroed tail) and arms next_stage. Returns 1 when armed (the
 * caller answers, then calls sideload_stop_debug_core, and dbg_main_loop returns to openboot_main which does the rest), 0 when only checked, < 0
 * when refused. */
int sideload_image_stage(const struct dbg_mbox_req *r, char *msg, u32 max);

/* The debug core down for the handover: it drains what it owes the host, halts the USB controller and powers itself down (dbg_core.c handover_pass,
 * the mailbox's sl_handover). true when it is off, or was never up; false when it did not halt in time: the handover is aborted and the core has
 * brought its link back (the host enumerates again). */
bool sideload_stop_debug_core(void);

/* The handover's stages (sideload_fault.h): sideload_stage prints `sideload: stage N <name>` and remembers N; only a handover that began with SL_ST_QUIESCE announces
 * the later ones. sideload_stage_end: the handover was abandoned. sideload_fault_halt: a fault in a stage (the exception handler, DC-16 style): draws the panel with the
 * stage, ESR, FAR, ELR and registers, prints it, and halts this core for good instead of rebooting. */
void sideload_stage(u32 stage);
void sideload_stage_end(void);
u32 sideload_stage_now(void);
void sideload_fault_halt(u64 *regs, u64 spsr, u64 elr, u64 esr, u64 far) __attribute__((noreturn));
#ifdef OB_FAULT_PANEL
void boot_fault_halt(u64 *regs, u64 spsr, u64 elr, u64 esr, u64 far) __attribute__((noreturn));
#endif

/* The old image, after the debug core and the host xHCIs are down, before the jump: the MTP coprocessor's shutdown handshake (ui_mtp_handover), then the handover record in
 * the tail of the boot-args page (sideload_rec.h) for the new image, and one console line with what was found. xhci is usb_raw_quiesce_all's result. */
void sideload_handover_agents(int xhci);
/* The new image, early in openboot_main: is there a handover record? Says on the console what the previous image left and tells the MTP driver; clears the record. */
void sideload_inherit_init(void);
/* dbg_prepare: how to start the debug core on cpu: 1 from the previous image's park (the core starts from its slot: smp_set_parked is set), 0 a cold start, -1 the
 * previous image left the core in a state no start brings back (*why: a line for the screen). */
int sideload_debug_core_start(int cpu, char *why, u32 max);
/* dbgcore=give: quiesce the debug core and park it in its slot (the sideload handshake without the handover record). SL_PARK_OK: the park routine's magic is in the slot. SL_PARK_REFUSED:
 * nothing parked, the debug core runs its runtime again (the monitor stays). SL_PARK_LOST: the core was told to park and the park is not undone (parked, or unconfirmed and not back): the
 * monitor is gone until the next reboot. SL_PARK_SERROR: nothing parked, the monitor runs on: it published a pending SError (mailbox serror_seen) in its HALTED state, after the halt and
 * before the slot staging and the GO the give reads it again and refuses — a restart would take the pending error in exception_initialize (A unmasked). */
enum { SL_PARK_OK, SL_PARK_REFUSED, SL_PARK_LOST, SL_PARK_SERROR };
int sideload_park_debug_core(int cpu);
/* One line for the screen: what the handover record said (or that there is none). */
void sideload_summary(char *buf, u32 max);
/* This image was sideloaded (a record was found): the debug core belonged to the previous image. */
bool sideload_inherited(void);
/* This image was sideloaded by a debug-hold session (sl_rec_debug_hold): its hold verdict is DEBUG without the detection window (dbg_hold.c). */
bool sideload_hold_inherited(void);
/* The previous image served this port over the native KIS (sl_rec_native): this image's debug core starts without the gadget (dbg_prepare) and publishes its own window. */
bool sideload_native_inherited(void);

#endif
