/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The pure half of the debug link's vital-signs line: when it is due and how it reads (usb_diag_core.h). */

#include "usb_diag_core.h"
#include <stdio.h>

static bool same_in(const struct usb_diag_in *a, const struct usb_diag_in *b)
{
    /* the idle time counts as a change only in whole seconds and only while data waits (a quiet idle link is not a line a second) */
    return a->started == b->started && a->flagged == b->flagged && a->used == b->used && a->cmpl == b->cmpl && a->nrdy == b->nrdy && a->hwo == b->hwo &&
           a->depcmd == b->depcmd && a->last_cmd == b->last_cmd && a->last_status == b->last_status && a->cmd_err == b->cmd_err && a->kicks == b->kicks &&
           a->restarts == b->restarts && a->recovers == b->recovers && (!b->used || a->idle_ms / 1000 == b->idle_ms / 1000);
}

static bool same(const struct usb_diag_snap *a, const struct usb_diag_snap *b)
{
    return a->started == b->started && a->cmpl == b->cmpl && a->nrdy == b->nrdy && a->hwo == b->hwo && a->depcmd == b->depcmd && a->gevntcount == b->gevntcount &&
           a->dsts == b->dsts && a->paws == b->paws && a->echo_n == b->echo_n && a->echo_max == b->echo_max && a->deferred == b->deferred && a->kicks == b->kicks &&
           same_in(&a->in[0], &b->in[0]) && same_in(&a->in[1], &b->in[1]) && a->configured == b->configured && a->defer_len == b->defer_len &&
           a->pending == b->pending && a->sq_n == b->sq_n && a->ch_tx[0] == b->ch_tx[0] && a->ch_tx[1] == b->ch_tx[1] && a->ch_flags[0] == b->ch_flags[0] &&
           a->ch_flags[1] == b->ch_flags[1] && a->con_behind == b->con_behind && a->push_busy == b->push_busy && a->k_deferred == b->k_deferred &&
           a->k_drop_busy == b->k_drop_busy && a->k_send_err == b->k_send_err && a->k_push == b->k_push && a->k_ebusy == b->k_ebusy &&
           a->push_writes == b->push_writes && a->push_mask == b->push_mask && a->push_rearms == b->push_rearms && a->unhandled == b->unhandled;
}

bool usb_diag_step(struct usb_diag *s, const struct usb_diag_snap *cur, u32 now_ms)
{
    bool changed;

    if (s->have && now_ms - s->checked_ms < USB_DIAG_PERIOD_MS)
        return false;
    s->checked_ms = now_ms;
    s->moving = !s->have || cur->hb != s->last_hb;
    s->last_hb = cur->hb;
    changed = !s->have || s->moving != s->shown_moving || !same(cur, &s->shown);
    if (!changed && now_ms - s->printed_ms < USB_DIAG_REPEAT_MS)
        return false;
    s->have = true;
    s->shown = *cur;
    s->shown_moving = s->moving;
    s->printed_ms = now_ms;
    return true;
}

int usb_diag_format(char *buf, size_t n, const struct usb_diag *s, const struct usb_diag_snap *c)
{
    return snprintf(buf, n,
                    "dbg: hb=%lu ep2 st=%u cmpl=%u nrdy=%u hwo=0x%x depcmd=0x%x gevntcount=0x%x dsts=0x%x halt=%u tadfu paws=%u echo=%u/%u defer=%u kick=%u%s",
                    (unsigned long)c->hb, c->started, c->cmpl, c->nrdy, c->hwo, c->depcmd, c->gevntcount, c->dsts, c->dsts >> 22 & 1, c->paws, c->echo_n, c->echo_max,
                    c->deferred, c->kicks, s->moving ? "" : " HB-FROZEN");
}

static int fmt_idle(char *buf, size_t n, u32 ms)
{
    return ms == 0xffffffffu ? snprintf(buf, n, "-") : snprintf(buf, n, "%ums", ms);
}

static int fmt_in(char *buf, size_t n, const char *name, const struct usb_diag_in *e)
{
    char idle[16];

    fmt_idle(idle, sizeof idle, e->idle_ms);
    return snprintf(buf, n, "%s st=%u fl=%u q=%u cmpl=%u nrdy=%u hwo=0x%x depcmd=0x%x cmd=0x%x/st%u err=%u idle=%s kick=%u rst=%u rec=%u", name, e->started, e->flagged,
                    e->used, e->cmpl, e->nrdy, e->hwo, e->depcmd, e->last_cmd, e->last_status, e->cmd_err, idle, e->kicks, e->restarts, e->recovers);
}

int usb_diag_format_in(char *buf, size_t n, const struct usb_diag_snap *c)
{
    char idle[16];
    int w = snprintf(buf, n, "dbg: in ");

    if (w < 0 || (size_t)w >= n)
        return w;
    w += fmt_in(buf + w, n - w, "ep3", &c->in[0]);
    if ((size_t)w >= n)
        return w;
    w += snprintf(buf + w, n - w, " | ");
    if ((size_t)w >= n)
        return w;
    w += fmt_in(buf + w, n - w, "ep5", &c->in[1]);
    if ((size_t)w >= n)
        return w;
    fmt_idle(idle, sizeof idle, c->out_idle_ms);
    return w + snprintf(buf + w, n - w, " | outidle=%s cfg=%u", idle, c->configured);
}

