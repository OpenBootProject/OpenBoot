// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of what D3D11On12 asks of the UMD (agxumd_d3d11.[ch] and the CPU copy / query execution of agxumd_front.c).  The DDI wrappers around them (agxumd_ddi_dev.c / agxumd_ddi_list.c) include the Windows
 * headers and are built on the VM; everything decided here is portable. */
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_d3d11.h"
#include "agxumd_front.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_vamap.h"
#include "agxumd_gen1.h"
#include "agxumd_scene.h"
#include "agx_fbc.h"
#include "agxumd_primary.h"
#include "agxumd_gg.h"

/* I184: AGX_GG_DEFAULT now holds LISTDRAW / RTFMT / MRT (182's run); this group tests the tables of the mask 0x3d (package 183's default), so it pins it */

static void on_err(void *u, int e) { (void)u; (void)e; }

/* ---------------- item 2: format capabilities ---------------- */

#define DXGI_R16G16B16A16_FLOAT 10u
#define DXGI_R10G10B10A2_UNORM 24u
#define DXGI_B8G8R8A8_UNORM_SRGB 91u
#define DXGI_B8G8R8X8_UNORM 88u
#define DXGI_D24S8 45u
#define DXGI_BC1 71u

/* D3D11-PATH "DWM": dwmcore CD3DDevice::GatherSupportedTextureFormats fails fast unless these three formats report TEXTURE2D | SHADER_SAMPLE | BLENDABLE (CheckTextureFormatSupported, mask 0x8220;
 * TEXTURE2D is the runtime's own bit for a sampled 2D format), so the UMD part of that mask must hold for all three */
TEST(format_caps_cover_what_dwm_requires)
{
    static const uint32_t dwm_required[] = { AGX_DXGI_R8G8B8A8_UNORM, AGX_DXGI_B8G8R8A8_UNORM, AGX_DXGI_B8G8R8X8_UNORM };

    for (size_t i = 0; i < sizeof dwm_required / sizeof dwm_required[0]; i++) {
        const uint32_t s = agx_format_support(dwm_required[i]);

        CHECK_EQ(s & (AGX_FSUP_SHADER_SAMPLE | AGX_FSUP_BLENDABLE | AGX_FSUP_RENDERTARGET), AGX_FSUP_SHADER_SAMPLE | AGX_FSUP_BLENDABLE | AGX_FSUP_RENDERTARGET);
    }
}

/* the D3D10.1 probe adapter of the DX10 slot: one D3D10.1 DDI version (count query first, then the list), FL 10_0 + 10_1 pipeline caps, zeros for every other caps type */
TEST(d3d10_probe_reports_the_d3d10_1_ddi_and_fl10_1_caps)
{
    uint32_t n = 0, caps = 0xdeadbeefu;
    uint64_t list[4] = { 0 };
    uint8_t other[16];

    CHECK_EQ(agx_d3d10probe_versions(&n, NULL), 0);
    CHECK_EQ(n, 1);
    n = 0;
    CHECK_EQ(agx_d3d10probe_versions(&n, list), -1);          /* no room */
    n = 4;
    CHECK_EQ(agx_d3d10probe_versions(&n, list), 0);
    CHECK_EQ(n, 1);
    CHECK_EQ(list[0], 0x000a000200010000ull);                 /* D3D10_1_DDI_SUPPORTED: interface 10.2, build 1 */
    CHECK_EQ(agx_d3d10probe_versions(NULL, list), -1);
    /* d3d11.dll FillAPIVersions(FL 10_1) offers 0x000a00020001177a first: same interface, our build field (1) <= its (1), so the match of ResolveUMDAndVersion holds */
    CHECK_EQ(list[0] >> 32, 0x000a0002ull);
    CHECK((list[0] & 0xffff0000ull) <= (0x000a00020001177aull & 0xffff0000ull));
    CHECK_EQ(agx_d3d10probe_caps(AGX_D3D10_CAPS_3DPIPELINESUPPORT, &caps, sizeof caps), 0);
    CHECK_EQ(caps, 0x3u);
    CHECK_EQ(caps & (caps + 1u), 0u);                          /* contiguous from bit 0 (d3d11.dll's "invalid pipeline caps" check) */
    CHECK_EQ(agx_d3d10probe_caps(AGX_D3D10_CAPS_3DPIPELINESUPPORT, &caps, 2), -1);
    memset(other, 0xa5, sizeof other);
    CHECK_EQ(agx_d3d10probe_caps(129, other, sizeof other), 0);
    for (size_t i = 0; i < sizeof other; i++)
        CHECK_EQ(other[i], 0);
}

/* ---------------- item 1: unordered access views ---------------- */

TEST(null_uav_is_valid_for_every_dimension)
{
    for (uint32_t dim = AGX_UAVDIM_BUFFER; dim <= AGX_UAVDIM_TEXTURE3D; dim++) {
        agx_uav_in in;
        agx_uav u;
        const char *why = NULL;

        memset(&in, 0, sizeof in);
        in.dimension = dim;
        in.view_format = dim == AGX_UAVDIM_BUFFER ? 0 : AGX_DXGI_R8G8B8A8_UNORM;
        CHECK_EQ(agx_uav_build(&in, &u, &why), AGX_UAV_OK);
        CHECK_EQ(u.is_null, 1);
        CHECK_EQ(u.dimension, dim);
        CHECK_EQ(u.hw_state_valid, 0);
    }
}

