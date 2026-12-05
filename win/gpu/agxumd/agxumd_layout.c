// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2019 Collabora Ltd.
// SPDX-FileCopyrightText: 2021, 2022 Alyssa Rosenzweig
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_layout.c - see agxumd_layout.h.  The GPU and TWIDDLED branches are a port of Mesa's ail (MIT licence, copyright holders above; see win/gpu/agxumd/NOTICE). */
#include <string.h>
#include "agxumd_layout.h"

#define AIL_CACHELINE 0x80u
#define AIL_PAGESIZE 0x4000u
#define ALIGN_POT(v, a) (((v) + (a) - 1) & ~((uint64_t)(a) - 1))
#define MIN2(a, b) ((a) < (b) ? (a) : (b))

static uint32_t minify(uint32_t v, uint32_t l) { v = l >= 32 ? 0 : v >> l; return v ? v : 1u; }

static uint32_t next_pot(uint32_t v)
{
    uint32_t p = 1;

    while (p < v)
        p <<= 1;
    return p;
}

void agx_layout_max_tile(uint32_t blocksize_B, uint32_t *w, uint32_t *h)
{
    switch (blocksize_B) {
    case 1: *w = 128; *h = 128; break;
    case 2: *w = 128; *h = 64; break;
    case 4: *w = 64; *h = 64; break;
    case 8: *w = 64; *h = 32; break;
    case 16: *w = 32; *h = 32; break;
    case 32: *w = 32; *h = 16; break;
    case 64: *w = 16; *h = 16; break;
    default: *w = 0; *h = 0; break;
    }
}

static uint32_t nblocks(uint32_t px, uint32_t b) { return (px + b - 1) / b; }

static void make_linear(const agx_layout_in *in, agx_layout *o, uint32_t w, uint32_t h, uint32_t elem_B, int slices3d)
{
    const agx_fmt *f = in->fmt;
    uint64_t off = 0;

    for (uint32_t l = 0; l < o->levels; l++) {
        uint32_t lw = minify(w, l), lh = minify(h, l);
        uint32_t d = slices3d ? minify(in->depth, l) : 1u;
        uint64_t rb = (uint64_t)nblocks(lw, f->bw) * elem_B;
        uint32_t rows = nblocks(lh, f->bh);

        o->row_bytes[l] = (uint32_t)ALIGN_POT(rb, 64);
        o->rows[l] = rows;
        o->slices[l] = d;
        o->level_off[l] = off;
        off = ALIGN_POT(off + (uint64_t)o->row_bytes[l] * rows * d, 256);
    }
    {   /* the end of the chain is the last level's end (agx_gen1_mip_chain_bytes), the layer stride its 256-aligned form */
        uint32_t l = o->levels - 1;
        uint64_t chain = o->level_off[l] + (uint64_t)o->row_bytes[l] * o->rows[l] * o->slices[l];

        o->level_off[o->levels] = chain;
        o->layer_stride = ALIGN_POT(chain, 256);
    }
    o->linear_slices = slices3d;
    o->size = o->layer_stride * o->layers;
}

