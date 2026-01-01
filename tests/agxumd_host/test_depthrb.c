// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DEPTHRB: the CPU readback of depth(-stencil) textures (run_readback).  Hypothesis proven here on planes CAPTURED from macOS (the post-pass dumps of the replay sets, tests/agxumd_host/data/depthrb):
 * the compressed depth plane is the lossless colour scheme of a 4-byte target (agx_fbc DEPTH32F = R32F), D16 that of a 2-byte target (R16U), the stencil plane that of a 1-byte target (STENCIL8).
 * Evidence and the plane list */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_submit_abi.h"
#include "agxumd_front.h"
#include "agxumd_gen1.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_scene.h"
#include "agx_fbc.h"

#define W 64u
#define H 64u

static uint8_t *slurp(const char *name, size_t want)
{
    char p[256];
    FILE *f;
    uint8_t *b;

    snprintf(p, sizeof p, "data/depthrb/%s", name);
    f = fopen(p, "rb");
    if (!f) {
        snprintf(p, sizeof p, "tests/agxumd_host/data/depthrb/%s", name);
        f = fopen(p, "rb");
    }
    if (!f)
        return NULL;
    b = malloc(want);
    if (fread(b, 1, want, f) != want) {
        free(b);
        b = NULL;
    }
    fclose(f);
    return b;
}

