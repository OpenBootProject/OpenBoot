// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of the compute binding and dispatch recording (agxumd_cdisp.[ch], agxumd_cfront.[ch], the compute part of agxumd_front.c, AGX_OP_DISPATCH of agxumd_cmd.c).  The kernels are
 * hand-made agx_rtc_prog records with the slot tables csadd / cspass2 get from the compiler (COMPUTE.md section 1): no compiler is needed. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_vendor_data.h"
#include "agxumd_front.h"
#include "agxumd_gg.h"
#include "agxumd_skip.h"
#include "agxumd_shader.h"
#include "agxumd_lat3.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_gen1.h"
#include "agxumd_cfront.h"
#include "agx3_desc_pack.h"

static char g_log[8192];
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

static const uint8_t k_code[16] = {0x06, 0, 0, 0, 0x06, 0, 0, 0, 0x06, 0, 0, 0, 0x0e, 0, 0, 0};

/* csadd: cbuffer b0 + RWStructuredBuffer u0, numthreads 64: u0 -> slot 0, b0 -> slot 1 */
static agx_rtc_prog prog_csadd(void)
{
    agx_rtc_prog p;

    memset(&p, 0, sizeof p);
    p.code = (uint8_t *)k_code;
    p.code_size = sizeof k_code;
    p.nbuf = 2;
    p.local[0] = 64; p.local[1] = p.local[2] = 1;
    p.nbindings = 2;
    p.binding[0].cls = 1; p.binding[0].reg = 0; p.binding[0].slot = 0;
    p.binding[1].cls = 2; p.binding[1].reg = 0; p.binding[1].slot = 1;
    return p;
}

/* cspass2: t0 -> slot 0, u0 -> slot 1, b0 -> slot 2 */
static agx_rtc_prog prog_cspass2(void)
{
    agx_rtc_prog p = prog_csadd();

    p.nbuf = 3;
    p.nbindings = 3;
    p.binding[0].cls = 0; p.binding[0].reg = 0; p.binding[0].slot = 0;
    p.binding[1].cls = 1; p.binding[1].reg = 0; p.binding[1].slot = 1;
    p.binding[2].cls = 2; p.binding[2].reg = 0; p.binding[2].slot = 2;
    return p;
}

/* root signature A: [0] 2 root constants b0, [1] root UAV u0 */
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

/* root signature B: [0] root CBV b0, [1] table { SRV t0 x1, UAV u0 x1 } */
static agx_cd_sig sig_b(void)
{
    static const agx_bind_range rg[2] = {{AGX_BIND_RANGE_SRV, 1, 0, 0, 0, 0}, {AGX_BIND_RANGE_UAV, 1, 0, 0, 0, 0}};
    agx_bind_param pr[2];
    agx_cd_sig s;

    memset(pr, 0, sizeof pr);
    pr[0].kind = AGX_BIND_PARAM_CBV; pr[0].shader_register = 0;
    pr[1].kind = AGX_BIND_PARAM_TABLE; pr[1].ranges = rg; pr[1].nranges = 2;
    CHECK_EQ(agx_cd_sig_build(&s, pr, 2), 0);
    return s;
}

TEST(resolve_root_constants_and_a_root_uav_fill_the_slots_of_csadd) {
    agx_cd_sig s = sig_a();
    agx_cd_args *a = calloc(1, sizeof *a);
    agx_rtc_prog p = prog_csadd();
    agx_dispatch *d = calloc(1, sizeof *d);
    const uint32_t w[2] = {0x1000, 3};
    char why[200] = "";
    const char *cw = "";

    CHECK_EQ(agx_cd_set_consts(&s, a, 0, 0, 2, w, &cw), 0);
    CHECK_EQ(agx_cd_set_view(&s, a, 1, 0x2000000ull, 0x400, &cw), 0);
    CHECK_EQ(agx_cd_resolve(&s, a, &p, d, why, sizeof why), 0);
    CHECK_EQ(d->nslots, 2);
    CHECK_EQ(d->slot[0], 0x2000000ull);
    CHECK_EQ(d->cbv_words[0], 0);
    CHECK_EQ(d->cbv_words[1], 2);
    CHECK_EQ(d->cbv_data[1][0], 0x1000);
    CHECK_EQ(d->cbv_data[1][1], 3);
    CHECK_EQ(d->ndata, 1);
    CHECK_EQ(d->data[0].va, 0x2000000ull);
    CHECK_EQ(d->data[0].size, 0x400);
    /* a partial update keeps the other value */
    {
        const uint32_t one = 7;

        CHECK_EQ(agx_cd_set_consts(&s, a, 0, 1, 1, &one, &cw), 0);
        CHECK_EQ(agx_cd_resolve(&s, a, &p, d, why, sizeof why), 0);
        CHECK_EQ(d->cbv_data[1][0], 0x1000);
        CHECK_EQ(d->cbv_data[1][1], 7);
        CHECK(agx_cd_set_consts(&s, a, 0, 1, 2, w, &cw) != 0); /* past the end */
        CHECK(agx_cd_set_consts(&s, a, 1, 0, 1, w, &cw) != 0); /* not constants */
    }
    free(a);
    free(d);
}

/* section 15: the compiler's constant-data buffer (binding class 6, local constant tables) goes into its slot's root-constant pool, like root constants */
TEST(resolve_puts_the_compiler_constant_data_of_class_6_into_its_slot_pool) {
    agx_cd_sig s = sig_a();
    agx_cd_args *a = calloc(1, sizeof *a);
    agx_rtc_prog p = prog_csadd();
    agx_dispatch *d = calloc(1, sizeof *d);
    const uint32_t w[2] = {0x1000, 3};
    char why[200] = "";
    const char *cw = "";

    p.nbuf = 3;
    p.binding[p.nbindings].cls = 6; p.binding[p.nbindings].slot = 2; p.nbindings++;
    p.const_words = 5;
    for (unsigned k = 0; k < 5; k++)
        p.const_data[k] = 0x3f800000u + k;
    CHECK_EQ(agx_cd_set_consts(&s, a, 0, 0, 2, w, &cw), 0);
    CHECK_EQ(agx_cd_set_view(&s, a, 1, 0x2000000ull, 0x400, &cw), 0);
    CHECK_EQ(agx_cd_resolve(&s, a, &p, d, why, sizeof why), 0);
    CHECK_EQ(d->cbv_words[2], 5);
    CHECK_EQ(d->cbv_data[2][0], 0x3f800000u);
    CHECK_EQ(d->cbv_data[2][4], 0x3f800004u);
    CHECK_EQ(d->cbv_data[2][5], 0);
    p.const_words = 0;                       /* a class-6 binding without data is refused with a reason */
    CHECK(agx_cd_resolve(&s, a, &p, d, why, sizeof why) != 0);
    CHECK(strstr(why, "constant data") != NULL);
    free(a);
    free(d);
}

TEST(image_atomic_handle_words_of_class_10_fill_their_slot) {   /* UAVATOM1 (AGX_GG_CSIMGATOM): binding class 10 = the handle words U<2 slot + j>/4 of the RW textures of the image atomics */
    agx_cd_sig s = sig_a();
    agx_cd_args *a = calloc(1, sizeof *a);
    agx_rtc_prog p = prog_csadd();
    agx_dispatch *d = calloc(1, sizeof *d);
    char why[200] = "";
    const uint32_t w[2] = {0x1000, 3};
    const char *cw = "";

    p.nbuf = 4;
    p.binding[p.nbindings].cls = 10; p.binding[p.nbindings].reg = 1; p.binding[p.nbindings].slot = 3; p.nbindings++;
    CHECK_EQ(agx_cd_set_consts(&s, a, 0, 0, 2, w, &cw), 0);
    CHECK_EQ(agx_cd_set_view(&s, a, 1, 0x2000000ull, 0x400, &cw), 0);
    CHECK_EQ(agx_cd_resolve(&s, a, &p, d, why, sizeof why), 0);
    CHECK_EQ((uint32_t)d->slot[3], 2u);                    /* words 2 and 3: the texture elements 2 and 3 (CsAtomH 0 = the element index) */
    CHECK_EQ((uint32_t)(d->slot[3] >> 32), 3u);
    p.binding[p.nbindings - 1].slot = AGX_DISP_SLOTS;      /* a slot outside the table is refused with a reason */
    CHECK(agx_cd_resolve(&s, a, &p, d, why, sizeof why) != 0);
    CHECK(strstr(why, "handle words") != NULL);
    free(a);
    free(d);
}

TEST(counter_slot_resolves_to_cell) {                          /* GG5SPEC K.2: binding class 8 = the counter of uN: the UAV descriptor's counter cell, 4 bytes */
    agx_cd_sig s = sig_b();
    agx_cd_args *a = calloc(1, sizeof *a);
    agx_rtc_prog p = prog_cspass2();
    agx_dispatch *d = calloc(1, sizeof *d);
    agx_cd_desc t[2];
    char why[300] = "";
    const char *cw = "";

    memset(t, 0, sizeof t);
    t[0].kind = AGX_CD_D_BUFFER; t[0].cls = 0; t[0].va = 0x3000000ull; t[0].size = 0x100;
    t[1].kind = AGX_CD_D_BUFFER; t[1].cls = 1; t[1].va = 0x4000000ull; t[1].size = 0x100;
    p.nbuf = 4;
    p.binding[p.nbindings].cls = 8; p.binding[p.nbindings].reg = 0; p.binding[p.nbindings].slot = 3; p.nbindings++;
    CHECK_EQ(agx_cd_set_view(&s, a, 0, 0x5000000ull, 0, &cw), 0);
    CHECK_EQ(agx_cd_set_table(&s, a, 1, t, 2, &cw), 0);
    CHECK(agx_cd_resolve(&s, a, &p, d, why, sizeof why) != 0);   /* a UAV without a counter: refused with the reason */
    CHECK(strstr(why, "counter") != NULL);
    t[1].ctr_va = 0x6000010ull;
    CHECK_EQ(agx_cd_set_table(&s, a, 1, t, 2, &cw), 0);
    CHECK_EQ(agx_cd_resolve(&s, a, &p, d, why, sizeof why), 0);
    CHECK_EQ(d->slot[1], 0x4000000ull);                           /* the buffer itself is untouched */
    CHECK_EQ(d->slot[3], 0x6000010ull);
    free(a);
    free(d);
}

/* GG5SPEC T.3: the size table (binding class 9): 16 bytes per entry of binding[] in the compiler's order, words {w, h, depth / layers, levels}; a buffer's word 0 is its bytes, a typed view's its elements */
TEST(size_table_built) {
    agx_cd_sig s = sig_a();
    agx_cd_args *a = calloc(1, sizeof *a);
    agx_rtc_prog p = prog_csadd();
    agx_dispatch *d = calloc(1, sizeof *d);
    const uint32_t w[2] = {0x1000, 3};
    char why[200] = "";
    const char *cw = "";

    p.nbuf = 3;
    p.binding[p.nbindings].cls = 9; p.binding[p.nbindings].slot = 2; p.nbindings++;
    CHECK_EQ(agx_cd_set_consts(&s, a, 0, 0, 2, w, &cw), 0);
    CHECK_EQ(agx_cd_set_view(&s, a, 1, 0x2000000ull, 0x400, &cw), 0);
    CHECK_EQ(agx_cd_resolve(&s, a, &p, d, why, sizeof why), 0);
    CHECK_EQ(d->cbv_words[2], 64);
    CHECK_EQ(d->cbv_data[2][0], 0x400);                  /* binding 0 = the root UAV u0 (size 0x400 bytes) */
    CHECK_EQ(d->cbv_data[2][4], 0);
    free(a);
    free(d);
}

TEST(resolve_a_root_cbv_and_a_descriptor_table_fill_the_slots_of_cspass2) {
    agx_cd_sig s = sig_b();
    agx_cd_args *a = calloc(1, sizeof *a);
    agx_rtc_prog p = prog_cspass2();
    agx_dispatch *d = calloc(1, sizeof *d);
    agx_cd_desc t[2];
    char why[300] = "";
    const char *cw = "";

    memset(t, 0, sizeof t);
    t[0].kind = AGX_CD_D_BUFFER; t[0].cls = 0; t[0].va = 0x3000000ull; t[0].size = 0x100;
    t[1].kind = AGX_CD_D_BUFFER; t[1].cls = 1; t[1].va = 0x4000000ull; t[1].size = 0x100;
    CHECK_EQ(agx_cd_table_size(&s, 1), 2);
    CHECK_EQ(agx_cd_table_class(&s, 1, 0), 0);
    CHECK_EQ(agx_cd_table_class(&s, 1, 1), 1);
    CHECK_EQ(agx_cd_table_class(&s, 1, 2), -1);
    CHECK_EQ(agx_cd_set_view(&s, a, 0, 0x5000000ull, 0, &cw), 0);
    CHECK_EQ(agx_cd_set_table(&s, a, 1, t, 2, &cw), 0);
    CHECK_EQ(agx_cd_resolve(&s, a, &p, d, why, sizeof why), 0);
    CHECK_EQ(d->slot[0], 0x3000000ull);
    CHECK_EQ(d->slot[1], 0x4000000ull);
    CHECK_EQ(d->slot[2], 0x5000000ull);
    CHECK_EQ(d->ndata, 3);
    CHECK_EQ(d->data[2].size, 1);          /* the root view's size is not known: the first byte is checked */
    /* a texture / unwritten descriptor in the UAV slot is refused with the reason */
    t[1].kind = AGX_CD_D_NONE;
    CHECK_EQ(agx_cd_set_table(&s, a, 1, t, 2, &cw), 0);
    CHECK(agx_cd_resolve(&s, a, &p, d, why, sizeof why) != 0);
    CHECK(strstr(why, "u0") && strstr(why, "buffer view"));
    /* the wrong class in the slot */
    t[1].kind = AGX_CD_D_BUFFER; t[1].cls = 0;
    CHECK_EQ(agx_cd_set_table(&s, a, 1, t, 2, &cw), 0);
    CHECK(agx_cd_resolve(&s, a, &p, d, why, sizeof why) != 0);
    /* a binding no root parameter serves */
    p.binding[0].reg = 5;
    t[1].cls = 1;
    CHECK_EQ(agx_cd_set_table(&s, a, 1, t, 2, &cw), 0);
    CHECK(agx_cd_resolve(&s, a, &p, d, why, sizeof why) != 0);
    CHECK(strstr(why, "t5") != NULL);
    free(a);
    free(d);
}

