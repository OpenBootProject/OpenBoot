/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The pure model of the guest's virtual PL011 (kdvuart.h). */

#include "kdvuart.h"
#include "string.h"

#define H(p) ((p)->h)

static inline u32 ld(const u32 *w) { return __atomic_load_n(w, __ATOMIC_ACQUIRE); }
static inline void st(u32 *w, u32 v) { __atomic_store_n(w, v, __ATOMIC_RELEASE); }

void kdv_init(struct kdv_page *p, u32 subtype)
{
    memset(p, 0, sizeof *p);
    H(p).magic = KDV_MAGIC;
    H(p).version = KDV_VERSION;
    H(p).base = KDV_BASE;
    H(p).size = KDV_SIZE;
    H(p).subtype = subtype;
    H(p).cr = 0x300;  /* PL011 reset: TXE | RXE, UARTEN clear (not enforced) */
    H(p).ifls = 0x12; /* PL011 reset value */
}

bool kdv_attached(struct kdv_page *p, u64 now_ms)
{
    u32 seq = ld(&H(p).poll_seq);

    if (seq != H(p).seen_seq) {
        H(p).seen_seq = seq;
        H(p).seen_ms = now_ms;
    }
    H(p).attached = (H(p).host_flags & 1u) && now_ms - H(p).seen_ms < KDV_ATTACH_MS;
    return H(p).attached;
}

static u32 tx_used(struct kdv_page *p) { return ld(&H(p).tx_head) - ld(&H(p).tx_tail); }
static u32 rx_used(struct kdv_page *p) { return ld(&H(p).rx_head) - ld(&H(p).rx_tail); }

static u32 fr(struct kdv_page *p, u64 now_ms)
{
    u32 v = KDV_FR_CTS | KDV_FR_DSR | KDV_FR_DCD;
    bool att = kdv_attached(p, now_ms);
    u32 tx = tx_used(p), rx = rx_used(p);

    if (!rx)
        v |= KDV_FR_RXFE;
    if (rx >= KDV_RX_SIZE)
        v |= KDV_FR_RXFF;
    if (att && tx >= KDV_TX_SIZE)
        v |= KDV_FR_TXFF;
    if (!att || !tx)
        v |= KDV_FR_TXFE;
    else
        v |= KDV_FR_BUSY;
    return v;
}

static u32 ris(struct kdv_page *p, u64 now_ms)
{
    u32 f = fr(p, now_ms), v = 0;

    if (!(f & KDV_FR_RXFE))
        v |= KDV_INT_RX;
    if (!(f & KDV_FR_TXFF))
        v |= KDV_INT_TX;
    return v;
}

static const u8 periph_id[8] = {0x11, 0x10, 0x34, 0x00, 0x0d, 0xf0, 0x05, 0xb1}; /* PL011 r1p5 PeriphID0..3, PCellID0..3 */

static u32 reg_read(struct kdv_page *p, u32 reg, u64 now_ms)
{
    switch (reg) {
    case KDV_DR: {
        u32 t = ld(&H(p).rx_tail);

        if (ld(&H(p).rx_head) == t) {
            H(p).rx_empty_reads++;
            return 0;
        }
        u32 b = p->rx[t % KDV_RX_SIZE];

        st(&H(p).rx_tail, t + 1);
        H(p).rx_bytes++;
        return b;
    }
    case KDV_RSR:
        return 0;
    case KDV_FR:
        return fr(p, now_ms);
    case KDV_ILPR:
        return H(p).ilpr;
    case KDV_IBRD:
        return H(p).ibrd;
    case KDV_FBRD:
        return H(p).fbrd;
    case KDV_LCRH:
        return H(p).lcrh;
    case KDV_CR:
        return H(p).cr;
    case KDV_IFLS:
        return H(p).ifls;
    case KDV_IMSC:
        return H(p).imsc;
    case KDV_RIS:
        return ris(p, now_ms);
    case KDV_MIS:
        return ris(p, now_ms) & H(p).imsc;
    case KDV_DMACR:
        return H(p).dmacr;
    default:
        if (reg >= KDV_PERIPH && reg < KDV_PERIPH + 0x20)
            return periph_id[(reg - KDV_PERIPH) / 4];
        H(p).unknown++;
        return 0;
    }
}

static void reg_write(struct kdv_page *p, u32 reg, u32 v, u64 now_ms)
{
    switch (reg) {
    case KDV_DR: {
        u32 h = ld(&H(p).tx_head);

        if (!kdv_attached(p, now_ms)) {
            H(p).tx_drop++;
            return;
        }
        if (h - ld(&H(p).tx_tail) >= KDV_TX_SIZE) { /* the guest wrote while TXFF: the byte is lost, counted */
            H(p).tx_stall++;
            H(p).tx_drop++;
            return;
        }
        p->tx[h % KDV_TX_SIZE] = (u8)v;
        st(&H(p).tx_head, h + 1);
        H(p).tx_bytes++;
        return;
    }
    case KDV_RSR: /* ECR: clears errors, none are kept */
    case KDV_ICR:
        return;
    case KDV_ILPR:
        H(p).ilpr = v & 0xff;
        return;
    case KDV_IBRD:
        H(p).ibrd = v & 0xffff;
        return;
    case KDV_FBRD:
        H(p).fbrd = v & 0x3f;
        return;
    case KDV_LCRH:
        H(p).lcrh = v & 0xff;
        return;
    case KDV_CR:
        H(p).cr = v & 0xffff;
        return;
    case KDV_IFLS:
        H(p).ifls = v & 0x3f;
        return;
    case KDV_IMSC:
        H(p).imsc = v & 0x7ff;
        return;
    case KDV_DMACR:
        H(p).dmacr = v & 7;
        return;
    default:
        H(p).unknown++; /* FR, RIS, MIS and the ID registers are read-only; anything else is not there */
        return;
    }
}

