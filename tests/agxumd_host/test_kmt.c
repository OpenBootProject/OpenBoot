// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The host fake of agxumd_kmt.h and the whole IR -> blob -> "kernel" path with it. */
#include <string.h>
#include "agx_test.h"
#include "user_block_fill.h"
#include "agxumd_cmd.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_dirty.h"
#include <stdlib.h>

#define USC_BASE AGX_UMD_USC_EXEC_BASE
#define USER_MAX 0x0000100000000000ull

TEST(fake_alloc_rounds_to_gpu_page_and_maps_distinct_va)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc a, b;

    CHECK(k != NULL);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 100, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &a), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x4001, AGX_ALLOC_KIND_BUFFER, 0, NULL, &b), 0);
    CHECK_EQ(a.size, 0x4000);                       /* the size in 16 KiB units; the allocation behind it is whole 64 KB pages (AGX_VIDMM_PAGE) */
    CHECK_EQ(b.size, 0x8000);
    CHECK_EQ(a.gpu_va & (AGX_GPU_PAGE_SIZE - 1), 0);
    CHECK(b.gpu_va >= a.gpu_va + 0x10000);                  /* the next 64 KB page */
    CHECK(a.handle != 0 && b.handle != 0 && a.handle != b.handle);
    CHECK_EQ(agx_kmt_fake_live_allocs(k), 2);
    CHECK_EQ(agx_kmt_free(k, &a), 0);
    CHECK_EQ(agx_kmt_free(k, &b), 0);
    CHECK_EQ(agx_kmt_fake_live_allocs(k), 0);
    agx_kmt_close(k);
}

/* INTEGRATION.md 100: a render target mapped at the layout VA over a parked pool of a smaller target's layout: the parked pool is freed first, so the next pass of that layout gets a NEW pool
 * (the 099 gpubench run in one process got the old one back with its VA range gone: all-zero readbacks of the 720p scenes after a 4k scene) */
TEST(fake_fixed_request_frees_the_parked_pools_it_overlaps)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc pool, rt, again;
    agx_kmt_alloc_req rq;
    uint64_t old;

    CHECK(k != NULL);
    agx_kmt_fake_keep(k, 1);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x10000450000ull, 0x80000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &pool), 0);
    old = pool.handle;
    CHECK_EQ(agx_kmt_free_keep(k, &pool), 0);              /* parked: still live (mapped) */
    CHECK_EQ(agx_kmt_fake_live_allocs(k), 1);
    memset(&rq, 0, sizeof rq);
    rq.fixed = 1; rq.gpu_va = 0x10000080000ull; rq.size = 0x2060000; rq.kind = AGX_ALLOC_KIND_TARGET; rq.format = AGX_FMT_RGBA8_UNORM; rq.flags = AGX_KMT_ALLOC_CPU_VISIBLE; rq.rt_resource = (void *)1;
    CHECK_EQ(agx_kmt_alloc_ex(k, &rq, &rt), 0);           /* the 4k target over it */
    CHECK_EQ(agx_kmt_fake_live_allocs(k), 1);              /* the parked pool went */
    CHECK_EQ(agx_kmt_free(k, &rt), 0);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x10000450000ull, 0x80000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &again), 0);
    CHECK(again.handle != old);                             /* a new pool, not the parked one */
    CHECK_EQ(agx_kmt_free(k, &again), 0);
    agx_kmt_close(k);
}

/* POOLFIX.md: agx_kmt_va_resource sees application allocations (a resource, a target, an opened one), never the UMD's own pools, parked or placed */
TEST(va_resource_counts_application_allocations_only)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc pool, prim, heap;
    agx_kmt_alloc_req rq;

    CHECK(k != NULL);
    agx_kmt_fake_keep(k, 1);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x10002000000ull, 0x8000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &pool), 0);
    CHECK_EQ(agx_kmt_va_resource(k, 0x10002000000ull, 0x8000), 0);          /* a placed pool */
    CHECK_EQ(agx_kmt_free_keep(k, &pool), 0);
    CHECK_EQ(agx_kmt_va_resource(k, 0x10002000000ull, 0x8000), 0);          /* parked: still mapped, still not a resource */
    memset(&rq, 0, sizeof rq);
    rq.fixed = 1; rq.gpu_va = 0x10000080000ull; rq.size = 0x1e10000; rq.kind = AGX_ALLOC_KIND_TARGET; rq.format = AGX_FMT_RGBA8_UNORM; rq.flags = AGX_KMT_ALLOC_CPU_VISIBLE; rq.rt_resource = (void *)1;
    CHECK_EQ(agx_kmt_alloc_ex(k, &rq, &prim), 0);                            /* dwm's 3456x2234 target at the layout VA */
    CHECK_EQ(agx_kmt_va_resource(k, 0x10000118000ull, 0x70000), 1);         /* 113's first pool inside it */
    CHECK_EQ(agx_kmt_va_resource(k, 0x10001e88000ull, 0x8000), 1);          /* its last page */
    CHECK_EQ(agx_kmt_va_resource(k, 0x10001e90000ull, 0x8000), 0);          /* the page behind it */
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x10000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, (void *)1, &heap), 0);
    CHECK_EQ(agx_kmt_va_resource(k, heap.gpu_va, 0x10000), 1);              /* a resource's heap at a VidMm-chosen VA */
    CHECK_EQ(agx_kmt_free(k, &prim), 0);
    CHECK_EQ(agx_kmt_va_resource(k, 0x10000118000ull, 0x70000), 0);         /* freed: forgotten */
    CHECK_EQ(agx_kmt_free(k, &heap), 0);
    agx_kmt_close(k);
}

