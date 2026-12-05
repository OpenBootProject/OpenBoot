// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Built clear pass: see agx_render_clear.h and render-recipe-report.md (2026-11-20). Pure code.
 * Labels in the comments: C = seen in the macOS 27.3 captures (r2_clrsz_*: 1x1 .. 3840x2160, r2_clrfmt_*), H = hypothesis. */
#include "agx_render_clear.h"
#include "agx_render_replay.h"
#include "agx_render_clear_tmpl.h"

#define DH (1ull << 40) /* data heap / USC base */

static void w32(uint8_t *b, uint32_t v)
{
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
    b[2] = (uint8_t)(v >> 16);
    b[3] = (uint8_t)(v >> 24);
}
static void w64(uint8_t *b, uint64_t v)
{
    w32(b, (uint32_t)v);
    w32(b + 4, (uint32_t)(v >> 32));
}
static uint32_t r32(const uint8_t *b) { return b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24; }

uint32_t agx_clr_pad(uint32_t x) { return x <= 32 ? 32 : (x + 63) & ~63u; }

uint32_t agx_clr_unorm8_f32(uint32_t k)
{
    uint64_t num, q, rem;
    int e = 0;

    if (k == 0)
        return 0;
    if (k >= 255)
        return 0x3f800000u;
    /* k / 255 = m * 2^e with 1 <= m < 2: find e < 0 with 2^-e * k in [255, 510) */
    while (((uint64_t)k << -e) < 255)
        e--;
    /* mantissa with 23 fraction bits: (k << (23 - e)) / 255, round to nearest even */
    num = (uint64_t)k << (23 - e);
    q = num / 255;
    rem = num % 255;
    if (rem * 2 > 255 || (rem * 2 == 255 && (q & 1)))
        q++;
    if (q >> 24) { /* rounded up to 2.0 */
        q >>= 1;
        e++;
    }
    return (uint32_t)(127 + e) << 23 | (uint32_t)(q & 0x7fffff);
}

/* ---- container roles ---- */
struct roles {
    struct agx_rpl rp;
    struct agx_rpl_seg low[6], d[11], heap, drv, rt;
    int ok;
};

static int find_roles(const uint8_t *img, size_t len, struct roles *R)
{
    unsigned nl = 0, nd = 0, have_heap = 0, have_drv = 0, have_rt = 0;
    uint32_t call0 = 0;

    R->ok = 0;
    if (agx_rpl_open(&R->rp, img, len) != AGX_OK)
        return 0;
    for (unsigned i = 0; i < R->rp.nseg; i++) { /* the container lists segments by VA */
        struct agx_rpl_seg s;

        agx_rpl_seg_get(&R->rp, i, &s);
        if (s.gpu < (1ull << 32) && (s.kind == AGX_RPL_SEG_DATA || s.kind == AGX_RPL_SEG_ZERO) && nl < 6) {
            if (nl == 0)
                call0 = s.call;
            R->low[nl++] = s;
        }
    }
    if (nl < 6)
        return 0;
    for (unsigned i = 0; i < R->rp.nseg; i++) {
        struct agx_rpl_seg s;

        agx_rpl_seg_get(&R->rp, i, &s);
        if (s.gpu < (1ull << 32))
            continue;
        if (s.kind == AGX_RPL_SEG_HEAP && !have_heap) {
            R->heap = s;
            have_heap = 1;
        } else if (s.kind == AGX_RPL_SEG_RT && !have_rt) {
            R->rt = s;
            have_rt = 1;
        } else if (s.kind == AGX_RPL_SEG_DATA && s.call < call0 && !have_drv) {
            R->drv = s; /* the driver constant table: allocated at device start, before the pass pool */
            have_drv = 1;
        } else if ((s.kind == AGX_RPL_SEG_DATA || s.kind == AGX_RPL_SEG_ZERO) && s.call >= call0 && nd < 11) {
            R->d[nd++] = s;
        }
    }
    R->ok = nd == 11 && have_heap && have_drv && have_rt;
    return R->ok;
}

