// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* M2 pieces of the UMD that run on the host: the allocation private-data format, the readback of a compressed render target, the implicit vertex data of the M2 shader pack and the whole
 * M2 draw through generator v1 with the (offline, not committed) program pack.  The pack-dependent test SKIPs visibly when the pack file is absent. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_submit_abi.h"
#include "agxumd_front.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_m2.h"
#include "agx_fbc.h"
#include "agx_m2.h"     /* agx_m2_prefill_apply: the KMD side of the GPU-only pre-fill */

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

static void logcb(void *u, const char *line)
{
    (void)u;
    if (getenv("AGXUMD_TEST_LOG"))
        fprintf(stderr, "  front: %s\n", line);
}

static void on_err(void *u, int e)
{
    (void)u;
    (void)e;
}

TEST(alloc_private_data_has_the_size_in_its_first_eight_bytes)
{
    agx_alloc_priv p;
    uint64_t first;

    memset(&p, 0, sizeof p);
    p.size_bytes = 0x123456789abcull;
    p.magic = AGX_ALLOC_MAGIC;
    p.version = AGX_PRIV_VERSION;
    memcpy(&first, &p, 8);                          /* what agxkmd m1b reads: *(UINT64 *)pPrivateDriverData */
    CHECK_EQ(first, 0x123456789abcull);
    CHECK_EQ(sizeof p, 56);
    CHECK_EQ(offsetof(agx_alloc_priv, magic), 8);
    CHECK_EQ(sizeof(agx_ctx_priv), 24);
}

TEST(fake_alloc_ex_hands_the_request_through)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc a;
    agx_kmt_alloc_req rq;

    memset(&rq, 0, sizeof rq);
    rq.fixed = 1; rq.gpu_va = AGX_GEN1_RT_VA; rq.size = AGX_GEN1_RT_BYTES; rq.kind = AGX_ALLOC_KIND_TARGET; rq.format = AGX_FMT_RGBA8_UNORM; rq.flags = AGX_KMT_ALLOC_CPU_VISIBLE;
    rq.layout = AGX_LAYOUT_COMPRESSED; rq.width = rq.height = 64; rq.format = AGX_FMT_RGBA8_UNORM;
    CHECK_EQ(agx_kmt_alloc_ex(k, &rq, &a), 0);
    CHECK_EQ(a.gpu_va, AGX_GEN1_RT_VA);
    CHECK_EQ(agx_kmt_fake_last_req()->layout, AGX_LAYOUT_COMPRESSED);
    CHECK_EQ(agx_kmt_fake_last_req()->width, 64);
    agx_kmt_free(k, &a);
    agx_kmt_close(k);
}

/* a compressed 64x64 target holding a known image, a CopyTextureRegion readback list, executed: the buffer holds the image row by row at the footprint's pitch */
static void readback_case(uint32_t w, uint32_t h, int boxed)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_front_config cfg;
    agx_front *f;
    struct agx_fbc_surf s;
    agx_kmt_alloc rt, rb;
    void *cpu = NULL;
    uint8_t *img = malloc((size_t)w * h * 4), *data;
    agx_flist fl;
    agx_copy_readback c;
    uint32_t x, y, pitch = w * 4 + 64, ox = boxed ? 5 : 0, oy = boxed ? 3 : 0, bw = boxed ? 20 : w, bh = boxed ? 9 : h;

    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            uint8_t *p = img + ((size_t)y * w + x) * 4;
            p[0] = (uint8_t)(x * 3); p[1] = (uint8_t)(y * 5); p[2] = (uint8_t)(x ^ y); p[3] = 255;
        }
    CHECK_EQ(agx_fbc_layout(&s, w, h, AGX_FBC_RGBA8, 1, 1), AGX_OK);
    CHECK_EQ(agx_kmt_alloc_buffer(k, s.data_bytes + s.tag_bytes, AGX_ALLOC_KIND_TARGET, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &rt), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, (size_t)pitch * h + 64, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &rb), 0);
    CHECK_EQ(agx_kmt_lock(k, &rt, &cpu), 0);
    data = cpu;
    CHECK_EQ(agx_fbc_encode(&s, img, (size_t)w * h * 4, 1, data, s.data_bytes, data + s.data_bytes, s.tag_bytes), AGX_OK);
    CHECK_EQ(agx_kmt_unlock(k, &rt), 0);
    memset(&cfg, 0, sizeof cfg);
    f = agx_front_create(k, &cfg);
    CHECK(f != NULL);
    CHECK_EQ(agx_front_mem_register(f, &rt), 0);
    CHECK_EQ(agx_front_mem_register(f, &rb), 0);
    agx_flist_init(&fl, f, on_err, NULL);
    memset(&c, 0, sizeof c);
    c.src_resource_id = 1; c.dst_resource_id = 2; c.src_va = rt.gpu_va; c.src_layout = AGX_LAYOUT_COMPRESSED;
    c.src_width = w; c.src_height = h; c.src_format = AGX_DXGI_R8G8B8A8_UNORM;
    c.dst_va = rb.gpu_va + 64; c.dst_row_pitch = pitch; c.dst_format = AGX_DXGI_R8G8B8A8_UNORM;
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
        CHECK_MEM((uint8_t *)cpu + 64 + (size_t)y * pitch, img + ((size_t)(oy + y) * w + ox) * 4, (size_t)bw * 4);
    CHECK_EQ(((uint8_t *)cpu)[0], 0);               /* nothing written before the footprint */
    CHECK_EQ(agx_kmt_unlock(k, &rb), 0);
    agx_flist_free(&fl);
    agx_front_destroy(f);
    agx_kmt_free(k, &rt);
    agx_kmt_free(k, &rb);
    agx_kmt_close(k);
    free(img);
}

