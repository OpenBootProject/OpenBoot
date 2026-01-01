// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The "el1probe" reply: one line per row, name, result and detail. The rows are produced by the
 * hardware probe (el1_probe_run); only the formatter is host-testable. */
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_mbox.h"
#include "el1_probe.h"

TEST(el1probe_rows_print_name_result_and_detail) {
    const struct el1_probe_row t[] = {
        {"selftest-return", EL1PROBE_OK, "CurrentEL=0x4"},
        {"el2-sctlr-kept", EL1PROBE_FAIL, "before=0x1 after=0x2"},
    };
    char buf[256];

    el1_probe_format(buf, sizeof buf, t, 2);
    CHECK_STR(buf, "selftest-return OK CurrentEL=0x4\nel2-sctlr-kept FAIL before=0x1 after=0x2");
}

TEST(el1probe_undef_row_prints_undef) {
    const struct el1_probe_row t[] = {{"hacr-msr", EL1PROBE_UNDEF, ""}, {"wfi-ret", EL1PROBE_OK, "0x0"}};
    char buf[256];

    el1_probe_format(buf, sizeof buf, t, 2);
    CHECK_STR(buf, "hacr-msr UNDEF\nwfi-ret OK 0x0");
}

TEST(el1probe_format_truncates_cleanly_at_max) {
    const struct el1_probe_row t[] = {
        {"selftest-return", EL1PROBE_OK, "CurrentEL=0x4"},
        {"el2-sctlr-kept", EL1PROBE_OK, "0x1"},
    };
    char buf[24];
    u32 len = el1_probe_format(buf, sizeof buf, t, 2);

    CHECK_EQ(len, strlen(buf));
    CHECK(len < sizeof buf);
    CHECK_STR(buf, "selftest-return OK Curr");
}

TEST(el1probe_rows_are_the_documented_list) {
    char names[512] = "";

    for (u32 i = 0; i < EL1_PROBE_NROWS; i++) {
        strcat(names, i ? " " : "");
        strcat(names, el1_probe_rows[i]);
    }
    CHECK_STR(names, "cnthctl-live hacr-live sprr-config-el1 selftest-return sprr-config-guest el2-sctlr-kept "
                     "cntpct-trap-0 cntpct-0xf03 midr-mpidr vmtmr-0x5 fmo0-cntv cnthp-under-guest hacr-0-pmccntr "
                     "hacr-56-pmccntr hacr-56-pmcr-w hacr-57-pmccntr hacr-msr s2-pmu wfi-ret reset-hvc");
}

TEST(el1probe_sprr_row_shows_entry_and_now_values) {
    struct el1_probe_row row = {.name = "sprr-config-el1"};
    char buf[128];

    el1_probe_sprr_row(&row, true, 0x1, true, 0x0);
    el1_probe_format(buf, sizeof buf, &row, 1);
    CHECK_STR(buf, "sprr-config-el1 OK entry=0x1 now=0x0");
}

TEST(el1probe_sprr_row_is_undef_only_when_both_reads_fault) {
    struct el1_probe_row one = {.name = "sprr-config-el1"};
    struct el1_probe_row both = {.name = "sprr-config-el1"};
    char buf[128];

    el1_probe_sprr_row(&one, false, 0, true, 0x0);
    el1_probe_format(buf, sizeof buf, &one, 1);
    CHECK_STR(buf, "sprr-config-el1 OK entry=UNDEF now=0x0");
    el1_probe_sprr_row(&both, false, 0, false, 0);
    el1_probe_format(buf, sizeof buf, &both, 1);
    CHECK_STR(buf, "sprr-config-el1 UNDEF");
}

TEST(el1probe_sprr_guest_row_shows_the_reads_of_both_sides) {
    struct el1_probe_row row = {.name = "sprr-config-guest"};
    char buf[128];

    el1_probe_sprr_guest_row(&row, true, 0x1, true, 0x0, true, 0x1);
    el1_probe_format(buf, sizeof buf, &row, 1);
    CHECK_STR(buf, "sprr-config-guest OK before=0x1 after=0x0 el1=0x1");
}

TEST(el1probe_sprr_guest_row_is_undef_when_the_el1_read_faults) {
    struct el1_probe_row row = {.name = "sprr-config-guest"};
    char buf[128];

    el1_probe_sprr_guest_row(&row, true, 0x0, false, 0, false, 0);
    el1_probe_format(buf, sizeof buf, &row, 1);
    CHECK_STR(buf, "sprr-config-guest UNDEF before=0x0 after=UNDEF el1=UNDEF");
}

