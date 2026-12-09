// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host test of the resource identity model of the native D3D11 UMD (D3D11-UMD-NOTES.md N1.11 tests 1-12 and 16-19; task T1): agxumd_d11res.c over the fake kmt, with the real immediate context (agxumd_d11ctx.c)
 * and T3's state (agxumd_d11state.c).  Tests 13-15 (the primary path) are T4's. */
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
#include "agx_fbc.h"
#include "gen/agx3_desc_pack.h"

static int g_nerr;
static char g_flog[16384];
static void cap_flog(void *user, const char *line) { size_t n = strlen(g_flog); (void)user; snprintf(g_flog + n, sizeof g_flog - n, "%s\n", line); }
static unsigned flog_count(const char *needle) { unsigned n = 0; const char *p = g_flog; while ((p = strstr(p, needle)) != NULL) { n++; p += strlen(needle); } return n; }
static int g_with_pack;                                     /* 146: the front is made with one (dummy) program pack, which makes generator v1 exist */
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
    fc.log = cap_flog;
    g_flog[0] = 0;
    {
        static const uint8_t dummy[16] = { 0 };
        static const agx_front_pack fp = { 1, 2, dummy, sizeof dummy };

        if (g_with_pack) {
            fc.packs = &fp;
            fc.npacks = 1;
        }
    }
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

/* some recorded GPU work in the open list (the real flush only stamps and advances a non-empty list) */
static void rec_op(fx *x)
{
    uint8_t blob[16] = { 1 };
    agx_kmt_submit_args sa = { 0x300000000ull, 256, blob, sizeof blob };

    (void)agx_d3d11_dev_submit(x->dev, &sa);                 /* a barrier-only list submits nothing: raise the fence mark by one submission so the flush stamps a fresh fence (T2's bump) */
    agx_flist_barrier(&x->ctx.list, 1, AGX_D11_ST_UAV, AGX_D11_ST_UAV);
    x->ctx.ops_since_flush++;
}

/* the open list uses `id` on the GPU: a touch plus a recorded op (a barrier), as the real tracker needs a non-empty list to stamp fences */
static void gpu_use(fx *x, agx_d11_ident *id, uint32_t access)
{
    agx_d11_touch(&x->ctx, id, access);
    rec_op(x);
}

static void mk_buf(agx_d11_create *c, uint32_t usage, uint32_t bind, uint32_t bytes)
{
    memset(c, 0, sizeof *c);
    c->dim = AGX_D11_DIM_BUFFER; c->usage = usage; c->bind = bind; c->width = bytes; c->height = c->depth = c->mips = c->array = c->samples = 1;
    c->rt_resource = (void *)(uintptr_t)0x1000;
}

static void mk_tex(agx_d11_create *c, uint32_t usage, uint32_t bind, uint32_t w, uint32_t h)
{
    memset(c, 0, sizeof *c);
    c->dim = AGX_D11_DIM_TEX2D; c->usage = usage; c->bind = bind; c->width = w; c->height = h; c->depth = c->mips = c->array = c->samples = 1;
    c->dxgi_format = 87;                                     /* B8G8R8A8_UNORM */
    c->rt_resource = (void *)(uintptr_t)0x2000;
}

/* the bytes of an identity as the fake kmt holds them */
static const uint8_t *ident_bytes(fx *x, const agx_d11_ident *id)
{
    if (id->kind == AGX_D11_ID_SUB)
        return (const uint8_t *)agx_kmt_fake_mem(x->k, id->chunk->a.handle) + id->off;
    return (const uint8_t *)agx_kmt_fake_mem(x->k, id->alloc.handle);
}

TEST(dynamic_cb_discard_renames_only_when_used)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    agx_d11_mapped m;
    uint32_t id0;

    fx_open(&x);
    mk_buf(&c, AGX_D11_USAGE_DYNAMIC, AGX_D11_BIND_CB, 256);
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(r.cur->kind, AGX_D11_ID_SUB);
    id0 = r.cur->id;
    CHECK_EQ(agx_d11_map(&x.d, &r, 0, AGX_D11_MAP_WRITE_DISCARD, 0, &m), 0);
    CHECK(m.data != NULL);
    CHECK_EQ(agx_d11_unmap(&x.d, &r, 0), 0);
    CHECK_EQ(agx_d11_map(&x.d, &r, 0, AGX_D11_MAP_WRITE_DISCARD, 0, &m), 0);
    CHECK_EQ(agx_d11_unmap(&x.d, &r, 0), 0);
    CHECK_EQ(r.cur->id, id0);                                /* idle: mapped in place twice */
    gpu_use(&x, r.cur, AGX_D11_A_GR);
    CHECK_EQ(agx_d11_map(&x.d, &r, 0, AGX_D11_MAP_WRITE_DISCARD, 0, &m), 0);
    CHECK_EQ(agx_d11_unmap(&x.d, &r, 0), 0);
    CHECK(r.cur->id != id0);                                 /* used by the open list: renamed */
    CHECK_EQ(r.cur->kind, AGX_D11_ID_SUB);
    CHECK(r.cur->chunk != NULL);
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), 1);             /* only the one submission rec_op raised the mark with: no flush on the normal path */
    CHECK_EQ(x.ctx.flush_total, 0);
    CHECK_EQ(x.ctx.ident_changed_calls, 1);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

TEST(chunk_recycles_after_fence)
{
    fx x;
    agx_d11_ident *id;
    uint32_t live;

    fx_open(&x);
    for (int i = 0; i < 65; i++) {                           /* 64 KiB each: 64 per 4 MiB chunk */
        id = NULL;
        CHECK_EQ(agx_d11_sub_alloc(&x.d, AGX_D11_SUB_MAX, &id), 0);
        agx_d11_dev_retire(&x.d, id);                        /* the struct only: the memory belongs to the chunk */
    }
    CHECK_EQ(x.d.nchunks, 2);
    rec_op(&x);
    agx_d11_flush(&x.ctx, AGX_D11_FR_FLUSH);                 /* both chunks stamped with fence 1 */
    for (int i = 0; i < 64; i++) {
        id = NULL;
        CHECK_EQ(agx_d11_sub_alloc(&x.d, AGX_D11_SUB_MAX, &id), 0);
        agx_d11_dev_retire(&x.d, id);                        /* the struct only: the memory belongs to the chunk */
    }
    CHECK_EQ(x.d.nchunks, 3);                                /* fence 1 not complete: the oldest chunk is not reused */
    rec_op(&x);
    agx_d11_flush(&x.ctx, AGX_D11_FR_FLUSH);
    live = agx_kmt_fake_live_allocs(x.k);
    agx_kmt_fake_set_completed(x.k, 100);
    for (int i = 0; i < 64 * 3 - 2; i++) {            /* chunk 3 (the open one) is not reusable, the two older ones are */
        id = NULL;
        CHECK_EQ(agx_d11_sub_alloc(&x.d, AGX_D11_SUB_MAX, &id), 0);
        agx_d11_dev_retire(&x.d, id);                        /* the struct only: the memory belongs to the chunk */
    }
    CHECK_EQ(x.d.nchunks, 3);                                /* completed: recycled, nothing new allocated */
    CHECK_EQ(agx_kmt_fake_live_allocs(x.k), live);
    fx_close(&x);
}

TEST(chunk_cap_flushes_and_waits)
{
    fx x;
    agx_d11_ident *id;
    uint32_t waits;

    fx_open(&x);
    for (uint32_t i = 0; i < AGX_D11_CHUNK_MAX * 64u; i++) {
        id = NULL;
        CHECK_EQ(agx_d11_sub_alloc(&x.d, AGX_D11_SUB_MAX, &id), 0);
        agx_d11_dev_retire(&x.d, id);                        /* the struct only: the memory belongs to the chunk */
    }
    CHECK_EQ(x.d.nchunks, AGX_D11_CHUNK_MAX);
    rec_op(&x);                                              /* the open list holds work that uses the chunks */
    CHECK_EQ(x.ctx.flush_total, 0);
    waits = agx_kmt_fake_waits(x.k);
    id = NULL;
    CHECK_EQ(agx_d11_sub_alloc(&x.d, AGX_D11_SUB_MAX, &id), 0);
    agx_d11_dev_retire(&x.d, id);
    CHECK_EQ(x.ctx.flush_count[AGX_D11_FR_CHUNKS], 1);
    CHECK_EQ(x.ctx.flush_total, 1);
    CHECK_EQ(agx_kmt_fake_waits(x.k), waits + 1);
    CHECK_EQ(x.d.nchunks, AGX_D11_CHUNK_MAX);
    fx_close(&x);
}

TEST(own_ring_reuses_spare_then_waits)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    agx_d11_mapped m;
    uint32_t waits;

    fx_open(&x);
    mk_buf(&c, AGX_D11_USAGE_DYNAMIC, AGX_D11_BIND_VB, 1u << 20);
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(r.cur->kind, AGX_D11_ID_OWN);
    CHECK_EQ(agx_kmt_fake_live_allocs(x.k), 1);
    waits = agx_kmt_fake_waits(x.k);
    for (int i = 0; i < 9; i++) {
        gpu_use(&x, r.cur, AGX_D11_A_GR);
        CHECK_EQ(agx_d11_map(&x.d, &r, 0, AGX_D11_MAP_WRITE_DISCARD, 0, &m), 0);
        CHECK_EQ(agx_d11_unmap(&x.d, &r, 0), 0);
        if (i == 6)
            CHECK_EQ(agx_kmt_fake_waits(x.k), waits);        /* the first 7 renames only allocate */
    }
    CHECK_EQ(agx_kmt_fake_live_allocs(x.k), AGX_D11_RING);   /* 8 identities in all, never more */
    CHECK(agx_kmt_fake_waits(x.k) > waits);                  /* then a wait on the oldest */
    CHECK(x.ctx.flush_count[AGX_D11_FR_MAP] >= 1);         /* the oldest spare was in the open list: flushed first */
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

TEST(no_overwrite_never_renames_or_waits)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    agx_d11_mapped m;
    uint32_t id0, waits;

    fx_open(&x);
    mk_buf(&c, AGX_D11_USAGE_DYNAMIC, AGX_D11_BIND_VB, 1u << 20);
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    id0 = r.cur->id;
    waits = agx_kmt_fake_waits(x.k);
    gpu_use(&x, r.cur, AGX_D11_A_GR);
    CHECK_EQ(agx_d11_map(&x.d, &r, 0, AGX_D11_MAP_WRITE_NOOVERWRITE, 0, &m), 0);
    CHECK_EQ(agx_d11_unmap(&x.d, &r, 0), 0);
    CHECK_EQ(r.cur->id, id0);
    CHECK_EQ(agx_kmt_fake_waits(x.k), waits);
    CHECK_EQ(x.ctx.flush_total, 0);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

TEST(staging_map_flushes_then_waits_donotwait_sets_stilldrawing)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    agx_d11_mapped m;

    fx_open(&x);
    mk_buf(&c, AGX_D11_USAGE_STAGING, 0, 4096);
    c.cpu_access = 2;
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    gpu_use(&x, r.cur, AGX_D11_A_GW);
    CHECK(agx_d11_is_staging_busy(&x.d, &r));
    CHECK_EQ(agx_d11_map(&x.d, &r, 0, AGX_D11_MAP_READ, AGX_D11_MAP_FLAG_DONOTWAIT, &m), AGX_D11_ERR_WASSTILLDRAWING);
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), 1);             /* the flush happened before the error */
    CHECK_EQ(x.ctx.flush_count[AGX_D11_FR_MAP], 1);
    CHECK(agx_d11_is_staging_busy(&x.d, &r));                /* flushed but not complete */
    CHECK_EQ(agx_d11_map(&x.d, &r, 0, AGX_D11_MAP_READ, 0, &m), 0);   /* a blocking map waits */
    CHECK(agx_kmt_fake_waits(x.k) >= 1);
    CHECK(m.data != NULL);
    CHECK_EQ(agx_d11_unmap(&x.d, &r, 0), 0);
    CHECK(!agx_d11_is_staging_busy(&x.d, &r));
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

/* KREJ (test_resource_access tests 3 / 7): the D3D11.2 runtime creates DEFAULT SRV / UAV buffers with CPU access flags and maps them (MapOnDefaultBuffers 0 notwithstanding). The Map takes the
 * STAGING path: flush, wait, the bytes of the buffer; no device error. A DEFAULT buffer without CPU access, and IMMUTABLE, stay refused */
TEST(default_buffer_with_cpu_access_maps_like_staging)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r, n;
    agx_d11_mapped m;
    uint8_t init[1024];

    fx_open(&x);
    memset(init, 0x5a, sizeof init);
    mk_buf(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, sizeof init);
    c.cpu_access = 0x30000;                                  /* D3D10_DDI_CPU_ACCESS_WRITE | READ */
    c.init_data = init;
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    gpu_use(&x, r.cur, AGX_D11_A_GW);
    CHECK_EQ(agx_d11_map(&x.d, &r, 0, AGX_D11_MAP_READ, AGX_D11_MAP_FLAG_DONOTWAIT, &m), AGX_D11_ERR_WASSTILLDRAWING);
    CHECK_EQ(x.ctx.flush_count[AGX_D11_FR_MAP], 1);
    CHECK_EQ(agx_d11_map(&x.d, &r, 0, AGX_D11_MAP_READ, 0, &m), 0);
    CHECK(m.data != NULL);
    CHECK_EQ(m.row_pitch, sizeof init);
    CHECK_EQ(((const uint8_t *)m.data)[0], 0x5a);
    CHECK_EQ(((const uint8_t *)m.data)[sizeof init - 1], 0x5a);
    CHECK_EQ(agx_d11_unmap(&x.d, &r, 0), 0);
    CHECK_EQ(agx_d11_map(&x.d, &r, 0, AGX_D11_MAP_WRITE, 0, &m), 0);
    ((uint8_t *)m.data)[3] = 0xa5;
    CHECK_EQ(agx_d11_unmap(&x.d, &r, 0), 0);
    CHECK_EQ(ident_bytes(&x, r.cur)[3], 0xa5);
    mk_buf(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, sizeof init);
    CHECK_EQ(agx_d11_res_create(&x.d, &n, &c), 0);           /* no CPU access: still refused */
    CHECK_EQ(agx_d11_map(&x.d, &n, 0, AGX_D11_MAP_READ, 0, &m), AGX_D11_E_INVALIDARG);
    agx_d11_res_destroy(&x.d, &n);
    CHECK_EQ(g_nerr, 0);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

/* KREJ (test_update_subresource): an empty box is a no-op, never a device error */
TEST(update_with_an_empty_box_is_a_no_op)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    uint8_t src[256];
    const agx_d11_box inv = { 4, 4, 0, 3, 1, 1 }, noz = { 0, 0, 0, 4, 4, 0 };

    fx_open(&x);
    memset(src, 0x77, sizeof src);
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, 4, 4);
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(agx_d11_update(&x.d, &r, 0, &inv, src, 16, 64, 0), 0);
    CHECK_EQ(agx_d11_update(&x.d, &r, 0, &noz, src, 16, 64, 0), 0);
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), 0);
    agx_d11_res_destroy(&x.d, &r);
    mk_buf(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_VB, 256);
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    {
        const agx_d11_box b = { 16, 0, 0, 16, 1, 1 };
        CHECK_EQ(agx_d11_update(&x.d, &r, 0, &b, src, 0, 0, 0), 0);
        CHECK(ident_bytes(&x, r.cur)[16] != 0x77);
    }
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

TEST(staging_read_settles)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    agx_d11_mapped m;
    uint32_t s;

    fx_open(&x);
    mk_buf(&c, AGX_D11_USAGE_STAGING, 0, 4096);
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(agx_kmt_defer_ready(x.k), 1);
    CHECK_EQ(agx_kmt_defer_add(x.k, r.cur->va, 0x1000), 0);   /* a deferred render job wrote the range */
    CHECK_EQ(agx_kmt_fake_pending(x.k), 1);
    s = agx_kmt_fake_settles(x.k);
    CHECK_EQ(agx_d11_map(&x.d, &r, 0, AGX_D11_MAP_READ, 0, &m), 0);
    CHECK_EQ(agx_kmt_fake_settles(x.k), s + 1);
    CHECK_EQ(agx_kmt_fake_pending(x.k), 0);
    CHECK_EQ(agx_d11_unmap(&x.d, &r, 0), 0);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

TEST(update_idle_buffer_writes_now)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    uint8_t src[4096];

    fx_open(&x);
    mk_buf(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_VB, 4096);
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(r.cur->kind, AGX_D11_ID_OWN);                   /* a DEFAULT 4 KiB VB: not a dynamic-class buffer at creation */
    for (int i = 0; i < 4096; i++)
        src[i] = (uint8_t)(i * 5 + 1);
    CHECK_EQ(agx_d11_update(&x.d, &r, 0, NULL, src, 4096, 4096, 0), 0);
    CHECK_EQ(x.ctx.list.cl.count, 0);                        /* no list op */
    CHECK_EQ(x.ctx.flush_total, 0);
    CHECK_EQ(x.ctx.ident_changed_calls, 0);
    CHECK_MEM(ident_bytes(&x, r.cur), src, 4096);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

TEST(update_busy_cb_renames_and_copies_forward)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    agx_d11_ident *old;
    uint8_t a[1024], b[16], want[1024];
    uint64_t old_handle;

    fx_open(&x);
    mk_buf(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_CB, 1024);
    memset(a, 0xaa, sizeof a);
    c.init_data = a;
    c.init_row_pitch = c.init_slice_pitch = 1024;
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    old = r.cur;
    old_handle = old->alloc.handle;
    CHECK_MEM(ident_bytes(&x, old), a, 1024);
    gpu_use(&x, old, AGX_D11_A_GR);                /* the open list reads it */
    memset(b, 0xbb, sizeof b);
    {
        agx_d11_box box = { 16, 0, 0, 32, 1, 1 };

        CHECK_EQ(agx_d11_update(&x.d, &r, 0, &box, b, 16, 16, 0), 0);
    }
    CHECK(r.cur != old);
    CHECK_EQ(r.cur->kind, AGX_D11_ID_SUB);
    memcpy(want, a, sizeof want);
    memset(want + 16, 0xbb, 16);
    CHECK_MEM(ident_bytes(&x, r.cur), want, 1024);           /* the other bytes were copied forward */
    CHECK_MEM((const uint8_t *)agx_kmt_fake_mem(x.k, old_handle), a, 1024);   /* the old identity (still read by the open list) is unchanged */
    CHECK_EQ(x.ctx.list.cl.count, 1);                        /* the barrier gpu_use recorded; the update recorded nothing */
    CHECK_EQ(x.ctx.flush_total, 0);
    CHECK_EQ(x.ctx.ident_changed_calls, 1);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

TEST(update_with_pending_gpu_write_records_copy)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    uint8_t src[1024];

    fx_open(&x);
    mk_buf(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_CB | AGX_D11_BIND_UAV, 1024);
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    memset(src, 0x5c, sizeof src);
    gpu_use(&x, r.cur, AGX_D11_A_GW);              /* the open list writes it on the GPU */
    CHECK_EQ(agx_d11_update(&x.d, &r, 0, NULL, src, 1024, 1024, 0), 0);
    CHECK_EQ(x.ctx.flush_count[AGX_D11_FR_H2], 1);         /* the tracker flushed before the CPU op */
    CHECK_EQ(x.ctx.list.cl.count, 1);
    CHECK_EQ(x.ctx.list.cl.ops[0].kind, AGX_OP_COPY_BUFFER);
    CHECK_EQ(x.ctx.list.cl.ops[0].u.copy_buf.bytes, 1024);
    CHECK_EQ(x.ctx.list.cl.ops[0].u.copy_buf.dst_va, r.cur->va);
    CHECK_EQ(x.ctx.ident_changed_calls, 0);                             /* not renamed */
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

TEST(rotate_three_moves_identities_and_dirties_bindings)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r[3];
    agx_d11_res *p[3] = { &r[0], &r[1], &r[2] };
    agx_d11_ident *a, *b, *cc;

    fx_open(&x);
    for (int i = 0; i < 3; i++) {
        mk_tex(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, 16, 16);
        CHECK_EQ(agx_d11_res_create(&x.d, &r[i], &c), 0);
    }
    a = r[0].cur; b = r[1].cur; cc = r[2].cur;
    agx_d11_bind_note(&r[1], AGX_D11_BC_VB, 1);
    CHECK_EQ(r[1].nbind[AGX_D11_BC_VB], 1);
    CHECK_EQ(agx_d11_rotate_idents(&x.d, p, 3), 0);
    CHECK(r[0].cur == b && r[1].cur == cc && r[2].cur == a);  /* [a, b, c] -> [b, c, a] */
    CHECK_EQ(x.ctx.ident_changed_calls, 3);                             /* every resource re-dirties its bindings (T2 / T3 own the slot scan) */
    CHECK_EQ(x.ctx.flush_total, 0);
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), 0);
    CHECK(r[0].rotated && r[1].rotated && r[2].rotated);
    for (int i = 0; i < 3; i++)
        agx_d11_res_destroy(&x.d, &r[i]);
    fx_close(&x);
}

TEST(rotate_rejects_mismatched_desc)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r[2];
    agx_d11_res *p[2] = { &r[0], &r[1] };
    agx_d11_ident *a, *b;

    fx_open(&x);
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, 16, 16);
    CHECK_EQ(agx_d11_res_create(&x.d, &r[0], &c), 0);
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, 32, 16);
    CHECK_EQ(agx_d11_res_create(&x.d, &r[1], &c), 0);
    a = r[0].cur; b = r[1].cur;
    CHECK_EQ(agx_d11_rotate_idents(&x.d, p, 2), AGX_D11_E_INVALIDARG);
    CHECK(r[0].cur == a && r[1].cur == b);
    CHECK_EQ(agx_d11_rotate_idents(&x.d, p, 1), AGX_D11_E_INVALIDARG);
    CHECK_EQ(x.ctx.ident_changed_calls, 0);
    agx_d11_res_destroy(&x.d, &r[0]);
    agx_d11_res_destroy(&x.d, &r[1]);
    fx_close(&x);
}

TEST(open_linear_target_sets_linrt)
{
    fx x, y;
    agx_d11_create c;
    agx_d11_res r, o;
    agx_alloc_priv priv;

    fx_open(&x);
    fx_open(&y);                                             /* a second device ("process") */
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT | AGX_D11_BIND_SRV | AGX_D11_BIND_PRESENT, 64, 64);
    c.misc = AGX_D11_MISC_SHARED;
    c.is_primary = 1;
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK(r.cur->linrt && r.cur->primary);
    CHECK_EQ(agx_kmt_fake_alloc_priv(r.cur->alloc.handle, &priv), 0);
    CHECK_EQ(agx_d11_res_open(&y.d, &o, (void *)(uintptr_t)0x3000, &priv, sizeof priv, r.cur->alloc.handle), 0);
    CHECK_EQ(o.cur->kind, AGX_D11_ID_OPENED);
    CHECK(o.cur->linrt);                                     /* the DISPLAY.md 12.9.2 gap: an opened LinearRT target is a linear one */
    CHECK_EQ(o.width, 64);
    CHECK_EQ(o.cur->pitch, r.cur->pitch);
    CHECK(agx_kmt_fake_is_resident(y.k, o.cur->alloc.handle));
    agx_d11_res_destroy(&y.d, &o);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&y);
    fx_close(&x);
}

TEST(dwm_displayable_surface_misc_accepted_tiled_refused)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    const uint32_t dwm_bind = AGX_D11_BIND_SRV | AGX_D11_BIND_RT | AGX_D11_BIND_PRESENT;    /* 0xa8 */

    fx_open(&x);
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, dwm_bind, 3456, 2234);
    c.misc = AGX_D11_MISC_SHARED | AGX_D11_MISC_DISPLAYABLE_SURFACE;   /* DWM's swap-chain buffer: DDI misc 0x20002 */
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    agx_d11_res_destroy(&x.d, &r);
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, dwm_bind, 3456, 2234);
    c.misc = 0x20000u | 0x40000u | 0x80000u;                  /* the API tiled values are plain DDI bits (DISPLAYABLE / CONTAINS_HW_PROTECTED / NO_SHADER_ACCESS) */
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    agx_d11_res_destroy(&x.d, &r);
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, dwm_bind, 64, 64);
    c.misc = AGX_D11_MISC_TILED;
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), (int32_t)AGX_D11_E_OUTOFMEMORY);   /* 152: a create we cannot make is a failed create, never the fatal E_INVALIDARG */
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, dwm_bind, 64, 64);
    c.misc = AGX_D11_MISC_TILE_POOL;
    CHECK(agx_d11_res_create(&x.d, &r, &c) != 0);
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, dwm_bind, 64, 64);
    c.misc = AGX_D11_MISC_HW_PROTECTED;
    CHECK(agx_d11_res_create(&x.d, &r, &c) != 0);
    fx_close(&x);
}

