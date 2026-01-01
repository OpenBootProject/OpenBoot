// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* smc_value.c: integer-only SMC value decode (design D§5.1.4, ). The test may use host
 * float and memcpy to build bit patterns; the module may not. */
#include "dbg_test.h"
#include "smc_value.h"
#include <string.h>
#include <stdint.h>

static u32 fb(float f)
{
    u32 b;
    memcpy(&b, &f, 4);
    return b;
}

static void flt_is(float f, s32 want)
{
    s32 m = 12345;
    CHECK_EQ(smc_flt_bits_to_milli(fb(f), &m), SMC_VAL_OK);
    CHECK_EQ(m, want);
}

TEST(flt_values)
{
    flt_is(0.0f, 0);
    flt_is(1.0f, 1000);
    flt_is(45.5f, 45500);
    flt_is(-1.0f, -1000);
    flt_is(100.0f, 100000);
    flt_is(0.0015f, 1);
    flt_is(-0.0015f, -1);
    flt_is(1e-40f, 0);
    flt_is(-0.0f, 0);
}

TEST(flt_nan_inf)
{
    u32 bits[] = {0x7fc00000u, 0x7f800000u, 0xff800000u};
    for (int i = 0; i < 3; i++) {
        s32 m = 77;
        CHECK_EQ(smc_flt_bits_to_milli(bits[i], &m), SMC_VAL_NAN);
        CHECK_EQ(m, 0);
    }
}

TEST(flt_saturates)
{
    s32 m = 0;
    CHECK_EQ(smc_flt_bits_to_milli(fb(3.0e6f), &m), SMC_VAL_SAT);
    CHECK_EQ(m, INT32_MAX);
    CHECK_EQ(smc_flt_bits_to_milli(fb(-3.0e6f), &m), SMC_VAL_SAT);
    CHECK_EQ(m, INT32_MIN);
    CHECK_EQ(smc_flt_bits_to_milli(fb(3.0e38f), &m), SMC_VAL_SAT); /* shift overflow path */
    CHECK_EQ(m, INT32_MAX);
    CHECK_EQ(smc_flt_bits_to_milli(fb(-3.0e38f), &m), SMC_VAL_SAT);
    CHECK_EQ(m, INT32_MIN);
    /* just inside and just outside the s32 range */
    CHECK_EQ(smc_flt_bits_to_milli(fb(2147483.0f), &m), SMC_VAL_OK);
    CHECK_EQ(m, 2147483000);
    CHECK_EQ(smc_flt_bits_to_milli(fb(2147484.0f), &m), SMC_VAL_SAT);
}

TEST(flt_truncates)
{
    flt_is(0.0005f, 0); /* truncation toward zero (macsmc-hwmon.c:143-184 @ v7.3) */
    flt_is(-0.0005f, 0);
    flt_is(0.9999f, 999);
    flt_is(-0.9999f, -999);
    flt_is(45.5f, 45500);
}

TEST(flt_bytes_le_and_swap)
{
    u8 le[4] = {0x00, 0x00, 0x36, 0x42};
    u8 be[4] = {0x42, 0x36, 0x00, 0x00};
    s32 m = 0;
    CHECK_EQ(smc_val_decode_milli(SMC_T_FLT, le, 4, false, &m), SMC_VAL_OK);
    CHECK_EQ(m, 45500);
    CHECK_EQ(smc_val_decode_milli(SMC_T_FLT, be, 4, true, &m), SMC_VAL_OK);
    CHECK_EQ(m, 45500);
    /* swap without the flag does not give 45.5 */
    CHECK_EQ(smc_val_decode_milli(SMC_T_FLT, be, 4, false, &m), SMC_VAL_OK);
    CHECK(m != 45500);
}

static void ioft_is(u64 v, int rc, s32 want)
{
    u8 b[8];
    for (int i = 0; i < 8; i++)
        b[i] = (u8)(v >> (8 * i));
    s32 m = 99;
    CHECK_EQ(smc_val_decode_milli(SMC_T_IOFT, b, 8, false, &m), rc);
    CHECK_EQ(m, want);
}

TEST(ioft_floor)
{
    ioft_is(0x18000, SMC_VAL_OK, 1500);
    ioft_is(0, SMC_VAL_OK, 0);
    ioft_is(0x21, SMC_VAL_OK, 0);
    ioft_is(0xffffffffULL, SMC_VAL_OK, 65535999); /* floor, not round */
    ioft_is(0x8000, SMC_VAL_OK, 500);
}

TEST(ioft_saturates)
{
    ioft_is(0x0000800000000000ULL, SMC_VAL_SAT, INT32_MAX);
    ioft_is(0x8000000000000000ULL, SMC_VAL_SAT, INT32_MAX);
    ioft_is(0xffffffffffffffffULL, SMC_VAL_SAT, INT32_MAX);
    ioft_is((2147483ULL << 16) | 0xffff, SMC_VAL_SAT, INT32_MAX); /* 2147483999 > INT32_MAX */
    ioft_is(2147483ULL << 16, SMC_VAL_OK, 2147483000);
}

