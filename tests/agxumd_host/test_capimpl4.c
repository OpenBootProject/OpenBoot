// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* CAPIMPL4 (CAPIMPL4.md): the pass without attachments (P2, g4_psuav_noatt) end to end behind AGX_GG_PSUAV: the command list opens it, generator v1 builds it with a target descriptor, the
 * validator (the code agxkmd compiles: agx_submit_validate_mapped) takes its words.  The pack is in the tree (win/gpu/agxumd/m2/packs/s4_g4_psuav_noatt.pack); AGXUMD_BATCH_DIR/packs wins when set. */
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
#include "agx_user_seen.h"
#include "data/capimpl3_cap.h"

#define TREE_PACK "../../win/gpu/agxumd/m2/packs/s4_g4_psuav_noatt.pack"
#define NOATT_ON (AGX_GG_DEFAULT)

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
static const uint16_t addr_off[AGX_USER_ADDR_WORD_COUNT] = { AGX_USER_ADDR_WORD_TABLE };
static const uint16_t seen_off[AGX_USER_SEEN_WORD_COUNT] = { AGX_USER_SEEN_OFF_TABLE };
static const uint8_t seen_cnt[AGX_USER_SEEN_WORD_COUNT] = { AGX_USER_SEEN_CNT_TABLE };
static const uint64_t seen_val[AGX_USER_SEEN_VALUE_COUNT] = { AGX_USER_SEEN_VAL_TABLE };

/* the user words whose value no captured scene of agx_user_seen.h has (the generated list, before the validator's relaxations): printed, counted */
static uint32_t unseen_words(const uint8_t *u)
{
    uint32_t i, j, k = 0, n = 0;

    for (i = 0; i < AGX_USER_SEEN_WORD_COUNT; i++) {
        const uint64_t w = ld64(u + seen_off[i]);
        int found = 0;

        for (j = 0; j < seen_cnt[i]; j++)
            found |= seen_val[k + j] == w;
        if (!found) {
            printf("      unseen user +0x%03x = 0x%016llx\n", seen_off[i], (unsigned long long)w);
            n++;
        }
        k += seen_cnt[i];
    }
    return n;
}

static const agx_submit_limits kmd_lim = { 0, 1ull << 41, AGX_UMD_USC_EXEC_BASE, 8, AGX_SUBMIT_SIZE(8), 0 };

typedef struct na_run {
    agx_kmt *k;
    agx_front *front;
    agx_flist fl;
    agx_gen1 *g1;
    agx_kmt_alloc heap;
    uint8_t *pack;
    uint8_t blob[AGX_SUBMIT_SIZE(1)];
    size_t size;
    int gst, rc, list_error;
    char why[500];
} na_run;

/* one pass: no render target, no depth view, viewport vw x vh, one triangle of the noatt template's pipeline (stand-in shaders, the pack derived as the front derives it for a compiled pixel program
 * with UAV stores and no colour output: agx3c ps_uav 5 = side effects + the late frame) */
static int na_build(na_run *z, uint64_t gg, float vw, float vh)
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
        const char *vsn = "capimpl4-noatt-vs", *psn = "capimpl4-noatt-ps";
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
    in.fs_psuav = 5;
    in.fs_depth_out = 1;
    in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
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
    vp.x = 0; vp.y = 0; vp.w = vw; vp.h = vh; vp.zmin = 0.0f; vp.zmax = 1.0f;
    agx_flist_set_viewports(&z->fl, 1, &vp);
    agx_flist_set_topology(&z->fl, AGX_TOPO_TRIANGLELIST);
    vbv.slot = 0; vbv.gpu_va = z->heap.gpu_va; vbv.size_bytes = sizeof vb; vbv.stride_bytes = 48;
    agx_flist_set_vertex_buffers(&z->fl, 0, 1, &vbv);
    agx_flist_set_pipeline(&z->fl, 1);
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

static void na_close(na_run *z)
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

/* the recorder: a draw with neither target nor depth view is an error of the list unless the list allows the pass without attachments (agx_flist_init sets it from PSUAV) */
TEST(capimpl4_cl_opens_a_pass_without_attachments_only_with_noatt_ok)
{
    agx_cl cl;
    agx_ir_pass p;
    agx_viewport vp = { 0, 0, 64, 64, 0, 1 };

    agx_cl_init(&cl);
    agx_cl_set_viewport(&cl, &vp);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    CHECK(cl.error != 0);
    agx_cl_free(&cl);

    agx_cl_init(&cl);
    cl.noatt_ok = 1;
    cl.dsv.gpu_va = 0x1234560000ull;                 /* a stale depth view of an earlier binding must not become the pass's target */
    agx_cl_set_viewport(&cl, &vp);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    CHECK_EQ(cl.error, 0);
    CHECK_EQ(agx_cl_close(&cl), 0);
    CHECK_EQ(agx_cl_pass_count(&cl), 1u);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
    CHECK_EQ(p.ex.num_rt, 0u);
    CHECK_EQ(p.ex.has_dsv, 0);
    CHECK_EQ(p.draw_count, 2u);
    CHECK_EQ(p.target.gpu_va, 0ull);
    agx_cl_reset(&cl);
    CHECK_EQ(cl.noatt_ok, 1);                        /* ResetCommandList keeps it */
    agx_cl_free(&cl);
}

