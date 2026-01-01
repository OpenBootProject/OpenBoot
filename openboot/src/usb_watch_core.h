/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The pure half of usb_watch.c: the debug core's USB and link counters as the main loop sees them, and when a console line is due. The stuck states of the
 * debug link (the host sees the device leave the bus, or stays enumerated while the monitor goes silent) leave no trace on the console unless these are
 * printed: the counters of dbg_dwc3 (restarts, the re-enumeration restarts, endpoint commands that timed out in a row, event-ring overflows, recoveries,
 * disconnects, bus resets) and the last link state.
 */
#ifndef USB_WATCH_CORE_H
#define USB_WATCH_CORE_H

#include "stdbool.h"
#include "types.h"

struct usb_snap {
    u32 configured; /* a SET_CONFIGURATION is live */
    u32 restarts;   /* dwc3 RUN_STOP restarts, every cause */
    u32 reenum;     /* the bounded re-enumerations of dwc3_watchdog (reenum_tick): restarts started by it */
    u32 cmd_fail;   /* endpoint commands that timed out in a row */
    u32 lost;       /* event-ring overflows: events the core dropped */
    u32 recoveries;
    u32 disconnects;
    u32 resets;     /* bus resets */
    u32 link;       /* the link state at the last link-state event (DWC3_LINK_STATE_*) */
    u32 events;     /* every event handled: not printed, a busy link changes it all the time */
};

#define USB_WATCH_MIN_MS 1000 /* a console line is never closer than this to the last one; a pending change waits for its turn */

struct usb_watch {
    struct usb_snap shown; /* what the last line (or the first reading) said */
    bool have;
    u32 last_print_ms;
};

/* true: print `cur` now (and the watch has taken it as shown). The first reading is the baseline: no line. `events` is not compared. */
bool usb_watch_step(struct usb_watch *w, const struct usb_snap *cur, u32 now_ms);

/* `usb: cfg=1 restarts=0 reenum=0 cmd_fail=0 lost=0 recoveries=0 disconnects=0 resets=1 link=0(U0)` */
int usb_snap_format(char *buf, size_t n, const struct usb_snap *s);

/* U0 U1 U2 U3 DIS DET INACT POLL RECOV HRESET CMPLY LPBK RESET RESUME; "?" for the rest. */
const char *usb_link_name(u32 state);

#endif