TEST(readback_decodes_a_compressed_64x64_target_into_the_buffer) { readback_case(64, 64, 0); }
TEST(readback_decodes_a_compressed_256x256_target_into_the_buffer) { readback_case(256, 256, 0); }
TEST(readback_honours_a_box) { readback_case(64, 64, 1); }

/* swap2: a GPU-only target is pre-filled by the KMD from agx_front_prefill_desc; the image must equal the UMD's own pre-fill of a lockable target (agx_front_prefill_target_ex) */
static void prefill_desc_case(uint32_t w, uint32_t h, uint32_t dxgi)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_front_config cfg;
    agx_front *f;
    agx_kmt_alloc rt;
    struct agx_fbc_surf s;
    void *cpu = NULL;
    uint8_t *want;
    uint64_t pf, size;

    CHECK(k != NULL);
    CHECK_EQ(agx_fbc_layout(&s, w, h, AGX_FBC_RGBA8, 1, 1), AGX_OK);
    size = ((uint64_t)s.data_bytes + s.tag_bytes + 0xffff) & ~0xffffull;
    CHECK_EQ(agx_kmt_alloc_buffer(k, size, AGX_ALLOC_KIND_TARGET, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &rt), 0);
    memset(&cfg, 0, sizeof cfg);
    f = agx_front_create(k, &cfg);
    CHECK(f != NULL);
    CHECK_EQ(agx_kmt_lock(k, &rt, &cpu), 0);
    memset(cpu, 0xa5, (size_t)rt.size);
    CHECK_EQ(agx_kmt_unlock(k, &rt), 0);
    agx_front_prefill_target_ex(f, &rt, w, h, dxgi);
    pf = agx_front_prefill_desc(w, h, dxgi, rt.size);
    CHECK(pf != 0);
    CHECK_EQ(AGX_PREFILL_DATA_BYTES(pf), s.data_bytes);
    CHECK_EQ(AGX_PREFILL_TAG_BYTES(pf), s.tag_bytes);
    want = malloc((size_t)rt.size);
    CHECK(want != NULL);
    agx_m2_prefill_apply(pf, 0, want, rt.size);
    CHECK_EQ(agx_kmt_lock(k, &rt, &cpu), 0);
    CHECK_MEM(cpu, want, (size_t)rt.size);
    CHECK_EQ(agx_kmt_unlock(k, &rt), 0);
    CHECK_EQ(agx_front_prefill_desc(w, h, dxgi, s.data_bytes), 0);   /* planes larger than the allocation: no description */
    free(want);
    agx_front_destroy(f);
    agx_kmt_free(k, &rt);
    agx_kmt_close(k);
}

TEST(prefill_desc_gives_the_kmd_the_umd_prefill_of_a_64x64_bgra8_target) { prefill_desc_case(64, 64, AGX_DXGI_B8G8R8A8_UNORM); }
TEST(prefill_desc_gives_the_kmd_the_umd_prefill_of_a_3456x2234_bgra8_target) { prefill_desc_case(3456, 2234, AGX_DXGI_B8G8R8A8_UNORM); }

