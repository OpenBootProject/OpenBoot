/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The debug link's vital signs, once a second (usb_diag.h). The rules and the text are usb_diag_core.c. */

#include "string.h"
#include "usb_diag.h"
#include "dbg/dbg_config.h"
#include "dbg/dbg_core.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_mbox.h"
#include "dbg/dbg_usb_evlog.h"
#include "ui.h"
#include "usb_diag_core.h"
#include "utils.h"

static struct usb_diag g_diag;

void usb_diag_poll(void)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    struct dwc3_diag g;
    struct usb_diag_snap s;
    char line[400];
    u32 now = (u32)ticks_to_msecs(get_ticks());

    if (!mb || !dbg_mbox_core_up(mb)) /* no debug core, nothing to look at */
        return;
    if (g_diag.have && now - g_diag.checked_ms < USB_DIAG_PERIOD_MS)
        return;
    if (!dwc3_diag_read(dbg_usb_evlog(), &g)) /* nothing published yet, or the debug core was writing: the next look */
        return;
    s = (struct usb_diag_snap){.hb = mb->dbg_hb,
                               .started = g.ep2_started,
                               .cmpl = g.n_complete,
                               .nrdy = g.n_notready,
                               .hwo = g.hwo,
                               .depcmd = g.depcmd,
                               .gevntcount = g.gevntcount,
                               .dsts = g.dsts,
                               .paws = g.paws,
                               .echo_n = g.echo_n,
                               .echo_max = g.echo_max,
                               .deferred = g.deferred,
                               .kicks = g.kicks,
                               .out_idle_ms = g.out_idle_ms,
                               .configured = g.configured,
                               .defer_len = g.defer_len,
                               .pending = g.pending,
                               .sq_n = g.sq_n,
                               .ch_tx = {g.ch_tx[0], g.ch_tx[1]},
                               .ch_flags = {g.ch_flags[0], g.ch_flags[1]},
                               .con_behind = g.con_behind,
                               .push_busy = g.push_busy,
                               .k_deferred = g.k_deferred,
                               .k_drop_busy = g.k_drop_busy,
                               .k_send_err = g.k_send_err,
                               .k_push = g.k_push,
                               .k_ebusy = g.k_ebusy,
                               .push_writes = g.push_writes,
                               .push_mask = g.push_mask,
                               .push_rearms = g.push_rearms,
                               .unhandled = g.unhandled,
                               .last_unhandled = g.last_unhandled,
                               .obl_txq = g.obl_txq,
                               .obl_rx = g.obl_rx,
                               .obl_tx = g.obl_tx,
                               .obl_busy = g.obl_busy,
                               .setup_n = g.setup_n,
                               .d_resets = g.d_resets,
                               .d_disc = g.d_disc,
                               .d_ulst = g.d_ulst,
                               .d_link = g.d_link,
                               .d_erratic = g.d_erratic,
                               .d_halted = g.d_halted,
                               .out_bytes = g.out_bytes,
                               .out_zero = g.out_zero,
                               .out_xci = g.out_xci,
                               .obl_fed = g.obl_fed,
                               .out_rafail = g.out_rafail,
                               .out_cerr = g.out_cerr,
                               .out_xcfb = g.out_xcfb,
                               .in_xcfb = g.in_xcfb,
                               .obl_txmax = g.obl_txmax,
                               .obl_acks = g.obl_acks,
                               .out_short = g.out_short,
                               .out_last = g.out_last,
                               .out_max = g.out_max,
                               .obl_frames = g.obl_frames,
                               .obl_bad_crc = g.obl_bad_crc,
                               .obl_partial = g.obl_partial,
                               .obl_pdata = g.obl_pdata,
                               .obl_porder = g.obl_porder,
                               .ep0_state = g.ep0_state,
                               .ep0_last_nrdy = g.ep0_last_nrdy,
                               .ep0_last_ev = g.ep0_last_ev,
                               .setup_ph = g.setup_ph};
    for (u32 i = 0; i < 8; i++)
        s.setup_w[i] = g.setup_w[i];
    for (u32 i = 0; i < 5; i++)
        s.ep0_n[i] = g.ep0_n[i];
    for (u32 i = 0; i < 2; i++) {
        const struct dwc3_diag_in *e = &g.in[i];

        s.in[i] = (struct usb_diag_in){e->started, e->cmd_flagged, e->used, e->n_complete, e->n_notready, e->hwo, e->depcmd,
                                       e->last_cmd, e->last_status, e->cmd_err, e->idle_ms, e->kicks, e->restarts, e->recovers};
    }
    { /* one compact line every USB_DIAG_OBL_MS, to the ring and the screen: the three lines of a changing link lapped the ring in minutes */
        static u32 last_ms;
        static bool have;
        static u64 last_hb;
        bool moving = !have || s.hb != last_hb;

        if (have && now - last_ms < USB_DIAG_OBL_MS)
            return;
        have = true;
        last_ms = now;
        last_hb = s.hb;
        usb_diag_format_obl(line, sizeof line, &s, moving);
        printf("usb: %s\n", line);
        { /* the screen's message limit is shorter than the line: the IN half, then the rest */
            char *cut = strstr(line, " | out ");
            char tail[200];

            if (cut) {
                snprintf(tail, sizeof tail, "obl:%s", cut + 2);
                *cut = 0;
                ui_log(moving ? UIL_INFO : UIL_WARN, "usb", line);
                ui_log(moving ? UIL_INFO : UIL_WARN, "usb", tail);
            } else {
                ui_log(moving ? UIL_INFO : UIL_WARN, "usb", line);
            }
        }
        usb_diag_format_obl2(line, sizeof line, &s);
        printf("usb: %s\n", line);
        ui_log(UIL_INFO, "usb", line);
        usb_diag_format_obl3(line, sizeof line, &s);
        printf("usb: %s\n", line);
        ui_log(UIL_INFO, "usb", line);
        usb_diag_format_obl4(line, sizeof line, &s);
        printf("usb: %s\n", line);
        ui_log(UIL_INFO, "usb", line);
        return;
    }
    if (!usb_diag_step(&g_diag, &s, now))
        return;
    for (u32 i = 0; i < 3; i++) { /* the OUT line, the IN line, the KIS transmit line */
        if (i == 0)
            usb_diag_format(line, sizeof line, &g_diag, &s);
        else if (i == 1)
            usb_diag_format_in(line, sizeof line, &s);
        else
            usb_diag_format_kis(line, sizeof line, &s);
        printf("usb: %s\n", line);
        ui_log(g_diag.moving ? UIL_INFO : UIL_WARN, "usb", line);
    }
}
