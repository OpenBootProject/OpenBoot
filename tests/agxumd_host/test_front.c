// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of the portable DDI layer (agxumd_front.[ch]): shader registration by hash, pipeline checks, state capture, the refusals, ExecuteCommandLists.
 * The recording / refusal tests need no template (a front without blobs records and refuses the same way); the tests that register shaders and pipelines need the
 * template and the shader cache of the bridge test and SKIP, visibly, without them (AGXUMD_TEMPLATE, build/shcache_tri.bin: make shcache). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "agx_test.h"
#include "agxumd_front.h"
#include "agx_fbc.h"
#include "agxumd_gg.h"
#include "agxumd_kmt_fake.h"

static char g_log[16384];
static int g_errs, g_last_err;

static void cap_log(void *user, const char *line)
{
    size_t n = strlen(g_log);

    (void)user;
    snprintf(g_log + n, sizeof g_log - n, "%s\n", line);
}

static void cap_err(void *user, int err)
{
    (void)user;
    g_errs++;
    g_last_err = err;
}

static void reset_capture(void)
{
    g_log[0] = 0;
    g_errs = 0;
    g_last_err = 0;
}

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

typedef struct fx {
    agx_kmt *k;
    agx_front *front;
    uint8_t *tpl, *cache, *vs, *ps;
    size_t tl, cl, vl, pl;
    int real;                      /* the real template and cache are loaded */
} fx;

static void fx_open(fx *f, int want_real)
{
    agx_front_config fc;

    memset(f, 0, sizeof *f);
    f->k = agx_kmt_fake_open();
    memset(&fc, 0, sizeof fc);
    fc.log = cap_log;
    if (want_real) {
        f->tpl = slurp(envp("AGXUMD_TEMPLATE", "./scratch/agxgen/s2/s2_r6_both_own.rpl"), &f->tl);
        f->cache = slurp(envp("AGXUMD_SHCACHE", "build/shcache_tri.bin"), &f->cl);
        f->vs = slurp("data/bridge_tri.vs.hlsl", &f->vl);
        f->ps = slurp("data/bridge_tri.ps.hlsl", &f->pl);
        f->real = f->tpl && f->cache && f->vs && f->ps;
        if (f->real) {
            fc.tpl = f->tpl; fc.tpl_len = f->tl; fc.shc = f->cache; fc.shc_len = f->cl;
        }
    }
    f->front = agx_front_create(f->k, &fc);
}

static void fx_close(fx *f)
{
    agx_front_destroy(f->front);
    agx_kmt_close(f->k);
    free(f->tpl); free(f->cache); free(f->vs); free(f->ps);
}

static agx_target good_target(uint64_t va)
{
    agx_target t;

    memset(&t, 0, sizeof t);
    t.gpu_va = va; t.size_bytes = 0x8000; t.width = t.height = 64; t.pitch_bytes = 256;
    t.format = AGX_FMT_RGBA8_UNORM; t.resource_id = 1; t.layout = AGX_LAYOUT_COMPRESSED;
    return t;
}

static const float k_clear[4] = { 0, 0, 0, 1 };

/* sets up a list with the state of the first triangle; the caller adds the draw */
static void list_state(agx_flist *l, const agx_target *t, uint32_t stride)
{
    agx_viewport vp = { 0, 0, 64, 64, 0.0f, 1.0f };
    agx_vertex_buffer vb = { 0, 0x100000, 144, 0 };

    vb.stride_bytes = stride;
    agx_flist_set_pipeline(l, 1);
    agx_flist_set_render_targets(l, 1, t, 0);
    agx_flist_clear_rtv(l, t, k_clear, 0);
    agx_flist_set_viewports(l, 1, &vp);
    agx_flist_set_topology(l, AGX_TOPO_TRIANGLELIST);
    agx_flist_set_vertex_buffers(l, 0, 1, &vb);
}

