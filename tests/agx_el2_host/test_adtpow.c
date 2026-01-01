// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The monitor's reader of the /arm-io/sgx power properties (openboot/src/agx_adt_power.c, moved out of agx_fwboot_hw.c unchanged: F10 of review 2), called itself over an ADT blob built
 * here (raw layout, read through tests/dbg_host/adt_shim.c), not through a hand copy of it. Cases: everything valid, each property absent, wrong sizes, count 0 / above 16, too few
 * bytes of perf-states, no /arm-io/sgx at all. */
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "agx_adt_power.h"
#include "adt.h" /* u8 / u32, the global adt */

void *adt; /* the blob adt_shim reads */
extern u32 adt_shim_size;

static u8 blob[4096];
static u32 off;

static u32 put(const char *name, const void *val, u32 len)
{
    u32 plen = (len + 3) / 4 * 4;

    memset(blob + off, 0, 36 + plen);
    strncpy((char *)blob + off, name, 32);
    memcpy(blob + off + 32, &len, 4);
    if (val)
        memcpy(blob + off + 36, val, len);
    off += 36 + plen;
    return off;
}

struct props {
    int count_len, count_present;  /* perf-state-count */
    u32 count;
    int ps_present;
    u32 ps_len;                    /* bytes of perf-states */
    int len4[7];                   /* 0 = absent, else the byte length: gpu-num-perf-states, base, aic clks, sample period, idle x3 */
    int with_sgx;
};

static void build(const struct props *p)
{
    static const char *const nm[7] = {"gpu-num-perf-states", "gpu-perf-base-pstate", "gpu-pwr-sample-period-aic-clks", "gpu-power-sample-period",
                                      "gpu-idle-off-delay-ms", "gpu-fender-idle-off-delay-ms", "gpu-fw-early-wake-timeout-ms"};
    u32 ps[64], nprops, v;

    memset(blob, 0, sizeof blob);
    off = 0;
    *(u32 *)(blob + 4) = 1; /* root: one child */
    off += 8;
    *(u32 *)(blob + off) = 1; /* arm-io: name + one child */
    *(u32 *)(blob + off + 4) = p->with_sgx ? 1 : 0;
    off += 8;
    put("name", "arm-io", 7);
    if (p->with_sgx) {
        nprops = 1 + (p->count_present ? 1 : 0) + (p->ps_present ? 1 : 0);
        for (unsigned i = 0; i < 7; i++)
            nprops += p->len4[i] != 0;
        *(u32 *)(blob + off) = nprops;
        off += 8;
        put("name", "sgx", 4);
        if (p->count_present)
            put("perf-state-count", &p->count, p->count_len);
        if (p->ps_present) {
            for (unsigned i = 0; i < 64; i++)
                ps[i] = 1000000u * (100 + i) + (i & 1) * 7; /* Hz (even words) / mV (odd words): mhz = 100 + i */
            put("perf-states", ps, p->ps_len);
        }
        for (unsigned i = 0; i < 7; i++)
            if (p->len4[i]) {
                v = 1000 + i;
                put(nm[i], &v, (u32)p->len4[i]);
            }
    }
    adt = blob;
    adt_shim_size = sizeof blob;
}

static struct props all_valid(void)
{
    struct props p;

    memset(&p, 0, sizeof p);
    p.count_present = 1; p.count_len = 4; p.count = 4;
    p.ps_present = 1; p.ps_len = 16 * 4;
    for (unsigned i = 0; i < 7; i++)
        p.len4[i] = 4;
    p.with_sgx = 1;
    return p;
}

TEST(everything_valid_reads_every_property_with_its_value) {
    struct props p = all_valid();
    struct agx_gpu_adt_power a;

    build(&p);
    memset(&a, 0xaa, sizeof a);
    agx_adt_power_read(adt, &a);
    CHECK(a.perf_valid);
    CHECK_EQ(a.perf_n, 4);
    for (u32 i = 0; i < 4; i++) {
        CHECK_EQ(a.perf_mhz[i], 100 + 2 * i);          /* bin 0: words 2i (Hz) */
        CHECK_EQ(a.perf_mhz1[i], 100 + 2 * 4 + 2 * i); /* bin 1: words 2n + 2i */
    }
    CHECK(a.num_states_valid && a.num_states == 1000);
    CHECK(a.base_pstate_valid && a.base_pstate == 1001);
    CHECK(a.aic_clks_valid && a.aic_clks == 1002);
    CHECK(a.sample_ms_valid && a.sample_ms == 1003);
    for (unsigned i = 0; i < 3; i++)
        CHECK(a.idle_valid[i] && a.idle_ms[i] == 1004 + i); /* the core applies the <= 1000 rule, not the reader */
}

