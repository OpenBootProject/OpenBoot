// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_texdesc.c - see agxumd_texdesc.h. */
#include <string.h>
#include "agxumd_texdesc.h"
#include "agxumd_gg.h"

static uint32_t minify(uint32_t v, uint32_t l) { v = l >= 31 ? 0 : v >> l; return v ? v : 1u; }

/* the descriptor type of a view; 0 = invalid */
static uint32_t view_type(const agx_texview *v)
{
    switch (v->dim) {
    case AGX_D11_DIM_TEX1D:
        return v->array ? AGX_TEX_1D_ARRAY : AGX_TEX_1D;
    case AGX_D11_DIM_TEX2D:
        if (v->samples > 1)
            return v->array ? AGX_TEX_2D_MS_ARRAY : AGX_TEX_2D_MS;
        return v->array ? AGX_TEX_2D_ARRAY : AGX_TEX_2D;
    case AGX_D11_DIM_TEX3D:
        return AGX_TEX_3D;
    case AGX_D11_DIM_CUBE:
        return v->array ? AGX_TEX_CUBE_ARRAY : AGX_TEX_CUBE;
    default:
        return 0;
    }
}

static int has_slices(uint32_t type)
{
    return type == AGX_TEX_1D_ARRAY || type == AGX_TEX_2D_ARRAY || type == AGX_TEX_2D_MS_ARRAY || type == AGX_TEX_CUBE || type == AGX_TEX_CUBE_ARRAY;
}

static int check_view(const agx_layout *L, const agx_texview *v, uint32_t *type, const agx_fmt_hw **hw)
{
    if (!L || !v || !v->fmt)
        return -1;
    *hw = agx_fmt_hw_get(v->fmt->dxgi);
    *type = view_type(v);
    if (!*hw || !*type)
        return -1;
    if (v->res_w < 1 || v->res_w > 32768u || v->res_h < 1 || v->res_h > 32768u)
        return -1;
    if (v->levels < 1 || v->first_level + v->levels > AGX_LAYOUT_MAX_LEVELS || v->first_level + v->levels > L->levels)
        return -1;
    if (*type == AGX_TEX_3D && (v->res_d < 1 || v->res_d > 16384u))
        return -1;
    if (has_slices(*type)) {
        if (v->layers < 1 || v->layers > 16384u || v->first_layer + v->layers > L->layers)
            return -1;
    }
    return 0;
}

static void put32(uint8_t *o, unsigned i, uint32_t w)
{
    o[4 * i] = (uint8_t)w;
    o[4 * i + 1] = (uint8_t)(w >> 8);
    o[4 * i + 2] = (uint8_t)(w >> 16);
    o[4 * i + 3] = (uint8_t)(w >> 24);
}

/* words 0..5 shared by both forms; `rw` = swizzle bits already shifted (read 12 bits at 16, write 8 bits at 16), `wsh` = bit of the width fields */
static int build(uint32_t w[8], uint32_t type, const agx_fmt_hw *hw, uint32_t swz_bits, int write, uint32_t width, uint32_t height, uint64_t base, uint64_t tag, uint32_t depth_m1,
                 int multi, uint32_t first, uint32_t last, int srgb, uint32_t sample_code)
{
    uint32_t dsh = write ? 12u : 14u;

    if (base & 15u || base >> 48 || tag & 15u || tag >> 48)
        return -1;
    memset(w, 0, 8 * sizeof w[0]);
    w[0] = type | (uint32_t)(hw->texcode >> 8) << 6 | (uint32_t)(hw->texcode & 0xffu) << 8 | swz_bits << 16;
    if (write) {
        w[0] |= ((width - 1) & 0xffu) << 24;
        w[1] = ((width - 1) >> 8 & 0x7fu) | (height - 1) << 7;
    } else {
        w[0] |= ((width - 1) & 15u) << 28;
        w[1] = ((width - 1) >> 4) | (height - 1) << 11;
    }
    w[1] |= sample_code << 26;                                     /* bits 58..59 */
    if (multi)
        w[1] |= 1u << 28;
    if (tag)
        w[1] |= 1u << 29;
    w[2] = (uint32_t)(base >> 4);
    w[3] = (uint32_t)(base >> 36) & 0xfffu;
    w[3] |= depth_m1 << dsh;
    if (srgb)
        w[3] |= write ? 1u << 29 : 1u << 12;                      /* SAMPDEC probe E3: a sampled sRGB read state is w3 bit 12 (gpudb: sampled sRGB view f6880a22 0001f803 .., "sRGB = read w3 bit 12"; gen1 tex_state_at unk_00c_b12) */
    /* bit 127: set with a tag plane, and (Apple's tpuState tail) whenever the level fields of word 5 are used; only the compressed form is checked against captures */
    if (tag || multi)
        w[3] |= 1u << 31;
    w[4] = (uint32_t)(tag >> 4);
    w[5] = (uint32_t)(tag >> 36) & 0xfffu;
    if (!write)
        w[5] |= (first & 15u) << 12;                               /* unk_014_b12: the first level (static analysis) */
    w[5] |= (last & 0xffu) << 16;                                  /* levels_m1: the LAST level (static analysis: first + count - 1, 4 bits in Apple's code) */
    return 0;
}

