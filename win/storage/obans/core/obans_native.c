/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obans native transport: the real ANS NVMe coprocessor, driven as openboot/src/nvme.c drives it at EL2 (the sequence that runs on Mac17,8): linear submission
 * queue (the SQ slot is the tag, the doorbell takes the tag), one NVMMU TCB per command written before its doorbell, TCB_INVAL + TCB_STAT per completion, the
 * CQ entry read status-first. Tags: core tag t is hardware tag t + ANSN_TAG_BASE on the IO queue; admin commands use tag 0 of the admin queue, one at a time,
 * polled. The opcode set is the core's: READ, and in a write build WRITE and FLUSH; the LBA window is checked in obans_scsi before any of this runs.
 * No lock, no globals, no print: the glue's contract of obans.h holds. */
#include "obans.h"

#ifdef OBANS_NATIVE

#define NVME_ADM_DELETE_SQ 0x00u
#define NVME_ADM_CREATE_SQ 0x01u
#define NVME_ADM_DELETE_CQ 0x04u
#define NVME_ADM_CREATE_CQ 0x05u
#define NVME_ADM_IDENTIFY 0x06u
#define NVME_IO_READ 0x02u
#if OBANS_WRITE_BUILD
#define NVME_IO_FLUSH 0x00u
#define NVME_IO_WRITE 0x01u
#endif
#define SQE_BYTES 64u
#define CQE_BYTES 16u
#define STEP_US 50u
#define ADMIN_WAIT_US 1000000u    /* NVME_TIMEOUT */
#define DISABLE_WAIT_US 1000000u
#define ENABLE_WAIT_US 5000000u   /* NVME_ENABLE_TIMEOUT */
#define SHUTDOWN_WAIT_US 5000000u /* NVME_SHUTDOWN_TIMEOUT */
#define BOOT_WAIT_US 1000000u
#define QE ANSN_QUEUE_ENTRIES
#define TCB_POLLS 64u /* TCB_STAT reads after a TCB_INVAL before the entry is failed (SPTM polls the same status until idle) */
#define ISR_ROUNDS 2u /* laps of the interrupt routine: the CQ has twice the tags, one lap holds everything that can be in flight */
/* why an admin command of the bring-up failed (obans.admin_fail bits 23:16; the step is bits 31:24, the NVMe status bits 15:0; ans_native.h ANSN_GSTAT slot 5) */
#define ADM_WHY_STATUS 1u /* the completion carried a status other than 0 */
#define ADM_WHY_INVAL 2u  /* TCB_STAT did not go idle after the TCB_INVAL */
#define ADM_WHY_CID 3u    /* the CQ entry was not the command's CID (tag 0) */
#define ADM_WHY_WAIT 4u   /* no completion within the wait */
#define ADM_WHY_RTK 5u    /* the coprocessor stopped answering while waiting */
#define ADM_WHY_NSZE 6u   /* Identify answered a namespace size other than the audited one */
#define ADM_STEP_CREATE_CQ 1u
#define ADM_STEP_CREATE_SQ 2u
#define ADM_STEP_IDENTIFY 3u
#define ADM_STEP_NSZE 4u

/* every wait of this file ends at the smaller of its own cap and a->to_us (the glue lowers it for a reset or a stop), counted in steps and, when the glue has
 * a clock, in real time too: a register read is an EL2 exit, so the steps undercount. A wait that ends by its cap is counted in n_cap. */
static u32 cap_us(const struct obans *a, u32 c)
{
    return a->to_us && a->to_us < c ? a->to_us : c;
}

static u64 now_us(const struct obans *a)
{
    return a->io.now_us ? a->io.now_us(a->io.ctx) : 0;
}

static bool wait_over(struct obans *a, u32 waited, u32 cap, u64 t0)
{
    bool over = waited >= cap || (a->io.now_us && now_us(a) - t0 >= cap);
    if (over)
        a->n_cap++;
    return over;
}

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

static u32 nrd(struct obans *a, u32 off)
{
    return a->io.rd32(a->io.ctx, ANSN_R_NVME, off);
}

static void nwr(struct obans *a, u32 off, u32 v)
{
    a->io.wr32(a->io.ctx, ANSN_R_NVME, off, v);
}