TEST(each_property_absent_leaves_only_its_flag_clear) {
    struct agx_gpu_adt_power a;

    for (unsigned k = 0; k < 7; k++) {
        struct props p = all_valid();

        p.len4[k] = 0;
        build(&p);
        agx_adt_power_read(adt, &a);
        CHECK(a.perf_valid);
        CHECK_EQ(a.num_states_valid, k != 0);
        CHECK_EQ(a.base_pstate_valid, k != 1);
        CHECK_EQ(a.aic_clks_valid, k != 2);
        CHECK_EQ(a.sample_ms_valid, k != 3);
        for (unsigned i = 0; i < 3; i++)
            CHECK_EQ(a.idle_valid[i], k != 4 + i);
    }
}

TEST(a_scalar_that_is_not_four_bytes_is_not_valid) {
    struct agx_gpu_adt_power a;

    for (unsigned k = 0; k < 7; k++) {
        struct props p = all_valid();

        p.len4[k] = 8;
        build(&p);
        agx_adt_power_read(adt, &a);
        CHECK_EQ(a.num_states_valid, k != 0);
        CHECK_EQ(a.base_pstate_valid, k != 1);
        CHECK_EQ(a.aic_clks_valid, k != 2);
        CHECK_EQ(a.sample_ms_valid, k != 3);
        for (unsigned i = 0; i < 3; i++)
            CHECK_EQ(a.idle_valid[i], k != 4 + i);
    }
}

TEST(the_perf_table_needs_a_count_of_four_bytes_between_1_and_16_and_enough_bytes) {
    struct agx_gpu_adt_power a;
    struct props p;

    p = all_valid(); p.count = 0;
    build(&p); agx_adt_power_read(adt, &a);
    CHECK(!a.perf_valid && a.perf_n == 0);
    p = all_valid(); p.count = 17; p.ps_len = 16 * 17;
    build(&p); agx_adt_power_read(adt, &a);
    CHECK(!a.perf_valid);
    p = all_valid(); p.count = 16; p.ps_len = 16 * 16; /* 16 states: the largest accepted (64 words fit the fixture exactly) */
    build(&p); agx_adt_power_read(adt, &a);
    CHECK(a.perf_valid && a.perf_n == 16 && a.perf_mhz1[15] == 100 + 2 * 16 + 2 * 15);
    p = all_valid(); p.ps_len = 16 * 4 - 4;           /* one word short */
    build(&p); agx_adt_power_read(adt, &a);
    CHECK(!a.perf_valid);
    p = all_valid(); p.count_len = 8;                 /* count is not a 4-byte property */
    build(&p); agx_adt_power_read(adt, &a);
    CHECK(!a.perf_valid);
    p = all_valid(); p.count_present = 0;
    build(&p); agx_adt_power_read(adt, &a);
    CHECK(!a.perf_valid);
    p = all_valid(); p.ps_present = 0;
    build(&p); agx_adt_power_read(adt, &a);
    CHECK(!a.perf_valid);
    CHECK(a.num_states_valid); /* the scalars do not depend on the table */
}

TEST(no_sgx_node_leaves_everything_invalid) {
    struct props p = all_valid();
    struct agx_gpu_adt_power a;

    p.with_sgx = 0;
    build(&p);
    memset(&a, 0xaa, sizeof a);
    agx_adt_power_read(adt, &a);
    CHECK(!a.perf_valid && a.perf_n == 0 && !a.num_states_valid && !a.base_pstate_valid && !a.aic_clks_valid && !a.sample_ms_valid);
    CHECK(!a.idle_valid[0] && !a.idle_valid[1] && !a.idle_valid[2]);
}
