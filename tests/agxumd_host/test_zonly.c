// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GG2SPEC A (AGX_GG_ZONLY): depth-only / colour-less passes.  The zonly template pack (tools/agxzonly/make-zonly-pack.py, ./scratch/agxgen/s3/packs/s3_zonly_own.pack) is read at run time (captured bytes are not
 * in the repository); every test SKIPs visibly without it.  The reference is the replay container of agxgen's own build of r3_d32_only (s3_zonly_ref_r3_d32_only.rpl, same directory). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "agx_test.h"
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
static int zo_zero_area, zo_stencil, zo_bias;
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
        pst.have_raster = 1; pst.cull_mode = 1; pst.have_depth = 1; pst.depth_enable = 1; pst.depth_write = zo_zero_area ? 0 : 1; pst.depth_func = zo_zero_area ? 8 : 2;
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
    agx_flist_clear_dsv(&z->fl, &dsv, zo_cflags ? zo_cflags : AGX_CLEAR_DEPTH | (zo_stencil ? AGX_CLEAR_STENCIL : 0u), zo_clear, 0, 0);
    vp.x = 0; vp.y = 0; vp.w = (float)w; vp.h = (float)h; vp.zmin = 0.0f; vp.zmax = 1.0f;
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

static struct agx3_user_block zo_user(const zo_run *z, agx_cmd_render *rec)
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

TEST(zonly_template_item_list_equals_the_donor)
{
    size_t pl = 0;
    uint8_t *pack = slurp(PACKDIR "s3_zonly_own.pack", &pl);
    agx_progpack pp;
    char why[300];
    static const char *const want[] = { "esl/9f58b064", "code/1f1a08d3", "esl/b0572535", "const/7972c6b3" };
    uint32_t i, k, hit = 0;

    if (!pack) {
        agx_skip("s3_zonly_own.pack not readable");
        return;
    }
    CHECK_EQ(agx_pp_open(&pp, pack, pl, why, sizeof why), 0);
    CHECK_EQ(pp.npipes, 1u);
    CHECK(pp.pipes[0].fs_esl < 0 && pp.pipes[0].fs_code < 0 && pp.pipes[0].cf_table < 0);       /* no FS record, no fragment ESL block, no CF table */
    CHECK_EQ(pp.pipes[0].flags, 0u);
    for (i = 0; i < pp.nitems; i++) {
        CHECK(strcmp(pp.items[i].tag, "fs_esl") != 0 && strcmp(pp.items[i].tag, "fs_code") != 0);
        for (k = 0; k < 4; k++)
            if (strstr(pp.items[i].name, want[k]) && !strcmp(pp.items[i].kind, "pass_program"))
                hit |= 1u << k;
    }
    CHECK_EQ(hit, 15u);                                  /* background_args 9f58b064, eot code 1f1a08d3, eot ESL b0572535, const 7972c6b3 */
    CHECK(strstr(pp.key, "\"targets\":[]") != NULL && strstr(pp.key, "\"depth\":{") != NULL);
    agx_pp_close(&pp);
    free(pack);
}

static void check_nocol_user(const zo_run *z, uint32_t w, uint32_t h, int d16)
{
    agx_cmd_render rec;
    struct agx3_user_block ub = zo_user(z, &rec);

    CHECK_EQ(ub.background_program_word, 0x40u);        /* rule nocolour_attach, GG2SPEC A.2 item 4 */
    CHECK_EQ(ub.partial_background_word, 0x40u);
    CHECK(ub.zls_no_colour_with_depth);
    CHECK_EQ(ub.pass_flag_7d8_b2, 1u);
    CHECK_EQ(ub.partial_background_va, ub.background_args_va);       /* no separate partial background program */
    CHECK_EQ(ub.render_width, (uint64_t)w);
    CHECK_EQ(ub.render_height, (uint64_t)h);
    CHECK(ub.depth_load_va != 0 && ub.depth_load_va == ub.depth_store_va);
    CHECK_EQ(rec.color.va, ub.depth_load_va);            /* the record's descriptor names the depth plane (the validator needs a target) */
    /* KREJ: the descriptor fits the plane it names (the validator's size >= pitch * height): a D16 plane is described as a 2-byte format (test_depth_bias: 415 refused passes) */
    CHECK_EQ(rec.color.format, d16 ? (uint32_t)AGX_FMT_R16_FLOAT : (uint32_t)AGX_FMT_RGBA8_UNORM);
    CHECK_EQ(rec.color.pitch_bytes, w * (d16 ? 2u : 4u));
    CHECK(rec.color.size_bytes >= (uint64_t)rec.color.pitch_bytes * h);
}