TEST(front_without_blobs_says_so_and_fails_every_shader_with_the_hash)
{
    fx f;
    agx_front_shader s;
    static const char text[] = "float4 main() : SV_Target { return 0; }";
    char want[64];
    uint8_t junk[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };

    reset_capture();
    fx_open(&f, 0);
    CHECK(f.front != NULL);
    CHECK(!agx_front_has_generator(f.front));
    CHECK(strstr(g_log, "AGX UNRESOLVED(blob-source)") != NULL);
    reset_capture();
    CHECK_EQ(agx_front_shader_create(f.front, AGX_STAGE_PIXEL, text, sizeof text - 1, &s), AGX_FRONT_E_SHADER_UNKNOWN);
    CHECK(s.code == NULL);
    snprintf(want, sizeof want, "hash 0x%016llx", (unsigned long long)agx_shader_key(text, sizeof text - 1));
    CHECK(strstr(g_log, want) != NULL);                                  /* the log line names the hash, for the offline tool */
    CHECK(strstr(g_log, "agxumd_shcache.py") != NULL);
    reset_capture();
    CHECK_EQ(agx_front_shader_create(f.front, AGX_STAGE_VERTEX, junk, 0, &s), AGX_FRONT_E_BYTES);   /* the runtime gave no length and the bytes declare none */
    CHECK_EQ(agx_front_shader_create(f.front, AGX_STAGE_VERTEX, NULL, 4, &s), AGX_FRONT_E_ARG);
    fx_close(&f);
}

/* P9HANG.md: AGXUMD_SHADERDUMP=<dir> keeps the bytes of every shader once per hash (<dir>/<hash>.<vs|ps>.dxil): the hang's pipeline can then be compiled off the machine */
TEST(front_shader_dump_writes_each_hash_once)
{
    fx f;
    agx_front_shader s;
    static const char text[] = "float4 main() : SV_Target { return 1; }";
    char dir[] = "/tmp/agxumd_shdump_XXXXXX", path[128], want[320];
    uint8_t back[sizeof text];
    FILE *rf;
    size_t n;

    CHECK(mkdtemp(dir) != NULL);
    setenv("AGXUMD_SHADERDUMP", dir, 1);
    reset_capture();
    fx_open(&f, 0);
    reset_capture();
    CHECK_EQ(agx_front_shader_create(f.front, AGX_STAGE_PIXEL, text, sizeof text - 1, &s), AGX_FRONT_E_SHADER_UNKNOWN);   /* dumped before the cache lookup refuses it */
    snprintf(path, sizeof path, "%s/%016llx.ps.dxil", dir, (unsigned long long)agx_shader_key(text, sizeof text - 1));
    snprintf(want, sizeof want, "dumped to %s (%zu bytes)", path, sizeof text - 1);
    CHECK(strstr(g_log, want) != NULL);
    rf = fopen(path, "rb");
    CHECK(rf != NULL);
    n = rf ? fread(back, 1, sizeof back, rf) : 0;
    if (rf)
        fclose(rf);
    CHECK_EQ(n, sizeof text - 1);
    CHECK_MEM(back, text, sizeof text - 1);
    reset_capture();
    CHECK_EQ(agx_front_shader_create(f.front, AGX_STAGE_PIXEL, text, sizeof text - 1, &s), AGX_FRONT_E_SHADER_UNKNOWN);
    CHECK(strstr(g_log, "dumped to") == NULL);                           /* the second pipeline with the same shader does not write again */
    fx_close(&f);
    unsetenv("AGXUMD_SHADERDUMP");
    remove(path);
    rmdir(dir);
}

/* forward: defined with the Execute-time helpers below */
static void front_without_generator_body(void);

TEST(front_without_generator_does_not_submit_and_reports_it)
{
    front_without_generator_body();
}