TEST(destroy_defers_free_until_fence)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;

    fx_open(&x);
    mk_buf(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_VB, 4096);
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(agx_kmt_fake_live_allocs(x.k), 1);
    gpu_use(&x, r.cur, AGX_D11_A_GR);
    agx_d11_res_destroy(&x.d, &r);
    CHECK_EQ(agx_kmt_fake_live_allocs(x.k), 1);              /* the open list still uses it */
    agx_d11_flush(&x.ctx, AGX_D11_FR_FLUSH);                 /* stamped, drained: the fence has not passed */
    CHECK_EQ(agx_kmt_fake_live_allocs(x.k), 1);
    agx_kmt_fake_set_completed(x.k, 1);
    agx_d11_dev_retire_drain(&x.d);
    CHECK_EQ(agx_kmt_fake_live_allocs(x.k), 0);
    fx_close(&x);
}

TEST(every_identity_with_rt_resource_is_made_resident)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r, t;
    agx_d11_mapped m;
    uint32_t calls;

    fx_open(&x);
    mk_buf(&c, AGX_D11_USAGE_DYNAMIC, AGX_D11_BIND_VB, 1u << 20);
    CHECK_EQ(agx_kmt_fake_resident_calls(x.k), 0);
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(agx_kmt_fake_resident_calls(x.k), 1);
    CHECK(agx_kmt_fake_is_resident(x.k, r.cur->alloc.handle));
    for (int i = 0; i < 3; i++) {                            /* three renames: three more identities, each made resident */
        gpu_use(&x, r.cur, AGX_D11_A_GR);
        CHECK_EQ(agx_d11_map(&x.d, &r, 0, AGX_D11_MAP_WRITE_DISCARD, 0, &m), 0);
        CHECK_EQ(agx_d11_unmap(&x.d, &r, 0), 0);
        CHECK(agx_kmt_fake_is_resident(x.k, r.cur->alloc.handle));
    }
    CHECK_EQ(agx_kmt_fake_resident_calls(x.k), 4);
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, 16, 16);
    calls = agx_kmt_fake_resident_calls(x.k);
    CHECK_EQ(agx_d11_res_create(&x.d, &t, &c), 0);
    CHECK_EQ(agx_kmt_fake_resident_calls(x.k), calls + 1);
    CHECK_EQ(agx_kmt_fake_paging_waits(x.k), 0);             /* the fake never answers PENDING */
    agx_d11_res_destroy(&x.d, &t);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

TEST(upload_now_equals_recorded_upload)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a, b;
    uint8_t src[8 * 8 * 4];
    agx_flist *lists[1];
    uint64_t fence = 0;
    uint32_t up;

    fx_open(&x);
    for (unsigned i = 0; i < sizeof src; i++)
        src[i] = (uint8_t)(i * 3 + 7);
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, 8, 8);
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(agx_d11_res_create(&x.d, &b, &c), 0);
    CHECK_EQ(agx_d11_update(&x.d, &a, 0, NULL, src, 8 * 4, 8 * 8 * 4, 0), 0);      /* idle: written now */
    CHECK_EQ(x.ctx.list.cl.count, 0);
    up = agx_front_uploads_done(x.front);
    CHECK_EQ(up, 1);
    gpu_use(&x, b.cur, AGX_D11_A_GR);              /* used by the open list: recorded */
    CHECK_EQ(agx_d11_update(&x.d, &b, 0, NULL, src, 8 * 4, 8 * 8 * 4, 0), 0);
    CHECK_EQ(x.ctx.list.cl.count, 1);
    CHECK_EQ(x.ctx.list.cl.ops[0].kind, AGX_OP_COPY_TEXTURE);
    CHECK_EQ(agx_flist_close(&x.ctx.list), 0);
    lists[0] = &x.ctx.list;
    (void)agx_front_execute(x.front, NULL, lists, 1, &fence);
    CHECK_EQ(agx_front_uploads_done(x.front), up + 1);
    CHECK_EQ(a.cur->pitch, b.cur->pitch);
    for (uint32_t row = 0; row < 8; row++)                   /* the same rows of the same texture storage */
        CHECK_MEM(ident_bytes(&x, a.cur) + (uint64_t)row * a.cur->pitch, ident_bytes(&x, b.cur) + (uint64_t)row * b.cur->pitch, 32);
    CHECK_MEM(ident_bytes(&x, a.cur), src, 32);
    agx_d11_res_destroy(&x.d, &a);
    agx_d11_res_destroy(&x.d, &b);
    fx_close(&x);
}

/* not in the notes' list: a long-lived dynamic buffer pins its chunk, so recycling the chunks never overwrites it (the hole of N1.5 as written) */
TEST(long_lived_sub_identity_pins_its_chunk)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    agx_d11_ident *id;
    uint8_t a[256];
    agx_d11_chunk *home;

    fx_open(&x);
    mk_buf(&c, AGX_D11_USAGE_DYNAMIC, AGX_D11_BIND_CB, 256);
    memset(a, 0x77, sizeof a);
    c.init_data = a;
    c.init_row_pitch = c.init_slice_pitch = 256;
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(r.cur->kind, AGX_D11_ID_SUB);
    home = r.cur->chunk;
    for (int round = 0; round < 3; round++) {                /* many chunks' worth of other dynamic data, with every fence passed */
        for (int i = 0; i < 64 * 3; i++) {
            id = NULL;
            CHECK_EQ(agx_d11_sub_alloc(&x.d, AGX_D11_SUB_MAX, &id), 0);
            memset(id->cpu, 0x11, 256);
            agx_d11_dev_retire(&x.d, id);
        }
        agx_d11_flush(&x.ctx, AGX_D11_FR_FLUSH);
        agx_kmt_fake_set_completed(x.k, 1000 + (uint64_t)round);
    }
    CHECK(home->live >= 1);
    CHECK_MEM(ident_bytes(&x, r.cur), a, 256);               /* never overwritten */
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

/* integration review T1-1: a SUB identity read by a flushed list whose fence has not passed keeps its chunk pinned when the identity is retired; the chunk is reusable only after the fence */
TEST(retired_sub_identity_pins_its_chunk_until_its_own_fence)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    agx_d11_chunk *home;
    agx_d11_ident *id;

    fx_open(&x);
    mk_buf(&c, AGX_D11_USAGE_DYNAMIC, AGX_D11_BIND_CB, 256);
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(r.cur->kind, AGX_D11_ID_SUB);
    home = r.cur->chunk;
    agx_d11_flush(&x.ctx, AGX_D11_FR_FLUSH);                             /* (empty: releases the allocation's own list use) */
    gpu_use(&x, r.cur, AGX_D11_A_GR);                                    /* a later list reads it ... */
    agx_d11_flush(&x.ctx, AGX_D11_FR_FLUSH);                             /* ... and is flushed with a fence that is NOT complete */
    CHECK(r.cur->busy_fence != 0 && !agx_d11_fence_done(&x.d, r.cur->busy_fence));
    id = r.cur;
    agx_d11_res_destroy(&x.d, &r);                                       /* destroyed in a third list: retire + drain */
    CHECK_EQ(home->live, 1);                                             /* not given back: the GPU still reads it */
    CHECK(x.d.retire_head == id);
    agx_kmt_fake_set_completed(x.k, 1000);
    agx_d11_dev_retire_drain(&x.d);
    CHECK_EQ(home->live, 0);                                             /* given back once the fence passed */
    fx_close(&x);
}

/* 146: every CPU-visible identity is readable by generator v1 (texquad: the texture upload of an immutable texture at its own allocation), unregistered at destroy, past the old 32 */
TEST(cpu_visible_textures_staging_and_chunks_are_registered_with_the_generator)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r[48], st, vb;
    uint8_t buf[64];
    agx_gen1 *g;

    g_with_pack = 1;
    fx_open(&x);
    g_with_pack = 0;
    g = agx_front_gen1(x.front);
    if (!g) {
        agx_skip("generator v1 absent");
        fx_close(&x);
        return;
    }
    for (int i = 0; i < 48; i++) {                           /* more than the old 32 registrations */
        mk_tex(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, 4, 4);
        CHECK_EQ(agx_d11_res_create(&x.d, &r[i], &c), 0);
    }
    for (int i = 0; i < 48; i++) {
        CHECK(!r[i].cur->gpu_only);
        CHECK_EQ(agx_gen1_read(g, r[i].cur->va, sizeof buf, buf), 0);
    }
    mk_tex(&c, AGX_D11_USAGE_STAGING, 0, 8, 8);
    CHECK_EQ(agx_d11_res_create(&x.d, &st, &c), 0);
    CHECK_EQ(agx_gen1_read(g, st.cur->va, sizeof buf, buf), 0);
    mk_buf(&c, AGX_D11_USAGE_DYNAMIC, AGX_D11_BIND_VB, 256);
    CHECK_EQ(agx_d11_res_create(&x.d, &vb, &c), 0);
    CHECK_EQ(agx_gen1_read(g, vb.cur->va, 64, buf), 0);      /* a SUB identity: inside its registered chunk */
    {
        const uint64_t va0 = r[0].cur->va;

        agx_d11_res_destroy(&x.d, &r[0]);
        agx_d11_flush(&x.ctx, AGX_D11_FR_FLUSH);
        agx_kmt_fake_set_completed(x.k, 1000);
        agx_d11_dev_retire_drain(&x.d);
        CHECK(agx_gen1_read(g, va0, sizeof buf, buf) != 0);  /* unregistered with the retire */
    }
    for (int i = 1; i < 48; i++)
        agx_d11_res_destroy(&x.d, &r[i]);
    agx_d11_res_destroy(&x.d, &st);
    agx_d11_res_destroy(&x.d, &vb);
    fx_close(&x);
}

/* 147: a scene chain in one device (the 146 hardware run: depth failed in the chain, passed alone).  Scene 1 leaves a render target at the layout VA (the runtime still holds it: it is
 * bound); scene 2 makes a new target, which the ladder puts in the swapchain window, and a depth plane.  Binding the pair must give the generator what its rt-placement rule wants:
 * the target at AGX_GEN1_RT_VA, the plane right behind it, the old target moved away with its bytes. */
static void mk_rt(agx_d11_create *c, uint32_t bind, uint32_t fmt)
{
    mk_tex(c, AGX_D11_USAGE_DEFAULT, bind, 64, 64);
    c->dxgi_format = fmt;
}

static agx_d11_view *mk_view(agx_d11_res *r, uint32_t kind)
{
    agx_d11_view *v = (agx_d11_view *)calloc(1, sizeof *v);
    agx_d11_view_desc d;

    memset(&d, 0, sizeof d);
    d.kind = kind;
    d.nmips = 1;
    agx_d11_view_init(v, r, &d);
    return v;
}

TEST(d3d11_scene_chain_places_target_with_depth_at_the_layout_va)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a, b, z;
    agx_d11_view *vb_, *vz;
    agx_gen1_rtsize rs;
    uint8_t *pa;
    uint64_t a_old_va;

    fx_open(&x);
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);           /* scene 1: the layout VA */
    CHECK_EQ(a.cur->va, AGX_GEN1_RT_VA);
    a_old_va = a.cur->va;
    pa = (uint8_t *)agx_kmt_fake_mem(x.k, a.cur->alloc.handle);
    pa[0] = 0x5a; pa[a.cur->size - 1] = 0xa5;                /* "rendered" bytes the move must carry */
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &b, &c), 0);           /* scene 2: layout VA is taken */
    CHECK(b.cur->va != AGX_GEN1_RT_VA);
    mk_rt(&c, AGX_D11_BIND_DS, 40);
    CHECK_EQ(agx_d11_res_create(&x.d, &z, &c), 0);
    CHECK_EQ(agx_gen1_depth_size(64, 64, &rs), 0);
    CHECK_EQ(z.cur->va, agx_gen1_depth_va(rs.alloc));
    vb_ = mk_view(&b, AGX_D11_VK_RTV);
    vz = mk_view(&z, AGX_D11_VK_DSV);
    agx_d11_set_rts(&x.ctx, 1, &vb_, vz);
    CHECK_EQ(b.cur->va, AGX_GEN1_RT_VA);                     /* the rt-placement rule */
    CHECK_EQ(z.cur->va, agx_gen1_depth_va(rs.alloc));
    CHECK(a.cur->va != a_old_va);                            /* the old target went elsewhere ... */
    CHECK_EQ(a.cur->owner, &a);
    pa = (uint8_t *)agx_kmt_fake_mem(x.k, a.cur->alloc.handle);
    CHECK_EQ(pa[0], 0x5a);                                   /* ... with its bytes */
    CHECK_EQ(pa[a.cur->size - 1], 0xa5);
    CHECK_EQ(x.d.nplaced_moves, 2);                          /* old target away, new target onto the layout VA */
    CHECK_EQ(g_nerr, 0);
    free(vb_);
    free(vz);
    agx_d11_res_destroy(&x.d, &a);
    agx_d11_res_destroy(&x.d, &b);
    agx_d11_res_destroy(&x.d, &z);
    fx_close(&x);
}

/* 149: the 148 chain wall.  The depth scene clears its new target and plane (ClearRenderTargetView + ClearDepthStencilView, two clear-only passes: another target set is still bound)
 * and only then binds the pair, which moves it.  The clears must not be flushed as passes of their own on the old identities (the depth-only one has no generator class); they come back
 * as clear-only passes on the moved identities, last in the open list, for the first draw's pass to fold. */
TEST(d3d11_clears_before_a_placement_follow_the_moved_pair)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a, b, z;
    agx_d11_view *va_, *vb_, *vz;
    agx_gen1_rtsize rs;
    const float rgba[4] = {0.1f, 0.1f, 0.1f, 1.0f};
    uint32_t n, p, rt_at_new = 0, ds_at_new = 0, old_va_passes = 0;
    uint64_t b_old, z_va;

    fx_open(&x);
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);           /* scene 1 holds the layout VA and stays bound */
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &b, &c), 0);
    mk_rt(&c, AGX_D11_BIND_DS, 40);
    CHECK_EQ(agx_d11_res_create(&x.d, &z, &c), 0);
    CHECK_EQ(agx_gen1_depth_size(64, 64, &rs), 0);
    z_va = z.cur->va;
    b_old = b.cur->va;
    CHECK(b_old != AGX_GEN1_RT_VA);
    va_ = mk_view(&a, AGX_D11_VK_RTV);
    vb_ = mk_view(&b, AGX_D11_VK_RTV);
    vz = mk_view(&z, AGX_D11_VK_DSV);
    agx_d11_set_rts(&x.ctx, 1, &va_, NULL);
    agx_d11_clear_rtv(&x.ctx, agx_d11_view_ident(vb_), agx_d11_view_target(vb_), rgba);
    agx_d11_clear_dsv(&x.ctx, agx_d11_view_ident(vz), agx_d11_view_target(vz), AGX_CLEAR_DEPTH, 1.0f, 0);
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 2);          /* two clear-only passes, the depth one without a colour target */
    agx_d11_set_rts(&x.ctx, 1, &vb_, vz);
    CHECK_EQ(b.cur->va, AGX_GEN1_RT_VA);
    CHECK_EQ(z.cur->va, z_va);
    n = agx_cl_pass_count(&x.ctx.list.cl);
    for (p = 0; p < n; p++) {
        agx_ir_pass ip;

        CHECK_EQ(agx_cl_get_pass(&x.ctx.list.cl, p, &ip), 0);
        CHECK_EQ(ip.draw_count, 0);
        if (ip.ex.num_rt == 1 && ip.ex.rt[0].gpu_va == AGX_GEN1_RT_VA && ip.ex.rt_load[0] == AGX_LOAD_CLEAR && ip.ex.rt_clear[0][0] == 0.1f)
            rt_at_new++;
        if (ip.ex.has_dsv && ip.ex.dsv.gpu_va == z.cur->va && ip.ex.depth_load == AGX_LOAD_CLEAR && ip.ex.depth_clear == 1.0f)
            ds_at_new++;
        if (ip.ex.num_rt == 1 && ip.ex.rt[0].gpu_va == b_old)
            old_va_passes++;
    }
    CHECK_EQ(rt_at_new, 1);
    CHECK_EQ(ds_at_new, 1);
    CHECK_EQ(old_va_passes, 0);                              /* nothing left on the old identity */
    CHECK_EQ(g_nerr, 0);
    free(va_);
    free(vb_);
    free(vz);
    agx_d11_res_destroy(&x.d, &a);
    agx_d11_res_destroy(&x.d, &b);
    agx_d11_res_destroy(&x.d, &z);
    fx_close(&x);
}

/* 149: agx_cl_take_tail_clears takes only the tail's clear-only passes of the pair, keeps a pass of another target in place, and nothing from an open pass */
TEST(cl_take_tail_clears_takes_only_the_pairs_tail_clears)
{
    agx_cl cl;
    agx_target t1, t2, d1;
    agx_cl_tail_clears tc;
    const float red[4] = {1, 0, 0, 1}, blue[4] = {0, 0, 1, 1};

    memset(&t1, 0, sizeof t1);
    t1.gpu_va = 0x10000080000ull; t1.width = t1.height = 64; t1.pitch_bytes = 256; t1.dxgi_format = 28; t1.resource_id = 1;
    t2 = t1; t2.gpu_va = 0x10000100000ull; t2.resource_id = 2;
    d1 = t1; d1.gpu_va = 0x10000200000ull; d1.dxgi_format = 40; d1.resource_id = 3;
    agx_cl_init(&cl);
    agx_cl_set_render_targets(&cl, 1, &t2, NULL);
    agx_cl_clear_rtv(&cl, &t2, blue);                        /* the bound target: an open pass ... */
    CHECK_EQ(agx_cl_take_tail_clears(&cl, &t2, NULL, &tc), 0);   /* ... is not taken */
    agx_cl_clear_rtv(&cl, &t1, red);                         /* closes it; t1's own pass */
    agx_cl_clear_dsv(&cl, &d1, AGX_CLEAR_DEPTH | AGX_CLEAR_STENCIL, 0.5f, 7);
    CHECK_EQ(agx_cl_pass_count(&cl), 3);
    CHECK_EQ(agx_cl_take_tail_clears(&cl, &t1, &d1, &tc), 2);
    CHECK_EQ(agx_cl_pass_count(&cl), 1);                     /* t2's clear stays */
    CHECK_EQ(tc.rt, 1);
    CHECK(tc.rgba[0] == 1.0f && tc.rgba[2] == 0.0f);
    CHECK_EQ(tc.ds_flags, AGX_CLEAR_DEPTH | AGX_CLEAR_STENCIL);
    CHECK(tc.depth == 0.5f);
    CHECK_EQ(tc.stencil, 7);
    CHECK_EQ(agx_cl_take_tail_clears(&cl, &t1, &d1, &tc), 0);
    agx_cl_free(&cl);
}

/* 152: ClearView (D3D11.1) and ClearUnorderedAccessView*.  Run 151: the generated stub removed DWM's device 170 times a second.  A render target with no rectangle (or one covering it) is the GPU
 * clear pass; partial rectangles are a CPU fill op of the list (no pass); empty / null / depth views are accepted without a device error. */
TEST(clearview_clears_the_render_target_whole_or_in_rectangles)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a;
    agx_d11_view *va_, *vz;
    const float red[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
    agx_rect part = { 8, 8, 24, 24 }, whole = { -4, 0, 64, 70 }, two[2] = { { 0, 0, 4, 4 }, { 10, 10, 20, 20 } };
    uint32_t passes, ops, errs;

    fx_open(&x);
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    va_ = mk_view(&a, AGX_D11_VK_RTV);
    CHECK_EQ(agx_d11_clear_view(&x.ctx, va_, red, NULL, 0), 0);               /* no rectangle: the whole view */
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 1);
    passes = agx_cl_pass_count(&x.ctx.list.cl);
    ops = x.ctx.list.cl.count;
    CHECK_EQ(agx_d11_clear_view(&x.ctx, va_, red, &whole, 1), 0);             /* a rectangle that covers it: the same GPU clear */
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), passes);                      /* it joins the open clear pass of the same target (the last colour wins) */
    agx_d11_flush(&x.ctx, AGX_D11_FR_DESTROY);
    errs = x.ctx.flist_errors;
    passes = agx_cl_pass_count(&x.ctx.list.cl);
    CHECK_EQ(agx_d11_clear_view(&x.ctx, va_, red, &part, 1), 0);              /* partial: a CPU op, no pass */
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), passes);
    CHECK(x.ctx.list.cl.count > 0);
    CHECK_EQ(agx_d11_clear_view(&x.ctx, va_, red, two, 2), 0);
    agx_d11_flush(&x.ctx, AGX_D11_FR_DESTROY);
    CHECK_EQ(x.ctx.flist_errors, errs);                                       /* the CPU fills executed without a list error (the whole-view clear-only pass has no generator in this fixture) */
    (void)ops;
    vz = mk_view(&a, AGX_D11_VK_DSV);
    CHECK_EQ(agx_d11_clear_view(&x.ctx, vz, red, NULL, 0), 0);                /* a depth view: accepted, nothing cleared */
    CHECK_EQ(agx_d11_clear_view(&x.ctx, NULL, red, NULL, 0), 0);              /* null */
    CHECK_EQ(g_nerr, 0);
    free(vz);
    free(va_);
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
}

/* P9HANG round 19: dwm's shared 1024x1024 BGRA8 target is GPU-only (VidMm rule 0x33bb); its ClearUnorderedAccessView was a CPU clear that could not lock it (class 3, dwm rebuilt its device).
 * A GPU-only level 0 is now the GPU clear pass of ClearRenderTargetView: a pass, no CPU op; Uint on an 8-bit UNORM format too. */
TEST(clear_uav_of_a_gpu_only_texture_is_a_gpu_clear_pass)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a;
    agx_d11_view *vu;
    const float f[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    const uint32_t u[4] = { 0, 0, 0, 255 };

    fx_open(&x);
    mk_rt(&c, AGX_D11_BIND_UAV | AGX_D11_BIND_SRV | AGX_D11_BIND_RT, 87);
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    a.cur->gpu_only = 1;
    vu = mk_view(&a, AGX_D11_VK_UAV);
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 0);
    CHECK_EQ(agx_d11_clear_uav(&x.ctx, vu, 1, NULL, f), 0);
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 1);                           /* the clear pass, as ClearRenderTargetView */
    CHECK_EQ(agx_d11_clear_uav(&x.ctx, vu, 0, u, NULL), 0);
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 1);                           /* joins the open clear pass of the same target */
    a.cur->gpu_only = 0;
    agx_d11_flush(&x.ctx, AGX_D11_FR_DESTROY);
    CHECK_EQ(g_nerr, 0);
    free(vu);
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
}

static uint32_t ops_of(const fx *x, uint32_t kind)
{
    uint32_t n = 0;

    for (uint32_t i = 0; i < x->ctx.list.cl.count; i++)
        n += x->ctx.list.cl.ops[i].kind == kind;
    return n;
}

/* P9HANG round 20: a GPU-only target has no CPU view, so a CPU op on it fails the whole list (168: dwm's ClearView of its shared 1024x1024 UAV, 54 class-3 lists; explorer's 1x1 upload into a shared
 * 32x32 target, 12).  The ClearView rectangles and the upload are copy passes from a staging area (a pass each, no CPU op); with no copy-pass form they are dropped, never a CPU op. */
TEST(clear_view_and_upload_of_a_gpu_only_texture_are_copy_passes_not_cpu_ops)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a;
    agx_d11_view *vu;
    const float f[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
    const agx_rect r = { 4, 8, 20, 24 };
    const uint32_t px = 0xff00ff00u;
    agx_d11_box box = { 1, 2, 0, 2, 3, 1 };
    uint32_t passes;

    fx_open(&x);
    mk_rt(&c, AGX_D11_BIND_UAV | AGX_D11_BIND_SRV | AGX_D11_BIND_RT, 87);
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    a.cur->gpu_only = 1;
    vu = mk_view(&a, AGX_D11_VK_UAV);
    agx_front_blit_pso_test_set(x.front, 87, 77);                             /* the copy pipeline of BGRA8 (no compiler in the host build) */
    CHECK_EQ(agx_d11_clear_view(&x.ctx, vu, f, &r, 1), 0);
    passes = agx_cl_pass_count(&x.ctx.list.cl);
    CHECK_EQ(passes, 1);                                                      /* one copy pass over the rectangle */
    CHECK_EQ(ops_of(&x, AGX_OP_UAV_CLEAR), 0);
    CHECK_EQ(agx_d11_clear_view(&x.ctx, vu, f, NULL, 0), 0);                  /* the whole level */
    CHECK(agx_cl_pass_count(&x.ctx.list.cl) > passes);
    CHECK_EQ(ops_of(&x, AGX_OP_UAV_CLEAR), 0);
    passes = agx_cl_pass_count(&x.ctx.list.cl);
    CHECK_EQ(agx_d11_update(&x.d, &a, 0, &box, &px, 16, 16, 0), 0);           /* explorer's 1x1 at (1, 2) */
    CHECK(agx_cl_pass_count(&x.ctx.list.cl) > passes);
    CHECK_EQ(ops_of(&x, AGX_OP_COPY_TEXTURE), 0);
    vu->d.format = 2;                                                         /* RGBA32F: no copy pipeline set: dropped, no CPU op, no list error */
    CHECK_EQ(agx_d11_clear_view(&x.ctx, vu, f, &r, 1), 0);
    CHECK_EQ(ops_of(&x, AGX_OP_UAV_CLEAR), 0);
    CHECK_EQ(x.ctx.list.cl.error, 0);                                         /* recorded cleanly (the fake pipeline 77 does not execute: no flush check here) */
    a.cur->gpu_only = 0;
    free(vu);
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
}

