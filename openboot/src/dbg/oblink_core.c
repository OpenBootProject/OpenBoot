/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See oblink_core.h. */

#include <string.h>

#include "dbg/oblink_core.h"
#include "dbg/dbg_util.h" /* the debug core links no libc copy-down routine (check_boundary.sh): dbg_util has its own */

static const u8 magic[4] = {0xff, 0xfe, 'O', 'B'};

u32 obl_crc32(u32 crc, const void *p, u32 n)
{
    const u8 *b = p;

    crc = ~crc;
    while (n--) {
        crc ^= *b++;
        for (int k = 0; k < 8; k++)
            crc = crc >> 1 ^ (0xedb88320u & -(crc & 1));
    }
    return ~crc;
}

static void put16(u8 *p, u32 v)
{
    p[0] = v;
    p[1] = v >> 8;
}

static void put32(u8 *p, u32 v)
{
    put16(p, v);
    put16(p + 2, v >> 16);
}

static void put64(u8 *p, u64 v)
{
    put32(p, v);
    put32(p + 4, v >> 32);
}

static u32 get16(const u8 *p)
{
    return p[0] | p[1] << 8;
}

static u32 get32(const u8 *p)
{
    return get16(p) | get16(p + 2) << 16;
}

static u64 get64(const u8 *p)
{
    return get32(p) | (u64)get32(p + 4) << 32;
}

u32 obl_encode(u8 *out, u8 type, const void *payload, u32 len)
{
    const u8 *s = payload;

    for (u32 i = 0; i < 4; i++)
        out[i] = magic[i];
    out[4] = OBL_VER;
    out[5] = type;
    put16(out + 6, len);
    if (len)
        memcpy(out + OBL_HDR, s, len);
    put32(out + OBL_HDR + len, obl_crc32(0, out + 4, 4 + len));
    return OBL_HDR + len + 4;
}

void oblink_init(struct oblink *o, const struct oblink_ops *ops, const char *build, u8 *rx, u8 *txq, u32 txcap, char *mon_buf, u32 mon_max)
{
    memset(o, 0, sizeof *o);
    memcpy(&o->ops, ops, sizeof *ops);
    o->build = build;
    o->state = OBL_ST_HOLD;
    o->rx = rx;
    o->txq = txq;
    o->txcap = txcap;
    o->mon_buf = mon_buf;
    o->mon_max = mon_max;
}

/* ---- transmit queue ---- */

u32 oblink_tx_space(const struct oblink *o)
{
    return o->txcap - (o->txhead - o->txtail);
}

u32 oblink_tx_peek(const struct oblink *o, const u8 **p)
{
    u32 used = o->txhead - o->txtail, off = o->txtail & (o->txcap - 1), run = o->txcap - off;

    *p = o->txq + off;
    return used < run ? used : run;
}

void oblink_tx_drop(struct oblink *o, u32 n)
{
    u32 used = o->txhead - o->txtail;

    o->txtail += n < used ? n : used;
}

static void tx_bytes(struct oblink *o, const u8 *p, u32 n)
{
    u32 off = o->txhead & (o->txcap - 1), first = o->txcap - off;

    if (!n)
        return;
    if (first > n)
        first = n;
    memcpy(o->txq + off, p, first);
    memcpy(o->txq, p + first, n - first);
    o->txhead += n;
}

/* One whole frame or none; false when the queue has no room for it. The frame is built in place (no scratch: the queue's free space is the buffer). */
static bool send_frame(struct oblink *o, u8 type, const u8 *head, u32 hlen, const u8 *body, u32 blen)
{
    u32 len = hlen + blen, total = OBL_HDR + len + 4, crc;
    u8 hd[OBL_HDR], tl[4];

    if (len > OBL_MAX_PAYLOAD || total > oblink_tx_space(o))
        return false;
    for (u32 i = 0; i < 4; i++)
        hd[i] = magic[i];
    hd[4] = OBL_VER;
    hd[5] = type;
    put16(hd + 6, len);
    crc = obl_crc32(0, hd + 4, 4);
    crc = obl_crc32(crc, head, hlen);
    crc = obl_crc32(crc, body, blen);
    put32(tl, crc);
    tx_bytes(o, hd, OBL_HDR);
    tx_bytes(o, head, hlen);
    tx_bytes(o, body, blen);
    tx_bytes(o, tl, 4);
    return true;
}

