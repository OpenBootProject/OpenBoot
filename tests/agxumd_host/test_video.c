// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of the video processor (VIDEO.md step 2): the caps rules and the CPU conversion of agxumd_video.c, and the blit through agx_front_video_blit on the kmt fake
 * (linear, NV12 and compressed surfaces).  The DDI tables around them (agxumd_ddi_video.c) include the Windows headers: the Windows scene gate drives those (video_* scenes). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_video.h"
#include "agxumd_front.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_scene.h"
#include "agxumd_d3d11.h"
#include "agx_fbc.h"

#define NV12 AGX_VID_DXGI_NV12
#define BGRA AGX_DXGI_B8G8R8A8_UNORM
#define RGBA AGX_DXGI_R8G8B8A8_UNORM
#define BGRX AGX_DXGI_B8G8R8X8_UNORM

TEST(video_formats_and_colour_spaces_are_the_documented_set)
{
    CHECK(agx_vid_input_format(BGRA) && agx_vid_input_format(RGBA) && agx_vid_input_format(BGRX) && agx_vid_input_format(NV12));
    CHECK(!agx_vid_input_format(104) && !agx_vid_input_format(107) && !agx_vid_input_format(AGX_DXGI_R16G16B16A16_FLOAT));   /* P010, YUY2, FP16: not built */
    CHECK(agx_vid_output_format(BGRA) && agx_vid_output_format(RGBA) && agx_vid_output_format(BGRX));
    CHECK(!agx_vid_output_format(NV12) && !agx_vid_output_format(AGX_DXGI_R10G10B10A2_UNORM));
    CHECK(agx_vid_colorspace_ok(NV12, AGX_VID_CS_YCBCR_STUDIO_G22_P709) && agx_vid_colorspace_ok(NV12, AGX_VID_CS_YCBCR_STUDIO_G22_P601));
    CHECK(!agx_vid_colorspace_ok(NV12, AGX_VID_CS_RGB_FULL_G22_P709) && !agx_vid_colorspace_ok(BGRA, AGX_VID_CS_YCBCR_STUDIO_G22_P709));
    CHECK(!agx_vid_colorspace_ok(BGRA, 1) && !agx_vid_colorspace_ok(NV12, 10));                                              /* G10 / P2020: no */
    CHECK(agx_vid_process_supported(NV12, 8, 1920, 1080, BGRA, 0));
    CHECK(!agx_vid_process_supported(NV12, 8, 1921, 1080, BGRA, 0));                                                          /* odd NV12 width */
    CHECK(!agx_vid_process_supported(BGRA, 0, 16385, 16, BGRA, 0));
    CHECK(!agx_vid_process_supported(BGRA, 0, 64, 64, NV12, 8));
}

TEST(video_format_support_bits_name_the_processor_formats)
{
    const uint64_t was = agx_gg_bits();

    agx_gg_set(AGX_GG_DEFAULT);                     /* GGRETIRE7: VIDEO11 is unconditional; the bit-clear shape (NV12 is no processor output) is gone */
    CHECK(agx_format_support(BGRA) & AGX_FSUP_VP_INPUT);
    CHECK(agx_format_support(BGRA) & AGX_FSUP_VP_OUTPUT);
    CHECK(agx_format_support(NV12) & AGX_FSUP_VP_INPUT);
    CHECK(!(agx_format_support(NV12) & (AGX_FSUP_RENDERTARGET | AGX_FSUP_SHADER_SAMPLE)));   /* no plane SRV */
    CHECK(agx_format_support(NV12) & AGX_FSUP_DECODER_OUTPUT);                              /* AVD-WDDM.md B2: the D3D12 decode output ... */
    CHECK(!(agx_format_support(BGRA) & AGX_FSUP_DECODER_OUTPUT));
    CHECK_EQ(agx_vid_nv12_uv_offset(1920, 1080), 1920ull * 1088);                                                      /* AVD-WDDM.md 2.4: CbCr after align32(H) rows */
    CHECK_EQ(agx_vid_nv12_bytes(192, 144), 192ull * 160 * 3 / 2);
    CHECK(!(agx_format_support(AGX_DXGI_R16G16B16A16_FLOAT) & (AGX_FSUP_VP_INPUT | AGX_FSUP_VP_OUTPUT)));
    CHECK(agx_format_support(NV12) & AGX_FSUP_VP_OUTPUT);
    agx_gg_set(was);
}