TEST(clear_uav_float_and_uint_record_a_cpu_clear_and_refuse_unknown_formats_quietly)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a;
    agx_d11_view *vu;
    const float f[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    const uint32_t u[4] = { 1, 2, 3, 4 };
    uint32_t before;

    fx_open(&x);
    mk_rt(&c, AGX_D11_BIND_UAV | AGX_D11_BIND_SRV, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    vu = mk_view(&a, AGX_D11_VK_UAV);
    before = x.ctx.list.cl.count;
    CHECK_EQ(agx_d11_clear_uav(&x.ctx, vu, 1, NULL, f), 0);
    CHECK(x.ctx.list.cl.count > before);
    CHECK_EQ(agx_d11_clear_uav(&x.ctx, vu, 0, u, NULL), 0);                   /* Uint on a UNORM format packs the integers as raw channel values */
    CHECK_EQ(agx_d11_clear_view(&x.ctx, vu, f, NULL, 0), 0);
    vu->d.format = 71;                                                        /* BC1_UNORM is not a clear format: refused, logged, no device error */
    CHECK_EQ(agx_d11_clear_uav(&x.ctx, vu, 1, NULL, f), -1);
    agx_d11_flush(&x.ctx, AGX_D11_FR_DESTROY);
    CHECK_EQ(x.ctx.flist_errors, 0);
    CHECK_EQ(g_nerr, 0);
    free(vu);
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
}

/* MISC170 (169 notepad: 188 class-3 lists): CopyResource of a GPU-only texture into a STAGING texture is a copy pass into the staging rows as a LinearRT target, not a CPU readback */
TEST(readback_of_a_gpu_only_texture_is_a_copy_pass_into_the_staging_rows)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a, s;
    uint32_t lp = 0;
    uint64_t la = 0;

    fx_open(&x);
    mk_rt(&c, AGX_D11_BIND_SRV | AGX_D11_BIND_RT, 87);
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    a.cur->gpu_only = 1;
    mk_tex(&c, AGX_D11_USAGE_STAGING, 0, 64, 64);
    CHECK_EQ(agx_d11_res_create(&x.d, &s, &c), 0);
    CHECK_EQ(agx_gen1_linrt_size(agx_gen1_rt_format(87), 64, 64, &lp, &la), 0);
    CHECK_EQ(s.cur->pitch, lp);
    CHECK(s.cur->size >= la);                                                  /* STAGING rows have the LinearRT room */
    agx_front_blit_pso_test_set(x.front, 87, 77);
    CHECK_EQ(agx_d11_copy(&x.ctx, s.cur, a.cur, NULL), 0);
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 1);                            /* one copy pass */
    CHECK_EQ(ops_of(&x, AGX_OP_COPY_RESOURCE), 0);
    CHECK_EQ(ops_of(&x, AGX_OP_COPY_READBACK), 0);
    CHECK_EQ(x.ctx.list.cl.error, 0);
    a.cur->gpu_only = 0;
    agx_d11_res_destroy(&x.d, &s);
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
}

/* BBDSV RBSRGB: Diligent reads a GPU-only UNORM back buffer into a STAGING texture of the sRGB twin (CopyResource between members of one typeless family = raw bytes): a copy pass whose store is the
 * UNORM twin (no second sRGB encode), no CPU readback of the unregistered source.  Bit clear: the old path (copy op).  A different family and a block format stay on the old path */
static void bbdsv_case(uint32_t sf, uint32_t df, int expect_blit)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a, s;
    const uint64_t was = agx_gg_bits();

    agx_gg_set(AGX_GG_DEFAULT);   /* GGRETIRE7: RBSRGB is unconditional (the bit-clear old path is gone) */
    fx_open(&x);
    mk_rt(&c, AGX_D11_BIND_SRV | AGX_D11_BIND_RT, sf);
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    a.cur->gpu_only = 1;
    mk_tex(&c, AGX_D11_USAGE_STAGING, 0, 64, 64);
    c.dxgi_format = df;
    CHECK_EQ(agx_d11_res_create(&x.d, &s, &c), 0);
    agx_front_blit_pso_test_set(x.front, sf, 77);
    CHECK_EQ(agx_d11_copy(&x.ctx, s.cur, a.cur, NULL), 0);
    if (expect_blit) {
        CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 1);
        CHECK_EQ(ops_of(&x, AGX_OP_COPY_RESOURCE), 0);
        CHECK_EQ(ops_of(&x, AGX_OP_COPY_READBACK), 0);
        CHECK_EQ(x.ctx.list.cl.pex[0].rt[0].dxgi_format, sf);                  /* the store is the UNORM twin */
        CHECK_EQ(x.ctx.list.cl.pex[0].rt[0].format, agx_gen1_rt_abi(agx_gen1_rt_format(sf)));
    } else {
        CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 0);
        CHECK(ops_of(&x, AGX_OP_COPY_RESOURCE) + ops_of(&x, AGX_OP_COPY_READBACK) >= 1);
    }
    a.cur->gpu_only = 0;
    agx_d11_res_destroy(&x.d, &s);
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
    agx_gg_set(was);
}

TEST(rbsrgb_gpu_only_unorm_to_srgb_staging_is_a_unorm_store_copy_pass)
{
    bbdsv_case(28, 29, 1);
    bbdsv_case(87, 91, 1);
    bbdsv_case(28, 24, 0);       /* another family (RGB10A2) stays on the old path */
}

/* MISC170 (169: 26 refusals in five XAML processes, each a device error): Map WRITE_DISCARD of a colour DYNAMIC texture is served; a block format is still refused */
TEST(map_discard_of_a_colour_dynamic_texture_is_served)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    agx_d11_mapped m;

    fx_open(&x);
    mk_tex(&c, AGX_D11_USAGE_DYNAMIC, AGX_D11_BIND_SRV, 120, 30);
    c.dxgi_format = 28;                                                        /* R8G8B8A8_UNORM, XAML's 120x30 */
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(agx_d11_map(&x.d, &r, 0, AGX_D11_MAP_WRITE_DISCARD, 0, &m), 0);
    CHECK(m.data != NULL);
    CHECK(m.row_pitch >= 120u * 4u);
    memset(m.data, 0x5a, (size_t)m.row_pitch * 30u);
    CHECK_EQ(agx_d11_unmap(&x.d, &r, 0), 0);
    CHECK_EQ(agx_d11_map(&x.d, &r, 1, AGX_D11_MAP_WRITE_DISCARD, 0, &m), AGX_D11_E_INVALIDARG);   /* subresource 1: still refused */
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

/* P9HANG round 21a: the text paths.  Every D2D / XAML process of 169 created a shared 32x32 A8_UNORM RT + SRV (+ UAV) surface (DComp's glyph mask) and the create was refused
 * (0x8007000e).  A8 is now the r8 storage: it is created, its clear stores the colour's alpha in the one channel, and the compiler key names AGX3_RTF_A8_UNORM (15) with an
 * all-or-nothing write mask (D3D's alpha bit). */
TEST(a8_unorm_surface_is_created_and_cleared_with_its_alpha)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a;
    agx_d11_view *v;
    const float col[4] = { 0.1f, 0.2f, 0.3f, 0.75f };
    const agx_cl *cl;

    fx_open(&x);
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV | AGX_D11_BIND_UAV, 65);
    c.width = c.height = 32;
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    v = mk_view(&a, AGX_D11_VK_RTV);
    CHECK(agx_d11_view_target(v) != NULL);
    CHECK_EQ(agx_d11_view_target(v)->format, AGX_FMT_R8_UNORM);
    CHECK_EQ(agx_d11_clear_view(&x.ctx, v, col, NULL, 0), 0);
    cl = &x.ctx.list.cl;
    CHECK_EQ(agx_cl_pass_count(cl), 1);
    CHECK(cl->ops[cl->begin_op].u.begin.clear_rgba[0] == 0.75f);              /* the one stored channel holds alpha */
    CHECK_EQ(g_nerr, 0);
    agx_d11_flush(&x.ctx, AGX_D11_FR_DESTROY);
    free(v);
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
    {
        agx_rtc_pso p;
        agx_rtc_key k;
        char why[200];

        memset(&p, 0, sizeof p);
        p.num_rt = 1;
        p.rtv_format[0] = 65;
        p.write_mask = 15;
        CHECK_EQ(agx_rtc_ps_key(&p, &k, why, sizeof why), 0);
        CHECK_EQ(k.rt_format[0], 15u);
        CHECK_EQ(k.write_mask, 0u);                                             /* full */
        p.write_mask = 8;                                                       /* alpha only = the whole A8 channel */
        CHECK_EQ(agx_rtc_ps_key(&p, &k, why, sizeof why), 0);
        CHECK_EQ(k.write_mask, 0u);
        p.write_mask = 7;                                                       /* r g b on A8: nothing of its channel: refused with a reason */
        CHECK(agx_rtc_ps_key(&p, &k, why, sizeof why) != 0);
    }
    {
        const agx_gen1_texfmt *tf = agx_gen1_tex_format(65);                    /* sampled as (0, 0, 0, R) */
        CHECK(tf != NULL);
        CHECK_EQ(tf->bpp, 1u);
        CHECK_EQ(tf->swz[0], AGX3_SWIZZLE3_ZERO);
        CHECK_EQ(tf->swz[3], AGX3_SWIZZLE3_R);
    }
}

/* P9HANG round 21a: a typed buffer SRV (Buffer<uint> of D2D's glyph pixel shaders 09cb4306 / f52365b3 / f092f273) is a linear 2-D texture 4096 texels a row (the compiler loads texel i
 * at (i & 4095, i >> 12)); raw views and formats without a sampled row stay unusable */
TEST(typed_buffer_srv_is_a_linear_texture_4096_texels_wide)
{
    fx x;
    agx_d11_create c;
    agx_d11_res b;
    agx_d11_view *v;
    agx_d11_view_desc d;
    const agx_srv *s;

    fx_open(&x);
    mk_buf(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, 40000);
    CHECK_EQ(agx_d11_res_create(&x.d, &b, &c), 0);
    v = (agx_d11_view *)calloc(1, sizeof *v);
    memset(&d, 0, sizeof d);
    d.kind = AGX_D11_VK_SRV; d.format = 42; d.nmips = 1; d.is_buffer = 1; d.first_elem = 16; d.num_elem = 5000; d.elem_bytes = 4;   /* R32_UINT */
    agx_d11_view_init(v, &b, &d);
    s = agx_d11_view_srv(v);
    CHECK(s != NULL);
    CHECK_EQ(s->width, 4096u);
    CHECK_EQ(s->height, 2u);
    CHECK_EQ(s->pitch_bytes, 4096u * 4u);
    CHECK_EQ(s->view_format, 42u);
    CHECK_EQ(s->layout, AGX_LAYOUT_LINEAR);
    CHECK(s->gpu_va == agx_d11_view_ident(v)->va + 64u);
    d.num_elem = 100;                                                           /* one row: as wide as the view */
    agx_d11_view_init(v, &b, &d);
    s = agx_d11_view_srv(v);
    CHECK(s != NULL);
    CHECK_EQ(s->width, 100u);
    CHECK_EQ(s->height, 1u);
    CHECK_EQ(s->pitch_bytes, 400u);
    d.format = 62;                                                              /* round 26: D2D's R8_UINT glyph view: 1-byte texels, whatever element size the DDI guessed (it said 4) */
    d.elem_bytes = 4; d.num_elem = 40000; d.first_elem = 0;
    agx_d11_view_init(v, &b, &d);
    s = agx_d11_view_srv(v);
    CHECK(s != NULL);
    CHECK_EQ(s->width, 4096u);
    CHECK_EQ(s->height, 10u);
    CHECK_EQ(s->pitch_bytes, 4096u);
    d.format = 59; d.num_elem = 20000;                                           /* R16_SINT, 2-byte texels */
    agx_d11_view_init(v, &b, &d);
    s = agx_d11_view_srv(v);
    CHECK(s != NULL);
    CHECK_EQ(s->pitch_bytes, 8192u);
    d.format = 62; d.num_elem = 10;                                             /* one row of 10 bytes: the pitch is whole 16-byte units */
    agx_d11_view_init(v, &b, &d);
    s = agx_d11_view_srv(v);
    CHECK(s != NULL);
    CHECK_EQ(s->pitch_bytes, 16u);
    d.format = 16; d.num_elem = 100;                                            /* round 28: R32G32_FLOAT (D2D's fourth glyph view), 8-byte texels, code 0x18c */
    agx_d11_view_init(v, &b, &d);
    s = agx_d11_view_srv(v);
    CHECK(s != NULL);
    CHECK_EQ(s->width, 100u);
    CHECK_EQ(s->pitch_bytes, 800u);
    CHECK_EQ(agx_gen1_tex_format(16)->hi, 1u);
    CHECK_EQ(agx_gen1_tex_format(16)->lo, 0x8cu);
    d.num_elem = 5000;                                                          /* two rows of 4096 x 8 bytes */
    agx_d11_view_init(v, &b, &d);
    s = agx_d11_view_srv(v);
    CHECK(s != NULL);
    CHECK_EQ(s->height, 2u);
    CHECK_EQ(s->pitch_bytes, 4096u * 8u);
    d.num_elem = 9000;                                                          /* 72000 bytes: past the buffer */
    agx_d11_view_init(v, &b, &d);
    s = agx_d11_view_srv(v);
    CHECK(s == NULL || s->gpu_va == 0);
    d.first_elem = 16;
    d.format = 42; d.elem_bytes = 4; d.num_elem = 20000;                         /* past the buffer (40000 bytes): unusable */
    agx_d11_view_init(v, &b, &d);
    s = agx_d11_view_srv(v);
    CHECK(s == NULL || s->gpu_va == 0);
    free(v);
    agx_d11_res_destroy(&x.d, &b);
    fx_close(&x);
}

/* OPENPITCH (CYANPROBE2 bug A): a compressed shared target carries pitch 0 in its private data; the opener's identity gets width * bpp (the validator's E_TARGET floor; OPENPITCH, unconditional since GGRETIRE7) */
TEST(opened_compressed_shared_target_pitch_openpitch)
{
    fx x, y;
    agx_d11_create c;
    agx_d11_res r, o2;
    agx_alloc_priv priv;

    fx_open(&x);
    fx_open(&y);
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 87);
    c.width = c.height = 32;
    c.misc = AGX_D11_MISC_SHARED;
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(r.cur->layout, AGX_LAYOUT_COMPRESSED);
    CHECK_EQ(agx_kmt_fake_alloc_priv(r.cur->alloc.handle, &priv), 0);
    CHECK_EQ(agx_d11_res_open(&y.d, &o2, (void *)(uintptr_t)0x3001, &priv, sizeof priv, r.cur->alloc.handle), 0);
    CHECK_EQ(o2.cur->pitch, 128u);                                              /* 32 * 4: the creator's 128 */
    agx_d11_res_destroy(&y.d, &o2);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&y);
    fx_close(&x);
}

/* RIBBON5 (AGX_GG_SHAREDPLAIN): a shared GPU-only colour target is stored plain twiddled (nocomp) by its creator, the pre-fill tag byte of its private data says so, and the opener's identity is plain too
 * (the writer's compressed tag plane was not seen right by a second process: tile-aligned garbage in the ribbon's hover frames).  Bit clear: compressed, the format's own tag byte, an opener compressed. */
TEST(shared_gpu_only_colour_target_is_plain_with_sharedplain)
{
    fx x, y;
    agx_d11_create c;
    agx_d11_res r, o, r0, o0, o1;
    agx_alloc_priv priv, priv0;
    const uint64_t was = agx_gg_bits();

    fx_open(&x);
    fx_open(&y);
    agx_kmt_fake_vidmm_shared(x.k, 1);                                            /* VidMm refuses the CPU-visible shared target: the GPU-only retry */
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 87);
    c.width = c.height = 64;
    c.misc = AGX_D11_MISC_SHARED;
    agx_gg_set(was & ~AGX_GG_SHAREDPLAIN);
    CHECK_EQ(agx_d11_res_create(&x.d, &r0, &c), 0);
    CHECK_EQ(r0.cur->gpu_only, 1);
    CHECK_EQ(r0.cur->nocomp, 0);
    CHECK_EQ(agx_kmt_fake_alloc_priv(r0.cur->alloc.handle, &priv0), 0);
    CHECK(AGX_PREFILL_TAG(priv0.prefill) != AGX_PREFILL_PLAIN_TAG);
    CHECK_EQ(agx_d11_res_open(&y.d, &o0, (void *)(uintptr_t)0x3100, &priv0, sizeof priv0, r0.cur->alloc.handle), 0);
    CHECK_EQ(o0.cur->nocomp, 0);
    agx_gg_set(was | AGX_GG_SHAREDPLAIN);
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(r.cur->layout, AGX_LAYOUT_COMPRESSED);                              /* same allocation, same layout id */
    CHECK_EQ(r.cur->gpu_only, 1);
    CHECK_EQ(r.cur->nocomp, 1);
    CHECK_EQ(agx_front_nocomp_get(x.d.front, r.cur->id), 1);
    CHECK_EQ(agx_kmt_fake_alloc_priv(r.cur->alloc.handle, &priv), 0);
    CHECK_EQ(AGX_PREFILL_TAG(priv.prefill), AGX_PREFILL_PLAIN_TAG);
    CHECK_EQ(AGX_PREFILL_DATA_BYTES(priv.prefill), AGX_PREFILL_DATA_BYTES(priv0.prefill));   /* sizes unchanged */
    CHECK_EQ(AGX_PREFILL_TAG_BYTES(priv.prefill), AGX_PREFILL_TAG_BYTES(priv0.prefill));
    CHECK_EQ(agx_d11_res_open(&y.d, &o, (void *)(uintptr_t)0x3101, &priv, sizeof priv, r.cur->alloc.handle), 0);
    CHECK_EQ(o.cur->nocomp, 1);
    CHECK_EQ(agx_front_nocomp_get(y.d.front, o.cur->id), 1);
    agx_gg_set(was & ~AGX_GG_SHAREDPLAIN);                                       /* bit clear in the opener: it reads the compressed form as before */
    CHECK_EQ(agx_d11_res_open(&y.d, &o1, (void *)(uintptr_t)0x3102, &priv, sizeof priv, r.cur->alloc.handle), 0);
    CHECK_EQ(o1.cur->nocomp, 0);
    agx_gg_set(was);
    agx_d11_res_destroy(&y.d, &o1);
    agx_d11_res_destroy(&y.d, &o0);
    agx_d11_res_destroy(&y.d, &o);
    agx_d11_res_destroy(&x.d, &r);
    agx_d11_res_destroy(&x.d, &r0);
    fx_close(&y);
    fx_close(&x);
}

/* P9HANG round 22 (170: dwm 945 class-1 lists "a rendered target is sampled in its own format"): a shared A8_UNORM surface opened in another process decodes as R8_UNORM (the private data
 * carries the r8 storage); the A8 view of the opener (and an A8 copy partner) names it A8, so the view samples in the resource's own format.  A plain R8 view leaves it R8. */
TEST(opened_a8_surface_takes_the_a8_format_of_its_view)
{
    fx x, y;
    agx_d11_create c;
    agx_d11_res r, o, o2;
    agx_alloc_priv priv;
    agx_d11_view *v;
    agx_d11_view_desc d;
    const agx_srv *s;

    fx_open(&x);
    fx_open(&y);
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV | AGX_D11_BIND_PRESENT, 65);
    c.width = c.height = 32;
    c.misc = AGX_D11_MISC_SHARED;
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(r.cur->layout, AGX_LAYOUT_COMPRESSED);
    CHECK_EQ(agx_kmt_fake_alloc_priv(r.cur->alloc.handle, &priv), 0);
    CHECK_EQ(agx_d11_res_open(&y.d, &o, (void *)(uintptr_t)0x3000, &priv, sizeof priv, r.cur->alloc.handle), 0);
    CHECK_EQ(o.dxgi_format, 61u);                                               /* the storage decodes as R8_UNORM */
    v = (agx_d11_view *)calloc(1, sizeof *v);
    memset(&d, 0, sizeof d);
    d.kind = AGX_D11_VK_SRV; d.format = 65; d.nmips = 1;
    agx_d11_view_init(v, &o, &d);
    CHECK_EQ(o.dxgi_format, 65u);
    CHECK_EQ(o.cur->dxgi_format, 65u);
    s = agx_d11_view_srv(v);
    CHECK(s != NULL);
    CHECK_EQ(s->dxgi_format, 65u);
    CHECK_EQ(s->view_format, 65u);                                              /* own format: check_rendered accepts it */
    CHECK_EQ(s->layout, AGX_LAYOUT_COMPRESSED);
    CHECK(agx_gen1_rendered_source_refusal(s->dxgi_format, s->width, s->height, s->mip_levels, s->layers) == NULL);
    CHECK_EQ(agx_d11_res_open(&y.d, &o2, (void *)(uintptr_t)0x3001, &priv, sizeof priv, r.cur->alloc.handle), 0);
    d.format = 61;                                                              /* an R8 view: stays R8 */
    agx_d11_view_init(v, &o2, &d);
    CHECK_EQ(o2.dxgi_format, 61u);
    agx_d11_res_opened_format(&o2, 65);                                         /* the copy-partner rule */
    CHECK_EQ(o2.dxgi_format, 65u);
    agx_d11_res_opened_format(&r, 61);                                          /* never on an own resource */
    CHECK_EQ(r.dxgi_format, 65u);
    free(v);
    agx_d11_res_destroy(&y.d, &o2);
    agx_d11_res_destroy(&y.d, &o);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&y);
    fx_close(&x);
}

/* P9HANG round 22 (170: explorer 43 / ShellExperienceHost 87 class-3 lists "format 65 -> 65, dst layout 1"): an A8 -> A8 copy into a compressed A8 surface is a copy pass (as BGRA8 is), not a
 * CPU copy that has no encoder */
TEST(a8_copy_into_a_compressed_a8_surface_is_a_copy_pass)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a, b;

    fx_open(&x);
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 65);
    c.width = c.height = 32;
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 65);
    c.width = c.height = 32;
    CHECK_EQ(agx_d11_res_create(&x.d, &b, &c), 0);
    CHECK_EQ(b.cur->layout, AGX_LAYOUT_COMPRESSED);
    agx_front_blit_pso_test_set(x.front, 65, 78);                              /* the copy pipeline of A8 (no compiler in the host build) */
    CHECK_EQ(agx_d11_copy(&x.ctx, b.cur, a.cur, NULL), 0);
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 1);                            /* one copy pass */
    CHECK_EQ(ops_of(&x, AGX_OP_COPY_RESOURCE), 0);
    CHECK_EQ(x.ctx.list.cl.error, 0);
    agx_d11_res_destroy(&x.d, &b);
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
}

/* P9HANG round 23 (taskbar patches): a ResourceCopyRegion inside ONE compressed texture (explorer 171: `res 15 -> res 15`, the CPU path refused it, 4 class-3 lists) goes through the scratch:
 * two copy passes, no CPU copy op, no list error; the scratch is reused by a second such copy of the same format */
TEST(copy_inside_one_compressed_texture_is_two_copy_passes_through_a_scratch)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a;
    agx_d11_copy_desc d;

    fx_open(&x);
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);
    c.width = c.height = 1024;
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->layout, AGX_LAYOUT_COMPRESSED);
    agx_front_blit_pso_test_set(x.front, 28, 77);
    memset(&d, 0, sizeof d);
    d.has_box = 1; d.box[0] = 0; d.box[1] = 0; d.box[3] = 408; d.box[4] = 5; d.box[5] = 1; d.dst_x = 408;     /* the first op of the 171 log */
    CHECK_EQ(agx_d11_copy(&x.ctx, a.cur, a.cur, &d), 0);
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 2);
    CHECK_EQ(ops_of(&x, AGX_OP_COPY_RESOURCE), 0);
    CHECK_EQ(x.ctx.list.cl.error, 0);
    CHECK(x.ctx.sc_res != NULL);
    CHECK_EQ(x.ctx.sc_w, 408u); CHECK_EQ(x.ctx.sc_h, 5u);
    d.box[0] = 387; d.box[1] = 5; d.box[3] = 408; d.box[4] = 733; d.dst_x = 795; d.dst_y = 5;                 /* a taller one: the scratch grows to 408 x 728 */
    CHECK_EQ(agx_d11_copy(&x.ctx, a.cur, a.cur, &d), 0);
    CHECK_EQ(ops_of(&x, AGX_OP_COPY_RESOURCE), 0);
    CHECK_EQ(x.ctx.list.cl.error, 0);
    CHECK_EQ(x.ctx.sc_w, 408u); CHECK_EQ(x.ctx.sc_h, 728u);
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
}