/* writable bytes [off, off + n) of segment s, NULL if outside its data window */
static uint8_t *at(uint8_t *img, const struct agx_rpl_seg *s, uint32_t off, uint32_t n)
{
    if (!s->data_off || off < s->data_start || off + n > s->data_start + s->data_len)
        return 0;
    return img + s->data_off + (off - s->data_start);
}

static uint64_t shdr_get(const uint8_t *p) { return (uint64_t)(p[0] & 0xc0) | (uint64_t)p[1] << 8 | (uint64_t)r32(p + 6) << 16; }
static void shdr_set(uint8_t *p, uint64_t va)
{
    p[0] = (uint8_t)((p[0] & 0x3f) | (va & 0xc0));
    p[1] = (uint8_t)(va >> 8);
    w32(p + 6, (uint32_t)(va >> 16));
}

agx_status agx_clr_blob_get(const uint8_t *img, size_t len, struct agx_clr_blob *b)
{
    struct roles R;
    const uint8_t *d2, *d3;
    uint64_t v[8];

    if (!img || !b || !find_roles(img, len, &R))
        return AGX_EINVAL;
    d2 = at((uint8_t *)img, &R.d[2], 0, 0x220);
    d3 = at((uint8_t *)img, &R.d[3], 0, 0x6f0);
    if (!d2 || !d3)
        return AGX_EINVAL;
    v[0] = shdr_get(d2 + 0x5e);
    v[1] = shdr_get(d2 + 0x16c);
    v[2] = shdr_get(d3 + 0x47e);
    v[3] = agx_esl_pair_get(d2 + 0x20);
    v[4] = agx_esl_pair_get(d2 + 0x120);
    v[5] = agx_esl_pair_get(d3 + 0x10);
    v[6] = agx_rpl_jmp_get(d2 + 0xe8);
    v[7] = agx_rpl_jmp_get(d2 + 0x216);
    b->teot = (uint32_t)(agx_esl_pair_get(d3 + 0x410) - R.drv.gpu);
    if (agx_esl_pair_get(d3 + 0x410) < R.drv.gpu || b->teot >= R.drv.size)
        return AGX_EINVAL;
    for (unsigned i = 0; i < 3; i++)
        if (v[i] < R.heap.gpu || v[i] >= R.heap.gpu + R.heap.size || v[3 + i] < R.drv.gpu || v[3 + i] >= R.drv.gpu + R.drv.size)
            return AGX_EINVAL;
    for (unsigned i = 6; i < 8; i++)
        if (v[i] < R.heap.gpu || v[i] >= R.heap.gpu + R.heap.size)
            return AGX_EINVAL;
    b->j1 = (uint32_t)(v[6] - R.heap.gpu);
    b->j2 = (uint32_t)(v[7] - R.heap.gpu);
    b->heap = R.heap.gpu;
    b->drv = R.drv.gpu;
    b->k1 = (uint32_t)(v[0] - b->heap);
    b->k2 = (uint32_t)(v[1] - b->heap);
    b->eot = (uint32_t)(v[2] - b->heap);
    b->t1 = (uint32_t)(v[3] - b->drv);
    b->t2 = (uint32_t)(v[4] - b->drv);
    b->tbg = (uint32_t)(v[5] - b->drv);
    return AGX_OK;
}

/* user block: constant words of every RGBA8 fast clear (C: identical in the 11 r2_clrsz sizes from 31x31 to 3840x2160 and in r2_clrfmt bgra8 /
 * srgb8 / rgb10a2 / rg16f; the meaning of most is in render-clear-fields.tsv) */