static void nwr64(struct obans *a, u32 off, u64 v) /* two dwords, low first (write64_lo_hi) */
{
    nwr(a, off, (u32)v);
    nwr(a, off + 4, (u32)(v >> 32));
}

/* the TCB of slot `slot` in array `tcbs`: only these fields are ever written (nvme_tcb_fill) */
static void tcb_fill(u8 *tcbs, u32 slot, u32 opcode, u64 prp1, u64 prp2, u32 cdw12, bool to_device)
{
    u8 *t = tcbs + (u64)ANSN_TCB_BYTES * slot;
    memset(t, 0, ANSN_TCB_BYTES);
    t[0] = (u8)opcode; /* the command's own opcode, as macOS and Linux write it */
    t[1] = !prp1 ? 0 : to_device ? ANSN_TCB_DMA_TO_DEVICE : ANSN_TCB_DMA_FROM_DEVICE;
    t[2] = (u8)slot;
    put32(t, 4, cdw12);
    put64(t, 0x18, prp1);
    put64(t, 0x20, prp2);
}

/* invalidate the TCB and wait (TCB_POLLS reads, each an MMIO access) for TCB_STAT to read 0; false: it did not, the command must be failed */
static bool tcb_inval(struct obans *a, u32 hwtag)
{
    nwr(a, ANSN_NVMMU_TCB_INVAL, hwtag);
    for (u32 i = 0; i < TCB_POLLS; i++) {
        if (nrd(a, ANSN_NVMMU_TCB_STAT) == 0)
            return true;
        a->io.stall_us(a->io.ctx, 1);
    }
    a->n_inval_bad++;
    a->n_cap++;
    return false;
}

/* a CQ entry is new when the phase bit of its status word, read first and from the ring, is the expected one; the rest is read after it (the 2026-11-11 stall:
 * an entry copied CID-first pairs the previous lap's CID with the new phase) */
static bool cq_new(const volatile u8 *cqe, bool phase, u16 *cid, u16 *sf)
{
    u16 st = ld16(cqe + 14);
    if ((u32)(st & 1) != (phase ? 1u : 0u))
        return false;
    OBANS_RMB();
    *cid = ld16(cqe + 12);
    *sf = (u16)((st >> 1) & 0x7FF);
    return true;
}

static int wait_rdy(struct obans *a, u32 want, u32 wait_us)
{
    u32 cap = cap_us(a, wait_us);
    u64 t0 = now_us(a);
    for (u32 waited = 0;; waited += STEP_US) {
        if ((nrd(a, ANSN_CSTS) & ANSN_CSTS_RDY) == want)
            return 0;
        if (wait_over(a, waited, cap, t0) || !ans_rtk_poll(a))
            return -4;
        a->io.stall_us(a->io.ctx, STEP_US);
    }
}

/* one admin command on tag 0, polled; 0 or -5. A failure leaves why and the status in a->admin_fail (the step is added by the caller) */
static int admin_fail(struct obans *a, u32 why, u32 sf)
{
    a->admin_fail = (why << 16) | (sf & 0xFFFFu);
    return -5;
}

static int admin_exec(struct obans *a, u32 opcode, u32 nsid, u64 prp1, u32 cdw10, u32 cdw11)
{
    u8 *sq = a->mem.asq.va;
    u32 cap;
    u64 t0;
    memset(sq, 0, SQE_BYTES);
    put32(sq, 0, opcode); /* tag 0 */
    put32(sq, 4, nsid);
    put64(sq, 24, prp1);
    put32(sq, 40, cdw10);
    put32(sq, 44, cdw11);
    tcb_fill(a->mem.atcb.va, 0, opcode, prp1, 0, 0, (opcode & 1) != 0); /* nvme_exec_command's rule for the direction */
    OBANS_WMB();
    nwr(a, ANSN_DB_LINEAR_ASQ, 0);
    cap = cap_us(a, ADMIN_WAIT_US);
    t0 = now_us(a);
    for (u32 waited = 0;; waited += STEP_US) {
        const volatile u8 *cq = a->mem.acq.va + (u64)CQE_BYTES * a->acq_head;
        u16 cid, sf;
        if (cq_new(cq, a->acq_phase, &cid, &sf)) {
            bool inv = tcb_inval(a, cid);
            if (++a->acq_head == a->qe) {
                a->acq_head = 0;
                a->acq_phase = !a->acq_phase;
            }
            nwr(a, ANSN_DB_ACQ, a->acq_head);
            if (!inv)
                return admin_fail(a, ADM_WHY_INVAL, sf);
            if (cid != 0)
                return admin_fail(a, ADM_WHY_CID, cid);
            return sf ? admin_fail(a, ADM_WHY_STATUS, sf) : 0;
        }
        if (wait_over(a, waited, cap, t0))
            return admin_fail(a, ADM_WHY_WAIT, 0);
        if (!ans_rtk_poll(a))
            return admin_fail(a, ADM_WHY_RTK, 0);
        a->io.stall_us(a->io.ctx, STEP_US);
    }
}

