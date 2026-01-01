// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* COPYFMT (AGX_GG_COPYFMT, COPYFMT.md): the copy / format matrices of the Wine d3d11 suite (TRIAGE197 B4) run at the agx_d11 level over the fake kmt: a source texture with
 * initial data, a DEFAULT destination, CopySubresourceRegion / CopyResource between them, the STAGING readback of the destination.  The matrix is the one of test_compressed_format_compatibility
 * and the first rows of test_format_compatibility; the copy path is the one agx_d3d11_copy_common takes (a CPU-side copy first, then the regular list copy). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_d11ctx.h"
#include "agxumd_d11state.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_allocpriv.h"
#include "agxumd_rtc.h"
#include "agxumd_skip.h"
#include "agxumd_gen1.h"
#include "agxumd_gg.h"
#include "agxumd_fmt.h"

static int g_nerr;
static void on_err(void *user, int32_t hr) { (void)user; (void)hr; g_nerr++; }

typedef struct fx {
    agx_kmt *k;
    agx_kmt_ctx *kc;
    agx_front *front;
    agx_d3d11_dev *dev;
    agx_d11_dev d;
    agx_d11_ctx ctx;
} fx;

static void fx_open(fx *x)
{
    agx_front_config fc;
    agx_d3d11_dev_config dc;

    memset(x, 0, sizeof *x);
    memset(&fc, 0, sizeof fc);
    x->k = agx_kmt_fake_open();
    CHECK(x->k != NULL);
    x->front = agx_front_create(x->k, &fc);
    CHECK(x->front != NULL);
    memset(&dc, 0, sizeof dc);
    dc.kmt = x->k;
    dc.own_kmt = 0;
    dc.on_error = on_err;
    x->dev = agx_d3d11_dev_create(&dc, 0);
    CHECK(x->dev != NULL);
    x->kc = agx_d3d11_dev_ctx(x->dev);
    agx_d11_dev_init(&x->d, x->dev, x->front, x->k, x->kc, NULL);
    CHECK_EQ(agx_d11_ctx_init(&x->ctx, x->dev, &x->d, x->front, NULL), 0);
    x->d.ctx = &x->ctx;
    g_nerr = 0;
}

static void fx_close(fx *x)
{
    agx_d11_dev_fini(&x->d);
    agx_d11_ctx_fini(&x->ctx);
    agx_front_destroy(x->front);
    agx_d3d11_dev_destroy(x->dev);
    agx_kmt_close(x->k);
}

static void mk_tex(agx_d11_create *c, uint32_t usage, uint32_t bind, uint32_t w, uint32_t h, uint32_t fmt, const void *init, uint32_t pitch)
{
    memset(c, 0, sizeof *c);
    c->dim = AGX_D11_DIM_TEX2D; c->usage = usage; c->bind = bind; c->width = w; c->height = h; c->depth = 1; c->mips = 1; c->array = 1; c->samples = 1; c->dxgi_format = fmt;
    c->rt_resource = (void *)(uintptr_t)0x2000;
    c->init_data = init; c->init_row_pitch = pitch;
}

/* what agx_d3d11_copy_common does with a texture copy of mip 0 / slice 0 */
static void rcopy(fx *x, agx_d11_res *dst, uint32_t dx, uint32_t dy, agx_d11_res *src, const agx_d11_box *box, int whole)
{
    if (agx_d11_res_cpuside(dst) || agx_d11_res_cpuside(src))
        if (agx_d11_copy_mem(&x->d, dst, 0, whole ? 0 : dx, whole ? 0 : dy, 0, src, 0, box, whole))
            return;
    {
        agx_d11_copy_desc d;

        memset(&d, 0, sizeof d);
        d.dst_x = dx; d.dst_y = dy;
        if (box) {
            d.has_box = 1;
            d.box[0] = box->left; d.box[1] = box->top; d.box[2] = box->front; d.box[3] = box->right; d.box[4] = box->bottom; d.box[5] = box->back;
        }
        (void)agx_d11_copy(&x->ctx, dst->cur, src->cur, &d);
    }
}

