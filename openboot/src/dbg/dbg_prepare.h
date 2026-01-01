/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Main-core side of the hand-over (spec 5.9 steps 2-3). */

#ifndef DBG_PREPARE_H
#define DBG_PREPARE_H

#include "dbg/dbg_mbox.h"
#include "types.h"

/* Power, PHY and register bases of the debug port (cfg->debug_port) into cfg: drd_base,
 * pipehandler_base, atc_base. 0 or -1. */
int dbg_usb_prepare(struct dbg_cfg *cfg);

/* The static DART tables for the DMA window at cfg->iova_base, and the port's DART programmed with
 * them: dart_base, dart_sid, dart_type into cfg. 0 or -1. */
int dbg_dart_setup(struct dbg_cfg *cfg);

/* dbg_prepare's result when the hold verdict is DARK: the region and mailbox are set up (the main core writes them all through the boot) but the debug
 * core is not started, its USB not prepared and nothing waits for it. */
#define DBG_PREPARE_DARK 1

/* Region check, mailbox fill, USB preparation and debug-core start. 0 when started or when debug mode is OFF, DBG_PREPARE_DARK (not started
 * on purpose, see hold_debug_core_action), -1 on a failure. */
int dbg_prepare(void);

/* A dark boot's debug core, started late (hold_ondemand.h; main core, from the main loop, once): takes the released core back (smp_reclaim_dbg), makes the hold verdict DEBUG, takes
 * the sideload window, patches the config page for a boot with a core (dbg_cpu, dbg_mpidr, dark, heap range, window) and runs the same start as dbg_prepare's. 0 when the core is up
 * (also when one already was), -1 on a refusal or a failure (dbg_prepare_why says which; the verdict is DEBUG once the core was taken back, whatever the start did). */
int dbg_prepare_late(void);

/* Why dbg_prepare failed (a line), and the screen/console report of it with cpu17's PMGR status and the handover record: main.c calls it once the UI is up. */
extern char dbg_prepare_why[160];
void dbg_prepare_show_failure(int rc);

/* Set by dbg_prepare once the region check passed and the region is zeroed: from then on the
 * mailbox may be written, whether or not the debug core started. */
extern bool dbg_region_accepted;

/* display_init and fb_init can move the framebuffer after dbg_prepare: hands the debug core the
 * one in cur_boot_args.video. */
void dbg_republish_fb(void);

#endif
