// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of the DXGI half of the native D3D11 UMD (D3D11-UMD-NOTES.md N1.7 / N1.8 / N3.8, T4): a fake DXGI (callback table) over the portable half agxumd_d11dxgi.c, the kmt fake and the front.
 * T1 (identity create, retire FIFO) and T2 (tracker, flush) are not linked into this group yet: the weak stubs below stand in for their entry points with the same signatures (a real definition
 * linked later overrides them).  The stubs do only what these tests need: a flush that submits one job when the list holds an op and logs the order of events. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_d11dxgi.h"
#include "agxumd_d3d11dev.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_gen1.h"
#include "agxumd_allocpriv.h"

#define WEAK __attribute__((weak))

/* ---- the event log: kmt submits and DXGI callbacks in the order they happen ---- */
static agx_d11_ctx *g_ctx;
static char g_ev[512];
static void ev_add(const char *s)
{
    size_t n = strlen(g_ev);

    snprintf(g_ev + n, sizeof g_ev - n, "%s%s", n ? "," : "", s);
}

static char g_log[4096];
static void cap_log(const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(g_log);

    va_start(ap, fmt);
    vsnprintf(g_log + n, sizeof g_log - n - 2, fmt, ap);
    va_end(ap);
    strcat(g_log, "\n");
}
static void on_err(void *u, int e) { (void)u; (void)e; }

/* ---- fixture ---- */
typedef struct fx {
    agx_kmt *k;
    agx_d3d11_dev *dev;
    agx_front *front;
    agx_d11_dev d11;
    agx_d11_ctx ctx;
} fx;

static void fx_open(fx *x)
{
    agx_d3d11_dev_config cfg;
    agx_front_config fc;

    memset(x, 0, sizeof *x);
    g_log[0] = 0;
    g_ev[0] = 0;
    x->k = agx_kmt_fake_open();
    memset(&cfg, 0, sizeof cfg);
    cfg.kmt = x->k;
    cfg.on_error = NULL;
    cfg.interface_version = AGX_D3D11_IFACE_2_7;
    x->dev = agx_d3d11_dev_create(&cfg, 1);
    CHECK(x->dev != NULL);
    memset(&fc, 0, sizeof fc);
    x->front = agx_front_create(x->k, &fc);
    CHECK(x->front != NULL);
    agx_d11_dev_init(&x->d11, x->dev, x->front, x->k, agx_d3d11_dev_ctx(x->dev), NULL);
    CHECK_EQ(agx_d11_ctx_init(&x->ctx, x->dev, &x->d11, x->front, NULL), 0);
    x->d11.ctx = &x->ctx;
    g_ctx = &x->ctx;
    agx_d11dxgi_set_log(cap_log);
}

static void fx_close(fx *x)
{
    agx_d11_dev_fini(&x->d11);
    agx_d11_ctx_fini(&x->ctx);
    agx_front_destroy(x->front);
    agx_d3d11_dev_destroy(x->dev);
    agx_kmt_close(x->k);
}

static agx_d11_res *mk_res(const fx *x, uint32_t w, uint32_t h, uint32_t fmt, uint32_t bind)
{
    agx_d11_res *r = (agx_d11_res *)calloc(1, sizeof *r);

    (void)x;
    r->magic = AGX_D11_MAGIC_RES;
    r->rt_resource = (void *)(uintptr_t)0x1000;
    r->dim = AGX_D11_DIM_TEXTURE2D;
    r->bind = bind;
    r->dxgi_format = fmt;
    r->width = w;
    r->height = h;
    r->mips = 1;
    r->array = 1;
    r->samples = 1;
    r->depth = 1;
    return r;
}

static agx_d11_primary_in pin(uint32_t w, uint32_t h, uint32_t fmt)
{
    agx_d11_primary_in p;

    memset(&p, 0, sizeof p);
    p.width = w; p.height = h; p.format = fmt; p.rotation = AGX_D11_ROTATION_IDENTITY; p.refresh_num = 120; p.refresh_den = 1;
    return p;
}

static agx_d11_res *mk_primary(fx *x, uint32_t w, uint32_t h)
{
    agx_d11_res *r = mk_res(x, w, h, 87, AGX_D11_BIND_PRESENT | 0x20u);
    agx_d11_primary_in p = pin(w, h, 87);
    uint32_t df = 99;

    CHECK_EQ(agx_d11_primary_create(&x->d11, r, &p, &df), 0);
    CHECK_EQ(df, 0);
    return r;
}

/* a plain texture of a given layout (the Blt operands) */
static agx_d11_res *mk_tex(fx *x, uint32_t w, uint32_t h, uint32_t fmt, uint32_t layout, uint32_t linrt)
{
    agx_d11_res *r = mk_res(x, w, h, fmt, 0x28u);

    CHECK_EQ(agx_d11_ident_create(&x->d11, r, NULL), 0);
    r->cur->layout = layout;
    r->cur->linrt = (uint8_t)linrt;
    r->cur->pitch = linrt ? w * 4 : r->cur->pitch;
    return r;
}

/* GPU work on r in the open list: a recorded barrier (the real flush needs a non-empty list) plus the one submission a pass would make ("S" in the event log).  The tests then check that the
 * DXGI call flushed the list BEFORE its callback (the callbacks see an empty list). */
static void fake_draw(fx *x, agx_d11_res *r)
{
    uint8_t blob[16] = { 1 };
    agx_kmt_submit_args sa = { 0x300000000ull, 256, blob, sizeof blob };

    agx_d11_set_kind(&x->ctx, AGX_D11_KIND_RENDER);
    agx_d11_touch(&x->ctx, r->cur, AGX_D11_A_GW);
    agx_flist_barrier(&x->ctx.list, r->cur->id, AGX_D11_ST_UAV, AGX_D11_ST_UAV);
    x->ctx.ops_since_flush++;
    (void)agx_d3d11_dev_submit(x->dev, &sa);
    ev_add("S");
}

/* ---- the fake DXGI ---- */
typedef struct fdxgi {
    uint64_t sdm_handle; int sdm_calls; int32_t sdm_hr;
    agx_d11_present_args last; int present_calls; int32_t present_hr;
    uint64_t present_handles[16];
} fdxgi;

static int32_t f_sdm(void *u, uint64_t h, uint32_t *pdfa)
{
    fdxgi *f = (fdxgi *)u;

    (void)pdfa;
    f->sdm_handle = h;
    f->sdm_calls++;
    ev_add(g_ctx && g_ctx->list.cl.count ? "OPEN-SDM" : "SDM");
    return f->sdm_hr;
}

static int32_t f_present(void *u, const agx_d11_present_args *a)
{
    fdxgi *f = (fdxgi *)u;

    if (f->present_calls < 16)
        f->present_handles[f->present_calls] = a->src_handle;
    f->last = *a;
    f->present_calls++;
    ev_add(g_ctx && g_ctx->list.cl.count ? "OPEN-PRES" : "PRES");
    return f->present_hr;
}

static agx_d11_dxgi_cb mk_cb(fdxgi *f)
{
    agx_d11_dxgi_cb cb;

    memset(f, 0, sizeof *f);
    cb.set_display_mode = f_sdm;
    cb.present = f_present;
    cb.user = f;
    return cb;
}

/* ================= N1.11 13-15: the primary path ================= */

