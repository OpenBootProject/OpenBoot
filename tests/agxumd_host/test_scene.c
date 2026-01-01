// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The state the front layer captures arrives in the scene struct (agxumd_scene.h) exactly as it was set: draw list, indexed draws, index / vertex buffers,
 * pipeline description, topology, viewport / scissor per draw, up to 8 targets + depth with their clears, one SRV + sampler, texture uploads.  No template or
 * cache is needed: the front keeps and serialises what it is given (generator v0 is not asked). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_gen1.h"
#include "agxumd_front.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_scene.h"
#include "agxumd_bind.h"
#include "agxumd_gg.h"

static void on_err(void *user, int err) { (void)user; (void)err; }

typedef struct sfx {
    agx_kmt *k;
    agx_front *front;
    agx_flist l;
    agx_front_shader vs, ps;
    agx_scene *sc;
} sfx;

static void sfx_open(sfx *s)
{
    agx_front_config fc;

    memset(s, 0, sizeof *s);
    memset(&fc, 0, sizeof fc);
    s->k = agx_kmt_fake_open();
    s->front = agx_front_create(s->k, &fc);
    agx_flist_init(&s->l, s->front, on_err, NULL);
    s->vs.code = (uint8_t *)calloc(1, 8); s->vs.size = 8; s->vs.key = 0xaaaa0001ull;
    s->ps.code = (uint8_t *)calloc(1, 8); s->ps.size = 8; s->ps.key = 0xbbbb0002ull;
    s->sc = (agx_scene *)malloc(sizeof *s->sc);
}

static void sfx_close(sfx *s)
{
    free(s->vs.code); free(s->ps.code); free(s->sc);
    agx_flist_free(&s->l);
    agx_front_destroy(s->front);
    agx_kmt_close(s->k);
}

static agx_target mk(uint32_t id, uint64_t va, uint32_t fmt)
{
    agx_target t;

    memset(&t, 0, sizeof t);
    t.gpu_va = va; t.size_bytes = 0x10000; t.width = 64; t.height = 32; t.pitch_bytes = 256;
    t.format = AGX_FMT_RGBA8_UNORM; t.resource_id = id; t.layout = AGX_LAYOUT_COMPRESSED; t.dxgi_format = fmt;
    return t;
}

static int build(sfx *s, uint32_t pass)
{
    char why[200];

    agx_flist_close(&s->l);
    if (agx_front_scene(s->front, &s->l, pass, s->sc, why, sizeof why) != 0) {
        printf("scene: %s\n", why);
        return -1;
    }
    return 0;
}

TEST(scene_draw_list_keeps_every_draw_with_its_arguments)
{
    sfx s;
    agx_target rt = mk(1, 0x100000, AGX_DXGI_R8G8B8A8_UNORM);
    agx_front_elem el[1] = { { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 } };
    agx_front_pso_desc d;
    agx_vertex_buffer vb = { 0, 0x200000, 480, 48 };

    sfx_open(&s);
    memset(&d, 0, sizeof d);
    d.id = 7; d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 1; d.have_layout = 1; d.nelem = 1; d.elem = el;
    CHECK_EQ(agx_front_pso_create(s.front, &d, &s.vs, &s.ps), 0);
    agx_flist_set_pipeline(&s.l, 7);
    agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
    agx_flist_set_topology(&s.l, AGX_TOPO_TRIANGLELIST);
    agx_flist_set_vertex_buffers(&s.l, 0, 1, &vb);
    agx_flist_draw(&s.l, 3, 1, 0, 0);
    agx_flist_draw(&s.l, 6, 4, 3, 2);
    agx_flist_set_topology(&s.l, AGX_TOPO_TRIANGLESTRIP);
    agx_flist_draw(&s.l, 4, 1, 9, 0);
    agx_flist_set_index_buffer(&s.l, 0x300000, 96, 57);
    agx_flist_draw_indexed(&s.l, 36, 2, 5, -3, 7);
    CHECK_EQ(s.l.refused, 0);
    CHECK_EQ(build(&s, 0), 0);
    CHECK_EQ(agx_cl_pass_count(&s.l.cl), 1);
    CHECK_EQ(s.sc->ndraws, 4);
    CHECK_EQ(s.sc->draws[0].indexed, 0); CHECK_EQ(s.sc->draws[0].count, 3); CHECK_EQ(s.sc->draws[0].instance_count, 1);
    CHECK_EQ(s.sc->draws[1].count, 6); CHECK_EQ(s.sc->draws[1].instance_count, 4); CHECK_EQ(s.sc->draws[1].first, 3); CHECK_EQ(s.sc->draws[1].first_instance, 2);
    CHECK_EQ(s.sc->draws[0].topology, AGX_TOPO_TRIANGLELIST);
    CHECK_EQ(s.sc->draws[2].topology, AGX_TOPO_TRIANGLESTRIP); CHECK_EQ(s.sc->draws[2].first, 9);
    CHECK_EQ(s.sc->draws[3].indexed, 1); CHECK_EQ(s.sc->draws[3].count, 36); CHECK_EQ(s.sc->draws[3].instance_count, 2);
    CHECK_EQ(s.sc->draws[3].first, 5); CHECK_EQ(s.sc->draws[3].base_vertex, -3); CHECK_EQ(s.sc->draws[3].first_instance, 7);
    CHECK_EQ(s.sc->draws[3].ib.gpu_va, 0x300000); CHECK_EQ(s.sc->draws[3].ib.size_bytes, 96); CHECK_EQ(s.sc->draws[3].ib.format, AGX_INDEX_U16);
    CHECK_EQ(s.sc->draws[2].ib.format, AGX_INDEX_NONE);                  /* the index buffer was set after that draw */
    CHECK_EQ(s.sc->npipes, 1);
    CHECK_EQ(s.sc->draws[0].pipeline, 0);
    sfx_close(&s);
}

TEST(scene_index_buffer_formats_and_vertex_buffers_of_several_slots)
{
    sfx s;
    agx_target rt = mk(1, 0x100000, AGX_DXGI_R8G8B8A8_UNORM);
    agx_vertex_buffer v01[2] = { { 0, 0x200000, 480, 48 }, { 0, 0x210000, 64, 16 } };
    agx_vertex_buffer v5 = { 0, 0x220000, 128, 8 };

    sfx_open(&s);
    agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
    agx_flist_set_vertex_buffers(&s.l, 0, 2, v01);
    agx_flist_set_index_buffer(&s.l, 0x300000, 96, 42);
    agx_flist_draw_indexed(&s.l, 3, 1, 0, 0, 0);
    agx_flist_set_vertex_buffers(&s.l, 5, 1, &v5);
    agx_flist_set_index_buffer(&s.l, 0x310000, 12, 57);
    agx_flist_draw_indexed(&s.l, 3, 1, 1, 100, 0);
    CHECK_EQ(build(&s, 0), 0);
    CHECK_EQ(s.sc->ndraws, 2);
    CHECK_EQ(s.sc->draws[0].vb_mask, 3);
    CHECK_EQ(s.sc->draws[0].vb[0].gpu_va, 0x200000); CHECK_EQ(s.sc->draws[0].vb[0].stride_bytes, 48); CHECK_EQ(s.sc->draws[0].vb[0].size_bytes, 480);
    CHECK_EQ(s.sc->draws[0].vb[1].gpu_va, 0x210000); CHECK_EQ(s.sc->draws[0].vb[1].stride_bytes, 16); CHECK_EQ(s.sc->draws[0].vb[1].size_bytes, 64);
    CHECK_EQ(s.sc->draws[0].ib.format, AGX_INDEX_U32);
    CHECK_EQ(s.sc->draws[1].vb_mask, 0x23);                              /* slots 0, 1 and 5 */
    CHECK_EQ(s.sc->draws[1].vb[5].gpu_va, 0x220000); CHECK_EQ(s.sc->draws[1].vb[5].stride_bytes, 8);
    CHECK_EQ(s.sc->draws[1].ib.gpu_va, 0x310000); CHECK_EQ(s.sc->draws[1].ib.format, AGX_INDEX_U16);
    CHECK_EQ(s.sc->draws[1].base_vertex, 100);
    sfx_close(&s);
}