static uint32_t read_swz(const agx_texview *v, const agx_fmt_hw *hw)
{
    const uint8_t *s = v->swz_set ? v->swz : hw->swz;
    uint32_t r = 0;

    for (unsigned i = 0; i < 4; i++)
        r |= (uint32_t)(s[i] & 7u) << (3 * i);
    return r;
}

static uint32_t write_swz(const agx_texview *v, const agx_fmt_hw *hw)
{
    const uint8_t *s = v->swz_set ? v->swz : hw->swz;
    uint32_t r = 0;

    for (unsigned i = 0; i < 4; i++) {
        uint32_t f = s[i] < 4 ? s[i] : (hw->ncomp >= 3 ? i : 0u);

        r |= f << (2 * i);
    }
    return r;
}

int agx_texdesc_read(const agx_layout *L, uint64_t base_va, uint64_t tag_va, const agx_texview *v, uint8_t out[32])
{
    uint32_t w[8], type, depth_m1 = 0, sample_code = 0;
    const agx_fmt_hw *hw;
    uint64_t base = base_va;
    int multi, srgb;

    if (check_view(L, v, &type, &hw))
        return -1;
    if (type == AGX_TEX_3D)
        depth_m1 = v->res_d - 1;
    else if (has_slices(type)) {
        depth_m1 = v->layers - 1;                                  /* cube: faces; cube array: 6n - 1 (UNPROVEN, P-C1e) */
        if (type == AGX_TEX_CUBE && v->layers >= 6u)
            depth_m1 = v->layers / 6u - 1u;                        /* ZVALCUBE (ZVAL-DECODE.md 6, C g8_dcube_cmp state word 3 depth_m1 0 for ONE cube): a non-array cube counts cubes - 1 */
        if (type == AGX_TEX_CUBE_ARRAY && v->layers >= 6u)
            depth_m1 = v->layers / 6u - 1u;                        /* SAMPLING2 (g9_cubearr_mip64 state f9688867 1001f803 00008000 c0004010: w3 depth_m1 1 for 2 cubes): a cube array counts cubes - 1 */
        base += (uint64_t)v->first_layer * L->layer_stride;        /* static analysis: the slice goes into the base address (GVA(slice, 0, ...)) */
    }
    if (type == AGX_TEX_2D_MS || type == AGX_TEX_2D_MS_ARRAY)
        sample_code = (v->samples >> 2) & 3u;
    multi = v->levels > 1 || v->first_level > 0 || v->res_multi;
    srgb = v->srgb >= 0 ? v->srgb : hw->srgb;
    if (build(w, type, hw, read_swz(v, hw), 0, v->res_w, v->res_h, base, tag_va, depth_m1, multi, v->first_level, v->first_level + v->levels - 1, srgb, sample_code))
        return -1;
    if (v->array_pages && has_slices(type))
        w[3] |= 1u << 30;
    for (unsigned i = 0; i < 8; i++)
        put32(out, i, w[i]);
    return 0;
}