u32 oblink_console(struct oblink *o, const char *text, u32 n)
{
    u32 room = oblink_tx_space(o), k = n < room ? n : room;

    for (u32 i = 0; i < k; i++) {
        u8 c = (u8)text[i];

        if (c >= 0x80 || (c < 0x20 && c != '\t' && c != '\r' && c != '\n') || c == 0x7f)
            c = '?';
        o->txq[o->txhead++ & (o->txcap - 1)] = c;
    }
    return k;
}

void oblink_send_hello(struct oblink *o)
{
    u8 p[12] = {OBL_VER};

    send_frame(o, OBL_HELLO, p, sizeof p, 0, 0);
}

/* ---- handlers ---- */

static void on_hello(struct oblink *o, const u8 *p, u32 n)
{
    u8 r[20];
    u32 bl = 0, caps = OBL_CAP_MON | OBL_CAP_PUSH | OBL_CAP_REPLAY;

    if (n < 12)
        return;
    while (o->build && o->build[bl])
        bl++;
    r[0] = p[0] && p[0] < OBL_VER ? p[0] : OBL_VER;
    r[1] = o->state;
    put16(r + 2, caps);
    put32(r + 4, OBL_MAX_CHUNK);
    put32(r + 8, OBL_WINDOW);
    for (u32 i = 0; i < 8; i++)
        r[12 + i] = p[4 + i];
    if (send_frame(o, OBL_HELLO_REPLY, r, sizeof r, (const u8 *)o->build, bl)) {
        o->n_hello++;
        o->session++;
        o->replay = true;
    }
}

static void mon_end(struct oblink *o, u16 id, u8 status)
{
    u8 p[3];

    put16(p, id);
    p[2] = status;
    send_frame(o, OBL_MON_END, p, sizeof p, 0, 0);
}

static void on_mon_req(struct oblink *o, const u8 *p, u32 n)
{
    char line[OBL_LINE_MAX + 1];
    u32 len = 0, id, ll;
    int rc;

    if (n < 4)
        return;
    id = get16(p);
    ll = n - 4;
    if (o->mon_state || (o->ops.mon_busy && o->ops.mon_busy(o->ops.ctx))) {
        mon_end(o, id, OBL_MON_BUSY);
        return;
    }
    if (ll > OBL_LINE_MAX || !o->mon_buf) {
        mon_end(o, id, OBL_MON_E01);
        return;
    }
    for (u32 i = 0; i < ll; i++)
        line[i] = p[4 + i];
    line[ll] = 0;
    rc = o->ops.mon_exec(o->ops.ctx, line, o->mon_buf, o->mon_max, &len, 0);
    o->mon_id = id;
    o->mon_len = len;
    o->mon_off = 0;
    o->mon_rc = rc;
    o->mon_state = rc == OBL_M_PENDING ? 1 : 2;
}

static void push_ack(struct oblink *o, u16 id, u8 status, u64 next_off, u64 addr)
{
    u8 p[19];

    put16(p, id);
    p[2] = status;
    put64(p + 3, next_off);
    put64(p + 11, addr);
    send_frame(o, OBL_PUSH_ACK, p, sizeof p, 0, 0);
    o->n_acks++;
    o->pk_acked = next_off;
}

static void push_done(struct oblink *o, u16 id, u8 status, u32 crc, u64 next_off)
{
    u8 p[15];

    put16(p, id);
    p[2] = status;
    put32(p + 3, crc);
    put64(p + 7, next_off);
    send_frame(o, OBL_PUSH_DONE, p, sizeof p, 0, 0);
}

