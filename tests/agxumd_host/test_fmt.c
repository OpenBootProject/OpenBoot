// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* a development stream: the evidence tables of the formats beyond 8 bits against the code (descriptor words, tile format words, tag fills, texture codes and swizzles of the capture corpus: see
 *  the size rules against the framebuffer codec, the readback decode of every render-target format and the block upload.
 * The Python parity of the passes is in test_gen1.c (parity_wide_*, parity_block_*). */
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
#include "agx3_rules_gen.h"
#include "agxumd_fmt.h"
#include "agxumd_gg.h"

/* I184: AGX_GG_DEFAULT now holds LISTDRAW / RTFMT / MRT (182's run); this group tests the tables of the mask 0x3d (package 183's default), so it pins it */

TEST(abi_ids_8_to_15_have_their_bytes_per_pixel)
{
    CHECK_EQ(agx_fmt_bpp(AGX_FMT_RGBA16_FLOAT), 8);
    CHECK_EQ(agx_fmt_bpp(AGX_FMT_RG16_FLOAT), 4);
    CHECK_EQ(agx_fmt_bpp(AGX_FMT_R16_FLOAT), 2);
    CHECK_EQ(agx_fmt_bpp(AGX_FMT_R32_FLOAT), 4);
    CHECK_EQ(agx_fmt_bpp(AGX_FMT_RGBA32_FLOAT), 16);
    CHECK_EQ(agx_fmt_bpp(AGX_FMT_RGB10A2_UNORM), 4);
    CHECK_EQ(agx_fmt_bpp(AGX_FMT_BGRA8_SRGB), 4);
    CHECK_EQ(agx_fmt_bpp(AGX_FMT_BGRX8_UNORM), 4);
    CHECK_EQ(agx_fmt_bpp(AGX_FMT_D32_FLOAT), 0);        /* depth stays a non-colour id */
    CHECK_EQ(agx_fmt_bpp(16), 0);
}

/* the size rule of the generator (agx_gen1_rt_size) against the framebuffer codec's layout, which decodes 265 of 267 captured textures: data plane and tag plane */
TEST(render_target_sizes_equal_the_codec_layout)
{
    static const uint32_t dx[] = { AGX_DXGI_R16G16B16A16_FLOAT, AGX_DXGI_R16G16_FLOAT, AGX_DXGI_R16_FLOAT, AGX_DXGI_R32_FLOAT, AGX_DXGI_R32G32B32A32_FLOAT, AGX_DXGI_R10G10B10A2_UNORM,
                                   AGX_DXGI_B8G8R8A8_UNORM_SRGB, AGX_DXGI_B8G8R8X8_UNORM };
    static const uint32_t sz[][2] = { { 1, 1 }, { 17, 33 }, { 64, 64 }, { 100, 100 }, { 129, 65 }, { 256, 256 }, { 1000, 600 }, { 1920, 1080 }, { 3840, 2160 } };

    for (unsigned i = 0; i < sizeof dx / sizeof dx[0]; i++)
        for (unsigned s = 0; s < sizeof sz / sizeof sz[0]; s++) {
            const agx_gen1_rtfmt *rf = agx_gen1_rt_format(dx[i]);
            struct agx_fbc_surf sf;
            agx_gen1_rtsize rs;
            unsigned fbc;

            CHECK_EQ(agx_front_rt_fbc_format(dx[i], &fbc), 0);
            CHECK_EQ(agx_fbc_bpp(fbc), rf->bpp);
            CHECK_EQ(agx_fbc_layout(&sf, sz[s][0], sz[s][1], fbc, 1, 1), AGX_OK);
            CHECK_EQ(agx_gen1_rt_size(rf, sz[s][0], sz[s][1], &rs), 0);
            CHECK_EQ(rs.data, sf.data_bytes);
            CHECK_EQ(rs.tag, sf.tag_bytes);
            if (rs.data != sf.data_bytes || rs.tag != sf.tag_bytes)
                printf("      format %u at %ux%u: rule %u + %u, codec %u + %u\n", dx[i], sz[s][0], sz[s][1], rs.data, rs.tag, (unsigned)sf.data_bytes, (unsigned)sf.tag_bytes);
        }
}

static void on_err(void *u, int e) { (void)u; (void)e; }

/* a compressed target holding a known image of the format, read back through a CopyTextureRegion list: the buffer holds the texels as stored (a D3D copy is bit-exact) */
static void readback_format(uint32_t dxgi, uint32_t w, uint32_t h, int boxed)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_front_config cfg;
    agx_front *f;
    struct agx_fbc_surf s;
    agx_kmt_alloc rt, rb;
    void *cpu = NULL;
    unsigned fbc, bpp;
    uint8_t *img, *data;
    agx_flist fl;
    agx_copy_readback c;
    uint32_t x, y, ox = boxed ? 3 : 0, oy = boxed ? 2 : 0, bw = boxed ? w - 5 : w, bh = boxed ? h - 4 : h, pitch;

    CHECK_EQ(agx_front_rt_fbc_format(dxgi, &fbc), 0);
    bpp = agx_fbc_bpp(fbc);
    pitch = bw * bpp + 64;
    img = malloc((size_t)w * h * bpp);
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            for (unsigned b = 0; b < bpp; b++)
                img[((size_t)y * w + x) * bpp + b] = (uint8_t)((x * 7 + y * 13 + b * 31) ^ (x * y));
    CHECK_EQ(agx_fbc_layout(&s, w, h, fbc, 1, 1), AGX_OK);
    CHECK_EQ(agx_kmt_alloc_buffer(k, s.data_bytes + s.tag_bytes, AGX_ALLOC_KIND_TARGET, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &rt), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, (size_t)pitch * bh + 64, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &rb), 0);
    CHECK_EQ(agx_kmt_lock(k, &rt, &cpu), 0);
    data = cpu;
    CHECK_EQ(agx_fbc_encode(&s, img, (size_t)w * h * bpp, 1, data, s.data_bytes, data + s.data_bytes, s.tag_bytes), AGX_OK);
    CHECK_EQ(agx_kmt_unlock(k, &rt), 0);
    memset(&cfg, 0, sizeof cfg);
    f = agx_front_create(k, &cfg);
    CHECK(f != NULL);
    CHECK_EQ(agx_front_mem_register(f, &rt), 0);
    CHECK_EQ(agx_front_mem_register(f, &rb), 0);
    agx_flist_init(&fl, f, on_err, NULL);
    memset(&c, 0, sizeof c);
    c.src_resource_id = 1; c.dst_resource_id = 2; c.src_va = rt.gpu_va; c.src_layout = AGX_LAYOUT_COMPRESSED;
    c.src_width = w; c.src_height = h; c.src_format = dxgi;
    c.dst_va = rb.gpu_va + 64; c.dst_row_pitch = pitch; c.dst_format = dxgi;
    if (boxed) {
        c.has_box = 1; c.box[0] = (int32_t)ox; c.box[1] = (int32_t)oy; c.box[2] = 0; c.box[3] = (int32_t)(ox + bw); c.box[4] = (int32_t)(oy + bh); c.box[5] = 1;
    }
    agx_flist_copy_readback(&fl, &c);
    CHECK_EQ(agx_flist_close(&fl), 0);
    {
        agx_flist *lists[1] = { &fl };
        uint64_t fence = 0;

        CHECK_EQ(agx_front_execute(f, NULL, lists, 1, &fence), 0);
    }
    CHECK_EQ(agx_front_readbacks_done(f), 1);
    CHECK_EQ(agx_kmt_lock(k, &rb, &cpu), 0);
    for (y = 0; y < bh; y++)
        CHECK_MEM((uint8_t *)cpu + 64 + (size_t)y * pitch, img + ((size_t)(oy + y) * w + ox) * bpp, (size_t)bw * bpp);
    CHECK_EQ(agx_kmt_unlock(k, &rb), 0);
    agx_flist_free(&fl);
    agx_front_destroy(f);
    agx_kmt_free(k, &rt);
    agx_kmt_free(k, &rb);
    agx_kmt_close(k);
    free(img);
}

TEST(readback_decodes_every_wide_render_target_format)
{
    static const uint32_t dx[] = { AGX_DXGI_R16G16B16A16_FLOAT, AGX_DXGI_R16G16_FLOAT, AGX_DXGI_R16_FLOAT, AGX_DXGI_R32_FLOAT, AGX_DXGI_R32G32B32A32_FLOAT, AGX_DXGI_R10G10B10A2_UNORM,
                                   AGX_DXGI_B8G8R8A8_UNORM_SRGB, AGX_DXGI_B8G8R8X8_UNORM };

    for (unsigned i = 0; i < sizeof dx / sizeof dx[0]; i++) {
        readback_format(dx[i], 64, 64, 0);
        readback_format(dx[i], 70, 37, 0);
        readback_format(dx[i], 70, 37, 1);
    }
}

/* the sampled rows: texture state codes (hi, lo) and read swizzles of the corpus.  Swizzle codes: 0 R 1 G 2 B 3 A, ZERO / ONE as the rules' 3-bit field (0x968 = R 0 0 1, 0x948 = R G 0 1, 0x688 = RGBA, 0x60a = BGRA) */
static uint32_t swz_word(const agx_gen1_texfmt *t)
{
    return (uint32_t)t->swz[0] | (uint32_t)t->swz[1] << 3 | (uint32_t)t->swz[2] << 6 | (uint32_t)t->swz[3] << 9;
}

