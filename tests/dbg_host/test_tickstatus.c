// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The tick status line's exact format (el2_tick_status.c), which hw-run's give mode parses. */
#include <string.h>
#include "dbg_test.h"
#include "el2_tick_status.h"

static struct el2_tick_status fixed(void)
{
    struct el2_tick_status st = {.t_s = 12, .cpus = 18, .on = 17, .ticks_min = 1180, .work_max_us = 87, .gts = 12, .guard = "NORMAL", .t_mc = 61250,
                                 .cppc_rd = 4410, .cppc_cpus = 0x3ffff, .deadman = 0, .claim = "none", .mtfw = "ok"};

    return st;
}

TEST(status_fmt_exact) {
    struct el2_tick_status st = fixed();
    char buf[256];
    const char *want = "el2: tick status t=12 cpus=18 on=17 ticks_min=1180 work_max=87 gts=12 guard=NORMAL t_mc=61250 cppc_rd=4410 cppc_cpus=0x3ffff deadman=0 claim=none mtfw=ok";
    int n = el2_tick_status_fmt(buf, sizeof buf, &st);

    CHECK_STR(buf, want);
    CHECK_EQ(n, strlen(want));
}

TEST(status_fmt_truncates_safely) {
    struct el2_tick_status st = fixed();
    char buf[16];
    int n = el2_tick_status_fmt(buf, sizeof buf, &st);

    CHECK_EQ(n, strlen("el2: tick status t=12 cpus=18 on=17 ticks_min=1180 work_max=87 gts=12 guard=NORMAL t_mc=61250 cppc_rd=4410 cppc_cpus=0x3ffff deadman=0 claim=none mtfw=ok"));
    CHECK_EQ(strlen(buf), 15);
    CHECK_EQ(buf[15], 0);
    CHECK_MEM(buf, "el2: tick status", 15);
}

/* finding 4: the status line is written under the console lock by try-lock; a busy lock skips the period's line and counts */
TEST(status_trylock_skip_counts) {
    u32 skips = 0;

    CHECK(!tick_status_admit(false, &skips));
    CHECK(!tick_status_admit(false, &skips));
    CHECK_EQ(skips, 2);
    CHECK(tick_status_admit(true, &skips));
    CHECK_EQ(skips, 2); /* a taken lock is no skip */
}

/* T5: the longest tick work is on the line */
TEST(status_work_max_on_the_line) {
    struct el2_tick_status st = fixed();
    char buf[256];

    st.work_max_us = 249;
    el2_tick_status_fmt(buf, sizeof buf, &st);
    CHECK(strstr(buf, " work_max=249 ") != NULL);
}