TEST(buffer_uav_covers_the_range_and_refuses_one_past_the_end)
{
    agx_uav_in in;
    agx_uav u;
    const char *why = NULL;

    memset(&in, 0, sizeof in);
    in.has_res = 1; in.res_is_buffer = 1; in.res_gpu_va = 0x10000; in.res_size_bytes = 4096; in.res_id = 7;
    in.dimension = AGX_UAVDIM_BUFFER; in.stride = 16; in.first_element = 2; in.num_elements = 100;     /* structured: 256 elements of 16 bytes */
    CHECK_EQ(agx_uav_build(&in, &u, &why), AGX_UAV_OK);
    CHECK_EQ(u.gpu_va, 0x10000 + 32);
    CHECK_EQ(u.size_bytes, 1600);
    CHECK_EQ(u.resource_id, 7);
    CHECK_EQ(u.is_null, 0);
    in.num_elements = 255;                                           /* 2 + 255 > 256 */
    CHECK_EQ(agx_uav_build(&in, &u, &why), AGX_UAV_E_INVALID);
    in.stride = 0; in.raw = 1; in.first_element = 0; in.num_elements = 1024;                         /* raw: 4-byte words, exactly 4096 bytes */
    CHECK_EQ(agx_uav_build(&in, &u, &why), AGX_UAV_OK);
    CHECK_EQ(u.size_bytes, 4096);
    in.raw = 0; in.view_format = AGX_DXGI_R8G8B8A8_UNORM; in.num_elements = 1024;                    /* typed rgba8: 4 bytes */
    CHECK_EQ(agx_uav_build(&in, &u, &why), AGX_UAV_OK);
    in.view_format = AGX_DXGI_R8_UNORM; in.num_elements = 4096;                                      /* typed r8: 1 byte */
    CHECK_EQ(agx_uav_build(&in, &u, &why), AGX_UAV_OK);
    in.num_elements = 4097;
    CHECK_EQ(agx_uav_build(&in, &u, &why), AGX_UAV_E_INVALID);
}

TEST(texture_uav_and_kind_mismatches)
{
    agx_uav_in in;
    agx_uav u;
    const char *why = NULL;

    memset(&in, 0, sizeof in);
    in.has_res = 1; in.res_is_buffer = 0; in.res_gpu_va = 0x20000; in.res_size_bytes = 0x4000; in.res_width = 64; in.res_height = 64; in.res_format = AGX_DXGI_R8G8B8A8_UNORM;
    in.dimension = AGX_UAVDIM_TEXTURE2D; in.mip = 0; in.array_size = 1;
    CHECK_EQ(agx_uav_build(&in, &u, &why), AGX_UAV_OK);
    CHECK_EQ(u.gpu_va, 0x20000);
    CHECK_EQ(u.hw_state_valid, 0);
    in.dimension = AGX_UAVDIM_BUFFER;                                  /* a buffer view of a texture */
    CHECK_EQ(agx_uav_build(&in, &u, &why), AGX_UAV_E_INVALID);
    in.dimension = AGX_UAVDIM_TEXTURE3D;                               /* no 3D resource exists */
    CHECK_EQ(agx_uav_build(&in, &u, &why), AGX_UAV_E_INVALID);
    in.res_is_buffer = 1; in.dimension = AGX_UAVDIM_TEXTURE2D;         /* a texture view of a buffer */
    CHECK_EQ(agx_uav_build(&in, &u, &why), AGX_UAV_E_INVALID);
    CHECK(why && why[0]);
}

/* ---------------- item 5: queries ---------------- */

TEST(query_elements_have_the_d3d12_sizes)
{
    CHECK_EQ(agx_query_elem_size(AGX_QTYPE_OCCLUSION), 8);
    CHECK_EQ(agx_query_elem_size(AGX_QTYPE_BINARY_OCCLUSION), 8);
    CHECK_EQ(agx_query_elem_size(AGX_QTYPE_TIMESTAMP), 8);
    CHECK_EQ(agx_query_elem_size(AGX_QTYPE_PIPELINE_STATS), 88);
    CHECK_EQ(agx_query_elem_size(AGX_QTYPE_SO_STATS_0), 16);
    CHECK_EQ(agx_query_elem_size(AGX_QTYPE_SO_STATS_3), 16);
    CHECK_EQ(agx_query_elem_size(99), 0);
}

TEST(query_fill_gives_sane_values)
{
    uint8_t buf[8 * 4 + 8];
    uint64_t v[5];

    memset(buf, 0xee, sizeof buf);
    CHECK_EQ(agx_query_fill(AGX_QTYPE_TIMESTAMP, buf, 4, 1000), 32);
    memcpy(v, buf, 32);
    CHECK_EQ(v[0], 1000); CHECK_EQ(v[3], 1003);                       /* increasing */
    CHECK_EQ(buf[32], 0xee);                                         /* nothing beyond the elements */
    CHECK_EQ(agx_query_fill(AGX_QTYPE_OCCLUSION, buf, 2, 0), 16);
    memcpy(v, buf, 16);
    CHECK_EQ(v[0], 1); CHECK_EQ(v[1], 1);                             /* never "culled" */
    CHECK_EQ(agx_query_fill(AGX_QTYPE_SO_STATS_0, buf, 0, 0), 0);
    CHECK_EQ(agx_query_fill(77, buf, 1, 0), 0);
    CHECK(agx_query_now_ticks() > 0);
}

/* ---------------- item 3: the shared allocation's private data ---------------- */

static void make_priv(agx_alloc_priv *p, uint64_t size, uint16_t kind, uint32_t layout, uint32_t w, uint32_t h, uint32_t pitch, uint32_t fmt)
{
    memset(p, 0, sizeof *p);
    p->size_bytes = size; p->magic = AGX_ALLOC_MAGIC; p->version = AGX_PRIV_VERSION; p->kind = kind;
    p->layout = layout; p->width = w; p->height = h; p->pitch_bytes = pitch; p->format = fmt;
}

TEST(shared_decode_rebuilds_a_buffer_and_a_texture)
{
    agx_alloc_priv p;
    agx_shared_desc d;
    const char *why = NULL;

    make_priv(&p, 0x10000, AGX_ALLOC_KIND_BUFFER, AGX_LAYOUT_LINEAR, 0, 0, 0, 0);
    CHECK_EQ(agx_shared_decode(&p, sizeof p, &d, &why), 0);
    CHECK_EQ(d.is_buffer, 1); CHECK_EQ(d.size_bytes, 0x10000);
    make_priv(&p, 0x20000, AGX_ALLOC_KIND_TARGET, AGX_LAYOUT_COMPRESSED, 256, 128, 0, AGX_FMT_BGRA8_UNORM);
    CHECK_EQ(agx_shared_decode(&p, sizeof p, &d, &why), 0);
    CHECK_EQ(d.is_buffer, 0); CHECK_EQ(d.dxgi_format, AGX_DXGI_B8G8R8A8_UNORM); CHECK_EQ(d.width, 256); CHECK_EQ(d.height, 128); CHECK_EQ(d.layout, AGX_LAYOUT_COMPRESSED);
    make_priv(&p, 0x20000, AGX_ALLOC_KIND_TARGET, AGX_LAYOUT_COMPRESSED, 64, 64, 0, AGX_FMT_D32_FLOAT);
    CHECK_EQ(agx_shared_decode(&p, sizeof p, &d, &why), 0);
    CHECK_EQ(d.dxgi_format, AGX_DXGI_D32_FLOAT);
    make_priv(&p, 0x4000, AGX_ALLOC_KIND_TARGET, AGX_LAYOUT_LINEAR, 32, 32, 128, AGX_FMT_R8_UNORM);
    CHECK_EQ(agx_shared_decode(&p, sizeof p, &d, &why), 0);
    CHECK_EQ(d.dxgi_format, AGX_DXGI_R8_UNORM); CHECK_EQ(d.pitch_bytes, 128);
}