TEST(scene_pipeline_description_arrives_whole_and_two_pipelines_alternate)
{
    sfx s;
    agx_target rt = mk(1, 0x100000, AGX_DXGI_R8G8B8A8_UNORM);
    agx_front_elem el[3] = { { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 1, 16, AGX_DXGI_R32G32_FLOAT, 0, 1, 0 }, { 1, 24, AGX_DXGI_R32G32B32_FLOAT, 1, 2, 3 } };
    agx_front_pso_desc d;
    agx_pso_state st;
    const agx_scene_pipeline *p;
    uint32_t i;

    sfx_open(&s);
    memset(&st, 0, sizeof st);
    st.have_blend = st.have_depth = st.have_raster = 1;
    st.depth_enable = 1; st.depth_write = 0; st.depth_func = 4; st.stencil_enable = 1; st.stencil_read_mask = 0x0f; st.stencil_write_mask = 0xf0;
    st.alpha_to_coverage = 1; st.independent_blend = 1;
    for (i = 0; i < 8; i++) {
        st.blend[i].enable = i & 1; st.blend[i].src = 5 + i; st.blend[i].dst = 6; st.blend[i].op = 1 + (i % 5); st.blend[i].src_alpha = 2; st.blend[i].dst_alpha = 1;
        st.blend[i].op_alpha = 5; st.blend[i].write_mask = i + 1; st.blend[i].logic_enable = 0; st.blend[i].logic_op = 3;
    }
    st.fill_mode = 2; st.cull_mode = 2; st.front_ccw = 1; st.depth_bias = -7; st.depth_bias_clamp = 0.5f; st.slope_scaled_depth_bias = 1.25f; st.depth_clip_enable = 1;
    st.scissor_enable = 1; st.multisample_enable = 1;
    memset(&d, 0, sizeof d);
    d.id = 11; d.num_rt = 8; d.topology_is_triangle = 1; d.topology_type = 3; d.have_layout = 1; d.nelem = 3; d.elem = el;
    for (i = 0; i < 8; i++)
        d.rtv_formats[i] = (i % 2) ? AGX_DXGI_B8G8R8A8_UNORM : AGX_DXGI_R8G8B8A8_UNORM;
    d.dsv_format = AGX_DXGI_D32_FLOAT; d.sample_mask = 0xfffffffeu; d.sample_count = 4; d.state = &st;
    CHECK_EQ(agx_front_pso_create(s.front, &d, &s.vs, &s.ps), 0);
    memset(&d, 0, sizeof d);
    d.id = 12; d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 1;
    CHECK_EQ(agx_front_pso_create(s.front, &d, &s.vs, &s.ps), 0);        /* no layout, no state: the defaults */

    agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
    agx_flist_set_pipeline(&s.l, 11); agx_flist_draw(&s.l, 3, 1, 0, 0);
    agx_flist_set_pipeline(&s.l, 12); agx_flist_draw(&s.l, 3, 1, 0, 0);
    agx_flist_set_pipeline(&s.l, 11); agx_flist_draw(&s.l, 3, 1, 0, 0);
    CHECK_EQ(build(&s, 0), 0);
    CHECK_EQ(s.sc->npipes, 2);                                           /* the same pipeline twice is one entry */
    CHECK_EQ(s.sc->draws[0].pipeline, 0); CHECK_EQ(s.sc->draws[1].pipeline, 1); CHECK_EQ(s.sc->draws[2].pipeline, 0);
    p = &s.sc->pipes[0];
    CHECK_EQ(p->pso_id, 11); CHECK_EQ(p->vs_key, 0xaaaa0001ull); CHECK_EQ(p->ps_key, 0xbbbb0002ull);
    CHECK_EQ(p->num_rt, 8); CHECK_EQ(p->dsv_format, AGX_DXGI_D32_FLOAT); CHECK_EQ(p->sample_mask, 0xfffffffeu); CHECK_EQ(p->sample_count, 4); CHECK_EQ(p->topology_type, 3);
    for (i = 0; i < 8; i++)
        CHECK_EQ(p->rtv_format[i], (i % 2) ? AGX_DXGI_B8G8R8A8_UNORM : AGX_DXGI_R8G8B8A8_UNORM);
    CHECK_EQ(p->nelem, 3);
    CHECK_EQ(p->elem[1].slot, 1); CHECK_EQ(p->elem[1].offset, 16); CHECK_EQ(p->elem[1].dxgi_format, AGX_DXGI_R32G32_FLOAT); CHECK_EQ(p->elem[1].input_register, 1);
    CHECK_EQ(p->elem[2].per_instance, 1); CHECK_EQ(p->elem[2].step_rate, 3); CHECK_EQ(p->elem[2].dxgi_format, AGX_DXGI_R32G32B32_FLOAT); CHECK_EQ(p->elem[2].offset, 24);
    CHECK_MEM(&p->state, &st, sizeof st);                                /* depth-stencil, blend per target, rasterizer: byte for byte */
    /* the pipeline without objects: have_* clear, defaults written out */
    p = &s.sc->pipes[1];
    CHECK_EQ(p->num_rt, 1); CHECK_EQ(p->rtv_format[0], AGX_DXGI_R8G8B8A8_UNORM); CHECK_EQ(p->nelem, 0);
    CHECK_EQ(p->state.have_blend, 0); CHECK_EQ(p->state.have_depth, 0); CHECK_EQ(p->state.have_raster, 0);
    CHECK_EQ(p->state.cull_mode, 3); CHECK_EQ(p->state.fill_mode, 3); CHECK_EQ(p->state.blend[0].write_mask, 0xf);
    sfx_close(&s);
}

TEST(scene_viewport_scissor_topology_per_draw)
{
    sfx s;
    agx_target rt = mk(1, 0x100000, AGX_DXGI_R8G8B8A8_UNORM);
    agx_viewport v1 = { 1, 2, 30, 20, 0.25f, 0.75f }, v2 = { 0, 0, 64, 32, 0, 1 };
    agx_rect r1 = { 1, 2, 30, 20 };

    sfx_open(&s);
    agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
    agx_flist_draw(&s.l, 3, 1, 0, 0);                                    /* nothing set yet */
    agx_flist_set_viewports(&s.l, 1, &v1);
    agx_flist_set_scissors(&s.l, 1, &r1);
    agx_flist_draw(&s.l, 3, 1, 0, 0);
    agx_flist_set_viewports(&s.l, 1, &v2);
    agx_flist_draw(&s.l, 3, 1, 0, 0);
    CHECK_EQ(build(&s, 0), 0);
    CHECK_EQ(agx_cl_pass_count(&s.l.cl), 2);                             /* TDRDEV: the draw with another viewport opens a second pass (generator v1 has one viewport per pass) */
    CHECK_EQ(s.sc->ndraws, 2);
    CHECK_EQ(s.sc->draws[0].has_viewport, 0); CHECK_EQ(s.sc->draws[0].has_scissor, 0);
    CHECK_EQ(s.sc->draws[0].pipeline, 0xffffffffu);
    CHECK_EQ(s.sc->draws[1].has_viewport, 1); CHECK(s.sc->draws[1].viewport.w == 30.0f && s.sc->draws[1].viewport.zmin == 0.25f && s.sc->draws[1].viewport.zmax == 0.75f);
    CHECK_EQ(s.sc->draws[1].has_scissor, 1); CHECK_EQ(s.sc->draws[1].scissor.right, 30); CHECK_EQ(s.sc->draws[1].scissor.bottom, 20);
    CHECK_EQ(build(&s, 1), 0);
    CHECK_EQ(s.sc->ndraws, 1);
    CHECK(s.sc->draws[0].viewport.w == 64.0f && s.sc->draws[0].viewport.h == 32.0f);
    CHECK_EQ(s.sc->draws[0].scissor.right, 30);                          /* the scissor stayed */
    sfx_close(&s);
}

