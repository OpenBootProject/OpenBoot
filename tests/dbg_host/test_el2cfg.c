// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The EL2 guest configuration and the EC 0x18 ISS decode are pure functions (spec 5.2, 5.3, 5.5). */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "el2_guest_cfg.h"
#include "el2_vcpu.h"

static const struct el2_guest_policy policy = {
    .pmu_trap = true,
    .midr = 0x612f0000,
    .mpidr = 0x80000100,
    .cptr_now = 0x03000000,
};

static struct el2_guest_regs regs_for(struct el2_guest_policy p)
{
    struct el2_guest_regs r;

    el2_guest_regs_for(&p, &r);
    return r;
}

TEST(hcr_is_probe_value_minus_tge_plus_imo_vm_and_twi) {
    struct el2_guest_regs r = regs_for(policy);
    u64 base = (0x0000032488000038ULL & ~BIT(27)) | BIT(13) | BIT(0);

    CHECK_EQ(r.hcr, EL2_GUEST_HCR);
    CHECK_EQ(base, 0x0000032480002039ULL);
#ifdef TSO_GUEST
    CHECK_EQ(EL2_GUEST_HCR, base | HCR_TACR);
    CHECK_EQ(r.hcr & HCR_TACR, HCR_TACR);
#else
    CHECK_EQ(EL2_GUEST_HCR, base);
    CHECK_EQ(r.hcr & HCR_TACR, 0);
#endif
    CHECK_EQ(r.hcr & BIT(4), BIT(4));
    CHECK_EQ(r.hcr & BIT(13), BIT(13)); /* TWI: the guest WFI traps (spec 12.1) */
    /* TWE, TID3, TSC, TGE */
    CHECK_EQ(r.hcr & (BIT(14) | BIT(18) | BIT(19) | BIT(27)), 0);
}

/* ESR_EL2 of a trapped WFx: EC 0x01, IL, CV with COND 0xE, TI in bits 1:0 (0 WFI, 2 WFIT). */
#define ESR_WFI  0x07E00000ULL
#define ESR_WFIT 0x07E00002ULL

TEST(wfi_resumes_past_the_instruction) {
    CHECK_EQ(el2_resume_elr(ESR_WFI, 0x1000), 0x1004);
}

TEST(wfi_wakes_only_on_a_virtual_interrupt) {
    CHECK(!el2_wfi_wake(ESR_WFI, false, EL2_GUEST_HCR, false, false));
    CHECK(el2_wfi_wake(ESR_WFI, true, EL2_GUEST_HCR, true, false)); /* the vGIC holds an eligible interrupt */
    CHECK(el2_wfi_wake(ESR_WFI, false, EL2_GUEST_HCR | BIT(7), false, false)); /* VI: the UEFI timer before the handoff */
    CHECK(el2_wfi_wake(ESR_WFI, false, EL2_GUEST_HCR | BIT(6), false, false)); /* VF */
    /* a WFIT completes at once: its timeout is not modelled */
    CHECK(el2_wfi_wake(ESR_WFIT, false, EL2_GUEST_HCR, false, false));
}

TEST(wfi_completes_at_the_el2_tick_before_the_timer_handoff) {
    /* a spurious wake is legal, and it is what the native WFI did when the 10 ms EL2 tick fired:
     * a UEFI idle loop that waits for no interrupt must not stall (spec 6.5, 12.1) */
    CHECK(el2_wfi_wake(ESR_WFI, false, EL2_GUEST_HCR, false, true));
}

TEST(wfi_does_not_complete_at_the_el2_tick_after_the_timer_handoff) {
    /* Windows' timers are vGIC PPIs by then: only a virtual interrupt ends its WFI */
    CHECK(!el2_wfi_wake(ESR_WFI, false, EL2_GUEST_HCR, true, true));
}

TEST(vtcr_is_4k_41_bit_level_1_without_s2pie) {
    u64 v = regs_for(policy).vtcr;

    CHECK_EQ(v & 0x3f, 23);       /* T0SZ: [0, 2 TiB) */
    CHECK_EQ((v >> 6) & 3, 1);    /* SL0: start at level 1 */
    CHECK_EQ((v >> 8) & 3, 1);    /* IRGN0: write-back */
    CHECK_EQ((v >> 10) & 3, 1);   /* ORGN0 */
    CHECK_EQ((v >> 12) & 3, 3);   /* SH0: inner shareable */
    CHECK_EQ((v >> 14) & 3, 0);   /* TG0: 4 KiB */
    CHECK_EQ((v >> 16) & 7, 3);   /* PS: 42 bits */
    CHECK(!(v & BIT(36))); /* S2PIE off: we program no S2PIR_EL2 */
}

TEST(cnthctl_vhe_layout) {
    CHECK_EQ(regs_for(policy).cnthctl, 0xF03);
}

TEST(vm_tmr_is_guest_virtual_timer) {
    CHECK_EQ(regs_for(policy).vm_tmr_fiq_ena, 0x5);
}

TEST(hacr_follows_policy) {
    struct el2_guest_policy p = policy;

    p.pmu_trap = true;
    CHECK_EQ(regs_for(p).hacr, BIT(56));
    p.pmu_trap = false;
    CHECK_EQ(regs_for(p).hacr, 0);
}

TEST(cptr_fpen_set_rest_kept) {
    CHECK_EQ(regs_for(policy).cptr, 0x03300000);
}

TEST(vpidr_vmpidr_copied) {
    struct el2_guest_regs r = regs_for(policy);

    CHECK_EQ(r.vpidr, policy.midr);
    CHECK_EQ(r.vmpidr, policy.mpidr);
}

TEST(el1_entry_mmu_off) {
    struct el1_entry_regs e;

    el1_entry_regs_for(0x10020000000ULL, 0x10040000000ULL, 0x10050000000ULL, 0x80001000ULL, &e);
    CHECK_EQ(e.sctlr, 0x30D00800);
    CHECK_EQ(e.sctlr & 1, 0);
    CHECK_EQ(e.cpacr, 3 << 20);
    CHECK_EQ(e.spsr_el2, 0x3C5);
    CHECK_EQ(e.elr_el2, 0x10020000000ULL);
    CHECK_EQ(e.x0, 0x10040000000ULL);
    CHECK_EQ(e.sp_el1, 0x10050000000ULL);
    CHECK_EQ(e.vbar, 0x80001000ULL);
    CHECK_EQ(e.cntp_ctl, 2);
    CHECK_EQ(e.cntv_ctl, 2);
}

TEST(el2_proxy_tick_rearm_policy) {
    /* a launched guest with vector catch on and the proxy currently restored re-arms on tick */
    CHECK(el2_proxy_rearm_on_tick(true, false, false));
    /* an already-armed proxy needs nothing */
    CHECK(!el2_proxy_rearm_on_tick(true, false, true));
    /* selftests never opt in, armed or not */
    CHECK(!el2_proxy_rearm_on_tick(true, true, false));
    CHECK(!el2_proxy_rearm_on_tick(true, true, true));
    /* no vector catch, no re-arm */
    CHECK(!el2_proxy_rearm_on_tick(false, false, false));
    CHECK(!el2_proxy_rearm_on_tick(false, true, false));
}

static u64 esr_sysreg(u32 op0, u32 op1, u32 crn, u32 crm, u32 op2, u32 rt, u32 read)
{
    return 0x18ULL << 26 | 1ULL << 25 | op0 << 20 | op2 << 17 | op1 << 14 | crn << 10 | rt << 5 | crm << 1 | read;
}

TEST(iss_decode_pmccntr_read) {
    struct el2_sysreg_iss d;

    CHECK(el2_iss_decode_sysreg(esr_sysreg(3, 3, 9, 13, 0, 9, 1), &d));
    CHECK_EQ(d.op0, 3);
    CHECK_EQ(d.op1, 3);
    CHECK_EQ(d.crn, 9);
    CHECK_EQ(d.crm, 13);
    CHECK_EQ(d.op2, 0);
    CHECK_EQ(d.rt, 9);
    CHECK(d.read);
}

TEST(iss_decode_rejects_ec00) {
    struct el2_sysreg_iss d;

    CHECK(!el2_iss_decode_sysreg(0x02000000, &d));
}

TEST(iss_decodes_the_measured_icc_sgi1r_trap) {
    struct el2_sysreg_iss d;

    /* ich-sgi-self on the M5 (docs-src/m5/hardware-results.md): EL1 MSR ICC_SGI1R_EL1, x0 */
    CHECK(el2_iss_decode_sysreg(0x623a3016, &d));
    CHECK_EQ(d.op0, 3);
    CHECK_EQ(d.op1, 0);
    CHECK_EQ(d.crn, 12);
    CHECK_EQ(d.crm, 11);
    CHECK_EQ(d.op2, 5);
    CHECK_EQ(d.rt, 0);
    CHECK(!d.read);
}

