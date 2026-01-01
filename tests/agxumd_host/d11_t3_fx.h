// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Shared fixture of the T3 host groups (d3d11state, d3d11dwm): a front over the kmt fake, a context with the T3 state attached, fake shaders and resources. */
#ifndef D11_T3_FX_H
#define D11_T3_FX_H
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_d11state.h"
#include "agxumd_d3d11dev.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_gen1.h"


#define DXGI_RGBA8 28u
#define DXGI_BGRA8 87u
#define DXGI_R32G32B32A32F 2u
#define DXGI_R32G32F 16u

static char g_log[32768];
static void cap_log(const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(g_log);

    va_start(ap, fmt);
    vsnprintf(g_log + n, sizeof g_log - n - 2, fmt, ap);
    va_end(ap);
    strcat(g_log, "\n");
}
__attribute__((unused)) static unsigned count_lines(const char *needle)
{
    unsigned n = 0;
    const char *p = g_log;

    while ((p = strstr(p, needle)) != NULL) {
        n++;
        p += strlen(needle);
    }
    return n;
}

static void *g_pool[8192];
static unsigned g_npool;
static void *pool_add(void *p) { CHECK(g_npool < 8192); g_pool[g_npool++] = p; return p; }

/* the device error channel (pfnSetErrorCb): counted, the last value kept */
static unsigned g_fx_nerr;
static int32_t g_fx_lasterr;
__attribute__((unused)) static void fx_on_error(void *user, int32_t hr)
{
    (void)user;
    g_fx_nerr++;
    g_fx_lasterr = hr;
}

typedef struct fx {
    agx_kmt *k;
    agx_d3d11_dev *dev;
    agx_front *f;
    agx_d11_dev d11;
    agx_d11_ctx *c;
    agx_d11_sdev *s;
    agx_d11_sobj vs, ps, il;
    uint32_t next_va;
} fx;

static void fake_shader(agx_front_shader *s, uint64_t key, int with_code)
{
    memset(s, 0, sizeof *s);
    if (with_code) {
        s->code = (uint8_t *)calloc(8, 1);
        s->size = 8;
    }
    s->key = key;
}

static void fx_open(fx *x)
{
    agx_front_config cfg;
    agx_d3d11_dev_config dc;
    agx_front_shader fs;

    memset(x, 0, sizeof *x);
    g_log[0] = 0;
    x->k = agx_kmt_fake_open();
    memset(&dc, 0, sizeof dc);
    dc.kmt = x->k;
    dc.on_error = fx_on_error;
    dc.log = cap_log;
    g_fx_nerr = 0;
    g_fx_lasterr = 0;
    dc.interface_version = AGX_D3D11_IFACE_2_7;
    x->dev = agx_d3d11_dev_create(&dc, 1);
    CHECK(x->dev != NULL);
    memset(&cfg, 0, sizeof cfg);
    x->f = agx_front_create(x->k, &cfg);
    CHECK(x->f != NULL);
    agx_d11_dev_init(&x->d11, x->dev, x->f, x->k, agx_d3d11_dev_ctx(x->dev), NULL);
    x->c = (agx_d11_ctx *)calloc(1, sizeof *x->c);
    g_npool = 0;
    CHECK_EQ(agx_d11_ctx_init(x->c, x->dev, &x->d11, x->f, NULL), 0);
    x->d11.ctx = x->c;
    x->s = agx_d11_sdev_create(x->f, &x->d11, cap_log);
    CHECK(x->s != NULL);
    x->c->sdev = x->s;
    x->next_va = 0x100000;
    fake_shader(&fs, 0x1111, 1);
    CHECK_EQ(agx_d11_shader_adopt(x->s, AGX_D11_OK_VS, &fs, &x->vs), 0);
    fake_shader(&fs, 0x2222, 1);
    CHECK_EQ(agx_d11_shader_adopt(x->s, AGX_D11_OK_PS, &fs, &x->ps), 0);
}

static void fx_close(fx *x)
{
    unsigned i;

    agx_d11_prerast_fini(x->c);                     /* GG6G2: the passthrough objects it made use the sdev (DestroyDevice runs dev_fini before sdev_destroy) */
    agx_d11_run_after_flush(x->c);
    agx_d11_sdev_destroy(x->s);
    agx_d11_dev_fini(&x->d11);                      /* GG5A: the counter pool of the sdev is a suballocation: DestroyDevice's drain frees it */
    agx_front_shader_free(&x->vs.u.sh.fs);
    agx_front_shader_free(&x->ps.u.sh.fs);
    for (i = 0; i < g_npool; i++)
        free(g_pool[i]);
    g_npool = 0;
    agx_d11_ctx_fini(x->c);
    free(x->c);
    agx_front_destroy(x->f);
    agx_d3d11_dev_destroy(x->dev);
    agx_kmt_close(x->k);
}

/* a texture / buffer resource with one OWN identity */
static agx_d11_res *mkres(fx *x, uint32_t w, uint32_t h, uint32_t dxgi, uint64_t size)
{
    agx_d11_res *r = (agx_d11_res *)pool_add(calloc(1, sizeof *r));
    agx_d11_ident *id = (agx_d11_ident *)pool_add(calloc(1, sizeof *id));

    r->magic = AGX_D11_MAGIC_RES;
    r->cur = id;
    r->width = w; r->height = h; r->dxgi_format = dxgi; r->mips = 1; r->array = 1;
    id->id = x->d11.ident_counter++;
    id->kind = AGX_D11_ID_OWN;
    id->va = x->next_va;
    x->next_va += (uint32_t)((size + 0xffffu) & ~0xffffull) + 0x10000u;
    id->size = size;
    id->width = w; id->height = h; id->pitch = w * 4u; id->dxgi_format = dxgi; id->mips = 1; id->array = 1;
    return r;
}

static agx_d11_view *mkview(agx_d11_res *r, uint32_t kind)
{
    agx_d11_view *v = (agx_d11_view *)pool_add(calloc(1, sizeof *v));
    agx_d11_view_desc d;

    memset(&d, 0, sizeof d);
    d.kind = kind;
    d.nmips = 1;
    agx_d11_view_init(v, r, &d);
    return v;
}

static unsigned count_ops(const agx_flist *l, agx_op_kind k)
{
    unsigned n = 0, i;

    for (i = 0; i < l->cl.count; i++)
        if (l->cl.ops[i].kind == k)
            n++;
    return n;
}

/* the minimum state of a drawable context: shaders, one RT, a viewport, triangle list */
static agx_d11_view *fx_bind_basic(fx *x, uint32_t w, uint32_t h)
{
    agx_d11_res *rt = mkres(x, w, h, DXGI_RGBA8, (uint64_t)w * h * 4u);
    agx_d11_view *rtv = mkview(rt, AGX_D11_VK_RTV);
    agx_viewport vp = { 0, 0, (float)w, (float)h, 0, 1 };
    static const float bf[4] = { 0, 0, 0, 0 };

    agx_d11_set_shader(x->c, AGX_D11_S_VS, &x->vs);
    agx_d11_set_shader(x->c, AGX_D11_S_PS, &x->ps);
    agx_d11_set_rts(x->c, 1, &rtv, NULL);
    agx_d11_set_viewports(x->c, 1, &vp);
    agx_d11_set_topology(x->c, 4);
    agx_d11_set_blend(x->c, NULL, bf, 0xffffffffu);
    return rtv;
}
#endif
