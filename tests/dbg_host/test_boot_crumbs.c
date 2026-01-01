// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* boot_crumbs_core.c: the two reset-reason lines the boot prints (iBoot's PMU scratchpad bytes and its breadcrumb strings from /chosen). Reading the PMU
 * over SPMI and the ADT is glue (boot_crumbs.c): proven on the hardware, not here. */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "boot_crumbs_core.h"

TEST(the_pmu_line_has_the_sixteen_bytes_and_the_named_ones) {
    char b[300];
    struct crumb_pmu in = {.ok = true, .scrpad = 0xf800, .sid = 0xe};
    static const u8 v[16] = {0x11, 0x22, 0x03, 0x44, 0, 0, 0, 0, 0xa0, 0xa1, 0xa2, 0xa3, 0, 0, 0, 0x27};

    memcpy(in.b, v, 16);
    crumb_fmt_pmu(b, sizeof b, &in);
    CHECK_STR(b, "reset: pmu 0xe scratch 0xf800: 11 22 03 44 00 00 00 00 a0 a1 a2 a3 00 00 00 27 (boot_stage=22 error_count=3 error_stage=44 boot_state=27)");
}

TEST(the_pmu_line_says_why_when_it_could_not_read) {
    char b[300];
    struct crumb_pmu in = {.ok = false};

    snprintf(in.why, sizeof in.why, "no primary SPMI PMU");
    crumb_fmt_pmu(b, sizeof b, &in);
    CHECK_STR(b, "reset: pmu scratchpad not read: no primary SPMI PMU");
}

TEST(a_short_breadcrumb_string_is_printed_whole) {
    char b[400];
    static const char s[] = "<BOOT> 20022 20028(1) 1d001d(1)";

    crumb_fmt_iboot(b, sizeof b, "one", s, sizeof s, false);
    CHECK_STR(b, "reset: iboot breadcrumbs one (32 B): <BOOT> 20022 20028(1) 1d001d(1)");
}

TEST(a_long_one_keeps_its_end_for_the_stage_that_matters) {
    char b[400], s[1008];

    for (int i = 0; i < 1008; i++)
        s[i] = 'a' + i % 26;
    s[1007] = 0;
    crumb_fmt_iboot(b, sizeof b, "two", s, sizeof s, true);
    CHECK(strstr(b, "reset: iboot breadcrumbs two (1008 B): ..."));
    CHECK(strlen(b) < 250);
    CHECK_EQ((unsigned char)b[strlen(b) - 1], s[1006]); /* the tail is there */
    crumb_fmt_iboot(b, sizeof b, "two", s, sizeof s, false); /* from the start, cut */
    CHECK(strstr(b, "(1008 B): abcdef"));
    CHECK(strlen(b) < 250);
    CHECK_STR(b + strlen(b) - 3, "...");
}

TEST(control_and_non_ascii_bytes_never_reach_the_console) {
    char b[200];
    static const char s[] = "ok\x01\x7f\xc3\xa9\n\rz";

    crumb_fmt_iboot(b, sizeof b, "one", s, sizeof s, false);
    CHECK(strstr(b, ": ok......z") != NULL);
    for (const char *p = b; *p; p++)
        CHECK((unsigned char)*p >= 0x20 && (unsigned char)*p < 0x7f);
}

TEST(a_missing_or_empty_property_is_said) {
    char b[200];

    crumb_fmt_iboot(b, sizeof b, "one", NULL, 0, false);
    CHECK_STR(b, "reset: iboot breadcrumbs one: not in /chosen");
    crumb_fmt_iboot(b, sizeof b, "two", "", 1, true);
    CHECK_STR(b, "reset: iboot breadcrumbs two: empty");
}

TEST(a_property_without_a_nul_is_bounded_by_its_length) {
    char b[200];
    char s[4] = {'a', 'b', 'c', 'd'};

    crumb_fmt_iboot(b, sizeof b, "one", s, sizeof s, false);
    CHECK_STR(b, "reset: iboot breadcrumbs one (4 B): abcd");
}