TEST(scene_eight_targets_and_depth_with_their_clears)
{
    sfx s;
    agx_target rt[8], ds = mk(20, 0x900000, AGX_DXGI_D32_FLOAT);
    float c[4] = { 0.1f, 0.2f, 0.3f, 0.4f }, c5[4] = { 1, 0.5f, 0.25f, 0 };
    uint32_t i;

    sfx_open(&s);
    for (i = 0; i < 8; i++)
        rt[i] = mk(i + 1, 0x100000 + 0x10000 * i, (i & 1) ? AGX_DXGI_B8G8R8A8_UNORM : AGX_DXGI_R8G8B8A8_UNORM);
    agx_flist_set_render_targets(&s.l, 8, rt, &ds);
    agx_flist_clear_rtv(&s.l, &rt[2], c, 0);
    agx_flist_clear_rtv(&s.l, &rt[5], c5, 0);
    agx_flist_clear_dsv(&s.l, &ds, AGX_CLEAR_DEPTH, 0.5f, 0, 0);
    agx_flist_draw(&s.l, 3, 1, 0, 0);
    CHECK_EQ(s.l.refused, 0);
    CHECK_EQ(build(&s, 0), 0);
    CHECK_EQ(agx_cl_pass_count(&s.l.cl), 1);                             /* every clear before the first draw belongs to one pass */
    CHECK_EQ(s.sc->num_rt, 8);
    for (i = 0; i < 8; i++) {
        CHECK_EQ(s.sc->rt[i].resource_id, i + 1);
        CHECK_EQ(s.sc->rt[i].gpu_va, 0x100000 + 0x10000 * i);
        CHECK_EQ(s.sc->rt[i].dxgi_format, (i & 1) ? AGX_DXGI_B8G8R8A8_UNORM : AGX_DXGI_R8G8B8A8_UNORM);
        CHECK_EQ(s.sc->rt[i].load_action, (i == 2 || i == 5) ? AGX_SCENE_CLEAR : AGX_SCENE_LOAD);
    }
    CHECK_MEM(s.sc->rt[2].clear_rgba, c, sizeof c);
    CHECK_MEM(s.sc->rt[5].clear_rgba, c5, sizeof c5);
    CHECK_EQ(s.sc->depth.present, 1); CHECK_EQ(s.sc->depth.resource_id, 20); CHECK_EQ(s.sc->depth.gpu_va, 0x900000); CHECK_EQ(s.sc->depth.dxgi_format, AGX_DXGI_D32_FLOAT);
    CHECK_EQ(s.sc->depth.depth_load, AGX_SCENE_CLEAR); CHECK_EQ(s.sc->depth.stencil_load, AGX_SCENE_LOAD); CHECK(s.sc->depth.clear_depth == 0.5f);
    sfx_close(&s);
}

TEST(scene_clear_after_a_draw_starts_a_second_pass_and_stencil_clear_value_arrives)
{
    sfx s;
    const uint64_t saved = agx_gg_bits();   /* DROPZ (unconditional since GGRETIRE2) splits the colour clear from the loaded depth: three passes, the last two are the draws */
    agx_target rt = mk(1, 0x100000, AGX_DXGI_R8G8B8A8_UNORM), ds = mk(20, 0x900000, AGX_DXGI_D24_UNORM_S8_UINT);
    float red[4] = { 1, 0, 0, 1 };

    agx_gg_set(AGX_GG_D202);
    sfx_open(&s);
    agx_flist_set_render_targets(&s.l, 1, &rt, &ds);
    agx_flist_clear_rtv(&s.l, &rt, red, 0);
    agx_flist_draw(&s.l, 3, 1, 0, 0);
    agx_flist_clear_dsv(&s.l, &ds, AGX_CLEAR_DEPTH | AGX_CLEAR_STENCIL, 1.0f, 0x7f, 0);
    agx_flist_draw(&s.l, 3, 1, 0, 0);
    CHECK_EQ(build(&s, 2), 0);
    CHECK_EQ(agx_cl_pass_count(&s.l.cl), 3);
    CHECK_EQ(s.sc->pass_index, 2);
    CHECK_EQ(s.sc->rt[0].load_action, AGX_SCENE_LOAD);                   /* the last pass keeps the colour */
    CHECK_EQ(s.sc->depth.depth_load, AGX_SCENE_CLEAR); CHECK_EQ(s.sc->depth.stencil_load, AGX_SCENE_CLEAR);
    CHECK_EQ(s.sc->depth.clear_stencil, 0x7f); CHECK(s.sc->depth.clear_depth == 1.0f);
    CHECK_EQ(s.sc->ndraws, 1);
    CHECK_EQ(agx_front_scene(s.front, &s.l, 3, s.sc, NULL, 0), -1);      /* no fourth pass */
    {
        agx_flist_free(&s.l);
        agx_flist_init(&s.l, s.front, on_err, NULL);
        /* an unbound target's clear is a pass of its own and leaves the binding alone */
        agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
        { agx_target other = mk(2, 0x500000, AGX_DXGI_R8G8B8A8_UNORM); agx_flist_clear_rtv(&s.l, &other, red, 0); }
        agx_flist_draw(&s.l, 3, 1, 0, 0);
        agx_flist_close(&s.l);
        CHECK_EQ(agx_cl_pass_count(&s.l.cl), 2);
        CHECK_EQ(agx_front_scene(s.front, &s.l, 0, s.sc, NULL, 0), 0);
        CHECK_EQ(s.sc->rt[0].resource_id, 2); CHECK_EQ(s.sc->rt[0].load_action, AGX_SCENE_CLEAR); CHECK_EQ(s.sc->ndraws, 0);
        CHECK_EQ(agx_front_scene(s.front, &s.l, 1, s.sc, NULL, 0), 0);
        CHECK_EQ(s.sc->rt[0].resource_id, 1); CHECK_EQ(s.sc->rt[0].load_action, AGX_SCENE_LOAD); CHECK_EQ(s.sc->ndraws, 1);
    }
    agx_gg_set(saved);
    sfx_close(&s);
}

