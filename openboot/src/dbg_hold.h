/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The debug hold (design B1-B3, KIS hold): right after pmgr_init the m1n1 proxy's CDC gadget comes up on usb-drd0 as a detector. A host that
 * enumerates it (a bus reset within HOLD_CONNECT_MS) makes the verdict DEBUG: the gadget is torn down, the debug core starts with its KIS channel
 * and the boot stays in the debug main loop, no autoboot, before any NVMe command. No host in the window: DARK, the boot goes on as configured.
 * The verdict rules are the pure hold_decide.c; this file is the device side. OB_HOLD=0 builds do none of it: the verdict is DARK and the
 * USB controller is not touched.
 */

#ifndef DBG_HOLD_H
#define DBG_HOLD_H

#include "hold_decide.h"
#include "types.h"

/* The resume flags of the old m1n1-proxy hold flow (its resume request is gone). boot_policy.c and fd_embed.c still read them; nothing produces them now. */
#define OB_RESUME_NO_AUTOBOOT      1u
#define OB_RESUME_FD_STAGED        2u
#define OB_RESUME_TARGET_REMOVABLE 4u
#define OB_RESUME_MENU             8u

/* OB_HOLD=0: HOLD_DARK, no USB access. Prints one `hold:` line. The gadget is always torn down before this returns. */
enum hold_verdict dbg_hold_detect(void);

/* The one-line record of the last dbg_hold_detect (`hold: verdict=.. mode=.. hpm0_status=.. vdm=.. usbrst=.. reset_ms=.. hs=.. gadget=.. why=..`), kept for the debug core's `info`. */
const char *dbg_hold_summary(void);

/* The hold's cfg and diag lines (newline separated, at most 3071 bytes), kept for the debug mailbox (hold_log): the lifeline ring laps them. */
const char *dbg_hold_log(void);

/* The record above on the Logs page: called after the menu is up, because ui_model_init clears the log the detector wrote into. */
void dbg_hold_show(void);

extern enum hold_verdict hold_verdict; /* set once by dbg_hold_detect */

#endif
