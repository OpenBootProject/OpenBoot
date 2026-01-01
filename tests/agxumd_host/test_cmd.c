// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* IR recording: the D3D12 triangle sequence and the pass-splitting rules of agxumd_cmd.c. */
#include <string.h>
#include "agx_test.h"
#include "agxumd_cmd.h"

#define RT_ID 7u

static agx_target mk_target(uint32_t id, uint64_t va)
{
    agx_target t;
    memset(&t, 0, sizeof t);
    t.gpu_va = va;
    t.width = 256;
    t.height = 256;
    t.pitch_bytes = 256 * 4;
    t.size_bytes = 256 * 256 * 4;
    t.format = AGX_FMT_RGBA8_UNORM;
    t.resource_id = id;
    return t;
}

static void kinds(const agx_cl *cl, agx_op_kind *out, uint32_t *n)
{
    *n = cl->count;
    for (uint32_t i = 0; i < cl->count; i++)
        out[i] = cl->ops[i].kind;
}

static void record_triangle(agx_cl *cl, const agx_target *rt)
{
    agx_pipeline_ref pso = { 5, 0x100000000ull + 0x4000, 0x100000000ull + 0x8000 };
    agx_viewport vp = { 0, 0, 256, 256, 0, 1 };
    agx_rect sc = { 0, 0, 256, 256 };
    agx_vertex_buffer vb = { 0, 0x200000000ull, 3 * 16, 16 };
    float red[4] = { 1, 0, 0, 1 };

    agx_cl_set_root_signature(cl, 3);
    agx_cl_set_pipeline(cl, &pso);
    agx_cl_set_render_target(cl, rt);
    agx_cl_set_viewport(cl, &vp);
    agx_cl_set_scissor(cl, &sc);
    agx_cl_clear_rtv(cl, rt, red);
    agx_cl_set_topology(cl, AGX_TOPO_TRIANGLELIST);
    agx_cl_set_vertex_buffer(cl, &vb);
    agx_cl_draw(cl, 3, 1, 0, 0);
    agx_cl_barrier(cl, rt->resource_id, 4 /*RENDER_TARGET*/, 0x800 /*COPY_SOURCE*/);
    agx_cl_close(cl);
}

TEST(triangle_sequence_is_one_clear_pass)
{
    agx_cl cl;
    agx_target rt = mk_target(RT_ID, 0x300000000ull);
    agx_op_kind k[32];
    uint32_t n;
    static const agx_op_kind want[] = {
        AGX_OP_BEGIN_PASS, AGX_OP_SET_ROOT_SIG, AGX_OP_SET_PIPELINE, AGX_OP_SET_VIEWPORT, AGX_OP_SET_SCISSOR,
        AGX_OP_SET_TOPOLOGY, AGX_OP_SET_VERTEX_BUFFER, AGX_OP_DRAW, AGX_OP_END_PASS, AGX_OP_BARRIER
    };

    agx_cl_init(&cl);
    record_triangle(&cl, &rt);
    kinds(&cl, k, &n);
    CHECK_EQ(n, sizeof want / sizeof want[0]);
    CHECK_MEM(k, want, sizeof want);
    CHECK_EQ(cl.error, 0);
    CHECK_EQ(cl.closed, 1);
    CHECK_EQ(agx_cl_pass_count(&cl), 1);
    agx_cl_free(&cl);
}

TEST(pass_carries_target_clear_and_draw)
{
    agx_cl cl;
    agx_target rt = mk_target(RT_ID, 0x300000000ull);
    agx_ir_pass p;

    agx_cl_init(&cl);
    record_triangle(&cl, &rt);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
    CHECK_EQ(p.target.gpu_va, 0x300000000ull);
    CHECK_EQ(p.target.width, 256);
    CHECK_EQ(p.load_action, AGX_LOAD_CLEAR);
    CHECK(p.clear_rgba[0] == 1.0f && p.clear_rgba[1] == 0.0f && p.clear_rgba[3] == 1.0f);
    CHECK_EQ(p.draw_count, 1);
    CHECK_EQ(p.has_pipeline, 1);
    CHECK_EQ(p.pipeline.pso_id, 5);
    CHECK_EQ(p.first_op, 0);
    CHECK_EQ(p.op_count, 9);
    CHECK(agx_cl_get_pass(&cl, 1, &p) != 0);
    agx_cl_free(&cl);
}

TEST(draw_without_clear_loads)
{
    agx_cl cl;
    agx_target rt = mk_target(RT_ID, 0x300000000ull);
    agx_ir_pass p;

    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 1);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
    CHECK_EQ(p.load_action, AGX_LOAD_LOAD);
    agx_cl_free(&cl);
}

TEST(s2w2_load_zero_turns_a_load_into_a_clear_to_zero_only_for_a_fresh_target)
{
    agx_cl cl;
    agx_target rt = mk_target(RT_ID, 0x300000000ull);
    agx_ir_pass p;

    for (int k = 0; k < 3; k++) {
        memset(&rt, 0, sizeof rt);
        rt = mk_target(RT_ID, 0x300000000ull);
        rt.fresh = (k == 1);                          /* fresh (k 1): a Clear; not fresh (k 0, 2): a Load */
        rt.dxgi_format = k == 3 ? 3u : k == 4 ? 28u : 0u;   /* R32G32B32A32_UINT / R8G8B8A8_UNORM */
        agx_cl_init(&cl);
        agx_cl_set_render_target(&cl, &rt);
        agx_cl_draw(&cl, 3, 1, 0, 0);
        agx_cl_close(&cl);
        CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
        CHECK_EQ(p.ex.rt_load[0], k == 1 ? AGX_LOAD_CLEAR : AGX_LOAD_LOAD);
        if (k == 1)
            CHECK(p.ex.rt_clear[0][0] == 0.0f && p.ex.rt_clear[0][3] == 0.0f);
        agx_cl_free(&cl);
    }
}

