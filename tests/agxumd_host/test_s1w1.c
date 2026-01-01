// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* S1-W1: depth / stencil pass forms behind DROPZ / ZCLRPASS (agxumd_scene.c, agxumd_cmd.c). */
#include <string.h>
#include "agx_test.h"
#include "agxumd_cmd.h"
#include "agxumd_gg.h"

static agx_target mk(uint32_t id, uint64_t va, uint32_t fmt)
{
    agx_target t;
    memset(&t, 0, sizeof t);
    t.gpu_va = va;
    t.width = t.height = 64;
    t.pitch_bytes = 64 * 4;
    t.size_bytes = 64 * 64 * 4;
    t.format = AGX_FMT_RGBA8_UNORM;
    t.dxgi_format = fmt;
    t.resource_id = id;
    return t;
}

/* two DSV clears of different slices of one allocation: one pass each with ZCLRPASS, one merged pass without */
TEST(dsv_clear_of_two_slices)
{
    agx_cl cl;
    agx_target a = mk(9, 0x300000000ull, 40), b = a;
    uint64_t keep = agx_gg_bits();

    a.zv.on = b.zv.on = 1;
    a.zv.slice = 0;
    b.zv.slice = 1;
    agx_gg_set(keep);        /* PKG206: ZCLRPASS is retired (no bit-clear form) */
    agx_cl_init(&cl);
    agx_cl_set_render_targets(&cl, 0, NULL, &a);
    agx_cl_clear_dsv(&cl, &a, AGX_CLEAR_DEPTH, 1.0f, 0);
    agx_cl_clear_dsv(&cl, &b, AGX_CLEAR_DEPTH, 0.5f, 0);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 2);
    agx_cl_free(&cl);
    agx_gg_set(keep);
}

/* a depth clear with an uncleared colour target bound and no draw: depth-only pass with ZCLRPASS */
TEST(dsv_clear_drops_the_loaded_colour)
{
    agx_cl cl;
    agx_target rt = mk(7, 0x300000000ull, 41), ds = mk(8, 0x310000000ull, 40);
    agx_ir_pass p;
    uint64_t keep = agx_gg_bits();

    agx_gg_set(keep);
    agx_cl_init(&cl);
    agx_cl_set_render_targets(&cl, 1, &rt, &ds);
    agx_cl_clear_dsv(&cl, &ds, AGX_CLEAR_DEPTH, 1.0f, 0);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 1);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
    CHECK_EQ(p.ex.num_rt, 0);
    CHECK_EQ(p.ex.has_dsv, 1);
    agx_cl_free(&cl);
    agx_gg_set(keep);
}

/* colour Clear + Loaded depth + a draw: two passes with DROPZ (the clear alone, then colour Load + depth Load), one pass without */
TEST(dropz_splits_the_colour_clear_from_a_loaded_depth_pass)
{
    agx_cl cl;
    agx_target rt = mk(7, 0x300000000ull, 28), ds = mk(8, 0x310000000ull, 40);
    agx_pipeline_ref pso = { 5, 0x100000000ull + 0x4000, 0x100000000ull + 0x8000 };
    agx_viewport vp = { 0, 0, 64, 64, 0, 1 };
    agx_rect sc = { 0, 0, 64, 64 };
    float red[4] = { 1, 0, 0, 1 };
    agx_ir_pass p;
    int pass;

    for (pass = 0; pass < 2; pass++) {      /* 0: the clear after the bind; 1: the clear before the depth target is bound (the front's order: the clear-only pass folds into the draw pass) */
        agx_cl_init(&cl);
        agx_cl_set_root_signature(&cl, 3);
        agx_cl_set_pipeline(&cl, &pso);
        if (pass == 0)
            agx_cl_set_render_targets(&cl, 1, &rt, &ds);
        else
            agx_cl_set_render_targets(&cl, 1, &rt, NULL);
        agx_cl_set_viewport(&cl, &vp);
        agx_cl_set_scissor(&cl, &sc);
        agx_cl_clear_rtv(&cl, &rt, red);
        if (pass == 1)
            agx_cl_set_render_targets(&cl, 1, &rt, &ds);
        agx_cl_set_topology(&cl, AGX_TOPO_TRIANGLELIST);
        agx_cl_draw(&cl, 3, 1, 0, 0);
        agx_cl_close(&cl);
        CHECK_EQ(agx_cl_pass_count(&cl), 2);
        {
            CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
            CHECK_EQ(p.ex.rt_load[0], AGX_LOAD_CLEAR);
            CHECK_EQ(p.ex.has_dsv, 0);
            CHECK_EQ(agx_cl_get_pass(&cl, 1, &p), 0);
            CHECK_EQ(p.ex.rt_load[0], AGX_LOAD_LOAD);
            CHECK_EQ(p.ex.has_dsv, 1);
        }
        agx_cl_free(&cl);
    }
}