int agx_texdesc_write(const agx_layout *L, uint64_t base_va, const agx_texview *v, uint32_t level, uint32_t layer, uint8_t out[32])
{
    return agx_texdesc_write_tag(L, base_va, 0, v, level, layer, out);
}

int agx_texdesc_write_tag(const agx_layout *L, uint64_t base_va, uint64_t tag_va, const agx_texview *v, uint32_t level, uint32_t layer, uint8_t out[32])
{
    uint32_t w[8], type, depth_m1 = 0, width, height, sample_code = 0, last = 0;
    const agx_fmt_hw *hw;
    uint64_t base = base_va;
    int multi = 0, srgb;

    if (check_view(L, v, &type, &hw))
        return -1;
    if (level < v->first_level || level >= v->first_level + v->levels)
        return -1;
    width = v->res_w;
    height = v->res_h;
    if (level == 0 && v->levels > 1) {                             /* the whole chain from level 0 (c2_tmip_write) */
        multi = 1;
        last = v->first_level + v->levels - 1;
    } else if (level > 0) {                                        /* one level of the chain: addressed through the base (UNPROVEN, P-C2) */
        base += L->level_off[level];
        width = minify(v->res_w, level);
        height = minify(v->res_h, level);
    }
    if (type == AGX_TEX_3D)
        depth_m1 = (level > 0 ? minify(v->res_d, level) : v->res_d) - 1;
    else if (has_slices(type)) {
        if (layer + v->layers > L->layers)                         /* `layer` = the first slice of the stored range; v->first_layer is a read-view field */
            return -1;
        depth_m1 = v->layers - 1;
        base += (uint64_t)layer * L->layer_stride;
    }
    if (type == AGX_TEX_2D_MS || type == AGX_TEX_2D_MS_ARRAY)
        sample_code = (v->samples >> 2) & 3u;
    srgb = v->srgb >= 0 ? v->srgb : hw->srgb;
    if (build(w, type, hw, write_swz(v, hw), 1, width, height, base, tag_va, depth_m1, multi, 0, last, srgb, sample_code))
        return -1;
    for (unsigned i = 0; i < 8; i++)
        put32(out, i, w[i]);
    return 0;
}

/* ------------------------------------------------------------------------------------------------ */
/* GG3SPEC R.1 (AGX_GG_RTVIEW): render-target views of one subresource (agxumd_rtview.h) */

#include "agxumd_rtview.h"
#include "agxumd_gg.h"

static uint32_t rtv_max(uint32_t a, uint32_t b) { return a > b ? a : b; }

static uint32_t rtv_pow2(uint32_t v) { uint32_t p = 1; while (p < v) p <<= 1; return p; }

/* RTVFIX (hardware fact, C; G3DEC 6: a chain's level tags follow the previous levels'): the tag bytes of one slice = for each level the allocation compresses (Mesa ail: the longer side of the
 * 16-aligned level 0, halved per level, still 16 or more), 8 bytes per metadata tile (16 x 16 px; 16 x 8 for 16 B/px) over the power-of-two tile grid, rounded up to 128.  The old rule (slice data / 128)
 * gives the same bytes for 4 B/px single-level slices (every capture) and differs for 1 / 2 / 8 / 16 B/px and for chains */
static uint64_t rtv_slice_tag_bytes(uint32_t w, uint32_t h, uint32_t n, uint32_t bpp)
{
    uint32_t ws = (w + 15u) & ~15u, hs = (h + 15u) & ~15u, l;
    const uint32_t th = bpp >= 16u ? 8u : 16u;
    uint64_t t = 0;

    for (l = 0; l < n && rtv_max(ws, hs) >= 16u; l++) {
        t += ((uint64_t)((rtv_pow2(ws) + 15u) / 16u) * ((rtv_pow2(hs) + th - 1u) / th) * 8u + 0x7fu) & ~(uint64_t)0x7fu;
        ws = (ws + 1u) / 2u;
        hs = (hs + 1u) / 2u;
    }
    return t;
}