TEST(sampled_rows_equal_the_capture_evidence)
{
    static const struct { uint32_t dxgi; uint32_t code; uint32_t swz; uint32_t bpp, bw, srgb, tag; } ev[] = {
        { AGX_DXGI_R10G10B10A2_UNORM, 0x209, 0x688, 4, 0, 0, 0x7f },       /* r_texf_rgb10a2 */
        { AGX_DXGI_R16G16B16A16_FLOAT, 0x28c, 0x688, 8, 0, 0, 0xff },      /* r_texf_rgba16f */
        { AGX_DXGI_R32G32B32A32_FLOAT, 0x08e, 0x688, 16, 0, 0, 0xff },     /* r_texf_rgba32f */
        { AGX_DXGI_R16_FLOAT, 0x182, 0x968, 2, 0, 0, 0x3f },               /* formats.py FORMATS r16_float (the r_fmt_r16f read state; compute read PASS) */
        { AGX_DXGI_R32_FLOAT, 0x188, 0x968, 4, 0, 0, 0x7f },
        { AGX_DXGI_R16G16_FLOAT, 0x388, 0x948, 4, 0, 0, 0x7f },
        { AGX_DXGI_B8G8R8A8_UNORM_SRGB, 0x00a, 0x60a, 4, 0, 1, 0x7f },     /* bgra8 swizzle + sRGB state bit: composite */
        { AGX_DXGI_B8G8R8X8_UNORM, 0x00a, 0, 4, 0, 0, 0x7f },
        { AGX_DXGI_BC1_UNORM, 0x01d, 0x688, 8, 4, 0, 0 },                  /* py SAMPLED_FORMATS bc*: one scene each */
        { AGX_DXGI_BC3_UNORM, 0x21d, 0x688, 16, 4, 0, 0 },
        { AGX_DXGI_BC4_UNORM, 0x31d, 0x968, 8, 4, 0, 0 },
        { AGX_DXGI_BC5_UNORM, 0x01e, 0x948, 16, 4, 0, 0 },
        { AGX_DXGI_BC6H_UF16, 0x29e, 0, 16, 4, 0, 0 },     /* RGBZ1: R G B One */
        { AGX_DXGI_BC7_UNORM, 0x31e, 0x688, 16, 4, 0, 0 },
    };

    for (unsigned i = 0; i < sizeof ev / sizeof ev[0]; i++) {
        const agx_gen1_texfmt *t = agx_gen1_tex_format(ev[i].dxgi);

        CHECK(t != NULL);
        if (!t)
            continue;
        CHECK_EQ(t->hi << 8 | t->lo, ev[i].code);
        CHECK_EQ(t->bpp, ev[i].bpp);
        CHECK_EQ(t->bw, ev[i].bw);
        CHECK_EQ(t->srgb, ev[i].srgb);
        CHECK_EQ(t->raw_tag, ev[i].tag);
        if (ev[i].dxgi != AGX_DXGI_B8G8R8X8_UNORM && ev[i].dxgi != AGX_DXGI_BC6H_UF16)
            CHECK_EQ(swz_word(t), ev[i].swz);
    }
    /* alpha reads as one for bgrx8; BC6H has no alpha */
    CHECK_EQ(agx_gen1_tex_format(AGX_DXGI_B8G8R8X8_UNORM)->swz[3], AGX3_SWIZZLE3_ONE);
    CHECK_EQ(agx_gen1_tex_format(AGX_DXGI_BC6H_UF16)->swz[3], AGX3_SWIZZLE3_ONE);
    CHECK_EQ(agx_gen1_tex_format(AGX_DXGI_BC6H_UF16)->swz[2], AGX3_SWIZZLE3_B);
    /* not rows */
    CHECK(agx_gen1_tex_format(AGX_DXGI_R32_UINT) != NULL);       /* a row since round 21a (texel-buffer Loads), rg32_float since round 28: the asserts were stale on r176 */
    CHECK(agx_gen1_tex_format(AGX_DXGI_R32G32_FLOAT) != NULL);
    CHECK(agx_gen1_tex_format(74) == NULL);          /* BC2 */
    CHECK(agx_gen1_tex_format(72) == NULL);          /* BC1 sRGB */
    CHECK(agx_gen1_tex_format(98 + 1) == NULL);      /* BC7 sRGB */
}

TEST(block_row_and_row_count_follow_the_block_grid)
{
    const agx_gen1_texfmt *b1 = agx_gen1_tex_format(AGX_DXGI_BC1_UNORM), *b7 = agx_gen1_tex_format(AGX_DXGI_BC7_UNORM), *rgba = agx_gen1_tex_format(AGX_DXGI_R8G8B8A8_UNORM);

    CHECK_EQ(agx_gen1_tex_row_bytes(b1, 8), 16);
    CHECK_EQ(agx_gen1_tex_row_bytes(b1, 5), 16);        /* 5 texels = 2 blocks */
    CHECK_EQ(agx_gen1_tex_row_bytes(b7, 64), 256);
    CHECK_EQ(agx_gen1_tex_rows(b7, 9), 3);
    CHECK_EQ(agx_gen1_tex_rows(b1, 1), 1);
    CHECK_EQ(agx_gen1_tex_row_bytes(rgba, 7), 28);
    CHECK_EQ(agx_gen1_tex_rows(rgba, 7), 7);
}

/* the CPU upload of a block texture: block rows of the footprint into the texture's linear allocation (the generator swizzles them when it samples) */
TEST(block_texture_upload_copies_block_rows)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_front_config cfg;
    agx_front *f;
    agx_kmt_alloc src, dst;
    void *cpu = NULL;
    uint8_t *p;
    agx_flist fl;
    agx_copy_texture c;
    const uint32_t w = 20, h = 12, gw = 5, gh = 3, spitch = 256, dpitch = 64;

    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &src), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &dst), 0);
    CHECK_EQ(agx_kmt_lock(k, &src, &cpu), 0);
    p = cpu;
    memset(p, 0xee, 0x4000);
    for (uint32_t y = 0; y < gh; y++)
        for (uint32_t x = 0; x < gw * 8; x++)
            p[y * spitch + x] = (uint8_t)(y * 64 + x);
    CHECK_EQ(agx_kmt_unlock(k, &src), 0);
    memset(&cfg, 0, sizeof cfg);
    f = agx_front_create(k, &cfg);
    CHECK_EQ(agx_front_mem_register(f, &src), 0);
    CHECK_EQ(agx_front_mem_register(f, &dst), 0);
    agx_flist_init(&fl, f, on_err, NULL);
    memset(&c, 0, sizeof c);
    c.dst_resource_id = 2; c.dst_subresource = 0; c.dst_width = w; c.dst_height = h; c.dst_format = AGX_DXGI_BC1_UNORM; c.dst_va = dst.gpu_va; c.dst_pitch = dpitch; c.dst_layout = AGX_LAYOUT_LINEAR;
    c.src_va = src.gpu_va; c.src_format = AGX_DXGI_BC1_UNORM; c.src_width = w; c.src_height = h; c.src_depth = 1; c.src_row_pitch = spitch; c.src_slice_pitch = spitch * gh;
    agx_flist_copy_texture(&fl, &c);
    CHECK_EQ(agx_flist_close(&fl), 0);
    {
        agx_flist *lists[1] = { &fl };
        uint64_t fence = 0;

        CHECK_EQ(agx_front_execute(f, NULL, lists, 1, &fence), 0);
    }
    CHECK_EQ(agx_front_uploads_done(f), 1);
    CHECK_EQ(agx_kmt_lock(k, &dst, &cpu), 0);
    p = cpu;
    for (uint32_t y = 0; y < gh; y++)
        for (uint32_t x = 0; x < gw * 8; x++)
            CHECK_EQ(p[y * dpitch + x], (uint8_t)(y * 64 + x));
    CHECK_EQ(agx_kmt_unlock(k, &dst), 0);
    agx_flist_free(&fl);
    agx_front_destroy(f);
    agx_kmt_free(k, &src);
    agx_kmt_free(k, &dst);
    agx_kmt_close(k);
}

/* UpdateSubresource of D3D11On12: a sub-box of a footprint into any mip level of the texture's linear chain (agx_gen1_mip_offset) */
static int g_up_errs;
static void count_err(void *user, int err) { (void)user; (void)err; g_up_errs++; }

