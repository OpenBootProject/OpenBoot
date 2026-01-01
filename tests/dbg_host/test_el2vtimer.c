// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The guest-timer FIQ state machine and the HVC classification are pure functions (spec 5.6, 5.5). */
#include "dbg_test.h"
#include "el2_guest_cfg.h"
#include "psci.h"

#define ENABLE_BITS 0x5 /* the guest virtual timer: bits 0 and 2 */
#define CTL_FIRING  0x5 /* ENABLE | ISTATUS */

static const struct el2_vtimer masked = {.masked_v = true, .vf = true};

TEST(fiq_firing_masks_and_injects) {
    struct el2_vtimer vt = {0};

    CHECK_EQ(el2_vtimer_step(&vt, EL2_VT_FIQ, CTL_FIRING, ENABLE_BITS), 0);
    CHECK(vt.masked_v);
    CHECK(vt.vf);
}

TEST(done_after_cval_moved_unmasks) {
    struct el2_vtimer vt = masked;

    CHECK_EQ(el2_vtimer_step(&vt, EL2_VT_FIQ_DONE, 0x1, ENABLE_BITS), ENABLE_BITS);
    CHECK(!vt.masked_v);
    CHECK(!vt.vf);
}

/* TimerDxe's EOI comes before it moves CVAL: VF goes, the VM_TMR bits stay off (G2) */
TEST(done_while_still_firing_retires_vf_keeps_mask) {
    struct el2_vtimer vt = masked;

    CHECK_EQ(el2_vtimer_step(&vt, EL2_VT_FIQ_DONE, CTL_FIRING, ENABLE_BITS), 0);
    CHECK(vt.masked_v);
    CHECK(!vt.vf);
    CHECK_EQ(el2_vtimer_step(&vt, EL2_VT_FIQ_DONE, 0x1, ENABLE_BITS), ENABLE_BITS);
    CHECK(!vt.masked_v);
}

TEST(tick_while_still_firing_keeps_vf) {
    struct el2_vtimer vt = masked;

    CHECK_EQ(el2_vtimer_step(&vt, EL2_VT_TICK, CTL_FIRING, ENABLE_BITS), 0);
    CHECK(vt.masked_v);
    CHECK(vt.vf);
}

/* An hvc is taken with ELR already past it (G2: += 4 skipped ArmCallHvc's ldr x9) */
TEST(resume_elr_after_hvc_is_elr) {
    CHECK_EQ(el2_resume_elr(0x5A000000, 0x1000), 0x1000); /* EC 0x16, hvc #0 */
}

TEST(resume_elr_after_sysreg_trap_skips_it) {
    CHECK_EQ(el2_resume_elr(0x62000000 | 0x3, 0x1000), 0x1004); /* EC 0x18 */
}

TEST(tick_recovers_disabled_timer) {
    struct el2_vtimer vt = masked;

    CHECK_EQ(el2_vtimer_step(&vt, EL2_VT_TICK, 0x0, ENABLE_BITS), ENABLE_BITS);
    CHECK(!vt.masked_v);
    CHECK(!vt.vf);
}

TEST(tick_unmasked_no_change) {
    struct el2_vtimer vt = {0};

    CHECK_EQ(el2_vtimer_step(&vt, EL2_VT_TICK, CTL_FIRING, ENABLE_BITS), ENABLE_BITS);
    CHECK(!vt.masked_v);
    CHECK(!vt.vf);
}

TEST(hcr_owes_virtual_irq_not_fiq) {
    const u64 hcr = BIT(6) | BIT(7) | BIT(31);

    CHECK_EQ(el2_vtimer_hcr(hcr, true), BIT(7) | BIT(31));
    CHECK_EQ(el2_vtimer_hcr(hcr, false), BIT(31));
}

TEST(fiq_while_not_firing_is_spurious) {
    struct el2_vtimer vt = {0};

    CHECK_EQ(el2_vtimer_step(&vt, EL2_VT_FIQ, 0x1, ENABLE_BITS), ENABLE_BITS);
    CHECK(!vt.masked_v);
    CHECK(!vt.vf);
}

TEST(imask_is_not_firing) {
    CHECK(!el2_timer_firing(0x7));
    CHECK(el2_timer_firing(0x5));
    CHECK(!el2_timer_firing(0x4));
}