TEST(ints)
{
    s32 m = 0;
    u8 a[4] = {0xff, 0, 0, 0};
    CHECK_EQ(smc_val_decode_milli(SMC_T_UI8, a, 1, false, &m), SMC_VAL_OK);
    CHECK_EQ(m, 255000);
    u8 b[4] = {0x34, 0x12, 0, 0};
    CHECK_EQ(smc_val_decode_milli(SMC_T_UI16, b, 2, false, &m), SMC_VAL_OK);
    CHECK_EQ(m, 4660000);
    CHECK_EQ(smc_val_decode_milli(SMC_T_SI8, a, 1, false, &m), SMC_VAL_OK);
    CHECK_EQ(m, -1000);
    u8 c[4] = {0xfb, 0xff, 0xff, 0xff};
    CHECK_EQ(smc_val_decode_milli(SMC_T_SI32, c, 4, false, &m), SMC_VAL_OK);
    CHECK_EQ(m, -5000);
    u8 d[4] = {0xff, 0xff, 0xff, 0xff};
    CHECK_EQ(smc_val_decode_milli(SMC_T_UI32, d, 4, false, &m), SMC_VAL_SAT);
    CHECK_EQ(m, INT32_MAX);
    CHECK_EQ(smc_val_decode_milli(SMC_T_SI16, d, 2, false, &m), SMC_VAL_OK);
    CHECK_EQ(m, -1000);
    u8 e[4] = {0x00, 0x00, 0x00, 0x80}; /* si32 INT32_MIN */
    CHECK_EQ(smc_val_decode_milli(SMC_T_SI32, e, 4, false, &m), SMC_VAL_SAT);
    CHECK_EQ(m, INT32_MIN);
    /* swap applies to flt only: an int is unchanged by it */
    CHECK_EQ(smc_val_decode_milli(SMC_T_UI16, b, 2, true, &m), SMC_VAL_OK);
    CHECK_EQ(m, 4660000);
}

TEST(flag)
{
    s32 m = 5;
    u8 z = 0, s = 7;
    CHECK_EQ(smc_val_decode_milli(SMC_T_FLAG, &z, 1, false, &m), SMC_VAL_OK);
    CHECK_EQ(m, 0);
    CHECK_EQ(smc_val_decode_milli(SMC_T_FLAG, &s, 1, false, &m), SMC_VAL_OK);
    CHECK_EQ(m, 1000);
}

static void sp78_is(u8 hi, u8 lo, s32 want)
{
    u8 b[2] = {hi, lo};
    for (int sw = 0; sw < 2; sw++) {
        s32 m = 9;
        CHECK_EQ(smc_val_decode_milli(SMC_T_SP78, b, 2, sw != 0, &m), SMC_VAL_OK);
        CHECK_EQ(m, want);
    }
}

TEST(sp78_values)
{
    sp78_is(0x2d, 0x80, 45500);
    sp78_is(0xff, 0x80, -500);
    sp78_is(0x2d, 0x7f, 45250);
    sp78_is(0xff, 0xff, -250);
    sp78_is(0x7f, 0xff, 127750);
    sp78_is(0x80, 0x00, -128000);
    sp78_is(0x5f, 0x00, 95000);
}

TEST(sp78_bad_size)
{
    u8 b[4] = {0x2d, 0x80, 0, 0};
    s32 m = 9;
    CHECK_EQ(smc_val_decode_milli(SMC_T_SP78, b, 1, false, &m), SMC_VAL_BADSIZE);
    CHECK_EQ(m, 0);
    CHECK_EQ(smc_val_decode_milli(SMC_T_SP78, b, 4, false, &m), SMC_VAL_BADSIZE);
}

TEST(unknown_type_unsupported)
{
    u8 b[2] = {0x19, 0x80};
    s32 m = 9;
    CHECK_EQ(smc_val_decode_milli(SMC_TYPE('f', 'p', 'e', '2'), b, 2, false, &m), SMC_VAL_UNSUPPORTED);
    CHECK_EQ(m, 0);
    CHECK_EQ(smc_val_decode_milli(0, b, 2, false, &m), SMC_VAL_UNSUPPORTED);
}

TEST(bad_size)
{
    u8 b[8] = {0};
    s32 m = 9;
    CHECK_EQ(smc_val_decode_milli(SMC_T_FLT, b, 2, false, &m), SMC_VAL_BADSIZE);
    CHECK_EQ(m, 0);
    CHECK_EQ(smc_val_decode_milli(SMC_T_FLT, b, 8, false, &m), SMC_VAL_BADSIZE);
    CHECK_EQ(smc_val_decode_milli(SMC_T_IOFT, b, 4, false, &m), SMC_VAL_BADSIZE);
    CHECK_EQ(smc_val_decode_milli(SMC_T_UI16, b, 1, false, &m), SMC_VAL_BADSIZE);
    CHECK_EQ(smc_val_decode_milli(SMC_T_SI32, b, 0, false, &m), SMC_VAL_BADSIZE);
    CHECK_EQ(smc_val_decode_milli(SMC_T_FLAG, b, 2, false, &m), SMC_VAL_BADSIZE);
    m = 9;
    CHECK_EQ(smc_val_decode_milli(SMC_T_FLT, NULL, 4, false, &m), SMC_VAL_BADSIZE);
    CHECK_EQ(m, 0);
    CHECK_EQ(smc_val_decode_milli(SMC_T_FLT, b, 4, false, NULL), SMC_VAL_BADSIZE);
}

TEST(type_macro)
{
    CHECK_EQ(SMC_T_FLT, 0x666c7420u);
    CHECK_EQ(SMC_T_IOFT, 0x696f6674u);
    CHECK_EQ(SMC_T_UI8, 0x75693820u);
    CHECK_EQ(SMC_T_SP78, 0x73703738u);
}

TEST(plausible_window)
{
    CHECK(smc_temp_plausible(5000, 5000, 130000));
    CHECK(smc_temp_plausible(130000, 5000, 130000));
    CHECK(!smc_temp_plausible(4999, 5000, 130000));
    CHECK(!smc_temp_plausible(130001, 5000, 130000));
    CHECK(!smc_temp_plausible(50000, 130000, 5000)); /* inverted window accepts nothing */
}
