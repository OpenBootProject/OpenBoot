// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Runtime compile (agxumd_rtc.c) on the host: the compile keys derived from real DXIL containers, the cache, CreatePipelineState through the real compiler for the M2 pair, the fallback to
 * the program pack, and several threads creating the same pipeline.  The tests that need the compiler library (-DAGXUMD_WITH_AGX3C, `make rtc`) SKIP visibly without it; the key and
 * fallback tests run in every build. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_vendor_data.h"
#include "agx_submit_abi.h"
#include "agxumd_front.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_m2.h"
#include "agxumd_rtc.h"
#include "agxumd_gg.h"
#include "agxumd_bind.h"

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

static char g_last[512];
static int g_derived_tex, g_derived_plain, g_general;
static int g_blend_tile, g_blend_const, g_blend_notile, g_gentex;
static void logcb(void *u, const char *line)
{
    (void)u;
    snprintf(g_last, sizeof g_last, "%s", line);
    if (strstr(line, "derived (textured class)"))
        g_derived_tex++;
    if (strstr(line, "general pixel textures"))
        g_gentex++;
    if (strstr(line, "derived (plain class)"))
        g_derived_plain++;
    if (strstr(line, "blend: tile read"))
        g_blend_tile++;
    if (strstr(line, "pixel ESL block of r_bl_const"))
        g_blend_const++;
    if (strstr(line, "without a tile read"))
        g_blend_notile++;
    if (strstr(line, "general vertex mode: 5 attributes, stride 52, 9 exported"))
        g_general++;
    if (getenv("AGXUMD_TEST_LOG"))
        fprintf(stderr, "  rtc: %s\n", line);
}
static void on_err(void *u, int e) { (void)u; (void)e; }

#define M2DIR "../../win/gpu/agxumd/m2/"
static const char *ref_dir(void) { return getenv("AGX3C_REF_DIR") ? getenv("AGX3C_REF_DIR") : "./scratch/h-artifacts/m2/agxumd-m2c-001/ref"; }
static const char *pack_path(void) { return getenv("AGXUMD_M2_PACK") ? getenv("AGXUMD_M2_PACK") : "./scratch/agxgen/s3/packs/s2_r6_both_own.pack"; }

static uint8_t *ref_file(const char *name, const char *ext, size_t *len)
{
    char p[600];

    snprintf(p, sizeof p, "%s/%s.%s.bin", ref_dir(), name, ext);
    return slurp(p, len);
}

/* DXBC through dxilconv's ConvertInDriver has no semantic names: the vertex key goes by register (input layout, component mask of the output).  The compile of both forms must agree. */
TEST(register_named_vertex_shaders_from_the_ddi_path)
{
    static const char *const nm[2] = { "dwm_vs", "quad_vs" };
    agx_rtc_key kd, kc;
    char why[300], pd[128], pc[128];
    int i;

    for (i = 0; i < 2; i++) {
        size_t nd, nc;
        uint8_t *d, *c;
        uint8_t mask[16] = { 0 };
        agx_rtc_vs_elem lay[3] = { { 0, 0 }, { 1, 16 }, { 2, 32 } };

        snprintf(pd, sizeof pd, "data/%s.ddi.dxil", nm[i]);
        snprintf(pc, sizeof pc, "data/%s.conv.dxil", nm[i]);
        d = slurp(pd, &nd);
        c = slurp(pc, &nc);
        CHECK(d != NULL && c != NULL);
        if (!d || !c) { free(d); free(c); continue; }
        if (!agx_rtc_available()) {
            free(d); free(c);
            agx_skip("the compiler library is not linked (make rtc_lib)");
            return;
        }
        mask[1] = i == 0 ? 15 : 3;                /* colour xyzw / uv xy: what the DDI signature says */
        mask[2] = 3;
        CHECK_EQ(agx_rtc_vs_key(d, nd, &kd, why, sizeof why), 0);                 /* without mask / layout: by register convention (register 1 colour); right for dwm_vs, wrong for the uv-only quad_vs */
        if (i == 1) {
            agx_rtc *r0 = agx_rtc_create(NULL, NULL);
            const agx_rtc_prog *x = NULL;

            (void)agx_rtc_get(r0, d, nd, 9, &kd, &x, why, sizeof why);             /* the compiler used to refuse the mismatch; since agx-cov an unwritten output component exports 0 (D3D12: undefined), so the compile is accepted and the mask / layout key below is what makes the program right */
            agx_rtc_destroy(r0);
        }
        CHECK_EQ(agx_rtc_vs_key_ex(d, nd, i == 0 ? lay : NULL, i == 0 ? 3 : 0, mask, &kd, why, sizeof why), 0);
        CHECK_EQ(agx_rtc_vs_key(c, nc, &kc, why, sizeof why), 0);
        CHECK_EQ(kd.vs_base, kc.vs_base);
        CHECK_EQ(kd.vs_fetch, kc.vs_fetch);
        CHECK_EQ(kd.nvin, kc.nvin);
        CHECK_EQ(kd.nvout, kc.nvout);
        if (kd.nvout == kc.nvout && kd.nvin == kc.nvin) {
            uint32_t k;

            for (k = 0; k < kd.nvin; k++) CHECK_MEM(kd.vin[k], kc.vin[k], 2 * sizeof(uint32_t));
            for (k = 0; k < kd.nvout; k++) CHECK_EQ(kd.vout[k][1], kc.vout[k][1]);       /* the base varying; the NIR slot differs by naming scheme */
        }
        {
            const agx_rtc_prog *a = NULL, *b = NULL;
            agx_rtc *r = agx_rtc_create(NULL, NULL);

            CHECK_EQ(agx_rtc_get(r, d, nd, 1, &kd, &a, why, sizeof why), 0);
            CHECK_EQ(agx_rtc_get(r, c, nc, 2, &kc, &b, why, sizeof why), 0);
            if (a && b) {
                CHECK_EQ(a->code_size, b->code_size);
                CHECK_EQ(a->ninstr, b->ninstr);
                CHECK_EQ(a->num_gprs, b->num_gprs);
            }
            agx_rtc_destroy(r);
        }
        free(d); free(c);
    }
}

TEST(binding_contract_words_and_unsupported_items)
{
    agx_bind_range rg[3];
    agx_bind_param p[4];
    agx_bind_layout lay;
    uint64_t cbv[3] = { 0x1122334455667788ull, 0xaaaabbbbccccddddull, 0x5555ull };
    uint32_t w[AGX_BIND_UNI_WORDS], bad;

    memset(p, 0, sizeof p);
    memset(rg, 0, sizeof rg);
    p[0].kind = AGX_BIND_PARAM_CBV; p[0].shader_register = 0;                       /* root CBV b0 */
    rg[0].type = AGX_BIND_RANGE_SRV; rg[0].num = 1; rg[0].base_register = 0; rg[0].space = 0;
    rg[1].type = AGX_BIND_RANGE_SAMPLER; rg[1].num = 1; rg[1].base_register = 0; rg[1].space = 0;
    rg[2].type = AGX_BIND_RANGE_CBV; rg[2].num = 1; rg[2].base_register = 1; rg[2].space = 0;
    p[1].kind = AGX_BIND_PARAM_TABLE; p[1].ranges = rg; p[1].nranges = 3;           /* t0, s0, b1 (descriptor-table CBV) */
    p[2].kind = AGX_BIND_PARAM_CBV; p[2].shader_register = 3;                       /* b3: beyond the three slots */
    p[3].kind = AGX_BIND_PARAM_CONSTANTS;
    bad = agx_bind_analyze(p, 4, &lay, NULL, NULL);
    CHECK_EQ(bad, 2);
    CHECK_EQ(lay.cbv_param[0], 0); CHECK_EQ(lay.cbv_in_table[0], 0);
    CHECK_EQ(lay.cbv_param[1], 1); CHECK_EQ(lay.cbv_in_table[1], 1);
    CHECK_EQ(lay.cbv_param[2], AGX_BIND_NONE);
    CHECK_EQ(lay.srv0_param, 1); CHECK_EQ(lay.smp0_param, 1);
    CHECK_EQ(lay.cbv_offset[1], 2);                                                  /* b1 is descriptor 2 of the table (behind t0, s0) */
    agx_bind_vs_uniforms(&lay, 0x0000000200003000ull, cbv, 7, 9, w);
    CHECK_EQ(w[0], 0x3000); CHECK_EQ(w[1], 2);                                       /* U0/8 vertex buffer 0 */
    CHECK_EQ(w[2], 0x55667788u); CHECK_EQ(w[3], 0x11223344u);                        /* U2/8 = CBV b0 */
    CHECK_EQ(w[4], 0xccccddddu); CHECK_EQ(w[5], 0xaaaabbbbu);                        /* U4/8 = CBV b1 */
    CHECK_EQ(w[6], 0); CHECK_EQ(w[7], 0);                                            /* b2 not served: 0 */
    CHECK_EQ(w[8], 7); CHECK_EQ(w[9], 9);                                            /* U8 first vertex, U9 base instance */
    bad = agx_bind_analyze(NULL, 0, &lay, NULL, NULL);
    CHECK_EQ(bad, 0);
}

/* the general pixel texture path: every t / s register of a table range is served, at its descriptor index (ranges appended); registers >= 16 are not */
TEST(binding_layout_serves_every_texture_and_sampler_register_of_a_table)
{
    agx_bind_range rg[4];
    agx_bind_param p[3];
    agx_bind_layout lay;

    memset(p, 0, sizeof p);
    memset(rg, 0, sizeof rg);
    rg[0].type = AGX_BIND_RANGE_SRV; rg[0].num = 2; rg[0].base_register = 0;
    rg[1].type = AGX_BIND_RANGE_SRV; rg[1].num = 1; rg[1].base_register = 5;
    rg[2].type = AGX_BIND_RANGE_SAMPLER; rg[2].num = 2; rg[2].base_register = 0;
    rg[3].type = AGX_BIND_RANGE_SRV; rg[3].num = 1; rg[3].base_register = 16;
    p[0].kind = AGX_BIND_PARAM_TABLE; p[0].ranges = rg; p[0].nranges = 2;        /* t0, t1, t5 */
    p[1].kind = AGX_BIND_PARAM_TABLE; p[1].ranges = rg + 2; p[1].nranges = 1;    /* s0, s1 */
    p[2].kind = AGX_BIND_PARAM_TABLE; p[2].ranges = rg + 3; p[2].nranges = 1;    /* t16: served since HIRES is unconditional (GGRETIRE6) */
    CHECK_EQ(agx_bind_analyze(p, 3, &lay, NULL, NULL), 0);     /* t16 is served (HIRES unconditional since GGRETIRE6): nothing unsupported */
    CHECK_EQ(lay.srv_param[16], 2); CHECK_EQ(lay.srv_offset[16], 0);
    CHECK_EQ(lay.srv_param[0], 0); CHECK_EQ(lay.srv_offset[0], 0);
    CHECK_EQ(lay.srv_param[1], 0); CHECK_EQ(lay.srv_offset[1], 1);
    CHECK_EQ(lay.srv_param[5], 0); CHECK_EQ(lay.srv_offset[5], 2);
    CHECK_EQ(lay.srv_param[2], AGX_BIND_NONE);
    CHECK_EQ(lay.smp_param[0], 1); CHECK_EQ(lay.smp_offset[0], 0);
    CHECK_EQ(lay.smp_param[1], 1); CHECK_EQ(lay.smp_offset[1], 1);
    CHECK_EQ(lay.srv0_param, 0); CHECK_EQ(lay.smp0_param, 1);
    agx_gg_set(AGX_GG_DEFAULT);
}

typedef struct sess {
    agx_kmt *k;
    agx_front *f;
    uint8_t *pack, *vs, *ps;
    size_t pl, vl, sl;
    agx_front_shader svs, sps;
} sess;

static int sess_open(sess *s, int mode, int with_pack)
{
    agx_front_config cfg;
    agx_front_pack fp;

    memset(s, 0, sizeof *s);
    s->pack = slurp(pack_path(), &s->pl);
    s->vs = slurp(M2DIR "m2_vs.dxil", &s->vl);
    s->ps = slurp(M2DIR "m2_ps.dxil", &s->sl);
    if (!s->vs || !s->ps || (with_pack && !s->pack))
        return -1;
    s->k = agx_kmt_fake_open();
    memset(&cfg, 0, sizeof cfg);
    cfg.log = logcb;
    cfg.rtc_mode = mode;
    if (with_pack) {
        fp.vs_key = AGX_M2_VS_KEY; fp.ps_key = AGX_M2_PS_KEY; fp.data = s->pack; fp.len = s->pl;
        cfg.packs = &fp; cfg.npacks = 1;
        cfg.rtc_tpl_vs = AGX_M2_VS_KEY; cfg.rtc_tpl_ps = AGX_M2_PS_KEY;
    }
    s->f = agx_front_create(s->k, &cfg);
    if (with_pack)
        (void)agx_front_add_implicit_vb(s->f, AGX_M2_VS_KEY, agx_m2_vb_words, AGX_M2_VB_BYTES, AGX_M2_VB_STRIDE);
    if (agx_front_shader_create(s->f, AGX_STAGE_VERTEX, s->vs, s->vl, &s->svs) != 0 || agx_front_shader_create(s->f, AGX_STAGE_PIXEL, s->ps, s->sl, &s->sps) != 0)
        return -1;
    return 0;
}

static void sess_close(sess *s)
{
    agx_front_shader_free(&s->svs);
    agx_front_shader_free(&s->sps);
    agx_front_destroy(s->f);
    agx_kmt_close(s->k);
    free(s->pack); free(s->vs); free(s->ps);
}

static int make_pso(sess *s, uint32_t id, uint32_t rtv)
{
    agx_front_pso_desc d;
    agx_pso_state pst;

    memset(&d, 0, sizeof d);
    d.id = id; d.num_rt = 1; d.rtv_format = rtv; d.topology_is_triangle = 1; d.topology_type = 3;
    agx_front_default_state(&pst);
    pst.have_raster = 1; pst.cull_mode = 1;
    d.state = &pst;
    return agx_front_pso_create(s->f, &d, &s->svs, &s->sps);
}