TEST(video_ycbcr_reference_colours)
{
    uint8_t c[3];

    agx_vid_ycbcr_to_rgb(AGX_VID_CS_YCBCR_STUDIO_G22_P709, 16, 128, 128, c);  CHECK(c[0] == 0 && c[1] == 0 && c[2] == 0);
    agx_vid_ycbcr_to_rgb(AGX_VID_CS_YCBCR_STUDIO_G22_P709, 235, 128, 128, c); CHECK(c[0] == 255 && c[1] == 255 && c[2] == 255);
    agx_vid_ycbcr_to_rgb(AGX_VID_CS_YCBCR_FULL_G22_P601, 128, 128, 128, c);   CHECK(c[0] == 128 && c[1] == 128 && c[2] == 128);
    /* BT.709 studio red (Y 63 Cb 102 Cr 240, the ITU-R BT.709 colour bar value): R near 255, G and B near 0 */
    agx_vid_ycbcr_to_rgb(AGX_VID_CS_YCBCR_STUDIO_G22_P709, 63, 102, 240, c);  CHECK(c[0] >= 253 && c[1] <= 2 && c[2] <= 2);
    /* BT.601 studio red (Y 81 Cb 90 Cr 240) */
    agx_vid_ycbcr_to_rgb(AGX_VID_CS_YCBCR_STUDIO_G22_P601, 81, 90, 240, c);   CHECK(c[0] >= 253 && c[1] <= 2 && c[2] <= 2);
}

/* VIDEO11FIX: Wine test_h264_decoder (VIDEO11 on) FAILed 1 because the config query of an unlisted profile is refused by the runtime; the table lists H.264 VLD no-FGT on NV12 with the one DXVA config the test checks */
TEST(video_decoder_lists_h264_nofgt_nv12_with_the_dxva_config)
{
    static const uint8_t nofgt[16] = {0x68, 0xbe, 0x81, 0x1b, 0xc7, 0xa0, 0xd3, 0x11, 0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5};
    static const uint8_t noenc[16] = {0xd0, 0xbe, 0x81, 0x1b, 0xc7, 0xa0, 0xd3, 0x11, 0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5};
    uint8_t g[16], other[16];
    agx_vid_dec_cfg c;

    CHECK(agx_vid_dec_profile_count() == 1);
    CHECK(agx_vid_dec_profile(0, g) == 0 && memcmp(g, nofgt, 16) == 0);
    CHECK(agx_vid_dec_profile(1, g) == -1);
    CHECK(agx_vid_dec_format_ok(nofgt, NV12) && !agx_vid_dec_format_ok(nofgt, BGRA));
    memset(other, 0xcc, sizeof other);
    CHECK(!agx_vid_dec_format_ok(other, NV12));
    CHECK(agx_vid_dec_config_count(nofgt, NV12) == 1 && agx_vid_dec_config_count(other, NV12) == 0 && agx_vid_dec_config_count(nofgt, BGRA) == 0);
    CHECK(agx_vid_dec_config(nofgt, NV12, 1, &c) == -1 && agx_vid_dec_config(other, NV12, 0, &c) == -1);
    CHECK(agx_vid_dec_config(nofgt, NV12, 0, &c) == 0);
    CHECK(memcmp(c.bitstream_enc, noenc, 16) == 0 && memcmp(c.mbcontrol_enc, noenc, 16) == 0 && memcmp(c.residdiff_enc, noenc, 16) == 0);
    CHECK(c.bitstream_raw == 2 && c.residdiff_accel == 1 && c.host_inverse_scan == 1 && c.specific_idct == 2);
    CHECK(c.mbcontrol_raster == 0 && c.residdiff_host == 0 && c.spatial_resid8 == 0 && c.resid8_subtraction == 0 && c.spatial_host_clip == 0);
    CHECK(c.spatial_resid_interleaved == 0 && c.intra_resid_unsigned == 0 && c.grouped_coefs == 0 && c.decoder_specific == 0);
}