TEST(texture_upload_of_a_sub_box_into_a_mip_level_lands_in_the_chain)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_front_config cfg;
    agx_front *f;
    agx_kmt_alloc src, dst;
    void *cpu = NULL;
    uint8_t *p;
    agx_flist fl;
    agx_copy_texture c;
    const agx_gen1_texfmt *rgba = agx_gen1_tex_format(AGX_DXGI_R8G8B8A8_UNORM);
    const uint32_t w = 64, h = 32, spitch = 512;
    const uint32_t lv = 2, lw = 16, lh = 8, dpitch2 = agx_gen1_mip_pitch(rgba, w, lv);
    const uint64_t off2 = agx_gen1_mip_offset(rgba, w, h, lv);

    CHECK_EQ(agx_gen1_mip_pitch(rgba, w, 0), 256u);
    CHECK_EQ(dpitch2, 64u);
    CHECK_EQ(agx_gen1_mip_offset(rgba, w, h, 1), 0x2000u);                                  /* level 0: 256 * 32 */
    CHECK_EQ(off2, 0x2000u + 0x800u);                                                       /* level 1: 128 * 16 = 0x800 */
    CHECK_EQ(agx_gen1_mip_chain_bytes(rgba, w, h, 3), off2 + 64u * 8u);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x10000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &src), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x10000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &dst), 0);
    CHECK_EQ(agx_kmt_lock(k, &src, &cpu), 0);
    p = cpu;
    for (uint32_t i = 0; i < 0x10000; i++)
        p[i] = (uint8_t)(i * 7 + 1);
    CHECK_EQ(agx_kmt_unlock(k, &src), 0);
    CHECK_EQ(agx_kmt_lock(k, &dst, &cpu), 0);
    memset(cpu, 0xcd, 0x10000);
    CHECK_EQ(agx_kmt_unlock(k, &dst), 0);
    memset(&cfg, 0, sizeof cfg);
    f = agx_front_create(k, &cfg);
    CHECK_EQ(agx_front_mem_register(f, &src), 0);
    CHECK_EQ(agx_front_mem_register(f, &dst), 0);
    agx_flist_init(&fl, f, on_err, NULL);
    memset(&c, 0, sizeof c);
    c.dst_resource_id = 2; c.dst_subresource = lv; c.dst_width = w; c.dst_height = h; c.dst_format = AGX_DXGI_R8G8B8A8_UNORM; c.dst_va = dst.gpu_va; c.dst_pitch = 256; c.dst_layout = AGX_LAYOUT_LINEAR; c.dst_mips = 3;
    c.src_va = src.gpu_va; c.src_format = AGX_DXGI_R8G8B8A8_UNORM; c.src_width = 16; c.src_height = 16; c.src_depth = 1; c.src_row_pitch = spitch;
    c.has_box = 1; c.box[0] = 2; c.box[1] = 1; c.box[2] = 0; c.box[3] = 7; c.box[4] = 4; c.box[5] = 1;      /* 5 x 3 texels of the footprint ... */
    c.dst_x = 3; c.dst_y = 2;                                                                                  /* ... to (3,2) of level 2 */
    agx_flist_copy_texture(&fl, &c);
    CHECK_EQ(agx_flist_close(&fl), 0);
    {
        agx_flist *lists[1] = { &fl };
        uint64_t fence = 0;

        CHECK_EQ(agx_front_execute(f, NULL, lists, 1, &fence), 0);
    }
    CHECK_EQ(agx_front_uploads_done(f), 1);
    CHECK_EQ(agx_kmt_lock(k, &src, &cpu), 0);
    {
        uint8_t *s = cpu;

        CHECK_EQ(agx_kmt_lock(k, &dst, &cpu), 0);
        p = cpu;
        for (uint32_t y = 0; y < lh; y++)
            for (uint32_t x = 0; x < lw; x++)
                for (uint32_t b = 0; b < 4; b++) {
                    uint8_t got = p[off2 + y * dpitch2 + x * 4 + b];

                    if (x >= 3 && x < 8 && y >= 2 && y < 5)
                        CHECK_EQ(got, s[(y - 2 + 1) * spitch + (x - 3 + 2) * 4 + b]);
                    else
                        CHECK_EQ(got, 0xcdu);                     /* nothing outside the box was touched */
                }
        for (uint32_t i = 0; i < 0x2000; i += 0x101)
            CHECK_EQ(p[i], 0xcdu);                                  /* level 0 untouched */
        CHECK_EQ(agx_kmt_unlock(k, &dst), 0);
    }
    CHECK_EQ(agx_kmt_unlock(k, &src), 0);
    /* a box that does not fit the level, a level past the chain: refused (the list's error callback fires, nothing is written) */
    {
        agx_flist *lists[1] = { &fl };
        uint64_t fence = 0;

        agx_flist_free(&fl);
        agx_flist_init(&fl, f, count_err, NULL);
        g_up_errs = 0;
        c.dst_x = 14;
        agx_flist_copy_texture(&fl, &c);
        agx_flist_close(&fl);
        lists[0] = &fl;
        (void)agx_front_execute(f, NULL, lists, 1, &fence);
        CHECK_EQ(g_up_errs, 1);
        agx_flist_free(&fl);
        agx_flist_init(&fl, f, count_err, NULL);
        c.dst_x = 3; c.dst_subresource = 3;
        agx_flist_copy_texture(&fl, &c);
        agx_flist_close(&fl);
        lists[0] = &fl;
        (void)agx_front_execute(f, NULL, lists, 1, &fence);
        CHECK_EQ(g_up_errs, 2);
        CHECK_EQ(agx_front_uploads_done(f), 1);
    }
    agx_flist_free(&fl);
    agx_front_destroy(f);
    agx_kmt_free(k, &src);
    agx_kmt_free(k, &dst);
    agx_kmt_close(k);
}

/* D3D11-PATH D.12: DWM's D2D makes a 1024 x 1 BGRA8 texture with its full chain (11 levels, SHADER_RESOURCE).  The 128-per-side cap of the texture path refused it in
 * CheckResourceAllocationInfo (the device is removed there), 25 times a second, so DWM gave up on the adapter and fell back to WARP.  The class is now: the old 128 x 128, or a side up to 16384 when the
 * pool storage (every level + the tag plane, as build_texture_one lays it out) fits AGX_GEN1_TEX_POOL_BUDGET. */
static int rd_zero_fmt(void *u, uint64_t va, size_t len, void *out) { (void)u; (void)va; memset(out, 0, len); return 0; }

static uint64_t state_bits(const uint8_t *s, unsigned start, unsigned n)
{
    uint64_t v = 0;

    for (unsigned i = 0; i < n; i++)
        v |= (uint64_t)((s[(start + i) / 8] >> ((start + i) % 8)) & 1u) << i;
    return v;
}