TEST(fake_lock_gives_zeroed_cpu_memory_for_cpu_visible)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc a;
    void *p = NULL, *q = NULL;

    CHECK_EQ(agx_kmt_alloc_buffer(k, 64, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &a), 0);
    CHECK_EQ(agx_kmt_lock(k, &a, &p), 0);
    CHECK(p != NULL);
    for (int i = 0; i < 64; i++)
        CHECK_EQ(((uint8_t *)p)[i], 0);
    memset(p, 0x5A, 64);
    CHECK_EQ(agx_kmt_unlock(k, &a), 0);
    CHECK_EQ(agx_kmt_lock(k, &a, &q), 0);
    CHECK_EQ(((uint8_t *)q)[63], 0x5A);   /* contents persist across lock/unlock */
    CHECK_EQ(agx_kmt_unlock(k, &a), 0);
    agx_kmt_free(k, &a);
    agx_kmt_close(k);
}

TEST(fake_lock_of_gpu_only_allocation_fails)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc a;
    void *p = NULL;

    CHECK_EQ(agx_kmt_alloc_buffer(k, 64, AGX_ALLOC_KIND_TARGET, 0, NULL, &a), 0);
    CHECK(agx_kmt_lock(k, &a, &p) != 0);
    agx_kmt_free(k, &a);
    agx_kmt_close(k);
}

TEST(fake_bad_arguments_and_double_free)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc a;

    CHECK(agx_kmt_alloc_buffer(k, 0, AGX_ALLOC_KIND_BUFFER, 0, NULL, &a) != 0);      /* zero size */
    CHECK(agx_kmt_alloc_buffer(k, 16, AGX_ALLOC_KIND_BUFFER, 0, NULL, NULL) != 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 16, AGX_ALLOC_KIND_BUFFER, 0, NULL, &a), 0);
    CHECK_EQ(agx_kmt_free(k, &a), 0);
    CHECK(agx_kmt_free(k, &a) != 0);                                           /* handle cleared by the first free */
    agx_kmt_fake_fail_next_alloc(k);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 16, AGX_ALLOC_KIND_BUFFER, 0, NULL, &a), AGX_KMT_E_NOMEM);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 16, AGX_ALLOC_KIND_BUFFER, 0, NULL, &a), 0);    /* only the next one failed */
    agx_kmt_free(k, &a);
    agx_kmt_close(k);
}

TEST(fake_submit_captures_blob_and_orders_fences)
{
    agx_kmt *k = agx_kmt_fake_open();
    uint8_t blob[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
    agx_kmt_submit_args s = { 0x300000000ull, 256, blob, sizeof blob };
    uint64_t f1 = 0, f2 = 0;
    const agx_fake_submit *cap;
    agx_kmt_ctx *c = NULL;

    CHECK_EQ(agx_kmt_ctx_create(k, NULL, 0x200000000ull, &c), 0);

    CHECK_EQ(agx_kmt_submit(k, c, &s, &f1), 0);
    blob[0] = 99;                                           /* the fake copied the blob */
    CHECK_EQ(agx_kmt_submit(k, c, &s, &f2), 0);
    CHECK_EQ(f1, 1);
    CHECK_EQ(f2, 2);
    CHECK_EQ(agx_kmt_fake_submit_count(k), 2);
    cap = agx_kmt_fake_submit_at(k, 0);
    CHECK(cap != NULL);
    CHECK_EQ(cap->priv[0], 1);
    CHECK_EQ(cap->priv_size, 16);
    CHECK_EQ(cap->dma_va, 0x300000000ull);
    CHECK_EQ(cap->fence_value, 1);
    CHECK(agx_kmt_fake_submit_at(k, 2) == NULL);
    CHECK_EQ(agx_kmt_completed_fence(k), 0);
    agx_kmt_fake_set_completed(k, 2);
    CHECK_EQ(agx_kmt_completed_fence(k), 2);
    agx_kmt_ctx_destroy(k, c);
    agx_kmt_close(k);
}

TEST(fake_submit_rejects_bad_args)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_submit_args s = { 0, 0, NULL, 8 };
    uint64_t f;
    agx_kmt_ctx *c = NULL;

    CHECK_EQ(agx_kmt_ctx_create(k, NULL, 0x200000000ull, &c), 0);
    CHECK(agx_kmt_ctx_create(k, NULL, 0x200000001ull, &(agx_kmt_ctx *){ NULL }) != 0);   /* base must be 4 GiB aligned */

    CHECK(agx_kmt_submit(k, c, NULL, &f) != 0);
    CHECK(agx_kmt_submit(k, c, &s, &f) != 0);                  /* priv NULL with size 8 */
    s.priv = &s; s.priv_size = 8;
    CHECK(agx_kmt_submit(k, c, &s, NULL) != 0);
    CHECK(agx_kmt_submit(k, NULL, &s, &f) != 0);                /* no context */
    agx_kmt_ctx_destroy(k, c);
    agx_kmt_close(k);
}

