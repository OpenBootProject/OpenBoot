// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* CAPIMPL5 (CAPIMPL5.md): fragment RW textures (P3) bound end to end behind AGX_GG_PSUAV: the command list carries the RW textures (AGX_OP_SET_PSIMG) and the moved CBV cell, the scene keeps them,
 * generator v1 writes Apple's late-frame D5 block (g4_psuav_tex C: the table, read states, write states, three samplers) and the window words U4..U9 (write states, samplers, CBV b0), and the
 * KMD's validator takes the pass.  The pass is the no-attachment template's (draw_uav_only's shape; the pack is in the tree), derived as the front derives it for agx3c's fs_pst (ps_img 2). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_front.h"
#include "agxumd_gen1.h"
#include "agxumd_gg.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_pipe.h"
#include "agx_user_block.h"
#include "data/capimpl3_cap.h"

#define TREE_PACK "../../win/gpu/agxumd/m2/packs/s4_g4_psuav_noatt.pack"
#define PSUAV_ON (AGX_GG_DEFAULT)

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
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) {
        free(b);
        b = NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

static uint8_t *noatt_pack(size_t *len)
{
    char path[1024];
    const char *d = getenv("AGXUMD_BATCH_DIR");
    uint8_t *b = NULL;

    if (d && *d) {
        snprintf(path, sizeof path, "%s/packs/s4_g4_psuav_noatt.pack", d);
        b = slurp(path, len);
    }
    return b ? b : slurp(TREE_PACK, len);
}

static uint32_t ld32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t ld64(const uint8_t *p) { return (uint64_t)ld32(p) | (uint64_t)ld32(p + 4) << 32; }
static const agx_scene_pipeline *lookup(void *u, uint32_t id) { return agx_front_pso_find((const agx_front *)u, id); }
static void on_err(void *u, int err) { (void)u; (void)err; }

/* the KMD's limits (agxkmd: the WDDM user window from 0, USC window at AGX_UMD_USC_EXEC_BASE) */
static const agx_submit_limits kmd_lim = { 0, 1ull << 41, AGX_UMD_USC_EXEC_BASE, 8, AGX_SUBMIT_SIZE(8), 0 };

/* the two RW textures of g4_psuav_tex at the capture's VAs (64x64 RG32_UINT and R32_FLOAT, compressed: the tag planes behind the data) */
static const agx_psimg cap_img[2] = { { 0, 17u, 64u, 64u, 0x10000098000ull, 0x100000a0000ull }, { 1, 41u, 64u, 64u, 0x100000a8000ull, 0x100000ac000ull } };
#define CBV0_VA 0x10000300000ull

typedef struct pt_run {
    agx_kmt *k;
    agx_front *front;
    agx_flist fl;
    agx_gen1 *g1;
    agx_kmt_alloc heap, cbuf;
    uint8_t *pack;
    uint8_t blob[AGX_SUBMIT_SIZE(1)];
    size_t size;
    int gst, rc, list_error;
    char why[500];
} pt_run;

/* one 64x64 pass without attachments, one triangle of a pixel program with nimg RW textures (elements 0.. of cap_img; `bind` of them recorded) and CBV b0 in its moved cell (AGX_CBV_PSX(2)) */
static int pt_build(pt_run *z, uint64_t gg, uint32_t nimg, uint32_t bind)
{
    agx_front_config fc;
    agx_front_shader vs, ps;
    agx_front_pso_desc d;
    agx_pso_state pst;
    agx_pipe_in in;
    agx_pipe_out pout;
    agx_viewport vp;
    agx_vertex_buffer vbv;
    void *cpu = NULL;
    float vb[3 * 12];
    size_t pl = 0;
    uint32_t i, err = 0;
    int ret = -1;
    const uint64_t saved = agx_gg_bits();
    static const agx_front_elem el[3] = { { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 0, 16, AGX_DXGI_R32G32B32A32_FLOAT, 0, 1, 0 }, { 0, 32, AGX_DXGI_R32G32_FLOAT, 0, 2, 0 } };

    memset(z, 0, sizeof *z);
    z->pack = noatt_pack(&pl);
    if (!z->pack)
        return 1;
    agx_gg_set(gg);
    memset(&vs, 0, sizeof vs);
    memset(&ps, 0, sizeof ps);
    memset(&fc, 0, sizeof fc);
    z->k = agx_kmt_fake_open();
    z->front = agx_front_create(z->k, &fc);
    if (!z->k || !z->front)
        goto out;
    if (agx_kmt_alloc_buffer(z->k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &z->heap) != 0 || agx_kmt_lock(z->k, &z->heap, &cpu) != 0)
        goto out;
    memset(vb, 0, sizeof vb);
    for (i = 0; i < 3; i++) {
        const float x[3] = { -0.8f, 0.8f, 0.0f }, y[3] = { -0.8f, -0.8f, 0.8f };

        vb[12 * i] = x[i]; vb[12 * i + 1] = y[i]; vb[12 * i + 2] = 0.5f; vb[12 * i + 3] = 1.0f;
    }
    memcpy(cpu, vb, sizeof vb);
    agx_kmt_unlock(z->k, &z->heap);
    {
        const char *vsn = "capimpl5-pstex-vs", *psn = "capimpl5-pstex-ps";
        size_t a = strlen(vsn), b = strlen(psn);

        vs.stage = AGX_STAGE_VERTEX; vs.code = (uint8_t *)malloc(a); memcpy(vs.code, vsn, a); vs.size = a; vs.key = agx_shader_key(vsn, a);
        ps.stage = AGX_STAGE_PIXEL; ps.code = (uint8_t *)malloc(b); memcpy(ps.code, psn, b); ps.size = b; ps.key = agx_shader_key(psn, b);
    }
    z->g1 = agx_gen1_create(z->k, NULL, (int *)&err);
    if (!z->g1)
        goto out;
    agx_gen1_set_pso_lookup(z->g1, lookup, z->front);
    memset(&in, 0, sizeof in);
    in.vs_record_size = in.fs_record_size = 320;
    in.vs_nouts = 4;
    in.props_valid = 1;
    in.vs_stack_bytes = 8;
    in.fs_psuav = 5;                       /* agx3c fs_pst: side effects + the late frame */
    in.fs_depth_out = 1;
    in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
    in.fs_xl = nimg != 0;                  /* the front's rule for ps_img (agxumd_front.c CAPIMPL5) */
    in.fs_ps_img = nimg;
    if (agx_gen1_add_pack_derived(z->g1, vs.key, ps.key, z->pack, pl, NULL, 0, NULL, 0, &in, &pout) != 0) {
        snprintf(z->why, sizeof z->why, "add_pack_derived: %s", agx_gen1_reason(z->g1));
        goto out;
    }
    memset(&d, 0, sizeof d);
    d.id = 1; d.num_rt = 0; d.dsv_format = 0; d.topology_is_triangle = 1; d.topology_type = 3; d.have_layout = 1; d.nelem = 3; d.elem = el;
    d.sample_mask = 0xffffffffu; d.sample_count = 1;
    agx_front_default_state(&pst);
    pst.have_raster = 1; pst.cull_mode = 1;
    d.state = &pst;
    if (agx_front_pso_create(z->front, &d, &vs, &ps) != 0) {
        snprintf(z->why, sizeof z->why, "CreatePipelineState refused");
        goto out;
    }
    agx_flist_init(&z->fl, z->front, on_err, NULL);
    vp.x = 0; vp.y = 0; vp.w = 64.0f; vp.h = 64.0f; vp.zmin = 0.0f; vp.zmax = 1.0f;
    agx_flist_set_viewports(&z->fl, 1, &vp);
    agx_flist_set_topology(&z->fl, AGX_TOPO_TRIANGLELIST);
    vbv.slot = 0; vbv.gpu_va = z->heap.gpu_va; vbv.size_bytes = sizeof vb; vbv.stride_bytes = 48;
    agx_flist_set_vertex_buffers(&z->fl, 0, 1, &vbv);
    agx_flist_set_pipeline(&z->fl, 1);
    for (i = 0; i < bind && i < 2u; i++)
        agx_flist_set_psimg(&z->fl, &cap_img[i]);
    agx_flist_set_cbv(&z->fl, AGX_CBV_PSX(2), CBV0_VA, 256);          /* CBV b0 of a RW-texture program: cell 2 (agxumd_d11state.c CAPIMPL5) */
    agx_flist_draw(&z->fl, 3, 1, 0, 0);
    z->list_error = z->fl.cl.error;
    if (agx_flist_close(&z->fl) != 0) {
        ret = 0;
        goto out;
    }
    agx_gen1_register_buffer(z->g1, &z->heap);
    z->rc = agx_submit_from_cl(&z->fl.cl, agx_gen1_pass, z->g1, AGX_UMD_USC_EXEC_BASE, z->blob, sizeof z->blob, &z->size, &z->gst);
    if (z->rc)
        snprintf(z->why, sizeof z->why, "builder %d generator %d: %s", z->rc, z->gst, agx_gen1_reason(z->g1));
    ret = 0;
out:
    agx_gg_set(saved);
    free(vs.code);
    free(ps.code);
    return ret;
}

static void pt_close(pt_run *z)
{
    agx_flist_free(&z->fl);
    if (z->g1)
        agx_gen1_destroy(z->g1);
    if (z->front)
        agx_front_destroy(z->front);
    if (z->k)
        agx_kmt_close(z->k);
    free(z->pack);
}

/* the bound D5 block is the capture's: states and samplers byte for byte (the capture's texture VAs), the table = {D1 + 0x328, D5 + 0xba0, D5 + 0xbe0, D5 + 0xc20} of our D5; the window record
 * holds U4..U9 = the write states, the samplers, CBV b0 (Apple's buffer(0) pair U8/8, oracle fs_pstcb); the validator takes the pass */
TEST(capimpl5_rw_textures_bind_apples_d5_block_and_window)
{
    pt_run z;
    uint8_t smp[0x28];
    uint64_t d5, win[3];
    const uint8_t *m;
    uint32_t o, bad = 0;
    int r = pt_build(&z, PSUAV_ON, 2, 2);

    if (r == 1) { agx_skip("s4_g4_psuav_noatt.pack not readable"); return; }
    if (r || z.rc)
        printf("      %s\n", z.why);
    CHECK_EQ(r, 0);
    CHECK_EQ(z.list_error, 0);
    CHECK_EQ(z.rc, 0);
    if (r || z.rc) {
        pt_close(&z);
        return;
    }
    memcpy(smp, g4_psuav_tex_d5 + 0xc20, sizeof smp);            /* the first sampler and the Load sampler: where the block is */
    d5 = agx_kmt_fake_find(z.k, smp, sizeof smp);
    CHECK(d5 != 0);
    d5 = d5 ? d5 - 0xc20 : 0;
    m = d5 ? (const uint8_t *)agx_kmt_fake_mem_at(z.k, d5 + AGX_GEN1_PSUAV_TEX_D5, 0x100) : NULL;
    CHECK(m != NULL);
    if (m) {
        CHECK_EQ(ld64(m + 0x08), d5 + 0xba0);
        CHECK_EQ(ld64(m + 0x10), d5 + 0xbe0);
        CHECK_EQ(ld64(m + 0x18), d5 + 0xc20);
        for (o = 0xba0; o < 0xc80; o += 4)
            if (ld32(m + o - AGX_GEN1_PSUAV_TEX_D5) != ld32(g4_psuav_tex_d5 + o)) {
                printf("      D5 +0x%03x ours %08x capture %08x\n", o, ld32(m + o - AGX_GEN1_PSUAV_TEX_D5), ld32(g4_psuav_tex_d5 + o));
                bad++;
            }
        CHECK_EQ(bad, 0u);
    }
    win[0] = d5 + 0xbe0; win[1] = d5 + 0xc20; win[2] = CBV0_VA;
    CHECK(d5 && agx_kmt_fake_find(z.k, win, sizeof win) != 0);
    CHECK_EQ(agx_submit_validate(z.blob, z.size, &kmd_lim), AGX_SUBMIT_OK);
    CHECK_EQ(agx_submit_validate_mapped(z.blob, z.size, &kmd_lim), AGX_SUBMIT_OK);
    pt_close(&z);
}

/* the pass refuses a draw that binds fewer RW textures than its program has (one D5 block, every element) */
TEST(capimpl5_missing_rw_texture_is_refused)
{
    pt_run z;
    int r = pt_build(&z, PSUAV_ON, 2, 1);

    if (r == 1) { agx_skip("s4_g4_psuav_noatt.pack not readable"); return; }
    CHECK_EQ(r, 0);
    CHECK(z.rc != 0);
    CHECK(strstr(z.why, "RW textures") != NULL);
    pt_close(&z);
}

static const agx_scene_pipeline *one_pipe(void *u, uint32_t id)
{
    static agx_scene_pipeline p;

    (void)u;
    return id == 1 ? &p : NULL;
}

/* the command list: SET_PSIMG reaches the scene as draw 0's set; a later draw with another set marks the pass (gen1 refuses it) */
TEST(capimpl5_cl_carries_the_rw_textures_to_the_scene)
{
    agx_cl cl;
    static agx_scene sc;
    char why[300] = "";
    agx_psimg t = cap_img[1];
    agx_target rt;
    agx_pipeline_ref pr;
    uint32_t i, n = 0;

    memset(&rt, 0, sizeof rt);
    memset(&pr, 0, sizeof pr);
    pr.pso_id = 1;
    rt.resource_id = 1;
    rt.gpu_va = 0x10000400000ull; rt.size_bytes = 64u * 64u * 4u; rt.width = rt.height = 64; rt.pitch_bytes = 256; rt.format = AGX_FMT_RGBA8_UNORM; rt.layout = AGX_LAYOUT_LINEAR;
    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_set_pipeline(&cl, &pr);
    agx_cl_set_psimg(&cl, &cap_img[0]);
    agx_cl_set_psimg(&cl, &cap_img[1]);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    t.base_va += 0x1000;
    agx_cl_set_psimg(&cl, &t);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    CHECK_EQ(cl.error, 0);
    for (i = 0; i < cl.count; i++)
        n += cl.ops[i].kind == AGX_OP_SET_PSIMG;
    CHECK_EQ(n, 3u);
    t.k = 9;
    agx_cl_set_psimg(&cl, &t);
    CHECK_EQ(cl.error, 1);
    cl.error = 0;
    CHECK_EQ(agx_cl_close(&cl), 0);
    CHECK_EQ(agx_scene_build(&cl, 0, one_pipe, NULL, &sc, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    CHECK_EQ(sc.ps_img_mask, 3u);
    CHECK_EQ(sc.ps_img[1].base_va, cap_img[1].base_va);
    CHECK_EQ(sc.ps_img[0].tag_va, cap_img[0].tag_va);
    CHECK_EQ(sc.ps_img_varies, 1u);
    agx_cl_free(&cl);
}