TEST(dwm_gradient_texture_1024x1_with_its_chain_is_buildable_and_the_128_class_stays)
{
    const agx_gen1_texfmt *bgra = agx_gen1_tex_format(AGX_DXGI_B8G8R8A8_UNORM), *rgba16f = agx_gen1_tex_format(AGX_DXGI_R16G16B16A16_FLOAT);
    agx_scene_texture t;
    agx_gen1_tex_image out;
    char why[400];

    CHECK(bgra != NULL);
    CHECK(agx_gen1_tex_buildable(bgra, 1024, 1, 11));
    CHECK(agx_gen1_tex_pool_bytes(bgra, 1024, 1, 11) > 4096u);
    CHECK(agx_gen1_tex_pool_bytes(bgra, 1024, 1, 11) <= AGX_GEN1_TEX_POOL_BUDGET);
    CHECK(agx_gen1_tex_buildable(bgra, 128, 128, 8));                 /* the old class, unchanged */
    if (rgba16f)
        CHECK(agx_gen1_tex_buildable(rgba16f, 128, 128, 1));          /* larger than the budget, still in the old class (the pass build checks the pool room as before) */
    CHECK(agx_gen1_tex_buildable(bgra, 256, 64, 1));                  /* 64 KiB + tag plane */
    CHECK(!agx_gen1_tex_buildable(bgra, 1024, 1024, 1));              /* 4 MiB: not in the pool */
    CHECK(!agx_gen1_tex_buildable(bgra, 16384, 16384, 1));            /* no 32-bit wrap of the size */
    CHECK(!agx_gen1_tex_buildable(bgra, 16385, 1, 1));
    CHECK(!agx_gen1_tex_buildable(bgra, 0, 1, 1));
    CHECK(!agx_gen1_tex_buildable(bgra, 1024, 1, AGX_SCENE_MAX_MIPS + 1));
    CHECK(!agx_gen1_tex_buildable(NULL, 1, 1, 1));
    /* the admission of CheckResourceAllocationInfo / CreateHeapAndResource (resource_sizes_ex): colour formats have bw 0 in the table, the old `bw == 1` test admitted none */
    CHECK_EQ(bgra->bw, 0u);
    CHECK(agx_gen1_mip_texture_ok(bgra, 1024, 1, 1, 11, 1, 0));       /* DWM's texture */
    CHECK(agx_gen1_mip_texture_ok(agx_gen1_tex_format(AGX_DXGI_R8G8B8A8_UNORM), 64, 64, 1, 7, 1, 0));
    CHECK(!agx_gen1_mip_texture_ok(bgra, 1024, 1, 1, 1, 1, 0));       /* one level: the plain path */
    CHECK(!agx_gen1_mip_texture_ok(bgra, 1024, 1, 1, 11, 1, 1));      /* a render target / depth / UAV */
    CHECK(!agx_gen1_mip_texture_ok(bgra, 1024, 1, 2, 11, 1, 0));      /* an array */
    CHECK(!agx_gen1_mip_texture_ok(bgra, 1024, 1, 1, 11, 4, 0));      /* MSAA */
    CHECK(!agx_gen1_mip_texture_ok(bgra, 1024, 1024, 1, 11, 1, 0) == !agx_gen1_tex_inplace_tw(bgra, 1024, 1024, 11, 1));   /* not in the pool: D3D11-PATH D.14 takes it twiddled in place */
    CHECK(agx_gen1_tex_inplace_tw(bgra, 1024, 1024, 11, 1));
    CHECK(!agx_gen1_mip_texture_ok(NULL, 64, 64, 1, 7, 1, 0));
    CHECK(!agx_gen1_mip_texture_ok(agx_gen1_tex_format(AGX_DXGI_BC1_UNORM), 64, 64, 1, 7, 1, 0));   /* a block format: one level only (texstate.check) */
    /* the generator builds it from the resource's own linear chain (the front's CPU upload of every level) */
    memset(&t, 0, sizeof t);
    t.gpu_va = 0x5000000ull;
    t.width = 1024; t.height = 1;
    t.pitch_bytes = agx_gen1_mip_pitch(bgra, 1024, 0);
    t.size_bytes = (uint32_t)agx_gen1_mip_chain_bytes(bgra, 1024, 1, 11);
    t.dxgi_format = AGX_DXGI_B8G8R8A8_UNORM;
    t.layout = AGX_LAYOUT_LINEAR;
    t.mip_levels = 11;
    t.res_mips = 11;
    why[0] = 0;
    CHECK_EQ(agx_gen1_tex_build(&t, NULL, rd_zero_fmt, 0x20000, &out, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    CHECK(out.mem != NULL);
    CHECK_EQ((uint64_t)out.bytes, agx_gen1_tex_pool_bytes(bgra, 1024, 1, 11));
    CHECK_EQ(state_bits(out.state, 28, 15) + 1, 1024u);
    CHECK_EQ(state_bits(out.state, 43, 15) + 1, 1u);
    free(out.mem);
    /* 1024 x 1024 with an allocation too small for its rows stays refused, with the reason (D3D11-PATH D.14: the in-place form needs the rows inside the allocation) */
    t.height = 1024; t.mip_levels = 1; t.res_mips = 1;
    CHECK_EQ(agx_gen1_tex_build(&t, NULL, rd_zero_fmt, 0x20000, &out, why, sizeof why), -1);
    CHECK(strstr(why, "constants pool") != NULL);
}

/* D3D11-PATH D.14: DWM's large CPU-uploaded textures are sampled in place: one linear level through the linear state over its own rows; a mip chain / a block texture too large for the pool
 * through the twiddled storage behind the linear chain of its own allocation, which the upload re-twiddles */
static uint8_t g_lin[0x10000];
static int rd_lin(void *u, uint64_t va, size_t len, void *out) { (void)u; if (va < 0x5000000ull || va - 0x5000000ull + len > sizeof g_lin) memset(out, 0, len); else memcpy(out, g_lin + (va - 0x5000000ull), len); return 0; }

TEST(large_uploaded_textures_are_sampled_in_place_linear_or_twiddled)
{
    const agx_gen1_texfmt *bgra = agx_gen1_tex_format(AGX_DXGI_B8G8R8A8_UNORM), *bc1 = agx_gen1_tex_format(AGX_DXGI_BC1_UNORM), *rgba = agx_gen1_tex_format(AGX_DXGI_R8G8B8A8_UNORM);
    agx_scene_texture t;
    agx_gen1_tex_image out;
    char why[400];
    const uint32_t pitch = 3456u * 4u;            /* 13824 = 864 * 16, already 64-aligned (texture_pitch) */

    CHECK(bgra && bc1 && rgba);
    /* the linear form: DWM's 3456 x 2234 and 1024 x 1024 BGRA8 */
    CHECK(agx_gen1_tex_inplace_linear(bgra, 3456, 2234, 1, 1, pitch, (uint64_t)pitch * 2234));
    CHECK(agx_gen1_tex_inplace_linear(bgra, 1024, 1024, 1, 1, 4096, 4096u * 1024u));
    CHECK(!agx_gen1_tex_inplace_linear(bgra, 1024, 1024, 2, 1, 4096, 0));          /* a chain: twiddled */
    CHECK(!agx_gen1_tex_inplace_linear(bgra, 1024, 1024, 1, 2, 4096, 0));          /* an array */
    CHECK(!agx_gen1_tex_inplace_linear(bgra, 1024, 1024, 1, 1, 4104, 0));          /* pitch not 16-aligned */
    CHECK(!agx_gen1_tex_inplace_linear(bgra, 1024, 1024, 1, 1, 4080, 0));          /* below the row */
    CHECK(!agx_gen1_tex_inplace_linear(bgra, 16384, 4, 1, 1, 0x40010, 0));         /* the 14-bit stride field */
    CHECK(!agx_gen1_tex_inplace_linear(bc1, 1024, 1024, 1, 1, 2048, 0));           /* block formats are twiddled only */
    CHECK(!agx_gen1_tex_inplace_linear(bgra, 1024, 1024, 1, 1, 4096, 4096u * 1023u)); /* rows outside the allocation */
    memset(&t, 0, sizeof t);
    t.gpu_va = 0x5000000ull; t.width = 3456; t.height = 2234; t.pitch_bytes = pitch; t.size_bytes = (uint64_t)pitch * 2234;
    t.dxgi_format = AGX_DXGI_B8G8R8A8_UNORM; t.layout = AGX_LAYOUT_LINEAR; t.mip_levels = 1; t.res_mips = 1;
    why[0] = 0;
    CHECK_EQ(agx_gen1_tex_build(&t, NULL, rd_zero_fmt, 0x20000, &out, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    CHECK(out.mem == NULL);
    CHECK_EQ(out.bytes, 0u);                                     /* nothing in the pool */
    CHECK_EQ(state_bits(out.state, 0, 6), (uint64_t)AGX_GEN1_TEX_TYPE_TEX2D_LINEAR);   /* dimension 2-D, layout bits 4-5 = 0 (hardware fact) */
    CHECK_EQ(state_bits(out.state, 28, 15) + 1, 3456u);
    CHECK_EQ(state_bits(out.state, 43, 15) + 1, 2234u);
    CHECK_EQ(state_bits(out.state, 110, 14), pitch / 16u - 1u);  /* the row stride */
    CHECK_EQ(state_bits(out.state, 61, 1), 0u);                  /* no compression */
    CHECK_EQ(state_bits(out.state, 127, 1), 0u);
    CHECK_EQ(state_bits(out.state, 64, 32) | state_bits(out.state, 96, 12) << 32, 0x5000000ull >> 4);   /* the resource's own allocation */
    CHECK_EQ(state_bits(out.state, 128, 32), 0u);                /* no tag plane */
    /* a small texture keeps the pool path (byte-equal to before) */
    t.width = 64; t.height = 64; t.pitch_bytes = 256; t.size_bytes = 256u * 64u;
    CHECK_EQ(agx_gen1_tex_build(&t, NULL, rd_zero_fmt, 0x20000, &out, why, sizeof why), 0);
    CHECK(out.mem != NULL);
    CHECK(out.bytes != 0u);
    CHECK_EQ(state_bits(out.state, 0, 6), (uint64_t)AGX3_TEX_TYPE_TEX2_D);
    free(out.mem);

    /* the twiddled form: a 1024 x 1024 BGRA8 chain (11 levels) and a 2048 x 2048 BC1 texture */
    CHECK(agx_gen1_tex_inplace_tw(bgra, 1024, 1024, 11, 1));
    CHECK(agx_gen1_tex_inplace_tw(bc1, 2048, 2048, 1, 1));
    CHECK(!agx_gen1_tex_inplace_tw(bgra, 1024, 1024, 1, 1));       /* one colour level: linear */
    CHECK(!agx_gen1_tex_inplace_tw(bgra, 64, 64, 7, 1));           /* fits the pool */
    CHECK(!agx_gen1_tex_inplace_tw(bc1, 2048, 2048, 2, 1));        /* a block chain: not built */
    CHECK(!agx_gen1_tex_inplace_tw(bgra, 1024, 1024, 11, 2));      /* an array */
    CHECK_EQ(agx_gen1_tex_tw_offset(bgra, 1024, 1024, 11) & 0x3fffu, 0u);
    CHECK(agx_gen1_tex_tw_offset(bgra, 1024, 1024, 11) >= agx_gen1_mip_chain_bytes(bgra, 1024, 1024, 11));
    CHECK_EQ(agx_gen1_tex_tw_alloc(bgra, 1024, 1024, 11), agx_gen1_tex_tw_offset(bgra, 1024, 1024, 11) + agx_gen1_tex_pool_bytes(bgra, 1024, 1024, 11));
    t.width = 1024; t.height = 1024; t.pitch_bytes = agx_gen1_mip_pitch(bgra, 1024, 0); t.mip_levels = 11; t.res_mips = 11;
    t.size_bytes = agx_gen1_tex_tw_alloc(bgra, 1024, 1024, 11);
    CHECK_EQ(agx_gen1_tex_build(&t, NULL, rd_zero_fmt, 0x20000, &out, why, sizeof why), 0);
    CHECK(out.mem == NULL);
    CHECK_EQ(out.bytes, 0u);
    CHECK_EQ(state_bits(out.state, 0, 6), (uint64_t)AGX3_TEX_TYPE_TEX2_D);       /* the GPU-tiled 2-D state, as the pool copy */
    CHECK_EQ(state_bits(out.state, 64, 32) | state_bits(out.state, 96, 12) << 32, (0x5000000ull + agx_gen1_tex_tw_offset(bgra, 1024, 1024, 11)) >> 4);
    {   /* the tag plane behind the whole chain, inside the twiddled storage */
        const uint64_t base = 0x5000000ull + agx_gen1_tex_tw_offset(bgra, 1024, 1024, 11), tag = (state_bits(out.state, 128, 32) | state_bits(out.state, 160, 12) << 32) << 4;

        CHECK(tag > base + 1024u * 1024u * 4u);
        CHECK(tag < base + agx_gen1_tex_pool_bytes(bgra, 1024, 1024, 11));
    }
    CHECK_EQ(state_bits(out.state, 176, 8) + 1, 11u);
    /* an allocation without the twiddled storage (another size rule): refused */
    t.size_bytes = agx_gen1_mip_chain_bytes(bgra, 1024, 1024, 11);
    CHECK_EQ(agx_gen1_tex_build(&t, NULL, rd_zero_fmt, 0x20000, &out, why, sizeof why), -1);

    /* the re-twiddle equals the pool copy byte for byte: a 64 x 64 RGBA8 chain of 7 levels (pool path) against agx_gen1_tex_tw_level of every level from the same linear chain */
    {
        const uint32_t w = 64, h = 64, lv = 7;
        const uint64_t chain = agx_gen1_mip_chain_bytes(rgba, w, h, lv), tw = agx_gen1_tex_pool_bytes(rgba, w, h, lv);
        uint8_t *mine = (uint8_t *)calloc(1, (size_t)tw);

        CHECK(chain <= sizeof g_lin);
        for (uint64_t i = 0; i < chain; i++)
            g_lin[i] = (uint8_t)(i * 7u + (i >> 8));
        memset(&t, 0, sizeof t);
        t.gpu_va = 0x5000000ull; t.width = w; t.height = h; t.pitch_bytes = agx_gen1_mip_pitch(rgba, w, 0); t.size_bytes = chain;
        t.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM; t.layout = AGX_LAYOUT_LINEAR; t.mip_levels = lv; t.res_mips = lv;
        CHECK_EQ(agx_gen1_tex_build(&t, NULL, rd_lin, 0x20000, &out, why, sizeof why), 0);
        CHECK_EQ((uint64_t)out.bytes, tw);
        for (uint32_t l = 0; l < lv; l++)
            CHECK_EQ(agx_gen1_tex_tw_level(rgba, w, h, lv, l, g_lin, mine), 0);
        CHECK(out.mem && !memcmp(out.mem, mine, (size_t)tw));
        CHECK_EQ(agx_gen1_tex_tw_level(rgba, w, h, lv, lv, g_lin, mine), -1);
        free(out.mem);
        free(mine);
    }
}

/* D3D11-PATH D.14: the CPU upload of a block texture too large for the pool writes its linear rows AND re-twiddles the level into the storage the generator samples in place */
TEST(upload_of_a_large_block_texture_re_twiddles_its_in_place_storage)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_front_config cfg;
    agx_front *f;
    agx_kmt_alloc src, dst;
    void *cpu = NULL;
    agx_flist fl;
    agx_copy_texture c;
    const agx_gen1_texfmt *bc1 = agx_gen1_tex_format(AGX_DXGI_BC1_UNORM);
    const uint32_t w = 1024, h = 1024, pitch = 2048, rows = 256;
    const uint64_t twoff = agx_gen1_tex_tw_offset(bc1, w, h, 1), alloc = (agx_gen1_tex_tw_alloc(bc1, w, h, 1) + 0xffffu) & ~0xffffull;
    uint8_t *expect;

    CHECK(agx_gen1_tex_inplace_tw(bc1, w, h, 1, 1));
    CHECK_EQ(twoff, (uint64_t)pitch * rows);                     /* 512 KiB of rows, already 0x4000-aligned */
    CHECK_EQ(agx_kmt_alloc_buffer(k, (uint64_t)pitch * rows, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &src), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, alloc, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &dst), 0);
    CHECK_EQ(agx_kmt_lock(k, &src, &cpu), 0);
    for (uint32_t i = 0; i < pitch * rows; i++)
        ((uint8_t *)cpu)[i] = (uint8_t)(i * 13u + (i >> 11));
    CHECK_EQ(agx_kmt_unlock(k, &src), 0);
    memset(&cfg, 0, sizeof cfg);
    f = agx_front_create(k, &cfg);
    CHECK_EQ(agx_front_mem_register(f, &src), 0);
    CHECK_EQ(agx_front_mem_register(f, &dst), 0);
    agx_flist_init(&fl, f, on_err, NULL);
    memset(&c, 0, sizeof c);
    c.dst_resource_id = 2; c.dst_width = w; c.dst_height = h; c.dst_format = AGX_DXGI_BC1_UNORM; c.dst_va = dst.gpu_va; c.dst_pitch = pitch; c.dst_layout = AGX_LAYOUT_LINEAR; c.dst_mips = 1;
    c.src_va = src.gpu_va; c.src_format = AGX_DXGI_BC1_UNORM; c.src_width = w; c.src_height = h; c.src_depth = 1; c.src_row_pitch = pitch;
    agx_flist_copy_texture(&fl, &c);
    CHECK_EQ(agx_flist_close(&fl), 0);
    {
        agx_flist *lists[1] = { &fl };
        uint64_t fence = 0;

        CHECK_EQ(agx_front_execute(f, NULL, lists, 1, &fence), 0);
    }
    CHECK_EQ(agx_front_uploads_done(f), 1);
    CHECK_EQ(agx_kmt_lock(k, &dst, &cpu), 0);
    expect = (uint8_t *)calloc(1, (size_t)agx_gen1_tex_pool_bytes(bc1, w, h, 1));
    CHECK(expect != NULL);
    CHECK_EQ(agx_gen1_tex_tw_level(bc1, w, h, 1, 0, (const uint8_t *)cpu, expect), 0);
    CHECK(!memcmp((const uint8_t *)cpu + twoff, expect, (size_t)agx_gen1_tex_pool_bytes(bc1, w, h, 1)));
    CHECK(memcmp((const uint8_t *)cpu + twoff, cpu, 4096) != 0);   /* twiddled: not the linear rows */
    CHECK_EQ(agx_kmt_unlock(k, &dst), 0);
    free(expect);
    agx_flist_free(&fl);
    agx_front_destroy(f);
    agx_kmt_free(k, &src);
    agx_kmt_free(k, &dst);
    agx_kmt_close(k);
}

/* D.24 (101: 10 of DWM's removals): an upload into a COMPRESSED (rendered) BGRA8 texture: the picture decodes from the target's planes afterwards, a sub-box keeps the texels around it */
TEST(upload_into_a_compressed_render_target_encodes_its_planes_and_keeps_the_rest)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_front_config cfg;
    agx_front *f;
    agx_kmt_alloc src, dst;
    void *cpu = NULL;
    agx_flist fl;
    agx_copy_texture c;
    struct agx_fbc_surf s;
    const uint32_t w = 48, h = 48, pitch = 256;
    uint8_t *pic = (uint8_t *)malloc(w * h * 4);
    unsigned fmt = 0;
    int pass;

    CHECK_EQ(agx_front_rt_fbc_format(87, &fmt), 0);
    CHECK_EQ(agx_fbc_layout(&s, w, h, fmt, 1, 1), AGX_OK);
    CHECK_EQ(agx_kmt_alloc_buffer(k, (uint64_t)pitch * h, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &src), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x10000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &dst), 0);
    memset(&cfg, 0, sizeof cfg);
    f = agx_front_create(k, &cfg);
    CHECK_EQ(agx_front_mem_register(f, &src), 0);
    CHECK_EQ(agx_front_mem_register(f, &dst), 0);
    for (pass = 0; pass < 2; pass++) {
        uint32_t x, y;

        CHECK_EQ(agx_kmt_lock(k, &src, &cpu), 0);
        for (y = 0; y < h; y++)
            for (x = 0; x < pitch; x++)
                ((uint8_t *)cpu)[y * pitch + x] = pass ? 0x5a : (uint8_t)(x * 7u + y * 3u);
        CHECK_EQ(agx_kmt_unlock(k, &src), 0);
        agx_flist_init(&fl, f, on_err, NULL);
        memset(&c, 0, sizeof c);
        c.dst_resource_id = 2; c.dst_width = w; c.dst_height = h; c.dst_format = 87; c.dst_va = dst.gpu_va; c.dst_layout = AGX_LAYOUT_COMPRESSED; c.dst_mips = 1;
        c.src_va = src.gpu_va; c.src_format = 87; c.src_width = w; c.src_height = h; c.src_depth = 1; c.src_row_pitch = pitch;
        if (pass) {                                  /* the second upload: an 8x4 box at (16, 20) */
            c.has_box = 1; c.box[0] = 0; c.box[1] = 0; c.box[2] = 0; c.box[3] = 8; c.box[4] = 4; c.box[5] = 1;
            c.dst_x = 16; c.dst_y = 20;
        }
        agx_flist_copy_texture(&fl, &c);
        CHECK_EQ(agx_flist_close(&fl), 0);
        {
            agx_flist *lists[1] = { &fl };
            uint64_t fence = 0;

            CHECK_EQ(agx_front_execute(f, NULL, lists, 1, &fence), 0);
        }
        agx_flist_free(&fl);
    }
    CHECK_EQ(agx_front_uploads_done(f), 2);
    CHECK_EQ(agx_kmt_lock(k, &dst, &cpu), 0);
    CHECK_EQ(agx_fbc_decode(&s, (const uint8_t *)cpu, s.data_bytes, (const uint8_t *)cpu + s.data_bytes, s.tag_bytes, pic, w * h * 4, NULL), AGX_OK);
    CHECK_EQ(agx_kmt_unlock(k, &dst), 0);
    {
        uint32_t x, y, bad = 0;

        for (y = 0; y < h; y++)
            for (x = 0; x < w * 4; x++) {
                const int in_box = y >= 20 && y < 24 && x >= 16 * 4 && x < 24 * 4;

                bad += pic[y * w * 4 + x] != (in_box ? 0x5a : (uint8_t)(x * 7u + y * 3u));
            }
        CHECK_EQ(bad, 0u);
    }
    free(pic);
    agx_front_destroy(f);
    agx_kmt_free(k, &src);
    agx_kmt_free(k, &dst);
    agx_kmt_close(k);
}