static void make_gpu(const agx_layout_in *in, agx_layout *o, uint32_t blocksize_B, int twiddled)
{
    const agx_fmt *f = in->fmt;
    uint64_t offset_B = 0;
    uint32_t w_el = nblocks(in->w, f->bw), h_el = nblocks(in->h, f->bh);
    const int compressed = f->cls == AGX_FMTC_BLOCK;
    const int zs = f->cls == AGX_FMTC_DEPTH || f->cls == AGX_FMTC_DEPTH_STENCIL;
    uint32_t levels = o->levels;

    if (twiddled) {
        for (uint32_t l = 0; l < levels; l++) {
            uint32_t alloc_w = minify(next_pot(w_el), l), alloc_h = minify(next_pot(h_el), l);
            uint32_t logical_w = next_pot(minify(w_el, l)), logical_h = next_pot(minify(h_el, l));
            uint32_t minor;

            if (compressed) {
                logical_w = alloc_w;
                logical_h = alloc_h;
            }
            o->level_off[l] = offset_B;
            offset_B = ALIGN_POT(offset_B + (uint64_t)blocksize_B * alloc_w * alloc_h, AIL_CACHELINE);
            minor = MIN2(logical_w, logical_h);
            o->row_bytes[l] = logical_w * blocksize_B;
            o->tile_w[l] = o->tile_h[l] = minor;
        }
        o->level_off[levels] = offset_B;
        o->layer_stride = ALIGN_POT(offset_B, AIL_PAGESIZE);
        o->size = o->layer_stride * o->layers;
        return;
    }
    {
        uint32_t tw, th, stx, sty, sarea, pot_level = 0, pot_w_px, pot_h_px, potw_el, poth_el;

        agx_layout_max_tile(blocksize_B, &tw, &th);
        stx = nblocks(w_el, tw);
        sty = nblocks(h_el, th);
        sarea = stx * sty;
        pot_w_px = f->bw * w_el;
        pot_h_px = f->bh * h_el;
        for (;;) {
            uint32_t pw = nblocks(pot_w_px, f->bw), ph = nblocks(pot_h_px, f->bh);

            if (pw < tw || ph < th)
                break;
            pot_w_px = minify(pot_w_px, 1);
            pot_h_px = minify(pot_h_px, 1);
            pot_level++;
        }
        for (uint32_t l = 0; l < MIN2(pot_level, levels); l++) {
            uint64_t tiles = sarea >> (2 * l);
            const int pad_left = (stx & ((1u << l) - 1u)) != 0, pad_bottom = (sty & ((1u << l) - 1u)) != 0;

            if (pad_left)
                tiles += sty >> l;
            if (pad_bottom)
                tiles += stx >> l;
            if (pad_left && pad_bottom)
                tiles += 1;
            o->level_off[l] = offset_B;
            offset_B = ALIGN_POT(offset_B + (uint64_t)blocksize_B * tiles * tw * th, AIL_CACHELINE);
            o->row_bytes[l] = (nblocks(minify(in->w, l), f->bw) + (compressed && pad_left ? 1u : 0u)) * blocksize_B;
            o->tile_w[l] = tw;
            o->tile_h[l] = th;
        }
        if (compressed) {
            potw_el = minify(next_pot(w_el), pot_level);
            poth_el = minify(next_pot(h_el), pot_level);
        } else {
            potw_el = next_pot(minify(w_el, pot_level));
            poth_el = next_pot(minify(h_el, pot_level));
        }
        for (uint32_t l = pot_level; l < levels; l++) {
            uint32_t t;

            o->level_off[l] = offset_B;
            offset_B = ALIGN_POT(offset_B + (uint64_t)blocksize_B * potw_el * poth_el, AIL_CACHELINE);
            t = compressed ? next_pot(MIN2(potw_el, poth_el)) : next_pot(minify(MIN2(w_el, h_el), l));
            o->tile_w[l] = o->tile_h[l] = t;
            o->row_bytes[l] = nblocks(minify(in->w, l), f->bw) * blocksize_B;
            potw_el = minify(potw_el, 1);
            poth_el = minify(poth_el, 1);
        }
        o->level_off[levels] = offset_B;
        {
            int page_aligned = levels != 1 && offset_B > AIL_PAGESIZE;

            if (in->depth == 1 && !zs)
                page_aligned = 0;
            page_aligned |= in->writeable != 0;
            page_aligned |= in->renderable && in->depth > 1;
            o->layer_stride = page_aligned ? ALIGN_POT(offset_B, AIL_PAGESIZE) : offset_B;
        }
        o->size = o->layer_stride * o->layers;
    }
}

