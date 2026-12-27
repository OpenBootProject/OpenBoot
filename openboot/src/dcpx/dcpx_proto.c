/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* dcpx_proto.c: see dcpx_proto.h. Pure: no MMIO, no globals besides constant tables. */
#include "dcpx_proto.h"
#include "dart_range.h"
#include <string.h>

static uint32_t ld32(const uint8_t *p)
{
    uint32_t v;

    memcpy(&v, p, 4);
    return v;
}

static uint16_t ld16(const uint8_t *p)
{
    uint16_t v;

    memcpy(&v, p, 2);
    return v;
}

static uint64_t ld64(const uint8_t *p)
{
    uint64_t v;

    memcpy(&v, p, 8);
    return v;
}

static void st32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

static void st16(uint8_t *p, uint16_t v)
{
    memcpy(p, &v, 2);
}

static void st64(uint8_t *p, uint64_t v)
{
    memcpy(p, &v, 8);
}

/* ---- AP -> DCP ---- */

uint32_t dcpx_svc_call(uint8_t *out, uint32_t cap, uint16_t group, uint32_t cmd, const void *data, uint32_t dlen, uint32_t size)
{
    if (!out || dlen > size || size > 0x10000 || cap < DCPX_SVC_HDR + size)
        return 0;
    memset(out, 0, DCPX_SVC_HDR + size);
    st16(out + 0x02, group);
    st32(out + 0x04, cmd);
    st32(out + 0x08, size);
    st32(out + 0x0c, DCPX_SVC_MAGIC);
    if (dlen)
        memcpy(out + DCPX_SVC_HDR, data, dlen);
    return DCPX_SVC_HDR + size;
}

uint32_t dcpx_ap_call(uint8_t *out, uint32_t cap, unsigned op, uint64_t word, int hpd)
{
    uint8_t d[0x20];

    memset(d, 0, sizeof d);
    switch (op) {
        case DCPX_AP_DISPLAY_REQUEST:
        case DCPX_AP_DISPLAY_RELEASE:
            return dcpx_svc_call(out, cap, 0, op, NULL, 0, 0x10);
        case DCPX_AP_HPD:
            st32(d + 0x10, hpd ? 1 : 0);
            return dcpx_svc_call(out, cap, 8, op, d, 0x14, 0x20);
        case DCPX_AP_CONNECT_TO:
        case DCPX_AP_VALIDATE:
            st32(d, (uint32_t)word);
            st32(d + 4, (uint32_t)(word >> 32));
            return dcpx_svc_call(out, cap, 0, op, d, 8, op == DCPX_AP_CONNECT_TO ? 0x20 : 0x30);
        default:
            return 0;
    }
}

int dcpx_svc_reply_check(const uint8_t *rx, uint32_t len, uint16_t group, uint32_t cmd)
{
    if (!rx || len < DCPX_SVC_HDR)
        return -1;
    return ld32(rx + 0x0c) == DCPX_SVC_MAGIC && ld16(rx + 0x02) == group && ld32(rx + 0x04) == cmd ? 0 : -1;
}

/* ---- DCP -> AP ---- */

int dcpx_call_decode(const uint8_t *p, uint32_t len, struct dcpx_call *c)
{
    if (!p || !c)
        return -1;
    memset(c, 0, sizeof *c);
    if (len >= 0x40 && ld32(p + 0x0c) == DCPX_SVC_MAGIC) {
        c->hdr = 0x40;
        c->group = ld16(p + 0x02);
        c->id = ld32(p + 0x04);
        c->data_len = ld32(p + 0x08);
    } else if (len >= 0x44 && ld32(p + 0x10) == DCPX_SVC_MAGIC) {
        c->hdr = 0x44;
        c->group = 0;
        c->id = ld32(p + 0x08);
        c->data_len = ld32(p + 0x0c);
    } else {
        return -1;
    }
    if (c->data_len > len - c->hdr)
        return -1;
    c->len = len;
    c->p = p;
    return 0;
}

