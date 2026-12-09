// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* W3 part B2: the external displays of the full display path (agx_xdisp.h). Pure: no OS call, no global, no sleep. */
#include "agx_xdisp.h"

_Bool agx_xdisp_is_ext(uint32_t d)
{
    return d >= AGX_DFLIP_DISP_EXT_FIRST && d < AGX_DFLIP_DISP_EXT_FIRST + AGX_XDISP_N;
}

_Bool agx_xdisp_mode_ok_q16(uint32_t w, uint32_t h, uint32_t hz_q16)
{
    uint64_t milli = ((uint64_t)hz_q16 * 1000u) >> 16;

    if (w < 64u || h < 64u || w > AGX_XDISP_DIM_MAX || h > AGX_XDISP_DIM_MAX || (uint64_t)w * h * 4u > AGX_XDISP_SURFACE_MAX)
        return 0;
    return milli >= AGX_XDISP_HZ_MIN_MILLI && milli <= (uint64_t)AGX_XDISP_HZ_MAX * 1000u + AGX_XDISP_HZ_CAP_SLACK_MILLI;
}

_Bool agx_xdisp_mode_ok(uint32_t w, uint32_t h, uint32_t hz)
{
    return hz <= 0xffffu && agx_xdisp_mode_ok_q16(w, h, hz << 16);
}

void agx_xdisp_init(struct agx_xdisp *x)
{
    *x = (struct agx_xdisp){0};
}

static struct agx_xdisp_child *xd_child(struct agx_xdisp *x, uint32_t d)
{
    return agx_xdisp_is_ext(d) ? &x->c[d - AGX_DFLIP_DISP_EXT_FIRST] : NULL;
}

const struct agx_xdisp_child *agx_xdisp_child(const struct agx_xdisp *x, uint32_t d)
{
    return agx_xdisp_is_ext(d) ? &x->c[d - AGX_DFLIP_DISP_EXT_FIRST] : NULL;
}

static void xd_log(struct agx_xdisp_act *a, enum agx_xdisp_log l, enum agx_xdisp_why why, uint32_t w, uint32_t h, uint32_t hz, uint32_t gen)
{
    /* one line per update: a disconnect, or a not-offered mode over the connect line, replaces what is there; any other later line does not overwrite an earlier one */
    if (a->log != AGX_XDISP_LOG_NONE && l != AGX_XDISP_LOG_DISCONNECT && !(l == AGX_XDISP_LOG_NOT_OFFERED && a->log == AGX_XDISP_LOG_CONNECT))
        return;
    a->log = l;
    a->why = why;
    a->log_w = w;
    a->log_h = h;
    a->log_hz = hz;
    a->log_gen = gen;
}

static void xd_disconnect(struct agx_xdisp_child *c, struct agx_xdisp_act *a, enum agx_xdisp_why why)
{
    if (c->connected) {
        c->connected = 0;
        c->mode_offered = 0;
        c->n_disconnect++;
        a->disconnect = 1;
        a->log = AGX_XDISP_LOG_NONE; /* the disconnect line wins */
        xd_log(a, AGX_XDISP_LOG_DISCONNECT, why, c->w, c->h, c->hz, c->mode_gen);
    }
    c->w = c->h = c->hz = 0;
    c->not_offered_logged = 0;
    c->set_pending = 0;
}