static float fl(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

/* decode one captured plane with the colour codec: 0 on success with the codec's own unknown-record count 0 */
static int decode(const uint8_t *plane, unsigned fmt, uint8_t *out)
{
    struct agx_fbc_surf s;
    struct agx_fbc_stats st = { 0 };

    if (agx_fbc_layout(&s, W, H, fmt, 1, 1) != AGX_OK)
        return -1;
    if (agx_fbc_decode(&s, plane, s.data_bytes, plane + s.data_bytes, s.tag_bytes, out, (size_t)W * H * agx_fbc_bpp(fmt), &st) != AGX_OK || st.unknown)
        return -1;
    return 0;
}

/* captured planes: the values the scene's clear and triangles give (r_dep_d32: clear 1.0, triangles at z 0.2 and 0.6) */
TEST(captured_depth_planes_decode_with_the_colour_codec)
{
    uint8_t *d32 = slurp("r_dep_d32.plane", 16512), *d16 = slurp("r_dep_d16.plane", 8320), *only = slurp("r2_t_depthonly.plane", 16512), *clr = slurp("r_st_repl_ne.plane", 16512);
    uint8_t *s8 = slurp("r3_s8_only.plane", 4224), *sinc = slurp("r3_st_inc_store.stencil", 4224);
    float *f32 = malloc(W * H * 4), *fo = malloc(W * H * 4), *fc = malloc(W * H * 4);
    uint16_t *u16 = malloc(W * H * 2);
    uint8_t *st8 = malloc(W * H), *sti = malloc(W * H);
    unsigned n1 = 0, n2 = 0, n6 = 0, i, bad16 = 0, n0 = 0, nh = 0, nc = 0, ns1 = 0, nsi = 0, cov = 0;

    if (!d32 || !d16 || !only || !clr || !s8 || !sinc) { agx_skip("data/depthrb planes missing"); return; }
    CHECK_EQ(decode(d32, AGX_FBC_DEPTH32F, (uint8_t *)f32), 0);
    CHECK_EQ(decode(d16, AGX_FBC_R16U, (uint8_t *)u16), 0);
    CHECK_EQ(decode(only, AGX_FBC_DEPTH32F, (uint8_t *)fo), 0);
    CHECK_EQ(decode(clr, AGX_FBC_DEPTH32F, (uint8_t *)fc), 0);
    CHECK_EQ(decode(s8, AGX_FBC_STENCIL8, st8), 0);
    CHECK_EQ(decode(sinc, AGX_FBC_STENCIL8, sti), 0);
    for (i = 0; i < W * H; i++) {
        n1 += f32[i] == 1.0f; n2 += f32[i] == 0.2f; n6 += f32[i] == 0.6f;
        bad16 += u16[i] != (uint16_t)floorf(f32[i] * 65535.0f + 0.5f);          /* the same scene in D16: unorm of the D32 value, texel for texel */
        nh += fo[i] == 0.5f; n0 += fo[i] == 1.0f; nc += fc[i] == 1.0f;
        ns1 += st8[i] == 1; nsi += sti[i] == 1;
        cov += (st8[i] == 1) != (f32[i] == 0.2f);                                   /* the stencil-only scene r3_s8_only draws the 0.2 triangle's coverage */
    }
    CHECK_EQ(n1, 2667); CHECK_EQ(n2, 875); CHECK_EQ(n6, 554);
    CHECK_EQ(bad16, 0);
    CHECK_EQ(n0, 2744); CHECK_EQ(nh, 1352);
    CHECK_EQ(nc, W * H);                                                              /* a cleared plane: the clear value everywhere */
    CHECK_EQ(ns1, 875); CHECK_EQ(nsi, 875); CHECK_EQ(cov, 0);
    CHECK_EQ(f32[0], 1.0f); CHECK_EQ(f32[32 * W + 24], 0.2f); CHECK_EQ(f32[40 * W + 20], 0.2f);
    free(d32); free(d16); free(only); free(clr); free(s8); free(sinc); free(f32); free(fo); free(fc); free(u16); free(st8); free(sti);
}

static void on_err(void *u, int e) { (void)u; (void)e; }

struct rbenv { agx_kmt *k; agx_front *f; agx_kmt_alloc src, dst; uint32_t pitch; };

static void env_open(struct rbenv *e, uint32_t fmt, const uint8_t *depth, const uint8_t *stencil, uint32_t pitch)
{
    agx_front_config cfg;
    agx_gen1_zls zl;
    void *cpu = NULL;

    memset(e, 0, sizeof *e);
    e->pitch = pitch;
    CHECK_EQ(agx_gen1_zls_size(fmt, W, H, &zl), 0);
    e->k = agx_kmt_fake_open();
    CHECK_EQ(agx_kmt_alloc_buffer(e->k, zl.alloc, AGX_ALLOC_KIND_TARGET, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &e->src), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(e->k, (size_t)pitch * H + 64, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &e->dst), 0);
    CHECK_EQ(agx_kmt_lock(e->k, &e->src, &cpu), 0);
    memset(cpu, 0, zl.alloc);
    memcpy(cpu, depth, zl.depth_data + zl.depth_tag);
    if (stencil)
        memcpy((uint8_t *)cpu + zl.stencil_off, stencil, zl.stencil_data + zl.stencil_tag);
    CHECK_EQ(agx_kmt_unlock(e->k, &e->src), 0);
    memset(&cfg, 0, sizeof cfg);
    e->f = agx_front_create(e->k, &cfg);
    CHECK(e->f != NULL);
    CHECK_EQ(agx_front_mem_register(e->f, &e->src), 0);
    CHECK_EQ(agx_front_mem_register(e->f, &e->dst), 0);
}

static void env_close(struct rbenv *e)
{
    agx_front_destroy(e->f);
    agx_kmt_free(e->k, &e->src);
    agx_kmt_free(e->k, &e->dst);
    agx_kmt_close(e->k);
}

/* one readback op; returns the front's readbacks_done delta (0 = refused) */
static unsigned run_rb(struct rbenv *e, uint32_t src_fmt, uint32_t sub, uint32_t dst_fmt, const int32_t *box)
{
    agx_flist fl;
    agx_copy_readback c;
    agx_flist *lists[1] = { &fl };
    uint64_t fence = 0;
    unsigned before = agx_front_readbacks_done(e->f);

    agx_flist_init(&fl, e->f, on_err, NULL);
    memset(&c, 0, sizeof c);
    c.src_resource_id = 1; c.dst_resource_id = 2; c.src_va = e->src.gpu_va; c.src_layout = AGX_LAYOUT_COMPRESSED;
    c.src_width = W; c.src_height = H; c.src_format = src_fmt; c.src_subresource = sub;
    c.dst_va = e->dst.gpu_va + 64; c.dst_row_pitch = e->pitch; c.dst_format = dst_fmt;
    if (box) {
        c.has_box = 1;
        memcpy(c.box, box, sizeof c.box);
    }
    agx_flist_copy_readback(&fl, &c);
    CHECK_EQ(agx_flist_close(&fl), 0);
    (void)agx_front_execute(e->f, NULL, lists, 1, &fence);
    agx_flist_free(&fl);
    return agx_front_readbacks_done(e->f) - before;
}

static const uint8_t *rows(struct rbenv *e, void **hold)
{
    CHECK_EQ(agx_kmt_lock(e->k, &e->dst, hold), 0);
    return (const uint8_t *)*hold + 64;
}

static void rows_done(struct rbenv *e) { CHECK_EQ(agx_kmt_unlock(e->k, &e->dst), 0); }

static uint32_t u24(float f)
{
    double d = f > 0.0f ? (f < 1.0f ? (double)f : 1.0) : 0.0;

    return (uint32_t)(d * 16777215.0 + 0.5);
}

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

TEST(d32_readback_gives_the_captured_depth_and_a_cleared_plane_its_clear_value)
{
    uint8_t *d32 = slurp("r_dep_d32.plane", 16512), *clr = slurp("r_st_repl_ne.plane", 16512);
    static const uint32_t dst[] = { AGX_DXGI_D32_FLOAT, 39u, 41u };
    struct rbenv e;
    void *hold;
    const uint8_t *r;
    uint32_t x, y;
    int32_t box[6] = { 5, 3, 0, 40, 50, 1 };

    if (!d32 || !clr) { agx_skip("data/depthrb planes missing"); return; }
    for (unsigned i = 0; i < 3; i++) {
        env_open(&e, AGX_DXGI_D32_FLOAT, d32, NULL, W * 4);
        CHECK_EQ(run_rb(&e, AGX_DXGI_D32_FLOAT, 0, dst[i], NULL), 1);
        r = rows(&e, &hold);
        for (y = 0; y < H; y++)
            for (x = 0; x < W; x++) {
                float got = fl(rd32(r + y * W * 4 + x * 4));

                if (x == 24 && y == 32) CHECK_EQ(got, 0.2f);
                if (x == 0 && y == 0) CHECK_EQ(got, 1.0f);
                if (x == 63 && y == 63) CHECK_EQ(got, 1.0f);
            }
        rows_done(&e);
        env_close(&e);
    }
    env_open(&e, AGX_DXGI_D32_FLOAT, clr, NULL, W * 4);
    CHECK_EQ(run_rb(&e, AGX_DXGI_D32_FLOAT, 0, AGX_DXGI_D32_FLOAT, NULL), 1);
    r = rows(&e, &hold);
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++)
            CHECK_EQ(rd32(r + y * W * 4 + x * 4), 0x3f800000u);
    rows_done(&e);
    env_close(&e);
    env_open(&e, AGX_DXGI_D32_FLOAT, d32, NULL, W * 4);                 /* a box: rows of the box only */
    CHECK_EQ(run_rb(&e, AGX_DXGI_D32_FLOAT, 0, AGX_DXGI_D32_FLOAT, box), 1);
    r = rows(&e, &hold);
    CHECK_EQ(fl(rd32(r + 0)), 1.0f);                                      /* box (5,3): the capture's (5,3) is the clear value */
    CHECK_EQ(fl(rd32(r + (32 - 3) * W * 4 + (24 - 5) * 4)), 0.2f);
    rows_done(&e);
    env_close(&e);
    free(d32); free(clr);
}

