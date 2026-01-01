// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The first triangle with REAL DXIL shaders through the UMD's portable DDI layer (agxumd_front.[ch]) to the bridge container ub_tri3 (id 503).
 *
 * Same scene, same recording, same generator as test_bridge_tri.c (ub_tri0, id 500); the difference is the bytes handed to CreateVertexShader /
 * CreatePixelShader: here they are the DXBC containers (with a DXIL part, signed) that Microsoft's dxc made from real HLSL (tools/agxdxil/hlsl/tri_vs.hlsl,
 * tri_ps.hlsl), i.e. what the D3D12 runtime hands a driver, not the HLSL stand-in text.  The shader cache is keyed by the FNV-1a 64 hash of THOSE bytes
 * (tools/agxdxil/dxil_cache.py).  The records in the cache come from the offline chain HLSL -> dxc -> DXIL -> dxil-spirv -> SPIR-V -> agx3c (tools/agxdxil/dxil2rec.py);
 * BOTH shaders are real DXIL here (they compile to the same record bytes as the GLSL path: see tools/agxdxil/README.md).  Nothing of the chain runs inside the UMD:
 * the cache is the TODO boundary of agx_shader_compile, as for ub_tri0.
 * Inputs (the test SKIPs, visibly, when one is absent): AGXDXIL_DIR (default ./scratch/agxdxil-build/out: tri_vs.dxil, tri_ps.dxil), build/shcache_tri3.bin
 * (make dxilcache), the template and expectation files of ub_tri0. Writes ub_tri3.{rpl,crc,exp,rgba,mask} to $AGXUMD_BRIDGE_OUT (default build/bridge_dxil). */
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
#define NAME "ub_tri3"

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