TEST(fake_escape_counts_and_echoes)
{
    agx_kmt *k = agx_kmt_fake_open();
    uint8_t in[4] = { 1, 2, 3, 4 }, out[4] = { 0 };

    CHECK_EQ(agx_kmt_escape(k, in, 4, out, 4), 0);
    CHECK_EQ(out[2], 3);
    CHECK_EQ(agx_kmt_fake_escape_count(k), 1);
    agx_kmt_close(k);
}

/* ---- the full path: record the triangle, generate pass inputs (fake generator), build the blob,
 *      submit through the fake, validate what the "kernel" received ---- */

struct fake_gen { uint64_t stream_va, state_va, shader_va; int calls; int fail; };

static int fake_gen_fn(void *user, const agx_ir_pass *p, agx_pass_gpu *out)
{
    struct fake_gen *g = user;
    (void)p;
    g->calls++;
    if (g->fail)
        return AGX_GEN_NOT_IMPLEMENTED;
    memset(out, 0, sizeof *out);
    out->vdm_stream.va = g->stream_va;  out->vdm_stream.size = 0x400;
    out->state.va = g->state_va;        out->state.size = 0x200;
    out->shaders.va = g->shader_va;     out->shaders.size = 0x1000;
    out->bg_program_off = (uint32_t)(g->shader_va - USC_BASE);
    out->eot_program_off = (uint32_t)(g->shader_va - USC_BASE) + 0x100;
    out->utile_w = 32;
    out->utile_h = 32;
    ub_fill_valid(out->user, g->stream_va, g->stream_va);
    ub_fill_size(out->user, p->target.width, p->target.height);             /* every address word that refuses zero names the stream: this fake pass has no other memory */
    return 0;
}

static void record_triangle(agx_cl *cl, const agx_target *rt)
{
    agx_pipeline_ref pso = { 5, 0, 0 };
    agx_viewport vp = { 0, 0, 256, 256, 0, 1 };
    agx_vertex_buffer vb = { 0, 0x200000000ull, 48, 16 };
    float red[4] = { 1, 0, 0, 1 };

    agx_cl_set_pipeline(cl, &pso);
    agx_cl_set_render_target(cl, rt);
    agx_cl_set_viewport(cl, &vp);
    agx_cl_clear_rtv(cl, rt, red);
    agx_cl_set_topology(cl, AGX_TOPO_TRIANGLELIST);
    agx_cl_set_vertex_buffer(cl, &vb);
    agx_cl_draw(cl, 3, 1, 0, 0);
    agx_cl_close(cl);
}

