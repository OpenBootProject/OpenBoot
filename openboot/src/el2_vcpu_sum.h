/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The per-vCPU summary rows `monitor el2cpus` prints. EL2 keeps one row per guest vCPU in an array in the main image's .bss (el2_vcpu_sums,
 * address and length in the debug mailbox), written by the vCPU's own core and read by the debug core without any lock: a row is a
 * seqlock, so the reader never needs a lock the guest side could hold. Shared by the main image and the debug core, so it holds only
 * the layout and static inline helpers (like input_status.h).
 *
 * Writer (one core per row, the vCPU's own, never a CPU_ON caller: the target may still be in its CPU_OFF tail): seq odd,
 * release barrier, the fields, release store of seq + 1 (even). Reader: seq (even), the copy, seq again; a row is shown only when the two
 * reads are equal and even. A row that was never written has seq 0 and is shown as it stands.
 */

#ifndef EL2_VCPU_SUM_H
#define EL2_VCPU_SUM_H

#include "types.h"

/* state, the values of enum el2_vcpu_run (el2_vcpu.h asserts the match) */
enum { EL2_SUM_OFF, EL2_SUM_ON_PENDING, EL2_SUM_ON, EL2_SUM_WFI, EL2_SUM_PARKED };

struct el2_vcpu_sum {
    u64 mpidr, ticks, exits, wfi, sgi_tx, sgi_rx, splits, psci_on, last_esr;
    u32 cpu, state, seq, pad;
    u64 split_ipa, split_esr; /* the IPA and ESR of this vCPU's latest stage-2 split (gates G2-G4), 0 until it took one */
    /* G3 diagnostics, per vCPU (all written by the vCPU's own core): SGIs loaded into an LR as pending and SGIs the guest acknowledged;
     * CNTV PPI rises injected; maintenance IRQs serviced; MMIO writes to the vGIC and the model's GICR_ISENABLER0; the guest PC and
     * ELR_EL12 sampled at the latest tick; WFI evaluations woken by the doorbell hint and ones that found the model pending. */
    u64 sgi_lr, sgi_taken, ppi_cntv, maint, mmio_w, isenabler0, gpc, gelr, hint_wakes, pend_wakes;
    /* Appended so every pre-existing seqlock field keeps its offset: intended/read-back ACTLR (the EL1-bank shadow
     * and its ACTLR_EL12 read-back), raw last write, MRS/MSR counts. */
    u64 actlr, actlr_last_write, actlr_reads, actlr_writes, actlr_readback;
    /* TSO_GUEST H2, appended likewise: the vCPU's AIDR, the selected cumulative mask, the EL2-bank intended value
     * and its ACTLR_EL1-name read-back, the explicit SYS_ACTLR_EL2 read-back (REPORT H2-3's third actual read-back,
     * distinct from the intended value), and the refusal code (enum el2_tso_refusal: 0 ok, 1 AIDR capability absent,
     * 2 mask override mismatched, 3 no selected bit stuck — the queue gate: stop before the litmus). */
    u64 aidr, actlr_mask, actlr_el2, actlr_el2_readback, actlr_el2_explicit_readback, actlr_refused;
};

static inline const char *el2_vcpu_sum_state_name(u32 s)
{
    static const char *const n[] = {"OFF", "ON_PENDING", "ON", "WFI", "PARKED"};
    return s < sizeof(n) / sizeof(n[0]) ? n[s] : "?";
}

/* A reader's two seq reads: stable if equal and even. */
static inline bool el2_vcpu_sum_stable(u32 seq_before, u32 seq_after)
{
    return seq_before == seq_after && !(seq_before & 1);
}

/* The writer: replaces *dst with *src (src->seq is ignored). */
static inline void el2_vcpu_sum_write(struct el2_vcpu_sum *dst, const struct el2_vcpu_sum *src)
{
    volatile struct el2_vcpu_sum *d = dst;
    u32 seq = d->seq;

    d->seq = seq + 1;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    d->mpidr = src->mpidr;
    d->ticks = src->ticks;
    d->exits = src->exits;
    d->wfi = src->wfi;
    d->sgi_tx = src->sgi_tx;
    d->sgi_rx = src->sgi_rx;
    d->splits = src->splits;
    d->psci_on = src->psci_on;
    d->last_esr = src->last_esr;
    d->cpu = src->cpu;
    d->state = src->state;
    d->split_ipa = src->split_ipa;
    d->split_esr = src->split_esr;
    d->sgi_lr = src->sgi_lr;
    d->sgi_taken = src->sgi_taken;
    d->ppi_cntv = src->ppi_cntv;
    d->maint = src->maint;
    d->mmio_w = src->mmio_w;
    d->isenabler0 = src->isenabler0;
    d->gpc = src->gpc;
    d->gelr = src->gelr;
    d->hint_wakes = src->hint_wakes;
    d->pend_wakes = src->pend_wakes;
    d->actlr = src->actlr;
    d->actlr_last_write = src->actlr_last_write;
    d->actlr_reads = src->actlr_reads;
    d->actlr_writes = src->actlr_writes;
    d->actlr_readback = src->actlr_readback;
    d->aidr = src->aidr;
    d->actlr_mask = src->actlr_mask;
    d->actlr_el2 = src->actlr_el2;
    d->actlr_el2_readback = src->actlr_el2_readback;
    d->actlr_el2_explicit_readback = src->actlr_el2_explicit_readback;
    d->actlr_refused = src->actlr_refused;
    __atomic_store_n(&dst->seq, seq + 2, __ATOMIC_RELEASE);
}

#endif
