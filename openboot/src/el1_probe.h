/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * "monitor el1probe" (main core): small stubs run as the EL1 guest under the EL2 layer, one row
 * each with what EL2 saw (spec 5.12).
 */

#ifndef EL1_PROBE_H
#define EL1_PROBE_H

#include "types.h"

enum el1_probe_result { EL1PROBE_OK, EL1PROBE_FAIL, EL1PROBE_UNDEF };

struct el1_probe_row {
    const char *name;
    enum el1_probe_result result;
    char detail[80]; /* "" for none */
};

/*
 * X(function, name), every row in the order it runs. The first three read the registers the EL1
 * guest will meet before anything runs; reset-hvc is last and destructive: it runs only for
 * `el1probe reset`.
 */
#define EL1_PROBE_ROWS(X)                                                                          \
    X(cnthctl_live, "cnthctl-live")                                                                \
    X(hacr_live, "hacr-live")                                                                      \
    X(sprr_config_el1, "sprr-config-el1")                                                          \
    X(selftest_return, "selftest-return")                                                          \
    X(sprr_config_guest, "sprr-config-guest")                                                      \
    X(el2_sctlr_kept, "el2-sctlr-kept")                                                            \
    X(cntpct_trap_0, "cntpct-trap-0")                                                              \
    X(cntpct_0xf03, "cntpct-0xf03")                                                                \
    X(midr_mpidr, "midr-mpidr")                                                                    \
    X(vmtmr_0x5, "vmtmr-0x5")                                                                      \
    X(fmo0_cntv, "fmo0-cntv")                                                                      \
    X(cnthp_under_guest, "cnthp-under-guest")                                                      \
    X(hacr_0_pmccntr, "hacr-0-pmccntr")                                                            \
    X(hacr_56_pmccntr, "hacr-56-pmccntr")                                                          \
    X(hacr_56_pmcr_w, "hacr-56-pmcr-w")                                                            \
    X(hacr_57_pmccntr, "hacr-57-pmccntr")                                                          \
    X(hacr_msr, "hacr-msr")                                                                        \
    X(s2_pmu, "s2-pmu")                                                                            \
    X(wfi_ret, "wfi-ret")                                                                          \
    X(reset_hvc, "reset-hvc")

#define EL1_PROBE_COUNT(fn, name) +1
#define EL1_PROBE_NROWS           (0 EL1_PROBE_ROWS(EL1_PROBE_COUNT))

extern const char *const el1_probe_rows[EL1_PROBE_NROWS];

/* How many rows `el1probe` runs: all of them with `reset`, else all but the last. */
u32 el1_probe_nrun(bool reset);

/*
 * Writes the rows, joined by '\n' with none at the end, as `name RESULT detail` to buf (max bytes
 * with the NUL; the rest is dropped). Returns the text length.
 */
u32 el1_probe_format(char *buf, u32 max, const struct el1_probe_row *rows, u32 n);

/*
 * The sprr-config-el1 row: entry= is the register as OpenBoot was entered, now= the live one,
 * either as UNDEF when that read faulted; the row is UNDEF only when both did.
 */
void el1_probe_sprr_row(struct el1_probe_row *row, bool entry_ok, u64 entry, bool now_ok, u64 now);

/*
 * The sprr-config-guest row: before= and after= are the register as EL2 reads it either side of
 * el2_guest_prepare's write of 0, el1= what the guest reads, each as UNDEF when that read faulted.
 * The row is UNDEF when the guest's read did.
 */
void el1_probe_sprr_guest_row(struct el1_probe_row *row, bool before_ok, u64 before, bool after_ok,
                              u64 after, bool el1_ok, u64 el1);

/* main() calls this before gxf_init rewrites SPRR_CONFIG_EL1, so the row can show the entry value. */
void el1_probe_capture_entry(void);

/*
 * Runs the rows el1_probe_nrun(reset) names on the main core and formats them into out. -1 when a
 * row failed, else 0. With reset the last row resets the machine and never answers.
 */
int el1_probe_run(char *out, u32 max, bool reset);

/*
 * "el1probe hacr": which HACR_EL2 bits take a write on this core, at EL2 with the host HCR_EL2 and
 * again with the guest's loaded, and whether a bit in 40..63 that does makes the PMU registers trap
 * to EL2 when an EL1 guest reads them. Every access is guarded: an UNDEF is reported, never fatal.
 */
#define EL1_HACR_SPTM_41F 0x041f000000000000ULL /* the two values SPTM writes for its guests */
#define EL1_HACR_SPTM_61F 0x061f000061002000ULL
#define EL1_HACR_CANDIDATES (~0ULL) /* every sticky bit: on T6050 only bits 16 and 25 stick (hacr probe 2026-11-07) */

