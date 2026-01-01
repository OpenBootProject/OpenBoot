/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The pure half of the on-screen USB link events: the text of each record, its level and the per-kind rate limit (usb_ev_core.h). */

#include "usb_ev_core.h"
#include "dbg/dbg_dwc3.h"
#include "usb_watch_core.h"
#include <stdio.h>

static const char *speed_name(u32 raw)
{
    static const char *const names[] = {"HS", "FS", "LS", "FS", "SS", "SS+"}; /* DSTS.CONNECTSPD */

    return raw < sizeof names / sizeof names[0] ? names[raw] : "?";
}

static const char *trigger_name(u32 t)
{
    static const char *const names[] = {
        [DWC3_TRIG_START] = "debug core start", [DWC3_TRIG_HANDOVER_ABORT] = "sideload handover aborted", [DWC3_TRIG_REENUM] = "reenum_tick",
        [DWC3_TRIG_RETRY] = "restart retry",    [DWC3_TRIG_MONITOR] = "monitor usb reset",                [DWC3_TRIG_RECOVER] = "recovery",
        [DWC3_TRIG_REATTACH] = "Type-C re-attach", [DWC3_TRIG_VDM] = "debug-USB VDM",
    };

    return t < DWC3_TRIG_N ? names[t] : "?";
}

static const char *end_name(u32 e)
{
    static const char *const names[] = {
        [DWC3_END_RESET] = "bus reset", [DWC3_END_DISCONNECT] = "disconnect", [DWC3_END_RESTART] = "core restart", [DWC3_END_HALT] = "handover halt",
        [DWC3_END_RECONFIG] = "new configuration",
    };

    return e < DWC3_END_N ? names[e] : "?";
}

int usb_ev_level(const struct dwc3_evrec *r)
{
    switch (r->kind) {
        case DWC3_EV_DISCONNECT:
        case DWC3_EV_ERRATIC:
        case DWC3_EV_CMD_FAIL:
        case DWC3_EV_LOST:
        case DWC3_EV_RESTART:
        case DWC3_EV_OUT_KICK:
        case DWC3_EV_IN_KICK:
        case DWC3_EV_FROZEN:
            return USB_EV_WARN;
        case DWC3_EV_RESTART_FAIL:
            return USB_EV_ERROR;
        case DWC3_EV_RECONNECT:
            return r->a == DWC3_RECONN_FAILED ? USB_EV_ERROR : r->a == DWC3_RECONN_DONE ? USB_EV_WARN : USB_EV_INFO;
        case DWC3_EV_INIT:
            return r->arg ? USB_EV_ERROR : USB_EV_INFO;
        default:
            return USB_EV_INFO;
    }
}