TEST(resolve_refuses_more_than_eight_buffers_and_unset_arguments) {
    agx_cd_sig s = sig_a();
    agx_cd_args *a = calloc(1, sizeof *a);
    agx_rtc_prog p = prog_csadd();
    agx_dispatch *d = calloc(1, sizeof *d);
    char why[200] = "";

    CHECK(agx_cd_resolve(&s, a, &p, d, why, sizeof why) != 0);   /* nothing set */
    p.nbuf = 9;
    CHECK(agx_cd_resolve(&s, a, &p, d, why, sizeof why) != 0);
    CHECK(strstr(why, "9 buffer slots") != NULL);
    p = prog_csadd();
    p.nbindings = 0;                                               /* a stale compiler library: slots, no table */
    CHECK(agx_cd_resolve(&s, a, &p, d, why, sizeof why) != 0);
    CHECK(strstr(why, "no slot table") != NULL);
    free(a);
    free(d);
}

/* ---- the front: recording, ordering and execution over the kmt fake ---- */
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
    reset_capture();
}

static void fx_close(fx *x)
{
    agx_front_destroy(x->front);
    agx_kmt_ctx_destroy(x->k, x->ctx);
    agx_kmt_close(x->k);
}

static void record_csadd(agx_flist *l, uint32_t groups, const agx_cd_sig *s)
{
    const uint32_t w[2] = {0x1000, 3};

    agx_flist_set_compute_root_signature(l, 1, s);
    agx_flist_set_compute_pipeline(l, 7);
    agx_flist_set_compute_root_consts(l, 0, 0, 2, w);
    agx_flist_set_compute_root_view(l, 1, 0x2000000ull, 0x400);
    agx_flist_dispatch(l, groups, 1, 1);
}

TEST(a_list_of_dispatches_becomes_one_compute_blob_per_dispatch_in_order) {
    fx x;
    agx_flist l;
    agx_flist *lp = &l;
    agx_rtc_prog p = prog_csadd();
    agx_cd_sig s = sig_a();
    uint64_t fence = 0;
    char why[200];

    fx_open(&x);
    CHECK_EQ(agx_cfront_pso_add(agx_front_cfront(x.front), 7, &p, why, sizeof why), 0);
    agx_flist_init(&l, x.front, cap_err, NULL);
    record_csadd(&l, 4, &s);
    {
        const uint32_t w[2] = {5, 9};

        agx_flist_set_compute_root_consts(&l, 0, 0, 2, w);
        agx_flist_dispatch(&l, 2, 1, 1);
    }
    agx_flist_dispatch(&l, 0, 1, 1);        /* nothing */
    CHECK_EQ(g_errs, 0);
    reset_capture();
    l.refused = 0;
    CHECK_EQ(agx_flist_close(&l), 0);
    CHECK_EQ(g_errs, 0);
    CHECK_EQ(agx_cl_dispatch_count(&l.cl), 2);
    CHECK_EQ(agx_cl_pass_count(&l.cl), 0);
    CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, &fence), 0);
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), 2);
    for (uint32_t i = 0; i < 2; i++) {
        const agx_fake_submit *sub = agx_kmt_fake_submit_at(x.k, i);
        agx_submit_limits lim = {0, 1ull << 47, AGX_UMD_USC_EXEC_BASE, 8, AGX_SUBMIT_SIZE(8), 0};
        agx_submit_hdr h;
        agx_cmd_compute c;

        CHECK(sub != NULL);
        CHECK_EQ(sub->priv_size, AGX_SUBMIT_COMPUTE_SIZE);
        CHECK_EQ(agx_submit_validate_mapped(sub->priv, sub->priv_size, &lim), AGX_SUBMIT_OK);
        memcpy(&h, sub->priv, sizeof h);
        memcpy(&c, sub->priv + sizeof h, sizeof c);
        CHECK(h.flags & AGX_SUBMIT_FLAGS_COMPUTE);
        CHECK_EQ(c.cs.va, AGX_CS_VA_BASE + (uint64_t)i * AGX_CS_VA_STRIDE);
        CHECK_EQ(c.groups[0], i == 0 ? 4 : 2);
        CHECK_EQ(c.groups[1], 1);
        CHECK_EQ(c.local[0], 64);
        CHECK_EQ(c.ndata, 1);
        CHECK_EQ(c.data[0].va, 0x2000000ull);
        CHECK_EQ(sub->dma_va, c.cs.va);
    }
    CHECK_EQ(fence, agx_kmt_fake_submit_at(x.k, 1)->fence_value);
    CHECK_EQ(agx_cfront_runs(agx_front_cfront(x.front)), 2);
    agx_flist_free(&l);
    fx_close(&x);
}

TEST(a_dispatch_with_an_unresolved_binding_refuses_the_list_with_the_reason) {
    fx x;
    agx_flist l;
    agx_flist *lp = &l;
    agx_rtc_prog p = prog_csadd();
    agx_cd_sig s = sig_a();
    char why[200];

    fx_open(&x);
    CHECK_EQ(agx_cfront_pso_add(agx_front_cfront(x.front), 7, &p, why, sizeof why), 0);
    agx_flist_init(&l, x.front, cap_err, NULL);
    agx_flist_set_compute_root_signature(&l, 1, &s);
    agx_flist_set_compute_pipeline(&l, 7);
    agx_flist_dispatch(&l, 1, 1, 1);          /* nothing was set */
    CHECK_EQ(g_errs, 1);
    CHECK(l.refused);
    CHECK(strstr(g_log, "Dispatch:") != NULL);
    agx_flist_close(&l);
    CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, NULL), 1);
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), 0);
    reset_capture();
    agx_flist_reset(&l);
    agx_flist_set_compute_pipeline(&l, 99);   /* unknown pipeline */
    agx_flist_set_compute_root_signature(&l, 1, &s);
    agx_flist_dispatch(&l, 1, 1, 1);
    CHECK_EQ(g_errs, 1);
    CHECK(strstr(g_log, "no compute pipeline") != NULL);
    agx_flist_free(&l);
    fx_close(&x);
}

TEST(a_buffer_copy_after_a_dispatch_runs_after_it_and_a_mixed_list_is_refused) {
    fx x;
    agx_flist l;
    agx_flist *lp = &l;
    agx_rtc_prog p = prog_csadd();
    agx_cd_sig s = sig_a();
    agx_target t;
    char why[200];

    fx_open(&x);
    CHECK_EQ(agx_cfront_pso_add(agx_front_cfront(x.front), 7, &p, why, sizeof why), 0);
    agx_flist_init(&l, x.front, cap_err, NULL);
    record_csadd(&l, 1, &s);
    memset(&t, 0, sizeof t);
    t.gpu_va = 0x10000000ull; t.size_bytes = 0x4000; t.width = 64; t.height = 64; t.pitch_bytes = 256; t.format = AGX_FMT_RGBA8_UNORM; t.resource_id = 1;
    agx_flist_set_render_targets(&l, 1, &t, NULL);
    {
        const float c[4] = {0, 0, 0, 1};

        agx_flist_clear_rtv(&l, &t, c, 0);     /* a render pass in the same list */
    }
    CHECK_EQ(agx_flist_close(&l), 0);
    CHECK_EQ(agx_cl_pass_count(&l.cl), 1);
    CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, NULL), 1);
    CHECK(strstr(g_log, "mixes render passes and compute dispatches") != NULL);
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), 0);
    agx_flist_free(&l);
    fx_close(&x);
}

TEST(the_cs_buffer_ring_wraps_only_after_the_fence_of_its_last_use_completed) {
    fx x;
    agx_flist l;
    agx_flist *lp = &l;
    agx_rtc_prog p = prog_csadd();
    agx_cd_sig s = sig_a();
    uint64_t fence = 0;
    char why[200];

    fx_open(&x);
    CHECK_EQ(agx_cfront_pso_add(agx_front_cfront(x.front), 7, &p, why, sizeof why), 0);
    agx_flist_init(&l, x.front, cap_err, NULL);
    record_csadd(&l, 1, &s);
    CHECK_EQ(agx_flist_close(&l), 0);
    for (uint32_t i = 0; i < AGX_CS_RING; i++)
        CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, &fence), 0);
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), AGX_CS_RING);
    CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, &fence), 1);       /* entry 0 is still in flight (the fake completes nothing) */
    CHECK(strstr(g_log, "ring is full") != NULL);
    CHECK_EQ(g_errs, 1);
    agx_kmt_fake_set_completed(x.k, agx_kmt_fake_submit_at(x.k, 0)->fence_value);
    CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, &fence), 0);        /* entry 0 is free again: the same VA */
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), AGX_CS_RING + 1);
    {
        agx_cmd_compute c;

        memcpy(&c, agx_kmt_fake_submit_at(x.k, AGX_CS_RING)->priv + sizeof(agx_submit_hdr), sizeof c);
        CHECK_EQ(c.cs.va, AGX_CS_VA_BASE);
    }
    agx_flist_free(&l);
    fx_close(&x);
}

TEST(a_compute_shader_keeps_the_bytes_the_object_declares) {
    fx x;
    agx_front_shader fs;
    uint8_t dx[40];

    fx_open(&x);
    memset(dx, 0, sizeof dx);
    memcpy(dx, "DXBC", 4);
    dx[24] = 36;                                                 /* declared total size */
    CHECK_EQ(agx_front_cshader_create(x.front, dx, 0, &fs), AGX_FRONT_OK);
    CHECK_EQ(fs.size, 36);
    CHECK(fs.key != 0);
    agx_front_shader_free(&fs);
    memset(dx, 0x55, sizeof dx);
    CHECK_EQ(agx_front_cshader_create(x.front, dx, 0, &fs), AGX_FRONT_E_BYTES);
    CHECK_EQ(agx_front_cshader_create(x.front, dx, sizeof dx, &fs), AGX_FRONT_OK);   /* an explicit length is taken as it is */
    agx_front_shader_free(&fs);
    fx_close(&x);
}

TEST(cshader_tokens_are_converted_only_under_the_cs_bit) {     /* GG5SPEC C0 */
    fx x;
    agx_front_shader fs;
    uint32_t tok[8] = { 0x00050050u, 8u };                       /* cs_5_0, eight tokens */
    uint8_t dxil[48];

    fx_open(&x);
    agx_gg_set(AGX_GG_DEFAULT);
    reset_capture();
    CHECK_EQ(agx_front_cshader_create(x.front, tok, sizeof tok, &fs), AGX_FRONT_OK);
    CHECK(strstr(g_log, "kept as DXBC, not converted") != NULL);   /* no dxilconv on the host: kept, the compiler gives the reason later */
    CHECK_EQ(fs.info.kind, AGX_SHADER_DXBC_TOKENS);
    CHECK_EQ(fs.converted, 0);
    CHECK_EQ(fs.size, sizeof tok);
    agx_front_shader_free(&fs);
    memset(dxil, 0, sizeof dxil);                                /* a DXIL container is never converted */
    memcpy(dxil, "DXBC", 4);
    dxil[24] = 48;
    dxil[28] = 0x10; dxil[32] = 0; memcpy(dxil + 36, "DXIL", 4);
    reset_capture();
    (void)agx_front_cshader_create(x.front, dxil, sizeof dxil, &fs);
    CHECK(strstr(g_log, "converted by dxilconv") == NULL);
    agx_front_shader_free(&fs);
    agx_gg_set(AGX_GG_DEFAULT);
    fx_close(&x);
}

TEST(a_compute_pipeline_without_the_compiler_is_refused_with_a_reason) {
    fx x;
    char why[200] = "";
    const uint8_t dxil[8] = {'D', 'X', 'B', 'C', 0, 0, 0, 0};

    fx_open(&x);
    CHECK_EQ(agx_front_cpso_create(x.front, 3, dxil, sizeof dxil, why, sizeof why), AGX_FRONT_E_NO_SHADER);
    CHECK(strstr(why, "runtime compiler") != NULL);
    CHECK(agx_cfront_pso_find(agx_front_cfront(x.front), 3) == NULL);
    fx_close(&x);
}

/* E1: a kernel with a texture, a sampler and one buffer (Apple's tex-only layout: P_tex slot 0, P_smp slot 1, buffer slot 2): the resolver puts the texture state / sampler word of the tables
 * into the dispatch, the builder writes them into the CS buffer and points the pair slots at them; the Load sampler gets the default word */