uint32_t dcpx_call_u32(const struct dcpx_call *c, uint32_t off, uint32_t dflt)
{
    if (!c || !c->p || off > c->len || c->hdr + off + 4 > c->len)
        return dflt;
    return ld32(c->p + c->hdr + off);
}

uint8_t dcpx_call_u8(const struct dcpx_call *c, uint32_t off, uint8_t dflt)
{
    if (!c || !c->p || off > c->len || c->hdr + off + 1 > c->len)
        return dflt;
    return c->p[c->hdr + off];
}

static int fits(const struct dcpx_call *c, uint32_t off, uint32_t n)
{
    return c->hdr + off + n <= c->len;
}

uint32_t dcpx_call_reply(uint8_t *out, uint32_t cap, const struct dcpx_call *c, const struct dcpx_answer *a)
{
    uint8_t *h;

    if (!out || !c || !a || !c->p || cap < c->len || c->len < c->hdr)
        return 0;
    if (out != c->p)
        memmove(out, c->p, c->len);
    h = out + c->hdr;
    switch (c->id) {
        case DCPX_PC_SET_HINTS:
            if (!fits(c, 0x90, 4))
                return 0;
            memset(h + 0x70, 0, 0x18);
            st32(h + 0x70, a->main_ufp);
            st32(h + 0x74, a->peer_ufp);
            st32(h + 0x90, a->status);
            return c->len;
        case DCPX_PC_GET_MAX_DRIVE:
            if (!fits(c, 0x18, 4))
                return 0;
            st64(h + 0x10, a->value);
            st32(h + 0x18, (uint32_t)a->value);
            break;
        case DCPX_PC_GET_DRIVE:
        case DCPX_PC_GET_MAX_RATE:
        case DCPX_PC_GET_RATE:
        case DCPX_PC_GET_MAX_LANES:
        case DCPX_PC_SET_LANES:
        case DCPX_PC_GET_LANE_MAP:
        case DCPX_PC_SET_LANE_MAP:
        case DCPX_PC_GET_SUPPORTS_HPD:
        case DCPX_PC_GET_VDM:
            if (!fits(c, 0x10, 8))
                return 0;
            st64(h + 0x10, a->value);
            break;
        case DCPX_PC_SET_RATE:
        case DCPX_PC_GET_LANES:
        case DCPX_PC_GET_DS:
            if (!fits(c, 0x10, 4))
                return 0;
            st32(h + 0x10, (uint32_t)a->value);
            break;
        case DCPX_PC_GET_SUPPORTS_DS:
            if (!fits(c, 0x20, 1))
                return 0;
            st32(h + 0x10, 0);
            h[0x20] = (uint8_t)(a->value != 0);
            break;
        default:
            break;
    }
    if (!fits(c, 0, 4))
        return 0;
    st32(h, a->retcode);
    return c->len;
}

const char *dcpx_call_name(uint32_t id)
{
    static const char *const n[] = {
        "Activate", "Deactivate", "GetMaxDriveSettings", "SetDriveSettings", "GetDriveSettings", "WillChangeLinkConfiguration",
        "DidChangeLinkConfiguration", "GetMaxLinkRate", "GetLinkRate", "SetLinkRate", "GetMaxLaneCount", "GetActiveLaneCount",
        "SetActiveLaneCount", "GetSupportsDownspread", "GetDownspread", "SetDownspread", "GetLaneMapping", "SetLaneMapping",
        "GetSupportsHPD", "ForceHotPlugDetect", "InactiveSinkDetected", "SetDisplayHints", "DeviceNotResponding", "BusyTimeout",
        "NotStarted", "SetResourceAvailable", "GetVirtualDeviceMode",
    };

    return id < sizeof n / sizeof n[0] ? n[id] : "?";
}

/* ---- AFKEPV2 ---- */

#define OFF_HEADS 0x18
#define OFF_OOB 0x20
#define OFF_OOB_PAY 0x38
#define OFF_IL_PAY 0x20
#define ANN_NAME 0x18
#define ANN_NAME_LEN 32