static const struct { uint16_t off; uint32_t v; } rec_const[] = {
    {0x0b8, 0x006b0003}, {0x0bc, 0x003a0012}, {0x0c0, 1},          {0x140, 0x7c8000},   {0x148, 0x2048000},  {0x150, 0x1ea},      {0x168, 0x54b},
    {0x180, 0xf2},       {0x230, 1},          {0x238, 0x1c},       {0x248, 0x100},      {0x24c, 0xffffffff}, {0x250, 0xffffffff}, {0x254, 0xffffffff},
    {0x2bc, 8},          {0x490, 0x10c000},   {0x550, 0xa20000},   {0x558, 0x3248000},  {0x560, 0x26c},      {0x578, 0x104054b},  {0x590, 0xf6},
    {0x644, 0x10000},    {0x658, 0xffffffff}, {0x65c, 0xffffffff}, {0x660, 0xffffffff}, {0x6ac, 8},          {0x808, 0x1c},       {0x81c, 0xffffffff},
    {0x848, 1},          {0x84c, 8},          {0x850, 8},          {0x88c, 8},          {0x890, 0x20},       {0x894, 0x20},       {0x898, 1},
    {0x8b0, 1},
};
/* state records of the VDM stream (L4, 0x180 bytes, C: the same in every RGBA8 fast clear) and the {length << 6, VA} pairs that name them */
static const struct { uint16_t off; uint32_t v; } st_const[] = {
    {0x000, 1},          {0x004, 0x7aa},      {0x008, 0xe2e00000}, {0x00c, 0xf0c00000}, {0x010, 0x23020},    {0x014, 0x1ffff},    {0x018, 0x13d03762},
    {0x09c, 0x13d03760}, {0x120, 0x2000062},  {0x124, 0x200200},   {0x128, 0x47200000}, {0x12c, 0x47200000}, {0x134, 0x20000e0},  {0x138, 0x40200},
    {0x13c, 0x7e00f00},  {0x140, 0x7e00f00},  {0x144, 0xe000000},  {0x148, 0xe000000},  {0x150, 0xc280000},  {0x164, 0x840002},   {0x16c, 0x20080},
    {0x170, 0x800000},   {0x174, 0x480},
};
static const struct { uint16_t len6, off; } st_pairs[] = {{0x600, 0}, {0x2100, 0x18}, {0x2100, 0x9c}, {0x500, 0x120}, {0x700, 0x134}, {0x500, 0x150}, {0x300, 0x164}, {0x200, 0x170}};

static void zero_seg(uint8_t *img, const struct agx_rpl_seg *s)
{
    if (s->data_off)
        for (uint32_t i = 0; i < s->data_len; i++)
            img[s->data_off + i] = 0;
}

/* one fast-clear launch: program command + launch of n groups (C: {0x4000002e, 0, 0x01000040, (VA - 2^40) >> 6, 0x404, 0x24, 0, 0x69c40000, n, 1, 0, 7}) */
static void launch(uint8_t *p, uint64_t prog, uint32_t n)
{
    static const uint32_t w[12] = {0x4000002e, 0, 0x01000040, 0, 0x404, 0x24, 0, 0x69c40000, 0, 1, 0, 7};

    for (unsigned i = 0; i < 12; i++)
        w32(p + 4 * i, w[i]);
    w32(p + 0xc, (uint32_t)(((prog - DH) >> 6) & 0x0fffffff));
    w32(p + 0x20, n);
}