int agx_layout_make(const agx_layout_in *in, agx_layout *out)
{
    uint32_t w, h, samples, elem_B;
    const agx_fmt *f;
    int slices3d;

    memset(out, 0, sizeof *out);
    if (!in || !(f = in->fmt))
        return -1;
    w = in->w;
    h = in->dim == AGX_D11_DIM_TEX1D ? 1u : in->h;
    samples = in->samples ? in->samples : 1u;
    if (w < 1 || w > AGX_LAYOUT_MAX_DIM || h < 1 || h > AGX_LAYOUT_MAX_DIM || in->mips < 1 || in->mips > AGX_LAYOUT_MAX_LEVELS || in->depth < 1 || samples > 16)
        return -1;
    slices3d = in->dim == AGX_D11_DIM_TEX3D && in->tiling == AGX_TILING_LINEAR;
    if (in->dim == AGX_D11_DIM_TEX3D ? in->depth > AGX_LAYOUT_MAX_DIM : in->depth > AGX_LAYOUT_MAX_LAYERS)
        return -1;
    if (samples > 1 && f->cls == AGX_FMTC_BLOCK)
        return -1;
    elem_B = f->bytes * samples;
    out->elem_B = elem_B;
    out->bw = f->bw ? f->bw : 1u;
    out->bh = f->bh ? f->bh : 1u;
    out->levels = in->mips;
    out->tiling = in->tiling;
    out->layers = slices3d ? 1u : in->depth;
    switch (in->tiling) {
    case AGX_TILING_LINEAR:
        make_linear(in, out, w, h, elem_B, slices3d);
        break;
    case AGX_TILING_GPU:
    case AGX_TILING_TWIDDLED:
        if (in->tiling == AGX_TILING_GPU) {                  /* FMTAUDIT: ail has no tile for an element size outside 1 / 2 / 4 / 8 / 16 / 32 / 64 (the 12-byte R32G32B32 family): refused, not a division by zero */
            uint32_t tw, th;

            agx_layout_max_tile(elem_B, &tw, &th);
            if (!tw || !th)
                return -1;
        }
        make_gpu(in, out, elem_B, in->tiling == AGX_TILING_TWIDDLED);
        break;
    default:
        return -1;
    }
    if (in->chain_all && in->dim == AGX_D11_DIM_TEX3D && in->tiling == AGX_TILING_GPU && in->mips > 1) {   /* TEX3DMIP: z * the stride of the chain down to 1 x 1 x 1, whatever `mips` holds */
        agx_layout_in all = *in;
        agx_layout full;
        uint32_t m = w > h ? w : h, n = 1;

        m = m > in->depth ? m : in->depth;
        while (m > 1) { m >>= 1; n++; }
        all.mips = n;
        all.chain_all = 0;
        if (n > in->mips && n <= AGX_LAYOUT_MAX_LEVELS && agx_layout_make(&all, &full) == 0) {
            out->layer_stride = full.layer_stride;
            out->size = out->layer_stride * out->layers;
        }
    }
    out->size = ALIGN_POT(out->size, AIL_CACHELINE);
    return out->size ? 0 : -1;
}

uint64_t agx_layout_sub_off(const agx_layout *L, uint32_t level, uint32_t layer, uint32_t z)
{
    uint64_t off;

    if (level >= L->levels)
        level = L->levels - 1;
    off = L->level_off[level] + (uint64_t)layer * L->layer_stride;
    if (L->linear_slices)
        off += (uint64_t)z * L->row_bytes[level] * L->rows[level];
    else
        off += (uint64_t)z * L->layer_stride;
    return off;
}

/* ---- CPU tiler: ail_tile / ail_detile (Mesa tiling.cc, MIT).  Z-order with 2^k x 2^j tiles: [y6][x6]..[y0][x0]; the x / y parts are walked with (X - mask) & mask (fgiesen). ---- */

static uint32_t space_mask(uint32_t t) { return 0x55555555u % (t * t); }

static uint32_t space_bits(uint32_t v)
{
    uint32_t a = 0;

    for (uint32_t i = 0; i < 14; i++)
        a |= (v & (1u << i)) << i;
    return a;
}

static uint32_t log2u(uint32_t v) { uint32_t l = 0; while (v >> (l + 1)) l++; return l; }

#define TILE_LOOP(T, STORE) do { \
    for (uint32_t ye = sy; ye < ey; ye++) { \
        uint32_t yo = space_bits(ye & (th - 1)) << 1, rowtile = (ye >> lth) * tpr, xe = sx, xo = space_bits(xe & (tw - 1)); \
        uint8_t *lp = lin; \
        while (xe < ex) { \
            uint32_t run_end = (xe | (tw - 1)) + 1; \
            uint8_t *tp = tiled + ((uint64_t)(rowtile + (xe >> ltw)) * area + yo) * sizeof(T); \
            if (run_end > ex) run_end = ex; \
            for (; xe < run_end; xe++, lp += sizeof(T)) { \
                T *pt = (T *)(void *)(tp + (uint64_t)xo * sizeof(T)); \
                if (STORE) memcpy(pt, lp, sizeof(T)); else memcpy(lp, pt, sizeof(T)); \
                xo = (xo - mx) & mx; \
            } \
        } \
        lin += pitch; \
    } } while (0)