TEST(scene_texture_sampler_and_the_upload_path)
{
    sfx s;
    agx_target rt = mk(1, 0x100000, AGX_DXGI_R8G8B8A8_UNORM);
    agx_srv srv;
    agx_sampler_desc smp;
    agx_copy_texture ct;
    agx_copy_buffer cb;

    sfx_open(&s);
    memset(&srv, 0, sizeof srv);
    srv.resource_id = 30; srv.gpu_va = 0x600000; srv.size_bytes = 0x4000; srv.width = 16; srv.height = 8; srv.pitch_bytes = 64;
    srv.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM; srv.view_format = 0; srv.layout = AGX_LAYOUT_LINEAR; srv.mip_levels = 1; srv.most_detailed_mip = 0; srv.swizzle = 0x1688;
    memset(&smp, 0, sizeof smp);
    smp.filter = 0x15; smp.addr_u = 1; smp.addr_v = 3; smp.addr_w = 4; smp.mip_lod_bias = -0.5f; smp.max_anisotropy = 16; smp.compare_func = 4;
    smp.border[0] = 1; smp.border[3] = 0.5f; smp.min_lod = 0; smp.max_lod = 12.5f;
    memset(&ct, 0, sizeof ct);
    ct.dst_resource_id = 30; ct.dst_subresource = 0; ct.dst_width = 16; ct.dst_height = 8; ct.dst_format = AGX_DXGI_R8G8B8A8_UNORM;
    ct.src_va = 0x700040; ct.src_resource_id = 31; ct.src_format = AGX_DXGI_R8G8B8A8_UNORM; ct.src_width = 16; ct.src_height = 8; ct.src_depth = 1; ct.src_row_pitch = 256;
    memset(&cb, 0, sizeof cb);
    cb.dst_resource_id = 40; cb.src_resource_id = 41; cb.dst_va = 0x800000; cb.src_va = 0x810000; cb.bytes = 192;

    agx_flist_copy_buffer(&s.l, &cb);                                    /* before any pass */
    agx_flist_copy_texture(&s.l, &ct);
    agx_flist_barrier(&s.l, 30, 0x400, 0x80);                            /* COPY_DEST -> PIXEL_SHADER_RESOURCE */
    agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
    agx_flist_set_srv(&s.l, 0, &srv);
    agx_flist_set_sampler(&s.l, 1, &smp);
    agx_flist_draw(&s.l, 3, 1, 0, 0);
    CHECK_EQ(build(&s, 0), 0);
    CHECK_EQ(s.sc->draws[0].has_texture, 1);
    CHECK_EQ(s.sc->draws[0].texture.resource_id, 30); CHECK_EQ(s.sc->draws[0].texture.gpu_va, 0x600000); CHECK_EQ(s.sc->draws[0].texture.width, 16);
    CHECK_EQ(s.sc->draws[0].texture.height, 8); CHECK_EQ(s.sc->draws[0].texture.pitch_bytes, 64); CHECK_EQ(s.sc->draws[0].texture.dxgi_format, AGX_DXGI_R8G8B8A8_UNORM);
    CHECK_EQ(s.sc->draws[0].texture.mip_levels, 1); CHECK_EQ(s.sc->draws[0].texture.swizzle, 0x1688);
    CHECK_EQ(s.sc->draws[0].texture.upload, 1); CHECK_EQ(s.sc->draws[0].texture.upload_va, 0x700040); CHECK_EQ(s.sc->draws[0].texture.upload_row_pitch, 256);
    CHECK_EQ(s.sc->draws[0].texture.upload_width, 16); CHECK_EQ(s.sc->draws[0].texture.upload_height, 8);
    CHECK_EQ(s.sc->draws[0].has_sampler, 1);
    CHECK_MEM(&s.sc->draws[0].sampler, &smp, sizeof smp);
    {
        uint32_t ncopy = 0;

        for (uint32_t i = 0; i < s.l.cl.count; i++)
            ncopy += s.l.cl.ops[i].kind == AGX_OP_COPY_TEXTURE || s.l.cl.ops[i].kind == AGX_OP_COPY_BUFFER;
        CHECK_EQ(ncopy, 2);
        CHECK_EQ(s.l.cl.ops[0].kind, AGX_OP_COPY_BUFFER);
        CHECK_EQ(s.l.cl.ops[0].u.copy_buf.bytes, 192); CHECK_EQ(s.l.cl.ops[0].u.copy_buf.src_va, 0x810000);
    }
    /* a texture without an upload in the list: upload = 0 */
    agx_flist_reset(&s.l);
    agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
    agx_flist_set_srv(&s.l, 0, &srv);
    agx_flist_draw(&s.l, 3, 1, 0, 0);
    CHECK_EQ(build(&s, 0), 0);
    CHECK_EQ(s.sc->draws[0].texture.upload, 0); CHECK_EQ(s.sc->draws[0].has_sampler, 0);
    sfx_close(&s);
}

TEST(scene_limits_and_unknown_pipelines_are_errors_with_a_reason)
{
    sfx s;
    agx_target rt = mk(1, 0x100000, AGX_DXGI_R8G8B8A8_UNORM);
    char why[200];
    agx_front_pso_desc d;
    uint32_t i;

    sfx_open(&s);
    agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
    agx_flist_set_pipeline(&s.l, 99);                                    /* never created */
    agx_flist_draw(&s.l, 3, 1, 0, 0);
    agx_flist_close(&s.l);
    CHECK_EQ(agx_front_scene(s.front, &s.l, 0, s.sc, why, sizeof why), -1);
    CHECK(strstr(why, "pipeline 99") != NULL);
    agx_flist_reset(&s.l);
    agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
    for (i = 0; i < AGX_SCENE_MAX_DRAWS + 1; i++)
        agx_flist_draw(&s.l, 3, 1, 0, 0);
    agx_flist_close(&s.l);
    CHECK_EQ(agx_front_scene(s.front, &s.l, 0, s.sc, why, sizeof why), -1);
    CHECK(strstr(why, "more than 10240 draws") != NULL);
    agx_flist_reset(&s.l);
    agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
    memset(&d, 0, sizeof d);
    d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 1;
    for (i = 0; i < AGX_SCENE_MAX_PIPES + 1; i++) {
        d.id = 100 + i;
        CHECK_EQ(agx_front_pso_create(s.front, &d, &s.vs, &s.ps), 0);
        agx_flist_set_pipeline(&s.l, 100 + i);
        agx_flist_draw(&s.l, 3, 1, 0, 0);
    }
    agx_flist_close(&s.l);
    CHECK_EQ(agx_front_scene(s.front, &s.l, 0, s.sc, why, sizeof why), -1);
    CHECK(strstr(why, "distinct pipelines") != NULL);
    d.id = 0;
    CHECK_EQ(agx_front_pso_create(s.front, &d, &s.vs, &s.ps), AGX_FRONT_E_ARG);
    d.id = 5; d.num_rt = 9;
    CHECK_EQ(agx_front_pso_create(s.front, &d, &s.vs, &s.ps), AGX_FRONT_E_ARG);
    sfx_close(&s);
}

TEST(cmd_ir_pass_keeps_the_legacy_fields_for_the_generator)
{
    sfx s;
    agx_target rt = mk(1, 0x100000, AGX_DXGI_R8G8B8A8_UNORM);
    agx_vertex_buffer v[2] = { { 0, 0x200000, 480, 48 }, { 0, 0x210000, 64, 16 } };
    agx_ir_pass p;
    float red[4] = { 1, 0, 0, 1 };

    sfx_open(&s);
    agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
    agx_flist_clear_rtv(&s.l, &rt, red, 0);
    agx_flist_set_vertex_buffers(&s.l, 0, 2, v);
    agx_flist_draw(&s.l, 3, 1, 0, 0);
    agx_flist_draw_indexed(&s.l, 9, 2, 1, 5, 0);
    agx_flist_close(&s.l);
    CHECK_EQ(agx_cl_get_pass(&s.l.cl, 0, &p), 0);
    CHECK_EQ(p.draw_count, 2);
    CHECK_EQ(p.last_draw_indexed, 1);
    CHECK_EQ(p.draw.vertex_count, 9); CHECK_EQ(p.draw.first_vertex, 1);
    CHECK(p.has_vb && p.vb.slot == 0 && p.vb.stride_bytes == 48);        /* slot 0 only, as the generator reads it */
    CHECK_EQ(p.load_action, AGX_LOAD_CLEAR);
    CHECK(p.clear_rgba[0] == 1.0f);
    CHECK_EQ(p.ex.num_rt, 1);
    sfx_close(&s);
}

TEST(scene_blend_factor_is_recorded_per_draw_and_the_default_is_flagged_absent)
{
    sfx s;
    agx_target rt = mk(1, 0x100000, AGX_DXGI_R8G8B8A8_UNORM);
    agx_front_elem el[1] = { { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 } };
    agx_front_pso_desc d;
    agx_vertex_buffer vb = { 0, 0x200000, 480, 48 };
    const float bf[4] = { 0.75f, 0.5f, 0.25f, 1.0f }, bf2[4] = { 0.0f, 1.0f, 0.0f, 0.5f };

    sfx_open(&s);
    memset(&d, 0, sizeof d);
    d.id = 7; d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 1; d.have_layout = 1; d.nelem = 1; d.elem = el;
    CHECK_EQ(agx_front_pso_create(s.front, &d, &s.vs, &s.ps), 0);
    agx_flist_set_pipeline(&s.l, 7);
    agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
    agx_flist_set_topology(&s.l, AGX_TOPO_TRIANGLELIST);
    agx_flist_set_vertex_buffers(&s.l, 0, 1, &vb);
    agx_flist_draw(&s.l, 3, 1, 0, 0);                         /* no OMSetBlendFactor yet */
    agx_flist_set_blend_factor(&s.l, bf);
    agx_flist_set_blend_factor(&s.l, bf);                     /* the same value again records nothing */
    agx_flist_draw(&s.l, 3, 1, 3, 0);
    agx_flist_set_blend_factor(&s.l, bf2);
    agx_flist_draw(&s.l, 3, 1, 6, 0);
    CHECK_EQ(build(&s, 0), 0);
    CHECK_EQ(s.sc->ndraws, 3);
    CHECK_EQ(s.sc->draws[0].has_blend_factor, 0);
    CHECK_EQ(s.sc->draws[1].has_blend_factor, 1);
    CHECK(!memcmp(s.sc->draws[1].blend_factor, bf, sizeof bf));
    CHECK(!memcmp(s.sc->draws[2].blend_factor, bf2, sizeof bf2));
    sfx_close(&s);
}

