// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The pure side of "monitor actlr-try" (tso_actlr_try.h): the AIDR bit-23 mask selector, the
 * refusal codes (a guarded-read fault is a capability refusal, no write; an override mismatched
 * against the AIDR class; the sticky gate after an attempted write) and the exact one-line
 * ACTLR-TRY answer format. No hardware: the selectors are el2_guest_cfg.h's pure functions and
 * the format is a pure function of the result struct. */
#include <string.h>
#include "dbg_test.h"
#include "tso_actlr_try.h"

#define CAPABLE_AFP    (BIT(9) | BIT(19) | BIT(23))
#define CAPABLE_LEGACY (BIT(9) | BIT(19))

TEST(actlr_try_selector_is_the_pure_aidr_bit23_choice) {
    CHECK_EQ(el2_tso_mask_selected(CAPABLE_AFP, 0), 0x72);
    CHECK_EQ(el2_tso_mask_selected(CAPABLE_LEGACY, 0), 0x12);
    CHECK_EQ(el2_tso_mask_selected(CAPABLE_AFP, 0x40), 0x40);  /* a reviewed AFP isolation override wins */
    CHECK_EQ(el2_tso_mask_selected(CAPABLE_LEGACY, 0x10), 0x10);
    CHECK_EQ(el2_tso_mask_selected(CAPABLE_AFP, 0x10), 0);     /* override mismatched: refused, no mask */
    CHECK_EQ(el2_tso_mask_selected(BIT(23), 0), 0);            /* incapable: never forces, never writes */
}

TEST(actlr_try_guard_fault_is_a_capability_refusal_and_selects_no_mask) {
    /* hw-tso-h2 section 2: the AIDR read itself may fault; then no ACTLR write can run (code 1)
     * and the run must report it the same way a bits-9/19-clear AIDR is reported */
    CHECK_EQ(el2_tso_refusal_of_aidr(0, false, 0), EL2_TSO_REFUSED_CAPABILITY);
    CHECK_EQ(el2_tso_refusal_of_aidr(CAPABLE_AFP, false, 0), EL2_TSO_REFUSED_CAPABILITY); /* the fault outranks a capable AIDR */
    CHECK_EQ(el2_tso_refusal_of_aidr(CAPABLE_AFP, false, 0x40), EL2_TSO_REFUSED_CAPABILITY);
    CHECK_EQ(el2_tso_refusal_of_aidr(BIT(23), true, 0), EL2_TSO_REFUSED_CAPABILITY);
    CHECK_EQ(el2_tso_refusal_of_aidr(CAPABLE_AFP, true, 0), EL2_TSO_OK);
    CHECK_EQ(el2_tso_refusal_of_aidr(CAPABLE_AFP, true, 0x10), EL2_TSO_REFUSED_OVERRIDE);
    /* what the run then selects and prints: aidr 0 (undef in the line), mask 0, no write */
    CHECK_EQ(el2_tso_aidr_or_none(CAPABLE_AFP, false), 0);
    CHECK_EQ(el2_tso_mask_selected(el2_tso_aidr_or_none(CAPABLE_AFP, false), 0), 0);
}

TEST(actlr_try_sticky_gate_refuses_only_when_no_selected_bit_changed) {
    /* H1's exact outcome: intended 0xc72 over baseline 0xc00, read-back 0xc00: nothing stuck */
    CHECK(el2_tso_no_stick(0xc00, 0xc72, 0xc00));
    CHECK(!el2_tso_no_stick(0xc00, 0xc72, 0xc02)); /* one selected bit stuck: not refused */
    CHECK(!el2_tso_no_stick(0xc72, 0xc72, 0xc72)); /* baseline already holds the mask: not judged by change */
}

TEST(actlr_try_format_is_one_stable_line) {
    char buf[256];
    const struct tso_actlr_try_result r = {
        .aidr_ok = true,
        .aidr = 0x8800000000000000ULL,
        .mask = 0x72,
        .baseline_ok = true,
        .baseline = 0xc00,
        .intended = 0xc72,
        .wrote = true,
        .readback_ok = true,
        .readback = 0xc72,
        .explicit_ok = true,
        .explicit_readback = 0xc72,
        .el12_ok = true,
        .el12_readback = 0x30d,
        .restored = true,
        .refused = EL2_TSO_OK,
        .el12_wrote = true,
        .el12_intended = 0x37f,
        .el12_after_ok = true,
        .el12_after = 0x37f,
        .el12_restored = true,
    };

    CHECK_EQ(tso_actlr_try_format(buf, sizeof buf, &r), strlen(buf));
    CHECK_STR(buf, "ACTLR-TRY aidr=0x8800000000000000 mask=0x72 baseline=0xc00 intended=0xc72 "
                   "readback=0xc72 explicit_readback=0xc72 el12_readback=0x30d restored=1 refused=0 "
                   "el12_intended=0x37f el12_after=0x37f el12_restored=1");
}

TEST(actlr_try_format_marks_faulted_reads_undef_and_a_refusal) {
    char buf[256];
    struct tso_actlr_try_result r = {0};

    /* a guarded AIDR fault: no write ran, nothing to restore, refused=1, no made-up zeros */
    r.refused = el2_tso_refusal_of_aidr(0, false, 0);
    r.restored = true;
    r.el12_restored = true;
    tso_actlr_try_format(buf, sizeof buf, &r);
    CHECK_STR(buf, "ACTLR-TRY aidr=undef mask=0x0 baseline=undef intended=undef readback=undef "
                   "explicit_readback=undef el12_readback=undef restored=1 refused=1 el12_intended=undef el12_after=undef el12_restored=1");

    /* an override refusal on a good read: aidr prints, the mask is 0, still no write */
    memset(&r, 0, sizeof r);
    r.aidr_ok = true;
    r.aidr = CAPABLE_AFP;
    r.refused = el2_tso_refusal_of_aidr(r.aidr, true, 0x10);
    r.restored = true;
    r.el12_restored = true;
    tso_actlr_try_format(buf, sizeof buf, &r);
    CHECK_STR(buf, "ACTLR-TRY aidr=0x880200 mask=0x0 baseline=undef intended=undef "
                   "readback=undef explicit_readback=undef el12_readback=undef restored=1 refused=2 el12_intended=undef el12_after=undef el12_restored=1");
}

TEST(actlr_try_format_shows_a_sticky_refusal_after_the_write) {
    char buf[256];
    const struct tso_actlr_try_result r = {
        .aidr_ok = true,
        .aidr = CAPABLE_AFP,
        .mask = 0x72,
        .baseline_ok = true,
        .baseline = 0xc00,
        .intended = 0xc72,
        .wrote = true, /* the write ran: intended/readback are real, the restore ran */
        .readback_ok = true,
        .readback = 0xc00, /* nothing stuck */
        .explicit_ok = true,
        .explicit_readback = 0xc00,
        .el12_ok = false, /* the EL1-bank read faulted: undef, never a made-up 0 */
        .restored = true,
        .refused = EL2_TSO_REFUSED_NOSTICK,
        .el12_restored = true,
    };

    tso_actlr_try_format(buf, sizeof buf, &r);
    CHECK_STR(buf, "ACTLR-TRY aidr=0x880200 mask=0x72 baseline=0xc00 intended=0xc72 "
                   "readback=0xc00 explicit_readback=0xc00 el12_readback=undef restored=1 refused=3 el12_intended=undef el12_after=undef el12_restored=1");
}
