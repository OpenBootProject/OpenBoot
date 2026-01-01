/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The debug core's USB counters on the console when they change (usb_watch_core.h). */
#ifndef USB_WATCH_H
#define USB_WATCH_H

/* Main core, every pass of the main loop: every 500 ms reads the counters of the debug core's DWC3 driver from the DBG region (nothing before the debug core is up) and
 * prints `usb: cfg=.. restarts=.. reenum=.. cmd_fail=.. lost=.. recoveries=.. disconnects=.. resets=.. link=..(..)` when one changed. Reads only. */
void usb_watch_poll(void);

#endif