TEST(el1probe_reset_hvc_is_the_last_row_and_runs_only_for_reset) {
    CHECK_EQ(el1_probe_nrun(true), EL1_PROBE_NROWS);
    CHECK_EQ(el1_probe_nrun(false), EL1_PROBE_NROWS - 1);
    CHECK_STR(el1_probe_rows[el1_probe_nrun(false)], "reset-hvc");
}

/* A fake HACR_EL2: only the bits of `writable` are kept, `res1` always reads 1, `undef_bits` UNDEF on write. */
static struct {
    u64 reg, writable, res1, undef_bits;
    bool dead; /* every access UNDEFs */
    u32 accesses;
} fake;

static bool fake_access(u64 w, u64 *back)
{
    fake.accesses++;
    if (fake.dead || (w & fake.undef_bits))
        return false;
    fake.reg = w & fake.writable;
    *back = fake.reg | fake.res1;
    return true;
}

TEST(hacr_map_collects_the_bits_that_stick) {
    struct el1_hacr_map m;

    fake = (typeof(fake)){.writable = BIT(41) | BIT(52) | BIT(56)};
    el1_probe_hacr_map(&m, fake_access);
    CHECK_EQ(m.sticky, BIT(41) | BIT(52) | BIT(56));
    CHECK_EQ(m.stray, 0);
    CHECK_EQ(m.undef, 0);
    CHECK(m.ones_ok && m.sptm41f_ok && m.sptm61f_ok);
    CHECK_EQ(m.ones, BIT(41) | BIT(52) | BIT(56));
    CHECK_EQ(m.sptm41f, EL1_HACR_SPTM_41F & fake.writable);
    CHECK_EQ(m.sptm61f, EL1_HACR_SPTM_61F & fake.writable);
    CHECK_EQ(fake.accesses, 64 + 3);
}

TEST(hacr_map_reports_the_bits_that_do_not_stick_as_zero) {
    struct el1_hacr_map m;

    fake = (typeof(fake)){0};
    el1_probe_hacr_map(&m, fake_access);
    CHECK_EQ(m.sticky, 0);
    CHECK_EQ(m.ones, 0);
    CHECK_EQ(m.sptm61f, 0);
}

TEST(hacr_map_separates_a_constant_bit_from_the_stray_it_causes) {
    struct el1_hacr_map m;

    fake = (typeof(fake)){.writable = BIT(56), .res1 = BIT(3)};
    el1_probe_hacr_map(&m, fake_access);
    CHECK_EQ(m.sticky, BIT(56) | BIT(3));
    CHECK_EQ(m.stray, BIT(3));
}

TEST(hacr_map_records_a_write_that_undefs_and_goes_on) {
    struct el1_hacr_map m;

    fake = (typeof(fake)){.writable = ~0ULL, .undef_bits = BIT(7) | BIT(63)};
    el1_probe_hacr_map(&m, fake_access);
    CHECK_EQ(m.undef, BIT(7) | BIT(63));
    CHECK_EQ(m.sticky, ~0ULL & ~(BIT(7) | BIT(63)));
    CHECK(!m.ones_ok);
    CHECK(m.sptm41f_ok);
    CHECK(m.sptm61f_ok);
}

TEST(hacr_map_of_a_register_that_always_undefs) {
    struct el1_hacr_map m;
    char buf[256];

    fake = (typeof(fake)){.dead = true};
    el1_probe_hacr_map(&m, fake_access);
    CHECK_EQ(m.undef, ~0ULL);
    CHECK_EQ(m.sticky, 0);
    el1_probe_hacr_format_map(buf, sizeof buf, 0, "host", &m);
    CHECK_STR(buf, "hacr-bits host sticky=0x0 ones=UNDEF sptm41f=UNDEF sptm61f=UNDEF undef=0xffffffffffffffff");
}

TEST(hacr_map_line_has_the_four_values) {
    struct el1_hacr_map m = {.sticky = BIT(56), .ones = BIT(56), .ones_ok = true,
                             .sptm41f = 0, .sptm41f_ok = true, .sptm61f = BIT(1) | BIT(56),
                             .sptm61f_ok = true};
    char buf[256];
    u32 len = el1_probe_hacr_format_map(buf, sizeof buf, 0, "guest", &m);

    CHECK_STR(buf, "hacr-bits guest sticky=0x100000000000000 ones=0x100000000000000 sptm41f=0x0 "
                   "sptm61f=0x100000000000002");
    CHECK_EQ(len, strlen(buf));
}

