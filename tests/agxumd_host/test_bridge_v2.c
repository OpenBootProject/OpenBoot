// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Bridge containers of generator v2 (M2-PREP "Generator v2" hardware list): ub_v2_0 .. ub_v2_3, built through the UMD's portable DDI layer with the REAL compiler (the shaders are DXIL
 * containers compiled at CreatePipelineState, generator v2 derives every pipeline word) and written as files for the monitor bridge (`agxfw render 11 <id>`, `render 9 1`, `render 20 0`,
 * `render 12`): <name>.rpl and <name>.crc here, <name>.exp / .rgba / .mask by tests/agxumd_host/tools/bridge_v2_exp.py.
 *
 * Needs the compiler library (make bridge_v2): without it every test SKIPs visibly.  AGXUMD_BRIDGE_V2_OUT = the directory the containers are written to (unset: build and check only).
 *   ub_v2_0  m2 pair (SV_VertexID, no vertex buffer, 10-word vertex uniform window), Draw(3, 1, 0, 0)
 *   ub_v2_1  the 6-entry table variant, Draw(3, 1, 3, 0): U8 = StartVertexLocation = 3
 *   ub_v2_2  vs_cbuffer + ps_textured, root CBV b0 (identity mvp, tint 1 0.5 0 1), 2x2 white texture, vertex buffer pos / col / uv with the 48-byte stride
 *   ub_v2_3  as ub_v2_2 with the 2x2 texture red green / blue white (nearest, clamp) and the tint 1 0.5 0.5 1
 *   ub_v2_4  (agx-depth) m2_tri_vs + m2_ps, vertex buffer of two solid triangles (near green z 0.4 drawn first, far red z 0.8 second, overlapping, one Draw(6)), a cleared depth32_float target, depth LESS + write
 * The application's constant buffer is its own memory, not the generator's: bridge_emit only writes the generator's segments, so the CBV page is added to the container as one more
 * segment at a VA inside the monitor's staging arena (the Windows path has it as an ordinary mapped allocation of the process). */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "agxumd_pipe.h"
#include "agx_test.h"
#include "bridge_emit.h"
#include "agxumd_front.h"
#include "agxumd_gen1.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_m2.h"
#include "agxumd_rtc.h"
#include "agx_render_replay.h"

