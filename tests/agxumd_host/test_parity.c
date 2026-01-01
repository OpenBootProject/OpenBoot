// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The parity gate (S2): the scene JSON writer (agxumd_scene_json.[ch]) and the harness (parity.[ch]).
 *
 * The scene of s2_r6_both_own is driven through the front layer (the calls the D3D12 DDI makes), the generator of the day emits the bridge container A, the scene struct is written as
 * scene JSON by C, built by PYTHON through the program pack (python3 -m tools.agxgen build-scene --pack) and turned into container B by rpl2bridge.  A must equal B byte for byte; the
 * C-written JSON must also equal the batch's own <set>.scene.json in content, so that the capture of the front layer is tied to the scene the hardware expectations belong to.
 * The ABI head's policy words (load action, clear colour, state / shaders range) are the generator's choice and are handed to rpl2bridge as hints (rpl2bridge.h).
 * Skips visibly when python3, the agxgen worktree, the batch directory, the pack or the template / shader cache are absent. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "agx_test.h"
#include "bridge_emit.h"
#include "parity.h"
#include "agxumd_front.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_scene_json.h"
#include "scene_drive.h"

#define BATCH_DEFAULT "./scratch/agxgen/s3"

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

static void on_err(void *user, int err) { (void)user; (void)err; }

/* the shader table of this test: stand-in bytes -> the table name of the batch */
typedef struct names { uint64_t vs, ps; const char *vsn, *psn; agx_kmt *k; } names;

static const char *name_of(void *u, uint64_t key, int is_vertex)
{
    const names *n = (const names *)u;

    if (is_vertex && key == n->vs)
        return n->vsn;
    if (!is_vertex && key == n->ps)
        return n->psn;
    return NULL;
}

/* the data of an allocation of the fake kmt, by GPU VA (the vertex buffer's allocation is CPU visible) */
static agx_kmt_alloc g_vb;
static int read_vb(void *u, uint64_t va, size_t len, void *out)
{
    names *n = (names *)u;
    void *cpu = NULL;

    if (va < g_vb.gpu_va || va + len > g_vb.gpu_va + g_vb.size || agx_kmt_lock(n->k, &g_vb, &cpu) != 0 || !cpu)
        return -1;
    memcpy(out, (const uint8_t *)cpu + (va - g_vb.gpu_va), len);
    agx_kmt_unlock(n->k, &g_vb);
    return 0;
}

static const float tri_vertices[36] = {
    -0.800000011920929f, -0.800000011920929f, 0.5f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f,
    0.800000011920929f, -0.800000011920929f, 0.5f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f,
    0.0f, 0.800000011920929f, 0.5f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.5f, 0.0f, 0.0f, 0.0f,
};
static const agx_front_elem tri_layout[3] = {
    { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 0, 16, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 0, 32, AGX_DXGI_R32G32_FLOAT, 0, 0, 0 },
};

