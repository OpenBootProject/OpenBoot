/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Dock channels (stage B): one pair of byte rings per channel, the portal 0x11 / 0x13 register
 * dispatch that fills and drains them for the host [KIS K46], and the byte-pipe API the services
 * use. Rings are single-producer, single-consumer; the debug core is one thread, so no locks.
 */

#ifndef DBG_CHAN_H
#define DBG_CHAN_H

#include "dbg/dbg_region.h"
#include "types.h"

/* The host->device write space a channel advertises in WSTAT (dataBase+0x14). The host splits a chunk of n bytes into
 * a word PAW and a 1-3 byte tail PAW that it drops [KIS K47], so 4 is the one value that loses no byte whatever the
 * host writes: the default, and the only one the monitor channel may have (its RSP packets are any length). A larger
 * space is loss-free only for a host that writes multiples of 4 bytes (the old kis_blast.py did). The most is 4092, the
 * largest multiple of 4 the 12-bit count holds. */
#define DBG_CHAN_WSPACE_DEFAULT 4
#define DBG_CHAN_WSPACE_MAX     4092

static inline bool kis_wspace_ok(u64 n)
{
    return n >= 1 && n <= DBG_CHAN_WSPACE_MAX;
}

/* The sizes of the first DBG_CHAN_WLOG host writes the channel took (`kis sink` clears the log when it arms): one PAW with
 * data is one entry, the data bytes it carried, a 1-3 byte tail PAW marked DBG_CHAN_WLOG_TAIL. It shows how the host cut its
 * writes, as the device saw them. */
#define DBG_CHAN_WLOG      8
#define DBG_CHAN_WLOG_TAIL 0x8000

/* head = write, tail = read, both free-running; cap is a power of 2 */
struct dbg_chan_ring {
    u8 *buf;
    u32 cap, head, tail;
};

struct dbg_chan {
    u8 channel_id, active, push_on;
    u8 sync_armed; /* agent0 was written: the next +0x1c read is the open/close sync, not data */
    u64 config_base, data_base, agent0_base; /* page addresses the host reads from the component info */
    struct dbg_chan_ring rx;                  /* host->device: dbg_chan_read drains it */
    struct dbg_chan_ring tx;                  /* device->host: dbg_chan_write fills it */
    u32 host_in_dropped;                     /* host bytes dropped on a full rx ring */
    u32 host_out_lost;                       /* tx bytes popped for a reply that was then dropped */
    u32 wspace;                              /* WSTAT's cap: DBG_CHAN_WSPACE_DEFAULT unless `kis sink` raised it */
    u16 wlog[DBG_CHAN_WLOG];                      /* the first DBG_CHAN_WLOG host writes since the log was cleared */
    u32 wlog_n;                              /* all host writes with data since then */
    u64 push_off_at;                         /* kis_poll's clock when it first saw push off since the host switched it off, 0: push is on, or not seen yet */
    u8 off_by_host;                          /* the host switched push off (it was on): until it switches it on again or kis_poll does (KIS_PUSH_REARM) */
    u8 read_since_off;                       /* the host has read RSTAT/RDATA of this channel since it switched push off: it polls, so off is meant */
    u32 push_rearms;                         /* push switched on again by kis_poll (KIS_PUSH_REARM): the host's "on" write never came */
};

/* KIS_PUSH_REARM (build flag, default 1; -DKIS_PUSH_REARM=0 turns it off): the host switches a channel's push off above its tty's high-water mark and on again
 * below the low-water mark, a few ms apart (hw 2026-11-13: after such a pair the device never answered again and the "on" write failed). A push switched off and
 * not read for DBG_CHAN_PUSH_OFF_MS by a host that is not polling that channel (no RSTAT/RDATA since) with bytes waiting is advisory only: the push is on again. */
#ifndef KIS_PUSH_REARM
#define KIS_PUSH_REARM 1
#endif
#define DBG_CHAN_PUSH_OFF_MS 3000
static inline bool kis_push_rearm_due(bool push_on, bool active, u32 avail, bool read_since_off, u64 off_ms)
{
    return !push_on && active && avail && !read_since_off && off_ms >= DBG_CHAN_PUSH_OFF_MS;
}

void dbg_chan_init(struct dbg_chan *c, u8 id, u64 cfg, u64 data, u64 agent0, u8 *rxbuf, u32 rxcap,
                   u8 *txbuf, u32 txcap);
/* Bytes the host sent, oldest first: up to n, the count taken. */
u32 dbg_chan_read(struct dbg_chan *c, void *p, u32 n);
/* Bytes for the host: as many as fit, the count taken. */
u32 dbg_chan_write(struct dbg_chan *c, const void *p, u32 n);
/* host->device bytes waiting */
u32 dbg_chan_rx_avail(const struct dbg_chan *c);
/* device->host room */
u32 dbg_chan_tx_space(const struct dbg_chan *c);
/* device->host bytes waiting */
u32 dbg_chan_tx_avail(const struct dbg_chan *c);
/* Copies up to n of the oldest device->host bytes to dst without taking them: the count copied. */
u32 dbg_chan_tx_peek(const struct dbg_chan *c, void *dst, u32 n);
/* Takes the n oldest device->host bytes (at most what is there), once they are sent. */
void dbg_chan_tx_drop(struct dbg_chan *c, u32 n);
#endif