TEST(shared_decode_refuses_foreign_data)
{
    agx_alloc_priv p;
    agx_shared_desc d;
    const char *why = NULL;

    make_priv(&p, 0x10000, AGX_ALLOC_KIND_BUFFER, AGX_LAYOUT_LINEAR, 0, 0, 0, 0);
    CHECK_EQ(agx_shared_decode(NULL, 0, &d, &why), -1);
    CHECK_EQ(agx_shared_decode(&p, sizeof p - 8, &d, &why), -1);
    p.magic ^= 1;
    CHECK_EQ(agx_shared_decode(&p, sizeof p, &d, &why), -1);
    make_priv(&p, 0, AGX_ALLOC_KIND_BUFFER, AGX_LAYOUT_LINEAR, 0, 0, 0, 0);
    CHECK_EQ(agx_shared_decode(&p, sizeof p, &d, &why), -1);
    make_priv(&p, 0x4000, AGX_ALLOC_KIND_TARGET, AGX_LAYOUT_LINEAR, 32, 32, 128, 99);             /* a format id none of ours */
    CHECK_EQ(agx_shared_decode(&p, sizeof p, &d, &why), -1);
    CHECK(why && why[0]);
}

/* ---------------- item 4 + 5: the copies and the resolves through agx_front_execute ---------------- */

typedef struct fx { agx_kmt *k; agx_front *f; agx_flist fl; } fx;

static char g_flog[8192];
static void cap_flog(void *user, const char *line) { size_t n = strlen(g_flog); (void)user; snprintf(g_flog + n, sizeof g_flog - n, "%s\n", line); }
static unsigned flog_count(const char *needle) { unsigned n = 0; const char *p = g_flog; while ((p = strstr(p, needle)) != NULL) { n++; p += strlen(needle); } return n; }

static void fx_open(fx *x)
{
    agx_front_config cfg;

    memset(x, 0, sizeof *x);
    x->k = agx_kmt_fake_open();
    memset(&cfg, 0, sizeof cfg);
    cfg.log = cap_flog;
    g_flog[0] = 0;
    x->f = agx_front_create(x->k, &cfg);
    CHECK(x->f != NULL);
    agx_flist_init(&x->fl, x->f, on_err, NULL);
}

static uint32_t fx_run(fx *x)
{
    agx_flist *lists[1];
    uint64_t fence = 0;

    CHECK_EQ(agx_flist_close(&x->fl), 0);
    lists[0] = &x->fl;
    return agx_front_execute(x->f, NULL, lists, 1, &fence);
}

static void fx_close(fx *x)
{
    agx_flist_free(&x->fl);
    agx_front_destroy(x->f);
    agx_kmt_close(x->k);
}

static agx_kmt_alloc fx_buf(fx *x, size_t bytes, uint8_t seed)
{
    agx_kmt_alloc a;
    void *cpu = NULL;

    CHECK_EQ(agx_kmt_alloc_buffer(x->k, bytes, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &a), 0);
    CHECK_EQ(agx_kmt_lock(x->k, &a, &cpu), 0);
    for (size_t i = 0; i < bytes; i++)
        ((uint8_t *)cpu)[i] = (uint8_t)(seed + i * 7);
    CHECK_EQ(agx_kmt_unlock(x->k, &a), 0);
    CHECK_EQ(agx_front_mem_register(x->f, &a), 0);
    return a;
}

TEST(copy_buffer_region_moves_the_bytes)
{
    fx x;
    agx_kmt_alloc s, d;
    agx_copy_resource c;
    void *cpu = NULL;
    uint8_t *sp, *dp;

    fx_open(&x);
    s = fx_buf(&x, 0x4000, 3);
    d = fx_buf(&x, 0x4000, 200);
    memset(&c, 0, sizeof c);
    c.dst_resource_id = 2; c.src_resource_id = 1; c.is_buffer = 1; c.dst_va = d.gpu_va + 0x100; c.src_va = s.gpu_va + 0x40; c.bytes = 0x300;
    agx_flist_copy_resource(&x.fl, &c);
    CHECK_EQ(fx_run(&x), 0);
    CHECK_EQ(agx_front_copies_done(x.f), 1);
    CHECK_EQ(agx_kmt_lock(x.k, &s, &cpu), 0); sp = cpu;
    CHECK_EQ(agx_kmt_lock(x.k, &d, &cpu), 0); dp = cpu;
    CHECK_MEM(dp + 0x100, sp + 0x40, 0x300);
    CHECK_EQ(dp[0xff], (uint8_t)(200 + 0xff * 7));                    /* untouched around the range */
    CHECK_EQ(dp[0x400], (uint8_t)(200 + 0x400 * 7));
    CHECK_EQ(agx_kmt_unlock(x.k, &s), 0); CHECK_EQ(agx_kmt_unlock(x.k, &d), 0);
    fx_close(&x);
}

TEST(copy_of_an_unregistered_buffer_fails_the_list_and_copies_nothing)
{
    fx x;
    agx_copy_resource c;

    fx_open(&x);
    memset(&c, 0, sizeof c);
    c.is_buffer = 1; c.dst_va = 0x7000000; c.src_va = 0x8000000; c.bytes = 64;
    agx_flist_copy_resource(&x.fl, &c);
    (void)fx_run(&x);
    CHECK_EQ(agx_front_copies_done(x.f), 0);
    fx_close(&x);
}

