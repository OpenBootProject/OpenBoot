// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* ptd_decode.c: PTD slot address, metadata, AON budget and TR cap decode (plan Task BU2-1). The test may use host
 * float; the module may not. */
#include "dbg_test.h"
#include "ptd_decode.h"
#include <math.h>
#include <string.h>
#include <stdint.h>

TEST(slot_pa_rules)
{
    u64 pa = 0x1111;
    CHECK(ptd_slot_pa(PTD_AON_PEEK_BASE, 0x4000, 0x1a, &pa));
    CHECK_EQ(pa, 0x28cde01a0ULL);
    CHECK(ptd_slot_pa(PTD_AON_PEEK_BASE, 0x4000, 0x3ff, &pa));
    CHECK_EQ(pa, 0x28cde3ff0ULL);
    pa = 0x2222;
    CHECK(!ptd_slot_pa(PTD_AON_PEEK_BASE, 0x4000, 0x400, &pa));
    CHECK_EQ(pa, 0x2222);
    CHECK(ptd_slot_pa(PTD_PMGR_DB_BASE, 0x4000, 0x29a, &pa));
    CHECK_EQ(pa, 0x2842429a0ULL);
    CHECK(ptd_slot_pa(PTD_PMGR_DB_BASE, 0x4000, 0x2a2, &pa));
    CHECK_EQ(pa, 0x284242a20ULL);
    CHECK(ptd_slot_pa(PTD_PMGR_DB_BASE, 0x4000, 0x258, &pa));
    CHECK_EQ(pa, 0x284242580ULL);
    CHECK(!ptd_slot_pa(PTD_PMGR_DB_BASE, 0x4000, 0x29a, NULL));
    CHECK(!ptd_slot_pa(PTD_PMGR_DB_BASE, 0x4000, 0xffffffffu, &pa));
}

TEST(meta_rules)
{
    struct ptd_meta m;
    ptd_meta_decode(0x402, &m);
    CHECK_EQ(m.ts, 1);
    CHECK_EQ(m.flags, 2);
    CHECK(ptd_meta_applied(0x402));
    ptd_meta_decode(0x401, &m);
    CHECK_EQ(m.ts, 1);
    CHECK_EQ(m.flags, 1);
    CHECK(!ptd_meta_applied(0x401));
    ptd_meta_decode(0xfffffffffffffc03ULL, &m);
    CHECK_EQ(m.ts, 0x3fffffffffffffULL);
    CHECK_EQ(m.flags, 3);
    ptd_meta_decode(0x402, NULL);
}

static void bud(u64 v, u32 want)
{
    CHECK_EQ(ptd_budget_mw(v), want);
}

TEST(budget_vectors)
{
    bud(0x3c00, 1000);
    bud(0x3e00, 1500);
    bud(0x3555, 333);
    bud(0x4900, 10000);
    bud(0x5640, 100000);
    bud(0x1c00, 3);
    bud(0x7bff, 65504000);
    bud(0x0001, 0);
    bud(0x03ff, 0);
    bud(0x0000, 0);
    bud(0x8000, 0);
    bud(0xbc00, 0);
    bud(0xfc00, 0);
    bud(0x7e00, 0);
    bud(0x7c00, 0xffffffffu);
    bud(0xdeadbeef00003c00ULL, 1000);
}

static float half_to_float(u32 h)
{
    u32 s = h >> 15, e = (h >> 10) & 31, f = h & 0x3ff;
    float r;
    if (e == 31)
        r = f ? NAN : INFINITY;
    else if (e == 0)
        r = ldexpf((float)f, -24);
    else
        r = ldexpf((float)(f | 0x400), (int)e - 25);
    return s ? -r : r;
}

TEST(budget_matches_float_sequence_all)
{
    u32 bad = 0;
    for (u32 h = 0; h <= 0xffff; h++) {
        float s = half_to_float(h);
        float p = s * 1000.0f;
        u32 want;
        if (isnan(p) || p <= 0.0f)
            want = 0;
        else if (isinf(p) || p >= 4294967296.0f)
            want = 0xffffffffu;
        else
            want = (u32)p;
        if (ptd_budget_mw(h) != want)
            bad++;
    }
    CHECK_EQ(bad, 0);
}

static void tr(u64 v, u32 q, int alt)
{
    CHECK_EQ(ptd_tr_limit_q24(v), q);
    CHECK_EQ(ptd_tr_alt_reason(v), alt);
}

TEST(tr_vectors)
{
    tr(0, 0x01000000u, 0);
    tr(0x0000800000000000ULL, 0x00800000u, 0);
    tr(0x0001000000000000ULL, 0, 0);
    tr(0x0001000100000000ULL, 0xffffff00u, 0);
    tr(0x0200400000000000ULL, 0x00c00000u, 1);
    tr(0xffffffffffffffffULL, 0x01000100u, 1);
}