TEST(parity_s2_r6_both_own_through_the_template_generator)
{
    const char *batch = envp("AGXUMD_BATCH_DIR", BATCH_DEFAULT);
    const char *tp = envp("AGXUMD_TEMPLATE", "./scratch/agxgen/s2/s2_r6_both_own.rpl");
    const char *cp = envp("AGXUMD_SHCACHE", "build/shcache_tri.bin");
    char pack[1024], jpath[1024], why[400], msg[1200];
    const char *na = parity_unavailable(batch);
    size_t tl = 0, cl = 0, vl = 0, pl = 0, jlen = 0, blen = 0, clen = 0, jl = 0;
    uint8_t *tpl, *cache, *vs, *ps, *contA = NULL, *contB = NULL, *js_batch;
    char *json = NULL;
    agx_front_config fc;
    agx_front *front = NULL;
    agx_front_shader svs, sps;
    agx_kmt *k = NULL;
    agx_kmt_alloc rt;
    agx_kmt_ctx *ctx = NULL;
    agx_flist fl, *lists[1];
    int fl_live = 0;
    agx_target tgt;
    agx_vertex_buffer vbv;
    agx_front_pso_desc d;
    agx_pso_state pst;
    void *cpu = NULL;
    uint64_t fence = 0;
    const agx_fake_submit *cap;
    const agx_gen_result *res;
    agx_viewport vp = { 0, 0, 64, 64, 0.0f, 1.0f };
    float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    agx_scene *sc = malloc(sizeof *sc);
    names nm;
    agx_scene_json_ctx jc;
    struct r2b_head_hints hints;
    int rc;

    snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own.pack", batch);
    snprintf(jpath, sizeof jpath, "%s/s2_r6_both_own.scene.json", batch);
    tpl = slurp(tp, &tl);
    cache = slurp(cp, &cl);
    vs = slurp("data/bridge_tri.vs.hlsl", &vl);
    ps = slurp("data/bridge_tri.ps.hlsl", &pl);
    js_batch = slurp(jpath, &jl);
    if (na[0] || !tpl || !cache || !vs || !ps || !js_batch || access(pack, 4) != 0) {
        agx_skip(na[0] ? na : !tpl ? "template s2_r6_both_own.rpl not readable" : !cache ? "build/shcache_tri.bin absent (make shcache)" : !js_batch ? "batch scene JSON not readable" : "program pack not readable");
        goto done;
    }
    k = agx_kmt_fake_open();
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, AGX_GEN_TPL_RT_VA, 0x8000, AGX_ALLOC_KIND_TARGET, 0, NULL, &rt), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &g_vb), 0);
    CHECK_EQ(agx_kmt_lock(k, &g_vb, &cpu), 0);
    memcpy(cpu, tri_vertices, sizeof tri_vertices);
    agx_kmt_unlock(k, &g_vb);
    memset(&tgt, 0, sizeof tgt);
    tgt.gpu_va = rt.gpu_va; tgt.size_bytes = rt.size; tgt.width = tgt.height = 64; tgt.pitch_bytes = 256;
    tgt.format = AGX_FMT_RGBA8_UNORM; tgt.resource_id = 1; tgt.layout = AGX_LAYOUT_COMPRESSED; tgt.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM;
    memset(&fc, 0, sizeof fc);
    fc.tpl = tpl; fc.tpl_len = tl; fc.shc = cache; fc.shc_len = cl;
    front = agx_front_create(k, &fc);
    CHECK(front && agx_front_has_generator(front));
    CHECK_EQ(agx_front_shader_create(front, AGX_STAGE_VERTEX, vs, vl, &svs), 0);
    CHECK_EQ(agx_front_shader_create(front, AGX_STAGE_PIXEL, ps, pl, &sps), 0);
    memset(&d, 0, sizeof d);
    d.id = 1; d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 1; d.have_layout = 1; d.nelem = 3; d.elem = tri_layout; d.topology_type = 3;
    agx_front_default_state(&pst);
    pst.have_raster = 1; pst.cull_mode = 1;                      /* the application's rasterizer state: solid, no culling (the D3D12 default culls back faces) */
    d.state = &pst;
    CHECK_EQ(agx_front_pso_create(front, &d, &svs, &sps), 0);
    CHECK_EQ(agx_front_heap_register(front, &g_vb), 0);
    vbv.slot = 0; vbv.gpu_va = g_vb.gpu_va; vbv.size_bytes = sizeof tri_vertices; vbv.stride_bytes = 48;
    agx_flist_init(&fl, front, on_err, NULL);
    fl_live = 1;
    agx_flist_set_pipeline(&fl, 1);
    agx_flist_set_render_targets(&fl, 1, &tgt, 0);
    agx_flist_clear_rtv(&fl, &tgt, clear, 0);
    agx_flist_set_viewports(&fl, 1, &vp);
    agx_flist_set_topology(&fl, AGX_TOPO_TRIANGLELIST);
    agx_flist_set_vertex_buffers(&fl, 0, 1, &vbv);
    agx_flist_draw(&fl, 3, 1, 0, 0);
    agx_flist_barrier(&fl, 0, 0, 0);
    CHECK_EQ(agx_flist_close(&fl), 0);

    /* ---- A: ExecuteCommandLists through the generator of the day, the bridge container ---- */
    CHECK_EQ(agx_kmt_ctx_create(k, NULL, AGX_UMD_USC_EXEC_BASE, &ctx), 0);
    lists[0] = &fl;
    CHECK_EQ(agx_front_execute(front, ctx, lists, 1, &fence), 0);
    res = agx_gen_last(agx_front_gen(front));
    cap = agx_kmt_fake_submit_at(k, 0);
    CHECK(cap != NULL);
    if (!cap)
        goto done;
    {
        agx_submit_hdr h;
        agx_cmd_render rec0;
        uint8_t user0[AGX_USER_BLOCK_BYTES];

        agx_abi_copy(&h, cap->priv, sizeof h);
        agx_abi_copy(&rec0, cap->priv + sizeof h, sizeof rec0);
        agx_abi_copy(user0, cap->priv + sizeof h + sizeof rec0, sizeof user0);
        CHECK_EQ(bridge_emit(k, res, user0, cap->priv, cap->priv_size, &contA, &clen), 0);
        memset(&hints, 0, sizeof hints);
        hints.load_action = rec0.load_action;
        memcpy(hints.clear_rgba, rec0.clear_rgba, sizeof hints.clear_rgba);
        hints.state_va = rec0.state.va; hints.state_size = rec0.state.size;
        hints.shaders_va = rec0.shaders.va; hints.shaders_size = rec0.shaders.size;
    }

    /* ---- the scene of the front, written by C ---- */
    CHECK_EQ(agx_front_scene(front, &fl, 0, sc, why, sizeof why), 0);
    memset(&nm, 0, sizeof nm);
    nm.vs = svs.key; nm.ps = sps.key; nm.vsn = "vs_s2_r6_both_own"; nm.psn = "fs_s2_r6_both_own"; nm.k = k;
    memset(&jc, 0, sizeof jc);
    jc.name = "s2_r6_both_own"; jc.why = "s2 rung r6_both (own)"; jc.user = &nm; jc.read = read_vb; jc.shader_name = name_of;
    json = agx_scene_to_json(sc, &jc, &jlen, why, sizeof why);
    if (!json)
        printf("      scene json: %s\n", why);
    CHECK(json != NULL);
    if (!json)
        goto done;
    rc = parity_json_equal(json, jlen, jpath, msg, sizeof msg);
    if (rc)
        printf("      scene JSON differs from the batch's: %s\n", msg);
    CHECK_EQ(rc, 0);

    /* ---- B: python through the pack, rpl2bridge ---- */
    rc = parity_build_b(json, jlen, pack, batch, &hints, &contB, &blen, msg, sizeof msg);
    if (rc)
        printf("      %s\n", msg);
    CHECK_EQ(rc, 0);
    if (contB) {
        rc = parity_compare(contA, clen, contB, blen, msg, sizeof msg);
        if (rc)
            printf("      PARITY: %s\n", msg);
        CHECK_EQ(rc, 0);
        {
            char crc[10];

            bridge_crc_sidecar(contA, clen, crc);
            CHECK_MEM(crc, "10a6cd13\n", 9);          /* the existing ub_tri0 */
        }
    }