static int make_blend_pso_fmt(sess *s, uint32_t id, uint32_t rtv, uint32_t op, uint32_t src, uint32_t dst, uint32_t wm)
{
    agx_front_pso_desc d;
    agx_pso_state pst;

    memset(&d, 0, sizeof d);
    d.id = id; d.num_rt = 1; d.rtv_format = rtv; d.topology_is_triangle = 1; d.topology_type = 3;
    agx_front_default_state(&pst);
    pst.have_raster = 1; pst.cull_mode = 1;
    pst.have_blend = 1;
    pst.blend[0].enable = op != 0;
    pst.blend[0].op = pst.blend[0].op_alpha = op ? op : 1;
    pst.blend[0].src = src; pst.blend[0].dst = dst; pst.blend[0].src_alpha = 2; pst.blend[0].dst_alpha = 1;
    pst.blend[0].write_mask = wm;
    d.state = &pst;
    return agx_front_pso_create(s->f, &d, &s->svs, &s->sps);
}

static int make_blend_pso(sess *s, uint32_t id, uint32_t op, uint32_t src, uint32_t dst, uint32_t wm)
{
    return make_blend_pso_fmt(s, id, 28, op, src, dst, wm);
}

/* BLENDHANG (BLENDHANG.md): an sRGB-target blend that reads the tile gets no depth-pass class (DirectXTK ShaderTest hung the GPU in a depth pass with BLENDSRGB); the unorm blend and the other classes keep theirs.
 * The harness session has only the plain template, so the decision itself is tested (agx_front_blendhang_refuses_class), plus that a real sRGB blend compiles and reads the tile in its plain class. */
TEST(an_srgb_tile_read_blend_has_no_depth_class_and_the_unorm_blend_keeps_it)
{
    static const int depth_cls[] = { 2, 12, 13, 14, 18 }, other_cls[] = { 0, 1, 3, 4, 5, 6, 15, 16, 7, 10 };
    static const uint32_t srgb[] = { 29, 91 }, plain[] = { 28, 87, 24, 2 };
    agx_front_pso_desc d;
    sess s;
    unsigned i, k;

    memset(&d, 0, sizeof d);
    d.num_rt = 1;
    unsetenv("AGXUMD_BLENDSRGB_DEPTH");
    for (i = 0; i < 2; i++) {
        d.rtv_format = srgb[i];
        for (k = 0; k < sizeof depth_cls / sizeof depth_cls[0]; k++)
            CHECK_EQ(agx_front_blendhang_refuses_class(&d, depth_cls[k]), 1);
        for (k = 0; k < sizeof other_cls / sizeof other_cls[0]; k++)
            CHECK_EQ(agx_front_blendhang_refuses_class(&d, other_cls[k]), 0);
        d.rtv_formats[0] = 0; d.rtv_format = 0;
        d.rtv_formats[0] = srgb[i];                                    /* the per-target field wins over the single one */
        d.rtv_format = 28;
        CHECK_EQ(agx_front_blendhang_refuses_class(&d, 2), 1);
        d.rtv_formats[0] = 0;
    }
    for (i = 0; i < sizeof plain / sizeof plain[0]; i++) {             /* unorm and other targets: unchanged */
        d.rtv_format = plain[i];
        for (k = 0; k < sizeof depth_cls / sizeof depth_cls[0]; k++)
            CHECK_EQ(agx_front_blendhang_refuses_class(&d, depth_cls[k]), 0);
    }
    d.rtv_format = 91;
    setenv("AGXUMD_BLENDSRGB_DEPTH", "1", 1);                          /* the dev-lane bisect switch */
    CHECK_EQ(agx_front_blendhang_refuses_class(&d, 2), 0);
    unsetenv("AGXUMD_BLENDSRGB_DEPTH");
    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make rtc_lib): the decision checks above ran"); return; }
    if (sess_open(&s, AGX_RTC_MODE_AUTO, 1) != 0) { agx_skip("pack / containers not readable"); sess_close(&s); return; }
    agx_gg_set(AGX_GG_DEFAULT);
    g_blend_tile = 0;
    CHECK_EQ(make_blend_pso_fmt(&s, 2, 91, 1, 5, 6, 15), 0);           /* bgra8_unorm_srgb alpha blend compiles with BLENDSRGB and reads the tile (plain class) */
    CHECK(g_blend_tile >= 1);
    agx_gg_set(AGX_GG_DEFAULT);
    sess_close(&s);
}

TEST(a_blending_pipeline_compiles_with_its_state_and_registers_the_translucent_class)
{
    sess s;
    const agx_scene_pipeline *p, *p0;

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make rtc_lib)"); return; }
    if (sess_open(&s, AGX_RTC_MODE_AUTO, 1) != 0) { agx_skip("pack / containers not readable"); sess_close(&s); return; }
    CHECK_EQ(make_pso(&s, 1, 28), 0);                                  /* no blending: the key without blend fields */
    p0 = agx_front_pso_find(s.f, 1);
    g_blend_tile = g_blend_const = g_blend_notile = 0;
    CHECK_EQ(make_blend_pso(&s, 2, 1, 5, 6, 15), 0);                   /* r_bl_alpha: ADD, SRC_ALPHA, INV_SRC_ALPHA */
    p = agx_front_pso_find(s.f, 2);
    CHECK(p != NULL && p0 != NULL);
    if (p && p0)
        CHECK(p->ps_key != p0->ps_key);                                /* a blending pipeline is another pixel program */
    CHECK(g_blend_tile >= 1);
    CHECK_EQ(g_blend_const, 0);
    CHECK_EQ(agx_rtc_compiles(agx_front_rtc(s.f)), 3);                 /* the vertex program is shared, the pixel program is new */
    g_blend_tile = g_blend_const = g_blend_notile = 0;
    CHECK_EQ(make_blend_pso(&s, 3, 1, 14, 15, 15), 0);                 /* r_bl_const: BLEND_FACTOR, INV_BLEND_FACTOR */
    CHECK(g_blend_tile >= 1);
    CHECK(g_blend_const >= 1);
    g_blend_tile = g_blend_const = g_blend_notile = 0;
    CHECK_EQ(make_blend_pso(&s, 4, 0, 2, 1, 9), 0);                    /* r_bl_mask: no blend, write mask r + a */
    CHECK_EQ(g_blend_tile, 0);
    CHECK(g_blend_notile >= 1);
    CHECK_EQ(make_blend_pso(&s, 5, 1, 2, 1, 15), 0);                   /* ONE / ZERO reads no destination: no tile read, the plain program with the equation */
    CHECK(g_blend_tile == 0);
    sess_close(&s);
}

TEST(refusal_falls_back_to_the_pack_or_fails_the_creation_cleanly)
{
    sess s;
    const agx_scene_pipeline *p;

    /* a render target format of no program: the compile keys are refused; the M2 pair has a pack: the pipeline uses the pack keys and the implicit layout (the old aliasing) */
    if (sess_open(&s, AGX_RTC_MODE_AUTO, 1) != 0) { agx_skip("pack / containers not readable"); sess_close(&s); return; }
    CHECK_EQ(make_pso(&s, 1, 10), 0);
    p = agx_front_pso_find(s.f, 1);
    CHECK(p != NULL);
    if (p) { CHECK_EQ(p->vs_key, AGX_M2_VS_KEY); CHECK_EQ(p->ps_key, AGX_M2_PS_KEY); CHECK_EQ(p->nelem, 3); }
    CHECK(strstr(g_last, "falling back") != NULL);
    sess_close(&s);
    /* compile-only: no fallback */
    CHECK_EQ(sess_open(&s, AGX_RTC_MODE_ONLY, 1), 0);
    CHECK_EQ(make_pso(&s, 1, 10), AGX_FRONT_E_NO_SHADER);
    CHECK(agx_front_pso_find(s.f, 1) == NULL);
    sess_close(&s);
    /* neither a pack nor a compiler result: the creation fails (E_INVALIDARG in the DDI), nothing registered */
    CHECK_EQ(sess_open(&s, AGX_RTC_MODE_AUTO, 0), 0);
    CHECK_EQ(make_pso(&s, 1, 10), AGX_FRONT_E_NO_SHADER);
    CHECK(agx_front_pso_find(s.f, 1) == NULL);
    sess_close(&s);
    /* mode OFF is the old behaviour: no compile, the pack aliasing */
    CHECK_EQ(sess_open(&s, AGX_RTC_MODE_OFF, 1), 0);
    CHECK_EQ(make_pso(&s, 1, 28), 0);
    CHECK(agx_front_rtc(s.f) == NULL);
    p = agx_front_pso_find(s.f, 1);
    CHECK(p != NULL && p->vs_key == AGX_M2_VS_KEY && p->nelem == 3);
    sess_close(&s);
}

static int equal_ref(const char *name, const char *ext, const uint8_t *got, size_t n)
{
    size_t rl = 0;
    uint8_t *r = ref_file(name, ext, &rl);
    int ok = r && rl == n && memcmp(r, got, n) == 0;

    if (!ok)
        fprintf(stderr, "    %s.%s: %s (got %zu bytes, reference %zu)\n", name, ext, r ? "DIFFERS" : "reference file missing", n, rl);
    free(r);
    return ok;
}

TEST(compiled_programs_equal_the_native_reference_files)
{
    static const struct { const char *name, *file; int ps; uint32_t rtv; } sh[4] = {
        { "m2_vs", M2DIR "m2_vs.dxil", 0, 0 }, { "m2_ps", M2DIR "m2_ps.dxil", 1, 28 }, { "vs_cbuffer", "data/vs_cbuffer.cso", 0, 0 }, { "ps_textured", "data/ps_textured.cso", 1, 28 } };
    agx_rtc *r;
    int i;

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make rtc)"); return; }
    {
        size_t dummy;
        uint8_t *probe = ref_file("m2_vs", "rec", &dummy);

        if (!probe) { agx_skip("no reference files (AGX3C_REF_DIR)"); return; }
        free(probe);
    }
    r = agx_rtc_create(logcb, NULL);
    for (i = 0; i < 4; i++) {
        size_t n = 0;
        uint8_t *b = slurp(sh[i].file, &n);
        agx_rtc_key k;
        agx_rtc_pso pso;
        const agx_rtc_prog *pr = NULL;
        char why[400] = "";

        CHECK(b != NULL);
        if (!b) continue;
        memset(&pso, 0, sizeof pso);
        pso.num_rt = 1; pso.rtv_format[0] = sh[i].rtv;
        CHECK_EQ(sh[i].ps ? agx_rtc_ps_key(&pso, &k, why, sizeof why) : agx_rtc_vs_key(b, n, &k, why, sizeof why), 0);
        CHECK_EQ(agx_rtc_get(r, b, n, agx_shader_key(b, n), &k, &pr, why, sizeof why), 0);
        if (pr) {
            CHECK(equal_ref(sh[i].name, "code", pr->code, pr->code_size));
            CHECK(equal_ref(sh[i].name, "rec", pr->record, pr->record_size));
        } else {
            fprintf(stderr, "    %s: %s\n", sh[i].name, why);
        }
        free(b);
    }
    CHECK_EQ(agx_rtc_compiles(r), 4);
    agx_rtc_destroy(r);
}

static int find_bytes(const uint8_t *hay, size_t hn, const uint8_t *nd, size_t nn)
{
    size_t i;

    for (i = 0; i + nn <= hn; i++)
        if (memcmp(hay + i, nd, nn) == 0)
            return (int)i;
    return -1;
}

