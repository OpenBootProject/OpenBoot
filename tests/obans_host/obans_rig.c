// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "obans_rig.h"

struct rig R;
u8 rig_ram[RAM_SIZE];
static u8 idns[4096];
static u8 shadow[VANS_HW_TAGS * 4096];

u8 *rig_va(u64 pa)
{
    return rig_ram + (pa - RAM_BASE);
}

u8 rig_disk_byte(u64 off)
{
    return (u8)(((off * 2654435761u) >> 13) ^ off);
}

void rig_disk_check(const u8 *buf, u64 lba, u32 bytes, u32 *bad)
{
    for (u32 i = 0; i < bytes; i++)
        if (buf[i] != rig_disk_byte(lba * R.lba_bytes + i))
            (*bad)++;
}

/* the hardware's DMA of a READ: the pages named by PRP1, then PRP2 (one more page) or the list in the mediator's shadow page */
static void dma_read(struct rig *r, const struct nvme_sqe *s)
{
    u64 slba = ((u64)s->cdw11 << 32) | s->cdw10, off = 0, pa = s->prp1;
    u32 bytes = ((s->cdw12 & 0xFFFF) + 1) * r->lba_bytes, page = 0;
    const u8 *list = NULL;
    while (off < bytes) {
        u32 n = 4096 - (u32)(pa & 4095);
        if (n > bytes - off)
            n = (u32)(bytes - off);
        CHECK(pa >= RAM_BASE && pa + n <= RAM_BASE + RAM_SIZE);
        if (pa < RAM_BASE || pa + n > RAM_BASE + RAM_SIZE)
            return;
        for (u32 i = 0; i < n; i++)
            rig_va(pa)[i] = rig_disk_byte(slba * r->lba_bytes + off + i);
        off += n;
        page++;
        if (off >= bytes)
            break;
        if (page == 1) {
            if (bytes - off <= 4096) {
                pa = s->prp2;
            } else {
                list = shadow + (s->prp2 - RESV_BASE);
                memcpy(&pa, list, 8);
            }
        } else {
            memcpy(&pa, list + 8 * (page - 1), 8);
        }
    }
}

void rig_complete(struct rig *r, u32 hwtag, u32 sf)
{
    for (u32 i = 0; i < 64; i++) {
        if (r->pend[i].used && r->pend[i].hwtag == hwtag) {
            if ((r->pend[i].sqe.cdw0 & 0xFF) == 0x02 && sf == 0)
                dma_read(r, &r->pend[i].sqe);
            r->pend[i].used = false;
            CHECK(fake_ans_complete(&r->f, hwtag, 0, sf));
            return;
        }
    }
    CHECK(0); /* no such held command */
}

u32 rig_held(struct rig *r)
{
    u32 n = 0;
    for (u32 i = 0; i < 64; i++)
        n += r->pend[i].used;
    return n;
}

static bool sim_submit(void *ctx, u32 hwtag, const struct nvme_sqe *sqe, u32 bytes, bool to_device)
{
    struct rig *r = ctx;
    if (!r->fake_hw.submit(r->fake_hw.ctx, hwtag, sqe, bytes, to_device))
        return false;
    for (u32 i = 0; i < 64; i++) {
        if (!r->pend[i].used) {
            r->pend[i].used = true;
            r->pend[i].hwtag = hwtag;
            r->pend[i].sqe = *sqe;
            if (!r->hold)
                rig_complete(r, hwtag, 0);
            return true;
        }
    }
    CHECK(0);
    return false;
}

static bool sim_reap(void *ctx, struct nvme_cqe *cqe)
{
    struct rig *r = ctx;
    return r->fake_hw.reap(r->fake_hw.ctx, cqe);
}

static void trap(struct rig *r)
{
    nvme_med_poll(&r->m, ++r->clock);
}

static u32 os_rd32(void *ctx, u32 off)
{
    struct rig *r = ctx;
    u32 v;
    trap(r);
    v = (u32)nvme_med_mmio_read(&r->m, off, 4);
    return r->no_rdy && off == VANS_CSTS ? v & ~1u : v;
}

static void os_wr32(void *ctx, u32 off, u32 v)
{
    struct rig *r = ctx;
    r->n_cqdb += off == VANS_DB_IOCQ;
    if (r->on_wr)
        r->on_wr(r, off);
    trap(r);
    nvme_med_mmio_write(&r->m, off, 4, v);
}

static u64 os_rd64(void *ctx, u32 off)
{
    struct rig *r = ctx;
    trap(r);
    return nvme_med_mmio_read(&r->m, off, 8);
}

static void os_wr64(void *ctx, u32 off, u64 v)
{
    struct rig *r = ctx;
    trap(r);
    nvme_med_mmio_write(&r->m, off, 8, v);
}