static void on_push_begin(struct oblink *o, const u8 *p, u32 n)
{
    u64 base = 0, size = 0, addr, total;
    u32 chunk, crc;
    u16 id;

    if (n < 28)
        return;
    id = get16(p);
    addr = get64(p + 4);
    total = get64(p + 12);
    chunk = get32(p + 20);
    crc = get32(p + 24);
    if (!total || !chunk || chunk > OBL_MAX_PAYLOAD) {
        push_ack(o, id, OBL_PS_BAD_ARGS, 0, addr);
        return;
    }
    if (!o->ops.window || !o->ops.window(o->ops.ctx, &base, &size) || !base) {
        push_ack(o, id, OBL_PS_NO_WINDOW, 0, 0);
        return;
    }
    if (!addr)
        addr = base;
    if (addr < base || addr - base > size || total > size - (addr - base)) {
        push_ack(o, id, OBL_PS_NO_WINDOW, 0, addr);
        return;
    }
    if (!(o->pk_have && o->pk_addr == addr && o->pk_total == total && o->pk_crc == crc)) {
        o->pk_have = true;
        o->pk_addr = addr;
        o->pk_total = total;
        o->pk_crc = crc;
        o->pk_held = 0;
    }
    o->pk_active = true;
    o->pk_id = id;
    o->pk_chunk = chunk;
    push_ack(o, id, OBL_PS_OK, o->pk_held, addr);
}

static void on_push_data(struct oblink *o, const u8 *p, u32 n)
{
    u64 off;
    u32 dl;
    u16 id;

    if (n < 10)
        return;
    id = get16(p);
    off = get64(p + 2);
    dl = n - 10;
    if (!o->pk_active || id != o->pk_id) {
        push_ack(o, id, OBL_PS_BAD_ARGS, 0, 0);
        return;
    }
    if (off != o->pk_held) { /* not stored; the host rewinds */
        o->n_porder++;
        push_ack(o, id, OBL_PS_ORDER, o->pk_held, o->pk_addr);
        return;
    }
    if (!dl || dl > o->pk_total - o->pk_held) {
        push_ack(o, id, OBL_PS_BAD_ARGS, o->pk_held, o->pk_addr);
        return;
    }
    o->n_pdata++;
    o->ops.mem_write(o->ops.ctx, o->pk_addr + o->pk_held, p + 10, dl);
    o->pk_held += dl;
    if (o->pk_held == o->pk_total || o->pk_held - o->pk_acked >= OBL_WINDOW / 2)
        push_ack(o, id, OBL_PS_OK, o->pk_held, o->pk_addr);
}

static void on_push_end(struct oblink *o, const u8 *p, u32 n)
{
    u32 crc, dev;
    u64 total;
    u16 id;

    if (n < 14)
        return;
    id = get16(p);
    total = get64(p + 2);
    crc = get32(p + 10);
    if (!o->pk_active || id != o->pk_id || total != o->pk_total || crc != o->pk_crc) {
        push_done(o, id, OBL_PS_BAD_ARGS, 0, o->pk_held);
        return;
    }
    if (o->pk_held != total) {
        push_done(o, id, OBL_PS_ORDER, 0, o->pk_held);
        return;
    }
    dev = o->ops.mem_crc(o->ops.ctx, o->pk_addr, total);
    if (dev != crc) {
        o->pk_held = 0;
        o->pk_have = false;
        push_done(o, id, OBL_PS_CRC, dev, 0);
        return;
    }
    push_done(o, id, OBL_PS_OK, dev, total);
}

static void dispatch(struct oblink *o, u8 type, const u8 *p, u32 n)
{
    o->n_frames++;
    switch (type) {
    case OBL_HELLO:
        on_hello(o, p, n);
        break;
    case OBL_PING:
        send_frame(o, OBL_PONG, p, n, 0, 0);
        break;
    case OBL_MON_REQ:
        on_mon_req(o, p, n);
        break;
    case OBL_PUSH_BEGIN:
        on_push_begin(o, p, n);
        break;
    case OBL_PUSH_DATA:
        on_push_data(o, p, n);
        break;
    case OBL_PUSH_END:
        on_push_end(o, p, n);
        break;
    default: /* unknown TYPEs are ignored */
        break;
    }
}

/* ---- receive: PROTOCOL.md 3.2 ---- */

static void rx_drop(struct oblink *o, u32 n)
{
    dbg_memmove(o->rx, o->rx + n, o->rx_fill - n);
    o->rx_fill -= n;
}

static bool magic_at(const u8 *p)
{
    return p[0] == magic[0] && p[1] == magic[1] && p[2] == magic[2] && p[3] == magic[3];
}