/* ---------------- GG1: memory-only textures ---------------- */

static void mk_shape(agx_d11_create *c, uint32_t dim, uint32_t usage, uint32_t bind, uint32_t w, uint32_t h, uint32_t d, uint32_t mips, uint32_t array, uint32_t fmt)
{
    memset(c, 0, sizeof *c);
    c->dim = dim; c->usage = usage; c->bind = bind; c->width = w; c->height = h; c->depth = d; c->mips = mips; c->array = array; c->samples = 1; c->dxgi_format = fmt;
    c->rt_resource = (void *)(uintptr_t)0x2000;
}

/* Wine's test_create_texture1d: 512 x 1, MipLevels 0 -> 10 levels with initial data, without data, ArraySize 2 / 4, a typeless format with typed views */
TEST(wine_create_texture1d_sequence_creates_with_and_without_initial_data)
{
    fx x;
    static uint8_t lv[10 * 4][512 * 4];
    agx_d11_init in[10 * 4];

    fx_open(&x);
    memset(lv, 0x5a, sizeof lv);
    for (unsigned i = 0; i < 40; i++) { in[i].data = lv[i]; in[i].row_pitch = 512 * 4; in[i].slice_pitch = 0; }
    for (unsigned fi = 0; fi < 2; fi++) {
        const uint32_t fmt = fi ? 27u : 28u;                 /* R8G8B8A8_TYPELESS / UNORM */
        static const struct { uint32_t mips, array; } cfg[] = { { 1, 1 }, { 10, 1 }, { 1, 2 }, { 1, 4 }, { 10, 4 } };

        for (unsigned k = 0; k < 5; k++)
            for (unsigned data = 0; data < 2; data++) {
                agx_d11_create c;
                agx_d11_res r;

                mk_shape(&c, AGX_D11_DIM_TEX1D, 0, 8, 512, 1, 1, cfg[k].mips, cfg[k].array, fmt);
                if (data) { c.init_data = in[0].data; c.init_row_pitch = 512 * 4; c.init_all = in; c.ninit = cfg[k].mips * cfg[k].array; }
                CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
                CHECK(r.cur != NULL);
                if (r.cur)
                    agx_d11_res_destroy(&x.d, &r);
            }
    }
    CHECK_EQ(g_nerr, 0);
    fx_close(&x);
}

/* GG1B (177 regression: test_clear_image_unordered_access_view): every STAGING texture with more than one subresource is memory-only, Map of any subresource works at its layout offset */
TEST(staging_array_of_two_one_level_slices_maps_subresource_one_at_its_layout_offset)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    agx_d11_mapped m;
    const uint8_t pat[4] = { 9, 8, 7, 6 };

    fx_open(&x);
    mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_STAGING, 0, 16, 8, 1, 1, 2, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(r.cur->gpu_class, AGX_D11_GPU_MEMORY);
    CHECK_EQ(agx_d11_map(&x.d, &r, 1, AGX_D11_MAP_READWRITE, 0, &m), 0);
    CHECK_EQ((uint8_t *)m.data - ident_bytes(&x, r.cur), (long)agx_layout_sub_off(&r.cur->lay, 0, 1, 0));
    CHECK_EQ(m.row_pitch, r.cur->lay.row_bytes[0]);
    memcpy((uint8_t *)m.data + 3 * m.row_pitch + 5 * 4, pat, 4);
    CHECK_EQ(agx_d11_unmap(&x.d, &r, 1), 0);
    CHECK_EQ(agx_d11_map(&x.d, &r, 0, AGX_D11_MAP_READ, 0, &m), 0);
    CHECK_EQ(((uint8_t *)m.data)[3 * m.row_pitch + 5 * 4], 0);                   /* slice 0 untouched */
    CHECK_EQ(agx_d11_unmap(&x.d, &r, 0), 0);
    CHECK_EQ(agx_d11_map(&x.d, &r, 1, AGX_D11_MAP_READ, 0, &m), 0);
    CHECK_MEM((uint8_t *)m.data + 3 * m.row_pitch + 5 * 4, pat, 4);
    CHECK_EQ(agx_d11_unmap(&x.d, &r, 1), 0);
    CHECK_EQ(agx_d11_map(&x.d, &r, 2, AGX_D11_MAP_READ, 0, &m), AGX_D11_E_INVALIDARG);   /* out of range */
    CHECK_EQ(g_nerr, 0);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

TEST(staging_with_three_mips_maps_subresource_two)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    agx_d11_mapped m;

    fx_open(&x);
    mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_STAGING, 0, 16, 16, 1, 3, 1, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(r.cur->gpu_class, AGX_D11_GPU_MEMORY);
    CHECK_EQ(agx_d11_map(&x.d, &r, 2, AGX_D11_MAP_WRITE, 0, &m), 0);
    CHECK_EQ((uint8_t *)m.data - ident_bytes(&x, r.cur), (long)agx_layout_sub_off(&r.cur->lay, 2, 0, 0));
    CHECK_EQ(m.row_pitch, r.cur->lay.row_bytes[2]);
    memset(m.data, 0x5c, 4 * 4);
    CHECK_EQ(agx_d11_unmap(&x.d, &r, 2), 0);
    CHECK_EQ(g_nerr, 0);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

/* a one-subresource STAGING texture keeps the old form (GPU-visible linear rows, not memory-only) */
TEST(staging_with_one_subresource_is_not_memory_only)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;

    fx_open(&x);
    mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_STAGING, 0, 16, 8, 1, 1, 1, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(r.cur->gpu_class, AGX_D11_GPU_FULL);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

/* IAFIX (getdc): a B8G8R8A8_TYPELESS render target with the GDI misc bit is stored as the UNORM member and gets a GPU allocation, not a refusal */
TEST(typeless_bgra_render_target_is_stored_as_unorm)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;

    fx_open(&x);
    mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT, 64, 64, 1, 1, 1, 90);
    c.misc = 0x2u;   /* GDI compatible */
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(r.dxgi_format, 87u);
    CHECK(r.cur->gpu_class != AGX_D11_GPU_MEMORY);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

/* GG1 item 8: a list whose only pass is a depth-only clear (no colour target) used to fail at execution ("not served, the generator needs a colour target") and was reported as DEVICE REMOVED.
 * The pass is dropped now: one log line per device, the list builds (here: nothing is left to submit), no list error, no device error */
TEST(depth_only_clear_pass_is_dropped_with_one_log_line_and_no_error)
{
    fx x;
    agx_d11_create c;
    agx_d11_res z;
    agx_d11_view *vz;
    unsigned submits;

    g_with_pack = 1;
    fx_open(&x);
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_DS, 64, 64);
    c.dxgi_format = 40;
    CHECK_EQ(agx_d11_res_create(&x.d, &z, &c), 0);
    vz = (agx_d11_view *)calloc(1, sizeof *vz);
    {
        agx_d11_view_desc d;

        memset(&d, 0, sizeof d);
        d.kind = AGX_D11_VK_DSV; d.nmips = 1;
        agx_d11_view_init(vz, &z, &d);
    }
    submits = agx_kmt_fake_submit_count(x.k);
    for (unsigned round = 0; round < 3; round++) {
        agx_d11_clear_dsv(&x.ctx, agx_d11_view_ident(vz), agx_d11_view_target(vz), AGX_CLEAR_DEPTH, 1.0f, 0);
        CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 1);
        agx_d11_flush(&x.ctx, AGX_D11_FR_DESTROY);
        CHECK_EQ(x.ctx.flist_errors, 0);
        CHECK_EQ(x.ctx.flush_refused, 0);
    }
    CHECK_EQ(agx_kmt_fake_submit_count(x.k), submits);                       /* nothing reached the GPU */
    CHECK_EQ(flog_count("a depth / stencil-only clear): dropped from the list"), 1);   /* once per device */
    CHECK_EQ(flog_count("not served, the generator needs a colour target"), 0);
    CHECK_EQ(flog_count("reported as DEVICE REMOVED"), 0);
    CHECK_EQ(agx_front_skipped_depth_only(x.front), 3);
    CHECK_EQ(g_nerr, 0);
    free(vz);
    agx_d11_res_destroy(&x.d, &z);
    fx_close(&x);
    g_with_pack = 0;
}

/* a list that fails inside the generator on the native context is counted and logged, never reported as device removal (LINES.md's reason is D3D11On12's un-Resettable list) */
TEST(native_context_failure_at_execution_is_counted_not_reported_as_device_removal)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a;
    agx_d11_view *va_;
    const float red[4] = { 1, 0, 0, 1 };

    g_with_pack = 1;
    fx_open(&x);
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    va_ = mk_view(&a, AGX_D11_VK_RTV);
    agx_d11_clear_rtv(&x.ctx, agx_d11_view_ident(va_), agx_d11_view_target(va_), red);     /* a clear-only pass whose internal pipeline this fixture cannot build: the generator refuses it */
    agx_d11_flush(&x.ctx, AGX_D11_FR_DESTROY);
    CHECK_EQ(flog_count("failed at execution"), flog_count("counted, no device error (native D3D11 context"));      /* whenever it failed, it is the counted form */
    CHECK_EQ(flog_count("reported as DEVICE REMOVED"), 0);
    CHECK_EQ(g_nerr, 0);
    free(va_);
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
    g_with_pack = 0;
}

/* ---- GG2C3 (AGX_GG_TEXGPU): GPU-tiled textures of any shape ---- */
#include "agxumd_texdesc.h"
#include "agxumd_smpdesc.h"

enum { TG_W = 16, TG_H = 16, TG_MIPS = 3, TG_LAYERS = 3 };

static char g_tglog[4096];
static void tg_log(const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(g_tglog);

    va_start(ap, fmt);
    vsnprintf(g_tglog + n, sizeof g_tglog - n, fmt, ap);
    va_end(ap);
}
static unsigned tg_count(const char *needle) { unsigned n = 0; const char *p = g_tglog; while ((p = strstr(p, needle)) != NULL) { n++; p += strlen(needle); } return n; }

static uint32_t tg_lv(uint32_t v, uint32_t l) { v >>= l; return v ? v : 1u; }

/* the source texels of subresource s (level + layer * mips): RGBA8, row pitch = width * 4 */
static void tg_src(uint8_t *out, uint32_t level, uint32_t layer)
{
    const uint32_t w = tg_lv(TG_W, level), h = tg_lv(TG_H, level);

    for (uint32_t i = 0; i < w * h * 4u; i++)
        out[i] = (uint8_t)(i * 13u + level * 41u + layer * 97u + 5u);
}

static void tg_make(fx *x, agx_d11_res *r, uint32_t fmt, uint32_t usage)
{
    static uint8_t src[TG_MIPS * TG_LAYERS][TG_W * TG_H * 4];
    agx_d11_init in[TG_MIPS * TG_LAYERS];
    agx_d11_create c;

    for (uint32_t layer = 0; layer < TG_LAYERS; layer++)
        for (uint32_t l = 0; l < TG_MIPS; l++) {
            const uint32_t s = l + layer * TG_MIPS;

            tg_src(src[s], l, layer);
            in[s].data = src[s]; in[s].row_pitch = tg_lv(TG_W, l) * 4u; in[s].slice_pitch = 0;
        }
    mk_shape(&c, AGX_D11_DIM_TEX2D, usage, AGX_D11_BIND_SRV, TG_W, TG_H, 1, TG_MIPS, TG_LAYERS, fmt);
    c.init_all = in; c.ninit = TG_MIPS * TG_LAYERS; c.init_data = in[0].data; c.init_row_pitch = in[0].row_pitch;
    CHECK_EQ(agx_d11_res_create(&x->d, r, &c), 0);
}

/* the bit set: a GPU-tiled identity; its bytes equal agx_tile_store of the source for every (level, layer); its SRV state equals agx_texdesc_read; typed view of a typeless resource takes the view's code */
TEST(texgpu_array_with_mips_is_tiled_uploaded_and_gets_a_real_descriptor)
{
    fx x;
    agx_d11_res r;
    agx_d11_view *v;
    uint8_t *want, src[TG_W * TG_H * 4], desc[32];
    const uint8_t *got;
    const agx_srv *sv;
    agx_texview tv;

    agx_gg_set(0);
    fx_open(&x);
    g_tglog[0] = 0; x.d.log = tg_log;
    tg_make(&x, &r, 28, AGX_D11_USAGE_IMMUTABLE);
    CHECK_EQ(r.cur->gpu_class, AGX_D11_GPU_FULL);
    CHECK_EQ(r.cur->tiled, 1);
    CHECK_EQ(r.cur->lay.tiling, AGX_TILING_GPU);
    CHECK_EQ(tg_count("create GPU-TILED"), 1);
    want = (uint8_t *)calloc(1, (size_t)r.cur->lay.size);
    for (uint32_t layer = 0; layer < TG_LAYERS; layer++)
        for (uint32_t l = 0; l < TG_MIPS; l++) {
            tg_src(src, l, layer);
            agx_tile_store(&r.cur->lay, l, layer, src, tg_lv(TG_W, l) * 4u, 0, 0, tg_lv(TG_W, l), tg_lv(TG_H, l), want);
        }
    got = ident_bytes(&x, r.cur);
    CHECK_MEM(got, want, (size_t)r.cur->lay.size);
    {   /* the SRV: the descriptor is agx_texdesc_read of the view */
        agx_d11_view_desc d;

        memset(&d, 0, sizeof d);
        d.kind = AGX_D11_VK_SRV; d.nmips = TG_MIPS; d.nslices = TG_LAYERS; d.is_array = 1; d.vdim = AGX_D11_DIM_TEX2D;
        v = (agx_d11_view *)calloc(1, sizeof *v);
        agx_d11_view_init(v, &r, &d);
        sv = agx_d11_view_srv(v);
        CHECK(sv != NULL);
        memset(&tv, 0, sizeof tv);
        tv.fmt = agx_fmt_get(28); tv.dim = AGX_D11_DIM_TEX2D; tv.array = 1; tv.samples = 1; tv.res_w = TG_W; tv.res_h = TG_H; tv.res_d = 1;
        tv.first_level = 0; tv.levels = TG_MIPS; tv.first_layer = 0; tv.layers = TG_LAYERS; tv.srgb = -1;
        CHECK_EQ(agx_texdesc_read(&r.cur->lay, r.cur->va, 0, &tv, desc), 0);
        CHECK(sv && sv->desc_valid);
        if (sv)
            CHECK_MEM(sv->desc, desc, 32);
        free(v);
    }
    free(want);
    CHECK_EQ(g_nerr, 0);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
    agx_gg_set(0);
}

/* a typeless RGBA8 resource viewed as RGBA8_UNORM_SRGB: the descriptor takes the view's code and sRGB bit over the resource's layout */
TEST(texgpu_typed_view_of_a_typeless_resource_uses_the_view_format)
{
    fx x;
    agx_d11_res r;
    agx_d11_view *v;
    uint8_t desc[32];
    agx_texview tv;
    agx_d11_view_desc d;
    const agx_srv *sv;

    agx_gg_set(0);
    fx_open(&x);
    tg_make(&x, &r, 27 /* R8G8B8A8_TYPELESS */, AGX_D11_USAGE_IMMUTABLE);
    CHECK_EQ(r.cur->tiled, 1);
    memset(&d, 0, sizeof d);
    d.kind = AGX_D11_VK_SRV; d.format = 29 /* R8G8B8A8_UNORM_SRGB */; d.mip = 1; d.nmips = 2; d.first_slice = 1; d.nslices = 1; d.vdim = AGX_D11_DIM_TEX2D;
    v = (agx_d11_view *)calloc(1, sizeof *v);
    agx_d11_view_init(v, &r, &d);
    sv = agx_d11_view_srv(v);
    CHECK(sv && sv->desc_valid);
    memset(&tv, 0, sizeof tv);
    tv.fmt = agx_fmt_get(29); tv.dim = AGX_D11_DIM_TEX2D; tv.samples = 1; tv.res_w = TG_W; tv.res_h = TG_H; tv.res_d = 1; tv.first_level = 1; tv.levels = 2; tv.layers = 1; tv.srgb = -1;
    CHECK_EQ(agx_texdesc_read(&r.cur->lay, r.cur->va + r.cur->lay.layer_stride, 0, &tv, desc), 0);   /* a one-slice view of an array: the slice offset folds into the base */
    if (sv)
        CHECK_MEM(sv->desc, desc, 32);
    free(v);
    {   /* a view of another family is refused (no descriptor: the draw samples zeros) */
        d.format = 41 /* R32_FLOAT */;
        v = (agx_d11_view *)calloc(1, sizeof *v);
        agx_d11_view_init(v, &r, &d);
        CHECK(agx_d11_view_srv(v) == NULL);
        free(v);
    }
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
    agx_gg_set(0);
}

/* CopyResource / CopySubresourceRegion from the tiled texture to STAGING read the texels back; UpdateSubresource of a box lands in the right texels; a 3-D texture and 1-D array work too */
TEST(texgpu_copy_to_staging_and_update_box_round_trip)
{
    fx x;
    agx_d11_res r, st, st1;
    agx_d11_create c;
    agx_d11_mapped m;
    uint8_t src[TG_W * TG_H * 4];

    agx_gg_set(0);
    fx_open(&x);
    tg_make(&x, &r, 28, AGX_D11_USAGE_IMMUTABLE);
    CHECK_EQ(r.cur->tiled, 1);
    mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_STAGING, 0, TG_W, TG_H, 1, TG_MIPS, TG_LAYERS, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &st, &c), 0);
    CHECK_EQ(agx_d11_copy_mem(&x.d, &st, 0, 0, 0, 0, &r, 0, NULL, 1), 1);
    for (uint32_t layer = 0; layer < TG_LAYERS; layer++)
        for (uint32_t l = 0; l < TG_MIPS; l++) {
            const uint32_t w = tg_lv(TG_W, l), h = tg_lv(TG_H, l);
            const uint8_t *p;

            tg_src(src, l, layer);
            CHECK_EQ(agx_d11_map(&x.d, &st, l + layer * TG_MIPS, AGX_D11_MAP_READ, 0, &m), 0);
            p = (const uint8_t *)m.data;
            for (uint32_t y = 0; y < h; y++)
                CHECK_MEM(p + (size_t)y * m.row_pitch, src + (size_t)y * w * 4u, w * 4u);
            CHECK_EQ(agx_d11_unmap(&x.d, &st, l + layer * TG_MIPS), 0);
        }
    {   /* a box update of level 1, layer 2, then a one-subresource copy into a one-level staging 8x8 */
        uint8_t patch[3 * 2 * 4];
        agx_d11_box b = { 2, 3, 0, 5, 5, 1 };

        memset(patch, 0xee, sizeof patch);
        CHECK_EQ(agx_d11_update(&x.d, &r, 1 + 2 * TG_MIPS, &b, patch, 12, 0, 0), 0);
        mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_STAGING, 0, 8, 8, 1, 1, 1, 28);
        CHECK_EQ(agx_d11_res_create(&x.d, &st1, &c), 0);
        CHECK_EQ(agx_d11_copy_mem(&x.d, &st1, 0, 0, 0, 0, &r, 1 + 2 * TG_MIPS, NULL, 0), 1);
        CHECK_EQ(agx_d11_map(&x.d, &st1, 0, AGX_D11_MAP_READ, 0, &m), 0);
        tg_src(src, 1, 2);
        for (uint32_t y = 0; y < 8; y++)
            for (uint32_t xx = 0; xx < 8; xx++) {
                const int in_box = xx >= 2 && xx < 5 && y >= 3 && y < 5;
                const uint8_t *p = (const uint8_t *)m.data + (size_t)y * m.row_pitch + xx * 4u;

                if (in_box)
                    CHECK_EQ(p[1], 0xee);
                else
                    CHECK_MEM(p, src + ((size_t)y * 8u + xx) * 4u, 4);
            }
        CHECK_EQ(agx_d11_unmap(&x.d, &st1, 0), 0);
        agx_d11_res_destroy(&x.d, &st1);
    }
    CHECK_EQ(g_nerr, 0);
    agx_d11_res_destroy(&x.d, &st);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
    agx_gg_set(0);
}

TEST(texgpu_3d_and_1d_shapes_are_tiled_and_a_render_target_texture_is_not)
{
    fx x;
    agx_d11_res a, b, rt;
    agx_d11_create c;

    agx_gg_set(0);
    fx_open(&x);
    mk_shape(&c, AGX_D11_DIM_TEX3D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, 32, 32, 8, 4, 1, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->tiled, 1);
    mk_shape(&c, AGX_D11_DIM_TEX1D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, 64, 1, 1, 3, 4, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &b, &c), 0);
    CHECK_EQ(b.cur->tiled, 1);
    mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV | AGX_D11_BIND_RT, 16, 16, 1, 3, 3, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &rt, &c), 0);
    CHECK_EQ(rt.cur->tiled, 0);
    agx_d11_res_destroy(&x.d, &a);
    agx_d11_res_destroy(&x.d, &b);
    agx_d11_res_destroy(&x.d, &rt);
    fx_close(&x);
    agx_gg_set(0);
}

/* ---- GG3V: render-target views of one subresource (GG3SPEC R.1) and their GPU clears (R.4) ---- */
static agx_d11_view *mk_view_sub(agx_d11_res *r, uint32_t mip, uint32_t first, uint32_t n)
{
    agx_d11_view *v = (agx_d11_view *)calloc(1, sizeof *v);
    agx_d11_view_desc d;

    memset(&d, 0, sizeof d);
    d.kind = AGX_D11_VK_RTV;
    d.nmips = 1;
    d.mip = mip;
    d.first_slice = first;
    d.nslices = n;
    agx_d11_view_init(v, r, &d);
    return v;
}

TEST(gg3v_a_clear_of_a_level_2_rtv_of_a_3_level_array_texture_is_a_pass_with_that_view)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a;
    agx_d11_view *v, *layered, *flat;
    const agx_target *t;
    agx_ir_pass ip;
    float red[4] = { 1, 0, 0, 1 };
    agx_rect part = { 2, 2, 6, 6 };
    uint32_t passes;

    agx_gg_set(AGX_GG_D202 | AGX_GG_GPUCLEAR);
    fx_open(&x);
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);
    c.mips = 3; c.array = 3;
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->rtview, 1);
    CHECK_EQ(a.cur->layout, AGX_LAYOUT_COMPRESSED);
    CHECK_EQ(agx_d11_res_memonly(&a), 0);
    CHECK(a.cur->size >= 0x10000);                                 /* 3 slices of the whole chain (0x5680, 64 KiB layout rules aside) plus tags */
    v = mk_view_sub(&a, 2, 1, 1);
    t = agx_d11_view_target(v);
    CHECK(t != NULL);
    if (t) {
        CHECK_EQ(t->rtv.on, 1);
        CHECK_EQ(t->rtv.level, 2);
        CHECK_EQ(t->rtv.slice, 1);
        CHECK_EQ(t->rtv.levels, 3);
        CHECK_EQ(t->width, 16);                                    /* the level's extent */
        CHECK_EQ(t->height, 16);
        CHECK_EQ(t->gpu_va, a.cur->va);                            /* the allocation: the state's base carries the slice */
        CHECK_EQ(t->rtv.base_off, t->rtv.data_total / 3);
    }
    CHECK_EQ(agx_d11_clear_view(&x.ctx, v, red, NULL, 0), 0);
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 1);                 /* a clear-only pass over that view */
    CHECK_EQ(agx_cl_get_pass(&x.ctx.list.cl, 0, &ip), 0);
    CHECK_EQ(ip.ex.num_rt, 1);
    CHECK_EQ(ip.ex.rt[0].rtv.on, 1);
    CHECK_EQ(ip.ex.rt[0].rtv.level, 2);
    CHECK_EQ(ip.ex.rt[0].rtv.slice, 1);
    CHECK_EQ(ip.ex.rt[0].width, 16);
    /* another slice of the same level is another target (another pass); a partial rectangle has no GPU path yet and is dropped, never a CPU fill of compressed memory */
    flat = mk_view_sub(&a, 2, 2, 1);
    CHECK_EQ(agx_d11_clear_view(&x.ctx, flat, red, NULL, 0), 0);
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 2);
    passes = agx_cl_pass_count(&x.ctx.list.cl);
    CHECK_EQ(agx_d11_clear_view(&x.ctx, v, red, &part, 1), -1);
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), passes);
    /* a layered view (several slices) draws into its first slice (RTVLAYER1: the pipeline writes no SV_RenderTargetArrayIndex) */
    layered = mk_view_sub(&a, 0, 0, 3);
    CHECK(agx_d11_view_target(layered) != NULL);
    /* without GPUCLEAR the view's clear is no GPU pass (RTVIEW alone renders, the pass needs its own bit); RTVGEN: it is the CPU fill through the codec, no longer a drop (P195 clear_render_target_view_2d) */
    agx_gg_set(AGX_GG_DEFAULT);
    CHECK_EQ(agx_d11_clear_view(&x.ctx, v, red, NULL, 0), 0);
    CHECK(agx_cl_pass_count(&x.ctx.list.cl) <= passes);              /* no pass of its own (the CPU fill flushes the open list first) */
    free(v); free(flat); free(layered);
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
    agx_gg_set(0);
}