TEST(d16_readback_gives_the_unorm_words_of_the_capture)
{
    uint8_t *d16 = slurp("r_dep_d16.plane", 8320);
    struct rbenv e;
    void *hold;
    const uint8_t *r;

    if (!d16) { agx_skip("data/depthrb planes missing"); return; }
    env_open(&e, AGX_DXGI_D16_UNORM, d16, NULL, W * 2);
    CHECK_EQ(run_rb(&e, AGX_DXGI_D16_UNORM, 0, 56u, NULL), 1);
    r = rows(&e, &hold);
    CHECK_EQ(r[0] | r[1] << 8, 65535);
    CHECK_EQ(r[(32 * W + 24) * 2] | r[(32 * W + 24) * 2 + 1] << 8, 13107);   /* 0.2 * 65535 */
    rows_done(&e);
    env_close(&e);
    free(d16);
}

/* D24S8 / D32S8X24: depth plane of r_dep_d32, stencil plane of r3_st_inc_store (both 64x64 scenes of the same triangle) */
TEST(packed_depth_stencil_texels_and_the_d3d12_planes)
{
    uint8_t *d32 = slurp("r_dep_d32.plane", 16512), *sinc = slurp("r3_st_inc_store.stencil", 4224);
    struct rbenv e;
    void *hold;
    const uint8_t *r;
    const uint32_t i0 = 0, i1 = 32 * W + 24, i2 = 7 * W + 38;          /* clear / 0.2 triangle / 0.6 triangle (first texel of it) */
    const float fv[3] = { 1.0f, 0.2f, 0.6f };
    const uint32_t ix[3] = { i0, i1, i2 };
    uint32_t k;

    if (!d32 || !sinc) { agx_skip("data/depthrb planes missing"); return; }
    /* D24_UNORM_S8_UINT: the D3D11 texel, unorm24 | stencil << 24 */
    env_open(&e, AGX_DXGI_D24_UNORM_S8_UINT, d32, sinc, W * 4);
    CHECK_EQ(run_rb(&e, AGX_DXGI_D24_UNORM_S8_UINT, 0, AGX_DXGI_D24_UNORM_S8_UINT, NULL), 1);
    r = rows(&e, &hold);
    CHECK_EQ(rd32(r), 0x00ffffffu);                                      /* depth 1.0 -> 0xffffff, stencil 0 */
    CHECK_EQ(rd32(r + i1 * 4), u24(0.2f) | 1u << 24);                  /* 0.2 -> round(0.2 * 16777215) = 3355443, stencil 1 */
    CHECK_EQ(rd32(r + i1 * 4) & 0xffffffu, 3355443u);
    for (k = 0; k < 3; k++)
        CHECK_EQ(rd32(r + ix[k] * 4) & 0xffffffu, u24(fv[k]));
    rows_done(&e);
    CHECK_EQ(run_rb(&e, AGX_DXGI_D24_UNORM_S8_UINT, 0, 46u, NULL), 1);   /* R24_UNORM_X8_TYPELESS: depth only */
    r = rows(&e, &hold);
    CHECK_EQ(rd32(r + i1 * 4), u24(0.2f));
    rows_done(&e);
    CHECK_EQ(run_rb(&e, AGX_DXGI_D24_UNORM_S8_UINT, 1, 47u, NULL), 1);   /* X24_TYPELESS_G8_UINT: stencil in the top byte */
    r = rows(&e, &hold);
    CHECK_EQ(rd32(r + i1 * 4), 1u << 24);
    CHECK_EQ(rd32(r), 0u);
    rows_done(&e);
    env_close(&e);
    /* D32_FLOAT_S8X24_UINT: 8-byte texel, float depth + stencil byte at +4 */
    env_open(&e, AGX_DXGI_D32_FLOAT_S8X24, d32, sinc, W * 8);
    CHECK_EQ(run_rb(&e, AGX_DXGI_D32_FLOAT_S8X24, 0, AGX_DXGI_D32_FLOAT_S8X24, NULL), 1);
    r = rows(&e, &hold);
    CHECK_EQ(fl(rd32(r + i1 * 8)), 0.2f);
    CHECK_EQ(r[i1 * 8 + 4], 1);
    CHECK_EQ(r[i1 * 8 + 5] | r[i1 * 8 + 6] | r[i1 * 8 + 7], 0);
    CHECK_EQ(fl(rd32(r)), 1.0f);
    CHECK_EQ(r[4], 0);
    rows_done(&e);
    CHECK_EQ(run_rb(&e, AGX_DXGI_D32_FLOAT_S8X24, 1, 22u, NULL), 1);   /* X32_TYPELESS_G8X24_UINT */
    r = rows(&e, &hold);
    CHECK_EQ(r[i1 * 8 + 4], 1);
    CHECK_EQ(rd32(r + i1 * 8), 0u);
    rows_done(&e);
    env_close(&e);
    env_open(&e, AGX_DXGI_D32_FLOAT_S8X24, d32, sinc, W);
    CHECK_EQ(run_rb(&e, AGX_DXGI_D32_FLOAT_S8X24, 1, 61u, NULL), 1);   /* R8_UNORM: the stencil plane as a byte image */
    r = rows(&e, &hold);
    CHECK_EQ(r[i1], 1);
    CHECK_EQ(r[0], 0);
    rows_done(&e);
    CHECK_EQ(run_rb(&e, AGX_DXGI_D32_FLOAT_S8X24, 0, 21u, NULL), 0);   /* R32_FLOAT_X8X24_TYPELESS needs 4 bytes per texel: this pitch (64) is too small, refused */
    env_close(&e);
    free(d32); free(sinc);
}