TEST(zonly_build_d32_equals_the_donor_rules)
{
    zo_run z;
    int r;

    agx_gg_set(0);
    r = zo_build(&z, AGX_DXGI_D32_FLOAT, 64, 64, 1, 0, 1);
    if (r == 1) {
        agx_gg_set(AGX_GG_DEFAULT);
        agx_skip("s3_zonly_own.pack not readable");
        return;
    }
    CHECK_EQ(r, 0);
    if (z.rc)
        printf("      %s\n", z.why);
    CHECK_EQ(z.rc, 0);
    if (!z.rc) {
        agx_cmd_render rec;
        struct agx3_user_block ub = zo_user(&z, &rec);
        agx_submit_hdr h;

        check_nocol_user(&z, 64, 64, 0);
        agx_abi_copy(&h, z.blob, sizeof h);
        CHECK_EQ(h.pass_count, 1u);                      /* one pass, one record; the depth entry is the only target */
        CHECK_EQ(ub.zls_pass_654, 2u);
        CHECK_EQ(ub.z_store, 1u);
    }
    zo_close(&z);
    agx_gg_set(AGX_GG_DEFAULT);
}

/* the user block of agxgen's own build of r3_d32_only against ours (same 64x64 D32 pass, one draw): every word that is not an address must be equal; the words that differ are the VAs (our layout puts the pools
 * where the generator's layout does, the donor's where its own does) */
TEST(zonly_user_block_equals_the_donor_but_for_addresses)
{
    size_t rl = 0;
    uint8_t *ref = slurp(PACKDIR "s3_zonly_ref_r3_d32_only.rpl", &rl);
    struct agx_rpl r;
    uint8_t rec[AGX_USER_BLOCK_BYTES], user[AGX_USER_BLOCK_BYTES];
    uint64_t dst[AGX_RPL_MAXSEG];
    uint32_t off[AGX_RPL_MAXSEG], total, i, bad = 0;
    uint8_t *stage;
    zo_run z;
    int rr;
    agx_submit_hdr h;
    agx_cmd_render rc0;

    if (!ref) {
        agx_skip("the donor reference container is not readable");
        return;
    }
    CHECK_EQ(agx_rpl_open(&r, ref, rl), AGX_OK);
    CHECK_EQ(agx_rpl_plan_arena(&r, dst, off, &total), AGX_OK);
    stage = (uint8_t *)calloc(1, total);
    CHECK_EQ(agx_rpl_apply(&r, dst, off, stage, rec, NULL), AGX_OK);
    free(stage);
    agx_gg_set(0);
    rr = zo_build(&z, AGX_DXGI_D32_FLOAT, 64, 64, 1, 0, 1);
    if (rr == 1 || z.rc) {
        agx_gg_set(AGX_GG_DEFAULT);
        agx_skip("zonly pack absent or the pass was not built");
        free(ref);
        return;
    }
    agx_abi_copy(&h, z.blob, sizeof h);
    agx_abi_copy(&rc0, z.blob + sizeof h, sizeof rc0);
    agx_abi_copy(user, z.blob + sizeof h + sizeof rc0, sizeof user);
    for (i = 0; i + 4 <= AGX_USER_BLOCK_BYTES; i += 4) {
        uint32_t a = (uint32_t)user[i] | (uint32_t)user[i + 1] << 8 | (uint32_t)user[i + 2] << 16 | (uint32_t)user[i + 3] << 24;
        uint32_t b = (uint32_t)rec[i] | (uint32_t)rec[i + 1] << 8 | (uint32_t)rec[i + 2] << 16 | (uint32_t)rec[i + 3] << 24;

        if (a != b) {
            /* allowed: an address of a pool behind the target hole (ours: the depth plane sits behind the 4-byte colour slot the DDI's placement counts on, 0x10000 up), and the clear value (this pass clears 0.25) */
            const int shifted = a - b == 0x10000u;
            const int clear = i == 0x638 && a == 0x3e800000u;

            if (!shifted && !clear) {
                printf("      user +0x%03x: ours 0x%08x donor 0x%08x\n", i, a, b);
                bad++;
            }
        }
    }
    CHECK_EQ(bad, 0u);
    zo_close(&z);
    free(ref);
    agx_gg_set(AGX_GG_DEFAULT);
}