/* I189 (RTVFIX D9): the tag bytes of the levels before `level` in one slice's tag row (G3DEC 6: a chain's level tags follow the previous levels'); 0 for level 0 */
static uint64_t rtv_level_tag_off(uint32_t w, uint32_t h, uint32_t level, uint32_t bpp)
{
    uint32_t ws = (w + 15u) & ~15u, hs = (h + 15u) & ~15u, l;
    const uint32_t th = bpp >= 16u ? 8u : 16u;
    uint64_t t = 0;

    for (l = 0; l < level && rtv_max(ws, hs) >= 16u; l++) {
        t += ((uint64_t)((rtv_pow2(ws) + 15u) / 16u) * ((rtv_pow2(hs) + th - 1u) / th) * 8u + 0x7fu) & ~(uint64_t)0x7fu;
        ws = (ws + 1u) / 2u;
        hs = (hs + 1u) / 2u;
    }
    return t;
}

static int rtview_make_rule(uint32_t dim, uint32_t w, uint32_t h, uint32_t layers, uint32_t mips, const agx_fmt *fmt, uint32_t level, uint32_t slice, int meta_rule, int tag_rule, agx_rtview *out);

/* the colour view (AGX_GG_RTVIEW): with the bit, the tag plane of a slice by the metadata-tile rule; the depth plane of GG3B (agx_zview_make, AGX_GG_ZSHAPE, in the default bits) keeps the old layer packing but, from I189, takes the same #1380 tag rule (D9) */
int agx_rtview_make(uint32_t dim, uint32_t w, uint32_t h, uint32_t layers, uint32_t mips, const agx_fmt *fmt, uint32_t level, uint32_t slice, agx_rtview *out)
{
    return rtview_make_rule(dim, w, h, layers, mips, fmt, level, slice, 1, 1, out);
}

