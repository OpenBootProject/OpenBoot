/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* SMC engine transport over the raw ASC mailbox (see smc_xport_mbox.h).
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a
 * native Windows driver. */

#include "smc_xport_mbox.h"

bool smc_mbox_post(struct smc_mbox_xport *t, u8 ep, u64 msg)
{
    if (ep != SMC_MBOX_EP_MGMT && ep != SMC_MBOX_EP_SMC) {
        t->refused++;
        return false;
    }
    if (t->io->rd32(t->io->ctx, SMC_MBOX_A2I_CTRL) & SMC_MBOX_CTRL_FULL) {
        t->full++;
        return false;
    }
    t->io->wmb(t->io->ctx);
    t->io->wr64(t->io->ctx, SMC_MBOX_A2I_SEND0, msg);
    t->io->wr64(t->io->ctx, SMC_MBOX_A2I_SEND1, ep);
    return true;
}

int smc_mbox_pop(struct smc_mbox_xport *t, u8 *ep, u64 *msg)
{
    u32 c = t->io->rd32(t->io->ctx, SMC_MBOX_I2A_CTRL);
    if ((c & SMC_MBOX_CTRL_FULL) && (c & SMC_MBOX_CTRL_EMPTY)) {
        t->dead++;
        return -1;
    }
    if (c & SMC_MBOX_CTRL_EMPTY)
        return 0;
    u64 m = t->io->rd64(t->io->ctx, SMC_MBOX_I2A_RECV0);
    u64 e = t->io->rd64(t->io->ctx, SMC_MBOX_I2A_RECV1);
    t->io->rmb(t->io->ctx);
    *ep = (u8)(e & 0xff);
    *msg = m;
    return 1;
}

static bool xport_try_send(void *ctx, u64 msg)
{
    return smc_mbox_post(ctx, SMC_MBOX_EP_SMC, msg);
}

static int xport_try_recv(void *ctx, u64 *msg)
{
    struct smc_mbox_xport *t = ctx;
    for (u32 i = 0; i < SMC_MBOX_SKIP_MAX; i++) {
        u8 ep = 0;
        u64 m = 0;
        int r = smc_mbox_pop(t, &ep, &m);
        if (r < 0)
            return -1;
        if (r == 0)
            return 0;
        if (ep == SMC_MBOX_EP_SMC) {
            *msg = m;
            return 1;
        }
        t->other_ep++;
    }
    return 0;
}

static u64 xport_now_us(void *ctx)
{
    struct smc_mbox_xport *t = ctx;
    return t->io->now_us(t->io->ctx);
}

const struct smc_xport *smc_mbox_xport_init(struct smc_mbox_xport *t, const struct smc_mbox_io *io)
{
    if (!t || !io || !io->rd32 || !io->rd64 || !io->wr64 || !io->wmb || !io->rmb || !io->now_us)
        return NULL;
    t->io = io;
    t->other_ep = 0;
    t->full = 0;
    t->refused = 0;
    t->dead = 0;
    t->x.try_send = xport_try_send;
    t->x.try_recv = xport_try_recv;
    t->x.now_us = xport_now_us;
    t->x.ctx = t;
    return &t->x;
}