void agx_xdisp_update(struct agx_xdisp *x, uint32_t d, const struct agx_dflip_xprobe *p, uint64_t now_us, struct agx_xdisp_act *a)
{
    struct agx_xdisp_child *c = xd_child(x, d);
    _Bool up;

    *a = (struct agx_xdisp_act){0};
    if (!c)
        return;
    a->d = d;
    if (!p) {
        xd_disconnect(c, a, AGX_XDISP_WHY_NO_ANSWER);
        c->linked = 0;
        c->set_tried = 0;
        c->state = AGX_DFLIP_XS_ABSENT;
        return;
    }
    /* a state lower than before while it was connected is a disconnect even when the bits still look up (DISPLAY_EV of a link that was released and is coming back) */
    up = p->linked && p->modeset && !p->dead && p->w != 0 && p->h != 0;
    if (!p->linked || p->dead)
        c->set_tried = 0; /* the next LINKED edge may ask again */
    if (p->dead) {
        xd_disconnect(c, a, AGX_XDISP_WHY_DEAD);
    } else if (!p->linked) {
        xd_disconnect(c, a, AGX_XDISP_WHY_LINK);
    } else if (!up) {
        if (c->connected)
            xd_disconnect(c, a, c->state > p->state ? AGX_XDISP_WHY_STATE : AGX_XDISP_WHY_MODE_LOST);
    } else {
        _Bool was = c->connected;
        _Bool ok = agx_xdisp_mode_ok(p->w, p->h, p->hz);

        if (was && p->mode_gen != c->mode_gen) {
            /* another SET edge while connected: the mode (or a new link) behind the child is not the one it was built for */
            a->mode_changed = 1;
            xd_log(a, AGX_XDISP_LOG_MODE_CHANGE, AGX_XDISP_WHY_NONE, p->w, p->h, p->hz, p->mode_gen);
        }
        c->connected = 1;
        c->mode_offered = ok;
        c->w = p->w;
        c->h = p->h;
        c->hz = p->hz;
        c->mode_gen = p->mode_gen;
        c->set_pending = 0; /* the mode is SET: the end of a SET_MODE we asked for, or EL2's own */
        if (!was) {
            c->n_connect++;
            a->connect = 1;
            xd_log(a, AGX_XDISP_LOG_CONNECT, AGX_XDISP_WHY_NONE, p->w, p->h, p->hz, p->mode_gen);
        }
        if (!ok && !c->not_offered_logged) {
            c->not_offered_logged = 1;
            c->n_not_offered++;
            xd_log(a, AGX_XDISP_LOG_NOT_OFFERED, AGX_XDISP_WHY_NONE, p->w, p->h, p->hz, p->mode_gen);
        } else if (ok)
            c->not_offered_logged = 0;
    }

    /* SET_MODE: LINKED, no mode, the mode machine idle or failed, once per LINKED edge */
    if (c->set_pending) {
        if (p->mm_stage >= AGX_DFLIP_MM_HPD && p->mm_stage <= AGX_DFLIP_MM_MODE)
            c->set_ran = 1; /* the machine left IDLE / FAILED: a FAILED seen from now on is the end of this attempt, not a stale one */
        if (c->set_ran && p->mm_stage == AGX_DFLIP_MM_FAILED) {
            c->set_pending = 0;
            c->n_set_fail++;
            xd_log(a, AGX_XDISP_LOG_SET_FAIL, AGX_XDISP_WHY_MM_FAILED, 0, 0, 0, 0);
        } else if (now_us - c->set_us >= AGX_XDISP_SET_CEIL_US) {
            c->set_pending = 0;
            c->n_set_fail++;
            xd_log(a, AGX_XDISP_LOG_SET_FAIL, AGX_XDISP_WHY_CEILING, 0, 0, 0, 0);
        }
    } else if (!p->dead && p->linked && !p->modeset && !c->set_tried && (p->mm_stage == AGX_DFLIP_MM_IDLE || p->mm_stage == AGX_DFLIP_MM_FAILED)) {
        c->set_tried = 1;
        c->set_pending = 1;
        c->set_ran = 0;
        c->set_us = now_us;
        c->n_set++;
        a->set_mode = 1;
        a->set_w = 0; /* the native request: EL2 picks the monitor's own biggest mode within the cap from the DCP's list */
        a->set_h = 0;
        a->set_hz = AGX_XDISP_NATIVE_HZ_CAP;
        xd_log(a, AGX_XDISP_LOG_SET_START, AGX_XDISP_WHY_NONE, 0, 0, AGX_XDISP_NATIVE_HZ_CAP, 0);
    }
    c->linked = p->linked && !p->dead;
    c->state = p->state;
}

_Bool agx_xdisp_hz_request(const struct agx_xdisp *x, uint32_t d, uint32_t hz, struct agx_xdisp_act *a)
{
    const struct agx_xdisp_child *c = agx_xdisp_child(x, d);

    if (!a)
        return 0;
    *a = (struct agx_xdisp_act){0};
    if (!c || !c->connected || !c->mode_offered || hz == c->hz || !agx_xdisp_mode_ok(c->w, c->h, hz))
        return 0;
    a->d = d;
    a->set_mode = 1;
    a->set_w = c->w;
    a->set_h = c->h;
    a->set_hz = hz;
    return 1;
}

