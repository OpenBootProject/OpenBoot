/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The pure half of the USB counter watch: when a console line is due and how it reads (usb_watch_core.h). */

#include "usb_watch_core.h"
#include <stdio.h>

static bool same(const struct usb_snap *a, const struct usb_snap *b)
{
    return a->configured == b->configured && a->restarts == b->restarts && a->reenum == b->reenum && a->cmd_fail == b->cmd_fail && a->lost == b->lost &&
           a->recoveries == b->recoveries && a->disconnects == b->disconnects && a->resets == b->resets && a->link == b->link;
}

bool usb_watch_step(struct usb_watch *w, const struct usb_snap *cur, u32 now_ms)
{
    if (!w->have) {
        w->have = true;
        w->shown = *cur;
        w->last_print_ms = now_ms - USB_WATCH_MIN_MS; /* the baseline is not a line: the first change is not held back */
        return false;
    }
    if (same(&w->shown, cur) || now_ms - w->last_print_ms < USB_WATCH_MIN_MS)
        return false;
    w->shown = *cur;
    w->last_print_ms = now_ms;
    return true;
}

const char *usb_link_name(u32 state)
{
    static const char *const names[] = {"U0", "U1", "U2", "U3", "DIS", "DET", "INACT", "POLL", "RECOV", "HRESET", "CMPLY", "LPBK", "?", "?", "RESET", "RESUME"};

    return state < sizeof names / sizeof names[0] ? names[state] : "?";
}

int usb_snap_format(char *buf, size_t n, const struct usb_snap *s)
{
    return snprintf(buf, n, "usb: cfg=%u restarts=%u reenum=%u cmd_fail=%u lost=%u recoveries=%u disconnects=%u resets=%u link=%u(%s)", s->configured, s->restarts,
                    s->reenum, s->cmd_fail, s->lost, s->recoveries, s->disconnects, s->resets, s->link, usb_link_name(s->link));
}