TEST(clear_after_draw_starts_new_pass)
{
    agx_cl cl;
    agx_target rt = mk_target(RT_ID, 0x300000000ull);
    float c[4] = { 0, 1, 0, 1 };

    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_clear_rtv(&cl, &rt, c);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_clear_rtv(&cl, &rt, c);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 2);
    agx_cl_free(&cl);
}

TEST(second_clear_before_draw_replaces_first)
{
    agx_cl cl;
    agx_target rt = mk_target(RT_ID, 0x300000000ull);
    float a[4] = { 1, 0, 0, 1 }, b[4] = { 0, 0, 1, 1 };
    agx_ir_pass p;

    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_clear_rtv(&cl, &rt, a);
    agx_cl_clear_rtv(&cl, &rt, b);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 1);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
    CHECK(p.clear_rgba[2] == 1.0f && p.clear_rgba[0] == 0.0f);
    CHECK_EQ(p.draw_count, 0);
    agx_cl_free(&cl);
}

TEST(target_change_ends_pass_and_state_is_replayed)
{
    agx_cl cl;
    agx_target a = mk_target(1, 0x300000000ull), b = mk_target(2, 0x310000000ull);
    agx_pipeline_ref pso = { 9, 0, 0 };
    agx_ir_pass p0, p1;
    uint32_t n_pipeline = 0;

    agx_cl_init(&cl);
    agx_cl_set_pipeline(&cl, &pso);
    agx_cl_set_render_target(&cl, &a);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_set_render_target(&cl, &b);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 2);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p0), 0);
    CHECK_EQ(agx_cl_get_pass(&cl, 1, &p1), 0);
    CHECK_EQ(p0.target.resource_id, 1);
    CHECK_EQ(p1.target.resource_id, 2);
    for (uint32_t i = 0; i < cl.count; i++)
        if (cl.ops[i].kind == AGX_OP_SET_PIPELINE)
            n_pipeline++;
    CHECK_EQ(n_pipeline, 2);   /* the pipeline set once is emitted into both passes */
    agx_cl_free(&cl);
}

TEST(same_target_rebind_keeps_pass)
{
    agx_cl cl;
    agx_target a = mk_target(1, 0x300000000ull);

    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &a);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_set_render_target(&cl, &a);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 1);
    agx_cl_free(&cl);
}

TEST(barrier_on_other_resource_keeps_pass)
{
    agx_cl cl;
    agx_target a = mk_target(1, 0x300000000ull);

    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &a);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_barrier(&cl, 99, 0, 1);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 1);
    agx_cl_free(&cl);
}

TEST(barrier_on_all_resources_ends_pass)
{
    agx_cl cl;
    agx_target a = mk_target(1, 0x300000000ull);

    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &a);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_barrier(&cl, 0, 0, 1);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 2);
    agx_cl_free(&cl);
}

TEST(draw_without_target_is_an_error)
{
    agx_cl cl;

    agx_cl_init(&cl);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    CHECK(cl.error != 0);
    CHECK(agx_cl_close(&cl) != 0);
    agx_cl_free(&cl);
}

TEST(recording_after_close_is_an_error)
{
    agx_cl cl;
    agx_target a = mk_target(1, 0x300000000ull);

    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &a);
    agx_cl_close(&cl);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    CHECK(cl.error != 0);
    agx_cl_free(&cl);
}

TEST(reset_drops_ops_and_reopens)
{
    agx_cl cl;
    agx_target a = mk_target(1, 0x300000000ull);

    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &a);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    agx_cl_reset(&cl);
    CHECK_EQ(cl.count, 0);
    CHECK_EQ(cl.closed, 0);
    CHECK_EQ(cl.error, 0);
    CHECK_EQ(agx_cl_pass_count(&cl), 0);
    agx_cl_free(&cl);
}

TEST(many_draws_grow_the_buffer)
{
    agx_cl cl;
    agx_target a = mk_target(1, 0x300000000ull);
    agx_ir_pass p;

    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &a);
    for (int i = 0; i < 1000; i++)
        agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(cl.error, 0);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
    CHECK_EQ(p.draw_count, 1000);
    agx_cl_free(&cl);
}

TEST(root_srv_buffer_is_emitted_before_the_draw_and_again_in_a_new_pass)
{
    agx_cl cl;
    agx_target rt = mk_target(RT_ID, 0x1000000);
    agx_target rt2 = mk_target(RT_ID + 1, 0x2000000);
    agx_pipeline_ref pso = { 5, 0, 0 };
    float c[4] = { 0, 0, 0, 1 };
    uint32_t n = 0, srvb = 0, first_srvb = 0xffffu, draw0 = 0xffffu;

    agx_cl_init(&cl);
    agx_cl_set_pipeline(&cl, &pso);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_clear_rtv(&cl, &rt, c);
    agx_cl_set_srv_buf(&cl, 4, 0x700000, 0x4000);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_set_render_target(&cl, &rt2);              /* a second pass: the buffer is state of the list, not of the pass */
    agx_cl_clear_rtv(&cl, &rt2, c);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(cl.error, 0);
    for (uint32_t i = 0; i < cl.count; i++) {
        if (cl.ops[i].kind == AGX_OP_SET_SRV_BUF) {
            srvb++;
            CHECK_EQ(cl.ops[i].u.srvb.reg, 4u); CHECK_EQ(cl.ops[i].u.srvb.gpu_va, 0x700000u); CHECK_EQ(cl.ops[i].u.srvb.size_bytes, 0x4000u);
            if (first_srvb == 0xffffu) first_srvb = i;
        } else if (cl.ops[i].kind == AGX_OP_DRAW && draw0 == 0xffffu)
            draw0 = i;
        n++;
    }
    CHECK_EQ(srvb, 2u);
    CHECK(first_srvb < draw0);
    agx_cl_free(&cl);
    agx_cl_init(&cl);
    agx_cl_set_srv_buf(&cl, AGX_CL_MAX_TEX, 0x1000, 16);          /* the first register past the IR's arrays (HIRES is unconditional since GGRETIRE6) */
    CHECK_EQ(cl.error, 1);
    agx_cl_free(&cl);
}

