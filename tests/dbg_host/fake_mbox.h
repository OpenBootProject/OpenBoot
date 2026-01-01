// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Scripted fake SMC ASC mailbox for the raw-mailbox transport host tests (tests only). It implements the register-io
 * table of smc_xport_mbox.h. A2I side: a log of (endpoint, message) pairs committed on the SEND1 store (SEND1 without a
 * pending SEND0, or a second SEND0 before SEND1, count as protocol errors). I2A side: a scripted queue of (raw RECV1
 * value, RECV0 message, due_us); the control word reads EMPTY until the head entry is due; a RECV1 load pops the head
 * entry (models the INFERRED hardware rule, design D 21.3). A `full` switch sets the A2I FULL bit; a `dead` switch makes
 * both control reads 0xffffffff. Every register-io call is appended to an ordered call log, and the clock advances by
 * `step` per now_us call. */
#ifndef FAKE_MBOX_H
#define FAKE_MBOX_H

#include "smc_xport_mbox.h"
#include "types.h"

#define FAKE_MBOX_LOG_MAX 64
#define FAKE_MBOX_QUEUE_MAX 64
#define FAKE_MBOX_CALL_MAX 256

enum fake_mbox_call_kind { FM_RD32 = 1, FM_RD64, FM_WR64, FM_WMB, FM_RMB, FM_NOW };

struct fake_mbox_call {
    int kind;
    u32 off; /* register offset; 0 for wmb, rmb and now */
};

struct fake_mbox_a2i {
    u8 ep;
    u64 msg;
};

struct fake_mbox_i2a {
    u64 recv1; /* raw value read from I2A_RECV1; the endpoint is its low byte */
    u64 msg;   /* value read from I2A_RECV0 */
    u64 due_us;
};

struct fake_mbox {
    bool full;
    bool dead;
    struct fake_mbox_a2i log[FAKE_MBOX_LOG_MAX];
    u32 nlog;
    u32 proto_err;
    bool have_send0;
    u64 send0;
    struct fake_mbox_i2a q[FAKE_MBOX_QUEUE_MAX];
    u32 qhead, qtail;
    struct fake_mbox_call calls[FAKE_MBOX_CALL_MAX];
    u32 ncalls;
    u32 n_rd32, n_rd64, n_wr64, n_wmb, n_rmb, n_now;
    u32 bad_off; /* accesses at an offset the transport must never touch */
    u64 now, step;
    struct smc_mbox_io io; /* what fake_mbox_io returns; one per fake */
};

void fake_mbox_init(struct fake_mbox *f, u64 step_us);
void fake_mbox_push(struct fake_mbox *f, u64 recv1, u64 msg, u64 due_us);
/* The index in f->calls of the first call of the given kind and offset at or after `from`, or -1. */
int fake_mbox_find(const struct fake_mbox *f, int kind, u32 off, u32 from);
const struct smc_mbox_io *fake_mbox_io(struct fake_mbox *f);

#endif
