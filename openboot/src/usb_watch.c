/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The debug core's USB counters on the console when they change (usb_watch.h). The rules and the text are usb_watch_core.c. */

#include "usb_watch.h"
#include "dbg/dbg_core.h"
#include "dbg/dbg_dwc3.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_mbox.h"
#include "usb_watch_core.h"
#include "utils.h"

#define USB_WATCH_POLL_MS 500

static struct usb_watch g_watch;
static u32 g_next_ms;
static bool g_have_next;

void usb_watch_poll(void)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    u32 now = (u32)ticks_to_msecs(get_ticks());
    const struct dbg_dwc3 *d;
    struct usb_snap s;
    char line[200];

    if (!mb || !dbg_mbox_core_up(mb)) /* no debug core, no counters */
        return;
    if (g_have_next && (s32)(now - g_next_ms) < 0)
        return;
    g_have_next = true;
    g_next_ms = now + USB_WATCH_POLL_MS;
    d = dbg_usb();
    s = (struct usb_snap){.configured = dwc3_configured(d),
                          .restarts = d->stats.restarts,
                          .reenum = d->reenum_tries,
                          .cmd_fail = d->cmd_fail,
                          .lost = d->stats.evt_overflow,
                          .recoveries = d->stats.recoveries,
                          .disconnects = d->stats.disconnects,
                          .resets = d->stats.resets,
                          .link = d->link_state,
                          .events = d->stats.events};
    if (usb_watch_step(&g_watch, &s, now)) {
        usb_snap_format(line, sizeof line, &s);
        printf("%s\n", line);
    }
}