TEST(front_records_the_template_triangle_without_complaint)
{
    fx f;
    agx_flist l;
    agx_target t = good_target(0x100000000ull);
    agx_ir_pass p;

    fx_open(&f, 0);
    agx_flist_init(&l, f.front, cap_err, NULL);
    reset_capture();
    list_state(&l, &t, 48);
    agx_flist_draw(&l, 3, 1, 0, 0);
    agx_flist_barrier(&l, 0, 0, 0);
    CHECK_EQ(agx_flist_close(&l), 0);
    CHECK_EQ(g_errs, 0);
    CHECK_EQ(l.refused, 0);
    CHECK_EQ(g_log[0], 0);
    CHECK_EQ(agx_cl_pass_count(&l.cl), 1);
    CHECK_EQ(agx_cl_get_pass(&l.cl, 0, &p), 0);
    CHECK_EQ(p.draw_count, 1);                                           /* the state in force at the draw reached the IR */
    CHECK(p.has_pipeline && p.pipeline.pso_id == 1);
    CHECK(p.has_viewport && p.viewport.w == 64.0f);
    CHECK(p.has_vb && p.vb.stride_bytes == 48 && p.vb.slot == 0);
    CHECK(p.has_topology && p.topology == AGX_TOPO_TRIANGLELIST);
    CHECK_EQ(p.load_action, AGX_LOAD_CLEAR);
    CHECK_EQ(p.target.layout, AGX_LAYOUT_COMPRESSED);
    agx_flist_free(&l);
    fx_close(&f);
}

/* ---- helpers for the Execute-time refusals ---- */
typedef struct xfx {
    fx f;
    agx_kmt_ctx *ctx;
    agx_front_shader vs, ps;
} xfx;

static void xfx_open(xfx *x)
{
    fx_open(&x->f, 0);
    CHECK_EQ(agx_kmt_ctx_create(x->f.k, NULL, AGX_UMD_USC_EXEC_BASE, &x->ctx), 0);
    memset(&x->vs, 0, sizeof x->vs);
    memset(&x->ps, 0, sizeof x->ps);
    x->vs.code = (uint8_t *)malloc(8); x->vs.size = 8; x->vs.key = 0x1111;
    x->ps.code = (uint8_t *)malloc(8); x->ps.size = 8; x->ps.key = 0x2222;
    memset(x->vs.code, 0, 8); memset(x->ps.code, 0, 8);
}

static void xfx_close(xfx *x)
{
    free(x->vs.code); free(x->ps.code);
    agx_kmt_ctx_destroy(x->f.k, x->ctx);
    fx_close(&x->f);
}

static const agx_front_elem k_tri_elems[3] = {
    { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 0, 16, AGX_DXGI_R32G32B32A32_FLOAT, 0, 1, 0 }, { 0, 32, AGX_DXGI_R32G32_FLOAT, 0, 2, 0 },
};

/* registers a pipeline the way CreatePipelineState does; without blobs there is no generator, so the pipeline is kept and carries the reason "no generator" */
static int xfx_pso(xfx *x, uint32_t id, const agx_pso_state *st)
{
    agx_front_pso_desc d;

    memset(&d, 0, sizeof d);
    d.id = id; d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 1; d.have_layout = 1; d.nelem = 3; d.elem = k_tri_elems;
    d.state = st;
    return agx_front_pso_create(x->f.front, &d, &x->vs, &x->ps);
}

/* one refusal at Execute: the list was not submitted, the error callback ran once with NOTIMPL, a log line names the cause */
#define EXPECT_V0(dropped, word)                                                     \
    do {                                                                              \
        CHECK_EQ((dropped), 1);                                                       \
        CHECK_EQ(g_errs, 1);                                                          \
        CHECK_EQ(g_last_err, AGX_FRONT_ERR_NOTIMPL | AGX_FRONT_ERR_EXEC);                                \
        CHECK(strstr(g_log, word) != NULL);                                           \
        CHECK(strstr(g_log, "command list refused") != NULL);                         \
    } while (0)