static void base_blit(agx_video_blit *b, uint32_t sfmt, uint32_t sw, uint32_t sh, uint32_t dfmt, uint32_t dw, uint32_t dh)
{
    memset(b, 0, sizeof *b);
    b->src.format = sfmt; b->src.width = sw; b->src.height = sh; b->src.pitch = sfmt == NV12 ? sw : sw * 4;
    b->dst.format = dfmt; b->dst.width = dw; b->dst.height = dh; b->dst.pitch = dw * 4;
    b->src_rect.right = (int32_t)sw; b->src_rect.bottom = (int32_t)sh;
    b->dst_rect.right = (int32_t)dw; b->dst_rect.bottom = (int32_t)dh;
    b->src_cs = sfmt == NV12 ? AGX_VID_CS_YCBCR_STUDIO_G22_P709 : AGX_VID_CS_RGB_FULL_G22_P709;
    b->dst_cs = AGX_VID_CS_RGB_FULL_G22_P709;
    b->alpha_opaque = 1;
}

TEST(video_convert_copies_bgra_one_to_one_and_swaps_to_rgba)
{
    agx_video_blit b;
    uint8_t src[8 * 4 * 4], dst[8 * 4 * 4];
    const char *why = NULL;

    for (size_t i = 0; i < sizeof src; i++)
        src[i] = (uint8_t)(i * 13 + 1);
    for (size_t i = 3; i < sizeof src; i += 4)
        src[i] = 255;
    base_blit(&b, BGRA, 8, 4, BGRA, 8, 4);
    memset(dst, 0, sizeof dst);
    CHECK_EQ(agx_vid_convert(&b, src, 32, NULL, 0, dst, 32, &why), 0);
    CHECK_MEM(dst, src, sizeof src);
    b.dst.format = RGBA;
    CHECK_EQ(agx_vid_convert(&b, src, 32, NULL, 0, dst, 32, &why), 0);
    for (size_t i = 0; i < sizeof src; i += 4)
        CHECK(dst[i] == src[i + 2] && dst[i + 1] == src[i + 1] && dst[i + 2] == src[i] && dst[i + 3] == 255);
}

TEST(video_convert_scales_by_nearest_texel_and_fills_the_target_outside_the_destination)
{
    agx_video_blit b;
    uint8_t src[2 * 2 * 4] = { 10, 20, 30, 255,  40, 50, 60, 255,  70, 80, 90, 255,  100, 110, 120, 255 };
    uint8_t dst[8 * 8 * 4];
    const char *why = NULL;

    base_blit(&b, BGRA, 2, 2, BGRA, 8, 8);
    b.dst_rect.left = 2; b.dst_rect.top = 2; b.dst_rect.right = 6; b.dst_rect.bottom = 6;           /* 2x2 -> 4x4 in the middle */
    b.target_rect.left = 1; b.target_rect.top = 1; b.target_rect.right = 7; b.target_rect.bottom = 7;
    b.background[0] = 1.0f; b.background[1] = 0.0f; b.background[2] = 0.0f; b.background[3] = 1.0f;  /* red */
    memset(dst, 0xEE, sizeof dst);
    CHECK_EQ(agx_vid_convert(&b, src, 8, NULL, 0, dst, 32, &why), 0);
    CHECK_EQ(dst[0], 0xEE);                                                       /* (0,0): outside the target, kept */
    CHECK(dst[(1 * 8 + 1) * 4 + 0] == 0 && dst[(1 * 8 + 1) * 4 + 2] == 255);        /* (1,1): background red in BGRA */
    CHECK_MEM(&dst[(2 * 8 + 2) * 4], &src[0], 4);                                   /* (2,2), (3,3) <- texel (0,0) */
    CHECK_MEM(&dst[(3 * 8 + 3) * 4], &src[0], 4);
    CHECK_MEM(&dst[(2 * 8 + 5) * 4], &src[4], 4);                                   /* (5,2) <- texel (1,0) */
    CHECK_MEM(&dst[(5 * 8 + 5) * 4], &src[12], 4);                                  /* (5,5) <- texel (1,1) */
}