TEST(end_to_end_triangle_blob_validates)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc stream, state, shaders, target;
    agx_cl cl;
    agx_target rt;
    struct fake_gen g;
    uint8_t blob[AGX_SUBMIT_SIZE(2)];
    size_t sz = 0;
    int gst = 0;
    agx_kmt_submit_args s;
    uint64_t fence = 0;
    agx_submit_limits lim;
    const agx_fake_submit *c;
    agx_kmt_ctx *ctx = NULL;

    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x400, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &stream), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x200, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &state), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x1000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &shaders), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 256 * 256 * 4, AGX_ALLOC_KIND_TARGET, 0, NULL, &target), 0);

    memset(&rt, 0, sizeof rt);
    rt.gpu_va = target.gpu_va;  rt.size_bytes = target.size;
    rt.width = rt.height = 256; rt.pitch_bytes = 1024; rt.format = AGX_FMT_RGBA8_UNORM; rt.resource_id = 1;

    agx_cl_init(&cl);
    record_triangle(&cl, &rt);
    CHECK_EQ(agx_cl_pass_count(&cl), 1);

    /* the fake "USC window": put the shader buffer at USC_BASE by hand, everything else stays below it */
    g.stream_va = stream.gpu_va;  g.state_va = state.gpu_va;  g.shader_va = USC_BASE + 0x10000;  g.calls = 0;  g.fail = 0;
    CHECK_EQ(agx_submit_from_cl(&cl, fake_gen_fn, &g, USC_BASE, blob, sizeof blob, &sz, &gst), 0);
    CHECK_EQ(g.calls, 1);
    CHECK_EQ(sz, AGX_SUBMIT_SIZE(1));

    CHECK_EQ(agx_kmt_ctx_create(k, NULL, USC_BASE, &ctx), 0);
    s.dma_va = stream.gpu_va; s.dma_length = 0x400; s.priv = blob; s.priv_size = (uint32_t)sz;
    CHECK_EQ(agx_kmt_submit(k, ctx, &s, &fence), 0);
    CHECK_EQ(fence, 1);

    lim.user_va_min = AGX_FAKE_VA_BASE;  lim.user_va_max = USER_MAX;
    lim.usc_exec_base = USC_BASE;  lim.max_passes = 4;  lim.max_total_size = 4 * AGX_RENDER_REC_BYTES + 64;
    c = agx_kmt_fake_submit_at(k, 0);
    CHECK(c != NULL);
    CHECK_EQ(agx_submit_validate(c->priv, c->priv_size, &lim), AGX_SUBMIT_OK);

    {
        agx_cmd_render r;
        agx_abi_copy(&r, c->priv + sizeof(agx_submit_hdr), sizeof r);
        CHECK_EQ(r.vdm_stream.va, stream.gpu_va);
        CHECK_EQ(r.color.va, target.gpu_va);
        CHECK_EQ(r.color.width, 256);
        CHECK_EQ(r.load_action, AGX_LOAD_CLEAR);
        CHECK_EQ(r.clear_rgba[0], 0x3f800000u);     /* 1.0f */
        CHECK_EQ(r.clear_rgba[1], 0);
        CHECK_EQ(r.hdr.render_barrier, AGX_SUBMIT_NO_BARRIER);
    }
    agx_cl_free(&cl);
    agx_kmt_ctx_destroy(k, ctx);
    agx_kmt_close(k);
}

TEST(two_passes_on_same_target_get_a_barrier_between_them)
{
    agx_cl cl;
    agx_target rt;
    struct fake_gen g = { 0x300000000ull, 0x300010000ull, USC_BASE + 0x10000, 0, 0 };
    uint8_t blob[AGX_SUBMIT_SIZE(2)];
    size_t sz = 0;
    float c[4] = { 0, 0, 0, 1 };
    agx_cmd_render r1;
    agx_submit_limits lim = { 0x100000000ull, USER_MAX, USC_BASE, 4, 4 * AGX_RENDER_REC_BYTES + 64, 0 };

    memset(&rt, 0, sizeof rt);
    rt.gpu_va = 0x400000000ull; rt.size_bytes = 256 * 1024; rt.width = rt.height = 256; rt.pitch_bytes = 1024;
    rt.format = AGX_FMT_RGBA8_UNORM; rt.resource_id = 1;
    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_clear_rtv(&cl, &rt, c);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_clear_rtv(&cl, &rt, c);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(agx_submit_from_cl(&cl, fake_gen_fn, &g, USC_BASE, blob, sizeof blob, &sz, NULL), 0);
    CHECK_EQ(sz, AGX_SUBMIT_SIZE(2));
    CHECK_EQ(agx_submit_validate(blob, sz, &lim), AGX_SUBMIT_OK);
    agx_abi_copy(&r1, blob + AGX_SUBMIT_SIZE(1), sizeof r1);
    CHECK_EQ(r1.hdr.render_barrier, 0);
    agx_cl_free(&cl);
}