struct el1_hacr_map {
    u64 sticky;   /* bit n set: a write of BIT(n) read back with bit n set */
    u64 stray;    /* bits that read back set while another single bit was written */
    u64 undef;    /* bit n set: the write of BIT(n) or the read after it UNDEFed */
    u64 ones, sptm41f, sptm61f; /* the read back after each of the three values */
    bool ones_ok, sptm41f_ok, sptm61f_ok; /* false: the access UNDEFed */
};

/* What one EL1 PMU access did with HACR_EL2 set to one bit. */
enum el1_hacr_pmu_kind { HACR_PMU_NONE, HACR_PMU_TRAP, HACR_PMU_UNDEF, HACR_PMU_OTHER };

struct el1_hacr_pmu {
    enum el1_hacr_pmu_kind kind;
    u32 ec, iss; /* TRAP: EC and ISS of the ESR_EL2 taken; OTHER: of the last ESR */
    u64 err;     /* OTHER: the code the run ended with */
};

/*
 * Fills m from the register behind access: for each single bit, a write of the bit and a read
 * back, then all ones and the two SPTM values. access(w, &back) writes w, isb, reads the register
 * back into *back and returns true, or returns false when it UNDEFed. Does not restore the
 * register.
 */
void el1_probe_hacr_map(struct el1_hacr_map *m, bool (*access)(u64 w, u64 *back));

/* `hacr-bits <ctx> sticky=0x.. ones=0x.. sptm41f=0x.. sptm61f=0x..`, UNDEF for a value that UNDEFed,
 * then undef=/stray= when set. Appended to buf at len after a '\n' (none when len is 0). */
u32 el1_probe_hacr_format_map(char *buf, u32 max, u32 len, const char *ctx,
                              const struct el1_hacr_map *m);

/* `hacr-pmu bitN: ccntr <outcome> / pmcr <outcome>`, appended like the map line. */
u32 el1_probe_hacr_format_pmu(char *buf, u32 max, u32 len, u32 bit, const struct el1_hacr_pmu *ccntr,
                              const struct el1_hacr_pmu *pmcr);

/* MDCR_EL2 bits the same EL1 PMU runs are repeated with, HACR_EL2 at its saved value. */
#define EL1_MDCR_TPMCR BIT(5)
#define EL1_MDCR_TPM   BIT(6)

/* `mdcr-pmu <ctx>: ccntr <outcome> / pmcr <outcome>` (ctx "tpm" or "tpm+tpmcr"), appended like the
 * map line. */
u32 el1_probe_hacr_format_mdcr(char *buf, u32 max, u32 len, const char *ctx,
                               const struct el1_hacr_pmu *ccntr, const struct el1_hacr_pmu *pmcr);

/*
 * The whole reply: the host and guest map lines, the two mdcr-pmu lines (mdcr runs the EL1 PMU
 * stubs once with EL1_MDCR_TPM and once with EL1_MDCR_TPM | EL1_MDCR_TPMCR), then for each bit that
 * stuck in either map one hacr-pmu line from pmu (the EL1 runs). A line is only started with room
 * left; when the reply is full it ends with a `hacr-pmu stopped before bitN` line instead of
 * losing the bits silently.
 */
u32 el1_probe_hacr_report(char *buf, u32 max, const struct el1_hacr_map *host,
                          const struct el1_hacr_map *guest,
                          void (*mdcr)(u64 bits, struct el1_hacr_pmu *ccntr, struct el1_hacr_pmu *pmcr),
                          void (*pmu)(u32 bit, struct el1_hacr_pmu *ccntr, struct el1_hacr_pmu *pmcr));

/* Runs `el1probe hacr` on the main core. */
int el1_probe_hacr(char *out, u32 max);

/*
 * The EL2 FIQ handler while a row runs (el2_guest_fiq): counts the timer that fired, masks it and
 * resumes the guest; past the row's bound it returns to the row instead.
 */
void el1_probe_fiq(void);

/*
 * The selftest FIQ handler selector: fn replaces el1_probe_fiq while an ICH probe row runs
 * (ich_probe_hw_fiq), NULL puts the stock handler back. Main-core only, like the rows.
 */
void el1_probe_set_fiq_handler(void (*fn)(void));

/* The same for the selftest IRQ path: the M5 delivers ICH maintenance as a physical IRQ to EL2,
 * which the ICH probe must fold instead of counting and dropping. While a selftest row runs its
 * physical IRQs go to the selected hook and are not counted in el2_status.irq_ignored — that
 * counter is the production (non-selftest) path only. */
void el1_probe_set_irq_handler(void (*fn)(void));
void el1_probe_irq(void);

#endif