TEST(resolve_and_build_place_the_descriptor_pair_arrays_of_a_texture_kernel) {
    agx_bind_range rg[3] = { { AGX_BIND_RANGE_SRV, 1, 0, 0, 0, 0 }, { AGX_BIND_RANGE_UAV, 1, 0, 0, 0, 0 }, { AGX_BIND_RANGE_SAMPLER, 1, 0, 0, 0, 0 } };
    agx_bind_param pr[2];
    agx_cd_sig sig;
    agx_cd_args args;
    agx_cd_desc t[2], sm[1];
    agx_rtc_prog prog;
    agx_dispatch d;
    agx_cs_desc *cd = calloc(1, sizeof *cd);
    uint8_t *img = calloc(1, AGX_CS_BYTES);
    const uint32_t code[2] = { 0x0000000e, 0 };
    char why[200] = "";
    const char *w = NULL;

    memset(pr, 0, sizeof pr); memset(&args, 0, sizeof args); memset(t, 0, sizeof t); memset(sm, 0, sizeof sm); memset(&prog, 0, sizeof prog); memset(&d, 0, sizeof d);
    pr[0].kind = AGX_BIND_PARAM_TABLE; pr[0].nranges = 2; pr[0].ranges = rg;
    pr[1].kind = AGX_BIND_PARAM_TABLE; pr[1].nranges = 1; pr[1].ranges = rg + 2;
    CHECK_EQ(agx_cd_sig_build(&sig, pr, 2), 0);
    t[0].kind = AGX_CD_D_TEXTURE; t[0].cls = 0; for (unsigned i = 0; i < 32; i++) t[0].state[i] = (uint8_t)(0x40 + i);
    t[1].kind = AGX_CD_D_BUFFER; t[1].cls = 1; t[1].va = 0x4000000ull; t[1].size = 0x100;
    sm[0].kind = AGX_CD_D_SAMPLER; sm[0].cls = 3; sm[0].state[0] = 0x11; sm[0].state[7] = 0x22;
    CHECK_EQ(agx_cd_set_table(&sig, &args, 0, t, 2, &w), 0);
    CHECK_EQ(agx_cd_set_table(&sig, &args, 1, sm, 1, &w), 0);
    prog.nbuf = 3; prog.nbindings = 3; prog.tex_pairs = AGX_CS_PAIR_TEX | AGX_CS_PAIR_SMP; prog.load_sampler = 1;
    prog.binding[0].cls = 3; prog.binding[0].reg = 0; prog.binding[0].slot = 0;
    prog.binding[1].cls = 1; prog.binding[1].reg = 0; prog.binding[1].slot = 2;
    prog.binding[2].cls = 5; prog.binding[2].reg = 0; prog.binding[2].slot = 0;
    CHECK_EQ(agx_cd_resolve(&sig, &args, &prog, &d, why, sizeof why), 0);
    CHECK_EQ(d.ntex, 1); CHECK_EQ(d.nsmp, 2); CHECK_EQ(d.slot[2], 0x4000000ull); CHECK_EQ(d.smp_state[0], 0x2200000000000011ull);
    cd->cs_va = AGX_CS_VA_BASE; cd->code = (const uint8_t *)code; cd->code_size = 4; cd->nslots = d.nslots;
    memcpy(cd->slot, d.slot, sizeof cd->slot);
    cd->groups[0] = cd->groups[1] = cd->groups[2] = 1; cd->local[0] = cd->local[1] = cd->local[2] = 1;
    cd->pairs = d.pairs; cd->ntex = d.ntex; cd->nsmp = d.nsmp; cd->load_sampler = d.load_sampler;
    memcpy(cd->tex_state, d.tex_state, sizeof cd->tex_state); memcpy(cd->smp_state, d.smp_state, sizeof cd->smp_state);
    CHECK_EQ(agx_cs_build(cd, img, NULL), AGX_CS_OK);
    uint64_t s0, s1, s2, l1;
    memcpy(&s0, img + AGX_CSB_TABLE, 8); memcpy(&s1, img + AGX_CSB_TABLE + 8, 8); memcpy(&s2, img + AGX_CSB_TABLE + 16, 8);
    memcpy(&l1, img + AGX_CSB_SMPSTATE + AGX_CS_SMP_STRIDE, 8);
    CHECK_EQ(s0, AGX_CS_VA_BASE + AGX_CSB_TEXSTATE); CHECK_EQ(s1, AGX_CS_VA_BASE + AGX_CSB_SMPSTATE); CHECK_EQ(s2, 0x4000000ull);
    CHECK_EQ(img[AGX_CSB_TEXSTATE + 31], 0x5f); CHECK_EQ(img[AGX_CSB_SMPSTATE], 0x11); CHECK_EQ(l1, AGX_CS_LOAD_SAMPLER_WORD);
    prog.binding[2].reg = 3;
    CHECK_EQ(agx_cd_resolve(&sig, &args, &prog, &d, why, sizeof why), -1);
    CHECK(strstr(why, "s3") != NULL);
    free(cd); free(img);
}

/* compute SRV textures from the DDI (section 13): the dispatch names the view (tex_src), agx_cfront_run swizzles the linear rows into the slot's texture shadow and builds the state for it */
static int rd_rows(void *u, uint64_t va, size_t len, void *out)
{
    (void)u;
    for (size_t k = 0; k < len; k++)
        ((uint8_t *)out)[k] = (uint8_t)(va + k);
    return 0;
}

TEST(a_ddi_texture_view_is_swizzled_into_the_texture_shadow_with_its_state) {
    agx_scene_texture t;
    agx_gen1_tex_image ti;
    struct agx3_tex_state_read ts;
    uint32_t w[8];
    char why[300] = "";

    memset(&t, 0, sizeof t);
    t.gpu_va = 0x5000000ull; t.width = t.height = 4; t.pitch_bytes = 256; t.dxgi_format = t.view_format = AGX_DXGI_R8G8B8A8_UNORM; t.layout = AGX_LAYOUT_LINEAR; t.mip_levels = 1;
    if (agx_gen1_tex_build(&t, NULL, rd_rows, AGX_CS_TEX_VA_BASE, &ti, why, sizeof why) != 0) {
        printf("      %s\n", why);
        CHECK(0);
        return;
    }
    memcpy(w, ti.state, 32);
    agx3_tex_state_read_unpack(&ts, w);
    CHECK_EQ(ts.base, AGX_CS_TEX_VA_BASE); CHECK_EQ(ts.width_m1, 3u); CHECK_EQ(ts.height_m1, 3u); CHECK(ts.tag > ts.base && ts.tag < ts.base + ti.bytes);
    CHECK_EQ(ti.mem[0], 0x00); CHECK_EQ(ti.mem[4], 0x04);          /* texel (1, 0) */
    CHECK_EQ(ti.mem[8], 0x00);                                       /* texel (0, 1): row 1 starts at pitch 256 = 0x5000100 -> low byte 0 */
    CHECK_EQ(ti.mem[9], 0x01);
    free(ti.mem);
    t.layout = AGX_LAYOUT_COMPRESSED;                                /* D3D11-PATH D.7: a rendered target is read in place (its own planes, nothing copied) */
    t.width = t.height = 64; t.size_bytes = 0x8000;
    CHECK_EQ(agx_gen1_tex_build(&t, NULL, rd_rows, AGX_CS_TEX_VA_BASE, &ti, why, sizeof why), 0);
    memcpy(w, ti.state, 32);
    agx3_tex_state_read_unpack(&ts, w);
    CHECK_EQ(ts.base, 0x5000000ull); CHECK_EQ(ts.tag, 0x5000000ull + 0x4000); CHECK(ts.compressed_w1 && ts.compressed_w3);
    CHECK(ti.mem == NULL && ti.bytes == 0);
    t.mip_levels = 2;                                                /* a rendered target has one level: refused with the reason */
    CHECK(agx_gen1_tex_build(&t, NULL, rd_rows, AGX_CS_TEX_VA_BASE, &ti, why, sizeof why) != 0);
    CHECK(why[0] != 0);
}

/* section 16: a 2-D array view (agx_scene_texture.layers): slice s at s * w * h * bpp, texel (x, y) of a slice at texfmt.texel_index, the state = texfmt.build_state('read', TARR, 'rgba8', 8, 4, 3)
 * for base 0x80800000 (type 0x23, slices - 1 in word 3 bit 14, no tag plane, not compressed); rows read from the linear allocation at (s * h + y) * pitch (pitch 64: rd_rows' bytes are the low VA byte) */
TEST(a_ddi_2d_array_view_is_built_slice_by_slice_with_the_array_state_of_texfmt) {
    static const uint8_t want[32] = { 0x23, 0x0a, 0x88, 0x76, 0x00, 0x18, 0x00, 0x00, 0x00, 0x00, 0x08, 0x08, 0x00, 0x80, 0x00, 0x00 };
    agx_scene_texture t;
    agx_gen1_tex_image ti;
    char why[300] = "";

    memset(&t, 0, sizeof t);
    t.gpu_va = 0x5000000ull; t.width = 8; t.height = 4; t.pitch_bytes = 64; t.dxgi_format = t.view_format = AGX_DXGI_R8G8B8A8_UNORM; t.layout = AGX_LAYOUT_LINEAR; t.mip_levels = 1;
    t.layers = 3;
    if (agx_gen1_tex_build(&t, NULL, rd_rows, 0x80800000ull, &ti, why, sizeof why) != 0) {
        printf("      %s\n", why);
        CHECK(0);
        return;
    }
    CHECK(!memcmp(ti.state, want, 32));
    CHECK_EQ(ti.bytes, 3u * 8 * 4 * 4);
    CHECK_EQ(ti.mem[4], 0x04);                                       /* texel (1, 0) of slice 0 */
    CHECK_EQ(ti.mem[8], 0x40); CHECK_EQ(ti.mem[9], 0x41);            /* texel (0, 1): the row at pitch 64 */
    CHECK_EQ(ti.mem[64], 0x10);                                      /* texel (4, 0): the x remainder above the 4 x 4 Morton block */
    CHECK_EQ(ti.mem[364], 0xd4);                                     /* texel (5, 3) of slice 2 at texfmt offset 364: row (2 * 4 + 3) * 64 = 0x2c0, byte 5 * 4 -> VA low byte 0xd4 */
    free(ti.mem);
    t.width = 6;                                                     /* not a power of two: refused with the reason */
    CHECK(agx_gen1_tex_build(&t, NULL, rd_rows, 0x80800000ull, &ti, why, sizeof why) != 0);
    CHECK(strstr(why, "array") != NULL);
}

TEST(a_dispatch_with_a_ddi_texture_view_submits_the_shadow_extent) {
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_ctx *ctx = NULL;
    agx_cfront *c;
    agx_rtc_prog p;
    agx_dispatch d;
    const uint32_t code[2] = { 0x0000000e, 0 };
    uint64_t fence = 0;
    char why[300] = "";
    agx_cmd_compute rec;

    CHECK(k != NULL);
    CHECK_EQ(agx_kmt_ctx_create(k, NULL, AGX_UMD_USC_EXEC_BASE, &ctx), 0);
    c = agx_cfront_create(k, NULL, NULL, NULL);
    memset(&p, 0, sizeof p);
    p.code = (uint8_t *)code; p.code_size = 4; p.local[0] = p.local[1] = p.local[2] = 1; p.nbuf = 2; p.tex_pairs = AGX_CS_PAIR_TEX | AGX_CS_PAIR_SMP; p.load_sampler = 0;
    CHECK_EQ(agx_cfront_pso_add(c, 3, &p, why, sizeof why), 0);
    memset(&d, 0, sizeof d);
    d.pso_id = 3; d.groups[0] = d.groups[1] = d.groups[2] = 1; d.nslots = 2; d.pairs = p.tex_pairs; d.ntex = 1; d.nsmp = 1;
    d.tex_src_mask = 1; d.tex_src[0].va = 0x5000000ull; d.tex_src[0].w = d.tex_src[0].h = 4; d.tex_src[0].pitch = 256; d.tex_src[0].fmt = AGX_DXGI_R8G8B8A8_UNORM; d.tex_src[0].levels = 1;
    CHECK_EQ(agx_cfront_run(c, ctx, &d, &fence, why, sizeof why), -1);       /* no reader yet */
    CHECK(strstr(why, "reader") != NULL);
    agx_cfront_set_reader(c, rd_rows, NULL);
    if (agx_cfront_run(c, ctx, &d, &fence, why, sizeof why) != 0) {
        printf("      %s\n", why);
        CHECK(0);
        return;
    }
    memcpy(&rec, agx_kmt_fake_submit_at(k, 0)->priv + sizeof(agx_submit_hdr), sizeof rec);
    CHECK_EQ(rec.ndata, 1u);
    CHECK_EQ(rec.data[0].va, AGX_CS_TEX_VA_BASE);
    CHECK(rec.data[0].size >= 64);
    agx_cfront_destroy(c);
    agx_kmt_ctx_destroy(k, ctx);
    agx_kmt_close(k);
}

/* GENMIPS: a table SRV and UAV of prebuilt hardware states over GPU-owned memory (agx_cd_desc.ext): the SRV state goes to texture element 0, the UAV's read twin and write state to element 1 (Apple's
 * pair of one texture index), the chain's extent is the one data extent (read + written), the dispatch is an in-place image writer, and a run submits that extent */