TEST(hacr_map_line_shows_stray_bits_after_the_values) {
    struct el1_hacr_map m = {.sticky = BIT(3), .stray = BIT(3), .ones_ok = true, .sptm41f_ok = true,
                             .sptm61f_ok = true};
    char buf[256];

    el1_probe_hacr_format_map(buf, sizeof buf, 0, "host", &m);
    CHECK_STR(buf, "hacr-bits host sticky=0x8 ones=0x0 sptm41f=0x0 sptm61f=0x0 stray=0x8");
}

TEST(hacr_pmu_line_says_trap_with_ec_and_iss_or_undef) {
    const struct el1_hacr_pmu trap = {HACR_PMU_TRAP, 0x18, 0x3a4b00, 0};
    const struct el1_hacr_pmu undef = {HACR_PMU_UNDEF, 0, 0, 0};
    const struct el1_hacr_pmu none = {HACR_PMU_NONE, 0, 0, 0};
    const struct el1_hacr_pmu other = {HACR_PMU_OTHER, 0x25, 0x4, 0x101};
    char buf[256];

    el1_probe_hacr_format_pmu(buf, sizeof buf, 0, 56, &trap, &undef);
    CHECK_STR(buf, "hacr-pmu bit56: ccntr trap ec=0x18 iss=0x3a4b00 / pmcr undef");
    el1_probe_hacr_format_pmu(buf, sizeof buf, 0, 41, &none, &other);
    CHECK_STR(buf, "hacr-pmu bit41: ccntr none / pmcr other err=0x101 ec=0x25 iss=0x4");
}

TEST(mdcr_pmu_line_says_trap_with_ec_and_iss_or_undef) {
    const struct el1_hacr_pmu trap = {HACR_PMU_TRAP, 0x18, 0x3a4b00, 0};
    const struct el1_hacr_pmu undef = {HACR_PMU_UNDEF, 0, 0, 0};
    const struct el1_hacr_pmu none = {HACR_PMU_NONE, 0, 0, 0};
    const struct el1_hacr_pmu other = {HACR_PMU_OTHER, 0x25, 0x4, 0x101};
    char buf[256];
    u32 len = el1_probe_hacr_format_mdcr(buf, sizeof buf, 0, "tpm", &trap, &undef);

    CHECK_STR(buf, "mdcr-pmu tpm: ccntr trap ec=0x18 iss=0x3a4b00 / pmcr undef");
    CHECK_EQ(len, strlen(buf));
    el1_probe_hacr_format_mdcr(buf, sizeof buf, 0, "tpm+tpmcr", &none, &other);
    CHECK_STR(buf, "mdcr-pmu tpm+tpmcr: ccntr none / pmcr other err=0x101 ec=0x25 iss=0x4");
}

TEST(mdcr_lines_append_after_a_newline) {
    const struct el1_hacr_pmu undef = {HACR_PMU_UNDEF, 0, 0, 0};
    char buf[256] = "x";
    u32 len = el1_probe_hacr_format_mdcr(buf, sizeof buf, 1, "tpm", &undef, &undef);

    CHECK_STR(buf, "x\nmdcr-pmu tpm: ccntr undef / pmcr undef");
    CHECK_EQ(len, strlen(buf));
}

TEST(hacr_lines_append_after_a_newline) {
    const struct el1_hacr_pmu undef = {HACR_PMU_UNDEF, 0, 0, 0};
    char buf[256] = "x";
    u32 len = el1_probe_hacr_format_pmu(buf, sizeof buf, 1, 57, &undef, &undef);

    CHECK_STR(buf, "x\nhacr-pmu bit57: ccntr undef / pmcr undef");
    CHECK_EQ(len, strlen(buf));
}

static u32 pmu_calls;
static u32 pmu_bits[64];
static u32 mdcr_calls;
static u64 mdcr_bits[2];

static void fake_mdcr(u64 bits, struct el1_hacr_pmu *ccntr, struct el1_hacr_pmu *pmcr)
{
    mdcr_bits[mdcr_calls++] = bits;
    *ccntr = (struct el1_hacr_pmu){HACR_PMU_TRAP, 0x18, 0x3a4c00 + (u32)bits, 0};
    *pmcr = (struct el1_hacr_pmu){HACR_PMU_NONE, 0, 0, 0};
}

static void fake_pmu(u32 bit, struct el1_hacr_pmu *ccntr, struct el1_hacr_pmu *pmcr)
{
    pmu_bits[pmu_calls++] = bit;
    *ccntr = (struct el1_hacr_pmu){HACR_PMU_TRAP, 0x18, 0x3a4b00 + bit, 0};
    *pmcr = (struct el1_hacr_pmu){HACR_PMU_UNDEF, 0, 0, 0};
}

