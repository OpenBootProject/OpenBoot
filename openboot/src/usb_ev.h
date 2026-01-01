/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The debug link's events on the screen. The debug core's DWC3 driver writes a record at each event (dbg_usb_evlog.h); this drains them into the UI's event
 * log (the "Latest events" panel and the Logs page, source `usb`) and the console, one short line each with its cause, rate-limited per kind with the
 * held-back events counted (usb_ev_core.h). The screen is what is left when the debug link is down: it needs no host and no monitor.
 */
#ifndef USB_EV_H
#define USB_EV_H

/* Main core, every pass of the main loop: drains the driver's event ring (nothing before the debug core is up). */
void usb_ev_poll(void);

#endif