TEST(primary_eligible_bgra_panel_linear_primary_flag)
{
    fx x;
    agx_d11_res *r;
    agx_alloc_priv p;

    fx_open(&x);
    r = mk_primary(&x, 3456, 2234);
    CHECK_EQ(r->is_primary, 1);
    CHECK_EQ(r->driver_flags, 0);
    CHECK_EQ(r->cur->linrt, 1);
    CHECK_EQ(r->cur->primary, 1);
    CHECK_EQ(r->cur->pitch, 13824);
    CHECK(r->cur->size >= 3456ull * 2234 * 4);
    CHECK_EQ(agx_kmt_fake_alloc_priv(r->cur->alloc.handle, &p), 0);
    CHECK_EQ(p.kind, AGX_ALLOC_KIND_TARGET);
    CHECK_EQ(p.layout, AGX_LAYOUT_LINEAR);
    CHECK_EQ(p.pitch_bytes, 13824);
    CHECK(p.flags & AGX_ALLOC_FLAG_PRIMARY);
    CHECK(p.flags & AGX_ALLOC_FLAG_CPU_VISIBLE);
    CHECK_EQ(p.format, AGX_FMT_BGRA8_UNORM);
    CHECK_EQ(r->cur->alloc.gpu_va, AGX_GEN1_RT_VA);
    CHECK(strstr(g_log, "DriverFlags 0x0 (scan-out)") != NULL);
    CHECK(strstr(g_log, "@120/1") != NULL);
    agx_d11_res_destroy(&x.d11, r);
    free(r);
    fx_close(&x);
}

static void expect_no_scanout(fx *x, agx_d11_res *r, const agx_d11_primary_in *p)
{
    uint32_t df = 0;
    agx_alloc_priv pr;

    CHECK_EQ(agx_d11_primary_create(&x->d11, r, p, &df), 0);
    CHECK_EQ(df, AGX_D11_DXGI_PRIMARY_DRIVER_FLAG_NO_SCANOUT);
    CHECK_EQ(r->is_primary, 0);
    CHECK_EQ(r->driver_flags, 1);
    CHECK_EQ(agx_kmt_fake_alloc_priv(r->cur->alloc.handle, &pr), 0);
    CHECK_EQ(pr.flags & AGX_ALLOC_FLAG_PRIMARY, 0);
    CHECK_EQ(r->cur->primary, 0);
    CHECK_EQ(r->cur->linrt, 0);
    agx_d11_res_destroy(&x->d11, r);
    free(r);
}

TEST(primary_rgba_or_fp16_or_small_is_no_scanout_and_not_primary)
{
    fx x;
    agx_d11_primary_in p;

    fx_open(&x);
    p = pin(640, 480, 28);
    expect_no_scanout(&x, mk_res(&x, 640, 480, 28, AGX_D11_BIND_PRESENT | 0x20u), &p);          /* R8G8B8A8 */
    p = pin(640, 480, 10);
    expect_no_scanout(&x, mk_res(&x, 640, 480, 10, AGX_D11_BIND_PRESENT | 0x20u), &p);          /* R16G16B16A16_FLOAT */
    p = pin(1920, 1080, 87);
    expect_no_scanout(&x, mk_res(&x, 640, 480, 87, AGX_D11_BIND_PRESENT | 0x20u), &p);          /* a scaled mode: the resource is not the mode size */
    p = pin(640, 480, 87);
    p.panel_w = 3456; p.panel_h = 2234;
    expect_no_scanout(&x, mk_res(&x, 640, 480, 87, AGX_D11_BIND_PRESENT | 0x20u), &p);          /* not the whole panel */
    p = pin(640, 480, 87);
    p.rotation = 3;
    expect_no_scanout(&x, mk_res(&x, 640, 480, 87, AGX_D11_BIND_PRESENT | 0x20u), &p);          /* rotated */
    p = pin(640, 480, 87);
    p.vidpn_source = 5;                 /* not an external source (1..4) */
    expect_no_scanout(&x, mk_res(&x, 640, 480, 87, AGX_D11_BIND_PRESENT | 0x20u), &p);
    CHECK(strstr(g_log, "NO_SCANOUT") != NULL);
    fx_close(&x);
}

TEST(primary_external_source_1920x1080_is_scanout)
{
    fx x;
    agx_d11_primary_in p;
    agx_d11_res *r;
    uint32_t df = 0xffu;

    fx_open(&x);
    p = pin(1920, 1080, 87);
    p.panel_w = 3456; p.panel_h = 2234;
    p.vidpn_source = 1;                 /* W3 DisplayExt: an external source's mode is its own, not the panel's */
    r = mk_res(&x, 1920, 1080, 87, AGX_D11_BIND_PRESENT | 0x20u);
    CHECK_EQ(agx_d11_primary_create(&x.d11, r, &p, &df), 0);
    CHECK_EQ(df, 0);
    CHECK_EQ(r->is_primary, 1);
    CHECK_EQ(agx_kmt_fake_last_req()->vidpn_source, 1);   /* the allocation request carries the source: dxgkrnl checks the primary against that source's committed mode */
    agx_d11_res_destroy(&x.d11, r);
    free(r);
    fx_close(&x);
}

TEST(primary_external_source_native_5k_is_scanout)
{
    fx x;
    agx_d11_primary_in p;
    agx_d11_res *r;
    uint32_t df = 0xffu;

    fx_open(&x);
    p = pin(5120, 2880, 87);
    p.panel_w = 3456; p.panel_h = 2234;
    p.vidpn_source = 1;                 /* the monitor's native mode: no size is hard-wired in the UMD */
    r = mk_res(&x, 5120, 2880, 87, AGX_D11_BIND_PRESENT | 0x20u);
    CHECK_EQ(agx_d11_primary_create(&x.d11, r, &p, &df), 0);
    CHECK_EQ(df, 0);
    CHECK_EQ(r->is_primary, 1);
    CHECK_EQ(agx_kmt_fake_last_req()->vidpn_source, 1);
    agx_d11_res_destroy(&x.d11, r);
    free(r);
    /* the same size on the internal source is still not the panel */
    p.vidpn_source = 0;
    r = mk_res(&x, 5120, 2880, 87, AGX_D11_BIND_PRESENT | 0x20u);
    CHECK_EQ(agx_d11_primary_create(&x.d11, r, &p, &df) != 0 || df != 0, 1);
    agx_d11_res_destroy(&x.d11, r);
    free(r);
    fx_close(&x);
}

TEST(primary_gpu_only_retry_keeps_primary)
{
    fx x;
    agx_d11_res *r;
    agx_alloc_priv p;

    fx_open(&x);
    agx_kmt_fake_vidmm_shared(x.k, 1);
    r = mk_primary(&x, 1280, 720);
    CHECK(agx_kmt_fake_vidmm_refused(x.k) >= 1);
    CHECK_EQ(r->cur->gpu_only, 1);
    CHECK_EQ(agx_kmt_fake_alloc_priv(r->cur->alloc.handle, &p), 0);
    CHECK(p.flags & AGX_ALLOC_FLAG_PRIMARY);                         /* F5: the retry keeps PRIMARY */
    CHECK(p.flags & AGX_ALLOC_FLAG_GPU_ONLY);
    CHECK_EQ(p.flags & AGX_ALLOC_FLAG_CPU_VISIBLE, 0);
    agx_d11_res_destroy(&x.d11, r);
    free(r);
    fx_close(&x);
}