TEST(prebuilt_gpu_texture_states_fill_the_texture_and_image_slots_and_the_extent) {
    agx_bind_range r[2];
    agx_bind_param pr[3];
    agx_cd_sig s;
    agx_cd_args *a = calloc(1, sizeof *a);
    agx_rtc_prog p;
    agx_dispatch *d = calloc(1, sizeof *d);
    agx_cd_desc t;
    const uint32_t k[2] = { 0x0000000e, 0 };
    char why[200] = "";
    uint32_t w[4] = { 32, 32, 16, 16 };
    const char *why2 = "";
    agx_kmt *km = agx_kmt_fake_open();
    agx_kmt_ctx *ctx = NULL;
    agx_cfront *c;
    agx_cmd_compute rec;
    uint64_t fence = 0;

    memset(r, 0, sizeof r); memset(pr, 0, sizeof pr); memset(&p, 0, sizeof p);
    pr[0].kind = AGX_BIND_PARAM_CONSTANTS; pr[0].shader_register = 0; pr[0].num32 = 4;
    r[0].type = AGX_BIND_RANGE_SRV; r[0].num = 1; r[1].type = AGX_BIND_RANGE_UAV; r[1].num = 1;
    pr[1].kind = AGX_BIND_PARAM_TABLE; pr[1].ranges = &r[0]; pr[1].nranges = 1;
    pr[2].kind = AGX_BIND_PARAM_TABLE; pr[2].ranges = &r[1]; pr[2].nranges = 1;
    CHECK_EQ(agx_cd_sig_build(&s, pr, 3), 0);
    p.code = (uint8_t *)k; p.code_size = 4; p.local[0] = p.local[1] = 8; p.local[2] = 1; p.nbuf = 4; p.tex_pairs = AGX_CS_PAIR_TEX | AGX_CS_PAIR_IMG; p.load_sampler = 0;
    p.nbindings = 3;
    p.binding[0].cls = 3; p.binding[0].slot = 0;
    p.binding[1].cls = 4; p.binding[1].slot = 1;
    p.binding[2].cls = 2; p.binding[2].slot = 3;
    CHECK_EQ(agx_cd_set_consts(&s, a, 0, 0, 4, w, &why2), 0);
    memset(&t, 0, sizeof t);
    t.kind = AGX_CD_D_TEXTURE; t.cls = 0; t.va = 0x10000080000ull; t.size = 0x6000; t.ext = 1;
    memset(t.state, 0xa1, 32);
    CHECK_EQ(agx_cd_set_table(&s, a, 1, &t, 1, &why2), 0);
    memset(&t, 0, sizeof t);
    t.kind = AGX_CD_D_TEXTURE; t.cls = 1; t.va = 0x10000080000ull; t.size = 0x6000; t.ext = 1; t.has_rstate = 1;
    memset(t.state, 0xb2, 32); memset(t.rstate, 0xc3, 32);
    CHECK_EQ(agx_cd_set_table(&s, a, 2, &t, 1, &why2), 0);
    CHECK_EQ(agx_cd_resolve(&s, a, &p, d, why, sizeof why), 0);
    CHECK_EQ(d->img_inplace, 1u);
    CHECK_EQ(d->ntex, 2u);
    CHECK_EQ(d->ndata, 1u);
    CHECK_EQ(d->data[0].va, 0x10000080000ull);
    CHECK_EQ(d->uav_mask, 1u);
    CHECK_EQ(d->tex_state[0][0], 0xa1);
    CHECK_EQ(d->tex_state[1][0], 0xc3);                               /* the UAV's read twin */
    CHECK_EQ(d->img_state[1][0], 0xb2);                               /* its write state */
    CHECK_EQ(d->tex_src_mask | d->img_src_mask, 0u);                  /* no shadow copy: the memory is the GPU's own */
    CHECK(km != NULL);
    CHECK_EQ(agx_kmt_ctx_create(km, NULL, AGX_UMD_USC_EXEC_BASE, &ctx), 0);
    c = agx_cfront_create(km, NULL, NULL, NULL);
    CHECK_EQ(agx_cfront_pso_add(c, 3, &p, why, sizeof why), 0);
    d->pso_id = 3; d->groups[0] = d->groups[1] = 2; d->groups[2] = 1;
    d->tex_state[0][0] = 0xa1;
    if (agx_cfront_run(c, ctx, d, &fence, why, sizeof why) != 0) {
        printf("      %s\n", why);
        CHECK(0);
    } else {
        memcpy(&rec, agx_kmt_fake_submit_at(km, 0)->priv + sizeof(agx_submit_hdr), sizeof rec);
        CHECK_EQ(rec.ndata, 1u);
        CHECK_EQ(rec.data[0].va, 0x10000080000ull);
        CHECK_EQ(rec.flags, AGX_CMD_COMPUTE_F_CMPR);                       /* RTVSUB: the in-place image kernel asks the KMD for Apple's user word 0x104054b */
        d->img_inplace = 0;                                                /* the same dispatch without the in-place image: flags stay zero (every other kernel) */
        if (agx_cfront_run(c, ctx, d, &fence, why, sizeof why) == 0) {
            memcpy(&rec, agx_kmt_fake_submit_at(km, 1)->priv + sizeof(agx_submit_hdr), sizeof rec);
            CHECK_EQ(rec.flags, 0u);
        } else
            CHECK(0);
    }
    agx_cfront_destroy(c);
    agx_kmt_ctx_destroy(km, ctx);
    agx_kmt_close(km);
    free(a); free(d);
}

/* INTEGRATION.md 026: a RW texture (UAV) of a compute dispatch: uncompressed Morton image (texfmt.texel_index), the uncompressed read state and the PBE write state of texfmt.build_state for
 * base 0x1000080d000 (python3 tools/agx3asm/texfmt.py: build_state('read' / 'write', T2D, 'rgba8', 4, 4, base=0x1000080d000) and 'bgra8'); the write-back is the inverse of the build */
static uint8_t wb_mem[4 * 64];
static unsigned wb_calls;
static int wr_rows(void *u, uint64_t va, size_t len, const void *in)
{
    (void)u;
    if (va < 0x5000000ull || va - 0x5000000ull + len > sizeof wb_mem)
        return -1;
    memcpy(wb_mem + (va - 0x5000000ull), in, len);
    wb_calls++;
    return 0;
}

TEST(a_rw_texture_image_has_texfmts_uncompressed_read_state_and_write_state_and_writes_back) {
    static const uint8_t rd_want[32] = { 0x22, 0x0a, 0x88, 0x36, 0x00, 0x18, 0x00, 0x00, 0x00, 0x0d, 0x08, 0x00, 0x10, 0x00, 0x00, 0x00 };
    static const uint8_t wr_want[32] = { 0x22, 0x0a, 0xe4, 0x03, 0x80, 0x01, 0x00, 0x00, 0x00, 0x0d, 0x08, 0x00, 0x10, 0x00, 0x00, 0x00 };
    static const uint8_t wr_bgra[4] = { 0x22, 0x0a, 0xc6, 0x03 };
    agx_scene_texture t;
    agx_gen1_img_image ii;
    char why[300] = "";

    agx_gg_set(AGX_GG_DEFAULT);
    memset(&t, 0, sizeof t);
    t.gpu_va = 0x5000000ull; t.width = t.height = 4; t.pitch_bytes = 64; t.dxgi_format = t.view_format = AGX_DXGI_R8G8B8A8_UNORM; t.layout = AGX_LAYOUT_LINEAR; t.mip_levels = 1;
    if (agx_gen1_img_build(&t, NULL, rd_rows, 0x1000080d000ull, &ii, why, sizeof why) != 0) {
        printf("      %s\n", why);
        CHECK(0);
        return;
    }
    CHECK(!memcmp(ii.rstate, rd_want, 32));
    CHECK(!memcmp(ii.wstate, wr_want, 32));
    CHECK_EQ(ii.bytes, 64u);
    CHECK_EQ(ii.mem[4], 0x04);                                        /* texel (1, 0) */
    CHECK_EQ(ii.mem[8], 0x40);                                        /* texel (0, 1) at Morton 2: the row at pitch 64 */
    CHECK_EQ(ii.mem[16], 0x08);                                       /* texel (2, 0) at Morton 4 */
    CHECK_EQ(ii.mem[60], 0xcc);                                       /* texel (3, 3) */
    memset(wb_mem, 0, sizeof wb_mem); wb_calls = 0;
    CHECK_EQ(agx_gen1_img_writeback(&t, ii.mem, ii.bytes, NULL, wr_rows, why, sizeof why), 0);
    CHECK_EQ(wb_calls, 4u);                                           /* one row each, only the row bytes (the pitch padding stays) */
    for (unsigned y = 0; y < 4; y++)
        for (unsigned b = 0; b < 64; b++)
            if (wb_mem[y * 64 + b] != (b < 16 ? (uint8_t)(y * 64 + b) : 0)) {
                CHECK(0);
                y = 4;
                break;
            }
    free(ii.mem);
    t.dxgi_format = t.view_format = AGX_DXGI_B8G8R8A8_UNORM;
    CHECK_EQ(agx_gen1_img_build(&t, NULL, rd_rows, 0x1000080d000ull, &ii, why, sizeof why), 0);
    CHECK(!memcmp(ii.wstate, wr_bgra, 4));                            /* write swizzle 0xc6 (texfmt FMT bgra8) */
    free(ii.mem);
    t.dxgi_format = t.view_format = AGX_DXGI_R16G16_FLOAT;            /* no hardware-proven write of rg16f: refused with the reason */
    CHECK(agx_gen1_img_build(&t, NULL, rd_rows, 0x1000080d000ull, &ii, why, sizeof why) != 0);
    CHECK(strstr(why, "proven") != NULL);
    t.dxgi_format = t.view_format = AGX_DXGI_R8G8B8A8_UNORM;
    t.width = 6;                                                      /* not a power of two: built since NPOT_UAV is unconditional (GGRETIRE6; refused before) */
    CHECK_EQ(agx_gen1_img_build(&t, NULL, rd_rows, 0x1000080d000ull, &ii, why, sizeof why), 0);
    free(ii.mem);
    t.width = 4; t.height = 8;                                        /* h > w: the NPOT tile rule */
    CHECK_EQ(agx_gen1_img_build(&t, NULL, rd_rows, 0x1000080d000ull, &ii, why, sizeof why), 0);
    free(ii.mem);
    agx_gg_set(AGX_GG_DEFAULT);
}

/* NV12 N4 (AGX_GG_NPOT_UAV): uncompressed NPOT / tall R8 / R32 images, the captured 32-byte states of g11_cs_wr_np2_u (CAPTRIPG11 section 2; base 0x10000080000) and the captured tile layout
 * (R8 128x128 tiles, R32 64x64, row-major ceil(w/tw) per row, Morton inside, allocation sizes 0x78000 / 0x90000 / 0x20000 / 0x8000) */
static uint32_t g11_morton(uint32_t x, uint32_t y, uint32_t bits)
{
    uint32_t m = 0;

    for (uint32_t b = 0; b < bits; b++)
        m |= (x >> b & 1u) << (2 * b) | (y >> b & 1u) << (2 * b + 1);
    return m;
}

static int g11_check(uint32_t dxgi, uint32_t w, uint32_t h, const uint32_t rd[4], const uint32_t wr[4], uint32_t alloc, uint64_t base)
{
    agx_scene_texture t;
    agx_gen1_img_image ii;
    char why[300] = "";
    const uint32_t bpp = dxgi == 62u ? 1u : 4u, tb = dxgi == 62u ? 7u : 6u;
    uint32_t rs[4], ws[4];
    int bad = 0;

    memset(&t, 0, sizeof t);
    t.gpu_va = 0x5000000ull; t.width = w; t.height = h; t.pitch_bytes = w * bpp; t.dxgi_format = t.view_format = dxgi; t.layout = AGX_LAYOUT_LINEAR; t.mip_levels = 1;
    if (agx_gen1_img_build(&t, NULL, rd_rows, base, &ii, why, sizeof why) != 0) {
        printf("      %s\n", why);
        return 1;
    }
    memcpy(rs, ii.rstate, 16);
    memcpy(ws, ii.wstate, 16);
    for (int i = 0; i < 4; i++)
        bad |= rs[i] != rd[i] || ws[i] != wr[i];
    bad |= ii.bytes != alloc;
    if (!bad) {
        const uint32_t tpr = (w + (1u << tb) - 1) >> tb;
        const uint32_t tx = w >> tb, ty = h >> tb, ltx = (w - 1) >> tb;

        (void)tx; (void)ty; (void)ltx;
        for (uint32_t y = 0; y < h && !bad; y += 7)
            for (uint32_t x = 0; x < w; x += 5) {
                const uint32_t off = (((y >> tb) * tpr + (x >> tb)) << (2 * tb) | g11_morton(x & ((1u << tb) - 1), y & ((1u << tb) - 1), tb)) * bpp;
                /* rd_rows fills byte k of the row at va with (uint8_t)(va + k): the texel's first byte */
                const uint8_t want = (uint8_t)(t.gpu_va + (uint64_t)y * t.pitch_bytes + (uint64_t)x * bpp);

                if (off >= ii.bytes || ii.mem[off] != want) {
                    bad = 1;
                    break;
                }
            }
    }
    free(ii.mem);
    return bad;
}

