/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "dbg/dbg_dockch.h"
#include "dbg/dbg_hw.h"
#include "dbg/dbg_util.h"

static bool lock_try(struct dockch *d)
{
    u32 expect = DOCKCH_LOCK_FREE;

    return __atomic_compare_exchange_n(d->lock, &expect, DOCKCH_LOCK_DBG, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

/* The lock for one burst of the ring relay: true when it is ours (holding is set; dockch_release gives it back). */
bool dockch_lock_take(struct dockch *d)
{
    if (d->holding || !lock_try(d))
        return false;
    d->holding = true;
    return true;
}

void dockch_release(struct dockch *d)
{
    u32 mine = DOCKCH_LOCK_DBG;

    if (d->holding)
        __atomic_compare_exchange_n(d->lock, &mine, DOCKCH_LOCK_FREE, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    d->holding = false;
}

void dockch_init(struct dockch *d, const struct dockch_io *io, volatile u32 *lock, volatile struct dockch_shared *shared)
{
    u32 mine = DOCKCH_LOCK_DBG;

    *d = (struct dockch){.io = io, .lock = lock, .shared = shared};
    __atomic_compare_exchange_n(lock, &mine, DOCKCH_LOCK_FREE, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

bool dockch_idle(const struct dockch *d, const struct dbg_rsp *r)
{
    return !d->holding && rsp_idle(r);
}

/* The stub's output into the FIFO, one reply at a time under the lock. A reply the FIFO cannot take whole stays held (lock and all) until it has gone. */
static void tx_pump(struct dockch *d, struct dbg_rsp *r)
{
    u8 buf[DOCKCH_TX_BURST];

    for (;;) {
        u32 pending = rsp_pending(r), room, n;

        if (!pending) {
            dockch_release(d);
            return;
        }
        if (d->holding && __atomic_load_n(d->lock, __ATOMIC_ACQUIRE) != DOCKCH_LOCK_DBG) {
            d->holding = false; /* the console took it from us: the packet is cut, the host will ask again */
            d->lock_lost++;
        }
        if (!d->holding) {
            if (!lock_try(d)) {
                d->lock_busy++;
                return;
            }
            d->holding = true;
        }
        room = d->io->tx_free(d->io->ctx);
        if (!room)
            return;
        n = pending < room ? pending : room;
        if (n > sizeof buf)
            n = sizeof buf;
        n = rsp_drain(r, buf, n);
        for (u32 i = 0; i < n; i++)
            d->io->tx(d->io->ctx, buf[i]);
        d->tx_total += n;
    }
}

void dockch_pass(struct dockch *d, struct dbg_rsp *r, u64 now)
{
    u32 budget = DOCKCH_RX_BUDGET;

    d->passes++;
    for (;;) {
        u32 n;

        d->in_off += rsp_feed(r, d->in + d->in_off, d->in_len - d->in_off, now);
        if (d->in_off < d->in_len)
            break; /* a whole packet waits for the reply buffer: the tail stays for the next pass */
        d->in_off = d->in_len = 0;
        if (!budget)
            break;
        n = d->io->rx_count(d->io->ctx);
        if (!n)
            break;
        if (n > sizeof d->in)
            n = sizeof d->in;
        if (n > budget)
            n = budget;
        for (u32 i = 0; i < n; i++) {
            u32 cnt = d->io->rx_count(d->io->ctx), raw = d->io->rx_raw(d->io->ctx);

            d->in[i] = (u8)(raw >> 8);
            d->last_rx = d->last_rx << 8 | d->in[i];
            if (d->shared) {
                u32 k = d->shared->trace_n % DOCKCH_TRACE;

                d->shared->trace_raw[k] = raw;
                d->shared->trace_cnt[k] = (u16)cnt;
                d->shared->trace_n++;
            }
        }
        d->in_len = n;
        d->rx_total += n;
        budget -= n;
    }
    if (d->shared && r->pkt_seq != d->pkt_seen) { /* a packet finished arriving since the last pass: the main core says what it was */
        d->shared->pkt_len = r->pkt_len;
        d->shared->pkt_ok = r->pkt_ok;
        for (u32 i = 0; i < sizeof d->shared->pkt_cmd; i++)
            d->shared->pkt_cmd[i] = r->pkt_cmd[i];
        d->pkt_seen = r->pkt_seq;
        d->shared->pkt_seq = r->pkt_seq;
    }
    rsp_tick(r, now);
    tx_pump(d, r);
}

bool dockch_con_enter(volatile u32 *lock, u64 (*get_ticks)(void), u64 wait_ticks)
{
    u64 t0 = get_ticks();

    for (;;) {
        u32 expect = DOCKCH_LOCK_FREE;

        if (__atomic_compare_exchange_n(lock, &expect, DOCKCH_LOCK_CON, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return true;
        if (get_ticks() - t0 >= wait_ticks) {
            __atomic_store_n(lock, DOCKCH_LOCK_CON, __ATOMIC_RELEASE);
            return false; /* stolen */
        }
    }
}

void dockch_con_leave(volatile u32 *lock)
{
    u32 mine = DOCKCH_LOCK_CON;

    __atomic_compare_exchange_n(lock, &mine, DOCKCH_LOCK_FREE, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

void dockch_con_init(struct dockch_con *c, const volatile lifeline_log_t *ring)
{
    *c = (struct dockch_con){.ring = ring};
}

void dockch_con_follow(struct dockch_con *c)
{
    if (!c->ring)
        return;
    dbg_dc_civac((const void *)c->ring, LIFELINE_LOG_HDR); /* the writer is another core */
    c->cursor = c->ring->write_off;
    c->mid_line = false;
}

/* The bytes go out under the lock, into the room the FIFO has, none of them waited for. */
static u32 con_put(struct dockch *d, const char *p, u32 n)
{
    u32 room = d->io->tx_free(d->io->ctx);

    if (n > room)
        n = room;
    for (u32 i = 0; i < n; i++)
        d->io->tx(d->io->ctx, (u8)p[i]);
    d->tx_total += n;
    return n;
}

void dockch_con_pass(struct dockch_con *c, struct dockch *d)
{
    char buf[DOCKCH_CON_RUN];
    struct dbg_ring view;
    u32 n, put;
    u64 end, was;
    bool lost;

    if (!c->ring)
        return;
    dbg_dc_civac((const void *)c->ring, LIFELINE_LOG_HDR);
    end = c->ring->write_off;
    if (end == c->cursor)
        return;
    if (d->holding || !dockch_lock_take(d)) { /* a monitor reply is being written, or the main core's printf holds the FIFO: the cursor waits */
        c->lock_busy++;
        return;
    }
    view = (struct dbg_ring){.write_off = end, .size = LIFELINE_LOG_DATA, .data = (char *)c->ring->data};
    lost = c->cursor > end || end - c->cursor > LIFELINE_LOG_DATA;
    if (lost) {
        char mark[48];
        u32 len;

        was = c->cursor;
        dbg_dc_civac((const void *)c->ring->data, LIFELINE_LOG_DATA);
        dbg_ring_read(&view, &c->cursor, mark, 0); /* moves the cursor to the oldest whole line, reads nothing */
        len = was > end ? dbg_snprintf(mark, sizeof mark, "%s[dbg] log reset\n", c->mid_line ? "\n" : "")
                        : dbg_snprintf(mark, sizeof mark, "%s[dbg] lost %lu bytes\n", c->mid_line ? "\n" : "", c->cursor - was);
        if (d->io->tx_free(d->io->ctx) < len) { /* the marker goes out whole; the cursor has moved, so it is said again on the next pass */
            c->cursor = was;
            dockch_release(d);
            return;
        }
        con_put(d, mark, len);
        c->mid_line = false;
        c->marks++;
    }
    n = end - c->cursor < sizeof buf ? (u32)(end - c->cursor) : (u32)sizeof buf;
    if (n) {
        u32 room = d->io->tx_free(d->io->ctx);
        u64 pos = c->cursor;

        if (n > room)
            n = room;
        if (n) {
            u64 first = LIFELINE_LOG_DATA - pos % LIFELINE_LOG_DATA;

            dbg_dc_civac((const void *)&c->ring->data[pos % LIFELINE_LOG_DATA], first < n ? first : n);
            if (n > first)
                dbg_dc_civac((const void *)c->ring->data, n - first);
            n = dbg_ring_read(&view, &c->cursor, buf, n);
            put = con_put(d, buf, n);
            c->sent += put;
            c->mid_line = buf[n - 1] != '\n';
        }
    }
    dockch_release(d);
}