done:
    if (fl_live)
        agx_flist_free(&fl);
    if (front) {
        agx_front_shader_free(&svs);
        agx_front_shader_free(&sps);
        agx_front_destroy(front);
    }
    if (ctx)
        agx_kmt_ctx_destroy(k, ctx);
    if (k)
        agx_kmt_close(k);
    free(tpl); free(cache); free(vs); free(ps); free(js_batch); free(contA); free(contB); free(json); free(sc);
}

TEST(parity_compare_names_the_first_difference)
{
    uint8_t a[0x100], b[0x100];
    char msg[400];

    memset(a, 0, sizeof a);
    memset(b, 0, sizeof b);
    memcpy(a, "AGXRPL01", 8);
    memcpy(b, "AGXRPL01", 8);
    CHECK_EQ(parity_compare(a, sizeof a, b, sizeof b, msg, sizeof msg), 0);
    b[0x0c] = 1;                                       /* flags */
    CHECK_EQ(parity_compare(a, sizeof a, b, sizeof b, msg, sizeof msg), 1);
    CHECK(strstr(msg, "0xc") != NULL && strstr(msg, "flags") != NULL);
    CHECK_EQ(parity_compare(a, sizeof a, b, 0x80, msg, sizeof msg), 1);       /* length differs */
}