/* ================= N3.8 ================= */

TEST(three_buffer_dwm_loop)
{
    fx x;
    fdxgi f;
    agx_d11_dxgi_cb cb;
    agx_d11_res *r[3], *rot[3];
    agx_d11_ident *id[3];
    uint32_t i, frame, subs0;

    fx_open(&x);
    cb = mk_cb(&f);
    for (i = 0; i < 3; i++) {
        r[i] = mk_primary(&x, 1280, 720);
        id[i] = r[i]->cur;
    }
    subs0 = agx_kmt_fake_submit_count(x.k);
    fake_draw(&x, r[0]);                                              /* a clear of the primary, recorded first */
    CHECK_EQ(agx_d11_set_display_mode(&x.ctx, r[0], 0, &cb), 0);
    CHECK_EQ(f.sdm_calls, 1);
    CHECK_EQ(f.sdm_handle, id[0]->alloc.handle);
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), subs0 + 1);              /* the flush came with it, before the callback */
    CHECK_STR(g_ev, "S,SDM");
    g_ev[0] = 0;
    for (frame = 0; frame < 5; frame++) {
        agx_d11_ident *want = r[1]->cur;
        uint32_t before = agx_kmt_fake_submit_count(x.k);
        size_t evlen;

        fake_draw(&x, r[1]);
        CHECK_EQ(agx_d11_present(&x.ctx, r[1], 0, NULL, NULL, AGX_D11_PRESENT_FLAG_FLIP, 1, &cb), 0);
        CHECK_EQ(f.present_calls, (int)frame + 1);
        CHECK_EQ(f.last.src_handle, want->alloc.handle);               /* the CURRENT identity of r1 */
        CHECK_EQ(agx_kmt_fake_submit_count(x.k), before + 1);
        evlen = strlen(g_ev);
        CHECK(evlen >= 6 && strcmp(g_ev + evlen - 6, "S,PRES") == 0);       /* the draws' submit precedes the present callback */
        rot[0] = r[1]; rot[1] = r[2]; rot[2] = r[0];
        CHECK_EQ(agx_d11_rotate(&x.ctx, rot, 3), 0);
        CHECK(r[1]->cur != want);
    }
    /* after rotation: r1 holds what r2 held; 5 rotations of a 3-cycle = 2 net */
    CHECK_STR(g_ev, "S,PRES,S,PRES,S,PRES,S,PRES,S,PRES");
    CHECK_EQ(x.ctx.ident_changed_calls, 15);
    /* three more rotations bring the ids back (5 + 1 = 6 = two full cycles) */
    rot[0] = r[1]; rot[1] = r[2]; rot[2] = r[0];
    CHECK_EQ(agx_d11_rotate(&x.ctx, rot, 3), 0);
    CHECK(r[0]->cur == id[0] && r[1]->cur == id[1] && r[2]->cur == id[2]);
    CHECK(strstr(g_log, "d3d11 Present #1:") != NULL);
    CHECK(strstr(g_log, "primary 1 driverflags 0x0") != NULL);
    CHECK(strstr(g_log, "flags 0x2 (Flip), interval 1") != NULL);
    CHECK(strstr(g_log, "d3d11 Rotate #1: n 3") != NULL);
    for (i = 0; i < 3; i++) {
        agx_d11_res_destroy(&x.d11, r[i]);
        free(r[i]);
    }
    fx_close(&x);
}

TEST(rotate_moves_ids_by_one_step_and_rejects_mismatch)
{
    fx x;
    agx_d11_res *a, *b, *c, *m, *rot[3];
    agx_d11_ident *ia, *ib, *ic;

    fx_open(&x);
    a = mk_primary(&x, 640, 480); b = mk_primary(&x, 640, 480); c = mk_primary(&x, 640, 480);
    ia = a->cur; ib = b->cur; ic = c->cur;
    rot[0] = a; rot[1] = b; rot[2] = c;
    CHECK_EQ(agx_d11_rotate(&x.ctx, rot, 3), 0);
    CHECK(a->cur == ib && b->cur == ic && c->cur == ia);              /* 0 <= 1, 1 <= 2, last <= 0 */
    CHECK_EQ(a->rotated, 1);
    CHECK_EQ(agx_d11_rotate(&x.ctx, rot, 1), (int32_t)AGX_D11_E_INVALIDARG);
    m = mk_res(&x, 320, 200, 87, AGX_D11_BIND_PRESENT);
    CHECK_EQ(agx_d11_ident_create(&x.d11, m, NULL), 0);
    rot[2] = m;
    CHECK_EQ(agx_d11_rotate(&x.ctx, rot, 3), (int32_t)AGX_D11_E_INVALIDARG);
    CHECK(a->cur == ib);                                              /* nothing moved */
    rot[2] = c;
    b->mapped = 1;
    CHECK_EQ(agx_d11_rotate(&x.ctx, rot, 3), (int32_t)AGX_D11_E_INVALIDARG);
    (void)ia; (void)ib; (void)ic;
    b->mapped = 0;
    agx_d11_res_destroy(&x.d11, a); agx_d11_res_destroy(&x.d11, b); agx_d11_res_destroy(&x.d11, c); agx_d11_res_destroy(&x.d11, m);
    free(a); free(b); free(c); free(m);
    fx_close(&x);
}

TEST(set_display_mode_rejects_no_scanout_and_subresource)
{
    fx x;
    fdxgi f;
    agx_d11_dxgi_cb cb;
    agx_d11_res *r, *n;
    agx_d11_primary_in p = pin(640, 480, 28);
    uint32_t df;

    fx_open(&x);
    cb = mk_cb(&f);
    n = mk_res(&x, 640, 480, 28, AGX_D11_BIND_PRESENT | 0x20u);
    CHECK_EQ(agx_d11_primary_create(&x.d11, n, &p, &df), 0);
    CHECK_EQ(agx_d11_set_display_mode(&x.ctx, n, 0, &cb), (int32_t)AGX_D11_DXGI_DDI_ERR_UNSUPPORTED);
    CHECK_EQ(f.sdm_calls, 0);
    r = mk_primary(&x, 640, 480);
    CHECK_EQ(agx_d11_set_display_mode(&x.ctx, r, 1, &cb), (int32_t)AGX_D11_DXGI_DDI_ERR_UNSUPPORTED);
    CHECK_EQ(f.sdm_calls, 0);
    CHECK(strstr(g_log, "not a scan-out primary") != NULL);
    agx_d11_res_destroy(&x.d11, n); free(n); agx_d11_res_destroy(&x.d11, r); free(r);
    fx_close(&x);
}

TEST(kernel_failure_maps_to_unsupported_but_device_removed_passes)
{
    fx x;
    fdxgi f;
    agx_d11_dxgi_cb cb;
    agx_d11_res *r;

    fx_open(&x);
    cb = mk_cb(&f);
    r = mk_primary(&x, 640, 480);
    f.sdm_hr = (int32_t)0xC01E0002u;                                  /* a kernel failure */
    CHECK_EQ(agx_d11_set_display_mode(&x.ctx, r, 0, &cb), (int32_t)AGX_D11_DXGI_DDI_ERR_UNSUPPORTED);
    f.sdm_hr = (int32_t)0x887A0005u;                                  /* DXGI_ERROR_DEVICE_REMOVED */
    CHECK_EQ(agx_d11_set_display_mode(&x.ctx, r, 0, &cb), (int32_t)0x887A0005u);
    f.sdm_hr = 0;
    CHECK_EQ(agx_d11_set_display_mode(&x.ctx, r, 0, &cb), 0);
    CHECK(strstr(g_log, "SetDisplayMode: ident") != NULL);
    agx_d11_res_destroy(&x.d11, r); free(r);
    fx_close(&x);
}

