/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The per-vCPU register block `monitor el2regs` prints (G3 diagnostics). Same publication discipline as the el2cpus rows (el2_vcpu_sum.h):
 * one block per cpu index in the main image's .bss (el2_vcpu_regs_rows, address in the debug mailbox next to the el2cpus rows), written by
 * the vCPU's own core at its tick, read by the debug core with no lock. A block is a seqlock: seq odd, release barrier, the words, release
 * store of seq + 1. Reader: seq (even), the copy, seq again; shown only when both reads are equal and even. Nothing is printed by EL2 and
 * nothing is held: the array lives as long as the image.
 */

#ifndef EL2_VCPU_REGS_H
#define EL2_VCPU_REGS_H

#include "types.h"

#define EL2_REGS_LRS  8
#define EL2_REGS_RING 8

struct el2_vcpu_regs {
    u32 seq, cpu;
    /* EL2 control state this core runs the vCPU with, read back at the tick */
    u64 hcr, vttbr, vtcr, cnthctl, cntvoff, vm_tmr_fiq_ena;
    u64 vpidr, vmpidr;     /* what the guest reads as MIDR/MPIDR */
    u64 midr, mpidr;       /* what the core itself reads */
    u64 ich_hcr, ich_vmcr; /* the shadow the entry writes */
    u64 fill_lr[EL2_REGS_LRS], fold_lr[EL2_REGS_LRS]; /* the LRs the latest fill wrote, and the latest fold read back */
    /* the model's per-vCPU SGI state, under the vGIC lock at the sample */
    u64 sgi_pending, sgi_active, sgi_loaded, sgi_repend, sgi_kept, sgi_lr, sgi_taken;
    /* the guest at the tick */
    u64 gpc, gspsr, gsctlr, gtcr, gttbr1, cntv_ctl, cntv_cval, cntvct, cntkctl;
    /* the SGI rings of the model (vgic.h vgic_sgi_rec: meta, time), the counts of all events, newest at (n - 1) % EL2_REGS_RING */
    u64 tx_n, fold_n;
    u64 tx[EL2_REGS_RING][2], fold[EL2_REGS_RING][2];
};

#define EL2_REGS_WORDS ((sizeof(struct el2_vcpu_regs) - 8) / 8)

static inline bool el2_vcpu_regs_stable(u32 before, u32 after)
{
    return before == after && !(before & 1);
}

/* The writer: replaces *dst with *src (src->seq is ignored). */
static inline void el2_vcpu_regs_write(struct el2_vcpu_regs *dst, const struct el2_vcpu_regs *src)
{
    volatile struct el2_vcpu_regs *d = dst;
    volatile u64 *dw = (volatile u64 *)((u8 *)dst + 8);
    const u64 *sw = (const u64 *)((const u8 *)src + 8);
    u32 seq = d->seq;

    d->seq = seq + 1;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    d->cpu = src->cpu;
    for (u32 i = 0; i < EL2_REGS_WORDS; i++)
        dw[i] = sw[i];
    __atomic_store_n(&dst->seq, seq + 2, __ATOMIC_RELEASE);
}

#endif
