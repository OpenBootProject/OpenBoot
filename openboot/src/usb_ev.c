/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The debug link's events on the screen and the console (usb_ev.h). The text and the rate limit are usb_ev_core.c. */

#include "usb_ev.h"
#include "dbg/dbg_core.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_mbox.h"
#include "ui.h"
#include "usb_ev_core.h"
#include "utils.h"

_Static_assert(USB_EV_INFO == UIL_INFO && USB_EV_WARN == UIL_WARN && USB_EV_ERROR == UIL_ERROR, "the levels are the UI's");

#define USB_EV_PER_PASS 64 /* records handled in one pass of the main loop at most */

static struct usb_ev_limit g_limit;
static u32 g_tail;
static u32 g_frozen_n;       /* the frozen snapshot (#n) last printed, 0 for none */
static bool g_frozen_again;  /* it was printed once; the next KIS session open prints it again */

static void emit(int level, const char *line)
{
    printf("usb: %s\n", line);
    ui_log((enum ui_level)level, "usb", line);
}

/* The frozen-link snapshot the debug core saved before it restarted the core: at once when it is new, again after the re-enumeration (the session that opens next). */
static void frozen_print(const struct dwc3_evlog *log, bool after)
{
    struct dwc3_frozen f;
    char line[300];

    if (!dwc3_frozen_read(log, &f))
        return;
    for (u32 part = 0; part < 3; part++) {
        usb_ev_format_frozen(line, sizeof line, &f, part, after);
        emit(USB_EV_WARN, line);
    }
    g_frozen_n = f.n;
}

void usb_ev_poll(void)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    struct dwc3_evlog *log;
    struct dwc3_evrec r;
    char line[160];
    u64 ticks;
    u32 now, lost, held;

    if (!mb || !dbg_mbox_core_up(mb)) /* no debug core, no driver, no events */
        return;
    log = dbg_usb_evlog();
    ticks = get_ticks();
    now = (u32)ticks_to_msecs(ticks);
    for (u32 i = 0; i < USB_EV_PER_PASS; i++) {
        int got = dwc3_evlog_take(log, &g_tail, &r, &lost);

        if (lost) {
            usb_ev_format_lost(line, sizeof line, lost);
            emit(USB_EV_WARN, line);
        }
        if (!got)
            break;
        if (usb_ev_admit(&g_limit, &r, now)) {
            u64 age = r.at < ticks ? ticks_to_msecs(ticks - r.at) : 0;

            usb_ev_format(line, sizeof line, &r, age > 0xffffffffu ? 0xffffffffu : (u32)age);
            emit(usb_ev_level(&r), line);
        }
        if (r.kind == DWC3_EV_FROZEN) { /* the event line first, then the saved registers */
            frozen_print(log, false);
            g_frozen_again = true;
        } else if (r.kind == DWC3_EV_SESSION_OPEN && g_frozen_again) {
            g_frozen_again = false;
            frozen_print(log, true);
        }
    }
    while (usb_ev_held_due(&g_limit, now, &r, &held)) {
        usb_ev_format_held(line, sizeof line, &r, held);
        emit(usb_ev_level(&r), line);
    }
}