TEST(present_without_open_work_does_not_submit_empty)
{
    fx x;
    fdxgi f;
    agx_d11_dxgi_cb cb;
    agx_d11_res *r;
    uint32_t subs;

    fx_open(&x);
    cb = mk_cb(&f);
    r = mk_primary(&x, 640, 480);
    subs = agx_kmt_fake_submit_count(x.k);
    CHECK_EQ(agx_d11_present(&x.ctx, r, 0, NULL, NULL, AGX_D11_PRESENT_FLAG_FLIP, 1, &cb), 0);
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), subs);
    CHECK_EQ(f.present_calls, 1);
    CHECK_EQ(x.ctx.flush_empty, 1);
    CHECK_STR(g_ev, "PRES");
    agx_d11_res_destroy(&x.d11, r); free(r);
    fx_close(&x);
}

TEST(present_passes_dxgi_context_and_os_context_handle_no_override)
{
    fx x;
    fdxgi f;
    agx_d11_dxgi_cb cb;
    agx_d11_res *r, *d;
    int token;

    fx_open(&x);
    cb = mk_cb(&f);
    r = mk_primary(&x, 640, 480);
    d = mk_primary(&x, 640, 480);
    CHECK_EQ(agx_d11_present(&x.ctx, r, 0, NULL, &token, 0x2u, 1, &cb), 0);
    CHECK(f.last.dxgi_ctx == &token);                                 /* DXGI's context: carries the flags and the interval */
    CHECK(f.last.ctx_os_handle == agx_kmt_ctx_os_handle(x.d11.kctx));
    CHECK_EQ(f.last.src_handle, r->cur->alloc.handle);
    CHECK_EQ(f.last.dst_handle, 0);
    CHECK_EQ(f.last.flags, 2);
    CHECK_EQ(f.last.interval, 1);
    CHECK_EQ(agx_d11_present(&x.ctx, r, 0, d, &token, 0x1u, 0, &cb), 0);   /* a blt present: both allocations go through */
    CHECK_EQ(f.last.dst_handle, d->cur->alloc.handle);
    CHECK(strstr(g_log, "on the blt-present context, KFIX.md") != NULL);
    CHECK(f.last.ctx_os_handle == agx_kmt_present_ctx(x.k));          /* KFIX.md: a Blt present goes to the non-VA present context, not the GPU-VA render one */
    CHECK(f.last.ctx_os_handle != agx_kmt_ctx_os_handle(x.d11.kctx));
    CHECK_EQ(agx_d11_present(&x.ctx, r, 0, NULL, &token, 0x2u, 1, &cb), 0);   /* a flip present stays on the render context */
    CHECK(f.last.ctx_os_handle == agx_kmt_ctx_os_handle(x.d11.kctx));
    f.present_hr = (int32_t)0xC01E0000u;
    CHECK_EQ(agx_d11_present(&x.ctx, r, 0, NULL, &token, 0x2u, 1, &cb), (int32_t)0xC01E0000u);   /* the hr comes back unchanged */
    agx_d11_res_destroy(&x.d11, r); free(r); agx_d11_res_destroy(&x.d11, d); free(d);
    fx_close(&x);
}

/* RIBBON-SYNC (test C): a Blt present (composition token, N surfaces) is released on the non-VA present context, which is not ordered after the render context: with PRESENTALL it waits for
 * every fence the device submitted, not only src[0]'s write fence.  One older submission wrote src[0] (fence f1), the last one wrote another surface (f2 > f1). */
TEST(blt_present_waits_for_the_devices_last_fence_presentall)
{
    fx x;
    fdxgi f;
    agx_d11_dxgi_cb cb;
    agx_d11_res *r, *r2;
    agx_d11_present_in in;
    uint64_t saved = agx_gg_bits(), f1, w;

    fx_open(&x);
    cb = mk_cb(&f);
    r = mk_primary(&x, 640, 480);
    r2 = mk_primary(&x, 640, 480);
    fake_draw(&x, r);
    agx_d11_flush(&x.ctx, AGX_D11_FR_PRESENT);
    f1 = r->cur->wfence;
    CHECK(f1 != 0);
    fake_draw(&x, r2);                                                /* the present's own flush submits this one */
    memset(&in, 0, sizeof in);
    in.src = r; in.flags = AGX_D11_PRESENT_FLAG_BLT; in.interval = 0; in.n_surfaces = 2;

    agx_gg_set(saved & ~AGX_GG_PRESENTALL);                           /* bit clear: today's wait (src[0]'s fence only) */
    CHECK_EQ(agx_d11_present_ex(&x.ctx, &in, &cb), 0);
    CHECK_EQ(agx_kmt_fake_last_wait(x.k), f1);

    fake_draw(&x, r2);
    agx_gg_set(saved | AGX_GG_PRESENTALL);
    CHECK_EQ(agx_d11_present_ex(&x.ctx, &in, &cb), 0);
    w = agx_kmt_fake_last_wait(x.k);
    CHECK(w >= r2->cur->wfence);                                      /* the device's last fence */
    CHECK(w > f1);
    agx_gg_set(saved);
    agx_d11_res_destroy(&x.d11, r); free(r); agx_d11_res_destroy(&x.d11, r2); free(r2);
    fx_close(&x);
}

/* RIBBON-SYNC SYNCTOKEN: the Acquire / Release of a WDDM 2.1.2 sync token flush the open list first (so the GPU wait / signal lands after the work recorded so far), then call the kernel callback
 * with this device's render-context handle and the token */
TEST(sync_token_flushes_then_calls_the_callback_on_the_render_context)
{
    fx x;
    agx_d11_res *r;
    int tok;
    uint32_t subs, calls;

    fx_open(&x);
    r = mk_primary(&x, 640, 480);
    fake_draw(&x, r);                                                 /* one pass in the open list */
    subs = agx_kmt_fake_submit_count(x.k);
    calls = agx_kmt_fake_sync_calls(x.k);
    CHECK_EQ(agx_d11_sync_token(&x.ctx, &tok, 0), 0);                 /* Acquire */
    CHECK_EQ(agx_kmt_fake_sync_calls(x.k), calls + 1);
    CHECK(agx_kmt_fake_sync_token(x.k) == &tok);
    CHECK(agx_kmt_fake_sync_ctx(x.k) == agx_kmt_ctx_os_handle(x.d11.kctx));
    CHECK_EQ(agx_kmt_fake_sync_release(x.k), 0);
    CHECK(agx_kmt_fake_sync_after_subs(x.k) >= subs);                 /* the list was flushed before the callback */
    CHECK_EQ(x.ctx.list.cl.count, 0);
    fake_draw(&x, r);
    CHECK_EQ(agx_d11_sync_token(&x.ctx, &tok, 1), 0);                 /* Release: the preceding work is submitted first */
    CHECK_EQ(agx_kmt_fake_sync_release(x.k), 1);
    CHECK(agx_kmt_fake_sync_after_subs(x.k) > subs);
    CHECK_EQ(agx_d11_sync_token(&x.ctx, NULL, 0), (int32_t)AGX_D11_E_INVALIDARG);   /* no token: refused, no call */
    CHECK_EQ(agx_kmt_fake_sync_calls(x.k), calls + 2);
    agx_d11_res_destroy(&x.d11, r); free(r);
    fx_close(&x);
}