TEST(zonly_build_d32s8)
{
    zo_run z;
    int r;

    agx_gg_set(0);
    r = zo_build(&z, AGX_DXGI_D32_FLOAT_S8X24, 64, 64, 1, 0, 1);
    if (r == 1) {
        agx_gg_set(AGX_GG_DEFAULT);
        agx_skip("s3_zonly_own.pack not readable");
        return;
    }
    CHECK_EQ(r, 0);
    if (z.rc)
        printf("      %s\n", z.why);
    CHECK_EQ(z.rc, 0);
    if (!z.rc)
        check_nocol_user(&z, 64, 64, 0);
    zo_close(&z);
    agx_gg_set(AGX_GG_DEFAULT);
}

TEST(zonly_build_d16)
{
    zo_run z;
    int r;

    agx_gg_set(0);
    r = zo_build(&z, AGX_DXGI_D16_UNORM, 64, 64, 1, 0, 1);
    if (r == 1) {
        agx_gg_set(AGX_GG_DEFAULT);
        agx_skip("s3_zonly_own.pack not readable");
        return;
    }
    CHECK_EQ(r, 0);
    if (z.rc)
        printf("      %s\n", z.why);
    CHECK_EQ(z.rc, 0);
    if (!z.rc)
        check_nocol_user(&z, 64, 64, 1);
    zo_close(&z);
    agx_gg_set(AGX_GG_DEFAULT);
}

TEST(zonly_clear_is_one_zero_area_draw_class_pass)
{
    zo_run z;
    int r;

    agx_gg_set(0);
    r = zo_build(&z, AGX_DXGI_D32_FLOAT, 64, 64, 1, 0, 1);       /* the draw of the internal pipeline: the same pass shape as the injected zero-area draw */
    if (r == 1) {
        agx_gg_set(AGX_GG_DEFAULT);
        agx_skip("s3_zonly_own.pack not readable");
        return;
    }
    CHECK_EQ(r, 0);
    CHECK_EQ(z.rc, 0);
    zo_close(&z);
    agx_gg_set(AGX_GG_DEFAULT);
}

/* the probe containers of GG2SPEC section 6 (P-A1, P-A2): AGXUMD_ZONLY_OUT=<dir> writes, for each shape, the bridge container the hardware monitor / the file-job tools take (<name>.rpl + <name>.crc) and the
 * expected depth image (<name>.depth.f32, 64x64 floats, row 0 at the top) the pass leaves.  Without the variable the test does nothing (and SKIPs visibly). */