TEST(front_refuses_at_recording_only_what_cannot_be_captured)
{
    fx f;
    agx_flist l;
    agx_target good = good_target(0x100000000ull);
    agx_viewport vps[2] = { { 0, 0, 64, 64, 0, 1 }, { 0, 0, 32, 32, 0, 1 } };
    agx_rect rc[2] = { { 0, 0, 64, 64 }, { 0, 0, 8, 8 } };
    agx_vertex_buffer vb[2] = { { 0, 0x100000, 144, 48 }, { 0, 0x100000, 144, 48 } };

    fx_open(&f, 0);
    agx_flist_init(&l, f.front, cap_err, NULL);
    reset_capture();
    agx_flist_set_topology(&l, -1);                                      /* fans, lines, points, adjacency, patches */
    CHECK_EQ(l.refused, 1); CHECK_EQ(g_last_err, AGX_FRONT_ERR_NOTIMPL); CHECK(strstr(g_log, "topology") != NULL); CHECK(strstr(g_log, "command list refused") != NULL);
    agx_flist_free(&l);
    agx_flist_init(&l, f.front, cap_err, NULL);
    reset_capture();
    agx_flist_set_viewports(&l, 2, vps);
    CHECK_EQ(l.refused, 0);                                              /* slots 1.. are unreachable without a geometry shader: D3D11On12 fills them with defaults, accepted */
    agx_flist_free(&l);
    agx_flist_init(&l, f.front, cap_err, NULL);
    reset_capture();
    agx_flist_set_scissors(&l, 2, rc);
    CHECK_EQ(l.refused, 0);
    agx_flist_free(&l);
    agx_flist_init(&l, f.front, cap_err, NULL);
    reset_capture();
    agx_flist_clear_rtv(&l, &good, k_clear, 1);
    CHECK_EQ(l.refused, 1); CHECK(strstr(g_log, "rectangles") != NULL);
    agx_flist_free(&l);
    agx_flist_init(&l, f.front, cap_err, NULL);
    reset_capture();
    agx_flist_clear_dsv(&l, &good, AGX_CLEAR_DEPTH, 1.0f, 0, 3);
    CHECK_EQ(l.refused, 1); CHECK(strstr(g_log, "rectangles") != NULL);
    agx_flist_free(&l);
    agx_flist_init(&l, f.front, cap_err, NULL);
    reset_capture();
    agx_flist_set_index_buffer(&l, 0x1000, 64, 56 /* R16_UNORM */);
    CHECK_EQ(l.refused, 1); CHECK(strstr(g_log, "index buffer format 56") != NULL);
    CHECK(!l.cl.have_ib);
    agx_flist_free(&l);
    agx_flist_init(&l, f.front, cap_err, NULL);
    reset_capture();
    agx_flist_set_vertex_buffers(&l, 15, 2, vb);                        /* slot 16 does not exist */
    CHECK_EQ(l.refused, 1); CHECK(strstr(g_log, "slot 16") != NULL);
    CHECK((l.cl.vb_have & 0x8000u) != 0);                                /* slot 15 was captured */
    agx_flist_free(&l);
    agx_flist_init(&l, f.front, cap_err, NULL);
    reset_capture();
    { agx_target many[9]; for (int i = 0; i < 9; i++) many[i] = good; agx_flist_set_render_targets(&l, 9, many, NULL); }
    CHECK_EQ(l.refused, 1); CHECK_EQ(g_last_err, AGX_FRONT_ERR_INVALIDARG); CHECK(strstr(g_log, "9 render targets") != NULL);
    agx_flist_free(&l);
    /* a clear of the depth target with no flag, a draw with nothing bound: errors of the IR */
    agx_flist_init(&l, f.front, cap_err, NULL);
    reset_capture();
    agx_flist_clear_dsv(&l, &good, 0, 1.0f, 0, 0);
    CHECK_EQ(g_last_err, AGX_FRONT_ERR_FAIL);
    agx_flist_free(&l);
    fx_close(&f);
}

TEST(front_does_not_submit_a_refused_list_and_reset_forgets_the_refusal)
{
    fx f;
    agx_flist l, *lists[1];
    agx_kmt_ctx *ctx = NULL;

    fx_open(&f, 0);
    CHECK_EQ(agx_kmt_ctx_create(f.k, NULL, AGX_UMD_USC_EXEC_BASE, &ctx), 0);
    agx_flist_init(&l, f.front, cap_err, NULL);
    agx_flist_set_topology(&l, -1);                                      /* fans, lines, points: refused at recording */
    agx_flist_close(&l);
    CHECK_EQ(l.refused, 1);
    reset_capture();
    lists[0] = &l;
    CHECK_EQ(agx_front_execute(f.front, ctx, lists, 1, NULL), 1);
    CHECK(strstr(g_log, "refused while recording") != NULL);
    CHECK_EQ(agx_kmt_fake_submit_count(f.k), 0);
    agx_flist_reset(&l);
    CHECK_EQ(l.refused, 0);
    CHECK_EQ(l.cl.count, 0);
    agx_flist_free(&l);
    agx_kmt_ctx_destroy(f.k, ctx);
    fx_close(&f);
}