TEST(bridge_dxil_both_real_dxil_host_to_container)
{
    const char *tp = envp("AGXUMD_TEMPLATE", "./scratch/agxgen/s2/s2_r6_both_own.rpl");
    const char *cp = envp("AGXUMD_SHCACHE", "build/shcache_tri3.bin");
    const char *dd = envp("AGXDXIL_DIR", "./scratch/agxdxil-build/out");
    const char *pixdir = envp("AGXUMD_PIXEL_DIR", "./scratch/agxgen/s2/pixel");
    const char *outdir = envp("AGXUMD_BRIDGE_OUT", "build/bridge_dxil");
    char path[1024];
    size_t tl = 0, cl = 0, vl = 0, pl = 0;
    uint8_t *tpl, *cache, *vs, *ps;
    uint8_t *cont = NULL, *stage_a = NULL, *stage_b = NULL, *set = NULL;
    size_t clen = 0, sl = 0;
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
    agx_flist *lists[1];
    uint64_t fence = 0;
    const agx_fake_submit *cap;
    agx_submit_limits lim = { 0, 1ull << 44, USC_BASE, AGX_SUBMIT_MAX_PASSES, AGX_SUBMIT_SIZE(AGX_SUBMIT_MAX_PASSES), 0 };
    const agx_gen_result *res;

    tpl = slurp(tp, &tl);
    cache = slurp(cp, &cl);
    snprintf(path, sizeof path, "%s/tri_vs.dxil", dd);
    vs = slurp(path, &vl);
    snprintf(path, sizeof path, "%s/tri_ps.dxil", dd);
    ps = slurp(path, &pl);
    if (!tpl || !cache || !vs || !ps) {
        agx_skip(!vs || !ps ? "real DXIL containers absent: AGXDXIL_DIR/tri_vs.dxil, tri_ps.dxil (tools/agxdxil/fetch_build.sh + dxil2rec.py build them under ./scratch/agxdxil-build)"
                : !cache ? "build/shcache_tri3.bin absent (make dxilcache)" : "template s2_r6_both_own.rpl not readable (AGXUMD_TEMPLATE)");
        goto done;
    }
    /* what Windows would hand over: DXBC containers with a DXIL part, not the stand-ins */
    CHECK(vl > 1000 && pl > 1000 && memcmp(vs, "DXBC", 4) == 0 && memcmp(ps, "DXBC", 4) == 0);

    k = agx_kmt_fake_open();
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, RT_VA, 0x8000, AGX_ALLOC_KIND_TARGET, 0, NULL, &rt), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &vb), 0);
    CHECK_EQ(agx_kmt_lock(k, &vb, &cpu), 0);
    memcpy(cpu, tri_vertices, sizeof tri_vertices);
    CHECK_EQ(agx_kmt_unlock(k, &vb), 0);
    memset(&tgt, 0, sizeof tgt);
    tgt.gpu_va = rt.gpu_va; tgt.size_bytes = rt.size; tgt.width = tgt.height = 64; tgt.pitch_bytes = 256;
    tgt.format = AGX_FMT_RGBA8_UNORM; tgt.resource_id = 1; tgt.layout = AGX_LAYOUT_COMPRESSED;

    g_log[0] = 0;
    memset(&fc, 0, sizeof fc);
    fc.tpl = tpl; fc.tpl_len = tl; fc.shc = cache; fc.shc_len = cl; fc.log = cap_log;
    front = agx_front_create(k, &fc);
    CHECK(front != NULL);
    CHECK(agx_front_has_generator(front));
    CHECK_EQ(create_pipeline(front, 1, vs, vl, ps, pl, &svs, &sps), 0);
    /* the classifier and the hash see the real containers */
    CHECK_EQ(svs.info.kind, AGX_SHADER_DXBC_CONTAINER_DXIL);
    CHECK_EQ(sps.info.kind, AGX_SHADER_DXBC_CONTAINER_DXIL);
    CHECK_EQ(svs.info.declared_size, vl);
    CHECK_EQ(sps.info.declared_size, pl);
    CHECK(svs.info.dxil_part_off > 0 && svs.info.dxil_part_size > 0 && sps.info.dxil_part_off > 0 && sps.info.dxil_part_size > 0);
    CHECK_EQ(svs.key, agx_shader_key(vs, vl));
    CHECK_EQ(sps.key, agx_shader_key(ps, pl));
    CHECK(svs.key != sps.key);
    CHECK(strstr(g_log, "DXIL") != NULL || strstr(g_log, "dxil") != NULL || strstr(g_log, "DXBC") != NULL);
    CHECK_EQ(agx_front_heap_register(front, &vb), 0);

    vbv.slot = 0; vbv.gpu_va = vb.gpu_va; vbv.size_bytes = sizeof tri_vertices; vbv.stride_bytes = 48;
    agx_flist_init(&fl, front, cap_err, NULL);
    fl_live = 1;
    g_list_errors = 0;
    record_triangle(&fl, 1, &tgt, &vbv, 1);
    CHECK_EQ(g_list_errors, 0);
    CHECK_EQ(fl.refused, 0);
    CHECK_EQ(agx_cl_pass_count(&fl.cl), 1);
    CHECK_EQ(agx_kmt_ctx_create(k, NULL, USC_BASE, &ctx), 0);
    lists[0] = &fl;
    CHECK_EQ(agx_front_execute(front, ctx, lists, 1, &fence), 0);
    CHECK_EQ(g_list_errors, 0);
    res = agx_gen_last(agx_front_gen(front));
    cap = agx_kmt_fake_submit_at(k, 0);
    CHECK(cap != NULL);
    if (!cap)
        goto done;
    CHECK_EQ(agx_submit_validate(cap->priv, cap->priv_size, &lim), AGX_SUBMIT_OK);
    CHECK_EQ(res->nseg, AGX_GEN_TPL_NSEG);
    {
        uint8_t user0[AGX_USER_BLOCK_BYTES];
        agx_submit_hdr h;
        agx_cmd_render rec0;

        agx_abi_copy(&h, cap->priv, sizeof h);
        agx_abi_copy(&rec0, cap->priv + sizeof h, sizeof rec0);
        agx_abi_copy(user0, cap->priv + sizeof h + sizeof rec0, sizeof user0);
        CHECK_EQ(bridge_emit(k, res, user0, cap->priv, cap->priv_size, &cont, &clen), 0);
        if (!cont)
            goto done;
        CHECK_EQ(h.pass_count, 1);
        CHECK_EQ(rec0.color.va, RT_VA);
    }
    {
        struct agx_rpl r;

        CHECK_EQ(agx_rpl_open(&r, cont, clen), AGX_OK);
        CHECK(clen <= 0x100000);
        CHECK_EQ(cont[0x0c] & 1, 1);
    }

    /* the same scene as the agxgen set s2_r6_both_own (= ub_tri0's scene)?  staged memory of both, byte for byte: vertices, SHADER RECORDS (from the DXIL chain), target VA, records */
    {
        uint32_t nseg_a = 0, nseg_b = 0;
        uint8_t rec_a[AGX_USER_BLOCK_BYTES], rec_b[AGX_USER_BLOCK_BYTES];
        unsigned ndiff = 0;
        uint64_t first = 0;

        set = slurp(tp, &sl);
        stage_a = malloc(AGX_RPL_ARENA_BYTES);
        stage_b = malloc(AGX_RPL_ARENA_BYTES);
        CHECK(set != NULL && stage_a && stage_b);
        CHECK_EQ(stage_container(cont, clen, stage_a, rec_a, &nseg_a), 0);
        CHECK_EQ(stage_container(set, sl, stage_b, rec_b, &nseg_b), 0);
        CHECK_EQ(nseg_a, nseg_b);
        for (uint32_t i = 0; i < AGX_RPL_ARENA_BYTES; i++)
            if (stage_a[i] != stage_b[i] && !ndiff++)
                first = agx_rpl_arena_va(i);
        CHECK_EQ(ndiff, 0);
        if (ndiff)
            printf("      first differing byte at GPU VA 0x%llx\n", (unsigned long long)first);
        CHECK_MEM(rec_a, rec_b, AGX_USER_BLOCK_BYTES);
    }

    /* outputs */
    {
        char crc[10];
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
    free(tpl); free(cache); free(vs); free(ps); free(cont); free(stage_a); free(stage_b); free(set);
}