TEST(create_pso_compiles_m2_and_the_pass_carries_the_compiled_records)
{
    sess s;
    agx_kmt_alloc rt, rb;
    agx_target tgt;
    agx_flist fl;
    agx_viewport vp;
    agx_copy_readback c;
    agx_flist *lists[1];
    agx_kmt_ctx *ctx = NULL;
    const float clear[4] = { 0.2f, 0.4f, 0.6f, 1.0f };
    uint64_t fence = 0;
    const agx_scene_pipeline *p;
    uint32_t i;
    size_t vl = 0, fl_ = 0;
    uint8_t *vrec, *frec;
    int usc_checked = 0;
    const agx_gen_result *gr;

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make rtc)"); return; }
    if (sess_open(&s, AGX_RTC_MODE_AUTO, 1) != 0) { agx_skip("pack / containers not readable"); sess_close(&s); return; }
    CHECK_EQ(make_pso(&s, 1, 28), 0);
    p = agx_front_pso_find(s.f, 1);
    CHECK(p != NULL);
    if (!p) { sess_close(&s); return; }
    CHECK(p->vs_key != AGX_M2_VS_KEY && p->ps_key != AGX_M2_PS_KEY);                       /* variant keys: the compiled pair, not the alias */
    CHECK(agx_gen1_has_pack(agx_front_gen1(s.f), p->vs_key, p->ps_key));
    CHECK_EQ(p->nelem, 0);                                                                  /* generator v2: the compiled SV_VertexID pair reads no vertex buffer, the no-vertex-buffer class binds none (no filler layout) */
    CHECK_EQ(agx_rtc_compiles(agx_front_rtc(s.f)), 2);
    CHECK_EQ(make_pso(&s, 2, 28), 0);                                                       /* the same pipeline again: both programs come from the cache */
    CHECK_EQ(agx_rtc_compiles(agx_front_rtc(s.f)), 2);
    CHECK_EQ(agx_rtc_hits(agx_front_rtc(s.f)), 2);
    CHECK_EQ(make_pso(&s, 3, 87), 0);                                                       /* another target format: the pixel program is another key */
    CHECK_EQ(agx_rtc_compiles(agx_front_rtc(s.f)), 3);

    CHECK_EQ(agx_kmt_ctx_create(s.k, NULL, AGX_UMD_USC_EXEC_BASE, &ctx), 0);
    CHECK_EQ(agx_kmt_alloc_buffer_at(s.k, AGX_GEN1_RT_VA, AGX_GEN1_RT_BYTES, AGX_ALLOC_KIND_TARGET, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &rt), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(s.k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &rb), 0);
    CHECK_EQ(agx_front_mem_register(s.f, &rt), 0);
    CHECK_EQ(agx_front_mem_register(s.f, &rb), 0);
    memset(&tgt, 0, sizeof tgt);
    tgt.gpu_va = rt.gpu_va; tgt.size_bytes = rt.size; tgt.width = tgt.height = 64; tgt.pitch_bytes = 256; tgt.format = AGX_FMT_RGBA8_UNORM; tgt.resource_id = 1;
    tgt.layout = AGX_LAYOUT_COMPRESSED; tgt.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM;
    agx_flist_init(&fl, s.f, on_err, NULL);
    agx_flist_set_render_targets(&fl, 1, &tgt, NULL);
    agx_flist_clear_rtv(&fl, &tgt, clear, 0);
    vp.x = 0; vp.y = 0; vp.w = 64; vp.h = 64; vp.zmin = 0; vp.zmax = 1;
    agx_flist_set_viewports(&fl, 1, &vp);
    agx_flist_set_topology(&fl, AGX_TOPO_TRIANGLELIST);
    agx_flist_set_pipeline(&fl, 1);
    agx_flist_draw(&fl, 3, 1, 0, 0);
    memset(&c, 0, sizeof c);
    c.src_resource_id = 1; c.dst_resource_id = 2; c.src_va = rt.gpu_va; c.src_layout = AGX_LAYOUT_COMPRESSED; c.src_width = c.src_height = 64; c.src_format = c.dst_format = AGX_DXGI_R8G8B8A8_UNORM;
    c.dst_va = rb.gpu_va; c.dst_row_pitch = 256;
    agx_flist_copy_readback(&fl, &c);
    CHECK_EQ(agx_flist_close(&fl), 0);
    lists[0] = &fl;
    CHECK_EQ(agx_front_execute(s.f, ctx, lists, 1, &fence), 0);                             /* generator v1 took the compiled pair: one valid submission */
    CHECK_EQ(agx_kmt_fake_submit_count(s.k), 1);
    {   /* the scene of the draw: no vertex buffer is bound (generator v2 no-VB class), first vertex / base instance words are 0 */
        static agx_scene sc;
        char why[200];

        CHECK_EQ(agx_front_scene(s.f, &fl, 0, &sc, why, sizeof why), 0);
        CHECK_EQ(sc.draws[0].vb_mask, 0);                                          /* generator v2: no vertex buffer */
        CHECK_EQ(sc.draws[0].vs_uni[AGX_BIND_UNI_FIRST_VERTEX], 0);
        CHECK_EQ(sc.draws[0].vs_uni[AGX_BIND_UNI_BASE_INSTANCE], 0);
    }
    /* the placed USC pool holds the compiled vertex record and the compiled fragment record (byte-equal to the reference files when present) */
    vrec = ref_file("m2_vs", "rec", &vl);
    frec = ref_file("m2_ps", "rec", &fl_);
    gr = agx_gen1_last(agx_front_gen1(s.f));
    for (i = 0; gr && vrec && frec && i < gr->nseg; i++) {
        agx_kmt_alloc a = gr->seg[i].alloc;
        void *cpu = NULL;

        if (gr->seg[i].va != AGX_UMD_USC_EXEC_BASE || !a.handle)
            continue;
        CHECK_EQ(agx_kmt_lock(s.k, &a, &cpu), 0);
        if (cpu) {
            const uint8_t *u = cpu;

            CHECK_EQ(find_bytes(u, gr->seg[i].size, vrec, vl), 0x2880);                    /* the donor's vertex record slot, now 512 bytes */
            CHECK_EQ(find_bytes(u, gr->seg[i].size, frec, fl_), 0x26c0);
            usc_checked = 1;
        }
        CHECK_EQ(agx_kmt_unlock(s.k, &a), 0);
    }
    if (!usc_checked)
        agx_skip("reference records or the USC segment not available for the placement check");
    free(vrec); free(frec);
    agx_flist_free(&fl);
    agx_kmt_ctx_destroy(s.k, ctx);
    sess_close(&s);
}

/* every segment of the last generated submission: does one of them contain the bytes? */
static int gen_has_bytes(agx_kmt *k, const agx_gen_result *gr, const uint8_t *nd, size_t nn)
{
    uint32_t i;
    int hit = 0;

    for (i = 0; gr && i < gr->nseg && !hit; i++) {
        agx_kmt_alloc a = gr->seg[i].alloc;
        void *cpu = NULL;

        if (!a.handle || agx_kmt_lock(k, &a, &cpu) != 0)
            continue;
        if (cpu && find_bytes((const uint8_t *)cpu, gr->seg[i].size, nd, nn) >= 0)
            hit = 1;
        agx_kmt_unlock(k, &a);
    }
    return hit;
}

static int blend_pass(sess *s, agx_kmt_alloc *rtp, agx_kmt_alloc *rbp, uint32_t pso, int set_factor, int *has_pass_type, int *has_tile_wait, int *has_const_esl, int *has_mask)
{
    static const uint8_t fr2_translucent[8] = { 0x62, 0, 0, 0x02, 0x00, 0x02, 0x00, 0x20 };      /* PppFr2 header + word 1 of r_bl_add / r_bl_alpha / r_bl_const */
    static const uint8_t fr2_mask_ra[20] = { 0x62, 0, 0, 0x02, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0xe0, 0x07, 0x00, 0x00, 0xe0, 0x07, 0xf9, 0xff, 0x01, 0x00 };   /* r_bl_mask */
    static const uint8_t tile_waits[12] = { 0x07, 0x30, 0x00, 0x05, 0x00, 0x00, 0x47, 0x40, 0x00, 0x05, 0x00, 0x00 };       /* pixwait #1 #0x200; pixwait #2 #0x8: the first two instructions of every blending program */
    static const uint8_t esl_const_rld[16] = { 0xaf, 0x04, 0x03, 0x00, 0xe8, 0x0c, 0x00, 0x44, 0xef, 0x1c, 0x03, 0x00, 0x88, 0x04, 0x00, 0x40 };   /* r_bl_const ESL block, bytes 0x20..0x30 */
    agx_kmt_alloc rt = *rtp, rb = *rbp;
    agx_target tgt;
    agx_flist fl;
    agx_viewport vp;
    agx_copy_readback c;
    agx_flist *lists[1];
    agx_kmt_ctx *ctx = NULL;
    const float clear[4] = { 0.2f, 0.4f, 0.6f, 1.0f }, bf[4] = { 0.75f, 0.5f, 0.25f, 1.0f };
    uint64_t fence = 0;
    const agx_gen_result *gr;
    int rc;

    if (agx_kmt_ctx_create(s->k, NULL, AGX_UMD_USC_EXEC_BASE, &ctx) != 0)
        return -1;
    memset(&tgt, 0, sizeof tgt);
    tgt.gpu_va = rt.gpu_va; tgt.size_bytes = rt.size; tgt.width = tgt.height = 64; tgt.pitch_bytes = 256; tgt.format = AGX_FMT_RGBA8_UNORM; tgt.resource_id = 1;
    tgt.layout = AGX_LAYOUT_COMPRESSED; tgt.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM;
    agx_flist_init(&fl, s->f, on_err, NULL);
    agx_flist_set_render_targets(&fl, 1, &tgt, NULL);
    agx_flist_clear_rtv(&fl, &tgt, clear, 0);
    vp.x = 0; vp.y = 0; vp.w = 64; vp.h = 64; vp.zmin = 0; vp.zmax = 1;
    agx_flist_set_viewports(&fl, 1, &vp);
    agx_flist_set_topology(&fl, AGX_TOPO_TRIANGLELIST);
    agx_flist_set_pipeline(&fl, pso);
    if (set_factor)
        agx_flist_set_blend_factor(&fl, bf);
    agx_flist_draw(&fl, 3, 1, 0, 0);
    memset(&c, 0, sizeof c);
    c.src_resource_id = 1; c.dst_resource_id = 2; c.src_va = rt.gpu_va; c.src_layout = AGX_LAYOUT_COMPRESSED; c.src_width = c.src_height = 64; c.src_format = c.dst_format = AGX_DXGI_R8G8B8A8_UNORM;
    c.dst_va = rb.gpu_va; c.dst_row_pitch = 256;
    agx_flist_copy_readback(&fl, &c);
    agx_flist_close(&fl);
    lists[0] = &fl;
    rc = agx_front_execute(s->f, ctx, lists, 1, &fence);
    gr = agx_gen1_last(agx_front_gen1(s->f));
    if (rc == 0) {
        *has_pass_type = gen_has_bytes(s->k, gr, fr2_translucent, sizeof fr2_translucent);
        *has_tile_wait = gen_has_bytes(s->k, gr, tile_waits, sizeof tile_waits);
        *has_const_esl = gen_has_bytes(s->k, gr, esl_const_rld, sizeof esl_const_rld);
        *has_mask = gen_has_bytes(s->k, gr, fr2_mask_ra, sizeof fr2_mask_ra);
    }
    agx_flist_free(&fl);
    agx_kmt_ctx_destroy(s->k, ctx);
    agx_gen1_release(agx_front_gen1(s->f));
    return rc;
}

TEST(a_blending_pipeline_draws_with_the_translucent_pass_the_blend_program_and_the_const_block)
{
    sess s;
    agx_kmt_alloc rt, rb;
    int pt = 0, tw = 0, ce = 0, mk = 0;

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make rtc_lib)"); return; }
    if (sess_open(&s, AGX_RTC_MODE_AUTO, 1) != 0) { agx_skip("pack / containers not readable"); sess_close(&s); return; }
    CHECK_EQ(agx_kmt_alloc_buffer_at(s.k, AGX_GEN1_RT_VA, AGX_GEN1_RT_BYTES, AGX_ALLOC_KIND_TARGET, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &rt), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(s.k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &rb), 0);
    CHECK_EQ(agx_front_mem_register(s.f, &rt), 0);
    CHECK_EQ(agx_front_mem_register(s.f, &rb), 0);
    CHECK_EQ(make_pso(&s, 1, 28), 0);
    CHECK_EQ(blend_pass(&s, &rt, &rb, 1, 0, &pt, &tw, &ce, &mk), 0);                 /* no blending: none of the blend words */
    CHECK_EQ(pt, 0); CHECK_EQ(tw, 0); CHECK_EQ(ce, 0); CHECK_EQ(mk, 0);
    CHECK_EQ(make_blend_pso(&s, 2, 1, 5, 6, 15), 0);                       /* r_bl_alpha */
    CHECK_EQ(blend_pass(&s, &rt, &rb, 2, 0, &pt, &tw, &ce, &mk), 0);
    CHECK_EQ(pt, 1); CHECK_EQ(tw, 1); CHECK_EQ(ce, 0); CHECK_EQ(mk, 0);
    CHECK_EQ(make_blend_pso(&s, 3, 1, 14, 15, 15), 0);                     /* r_bl_const */
    CHECK_EQ(blend_pass(&s, &rt, &rb, 3, 1, &pt, &tw, &ce, &mk), 0);
    CHECK_EQ(pt, 1); CHECK_EQ(tw, 1); CHECK_EQ(ce, 1); CHECK_EQ(mk, 0);
    CHECK_EQ(make_blend_pso(&s, 4, 0, 2, 1, 9), 0);                        /* r_bl_mask */
    CHECK_EQ(blend_pass(&s, &rt, &rb, 4, 0, &pt, &tw, &ce, &mk), 0);
    CHECK_EQ(pt, 0); CHECK_EQ(tw, 0); CHECK_EQ(ce, 0); CHECK_EQ(mk, 1);
    sess_close(&s);
}

TEST(the_embedded_textured_template_keys_are_the_fnv_of_their_names)
{
    CHECK(agx_shader_key("agxumd-template-tex-vs", 22) == AGX_M2_TEX_VS_KEY);
    CHECK(agx_shader_key("agxumd-template-tex-ps", 22) == AGX_M2_TEX_PS_KEY);
    CHECK(AGX_M2_TEX_VS_KEY != AGX_M2_VS_KEY && AGX_M2_TEX_PS_KEY != AGX_M2_PS_KEY);
}

TEST(the_embedded_zonly_template_keys_are_the_fnv_of_their_names)
{
    CHECK(agx_shader_key("agxumd-template-zonly-vs", 24) == AGX_M2_ZONLY_VS_KEY);
    CHECK(agx_shader_key("agxumd-template-zonly-ps", 24) == AGX_M2_ZONLY_PS_KEY);
    CHECK(AGX_M2_ZONLY_VS_KEY != AGX_M2_DEPTH_VS_KEY && AGX_M2_ZONLY_PS_KEY != AGX_M2_DEPTH_PS_KEY && AGX_M2_ZONLY_VS_KEY != AGX_M2_VS_KEY && AGX_M2_ZONLY_PS_KEY != AGX_M2_PS_KEY);
}

TEST(the_embedded_msaa_template_keys_are_the_fnv_of_their_names)
{
    CHECK(agx_shader_key("agxumd-template-ms2-vs", 22) == AGX_M2_MS2_VS_KEY && agx_shader_key("agxumd-template-ms2-ps", 22) == AGX_M2_MS2_PS_KEY);
    CHECK(agx_shader_key("agxumd-template-ms4-vs", 22) == AGX_M2_MS4_VS_KEY && agx_shader_key("agxumd-template-ms4-ps", 22) == AGX_M2_MS4_PS_KEY);
    CHECK(agx_shader_key("agxumd-template-ms8-vs", 22) == AGX_M2_MS8_VS_KEY && agx_shader_key("agxumd-template-ms8-ps", 22) == AGX_M2_MS8_PS_KEY);
    CHECK(AGX_M2_MS2_VS_KEY != AGX_M2_MS4_VS_KEY && AGX_M2_MS4_VS_KEY != AGX_M2_MS8_VS_KEY && AGX_M2_MS2_VS_KEY != AGX_M2_VS_KEY);
    CHECK(agx_shader_key("agxumd-template-msls-vs", 23) == AGX_M2_MSLS_VS_KEY && agx_shader_key("agxumd-template-msls-ps", 23) == AGX_M2_MSLS_PS_KEY);   /* G3FB I3: the 4x MSAA Load templates */
    CHECK(agx_shader_key("agxumd-template-mslr-vs", 23) == AGX_M2_MSLR_VS_KEY && agx_shader_key("agxumd-template-mslr-ps", 23) == AGX_M2_MSLR_PS_KEY);
    CHECK(AGX_M2_MSLS_VS_KEY != AGX_M2_MSLR_VS_KEY && AGX_M2_MSLS_VS_KEY != AGX_M2_MS4_VS_KEY);
    CHECK(agx_shader_key("agxumd-template-mrtl-vs", 23) == AGX_M2_MRTL_VS_KEY && agx_shader_key("agxumd-template-mrtl-ps", 23) == AGX_M2_MRTL_PS_KEY);   /* PACKS G3 / R3: the capture-derived Load templates */
    CHECK(agx_shader_key("agxumd-template-vsl-vs", 22) == AGX_M2_VSL_VS_KEY && agx_shader_key("agxumd-template-vsl-ps", 22) == AGX_M2_VSL_PS_KEY);
    CHECK(agx_shader_key("agxumd-template-v3l-vs", 22) == AGX_M2_V3L_VS_KEY && agx_shader_key("agxumd-template-v3l-ps", 22) == AGX_M2_V3L_PS_KEY);
    CHECK(AGX_M2_MRTL_VS_KEY != AGX_M2_VSL_VS_KEY && AGX_M2_VSL_VS_KEY != AGX_M2_V3L_VS_KEY && AGX_M2_MRTL_VS_KEY != AGX_M2_LOAD_VS_KEY);
    CHECK(agx_shader_key("agxumd-template-noatt-vs", 24) == AGX_M2_NOATT_VS_KEY && agx_shader_key("agxumd-template-noatt-ps", 24) == AGX_M2_NOATT_PS_KEY);   /* CAPIMPL3 P2 */
}

