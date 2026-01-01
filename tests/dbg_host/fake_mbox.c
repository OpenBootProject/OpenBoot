// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Fake SMC ASC mailbox (tests only); see fake_mbox.h. */
#include <string.h>
#include "fake_mbox.h"

static void rec(struct fake_mbox *f, int kind, u32 off)
{
    if (f->ncalls < FAKE_MBOX_CALL_MAX) {
        f->calls[f->ncalls].kind = kind;
        f->calls[f->ncalls].off = off;
    }
    f->ncalls++;
}

static bool head_due(const struct fake_mbox *f)
{
    return f->qhead != f->qtail && f->q[f->qhead].due_us <= f->now;
}

static u32 fm_rd32(void *ctx, u32 off)
{
    struct fake_mbox *f = ctx;
    rec(f, FM_RD32, off);
    f->n_rd32++;
    if (off == SMC_MBOX_A2I_CTRL)
        return f->dead ? 0xffffffffu : (f->full ? SMC_MBOX_CTRL_FULL : 0);
    if (off == SMC_MBOX_I2A_CTRL) {
        if (f->dead)
            return 0xffffffffu;
        return head_due(f) ? 0 : SMC_MBOX_CTRL_EMPTY;
    }
    f->bad_off++;
    return 0;
}

static u64 fm_rd64(void *ctx, u32 off)
{
    struct fake_mbox *f = ctx;
    rec(f, FM_RD64, off);
    f->n_rd64++;
    if (off == SMC_MBOX_I2A_RECV0)
        return head_due(f) ? f->q[f->qhead].msg : 0;
    if (off == SMC_MBOX_I2A_RECV1) {
        if (!head_due(f))
            return 0;
        return f->q[f->qhead++].recv1; /* the RECV1 load pops the entry */
    }
    f->bad_off++;
    return 0;
}

static void fm_wr64(void *ctx, u32 off, u64 v)
{
    struct fake_mbox *f = ctx;
    rec(f, FM_WR64, off);
    f->n_wr64++;
    if (off == SMC_MBOX_A2I_SEND0) {
        if (f->have_send0)
            f->proto_err++;
        f->have_send0 = true;
        f->send0 = v;
    } else if (off == SMC_MBOX_A2I_SEND1) {
        if (!f->have_send0) {
            f->proto_err++;
            return;
        }
        if (f->nlog < FAKE_MBOX_LOG_MAX) {
            f->log[f->nlog].ep = (u8)(v & 0xff);
            f->log[f->nlog].msg = f->send0;
        }
        f->nlog++;
        f->have_send0 = false;
    } else {
        f->bad_off++;
    }
}

static void fm_wmb(void *ctx)
{
    struct fake_mbox *f = ctx;
    rec(f, FM_WMB, 0);
    f->n_wmb++;
}

static void fm_rmb(void *ctx)
{
    struct fake_mbox *f = ctx;
    rec(f, FM_RMB, 0);
    f->n_rmb++;
}

static u64 fm_now(void *ctx)
{
    struct fake_mbox *f = ctx;
    rec(f, FM_NOW, 0);
    f->n_now++;
    f->now += f->step;
    return f->now;
}

void fake_mbox_init(struct fake_mbox *f, u64 step_us)
{
    memset(f, 0, sizeof(*f));
    f->step = step_us;
}

void fake_mbox_push(struct fake_mbox *f, u64 recv1, u64 msg, u64 due_us)
{
    if (f->qtail >= FAKE_MBOX_QUEUE_MAX)
        return;
    f->q[f->qtail].recv1 = recv1;
    f->q[f->qtail].msg = msg;
    f->q[f->qtail].due_us = due_us;
    f->qtail++;
}

int fake_mbox_find(const struct fake_mbox *f, int kind, u32 off, u32 from)
{
    u32 n = f->ncalls < FAKE_MBOX_CALL_MAX ? f->ncalls : FAKE_MBOX_CALL_MAX;
    for (u32 i = from; i < n; i++)
        if (f->calls[i].kind == kind && f->calls[i].off == off)
            return (int)i;
    return -1;
}

const struct smc_mbox_io *fake_mbox_io(struct fake_mbox *f)
{
    f->io.rd32 = fm_rd32;
    f->io.rd64 = fm_rd64;
    f->io.wr64 = fm_wr64;
    f->io.wmb = fm_wmb;
    f->io.rmb = fm_rmb;
    f->io.now_us = fm_now;
    f->io.ctx = f;
    return &f->io;
}
