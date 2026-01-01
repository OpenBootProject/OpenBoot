// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of INTEGRATION.md 102 (D3D11-PATH D.23): the D3D12 DDIs that were fatal stubs, at the portable layer (agxumd_front.c / agxumd_cmd.c) over the kmt fake:
 * ClearUnorderedAccessView* (value packing, buffer / linear texture / compressed target fills), WriteBufferImmediate, the CPU-work order against dispatches, ExecuteIndirect (draw and dispatch
 * arguments read at execution).  The DDI wrappers (agxumd_ddi_list.c) are covered by the scene gate (umd_scenes, the ddi2 scenes). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_gg.h"
#include "agxumd_front.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_cfront.h"
#include "agx_fbc.h"

static char g_log[16384];
static int g_errs;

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
    g_errs++;
}

typedef struct fx { agx_kmt *k; agx_front *front; agx_kmt_ctx *ctx; } fx;

static void fx_open(fx *x)
{
    agx_front_config cfg;

    memset(&cfg, 0, sizeof cfg);
    cfg.log = cap_log;
    x->k = agx_kmt_fake_open();
    CHECK(x->k != NULL);
    x->front = agx_front_create(x->k, &cfg);
    CHECK(x->front != NULL);
    CHECK_EQ(agx_kmt_ctx_create(x->k, NULL, AGX_UMD_USC_EXEC_BASE, &x->ctx), 0);
    g_log[0] = 0;
    g_errs = 0;
}

static void fx_close(fx *x)
{
    agx_front_destroy(x->front);
    agx_kmt_ctx_destroy(x->k, x->ctx);
    agx_kmt_close(x->k);
}

/* a CPU-visible allocation registered with the front; *cpu = its bytes */
static void buf(fx *x, uint64_t bytes, agx_kmt_alloc *a, uint8_t **cpu)
{
    void *p = NULL;

    CHECK_EQ(agx_kmt_alloc_buffer(x->k, bytes, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, a), 0);
    CHECK_EQ(agx_kmt_lock(x->k, a, &p), 0);
    CHECK_EQ(agx_kmt_unlock(x->k, a), 0);
    CHECK_EQ(agx_front_mem_register(x->front, a), 0);
    *cpu = (uint8_t *)p;
}

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

