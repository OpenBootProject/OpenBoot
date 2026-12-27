/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* P5 device-side MTP logic with no hardware access: RTKit AP side, DockChannel frame handling, HID keyboard decode.
 * Mirrors tools/ui_mtp_rtkit_openbootorder.py / ui_mtp_hid.py / ui_mtp_bridge.py (proven on the real M5). */

#include "ui_mtp.h"

#define UI_STATIC static UI_BX
#define T5A_FN UI_STATIC
#include "../../win/input/obhid/core/obhid_touch5a.h" /* the one 0x5a decoder, shared with obhid */

enum { EP_MGMT = 0, EP_CRASHLOG = 1, EP_SYSLOG = 2, EP_DEBUG = 3, EP_IOREPORT = 4, EP_OSLOG = 8 };

UI_BX void mtp_rtkit_init(struct mtp_rtkit *r, u64 iova, u32 pages16)
{
    r->next = iova;
    r->free16 = pages16;
    r->eps = 0;
    r->started = r->iop_power = r->ap_sent = r->booted = r->hello = r->unhandled = r->pool_fail = 0;
    r->want_ep = 0;
    r->eps_hi = 0;
    r->crashed = 0;
    for (int i = 0; i < 9; i++) {
        r->buf_iova[i] = 0;
        r->buf_pages[i] = 0;
    }
}

UI_STATIC u64 pool_alloc(struct mtp_rtkit *r, u32 n4k)
{
    u32 need = (n4k + 3) / 4;
    if (!need)
        need = 1;
    if (need > r->free16) {
        r->pool_fail = 1;
        return 0;
    }
    u64 a = r->next;
    r->next += (u64)need * 0x4000;
    r->free16 -= need;
    return a;
}

UI_STATIC void put(struct mtp_msg *out, u32 *n, u32 ep, u64 msg)
{
    if (*n < MTP_MAX_OUT) {
        out[*n].ep = ep;
        out[*n].msg = msg;
        (*n)++;
    }
}

UI_STATIC u32 mgmt(struct mtp_rtkit *r, u64 m, struct mtp_msg *out)
{
    u32 n = 0, typ = (u32)(m >> 52) & 0xFF;
    if (typ == 1) { /* HELLO: ack the peer's max version */
        u64 max = (m >> 16) & 0xFFFF, min = m & 0xFFFF;
        if (max > 12)
            max = 12; /* we speak RTKit management protocol 12 */
        if (min > 12 || max < 12) { /* macOS accepts only a range that contains 12 (RTBuddy _handleHello) */
            r->unhandled++;
            return 0;
        }
        r->hello = 1;
        put(out, &n, EP_MGMT, (2ULL << 52) | (max << 16) | max);
    } else if (typ == 8) { /* EPMAP: bitmap bits 31:0, base 34:32, DONE bit 51 */
        u64 base = (m >> 32) & 7;
        bool done = (m >> 51) & 1;
        if (base == 0)
            r->eps |= (u32)m;
        else if (base == 1)
            r->eps_hi |= (u32)m;
        put(out, &n, EP_MGMT, (8ULL << 52) | (base << 32) | (done ? (1ULL << 51) : 1ULL));
        if (done && !r->started) {
            r->started = 1;
            static const u8 order[5] = {EP_DEBUG, EP_CRASHLOG, EP_SYSLOG, EP_IOREPORT, EP_OSLOG};
            for (int i = 0; i < 5; i++)
                if (r->eps & (1u << order[i]))
                    put(out, &n, EP_MGMT, (5ULL << 52) | ((u64)order[i] << 32) | 2);
            if (r->want_ep >= 32 && r->want_ep < 64 && (r->eps_hi & (1u << (r->want_ep - 32))))
                put(out, &n, EP_MGMT, (5ULL << 52) | ((u64)r->want_ep << 32) | 2);
        }
    } else if (typ == 7) { /* IOP_PWR_STATE ack */
        r->iop_power = (u32)m & 0xFFFF;
        if (r->iop_power == 0x20 && !r->ap_sent) {
            r->ap_sent = 1;
            put(out, &n, EP_MGMT, (0xBULL << 52) | 0x20);
        }
    } else if (typ == 0xB) {
        r->booted = 1;
    } else {
        r->unhandled++;
    }
    return n;
}

