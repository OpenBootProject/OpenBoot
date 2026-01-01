/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The pure half of the reconnect after a Type-C re-attach (usb_reconnect_core.h). */

#include "usb_reconnect_core.h"
#include "dbg/dbg_dwc3.h"
#include "usb_watch_core.h"
#include <stdio.h>

/* 0 when the link may be restarted, else the reason. The debug core decides again on its own state (dwc3_reconnect). */
static enum usb_rc_skip blocked(const struct usb_link_view *v)
{
    if (!v->up)
        return USB_RC_SKIP_DOWN;
    if (v->native)
        return USB_RC_SKIP_NATIVE;
    if (v->dark)
        return USB_RC_SKIP_DARK;
    if (v->restart_pending)
        return USB_RC_SKIP_PENDING;
    if (dwc3_session_live(v->configured, v->link))
        return USB_RC_SKIP_LIVE;
    return USB_RC_SKIP_NONE;
}

enum usb_rc_why usb_reconnect_port(struct usb_reconnect *r, const struct hpm_port *prev, const struct hpm_port *cur, const struct usb_link_view *v)
{
    struct hpm_fields p, c;
    enum usb_rc_why why;

    hpm_decode(prev, &p);
    hpm_decode(cur, &c);
    r->skip = USB_RC_SKIP_NONE;
    if (!c.plug) { /* the cable is out: the episode ends, the latch opens for the next attach */
        r->episode = r->requested = false;
        return USB_RC_NONE;
    }
    if (!p.plug) {
        r->episode = true;
        r->requested = false;
        r->resets0 = v->resets;
        r->restarts0 = v->restarts;
        r->episodes++;
        why = USB_RC_PLUG_IN;
    } else if (r->episode && !r->requested && (c.usb2 || c.usb3)) {
        why = USB_RC_PORT_UP;
    } else {
        return USB_RC_NONE;
    }
    r->skip = blocked(v);
    if (r->skip == USB_RC_SKIP_NONE && (v->resets != r->resets0 || v->restarts != r->restarts0))
        return USB_RC_NONE; /* the host's bus reset came, or the core was restarted already: the attach is being served */
    if (r->skip != USB_RC_SKIP_NONE) {
        if (why != USB_RC_PLUG_IN) /* only the plug-in is reported; a later change that finds the link live says nothing */
            r->skip = USB_RC_SKIP_NONE;
        return USB_RC_NONE;
    }
    r->requested = true;
    r->requests++;
    return why;
}

enum usb_rc_why usb_reconnect_vdm(struct usb_reconnect *r, enum hpm_vdm_ev ev, const char *tag, const struct usb_link_view *v)
{
    r->vdm_skip = USB_RC_SKIP_NONE;
    if (ev != HPM_VDM_CHANGED || !hpm_vdm_tag_is_debugusb(tag))
        return USB_RC_NONE;
    r->vdm_skip = blocked(v);
    if (r->vdm_skip == USB_RC_SKIP_LIVE) /* a live session is no reason to decline here */
        r->vdm_skip = USB_RC_SKIP_NONE;
    if (r->vdm_skip != USB_RC_SKIP_NONE) {
        r->vdm_skips++;
        return USB_RC_NONE;
    }
    r->vdm_requests++;
    return USB_RC_VDM;
}

int usb_reconnect_format_vdm(char *buf, size_t n, const struct usb_link_view *v)
{
    return snprintf(buf, n, "reconnect requested: debug-USB VDM while link %s%s (hpm)", usb_link_name(v->link), v->configured ? ", session open" : "");
}

int usb_reconnect_format_vdm_skip(char *buf, size_t n, enum usb_rc_skip skip)
{
    switch (skip) {
        case USB_RC_SKIP_DOWN:
            return snprintf(buf, n, "debug-USB VDM, no reconnect: the debug core is not running");
        case USB_RC_SKIP_DARK:
            return snprintf(buf, n, "debug-USB VDM, no reconnect: dark boot");
        case USB_RC_SKIP_PENDING:
            return snprintf(buf, n, "debug-USB VDM, no reconnect: a restart is already pending");
        case USB_RC_SKIP_NATIVE:
            return snprintf(buf, n, "debug-USB VDM, no reconnect: native KIS");
        default:
            return snprintf(buf, n, "debug-USB VDM, no reconnect");
    }
}

int usb_reconnect_format(char *buf, size_t n, enum usb_rc_why why, const struct hpm_port *cur, const struct usb_link_view *v)
{
    struct hpm_fields c;

    hpm_decode(cur, &c);
    if (why == USB_RC_PORT_UP)
        return snprintf(buf, n, "reconnect requested: Type-C port up (%s) with no bus reset since the attach, link %s (hpm)", c.usb3 ? "USB3" : "USB2",
                        usb_link_name(v->link));
    return snprintf(buf, n, "reconnect requested: Type-C re-attach while link %s (hpm)", usb_link_name(v->link));
}

int usb_reconnect_format_skip(char *buf, size_t n, enum usb_rc_skip skip, const struct usb_link_view *v)
{
    switch (skip) {
        case USB_RC_SKIP_DOWN:
            return snprintf(buf, n, "Type-C re-attach, no reconnect: the debug core is not running");
        case USB_RC_SKIP_DARK:
            return snprintf(buf, n, "Type-C re-attach, no reconnect: dark boot");
        case USB_RC_SKIP_PENDING:
            return snprintf(buf, n, "Type-C re-attach, no reconnect: a restart is already pending");
        case USB_RC_SKIP_NATIVE:
            return snprintf(buf, n, "Type-C re-attach, no reconnect: native KIS");
        case USB_RC_SKIP_LIVE:
            return snprintf(buf, n, "Type-C re-attach, no reconnect: link %s with a session open", usb_link_name(v->link));
        default:
            return snprintf(buf, n, "Type-C re-attach, no reconnect");
    }
}