#define M2DIR "../../win/gpu/agxumd/m2/"
#define USC_BASE AGX_UMD_USC_EXEC_BASE

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc(n ? (size_t)n : 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

static int spit(const char *dir, const char *name, const char *ext, const void *data, size_t len)
{
    char path[1024];
    FILE *f;
    int ok;

    snprintf(path, sizeof path, "%s/%s%s", dir, name, ext);
    f = fopen(path, "wb");
    if (!f)
        return -1;
    ok = fwrite(data, 1, len, f) == len;
    ok &= fclose(f) == 0;
    return ok ? 0 : -1;
}

/* AGXUMD_BRIDGE_V2_SIZE=<w>x<h> (agx-rtsize): the target of the case; default 64x64.  The container name gets the suffix _<w>x<h> when the size is not 64x64. */
static uint32_t g_w = 64, g_h = 64;

static const char *getenv_d(const char *n, const char *d) { const char *v = getenv(n); return v && *v ? v : d; }

static char g_log[16384];
static void cap_log(void *u, const char *line)
{
    size_t n = strlen(g_log);

    (void)u;
    snprintf(g_log + n, sizeof g_log - n, "%s\n", line);
}
static int g_err;
static void cap_err(void *u, int e) { (void)u; (void)e; g_err++; }

/* the vertex buffer of the textured cases: pos4 col4 uv2 pad2 per vertex (the 48-byte stride of the template's class); vs_cbuffer reads the position (xyz) and the uv */
static void make_vertices(float v[36])
{
    static const float pos[3][2] = { { -0.4f, -0.4f }, { 0.4f, -0.4f }, { 0.0f, 0.4f } };
    static const float uv[3][2] = { { 0.0f, 1.0f }, { 1.0f, 1.0f }, { 0.5f, 0.0f } };    /* u = (x + 0.4) / 0.8, v = (0.4 - y) / 0.8: the quadrants of the 2x2 texture meet at the triangle's middle */

    memset(v, 0, 36 * sizeof(float));
    for (int i = 0; i < 3; i++) {
        v[12 * i + 0] = pos[i][0]; v[12 * i + 1] = pos[i][1]; v[12 * i + 2] = 0.5f; v[12 * i + 3] = 1.0f;
        v[12 * i + 4] = v[12 * i + 5] = v[12 * i + 6] = v[12 * i + 7] = 1.0f;
        v[12 * i + 8] = uv[i][0]; v[12 * i + 9] = uv[i][1];
    }
}

typedef struct bcase {
    const char *name, *vs, *ps;
    int fetch;                      /* a vertex buffer + the template's 3 element layout */
    int textured, tex_pattern;      /* 0 = 2x2 white, 1 = red green / blue white */
    uint32_t first_vertex;
    float tint[4];
    int cbv;
    int depth;                      /* agx-depth: two triangles, a depth32_float target cleared to 1.0, DepthEnable LESS write, one Draw(6) */
    int checker;                    /* agx-tex: ub_v2_5, a 4x4 checkerboard (point, clamp) on a quad of two triangles (6 vertices, one Draw(6)), identity mvp, tint white */
} bcase;

/* the two triangles of ub_v2_4 / d3d12tri --depth (NDC xy, z, solid colour): near = green z 0.4 (drawn FIRST), far = red z 0.8 (drawn second: without a depth test it would cover the near one in
 * the overlap).  m2_tri_vs computes clip = (p.xy * p.z, p.z, 1): the vertex buffer carries p.xy = ndc.xy / z.  The colour is stored B, G, R, A (the pixel shader swizzles .bgra). */
static const float depth_tris[2][3][2] = { { { -0.4f, -0.5f }, { 0.9f, -0.5f }, { 0.25f, 0.6f } }, { { -0.8f, -0.7f }, { 0.8f, -0.7f }, { 0.0f, 0.8f } } };
static const float depth_z[2] = { 0.4f, 0.8f };
static const float depth_bgra[2][4] = { { 0.0f, 1.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 1.0f, 1.0f } };

static void make_depth_vertices(float v[72])
{
    memset(v, 0, 72 * sizeof(float));
    for (int t = 0; t < 2; t++)
        for (int i = 0; i < 3; i++) {
            float *p = v + 12 * (3 * t + i);

            p[0] = depth_tris[t][i][0] / depth_z[t]; p[1] = depth_tris[t][i][1] / depth_z[t]; p[2] = depth_z[t]; p[3] = 1.0f;
            memcpy(p + 4, depth_bgra[t], sizeof depth_bgra[t]);
        }
}

/* ub_v2_5 / d3d12tri --tex: the quad (NDC x, y in [-0.75, 0.75], z 0.5) as two triangles, uv 0..1 over it (v = 0 at the top: D3D12), sampling the 4x4 checkerboard below */
static void make_quad_vertices(float v[72])
{
    static const float p[6][2] = { { -0.75f, -0.75f }, { 0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, 0.75f } };

    memset(v, 0, 72 * sizeof(float));
    for (int i = 0; i < 6; i++) {
        v[12 * i + 0] = p[i][0]; v[12 * i + 1] = p[i][1]; v[12 * i + 2] = 0.5f; v[12 * i + 3] = 1.0f;
        v[12 * i + 4] = v[12 * i + 5] = v[12 * i + 6] = v[12 * i + 7] = 1.0f;
        v[12 * i + 8] = (p[i][0] + 0.75f) / 1.5f; v[12 * i + 9] = (0.75f - p[i][1]) / 1.5f;
    }
}

static const agx_front_elem tri_layout[3] = {
    { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 0, 16, AGX_DXGI_R32G32B32A32_FLOAT, 0, 1, 0 }, { 0, 32, AGX_DXGI_R32G32_FLOAT, 0, 2, 0 },
};

#define CBV_VA (((1ull << 40) + 0x580000ull) - 0x4000ull)      /* the last 16 KiB page of the staging arena's high window */

static char sizesuffix[32];

static int build_case(const bcase *c, const char *outdir)
{
    const char *p1 = getenv_d("AGXUMD_M2_PACK", "./scratch/agxgen/s3/packs/s2_r6_both_own.pack");
    const char *p2 = getenv_d("AGXUMD_M2_TEX_PACK", "./scratch/agxgen/s3/packs/s3_tex_own.pack");
    const char *p3 = getenv_d("AGXUMD_M2_DEPTH_PACK", "./scratch/agxgen/s3/packs/s3_depth_a_own.pack");
    size_t pl1 = 0, pl2 = 0, pl3 = 0, vl = 0, sl = 0;
    uint8_t *pk1 = slurp(p1, &pl1), *pk2 = slurp(p2, &pl2), *pk3 = slurp(p3, &pl3), *vs = slurp(c->vs, &vl), *ps = slurp(c->ps, &sl);
    agx_kmt *k = NULL;
    agx_front *f = NULL;
    agx_front_config fc;
    agx_front_pack fp[3];
    agx_front_shader svs, sps;
    agx_front_pso_desc d;
    agx_pso_state pst;
    agx_kmt_alloc rt, dep, heap, cbv, tex, up;
    agx_kmt_ctx *ctx = NULL;
    agx_flist fl;
    agx_target tgt, dsv;
    agx_vertex_buffer vbv;
    agx_viewport vp = { 0, 0, (float)g_w, (float)g_h, 0.0f, 1.0f };
    agx_gen1_rtsize rsz, dsz;
    char oname[64];
    float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f }, verts[72];
    void *cpu = NULL;
    uint64_t fence = 0;
    agx_flist *lists[1];
    int rc = -1, fl_live = 0, shaders = 0;
    const agx_gen_result *res;
    const agx_fake_submit *cap;
    agx_gen_result ext;
    uint8_t *cont = NULL;
    size_t clen = 0;

    memset(&dep, 0, sizeof dep); memset(&dsv, 0, sizeof dsv); memset(&heap, 0, sizeof heap); memset(&cbv, 0, sizeof cbv); memset(&tex, 0, sizeof tex); memset(&up, 0, sizeof up);
    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make bridge_v2)"); rc = 0; goto done; }
    if (!pk1 || !pk2 || !pk3 || !vs || !ps) { agx_skip("template packs or DXIL containers not readable"); rc = 0; goto done; }
    k = agx_kmt_fake_open();
    memset(&fc, 0, sizeof fc);
    fc.log = cap_log;
    fc.rtc_mode = AGX_RTC_MODE_ONLY;                           /* no fallback: a refusal of the compiler is a failure here */
    fp[0].vs_key = AGX_M2_VS_KEY; fp[0].ps_key = AGX_M2_PS_KEY; fp[0].data = pk1; fp[0].len = pl1;
    fp[1].vs_key = AGX_M2_TEX_VS_KEY; fp[1].ps_key = AGX_M2_TEX_PS_KEY; fp[1].data = pk2; fp[1].len = pl2;
    fp[2].vs_key = AGX_M2_DEPTH_VS_KEY; fp[2].ps_key = AGX_M2_DEPTH_PS_KEY; fp[2].data = pk3; fp[2].len = pl3;
    fc.rtc_tpl_depth_vs = AGX_M2_DEPTH_VS_KEY; fc.rtc_tpl_depth_ps = AGX_M2_DEPTH_PS_KEY;
    fc.packs = fp; fc.npacks = 3;
    fc.rtc_tpl_vs = AGX_M2_VS_KEY; fc.rtc_tpl_ps = AGX_M2_PS_KEY;
    fc.rtc_tpl_tex_vs = AGX_M2_TEX_VS_KEY; fc.rtc_tpl_tex_ps = AGX_M2_TEX_PS_KEY;
    f = agx_front_create(k, &fc);
    CHECK(f != NULL);
    if (!f)
        goto done;
    /* application resources */
    CHECK_EQ(agx_gen1_rt_size(agx_gen1_rt_format(AGX_DXGI_R8G8B8A8_UNORM), g_w, g_h, &rsz), 0);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, AGX_GEN1_RT_VA, rsz.alloc, AGX_ALLOC_KIND_TARGET, 0, NULL, &rt), 0);
    memset(&tgt, 0, sizeof tgt);
    tgt.gpu_va = rt.gpu_va; tgt.size_bytes = rt.size; tgt.width = g_w; tgt.height = g_h; tgt.pitch_bytes = g_w * 4;
    tgt.format = AGX_FMT_RGBA8_UNORM; tgt.resource_id = 1; tgt.layout = AGX_LAYOUT_COMPRESSED; tgt.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM;
    if (c->depth) {                                     /* the depth plane: where the layout puts it (behind the colour allocation), the compressed plane of the size rule */
        CHECK_EQ(agx_gen1_depth_size(g_w, g_h, &dsz), 0);
        CHECK_EQ(agx_kmt_alloc_buffer_at(k, agx_gen1_depth_va(rsz.alloc), dsz.alloc, AGX_ALLOC_KIND_TARGET, 0, NULL, &dep), 0);
        memset(&dsv, 0, sizeof dsv);
        dsv.gpu_va = dep.gpu_va; dsv.size_bytes = dep.size; dsv.width = g_w; dsv.height = g_h; dsv.pitch_bytes = g_w * 4;
        dsv.format = AGX_FMT_D32_FLOAT; dsv.resource_id = 2; dsv.layout = AGX_LAYOUT_COMPRESSED; dsv.dxgi_format = AGX_DXGI_D32_FLOAT;
    }
    if (c->fetch) {
        if (c->depth) make_depth_vertices(verts); else if (c->checker) make_quad_vertices(verts); else make_vertices(verts);
        CHECK_EQ(agx_kmt_alloc_buffer(k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &heap), 0);
        CHECK_EQ(agx_kmt_lock(k, &heap, &cpu), 0);
        memcpy(cpu, verts, c->depth || c->checker ? 72 * sizeof(float) : 36 * sizeof(float));
        CHECK_EQ(agx_kmt_unlock(k, &heap), 0);
        CHECK_EQ(agx_front_heap_register(f, &heap), 0);
    }
    if (c->cbv) {
        float cb[20] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0 };

        memcpy(cb + 16, c->tint, sizeof c->tint);
        CHECK_EQ(agx_kmt_alloc_buffer_at(k, CBV_VA, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &cbv), 0);
        CHECK_EQ(agx_kmt_lock(k, &cbv, &cpu), 0);
        memcpy(cpu, cb, sizeof cb);
        CHECK_EQ(agx_kmt_unlock(k, &cbv), 0);
    }
    if (c->textured) {
        uint8_t *u;
        static const uint8_t texel[2][2][4] = { { { 255, 0, 0, 255 }, { 0, 255, 0, 255 } }, { { 0, 0, 255, 255 }, { 255, 255, 255, 255 } } };

        agx_kmt_alloc_buffer(k, 0x8000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &tex);
        CHECK_EQ(agx_kmt_alloc_buffer(k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &up), 0);
        CHECK_EQ(agx_kmt_lock(k, &up, &cpu), 0);
        u = (uint8_t *)cpu;
        memset(u, 0, up.size);
        for (int y = 0; y < 2; y++)
            for (int x = 0; x < 2; x++)
                memcpy(u + y * 256 + 4 * x, c->tex_pattern ? texel[y][x] : texel[1][1], 4);     /* 256-byte rows: the D3D12 footprint pitch */
        if (c->checker)                                    /* the 4x4 checkerboard: cell (x + y) even = white, odd = blue (0, 0, 255, 255) */
            for (int y = 0; y < 4; y++)
                for (int x = 0; x < 4; x++) {
                    static const uint8_t white[4] = { 255, 255, 255, 255 }, blue[4] = { 0, 0, 255, 255 };

                    memcpy(u + y * 256 + 4 * x, ((x + y) & 1) ? blue : white, 4);
                }
        CHECK_EQ(agx_kmt_unlock(k, &up), 0);
        CHECK_EQ(agx_front_heap_register(f, &up), 0);
    }
    /* CreateVertexShader / CreatePixelShader / CreatePipelineState: the compile happens here */
    CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_VERTEX, vs, vl, &svs), 0);
    CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_PIXEL, ps, sl, &sps), 0);
    shaders = 1;
    memset(&d, 0, sizeof d);
    d.id = 1; d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 1; d.topology_type = 3;
    if (c->fetch) { d.have_layout = 1; d.nelem = 3; d.elem = tri_layout; }
    agx_front_default_state(&pst);
    pst.have_raster = 1; pst.cull_mode = 1;
    pst.depth_enable = 0; pst.depth_write = 0;
    if (c->depth) {
        d.dsv_format = AGX_DXGI_D32_FLOAT;
        pst.have_depth = 1; pst.depth_enable = 1; pst.depth_write = 1; pst.depth_func = 2;      /* D3D12_COMPARISON_FUNC_LESS */
    }
    d.state = &pst;
    g_log[0] = 0;
    CHECK_EQ(agx_front_pso_create(f, &d, &svs, &sps), 0);
    printf("      %s: compile / derivation log:\n%s", c->name, g_log);
    CHECK(strstr(g_log, "derived (plain class)") != NULL || strstr(g_log, "derived (textured class)") != NULL);
    if (c->depth)
        CHECK(strstr(g_log, "derived (depth class)") != NULL);
    if (c->textured)
        CHECK(strstr(g_log, "derived (textured class)") != NULL);

    agx_flist_init(&fl, f, cap_err, NULL);
    fl_live = 1;
    g_err = 0;
    if (c->textured) {
        agx_copy_texture ct;

        memset(&ct, 0, sizeof ct);
        ct.dst_resource_id = 3; ct.dst_subresource = 0; ct.dst_width = c->checker ? 4 : 2; ct.dst_height = c->checker ? 4 : 2; ct.dst_format = AGX_DXGI_R8G8B8A8_UNORM;
        ct.src_va = up.gpu_va; ct.src_format = AGX_DXGI_R8G8B8A8_UNORM; ct.src_width = c->checker ? 4 : 2; ct.src_height = c->checker ? 4 : 2; ct.src_depth = 1;
        ct.src_row_pitch = 256; ct.src_slice_pitch = 256 * ct.src_height;
        agx_flist_copy_texture(&fl, &ct);
    }
    agx_flist_set_pipeline(&fl, 1);
    agx_flist_set_render_targets(&fl, 1, &tgt, c->depth ? &dsv : NULL);
    agx_flist_clear_rtv(&fl, &tgt, clear, 0);
    if (c->depth)
        agx_flist_clear_dsv(&fl, &dsv, AGX_CLEAR_DEPTH, 1.0f, 0, 0);
    if (c->textured) {
        agx_srv srv;
        agx_sampler_desc smp;

        memset(&srv, 0, sizeof srv);
        srv.resource_id = 3; srv.gpu_va = tex.gpu_va; srv.size_bytes = tex.size; srv.width = c->checker ? 4 : 2; srv.height = c->checker ? 4 : 2; srv.pitch_bytes = c->checker ? 16 : 8;
        srv.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM; srv.view_format = AGX_DXGI_R8G8B8A8_UNORM; srv.layout = AGX_LAYOUT_LINEAR; srv.mip_levels = 1; srv.swizzle = 0x1688;
        agx_flist_set_srv(&fl, 0, &srv);
        memset(&smp, 0, sizeof smp);
        smp.filter = 0; smp.addr_u = smp.addr_v = smp.addr_w = 3; smp.max_anisotropy = 1; smp.compare_func = 8;
        smp.min_lod = 0.0f; smp.max_lod = 3.4028234663852886e+38f;
        agx_flist_set_sampler(&fl, 0, &smp);
    }
    if (c->cbv)
        agx_flist_set_cbv(&fl, 0, CBV_VA, 256);
    agx_flist_set_viewports(&fl, 1, &vp);
    agx_flist_set_topology(&fl, AGX_TOPO_TRIANGLELIST);
    if (c->fetch) {
        vbv.slot = 0; vbv.gpu_va = heap.gpu_va; vbv.size_bytes = c->depth || c->checker ? 72 * sizeof(float) : 36 * sizeof(float); vbv.stride_bytes = 48;
        agx_flist_set_vertex_buffers(&fl, 0, 1, &vbv);
    }
    /* ub_v2_4: ONE Draw(6): near triangle (vertices 0..2) then far triangle (3..5).  Two draws with StartVertexLocation 0 and 3 would put different first-vertex words in the vertex uniform table
     * of the one pipeline launch (U8): generator v2 refuses that ("one vertex uniform table per pipeline launch"); the depth order of the primitives is the same */
    agx_flist_draw(&fl, c->depth || c->checker ? 6 : 3, 1, c->first_vertex, 0);
    agx_flist_barrier(&fl, 0, 0, 0);
    CHECK_EQ(agx_flist_close(&fl), 0);
    CHECK_EQ(g_err, 0);
    CHECK_EQ(fl.refused, 0);

    CHECK_EQ(agx_kmt_ctx_create(k, NULL, USC_BASE, &ctx), 0);
    lists[0] = &fl;
    g_log[0] = 0;
    CHECK_EQ(agx_front_execute(f, ctx, lists, 1, &fence), 0);
    if (g_log[0])
        printf("      %s: execute log:\n%s", c->name, g_log);
    CHECK_EQ(g_err, 0);
    cap = agx_kmt_fake_submit_at(k, 0);
    CHECK(cap != NULL);
    res = agx_gen1_last(agx_front_gen1(f));
    CHECK(res != NULL);
    if (!cap || !res)
        goto done;
    {
        agx_submit_hdr h;
        agx_cmd_render rec0;
        uint8_t user0[AGX_USER_BLOCK_BYTES];
        agx_submit_limits lim = { 0, 1ull << 44, USC_BASE, AGX_SUBMIT_MAX_PASSES, AGX_SUBMIT_SIZE(AGX_SUBMIT_MAX_PASSES), 0 };

        CHECK_EQ(agx_submit_validate_mapped(cap->priv, cap->priv_size, &lim), AGX_SUBMIT_OK);
        agx_abi_copy(&h, cap->priv, sizeof h);
        agx_abi_copy(&rec0, cap->priv + sizeof h, sizeof rec0);
        agx_abi_copy(user0, cap->priv + sizeof h + sizeof rec0, sizeof user0);
        CHECK_EQ(h.pass_count, 1);
        CHECK_EQ(rec0.color.va, AGX_GEN1_RT_VA);
        ext = *res;
        if (c->cbv) {                                      /* the application's constant buffer page as one more segment of the container */
            CHECK(ext.nseg < AGX_GEN_MAX_SEGS);
            for (uint32_t i = 0; i < ext.nseg; i++)
                CHECK(CBV_VA + 0x4000 <= ext.seg[i].va || ext.seg[i].va + ext.seg[i].size <= CBV_VA);   /* no overlap with the generator's segments */
            ext.seg[ext.nseg].va = CBV_VA;
            ext.seg[ext.nseg].size = 0x4000;
            ext.seg[ext.nseg].kind = AGX_RPL_SEG_DATA;
            ext.seg[ext.nseg].alloc = cbv;
            ext.nseg++;
        }
        CHECK_EQ(bridge_emit(k, &ext, user0, cap->priv, cap->priv_size, &cont, &clen), 0);
    }
    if (cont) {
        struct agx_rpl r;
        uint64_t dst[AGX_RPL_MAXSEG];
        uint32_t off[AGX_RPL_MAXSEG], total;

        CHECK_EQ(agx_rpl_open(&r, cont, clen), AGX_OK);
        if (g_w == 64 && g_h == 64)
            CHECK_EQ(agx_rpl_plan_arena(&r, dst, off, &total), AGX_OK);
        else                                              /* a larger target is staged by the monitor in its own buffer when a segment leaves the arena windows (agx_rpl_plan, identity bases) */
            CHECK_EQ(agx_rpl_plan_arena(&r, dst, off, &total) == AGX_OK || agx_rpl_plan(&r, 0, 0, dst, off, &total) == AGX_OK, 1);
        CHECK(clen <= 0x100000);
        printf("      %s: container %zu bytes, %u segments, abi blob %u bytes\n", c->name, clen, (unsigned)r.nseg, (unsigned)cap->priv_size);
        if (outdir) {
            char crc[10];

            bridge_crc_sidecar(cont, clen, crc);
            snprintf(oname, sizeof oname, "%s%s", c->name, g_w == 64 && g_h == 64 ? "" : sizesuffix);
            CHECK_EQ(spit(outdir, oname, ".rpl", cont, clen), 0);
            CHECK_EQ(spit(outdir, oname, ".crc", crc, 9), 0);
        }
        rc = 0;
    }