TEST(bridge_dxil_cache_is_keyed_by_the_real_container_not_the_stand_in)
{
    /* the stand-in HLSL text of ub_tri0 must NOT resolve in the DXIL cache, and an altered container must not either (the key is the hash of the exact bytes) */
    const char *cp = envp("AGXUMD_SHCACHE", "build/shcache_tri3.bin");
    const char *tp = envp("AGXUMD_TEMPLATE", "./scratch/agxgen/s2/s2_r6_both_own.rpl");
    const char *dd = envp("AGXDXIL_DIR", "./scratch/agxdxil-build/out");
    char path[1024];
    size_t tl = 0, cl = 0, vl = 0, sl = 0;
    uint8_t *tpl = slurp(tp, &tl), *cache = slurp(cp, &cl), *standin;
    uint8_t *vs;
    agx_front_config fc;
    agx_front *front;
    agx_front_shader s;
    agx_kmt *k;

    snprintf(path, sizeof path, "%s/tri_vs.dxil", dd);
    vs = slurp(path, &vl);
    standin = slurp("data/bridge_tri.vs.hlsl", &sl);
    if (!tpl || !cache || !vs || !standin) {
        agx_skip("DXIL cache / containers / template absent (see bridge_dxil_both_real_dxil_host_to_container)");
        free(tpl); free(cache); free(vs); free(standin);
        return;
    }
    k = agx_kmt_fake_open();
    memset(&fc, 0, sizeof fc);
    fc.tpl = tpl; fc.tpl_len = tl; fc.shc = cache; fc.shc_len = cl; fc.log = cap_log;
    front = agx_front_create(k, &fc);
    CHECK(front != NULL);
    CHECK_EQ(agx_front_shader_create(front, AGX_STAGE_VERTEX, standin, sl, &s), AGX_FRONT_E_SHADER_UNKNOWN);
    vs[vl - 1] ^= 1;                                                                    /* one bit of the container's last byte */
    CHECK_EQ(agx_front_shader_create(front, AGX_STAGE_VERTEX, vs, vl, &s), AGX_FRONT_E_SHADER_UNKNOWN);
    vs[vl - 1] ^= 1;
    CHECK_EQ(agx_front_shader_create(front, AGX_STAGE_PIXEL, vs, vl, &s), AGX_FRONT_E_SHADER_UNKNOWN);   /* right bytes, wrong stage: the cache entry is per stage */
    CHECK_EQ(agx_front_shader_create(front, AGX_STAGE_VERTEX, vs, vl, &s), 0);
    agx_front_shader_free(&s);
    agx_front_destroy(front);
    agx_kmt_close(k);
    free(tpl); free(cache); free(vs); free(standin);
}
