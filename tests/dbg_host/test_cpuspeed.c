/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* cpuspeed.c: the PSC word to MHz mapping with the T6050 ADT tables, every unknown fallback, the PSC address derivation and the name. */
#include "dbg_test.h"
#include "cpuspeed.h"
#include <string.h>

/* PROVEN: /arm-io/pmgr voltage-states22-sram / 23-sram (clusters 0 and 1) and voltage-states5-sram (cluster 2), first field, kHz. */
static const u32 m_khz[15] = {1344000, 1644000, 1992000, 2304000, 2652000, 2964000, 3240000, 3504000,
                              3696000, 3876000, 4044000, 4176000, 4284000, 4308000, 4380000};
static const u32 p_khz[20] = {1308000, 1620000, 1980000, 2292000, 2580000, 2880000, 3180000, 3432000, 3648000, 3828000,
                              3984000, 4104000, 4188000, 4236000, 4284000, 4308000, 4332000, 4428000, 4512000, 4608000};

/* the PSC words read on the M5 Pro at boot (docs: 0x400106 / 0x400102 / 0x400102) */
#define PSC_C0 0x400106ULL
#define PSC_C1 0x400102ULL
#define PSC_C2 0x400102ULL

TEST(index_from_psc_is_field_minus_two)
{
    u32 idx = 99;

    CHECK_EQ(cpuspeed_psc_index(PSC_C0, 15, &idx), 0);
    CHECK_EQ(idx, 4);
    CHECK_EQ(cpuspeed_psc_index(PSC_C1, 15, &idx), 0);
    CHECK_EQ(idx, 0);
    CHECK_EQ(cpuspeed_psc_index(0x10, 15, &idx), 0); /* field 16 = the last M row */
    CHECK_EQ(idx, 14);
}

TEST(index_refuses_busy_pending_and_out_of_table)
{
    u32 idx = 77;

    CHECK_EQ(cpuspeed_psc_index(PSC_C0 | (1ULL << 31), 15, &idx), -1); /* BUSY: a change is in flight */
    CHECK_EQ(cpuspeed_psc_index(PSC_C0 | (1ULL << 7), 15, &idx), -1);  /* APSC pending */
    CHECK_EQ(cpuspeed_psc_index(0x400101, 15, &idx), -2);              /* field 1: below the +2 base */
    CHECK_EQ(cpuspeed_psc_index(0x400000, 15, &idx), -2);
    CHECK_EQ(cpuspeed_psc_index(0x400111, 15, &idx), -2);              /* field 17 = row 15 of 15 */
    CHECK_EQ(cpuspeed_psc_index(PSC_C0, 0, &idx), -2);
    CHECK_EQ(cpuspeed_psc_index(PSC_C0, 31, &idx), -2);
    CHECK_EQ(idx, 77); /* untouched on failure */
}

TEST(resolve_maps_the_three_boot_clusters_to_their_mhz)
{
    struct cpuspeed_out o;

    cpuspeed_resolve(true, PSC_C0, m_khz, 15, &o);
    CHECK_EQ(o.flags, CPUSPEED_F_BOOT | CPUSPEED_F_TABLE);
    CHECK_EQ(o.boot_mhz, 2652);
    CHECK_EQ(o.max_mhz, 4380); /* the table's top, not the current row */
    CHECK_EQ(o.index, 4);
    CHECK_EQ(o.psc_raw, PSC_C0);
    cpuspeed_resolve(true, PSC_C1, m_khz, 15, &o);
    CHECK_EQ(o.boot_mhz, 1344);
    CHECK_EQ(o.index, 0);
    cpuspeed_resolve(true, PSC_C2, p_khz, 20, &o);
    CHECK_EQ(o.boot_mhz, 1308);
    CHECK_EQ(o.max_mhz, 4608);
}

TEST(resolve_follows_a_new_psc_value)
{
    struct cpuspeed_out o;

    /* a later stage that moves cluster 1 to index 4 (PSC 6): the same call reports 2652 */
    cpuspeed_resolve(true, (PSC_C1 & ~0x1fULL) | 6, m_khz, 15, &o);
    CHECK_EQ(o.boot_mhz, 2652);
    CHECK_EQ(o.index, 4);
}

TEST(resolve_unknown_without_a_read)
{
    struct cpuspeed_out o;

    cpuspeed_resolve(false, PSC_C0, m_khz, 15, &o);
    CHECK_EQ(o.flags, CPUSPEED_F_TABLE); /* the table is known, the speed is not */
    CHECK_EQ(o.boot_mhz, 0);
    CHECK_EQ(o.index, CPUSPEED_NO_INDEX);
    CHECK_EQ(o.psc_raw, 0);
    CHECK_EQ(o.max_mhz, 4380);
}

TEST(resolve_unknown_for_a_busy_or_unmatched_psc_word)
{
    struct cpuspeed_out o;

    cpuspeed_resolve(true, PSC_C0 | (1ULL << 31), m_khz, 15, &o);
    CHECK_EQ(o.boot_mhz, 0);
    CHECK_EQ(o.index, CPUSPEED_NO_INDEX);
    cpuspeed_resolve(true, 0x400111, m_khz, 15, &o); /* names a row the table does not have */
    CHECK_EQ(o.flags, CPUSPEED_F_TABLE);
    CHECK_EQ(o.boot_mhz, 0);
    cpuspeed_resolve(true, 0, m_khz, 15, &o);
    CHECK_EQ(o.boot_mhz, 0);
}