static void tex_case(int boxed)
{
    fx x;
    agx_kmt_alloc s, d;
    agx_copy_resource c;
    void *cpu = NULL;
    uint8_t *sp, *dp;
    const uint32_t w = 20, h = 12, bpp = 4, sp_pitch = 128, dp_pitch = 192;

    fx_open(&x);
    s = fx_buf(&x, (size_t)sp_pitch * h, 11);
    d = fx_buf(&x, (size_t)dp_pitch * 16, 99);
    memset(&c, 0, sizeof c);
    c.dst_resource_id = 2; c.src_resource_id = 1; c.dst_va = d.gpu_va; c.src_va = s.gpu_va;
    c.width = w; c.height = h; c.format = AGX_DXGI_R8G8B8A8_UNORM;
    c.dst_width = 24; c.dst_height = 16; c.dst_format = AGX_DXGI_R8G8B8A8_UNORM;
    c.src_pitch = sp_pitch; c.dst_pitch = dp_pitch; c.src_layout = AGX_LAYOUT_LINEAR; c.dst_layout = AGX_LAYOUT_LINEAR;
    if (boxed) {
        c.dst_x = 3; c.dst_y = 2; c.has_box = 1; c.box[0] = 4; c.box[1] = 1; c.box[2] = 0; c.box[3] = 14; c.box[4] = 9; c.box[5] = 1;
    }
    agx_flist_copy_resource(&x.fl, &c);
    CHECK_EQ(fx_run(&x), 0);
    CHECK_EQ(agx_front_copies_done(x.f), 1);
    CHECK_EQ(agx_kmt_lock(x.k, &s, &cpu), 0); sp = cpu;
    CHECK_EQ(agx_kmt_lock(x.k, &d, &cpu), 0); dp = cpu;
    if (boxed) {
        for (uint32_t y = 0; y < 8; y++)
            CHECK_MEM(dp + (size_t)(2 + y) * dp_pitch + 3 * bpp, sp + (size_t)(1 + y) * sp_pitch + 4 * bpp, 10 * bpp);
        CHECK_EQ(dp[(size_t)2 * dp_pitch + 2 * bpp + 3], (uint8_t)(99 + (2 * dp_pitch + 2 * bpp + 3) * 7));     /* left of the box untouched */
    } else {
        for (uint32_t y = 0; y < h; y++)
            CHECK_MEM(dp + (size_t)y * dp_pitch, sp + (size_t)y * sp_pitch, w * bpp);
    }
    CHECK_EQ(agx_kmt_unlock(x.k, &s), 0); CHECK_EQ(agx_kmt_unlock(x.k, &d), 0);
    fx_close(&x);
}

TEST(copy_linear_texture_copies_every_row) { tex_case(0); }
TEST(copy_linear_texture_honours_the_box_and_the_destination_offset) { tex_case(1); }

/* GG1B: a CopyResource between two formats of one typeless family (R8G8B8A8_UNORM -> _UINT) is a raw byte copy; a different family is refused; both log once per format pair */
static void xfmt_copy(fx *x, uint32_t sf, uint32_t df, agx_kmt_alloc *s, agx_kmt_alloc *d)
{
    agx_copy_resource c;

    *s = fx_buf(x, 0x4000, 5); *d = fx_buf(x, 0x4000, 77);
    memset(&c, 0, sizeof c);
    c.dst_resource_id = 2; c.src_resource_id = 1; c.dst_va = d->gpu_va; c.src_va = s->gpu_va;
    c.width = c.dst_width = 16; c.height = c.dst_height = 16; c.format = sf; c.dst_format = df;
    c.src_pitch = c.dst_pitch = 64; c.src_layout = c.dst_layout = AGX_LAYOUT_LINEAR;
    agx_flist_copy_resource(&x->fl, &c);
}

TEST(copy_between_formats_of_one_family_is_a_byte_copy_logged_once)
{
    fx x;
    agx_kmt_alloc s, d;
    void *cpu = NULL;
    uint8_t *sp, *dp;

    fx_open(&x);
    xfmt_copy(&x, 28, 30, &s, &d);                                  /* R8G8B8A8_UNORM -> R8G8B8A8_UINT */
    xfmt_copy(&x, 28, 30, &s, &d);                                  /* the same pair again: no second line */
    CHECK_EQ(fx_run(&x), 0);
    CHECK_EQ(agx_front_copies_done(x.f), 2);
    CHECK_EQ(flog_count("raw byte copy between formats 28 -> 30"), 1u);
    CHECK_EQ(agx_kmt_lock(x.k, &s, &cpu), 0); sp = cpu;
    CHECK_EQ(agx_kmt_lock(x.k, &d, &cpu), 0); dp = cpu;
    for (uint32_t y = 0; y < 16; y++)
        CHECK_MEM(dp + (size_t)y * 64, sp + (size_t)y * 64, 64);
    CHECK_EQ(agx_kmt_unlock(x.k, &s), 0); CHECK_EQ(agx_kmt_unlock(x.k, &d), 0);
    fx_close(&x);
}

TEST(copy_into_a_compressed_destination_is_refused)
{
    fx x;
    agx_kmt_alloc s, d;
    agx_copy_resource c;

    fx_open(&x);
    s = fx_buf(&x, 0x4000, 1); d = fx_buf(&x, 0x4000, 2);
    memset(&c, 0, sizeof c);
    c.dst_va = d.gpu_va; c.src_va = s.gpu_va; c.width = c.dst_width = 16; c.height = c.dst_height = 16; c.format = c.dst_format = AGX_DXGI_R8G8B8A8_UNORM;
    c.src_pitch = c.dst_pitch = 64; c.src_layout = AGX_LAYOUT_LINEAR; c.dst_layout = AGX_LAYOUT_COMPRESSED;
    agx_flist_copy_resource(&x.fl, &c);
    (void)fx_run(&x);
    CHECK_EQ(agx_front_copies_done(x.f), 0);
    fx_close(&x);
}