typedef struct { uint64_t lo, hi; } agx_u128;

static void tile_rect(const agx_layout *L, uint32_t level, uint32_t lz, uint8_t *tiled, uint8_t *lin, uint32_t pitch, uint32_t x, uint32_t y, uint32_t w, uint32_t h, int store)
{
    uint32_t E = L->elem_B, bw = L->bw ? L->bw : 1u, bh = L->bh ? L->bh : 1u;
    uint32_t sx = x / bw, sy = y / bh, ex = (x + w + bw - 1) / bw, ey = (y + h + bh - 1) / bh;
    uint32_t tw, th, tpr, area, ltw, lth, mx;
    uint64_t off;

    if (!w || !h || !E || level >= L->levels)
        return;
    off = L->linear_slices ? agx_layout_sub_off(L, level, 0, lz) : agx_layout_sub_off(L, level, lz, 0);
    tiled += off;
    tw = L->tile_w[level];
    th = L->tile_h[level];
    if (L->tiling == AGX_TILING_LINEAR || !tw || !th) {    /* LINEAR: rows of row_bytes[level] */
        for (uint32_t ye = sy; ye < ey; ye++, lin += pitch) {
            uint8_t *t = tiled + (uint64_t)ye * L->row_bytes[level] + (uint64_t)sx * E;

            if (store)
                memcpy(t, lin, (uint64_t)(ex - sx) * E);
            else
                memcpy(lin, t, (uint64_t)(ex - sx) * E);
        }
        return;
    }
    tpr = (L->row_bytes[level] / E + tw - 1) / tw;
    area = tw * th;
    ltw = log2u(tw);
    lth = log2u(th);
    mx = space_mask(tw);
    switch (E) {
    case 1: TILE_LOOP(uint8_t, store); break;
    case 2: TILE_LOOP(uint16_t, store); break;
    case 4: TILE_LOOP(uint32_t, store); break;
    case 8: TILE_LOOP(uint64_t, store); break;
    case 16: TILE_LOOP(agx_u128, store); break;
    default:   /* 32 / 64 byte elements (MSAA of wide formats) */
        for (uint32_t ye = sy; ye < ey; ye++, lin += pitch) {
            uint32_t yo = space_bits(ye & (th - 1)) << 1, rowtile = (ye >> lth) * tpr, xo = space_bits(sx & (tw - 1));
            uint8_t *lp = lin;

            for (uint32_t xe = sx; xe < ex; xe++, lp += E) {
                uint8_t *pt = tiled + ((uint64_t)(rowtile + (xe >> ltw)) * area + yo + xo) * E;

                if (store)
                    memcpy(pt, lp, E);
                else
                    memcpy(lp, pt, E);
                xo = (xo - mx) & mx;
            }
        }
        break;
    }
}

void agx_tile_store(const agx_layout *L, uint32_t level, uint32_t layer_or_z, const void *src, uint32_t src_pitch, uint32_t x, uint32_t y, uint32_t w, uint32_t h, void *dst_base)
{
    tile_rect(L, level, layer_or_z, (uint8_t *)dst_base, (uint8_t *)(uintptr_t)src, src_pitch, x, y, w, h, 1);
}

void agx_tile_load(const agx_layout *L, uint32_t level, uint32_t layer_or_z, void *dst, uint32_t dst_pitch, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *src_base)
{
    tile_rect(L, level, layer_or_z, (uint8_t *)(uintptr_t)src_base, (uint8_t *)dst, dst_pitch, x, y, w, h, 0);
}

void agx_fill_pattern(uint8_t *p, uint64_t n, const uint8_t *pat, uint32_t eb)
{
    const uint64_t tot = eb ? n / eb * eb : 0;
    uint64_t done;

    if (!tot)
        return;
    memcpy(p, pat, eb);
    for (done = eb; done < tot;) {
        const uint64_t c = done <= tot - done ? done : tot - done;

        memcpy(p + done, p, c);
        done += c;
    }
}
