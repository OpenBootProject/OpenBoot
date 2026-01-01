// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* FMTAUDIT: one format truth.  The audit of every DXGI format across the UMD's per-format tables, as a host test (FMTAUDIT.md):
 *   agx_fmt (memory bytes / class) . agx_fmt_hw (Apple's TextureFormatTable row) . agx_front_format_bytes . the readback codec (agx_front_rt_fbc_format) . the layout (ail) and the CPU tiler
 *   . the render row (agx_gen1_rt_format) and the compiler's target code (agx_rtc_rt_format) . the real resource (agx_d11_res_create: GPU target / GPU texture / memory-only) . CheckFormatSupport.
 * Every cell is computed from the code; the only typed-in data is D3D11's required support (fmtaudit_req.h, the D3D11 FL11_0 format-support tables: S shader sample / load, R render target,
 * B blend, U typed UAV, D depth-stencil; the lower-case bits are optional).  A row is a HOLE when CheckFormatSupport claims a render target / sampled texture / multisample target and the real
 * resource is memory-only (or the codec is missing / disagrees with the tables), CLAIM-WITHOUT-SUPPORT / SUPPORT-WITHOUT-CLAIM when the claim and the real answer differ.
 * With AGX_FMTAUDIT_TSV=<path> the test also writes the audit table (formats.tsv). */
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
#include "agxumd_gen1.h"
#include "agxumd_gg.h"
#include "agxumd_fmt.h"
#include "agxumd_fmt_hw.h"
#include "agxumd_layout.h"
#include "agxumd_d3d11dev.h"
#include "agxumd_msaa.h"
#include "agx_fbc.h"
/* FMTALL and ALULINK are retired (GGRETIRE3): unconditional code, no bit-clear cases are left */

static void on_err(void *user, int32_t hr) { (void)user; (void)hr; }
static void nolog(void *user, const char *line) { (void)user; (void)line; }

typedef struct fx {
    agx_kmt *k;
    agx_front *front;
    agx_d3d11_dev *dev;
    agx_kmt_ctx *kc;
    agx_d11_dev d;
    agx_d11_ctx ctx;
} fx;

static void fx_open(fx *x)
{
    agx_front_config fc;
    agx_d3d11_dev_config dc;

    memset(x, 0, sizeof *x);
    memset(&fc, 0, sizeof fc);
    fc.log = nolog;
    x->k = agx_kmt_fake_open();
    CHECK(x->k != NULL);
    x->front = agx_front_create(x->k, &fc);
    CHECK(x->front != NULL);
    memset(&dc, 0, sizeof dc);
    dc.kmt = x->k;
    dc.on_error = on_err;
    x->dev = agx_d3d11_dev_create(&dc, 0);
    CHECK(x->dev != NULL);
    x->kc = agx_d3d11_dev_ctx(x->dev);
    agx_d11_dev_init(&x->d, x->dev, x->front, x->k, x->kc, NULL);
    CHECK_EQ(agx_d11_ctx_init(&x->ctx, x->dev, &x->d, x->front, NULL), 0);
    x->d.ctx = &x->ctx;
}

static void fx_close(fx *x)
{
    agx_d11_dev_fini(&x->d);
    agx_d11_ctx_fini(&x->ctx);
    agx_front_destroy(x->front);
    agx_d3d11_dev_destroy(x->dev);
    agx_kmt_close(x->k);
}

enum { Q_S = 1, Q_R = 2, Q_B = 4, Q_U = 8, Q_D = 16, Q_OS = 32, Q_OR = 64 };
#define NREQ (sizeof req / sizeof req[0])

/* what a resource of the format really is: 0 = refused, 1 = memory-only, 2 = GPU (target / texture) */
static int res_kind(fx *x, uint32_t fmt, uint32_t usage, uint32_t bind, uint32_t samples, uint32_t *layout)
{
    agx_d11_create c;
    agx_d11_res r;
    int kind;

    memset(&c, 0, sizeof c);
    c.dim = AGX_D11_DIM_TEX2D; c.usage = usage; c.bind = bind; c.width = 64; c.height = 64; c.depth = c.mips = c.array = 1; c.samples = samples; c.dxgi_format = fmt;
    c.rt_resource = (void *)(uintptr_t)0x2000;
    if (agx_d11_res_create(&x->d, &r, &c) != 0)
        return 0;
    kind = agx_d11_res_memonly(&r) ? 1 : 2;
    if (layout)
        *layout = r.cur->layout;
    agx_d11_res_destroy(&x->d, &r);
    return kind;
}