/* INTEGRATION.md 034: the front submits a multi-pass list one pass per blob (the generator places one pass at a time) */
TEST(one_pass_of_a_two_pass_list_is_a_blob_of_its_own_without_a_barrier)
{
    agx_cl cl;
    agx_target rt;
    struct fake_gen g = { 0x300000000ull, 0x300010000ull, USC_BASE + 0x10000, 0, 0 };
    uint8_t blob[AGX_SUBMIT_SIZE(2)];
    agx_submit_limits lim = { 0x100000000ull, USER_MAX, USC_BASE, 4, 4 * AGX_RENDER_REC_BYTES + 64, 0 };
    agx_cmd_render r0;
    size_t sz = 0;
    float c[4] = { 1, 0, 0, 1 };

    memset(&rt, 0, sizeof rt);
    rt.gpu_va = 0x400000000ull; rt.size_bytes = 256 * 1024; rt.width = rt.height = 256; rt.pitch_bytes = 1024;
    rt.format = AGX_FMT_RGBA8_UNORM; rt.resource_id = 1;
    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_clear_rtv(&cl, &rt, c);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_clear_rtv(&cl, &rt, c);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 2);
    g.calls = 0;
    CHECK_EQ(agx_submit_from_cl_passes(&cl, 1, 1, fake_gen_fn, &g, USC_BASE, blob, sizeof blob, &sz, NULL), 0);
    CHECK_EQ(g.calls, 1);
    CHECK_EQ(sz, AGX_SUBMIT_SIZE(1));
    CHECK_EQ(agx_submit_validate(blob, sz, &lim), AGX_SUBMIT_OK);
    agx_abi_copy(&r0, blob + AGX_SUBMIT_SIZE(0), sizeof r0);
    CHECK_EQ(r0.hdr.render_barrier, AGX_SUBMIT_NO_BARRIER);
    CHECK_EQ(agx_submit_from_cl_passes(&cl, 2, 1, fake_gen_fn, &g, USC_BASE, blob, sizeof blob, &sz, NULL), -4);   /* no pass 2 */
    agx_cl_free(&cl);
}

TEST(from_cl_error_paths)
{
    agx_cl cl;
    agx_target rt;
    struct fake_gen g = { 0x300000000ull, 0x300010000ull, USC_BASE + 0x10000, 0, 0 };
    uint8_t blob[AGX_SUBMIT_SIZE(2)];
    uint8_t tiny[40];
    size_t sz = 0;
    int gst = 0;

    memset(&rt, 0, sizeof rt);
    rt.gpu_va = 0x400000000ull; rt.size_bytes = 256 * 1024; rt.width = rt.height = 256; rt.pitch_bytes = 1024;
    rt.format = AGX_FMT_RGBA8_UNORM; rt.resource_id = 1;

    agx_cl_init(&cl);
    CHECK_EQ(agx_submit_from_cl(&cl, fake_gen_fn, &g, USC_BASE, blob, sizeof blob, &sz, &gst), -3);   /* not closed */
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_close(&cl);
    CHECK_EQ(agx_submit_from_cl(&cl, fake_gen_fn, &g, USC_BASE, blob, sizeof blob, &sz, &gst), -4);   /* no passes */
    agx_cl_reset(&cl);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    g.fail = 1;
    CHECK_EQ(agx_submit_from_cl(&cl, fake_gen_fn, &g, USC_BASE, blob, sizeof blob, &sz, &gst), -2);   /* generator refuses */
    CHECK_EQ(gst, AGX_GEN_NOT_IMPLEMENTED);
    g.fail = 0;
    CHECK_EQ(agx_submit_from_cl(&cl, fake_gen_fn, &g, USC_BASE, tiny, sizeof tiny, &sz, &gst), -1);   /* buffer too small */
    CHECK_EQ(agx_submit_from_cl(&cl, NULL, NULL, USC_BASE, blob, sizeof blob, &sz, &gst), -2);        /* no generator at all */
    agx_cl_free(&cl);
}

TEST(fake_residency_and_evict_validate_handles)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc a;
    uint64_t h[2], fence = 99;

    CHECK_EQ(agx_kmt_alloc_buffer(k, 64, AGX_ALLOC_KIND_BUFFER, 0, NULL, &a), 0);
    h[0] = a.handle;
    CHECK_EQ(agx_kmt_make_resident(k, NULL, h, 1, &fence), 0);
    CHECK_EQ(fence, 0);
    CHECK_EQ(agx_kmt_evict(k, h, 1), 0);
    h[1] = 0xdead;
    CHECK(agx_kmt_make_resident(k, NULL, h, 2, &fence) != 0);
    CHECK(agx_kmt_evict(k, h, 2) != 0);
    CHECK_EQ(agx_kmt_make_resident(k, NULL, NULL, 0, &fence), 0);
    agx_kmt_free(k, &a);
    agx_kmt_close(k);
}

/* ---- allocate at a fixed GPU VA (ABI v2 placement) ---- */