TEST(resolve_unknown_without_a_usable_table)
{
    struct cpuspeed_out o;
    u32 bad[3] = {1344000, 1344000, 1992000}; /* not strictly increasing */
    u32 zero[2] = {0, 1000000};

    cpuspeed_resolve(true, PSC_C0, NULL, 0, &o);
    CHECK_EQ(o.flags, 0);
    CHECK_EQ(o.boot_mhz, 0);
    CHECK_EQ(o.max_mhz, 0);
    cpuspeed_resolve(true, PSC_C0, bad, 3, &o);
    CHECK_EQ(o.flags, 0);
    cpuspeed_resolve(true, PSC_C0, zero, 2, &o);
    CHECK_EQ(o.flags, 0);
    cpuspeed_resolve(true, PSC_C0, m_khz, 31, &o);
    CHECK_EQ(o.flags, 0);
}

TEST(resolve_max_is_the_table_top_whatever_the_boot_reading)
{
    struct cpuspeed_out o;

    cpuspeed_resolve(true, PSC_C0, m_khz, 15, &o);
    CHECK_EQ(o.max_mhz, 4380);
    CHECK_EQ(o.boot_mhz, 2652);
    cpuspeed_resolve(true, PSC_C2, p_khz, 20, &o); /* the P cluster boots at its lowest row, its max is still 4608 */
    CHECK_EQ(o.max_mhz, 4608);
    CHECK_EQ(o.boot_mhz, 1308);
    cpuspeed_resolve(true, PSC_C0 | (1ULL << 31), m_khz, 15, &o); /* no boot reading: max stays, boot is unknown */
    CHECK_EQ(o.max_mhz, 4380);
    CHECK_EQ(o.boot_mhz, 0);
}

TEST(khz_to_mhz_rounds_to_nearest)
{
    CHECK_EQ(cpuspeed_khz_to_mhz(1308000), 1308);
    CHECK_EQ(cpuspeed_khz_to_mhz(2652499), 2652);
    CHECK_EQ(cpuspeed_khz_to_mhz(2652500), 2653);
    CHECK_EQ(cpuspeed_khz_to_mhz(0), 0);
    CHECK_EQ(cpuspeed_khz_to_mhz(0xFFFFFFFFU), 4294967);
}

TEST(psc_address_is_derived_only_for_t6050_with_the_matching_cpm_block)
{
    CHECK_EQ(cpuspeed_psc_pa(0x6050, 0, 0x210e40000ULL), 0x210e20020ULL);
    CHECK_EQ(cpuspeed_psc_pa(0x6050, 1, 0x211e40000ULL), 0x211e20020ULL);
    CHECK_EQ(cpuspeed_psc_pa(0x6050, 2, 0x212e40000ULL), 0x212e20020ULL);
    CHECK_EQ(cpuspeed_psc_pa(0x6050, 2, 0x211e40000ULL), 0); /* cpm block of another cluster */
    CHECK_EQ(cpuspeed_psc_pa(0x6050, 0, 0), 0);               /* ADT without cpm-impl-reg */
    CHECK_EQ(cpuspeed_psc_pa(0x6050, 3, 0x213e40000ULL), 0);
    CHECK_EQ(cpuspeed_psc_pa(0x6041, 0, 0x210e40000ULL), 0);  /* no address for another chip */
}

TEST(cpuspeed_psc_t6050_only)
{
    for (u32 c = 0; c < 3; c++) /* the old literals for T6050, from the descriptor */
        CHECK_EQ(cpuspeed_psc_pa(0x6050, c, 0x210e20020ULL - 0x20 + 0x20000 + (u64)c * 0x1000000ULL), 0x210e20020ULL + (u64)c * 0x1000000ULL);
    CHECK_EQ(cpuspeed_psc_pa(0x6050, 3, 0x213e40000ULL), 0);
    for (u32 c = 0; c < 4; c++) /* PSC reads stay off for 0x6051 and every other chip */
        CHECK_EQ(cpuspeed_psc_pa(0x6051, c, 0x210e40000ULL + (u64)c * 0x1000000ULL), 0);
    CHECK_EQ(cpuspeed_psc_pa(0x8103, 0, 0x210e40000ULL), 0);
}

TEST(name_for_t6050_and_for_others)
{
    char n[48];

    CHECK_EQ(cpuspeed_name("t6050\0", 6, n, sizeof n), 12);
    CHECK_STR(n, "Apple M5 Pro");
    cpuspeed_name("t6050", 5, n, sizeof n);
    CHECK_STR(n, "Apple M5 Pro");
    cpuspeed_name("t6041", 6, n, sizeof n);
    CHECK_STR(n, "Apple Silicon (t6041)");
    cpuspeed_name(NULL, 0, n, sizeof n);
    CHECK_STR(n, "Apple Silicon");
    cpuspeed_name("a b", 3, n, sizeof n); /* not printable-without-space: not echoed */
    CHECK_STR(n, "Apple Silicon");
}

TEST(name_is_cut_and_terminated_in_a_small_buffer)
{
    char n[8];

    CHECK_EQ(cpuspeed_name("t6050", 5, n, sizeof n), 7);
    CHECK_STR(n, "Apple M");
    CHECK_EQ(cpuspeed_name("t6050", 5, n, 0), 0);
}
