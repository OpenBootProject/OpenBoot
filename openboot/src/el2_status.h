/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The status page of the EL2 layer: what the EL2 runtime counts while a guest runs. It lives in
 * struct el2_state (DRAM, write-back); the debug core reads it through the mailbox for
 * `monitor el2` (spec 5.12).
 */

#ifndef EL2_STATUS_H
#define EL2_STATUS_H

#include "types.h"

#define EL2_STATUS_MAGIC             0x5554415453324c45ULL /* "EL2STATU" */
#define EL2_STATUS_HAS_S2_DIAG       1
#define EL2_STATUS_HAS_S2_UNDEF_DIAG 1
#define EL2_STATUS_HAS_S2_ERET_DIAG  1
#define EL2_STATUS_HAS_S2_OPEN_DIAG  1
#define EL2_STATUS_HAS_VBAR_HISTORY 1
#define EL2_STATUS_HAS_VGIC_MMIO 1
#define EL2_STATUS_HAS_VGIC_ICC_FIRST 1
#define EL2_STATUS_HAS_VGIC_LR 1
#define EL2_STATUS_HAS_VGIC_MAINT 1
#define EL2_STATUS_HAS_VGIC_TIMER 1
#define EL2_STATUS_HAS_VGIC_SGI_WFI 1
#define EL2_STATUS_HAS_VGIC_RUNTIME 1
#define EL2_STATUS_HAS_PROXY_STEP 1
#define EL2_STATUS_HAS_S2_SPLIT 1
#define EL2_STATUS_HAS_VCPU 1
#define EL2_STATUS_VCPUS 32 /* >= MAX_CPUS (el2_vcpu.h asserts it) */

/* pmu_enc[] names the trapped register as op0:op1:crn:crm:op2, one nibble each. */
#define EL2_PMU_ENC(op0, op1, crn, crm, op2) (((op0) << 16) | ((op1) << 12) | ((crn) << 8) | ((crm) << 4) | (op2))

/*
 * The guest's own exception state at the latest CNTHP tick, latest value only: the EL1 registers read
 * at EL2 through their _EL12 encodings (E2H=1) and x0..x3 of the frame the tick interrupted. seq goes
 * up after the rest is written, so a changed seq is a new sample; a read that races a tick may mix two.
 */
struct el2_gexc {
    u64 seq;
    u64 esr, elr, far, spsr, vbar, sctlr, tcr, ttbr0;
    u64 x[4];
    /* Tick-sampled instruction words (guarded, best-effort): ttbr1 for the translation context,
     * the word at elr and its predecessor (0 when ELR < 4), and the word at the status page's
     * last_elr. 0 when the stage-1 translation fails or the IPA is outside DRAM. */
    u64 ttbr1, insn, insn_m4, last_insn;
    /* The PC actually interrupted by the tick (the saved frame's ELR), with its instruction word
     * and predecessor — the spin location, where ELR_EL12 above is only the last exception's. */
    u64 pc, pc_insn, pc_insn_m4;
};

/* One BRK-class guest exception, appended in el1_exception: the full exception state, the real
 * vector base and the frame's argument registers. Ordinary PMU UNDEFs never fill the ring. */
/* One synthetic-GIC MMIO access, appended in el2_vgic_handle_dabort for accepted and
 * rejected accesses alike: the in-frame offset, the value (returned for a read, the guest's
 * for a write, 0 for a rejection), the access size and flags. */
struct el2_vgic_mmio_rec {
    u64 off, val;
    u64 elr; /* the guest instruction whose data abort this was */
    u8 size, read, rejected;
    u8 pad[5];
};

struct el2_brk_rec {
    u64 esr, elr, far;
    u64 vec;  /* the vector index the HVC proxy reported */
    u64 vbar; /* s2.vbar at the time: the guest's real vector base */
    u64 sp;
    u64 x0, x1, x2, x3, x30;
};

/* The lower-EL exits of the runtime by vector class (spec 9). */
enum el2_exit_class { EL2_EXIT_SYNC, EL2_EXIT_IRQ, EL2_EXIT_FIQ, EL2_EXIT_SERR, EL2_EXIT_CLASSES };

/* One entry of the last-exit ring: the counter value at the exit, its class, ESR_EL2 for a
 * synchronous exit or an SError (0 for an IRQ or FIQ, whose frame ESR is stale) and the guest PC. */
struct el2_exit_rec {
    u64 t, esr, elr, cls;
};

/* One second of the runtime: the delta of each counter since the previous sample (spec 8 M2, 9).
 * t is CNTPCT_EL0 at the sample, dt the counter ticks since the previous one. */
struct el2_sec_rec {
    u64 t, dt;
    u64 fiq_timer;     /* fiq_cntp + fiq_cntv */
    u64 ppi_inject;    /* vgic_ppi_inject_cntp + vgic_ppi_inject_cntv */
    u64 maint;         /* vgic_maint_eoi + uie + lrenpie + npie */
    u64 lr_fill, lr_refill, irq_ignored, icc_trap; /* icc_trap: vgic_icc_trap */
    u64 exits;         /* lower-EL exits of every class */
    u64 handler_ticks; /* exit_ticks of every class */
};