UI_BX u64 mtp_pool_take(struct mtp_rtkit *r, u32 pages16)
{
    return pool_alloc(r, pages16 * 4); /* host-requested buffer (e.g. the trackpad firmware blob) from the mapped pool */
}

UI_BX u32 mtp_rtkit_handle(struct mtp_rtkit *r, u32 ep, u64 m, struct mtp_msg *out)
{
    u32 n = 0, typ = (u32)(m >> 52);
    if (ep == EP_MGMT)
        return mgmt(r, m, out);
    if (ep == EP_OSLOG) { /* Asahi's OSLog_GetBuf: type 63:56, size (4K pages) 55:48, iova>>12 in 47:0 */
        if ((m >> 56) == 1 && !(m & ((1ULL << 48) - 1))) {
            u64 size = (m >> 48) & 0xFF, a = pool_alloc(r, (u32)size);
            if (a) {
                r->buf_iova[ep] = a;
                r->buf_pages[ep] = ((u32)size + 3) / 4;
                put(out, &n, ep, (1ULL << 56) | (size << 48) | (a >> 12));
            }
        }
        return n;
    }
    if (typ == 1 && (ep == EP_CRASHLOG || ep == EP_SYSLOG || ep == EP_DEBUG || ep == EP_IOREPORT)) {
        u64 n4k = (m >> 44) & 0xFF;
        if (m & ((1ULL << 44) - 1)) {
            if (ep == EP_CRASHLOG && r->buf_iova[EP_CRASHLOG]) { /* the crash-log buffer is ours already: this is the IOP's crash report (hardware run sl-c24: ep1 0x10210000004000 after the handshake) */
                r->crashed = 1;
                r->crash_msg = m;
                return 0;
            }
            /* the firmware brought its own buffer: nothing to answer (m1n1: a buffer the firmware names is its own) */
            return n;
        }
        u64 a = pool_alloc(r, (u32)n4k);
        if (a) {
            r->buf_iova[ep] = a;
            r->buf_pages[ep] = ((u32)n4k + 3) / 4;
            put(out, &n, ep, (1ULL << 52) | (n4k << 44) | a);
        }
        return n;
    }
    if ((ep == EP_SYSLOG && typ == 5) || (ep == EP_IOREPORT && (typ == 8 || typ == 0xC))) {
        put(out, &n, ep, m); /* must be acknowledged by echo or the IOP queue fills */
        return n;
    }
    if (ep == EP_SYSLOG && typ == 8)
        return 0; /* SYSLOG_INIT: entry size / count, nothing to answer */
    r->unhandled++;
    return 0;
}

/* ---- DockChannel frames ---- */

UI_BX int mtp_frame_hdr(const u8 *h, struct mtp_frame *f)
{
    if (h[0] != 8)
        return -1;
    f->type = h[1];
    f->size = (u32)h[2] | ((u32)h[3] << 8);
    f->seq = h[4];
    f->iface = h[5];
    return ((f->size + 3) & ~3u) > MTP_MAX_PAYLOAD ? -2 : 0;
}

UI_STATIC u32 le32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }

UI_BX u32 mtp_csum(const u8 *p, u32 len)
{
    u32 s = 0;
    for (u32 i = 0; i + 4 <= len; i += 4)
        s += le32(p + i);
    return 0xFFFFFFFFu - s;
}

UI_BX u32 mtp_build_frame(u8 *o, u32 seq, u32 iface, u32 flags, const u8 *body, u32 blen)
{
    u32 msg = (8 + blen + 3) & ~3u, total = 8 + msg;
    for (u32 i = 0; i < total; i++)
        o[i] = 0;
    o[0] = 8; o[1] = 0x11; o[2] = (u8)msg; o[3] = (u8)(msg >> 8); o[4] = (u8)seq; o[5] = (u8)iface;
    o[8] = (u8)flags; o[9] = (u8)(flags >> 8); o[10] = (u8)blen; o[11] = (u8)(blen >> 8);
    for (u32 i = 0; i < blen; i++)
        o[16 + i] = body[i];
    u32 c = mtp_csum(o, total);
    o[total] = (u8)c; o[total + 1] = (u8)(c >> 8); o[total + 2] = (u8)(c >> 16); o[total + 3] = (u8)(c >> 24);
    return total + 4;
}

