// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The T5 latency counters (el2_lat.c) and the guard reaction arithmetic. */
#include "dbg_test.h"
#include "el2_lat.h"

TEST(lat_buckets_edges) {
    CHECK_EQ(el2_lat_bucket(0), 0);
    CHECK_EQ(el2_lat_bucket(10), 0);
    CHECK_EQ(el2_lat_bucket(11), 1);
    CHECK_EQ(el2_lat_bucket(50), 1);
    CHECK_EQ(el2_lat_bucket(51), 2);
    CHECK_EQ(el2_lat_bucket(200), 2);
    CHECK_EQ(el2_lat_bucket(201), 3);
    CHECK_EQ(el2_lat_bucket(1000), 3);
    CHECK_EQ(el2_lat_bucket(1001), 4);
    CHECK_EQ(el2_lat_bucket(~0ULL), 4);
}

TEST(work_acct_max_mean) {
    struct el2_lat l = {0};

    CHECK_EQ(el2_lat_mean(&l), 0); /* an empty counter has no mean */
    el2_lat_note(&l, 3);
    el2_lat_note(&l, 5);
    el2_lat_note(&l, 100);
    CHECK_EQ(l.n, 3);
    CHECK_EQ(l.max_us, 100);
    CHECK_EQ(l.sum_us, 108);
    CHECK_EQ(el2_lat_mean(&l), 36);
    CHECK_EQ(l.hist[0], 2);
    CHECK_EQ(l.hist[2], 1);
    CHECK_EQ(l.hist[1] + l.hist[3] + l.hist[4], 0);
}

TEST(rows_cover_every_cpu_and_the_helper) {
    CHECK_EQ(EL2_LAT_ROWS, 33);
    CHECK_EQ(EL2_LAT_HELPER_ROW, EL2_LAT_ROWS - 1);
    el2_lat_note(&el2_lat_rows[EL2_LAT_HELPER_ROW].work, 7);
    CHECK_EQ(el2_lat_rows[EL2_LAT_HELPER_ROW].work.n, 1);
}

TEST(reaction_basic) {
    CHECK_EQ(cpuperf_reaction_ms(1000, 2300), 1300);
}

TEST(reaction_unset) {
    CHECK_EQ(cpuperf_reaction_ms(0, 2300), 0);
    CHECK_EQ(cpuperf_reaction_ms(1000, 0), 0);
    CHECK_EQ(cpuperf_reaction_ms(2300, 1000), 0); /* a trip older than the bias is not its reaction */
}
