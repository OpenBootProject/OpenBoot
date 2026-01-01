// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Float helpers shared by the C references and the NIR evaluator in nir/.
 * Model (design D2, #1446, #34): denormal INPUTS of add, mul and fma are flushed to a zero
 * of the same sign. Outputs are not flushed (hardware behaviour unknown: question E10).
 * min and max keep denormals. */
#ifndef AGX3C_REF_FLOAT_H
#define AGX3C_REF_FLOAT_H
#include <math.h>
#include <stdint.h>
#include <string.h>

static inline uint32_t agx3c_f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float agx3c_u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

static inline uint32_t agx3c_flush32(uint32_t u)
{
   return (u & 0x7f800000u) == 0 ? (u & 0x80000000u) : u;
}

static inline float ref_flush(float f) { return agx3c_u2f(agx3c_flush32(agx3c_f2u(f))); }
static inline float ref_fadd(float a, float b) { return ref_flush(a) + ref_flush(b); }
static inline float ref_fmul(float a, float b) { return ref_flush(a) * ref_flush(b); }
static inline float ref_ffma(float a, float b, float c)
{
   return fmaf(ref_flush(a), ref_flush(b), ref_flush(c));
}
/* NIR f2i32_sat / f2u32_sat semantics: NaN -> 0, clamp to the range. */
static inline int32_t ref_f2i32_sat(float f)
{
   if (isnan(f)) return 0;
   if (f <= -2147483648.0f) return INT32_MIN;
   if (f >= 2147483648.0f) return INT32_MAX;
   return (int32_t)f;
}
#endif