UI_BX u32 mtp_build_enable(u8 *o, u32 seq, u32 dev)
{
    u8 b[2];
    b[0] = 0xB4;
    b[1] = (u8)dev;
    return mtp_build_frame(o, seq, 0, 0x80, b, 2);
}

/* ---- HID keyboard (report id 1: modifiers, reserved, 6 usages) ---- */

UI_STATIC int nav_key(u8 usage)
{
    if (usage == 0x28) return UIK_ENTER;
    if (usage == 0x29) return UIK_ESC;
    if (usage == 0x2B) return UIK_TAB;
    if (usage == 0x2C) return UIK_SPACE;
    if (usage == 0x4F) return UIK_RIGHT;
    if (usage == 0x50) return UIK_LEFT;
    if (usage == 0x51) return UIK_DOWN;
    if (usage == 0x52) return UIK_UP;
    if (usage >= 0x3A && usage <= 0x3D) return UIK_F1 + (usage - 0x3A);
    if (usage == 0x4B) return UIK_PGUP;
    if (usage == 0x4D) return UIK_END;
    if (usage == 0x4E) return UIK_PGDN;
    return 0;
}

static const char k_plain[] = "abcdefghijklmnopqrstuvwxyz1234567890"; /* usages 0x04..0x27 */
static const char k_shdig[] = ")!@#$%^&*(";                           /* shifted 0,1..9 */
static const char k_punct[12][2] = {{'-', '_'}, {'=', '+'}, {'[', '{'}, {']', '}'}, {'\\', '|'}, {0, 0},
                                    {';', ':'}, {'\'', '"'}, {'`', '~'}, {',', '<'}, {'.', '>'}, {'/', '?'}}; /* 0x2D..0x38 */

UI_STATIC char usage_char(u8 u, bool shift)
{
    if (u >= 0x04 && u <= 0x1D)
        return shift ? (char)(k_plain[u - 4] - 32) : k_plain[u - 4];
    if (u >= 0x1E && u <= 0x27)
        return shift ? k_shdig[(u - 0x1D) % 10] : k_plain[u - 4];
    if (u >= 0x2D && u <= 0x38)
        return k_punct[u - 0x2D][shift ? 1 : 0];
    return 0;
}

UI_STATIC void kbd_report(struct mtp_dc *d, const u8 *b, u32 len, struct ui_event *ev, u32 maxev, u32 *nev)
{
    if (len < 9 || b[0] != 1)
        return;
    bool shift = (b[1] & 0x22) != 0;
    u8 now[8];
    for (int i = 0; i < 6; i++)
        now[i] = b[3 + i];
    for (int i = 0; i < 6; i++) {
        u8 k = now[i];
        bool held = false;
        if (!k)
            continue;
        for (int j = 0; j < 6; j++)
            if (d->prev[j] == k)
                held = true;
        if (held || *nev >= maxev)
            continue;
        int nav = nav_key(k);
        char c = nav ? 0 : usage_char(k, shift);
        if (!nav && !c)
            continue;
        struct ui_event *e = &ev[(*nev)++];
        e->type = UIE_KEY;
        e->key = nav ? (u8)nav : (u8)UIK_CHAR;
        e->mods = nav ? 0 : (u16)(u8)c;
        e->dx = e->dy = 0;
        e->buttons = 0;
        e->wheel = 0;
    }
    for (int i = 0; i < 6; i++)
        d->prev[i] = now[i];
    d->reports++;
}

/* ---- multi-touch (iface 1, report id 0x75: 38-byte header, 30 bytes per finger; layout from Asahi's hid-magicmouse, verified
 * against the live M5: n at +22, click bit at +23, finger x at +4, y at +6, touch major at +18). Port of tools/ui_mtp_touch.py
 * touch_to_events (the test compares both). One finger: relative pointer, two fingers: wheel -> UP/DOWN keys. ---- */

#define T_GAIN_NUM 1
#define T_GAIN_DEN 4
#define T_DEAD 24
#define T_TAP_MS 180   /* a tap is shorter than this ... */
#define T_TAP_MOVE 150 /* ... and moves less than ~1.5 mm; anything else is a pointer move */
#define T_CLICK_DOWN 300 /* finger pressure (u16 at finger+26) that counts as a physical click; measured on the M5: touches stay < 256, clicks 256..520+ */
#define T_CLICK_UP 220
#define T_MAX_STEP 3000
#define T_WHEEL_STEP 250