TEST(video_convert_refuses_what_the_processor_does_not_do)
{
    agx_video_blit b;
    uint8_t px[64];
    const char *why = NULL;

    base_blit(&b, BGRA, 4, 4, BGRA, 4, 4);
    b.src_rect.right = 5;
    CHECK_EQ(agx_vid_convert(&b, px, 16, NULL, 0, px, 16, &why), -1);
    CHECK(why && why[0]);
    base_blit(&b, NV12, 3, 4, BGRA, 4, 4);
    CHECK_EQ(agx_vid_blit_check(&b, &why), -1);
    base_blit(&b, BGRA, 4, 4, BGRA, 4, 4);
    b.src_cs = AGX_VID_CS_YCBCR_STUDIO_G22_P709;
    CHECK_EQ(agx_vid_blit_check(&b, &why), -1);
}

/* ---------------- through the front, on the kmt fake ---------------- */

typedef struct vfx { agx_kmt *k; agx_front *f; } vfx;

static void vfx_open(vfx *x)
{
    agx_front_config cfg;

    memset(x, 0, sizeof *x);
    x->k = agx_kmt_fake_open();
    memset(&cfg, 0, sizeof cfg);
    x->f = agx_front_create(x->k, &cfg);
    CHECK(x->f != NULL);
}

static void vfx_close(vfx *x)
{
    agx_front_destroy(x->f);
    agx_kmt_close(x->k);
}

static agx_kmt_alloc vfx_mem(vfx *x, size_t bytes, uint32_t kind, const uint8_t *init)
{
    agx_kmt_alloc a;
    void *cpu = NULL;

    CHECK_EQ(agx_kmt_alloc_buffer(x->k, bytes, kind, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &a), 0);
    CHECK_EQ(agx_kmt_lock(x->k, &a, &cpu), 0);
    if (init)
        memcpy(cpu, init, bytes);
    else
        memset(cpu, 0, bytes);
    CHECK_EQ(agx_kmt_unlock(x->k, &a), 0);
    CHECK_EQ(agx_front_mem_register(x->f, &a), 0);
    return a;
}

static void vfx_read(vfx *x, agx_kmt_alloc *a, void *out, size_t n)
{
    void *cpu = NULL;

    CHECK_EQ(agx_kmt_lock(x->k, a, &cpu), 0);
    memcpy(out, cpu, n);
    CHECK_EQ(agx_kmt_unlock(x->k, a), 0);
}

/* an NV12 16x8 frame: Y ramps, CbCr = the BT.709 red, then converted into a linear BGRA output and compared with agx_vid_ycbcr_to_rgb per pixel */
TEST(video_blit_nv12_into_a_linear_bgra_texture)
{
    vfx x;
    const uint32_t w = 16, h = 8, pitch = 64;
    uint8_t *nv = calloc(1, agx_vid_nv12_bytes(pitch, h)), out[16 * 8 * 4];
    agx_kmt_alloc s, d;
    agx_video_blit b;
    char why[200];

    for (uint32_t y = 0; y < h; y++)
        for (uint32_t xx = 0; xx < w; xx++)
            nv[y * pitch + xx] = (uint8_t)(16 + xx * 12 + y);
    for (uint32_t y = 0; y < h / 2; y++)
        for (uint32_t xx = 0; xx < w / 2; xx++) {
            nv[pitch * h + y * pitch + xx * 2] = (uint8_t)(102 + xx);
            nv[pitch * h + y * pitch + xx * 2 + 1] = (uint8_t)(240 - y);
        }
    vfx_open(&x);
    s = vfx_mem(&x, agx_vid_nv12_bytes(pitch, h), AGX_ALLOC_KIND_BUFFER, nv);
    d = vfx_mem(&x, sizeof out, AGX_ALLOC_KIND_BUFFER, NULL);
    base_blit(&b, NV12, w, h, BGRA, w, h);
    b.src.pitch = pitch; b.src.va = s.gpu_va; b.src.uv_offset = (uint64_t)pitch * h;
    b.dst.va = d.gpu_va;
    CHECK_EQ(agx_front_video_blit(x.f, &b, why, sizeof why), 0);
    CHECK_EQ(agx_front_video_blits(x.f), 1);
    vfx_read(&x, &d, out, sizeof out);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t xx = 0; xx < w; xx++) {
            uint8_t rgb[3];
            const uint8_t *c = nv + pitch * h + (y / 2) * pitch + (xx / 2) * 2;
            const uint8_t *o = out + (y * w + xx) * 4;

            agx_vid_ycbcr_to_rgb(AGX_VID_CS_YCBCR_STUDIO_G22_P709, nv[y * pitch + xx], c[0], c[1], rgb);
            CHECK(o[0] == rgb[2] && o[1] == rgb[1] && o[2] == rgb[0] && o[3] == 255);
        }
    vfx_close(&x);
    free(nv);
}