/* ---- Blt ---- */
#define BLIT_PSO 0xf0000010u

static agx_ir_pass first_pass(fx *x)
{
    agx_ir_pass p;

    CHECK_EQ(agx_flist_close(&x->ctx.list), 0);
    CHECK_EQ(agx_cl_pass_count(&x->ctx.list.cl), 1u);
    CHECK_EQ(agx_cl_get_pass(&x->ctx.list.cl, 0, &p), 0);
    return p;
}

TEST(blt_stretch_records_one_linear_blit_pass)
{
    fx x;
    agx_d11_res *s, *d;
    agx_d11_blt_args a;
    agx_ir_pass p;
    uint32_t i, smp = 0;

    fx_open(&x);
    agx_front_blit_pso_test_set(x.front, 87, BLIT_PSO);
    s = mk_tex(&x, 64, 64, 87, AGX_LAYOUT_COMPRESSED, 0);
    d = mk_tex(&x, 128, 96, 87, AGX_LAYOUT_COMPRESSED, 0);
    memset(&a, 0, sizeof a);
    a.dst = d; a.src = s; a.dl = 0; a.dt = 0; a.dr = 128; a.db = 96;       /* x2 horizontally, x1.5 vertically */
    a.flags = AGX_D11_BLT_STRETCH;
    CHECK_EQ(agx_d11_blt(&x.ctx, &a), 0);
    CHECK_EQ(x.ctx.ops_since_flush, 1);
    CHECK_EQ(x.ctx.kind, AGX_D11_KIND_RENDER);
    CHECK_EQ(s->cur->use_bits & AGX_D11_U_GR, AGX_D11_U_GR);
    CHECK_EQ(d->cur->use_bits & AGX_D11_U_GW, AGX_D11_U_GW);
    p = first_pass(&x);
    CHECK(p.has_pipeline && p.pipeline.pso_id == BLIT_PSO);
    CHECK(p.has_viewport && p.viewport.x == 0.0f && p.viewport.y == 0.0f && p.viewport.w == 128.0f && p.viewport.h == 96.0f);
    CHECK(p.has_scissor && p.scissor.left == 0 && p.scissor.right == 128 && p.scissor.bottom == 96);
    for (i = p.first_op; i < p.first_op + p.op_count; i++)
        if (x.ctx.list.cl.ops[i].kind == AGX_OP_SET_SAMPLER) {
            smp++;
            CHECK_EQ(x.ctx.list.cl.ops[i].u.sampler.smp.filter, 0x15);   /* MIN_MAG_MIP_LINEAR */
        }
    CHECK_EQ(smp, 1u);
    CHECK_EQ(agx_front_blit_copies(x.front), 1u);
    CHECK(strstr(g_log, "d3d11 Blt:") != NULL);
    agx_d11_res_destroy(&x.d11, s); agx_d11_res_destroy(&x.d11, d); free(s); free(d);
    fx_close(&x);
}

TEST(blt_same_size_uses_copy_pass)
{
    fx x;
    agx_d11_res *s, *d;
    agx_d11_blt_args a;
    agx_ir_pass p;

    fx_open(&x);
    agx_front_blit_pso_test_set(x.front, 87, BLIT_PSO);
    s = mk_tex(&x, 64, 64, 87, AGX_LAYOUT_COMPRESSED, 0);
    d = mk_tex(&x, 128, 128, 87, AGX_LAYOUT_COMPRESSED, 0);
    memset(&a, 0, sizeof a);
    a.dst = d; a.src = s; a.dl = 10; a.dt = 20; a.dr = 74; a.db = 84;
    CHECK_EQ(agx_d11_blt(&x.ctx, &a), 0);
    p = first_pass(&x);
    CHECK(p.has_viewport && p.viewport.x == 10.0f && p.viewport.y == 20.0f && p.viewport.w == 64.0f);     /* copy_resource's pass, not a stretch */
    CHECK(strstr(g_log, "route copy pass") != NULL);
    CHECK_EQ(agx_front_blit_copies(x.front), 1u);
    agx_d11_res_destroy(&x.d11, s); agx_d11_res_destroy(&x.d11, d); free(s); free(d);
    fx_close(&x);
}

TEST(blt_to_plain_texture_cpu_copy_or_notimpl)
{
    fx x;
    agx_d11_res *s, *d;
    agx_d11_blt_args a;

    fx_open(&x);
    s = mk_tex(&x, 64, 64, 87, AGX_LAYOUT_LINEAR, 0);
    d = mk_tex(&x, 64, 64, 87, AGX_LAYOUT_LINEAR, 0);
    memset(&a, 0, sizeof a);
    a.dst = d; a.src = s; a.dr = 64; a.db = 64;
    CHECK_EQ(agx_d11_blt(&x.ctx, &a), 0);                              /* same size and format: a CPU copy (PRE) */
    CHECK(s->cur->use_bits & AGX_D11_U_PRE);
    CHECK(strstr(g_log, "cpu copy (pre)") != NULL);
    a.dr = 128; a.db = 128;
    CHECK_EQ(agx_d11_blt(&x.ctx, &a), (int32_t)AGX_D11_E_INVALIDARG);  /* outside the destination */
    a.dr = 32; a.db = 32;
    CHECK_EQ(agx_d11_blt(&x.ctx, &a), (int32_t)AGX_D11_E_NOTIMPL);     /* a stretch into a plain texture */
    agx_d11_res_destroy(&x.d11, s); agx_d11_res_destroy(&x.d11, d); free(s); free(d);
    fx_close(&x);
}

TEST(blt_rotate_refused)
{
    fx x;
    agx_d11_res *s, *d;
    agx_d11_blt_args a;

    fx_open(&x);
    s = mk_tex(&x, 64, 64, 87, AGX_LAYOUT_COMPRESSED, 0);
    d = mk_tex(&x, 64, 64, 87, AGX_LAYOUT_COMPRESSED, 0);
    memset(&a, 0, sizeof a);
    a.dst = d; a.src = s; a.dr = 64; a.db = 64; a.rotate = 2;
    CHECK_EQ(agx_d11_blt(&x.ctx, &a), (int32_t)AGX_D11_E_NOTIMPL);
    CHECK_EQ(x.ctx.ops_since_flush, 0);
    agx_d11_res_destroy(&x.d11, s); agx_d11_res_destroy(&x.d11, d); free(s); free(d);
    fx_close(&x);
}