TEST(uav_clear_values_are_packed_into_the_views_format) {
    const uint32_t u[4] = {0x11223344u, 0x55667788u, 0x99aabbccu, 0xddeeff01u};
    const float v[4] = {0.5f, 1.25f, -0.5f, 0.2f};
    uint8_t o[16];
    uint32_t n = 0;
    const char *why = "";

    /* Uint: the low bits of each component, no conversion */
    CHECK_EQ(agx_uav_clear_pack(42, 0, 0, u, v, o, &n, &why), 0);          /* R32_UINT */
    CHECK_EQ(n, 4);
    CHECK_EQ(rd32(o), 0x11223344u);
    CHECK_EQ(agx_uav_clear_pack(28, 0, 0, u, v, o, &n, &why), 0);          /* R8G8B8A8_UNORM, Uint = bits */
    CHECK_EQ(n, 4);
    CHECK_EQ(rd32(o), 0x01cc8844u);
    CHECK_EQ(agx_uav_clear_pack(87, 0, 0, u, v, o, &n, &why), 0);          /* B8G8R8A8_UNORM: byte 0 = blue */
    CHECK_EQ(rd32(o), (uint32_t)(0xcc | 0x88 << 8 | 0x44 << 16 | 0x01u << 24));
    CHECK_EQ(agx_uav_clear_pack(2, 0, 0, u, v, o, &n, &why), 0);           /* R32G32B32A32_FLOAT, Uint = the bit patterns */
    CHECK_EQ(n, 16);
    CHECK_EQ(rd32(o + 12), 0xddeeff01u);
    CHECK_EQ(agx_uav_clear_pack(24, 0, 0, u, v, o, &n, &why), 0);          /* R10G10B10A2 */
    CHECK_EQ(rd32(o), (0x344u | 0x388u << 10 | 0x3ccu << 20 | 1u << 30));
    CHECK_EQ(agx_uav_clear_pack(0, 0, 0, u, v, o, &n, &why), 0);           /* structured: the first value only */
    CHECK_EQ(n, 4);
    CHECK_EQ(rd32(o), 0x11223344u);
    CHECK_EQ(agx_uav_clear_pack(39, 1, 0, u, v, o, &n, &why), 0);          /* raw R32_TYPELESS */
    CHECK_EQ(rd32(o), 0x11223344u);
    /* Float: FLOAT / UNORM / SNORM with conversion */
    CHECK_EQ(agx_uav_clear_pack(28, 0, 1, u, v, o, &n, &why), 0);
    CHECK_EQ(o[0], 128); CHECK_EQ(o[1], 255); CHECK_EQ(o[2], 0); CHECK_EQ(o[3], 51);
    CHECK_EQ(agx_uav_clear_pack(31, 0, 1, u, v, o, &n, &why), 0);          /* R8G8B8A8_SNORM */
    CHECK_EQ(o[0], 64); CHECK_EQ(o[1], 127); CHECK_EQ(o[2], (uint8_t)-64); CHECK_EQ(o[3], 25);
    CHECK_EQ(agx_uav_clear_pack(54, 0, 1, u, v, o, &n, &why), 0);          /* R16_FLOAT */
    CHECK_EQ(n, 2);
    CHECK_EQ(o[0] | o[1] << 8, 0x3800);                                    /* 0.5 */
    CHECK_EQ(agx_uav_clear_pack(10, 0, 1, u, v, o, &n, &why), 0);          /* R16G16B16A16_FLOAT */
    CHECK_EQ(o[2] | o[3] << 8, 0x3d00);                                    /* 1.25 */
    CHECK_EQ(o[4] | o[5] << 8, 0xb800);                                    /* -0.5 */
    CHECK_EQ(o[6] | o[7] << 8, 0x3266);                                    /* 0.2 rounded to nearest even */
    CHECK_EQ(agx_uav_clear_pack(41, 0, 1, u, v, o, &n, &why), 0);          /* R32_FLOAT */
    {
        float f;

        memcpy(&f, o, 4);
        CHECK(f == 0.5f);
    }
    /* refused: Float on integer / typeless / raw views, unknown formats */
    CHECK(agx_uav_clear_pack(42, 0, 1, u, v, o, &n, &why) != 0);
    CHECK(strstr(why, "integer") != NULL);
    CHECK(agx_uav_clear_pack(0, 0, 1, u, v, o, &n, &why) != 0);
    CHECK(agx_uav_clear_pack(26, 0, 0, u, v, o, &n, &why) != 0);            /* R11G11B10_FLOAT: not packed */
}

TEST(a_buffer_uav_clear_fills_the_view_when_the_list_is_executed) {
    fx x;
    agx_flist l;
    agx_flist *lp = &l;
    agx_kmt_alloc a;
    uint8_t *m;
    agx_uav_clear c;
    const char *why = "";
    const uint32_t u[4] = {0xcafef00du, 0, 0, 0};
    const float v[4] = {0, 0, 0, 0};

    fx_open(&x);
    buf(&x, 0x1000, &a, &m);
    memset(m, 0xee, 0x1000);
    memset(&c, 0, sizeof c);
    c.resource_id = 1;
    c.is_buffer = 1;
    c.va = a.gpu_va + 64;
    c.bytes = 256;
    CHECK_EQ(agx_uav_clear_pack(42, 0, 0, u, v, c.pattern, &c.elem_bytes, &why), 0);
    agx_flist_init(&l, x.front, cap_err, NULL);
    agx_flist_uav_clear(&l, &c);
    CHECK_EQ(agx_flist_close(&l), 0);
    CHECK_EQ(memcmp(m + 64, (const uint8_t[4]){0xee, 0xee, 0xee, 0xee}, 4), 0);   /* nothing at recording */
    CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, NULL), 0);
    CHECK_EQ(g_errs, 0);
    for (uint32_t i = 0; i < 0x1000; i += 4)
        CHECK_EQ(rd32(m + i), (i >= 64 && i < 64 + 256) ? 0xcafef00du : 0xeeeeeeeeu);
    CHECK_EQ(agx_front_cpu_ops_done(x.front), 1);
    /* executed again: cleared again (the list may be executed any number of times) */
    memset(m, 0, 0x1000);
    CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, NULL), 0);
    CHECK_EQ(rd32(m + 64), 0xcafef00du);
    CHECK_EQ(agx_front_cpu_ops_done(x.front), 2);
    agx_flist_free(&l);
    fx_close(&x);
}