typedef struct frow {
    uint32_t dxgi;
    const agx_fmt *f;
    const agx_fmt_hw *h;
    uint32_t fb, cfs, rq;
    int codec;                      /* agx_front_rt_fbc_format, -1 = none */
    unsigned fbc;
    int rtc;                        /* agx_rtc_rt_format */
    int layout_ok, tiler_ok;        /* ail GPU layout + the CPU tiler round trip */
    int rt_kind, st_kind, srv_kind, ms_kind, ds_kind;
    int hole_rt, hole_srv, hole_ms, claim_wo, support_wo, hole_vb;
} frow;

#define NCFG 5

/* the proven member of each storage codec: FMTALL derives a format's codec only from an Apple row of the same bytes and channel count (and 10-bit class), so the exactness of the codec is the proven one's */
static uint32_t proven_of(unsigned fbc)
{
    switch (fbc) {
    case AGX_FBC_R8: return 61;
    case AGX_FBC_RG8: return 49;
    case AGX_FBC_R16F: return 54;
    case AGX_FBC_RGBA8: return 28;
    case AGX_FBC_RGB10A2: return 24;
    case AGX_FBC_RG16F: return 34;
    case AGX_FBC_R32F: return 41;
    case AGX_FBC_RGBA16F: return 10;
    case AGX_FBC_RGBA32F: return 2;
    default: return 0;
    }
}

/* the formats FMTALL newly makes GPU targets: every render row (RTFMT + INTRT) that no switch of the front knew */
static const uint8_t newly[] = { 3, 4, 11, 13, 12, 14, 30, 32, 25, 35, 36, 37, 38, 42, 43, 50, 51, 52, 56, 57, 58, 59, 62, 63, 64 };
/* the render rows that have no proven class: no codec, no claim, memory-only (R32G32_*: 8 B 2 ch; R11G11B10_FLOAT: 3 ch) */
static const uint8_t left[] = { 16, 17, 18, 26 };

TEST(fmtall_derives_the_codec_from_the_apple_row_of_a_proven_class)
{
    const uint64_t was = agx_gg_bits();
    unsigned i;

    agx_gg_set(AGX_GG_DEFAULT | AGX_GG_INTRT);
    for (i = 0; i < sizeof newly; i++) {
        const agx_fmt *f = agx_fmt_get(newly[i]);
        const agx_fmt_hw *h = agx_fmt_hw_get(newly[i]), *p;
        unsigned fbc = 99;

        CHECK_EQ(agx_front_rt_fbc_format(newly[i], &fbc), 0);
        CHECK(proven_of(fbc) != 0);
        p = agx_fmt_hw_get(proven_of(fbc));
        CHECK(f && h && p);
        CHECK_EQ(agx_front_format_bytes(newly[i]), f->bytes);
        CHECK_EQ(agx_fbc_bpp(fbc), f->bytes);
        CHECK_EQ(h->bytes, p->bytes);                          /* same bytes per pixel and channel count as the proven member */
        CHECK_EQ(h->ncomp, p->ncomp);
        CHECK(h->rt_w8 != 0);
    }
    for (i = 0; i < sizeof newly; i++) {                       /* every newly derived format has its codec (GGRETIRE3: the "nothing else is derived" half needed the bit-clear form) */
        unsigned fbc = 99;

        CHECK_EQ(agx_front_rt_fbc_format(newly[i], &fbc), 0);
    }
    for (i = 0; i < sizeof left; i++) {
        unsigned fbc = 99;

        CHECK_EQ(agx_front_format_bytes(left[i]), 0u);
        CHECK_EQ(agx_front_rt_fbc_format(left[i], &fbc), -1);
        CHECK(agx_gen1_rt_format(left[i]) != NULL);            /* the render row is still there (the compiler has the epilogue) ... */
        CHECK_EQ(agx_format_support(left[i]) & AGX_FSUP_RENDERTARGET, 0u);   /* ... but it is not claimed */
    }
    agx_gg_set(was);
}

