// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* test_cpudata.c: T6050 cluster data, table check, convention check, P-raise rule. */
#include "dbg_test.h"
#include "soc/t6050/cpuperf_t6050.h"
#include "cpuperf_guard.h"
#include <string.h>

static const u32 EXP_E[15] = {1344000, 1644000, 1992000, 2304000, 2652000, 2964000, 3240000, 3504000,
                              3696000, 3876000, 4044000, 4176000, 4284000, 4308000, 4380000};
static const u32 EXP_P[20] = {1308000, 1620000, 1980000, 2292000, 2580000, 2880000, 3180000,
                              3432000, 3648000, 3828000, 3984000, 4104000, 4188000, 4236000,
                              4284000, 4308000, 4332000, 4428000, 4512000, 4608000};

TEST(t6050_tables_exact)
{
    CHECK_EQ(CPUPERF_NCLUSTERS, 3);
    CHECK_EQ(cpuperf_t6050[0].nstates, 15);
    CHECK_EQ(cpuperf_t6050[1].nstates, 15);
    CHECK_EQ(cpuperf_t6050[2].nstates, 20);
    CHECK_EQ(cpuperf_t6050[0].psc_pa, 0x210e20020ULL);
    CHECK_EQ(cpuperf_t6050[1].psc_pa, 0x211e20020ULL);
    CHECK_EQ(cpuperf_t6050[2].psc_pa, 0x212e20020ULL);
    CHECK(!cpuperf_t6050[0].is_p);
    CHECK(!cpuperf_t6050[1].is_p);
    CHECK(cpuperf_t6050[2].is_p);
    CHECK_STR(cpuperf_t6050[0].adt_table, "voltage-states22-sram");
    CHECK_STR(cpuperf_t6050[1].adt_table, "voltage-states23-sram");
    CHECK_STR(cpuperf_t6050[2].adt_table, "voltage-states5-sram");
    for (int i = 0; i < 15; i++) {
        CHECK_EQ(cpuperf_t6050[0].khz[i], EXP_E[i]);
        CHECK_EQ(cpuperf_t6050[1].khz[i], EXP_E[i]);
    }
    for (int i = 0; i < 20; i++)
        CHECK_EQ(cpuperf_t6050[2].khz[i], EXP_P[i]);
    CHECK_EQ(CPUPERF_CEIL_IDX, 4);
}

static u32 build_prop(const struct cpuperf_cluster_desc *d, u8 *p)
{
    memset(p, 0xab, 200);
    for (int i = 0; i < d->nstates; i++) {
        u32 k = d->khz[i];
        p[i * 8 + 0] = k & 0xff;
        p[i * 8 + 1] = (k >> 8) & 0xff;
        p[i * 8 + 2] = (k >> 16) & 0xff;
        p[i * 8 + 3] = (k >> 24) & 0xff;
    }
    return d->nstates * 8u;
}

TEST(table_check_ok_len_value)
{
    u8 p[200];
    u32 len = build_prop(&cpuperf_t6050[0], p);
    CHECK_EQ(len, 120);
    CHECK_EQ(cpuperf_table_check(&cpuperf_t6050[0], p, len), 0);
    CHECK_EQ(cpuperf_table_check(&cpuperf_t6050[0], p, 112), -1);
    CHECK_EQ(cpuperf_table_check(&cpuperf_t6050[0], p, 128), -1);
    CHECK_EQ(cpuperf_table_check(&cpuperf_t6050[0], NULL, len), -1);
    p[3 * 8] ^= 1; /* row 3 off by 1 kHz */
    CHECK_EQ(cpuperf_table_check(&cpuperf_t6050[0], p, len), -2);
    len = build_prop(&cpuperf_t6050[2], p);
    CHECK_EQ(len, 160);
    CHECK_EQ(cpuperf_table_check(&cpuperf_t6050[2], p, len), 0);
    /* the E table is not the P table */
    CHECK_EQ(cpuperf_table_check(&cpuperf_t6050[0], p, 120), -2);
}

