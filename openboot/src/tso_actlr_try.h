/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * "monitor actlr-try" (TSO_GUEST=1 builds): one transient write-and-restore attempt of the H2
 * cumulative ACTLR mask on the serving main core's EL2 bank, runnable at the hold (the main core
 * serves commands only in DBG_STAGE_MAINLOOP) without a guest. The decision path reuses the pure
 * H2 selectors (el2_guest_cfg.h): the guarded AIDR_EL1 read (S3_1_C0_C0_7) whose fault is a
 * capability refusal (code 1, no write), the capability bits 9/19, the AIDR bit-23 mask selector
 * (0x72 AFP / 0x12 legacy) and the TSO_GUEST_MASK override validation (code 2, no write). The
 * write is XNU's sequence — read the baseline through ACTLR_EL1 at EL2/E2H=1 (the EL2 bank),
 * DSB SY, MSR ACTLR_EL1 = baseline|mask, ISB — then the three actual read-backs (ACTLR_EL1, the
 * explicit SYS_ACTLR_EL2 encoding, ACTLR_EL12) and the baseline restore with DSB/ISB. No selected
 * bit changed is refused=3 and the restore still runs. Nothing persists, nothing sleeps; the
 * whole answer is one stable ACTLR-TRY line (tso_actlr_try_format, pure and host-tested).
 */

#ifndef TSO_ACTLR_TRY_H
#define TSO_ACTLR_TRY_H

#include "el2_guest_cfg.h" /* enum el2_tso_refusal, EL2_TSO_MASK_OVERRIDE */
#include "types.h"

struct tso_actlr_try_result {
    bool aidr_ok; /* the guarded AIDR_EL1 read returned */
    u64 aidr;     /* the AIDR value when aidr_ok, else 0 (never a made-up value) */
    u64 mask;     /* el2_tso_mask_selected's answer; 0 when refused before any write */
    bool baseline_ok;
    u64 baseline; /* the EL2 bank through ACTLR_EL1 at EL2/E2H=1, before the write */
    u64 intended; /* baseline | mask, the value the apply MSR wrote; 0 when no write ran */
    bool wrote;   /* an apply MSR actually ran: a restore must then run */
    bool readback_ok;
    u64 readback; /* the EL2 bank through ACTLR_EL1 after the write */
    bool explicit_ok;
    u64 explicit_readback; /* the EL2 bank through the explicit SYS_ACTLR_EL2 encoding */
    bool el12_ok;
    u64 el12_readback; /* the EL1 bank through ACTLR_EL12 */
    bool restored; /* no write ran, or the post-restore ACTLR_EL1 read-back equals the baseline */
    /* the EL1 bank (ACTLR_EL12), the one a guest at EL1/EL0 with HCR_EL2.TGE=0 runs on: the same write-and-restore, after the EL2 bank's */
    bool el12_wrote;      /* the EL12 write ran (its guarded MSR returned) */
    u64 el12_intended;    /* el12 baseline (el12_readback above, before any EL12 write) | mask */
    bool el12_after_ok;
    u64 el12_after;       /* ACTLR_EL12 read after that write */
    bool el12_restored;   /* no EL12 write ran, or the read after the restore equals the EL12 baseline */
    u32 refused;   /* enum el2_tso_refusal: 0 the write ran and stuck, 1 capability — the AIDR read
                      faulted or bits 9/19 are clear, no write, 2 the TSO_GUEST_MASK override is not
                      a reviewed value for this AIDR class, no write, 3 no selected bit changed — the
                      write ran and the restore still ran */
};

/* One stable line: `ACTLR-TRY aidr=0x.. mask=0x.. baseline=0x.. intended=0x.. readback=0x..
 * explicit_readback=0x.. el12_readback=0x.. restored=0|1 refused=N el12_intended=0x.. el12_after=0x.. el12_restored=0|1`; a field whose read faulted
 * prints `undef`, never a made-up 0. Pure: the host tests pin the exact format. */
u32 tso_actlr_try_format(char *out, u32 max, const struct tso_actlr_try_result *r);

#ifndef DBG_HOST
/* The main-core run behind "monitor actlr-try" (dbg_main.c serves it through the mbox). Runs on
 * the serving main core at EL2/E2H=1, whose EL2 bank the write targets; every read is guarded and
 * the apply/restore use XNU's DSB SY / MSR ACTLR_EL1 / ISB sequence. Formats the line into out
 * and returns 0. */
int tso_actlr_try_run(char *out, u32 max);
#endif

#endif
