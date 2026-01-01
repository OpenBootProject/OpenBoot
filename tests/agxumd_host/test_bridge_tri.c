// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The first triangle through the UMD's portable DDI layer (agxumd_front.[ch]) to the bridge container.
 *
 * Entered at the functions the thin DDI wrappers call, in the order the D3D12 runtime would call them: CreateVertexShader / CreatePixelShader
 * (agx_front_shader_create: hash of the shader bytes, shader cache lookup), CreatePipelineState (agx_front_pso_create), the heap of the vertex buffer
 * (agx_front_heap_register), then the recording entry points (agx_flist_*: SetPipelineState, OMSetRenderTargets, ClearRenderTargetView, RSSetViewports,
 * RSSetScissorRects, IASetPrimitiveTopology, IASetVertexBuffers, DrawInstanced, ResourceBarrier, Close) and ExecuteCommandLists (agx_front_execute: real
 * generator, ABI v2 blob, host fake of the kernel interface).
 * NOT exercised (Windows-only, cannot be built here): the D3D12 DDI entry points themselves (the unpacking of the runtime's structures, the handle plumbing,
 * the HRESULT mapping), the loading of the template / cache files at CreateDevice, the committed-resource code that would allocate the render target and the
 * vertex buffer (done by hand through the same kmt calls, the target at the template VA, compressed), the runtime's own call sequence, the real kernel.
 * The "shader bytes" are the HLSL stand-in files (data/bridge_tri.*.hlsl), not DXBC.
 *
 * Reads the template and the expectation files from /data at run time (AGXUMD_TEMPLATE, AGXUMD_PIXEL_DIR), the shader cache from build/shcache_tri.bin (make
 * shcache); skips, visibly, when one is absent.  Writes the container, its .crc sidecar and the expected-pixel files to $AGXUMD_BRIDGE_OUT (default build/bridge). */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "agx_test.h"
#include "bridge_emit.h"
#include "agxumd_front.h"
#include "agxumd_kmt_fake.h"
#include "agx_render_replay.h"

#define USC_BASE AGX_UMD_USC_EXEC_BASE
#define RT_VA AGX_GEN_TPL_RT_VA
#define NAME "ub_tri0"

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