TEST(fake_alloc_at_places_exactly_and_rounds)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc a, b;
    void *cpu = NULL;

    CHECK_EQ(agx_kmt_alloc_buffer_at(k, USC_BASE, 0x9000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &a), 0);
    CHECK_EQ(a.gpu_va, USC_BASE);
    CHECK_EQ(a.size, 0xc000);                                  /* rounded to 16 KiB (the mapping is the widened 64 KB page) */
    CHECK_EQ(agx_kmt_lock(k, &a, &cpu), 0);
    CHECK(cpu != NULL);
    CHECK_EQ(agx_kmt_unlock(k, &a), 0);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0, 0x4000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &b), 0);   /* VA 0 is legal for the fake */
    CHECK_EQ(b.gpu_va, 0);
    CHECK_EQ(agx_kmt_fake_live_allocs(k), 2);
    agx_kmt_close(k);
}

TEST(fake_alloc_at_refuses_misaligned_overlap_and_wrap)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc a, b;

    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x10000000000ull, 0x8000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &a), 0);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x10000000000ull + 0x1000, 0x4000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &b), AGX_KMT_E_ARG);   /* not 16 KiB aligned */
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x10000000000ull + 0x4000, 0x4000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &b), AGX_KMT_E_TAKEN);  /* inside a */
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x10000000000ull - 0x4000, 0x8000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &b), AGX_KMT_E_TAKEN); /* runs into a */
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x10000000000ull + 0x8000, 0x4000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &b), AGX_KMT_E_TAKEN);  /* the same 64 KB page as a: VidMm maps whole pages */
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x10000000000ull + 0x10000, 0x4000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &b), 0);              /* the next page is fine */
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0xffffffffffffc000ull, 0x8000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &b), AGX_KMT_E_ARG);      /* wraps */
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x20000, 0, AGX_ALLOC_KIND_BUFFER, 0, NULL, &b), AGX_KMT_E_ARG);                         /* empty */
    CHECK_EQ(agx_kmt_alloc_buffer_at(NULL, 0x20000, 0x4000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &b), AGX_KMT_E_ARG);
    CHECK_EQ(agx_kmt_fake_live_allocs(k), 2);
    agx_kmt_close(k);
}

TEST(fake_alloc_at_after_free_and_bump_allocator_skips_fixed_ranges)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc a, b, c;

    /* a fixed allocation exactly where the bump allocator would hand out the next address: the plain allocation moves behind it */
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, AGX_FAKE_VA_BASE, 0x8000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &a), 0);
    CHECK_EQ(agx_kmt_alloc_buffer(k, 0x4000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &b), 0);
    CHECK_EQ(b.gpu_va, AGX_FAKE_VA_BASE + 0x10000);
    CHECK_EQ(agx_kmt_free(k, &a), 0);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, AGX_FAKE_VA_BASE, 0x4000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &c), 0);   /* freed range can be reused */
    CHECK_EQ(c.gpu_va, AGX_FAKE_VA_BASE);
    agx_kmt_close(k);
}

TEST(fake_alloc_at_failure_injection_and_slot_exhaustion)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc a;

    agx_kmt_fake_fail_next_alloc(k);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x40000, 0x4000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &a), AGX_KMT_E_NOMEM);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x40000, 0x4000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &a), 0);
    agx_kmt_close(k);
}

/* INTEGRATION.md 029 (agxumd_dirty.h): every lock since the last take is dirty, a range still locked stays dirty at every take, touching ranges are joined, a free forgets */
TEST(dirty_ranges_are_the_locks_since_the_last_take_plus_what_is_still_locked)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc a, b, c;
    void *p = NULL;
    static uint64_t va[256], sz[256];

    CHECK(k != NULL);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x10000000000ull, 0x10000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &a), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x10000010000ull, 0x10000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &b), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x10000100000ull, 0x10000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &c), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_dirty_take(k, va, sz, 48), 0);
    CHECK_EQ(agx_kmt_lock(k, &a, &p), AGX_KMT_OK); CHECK_EQ(agx_kmt_unlock(k, &a), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_lock(k, &b, &p), AGX_KMT_OK); CHECK_EQ(agx_kmt_unlock(k, &b), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_lock(k, &c, &p), AGX_KMT_OK);                               /* c stays locked (a persistent Map) */
    CHECK_EQ(agx_kmt_dirty_take(k, va, sz, 48), 2);
    CHECK_EQ(va[0], 0x10000000000ull); CHECK_EQ(sz[0], 0x20000u);                /* a and b joined */
    CHECK_EQ(va[1], 0x10000100000ull); CHECK_EQ(sz[1], 0x10000u);
    CHECK_EQ(agx_kmt_dirty_take(k, va, sz, 48), 1);                               /* only the locked one is left */
    CHECK_EQ(va[0], 0x10000100000ull);
    CHECK_EQ(agx_kmt_dirty_take(k, va, sz, 1), 1);
    CHECK_EQ(agx_kmt_unlock(k, &c), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_dirty_take(k, va, sz, 48), 1);                               /* written between the last take and its unlock: reported once more */
    CHECK_EQ(agx_kmt_dirty_take(k, va, sz, 48), 0);
    CHECK_EQ(agx_kmt_lock(k, &a, &p), AGX_KMT_OK); CHECK_EQ(agx_kmt_unlock(k, &a), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_lock(k, &c, &p), AGX_KMT_OK); CHECK_EQ(agx_kmt_unlock(k, &c), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_dirty_take(k, va, sz, 1), 1);                                /* the closest pair joined to fit cap 1 */
    CHECK_EQ(va[0], 0x10000000000ull); CHECK_EQ(sz[0], 0x110000u);
    CHECK_EQ(agx_kmt_lock(k, &b, &p), AGX_KMT_OK); CHECK_EQ(agx_kmt_unlock(k, &b), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_free(k, &b), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_dirty_take(k, va, sz, 48), 0);                               /* freed: forgotten */
    agx_kmt_close(k);
}