/* D3D11-PATH D.29 (107: all 3 of DWM's removals in DisplayMode 3 were `upload: into a compressed (rendered) texture of 2048x8 ... fbc-small-encode`): a rendered target with a side under 16 px
 * is plain twiddled (agx_gen1_rt_compressed, hardware fact): the upload writes every texel at its Morton offset (agx_fbc_plain_off) and touches no tag plane, a sub-box keeps the texels around it,
 * and the readback of the same target returns the picture */
static void small_upload_case(uint32_t w, uint32_t h, uint32_t dxgi)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_front_config cfg;
    agx_front *f;
    agx_kmt_alloc src, dst, rb;
    void *cpu = NULL;
    agx_flist fl;
    struct agx_fbc_surf s;
    unsigned fmt = 0, bpp;
    const uint32_t bx = w > 2 ? w / 2 : 0, by = h > 1 ? h / 2 : 0, bw = w > 2 ? (w - bx > 3 ? 3 : w - bx) : w, bh = 1;
    uint32_t pitch, x, y, bad = 0;
    uint8_t *want, *tagcopy;
    int pass;

    CHECK_EQ(agx_front_rt_fbc_format(dxgi, &fmt), 0);
    bpp = agx_fbc_bpp(fmt);
    pitch = (w * bpp + 255) & ~255u;
    CHECK(!agx_gen1_rt_compressed(w, h));
    CHECK_EQ(agx_fbc_layout(&s, w, h, fmt, 1, 0), AGX_OK);
    want = (uint8_t *)malloc((size_t)w * h * bpp);
    tagcopy = (uint8_t *)malloc(256);
    CHECK_EQ(agx_kmt_alloc_buffer(k, (uint64_t)pitch * h, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &src), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x20000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &dst), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, (uint64_t)pitch * h, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &rb), 0);
    CHECK_EQ(agx_kmt_lock(k, &dst, &cpu), 0);
    memset((uint8_t *)cpu + s.data_bytes, 0x7f, 256);            /* where a tag plane would be: must stay as it is */
    memcpy(tagcopy, (uint8_t *)cpu + s.data_bytes, 256);
    CHECK_EQ(agx_kmt_unlock(k, &dst), 0);
    memset(&cfg, 0, sizeof cfg);
    f = agx_front_create(k, &cfg);
    CHECK_EQ(agx_front_mem_register(f, &src), 0);
    CHECK_EQ(agx_front_mem_register(f, &dst), 0);
    CHECK_EQ(agx_front_mem_register(f, &rb), 0);
    for (pass = 0; pass < 2; pass++) {
        agx_copy_texture c;

        CHECK_EQ(agx_kmt_lock(k, &src, &cpu), 0);
        for (y = 0; y < h; y++)
            for (x = 0; x < pitch; x++)
                ((uint8_t *)cpu)[y * pitch + x] = pass ? 0xa5 : (uint8_t)(x * 7u + y * 3u + 1u);
        CHECK_EQ(agx_kmt_unlock(k, &src), 0);
        agx_flist_init(&fl, f, on_err, NULL);
        memset(&c, 0, sizeof c);
        c.dst_resource_id = 2; c.dst_width = w; c.dst_height = h; c.dst_format = dxgi; c.dst_va = dst.gpu_va; c.dst_layout = AGX_LAYOUT_COMPRESSED; c.dst_mips = 1;
        c.src_va = src.gpu_va; c.src_format = dxgi; c.src_width = w; c.src_height = h; c.src_depth = 1; c.src_row_pitch = pitch;
        if (pass) {
            c.has_box = 1; c.box[3] = (int32_t)bw; c.box[4] = (int32_t)bh; c.box[5] = 1;
            c.dst_x = bx; c.dst_y = by;
        }
        agx_flist_copy_texture(&fl, &c);
        CHECK_EQ(agx_flist_close(&fl), 0);
        {
            agx_flist *lists[1] = { &fl };
            uint64_t fence = 0;

            CHECK_EQ(agx_front_execute(f, NULL, lists, 1, &fence), 0);
        }
        agx_flist_free(&fl);
    }
    CHECK_EQ(agx_front_uploads_done(f), 2);
    for (y = 0; y < h; y++)
        for (x = 0; x < w * bpp; x++) {
            const int in_box = y >= by && y < by + bh && x >= bx * bpp && x < (bx + bw) * bpp;

            want[(size_t)y * w * bpp + x] = in_box ? 0xa5 : (uint8_t)(x * 7u + y * 3u + 1u);
        }
    CHECK_EQ(agx_kmt_lock(k, &dst, &cpu), 0);
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            bad += memcmp((const uint8_t *)cpu + agx_fbc_plain_off(&s, x, y), want + ((size_t)y * w + x) * bpp, bpp) != 0;
    CHECK_EQ(bad, 0u);
    CHECK_MEM((const uint8_t *)cpu + s.data_bytes, tagcopy, 256);
    CHECK_EQ(agx_kmt_unlock(k, &dst), 0);
    {   /* the readback of the rendered target decodes the same layout */
        agx_copy_readback c;
        agx_flist *lists[1] = { &fl };
        uint64_t fence = 0;

        agx_flist_init(&fl, f, on_err, NULL);
        memset(&c, 0, sizeof c);
        c.src_resource_id = 2; c.dst_resource_id = 3; c.src_va = dst.gpu_va; c.src_layout = AGX_LAYOUT_COMPRESSED; c.src_width = w; c.src_height = h; c.src_format = dxgi;
        c.dst_va = rb.gpu_va; c.dst_row_pitch = pitch; c.dst_format = dxgi;
        agx_flist_copy_readback(&fl, &c);
        CHECK_EQ(agx_flist_close(&fl), 0);
        CHECK_EQ(agx_front_execute(f, NULL, lists, 1, &fence), 0);
        agx_flist_free(&fl);
        CHECK_EQ(agx_kmt_lock(k, &rb, &cpu), 0);
        for (y = 0; y < h; y++)
            CHECK_MEM((const uint8_t *)cpu + (size_t)y * pitch, want + (size_t)y * w * bpp, (size_t)w * bpp);
        CHECK_EQ(agx_kmt_unlock(k, &rb), 0);
    }
    free(want);
    free(tagcopy);
    agx_front_destroy(f);
    agx_kmt_free(k, &src);
    agx_kmt_free(k, &dst);
    agx_kmt_free(k, &rb);
    agx_kmt_close(k);
}