static int rtview_make_rule(uint32_t dim, uint32_t w, uint32_t h, uint32_t layers, uint32_t mips, const agx_fmt *fmt, uint32_t level, uint32_t slice, int meta_rule, int tag_rule, agx_rtview *out)
{
    agx_layout_in in;
    agx_layout L;
    uint32_t n = 1, m, nslices, lw, lh;
    uint64_t slice_tag;

    memset(out, 0, sizeof *out);
    if (!fmt || w == 0 || h == 0 || layers == 0 || mips == 0 || mips > AGX_LAYOUT_MAX_LEVELS)
        return -1;
    if (dim != AGX_D11_DIM_TEX2D && dim != AGX_D11_DIM_TEX3D && dim != AGX_D11_DIM_CUBE)
        return -1;
    if (mips > 1)
        for (m = rtv_max(w, h); m > 1; m >>= 1)
            n++;                                          /* a chain: the allocation holds all levels to 1 x 1 whatever the application asked for (r3_rt_mip1: 0x5680 for 64 x 64 rgba8, levels_m1 3); one level: that level */
    if (mips > n || level >= mips)
        return -1;
    memset(&in, 0, sizeof in);
    in.dim = AGX_D11_DIM_TEX2D;                           /* GPU mode treats a 3-D depth as layers (agx_layout_in) */
    in.w = w;
    in.h = h;
    in.depth = layers;
    in.mips = n;
    in.samples = 1;
    in.fmt = fmt;
    in.tiling = AGX_TILING_GPU;
    in.renderable = 1;
    if (agx_layout_make(&in, &L) != 0)
        return -1;
    nslices = layers;
    if (slice >= (dim == AGX_D11_DIM_TEX3D ? rtv_max(layers >> level, 1u) : nslices))
        return -1;
    if (meta_rule == 2) {
        /* ZVALSTRIDE (g8_dcube_cmp: a 16x16 D32 cube without mips has face stride 0x800 = its 0x400 chain rounded up, tags at 6 x 0x800; g4_dsrv_arr 64x64 0x4000, g7_dsrv_arrmip 64x64 x 4 levels 0x8000 = page-rounded):
         * the depth plane's layer stride is the chain rounded up to 0x800 below 16 KiB (also one level) and to the page from 16 KiB.  The two-level 32x32 shape (0x1800) is INFERRED */
        const uint64_t chain = L.level_off[n];

        if (layers > 1)
            L.layer_stride = chain >= 0x4000u ? (chain + 0x3fffu) & ~(uint64_t)0x3fffu : (chain + 0x7ffu) & ~(uint64_t)0x7ffu;
    } else if (meta_rule) {
        /* G4B R3 (G4DEC 5b / 5c, C): Apple packs layers at the slice's chain: 32x32 rgba8 slices at 0x1000 (g5_rtv_slice_load, _3d_load), the 0x1680 chain of 32x32 at 0x1800 (g5_rtv_arrmip),
         * 64x64 rgba8 / rgba16f / rgba32f and 256x256 r8 slices (16 KiB and more) at the page-rounded size with w3 bit 28 / 30 (r3_rt_slice1, g5_rtv_f16 / f32 / r8_slice).  The 0x800 rounding of a
         * chain under 16 KiB is INFERRED: 0x200 / 0x400 / 0x800 all give the one captured chain array */
        const uint64_t chain = L.level_off[n];

        out->page_layers = layers > 1 && chain >= 0x4000u;
        L.layer_stride = out->page_layers ? (chain + 0x3fffu) & ~(uint64_t)0x3fffu : layers > 1 && n > 1 ? (chain + 0x7ffu) & ~(uint64_t)0x7ffu : chain;   /* one layer: the chain (g5_rtv_mip0_load tags at +0x1680) */
        out->packed = 1;
    }
    out->layers = layers;
    lw = rtv_max(w >> level, 1u);
    lh = rtv_max(h >> level, 1u);
    slice_tag = tag_rule ? rtv_slice_tag_bytes(w, h, n, fmt->bytes)
                          : (L.layer_stride / 128u + 0x7fu) & ~(uint64_t)0x7fu;   /* 0x4000 -> 0x80 (the captures); a chain's stride is rounded up to the 128-byte unit: UNPROVEN beyond the captured 64 x 64 */
    if (slice_tag == 0)
        slice_tag = 0x80u;                                /* a plain resource (level 0 under 16 px): its states name no tag plane (gen1 rt_plain); keep the old 128-byte slot */
    out->on = 1;
    out->type3d = dim == AGX_D11_DIM_TEX3D;
    out->arrayed = dim != AGX_D11_DIM_TEX2D || layers > 1;
    out->level = level;
    out->levels = mips;
    out->slice = slice;
    out->w0 = w;
    out->h0 = h;
    out->w = lw;
    out->h = lh;
    out->depth_lv = dim == AGX_D11_DIM_TEX3D ? rtv_max(layers >> level, 1u) : 1u;
    out->level_off = L.level_off[level];
    out->level_bytes = (uint32_t)(L.level_off[level + 1] - L.level_off[level]);
    out->base_off = (uint64_t)slice * L.layer_stride;
    out->data_total = (uint64_t)nslices * L.layer_stride;
    out->tag_off = out->data_total + (uint64_t)slice * slice_tag;
    out->alloc_bytes = (out->data_total + (uint64_t)nslices * slice_tag + 0x3fffu) & ~(uint64_t)0x3fffu;
    out->level_tag_off = rtv_level_tag_off(w, h, level, fmt->bytes);
    out->level_comp = rtv_slice_tag_bytes(w, h, level + 1u, fmt->bytes) > out->level_tag_off;   /* the tag loop reached this level */
    return 0;
}