int dcpx_entry_parse(const uint8_t *d, uint32_t size, struct dcpx_entry *e)
{
    if (!d || !e || size < OFF_HEADS)
        return -1;
    memset(e, 0, sizeof *e);
    e->channel = ld16(d + 2);
    e->tag = ld64(d + 8);
    e->type = d[0x10];
    e->cls = d[0x11];
    e->eflags = d[0x12];
    if (e->cls == DCPX_CLASS_REPORT) {
        e->body = d + OFF_HEADS;
        e->blen = size - OFF_HEADS;
        return 0;
    }
    if (e->cls != DCPX_CLASS_COMMAND && e->cls != DCPX_CLASS_REPLY)
        return -1;
    if (size < OFF_IL_PAY)
        return -1;
    e->hflags = d[0x18];
    e->seq = d[0x19];
    e->word = ld32(d + 0x1c);
    if (e->hflags & 1) {
        if (size < OFF_OOB_PAY)
            return -1;
        e->oob = 1;
        e->rxbuf = ld64(d + OFF_OOB);
        e->txbuf = ld64(d + OFF_OOB + 8);
        e->rxlen = ld32(d + OFF_OOB + 0x10);
        e->txlen = ld32(d + OFF_OOB + 0x14);
        e->body = d + OFF_OOB_PAY;
        e->blen = size - OFF_OOB_PAY;
    } else {
        e->body = d + OFF_IL_PAY;
        e->blen = size - OFF_IL_PAY;
    }
    return 0;
}

uint32_t dcpx_frame_reply(uint8_t *out, uint32_t cap, uint8_t ctr, const struct dcpx_entry *cmd, const uint8_t *body, uint32_t blen,
                          uint64_t rx_dva, uint32_t rx_len)
{
    uint32_t size = rx_len ? OFF_OOB_PAY : OFF_IL_PAY + blen;

    if (!out || !cmd || cap < size || (!rx_len && blen && !body) || blen > 0x10000)
        return 0;
    memset(out, 0, rx_len ? OFF_OOB_PAY : OFF_IL_PAY);
    out[0] = ctr;
    st16(out + 2, cmd->channel);
    st32(out + 4, size - 8);
    st64(out + 8, cmd->tag);
    out[0x10] = cmd->type;
    out[0x11] = DCPX_CLASS_REPLY;
    out[0x18] = rx_len ? 1 : 0;
    out[0x19] = cmd->seq;
    st32(out + 0x1c, 0);
    if (rx_len) {
        st64(out + OFF_OOB, rx_dva);
        st64(out + OFF_OOB + 8, cmd->txbuf);
        st32(out + OFF_OOB + 0x10, rx_len);
        st32(out + OFF_OOB + 0x14, cmd->txlen);
    } else if (blen) {
        memmove(out + OFF_IL_PAY, body, blen);
    }
    return size;
}

int dcpx_announce(const uint8_t *d, uint32_t size, char *name, uint32_t ncap)
{
    uint32_t i;

    if (!d || size < ANN_NAME + ANN_NAME_LEN || d[0x11] != DCPX_CLASS_REPORT || d[0x10] != DCPX_T_PUBLISH)
        return -1;
    if (d[ANN_NAME] < 0x20 || d[ANN_NAME] >= 0x7f)
        return -1;
    for (i = 0; i < ANN_NAME_LEN && d[ANN_NAME + i]; i++)
        ;
    if (i == ANN_NAME_LEN)
        return -1;
    if (name && ncap) {
        uint32_t n = i < ncap - 1 ? i : ncap - 1;

        memcpy(name, d + ANN_NAME, n);
        name[n] = 0;
    }
    return ld16(d + 2);
}