TEST(timestamp_stamp_is_an_op_that_does_not_split_the_pass)
{
    agx_cl cl;
    agx_target rt = mk_target(RT_ID, 0x1000000);
    agx_pipeline_ref pso = { 5, 0, 0 };
    float c[4] = { 0, 0, 0, 1 };
    uint64_t cell[2] = { 0, 0 };

    agx_cl_init(&cl);
    agx_cl_query_stamp(&cl, &cell[0]);
    agx_cl_set_pipeline(&cl, &pso);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_clear_rtv(&cl, &rt, c);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_query_stamp(&cl, &cell[1]);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(cl.error, 0);
    CHECK_EQ(agx_cl_pass_count(&cl), 1u);
    CHECK_EQ(cl.ops[0].kind, AGX_OP_QUERY_STAMP);
    CHECK(cl.ops[0].u.qstamp.slot == &cell[0]);
    agx_cl_free(&cl);
}

TEST(a_clear_only_pass_gets_one_internal_draw_and_a_pass_with_draws_is_left_alone)
{
    agx_cl cl;
    agx_target rt = mk_target(RT_ID, 0x1000000);
    agx_ir_pass p;
    float c[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    uint32_t draws = 0, pipes = 0;

    agx_cl_init(&cl);
    for (int k = 0; k < 3; k++)
        agx_cl_clear_rtv(&cl, &rt, c);               /* the clears of one pass: the last one is the colour */
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 1u);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
    CHECK_EQ(p.draw_count, 0u);
    CHECK_EQ(agx_cl_inject_null_draw(&cl, 0, 77, 256.0f, 128.0f), 0);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
    CHECK_EQ(p.draw_count, 1u);
    CHECK_EQ(p.ex.rt_load[0], AGX_LOAD_CLEAR);
    CHECK(p.ex.rt_clear[0][1] == 0.5f);
    CHECK_EQ(cl.ops[cl.count - 1].kind, AGX_OP_END_PASS);
    CHECK_EQ(cl.ops[cl.count - 1].u.end.draws, 1u);
    for (uint32_t i = 0; i < cl.count; i++) {
        draws += cl.ops[i].kind == AGX_OP_DRAW;
        if (cl.ops[i].kind == AGX_OP_SET_PIPELINE) { pipes++; CHECK_EQ(cl.ops[i].u.pipeline.pso_id, 77u); }
        if (cl.ops[i].kind == AGX_OP_SET_VIEWPORT) { CHECK(cl.ops[i].u.viewport.w == 256.0f && cl.ops[i].u.viewport.h == 128.0f); }
        if (cl.ops[i].kind == AGX_OP_DRAW) { CHECK_EQ(cl.ops[i].u.draw.vertex_count, 3u); CHECK_EQ(cl.ops[i].u.draw.topology, AGX_TOPO_TRIANGLELIST); }
    }
    CHECK_EQ(draws, 1u); CHECK_EQ(pipes, 1u);
    CHECK_EQ(agx_cl_inject_null_draw(&cl, 0, 77, 256.0f, 128.0f), -1);        /* it has a draw now */
    CHECK_EQ(agx_cl_inject_null_draw(&cl, 1, 77, 256.0f, 128.0f), -1);        /* no pass 1 */
    agx_cl_free(&cl);
}

/* INTEGRATION.md 034: the sequence D3D11On12 records for the d3d11scenes `depth` scene: ClearRenderTargetView and ClearDepthStencilView on views that are not bound yet, then OMSetRenderTargets(rtv, dsv) and the draws.
 * The two clear-only passes are folded into the draws pass as its load actions (no depth-only pass is left). */
TEST(d3d11on12_clears_before_the_bind_fold_into_the_pass_of_the_first_draw)
{
    agx_cl cl;
    agx_ir_pass p;
    agx_target rt = mk_target(RT_ID, 0x1000000), ds = mk_target(9, 0x2000000);
    float c[4] = { 0.1f, 0.2f, 0.3f, 1.0f };

    ds.format = AGX_FMT_RGBA8_UNORM;
    agx_cl_init(&cl);
    agx_cl_clear_rtv(&cl, &rt, c);
    agx_cl_clear_dsv(&cl, &ds, AGX_CLEAR_DEPTH, 1.0f, 0);
    agx_cl_set_render_targets(&cl, 1, &rt, &ds);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(cl.error, 0);
    CHECK_EQ(agx_cl_pass_count(&cl), 1u);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
    CHECK_EQ(p.draw_count, 2u);
    CHECK_EQ(p.load_action, AGX_LOAD_CLEAR);
    CHECK(p.clear_rgba[2] == 0.3f);
    CHECK_EQ(p.ex.rt_load[0], AGX_LOAD_CLEAR);
    CHECK(p.ex.rt_clear[0][1] == 0.2f);
    CHECK_EQ(p.ex.has_dsv, 1);
    CHECK_EQ(p.ex.depth_load, AGX_LOAD_CLEAR);
    CHECK(p.ex.depth_clear == 1.0f);
    CHECK_EQ(p.ex.stencil_load, AGX_LOAD_LOAD);
    agx_cl_free(&cl);
}