TEST(iss_identifies_only_vbar_el1_writes) {
    struct el2_sysreg_iss d;

    CHECK(el2_iss_decode_sysreg(esr_sysreg(3, 0, 12, 0, 0, 9, 0), &d));
    CHECK(el2_iss_is_vbar_write(&d));
    CHECK(el2_iss_decode_sysreg(esr_sysreg(3, 0, 12, 0, 0, 9, 1), &d));
    CHECK(!el2_iss_is_vbar_write(&d));
    CHECK(el2_iss_decode_sysreg(esr_sysreg(3, 0, 2, 0, 0, 9, 0), &d));
    CHECK(!el2_iss_is_vbar_write(&d));
}

TEST(tso_mask_is_xnus_cumulative_value_by_aidr_bit23) {
    CHECK_EQ(el2_tso_mask_for_aidr(BIT(23)), 0x72);
    CHECK_EQ(el2_tso_mask_for_aidr(0), 0x12);
    CHECK_EQ(el2_tso_mask_for_aidr(BIT(23) | BIT(9) | BIT(19)), 0x72);
    CHECK_EQ(el2_tso_mask_for_aidr(~BIT(23)), 0x12);
}

#define H2A_DUMP2(...) #__VA_ARGS__
#define H2A_DUMP(x)    H2A_DUMP2(x)

TEST(aidr_el1_uses_the_s3_1_c0_c0_7_encoding) {
    /* hw-tso-h2 section 2: op1=0 (S3_0_C0_C0_7) UNDEFs on the M5; AIDR_EL1 is an op1=1 ID register.
     * The host sys_reg macro expands to its argument list, so the expansion pins the one central spelling
     * every H2 path and utils.c read through (the object disassembly is the second, independent proof). */
    CHECK_STR(H2A_DUMP(SYS_AIDR_EL1), ", _S, 3, 1, 0, 0, 7");
}

TEST(tso_capability_refused_when_aidr_bit9_or_bit19_is_clear) {
    CHECK(el2_tso_capable(BIT(9) | BIT(19)));
    CHECK(el2_tso_capable(BIT(9) | BIT(19) | BIT(23)));
    CHECK(!el2_tso_capable(BIT(23)));
    CHECK(!el2_tso_capable(BIT(9)));
    CHECK(!el2_tso_capable(BIT(19)));
    CHECK(!el2_tso_capable(0));
    CHECK_EQ(el2_tso_refusal(BIT(9) | BIT(19) | BIT(23), 0), EL2_TSO_OK);
    CHECK_EQ(el2_tso_refusal(BIT(9) | BIT(19) | BIT(23), 0x40), EL2_TSO_OK);
    CHECK_EQ(el2_tso_refusal(BIT(23), 0), EL2_TSO_REFUSED_CAPABILITY);
    CHECK_EQ(el2_tso_refusal(BIT(23), 0x99), EL2_TSO_REFUSED_CAPABILITY); /* capability outranks the override check */
}

TEST(tso_mask_override_is_limited_to_the_reviewed_isolation_sets) {
    /* AFP class (AIDR bit23=1): 0x12 0x60 0x02 0x20 0x40; legacy: 0x02 0x10 (REPORT step 5) */
    const u64 afp[] = {0x12, 0x60, 0x02, 0x20, 0x40};
    const u64 legacy[] = {0x02, 0x10};

    for (u32 i = 0; i < sizeof afp / sizeof afp[0]; i++)
        CHECK(el2_tso_mask_supported(afp[i], true));
    for (u32 i = 0; i < sizeof legacy / sizeof legacy[0]; i++)
        CHECK(el2_tso_mask_supported(legacy[i], false));
    CHECK(el2_tso_mask_supported(0x02, true) && el2_tso_mask_supported(0x02, false));
    CHECK(el2_tso_mask_supported(0x12, true)); /* 0x12 is listed as an AFP isolation variant (REPORT step 5) */
    CHECK(!el2_tso_mask_supported(0x12, false)); /* ... not as a legacy one: legacy isolation is 0x02 and 0x10 only */
    CHECK(!el2_tso_mask_supported(0x72, true)); /* the full auto mask is not an isolation override */
    CHECK(!el2_tso_mask_supported(0x10, true)); /* legacy-only value, mismatched on an AFP core */
    CHECK(!el2_tso_mask_supported(0x60, false));
    CHECK(!el2_tso_mask_supported(0x40, false));
    CHECK(!el2_tso_mask_supported(0x42, true));
    CHECK(!el2_tso_mask_supported(0, true));
    CHECK_EQ(el2_tso_refusal(BIT(9) | BIT(19) | BIT(23), 0x10), EL2_TSO_REFUSED_OVERRIDE);
    CHECK_EQ(el2_tso_refusal(BIT(9) | BIT(19), 0x20), EL2_TSO_REFUSED_OVERRIDE);
    CHECK_EQ(el2_tso_refusal(BIT(9) | BIT(19), 0x10), EL2_TSO_OK);
    CHECK_EQ(el2_tso_refusal(BIT(9) | BIT(19), 0), EL2_TSO_OK);
}

TEST(tso_mask_selected_is_auto_by_default_and_zero_when_refused) {
    CHECK_EQ(el2_tso_mask_selected(BIT(9) | BIT(19) | BIT(23), 0), 0x72);
    CHECK_EQ(el2_tso_mask_selected(BIT(9) | BIT(19), 0), 0x12);
    CHECK_EQ(el2_tso_mask_selected(BIT(9) | BIT(19) | BIT(23), 0x40), 0x40);
    CHECK_EQ(el2_tso_mask_selected(BIT(9) | BIT(19), 0x10), 0x10);
    CHECK_EQ(el2_tso_mask_selected(BIT(23), 0), 0);              /* capability: never forces, never writes */
    CHECK_EQ(el2_tso_mask_selected(BIT(9) | BIT(19) | BIT(23), 0x10), 0);
}

TEST(tso_sticky_gate_refuses_only_when_no_selected_bit_changed) {
    /* H1's exact outcome: intended 0xc72 over baseline 0xc00, read-back 0xc00: nothing stuck, refuse */
    CHECK(el2_tso_no_stick(0xc00, 0xc72, 0xc00));
    CHECK(el2_tso_no_stick(0xc00, 0xc72, 0xc80)); /* 0x80 is not a selected bit: none of the selected bits stuck */
    CHECK(!el2_tso_no_stick(0xc00, 0xc72, 0xc40)); /* bit 6 stuck: the gate passes, the mask/readback fields show the partial stick */
    CHECK(!el2_tso_no_stick(0xc00, 0xc72, 0xc02)); /* one selected bit stuck: the gate passes, the fields show partial */
    CHECK(!el2_tso_no_stick(0xc00, 0xc72, 0xc72));
    CHECK(!el2_tso_no_stick(0xc72, 0xc72, 0xc72)); /* baseline already holds every selected bit: not judged by change */
    CHECK(!el2_tso_no_stick(0xc00, 0xc00, 0xc00)); /* no selected bits at all */
}

TEST(tso_apply_state_refused_vcpu_never_attempts_and_restores_nothing) {
    /* capability or override refusal at prepare: no write attempt, and the restore must issue no MSR
     * (H2-CODE-REVIEW: a refused vCPU never touched the bank) */
    for (u32 refusal = EL2_TSO_REFUSED_CAPABILITY; refusal <= EL2_TSO_REFUSED_OVERRIDE; refusal++) {
        struct el2_tso_apply_state s = el2_tso_prepare_step((struct el2_tso_apply_state){0}, refusal);

        CHECK(!s.attempted);
        CHECK_EQ(s.refused, refusal);
        /* the sticky check cannot rescue a pre-write refusal */
        s = el2_tso_sticky_step(s, 0xc00, 0xc72, 0xc00);
        CHECK_EQ(s.refused, refusal);
        CHECK(!s.attempted);
        /* no re-entry write either */
        s = el2_tso_reentry_step(s);
        CHECK(!s.attempted);
        CHECK(!el2_tso_restore_writes(s));
    }
}

TEST(tso_apply_state_sticky_refusal_after_an_attempted_write_still_restores) {
    /* the write ran and nothing stuck: refused becomes NOSTICK, but the bank was touched — restore must run */
    struct el2_tso_apply_state s = el2_tso_prepare_step((struct el2_tso_apply_state){0}, EL2_TSO_OK);

    CHECK(s.attempted);
    s = el2_tso_sticky_step(s, 0xc00, 0xc72, 0xc00); /* H1's outcome */
    CHECK_EQ(s.refused, EL2_TSO_REFUSED_NOSTICK);
    CHECK(s.attempted);
    s = el2_tso_reentry_step(s); /* refused: no new write, the attempt flag stands */
    CHECK(s.attempted);
    CHECK(el2_tso_restore_writes(s));
}

TEST(tso_apply_state_normal_vcpu_writes_and_restores) {
    /* the write ran and stuck: no refusal, re-entries re-apply, the restore writes the bank back */
    struct el2_tso_apply_state s = el2_tso_prepare_step((struct el2_tso_apply_state){0}, EL2_TSO_OK);

    s = el2_tso_sticky_step(s, 0xc00, 0xc72, 0xc72);
    CHECK_EQ(s.refused, EL2_TSO_OK);
    CHECK(s.attempted);
    s = el2_tso_reentry_step(s);
    CHECK(s.attempted);
    CHECK(el2_tso_restore_writes(s));
}