/* P2 end to end: the UAV-only draw builds, its record names the generator's zero buffer as an R8 linear plane of the viewport extent, the user words are the capture's (but the pass id and the
 * address words), and the KMD's validator takes it */
TEST(capimpl4_uav_only_draw_builds_validates_and_submits)
{
    na_run z;
    agx_submit_hdr h;
    agx_cmd_render rec;
    const uint8_t *u;
    uint32_t i, n = 0;
    int r = na_build(&z, NOATT_ON, 64.0f, 64.0f);

    if (r == 1) { agx_skip("s4_g4_psuav_noatt.pack not readable"); return; }
    if (r || z.rc)
        printf("      %s\n", z.why);
    CHECK_EQ(r, 0);
    CHECK_EQ(z.list_error, 0);
    CHECK_EQ(z.rc, 0);
    if (r || z.rc) {
        na_close(&z);
        return;
    }
    agx_abi_copy(&h, z.blob, sizeof h);
    agx_abi_copy(&rec, z.blob + sizeof h, sizeof rec);
    u = z.blob + sizeof h + sizeof rec;
    CHECK_EQ(h.pass_count, 1u);
    CHECK_EQ(rec.color.format, (uint32_t)AGX_FMT_R8_UNORM);
    CHECK_EQ(rec.color.layout, (uint32_t)AGX_LAYOUT_LINEAR);
    CHECK_EQ(rec.color.width, 64u);
    CHECK_EQ(rec.color.height, 64u);
    CHECK_EQ(rec.color.pitch_bytes, 64u);
    CHECK(rec.color.va != 0 && rec.color.size_bytes >= 64u * 64u);
    CHECK_EQ(ld64(u + AGX_USER_OFF_RENDER_WIDTH), 64ull | 64ull << 32);
    for (i = 0; i < 628; i++) {
        uint32_t o = 4 * i, j, addr = 0;

        for (j = 0; j < AGX_USER_ADDR_WORD_COUNT; j++)
            addr |= o >= addr_off[j] && o < addr_off[j] + 8u;
        if (o == 0x810 || o == 0x550 || o == 0x558 || o == 0x560 || addr)   /* the pass id; the pool request of the program (agxumd_props.c: the derived program's staging, CAPIMPL3 2) */
            continue;
        if (ld32(u + o) != g4_psuav_noatt_ub[i]) {
            printf("      user +0x%03x ours %08x capture %08x\n", o, ld32(u + o), g4_psuav_noatt_ub[i]);
            n++;
        }
    }
    CHECK_EQ(n, 0u);
    CHECK_EQ(ld32(u + 0x3c8), 0u);
    CHECK_EQ(ld32(u + 0x7d8), 0x00010000u);
    if (agx_submit_validate(z.blob, z.size, &kmd_lim) != AGX_SUBMIT_OK)
        unseen_words(u);
    CHECK_EQ(agx_submit_validate(z.blob, z.size, &kmd_lim), AGX_SUBMIT_OK);
    CHECK_EQ(agx_submit_validate_mapped(z.blob, z.size, &kmd_lim), AGX_SUBMIT_OK);
    {   /* submitted through the kmt: the blob the KMD gets is the validated one */
        agx_kmt_ctx *ctx = NULL;
        agx_kmt_submit_args a;
        uint64_t fence = 0;

        CHECK_EQ(agx_kmt_ctx_create(z.k, NULL, AGX_UMD_USC_EXEC_BASE, &ctx), AGX_KMT_OK);
        memset(&a, 0, sizeof a);
        a.dma_va = rec.vdm_stream.va;
        a.dma_length = rec.vdm_stream.size;
        a.priv = z.blob;
        a.priv_size = (uint32_t)z.size;
        CHECK_EQ(agx_kmt_submit(z.k, ctx, &a, &fence), AGX_KMT_OK);
        CHECK_EQ(agx_kmt_fake_submit_count(z.k), 1u);
        CHECK_EQ(agx_submit_validate_mapped(agx_kmt_fake_submit_at(z.k, 0)->priv, agx_kmt_fake_submit_at(z.k, 0)->priv_size, &kmd_lim), AGX_SUBMIT_OK);
        agx_kmt_ctx_destroy(z.k, ctx);
    }
    na_close(&z);
}