int usb_diag_format_kis(char *buf, size_t n, const struct usb_diag_snap *c)
{
    return snprintf(buf, n,
                    "dbg: kis defer=%u sq=%u pend=%u ch0 tx=%u fl=%u ch1 tx=%u fl=%u con=%s pushbusy=%u pushw=%u mask=0x%x rearm=%u ebusy=%u drop=%u err=%u pushfr=%u unh=%u/0x%08x",
                    c->defer_len, c->sq_n, c->pending, c->ch_tx[0], c->ch_flags[0], c->ch_tx[1], c->ch_flags[1], c->con_behind ? "behind" : "ok", c->push_busy,
                    c->push_writes, c->push_mask, c->push_rearms, c->k_ebusy, c->k_drop_busy, c->k_send_err, c->k_push, c->unhandled, c->last_unhandled);
}

int usb_diag_format_obl(char *buf, size_t n, const struct usb_diag_snap *c, bool hb_moving)
{
    char ii[16], oi[16];

    fmt_idle(ii, sizeof ii, c->in[0].idle_ms);
    fmt_idle(oi, sizeof oi, c->out_idle_ms);
    return snprintf(buf, n,
                    "obl: in txq=%u sent=%u busy=%u q=%u cmpl=%u nrdy=%u hwo=0x%x depcmd=0x%x st%u idle=%s kick/rst/rec=%u/%u/%u | out cmpl=%u nrdy=%u hwo=0x%x idle=%s rx=%u | dsts=0x%x cfg=%u hb=%lu%s",
                    c->obl_txq, c->obl_tx, c->obl_busy, c->in[0].used, c->in[0].cmpl, c->in[0].nrdy, c->in[0].hwo, c->in[0].depcmd, c->in[0].last_status, ii, c->in[0].kicks,
                    c->in[0].restarts, c->in[0].recovers, c->cmpl, c->nrdy, c->hwo, oi, c->obl_rx, c->dsts, c->configured, (unsigned long)c->hb, hb_moving ? "" : " HB-FROZEN");
}

int usb_diag_format_obl2(char *buf, size_t n, const struct usb_diag_snap *c)
{
    int w = snprintf(buf, n, "obl: ctl n=%u last4=", c->setup_n);

    for (u32 k = 0; k < 4 && w >= 0 && (size_t)w < n; k++) {
        u32 i = (c->setup_n + 3 - k) % 4; /* newest first */
        u32 a = c->setup_w[2 * i], b = c->setup_w[2 * i + 1];

        if (k >= c->setup_n)
            break;
        w += snprintf(buf + w, n - w, "%s%02x%02x%02x%02x%02x%02x%02x%02x:%02x", k ? "," : "", a & 0xff, a >> 8 & 0xff, a >> 16 & 0xff, a >> 24, b & 0xff, b >> 8 & 0xff, b >> 16 & 0xff, b >> 24,
                      c->setup_ph >> (8 * i) & 0xff);
    }
    if (w < 0 || (size_t)w >= n)
        return w;
    return w + snprintf(buf + w, n - w, " | rst=%u disc=%u ulst=%u lnk=%u erratic=%u halt=%u gev=0x%x", c->d_resets, c->d_disc, c->d_ulst, c->d_link, c->d_erratic, c->d_halted, c->gevntcount);
}

int usb_diag_format_obl3(char *buf, size_t n, const struct usb_diag_snap *c)
{
    static const char *const st[] = {"SETUP", "DATA_IN", "DATA_OUT", "STATUS_IN", "STATUS_OUT"};

    return snprintf(buf, n, "obl: ep0 st=%s setup=%u dnrdy=%u ddone=%u snrdy=%u sdone=%u lastn=ep%u/st%u ev=0x%08x unh=%u/0x%08x", c->ep0_state < 5 ? st[c->ep0_state] : "?", c->ep0_n[0],
                    c->ep0_n[1], c->ep0_n[2], c->ep0_n[3], c->ep0_n[4], c->ep0_last_nrdy >> 8, c->ep0_last_nrdy & 0xff, c->ep0_last_ev, c->unhandled, c->last_unhandled);
}

int usb_diag_format_obl4(char *buf, size_t n, const struct usb_diag_snap *c)
{
    return snprintf(buf, n, "obl: rx cmpl=%u short=%u last=%u max=%u frames=%u badcrc=%u partial=%u pdata=%u porder=%u acks=%u txmax=%u xcfb=%u/%u rafail=%u cerr=%u obytes=%u fed=%u zero=%u xci=%u", c->cmpl, c->out_short, c->out_last, c->out_max, c->obl_frames,
                    c->obl_bad_crc, c->obl_partial, c->obl_pdata, c->obl_porder, c->obl_acks, c->obl_txmax, c->in_xcfb, c->out_xcfb, c->out_rafail, c->out_cerr, c->out_bytes, c->obl_fed, c->out_zero, c->out_xci);
}