static const char *envp(const char *name, const char *dflt)
{
    const char *v = getenv(name);

    return v && *v ? v : dflt;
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

static const float tri_vertices[36] = {          /* pos4 col4 uv2 pad2 per vertex, stride 48 */
    -0.800000011920929f, -0.800000011920929f, 0.5f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f,
    0.800000011920929f, -0.800000011920929f, 0.5f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f,
    0.0f, 0.800000011920929f, 0.5f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.5f, 0.0f, 0.0f, 0.0f,
};

/* a staged image of a container at its own VAs through the core's arena plan (what the monitor does); stage must hold AGX_RPL_ARENA_BYTES */
static int stage_container(const uint8_t *img, size_t len, uint8_t *stage, uint8_t *rec, uint32_t *nseg)
{
    struct agx_rpl r;
    uint64_t dst[AGX_RPL_MAXSEG];
    uint32_t off[AGX_RPL_MAXSEG], total;

    if (agx_rpl_open(&r, img, len) != AGX_OK || r.nseg > AGX_RPL_MAXSEG)
        return -1;
    if (agx_rpl_plan_arena(&r, dst, off, &total) != AGX_OK || total != AGX_RPL_ARENA_BYTES)
        return -2;
    memset(stage, 0, total);
    if (agx_rpl_apply(&r, dst, off, stage, rec, NULL) != AGX_OK)
        return -3;
    *nseg = r.nseg;
    return 0;
}

/* log + error capture of the front */
static char g_log[8192];
static int g_list_errors;
static void cap_log(void *user, const char *line)
{
    size_t n = strlen(g_log);

    (void)user;
    snprintf(g_log + n, sizeof g_log - n, "%s\n", line);
}
static void cap_err(void *user, int err)
{
    (void)user;
    (void)err;
    g_list_errors++;
}

static const agx_front_elem tri_layout[3] = {
    { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 0, 16, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 0, 32, AGX_DXGI_R32G32_FLOAT, 0, 0, 0 },
};

/* CreateVertexShader x2 + CreatePipelineState, as the DDI wrappers do them */
static int create_pipeline(agx_front *front, uint32_t id, const void *vs, size_t vl, const void *ps, size_t pl, agx_front_shader *svs, agx_front_shader *sps)
{
    agx_front_pso_desc d;

    if (agx_front_shader_create(front, AGX_STAGE_VERTEX, vs, vl, svs) != 0 || agx_front_shader_create(front, AGX_STAGE_PIXEL, ps, pl, sps) != 0)
        return -1;
    memset(&d, 0, sizeof d);
    d.id = id; d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 1;
    d.have_layout = 1; d.nelem = 3; d.elem = tri_layout;
    return agx_front_pso_create(front, &d, svs, sps);
}

/* the recording of the first triangle, entry point by entry point */
static void record_triangle(agx_flist *l, uint32_t pso, const agx_target *tgt, const agx_vertex_buffer *vbv, int scissor)
{
    agx_viewport vp = { 0, 0, 64, 64, 0.0f, 1.0f };
    agx_rect sc_rect = { 0, 0, 64, 64 };
    float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

    agx_flist_set_pipeline(l, pso);
    agx_flist_set_render_targets(l, 1, tgt, 0);
    agx_flist_clear_rtv(l, tgt, clear, 0);
    agx_flist_set_viewports(l, 1, &vp);
    if (scissor)
        agx_flist_set_scissors(l, 1, &sc_rect);
    agx_flist_set_topology(l, AGX_TOPO_TRIANGLELIST);
    agx_flist_set_vertex_buffers(l, 0, 1, vbv);
    agx_flist_draw(l, 3, 1, 0, 0);
    agx_flist_barrier(l, 0, 0, 0);
    agx_flist_close(l);
}

TEST(bridge_triangle_host_to_container)
{
    const char *tp = envp("AGXUMD_TEMPLATE", "./scratch/agxgen/s2/s2_r6_both_own.rpl");
    const char *cp = envp("AGXUMD_SHCACHE", "build/shcache_tri.bin");
    const char *pixdir = envp("AGXUMD_PIXEL_DIR", "./scratch/agxgen/s2/pixel");
    const char *outdir = envp("AGXUMD_BRIDGE_OUT", "build/bridge");
    const char *crcp = "./scratch/agxgen/s2/s2_r6_both_own.crc";
    size_t tl = 0, cl = 0, vl = 0, pl = 0, crl = 0;
    uint8_t *tpl = slurp(tp, &tl), *cache = slurp(cp, &cl), *vs = slurp("data/bridge_tri.vs.hlsl", &vl), *ps = slurp("data/bridge_tri.ps.hlsl", &pl);
    uint8_t *crc_set = slurp(crcp, &crl);
    uint8_t *cont = NULL, *stage_a = NULL, *stage_b = NULL;
    size_t clen = 0;
    agx_front_config fc;
    agx_front *front = NULL;
    agx_front_shader svs = { AGX_STAGE_VERTEX, { AGX_SHADER_UNKNOWN, 0, 0, 0, 0, 0, 0, 0 }, NULL, 0, 0, { 0 }, 0, 0, 0, 0, 0, 0, 0 }, sps = { AGX_STAGE_PIXEL, { AGX_SHADER_UNKNOWN, 0, 0, 0, 0, 0, 0, 0 }, NULL, 0, 0, { 0 }, 0, 0, 0, 0, 0, 0, 0 };
    agx_kmt *k = NULL;
    agx_kmt_alloc rt, vb;
    agx_kmt_ctx *ctx = NULL;
    agx_flist fl;
    int fl_live = 0;
    agx_target tgt;
    agx_vertex_buffer vbv;
    void *cpu = NULL;
    const uint8_t *blob = NULL;
    size_t bsz = 0;
    agx_flist *lists[1];
    uint64_t fence = 0;
    const agx_fake_submit *cap;
    agx_submit_limits lim = { 0, 1ull << 44, USC_BASE, AGX_SUBMIT_MAX_PASSES, AGX_SUBMIT_SIZE(AGX_SUBMIT_MAX_PASSES), 0 };
    const agx_gen_result *res;

    if (!tpl || !cache || !vs || !ps) {
        agx_skip(!tpl ? "template s2_r6_both_own.rpl not readable (AGXUMD_TEMPLATE)" : !cache ? "build/shcache_tri.bin absent (make shcache needs ./scratch/agx3c-build/s2/pair_*.rec.bin)" : "bridge HLSL stand-ins missing");
        goto done;
    }
    /* ---- the application's side: target at the template VA (compressed), vertex buffer written through a lock ---- */
    k = agx_kmt_fake_open();
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, RT_VA, 0x8000, AGX_ALLOC_KIND_TARGET, 0, NULL, &rt), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &vb), 0);
    CHECK_EQ(agx_kmt_lock(k, &vb, &cpu), 0);
    memcpy(cpu, tri_vertices, sizeof tri_vertices);
    CHECK_EQ(agx_kmt_unlock(k, &vb), 0);
    memset(&tgt, 0, sizeof tgt);
    tgt.gpu_va = rt.gpu_va; tgt.size_bytes = rt.size; tgt.width = tgt.height = 64; tgt.pitch_bytes = 256;
    tgt.format = AGX_FMT_RGBA8_UNORM; tgt.resource_id = 1; tgt.layout = AGX_LAYOUT_COMPRESSED;

    /* ---- CreateDevice: the blobs are handed in; CreateVertexShader / CreatePixelShader / CreatePipelineState: hash of the bytes, cache lookup, registration ---- */
    g_log[0] = 0;
    memset(&fc, 0, sizeof fc);
    fc.tpl = tpl; fc.tpl_len = tl; fc.shc = cache; fc.shc_len = cl; fc.log = cap_log;
    front = agx_front_create(k, &fc);
    CHECK(front != NULL);
    CHECK(agx_front_has_generator(front));
    CHECK_EQ(create_pipeline(front, 1, vs, vl, ps, pl, &svs, &sps), 0);
    CHECK_EQ(svs.key, agx_shader_key(vs, vl));                       /* the key is the hash of the bytes handed over */
    CHECK(strstr(g_log, "vertex shader") != NULL && strstr(g_log, "hash 0x") != NULL);
    CHECK_EQ(agx_front_heap_register(front, &vb), 0);

    /* ---- the command list: one pass, clear, one triangle with the two shaders ---- */
    vbv.slot = 0; vbv.gpu_va = vb.gpu_va; vbv.size_bytes = sizeof tri_vertices; vbv.stride_bytes = 48;
    agx_flist_init(&fl, front, cap_err, NULL);
    fl_live = 1;
    g_list_errors = 0;
    record_triangle(&fl, 1, &tgt, &vbv, 1);
    CHECK_EQ(g_list_errors, 0);
    CHECK_EQ(fl.refused, 0);
    CHECK_EQ(agx_cl_pass_count(&fl.cl), 1);

    /* ---- ExecuteCommandLists: IR -> blob (real generator) -> kmt submit ---- */
    CHECK_EQ(agx_kmt_ctx_create(k, NULL, USC_BASE, &ctx), 0);
    lists[0] = &fl;
    CHECK_EQ(agx_front_execute(front, ctx, lists, 1, &fence), 0);
    CHECK_EQ(g_list_errors, 0);
    res = agx_gen_last(agx_front_gen(front));
    cap = agx_kmt_fake_submit_at(k, 0);
    CHECK(cap != NULL);
    if (!cap)
        goto done;
    CHECK_EQ(agx_kmt_fake_submit_count(k), 1);
    CHECK_EQ(cap->fence_value, fence);
    CHECK_EQ(cap->dma_va, res->seg[AGX_GEN_TPL_STREAM_SEG].va);
    blob = cap->priv;
    bsz = cap->priv_size;
    CHECK_EQ(bsz, AGX_SUBMIT_SIZE(1));
    CHECK_EQ(agx_submit_validate(cap->priv, cap->priv_size, &lim), AGX_SUBMIT_OK);       /* what the kernel received passes its validator */

    /* the allocations the UMD made are the template's segments at their VAs */
    CHECK_EQ(res->nseg, AGX_GEN_TPL_NSEG);
    CHECK_EQ(agx_kmt_fake_live_allocs(k), 2 + AGX_GEN_TPL_NSEG - 1);

    /* ---- the bridge container ---- */
    {
        agx_submit_hdr h;
        agx_cmd_render rec0;
        uint8_t user0[AGX_USER_BLOCK_BYTES];

        agx_abi_copy(&h, cap->priv, sizeof h);
        agx_abi_copy(&rec0, cap->priv + sizeof h, sizeof rec0);
        agx_abi_copy(user0, cap->priv + sizeof h + sizeof rec0, sizeof user0);
        CHECK_EQ(bridge_emit(k, res, user0, cap->priv, cap->priv_size, &cont, &clen), 0);
        if (!cont)
            goto done;
        CHECK_EQ(h.pass_count, 1);
        CHECK_EQ(rec0.color.layout, AGX_LAYOUT_COMPRESSED);
        CHECK_EQ(rec0.color.va, RT_VA);
    }
    {
        struct agx_rpl r;
        uint32_t abi_off, abi_len;
        uint64_t dst[AGX_RPL_MAXSEG];
        uint32_t off[AGX_RPL_MAXSEG], total;

        CHECK_EQ(agx_rpl_open(&r, cont, clen), AGX_OK);                                  /* the core's loader accepts it */
        CHECK_EQ(r.nseg, AGX_GEN_TPL_NSEG);
        CHECK_EQ(r.nrel, 0);
        CHECK_EQ(r.rec_len, AGX_USER_BLOCK_BYTES);
        CHECK(clen <= 0x100000);                                                         /* the monitor's file limit (DESIGN-2: file <= 1 MiB) */
        CHECK_EQ(cont[0x0c] & 1, 1);                                                     /* header flags bit 0 = submission */
        abi_off = (uint32_t)(cont[0x2c] | cont[0x2d] << 8 | cont[0x2e] << 16 | (uint32_t)cont[0x2f] << 24);
        abi_len = (uint32_t)(cont[0x30] | cont[0x31] << 8 | cont[0x32] << 16 | (uint32_t)cont[0x33] << 24);
        CHECK_EQ(abi_len, bsz);
        CHECK_EQ((uint64_t)abi_off + abi_len, clen);                                     /* the blob is the tail */
        CHECK_MEM(cont + abi_off, blob, bsz);                                            /* unmodified */
        CHECK_EQ(agx_submit_validate(cont + abi_off, abi_len, &lim), AGX_SUBMIT_OK);     /* and passes the v2 validator */
        CHECK_EQ(agx_rpl_plan_arena(&r, dst, off, &total), AGX_OK);                      /* every segment lies in a window of the staging arena */
        for (uint32_t i = 0; i < r.nseg; i++) {
            struct agx_rpl_seg s;

            agx_rpl_seg_get(&r, i, &s);
            CHECK_EQ(s.gpu, res->seg[i].va);
            CHECK_EQ(s.size, res->seg[i].size);
        }
        {   /* the sites a plain replay would apply: none */
            struct agx_rpl_stats st;
            uint8_t rec[AGX_USER_BLOCK_BYTES];

            stage_a = malloc(AGX_RPL_ARENA_BYTES);
            stage_b = malloc(AGX_RPL_ARENA_BYTES);
            CHECK_EQ(agx_rpl_apply(&r, dst, off, stage_a, rec, &st), AGX_OK);
            CHECK_EQ(st.relocs, 0);
            CHECK_EQ(st.bad, 0);
        }
    }

    /* ---- the same scene as the agxgen set?  staged memory of both containers, byte for byte ---- */
    {
        size_t sl = 0;
        uint8_t *set = slurp(tp, &sl);
        uint32_t nseg_a = 0, nseg_b = 0;
        uint8_t rec_a[AGX_USER_BLOCK_BYTES], rec_b[AGX_USER_BLOCK_BYTES];
        unsigned ndiff = 0;
        uint64_t first = 0;

        CHECK(set != NULL);
        CHECK_EQ(stage_container(cont, clen, stage_a, rec_a, &nseg_a), 0);
        CHECK_EQ(stage_container(set, sl, stage_b, rec_b, &nseg_b), 0);
        CHECK_EQ(nseg_a, nseg_b);
        for (uint32_t i = 0; i < AGX_RPL_ARENA_BYTES; i++)
            if (stage_a[i] != stage_b[i]) {
                if (!ndiff++)
                    first = agx_rpl_arena_va(i);
            }
        {   /* not vacuous: the images hold the pipeline heap, the USC heap, the records */
            unsigned nz = 0;

            for (uint32_t i = 0; i < AGX_RPL_ARENA_BYTES; i++)
                nz += stage_b[i] != 0;
            CHECK(nz > 100000);
        }
        CHECK_EQ(ndiff, 0);                       /* no differing byte at all: the set's vertices, shaders, target VA, every record and pool */
        if (ndiff)
            printf("      first differing byte at GPU VA 0x%llx\n", (unsigned long long)first);
        CHECK_MEM(rec_a, rec_b, AGX_USER_BLOCK_BYTES);     /* the user block, relocated identically */
        free(set);
    }

    /* ---- outputs: container, .crc sidecar, expected pixels (identity proven above: same staged memory = same vertices, shaders, target VA) ---- */
    {
        char crc[10], path[1024];
        struct stat sb;
        const char *ext[3] = { ".exp", ".rgba", ".mask" };
        int made = mkdir(outdir, 0777) == 0 || errno == EEXIST;

        CHECK(made);
        bridge_crc_sidecar(cont, clen, crc);
        CHECK_EQ(strlen(crc), 9);
        CHECK_EQ(spit(outdir, NAME, ".rpl", cont, clen), 0);
        CHECK_EQ(spit(outdir, NAME, ".crc", crc, 9), 0);
        for (int e = 0; e < 3; e++) {
            size_t xl = 0;
            uint8_t *x;

            snprintf(path, sizeof path, "%s/s2_r6_both_own%s", pixdir, ext[e]);
            x = slurp(path, &xl);
            if (!x) {
                agx_skip("expected-pixel files of s2_r6_both_own not readable (AGXUMD_PIXEL_DIR); the container and sidecar were written");
                continue;
            }
            CHECK(xl > 32);
            CHECK_EQ(spit(outdir, NAME, ext[e], x, xl), 0);
            free(x);
        }
        snprintf(path, sizeof path, "%s/%s.rpl", outdir, NAME);
        CHECK_EQ(stat(path, &sb), 0);
        CHECK_EQ((size_t)sb.st_size, clen);
    }

    /* the crc function against the sidecar of the real set (a known-good value) */
    if (crc_set && crl >= 8) {
        size_t sl = 0;
        uint8_t *set = slurp(tp, &sl);
        char want[10];

        bridge_crc_sidecar(set, sl, want);
        CHECK_MEM(want, crc_set, 8);
        free(set);
    }

    agx_kmt_ctx_destroy(k, ctx);
