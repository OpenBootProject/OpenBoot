/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The pure half of usb_reconnect.c: when a Type-C re-attach asks the debug core to start its USB link over.
 *
 * Hardware 2026-11-13: after the cable was pulled and plugged again the M1 powered its USB2 port on and the M5's device controller never answered, left in U3
 * (suspend), no disconnect, no bus reset, no connect; only a reboot recovered. hpm0 (the port controller, read from the main loop, hpm_arm.c) sees the attach; the
 * controller belongs to the debug core. This module decides, from the port's change and the debug link's counters, whether the one request goes out. It is event-driven:
 * it runs when the port changes, and holds no timer.
 *
 * An attach episode starts when the port goes from no plug to plug and ends when it goes to no plug. At most one request is made in an episode (the latch), and
 * only while the debug link is not a live session: a configured session on a link in U0 is never restarted from here. The request is made
 *   - at the plug-in itself (USB_RC_PLUG_IN), or
 *   - at a later change of the same episode that has the port carrying data (USB2 or USB3) when the plug-in was declined (USB_RC_PORT_UP),
 * and only if no bus reset and no core restart has happened on the debug link since the attach (the host's bus reset is what a working attach looks like, and a core
 * restart is a reconnect already). A port that was plugged before the debug core came up has no known attach and is left alone.
 */
#ifndef USB_RECONNECT_CORE_H
#define USB_RECONNECT_CORE_H

#include "hpm_arm_core.h"
#include "stdbool.h"
#include "types.h"

/* The debug link as the main core reads it (usb_reconnect.c fills it from the debug core's driver state; read only). */
struct usb_link_view {
    bool up;              /* the debug core is running */
    bool configured;      /* a SET_CONFIGURATION is live */
    bool dark;            /* a dark boot: the port stays dark */
    bool native;          /* the port is in native KIS mode (the debug core's latch): no gadget code touches it */
    bool restart_pending; /* a restart failed and the watchdog is retrying */
    u8 link;              /* DWC3_LINK_STATE_* at the last link-state event or watchdog read */
    u32 resets;           /* bus resets since dwc3_init */
    u32 restarts;         /* core restarts since dwc3_init */
};

enum usb_rc_why { USB_RC_NONE, USB_RC_PLUG_IN, USB_RC_PORT_UP, USB_RC_VDM };

/* Why the last plug-in was not turned into a request (for one console line); USB_RC_SKIP_NONE when it was or there was none. */
enum usb_rc_skip { USB_RC_SKIP_NONE, USB_RC_SKIP_DOWN, USB_RC_SKIP_DARK, USB_RC_SKIP_PENDING, USB_RC_SKIP_LIVE, USB_RC_SKIP_NATIVE };

struct usb_reconnect {
    bool episode;   /* a plug-in has been seen and the port has not been unplugged since */
    bool requested; /* the latch: this episode has had its request */
    u32 resets0, restarts0; /* the debug link's counters at the plug-in */
    u32 episodes, requests;
    enum usb_rc_skip skip; /* set by the plug-in change only */
    u32 vdm_requests;      /* debug-USB VDM arrivals that became a request */
    u32 vdm_skips;         /* ... and that were declined for the reason in vdm_skip */
    enum usb_rc_skip vdm_skip;
};

/* Called at every change of the port (prev != cur) with the debug link as it reads now. Returns USB_RC_PLUG_IN or USB_RC_PORT_UP when one reconnect request is to
 * be made now (the latch is set), USB_RC_NONE otherwise. */
enum usb_rc_why usb_reconnect_port(struct usb_reconnect *r, const struct hpm_port *prev, const struct hpm_port *cur, const struct usb_link_view *v);

/* The debug-USB VDM (hardware 2026-11-13: macvdmtool debugusb lands in hpm0 reg 0x4d, then the link goes U0->DET->U3 with no Type-C event, so the re-attach path never
 * fires). ev and tag are what hpm_vdm_step and hpm_vdm_tag said about the new 0x4d reading. One request, USB_RC_VDM, for each new record that is a "debugusb"
 * (ev HPM_VDM_CHANGED: never the boot baseline, never an unchanged reading); there is no episode latch. Declined, with vdm_skip set, when the debug core is down or
 * dark or a restart is pending. The link state does not matter: the VDM itself glitches the USB2 lines, and the restart is the recovery, so a link in U0 does not
 * block it (the debug core's dwc3_reconnect_by declines when a bus reset has come since, the host being already enumerating). */
enum usb_rc_why usb_reconnect_vdm(struct usb_reconnect *r, enum hpm_vdm_ev ev, const char *tag, const struct usb_link_view *v);
/* `reconnect requested: debug-USB VDM while link U3 (hpm)` */
int usb_reconnect_format_vdm(char *buf, size_t n, const struct usb_link_view *v);
/* A port the debug core has latched as native KIS declines both reconnects, the VDM's and the Type-C re-attach's, with USB_RC_SKIP_NATIVE: a gadget restart would break the native mux. */
/* `debug-USB VDM, no reconnect: the debug core is not running` and its kin, for r->vdm_skip. */
int usb_reconnect_format_vdm_skip(char *buf, size_t n, enum usb_rc_skip skip);

/* `reconnect requested: Type-C re-attach while link U3 (hpm)`; for USB_RC_PORT_UP `reconnect requested: Type-C port up (USB2) with no bus reset since the attach, link U3 (hpm)`. */
int usb_reconnect_format(char *buf, size_t n, enum usb_rc_why why, const struct hpm_port *cur, const struct usb_link_view *v);
/* `Type-C re-attach, no reconnect: link U0 with a session open` and its kin, for r->skip. */
int usb_reconnect_format_skip(char *buf, size_t n, enum usb_rc_skip skip, const struct usb_link_view *v);

#endif