/* one attachment descriptor set (D1 + base, 0x300 bytes; C: two copies at +0 and +0x300 that differ only in the words at +0x168) */
static void att_set(uint8_t *d1, uint64_t d1va, uint32_t base, uint32_t w, uint32_t h, uint64_t rt, uint64_t tag, const uint32_t *col, uint32_t w168, uint32_t w16c, uint32_t uncomp)
{
    uint8_t *p = d1 + base;
    uint64_t va = d1va + base;

    w64(p + 0x00, va + 0x20);
    w64(p + 0x08, va + 0x120);
    w32(p + 0x20, 0x06880a22u | ((w - 1) & 0xf) << 28); /* texture word 0: RGBA8 format/swizzle 0x6880a22 (C, per format), width-1 bits 3:0 at bit 28 */
    w32(p + 0x24, (uncomp ? 0u : 0x20000000u) | (h - 1) << 11 | (w - 1) >> 4); /* width-1 bits 13:4 at 0, height-1 at 11 (C: 11 sizes); bit 29 = compressed (C) */
    w64(p + 0x28, rt >> 4 | (uncomp ? 0ull : 1ull << 63)); /* storage VA >> 4 in bits 39:0, bit 63 = compressed (C) */
    w64(p + 0x30, uncomp ? 0 : tag >> 4); /* tag plane VA >> 4 (C); 0 in the uncompressed form (H: the 1x1 target of the capture) */
    w32(p + 0x120, 0xf0000);
    w32(p + 0x124, 0x740);
    w32(p + 0x140, 0x60000000);
    w32(p + 0x144, 0x75b);
    w64(p + 0x160, va + 0x168);
    w32(p + 0x168, w168);
    w32(p + 0x16c, w16c);
    for (unsigned i = 0; i < 4; i++)
        w32(p + 0x170 + 4 * i, col[i]); /* clear colour, 4 floats RGBA (C) */
    w32(p + 0x1f0, 0x3f800000);
    w32(p + 0x1fc, 0x3f800000);
    w32(p + 0x2d0, 0x100083); /* RGBA8 format code (C: 0x8c rgba16f, 0x23 r8, 0x183 srgb8) */
    w32(p + 0x2f0, 0x408001);
}