/* Byte lanes: the registers are 32 bits; a 1- or 2-byte access at reg+k addresses the lane. A narrow write to a stored register merges with its value. */
u32 kdv_read(struct kdv_page *p, u32 off, u8 size, u64 now_ms)
{
    u32 reg = off & ~3u, lane = off & 3u, v;

    H(p).reads++;
    if (size != 1 && size != 2 && size != 4) {
        H(p).bad_size++;
        return 0;
    }
    if (lane + size > 4) {
        H(p).bad_size++;
        return 0;
    }
    v = reg_read(p, reg, now_ms) >> (8 * lane);
    return size == 4 ? v : v & ((1u << (8 * size)) - 1);
}

void kdv_write(struct kdv_page *p, u32 off, u8 size, u32 val, u64 now_ms)
{
    u32 reg = off & ~3u, lane = off & 3u;

    H(p).writes++;
    if ((size != 1 && size != 2 && size != 4) || lane + size > 4) {
        H(p).bad_size++;
        return;
    }
    if (size < 4 && reg != KDV_DR) {
        u32 mask = ((1u << (8 * size)) - 1) << (8 * lane), cur = 0;

        switch (reg) {
        case KDV_ILPR: cur = H(p).ilpr; break;
        case KDV_IBRD: cur = H(p).ibrd; break;
        case KDV_FBRD: cur = H(p).fbrd; break;
        case KDV_LCRH: cur = H(p).lcrh; break;
        case KDV_CR:   cur = H(p).cr; break;
        case KDV_IFLS: cur = H(p).ifls; break;
        case KDV_IMSC: cur = H(p).imsc; break;
        case KDV_DMACR: cur = H(p).dmacr; break;
        default: break;
        }
        val = (cur & ~mask) | ((val << (8 * lane)) & mask);
    } else if (reg == KDV_DR) {
        val &= 0xff; /* the data byte is lane 0 whatever the access width; a byte write at +1..3 is not DR */
        if (lane) {
            H(p).unknown++;
            return;
        }
    }
    reg_write(p, reg, val, now_ms);
}

/* ---- host side ---- */

#define OFF(f) ((u32)offsetof(struct kdv_hdr, f))

int kdv_host_poll(const struct kdv_mem *m, u64 page, const u8 *in, u32 in_n, u8 *out, u32 out_max, struct kdv_poll *res)
{
    struct kdv_hdr h;
    u32 n, from, seg, free_rx, put, host_flags;

    memset(res, 0, sizeof *res);
    if (m->rd(m->ctx, page, &h, sizeof h))
        return KDV_POLL_FAULT;
    if (h.magic != KDV_MAGIC || h.version != KDV_VERSION)
        return KDV_POLL_BAD_PAGE;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);

    /* guest -> host: take what is there, publish the new tail after the copy */
    n = h.tx_head - h.tx_tail;
    if (n > KDV_TX_SIZE)
        n = KDV_TX_SIZE; /* corrupt index: bounded */
    if (n > out_max)
        n = out_max;
    from = h.tx_tail % KDV_TX_SIZE;
    seg = KDV_TX_SIZE - from < n ? KDV_TX_SIZE - from : n;
    if (n) {
        if (m->rd(m->ctx, page + KDV_HDR_BYTES + from, out, seg))
            return KDV_POLL_FAULT;
        if (n > seg && m->rd(m->ctx, page + KDV_HDR_BYTES, out + seg, n - seg))
            return KDV_POLL_FAULT;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        u32 tail = h.tx_tail + n;
        if (m->wr(m->ctx, page + OFF(tx_tail), &tail, 4))
            return KDV_POLL_FAULT;
    }
    res->got = n;
    res->tx_pending = h.tx_head - h.tx_tail - n;

    /* host -> guest */
    free_rx = KDV_RX_SIZE - (h.rx_head - h.rx_tail);
    if (free_rx > KDV_RX_SIZE)
        free_rx = 0;
    put = in_n < free_rx ? in_n : free_rx;
    if (put) {
        from = h.rx_head % KDV_RX_SIZE;
        seg = KDV_RX_SIZE - from < put ? KDV_RX_SIZE - from : put;
        if (m->wr(m->ctx, page + KDV_HDR_BYTES + KDV_TX_SIZE + from, in, seg))
            return KDV_POLL_FAULT;
        if (put > seg && m->wr(m->ctx, page + KDV_HDR_BYTES + KDV_TX_SIZE, in + seg, put - seg))
            return KDV_POLL_FAULT;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        u32 head = h.rx_head + put;
        if (m->wr(m->ctx, page + OFF(rx_head), &head, 4))
            return KDV_POLL_FAULT;
    }
    res->sent = put;
    res->rx_free = free_rx - put;

    /* the heartbeat last: the guest sees "attached" only after the data it may be waiting on is in place */
    res->poll_seq = h.poll_seq + 1;
    host_flags = h.host_flags | 1u;
    if (m->wr(m->ctx, page + OFF(host_flags), &host_flags, 4) || m->wr(m->ctx, page + OFF(poll_seq), &res->poll_seq, 4))
        return KDV_POLL_FAULT;
    return KDV_POLL_OK;
}
