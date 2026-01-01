// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "fake_ans.h"

static bool f_submit(void *ctx, u32 hwtag, const struct nvme_sqe *sqe, u32 bytes, bool to_device)
{
    struct fake_ans *f = ctx;
    f->hw_calls++;
    if (f->refuse_next) {
        f->refuse_next--;
        return false;
    }
    if (f->n_submit < 16)
        f->sub[f->n_submit] = *sqe;
    f->n_submit++;
    f->last_tag = hwtag;
    f->last_bytes = bytes;
    f->last_dev = to_device;
    f->last_sqe = *sqe;
    return true;
}

static bool f_reap(void *ctx, struct nvme_cqe *cqe)
{
    struct fake_ans *f = ctx;
    f->hw_calls++;
    if (!f->cq_n)
        return false;
    *cqe = f->cq[f->cq_head];
    f->cq_head = (f->cq_head + 1) % 64;
    f->cq_n--;
    return true;
}

bool fake_ans_complete(struct fake_ans *f, u32 cid, u32 dw0, u32 sf)
{
    struct nvme_cqe *c;
    if (f->cq_n == 64)
        return false;
    c = &f->cq[(f->cq_head + f->cq_n++) % 64];
    memset(c, 0, sizeof(*c));
    c->dw0 = dw0;
    c->cid = (u16)cid;
    c->status = (u16)((sf << 1) | 1); /* the hardware's own phase bit: the mediator never copies it */
    return true;
}

static bool in_ram(const struct fake_ans *f, u64 pa, u32 len)
{
    return pa >= f->ram_base && pa - f->ram_base <= f->ram_size && len <= f->ram_size - (pa - f->ram_base);
}

static bool f_read(void *ctx, u64 pa, void *buf, u32 len)
{
    struct fake_ans *f = ctx;
    f->gread++;
    if (!in_ram(f, pa, len))
        return false;
    memcpy(buf, f->ram + (pa - f->ram_base), len);
    if (f->after_read)
        f->after_read(f, pa, len);
    return true;
}

static bool f_write(void *ctx, u64 pa, const void *buf, u32 len)
{
    struct fake_ans *f = ctx;
    f->gwrite++;
    if (!in_ram(f, pa, len))
        return false;
    memcpy(f->ram + (pa - f->ram_base), buf, len);
    return true;
}

static void f_spi(void *ctx, bool level)
{
    struct fake_ans *f = ctx;
    f->spi_calls++;
    f->spi_level = level;
}

void fake_ans_init(struct fake_ans *f, u8 *ram, u64 ram_base, u64 ram_size)
{
    memset(f, 0, sizeof(*f));
    f->ram = ram;
    f->ram_base = ram_base;
    f->ram_size = ram_size;
}

void fake_ans_ops(struct fake_ans *f, struct nvme_med_hw *hw, struct nvme_med_guest *g)
{
    hw->ctx = f;
    hw->submit = f_submit;
    hw->reap = f_reap;
    g->ctx = f;
    g->read = f_read;
    g->write = f_write;
    g->spi = f_spi;
}

static void nv_w32(void *ctx, u32 off, u32 v)
{
    struct fake_nvmmu *n = ctx;

    if (n->n < 8) {
        n->log[n->n].op = 'W';
        n->log[n->n].v = v;
    }
    n->n++;
    if (off == 0x28118)
        n->last_tag = v;
    else
        n->other++;
}

static u32 nv_r32(void *ctx, u32 off)
{
    struct fake_nvmmu *n = ctx;

    if (n->n < 8) {
        n->log[n->n].op = 'R';
        n->log[n->n].v = off;
    }
    n->n++;
    if (off == 0x28120)
        return n->last_tag >= 64;
    n->other++;
    return 0;
}

void fake_nvmmu_io(struct fake_nvmmu *n, struct nvme_reg_io *io)
{
    memset(n, 0, sizeof(*n));
    io->ctx = n;
    io->w32 = nv_w32;
    io->r32 = nv_r32;
}
