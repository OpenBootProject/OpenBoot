// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_texdesc.h - the 32-byte texture descriptors of the AGX G17X (GG2SPEC C.2): TexStateRead (sampling, image read) and TexStateWrite (PBE / UAV store) for every texture type.
 * Portable C, pure functions, no allocation.  Field positions: tools/agxgen/agx3_desc.xml (TexStateRead / TexStateWrite); the oracle of the host test `texdesc` is the 44 captured states of
 * tools/agx3asm/texfmt.py (gpudb #1327) plus the cases listed in the test.  Nothing calls this module yet (GG2C3 wires it in behind a support bit).
 *
 * Answers of the Apple static analysis (TextureGen4::tpuState, GG2C1.md): the first level is its own field and the hardware applies it to the sizes; levels_m1 holds the LAST level;
 * the array layer is folded into the base address (layer offset in `base`); the type of a cube ARRAY is 0x27, not 0x26. */
#ifndef AGXUMD_TEXDESC_H
#define AGXUMD_TEXDESC_H

#include <stdint.h>
#include "agxumd_fmt.h"
#include "agxumd_fmt_hw.h"
#include "agxumd_layout.h"
#include "agxumd_rtview.h"

/* the `type` field (bits 0..5 of word 0) */
#define AGX_TEX_1D 0x20u
#define AGX_TEX_1D_ARRAY 0x21u    /* Apple's choice for a 1-D array (static analysis); UNPROVEN on hardware: probe P-C2 */
#define AGX_TEX_2D 0x22u
#define AGX_TEX_2D_ARRAY 0x23u
#define AGX_TEX_2D_MS 0x24u
#define AGX_TEX_3D 0x25u
#define AGX_TEX_CUBE 0x26u
#define AGX_TEX_CUBE_ARRAY 0x27u  /* static analysis: internal cube + array flag; the spec's default "0x26 with depth 6n - 1" is replaced.  The depth_m1 of it (6n - 1) is UNPROVEN: probe P-C1e */
#define AGX_TEX_2D_MS_ARRAY 0x28u

typedef struct agx_texview {
    const agx_fmt *fmt;       /* the VIEW's format (a typed view of a typeless resource passes its own: C.4); its hardware row comes from agx_fmt_hw_get */
    uint32_t dim;             /* AGX_D11_DIM_TEX1D / TEX2D / TEX3D / CUBE of the VIEW */
    int array;                /* the view is an array view (Texture1DArray, Texture2DArray, TextureCubeArray, MS array); a cube / cube array view counts layers in FACES */
    uint32_t samples;         /* 1, or the sample count of a multisampled 2-D view (only 2 / 4 / 8 are meaningful: sample_code = (samples >> 2) & 3) */
    uint32_t res_w, res_h;    /* size of level 0 of the RESOURCE in texels (the hardware applies first_level itself) */
    uint32_t res_d;           /* 3-D: depth of level 0 of the resource; ignored otherwise */
    uint32_t first_level, levels;
    uint32_t first_layer, layers;   /* array / cube views: first slice (face for cubes) and slice count (6 per cube); ignored for 1-D / 2-D / 3-D views that are not arrays */
    uint8_t swz[4];           /* AGX_SWZ_* per output channel; used when swz_set != 0, else the format's own swizzle */
    int swz_set;
    int srgb;                 /* the sRGB bit; < 0: take it from the format row */
    int array_pages;          /* G7IMPLA2 (g7_dsrv_arrmip, g4_dsrv_arr C): w3 bit 30 (unk_00c_b30, the page_layers of a whole-array state): the slices of the array lie at a page multiple; 0 = the old rule */
    int res_multi;            /* G7IMPLA2 (DEPTHSRV, g7_dsrv_arrmip / _views C): the RESOURCE has more than one level; the multi_level bit (w1 bit 28) is set on every view of it, also a one-level view at level 0; 0 = the old rule */
} agx_texview;

/* TexStateRead.  `base_va` = the resource (16-byte aligned), `tag_va` = the tag plane of a compressed resource, 0 for uncompressed (everything GG2C3 makes).  0 = ok; -1 for a NULL / typeless format,
 * a first_level + levels beyond 16 or the layout, layers beyond the layout, a size beyond 32768 (width / height) or 16384 (layers), or an address that is not 16-byte aligned or above 2^48. */
/* G7IMPLB2 T1 (AGX_GG_PSUAVF, g7_frag_texbuf C): the read state of a typed buffer SRV (texture_buffer) in a pixel shader: state type 0x02 (not 0x22), height 1, the width - 1 split over w0 bits 28..31 and w1
 * bits 0..1 (up to 64 texels here; wider buffers use the same w1 field as a 2-D width, I), base = the buffer's VA, w3 bits 14..17 = 0xf (a constant of the type: the capture's `0003c010`), uncompressed, no tag.
 * Words of the capture: RGBA8 64 texels at 0x100001cd00 = `f6880a02 00000003 00001cd0 0003c010`; R32Uint at 0x100001ce00 = `f9684842 00000003 00001ce0 0003c010`.  -1: a format without hardware row, a
 * misaligned base (16 bytes), 0 or more than 2^16 texels. */
int agx_texdesc_buffer_read(uint32_t dxgi, uint64_t base_va, uint32_t texels, uint8_t out[32]);
int agx_texdesc_read(const agx_layout *L, uint64_t base_va, uint64_t tag_va, const agx_texview *v, uint8_t out[32]);

/* TexStateWrite (UAV / PBE store) of one subresource range: `level` and `layer` select where the store lands.  Level 0 of a view with `levels` > 1 keeps the whole-chain fields (the capture c2_tmip_write);
 * a store to level > 0 addresses the level through the base (base + level offset) with the sizes of that level and no level fields.  UNPROVEN on hardware for level > 0 (probe P-C2).
 * The write swizzle has 2-bit fields: a ZERO / ONE channel of the read swizzle becomes its own index when the format has 3 or more components, else R (the captured rows). */
int agx_texdesc_write(const agx_layout *L, uint64_t base_va, const agx_texview *v, uint32_t level, uint32_t layer, uint8_t out[32]);

/* the same with a tag plane (a compressed resource: the 14 captured c2_twr_* states); tag_va 0 = agx_texdesc_write */
int agx_texdesc_write_tag(const agx_layout *L, uint64_t base_va, uint64_t tag_va, const agx_texview *v, uint32_t level, uint32_t layer, uint8_t out[32]);

#endif /* AGXUMD_TEXDESC_H */