static void os_stall(void *ctx, u32 us)
{
    ((struct rig *)ctx)->stall_total += us;
}

void rig_init(struct rig *r, u32 lba_bytes)
{
    struct obans_buf *b[] = {&r->mem.asq, &r->mem.acq, &r->mem.iosq, &r->mem.iocq, &r->mem.ident};
    u64 pa = RAM_BASE;
    memset(r, 0, sizeof(*r));
    memset(rig_ram, 0, sizeof(rig_ram));
    memset(shadow, 0, sizeof(shadow));
    memset(idns, 0, sizeof(idns));
    r->lba_bytes = lba_bytes;
    r->nsze = NSZE_4K * 4096 / lba_bytes;
    for (int i = 0; i < 8; i++)
        idns[i] = (u8)(r->nsze >> (8 * i));
    for (int i = 0; i < 16; i++)
        idns[104 + i] = (u8)(0xA0 + i); /* NGUID */
    for (int i = 0; i < 8; i++)
        idns[120 + i] = (u8)(0xB0 + i); /* EUI-64 */
    fake_ans_init(&r->f, rig_ram, RAM_BASE, RAM_SIZE);
    fake_ans_ops(&r->f, &r->fake_hw, &r->g);
    r->hw.ctx = r;
    r->hw.submit = sim_submit;
    r->hw.reap = sim_reap;
    r->ram_r.base = RAM_BASE, r->ram_r.size = RAM_SIZE;
    r->resv_r.base = RESV_BASE, r->resv_r.size = 0x100000;
    r->cfg.ram = &r->ram_r, r->cfg.n_ram = 1;
    r->cfg.resv = &r->resv_r, r->cfg.n_resv = 1;
    r->cfg.lba_bytes = lba_bytes;
    r->cfg.nsze = r->nsze;
    r->cfg.idns = idns;
    r->cfg.shadow = shadow;
    r->cfg.shadow_pa = RESV_BASE;
    nvme_med_init(&r->m, &r->cfg, &r->hw, &r->g);
    for (u32 i = 0; i < 5; i++) { /* queues: one page each (the guest queues need at most 28 entries) */
        b[i]->va = rig_va(pa), b[i]->pa = pa, b[i]->len = 4096;
        pa += 4096;
    }
    pa = RAM_BASE + 0x10000;
    for (u32 i = 0; i < 32; i++) {
        r->mem.prp[i].va = rig_va(pa), r->mem.prp[i].pa = pa, r->mem.prp[i].len = 4096;
        pa += 4096;
    }
    r->mem.bounce.va = rig_va(RAM_BASE + 0x40000), r->mem.bounce.pa = RAM_BASE + 0x40000, r->mem.bounce.len = 0x100000;
    r->os.ctx = r;
    r->os.rd32 = os_rd32, r->os.wr32 = os_wr32, r->os.rd64 = os_rd64, r->os.wr64 = os_wr64, r->os.stall_us = os_stall;
}

int rig_start(struct rig *r)
{
    return obans_start(&r->a, &r->os, &r->mem);
}

enum obans_rc rig_scsi(struct rig *r, const u8 *cdb, u32 cdb_len, const struct obans_sg *sg, u32 n_sg, u8 *buf_va, u32 bytes, bool data_in, u32 *tag, u8 *st,
                       u8 sense[18])
{
    struct obans_req q;
    memset(&q, 0, sizeof(q));
    memset(sense, 0, 18);
    q.cdb = cdb, q.cdb_len = cdb_len, q.sg = sg, q.n_sg = n_sg, q.bytes = bytes, q.data_in = data_in;
    q.sense = sense, q.sense_cap = 18, q.buf_va = buf_va;
    return obans_scsi(&r->a, &q, tag, st);
}

u32 rig_poll(struct rig *r, u64 *done)
{
    return obans_poll(&r->a, done);
}

void cdb_rw10(u8 *c, u8 op, u32 lba, u32 blocks)
{
    memset(c, 0, 10);
    c[0] = op;
    c[2] = (u8)(lba >> 24), c[3] = (u8)(lba >> 16), c[4] = (u8)(lba >> 8), c[5] = (u8)lba;
    c[7] = (u8)(blocks >> 8), c[8] = (u8)blocks;
}

void cdb_rw16(u8 *c, u8 op, u64 lba, u32 blocks)
{
    memset(c, 0, 16);
    c[0] = op;
    for (int i = 0; i < 8; i++)
        c[2 + i] = (u8)(lba >> (56 - 8 * i));
    c[10] = (u8)(blocks >> 24), c[11] = (u8)(blocks >> 16), c[12] = (u8)(blocks >> 8), c[13] = (u8)blocks;
}