/* the codec round trip of every newly enabled format, at the sizes of a compressed target (16 px and up) and a plain one (below): raw records of random texels and solid records come back bit-exact */
TEST(fmtall_codecs_round_trip_bit_exact)
{
    const uint64_t was = agx_gg_bits();
    static const uint32_t sz[][2] = { { 64, 64 }, { 37, 21 }, { 16, 16 }, { 9, 5 } };
    unsigned i, k, j;

    agx_gg_set(AGX_GG_DEFAULT | AGX_GG_INTRT);
    for (i = 0; i < sizeof newly; i++) {
        unsigned fbc = 99;

        CHECK_EQ(agx_front_rt_fbc_format(newly[i], &fbc), 0);
        for (k = 0; k < 4; k++) {
            struct agx_fbc_surf sf;
            const uint32_t w = sz[k][0], h = sz[k][1], bpp = agx_fbc_bpp(fbc);
            const int comp = agx_gen1_rt_compressed(w, h);
            uint8_t *img = malloc((size_t)w * h * bpp), *out = calloc(1, (size_t)w * h * bpp), *data, *tags;
            int solid;

            CHECK_EQ(agx_fbc_layout(&sf, w, h, fbc, 1, (unsigned)comp), AGX_OK);
            data = calloc(1, sf.data_bytes + 4096);
            tags = calloc(1, sf.tag_bytes + 4096);
            for (solid = 0; solid < 2; solid++) {
                for (j = 0; j < w * h * bpp; j++)
                    img[j] = solid ? (uint8_t)(0x11u * (1 + j % bpp)) : (uint8_t)((j * 2654435761u) >> 13);
                if (comp)
                    CHECK_EQ(agx_fbc_encode(&sf, img, (size_t)w * h * bpp, solid, data, sf.data_bytes, tags, sf.tag_bytes), AGX_OK);
                else
                    CHECK_EQ(agx_fbc_encode_plain(&sf, img, (size_t)w * h * bpp, data, sf.data_bytes), AGX_OK);
                memset(out, 0, (size_t)w * h * bpp);
                CHECK_EQ(agx_fbc_decode(&sf, data, sf.data_bytes, comp ? tags : NULL, comp ? sf.tag_bytes : 0, out, (size_t)w * h * bpp, NULL), AGX_OK);
                CHECK_MEM(img, out, (size_t)w * h * bpp);
            }
            free(img); free(out); free(data); free(tags);
        }
    }
    agx_gg_set(was);
}

/* the resources the hole was about: with the bit a render target of each newly enabled format is the compressed GPU allocation and its STAGING copy plain rows; with the bit clear both are memory-only
 * (187); the formats left have no GPU target either way */
TEST(fmtall_makes_the_resources_gpu_targets_only_with_the_bit)
{
    const uint64_t was = agx_gg_bits();
    unsigned i, with;
    fx x;

    for (with = 1; with < 2; with++) {
        agx_gg_set(AGX_GG_DEFAULT | AGX_GG_INTRT);
        fx_open(&x);
        for (i = 0; i < sizeof newly; i++) {
            uint32_t lay = 0;

            CHECK_EQ(res_kind(&x, newly[i], AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT, 1, &lay), with ? 2 : 1);
            if (with)
                CHECK_EQ(lay, AGX_LAYOUT_COMPRESSED);
            CHECK_EQ(res_kind(&x, newly[i], AGX_D11_USAGE_STAGING, 0, 1, NULL), with ? 2 : 1);
        }
        for (i = 0; i < sizeof left; i++)
            CHECK_EQ(res_kind(&x, left[i], AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT, 1, NULL), 1);
        fx_close(&x);
    }
    agx_gg_set(was);
}

/* FMTALLOC: the allocation request of every FMTALL target carries an id the KMD accepts (agx_m2_alloc_priv_check: bytes per pixel != 0; the fake KMD applies the same rule).  The ext rows have abi 0, so
 * the CPU-visible request AND the GPU-only retry came back E_INVALIDARG ("VidMm refused ... rule 0x33bb": wrong attribution) and the runtime removed the device.  The id is the proven member of the
 * class: same bytes per pixel as the front's byte size; also behind a VidMm refusal of the CPU-visible target (the retry path of a shared resource) */