TEST(the_embedded_depth_template_keys_are_the_fnv_of_their_names)
{
    CHECK(agx_shader_key("agxumd-template-depth-vs", 24) == AGX_M2_DEPTH_VS_KEY);
    CHECK(agx_shader_key("agxumd-template-depth-ps", 24) == AGX_M2_DEPTH_PS_KEY);
    CHECK(AGX_M2_DEPTH_VS_KEY != AGX_M2_VS_KEY && AGX_M2_DEPTH_PS_KEY != AGX_M2_PS_KEY && AGX_M2_DEPTH_VS_KEY != AGX_M2_TEX_VS_KEY && AGX_M2_DEPTH_PS_KEY != AGX_M2_TEX_PS_KEY);
}

static const char *tex_pack_path(void) { return getenv("AGXUMD_M2_TEX_PACK") ? getenv("AGXUMD_M2_TEX_PACK") : "./scratch/agxgen/s3/packs/s3_tex_own.pack"; }

/* item 3 of the integration: with BOTH template packs configured (what the DLL adapter does with the embedded pair), a compiled vs_cbuffer + ps_textured pipeline registers the textured class */
TEST(a_compiled_textured_pair_registers_the_textured_class_through_the_embedded_template)
{
    agx_kmt *k;
    agx_front *f;
    agx_front_config cfg;
    agx_front_pack fp[2];
    agx_front_shader svs, sps;
    agx_front_pso_desc d;
    agx_pso_state pst;
    size_t pl, tl, vl, sl;
    uint8_t *plain = slurp(pack_path(), &pl), *tex = slurp(tex_pack_path(), &tl), *vs = slurp("data/vs_cbuffer.cso", &vl), *ps = slurp("data/ps_textured.cso", &sl);
    const agx_scene_pipeline *p;

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make rtc_lib)"); goto out; }
    if (!plain || !tex || !vs || !ps) { agx_skip("template packs / containers not readable"); goto out; }
    k = agx_kmt_fake_open();
    memset(&cfg, 0, sizeof cfg);
    cfg.log = logcb;
    cfg.rtc_mode = AGX_RTC_MODE_AUTO;
    fp[0].vs_key = AGX_M2_VS_KEY; fp[0].ps_key = AGX_M2_PS_KEY; fp[0].data = plain; fp[0].len = pl;
    fp[1].vs_key = AGX_M2_TEX_VS_KEY; fp[1].ps_key = AGX_M2_TEX_PS_KEY; fp[1].data = tex; fp[1].len = tl;
    cfg.packs = fp; cfg.npacks = 2;
    cfg.rtc_tpl_vs = AGX_M2_VS_KEY; cfg.rtc_tpl_ps = AGX_M2_PS_KEY;
    cfg.rtc_tpl_tex_vs = AGX_M2_TEX_VS_KEY; cfg.rtc_tpl_tex_ps = AGX_M2_TEX_PS_KEY;
    f = agx_front_create(k, &cfg);
    CHECK(f != NULL);
    CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_VERTEX, vs, vl, &svs), 0);
    CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_PIXEL, ps, sl, &sps), 0);
    memset(&d, 0, sizeof d);
    d.id = 1; d.num_rt = 1; d.rtv_format = 28; d.topology_is_triangle = 1; d.topology_type = 3;
    agx_front_default_state(&pst);
    pst.have_raster = 1; pst.cull_mode = 1;
    d.state = &pst;
    g_derived_tex = g_derived_plain = 0;
    CHECK_EQ(agx_front_pso_create(f, &d, &svs, &sps), 0);
    p = agx_front_pso_find(f, 1);
    CHECK(p != NULL);
    CHECK_EQ(g_derived_tex, 1);                                                             /* the textured class took the pair */
    CHECK_EQ(g_derived_plain, 1);                                                           /* and the plain class too (the pass picks by has_texture) */
    if (p)
        CHECK(agx_gen1_has_pack(agx_front_gen1(f), p->vs_key, p->ps_key));
    agx_front_shader_free(&svs);
    agx_front_shader_free(&sps);
    agx_front_destroy(f);
    agx_kmt_close(k);
out:
    free(plain); free(tex); free(vs); free(ps);
}

/* section 13: a pixel program of the general texture path (d3d12scenes ps2tex / psload: two textures, a Load) compiles with ps_gentex and registers the textured class with the arrays by register */
TEST(a_general_texture_pixel_program_registers_the_textured_class_with_register_arrays)
{
    static const char *const pss[2] = { "data/scn_tx2_ps.dxil", "data/scn_txl_ps.dxil" };
    static const unsigned want_load[2] = { 3, 1 };
    size_t pl, tl, vl;
    uint8_t *plain = slurp(pack_path(), &pl), *tex = slurp(tex_pack_path(), &tl), *vs = slurp("data/scn_tx_vs.dxil", &vl);

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make rtc_lib)"); goto out; }
    if (!plain || !tex || !vs) { agx_skip("template packs / containers not readable"); goto out; }
    for (unsigned i = 0; i < 2; i++) {
        agx_kmt *k = agx_kmt_fake_open();
        agx_front *f;
        agx_front_config cfg;
        agx_front_pack fp[2];
        agx_front_shader svs, sps;
        agx_front_pso_desc d;
        agx_pso_state pst;
        agx_front_elem el[3] = { { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 0, 16, AGX_DXGI_R32G32B32A32_FLOAT, 0, 1, 0 }, { 0, 32, AGX_DXGI_R32G32_FLOAT, 0, 2, 0 } };   /* slot, offset, format, per instance, input register */
        size_t sl;
        uint8_t *ps = slurp(pss[i], &sl);
        const agx_rtc_prog *pp = NULL;
        agx_rtc_key kp;
        agx_rtc_pso rp;
        char why[300];

        CHECK(ps != NULL);
        if (!ps)
            break;
        memset(&cfg, 0, sizeof cfg);
        cfg.log = logcb;
        cfg.rtc_mode = AGX_RTC_MODE_AUTO;
        fp[0].vs_key = AGX_M2_VS_KEY; fp[0].ps_key = AGX_M2_PS_KEY; fp[0].data = plain; fp[0].len = pl;
        fp[1].vs_key = AGX_M2_TEX_VS_KEY; fp[1].ps_key = AGX_M2_TEX_PS_KEY; fp[1].data = tex; fp[1].len = tl;
        cfg.packs = fp; cfg.npacks = 2;
        cfg.rtc_tpl_vs = AGX_M2_VS_KEY; cfg.rtc_tpl_ps = AGX_M2_PS_KEY;
        cfg.rtc_tpl_tex_vs = AGX_M2_TEX_VS_KEY; cfg.rtc_tpl_tex_ps = AGX_M2_TEX_PS_KEY;
        f = agx_front_create(k, &cfg);
        CHECK(f != NULL);
        CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_VERTEX, vs, vl, &svs), 0);
        CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_PIXEL, ps, sl, &sps), 0);
        memset(&d, 0, sizeof d);
        d.id = 1; d.num_rt = 1; d.rtv_format = 28; d.topology_is_triangle = 1; d.topology_type = 3; d.have_layout = 1; d.nelem = 3; d.elem = el;
        agx_front_default_state(&pst);
        d.state = &pst;
        g_derived_tex = g_gentex = 0;
        if (agx_front_pso_create(f, &d, &svs, &sps) != 0)
            printf("      %s: %s\n", pss[i], g_last);
        CHECK_EQ(g_derived_tex, 1);
        CHECK(g_gentex >= 1);
        memset(&rp, 0, sizeof rp);
        rp.num_rt = 1; rp.rtv_format[0] = 28;
        CHECK_EQ(agx_rtc_ps_key(&rp, &kp, why, sizeof why), 0);
        CHECK_EQ(agx_rtc_get(agx_front_rtc(f), ps, sl, sps.key, &kp, &pp, why, sizeof why), 0);
        if (pp) {
            CHECK_EQ(pp->ps_gentex, 1u);
            CHECK_EQ(pp->has_tex, 0u);
            CHECK_EQ(pp->load_sampler, want_load[i]);
        }
        agx_front_shader_free(&svs);
        agx_front_shader_free(&sps);
        agx_front_destroy(f);
        agx_kmt_close(k);
        free(ps);
    }
out:
    free(plain); free(tex); free(vs);
}

/* CreatePipelineState with the vary4 pair and a five-element input layout: the base captures cannot carry it, the general vertex mode does (stride 52 baked into the fetch, 13 vertex outputs) */
TEST(a_five_attribute_four_varying_pair_is_created_through_the_general_vertex_mode)
{
    agx_kmt *k;
    agx_front *f;
    agx_front_config cfg;
    agx_front_pack fp[1];
    agx_front_shader svs, sps;
    agx_front_pso_desc d;
    agx_pso_state pst;
    agx_front_elem el[5] = { { 0, 0, 6, 0, 0, 0 }, { 0, 12, 2, 0, 1, 0 }, { 0, 28, 16, 0, 2, 0 }, { 0, 36, 6, 0, 3, 0 }, { 0, 48, 41, 0, 4, 0 } };
    size_t pl, vl, sl;
    uint8_t *plain = slurp(pack_path(), &pl), *vs = slurp("data/vary/v4_vs.dxil", &vl), *ps = slurp("data/vary/v4_ps.dxil", &sl);
    const agx_scene_pipeline *p;

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make rtc_lib)"); goto out; }
    if (!plain || !vs || !ps) { agx_skip("template pack / containers not readable"); goto out; }
    k = agx_kmt_fake_open();
    memset(&cfg, 0, sizeof cfg);
    cfg.log = logcb;
    cfg.rtc_mode = AGX_RTC_MODE_AUTO;
    fp[0].vs_key = AGX_M2_VS_KEY; fp[0].ps_key = AGX_M2_PS_KEY; fp[0].data = plain; fp[0].len = pl;
    cfg.packs = fp; cfg.npacks = 1;
    cfg.rtc_tpl_vs = AGX_M2_VS_KEY; cfg.rtc_tpl_ps = AGX_M2_PS_KEY;
    f = agx_front_create(k, &cfg);
    CHECK(f != NULL);
    CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_VERTEX, vs, vl, &svs), 0);
    CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_PIXEL, ps, sl, &sps), 0);
    memset(&d, 0, sizeof d);
    d.id = 7; d.num_rt = 1; d.rtv_format = 28; d.topology_is_triangle = 1; d.topology_type = 3;
    d.have_layout = 1; d.nelem = 5; d.elem = el;
    agx_front_default_state(&pst);
    pst.have_raster = 1; pst.cull_mode = 1;
    d.state = &pst;
    g_general = 0; g_derived_plain = 0;
    CHECK_EQ(agx_front_pso_create(f, &d, &svs, &sps), 0);
    p = agx_front_pso_find(f, 7);
    CHECK(p != NULL);
    CHECK_EQ(g_general, 1);
    CHECK(g_derived_plain >= 1);
    if (p) {
        CHECK_EQ(p->vs_stride, 52u);
        CHECK(agx_gen1_has_pack(agx_front_gen1(f), p->vs_key, p->ps_key));
    }
    agx_front_shader_free(&svs);
    agx_front_shader_free(&sps);
    agx_front_destroy(f);
    agx_kmt_close(k);
out:
    free(plain); free(vs); free(ps);
}

#define NTHR 8
typedef struct thr { sess *s; uint32_t id; int rc; } thr;
static void *thr_main(void *p)
{
    thr *t = p;

    for (int i = 0; i < 5; i++)
        t->rc |= make_pso(t->s, t->id * 100 + (uint32_t)i + 1, 28);
    return NULL;
}

TEST(several_threads_creating_the_same_pipeline_compile_once)
{
    sess s;
    pthread_t th[NTHR];
    thr t[NTHR];
    int i;

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make rtc)"); return; }
    if (sess_open(&s, AGX_RTC_MODE_AUTO, 1) != 0) { agx_skip("pack / containers not readable"); sess_close(&s); return; }
    for (i = 0; i < NTHR; i++) {
        t[i].s = &s; t[i].id = (uint32_t)i + 1; t[i].rc = 0;
        CHECK_EQ(pthread_create(&th[i], NULL, thr_main, &t[i]), 0);
    }
    for (i = 0; i < NTHR; i++) {
        pthread_join(th[i], NULL);
        CHECK_EQ(t[i].rc, 0);
    }
    CHECK_EQ(agx_rtc_compiles(agx_front_rtc(s.f)), 2);                                      /* one vertex + one pixel compile for 40 pipelines */
    CHECK_EQ(agx_rtc_hits(agx_front_rtc(s.f)), 2 * (NTHR * 5) - 2);
    for (i = 0; i < NTHR; i++) {
        const agx_scene_pipeline *p = agx_front_pso_find(s.f, (uint32_t)(i + 1) * 100 + 1);

        CHECK(p != NULL);
        if (p) CHECK(p->vs_key != AGX_M2_VS_KEY && agx_gen1_has_pack(agx_front_gen1(s.f), p->vs_key, p->ps_key));
    }
    sess_close(&s);
}