TEST(a_depth_clear_of_a_target_the_next_pass_does_not_use_stays_a_pass_of_its_own)
{
    agx_cl cl;
    agx_ir_pass p;
    agx_target rt = mk_target(RT_ID, 0x1000000), ds = mk_target(9, 0x2000000);
    float c[4] = { 0, 0, 0, 1 };

    agx_cl_init(&cl);
    agx_cl_clear_rtv(&cl, &rt, c);
    agx_cl_clear_dsv(&cl, &ds, AGX_CLEAR_DEPTH, 1.0f, 0);
    agx_cl_set_render_targets(&cl, 1, &rt, NULL);                  /* the depth target is not bound by the draws */
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 2u);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);                      /* the depth-only pass, in order, before the draws pass */
    CHECK_EQ(p.ex.num_rt, 0u);
    CHECK_EQ(p.ex.depth_load, AGX_LOAD_CLEAR);
    CHECK_EQ(agx_cl_get_pass(&cl, 1, &p), 0);
    CHECK_EQ(p.draw_count, 1u);
    CHECK_EQ(p.ex.rt_load[0], AGX_LOAD_CLEAR);                     /* its own colour clear folded */
    agx_cl_free(&cl);
}

/* the d3d11scenes `cbuf` scene: clear, draw, UpdateSubresource of the constant buffer (a buffer copy), draw: two passes with the copy between them (the front runs it between the two generations) */
TEST(d3d11on12_a_buffer_copy_between_two_draws_makes_two_passes_with_the_copy_between)
{
    agx_cl cl;
    agx_target rt = mk_target(RT_ID, 0x1000000);
    agx_copy_resource cp;
    float c[4] = { 0.1f, 0.1f, 0.2f, 1 };
    uint32_t begins = 0, copy_at = 0, begin_at[2] = { 0, 0 };

    memset(&cp, 0, sizeof cp);
    cp.is_buffer = 1; cp.bytes = 32; cp.dst_va = 0x5000; cp.src_va = 0x6000;
    agx_cl_init(&cl);
    agx_cl_clear_rtv(&cl, &rt, c);
    agx_cl_set_render_targets(&cl, 1, &rt, NULL);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_copy_resource(&cl, &cp);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 2u);
    for (uint32_t i = 0; i < cl.count; i++) {
        if (cl.ops[i].kind == AGX_OP_BEGIN_PASS && begins < 2)
            begin_at[begins++] = i;
        if (cl.ops[i].kind == AGX_OP_COPY_RESOURCE)
            copy_at = i;
    }
    CHECK(begin_at[0] < copy_at && copy_at < begin_at[1]);
    agx_cl_free(&cl);
}

TEST(d3d11on12_a_clear_then_a_constant_buffer_update_then_the_first_draw_is_one_pass)
{
    agx_cl cl;
    agx_ir_pass p;
    agx_target rt = mk_target(RT_ID, 0x1000000);
    agx_copy_resource cp;
    float c[4] = { 0.1f, 0.1f, 0.2f, 1 };
    uint32_t copies = 0;

    memset(&cp, 0, sizeof cp);
    cp.is_buffer = 1; cp.bytes = 32; cp.dst_va = 0x5000; cp.src_va = 0x6000;
    agx_cl_init(&cl);
    agx_cl_clear_rtv(&cl, &rt, c);
    agx_cl_barrier(&cl, 99, 0, 1);                                  /* COMMON -> COPY_DEST of the constant buffer: inside the open clear pass */
    agx_cl_copy_resource(&cl, &cp);                                 /* UpdateSubresource of a buffer between the clear and the draw (ends the pass) */
    agx_cl_barrier(&cl, 99, 1, 0);
    agx_cl_set_render_targets(&cl, 1, &rt, NULL);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 1u);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
    CHECK_EQ(p.ex.rt_load[0], AGX_LOAD_CLEAR);
    CHECK_EQ(p.draw_count, 1u);
    for (uint32_t i = 0; i < cl.count; i++)
        copies += cl.ops[i].kind == AGX_OP_COPY_RESOURCE;
    CHECK_EQ(copies, 1u);                                           /* the copy is still in the list, before the pass */
    {
        uint32_t ci = 0, bi = 0;

        for (uint32_t i = 0; i < cl.count; i++) {
            if (cl.ops[i].kind == AGX_OP_COPY_RESOURCE) ci = i;
            if (cl.ops[i].kind == AGX_OP_BEGIN_PASS) bi = i;
        }
        CHECK(ci < bi);
    }
    agx_cl_free(&cl);
}

/* TDRDEV: after a recovery DWM re-renders its whole scene in one list whose passes change the viewport / scissor between draws; generator v1 builds one of each per pass and refused the list
 * (the D3D12 device was removed, dwm fail-fast in a loop).  A draw with another viewport / scissor than the pass's first draw opens a new pass that loads the first one's result. */
static void tdr_draw_with(agx_cl *cl, const agx_viewport *vp, const agx_rect *sc)
{
    agx_cl_set_viewport(cl, vp);
    agx_cl_set_scissor(cl, sc);
    agx_cl_draw(cl, 3, 1, 0, 0);
}