TEST(tso_faulted_aidr_read_is_a_capability_refusal_and_selects_no_mask) {
    /* hw-tso-h2 section 2: the AIDR read itself may fault; the vCPU must then be refused (code 1), no mask
     * is selected and no ACTLR write can run — and el2cpus shows aidr=0 rather than a made-up value */
    const u64 capable = BIT(9) | BIT(19) | BIT(23);

    CHECK_EQ(el2_tso_refusal_of_aidr(0, false, 0), EL2_TSO_REFUSED_CAPABILITY);
    CHECK_EQ(el2_tso_refusal_of_aidr(capable, false, 0), EL2_TSO_REFUSED_CAPABILITY); /* the fault outranks a capable AIDR */
    CHECK_EQ(el2_tso_refusal_of_aidr(capable, false, 0x40), EL2_TSO_REFUSED_CAPABILITY);
    CHECK_EQ(el2_tso_refusal_of_aidr(capable, true, 0), EL2_TSO_OK);
    CHECK_EQ(el2_tso_refusal_of_aidr(capable, true, 0x10), EL2_TSO_REFUSED_OVERRIDE); /* a good read still validates the override */
    /* what prepare stores and selects on a fault: aidr 0 -> mask 0 -> el2_tso_prepare_step refuses, no attempt */
    CHECK_EQ(el2_tso_aidr_or_none(0xdeadbeef, false), 0);
    CHECK_EQ(el2_tso_aidr_or_none(0xdeadbeef, true), 0xdeadbeef);
    CHECK_EQ(el2_tso_mask_selected(el2_tso_aidr_or_none(capable, false), 0), 0);
    {
        struct el2_tso_apply_state s = el2_tso_prepare_step((struct el2_tso_apply_state){0},
                                          el2_tso_refusal_of_aidr(capable, false, 0));

        CHECK_EQ(s.refused, EL2_TSO_REFUSED_CAPABILITY);
        CHECK(!s.attempted);
        CHECK(!el2_tso_restore_writes(s));
    }
}

TEST(actlr_guest_shadow_forces_only_the_selected_mask) {
    CHECK_EQ(el2_actlr_guest_shadow(0, 0x72), 0x72);
    CHECK_EQ(el2_actlr_guest_shadow(0xc00, 0x72), 0xc72);
    CHECK_EQ(el2_actlr_guest_shadow(0, 0x12), 0x12);
    CHECK_EQ(el2_actlr_guest_shadow(0xc00, 0x12), 0xc12);
    CHECK_EQ(el2_actlr_guest_shadow(0xc02, 0), 0xc02); /* refused (selected 0): the value passes through */
    CHECK_EQ(el2_actlr_guest_shadow(~0ULL, 0x12), ~0ULL);
}

TEST(actlr_trapped_read_returns_the_intended_guest_value) {
    struct el2_sysreg_iss d;
    u64 current = BIT(4) | BIT(1), x[32] = {[7] = 0xaaaaaaaaaaaaaaaaULL};

    CHECK(el2_iss_decode_sysreg(esr_sysreg(3, 0, 1, 0, 1, 7, 1), &d));
    CHECK(el2_actlr_emulate(&d, &current, x, 0x72));
    CHECK_EQ(x[7], current);
    CHECK_EQ(current, BIT(4) | BIT(1));
    CHECK_EQ(el2_resume_elr(esr_sysreg(3, 0, 1, 0, 1, 7, 1), 0x1000), 0x1004);
}

TEST(actlr_trapped_write_preserves_other_bits_and_cannot_clear_the_selected_mask) {
    struct el2_sysreg_iss d;
    u64 current = ~0ULL, x[32] = {[9] = BIT(4)};

    CHECK(el2_iss_decode_sysreg(esr_sysreg(3, 0, 1, 0, 1, 9, 0), &d));
    CHECK(el2_actlr_emulate(&d, &current, x, 0x12));
    CHECK_EQ(current, BIT(4) | 0x12);
    x[9] = 0;
    CHECK(el2_actlr_emulate(&d, &current, x, 0x12));
    CHECK_EQ(current, 0x12);
    current = 0;
    CHECK(el2_actlr_emulate(&d, &current, x, 0x72));
    CHECK_EQ(current, 0x72);
}

TEST(actlr_rt31_is_xzr_and_never_a_register_array_access) {
    struct el2_sysreg_iss d;
    u64 current = ~0ULL, x[32] = {[31] = 0xaaaaaaaaaaaaaaaaULL};

    CHECK(el2_iss_decode_sysreg(esr_sysreg(3, 0, 1, 0, 1, 31, 0), &d));
    CHECK(el2_actlr_emulate(&d, &current, x, BIT(1)));
    CHECK_EQ(current, BIT(1)); /* a write of xzr is a write of 0: the shadow still forces the selected mask */
    CHECK_EQ(x[31], 0xaaaaaaaaaaaaaaaaULL);
    d.read = true;
    current = BIT(4) | BIT(1);
    CHECK(el2_actlr_emulate(&d, &current, x, BIT(1)));
    CHECK_EQ(x[31], 0xaaaaaaaaaaaaaaaaULL);
    d.rt = 32; /* a hand-built ISS cannot index past x[31] either */
    CHECK(!el2_actlr_emulate(&d, &current, x, BIT(1)));
}

TEST(actlr_emulation_rejects_every_other_system_register) {
    struct el2_sysreg_iss d;
    u64 current = 0x12345678, x[32] = {0};

    CHECK(el2_iss_decode_sysreg(esr_sysreg(3, 0, 1, 0, 0, 7, 0), &d)); /* SCTLR_EL1 */
    CHECK(!el2_actlr_emulate(&d, &current, x, 0x12));
    CHECK_EQ(current, 0x12345678);
    CHECK(el2_iss_decode_sysreg(esr_sysreg(3, 5, 1, 0, 1, 7, 0), &d)); /* ACTLR_EL12 is not a guest EL1 encoding */
    CHECK(!el2_actlr_emulate(&d, &current, x, 0x12));
}

TEST(pmu_trap_pmccntr_returns_cntpct) {
    struct el2_sysreg_iss d;
    u64 value = 0;

    CHECK(el2_iss_decode_sysreg(esr_sysreg(3, 3, 9, 13, 0, 9, 1), &d));
    CHECK(el2_pmu_emulate(&d, 0x1234, &value));
    CHECK_EQ(value, 0x1234);
}

TEST(pmu_trap_write_ignored) {
    struct el2_sysreg_iss d;
    u64 value = 0xA5A5;

    CHECK(el2_iss_decode_sysreg(esr_sysreg(3, 3, 9, 12, 0, 9, 0), &d));
    CHECK(el2_pmu_emulate(&d, 0x1234, &value));
    CHECK_EQ(value, 0xA5A5);
}

TEST(pmu_trap_rejects_cntpct_encoding) {
    struct el2_sysreg_iss d;
    u64 value = 0xA5A5;

    CHECK(el2_iss_decode_sysreg(esr_sysreg(3, 3, 14, 0, 1, 9, 1), &d));
    CHECK(!el2_pmu_emulate(&d, 0x1234, &value));
    CHECK_EQ(value, 0xA5A5);
}

/* mrs/msr encodings: 1101 0101 00 L 1 o0 op1 CRn CRm op2 Rt */
static u32 sysreg_insn(bool read, u32 op1, u32 crn, u32 crm, u32 op2, u32 rt)
{
    return 0xD5100000U | (read ? BIT(21) : 0) | BIT(19) | op1 << 16 | crn << 12 | crm << 8 | op2 << 5 | rt;
}

static void fill(u64 *x)
{
    for (int i = 0; i < 31; i++)
        x[i] = 0xA5A5;
}

TEST(undef_pmccntr_read_gets_cntpct_in_rt_only) {
    u64 x[31], want[31];

    fill(x);
    fill(want);
    want[9] = 0x1234;
    CHECK(el2_insn_pmu_emulate(sysreg_insn(true, 3, 9, 13, 0, 9), 0x1234, x));
    CHECK_MEM(x, want, sizeof x);
}

TEST(undef_pmcr_read_has_lc_and_lp) {
    u64 x[31];

    fill(x);
    CHECK(el2_insn_pmu_emulate(sysreg_insn(true, 3, 9, 12, 0, 8), 0x1234, x));
    CHECK_EQ(x[8], 0xC0);
}

TEST(undef_pmu_write_and_rt_31_leave_the_registers) {
    u64 x[31], want[31];

    fill(x);
    fill(want);
    CHECK(el2_insn_pmu_emulate(sysreg_insn(false, 3, 9, 12, 0, 2), 0x1234, x));
    CHECK(el2_insn_pmu_emulate(sysreg_insn(true, 3, 9, 13, 0, 31), 0x1234, x));
    CHECK_MEM(x, want, sizeof x);
}

