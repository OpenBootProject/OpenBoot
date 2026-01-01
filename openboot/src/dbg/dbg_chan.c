/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include <string.h>

#include "dbg/dbg_chan.h"

_Static_assert((DBG_CHAN_RING_SIZE & (DBG_CHAN_RING_SIZE - 1)) == 0, "ring cap is a power of 2");

static u32 min32(u32 a, u32 b)
{
    return a < b ? a : b;
}

static u32 ring_avail(const struct dbg_chan_ring *r)
{
    return r->head - r->tail;
}

static u32 ring_space(const struct dbg_chan_ring *r)
{
    return r->cap - ring_avail(r);
}

static u32 ring_push(struct dbg_chan_ring *r, const u8 *p, u32 n)
{
    u32 at = r->head & (r->cap - 1), first;

    n = min32(n, ring_space(r));
    first = min32(n, r->cap - at);
    memcpy(r->buf + at, p, first);
    memcpy(r->buf, p + first, n - first);
    r->head += n;
    return n;
}

/* Copies up to n oldest bytes without taking them. */
static u32 ring_peek(const struct dbg_chan_ring *r, u8 *p, u32 n)
{
    u32 at = r->tail & (r->cap - 1), first;

    n = min32(n, ring_avail(r));
    first = min32(n, r->cap - at);
    memcpy(p, r->buf + at, first);
    memcpy(p + first, r->buf, n - first);
    return n;
}

static u32 ring_pop(struct dbg_chan_ring *r, u8 *p, u32 n)
{
    n = ring_peek(r, p, n);
    r->tail += n;
    return n;
}

void dbg_chan_init(struct dbg_chan *c, u8 id, u64 cfg, u64 data, u64 agent0, u8 *rxbuf, u32 rxcap,
                   u8 *txbuf, u32 txcap)
{
    memset(c, 0, sizeof *c);
    c->channel_id = id;
    c->wspace = DBG_CHAN_WSPACE_DEFAULT;
    c->config_base = cfg;
    c->data_base = data;
    c->agent0_base = agent0;
    c->rx.buf = rxbuf;
    c->rx.cap = rxcap;
    c->tx.buf = txbuf;
    c->tx.cap = txcap;
}

u32 dbg_chan_read(struct dbg_chan *c, void *p, u32 n)
{
    return ring_pop(&c->rx, p, n);
}

u32 dbg_chan_write(struct dbg_chan *c, const void *p, u32 n)
{
    return ring_push(&c->tx, p, n);
}

u32 dbg_chan_rx_avail(const struct dbg_chan *c)
{
    return ring_avail(&c->rx);
}

u32 dbg_chan_tx_space(const struct dbg_chan *c)
{
    return ring_space(&c->tx);
}

u32 dbg_chan_tx_avail(const struct dbg_chan *c)
{
    return ring_avail(&c->tx);
}

u32 dbg_chan_tx_peek(const struct dbg_chan *c, void *dst, u32 n)
{
    return ring_peek(&c->tx, dst, n);
}

void dbg_chan_tx_drop(struct dbg_chan *c, u32 n)
{
    c->tx.tail += min32(n, ring_avail(&c->tx));
}