/* PERF.md section 7: ranges handed out by a take whose submission never reached the kernel are dirty again for the next take, once */
TEST(dirty_ranges_readded_after_a_failed_submission_come_back_once)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc a;
    void *p = NULL;
    static uint64_t va[256], sz[256];
    int n;

    CHECK(k != NULL);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x10000000000ull, 0x10000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &a), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_lock(k, &a, &p), AGX_KMT_OK); CHECK_EQ(agx_kmt_unlock(k, &a), AGX_KMT_OK);
    n = agx_kmt_dirty_take(k, va, sz, 48);
    CHECK_EQ(n, 1);
    CHECK_EQ(agx_kmt_dirty_take(k, va + 8, sz + 8, 48), 0);
    agx_kmt_dirty_readd(k, va[0], sz[0]);
    CHECK_EQ(agx_kmt_dirty_take(k, va, sz, 48), 1);
    CHECK_EQ(va[0], 0x10000000000ull); CHECK_EQ(sz[0], 0x10000u);
    CHECK_EQ(agx_kmt_dirty_take(k, va, sz, 48), 0);
    agx_kmt_close(k);
}

/* PERF.md section 7 (PoolMap): a held view locks once (the whole allocation dirty for one take); later calls hand the same pointer back without a lock and mark nothing; agx_kmt_note_written names a write */
TEST(held_lock_locks_once_and_only_the_named_writes_are_dirty)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc a;
    void *p = NULL, *q = NULL;
    static uint64_t va[256], sz[256];

    CHECK(k != NULL);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x10000000000ull, 0x10000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &a), AGX_KMT_OK);
    CHECK_EQ(a.held, 0u);
    CHECK_EQ(agx_kmt_lock_held(k, &a, &p), AGX_KMT_OK);
    CHECK(p != NULL);
    CHECK_EQ(a.held, 1u);
    CHECK_EQ(agx_kmt_fake_locks(k), 1u);
    CHECK_EQ(agx_kmt_dirty_take(k, va, sz, 48), 1);
    CHECK_EQ(agx_kmt_dirty_take(k, va, sz, 48), 0);                               /* held, but not "locked" for the record */
    CHECK_EQ(agx_kmt_lock_held(k, &a, &q), AGX_KMT_OK);
    CHECK(q == p);
    CHECK_EQ(agx_kmt_fake_locks(k), 1u);                                           /* no second lock */
    CHECK_EQ(agx_kmt_dirty_take(k, va, sz, 48), 0);                               /* the kept view marks nothing by itself */
    agx_kmt_note_written(k, a.gpu_va, 0x1000);                                    /* the caller names what it wrote */
    CHECK_EQ(agx_kmt_dirty_take(k, va, sz, 48), 1);
    CHECK_EQ(va[0], 0x10000000000ull);
    CHECK_EQ(sz[0], 0x1000u);
    CHECK_EQ(agx_kmt_dirty_take(k, va, sz, 48), 0);
    CHECK_EQ(agx_kmt_free(k, &a), AGX_KMT_OK);
    CHECK_EQ(a.held, 0u);
    CHECK(a.cpu == NULL);
    agx_kmt_close(k);
}

/* PERF.md section 8 (RenderDefer): the settle escape is probed once; a CPU view (lock, free) of a pending range sends it and clears what is pending, a view elsewhere does not; a locked range is
 * reported; an old KMD (the escape fails) is never "ready" */