TEST(unknown_depth_shapes_are_refused_with_the_reason)
{
    uint8_t *d32 = slurp("r_dep_d32.plane", 16512);
    struct rbenv e;

    if (!d32) { agx_skip("data/depthrb planes missing"); return; }
    env_open(&e, AGX_DXGI_D32_FLOAT, d32, NULL, W * 8);
    CHECK_EQ(run_rb(&e, AGX_DXGI_D32_FLOAT, 1, 61u, NULL), 0);          /* a depth-only texture has no plane 1 */
    CHECK_EQ(run_rb(&e, AGX_DXGI_D32_FLOAT, 2, AGX_DXGI_D32_FLOAT, NULL), 0);
    CHECK_EQ(run_rb(&e, AGX_DXGI_D32_FLOAT, 0, AGX_DXGI_D16_UNORM, NULL), 0);   /* another footprint format */
    CHECK_EQ(run_rb(&e, AGX_DXGI_D32_FLOAT, 0, AGX_DXGI_D24_UNORM_S8_UINT, NULL), 0);
    CHECK_EQ(run_rb(&e, 41u + 100u, 0, 41u + 100u, NULL), 0);                      /* not a render-target or depth format */
    CHECK_EQ(agx_front_readbacks_done(e.f), 0);
    CHECK_EQ(run_rb(&e, AGX_DXGI_D32_FLOAT, 0, AGX_DXGI_D32_FLOAT, NULL), 1);   /* the right shape still reads */
    env_close(&e);
    free(d32);
}