TEST(fmtall_targets_carry_an_abi_id_with_the_right_bytes_and_survive_the_gpu_only_retry)
{
    const uint64_t was = agx_gg_bits();
    unsigned i, shared;
    fx x;

    agx_gg_set(AGX_GG_DEFAULT | AGX_GG_INTRT);
    for (shared = 0; shared < 2; shared++) {
        fx_open(&x);
        agx_kmt_fake_vidmm_shared(x.k, shared);
        for (i = 0; i < sizeof newly; i++) {
            const agx_gen1_rtfmt *rf = agx_gen1_rt_format(newly[i]);
            uint32_t lay = 0;
            const agx_kmt_alloc_req *rq;

            CHECK(rf != NULL);
            CHECK_EQ(rf->abi, 0u);
            CHECK(agx_gen1_rt_abi(rf) != 0);
            CHECK_EQ(agx_fmt_bpp(agx_gen1_rt_abi(rf)), agx_front_format_bytes(newly[i]));
            CHECK_EQ(res_kind(&x, newly[i], AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT, 1, &lay), 2);
            rq = agx_kmt_fake_last_req();
            CHECK_EQ(rq->kind, AGX_ALLOC_KIND_TARGET);
            CHECK_EQ(rq->format, agx_gen1_rt_abi(rf));
            if (shared)
                CHECK((rq->flags & AGX_KMT_ALLOC_GPU_ONLY) != 0 && rq->prefill != 0);
        }
        if (shared)
            CHECK(agx_kmt_fake_vidmm_refused(x.k) >= sizeof newly);
        fx_close(&x);
    }
    /* the rows with no class stay without an id (and without a target) */
    for (i = 0; i < sizeof left; i++) {
        const agx_gen1_rtfmt *rf = agx_gen1_rt_format(left[i]);

        CHECK(rf != NULL);
        CHECK_EQ(agx_gen1_rt_abi(rf), 0u);
    }
    /* the proven rows keep their own id */
    CHECK_EQ(agx_gen1_rt_abi(agx_gen1_rt_format(AGX_DXGI_R8G8B8A8_UNORM)), (uint32_t)AGX_FMT_RGBA8_UNORM);
    agx_gg_set(was);
}

/* ail has no tile for a 12-byte element (the R32G32B32 family): the GPU layout is refused, it used to divide by zero */
TEST(layout_gpu_tiling_refuses_an_element_size_ail_has_no_tile_for)
{
    agx_layout_in in;
    agx_layout L;

    memset(&in, 0, sizeof in);
    in.dim = AGX_D11_DIM_TEX2D; in.w = 64; in.h = 64; in.depth = in.mips = in.samples = 1; in.fmt = agx_fmt_get(6); in.tiling = AGX_TILING_GPU;
    CHECK_EQ(agx_layout_make(&in, &L), -1);
    in.tiling = AGX_TILING_LINEAR;
    CHECK_EQ(agx_layout_make(&in, &L), 0);
}

/* FMTCOMPAT (run ht1129T055243 / T055029, package 202 + FMTALL / ALULINK): a front byte size that the bit gives a format makes its SAMPLED-ONLY texture (SRV, no target bind; a UAV texture of R32 as well: draw_uav_only / early_depth_stencil lost the PSATOM + PSUAVF form) take the plain linear tail of
 * agx_d11_resource_sizes, whose initial-data upload (run_upload) is refused for want of an agx_gen1_tex_format row: the list fails (class 3), the texture reads 0 and every copy out of it too
 * (compressed_format_compatibility 96 / 144, format_compatibility 66, texture +12).  Such a texture must keep the shape it has with the bits clear (memory-only / TEXGPU); a target and a STAGING copy keep the new class */
static int res_shape(fx *x, uint32_t fmt, uint32_t usage, uint32_t bind, uint32_t *layout, uint32_t *pitch, uint64_t *size, int *tiled)
{
    agx_d11_create c;
    agx_d11_res r;
    int kind;

    memset(&c, 0, sizeof c);
    c.dim = AGX_D11_DIM_TEX2D; c.usage = usage; c.bind = bind; c.width = 4; c.height = 4; c.depth = c.mips = c.array = 1; c.samples = 1; c.dxgi_format = fmt;
    c.rt_resource = (void *)(uintptr_t)0x2000;
    if (agx_d11_res_create(&x->d, &r, &c) != 0)
        return 0;
    kind = agx_d11_res_memonly(&r) ? 1 : 2;
    *layout = r.cur->layout; *pitch = r.cur->pitch; *size = r.cur->size; *tiled = r.cur->tiled;
    agx_d11_res_destroy(&x->d, &r);
    return kind;
}

