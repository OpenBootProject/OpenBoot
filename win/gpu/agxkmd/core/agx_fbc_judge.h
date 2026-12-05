/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The pixel verdict of ONE render target, shared by the EL2 monitor (`agxfw render 12` of a pixels-only set, openboot/src/agx_fbc_cmd.c) and the kernel drivers (the guest
 * bridge, the project notes slice S1): decode the replayed (compressed) target with the framebuffer-compression decoder (agx_fbc.h), convert it to the RGBA8 view and
 * compare it with the reference under the confidence mask (agx_fbc_view.h agx_fbv_compare_mask / _w32). File reads are the caller's: the reference image, the mask and the
 * work buffers come in as memory. The lines are the ones the monitor printed before the move, byte for byte, behind a caller prefix ("" for the monitor, "agxsys: " for
 * the WDM host), so one parser reads both:
 *   <pfx>agxfw render tri: <set> pixels <w>x<h>: target <i> <name> fmt <mtl>: exact N (N differ), edge N (N differ, not required), approx N (N beyond 2 codes), undefined N skipped[ (no .mask file: every pixel exact)]; <every required pixel equal|a required pixel differs>: <PASS|FAIL>
 *   <pfx>agxfw render tri: <set> pixels: first differing required pixel (x,y) got 0x........ expected 0x........          (FAIL only)
 * and for a depth32float target the same with "fmt <mtl> (depth plane)", "beyond 84 ulps", ".depth.mask". Refusals are one "<set> pixels: FAIL: ..." line each.
 * Pure code over agx_os's log hook; no allocation. */
#ifndef AGX_FBC_JUDGE_H
#define AGX_FBC_JUDGE_H

#include <stddef.h>
#include <stdint.h>
#include "agx.h"
#include "agx_os.h"
#include "agx_fbc_view.h"

#define AGX_FBJ_MAXDIM 512u                           /* each side (size ladder: 256x256, 512x64) */
#define AGX_FBJ_MAXPIX 65536u                         /* w * h */
#define AGX_FBJ_OUT_MAX 0x40000u                      /* decoded texels: w * h * bpp <= 256 KiB (256x256 at 4 B/px) */
#define AGX_FBJ_RGBA_MAX (AGX_FBJ_MAXPIX * 4u)        /* the RGBA8 view */

/* the target being judged: its index in the set's expectation, its name (AGXEXP02 descriptor), the MTLPixelFormat code and the size */
struct agx_fbj_tgt {
    unsigned idx;
    const char *name;
    uint32_t fmt, w, h;
};

/* caller memory: out (>= AGX_FBJ_OUT_MAX bytes: decoded texels; for a depth plane the decoded words) and rgba (>= AGX_FBJ_RGBA_MAX bytes: the colour target's RGBA8 view) */
struct agx_fbj_work {
    uint8_t *out;
    size_t out_len;
    uint8_t *rgba;
    size_t rgba_len;
};

/* 1 when w x h is inside the decoder's limits; else one "pixels: FAIL: target ... is beyond the picture decoder" line and 0. Called before any file is read. */
int agx_fbj_size_ok(agx_os *os, const char *pfx, const char *set, const struct agx_fbj_tgt *t);

/* The colour verdict: decode rt (rt_bytes, compressed, the target's own format; unknown format codes decode as RGBA8), RGBA8 view, compare with ex under mask (NULL: every
 * pixel exact, said in the line). Returns 1 PASS, 0 FAIL (layout / decode refusals are FAIL lines). m (may be NULL) receives the counts. */
int agx_fbj_colour(agx_os *os, const char *pfx, const char *set, const struct agx_fbj_tgt *t, const uint8_t *rt, uint32_t rt_bytes, const struct agx_rgba *ex, const uint8_t *mask,
                   const struct agx_fbj_work *wk, struct agx_fbv_mres *m);

/* The depth verdict of a depth32float target: decode as AGX_FBC_DEPTH32F, compare with exp (w * h little-endian words, <set>.depth.bin) under mask (<set>.depth.mask, NULL:
 * every pixel exact). 1 PASS, 0 FAIL. */
int agx_fbj_depth(agx_os *os, const char *pfx, const char *set, const struct agx_fbj_tgt *t, const uint8_t *rt, uint32_t rt_bytes, const uint8_t *exp, const uint8_t *mask,
                  const struct agx_fbj_work *wk, struct agx_fbv_mres *m);

#endif