TEST(front_texture_layout_rule)
{
    uint32_t layout;
    uint64_t bytes;

    agx_front_texture_layout(64, 64, 1, 0x4000, &layout, &bytes);
    CHECK_EQ(layout, AGX_LAYOUT_COMPRESSED);
    CHECK_EQ(bytes, 0x8000);                                             /* data plane + tag plane of the template */
    agx_front_texture_layout(64, 64, 0, 0x4000, &layout, &bytes);        /* not a render target: unchanged */
    CHECK_EQ(layout, AGX_LAYOUT_LINEAR);
    CHECK_EQ(bytes, 0x4000);
    agx_front_texture_layout(128, 128, 1, 0x10000, &layout, &bytes);     /* any size (agx-rtsize): the generator's compressed target, data 0x10000 + tag 0x80 = allocation 0x14000 */
    CHECK_EQ(layout, AGX_LAYOUT_COMPRESSED);
    CHECK_EQ(bytes, 0x14000);
    agx_front_texture_layout_ex(1920, 1080, AGX_DXGI_R8_UNORM, 1, 0x1000, &layout, &bytes);   /* r8: 128 x 128 tiles, 15 x 9 of them */
    CHECK_EQ(layout, AGX_LAYOUT_COMPRESSED);
    CHECK_EQ(bytes, 0x23c000);                                           /* py formats.rt_layout: data 0x21c000, tag 0x20000 */
    agx_front_texture_layout_ex(100, 100, AGX_DXGI_D32_FLOAT, 1, 0x8000, &layout, &bytes);    /* not one of the six formats: unchanged */
    CHECK_EQ(layout, AGX_LAYOUT_LINEAR);
    CHECK_EQ(bytes, 0x8000);
}