TEST(readback_refuses_an_unregistered_source)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_front_config cfg;
    agx_front *f;
    agx_flist fl;
    agx_copy_readback c;
    agx_flist *lists[1];
    uint64_t fence = 0;

    memset(&cfg, 0, sizeof cfg);
    f = agx_front_create(k, &cfg);
    agx_flist_init(&fl, f, on_err, NULL);
    memset(&c, 0, sizeof c);
    c.src_va = 0x1000000; c.src_layout = AGX_LAYOUT_COMPRESSED; c.src_width = c.src_height = 64; c.src_format = c.dst_format = AGX_DXGI_R8G8B8A8_UNORM; c.dst_va = 0x2000000; c.dst_row_pitch = 256;
    agx_flist_copy_readback(&fl, &c);
    CHECK_EQ(agx_flist_close(&fl), 0);
    lists[0] = &fl;
    (void)agx_front_execute(f, NULL, lists, 1, &fence);
    CHECK_EQ(agx_front_readbacks_done(f), 0);
    agx_flist_free(&fl);
    agx_front_destroy(f);
    agx_kmt_close(k);
}

TEST(m2_vertex_data_matches_the_hlsl_tables)
{
    float v[36];

    memcpy(v, agx_m2_vb_words, sizeof v);
    /* m2_vs.hlsl: P = (-0.8,-0.8,0.5,1) (0.8,-0.8,0.5,1) (0,0.8,0.5,1); colour table (B,G,R,A) = (0,0.5,1,1) */
    CHECK(v[0] < -0.79f && v[0] > -0.81f && v[1] < -0.79f && v[2] == 0.5f && v[3] == 1.0f);
    CHECK(v[12] > 0.79f && v[13] < -0.79f && v[14] == 0.5f);
    CHECK(v[24] == 0.0f && v[25] > 0.79f && v[26] == 0.5f);
    for (int i = 0; i < 3; i++) {
        CHECK(v[i * 12 + 4] == 0.0f && v[i * 12 + 5] == 0.5f && v[i * 12 + 6] == 1.0f && v[i * 12 + 7] == 1.0f);
    }
    CHECK_EQ(AGX_M2_VB_BYTES, sizeof v);
}

/* the M2 sequence through the portable DDI layer with the real DXIL containers and the pack (AGXUMD_M2_PACK, default ./scratch/agxgen/s3/packs/s2_r6_both_own.pack):
 * no vertex buffer, no input layout, RT at the layout VA, clear + draw + readback; everything goes to the fake kernel as one ABI v2 submission and the readback ran */