/* admin_exec for one named step of the bring-up: a failure is recorded with the step */
static int admin_step(struct obans *a, u32 step, u32 opcode, u32 nsid, u64 prp1, u32 cdw10, u32 cdw11)
{
    int rc = admin_exec(a, opcode, nsid, prp1, cdw10, cdw11);
    if (rc)
        a->admin_fail |= step << 24;
    return rc;
}

/* the NVMe side of a start, under an RTKit session that is up: the order of nvme_init */
static int nvme_bringup(struct obans *a)
{
    u32 qm1;
    u64 nsze = 0;
    int rc;
    u32 bcap = cap_us(a, BOOT_WAIT_US);
    u64 bt0 = now_us(a);
    a->up = false;
    for (u32 waited = 0; nrd(a, ANSN_BOOT_STATUS) != ANSN_BOOT_STATUS_OK; waited += STEP_US) {
        if (wait_over(a, waited, bcap, bt0) || !ans_rtk_poll(a))
            return -8;
        a->io.stall_us(a->io.ctx, STEP_US);
    }
    /* CAP.MQES + 1 is the most entries a queue may have (0xFD: 254 on this controller, as macOS reads it). A depth above it is cut to it, and the tag count with
     * it (the core answers BUSY above a->tags); a CAP that reads as no sane queue size (below 64 entries) is not believed. The highest hardware tag is the entry
     * count - 2, never the last entry: the hardware tag is also the TCB index, and the SPTM's TCB count is the entry count - 1 (0xFD of 254: macOS uses 0..252). */
    {
        u32 maxq = (nrd(a, ANSN_CAP) & 0xFFFFu) + 1u;
        if (maxq >= ANSN_QUEUE_BASE && a->qe > maxq) {
            a->qe = maxq;
            if (a->tags > maxq - 1u - ANSN_TAG_BASE) {
                a->tags = maxq - 1u - ANSN_TAG_BASE;
                a->inf.tags = a->tags;
            }
            a->n_clamp++;
        }
    }
    qm1 = a->qe - 1;
    nwr(a, ANSN_LINEAR_SQ_CTRL, nrd(a, ANSN_LINEAR_SQ_CTRL) | ANSN_LINEAR_SQ_EN);
    nwr(a, ANSN_MAX_PEND_CMDS, (qm1 << 16) | qm1);
    nwr(a, ANSN_NVMMU_NUM, ANSN_NVMMU_NUM_VALUE); /* a constant of the SPTM at every depth, not qm1 */
    nwr64(a, ANSN_NVMMU_ASQ_BASE, a->mem.atcb.pa);
    nwr64(a, ANSN_NVMMU_IOSQ_BASE, a->mem.iotcb.pa);
    nwr(a, ANSN_CC, nrd(a, ANSN_CC) & ~ANSN_CC_EN);
    rc = wait_rdy(a, 0, DISABLE_WAIT_US);
    if (rc)
        return rc;
    memset(a->mem.asq.va, 0, SQE_BYTES * a->qe);
    memset(a->mem.acq.va, 0, CQE_BYTES * a->qe);
    memset(a->mem.iosq.va, 0, SQE_BYTES * a->qe);
    memset(a->mem.iocq.va, 0, CQE_BYTES * a->qe);
    memset(a->mem.atcb.va, 0, ANSN_TCB_BYTES * a->qe);
    memset(a->mem.iotcb.va, 0, ANSN_TCB_BYTES * a->qe);
    a->acq_head = a->iocq_head = 0;
    a->acq_phase = a->iocq_phase = true;
    nwr64(a, ANSN_ASQ, a->mem.asq.pa);
    nwr64(a, ANSN_ACQ, a->mem.acq.pa);
    nwr(a, ANSN_AQA, (qm1 << 16) | qm1);
    nwr(a, ANSN_CC, (nrd(a, ANSN_CC) & ~ANSN_CC_SHN_MASK) | ANSN_CC_EN);
    rc = wait_rdy(a, ANSN_CSTS_RDY, ENABLE_WAIT_US);
    if (rc)
        return rc;
    /* Create IO CQ 1: physically contiguous; interrupts only when EL2 forwards the line (the polled form is the one nvme.c sends) */
    if (admin_step(a, ADM_STEP_CREATE_CQ, NVME_ADM_CREATE_CQ, 0, a->mem.iocq.pa, 1 | (qm1 << 16), 1u | ((a->ninf.flags & ANSN_F_IRQ) ? 2u : 0u)))
        return -5;
    if (admin_step(a, ADM_STEP_CREATE_SQ, NVME_ADM_CREATE_SQ, 0, a->mem.iosq.pa, 1 | (qm1 << 16), 1u | (1u << 16)))
        return -5;
    nwr64(a, ANSN_IOQ_CQES, a->mem.iocq.pa); /* the extra writes of the secure-bar generations: without them the ANS crashes with IO SQ/CQ 0 */
    nwr64(a, ANSN_IOQ_CMDS, a->mem.iosq.pa);
    memset(a->mem.ident.va, 0, 4096);
    if (admin_step(a, ADM_STEP_IDENTIFY, NVME_ADM_IDENTIFY, 1, a->mem.ident.pa, 0, 0))
        return -5;
    for (int i = 0; i < 8; i++)
        nsze |= (u64)a->mem.ident.va[i] << (8 * i);
    if (nsze != a->ninf.nsze) { /* the disk EL2 audited is the disk this driver sees */
        a->admin_fail = (ADM_STEP_NSZE << 24) | (ADM_WHY_NSZE << 16);
        return -5;
    }
    a->irq_masked = false;
    nwr(a, ANSN_INTMC, 1); /* the line is open from here; the caller's interrupt routine finds a->up */
    a->up = true;
    return 0;
}