TEST(gpu_tlbi_decode_probes_and_takes_only_a_gptbat_asid) {
    u64 op = 7;

    CHECK_EQ(el2_gpu_tlbi_decode(EL2_GPU_TLBI_OP_PROBE, 0, &op), EL2_GPU_TLBI_VERSION); /* the probe agxkmd's TlbiMode 2 starts with */
    CHECK_EQ(op, 0);
    CHECK_EQ(el2_gpu_tlbi_decode(EL2_GPU_TLBI_OP_ASID, 1, &op), 0);
    CHECK_EQ(op, 0x1000000000000ull); /* ctx << 48, the operand gate 7b proved (agx_uat_tlbi_asid_operand) */
    CHECK_EQ(el2_gpu_tlbi_decode(EL2_GPU_TLBI_OP_ASID, 63, &op), 0);
    CHECK_EQ(op, 63ull << 48);
    op = 7;
    CHECK_EQ(el2_gpu_tlbi_decode(EL2_GPU_TLBI_OP_ASID, 64, &op), (u64)(s64)PSCI_RET_INVALID_PARAMETERS); /* beyond the GPTBAT: nothing runs */
    CHECK_EQ(op, 0);
    CHECK_EQ(el2_gpu_tlbi_decode(2, 1, &op), (u64)(s64)PSCI_RET_INVALID_PARAMETERS);
    CHECK_EQ(op, 0);
}

TEST(hvc_classification) {
    CHECK_EQ(el2_hvc_classify(0x84000009, 1), EL2_HVC_PSCI); /* SYSTEM_RESET */
    CHECK_EQ(el2_hvc_classify(0x84000008, 1), EL2_HVC_PSCI); /* SYSTEM_OFF */
    CHECK_EQ(el2_hvc_classify(0xC4000003, 1), EL2_HVC_PSCI_DENIED); /* CPU_ON, SMC64 */
    CHECK_EQ(el2_hvc_classify(0x84000003, 1), EL2_HVC_PSCI_DENIED);
    CHECK_EQ(el2_hvc_classify(0xC4000001, 1), EL2_HVC_PSCI_DENIED); /* CPU_SUSPEND */
    CHECK_EQ(el2_hvc_classify(EL2_HVC_FID_VERSION, 1), EL2_HVC_OB_VERSION);
    CHECK_EQ(el2_hvc_classify(EL2_HVC_FID_FIQ_DONE, 1), EL2_HVC_OB_FIQ_DONE);
    CHECK_EQ(el2_hvc_classify(0xC6000004, 1), EL2_HVC_OB_BOOT_FAIL); /* the firmware's failure report, OPENBOOT_HVC_FID_BOOT_FAIL */
    CHECK_EQ(el2_hvc_classify(0xC6000002, 1), EL2_HVC_OB_OBHID_CLAIM); /* the input driver's claim, not the boot failure report */
#ifndef RELEASE
    CHECK_EQ(el2_hvc_classify(0xC6000003, 16), EL2_HVC_OB_OBHID_TEST); /* a debug obhid.sys' test-input registration */
#else
    CHECK_EQ(el2_hvc_classify(0xC6000003, 16), EL2_HVC_UNKNOWN); /* never classified in a release build */
#endif
    CHECK_EQ(el2_hvc_classify(0xC6000005, 1), EL2_HVC_OB_WLAN_FW); /* the N1 firmware hand-over (WLAN_BOOT; answered NOT_SUPPORTED by other images) */
    CHECK_EQ(el2_hvc_classify(0xC6000006, 1), EL2_HVC_OB_GPU_TLBI); /* agxkmd's GPU TLB invalidate (TLB.md) */
    CHECK_EQ(el2_hvc_classify(0xC6000007, 1), EL2_HVC_UNKNOWN); /* the next free vendor call */
    CHECK_EQ(el2_hvc_classify(0x8600FF01, 1), EL2_HVC_UNKNOWN); /* vendor-hyp UID query */
    CHECK_EQ(el2_hvc_classify(0, 1), EL2_HVC_UNKNOWN);
}

#define VM_TMR_V 0x5 /* what the guest runs with until Windows touches the GIC: the virtual timer's bits */

TEST(fiq_classify_names_each_source) {
    CHECK_EQ(el2_fiq_classify(0x5, 0, 0, 0, VM_TMR_V), EL2_FIQ_CNTHP);
    CHECK_EQ(el2_fiq_classify(0, 0, 0x5, 0, VM_TMR_V), EL2_FIQ_GUEST_V);
    CHECK_EQ(el2_fiq_classify(0, 0x5, 0, 0, EL2_VM_TMR_GIC), EL2_FIQ_GUEST_P); /* PPI 30's source */
    CHECK_EQ(el2_fiq_classify(0, 0, 0, 0x1, VM_TMR_V), EL2_FIQ_IPI);
}

TEST(fiq_classify_ignores_a_masked_or_disabled_timer) {
    CHECK_EQ(el2_fiq_classify(0, 0, 0x5, 0, 0), 0);      /* masked_v: EL2 took the enable bits away */
    CHECK_EQ(el2_fiq_classify(0, 0x5, 0, 0, VM_TMR_V), 0); /* bit 1 clear: the UEFI phase */
    CHECK_EQ(el2_fiq_classify(0x7, 0, 0x3, 0, VM_TMR_V), 0); /* IMASK, or not yet ISTATUS */
    CHECK_EQ(el2_fiq_classify(0, 0, 0, 0, VM_TMR_V), 0);
}