TEST(undef_that_is_not_a_pmu_move_is_refused) {
    u64 x[31], want[31];

    fill(x);
    fill(want);
    CHECK(!el2_insn_pmu_emulate(sysreg_insn(true, 3, 14, 0, 1, 9), 0x1234, x)); /* CNTPCT_EL0 */
    CHECK(!el2_insn_pmu_emulate(0x00000000, 0x1234, x));                        /* udf #0 */
    CHECK(!el2_insn_pmu_emulate(0xD2800009, 0x1234, x));                        /* mov x9, #0 */
    CHECK_MEM(x, want, sizeof x);
}

/* what the vector's register table does with the decode: x[rt] = the value, rt 31 writes nothing */
static bool fast_apply(u32 insn, u64 cntpct, u64 *x)
{
    enum el2_pmu_fast_value kind;
    u32 rt;
    u64 value;

    if (!el2_pmu_fast_decode(insn, &rt, &kind))
        return false;
    value = kind == EL2_PMU_FAST_COUNTER ? cntpct : kind == EL2_PMU_FAST_PMCR_VALUE ? 0xC0 : 0;
    if (rt != 31)
        x[rt] = value;
    return true;
}

static void fast_same_as_slow(u32 insn)
{
    u64 a[31], b[31];
    bool slow, fast;

    fill(a);
    fill(b);
    slow = el2_insn_pmu_emulate(insn, 0x1234, a);
    fast = fast_apply(insn, 0x1234, b);
    if (slow != fast || memcmp(a, b, sizeof a)) {
        fprintf(stderr, "insn 0x%08x: slow %d fast %d\n", insn, slow, fast);
        CHECK(slow == fast && !memcmp(a, b, sizeof a));
    }
}

/* the whole MRS/MSR (register) space, o0 and every field and Rt, for L set and clear; every other top-12-bit pattern with a spread of low bits */
TEST(pmu_fast_decode_equals_the_slow_path_for_every_encoding) {
    u32 handled = 0;

    for (u32 hi = 0; hi < 4096; hi++) {
        u32 step = hi == 0xD51 || hi == 0xD53 ? 1 : 4099;

        for (u32 low = 0; low < (1U << 20); low += step) {
            u64 x[31];

            fast_same_as_slow(hi << 20 | low);
            handled += el2_insn_pmu_emulate(hi << 20 | low, 0, x);
        }
    }
    /* per L value: PMU_EL0 group 3 CRm x 8 op2, PMU_EL1 group 3 op2, PMEV 8 CRm x 8 op2, each with 32 Rt */
    CHECK_EQ(handled, 2 * (3 * 8 + 3 + 8 * 8) * 32);
}

TEST(pmu_fast_decode_gives_the_three_values_and_no_write_for_a_write) {
    enum el2_pmu_fast_value kind;
    u32 rt;

    CHECK(el2_pmu_fast_decode(sysreg_insn(true, 3, 9, 13, 0, 7), &rt, &kind) && rt == 7 && kind == EL2_PMU_FAST_COUNTER);
    CHECK(el2_pmu_fast_decode(sysreg_insn(true, 3, 9, 12, 0, 30), &rt, &kind) && rt == 30 && kind == EL2_PMU_FAST_PMCR_VALUE);
    CHECK(el2_pmu_fast_decode(sysreg_insn(true, 3, 14, 12, 3, 4), &rt, &kind) && rt == 4 && kind == EL2_PMU_FAST_ZERO);
    CHECK(el2_pmu_fast_decode(sysreg_insn(false, 3, 9, 13, 0, 7), &rt, &kind) && rt == 31);
    CHECK(el2_pmu_fast_decode(sysreg_insn(true, 3, 9, 13, 0, 31), &rt, &kind) && rt == 31);
}

#define HVC_ESR(imm) (0x5A000000U | (imm))

TEST(pmu_fast_esr_ok_is_a_proxy_sync_hvc_of_an_unknown_exception) {
    for (u32 slot = 0; slot < 16; slot++)
        CHECK_EQ(el2_pmu_fast_esr_ok(HVC_ESR(0x10 + slot), 0), (slot & 3) == 0);
    CHECK(!el2_pmu_fast_esr_ok(HVC_ESR(0x0f), 0));
    CHECK(!el2_pmu_fast_esr_ok(HVC_ESR(0x20), 0));
    CHECK(!el2_pmu_fast_esr_ok(HVC_ESR(0x10) | BIT(16), 0));   /* ISS above the immediate */
    CHECK(!el2_pmu_fast_esr_ok(0x56000010U, 0));               /* HVC from AArch32 */
    CHECK(!el2_pmu_fast_esr_ok(0x5E000010U, 0));               /* SMC */
    CHECK(!el2_pmu_fast_esr_ok(HVC_ESR(0x10), 0x15ULL << 26)); /* the guest's exception was an SVC */
    CHECK(el2_pmu_fast_esr_ok(HVC_ESR(0x1c), 0x3ffffffULL));   /* EC 0, any ISS/IL */
}

TEST(sync_fast_class_over_every_ec_and_slot) {
    u32 counts[4] = {0};

    for (u64 ec2 = 0; ec2 < 64; ec2++)
        for (u64 iss = 0; iss < 0x30; iss++)
            for (u64 ec12 = 0; ec12 < 64; ec12++) {
                u64 esr2 = ec2 << 26 | BIT(25) | iss, esr12 = ec12 << 26 | BIT(25);
                enum el2_sync_fast_class want = EL2_SYNC_SLOW;

                if (ec2 == 0x1a && !(iss & 2))
                    want = EL2_SYNC_ERET;
                else if (ec2 == 0x16 && iss >= 0x10 && iss <= 0x1f && !((iss - 0x10) & 3))
                    want = ec12 == 0 ? EL2_SYNC_PMU : ec12 == 0x3c ? EL2_SYNC_SLOW : EL2_SYNC_BOUNCE;
                CHECK_EQ(el2_sync_fast_class(esr2, esr12), want);
                counts[want]++;
            }
    CHECK_EQ(counts[EL2_SYNC_ERET], 24 * 64); /* 24 of the 48 ISS values have bit 1 clear, for each ESR_EL12 class */
    CHECK_EQ(counts[EL2_SYNC_PMU], 4);
    CHECK_EQ(counts[EL2_SYNC_BOUNCE], 4 * 62);
}

TEST(fast_bound_is_shorter_while_an_nvme_tag_is_in_flight) {
    CHECK_EQ(el2_fast_bound_ticks(24000000, false), 2400);
    CHECK_EQ(el2_fast_bound_ticks(24000000, true), 240);
    CHECK_EQ(el2_fast_bound_ticks(1000000000, false), 100000);
}

/* ---- the displaced first word of a guest vector, performed at EL2 ---- */

#define VBAR_SYNC_SPX 0xfffff80200896a00ULL /* Windows 26300: VBAR + 0x200 */

static struct el2_vec_regs vec_regs(u64 *x, u64 pc)
{
    fill(x);
    return (struct el2_vec_regs){.x = x, .sp_el0 = 0xfffff801f8490000ULL, .sp = 0xfffff801fc5ab410ULL, .pc = pc};
}

TEST(vec_step_mrs_sp_el0_loads_xt_and_moves_past_it) {
    u64 x[31], want[31];
    struct el2_vec_regs r = vec_regs(x, VBAR_SYNC_SPX - 0x200);

    fill(want);
    want[18] = 0xfffff801f8490000ULL;
    CHECK(el2_vec_step(0xd5384112, &r)); /* mrs x18, sp_el0: Windows +0x000 */
    CHECK_MEM(x, want, sizeof x);
    CHECK_EQ(r.sp, 0xfffff801fc5ab410ULL);
    CHECK_EQ(r.pc, VBAR_SYNC_SPX - 0x200 + 4);
}

TEST(vec_step_mrs_into_xzr_writes_no_register) {
    u64 x[31], want[31];
    struct el2_vec_regs r = vec_regs(x, 0x1000);

    fill(want);
    CHECK(el2_vec_step(0xd538411f, &r)); /* mrs xzr, sp_el0 */
    CHECK_MEM(x, want, sizeof x);
    CHECK_EQ(r.pc, 0x1004);
}

TEST(vec_step_b_goes_to_its_target) {
    u64 x[31];
    struct el2_vec_regs r = vec_regs(x, 0x140636a00ULL);

    CHECK(el2_vec_step(0x1400049f, &r)); /* b 0x140637c7c: Windows +0x200 */
    CHECK_EQ(r.pc, 0x140637c7cULL);
}

TEST(vec_step_b_with_a_negative_offset_goes_backward) {
    u64 x[31];
    struct el2_vec_regs r = vec_regs(x, 0x140636a00ULL);

    CHECK(el2_vec_step(0x17ffffff, &r)); /* b .-4 */
    CHECK_EQ(r.pc, 0x140636a00ULL - 4);
}