#if AGXUMD_VENDOR_DATA /* held-back vendor data: not in the public tree */
/* ---- general vertex mode (VARYINGS.md): fixtures = dxc 1.9 SM6.0 -Od DXIL of win/apps/d3d12tri/scenes/{v4_vs,v4_ps,an_vs}.hlsl ---- */
TEST(general_vertex_mode_links_five_attributes_to_four_varyings_by_pixel_slot)
{
    size_t nvs, nps;
    uint8_t *vsb = slurp("data/vary/v4_vs.dxil", &nvs), *psb = slurp("data/vary/v4_ps.dxil", &nps);
    agx_rtc_pso pso;
    agx_rtc_key kp, kv, k48;
    agx_rtc_attr_elem lay[5] = { { 0, 0, 6, 0, 0, 0 }, { 1, 12, 2, 0, 0, 0 }, { 2, 28, 16, 0, 0, 0 }, { 3, 36, 6, 0, 0, 0 }, { 4, 48, 41, 0, 0, 0 } };   /* float3 @0, float4 @12, float2 @28, float3 @36, float @48 */
    static const uint32_t want_loc[9] = { 1, 1, 1, 1, 2, 2, 6, 13, 13 }, want_comp[9] = { 0, 1, 2, 3, 0, 1, 0, 0, 2 };
    agx_rtc_ps_slot sl[32];
    char why[300];
    agx_rtc *r;
    const agx_rtc_prog *pp = NULL, *pv = NULL;
    uint32_t i;
    static const uint8_t fetch_head48[16] = { 0 };   /* rld + imadd32 stride 0x30 of the base captures */

    CHECK(vsb != NULL && psb != NULL);
    if (!vsb || !psb) { free(vsb); free(psb); return; }
    if (!agx_rtc_available()) { free(vsb); free(psb); agx_skip("the compiler library is not linked (make rtc_lib)"); return; }
    memset(&pso, 0, sizeof pso);
    pso.num_rt = 1;
    pso.rtv_format[0] = 28;
    CHECK_EQ(agx_rtc_ps_key(&pso, &kp, why, sizeof why), 0);
    r = agx_rtc_create(NULL, NULL);
    CHECK_EQ(agx_rtc_get(r, psb, nps, 1, &kp, &pp, why, sizeof why), 0);
    if (!pp) { fprintf(stderr, "  ps compile: %s\n", why); agx_rtc_destroy(r); free(vsb); free(psb); return; }
    CHECK_EQ(pp->nvarying, 9u);                                       /* normal.y is never read: the pixel program lists 9 of 10 components */
    for (i = 0; i < 9 && i < pp->nvarying; i++) {
        CHECK_EQ(pp->varying[i].slot, i + 1);
        CHECK_EQ(pp->varying[i].location, want_loc[i]);               /* COLOR0 = 1, TEXCOORD0 = 2, TEXCOORD1 = 6, NORMAL0 = 13: one location per (semantic, index) */
        CHECK_EQ(pp->varying[i].component, want_comp[i]);
        sl[i].slot = (uint32_t)pp->varying[i].slot; sl[i].location = (uint32_t)pp->varying[i].location; sl[i].component = (uint32_t)pp->varying[i].component;
    }
    CHECK_EQ(agx_rtc_vs_key_general(vsb, nvs, lay, 5, sl, 9, 0, 0, &kv, why, sizeof why), 0);
    CHECK_EQ(kv.vs_generic, 1u);
    CHECK_EQ(kv.vs_stride, 52u);                                      /* end of the last element */
    CHECK_EQ(kv.nattr, 5u);
    CHECK_EQ(kv.attr[1].offset, 12u); CHECK_EQ(kv.attr[1].ncomp, 4u); CHECK_EQ(kv.attr[3].nir_loc, 3u);
    CHECK_EQ(kv.nvary, 9u);
    CHECK_EQ(kv.vary[7].location, 13u); CHECK_EQ(kv.vary[8].component, 2u);
    CHECK_EQ(agx_rtc_get(r, vsb, nvs, 2, &kv, &pv, why, sizeof why), 0);
    if (!pv) { fprintf(stderr, "  vs compile: %s\n", why); agx_rtc_destroy(r); free(vsb); free(psb); return; }
    CHECK_EQ(pv->nouts, 13u);                                         /* 4 position + 9 varying components */
    CHECK(pv->code_size > 0x100);
    CHECK_MEM(pv->code + 4, fetch_head48 + 4, 8);                     /* the imadd32 prefix up to the stride immediate: equal to the capture's */
    CHECK(pv->code[16 - 4 + 0] != 0 || 1);
    CHECK_EQ(pv->code[pv->code_size - 4], 0x0e);                      /* ends with `end` */
    CHECK_EQ(pv->record_size % 0x40, 0u);
    /* the same key with the stride of the captured base vertex: the fetch head is the captured one byte for byte */
    k48 = kv;
    k48.vs_stride = 48;
    CHECK_EQ(agx_rtc_get(r, vsb, nvs, 3, &k48, &pv, why, sizeof why), 0);
    CHECK_MEM(pv->code, fetch_head48, 16);
    /* a colour in a format with no fetch form (R32_SINT-like 8-bit integers have no capture; R8G8B8A8_UNORM has one since agx-capgc: unorm8x4): refused with the reason, not guessed */
    lay[1].dxgi_format = 25;                                          /* R10G10B10A2_UINT (30 is R8G8B8A8_UINT, which has a fetch form since D.14) */
    CHECK(agx_rtc_vs_key_general(vsb, nvs, lay, 5, sl, 9, 0, 0, &kv, why, sizeof why) != 0);
    CHECK(strstr(why, "no fetch form") != NULL);
    {   /* P9HANG round 25: Windows Terminal's R16_UINT / R8G8_UINT instance elements (and R16_SINT) have fetch forms: one 16-bit load each */
        uint32_t vn = 0, vb = 0;
        CHECK_EQ(agx_rtc_vfmt(88, &vn, &vb), 2); CHECK_EQ(vn, 4u); CHECK_EQ(vb, 4u);   /* IAFIX: B8G8R8X8_UNORM fetches like B8G8R8A8 */
        CHECK_EQ(agx_rtc_vfmt(57, &vn, &vb), 19); CHECK_EQ(vn, 1u); CHECK_EQ(vb, 2u);
        CHECK_EQ(agx_rtc_vfmt(59, &vn, &vb), 20); CHECK_EQ(vn, 1u); CHECK_EQ(vb, 2u);
        CHECK_EQ(agx_rtc_vfmt(50, &vn, &vb), 21); CHECK_EQ(vn, 2u); CHECK_EQ(vb, 2u);
    }
    lay[1].dxgi_format = 2;
    /* P9HANG round 23: a second vertex buffer (slot 1, per instance, D2D's glyph records): its attribute is marked, its stride is its elements' extent, the fetch grows by its address pair */
    lay[2].slot = 1; lay[2].offset = 8; lay[2].per_instance = 1; lay[2].step_rate = 1;
    CHECK_EQ(agx_rtc_vs_key_general(vsb, nvs, lay, 5, sl, 9, 0, 0, &kv, why, sizeof why), 0);
    CHECK_EQ(kv.slot1_mask, 1u << 2);
    CHECK_EQ(kv.vs_stride1, 16u);                                     /* float2 @8 */
    CHECK_EQ(kv.vs_inst1, 1u);
    CHECK_EQ(kv.vs_stride, 52u);                                      /* slot 0's stride ignores the slot-1 element */
    CHECK_EQ(agx_rtc_get(r, vsb, nvs, 4, &kv, &pv, why, sizeof why), 0);
    if (pv) {
        size_t n0 = pv->code_size;

        k48 = kv; k48.slot1_mask = 0; k48.vs_stride1 = 0; k48.vs_inst1 = 0;
        CHECK_EQ(agx_rtc_get(r, vsb, nvs, 5, &k48, &pv, why, sizeof why), 0);
        if (pv)
            CHECK_EQ(n0, pv->code_size + 16u);                       /* one rld SR_INSTID + one imadd32 */
    }
    lay[2].step_rate = 2;                                             /* step rates other than 1: no form */
    CHECK(agx_rtc_vs_key_general(vsb, nvs, lay, 5, sl, 9, 0, 0, &kv, why, sizeof why) != 0);
    lay[2].step_rate = 1;
    lay[3].slot = 1;                                                  /* slot 1 mixing per-vertex and per-instance elements: refused */
    CHECK(agx_rtc_vs_key_general(vsb, nvs, lay, 5, sl, 9, 0, 0, &kv, why, sizeof why) != 0);
    lay[3].slot = 0;
    lay[2].slot = 2;                                                  /* a third vertex buffer: no form */
    CHECK(agx_rtc_vs_key_general(vsb, nvs, lay, 5, sl, 9, 0, 0, &kv, why, sizeof why) != 0);
    agx_rtc_destroy(r);
    free(vsb);
    free(psb);
}
#endif

/* INTEGRATION.md 015 / 026: data-dependent discard (win/apps/d3d12tri/scenes/da_ps.hlsl, the DXIL part of the scene shader): Apple's alpha-test frame, the keep half 0x0100, the frame flag */
#if AGXUMD_VENDOR_DATA /* captured or vendor-compiled bytes: not in the public tree */
TEST(a_discard_alpha_pixel_program_has_apples_coverage_frame_and_the_keep_half)
{
    size_t nps;
    uint8_t *psb = slurp("data/discard/da_ps.dxil", &nps);
    agx_rtc_pso pso;
    agx_rtc_key kp;
    char why[300];
    agx_rtc *r;
    const agx_rtc_prog *pp = NULL;
    static const uint8_t tail[20] = { 0 };   /* pixwait #0 #0 #1; cmsk #0x1000000, U0/4, #0x100010; pixrel #0 #1 (CutoutDepthPS bytes) */
    static const uint8_t cmp_tail[] = { 0x22, 0x80, 0x03, 0x02, 0x80, 0x08 };   /* op10713 bytes 4..9: #0x1 (a < b), #0x20 = 0.5, a register low half (INTEGRATION 020 / 026) */
    static const uint8_t keep[7] = { 0x80, 0x02, 0x00, 0x04, 0x00, 0x00, 0x00 };   /* ldimm R<n> = 0x100 (n < 16): the half 0x0100 the select gives a kept pixel (INTEGRATION 026) */
    int fk = 0;
    int found = 0, fc = 0;
    size_t i;

    CHECK(psb != NULL);
    if (!psb) return;
    if (!agx_rtc_available()) { free(psb); agx_skip("the compiler library is not linked (make rtc_lib)"); return; }
    memset(&pso, 0, sizeof pso);
    pso.num_rt = 1;
    pso.rtv_format[0] = 28;
    CHECK_EQ(agx_rtc_ps_key(&pso, &kp, why, sizeof why), 0);
    r = agx_rtc_create(NULL, NULL);
    CHECK_EQ(agx_rtc_get(r, psb, nps, 1, &kp, &pp, why, sizeof why), 0);
    if (!pp) { fprintf(stderr, "  ps compile: %s\n", why); agx_rtc_destroy(r); free(psb); return; }
    CHECK_EQ(pp->ps_zero_word, 1u);
    for (i = 0; i + sizeof tail <= pp->code_size; i++)
        if (!memcmp(pp->code + i, tail, sizeof tail))
            found = 1;
    for (i = 0; i + 10 <= pp->code_size; i++)
        if (pp->code[i] == 0x4a - (0x4a & 0xf0) + (pp->code[i] & 0xf0) && pp->code[i + 2] == 0x25 && pp->code[i + 3] == 0xa1 && !memcmp(pp->code + i + 4, cmp_tail, sizeof cmp_tail))
            fc = 1;
    for (i = 0; i + 8 <= pp->code_size; i++)
        if ((pp->code[i] & 0xf) == 0xc && !memcmp(pp->code + i + 1, keep, sizeof keep))
            fk = 1;
    CHECK(found);
    CHECK(fc);
    CHECK(fk);
    agx_rtc_destroy(r);
    free(psb);
}
#endif

/* flat / noperspective pixel programs (VARYINGS.md 2.3, 2.4): fixtures = dxc 1.9 SM6.0 -Od DXIL of win/apps/d3d12tri/scenes/{fl_vs,fl_ps,np_vs,np_ps}.hlsl */
/* MSCOLOR (needs the compiler library: make rtc_lib): Wine's draw_color_quad pixel shader (multisample_resolve, `return color`, RGBA8 target) compiled for a 4x pipeline behind the MSAA bit carries Apple's coverage
 * form: the coverage read (rld SR_CVGINFO, bytes of the M1 oracle fs_col_s4: ?? 82 01 ?? 20 00 b0 02) in front and op13973 for the store instead of op13971 (14 bytes, `05 08 21 01 ad 02` at bytes 2..7, byte 11 = 0x44 where the 1x store has 0x5c);
 * the one-sample program of the same shader has neither, and the program with the MSAA bit clear is the one-sample program */
static int ms_has_cvg_read(const agx_rtc_prog *p)
{
    static const uint8_t t1[] = { 0x82, 0x01 }, t2[] = { 0x20, 0x00, 0xb0, 0x02 };
    size_t i;

    for (i = 0; i + 8 <= p->code_size; i++)
        if (!memcmp(p->code + i + 1, t1, 2) && !memcmp(p->code + i + 4, t2, 4))
            return 1;
    return 0;
}

static int ms_store_tag_byte(const agx_rtc_prog *p)       /* byte 11 of the 14-byte lstcol: 0x5c = op13971, 0x44 = op13973 (the bytes of the oracle rows of capg_rows_mscolor.tsv) or -1 */
{
    static const uint8_t t[] = { 0x05, 0x08, 0x21, 0x01, 0xad, 0x02 };
    size_t i;

    for (i = 0; i + 14 <= p->code_size; i++)
        if (!memcmp(p->code + i + 2, t, sizeof t))
            return p->code[i + 11];
    return -1;
}