TEST(convention_ok)
{
    u32 mhz = 0;
    CHECK_EQ(cpuperf_convention(&cpuperf_t6050[0], 0x6, 2652000, 1000000, 1000000000ULL, &mhz), CPUPERF_CONV_OK);
    CHECK_EQ(mhz, 2652);
}

TEST(convention_3pct)
{
    u32 mhz = 0;
    CHECK_EQ(cpuperf_convention(&cpuperf_t6050[0], 0x6, 2731000, 1000000, 1000000000ULL, &mhz), CPUPERF_CONV_OK);
    CHECK_EQ(cpuperf_convention(&cpuperf_t6050[0], 0x6, 2733000, 1000000, 1000000000ULL, &mhz), CPUPERF_CONV_FREQ);
    CHECK_EQ(mhz, 2733);
    CHECK_EQ(cpuperf_convention(&cpuperf_t6050[0], 0x6, 2573000, 1000000, 1000000000ULL, &mhz), CPUPERF_CONV_OK);
    CHECK_EQ(cpuperf_convention(&cpuperf_t6050[0], 0x6, 2571000, 1000000, 1000000000ULL, &mhz), CPUPERF_CONV_FREQ);
}

TEST(convention_busy_index_clock)
{
    u32 mhz = 7;
    CHECK_EQ(cpuperf_convention(&cpuperf_t6050[0], 0x6 | (1ULL << 31), 2652000, 1000000, 1000000000ULL, &mhz), CPUPERF_CONV_BUSY);
    CHECK_EQ(cpuperf_convention(&cpuperf_t6050[0], 0x6 | (1ULL << 7), 2652000, 1000000, 1000000000ULL, &mhz), CPUPERF_CONV_BUSY);
    CHECK_EQ(cpuperf_convention(&cpuperf_t6050[0], 0x1, 2652000, 1000000, 1000000000ULL, &mhz), CPUPERF_CONV_INDEX);
    CHECK_EQ(cpuperf_convention(&cpuperf_t6050[0], 0x0, 2652000, 1000000, 1000000000ULL, &mhz), CPUPERF_CONV_INDEX);
    CHECK_EQ(cpuperf_convention(&cpuperf_t6050[0], 17, 2652000, 1000000, 1000000000ULL, &mhz), CPUPERF_CONV_INDEX); /* nstates + 2 */
    CHECK_EQ(cpuperf_convention(&cpuperf_t6050[0], 16, 2652000, 1000000, 1000000000ULL, &mhz), CPUPERF_CONV_FREQ);  /* last valid idx 14 */
    CHECK_EQ(cpuperf_convention(&cpuperf_t6050[0], 0x6, 2652000, 1000000, 24000001ULL, &mhz), CPUPERF_CONV_CLOCK);
    CHECK_EQ(cpuperf_convention(&cpuperf_t6050[0], 0x6, 2652000, 0, 1000000000ULL, &mhz), CPUPERF_CONV_CLOCK);
    CHECK_EQ(mhz, 0);
    CHECK_EQ(cpuperf_convention(NULL, 0x6, 1, 1, 1000000000ULL, &mhz), CPUPERF_CONV_INDEX);
    /* P cluster uses its own table: idx 0 is 1308 MHz */
    CHECK_EQ(cpuperf_convention(&cpuperf_t6050[2], 0x2, 1308000, 1000000, 1000000000ULL, &mhz), CPUPERF_CONV_OK);
    CHECK_EQ(mhz, 1308);
}

TEST(p_raise_rule)
{
    CHECK(cpuperf_p_raise_allowed(true, 0, false));
    CHECK(!cpuperf_p_raise_allowed(false, 0, false));
    CHECK(!cpuperf_p_raise_allowed(true, 2580, false));
    CHECK(!cpuperf_p_raise_allowed(true, 0, true));
    CHECK(!cpuperf_p_raise_allowed(false, 0, true));
}

