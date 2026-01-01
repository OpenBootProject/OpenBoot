/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The constants of the PMU fast path in the EL2 sync vector (el2_guest_asm.S, el2_guest_sync_fast) and of its C reference model
 * (el2_pmu_fast_decode in el2_guest_cfg.c, tested against el2_insn_pmu_emulate for every encoding). Only #defines: the assembly includes
 * this file. A value that has a C twin is pinned to it by a _Static_assert in el2_guest_cfg.c or el2_guest.c.
 */

#ifndef EL2_PMU_FAST_H
#define EL2_PMU_FAST_H

/* ESR_EL2 >> 16 of an HVC (EC 0x16, IL 1, ISS bits 24:16 zero), and the first immediate of the proxy vectors (_el1_vectors_start) */
#define EL2_PMU_FAST_ESR_HVC_HI 0x5A00
#define EL2_PMU_FAST_HVC_BASE   0x10
/* insn bits 31:20 of MRS/MSR (register) with the L bit (21) set: 0xD51 | 2 */
#define EL2_PMU_FAST_MOVE_HI12 0xD53
/* insn bits 19:12 = o0 | op1 | CRn of the three PMU groups: op1 3 CRn 9 (CRm 12..14), op1 0 CRn 9 (CRm 14, op2 1/2/6), op1 3 CRn 14 (CRm >= 8) */
#define EL2_PMU_FAST_KEY_PMU_EL0   0xB9
#define EL2_PMU_FAST_KEY_PMU_EL1   0x89
#define EL2_PMU_FAST_KEY_PMEV      0xBE
/* what a read of PMCR_EL0 returns (LC | LP) */
#define EL2_PMU_FAST_PMCR 0xC0
/* the guest IPA window the assembly of the fast path compares against (movz #hi, lsl #32): the M5 Pro's DRAM window. A boot whose DRAM window
 * (EL2_S2_DRAM_BASE/END, derived at run time) is another one keeps the slow path (el2_pmu_fast_window_ok). */
#define EL2_PMU_FAST_DRAM_BASE_HI 0x100
#define EL2_PMU_FAST_DRAM_END_HI  0x10C

/* ESR_EL12.EC of a guest breakpoint: it keeps the slow path, which records it (el1_exception) */
#define EL2_FAST_EC_BRK 0x3c
/* ESR_EL2.EC of a trapped ERET (HFGITR_EL2.ERET) */
#define EL2_FAST_EC_ERET 0x1a

/*
 * The proxy table the bounce reads (struct el2_fast_vectors, el2_guest_cfg.h; the offsets are _Static_assert-ed in el2_guest.c): an on word, the
 * guest's VBAR, and for each of the four sync slots (HVC immediate - EL2_PMU_FAST_HVC_BASE = 0, 4, 8, 12, so the record is 4x that) the PC the guest
 * resumes at after its displaced first word, the kind of that word and its operand.
 */
#define EL2_FV_VBAR         8
#define EL2_FV_SLOT         16
#define EL2_FV_SLOT_PC      0
#define EL2_FV_SLOT_KIND    8
#define EL2_FV_SLOT_ARG     12
#define EL2_FAST_KIND_MRS   1 /* mrs Xarg, sp_el0 */
#define EL2_FAST_KIND_SUB   2 /* sub sp, sp, #arg */
#define EL2_FAST_KIND_B     3 /* b: the PC is the target */

#endif
