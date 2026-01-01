/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The glue of the reconnect after a Type-C re-attach (usb_reconnect.h): the debug link's state in, the mailbox request and the screen and console lines out. */

#include "usb_reconnect.h"
#include "dbg/dbg_config.h"
#include "dbg/dbg_core.h"
#if DBG_GADGET
#include "dbg/dbg_dwc3.h"
#endif
#include "dbg/dbg_main.h"
#include "dbg/dbg_mbox.h"
#include "dbg/native_kis_core.h"
#include "native_kis.h"
#include "ui.h"
#if DBG_GADGET
#include "usb_reconnect_core.h"
#endif
#include "utils.h"

#if DBG_GADGET
static struct usb_reconnect g_rc;

static void say(enum ui_level lv, const char *line)
{
    printf("usb: %s\n", line);
    ui_log(lv, "usb", line);
}

static void view_of(struct usb_link_view *v, volatile struct dbg_mbox *mb)
{
    if (mb && dbg_mbox_core_up(mb)) {
        const struct dbg_dwc3 *d = dbg_usb();

        v->up = true;
        v->configured = dwc3_configured(d);
        v->dark = d->dark;
        v->restart_pending = d->restart_pending;
        v->link = d->link_state;
        v->resets = d->stats.resets;
        v->restarts = d->stats.restarts;
#ifdef NATIVE_KIS
        v->native = __atomic_load_n(&mb->native_latched, __ATOMIC_ACQUIRE) != 0;
#endif
    }
}
#endif

#if !DBG_GADGET
/* DBG_GADGET=0: no gadget to reconnect, the view is only the debug core being up and the native latch (usb_reconnect_core.h is not in this image) */
struct usb_link_view {
    bool up, native;
};
#endif

#ifdef NATIVE_KIS
/* A debugusb record in hpm0 0x4d goes to the debug core's native service: native_ev first, then the sequence. A record that changed is the port going native (native_step
 * latches it), so its own reconnect is declined now, without waiting for the debug core to publish the latch. */
static void native_post(struct usb_link_view *v, enum hpm_vdm_ev ev, const char *tag)
{
    int nev = hpm_vdm_native_event(ev, tag);
    char line[80];

    if (nev < 0 || !v->up)
        return;
    native_kis_post((enum native_ev)nev);
    snprintf(line, sizeof line, "debugusb record (%s), tadfu wanted", nev == NEV_RECORD ? "changed" : "at boot");
    printf("native: %s\n", line);
    ui_log(UIL_INFO, "native", line);
    if (nev == NEV_RECORD)
        v->native = true;
}
#endif

#if DBG_GADGET
/* One request through the mailbox, only when the debug core has answered the last one. */
static void request(volatile struct dbg_mbox *mb, u32 resets0, u32 trig, enum ui_level lv, const char *line)
{
    if (__atomic_load_n(&mb->usb_rc_req, __ATOMIC_ACQUIRE) != mb->usb_rc_done) { /* the debug core has not answered the last one */
        say(UIL_WARN, "reconnect not requested: the previous request is still unanswered");
        return;
    }
    mb->usb_rc_resets = resets0;
    mb->usb_rc_trig = trig;
    __atomic_store_n(&mb->usb_rc_req, mb->usb_rc_req + 1, __ATOMIC_RELEASE);
    say(lv, line); /* the debug core's own line says what it did (core restart by <trigger>, reconnect done) */
}

#endif

void usb_reconnect_vdm_seen(enum hpm_vdm_ev ev, const char *tag)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    struct usb_link_view v = {0};
#if DBG_GADGET
    char line[160];

    view_of(&v, mb);
#else
    v.up = mb && dbg_mbox_core_up(mb);
#endif
#ifdef NATIVE_KIS
    native_post(&v, ev, tag);
#endif
#if !DBG_GADGET
    (void)v;
    return;
#else
    if (usb_reconnect_vdm(&g_rc, ev, tag, &v) == USB_RC_NONE) {
        if (g_rc.vdm_skip != USB_RC_SKIP_NONE) {
            usb_reconnect_format_vdm_skip(line, sizeof line, g_rc.vdm_skip);
            say(UIL_INFO, line);
        }
        return;
    }
    usb_reconnect_format_vdm(line, sizeof line, &v);
    request(mb, v.resets, DBG_RC_TRIG_VDM, UIL_WARN, line);
#endif
}

void usb_reconnect_port_changed(const struct hpm_port *prev, const struct hpm_port *cur)
{
#if !DBG_GADGET
    (void)prev, (void)cur; /* DBG_GADGET=0: a Type-C re-attach has no gadget to reconnect; the native port is the host's debugusb VDM again */
#else
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    struct usb_link_view v = {0};
    enum usb_rc_why why;
    char line[160];

    view_of(&v, mb);
    why = usb_reconnect_port(&g_rc, prev, cur, &v);
    if (why == USB_RC_NONE) {
        if (g_rc.skip != USB_RC_SKIP_NONE) {
            usb_reconnect_format_skip(line, sizeof line, g_rc.skip, &v);
            say(UIL_INFO, line);
        }
        return;
    }
    usb_reconnect_format(line, sizeof line, why, cur, &v);
    request(mb, g_rc.resets0, DBG_RC_TRIG_TYPEC, UIL_WARN, line);
#endif
}