TEST(upload_into_a_small_rendered_target_writes_plain_twiddled_texels)
{
    small_upload_case(2048, 8, 87);     /* DWM's 107 wall: BGRA8 2048x8 */
    small_upload_case(64, 4, 87);
    small_upload_case(8, 8, 28);
    small_upload_case(1, 1, 28);
    small_upload_case(13, 40, 87);
    small_upload_case(3, 2048, 61);     /* r8 */
}

/* GG1 item 1: agx_fmt_get against the tables the code already has (tex_formats, rt_formats, agx_front_format_bytes) and against the DXGI specification */
TEST(agx_fmt_agrees_with_the_generator_tables)
{
    for (uint32_t d = 0; d <= 140; d++) {
        const agx_fmt *f = agx_fmt_get(d);
        const agx_gen1_texfmt *tf = agx_gen1_tex_format(d);
        const agx_gen1_rtfmt *rf = agx_gen1_rt_format(d);
        const uint32_t fb = agx_front_format_bytes(d);

        if (tf) {
            CHECK(f != NULL);
            if (!f)
                continue;
            CHECK_EQ(f->bytes, tf->bpp);
            CHECK_EQ(f->bw, tf->bw > 1 ? tf->bw : 1u);
            CHECK_EQ(f->bh, tf->bw > 1 ? tf->bh : 1u);
            CHECK_EQ(f->cls == AGX_FMTC_BLOCK, tf->bw > 1);
            CHECK_EQ(agx_fmt_row_bytes(f, 37), agx_gen1_tex_row_bytes(tf, 37));
            CHECK_EQ(agx_fmt_rows(f, 37), agx_gen1_tex_rows(tf, 37));
        }
        if (rf) {
            CHECK(f != NULL);
            if (f)
                CHECK_EQ(f->bytes, rf->bpp);
        }
        if (fb) {
            CHECK(f != NULL);
            if (f)
                CHECK_EQ(f->bytes, fb);
        }
    }
}

