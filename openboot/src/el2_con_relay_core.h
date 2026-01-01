/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The tick console relay's decisions (el2_con_relay.c does the MMIO): how many bytes of the lifeline ring go to the dockchannel TX FIFO now, and where the next call
 * starts. Pure: a host test runs it. The relay never waits, so a full FIFO or a missing reader costs nothing but the text the ring overwrites meanwhile (counted). */
#ifndef EL2_CON_RELAY_CORE_H
#define EL2_CON_RELAY_CORE_H

#include "types.h"

#define CON_RELAY_BUDGET  256u  /* bytes per call at most: the tick's share of work stays bounded */
#define CON_RELAY_BACKLOG 4096u /* the first call starts this far back in the ring: what the host missed before it latched native */

#define CON_RELAY_TX_FREE_MASK 0xfffu /* TX_FREE is read & 0xfff (dbg_dockch.h DOCKCH_TX_FREE_MASK: the upper bits are not a count; the glue asserts the two are equal) */

struct con_relay {
    u64 pos;      /* the ring's logical offset of the next byte to send */
    u64 sent;     /* bytes written to the FIFO */
    u64 lost;     /* bytes the ring overwrote before they were sent */
    u32 overruns; /* how many times that happened */
    u32 lock_skips; /* ticks that found the FIFO lock taken and went on */
    u32 gated[4];   /* ticks the gate stopped, per enum con_relay_gate */
    bool started;
};

/* The relay writes the FIFO only when it is the one writer: no debug core serves the monitor on it (that core writes RSP packets under the same lock), the node is mapped, and the
 * port latched native (the mailbox flag, or the tick's own read of the debugusb record). The first reason that stops it wins. */
enum con_relay_gate { CRG_RUN, CRG_DBG_SERVING, CRG_NO_BASE, CRG_NOT_NATIVE };
enum con_relay_gate con_relay_gate(bool native, u64 dockch_base, bool dbg_serving);
/* the free room of the TX FIFO from the raw register */
u32 con_relay_tx_room(u32 raw);
/* the try-lock result of one tick: true when the tick may write, otherwise counts the skip */
bool con_relay_lock_admit(struct con_relay *r, bool got_lock);
void con_relay_note_gate(struct con_relay *r, enum con_relay_gate g);

/* min of the three: what is in the ring, what the FIFO takes, what one call may send */
u32 con_relay_take(u64 ring_avail, u32 tx_free, u32 budget);

void con_relay_note_overrun(struct con_relay *r, u64 lost);

/* write_off: the ring's total bytes ever written (lifeline_log_t.write_off), data_size its capacity. Returns the byte count to send from logical offset r->pos
 * (position p is data[p % data_size]); adjusts r->pos for a first call, an overrun and a ring that restarted. con_relay_done(r, n) then advances past what was sent. */
u32 con_relay_plan(struct con_relay *r, u64 write_off, u64 data_size, u32 tx_free, u32 budget);
void con_relay_done(struct con_relay *r, u32 n);

#endif
