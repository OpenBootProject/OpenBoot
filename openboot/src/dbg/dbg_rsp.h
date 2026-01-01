/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * GDB RSP stub (spec 5.8): framing, queries, target.xml and guarded DRAM access. The stub sits on
 * a byte pipe: the transport hands what it received to rsp_feed and sends what rsp_drain returns,
 * and calls rsp_tick from the polled loop.
 */

#ifndef DBG_RSP_H
#define DBG_RSP_H

#include "dbg/dbg_mbox.h"
#include "lifeline.h"
#include "types.h"

struct dbg_mon;

struct dbg_rsp_env {
    volatile struct dbg_mbox *mbox;
    const struct dbg_cfg *cfg;
    const volatile lifeline_log_t *ring;
    struct dbg_mon *mon;
    u32 o_pkt_max; /* bytes of monitor or console text per O packet; 0 = as many as a packet holds */
};

enum { RSP_IDLE, RSP_BODY, RSP_CS_HI, RSP_CS_LO, RSP_DONE };
/* Where a qRcmd reply stands: the monitor still works (PENDING), or its text goes out as O packets
 * and then OK or E01 (SENDING). */
enum { MS_IDLE, MS_PENDING, MS_SENDING };

struct dbg_rsp {
    struct dbg_rsp_env env;
    u8 *rx, *tx;
    u32 rxsize, txsize, maxpay;
    /* Receive: one packet at a time. RSP_DONE is a whole packet in rx that waits for the reply
     * buffer to drain. */
    u32 rx_state, rx_len;
    u8 sum, cs;
    bool over, bad;
    /* Send: tx[0] is the ack slot and tx[1..rep_end) the last framed reply, kept for resends.
     * [tx_pos, tx_end) is what rsp_drain still owes. plen is the payload being built at tx[2]. */
    u32 tx_pos, tx_end, rep_end, plen, resends;
    bool ack;
    bool interrupt_pending; /* a 0x03 outside a packet */
    bool serror_traced;
    /* Running view, from `c` until 0x03 or a main-core fault: new lifeline bytes go out as O packets
     * every 20 ms. con_cursor is how far the ring has been sent, ctx_seq the main_ctx_seq last seen. */
    bool running;
    u64 con_cursor, con_next;
    u32 ctx_seq;
    /* A 0x03 that came while a monitor command was busy is answered with T02 after its OK or E01. */
    bool int_held;
    /* qRcmd: the text sits in the tail of tx, past the largest packet. */
    u32 mon_state, mon_off, mon_len, mon_rc, opkt;
    bool noreply;  /* the packet just run has no reply of its own (`c`, `k`) */
    bool closing;  /* `k` or `D`: the session resets once the output has drained */
    /* The last packet that finished arriving, for a transport's evidence (dbg_dockch.c): how many, its body length, whether its checksum held, its first 31 bytes (NUL ended) */
    u32 pkt_seq, pkt_len;
    bool pkt_ok;
    char pkt_cmd[32];
};

/* tx holds the largest packet, maxpay + 5 bytes, and past it the text of a monitor command: a txsize
 * of 0x10005 leaves no room for it, so give 128 KiB. */
void rsp_init(struct dbg_rsp *r, u8 *rx, u32 rxsize, u8 *tx, u32 txsize, const struct dbg_rsp_env *env);
/* New session: ack mode on, stopped view, nothing pending. A monitor request in flight is cancelled,
 * so its late reply never reaches the next session. `k` and `D` end the session the same way. */
void rsp_reset(struct dbg_rsp *r);
/* Bytes consumed. Takes bytes while rx has space, whether or not a reply is still draining; it
 * stops after a whole packet that has to wait. */
u32 rsp_feed(struct dbg_rsp *r, const u8 *p, u32 n, u64 now);
/* Copies up to max bytes of pending output. */
u32 rsp_drain(struct dbg_rsp *r, u8 *out, u32 max);
/* Nothing is owed to the host: no reply is draining and no monitor command is working (the handover waits for this before it halts the link). */
bool rsp_idle(const struct dbg_rsp *r);
/* Bytes rsp_drain still owes: 0 between replies (a transport that must keep a reply together takes its lock at the first byte and drops it at 0). */
u32 rsp_pending(const struct dbg_rsp *r);
/* Call on every pass of the polled loop, also between sessions (a delayed `reboot` runs from here).
 * Finishes a monitor command, sends its next O packet, runs a packet that waited for the reply
 * buffer, and serves the running view. */
void rsp_tick(struct dbg_rsp *r, u64 now);

/* False if addr is in none of cfg's DRAM ranges; else *ok_len is len cut at that range's end. */
bool dbg_dram_clamp(const struct dbg_cfg *cfg, u64 addr, u64 len, u64 *ok_len);
/* A guarded read of n bytes of DRAM that sees what the main core wrote: 0, or DBG_EFAULT. */
int dbg_mem_read_coherent(u64 addr, void *buf, u32 n);
/* cfg->dram = [base, end) less the DBG region, which lies inside it: a read of our own mailbox, rings
 * or stack is then refused like any address outside DRAM. */
void dbg_dram_set(struct dbg_cfg *cfg, u64 base, u64 end);

#endif