TEST(gg3v_3d_cube_and_plain_shapes)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a, b, p;
    agx_d11_view *v3, *vc, *vp;
    const agx_target *t;

    agx_gg_set(AGX_GG_DEFAULT | AGX_GG_GPUCLEAR);
    fx_open(&x);
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);
    c.dim = AGX_D11_DIM_TEX3D; c.depth = 4;
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->rtview, 1);
    v3 = mk_view_sub(&a, 0, 2, 1);                                 /* FirstW 2, WSize 1 */
    t = agx_d11_view_target(v3);
    CHECK(t != NULL);
    if (t) {
        CHECK_EQ(t->rtv.type3d, 1);
        CHECK_EQ(t->rtv.depth_lv, 4);
        CHECK_EQ(t->rtv.base_off, 0x8000u);                        /* r3_rt_3d2 */
    }
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);
    c.dim = AGX_D11_DIM_CUBE; c.array = 6;
    CHECK_EQ(agx_d11_res_create(&x.d, &b, &c), 0);
    CHECK_EQ(b.cur->rtview, 1);
    vc = mk_view_sub(&b, 0, 3, 1);                                 /* face 3 as a one-slice array view */
    t = agx_d11_view_target(vc);
    CHECK(t != NULL);
    if (t) {
        CHECK_EQ(t->rtv.base_off, 0xc000u);                        /* r3_rt_cube3 */
        CHECK_EQ(t->rtv.tag_off, 0x18180u);
    }
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);             /* a plain 2-D one-level target stays the old compressed target at the layout VA */
    CHECK_EQ(agx_d11_res_create(&x.d, &p, &c), 0);
    CHECK_EQ(p.cur->rtview, 0);
    vp = mk_view_sub(&p, 0, 0, 0);
    t = agx_d11_view_target(vp);
    CHECK(t != NULL);
    if (t)
        CHECK_EQ(t->rtv.on, 0);
    free(v3); free(vc); free(vp);
    agx_d11_res_destroy(&x.d, &a);
    agx_d11_res_destroy(&x.d, &b);
    agx_d11_res_destroy(&x.d, &p);
    fx_close(&x);
    agx_gg_set(0);
}

/* RTVFIX: an RTVIEW chain is skipped by GenerateMips (the linear blit chain does not match the tiled compressed chain, hardware fact) and its SRV is unusable (no sampled read state of the chain
 * yet); the RTV of a level still resolves.  Bits clear: the texture is memory-only, GenerateMips skips it as before */
TEST(rtvfix_genmips_refused_g4b_srv_of_an_rtview_chain_reads_the_whole_chain)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a;
    agx_d11_view *srv, *rtv;
    agx_d11_view_desc d;
    const agx_srv *s;
    uint32_t w[8];

    agx_gg_set(AGX_GG_DEFAULT);
    fx_open(&x);
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);
    c.width = c.height = 32;
    c.mips = 6;
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->rtview, 1);
    srv = (agx_d11_view *)calloc(1, sizeof *srv);
    memset(&d, 0, sizeof d);
    d.kind = AGX_D11_VK_SRV; d.nmips = 6; d.vdim = AGX_D11_DIM_TEX2D;
    agx_d11_view_init(srv, &a, &d);
    s = agx_d11_view_srv(srv);                                      /* G4B R4: g5_rtv_chain_srv's sampled chain (D5+0xba0) at this allocation */
    CHECK(s != NULL);
    CHECK_EQ(s->desc_valid, 1u);
    memcpy(w, s->desc, sizeof w);
    CHECK_EQ(w[0], 0xf6880a22u);
    CHECK_EQ(w[1], 0x3000f801u);                                    /* multi_level */
    CHECK_EQ((((uint64_t)(w[3] & 0xfffu) << 32) | w[2]) << 4, a.cur->va);
    CHECK_EQ((((uint64_t)(w[5] & 0xfffu) << 32) | w[4]) << 4, a.cur->va + 0x1680u);   /* the tag plane behind the whole chain */
    CHECK_EQ(w[3] & ~0xfffu, 0x80000000u);
    CHECK_EQ(w[5] & ~0xfffu, 0x00050000u);                          /* levels 0..5 */
    CHECK_EQ(w[6] | w[7], 0u);
    CHECK_EQ(agx_d11_genmips(&x.ctx, srv), -1);                    /* R5 open: no compute mip kernel (G4B.md) */
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 0);                 /* no blit pass */
    rtv = mk_view_sub(&a, 1, 0, 1);
    CHECK(agx_d11_view_target(rtv) != NULL);                        /* the level view itself still renders */
    free(srv); free(rtv);
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
    agx_gg_set(0);
}

#if __has_include("data/genmips_cap.h")
#include "data/genmips_cap.h"
#define HAVE_GENMIPS_CAP 1
#endif

/* GENMIPS (G6DEC 3): the per-level SRV / UAV states equal the words of Apple's generateMipmaps captures (g6_genmips_up 64x64 x 7, _npot 48x40 x 4, _arr 32x32 x 3 slices x 6, _f16 32x32 x 6),
 * every word 0..5 (the chain sits at the capture's address); the destination's read twin A and the write state W as well */
#ifdef HAVE_GENMIPS_CAP
TEST(genmips_states_equal_the_g6_captures)
{
    size_t i;
    uint32_t j;

    agx_gg_set(AGX_GG_DEFAULT);
    for (i = 0; i < sizeof genmips_cap / sizeof genmips_cap[0]; i++) {
        const genmips_cap_row *r = &genmips_cap[i];
        uint8_t b[32], a[32], w[32];
        uint32_t wb[8], wa[8], ww[8];

        CHECK_EQ(agx_d11_genmips_states(r->dxgi, r->w, r->h, r->layers, r->mips, r->slice, r->level, r->va, b, a, w), 0);
        memcpy(wb, b, 32); memcpy(wa, a, 32); memcpy(ww, w, 32);
        for (j = 0; j < 6; j++) {
            if (wb[j] != r->b[j] || wa[j] != r->a[j] || ww[j] != r->wr[j])
                fprintf(stderr, "%s level %u slice %u word %u: B %08x/%08x A %08x/%08x W %08x/%08x\n", r->name, (unsigned)r->level, (unsigned)r->slice, (unsigned)j, wb[j], r->b[j], wa[j], r->a[j], ww[j], r->wr[j]);
            CHECK_EQ(wb[j], r->b[j]);
            CHECK_EQ(wa[j], r->a[j]);
            CHECK_EQ(ww[j], r->wr[j]);
        }
        CHECK_EQ(wb[6] | wb[7] | wa[6] | wa[7] | ww[6] | ww[7], 0u);
    }
    CHECK_EQ(agx_d11_genmips_states(28, 64, 64, 1, 7, 0, 0, 0x80000, (uint8_t[32]){0}, (uint8_t[32]){0}, (uint8_t[32]){0}), -1);    /* level 0 is not a destination */
    agx_gg_set(0);
}
#endif

/* GENMIPS4 (AGXUMD_GENMIPS_PLAIN): the plain states of a 64x64 chain level carry no compression bits and no tag word, and name the same base as the compressed ones; the default call is unchanged */
TEST(genmips4_plain_states_drop_the_compression_bits_and_the_tag_and_keep_the_base)
{
    uint8_t b[32], a[32], w[32], pb[32], pa[32], pw[32];
    uint32_t cw[8], pwd[8], cb[8], pbd[8], ca[8], pad[8];

    agx_gg_set(AGX_GG_DEFAULT);
    CHECK_EQ(agx_d11_genmips_states(28, 64, 64, 1, 7, 0, 1, 0x10000080000ull, b, a, w), 0);
    CHECK_EQ(agx_d11_genmips_states_ex(28, 64, 64, 1, 7, 0, 1, 0x10000080000ull, 0, pb, pa, pw), 0);
    CHECK_EQ(memcmp(b, pb, 32), 0);                                     /* plain 0 = the old call, word for word */
    CHECK_EQ(memcmp(a, pa, 32), 0);
    CHECK_EQ(memcmp(w, pw, 32), 0);
    CHECK_EQ(agx_d11_genmips_states_ex(28, 64, 64, 1, 7, 0, 1, 0x10000080000ull, 1, pb, pa, pw), 0);
    memcpy(cw, w, 32); memcpy(pwd, pw, 32); memcpy(cb, b, 32); memcpy(pbd, pb, 32); memcpy(ca, a, 32); memcpy(pad, pa, 32);
    CHECK((cw[1] >> 29 & 1u) == 1u && (cw[3] >> 31 & 1u) == 1u);       /* compressed write state: w1 b29, w3 b31 */
    CHECK((pwd[1] >> 29 & 1u) == 0u && (pwd[3] >> 31 & 1u) == 0u);
    CHECK((cb[1] >> 29 & 1u) == 1u && (pbd[1] >> 29 & 1u) == 0u && (cb[3] >> 31 & 1u) == 1u && (pbd[3] >> 31 & 1u) == 0u);   /* the source read state */
    CHECK((ca[1] >> 29 & 1u) == 1u && (pad[1] >> 29 & 1u) == 0u);                                                           /* the destination's read twin */
    CHECK(cw[0] == pwd[0] && cw[2] == pwd[2]);                          /* format word and base address word */
    agx_gg_set(0);
}

/* G4B R4: an SRV of a whole RTVIEW array is Tex2DArray over every slice; a one-slice view and a cube stay unusable */
TEST(g4b_srv_of_an_rtview_array_is_the_whole_array_state)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a;
    agx_d11_view *srv;
    agx_d11_view_desc d;
    const agx_srv *s;
    uint32_t w[8];

    agx_gg_set(AGX_GG_DEFAULT);
    fx_open(&x);
    mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 32, 32, 1, 1, 6, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->rtview, 1);
    srv = (agx_d11_view *)calloc(1, sizeof *srv);
    memset(&d, 0, sizeof d);
    d.kind = AGX_D11_VK_SRV; d.nmips = 1; d.vdim = AGX_D11_DIM_TEX2D; d.is_array = 1; d.first_slice = 0; d.nslices = 6;
    agx_d11_view_init(srv, &a, &d);
    s = agx_d11_view_srv(srv);
    CHECK(s != NULL);
    memcpy(w, s->desc, sizeof w);
    CHECK_EQ(w[0], 0xf6880a23u);                                    /* g5_rtv_slice_load D1+0x20: Tex2DArray, 6 layers at 0x1000, tags at +0x6000 */
    CHECK_EQ(w[1], 0x2000f801u);
    CHECK_EQ(w[3] & ~0xfffu, 0x80014000u);
    CHECK_EQ((((uint64_t)(w[5] & 0xfffu) << 32) | w[4]) << 4, a.cur->va + 0x6000u);
    free(srv);
    srv = (agx_d11_view *)calloc(1, sizeof *srv);
    d.first_slice = 2; d.nslices = 1;
    agx_d11_view_init(srv, &a, &d);
    CHECK(agx_d11_view_srv(srv) == NULL);                          /* one slice: no captured state */
    free(srv);
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
    agx_gg_set(0);
}

/* G4B (TEXFIX.md open 1): UpdateSubresource of slices 1.. of a one-level linear array texture writes the slice's rows at s x height x pitch (build_array_one's layout); bit clear: REMOVAL2's update (accepted; I189 merge) */
TEST(g4b_array_slices_beyond_0_are_uploaded_into_their_rows)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    uint8_t src[3][64];

    for (unsigned s = 0; s < 3; s++)
        for (unsigned i = 0; i < 64; i++)
            src[s][i] = (uint8_t)(s * 0x40 + i + 1);
    {
        agx_gg_set(AGX_GG_DEFAULT);
        fx_open(&x);
        mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, 4, 4, 1, 1, 3, 28);
        CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
        CHECK_EQ(r.cur->layout, AGX_LAYOUT_LINEAR);
        for (unsigned s = 0; s < 3; s++)
            CHECK_EQ(agx_d11_update(&x.d, &r, s, NULL, src[s], 16, 64, 0), 0);   /* the in-place rows are checked below */
        for (unsigned s = 0; s < 3; s++)
            for (unsigned y = 0; y < 4; y++)
                CHECK_MEM(ident_bytes(&x, r.cur) + ((uint64_t)s * 4 + y) * r.cur->pitch, src[s] + 16 * y, 16);
        agx_d11_res_destroy(&x.d, &r);
        fx_close(&x);
    }
    agx_gg_set(0);
}

/* ---- GG3M: MSAA colour textures and ResolveSubresource folded into the pass (GG3SPEC M.2, AGX_GG_MSAA) ---- */
#include "agxumd_msaa.h"

static void mk_ms(agx_d11_create *c, uint32_t samples)
{
    mk_rt(c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);
    c->width = c->height = 64;
    c->samples = samples;
}

TEST(gg3m_bit_clear_keeps_an_msaa_texture_memory_only)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a;

    agx_gg_set(AGX_GG_DEFAULT & ~AGX_GG_MSAA);
    fx_open(&x);
    mk_ms(&c, 4);
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->msaa, 0);
    CHECK_EQ(agx_d11_res_memonly(&a), 1);                          /* package 183: "samples > 1 (MSAA is phase 3)" */
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
    agx_gg_set(0);
}

TEST(gg3m_an_msaa_texture_is_the_private_surface_and_its_clear_a_pass_that_resolves)
{
    static const uint32_t cnt[3] = { 2, 4, 8 };
    float clr[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    uint32_t k;

    for (k = 0; k < 3; k++) {
        fx x;
        agx_d11_create c, cd, cbad;
        agx_d11_res ms, dst, bad;
        agx_d11_view *v;
        const agx_target *t;
        agx_ir_pass ip;
        agx_gen1_rtsize sz;

        agx_gg_set(AGX_GG_DEFAULT | AGX_GG_MSAA | AGX_GG_GPUCLEAR);
        fx_open(&x);
        mk_ms(&c, cnt[k]);
        mk_rt(&cd, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);
        cd.width = cd.height = 64;
        mk_rt(&cbad, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);
        cbad.width = cbad.height = 32;
        CHECK_EQ(agx_d11_res_create(&x.d, &ms, &c), 0);
        CHECK_EQ(agx_d11_res_create(&x.d, &dst, &cd), 0);
        CHECK_EQ(agx_d11_res_create(&x.d, &bad, &cbad), 0);
        CHECK_EQ(ms.cur->msaa, (uint8_t)cnt[k]);
        CHECK_EQ(agx_d11_res_memonly(&ms), 0);
        CHECK_EQ(ms.cur->layout, AGX_LAYOUT_COMPRESSED);
        CHECK_EQ(agx_gen1_ms_size(agx_gen1_rt_format(28), 64, 64, cnt[k], &sz), 0);
        CHECK_EQ(ms.cur->size, (uint64_t)sz.alloc);                 /* the stretched surface, data + tag plane, rounded to 0x4000 (page-rounded by the allocation) */
        v = mk_view_sub(&ms, 0, 0, 1);
        t = agx_d11_view_target(v);
        CHECK(t != NULL);
        if (t)
            CHECK_EQ(t->ms.samples, cnt[k]);
        CHECK_EQ(agx_d11_clear_view(&x.ctx, v, clr, NULL, 0), 0);     /* a clear-only pass over the surface */
        CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 1);
        /* a resolve into a destination of another size is not folded; into a compressed render target of the same size and format it is */
        CHECK_EQ(agx_d11_resolve_msaa(&x.ctx, bad.cur, ms.cur, 0), -1);
        CHECK_EQ(agx_d11_resolve_msaa(&x.ctx, dst.cur, ms.cur, 0), 0);
        CHECK_EQ(agx_cl_get_pass(&x.ctx.list.cl, 0, &ip), 0);
        CHECK_EQ(ip.ex.num_rt, 1);
        CHECK_EQ(ip.ex.rt[0].ms.samples, cnt[k]);
        CHECK_EQ(ip.ex.rt[0].ms.res_on, 1);
        CHECK_EQ(ip.ex.rt[0].ms.res_va, dst.cur->va);
        CHECK_EQ(ip.ex.rt[0].gpu_va, ms.cur->va);
        CHECK_EQ(agx_d11_resolve_msaa(&x.ctx, dst.cur, ms.cur, 0), 0);    /* a second resolve of the same surface: no pass to fold into (MSFOLD: a Load / Resolve pass of its own) */
        CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 2);
        free(v);
        agx_d11_res_destroy(&x.d, &bad);
        agx_d11_res_destroy(&x.d, &dst);
        agx_d11_res_destroy(&x.d, &ms);
        fx_close(&x);
        agx_gg_set(0);
    }
}

/* MSAAFIX4: an SRV of a multisample texture (Wine sampleinfo_instruction: Texture2DMS GetDimensions of a 2x / 4x / 8x RGBA8 64x64 texture).  MSAA alone: the view stays unusable (GG3M).
 * MSAA | MSAAFIX3: the read twin of the pass's multisample write state: Tex2DMS, sample code, 64x64, base = the surface, tag = base + the stretched data; agx3c's texture_samples rule
 * (agx3c_frag.c: type 0x24 / 0x28, 2 << code) then reads the texture's sample count */
TEST(msaafix4_an_msaa_srv_reads_the_surface_as_tex2dms)
{
    static const uint32_t cnt[3] = { 2, 4, 8 };

    for (uint32_t k = 0; k < 3; k++) {
        for (int fix = 1; fix < 2; fix++) {   /* PKG206: MSAAFIX3 is retired: only the "fix" shape exists */
            fx x;
            agx_d11_create c;
            agx_d11_res ms;
            agx_d11_view *v = (agx_d11_view *)calloc(1, sizeof *v);
            agx_d11_view_desc d;
            const agx_srv *s;
            agx_gen1_rtsize sz;
            uint32_t w[8];

            agx_gg_set(AGX_GG_DEFAULT | AGX_GG_MSAA);
            fx_open(&x);
            mk_ms(&c, cnt[k]);
            CHECK_EQ(agx_d11_res_create(&x.d, &ms, &c), 0);
            CHECK_EQ(ms.cur->msaa, (uint8_t)cnt[k]);
            memset(&d, 0, sizeof d);
            d.kind = AGX_D11_VK_SRV; d.nmips = 1; d.vdim = AGX_D11_DIM_TEX2D;
            agx_d11_view_init(v, &ms, &d);
            s = agx_d11_view_srv(v);
            if (!fix) {
                CHECK(s == NULL);                                         /* GG3M: no sampler form, bound as a null view */
            } else {
                CHECK(s != NULL);
                if (s) {
                    CHECK_EQ(s->desc_valid, 1u);
                    memcpy(w, s->desc, sizeof w);
                    CHECK(((w[0] & 0x3fu) == 0x24u) || ((w[0] & 0x3fu) == 0x28u));   /* Tex2DMS (agx3c texture_samples' test) */
                    CHECK_EQ(2u << ((w[1] >> 26) & 3u), cnt[k]);
                    CHECK_EQ(((w[0] >> 28) | (w[1] & 0x7ffu) << 4) + 1u, 64u);   /* width (agx3c ts_size) */
                    CHECK_EQ(((w[1] >> 11) & 0x7fffu) + 1u, 64u);
                    CHECK_EQ(agx_gen1_ms_size(agx_gen1_rt_format(28), 64, 64, cnt[k], &sz), 0);
                    CHECK_EQ((((uint64_t)(w[3] & 0xfffu) << 32) | w[2]) << 4, ms.cur->va);
                    CHECK_EQ((((uint64_t)(w[5] & 0xfffu) << 32) | w[4]) << 4, ms.cur->va + sz.data);
                    CHECK(((w[1] >> 29) & 1u) != 0);                      /* compressed: the tag plane */
                }
            }
            free(v);
            agx_d11_res_destroy(&x.d, &ms);
            fx_close(&x);
            agx_gg_set(0);
        }
    }
}

TEST(gg3m_msaa_shapes_outside_the_envelope_stay_memory_only)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a;

    agx_gg_set(AGX_GG_DEFAULT | AGX_GG_MSAA);
    fx_open(&x);
    mk_ms(&c, 16);                                                 /* 16x: no capture */
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->msaa, 0);
    CHECK_EQ(agx_d11_res_memonly(&a), 1);
    agx_d11_res_destroy(&x.d, &a);
    mk_ms(&c, 4);
    c.width = c.height = 8;                                        /* under 16 px a side: plain storage, not captured */
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->msaa, 0);
    agx_d11_res_destroy(&x.d, &a);
    mk_ms(&c, 4);
    c.dxgi_format = 2;                                             /* R32G32B32A32_FLOAT: 16 bytes per sample */
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->msaa, 0);
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
    agx_gg_set(0);
}

TEST(buffer_view_elem_bytes)                                   /* GG5SPEC U1: the view format wins over the structure stride */
{
    agx_d11_res r;

    memset(&r, 0, sizeof r);
    r.byte_stride = 8;
    CHECK_EQ(agx_d11_buf_elem_bytes(&r, 4 /* R32G32B32A32_SINT */, 0), 16);
    CHECK_EQ(agx_d11_buf_elem_bytes(&r, 0, 0), 8);
    CHECK_EQ(agx_d11_buf_elem_bytes(&r, 39 /* R32_TYPELESS */, 1), 4);
    r.byte_stride = 0;
    CHECK_EQ(agx_d11_buf_elem_bytes(&r, 42 /* R32_UINT */, 0), 4);
    CHECK_EQ(agx_d11_buf_elem_bytes(NULL, 0, 0), 4);
}

/* ALULINK: the Wine integer-instruction tests render into an R32G32B32A32_UINT texture and read it back through a STAGING copy.  Before the bit the front had no byte size for the format and both were
 * memory-only (the draw was skipped: all 79 + 54 results read zero).  With the bit the target is the compressed GPU allocation of the rgba32 storage and the STAGING texture is plain linear rows. */
TEST(alulink_rgba32_integer_targets_are_gpu_targets_only_with_the_bit)
{
    static const uint32_t fmts[2] = { 3 /* R32G32B32A32_UINT */, 4 /* R32G32B32A32_SINT */ };
    const uint64_t gg_was = agx_gg_bits();
    unsigned k, with;

    for (k = 0; k < 2; k++) {
        for (with = 1; with < 2; with++) {
            fx x;
            agx_d11_create c;
            agx_d11_res rt, st;
            unsigned fbc = 99;

            agx_gg_set(AGX_GG_DEFAULT); /* ALULINK + FMTALL are retired (GGRETIRE3) */
            CHECK_EQ(agx_front_format_bytes(fmts[k]), with ? 16u : 0u);
            CHECK_EQ(agx_front_rt_fbc_format(fmts[k], &fbc), with ? 0 : -1);
            fx_open(&x);
            mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT, 640, 480, 1, 1, 1, fmts[k]);
            CHECK_EQ(agx_d11_res_create(&x.d, &rt, &c), 0);
            CHECK_EQ(agx_d11_res_memonly(&rt), with ? 0 : 1);
            if (with) {
                CHECK_EQ(rt.cur->layout, AGX_LAYOUT_COMPRESSED);
                CHECK_EQ(fbc, (unsigned)AGX_FBC_RGBA32F);
            }
            mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_STAGING, 0, 640, 480, 1, 1, 1, fmts[k]);
            CHECK_EQ(agx_d11_res_create(&x.d, &st, &c), 0);
            CHECK_EQ(agx_d11_res_memonly(&st), with ? 0 : 1);
            CHECK_EQ(g_nerr, 0);
            agx_d11_res_destroy(&x.d, &rt);
            agx_d11_res_destroy(&x.d, &st);
            fx_close(&x);
        }
    }
    agx_gg_set(gg_was);
}

/* GGRETIRE3: update_of_a_cube_face_writes_that_slice was removed: it asserted the old linear-slice class of a sampled cube (SAMPTEX clear), which is unconditional GPU-tiled now (the CPU tiler upload is checked on hardware: test_cube_maps). */

/* REMOVAL2: a source row pitch of 0 reads row 0 for every row (Wine test_copy_subresource_region, UpdateSubresource1 of 0x45454545 into a 4x4 texture); it was a device error */
TEST(update_with_a_zero_row_pitch_repeats_the_first_row)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    uint32_t src[16] = { 0x45454545u, 0x45454545u, 0x45454545u, 0x45454545u }, y;

    fx_open(&x);
    mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, 4, 4, 1, 1, 1, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(agx_d11_update(&x.d, &r, 0, NULL, src, 0, 0, 0), 0);
    for (y = 0; y < 4; y++)
        CHECK_EQ(*(const uint32_t *)(ident_bytes(&x, r.cur) + (uint64_t)y * r.cur->pitch + 12), 0x45454545u);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
}

