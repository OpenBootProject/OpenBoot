/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The H2a D0 probe (REPORT.md section 4 step 1, design passed by H2-REVIEW-2): before any guest launch, one
 * read-only row per physical core — MIDR_EL1, MPIDR_EL1, the full AIDR_EL1 (bits 9/19/23 are judged from it),
 * ACTLR_EL2 (the explicit S3_4_C1_C0_1 encoding), the EL2 bank through ACTLR_EL1 at EL2/E2H=1, and the EL1 bank
 * through ACTLR_EL12. The main core runs the row function on itself and every alive non-reserved secondary
 * (smp_call4 + smp_wait, like mitigations_perform); the debug core's own row it reads itself
 * (dbg_tsoh2a_own_row, dbg_core.c) and prints first, so a complete run shows all 18 TSO-H2A cpu= lines.
 * Nothing is written and nothing sleeps; a core that never ran prints "absent". The command is refused once
 * the EL2 layer is resident (a guest launch has run).
 */

#ifndef TSO_H2A_H
#define TSO_H2A_H

#include "smp_asm.h" /* MAX_CPUS */
#include "types.h"

enum tso_h2a_reg {
    TSO_H2A_R_HCR,        /* HCR_EL2: the line prints its bit 34 as e2h=, the bank-semantics label */
    TSO_H2A_R_MIDR,
    TSO_H2A_R_MPIDR,
    TSO_H2A_R_AIDR,
    TSO_H2A_R_ACTLR_EL2,  /* the explicit EL2 encoding: the EL2 bank on every core, whatever e2h= says */
    TSO_H2A_R_ACTLR_EL1,  /* the EL2 bank only where e2h=1; where e2h=0 this is NOT an EL2-bank measurement */
    TSO_H2A_R_ACTLR_EL12, /* the EL1 bank; UNDEF (prints undef) where e2h=0 */
    TSO_H2A_NREGS
};

#define TSO_H2A_F(reg) BIT(TSO_H2A_R_##reg)
#define TSO_H2A_F_ALL                                                                                              \
    (TSO_H2A_F(HCR) | TSO_H2A_F(MIDR) | TSO_H2A_F(MPIDR) | TSO_H2A_F(AIDR) | TSO_H2A_F(ACTLR_EL2) |                \
     TSO_H2A_F(ACTLR_EL1) | TSO_H2A_F(ACTLR_EL12))

enum { TSO_H2A_UNUSED, TSO_H2A_EXPECTED, TSO_H2A_DONE };

struct tso_h2a_row {
    u64 val[TSO_H2A_NREGS]; /* TSO_H2A_R_* order; a guarded read that faulted leaves its bit in valid clear */
    u64 valid;              /* TSO_H2A_F_*: which val[] entries a guarded read returned */
    u32 state;              /* TSO_H2A_UNUSED / EXPECTED (a valid core, its row not back yet) / DONE */
    u32 pad;
};

static inline const char *tso_h2a_reg_name(u32 i)
{
    static const char *const n[TSO_H2A_NREGS] = {"hcr", "midr", "mpidr", "aidr", "actlr_el2", "actlr_el1",
                                                 "actlr_el12"};

    return i < TSO_H2A_NREGS ? n[i] : "?";
}

/* The main core fills tso_h2a_rows for the boot core and every alive non-reserved secondary and formats the
 * one-line status the mbox answer carries; ret[0] of the answer is tso_h2a_rows_addr(). The caller refuses
 * when the EL2 layer is resident. */
int tso_h2a_run(char *out, u32 max);
u64 tso_h2a_rows_addr(void);

/* The debug core fills its own row with seven guarded MRS at EL2 (dbg_core.c; a canned fake in host tests). */
void dbg_tsoh2a_own_row(struct tso_h2a_row *row);

#endif
