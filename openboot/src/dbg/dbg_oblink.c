/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include <string.h>

#include "dbg/dbg_oblink.h"
#include "dbg/dbg_hw.h"
#include "dbg/dbg_util.h"

#define CONSOLE_RESERVE 20480u /* txq space that console text leaves free for frames (the largest is a MON_OUT chunk) */
#define CRC_SLICE       0x10000u
#define OBL_REPLAY_TAIL 8192u /* the attach replay: the last 8 KB of the lifeline ring */
#define OBL_IN_TD       3840u /* the longest IN transfer: 7.5 packets of 512, ends in a short packet */

static int mon_exec_op(void *ctx, const char *line, char *out, u32 max, u32 *len, u64 now_ms)
{
    struct dbg_oblink *g = ctx;
    struct dbg_mon_out o = {out, *len, max};
    int rc = mon_exec(g->mon, line, &o, dbg_now());

    (void)now_ms;
    *len = o.len;
    if (rc == MON_PENDING)
        g->mon->owner = &g->token;
    return rc;
}

static int mon_poll_op(void *ctx, char *out, u32 max, u32 *len, u64 now_ms)
{
    struct dbg_oblink *g = ctx;
    struct dbg_mon_out o = {out, *len, max};
    int rc = MON_OK;

    (void)now_ms;
    if (g->mon->owner && g->mon->owner != &g->token)
        return MON_OK; /* another transport's request is out: only it polls (it would take the reply) */
    rc = mon_poll(g->mon, &o, dbg_now());
    *len = o.len;
    if (rc != MON_PENDING && g->mon->owner == &g->token)
        g->mon->owner = NULL;
    return rc;
}

static bool mon_busy_op(void *ctx)
{
    struct dbg_oblink *g = ctx;

    return g->mon->owner && g->mon->owner != &g->token;
}

/* the verified sideload window: empty until the scan of the main core's candidate block has passed */
static bool window_op(void *ctx, u64 *base, u64 *size)
{
    struct dbg_oblink *g = ctx;

    *base = g->link->tadfu.win.base;
    *size = g->link->tadfu.win.size;
    return *base && *size;
}

static void mem_write_op(void *ctx, u64 addr, const void *p, u32 n)
{
    (void)ctx;
    memcpy((void *)addr, p, n);
    dbg_dc_civac((const void *)addr, n); /* the main core and the sideload reader see DRAM, not this core's cache */
    dbg_dsb();
}

static u32 mem_crc_op(void *ctx, u64 addr, u64 n)
{
    u32 crc = 0;

    (void)ctx;
    for (u64 off = 0; off < n;) {
        u32 k = n - off < CRC_SLICE ? (u32)(n - off) : CRC_SLICE;

        dbg_dc_civac((const void *)(addr + off), k); /* drop whatever this core cached: the CRC is of DRAM */
        dbg_dsb();
        crc = obl_crc32(crc, (const void *)(addr + off), k);
        off += k;
    }
    return crc;
}

void dbg_oblink_init(struct dbg_oblink *g, struct dbg_mon *mon, struct dbg_link *kis, struct dbg_console *con, struct dbg_dwc3 *usb, volatile struct dbg_mbox *mb,
                     const char *build, u8 *rx, u8 *txq, u32 txcap, char *mon_buf, u32 mon_max)
{
    struct oblink_ops ops = {g, mon_exec_op, mon_poll_op, mon_busy_op, window_op, mem_write_op, mem_crc_op};

    *g = (struct dbg_oblink){.mon = mon, .link = kis, .con = con, .usb = usb, .mb = mb};
    oblink_init(&g->ol, &ops, build, rx, txq, txcap, mon_buf, mon_max);
}

void dbg_oblink_rx(void *ctx, const u8 *data, u32 len, bool short_pkt)
{
    struct dbg_oblink *g = ctx;

    (void)short_pkt;
    g->rx_bytes += len;
    oblink_feed(&g->ol, data, len, dbg_now() / dbg_ticks_per_ms());
}

void dbg_oblink_session(void *ctx, bool configured)
{
    struct dbg_oblink *g = ctx;

    g->up = configured;
    oblink_session_reset(&g->ol);
    if (configured) {
        __atomic_fetch_add(&g->mb->host_sessions, 1, __ATOMIC_RELAXED); /* the main loop's 0 -> nonzero edge lights the UI's "Host attached" */
        oblink_send_hello(&g->ol);
    }
    __atomic_store_n(&g->mb->host_attached, configured ? 1u : 0u, __ATOMIC_RELEASE);
}

/* The state byte of HELLO_REPLY */
static u8 link_state(const struct dbg_oblink *g)
{
    return g->mb->main_stage == DBG_STAGE_IN_UEFI ? OBL_ST_GUEST : OBL_ST_HOLD;
}

