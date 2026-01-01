/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The console on KIS channel 0 (stage B, PCB-7): the lifeline ring streams to the host, and whatever
 * the host types on the channel is dropped and counted.
 */

#ifndef DBG_CONSOLE_H
#define DBG_CONSOLE_H

#include "dbg/dbg_chan.h"
#include "lifeline.h"
#include "types.h"

/* `kis sink`: the host input of channel 0 is counted instead of dropped, until `want` bytes arrived. The
 * bytes are not interpreted: only their count, their CRC-32 (zlib) and the first and last arrival time
 * (dbg_now ticks of the tick that took them) are kept, so a host-side sender can tell what got through
 * and how fast. `kis sink` raises channel 0's write space for the blast; after `want` bytes the sink is done, the
 * write space is back at DBG_CHAN_WSPACE_DEFAULT, the console says `[dbg] sink done ch=0 got= crc= ms=` on
 * channel 0 and drops again. */
enum { DBG_CONSOLE_SINK_IDLE, DBG_CONSOLE_SINK_ARMED, DBG_CONSOLE_SINK_DONE };
/* With a pattern the sink also checks the bytes: `count` is little-endian u32 words, word n = n (the host blast tool, no longer in the tree). It keeps the number of bad words, the first one (byte offset, wanted, got) and, from that word on,
 * DBG_CONSOLE_SINK_CTX bytes; the 16 bytes before it matched, so they are the wanted words. */
enum { DBG_CONSOLE_SINK_PATTERN_NONE, DBG_CONSOLE_SINK_PATTERN_COUNT };
#define DBG_CONSOLE_SINK_CTX 32

struct dbg_console_sink {
    u32 state; /* KIS_SINK_* */
    u32 want, got, crc;
    u64 first, last;
    u32 drop0; /* ch0's host_in_dropped when armed: what it counted since is host data the ring lost */
    u32 pattern, word; /* DBG_CONSOLE_SINK_PATTERN_*; the word being assembled, little-endian */
    u32 bad_words, first_bad, first_want, first_got;
    u8 ctx[DBG_CONSOLE_SINK_CTX];
    u32 ctx_n;
};

/* Starts a sink for want >= 1 bytes (0 stops it); the old count is gone. drop0 = ch0's host_in_dropped now. */
static inline void dbg_console_sink_arm(struct dbg_console_sink *s, u32 want, u32 drop0, u32 pattern)
{
    *s = (struct dbg_console_sink){.state = want ? DBG_CONSOLE_SINK_ARMED : DBG_CONSOLE_SINK_IDLE, .want = want, .drop0 = drop0,
                               .pattern = pattern};
}

struct dbg_console {
    const volatile lifeline_log_t *ring; /* NULL: no lifeline, nothing to stream */
    u64 cursor;                          /* how far the ring has been sent, like a write_off */
    bool mid_line;                       /* the last byte sent did not end a line */
    u32 host_in_dropped;
    struct dbg_console_sink sink;
};

void dbg_console_init(struct dbg_console *c, const volatile lifeline_log_t *ring);
/* Move new lifeline bytes into ch0's tx ring (device->host) and drain any host input on ch0's rx
 * ring (discarded, counted; or counted and CRC'd by an armed sink) [PCB-7]. Call every poll. A ring the writer lapped resyncs like
 * dbg_ring_read, after a "[dbg] lost N bytes" line; a ring that was reset, after "[dbg] log reset".
 * At most one short run of bytes per call, and none while the tx ring is full: the cursor waits. */
void dbg_console_tick(struct dbg_console *c, struct dbg_chan *ch0);
/* The ring has no byte past what has been moved to ch0's tx ring (true with no ring): the console owes the host nothing. */
/* A replay that starts near the end: drops what ch0 holds and puts the cursor at the first whole line of the last `max` ring bytes (0 when the ring is shorter). Returns the byte offset the stream starts at,
 * so the caller can say how much was skipped (write_off - that). */
u64 dbg_console_reset_tail(struct dbg_console *c, struct dbg_chan *ch0, u32 max);
bool dbg_console_caught_up(const struct dbg_console *c);
/* One line of the debug core's own on channel 0 (text, without the newline; dbg_console_notice adds it), after what the console has sent: on a line of
 * its own like the resync marker (a newline first when the last byte sent did not end a line). It goes out whole or not at all: true when it did. */
bool dbg_console_notice(struct dbg_console *c, struct dbg_chan *ch0, const char *text);
/* A new host session: the unsent output goes and the log restarts from its oldest byte. The channel
 * layer keeps ring contents across a bus reset, so a cursor reset alone would send the log twice. */
void dbg_console_reset(struct dbg_console *c, struct dbg_chan *ch0);

#endif