TEST(copy_of_a_rendered_target_decodes_it_into_a_linear_texture)
{
    fx x;
    struct agx_fbc_surf sf;
    agx_kmt_alloc rt, d;
    agx_copy_resource c;
    void *cpu = NULL;
    uint8_t *img = malloc(64 * 64 * 4), *data;
    uint32_t xx, yy;

    for (yy = 0; yy < 64; yy++)
        for (xx = 0; xx < 64; xx++) {
            uint8_t *p = img + ((size_t)yy * 64 + xx) * 4;
            p[0] = (uint8_t)(xx * 3); p[1] = (uint8_t)(yy * 5); p[2] = (uint8_t)(xx ^ yy); p[3] = 255;
        }
    fx_open(&x);
    CHECK_EQ(agx_fbc_layout(&sf, 64, 64, AGX_FBC_RGBA8, 1, 1), AGX_OK);
    CHECK_EQ(agx_kmt_alloc_buffer(x.k, sf.data_bytes + sf.tag_bytes, AGX_ALLOC_KIND_TARGET, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &rt), 0);
    CHECK_EQ(agx_kmt_lock(x.k, &rt, &cpu), 0);
    data = cpu;
    CHECK_EQ(agx_fbc_encode(&sf, img, 64 * 64 * 4, 1, data, sf.data_bytes, data + sf.data_bytes, sf.tag_bytes), AGX_OK);
    CHECK_EQ(agx_kmt_unlock(x.k, &rt), 0);
    CHECK_EQ(agx_front_mem_register(x.f, &rt), 0);
    d = fx_buf(&x, 64 * 4 * 64, 5);
    memset(&c, 0, sizeof c);
    c.dst_va = d.gpu_va; c.src_va = rt.gpu_va; c.width = c.dst_width = c.height = c.dst_height = 64; c.format = c.dst_format = AGX_DXGI_R8G8B8A8_UNORM;
    c.src_pitch = 256; c.dst_pitch = 256; c.src_layout = AGX_LAYOUT_COMPRESSED; c.dst_layout = AGX_LAYOUT_LINEAR;
    agx_flist_copy_resource(&x.fl, &c);
    CHECK_EQ(fx_run(&x), 0);
    CHECK_EQ(agx_front_copies_done(x.f), 1);
    CHECK_EQ(agx_kmt_lock(x.k, &d, &cpu), 0);
    CHECK_MEM(cpu, img, 64 * 64 * 4);
    CHECK_EQ(agx_kmt_unlock(x.k, &d), 0);
    fx_close(&x);
    free(img);
}

TEST(resolve_query_data_writes_the_results_into_the_buffer)
{
    fx x;
    agx_kmt_alloc d;
    agx_query_resolve q;
    void *cpu = NULL;
    uint64_t v[3];

    fx_open(&x);
    d = fx_buf(&x, 0x1000, 0xcc);
    memset(&q, 0, sizeof q);
    q.type = AGX_QTYPE_TIMESTAMP; q.count = 3; q.dst_resource_id = 2; q.dst_va = d.gpu_va + 16;
    agx_flist_query_resolve(&x.fl, &q);
    CHECK_EQ(fx_run(&x), 0);
    CHECK_EQ(agx_front_queries_done(x.f), 1);
    CHECK_EQ(agx_kmt_lock(x.k, &d, &cpu), 0);
    memcpy(v, (uint8_t *)cpu + 16, 24);
    CHECK(v[0] > 0 && v[1] == v[0] + 1 && v[2] == v[0] + 2);
    CHECK_EQ(((uint8_t *)cpu)[15], (uint8_t)(0xcc + 15 * 7));         /* before the destination offset: untouched */
    CHECK_EQ(agx_kmt_unlock(x.k, &d), 0);
    fx_close(&x);
}

TEST(resolve_of_an_unknown_query_type_fails_the_list)
{
    fx x;
    agx_kmt_alloc d;
    agx_query_resolve q;

    fx_open(&x);
    d = fx_buf(&x, 0x1000, 0);
    memset(&q, 0, sizeof q);
    q.type = 42; q.count = 1; q.dst_va = d.gpu_va;
    agx_flist_query_resolve(&x.fl, &q);
    (void)fx_run(&x);
    CHECK_EQ(agx_front_queries_done(x.f), 0);
    fx_close(&x);
}

/* ---- timestamp queries (agxumd_front.c agx_front_fill_stamps / EndQuery(TIMESTAMP)): the clock of the UMD is the one the KMD calibrates ---- */
static uint64_t g_fake_clock;
static uint64_t fake_now(void) { return g_fake_clock += 1000; }

TEST(timestamp_clock_is_installable_and_defaults_to_nanoseconds)
{
    uint64_t a;

    CHECK_EQ(agx_query_ticks_per_sec(), 1000000000ull);
    agx_query_set_clock(fake_now, 24000000ull);
    CHECK_EQ(agx_query_ticks_per_sec(), 24000000ull);
    g_fake_clock = 500;
    a = agx_query_now_ticks();
    CHECK_EQ(a, 1500ull);
    CHECK_EQ(agx_query_now_ticks(), 2500ull);
    agx_query_set_clock(NULL, 0);
    CHECK_EQ(agx_query_ticks_per_sec(), 1000000000ull);
    CHECK(agx_query_now_ticks() > 1000000000ull);                  /* the wall clock in ns again */
}

TEST(stamps_before_any_work_are_the_start_and_after_work_the_end_of_the_list)
{
    fx x;
    agx_cl *cl;
    uint64_t cell[4] = { 0, 0, 0, 0 };

    fx_open(&x);
    cl = &x.fl.cl;
    agx_flist_query_stamp(&x.fl, &cell[0]);
    agx_cl_dispatch(cl, &(agx_dispatch){ .groups = { 1, 1, 1 } });       /* work: a compute dispatch (the list is only filled, not executed) */
    agx_flist_query_stamp(&x.fl, &cell[1]);
    agx_flist_query_stamp(&x.fl, &cell[2]);
    CHECK_EQ(agx_flist_close(&x.fl), 0);
    agx_front_fill_stamps(&x.fl, 100, 700);
    CHECK_EQ(cell[0], 100u); CHECK_EQ(cell[1], 700u); CHECK_EQ(cell[2], 700u); CHECK_EQ(cell[3], 0u);
    for (int i = 0; i < 3; i++) cell[i] = 0;
    agx_front_fill_stamps(&x.fl, 900, 900);                        /* an end that is not after the start is made one tick later: strictly increasing */
    CHECK_EQ(cell[0], 900u); CHECK_EQ(cell[1], 901u);
    fx_close(&x);
}

