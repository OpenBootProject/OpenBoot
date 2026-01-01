/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The pure half of usb_diag.c: the debug link's vital signs as one line on the screen's Logs page once a second, when they changed. The debug USB link stalled
 * under sustained traffic with nothing left on the console or in the monitor (hw 2026-11-13): whether the debug core's loop is alive (dbg_hb), whether the OUT
 * endpoint is started and completing, whether the hardware owns its TRBs and whether the controller is halted decide which of three causes it is. The screen needs
 * no link.
 *
 *   dbg: hb=18234 ep2 st=1 cmpl=412 nrdy=3 hwo=0xff depcmd=0x0 gevntcount=0x0 dsts=0x40c350 halt=0 tadfu paws=291 echo=0/1 defer=0 kick=0
 * and ` HB-FROZEN` at the end when dbg_hb did not move since the last look.
 */
#ifndef USB_DIAG_CORE_H
#define USB_DIAG_CORE_H

#include "stdbool.h"
#include "types.h"

/* One IN endpoint (physical 3 = EP 0x81, 5 = EP 0x82), as the debug core published it (dbg_usb_evlog.h struct dwc3_diag_in). idle_ms 0xffffffff: nothing completed yet. */
struct usb_diag_in {
    u32 started, flagged, used, cmpl, nrdy, hwo, depcmd, last_cmd, last_status, cmd_err, idle_ms, kicks, restarts, recovers;
};

struct usb_diag_snap {
    u64 hb;                  /* mailbox dbg_hb */
    u32 started;             /* the OUT endpoint's transfer is running (driver's view) */
    u32 cmpl, nrdy;          /* OUT endpoint: completed TRBs, XferNotReady events */
    u32 hwo;                 /* bitmask of the OUT ring's TRBs the hardware owns */
    u32 depcmd, gevntcount, dsts;
    u32 paws, echo_n, echo_max, deferred, kicks;
    /* the device-to-host side */
    struct usb_diag_in in[2];
    u32 out_idle_ms, configured;
    u32 defer_len, pending, sq_n, ch_tx[2], ch_flags[2], con_behind, push_busy;
    u32 k_deferred, k_drop_busy, k_send_err, k_push, k_ebusy;
    u32 push_writes, push_mask, push_rearms, unhandled, last_unhandled;
    u32 obl_txq, obl_rx, obl_tx, obl_busy; /* OBLINK images: engine queue and byte counters (0 elsewhere) */
    u32 setup_n, setup_w[8], d_resets, d_disc, d_ulst, d_link, d_erratic, d_halted;
    u32 out_bytes, out_zero, out_xci, obl_fed;
    u32 out_rafail, out_cerr;
    u32 out_xcfb, in_xcfb, obl_txmax, obl_acks;
    u32 out_short, out_last, out_max, obl_frames, obl_bad_crc, obl_partial, obl_pdata, obl_porder; /* OBLink OUT shape and engine counters */
    u32 ep0_state, ep0_n[5], ep0_last_nrdy, ep0_last_ev, setup_ph; /* EP0: state, stage counters, last NotReady (ep << 8 | status), last raw event, per-SETUP phase bits (4 x u8) */
};

#define USB_DIAG_PERIOD_MS 1000
#define USB_DIAG_REPEAT_MS 10000 /* a line at least this often, changed or not */

struct usb_diag {
    struct usb_diag_snap shown;
    bool have, shown_moving, moving;
    u64 last_hb;
    u32 checked_ms, printed_ms;
};

/* Call as often as you like: looks at most once a USB_DIAG_PERIOD_MS. True: print the line for `cur` now (formatted by usb_diag_format with the state's moving
 * flag). A line is due on the first look, when a field other than dbg_hb changed, when dbg_hb started or stopped moving, and every USB_DIAG_REPEAT_MS. */
bool usb_diag_step(struct usb_diag *s, const struct usb_diag_snap *cur, u32 now_ms);

/* The line, after usb_diag_step returned true. */
int usb_diag_format(char *buf, size_t n, const struct usb_diag *s, const struct usb_diag_snap *cur);

