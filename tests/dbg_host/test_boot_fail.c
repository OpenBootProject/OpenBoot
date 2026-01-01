// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* boot_fail.h: what a failed boot does next (design C, P0). */
#include "dbg_test.h"
#include "boot_fail.h"
#include "boot_policy.h"
#define OPENBOOT_HANDOFF_STANDALONE
#include "../../uefi/OpenBootPkg/Include/OpenBootHandoff.h"

TEST(fail_dark_outcomes) {
    CHECK_EQ(boot_fail_next(BOOT_E2_NVME_DOWN,      HOLD_DARK, 0, 0), FAIL_RESTART);
    CHECK_EQ(boot_fail_next(BOOT_E4_FATAL_EARLY,    HOLD_DARK, 1, 0), FAIL_RESTART);
    CHECK_EQ(boot_fail_next(BOOT_E5_FATAL_LATE,     HOLD_DARK, 1, 2), FAIL_RESTART);
    CHECK_EQ(boot_fail_next(BOOT_E6_FD_BAD,         HOLD_DARK, 0, 0), FAIL_MENU);
    CHECK_EQ(boot_fail_next(BOOT_E3_NOTHING_STARTED,HOLD_DARK, 1, 0), FAIL_RESTART);
    CHECK_EQ(boot_fail_next(BOOT_E3_NOTHING_STARTED,HOLD_DARK, 0, 1), FAIL_MENU); /* before the launch: the menu exists */
}

/* I1: after the launch there is no menu. A second E3 in a row must restart (and be counted), or the vCPU parks forever and the count stops at 1. */
TEST(fail_e3_after_launch_never_maps_to_menu) {
    for (u8 fails = 0; fails <= 15; fails++)
        CHECK_EQ(boot_fail_next(BOOT_E3_NOTHING_STARTED, HOLD_DARK, 1, fails), FAIL_RESTART);
}

/* The 3-failures-to-menu rule is reachable for E3: each launched E3 restarts and the count rises, then boot_policy stops the unattended boot. */
TEST(e3_failures_reach_the_menu_through_the_count) {
    u8 fails = 0;
    char v[8];

    for (u8 boot = 1; boot <= 3; boot++) {
        CHECK(fails < BOOT_FAILS_TO_MENU);
        CHECK_EQ(boot_fail_next(BOOT_E3_NOTHING_STARTED, HOLD_DARK, 1, fails), FAIL_RESTART);
        CHECK(boot_fail_next_count(BOOT_E3_NOTHING_STARTED, fails, v, sizeof v));
        fails++;
    }
    CHECK_EQ(fails, BOOT_FAILS_TO_MENU);
}

TEST(fail_no_target_is_menu_even_after_failures) {
    CHECK_EQ(boot_fail_next(BOOT_E1_NO_TARGET, HOLD_DARK, 0, 0), FAIL_MENU);
    CHECK_EQ(boot_fail_next(BOOT_E1_NO_TARGET, HOLD_DARK, 0, 5), FAIL_MENU);
}

TEST(fail_stays_when_debugged) {
    CHECK_EQ(boot_fail_next(BOOT_E4_FATAL_EARLY, HOLD_DEBUG, 1, 0), FAIL_STAY);
    CHECK_EQ(boot_fail_next(BOOT_E5_FATAL_LATE,  HOLD_HELD,     1, 0), FAIL_STAY);
    CHECK_EQ(boot_fail_next(BOOT_E2_NVME_DOWN,   HOLD_DEBUG, 0, 0), FAIL_MENU);
}

/* "Windows is up" (the signal install-run.sh uses): the vector base is a kernel address and all but one of the guest's CPUs are on. */
TEST(fail_kernel_up_needs_kernel_vbar_and_all_but_one_cpus) {
    CHECK(boot_fail_kernel_up(0xfffff802baa36800ULL, 15, 16));
    CHECK(boot_fail_kernel_up(0xfffff802baa36800ULL, 16, 16));
    CHECK(!boot_fail_kernel_up(0xfffff802baa36800ULL, 14, 16));
    CHECK(!boot_fail_kernel_up(0x10110000800ULL, 16, 16)); /* the firmware's own vectors */
    CHECK(!boot_fail_kernel_up(0, 16, 16));
    CHECK(boot_fail_kernel_up(0xfffff802baa36800ULL, 0, 1)); /* a one-vCPU guest */
}

