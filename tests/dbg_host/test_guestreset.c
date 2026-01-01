// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GUEST_RESET_HOLD: which hvc function ids are a reset or power-off request, and the console line. */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "guest_reset.h"

TEST(system_reset_off_and_reset2_are_requests_in_both_spellings) {
    CHECK_EQ(guest_reset_classify(0x84000009), GUEST_RESET_SYSTEM_RESET);
    CHECK_EQ(guest_reset_classify(0xC4000009), GUEST_RESET_SYSTEM_RESET);
    CHECK_EQ(guest_reset_classify(0x84000008), GUEST_RESET_SYSTEM_OFF);
    CHECK_EQ(guest_reset_classify(0xC4000008), GUEST_RESET_SYSTEM_OFF);
    CHECK_EQ(guest_reset_classify(0x84000012), GUEST_RESET_SYSTEM_RESET2);
    CHECK_EQ(guest_reset_classify(0xC4000012), GUEST_RESET_SYSTEM_RESET2);
}

TEST(other_psci_calls_and_foreign_ids_are_not) {
    CHECK_EQ(guest_reset_classify(0x84000000), GUEST_RESET_NONE); /* VERSION */
    CHECK_EQ(guest_reset_classify(0x84000002), GUEST_RESET_NONE); /* CPU_OFF */
    CHECK_EQ(guest_reset_classify(0xC4000003), GUEST_RESET_NONE); /* CPU_ON */
    CHECK_EQ(guest_reset_classify(0x8400000A), GUEST_RESET_NONE); /* PSCI_FEATURES */
    CHECK_EQ(guest_reset_classify(0xC6000000), GUEST_RESET_NONE); /* OpenBoot's own range */
    CHECK_EQ(guest_reset_classify(0x83000009), GUEST_RESET_NONE); /* the number alone is not enough */
    CHECK_EQ(guest_reset_classify(0x9), GUEST_RESET_NONE);
    CHECK_EQ(guest_reset_classify(0), GUEST_RESET_NONE);
    /* the upper half of x0 is part of the id here, as in el2_hvc_classify */
    CHECK_EQ(guest_reset_classify(0x0000000184000009ULL), GUEST_RESET_NONE);
}

TEST(names) {
    CHECK_EQ(strcmp(guest_reset_name(GUEST_RESET_SYSTEM_RESET), "SYSTEM_RESET"), 0);
    CHECK_EQ(strcmp(guest_reset_name(GUEST_RESET_SYSTEM_RESET2), "SYSTEM_RESET2"), 0);
    CHECK_EQ(strcmp(guest_reset_name(GUEST_RESET_SYSTEM_OFF), "SYSTEM_OFF"), 0);
    CHECK_EQ(strcmp(guest_reset_name(GUEST_RESET_NONE), "none"), 0);
}

TEST(the_console_line_is_exactly_this) {
    char buf[200];

    snprintf(buf, sizeof(buf), GUEST_RESET_LINE_FMT, guest_reset_name(GUEST_RESET_SYSTEM_RESET), 0x84000009UL, 0UL,
             0UL, 0UL, 0xfffff80012345678UL, 0xfffff80012345670UL);
    CHECK_EQ(strcmp(buf, "\n!!! EL2 GUEST RESET HOLD: SYSTEM_RESET fid=0x84000009 x1=0x0 x2=0x0 x3=0x0 "
                         "pc=0xfffff80012345678 lr=0xfffff80012345670 guest parked\n"),
             0);
}