TEST(npot_uav_images_use_the_captured_g11_tiles_states_and_allocation) {
    static const uint32_t r8_640x720[2][4] = { { 0xf9684022, 0x00167827, 0x00008000, 0x00000010 }, { 0x7f004022, 0x00016782, 0x00008000, 0x00000010 } };
    static const uint32_t r8_641x723[2][4] = { { 0x09684022, 0x00169028, 0x00008000, 0x00000010 }, { 0x80004022, 0x00016902, 0x00008000, 0x00000010 } };
    static const uint32_t r8_640x100[2][4] = { { 0xf9684022, 0x00031827, 0x00008000, 0x00000010 }, { 0x7f004022, 0x00003182, 0x00008000, 0x00000010 } };
    static const uint32_t r8_100x640[2][4] = { { 0x39684022, 0x0013f806, 0x00008000, 0x00000010 }, { 0x63004022, 0x00013f80, 0x00008000, 0x00000010 } };
    static const uint32_t r32_100x60[2][4] = { { 0x39684862, 0x0001d806, 0x00008000, 0x00000010 }, { 0x63004862, 0x00001d80, 0x00008000, 0x00000010 } };
    static const uint32_t r32_641x723[2][4] = { { 0x09684862, 0x00169028, 0x0002d800, 0x00000010 }, { 0x80004862, 0x00016902, 0x0002d800, 0x00000010 } };

    agx_gg_set(AGX_GG_DEFAULT);
    CHECK_EQ(g11_check(62u, 640, 720, r8_640x720[0], r8_640x720[1], 0x78000u, 0x10000080000ull), 0);
    CHECK_EQ(g11_check(62u, 641, 723, r8_641x723[0], r8_641x723[1], 0x90000u, 0x10000080000ull), 0);
    CHECK_EQ(g11_check(62u, 640, 100, r8_640x100[0], r8_640x100[1], 0x20000u, 0x10000080000ull), 0);
    CHECK_EQ(g11_check(62u, 100, 640, r8_100x640[0], r8_100x640[1], 0x20000u, 0x10000080000ull), 0);
    CHECK_EQ(g11_check(42u, 100, 60, r32_100x60[0], r32_100x60[1], 0x8000u, 0x10000080000ull), 0);
    CHECK_EQ(g11_check(42u, 641, 723, r32_641x723[0], r32_641x723[1], 0x210000u, 0x100002d8000ull), 0);
    agx_gg_set(AGX_GG_DEFAULT);
}

/* INTEGRATION.md 026: a UAV texture of a descriptor table (AGX_CD_D_TEXTURE with the view) is a RW texture of the dispatch: img_src_mask, not tex_src_mask; no refusal any more */
TEST(resolve_takes_a_rw_texture_view_as_an_image_of_the_dispatch) {
    agx_bind_range rg[1] = { { AGX_BIND_RANGE_UAV, 1, 0, 0, 0, 0 } };
    agx_bind_param pr[1];
    agx_cd_sig sig;
    agx_cd_args args;
    agx_cd_desc t[1];
    agx_rtc_prog prog;
    agx_dispatch d;
    char why[200] = "";
    const char *w = NULL;

    memset(pr, 0, sizeof pr); memset(&args, 0, sizeof args); memset(t, 0, sizeof t); memset(&prog, 0, sizeof prog); memset(&d, 0, sizeof d);
    pr[0].kind = AGX_BIND_PARAM_TABLE; pr[0].nranges = 1; pr[0].ranges = rg;
    CHECK_EQ(agx_cd_sig_build(&sig, pr, 1), 0);
    t[0].kind = AGX_CD_D_TEXTURE; t[0].cls = 1; t[0].va = 0x5000000ull; t[0].tx.w = t[0].tx.h = 4; t[0].tx.pitch = 64; t[0].tx.fmt = AGX_DXGI_R8G8B8A8_UNORM; t[0].tx.levels = 1;
    CHECK_EQ(agx_cd_set_table(&sig, &args, 0, t, 1, &w), 0);
    prog.nbuf = 2; prog.nbindings = 1; prog.tex_pairs = AGX_CS_PAIR_IMG | AGX_CS_PAIR_SMP;
    prog.binding[0].cls = 4; prog.binding[0].reg = 0; prog.binding[0].slot = 0;
    if (agx_cd_resolve(&sig, &args, &prog, &d, why, sizeof why) != 0) {
        printf("      %s\n", why);
        CHECK(0);
        return;
    }
    CHECK_EQ(d.img_src_mask, 1u);
    CHECK_EQ(d.tex_src_mask, 0u);
    CHECK_EQ(d.ntex, 1u);
    CHECK_EQ(d.tex_src[0].va, 0x5000000ull); CHECK_EQ(d.tex_src[0].pitch, 64u);
}

/* INTEGRATION.md 026: agx_cfront_run with a RW texture: no writer = refused; a fence that is not complete after the submission = refused (the write-back needs the finished image); complete =
 * the image is written back into the linear rows (the fake GPU leaves the shadow as built, so the rows come back unchanged) and the shadow is one of the submission's extents */
TEST(a_dispatch_with_a_rw_texture_writes_the_image_back_when_it_is_complete) {
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_ctx *ctx = NULL;
    agx_cfront *c;
    agx_rtc_prog p;
    agx_dispatch d;
    const uint32_t code[2] = { 0x0000000e, 0 };
    uint64_t fence = 0;
    char why[300] = "";
    agx_cmd_compute rec;

    CHECK(k != NULL);
    CHECK_EQ(agx_kmt_ctx_create(k, NULL, AGX_UMD_USC_EXEC_BASE, &ctx), 0);
    c = agx_cfront_create(k, NULL, NULL, NULL);
    memset(&p, 0, sizeof p);
    p.code = (uint8_t *)code; p.code_size = 4; p.local[0] = p.local[1] = p.local[2] = 1; p.nbuf = 2; p.tex_pairs = AGX_CS_PAIR_IMG | AGX_CS_PAIR_SMP;
    CHECK_EQ(agx_cfront_pso_add(c, 3, &p, why, sizeof why), 0);
    memset(&d, 0, sizeof d);
    d.pso_id = 3; d.groups[0] = d.groups[1] = d.groups[2] = 1; d.nslots = 2; d.pairs = p.tex_pairs; d.ntex = 1; d.nsmp = 1;
    d.img_src_mask = 1; d.tex_src[0].va = 0x5000000ull; d.tex_src[0].w = d.tex_src[0].h = 4; d.tex_src[0].pitch = 64; d.tex_src[0].fmt = AGX_DXGI_R8G8B8A8_UNORM; d.tex_src[0].levels = 1;
    agx_cfront_set_reader(c, rd_rows, NULL);
    CHECK_EQ(agx_cfront_run(c, ctx, &d, &fence, why, sizeof why), -1);
    CHECK(strstr(why, "writer") != NULL);
    agx_cfront_set_writer(c, wr_rows, NULL);
    CHECK_EQ(agx_cfront_run(c, ctx, &d, &fence, why, sizeof why), -1);     /* the fake completes nothing by itself */
    CHECK(strstr(why, "not complete") != NULL);
    agx_kmt_fake_set_completed(k, ~0ull);
    memset(wb_mem, 0, sizeof wb_mem); wb_calls = 0;
    if (agx_cfront_run(c, ctx, &d, &fence, why, sizeof why) != 0) {
        printf("      %s\n", why);
        CHECK(0);
        return;
    }
    CHECK_EQ(agx_cfront_writebacks(c), 1u);
    CHECK_EQ(wb_calls, 4u);
    CHECK_EQ(wb_mem[64 + 4], 0x44);                                   /* texel (1, 1) back at its linear place */
    memcpy(&rec, agx_kmt_fake_submit_at(k, agx_kmt_fake_submit_count(k) - 1)->priv + sizeof(agx_submit_hdr), sizeof rec);
    CHECK_EQ(rec.ndata, 1u);
    CHECK_EQ(rec.data[0].va & ~(uint64_t)(AGX_CS_TEX_STRIDE * (AGX_CS_RING - 1)), AGX_CS_TEX_VA_BASE);
    CHECK(rec.data[0].size >= 64);
    d.tex_src_mask = 2; d.tex_src[1] = d.tex_src[0]; d.ntex = 2;     /* the same allocation as an SRV too: refused (two shadow copies) */
    CHECK_EQ(agx_cfront_run(c, ctx, &d, &fence, why, sizeof why), -1);
    CHECK(strstr(why, "one allocation") != NULL);
    agx_cfront_destroy(c);
    agx_kmt_ctx_destroy(k, ctx);
    agx_kmt_close(k);
}

/* INTEGRATION.md 029: the cache hints and the RW texture write-back. A RW-texture dispatch never skips its invalidate (the write-back reads the shadow the GPU wrote), and the dispatch after a write-back
 * cleans everything (the CPU wrote the texture's rows), even when the front asked for both hints */
TEST(a_rw_texture_dispatch_keeps_its_invalidate_and_the_next_one_its_full_clean) {
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_ctx *ctx = NULL;
    agx_cfront *c;
    agx_rtc_prog p;
    agx_dispatch d, d2;
    const uint32_t code[2] = { 0x0000000e, 0 };
    uint64_t fence = 0;
    char why[300] = "";
    agx_submit_hdr h;

    CHECK(k != NULL);
    CHECK_EQ(agx_kmt_ctx_create(k, NULL, AGX_UMD_USC_EXEC_BASE, &ctx), 0);
    c = agx_cfront_create(k, NULL, NULL, NULL);
    memset(&p, 0, sizeof p);
    p.code = (uint8_t *)code; p.code_size = 4; p.local[0] = p.local[1] = p.local[2] = 1; p.nbuf = 2; p.tex_pairs = AGX_CS_PAIR_IMG | AGX_CS_PAIR_SMP;
    CHECK_EQ(agx_cfront_pso_add(c, 3, &p, why, sizeof why), 0);
    memset(&p, 0, sizeof p);
    p.code = (uint8_t *)code; p.code_size = 4; p.local[0] = p.local[1] = p.local[2] = 1;
    CHECK_EQ(agx_cfront_pso_add(c, 4, &p, why, sizeof why), 0);
    memset(&d, 0, sizeof d);
    d.pso_id = 3; d.groups[0] = d.groups[1] = d.groups[2] = 1; d.nslots = 2; d.pairs = AGX_CS_PAIR_IMG | AGX_CS_PAIR_SMP; d.ntex = 1; d.nsmp = 1;
    d.img_src_mask = 1; d.tex_src[0].va = 0x5000000ull; d.tex_src[0].w = d.tex_src[0].h = 4; d.tex_src[0].pitch = 64; d.tex_src[0].fmt = AGX_DXGI_R8G8B8A8_UNORM; d.tex_src[0].levels = 1;
    memset(&d2, 0, sizeof d2);
    d2.pso_id = 4; d2.groups[0] = d2.groups[1] = d2.groups[2] = 1;
    agx_cfront_set_reader(c, rd_rows, NULL);
    agx_cfront_set_writer(c, wr_rows, NULL);
    agx_kmt_fake_set_completed(k, ~0ull);
    agx_cfront_set_hints(c, AGX_SUBMIT_FLAGS_CACHE_HINTS);
    CHECK_EQ(agx_cfront_run(c, ctx, &d, &fence, why, sizeof why), 0);
    memcpy(&h, agx_kmt_fake_submit_at(k, agx_kmt_fake_submit_count(k) - 1)->priv, sizeof h);
    CHECK_EQ(h.flags & AGX_SUBMIT_FLAGS_CACHE_HINTS, 0u);            /* shadow written by the CPU (no clean hint), written back (no skip of the invalidate) */
    agx_cfront_set_hints(c, AGX_SUBMIT_FLAGS_CACHE_HINTS);
    CHECK_EQ(agx_cfront_run(c, ctx, &d2, &fence, why, sizeof why), 0);
    memcpy(&h, agx_kmt_fake_submit_at(k, agx_kmt_fake_submit_count(k) - 1)->priv, sizeof h);
    CHECK_EQ(h.flags & AGX_SUBMIT_FLAGS_CACHE_HINTS, AGX_SUBMIT_FLAGS_NO_CPU_READ);   /* after the write-back: the full clean */
    agx_cfront_set_hints(c, AGX_SUBMIT_FLAGS_CACHE_HINTS);
    CHECK_EQ(agx_cfront_run(c, ctx, &d2, &fence, why, sizeof why), 0);
    memcpy(&h, agx_kmt_fake_submit_at(k, agx_kmt_fake_submit_count(k) - 1)->priv, sizeof h);
    CHECK_EQ(h.flags & AGX_SUBMIT_FLAGS_CACHE_HINTS, AGX_SUBMIT_FLAGS_CACHE_HINTS);
    agx_cfront_destroy(c);
    agx_kmt_ctx_destroy(k, ctx);
    agx_kmt_close(k);
}

/* CDM launch word 0 by threadgroup shape (captured: c_d1_* 1-D groups 0, c_d2_8x8 / c_d3_4x4x4 / c_d3_tgz / c_tex_read groups with Y or Z > 1: bit 19) */
TEST(launch_word0_sets_bit19_for_groups_with_more_than_one_thread_in_y_or_z)
{
    static const uint32_t l1[3] = { 64, 1, 1 }, l2[3] = { 8, 8, 1 }, l3[3] = { 4, 4, 4 }, lz[3] = { 8, 1, 4 }, l1024[3] = { 1024, 1, 1 };

    CHECK_EQ(agx_cs_launch_word0(l1, l1), 0u);
    CHECK_EQ(agx_cs_launch_word0(l1024, l1024), 0u);
    CHECK_EQ(agx_cs_launch_word0(l2, l2), 0x00080000u);
    CHECK_EQ(agx_cs_launch_word0(l3, l3), 0x00080000u);
    CHECK_EQ(agx_cs_launch_word0(lz, lz), 0x00080000u);
}