done:
    if (fl_live)
        agx_flist_free(&fl);
    agx_front_shader_free(&svs);
    agx_front_shader_free(&sps);
    agx_front_destroy(front);
    if (k)
        agx_kmt_close(k);
    free(tpl); free(cache); free(vs); free(ps); free(crc_set); free(cont); free(stage_a); free(stage_b);
}

TEST(bridge_second_submission_waits_for_the_fence_then_equals_the_first)
{
    /* the generator hands out one pass per placed memory: a second ExecuteCommandLists while the first is not completed is refused (through the list's error
     * callback, with a log line); once the fake's completed fence has passed, the pass memory is reclaimed and the same list gives the same blob */
    const char *tp = envp("AGXUMD_TEMPLATE", "./scratch/agxgen/s2/s2_r6_both_own.rpl");
    const char *cp = envp("AGXUMD_SHCACHE", "build/shcache_tri.bin");
    size_t tl = 0, cl = 0, vl = 0, pl = 0;
    uint8_t *tpl = slurp(tp, &tl), *cache = slurp(cp, &cl), *vs = slurp("data/bridge_tri.vs.hlsl", &vl), *ps = slurp("data/bridge_tri.ps.hlsl", &pl);
    agx_front_config fc;
    agx_front *front;
    agx_front_shader svs, sps;
    agx_kmt *k;
    agx_kmt_ctx *ctx = NULL;
    agx_kmt_alloc rt, vb;
    agx_flist fl, *lists[1];
    agx_target tgt;
    agx_vertex_buffer vbv;
    void *cpu = NULL;
    uint64_t fence = 0;
    const agx_fake_submit *s1, *s2;

    if (!tpl || !cache || !vs || !ps) {
        agx_skip("template or shader cache absent (see bridge_triangle_host_to_container)");
        free(tpl); free(cache); free(vs); free(ps);
        return;
    }
    k = agx_kmt_fake_open();
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, RT_VA, 0x8000, AGX_ALLOC_KIND_TARGET, 0, NULL, &rt), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &vb), 0);
    agx_kmt_lock(k, &vb, &cpu);
    memcpy(cpu, tri_vertices, sizeof tri_vertices);
    agx_kmt_unlock(k, &vb);
    memset(&tgt, 0, sizeof tgt);
    tgt.gpu_va = rt.gpu_va; tgt.size_bytes = rt.size; tgt.width = tgt.height = 64; tgt.pitch_bytes = 256;
    tgt.format = AGX_FMT_RGBA8_UNORM; tgt.resource_id = 1; tgt.layout = AGX_LAYOUT_COMPRESSED;
    memset(&fc, 0, sizeof fc);
    fc.tpl = tpl; fc.tpl_len = tl; fc.shc = cache; fc.shc_len = cl; fc.log = cap_log;
    front = agx_front_create(k, &fc);
    CHECK_EQ(create_pipeline(front, 1, vs, vl, ps, pl, &svs, &sps), 0);
    CHECK_EQ(agx_front_heap_register(front, &vb), 0);
    CHECK_EQ(agx_kmt_ctx_create(k, NULL, USC_BASE, &ctx), 0);
    vbv.slot = 0; vbv.gpu_va = vb.gpu_va; vbv.size_bytes = sizeof tri_vertices; vbv.stride_bytes = 48;
    agx_flist_init(&fl, front, cap_err, NULL);
    lists[0] = &fl;
    record_triangle(&fl, 1, &tgt, &vbv, 0);
    CHECK_EQ(agx_front_execute(front, ctx, lists, 1, &fence), 0);
    g_log[0] = 0;
    g_list_errors = 0;
    CHECK_EQ(agx_front_execute(front, ctx, lists, 1, &fence), 1);     /* the pass is still placed */
    CHECK_EQ(g_list_errors, 1);
    CHECK(strstr(g_log, "still placed") != NULL);
    CHECK_EQ(agx_kmt_fake_submit_count(k), 1);
    agx_kmt_fake_set_completed(k, fence);                             /* the GPU is done with the first pass */
    CHECK_EQ(agx_front_execute(front, ctx, lists, 1, &fence), 0);
    CHECK_EQ(agx_kmt_fake_submit_count(k), 2);
    s1 = agx_kmt_fake_submit_at(k, 0);
    s2 = agx_kmt_fake_submit_at(k, 1);
    CHECK(s1 && s2);
    if (s1 && s2) {
        CHECK_EQ(s1->priv_size, s2->priv_size);
        CHECK_MEM(s1->priv, s2->priv, s1->priv_size);                 /* same inputs, same VAs, same blob */
    }
    agx_flist_free(&fl);
    agx_front_shader_free(&svs);
    agx_front_shader_free(&sps);
    agx_front_destroy(front);
    agx_kmt_ctx_destroy(k, ctx);
    agx_kmt_close(k);
    free(tpl); free(cache); free(vs); free(ps);
}