TEST(a_list_without_work_stamps_and_resolves_the_cells_through_the_buffer)
{
    fx x;
    agx_kmt_alloc d;
    agx_query_resolve q;
    uint64_t cell[2] = { 0, 0 }, v[2];
    void *cpu = NULL;

    fx_open(&x);
    d = fx_buf(&x, 0x1000, 0x55);
    g_fake_clock = 1000000;
    agx_query_set_clock(fake_now, 24000000ull);
    agx_flist_query_stamp(&x.fl, &cell[0]);
    agx_flist_query_stamp(&x.fl, &cell[1]);
    memset(&q, 0, sizeof q);
    q.type = AGX_QTYPE_TIMESTAMP; q.count = 2; q.dst_resource_id = 2; q.dst_va = d.gpu_va; q.src = cell;
    agx_flist_query_resolve(&x.fl, &q);
    CHECK_EQ(fx_run(&x), 0);
    CHECK(cell[0] > 1000000u && cell[1] >= cell[0]);               // ticks of the installed clock; a list without work has no duration
    CHECK_EQ(agx_kmt_lock(x.k, &d, &cpu), 0);
    memcpy(v, cpu, 16);
    CHECK_EQ(v[0], cell[0]); CHECK_EQ(v[1], cell[1]);
    CHECK_EQ(agx_kmt_unlock(x.k, &d), 0);
    agx_query_set_clock(NULL, 0);
    fx_close(&x);
}

/* ---------------- D3D11-PATH D.9: shared resources across processes, and two render targets of one device ---------------- */

/* the CreateHeapAndResource request of a compressed colour target, as the DDI builds it (CPU visible, at the layout VA, an application resource) */
static agx_heap_alloc_in rt_request(uint32_t w, uint32_t h, uint32_t dxgi)
{
    agx_heap_alloc_in in;
    const agx_gen1_rtfmt *rf = agx_gen1_rt_format(dxgi);
    agx_gen1_rtsize rs;

    memset(&in, 0, sizeof in);
    CHECK(rf && agx_gen1_rt_size(rf, w, h, &rs) == 0);
    in.first.fixed = 1;
    in.first.gpu_va = AGX_GEN1_RT_VA;
    in.first.size = ((uint64_t)rs.alloc + 0xffff) & ~0xffffull;
    in.first.kind = AGX_ALLOC_KIND_TARGET;
    in.first.flags = AGX_KMT_ALLOC_CPU_VISIBLE;
    in.first.layout = AGX_LAYOUT_COMPRESSED;
    in.first.width = w;
    in.first.height = h;
    in.first.format = rf ? rf->abi : 0;
    in.first.rt_resource = (void *)0x5ead;
    in.target = 1;
    in.width = w;
    in.height = h;
    in.dxgi_format = dxgi;
    in.layout = AGX_LAYOUT_COMPRESSED;
    return in;
}

/* D.27: the ladder never calls the runtime for a VA that is taken.  Three targets at the layout VA: the first takes it, the next two go to the swapchain window, the slot of the second is stepped over
 * by the third without a refusal; a fourth with the window's first slots taken lands on the next free slot.  Every step falls back to a VA the runtime chooses when the window is full. */
TEST(the_allocation_ladder_skips_taken_vas_without_a_call_and_falls_back_to_any_va)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_heap_alloc_in in = rt_request(256, 128, AGX_DXGI_B8G8R8A8_UNORM);
    agx_kmt_alloc a[4];
    uint64_t swap_next = 0;
    int gpu_only = -1;

    CHECK(k != NULL);
    CHECK_EQ(agx_kmt_va_taken(k, AGX_GEN1_RT_VA, in.first.size), 0);
    CHECK_EQ(agx_heap_alloc(k, &in, &swap_next, &a[0], &gpu_only, NULL), 0);
    CHECK_EQ(a[0].gpu_va, AGX_GEN1_RT_VA);
    CHECK_EQ(agx_kmt_va_taken(k, AGX_GEN1_RT_VA, in.first.size), 1);
    CHECK_EQ(agx_heap_alloc(k, &in, &swap_next, &a[1], &gpu_only, NULL), 0);
    CHECK_EQ(a[1].gpu_va, AGX_GEN1_SWAP_VA_BASE);
    swap_next = 0;                                                       /* a device that starts the window again (DWM recreates its devices): the taken first slot is stepped over */
    CHECK_EQ(agx_heap_alloc(k, &in, &swap_next, &a[2], &gpu_only, NULL), 0);
    CHECK(a[2].gpu_va > AGX_GEN1_SWAP_VA_BASE && a[2].gpu_va < AGX_GEN1_SWAP_VA_END);
    CHECK_EQ(gpu_only, 0);
    {   /* a request at a taken VA that is not the layout VA (a depth plane, say) goes straight to a VA the runtime chooses */
        agx_heap_alloc_in d = in;
        d.first.gpu_va = a[1].gpu_va;
        CHECK_EQ(agx_heap_alloc(k, &d, &swap_next, &a[3], &gpu_only, NULL), 0);
        CHECK(a[3].gpu_va != a[1].gpu_va);
        CHECK_EQ(gpu_only, 0);
    }
    for (int i = 0; i < 4; i++)
        CHECK_EQ(agx_kmt_free(k, &a[i]), 0);
    agx_kmt_close(k);
}

/* dwmprobe's step on the M5 (079d): CreateTexture2D(B8G8R8A8 RT|SRV, SHARED_NTHANDLE) via D3D11On12.  VidMm refuses the CPU-visible shared target (rule 0x33bb, modelled by the fake), the ladder
 * retries GPU-only; a second "process" opens it from the private data the runtime hands over and gets the same memory, GPU-only, as the same texture.  (The KMD side, CpuVisible 0 whatever
 * SharedGpuOnly says, is agxkmd_host test_m2 gpu_only_request_is_answered_cpu_invisible_whatever_the_knob.) */