TEST(hacr_report_runs_the_pmu_selftest_for_every_sticky_bit_in_either_context) {
    struct el1_hacr_map host = {.sticky = BIT(12) | BIT(45), .ones_ok = true, .sptm41f_ok = true,
                                .sptm61f_ok = true};
    struct el1_hacr_map guest = {.sticky = BIT(56) | BIT(45) | BIT(39), .ones_ok = true,
                                 .sptm41f_ok = true, .sptm61f_ok = true};
    char buf[2048];
    u32 len;

    pmu_calls = 0;
    mdcr_calls = 0;
    len = el1_probe_hacr_report(buf, sizeof buf, &host, &guest, fake_mdcr, fake_pmu);
    CHECK_EQ(mdcr_calls, 2);
    CHECK_EQ(mdcr_bits[0], BIT(6));
    CHECK_EQ(mdcr_bits[1], BIT(6) | BIT(5));
    CHECK_EQ(pmu_calls, 4);
    CHECK_EQ(pmu_bits[0], 12);
    CHECK_EQ(pmu_bits[1], 39);
    CHECK_EQ(pmu_bits[2], 45);
    CHECK_EQ(pmu_bits[3], 56);
    CHECK_EQ(len, strlen(buf));
    CHECK_STR(buf, "hacr-bits host sticky=0x200000001000 ones=0x0 sptm41f=0x0 sptm61f=0x0\n"
                   "hacr-bits guest sticky=0x100208000000000 ones=0x0 sptm41f=0x0 sptm61f=0x0\n"
                   "mdcr-pmu tpm: ccntr trap ec=0x18 iss=0x3a4c40 / pmcr none\n"
                   "mdcr-pmu tpm+tpmcr: ccntr trap ec=0x18 iss=0x3a4c60 / pmcr none\n"
                   "hacr-pmu bit12: ccntr trap ec=0x18 iss=0x3a4b0c / pmcr undef\n"
                   "hacr-pmu bit39: ccntr trap ec=0x18 iss=0x3a4b27 / pmcr undef\n"
                   "hacr-pmu bit45: ccntr trap ec=0x18 iss=0x3a4b2d / pmcr undef\n"
                   "hacr-pmu bit56: ccntr trap ec=0x18 iss=0x3a4b38 / pmcr undef");
}

TEST(hacr_report_says_so_when_no_bit_sticks) {
    struct el1_hacr_map none = {.sticky = 0, .ones_ok = true, .sptm41f_ok = true,
                                .sptm61f_ok = true};
    char buf[2048];

    pmu_calls = 0;
    mdcr_calls = 0;
    el1_probe_hacr_report(buf, sizeof buf, &none, &none, fake_mdcr, fake_pmu);
    CHECK_EQ(pmu_calls, 0);
    CHECK_EQ(mdcr_calls, 2);
    CHECK(strstr(buf, "\nmdcr-pmu tpm+tpmcr: ccntr trap"));
    CHECK(strstr(buf, "\nhacr-pmu none: no bit sticks"));
}

TEST(hacr_report_with_every_bit_fits_the_mailbox_reply) {
    struct el1_hacr_map all = {.sticky = ~0ULL, .stray = ~0ULL, .undef = ~0ULL, .ones = ~0ULL,
                               .sptm41f = ~0ULL, .sptm61f = ~0ULL, .ones_ok = true,
                               .sptm41f_ok = true, .sptm61f_ok = true};
    char buf[sizeof ((struct dbg_mbox *)0)->rsp_text];
    u32 len;

    pmu_calls = 0;
    mdcr_calls = 0;
    len = el1_probe_hacr_report(buf, sizeof buf, &all, &all, fake_mdcr, fake_pmu);
    CHECK(pmu_calls < 64);
    CHECK_EQ(mdcr_calls, 2);
    CHECK_EQ(len, strlen(buf));
    CHECK(len < sizeof buf);
    CHECK(strstr(buf, "stopped before bit"));
}

TEST(hacr_report_with_a_small_reply_stops_with_a_line_instead_of_losing_bits) {
    struct el1_hacr_map all = {.sticky = ~0ULL, .ones_ok = true, .sptm41f_ok = true,
                               .sptm61f_ok = true};
    char buf[600];
    u32 len;

    pmu_calls = 0;
    mdcr_calls = 0;
    len = el1_probe_hacr_report(buf, sizeof buf, &all, &all, fake_mdcr, fake_pmu);
    CHECK(pmu_calls < 24);
    CHECK_EQ(len, strlen(buf));
    CHECK(len < sizeof buf);
    CHECK(strstr(buf, "\nhacr-pmu stopped before bit"));
}