TEST(fiq_classify_reports_every_source_that_fires) {
    CHECK_EQ(el2_fiq_classify(0x5, 0, 0x5, 0x1, VM_TMR_V), EL2_FIQ_CNTHP | EL2_FIQ_GUEST_V | EL2_FIQ_IPI);
}

/* From the first Windows GIC access on the guest timers are vGIC PPIs: CNTP is 30, CNTV 27 (spec 6.5). */
#define CTL_CVAL_AHEAD 0x1 /* ENABLE only: the guest moved CVAL into the future, ISTATUS dropped */

TEST(gic_handoff_retires_vi_and_fiq_done) {
    struct el2_vtimer vt = masked;
    const u64 hcr = BIT(6) | BIT(7) | BIT(31);

    CHECK_EQ(el2_vtimer_retire(&vt, hcr), BIT(31)); /* VI and VF go, nothing else */
    CHECK(!vt.masked_v);
    CHECK(!vt.vf); /* no FIQ_DONE is owed: Windows never sends one */
}

TEST(gic_both_timer_fiqs_reach_el2) {
    CHECK_EQ(EL2_VM_TMR_GIC, 0x7); /* bits 0 and 2 CNTV, bit 1 CNTP (ich-cntp-fiq), bit 3 never */
    CHECK_EQ(el2_timer_run_mask(0), EL2_VM_TMR_GIC);
}

TEST(gic_firing_timer_is_a_high_line) {
    CHECK_EQ(el2_timer_lines(CTL_FIRING, 0), EL2_FIQ_GUEST_P);
    CHECK_EQ(el2_timer_lines(0, CTL_FIRING), EL2_FIQ_GUEST_V);
    CHECK_EQ(el2_timer_lines(CTL_FIRING, CTL_FIRING), EL2_FIQ_GUEST_P | EL2_FIQ_GUEST_V);
    CHECK_EQ(el2_timer_lines(0x7, 0x7), 0); /* IMASK: the guest masked the timer itself */
}

/* While the guest owns a high level its physical source stays masked; the other timer keeps its bits. */
TEST(gic_high_line_masks_its_source_only) {
    CHECK_EQ(el2_timer_run_mask(EL2_FIQ_GUEST_P), VM_TMR_V);
    CHECK_EQ(el2_timer_run_mask(EL2_FIQ_GUEST_V), 0x2);
    CHECK_EQ(el2_timer_run_mask(EL2_FIQ_GUEST_P | EL2_FIQ_GUEST_V), 0);
}

/* Every resample (EOI fold, the tick's exit fold) that finds CVAL moved drops the line and unmasks. */
TEST(gic_resample_after_cval_moved_unmasks) {
    CHECK_EQ(el2_timer_lines(CTL_CVAL_AHEAD, CTL_CVAL_AHEAD), 0);
    CHECK_EQ(el2_timer_run_mask(el2_timer_lines(CTL_CVAL_AHEAD, CTL_FIRING)), 0x2);
    CHECK_EQ(el2_timer_run_mask(el2_timer_lines(CTL_CVAL_AHEAD, 0)), EL2_VM_TMR_GIC);
}

/* The EL2 WFI wait sleeps until the earliest of the tick and an enabled, unmasked guest timer (CNTV compares CNTPCT - cntvoff). */
TEST(wfi_deadline_tick_only) {
    CHECK_EQ(el2_wfi_deadline(100, 9999, 0, 5, 7, 0, 5), 9999);
}

TEST(wfi_deadline_cntv_adds_offset) {
    CHECK_EQ(el2_wfi_deadline(100, 9999, 0x1, 1000, 500, 0, 0), 1500);
    CHECK_EQ(el2_wfi_deadline(100, 1200, 0x1, 1000, 500, 0, 0), 1200); /* the tick is earlier */
}

TEST(wfi_deadline_masked_ignored) {
    CHECK_EQ(el2_wfi_deadline(100, 9999, 0x1 | 0x2, 1000, 500, 0x1 | 0x2, 600), 9999);
}

TEST(wfi_deadline_past_is_now) {
    CHECK_EQ(el2_wfi_deadline(50, 9999, 0, 0, 0, 0x1, 10), 50);
    CHECK_EQ(el2_wfi_deadline(50, 40, 0, 0, 0, 0, 0), 50); /* a tick already due is now too */
}

TEST(wfi_deadline_takes_the_earliest_of_both_timers) {
    CHECK_EQ(el2_wfi_deadline(100, 9999, 0x1, 700, 100, 0x1, 600), 600);
    CHECK_EQ(el2_wfi_deadline(100, 9999, 0x1, 400, 100, 0x1, 600), 500);
}