/* the depth / stencil plane of one subresource (GG3SPEC Z.2): a colour view of the plane's byte target gives the data offsets, the tags follow the chain's tag plane; the level's tags sit behind the previous levels' (data / 128) */
static int zview_plane(uint32_t bytes_dxgi, uint32_t w, uint32_t h, uint32_t layers, uint32_t mips, uint32_t level, uint32_t slice, uint64_t *data_off, uint64_t *tag_off, uint64_t *alloc)
{
    agx_rtview v;
    agx_layout_in in;
    agx_layout L;
    uint32_t n = 1, m;

    if (rtview_make_rule(AGX_D11_DIM_TEX2D, w, h, layers, mips, agx_fmt_get(bytes_dxgi), level, slice, (agx_gg_bits() & AGX_GG_ZVALSTRIDE) ? 2 : 0, 1, &v) != 0)      /* I189 (RTVFIX D9): the layer packing is the old rule, the tag bytes follow hardware fact */
        return -1;
    if (mips > 1)
        for (m = rtv_max(w, h); m > 1; m >>= 1)
            n++;
    memset(&in, 0, sizeof in);
    in.dim = AGX_D11_DIM_TEX2D; in.w = w; in.h = h; in.depth = layers; in.mips = n; in.samples = 1; in.fmt = agx_fmt_get(bytes_dxgi); in.tiling = AGX_TILING_GPU; in.renderable = 1;
    if (agx_layout_make(&in, &L) != 0)
        return -1;
    *data_off = v.base_off + v.level_off;
    *tag_off = v.tag_off + rtv_level_tag_off(w, h, level, agx_fmt_get(bytes_dxgi)->bytes);
    *alloc = v.alloc_bytes;
    return 0;
}

int agx_zview_make(uint32_t cls, uint32_t w, uint32_t h, uint32_t layers, uint32_t mips, uint32_t level, uint32_t slice, agx_zview *out)
{
    uint64_t da = 0, dt = 0, dal = 0, sa = 0, st = 0, sal = 0;

    memset(out, 0, sizeof *out);
    if (cls < 1 || cls > 3 || w == 0 || h == 0 || layers == 0 || mips == 0 || level >= mips || slice >= layers)
        return -1;
    if (zview_plane(cls == 3 ? 54u : 41u, w, h, layers, mips, level, slice, &da, &dt, &dal) != 0)      /* R16_FLOAT / R32_FLOAT: the 2- / 4-byte target the depth plane is (DEPTHRB: D32 = R32F, D16 = 2-byte) */
        return -1;
    if (cls == 2 && zview_plane(61u, w, h, layers, mips, level, slice, &sa, &st, &sal) != 0)           /* R8_UNORM: py rt_layout('stencil8') */
        return -1;
    out->on = 1;
    out->cls = cls;
    out->level = level;
    out->slice = slice;
    out->levels = mips;
    out->layers = layers;
    out->w = rtv_max(w >> level, 1u);
    out->h = rtv_max(h >> level, 1u);
    out->depth_off = da;
    out->depth_tag_off = dt;
    out->depth_alloc = dal;
    out->alloc_bytes = dal;
    if (cls == 2) {
        out->stencil_off = dal + sa;
        out->stencil_tag_off = dal + st;
        out->alloc_bytes = dal + sal;
    }
    return 0;
}

void agx_rtview_wfields(const agx_rtview *v, agx_rtview_wstate *o)
{
    memset(o, 0, sizeof *o);
    o->tex3d = v->type3d;
    /* G4B R1 (g5_rtv_mip0_load, C): the level-0 view of a chain is multi_level with levels_m1 = levels - 1, as a level > 0 view; R3: slice_view only for page-rounded layers */
    o->multi_level = v->level > 0 || (v->packed && v->levels > 1);
    o->level = v->level;
    o->levels_m1 = o->multi_level ? v->levels - 1u : 0u;
    o->slice_view = v->arrayed && (!v->packed || v->page_layers) ? 4u : 0u;
    o->depth_m1 = v->type3d ? v->depth_lv - v->slice - 1u : 0u;
    o->width_m1 = v->w0 - 1u;
    o->height_m1 = v->h0 - 1u;
    o->base_off = v->base_off;
    o->tag_off = v->tag_off;
}

int agx_texdesc_buffer_read(uint32_t dxgi, uint64_t base_va, uint32_t texels, uint8_t out[32])
{
    const agx_fmt_hw *hw = agx_fmt_hw_get(dxgi);
    uint32_t w[8];

    if (!hw || !out || texels < 1u || texels > 65536u)
        return -1;
    if (build(w, 0x02u, hw, read_swz(&(agx_texview){ 0 }, hw), 0, texels, 1u, base_va, 0, (texels - 1u) >> 2, 0, 0, 0, 0, 0))
        return -1;
    for (unsigned i = 0; i < 8; i++)
        put32(out, i, w[i]);
    return 0;
}