TEST(vec_step_sub_sp_lowers_the_vector_sp) {
    u64 x[31], want[31];
    struct el2_vec_regs r = vec_regs(x, VBAR_SYNC_SPX + 0x200);

    fill(want);
    CHECK(el2_vec_step(0xd10dc3ff, &r)); /* sub sp, sp, #0x370: Windows +0x400 and +0x600 */
    CHECK_EQ(r.sp, 0xfffff801fc5ab410ULL - 0x370);
    CHECK_EQ(r.pc, VBAR_SYNC_SPX + 0x200 + 4);
    CHECK_MEM(x, want, sizeof x);
}

TEST(vec_step_sub_sp_honours_lsl_12) {
    u64 x[31];
    struct el2_vec_regs r = vec_regs(x, 0x1000);

    CHECK(el2_vec_step(0xd14007ff, &r)); /* sub sp, sp, #1, lsl #12 */
    CHECK_EQ(r.sp, 0xfffff801fc5ab410ULL - 0x1000);
}

/* el2_vec_step as it was before the sync vector shared its decode (the slow path's own, kept here as the oracle) */
static bool vec_step_ref(u32 insn, struct el2_vec_regs *r)
{
    if ((insn & ~0x1fu) == 0xd5384100u) {
        if ((insn & 0x1f) != 31)
            r->x[insn & 0x1f] = r->sp_el0;
        r->pc += 4;
        return true;
    }
    if ((insn & 0xfc000000u) == 0x14000000u) {
        r->pc += (u64)((s64)((u64)insn << 38) >> 36);
        return true;
    }
    if ((insn & 0xff8003ffu) == 0xd10003ffu) {
        u64 imm = (insn >> 10) & 0xfff;

        r->sp -= insn & BIT(22) ? imm << 12 : imm;
        r->pc += 4;
        return true;
    }
    return false;
}

static void fast_slot_same_as_ref(u32 insn)
{
    u64 xa[31], xb[31];
    struct el2_vec_regs a = vec_regs(xa, 0x140636a00ULL), b = vec_regs(xb, 0x140636a00ULL);
    struct el2_fast_slot s;
    bool known = el2_fast_slot_of(insn, a.pc, &s);

    CHECK_EQ(known, vec_step_ref(insn, &b));
    if (known)
        el2_fast_slot_apply(&s, &a);
    CHECK_MEM(xa, xb, sizeof xa);
    CHECK_EQ(a.sp, b.sp);
    CHECK_EQ(a.pc, b.pc);
}

TEST(fast_slot_is_the_displaced_word_the_slow_path_performs) {
    u32 w = 1;

    for (u32 rt = 0; rt < 32; rt++)
        fast_slot_same_as_ref(0xd5384100u | rt);
    for (u32 imm = 0; imm < 1 << 12; imm++) {
        fast_slot_same_as_ref(0xd10003ffu | imm << 10);
        fast_slot_same_as_ref(0xd10003ffu | imm << 10 | BIT(22));
    }
    for (u32 i = 0; i < 26; i++) {
        fast_slot_same_as_ref(0x14000000u | (1u << i));
        fast_slot_same_as_ref(0x14000000u | (0x3ffffffu & ~(1u << i)));
    }
    for (u32 i = 0; i < 2000000; i++) { /* anything else, and the near misses of each pattern */
        w ^= w << 13, w ^= w >> 17, w ^= w << 5;
        fast_slot_same_as_ref(w);
        fast_slot_same_as_ref((w & 0x00fffc00u) | 0xd10003ffu);
        fast_slot_same_as_ref((w & 0x03ffffffu) | 0x14000000u);
        fast_slot_same_as_ref((w & 0x0000001fu) | 0xd5384100u);
    }
}

TEST(vec_step_refuses_any_other_head_and_leaves_the_registers) {
    static const u32 heads[] = {
        0xcb2063ff, /* sub sp, sp, x0 */
        0xf10dc3ff, /* cmp sp, #0x370 (subs xzr) */
        0xd10dc3e0, /* sub x0, sp, #0x370 */
        0x510dc3ff, /* sub wsp, wsp, #0x370 */
        0xa9bf7bfd, /* stp x29, x30, [sp, #-16]! */
        0xd53c4100, /* mrs x0, sp_el1 */
        0x94000010, /* bl .+0x40 */
        0xd65f03c0, /* ret */
        0xd4001c62, /* hvc #0xe3: the s2-pmu probe vector */
    };
    u64 x[31], want[31];

    fill(want);
    for (u32 i = 0; i < sizeof heads / sizeof heads[0]; i++) {
        struct el2_vec_regs r = vec_regs(x, 0x1000);

        CHECK(!el2_vec_step(heads[i], &r));
        CHECK_MEM(x, want, sizeof x);
        CHECK_EQ(r.sp_el0, 0xfffff801f8490000ULL);
        CHECK_EQ(r.sp, 0xfffff801fc5ab410ULL);
        CHECK_EQ(r.pc, 0x1000);
    }
}

/* SCTLR_EL1 M, C and I with SPAN and DSSBS clear, and the NZCV/DIT bits an exception entry keeps */
#define SCTLR_PLAIN 0x1005ULL
#define PSTATE_KEPT (SPSR_N | SPSR_C | SPSR_DIT)

TEST(guest_vector_pstate_is_el1h_with_daif_masked) {
    CHECK_EQ(el2_guest_vector_pstate(PSTATE_KEPT | SPSR_M_EL1T, SCTLR_PLAIN | SCTLR_SPAN),
             PSTATE_KEPT | SPSR_D | SPSR_A | SPSR_I | SPSR_F | SPSR_M_EL1H);
    CHECK_EQ(el2_guest_vector_pstate(PSTATE_KEPT | SPSR_M_EL0, SCTLR_PLAIN | SCTLR_SPAN),
             PSTATE_KEPT | SPSR_D | SPSR_A | SPSR_I | SPSR_F | SPSR_M_EL1H);
}

TEST(guest_vector_pstate_clears_ss_il_uao_and_btype) {
    u64 p = el2_guest_vector_pstate(SPSR_SS | SPSR_IL | SPSR_UAO | SPSR_BTYPE | SPSR_M_EL1H,
                                    SCTLR_PLAIN | SCTLR_SPAN);

    CHECK_EQ(p & (SPSR_SS | SPSR_IL | SPSR_UAO | SPSR_BTYPE), 0);
}

TEST(guest_vector_pstate_sets_pan_unless_sctlr_span) {
    CHECK(el2_guest_vector_pstate(SPSR_M_EL1H, SCTLR_PLAIN) & SPSR_PAN);
    CHECK(!(el2_guest_vector_pstate(SPSR_M_EL1H, SCTLR_PLAIN | SCTLR_SPAN) & SPSR_PAN));
    CHECK(el2_guest_vector_pstate(SPSR_PAN | SPSR_M_EL1H, SCTLR_PLAIN | SCTLR_SPAN) & SPSR_PAN);
}

TEST(guest_vector_pstate_ssbs_is_sctlr_dssbs) {
    CHECK(!(el2_guest_vector_pstate(SPSR_SSBS | SPSR_M_EL1H, SCTLR_PLAIN) & SPSR_SSBS));
    CHECK(el2_guest_vector_pstate(SPSR_M_EL1H, SCTLR_PLAIN | SCTLR_DSSBS) & SPSR_SSBS);
}

/* ---- runtime instrumentation (spec 9): pure over the status page ---- */

#define ESR_OF_EC(ec) ((u64)(ec) << 26)

TEST(exits_are_counted_by_class_and_a_sync_exit_by_its_ec) {
    struct el2_status st = {0};
    u64 sync_total = 0;

    el2_exit_begin(&st, EL2_EXIT_SYNC, ESR_OF_EC(0x16) | 1, 0x1000, 100); /* hvc */
    el2_exit_begin(&st, EL2_EXIT_SYNC, ESR_OF_EC(0x16), 0x1004, 101);
    el2_exit_begin(&st, EL2_EXIT_SYNC, ESR_OF_EC(0x24), 0x1008, 102); /* data abort */
    el2_exit_begin(&st, EL2_EXIT_IRQ, ESR_OF_EC(0x3f), 0x100c, 103); /* the frame's ESR is stale for an IRQ */
    el2_exit_begin(&st, EL2_EXIT_FIQ, 0, 0x1010, 104);
    el2_exit_begin(&st, EL2_EXIT_FIQ, 0, 0x1014, 105);
    el2_exit_begin(&st, EL2_EXIT_SERR, 0, 0x1018, 106);
    CHECK_EQ(st.exit_count[EL2_EXIT_SYNC], 3);
    CHECK_EQ(st.exit_count[EL2_EXIT_IRQ], 1);
    CHECK_EQ(st.exit_count[EL2_EXIT_FIQ], 2);
    CHECK_EQ(st.exit_count[EL2_EXIT_SERR], 1);
    CHECK_EQ(st.exit_ec[0x16], 2);
    CHECK_EQ(st.exit_ec[0x24], 1);
    for (u32 i = 0; i < 64; i++)
        sync_total += st.exit_ec[i];
    CHECK_EQ(sync_total, 3); /* the IRQ's stale EC is in no bucket */
}