/* ob-lastfail: E<n>:<count>, counted for E2, E3, E4 only (E1 and E6 stop in the menu at once, E5 never leads to the menu, E8 is a developer boot, 7 is retired) */
TEST(lastfail_counts) {
    char v[8];

    CHECK(boot_fail_next_count(4, 1, v, sizeof v));
    CHECK_STR(v, "E4:2");
    CHECK(boot_fail_next_count(2, 15, v, sizeof v));
    CHECK_STR(v, "E2:15");
    CHECK(boot_fail_next_count(3, 0, v, sizeof v));
    CHECK_STR(v, "E3:1");
    CHECK(!boot_fail_next_count(7, 2, v, sizeof v)); /* code 7 (the macOS one-shot counter) is retired: OpenBoot never counts macOS starts */
    CHECK(!boot_fail_next_count(5, 0, v, sizeof v));
    CHECK(!boot_fail_next_count(1, 0, v, sizeof v));
    CHECK(!boot_fail_next_count(6, 0, v, sizeof v));
    CHECK(!boot_fail_next_count(4, 1, v, 4)); /* does not fit: no value, never a cut one */
}

TEST(lastfail_cleared_on_clean_reset) {
    CHECK(boot_fail_clear_on_reset(1, 2));
    CHECK(!boot_fail_clear_on_reset(0, 2)); /* Windows was not up for 60 s: the failures stay counted */
    CHECK(!boot_fail_clear_on_reset(1, 0)); /* nothing counted: nothing written */
}

/* a boot that launches and reaches SYSTEM_RESET with no failure behind it asks for no write at all (policy and launch never write either) */
TEST(no_write_on_success) {
    char v[8];

    for (u8 up = 0; up < 2; up++)
        CHECK(!boot_fail_clear_on_reset(up, 0));
    for (u8 code = BOOT_E1_NO_TARGET; code <= BOOT_E6_FD_BAD; code++)
        if (code != BOOT_E2_NVME_DOWN && code != BOOT_E3_NOTHING_STARTED && code != BOOT_E4_FATAL_EARLY)
            CHECK(!boot_fail_next_count(code, 0, v, sizeof v));
}

/* The firmware's failure report (HVC OPENBOOT_HVC_FID_BOOT_FAIL, x1 = reason): every reason the firmware sends has an EL2 meaning, and a loader that
 * returned is not a silent dead loop. */
TEST(firmware_reasons_map_to_failures) {
    u8 code = 0;
    const char *text = 0;

    CHECK_EQ(BOOT_FW_NOTHING_STARTED, OPENBOOT_BOOT_FAIL_NOTHING_STARTED); /* the two sides spell one number */
    CHECK_EQ(BOOT_FW_LOADER_RETURNED, OPENBOOT_BOOT_FAIL_LOADER_RETURNED);
    CHECK_EQ(BOOT_FW_NO_RECORD, OPENBOOT_BOOT_FAIL_NO_RECORD);
    CHECK(boot_fail_from_firmware(OPENBOOT_BOOT_FAIL_NOTHING_STARTED, &code, &text));
    CHECK_EQ(code, BOOT_E3_NOTHING_STARTED);
    CHECK_STR(text, "firmware: nothing started");
    CHECK(boot_fail_from_firmware(OPENBOOT_BOOT_FAIL_LOADER_RETURNED, &code, &text));
    CHECK_EQ(code, BOOT_E3_NOTHING_STARTED); /* same treatment: restart and count, the menu from the third */
    CHECK_STR(text, "firmware: loader returned");
    CHECK(boot_fail_from_firmware(OPENBOOT_BOOT_FAIL_NO_RECORD, &code, &text));
    CHECK_EQ(code, BOOT_E8_NO_RECORD);
    CHECK_STR(text, "firmware: boot ended, no record");
    CHECK(!boot_fail_from_firmware(0, &code, &text));
    CHECK(!boot_fail_from_firmware(6, &code, &text));
    CHECK(!boot_fail_from_firmware(0x100000003ull, &code, &text)); /* no truncation to a known code */
}

/* The developer boot's end never restarts and is never counted, cable or not: a reset would only repeat the same boot. */
TEST(no_record_end_never_restarts_or_counts) {
    char v[8];

    for (u8 launched = 0; launched < 2; launched++) {
        CHECK_EQ(boot_fail_next(BOOT_E8_NO_RECORD, HOLD_DARK, launched, 0), FAIL_MENU);
        CHECK(boot_fail_next(BOOT_E8_NO_RECORD, HOLD_DEBUG, launched, 0) != FAIL_RESTART);
    }
    CHECK(!boot_fail_next_count(BOOT_E8_NO_RECORD, 0, v, sizeof v));
}