/* The bring-up holds no lock: a->up is false for all of it, which keeps the interrupt routine, the DPCs and the submit path out of the queues, and the glue's
 * gate keeps them out of a restart. Nothing here may spin at DIRQL for the device. */
static int bringup_blocked(struct obans *a)
{
    return nvme_bringup(a);
}

static bool buf_ok(const struct obans_buf *b, u32 need, u32 align)
{
    return b->va && !(b->pa & (align - 1)) && b->len >= need;
}

static int native_start(struct obans *a, const struct ans_io *io, const struct obans_mem *mem, const struct ansn_info *info, bool attach)
{
    struct vans_info *i;
    int rc = 0;
    memset(a, 0, sizeof(*a));
    a->io = *io;
    a->mem = *mem;
    a->ninf = *info;
    a->bounce_tag = -1;
    if (info->magic != ANSN_MAGIC || info->version != ANSN_VERSION)
        return -1;
    if (info->hw_tags < 2 || info->hw_tags > ANSN_MAX_HW_TAGS || info->hw_tags > OBANS_MAX_TAGS || info->hw_tags + ANSN_TAG_BASE > ANSN_QUEUE_ENTRIES)
        return -2;
    if (info->lba_bytes != 512 && info->lba_bytes != 4096)
        return -3;
    if (info->mdts_bytes == 0 || info->mdts_bytes > 0x1FF000u || info->mdts_bytes % info->lba_bytes || info->nsze == 0)
        return -1;
    if (info->sart_version != 4 || (info->queue_entries != ANSN_QUEUE_BASE && info->queue_entries != ANSN_QUEUE_ENTRIES)) /* an EL2 image of 2026-11-18 publishes 64, one with 253 tags 256 */
        return -9;
    /* the scsi layer and the guard read the window and the geometry from the vANS-shaped copy */
    i = &a->inf;
    i->magic = VANS_INFO_MAGIC;
    i->version = VANS_INFO_VERSION;
    i->flags = (info->flags & ANSN_F_WRITE_ENABLED) ? VANS_INFO_WRITE_ENABLED : 0; /* never GPT_FORWARD: a GPT LBA is outside every window */
    i->tags = info->hw_tags;
    i->lba_bytes = info->lba_bytes;
    i->mdts_bytes = info->mdts_bytes;
    i->admin_depth = 1;
    i->nsze = info->nsze;
    i->win_first = info->win_first;
    i->win_last = info->win_last;
    i->gpt_bak_first = info->gpt_bak_first;
    i->gpt_bak_last = info->gpt_bak_last;
    memcpy(i->nguid, info->nguid, 16);
    memcpy(i->eui64, info->eui64, 8);
    a->tags = info->hw_tags;
    a->qe = info->hw_tags > ANSN_DEFAULT_TAGS ? ANSN_QUEUE_MACOS : ANSN_QUEUE_BASE; /* up to 62 tags: 64 entries, as before; above: macOS' 254 whatever the count (cut to CAP.MQES + 1 at bring-up) */
    a->admin_depth = 1;
    a->to_us = ENABLE_WAIT_US;
    if (!buf_ok(&mem->asq, SQE_BYTES * QE, ANSN_ALIGN) || !buf_ok(&mem->acq, CQE_BYTES * QE, ANSN_ALIGN) || !buf_ok(&mem->iosq, SQE_BYTES * QE, ANSN_ALIGN) ||
        !buf_ok(&mem->iocq, CQE_BYTES * QE, ANSN_ALIGN) || !buf_ok(&mem->atcb, ANSN_TCB_BYTES * QE, ANSN_ALIGN) ||
        !buf_ok(&mem->iotcb, ANSN_TCB_BYTES * QE, ANSN_ALIGN) || !buf_ok(&mem->rtkpool, ANSN_ALIGN, ANSN_ALIGN) || !buf_ok(&mem->ident, 4096, 4096) ||
        !buf_ok(&mem->bounce, info->mdts_bytes, 4096))
        return -6;
    for (u32 t = 0; t < a->tags; t++)
        if (!buf_ok(&mem->prp[t], 4096, 4096))
            return -6;
    if (attach) {
        ans_rtk_attach(a);
    } else {
        rc = ans_rtk_start(a);
        if (rc)
            return rc;
    }
    return bringup_blocked(a);
}