int usb_ev_format(char *buf, size_t n, const struct dwc3_evrec *r, u32 age_ms)
{
    int w;
    u32 a = r->a, b = r->b;

    switch (r->kind) {
        case DWC3_EV_CONNECT:
            w = snprintf(buf, n, "connected (%s)", speed_name(a));
            break;
        case DWC3_EV_BUS_RESET:
            w = snprintf(buf, n, "bus reset #%u", r->n);
            break;
        case DWC3_EV_DISCONNECT:
            w = snprintf(buf, n, "disconnect (link %s%s) #%u", usb_link_name(a), b ? ", session up" : "", r->n);
            break;
        case DWC3_EV_LINK:
            w = snprintf(buf, n, "link %s->%s #%u", usb_link_name(a), usb_link_name(b), r->n);
            break;
        case DWC3_EV_ERRATIC:
            w = snprintf(buf, n, "PHY error event (link %s) #%u", usb_link_name(a), r->n);
            break;
        case DWC3_EV_CMD_FAIL:
            if (b)
                w = snprintf(buf, n, "endpoint %u command 0x%x timed out #%u", a, r->arg, r->n);
            else
                w = snprintf(buf, n, "endpoint %u command 0x%x failed, status 0x%x #%u", a, r->arg, r->c, r->n);
            break;
        case DWC3_EV_LOST:
            w = snprintf(buf, n, "events lost: event ring overflow (%u bytes) #%u", r->arg, r->n);
            break;
        case DWC3_EV_RESTART:
            if (a == DWC3_TRIG_RECOVER)
                w = snprintf(buf, n, "core restart by recovery from %s (#%u)", dwc3_cause_name(b), r->n);
            else
                w = snprintf(buf, n, "core restart by %s (#%u)", trigger_name(a), r->n);
            break;
        case DWC3_EV_RESTART_FAIL:
            w = snprintf(buf, n, "core restart by %s failed, rc %d, retry in 1 s (#%u)", trigger_name(a), (int)r->arg, r->n);
            break;
        case DWC3_EV_INIT:
            if (r->arg)
                w = snprintf(buf, n, "core init by %s failed, rc %d", trigger_name(a), (int)r->arg);
            else
                w = snprintf(buf, n, "core init by %s", trigger_name(a));
            break;
        case DWC3_EV_HALT:
            w = snprintf(buf, n, "core halted for the sideload handover");
            break;
        case DWC3_EV_RECONNECT:
            switch (a) {
                case DWC3_RECONN_DONE:
                    w = snprintf(buf, n, "reconnect done (USB2 PHY suspend %s) #%u", b ? "was set, cleared" : "was clear", r->n);
                    break;
                case DWC3_RECONN_FAILED:
                    w = snprintf(buf, n, "reconnect failed, rc %d, retry in 1 s (USB2 PHY suspend %s) #%u", (int)r->arg, b ? "was set, cleared" : "was clear", r->n);
                    break;
                case DWC3_RECONN_LIVE:
                    w = snprintf(buf, n, "reconnect declined: session live");
                    break;
                case DWC3_RECONN_RESET_SEEN:
                    w = snprintf(buf, n, "reconnect declined: the host's bus reset has come");
                    break;
                case DWC3_RECONN_BUSY:
                    w = snprintf(buf, n, "reconnect declined: a restart is pending");
                    break;
                case DWC3_RECONN_DARK:
                    w = snprintf(buf, n, "reconnect declined: dark boot");
                    break;
                default:
                    w = snprintf(buf, n, "reconnect result %u", a);
                    break;
            }
            break;
        case DWC3_EV_OUT_KICK:
            w = snprintf(buf, n, "OUT endpoint quiet, UpdateTransfer %s (hwo 0x%x) #%u", a ? "failed, ring armed again" : "issued", r->arg, r->n);
            break;
        case DWC3_EV_IN_KICK: {
            const char *ep = a == 3 ? "0x81" : "0x82";

            switch (b) {
                case DWC3_INK_UPDATE:
                    w = snprintf(buf, n, "EP %s quiet with data queued, UpdateTransfer issued (hwo 0x%x) #%u", ep, r->arg, r->n);
                    break;
                case DWC3_INK_UPDATE_FAILED:
                    w = snprintf(buf, n, "EP %s quiet, UpdateTransfer failed (status %u), transfer ended and started again (hwo 0x%x) #%u", ep, r->c, r->arg, r->n);
                    break;
                case DWC3_INK_QUIET_RESTART:
                    w = snprintf(buf, n, "EP %s still quiet, transfer ended and started again (hwo 0x%x) #%u", ep, r->arg, r->n);
                    break;
                default:
                    w = snprintf(buf, n, "EP %s StartTransfer keeps failing (status %u), transfer ended and started again (hwo 0x%x) #%u", ep, r->c, r->arg, r->n);
                    break;
            }
            break;
        }
        case DWC3_EV_FROZEN:
            w = snprintf(buf, n, "frozen both ways (OUT hwo 0x%x, %s%s), recovering (#%u)", r->arg, a & DWC3_FRZ_PUSH_WEDGED ? "TADFU push stalled" : "",
                         a & DWC3_FRZ_IN_QUEUE ? (a & DWC3_FRZ_PUSH_WEDGED ? ", IN queue unread" : "IN queue unread") : "", r->n);
            break;
        case DWC3_EV_SESSION_OPEN:
            w = snprintf(buf, n, "KIS session open #%u", r->n);
            break;
        case DWC3_EV_SESSION_CLOSE:
            w = snprintf(buf, n, "KIS session closed by %s #%u", end_name(a), r->n);
            break;
        default:
            w = snprintf(buf, n, "event %u (%u %u %u) #%u", r->kind, a, b, r->c, r->n);
            break;
    }
    if (w >= 0 && (size_t)w < n && age_ms >= USB_EV_AGE_NOTE_MS) {
        int k = snprintf(buf + w, n - w, " (%u.%u s ago)", age_ms / 1000, age_ms % 1000 / 100);

        if (k > 0)
            w += k;
    }
    return w;
}