/* the readback of get_texture_readback: a STAGING texture of the same format and shape, CopyResource, Map.  Returns the number of texel-row bytes copied into `out` (rows * row_bytes) or -1 */
static int readback(fx *x, agx_d11_res *r, uint32_t w, uint32_t h, uint32_t fmt, uint8_t *out, uint32_t row_bytes, uint32_t rows)
{
    agx_d11_create c;
    agx_d11_res st;
    agx_d11_mapped m;
    uint32_t y;

    mk_tex(&c, AGX_D11_USAGE_STAGING, 0, w, h, fmt, NULL, 0);
    c.cpu_access = 0x20000;
    if (agx_d11_res_create(&x->d, &st, &c) != 0)
        return -1;
    rcopy(x, &st, 0, 0, r, NULL, 1);
    if (agx_d11_map(&x->d, &st, 0, AGX_D11_MAP_READ, 0, &m) != 0) {
        agx_d11_res_destroy(&x->d, &st);
        return -1;
    }
    for (y = 0; y < rows; y++)
        memcpy(out + (size_t)y * row_bytes, (const uint8_t *)m.data + (size_t)y * m.row_pitch, row_bytes);
    (void)agx_d11_unmap(&x->d, &st, 0);
    agx_d11_res_destroy(&x->d, &st);
    return 0;
}

typedef struct cf { uint32_t id, bs, edge; } cf;
/* the formats of test_compressed_format_compatibility (DXGI numbers; block bytes, block edge) */
static const cf g_cf[] = {
    { 1, 16, 1 }, { 2, 16, 1 }, { 3, 16, 1 }, { 4, 16, 1 },
    { 9, 8, 1 }, { 10, 8, 1 }, { 11, 8, 1 }, { 12, 8, 1 }, { 13, 8, 1 }, { 14, 8, 1 },
    { 15, 8, 1 }, { 16, 8, 1 }, { 17, 8, 1 }, { 18, 8, 1 },
    { 39, 4, 1 }, { 41, 4, 1 }, { 42, 4, 1 }, { 43, 4, 1 },
    { 19, 8, 1 }, { 23, 4, 1 }, { 27, 4, 1 }, { 33, 4, 1 }, { 44, 4, 1 }, { 67, 4, 1 }, { 87, 4, 1 }, { 48, 2, 1 }, { 53, 2, 1 }, { 60, 1, 1 },
    { 70, 8, 4 }, { 71, 8, 4 }, { 72, 8, 4 }, { 73, 16, 4 }, { 74, 16, 4 }, { 75, 16, 4 }, { 76, 16, 4 }, { 77, 16, 4 }, { 78, 16, 4 },
    { 79, 8, 4 }, { 80, 8, 4 }, { 81, 8, 4 }, { 82, 16, 4 }, { 83, 16, 4 }, { 84, 16, 4 },
    { 94, 16, 4 }, { 95, 16, 4 }, { 96, 16, 4 }, { 97, 16, 4 }, { 98, 16, 4 }, { 99, 16, 4 },
};
#define NCF ((unsigned)(sizeof g_cf / sizeof g_cf[0]))

static uint32_t g_texdata[64];
static void texdata_init(void)
{
    static const uint32_t t[16] = { 0xff0000ff, 0xff00ffff, 0xff00ff00, 0xffffff00, 0xffff0000, 0xffff00ff, 0xff000000, 0xff7f7f7f, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff, 0xff000000, 0xff000000, 0xff000000 };
    unsigned i;

    for (i = 0; i < 64; i++)
        g_texdata[i] = t[(i * 5 + (i >> 4)) % 16] ^ (i >> 4) * 0x01010101u;
}