TEST(a_linear_texture_uav_clear_fills_its_rectangles_only) {
    fx x;
    agx_flist l;
    agx_flist *lp = &l;
    agx_kmt_alloc a;
    uint8_t *m;
    agx_uav_clear c;
    const char *why = "";
    const uint32_t u[4] = {0, 0, 0, 0};
    const float v[4] = {1.0f, 0.0f, 0.0f, 1.0f};

    fx_open(&x);
    buf(&x, 0x2000, &a, &m);
    memset(m, 0, 0x2000);
    memset(&c, 0, sizeof c);
    c.va = a.gpu_va;
    c.width = 16; c.height = 8; c.pitch = 128; c.layout = AGX_LAYOUT_LINEAR; c.dxgi_format = 28; c.mips = 1;
    CHECK_EQ(agx_uav_clear_pack(28, 0, 1, u, v, c.pattern, &c.elem_bytes, &why), 0);
    c.nrects = 2;
    c.rects[0].left = 2; c.rects[0].top = 1; c.rects[0].right = 4; c.rects[0].bottom = 3;
    c.rects[1].left = 14; c.rects[1].top = 6; c.rects[1].right = 40; c.rects[1].bottom = 40;   /* clipped to the level */
    agx_flist_init(&l, x.front, cap_err, NULL);
    agx_flist_uav_clear(&l, &c);
    CHECK_EQ(agx_flist_close(&l), 0);
    CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, NULL), 0);
    CHECK_EQ(g_errs, 0);
    for (uint32_t y = 0; y < 16; y++)
        for (uint32_t xx = 0; xx < 32; xx++) {
            const int in = (xx >= 2 && xx < 4 && y >= 1 && y < 3) || (xx >= 14 && xx < 16 && y >= 6 && y < 8);
            const uint32_t got = rd32(m + y * 128 + xx * 4);

            if (xx >= 16 || y >= 8)
                CHECK_EQ(got, 0);
            else
                CHECK_EQ(got, in ? 0xff0000ffu : 0u);
        }
    agx_flist_free(&l);
    fx_close(&x);
}

TEST(a_compressed_target_uav_clear_decodes_fills_and_encodes) {
    fx x;
    agx_flist l;
    agx_flist *lp = &l;
    agx_kmt_alloc a;
    uint8_t *m, img[32 * 32 * 4];
    agx_uav_clear c;
    struct agx_fbc_surf s;
    unsigned fbc;
    const char *why = "";
    const uint32_t u[4] = {0x10, 0x20, 0x30, 0x40};
    const float v[4] = {0, 0, 0, 0};

    fx_open(&x);
    CHECK_EQ(agx_front_rt_fbc_format(28, &fbc), 0);
    CHECK_EQ(agx_fbc_layout(&s, 32, 32, fbc, 1, 1), AGX_OK);
    buf(&x, (uint64_t)s.data_bytes + s.tag_bytes, &a, &m);
    agx_front_prefill_target_ex(x.front, &a, 32, 32, 28);         /* the driver's pre-fill: zero */
    memset(&c, 0, sizeof c);
    c.va = a.gpu_va;
    c.width = 32; c.height = 32; c.layout = AGX_LAYOUT_COMPRESSED; c.dxgi_format = 28;
    CHECK_EQ(agx_uav_clear_pack(28, 0, 0, u, v, c.pattern, &c.elem_bytes, &why), 0);
    c.nrects = 1;
    c.rects[0].left = 8; c.rects[0].top = 4; c.rects[0].right = 24; c.rects[0].bottom = 20;
    agx_flist_init(&l, x.front, cap_err, NULL);
    agx_flist_uav_clear(&l, &c);
    CHECK_EQ(agx_flist_close(&l), 0);
    CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, NULL), 0);
    CHECK_EQ(g_errs, 0);
    CHECK_EQ(agx_fbc_decode(&s, m, s.data_bytes, m + s.data_bytes, s.tag_bytes, img, sizeof img, NULL), AGX_OK);
    for (uint32_t y = 0; y < 32; y++)
        for (uint32_t xx = 0; xx < 32; xx++) {
            const int in = xx >= 8 && xx < 24 && y >= 4 && y < 20;

            CHECK_EQ(rd32(img + (y * 32 + xx) * 4), in ? 0x40302010u : 0u);
        }
    agx_flist_free(&l);
    fx_close(&x);
}