/* a compressed 64x64 BGRA render target as the output: decoded, the blit lands in the target rectangle, encoded back; the rest of the target keeps its pixels */
TEST(video_blit_into_a_compressed_target_keeps_the_pixels_outside_the_target_rectangle)
{
    vfx x;
    struct agx_fbc_surf sf;
    uint8_t *img = malloc(64 * 64 * 4), *back = malloc(64 * 64 * 4), src[4 * 4 * 4], *raw = NULL;
    agx_kmt_alloc s, rt;
    agx_video_blit b;
    char why[200];
    void *cpu = NULL;

    for (size_t i = 0; i < 64 * 64 * 4; i++)
        img[i] = (uint8_t)(i * 5);
    for (size_t i = 0; i < sizeof src; i++)
        src[i] = (uint8_t)(200 + i);
    vfx_open(&x);
    CHECK_EQ(agx_fbc_layout(&sf, 64, 64, AGX_FBC_BGRA8, 1, 1), AGX_OK);
    rt = vfx_mem(&x, sf.data_bytes + sf.tag_bytes, AGX_ALLOC_KIND_TARGET, NULL);
    CHECK_EQ(agx_kmt_lock(x.k, &rt, &cpu), 0);
    raw = cpu;
    CHECK_EQ(agx_fbc_encode(&sf, img, 64 * 64 * 4, 1, raw, sf.data_bytes, raw + sf.data_bytes, sf.tag_bytes), AGX_OK);
    CHECK_EQ(agx_kmt_unlock(x.k, &rt), 0);
    s = vfx_mem(&x, sizeof src, AGX_ALLOC_KIND_BUFFER, src);
    base_blit(&b, BGRA, 4, 4, BGRA, 64, 64);
    b.src.va = s.gpu_va;
    b.dst.va = rt.gpu_va; b.dst.layout = AGX_LAYOUT_COMPRESSED;
    b.dst_rect.left = 8; b.dst_rect.top = 8; b.dst_rect.right = 12; b.dst_rect.bottom = 12;
    b.target_rect = b.dst_rect;
    b.alpha_opaque = 0;
    CHECK_EQ(agx_front_video_blit(x.f, &b, why, sizeof why), 0);
    CHECK_EQ(agx_kmt_lock(x.k, &rt, &cpu), 0);
    raw = cpu;
    CHECK_EQ(agx_fbc_decode(&sf, raw, sf.data_bytes, raw + sf.data_bytes, sf.tag_bytes, back, 64 * 64 * 4, NULL), AGX_OK);
    CHECK_EQ(agx_kmt_unlock(x.k, &rt), 0);
    for (uint32_t y = 0; y < 64; y++)
        for (uint32_t xx = 0; xx < 64; xx++) {
            const size_t o = ((size_t)y * 64 + xx) * 4;

            if (xx >= 8 && xx < 12 && y >= 8 && y < 12)
                CHECK_MEM(back + o, src + ((y - 8) * 4 + (xx - 8)) * 4, 4);
            else
                CHECK_MEM(back + o, img + o, 4);
        }
    vfx_close(&x);
    free(img);
    free(back);
}

TEST(video_blit_of_unregistered_memory_fails_with_a_reason)
{
    vfx x;
    agx_video_blit b;
    char why[200];

    vfx_open(&x);
    base_blit(&b, BGRA, 4, 4, BGRA, 4, 4);
    b.src.va = 0x123450000ull; b.dst.va = 0x223450000ull;
    CHECK_EQ(agx_front_video_blit(x.f, &b, why, sizeof why), -1);
    CHECK(strstr(why, "not a registered allocation") != NULL);
    CHECK_EQ(agx_front_video_blits(x.f), 0);
    vfx_close(&x);
}