void agx_xdisp_set_mode_result(struct agx_xdisp *x, uint32_t d, int64_t x0, _Bool started, uint64_t now_us, struct agx_xdisp_act *a)
{
    struct agx_xdisp_child *c = xd_child(x, d);

    *a = (struct agx_xdisp_act){0};
    if (!c)
        return;
    a->d = d;
    (void)now_us;
    if (x0 == AGX_DFLIP_E_BUSY) {
        /* the machine runs (EL2's own automode) or a swap is in flight: nothing was started; ask again at the next update, still once per edge in the count */
        c->set_pending = 0;
        c->set_tried = 0;
        if (c->n_set)
            c->n_set--;
        return;
    }
    if (x0 != 0) {
        c->set_pending = 0;
        c->n_set_fail++;
        xd_log(a, AGX_XDISP_LOG_SET_FAIL, AGX_XDISP_WHY_REFUSED, 0, 0, 0, 0);
        return;
    }
    if (!started)
        c->set_pending = 0; /* already set: the next probe shows the mode */
}

uint32_t agx_xdisp_ev_probe_mask(uint32_t ev_mask)
{
    return ev_mask & (((1u << AGX_XDISP_N) - 1u) << AGX_DFLIP_DISP_EXT_FIRST);
}

/* ---- the log line ---- */
struct xd_buf {
    char *p;
    uint32_t n, cap;
};

static void xb_c(struct xd_buf *b, char c)
{
    if (b->n + 1u < b->cap)
        b->p[b->n++] = c;
}

static void xb_s(struct xd_buf *b, const char *s)
{
    while (*s)
        xb_c(b, *s++);
}

