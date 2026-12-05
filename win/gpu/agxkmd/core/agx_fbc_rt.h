// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Uncompressed render-target experiment (fb-compress-report.md section 6, hypothesis H): the descriptors that name a render target carry three compression marks,
 * texture state (0x..6880a22 form) u64 w0 bit 61 and the PBE store state (0x..e40a22 form) u64 w0 bit 61, in both u64 w1 bit 63, and u64 w2 = tag plane VA >> 4. The 1x1
 * target of the capture (compression impossible) shows all three clear. These helpers set a replayed pass up that way, and pre-fill the target storage + tag plane in a
 * valid state (all solid, all raw, or plain Morton). Pure code on the staged memory; the monitor hooks are agx_rnd_replay (knob FBC_UNCOMP) and `agxfw render 18`. */
#ifndef AGX_FBC_RT_H
#define AGX_FBC_RT_H

#include <stddef.h>
#include <stdint.h>
#include "agx.h"

/* FBC_UNCOMP knob bits */
#define AGX_FBC_UNC_DESC 1u   /* clear the marks of every descriptor that names the target and zero its tag-plane word */
#define AGX_FBC_UNC_KEEPTAG 2u /* with DESC: leave the tag-plane word as it is (marks only: a bisect if a zero tag address faults) */
#define AGX_FBC_UNC_PLAIN 4u  /* pre-fill the target with plain Morton pixels of the clear colour (CLR_RGBA) and a zero tag plane */

#define AGX_FBC_RT_MAXLIST 8u
struct agx_fbc_rt_stat {
    uint32_t seen;      /* descriptors found that name the target with both marks set */
    uint32_t patched;   /* of them changed */
    uint32_t n_tex;     /* texture-state form (w0 & 0x0fffffff == 0x6880a22) */
    uint32_t n_store;   /* the others (the PBE store form) */
    uint32_t off[AGX_FBC_RT_MAXLIST]; /* byte offsets in the scanned segment of the first ones (w0 at that offset) */
};

/* Scan seg (seg_bytes, 8-byte aligned records) for u64 triples {w0, w1, w2} with w1 bit 63 set, w0 bit 61 set and w1 bits 39:0 << 4 inside [rt_va, rt_va + rt_len).
 * flags: AGX_FBC_UNC_DESC patches (clear w0 bit 61, w1 bit 63, w2 := 0 unless KEEPTAG), anything else only counts. AGX_EINVAL on a NULL / unaligned size. */
agx_status agx_fbc_rt_desc_scan(uint8_t *seg, uint32_t seg_bytes, uint64_t rt_va, uint32_t rt_len, uint32_t flags, struct agx_fbc_rt_stat *st);

enum { AGX_FBC_FILL_SOLID = 1, AGX_FBC_FILL_RAW = 2, AGX_FBC_FILL_PLAIN = 3 };
/* Fill the render-target segment rt (rt_bytes: storage, tag plane, tail) of a w x h RGBA8-family target (bpp bytes per pixel, fmt = agx_fbc_fmt) with the colour px.
 * SOLID: solid records of px + tag plane of the solid tag; RAW: raw records of px + raw tags (the driver's pre-fill, what replaceRegion leaves); PLAIN: Morton pixels,
 * tag plane zero. The tail behind the tag plane is not touched. AGX_EINVAL when storage + tag plane do not fit rt_bytes. *tag_off gets the tag plane offset. */
agx_status agx_fbc_rt_fill(uint8_t *rt, uint32_t rt_bytes, uint32_t w, uint32_t h, unsigned fmt, const uint8_t *px, unsigned mode, uint32_t *tag_off);

/* Replay staging hook (agx_rnd_replay, knob FBC_UNCOMP): scan every staged segment except the render-target one (stage + off[i], size[i] bytes) for descriptors that name the
 * target [rt_gpu, rt_gpu + rt_bytes) and apply flags (AGX_FBC_UNC_*); with AGX_FBC_UNC_PLAIN also fill the target (w x h RGBA8, colour rgba = R | G << 8 | B << 16 | A << 24)
 * with plain Morton pixels and zero its tag plane. tot gets the sums over the segments. */
agx_status agx_fbc_rt_replay_prep(uint8_t *stage, const uint32_t *off, const uint32_t *size, unsigned nseg, uint32_t rt_off, uint32_t rt_bytes, uint64_t rt_gpu, uint32_t w, uint32_t h,
                                  uint32_t flags, uint32_t rgba, struct agx_fbc_rt_stat *tot);

#endif