#define EL2_EXIT_RING 16
#define EL2_SEC_RING  8

struct el2_status {
    u64 magic;
    u32 version, policy;
    u64 ticks, fiq_inject, fiq_done, fiq_spurious, fiq_cntv, fiq_other;
    u64 hvc_psci, hvc_denied, hvc_unknown, pmu_traps, irq_ignored;
    /* Proxy exception path: PMU UNDEFs completed before the real vector, real vectors entered,
     * unexpected stage-2 aborts, and the real VBAR tracked behind the proxy. */
    u64 pmu_emulated, s2_passthrough, s2_other, vbar_tracked;
    u32 pmu_enc[8], pmu_cnt[8];
    u64 last_esr, last_elr, last_far, pcs_addr;
    struct el2_gexc gexc;
    /* Appended diagnostics: entry translation and controls after guest preparation, HPFAR on an abort. */
    u64 s2_entry, s2_at_par, s2_hcr, s2_vtcr, s2_vttbr, s2_l1_desc, last_hpfar;
    /* PMU decoder calls, 0 on success or the reject stage: 1 EL1 ESR, 2 address, 3 instruction. */
    u64 s2_undef_calls, s2_undef_reject, s2_undef_insn;
    u64 s2_eret;
    u64 s2_open_vbar, s2_open_el1_elr;
    u64 s2_vbar_history_pos;
    u64 s2_vbar_history[8];
    /* Synthetic GICD/GICR MMIO at EL2 (spec 5.1): vgic_mmio_last is the in-frame offset of the
     * latest accepted or rejected access. Local ICC accesses are never emulated: the one-shot
     * trace below proves the first one natively, vgic_icc_trap counts only traps that arrive
     * after the one-shot expected none. */
    u64 vgic_mmio_read, vgic_mmio_write, vgic_mmio_reject, vgic_mmio_last, vgic_icc_trap;
    /* One-shot local-ICC trace: vgic_icc_first_esr is the raw ESR of the first EC 0x18 ICC
     * trap consumed after the lazy ICH activation (ISS included); vgic_icc_trap counts ICC
     * traps that arrive after the one-shot fired — 0 while the interface behaves. */
    u64 vgic_icc_first, vgic_icc_first_esr;
    /* Tick re-arms of the PMU vector proxy after a pass-through restored it: each increment is a
     * CNTHP tick that found the launched guest's catch on with the proxy disarmed and armed it
     * again, so the next guest exception routes through EL2 instead of the raw guest vector. */
    u64 s2_rearm;
    /* Bounded ring of the last four BRK-class guest exceptions; brk_total is monotonic, the
     * newest record lives at brk[(brk_total - 1) & 3]. */
    u64 brk_total;
    struct el2_brk_rec brk[4];
    /* Bounded ring of the last eight GIC MMIO accesses (accepted and rejected), with values;
     * vgic_mmio_total is monotonic, the newest record is at ring[(total - 1) & 7]. */
    u64 vgic_mmio_total;
    struct el2_vgic_mmio_rec vgic_mmio_ring[8];
    /* Hardware List Register backend (spec 6.3), counted from the lazy ICH activation on:
     * vgic_lr_fill is the guest entries that loaded at least one LR, vgic_lr_fold the LRs whose
     * interrupt the guest acknowledged or completed (seen at the exit fold), vgic_lr_refill the
     * entries that loaded LRs right after a fold saw such progress. vgic_vmcr is the latest
     * exit-time ICH_VMCR_EL2 (VEOIM is bit 9). */
    u64 vgic_lr_fill, vgic_lr_fold, vgic_lr_refill, vgic_vmcr;
    /* Maintenance service (spec 6.3; a physical EL2 IRQ on the M5). vgic_maint_eoi/uie/lrenpie/npie
     * count the maintenance IRQs whose exit-time ICH_MISR_EL2 reported that cause (a combined MISR
     * counts each of its causes); vgic_maint_eoicount sums the ICH_HCR_EL2.EOIcount folded at the
     * exits (EOIs of interrupts that held no LR). vgic_maint_unknown counts the maintenance IRQs
     * the service could not account for, an unknown MISR cause or a MISR still set after the
     * previous entry's refill, and vgic_maint_unknown_misr is the latest such MISR.
     * irq_unknown_streak_max is the longest run of physical IRQs that were not expected
     * maintenance with no synchronous exit between them (EL2 is fatal at VGIC_IRQ_STREAK_BOUND);
     * each of them also counts in irq_ignored. vgic_icc_unexp_esr is the raw ESR of the latest
     * ICC trap counted in vgic_icc_trap. */
    u64 vgic_maint_eoi, vgic_maint_eoicount, vgic_maint_npie, vgic_maint_lrenpie, vgic_maint_uie;
    u64 vgic_maint_unknown, vgic_maint_unknown_misr, irq_unknown_streak_max, vgic_icc_unexp_esr;
    /* The guest timers as vGIC PPIs (spec 6.5), from the first Windows GIC access on: fiq_cntp
     * counts CNTP FIQs (fiq_cntv the CNTV ones), vgic_ppi_inject_cntp/cntv the resamples that
     * raised PPI 30/27 from low to high. vgic_isenabler0 is the model's GICR_ISENABLER0 after the
     * guest's latest GIC write: the PPIs Windows enabled (the model keeps no SGI enable bits). */
    u64 fiq_cntp, vgic_ppi_inject_cntp, vgic_ppi_inject_cntv, vgic_isenabler0;
    /* Trapped ICC_SGI1R_EL1 writes (spec 6.4), never counted in vgic_icc_trap: vgic_sgi_trap is
     * all of them, vgic_sgi_self those that targeted the vCPU itself, vgic_sgi_remote_reject those
     * that named a PE the one-vCPU VM does not have. Guest WFI under HCR_EL2.TWI (spec 12.1):
     * wfi_traps counts them, wfi_waiting_now is the vCPU's wfi_waiting state, 1 while EL2 holds
     * the vCPU in a WFI until it has a virtual interrupt. */
    u64 vgic_sgi_trap, vgic_sgi_self, vgic_sgi_remote_reject, wfi_traps, wfi_waiting_now;
    /* Runtime instrumentation (spec 9). cntfrq is CNTFRQ_EL0 as EL2 read it at the guest
     * preparation; every duration below is in ticks of that frequency. exit_count counts the
     * lower-EL exits by vector class and exit_ec the synchronous ones by ESR_EL2.EC. exit_ticks
     * is the time between the world switch's exit and entry hooks (the guest held at EL2: fold,
     * handler, refill) summed per class, exit_ticks_max the longest single one; a WFI wait is not
     * handler time and is summed in wfi_ticks instead. exit_ring holds the last sixteen exits
     * except FIQs (a stalled guest takes a tick FIQ every 10 ms and would wash it out), newest at
     * exit_ring[(exit_ring_total - 1) & 15]; sec the last eight one-second delta samples written
     * by the CNTHP tick, newest at sec[(sec_total - 1) & 7]. */
    u64 cntfrq;
    u64 exit_count[EL2_EXIT_CLASSES];
    u32 exit_ec[64];
    u64 exit_ticks[EL2_EXIT_CLASSES], exit_ticks_max[EL2_EXIT_CLASSES];
    u64 wfi_ticks;
    u64 exit_ring_total;
    struct el2_exit_rec exit_ring[EL2_EXIT_RING];
    u64 sec_total;
    struct el2_sec_rec sec[EL2_SEC_RING];
    /* A non-PMU exception the PMU vector proxy passes to the guest's real vector: proxy_displaced
     * counts those EL2 entered past the vector's first word, which it performed itself, with the
     * proxy left armed; proxy_restore_fallback those whose first word it could not perform, which
     * restored the original vectors until the next tick re-armed them (s2_rearm). */
    u64 proxy_displaced, proxy_restore_fallback;
    /* The guest map's answer to faults (el2_s2_react): s2_splits counts the 2 MiB blocks an address
     * size fault split into pages, s2_split_retry the translation faults on a valid descriptor that
     * were retried, s2_pool_tables the tables the split pool holds (the static ones and the extra ones),
     * s2_pool_used the tables taken so far (the pool's high-water mark: it never gives one back). The latest
     * fatal stage-2 reaction, as an enum el2_s2_reaction value, with its ipa: s2_fatal_kind 0 for none. */
    u64 s2_splits, s2_split_retry, s2_pool_tables, s2_pool_used, s2_fatal_kind, s2_fatal_ipa;
    /* This vCPU's own numbers (the four are adjacent, `monitor el2` reads them as one block): its cpu index, the splits it took
     * itself (s2_splits above is the VM total, published in vCPU0's page) and the IPA and ESR of the latest one. */
    u64 vcpu_idx, vsplits, split_ipa, split_esr;
    /* In vCPU0's page only (the one the mailbox names): the address of every vCPU's status page by cpu index, 0 for a core with
     * no vCPU, so the monitor reaches each vCPU's numbers from the one address it has. */
    u64 vcpu_status[EL2_STATUS_VCPUS];
    /* PMU reads the sync vector completed before the frame save (el2_guest_sync_fast): not in exit_sync, nor in pmu_emulated */
    u64 pmu_fast;
    /* Guest exceptions the sync vector forwarded to the guest's own vector without a frame save (the proxy HVC of a sync slot, el2_guest_sync_fast); in none of
     * the exit counters, nor in proxy_displaced. fast_forced: the times the time bound sent a fast-path candidate down the slow path. */
    u64 sync_fast, fast_forced;
    /* ERETs of the guest that the sync vector completed (ELR_EL12 and SPSR_EL12 into ELR_EL2 and SPSR_EL2) while the proxy was armed: not in exit_ec_0x1a, nor in s2_eret */
    u64 eret_fast;
};

#endif