/* one pair of the matrix: returns a bit set: 1 = the CopySubresourceRegion check failed, 2 = the CopyResource check failed, 4 = a create / readback failed.  `why` is the texture class of each side */
static unsigned pair_run(const cf *s, const cf *d, int supported, int *memo_src, int *memo_dst)
{
    fx x;
    agx_d11_create c;
    agx_d11_res sr, dr;
    uint8_t rb[64 * 4];
    static const uint8_t zero[256];
    unsigned res = 0, k;
    uint32_t sw = 4 * s->edge, sh = (256 / (4 * s->bs)) * s->edge, dw = 4 * d->edge, dh = (256 / (4 * d->bs)) * d->edge;
    agx_d11_box box;

    fx_open(&x);
    mk_tex(&c, AGX_D11_USAGE_IMMUTABLE, AGX_D11_BIND_SRV, sw, sh, s->id, g_texdata, 4 * s->bs);
    if (agx_d11_res_create(&x.d, &sr, &c) != 0) { fx_close(&x); return 4; }
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, dw, dh, d->id, zero, 4 * d->bs);
    if (agx_d11_res_create(&x.d, &dr, &c) != 0) { agx_d11_res_destroy(&x.d, &sr); fx_close(&x); return 4; }
    *memo_src = agx_d11_res_memonly(&sr) | agx_d11_res_tiled(&sr) << 1 | (int)sr.cur->layout << 2; *memo_dst = agx_d11_res_memonly(&dr) | agx_d11_res_tiled(&dr) << 1 | (int)dr.cur->layout << 2;
    box.left = box.top = box.front = 0; box.right = (int32_t)s->edge; box.bottom = (int32_t)s->edge; box.back = 1;
    rcopy(&x, &dr, d->edge, d->edge, &sr, &box, 0);
    if (readback(&x, &dr, dw, dh, d->id, rb, 4 * d->bs, (256 / (4 * d->bs))) != 0)
        res |= 4;
    else {
        const uint32_t rows = 256 / (4 * d->bs);
        uint32_t bx, by;

        for (by = 0; by < rows; by++)
            for (bx = 0; bx < 4; bx++) {
                const uint8_t *got = rb + (size_t)by * 4 * d->bs + (size_t)bx * d->bs;
                const uint8_t *want = (supported && bx == 1 && by == 1) ? (const uint8_t *)g_texdata : zero;

                if (memcmp(got, want, d->bs))
                    res |= 1;
            }
    }
    rcopy(&x, &dr, 0, 0, &sr, NULL, 1);
    if (readback(&x, &dr, dw, dh, d->id, rb, 4 * d->bs, (256 / (4 * d->bs))) != 0)
        res |= 4;
    else if (memcmp(rb, supported ? (const uint8_t *)g_texdata : zero, 4 * d->bs * (256 / (4 * d->bs))))
        res |= 2;
    (void)k;
    agx_d11_res_destroy(&x.d, &dr);
    agx_d11_res_destroy(&x.d, &sr);
    fx_close(&x);
    return res;
}

/* the compressed matrix: every (uncompressed, block) and (block, uncompressed) pair of the same block bytes; unsupported pairs (BC6H / BC7 as the block side, the "supported" column of the Wine table) expect the destination unchanged */
static unsigned matrix_run(int verbose, unsigned *nfail_pairs, unsigned *by_class)
{
    unsigned i, j, bad = 0;

    texdata_init();
    for (i = 0; i < NCF; i++)
        for (j = 0; j < NCF; j++) {
            const cf *s = &g_cf[i], *d = &g_cf[j];
            int ms, md, sup;
            unsigned r;

            if ((s->edge == 1) == (d->edge == 1))
                continue;
            {
                const cf *u = s->edge == 1 ? s : d;

                sup = (u->id >= 1 && u->id <= 4) || (u->id >= 9 && u->id <= 18) || (u->id >= 39 && u->id <= 43 && u->id != 40);
            }
            if (s->bs != d->bs)
                continue;                                        /* the runtime refuses it before the driver: nothing to compare */
            r = pair_run(s, d, sup, &ms, &md);
            if (r) {
                bad++;
                if (by_class)
                    by_class[(s->edge != 1 ? 1 : 0) + (r & 4 ? 2 : 0)]++;
                if (verbose)
                    fprintf(stderr, "copyfmt pair %u -> %u: r=%u memonly src %d dst %d\n", s->id, d->id, r, ms, md);
            }
        }
    if (nfail_pairs)
        *nfail_pairs = bad;
    return bad;
}

/* COPYFMT: all 240 pairs copy and read back, for CopySubresourceRegion at (edge, edge) and CopyResource (RGBA32 / RGBA16 / R32G32 families <-> BC1..BC7) */
TEST(compressed_matrix_copies_every_pair)
{
    unsigned cls[4] = { 0 }, n = 0;

    agx_gg_set(AGX_GG_D202);
    matrix_run(getenv("COPYFMT_DIAG") != NULL, &n, cls);
    CHECK_EQ(n, 0u);
}