TEST(agx_fmt_table_rows_follow_the_dxgi_specification)
{
    static const struct { uint32_t dxgi, bytes, bw; int alpha; uint32_t family; } spec[] = {
        { 2, 16, 1, 1, 1 }, { 6, 12, 1, 0, 5 }, { 10, 8, 1, 1, 9 }, { 16, 8, 1, 0, 15 }, { 20, 8, 1, 0, 19 }, { 24, 4, 1, 1, 23 }, { 26, 4, 1, 0, 26 }, { 28, 4, 1, 1, 27 }, { 32, 4, 1, 1, 27 },
        { 34, 4, 1, 0, 33 }, { 40, 4, 1, 0, 39 }, { 43, 4, 1, 0, 39 }, { 45, 4, 1, 0, 44 }, { 49, 2, 1, 0, 48 }, { 55, 2, 1, 0, 53 }, { 59, 2, 1, 0, 53 }, { 61, 1, 1, 0, 60 }, { 65, 1, 1, 1, 65 },
        { 67, 4, 1, 0, 67 }, { 68, 4, 2, 0, 68 }, { 71, 8, 4, 1, 70 }, { 74, 16, 4, 1, 73 }, { 77, 16, 4, 1, 76 }, { 80, 8, 4, 0, 79 }, { 83, 16, 4, 0, 82 }, { 85, 2, 1, 0, 85 },
        { 86, 2, 1, 1, 86 }, { 87, 4, 1, 1, 90 }, { 88, 4, 1, 0, 92 }, { 91, 4, 1, 1, 90 }, { 93, 4, 1, 0, 92 }, { 95, 16, 4, 0, 94 }, { 98, 16, 4, 1, 97 }, { 115, 2, 1, 1, 115 },
    };

    for (unsigned i = 0; i < sizeof spec / sizeof spec[0]; i++) {
        const agx_fmt *f = agx_fmt_get(spec[i].dxgi);

        CHECK(f != NULL);
        if (!f)
            continue;
        CHECK_EQ(f->dxgi, spec[i].dxgi);
        CHECK_EQ(f->bytes, spec[i].bytes);
        CHECK_EQ(f->bw, spec[i].bw);
        CHECK_EQ(f->has_alpha, spec[i].alpha);
        CHECK_EQ(f->family, spec[i].family);
    }
    CHECK(agx_fmt_get(0) == NULL);
    CHECK(agx_fmt_get(66) == NULL);                          /* R1_UNORM */
    for (uint32_t d = 100; d <= 114; d++)
        CHECK(agx_fmt_get(d) == NULL);                       /* planar / video */
    for (uint32_t d = 130; d <= 140; d++)
        CHECK(agx_fmt_get(d) == NULL);
    for (uint32_t d = 1; d <= 99; d++) {
        const agx_fmt *f = agx_fmt_get(d);

        if (d == 66)
            continue;
        CHECK(f != NULL);
        if (!f)
            continue;
        CHECK(f->bytes > 0);
        CHECK(f->family != 0);
        CHECK(agx_fmt_get(f->family) != NULL);
        CHECK(agx_fmt_get(f->family)->typeless || f->family == d);   /* a family is named by its typeless member, or by the format itself */
    }
}

TEST(agx_fmt_cpu_clear_pack)
{
    const float c[4] = { 1.0f, 0.5f, 0.0f, 2.0f };
    uint8_t o[16];
    const float f4[4] = { 1.5f, -2.0f, 0.25f, 65504.0f };
    uint16_t h[4];
    float fl[4];

    CHECK_EQ(agx_fmt_pack_rgba(agx_fmt_get(28), c, o), 4);
    CHECK_EQ(o[0], 255); CHECK_EQ(o[1], 128); CHECK_EQ(o[2], 0); CHECK_EQ(o[3], 255);
    CHECK_EQ(agx_fmt_pack_rgba(agx_fmt_get(87), c, o), 4);   /* BGRA: B first */
    CHECK_EQ(o[0], 0); CHECK_EQ(o[1], 128); CHECK_EQ(o[2], 255); CHECK_EQ(o[3], 255);
    CHECK_EQ(agx_fmt_pack_rgba(agx_fmt_get(88), c, o), 4);   /* BGRX: X = 0xff */
    CHECK_EQ(o[3], 255);
    CHECK_EQ(agx_fmt_pack_rgba(agx_fmt_get(61), c, o), 1);
    CHECK_EQ(o[0], 255);
    CHECK_EQ(agx_fmt_pack_rgba(agx_fmt_get(10), f4, o), 8);
    memcpy(h, o, 8);
    CHECK_EQ(h[0], 0x3e00); CHECK_EQ(h[1], 0xc000); CHECK_EQ(h[2], 0x3400); CHECK_EQ(h[3], 0x7bff);
    CHECK_EQ(agx_fmt_pack_rgba(agx_fmt_get(2), f4, o), 16);
    memcpy(fl, o, 16);
    CHECK(fl[0] == 1.5f && fl[1] == -2.0f && fl[3] == 65504.0f);
    CHECK_EQ(agx_fmt_pack_rgba(agx_fmt_get(30), c, o), 4);   /* UINT: integer values, clamped */
    CHECK_EQ(o[0], 1); CHECK_EQ(o[1], 0); CHECK_EQ(o[3], 2);
    CHECK_EQ(agx_fmt_pack_rgba(agx_fmt_get(29), c, o), 0);   /* sRGB: no trivial pack */
    {   /* SRGBCLR: the sRGB pack kind (agx_d11_clear_memonly copies the row and sets it); Wine clear_render_target_view_3d colours */
        const float s1[4] = { 0.1f, 0.5f, 0.3f, 0.75f }, s2[4] = { 0.0f, 1.0f, 0.0f, 0.5f };
        agx_fmt sf = *agx_fmt_get(29);

        sf.pack = AGX_FMTP_SRGB8; sf.nch = 4;
        CHECK_EQ(agx_fmt_pack_rgba(&sf, s1, o), 4);
        CHECK_EQ(o[0], 0x59); CHECK_EQ(o[1], 0xbc); CHECK_EQ(o[2], 0x95); CHECK_EQ(o[3], 0xbf);
        CHECK_EQ(agx_fmt_pack_rgba(&sf, s2, o), 4);
        CHECK_EQ(o[0], 0x00); CHECK_EQ(o[1], 0xff); CHECK_EQ(o[2], 0x00); CHECK_EQ(o[3], 0x80);
    }
    CHECK_EQ(agx_fmt_pack_rgba(agx_fmt_get(71), c, o), 0);   /* BC */
    CHECK_EQ(agx_fmt_pack_rgba(agx_fmt_get(40), c, o), 0);   /* depth */
}