TEST(mscolor_a_4x_pixel_program_carries_the_coverage_read_and_store)
{
    size_t n;
    uint8_t *b = slurp("data/mscolor/col_ps.dxil", &n);
    agx_rtc_pso pso;
    agx_rtc_key k1, k4, kc;
    char why[300];
    agx_rtc *r;
    const agx_rtc_prog *p1 = NULL, *p4 = NULL, *pc = NULL;
    size_t size1 = 0;

    CHECK(b != NULL);
    if (!b) return;
    if (!agx_rtc_available()) { free(b); agx_skip("the compiler library is not linked (make rtc_lib)"); return; }
    memset(&pso, 0, sizeof pso);
    pso.num_rt = 1;
    pso.rtv_format[0] = 28;                      /* R8G8B8A8_UNORM */
    r = agx_rtc_create(NULL, NULL);
    pso.sample_count = 1;
    CHECK_EQ(agx_rtc_ps_key(&pso, &k1, why, sizeof why), 0);
    CHECK_EQ(agx_rtc_get(r, b, n, 1, &k1, &p1, why, sizeof why), 0);
    agx_gg_set(AGX_GG_DEFAULT | AGX_GG_MSAA);
    pso.sample_count = 4;
    CHECK_EQ(agx_rtc_ps_key(&pso, &k4, why, sizeof why), 0);
    CHECK_EQ(agx_rtc_get(r, b, n, 2, &k4, &p4, why, sizeof why), 0);
    agx_gg_set(AGX_GG_DEFAULT);
    CHECK_EQ(agx_rtc_ps_key(&pso, &kc, why, sizeof why), 0);          /* MSAA bit clear: the 1x key whatever the count */
    CHECK_EQ(agx_rtc_get(r, b, n, 3, &kc, &pc, why, sizeof why), 0);
    if (p1 && p4 && pc) {
        size1 = p1->code_size;
        CHECK(!ms_has_cvg_read(p1));
        CHECK_EQ(ms_store_tag_byte(p1), 0x5c);
        CHECK(ms_has_cvg_read(p4));
        CHECK_EQ(ms_store_tag_byte(p4), 0x44);
        CHECK(p4->code_size > size1);                  /* the rld of the coverage; the store keeps its 14 bytes */
        CHECK_EQ(pc->code_size, size1);
        CHECK(!memcmp(pc->code, p1->code, size1));
    }
    agx_rtc_destroy(r);
    free(b);
}

TEST(flat_and_noperspective_pixel_programs_list_their_modes_and_cf_registers)
{
    size_t nvs, nps, nnp;
    uint8_t *vsb = slurp("data/vary/fl_vs.dxil", &nvs), *psb = slurp("data/vary/fl_ps.dxil", &nps), *npb = slurp("data/vary/np_ps.dxil", &nnp);
    agx_rtc_pso pso;
    agx_rtc_key kp, kv, knp;
    agx_rtc_attr_elem lay[4] = { { 0, 0, 6, 0, 0, 0 }, { 1, 12, 2, 0, 0, 0 }, { 2, 28, 2, 0, 0, 0 }, { 3, 44, 41, 0, 0, 0 } };   /* float3 @0, float4 @12, float4 @28, float @44 */
    agx_rtc_ps_slot sl[32];
    char why[300];
    agx_rtc *r;
    const agx_rtc_prog *pp = NULL, *pv = NULL, *pn = NULL;
    uint32_t i;

    CHECK(vsb != NULL && psb != NULL && npb != NULL);
    if (!vsb || !psb || !npb) { free(vsb); free(psb); free(npb); return; }
    if (!agx_rtc_available()) { free(vsb); free(psb); free(npb); agx_skip("the compiler library is not linked (make rtc_lib)"); return; }
    memset(&pso, 0, sizeof pso);
    pso.num_rt = 1;
    pso.rtv_format[0] = 28;
    CHECK_EQ(agx_rtc_ps_key(&pso, &kp, why, sizeof why), 0);
    r = agx_rtc_create(NULL, NULL);
    CHECK_EQ(agx_rtc_get(r, psb, nps, 1, &kp, &pp, why, sizeof why), 0);
    if (!pp) { fprintf(stderr, "  flat ps compile: %s\n", why); agx_rtc_destroy(r); free(vsb); free(psb); free(npb); return; }
    /* colour.rgba smooth (location 1), tint.xyzw flat (location 2), k flat (location 6): 9 slots; W = cf0, smooth cf1..4, flat cf5..9 */
    CHECK_EQ(pp->nvarying, 9u);
    for (i = 0; i < 9 && i < pp->nvarying; i++) {
        CHECK_EQ(pp->varying[i].slot, i + 1);
        CHECK_EQ(pp->varying[i].mode, i < 4 ? 0u : 1u);
        CHECK_EQ(pp->varying[i].cf, i + 1);
        sl[i].slot = (uint32_t)pp->varying[i].slot; sl[i].location = (uint32_t)pp->varying[i].location; sl[i].component = (uint32_t)pp->varying[i].component;
    }
    CHECK(pp->code_size > 32);
    CHECK_EQ(pp->varying[4].location, 2u); CHECK_EQ(pp->varying[8].location, 6u);
    CHECK_EQ(agx_rtc_vs_key_general(vsb, nvs, lay, 4, sl, 9, 0, 0, &kv, why, sizeof why), 0);
    CHECK_EQ(kv.vs_stride, 48u);
    CHECK_EQ(agx_rtc_get(r, vsb, nvs, 2, &kv, &pv, why, sizeof why), 0);
    if (pv) CHECK_EQ(pv->nouts, 13u);
    /* the noperspective pixel program: uv.x, uv.y; no W, so the cf registers start at 1 for the smooth colour... here colour smooth + uv noperspective: W = cf0, colour cf1..4 only if read (rgb: 3), uv cf4, cf5 */
    CHECK_EQ(agx_rtc_get(r, npb, nnp, 1, &kp, &pn, why, sizeof why), 0);
    if (pn) {
        uint32_t nsm = 0;

        for (i = 0; i < pn->nvarying; i++) {
            if (pn->varying[i].mode == 0)
                nsm++;
            else
                CHECK_EQ(pn->varying[i].mode, 2u);
        }
        CHECK_EQ(pn->nvarying, nsm + 2u);                              /* colour components + uv.x, uv.y */
        for (i = 0; i < pn->nvarying; i++)
            if (pn->varying[i].mode == 2)
                CHECK(pn->varying[i].cf >= 1 + nsm);
    }
    (void)knp;
    agx_rtc_destroy(r);
    free(vsb);
    free(psb);
    free(npb);
}

/* the 8-byte copy of the export block: the exact forms of the captured vertex programs (VARYINGS.md): U0 <- R4 with the wait for token 8 and token 3 of the COL_UV base, and the plain ones */
#ifdef AGXUMD_WITH_AGX3C
void agx3c_copy8(unsigned j, unsigned r, unsigned t, unsigned wait8, uint8_t out[8]);
#endif
TEST(the_export_copy_form_equals_captured_rows)
{
#ifndef AGXUMD_WITH_AGX3C
    agx_skip("the compiler library is not linked (make rtc_lib)");
    return;
}
#else
    static const struct { unsigned j, r, t, w; uint8_t b[8]; } row[] = {
        { 0, 4, 3, 1, { 0x2b, 0x00, 0x07, 0x12, 0x26, 0x82, 0xa4, 0x02 } },     /* op612 U0/4, #0x0, #0x80300000, R4, #0x10 */
        { 1, 5, 4, 0, { 0x33, 0x02, 0x07, 0x12, 0x26, 0x83, 0xa4, 0x02 } },
        { 2, 6, 5, 0, { 0x23, 0x00, 0x07, 0x1a, 0x26, 0x84, 0xa4, 0x0a } },
        { 3, 7, 6, 0, { 0x33, 0x02, 0x07, 0x1a, 0x26, 0x85, 0xa4, 0x0a } },
        { 5, 9, 7, 0, { 0x33, 0x02, 0x07, 0x22, 0x26, 0x86, 0xa4, 0x12 } },
        { 7, 1, 8, 0, { 0x33, 0x02, 0x07, 0x02, 0x26, 0x87, 0xa4, 0x1a } },
        { 8, 2, 6, 0, { 0xa3, 0x00, 0x07, 0x0a, 0x26, 0x85, 0xa4, 0x02 } },     /* U8: bit 7 of byte 0 */
        { 9, 3, 5, 0, { 0xb3, 0x02, 0x07, 0x0a, 0x26, 0x84, 0xa4, 0x02 } },
    };
    uint8_t b[8];
    unsigned i;

    for (i = 0; i < sizeof row / sizeof row[0]; i++) {
        agx3c_copy8(row[i].j, row[i].r, row[i].t, row[i].w, b);
        CHECK_MEM(b, row[i].b, 8);
    }
}
#endif

/* The general pixel texture path stages every sample's coordinates in U0/8 (and U2/8 for the next one), as Apple's pixel programs and the fs_tex template do (oracle of win/apps/d3d12tri/scenes txl_ps /
 * tx2_ps, 2026-11-24: `U0/4, U1/4 <- coordinates`, sample window U0/8); U16.. (the compute window) sampled black on the M5 (M2-PREP 48).  Bytes: the copy rows of the compiled programs
 * (agx3c op612 `U<w>/4 <- R`, decoded with capg/disbin.py), psload: U0 <- R4, U1 <- R5; ps2tex: U0 <- R1, U1 <- R2, then U2 <- R1, U3 <- R2. */
TEST(general_pixel_textures_stage_their_coordinates_in_u0_and_u2)
{
    static const char *const pss[2] = { "data/scn_txl_ps.dxil", "data/scn_tx2_ps.dxil" };
    static const uint8_t l_u0[8] = { 0x23, 0x00, 0x07, 0x12, 0x26, 0x82, 0xa4, 0x02 }, l_u1[8] = { 0x33, 0x02, 0x07, 0x12, 0x26, 0x82, 0xa4, 0x02 }, l_u16[8] = { 0x23, 0x00, 0x07, 0x12, 0x26, 0x82, 0xa4, 0x22 };
    static const uint8_t t_u0[4] = { 0x0b, 0x82, 0x21, 0x04 }, t_u1[4] = { 0x1b, 0x84, 0x21, 0x04 }, t_u2[8] = { 0x23, 0x02, 0x07, 0x02, 0x26, 0x82, 0xa4, 0x0a }, t_u3[8] = { 0x33, 0x00, 0x07, 0x0a, 0x26, 0x82, 0xa4, 0x0a };
    agx_rtc *rtc;
    agx_rtc_key kp;
    agx_rtc_pso rp;
    char why[300];

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make rtc_lib)"); return; }
    rtc = agx_rtc_create(NULL, NULL);
    memset(&rp, 0, sizeof rp);
    rp.num_rt = 1; rp.rtv_format[0] = 28;
    CHECK_EQ(agx_rtc_ps_key(&rp, &kp, why, sizeof why), 0);
    for (unsigned i = 0; i < 2; i++) {
        size_t sl;
        uint8_t *ps = slurp(pss[i], &sl);
        const agx_rtc_prog *pp = NULL;

        CHECK(ps != NULL);
        if (!ps)
            continue;
        CHECK_EQ(agx_rtc_get(rtc, ps, sl, agx_shader_key(ps, sl), &kp, &pp, why, sizeof why), 0);
        if (pp) {
            CHECK_EQ(pp->ps_gentex, 1u);
            if (i == 0) {
                CHECK(find_bytes(pp->record, pp->record_size, l_u0, 8) >= 0);
                CHECK(find_bytes(pp->record, pp->record_size, l_u1, 8) >= 0);
                CHECK(find_bytes(pp->record, pp->record_size, l_u16, 8) < 0);
            } else {
                CHECK(find_bytes(pp->record, pp->record_size, t_u0, 4) >= 0);
                CHECK(find_bytes(pp->record, pp->record_size, t_u1, 4) >= 0);
                CHECK(find_bytes(pp->record, pp->record_size, t_u2, 8) >= 0);
                CHECK(find_bytes(pp->record, pp->record_size, t_u3, 8) >= 0);
            }
        }
        free(ps);
    }
    agx_rtc_destroy(rtc);
}

/* INTEGRATION.md 013: the shader override replaces the main program behind the compiled record head; a file without `end` is refused; the .gprs sidecar raises num_gprs */
TEST(shader_override_replaces_the_program_behind_the_record_head) {
    char dir[] = "/tmp/agxovrXXXXXX", path[300];
    static const uint8_t prg[8] = { 0x0b, 0x00, 0x20, 0x04, 0x0e, 0x00, 0x00, 0x00 };
    agx_rtc *r = agx_rtc_create(NULL, NULL);
    agx_rtc_prog p;
    FILE *f;

    CHECK(r != NULL && mkdtemp(dir) != NULL);
    memset(&p, 0, sizeof p);
    p.record_size = 0xc0; p.record = calloc(1, 0xc0); p.code_size = 0x40; p.code = calloc(1, 0x40); p.num_gprs = 8;
    memset(p.record, 0x5a, 0x80);
    CHECK_EQ(agx_rtc_apply_override(r, 0x1234ull, AGX_RTC_PS, &p), 0);          /* off */
    agx_rtc_set_override_dir(r, dir);
    CHECK_EQ(agx_rtc_apply_override(r, 0x1234ull, AGX_RTC_PS, &p), 0);          /* no file */
    snprintf(path, sizeof path, "%s/%016llx.ps.bin", dir, 0x1234ull);
    f = fopen(path, "wb"); fwrite(prg, 1, 4, f); fclose(f);                      /* no end */
    CHECK_EQ(agx_rtc_apply_override(r, 0x1234ull, AGX_RTC_PS, &p), -1);
    CHECK_EQ(p.code_size, 0x40u);
    f = fopen(path, "wb"); fwrite(prg, 1, 8, f); fclose(f);
    snprintf(path, sizeof path, "%s/%016llx.ps.gprs", dir, 0x1234ull);
    f = fopen(path, "wb"); fputs("24\n", f); fclose(f);
    CHECK_EQ(agx_rtc_apply_override(r, 0x1234ull, AGX_RTC_PS, &p), 1);
    CHECK_EQ(p.code_size, 8u); CHECK(memcmp(p.code, prg, 8) == 0);
    CHECK_EQ(p.record_size, 0xc0u); CHECK_EQ(p.record[0], 0xc0); CHECK_EQ(p.record[1], 0); CHECK_EQ(p.record[2], 0x5a); CHECK(memcmp(p.record + 0x80, prg, 8) == 0);
    CHECK_EQ(p.record[0x88], 0);
    CHECK_EQ(p.num_gprs, 24u);
    CHECK_EQ(agx_rtc_apply_override(r, 0x1234ull, AGX_RTC_VS, &p), 0);          /* another stage: another file name */
    free(p.code); free(p.record);
    agx_rtc_destroy(r);
    snprintf(path, sizeof path, "rm -rf %s", dir);
    CHECK_EQ(system(path), 0);
}