/* The IN side, a second line and a third, printed together with the first:
 *   dbg: in ep3 st=1 fl=0 q=2 cmpl=1234 nrdy=5 hwo=0x3 depcmd=0x0 cmd=0x6/st0 err=0 idle=1200ms kick=0 rst=0 rec=0 | ep5 st=1 fl=0 q=0 cmpl=12 nrdy=3 hwo=0x0 depcmd=0x0 cmd=0x6/st0 err=0 idle=- kick=0 rst=0 rec=0 | outidle=210ms cfg=1
 *   dbg: kis defer=0 sq=0 pend=2 ch0 tx=120 fl=3 ch1 tx=0 fl=3 con=behind pushbusy=1 pushw=4 mask=0x3 rearm=0 ebusy=0 drop=0 err=0 pushfr=88 unh=1/0x00000000
 * idle is the time since the endpoint's last completed TRB. Unlike the first line, the second and third also repeat once a second while an IN endpoint has data queued
 * (q > 0) and its idle seconds change: a stuck endpoint shows how long. */
int usb_diag_format_in(char *buf, size_t n, const struct usb_diag_snap *cur);
int usb_diag_format_kis(char *buf, size_t n, const struct usb_diag_snap *cur);

/* OBLINK images print this ONE line every USB_DIAG_OBL_MS instead of the three above (they lapped the lifeline ring in minutes):
 *   obl: in txq=<bytes queued> sent=<bytes> busy=<n> q=<slots> cmpl=<n> nrdy=<n> hwo=0x.. depcmd=0x.. st<cmd status> idle=<ms|-> kick/rst/rec=<n>/<n>/<n> | out cmpl=<n> nrdy=<n> hwo=0x.. idle=<ms|-> rx=<bytes> | dsts=0x.. cfg=<0|1> hb=<n>[ HB-FROZEN]
 * Read it twice: the IN counters (cmpl, idle) say whether the device-to-host path moves, the OUT counters and rx whether the host's bytes arrive. */
#define USB_DIAG_OBL_MS 5000
int usb_diag_format_obl(char *buf, size_t n, const struct usb_diag_snap *cur, bool hb_moving);
/* The second OBLink line, every USB_DIAG_OBL_MS too: what the host did to the device and what the controller reported.
 *   obl: ctl n=<SETUPs> last4=<eight hex bytes: type request valueL valueH indexL indexH lenL lenH>:<phase bits>,.. newest first | rst=<n> disc=<n> ulst=<n> lnk=<DSTS link state> erratic=<n> halt=<0..3> gev=0x<GEVNTCOUNT>
 * phase bits per request: 01 SETUP seen, 02 data-stage NotReady, 04 data stage done, 08 status NotReady (status TRB issued), 10 status done. */
int usb_diag_format_obl2(char *buf, size_t n, const struct usb_diag_snap *cur);
/* The third line: EP0's state machine and the unhandled-event word.
 *   obl: ep0 st=<SETUP|DATA_IN|DATA_OUT|STATUS_IN|STATUS_OUT> setup=<n> dnrdy=<n> ddone=<n> snrdy=<n> sdone=<n> lastn=ep<e>/st<s> ev=0x<last raw EP0 event> unh=<n>/0x<last unhandled word> */
int usb_diag_format_obl3(char *buf, size_t n, const struct usb_diag_snap *cur);
/* The fourth line: what the host's OUT transfers looked like and what the engine did with them.
 *   obl: rx cmpl=<OUT completions> short=<of them ended by a short packet> last=<bytes of the last> max=<bytes of the largest> frames=<n> badcrc=<n> partial=<n> pdata=<PUSH_DATA stored> porder=<PUSH_DATA refused as out of order> acks=<PUSH_ACKs sent> txmax=<the transmit queue's high water, bytes> xcfb=<TRBs given back without an XferComplete: IN/OUT> rafail=<refused OUT re-arms> cerr=<OUT endpoint commands answered with an error> */
int usb_diag_format_obl4(char *buf, size_t n, const struct usb_diag_snap *cur);

#endif