static void xb_u(struct xd_buf *b, uint32_t v)
{
    char t[10];
    uint32_t i = 0;

    do {
        t[i++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v && i < sizeof t);
    while (i)
        xb_c(b, t[--i]);
}

static void xb_mode(struct xd_buf *b, const struct agx_xdisp_act *a)
{
    xb_u(b, a->log_w);
    xb_c(b, 'x');
    xb_u(b, a->log_h);
    xb_c(b, '@');
    xb_u(b, a->log_hz);
}

static const char *why_name(enum agx_xdisp_why w)
{
    switch (w) {
    case AGX_XDISP_WHY_LINK: return "link released";
    case AGX_XDISP_WHY_DEAD: return "session dead";
    case AGX_XDISP_WHY_NO_ANSWER: return "no PROBE answer";
    case AGX_XDISP_WHY_STATE: return "state went down";
    case AGX_XDISP_WHY_MODE_LOST: return "mode lost";
    case AGX_XDISP_WHY_REFUSED: return "refused";
    case AGX_XDISP_WHY_MM_FAILED: return "mode machine failed";
    case AGX_XDISP_WHY_CEILING: return "no end within 2 s";
    default: return "-";
    }
}

uint32_t agx_xdisp_log_line(const struct agx_xdisp_act *a, char *out, uint32_t cap)
{
    struct xd_buf b;

    if (!out || cap == 0)
        return 0;
    out[0] = 0;
    if (a->log == AGX_XDISP_LOG_NONE)
        return 0;
    b.p = out;
    b.n = 0;
    b.cap = cap;
    xb_s(&b, "xdisp: d=");
    xb_u(&b, a->d);
    xb_c(&b, ' ');
    switch (a->log) {
    case AGX_XDISP_LOG_CONNECT:
        xb_s(&b, "connect ");
        xb_mode(&b, a);
        break;
    case AGX_XDISP_LOG_DISCONNECT:
        xb_s(&b, "disconnect (");
        xb_s(&b, why_name(a->why));
        xb_c(&b, ')');
        break;
    case AGX_XDISP_LOG_NOT_OFFERED:
        xb_s(&b, "mode ");
        xb_mode(&b, a);
        xb_s(&b, " not offered");
        break;
    case AGX_XDISP_LOG_SET_START:
        xb_s(&b, "SET_MODE ");
        xb_mode(&b, a);
        xb_s(&b, " asked");
        break;
    case AGX_XDISP_LOG_SET_FAIL:
        xb_s(&b, "SET_MODE failed (");
        xb_s(&b, why_name(a->why));
        xb_c(&b, ')');
        break;
    case AGX_XDISP_LOG_MODE_CHANGE:
        xb_s(&b, "mode ");
        xb_mode(&b, a);
        xb_s(&b, " gen ");
        xb_u(&b, a->log_gen);
        break;
    default:
        break;
    }
    out[b.n] = 0;
    return b.n;
}

/* ---- the signal and the EDID ---- */
_Bool agx_xdisp_timing(struct agx_disp_timing *t, uint32_t w, uint32_t h, uint32_t hz)
{
    if (!t || !agx_xdisp_mode_ok(w, h, hz))
        return 0;
    t->w = w;
    t->h = h;
    t->htotal = w + AGX_DISP_H_BLANK;
    t->vtotal = h + AGX_DISP_V_BLANK;
    t->hz = hz;
    t->pixel_hz = (uint64_t)t->htotal * t->vtotal * hz;
    t->hsync_hz = t->vtotal * hz;
    t->period_us = (1000000u + hz / 2u) / hz;
    return 1;
}

/* One 128-byte block. The EDID of a child is built from the SET mode (the monitor's native one): the sink's own EDID stays with the DCP, which hands the driver the mode list, not the bytes
 * (WIN-DP-PLAN U7). The physical size is unknown (0 = "not given": Windows then assumes the default pixel density). A mode whose DTD does not fit (a side above 4095 or a pixel clock above
 * 655.35 MHz: 5K) has no DTD here; RecommendMonitorModes (agx_wext_recommend_monitor_modes) carries it. */
_Bool agx_xdisp_edid(uint8_t out[AGX_XDISP_EDID_BYTES], uint32_t d, uint32_t w, uint32_t h, uint32_t hz)
{
    /* manufacturer "OBT" (0x3c54, as core/agx_disp.c; Apple's is "APP"), product 0x3456, serial = the display number */
    static const uint8_t head[38] = {
        0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x3c, 0x54, 0x56, 0x34, 0, 0, 0, 0, 0x00, 0x24, 0x01, 0x04,
        0xa5,       /* digital, 8 bpc, DisplayPort */
        0, 0,       /* size in cm: unknown */
        0x78,       /* gamma 2.2 */
        0x04,       /* sRGB; bit 1 (the preferred timing is the first DTD) is set below when there is one */
        0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54, /* sRGB chromaticity */
        0x00, 0x00, 0x00,
    };
    static const uint8_t name[18] = {0x00, 0x00, 0x00, 0xfc, 0x00, 'O', 'p', 'e', 'n', 'B', 'o', 'o', 't', ' ', 'D', 'P', 0x0a, 0x20};
    struct agx_disp_timing t;
    uint8_t b[AGX_XDISP_EDID_BYTES];
    uint32_t i, sum = 0;

    if (!out || !agx_xdisp_is_ext(d) || !agx_xdisp_timing(&t, w, h, hz))
        return 0;
    for (i = 0; i < sizeof b; i++)
        b[i] = 0;
    for (i = 0; i < sizeof head; i++)
        b[i] = head[i];
    b[12] = (uint8_t)d;
    for (i = 38; i < 54; i++)
        b[i] = 0x01; /* standard timings: unused */
    if (w <= 4095u && h <= 4095u && t.pixel_hz / 10000u <= 0xffffu) {
        uint32_t clk = (uint32_t)(t.pixel_hz / 10000u), hb = t.htotal - w, vb = t.vtotal - h;
        const uint32_t hfp = 48u, hsw = 32u, vfp = 3u, vsw = 5u; /* the blanking is generic: front porch, sync width, the rest back porch */
        uint8_t *e = &b[54];

        e[0] = (uint8_t)clk;
        e[1] = (uint8_t)(clk >> 8);
        e[2] = (uint8_t)w;
        e[3] = (uint8_t)hb;
        e[4] = (uint8_t)(((w >> 8) << 4) | (hb >> 8));
        e[5] = (uint8_t)h;
        e[6] = (uint8_t)vb;
        e[7] = (uint8_t)(((h >> 8) << 4) | (vb >> 8));
        e[8] = (uint8_t)hfp;
        e[9] = (uint8_t)hsw;
        e[10] = (uint8_t)(((vfp & 0xf) << 4) | (vsw & 0xf));
        e[11] = 0; /* the high bits of the offsets and widths: all small */
        e[17] = 0x1e; /* digital separate sync, both positive */
        b[24] |= 0x02;
    } else {
        b[54 + 3] = 0x10; /* descriptor 1: dummy */
    }
    for (i = 0; i < sizeof name; i++)
        b[72 + i] = name[i];
    b[93] = 0x10;  /* descriptor 3: dummy */
    b[111] = 0x10; /* descriptor 4: dummy */
    for (i = 0; i < 127u; i++)
        sum += b[i];
    b[127] = (uint8_t)(0u - sum);
    for (i = 0; i < sizeof b; i++)
        out[i] = b[i];
    return 1;
}

static _Bool xd_block_sum_ok(const uint8_t *b)
{
    uint32_t i, sum = 0;

    for (i = 0; i < 128u; i++)
        sum += b[i];
    return (sum & 0xffu) == 0;
}

static void xd_block_sum_set(uint8_t *b)
{
    uint32_t i, sum = 0;

    for (i = 0; i < 127u; i++)
        sum += b[i];
    b[127] = (uint8_t)(0u - sum);
}

/* a DisplayID extension block (tag 0x70): 1 when a tiled display topology data block (tag 0x12) is in it, 0 when not, -1 when the section does not parse. Bytes: 0 tag, 1 version,
 * 2 section payload length, 3 product type, 4 extension count, 5.. data blocks {tag, revision, length, payload}, then the DisplayID checksum (the sum of bytes 1..5 + length). */
static int xd_displayid_has_tile(const uint8_t *b)
{
    uint32_t len = b[2], p = 5, end, i, sum = 0, tile = 0;

    if (len > 121u)
        return -1;
    end = 5u + len;
    for (i = 1; i <= end; i++)
        sum += b[i];
    if ((sum & 0xffu) != 0)
        return -1;
    while (p < end) {
        if (b[p] == 0) /* padding: the rest is zero */
            break;
        if (p + 3u > end || p + 3u + b[p + 2] > end)
            return -1;
        if (b[p] == 0x12u)
            tile = 1;
        p += 3u + b[p + 2];
    }
    return (int)tile;
}

_Bool agx_xdisp_edid_from_real(const uint8_t *real, uint32_t len, uint32_t d, uint8_t *out, uint32_t *outlen)
{
    static const uint8_t hdr[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    uint8_t b[AGX_XDISP_EDID_MAX];
    uint32_t i, k, n, nb, nout = 1;

    if (!real || !out || !outlen || !agx_xdisp_is_ext(d) || len < 128u || len > AGX_XDISP_EDID_MAX || len % 128u)
        return 0;
    nb = len / 128u;
    for (i = 0; i < 8u; i++)
        if (real[i] != hdr[i])
            return 0;
    if (real[126] != nb - 1u)
        return 0;
    for (k = 0; k < nb; k++)
        if (!xd_block_sum_ok(real + 128u * k))
            return 0;
    for (i = 0; i < 128u; i++)
        b[i] = real[i];
    b[12] = (uint8_t)d; /* the unit's serial is the display number */
    b[13] = b[14] = b[15] = 0;
    b[16] = 0x00; /* week unspecified, year 2026: fixed, the same for every unit */
    b[17] = 0x24;
    for (i = 54; i < 126u; i += 18) { /* a monitor serial number descriptor carries the unit's serial as text: replace it */
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 0 && b[i + 3] == 0xffu) {
            uint32_t j;

            for (j = 0; j < 13u; j++)
                b[i + 5 + j] = 0x20;
            b[i + 5] = 'O';
            b[i + 6] = 'B';
            b[i + 7] = (uint8_t)('0' + d);
            b[i + 8] = 0x0a;
        }
    }
    n = 128u;
    for (k = 1; k < nb; k++) {
        const uint8_t *e = real + 128u * k;

        if (e[0] == 0x70u) {
            int t = xd_displayid_has_tile(e);

            if (t < 0)
                return 0;
            if (t)
                continue; /* the whole block goes */
        }
        for (i = 0; i < 128u; i++)
            b[n + i] = e[i];
        n += 128u;
        nout++;
    }
    b[126] = (uint8_t)(nout - 1u);
    for (k = 0; k < nout; k++)
        xd_block_sum_set(b + 128u * k);
    for (i = 0; i < n; i++)
        out[i] = b[i];
    *outlen = n;
    return 1;
}

_Bool agx_xdisp_edid_fetch(agx_xdisp_call_fn call, void *ctx, uint32_t d, uint8_t *out, uint32_t *len)
{
    uint32_t total = 0, i, nch;

    if (!call || !out || !len || !agx_xdisp_is_ext(d))
        return 0;
    for (i = 0;; i++) {
        uint64_t a[5], r[6];
        uint32_t t = 0;
        int64_t x0;

        agx_dflip_edid_chunk_args(i, a);
        x0 = call(ctx, AGX_DFLIP_OP_EDID_CHUNK, d, a, r);
        if (agx_dflip_edid_chunk_decode(x0, r, i, out, AGX_XDISP_EDID_MAX, &t) != AGX_OK || t == 0)
            return 0; /* none, refused, or malformed */
        if (i == 0)
            total = t;
        else if (t != total)
            return 0;
        nch = (total + AGX_DFLIP_EDID_CHUNK_BYTES - 1u) / AGX_DFLIP_EDID_CHUNK_BYTES;
        if (i + 1u >= nch)
            break;
    }
    *len = total;
    return 1;
}

uint32_t agx_xdisp_hz_of_ratio(uint64_t num, uint64_t den)
{
    uint64_t v;

    if (den == 0)
        return 0;
    v = (num + den / 2u) / den;
    return v > 0xffffu ? 0 : (uint32_t)v;
}

_Bool agx_xdisp_hz_listed(const struct agx_xdisp_hzlist *l, uint32_t hz)
{
    uint32_t i;

    for (i = 0; l && i < l->n; i++)
        if (l->hz[i] == hz)
            return 1;
    return 0;
}

static void xd_hz_add(struct agx_xdisp_hzlist *l, uint32_t hz)
{
    uint32_t i, j;

    if (hz == 0 || agx_xdisp_hz_listed(l, hz) || l->n >= AGX_XDISP_HZ_LIST_MAX)
        return;
    for (i = 0; i < l->n && l->hz[i] > hz; i++)
        ;
    for (j = l->n; j > i; j--)
        l->hz[j] = l->hz[j - 1u];
    l->hz[i] = hz;
    l->n++;
}

/* the rates the flip pacing carries (agx_dflip_refresh: 60 or 120; any other rate would be paced at 60): only those are offered besides the SET rate */
static _Bool xd_hz_paced(uint32_t hz)
{
    return hz == 60u || hz == 120u;
}

_Bool agx_xdisp_hz_fetch(agx_xdisp_call_fn call, void *ctx, uint32_t d, uint32_t w, uint32_t h, uint32_t set_hz, struct agx_xdisp_hzlist *out)
{
    uint32_t i, count = 1;

    if (!out)
        return 0;
    *out = (struct agx_xdisp_hzlist){0};
    if (!agx_xdisp_is_ext(d) || !agx_xdisp_mode_ok(w, h, set_hz))
        return 0;
    xd_hz_add(out, set_hz);
    for (i = 0; call && i < count && i < AGX_XDISP_MODES_MAX; i++) {
        uint64_t a[5], r[6];
        struct agx_dflip_mode_entry e;

        agx_dflip_modes_args(i, a);
        if (agx_dflip_modes_decode(call(ctx, AGX_DFLIP_OP_MODES, d, a, r), r, &e) != AGX_OK)
            break; /* none yet, refused, an old EL2: the SET rate alone */
        if (i == 0)
            count = e.count;
        if (e.valid && e.w == w && e.h == h && agx_xdisp_mode_ok_q16(w, h, e.hz_q16) && xd_hz_paced((e.hz_q16 + 0x8000u) >> 16))
            xd_hz_add(out, (e.hz_q16 + 0x8000u) >> 16);
    }
    return 1;
}

enum agx_xdisp_slot_kind agx_xdisp_slot_kind(uint32_t slot)
{
    if (slot < AGX_XDISP_PRIMARY_SLOTS)
        return AGX_XDISP_SLOT_PRIMARY;
    return slot == AGX_DFLIP_HOME_SLOT ? AGX_XDISP_SLOT_HOME : AGX_XDISP_SLOT_NONE;
}

_Bool agx_xdisp_home_geometry(uint32_t w, uint32_t h, uint32_t *stride, uint64_t *bytes)
{
    uint32_t s = agx_dflip_stride(w);
    uint64_t n = agx_dflip_surface_bytes(w, h, s);

    if (!stride || !bytes || n == 0)
        return 0;
    *stride = s;
    *bytes = n;
    return 1;
}

enum agx_xdisp_path agx_xdisp_path_check(const struct agx_xdisp *x, uint32_t source, uint32_t target)
{
    const struct agx_xdisp_child *c;

    if (source == 0 && target == 0)
        return AGX_XDISP_PATH_NOT_OURS;
    if (source != target || !agx_xdisp_is_ext(source))
        return AGX_XDISP_PATH_REFUSED;
    c = agx_xdisp_child(x, source);
    return c && c->connected && c->mode_offered ? AGX_XDISP_PATH_OK : AGX_XDISP_PATH_REFUSED;
}
