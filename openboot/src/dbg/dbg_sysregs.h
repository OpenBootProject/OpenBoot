/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The "sysregs" reply (main core): the registers of the Windows-boot hardware probe list read with
 * MRS at EL2, one line each. A read that faults prints UNDEF; nothing is written.
 */

#ifndef DBG_SYSREGS_H
#define DBG_SYSREGS_H

#include "types.h"

struct dbg_sysreg_field {
    const char *name; /* NULL: unused */
    u8 lsb, width;
};

struct dbg_sysreg {
    const char *name, *enc;
    u64 (*read)(void); /* one MRS */
    struct dbg_sysreg_field field[2];
};

#define SR_FLD(name, lsb, width) {name, lsb, width}
#define SR_NONE                  {0}

/* X(name, encoding, field, field), every register of the list. dbg_main.c turns it into the MRS readers. */
#define DBG_SYSREGS(X)                                                                             \
    X("CurrentEL", s3_0_c4_c2_2, SR_NONE, SR_NONE)                                                 \
    X("MIDR_EL1", s3_0_c0_c0_0, SR_NONE, SR_NONE)                                                  \
    X("MPIDR_EL1", s3_0_c0_c0_5, SR_NONE, SR_NONE)                                                 \
    X("ID_AA64PFR0_EL1", s3_0_c0_c4_0, SR_FLD("GIC", 24, 4), SR_NONE)                              \
    X("ID_AA64PFR1_EL1", s3_0_c0_c4_1, SR_NONE, SR_NONE)                                           \
    X("ID_AA64DFR0_EL1", s3_0_c0_c5_0, SR_FLD("PMUVer", 8, 4), SR_NONE)                            \
    X("ID_AA64MMFR0_EL1", s3_0_c0_c7_0, SR_NONE, SR_NONE)                                          \
    X("ID_AA64MMFR1_EL1", s3_0_c0_c7_1, SR_FLD("VH", 8, 4), SR_NONE)                               \
    X("ID_AA64MMFR2_EL1", s3_0_c0_c7_2, SR_NONE, SR_NONE)                                          \
    X("ID_AA64ISAR0_EL1", s3_0_c0_c6_0, SR_NONE, SR_NONE)                                          \
    X("ID_AA64ISAR1_EL1", s3_0_c0_c6_1, SR_NONE, SR_NONE)                                          \
    X("ID_AA64ISAR2_EL1", s3_0_c0_c6_2, SR_NONE, SR_NONE)                                          \
    X("HCR_EL2", s3_4_c1_c1_0, SR_FLD("E2H", 34, 1), SR_FLD("TGE", 27, 1))                         \
    X("CNTHCTL_EL2", s3_4_c14_c1_0, SR_NONE, SR_NONE)                                              \
    X("CNTVOFF_EL2", s3_4_c14_c0_3, SR_NONE, SR_NONE)                                              \
    X("HACR_EL2", s3_4_c1_c1_7, SR_NONE, SR_NONE)                                                  \
    X("ICH_VTR_EL2", s3_4_c12_c11_1, SR_FLD("ListRegs", 0, 5), SR_NONE)                            \
    X("ICH_HCR_EL2", s3_4_c12_c11_0, SR_NONE, SR_NONE)                                             \
    X("ICC_SRE_EL2", s3_4_c12_c9_5, SR_NONE, SR_NONE)                                              \
    X("ICC_SRE_EL1", s3_0_c12_c12_5, SR_NONE, SR_NONE)                                             \
    X("VM_TMR_FIQ_ENA_EL2", s3_5_c15_c1_3, SR_NONE, SR_NONE)                                       \
    X("IPI_SR_EL1", s3_5_c15_c1_1, SR_NONE, SR_NONE)                                               \
    X("IMPDEF", s3_4_c15_c10_4, SR_NONE, SR_NONE)                                                  \
    X("IMPDEF", s3_1_c15_c7_4, SR_NONE, SR_NONE)                                                   \
    X("IMPDEF", s3_5_c15_c6_2, SR_NONE, SR_NONE)                                                   \
    X("CYC_OVRD_EL1", s3_0_c15_c5_0, SR_NONE, SR_NONE)

/*
 * One call of read under a silent skip guard (exc_guard): false when an instruction in it faulted
 * (the faulting MRS or MSR is skipped by exc_sync and counted in exc_count), else true and *val is
 * what read returned.
 */
bool dbg_sysreg_read_guarded(u64 (*read)(void), u64 *val);

/*
 * Reads each register of t[0..n) under a silent skip guard (exc_guard) and writes the lines, joined
 * by '\n' with none at the end, to buf (max bytes with the NUL; the rest is dropped). Returns the
 * text length.
 */
u32 dbg_sysregs_format(char *buf, u32 max, const struct dbg_sysreg *t, u32 n);

#endif