done:
    if (fl_live)
        agx_flist_free(&fl);
    if (shaders) {
        agx_front_shader_free(&svs);
        agx_front_shader_free(&sps);
    }
    if (f)
        agx_front_destroy(f);
    if (k && ctx)
        agx_kmt_ctx_destroy(k, ctx);
    if (k)
        agx_kmt_close(k);
    free(pk1); free(pk2); free(pk3); free(vs); free(ps); free(cont);
    return rc;
}

static void size_from_env(void)
{
    const char *e = getenv("AGXUMD_BRIDGE_V2_SIZE");
    unsigned w, h;

    if (e && sscanf(e, "%ux%u", &w, &h) == 2 && w && h) {
        g_w = w;
        g_h = h;
        snprintf(sizesuffix, sizeof sizesuffix, "_%ux%u", w, h);
    }
}

static const char *outdir_or_null(void)
{
    const char *o = getenv("AGXUMD_BRIDGE_V2_OUT");

    if (o && *o && mkdir(o, 0777) != 0 && errno != EEXIST)
        return NULL;
    return o && *o ? o : NULL;
}

TEST(ub_v2_0_m2_pair_no_vertex_buffer)
{
    size_from_env();
    bcase c = { "ub_v2_0", M2DIR "m2_vs.dxil", M2DIR "m2_ps.dxil", 0, 0, 0, 0, { 0, 0, 0, 0 }, 0, 0, 0 };

    CHECK_EQ(build_case(&c, outdir_or_null()), 0);
}