TEST(resolve_shared_flushes_only_when_in_open_list)
{
    fx x;
    agx_d11_res *r;
    uint32_t subs;

    fx_open(&x);
    r = mk_primary(&x, 640, 480);
    subs = agx_kmt_fake_submit_count(x.k);
    CHECK_EQ(agx_d11_resolve_shared(&x.ctx, r), 0);                    /* not in the open list: no flush at all */
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), subs);
    CHECK_EQ(x.ctx.flush_count[AGX_D11_FR_RESOLVE], 0);
    fake_draw(&x, r);
    CHECK_EQ(agx_d11_resolve_shared(&x.ctx, r), 0);                    /* the open list wrote it: flush */
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), subs + 1);
    CHECK_EQ(x.ctx.flush_count[AGX_D11_FR_RESOLVE], 1);
    CHECK_EQ(agx_d11_resolve_shared(&x.ctx, r), 0);                    /* the list was reset: not in it any more */
    CHECK_EQ(x.ctx.flush_count[AGX_D11_FR_RESOLVE], 1);
    agx_d11_res_destroy(&x.d11, r); free(r);
    fx_close(&x);
}

TEST(gamma_caps_zero_points)
{
    agx_d11_gamma_caps g;

    memset(&g, 0xff, sizeof g);
    agx_d11_gamma_caps_get(&g);
    CHECK_EQ(g.scale_offset, 0);
    CHECK(g.max_converted == 1.0f && g.min_converted == 0.0f);
    CHECK_EQ(g.npoints, 0);
}

/* D3D11-SUBMIT-PRESENT.md: QueryScanoutCaps answers NONE (no PrepareScanoutTransformation) for DWM's primary and for anything else, and never reports a device error */
TEST(scanout_caps_none_for_the_primary_and_others)
{
    fx x;
    agx_d11_res *r, *t;

    fx_open(&x);
    r = mk_primary(&x, 3456, 2234);
    t = mk_res(&x, 64, 64, 87, 0);
    CHECK_EQ(agx_d11_scanout_flags(r, 0, 0, 0), 0);
    CHECK_EQ(agx_d11_scanout_flags(t, 0, 0, 1), 0);
    CHECK_EQ(agx_d11_scanout_flags(NULL, 0, 0, 0), 0);
    CHECK(strstr(g_log, "QueryScanoutCaps #1:") != NULL);
    CHECK(strstr(g_log, "primary 1 driverflags 0x0 -> flags 0x0") != NULL);
    CHECK_EQ(agx_d3d11_dev_error_count(x.dev), 0);
    agx_d11_res_destroy(&x.d11, r);
    free(r);
    free(t);
    fx_close(&x);
}

TEST(present_duration_unsupported)
{
    uint32_t a = 7, b = 9;

    agx_d11_present_duration(&a, &b);
    CHECK_EQ(a, 0);
    CHECK_EQ(b, 0);
}

TEST(reclaim_reports_ok)
{
    int disc[3] = { 1, 1, 1 };
    uint32_t res[3] = { 5, 5, 5 };

    agx_d11_reclaim_ok(3, disc);
    agx_d11_reclaim1_ok(3, res);
    CHECK(!disc[0] && !disc[1] && !disc[2]);
    CHECK(res[0] == 0 && res[1] == 0 && res[2] == 0);                  /* D3DDDI_RECLAIM_RESULT_OK */
    CHECK_EQ(agx_d11_residency(), 1);                                  /* FULLY_RESIDENT */
}

TEST(primary_destroy_after_presents_frees_after_fence)
{
    fx x;
    fdxgi f;
    agx_d11_dxgi_cb cb;
    agx_d11_res *r;
    uint32_t live;

    fx_open(&x);
    cb = mk_cb(&f);
    r = mk_primary(&x, 640, 480);
    fake_draw(&x, r);
    CHECK_EQ(agx_d11_present(&x.ctx, r, 0, NULL, NULL, AGX_D11_PRESENT_FLAG_FLIP, 1, &cb), 0);
    live = agx_kmt_fake_live_allocs(x.k);
    agx_kmt_fake_set_completed(x.k, 0);
    agx_d11_dev_retire(&x.d11, r->cur);
    agx_d11_dev_retire_drain(&x.d11);
    CHECK_EQ(agx_kmt_fake_live_allocs(x.k), live);                     /* the fence has not passed: still allocated */
    agx_kmt_fake_set_completed(x.k, agx_d3d11_dev_fence_mark(x.dev) + 1);
    agx_d11_dev_retire_drain(&x.d11);
    CHECK_EQ(agx_kmt_fake_live_allocs(x.k), live - 1);
    free(r);                                                           /* r->cur was retired by hand above */
    fx_close(&x);
}

/* ================= the core entry: agx_flist_blit with identical sizes = blit_copy ================= */

TEST(flist_blit_identity_scale_matches_blit_copy)
{
    fx x;
    agx_flist lb;
    agx_copy_resource c;
    agx_srv s;
    agx_target t;
    agx_rect sr = { 16, 8, 48, 40 }, dr = { 10, 20, 42, 52 };
    agx_ir_pass pa, pb;
    uint32_t i, na = 0, nb = 0;

    fx_open(&x);
    agx_front_blit_pso_test_set(x.front, 87, BLIT_PSO);
    memset(&t, 0, sizeof t);
    t.gpu_va = 0x400000000ull; t.size_bytes = 0x20000; t.width = 128; t.height = 128; t.pitch_bytes = 512; t.format = AGX_FMT_BGRA8_UNORM; t.resource_id = 9;
    t.layout = AGX_LAYOUT_COMPRESSED; t.dxgi_format = 87;
    memset(&s, 0, sizeof s);
    s.resource_id = 11; s.gpu_va = 0x300000000ull; s.size_bytes = 0x10000; s.width = 64; s.height = 64; s.pitch_bytes = 256;
    s.dxgi_format = s.view_format = 87; s.layout = AGX_LAYOUT_LINEAR; s.mip_levels = 1; s.swizzle = 0x1688u; s.res_mips = 1;
    memset(&c, 0, sizeof c);
    c.dst_resource_id = 9; c.src_resource_id = 11; c.dst_va = t.gpu_va; c.src_va = s.gpu_va; c.width = 64; c.height = 64; c.format = 87;
    c.dst_width = 128; c.dst_height = 128; c.dst_format = 87; c.src_pitch = 256; c.dst_pitch = 512; c.src_layout = AGX_LAYOUT_LINEAR; c.dst_layout = AGX_LAYOUT_COMPRESSED;
    c.dst_x = 10; c.dst_y = 20; c.has_box = 1; c.box[0] = 16; c.box[1] = 8; c.box[3] = 48; c.box[4] = 40; c.box[5] = 1;
    c.src_bytes = 0x10000; c.dst_bytes = 0x20000; c.src_mips = 1; c.dst_rt_ok = 1; c.dst_rt = t;
    agx_flist_copy_resource(&x.ctx.list, &c);                           /* blit_copy */
    agx_flist_init(&lb, x.front, on_err, NULL);
    CHECK_EQ(agx_flist_blit(&lb, &s, &sr, &t, &dr, 0), 0);             /* the identity-scale blit */
    CHECK_EQ(agx_flist_close(&x.ctx.list), 0);
    CHECK_EQ(agx_flist_close(&lb), 0);
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 1u);
    CHECK_EQ(agx_cl_pass_count(&lb.cl), 1u);
    CHECK_EQ(agx_cl_get_pass(&x.ctx.list.cl, 0, &pa), 0);
    CHECK_EQ(agx_cl_get_pass(&lb.cl, 0, &pb), 0);
    CHECK(pa.has_pipeline && pb.has_pipeline && pa.pipeline.pso_id == pb.pipeline.pso_id && pa.pipeline.pso_id == BLIT_PSO);
    CHECK(pa.has_viewport && pb.has_viewport);
    CHECK(pa.viewport.x == pb.viewport.x && pa.viewport.y == pb.viewport.y && pa.viewport.w == pb.viewport.w && pa.viewport.h == pb.viewport.h);
    CHECK(pa.viewport.zmin == pb.viewport.zmin && pa.viewport.zmax == pb.viewport.zmax);
    CHECK(pa.has_scissor && pb.has_scissor);
    CHECK_MEM(&pa.scissor, &pb.scissor, sizeof pa.scissor);
    CHECK_EQ(pa.op_count, pb.op_count);
    CHECK_EQ(pa.ex.rt[0].resource_id, pb.ex.rt[0].resource_id);
    for (i = 0; i < pa.op_count; i++) {
        const agx_op *oa = &x.ctx.list.cl.ops[pa.first_op + i], *ob = &lb.cl.ops[pb.first_op + i];

        CHECK_EQ(oa->kind, ob->kind);
        if (oa->kind == AGX_OP_SET_SRV) {
            na++;
            CHECK_EQ(oa->u.srv.reg, ob->u.srv.reg);
            CHECK_MEM(&oa->u.srv.srv, &ob->u.srv.srv, sizeof oa->u.srv.srv);
        }
        if (oa->kind == AGX_OP_SET_SAMPLER) {
            nb++;
            CHECK_MEM(&oa->u.sampler.smp, &ob->u.sampler.smp, sizeof oa->u.sampler.smp);
        }
    }
    CHECK_EQ(na, 1u);
    CHECK_EQ(nb, 1u);
    /* refusals leave the list alone */
    {
        agx_flist lc;
        agx_rect bad = { 0, 0, 0, 10 };

        agx_flist_init(&lc, x.front, on_err, NULL);
        CHECK_EQ(agx_flist_blit(&lc, &s, &bad, &t, &dr, 0), -1);
        CHECK_EQ(agx_flist_blit(&lc, &s, &sr, &t, &(agx_rect){ 0, 0, 200, 10 }, 0), -1);
        CHECK_EQ(agx_cl_pass_count(&lc.cl), 0u);
        agx_flist_free(&lc);
    }
    agx_flist_free(&lb);
    fx_close(&x);
}