/* run 153b: D3D11 keeps every binding until it is replaced.  A vertex buffer left in slot 1 (or a NULL one) by an earlier pipeline is not a vertex buffer of a pipeline whose layout reads slot 0
 * only: the draw's slot mask is the pipeline's, so the generator does not refuse "vertex buffers in slot mask 0x3" */
TEST(scene_vertex_buffer_mask_is_the_slots_the_pipelines_layout_reads)
{
    sfx s;
    agx_target rt = mk(1, 0x100000, AGX_DXGI_R8G8B8A8_UNORM);
    agx_front_elem el[1] = { { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 } };
    agx_front_pso_desc d;
    agx_vertex_buffer vb[2] = { { 0, 0x200000, 480, 48 }, { 1, 0x210000, 64, 16 } };

    sfx_open(&s);
    memset(&d, 0, sizeof d);
    d.id = 7; d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 1; d.have_layout = 1; d.nelem = 1; d.elem = el;
    CHECK_EQ(agx_front_pso_create(s.front, &d, &s.vs, &s.ps), 0);
    agx_flist_set_pipeline(&s.l, 7);
    agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
    agx_flist_set_topology(&s.l, AGX_TOPO_TRIANGLELIST);
    agx_flist_set_vertex_buffers(&s.l, 0, 2, vb);
    memset(&vb[1], 0, sizeof vb[1]); vb[1].slot = 2;            /* a NULL buffer at slot 2 */
    agx_flist_set_vertex_buffers(&s.l, 2, 1, &vb[1]);
    agx_flist_draw(&s.l, 3, 1, 0, 0);
    CHECK_EQ(build(&s, 0), 0);
    CHECK_EQ(s.sc->ndraws, 1);
    CHECK_EQ(s.sc->draws[0].vb_mask, 1u);
    CHECK_EQ(s.sc->draws[0].vb[0].stride_bytes, 48);
    sfx_close(&s);
}

/* the general pixel texture path: t / s registers 0..15 arrive as the pass's register arrays (register 0 also as the draw's texture / sampler); another set at a later draw is flagged */
TEST(scene_texture_and_sampler_registers_arrive_as_arrays)
{
    sfx s;
    agx_target rt = mk(1, 0x100000, AGX_DXGI_R8G8B8A8_UNORM);
    agx_front_elem el[1] = { { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 } };
    agx_front_pso_desc d;
    agx_vertex_buffer vb = { 0, 0x200000, 480, 48 };
    agx_srv t0, t3;
    agx_sampler_desc s0, s1;

    sfx_open(&s);
    memset(&d, 0, sizeof d);
    d.id = 7; d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 1; d.have_layout = 1; d.nelem = 1; d.elem = el;
    CHECK_EQ(agx_front_pso_create(s.front, &d, &s.vs, &s.ps), 0);
    memset(&t0, 0, sizeof t0); memset(&t3, 0, sizeof t3); memset(&s0, 0, sizeof s0); memset(&s1, 0, sizeof s1);
    t0.resource_id = 11; t0.gpu_va = 0x300000; t0.width = t0.height = 4; t0.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM; t0.mip_levels = 1;
    t3 = t0; t3.resource_id = 12; t3.gpu_va = 0x310000; t3.width = 8;
    s1.filter = 0x15;
    agx_flist_set_pipeline(&s.l, 7);
    agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
    agx_flist_set_topology(&s.l, AGX_TOPO_TRIANGLELIST);
    agx_flist_set_vertex_buffers(&s.l, 0, 1, &vb);
    agx_flist_set_srv_reg(&s.l, 0, 0, &t0);
    agx_flist_set_srv_reg(&s.l, 0, 3, &t3);
    agx_flist_set_sampler_reg(&s.l, 1, 0, &s0);
    agx_flist_set_sampler_reg(&s.l, 1, 1, &s1);
    agx_flist_draw(&s.l, 3, 1, 0, 0);
    agx_flist_draw(&s.l, 3, 1, 3, 0);
    t3.width = 16;
    agx_flist_set_srv_reg(&s.l, 0, 3, &t3);
    agx_flist_draw(&s.l, 3, 1, 6, 0);
    t3.width = 8;                                          /* D.25: back to the first set */
    agx_flist_set_srv_reg(&s.l, 0, 3, &t3);
    agx_flist_draw(&s.l, 3, 1, 9, 0);
    agx_flist_set_sampler_reg(&s.l, 1, 1, &s0);            /* a sampler change alone: a third set */
    agx_flist_draw(&s.l, 3, 1, 12, 0);
    CHECK_EQ(build(&s, 0), 0);
    CHECK_EQ(s.sc->ndraws, 5u);
    CHECK_EQ(s.sc->ps_nsets, 3u);
    CHECK_EQ(s.sc->draws[0].ps_set, 0u); CHECK_EQ(s.sc->draws[1].ps_set, 0u); CHECK_EQ(s.sc->draws[2].ps_set, 1u);
    CHECK_EQ(s.sc->draws[3].ps_set, 0u); CHECK_EQ(s.sc->draws[4].ps_set, 2u);
    CHECK_EQ(s.sc->ps_xsets[0].tex_mask, 9u); CHECK_EQ(s.sc->ps_xsets[0].tex[3].width, 16u);
    CHECK_EQ(s.sc->ps_xsets[1].smp[1].filter, 0u); CHECK_EQ(s.sc->ps_xsets[1].tex[3].width, 8u);
    CHECK_EQ(s.sc->ps_sets_over, 0u);
    CHECK_EQ(s.sc->ps_tex_mask, 9u);
    CHECK_EQ(s.sc->ps_smp_mask, 3u);
    CHECK_EQ(s.sc->ps_tex[3].resource_id, 12u); CHECK_EQ(s.sc->ps_tex[3].width, 8u);
    CHECK_EQ(s.sc->ps_smp[1].filter, 0x15u);
    CHECK_EQ(s.sc->draws[0].has_texture, 1); CHECK_EQ(s.sc->draws[0].texture.resource_id, 11u);
    CHECK_EQ(s.sc->ps_varies, 1);
    CHECK_EQ(s.sc->ps_tex[3].width, 8u);                  /* the arrays are draw 0's */
    sfx_close(&s);
}

static const agx_scene_pipeline *pull_lookup(void *user, uint32_t id)
{
    static agx_scene_pipeline p[2];
    (void)user;
    memset(p, 0, sizeof p);
    p[0].pso_id = 1; p[0].vs_srv = 1 + 4; p[0].num_rt = 1;      /* a vertex shader that pulls from t4 */
    p[1].pso_id = 2; p[1].num_rt = 1;                           /* an ordinary pipeline */
    return id == 1 ? &p[0] : id == 2 ? &p[1] : NULL;
}

TEST(scene_root_srv_buffer_is_the_vertex_buffer_cell_of_a_pulling_pipeline_only)
{
    agx_cl cl;
    agx_target rt = mk(1, 0x100000, AGX_DXGI_R8G8B8A8_UNORM);
    agx_pipeline_ref p1 = { 1, 0, 0 }, p2 = { 2, 0, 0 };
    agx_vertex_buffer vb = { 0, 0x200000, 480, 48 };
    agx_scene *sc = (agx_scene *)malloc(sizeof *sc);
    char why[200] = "";

    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_set_srv_buf(&cl, 4, 0x700000, 0x4000);
    agx_cl_set_pipeline(&cl, &p1);
    agx_cl_draw(&cl, 3, 1, 5, 0);
    agx_cl_set_pipeline(&cl, &p2);
    agx_cl_set_vertex_buffer(&cl, &vb);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(agx_scene_build(&cl, 0, pull_lookup, NULL, sc, why, sizeof why), 0);
    CHECK_EQ(sc->ndraws, 2u);
    CHECK_EQ(sc->draws[0].vb_mask, 1u);
    CHECK_EQ(sc->draws[0].vb[0].gpu_va, 0x700000u); CHECK_EQ(sc->draws[0].vb[0].size_bytes, 0x4000u); CHECK_EQ(sc->draws[0].vb[0].stride_bytes, 0u);
    CHECK_EQ(sc->draws[0].vs_uni[0], 0x700000u); CHECK_EQ(sc->draws[0].vs_uni[1], 0u);              /* U0/8 = the pulled buffer */
    CHECK_EQ(sc->draws[0].vs_uni[AGX_BIND_UNI_FIRST_VERTEX], 5u);
    CHECK_EQ(sc->draws[1].vb[0].gpu_va, 0x200000u); CHECK_EQ(sc->draws[1].vb[0].stride_bytes, 48u);   /* the ordinary pipeline keeps its vertex buffer */
    agx_cl_free(&cl);

    agx_cl_init(&cl);                                 /* the pulling pipeline without the root SRV set: the pass is refused with the register */
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_set_pipeline(&cl, &p1);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK(agx_scene_build(&cl, 0, pull_lookup, NULL, sc, why, sizeof why) != 0);
    CHECK(strstr(why, "t4") != NULL);
    agx_cl_free(&cl);
    free(sc);
}