TEST(ub_v2_1_start_vertex_location_3)
{
    size_from_env();
    CHECK(1);
    if (g_w != 64 || g_h != 64)
        return;                                       /* the size cases are ub_v2_0 only */
    bcase c = { "ub_v2_1", M2DIR "m2_vs_start3.dxil", M2DIR "m2_ps.dxil", 0, 0, 0, 3, { 0, 0, 0, 0 }, 0, 0, 0 };

    CHECK_EQ(build_case(&c, outdir_or_null()), 0);
}

TEST(ub_v2_2_cbuffer_vertex_shader_and_textured_pixel_shader_white_texture)
{
    size_from_env();
    CHECK(1);
    if (g_w != 64 || g_h != 64)
        return;                                       /* the size cases are ub_v2_0 only */
    bcase c = { "ub_v2_2", "data/vs_cbuffer.cso", "data/ps_textured.cso", 1, 1, 0, 0, { 1.0f, 0.5f, 0.0f, 1.0f }, 1, 0, 0 };

    CHECK_EQ(build_case(&c, outdir_or_null()), 0);
}

TEST(ub_v2_3_two_by_two_nearest_texture)
{
    size_from_env();
    CHECK(1);
    if (g_w != 64 || g_h != 64)
        return;                                       /* the size cases are ub_v2_0 only */
    bcase c = { "ub_v2_3", "data/vs_cbuffer.cso", "data/ps_textured.cso", 1, 1, 1, 0, { 1.0f, 0.5f, 0.5f, 1.0f }, 1, 0, 0 };

    CHECK_EQ(build_case(&c, outdir_or_null()), 0);
}

TEST(ub_v2_5_textured_quad_4x4_checkerboard_point_filter)
{
    size_from_env();
    if (g_w != 64 || g_h != 64)
        return;                                       /* the size cases are ub_v2_0 only */
    bcase c = { "ub_v2_5", "data/vs_cbuffer.cso", "data/ps_textured.cso", 1, 1, 0, 0, { 1.0f, 1.0f, 1.0f, 1.0f }, 1, 0, 1 };
    CHECK_EQ(build_case(&c, outdir_or_null()), 0);
}

TEST(ub_v2_4_two_triangles_with_depth_less)
{
    size_from_env();
    CHECK(1);
    if (g_w != 64 || g_h != 64)
        return;                                       /* the size cases are ub_v2_0 only */
    bcase c = { "ub_v2_4", M2DIR "m2_tri_vs.dxil", M2DIR "m2_ps.dxil", 1, 0, 0, 0, { 0, 0, 0, 0 }, 0, 1, 0 };

    CHECK_EQ(build_case(&c, outdir_or_null()), 0);
}