/* the writer against every batch scene the front captures (the textured rungs included: every uploaded mip level is checked against the rule) */
TEST(scene_json_of_the_front_capture_equals_the_batch_scene_for_every_rung)
{
    const char *batch = envp("AGXUMD_BATCH_DIR", BATCH_DEFAULT);
    const char *na = parity_unavailable(batch);
    uint32_t i, checked = 0;

    if (na[0]) {
        agx_skip(na);
        return;
    }
    for (i = 0; i < S3_NSCENES; i++) {
        const s3_scene_def *def = &s3_scenes[i];
        sd_fixture fx;
        agx_front_config fc;
        agx_scene_json_ctx jc;
        char path[1024], why[400], msg[1200];
        char *json;
        size_t jlen = 0;
        int rc;

        memset(&fc, 0, sizeof fc);
        rc = sd_open(&fx, def, &fc, 0x10000080000ull, 0x10000090000ull);
        if (rc)
            printf("      %s: %s\n", def->name, fx.why);
        CHECK_EQ(rc, 0);
        if (rc == 0) {
            sd_json_ctx(&fx, &jc);
            json = agx_scene_to_json(fx.sc, &jc, &jlen, why, sizeof why);
            if (!json)
                printf("      %s: %s\n", def->name, why);
            CHECK(json != NULL);
            if (json) {
                snprintf(path, sizeof path, "%s/%s.scene.json", batch, def->name);
                rc = parity_json_equal(json, jlen, path, msg, sizeof msg);
                if (rc)
                    printf("      %s: %s\n", def->name, msg);
                CHECK_EQ(rc, 0);
                checked++;
                free(json);
            }
        }
        sd_close(&fx);
    }
    CHECK_EQ(checked, 11);
}

TEST(scene_json_refuses_what_the_format_cannot_carry_with_a_reason)
{
    sd_fixture fx;
    agx_front_config fc;
    agx_scene_json_ctx jc;
    char why[400];
    size_t jl;
    agx_scene *s;
    char *j;

    memset(&fc, 0, sizeof fc);
    CHECK_EQ(sd_open(&fx, &s3_scenes[1], &fc, 0x10000080000ull, 0), 0);
    sd_json_ctx(&fx, &jc);
    s = fx.sc;
    s->rt[0].load_action = AGX_SCENE_LOAD;
    j = agx_scene_to_json(s, &jc, &jl, why, sizeof why);
    CHECK(j == NULL && strstr(why, "loaded") != NULL);
    s->rt[0].load_action = AGX_SCENE_CLEAR;
    s->pipes[0].state.have_blend = 1;
    s->pipes[0].state.blend[0].enable = 1;
    j = agx_scene_to_json(s, &jc, &jl, why, sizeof why);
    CHECK(j == NULL && strstr(why, "blending") != NULL);
    s->pipes[0].state.have_blend = 0;
    s->draws[1].vb[0].gpu_va += 0x100;
    j = agx_scene_to_json(s, &jc, &jl, why, sizeof why);
    CHECK(j == NULL && strstr(why, "another vertex buffer") != NULL);
    s->draws[1].vb[0].gpu_va -= 0x100;
    s->draws[0].viewport.w = 32.0f;
    j = agx_scene_to_json(s, &jc, &jl, why, sizeof why);
    CHECK(j == NULL && strstr(why, "another viewport") != NULL);
    s->draws[0].viewport.w = 64.0f;
    s->draws[0].first = 5;
    j = agx_scene_to_json(s, &jc, &jl, why, sizeof why);
    CHECK(j == NULL && strstr(why, "outside the vertex buffer") != NULL);
    sd_close(&fx);
}
