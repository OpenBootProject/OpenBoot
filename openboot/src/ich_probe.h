/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * "monitor ichprobe" (main core): the P0 hardware gate for the M5 Pro virtual GIC (spec 7). One
 * row per probe, each with the raw evidence in a long detail (spec 12.3); the pure register model
 * and the formatter are host-testable, the hardware rows arrive with the EL2 harness.
 */

#ifndef ICH_PROBE_H
#define ICH_PROBE_H

#include "types.h"
#include "el1_probe.h" /* enum el1_probe_result */

struct ich_probe_row {
    const char *name;
    enum el1_probe_result result;
    char detail[256]; /* "" for none; long enough for raw hcr/misr/lr dumps and the smp rows with splits/retry */
};

/* What a run and its FIQs left behind, raw evidence for the rows and the SMP verdicts; the pure
 * predicates below are host-tested over it. */
struct ich_probe_seen {
    u64 ret;                    /* el2_guest_run's answer */
    u64 esr, elr;               /* the last EL2 entry's syndrome and address */
    u64 lr0_pre, lr0_post;      /* ICH_LR0_EL2 either side of the guest */
    u64 hcr, misr, elrsr, vmcr; /* the virtual interface after the run, En still on */
    u64 ipi_sr;                 /* IPI status after the run */
    u64 fiq_class;              /* s3_1_c15_c0_5, read after the run when a timer FIQ fired */
    bool fiq_class_ok;          /* false: the class-register read UNDEFed (raw evidence too) */
    u32 cntp, cntv, cnthp, maint, ipi, other;
};

/*
 * X(function, name), every row in the order it runs: the HCR read/write, one pending Group-1 LR
 * through IAR1/EOIR1 with the maintenance evidence, the PMR/VMCR view, a self-targeted SGI1R, the
 * TALL1 trap fallback, and the CNTP FIQ routing (spec 7 items 1-7).
 */
#define ICH_PROBE_ROWS(X)                                                                          \
    X(ich_hcr_rw, "ich-hcr-rw")                                                                    \
    X(ich_lr_iar, "ich-lr-iar")                                                                    \
    X(ich_eoi_maint, "ich-eoi-maint")                                                              \
    X(ich_pmr_vmcr, "ich-pmr-vmcr")                                                                \
    X(ich_sgi_self, "ich-sgi-self")                                                                \
    X(ich_tall1_iar, "ich-tall1-iar")                                                              \
    X(ich_cntp_fiq, "ich-cntp-fiq")

#define ICH_PROBE_COUNT(fn, name) +1
#define ICH_PROBE_NROWS           (0 ICH_PROBE_ROWS(ICH_PROBE_COUNT))

extern const char *const ich_probe_rows[ICH_PROBE_NROWS];

/* ICH_LR for a pending Group-1 interrupt: State=Pending, Group, optional EOI maintenance bit, the
 * priority at bits 55:48 and the virtual INTID at bits 31:0. */
u64 ich_probe_lr_pending(u32 intid, u8 priority, bool eoi);

/* ICH_LR state field, bits 63:62, of lr. */
u32 ich_probe_lr_state(u64 lr);

/* ICH_VMCR with virtual Group 1 enabled and the priority mask at bits 31:24. */
u64 ich_probe_vmcr(u8 pmr);

/* The VPMR field of vmcr, bits 31:24. */
u32 ich_probe_vmcr_vpmr(u64 vmcr);

/*
 * The VMCR the EL2 harness installs around every row: virtual Group 1 enabled with the priority
 * mask at 0xf0, so the rows' priority-0x80 LRs are not masked (a virtual PMR of 0 masks every
 * interrupt; that configuration defect once made IAR1 return 1023 on hardware).
 */
u64 ich_probe_initial_vmcr(void);

/*
 * ICC_SGI1R for one SGI from this core: the target list takes Aff0 of mpidr (so Aff0 must fit 16
 * bits), Aff1/Aff2 name the cluster and Aff3 must be 0 (spec 6.2). false, leaving *out alone, for
 * an INTID above 15 or an affinity the target list cannot name; *out otherwise.
 */
bool ich_probe_sgi1r(u64 mpidr, u32 intid, u64 *out);

/*
 * Writes the rows, joined by '\n' with none at the end, as `name RESULT detail` to buf (max bytes
 * with the NUL; the rest is dropped). Returns the text length. A max of 0 writes nothing.
 */
u32 ich_probe_format(char *buf, u32 max, const struct ich_probe_row *rows, u32 n);

/* The two SMP row verdicts, pure over what the run recorded so the host pins them: the no-IPI
 * bound row is OK only when the guest terminated exactly at the CNTHP bound with nothing else —
 * ipi/maint/other zero and cnthp 1; the doorbell row is OK only on the forward-progress marker
 * behind exactly one acknowledged IPI with no timer, maintenance or unidentified source. */
bool ich_probe_bound_ok(const struct ich_probe_seen *s);
bool ich_probe_doorbell_ok(bool ready, const struct ich_probe_seen *s);

/*
 * Runs the seven rows on the main core through the EL2 harness of ich_probe_hw.h (single-core;
 * the SMP probe is its own entry) and formats them into out like el1_probe_run.
 * -1 when a row failed, else 0.
 */
int ich_probe_run(char *out, u32 max);

/* What "ichprobe smp" needs to know of one core to take it as the target. held: the debug core, or the input service core. */
struct ich_probe_smp_cpu {
    bool valid, held, alive;
};

/*
 * The target of "ichprobe smp [cpu]" among n cores, boot being the main core that runs the command. A
 * request below 0 takes the first valid, alive, non-held core that is not boot; a named cpu must pass the
 * same checks. -1 and the reason in why when there is none.
 */
int ich_probe_smp_pick(int request, int boot, const struct ich_probe_smp_cpu *cpus, u32 n, char *why, u32 why_max);

/* The two rows of "ichprobe smp" as UNDEF with the reason, for a run that has no target. Returns the text length. */
u32 ich_probe_smp_refusal(char *buf, u32 max, const char *why);

/*
 * The end of an `ichprobe smp` row detail, appended at buf[len]: ` splits=S retry=R` (the VM totals, the text greps match) and then
 * ` vsplits=V ipa=0x.. esr=0x..`, the splits the target vCPU took itself and the IPA and ESR of the last one. Returns the new length.
 */
u32 ich_probe_smp_tail(char *buf, u32 max, u32 len, u64 splits, u64 retry, u64 vsplits, u64 ipa, u64 esr);

/*
 * "monitor ichprobe smp [cpu]": the two-core fast-IPI P0 item, two rows (`ich-ipi-bound`,
 * `ich-ipi-doorbell`) on cpu, or on the first alive free secondary when cpu is below 0. The rows end
 * with the stage-2 splits and translation-fault retries the target's guest took. Serialized by
 * construction: this runs on the main core from the monitor loop, never inside a guest, so the single
 * global el2_state and the selftest handler selectors are free for one secondary that owns the EL2
 * harness for one row at a time (ich_probe_hw.h). -1 when a row failed or no target CPU exists, else 0.
 */
int ich_probe_smp(int cpu, char *out, u32 max);

#endif
