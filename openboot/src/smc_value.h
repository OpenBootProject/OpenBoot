/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* SMC value decode: integer-only conversion of an SMC key value to milli-units (design D§5.1.4,
 * ). Pure: types.h only, no clock, no MMIO, no printf, no floating point.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with
 * EL2-backed registers), later a native Windows driver.
 *
 * Labels: 'flt ' little-endian binary32 is PROVEN (m1n1 smc.py TYPE_MAP "<f"); a reversed byte
 * order for some key is reported by the Asahi docs (recon-t6050-thermal.md Q1), hence the per-key
 * swap flag; 'ioft' as u64 48.16 fixed point is INFERRED (Asahi docs); sp78 decode PROVEN for Linux
 * applesmc, T6050 use INFERRED until H2 (U-B6); flt truncates and ioft floors as Linux macsmc-hwmon does
 * (BU1-2). */
#ifndef SMC_VALUE_H
#define SMC_VALUE_H

#include "types.h"

#define SMC_TYPE(a, b, c, d) ((u32)(a) << 24 | (u32)(b) << 16 | (u32)(c) << 8 | (u32)(d))
#define SMC_T_FLT SMC_TYPE('f', 'l', 't', ' ')
#define SMC_T_IOFT SMC_TYPE('i', 'o', 'f', 't')
#define SMC_T_UI8 SMC_TYPE('u', 'i', '8', ' ')
#define SMC_T_UI16 SMC_TYPE('u', 'i', '1', '6')
#define SMC_T_UI32 SMC_TYPE('u', 'i', '3', '2')
#define SMC_T_SI8 SMC_TYPE('s', 'i', '8', ' ')
#define SMC_T_SI16 SMC_TYPE('s', 'i', '1', '6')
#define SMC_T_SI32 SMC_TYPE('s', 'i', '3', '2')
#define SMC_T_FLAG SMC_TYPE('f', 'l', 'a', 'g')
#define SMC_T_SP78 SMC_TYPE('s', 'p', '7', '8')

enum { SMC_VAL_OK = 0, SMC_VAL_UNSUPPORTED = -1, SMC_VAL_BADSIZE = -2, SMC_VAL_NAN = -3, SMC_VAL_SAT = -4 };

/* IEEE-754 binary32 bits to milli-units, truncated toward zero. Exponent 0xff (NaN, Inf) ->
 * SMC_VAL_NAN with *milli = 0. Out of s32 range -> INT32_MAX or INT32_MIN and SMC_VAL_SAT.
 * NULL milli -> SMC_VAL_BADSIZE. */
int smc_flt_bits_to_milli(u32 bits, s32 *milli);
/* Decode `size` bytes of a value of `type` into milli-units. `swap` reverses the 4 bytes of a
 * 'flt ' first and applies to nothing else. Order of checks: NULL bytes or milli -> BADSIZE; type
 * not in the table -> UNSUPPORTED; size differs from the table -> BADSIZE. On every
 * error other than SAT, *milli is 0. */
int smc_val_decode_milli(u32 type, const u8 *bytes, u8 size, bool swap, s32 *milli);
/* lo_mc <= mc <= hi_mc (inclusive); an inverted window accepts nothing. */
bool smc_temp_plausible(s32 mc, s32 lo_mc, s32 hi_mc);

#endif