TEST(shared_target_is_created_gpu_only_in_one_process_and_opened_in_another)
{
    agx_kmt *ka = agx_kmt_fake_open(), *kb = agx_kmt_fake_open();
    agx_heap_alloc_in in = rt_request(256, 128, AGX_DXGI_B8G8R8A8_UNORM);
    agx_kmt_alloc a, b;
    agx_alloc_priv p;
    agx_shared_desc sd;
    uint64_t swap_next = 0;
    int gpu_only = -1;
    const char *why = NULL;
    void *cpu = NULL;
    const uint8_t *ma, *mb;
    agx_gen1_rtsize rs;

    CHECK(ka && kb);
    agx_kmt_fake_vidmm_shared(ka, 1);
    CHECK_EQ(agx_heap_alloc(ka, &in, &swap_next, &a, &gpu_only, NULL), 0);
    CHECK_EQ(gpu_only, 1);
    CHECK_EQ(agx_kmt_fake_vidmm_refused(ka), 1u);                       /* D.27: VidMm refuses the CPU-visible allocation once; no other VA is tried CPU-visible (104: 3-4 refusals per target) */
    CHECK(a.gpu_va >= AGX_GEN1_SWAP_VA_BASE && a.gpu_va < AGX_GEN1_SWAP_VA_END);   /* a GPU-only target meant for the layout VA goes to the swapchain window */
    CHECK_EQ(agx_kmt_lock(ka, &a, &cpu), AGX_KMT_E_FAIL);               /* no CPU view */
    CHECK_EQ(agx_kmt_fake_alloc_priv(a.handle, &p), 0);
    CHECK_EQ(p.flags & (AGX_ALLOC_FLAG_GPU_ONLY | AGX_ALLOC_FLAG_CPU_VISIBLE | AGX_ALLOC_FLAG_PREFILL), AGX_ALLOC_FLAG_GPU_ONLY | AGX_ALLOC_FLAG_PREFILL);
    CHECK(agx_gen1_rt_size(agx_gen1_rt_format(AGX_DXGI_B8G8R8A8_UNORM), 256, 128, &rs) == 0);
    CHECK_EQ(AGX_PREFILL_DATA_BYTES(p.prefill), rs.data);
    CHECK_EQ(AGX_PREFILL_TAG_BYTES(p.prefill), rs.tag);
    CHECK_EQ(p.width, 256); CHECK_EQ(p.height, 128); CHECK_EQ(p.layout, AGX_LAYOUT_COMPRESSED); CHECK_EQ(p.format, AGX_FMT_BGRA8_UNORM);

    /* process B: OpenHeapAndResource's half */
    CHECK_EQ(agx_shared_open(kb, &p, sizeof p, a.handle, &sd, &b, &why), 0);
    CHECK_EQ(sd.gpu_only, 1); CHECK_EQ(sd.is_buffer, 0);
    CHECK_EQ(sd.dxgi_format, AGX_DXGI_B8G8R8A8_UNORM); CHECK_EQ(sd.width, 256); CHECK_EQ(sd.height, 128); CHECK_EQ(sd.layout, AGX_LAYOUT_COMPRESSED);
    CHECK(agx_gen1_rendered_source_refusal(sd.dxgi_format, sd.width, sd.height, 1, 1) == NULL);   /* B can sample it in place (CreateShaderResourceView of D.7) */
    CHECK_EQ(b.handle, a.handle);
    CHECK_EQ(b.flags & AGX_KMT_ALLOC_GPU_ONLY, AGX_KMT_ALLOC_GPU_ONLY);
    CHECK_EQ(agx_kmt_lock(kb, &b, &cpu), AGX_KMT_E_FAIL);
    ma = (const uint8_t *)agx_kmt_fake_mem(ka, a.handle);
    mb = (const uint8_t *)agx_kmt_fake_mem(kb, b.handle);
    CHECK(ma && ma == mb);                                               /* one allocation, two mappings */
    CHECK_EQ(mb[rs.data], AGX_PREFILL_TAG(p.prefill));                   /* the KMD's pre-fill (first residency) is what B samples */
    CHECK_EQ(mb[0], 0);
    CHECK_EQ(agx_kmt_close_opened(kb, &b), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_free(ka, &a), AGX_KMT_OK);
    agx_kmt_close(kb);
    agx_kmt_close(ka);
}

/* a CPU-visible shared buffer (VidMm takes it: no shared rule for buffers): what A writes, B reads; B's mapping outlives A's free (the runtime keeps the kernel allocation until the last close) */
TEST(shared_buffer_written_in_one_process_is_read_in_another)
{
    agx_kmt *ka = agx_kmt_fake_open(), *kb = agx_kmt_fake_open();
    agx_kmt_alloc_req rq;
    agx_kmt_alloc a, b;
    agx_alloc_priv p;
    agx_shared_desc sd;
    const char *why = NULL;
    void *ca = NULL, *cb = NULL;

    CHECK(ka && kb);
    memset(&rq, 0, sizeof rq);
    rq.size = 0x10000; rq.kind = AGX_ALLOC_KIND_BUFFER; rq.flags = AGX_KMT_ALLOC_CPU_VISIBLE; rq.rt_resource = (void *)0x77;
    CHECK_EQ(agx_kmt_alloc_ex(ka, &rq, &a), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_fake_alloc_priv(a.handle, &p), 0);
    CHECK_EQ(agx_shared_open(kb, &p, sizeof p, a.handle, &sd, &b, &why), 0);
    CHECK_EQ(sd.is_buffer, 1); CHECK_EQ(sd.gpu_only, 0); CHECK_EQ(sd.size_bytes, 0x10000);
    CHECK_EQ(agx_kmt_lock(ka, &a, &ca), AGX_KMT_OK);
    memset(ca, 0x5a, 64);
    CHECK_EQ(agx_kmt_unlock(ka, &a), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_free(ka, &a), AGX_KMT_OK);                          /* the creator goes first */
    CHECK_EQ(agx_kmt_lock(kb, &b, &cb), AGX_KMT_OK);
    CHECK_EQ(((const uint8_t *)cb)[63], 0x5a);
    CHECK_EQ(agx_kmt_unlock(kb, &b), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_close_opened(kb, &b), AGX_KMT_OK);
    agx_kmt_close(kb);
    agx_kmt_close(ka);
}

TEST(shared_open_refuses_foreign_private_data_and_unknown_handles)
{
    agx_kmt *ka = agx_kmt_fake_open(), *kb = agx_kmt_fake_open();
    agx_kmt_alloc_req rq;
    agx_kmt_alloc a, b;
    agx_alloc_priv p;
    agx_shared_desc sd;
    const char *why = NULL;

    memset(&rq, 0, sizeof rq);
    rq.size = 0x10000; rq.kind = AGX_ALLOC_KIND_BUFFER; rq.flags = AGX_KMT_ALLOC_CPU_VISIBLE; rq.rt_resource = (void *)0x77;
    CHECK_EQ(agx_kmt_alloc_ex(ka, &rq, &a), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_fake_alloc_priv(a.handle, &p), 0);
    CHECK_EQ(agx_shared_open(kb, &p, sizeof p - 1, a.handle, &sd, &b, &why), -1);   /* not our private data */
    CHECK(why && why[0]);
    CHECK_EQ(agx_shared_open(kb, &p, sizeof p, a.handle + 0x1000, &sd, &b, &why), -1);   /* the kernel has no such allocation */
    p.size_bytes = 0x40000;
    CHECK_EQ(agx_shared_open(kb, &p, sizeof p, a.handle, &sd, &b, &why), -1);   /* more than the creator made */
    CHECK_EQ(agx_kmt_fake_live_allocs(kb), 0);
    CHECK_EQ(agx_kmt_free(ka, &a), AGX_KMT_OK);
    agx_kmt_close(kb);
    agx_kmt_close(ka);
}

