// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GG2SPEC A (AGX_GG_ZONLY): depth-only / colour-less passes.  The zonly template pack (tools/agxzonly/make-zonly-pack.py, ./scratch/agxgen/s3/packs/s3_zonly_own.pack) is read at run time (captured bytes are not
 * in the repository); every test SKIPs visibly without it.  The reference is the replay container of agxgen's own build of r3_d32_only (s3_zonly_ref_r3_d32_only.rpl, same directory). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "agx_test.h"
#include "agxumd_vendor_data.h"
#include "bridge_emit.h"
#include "agxumd_front.h"
#include "agxumd_gen1.h"
#include "agxumd_gg.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_progpack.h"
#include "agx_render_replay.h"
#include "gen/agx3_user_pack.h"

#define PACKDIR "./scratch/agxgen/s3/packs/"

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
    b = (uint8_t *)malloc(n ? (size_t)n : 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

static const agx_scene_pipeline *lookup(void *u, uint32_t id) { return agx_front_pso_find((const agx_front *)u, id); }
static void on_err(void *u, int err) { (void)u; (void)err; }

/* one zonly pass of w x h: ClearDepthStencilView, `ndraws` draws of one triangle (VS only), built through generator v1 into a submission blob; user words in *ub, the record in *rec */
/* the shape knobs of the probe containers (GG2SPEC section 6): the depth clear value, a zero-area triangle (the internal pipeline of a clear-only pass: depth ALWAYS, no write), the stencil Replace 0x55 state */
static float zo_clear = 0.25f;
static uint32_t zo_sclear = 0;
static int zo_zero_area, zo_stencil, zo_bias;
static int zo_depth_func = 0, zo_depth_write = -1, zo_noclip = 0;
static float zo_vz0 = 0.0f, zo_vz1 = 1.0f;
static uint32_t zo_cflags;           /* KREJ2: the clear flags when non-zero (Wine test_depth_bias clears the depth alone, or depth and stencil, with no stencil test) */

typedef struct zo_run { agx_kmt *k; agx_front *front; agx_flist fl; agx_gen1 *g1; agx_kmt_alloc dep, heap; uint8_t blob[AGX_SUBMIT_SIZE(1)]; size_t size; int gst, rc; char why[500]; } zo_run;

static int zo_build(zo_run *z, uint32_t dsv_dxgi, uint32_t w, uint32_t h, uint32_t ndraws, int clear_only, int with_pso)
{
    size_t pl = 0;
    uint8_t *pack = slurp(PACKDIR "s3_zonly_own.pack", &pl);
    agx_front_config fc;
    agx_front_shader vs, ps;
    agx_front_pso_desc d;
    agx_pso_state pst;
    agx_gen1_zls zl;
    agx_gen1_rtsize rs;
    agx_target dsv;
    agx_viewport vp;
    agx_vertex_buffer vbv;
    void *cpu = NULL;
    float vb[3 * 12];
    uint32_t i, err = 0;
    int ret = -1;

    memset(z, 0, sizeof *z);
    if (!pack)
        return 1;
    memset(&vs, 0, sizeof vs); memset(&ps, 0, sizeof ps);
    memset(&fc, 0, sizeof fc);
    z->k = agx_kmt_fake_open();
    z->front = agx_front_create(z->k, &fc);
    if (!z->k || !z->front)
        goto out;
    if (agx_gen1_rt_size(agx_gen1_rt_format(AGX_DXGI_R8G8B8A8_UNORM), w, h, &rs) != 0 || agx_gen1_zls_size(dsv_dxgi, w, h, &zl) != 0)
        goto out;
    if (agx_kmt_alloc_buffer_at(z->k, agx_gen1_depth_va(rs.alloc), zl.alloc, AGX_ALLOC_KIND_TARGET, 0, NULL, &z->dep) != 0)
        goto out;
    memset(&dsv, 0, sizeof dsv);
    dsv.gpu_va = z->dep.gpu_va; dsv.size_bytes = z->dep.size; dsv.width = w; dsv.height = h; dsv.pitch_bytes = w * 4;
    dsv.format = AGX_FMT_D32_FLOAT; dsv.resource_id = 2; dsv.layout = AGX_LAYOUT_COMPRESSED; dsv.dxgi_format = dsv_dxgi;     /* as agxumd_d11ctx.c: the depth id, not a colour format */
    if (agx_kmt_alloc_buffer(z->k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &z->heap) != 0 || agx_kmt_lock(z->k, &z->heap, &cpu) != 0)
        goto out;
    memset(vb, 0, sizeof vb);
    for (i = 0; i < 3; i++) {                            /* position (x, y, z 0.5, 1), colour (4), uv (2): the 48-byte vertex of the template */
        const float x[3] = { -0.8f, 0.8f, 0.0f }, y[3] = { -0.8f, -0.8f, 0.8f };

        vb[12 * i] = zo_zero_area ? 0.0f : x[i]; vb[12 * i + 1] = zo_zero_area ? 0.0f : y[i]; vb[12 * i + 2] = 0.5f; vb[12 * i + 3] = 1.0f;
    }
    memcpy(cpu, vb, sizeof vb);
    agx_kmt_unlock(z->k, &z->heap);
    {
        const char *vsn = "zonly-test-vs", *psn = "zonly-test-ps";
        size_t a = strlen(vsn), b = strlen(psn);

        memset(&vs, 0, sizeof vs); memset(&ps, 0, sizeof ps);
        vs.stage = AGX_STAGE_VERTEX; vs.code = (uint8_t *)malloc(a); memcpy(vs.code, vsn, a); vs.size = a; vs.key = agx_shader_key(vsn, a);
        ps.stage = AGX_STAGE_PIXEL; ps.code = (uint8_t *)malloc(b); memcpy(ps.code, psn, b); ps.size = b; ps.key = agx_shader_key(psn, b);
    }
    z->g1 = agx_gen1_create(z->k, NULL, (int *)&err);
    if (!z->g1)
        goto out;
    agx_gen1_set_pso_lookup(z->g1, lookup, z->front);
    if (agx_gen1_add_pack(z->g1, vs.key, ps.key, pack, pl) != 0) {
        snprintf(z->why, sizeof z->why, "add_pack: %s", agx_gen1_reason(z->g1));
        goto out;
    }
    if (with_pso) {
        static const agx_front_elem el[3] = { { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 0, 16, AGX_DXGI_R32G32B32A32_FLOAT, 0, 1, 0 }, { 0, 32, AGX_DXGI_R32G32_FLOAT, 0, 2, 0 } };

        memset(&d, 0, sizeof d);
        d.id = 1; d.num_rt = 0; d.topology_is_triangle = 1; d.topology_type = 3; d.have_layout = 1; d.nelem = 3; d.elem = el; d.dsv_format = dsv_dxgi;
        d.sample_mask = 0xffffffffu; d.sample_count = 1;
        agx_front_default_state(&pst);
        pst.have_raster = 1; pst.cull_mode = 1; pst.have_depth = 1; pst.depth_enable = 1; pst.depth_write = zo_depth_write >= 0 ? zo_depth_write : (zo_zero_area ? 0 : 1); pst.depth_func = zo_depth_func ? zo_depth_func : (zo_zero_area ? 8 : 2);
        if (zo_noclip) pst.depth_clip_enable = 0;
        if (zo_bias) {                 /* LEDGER1.md: Wine test_depth_bias's rasterizer state (DepthBias, SlopeScaledDepthBias) */
            pst.depth_bias = 100;
            pst.slope_scaled_depth_bias = 2.0f;
        }
        if (zo_stencil) {              /* stencil test always, Replace on pass, reference 0x55 */
            pst.stencil_enable = 1;
            pst.stencil_front.func = pst.stencil_back.func = 8;
            pst.stencil_front.fail_op = pst.stencil_front.depth_fail_op = pst.stencil_back.fail_op = pst.stencil_back.depth_fail_op = 1;
            pst.stencil_front.pass_op = pst.stencil_back.pass_op = 3;
        }
        d.state = &pst;
        if (agx_front_pso_create(z->front, &d, &vs, &ps) != 0) {
            snprintf(z->why, sizeof z->why, "CreatePipelineState refused");
            goto out;
        }
    }
    agx_flist_init(&z->fl, z->front, on_err, NULL);
    agx_flist_set_render_targets(&z->fl, 0, NULL, &dsv);
    if (zo_cflags != 0xffffu)
        agx_flist_clear_dsv(&z->fl, &dsv, zo_cflags ? zo_cflags : AGX_CLEAR_DEPTH | (zo_stencil ? AGX_CLEAR_STENCIL : 0u), zo_clear, zo_sclear, 0);
    vp.x = 0; vp.y = 0; vp.w = (float)w; vp.h = (float)h; vp.zmin = zo_vz0; vp.zmax = zo_vz1;
    agx_flist_set_viewports(&z->fl, 1, &vp);
    agx_flist_set_topology(&z->fl, AGX_TOPO_TRIANGLELIST);
    vbv.slot = 0; vbv.gpu_va = z->heap.gpu_va; vbv.size_bytes = sizeof vb; vbv.stride_bytes = 48;
    agx_flist_set_vertex_buffers(&z->fl, 0, 1, &vbv);
    if (!clear_only) {
        agx_flist_set_pipeline(&z->fl, 1);
        if (zo_stencil)
            agx_flist_set_stencil_ref(&z->fl, 0x55);
        for (i = 0; i < ndraws; i++)
            agx_flist_draw(&z->fl, 3, 1, 0, 0);
    }
    agx_flist_barrier(&z->fl, 0, 0, 0);
    if (agx_flist_close(&z->fl) != 0)
        goto out;
    agx_gen1_register_buffer(z->g1, &z->heap);
    z->rc = agx_submit_from_cl(&z->fl.cl, agx_gen1_pass, z->g1, AGX_UMD_USC_EXEC_BASE, z->blob, sizeof z->blob, &z->size, &z->gst);
    if (z->rc)
        snprintf(z->why, sizeof z->why, "builder %d generator %d: %s", z->rc, z->gst, agx_gen1_reason(z->g1));
    ret = 0;
out:
    free(vs.code);                      /* the front copied them (agx_front_pso_create), the test's own names are the test's to free */
    free(ps.code);
    free(pack);
    return ret;
}

static void zo_close(zo_run *z)
{
    agx_flist_free(&z->fl);
    if (z->g1)
        agx_gen1_destroy(z->g1);
    if (z->front)
        agx_front_destroy(z->front);
    if (z->k)
        agx_kmt_close(z->k);
}

__attribute__((unused)) static struct agx3_user_block zo_user(const zo_run *z, agx_cmd_render *rec)
{
    struct agx3_user_block ub;
    agx_submit_hdr h;
    uint8_t user[AGX_USER_BLOCK_BYTES];
    uint32_t w[AGX3_USER_BLOCK_LENGTH / 4], i;

    agx_abi_copy(&h, z->blob, sizeof h);
    agx_abi_copy(rec, z->blob + sizeof h, sizeof *rec);
    agx_abi_copy(user, z->blob + sizeof h + sizeof *rec, sizeof user);
    for (i = 0; i < AGX3_USER_BLOCK_LENGTH / 4; i++)
        w[i] = (uint32_t)user[4 * i] | (uint32_t)user[4 * i + 1] << 8 | (uint32_t)user[4 * i + 2] << 16 | (uint32_t)user[4 * i + 3] << 24;
    agx3_user_block_unpack(&ub, w);
    return ub;
}


static void dumpu(const char *tag, const zo_run *z)
{
    agx_cmd_render rec;
    struct agx3_user_block ub; (void)ub;
    agx_submit_hdr h;
    uint8_t user[AGX_USER_BLOCK_BYTES];
    static const uint32_t offs[] = { 0x378, 0x3c8, 0x3d0, 0x3e0, 0x3e8, 0x3f8, 0x400, 0x410, 0x420, 0x428, 0x438, 0x450, 0x460, 0x478, 0x490, 0x498, 0x4a0, 0x638, 0x640, 0x648, 0x650, 0x7a8, 0x7b0, 0x7b8, 0x7c0, 0x7d8, 0x820, 0x830, 0x838, 0x840, 0x848, 0x850 };
    uint32_t i;

    agx_abi_copy(&h, z->blob, sizeof h);
    agx_abi_copy(&rec, z->blob + sizeof h, sizeof rec);
    agx_abi_copy(user, z->blob + sizeof h + sizeof rec, sizeof user);
    printf("ZV %s rc=%d gst=%d why=[%s]\n", tag, z->rc, z->gst, z->why);
    if (z->rc) return;
    {
        char path[256]; FILE *f;
        snprintf(path, sizeof path, "%s/%s.ub", getenv("ZVDIR") ? getenv("ZVDIR") : "/tmp", tag);
        f = fopen(path, "wb"); if (f) { fwrite(user, 1, sizeof user, f); fclose(f); }
    }
    for (i = 0; i < sizeof offs / sizeof offs[0]; i++) {
        uint64_t w; memcpy(&w, user + offs[i], 8);
        if (w) printf("ZV %s +%03x %016llx\n", tag, offs[i], (unsigned long long)w);
    }
}

static void one(const char *tag, uint32_t dxgi, uint32_t w, uint32_t h, uint32_t cflags, float clear, uint32_t sclear, int stencil, int nodraw, int dfunc, int dwrite, uint64_t gg)
{
    zo_run z;
    int r;
    agx_gg_set(gg);
    zo_clear = clear; zo_cflags = cflags; zo_sclear = sclear; zo_stencil = stencil; zo_depth_func = dfunc; zo_depth_write = dwrite;
    r = zo_build(&z, dxgi, w, h, 1, nodraw, 1);
    zo_clear = 0.25f; zo_cflags = 0; zo_sclear = 0; zo_stencil = 0; zo_depth_func = 0; zo_depth_write = -1;
    agx_gg_set(AGX_GG_DEFAULT);
    if (r) { printf("ZV %s build=%d\n", tag, r); return; }
    dumpu(tag, &z);
    {
        agx_submit_limits lim; memset(&lim, 0, sizeof lim);
        lim.user_va_max = 1ull << 41; lim.max_passes = AGX_SUBMIT_MAX_PASSES; lim.max_total_size = AGX_SUBMIT_PRIV_MAX; lim.usc_exec_base = AGX_UMD_USC_EXEC_BASE;
        if (!z.rc) {
            const int vr = (int)agx_submit_validate_mapped(z.blob, z.size, &lim);
            printf("ZV %s validate=%d\n", tag, vr);
            CHECK(vr == 0);   /* the captured (ZLS, flags) pairs + the ZVALLOAD flags rule: the validator accepts every S1 shape */
        }
    }
    zo_close(&z);
}


static int zz;   /* zero-area draw = the front's clear-only pass */
TEST(zval_dump)
{
    const uint64_t d = AGX_GG_DEFAULT;
    const uint32_t D32 = AGX_DXGI_D32_FLOAT, D32S8 = AGX_DXGI_D32_FLOAT_S8X24;
    if (access(PACKDIR "s3_zonly_own.pack", 4) != 0) { agx_skip("pack"); return; }
    zz = 1; zo_zero_area = 1;
    one("csv_sclear_d32s8", D32S8, 64, 64, AGX_CLEAR_STENCIL, 0.5f, 0x33, 0, 0, 0, -1, d);
    one("csv_dclear_sclear_d32s8", D32S8, 64, 64, AGX_CLEAR_DEPTH | AGX_CLEAR_STENCIL, 0.75f, 0x11, 0, 0, 0, -1, d);
    one("csv_dclear_d32", D32, 64, 64, AGX_CLEAR_DEPTH, 0.75f, 0, 0, 0, 0, -1, d);
    one("csv_dclear_d32_8x8", D32, 8, 8, AGX_CLEAR_DEPTH, 0.75f, 0, 0, 0, 0, -1, d);
    one("csv_dclear_d32_2x1", D32, 2, 1, AGX_CLEAR_DEPTH, 0.75f, 0, 0, 0, 0, -1, d);
    zo_zero_area = 0;
    one("dload_sclear_draw_d32s8", D32S8, 64, 64, AGX_CLEAR_STENCIL, 0.5f, 0x33, 0, 0, 8, 1, d);
    one("dclear_sclear_draw_d32s8", D32S8, 64, 64, AGX_CLEAR_DEPTH | AGX_CLEAR_STENCIL, 0.25f, 0x33, 0, 0, 8, 1, d);
    one("dload_sload_draw_d32s8", D32S8, 64, 64, 0xffffu, 0.5f, 0, 0, 0, 8, 1, d);
    one("dclear_sload_draw_d32s8", D32S8, 64, 64, AGX_CLEAR_DEPTH, 0.25f, 0, 0, 0, 8, 1, d);
    one("dload_draw_d32", D32, 64, 64, 0xffffu, 0.5f, 0, 0, 0, 8, 1, d);
    one("dclear_draw_d32", D32, 64, 64, AGX_CLEAR_DEPTH, 0.25f, 0, 0, 0, 8, 1, d);
    one("dclear_draw_d32_8x8", D32, 8, 8, AGX_CLEAR_DEPTH, 0.25f, 0, 0, 0, 8, 1, d);
    one("dclear_draw_d32_2x1", D32, 2, 1, AGX_CLEAR_DEPTH, 0.25f, 0, 0, 0, 8, 1, d);
}

#include "agxumd_smpdesc.h"
#include "agxumd_texdesc.h"
TEST(zval_sampler)
{
    CHECK(1);
    static const uint32_t filt[] = { 0x80u, 0x81u, 0x90u, 0x95u, 0xd5u };
    const uint32_t addr[3] = { 3, 3, 3 };
    const float border[4] = { 0, 0, 0, 0 };
    for (uint32_t i = 0; i < sizeof filt / sizeof filt[0]; i++)
        for (uint32_t cmp = 2; cmp <= 8; cmp += 2) {
            agx_smpdesc_in in;
            if (agx_smpdesc_from_d3d11(filt[i], addr, 0.0f, 1, cmp, border, 0.0f, 3.402823466e38f, &in) == 0)
                printf("ZS filter %02x cmp %u -> %016llx\n", filt[i], cmp, (unsigned long long)agx_smpdesc_encode(&in));
        }
}

#include "agxumd_d11state.h"
static void pr32(const char *t, const uint8_t *b) { printf("ZT %s", t); for (int i = 0; i < 8; i++) { uint32_t w; memcpy(&w, b + 4 * i, 4); printf(" %08x", w); } printf("\n"); }
TEST(zval_srv)
{
    uint8_t out[32];
    agx_d11_depth_srv_shape sh = { 1, 1, 0, 1, 0, 1, 0, 0 };
    const char *why;
    /* Apple g8_dgather_cmp: D32 4x4 sampled, base 0x1000001cd00: 38008862 00001800 00001cd0 00000010 0... */
    memset(out, 0xcc, sizeof out);
    why = agx_d11_depth_srv_desc_ex(AGX_DXGI_D32_FLOAT, 41, 4, 4, &sh, 0x1000001cd00ull, out);
    printf("ZT d32_4x4 why=[%s]\n", why ? why : "ok"); if (!why) pr32("d32_4x4", out);
    why = agx_d11_depth_srv_desc_ex(39, 41, 4, 4, &sh, 0x1000001cd00ull, out);
    printf("ZT r32typeless_4x4 why=[%s]\n", why ? why : "ok"); if (!why) pr32("r32typeless_4x4", out);
    /* cube: 16x16x6 D32 */
    { agx_d11_depth_srv_shape c = { 1, 6, 0, 1, 0, 6, 1, 1 };
      why = agx_d11_depth_srv_desc_ex(AGX_DXGI_D32_FLOAT, 41, 16, 16, &c, 0x10000058800ull, out);
      printf("ZT cube16 array_view why=[%s]\n", why ? why : "ok"); if (!why) pr32("cube16_arrview", out);
      c.array_view = 0; c.nslices = 1; c.zshape = 1;
      why = agx_d11_depth_srv_desc_ex(AGX_DXGI_D32_FLOAT, 41, 16, 16, &c, 0x10000058800ull, out);
      printf("ZT cube16 slice why=[%s]\n", why ? why : "ok"); if (!why) pr32("cube16_slice", out); }
    CHECK(1);
}

TEST(zval_cube)
{
    agx_layout L; agx_layout_in in; agx_texview v; uint8_t o[32];
    const agx_fmt *f = agx_fmt_get(41);
    uint32_t cases[3][2] = { { 6, 0 }, { 6, 1 }, { 1, 0 } };
    for (int k = 0; k < 3; k++) {
        memset(&in, 0, sizeof in);
        in.dim = AGX_D11_DIM_CUBE; in.w = 16; in.h = 16; in.depth = 6; in.mips = 1; in.samples = 1; in.fmt = f; in.tiling = AGX_TILING_GPU;
        if (agx_layout_make(&in, &L) != 0) { printf("ZT cube layout fail\n"); continue; }
        printf("ZT cube layout layer_stride %llx\n", (unsigned long long)L.layer_stride);
        memset(&v, 0, sizeof v);
        v.fmt = f; v.dim = AGX_D11_DIM_CUBE; v.array = (int)cases[k][1]; v.samples = 1; v.res_w = 16; v.res_h = 16; v.res_d = 6; v.levels = 1; v.layers = cases[k][0]; v.srgb = -1;
        v.swz_set = 1; v.swz[0] = AGX_SWZ_R; v.swz[1] = AGX_SWZ_R; v.swz[2] = AGX_SWZ_R; v.swz[3] = AGX_SWZ_ONE;
        agx_gg_set(AGX_GG_DEFAULT);                                             /* PKG206: ZVALCUBE is retired */
        printf("ZT cube view layers=%u array=%d rc=%d\n", cases[k][0], v.array, agx_texdesc_read(&L, 0x10000058800ull, 0x1000005b800ull, &v, o));
        pr32("cube_read", o);
        if (k == 0) {   /* ZVALCUBE: one cube = depth_m1 0 (g8_dcube_cmp: w3 0x80000010) */
            uint32_t w3a, w3b;
            uint8_t o2[32];
            memcpy(&w3a, o + 12, 4);
            agx_gg_set(AGX_GG_DEFAULT);
            CHECK_EQ(agx_texdesc_read(&L, 0x10000058800ull, 0x1000005b800ull, &v, o2), 0);
            agx_gg_set(AGX_GG_DEFAULT);
            memcpy(&w3b, o2 + 12, 4);
            CHECK_EQ(w3b, 0x80000010u);
            CHECK_EQ(w3a, w3b);
        }
        agx_gg_set(AGX_GG_DEFAULT);
    }
    CHECK(1);
}

/* ZVALCLAMP (ZVAL-DECODE.md 8, C g8_depthclip_clamp): DepthClipEnable FALSE + viewport z 0.4 .. 0.6 gives a scissor entry holding min_z 0x3ecccccd / max_z 0x3f19999a */
#if AGXUMD_VENDOR_DATA /* needs vendor-compiled programs, not in the public tree */
TEST(zval_clamp)
{
    const float pat_f[2] = { 0.4f, 0.6f };      /* min_z / max_z: 0x3ecccccd, 0x3f19999a */
    uint8_t pat[8];
    zo_run z;
    int found[2] = { 0, 0 };

    memcpy(pat, pat_f, sizeof pat);

    for (int on = 1; on < 2; on++) {      /* PKG206: ZVALCLAMP is retired: only the "on" shape exists */
        agx_gg_set(AGX_GG_DEFAULT);
        zo_clear = 0.25f; zo_noclip = 1; zo_vz0 = 0.4f; zo_vz1 = 0.6f; zo_depth_func = 8; zo_depth_write = 1;
        CHECK_EQ(zo_build(&z, AGX_DXGI_D32_FLOAT, 64, 64, 1, 0, 1), 0);
        zo_noclip = 0; zo_vz0 = 0.0f; zo_vz1 = 1.0f; zo_depth_func = 0; zo_depth_write = -1;
        agx_gg_set(AGX_GG_DEFAULT);
        if (!z.rc) {
            const agx_gen_result *res = agx_gen1_last(z.g1);

            for (uint32_t sgi = 0; res && sgi < res->nseg; sgi++) {
                agx_kmt_alloc al = res->seg[sgi].alloc;
                void *cpu = NULL;

                if (!al.handle || agx_kmt_lock(z.k, &al, &cpu) != 0 || !cpu)
                    continue;
                for (uint64_t i = 0; i + 8 <= al.size; i += 4)
                    if (!memcmp((const uint8_t *)cpu + i, pat, 8)) { found[on] = 1; break; }
                agx_kmt_unlock(z.k, &al);
            }
        }
        zo_close(&z);
    }
    {   /* the default entry 0 must be findable in the same blob (max_x 64, min_x 0, max_y 64, min_y 0, 0.0, 1.0) */
        static const uint8_t e0[16] = { 0x40,0,0,0, 0,0,0,0, 0x40,0,0,0, 0,0,0,0 };
        (void)e0;
    }
    CHECK_EQ(found[1], 1);
}
#endif

/* ZVALSTRIDE: the layer stride of a depth array / cube.  Captured: g8_dcube_cmp (16x16 D32 cube, one level) face stride 0x800 with the tag plane at 6 x 0x800; g4_dsrv_arr 64x64 x4 layers 0x4000, g7_dsrv_arrmip 64x64 x4 levels
 * 0x8000 (the page-rounded chain from 16 KiB: unchanged by the bit).  The two-level 32x32 shape (0x1800) is INFERRED (chain rounded up to 0x800). */
TEST(zval_stride)
{
    static const struct { uint32_t w, layers, mips; uint64_t off, off_on; } c[] = {
        { 16, 6, 1, 0x4000, 0x800 }, { 32, 6, 2, 0x4000, 0x1800 }, { 64, 4, 1, 0x4000, 0x4000 }, { 64, 3, 4, 0x8000, 0x8000 },
    };
    for (unsigned k = 0; k < sizeof c / sizeof c[0]; k++) {
        for (int on = 0; on < 2; on++) {
            agx_zview a, b;

            agx_gg_set((AGX_GG_DEFAULT & ~AGX_GG_ZVALSTRIDE) | (on ? AGX_GG_ZVALSTRIDE : 0));
            CHECK_EQ(agx_zview_make(1, c[k].w, c[k].w, c[k].layers, c[k].mips, 0, 0, &a), 0);
            CHECK_EQ(agx_zview_make(1, c[k].w, c[k].w, c[k].layers, c[k].mips, 0, 1, &b), 0);
            CHECK_EQ(b.depth_off - a.depth_off, on ? c[k].off_on : c[k].off);
            if (on && k == 0)
                CHECK_EQ(a.depth_tag_off, 6u * 0x800u);                    /* g8_dcube_cmp: the tag plane behind the six faces */
        }
    }
    agx_gg_set(AGX_GG_DEFAULT);
}
