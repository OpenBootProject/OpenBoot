/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The debug link's vital signs on the screen and the console (usb_diag_core.h): main core, every pass of the main loop; once a second it reads the debug core's
 * heartbeat in the mailbox and the snapshot the debug core's watchdog pass publishes (dbg_usb_evlog.h struct dwc3_diag; the controller's registers are read by the
 * debug core, never here) and prints one line to the Logs page (source `usb`) and the console when something changed or every 10 s. It needs no link.
 */
#ifndef USB_DIAG_H
#define USB_DIAG_H

void usb_diag_poll(void);

#endif