/* ---- order against dispatches (csadd-shaped kernel record, no compiler) ---- */
static const uint8_t k_code[16] = {0x06, 0, 0, 0, 0x06, 0, 0, 0, 0x06, 0, 0, 0, 0x0e, 0, 0, 0};

static agx_rtc_prog prog_csadd(uint32_t ly)
{
    agx_rtc_prog p;

    memset(&p, 0, sizeof p);
    p.code = (uint8_t *)k_code;
    p.code_size = sizeof k_code;
    p.nbuf = 2;
    p.local[0] = 64; p.local[1] = ly; p.local[2] = 1;
    p.nbindings = 2;
    p.binding[0].cls = 1; p.binding[0].reg = 0; p.binding[0].slot = 0;
    p.binding[1].cls = 2; p.binding[1].reg = 0; p.binding[1].slot = 1;
    return p;
}

static agx_cd_sig sig_a(void)
{
    agx_bind_param pr[2];
    agx_cd_sig s;

    memset(pr, 0, sizeof pr);
    pr[0].kind = AGX_BIND_PARAM_CONSTANTS; pr[0].shader_register = 0; pr[0].num32 = 2;
    pr[1].kind = AGX_BIND_PARAM_UAV; pr[1].shader_register = 0;
    CHECK_EQ(agx_cd_sig_build(&s, pr, 2), 0);
    return s;
}

static void csadd_state(agx_flist *l, const agx_cd_sig *s, uint64_t uav)
{
    const uint32_t w[2] = {0x1000, 3};

    agx_flist_set_compute_root_signature(l, 1, s);
    agx_flist_set_compute_pipeline(l, 7);
    agx_flist_set_compute_root_consts(l, 0, 0, 2, w);
    agx_flist_set_compute_root_view(l, 1, uav, 0x400);
}

TEST(cpu_work_between_dispatches_runs_once_in_list_order) {
    fx x;
    agx_flist l;
    agx_flist *lp = &l;
    agx_rtc_prog p = prog_csadd(1);
    agx_cd_sig s = sig_a();
    agx_kmt_alloc a;
    uint8_t *m;
    agx_write_imm w;
    char why[200];

    fx_open(&x);
    buf(&x, 0x1000, &a, &m);
    memset(m, 0, 0x1000);
    CHECK_EQ(agx_cfront_pso_add(agx_front_cfront(x.front), 7, &p, why, sizeof why), 0);
    agx_flist_init(&l, x.front, cap_err, NULL);
    memset(&w, 0, sizeof w);
    w.n = 1; w.va[0] = a.gpu_va; w.value[0] = 1;
    agx_flist_write_imm(&l, &w);                  /* before any GPU work: before the dispatches */
    csadd_state(&l, &s, a.gpu_va + 0x400);
    agx_flist_dispatch(&l, 1, 1, 1);
    w.va[0] = a.gpu_va + 4; w.value[0] = 2;
    agx_flist_write_imm(&l, &w);                  /* between: after dispatch 1, before dispatch 2 */
    agx_flist_dispatch(&l, 1, 1, 1);
    w.va[0] = a.gpu_va + 8; w.value[0] = 3;
    agx_flist_write_imm(&l, &w);                  /* behind both */
    CHECK_EQ(agx_flist_close(&l), 0);
    CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, NULL), 0);
    CHECK_EQ(g_errs, 0);
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), 2);
    CHECK_EQ(rd32(m), 1);
    CHECK_EQ(rd32(m + 4), 2);
    CHECK_EQ(rd32(m + 8), 3);
    CHECK_EQ(agx_front_cpu_ops_done(x.front), 3);  /* each exactly once */
    agx_flist_free(&l);
    fx_close(&x);
}