TEST(front_pipeline_and_shader_registration_by_hash)
{
    fx f;
    agx_front_shader vs, ps, bad;
    agx_front_pso_desc d;
    static const agx_front_elem ok2[2] = { { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 0, 16, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 } };
    static const agx_front_elem other_fmt[2] = { { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 0, 16, AGX_DXGI_R32G32_FLOAT, 0, 0, 0 } };
    static const agx_front_elem slot1[2] = { { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 1, 16, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 } };
    static const agx_front_elem inst[2] = { { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 0, 16, AGX_DXGI_R32G32B32A32_FLOAT, 1, 0, 0 } };
    static const agx_front_elem dup[2] = { { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 } };
    static const agx_front_elem one[1] = { { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 } };
    uint8_t *mod;
    char want[64];

    fx_open(&f, 1);
    if (!f.real) {
        agx_skip("template or shader cache absent (see bridge_triangle_host_to_container)");
        fx_close(&f);
        return;
    }
    CHECK(agx_front_has_generator(f.front));
    reset_capture();
    CHECK_EQ(agx_front_shader_create(f.front, AGX_STAGE_VERTEX, f.vs, f.vl, &vs), 0);
    CHECK_EQ(agx_front_shader_create(f.front, AGX_STAGE_PIXEL, f.ps, f.pl, &ps), 0);
    CHECK_EQ(vs.key, agx_shader_key(f.vs, f.vl));
    CHECK_EQ(ps.size, f.pl);
    CHECK_MEM(ps.code, f.ps, f.pl);                                      /* the bytes are kept for the pipeline */
    /* the same bytes under the other stage are not in the cache */
    reset_capture();
    CHECK_EQ(agx_front_shader_create(f.front, AGX_STAGE_PIXEL, f.vs, f.vl, &bad), AGX_FRONT_E_SHADER_UNKNOWN);
    snprintf(want, sizeof want, "pixel shader hash 0x%016llx", (unsigned long long)vs.key);
    CHECK(strstr(g_log, want) != NULL);
    /* one changed byte: another hash, a miss that names it */
    mod = malloc(f.pl + 1);
    memcpy(mod, f.ps, f.pl);
    mod[f.pl] = ' ';
    reset_capture();
    CHECK_EQ(agx_front_shader_create(f.front, AGX_STAGE_PIXEL, mod, f.pl + 1, &bad), AGX_FRONT_E_SHADER_UNKNOWN);
    snprintf(want, sizeof want, "hash 0x%016llx", (unsigned long long)agx_shader_key(mod, f.pl + 1));
    CHECK(strstr(g_log, want) != NULL);
    free(mod);

    memset(&d, 0, sizeof d);
    d.id = 1; d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 1; d.have_layout = 1; d.nelem = 2; d.elem = ok2;
    CHECK_EQ(agx_front_pso_create(f.front, &d, &vs, &ps), 0);            /* position + colour only is accepted */
    d.nelem = 3;
    d.elem = (const agx_front_elem[3]){ ok2[0], ok2[1], { 0, 32, AGX_DXGI_R32G32_FLOAT, 0, 0, 0 } };
    CHECK_EQ(agx_front_pso_create(f.front, &d, &vs, &ps), 0);
    CHECK_EQ(agx_front_pso_create(f.front, &d, &vs, NULL), AGX_FRONT_E_ARG);
    d.id = 0;
    CHECK_EQ(agx_front_pso_create(f.front, &d, &vs, &ps), AGX_FRONT_E_ARG);
    d.id = 1;

    /* every pipeline the template cannot draw is KEPT (the whole description is captured) and carries the reason, which is refused when a list draws with it */
    CHECK(strcmp(agx_front_pso_v0_reason(f.front, 1), "") == 0);          /* the first triangle's pipeline: v0 draws it */
    d.num_rt = 2; d.elem = ok2; d.nelem = 2;
    reset_capture();
    CHECK_EQ(agx_front_pso_create(f.front, &d, &vs, &ps), 0);
    CHECK(strstr(agx_front_pso_v0_reason(f.front, 1), "one R8G8B8A8_UNORM target") != NULL);
    CHECK(strstr(g_log, "one R8G8B8A8_UNORM target") != NULL);
    d.num_rt = 1; d.rtv_format = 2;
    CHECK_EQ(agx_front_pso_create(f.front, &d, &vs, &ps), 0);
    CHECK(strstr(agx_front_pso_v0_reason(f.front, 1), "R8G8B8A8_UNORM") != NULL);
    d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 0;
    CHECK_EQ(agx_front_pso_create(f.front, &d, &vs, &ps), 0);
    CHECK(strstr(agx_front_pso_v0_reason(f.front, 1), "triangles only") != NULL);
    d.topology_is_triangle = 1;
    {
        const agx_front_elem *bad_layouts[5] = { other_fmt, slot1, inst, dup, one };
        uint32_t counts[5] = { 2, 2, 2, 2, 1 };

        for (int i = 0; i < 5; i++) {
            d.elem = bad_layouts[i]; d.nelem = counts[i];
            CHECK_EQ(agx_front_pso_create(f.front, &d, &vs, &ps), 0);
            CHECK(agx_front_pso_v0_reason(f.front, 1)[0] != 0);
        }
    }
    d.have_layout = 0;
    CHECK_EQ(agx_front_pso_create(f.front, &d, &vs, &ps), 0);
    CHECK(agx_front_pso_v0_reason(f.front, 1)[0] != 0);
    CHECK_EQ(agx_front_pso_v0_reason(f.front, 77) == NULL, 1);            /* unknown id */
    agx_front_pso_destroy(f.front, 1);
    CHECK(agx_front_pso_find(f.front, 1) == NULL);
    agx_front_shader_free(&vs);
    agx_front_shader_free(&ps);
    fx_close(&f);
}