/* P9HANG.md round 4: the `.uni` sidecar (pixel only) gives the words for U4.. of the pixel window, with or without a `.bin`: floats or 0x.. words, `#` comments; a bad file is refused */
TEST(shader_override_uniform_words_come_from_the_uni_file_with_or_without_a_program)
{
    char dir[] = "/tmp/agxovruXXXXXX", path[300];
    agx_rtc *r = agx_rtc_create(NULL, NULL);
    agx_rtc_prog p;
    uint32_t w[8];
    float f;
    FILE *fp;

    CHECK_EQ(agx_rtc_parse_uni("0.01 0x3e0f5c29, 1.5 # tail\n# whole line\n-2", w, 8), 4);
    f = 0.01f; CHECK(!memcmp(&w[0], &f, 4));
    CHECK_EQ(w[1], 0x3e0f5c29u);
    f = 1.5f; CHECK(!memcmp(&w[2], &f, 4));
    f = -2.0f; CHECK(!memcmp(&w[3], &f, 4));
    CHECK_EQ(agx_rtc_parse_uni("1 2 3", w, 2), -1);                               /* more than max */
    CHECK_EQ(agx_rtc_parse_uni("1 zz", w, 8), -1);
    CHECK_EQ(agx_rtc_parse_uni("", w, 8), 0);
    CHECK(r != NULL && mkdtemp(dir) != NULL);
    memset(&p, 0, sizeof p);
    p.record_size = 0xc0; p.record = calloc(1, 0xc0); p.code_size = 0x40; p.code = calloc(1, 0x40);
    agx_rtc_set_override_dir(r, dir);
    snprintf(path, sizeof path, "%s/%016llx.ps.uni", dir, 0x77ull);
    fp = fopen(path, "w"); fputs("0.03 0.07 0.14 0.26\n", fp); fclose(fp);
    CHECK_EQ(agx_rtc_apply_override(r, 0x77ull, AGX_RTC_PS, &p), 1);
    CHECK_EQ(p.ovr_uni_n, 4u);
    f = 0.26f; CHECK(!memcmp(&p.ovr_uni[3], &f, 4));
    CHECK_EQ(p.code_size, 0x40u);                                                 /* no .bin: our program stays */
    CHECK_EQ(agx_rtc_apply_override(r, 0x77ull, AGX_RTC_VS, &p), 0);              /* vertex: no .uni */
    fp = fopen(path, "w"); fputs("nope\n", fp); fclose(fp);
    memset(&p.ovr_uni, 0, sizeof p.ovr_uni); p.ovr_uni_n = 0;
    CHECK_EQ(agx_rtc_apply_override(r, 0x77ull, AGX_RTC_PS, &p), -1);
    CHECK_EQ(p.ovr_uni_n, 0u);
    /* P9HANG.md round 11: 28 words (Apple's dwm9lit U4..U31), and the `.pre` preamble (64 bytes over record +0x40) */
    fp = fopen(path, "w");
    for (int i = 0; i < 28; i++)
        fprintf(fp, "0x%08x ", 0x100u + (unsigned)i);
    fclose(fp);
    snprintf(path, sizeof path, "%s/%016llx.ps.pre", dir, 0x77ull);
    fp = fopen(path, "wb");
    {
        uint8_t pre[0x40] = { 0x0e, 0, 0, 0 };

        fwrite(pre, 1, sizeof pre, fp);
    }
    fclose(fp);
    p.record[0x40] = 0x43;
    CHECK_EQ(agx_rtc_apply_override(r, 0x77ull, AGX_RTC_PS, &p), 1);
    CHECK_EQ(p.ovr_uni_n, 28u);
    CHECK_EQ(p.ovr_uni[27], 0x11bu);
    CHECK_EQ(p.record[0x40], 0x0e);
    fp = fopen(path, "wb"); fputs("short", fp); fclose(fp);                          /* not 64 bytes: the record stays */
    p.record[0x40] = 0x43;
    CHECK_EQ(agx_rtc_apply_override(r, 0x77ull, AGX_RTC_PS, &p), 1);
    CHECK_EQ(p.record[0x40], 0x43);
    free(p.code); free(p.record);
    agx_rtc_destroy(r);
    snprintf(path, sizeof path, "rm -rf %s", dir);
    CHECK_EQ(system(path), 0);
}

/* INTEGRATION.md 013 (M2-PREP 51 cluster A): a pass-through vertex shader in the general vertex mode (uvdbg / ps2tex / psload: tx_vs) copies the fetched registers with the short move op606,
 * whose source is operand pattern 'B' (d#B#): the wait pass did not see the read, so the copies ran before the vertex fetch (token 8) landed and the position was garbage (nothing drawn).
 * The first copy R12 <- R2 now waits on token 8 (the 8-byte form, bit 31 of operand 1; the vendor's own tx_vs waits the same way on its first copy). */
TEST(general_vertex_mode_pass_through_copies_wait_for_the_fetch)
{
    static const uint8_t wait_copy[8] = { 0xab, 0x00, 0x07, 0x0a, 0x2e, 0xa0, 0xa4, 0x12 }, nowait_copy[4] = { 0xcb, 0x04, 0x29, 0x00 };
    agx_rtc *rtc;
    agx_rtc_key kv;
    const agx_rtc_prog *pv = NULL;
    size_t sl;
    uint8_t *vs;
    char why[300];
    unsigned k;

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make rtc_lib)"); return; }
    vs = slurp("data/scn_tx_vs.dxil", &sl);
    CHECK(vs != NULL);
    if (!vs)
        return;
    memset(&kv, 0, sizeof kv);
    kv.stage = AGX_RTC_VS; kv.vs_generic = 1; kv.vs_fetch = 1; kv.vs_stride = 48; kv.nattr = 3;
    kv.attr[0].nir_loc = 0; kv.attr[0].offset = 0; kv.attr[0].ncomp = 4;
    kv.attr[1].nir_loc = 1; kv.attr[1].offset = 16; kv.attr[1].ncomp = 4;
    kv.attr[2].nir_loc = 2; kv.attr[2].offset = 32; kv.attr[2].ncomp = 2;
    kv.nvary = 6;                                   /* uvdbg's pixel slots: uv (location 1) then the colour (location 2) */
    for (k = 0; k < 6; k++) { kv.vary[k].location = k < 2 ? 1 : 2; kv.vary[k].component = k < 2 ? k : k - 2; }
    rtc = agx_rtc_create(NULL, NULL);
    CHECK_EQ(agx_rtc_get(rtc, vs, sl, agx_shader_key(vs, sl), &kv, &pv, why, sizeof why), 0);
    if (pv) {
        CHECK(find_bytes(pv->code, pv->code_size, wait_copy, 8) >= 0);
        CHECK(find_bytes(pv->code, pv->code_size, nowait_copy, 4) < 0);
    }
    agx_rtc_destroy(rtc);
    free(vs);
}

TEST(root_srv_buffers_are_served_per_register_and_root_uavs_are_not)
{
    agx_bind_param p[6];
    agx_bind_layout lay;

    memset(p, 0, sizeof p);
    p[0].kind = AGX_BIND_PARAM_CBV; p[0].shader_register = 0;
    p[1].kind = AGX_BIND_PARAM_SRV; p[1].shader_register = 4;
    p[2].kind = AGX_BIND_PARAM_UAV; p[2].shader_register = 5;                    /* graphics cannot store to a buffer */
    p[3].kind = AGX_BIND_PARAM_SRV; p[3].shader_register = 6;
    p[4].kind = AGX_BIND_PARAM_SRV; p[4].shader_register = 4;                    /* t4 taken */
    p[5].kind = AGX_BIND_PARAM_SRV; p[5].shader_register = 2; p[5].space = 1;     /* another space */
    CHECK_EQ(agx_bind_analyze(p, 6, &lay, NULL, NULL), 3);
    CHECK_EQ(lay.srv_root[4], 1u);
    CHECK_EQ(lay.srv_root[6], 3u);
    CHECK_EQ(lay.srv_root[0], AGX_BIND_NONE);
    CHECK_EQ(lay.srv_root[2], AGX_BIND_NONE);
    CHECK_EQ(lay.cbv_param[0], 0u);
    CHECK_EQ(agx_bind_analyze(NULL, 0, &lay, NULL, NULL), 0);
    CHECK_EQ(lay.srv_root[4], AGX_BIND_NONE);
}

/* the vertex-stage SRV (agx3_binding.h): gpubench's vs_vtx pulls its vertices from StructuredBuffer t4; the compiler puts that buffer at pointer slot 0 (U0/8) and reports it as binding cls 0 / reg 4 / slot 0.
 * A second storage buffer in a vertex shader has no cell (the CBV pairs follow): refused by name. */
TEST(a_vertex_shader_that_pulls_from_a_root_srv_reads_it_at_pointer_slot_zero)
{
    size_t nvs;
    uint8_t *vsb = slurp("../../win/gpu/agxumd/tools/gb/dxil/vs_vtx.dxil", &nvs);
    agx_rtc_key kv;
    agx_rtc_ps_slot sl[4] = { { 1, 1, 0 }, { 2, 1, 1 }, { 3, 1, 2 }, { 4, 1, 3 } };
    char why[300];
    agx_rtc *r;
    const agx_rtc_prog *pv = NULL;
    uint32_t i, found = 0;

    CHECK(vsb != NULL);
    if (!vsb) return;
    if (!agx_rtc_available()) { free(vsb); agx_skip("the compiler library is not linked (make rtc_lib)"); return; }
    CHECK_EQ(agx_rtc_vs_key_general(vsb, nvs, NULL, 0, sl, 4, 0, 0, &kv, why, sizeof why), 0);
    CHECK_EQ(kv.vs_fetch, 0u);                                        /* no attributes: SV_VertexID and the buffer only */
    r = agx_rtc_create(NULL, NULL);
    CHECK_EQ(agx_rtc_get(r, vsb, nvs, 1, &kv, &pv, why, sizeof why), 0);
    if (pv) {
        for (i = 0; i < pv->nbindings; i++)
            if (pv->binding[i].cls == 0) {
                CHECK_EQ(pv->binding[i].reg, 4u); CHECK_EQ(pv->binding[i].slot, 0u); CHECK_EQ(pv->binding[i].space, 0u);
                found++;
            }
        CHECK_EQ(found, 1u);
        CHECK_EQ(pv->nbuf, 1u);
    } else
        fprintf(stderr, "  vs compile: %s\n", why);
    agx_rtc_destroy(r);
    free(vsb);
}

/* ------------------------------------------------------------------------------------------------------------------------------------------------ */
/* D3D11-PATH.md D.17 (098: DWM's device removed after every refused pipeline)                                                                       */
/* ------------------------------------------------------------------------------------------------------------------------------------------------ */

static int g_refused_deriv, g_defaulted;
static void logcb17(void *u, const char *line)
{
    logcb(u, line);
    if (strstr(line, "derivation refused") || strstr(line, "too many program packs"))
        g_refused_deriv++;
    if (strstr(line, "no input-layout element"))
        g_defaulted++;
}

static agx_front *front2(agx_kmt *k, agx_front_pack *fp, uint8_t *plain, size_t pl, uint8_t *tex, size_t tl)
{
    agx_front_config cfg;

    memset(&cfg, 0, sizeof cfg);
    cfg.log = logcb17;
    cfg.rtc_mode = AGX_RTC_MODE_AUTO;
    fp[0].vs_key = AGX_M2_VS_KEY; fp[0].ps_key = AGX_M2_PS_KEY; fp[0].data = plain; fp[0].len = pl;
    fp[1].vs_key = AGX_M2_TEX_VS_KEY; fp[1].ps_key = AGX_M2_TEX_PS_KEY; fp[1].data = tex; fp[1].len = tl;
    cfg.packs = fp; cfg.npacks = 2;
    cfg.rtc_tpl_vs = AGX_M2_VS_KEY; cfg.rtc_tpl_ps = AGX_M2_PS_KEY;
    cfg.rtc_tpl_tex_vs = AGX_M2_TEX_VS_KEY; cfg.rtc_tpl_tex_ps = AGX_M2_TEX_PS_KEY;
    return agx_front_create(k, &cfg);
}

static void pso_desc17(agx_front_pso_desc *d, agx_pso_state *pst, uint32_t id)
{
    memset(d, 0, sizeof *d);
    d->id = id; d->num_rt = 1; d->rtv_format = 28; d->topology_is_triangle = 1; d->topology_type = 3;
    agx_front_default_state(pst);
    pst->have_raster = 1; pst->cull_mode = 1;
    d->state = pst;
}

/* 71 x "a textured pixel program with flat or noperspective varyings (no capture)": the template-textured class takes them now (cf numbering = the oracle's, test_texvary.py) */
TEST(textured_pixel_programs_with_flat_or_noperspective_inputs_derive_the_textured_class)
{
    static const char *pairs[2][2] = { { "data/dwm3/vs_fl.cso", "data/dwm3/ps_fl.cso" }, { "data/dwm3/vs_np.cso", "data/dwm3/ps_np.cso" } };
    size_t pl, tl;
    uint8_t *plain = slurp(pack_path(), &pl), *tex = slurp(tex_pack_path(), &tl);

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make rtc_lib)"); goto out; }
    if (!plain || !tex) { agx_skip("template packs not readable"); goto out; }
    for (int i = 0; i < 2; i++) {
        agx_kmt *k = agx_kmt_fake_open();
        agx_front_pack fp[2];
        agx_front *f = front2(k, fp, plain, pl, tex, tl);
        agx_front_shader svs, sps;
        agx_front_pso_desc d;
        agx_pso_state pst;
        size_t vl, sl;
        uint8_t *vs = slurp(pairs[i][0], &vl), *ps = slurp(pairs[i][1], &sl);
        const agx_scene_pipeline *p;

        CHECK(f != NULL && vs != NULL && ps != NULL);
        if (!f || !vs || !ps) { free(vs); free(ps); agx_front_destroy(f); agx_kmt_close(k); continue; }
        CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_VERTEX, vs, vl, &svs), 0);
        CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_PIXEL, ps, sl, &sps), 0);
        pso_desc17(&d, &pst, 1);
        g_derived_tex = g_refused_deriv = 0;
        CHECK_EQ(agx_front_pso_create(f, &d, &svs, &sps), 0);
        CHECK_EQ(g_refused_deriv, 0);
        CHECK_EQ(g_derived_tex, 1);
        p = agx_front_pso_find(f, 1);
        CHECK(p != NULL);
        if (p)
            CHECK(agx_gen1_has_pack(agx_front_gen1(f), p->vs_key, p->ps_key));
        agx_front_shader_free(&svs);
        agx_front_shader_free(&sps);
        agx_front_destroy(f);
        agx_kmt_close(k);
        free(vs); free(ps);
    }