int dcpx_has_str(const uint8_t *d, uint32_t size, const char *s)
{
    uint32_t n, i;

    if (!d || !s)
        return 0;
    n = (uint32_t)strlen(s);
    if (!n || n > size)
        return 0;
    for (i = 0; i + n <= size; i++)
        if (!memcmp(d + i, s, n) && (i + n == size || d[i + n] == 0))
            return 1;
    return 0;
}

/* ---- modes ---- */

#define MODE_HDR 12
#define MODE_ENTRY 24

uint32_t dcpx_mode_count(const uint8_t *l, uint32_t len)
{
    uint32_t n, room;

    if (!l || len < MODE_HDR)
        return 0;
    n = ld32(l + 8);
    room = (len - MODE_HDR) / MODE_ENTRY;
    return n < room ? n : room;
}

const uint8_t *dcpx_mode_entry(const uint8_t *l, uint32_t len, uint32_t i)
{
    return i < dcpx_mode_count(l, len) ? l + MODE_HDR + i * MODE_ENTRY : NULL;
}

int dcpx_ib_op_ok(uint32_t op)
{
    return (op >= 2 && op <= 6) || op == DCPX_IB_SWAP_BEGIN || op == DCPX_IB_SET_LAYER || op == DCPX_IB_SWAP_END;
}

int dcpx_ib_op_oob(uint32_t op)
{
    return (op >= 3 && op <= 5) || op == DCPX_IB_SWAP_BEGIN;
}

int dcpx_ib_body_ok(uint32_t op, const void *body, uint32_t blen)
{
    const uint8_t *b = body;

    if (!dcpx_ib_op_ok(op))
        return 0;
    switch (op) {
    case DCPX_IB_SWAP_BEGIN:
        return blen == 0;
    case DCPX_IB_SET_LAYER:
        return 0;
    case DCPX_IB_SWAP_END:
        if (blen != DCPX_IB_SWAP_END_BODY || !b)
            return 0;
        for (uint32_t i = 0; i < blen; i++)
            if (b[i])
                return 0;
        return 1;
    default:
        return 1;
    }
}

int dcpx_ib_wait_body(uint32_t swap_id, uint32_t body[4])
{
    if (!swap_id)
        return -1;
    body[0] = 0;
    body[1] = swap_id;
    body[2] = 0x80000001u;
    body[3] = 0;
    return 0;
}

int dcpx_pick_mode(const uint8_t *tm, uint32_t tmlen, const uint8_t *cm, uint32_t cmlen, uint32_t w, uint32_t h, uint32_t hz,
                   uint8_t *body, uint32_t *picked)
{
    uint32_t nt = dcpx_mode_count(tm, tmlen), nc = dcpx_mode_count(cm, cmlen), i, best = ~0u, bestd = ~0u;
    uint32_t want = hz << 16;
    const uint8_t *col = NULL;

    if (!nt)
        return 1;
    for (i = 0; i < nc && !col; i++)
        if (ld32(cm + MODE_HDR + i * MODE_ENTRY) == 1)
            col = cm + MODE_HDR + i * MODE_ENTRY;
    if (!col)
        return 2;
    for (i = 0; i < nt; i++) {
        const uint8_t *e = tm + MODE_HDR + i * MODE_ENTRY;
        uint32_t f = ld32(e + 12), d = f > want ? f - want : want - f;

        if (ld32(e) == 1 && ld32(e + 4) == w && ld32(e + 8) == h && d <= 0x8000u && d < bestd) {
            best = i;
            bestd = d;
        }
    }
    if (best == ~0u)
        return 3;
    memcpy(body, tm + MODE_HDR + best * MODE_ENTRY, MODE_ENTRY);
    memcpy(body + MODE_ENTRY, col, MODE_ENTRY);
    if (picked)
        *picked = best;
    return 0;
}

/* ---- DART, bounds ---- */

uint32_t dcpx_dart_flush_word(unsigned sid)
{
    return (1u << 8) | (sid & 0xffu);
}