/* VIDEO11 C3: NV12 as the processor output: a constant-colour NV12 16x16 copied to a 8x8 NV12 (nearest scale) keeps Y / Cb / Cr within the round trip; BGRA red -> NV12 BT.709 studio */
TEST(video_nv12_output_scales_nv12_and_encodes_rgb)
{
    uint8_t sy[16 * 16], suv[16 * 8], dy[8 * 8], duv[8 * 4];
    uint8_t rgbx[16 * 16 * 4];
    agx_video_blit b;
    const char *why = "";
    uint32_t i;

    memset(sy, 90, sizeof sy);
    for (i = 0; i < sizeof suv; i += 2) { suv[i] = 100; suv[i + 1] = 170; }
    memset(&b, 0, sizeof b);
    b.src.format = NV12; b.src.width = 16; b.src.height = 16; b.dst.format = NV12; b.dst.width = 8; b.dst.height = 8;
    b.src_rect.right = 16; b.src_rect.bottom = 16; b.dst_rect.right = 8; b.dst_rect.bottom = 8;
    b.src_cs = AGX_VID_CS_YCBCR_STUDIO_G22_P709; b.dst_cs = AGX_VID_CS_YCBCR_STUDIO_G22_P709;
    b.alpha_opaque = 1;
    CHECK_EQ(agx_vid_convert_nv12(&b, sy, 16, suv, 16, dy, 8, duv, 8, &why), 0);
    for (i = 0; i < sizeof dy; i++)
        CHECK(dy[i] >= 89 && dy[i] <= 91);
    for (i = 0; i < sizeof duv; i += 2)
        CHECK(duv[i] >= 99 && duv[i] <= 101 && duv[i + 1] >= 169 && duv[i + 1] <= 171);
    for (i = 0; i < sizeof rgbx; i += 4) { rgbx[i] = 0; rgbx[i + 1] = 0; rgbx[i + 2] = 255; rgbx[i + 3] = 255; }   /* BGRA red */
    memset(&b, 0, sizeof b);
    b.src.format = BGRA; b.src.width = 16; b.src.height = 16; b.dst.format = NV12; b.dst.width = 8; b.dst.height = 8;
    b.src_rect.right = 16; b.src_rect.bottom = 16; b.dst_rect.right = 8; b.dst_rect.bottom = 8;
    b.src_cs = AGX_VID_CS_RGB_FULL_G22_P709; b.dst_cs = AGX_VID_CS_YCBCR_STUDIO_G22_P709;
    CHECK_EQ(agx_vid_convert_nv12(&b, rgbx, 64, NULL, 0, dy, 8, duv, 8, &why), 0);
    CHECK(dy[0] >= 62 && dy[0] <= 64);                 /* BT.709 studio Y of full red = 16 + 219 * 0.2126 = 62.6 */
    CHECK(duv[0] >= 100 && duv[0] <= 102 && duv[1] == 240);
    b.dst.width = 7;
    CHECK_EQ(agx_vid_convert_nv12(&b, rgbx, 64, NULL, 0, dy, 8, duv, 8, &why), -1);
}

/* ---- VIDGPU: the constants of the GPU pass (agx_vid_gpu_params) run through a C twin of tools/videoblit/videoblit.hlsl and compared with the CPU converter (agx_vid_convert) ---- */
static float vg_tex(const uint8_t *p, uint32_t w, uint32_t h, uint32_t pitch, uint32_t nc, uint32_t ch, float u, float v)   /* bilinear, clamp to the edge texel, texel centres at (i + 0.5) / w */
{
    const float fx = u * (float)w - 0.5f, fy = v * (float)h - 0.5f;
    int x0 = (int)(fx < 0 ? fx - 1 : fx), y0 = (int)(fy < 0 ? fy - 1 : fy);
    float ax, ay, t[2][2];

    if ((float)x0 > fx) x0--;
    if ((float)y0 > fy) y0--;
    ax = fx - (float)x0; ay = fy - (float)y0;
    for (int j = 0; j < 2; j++)
        for (int i = 0; i < 2; i++) {
            int xx = x0 + i, yy = y0 + j;

            xx = xx < 0 ? 0 : xx >= (int)w ? (int)w - 1 : xx;
            yy = yy < 0 ? 0 : yy >= (int)h ? (int)h - 1 : yy;
            t[j][i] = p[(size_t)yy * pitch + (size_t)xx * nc + ch] / 255.0f;
        }
    return (t[0][0] * (1 - ax) + t[0][1] * ax) * (1 - ay) + (t[1][0] * (1 - ax) + t[1][1] * ax) * ay;
}