/* CSFIX (G6DEC 1a): g6_cs_dir_4x2x1_t32 = local 32x1x1, grid 4x2x1 (128 x 2 x 1 threads): w0 0x00880000 (bit 23 is Apple's per-kernel class, ours stays 0 -> 0x00080000); the 1 x 1 genmips
 * launch has bit 19 clear.  Without AGX_GG_CSFIX the one-row group repeated in Y is refused as before. */
TEST(csfix_bit19_follows_the_grid_and_the_one_row_group_launches_only_with_the_bit)
{
    static const uint32_t code[1] = { 0x0000000eu };
    agx_cs_desc *cd = calloc(1, sizeof *cd);
    uint8_t *img = calloc(1, AGX_CS_BYTES);
    uint32_t w0;
    const uint32_t thr[3] = { 128, 2, 1 }, loc[3] = { 32, 1, 1 }, one[3] = { 1, 1, 1 };

    CHECK_EQ(agx_cs_launch_word0(thr, loc), 0x00080000u);
    CHECK_EQ(agx_cs_launch_word0(one, one), 0u);
    cd->cs_va = AGX_CS_VA_BASE; cd->code = (const uint8_t *)code; cd->code_size = 4; cd->nslots = 1; cd->slot[0] = 0x4000000ull;
    cd->groups[0] = 4; cd->groups[1] = 2; cd->groups[2] = 1; cd->local[0] = 32; cd->local[1] = cd->local[2] = 1;
    CHECK_EQ(agx_cs_build(cd, img, NULL), AGX_CS_OK);
    memcpy(&w0, img, 4);
    CHECK_EQ(w0, 0x00080000u);
    cd->groups[1] = 1;                                                  /* a single row of groups: clear (the 1-D rule) */
    memset(img, 0, AGX_CS_BYTES);
    CHECK_EQ(agx_cs_build(cd, img, NULL), AGX_CS_OK);
    memcpy(&w0, img, 4);
    CHECK_EQ(w0, 0u);
    cd->groups[0] = 1; cd->local[0] = 1;                                /* one thread: clear */
    memset(img, 0, AGX_CS_BYTES);
    CHECK_EQ(agx_cs_build(cd, img, NULL), AGX_CS_OK);
    memcpy(&w0, img, 4);
    CHECK_EQ(w0, 0u);
    agx_gg_set(AGX_GG_DEFAULT);
    free(cd); free(img);
}

/* INTEGRATION.md 013: our compute texture state for a 16x16 RGBA8 texture against Apple's (M5 capture c_tex_read 2026-11-19, argument table 0x100000e1ba0 -> state at 0x100000e1bc0,
 * 16x16 MTLPixelFormatRGBA8Unorm, usage read): every field except the base / tag addresses must be equal */
#if AGXUMD_VENDOR_DATA /* captured or vendor-compiled bytes: not in the public tree */
TEST(compute_texture_state_equals_apples_c_tex_read_state_except_the_addresses) {
    static const uint8_t apple[32] = { 0 };
    agx_scene_texture t;
    agx_gen1_tex_image ti;
    struct agx3_tex_state_read a, o;
    uint32_t w[8];
    char why[300] = "";

    memset(&t, 0, sizeof t);
    t.gpu_va = 0x5000000ull; t.width = t.height = 16; t.pitch_bytes = 256; t.dxgi_format = t.view_format = AGX_DXGI_R8G8B8A8_UNORM; t.layout = AGX_LAYOUT_LINEAR; t.mip_levels = 1;
    if (agx_gen1_tex_build(&t, NULL, rd_rows, AGX_CS_TEX_VA_BASE, &ti, why, sizeof why) != 0) {
        printf("      %s\n", why);
        CHECK(0);
        return;
    }
    if (getenv("AGXT_DUMP")) {
        for (int k = 0; k < 32; k++) printf("%02x%s", ti.state[k], k == 31 ? "\n" : " ");
    }
    memcpy(w, ti.state, 32);
    agx3_tex_state_read_unpack(&o, w);
    memcpy(w, apple, 32);
    agx3_tex_state_read_unpack(&a, w);
    a.base = o.base; a.tag = o.tag;
    CHECK_EQ(a.multi_level, 1u); CHECK_EQ(a.levels_m1, 4u);       /* Apple's texture has the full chain of 5 levels, ours one */
    a.multi_level = o.multi_level; a.levels_m1 = o.levels_m1;
    CHECK(memcmp(&a, &o, sizeof a) == 0);
    free(ti.mem);
}
#endif

/* INTEGRATION.md 013: the sampler-state field of the state block (byte 0 bits 6..7 of the LDSHDR sizes instruction `?7 00 00 0d`): 0 without a sampler pair (the proven buffer kernels stay 0x07),
 * 1 for a Load-only kernel (Apple's c_tex_read = the shape of cstexread: 0x47), 2 for two sampler elements (c_tex_sample: 0x87) */
static int sizes_byte(const uint8_t *img)
{
    for (unsigned k = AGX_CSB_USC; k + 10 < AGX_CSB_USC + 0x200; k++)
        if ((img[k] & 0x3f) == 0x07 && img[k + 1] == 0 && img[k + 2] == 0 && img[k + 3] == 0x0d && img[k - 7] == 0x0e)
            return img[k];
    return -1;
}

TEST(the_state_block_names_the_sampler_states_of_a_texture_kernel_like_apples_c_tex_read) {
    static const uint32_t code[1] = { 0x0000000eu };
    agx_cs_desc *cd = calloc(1, sizeof *cd);
    uint8_t *img = calloc(1, AGX_CS_BYTES);
    uint64_t lw;

    CHECK_EQ(agx_cs_sampler_field(0, 0, 0), 0u);
    CHECK_EQ(agx_cs_sampler_field(AGX_CS_PAIR_TEX | AGX_CS_PAIR_SMP, 1, 0), 1u);
    CHECK_EQ(agx_cs_sampler_field(AGX_CS_PAIR_TEX | AGX_CS_PAIR_SMP, 2, 2), 3u);
    CHECK_EQ(agx_cs_sampler_field(AGX_CS_PAIR_TEX | AGX_CS_PAIR_SMP, 2, 0), 2u);
    cd->cs_va = AGX_CS_VA_BASE; cd->code = (const uint8_t *)code; cd->code_size = 4; cd->nslots = 1; cd->slot[0] = 0x4000000ull;
    cd->groups[0] = cd->groups[1] = cd->groups[2] = 1; cd->local[0] = cd->local[1] = cd->local[2] = 1;
    CHECK_EQ(agx_cs_build(cd, img, NULL), AGX_CS_OK);
    CHECK_EQ(sizes_byte(img), 0x07);                                    /* a buffer kernel: unchanged */
    memset(img, 0, AGX_CS_BYTES);
    cd->nslots = 3; cd->slot[2] = 0x4000000ull; cd->pairs = AGX_CS_PAIR_TEX | AGX_CS_PAIR_SMP; cd->ntex = 1; cd->nsmp = 1; cd->load_sampler = 0;
    CHECK_EQ(agx_cs_build(cd, img, NULL), AGX_CS_OK);
    CHECK_EQ(sizes_byte(img), 0x47);                                    /* c_tex_read */
    memcpy(&lw, img + AGX_CSB_SMPSTATE, 8);
    CHECK_EQ(lw, 0x0000071b680f0000ull);                                 /* Apple's Load sampler word */
    free(cd); free(img);
}

/* PERF.md section 6: the chain stream. n = 1 is byte for byte the single-launch stream agx_cs_build writes (the macOS c_* capture shape: 10 launch words, 0x60000160, 0x40000000); n = 3 puts each
 * record's own launch words in order, the chain barrier between them, the proven barrier after the last, then the end word */
TEST(the_chain_stream_of_one_launch_is_the_single_dispatch_stream_and_of_three_names_each_state_block)
{
    static uint8_t img[3][AGX_CS_BYTES], one[AGX_CS_BYTES];
    uint8_t lw[3][AGX_CS_LAUNCH_BYTES];
    agx_cs_desc d;
    uint32_t w;

    memset(&d, 0, sizeof d);
    d.code = k_code; d.code_size = sizeof k_code; d.nslots = 2;
    d.groups[0] = 4; d.groups[1] = d.groups[2] = 1;
    d.local[0] = 64; d.local[1] = d.local[2] = 1;
    for (uint32_t i = 0; i < 3; i++) {
        d.cs_va = AGX_CS_VA_BASE + (uint64_t)i * AGX_CS_VA_STRIDE;
        d.groups[0] = 4 + i;
        CHECK_EQ(agx_cs_build(&d, img[i], NULL), AGX_CS_OK);
        memcpy(lw[i], img[i], AGX_CS_LAUNCH_BYTES);
    }
    memcpy(one, img[0], sizeof one);
    CHECK_EQ(agx_cs_chain_stream(one, (const uint8_t (*)[AGX_CS_LAUNCH_BYTES])lw, 1, AGX_CS_BARRIER_FULL), 0x30);
    CHECK(memcmp(one, img[0], sizeof one) == 0);
    memcpy(&w, img[0] + 40, 4); CHECK_EQ(w, AGX_CS_BARRIER_SINGLE);
    memcpy(&w, img[0] + 44, 4); CHECK_EQ(w, AGX_CS_STREAM_END);
    CHECK_EQ(agx_cs_chain_stream(img[0], (const uint8_t (*)[AGX_CS_LAUNCH_BYTES])lw, 3, AGX_CS_BARRIER_FULL), 3 * 0x2c + 4);
    for (uint32_t i = 0; i < 3; i++) {
        uint64_t usc = AGX_CS_VA_BASE + (uint64_t)i * AGX_CS_VA_STRIDE + AGX_CSB_USC;

        CHECK(memcmp(img[0] + 0x2c * i, lw[i], AGX_CS_LAUNCH_BYTES) == 0);
        memcpy(&w, img[0] + 0x2c * i + 8, 4); CHECK_EQ(w, (uint32_t)(usc >> 6));        /* launch word 2: record i's own state block */
        memcpy(&w, img[0] + 0x2c * i + 16, 4); CHECK_EQ(w, (4 + i) * 64);               /* its thread count */
        memcpy(&w, img[0] + 0x2c * i + 40, 4); CHECK_EQ(w, i < 2 ? AGX_CS_BARRIER_FULL : AGX_CS_BARRIER_SINGLE);
    }
    memcpy(&w, img[0] + 3 * 0x2c, 4); CHECK_EQ(w, AGX_CS_STREAM_END);
    CHECK(memcmp(img[0] + AGX_CSB_USC, one + AGX_CSB_USC, AGX_CS_BYTES - AGX_CSB_USC) == 0);   /* the rest of the first buffer is its own */
    CHECK_EQ(agx_cs_chain_stream(img[0], (const uint8_t (*)[AGX_CS_LAUNCH_BYTES])lw, AGX_CS_CHAIN_MAX + 1, AGX_CS_BARRIER_FULL), AGX_CS_E_ARG);
}

/* GENMIPS4: the stream of a chain of in-place image dispatches is Apple's generateMipmaps stream (g6_genmips_up: 6 launches, 71 words + the end word): a leading 0x60000160, two 0x60001160 behind
 * every launch but the last, nothing behind the last launch (CDM stream 0x100000f0000..0x11c, BARRIER f0000 / f002c / f0030 / f005c / ... / f00f0, LAUNCH 5 at f00f4) */
TEST(genmips4_the_image_chain_stream_has_apples_generate_mipmaps_barriers)
{
    static uint8_t img[6][AGX_CS_BYTES];
    uint8_t lw[6][AGX_CS_LAUNCH_BYTES];
    agx_cs_desc d;
    uint32_t w, i;

    memset(&d, 0, sizeof d);
    d.code = k_code; d.code_size = sizeof k_code; d.nslots = 2;
    d.groups[0] = 4; d.groups[1] = d.groups[2] = 1;
    d.local[0] = 64; d.local[1] = d.local[2] = 1;
    for (i = 0; i < 6; i++) {
        d.cs_va = AGX_CS_VA_BASE + (uint64_t)i * AGX_CS_VA_STRIDE;
        CHECK_EQ(agx_cs_build(&d, img[i], NULL), AGX_CS_OK);
        memcpy(lw[i], img[i], AGX_CS_LAUNCH_BYTES);
    }
    CHECK_EQ(agx_cs_chain_stream_img(img[0], (const uint8_t (*)[AGX_CS_LAUNCH_BYTES])lw, 6), 0x11c + 4);
    memcpy(&w, img[0], 4); CHECK_EQ(w, 0x60000160u);
    for (i = 0; i < 6; i++) {
        const size_t lo = 4 + (size_t)i * 0x30;                           /* LAUNCH i at f0004, f0034, f0064 ... */

        CHECK(memcmp(img[0] + lo, lw[i], AGX_CS_LAUNCH_BYTES) == 0);
        if (i < 5) {
            memcpy(&w, img[0] + lo + 0x28, 4); CHECK_EQ(w, 0x60001160u);
            memcpy(&w, img[0] + lo + 0x2c, 4); CHECK_EQ(w, 0x60001160u);
        }
    }
    memcpy(&w, img[0] + 4 + 5 * 0x30 + 0x28, 4); CHECK_EQ(w, AGX_CS_STREAM_END);   /* behind LAUNCH 5 (f00f4 + 0x28 = f011c) */
    CHECK_EQ(agx_cs_chain_stream_img(img[0], (const uint8_t (*)[AGX_CS_LAUNCH_BYTES])lw, AGX_CS_CHAIN_MAX + 1), AGX_CS_E_ARG);
    CHECK_EQ(agx_cs_chain_stream_img(img[0], (const uint8_t (*)[AGX_CS_LAUNCH_BYTES])lw, 0), AGX_CS_E_ARG);
}

