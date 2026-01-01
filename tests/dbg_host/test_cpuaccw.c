// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* cpuperf_accw.c: ACC counter-bank witness decode (plan Task BU4-6). Pure, no hardware. */
#include "dbg_test.h"
#include "cpuperf_accw.h"
#include <string.h>

TEST(accw_limits)
{
    CHECK_EQ(accw_n_limit(0), 20);
    CHECK_EQ(accw_n_limit(1), 20);
    CHECK_EQ(accw_n_limit(2), 22);
    CHECK_EQ(accw_n_limit(3), 0);
}

TEST(accw_pa_exact)
{
    CHECK_EQ(accw_pa(0, true, 0), 0x210e20500ULL);
    CHECK_EQ(accw_pa(0, false, 6), 0x210e20430ULL);
    CHECK_EQ(accw_pa(1, false, 2), 0x211e20410ULL);
    CHECK_EQ(accw_pa(1, true, 19), 0x211e20598ULL);
    CHECK_EQ(accw_pa(2, true, 21), 0x212e205a8ULL);
    CHECK_EQ(accw_pa(0, true, 20), 0);
    CHECK_EQ(accw_pa(2, true, 22), 0);
    CHECK_EQ(accw_pa(3, true, 0), 0);
}

static void base(u64 *b, u64 *a, u32 n)
{
    for (u32 i = 0; i < n; i++) {
        b[i] = 10 + 10ULL * i;
        a[i] = b[i];
    }
}

TEST(accw_decode_one)
{
    u64 b[20], a[20];
    char buf[64];
    base(b, a, 20);
    a[6] += 24000;
    struct accw_result r = accw_decode(0, b, a, 20);
    CHECK_EQ(r.rc, ACCW_ONE);
    CHECK_EQ(r.n, 6);
    CHECK_EQ(r.delta, 24000);
    CHECK_EQ(r.grown_mask, 0x40);
    accw_format(0, &r, buf, sizeof(buf));
    CHECK(strcmp(buf, "accw c0 one n=6 psc=6 delta=24000") == 0);
}

TEST(accw_decode_idle_slot)
{
    u64 b[20], a[20];
    base(b, a, 20);
    a[0] += 5;
    struct accw_result r = accw_decode(0, b, a, 20);
    CHECK_EQ(r.rc, ACCW_ONE);
    CHECK_EQ(r.n, 0);
}

TEST(accw_decode_none)
{
    u64 b[22], a[22];
    char buf[64];
    base(b, a, 22);
    struct accw_result r = accw_decode(2, b, a, 22);
    CHECK_EQ(r.rc, ACCW_NONE);
    CHECK_EQ(r.grown_mask, 0);
    accw_format(2, &r, buf, sizeof(buf));
    CHECK(strcmp(buf, "accw c2 none") == 0);
}

TEST(accw_decode_several)
{
    u64 b[20], a[20];
    char buf[64];
    base(b, a, 20);
    a[2] += 1;
    a[3] += 1;
    struct accw_result r = accw_decode(1, b, a, 20);
    CHECK_EQ(r.rc, ACCW_SEVERAL);
    CHECK_EQ(r.grown_mask, 0xc);
    CHECK_EQ(r.n, 0);
    CHECK_EQ(r.delta, 0);
    accw_format(1, &r, buf, sizeof(buf));
    CHECK(strcmp(buf, "accw c1 several mask=0xc") == 0);
}

TEST(accw_decode_backwards)
{
    u64 b[20], a[20];
    char buf[64];
    base(b, a, 20);
    a[2] += 9;
    a[4] -= 1;
    struct accw_result r = accw_decode(0, b, a, 20);
    CHECK_EQ(r.rc, ACCW_BACKWARDS);
    CHECK_EQ(r.n, 4);
    CHECK_EQ(r.grown_mask, 0);
    CHECK_EQ(r.delta, 0);
    accw_format(0, &r, buf, sizeof(buf));
    CHECK(strcmp(buf, "accw c0 backwards n=4") == 0);
}

TEST(accw_decode_backwards_first)
{
    u64 b[20], a[20];
    base(b, a, 20);
    a[3] -= 1;
    a[5] -= 1;
    struct accw_result r = accw_decode(0, b, a, 20);
    CHECK_EQ(r.rc, ACCW_BACKWARDS);
    CHECK_EQ(r.n, 3);
}

TEST(accw_decode_bad_args)
{
    u64 b[23] = {0}, a[23] = {0};
    char buf[64];
    CHECK_EQ(accw_decode(0, NULL, a, 20).rc, ACCW_BAD_ARGS);
    CHECK_EQ(accw_decode(0, b, NULL, 20).rc, ACCW_BAD_ARGS);
    CHECK_EQ(accw_decode(0, b, a, 0).rc, ACCW_BAD_ARGS);
    CHECK_EQ(accw_decode(2, b, a, 23).rc, ACCW_BAD_ARGS);
    CHECK_EQ(accw_decode(0, b, a, 21).rc, ACCW_BAD_ARGS);
    CHECK_EQ(accw_decode(3, b, a, 1).rc, ACCW_BAD_ARGS);
    struct accw_result r = accw_decode(0, NULL, a, 20);
    accw_format(0, &r, buf, sizeof(buf));
    CHECK(strcmp(buf, "accw c0 bad-args") == 0);
}

TEST(accw_format_truncates)
{
    struct accw_result r = {ACCW_NONE, 0, 0, 0};
    char buf[8];
    memset(buf, 'x', sizeof(buf));
    size_t n = accw_format(0, &r, buf, sizeof(buf));
    CHECK_EQ(n, 7);
    CHECK(strcmp(buf, "accw c0") == 0);
}

TEST(accw_format_small_caps)
{
    struct accw_result r = {ACCW_NONE, 0, 0, 0};
    char g[2] = {'x', 'x'};
    CHECK_EQ(accw_format(0, &r, g + 1, 0), 0);
    CHECK(g[0] == 'x' && g[1] == 'x');
    char c[1] = {'x'};
    CHECK_EQ(accw_format(0, &r, c, 1), 0);
    CHECK_EQ(c[0], 0);
}