static void vg_shade(const agx_vid_gpu_consts *k, const uint8_t *yp, const uint8_t *cp, uint32_t w, uint32_t h, uint32_t pitch, float px, float py, float out[4])
{
    const float *g = k->g, *c = k->c;
    float u, v, y, cb, cr, rgb[3];
    int i;

    if (px < g[4] || py < g[5] || px >= g[6] || py >= g[7]) {
        for (int q = 0; q < 3; q++) out[q] = c[q] * c[12] + c[13];
        out[3] = c[7] > 0.5f ? 1.0f : c[3];
        return;
    }
    u = px * g[0] + g[2]; v = py * g[1] + g[3];
    u = u < g[8] ? g[8] : u > g[10] ? g[10] : u;
    v = v < g[9] ? g[9] : v > g[11] ? g[11] : v;
    y = (vg_tex(yp, w, h, pitch, 1, 0, u, v) - c[4]) * c[5];
    cb = (vg_tex(cp, w / 2, h / 2, pitch, 2, 0, u, v) - 0.50196078431f) * c[6];
    cr = (vg_tex(cp, w / 2, h / 2, pitch, 2, 1, u, v) - 0.50196078431f) * c[6];
    rgb[0] = y + c[8] * cr; rgb[1] = y - c[9] * cb - c[10] * cr; rgb[2] = y + c[11] * cb;
    for (i = 0; i < 3; i++) {
        float s = rgb[i] < 0 ? 0 : rgb[i] > 1 ? 1 : rgb[i];

        out[i] = s * c[12] + c[13];
    }
    out[3] = 1.0f;
}