agx_status agx_clr_build(uint8_t *img, size_t len, const struct agx_clr_params *p, const struct agx_clr_blob *b, struct agx_clr_info *info)
{
    struct roles R;
    uint8_t *rec, *l0, *l4, *d0, *d1, *d2, *d3, *d4;
    uint64_t L0, L4, L5, D0, D1, D2, D3, D4, D5, D10, rt, tag;
    uint32_t bw, bh, t32, pw, ph, col[4], f247;

    if (!AGX_VENDOR_DATA)
        return AGX_EUNRESOLVED; /* vendor data not supplied (agx_render_clear_tmpl.h) */
    if (!img || !p || !b || !find_roles(img, len, &R) || p->w < 16 || p->h < 16 || p->w > 16384 || p->h > 16384)
        return AGX_EINVAL;
    pw = agx_clr_pad(p->w);
    ph = agx_clr_pad(p->h);
    if (p->rt_off + (uint64_t)pw * ph * 4 + (uint64_t)pw * ph / 32 > R.rt.size)
        return AGX_EINVAL;
    L0 = R.low[0].gpu;
    L4 = R.low[4].gpu;
    L5 = R.low[5].gpu;
    D0 = R.d[0].gpu;
    D1 = R.d[1].gpu;
    D2 = R.d[2].gpu;
    D3 = R.d[3].gpu;
    D4 = R.d[4].gpu;
    D5 = R.d[5].gpu;
    D10 = R.d[10].gpu;
    rt = R.rt.gpu + p->rt_off;
    tag = rt + (uint64_t)pw * ph * 4; /* tag plane right after the padded storage (C: +0x4000 64x64, +0x10000 100x100, +0x7f8000 1920x1080) */
    bw = (p->w + 15) / 16;
    bh = (p->h + 15) / 16;
    t32 = ((p->w + 31) / 32) * ((p->h + 31) / 32);
    f247 = p->flag247 == 2 ? (t32 <= 16 ? 1u : 0u) : (p->flag247 & 1);
    for (unsigned i = 0; i < 4; i++)
        col[i] = agx_clr_unorm8_f32((p->rgba8 >> (8 * i)) & 0xff);

    rec = (uint8_t *)agx_rpl_rec(&R.rp);
    l0 = at(img, &R.low[0], 0, 0xb0);
    l4 = at(img, &R.low[4], 0, 0x180);
    d0 = at(img, &R.d[0], 0, 0x100);
    d1 = at(img, &R.d[1], 0, 0x600);
    d2 = at(img, &R.d[2], 0, sizeof agx_clr_tmpl_d2);
    d3 = at(img, &R.d[3], 0, sizeof agx_clr_tmpl_d3);
    d4 = at(img, &R.d[4], 0, 0x10);
    if (!l0 || !l4 || !d0 || !d1 || !d2 || !d3 || !d4 || R.rp.rec_len < 0x9d0)
        return AGX_EINVAL;
    for (uint32_t i = 0; i < R.rp.rec_len; i++)
        rec[i] = 0;
    zero_seg(img, &R.low[0]);
    zero_seg(img, &R.low[4]);
    for (unsigned i = 0; i < 5; i++)
        zero_seg(img, &R.d[i]);

    /* user block */
    for (unsigned i = 0; i < sizeof rec_const / sizeof rec_const[0]; i++)
        w32(rec + rec_const[i].off, rec_const[i].v);
    w64(rec + 0x000, L0);         /* U0: VDM stream */
    w64(rec + 0x060, L5 + 0x980); /* U0C: context-switch / resume state */
    w64(rec + 0x068, L5 + 0xc0);  /* U0D */
    w64(rec + 0x228, L5);         /* U45 */
    w32(rec + 0x244, 0x100u | f247 << 24);
    if (p->eot) {
        w64(rec + 0x398, D3 + 0x400); /* C_C8 end-of-tile A, and its partial-render copy +0x710 */
        w64(rec + 0x3a8, D3 + 0x580); /* C_D8 end-of-tile B, copy +0x720 */
        w64(rec + 0x710, D3 + 0x400);
        w64(rec + 0x720, D3 + 0x580);
    }
    w64(rec + 0x3b0, D4);  /* common+0xe0: scissor array */
    w64(rec + 0x3b8, D10); /* common+0xe8: depth-bias array */
    w32(rec + 0x498, p->w); /* C_1C8 */
    w32(rec + 0x49c, p->h);
    w64(rec + 0x4a8, D5); /* C_1D8 */
    w32(rec + 0x810, p->passid);
    w32(rec + 0x840, p->w);
    w32(rec + 0x844, p->h);

    /* VDM stream: 8 state pairs, the two fast-clear launches, 0x20000182, terminator */
    for (unsigned i = 0; i < 8; i++) {
        w32(l0 + 8 * i, st_pairs[i].len6);
        w32(l0 + 8 * i + 4, (uint32_t)(L4 + st_pairs[i].off));
    }
    launch(l0 + 0x40, D2, t32);           /* kernel 1: tag plane, one group per 32x32 tile (C: 4 for 64x64, 0x7f8 for 1920x1080) */
    launch(l0 + 0x70, D2 + 0x100, 2 * t32); /* kernel 2: block headers, twice as many groups (C) */
    w32(l0 + 0xa0, 0x20000182);
    w32(l0 + 0xa4, 0xc0000000);
    if (p->stream == 1 || p->stream == 2) { /* bisect forms: cut the stream after the state pairs, or keep only the terminator */
        for (uint32_t o = p->stream == 1 ? 0x40 : 0; o < 0xa8; o += 4)
            w32(l0 + o, 0);
        w32(l0 + (p->stream == 1 ? 0x40 : 0), 0xc0000000);
    }
    for (unsigned i = 0; i < sizeof st_const / sizeof st_const[0]; i++)
        w32(l4 + st_const[i].off, st_const[i].v);

    /* D0: descriptor pool (the clear kernels' arguments) */
    w32(d0 + 0x40, 0x3f000000);
    w32(d0 + 0x44, 0x3f000000);
    w32(d0 + 0x88, p->rgba8);     /* packed clear colour */
    w32(d0 + 0x98, 0x03030303);   /* solid-colour tag value, 4 bytes (C: 0x01 rg8/r16f, 0x07 rgba16, 0x60 r8) */
    w32(d0 + 0x9c, bw);           /* 16x16 blocks across / down (C) */
    w32(d0 + 0xa0, bh);
    w32(d0 + 0xac, ((p->w + 63) / 64) << 12); /* (C: 0x1000 64, 0x2000 100, 0x1e000 1920, 0x3c000 3840) */
    w32(d0 + 0xb0, 1);
    w32(d0 + 0xb4, 0x01000008);
    w64(d0 + 0xc0, D0 + 0x88);    /* kernel 1: {colour, tag plane} */
    w64(d0 + 0xc8, tag);
    w64(d0 + 0xe0, D0 + 0x88);    /* kernel 2: {colour, storage} */
    w64(d0 + 0xe8, rt);

    /* D1: two attachment descriptor sets */
    att_set(d1, D1, 0, p->w, p->h, rt, tag, col, 2, 1, p->uncomp);
    att_set(d1, D1, 0x300, p->w, p->h, rt, tag, col, 0x01000002, 0, p->uncomp);

    /* D2 / D3: programs from the templates, addresses written here. The pool base of D0 is named biased by +0x8000 and read back with negative
     * offsets (lddev offset -0x7fe8 etc.: the "gap page" 0x10000110088 of round 1 is D0 + 0x8088, never read itself). */
    for (unsigned i = 0; i < sizeof agx_clr_tmpl_d2; i++)
        d2[i] = agx_clr_tmpl_d2[i];
    for (unsigned i = 0; i < sizeof agx_clr_tmpl_d3; i++)
        d3[i] = agx_clr_tmpl_d3[i];
    agx_esl_pair_set(d2 + 0x000, D0 + 0xc0);
    agx_esl_pair_set(d2 + 0x010, D0 + 0x8088);
    agx_esl_pair_set(d2 + 0x020, b->drv + b->t1);
    shdr_set(d2 + 0x05e, b->heap + b->k1);
    agx_esl_pair_set(d2 + 0x100, D0 + 0xe0);
    agx_esl_pair_set(d2 + 0x110, D0 + 0x8088);
    agx_esl_pair_set(d2 + 0x120, b->drv + b->t2);
    shdr_set(d2 + 0x16c, b->heap + b->k2);
    agx_rpl_jmp_set(d2 + 0x0e8, b->heap + b->j1); /* both launch programs close with a jump into the heap (C) */
    agx_rpl_jmp_set(d2 + 0x216, b->heap + b->j2);
    agx_esl_pair_set(d3 + 0x000, D1);         /* background A (not named by the user block in a fast clear) */
    agx_esl_pair_set(d3 + 0x010, b->drv + b->tbg);
    agx_esl_pair_set(d3 + 0x200, D1 + 0x300); /* background B */
    agx_esl_pair_set(d3 + 0x210, b->drv + b->tbg);
    if (p->bg_shader) {
        shdr_set(d3 + 0x086, p->bg_shader);
        shdr_set(d3 + 0x286, p->bg_shader);
    }
    agx_esl_pair_set(d3 + 0x400, D1 + 0x600); /* end-of-tile A: loads D1 + 0x600 / + 0x820 (zero in every fast clear, C) */
    agx_esl_pair_set(d3 + 0x410, b->drv + b->teot); /* and 128 bytes of the driver table (this pair's ops 0xfc / 0x0c: missed by the pair scan) */
    agx_esl_pair_set(d3 + 0x590, b->drv + b->teot);
    shdr_set(d3 + 0x47e, b->heap + b->eot);
    agx_esl_pair_set(d3 + 0x580, D1 + 0x8c0); /* end-of-tile B */
    shdr_set(d3 + 0x5fe, b->heap + b->eot);

    /* D4: scissor array entry 0 {W, H, 0, 1.0f} */
    w32(d4 + 0, p->w);
    w32(d4 + 4, p->h);
    w32(d4 + 0xc, 0x3f800000);

    if (info) {
        info->rt = rt;
        info->tag = tag;
        info->d0 = D0;
        info->tiles32 = t32;
        info->bw = bw;
        info->bh = bh;
        info->tag_bytes = pw * ph / 32;
    }
    return AGX_OK;
}