/* Console: the lifeline ring through the KIS console's walker into channel 0's byte ring (no KIS session behind it), then into the engine's queue */
static void console_pass(struct dbg_oblink *g, u64 now)
{
    struct dbg_chan *ch0 = &g->link->chan[0];
    u8 buf[256];
    u32 n;

    if (g->ol.replay) {
        char note[96];
        u64 total = g->con->ring ? g->con->ring->write_off : 0, from;

        g->ol.replay = false;
        /* OBL_CAP_REPLAY: the last OBL_REPLAY_TAIL bytes of the log ring, not all of it: the first burst through the IN queue is small (`log <bytes>` reads more) */
        from = dbg_console_reset_tail(g->con, ch0, OBL_REPLAY_TAIL);
        dbg_snprintf(note, sizeof note, "[obl] replay: ring bytes %lu..%lu (`log <bytes>` for more)", from, total);
        dbg_console_notice(g->con, ch0, note);
        g->hold_pend = true; /* the ring may have lapped the hold's lines by now: its one-line record goes first, then its cfg/diag lines, from the mailbox */
        g->hold_off = 0;
        g->hlog_pend = true;
        g->hlog_off = 0;
    }
    if (g->hold_pend) {
        char line[sizeof g->mb->hold_line + 8];
        u32 n = 0, k = 0;

        for (const char *t = "[hold] "; *t; t++)
            line[n++] = *t;
        while (k < sizeof g->mb->hold_line - 1 && g->mb->hold_line[k])
            line[n++] = g->mb->hold_line[k++];
        line[n++] = '\n';
        if (k && g->hold_off < n && oblink_tx_space(&g->ol) > CONSOLE_RESERVE + n)
            g->hold_off += oblink_console(&g->ol, line + g->hold_off, n - g->hold_off);
        if (!k || g->hold_off >= n)
            g->hold_pend = false;
    }
    if (g->hlog_pend && !g->hold_pend) {
        const volatile char *t = g->mb->hold_log;
        char chunk[160];
        u32 n = 0;

        while (n < sizeof chunk && g->hlog_off + n < sizeof g->mb->hold_log && t[g->hlog_off + n])
            n++;
        for (u32 i = 0; i < n; i++)
            chunk[i] = t[g->hlog_off + i];
        if (n && oblink_tx_space(&g->ol) > CONSOLE_RESERVE + n)
            g->hlog_off += oblink_console(&g->ol, chunk, n);
        if (!n || !t[g->hlog_off])
            g->hlog_pend = false;
    }
    if (!g->hlog_pend)
        dbg_console_tick(g->con, ch0);
    /* Console text only goes into a shallow queue, and not at all while a push has sent in the last 300 ms: the frames (PUSH_ACK, PONG, MON_OUT) are in the same queue, and an ack must not wait behind
     * a backlog of ring text (the text stays in the ring and goes when the queue is shallow) */
    while (!g->hlog_pend && !(g->ol.pk_active && now / dbg_ticks_per_ms() < g->ol.rx_stamp + 300) && oblink_tx_space(&g->ol) > CONSOLE_RESERVE && g->ol.txhead - g->ol.txtail <= OBL_IN_TD && (n = dbg_chan_tx_peek(ch0, buf, sizeof buf))) {
        u32 took = oblink_console(&g->ol, (const char *)buf, n);

        dbg_chan_tx_drop(ch0, took);
        if (took < n)
            break;
    }
}

static void tx_pass(struct dbg_oblink *g)
{
    const u8 *p;
    u32 n;

    while (g->up && (n = oblink_tx_peek(&g->ol, &p))) {
        int rc;

        /* Short transfers only (a plain serial device's size): at most OBL_IN_TD bytes, and never an exact multiple of the 512-byte packet, so no transfer needs
         * a zero-length-packet TRB. The 0x9000-byte transfers of the first hardware run (always a multiple of 512, so each came with a ZLP TRB, four slots deep)
         * were followed by the IN endpoint going quiet with the TRBs still hardware-owned (hw run of oblink-688fff8). */
        if (n > OBL_IN_TD)
            n = OBL_IN_TD;
        else if (n >= 512 && (n & 511) == 0)
            n--;
        rc = dwc3_in_submit(g->usb, p, n);
        if (rc) { /* EBUSY: the IN queue is full, the bytes stay queued */
            g->tx_busy++;
            break;
        }
        g->tx_bytes += n;
        oblink_tx_drop(&g->ol, n);
    }
}

void dbg_oblink_pass(struct dbg_oblink *g, u64 now)
{
    u32 used = g->ol.txhead - g->ol.txtail;

    if (used > g->txq_max)
        g->txq_max = used;
    g->ol.state = link_state(g);
    oblink_tick(&g->ol, now / dbg_ticks_per_ms());
    if (g->up)
        console_pass(g, now);
    tx_pass(g);
}
