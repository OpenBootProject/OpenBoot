/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * KIS frame codec (stage A): a 12-byte little-endian header, then the payload [KIS envelope].
 * Every field goes through kis_get32/kis_put32, which work byte by byte. Below the codec: the
 * dispatcher state, one handler per request class, and the explore replies.
 */

#ifndef DBG_LINK_H
#define DBG_LINK_H

#include "dbg/dbg_dwc3.h" /* DWC3_IN_MAX_LEN and DWC3_EBUSY only */
#include "dbg/dbg_chan.h"
#include "dbg/dbg_sideload.h"
#include "types.h"

/* what the debug core's `kis tadfu` and usb_diag lines still print: zero in an OBLink image (the KIS frame engine that counted them is gone) */
struct dbg_link_stats {
    u32 deferred, drop_busy, send_err, bad_len, skipped;
};

struct dbg_link_bufs {
    u8 *chan_rx[DBG_MAX_CHAN], *chan_tx[DBG_MAX_CHAN];
};

struct dbg_link {
    struct dbg_link_bufs b;
    u32 nchan;
    struct dbg_chan chan[DBG_MAX_CHAN]; /* channel 0: the console's byte ring (OBLink drains it); channel 1: unused buffers */
    struct dbg_sideload tadfu;                 /* the sideload window and its verification (`sideload window`) */
    struct dbg_link_stats st;
    u32 defer_len, sq_n, sq_max, push_writes, push_mask;
};

void dbg_link_init(struct dbg_link *k, const struct dbg_link_bufs *b);

#endif