static void idle_text(char *b, size_t n, u32 ms)
{
    if (ms == DWC3_DIAG_NEVER)
        snprintf(b, n, "never");
    else
        snprintf(b, n, "%u ms", ms);
}

int usb_ev_format_frozen(char *buf, size_t n, const struct dwc3_frozen *f, u32 part, bool after)
{
    char i0[16], i1[16], i2[16];
    const char *tag = after ? " (after re-enumeration)" : "";
    int w, k;

    switch (part) {
        case 0:
            return snprintf(buf, n, "frozen #%u record%s: GSTS 0x%08x DSTS 0x%08x GEVNTCOUNT 0x%x DEPCMD ep2 0x%08x ep3 0x%08x ep5 0x%08x", f->n, tag, f->gsts,
                            f->dsts, f->gevntcount, f->depcmd[0], f->depcmd[1], f->depcmd[2]);
        case 1:
            idle_text(i0, sizeof i0, f->idle_ms[0]);
            idle_text(i1, sizeof i1, f->idle_ms[1]);
            idle_text(i2, sizeof i2, f->idle_ms[2]);
            return snprintf(buf, n, "frozen #%u rings: HWO out 0x%x 0x81 0x%x 0x82 0x%x, queued 0x81 %u 0x82 %u, last completion out %s 0x81 %s 0x82 %s", f->n,
                            f->hwo[0], f->hwo[1], f->hwo[2], f->used[0], f->used[1], i0, i1, i2);
        default:
            if (!f->dart_ok)
                return snprintf(buf, n, "frozen #%u dart-usb0: not read (no base, or the guarded read faulted)", f->n);
            w = snprintf(buf, n, "frozen #%u dart-usb0 +0x40..:", f->n);
            for (u32 i = 0; i < DWC3_FROZEN_DART_WORDS && w > 0 && (size_t)w < n; i++) {
                k = snprintf(buf + w, n - w, " %08x", f->dart_err[i]);
                w = k > 0 ? w + k : w;
            }
            k = (size_t)w < n ? snprintf(buf + w, n - w, " +0x1100..:") : 0;
            w = k > 0 ? w + k : w;
            for (u32 i = 0; i < DWC3_FROZEN_DART_WORDS && w > 0 && (size_t)w < n; i++) {
                k = snprintf(buf + w, n - w, " %08x", f->dart_win[i]);
                w = k > 0 ? w + k : w;
            }
            return w;
    }
}

int usb_ev_format_lost(char *buf, size_t n, u32 lost)
{
    return snprintf(buf, n, "%u USB events lost before the screen saw them", lost);
}

bool usb_ev_admit(struct usb_ev_limit *l, const struct dwc3_evrec *r, u32 now_ms)
{
    u32 k = r->kind < DWC3_EV_N ? r->kind : DWC3_EV_NONE;

    l->last[k] = *r;
    return ev_gate_admit(&l->gate[k], now_ms);
}

bool usb_ev_held_due(struct usb_ev_limit *l, u32 now_ms, struct dwc3_evrec *last, u32 *held)
{
    for (u32 k = 0; k < DWC3_EV_N; k++) {
        u32 h = ev_gate_due(&l->gate[k], now_ms);

        if (h) {
            *last = l->last[k];
            *held = h;
            return true;
        }
    }
    return false;
}

int usb_ev_format_held(char *buf, size_t n, const struct dwc3_evrec *last, u32 held)
{
    int w = usb_ev_format(buf, n, last, 0);

    if (held > 1 && w >= 0 && (size_t)w < n) {
        int k = snprintf(buf + w, n - w, " (+%u more held back)", held - 1);

        if (k > 0)
            w += k;
    }
    return w;
}