/* REMOVAL2: Wine test_format_compatibility creates an R16_TYPELESS depth-stencil texture with initial data: the typeless member has the size of its family (2 bytes), the create must not fail */
TEST(typeless_depth_texture_with_initial_data_is_created)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r;
    uint32_t src[32] = { 0 };
    uint32_t fmts[4] = { 53, 55, 39, 33 }, k;
    const uint64_t gg_was = agx_gg_bits();

    agx_gg_set(0x3f93d3dull);                                /* package 188's default: no FMTALL, so the format table of the front knows no typeless member */
    fx_open(&x);
    for (k = 0; k < 4; k++) {
        mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_DEFAULT, k < 2 ? AGX_D11_BIND_DS : AGX_D11_BIND_SRV, 8, 4, 1, 1, 1, fmts[k]);
        c.init_data = src; c.init_row_pitch = 8 * (k < 2 ? 2 : 4);
        CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
        CHECK(r.magic != 0);
        agx_d11_res_destroy(&x.d, &r);
    }
    fx_close(&x);
    agx_gg_set(gg_was);
}

/* TYPELESS: the CPU paths take the family's bytes: initial data and UpdateSubresource of a typeless GPU target, Map of a typeless STAGING texture (the rows of R8G8B8A8_UNORM's STAGING copy) */
TEST(typeless_cpu_paths_use_the_family_bytes)
{
    static uint8_t init[64 * 64 * 4];
    fx x;
    agx_d11_create c;
    agx_d11_res r, st, ty;
    agx_d11_mapped m, mt;
    unsigned i;

    for (i = 0; i < sizeof init; i++)
        init[i] = (uint8_t)(i * 7u);
    agx_gg_set(AGX_GG_DEFAULT);
    fx_open(&x);
    mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 27);
    c.init_data = init; c.init_row_pitch = 64 * 4;
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(agx_d11_res_memonly(&r), 0);
    CHECK_EQ(agx_d11_update(&x.d, &r, 0, NULL, init, 64 * 4, 0, 0), 0);
    mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_STAGING, 0, 16, 16, 1, 1, 1, 27);
    c.cpu_access = 0x30000u;
    CHECK_EQ(agx_d11_res_create(&x.d, &st, &c), 0);
    CHECK_EQ(agx_d11_res_memonly(&st), 0);
    c.dxgi_format = 28;
    CHECK_EQ(agx_d11_res_create(&x.d, &ty, &c), 0);
    CHECK_EQ(agx_d11_map(&x.d, &st, 0, AGX_D11_MAP_READWRITE, 0, &m), 0);
    CHECK_EQ(agx_d11_map(&x.d, &ty, 0, AGX_D11_MAP_READWRITE, 0, &mt), 0);
    CHECK_EQ(m.row_pitch, mt.row_pitch);
    CHECK_EQ(st.cur->size, ty.cur->size);
    CHECK_EQ(agx_d11_unmap(&x.d, &st, 0), 0);
    CHECK_EQ(agx_d11_unmap(&x.d, &ty, 0), 0);
    agx_d11_res_destroy(&x.d, &ty);
    agx_d11_res_destroy(&x.d, &st);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
    agx_gg_set(AGX_GG_DEFAULT);
}

/* TYPELESS: ResolveSubresource of two R8G8B8A8_TYPELESS textures as the format it names.  MSTYPE: the pass may have rendered the source through another view (rtv sRGB, resolve UNORM: Wine
 * multisample_resolve cases 16 / 17): it folds, the pass keeps its format and the resolve format is recorded in ms.res_dxgi (read by the generator for the destination's sRGB marks); the 4 typeless fails
 * of P197 were these cases dropped (the destination stayed at its zero pre-fill) */
TEST(typeless_msaa_resolve_folds_as_the_named_format)
{
    float clr[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    fx x;
    agx_d11_create c, cd;
    agx_d11_res ms, dst;
    agx_d11_view *v;
    agx_ir_pass ip;

    agx_gg_set(AGX_GG_DEFAULT | AGX_GG_MSAA | AGX_GG_GPUCLEAR);
    fx_open(&x);
    mk_ms(&c, 4);
    c.dxgi_format = 27;
    mk_rt(&cd, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 27);
    CHECK_EQ(agx_d11_res_create(&x.d, &ms, &c), 0);
    CHECK_EQ(agx_d11_res_create(&x.d, &dst, &cd), 0);
    CHECK_EQ(ms.cur->msaa, 4);
    v = mk_view_sub(&ms, 0, 0, 1);
    v->d.format = 29;
    CHECK_EQ(agx_d11_clear_view(&x.ctx, v, clr, NULL, 0), 0);
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 1);
    CHECK_EQ(agx_d11_resolve_msaa(&x.ctx, dst.cur, ms.cur, 29), 0);
    CHECK_EQ(agx_cl_get_pass(&x.ctx.list.cl, 0, &ip), 0);
    CHECK_EQ(ip.ex.rt[0].ms.res_on, 1);
    CHECK_EQ(ip.ex.rt[0].ms.res_va, dst.cur->va);
    CHECK_EQ(ip.ex.rt[0].ms.res_dxgi, 29u);
    /* MSFOLD: no format named: the pass is not the stored member's (UNORM), so it is no fold; the late resolve is a Load / Resolve pass of the stored member (was refused) */
    CHECK_EQ(agx_d11_resolve_msaa(&x.ctx, dst.cur, ms.cur, 0), 0);
    CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 2);
    free(v);
    agx_d11_res_destroy(&x.d, &dst);
    agx_d11_res_destroy(&x.d, &ms);
    fx_close(&x);
    agx_gg_set(AGX_GG_DEFAULT);
}

/* MSTYPE: the four Wine multisample_resolve cases whose RTV format differs from the resolve format (16 / 17: rtv sRGB, resolve UNORM; 18 / 19: rtv UNORM, resolve sRGB), typeless source and destination: folded, the
 * pass target keeps the RTV's format, ms.res_dxgi is the resolve format.  A plain destination (TYPELESS2) folds too and is recorded in ms.res_nocomp. */
TEST(mstype_typeless_resolve_as_another_member_than_the_rtv_folds)
{
    static const uint32_t rtv[3][2] = { { 29, 28 }, { 28, 29 }, { 28, 28 } };   /* (RTV format, resolve format) */
    float clr[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    uint32_t t, variant;

    for (variant = 0; variant < 2; variant++)
        for (t = 0; t < 3; t++) {
            fx x;
            agx_d11_create c, cd;
            agx_d11_res ms, dst;
            agx_d11_view *v;
            agx_ir_pass ip;

            agx_gg_set(AGX_GG_DEFAULT | AGX_GG_MSAA | AGX_GG_GPUCLEAR | (variant ? AGX_GG_TYPELESS2 : 0));
            fx_open(&x);
            mk_ms(&c, 4);
            c.dxgi_format = 27;
            mk_rt(&cd, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 27);
            CHECK_EQ(agx_d11_res_create(&x.d, &ms, &c), 0);
            CHECK_EQ(agx_d11_res_create(&x.d, &dst, &cd), 0);
            CHECK_EQ(dst.cur->nocomp, variant ? 1 : 0);          /* TYPELESS2: the typeless destination is plain */
            v = mk_view_sub(&ms, 0, 0, 1);
            v->d.format = rtv[t][0];
            CHECK_EQ(agx_d11_clear_view(&x.ctx, v, clr, NULL, 0), 0);
            CHECK_EQ(agx_d11_resolve_msaa(&x.ctx, dst.cur, ms.cur, rtv[t][1]), 0);
            CHECK_EQ(agx_cl_get_pass(&x.ctx.list.cl, 0, &ip), 0);
            CHECK_EQ(ip.ex.rt[0].ms.res_on, 1);
            CHECK_EQ(ip.ex.rt[0].dxgi_format, rtv[t][0]);          /* the pass keeps the RTV's view */
            CHECK_EQ(ip.ex.rt[0].ms.res_dxgi, rtv[t][1]);
            CHECK_EQ(ip.ex.rt[0].ms.res_nocomp, variant ? 1u : 0u);
            free(v);
            agx_d11_res_destroy(&x.d, &dst);
            agx_d11_res_destroy(&x.d, &ms);
            fx_close(&x);
        }
    agx_gg_set(AGX_GG_DEFAULT);
}

/* MSFOLD: Wine's alpha_to_coverage through the identity layer: a 3-target 4x pass, ResolveSubresource of target 0 folds, the readback of target 0 flushes the pass, then ResolveSubresource of targets 1 and 2
 * (`resolve.no_form` before): each builds a Load / Resolve pass in the new list.  With the MSAA bit clear the same calls are refused as before. */
TEST(msfold_a_late_resolve_after_the_flush_builds_a_load_resolve_pass)
{
    float clr[4] = { 0.25f, 0.5f, 0.75f, 1.0f };

    for (uint32_t bit = 0; bit < 2; bit++) {
        fx x;
        agx_d11_create c, cd;
        agx_d11_res ms[3], dst[3];
        agx_target t[3];
        agx_ir_pass ip;
        uint32_t k;

        agx_gg_set((AGX_GG_DEFAULT & ~AGX_GG_MSAA) | AGX_GG_GPUCLEAR | (bit ? AGX_GG_MSAA : 0));
        fx_open(&x);
        for (k = 0; k < 3; k++) {
            mk_ms(&c, 4);
            mk_rt(&cd, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);
            CHECK_EQ(agx_d11_res_create(&x.d, &ms[k], &c), 0);
            CHECK_EQ(agx_d11_res_create(&x.d, &dst[k], &cd), 0);
        }
        if (bit) {
            for (k = 0; k < 3; k++)
                CHECK_EQ(agx_d11_ident_target(ms[k].cur, &t[k]), 0);
            agx_cl_set_render_targets(&x.ctx.list.cl, 3, t, NULL);
            for (k = 0; k < 3; k++)
                agx_cl_clear_rtv(&x.ctx.list.cl, &t[k], clr);
            agx_cl_draw(&x.ctx.list.cl, 3, 1, 0, 0);
            agx_d11_op_recorded(&x.ctx, 1);
            CHECK_EQ(agx_d11_resolve_msaa(&x.ctx, dst[0].cur, ms[0].cur, 0), 0);
            CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 1);
            agx_d11_flush(&x.ctx, AGX_D11_FR_DESTROY);                            /* the readback of target 0 */
            CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 0);
            for (k = 1; k <= 2; k++) {
                CHECK_EQ(agx_d11_resolve_msaa(&x.ctx, dst[k].cur, ms[k].cur, 0), 0);
                CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), (int)k);
                CHECK_EQ(agx_cl_get_pass(&x.ctx.list.cl, k - 1, &ip), 0);
                CHECK_EQ(ip.draw_count, 0u);
                CHECK_EQ(ip.ex.rt_load[0], AGX_LOAD_LOAD);
                CHECK_EQ(ip.ex.rt[0].gpu_va, ms[k].cur->va);
                CHECK_EQ(ip.ex.rt[0].ms.res_on, 1u);
                CHECK_EQ(ip.ex.rt[0].ms.res_va, dst[k].cur->va);
                CHECK_EQ(ip.ex.rt[0].ms.res_dxgi, 28u);
                CHECK(dst[k].cur->use_list == x.ctx.list_id && (dst[k].cur->use_bits & (1u << AGX_D11_A_GW)) != 0);
            }
        } else {
            CHECK_EQ(agx_d11_resolve_msaa(&x.ctx, dst[1].cur, ms[1].cur, 0), -1);   /* bit clear: not served, as before */
            CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 0);
        }
        agx_d11_flush(&x.ctx, AGX_D11_FR_DESTROY);
        for (k = 0; k < 3; k++) {
            agx_d11_res_destroy(&x.d, &dst[k]);
            agx_d11_res_destroy(&x.d, &ms[k]);
        }
        fx_close(&x);
    }
    agx_gg_set(AGX_GG_DEFAULT);
}

/* MSTYPE: a plain MS surface is never folded; without TYPELESS2 a plain flag cannot exist, with the bit clear the output is the old one (res_nocomp 0) */
TEST(mstype_typed_resolve_records_no_plain_flag)
{
    float clr[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    fx x;
    agx_d11_create c, cd;
    agx_d11_res ms, dst;
    agx_d11_view *v;
    agx_ir_pass ip;

    agx_gg_set(AGX_GG_DEFAULT | AGX_GG_MSAA | AGX_GG_GPUCLEAR);
    fx_open(&x);
    mk_ms(&c, 4);
    c.dxgi_format = 28;
    mk_rt(&cd, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &ms, &c), 0);
    CHECK_EQ(agx_d11_res_create(&x.d, &dst, &cd), 0);
    v = mk_view_sub(&ms, 0, 0, 1);
    CHECK_EQ(agx_d11_clear_view(&x.ctx, v, clr, NULL, 0), 0);
    CHECK_EQ(agx_d11_resolve_msaa(&x.ctx, dst.cur, ms.cur, 0), 0);
    CHECK_EQ(agx_cl_get_pass(&x.ctx.list.cl, 0, &ip), 0);
    CHECK_EQ(ip.ex.rt[0].ms.res_dxgi, 28u);
    CHECK_EQ(ip.ex.rt[0].ms.res_nocomp, 0u);
    free(v);
    agx_d11_res_destroy(&x.d, &dst);
    agx_d11_res_destroy(&x.d, &ms);
    fx_close(&x);
    agx_gg_set(AGX_GG_DEFAULT);
}

/* MSAAFIX6: Wine multisample_resolve at its real size: a 4x 640x480 target cleared, ResolveSubresource into a 640x480 render target, CopyResource to a STAGING texture.  The resolve destination is read
 * back by the same ops as a plain cleared render target: one pass (the resolve folded in), then one post copy that decodes the compressed destination after the pass, the destination marked GPU-written. */
static void msr_ops(fx *x, uint32_t *kinds, uint32_t *n)
{
    *n = x->ctx.list.cl.count < 8u ? x->ctx.list.cl.count : 8u;
    for (uint32_t i = 0; i < *n; i++)
        kinds[i] = x->ctx.list.cl.ops[i].kind;
}

TEST(msaafix6_the_resolve_destination_reads_back_like_a_plain_target)
{
    float clr[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    uint32_t kinds[2][8], n[2], variant;

    for (variant = 0; variant < 2; variant++) {
        fx x;
        agx_d11_create c, cd, cs;
        agx_d11_res ms, dst, stg;
        agx_d11_view *v;
        agx_copy_resource cr;
        uint32_t i;

        agx_gg_set(AGX_GG_DEFAULT | AGX_GG_MSAA | AGX_GG_GPUCLEAR);
        fx_open(&x);
        mk_rt(&c, AGX_D11_BIND_RT, 28);
        c.width = 640; c.height = 480; c.samples = 4;
        mk_rt(&cd, AGX_D11_BIND_RT, 28);
        cd.width = 640; cd.height = 480;
        mk_tex(&cs, AGX_D11_USAGE_STAGING, 0, 640, 480);
        cs.dxgi_format = 28;
        CHECK_EQ(agx_d11_res_create(&x.d, &ms, &c), 0);
        CHECK_EQ(agx_d11_res_create(&x.d, &dst, &cd), 0);
        CHECK_EQ(agx_d11_res_create(&x.d, &stg, &cs), 0);
        v = mk_view_sub(variant ? &dst : &ms, 0, 0, 1);
        CHECK_EQ(agx_d11_clear_view(&x.ctx, v, clr, NULL, 0), 0);
        if (!variant)
            CHECK_EQ(agx_d11_resolve_msaa(&x.ctx, dst.cur, ms.cur, 0), 0);
        CHECK(dst.cur->use_list == x.ctx.list_id && (dst.cur->use_bits & (1u << AGX_D11_A_GW)) != 0);   /* marked GPU-written in the open list */
        CHECK_EQ(agx_d11_copy(&x.ctx, stg.cur, dst.cur, NULL), 0);
        msr_ops(&x, kinds[variant], &n[variant]);
        CHECK_EQ(agx_cl_pass_count(&x.ctx.list.cl), 1);
        CHECK_EQ(ops_of(&x, AGX_OP_COPY_RESOURCE), 1);
        for (i = 0; i < x.ctx.list.cl.count; i++)
            if (x.ctx.list.cl.ops[i].kind == AGX_OP_COPY_RESOURCE) {
                cr = x.ctx.list.cl.ops[i].u.copy_res;
                CHECK(agx_front_copy_is_post(&cr));                  /* decoded after the passes (the fence the submission waits for) */
                CHECK(!agx_front_copy_is_blit(x.front, &cr));
                CHECK_EQ(cr.src_layout, AGX_LAYOUT_COMPRESSED);
                CHECK_EQ(cr.dst_layout, AGX_LAYOUT_LINEAR);
                CHECK_EQ(cr.src_resource_id, dst.cur->id);
                CHECK(i + 1 == x.ctx.list.cl.count);                 /* behind the pass in the list */
            }
        agx_d11_flush(&x.ctx, AGX_D11_FR_DESTROY);
        free(v);
        agx_d11_res_destroy(&x.d, &stg);
        agx_d11_res_destroy(&x.d, &dst);
        agx_d11_res_destroy(&x.d, &ms);
        fx_close(&x);
        agx_gg_set(AGX_GG_DEFAULT);
    }
    CHECK_EQ(n[0], n[1]);
    for (uint32_t i = 0; i < n[0] && i < n[1]; i++)
        CHECK_EQ(kinds[0][i], kinds[1][i]);                          /* the resolve case and the plain target: the same op sequence */
}

/* MSAAFIX6: the decoder reads a destination the GPU wrote in a store-and-resolve.  Apple's g6_ms4_sar640 resolve texture (d001, 0x144000 bytes: data 0x140000 + tag plane 0x4000, tag 0x03 solid /
 * 0x7f raw / compressed) through agx_fbc_decode: the capture's own checks (background 32 64 96 255 at 608,24; A 255 20 40 255 at 96,408; B 20 255 100 255 at 320,144 and 256,312).  Skipped when the
 * capture is not on this host. */
TEST(msaafix6_the_decoder_reads_apples_resolve_destination)
{
    static const char path[] = "./scratch/agxcap-m5-2026-11-28-g6/scenes/g6_ms4_sar640/d001/iokit-00010cb78000-144000.bin";
    static const struct { uint32_t x, y; uint8_t px[4]; } want[4] = { { 608, 24, { 32, 64, 96, 255 } }, { 96, 408, { 255, 20, 40, 255 } }, { 320, 144, { 20, 255, 100, 255 } }, { 256, 312, { 20, 255, 100, 255 } } };
    struct agx_fbc_surf s;
    struct agx_fbc_stats st;
    FILE *fp = fopen(path, "rb");
    uint8_t *buf, *out;
    uint32_t i;

    if (!fp) {
        agx_skip("the g6_ms4_sar640 capture is not on this host");
        return;
    }
    buf = (uint8_t *)malloc(0x144000);
    out = (uint8_t *)malloc(640u * 480u * 4u);
    CHECK_EQ(fread(buf, 1, 0x144000, fp), 0x144000u);
    fclose(fp);
    memset(&st, 0, sizeof st);
    CHECK_EQ(agx_fbc_layout(&s, 640, 480, AGX_FBC_RGBA8, 1, 1), 0);
    CHECK_EQ(s.data_bytes, 0x140000u);
    CHECK_EQ(s.tag_bytes, 0x4000u);
    CHECK_EQ(agx_fbc_decode(&s, buf, s.data_bytes, buf + s.data_bytes, s.tag_bytes, out, 640u * 480u * 4u, &st), 0);
    CHECK_EQ(st.unknown, 0u);
    for (i = 0; i < 4; i++)
        CHECK(memcmp(out + ((size_t)want[i].y * 640u + want[i].x) * 4u, want[i].px, 4) == 0);
    free(buf);
    free(out);
}

/* MSAAFIX6: a compressed target the GPU never wrote (the driver's pre-fill: every tag the raw record, data zero) reads back as zeros.  With the MSAA bit the readback says so once per resource;
 * with the bit clear the log is as before */
TEST(msaafix6_a_readback_of_an_unwritten_target_is_named)
{
    for (int bit = 0; bit < 2; bit++) {
        fx x;
        agx_d11_create c, cs;
        agx_d11_res dst, stg;

        agx_gg_set((AGX_GG_DEFAULT & ~AGX_GG_MSAA) | (bit ? AGX_GG_MSAA : 0));
        fx_open(&x);
        mk_rt(&c, AGX_D11_BIND_RT, 28);
        c.width = 640; c.height = 480;
        mk_tex(&cs, AGX_D11_USAGE_STAGING, 0, 640, 480);
        cs.dxgi_format = 28;
        CHECK_EQ(agx_d11_res_create(&x.d, &dst, &c), 0);
        CHECK_EQ(agx_d11_res_create(&x.d, &stg, &cs), 0);
        CHECK_EQ(agx_d11_copy(&x.ctx, stg.cur, dst.cur, NULL), 0);
        agx_d11_flush(&x.ctx, AGX_D11_FR_FLUSH);
        CHECK_EQ(flog_count("the GPU never wrote this target"), bit ? 1u : 0u);
        agx_d11_res_destroy(&x.d, &stg);
        agx_d11_res_destroy(&x.d, &dst);
        fx_close(&x);
        agx_gg_set(AGX_GG_DEFAULT);
    }
}

/* ---- LAYOUT3D (AGX_GG_LAYOUT3D): 3-D textures and arrays / chains bound as render targets in Apple's packed layout (G4B R3), without RTVIEW ---- */
static void l3d_srv(agx_d11_res *r, uint32_t vdim, uint32_t mip, uint32_t nmips, uint32_t first, uint32_t n, uint32_t w[8])
{
    agx_d11_view *v = (agx_d11_view *)calloc(1, sizeof *v);
    agx_d11_view_desc d;
    const agx_srv *s;

    memset(&d, 0, sizeof d);
    d.kind = AGX_D11_VK_SRV; d.vdim = vdim; d.mip = mip; d.nmips = nmips; d.first_slice = first; d.nslices = n; d.is_array = n > 1;
    agx_d11_view_init(v, r, &d);
    s = agx_d11_view_srv(v);
    memset(w, 0, 8 * sizeof w[0]);
    if (s && s->desc_valid)
        memcpy(w, s->desc, 8 * sizeof w[0]);
    free(v);
}

static uint64_t l3d_va(uint32_t lo, uint32_t hi) { return (((uint64_t)(hi & 0xfffu) << 32) | lo) << 4; }

/* the SRV read states of the three shapes equal the g5 captures' whole-allocation states (D1+0x20 of g5_rtv_slice_load / _3d_load / _arrmip, at this allocation's VA); bit clear: memory-only */
TEST(layout3d_shapes_take_the_captured_packed_layout_and_read_states)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a;
    uint32_t w[8];

    agx_gg_set(AGX_GG_DEFAULT);
    fx_open(&x);
    mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 32, 32, 1, 1, 6, 28);   /* g5_rtv_slice_load */
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->rtview, 1); CHECK_EQ(a.cur->l3d, 1); CHECK_EQ(agx_d11_res_memonly(&a), 0);
    CHECK_EQ(a.cur->size, 0x8000u);                                   /* 6 x 0x1000 + 6 x 0x80 tags */
    l3d_srv(&a, AGX_D11_DIM_TEX2D, 0, 1, 0, 6, w);
    CHECK_EQ(w[0], 0xf6880a23u); CHECK_EQ(w[1], 0x2000f801u); CHECK_EQ(w[3] & ~0xfffu, 0x80014000u);
    CHECK_EQ(l3d_va(w[2], w[3]), a.cur->va); CHECK_EQ(l3d_va(w[4], w[5]), a.cur->va + 0x6000u);
    agx_d11_res_destroy(&x.d, &a);

    mk_shape(&c, AGX_D11_DIM_TEX3D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 32, 32, 4, 1, 1, 28);   /* g5_rtv_3d_load */
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->l3d, 1);
    l3d_srv(&a, AGX_D11_DIM_TEX3D, 0, 1, 0, 0, w);
    CHECK_EQ(w[0], 0xf6880a25u); CHECK_EQ(w[1], 0x2000f801u); CHECK_EQ(w[3] & ~0xfffu, 0x8000c000u);
    CHECK_EQ(l3d_va(w[4], w[5]), a.cur->va + 0x4000u);
    agx_d11_res_destroy(&x.d, &a);

    mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 32, 32, 1, 2, 2, 28);   /* g5_rtv_arrmip */
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->l3d, 1);
    l3d_srv(&a, AGX_D11_DIM_TEX2D, 1, 1, 0, 2, w);                     /* D1+0x20: levels 1..1 */
    CHECK_EQ(w[0], 0xf6880a23u); CHECK_EQ(w[1], 0x3000f801u); CHECK_EQ(w[3] & ~0xfffu, 0x80004000u); CHECK_EQ(w[5] & ~0xfffu, 0x00011000u);
    CHECK_EQ(l3d_va(w[4], w[5]), a.cur->va + 0x3000u);
    agx_d11_res_destroy(&x.d, &a);

    mk_shape(&c, AGX_D11_DIM_TEX3D, AGX_D11_USAGE_STAGING, 0, 32, 32, 32, 6, 1, 28);   /* staging 3-D: CPU memory by design */
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(agx_d11_res_memonly(&a), 1); CHECK(strncmp(a.cur->gpu_why, "STAGING", 7) == 0);
    agx_d11_res_destroy(&x.d, &a);
    mk_shape(&c, AGX_D11_DIM_TEX3D, AGX_D11_USAGE_DEFAULT, 0, 64, 64, 1, 1, 1, 28);    /* no bind flags: GPU-tiled */
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->tiled, 1);
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
    agx_gg_set(0);
}