TEST(tdrdev_another_viewport_or_scissor_between_draws_splits_the_pass_and_the_second_loads)
{
    agx_cl cl;
    agx_target rt = mk_target(RT_ID, 0x300000000ull);
    agx_pipeline_ref pso = { 5, 0x100000000ull + 0x4000, 0x100000000ull + 0x8000 };
    agx_vertex_buffer vb = { 0, 0x200000000ull, 3 * 16, 16 };
    agx_viewport v0 = { 0, 0, 256, 256, 0, 1 }, v1 = { 16, 16, 64, 64, 0, 1 };
    agx_rect s0 = { 0, 0, 256, 256 }, s1 = { 0, 0, 100, 100 };
    float red[4] = { 1, 0, 0, 1 };
    agx_ir_pass p;

    agx_cl_init(&cl);
    agx_cl_set_root_signature(&cl, 3);
    agx_cl_set_pipeline(&cl, &pso);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_clear_rtv(&cl, &rt, red);
    agx_cl_set_topology(&cl, AGX_TOPO_TRIANGLELIST);
    agx_cl_set_vertex_buffer(&cl, &vb);
    tdr_draw_with(&cl, &v0, &s0);
    tdr_draw_with(&cl, &v0, &s0);                    /* the same state again: still one pass */
    CHECK_EQ(agx_cl_pass_count(&cl), 1u);
    tdr_draw_with(&cl, &v1, &s0);                    /* another viewport */
    CHECK_EQ(agx_cl_pass_count(&cl), 2u);
    tdr_draw_with(&cl, &v1, &s1);                    /* another scissor */
    CHECK_EQ(agx_cl_pass_count(&cl), 3u);
    tdr_draw_with(&cl, &v1, &s1);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 3u);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
    CHECK_EQ(p.draw_count, 2u);
    CHECK_EQ(p.ex.rt_load[0], AGX_LOAD_CLEAR);
    for (uint32_t k = 1; k < 3; k++) {
        CHECK_EQ(agx_cl_get_pass(&cl, k, &p), 0);
        CHECK_EQ(p.ex.rt_load[0], AGX_LOAD_LOAD);    /* what the first pass drew stays */
        CHECK(p.has_viewport && p.has_pipeline && p.has_vb && p.has_topology);   /* the state is re-emitted in the new pass */
    }
    CHECK_EQ(agx_cl_get_pass(&cl, 1, &p), 0);
    CHECK(p.viewport.x == 16.0f && p.has_scissor && p.scissor.right == 256);
    CHECK_EQ(agx_cl_get_pass(&cl, 2, &p), 0);
    CHECK(p.scissor.right == 100 && p.draw_count == 2u);
    agx_cl_free(&cl);
}


/* PASSMERGE: with the bit a viewport / scissor change keeps the pass (the generator emits the viewport and scissor entry per draw); a pass with more than 64 distinct scissors is split; the bit clear is the TDRDEV test above */
TEST(passmerge_keeps_one_pass_across_viewport_and_scissor_changes_and_splits_past_64_scissors)
{
    agx_cl cl;
    agx_target rt = mk_target(RT_ID, 0x300000000ull);
    agx_pipeline_ref pso = { 5, 0x100000000ull + 0x4000, 0x100000000ull + 0x8000 };
    agx_vertex_buffer vb = { 0, 0x200000000ull, 3 * 16, 16 };
    agx_viewport v0 = { 0, 0, 256, 256, 0, 1 }, v1 = { 16, 16, 64, 64, 0, 1 };
    agx_rect s0 = { 0, 0, 256, 256 }, s1 = { 0, 0, 100, 100 };
    float red[4] = { 1, 0, 0, 1 };
    agx_ir_pass p;
    uint32_t i;

    agx_cl_init(&cl);
    cl.pass_merge = 1;
    agx_cl_set_root_signature(&cl, 3);
    agx_cl_set_pipeline(&cl, &pso);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_clear_rtv(&cl, &rt, red);
    agx_cl_set_topology(&cl, AGX_TOPO_TRIANGLELIST);
    agx_cl_set_vertex_buffer(&cl, &vb);
    tdr_draw_with(&cl, &v0, &s0);
    tdr_draw_with(&cl, &v1, &s0);
    tdr_draw_with(&cl, &v1, &s1);
    tdr_draw_with(&cl, &v0, &s1);
    CHECK_EQ(agx_cl_pass_count(&cl), 1u);
    for (i = 0; i < 100; i++) {                      /* 100 more distinct scissors: the pass is split once 64 are in */
        agx_rect s = { 0, 0, 10 + (int32_t)i, 10 };

        tdr_draw_with(&cl, &v0, &s);
    }
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 2u);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
    CHECK_EQ(p.ex.rt_load[0], AGX_LOAD_CLEAR);
    CHECK_EQ(agx_cl_get_pass(&cl, 1, &p), 0);
    CHECK_EQ(p.ex.rt_load[0], AGX_LOAD_LOAD);
    agx_cl_free(&cl);
}

static int pm_tile_read_fn(void *user, uint32_t pso_id)
{
    (void)user;
    return pso_id != 6u;
}

TEST(passmerge_still_splits_at_a_viewport_change_when_the_pipeline_changes_too)
{
    agx_cl cl;
    agx_target rt = mk_target(RT_ID, 0x300000000ull);
    agx_pipeline_ref pso = { 5, 0x100000000ull + 0x4000, 0x100000000ull + 0x8000 }, pso2 = { 6, 0x100000000ull + 0x5000, 0x100000000ull + 0x9000 }, pso3 = { 7, 0x100000000ull + 0x6000, 0x100000000ull + 0xa000 };
    agx_viewport v0 = { 0, 0, 256, 256, 0, 1 }, v1 = { 16, 16, 64, 64, 0, 1 };
    agx_rect s0 = { 0, 0, 256, 256 };

    agx_cl_init(&cl);
    cl.pass_merge = 1;
    agx_cl_set_root_signature(&cl, 3);
    agx_cl_set_pipeline(&cl, &pso);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_set_topology(&cl, AGX_TOPO_TRIANGLELIST);
    tdr_draw_with(&cl, &v0, &s0);
    tdr_draw_with(&cl, &v1, &s0);                    /* same pipeline: one pass */
    CHECK_EQ(agx_cl_pass_count(&cl), 1u);
    agx_cl_set_pipeline(&cl, &pso2);
    tdr_draw_with(&cl, &v0, &s0);                    /* another pipeline and another viewport: a new pass (the old shape, ALPHA2DRAW) */
    CHECK_EQ(agx_cl_pass_count(&cl), 2u);
    cl.pso_tile_read = pm_tile_read_fn;              /* pso 6 cannot read the tile colour: the same draw keeps the pass; pso 7 can: it splits */
    tdr_draw_with(&cl, &v1, &s0);
    CHECK_EQ(agx_cl_pass_count(&cl), 2u);
    agx_cl_set_pipeline(&cl, &pso3);
    tdr_draw_with(&cl, &v0, &s0);
    CHECK_EQ(agx_cl_pass_count(&cl), 3u);
    agx_cl_set_pipeline(&cl, &pso);
    tdr_draw_with(&cl, &v1, &s0);                    /* back to pso 5 (not the pass's pipeline), which the callback does not know: it reads the tile (yes): splits */
    CHECK_EQ(agx_cl_pass_count(&cl), 4u);
    agx_cl_close(&cl);
    agx_cl_free(&cl);
}