/* INTEGRATION.md 100: a view of a later level / slice is the texture that starts there (agxumd_scene.c view_rebase); a NULL view reaches the scene as one */
TEST(scene_srv_views_of_a_level_or_slice_range_are_rebased_and_null_views_stay_null)
{
    agx_cl cl;
    agx_target rt = mk(1, 0x100000, AGX_DXGI_R8G8B8A8_UNORM);
    agx_pipeline_ref p2 = { 2, 0, 0 };
    agx_vertex_buffer vb = { 0, 0x200000, 480, 48 };
    agx_srv mip = { 0 }, sl = { 0 }, nul = { 0 };
    agx_scene *sc = (agx_scene *)malloc(sizeof *sc);
    const agx_gen1_texfmt *f = agx_gen1_tex_format(AGX_DXGI_R8G8B8A8_UNORM);
    char why[200] = "";

    CHECK(f != NULL);
    mip.resource_id = 7; mip.gpu_va = 0x800000; mip.size_bytes = agx_gen1_mip_chain_bytes(f, 16, 16, 5); mip.width = 16; mip.height = 16; mip.pitch_bytes = 64;
    mip.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM; mip.layout = AGX_LAYOUT_LINEAR; mip.mip_levels = 2; mip.most_detailed_mip = 2; mip.res_mips = 5;
    sl.resource_id = 8; sl.gpu_va = 0x900000; sl.size_bytes = 4 * 8 * 256; sl.width = 8; sl.height = 8; sl.pitch_bytes = 256;
    sl.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM; sl.layout = AGX_LAYOUT_LINEAR; sl.mip_levels = 1; sl.layers = 2; sl.first_slice = 2; sl.is_array = 1; sl.res_mips = 1;
    nul.null_view = 1; nul.is_array = 1; nul.layers = 3; nul.mip_levels = 1;
    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_set_srv_reg(&cl, 0, 0, &mip);
    agx_cl_set_srv_reg(&cl, 0, 1, &sl);
    agx_cl_set_srv_reg(&cl, 0, 2, &nul);
    agx_cl_set_pipeline(&cl, &p2);
    agx_cl_set_vertex_buffer(&cl, &vb);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(agx_scene_build(&cl, 0, pull_lookup, NULL, sc, why, sizeof why), 0);
    CHECK_EQ(sc->ps_tex_mask, 7u);
    CHECK_EQ(sc->ps_tex[0].gpu_va, 0x800000u + agx_gen1_mip_offset(f, 16, 16, 2));
    CHECK_EQ(sc->ps_tex[0].width, 4u); CHECK_EQ(sc->ps_tex[0].height, 4u);
    CHECK_EQ(sc->ps_tex[0].pitch_bytes, agx_gen1_mip_pitch(f, 16, 2));
    CHECK_EQ(sc->ps_tex[0].res_mips, 3u); CHECK_EQ(sc->ps_tex[0].mip_levels, 2u); CHECK_EQ(sc->ps_tex[0].most_detailed_mip, 0u); CHECK_EQ(sc->ps_tex[0].view_shift, 1u);
    CHECK_EQ(agx_gen1_mip_offset(f, 4, 4, 1), agx_gen1_mip_offset(f, 16, 16, 3) - agx_gen1_mip_offset(f, 16, 16, 2));   /* the chain from level 2 is a 4x4 chain */
    CHECK_EQ(sc->ps_tex[1].gpu_va, 0x900000u + 2u * 8u * 256u); CHECK_EQ(sc->ps_tex[1].layers, 2u); CHECK_EQ(sc->ps_tex[1].view_shift, 1u);
    CHECK_EQ(sc->ps_tex[2].null_view, 1u); CHECK_EQ(sc->ps_tex[2].is_array, 1u); CHECK_EQ(sc->ps_tex[2].gpu_va, 0u);
    agx_cl_free(&cl);
    free(sc);
}

/* The root signature D3D11On12 / D3D12TranslationLayer (MIT, RootSignature.cpp GetAsD3D12Desc) hands the driver for every graphics draw: per stage (VS, PS, GS, HS, DS) a CBV table (b0..b13 in space 0, plus the
 * shader-interface range in space 1), an SRV table (t0..t127, plus further spaces) and a sampler table (s0..s15, interface ranges in spaces 1 and 2), each with that stage's shader visibility; one UAV table
 * of visibility ALL last: 16 parameters. */
static uint32_t d11_root(agx_bind_param p[16], agx_bind_range rg[24], uint32_t ncb, uint32_t nsrv, uint32_t nsmp)
{
    static const uint32_t vis[5] = { AGX_BIND_VIS_VERTEX, AGX_BIND_VIS_PIXEL, AGX_BIND_VIS_GEOMETRY, AGX_BIND_VIS_HULL, AGX_BIND_VIS_DOMAIN };
    uint32_t i, r = 0, k = 0;

    memset(p, 0, 16 * sizeof p[0]);
    memset(rg, 0, 24 * sizeof rg[0]);
    for (i = 0; i < 5; i++) {
        rg[r].type = AGX_BIND_RANGE_CBV; rg[r].num = ncb; rg[r].base_register = 0; rg[r].space = 0;
        p[k].kind = AGX_BIND_PARAM_TABLE; p[k].vis = vis[i]; p[k].ranges = rg + r; p[k].nranges = 1; r++; k++;
        rg[r].type = AGX_BIND_RANGE_SRV; rg[r].num = nsrv; rg[r].base_register = 0; rg[r].space = 0;
        p[k].kind = AGX_BIND_PARAM_TABLE; p[k].vis = vis[i]; p[k].ranges = rg + r; p[k].nranges = 1; r++; k++;
        rg[r].type = AGX_BIND_RANGE_SAMPLER; rg[r].num = nsmp; rg[r].base_register = 0; rg[r].space = 0;
        p[k].kind = AGX_BIND_PARAM_TABLE; p[k].vis = vis[i]; p[k].ranges = rg + r; p[k].nranges = 1; r++; k++;
    }
    rg[r].type = AGX_BIND_RANGE_UAV; rg[r].num = 64; rg[r].base_register = 0; rg[r].space = 0;
    p[k].kind = AGX_BIND_PARAM_TABLE; p[k].vis = AGX_BIND_VIS_ALL; p[k].ranges = rg + r; p[k].nranges = 1;
    return k + 1;
}