static void l3d_pat(uint8_t *p, size_t n, uint32_t seed)
{
    for (size_t i = 0; i < n; i++)
        p[i] = (uint8_t)(seed * 37u + i * 13u + (i >> 7));
}

/* read subresource `sub` (w x h texels, rgba8) of `r` back through a one-level STAGING texture (the copy path of a readback) */
static int l3d_read(fx *x, agx_d11_res *r, uint32_t sub, uint32_t w, uint32_t h, uint32_t z, uint8_t *out)
{
    agx_d11_create c;
    agx_d11_res st;
    agx_d11_box b = { 0, 0, (int32_t)z, (int32_t)w, (int32_t)h, (int32_t)z + 1 };
    const agx_d11_ident *id;

    mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_STAGING, 0, w, h, 1, 1, 1, 28);
    if (agx_d11_res_create(&x->d, &st, &c) != 0)
        return -1;
    if (agx_d11_copy_mem(&x->d, &st, 0, 0, 0, 0, r, sub, &b, 0) != 1) {
        agx_d11_res_destroy(&x->d, &st);
        return -1;
    }
    id = st.cur;
    for (uint32_t y = 0; y < h; y++)
        memcpy(out + (size_t)y * w * 4, ident_bytes(x, id) + (uint64_t)y * id->pitch, (size_t)w * 4);
    agx_d11_res_destroy(&x->d, &st);
    return 0;
}

/* UpdateSubresource / copies / clears of the codec allocation: every subresource round-trips, and a write of (level 1, slice 1) of the arrmip shape touches only Apple's addresses of it
 * (data +0x2800..+0x2c00, tags +0x3180..+0x3200: G4DEC 5c L1 s1 +0x2800, slice 1 tags +0x3100, level 1 tags behind level 0's 0x80) */
TEST(layout3d_cpu_paths_round_trip_at_the_captured_addresses)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a, b;
    uint8_t src[32 * 32 * 4], got[32 * 32 * 4];

    agx_gg_set(AGX_GG_DEFAULT);
    fx_open(&x);
    mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 32, 32, 1, 2, 2, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->l3d, 1);
    l3d_pat(src, 16 * 16 * 4, 3);
    CHECK_EQ(agx_d11_update(&x.d, &a, 3, NULL, src, 16 * 4, 0, 0), 0);             /* sub 3 = level 1 + slice 1 x 2 levels */
    {
        const uint8_t *m = ident_bytes(&x, a.cur);
        unsigned outside = 0, inside = 0;

        for (uint32_t i = 0; i < 0x4000u; i++) {
            const int in = (i >= 0x2800u && i < 0x2c00u) || (i >= 0x3180u && i < 0x3200u);

            if (m[i] && !in)
                outside++;
            if (m[i] && in)
                inside++;
        }
        CHECK_EQ(outside, 0u);
        CHECK(inside > 0x300u);
    }
    for (uint32_t s = 0; s < 4; s++) {                                               /* every subresource: write, read back */
        const uint32_t n = (s & 1u) ? 16u : 32u;

        l3d_pat(src, (size_t)n * n * 4, 10 + s);
        CHECK_EQ(agx_d11_update(&x.d, &a, s, NULL, src, n * 4, 0, 0), 0);
    }
    for (uint32_t s = 0; s < 4; s++) {
        const uint32_t n = (s & 1u) ? 16u : 32u;

        l3d_pat(src, (size_t)n * n * 4, 10 + s);
        CHECK_EQ(l3d_read(&x, &a, s, n, n, 0, got), 0);
        CHECK_MEM(got, src, (size_t)n * n * 4);
    }
    {                                                                                /* a box of level 0 slice 1: the rest of the level is kept */
        agx_d11_box bx = { 5, 7, 0, 21, 19, 1 };
        uint8_t box[16 * 12 * 4], want[32 * 32 * 4];

        l3d_pat(box, sizeof box, 77);
        CHECK_EQ(agx_d11_update(&x.d, &a, 2, &bx, box, 16 * 4, 0, 0), 0);
        l3d_pat(want, sizeof want, 12);
        for (uint32_t y = 0; y < 12; y++)
            memcpy(want + ((size_t)(7 + y) * 32 + 5) * 4, box + (size_t)y * 16 * 4, 16 * 4);
        CHECK_EQ(l3d_read(&x, &a, 2, 32, 32, 0, got), 0);
        CHECK_MEM(got, want, sizeof want);
    }
    mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 32, 32, 1, 2, 2, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &b, &c), 0);
    CHECK_EQ(agx_d11_copy_mem(&x.d, &b, 0, 0, 0, 0, &a, 0, NULL, 1), 1);           /* CopyResource between two codec allocations */
    for (uint32_t s = 0; s < 4; s++) {
        const uint32_t n = (s & 1u) ? 16u : 32u;
        uint8_t ga[32 * 32 * 4];

        CHECK_EQ(l3d_read(&x, &a, s, n, n, 0, ga), 0);
        CHECK_EQ(l3d_read(&x, &b, s, n, n, 0, got), 0);
        CHECK_MEM(got, ga, (size_t)n * n * 4);
    }
    {                                                                                /* ClearRenderTargetView's CPU fill of level 1 slice 0 */
        const uint8_t pat[4] = { 0x11, 0x22, 0x33, 0x44 };

        CHECK_EQ(agx_d11_mem_fill(&x.d, &b, 1, 0, 0, pat, 4, NULL, 0), 0);
        CHECK_EQ(l3d_read(&x, &b, 1, 16, 16, 0, got), 0);
        for (uint32_t i = 0; i < 16 * 16; i++)
            CHECK_MEM(got + 4 * i, pat, 4);
    }
    agx_d11_res_destroy(&x.d, &b);
    agx_d11_res_destroy(&x.d, &a);

    mk_shape(&c, AGX_D11_DIM_TEX3D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 32, 32, 4, 1, 1, 28);   /* g5_rtv_3d_load: plane z at +0x1000 z */
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    {
        static uint8_t vol[4][32 * 32 * 4];
        const uint8_t *m;
        unsigned outside = 0;

        for (uint32_t z = 0; z < 4; z++)
            l3d_pat(vol[z], sizeof vol[z], 40 + z);
        {
            agx_d11_box bx = { 0, 0, 2, 32, 32, 3 };                                 /* plane 2 only */

            CHECK_EQ(agx_d11_update(&x.d, &a, 0, &bx, vol[2], 32 * 4, 32 * 32 * 4, 0), 0);
        }
        m = ident_bytes(&x, a.cur);
        for (uint32_t i = 0; i < 0x4000u + 4 * 0x80u; i++)
            if (m[i] && !((i >= 0x2000u && i < 0x3000u) || (i >= 0x4100u && i < 0x4180u)))
                outside++;
        CHECK_EQ(outside, 0u);                                                        /* data +0x2000, tags +0x4100 (the captured write state of plane 2) */
        CHECK_EQ(agx_d11_update(&x.d, &a, 0, NULL, vol, 32 * 4, 32 * 32 * 4, 0), 0);
        for (uint32_t z = 0; z < 4; z++) {
            CHECK_EQ(l3d_read(&x, &a, 0, 32, 32, z, got), 0);
            CHECK_MEM(got, vol[z], sizeof vol[z]);
        }
    }
    agx_d11_res_destroy(&x.d, &a);

    mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 8, 8, 1, 4, 1, 28);   /* a plain chain (a side under 16 px): Morton texels */
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->l3d, 1);
    for (uint32_t l = 0; l < 4; l++) {
        const uint32_t n = 8u >> l;

        l3d_pat(src, (size_t)n * n * 4, 90 + l);
        CHECK_EQ(agx_d11_update(&x.d, &a, l, NULL, src, n * 4, 0, 0), 0);
    }
    for (uint32_t l = 0; l < 4; l++) {
        const uint32_t n = 8u >> l;

        l3d_pat(src, (size_t)n * n * 4, 90 + l);
        CHECK_EQ(l3d_read(&x, &a, l, n, n, 0, got), 0);
        CHECK_MEM(got, src, (size_t)n * n * 4);
    }
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
    agx_gg_set(0);
}

/* LAYOUT3D + RTVIEW: the same allocation renders through RTVIEW's view (the G4B words) and keeps the codec CPU paths */
TEST(layout3d_with_rtview_renders_the_view_and_keeps_the_cpu_paths)
{
    fx x;
    agx_d11_create c;
    agx_d11_res a;
    agx_d11_view *rtv;
    uint8_t src[16 * 16 * 4], got[16 * 16 * 4];

    agx_gg_set(AGX_GG_DEFAULT);
    fx_open(&x);
    mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 32, 32, 1, 2, 2, 28);
    CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
    CHECK_EQ(a.cur->l3d, 1);
    rtv = mk_view_sub(&a, 1, 1, 1);
    {
        const agx_target *t = agx_d11_view_target(rtv);

        CHECK(t != NULL);
        if (t) {
            CHECK_EQ(t->rtv.base_off + t->rtv.level_off, 0x2800u);
            CHECK_EQ(t->rtv.tag_off, 0x3100u);
        }
    }
    free(rtv);
    l3d_pat(src, sizeof src, 5);
    CHECK_EQ(agx_d11_update(&x.d, &a, 3, NULL, src, 16 * 4, 0, 0), 0);
    CHECK_EQ(l3d_read(&x, &a, 3, 16, 16, 0, got), 0);
    CHECK_MEM(got, src, sizeof src);
    agx_d11_res_destroy(&x.d, &a);
    fx_close(&x);
    agx_gg_set(0);
}

/* ---- RTVFIX3: P191 C2 (RTVIEW 0x200): render_target_views and generate_mips removed the device.  cdb (rtvfix3 a-*.cdb.txt): `d3d11 device error 0x80070057` on UpdateSubresource of the
 * 32x32 RGBA8 4-slice RTVIEW array (render_target_views test 4) and of the 32x32 4-slice 6-level chain (generate_mips resource type 2), then "D3D11: Removing Device" and the test's NULL
 * texture (c0000005 in d3d11_test.exe).  agx_d11_update's texture branch refused an array that is not LINEAR.  Fix: with RTVIEW the rtview allocation's CPU side is LAYOUT3D's codec (l3d) at
 * the packed layout its views render into */

/* the P191 shapes: {dim, w, h, depth, mips, array} */
static const uint32_t rtvfix3_shapes[][6] = {
    { AGX_D11_DIM_TEX2D, 32, 32, 1, 1, 4 },   /* render_target_views tests 4..9 */
    { AGX_D11_DIM_TEX2D, 32, 32, 1, 6, 4 },   /* generate_mips resource type 2 (MipLevels 0 = 6) */
    { AGX_D11_DIM_TEX2D, 32, 32, 1, 2, 2 },   /* render_target_views tests 10..14 */
    { AGX_D11_DIM_TEX2D, 32, 32, 1, 2, 1 },   /* render_target_views tests 0..3 */
    { AGX_D11_DIM_TEX3D, 32, 32, 4, 1, 1 },
    { AGX_D11_DIM_TEX3D, 32, 32, 8, 3, 1 },
};

static uint32_t rtvfix3_nsub(const uint32_t *s) { return s[0] == AGX_D11_DIM_TEX3D ? s[4] : s[4] * s[5]; }

/* level / first slice / slices of subresource `sub` (a 3-D subresource is a level with all of its slices) */
static void rtvfix3_sub(const uint32_t *s, uint32_t sub, uint32_t *lv, uint32_t *sl, uint32_t *nz)
{
    if (s[0] == AGX_D11_DIM_TEX3D) {
        *lv = sub; *sl = 0; *nz = s[3] >> sub ? s[3] >> sub : 1u;
    } else {
        *lv = sub % s[4]; *sl = sub / s[4]; *nz = 1;
    }
}

static void rtvfix3_make(fx *x, agx_d11_res *r, const uint32_t *s)
{
    agx_d11_create c;

    mk_shape(&c, s[0], AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, s[1], s[2], s[3], s[4], s[5], 28);
    CHECK_EQ(agx_d11_res_create(&x->d, r, &c), 0);
}

/* every subresource of every P191 shape: UpdateSubresource is not a device error and reads back (RTVIEW alone); with the bits clear the shapes stay memory-only and update as before */
TEST(rtvfix3_update_of_p191_rtview_shapes_is_no_device_error_and_reads_back)
{
    static uint8_t src[32 * 32 * 8 * 4], got[32 * 32 * 4];
    fx x;
    agx_d11_res a;

    {
        agx_gg_set(AGX_GG_DEFAULT);
        for (size_t i = 0; i < sizeof rtvfix3_shapes / sizeof rtvfix3_shapes[0]; i++) {
            const uint32_t *s = rtvfix3_shapes[i];

            fx_open(&x);
            rtvfix3_make(&x, &a, s);
            CHECK_EQ(a.cur->rtview, 1);
            CHECK_EQ(a.cur->l3d, 1);
            CHECK_EQ(agx_d11_res_memonly(&a), 0);
            for (uint32_t sub = 0; sub < rtvfix3_nsub(s); sub++) {
                uint32_t lv, sl, nz, w, h;

                rtvfix3_sub(s, sub, &lv, &sl, &nz);
                w = s[1] >> lv ? s[1] >> lv : 1u;
                h = s[2] >> lv ? s[2] >> lv : 1u;
                l3d_pat(src, (size_t)w * h * 4 * nz, 40 + sub);
                CHECK_EQ(agx_d11_update(&x.d, &a, sub, NULL, src, w * 4, w * h * 4, 0), 0);
            }
            {
                for (uint32_t sub = 0; sub < rtvfix3_nsub(s); sub++) {
                    uint32_t lv, sl, nz, w, h;

                    rtvfix3_sub(s, sub, &lv, &sl, &nz);
                    w = s[1] >> lv ? s[1] >> lv : 1u;
                    h = s[2] >> lv ? s[2] >> lv : 1u;
                    l3d_pat(src, (size_t)w * h * 4 * nz, 40 + sub);
                    for (uint32_t z = 0; z < nz; z++) {
                        CHECK_EQ(l3d_read(&x, &a, sub, w, h, z, got), 0);
                        CHECK_MEM(got, src + (size_t)z * w * h * 4, (size_t)w * h * 4);
                    }
                }
            }
            agx_d11_res_destroy(&x.d, &a);
            fx_close(&x);
        }
    }
    agx_gg_set(0);
}

/* RTVGEN: Wine test_clear_render_target_view_2d clears the views of a 5-slice 16 x 16 array (slices 0..4, 1..3, 2).  With RTVIEW the array is an rtview allocation, whose clear was dropped (no
 * AGX_GG_GPUCLEAR; a layered view has no target): PASS -> FAIL in package 195.  The clear is the CPU fill through the codec of each slice (agx_d11_clear_memonly), the slices of the view only */
TEST(rtvgen_clear_of_rtview_array_views_fills_the_codec_slices_of_the_view)
{
    static const uint32_t rtvgen_view[3][2] = { { 0, 5 }, { 1, 3 }, { 2, 1 } };
    static const float colour[3][4] = { { 0.0f, 0.0f, 1.0f, 0.5f }, { 0.0f, 1.0f, 0.0f, 0.5f }, { 0.1f, 0.5f, 0.3f, 0.75f } };
    uint8_t want[3][4];                                      /* the packer's own UNORM8 rounding of the floats */
    uint8_t got[16 * 16 * 4];
    const uint32_t shape[6] = { AGX_D11_DIM_TEX2D, 16, 16, 1, 1, 5 };
    uint64_t gsets[2] = { AGX_GG_DEFAULT, AGX_GG_DEFAULT | AGX_GG_GPUCLEAR };

    for (int i = 0; i < 3; i++)
        CHECK_EQ(agx_fmt_pack_rgba(agx_fmt_get(28), colour[i], want[i]), 4u);
    for (int g = 0; g < 2; g++) {
        fx x;
        agx_d11_res a;
        agx_d11_ctx *ctx;

        agx_gg_set(gsets[g]);
        fx_open(&x);
        rtvfix3_make(&x, &a, shape);
        CHECK_EQ(a.cur->rtview, 1);
        CHECK_EQ(a.cur->l3d, 1);
        ctx = (agx_d11_ctx *)calloc(1, sizeof *ctx);
        ctx->d11 = &x.d;
        for (int i = 0; i < 3; i++) {
            agx_d11_view v;
            agx_d11_view_desc d;

            memset(&d, 0, sizeof d);
            d.kind = AGX_D11_VK_RTV; d.nmips = 1; d.first_slice = rtvgen_view[i][0]; d.nslices = rtvgen_view[i][1]; d.is_array = 1; d.vdim = AGX_D11_DIM_TEX2D;
            agx_d11_view_init(&v, &a, &d);
            /* GPUCLEAR: a one-slice view has its GPU pass (not handled here), a layered view is the CPU fill either way */
            CHECK_EQ(agx_d11_clear_memonly(ctx, &v, 1, NULL, colour[i], NULL, 0), (g && d.nslices == 1u) ? 0 : 1);
        }
        for (uint32_t sl = 0; sl < 5; sl++) {
            int last = -1;

            for (int i = 0; i < 3; i++)                      /* the later clear of a slice wins */
                if (sl >= rtvgen_view[i][0] && sl < rtvgen_view[i][0] + rtvgen_view[i][1] && !(g && rtvgen_view[i][1] == 1u))
                    last = i;
            CHECK_EQ(l3d_read(&x, &a, sl, 16, 16, 0, got), 0);
            for (uint32_t px = 0; px < 16 * 16; px++) {
                static const uint8_t zero[4];

                CHECK_MEM(got + 4 * px, last < 0 ? zero : want[last], 4);
                if (memcmp(got + 4 * px, last < 0 ? zero : want[last], 4))
                    break;
            }
        }
        free(ctx);
        agx_d11_res_destroy(&x.d, &a);
        fx_close(&x);
    }
    agx_gg_set(0);
}

/* RTVSUB: the write side and the CPU side of GenerateMips address one place.  For every (slice, level >= 1) of the P196 chains the write state W names the slice's base and tag plane (words 2 / 3 and 4 of the
 * capture rows: base = (w3 & 0xfff) << 32 | w2, << 4; tag = w4 << 4) and the level field k, and the level views the RTV of that subresource uses (agx_d11_view_target: base_off, tag_off) name the SAME base and tag
 * plane: so a level the kernel writes is the level a staging readback decodes (the CPU codec packs by the same rtview geometry).  The source state B names level k - 1 of the same base and tag. */
TEST(rtvsub_genmips_write_state_and_rtv_target_name_the_same_base_and_tag)
{
    static const uint32_t shapes[][6] = {
        { AGX_D11_DIM_TEX2D, 64, 64, 1, 7, 1 },    /* generate_mips type 1, base level 1 (64 x 64, 7 levels) */
        { AGX_D11_DIM_TEX2D, 32, 32, 1, 6, 1 },    /* type 1, base level 0 */
        { AGX_D11_DIM_TEX2D, 32, 32, 1, 6, 4 },    /* type 2 (4 slices) */
        { AGX_D11_DIM_TEX2D, 64, 64, 1, 7, 4 },
    };
    const uint64_t va = 0x10010000000ull;

    agx_gg_set(AGX_GG_DEFAULT);
    for (size_t i = 0; i < sizeof shapes / sizeof shapes[0]; i++) {
        const uint32_t *s = shapes[i], layers = s[5];
        fx x;
        agx_d11_res a;

        fx_open(&x);
        rtvfix3_make(&x, &a, s);
        CHECK_EQ(a.cur->rtview, 1);
        for (uint32_t k = 1; k < s[4]; k++)
            for (uint32_t sl = 0; sl < layers; sl++) {
                uint8_t b8[32], a8[32], w8[32];
                uint32_t b[8], aa[8], w[8];
                agx_d11_view *rd = mk_view_sub(&a, k - 1u, sl, 1), *wr = mk_view_sub(&a, k, sl, 1);
                const agx_target *tr = agx_d11_view_target(rd), *tw = agx_d11_view_target(wr);

                CHECK_EQ(agx_d11_genmips_states(28, s[1], s[2], layers, s[4], sl, k, va, b8, a8, w8), 0);
                memcpy(b, b8, 32); memcpy(aa, a8, 32); memcpy(w, w8, 32);
                CHECK(tr != NULL && tw != NULL);
                if (tr && tw) {
                    const uint64_t wbase = ((uint64_t)(w[3] & 0xfffu) << 32 | w[2]) << 4, wtag = ((uint64_t)(w[3] & 0xfffu) << 32 | w[4]) << 4;
                    const uint64_t bbase = ((uint64_t)(b[3] & 0xfffu) << 32 | b[2]) << 4, btag = ((uint64_t)(b[3] & 0xfffu) << 32 | b[4]) << 4;

                    CHECK_EQ(wbase, va + tw->rtv.base_off);          /* the slice's base: the one the RTV renders to and the codec packs from */
                    CHECK_EQ(wtag, va + tw->rtv.tag_off);            /* the slice's tag plane start (the level's tags sit level_tag_off behind it) */
                    CHECK_EQ(bbase, wbase);
                    CHECK_EQ(btag, wtag);
                    CHECK_EQ(w[5] >> 12 & 0xfu, k);                  /* write state: the level field = the destination level */
                    CHECK_EQ(w[5] >> 16 & 0xfu, s[4] - 1u);          /* levels_m1 */
                    CHECK_EQ(aa[5] >> 12 & 0xfu, k);
                    CHECK_EQ(b[5] >> 12 & 0xfu, k - 1u);             /* source: level k - 1 only */
                    CHECK_EQ(b[5] >> 16 & 0xfu, k - 1u);
                    CHECK_EQ(tw->rtv.level, k);
                    CHECK_EQ(tr->rtv.tag_off, tw->rtv.tag_off);
                    CHECK(tw->rtv.level_off != tr->rtv.level_off);
                }
                free(rd);
                free(wr);
            }
        agx_d11_res_destroy(&x.d, &a);
        fx_close(&x);
    }
    agx_gg_set(0);
}

/* the two layout paths agree: a CPU write of (level, slice) lands only in the data and tag bytes the RTV of that subresource names (G4B's view: base_off + level_off for level_bytes, the level's
 * tags at tag_off + level_tag_off), and RTVIEW alone and RTVIEW | LAYOUT3D give the same allocation bytes */
TEST(rtvfix3_cpu_writes_land_where_the_rtv_of_the_subresource_renders)
{
    static uint8_t src[32 * 32 * 8 * 4], img[2][0x40000];
    fx x;
    agx_d11_res a;

    for (size_t i = 0; i < sizeof rtvfix3_shapes / sizeof rtvfix3_shapes[0]; i++) {
        const uint32_t *s = rtvfix3_shapes[i];

        for (uint32_t sub = 0; sub < rtvfix3_nsub(s); sub++) {
            uint32_t lv, sl, nz, w, h;
            uint64_t size = 0;

            rtvfix3_sub(s, sub, &lv, &sl, &nz);
            w = s[1] >> lv ? s[1] >> lv : 1u;
            h = s[2] >> lv ? s[2] >> lv : 1u;
            for (int bits = 0; bits < 2; bits++) {
                agx_gg_set(AGX_GG_DEFAULT);
                fx_open(&x);
                rtvfix3_make(&x, &a, s);
                CHECK_EQ(a.cur->l3d, 1);
                size = a.cur->size;
                l3d_pat(src, (size_t)w * h * 4 * nz, 7 + sub);
                CHECK_EQ(agx_d11_update(&x.d, &a, sub, NULL, src, w * 4, w * h * 4, 0), 0);
                CHECK(size <= sizeof img[0]);
                if (size <= sizeof img[0])
                    memcpy(img[bits], ident_bytes(&x, a.cur), (size_t)size);
                if (bits == 0)
                    for (uint32_t z = 0; z < nz; z++) {
                        agx_d11_view *rtv = mk_view_sub(&a, lv, sl + z, 1);
                        const agx_target *t = agx_d11_view_target(rtv);

                        CHECK(t != NULL);
                        if (t && size <= sizeof img[0]) {
                            const uint64_t d0 = t->rtv.base_off + t->rtv.level_off, d1 = d0 + t->rtv.level_bytes;
                            const uint64_t g0 = t->rtv.tag_off + t->rtv.level_tag_off;
                            uint64_t in_data = 0, in_tag = 0;

                            for (uint64_t o = 0; o < size; o++) {
                                if (!img[0][o])
                                    continue;
                                if (o >= d0 && o < d1)
                                    in_data++;
                                else if (o >= g0 && o < g0 + 0x80u)
                                    in_tag++;
                            }
                            CHECK(in_data > 0);
                            if (t->rtv.level_comp && agx_gen1_rt_compressed(s[1], s[2]))
                                CHECK(in_tag > 0);
                        }
                        free(rtv);
                    }
                agx_d11_res_destroy(&x.d, &a);
                fx_close(&x);
            }
            CHECK_MEM(img[0], img[1], (size_t)size);
            {                                                                  /* no byte outside the views of this subresource */
                agx_gg_set(AGX_GG_DEFAULT);
                fx_open(&x);
                rtvfix3_make(&x, &a, s);
                for (uint64_t o = 0; o < size; o++) {
                    int inside = 0;

                    if (!img[0][o])
                        continue;
                    for (uint32_t z = 0; z < nz && !inside; z++) {
                        agx_d11_view *rtv = mk_view_sub(&a, lv, sl + z, 1);
                        const agx_target *t = agx_d11_view_target(rtv);

                        if (t) {
                            const uint64_t d0 = t->rtv.base_off + t->rtv.level_off, g0 = t->rtv.tag_off + t->rtv.level_tag_off;

                            inside = (o >= d0 && o < d0 + t->rtv.level_bytes) || (o >= g0 && o < g0 + 0x80u);
                        }
                        free(rtv);
                    }
                    if (!inside) {
                        fprintf(stderr, "shape %zu sub %u: byte +0x%llx outside the views\n", i, sub, (unsigned long long)o);
                        CHECK(inside);
                        break;
                    }
                }
                agx_d11_res_destroy(&x.d, &a);
                fx_close(&x);
            }
        }
    }
    agx_gg_set(0);
}