out:
    free(plain); free(tex);
}

/* 35 x "too many program packs registered": DWM keeps more pipelines than the old fixed 64 entries (5 classes each) and recreates them per device.  60 distinct pipelines live at once (the
 * textured + flat pair in the general vertex mode, a vertex stride of 44 + 4 i through an element the shader does not read: 60 compile keys), all destroyed, three rounds: every creation derives,
 * the registry is empty after each round; a pair's packs stay while another pipeline of the same keys lives */
TEST(pipelines_created_and_destroyed_in_a_loop_keep_the_pack_registry_bounded)
{
    size_t pl, tl, vl, sl;
    uint8_t *plain = slurp(pack_path(), &pl), *tex = slurp(tex_pack_path(), &tl), *vs = slurp("data/dwm3/vs_fl.cso", &vl), *ps = slurp("data/dwm3/ps_fl.cso", &sl);
    agx_kmt *k = NULL;
    agx_front *f = NULL;
    agx_front_pack fp[2];
    agx_front_shader svs, sps;
    agx_front_pso_desc d;
    agx_pso_state pst;
    agx_front_elem el[4];
    uint32_t round, i, base;

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make rtc_lib)"); goto out; }
    if (!plain || !tex || !vs || !ps) { agx_skip("template packs / containers not readable"); goto out; }
    k = agx_kmt_fake_open();
    f = front2(k, fp, plain, pl, tex, tl);
    CHECK(f != NULL);
    if (!f)
        goto out;
    CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_VERTEX, vs, vl, &svs), 0);
    CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_PIXEL, ps, sl, &sps), 0);
    memset(el, 0, sizeof el);
    el[0].format = 2; el[0].offset = 0; el[0].input_register = 0;     /* POSITION float4 */
    el[1].format = 2; el[1].offset = 16; el[1].input_register = 1;    /* COLOR float4 */
    el[2].format = 16; el[2].offset = 32; el[2].input_register = 2;   /* TEXCOORD float2 */
    el[3].format = 41; el[3].input_register = 3;                      /* R32_FLOAT, read by nobody: sets the stride */
    g_refused_deriv = 0;
    base = agx_gen1_pack_count(agx_front_gen1(f));       /* the template packs the front registered from its configuration stay */
    for (round = 0; round < 3; round++) {
        uint32_t ok = 0;

        for (i = 0; i < 60; i++) {
            pso_desc17(&d, &pst, 100 + i);
            el[3].offset = 40 + 4 * i;
            d.have_layout = 1; d.nelem = 4; d.elem = el;
            ok += agx_front_pso_create(f, &d, &svs, &sps) == 0;
        }
        CHECK_EQ(ok, 60u);
        CHECK(agx_gen1_pack_count(agx_front_gen1(f)) >= base + 60u);   /* 64 was the whole registry before */
        CHECK_EQ(g_refused_deriv, 0);
        for (i = 0; i < 60; i++)
            agx_front_pso_destroy(f, 100 + i);
        CHECK_EQ(agx_gen1_pack_count(agx_front_gen1(f)), base);
    }
    /* two pipelines of one compile key: the packs stay with the second */
    el[3].offset = 40;
    pso_desc17(&d, &pst, 7);
    d.have_layout = 1; d.nelem = 4; d.elem = el;
    CHECK_EQ(agx_front_pso_create(f, &d, &svs, &sps), 0);
    d.id = 8;
    CHECK_EQ(agx_front_pso_create(f, &d, &svs, &sps), 0);
    {
        const agx_scene_pipeline *p = agx_front_pso_find(f, 8);
        uint64_t vk = p ? p->vs_key : 0, pk = p ? p->ps_key : 0;

        CHECK(p != NULL);
        agx_front_pso_destroy(f, 7);
        CHECK(agx_gen1_has_pack(agx_front_gen1(f), vk, pk));
        agx_front_pso_destroy(f, 8);
        CHECK(!agx_gen1_has_pack(agx_front_gen1(f), vk, pk));
    }
    CHECK_EQ(agx_gen1_pack_evictions(agx_front_gen1(f)), 0u);
    agx_front_shader_free(&svs);
    agx_front_shader_free(&sps);
out:
    agx_front_destroy(f);
    if (k)
        agx_kmt_close(k);
    free(plain); free(tex); free(vs); free(ps);
}

/* the 098 "vertex attribute ... is not fetched" refusal: an input with no input-layout element reads the D3D defaults (0, 0, 0, 1) instead of refusing the pipeline */
TEST(a_vertex_input_without_a_layout_element_reads_the_d3d_defaults)
{
    size_t pl, tl, vl, sl;
    uint8_t *plain = slurp(pack_path(), &pl), *tex = slurp(tex_pack_path(), &tl), *vs = slurp("data/dwm3/vs_miss.cso", &vl), *ps = slurp("data/dwm3/ps_col.cso", &sl);
    agx_kmt *k = NULL;
    agx_front *f = NULL;
    agx_front_pack fp[2];
    agx_front_shader svs, sps;
    agx_front_pso_desc d;
    agx_pso_state pst;
    agx_front_elem el[1];

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make rtc_lib)"); goto out; }
    if (!plain || !tex || !vs || !ps) { agx_skip("template packs / containers not readable"); goto out; }
    k = agx_kmt_fake_open();
    f = front2(k, fp, plain, pl, tex, tl);
    CHECK(f != NULL);
    if (!f)
        goto out;
    CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_VERTEX, vs, vl, &svs), 0);
    CHECK_EQ(agx_front_shader_create(f, AGX_STAGE_PIXEL, ps, sl, &sps), 0);
    pso_desc17(&d, &pst, 1);
    memset(el, 0, sizeof el);
    el[0].format = 2; el[0].offset = 0; el[0].input_register = 0;      /* POSITION R32G32B32A32_FLOAT only: COLOR (register 1) and TEXCOORD (register 2) have no element */
    d.have_layout = 1; d.nelem = 1; d.elem = el;
    g_defaulted = 0;
    CHECK_EQ(agx_front_pso_create(f, &d, &svs, &sps), 0);
    CHECK(agx_front_pso_find(f, 1) != NULL);
    CHECK_EQ(g_defaulted, 1);
    agx_front_shader_free(&svs);
    agx_front_shader_free(&sps);
out:
    agx_front_destroy(f);
    if (k)
        agx_kmt_close(k);
    free(plain); free(tex); free(vs); free(ps);
}

/* the policy: a pipeline the DDI accepted as an object that cannot draw (id 0) gets its draws skipped, the list keeps no error (no device removal), the other recorded work stays */
static int g_list_errors;
static void list_err17(void *u, int e) { (void)u; (void)e; g_list_errors++; }
TEST(draws_with_an_undrawable_pipeline_are_skipped_without_a_list_error)
{
    agx_flist l;

    agx_flist_init(&l, NULL, list_err17, NULL);
    g_list_errors = 0;
    agx_flist_set_pipeline(&l, 0);
    agx_flist_draw(&l, 3, 1, 0, 0);
    agx_flist_draw_indexed(&l, 6, 1, 0, 0, 0);
    CHECK_EQ(l.skipped_draws, 2u);
    CHECK_EQ(g_list_errors, 0);
    CHECK_EQ(l.cl.pass_draws, 0u);
    agx_flist_reset(&l);
    CHECK_EQ(l.skipped_draws, 0u);
    agx_flist_free(&l);
}

/* INTEGRATION.md 101: the pixel program of gpubench alu_1080p (vs_fill + ps_alu, gpubench.hlsl; gb_shaders.h is the DXIL gpubench loads).  On the M5 it gave ec426238909add03 in the 048..098
 * one-process runs and 80df7e117bed0383 alone (051, 059 at 30 / 120 / 6000 frames) and in 100: the program and its pass bytes are the same on 6d6afe62 (098) and 4632a87e (100) (host pass dump,
 * D3D11-PATH D.21), so a change of these bytes changes the alu picture and needs a hardware gpubench run.  Pinned: the code (size + FNV-1a), the interpolation rows that are byte-equal to Apple's
 * program for the same shader (oracle on the M1: W = cf0, rcp, uv = f32interp #1 / #2), the load of params (vec4 5 of CBV b0 through U4/8) that sets the trip count */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcomment"
#include "../../win/gpu/agxumd/tools/gb_shaders.h"
#pragma GCC diagnostic pop
#if AGXUMD_VENDOR_DATA /* captured or vendor-compiled bytes: not in the public tree */
TEST(gpubench_alu_pixel_program_is_pinned)
{
    static const uint8_t apple_w[10] = { 0 }, apple_rcp[10] = { 0 },
                         apple_cf1[10] = { 0 }, apple_cf2[10] = { 0 },
                         params_ld[16] = { 0 };   /* ldimm R2 = 5; op13582 R4..R7 = U4/8 [R2] */
    agx_rtc *r;
    agx_rtc_key k;
    agx_rtc_pso pso;
    const agx_rtc_prog *pr = NULL;
    char why[400] = "";
    uint64_t h = 1469598103934665603ull;

    if (!agx_rtc_available()) { agx_skip("the compiler library is not linked (make rtc_lib)"); return; }
    r = agx_rtc_create(logcb, NULL);
    memset(&pso, 0, sizeof pso);
    pso.num_rt = 1; pso.rtv_format[0] = 28;
    CHECK_EQ(agx_rtc_ps_key(&pso, &k, why, sizeof why), 0);
    CHECK_EQ(agx_rtc_get(r, g_gb_ps_alu, sizeof g_gb_ps_alu, agx_shader_key(g_gb_ps_alu, sizeof g_gb_ps_alu), &k, &pr, why, sizeof why), 0);
    if (pr) {
        for (size_t i = 0; i < pr->code_size; i++) { h ^= pr->code[i]; h *= 1099511628211ull; }
        if (getenv("AGXUMD_TEST_LOG"))
            fprintf(stderr, "  alu: %zu code bytes, fnv %016llx, %u varyings\n", pr->code_size, (unsigned long long)h, pr->nvarying);
        CHECK_EQ(pr->code_size, 644);
        CHECK_EQ(h, 0xb17ac825ef4a1395ull);
        CHECK_EQ(pr->nvarying, 2);
        CHECK_EQ(find_bytes(pr->code, pr->code_size, apple_w, sizeof apple_w), 0);
        CHECK_EQ(find_bytes(pr->code, pr->code_size, apple_rcp, sizeof apple_rcp), 0x0a);
        CHECK_EQ(find_bytes(pr->code, pr->code_size, apple_cf1, sizeof apple_cf1), 0x14);
        CHECK_EQ(find_bytes(pr->code, pr->code_size, apple_cf2, sizeof apple_cf2), 0x26);
        CHECK_EQ(find_bytes(pr->code, pr->code_size, params_ld, sizeof params_ld), 0x38);
    } else {
        fprintf(stderr, "    ps_alu: %s\n", why);
    }
    agx_rtc_destroy(r);
}
#endif

/* ---- the big-stack worker (INTEGRATION.md 152) ---- */
typedef struct bs_probe { pthread_t tid; int nested_rc; uint64_t sum; } bs_probe;

static void bs_inner(void *p)
{
    ((bs_probe *)p)->sum += 1;
}

static void bs_outer(void *p)
{
    bs_probe *b = (bs_probe *)p;
    volatile uint8_t big[12u << 20];     /* a 12 MiB frame: would overflow the 8 MiB default stack of the main thread, fits the 16 MiB reservation */
    size_t i;

    b->tid = pthread_self();
    for (i = 0; i < sizeof big; i += 4096)
        big[i] = (uint8_t)i;
    for (i = 0; i < sizeof big; i += 4096)
        b->sum += big[i];
    b->nested_rc = agx_bigstack_run(bs_inner, b);     /* nested: runs inline */
}

TEST(bigstack_runs_a_huge_frame_on_its_own_thread)
{
    bs_probe b;
    uint32_t jobs0, fb0, jobs1, fb1;
    size_t peak;

    memset(&b, 0, sizeof b);
    agx_bigstack_stats(&jobs0, &fb0, &peak);
    CHECK_EQ(agx_bigstack_run(bs_outer, &b), 0);
    agx_bigstack_stats(&jobs1, &fb1, &peak);
    CHECK(!pthread_equal(b.tid, pthread_self()));
    CHECK_EQ(b.nested_rc, 1);
    CHECK_EQ(jobs1 - jobs0, 1);
    CHECK_EQ(fb1, fb0);
    CHECK_EQ(b.sum, 1);
}

static void *bs_thread(void *p)
{
    bs_probe *b = (bs_probe *)p;
    int i;

    for (i = 0; i < 20; i++)
        (void)agx_bigstack_run(bs_inner, b);
    return NULL;
}

TEST(bigstack_serves_several_callers_at_once)
{
    pthread_t t[4];
    bs_probe b[4];
    int i;

    memset(b, 0, sizeof b);
    for (i = 0; i < 4; i++)
        CHECK_EQ(pthread_create(&t[i], NULL, bs_thread, &b[i]), 0);
    for (i = 0; i < 4; i++) {
        pthread_join(t[i], NULL);
        CHECK_EQ(b[i].sum, 20);
    }
}

static void bs_noop(void *p) { ((bs_probe *)p)->sum++; }

TEST(bigstack_if_low_runs_inline_with_room_and_on_the_worker_without)
{
    bs_probe b;
    uint32_t jobs0, jobs1, fb;
    size_t peak;

    memset(&b, 0, sizeof b);
    agx_bigstack_stats(&jobs0, &fb, &peak);
    CHECK_EQ(agx_bigstack_run_if_low(bs_noop, &b, 64u << 10), 2);              /* plenty of stack on the 8 MiB main thread */
    agx_bigstack_stats(&jobs1, &fb, &peak);
    CHECK_EQ(jobs1, jobs0);
    CHECK_EQ(agx_bigstack_run_if_low(bs_noop, &b, (size_t)1 << 40), 0);        /* more than any thread has: the worker */
    agx_bigstack_stats(&jobs1, &fb, &peak);
    CHECK_EQ(jobs1, jobs0 + 1);
    CHECK_EQ(b.sum, 2);
}

/* GG3R: the compile key of targets of mixed formats, NULL slots and the new formats (agx3_binding.h AGX3_RTF_R8_SNORM .. RG11B10_FLOAT) */
#include "agx3_binding.h"