TEST(the_exit_ring_keeps_the_last_sixteen_non_fiq_exits_and_no_fiq) {
    struct el2_status st = {0};

    /* 20 synchronous exits, a FIQ after each: the FIQs (a tick every 10 ms of a stalled guest)
     * must not wash the ring out */
    for (u64 i = 0; i < 20; i++) {
        el2_exit_begin(&st, EL2_EXIT_SYNC, ESR_OF_EC(0x18) | i, 0x2000 + i, 1000 + i);
        el2_exit_begin(&st, EL2_EXIT_FIQ, 0, 0x9000, 2000 + i);
    }
    el2_exit_begin(&st, EL2_EXIT_IRQ, ESR_OF_EC(0x3f), 0x3000, 3000);
    CHECK_EQ(st.exit_ring_total, 21);
    /* the newest is the IRQ, with no ESR of its own */
    CHECK_EQ(st.exit_ring[20 & 15].cls, EL2_EXIT_IRQ);
    CHECK_EQ(st.exit_ring[20 & 15].esr, 0);
    CHECK_EQ(st.exit_ring[20 & 15].elr, 0x3000);
    CHECK_EQ(st.exit_ring[20 & 15].t, 3000);
    /* sync exit number 19 is the one before it, slot 19 & 15 = 3; exit number 4 was overwritten */
    CHECK_EQ(st.exit_ring[19 & 15].cls, EL2_EXIT_SYNC);
    CHECK_EQ(st.exit_ring[19 & 15].esr, ESR_OF_EC(0x18) | 19);
    CHECK_EQ(st.exit_ring[19 & 15].elr, 0x2013);
    CHECK_EQ(st.exit_ring[5 & 15].elr, 0x2005);
}

TEST(handler_time_is_summed_per_class_with_its_longest_exit) {
    struct el2_status st = {0};

    el2_exit_end(&st, EL2_EXIT_IRQ, 300);
    el2_exit_end(&st, EL2_EXIT_IRQ, 100);
    el2_exit_end(&st, EL2_EXIT_SYNC, 50);
    CHECK_EQ(st.exit_ticks[EL2_EXIT_IRQ], 400);
    CHECK_EQ(st.exit_ticks_max[EL2_EXIT_IRQ], 300);
    CHECK_EQ(st.exit_ticks[EL2_EXIT_SYNC], 50);
    CHECK_EQ(st.exit_ticks_max[EL2_EXIT_SYNC], 50);
    CHECK_EQ(st.exit_ticks[EL2_EXIT_FIQ], 0);
}

TEST(a_second_sample_is_the_delta_since_the_previous_one) {
    struct el2_status st = {.cntfrq = 1000};
    struct el2_sec_rec prev = {0};
    const struct el2_sec_rec *r;

    st.fiq_cntp = 5;
    st.fiq_cntv = 7;
    st.irq_ignored = 1;
    CHECK(!el2_sec_sample(&st, &prev, 5000)); /* the first call only starts the clock */
    CHECK_EQ(st.sec_total, 0);

    st.fiq_cntp += 30;
    st.fiq_cntv += 2;
    st.vgic_ppi_inject_cntp += 4;
    st.vgic_ppi_inject_cntv += 3;
    st.vgic_maint_eoi += 10;
    st.vgic_maint_uie += 1;
    st.vgic_maint_lrenpie += 2;
    st.vgic_maint_npie += 3;
    st.vgic_lr_fill += 40;
    st.vgic_lr_refill += 20;
    st.irq_ignored += 6;
    st.vgic_icc_trap += 8;
    st.exit_count[EL2_EXIT_SYNC] += 100;
    st.exit_count[EL2_EXIT_FIQ] += 101;
    st.exit_ticks[EL2_EXIT_SYNC] += 9000;
    st.exit_ticks[EL2_EXIT_IRQ] += 1000;
    CHECK(!el2_sec_sample(&st, &prev, 5999)); /* not a second yet */
    CHECK_EQ(st.sec_total, 0);
    CHECK(el2_sec_sample(&st, &prev, 6003));
    CHECK_EQ(st.sec_total, 1);
    r = &st.sec[0];
    CHECK_EQ(r->t, 6003);
    CHECK_EQ(r->dt, 1003);
    CHECK_EQ(r->fiq_timer, 32);
    CHECK_EQ(r->ppi_inject, 7);
    CHECK_EQ(r->maint, 16);
    CHECK_EQ(r->lr_fill, 40);
    CHECK_EQ(r->lr_refill, 20);
    CHECK_EQ(r->irq_ignored, 6);
    CHECK_EQ(r->icc_trap, 8);
    CHECK_EQ(r->exits, 201);
    CHECK_EQ(r->handler_ticks, 10000);

    /* the next sample is a delta again, not the cumulative value */
    st.fiq_cntv += 1;
    CHECK(el2_sec_sample(&st, &prev, 7010));
    r = &st.sec[1];
    CHECK_EQ(r->dt, 1007);
    CHECK_EQ(r->fiq_timer, 1);
    CHECK_EQ(r->lr_fill, 0);
    CHECK_EQ(r->exits, 0);
}

TEST(the_second_ring_keeps_the_latest_eight_samples) {
    struct el2_status st = {.cntfrq = 1000};
    struct el2_sec_rec prev = {0};

    el2_sec_sample(&st, &prev, 1);
    for (u64 i = 1; i <= 10; i++) {
        st.vgic_lr_fill += i; /* the delta of second i is i */
        CHECK(el2_sec_sample(&st, &prev, 1 + 1000 * i));
    }
    CHECK_EQ(st.sec_total, 10);
    /* sample k is in slot k & 7 and holds the delta k + 1: samples 8 and 9 overwrote slots 0 and 1 */
    CHECK_EQ(st.sec[(10 - 1) & 7].lr_fill, 10); /* the newest */
    CHECK_EQ(st.sec[0].lr_fill, 9);
    CHECK_EQ(st.sec[2].lr_fill, 3);
}

TEST(an_serror_keeps_its_esr_in_the_exit_ring) {
    struct el2_status st = {0};

    el2_exit_begin(&st, EL2_EXIT_SERR, ESR_OF_EC(0x2f) | 0x1234, 0x4000, 77); /* the ISS names the error */
    CHECK_EQ(st.exit_ring_total, 1);
    CHECK_EQ(st.exit_ring[0].cls, EL2_EXIT_SERR);
    CHECK_EQ(st.exit_ring[0].esr, ESR_OF_EC(0x2f) | 0x1234);
    CHECK_EQ(st.exit_ec[0x2f], 0); /* only a synchronous exit has an EC bucket */
}

/* ---- the VM snapshot, the PSCI entry state and the per-vCPU record ---- */

TEST(vcpu_regs_copy_vm_snapshot) {
    struct el2_guest_regs vm = {.hcr = 0x400032480002039ULL, .vtcr = 0x80033557, .vttbr = 0x10005000000,
                                .vpidr = 0x611f0640, .vmpidr = 0x80040000, .cntvoff = 5}, o;
    el2_vcpu_regs_for(&vm, 0x611f0650, 0x80010203, &o);
    CHECK_EQ(o.vpidr, 0x611f0650); CHECK_EQ(o.vmpidr, 0x80010203);
    CHECK_EQ(o.hcr, vm.hcr); CHECK_EQ(o.vttbr, vm.vttbr); CHECK_EQ(o.cntvoff, 5);
}

TEST(vcpu_regs_leave_the_snapshot_alone) {
    struct el2_guest_regs vm = {.vpidr = 1, .vmpidr = 2, .hacr = 7}, o;

    el2_vcpu_regs_for(&vm, 3, 4, &o);
    CHECK_EQ(vm.vpidr, 1);
    CHECK_EQ(vm.vmpidr, 2);
    CHECK_EQ(o.hacr, 7);
}

TEST(cpu_on_regs_are_the_psci_entry_state) {
    struct el1_entry_regs e;
    el1_cpu_on_regs_for(0x10110001000, 0x77, 0x10004000000, &e);
    CHECK_EQ(e.elr_el2, 0x10110001000); CHECK_EQ(e.x0, 0x77);
    CHECK_EQ(e.spsr_el2, SPSR_D | SPSR_A | SPSR_I | SPSR_F | SPSR_M_EL1H);
    CHECK_EQ(e.sctlr, 0x30D00800ULL); CHECK_EQ(e.vbar, 0x10004000000);
    CHECK_EQ(e.cntp_ctl, CNTx_CTL_IMASK); CHECK_EQ(e.cntv_ctl, CNTx_CTL_IMASK);
}

