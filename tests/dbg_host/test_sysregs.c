// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The "sysregs" reply: one line per register, UNDEF where the guarded read faulted (spec 5.8). A reader
 * that faults is played by one that bumps exc_count, which is what exc_sync's GUARD_SKIP does. */
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_mbox.h"
#include "dbg/dbg_sysregs.h"
#include "exception.h"

volatile enum exc_guard_t exc_guard;
volatile int exc_count;

static enum exc_guard_t guard_seen;

static u64 rd_midr(void)
{
    return 0x612f0000;
}

static u64 rd_faulting(void)
{
    exc_count++;
    return 0xdead;
}

static u64 rd_guard_probe(void)
{
    guard_seen = exc_guard;
    return 0;
}

static u64 rd_bit24(void)
{
    return 1ULL << 24;
}

static u64 rd_bit34(void)
{
    return 1ULL << 34;
}

static u64 rd_ones(void)
{
    return ~0ULL;
}

TEST(sysregs_read_prints_name_encoding_and_value) {
    const struct dbg_sysreg t[] = {{"MIDR_EL1", "s3_0_c0_c0_0", rd_midr, {{0}}}};
    char buf[256];

    dbg_sysregs_format(buf, sizeof buf, t, 1);
    CHECK_STR(buf, "MIDR_EL1 s3_0_c0_c0_0 0x00000000612f0000");
}

TEST(sysregs_faulting_read_prints_undef_without_fields) {
    const struct dbg_sysreg t[] = {
        {"HACR_EL2", "s3_4_c1_c1_7", rd_faulting, {{"X", 0, 4}}},
        {"MIDR_EL1", "s3_0_c0_c0_0", rd_midr, {{0}}},
    };
    char buf[256];

    exc_count = 0;
    dbg_sysregs_format(buf, sizeof buf, t, 2);
    CHECK_STR(buf, "HACR_EL2 s3_4_c1_c1_7 UNDEF\nMIDR_EL1 s3_0_c0_c0_0 0x00000000612f0000");
}

TEST(sysregs_read_runs_under_a_silent_skip_guard_and_restores_the_old_one) {
    const struct dbg_sysreg t[] = {{"X", "s3_0_c0_c0_0", rd_guard_probe, {{0}}}};
    char buf[256];

    exc_guard = GUARD_MARK;
    dbg_sysregs_format(buf, sizeof buf, t, 1);
    CHECK_EQ(guard_seen, GUARD_SKIP | GUARD_SILENT);
    CHECK_EQ(exc_guard, GUARD_MARK);
    exc_guard = GUARD_OFF;
}

TEST(sysregs_fields_are_decoded_from_the_value) {
    /* GIC[27:24] = 1, E2H bit 34 = 1, TGE bit 27 = 0 */
    const struct dbg_sysreg t[] = {
        {"R1", "s3_0_c0_c4_0", rd_bit24, {{"GIC", 24, 4}}},
        {"R2", "s3_4_c1_c1_0", rd_bit34, {{"E2H", 34, 1}, {"TGE", 27, 1}}},
    };
    char buf[256];

    dbg_sysregs_format(buf, sizeof buf, t, 2);
    CHECK_STR(buf, "R1 s3_0_c0_c4_0 0x0000000001000000 GIC=1\n"
                   "R2 s3_4_c1_c1_0 0x0000000400000000 E2H=1 TGE=0");
}

#define ROW(n, e, f0, f1) {n, #e, rd_ones, {f0, f1}},
static const struct dbg_sysreg all[] = {DBG_SYSREGS(ROW)};

TEST(sysregs_full_list_fits_the_mailbox_reply_with_every_value_all_ones) {
    char buf[sizeof ((struct dbg_mbox *)0)->rsp_text];
    u32 len = dbg_sysregs_format(buf, sizeof buf, all, sizeof all / sizeof all[0]);
    u32 lines = 1;

    for (u32 i = 0; i < len; i++)
        lines += buf[i] == '\n';
    CHECK_EQ(sizeof all / sizeof all[0], 26);
    CHECK_EQ(lines, 26);
    CHECK(len < sizeof buf - 1);
    CHECK(strstr(buf, "ICH_VTR_EL2 s3_4_c12_c11_1 0xffffffffffffffff ListRegs=31"));
}
