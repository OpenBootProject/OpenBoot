// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* tsens_t6050.c: T6050 cluster temperature-sensor sites and decode (plan Task BU3-1). */
#include "dbg_test.h"
#include "soc/t6050/tsens_t6050.h"
#include <string.h>

static int basefor(u32 c, u32 s)
{
    static const int pacc[3] = {0xc0, 0x180, 0x230};
    static const int m0[3] = {0x2c0, 0x350, 0x3c0};
    static const int m1[3] = {0x480, 0x510, 0x580};
    return c == TSENS_PACC ? pacc[s] : c == TSENS_MACC0 ? m0[s] : m1[s];
}

static void spot(u32 id, u32 cl, u32 sub, u32 idx, u32 cal, u32 bit, const char *name)
{
    const struct tsens_site *t = &tsens_sites[id - 7];
    CHECK_EQ(t->adt_id, id);
    CHECK_EQ(t->cluster, cl);
    CHECK_EQ(t->sub, sub);
    CHECK_EQ(t->idx, idx);
    CHECK_EQ(t->cal64, cal);
    CHECK_EQ(t->ptd_bit, bit);
    CHECK(strcmp(t->name, name) == 0);
}

TEST(sites_table)
{
    u32 n[3] = {0, 0, 0};
    for (u32 i = 0; i < TSENS_NSITES; i++) {
        const struct tsens_site *t = &tsens_sites[i];
        u32 c = t->cal64;
        CHECK_EQ(t->adt_id, 7 + i);
        CHECK(t->cluster < 3);
        CHECK(t->sub < 3);
        CHECK(t->idx < 12);
        CHECK(c == 440 || c == 587 || c == 657 || c == 872 || c == 1128 || c == 1240);
        CHECK_EQ(t->ptd_bit, basefor(t->cluster, t->sub) + 0x10 * t->idx);
        n[t->cluster]++;
    }
    CHECK_EQ(n[TSENS_MACC0], 20);
    CHECK_EQ(n[TSENS_MACC1], 20);
    CHECK_EQ(n[TSENS_PACC], 23);
    spot(7, TSENS_PACC, 0, 0, 872, 0xc0, "Tp00ci");
    spot(18, TSENS_PACC, 0, 11, 1240, 0x170, "Tp005i");
    spot(19, TSENS_PACC, 1, 3, 440, 0x1b0, "Tp00li");
    spot(23, TSENS_PACC, 1, 10, 657, 0x220, "Tp00si");
    spot(29, TSENS_PACC, 2, 5, 1240, 0x280, "Tp008i");
    spot(30, TSENS_MACC0, 0, 0, 872, 0x2c0, "Tm003i");
    spot(39, TSENS_MACC0, 1, 3, 587, 0x380, "Tm00li");
    spot(49, TSENS_MACC0, 2, 8, 1240, 0x440, "Tm00hi");
    spot(50, TSENS_MACC1, 0, 0, 872, 0x480, "Tm013i");
    spot(60, TSENS_MACC1, 1, 4, 587, 0x550, "Tm01mi");
    spot(69, TSENS_MACC1, 2, 8, 1240, 0x600, "Tm01hi");
}

TEST(pa_rules)
{
    u64 pa = 0x5a5a;
    CHECK(tsens_sample_pa(TSENS_PACC, 0, 0, &pa)); CHECK_EQ(pa, 0x212ee4000ULL);
    CHECK(tsens_sample_pa(TSENS_PACC, 1, 3, &pa)); CHECK_EQ(pa, 0x212eec600ULL);
    CHECK(tsens_sample_pa(TSENS_PACC, 2, 5, &pa)); CHECK_EQ(pa, 0x212ef4a00ULL);
    CHECK(tsens_sample_pa(TSENS_MACC0, 0, 8, &pa)); CHECK_EQ(pa, 0x210ee5000ULL);
    CHECK(tsens_sample_pa(TSENS_MACC1, 2, 8, &pa)); CHECK_EQ(pa, 0x211ef5000ULL);
    CHECK(tsens_alarm_pa(TSENS_PACC, 0, 0, &pa)); CHECK_EQ(pa, 0x212ee1008ULL);
    CHECK(tsens_alarm_pa(TSENS_MACC0, 1, 3, &pa)); CHECK_EQ(pa, 0x210ee9608ULL);
    pa = 0x5a5a;
    CHECK(!tsens_sample_pa(3, 0, 0, &pa));
    CHECK(!tsens_sample_pa(0, 3, 0, &pa));
    CHECK(!tsens_sample_pa(0, 0, 12, &pa));
    CHECK(!tsens_sample_pa(0, 0, 0, NULL));
    CHECK(!tsens_alarm_pa(3, 0, 0, &pa));
    CHECK(!tsens_alarm_pa(0, 3, 0, &pa));
    CHECK(!tsens_alarm_pa(0, 0, 12, &pa));
    CHECK(!tsens_alarm_pa(0, 0, 0, NULL));
    CHECK_EQ(pa, 0x5a5a);
}