int obans_native_start(struct obans *a, const struct ans_io *io, const struct obans_mem *mem, const struct ansn_info *info)
{
    return native_start(a, io, mem, info, false);
}

int obans_native_attach(struct obans *a, const struct ans_io *io, const struct obans_mem *mem, const struct ansn_info *info)
{
    return native_start(a, io, mem, info, true);
}

bool obans_service(struct obans *a)
{
    if (!a->tags)
        return false;
    if (!ans_rtk_poll(a)) {
        a->up = false;
        return false;
    }
    return true;
}

/* ---- completion ---- */

/* tag t leaves the controller: its CQ entry was taken (the caller sets the state) */
static void flight_end(struct obans *a, u32 t)
{
    if (a->n_flight)
        a->n_flight--;
    if (a->t[t].wr && a->n_wr_flight)
        a->n_wr_flight--;
}

static bool isr_lap(struct obans *a, u32 *head, u64 *mask, u32 limit)
{
    bool any = false;
    for (u32 k = 0; a->up && k < limit; k++) { /* at most one lap */
        const volatile u8 *cq = a->mem.iocq.va + (u64)CQE_BYTES * *head;
        u16 cid, sf;
        u32 t;
        bool inv;
        if (!cq_new(cq, a->iocq_phase, &cid, &sf))
            break;
        inv = tcb_inval(a, cid);
        if (++*head == a->qe) {
            *head = 0;
            a->iocq_phase = !a->iocq_phase;
        }
        any = true;
        t = (u32)cid - ANSN_TAG_BASE; /* wraps above tags for a CID below the base */
        if (t < a->tags && a->t[t].state == OBANS_T_SUBMITTED) {
            flight_end(a, t);
            a->t[t].state = OBANS_T_DONE;
            a->t[t].sf = inv ? sf : (u16)0x006; /* TCB_STAT never went to 0: the command fails (internal error) rather than hand its pages back with the NVMMU still holding the TCB */
            OBANS_M_SET(mask, t);
        } else {
            a->n_spurious++;
        }
    }
    return any;
}