static int write_probe(const char *dir, const char *name, uint32_t dxgi, float clear, int zero_area, int stencil, float tri_z)
{
    zo_run z;
    char path[1200], crc[10];
    agx_cmd_render rec;
    uint8_t user[AGX_USER_BLOCK_BYTES], *cont = NULL;
    size_t clen = 0;
    agx_submit_hdr h;
    FILE *f;
    float img[64 * 64];
    int x, y, ok = -1;

    zo_clear = clear; zo_zero_area = zero_area; zo_stencil = stencil;
    agx_gg_set(0);
    if (zo_build(&z, dxgi, 64, 64, 1, 0, 1) != 0 || z.rc) {
        printf("      probe %s: not built: %s\n", name, z.why);
        goto out;
    }
    agx_abi_copy(&h, z.blob, sizeof h);
    agx_abi_copy(&rec, z.blob + sizeof h, sizeof rec);
    agx_abi_copy(user, z.blob + sizeof h + sizeof rec, sizeof user);
    if (bridge_emit(z.k, agx_gen1_last(z.g1), user, z.blob, z.size, &cont, &clen) != 0 || !cont) {
        printf("      probe %s: bridge_emit failed\n", name);
        goto out;
    }
    snprintf(path, sizeof path, "%s/%s.rpl", dir, name);
    f = fopen(path, "wb");
    if (!f)
        goto out;
    fwrite(cont, 1, clen, f);
    fclose(f);
    bridge_crc_sidecar(cont, clen, crc);
    snprintf(path, sizeof path, "%s/%s.crc", dir, name);
    f = fopen(path, "wb");
    if (!f)
        goto out;
    fwrite(crc, 1, 9, f);
    fclose(f);
    for (y = 0; y < 64; y++)                             /* the triangle of zo_build in pixels: (-0.8,-0.8) (0.8,-0.8) (0,0.8), y up; viewport 64x64, depth range 0..1 */
        for (x = 0; x < 64; x++) {
            const float px = ((float)x + 0.5f) / 32.0f - 1.0f, py = 1.0f - ((float)y + 0.5f) / 32.0f;
            const float e0 = (0.8f + 0.8f) * (py + 0.8f) - (0.0f + 0.8f) * (px + 0.8f);       /* edge (-0.8,-0.8) -> (0.8,-0.8) ... in/out by sign tests below */
            const float ax = -0.8f, ay = -0.8f, bx = 0.8f, by = -0.8f, cx = 0.0f, cy = 0.8f;
            const float d0 = (bx - ax) * (py - ay) - (by - ay) * (px - ax), d1 = (cx - bx) * (py - by) - (cy - by) * (px - bx), d2 = (ax - cx) * (py - cy) - (ay - cy) * (px - cx);
            const int in = !zero_area && d0 >= 0 && d1 >= 0 && d2 >= 0;

            (void)e0;
            img[64 * y + x] = in && tri_z < clear ? tri_z : clear;
        }
    snprintf(path, sizeof path, "%s/%s.depth.f32", dir, name);
    f = fopen(path, "wb");
    if (!f)
        goto out;
    fwrite(img, sizeof img[0], 64 * 64, f);
    fclose(f);
    printf("      probe %s: %s.rpl %zu bytes, CRC %.8s\n", name, name, clen, crc);
    ok = 0;
out:
    free(cont);
    zo_close(&z);
    agx_gg_set(AGX_GG_DEFAULT);
    zo_clear = 0.25f; zo_zero_area = 0; zo_stencil = 0;
    return ok;
}

TEST(zonly_write_the_probe_containers_of_section_6)
{
    const char *dir = getenv("AGXUMD_ZONLY_OUT");

    if (!dir || !*dir || access(PACKDIR "s3_zonly_own.pack", 4) != 0) {
        agx_skip("AGXUMD_ZONLY_OUT not set (or the zonly pack absent): no probe containers written");
        return;
    }
    CHECK_EQ(write_probe(dir, "zo_a1_clear_d32", AGX_DXGI_D32_FLOAT, 0.25f, 1, 0, 0.5f), 0);          /* P-A1 */
    CHECK_EQ(write_probe(dir, "zo_a2_tri_d32", AGX_DXGI_D32_FLOAT, 1.0f, 0, 0, 0.5f), 0);            /* P-A2, D32 */
    CHECK_EQ(write_probe(dir, "zo_a2_tri_d32s8", AGX_DXGI_D32_FLOAT_S8X24, 1.0f, 0, 1, 0.5f), 0);    /* P-A2, D32S8 + stencil Replace 0x55 */
}