TEST(front_heap_registration_for_vertex_data)
{
    fx f;
    agx_kmt_alloc nv, *a;

    fx_open(&f, 1);
    if (!f.real) {
        agx_skip("template or shader cache absent (see bridge_triangle_host_to_container)");
        fx_close(&f);
        return;
    }
    CHECK_EQ(agx_kmt_alloc_buffer(f.k, 0x4000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &nv), 0);
    CHECK_EQ(agx_front_heap_register(f.front, &nv), AGX_FRONT_E_ARG);    /* not CPU visible: nothing to read vertices from */
    /* 146: the table grows on demand (the old fixed 32 was exceeded by a D3D11 workload: chunks, textures, staging); AGX_GEN_MAX_BUFS is only a sanity bound.  Synthetic entries: registration
       looks at the handle and the CPU-visible flag only */
    a = (agx_kmt_alloc *)calloc(AGX_GEN_MAX_BUFS + 1, sizeof *a);
    CHECK(a != NULL);
    for (uint32_t i = 0; i < AGX_GEN_MAX_BUFS + 1; i++) {
        a[i].handle = 0x70000000ull + i;
        a[i].gpu_va = 0x5000000000ull + (uint64_t)i * 0x10000;
        a[i].size = 0x4000;
        a[i].flags = AGX_KMT_ALLOC_CPU_VISIBLE;
    }
    for (uint32_t i = 0; i < AGX_GEN_MAX_BUFS; i++)
        CHECK_EQ(agx_front_heap_register(f.front, &a[i]), 0);
    reset_capture();
    CHECK_EQ(agx_front_heap_register(f.front, &a[AGX_GEN_MAX_BUFS]), AGX_FRONT_E_NOMEM);
    CHECK(strstr(g_log, "not registered") != NULL);
    agx_front_heap_unregister(f.front, a[3].handle);                     /* a freed heap makes room */
    CHECK_EQ(agx_front_heap_register(f.front, &a[AGX_GEN_MAX_BUFS]), 0);
    for (uint32_t i = 0; i <= AGX_GEN_MAX_BUFS; i++)
        agx_front_heap_unregister(f.front, a[i].handle);
    free(a);
    fx_close(&f);
}

static void front_without_generator_body(void)
{
    xfx x;
    agx_flist l, *lists[1];
    agx_target t = good_target(0x100000000ull);
    uint64_t fence = 7;

    xfx_open(&x);
    CHECK_EQ(xfx_pso(&x, 1, NULL), 0);
    agx_flist_init(&l, x.f.front, cap_err, NULL);
    list_state(&l, &t, 48);
    agx_flist_draw(&l, 3, 1, 0, 0);
    agx_flist_close(&l);
    reset_capture();
    lists[0] = &l;
    CHECK_EQ(agx_front_execute(x.f.front, x.ctx, lists, 1, &fence), 1);
    CHECK_EQ(g_errs, 1);
    CHECK_EQ(g_last_err, AGX_FRONT_ERR_NOTIMPL | AGX_FRONT_ERR_EXEC);
    CHECK(strstr(g_log, "no generator") != NULL);
    CHECK_EQ(fence, 7);                                                  /* untouched */
    CHECK_EQ(agx_kmt_fake_submit_count(x.f.k), 0);
    agx_flist_free(&l);
    xfx_close(&x);
}

/* TDRDEV: a device whose lists were refused (the D3D12 runtime removes it) leaves nothing behind: a new device on the same adapter, in the same process (the old one still alive, or destroyed)
 * and again after that, records and refuses exactly the same way, and the viewport / scissor change that used to refuse the whole list is a second pass now. */
static void tdr_record_two_viewports(agx_flist *l, const agx_target *t)
{
    agx_viewport v0 = { 0, 0, 64, 64, 0.0f, 1.0f }, v1 = { 8, 8, 32, 32, 0.0f, 1.0f };

    list_state(l, t, 48);
    agx_flist_draw(l, 3, 1, 0, 0);
    agx_flist_set_viewports(l, 1, &v1);
    agx_flist_draw(l, 3, 1, 0, 0);
    agx_flist_set_viewports(l, 1, &v0);
    agx_flist_draw(l, 3, 1, 0, 0);
    agx_flist_barrier(l, 0, 0, 0);
}