UI_STATIC s32 le16s(const u8 *p) { return (s16)((u32)p[0] | ((u32)p[1] << 8)); }
UI_STATIC s32 iabs(s32 v) { return v < 0 ? -v : v; }

/* quotient truncated toward zero, remainder keeps the sign of acc (as the Python _scale) */
UI_STATIC s32 scale(s32 acc, s32 den, s32 *rem)
{
    s32 q = iabs(acc) / den;
    q = acc >= 0 ? q : -q;
    *rem = acc - q * den;
    return q;
}

UI_STATIC void ev_clear(struct ui_event *e, u8 type)
{
    e->type = type;
    e->key = 0;
    e->mods = 0;
    e->dx = e->dy = 0;
    e->buttons = 0;
    e->wheel = 0;
}

UI_STATIC void touch_report(struct mtp_dc *d, const u8 *b, u32 len, struct ui_event *ev, u32 maxev, u32 *nev)
{
    if (len < 38 || b[0] != 0x75)
        return;
    u32 n = b[22];
    if (n > 16 || (len - 38) / 30 < n)
        return;
    s32 sx = 0, sy = 0, live = 0, pmax = 0;
    for (u32 i = 0; i < n; i++) {
        const u8 *f = b + 38 + 30 * i;
        if (f[18] | f[19]) { /* touch major != 0: finger down */
            sx += le16s(f + 4);
            sy += le16s(f + 6);
            live++;
            s32 pr = (s32)((u32)f[26] | ((u32)f[27] << 8));
            if (pr > pmax)
                pmax = pr;
        }
    }
    /* byte 23 is NOT the click: on the M5 it only says 'a finger is on the pad'. The physical click arrives as a separate mouse report (id 2). */
    s32 mode = (live == 1 || live == 2) ? live : 0;
    /* byte 23 bit 0 is the physical click (Asahi's tp_header button). Proven on the M5 with 1,2,3..8 clicks in bursts while
     * the finger stayed on the pad: the event log showed exactly that many b23 0->1->0 pairs per burst. */
    s32 prev_buttons = d->t_buttons, buttons = b[23] & 1, dx = 0, dy = 0, wheel = 0;
    (void)pmax;
    d->t_buttons = buttons;
    if (mode == 0) {
        d->t_mode = 0;
        d->t_remx = d->t_remy = 0;
    } else {
        s32 ax = mode == 2 ? (sx >> 1) : sx, ay = mode == 2 ? (sy >> 1) : sy; /* floor division, as Python */
        s32 ddx = ax - d->t_ax, ddy = ay - d->t_ay;
        s32 big = iabs(ddx) > iabs(ddy) ? iabs(ddx) : iabs(ddy);
        if (mode != d->t_mode || big > T_MAX_STEP) {
            d->t_mode = mode;
            d->t_ax = ax;
            d->t_ay = ay;
            d->t_remx = d->t_remy = 0;
        } else if ((mode == 2 ? iabs(ddy) : big) < T_DEAD) {
            /* keep the anchor so slow drift still accumulates */
        } else if (mode == 1) {
            dx = scale(d->t_remx + ddx * T_GAIN_NUM, T_GAIN_DEN, &d->t_remx);
            dy = scale(d->t_remy - ddy * T_GAIN_NUM, T_GAIN_DEN, &d->t_remy);
            d->t_ax = ax;
            d->t_ay = ay;
        } else {
            s32 steps = scale(d->t_remy + ddy, T_WHEEL_STEP, &d->t_remy);
            wheel = -steps; /* natural scrolling: fingers up -> content up */
            d->t_remx = 0;
            d->t_ax = ax;
            d->t_ay = ay;
        }
    }
    if (buttons != prev_buttons)
        dx = dy = 0; /* pressing flattens the finger and shifts its centre: no pointer jump on click/release */
    dx = dx < -32768 ? -32768 : (dx > 32767 ? 32767 : dx);
    dy = dy < -32768 ? -32768 : (dy > 32767 ? 32767 : dy);
    if ((dx || dy || buttons != prev_buttons) && *nev < maxev) {
        struct ui_event *e = &ev[(*nev)++];
        ev_clear(e, UIE_PTR);
        e->dx = (s16)dx;
        e->dy = (s16)dy;
        e->buttons = (u8)buttons;
    }
    for (s32 k = 0; k < (wheel < 0 ? -wheel : wheel) && k < 4 && *nev < maxev; k++) {
        struct ui_event *e = &ev[(*nev)++];
        ev_clear(e, UIE_KEY);
        e->key = wheel > 0 ? UIK_UP : UIK_DOWN;
    }
}