int dcpx_dart_range_words(unsigned sid, uint64_t iova, uint32_t pages, struct dcpx_range_words *out)
{
    struct dart_range_words w;

    if (!out || dart_range_words(sid, iova, pages, &w))
        return -1;
    out->start = w.start;
    out->end = w.end;
    out->cmd = w.cmd;
    return 0;
}

int dcpx_range_inside(uint64_t pa, uint64_t len, uint64_t base, uint64_t size)
{
    return len && size && pa + len > pa && base + size > base && pa >= base && pa + len <= base + size;
}

int dcpx_map_allowed(uint64_t pa, uint64_t len, uint64_t pool, uint64_t pool_len, uint64_t fb, uint64_t fb_len)
{
    return dcpx_range_inside(pa, len, pool, pool_len) || dcpx_range_inside(pa, len, fb, fb_len);
}

int dcpx_map_allowed_slots(uint64_t pa, uint64_t len, uint64_t pool, uint64_t pool_len, uint64_t fb, uint64_t fb_len,
                           const struct dcpx_range *rng, unsigned n)
{
    if (dcpx_map_allowed(pa, len, pool, pool_len, fb, fb_len))
        return 1;
    for (unsigned i = 0; rng && i < n; i++)
        if (dcpx_range_inside(pa, len, rng[i].pa, rng[i].len))
            return 1;
    return 0;
}

/* ---- OB_DCPX_EDID: see dcpx_proto.h ---- */

uint32_t dcpx_edid_call(uint8_t *out, uint32_t out_cap, uint32_t cap)
{
    uint32_t total = DCPX_EDID_HDR + cap;

    if (!cap || cap > 0x100000u || out_cap < total)
        return 0;
    memset(out, 0, total);
    st32(out + 0x00, 0x00010000u);
    st32(out + 0x04, DCPX_EDID_CMD);
    st32(out + 0x08, cap + 0x30);
    st32(out + 0x0c, DCPX_SVC_MAGIC);
    st32(out + 0x40, cap);
    return total;
}

int dcpx_edid_parse(const uint8_t *rx, uint32_t rxlen, uint8_t *out, struct dcpx_edid_info *info)
{
    static const uint8_t hdr[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    const uint8_t *d;
    uint32_t i, b, n;

    memset(info, 0, sizeof *info);
    if (rxlen < DCPX_EDID_HDR)
        return DCPX_EDID_SHORT;
    info->rc = ld32(rx + 0x50);
    info->dlen = ld32(rx + 0x60);
    if (info->rc)
        return DCPX_EDID_RC;
    info->avail = info->dlen < rxlen - DCPX_EDID_HDR ? info->dlen : rxlen - DCPX_EDID_HDR;
    if (!info->avail)
        return DCPX_EDID_NODATA;
    d = rx + DCPX_EDID_HDR;
    if (info->avail < 8)
        return DCPX_EDID_NOHDR;
    for (i = 0; i + 8 <= info->avail; i++)
        if (!memcmp(d + i, hdr, 8))
            break;
    if (i + 8 > info->avail)
        return DCPX_EDID_NOHDR;
    info->off = i;
    info->want = 1u + (i + 127 < info->avail ? d[i + 126] : 0);
    if (info->want > DCPX_EDID_MAX / 128)
        info->want = DCPX_EDID_MAX / 128;
    n = (info->avail - i) / 128;
    if (n > info->want)
        n = info->want;
    info->blocks = n;
    for (b = 0; b < n; b++) {
        uint8_t sum = 0;

        for (uint32_t k = 0; k < 128; k++)
            sum = (uint8_t)(sum + d[i + b * 128 + k]);
        if (sum)
            info->bad_mask |= 1u << b;
    }
    if (n) {
        memcpy(out, d + i, n * 128);
        info->mfg = (uint32_t)d[i + 8] << 8 | d[i + 9];
        info->prod = (uint32_t)d[i + 10] | (uint32_t)d[i + 11] << 8;
    }
    return n < info->want ? DCPX_EDID_TRUNC : DCPX_EDID_OK;
}
