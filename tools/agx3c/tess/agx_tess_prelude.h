// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2023 Alyssa Rosenzweig
// SPDX-FileCopyrightText: 2023 Valve Corporation
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agx3c GG6T: what agx_tess.h needs from Mesa's libcl / poly headers, for OpenCL C (mesa_clc --32bit,
 * tools/agx3c/tess/build.sh) and for plain C (the host reference of the tests).  Written for agx3c;
 * the enums and the point record follow Mesa src/poly/tessellator.h (MIT licence; holders above).
 */
#pragma once

#ifdef __OPENCL_VERSION__
typedef uint uint32_t;
typedef int int32_t;
#define NULL ((void *)0)
#else
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef unsigned int uint;
typedef unsigned char uchar;
#define global
#define private
#define constant const
static inline int agx_imax(int a, int b) { return a > b ? a : b; }
static inline int agx_imin(int a, int b) { return a < b ? a : b; }
static inline uint agx_umax(uint a, uint b) { return a > b ? a : b; }
static inline uint agx_umin(uint a, uint b) { return a < b ? a : b; }
#define max(a, b) _Generic((a) + (b), float: fmaxf, int: agx_imax, default: agx_umax)((a), (b))
#define min(a, b) _Generic((a) + (b), float: fminf, int: agx_imin, default: agx_umin)((a), (b))
#define clamp(x, lo, hi) fminf(fmaxf((x), (lo)), (hi))
#define ceil(x) ceilf(x)
#define round(x) roundf(x)
#define mad(a, b, c) ((a) * (b) + (c))
#define clz(x) ((x) ? __builtin_clz(x) : 32)
#endif

/* Mesa poly_tess_partitioning / poly_tess_mode (D3D11 pow2 partitioning runs as integer: the reference's
 * hardware tessellator has no pow2 path; the UMD maps D3D11_TESSELLATOR_PARTITIONING_* to these) */
enum poly_tess_partitioning {
   POLY_TESS_PARTITIONING_FRACTIONAL_ODD,
   POLY_TESS_PARTITIONING_FRACTIONAL_EVEN,
   POLY_TESS_PARTITIONING_INTEGER,
};

enum poly_tess_mode {
   POLY_TESS_MODE_COUNT,
   POLY_TESS_MODE_WITH_COUNTS,
};

/* one domain point: u / v in 16.16 fixed point (the reference's FXP), the patch it belongs to */
struct agx_tess_point {
   uint32_t u, v, patch, pad;
};

/* the parameter block at heap byte 0 (32-bit words; offsets are heap byte offsets) = AGX3C_TS_P_* of agx3c.h */
struct agx_tess_params {
   uint32_t count;          /* patches of the launch */
   uint32_t base;           /* first patch of the launch */
   uint32_t factors;        /* tess factors of patch 0: outer[4] then inner[2] (D3D11 SV_TessFactor / SV_InsideTessFactor order) */
   uint32_t factor_stride;  /* bytes between two patches' factors */
   uint32_t counts;         /* 4 words per patch: indices, points, 0, 0 (inclusive prefix sums after prefix_sum) */
   uint32_t points;         /* struct agx_tess_point per point (EMIT) */
   uint32_t index_buffer;   /* u32 indices (EMIT) */
   uint32_t partitioning;   /* enum poly_tess_partitioning */
   uint32_t points_mode;    /* D3D11 output topology point */
   uint32_t ccw;            /* D3D11 output topology triangle_ccw */
};

#define AGX_AT(p, type, off) ((global type *)((global uchar *)(p) + (off)))