/* PERF.md section 6 (ComputeBatch): ten dispatches of one list become a chain of 8 and a chain of 2: one CHAIN blob each, the records on consecutive ring slots, the cache hints per chain (the first
 * chain cleans everything and skips the invalidate, the last one cleans only the CS buffers and keeps it); off (0), every dispatch is its own blob as before */
TEST(compute_batch_puts_the_dispatches_of_a_list_into_chains_of_up_to_eight)
{
    agx_submit_limits lim = {0, 1ull << 47, AGX_UMD_USC_EXEC_BASE, 8, AGX_SUBMIT_PRIV_MAX, 0};
    agx_rtc_prog p = prog_csadd();
    agx_cd_sig s = sig_a();
    uint64_t fence = 0;
    char why[200];

    for (int mode = 0; mode <= 2; mode++) {
        fx x;
        agx_flist l;
        agx_flist *lp = &l;
        char mv[16];

        snprintf(mv, sizeof mv, "%d", mode);
        setenv("AGXUMD_COMPUTEBATCH", mv, 1);
        fx_open(&x);
        agx_kmt_fake_set_completed(x.k, ~0ull);
        CHECK_EQ(agx_cfront_pso_add(agx_front_cfront(x.front), 7, &p, why, sizeof why), 0);
        agx_flist_init(&l, x.front, cap_err, NULL);
        for (uint32_t i = 0; i < 10; i++)
            record_csadd(&l, 1 + i, &s);
        CHECK_EQ(agx_flist_close(&l), 0);
        CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, &fence), 0);
        CHECK_EQ(agx_cfront_runs(agx_front_cfront(x.front)), 10);
        if (mode == 0) {
            CHECK_EQ(agx_kmt_fake_submit_count(x.k), 10);
            CHECK_EQ(agx_cfront_chains(agx_front_cfront(x.front)), 0);
        } else {
            CHECK_EQ(agx_kmt_fake_submit_count(x.k), 2);
            CHECK_EQ(agx_cfront_chains(agx_front_cfront(x.front)), 2);
            for (uint32_t j = 0; j < 2; j++) {
                const agx_fake_submit *sub = agx_kmt_fake_submit_at(x.k, j);
                const uint32_t n = j == 0 ? 8 : 2;
                agx_submit_hdr h;
                agx_cmd_compute c;

                CHECK_EQ(sub->priv_size, AGX_SUBMIT_COMPUTE_SIZE_N(n));
                CHECK_EQ(agx_submit_validate_mapped(sub->priv, sub->priv_size, &lim), AGX_SUBMIT_OK);
                memcpy(&h, sub->priv, sizeof h);
                CHECK_EQ(h.pass_count, n);
                CHECK_EQ(h.flags & ~AGX_SUBMIT_FLAGS_CACHE_HINTS, AGX_SUBMIT_FLAGS_COMPUTE | AGX_SUBMIT_FLAGS_CHAIN);
                CHECK_EQ(h.flags & AGX_SUBMIT_FLAGS_CACHE_HINTS, j == 0 ? AGX_SUBMIT_FLAGS_NO_CPU_READ : AGX_SUBMIT_FLAGS_CPU_CLEAN_EXCEPT_CS);
                for (uint32_t i = 0; i < n; i++) {
                    memcpy(&c, sub->priv + sizeof h + i * sizeof c, sizeof c);
                    CHECK_EQ(c.cs.va, AGX_CS_VA_BASE + (uint64_t)((8 * j + i) % AGX_CS_RING) * AGX_CS_VA_STRIDE);
                    CHECK_EQ(c.groups[0], 1 + 8 * j + i);
                }
                memcpy(&c, sub->priv + sizeof h, sizeof c);
                CHECK_EQ(sub->dma_va, c.cs.va);
            }
            CHECK(strstr(g_log, "compute batching on") != NULL);
        }
        agx_flist_free(&l);
        fx_close(&x);
    }
    setenv("AGXUMD_COMPUTEBATCH", "0", 1); /* INTEGRATION.md 066: back to the pinned off value (unset = the built-in default) */
}

/* GENMIPS4: a list of in-place image dispatches (img_inplace set) goes out as ONE chain whose record 0 carries the compressed-image flag and whose CS buffers got the LDSHDR sizes byte; a list of
 * plain dispatches is unchanged (no flag, no log line) */
TEST(genmips4_a_chain_of_in_place_image_dispatches_carries_the_flag_and_the_sizes_log)
{
    agx_rtc_prog p = prog_csadd();
    agx_cd_sig s = sig_a();
    uint64_t fence = 0;
    char why[200];

    p.ustage_end = 16;
    for (int img = 0; img <= 1; img++) {
        fx x;
        agx_flist l;
        agx_flist *lp = &l;
        agx_cmd_compute c;
        const agx_fake_submit *sub;

        setenv("AGXUMD_COMPUTEBATCH", "1", 1);
        fx_open(&x);
        agx_kmt_fake_set_completed(x.k, ~0ull);
        CHECK_EQ(agx_cfront_pso_add(agx_front_cfront(x.front), 7, &p, why, sizeof why), 0);
        agx_flist_init(&l, x.front, cap_err, NULL);
        for (uint32_t i = 0; i < 3; i++)
            record_csadd(&l, 1 + i, &s);
        CHECK_EQ(agx_flist_close(&l), 0);
        for (uint32_t i = 0; img && i < l.cl.ndisp; i++)
            l.cl.disp[i].img_inplace = 1;
        g_log[0] = 0;
        CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, &fence), 0);
        CHECK_EQ(agx_kmt_fake_submit_count(x.k), 1);
        sub = agx_kmt_fake_submit_at(x.k, 0);
        memcpy(&c, sub->priv + sizeof(agx_submit_hdr), sizeof c);
        CHECK_EQ(c.flags, img ? AGX_CMD_COMPUTE_F_CMPR : 0u);
        CHECK_EQ(strstr(g_log, "compute chain dispatch 2: LDSHDR sizes byte 1 = 2") != NULL, img);
        agx_flist_free(&l);
        fx_close(&x);
    }
    setenv("AGXUMD_COMPUTEBATCH", "0", 1);
}

/* IMGSTORE.md: launch word 10 is Apple's 0x60000160 by default and 0x60001160 with barrier_or = AGX_CS_BARRIER_IMG_WRITE (c2_twr_lin_rgba8 d000 iokit-000100c5c000 +0x28) */
TEST(the_cdm_barrier_word_carries_bit12_only_when_asked_for_an_image_write) {
    static const uint32_t code[1] = { 0x0000000eu };
    agx_cs_desc *cd = calloc(1, sizeof *cd);
    uint8_t *img = calloc(1, AGX_CS_BYTES);
    uint32_t w;

    cd->cs_va = AGX_CS_VA_BASE; cd->code = (const uint8_t *)code; cd->code_size = 4; cd->nslots = 1; cd->slot[0] = 0x4000000ull;
    cd->groups[0] = cd->groups[1] = cd->groups[2] = 1; cd->local[0] = cd->local[1] = cd->local[2] = 1;
    CHECK_EQ(agx_cs_build(cd, img, NULL), AGX_CS_OK);
    memcpy(&w, img + 40, 4);
    CHECK_EQ(w, 0x60000160u);
    cd->barrier_or = AGX_CS_BARRIER_IMG_WRITE | 0x80000000u;            /* only bit 12 is taken */
    CHECK_EQ(agx_cs_build(cd, img, NULL), AGX_CS_OK);
    memcpy(&w, img + 40, 4);
    CHECK_EQ(w, 0x60001160u);
    memcpy(&w, img + 44, 4);
    CHECK_EQ(w, 0x40000000u);
    free(cd); free(img);
}

/* IMGSTORE.md: AGXUMD_CS_IMGSZ 3 gives the image-only kernel Apple's sizes bytes `07 01 00 0d` (c2_twr_lin_rgba8, kern 325); off = the old `47 00 00 0d` */
TEST(the_sizes_instruction_takes_apples_image_write_bytes_only_when_asked) {
    static const uint32_t code[1] = { 0x0000000eu };
    agx_cs_desc *cd = calloc(1, sizeof *cd);
    uint8_t *img = calloc(1, AGX_CS_BYTES);
    static const uint8_t apple[4] = {0x07, 0x01, 0x00, 0x0d}, old[4] = {0x47, 0x00, 0x00, 0x0d};
    const uint8_t *p = NULL;

    cd->cs_va = AGX_CS_VA_BASE; cd->code = (const uint8_t *)code; cd->code_size = 4; cd->nslots = 2;
    cd->groups[0] = cd->groups[1] = cd->groups[2] = 1; cd->local[0] = cd->local[1] = cd->local[2] = 1;
    cd->pairs = AGX_CS_PAIR_IMG | AGX_CS_PAIR_SMP; cd->ntex = 1; cd->nsmp = 1;
    CHECK_EQ(agx_cs_build(cd, img, NULL), AGX_CS_OK);
    for (size_t o = AGX_CSB_USC; o + 4 <= AGX_CSB_TABLE && !p; o += 2)   /* the sizes instruction follows the LDSHDR (byte 3 = 0x0e) */
        if (img[o + 3] == 0x0e && img[o + 13] == 0x0d)
            p = img + o + 10;
    CHECK(p != NULL);
    CHECK_EQ(memcmp(p, old, 4), 0);
    cd->sizes_img_on = 1; cd->sizes_b1 = 1; cd->sizes_smp0 = 1;
    CHECK_EQ(agx_cs_build(cd, img, NULL), AGX_CS_OK);
    CHECK_EQ(memcmp(p, apple, 4), 0);
    free(cd); free(img);
}

/* IMGSTORE.md 6: the default sizes bytes come from the program's staging size: Apple's U0/32 store (ustage_end 8) of an image-only kernel = `07 01 00 0d` (the bytes that landed in
 * M2-PREP 77), two stores (U0, U8: 16) byte 1 = 2 as g_k_tex, a read-only kernel with U0/8 / U2/8 windows (4) keeps the old `47 00 00 0d`, the old U24/32 window would need 4 */
TEST(the_sizes_byte1_follows_the_staging_size_of_the_program_like_apples_kernels) {
    static const uint32_t code[1] = { 0x0000000eu };
    agx_cs_desc *cd = calloc(1, sizeof *cd);
    uint8_t *img = calloc(1, AGX_CS_BYTES);
    static const uint8_t apple[4] = {0x07, 0x01, 0x00, 0x0d}, two[4] = {0x07, 0x02, 0x00, 0x0d}, rd[4] = {0x47, 0x00, 0x00, 0x0d};
    const uint8_t *p = NULL;

    cd->cs_va = AGX_CS_VA_BASE; cd->code = (const uint8_t *)code; cd->code_size = 4; cd->nslots = 2;
    cd->groups[0] = cd->groups[1] = cd->groups[2] = 1; cd->local[0] = cd->local[1] = cd->local[2] = 1;
    cd->pairs = AGX_CS_PAIR_IMG | AGX_CS_PAIR_SMP; cd->ntex = 1; cd->nsmp = 1;
    agx_cs_set_sizes(cd, 8, 1);
    CHECK_EQ(cd->sizes_b1, 1u);
    CHECK_EQ(agx_cs_build(cd, img, NULL), AGX_CS_OK);
    for (size_t o = AGX_CSB_USC; o + 4 <= AGX_CSB_TABLE && !p; o += 2)
        if (img[o + 3] == 0x0e && img[o + 13] == 0x0d)
            p = img + o + 10;
    CHECK(p != NULL);
    CHECK_EQ(memcmp(p, apple, 4), 0);
    agx_cs_set_sizes(cd, 16, 1);
    CHECK_EQ(agx_cs_build(cd, img, NULL), AGX_CS_OK);
    CHECK_EQ(memcmp(p, two, 4), 0);
    agx_cs_set_sizes(cd, 32, 0);
    CHECK_EQ(cd->sizes_b1, 4u);
    cd->pairs = AGX_CS_PAIR_TEX | AGX_CS_PAIR_SMP; cd->load_sampler = 0;
    agx_cs_set_sizes(cd, 4, 0);
    CHECK_EQ(cd->sizes_img_on, 0u);
    CHECK_EQ(agx_cs_build(cd, img, NULL), AGX_CS_OK);
    CHECK_EQ(memcmp(p, rd, 4), 0);
    free(cd); free(img);
}

/* PERF.md section 7 (ComputeScope): with batching, a list of 10 dispatches over a registered UAV allocation = two chains. Chain 0 (NO_CPU_READ) carries the CPU-written ranges as clean[] and the UAV
 * allocation as inval[]; chain 1 (CPU_CLEAN_EXCEPT_CS) takes nothing and invalidates the pending UAV allocation once (no duplicate). The next list's first chain cleans the CS buffers the first list
 * wrote. A UAV that is no registered allocation sends no table (the full phases). Switch off: no table at all. */