TEST(sensors_empty)
{
    CHECK_EQ(cpuperf_nsensors, 0);
}

TEST(guard_cfg_t6050_valid)
{
    struct guard_cfg c;
    memset(&c, 0xff, sizeof(c));
    cpuperf_guard_cfg_t6050(&c);
    CHECK(guard_cfg_valid(&c));
    CHECK_EQ(c.nclusters, 3);
    for (int i = 0; i < 3; i++)
        CHECK_EQ(c.cl[i].ceil_idx, CPUPERF_CEIL_IDX);
}

TEST(t6050_ids_exact)
{
    static const struct {
        u64 pa;
        u8 domain, phys, rail, n;
        const char *tbl;
    } want[3] = {
        {0x210e20020ULL, 22, 0, 21, 20, "voltage-states22-sram"},
        {0x211e20020ULL, 23, 1, 22, 20, "voltage-states23-sram"},
        {0x212e20020ULL, 5, 2, 7, 22, "voltage-states5-sram"},
    };
    for (int i = 0; i < 3; i++) {
        const struct cpuperf_cluster_ids *r = &cpuperf_t6050_ids[i];
        CHECK_EQ(r->psc_pa, want[i].pa);
        CHECK_EQ(r->domain, want[i].domain);
        CHECK_EQ(r->phys, want[i].phys);
        CHECK_EQ(r->rail, want[i].rail);
        CHECK_EQ(r->n_limit, want[i].n);
        CHECK(strcmp(r->adt_table, want[i].tbl) == 0);
    }
}

TEST(t6050_ids_match_desc)
{
    CHECK_EQ(cpuperf_ids_check(cpuperf_t6050_ids, cpuperf_t6050, 3), 0);
}

TEST(t6050_ids_check_detects)
{
    struct cpuperf_cluster_ids l[3];
    memcpy(l, cpuperf_t6050_ids, sizeof(l));
    l[1].adt_table = "voltage-states24-sram";
    CHECK_EQ(cpuperf_ids_check(l, cpuperf_t6050, 3), -11);
    memcpy(l, cpuperf_t6050_ids, sizeof(l));
    l[2].n_limit = 21;
    CHECK_EQ(cpuperf_ids_check(l, cpuperf_t6050, 3), -12);
    memcpy(l, cpuperf_t6050_ids, sizeof(l));
    l[0].psc_pa ^= 0x1000;
    CHECK_EQ(cpuperf_ids_check(l, cpuperf_t6050, 3), -10);
    CHECK_EQ(cpuperf_ids_check(NULL, cpuperf_t6050, 3), -1);
    CHECK_EQ(cpuperf_ids_check(cpuperf_t6050_ids, NULL, 3), -1);
    /* n beyond CPUPERF_NCLUSTERS is refused (guard in cpuperf_ids_check) */
    CHECK_EQ(cpuperf_ids_check(cpuperf_t6050_ids, cpuperf_t6050, 4), -1);
    /* prefix of a table name must not match, on either side */
    {
        struct cpuperf_cluster_desc d[3];
        memcpy(d, cpuperf_t6050, sizeof(d));
        d[0].adt_table = "voltage-states22";
        CHECK_EQ(cpuperf_ids_check(cpuperf_t6050_ids, d, 3), -10);
        memcpy(l, cpuperf_t6050_ids, sizeof(l));
        l[0].adt_table = "voltage-states22";
        CHECK_EQ(cpuperf_ids_check(l, cpuperf_t6050, 3), -10);
    }
}

TEST(guard_cfg_t6050_lts_cap_is_off_until_the_decode_is_fixed)
{
    struct guard_cfg c;
    cpuperf_guard_cfg_t6050(&c);
    for (u32 i = 0; i < 3; i++)
        CHECK_EQ(c.cl[i].lts_idx, GUARD_CAP_NONE);
    CHECK_EQ(c.lts_mc, 102000);
    CHECK(guard_cfg_valid(&c));
}