static void rx_scan(struct oblink *o)
{
    for (;;) {
        u32 i = 0, len, need;

        while (i + 4 <= o->rx_fill && !magic_at(o->rx + i))
            i++;
        if (i + 4 > o->rx_fill) { /* no magic: text, apart from a tail that may start one */
            u32 keep = 0;

            for (u32 k = o->rx_fill < 3 ? o->rx_fill : 3; k; k--) {
                bool ok = true;

                for (u32 j = 0; j < k; j++)
                    ok = ok && o->rx[o->rx_fill - k + j] == magic[j];
                if (ok) {
                    keep = k;
                    break;
                }
            }
            rx_drop(o, o->rx_fill - keep);
            return;
        }
        if (i)
            rx_drop(o, i);
        if (o->rx_fill < OBL_HDR)
            return;
        len = get16(o->rx + 6);
        if (o->rx[4] != OBL_VER || len > OBL_MAX_PAYLOAD) {
            o->n_bad_ver++;
            rx_drop(o, 4);
            continue;
        }
        need = OBL_HDR + len + 4;
        if (o->rx_fill < need)
            return;
        if (obl_crc32(0, o->rx + 4, 4 + len) != get32(o->rx + OBL_HDR + len)) {
            o->n_bad_crc++;
            rx_drop(o, 4);
            continue;
        }
        dispatch(o, o->rx[5], o->rx + OBL_HDR, len);
        rx_drop(o, need);
    }
}

void oblink_feed(struct oblink *o, const u8 *p, u32 n, u64 now_ms)
{
    while (n) {
        u32 room = OBL_FRAME_MAX - o->rx_fill, k = n < room ? n : room;

        memcpy(o->rx + o->rx_fill, p, k);
        o->rx_fill += k;
        p += k;
        n -= k;
        o->rx_stamp = now_ms;
        rx_scan(o);
    }
}

void oblink_session_reset(struct oblink *o)
{
    o->rx_fill = 0;
    o->pk_active = false;
    o->mon_state = o->mon_state == 1 ? 1 : 0; /* a command in flight finishes in the monitor; its text is not sent */
    if (o->mon_state)
        o->mon_state = 3;
}

/* ---- tick: partial frames and the monitor's output ---- */

void oblink_tick(struct oblink *o, u64 now_ms)
{
    /* now_ms is the main loop's time at the start of its pass; a piece fed later in the same pass carries a later stamp (hw 2026-12-03: u64 underflow here abandoned a frame that was arriving, ~1 in 130) */
    if (o->rx_fill && now_ms > o->rx_stamp && now_ms - o->rx_stamp >= OBL_PARTIAL_MS) { /* a partial frame (or a held magic prefix) with nothing new: abandoned */
        o->n_partial++;
        rx_drop(o, o->rx_fill >= 4 && magic_at(o->rx) ? 4 : o->rx_fill);
        rx_scan(o);
    }
    if (o->mon_state == 1 || o->mon_state == 3) { /* pending: the monitor works (state 3: the session was lost, nobody listens) */
        u32 len = o->mon_len;
        int rc = o->ops.mon_poll(o->ops.ctx, o->mon_buf, o->mon_max, &len, now_ms);

        o->mon_len = len;
        if (rc != OBL_M_PENDING) {
            o->mon_rc = rc;
            o->mon_state = o->mon_state == 3 ? 0 : 2;
        }
    } else if (o->mon_state == 0) {
        u32 len = 0; /* idle: a delayed action (reboot, usb reset) still runs from the poll */
        o->ops.mon_poll(o->ops.ctx, o->mon_buf, o->mon_max, &len, now_ms);
    }
    while (o->mon_state == 2) {
        u8 h[2];

        put16(h, o->mon_id);
        if (o->mon_off < o->mon_len) {
            u32 k = o->mon_len - o->mon_off;

            k = k < OBL_MON_CHUNK ? k : OBL_MON_CHUNK;
            if (!send_frame(o, OBL_MON_OUT, h, 2, (const u8 *)o->mon_buf + o->mon_off, k))
                break;
            o->mon_off += k;
        } else {
            u8 e[3];

            put16(e, o->mon_id);
            e[2] = o->mon_rc == OBL_M_OK ? OBL_MON_OK : OBL_MON_E01;
            if (!send_frame(o, OBL_MON_END, e, 3, 0, 0))
                break;
            o->mon_state = 0;
        }
    }
}
