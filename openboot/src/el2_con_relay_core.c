/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "el2_con_relay_core.h"

u32 con_relay_take(u64 ring_avail, u32 tx_free, u32 budget)
{
    u64 n = ring_avail < tx_free ? ring_avail : tx_free;

    return (u32)(n < budget ? n : budget);
}

enum con_relay_gate con_relay_gate(bool native, u64 dockch_base, bool dbg_serving)
{
    if (dbg_serving)
        return CRG_DBG_SERVING;
    if (!dockch_base)
        return CRG_NO_BASE;
    if (!native)
        return CRG_NOT_NATIVE;
    return CRG_RUN;
}

u32 con_relay_tx_room(u32 raw)
{
    return raw & CON_RELAY_TX_FREE_MASK;
}

bool con_relay_lock_admit(struct con_relay *r, bool got_lock)
{
    if (!got_lock)
        r->lock_skips++;
    return got_lock;
}

void con_relay_note_gate(struct con_relay *r, enum con_relay_gate g)
{
    if (g != CRG_RUN)
        r->gated[g]++;
}

void con_relay_note_overrun(struct con_relay *r, u64 lost)
{
    r->lost += lost;
    r->overruns++;
}

u32 con_relay_plan(struct con_relay *r, u64 write_off, u64 data_size, u32 tx_free, u32 budget)
{
    if (!r->started) {
        r->started = true;
        r->pos = write_off > CON_RELAY_BACKLOG ? write_off - CON_RELAY_BACKLOG : 0;
    }
    if (write_off < r->pos) { /* the ring was cleared: a new generation */
        r->pos = write_off;
        return 0;
    }
    if (write_off - r->pos > data_size) { /* the writers lapped the reader: what is left is the newest data_size bytes */
        con_relay_note_overrun(r, write_off - r->pos - data_size);
        r->pos = write_off - data_size;
    }
    return con_relay_take(write_off - r->pos, tx_free, budget);
}

void con_relay_done(struct con_relay *r, u32 n)
{
    r->pos += n;
    r->sent += n;
}