TEST(indirect_dispatches_read_their_group_counts_at_execution) {
    fx x;
    agx_flist l;
    agx_flist *lp = &l;
    agx_rtc_prog p = prog_csadd(1);
    agx_cd_sig s = sig_a();
    agx_kmt_alloc a;
    uint8_t *m;
    uint32_t args[8] = {3, 1, 1, 0, 0, 1, 1, 0};   /* command 0: (3, 1, 1); command 1: (0, 1, 1) = nothing; stride 16 */
    char why[200];

    fx_open(&x);
    buf(&x, 0x1000, &a, &m);
    memcpy(m, args, sizeof args);
    CHECK_EQ(agx_cfront_pso_add(agx_front_cfront(x.front), 7, &p, why, sizeof why), 0);
    agx_flist_init(&l, x.front, cap_err, NULL);
    csadd_state(&l, &s, a.gpu_va + 0x400);
    agx_flist_dispatch_indirect(&l, 2, a.gpu_va, 16, 0);
    CHECK_EQ(agx_flist_close(&l), 0);
    CHECK_EQ(agx_cl_dispatch_count(&l.cl), 2);
    CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, NULL), 0);
    CHECK_EQ(g_errs, 0);
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), 1);
    {
        const agx_fake_submit *sub = agx_kmt_fake_submit_at(x.k, 0);
        agx_cmd_compute c;

        memcpy(&c, sub->priv + sizeof(agx_submit_hdr), sizeof c);
        CHECK_EQ(c.groups[0], 3);
    }
    /* the arguments change: the next execution reads them again; a count word limits the commands */
    ((uint32_t *)m)[0] = 5;
    ((uint32_t *)m)[4] = 2;
    CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, NULL), 0);
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), 3);
    agx_flist_reset(&l);
    csadd_state(&l, &s, a.gpu_va + 0x400);
    ((uint32_t *)m)[32] = 1;                      /* count word at +0x80 */
    agx_flist_dispatch_indirect(&l, 2, a.gpu_va, 16, a.gpu_va + 0x80);
    CHECK_EQ(agx_flist_close(&l), 0);
    CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, NULL), 0);
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), 4);
    {
        const agx_fake_submit *sub = agx_kmt_fake_submit_at(x.k, 3);
        agx_cmd_compute c;

        memcpy(&c, sub->priv + sizeof(agx_submit_hdr), sizeof c);
        CHECK_EQ(c.groups[0], 5);
    }
    CHECK_EQ(agx_front_indirect_done(x.front), 4);
    agx_flist_free(&l);
    fx_close(&x);
}