TEST(tdrdev_a_new_device_after_a_removed_one_works_in_the_same_process_and_after_a_destroy)
{
    fx a, b, c;
    agx_flist la, lb, lc, lr;
    agx_kmt_ctx *ctx = NULL;
    agx_target t = good_target(0x100000000ull);

    fx_open(&a, 0);
    CHECK_EQ(agx_kmt_ctx_create(a.k, NULL, AGX_UMD_USC_EXEC_BASE, &ctx), 0);
    agx_flist_init(&lr, a.front, cap_err, NULL);
    agx_flist_set_topology(&lr, -1);                                    /* a refused list: the runtime removes device a */
    agx_flist_close(&lr);
    CHECK_EQ(lr.refused, 1);
    agx_flist_init(&la, a.front, cap_err, NULL);
    tdr_record_two_viewports(&la, &t);
    CHECK_EQ(agx_flist_close(&la), 0);
    CHECK_EQ(agx_cl_pass_count(&la.cl), 3u);                            /* three viewports in a row: three passes, none refused for it */
    fx_open(&b, 0);                                                      /* the new device while the removed one is alive */
    agx_flist_init(&lb, b.front, cap_err, NULL);
    reset_capture();
    tdr_record_two_viewports(&lb, &t);
    CHECK_EQ(agx_flist_close(&lb), 0);
    CHECK_EQ(lb.refused, 0);
    CHECK_EQ(g_errs, 0);
    CHECK_EQ(agx_cl_pass_count(&lb.cl), 3u);
    agx_flist_free(&lr); agx_flist_free(&la); agx_kmt_ctx_destroy(a.k, ctx);
    fx_close(&a);                                                        /* the removed device is destroyed ... */
    fx_open(&c, 0);                                                      /* ... and the next one (a new process opens the adapter the same way) */
    agx_flist_init(&lc, c.front, cap_err, NULL);
    tdr_record_two_viewports(&lc, &t);
    CHECK_EQ(agx_flist_close(&lc), 0);
    CHECK_EQ(lc.refused, 0);
    CHECK_EQ(agx_cl_pass_count(&lc.cl), 3u);
    agx_flist_free(&lb); agx_flist_free(&lc);
    fx_close(&b);
    fx_close(&c);
}

/* UPFAST (NV12UP): the fast plain encoder gives exactly the bytes of agx_fbc_encode_plain, for every format and sizes on and off the tile grid (also smaller than one tile) */
TEST(upfast_plain_encoder_is_byte_equal_to_the_reference_for_every_format_and_shape)
{
    static const uint32_t sz[][2] = { {1,1}, {2,3}, {15,16}, {16,16}, {17,5}, {31,33}, {64,64}, {100,40}, {130,66}, {33,300}, {257,129}, {640,360}, {1920,1090} };
    unsigned checked = 0;

    for (unsigned fmt = 0; fmt < AGX_FBC_NFMT; fmt++)
        for (unsigned k = 0; k < sizeof sz / sizeof sz[0]; k++) {
            struct agx_fbc_surf s;
            size_t n, i;
            uint8_t *img, *a, *b;

            if (agx_fbc_layout(&s, sz[k][0], sz[k][1], fmt, 1, 0) != AGX_OK)
                continue;
            n = (size_t)sz[k][0] * sz[k][1] * s.bpp;
            img = (uint8_t *)malloc(n); a = (uint8_t *)malloc(s.data_bytes); b = (uint8_t *)malloc(s.data_bytes);
            for (i = 0; i < n; i++)
                img[i] = (uint8_t)(i * 131u + (i >> 7) + fmt);
            memset(a, 0xaa, s.data_bytes); memset(b, 0x55, s.data_bytes);
            CHECK_EQ(agx_fbc_encode_plain(&s, img, n, a, s.data_bytes), AGX_OK);
            CHECK_EQ(agx_front_plain_put_test(&s, img, n, b), 0);
            CHECK(memcmp(a, b, s.data_bytes) == 0);
            checked++;
            free(img); free(a); free(b);
        }
    CHECK(checked > 40);
}