TEST(d3d11on12_root_signature_each_stage_has_its_own_cbv_srv_sampler_tables)
{
    agx_bind_param p[16];
    agx_bind_range rg[24];
    agx_bind_layout lay;
    agx_bind_cbv_use use[5];
    uint32_t n = d11_root(p, rg, 14, 128, 16), i;

    CHECK_EQ(n, 16u);
    agx_bind_analyze(p, n, &lay, NULL, NULL);
    /* vertex stage: CBV table param 0 serves b0..b2; pixel stage: CBV table param 3 serves b0..b1; the pixel SRV / sampler tables (4 / 5) serve t0..t15 / s0..s15 */
    for (i = 0; i < 3; i++) { CHECK_EQ(lay.cbv_param[i], 0u); CHECK_EQ(lay.cbv_in_table[i], 1u); CHECK_EQ(lay.cbv_offset[i], i); }
    for (i = 0; i < 2; i++) { CHECK_EQ(lay.pcbv_param[i], 3u); CHECK_EQ(lay.pcbv_offset[i], i); }
    for (i = 0; i < 16; i++) { CHECK_EQ(lay.srv_param[i], 4u); CHECK_EQ(lay.srv_offset[i], i); CHECK_EQ(lay.smp_param[i], 5u); CHECK_EQ(lay.smp_offset[i], i); }
    CHECK_EQ(lay.srv0_param, 4u); CHECK_EQ(lay.smp0_param, 5u);
    /* the vertex SRV / sampler tables, the GS / HS / DS tables and the UAV table are accepted and record nothing */
    CHECK(lay.ignored_param[1] && lay.ignored_param[2] && lay.ignored_param[15]);
    for (i = 6; i < 15; i++) CHECK(lay.ignored_param[i]);
    CHECK(!lay.ignored_param[0] && !lay.ignored_param[3] && !lay.ignored_param[4] && !lay.ignored_param[5]);
    CHECK_EQ(agx_bind_table_cbvs(&lay, 0, use), 3u);
    CHECK_EQ(use[0].reg, 0u); CHECK_EQ(use[0].stages, 1u); CHECK_EQ(use[0].offset, 0u);
    CHECK_EQ(agx_bind_table_cbvs(&lay, 3, use), 2u);
    CHECK_EQ(use[1].reg, 1u); CHECK_EQ(use[1].stages, 2u); CHECK_EQ(use[1].offset, 1u);
    CHECK_EQ(agx_bind_table_cbvs(&lay, 4, use), 0u);
    /* the sizes the log of the first hardware run showed (b0..b3 tables, 4 SRVs, 4 samplers) */
    n = d11_root(p, rg, 4, 4, 4);
    agx_bind_analyze(p, n, &lay, NULL, NULL);
    CHECK_EQ(lay.pcbv_param[0], 3u); CHECK_EQ(lay.srv_param[3], 4u); CHECK_EQ(lay.smp_param[3], 5u); CHECK_EQ(lay.srv_param[4], AGX_BIND_NONE);
}

/* INTEGRATION.md 101 (null_descriptor FAILED on the M5 in 100: hard 1024 + edge 1280 = the whole 48x48 quad): a range with an explicit OffsetInDescriptorsFromTableStart starts at that
 * descriptor, an APPEND range follows the end of the previous one.  The DDI used to drop the offset, so the SRV range at offset 1 was read at descriptor 0 (unwritten): t0 sampled zeros */
TEST(explicit_range_offsets_place_the_registers_at_their_descriptor)
{
    agx_bind_range rg[3];
    agx_bind_param p[1];
    agx_bind_layout lay;

    memset(p, 0, sizeof p);
    memset(rg, 0, sizeof rg);
    rg[0].type = AGX_BIND_RANGE_SRV; rg[0].num = 1; rg[0].base_register = 0; rg[0].has_offset = 1; rg[0].offset = 1;     /* null_descriptor: t0 at descriptor 1 */
    p[0].kind = AGX_BIND_PARAM_TABLE; p[0].vis = AGX_BIND_VIS_PIXEL; p[0].ranges = rg; p[0].nranges = 1;
    CHECK_EQ(agx_bind_analyze(p, 1, &lay, NULL, NULL), 0u);
    CHECK_EQ(lay.srv_param[0], 0u); CHECK_EQ(lay.srv_offset[0], 1u);
    rg[0].offset = 4; rg[0].num = 2;                                                       /* t0 t1 at 4, 5; s0 appended at 6; t2 explicitly at 0 */
    rg[1].type = AGX_BIND_RANGE_SAMPLER; rg[1].num = 1; rg[1].base_register = 0;
    rg[2].type = AGX_BIND_RANGE_SRV; rg[2].num = 1; rg[2].base_register = 2; rg[2].has_offset = 1; rg[2].offset = 0;
    p[0].nranges = 3;
    CHECK_EQ(agx_bind_analyze(p, 1, &lay, NULL, NULL), 0u);
    CHECK_EQ(lay.srv_offset[0], 4u); CHECK_EQ(lay.srv_offset[1], 5u); CHECK_EQ(lay.smp_offset[0], 6u); CHECK_EQ(lay.srv_offset[2], 0u);
}

TEST(a_table_of_mixed_ranges_in_any_order_with_offsets_is_laid_out_per_register)
{
    agx_bind_range rg[6];
    agx_bind_param p[2];
    agx_bind_layout lay;
    agx_bind_cbv_use use[5];

    memset(p, 0, sizeof p);
    memset(rg, 0, sizeof rg);
    rg[0].type = AGX_BIND_RANGE_SAMPLER; rg[0].num = 2; rg[0].base_register = 1;
    rg[1].type = AGX_BIND_RANGE_CBV; rg[1].num = 2; rg[1].base_register = 0;
    rg[2].type = AGX_BIND_RANGE_SRV; rg[2].num = 3; rg[2].base_register = 2;
    p[0].kind = AGX_BIND_PARAM_TABLE; p[0].ranges = rg; p[0].nranges = 3;            /* ALL: s1 s2 | b0 b1 | t2 t3 t4 */
    CHECK_EQ(agx_bind_analyze(p, 1, &lay, NULL, NULL), 0u);
    CHECK_EQ(lay.smp_param[1], 0u); CHECK_EQ(lay.smp_offset[1], 0u); CHECK_EQ(lay.smp_offset[2], 1u);
    CHECK_EQ(agx_bind_table_cbvs(&lay, 0, use), 2u);                                  /* one descriptor feeds both stages */
    CHECK_EQ(use[0].stages, 3u); CHECK_EQ(use[0].offset, 2u); CHECK_EQ(use[1].offset, 3u);
    CHECK_EQ(lay.srv_param[2], 0u); CHECK_EQ(lay.srv_offset[2], 4u); CHECK_EQ(lay.srv_offset[4], 6u);
    CHECK_EQ(lay.srv_param[0], AGX_BIND_NONE);
}

/* G7IMPLB3 (HIRES, unconditional since GGRETIRE6): t / s registers up to 63 arrive in the scene's arrays and 64-bit masks */
TEST(hires_registers_up_to_63_arrive_in_the_scene_arrays)
{
    sfx s;
    agx_target rt = mk(1, 0x100000, AGX_DXGI_R8G8B8A8_UNORM);
    agx_front_elem el[1] = { { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 } };
    agx_front_pso_desc d;
    agx_vertex_buffer vb = { 0, 0x200000, 480, 48 };
    agx_srv t;
    agx_sampler_desc sm;
    static const uint32_t regs[] = { 0, 15, 16, 31, 32, 49, 63, 64, 99, 127 };   /* S5B-W2: t64..t127 (high_resource_count names t0..t99); s0..s63 only */
    uint32_t k;
    {
        sfx_open(&s);
        memset(&d, 0, sizeof d);
        d.id = 7; d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 1; d.have_layout = 1; d.nelem = 1; d.elem = el;
        CHECK_EQ(agx_front_pso_create(s.front, &d, &s.vs, &s.ps), 0);
        memset(&t, 0, sizeof t); memset(&sm, 0, sizeof sm);
        t.gpu_va = 0x300000; t.width = t.height = 4; t.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM; t.mip_levels = 1;
        agx_flist_set_pipeline(&s.l, 7);
        agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
        agx_flist_set_topology(&s.l, AGX_TOPO_TRIANGLELIST);
        agx_flist_set_vertex_buffers(&s.l, 0, 1, &vb);
        for (k = 0; k < sizeof regs / sizeof regs[0]; k++) {
            t.resource_id = 100u + regs[k];
            agx_flist_set_srv_reg(&s.l, 0, regs[k], &t);
            sm.filter = regs[k];
            if (regs[k] < 64u)
                agx_flist_set_sampler_reg(&s.l, 1, regs[k], &sm);
        }
        agx_flist_draw(&s.l, 3, 1, 0, 0);
        CHECK_EQ(s.l.cl.error, 0);
        CHECK_EQ(build(&s, 0), 0);
        CHECK_EQ(s.sc->ps_tex_mask, (1ull << 0) | (1ull << 15) | (1ull << 16) | (1ull << 31) | (1ull << 32) | (1ull << 49) | (1ull << 63));
        CHECK_EQ(s.sc->ps_smp_mask, s.sc->ps_tex_mask);
        CHECK_EQ(s.sc->ps_tex_mask_hi, (1ull << 0) | (1ull << 35) | (1ull << 63));      /* t64, t99, t127 */
        for (k = 0; k < sizeof regs / sizeof regs[0]; k++) {
            CHECK_EQ(s.sc->ps_tex[regs[k]].resource_id, 100u + regs[k]);
            if (regs[k] < 64u)
                CHECK_EQ(s.sc->ps_smp[regs[k]].filter, regs[k]);
        }
        sfx_close(&s);
    }
    {   /* the root-signature layer: t16.. of a table range are served */
        agx_bind_param p;
        agx_bind_range g;
        agx_bind_layout o;

        memset(&p, 0, sizeof p); memset(&g, 0, sizeof g);
        g.type = AGX_BIND_RANGE_SRV; g.num = 50; g.base_register = 0;
        p.kind = AGX_BIND_PARAM_TABLE; p.nranges = 1; p.ranges = &g; p.vis = AGX_BIND_VIS_ALL;
        agx_bind_analyze(&p, 1, &o, NULL, NULL);
        CHECK_EQ(o.unsupported, 0u);
        CHECK_EQ(o.srv_param[49], 0u);
        CHECK_EQ(o.srv_offset[49], 49u);
    }
}

