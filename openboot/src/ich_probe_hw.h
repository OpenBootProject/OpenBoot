/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The EL2 half of "monitor ichprobe" (spec 7): one bounded selftest guest per row, the virtual
 * interface programmed around it, every exit path restoring the host's ICH/ICC state. Main-core
 * code like el1_probe.c; the host tests link only the register model and the formatter.
 */

#ifndef ICH_PROBE_HW_H
#define ICH_PROBE_HW_H

#include "types.h"
#include "ich_probe.h" /* struct ich_probe_seen and the row verdict predicates */

/* One row's guest: the stub and the virtual-interface state EL2 installs around it. */
struct ich_probe_run {
    const char *stub;
    u64 x0;     /* the stub's argument: spin ticks, or the precomputed ICC_SGI1R value */
    u64 ich_hcr; /* ICH_HCR_EL2 for the run, En as the row wants it */
    u64 lr0;     /* ICH_LR0_EL2 for the run, 0 for none */
    u64 vm_tmr;  /* VM_TMR_FIQ_ENA_EL2 for the run */
    /* Plan (SMP): set by the caller, published by ich_probe_hw_ready once the guest runs. */
    volatile u32 *ready;
};

/*
 * Non-reentrant (like el1_probe's runs): owns the single global el2_state. Saves DAIF and the
 * host's ICH_HCR/VMCR/AP0R0/AP1R0/LR0-7/ICC_SRE_EL1/ICC_IGRPEN1_EL1, prepares the normal selftest
 * guest, programs the requested HCR/LR0/VM_TMR around it and arms the 10 ms CNTHP bound; the row's
 * FIQ handler runs through el1_probe_set_fiq_handler and is cleared here on every exit. The seen
 * state is captured while En is still on, then the host state goes back.
 */
void ich_probe_hw_run(const struct ich_probe_run *run, struct ich_probe_seen *seen);

/*
 * The EL2 FIQ handler while a row runs, in the spec's dispatch order: IPI status, ICH_MISR when En
 * is set (an EOI cause is folded by dropping LR0), the guest CNTP/CNTV timers, the CNTHP bound.
 * Only the identified source is acknowledged or masked, everything else is counted; past the bound
 * the run returns EL2_RUN_ERR_BOUND.
 */
void ich_probe_hw_fiq(void);

/*
 * The EL2 IRQ handler while a row runs: on the M5, ICH maintenance arrives as a physical IRQ (not
 * a FIQ), so this folds an EOI cause exactly like the FIQ path. A maintenance cause the fold does
 * not clear, or an IRQ the row cannot identify, ends the run at EL2_RUN_ERR_BOUND instead of
 * livelocking it: the CNTHP bound FIQ cannot preempt, PSTATE.F staying masked at EL2.
 */
void ich_probe_hw_irq(void);

/* The selftest HVC 0xE4 target of publishes *ready, the guest is running. */
void ich_probe_hw_ready(void);

#endif
