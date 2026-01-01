/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The pure half of usb_ev.c: the debug link's events (dbg_usb_evlog.h) as the one short line each of them gets on the screen's event log, and the rate limit
 * that keeps a storm of them from flooding it (ev_gate.h, one gate per kind).
 *
 * Lines (the text after the `usb` source tag; the console gets the same with `usb: ` in front):
 *   disconnect (link DET, session up) #3        bus reset #5                   connected (HS)
 *   link U0->U2 #17                             PHY error event (link U0) #1   endpoint 3 command 0x7 timed out #2
 *   endpoint 3 command 0x7 failed, status 0x2 #1                              events lost: event ring overflow (4096 bytes) #1
 *   core restart by reenum_tick (#2)            core restart by recovery from disconnect (#1)
 *   core restart by reenum_tick failed, rc -110, retry in 1 s (#2)             core init by debug core start
 *   core init by sideload handover aborted failed, rc -5                       core halted for the sideload handover
 *   KIS session open #4                         KIS session closed by bus reset #4
 * A record older than USB_EV_AGE_NOTE_MS when the main loop gets to it carries ` (4.2 s ago)`: the screen stamps a line when it is written.
 */
#ifndef USB_EV_CORE_H
#define USB_EV_CORE_H

#include "dbg/dbg_usb_evlog.h"
#include "ev_gate.h"
#include "stdbool.h"
#include "types.h"

#define USB_EV_INFO  1 /* the UI's UIL_INFO, UIL_WARN and UIL_ERROR (usb_ev.c checks) */
#define USB_EV_WARN  2
#define USB_EV_ERROR 3

#define USB_EV_AGE_NOTE_MS 1500

/* The UI level of a record. */
int usb_ev_level(const struct dwc3_evrec *r);
/* The line for a record; age_ms is how long ago the driver saw it. Returns the length or what snprintf does. */
int usb_ev_format(char *buf, size_t n, const struct dwc3_evrec *r, u32 age_ms);
/* The three lines of a frozen-link snapshot (dwc3_frozen, part 0 the controller's registers, 1 the rings, 2 the USB DART's raw words); after: printed again after
 * the re-enumeration. */
int usb_ev_format_frozen(char *buf, size_t n, const struct dwc3_frozen *f, u32 part, bool after);
/* `N USB events lost before the screen saw them` (the ring of the driver overflowed under the main loop) */
int usb_ev_format_lost(char *buf, size_t n, u32 lost);

/* The rate limit: one gate per kind and the newest record held back in each. */
struct usb_ev_limit {
    struct ev_gate gate[DWC3_EV_N];
    struct dwc3_evrec last[DWC3_EV_N];
};

/* A record came: true to print it now, false when it was held back (counted in its kind's gate). */
bool usb_ev_admit(struct usb_ev_limit *l, const struct dwc3_evrec *r, u32 now_ms);
/* A kind whose window has passed with records held: true with the newest of them in *last and how many there were in *held (the gate is open again). Call
 * until it returns false. */
bool usb_ev_held_due(struct usb_ev_limit *l, u32 now_ms, struct dwc3_evrec *last, u32 *held);
/* The summary line of a kind's held records: the line of the newest, and ` (+N more held back)` when there were several. */
int usb_ev_format_held(char *buf, size_t n, const struct dwc3_evrec *last, u32 held);

#endif
