/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * OBLink on the debug core (OBLINK=1 builds, which need DBG_GADGET=1): the transport glue between the dwc3 CDC-ACM gadget (dbg_dwc3.c, descriptors
 * dbg_desc.c) and the pure engine (oblink_core.c). The console is the lifeline ring through the KIS console's ring walker, the monitor is the shared
 * dbg_mon, the push window is the verified sideload window. KIS itself is not served in such an image.
 */

#ifndef DBG_OBLINK_H
#define DBG_OBLINK_H

#include "dbg/dbg_dwc3.h"
#include "dbg/dbg_link.h"
#include "dbg/dbg_console.h"
#include "dbg/dbg_mbox.h"
#include "dbg/dbg_mon.h"
#include "dbg/oblink_core.h"

struct dbg_oblink {
    struct oblink ol;
    struct dbg_mon *mon;
    struct dbg_link *link;
    struct dbg_console *con;
    struct dbg_dwc3 *usb;
    volatile struct dbg_mbox *mb;
    u8 token; /* its address is the monitor's owner mark */
    u32 rx_bytes, tx_bytes, tx_busy, txq_max; /* txq_max: the transmit queue's high water, bytes */
    bool up;
    bool hold_pend; /* the hold's record (mailbox hold_line) still to be queued as console text after a replay request */
    u32 hold_off;
    bool hlog_pend; /* the hold's cfg/diag lines (mailbox hold_log) still to be queued */
    u32 hlog_off;
};

/* rx, txq: OBL_FRAME_MAX and a power of 2 >= 0x10000 bytes; mon_buf: the monitor's text */
void dbg_oblink_init(struct dbg_oblink *g, struct dbg_mon *mon, struct dbg_link *kis, struct dbg_console *con, struct dbg_dwc3 *usb, volatile struct dbg_mbox *mb,
                     const char *build, u8 *rx, u8 *txq, u32 txcap, char *mon_buf, u32 mon_max);
void dbg_oblink_rx(void *ctx, const u8 *data, u32 len, bool short_pkt); /* dwc3_rx_fn */
void dbg_oblink_session(void *ctx, bool configured);                    /* dwc3 config hook */
void dbg_oblink_pass(struct dbg_oblink *g, u64 now);                    /* every poll pass, session or not */

#endif