/* the mask collected so far starts from the aborted tags nobody has reported; the count is the number of tags in it */
static u32 take_unreported(struct obans *a, u64 mask[OBANS_MASK_WORDS])
{
    for (u32 w = 0; w < OBANS_MASK_WORDS; w++) {
        mask[w] = a->unreported[w];
        a->unreported[w] = 0;
    }
    return 0;
}

static u32 give_mask(const u64 mask[OBANS_MASK_WORDS], u64 done[OBANS_MASK_WORDS])
{
    u32 n = 0;
    for (u32 w = 0; w < OBANS_MASK_WORDS; w++) {
        for (u64 v = mask[w]; v; v &= v - 1)
            n++;
        done[w] = mask[w];
    }
    return n;
}

/* consume, write the head once per batch, look again: the line (when there is one) stays up while the head is behind the tail */
u32 obans_isr(struct obans *a, u64 done[OBANS_MASK_WORDS])
{
    u64 mask[OBANS_MASK_WORDS];
    u32 head = a->iocq_head;
    take_unreported(a, mask);
    for (u32 round = 0; round < ISR_ROUNDS && isr_lap(a, &head, mask, a->qe); round++) {
        a->iocq_head = head;
        nwr(a, ANSN_DB_IOCQ, head);
    }
    return give_mask(mask, done);
}

/* INTMS / INTMC as macOS brackets its work loop: the glue masks after an interrupt found work, the completion DPC unmasks when its last look is empty (the line is
 * level: a CQ entry that arrived meanwhile raises it again at once). Both under the glue's interrupt lock. */
void obans_irq_mask(struct obans *a)
{
    if (!a->irq_masked) {
        a->irq_masked = true;
        nwr(a, ANSN_INTMS, 1);
    }
}

void obans_irq_unmask(struct obans *a)
{
    if (a->irq_masked) {
        a->irq_masked = false;
        nwr(a, ANSN_INTMC, 1);
    }
}

/* a hint with no lock: the next IO CQ entry is new. The head and phase it reads are the consumer's, so it may be stale; the caller decides only whether to take the lock. */
bool obans_cq_peek(const struct obans *a)
{
    const volatile u8 *cq = a->mem.iocq.va + (u64)CQE_BYTES * *(volatile const u32 *)&a->iocq_head;
    return a->up && (u32)(ld16(cq + 14) & 1) == (*(volatile const bool *)&a->iocq_phase ? 1u : 0u);
}

/* at most max entries, one head doorbell: the submit path's look under the interrupt lock stays short, the rest is for the interrupt and the DPC */
u32 obans_reap(struct obans *a, u64 done[OBANS_MASK_WORDS], u32 max)
{
    u64 mask[OBANS_MASK_WORDS];
    u32 head = a->iocq_head;
    take_unreported(a, mask);
    if (isr_lap(a, &head, mask, max < a->qe ? max : a->qe)) {
        a->iocq_head = head;
        nwr(a, ANSN_DB_IOCQ, head);
    }
    return give_mask(mask, done);
}

u32 obans_poll(struct obans *a, u64 done[OBANS_MASK_WORDS])
{
    return obans_isr(a, done);
}

/* ---- reset and release ---- */

static void abort_submitted(struct obans *a)
{
    for (u32 t = 0; t < a->tags; t++) {
        if (a->t[t].state == OBANS_T_SUBMITTED) {
            a->t[t].state = OBANS_T_ABORTED;
            OBANS_M_SET(a->unreported, t);
        }
    }
    a->n_flight = a->n_wr_flight = 0; /* CC.EN 0 ends them in the controller */
}

int obans_reset(struct obans *a)
{
    if (!a->tags || !a->rtk.up || a->rtk.crashed) /* no session to bring the controller up under: a crashed coprocessor needs a machine reset */
        return -1;
    abort_submitted(a); /* CC.EN 0 ends them in the controller: no completion will come and none is owed */
    return bringup_blocked(a);
}

