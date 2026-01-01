// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* YUY2FMT (VIDEO.md C2): DXGI_FORMAT_YUY2 (107) is a memory-only 4:2:2 texture (4 bytes per 2x1 block).  DirectXTex lenaYUY2.dds / lenaUYVY.dds create it; clear bit = the old refusal. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_d11ctx.h"
#include "agxumd_d11state.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_allocpriv.h"
#include "agxumd_rtc.h"
#include "agxumd_skip.h"
#include "agxumd_gen1.h"
#include "agxumd_gg.h"
#include "agxumd_fmt.h"

static int g_nerr;
static void on_err(void *user, int32_t hr) { (void)user; (void)hr; g_nerr++; }

typedef struct fx {
    agx_kmt *k;
    agx_kmt_ctx *kc;
    agx_front *front;
    agx_d3d11_dev *dev;
    agx_d11_dev d;
    agx_d11_ctx ctx;
} fx;

static void fx_open(fx *x)
{
    agx_front_config fc;
    agx_d3d11_dev_config dc;

    memset(x, 0, sizeof *x);
    memset(&fc, 0, sizeof fc);
    x->k = agx_kmt_fake_open();
    CHECK(x->k != NULL);
    x->front = agx_front_create(x->k, &fc);
    CHECK(x->front != NULL);
    memset(&dc, 0, sizeof dc);
    dc.kmt = x->k;
    dc.own_kmt = 0;
    dc.on_error = on_err;
    x->dev = agx_d3d11_dev_create(&dc, 0);
    CHECK(x->dev != NULL);
    x->kc = agx_d3d11_dev_ctx(x->dev);
    agx_d11_dev_init(&x->d, x->dev, x->front, x->k, x->kc, NULL);
    CHECK_EQ(agx_d11_ctx_init(&x->ctx, x->dev, &x->d, x->front, NULL), 0);
    x->d.ctx = &x->ctx;
    g_nerr = 0;
}

static void fx_close(fx *x)
{
    agx_d11_dev_fini(&x->d);
    agx_d11_ctx_fini(&x->ctx);
    agx_front_destroy(x->front);
    agx_d3d11_dev_destroy(x->dev);
    agx_kmt_close(x->k);
}

static void mk_tex(agx_d11_create *c, uint32_t usage, uint32_t bind, uint32_t w, uint32_t h, uint32_t fmt, const void *init, uint32_t pitch)
{
    memset(c, 0, sizeof *c);
    c->dim = AGX_D11_DIM_TEX2D; c->usage = usage; c->bind = bind; c->width = w; c->height = h; c->depth = 1; c->mips = 1; c->array = 1; c->samples = 1; c->dxgi_format = fmt;
    c->rt_resource = (void *)(uintptr_t)0x2000;
    c->init_data = init; c->init_row_pitch = pitch;
}

/* what agx_d3d11_copy_common does with a texture copy of mip 0 / slice 0 */
static void rcopy(fx *x, agx_d11_res *dst, uint32_t dx, uint32_t dy, agx_d11_res *src, const agx_d11_box *box, int whole)
{
    if (agx_d11_res_cpuside(dst) || agx_d11_res_cpuside(src))
        if (agx_d11_copy_mem(&x->d, dst, 0, whole ? 0 : dx, whole ? 0 : dy, 0, src, 0, box, whole))
            return;
    {
        agx_d11_copy_desc d;

        memset(&d, 0, sizeof d);
        d.dst_x = dx; d.dst_y = dy;
        if (box) {
            d.has_box = 1;
            d.box[0] = box->left; d.box[1] = box->top; d.box[2] = box->front; d.box[3] = box->right; d.box[4] = box->bottom; d.box[5] = box->back;
        }
        (void)agx_d11_copy(&x->ctx, dst->cur, src->cur, &d);
    }
}

/* readback: a STAGING texture of the same format and shape, CopyResource, Map.  Returns the number of texel-row bytes copied into `out` (rows * row_bytes) or -1 */
static int readback(fx *x, agx_d11_res *r, uint32_t w, uint32_t h, uint32_t fmt, uint8_t *out, uint32_t row_bytes, uint32_t rows)
{
    agx_d11_create c;
    agx_d11_res st;
    agx_d11_mapped m;
    uint32_t y;

    mk_tex(&c, AGX_D11_USAGE_STAGING, 0, w, h, fmt, NULL, 0);
    c.cpu_access = 0x20000;
    if (agx_d11_res_create(&x->d, &st, &c) != 0)
        return -1;
    rcopy(x, &st, 0, 0, r, NULL, 1);
    if (agx_d11_map(&x->d, &st, 0, AGX_D11_MAP_READ, 0, &m) != 0) {
        agx_d11_res_destroy(&x->d, &st);
        return -1;
    }
    for (y = 0; y < rows; y++)
        memcpy(out + (size_t)y * row_bytes, (const uint8_t *)m.data + (size_t)y * m.row_pitch, row_bytes);
    (void)agx_d11_unmap(&x->d, &st, 0);
    agx_d11_res_destroy(&x->d, &st);
    return 0;
}


#define W 8u
#define H 4u
static void yuy2_data(uint8_t *p)
{
    unsigned i;

    for (i = 0; i < W * 2 * H; i++)
        p[i] = (uint8_t)(i * 7 + 3);
}

TEST(yuy2_is_served)
{
    fx x;
    agx_d11_create c;
    agx_d11_res sr, dr;
    uint8_t in[W * 2 * H], rb[W * 2 * H];
    uint64_t save = agx_gg_bits();

    yuy2_data(in);
    fx_open(&x);
    mk_tex(&c, AGX_D11_USAGE_IMMUTABLE, AGX_D11_BIND_SRV, W, H, 107, in, W * 2);
    CHECK_EQ(agx_d11_res_create(&x.d, &sr, &c), 0);
    CHECK(agx_fmt_get(107) != NULL && agx_fmt_get(107)->bytes == 4 && agx_fmt_get(107)->bw == 2);
    CHECK(agx_fmt_get(100)->bytes == 4 && agx_fmt_get(101)->bytes == 4 && agx_fmt_get(102)->bytes == 8 && agx_fmt_get(108)->bytes == 8 && agx_fmt_get(108)->bw == 2 && agx_fmt_get(109)->bw == 2);
    CHECK(agx_fmt_get(103) == NULL && agx_fmt_get(104) == NULL);          /* the planar ones are not memory formats */
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, W, H, 107, NULL, 0);
    CHECK_EQ(agx_d11_res_create(&x.d, &dr, &c), 0);
    rcopy(&x, &dr, 0, 0, &sr, NULL, 1);
    memset(rb, 0, sizeof rb);
    CHECK_EQ(readback(&x, &dr, W, H, 107, rb, W * 2, H), 0);
    CHECK(memcmp(rb, in, sizeof in) == 0);
    memset(rb, 0, sizeof rb);
    CHECK_EQ(readback(&x, &sr, W, H, 107, rb, W * 2, H), 0);
    CHECK(memcmp(rb, in, sizeof in) == 0);
    agx_d11_res_destroy(&x.d, &dr);
    agx_d11_res_destroy(&x.d, &sr);
    fx_close(&x);
    agx_gg_set(save);
}