TEST(a_split_is_recorded_per_vcpu_with_the_last_ipa_and_esr) {
    static struct el2_vcpu v;

    el2_vcpu_note_split(&v, 0x10005273000ULL, 0x82000006ULL);
    CHECK_EQ(v.vsplits, 1);
    CHECK_EQ(v.split_ipa, 0x10005273000ULL);
    CHECK_EQ(v.split_esr, 0x82000006ULL);
    el2_vcpu_note_split(&v, 0x10005400000ULL, 0x92000006ULL);
    CHECK_EQ(v.vsplits, 2);
    CHECK_EQ(v.split_ipa, 0x10005400000ULL);
    CHECK_EQ(v.split_esr, 0x92000006ULL);
}

TEST(the_vcpu_table_is_sized_by_max_cpus) {
    CHECK_EQ(sizeof(el2_vcpu_ptr) / sizeof(el2_vcpu_ptr[0]), MAX_CPUS);
    CHECK_EQ(EL2_VCPU_OFF, 0); /* a zeroed vCPU is off */
}

TEST(the_asm_offsets_are_small_immediates_and_the_stack_is_last) {
    /* ldr/str/stp immediates of el2_guest_asm.S: host_sp is far below the 12-bit scaled limit, the stack top is
     * reached by mov/movk and does not depend on one add immediate */
    CHECK_EQ(offsetof(struct el2_vcpu, frame), 0);
    CHECK_EQ(offsetof(struct el2_vcpu, host_sp), EL2_STATE_HOST_SP);
    CHECK(EL2_STATE_HOST_SP + 8 + 8 * 12 < 4096);
    CHECK_EQ(offsetof(struct el2_vcpu, stack) + sizeof(((struct el2_vcpu *)0)->stack), EL2_STATE_STACK_TOP);
    CHECK(EL2_STATE_STACK_TOP < 0xffffffffULL);
    /* nothing lies behind the stack but the padding to the 16 KiB alignment of the struct */
    CHECK(sizeof(struct el2_vcpu) - EL2_STATE_STACK_TOP < 0x4000);
}

TEST(the_vm_locks_start_free_and_a_zeroed_lock_does_not) {
    spinlock_t zeroed = {0};

    /* the lock word is the maintainer's cpu index: a zeroed lock reads as held by cpu 0, and spin_lock on cpu 0 would take it as its own */
    CHECK_EQ(zeroed.lock, 0);
    CHECK_EQ(el2_vm_s2_lock.lock, -1);
    CHECK_EQ(el2_vm_s2_lock.count, 0);
    CHECK_EQ(el2_vm_proxy_lock.lock, -1);
    CHECK_EQ(el2_vm_proxy_lock.count, 0);
}

TEST(the_vcpu_structs_needed_are_all_but_the_boot_cores) {
    CHECK_EQ(el2_vcpus_extra(0, 0), 0);
    CHECK_EQ(el2_vcpus_extra(1, 0), 0); /* one vCPU is el2_state: nothing from the heap */
    CHECK_EQ(el2_vcpus_extra(2, 0), 1);
    CHECK_EQ(el2_vcpus_extra(16, 0), 15);
    CHECK_EQ(el2_vcpus_extra(16, 5), 15);
    CHECK_EQ(el2_vcpus_extra(1, 3), 1); /* a boot core outside the prefix: every vCPU needs a struct */
    CHECK_EQ(el2_vcpus_extra(MAX_CPUS + 8, 0), MAX_CPUS - 1);
}

/* The rule that keeps a vCPU struct (EL2's frame, host registers and stack) out of the guest's window: the same fit check the split
 * pool has, plus the 16 KiB alignment of struct el2_vcpu. */
TEST(the_vcpu_block_fits_below_the_window_and_clear_of_the_image) {
    u64 dram = EL2_S2_DRAM_BASE, win = 0x10110000000ULL;
    u64 img = dram + 0x4000000, img_size = 0x1000000;
    u64 bytes = 15 * sizeof(struct el2_vcpu);

    CHECK_EQ(sizeof(struct el2_vcpu) % SZ_16K, 0);
    CHECK(el2_vcpus_fit(dram + 0x8000000, bytes, win, img, img_size));
    CHECK(el2_vcpus_fit(win - bytes, bytes, win, img, img_size));                /* up to the window */
    CHECK(!el2_vcpus_fit(win - bytes + SZ_16K, bytes, win, img, img_size));      /* its tail in the window */
    CHECK(!el2_vcpus_fit(win, bytes, win, img, img_size));                       /* all of it in the window */
    CHECK(!el2_vcpus_fit(win + 0x1000000, bytes, win, img, img_size));           /* above the window */
    CHECK(!el2_vcpus_fit(dram + 0x8000000 + SZ_4K, bytes, win, img, img_size));  /* 4 KiB aligned only */
    CHECK(!el2_vcpus_fit(img - SZ_16K, bytes, win, img, img_size));              /* into the image */
    CHECK(!el2_vcpus_fit(img + SZ_16K, bytes, win, img, img_size));              /* inside the image */
    CHECK(el2_vcpus_fit(img + img_size, bytes, win, img, img_size));             /* behind it */
    CHECK(!el2_vcpus_fit(dram + 0x8000000, 0, win, img, img_size));              /* empty */
    CHECK(!el2_vcpus_fit(dram - SZ_16K, bytes, win, img, img_size));             /* below DRAM */
    CHECK(!el2_vcpus_fit(EL2_S2_DRAM_END - SZ_16K, bytes, EL2_S2_DRAM_END + 0x1000000, img, img_size)); /* past DRAM */
}

/* CPU_ON reaches the PSCI core once the guest has a second vCPU; CPU_SUSPEND never does. */
TEST(cpu_on_is_denied_only_for_a_one_vcpu_guest) {
    CHECK_EQ(el2_hvc_classify(0xC4000003, 1), EL2_HVC_PSCI_DENIED);
    CHECK_EQ(el2_hvc_classify(0x84000003, 1), EL2_HVC_PSCI_DENIED);
    CHECK_EQ(el2_hvc_classify(0xC4000003, 0), EL2_HVC_PSCI_DENIED);
    CHECK_EQ(el2_hvc_classify(0xC4000003, 2), EL2_HVC_PSCI);
    CHECK_EQ(el2_hvc_classify(0xC4000003, 16), EL2_HVC_PSCI);
    CHECK_EQ(el2_hvc_classify(0xC4000001, 16), EL2_HVC_PSCI_DENIED); /* CPU_SUSPEND */
    CHECK_EQ(el2_hvc_classify(0x84000001, 16), EL2_HVC_PSCI_DENIED);
    CHECK_EQ(el2_hvc_classify(0xC4000002, 1), EL2_HVC_PSCI);         /* CPU_OFF */
}

/* Every vCPU reads its own MPIDR: the affinity of its core under the VM's upper bits, so the MADT's value and the GICR's match. */
TEST(each_vcpu_has_its_own_mpidr) {
    u64 vm = 0x80000000ULL | 0x040000; /* vCPU0 as the launch core reads it: RES1 bit 31, Aff2 4 */

    CHECK_EQ(el2_vcpu_mpidr(vm, 0x040000), 0x80040000ULL);
    CHECK_EQ(el2_vcpu_mpidr(vm, 0x040001), 0x80040001ULL);
    CHECK_EQ(el2_vcpu_mpidr(vm, 0x040105), 0x80040105ULL);
    CHECK_EQ(el2_vcpu_mpidr(vm, 0x1000000040105ULL), 0x80040105ULL); /* nothing above Aff2 comes from the core */
    CHECK_EQ(el2_vcpu_mpidr(0, 0x040001), 0x040001ULL);
}

/* The first fatal on any vCPU owns the dump; the others stop silently. */
TEST(the_fatal_latch_goes_to_the_first_vcpu_only) {
    u32 latch = 0;

    CHECK_EQ(el2_fatal_latch_owner(&latch), -1);
    CHECK(el2_fatal_latch_take(&latch, 3));
    CHECK_EQ(el2_fatal_latch_owner(&latch), 3);
    CHECK(!el2_fatal_latch_take(&latch, 5));
    CHECK(!el2_fatal_latch_take(&latch, 3));
    CHECK_EQ(el2_fatal_latch_owner(&latch), 3);
    latch = 0;
    CHECK(el2_fatal_latch_take(&latch, 0)); /* vCPU 0 is a valid owner */
    CHECK_EQ(el2_fatal_latch_owner(&latch), 0);
}

static u32 kicked[MAX_CPUS], kicks;
static void kick_one(u32 cpu)
{
    kicked[kicks++] = cpu;
}

/* The latch winner halts every other vCPU that exists and kicks it so it leaves the guest; it neither halts nor kicks itself. */
TEST(a_fatal_halts_and_kicks_every_other_vcpu) {
    static struct el2_vcpu a, b, c;
    struct el2_vcpu *tbl[MAX_CPUS] = {&a, &b, NULL, &c};

    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    memset(&c, 0, sizeof c);
    kicks = 0;
    el2_vcpus_halt_others(tbl, MAX_CPUS, 1, kick_one);
    CHECK(a.halt && !b.halt && c.halt);
    CHECK_EQ(kicks, 2);
    CHECK_EQ(kicked[0], 0);
    CHECK_EQ(kicked[1], 3);
}