/* an rtview allocation of a format the CPU codec has no form for (RTFMT's extra rows): UpdateSubresource writes nothing and is counted, never a device error (it removed the device before);
 * the 3-D views of a codec allocation name their range only with LAYOUT3D (with RTVIEW alone they stay null views, as in package 191) */
TEST(rtvfix3_codecless_rtview_update_is_skipped_and_3d_view_ranges_stay_layout3d)
{
    static const uint32_t cand[] = { 16, 17, 18, 26 };   /* GGRETIRE3: FMTALL is unconditional, the formats left without a codec are the render rows with no proven class */
    uint8_t src[32 * 32 * 16];
    fx x;
    agx_d11_res a;
    agx_d11_create c;
    unsigned tried = 0;

    memset(src, 0x5a, sizeof src);
    agx_gg_set(AGX_GG_D202);
    for (size_t i = 0; i < sizeof cand / sizeof cand[0]; i++) {
        unsigned fbc;

        if (agx_front_rt_fbc_format(cand[i], &fbc) == 0)
            continue;
        fx_open(&x);
        mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 32, 32, 1, 1, 4, cand[i]);
        if (agx_d11_res_create(&x.d, &a, &c) == 0) {
            if (a.cur->rtview) {
                unsigned long long t0 = agx_skip_total();

                tried++;
                CHECK_EQ(a.cur->l3d, 0);
                for (uint32_t sub = 0; sub < 4; sub++)
                    CHECK_EQ(agx_d11_update(&x.d, &a, sub, NULL, src, 32 * 16, 0, 0), 0);
                CHECK_EQ(agx_skip_total() - t0, 4ull);
            }
            agx_d11_res_destroy(&x.d, &a);
        }
        fx_close(&x);
    }
    (void)tried;                                          /* GGRETIRE3: no codecless render-target view shape is left to try; the 3-D view checks below remain */
    for (int bits = 0; bits < 2; bits++) {
        agx_gg_set(AGX_GG_D202);
        fx_open(&x);
        rtvfix3_make(&x, &a, rtvfix3_shapes[4]);
        CHECK_EQ(agx_d11_res_l3d(&a), 1);
        CHECK_EQ(agx_d11_res_l3d_views(&a), 1);
        agx_d11_res_destroy(&x.d, &a);
        fx_close(&x);
    }
    agx_gg_set(0);
}

static void on_err_rb(void *u, int e) { (void)u; (void)e; }

/* TYPELESS2 (G6DEC 2): a typeless colour render-target texture is a plain twiddled allocation (no tag plane written or read), its views (SRV sRGB, RTV UNORM / sRGB / uint) carry the flag into the target and
 * read states, the front's CPU codecs (UpdateSubresource, copy to STAGING = readback) use the plain layout, the registration ends with the identity.  Bit clear, a typed texture, BC: the old answers */
TEST(typeless2_typeless_colour_rt_is_plain_and_cpu_paths_follow)
{
    static uint8_t src[64 * 64 * 4], tags0[0x400];
    const uint32_t px[5][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 37, 41 }, { 63, 63 } };
    fx x;
    agx_d11_create c;
    agx_d11_res r, t, b;
    agx_d11_view_desc d;
    agx_d11_view v;
    const agx_srv *sv;
    const agx_target *tg;
    struct agx_fbc_surf fs;
    uint32_t rid, i;
    unsigned with;

    for (with = 0; with < 2; with++) {
        agx_gg_set(AGX_GG_DEFAULT | (with ? AGX_GG_TYPELESS2 : 0));
        fx_open(&x);
        mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 27);                     /* R8G8B8A8_TYPELESS 64x64 */
        CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
        CHECK_EQ(r.cur->layout, AGX_LAYOUT_COMPRESSED);
        CHECK_EQ(r.cur->nocomp, with ? 1 : 0);
        rid = r.cur->id;
        CHECK_EQ(agx_front_nocomp_get(x.front, rid), with ? 1 : 0);
        memset(&d, 0, sizeof d);
        d.kind = AGX_D11_VK_SRV; d.nmips = 1; d.format = 29;                   /* the sRGB view */
        agx_d11_view_init(&v, &r, &d);
        sv = agx_d11_view_srv(&v);
        CHECK(sv != NULL);
        if (sv) {
            CHECK_EQ(sv->nocomp, with ? 1u : 0u);
            CHECK_EQ(sv->dxgi_format, 29u);
        }
        for (i = 0; i < 3; i++) {
            d.kind = AGX_D11_VK_RTV; d.format = i == 0 ? 28 : i == 1 ? 29 : 0;
            agx_d11_view_init(&v, &r, &d);
            tg = agx_d11_view_target(&v);
            CHECK(tg != NULL);
            if (tg) {
                CHECK_EQ(tg->nocomp, with ? 1u : 0u);
                CHECK_EQ(tg->layout, AGX_LAYOUT_COMPRESSED);
                CHECK_EQ(tg->gpu_va, r.cur->va);
            }
        }
        l3d_pat(src, sizeof src, 5);
        memcpy(tags0, ident_bytes(&x, r.cur) + 64 * 64 * 4, sizeof tags0);
        CHECK_EQ(agx_d11_update(&x.d, &r, 0, NULL, src, 64 * 4, 0, 0), 0);
        if (with) {
            const uint8_t *m = ident_bytes(&x, r.cur);

            CHECK_EQ(agx_fbc_layout(&fs, 64, 64, AGX_FBC_RGBA8, 1, 0), AGX_OK);
            for (i = 0; i < 5; i++)
                CHECK_MEM(m + agx_fbc_plain_off(&fs, px[i][0], px[i][1]), src + ((size_t)px[i][1] * 64 + px[i][0]) * 4, 4);   /* every pixel at its Morton offset */
            CHECK_MEM(m + 64 * 64 * 4, tags0, sizeof tags0);                    /* no tag byte written */
        }
        mk_rt(&c, AGX_D11_BIND_RT | AGX_D11_BIND_SRV, 28);                     /* a typed texture: compressed */
        CHECK_EQ(agx_d11_res_create(&x.d, &t, &c), 0);
        CHECK_EQ(t.cur->nocomp, 0);
        mk_shape(&c, AGX_D11_DIM_TEX2D, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV, 64, 64, 1, 1, 1, 70);   /* BC1 typeless */
        CHECK_EQ(agx_d11_res_create(&x.d, &b, &c), 0);
        CHECK_EQ(b.cur->nocomp, 0);
        agx_d11_res_destroy(&x.d, &b);
        agx_d11_res_destroy(&x.d, &t);
        agx_d11_res_destroy(&x.d, &r);
        CHECK_EQ(agx_front_nocomp_get(x.front, rid), 0);
        fx_close(&x);
    }
    agx_gg_set(AGX_GG_DEFAULT);
}

/* TYPELESS2: the front's readback codec reads a plain allocation (registered by resource id) as plain Morton texels and a compressed one with tags: the same bytes give the picture only under the right layout.
 * Also the upload codec writes Morton texels and no tags for the registered id */
TEST(typeless2_front_readback_and_upload_follow_the_registered_layout)
{
    static uint8_t pic[64 * 64 * 4], plain[64 * 64 * 4 + 0x1000];
    agx_front_config cfg;
    agx_kmt *k = agx_kmt_fake_open();
    agx_front *f;
    agx_kmt_alloc tex, dst, stg;
    struct agx_fbc_surf fs;
    void *cpu = NULL;
    unsigned pass;

    l3d_pat(pic, sizeof pic, 9);
    CHECK_EQ(agx_fbc_layout(&fs, 64, 64, AGX_FBC_RGBA8, 1, 0), AGX_OK);
    CHECK_EQ(agx_fbc_encode_plain(&fs, pic, sizeof pic, plain, sizeof plain), AGX_OK);
    memset(&cfg, 0, sizeof cfg);
    f = agx_front_create(k, &cfg);
    CHECK(f != NULL);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x8000, AGX_ALLOC_KIND_TARGET, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &tex), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, sizeof pic + 64, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &dst), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, sizeof pic + 64, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &stg), 0);
    CHECK_EQ(agx_front_mem_register(f, &tex), 0);
    CHECK_EQ(agx_front_mem_register(f, &dst), 0);
    CHECK_EQ(agx_front_mem_register(f, &stg), 0);
    CHECK_EQ(agx_front_nocomp_set(f, 7, 1), 0);
    CHECK_EQ(agx_front_nocomp_get(f, 7), 1);
    CHECK_EQ(agx_front_nocomp_get(f, 8), 0);
    CHECK_EQ(agx_kmt_lock(k, &tex, &cpu), 0);
    memset(cpu, 0, 0x8000);
    memcpy(cpu, plain, sizeof pic);                                            /* the plain picture, no tags */
    CHECK_EQ(agx_kmt_unlock(k, &tex), 0);
    for (pass = 0; pass < 2; pass++) {                                         /* pass 0: registered (plain); pass 1: the same bytes read as a compressed target of an unregistered id */
        agx_flist fl;
        agx_copy_readback c;
        agx_flist *lists[1] = { &fl };
        uint64_t fence = 0;
        unsigned before = agx_front_readbacks_done(f);
        const uint8_t *rows;

        agx_flist_init(&fl, f, on_err_rb, NULL);
        memset(&c, 0, sizeof c);
        c.src_resource_id = pass ? 8 : 7; c.dst_resource_id = 20; c.src_va = tex.gpu_va; c.src_layout = AGX_LAYOUT_COMPRESSED;
        c.src_width = 64; c.src_height = 64; c.src_format = 28;
        c.dst_va = dst.gpu_va + 64; c.dst_row_pitch = 64 * 4; c.dst_format = 28;
        agx_flist_copy_readback(&fl, &c);
        CHECK_EQ(agx_flist_close(&fl), 0);
        (void)agx_front_execute(f, NULL, lists, 1, &fence);
        agx_flist_free(&fl);
        CHECK_EQ(agx_front_readbacks_done(f) - before, 1u);
        CHECK_EQ(agx_kmt_lock(k, &dst, &cpu), 0);
        rows = (const uint8_t *)cpu + 64;
        if (pass == 0)
            CHECK_MEM(rows, pic, sizeof pic);
        else
            CHECK(memcmp(rows, pic, sizeof pic) != 0);                         /* all-zero tags: decoded as empty tiles */
        CHECK_EQ(agx_kmt_unlock(k, &dst), 0);
    }
    {   /* the upload codec: a footprint into the registered texture lands as Morton texels, no tag byte */
        agx_flist fl;
        agx_copy_texture c;
        agx_flist *lists[1] = { &fl };
        uint64_t fence = 0;
        const uint8_t *m;

        CHECK_EQ(agx_kmt_lock(k, &stg, &cpu), 0);
        memcpy((uint8_t *)cpu + 64, pic, sizeof pic);
        CHECK_EQ(agx_kmt_unlock(k, &stg), 0);
        CHECK_EQ(agx_kmt_lock(k, &tex, &cpu), 0);
        memset(cpu, 0, 0x8000);
        CHECK_EQ(agx_kmt_unlock(k, &tex), 0);
        agx_flist_init(&fl, f, on_err_rb, NULL);
        memset(&c, 0, sizeof c);
        c.dst_resource_id = 7; c.src_resource_id = 21;
        c.src_va = stg.gpu_va + 64; c.src_format = 28; c.src_width = 64; c.src_height = 64; c.src_depth = 1; c.src_row_pitch = 64 * 4; c.src_slice_pitch = 64 * 64 * 4;
        c.dst_va = tex.gpu_va; c.dst_pitch = 64 * 4; c.dst_layout = AGX_LAYOUT_COMPRESSED; c.dst_width = 64; c.dst_height = 64; c.dst_format = 28; c.dst_mips = 1;
        agx_flist_copy_texture(&fl, &c);
        CHECK_EQ(agx_flist_close(&fl), 0);
        (void)agx_front_execute(f, NULL, lists, 1, &fence);
        agx_flist_free(&fl);
        CHECK_EQ(agx_kmt_lock(k, &tex, &cpu), 0);
        m = (const uint8_t *)cpu;
        CHECK_MEM(m, plain, sizeof pic);
        {
            unsigned nz = 0;

            for (uint32_t i = sizeof pic; i < 0x8000; i++)
                nz += m[i] != 0;
            CHECK_EQ(nz, 0u);                                                  /* no tag plane written */
        }
        CHECK_EQ(agx_kmt_unlock(k, &tex), 0);
    }
    CHECK_EQ(agx_front_nocomp_set(f, 7, 0), 0);
    CHECK_EQ(agx_front_nocomp_get(f, 7), 0);
    agx_front_destroy(f);
    agx_kmt_free(k, &tex);
    agx_kmt_free(k, &dst);
    agx_kmt_free(k, &stg);
    agx_kmt_close(k);
}


/* NV12 (NV12PLANES, unconditional since GGRETIRE6): a DEFAULT NV12 parent is two plane resources (R8_UINT w x h, R8G8_UINT w/2 x h/2), a STAGING NV12 a flat block (RowPitch >= w, DepthPitch = RowPitch * h * 3 / 2);
 * an unaligned UpdateSubresource box is ignored, an aligned one lands in both planes */
TEST(nv12_parent_is_two_planes_and_staging_is_one_flat_block)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r, st;
    agx_d11_mapped m;
    const agx_d11_box odd = { 1, 0, 0, 5, 4, 1 }, even = { 2, 2, 0, 6, 6, 1 };
    uint8_t src[64 * 4];

    agx_gg_set(AGX_GG_DEFAULT);
    fx_open(&x);
    mk_tex(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV | AGX_D11_BIND_RT, 64, 32);
    c.dxgi_format = 103;
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(r.planar, 1u);
    CHECK(r.plane[0] && r.plane[1] && r.cur == NULL);
    CHECK_EQ(r.plane[0]->dxgi_format, 62u);
    CHECK_EQ(r.plane[1]->dxgi_format, 50u);
    CHECK_EQ(r.plane[1]->width, 32u);
    CHECK_EQ(r.plane[1]->height, 16u);
    CHECK(agx_d11_nv12_plane(&r, 1) == r.plane[1] && agx_d11_nv12_plane(&r, 2) == NULL);
    memset(src, 0x5a, sizeof src);
    CHECK_EQ(agx_d11_update(&x.d, &r, 0, &odd, src, 4, 0, 0), 0);   /* unaligned: ignored */
    CHECK_EQ(agx_d11_update(&x.d, &r, 0, &even, src, 4, 0, 0), 0);
    mk_tex(&c, AGX_D11_USAGE_STAGING, 0, 64, 32);
    c.dxgi_format = 103; c.cpu_access = 3;
    CHECK_EQ(agx_d11_res_create(&x.d, &st, &c), 0);
    CHECK_EQ(st.planar, 2u);
    CHECK_EQ(agx_d11_map(&x.d, &st, 0, AGX_D11_MAP_WRITE, 0, &m), 0);
    CHECK(m.row_pitch >= 64u);
    CHECK_EQ(m.depth_pitch, m.row_pitch * 32u * 3u / 2u);
    memset(m.data, 0x11, 16);
    CHECK_EQ(agx_d11_unmap(&x.d, &st, 0), 0);
    CHECK_EQ(agx_d11_nv12_copy(&x.d, &x.ctx, &r, 0, 0, &st, NULL), 0);   /* block into the planes */
    agx_d11_res_destroy(&x.d, &st);
    agx_d11_res_destroy(&x.d, &r);
    fx_close(&x);
    agx_gg_set(AGX_GG_DEFAULT);
}

/* VIDGPU: the planes of an NV12 render-target texture are sources of the video pass, so they must not sit at the layout VA of the render target next to them: with the bit a VA the runtime chooses, without it the
 * layout VA as before (byte-equal default) */
TEST(vidgpu_nv12_render_target_planes_leave_the_layout_va_only_with_the_bit)
{
    const uint64_t was = agx_gg_bits();

    for (int bit = 0; bit < 2; bit++) {
        fx x;
        agx_d11_create c;
        agx_d11_res r;

        agx_gg_set(bit ? AGX_GG_DEFAULT : (AGX_GG_DEFAULT & ~AGX_GG_VIDGPU));   /* DEF219: VIDGPU is in the default; the bit-clear case drops it */
        fx_open(&x);
        mk_tex(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV | AGX_D11_BIND_RT, 64, 32);
        c.dxgi_format = 103;
        CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
        CHECK(r.plane[0] && r.plane[1] && r.plane[0]->cur && r.plane[1]->cur);
        CHECK_EQ(r.plane[0]->cur->layout, (uint32_t)AGX_LAYOUT_COMPRESSED);
        if (bit)
            CHECK(r.plane[0]->cur->va != AGX_GEN1_RT_VA && r.plane[1]->cur->va != AGX_GEN1_RT_VA && r.plane[0]->cur->va != r.plane[1]->cur->va);
        else
            CHECK_EQ(r.plane[0]->cur->va, (uint64_t)AGX_GEN1_RT_VA);
        agx_d11_res_destroy(&x.d, &r);
        fx_close(&x);
    }
    agx_gg_set(was);
}

/* NV12LIN (NV12UP, R32): the planes of an NV12 render-target texture are plain linear (sampled in place) until a plane RTV is made; the rows written before are carried into the render-target class at that
 * moment; bit clear = compressed planes from the start (byte-equal default) */
TEST(nv12lin_planes_stay_linear_until_the_first_plane_rtv_and_carry_their_rows)
{
    const uint64_t was = agx_gg_bits();

    for (int bit = 0; bit < 2; bit++) {
        fx x;
        agx_d11_create c;
        agx_d11_res r;
        uint8_t *src = (uint8_t *)malloc(64u * 48u);
        uint8_t *rb = (uint8_t *)calloc(1, 64u * 32u);
        agx_d11_ident *lin;

        agx_gg_set(bit ? (AGX_GG_DEFAULT | AGX_GG_NV12LIN) : AGX_GG_DEFAULT);
        fx_open(&x);
        for (uint32_t i = 0; i < 64u * 48u; i++)
            src[i] = (uint8_t)(i * 7u + (i >> 6));
        mk_tex(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_SRV | AGX_D11_BIND_RT, 64, 32);
        c.dxgi_format = 103;
        CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
        CHECK(r.plane[0] && r.plane[1] && r.plane[0]->cur && r.plane[1]->cur);
        CHECK_EQ(agx_d11_nv12_update(&x.d, &r, NULL, src, 64u), 0);
        if (!bit) {
            CHECK_EQ(r.plane[0]->cur->layout, (uint32_t)AGX_LAYOUT_COMPRESSED);
            CHECK_EQ(r.plane[0]->nv12lin, 0u);
            CHECK_EQ(agx_d11_nv12_plane_rt(&x.d, r.plane[0]), 0);     /* nothing to do */
            CHECK_EQ(r.plane[0]->cur->layout, (uint32_t)AGX_LAYOUT_COMPRESSED);
        } else {
            lin = r.plane[0]->cur;
            CHECK_EQ(lin->layout, (uint32_t)AGX_LAYOUT_LINEAR);
            CHECK_EQ(r.plane[1]->cur->layout, (uint32_t)AGX_LAYOUT_LINEAR);
            CHECK_EQ(r.plane[0]->nv12lin, 3u);
            CHECK_EQ(agx_d11_ident_read(&x.d, lin, 0, rb, 64u), 0);       /* the first luma row sits as it came, no encode */
            CHECK(memcmp(rb, src, 64u) == 0);
            CHECK_EQ(agx_d11_nv12_plane_rt(&x.d, r.plane[0]), 0);
            CHECK_EQ(r.plane[0]->cur->layout, (uint32_t)AGX_LAYOUT_COMPRESSED);
            CHECK(r.plane[0]->cur != lin);
            CHECK_EQ(r.plane[0]->nv12lin, 0u);
            CHECK(r.plane[0]->bind & AGX_D11_BIND_RT);
            CHECK_EQ(r.plane[1]->cur->layout, (uint32_t)AGX_LAYOUT_LINEAR);   /* the chroma plane keeps its form until it gets a view of its own */
            CHECK_EQ(agx_d11_nv12_plane_rt(&x.d, r.plane[0]), 0);     /* a second call does nothing */
            CHECK_EQ(agx_d11_nv12_plane_rt(&x.d, r.plane[1]), 0);
            CHECK_EQ(r.plane[1]->cur->layout, (uint32_t)AGX_LAYOUT_COMPRESSED);
        }
        agx_d11_res_destroy(&x.d, &r);
        fx_close(&x);
        free(src);
        free(rb);
    }
    agx_gg_set(was);
}

/* MSDEPTH: a 4x D32_FLOAT depth texture is a GPU allocation of the stretched plane (zls_size of 2x2 the extent), no fixed layout VA, no pre-fill; bit clear (or MSAA clear) it stays memory-only as on trunk,
 * 2x / 8x / stencil formats / arrays stay memory-only; the 1x depth is unchanged */
TEST(msdepth_a_4x_depth_texture_is_the_stretched_plane_behind_the_bit)
{
    static const struct { uint32_t fmt, samples, array; int gpu; } row[] = {
        { 40, 4, 1, 1 }, { 40, 2, 1, 0 }, { 40, 8, 1, 0 }, { 20, 4, 1, 0 }, { 45, 4, 1, 0 }, { 40, 4, 2, 0 }, { 40, 1, 1, 1 },
    };
    const uint64_t base = AGX_GG_DEFAULT & ~(uint64_t)(AGX_GG_MSAA | AGX_GG_MSDEPTH);
    static const uint64_t mask_[3] = { 0, AGX_GG_MSAA, AGX_GG_MSDEPTH };   /* bit clear, MSAA only, MSDEPTH only: all memory-only for 4x */

    for (unsigned m = 0; m < 4; m++) {
        for (unsigned i = 0; i < sizeof row / sizeof row[0]; i++) {
            fx x;
            agx_d11_create c;
            agx_d11_res a;
            agx_gen1_zls zl;
            const int want = m == 3 ? row[i].gpu : (row[i].samples == 1);

            agx_gg_set(base | (m == 3 ? (AGX_GG_MSAA | AGX_GG_MSDEPTH) : mask_[m]));
            fx_open(&x);
            mk_tex(&c, AGX_D11_USAGE_DEFAULT, AGX_D11_BIND_DS, 64, 64);
            c.dxgi_format = row[i].fmt;
            c.samples = row[i].samples;
            c.array = row[i].array;
            CHECK_EQ(agx_d11_res_create(&x.d, &a, &c), 0);
            CHECK_EQ(agx_d11_res_memonly(&a), want ? 0 : 1);
            if (m == 3 && row[i].samples == 4 && row[i].gpu) {
                CHECK_EQ(agx_gen1_zls_size(40, 128, 128, &zl), 0);
                CHECK_EQ(a.cur->size, (uint64_t)zl.alloc);               /* the stretched plane, page-rounded already */
                CHECK_EQ(a.cur->layout, AGX_LAYOUT_COMPRESSED);
                CHECK_EQ(a.cur->msaa, 0);                                  /* a depth plane: the colour ident's private-surface flag stays clear */
                CHECK_EQ(a.cur->va & 0xffffu, 0u);                         /* 64 KB aligned, any VA */
                CHECK(a.cur->va != 0);
            }
            agx_d11_res_destroy(&x.d, &a);
            fx_close(&x);
        }
    }
    agx_gg_set(0);
}