static void pm_bound_draw(agx_cl *cl, const agx_target *rt, const agx_pipeline_ref *pso)
{
    agx_viewport vp = { 0, 0, 256, 256, 0, 1 };
    agx_rect sc = { 0, 0, 256, 256 };
    agx_vertex_buffer vb = { 0, 0x200000000ull, 3 * 16, 16 };

    agx_cl_set_root_signature(cl, 3);
    agx_cl_set_pipeline(cl, pso);
    agx_cl_set_render_target(cl, rt);
    agx_cl_set_viewport(cl, &vp);
    agx_cl_set_scissor(cl, &sc);
    agx_cl_set_topology(cl, AGX_TOPO_TRIANGLELIST);
    agx_cl_set_vertex_buffer(cl, &vb);
    agx_cl_draw(cl, 3, 1, 0, 0);
}

/* draw A, clear B (not bound: a clear-only pass), draw A, [sample B], draw B: fold_clear_passes cannot reach the clear (a pass with draws sits in front of the second B pass) */
static void pm_clear_scene(agx_cl *cl, int pass_merge, int a_samples_b)
{
    agx_target a = mk_target(7, 0x1000000), b = mk_target(8, 0x2000000);
    agx_pipeline_ref pso = { 5, 0x100000000ull + 0x4000, 0x100000000ull + 0x8000 };
    float c[4] = { 0.25f, 0.5f, 0.75f, 1 };
    agx_srv s;

    memset(&s, 0, sizeof s);
    s.resource_id = 8; s.gpu_va = 0x2000000; s.size_bytes = b.size_bytes; s.width = s.height = 256;
    agx_cl_init(cl);
    cl->pass_merge = pass_merge;
    pm_bound_draw(cl, &a, &pso);
    agx_cl_clear_rtv(cl, &b, c);
    pm_bound_draw(cl, &a, &pso);
    if (a_samples_b)
        agx_cl_set_srv(cl, 0, &s);
    agx_cl_draw(cl, 3, 1, 0, 0);
    pm_bound_draw(cl, &b, &pso);
    agx_cl_close(cl);
}

TEST(passmerge_moves_a_clear_only_pass_into_the_later_pass_on_that_target_across_passes_that_do_not_touch_it)
{
    agx_cl cl;
    agx_ir_pass p;
    uint32_t moved = 0, before = 0;

    pm_clear_scene(&cl, 0, 0);                       /* the bit clear: A, B clear, A, B: 4 passes */
    CHECK_EQ(agx_cl_pass_count(&cl), 4u);
    agx_cl_free(&cl);
    agx_cl_passmerge_stats(&before, NULL, NULL, NULL);
    pm_clear_scene(&cl, 1, 0);
    agx_cl_passmerge_stats(&moved, NULL, NULL, NULL);
    CHECK_EQ(moved - before, 1u);
    CHECK_EQ(agx_cl_pass_count(&cl), 3u);
    CHECK_EQ(agx_cl_get_pass(&cl, 2, &p), 0);
    CHECK_EQ(p.ex.rt[0].resource_id, 8u);
    CHECK_EQ(p.ex.rt_load[0], AGX_LOAD_CLEAR);       /* the clear is its load action */
    CHECK_EQ(p.load_action, AGX_LOAD_CLEAR);
    CHECK(p.clear_rgba[1] == 0.5f);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
    CHECK_EQ(p.ex.rt_load[0], AGX_LOAD_LOAD);
    agx_cl_free(&cl);
}

TEST(passmerge_keeps_the_clear_only_pass_when_a_pass_in_between_samples_the_cleared_target)
{
    agx_cl cl;
    uint32_t moved0 = 0, moved1 = 0;

    agx_cl_passmerge_stats(&moved0, NULL, NULL, NULL);
    pm_clear_scene(&cl, 1, 1);
    agx_cl_passmerge_stats(&moved1, NULL, NULL, NULL);
    CHECK_EQ(moved1 - moved0, 0u);
    CHECK_EQ(agx_cl_pass_count(&cl), 4u);
    agx_cl_free(&cl);
}

/* DWMCOPY.md: a copy into a compressed target is a pass of its own between the application's passes: the destination loaded, the copy pipeline, the viewport that places the whole source at
 * the copy's offset, the scissor = the destination box, the source at t0 / s0, one 3-vertex draw; the application's state is emitted again in the pass after it */