/* integration review T4-1: with the panel size filled, a primary of another size is NO_SCANOUT even when it equals the mode */
TEST(wrong_size_primary_with_panel_size_is_no_scanout)
{
    fx x;
    agx_d11_res *r;
    agx_d11_primary_in p = pin(1280, 720, 87);
    uint32_t df = 99;
    const char *why = "";

    fx_open(&x);
    r = mk_res(&x, 1280, 720, 87, AGX_D11_BIND_PRESENT | 0x20u);
    p.panel_w = AGX_D11_PANEL_W;
    p.panel_h = AGX_D11_PANEL_H;
    CHECK_EQ(agx_d11_primary_eligible(r, &p, &why), 0);
    CHECK(strstr(why, "whole panel") != NULL);
    CHECK_EQ(agx_d11_primary_create(&x.d11, r, &p, &df), 0);
    CHECK_EQ(df, AGX_D11_DXGI_PRIMARY_DRIVER_FLAG_NO_SCANOUT);
    CHECK_EQ(r->is_primary, 0);
    agx_d11_res_destroy(&x.d11, r);
    free(r);
    r = mk_res(&x, AGX_D11_PANEL_W, AGX_D11_PANEL_H, 87, AGX_D11_BIND_PRESENT | 0x20u);
    p = pin(AGX_D11_PANEL_W, AGX_D11_PANEL_H, 87);
    p.panel_w = AGX_D11_PANEL_W;
    p.panel_h = AGX_D11_PANEL_H;
    CHECK_EQ(agx_d11_primary_create(&x.d11, r, &p, &df), 0);
    CHECK_EQ(df, 0);                                                    /* the panel-sized one is still a scan-out primary */
    CHECK_EQ(r->is_primary, 1);
    agx_d11_res_destroy(&x.d11, r);
    free(r);
    fx_close(&x);
}

/* integration review T4-2: an identity-create failure of a primary leaves nothing behind and reports a device-level out-of-memory through res_create's HRESULT */
TEST(primary_identity_create_failure_cleans_up_and_reports_oom)
{
    fx x;
    agx_d11_create c;
    agx_d11_primary_in p = pin(640, 480, 87);
    uint32_t df = 0;
    agx_d11_res r;
    uint32_t live;

    fx_open(&x);
    live = agx_kmt_fake_live_allocs(x.k);
    memset(&c, 0, sizeof c);
    c.dim = AGX_D11_DIM_TEX2D; c.usage = 0; c.bind = AGX_D11_BIND_PRESENT | 0x20u; c.dxgi_format = 87; c.width = 640; c.height = 480; c.depth = c.mips = c.array = c.samples = 1;
    c.rt_resource = (void *)(uintptr_t)0x1000;
    c.primary = &p;
    c.driver_flags_out = &df;
    for (int i = 0; i < 8; i++)                                        /* the heap ladder retries (GPU-only): fail every attempt */
        agx_kmt_fake_fail_next_alloc(x.k);
    CHECK_EQ(agx_d11_res_create(&x.d11, &r, &c), AGX_D11_E_OUTOFMEMORY);
    agx_kmt_fake_clear_fail_alloc(x.k);                                /* the ladder did not use every queued failure */
    CHECK_EQ(r.magic, 0);                                              /* a following DestroyResource is a no-op */
    CHECK_EQ(agx_kmt_fake_live_allocs(x.k), live);
    CHECK_EQ(agx_d11_res_create(&x.d11, &r, &c), 0);                   /* and the device is fine afterwards */
    CHECK_EQ(df, 0);
    agx_d11_res_destroy(&x.d11, &r);
    fx_close(&x);
}

/* ================= VIDGPU: the video processor blit as one render pass ================= */
#define VID_PSO 0xf0000020u

static void vid_cfg(agx_video_blit *b, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh)
{
    memset(b, 0, sizeof *b);
    b->src.format = AGX_VID_DXGI_NV12; b->src.width = sw; b->src.height = sh;
    b->dst.format = 87; b->dst.width = dw; b->dst.height = dh;
    b->src_rect.right = (int32_t)sw; b->src_rect.bottom = (int32_t)sh;
    b->dst_rect.right = (int32_t)dw; b->dst_rect.bottom = (int32_t)dh;
    b->src_cs = AGX_VID_CS_YCBCR_STUDIO_G22_P709;
    b->dst_cs = AGX_VID_CS_RGB_FULL_G22_P709;
    b->alpha_opaque = 1;
}