TEST(vidgpu_constants_reproduce_the_cpu_converter_on_flat_planes_for_every_colour_space_scale_and_background)
{
    static const uint32_t scs[] = { AGX_VID_CS_YCBCR_FULL_G22_P709_X601, AGX_VID_CS_YCBCR_STUDIO_G22_P601, AGX_VID_CS_YCBCR_FULL_G22_P601, AGX_VID_CS_YCBCR_STUDIO_G22_P709, AGX_VID_CS_YCBCR_FULL_G22_P709 };
    static const uint32_t dcs[] = { AGX_VID_CS_RGB_FULL_G22_P709, AGX_VID_CS_RGB_STUDIO_G22_P709 };
    static const struct { uint8_t y, cb, cr; } col[] = { { 16, 128, 128 }, { 235, 128, 128 }, { 81, 90, 240 }, { 63, 102, 240 }, { 128, 200, 60 }, { 200, 30, 220 }, { 0, 0, 0 }, { 255, 255, 255 } };
    const uint32_t W = 32, H = 16, DW = 48, DH = 40, P = 64;
    uint8_t yp[64 * 16], cp[64 * 8], *dst = (uint8_t *)calloc(1, (size_t)DW * DH * 4);
    unsigned worst = 0;

    for (unsigned si = 0; si < 5; si++)
        for (unsigned di = 0; di < 2; di++)
            for (unsigned ci = 0; ci < sizeof col / sizeof col[0]; ci++)
                for (unsigned shape = 0; shape < 3; shape++) {
                    agx_video_blit b;
                    agx_vid_gpu_consts k;
                    agx_vid_rect tg;
                    const char *why = NULL;

                    memset(yp, col[ci].y, sizeof yp);
                    for (unsigned i = 0; i < sizeof cp; i += 2) { cp[i] = col[ci].cb; cp[i + 1] = col[ci].cr; }
                    memset(&b, 0, sizeof b);
                    b.src.format = NV12; b.src.width = W; b.src.height = H;
                    b.dst.format = BGRA; b.dst.width = DW; b.dst.height = DH;
                    b.src_cs = scs[si]; b.dst_cs = dcs[di];
                    b.src_rect.right = (int32_t)W; b.src_rect.bottom = (int32_t)H;
                    b.dst_rect.right = (int32_t)DW; b.dst_rect.bottom = (int32_t)DH;
                    b.alpha_opaque = 1;
                    if (shape == 1) { b.src_rect.left = 4; b.src_rect.top = 2; b.src_rect.right = 28; b.src_rect.bottom = 14; b.dst_rect.left = 5; b.dst_rect.top = 3; b.dst_rect.right = 41; b.dst_rect.bottom = 33; }
                    if (shape == 2) { b.dst_rect.left = 8; b.dst_rect.top = 6; b.dst_rect.right = 40; b.dst_rect.bottom = 30; b.background[0] = 0.25f; b.background[1] = 0.5f; b.background[2] = 0.75f; b.background[3] = 0.5f; b.alpha_opaque = 0; }
                    CHECK_EQ(agx_vid_gpu_params(&b, &k, &tg, &why), 0);
                    memset(dst, 0, (size_t)DW * DH * 4);
                    CHECK_EQ(agx_vid_convert(&b, yp, P, cp, P, dst, DW * 4, &why), 0);
                    for (uint32_t y = 0; y < DH; y++)
                        for (uint32_t x = 0; x < DW; x++) {
                            float o[4];
                            const uint8_t *d = dst + ((size_t)y * DW + x) * 4;      /* BGRA */
                            const int want[4] = { d[2], d[1], d[0], d[3] };

                            vg_shade(&k, yp, cp, W, H, P, (float)x + 0.5f, (float)y + 0.5f, o);
                            for (int q = 0; q < 4; q++) {
                                const int got = (int)(o[q] * 255.0f + 0.5f), diff = got > want[q] ? got - want[q] : want[q] - got;

                                if ((unsigned)diff > worst)
                                    worst = (unsigned)diff;
                                if (diff > 2 && (x + y) < 3) fprintf(stderr, "vg: si %u di %u ci %u shape %u px %u,%u ch %d got %d want %d\n", si, di, ci, shape, x, y, q, got, want[q]);
                                CHECK(diff <= 2);
                            }
                        }
                }
    CHECK(worst <= 2);
    free(dst);
}

TEST(vidgpu_params_refuse_what_the_pass_does_not_serve)
{
    agx_video_blit b;
    agx_vid_gpu_consts k;
    agx_vid_rect tg;
    const char *why = NULL;

    memset(&b, 0, sizeof b);
    b.src.format = BGRA; b.src.width = 16; b.src.height = 16; b.dst.format = BGRA; b.dst.width = 16; b.dst.height = 16;
    b.src_cs = AGX_VID_CS_RGB_FULL_G22_P709; b.dst_cs = AGX_VID_CS_RGB_FULL_G22_P709;
    b.src_rect.right = 16; b.src_rect.bottom = 16; b.dst_rect.right = 16; b.dst_rect.bottom = 16;
    CHECK_EQ(agx_vid_gpu_params(&b, &k, &tg, &why), -1);                      /* an RGB source: the CPU path */
    b.src.format = NV12; b.src_cs = AGX_VID_CS_YCBCR_STUDIO_G22_P709;
    CHECK_EQ(agx_vid_gpu_params(&b, &k, &tg, &why), 0);
    CHECK(tg.left == 0 && tg.top == 0 && tg.right == 16 && tg.bottom == 16);   /* no target rectangle = the whole output */
    b.target_rect.left = 2; b.target_rect.top = 2; b.target_rect.right = 10; b.target_rect.bottom = 12;
    CHECK_EQ(agx_vid_gpu_params(&b, &k, &tg, &why), 0);
    CHECK(tg.left == 2 && tg.top == 2 && tg.right == 10 && tg.bottom == 12);
    b.target_rect.right = 40;
    CHECK_EQ(agx_vid_gpu_params(&b, &k, &tg, &why), -1);                      /* outside the output */
}