TEST(compute_scope_tables_clean_the_cpu_writes_and_invalidate_the_uav_allocations)
{
    agx_submit_limits lim = {0, 1ull << 47, AGX_UMD_USC_EXEC_BASE, 8, AGX_SUBMIT_PRIV_MAX, 0};
    agx_rtc_prog p = prog_csadd();
    agx_cd_sig s = sig_a();
    uint64_t fence = 0;
    char why[200];

    for (int on = 0; on <= 1; on++) {
        fx x;
        agx_flist l;
        agx_flist *lp = &l;
        agx_kmt_alloc uav, up;
        void *cpu = NULL;
        uint32_t tables = 0, full = 0, base;

        setenv("AGXUMD_COMPUTEBATCH", "1", 1);
        setenv("AGXUMD_COMPUTESCOPE", on ? "1" : "0", 1);
        fx_open(&x);
        agx_kmt_fake_set_completed(x.k, ~0ull);
        CHECK_EQ(agx_cfront_pso_add(agx_front_cfront(x.front), 7, &p, why, sizeof why), 0);
        CHECK_EQ(agx_kmt_alloc_buffer_at(x.k, 0x2000000ull, 0x10000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &uav), AGX_KMT_OK);
        CHECK_EQ(agx_kmt_alloc_buffer_at(x.k, 0x3000000ull, 0x8000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &up), AGX_KMT_OK);
        CHECK_EQ(agx_front_mem_register(x.front, &uav), AGX_FRONT_OK);
        CHECK_EQ(agx_kmt_lock(x.k, &up, &cpu), AGX_KMT_OK);                        /* the CPU wrote an upload buffer */
        CHECK_EQ(agx_kmt_unlock(x.k, &up), AGX_KMT_OK);
        for (int pass = 0; pass < 2; pass++) {
            base = agx_kmt_fake_submit_count(x.k);
            agx_flist_init(&l, x.front, cap_err, NULL);
            for (uint32_t i = 0; i < 10; i++)
                record_csadd(&l, 1 + i, &s);
            CHECK_EQ(agx_flist_close(&l), 0);
            CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, &fence), 0);
            CHECK_EQ(agx_kmt_fake_submit_count(x.k), base + 2);
            for (uint32_t j = 0; j < 2; j++) {
                const agx_fake_submit *sub = agx_kmt_fake_submit_at(x.k, base + j);
                const uint32_t n = j == 0 ? 8 : 2;
                agx_submit_hdr h;
                agx_cache_ranges t;
                const unsigned char *ent = NULL;
                agx_va_range r;

                CHECK_EQ(agx_submit_validate_mapped(sub->priv, sub->priv_size, &lim), AGX_SUBMIT_OK);
                memcpy(&h, sub->priv, sizeof h);
                CHECK_EQ(h.flags & AGX_SUBMIT_FLAGS_CACHE_HINTS, j == 0 ? AGX_SUBMIT_FLAGS_NO_CPU_READ : AGX_SUBMIT_FLAGS_CPU_CLEAN_EXCEPT_CS);
                if (!on) {
                    CHECK_EQ(sub->priv_size, AGX_SUBMIT_COMPUTE_SIZE_N(n));
                    CHECK_EQ(agx_submit_get_ranges(sub->priv, sub->priv_size, &t, &ent), 0);
                    continue;
                }
                CHECK_EQ(agx_submit_get_ranges(sub->priv, sub->priv_size, &t, &ent), 1);
                CHECK_EQ(sub->priv_size, AGX_SUBMIT_COMPUTE_SIZE_N(n) + AGX_SUBMIT_RANGES_BYTES(t.nclean + t.ninval));
                CHECK_EQ(t.ninval, 1u);
                memcpy(&r, ent + (size_t)t.nclean * sizeof r, sizeof r);
                CHECK_EQ(r.va, 0x2000000ull);
                CHECK_EQ(r.size, 0x10000u);
                if (j == 1) {
                    CHECK_EQ(t.nclean, 0u);                                          /* CPU_CLEAN_EXCEPT_CS: nothing taken */
                    continue;
                }
                CHECK(t.nclean >= 1u);
                {
                    int saw_up = 0, saw_cs = 0;

                    for (uint32_t i = 0; i < t.nclean; i++) {
                        memcpy(&r, ent + (size_t)i * sizeof r, sizeof r);
                        if (r.va <= 0x3000000ull && r.va + r.size >= 0x3008000ull)
                            saw_up = 1;
                        if (r.va <= AGX_CS_VA_BASE && r.va + r.size >= AGX_CS_VA_BASE + AGX_CS_BYTES)
                            saw_cs = 1;
                    }
                    CHECK_EQ(saw_up, pass == 0);                                   /* the upload buffer: in the first take only */
                    CHECK_EQ(saw_cs, pass == 1);                                   /* the CS buffers the first list wrote: in the second list's first take */
                }
            }
            agx_flist_free(&l);
        }
        agx_front_cscope_counts(x.front, &tables, &full);
        CHECK_EQ(tables, on ? 4u : 0u);
        CHECK_EQ(full, 0u);
        if (on) {   /* a UAV outside every registered allocation: no table */
            const agx_fake_submit *sub;

            base = agx_kmt_fake_submit_count(x.k);
            agx_flist_init(&l, x.front, cap_err, NULL);
            {
                const uint32_t w[2] = {0x1000, 3};

                agx_flist_set_compute_root_signature(&l, 1, &s);
                agx_flist_set_compute_pipeline(&l, 7);
                agx_flist_set_compute_root_consts(&l, 0, 0, 2, w);
                agx_flist_set_compute_root_view(&l, 1, 0x5000000ull, 0x400);
                agx_flist_dispatch(&l, 1, 1, 1);
            }
            CHECK_EQ(agx_flist_close(&l), 0);
            CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, &fence), 0);
            CHECK_EQ(agx_kmt_fake_submit_count(x.k), base + 1);
            sub = agx_kmt_fake_submit_at(x.k, base);
            CHECK_EQ(sub->priv_size, AGX_SUBMIT_COMPUTE_SIZE);
            agx_front_cscope_counts(x.front, &tables, &full);
            CHECK_EQ(full, 1u);
            agx_flist_free(&l);
            CHECK(strstr(g_log, "compute cache scope on") != NULL);
        }
        fx_close(&x);
    }
    setenv("AGXUMD_COMPUTEBATCH", "0", 1); /* INTEGRATION.md 066: back to the pinned off value (unset = the built-in default) */
    setenv("AGXUMD_COMPUTESCOPE", "0", 1); /* INTEGRATION.md 066: back to the pinned off value (unset = the built-in default) */
}

/* PERF.md section 7 (LAT3): with the switch on, one ExecuteCommandLists = one line with the counted submissions; off = no line */
static char g_lat_line[512];
static int g_lat_lines;
static void lat_cap(const char *line)
{
    snprintf(g_lat_line, sizeof g_lat_line, "%s", line);
    g_lat_lines++;
}

TEST(lat3_line_per_execute_counts_the_submissions)
{
    agx_rtc_prog p = prog_csadd();
    agx_cd_sig s = sig_a();
    uint64_t fence = 0;
    char why[200];
    fx x;
    agx_flist l;
    agx_flist *lp = &l;
    const int saved = g_agx_lat3.on;
    void (*saved_emit)(const char *) = g_agx_lat3.emit;

    fx_open(&x);
    agx_kmt_fake_set_completed(x.k, ~0ull);
    CHECK_EQ(agx_cfront_pso_add(agx_front_cfront(x.front), 7, &p, why, sizeof why), 0);
    g_agx_lat3.emit = lat_cap;
    g_lat_lines = 0;
    for (int on = 0; on <= 1; on++) {
        g_agx_lat3.on = on;
        agx_flist_init(&l, x.front, cap_err, NULL);
        record_csadd(&l, 1, &s);
        record_csadd(&l, 2, &s);
        CHECK_EQ(agx_flist_close(&l), 0);
        agx_lat3_enter();
        CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, &fence), 0);
        agx_lat3_exit(NULL, NULL);
        agx_flist_free(&l);
    }
    CHECK_EQ(g_lat_lines, 1);
    CHECK(strstr(g_lat_line, "LAT3 ecl 0 us: total ") != NULL);
    CHECK(strstr(g_lat_line, "(2 submission(s))") != NULL);
    g_agx_lat3.on = saved;
    g_agx_lat3.emit = saved_emit;
    fx_close(&x);
}

/* INTEGRATION.md 101: a compute table range with an explicit OffsetInDescriptorsFromTableStart: the table size is the end of the furthest range, an index before the range is no class */
TEST(compute_table_ranges_with_explicit_offsets)
{
    agx_cd_sig s;
    agx_bind_range rg[2] = { { AGX_BIND_RANGE_SRV, 1, 0, 0, 1, 2 }, { AGX_BIND_RANGE_UAV, 1, 0, 0, 0, 0 } };   /* t0 at descriptor 2, u0 appended at 3 */
    agx_bind_param p[1];

    memset(p, 0, sizeof p);
    p[0].kind = AGX_BIND_PARAM_TABLE; p[0].ranges = rg; p[0].nranges = 2;
    CHECK_EQ(agx_cd_sig_build(&s, p, 1), 0);
    CHECK_EQ(agx_cd_table_size(&s, 0), 4);
    CHECK_EQ(agx_cd_table_class(&s, 0, 0), -1);
    CHECK_EQ(agx_cd_table_class(&s, 0, 2), agx_cd_table_class(&s, 0, 2));
    CHECK(agx_cd_table_class(&s, 0, 2) != agx_cd_table_class(&s, 0, 3));
    CHECK(agx_cd_table_class(&s, 0, 2) >= 0 && agx_cd_table_class(&s, 0, 3) >= 0);
}

/* LEDGER1.md: a list agx_front_execute drops names the form it failed on (the skip ledger detail of flush.list_refused_front); a list that runs clears it */
TEST(ledger1_a_dropped_list_names_the_ring_full_form) {
    fx x;
    agx_flist l;
    agx_flist *lp = &l;
    agx_rtc_prog p = prog_csadd();
    agx_cd_sig s = sig_a();
    uint64_t fence = 0;
    char why[200], slug[32];

    fx_open(&x);
    CHECK_EQ(agx_cfront_pso_add(agx_front_cfront(x.front), 7, &p, why, sizeof why), 0);
    agx_flist_init(&l, x.front, cap_err, NULL);
    record_csadd(&l, 1, &s);
    CHECK_EQ(agx_flist_close(&l), 0);
    for (uint32_t i = 0; i < AGX_CS_RING; i++)
        CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, &fence), 0);
    CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, &fence), 1);
    agx_skip_slug(agx_front_drop_why(x.front), slug, sizeof slug);
    CHECK_STR(slug, "cs_the_cs_buffer_ring_is_ful");
    agx_kmt_fake_set_completed(x.k, agx_kmt_fake_submit_at(x.k, 0)->fence_value);
    CHECK_EQ(agx_front_execute(x.front, x.ctx, &lp, 1, &fence), 0);
    CHECK_STR(agx_front_drop_why(x.front), "unnamed");                     /* a list that runs clears the form */
    agx_flist_free(&l);
    fx_close(&x);
}

/* SECS0: the secprobe knobs (AGXUMD_SECPROBE_SLOT0 / _SLOT1) of the cs descriptor: parse, apply, and "unset = nothing changes" */
TEST(secprobe_knobs_replace_only_the_named_pointer_table_slots_and_unset_changes_nothing) {
    agx_cs_desc cd;
    uint64_t v = 0;

    memset(&cd, 0, sizeof cd);
    cd.nslots = 3;
    cd.slot[0] = 0x1000;
    cd.slot[1] = 0x2000;
    cd.slot[2] = 0x3000;
    CHECK_EQ(agx_cs_secprobe_parse("0x7204060000", &v), 0);
    CHECK_EQ(v, 0x7204060000ull);
    CHECK_EQ(agx_cs_secprobe_parse("10020000000", &v), 0);
    CHECK_EQ(v, 0x10020000000ull);
    CHECK_EQ(agx_cs_secprobe_parse("FFFFffffFFFFffff", &v), 0);
    CHECK_EQ(v, 0xffffffffffffffffull);
    CHECK_EQ(agx_cs_secprobe_parse("", &v), -1);
    CHECK_EQ(agx_cs_secprobe_parse("0x", &v), -1);
    CHECK_EQ(agx_cs_secprobe_parse("12g4", &v), -1);
    CHECK_EQ(agx_cs_secprobe_parse("00000000000000001", &v), -1); /* 17 digits */
    CHECK_EQ(agx_cs_secprobe_parse(NULL, &v), -1);
    CHECK_EQ(agx_cs_secprobe_apply(&cd, NULL, NULL), 0u); /* both unset: the descriptor is untouched */
    CHECK(cd.slot[0] == 0x1000 && cd.slot[1] == 0x2000 && cd.slot[2] == 0x3000);
    CHECK_EQ(agx_cs_secprobe_apply(&cd, "0x7204060000", NULL), 1u); /* the load knob only: t0 (slot 0) */
    CHECK(cd.slot[0] == 0x7204060000ull && cd.slot[1] == 0x2000 && cd.slot[2] == 0x3000);
    CHECK_EQ(agx_cs_secprobe_apply(&cd, "zz", "0x5000"), 2u); /* a bad text is ignored; the store knob names slot 1 (u0) */
    CHECK(cd.slot[0] == 0x7204060000ull && cd.slot[1] == 0x5000 && cd.slot[2] == 0x3000);
    cd.nslots = 1; /* a kernel with one slot has no slot 1 to redirect */
    CHECK_EQ(agx_cs_secprobe_apply(&cd, NULL, "0x9000"), 0u);
    CHECK_EQ(cd.slot[1], 0x5000ull);
}