UI_STATIC void ev_push(struct mtp_dc *d, u8 kind, const u8 *data, u32 n)
{
    u8 *e = d->ev[d->ev_n & 63];
    e[0] = (u8)d->now_ms; e[1] = (u8)(d->now_ms >> 8); e[2] = (u8)(d->now_ms >> 16); e[3] = (u8)(d->now_ms >> 24);
    e[4] = kind;
    for (u32 i = 0; i < 11; i++)
        e[5 + i] = i < n ? data[i] : 0;
    d->ev_n++;
}

/* A touch message in the M5 Max's 0x5a format becomes the 0x75 one in place (p has room for cap bytes). Returns the message size. */
UI_BX u32 mtp_touch_fix(u32 iface, u8 *p, u32 size, u32 cap)
{
    u8 o[T5A_OUT_MAX];

    if (iface != MTP_TOUCH || size < 8 || (p[0] | p[1]) || cap < 8 + T5A_OUT_MAX)
        return size;
    u32 len = (u32)p[2] | ((u32)p[3] << 8);
    if (8 + len > size)
        return size;
    u32 n = touch5a_to_75(p + 8, len, o);
    if (!n)
        return size;
    p[2] = (u8)n;
    p[3] = (u8)(n >> 8);
    for (u32 i = 0; i < n; i++)
        p[8 + i] = o[i];
    return 8 + n;
}

UI_BX u32 mtp_dc_rx(struct mtp_dc *d, u32 iface, const u8 *p, u32 size, struct ui_event *ev, u32 maxev, u32 *nev)
{
    u32 act = 0;
    *nev = 0;
    if (size < 8)
        return 0;
    u32 flags = (u32)p[0] | ((u32)p[1] << 8), len = (u32)p[2] | ((u32)p[3] << 8);
    if (8 + len > size)
        return 0;
    const u8 *body = p + 8;
    if (iface < 8)
        d->ifcnt[iface]++;
    if (iface != MTP_KEYBOARD && iface != 5) { /* the idle accelerometer stream is only counted */
        if (iface == MTP_TOUCH && flags == 0 && len >= 66 && body[0] == 0x75) {
            /* touch frames: log only when a state byte changes (finger count, flags, force, first finger state / pressure high byte) */
            u8 sg[11] = {body[22], body[23], body[24], body[26], body[37], len > 39 ? body[39] : 0, len > 65 ? body[65] : 0,
                         len > 66 ? body[66] : 0, 0, 0, 0};
            u32 s = 0;
            for (int i = 0; i < 8; i++)
                s = s * 31 + sg[i];
            if (s != d->sig || d->ev_n == 0) {
                d->sig = s;
                ev_push(d, 1, sg, 8);
            }
        } else if (!(iface == MTP_TOUCH && flags == 0 && len >= 1 && body[0] == 0x75)) {
            u8 dt[11] = {(u8)flags, len > 255 ? 255 : (u8)len, len > 0 ? body[0] : 0, len > 1 ? body[1] : 0, len > 2 ? body[2] : 0,
                         len > 3 ? body[3] : 0, len > 4 ? body[4] : 0, len > 5 ? body[5] : 0, len > 6 ? body[6] : 0, 0, 0};
            ev_push(d, (u8)(0x10 | iface), dt, 9);
        }
    }
    if (iface == 0 && flags == 0 && len >= 4 && body[0] == 0xF0 && body[3] < 8) { /* keep every announced descriptor whole */
        u32 dev = body[3], keep = len > 512 ? 512 : len;
        for (u32 i = 0; i < keep; i++)
            d->desc[dev][i] = body[i];
        d->desc_len[dev] = (u16)keep;
    }
    if (!(iface == MTP_KEYBOARD && flags == 0)) { /* keep a trace of everything but key reports */
        u8 *t = d->trace + (d->trace_n & 7) * 32;
        t[0] = (u8)iface; t[1] = (u8)flags; t[2] = len > 255 ? 255 : (u8)len; t[3] = 0;
        for (u32 i = 0; i < 24; i++)
            t[4 + i] = i < len ? body[i] : 0;
        t[28] = p[4]; t[29] = p[5]; t[30] = p[6]; t[31] = p[7]; /* return code of the message (acks carry the status here) */
        d->trace_n++;
    }
    if (iface == 0 && flags == 0x80) {
        d->acks++;
    } else if (iface == 0 && flags == 0 && len >= 2) {
        if (body[0] == 0xF0 && len >= 4 && body[3] == MTP_KEYBOARD) {
            d->kbd_init = 1;
            if (!d->enable_sent) {
                d->enable_sent = 1;
                act |= MTP_ACT_ENABLE_KBD;
            }
        } else if (body[0] == 0xF0 && len >= 4 && body[3] == MTP_TOUCH) {
            if (!d->touch_enable_sent) {
                d->touch_enable_sent = 1;
                act |= MTP_ACT_ENABLE_TOUCH;
            }
        } else if (body[0] == 0xF1 && body[1] == MTP_KEYBOARD) {
            d->kbd_ready = 1;
        } else if (body[0] == 0xF1 && body[1] == MTP_TOUCH) {
            d->touch_ready = 1;
        } else if (body[0] == 0xA0) {
            d->gpio_reqs++;
        }
    } else if (iface == MTP_KEYBOARD && flags == 0) {
        kbd_report(d, body, len, ev, maxev, nev);
    } else if (iface == MTP_TOUCH && flags == 0 && len >= 1 && body[0] != 0x75) {
        /* anything but the 0x75 multi-touch frame: keep the latest for inspection; id 2 is the HID Mouse collection of iface 1
         * (buttons byte, dx, dy): never seen on the M5 - the click is the finger pressure in the 0x75 frame */
        d->oth_n++;
        d->oth_len = len;
        for (u32 i = 0; i < 16; i++)
            d->oth_raw[i] = i < len ? body[i] : 0;
    } else if (iface == MTP_TOUCH && flags == 0) {
        d->touch_reports++;
        d->touch_new = 1;
        touch_report(d, body, len, ev, maxev, nev);
        d->touch_len = len;
        for (u32 i = 0; i < 128; i++)
            d->touch_raw[i] = i < len ? body[i] : 0;
    }
    return act;
}