TEST(dwmcopy_a_copy_pass_sits_between_the_application_passes_and_the_state_comes_back)
{
    agx_cl cl;
    agx_target rt = mk_target(RT_ID, 0x100000000ull), dst = mk_target(9, 0x300000000ull);
    agx_ir_pass p;
    agx_cl_blit_desc b;
    uint32_t i, srv = 0, smp = 0;

    agx_pipeline_ref pso = { 5, 0, 0 };
    agx_viewport vp = { 0, 0, 256, 256, 0, 1 };
    agx_vertex_buffer vb = { 0, 0x200000000ull, 3 * 16, 16 };

    agx_cl_init(&cl);
    agx_cl_set_root_signature(&cl, 3);
    agx_cl_set_pipeline(&cl, &pso);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_set_viewport(&cl, &vp);
    agx_cl_set_topology(&cl, AGX_TOPO_TRIANGLELIST);
    agx_cl_set_vertex_buffer(&cl, &vb);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    memset(&b, 0, sizeof b);
    dst.width = 448; dst.height = 320; dst.layout = AGX_LAYOUT_COMPRESSED;
    b.dst = dst;
    b.pso.pso_id = 0xf0000010u;
    b.vp.x = 84; b.vp.y = 52; b.vp.w = 448; b.vp.h = 320; b.vp.zmax = 1;     /* box (16,8)-(200,150) of a 448x320 source to (100,60) */
    b.sc.left = 100; b.sc.top = 60; b.sc.right = 284; b.sc.bottom = 202;
    b.src.resource_id = 11; b.src.gpu_va = 0x400000000ull; b.src.width = 448; b.src.height = 320; b.src.dxgi_format = 87; b.src.mip_levels = 1;
    b.smp.addr_u = b.smp.addr_v = b.smp.addr_w = 3;
    agx_cl_blit(&cl, &b);
    agx_cl_draw(&cl, 3, 1, 0, 0);                     /* the application again: its target, pipeline, viewport */
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 3u);
    CHECK_EQ(agx_cl_get_pass(&cl, 1, &p), 0);
    CHECK_EQ(p.draw_count, 1u);
    CHECK_EQ(p.ex.num_rt, 1u);
    CHECK_EQ(p.ex.rt[0].resource_id, 9u);
    CHECK_EQ(p.ex.rt_load[0], AGX_LOAD_LOAD);         /* the rest of the destination stays */
    CHECK(!p.ex.has_dsv);
    CHECK(p.has_pipeline && p.pipeline.pso_id == 0xf0000010u);
    CHECK(p.has_viewport && p.viewport.x == 84.0f && p.viewport.y == 52.0f && p.viewport.w == 448.0f && p.viewport.h == 320.0f);
    CHECK(p.has_scissor && p.scissor.left == 100 && p.scissor.top == 60 && p.scissor.right == 284 && p.scissor.bottom == 202);
    CHECK(!p.has_vb);
    CHECK_EQ(p.draw.vertex_count, 3u);
    for (i = p.first_op; i < p.first_op + p.op_count; i++) {
        if (cl.ops[i].kind == AGX_OP_SET_SRV) { srv++; CHECK(cl.ops[i].u.srv.reg == 0 && cl.ops[i].u.srv.srv.gpu_va == 0x400000000ull); }
        if (cl.ops[i].kind == AGX_OP_SET_SAMPLER) { smp++; CHECK(cl.ops[i].u.sampler.reg == 0 && cl.ops[i].u.sampler.smp.addr_u == 3); }
        CHECK(cl.ops[i].kind != AGX_OP_SET_VERTEX_BUFFER && cl.ops[i].kind != AGX_OP_SET_ROOT_SIG && cl.ops[i].kind != AGX_OP_SET_CBV);
    }
    CHECK_EQ(srv, 1u);
    CHECK_EQ(smp, 1u);
    CHECK_EQ(agx_cl_get_pass(&cl, 2, &p), 0);
    CHECK_EQ(p.ex.rt[0].resource_id, RT_ID);
    CHECK_EQ(p.ex.rt_load[0], AGX_LOAD_LOAD);
    CHECK(p.has_pipeline && p.pipeline.pso_id == 5u);
    CHECK(p.has_viewport && p.viewport.x == 0.0f && p.viewport.w == 256.0f);
    CHECK(p.has_vb);
    agx_cl_free(&cl);
}

/* DWMCOPY.md: a clear of the destination right before the copy becomes the copy pass's load action (D3D11On12 clears, then copies a box) */
TEST(dwmcopy_a_clear_of_the_destination_before_the_copy_is_its_load_action)
{
    agx_cl cl;
    agx_target dst = mk_target(9, 0x300000000ull);
    agx_ir_pass p;
    agx_cl_blit_desc b;
    float green[4] = { 0, 1, 0, 1 };

    agx_cl_init(&cl);
    dst.layout = AGX_LAYOUT_COMPRESSED;
    agx_cl_clear_rtv(&cl, &dst, green);
    memset(&b, 0, sizeof b);
    b.dst = dst; b.pso.pso_id = 0xf0000011u;
    b.vp.w = 64; b.vp.h = 64; b.vp.zmax = 1;
    b.sc.right = 64; b.sc.bottom = 64;
    b.src.gpu_va = 0x400000000ull; b.src.width = 64; b.src.height = 64;
    agx_cl_blit(&cl, &b);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 1u);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
    CHECK_EQ(p.ex.rt_load[0], AGX_LOAD_CLEAR);
    CHECK(p.ex.rt_clear[0][1] == 1.0f && p.draw_count == 1u);
    agx_cl_free(&cl);
}

/* GG4U2 P.2: every viewport / scissor of an RSSetViewports call is recorded (ops 1..n-1 after the first); a one-viewport call after it drops them */
TEST(all_viewports_and_scissors_are_recorded)
{
    agx_cl cl;
    agx_target rt = mk_target(RT_ID, 0x300000000ull);
    agx_pipeline_ref pso = { 5, 0x100000000ull + 0x4000, 0x100000000ull + 0x8000 };
    agx_viewport vp[3] = { { 0, 0, 64, 64, 0, 1 }, { 64, 0, 64, 64, 0, 1 }, { 0, 64, 64, 64, 0.25f, 0.5f } };
    agx_rect sc[3] = { { 0, 0, 8, 8 }, { 1, 1, 9, 9 }, { 2, 2, 10, 10 } };
    uint32_t nvn = 0, nsn = 0, i;

    agx_cl_init(&cl);
    agx_cl_set_pipeline(&cl, &pso);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_set_viewports(&cl, 3, vp);
    agx_cl_set_scissors(&cl, 3, sc);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_set_viewport(&cl, vp);                       /* one viewport again: the extras are gone */
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    for (i = 0; i < cl.count; i++) {
        if (cl.ops[i].kind == AGX_OP_SET_VIEWPORT_N) {
            CHECK_EQ(cl.ops[i].u.vpn.index, 1 + nvn);
            CHECK_EQ(cl.ops[i].u.vpn.vp.zmax == (nvn ? 0.5f : 1.0f), 1);
            nvn++;
        }
        nsn += cl.ops[i].kind == AGX_OP_SET_SCISSOR_N;
    }
    CHECK_EQ(nvn, 2u);
    CHECK_EQ(nsn, 2u);
    agx_cl_free(&cl);
}