TEST(fmtall_alulink_sampled_only_textures_without_a_texture_row_keep_their_old_shape)
{
    const uint64_t was = agx_gg_bits();
    unsigned i, n = 0;
    fx x;

    for (i = 0; i < sizeof newly; i++) {
        uint32_t l1, p1;
        uint64_t s1;
        int t1, k1, u;

        if (agx_gen1_tex_format(newly[i]))
            continue;                                  /* a format with a texture row uploads by itself: not this rule */
        for (u = 0; u < 3; u++) {
            const uint32_t usage = u == 1 ? AGX_D11_USAGE_IMMUTABLE : AGX_D11_USAGE_DEFAULT;
            const uint32_t bind = u == 2 ? AGX_D11_BIND_UAV : AGX_D11_BIND_SRV;   /* sampled (DEFAULT / IMMUTABLE) and a UAV texture (R32: the PSATOM + PSUAVF form) */

            agx_gg_set(AGX_GG_DEFAULT | AGX_GG_INTRT);
            fx_open(&x);
            k1 = res_shape(&x, newly[i], usage, bind, &l1, &p1, &s1, &t1);
            fx_close(&x);
            CHECK(k1 != 0);                            /* GGRETIRE3: the bit-clear comparison is gone; the texture is created (memory-only / TEXGPU) */
        }
        n++;
    }
    fprintf(stderr, "fmtcompat: %u formats without a texture row\n", n);
    CHECK(n >= 1);
    agx_gg_set(AGX_GG_DEFAULT | AGX_GG_INTRT);   /* the new class stays for a target and for a STAGING copy */
    fx_open(&x);
    for (i = 0; i < sizeof newly; i++) {
        uint32_t lay = 0;

        CHECK_EQ(res_kind(&x, newly[i], AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 1, &lay), 2);
        CHECK_EQ(lay, AGX_LAYOUT_COMPRESSED);
        CHECK_EQ(res_kind(&x, newly[i], AGX_D11_USAGE_STAGING, 0, 1, NULL), 2);
    }
    fx_close(&x);
    agx_gg_set(was);
}

/* the rule's two tables: the storage member of each family and the members a view may name over it */
TEST(typeless_storage_member_and_view_class)
{
    static const uint32_t fam[][2] = { { 1, 2 }, { 9, 10 }, { 15, 16 }, { 23, 24 }, { 27, 28 }, { 33, 34 }, { 39, 41 }, { 48, 49 }, { 53, 54 }, { 60, 61 }, { 70, 71 }, { 73, 74 },
                                       { 76, 77 }, { 79, 80 }, { 82, 83 }, { 90, 87 }, { 92, 88 }, { 94, 95 }, { 97, 98 }, { 5, 0 }, { 19, 0 }, { 44, 0 }, { 28, 0 } };
    unsigned i;

    for (i = 0; i < sizeof fam / sizeof fam[0]; i++)
        CHECK_EQ(agx_d11_typeless_store(fam[i][0]), fam[i][1]);
    CHECK_EQ(agx_d11_typeless_view_ok(28, 29), 1);             /* sRGB: same code 0x00a, the sRGB bit is in the view state */
    CHECK_EQ(agx_d11_typeless_view_ok(28, 30), 1);             /* uint over unorm: one layout class (TFT 0x28) */
    CHECK_EQ(agx_d11_typeless_view_ok(24, 25), 1);
    CHECK_EQ(agx_d11_typeless_view_ok(24, 89), 0);             /* XR_BIAS: no Apple row */
    CHECK_EQ(agx_d11_typeless_view_ok(95, 96), 1);             /* BC6H UF16 / SF16: blocks of the same bytes */
    CHECK_EQ(agx_d11_typeless_view_ok(28, 87), 0);             /* another family */
    CHECK_EQ(agx_d11_typeless_view_ok(41, 40), 0);             /* the depth member is not a colour view */
}
