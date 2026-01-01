// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2019 Collabora Ltd.
// SPDX-FileCopyrightText: 2021, 2022 Alyssa Rosenzweig
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_layout.h - texture layout of any shape (GLOBALGEN.md 3.1 / 5.1 item 2).  Portable C, no Windows header.
 * GPU / TWIDDLED: a port of Mesa's ail (src/asahi/layout/layout.c, MIT, see NOTICE), proven against the captures (gpudb #1200 / #1201 / #2259), without the compression metadata (phase 2).
 * LINEAR: the memory-only form of phase 1: every level has rows of ALIGN_UP(row bytes, 64) and starts at a 256-byte aligned offset behind the previous one
 * (the rule of agx_gen1_mip_pitch / agx_gen1_mip_offset, so the chain the in-place twiddled path reads stays valid); 3-D levels hold max(depth >> l, 1) slices; layers are ALIGN_UP(chain, 256) apart. */
#ifndef AGXUMD_LAYOUT_H
#define AGXUMD_LAYOUT_H

#include <stdint.h>
#include "agxumd_fmt.h"

/* D3D10DDIRESOURCE_TYPE values (the resource dimension of CreateResource) */
#define AGX_D11_DIM_BUFFER 1u
#define AGX_D11_DIM_TEX1D 2u
#define AGX_D11_DIM_TEX2D 3u
#define AGX_D11_DIM_TEX3D 4u
#define AGX_D11_DIM_CUBE 5u

#define AGX_TILING_LINEAR 0u
#define AGX_TILING_TWIDDLED 1u
#define AGX_TILING_GPU 2u

#define AGX_LAYOUT_MAX_LEVELS 16u
#define AGX_LAYOUT_MAX_LAYERS 2048u
#define AGX_LAYOUT_MAX_DIM 16384u

typedef struct agx_layout_in {
    uint32_t dim;             /* AGX_D11_DIM_*: TEX1D forces h = 1; TEX3D: `depth` is the depth in slices (LINEAR minifies it per level; GPU treats it as layers, ail) */
    uint32_t w, h;
    uint32_t depth;           /* 3-D depth, or the array size (6 * n for cubes), >= 1 */
    uint32_t mips;            /* levels given by the application, >= 1 (not recomputed: ail's "allocate every level" is a Metal rule) */
    uint32_t samples;         /* 1 for everything but MSAA; the element size is multiplied by it */
    const agx_fmt *fmt;
    uint32_t tiling;          /* AGX_TILING_* */
    int writeable, renderable;
    int chain_all;            /* TEX3DMIP: a 3-D GPU-tiled texture of 1 < mips < the full chain takes the layer (z) stride of the FULL chain (the sampler's rule, M5 tag probe tex3dmip); 0 = the stride of its own levels */
} agx_layout_in;

typedef struct agx_layout {
    uint64_t level_off[AGX_LAYOUT_MAX_LEVELS + 1];   /* byte offset of level l inside one layer; [levels] = the end of the chain */
    uint32_t row_bytes[AGX_LAYOUT_MAX_LEVELS];       /* bytes of one row (LINEAR: padded to 64; tiled: the stride in elements * element bytes, informative) */
    uint32_t rows[AGX_LAYOUT_MAX_LEVELS];            /* rows (block rows) of the level */
    uint32_t slices[AGX_LAYOUT_MAX_LEVELS];          /* LINEAR 3-D: slices of the level; 1 otherwise */
    uint32_t tile_w[AGX_LAYOUT_MAX_LEVELS], tile_h[AGX_LAYOUT_MAX_LEVELS];   /* tile size in elements (0 for LINEAR) */
    uint64_t layer_stride, size;
    uint32_t levels, layers;
    uint32_t tiling;
    uint32_t linear_slices;   /* 1: LINEAR 3-D (z addresses a slice of the level); 0: z addresses a layer */
    uint32_t elem_B;          /* bytes of one element (a BC block, or texel bytes * samples); the unit of the tilers */
    uint32_t bw, bh;          /* block size in texels (1 x 1 except BC / 4:2:2) */
} agx_layout;

/* 0 = ok; -1 for a shape outside 1..16384 texels per side / 16 levels / 2048 layers, or a NULL format */
int agx_layout_make(const agx_layout_in *in, agx_layout *out);

/* byte offset of (level, layer / 3-D slice z) from the start of the allocation */
uint64_t agx_layout_sub_off(const agx_layout *L, uint32_t level, uint32_t layer, uint32_t z);

/* the maximum tile (in elements) one 16 KiB page holds for an element of `blocksize_B` bytes (ail_get_max_tile_size); 0 x 0 for a size ail does not know */
void agx_layout_max_tile(uint32_t blocksize_B, uint32_t *w, uint32_t *h);

/* CPU tiler (port of Mesa's ail_tile / ail_detile, src/asahi/layout/tiling.cc, MIT, see NOTICE).  Rectangle (x, y, w, h) in texels of `level` (block formats: x, y floor / x + w, y + h ceil to
 * blocks); `layer_or_z` is the array layer (cube face), or the slice of a LINEAR 3-D level.  The linear side is row-major, `pitch` bytes per row of elements (blocks), starting at the
 * rectangle's first element; the tiled side is the whole allocation (`*_base`, offsets from agx_layout_sub_off).  Morton order inside a tile_w x tile_h tile, tiles row-major with
 * the level's stride (row_bytes / elem_B); a LINEAR layout is copied row by row.  The caller keeps the rectangle inside the level.  The element is copied whole (BC: the block bytes). */
void agx_tile_store(const agx_layout *L, uint32_t level, uint32_t layer_or_z, const void *src, uint32_t src_pitch, uint32_t x, uint32_t y, uint32_t w, uint32_t h, void *dst_base);
void agx_tile_load(const agx_layout *L, uint32_t level, uint32_t layer_or_z, void *dst, uint32_t dst_pitch, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *src_base);

/* CPUBURN.md: writes n / eb whole copies of the eb-byte element `pat` from p (the bytes after the last whole element stay as they are; eb 0 writes nothing). The same bytes as a memcpy per element,
 * done by doubling copies */
void agx_fill_pattern(uint8_t *p, uint64_t n, const uint8_t *pat, uint32_t eb);

#endif /* AGXUMD_LAYOUT_H */
