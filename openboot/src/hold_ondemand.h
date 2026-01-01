/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The on-demand debug hold: a debugusb VDM that arrives after a DARK verdict starts the debug core and makes the boot a debug hold (rules: hold_ondemand_core.h).
 *
 * The boot-time hold decides once, at uptime ~10 s: a USB bus reset from the M1 within HOLD_CONNECT_MS, or a debugusb record already in hpm0 0x4d, makes the verdict DEBUG;
 * otherwise DARK, the debug core stays in its reset state and the core is handed to the guest's pool (main.c). From the 2026-11-18 debug-link analysis, an M1 that attaches late
 * (a dirty attach, its kernel's UVDM probing first) misses the 1.5 s window, and its debugusb VDM, sent minutes later, then reached a boot nobody listened on.
 *
 * Now the main loop's read-only VDM watch (hpm_arm.c, reg 0x4d every HPM_POLL_MS) feeds the rules, and a debugusb record while the boot is DARK and its core was never started
 *   1. takes the core back (smp_reclaim_dbg), turns the verdict to DEBUG (autoboot off, `boot auto` works) and starts the core the way the boot-time hold does (dbg_prepare_late),
 *   2. proves the sideload window (sideload_window_verify) and posts the record to the native KIS service, which publishes the TADFU window,
 *   3. marks the boot stable for iBoot's error counter, as the boot-time hold does.
 * The M1's native KIS nodes appear as in a boot-time hold; the start runs in the main loop, outside the HPM poll, so a VDM that lands while the menu is busy waits in the register
 * (nothing here writes hpm0: no 4CC, no ack, no 0x18) and is found at the next pass. One attempt per boot; a session that is up is left alone (a later record goes to the native
 * service as before). A boot whose verdict was DEBUG, an object without a released core, and a launch that already started the core are not touched.
 */
#ifndef HOLD_ONDEMAND_H
#define HOLD_ONDEMAND_H

#include "hold_ondemand_core.h"
#include "types.h"

/* main.c, right after dbg_prepare (dbg_rc is its result): sets the watch up from the boot's verdict and says so on the console. */
void hold_ondemand_init(int dbg_rc);

/* hpm_arm.c's VDM poll, at each new reading of 0x4d: what hpm_vdm_step and hpm_vdm_tag said, and STATUS bit 0 of the same pass. Only notes a request. */
void hold_ondemand_vdm_seen(enum hpm_vdm_ev ev, const char *tag, bool plug);

/* The main loop, once a pass: a pending request starts the debug core (at most once a boot). Cheap when there is none. */
void hold_ondemand_service(void);

/* One console line for `hpm`: the state and the counters. Returns the length written (0 when max is 0). */
int hold_ondemand_show(char *buf, size_t max);

#endif
