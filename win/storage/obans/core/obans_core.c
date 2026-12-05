/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obans core: bring-up over the vANS registers (the sequence of OpenBootNvmeDxe: controller off, admin queue, controller on, Identify NS 1,
 * Create IO CQ, Create IO SQ; all of it answered by the mediator at EL2, nothing reaches the coprocessor), completion, reset.
 * Completion: the IO CQ is created with IEN, so the vANS level SPI rises while it holds entries and obans_isr (the glue's HwInterrupt) drains it. The bring-up itself is
 * polled with the line masked (INTMS), and unmasked (INTMC) once the IO CQ exists. The real ANS CQ is EL2's and polled whatever this driver asks for. */
#include "obans.h"

#define NVME_ADM_CREATE_SQ 0x01u
#define NVME_ADM_CREATE_CQ 0x05u
#define NVME_ADM_IDENTIFY 0x06u
#define NVME_IO_READ 0x02u
#if OBANS_WRITE_BUILD
#define NVME_IO_FLUSH 0x00u
#define NVME_IO_WRITE 0x01u
#endif
#define CC_EN 1u
#define CQ_PC_IEN 3u /* Create IO CQ cdw11: physically contiguous, interrupts enabled, vector 0 */
#define CC_ENABLE (CC_EN | (6u << 16) | (4u << 20)) /* IOSQES 64 bytes, IOCQES 16 bytes */
#define CSTS_RDY 1u
#define CSTS_CFS 2u
#define STEP_US 100u
#define SQE_BYTES 64u
#define CQE_BYTES 16u

#ifndef OBANS_NATIVE /* the helpers of the vANS transport below */
static void put32(u8 *p, u32 off, u32 v)
{
    for (int i = 0; i < 4; i++)
        p[off + i] = (u8)(v >> (8 * i));
}

static void put64(u8 *p, u32 off, u64 v)
{
    put32(p, off, (u32)v);
    put32(p, off + 4, (u32)(v >> 32));
}

static u16 ld16(const volatile u8 *p)
{
    return (u16)(p[0] | (p[1] << 8));
}

#endif

void obans_sense(u8 *sense, u32 cap, u8 key, u8 asc, u8 ascq)
{
    u8 s[18] = {0x70, 0, key, 0, 0, 0, 0, 10, 0, 0, 0, 0, asc, ascq, 0, 0, 0, 0};
    if (sense && cap)
        memcpy(sense, s, cap < sizeof(s) ? cap : sizeof(s));
}

#ifndef OBANS_NATIVE /* the vANS transport; obans_native.c is the other one */
/* ---- bring-up ---- */

static int wait_rdy(struct obans *a, u32 want)
{
    for (u32 waited = 0; waited <= a->to_us; waited += STEP_US) {
        u32 s = a->os.rd32(a->os.ctx, VANS_CSTS);
        if (want && (s & CSTS_CFS))
            return -4;
        if ((s & CSTS_RDY) == want)
            return 0;
        a->os.stall_us(a->os.ctx, STEP_US);
    }
    return -4;
}

/* one admin command on slot 0, polled; 0 or -5. The CQE is read first and CSTS after it: the CSTS read is an EL2 exit. */
static int admin_exec(struct obans *a, u32 opcode, u32 nsid, u64 prp1, u32 cdw10, u32 cdw11)
{
    u8 *sq = a->mem.asq.va;
    memset(sq, 0, SQE_BYTES);
    put32(sq, 0, opcode); /* CID 0 */
    put32(sq, 4, nsid);
    put64(sq, 24, prp1);
    put32(sq, 40, cdw10);
    put32(sq, 44, cdw11);
    OBANS_WMB();
    a->os.wr32(a->os.ctx, VANS_LINEAR_ASQ_DB, 0);
    for (u32 waited = 0; waited <= a->to_us; waited += STEP_US) {
        const volatile u8 *cq = a->mem.acq.va + (u64)CQE_BYTES * a->acq_head;
        if ((u32)(cq[14] & 1) == (a->acq_phase ? 1u : 0u)) {
            u16 cid, st;
            OBANS_RMB();
            cid = ld16(cq + 12);
            st = (u16)((ld16(cq + 14) >> 1) & 0x7FF);
            if (++a->acq_head == a->admin_depth) {
                a->acq_head = 0;
                a->acq_phase = !a->acq_phase;
            }
            a->os.wr32(a->os.ctx, VANS_DB_ACQ, a->acq_head);
            return cid == 0 && st == 0 ? 0 : -5;
        }
        if (a->os.rd32(a->os.ctx, VANS_CSTS) & CSTS_CFS)
            return -5;
        a->os.stall_us(a->os.ctx, STEP_US);
    }
    return -5;
}

static int bringup(struct obans *a)
{
    u32 q = (a->tags - 1) << 16, ad = a->admin_depth - 1;
    u64 nsze = 0;
    int rc;
    a->up = false;
    a->os.wr32(a->os.ctx, VANS_CC, a->os.rd32(a->os.ctx, VANS_CC) & ~CC_EN);
    rc = wait_rdy(a, 0);
    if (rc)
        return rc;
    memset(a->mem.asq.va, 0, (u32)SQE_BYTES * a->admin_depth);
    memset(a->mem.acq.va, 0, (u32)CQE_BYTES * a->admin_depth);
    memset(a->mem.iosq.va, 0, (u32)SQE_BYTES * a->tags);
    memset(a->mem.iocq.va, 0, (u32)CQE_BYTES * a->tags);
    a->acq_head = a->iocq_head = 0;
    a->acq_phase = a->iocq_phase = true;
    a->os.wr32(a->os.ctx, VANS_ASQ, (u32)a->mem.asq.pa); /* two dwords, low first, as the proven client does */
    a->os.wr32(a->os.ctx, VANS_ASQ + 4, (u32)(a->mem.asq.pa >> 32));
    a->os.wr32(a->os.ctx, VANS_ACQ, (u32)a->mem.acq.pa);
    a->os.wr32(a->os.ctx, VANS_ACQ + 4, (u32)(a->mem.acq.pa >> 32));
    a->os.wr32(a->os.ctx, VANS_AQA, ad | (ad << 16));
    a->os.wr32(a->os.ctx, VANS_CC, CC_ENABLE);
    rc = wait_rdy(a, CSTS_RDY);
    if (rc)
        return rc;
    a->os.wr32(a->os.ctx, VANS_INTMS, 1); /* the admin commands below are polled: their completions must not raise the line at an ISR that has nothing to read */
    memset(a->mem.ident.va, 0, 4096);
    if (admin_exec(a, NVME_ADM_IDENTIFY, 1, a->mem.ident.pa, 0, 0))
        return -5;
    for (int i = 0; i < 8; i++)
        nsze |= (u64)a->mem.ident.va[i] << (8 * i);
    if (nsze != a->inf.nsze)
        return -5;
    if (admin_exec(a, NVME_ADM_CREATE_CQ, 0, a->mem.iocq.pa, 1 | q, CQ_PC_IEN))
        return -5;
    if (admin_exec(a, NVME_ADM_CREATE_SQ, 0, a->mem.iosq.pa, 1 | q, 1 | (1u << 16))) /* PC, completes to CQ 1 */
        return -5;
    a->up = true;
    a->os.wr32(a->os.ctx, VANS_INTMC, 1);
    return 0;
}

static u32 rd32_info(struct obans *a, u32 off)
{
    return a->os.rd32(a->os.ctx, VANS_INFO + off);
}

static bool buf_ok(const struct obans_buf *b, u32 need)
{
    return b->va && !(b->pa & 4095u) && b->len >= need;
}

int obans_start(struct obans *a, const struct obans_os *os, const struct obans_mem *mem)
{
    struct vans_info *i = &a->inf;
    u64 cap;
    u32 mqes;
    memset(a, 0, sizeof(*a));
    a->os = *os;
    a->mem = *mem;
    a->bounce_tag = -1;
    i->magic = rd32_info(a, offsetof(struct vans_info, magic));
    i->version = rd32_info(a, offsetof(struct vans_info, version));
    if (i->magic != VANS_INFO_MAGIC || i->version != VANS_INFO_VERSION)
        return -1; /* version 3 only: older mediators lack the GPT-forward and rehearsal flags and the orphan mask register (reads 0, which would release held tags early) */
    i->flags = rd32_info(a, offsetof(struct vans_info, flags));
    i->tags = rd32_info(a, offsetof(struct vans_info, tags));
    i->lba_bytes = rd32_info(a, offsetof(struct vans_info, lba_bytes));
    i->mdts_bytes = rd32_info(a, offsetof(struct vans_info, mdts_bytes));
    i->admin_depth = rd32_info(a, offsetof(struct vans_info, admin_depth));
    i->nsze = a->os.rd64(a->os.ctx, VANS_INFO + offsetof(struct vans_info, nsze));
    i->win_first = a->os.rd64(a->os.ctx, VANS_INFO + offsetof(struct vans_info, win_first));
    i->win_last = a->os.rd64(a->os.ctx, VANS_INFO + offsetof(struct vans_info, win_last));
    i->gpt_bak_first = a->os.rd64(a->os.ctx, VANS_INFO + offsetof(struct vans_info, gpt_bak_first));
    i->gpt_bak_last = a->os.rd64(a->os.ctx, VANS_INFO + offsetof(struct vans_info, gpt_bak_last));
    for (u32 k = 0; k < 4; k++) {
        u32 v = rd32_info(a, offsetof(struct vans_info, nguid) + 4 * k);
        memcpy(i->nguid + 4 * k, &v, 4);
    }
    for (u32 k = 0; k < 2; k++) {
        u32 v = rd32_info(a, offsetof(struct vans_info, eui64) + 4 * k);
        memcpy(i->eui64 + 4 * k, &v, 4);
    }
    if (i->admin_depth == 0 || i->admin_depth > 4096)
        return -1;
    if (i->tags < 2 || i->tags > OBANS_VANS_MAX_TAGS) /* the depth is the mediator's (VANS_GUEST_TAGS today), never assumed */
        return -2;
    if (i->lba_bytes != 512 && i->lba_bytes != 4096)
        return -3;
    if (i->mdts_bytes == 0 || i->mdts_bytes > 0x1FF000u || i->mdts_bytes % i->lba_bytes) /* one 4 KiB PRP page holds 511 entries after PRP1 */
        return -1;
    cap = a->os.rd64(a->os.ctx, VANS_CAP);
    mqes = (u32)(cap & 0xFFFF);
    if (i->tags > mqes + 1)
        return -2;
    a->tags = i->tags;
    a->admin_depth = i->admin_depth;
    a->to_us = (u32)((cap >> 24) & 0xFF) * 500000u; /* CAP.TO in 500 ms units */
    if (a->to_us == 0)
        a->to_us = 500000u;
    if (!buf_ok(&mem->asq, SQE_BYTES * a->admin_depth) || !buf_ok(&mem->acq, CQE_BYTES * a->admin_depth) || !buf_ok(&mem->iosq, SQE_BYTES * a->tags) ||
        !buf_ok(&mem->iocq, CQE_BYTES * a->tags) || !buf_ok(&mem->ident, 4096) || !buf_ok(&mem->bounce, i->mdts_bytes))
        return -6;
    for (u32 t = 0; t < a->tags; t++)
        if (!buf_ok(&mem->prp[t], 4096))
            return -6;
    return bringup(a);
}

#endif /* !OBANS_NATIVE */

/* ---- completion ---- */

#ifndef OBANS_NATIVE

/* One lap of the CQ from the head on; false when the first entry is not new. */
static bool isr_lap(struct obans *a, u32 *head, u64 *mask)
{
    bool any = false;
    for (u32 k = 0; a->up && k < a->tags; k++) { /* at most one lap */
        const volatile u8 *cq = a->mem.iocq.va + (u64)CQE_BYTES * *head;
        u16 cid, st;
        if ((u32)(cq[14] & 1) != (a->iocq_phase ? 1u : 0u))
            break;
        OBANS_RMB();
        cid = ld16(cq + 12);
        st = (u16)((ld16(cq + 14) >> 1) & 0x7FF);
        if (++*head == a->tags) {
            *head = 0;
            a->iocq_phase = !a->iocq_phase;
        }
        any = true;
        if (cid < a->tags && a->t[cid].state == OBANS_T_SUBMITTED) {
            a->t[cid].state = OBANS_T_DONE;
            a->t[cid].sf = st;
            OBANS_M_SET(mask, cid);
        } else {
            a->n_spurious++;
        }
    }
    return any;
}

/* Order for a level line: consume the CQEs, then write the head doorbell (the mediator drops the line when the head reaches its tail), then look again. A CQE that
 * lands between the last look and the doorbell is seen by the look after it, or, if it lands later, the line is still up after the doorbell and fires again: nothing
 * waits for a tick. The doorbell is written once per batch; the rounds are bounded, the line covers whatever is left. */
u32 obans_isr(struct obans *a, u64 done[OBANS_MASK_WORDS])
{
    u64 mask[OBANS_MASK_WORDS];
    u32 head = a->iocq_head, n = 0;
    for (u32 w = 0; w < OBANS_MASK_WORDS; w++) {
        mask[w] = a->unreported[w];
        a->unreported[w] = 0;
    }
    for (u32 round = 0; round < 4 && isr_lap(a, &head, mask); round++) {
        a->iocq_head = head;
        a->os.wr32(a->os.ctx, VANS_DB_IOCQ, head);
    }
    for (u32 w = 0; w < OBANS_MASK_WORDS; w++) {
        for (u64 v = mask[w]; v; v &= v - 1)
            n++;
        done[w] = mask[w];
    }
    return n;
}

u32 obans_poll(struct obans *a, u64 done[OBANS_MASK_WORDS])
{
    (void)a->os.rd32(a->os.ctx, VANS_CSTS); /* an EL2 exit: the mediator's completion walk runs and posts into the CQ obans_isr reads */
    return obans_isr(a, done);
}

#endif /* !OBANS_NATIVE */

static void map_status(u16 sf, bool write, u8 *key, u8 *asc, u8 *ascq)
{
    u32 sct = (sf >> 8) & 7, sc = sf & 0xFF;
    *ascq = 0;
    if (write && sct == 0 && sc == 0x80) {
        *key = 7, *asc = 0x27; /* EL2 refused the WRITE: DATA PROTECT, not an LBA the disk lacks */
    } else if (sct == 0 && (sc == 0x80 || sc == 0x81)) {
        *key = 5, *asc = 0x21; /* LBA out of range */
    } else if (sct == 0 && sc == 0x0B) {
        *key = 5, *asc = 0x25; /* logical unit not supported */
    } else if (sct == 0 && (sc == 0x01 || sc == 0x02)) {
        *key = 5, *asc = 0x24; /* invalid field in CDB */
    } else if (sct == 0 && sc == 0x82) {
        *key = 2, *asc = 0x04, *ascq = 0x01; /* not ready, becoming ready */
    } else if (sct == 2) {
        *key = 3, *asc = sc == 0x80 ? 0x03 : 0x11; /* write fault, else unrecovered read error */
    } else {
        *key = 4, *asc = 0x44; /* internal target failure */
    }
}

int obans_complete(struct obans *a, u32 tag, u8 *scsi_status, u8 *sense, u32 sense_cap)
{
    struct obans_tag *t;
    int n = 0;
    if (tag >= a->tags || (a->t[tag].state != OBANS_T_DONE && a->t[tag].state != OBANS_T_ABORTED))
        return -1;
    t = &a->t[tag];
    if (t->state == OBANS_T_ABORTED) { /* a vANS reset took it: the hardware may still finish it, nobody shows it; the caller retries */
        *scsi_status = OBANS_SC_BUSY;
    } else if (t->sf == 0) {
        *scsi_status = OBANS_SC_GOOD;
        if (t->bounced && t->data_in)
            memcpy(t->buf_va, a->mem.bounce.va, t->bytes);
    } else {
        u8 key, asc, ascq;
        map_status(t->sf, !t->data_in, &key, &asc, &ascq);
        *scsi_status = OBANS_SC_CHECK;
        obans_sense(sense, sense_cap, key, asc, ascq);
        n = sense && sense_cap < 18 ? (int)sense_cap : sense ? 18 : 0;
    }
    if (a->bounce_tag == (int)tag) {
        a->bounce_tag = -1;
        if (t->state == OBANS_T_ABORTED)
            a->bounce_quar = true; /* the hardware command may still be writing the bounce buffer */
    }
    obans_tag_put(a, tag);
    return n;
}

bool obans_bounce_quarantined(const struct obans *a)
{
    return a->bounce_quar;
}

void obans_bounce_release(struct obans *a)
{
    a->bounce_quar = false;
}

#ifndef OBANS_NATIVE
int obans_reset(struct obans *a)
{
    if (!a->tags) /* obans_start never got past the info page: there is nothing to bring up again */
        return -1;
    for (u32 t = 0; t < a->tags; t++) {
        if (a->t[t].state == OBANS_T_SUBMITTED) { /* the mediator orphans them at CC.EN 0: no CQE will come */
            a->t[t].state = OBANS_T_ABORTED;
            OBANS_M_SET(a->unreported, t);
        }
    }
    return bringup(a);
}

/* ---- the NVMe IO commands of the core ---- */

static void io_post(struct obans *a, u32 t, u32 op, u64 lba, u32 blocks, u64 prp1, u64 prp2)
{
    u8 *sq = a->mem.iosq.va + (u64)SQE_BYTES * t;
    memset(sq, 0, SQE_BYTES);
    put32(sq, 0, op | (t << 16)); /* the CID is the tag */
    put32(sq, 4, 1);
    put64(sq, 24, prp1);
    put64(sq, 32, prp2);
    put32(sq, 40, (u32)lba);
    put32(sq, 44, (u32)(lba >> 32));
    put32(sq, 48, blocks ? blocks - 1 : 0);
    OBANS_WMB();
    a->os.wr32(a->os.ctx, VANS_LINEAR_IOSQ_DB, t);
}

void obans_io_read(struct obans *a, u32 t, u64 lba, u32 blocks, u64 prp1, u64 prp2)
{
    io_post(a, t, NVME_IO_READ, lba, blocks, prp1, prp2);
}

#if OBANS_WRITE_BUILD
void obans_io_write(struct obans *a, u32 t, u64 lba, u32 blocks, u64 prp1, u64 prp2)
{
    io_post(a, t, NVME_IO_WRITE, lba, blocks, prp1, prp2);
}

void obans_io_flush(struct obans *a, u32 t)
{
    io_post(a, t, NVME_IO_FLUSH, 0, 0, 0, 0);
}
#endif

void obans_io_kick(struct obans *a, u32 t)
{
    (void)a, (void)t; /* io_post rang */
}

u32 obans_orphan_mask(struct obans *a)
{
    return a->os.rd32(a->os.ctx, VANS_ORPHAN_MASK);
}

void obans_stat_bounce(struct obans *a)
{
    a->n_bounce++;
    a->os.wr32(a->os.ctx, VANS_GSTAT_BOUNCE, a->n_bounce);
}
#endif /* !OBANS_NATIVE */