static void dec(u32 raw, int valid, int t64)
{
    struct tsens_sample s = {0};
    tsens_decode(raw, &s);
    CHECK_EQ(s.valid, valid);
    CHECK_EQ(s.t64, t64);
}

static void decf(u16 f, int valid, int t64)
{
    struct tsens_sample s = {0};
    tsens_decode_field(f, &s);
    CHECK_EQ(s.valid, valid);
    CHECK_EQ(s.t64, t64);
}

TEST(decode_vectors)
{
    dec(0x80000a00u, 1, 2560);
    dec(0x00000a00u, 0, 2560);
    dec(0x80007fffu, 1, -1);
    dec(0x80004000u, 1, -16384);
    dec(0x80003fffu, 1, 16383);
    dec(0xffff8a00u, 1, 2560);
    decf(0x8123, 1, 291);
    decf(0x89ab, 1, 2475);
    decf(0x7fff, 0, -1);
    tsens_decode(0x80000a00u, NULL);
    tsens_decode_field(0x8123, NULL);
}

TEST(mc_vectors)
{
    CHECK_EQ(tsens_t64_to_mc(2560), 40000);
    CHECK_EQ(tsens_t64_to_mc(6400), 100000);
    CHECK_EQ(tsens_t64_to_mc(7040), 110000);
    CHECK_EQ(tsens_t64_to_mc(1), 15);
    CHECK_EQ(tsens_t64_to_mc(-1), -15);
    CHECK_EQ(tsens_t64_to_mc(-16384), -256000);
    CHECK_EQ(tsens_cal_mc(2560, 872), 53625);
    CHECK_EQ(tsens_cal_mc(6400, 1240), 119375);
    CHECK_EQ(tsens_cal_mc(16383, 1240), 275359);
    CHECK_EQ(tsens_cal_mc(-1, 440), 6859);
}

TEST(ptd_vectors)
{
    u64 w = 0x89ab81230a007fffULL;
    CHECK_EQ(tsens_ptd_field(w, 0xc0), 0x7fff);
    CHECK_EQ(tsens_ptd_field(w, 0xd0), 0x0a00);
    CHECK_EQ(tsens_ptd_field(w, 0xe0), 0x8123);
    CHECK_EQ(tsens_ptd_field(w, 0xf0), 0x89ab);
    CHECK_EQ(tsens_ptd_entry(0xc0), 3);
    CHECK_EQ(tsens_ptd_entry(0x170), 5);
    CHECK_EQ(tsens_ptd_entry(0x2c0), 11);
    CHECK_EQ(tsens_ptd_entry(0x440), 17);
    CHECK_EQ(tsens_ptd_entry(0x480), 18);
    CHECK_EQ(tsens_ptd_entry(0x600), 24);
}

TEST(max_rules)
{
    u32 raw[3] = {0x80000a00u, 0x00007000u, 0x80001900u};
    u16 cal[3] = {872, 1240, 1240};
    u32 bad[2] = {0x00000a00u, 0x00000b00u};
    s32 mx = 77;
    u32 nv = 88;
    CHECK(tsens_max_cal_mc(raw, cal, 3, &mx, &nv));
    CHECK_EQ(mx, 119375);
    CHECK_EQ(nv, 2);
    mx = 77; nv = 88;
    CHECK(!tsens_max_cal_mc(bad, cal, 2, &mx, &nv));
    CHECK_EQ(mx, 77); CHECK_EQ(nv, 88);
    CHECK(!tsens_max_cal_mc(raw, cal, 0, &mx, &nv));
    CHECK(!tsens_max_cal_mc(NULL, cal, 3, &mx, &nv));
    CHECK(!tsens_max_cal_mc(raw, NULL, 3, &mx, &nv));
    CHECK(!tsens_max_cal_mc(raw, cal, 3, NULL, &nv));
    CHECK(!tsens_max_cal_mc(raw, cal, 3, &mx, NULL));
    CHECK_EQ(mx, 77); CHECK_EQ(nv, 88);
}

/* Decode of real hardware words (run b-r4b-2, hw-run-b-hwprobe-1.md): bits 14:0 + cal64 is the guard input; bits 30:16 sits within 2 C of the SMC
 * P-cluster keys (31-33 C) while the guard input reads 46-60 C at idle, i.e. 14-28 C HOT. The guard's decode is a fail-safe hot reading (ruling R5-1), not
 * a die temperature; the 106 / 102 / 110 C thresholds are on that scale. This test pins the decode so a change of the field is a deliberate act. */
TEST(decode_pins_the_hot_biased_field_of_real_words)
{
    struct tsens_sample s;
    tsens_decode(0x88190b79u, &s); /* TSP0 */
    CHECK(s.valid);
    CHECK_EQ(s.t64, 2937);
    CHECK_EQ(tsens_cal_mc(s.t64, tsens_sites[0].cal64), 59515); /* adt id 7 = TSP0 (PACC 0/0): the guard input of the run, 59.5 C at an idle die of ~32 C */
}
