/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The NVMMU TCB fill shared by nvme.c's proven tag 0 path and the hardware back end for tags 2..33, and the other pure pieces of that back end
 * (opcode filter, tag free list, CQ walk). Pure: no MMIO, no globals, no print. */

#include "nvme.h"
#include "nvme_med.h"
#include "nvme_serr.h"
#include "string.h"

void nvme_tcb_fill(struct nvme_tcb *tcb, u32 tag, const struct nvme_sqe *sqe, u32 bytes, bool to_device)
{
    (void)bytes;
    memset(tcb, 0, sizeof(*tcb));
    tcb->opcode = 0;
    if (!sqe->prp1)
        tcb->dma_flags = 0;
    else if (to_device)
        tcb->dma_flags = NVMMU_TCB_DMA_TO_DEVICE;
    else
        tcb->dma_flags = NVMMU_TCB_DMA_FROM_DEVICE;
    tcb->slot_id = (u8)tag;
    tcb->len = sqe->cdw12;
    tcb->prp1 = sqe->prp1;
    tcb->prp2 = sqe->prp2;
}

#define NVME_HW_OP_READ 0x02u

bool nvme_hw_opcode_ok(u32 opcode)
{
    opcode &= 0xFF;
#ifdef NVME_NO_WRITE
    return opcode == NVME_HW_OP_READ;
#else
    return opcode == NVME_HW_OP_READ || opcode == 0x01u /* WRITE */ || opcode == 0x00u /* FLUSH */;
#endif
}

void nvme_tagpool_init(struct nvme_tagpool *p, u32 n)
{
    memset(p, 0, sizeof(*p));
    if (n > 32)
        n = 32;
    p->n = (u8)n;
    for (u32 i = 0; i < n; i++)
        p->fifo[i] = (u8)i;
    p->count = (u8)n;
}

int nvme_tagpool_get(struct nvme_tagpool *p)
{
    u32 slot;

    if (!p->count)
        return -1;
    slot = p->fifo[p->head];
    p->head = (u8)((p->head + 1) % 32);
    p->count--;
    p->live |= 1u << slot;
    return (int)slot;
}

int nvme_tagpool_peek(const struct nvme_tagpool *p)
{
    return p->count ? (int)p->fifo[p->head] : -1;
}

bool nvme_tagpool_put(struct nvme_tagpool *p, u32 slot)
{
    if (slot >= p->n || !(p->live >> slot & 1u))
        return false;
    p->live &= ~(1u << slot);
    p->fifo[(p->head + p->count) % 32] = (u8)slot;
    p->count++;
    return true;
}

#if defined(_MSC_VER) && !defined(__aarch64__)
#include <intrin.h>
#endif

#ifdef NVME_CQ_COPY_HOOK /* host test: the byte loop of the firmware's memcpy with the coprocessor's DMA write landing in the middle of it */
void nvme_cq_copy_hook(void *dst, const void *src, size_t n);
#define NVME_CQ_COPY(d, s, n) nvme_cq_copy_hook(d, s, n)
#else
#define NVME_CQ_COPY(d, s, n) memcpy(d, s, n)
#endif

bool nvme_cq_peek(const struct nvme_cqe *ring, u32 head, u32 phase, struct nvme_cqe *out)
{
    struct nvme_cqe c;
    u16 status = *(const volatile u16 *)&ring[head].status;

    /* The phase is read FIRST, from the ring, and the rest of the entry only after it: the coprocessor writes the entry whole and the status counts as the last word. Copying
     * the entry first and testing the phase of the copy reads the CID before the status, so an entry completed in between comes out with the old CID and the new phase. */
    if ((status & 1u) != phase)
        return false;
#ifdef __aarch64__
    __asm__ volatile("dmb oshld" ::: "memory");
#elif defined(_MSC_VER) /* the obans driver build (MSVC ARM64) compiles this file for the bench core; the driver's own reap does not call this */
    __dmb(1); /* _ARM64_BARRIER_OSHLD */
#else
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
    NVME_CQ_COPY(&c, &ring[head], sizeof(c));
    *out = c;
    return true;
}

void nvme_cq_advance(u32 *head, u32 *phase, u32 size)
{
    if (++*head == size) {
        *head = 0;
        *phase ^= 1u;
    }
}

bool nvme_tcb_inval(const struct nvme_reg_io *io, u32 tag)
{
    io->w32(io->ctx, NVMMU_TCB_INVAL, tag);
    return io->r32(io->ctx, NVMMU_TCB_STAT) == 0;
}

static u32 serr_age_us(u64 stamp, u64 now, u64 tpu)
{
    u64 us;

    if (!stamp)
        return NVME_SERR_NEVER;
    if (stamp >= now)
        return 0;
    us = (now - stamp) / tpu;
    return us >= NVME_SERR_NEVER ? NVME_SERR_NEVER - 1 : (u32)us;
}

void nvme_serr_rec_build(struct nvme_serr_rec *r, const struct nvme_hw_trace *t, u64 now_ticks, u64 ticks_per_us, const u32 ps_now[2])
{
    u64 tpu = ticks_per_us ? ticks_per_us : 1;

    r->op = t->op, r->tag = t->tag;
    r->n_submit = t->n_submit, r->n_reap = t->n_reap, r->n_drain = t->n_drain;
    r->us_op = serr_age_us(t->t_op, now_ticks, tpu);
    r->us_submit = serr_age_us(t->t_submit, now_ticks, tpu);
    r->us_prev_submit = serr_age_us(t->t_prev_submit, now_ticks, tpu);
    r->us_reap = serr_age_us(t->t_reap, now_ticks, tpu);
    r->us_drain = serr_age_us(t->t_drain, now_ticks, tpu);
    r->us_init = serr_age_us(t->t_init, now_ticks, tpu);
    for (u32 i = 0; i < 2; i++)
        r->ps_init[i] = t->ps_init[i], r->ps_now[i] = ps_now[i];
}