/* the viewport is the extent: a 100.5 x 30 viewport gives a 101 x 30 pass and descriptor */
TEST(capimpl4_noatt_extent_follows_the_viewport)
{
    na_run z;
    agx_submit_hdr h;
    agx_cmd_render rec;
    int r = na_build(&z, NOATT_ON, 100.5f, 30.0f);

    if (r == 1) { agx_skip("s4_g4_psuav_noatt.pack not readable"); return; }
    if (z.rc)
        printf("      %s\n", z.why);
    CHECK_EQ(z.rc, 0);
    if (!z.rc) {
        agx_abi_copy(&h, z.blob, sizeof h);
        agx_abi_copy(&rec, z.blob + sizeof h, sizeof rec);
        CHECK_EQ(rec.color.width, 101u);
        CHECK_EQ(rec.color.height, 30u);
        CHECK_EQ(ld64(z.blob + sizeof h + sizeof rec + AGX_USER_OFF_RENDER_WIDTH), 101ull | 30ull << 32);
        CHECK_EQ(agx_submit_validate_mapped(z.blob, z.size, &kmd_lim), AGX_SUBMIT_OK);
    }
    na_close(&z);
}

static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* the validator rule of g4_psuav_noatt (C): +0x638 = 0x000001003f800000 only as the whole word and only with no ZLS (+0x3c8 0); without the rule the noatt pass is refused */
TEST(capimpl4_noatt_depth_clear_word_needs_the_whole_capture_form)
{
    na_run z;
    uint8_t c[AGX_SUBMIT_SIZE(1)];
    const size_t uo = sizeof(agx_submit_hdr) + sizeof(agx_cmd_render);
    int r = na_build(&z, NOATT_ON, 64.0f, 64.0f);

    if (r == 1) { agx_skip("s4_g4_psuav_noatt.pack not readable"); return; }
    if (z.rc) {
        printf("      %s\n", z.why);
        CHECK_EQ(z.rc, 0);
        na_close(&z);
        return;
    }
    CHECK_EQ(ld64(z.blob + uo + 0x638), 0x000001003f800000ull);
    memcpy(c, z.blob, z.size);
    CHECK_EQ(agx_submit_validate_mapped(c, z.size, &kmd_lim), AGX_SUBMIT_OK);
    put64(c + uo + 0x3c8, 0x00008044ull);                 /* a captured ZLS word (depth Load): the word would reach a plane */
    CHECK_EQ(agx_submit_validate_mapped(c, z.size, &kmd_lim), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, z.blob, z.size);
    put64(c + uo + 0x638, 0x000001003f000000ull);         /* depth 0.5 with b8 only: no capture */
    CHECK_EQ(agx_submit_validate_mapped(c, z.size, &kmd_lim), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, z.blob, z.size);
    put64(c + uo + 0x638, 0x000001013f800000ull);         /* stencil byte 1 */
    CHECK_EQ(agx_submit_validate_mapped(c, z.size, &kmd_lim), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, z.blob, z.size);
    put64(c + uo + 0x638, 0x000003003f800000ull);         /* both flag bits: a captured form (the KREJ relaxation), still allowed */
    CHECK_EQ(agx_submit_validate_mapped(c, z.size, &kmd_lim), AGX_SUBMIT_OK);
    na_close(&z);
}

/* P3: the D5 block of g4_psuav_tex (C) byte for byte: the RG32Uint (write) and R32F (read_write) 64x64 compressed textures of the capture, at its VAs (D1 0x10000140000, D5 0x10000278000) */
TEST(capimpl4_psuav_tex_d5_is_the_captures)
{
    static const agx_gen1_psuav_tex t[2] = { { 17u, 64u, 64u, 0x10000098000ull, 0x100000a0000ull }, { 41u, 64u, 64u, 0x100000a8000ull, 0x100000ac000ull } };
    uint8_t d5[0xd00];
    char why[200] = "";
    uint32_t o, bad = 0;

    memset(d5, 0, sizeof d5);
    CHECK_EQ(agx_gen1_psuav_tex_d5(d5, sizeof d5, 0x10000278000ull, 0x10000140bc0ull, t, 2, why, sizeof why), 0);
    for (o = AGX_GEN1_PSUAV_TEX_D5; o < 0xc80; o += 4)
        if (ld32(d5 + o) != ld32(g4_psuav_tex_d5 + o)) {
            printf("      D5 +0x%03x ours %08x capture %08x\n", o, ld32(d5 + o), ld32(g4_psuav_tex_d5 + o));
            bad++;
        }
    CHECK_EQ(bad, 0u);
    CHECK(agx_gen1_psuav_tex_d5(d5, 0xc40, 0x10000278000ull, 0x10000140bc0ull, t, 2, why, sizeof why) != 0);   /* the samplers would pass the pool's end */
    CHECK(strstr(why, "D5") != NULL);
    CHECK(agx_gen1_psuav_tex_d5(d5, sizeof d5, 0x10000278000ull, 0x10000140bc0ull, t, 0, why, sizeof why) != 0);
}
