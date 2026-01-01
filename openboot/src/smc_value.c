/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* SMC value decode, integer only. See smc_value.h. */
#include "smc_value.h"

#define S32_MAX_U 0x7fffffffULL
#define S32_MIN_MAG 0x80000000ULL

static int sat_pos(s32 *milli)
{
    *milli = (s32)S32_MAX_U;
    return SMC_VAL_SAT;
}

static int sat_neg(s32 *milli)
{
    *milli = (s32)(-(s64)S32_MIN_MAG);
    return SMC_VAL_SAT;
}

/* sign + magnitude to s32 */
static int from_mag(bool neg, u64 mag, s32 *milli)
{
    if (!neg) {
        if (mag > S32_MAX_U)
            return sat_pos(milli);
        *milli = (s32)mag;
        return SMC_VAL_OK;
    }
    if (mag > S32_MIN_MAG)
        return sat_neg(milli);
    *milli = (s32)(-(s64)mag);
    return SMC_VAL_OK;
}

int smc_flt_bits_to_milli(u32 bits, s32 *milli)
{
    if (!milli)
        return SMC_VAL_BADSIZE;
    bool neg = (bits >> 31) != 0;
    u32 exp = (bits >> 23) & 0xff;
    u32 mant = bits & 0x7fffff;
    *milli = 0;
    if (exp == 0xff)
        return SMC_VAL_NAN;
    if (exp == 0)
        return SMC_VAL_OK; /* zero and subnormals are below 0.5 milli */
    u64 p = (u64)(mant | (1u << 23)) * 1000u; /* < 2^34 */
    int e2 = (int)exp - 150;
    u64 mag;
    if (e2 >= 0) {
        if (e2 > 63 || ((p << e2) >> e2) != p)
            return neg ? sat_neg(milli) : sat_pos(milli);
        mag = p << e2;
    } else {
        int s = -e2;
        if (s > 63)
            mag = 0;
        else
            mag = p >> s; /* truncation toward zero: the shift drops the fraction of the magnitude and
                           * the sign is applied last. PROVEN for Linux: drivers/hwmon/macsmc-hwmon.c:143-184 @ v7.3 */
    }
    return from_mag(neg, mag, milli);
}

static u64 le_u(const u8 *b, unsigned n)
{
    u64 v = 0;
    for (unsigned i = n; i > 0; i--)
        v = (v << 8) | b[i - 1];
    return v;
}

static int fail(int rc, s32 *milli)
{
    *milli = 0;
    return rc;
}

int smc_val_decode_milli(u32 type, const u8 *bytes, u8 size, bool swap, s32 *milli)
{
    if (!milli)
        return SMC_VAL_BADSIZE;
    if (!bytes)
        return fail(SMC_VAL_BADSIZE, milli);
    unsigned want;
    switch (type) {
    case SMC_T_FLT:
        want = 4;
        break;
    case SMC_T_IOFT:
        want = 8;
        break;
    case SMC_T_UI8:
    case SMC_T_SI8:
    case SMC_T_FLAG:
        want = 1;
        break;
    case SMC_T_SP78:
    case SMC_T_UI16:
    case SMC_T_SI16:
        want = 2;
        break;
    case SMC_T_UI32:
    case SMC_T_SI32:
        want = 4;
        break;
    default:
        return fail(SMC_VAL_UNSUPPORTED, milli);
    }
    if (size != want)
        return fail(SMC_VAL_BADSIZE, milli);

    switch (type) {
    case SMC_T_FLT: {
        u32 bits = swap ? (u32)bytes[0] << 24 | (u32)bytes[1] << 16 | (u32)bytes[2] << 8 | bytes[3]
                        : (u32)le_u(bytes, 4);
        return smc_flt_bits_to_milli(bits, milli);
    }
    case SMC_T_IOFT: {
        /* milli = floor(v * 1000 / 65536) = (v >> 16) * 1000 + (((v & 0xffff) * 1000) >> 16), unsigned,
         * little-endian u64, 48.16. PROVEN for Linux: drivers/hwmon/macsmc-hwmon.c:124-137 @ v7.3,
         * include/linux/mfd/macsmc.h:58 "48.16". Above INT32_MAX -> INT32_MAX and SMC_VAL_SAT. */
        u64 v = le_u(bytes, 8);
        u64 ip = v >> 16, fr = v & 0xffff;
        if (ip > S32_MAX_U / 1000)
            return sat_pos(milli);
        return from_mag(false, ip * 1000 + ((fr * 1000) >> 16), milli);
    }
    case SMC_T_SP78: {
        /* sp78: big-endian s16, `swap` ignored; milli = 250 * floor(v / 64). PROVEN for Linux:
         * drivers/hwmon/applesmc.c:503, :514, :1267 (250 * (value >> 6)) @ v7.3; use on T6050 INFERRED
         * until H2 (U-B6). No signed right shift: floor written with unsigned magnitude. */
        s32 v = (s16)(u16)((u16)bytes[0] << 8 | bytes[1]);
        s32 q = v >= 0 ? v / 64 : -((-v + 63) / 64);
        *milli = 250 * q;
        return SMC_VAL_OK;
    }
    case SMC_T_FLAG:
        *milli = bytes[0] != 0 ? 1000 : 0;
        return SMC_VAL_OK;
    case SMC_T_SI8:
    case SMC_T_SI16:
    case SMC_T_SI32: {
        u64 u = le_u(bytes, want);
        u64 sign = 1ULL << (want * 8 - 1);
        bool neg = (u & sign) != 0;
        u64 mag = neg ? (sign << 1) - u : u; /* two's complement magnitude, <= 2^31 */
        return from_mag(neg, mag * 1000, milli);
    }
    default: /* ui8, ui16, ui32 */
        return from_mag(false, le_u(bytes, want) * 1000, milli);
    }
}

bool smc_temp_plausible(s32 mc, s32 lo_mc, s32 hi_mc)
{
    return mc >= lo_mc && mc <= hi_mc;
}
