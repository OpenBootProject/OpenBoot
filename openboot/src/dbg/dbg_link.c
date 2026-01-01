/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The state OBLink shares with the removed KIS engine: two byte-ring channels (channel 0 carries the console, channel 1 the monitor's buffers) and the sideload window.
 * The KIS frame engine itself (explore, PAR/PAW/PCR/PCW dispatch, TADFU PAW parser, push) was removed 2026-12-03.
 */

#include <string.h>

#include "dbg/dbg_hw.h"
#include "dbg/dbg_link.h"
#include "dbg/dbg_util.h"

void dbg_link_init(struct dbg_link *k, const struct dbg_link_bufs *b)
{
    memset(k, 0, sizeof *k);
    k->b = *b;
    k->nchan = DBG_MAX_CHAN;
    for (u32 c = 0; c < k->nchan; c++)
        dbg_chan_init(&k->chan[c], c, 0, 0, 0, b->chan_rx[c], DBG_CHAN_RING_SIZE, b->chan_tx[c], DBG_CHAN_RING_SIZE);
    dbg_trace("kis: init, %u channel ring(s)", k->nchan);
}