TEST(a_lock_of_a_pending_target_range_settles_once_and_other_locks_do_not)
{
    agx_kmt *k = agx_kmt_fake_open();
    agx_kmt_alloc rt, other;
    void *p = NULL;

    CHECK(k != NULL);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x10000100000ull, 0x10000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &rt), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_alloc_buffer_at(k, 0x10000200000ull, 0x10000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &other), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_defer_ready(k), 1);
    CHECK_EQ(agx_kmt_defer_ready(k), 1);
    CHECK_EQ(agx_kmt_fake_escape_count(k), 1u);                                   /* probed once */
    CHECK_EQ(agx_kmt_defer_add(k, rt.gpu_va, 0x8000), 0);
    CHECK_EQ(agx_kmt_defer_add(k, rt.gpu_va, 0x8000), 0);                         /* the same range once */
    CHECK_EQ(agx_kmt_fake_pending(k), 1u);
    CHECK_EQ(agx_kmt_lock(k, &other, &p), AGX_KMT_OK);                            /* elsewhere: no settle */
    CHECK_EQ(agx_kmt_fake_settles(k), 1u);                                         /* (the probe) */
    CHECK_EQ(agx_kmt_defer_locked(k, other.gpu_va, 0x100), 1);
    CHECK_EQ(agx_kmt_defer_locked(k, rt.gpu_va, 0x100), 0);
    CHECK_EQ(agx_kmt_unlock(k, &other), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_lock(k, &rt, &p), AGX_KMT_OK);                               /* the target: one settle, nothing pending */
    CHECK_EQ(agx_kmt_fake_settles(k), 2u);
    CHECK_EQ(agx_kmt_fake_pending(k), 0u);
    CHECK_EQ(agx_kmt_unlock(k, &rt), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_lock(k, &rt, &p), AGX_KMT_OK);                               /* settled already */
    CHECK_EQ(agx_kmt_fake_settles(k), 2u);
    CHECK_EQ(agx_kmt_unlock(k, &rt), AGX_KMT_OK);
    CHECK_EQ(agx_kmt_defer_add(k, rt.gpu_va, 0x8000), 0);
    CHECK_EQ(agx_kmt_free(k, &rt), AGX_KMT_OK);                                   /* a free settles too */
    CHECK_EQ(agx_kmt_fake_settles(k), 3u);
    for (unsigned i = 0; i < AGX_DEFER_MAX; i++)
        CHECK_EQ(agx_kmt_defer_add(k, 0x10001000000ull + 0x10000ull * i, 0x1000), 0);
    CHECK_EQ(agx_kmt_defer_add(k, 0x10002000000ull, 0x1000), -1);                 /* full: the caller does not defer */
    agx_kmt_free(k, &other);
    agx_kmt_close(k);
    k = agx_kmt_fake_open();
    agx_kmt_fake_old_kmd(k);
    CHECK_EQ(agx_kmt_defer_ready(k), 0);
    agx_kmt_close(k);
}

/* INTEGRATION.md 066: with neither the environment nor (on Windows) the registry the knobs give the hardware-kept values; "0" turns one off */
TEST(knob_defaults_are_the_hardware_kept_switches)
{
    static const struct { const char *env, *reg; int dflt, want; } k[] = {
        {"AGXUMD_COMPUTEBATCH", "ComputeBatch", AGXUMD_DEF_COMPUTEBATCH, 1}, {"AGXUMD_ASYNC", "AsyncSubmit", AGXUMD_DEF_ASYNC, 1},
        {"AGXUMD_RENDERSCOPE", "RenderScope", AGXUMD_DEF_RENDERSCOPE, 1}, {"AGXUMD_COMPUTESCOPE", "ComputeScope", AGXUMD_DEF_COMPUTESCOPE, 1},
        {"AGXUMD_GENFAST", "GenFast", AGXUMD_DEF_GENFAST, 15}, {"AGXUMD_POOLMAP", "PoolMap", AGXUMD_DEF_POOLMAP, 3},
        {"AGXUMD_GENARENA", "GenArena", AGXUMD_DEF_GENARENA, 1}, {"AGXUMD_RENDERDEFER", "RenderDefer", AGXUMD_DEF_RENDERDEFER, 3},
        {"AGXUMD_CODESAME", "CodeSame", AGXUMD_DEF_CODESAME, 1}, {"AGXUMD_CLEARHIST", "ClearHist", AGXUMD_DEF_CLEARHIST, 7},
        {"AGXUMD_BUSY", "Busy", AGXUMD_DEF_BUSY, 1}};

    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        char *old = getenv(k[i].env) ? strdup(getenv(k[i].env)) : NULL;

        unsetenv(k[i].env);
        CHECK_EQ(agx_kmt_knob(k[i].env, k[i].reg, k[i].dflt), k[i].want);
        setenv(k[i].env, "0", 1);
        CHECK_EQ(agx_kmt_knob(k[i].env, k[i].reg, k[i].dflt), 0);
        if (old) {
            setenv(k[i].env, old, 1);
            free(old);
        } else
            unsetenv(k[i].env);
    }
}