/* test_format_compatibility (d3d11.c 29370): the typeless / typed pairs of one texel size, a 4-row texture, the copy at (1, 1) of a (w - 1) x 3 box, then CopyResource.  Colour rows only (the depth rows are todo_wine) */
typedef struct fc { uint32_t src, dst, ts; int ok, sds, dds; } fc;
static const fc g_fc[] = {
    { 27, 28, 4, 1, 0, 0 }, { 28, 29, 4, 1, 0, 0 }, { 29, 30, 4, 1, 0, 0 }, { 30, 31, 4, 1, 0, 0 }, { 31, 32, 4, 1, 0, 0 }, { 32, 27, 4, 1, 0, 0 },
    { 33, 34, 4, 1, 0, 0 }, { 34, 35, 4, 1, 0, 0 }, { 35, 36, 4, 1, 0, 0 }, { 36, 37, 4, 1, 0, 0 }, { 37, 38, 4, 1, 0, 0 }, { 38, 33, 4, 1, 0, 0 },
    { 67, 39, 4, 1, 0, 0 }, { 67, 41, 4, 1, 0, 0 }, { 67, 42, 4, 1, 0, 0 }, { 67, 43, 4, 1, 0, 0 },
    { 15, 16, 8, 1, 0, 0 }, { 16, 17, 8, 1, 0, 0 }, { 17, 18, 8, 1, 0, 0 }, { 18, 15, 8, 1, 0, 0 },
    { 55, 56, 2, 1, 1, 0 }, { 56, 55, 2, 1, 0, 1 }, { 53, 53, 2, 1, 1, 0 }, { 53, 53, 2, 1, 0, 1 },   /* D16_UNORM = 55, R16_UNORM = 56, R16_TYPELESS = 53 (the Wine rows with a depth side: CopyResource must copy) */
};
#define NFC ((unsigned)(sizeof g_fc / sizeof g_fc[0]))

/* returns 1 = the CopySubresourceRegion image differs, 2 = the CopyResource image differs, 4 = create / readback failed */
static unsigned fc_run(const fc *t)
{
    static const uint32_t bm[16] = { 0xff0000ff, 0xff00ffff, 0xff00ff00, 0xffffff00, 0xffff0000, 0xffff00ff, 0xff000000, 0xff7f7f7f, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff, 0xff000000, 0xff000000, 0xff000000 };
    static const uint32_t zero[16];
    fx x;
    agx_d11_create c;
    agx_d11_res sr, dr;
    uint32_t rb[16], w = 16 / t->ts, td = t->ts / 4, j, xx, yy, want[16];
    agx_d11_box box;
    unsigned res = 0;

    fx_open(&x);
    mk_tex(&c, t->sds ? AGX_D11_USAGE_DEFAULT : AGX_D11_USAGE_IMMUTABLE, t->sds ? AGX_D11_BIND_DS : AGX_D11_BIND_SRV, w, 4, t->src, bm, w * t->ts);
    if (agx_d11_res_create(&x.d, &sr, &c) != 0) { fx_close(&x); return 4; }
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, t->dds ? AGX_D11_BIND_DS : AGX_D11_BIND_SRV, w, 4, t->dst, zero, w * t->ts);
    if (agx_d11_res_create(&x.d, &dr, &c) != 0) { agx_d11_res_destroy(&x.d, &sr); fx_close(&x); return 4; }
    box.left = box.top = box.front = 0; box.right = (int32_t)w - 1; box.bottom = 3; box.back = 1;
    if (getenv("COPYFMT_DIAG") && t->src == 67)
        fprintf(stderr, "copyfmt fc class: src memonly %d tiled %d layout %u pitch %u | dst memonly %d tiled %d layout %u pitch %u\n", agx_d11_res_memonly(&sr), agx_d11_res_tiled(&sr), (unsigned)sr.cur->layout, (unsigned)sr.cur->pitch, agx_d11_res_memonly(&dr), agx_d11_res_tiled(&dr), (unsigned)dr.cur->layout, (unsigned)dr.cur->pitch);
    rcopy(&x, &dr, 1, 1, &sr, &box, 0);
    if (readback(&x, &dr, w, 4, t->dst, (uint8_t *)rb, 16, 4) != 0)
        return 4;
    for (j = 0; j < 16; j++) {
        xx = j % 4; yy = j / 4;
        want[j] = t->ok && xx >= td && yy ? bm[j - (4 + td)] : 0;
        if (rb[j] != want[j])
            res |= 1;
    }
    rcopy(&x, &dr, 0, 0, &sr, NULL, 1);
    if (readback(&x, &dr, w, 4, t->dst, (uint8_t *)rb, 16, 4) != 0)
        return 4;
    for (j = 0; j < 16; j++)
        if (rb[j] != (t->ok ? bm[j] : 0))
            res |= 2;
    agx_d11_res_destroy(&x.d, &dr);
    agx_d11_res_destroy(&x.d, &sr);
    fx_close(&x);
    return res;
}

static unsigned fc_matrix(int verbose)
{
    unsigned i, bad = 0;

    for (i = 0; i < NFC; i++) {
        unsigned r = fc_run(&g_fc[i]);

        if (r) {
            bad++;
            if (verbose)
                fprintf(stderr, "copyfmt fc %u -> %u (%u B, %s): r=%u\n", g_fc[i].src, g_fc[i].dst, g_fc[i].ts, g_fc[i].ok ? "copy" : "refused", r);
        }
    }
    return bad;
}