/* The owner of the latch prints only once every vCPU that was in the guest has acknowledged its halt; one that is off does not count. */
TEST(the_dump_waits_for_every_running_vcpu_to_halt) {
    static struct el2_vcpu a, b, c, d;
    struct el2_vcpu *tbl[MAX_CPUS] = {&a, &b, NULL, &c, &d};

    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    memset(&c, 0, sizeof c);
    memset(&d, 0, sizeof d);
    a.run = EL2_VCPU_ON; /* the owner itself: never waited for */
    b.run = EL2_VCPU_WFI;
    c.run = EL2_VCPU_OFF; /* parked in the CPU_OFF loop, cannot acknowledge */
    d.run = EL2_VCPU_ON_PENDING;
    CHECK(!el2_vcpus_all_halted(tbl, MAX_CPUS, 0));
    b.halted = 1;
    CHECK(!el2_vcpus_all_halted(tbl, MAX_CPUS, 0)); /* a vCPU about to enter is waited for too */
    d.halted = 1;
    CHECK(el2_vcpus_all_halted(tbl, MAX_CPUS, 0));
    CHECK(!el2_vcpus_all_halted(tbl, MAX_CPUS, 1)); /* seen from b, the owner a has not halted */
}

/* A doorbell IPI goes to a core that is in the guest or in the wait, never to a parked, starting or dead one. */
TEST(the_doorbell_rings_only_vcpus_in_the_guest_or_the_wait) {
    CHECK(el2_run_takes_doorbell(EL2_VCPU_ON));
    CHECK(el2_run_takes_doorbell(EL2_VCPU_WFI));
    CHECK(!el2_run_takes_doorbell(EL2_VCPU_OFF));
    CHECK(!el2_run_takes_doorbell(EL2_VCPU_ON_PENDING));
    CHECK(!el2_run_takes_doorbell(EL2_VCPU_PARKED));
}

/* The per-vCPU numbers are in the vCPU's own status page too, where `monitor el2` reads them. */
TEST(a_split_is_mirrored_into_the_status_page) {
    static struct el2_vcpu v;

    memset(&v, 0, sizeof v);
    v.idx = 4;
    el2_vcpu_note_split(&v, 0x10004800000ULL, 0x92000007);
    el2_vcpu_note_split(&v, 0x10005200000ULL, 0x92000047);
    CHECK_EQ(v.status.vsplits, 2);
    CHECK_EQ(v.status.split_ipa, 0x10005200000ULL);
    CHECK_EQ(v.status.split_esr, 0x92000047);
    CHECK_EQ(v.status.vcpu_idx, 0); /* el2_vcpu_prepare writes the index; the split does not */
    CHECK_EQ(offsetof(struct el2_status, split_esr), offsetof(struct el2_status, vcpu_idx) + 24);
    CHECK(EL2_STATUS_VCPUS >= MAX_CPUS);
}

TEST(a_vcpu_summary_row_collects_the_status_page_and_the_counters) {
    static struct el2_vcpu v;

    memset(&v, 0, sizeof v);
    v.idx = 1;
    v.run = EL2_VCPU_WFI;
    v.status.ticks = 40;
    v.status.exit_count[0] = 7;
    v.status.exit_count[2] = 5;
    v.status.wfi_traps = 3;
    v.status.vgic_sgi_trap = 2;
    v.status.last_esr = 0x5a000000;
    el2_vcpu_note_split(&v, 0x10005273000ULL, 0x92000047);
    el2_vcpu_counts[1].sgi_rx = 6;
    el2_vcpu_counts[1].psci_on = 1;
    el2_vcpu_counts[1].sgi_lr = 7;
    el2_vcpu_counts[1].sgi_taken = 6;
    el2_vcpu_counts[1].hint_wakes = 11;
    el2_vcpu_counts[1].pend_wakes = 9;
    v.status.vgic_ppi_inject_cntv = 300;
    v.status.vgic_maint_eoi = 4;
    v.status.vgic_maint_uie = 3;
    v.status.vgic_maint_lrenpie = 2;
    v.status.vgic_maint_npie = 1;
    v.status.vgic_mmio_write = 1072;
    v.status.vgic_isenabler0 = 0x08000000;
    v.status.gexc.pc = 0xfffff80403e56c30ULL;
    v.status.gexc.elr = 0xfffff80403e56c4cULL;
    v.actlr = 0x12;
    v.actlr_readback = 0x22;
    v.actlr_last_write = 0x10;
    v.actlr_reads = 13;
    v.actlr_writes = 14;
    v.aidr = BIT(23) | BIT(9) | BIT(19);
    v.actlr_mask = 0x72;
    v.actlr_el2 = 0xc72;
    v.actlr_el2_readback = 0xc02; /* partial stick: the gate passed, the fields carry the evidence */
    v.actlr_el2_explicit_readback = 0xc72;
    v.actlr_refused = EL2_TSO_REFUSED_NOSTICK;
    v.h2_actlr_attempted = true; /* the write ran before the sticky refusal: the restore must write back */
    el2_vcpu_sum_publish(&v, 0x040001);
    CHECK_EQ(el2_vcpu_sums[1].seq & 1, 0);
    CHECK_EQ(el2_vcpu_sums[1].cpu, 1);
    CHECK_EQ(el2_vcpu_sums[1].mpidr, 0x040001);
    CHECK_EQ(el2_vcpu_sums[1].state, EL2_SUM_WFI);
    CHECK_EQ(el2_vcpu_sums[1].ticks, 40);
    CHECK_EQ(el2_vcpu_sums[1].exits, 12);
    CHECK_EQ(el2_vcpu_sums[1].wfi, 3);
    CHECK_EQ(el2_vcpu_sums[1].sgi_tx, 2);
    CHECK_EQ(el2_vcpu_sums[1].sgi_rx, 6);
    CHECK_EQ(el2_vcpu_sums[1].splits, 1);
    CHECK_EQ(el2_vcpu_sums[1].psci_on, 1);
    CHECK_EQ(el2_vcpu_sums[1].last_esr, 0x5a000000);
    CHECK_EQ(el2_vcpu_sums[1].split_ipa, 0x10005273000ULL);
    CHECK_EQ(el2_vcpu_sums[1].split_esr, 0x92000047);
    CHECK_EQ(el2_vcpu_sums[1].sgi_lr, 7);
    CHECK_EQ(el2_vcpu_sums[1].sgi_taken, 6);
    CHECK_EQ(el2_vcpu_sums[1].ppi_cntv, 300);
    CHECK_EQ(el2_vcpu_sums[1].maint, 10);
    CHECK_EQ(el2_vcpu_sums[1].mmio_w, 1072);
    CHECK_EQ(el2_vcpu_sums[1].isenabler0, 0x08000000);
    CHECK_EQ(el2_vcpu_sums[1].gpc, 0xfffff80403e56c30ULL);
    CHECK_EQ(el2_vcpu_sums[1].gelr, 0xfffff80403e56c4cULL);
    CHECK_EQ(el2_vcpu_sums[1].hint_wakes, 11);
    CHECK_EQ(el2_vcpu_sums[1].pend_wakes, 9);
    CHECK_EQ(el2_vcpu_sums[1].actlr, 0x12);
    CHECK_EQ(el2_vcpu_sums[1].actlr_readback, 0x22);
    CHECK_EQ(el2_vcpu_sums[1].actlr_last_write, 0x10);
    CHECK_EQ(el2_vcpu_sums[1].actlr_reads, 13);
    CHECK_EQ(el2_vcpu_sums[1].actlr_writes, 14);
    CHECK_EQ(el2_vcpu_sums[1].aidr, BIT(23) | BIT(9) | BIT(19));
    CHECK_EQ(el2_vcpu_sums[1].actlr_mask, 0x72);
    CHECK_EQ(el2_vcpu_sums[1].actlr_el2, 0xc72);
    CHECK_EQ(el2_vcpu_sums[1].actlr_el2_readback, 0xc02);
    CHECK_EQ(el2_vcpu_sums[1].actlr_el2_explicit_readback, 0xc72);
    CHECK_EQ(el2_vcpu_sums[1].actlr_refused, EL2_TSO_REFUSED_NOSTICK);
    CHECK_EQ(el2_vcpu_sums[0].seq, 0); /* another row untouched */
}

TEST(a_summary_row_keeps_an_even_seq_across_writes_by_its_own_core) {
    static struct el2_vcpu v;

    memset(&v, 0, sizeof v);
    v.idx = 2;
    for (int i = 0; i < 5; i++) {
        v.run = (i & 1) ? EL2_VCPU_WFI : EL2_VCPU_OFF;
        el2_vcpu_sum_publish(&v, 0x040002);
        CHECK_EQ(el2_vcpu_sums[2].seq & 1, 0);
    }
    CHECK_EQ(el2_vcpu_sums[2].seq, 10); /* two per write; a CPU_ON caller never adds a third writer (el2_smp_cpu_on does not publish) */
}