UI_BX void mtp_rtkit_want_ep(struct mtp_rtkit *r, u32 ep) { r->want_ep = ep; }

/* ---- console limits ---- */

UI_BX bool mtp_budget_take(struct mtp_budget *b, u32 now_ms, u32 burst, u32 period_ms)
{
    if (b->n < burst) {
        b->n++;
        b->last_ms = now_ms;
        return true;
    }
    if (now_ms - b->last_ms < period_ms)
        return false;
    b->last_ms = now_ms;
    return true;
}

/* The running IOP toggles CPU_STATUS between 4c, 4d, 6c and 6d by itself (48 is the same state before the first toggle). */
UI_BX bool mtp_asc_notable(u32 prev_ctl, u32 prev_st, u32 ctl, u32 st)
{
    bool normal = st == 0x48 || st == 0x4c || st == 0x4d || st == 0x68 || st == 0x6c || st == 0x6d;
    return ctl != prev_ctl || (st != prev_st && !normal);
}

/* ---- SMC endpoint messages ---- */

UI_BX u64 smc_msg_initialize(u32 id) { return 0x17 | ((u64)(id & 15) << 12); }

UI_BX u64 smc_msg_write_key(u32 id, u32 key, u32 size)
{
    return 0x11 | ((u64)(id & 15) << 12) | ((u64)(size & 0xFF) << 16) | ((u64)key << 32);
}

UI_BX u64 smc_msg_key_info(u32 id, u32 key) { return 0x13 | ((u64)(id & 15) << 12) | ((u64)key << 32); }

UI_BX u32 smc_result(u64 msg, u32 *id, u32 *size, u32 *value)
{
    *id = (u32)(msg >> 12) & 15;
    *size = (u32)(msg >> 16) & 0xFFFF;
    *value = (u32)(msg >> 32);
    return (u32)msg & 0xFF;
}