/* BINDLIM: the codes of vertex b3..b13 / pixel b2..b13 have state entries 8..30; the old codes keep entries 0..7 */
TEST(bindlim_cbv_codes_map_to_their_own_entries)
{
    uint32_t i;

    for (i = 0; i < 3; i++)
        CHECK_EQ(agx_cbv_index(i), i);
    CHECK_EQ(agx_cbv_index(AGX_CBV_VS(2)), 5);
    CHECK_EQ(agx_cbv_index(AGX_CBV_PS(1)), 7);
    CHECK_EQ(agx_cbv_index(AGX_CBV_VSX(3)), 8);
    CHECK_EQ(agx_cbv_index(AGX_CBV_VSX(13)), 18);
    CHECK_EQ(agx_cbv_index(AGX_CBV_PSX(2)), 19);
    CHECK_EQ(agx_cbv_index(AGX_CBV_PSX(13)), 30);
    CHECK_EQ(agx_cbv_index(AGX_CBV_VSX(14)), -1);
    CHECK_EQ(agx_cbv_index(AGX_CBV_PSX(14)), -1);
    CHECK_EQ(agx_cbv_index(AGX_CBV_VSX(2)), -1);
    for (i = 0; i < AGX_CBV_ENTRIES; i++)
        CHECK_EQ(agx_cbv_index(agx_cbv_code(i)), i);
}

/* RSFIX (the p212 multithreadedrendering11 busy loop): a list of one pass with N draws, each with its own vertex buffer, constant buffers and SRV, is split every 9 draws by the front (SMALLS /
 * REGIONSPLIT: one split per distinct table).  Every split repeated ALL state ops in front of it into the next pass, so pass j carried j * 9 draws' state: hundreds of passes cost
 * quadratic memory and time (1 s a pass at pass 400).  Under REGIONSPLIT only the state in force is repeated: the last op of each identity. */
#define RSF_DRAWS 3600u
#define RSF_SEG 9u

static void rsf_record(agx_cl *cl, agx_target *rt)
{
    agx_pipeline_ref pso = { 5, 0x100000000ull + 0x4000, 0x100000000ull + 0x8000 };
    agx_viewport vp = { 0, 0, 256, 256, 0, 1 };
    agx_rect sc = { 0, 0, 256, 256 };
    agx_srv srv;
    float red[4] = { 1, 0, 0, 1 };

    memset(&srv, 0, sizeof srv);
    agx_cl_init(cl);
    agx_cl_set_root_signature(cl, 3);
    agx_cl_set_pipeline(cl, &pso);
    agx_cl_set_render_target(cl, rt);
    agx_cl_set_viewport(cl, &vp);
    agx_cl_set_scissor(cl, &sc);
    agx_cl_clear_rtv(cl, rt, red);
    agx_cl_set_topology(cl, AGX_TOPO_TRIANGLELIST);
    for (uint32_t i = 0; i < RSF_DRAWS; i++) {
        agx_vertex_buffer vb = { 0, 0x200000000ull + (uint64_t)i * 0x1000u, 3 * 16, 16 };

        agx_cl_set_vertex_buffer(cl, &vb);
        agx_cl_set_cbv(cl, 0, 0x400000000ull + (uint64_t)i * 0x100u, 256);
        agx_cl_set_cbv(cl, 1, 0x500000000ull + (uint64_t)i * 0x100u, 256);
        agx_cl_draw(cl, 3, 1, 0, 0);
    }
    agx_cl_close(cl);
}

/* splits pass 0, then each remainder (pass k+1), at draw RSF_SEG until the remainder is short; returns the passes made and the state ops (non-draw ops) of the last pass */
static uint32_t rsf_split_all(agx_cl *cl, uint32_t *last_ops, uint64_t *sum_ops)
{
    uint32_t k = 0;
    agx_ir_pass p;

    *sum_ops = 0;
    for (;;) {
        if (agx_cl_get_pass(cl, k, &p) != 0)
            return 0;
        if (p.draw_count <= RSF_SEG)
            break;
        if (agx_cl_split_pass(cl, k, RSF_SEG) != 0)
            return 0;
        *sum_ops += cl->count;
        k++;
    }
    agx_cl_get_pass(cl, k, &p);
    *last_ops = p.op_count;
    return k + 1;
}

TEST(rsfix_a_list_split_every_nine_draws_stays_flat)
{
    agx_cl b;
    agx_target rt = mk_target(RT_ID, 0x300000000ull);
    uint32_t nb, lb = 0;
    uint64_t sb = 0;
    agx_ir_pass pb;

    /* GGRETIRE7: REGIONSPLIT is unconditional; the bit-clear half of this test (the quadratic history copy: the last pass carried the history of all earlier ones) is gone with the bit */
    rsf_record(&b, &rt);
    nb = rsf_split_all(&b, &lb, &sb);
    CHECK_EQ(nb, RSF_DRAWS / RSF_SEG);
    CHECK(lb < 200u);                                  /* RSFIX: a segment's own 9 draws + the state in force (a bounded set) */
    CHECK_EQ(agx_cl_get_pass(&b, nb - 1, &pb), 0);
    CHECK(pb.has_vb && pb.has_viewport && pb.has_pipeline);
    agx_cl_free(&b);
}