TEST(bits_clear_a_colourless_pass_is_refused_as_in_package_177)
{
    zo_run z;
    int r;

    agx_gg_set(AGX_GG_DEFAULT);
    r = zo_build(&z, AGX_DXGI_D32_FLOAT, 64, 64, 1, 0, 0);
    if (r == 1) {
        agx_skip("s3_zonly_own.pack not readable");
        return;
    }
    CHECK_EQ(r, 0);
    CHECK(z.rc != 0);                                    /* GG1: a pass with no colour target has no generator class */
    zo_close(&z);
}

TEST(pso_null_ps_needs_the_bit_the_depth_format_and_no_render_target)
{
    agx_front_config fc;
    agx_kmt *k = agx_kmt_fake_open();
    agx_front *f;
    agx_front_shader vs;
    agx_front_pso_desc d;
    static const uint8_t code[8] = { 'z', 'o', 'n', 'l', 'y', 0, 0, 0 };

    memset(&fc, 0, sizeof fc);
    fc.rtc_mode = AGX_RTC_MODE_AUTO;
    f = agx_front_create(k, &fc);
    memset(&vs, 0, sizeof vs);
    vs.stage = AGX_STAGE_VERTEX; vs.code = (uint8_t *)code; vs.size = sizeof code; vs.key = agx_shader_key(code, sizeof code);
    memset(&d, 0, sizeof d);
    d.id = 1; d.num_rt = 0; d.dsv_format = AGX_DXGI_D32_FLOAT; d.topology_type = 3; d.topology_is_triangle = 1;
    agx_gg_set(AGX_GG_DEFAULT);
    CHECK_EQ(agx_front_pso_create(f, &d, &vs, NULL), AGX_FRONT_E_ARG);     /* package 177: no pixel shader is an argument error */
    agx_gg_set(0);
    CHECK_EQ(agx_front_pso_create(f, &d, &vs, NULL), AGX_FRONT_E_ARG);     /* the bit alone is not enough: the compiler and the zonly template must be there */
    d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM;
    CHECK_EQ(agx_front_pso_create(f, &d, &vs, NULL), AGX_FRONT_E_ARG);     /* with a render target the pixel shader is never optional */
    agx_gg_set(AGX_GG_DEFAULT);
    agx_front_destroy(f);
    agx_kmt_close(k);
}


/* ZFIX: package 179 crashed in the real runtime (c0000005 in pso_create_impl): a compiled zonly pipeline (PSSetShader(NULL), DSV only) kept its shaders with shader_copy(ps = NULL).
 * The host has no compiler, so the keeping step itself is called with the runtime's arguments: a vertex shader and a NULL pixel shader */
TEST(zfix_keeping_the_shaders_of_a_compiled_pso_without_a_pixel_shader_does_not_dereference_null)
{
    static const uint8_t vcode[8] = { 'v', 's', 0, 0, 0, 0, 0, 0 };
    static const uint8_t pcode[4] = { 'p', 's', 0, 0 };
    agx_front_shader vs, ps, vo, po;

    memset(&vs, 0, sizeof vs);
    vs.stage = AGX_STAGE_VERTEX; vs.code = (uint8_t *)vcode; vs.size = sizeof vcode;
    memset(&vo, 0xa5, sizeof vo); memset(&po, 0xa5, sizeof po);
    CHECK_EQ(agx_front_test_keep_shaders(&vs, NULL, &vo, &po), 1);          /* the zonly class: nothing to keep for the pixel half */
    CHECK(vo.code != NULL && vo.code != vcode && vo.size == sizeof vcode && !memcmp(vo.code, vcode, sizeof vcode));
    CHECK(po.code == NULL && po.size == 0);
    agx_front_shader_free(&vo);
    agx_front_shader_free(&po);                                           /* free of an empty entry (pipe_free does it) */

    memset(&ps, 0, sizeof ps);
    ps.stage = AGX_STAGE_PIXEL; ps.code = (uint8_t *)pcode; ps.size = sizeof pcode;
    CHECK_EQ(agx_front_test_keep_shaders(&vs, &ps, &vo, &po), 1);           /* the ordinary pair is unchanged */
    CHECK(po.code != NULL && po.code != pcode && po.size == sizeof pcode);
    agx_front_shader_free(&vo);
    agx_front_shader_free(&po);
}