TEST(m2_sequence_draws_through_generator_v1_with_the_pack)
{
    const char *pp = getenv("AGXUMD_M2_PACK") ? getenv("AGXUMD_M2_PACK") : "./scratch/agxgen/s3/packs/s2_r6_both_own.pack";
    size_t pl = 0, vl = 0, sl = 0;
    uint8_t *pack = slurp(pp, &pl), *vs = slurp("../../win/gpu/agxumd/m2/m2_vs.dxil", &vl), *ps = slurp("../../win/gpu/agxumd/m2/m2_ps.dxil", &sl);
    agx_kmt *k;
    agx_front_config cfg;
    agx_front_pack fp;
    agx_front *f;
    agx_front_shader svs, sps;
    agx_front_pso_desc d;
    agx_pso_state pst;
    agx_kmt_alloc rt, rb;
    agx_target tgt;
    agx_flist fl;
    agx_viewport vp;
    agx_copy_readback c;
    agx_flist *lists[1];
    agx_kmt_ctx *ctx = NULL;
    const float clear[4] = { 0.2f, 0.4f, 0.6f, 1.0f };
    uint64_t fence = 0;
    void *cpu = NULL;
    const uint8_t *px;

    if (!pack || !vs || !ps) {
        agx_skip("program pack or the DXIL containers not readable (AGXUMD_M2_PACK)");
        free(pack); free(vs); free(ps);
        return;
    }
    k = agx_kmt_fake_open();
    CHECK_EQ(agx_kmt_ctx_create(k, NULL, AGX_UMD_USC_EXEC_BASE, &ctx), 0);
    memset(&cfg, 0, sizeof cfg);
    fp.vs_key = AGX_M2_VS_KEY; fp.ps_key = AGX_M2_PS_KEY; fp.data = pack; fp.len = pl;
    cfg.packs = &fp; cfg.npacks = 1;
    cfg.log = logcb;
    f = agx_front_create(k, &cfg);
    CHECK(f != NULL && agx_front_has_gen1(f));
    CHECK_EQ(agx_front_add_implicit_vb(f, AGX_M2_VS_KEY, agx_m2_vb_words, AGX_M2_VB_BYTES, AGX_M2_VB_STRIDE), 0);
    CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_VERTEX, vs, vl, &svs), 0);
    CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_PIXEL, ps, sl, &sps), 0);
    CHECK_EQ(svs.key, AGX_M2_VS_KEY);
    CHECK_EQ(sps.key, AGX_M2_PS_KEY);
    memset(&d, 0, sizeof d);
    d.id = 1; d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 1; d.topology_type = 3;      /* no layout: the implicit one is substituted */
    agx_front_default_state(&pst);
    pst.have_raster = 1; pst.cull_mode = 1;
    d.state = &pst;
    CHECK_EQ(agx_front_pso_create(f, &d, &svs, &sps), 0);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, AGX_GEN1_RT_VA, AGX_GEN1_RT_BYTES, AGX_ALLOC_KIND_TARGET, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &rt), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &rb), 0);
    CHECK_EQ(agx_front_mem_register(f, &rt), 0);
    CHECK_EQ(agx_front_mem_register(f, &rb), 0);
    memset(&tgt, 0, sizeof tgt);
    tgt.gpu_va = rt.gpu_va; tgt.size_bytes = rt.size; tgt.width = tgt.height = 64; tgt.pitch_bytes = 256; tgt.format = AGX_FMT_RGBA8_UNORM; tgt.resource_id = 1;
    tgt.layout = AGX_LAYOUT_COMPRESSED; tgt.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM;
    agx_flist_init(&fl, f, on_err, NULL);
    agx_flist_set_render_targets(&fl, 1, &tgt, NULL);
    agx_flist_clear_rtv(&fl, &tgt, clear, 0);
    vp.x = 0; vp.y = 0; vp.w = 64; vp.h = 64; vp.zmin = 0; vp.zmax = 1;
    agx_flist_set_viewports(&fl, 1, &vp);
    agx_flist_set_topology(&fl, AGX_TOPO_TRIANGLELIST);
    agx_flist_set_pipeline(&fl, 1);
    agx_flist_draw(&fl, 3, 1, 0, 0);                 /* no SetVertexBuffers: the implicit buffer is bound here */
    memset(&c, 0, sizeof c);
    c.src_resource_id = 1; c.dst_resource_id = 2; c.src_va = rt.gpu_va; c.src_layout = AGX_LAYOUT_COMPRESSED; c.src_width = c.src_height = 64; c.src_format = c.dst_format = AGX_DXGI_R8G8B8A8_UNORM;
    c.dst_va = rb.gpu_va; c.dst_row_pitch = 256;
    agx_flist_copy_readback(&fl, &c);
    CHECK_EQ(agx_flist_close(&fl), 0);
    lists[0] = &fl;
    CHECK_EQ(agx_front_execute(f, ctx, lists, 1, &fence), 0);
    CHECK_EQ(agx_kmt_fake_submit_count(k), 1);
    if (agx_kmt_fake_submit_count(k) != 1) {
        agx_flist_free(&fl);
        agx_front_shader_free(&svs);
        agx_front_shader_free(&sps);
        agx_front_destroy(f);
        agx_kmt_ctx_destroy(k, ctx);
        agx_kmt_close(k);
        return;
    }
    CHECK_EQ(agx_kmt_fake_submit_at(k, 0)->priv_size, AGX_SUBMIT_SIZE(1));
    CHECK_EQ(agx_submit_validate(agx_kmt_fake_submit_at(k, 0)->priv, AGX_SUBMIT_SIZE(1), &(agx_submit_limits){0, 1ull << 41, AGX_UMD_USC_EXEC_BASE, 8, AGX_SUBMIT_SIZE(8), 0}), AGX_SUBMIT_OK);
    if (getenv("AGXUMD_TEST_LOG")) {                 /* the VA map of the pass: M2-PREP.md, "address-space layout" */
        const agx_gen_result *gr = agx_gen1_last(agx_front_gen1(f));

        for (uint32_t i = 0; gr && i < gr->nseg; i++)
            fprintf(stderr, "  seg %2u va 0x%011llx size 0x%08llx kind %u\n", i, (unsigned long long)gr->seg[i].va, (unsigned long long)gr->seg[i].size, (unsigned)gr->seg[i].kind);
    }
    CHECK_EQ(agx_front_readbacks_done(f), 1);        /* the fake kernel does not render: the tag plane is all zero = empty subtiles -> decoded as zeros; the point here is that the copy ran */
    CHECK_EQ(agx_kmt_lock(k, &rb, &cpu), 0);
    px = cpu;
    (void)px;
    CHECK_EQ(agx_kmt_unlock(k, &rb), 0);
    agx_flist_free(&fl);
    agx_front_shader_free(&svs);
    agx_front_shader_free(&sps);
    agx_front_destroy(f);
    agx_kmt_ctx_destroy(k, ctx);
    agx_kmt_close(k);
    free(pack); free(vs); free(ps);
}