/* NV12LIN: planes of a render-target NV12 texture that are plain linear (sampled in place) are read by the video pass like the compressed ones: two SRVs of the planes' own allocations, one pass */
TEST(nv12lin_linear_planes_feed_the_video_pass_like_compressed_ones)
{
    fx x;
    agx_d11_create c;
    agx_d11_res src, *d;
    agx_video_blit b;
    agx_ir_pass p;
    const uint64_t was = agx_gg_bits();
    uint32_t i, nsrv = 0;
    static uint8_t frame[64 * 48];

    agx_gg_set(AGX_GG_DEFAULT | AGX_GG_VIDGPU | AGX_GG_NV12LIN);
    fx_open(&x);
    agx_front_video_pso_test_set(x.front, 87, VID_PSO);
    memset(&c, 0, sizeof c);
    c.dim = AGX_D11_DIM_TEX2D; c.usage = AGX_D11_USAGE_DEFAULT; c.bind = AGX_D11_BIND_SRV | AGX_D11_BIND_RT; c.width = 64; c.height = 32; c.depth = c.mips = c.array = c.samples = 1;
    c.dxgi_format = 103; c.rt_resource = (void *)(uintptr_t)0x2000;
    CHECK_EQ(agx_d11_res_create(&x.d11, &src, &c), 0);
    CHECK_EQ(src.planar, 1u);
    CHECK_EQ(src.plane[0]->cur->layout, (uint32_t)AGX_LAYOUT_LINEAR);
    memset(frame, 0x80, sizeof frame);
    CHECK_EQ(agx_d11_nv12_update(&x.d11, &src, NULL, frame, 64u), 0);
    d = mk_tex(&x, 128, 96, 87, AGX_LAYOUT_COMPRESSED, 0);
    vid_cfg(&b, 64, 32, 128, 96);
    CHECK_EQ(agx_d11_video_blt(&x.ctx, &src, d, &b), 0);
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 1u);
    CHECK_EQ(agx_cl_get_pass(&x.ctx.list.cl, 0, &p), 0);
    for (i = p.first_op; i < p.first_op + p.op_count; i++) {
        const agx_op *o = &x.ctx.list.cl.ops[i];

        if (o->kind == AGX_OP_SET_SRV) {
            nsrv++;
            CHECK(o->u.srv.reg == 0 ? (o->u.srv.srv.width == 64 && o->u.srv.srv.view_format == 61u) : (o->u.srv.reg == 1 && o->u.srv.srv.width == 32 && o->u.srv.srv.view_format == 49u));
            CHECK(o->u.srv.reg == 0 ? o->u.srv.srv.gpu_va == src.plane[0]->cur->va : o->u.srv.srv.gpu_va == src.plane[1]->cur->va);
        }
    }
    CHECK_EQ(nsrv, 2u);
    CHECK(strstr(g_log, "GPU pass") != NULL);
    agx_d11_res_destroy(&x.d11, d); free(d);
    agx_d11_res_destroy(&x.d11, &src);
    fx_close(&x);
    agx_gg_set(was);
}

TEST(vidgpu_nv12_to_rgb_is_one_pass_with_two_planes_and_two_pixel_constant_buffers_behind_the_bit)
{
    fx x;
    agx_d11_create c;
    agx_d11_res src, *d;
    agx_video_blit b;
    agx_ir_pass p;
    const uint64_t was = agx_gg_bits();
    uint32_t i, nsrv = 0, ncbv = 0;

    agx_gg_set(AGX_GG_DEFAULT & ~AGX_GG_VIDGPU);   /* DEF219: VIDGPU is in the default; the bit-clear case drops it */
    fx_open(&x);
    agx_front_video_pso_test_set(x.front, 87, VID_PSO);
    memset(&c, 0, sizeof c);
    c.dim = AGX_D11_DIM_TEX2D; c.usage = AGX_D11_USAGE_DEFAULT; c.bind = AGX_D11_BIND_SRV; c.width = 64; c.height = 32; c.depth = c.mips = c.array = c.samples = 1;
    c.dxgi_format = 103; c.rt_resource = (void *)(uintptr_t)0x2000;
    CHECK_EQ(agx_d11_res_create(&x.d11, &src, &c), 0);
    CHECK_EQ(src.planar, 1u);
    d = mk_tex(&x, 128, 96, 87, AGX_LAYOUT_COMPRESSED, 0);
    vid_cfg(&b, 64, 32, 128, 96);
    CHECK_EQ(agx_d11_video_blt(&x.ctx, &src, d, &b), -1);                    /* the bit is clear: nothing recorded */
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 0u);
    agx_gg_set(AGX_GG_DEFAULT | AGX_GG_VIDGPU);
    CHECK_EQ(agx_d11_video_blt(&x.ctx, &src, d, &b), 0);
    CHECK_EQ(x.ctx.ops_since_flush, 1);
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 1u);
    CHECK_EQ(agx_cl_get_pass(&x.ctx.list.cl, 0, &p), 0);
    CHECK(p.has_pipeline && p.pipeline.pso_id == VID_PSO);
    CHECK(p.has_viewport && p.viewport.x == 0.0f && p.viewport.y == 0.0f && p.viewport.w == 128.0f && p.viewport.h == 96.0f);
    CHECK(p.has_scissor && p.scissor.left == 0 && p.scissor.right == 128 && p.scissor.bottom == 96);
    for (i = p.first_op; i < p.first_op + p.op_count; i++) {
        const agx_op *o = &x.ctx.list.cl.ops[i];

        if (o->kind == AGX_OP_SET_SRV) {
            nsrv++;
            CHECK(o->u.srv.reg == 0 ? (o->u.srv.srv.width == 64 && o->u.srv.srv.view_format == 61u) : (o->u.srv.reg == 1 && o->u.srv.srv.width == 32 && o->u.srv.srv.view_format == 49u));
            CHECK(o->u.srv.reg == 0 ? o->u.srv.srv.gpu_va == src.plane[0]->cur->va : o->u.srv.srv.gpu_va == src.plane[1]->cur->va);
        }
        if (o->kind == AGX_OP_SET_CBV && (o->u.cbv.slot == AGX_CBV_PS(0) || o->u.cbv.slot == AGX_CBV_PS(1))) {      /* the pixel-stage constant buffers b0 / b1 in a stage block, 256 bytes apart */
            ncbv++;
            CHECK_EQ(o->u.cbv.nwords, 0u);
            CHECK(o->u.cbv.gpu_va != 0 && (o->u.cbv.gpu_va & 255u) == 0);
            CHECK_EQ(o->u.cbv.size_bytes, o->u.cbv.slot == AGX_CBV_PS(0) ? 48u : 64u);
        }
    }
    CHECK_EQ(nsrv, 2u);
    CHECK_EQ(ncbv, 2u);
    CHECK(src.plane[0]->cur->use_bits & AGX_D11_U_GR);
    CHECK(src.plane[1]->cur->use_bits & AGX_D11_U_GR);
    CHECK(d->cur->use_bits & AGX_D11_U_GW);
    CHECK(strstr(g_log, "GPU pass") != NULL);
    /* shapes the pass refuses: an RGB source (not planar), a plain output, an odd rectangle outside the output */
    vid_cfg(&b, 64, 32, 128, 96);
    b.dst_rect.right = 200;
    CHECK_EQ(agx_d11_video_blt(&x.ctx, &src, d, &b), -1);
    agx_d11_res_destroy(&x.d11, d); free(d);
    d = mk_tex(&x, 128, 96, 87, AGX_LAYOUT_LINEAR, 0);
    vid_cfg(&b, 64, 32, 128, 96);
    CHECK_EQ(agx_d11_video_blt(&x.ctx, &src, d, &b), -1);                    /* a plain CPU texture: no render target, the CPU path stays */
    agx_d11_res_destroy(&x.d11, d); free(d);
    agx_d11_res_destroy(&x.d11, &src);
    fx_close(&x);
    agx_gg_set(was);
}