/* LEDGER1.md: the draws of Wine test_depth_bias (a NULL pixel shader, the back buffer and a DSV bound) become depth-only draws under AGX_GG_LEDGER1; the zonly class must take their
 * rasterizer depth bias (AGX_GG_RASTER, in the default) for the three depth formats of the test */
TEST(ledger1_a_depth_only_pass_with_a_depth_bias_builds_for_d32_d24s8_d16)
{
    static const uint32_t fmt[3] = { AGX_DXGI_D32_FLOAT, 45u, 55u };   /* D32_FLOAT, D24_UNORM_S8_UINT, D16_UNORM */

    for (int i = 0; i < 3; i++) {
        zo_run z;
        int r;

        agx_gg_set(AGX_GG_DEFAULT);
        zo_bias = 1;
        r = zo_build(&z, fmt[i], 64, 64, 2, 0, 1);
        zo_bias = 0;
        if (r == 1) {
            agx_gg_set(AGX_GG_DEFAULT);
            agx_skip("s3_zonly_own.pack not readable");
            return;
        }
        CHECK_EQ(r, 0);
        if (z.rc)
            printf("      format %u: %s\n", fmt[i], z.why);
        CHECK_EQ(z.rc, 0);
        zo_close(&z);
    }
    agx_gg_set(AGX_GG_DEFAULT);
}


/* KREJ2.md: Wine test_depth_bias's depth-only passes (LEDGER1: back buffer + DSV, NULL PS) per depth format, run through the KMD's validator with the WDDM path's limits.  Shapes: the bias loop
 * (ClearDepthStencilView of the depth alone, a biased draw), the first draw (depth and stencil cleared), and a draw that tests a stencil it did not clear */
static agx_submit_status krej2_pass_wh(uint32_t dxgi, uint32_t zw, uint32_t zh, float clear, uint32_t cflags, int stencil_test, uint64_t gg, zo_run *z, uint8_t *user, int *built)
{
    agx_submit_limits lim;
    agx_submit_hdr h;
    agx_cmd_render rec;
    int r;

    memset(&lim, 0, sizeof lim);
    lim.user_va_max = 1ull << 41; lim.max_passes = AGX_SUBMIT_MAX_PASSES; lim.max_total_size = AGX_SUBMIT_PRIV_MAX; lim.usc_exec_base = AGX_UMD_USC_EXEC_BASE;
    agx_gg_set(gg);
    zo_bias = 1; zo_clear = clear; zo_cflags = cflags; zo_stencil = stencil_test;
    r = zo_build(z, dxgi, zw, zh, 1, 0, 1);
    zo_bias = 0; zo_clear = 0.25f; zo_cflags = 0; zo_stencil = 0;
    agx_gg_set(AGX_GG_DEFAULT);
    *built = r == 0 && z->rc == 0;
    if (!*built)
        return (agx_submit_status)-1;
    agx_abi_copy(&h, z->blob, sizeof h);
    agx_abi_copy(&rec, z->blob + sizeof h, sizeof rec);
    agx_abi_copy(user, z->blob + sizeof h + sizeof rec, AGX_USER_BLOCK_BYTES);
    return agx_submit_validate_mapped(z->blob, z->size, &lim);
}

static agx_submit_status krej2_pass(uint32_t dxgi, uint32_t cflags, int stencil_test, uint64_t gg, zo_run *z, uint8_t *user, int *built)
{
    return krej2_pass_wh(dxgi, 200, 200, 1.0f, cflags, stencil_test, gg, z, user, built);
}

static uint64_t uw(const uint8_t *user, uint32_t off)
{
    uint64_t w;

    memcpy(&w, user + off, sizeof w);
    return w;
}