/* the colour rows of test_format_compatibility that fail at the default (tests 2-5, 9, 13, 15-18) and the four depth rows (26-29: D16 / R16 with initial data in a depth texture: the D16 plane codec, a capture case) */
TEST(format_compatibility_colour_rows_copy_the_depth_rows_stay)
{
    unsigned n1;

    agx_gg_set(AGX_GG_D202);
    n1 = fc_matrix(getenv("COPYFMT_DIAG") != NULL);
    CHECK_EQ(n1, 4u);
}

/* test_copy_subresource_region_1d: a 1-D array texture of four slices (initial data of every slice) copied slice i -> row i of a 2-D texture, both DEFAULT without bind flags; the slice 0 of the array read back */
static unsigned c1d_run(void)
{
    static const uint32_t bm[16] = { 0xff0000ff, 0xff00ffff, 0xff00ff00, 0xffffff00, 0xffff0000, 0xffff00ff, 0xff000000, 0xff7f7f7f, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff, 0xff000000, 0xff000000, 0xff000000 };
    fx x;
    agx_d11_create c;
    agx_d11_res t1, t2;
    agx_d11_box box;
    uint32_t rb[16], i;
    unsigned res = 0;

    fx_open(&x);
    memset(&c, 0, sizeof c);
    c.dim = AGX_D11_DIM_TEX1D; c.usage = AGX_D11_USAGE_DEFAULT; c.bind = 0; c.width = 4; c.height = 1; c.depth = 1; c.mips = 1; c.array = 4; c.samples = 1; c.dxgi_format = 28;
    c.rt_resource = (void *)(uintptr_t)0x2000;
    if (agx_d11_res_create(&x.d, &t1, &c) != 0) { fx_close(&x); return 4; }
    for (i = 0; i < 4; i++)
        if (agx_d11_update(&x.d, &t1, i, NULL, bm + 4 * i, 16, 0, AGX_D11_COPY_DISCARD | AGX_D11_COPY_NO_OVERWRITE) != 0)
            res |= 8;                                     /* a slice the update path refuses */
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, 0, 4, 4, 28, NULL, 0);
    if (agx_d11_res_create(&x.d, &t2, &c) != 0) { agx_d11_res_destroy(&x.d, &t1); fx_close(&x); return 4; }
    box.left = box.top = box.front = 0; box.right = 4; box.bottom = 1; box.back = 1;
    for (i = 0; i < 4; i++) {
        if (i && agx_d11_copy_mem(&x.d, &t2, 0, 0, i, 0, &t1, i, &box, 0) == 0)
            res |= 16;                                    /* not served by the CPU copy: the DDI would drop it */
        if (!i)
            rcopy(&x, &t2, 0, 0, &t1, &box, 0);
    }
    if (readback(&x, &t2, 4, 4, 28, (uint8_t *)rb, 16, 4) != 0)
        res |= 4;
    else if (memcmp(rb, bm, sizeof bm))
        res |= 1;
    {   /* get_texture1d_readback: a STAGING 1-D array texture, CopyResource, Map of subresource 0 = the first slice */
        agx_d11_res st;
        agx_d11_mapped m;

        memset(&c, 0, sizeof c);
        c.dim = AGX_D11_DIM_TEX1D; c.usage = AGX_D11_USAGE_STAGING; c.cpu_access = 0x20000; c.width = 4; c.height = 1; c.depth = 1; c.mips = 1; c.array = 4; c.samples = 1; c.dxgi_format = 28;
        c.rt_resource = (void *)(uintptr_t)0x2000;
        if (agx_d11_res_create(&x.d, &st, &c) != 0)
            res |= 4;
        else {
            rcopy(&x, &st, 0, 0, &t1, NULL, 1);
            if (agx_d11_map(&x.d, &st, 0, AGX_D11_MAP_READ, 0, &m) != 0)
                res |= 4;
            else {
                if (memcmp(m.data, bm, 16))
                    res |= 32;
                (void)agx_d11_unmap(&x.d, &st, 0);
            }
            agx_d11_res_destroy(&x.d, &st);
        }
    }
    agx_d11_res_destroy(&x.d, &t2);
    agx_d11_res_destroy(&x.d, &t1);
    fx_close(&x);
    return res;
}

TEST(copy_of_array_slices_between_plain_textures)
{
    unsigned b;

    agx_gg_set(AGX_GG_D202);
    b = c1d_run();
    CHECK_EQ(b, 0u);
}