/* RETWBOX: agx_gen1_tex_tw_box writes only the box, and the storage equals a whole-level swizzle of the changed rows byte for byte; "not applicable" (1) for a storage never swizzled as a whole, a block format */
TEST(retwbox_a_box_rewrite_equals_the_whole_level_swizzle_for_every_texel_size)
{
    static const struct { uint32_t dxgi; const char *name; } fm[] = { { AGX_DXGI_B8G8R8A8_UNORM, "bgra8" }, { AGX_DXGI_R8_UNORM, "r8" }, { AGX_DXGI_R16_FLOAT, "r16f" }, { AGX_DXGI_R16G16B16A16_FLOAT, "rgba16f" }, { AGX_DXGI_R32G32B32A32_FLOAT, "rgba32f" } };
    const uint32_t w = 200, h = 136, lv = 5;                                    /* not a power of two: partial tiles at the edges */
    uint32_t seed = 12345;

    for (unsigned fi = 0; fi < sizeof fm / sizeof fm[0]; fi++) {
        const agx_gen1_texfmt *tf = agx_gen1_tex_format(fm[fi].dxgi);
        uint8_t *lin, *a, *b;
        uint64_t chain, tw;

        CHECK(tf != NULL);
        if (!tf)
            continue;
        chain = agx_gen1_mip_chain_bytes(tf, w, h, lv);
        tw = agx_gen1_tex_pool_bytes(tf, w, h, lv);
        lin = (uint8_t *)malloc((size_t)chain);
        a = (uint8_t *)calloc(1, (size_t)tw);
        b = (uint8_t *)calloc(1, (size_t)tw);
        for (uint64_t i = 0; i < chain; i++) { seed = seed * 1664525u + 1013904223u; lin[i] = (uint8_t)(seed >> 24); }
        /* a storage never swizzled as a whole (tag plane zero): not applicable */
        CHECK_EQ(agx_gen1_tex_tw_box(tf, w, h, lv, 0, 0, 0, 8, 8, lin, agx_gen1_mip_pitch(tf, w, 0), a), 1);
        CHECK_EQ(agx_gen1_tex_tw_level(tf, w, h, lv, 0, lin, a), 0);
        CHECK_EQ(agx_gen1_tex_tw_level(tf, w, h, lv, 2, lin, a), 0);
        memcpy(b, a, (size_t)tw);
        for (unsigned round = 0; round < 12; round++) {                         /* change a box of level 0 / 2 in the rows, swizzle the box into b and the level into a */
            const uint32_t l = round % 2 ? 2u : 0u, lw = l ? w >> l : w, lh = l ? h >> l : h, pitch = agx_gen1_mip_pitch(tf, w, l);
            uint32_t x0, y0, x1, y1;
            uint8_t *rows = lin + agx_gen1_mip_offset(tf, w, h, l);

            seed = seed * 1664525u + 1013904223u; x0 = (seed >> 8) % lw;
            seed = seed * 1664525u + 1013904223u; y0 = (seed >> 8) % lh;
            seed = seed * 1664525u + 1013904223u; x1 = x0 + 1 + (seed >> 8) % (lw - x0);
            seed = seed * 1664525u + 1013904223u; y1 = y0 + 1 + (seed >> 8) % (lh - y0);
            if (round == 0) { x0 = 0; y0 = 0; x1 = lw; y1 = lh; }               /* the whole level once */
            if (round == 1) { x1 = x0 + 1; y1 = y0 + 1; }                        /* one texel */
            for (uint32_t y = y0; y < y1; y++)
                for (uint32_t i = 0; i < (x1 - x0) * tf->bpp; i++) { seed = seed * 1664525u + 1013904223u; rows[(uint64_t)y * pitch + (uint64_t)x0 * tf->bpp + i] = (uint8_t)(seed >> 24); }
            CHECK_EQ(agx_gen1_tex_tw_box(tf, w, h, lv, l, x0, y0, x1, y1, rows + (uint64_t)y0 * pitch + (uint64_t)x0 * tf->bpp, pitch, b), 0);
            CHECK_EQ(agx_gen1_tex_tw_level(tf, w, h, lv, l, lin, a), 0);
            CHECK(!memcmp(a, b, (size_t)tw));
        }
        CHECK_EQ(agx_gen1_tex_tw_box(tf, w, h, lv, 0, 0, 0, w + 1, 4, lin, agx_gen1_mip_pitch(tf, w, 0), b), -1);   /* outside the level */
        CHECK_EQ(agx_gen1_tex_tw_box(tf, w, h, lv, lv, 0, 0, 1, 1, lin, agx_gen1_mip_pitch(tf, w, 0), b), -1);     /* no such level */
        free(lin); free(a); free(b);
    }
    {   /* a block format: always the whole level */
        const agx_gen1_texfmt *bc1 = agx_gen1_tex_format(AGX_DXGI_BC1_UNORM);
        uint8_t row[64] = { 0 }, st[64] = { 0 };

        CHECK(bc1 != NULL);
        CHECK_EQ(agx_gen1_tex_tw_box(bc1, 64, 64, 1, 0, 0, 0, 4, 4, row, 32, st), 1);
    }
}

/* RETWBOX: with the bit, the second upload (a 64 x 32 box into a 1024 x 1024 BGRA8 chain of 11 levels, sampled in place twiddled) swizzles only the box and the storage ends up equal to a whole-level swizzle of the rows;
 * the first upload (storage never swizzled) takes the whole level.  Without the bit the same bytes come out */
static void retwbox_run(int bit)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_front_config cfg;
    agx_front *f;
    agx_kmt_alloc src, dst;
    void *cpu = NULL;
    agx_flist fl;
    agx_copy_texture c;
    const agx_gen1_texfmt *tf = agx_gen1_tex_format(AGX_DXGI_B8G8R8A8_UNORM);
    const uint32_t w = 1024, h = 1024, lv = 11, spitch = 1024 * 4;
    const uint64_t twoff = agx_gen1_tex_tw_offset(tf, w, h, lv), alloc = (agx_gen1_tex_tw_alloc(tf, w, h, lv) + 0xffffu) & ~0xffffull, pitch0 = agx_gen1_mip_pitch(tf, w, 0);
    uint8_t *expect;
    const uint64_t was = agx_gg_bits();

    agx_gg_set(bit ? (AGX_GG_DEFAULT | AGX_GG_RETWBOX) : (AGX_GG_DEFAULT & ~(uint64_t)AGX_GG_RETWBOX));
    CHECK(agx_gen1_tex_inplace_tw(tf, w, h, lv, 1));
    CHECK_EQ(agx_kmt_alloc_buffer(k, (uint64_t)spitch * h, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &src), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, alloc, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &dst), 0);
    CHECK_EQ(agx_kmt_lock(k, &src, &cpu), 0);
    for (uint32_t i = 0; i < spitch * h; i++)
        ((uint8_t *)cpu)[i] = (uint8_t)(i * 13u + (i >> 11));
    CHECK_EQ(agx_kmt_unlock(k, &src), 0);
    memset(&cfg, 0, sizeof cfg);
    f = agx_front_create(k, &cfg);
    CHECK_EQ(agx_front_mem_register(f, &src), 0);
    CHECK_EQ(agx_front_mem_register(f, &dst), 0);
    for (int step = 0; step < 2; step++) {
        agx_flist_init(&fl, f, on_err, NULL);
        memset(&c, 0, sizeof c);
        c.dst_resource_id = 2; c.dst_width = w; c.dst_height = h; c.dst_format = AGX_DXGI_B8G8R8A8_UNORM; c.dst_va = dst.gpu_va; c.dst_pitch = (uint32_t)pitch0; c.dst_layout = AGX_LAYOUT_LINEAR; c.dst_mips = lv;
        c.src_va = src.gpu_va; c.src_format = AGX_DXGI_B8G8R8A8_UNORM; c.src_depth = 1; c.src_row_pitch = spitch; c.dst_layers = 1;
        if (step == 0) {
            c.src_width = w; c.src_height = h;
        } else {                                                  /* a 64 x 32 box at (100, 50), other data in the source rows first */
            CHECK_EQ(agx_kmt_lock(k, &src, &cpu), 0);
            for (uint32_t i = 0; i < spitch * 32; i++)
                ((uint8_t *)cpu)[i] = (uint8_t)(i * 7u + 99u);
            CHECK_EQ(agx_kmt_unlock(k, &src), 0);
            c.src_width = 64; c.src_height = 32; c.dst_x = 100; c.dst_y = 50;
        }
        agx_flist_copy_texture(&fl, &c);
        CHECK_EQ(agx_flist_close(&fl), 0);
        {
            agx_flist *lists[1] = { &fl };
            uint64_t fence = 0;

            CHECK_EQ(agx_front_execute(f, NULL, lists, 1, &fence), 0);
        }
        agx_flist_free(&fl);
        if (step == 0 || step == 1) {                             /* the last tag byte is the witness: a whole-level swizzle rewrites the tag plane, a box does not */
            const uint64_t last = twoff + agx_gen1_tex_pool_bytes(tf, w, h, lv) - 1;

            CHECK_EQ(agx_kmt_lock(k, &dst, &cpu), 0);
            if (step == 0)
                ((uint8_t *)cpu)[last] = 0xaa;
            else {
                CHECK_EQ(((uint8_t *)cpu)[last], bit ? 0xaa : tf->raw_tag);
                ((uint8_t *)cpu)[last] = tf->raw_tag;
            }
            CHECK_EQ(agx_kmt_unlock(k, &dst), 0);
        }
    }
    CHECK_EQ(agx_front_uploads_done(f), 2);
    CHECK_EQ(agx_kmt_lock(k, &dst, &cpu), 0);
    expect = (uint8_t *)calloc(1, (size_t)agx_gen1_tex_pool_bytes(tf, w, h, lv));
    CHECK(expect != NULL);
    CHECK_EQ(agx_gen1_tex_tw_level(tf, w, h, lv, 0, (const uint8_t *)cpu, expect), 0);
    CHECK(!memcmp((const uint8_t *)cpu + twoff, expect, (size_t)agx_gen1_tex_pool_bytes(tf, w, h, lv)));
    CHECK(((const uint8_t *)cpu)[twoff + agx_gen1_tex_pool_bytes(tf, w, h, lv) - 1] == tf->raw_tag || tf->raw_tag != 0);
    CHECK_EQ(agx_kmt_unlock(k, &dst), 0);
    free(expect);
    agx_front_destroy(f);
    agx_kmt_free(k, &src);
    agx_kmt_free(k, &dst);
    agx_kmt_close(k);
    agx_gg_set(was);
}

TEST(retwbox_upload_of_a_box_equals_the_whole_level_swizzle_with_the_bit_clear_and_set)
{
    retwbox_run(0);
    retwbox_run(1);
}