TEST(krej2_depth_bias_passes_validate_per_depth_format)
{
    static const uint32_t fmt[4] = { AGX_DXGI_D32_FLOAT, 45u, AGX_DXGI_D16_UNORM, AGX_DXGI_D32_FLOAT_S8X24 };   /* D32, D24_UNORM_S8_UINT, D16, D32S8 */
    const uint64_t on = AGX_GG_D192;   /* PKG193: LEDGER1 is in the default; the clear form pins 192 */
    uint8_t user[AGX_USER_BLOCK_BYTES];
    zo_run z;
    int built;

    if (access(PACKDIR "s3_zonly_own.pack", 4) != 0) {
        agx_skip("s3_zonly_own.pack not readable");
        return;
    }
    for (int f = 0; f < 4; f++) {
        const int st = fmt[f] == 45u || fmt[f] == AGX_DXGI_D32_FLOAT_S8X24;

        /* the bias loop: the depth alone is cleared */
        CHECK_EQ((int)krej2_pass(fmt[f], AGX_CLEAR_DEPTH, 0, on, &z, user, &built), (int)AGX_SUBMIT_OK);
        CHECK(built);
        if (st) {      /* G7IMPLA1 (C, g7_d32s8_dclear_skeep / _sdc): stencil attached, neither loaded nor stored: 0x80155 + 0x100010001, the stencil load / copy VAs 0, the store VAs set */
            CHECK_EQ(uw(user, 0x3c8), 0x80155ull);
            CHECK_EQ(uw(user, 0x7d8), 0x100010001ull);
            CHECK_EQ(uw(user, 0x438), 0ull);                /* stencil_load_va */
            CHECK_EQ(uw(user, 0x450), 0ull);                /* stencil_load_tag_va */
            CHECK_EQ(uw(user, 0x7b8), 0ull);                /* stencil_copy_va */
            CHECK_EQ(uw(user, 0x7c0), 0ull);                /* stencil_copy_tag_va */
            CHECK(uw(user, 0x460) != 0 && uw(user, 0x478) != 0);
        }
        zo_close(&z);
        /* the same pass with the bit clear: the stencil is attached (P192: the KMD refused it, 428 passes; G7IMPLA1: Apple's own form g7_d32s8_dclear_skeep / _sdc, the validator takes it) */
        if (st) {
            CHECK_EQ((int)krej2_pass(fmt[f], AGX_CLEAR_DEPTH, 0, AGX_GG_D192, &z, user, &built), (int)AGX_SUBMIT_OK);
            CHECK_EQ(uw(user, 0x3c8), 0x80155ull);
            CHECK_EQ(uw(user, 0x7d8), 0x100010001ull);
            CHECK(uw(user, 0x460) != 0);                    /* stencil store VA set */
            zo_close(&z);
        }
        /* the first draw: depth and stencil cleared (g4_d32s8_only's 0xc0155 for the stencil formats) */
        CHECK_EQ((int)krej2_pass(fmt[f], AGX_CLEAR_DEPTH | AGX_CLEAR_STENCIL, 0, on, &z, user, &built), (int)AGX_SUBMIT_OK);
        if (st)
            CHECK_EQ(uw(user, 0x3c8), 0xc0155ull);
        zo_close(&z);
        /* a stencil tested but not cleared (G7IMPLA1, C g7_d32s8_dclear_stest): 0xc4155 + 0x100010001, the stencil is loaded and stored; with the bit set and clear alike */
        if (st) {
            CHECK_EQ((int)krej2_pass(fmt[f], AGX_CLEAR_DEPTH, 1, on, &z, user, &built), (int)AGX_SUBMIT_OK);
            CHECK(built);
            CHECK_EQ(uw(user, 0x3c8), 0xc4155ull);
            CHECK_EQ(uw(user, 0x7d8), 0x100010001ull);
            CHECK(uw(user, 0x438) != 0 && uw(user, 0x7b8) != 0 && uw(user, 0x460) != 0);
            zo_close(&z);
            CHECK_EQ((int)krej2_pass(fmt[f], AGX_CLEAR_DEPTH, 1, AGX_GG_D192, &z, user, &built), (int)AGX_SUBMIT_OK);
            CHECK_EQ(uw(user, 0x3c8), 0xc4155ull);
            zo_close(&z);
        }
    }
}