TEST(indirect_draws_get_their_counts_from_the_argument_records) {
    fx x;
    agx_flist l;
    agx_flist *lp = &l;
    agx_kmt_alloc a;
    uint8_t *m;
    agx_target t;
    agx_pipeline_ref pr;
    uint32_t args[12] = {3, 1, 0, 0,   6, 2, 3, 1,   0, 1, 0, 0};   /* (3, 1, 0, 0), (6, 2, 3, 1), a zero count */
    uint32_t i, ndraw = 0, nnop = 0;

    fx_open(&x);
    buf(&x, 0x1000, &a, &m);
    memcpy(m, args, sizeof args);
    agx_flist_init(&l, x.front, cap_err, NULL);
    memset(&t, 0, sizeof t);
    t.gpu_va = 0x10000000ull; t.size_bytes = 0x4000; t.width = 64; t.height = 64; t.pitch_bytes = 256; t.format = AGX_FMT_RGBA8_UNORM; t.resource_id = 9; t.dxgi_format = 28;
    agx_flist_set_render_targets(&l, 1, &t, NULL);
    memset(&pr, 0, sizeof pr);
    pr.pso_id = 5;
    agx_cl_set_pipeline(&l.cl, &pr);
    agx_flist_set_topology(&l, AGX_TOPO_TRIANGLELIST);
    agx_flist_draw_indirect(&l, 0, 3, a.gpu_va, 16, 0);
    CHECK_EQ(g_errs, 0);
    CHECK_EQ(agx_flist_close(&l), 0);
    (void)agx_front_execute(x.front, x.ctx, &lp, 1, NULL);   /* no generator here: the list is refused after its arguments were read */
    for (i = 0; i < l.cl.count; i++) {
        const agx_op *o = &l.cl.ops[i];

        if (o->kind == AGX_OP_DRAW) {
            CHECK(o->u.draw.ind_va != 0);
            if (ndraw == 0) { CHECK_EQ(o->u.draw.vertex_count, 3); CHECK_EQ(o->u.draw.instance_count, 1); }
            else { CHECK_EQ(o->u.draw.vertex_count, 6); CHECK_EQ(o->u.draw.instance_count, 2); CHECK_EQ(o->u.draw.first_vertex, 3); CHECK_EQ(o->u.draw.first_instance, 1); }
            ndraw++;
        } else if (o->kind == AGX_OP_NOP) {
            nnop++;
        }
    }
    CHECK_EQ(ndraw, 2);
    CHECK_EQ(nnop, 4);                            /* the reserved triple + the zero-count command */
    /* all three zero: no draw is left in the pass; without a generator the null pipeline cannot be made, and the list fails with that reason */
    memset(m, 0, sizeof args);
    g_log[0] = 0;
    CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, NULL), 1);
    CHECK(strstr(g_log, "no command with a non-zero count") != NULL);
    /* the kinds come back for the next execution */
    memcpy(m, args, sizeof args);
    (void)agx_front_execute(x.front, x.ctx, &lp, 1, NULL);
    for (ndraw = 0, i = 0; i < l.cl.count; i++)
        ndraw += l.cl.ops[i].kind == AGX_OP_DRAW;
    CHECK_EQ(ndraw, 2);
    agx_flist_free(&l);
    fx_close(&x);
}

TEST(an_indexed_indirect_draw_reads_five_words_with_a_signed_base_vertex) {
    fx x;
    agx_flist l;
    agx_flist *lp = &l;
    agx_kmt_alloc a;
    uint8_t *m;
    agx_target t;
    agx_pipeline_ref pr;
    const uint32_t args[5] = {36, 4, 6, (uint32_t)-2, 7};

    fx_open(&x);
    buf(&x, 0x1000, &a, &m);
    memcpy(m, args, sizeof args);
    agx_flist_init(&l, x.front, cap_err, NULL);
    memset(&t, 0, sizeof t);
    t.gpu_va = 0x10000000ull; t.size_bytes = 0x4000; t.width = 64; t.height = 64; t.pitch_bytes = 256; t.format = AGX_FMT_RGBA8_UNORM; t.resource_id = 9; t.dxgi_format = 28;
    agx_flist_set_render_targets(&l, 1, &t, NULL);
    memset(&pr, 0, sizeof pr);
    pr.pso_id = 5;
    agx_cl_set_pipeline(&l.cl, &pr);
    agx_flist_set_topology(&l, AGX_TOPO_TRIANGLELIST);
    agx_flist_set_index_buffer(&l, a.gpu_va + 0x100, 0x100, 57);
    agx_flist_draw_indirect(&l, 1, 1, a.gpu_va, 20, 0);
    CHECK_EQ(agx_flist_close(&l), 0);
    (void)agx_front_execute(x.front, x.ctx, &lp, 1, NULL);
    for (uint32_t i = 0; i < l.cl.count; i++)
        if (l.cl.ops[i].kind == AGX_OP_DRAW_INDEXED) {
            CHECK_EQ(l.cl.ops[i].u.draw.vertex_count, 36);
            CHECK_EQ(l.cl.ops[i].u.draw.instance_count, 4);
            CHECK_EQ(l.cl.ops[i].u.draw.first_vertex, 6);
            CHECK(l.cl.ops[i].u.draw.base_vertex == -2);
            CHECK_EQ(l.cl.ops[i].u.draw.first_instance, 7);
        }
    agx_flist_free(&l);
    fx_close(&x);
}