/* 079d's compose wall: the scene's offscreen target and its primary both asked for the layout VA.  The second must NOT share it (the Windows kmt now refuses the fixed request over the live
 * resource, agxumd_vamap.h, as the fake always did): it lands in the swapchain window, so pass 1 samples a target that is not its own */
TEST(second_render_target_of_a_device_never_shares_the_first_ones_va)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_heap_alloc_in prim = rt_request(64, 64, AGX_DXGI_B8G8R8A8_UNORM), off = rt_request(64, 64, AGX_DXGI_R8G8B8A8_UNORM);
    agx_kmt_alloc a, b;
    uint64_t swap_next = 0, ab, ae, bb, be;
    int g = -1;

    CHECK_EQ(agx_heap_alloc(k, &prim, &swap_next, &a, &g, NULL), 0);
    CHECK_EQ(g, 0); CHECK_EQ(a.gpu_va, AGX_GEN1_RT_VA);
    CHECK_EQ(agx_heap_alloc(k, &off, &swap_next, &b, &g, NULL), 0);
    CHECK_EQ(g, 0);
    CHECK(b.gpu_va >= AGX_GEN1_SWAP_VA_BASE && b.gpu_va < AGX_GEN1_SWAP_VA_END);
    agx_vidmm_range(a.gpu_va, a.size, &ab, &ae);
    agx_vidmm_range(b.gpu_va, b.size, &bb, &be);
    CHECK(be <= ab || ae <= bb);                                         /* no shared 64 KB page */
    CHECK_EQ(agx_kmt_free(k, &b), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_free(k, &a), AGX_KMT_OK);
    agx_kmt_close(k);
}

/* the guard the Windows kmt uses (VidMm itself remaps a live range without an error) */
TEST(vamap_finds_overlaps_and_forgets_freed_ranges)
{
    static agx_vamap m;

    memset(&m, 0, sizeof m);
    CHECK_EQ(agx_vamap_add(&m, 0x40, 0x10000080000ull, 0x10000090000ull), 0);
    CHECK_EQ(agx_vamap_add(&m, 0x41, 0x10009000000ull, 0x10009020000ull), 0);
    CHECK_EQ(agx_vamap_hit(&m, 0x10000080000ull, 0x10000090000ull), 0);   /* the compose scenes' second target at the layout VA */
    CHECK_EQ(agx_vamap_hit(&m, 0x10000090000ull, 0x100000a0000ull), -1);  /* the next page is free */
    CHECK_EQ(agx_vamap_hit(&m, 0x10009010000ull, 0x10009030000ull), 1);
    CHECK_EQ(agx_vamap_del(&m, 0x40), 1);
    CHECK_EQ(agx_vamap_hit(&m, 0x10000080000ull, 0x10000090000ull), -1);
    CHECK_EQ(agx_vamap_add(&m, 0, 0x1000, 0x2000), -1);                  /* no handle */
    for (uint32_t i = m.n; i < AGX_VAMAP_MAX; i++)
        CHECK_EQ(agx_vamap_add(&m, 0x1000 + i, (uint64_t)i << 20, ((uint64_t)i << 20) + 0x10000), 0);
    CHECK_EQ(agx_vamap_add(&m, 0x9999, 0x1, 0x2), -1);
    CHECK_EQ(m.overflow, 1);
}

/* ---------------- PRIMARYLOSS.md: d3d12core's ALLOW_DISPLAY gate (CreateTestResourceAndHeap_Worker 0x18008ec74..0x18008ed44) ---------------- */

TEST(primary_gate_134_strips_allow_display_without_direct_flip)
{
    /* 134: agxkmd DisplayMode 3 owns the panel (DisplaySupported 1) but reports no SupportDirectFlip: DWM's 3456x2234 BGRA8 buffers lose ALLOW_DISPLAY (heap flags 0x20) */
    struct agx_primary_gate_in in = {1, 1, 0, 0, 87u};
    const char *why = NULL;

    CHECK(agx_primary_gate(&in, &why) == 0);
    CHECK(why && strstr(why, "DIRECTFLIP_SUPPORT 0") != NULL);
    in.direct_flip = 1;                                     /* the fix: SupportDirectFlip */
    CHECK(agx_primary_gate(&in, &why) == 1);
    in.display_supported = 0;                               /* a render-only adapter strips even with DirectFlip */
    CHECK(agx_primary_gate(&in, &why) == 0);
    CHECK(strstr(why, "DisplaySupported 0") != NULL);
}

TEST(primary_gate_cross_adapter_heap_skips_the_adapter_inputs_not_the_format)
{
    struct agx_primary_gate_in in = {1, 0, 0, 1, 87u};
    const char *why = NULL;

    CHECK(agx_primary_gate(&in, &why) == 1);
    in.dxgi_format = 2u;                                    /* R32G32B32A32_FLOAT: not in the scan-out table */
    CHECK(agx_primary_gate(&in, &why) == 0);
    CHECK(strstr(why, "scan-out table") != NULL);
}

TEST(primary_gate_unknown_inputs_say_unknown)
{
    struct agx_primary_gate_in in = {0, 1, 1, 0, 87u};

    CHECK(agx_primary_gate(&in, NULL) == -1);
}

TEST(primary_gate_scan_out_formats_are_the_d3d12core_table)
{
    /* DisplayScanOutSupport == 1 at FL 11.0 .. 12.2 (0x1804d1644): exactly these seven; B8G8R8X8 (88) and R16G16B16A16_UNORM (11) are not */
    static const uint32_t yes[] = {10u, 24u, 28u, 29u, 87u, 89u, 91u};
    uint32_t n = 0;

    for (uint32_t f = 0; f < 192u; f++)
        n += (uint32_t)agx_primary_format_displayable(f);
    CHECK(n == 7u);
    for (size_t i = 0; i < sizeof yes / sizeof yes[0]; i++)
        CHECK(agx_primary_format_displayable(yes[i]));
    CHECK(!agx_primary_format_displayable(88u) && !agx_primary_format_displayable(11u));
}