int obans_release(struct obans *a, u32 form)
{
    int rc = 0;
    if (!a->tags)
        return -1;
    if (a->up) { /* a controller that never came up has no queues to delete */
        abort_submitted(a);
        a->up = false;
        if (admin_exec(a, NVME_ADM_DELETE_SQ, 0, 0, 1, 0) || admin_exec(a, NVME_ADM_DELETE_CQ, 0, 0, 1, 0))
            rc = -5;
    }
    a->up = false;
    if (form != OBANS_REL_QUIESCE) {
        nwr(a, ANSN_CC, (nrd(a, ANSN_CC) & ~ANSN_CC_SHN_MASK) | ANSN_CC_SHN_NORMAL);
        u32 cap = cap_us(a, SHUTDOWN_WAIT_US);
        u64 t0 = now_us(a);
        for (u32 waited = 0; (nrd(a, ANSN_CSTS) & ANSN_CSTS_SHST_MASK) != ANSN_CSTS_SHST_DONE; waited += STEP_US) {
            if (wait_over(a, waited, cap, t0) || !ans_rtk_poll(a)) {
                rc = rc ? rc : -4;
                break;
            }
            a->io.stall_us(a->io.ctx, STEP_US);
        }
    }
    nwr(a, ANSN_CC, nrd(a, ANSN_CC) & ~ANSN_CC_EN);
    if (wait_rdy(a, 0, DISABLE_WAIT_US) && !rc)
        rc = -4;
    if (ans_rtk_power_down(a, form == OBANS_REL_FULL ? ANSN_PWR_SLEEP : ANSN_PWR_QUIESCED, cap_us(a, ENABLE_WAIT_US)) && !rc)
        rc = -7;
    ans_rtk_drop_buffers(a); /* after the coprocessor acked the power state: it no longer uses them */
    return rc;
}

/* ---- the NVMe IO commands of the core ---- */

static void io_fill(struct obans *a, u32 t, u32 op, u64 lba, u32 blocks, u64 prp1, u64 prp2, bool to_device)
{
    u32 hw = t + ANSN_TAG_BASE, cdw12 = blocks ? blocks - 1 : 0;
    u8 *sq = a->mem.iosq.va + (u64)SQE_BYTES * hw;
    memset(sq, 0, SQE_BYTES);
    put32(sq, 0, op | (hw << 16)); /* the CID is the hardware tag */
    put32(sq, 4, 1);
    put64(sq, 24, prp1);
    put64(sq, 32, prp2);
    put32(sq, 40, (u32)lba);
    put32(sq, 44, (u32)(lba >> 32));
    put32(sq, 48, cdw12);
    tcb_fill(a->mem.iotcb.va, hw, op, prp1, prp2, cdw12, to_device);
}

void obans_io_kick(struct obans *a, u32 t)
{
    a->n_flight++; /* under the glue's lock, with every other SUBMITTED transition: the high-water marks the ANS firmware's limits are looked for with (gstat word 18) */
    if (a->n_flight > a->hw_flight)
        a->hw_flight = a->n_flight;
    if (a->t[t].wr) {
        a->n_wr_flight++;
        if (a->n_wr_flight > a->hw_wr_flight)
            a->hw_wr_flight = a->n_wr_flight;
    }
    OBANS_WMB(); /* the controller must see the command and its TCB before the doorbell */
    nwr(a, ANSN_DB_LINEAR_IOSQ, t + ANSN_TAG_BASE);
}

void obans_io_read(struct obans *a, u32 t, u64 lba, u32 blocks, u64 prp1, u64 prp2)
{
    io_fill(a, t, NVME_IO_READ, lba, blocks, prp1, prp2, false);
}

#if OBANS_WRITE_BUILD
void obans_io_write(struct obans *a, u32 t, u64 lba, u32 blocks, u64 prp1, u64 prp2)
{
    io_fill(a, t, NVME_IO_WRITE, lba, blocks, prp1, prp2, true);
}

void obans_io_flush(struct obans *a, u32 t)
{
    io_fill(a, t, NVME_IO_FLUSH, 0, 0, 0, 0, false);
}
#endif

u32 obans_orphan_mask(struct obans *a)
{
    (void)a;
    return 0;
}

void obans_stat_bounce(struct obans *a)
{
    a->n_bounce++;
}

#endif /* OBANS_NATIVE */