TEST(registers_past_what_the_back_end_has_are_counted_with_a_reason_and_never_served)
{
    agx_bind_range rg[1];
    agx_bind_param p[1];
    agx_bind_layout lay;
    char line[300] = "";

    memset(p, 0, sizeof p);
    memset(rg, 0, sizeof rg);
    rg[0].type = AGX_BIND_RANGE_CBV; rg[0].num = 14; rg[0].base_register = 0;
    p[0].kind = AGX_BIND_PARAM_TABLE; p[0].vis = AGX_BIND_VIS_PIXEL; p[0].ranges = rg; p[0].nranges = 1;
    CHECK_EQ(agx_bind_analyze(p, 1, &lay, NULL, NULL), 12u);                         /* pixel: b0..b1 served, b2..b13 not */
    CHECK_EQ(lay.pcbv_param[1], 0u); CHECK_EQ(lay.cbv_param[0], AGX_BIND_NONE);
    p[0].vis = AGX_BIND_VIS_VERTEX;
    CHECK_EQ(agx_bind_analyze(p, 1, &lay, NULL, NULL), 11u);                         /* vertex: b0..b2 served */
    CHECK_EQ(lay.cbv_param[2], 0u); CHECK_EQ(lay.pcbv_param[0], AGX_BIND_NONE);
    (void)line;
}

TEST(scene_vertex_and_pixel_constant_buffers_of_one_register_are_separate_and_a_legacy_slot_sets_both)
{
    agx_cl cl;
    agx_target rt = mk(1, 0x100000, AGX_DXGI_R8G8B8A8_UNORM);
    agx_pipeline_ref p2 = { 2, 0, 0 };
    agx_vertex_buffer vb = { 0, 0x200000, 480, 48 };
    agx_scene *sc = (agx_scene *)malloc(sizeof *sc);
    char why[200] = "";

    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_set_pipeline(&cl, &p2);
    agx_cl_set_vertex_buffer(&cl, &vb);
    agx_cl_set_cbv(&cl, AGX_CBV_VS(0), 0x1000, 256);
    agx_cl_set_cbv(&cl, AGX_CBV_PS(0), 0x2000, 256);
    agx_cl_set_cbv(&cl, AGX_CBV_VS(2), 0x3000, 256);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_set_cbv(&cl, 0, 0x4000, 256);                    /* a root CBV b0: both stages, later than the stage entries */
    agx_cl_set_cbv(&cl, AGX_CBV_PS(1), 0x5000, 256);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_set_cbv(&cl, AGX_CBV_VS(0), 0x6000, 256);        /* vertex only: the pixel b0 keeps 0x4000 */
    agx_cl_draw(&cl, 3, 1, 0, 0);
    CHECK_EQ(cl.error, 0);
    agx_cl_set_cbv(&cl, 7, 1, 1);                           /* not a slot */
    CHECK_EQ(cl.error, 1);
    cl.error = 0;
    agx_cl_close(&cl);
    CHECK_EQ(agx_scene_build(&cl, 0, pull_lookup, NULL, sc, why, sizeof why), 0);
    CHECK_EQ(sc->ndraws, 3u);
    CHECK_EQ(sc->draws[0].vs_uni[AGX_BIND_UNI_CBV(0)], 0x1000u); CHECK_EQ(sc->draws[0].vs_uni[AGX_BIND_UNI_CBV(2)], 0x3000u);
    CHECK_EQ(sc->draws[0].fs_uni[AGX_BIND_PS_UNI_CBV(0)], 0x2000u); CHECK_EQ(sc->draws[0].fs_uni[AGX_BIND_PS_UNI_CBV(1)], 0u);
    CHECK_EQ(sc->draws[1].vs_uni[AGX_BIND_UNI_CBV(0)], 0x4000u); CHECK_EQ(sc->draws[1].fs_uni[AGX_BIND_PS_UNI_CBV(0)], 0x4000u);
    CHECK_EQ(sc->draws[1].fs_uni[AGX_BIND_PS_UNI_CBV(1)], 0x5000u);
    CHECK_EQ(sc->draws[2].vs_uni[AGX_BIND_UNI_CBV(0)], 0x6000u); CHECK_EQ(sc->draws[2].fs_uni[AGX_BIND_PS_UNI_CBV(0)], 0x4000u);
    agx_cl_free(&cl);
    free(sc);
}

/* D.24: a draw with a zero vertex / index or instance count is a D3D12 no-op: the recorder drops it (generator v1 refused the whole list for it: device removed); a list with only such draws
 * has no pass (a clear in it would make a clear-only pass) */
TEST(zero_count_draws_are_dropped_and_leave_the_list_valid)
{
    sfx s;
    agx_target rt = mk(1, 0x100000, AGX_DXGI_R8G8B8A8_UNORM);
    agx_front_pso_desc d;
    agx_ir_pass ip;
    char why[200];

    sfx_open(&s);
    memset(&d, 0, sizeof d);
    d.id = 7; d.num_rt = 1; d.rtv_format = AGX_DXGI_R8G8B8A8_UNORM; d.topology_is_triangle = 1;
    CHECK_EQ(agx_front_pso_create(s.front, &d, &s.vs, &s.ps), 0);
    agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
    agx_flist_set_pipeline(&s.l, 7);
    agx_flist_draw(&s.l, 0, 1, 0, 0);
    agx_flist_draw(&s.l, 3, 0, 0, 0);
    agx_flist_draw_indexed(&s.l, 0, 1, 0, 0, 0);
    agx_flist_draw(&s.l, 3, 1, 0, 0);
    agx_flist_close(&s.l);
    CHECK_EQ(s.l.cl.error, 0);
    CHECK_EQ(s.l.zero_draws, 3u);
    CHECK_EQ(agx_front_scene(s.front, &s.l, 0, s.sc, why, sizeof why), 0);
    CHECK_EQ(s.sc->ndraws, 1u);
    CHECK_EQ(s.sc->draws[0].count, 3u);
    agx_flist_reset(&s.l);
    agx_flist_set_render_targets(&s.l, 1, &rt, NULL);
    agx_flist_set_pipeline(&s.l, 7);
    agx_flist_draw(&s.l, 0, 0, 0, 0);
    agx_flist_close(&s.l);
    CHECK_EQ(s.l.cl.error, 0);
    CHECK_EQ(agx_cl_pass_count(&s.l.cl), 0u);                 /* nothing left to draw and nothing cleared: no pass */
    (void)ip;
    sfx_close(&s);
}
