// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_rtview.h - render-target views of one subresource (GG3SPEC R.1, AGX_GG_RTVIEW): the geometry of a compressed render-target allocation of any shape and the fields of the PBE write state / read
 * state that name a mip level, an array slice, a cube face or a 3-D slice.  Portable C, no Windows header; the functions are in agxumd_texdesc.c.
 * The rules are read off the five r3_rt_* captures (GG3SPEC 1.3, C, one capture each): UNPROVEN on hardware (probe P-R1).  Zero-initialised = not a view = package 182. */
#ifndef AGXUMD_RTVIEW_H
#define AGXUMD_RTVIEW_H

#include <stdint.h>

struct agx_fmt;

typedef struct agx_rtview {
    uint32_t on;                 /* 0: no view, the target is the whole of a 2-D level-0 allocation (package 182) */
    uint32_t type3d;             /* the write state is Tex3D (a 3-D slice) */
    uint32_t arrayed;            /* the resource is an array / cube / 3-D texture: the write state gets slice_view (unk_00c_b26) = 4 */
    uint32_t level, levels;      /* viewed level; levels of the application's chain (levels_m1 = levels - 1) */
    uint32_t slice;              /* array layer / cube face / 3-D slice */
    uint32_t w0, h0;             /* extent of level 0 (the write state's width / height) */
    uint32_t w, h;               /* extent of the viewed level = the pass extent */
    uint32_t depth_lv;           /* 3-D: depth of the viewed level (depth_m1 = depth_lv - slice - 1) */
    uint32_t level_bytes;        /* data bytes of the viewed level in one slice (trailer entry size_128b = level_bytes / 128) */
    uint64_t base_off;           /* bytes from the allocation base to the base address of the state: slice x slice stride (a mip view keeps level 0) */
    uint64_t level_off;          /* bytes of the viewed level inside the slice (the trailer entry's address = base + base_off + level_off) */
    uint64_t tag_off;            /* the tag address of the state: the tag plane of the allocation + slice x slice tag bytes */
    uint64_t data_total;         /* all data planes (layers x slice stride); the tag plane follows */
    uint64_t alloc_bytes;        /* data + tag, rounded up to 16 KiB */
    uint32_t packed;             /* G4B (AGX_GG_RTVIEW): Apple's packing (G4DEC 5): layer stride = the slice's chain (0x800-rounded chain under 16 KiB), page-rounded from 16 KiB; the level-0 view of a chain is multi_level */
    uint32_t page_layers;        /* packed: the layer stride is page-rounded (a slice of 16 KiB or more): write w3 bit 28 (slice_view 4), whole-array read w3 bit 30 */
    uint32_t layers;             /* array layers (cube: 6 x cubes) or 3-D depth of the allocation */
    uint64_t level_tag_off;      /* LAYOUT3D: bytes of the earlier levels' tags in the slice's tag row (I189 D9 / hardware fact: a level's tags follow the previous levels'); tag of (level, slice) = tag_off + this */
    uint32_t nocomp;             /* TYPELESS2: the target is stored plain whatever its size (agx_gen1_rt_compressed_nc); 0 = the old rule */
    uint32_t layered_n;          /* LAYERED4 scratch probe (AGX_GG_LAYERPROBE): the view names n > 1 slices from slice 0 of the whole array: the write state is Tex2DArray with depth_m1 = n - 1 */
    uint32_t level_comp;         /* LAYOUT3D: the viewed level has tags (the allocation is compressed and the level is inside the #1380 tag loop); 0 = its texels are plain twiddled */
} agx_rtview;

/* the fields the view puts into a TexStateWrite (agx3_desc.xml) */
typedef struct agx_rtview_wstate {
    uint32_t tex3d, multi_level, level /* zero_014_b12, bits 172..175 */, levels_m1, slice_view /* unk_00c_b26 */, depth_m1, width_m1, height_m1;
    uint64_t base_off, tag_off;
} agx_rtview_wstate;

/* The allocation geometry of a compressed render target of `dim` (AGX_D11_DIM_TEX2D / TEX3D / CUBE), w x h at level 0, `layers` = array size (cube: 6 x cubes) or 3-D depth, `mips` levels of the
 * application; a chain (mips > 1) is allocated whole to 1 x 1 (agx_layout GPU mode, the rule of the captured 0x5680-byte chain: gen1 fbc.Layout).  `fmt` gives the bytes per texel.
 * level / slice select the subresource (a 3-D slice index is in level-0 slices).  0 = ok, -1 for a shape outside the layout, a level or slice out of range, or a 1-D / MS shape. */
int agx_rtview_make(uint32_t dim, uint32_t w, uint32_t h, uint32_t layers, uint32_t mips, const struct agx_fmt *fmt, uint32_t level, uint32_t slice, agx_rtview *out);

/* the write-state fields of a view (GG3SPEC 1.3): mip level = level-0 base + the level in bits 172..175 + multi_level + levels_m1; slice / face = base + slice stride, slice_view 4; 3-D slice = Tex3D,
 * depth_m1 = (depth - slice) - 1; width_m1 / height_m1 = level 0 */
void agx_rtview_wfields(const agx_rtview *v, agx_rtview_wstate *out);

/* ---- GG3B / GG3SPEC Z.2 (AGX_GG_ZSHAPE): a depth-stencil view of one mip level / array slice ----
 * The depth plane of a texture with levels / layers is one compressed GPU allocation in the colour rule of R.1 (agx_rtview_make over a 4-byte target for D32 / the depth plane of D32S8, a 2-byte one for D16):
 * the data of every layer (each the level chain), then the tag plane; the stencil plane of D32S8 behind it (a 1-byte target, same rule).  The ZLS has no level field we know: a DSV names its plane by
 * the plane VAs of the user block (#1691), so the view gives the byte offsets of the (level, slice) plane and of its tags from the allocation base, and the pass takes the level's extent.  A level 0 slice
 * is a standalone plane at the slice stride (GG3SPEC 1.3); a level > 0 plane is taken to lie like a standalone target of its size (INFERRED: probe P-Z2), its tags at the previous levels' data / 128. */
typedef struct agx_zview {
    uint32_t on;                 /* 0: no view, the whole single-level plane (package 183) */
    uint32_t cls;                /* agx_gen1_zs_class: 1 depth32, 2 depth32 + stencil8, 3 depth16 */
    uint32_t level, slice, levels, layers;
    uint32_t w, h;               /* the level's extent = the pass extent */
    uint64_t depth_off;          /* data of the (level, slice) plane, from the allocation base */
    uint64_t depth_tag_off;      /* its tags */
    uint64_t stencil_off;        /* class 2: the stencil data of the (level, slice), its tags */
    uint64_t stencil_tag_off;
    uint64_t depth_alloc;        /* the depth part of the allocation (data + tags rounded to 16 KiB); the stencil allocation follows */
    uint64_t alloc_bytes;        /* all of it */
} agx_zview;

/* the view of (level, slice) of a depth texture w x h at level 0 with `layers` slices and `mips` levels of the zs class `cls` (1..3); 0 = ok, -1 outside the layout (a chain beyond the layout's limits, a level / slice out of range) */
int agx_zview_make(uint32_t cls, uint32_t w, uint32_t h, uint32_t layers, uint32_t mips, uint32_t level, uint32_t slice, agx_zview *out);

#endif /* AGXUMD_RTVIEW_H */
