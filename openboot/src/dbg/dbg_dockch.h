/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The monitor on the dockchannel-uart FIFO (MON_DOCKCHANNEL=1). After the host's `macvdmtool debugusb` the SoC's native 8-channel KIS carries what is
 * stored to the FIFO's TX register on channel 0 and hands what the host writes there to its RX register (hw-run 2026-11-13). This is the third transport of
 * the debug core's RSP stub: the stub sees a byte pipe, this file moves the bytes between the pipe and the FIFO.
 *
 * RX is polled from the debug core's loop, a bounded number of bytes a pass, straight into rsp_feed; TX is whatever rsp_drain owes, written while the FIFO has
 * room and never waited for (the rest stays in the stub's reply buffer for the next pass). The console (the main core's printf) writes the same TX FIFO, so a
 * reply is written under a lock shared with it: the console's write calls and the stub's replies never interleave, and a host-side RSP parser can skip the
 * console text between packets. The lock lives in the mailbox (dockch_lock) as a token: DOCKCH_LOCK_FREE, held by the debug core or by the console. A console
 * that waited DOCKCH_CON_STEAL_MS for it takes it anyway (the debug core died, or the host stopped reading the FIFO): the console must not hang on the debug link.
 *
 * Registers (base = the node's reg[0], 0x288E28000; data window at +0x4000): TX +0x4004 (32-bit store, byte in bits 7:0) and TX_FREE +0x4014 (& 0xfff), both
 * proven by iBoot and XNU; RX byte pop +0x401c (byte in bits 15:8) as XNU's _dockchannel_receive_data and AppleDockChannel's _readBytesGated; RX count +0x402c
 * (& 0xffff) as AppleDockChannel and the in-tree dockchannel_uart.c. XNU's _dockchannel_receive_ready tests +0x4018 & 0x7f instead: the runtime's rx_count takes
 * +0x402c and, when that is 0, +0x4018 & 0x7f (hw run native-kis-1: console text came out on the native ch-0, the monitor got no byte).
 */
#ifndef DBG_DOCKCH_H
#define DBG_DOCKCH_H

#include "dbg/dbg_rsp.h"
#include "lifeline.h"
#include "types.h"

#define DOCKCH_TX_OFF      0x4004
#define DOCKCH_TX_FREE_OFF 0x4014
#define DOCKCH_RX_OFF      0x401c
#define DOCKCH_RX_CNT_OFF  0x402c
#define DOCKCH_RX_STAT_OFF 0x4018 /* XNU's _dockchannel_receive_ready: & 0x7f */
#define DOCKCH_RX_STAT_MASK 0x7fu
#define DOCKCH_TX_FREE_MASK 0xfffu
#define DOCKCH_RX_CNT_MASK  0xffffu

#define DOCKCH_IN        128   /* bytes taken from the FIFO at once */
#define DOCKCH_RX_BUDGET 512   /* at most this many bytes a pass */
#define DOCKCH_TX_BURST  64
#define DOCKCH_CON_STEAL_MS 50
#define DOCKCH_TX_WAIT_MS   5    /* the console drops a byte that found the TX FIFO full for this long (dockch_tx_admit): the host stopped reading */
#define DOCKCH_O_PKT     256   /* bytes of monitor text per O packet on this transport: a reply holds the console off while it is written */

enum { DOCKCH_LOCK_FREE, DOCKCH_LOCK_DBG, DOCKCH_LOCK_CON };

/* The FIFO as this file sees it; tx_free and rx_count return the masked counts. */
struct dockch_io {
    u32 (*tx_free)(void *ctx);
    void (*tx)(void *ctx, u8 byte);
    u32 (*rx_count)(void *ctx);
    u32 (*rx_raw)(void *ctx); /* the RX data register as read: the byte is in bits 15:8 */
    void *ctx;
};

struct dockch {
    const struct dockch_io *io;
    volatile u32 *lock; /* DOCKCH_LOCK_* */
    bool holding;       /* a reply is part-written and the lock is ours */
    u8 in[DOCKCH_IN];
    u32 in_off, in_len;
    u32 rx_total, tx_total, lock_busy, lock_lost, passes;
    u64 last_rx; /* the last eight bytes taken from RX, the newest in the low byte */
    volatile struct dockch_shared *shared; /* the trace ring and the packet record; NULL: none kept */
    u32 pkt_seen;                          /* the stub's pkt_seq last published */
};

/* A lock left as DOCKCH_LOCK_DBG by an earlier run of this core is released. */
void dockch_init(struct dockch *d, const struct dockch_io *io, volatile u32 *lock, volatile struct dockch_shared *shared);
/* One pass: FIFO to the stub, the stub's tick, the stub's output to the FIFO. */
void dockch_pass(struct dockch *d, struct dbg_rsp *r, u64 now);
/* Nothing is owed to the host on this transport: no reply is part-written, and the stub is idle. */
bool dockch_idle(const struct dockch *d, const struct dbg_rsp *r);
/* Takes the lock for a burst when it is free and no reply is part-written: true when it is ours. */
bool dockch_lock_take(struct dockch *d);
/* Gives the lock back (the runtime stops or halts). */
void dockch_release(struct dockch *d);

/* The console's side (the main core, any code that stores to the same TX FIFO): takes the lock before a write call, and leaves it after.
 * wait_ticks bounds the wait (get_ticks returns the counter): true when the lock was free, false when it was taken from the debug core after the wait. */
bool dockch_con_enter(volatile u32 *lock, u64 (*get_ticks)(void), u64 wait_ticks);
void dockch_con_leave(volatile u32 *lock);


/* The lifeline ring on the FIFO (an image without the gadget, whose console on the host side is native ch-0): what UEFI and the other cores append to the ring while the guest
 * runs (edk2 DEBUG, the EL2 layer's own lines) never reached the host there, because dbg_console_tick serves the gadget's channel 0 only (hw runs nk-b2, nk-b3: after
 * `nvme-s2: 309 pages unmapped` the console was silent for 180 s while the ring held the whole firmware trace to ExitBootServices). The main core's own printf writes the FIFO
 * itself (and the ring too), so the relay starts at the ring's head when the guest starts: dockch_con_follow keeps the cursor on the head until then. Bytes go out under the
 * same lock as the monitor's replies, a bounded run a pass, never waiting for room. */
#define DOCKCH_CON_RUN 128
struct dockch_con {
    const volatile lifeline_log_t *ring; /* NULL: nothing to relay */
    u64 cursor;
    bool mid_line;
    u32 sent, marks, lock_busy;
};
void dockch_con_init(struct dockch_con *c, const volatile lifeline_log_t *ring);
/* Cursor to the ring's head (nothing before it is relayed). */
void dockch_con_follow(struct dockch_con *c);
/* One run of new ring bytes to the FIFO when the lock is free and there is room; a lapped or reset ring says `[dbg] lost N bytes` / `[dbg] log reset` first. */
void dockch_con_pass(struct dockch_con *c, struct dockch *d);

#endif
