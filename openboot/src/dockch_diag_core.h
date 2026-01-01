/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The `dockch:` line of the monitor transport on the dockchannel FIFO (MON_DOCKCHANNEL=1), on the console (which is that FIFO) and the screen's Logs page, so a run
 * shows whether the host's bytes reach the FIFO at all: the two RX registers as the main core reads them (a read does not pop), what the debug core has taken from RX and written
 * to TX, and the last eight RX bytes. The pure half: the numbers in, the text out (dockchannel_uart.c reads the registers).
 */
#ifndef DOCKCH_DIAG_CORE_H
#define DOCKCH_DIAG_CORE_H

#include "types.h"
#include <stdbool.h>

struct dockch_diag {
    u32 reg4018, reg402c, tx_free; /* raw register reads */
    u32 passes, rx, tx, busy, lost; /* the debug core's counters */
    u64 last;
    u32 lock;
};

/* The count the debug core takes bytes by: +0x402c & 0xffff, else +0x4018 & 0x7f. */
u32 dockch_diag_avail(const struct dockch_diag *d);
/* `dockch: rx avail=<n> (0x4018=0x.. 0x402c=0x..) bytes=<rx> tx=<tx> free=0x.. passes=<n> busy=<n> lost=<n> lock=<n> last=<16 hex>`; the length. */
int dockch_diag_format(char *buf, size_t n, const struct dockch_diag *d);
/* Whether the once-a-second line is worth printing: always when `verbose` (log verbose dockch), else only when the transport loses (`lost` changed), is busy (`busy` changed) or is stuck
 * (bytes waiting in the FIFO in both looks and the debug core took none: `rx` unchanged). Passes and rx/tx progress on an empty FIFO are the idle case and stay quiet. */
bool dockch_diag_due(const struct dockch_diag *prev, const struct dockch_diag *cur, bool verbose);


/* `dockch: rsp got <len> bytes, checksum ok|bad, cmd=<text>`: the stub finished a packet. cmd is the body's first 31 bytes; a qRcmd body is shown as the command it carries
 * (its hex decoded as far as the bytes go), anything else raw, unprintable bytes as '.'. */
int dockch_diag_format_pkt(char *buf, size_t n, u32 len, bool ok, const char *body31);
/* `dockch: rxtrace #<from>..#<to-1>: raw/cnt ...`: entries from..to-1 (at most 16) of a ring of `ring` entries, each the raw word read from +0x401c and the count register read
 * just before it, in hex. */
int dockch_diag_format_trace(char *buf, size_t n, const u32 *raw, const u16 *cnt, u32 ring, u32 from, u32 to);

/* The console's byte write to the TX FIFO, bounded. In native mode only the host's reads drain the FIFO, so a reader that stopped must not hold console_lock (and every core
 * behind it) forever: a byte that found no free slot for `budget` ticks is dropped and counted, and the writer is then "stuck": further bytes are dropped at once while the
 * FIFO stays full (one look at the free count, no wait) and written again as soon as a slot is free. A FIFO that drains costs one read per byte, as before. */
struct dockch_tx {
    u32 drops;
    bool stuck;
};
/* true: write the byte now. false: it is dropped (drops incremented). */
bool dockch_tx_admit(struct dockch_tx *t, u32 (*tx_free)(void), u64 (*ticks)(void), u64 budget);

#endif
