// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of T3 (agxumd_d11state.c): state objects, views, signature conversion, the shadow setters, the PSO-key cache, predraw, deferred destroys, H5, GenMips plan.
 * D3D11-UMD-NOTES.md N2.7 12-15 plus the extra tests of section 4 row T3.  The tracker / identities are weak stand-ins (d11_t3_stubs.c) until T1 / T2 are merged. */
#include "d11_t3_fx.h"
#include "agxumd_gg.h"
#include "agxumd_skip.h"

TEST(state_objects_are_converted_at_create)
{
    fx x;
    agx_d11_blend_desc bd;
    agx_d11_dss_desc dd;
    agx_d11_rs_desc rd;
    agx_sampler_desc sd;
    agx_d11_sobj b, d, r, s, il;
    agx_front_elem el[3];

    fx_open(&x);
    memset(&bd, 0, sizeof bd);
    bd.alpha_to_coverage = 1;
    bd.rt[0].enable = 1; bd.rt[0].src = 5; bd.rt[0].dst = 6; bd.rt[0].op = 1; bd.rt[0].write_mask = 0xf;
    CHECK_EQ(agx_d11_blend_create(x.s, &bd, &b), 0);
    CHECK_EQ(b.u.ps.have_blend, 1);
    CHECK_EQ(b.u.ps.alpha_to_coverage, 1);
    CHECK_EQ(b.u.ps.blend[0].src, 5);
    CHECK_EQ(b.u.ps.blend[0].dst, 6);
    CHECK_EQ(b.u.ps.have_depth, 0);
    memset(&dd, 0, sizeof dd);
    dd.depth_enable = 1; dd.depth_write = 1; dd.depth_func = 4; dd.stencil_read_mask = 0xff; dd.stencil_write_mask = 0x0f;
    dd.front.func = 8; dd.back.func = 3;
    CHECK_EQ(agx_d11_dss_create(x.s, &dd, &d), 0);
    CHECK_EQ(d.u.ps.depth_func, 4);
    CHECK_EQ(d.u.ps.stencil_write_mask, 0x0f);
    CHECK_EQ(d.u.ps.stencil_back.func, 3);
    CHECK_EQ(d.u.ps.have_depth, 1);
    memset(&rd, 0, sizeof rd);
    rd.fill_mode = 3; rd.cull_mode = 2; rd.front_ccw = 1; rd.depth_clip_enable = 1; rd.scissor_enable = 1; rd.depth_bias = -4;
    CHECK_EQ(agx_d11_rs_create(x.s, &rd, &r), 0);
    CHECK_EQ(r.u.ps.cull_mode, 2);
    CHECK_EQ(r.u.ps.scissor_enable, 1);
    CHECK_EQ(r.u.ps.depth_bias, -4);
    memset(&sd, 0, sizeof sd);
    sd.filter = 0x15; sd.addr_u = 3; sd.max_lod = 9.0f;
    CHECK_EQ(agx_d11_sampler_create(x.s, &sd, &s), 0);
    CHECK_EQ(s.u.smp.filter, 0x15);
    CHECK_EQ(s.u.smp.max_lod, 9.0f);
    /* the small ids are per kind, from 1, stable */
    CHECK_EQ(b.h.sid, 1);
    CHECK_EQ(d.h.sid, 1);
    CHECK_EQ(r.h.sid, 1);
    /* an element layout with APPEND_ALIGNED resolves the offsets per slot */
    memset(el, 0, sizeof el);
    el[0].format = DXGI_R32G32B32A32F; el[0].offset = AGX_D11_APPEND_ALIGNED; el[0].input_register = 0;
    el[1].format = DXGI_R32G32F; el[1].offset = AGX_D11_APPEND_ALIGNED; el[1].input_register = 1;
    el[2].format = DXGI_R32G32F; el[2].offset = AGX_D11_APPEND_ALIGNED; el[2].slot = 1; el[2].input_register = 2;
    CHECK_EQ(agx_d11_il_create(x.s, el, 3, &il), 0);
    CHECK_EQ(il.u.il.n, 3);
    CHECK_EQ(il.u.il.el[0].offset, 0);
    CHECK_EQ(il.u.il.el[1].offset, 16);
    CHECK_EQ(il.u.il.el[2].offset, 0);                       /* its own slot starts at 0 */
    fx_close(&x);
}

TEST(signature_conversion_matches_d3d12_path)
{
    /* D3D11_1DDIARG_SIGNATURE_ENTRY2 has the layout of D3D12DDIARG_SIGNATURE_ENTRY_0012 = agx_dxbc_sig_entry: the D3D12 path passes the runtime's array straight through, so the D3D11 path must give the same bytes */
    agx_dxbc_sig_entry in2[3], out[3];
    uint8_t e1[24];
    agx_dxbc_sig_entry o1[2];

    memset(in2, 0, sizeof in2);
    in2[0].system_value = 0; in2[0].reg = 0; in2[0].mask = 0xf; in2[0].component_type = 3; in2[0].min_precision = 0;
    in2[1].system_value = 1; in2[1].reg = 1; in2[1].mask = 0x3; in2[1].stream = 2; in2[1].component_type = 1; in2[1].min_precision = 4;
    in2[2].system_value = 3; in2[2].reg = 7; in2[2].mask = 0x1; in2[2].component_type = 2;
    CHECK_EQ(agx_d11_sig_convert(in2, 3, 20, out, 3), 3);
    CHECK_MEM(in2, out, sizeof in2);
    CHECK_EQ(agx_d11_sig_convert(in2, 3, 20, out, 2), -1);          /* too many */
    CHECK_EQ(agx_d11_sig_convert(in2, 1, 16, out, 3), -1);          /* a size no DDI struct has */
    /* the 12-byte D3D11_1DDIARG_SIGNATURE_ENTRY (SystemValue, Register, Mask) widens with zeros */
    memset(e1, 0xaa, sizeof e1);
    memset(e1, 0, 24);
    e1[0] = 1; e1[4] = 3; e1[8] = 0xf;
    e1[12] = 0; e1[16] = 5; e1[20] = 0x7;
    CHECK_EQ(agx_d11_sig_convert(e1, 2, 12, o1, 2), 2);
    CHECK_EQ(o1[0].system_value, 1);
    CHECK_EQ(o1[0].reg, 3);
    CHECK_EQ(o1[0].mask, 0xf);
    CHECK_EQ(o1[0].component_type, 0);
    CHECK_EQ(o1[0].stream, 0);
    CHECK_EQ(o1[1].reg, 5);
    CHECK_EQ(o1[1].mask, 7);
    CHECK_EQ(agx_d11_sig_convert(NULL, 0, 20, out, 0), 0);
}

TEST(shader_create_refuses_junk_and_releases_the_id)
{
    fx x;
    agx_d11_sobj o, o2;
    static const uint32_t junk[4] = { 0x12345678u, 0, 0, 0 };
    agx_d11_sstats st;

    fx_open(&x);
    CHECK(agx_d11_shader_create(x.s, AGX_D11_OK_VS, junk, NULL, &o) != 0);
    agx_d11_sdev_stats(x.s, &st);
    CHECK_EQ(st.objs_live, 2);                                         /* only the two fixture shaders */
    CHECK(agx_d11_shader_create(x.s, AGX_D11_OK_VS, NULL, NULL, &o2) != 0);
    CHECK(agx_d11_shader_create(x.s, AGX_D11_OK_BLEND, junk, NULL, &o2) != 0);
    fx_close(&x);
}

TEST(setters_same_value_no_dirty)
{
    fx x;
    agx_d11_res *vb = NULL, *cb, *tex;
    agx_d11_view *srv;
    agx_d11_state *st;
    uint32_t stride = 32, off = 0, f16 = 0, n16 = 0;
    agx_d11_view *views[1];
    agx_d11_res *rs[1];
    agx_viewport vp = { 0, 0, 10, 10, 0, 1 };

    fx_open(&x);
    st = &x.c->st;
    vb = mkres(&x, 1, 1, 0, 4096);
    cb = mkres(&x, 1, 1, 0, 256);
    tex = mkres(&x, 8, 8, DXGI_RGBA8, 256);
    srv = mkview(tex, AGX_D11_VK_SRV);
    rs[0] = vb;
    agx_d11_set_vbs(x.c, 2, 1, rs, &stride, &off);
    CHECK_EQ(st->vb_dirty, 1u << 2);
    CHECK_EQ(vb->nbind[AGX_D11_BC_VB], 1);
    st->vb_dirty = 0;
    agx_d11_set_vbs(x.c, 2, 1, rs, &stride, &off);                   /* the same value */
    CHECK_EQ(st->vb_dirty, 0);
    CHECK_EQ(vb->nbind[AGX_D11_BC_VB], 1);
    stride = 16;
    agx_d11_set_vbs(x.c, 2, 1, rs, &stride, &off);                   /* another stride */
    CHECK_EQ(st->vb_dirty, 1u << 2);
    CHECK_EQ(vb->nbind[AGX_D11_BC_VB], 1);                           /* still one binding */
    rs[0] = cb;
    agx_d11_set_cbs(x.c, AGX_D11_S_PS, 1, 1, rs, &f16, &n16);
    CHECK_EQ(st->cb_dirty[AGX_D11_S_PS], 1u << 1);
    st->cb_dirty[AGX_D11_S_PS] = 0;
    agx_d11_set_cbs(x.c, AGX_D11_S_PS, 1, 1, rs, &f16, &n16);
    CHECK_EQ(st->cb_dirty[AGX_D11_S_PS], 0);
    views[0] = srv;
    agx_d11_set_srvs(x.c, AGX_D11_S_PS, 3, 1, views);
    CHECK_EQ(st->srv_dirty[AGX_D11_S_PS][0], 1u << 3);
    st->srv_dirty[AGX_D11_S_PS][0] = 0;
    agx_d11_set_srvs(x.c, AGX_D11_S_PS, 3, 1, views);
    CHECK_EQ(st->srv_dirty[AGX_D11_S_PS][0], 0);
    CHECK_EQ(tex->nbind[AGX_D11_BC_SRV_PS], 1);
    views[0] = NULL;
    agx_d11_set_srvs(x.c, AGX_D11_S_PS, 3, 1, views);                /* unbind */
    CHECK_EQ(tex->nbind[AGX_D11_BC_SRV_PS], 0);
    CHECK_EQ(st->srv_dirty[AGX_D11_S_PS][0], 1u << 3);
    st->dirty = 0;
    agx_d11_set_shader(x.c, AGX_D11_S_VS, &x.vs);
    CHECK_EQ(st->dirty, AGX_D11_D_PSO);
    st->dirty = 0;
    agx_d11_set_shader(x.c, AGX_D11_S_VS, &x.vs);
    agx_d11_set_topology(x.c, 4);
    CHECK_EQ(st->dirty, AGX_D11_D_TOPO | AGX_D11_D_PSO);
    st->dirty = 0;
    agx_d11_set_topology(x.c, 4);
    agx_d11_set_viewports(x.c, 1, &vp);
    CHECK_EQ(st->dirty, AGX_D11_D_VP);
    st->dirty = 0;
    agx_d11_set_viewports(x.c, 1, &vp);
    CHECK_EQ(st->dirty, 0);
    fx_close(&x);
}

TEST(view_recache_after_rename)
{
    fx x;
    agx_d11_res *r;
    agx_d11_view *rtv, *srv;
    const agx_target *t;
    const agx_srv *sv;
    agx_d11_ident *old, *nw;
    uint64_t va0;

    fx_open(&x);
    r = mkres(&x, 64, 32, DXGI_RGBA8, 64 * 32 * 4);
    rtv = mkview(r, AGX_D11_VK_RTV);
    srv = mkview(r, AGX_D11_VK_SRV);
    old = r->cur;
    va0 = old->va;
    t = agx_d11_view_target(rtv);
    CHECK(t != NULL);
    CHECK_EQ(t->gpu_va, va0);
    CHECK_EQ(t->resource_id, old->id);                               /* the core sees the identity's id, not the resource's */
    CHECK_EQ(t->width, 64);
    CHECK_EQ(t->dxgi_format, DXGI_RGBA8);
    sv = agx_d11_view_srv(srv);
    CHECK(sv != NULL && sv->gpu_va == va0 && sv->resource_id == old->id);
    CHECK_EQ(sv->swizzle, 0x1688);
    /* Map DISCARD: another identity becomes current */
    nw = (agx_d11_ident *)pool_add(calloc(1, sizeof *nw));
    *nw = *old;
    nw->id = x.d11.ident_counter++;
    nw->va = va0 + 0x40000;
    r->cur = nw;
    t = agx_d11_view_target(rtv);
    CHECK(t != NULL);
    CHECK_EQ(t->gpu_va, va0 + 0x40000);
    CHECK_EQ(t->resource_id, nw->id);
    sv = agx_d11_view_srv(srv);
    CHECK_EQ(sv->gpu_va, va0 + 0x40000);
    CHECK_EQ(sv->resource_id, nw->id);
    /* a null SRV samples zeros; a render target of mip 1 cannot be resolved */
    {
        agx_d11_view *nv = mkview(NULL, AGX_D11_VK_SRV);
        agx_d11_view *m1;

        sv = agx_d11_view_srv(nv);
        CHECK(sv != NULL && sv->null_view == 1);
        m1 = mkview(r, AGX_D11_VK_RTV);
        m1->d.mip = 1;
        CHECK(agx_d11_view_target(m1) == NULL);
    }
    fx_close(&x);
}

TEST(res_ident_changed_redirties_the_bound_slots)
{
    fx x;
    agx_d11_res *vb, *other;
    agx_d11_view *rtv;
    agx_d11_state *st;
    uint32_t stride = 16, off = 0;
    agx_d11_res *rs[1];

    fx_open(&x);
    st = &x.c->st;
    vb = mkres(&x, 1, 1, 0, 1024);
    other = mkres(&x, 1, 1, 0, 1024);
    rs[0] = vb;
    agx_d11_set_vbs(x.c, 5, 1, rs, &stride, &off);
    rtv = fx_bind_basic(&x, 8, 8);
    st->dirty = 0;
    st->vb_dirty = 0;
    agx_d11_res_ident_changed(x.c, other);                           /* not bound: nothing */
    CHECK_EQ(st->vb_dirty, 0);
    agx_d11_res_ident_changed(x.c, vb);
    CHECK_EQ(st->vb_dirty, 1u << 5);
    CHECK_EQ(st->dirty, 0);
    agx_d11_res_ident_changed(x.c, rtv->res);                        /* bound for output: the RT set is re-sent */
    CHECK_EQ(st->dirty, AGX_D11_D_RT);
    fx_close(&x);
}

/* N2.7 12 */
TEST(pso_cache_hit_no_create)
{
    fx x;
    agx_d11_view *rtv;
    agx_d11_sobj b1, b2;
    agx_d11_blend_desc bd;
    agx_d11_sstats a, b;
    int i;
    static const float bf[4] = { 0, 0, 0, 0 };

    fx_open(&x);
    memset(&bd, 0, sizeof bd);
    CHECK_EQ(agx_d11_blend_create(x.s, &bd, &b1), 0);
    bd.rt[0].enable = 1; bd.rt[0].src = 5; bd.rt[0].dst = 6; bd.rt[0].op = 1; bd.rt[0].write_mask = 0xf;
    CHECK_EQ(agx_d11_blend_create(x.s, &bd, &b2), 0);
    rtv = fx_bind_basic(&x, 16, 16);
    (void)rtv;
    /* warm both keys and the list array so the loop below allocates nothing */
    agx_d11_set_blend(x.c, &b1, bf, 0xffffffffu);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    agx_d11_set_blend(x.c, &b2, bf, 0xffffffffu);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    agx_d11_sdev_stats(x.s, &a);
    CHECK_EQ(a.pso_created, 2);
    for (i = 0; i < 10000; i++) {
        agx_d11_set_blend(x.c, (i & 1) ? &b2 : &b1, bf, 0xffffffffu);
        agx_d11_draw(x.c, 3, 1, 0, 0);
    }
    agx_d11_sdev_stats(x.s, &b);
    CHECK_EQ(b.pso_created, 2);                                      /* exactly two agx_front_pso_create calls */
    CHECK_EQ(b.pso_hits - a.pso_hits, 10000);
    CHECK_EQ(b.allocs, a.allocs);                                    /* no allocation of T3's own per draw */
    CHECK_EQ(b.draws - a.draws, 10000);
    CHECK_EQ(b.pso_entries, 2);
    fx_close(&x);
}

/* N2.7 13 */
TEST(refused_pso_cached_draws_skipped_no_retry)
{
    fx x;
    agx_d11_sobj bad;
    agx_front_shader fs;
    agx_d11_sstats st;
    int i;

    fx_open(&x);
    fake_shader(&fs, 0x3333, 0);                                      /* no code: agx_front_pso_create refuses with E_ARG */
    CHECK_EQ(agx_d11_shader_adopt(x.s, AGX_D11_OK_PS, &fs, &bad), 0);
    fx_bind_basic(&x, 16, 16);
    agx_d11_set_shader(x.c, AGX_D11_S_PS, &bad);
    for (i = 0; i < 5; i++)
        agx_d11_draw(x.c, 3, 1, 0, 0);
    agx_d11_sdev_stats(x.s, &st);
    CHECK_EQ(st.pso_refused, 1);                                      /* tried once */
    CHECK_EQ(st.pso_created, 0);
    CHECK_EQ(st.pso_entries, 1);                                      /* the refusal is cached with pso_id 0 */
    CHECK_EQ(st.draws, 0);
    CHECK_EQ(x.c->skipped_draws, 5);
    CHECK_EQ(count_lines("d3d11 pso: key"), 1);                       /* logged once */
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW), 0);
    /* switching back to the good pixel shader draws again */
    agx_d11_set_shader(x.c, AGX_D11_S_PS, &x.ps);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW), 1);
    fx_close(&x);
}

/* N2.7 14 */
TEST(destroy_state_object_defers_core_destroy_until_flush)
{
    fx x;
    agx_d11_sobj b;
    agx_d11_blend_desc bd;
    agx_d11_sstats st;
    static const float bf[4] = { 0, 0, 0, 0 };

    fx_open(&x);
    memset(&bd, 0, sizeof bd);
    CHECK_EQ(agx_d11_blend_create(x.s, &bd, &b), 0);
    fx_bind_basic(&x, 16, 16);
    agx_d11_set_blend(x.c, &b, bf, 0xffffffffu);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW), 1);
    {
        const uint32_t pid = 1;                                       /* the first pipeline this device made */

        CHECK(agx_front_pso_find(x.f, pid) != NULL);
        agx_d11_set_blend(x.c, NULL, bf, 0xffffffffu);                /* the runtime unbinds before destroying */
        agx_d11_obj_destroy(x.c, &b);
        agx_d11_sdev_stats(x.s, &st);
        CHECK_EQ(st.deferred_pending, 1);
        CHECK_EQ(st.pso_entries, 0);                                  /* the cache entry is gone at once, so a recycled sid cannot match */
        CHECK(agx_front_pso_find(x.f, pid) != NULL);                  /* the open list may still draw with it */
        CHECK_EQ(x.c->nafter_flush, 1);
        x.c->ops_since_flush = 1;
        agx_d11_flush(x.c, AGX_D11_FR_FLUSH);                         /* the flush runs agx_d11_run_after_flush */
        CHECK(agx_front_pso_find(x.f, pid) == NULL);
        agx_d11_sdev_stats(x.s, &st);
        CHECK_EQ(st.deferred_pending, 0);
        CHECK_EQ(x.c->nafter_flush, 0);
    }
    /* the sid returned to its free list only now: the next blend object takes it */
    CHECK_EQ(agx_d11_blend_create(x.s, &bd, &b), 0);
    CHECK_EQ(b.h.sid, 1);
    /* with nothing recorded the destroy is immediate */
    x.c->ops_since_flush = 0;
    agx_d11_obj_destroy(x.c, &b);
    agx_d11_sdev_stats(x.s, &st);
    CHECK_EQ(st.deferred_pending, 0);
    CHECK_EQ(x.c->nafter_flush, 0);
    fx_close(&x);
}

TEST(draw_emits_only_dirty_bindings)
{
    fx x;
    agx_d11_res *vb, *cb, *t0, *t1;
    agx_d11_view *s0, *s1, *vv[1];
    agx_d11_res *rs[1];
    uint32_t stride = 48, off = 0, z = 0;
    unsigned n0, n1, n2;

    fx_open(&x);
    fx_bind_basic(&x, 32, 32);
    vb = mkres(&x, 1, 1, 0, 4096);
    cb = mkres(&x, 1, 1, 0, 512);
    t0 = mkres(&x, 8, 8, DXGI_RGBA8, 256);
    t1 = mkres(&x, 8, 8, DXGI_RGBA8, 256);
    s0 = mkview(t0, AGX_D11_VK_SRV);
    s1 = mkview(t1, AGX_D11_VK_SRV);
    rs[0] = vb;
    agx_d11_set_vbs(x.c, 0, 1, rs, &stride, &off);
    rs[0] = cb;
    agx_d11_set_cbs(x.c, AGX_D11_S_VS, 0, 1, rs, &z, &z);
    vv[0] = s0;
    agx_d11_set_srvs(x.c, AGX_D11_S_PS, 0, 1, vv);
    agx_d11_draw(x.c, 6, 1, 0, 0);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW), 1);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_PIPELINE), 1);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_VERTEX_BUFFER), 1);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_CBV), 1);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_SRV), 1);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_VIEWPORT), 1);
    n0 = x.c->list.cl.count;
    agx_d11_draw(x.c, 6, 1, 0, 0);                                    /* nothing changed: only the draw */
    n1 = x.c->list.cl.count;
    CHECK_EQ(n1, n0 + 1);
    vv[0] = s1;
    agx_d11_set_srvs(x.c, AGX_D11_S_PS, 0, 1, vv);                    /* one slot changed: that slot and the draw */
    agx_d11_draw(x.c, 6, 1, 0, 0);
    n2 = x.c->list.cl.count;
    CHECK_EQ(n2, n1 + 2);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_SRV), 2);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_PIPELINE), 1);
    /* an indexed draw without an index buffer is skipped */
    agx_d11_draw_indexed(x.c, 6, 1, 0, 0, 0);
    CHECK_EQ(x.c->list.cl.count, n2);
    fx_close(&x);
}

TEST(flush_redirties_state)
{
    int pass;

    for (pass = 0; pass < 2; pass++) {                                /* pass 1: the tracker stand-in forgets N2.3 step 4; predraw's own list-id guard must still resend */
        fx x;
        agx_d11_res *vb;
        agx_d11_res *rs[1];
        uint32_t stride = 48, off = 0;

        fx_open(&x);
        fx_bind_basic(&x, 32, 32);
        vb = mkres(&x, 1, 1, 0, 4096);
        rs[0] = vb;
        agx_d11_set_vbs(x.c, 0, 1, rs, &stride, &off);
        agx_d11_draw(x.c, 3, 1, 0, 0);
        agx_d11_flush(x.c, AGX_D11_FR_FLUSH);
        CHECK_EQ(x.c->list_id, 2);
        CHECK_EQ(x.c->list.cl.count, 0);
        agx_d11_draw(x.c, 3, 1, 0, 0);
        CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_PIPELINE), 1);
        CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_VERTEX_BUFFER), 1);
        CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_VIEWPORT), 1);
        CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW), 1);
        fx_close(&x);
    }
}

TEST(own_attachment_sampled_draw_skipped_logged_once)
{
    fx x;
    agx_d11_view *rtv, *srv, *vv[1];
    int i;

    fx_open(&x);
    rtv = fx_bind_basic(&x, 16, 16);
    srv = mkview(rtv->res, AGX_D11_VK_SRV);
    vv[0] = srv;
    agx_d11_set_srvs(x.c, AGX_D11_S_PS, 0, 1, vv);
    for (i = 0; i < 3; i++)
        agx_d11_draw(x.c, 3, 1, 0, 0);
    CHECK_EQ(count_lines("also bound for output"), 1);
    CHECK_EQ(x.c->skipped_draws, 3);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW), 0);
    vv[0] = NULL;
    agx_d11_set_srvs(x.c, AGX_D11_S_PS, 0, 1, vv);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW), 1);
    fx_close(&x);
}

TEST(draw_touches_what_it_records)
{
    fx x;
    agx_d11_res *vb, *t0;
    agx_d11_view *rtv, *s0, *vv[1];
    agx_d11_res *rs[1];
    uint32_t stride = 16, off = 0;

    fx_open(&x);
    rtv = fx_bind_basic(&x, 16, 16);
    vb = mkres(&x, 1, 1, 0, 1024);
    t0 = mkres(&x, 4, 4, DXGI_RGBA8, 64);
    s0 = mkview(t0, AGX_D11_VK_SRV);
    rs[0] = vb;
    agx_d11_set_vbs(x.c, 0, 1, rs, &stride, &off);
    vv[0] = s0;
    agx_d11_set_srvs(x.c, AGX_D11_S_PS, 0, 1, vv);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    CHECK_EQ(rtv->res->cur->use_bits & AGX_D11_U_GW, AGX_D11_U_GW);
    CHECK_EQ(vb->cur->use_bits & AGX_D11_U_GR, AGX_D11_U_GR);
    CHECK_EQ(t0->cur->use_bits & AGX_D11_U_GR, AGX_D11_U_GR);
    CHECK_EQ(x.c->kind, AGX_D11_KIND_RENDER);
    fx_close(&x);
}

TEST(dispatch_after_draw_flushes_kind_change)
{
    fx x;
    agx_d11_sobj cs;
    agx_front_shader fs;

    fx_open(&x);
    fx_bind_basic(&x, 16, 16);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    fake_shader(&fs, 0x4444, 1);
    CHECK_EQ(agx_d11_shader_adopt(x.s, AGX_D11_OK_CS, &fs, &cs), 0);
    agx_d11_set_shader(x.c, AGX_D11_S_CS, &cs);
    agx_d11_dispatch(x.c, 1, 1, 1);                                   /* RENDER -> COMPUTE: flush (H4); the fake bytes are no shader, so nothing is recorded after it */
    CHECK_EQ(x.c->flush_total, 1);
    CHECK_EQ(x.c->kind, AGX_D11_KIND_COMPUTE);
    CHECK_EQ(count_lines("compute shader was refused"), 1);
    agx_d11_draw(x.c, 3, 1, 0, 0);                                    /* and back: nothing was recorded in the compute list, so the flush is empty and the kind just changes */
    CHECK_EQ(x.c->flush_total, 1);
    CHECK_EQ(x.c->kind, AGX_D11_KIND_RENDER);
    agx_d11_obj_destroy(x.c, &cs);
    fx_close(&x);
}

TEST(genmips_plan_chains_the_levels_through_sub_identities)
{
    fx x;
    agx_d11_res *t;
    agx_srv src;
    agx_target dst;
    agx_rect sr, dr;
    const agx_gen1_texfmt *tf;
    agx_d11_view *v;

    fx_open(&x);
    t = mkres(&x, 64, 32, DXGI_RGBA8, 64 * 32 * 4 * 2);
    t->mips = 4;
    t->cur->mips = 4;
    tf = agx_gen1_tex_format(DXGI_RGBA8);
    CHECK(tf != NULL);
    CHECK_EQ(agx_d11_genmips_plan(t->cur, 1, t->cur->id, 900, &src, &dst, &sr, &dr), 0);
    CHECK_EQ(src.resource_id, t->cur->id);
    CHECK_EQ(src.gpu_va, t->cur->va);
    CHECK_EQ(src.width, 64);
    CHECK_EQ(dst.resource_id, 900);
    CHECK_EQ(dst.width, 32);
    CHECK_EQ(dst.height, 16);
    CHECK_EQ(dst.gpu_va, t->cur->va + agx_gen1_mip_offset(tf, 64, 32, 1));
    CHECK_EQ(dst.pitch_bytes, agx_gen1_mip_pitch(tf, 64, 1));
    CHECK_EQ(dr.right, 32);
    CHECK_EQ(sr.bottom, 32);
    CHECK_EQ(agx_d11_genmips_plan(t->cur, 2, 900, 901, &src, &dst, &sr, &dr), 0);
    CHECK_EQ(src.resource_id, 900);                                   /* level 1 is the source of level 2, with its own id: no H5 / own-target clash */
    CHECK_EQ(src.gpu_va, t->cur->va + agx_gen1_mip_offset(tf, 64, 32, 1));
    CHECK_EQ(dst.resource_id, 901);
    CHECK_EQ(dst.width, 16);
    CHECK_EQ(agx_d11_genmips_plan(t->cur, 0, 1, 2, &src, &dst, &sr, &dr), -1);
    /* the recorded chain: 3 blits, ids from the device counter, the source identity touched read + write */
    agx_front_blit_pso_test_set(x.f, DXGI_RGBA8, 7);
    v = mkview(t, AGX_D11_VK_SRV);
    v->d.nmips = 4;
    {
        uint32_t before = x.d11.ident_counter;

        CHECK_EQ(agx_d11_genmips(x.c, v), 0);
        CHECK_EQ(agx_front_blit_copies(x.f), 3u);
        CHECK_EQ(x.d11.ident_counter, before + 3);
        CHECK_EQ(t->cur->use_bits & (AGX_D11_U_GR | AGX_D11_U_GW), AGX_D11_U_GR | AGX_D11_U_GW);
        CHECK(strstr(g_log, "d3d11 genmips: GPU blit chain") != NULL);
    }
    fx_close(&x);
}

/* GENMIPS (AGX_GG_GENMIPS): GenerateMips of an RTVIEW chain records one box-filter dispatch per (slice, level) with Apple's level-view pair (G6DEC 3); no render pass.  The kernel's pipeline is a
 * hand-made record of the compiler's result for genmips_box_cs.hlsl (agx3cc: t0 = texture slot 0, u0 = image slot 1, b0 = slot 3, local 8 x 8, pairs tex + img).  Bit clear: the old skip */
TEST(genmips_gpu_records_one_dispatch_per_slice_and_level)
{
    fx x;
    agx_d11_res *t;
    agx_d11_view *v;
    agx_rtc_prog p;
    char why[200];
    const uint32_t code[2] = { 0x0000000e, 0 };
    const uint64_t was = agx_gg_bits();
    uint8_t a[32], b[32], w[32];
    agx_dispatch *d;

    agx_gg_set(AGX_GG_DEFAULT);
    fx_open(&x);
    memset(&p, 0, sizeof p);
    p.code = (uint8_t *)code; p.code_size = 4; p.local[0] = p.local[1] = 8; p.local[2] = 1; p.nbuf = 4; p.tex_pairs = 3;
    p.nbindings = 3;
    p.binding[0].cls = 3; p.binding[0].slot = 0;
    p.binding[1].cls = 4; p.binding[1].slot = 1;
    p.binding[2].cls = 2; p.binding[2].slot = 3;
    CHECK_EQ(agx_cfront_pso_add(agx_front_cfront(x.f), 7, &p, why, sizeof why), 0);
    t = mkres(&x, 32, 32, DXGI_RGBA8, 0x20000);
    t->mips = 6; t->cur->mips = 6;
    t->array = 3; t->cur->array = 3; t->dim = AGX_D11_DIM_TEX2D;
    t->cur->rtview = 1;
    v = mkview(t, AGX_D11_VK_SRV);
    v->d.nmips = 6;
    agx_d11_genmips_set_pso(x.c, 7);
    CHECK_EQ(agx_d11_genmips(x.c, v), 0);
    CHECK_EQ(agx_cl_dispatch_count(&x.c->list.cl), 15u);              /* levels 1..5 x 3 slices */
    CHECK_EQ(agx_cl_pass_count(&x.c->list.cl), 0);
    CHECK_EQ(x.c->list.cl.disp[0].groups[0], 2u);                     /* level 1: 16 x 16 -> 2 x 2 groups of 8 x 8 */
    CHECK_EQ(x.c->list.cl.disp[0].img_inplace, 1u);
    CHECK_EQ(x.c->list.cl.disp[0].cbv_words[3], 4u);
    CHECK_EQ(x.c->list.cl.disp[0].cbv_data[3][0], 32u);               /* src 32 x 32, dst 16 x 16 */
    CHECK_EQ(x.c->list.cl.disp[0].cbv_data[3][2], 16u);
    d = &x.c->list.cl.disp[4];                                        /* level 2, slice 1 */
    CHECK_EQ(agx_d11_genmips_states(DXGI_RGBA8, 32, 32, 3, 6, 1, 2, t->cur->va, a, b, w), 0);
    CHECK_MEM(d->tex_state[0], a, 32);                                /* t0 = level 1 (B) */
    CHECK_MEM(d->tex_state[1], b, 32);                                /* the UAV's read twin (A) at the image's texture index */
    CHECK_MEM(d->img_state[1], w, 32);
    CHECK(strstr(g_log, "GPU box-filter compute") != NULL);
    fx_close(&x);
    agx_gg_set(was);
}

/* RTVGEN: GenerateMips of a view whose most detailed mip is 1 (Wine test_generate_mips tests 7 / 9: a 64 x 64 chain of 7 levels, base level 1) fills the levels below level 1 from level 1, and only the
 * slices of the view; an integer format has no box filter (Wine test 9: R8G8B8A8_UINT keeps its levels) */
static void gm_open(fx *x)
{
    agx_rtc_prog p;
    char why[200];
    const uint32_t code[2] = { 0x0000000e, 0 };

    fx_open(x);
    memset(&p, 0, sizeof p);
    p.code = (uint8_t *)code; p.code_size = 4; p.local[0] = p.local[1] = 8; p.local[2] = 1; p.nbuf = 4; p.tex_pairs = 3;
    p.nbindings = 3;
    p.binding[0].cls = 3; p.binding[0].slot = 0;
    p.binding[1].cls = 4; p.binding[1].slot = 1;
    p.binding[2].cls = 2; p.binding[2].slot = 3;
    CHECK_EQ(agx_cfront_pso_add(agx_front_cfront(x->f), 7, &p, why, sizeof why), 0);
}

TEST(rtvgen_genmips_follows_the_view_mip_range_slices_and_skips_integer_formats)
{
    fx x;
    agx_d11_res *t;
    agx_d11_view *v;
    const uint64_t was = agx_gg_bits();
    uint8_t a[32], b[32], w[32];

    agx_gg_set(AGX_GG_DEFAULT);
    gm_open(&x);
    t = mkres(&x, 64, 64, DXGI_RGBA8, 0x40000);
    t->mips = 7; t->cur->mips = 7; t->array = 4; t->cur->array = 4; t->dim = AGX_D11_DIM_TEX2D; t->cur->rtview = 1;
    v = mkview(t, AGX_D11_VK_SRV);
    v->d.mip = 1; v->d.nmips = 6; v->d.first_slice = 1; v->d.nslices = 2;
    agx_d11_genmips_set_pso(x.c, 7);
    CHECK_EQ(agx_d11_genmips(x.c, v), 0);
    CHECK_EQ(agx_cl_dispatch_count(&x.c->list.cl), 10u);              /* levels 2..6 x slices 1, 2 */
    CHECK_EQ(x.c->list.cl.disp[0].cbv_data[3][0], 32u);               /* the first dispatch reads level 1 (32 x 32) and writes level 2 (16 x 16) */
    CHECK_EQ(x.c->list.cl.disp[0].cbv_data[3][2], 16u);
    CHECK_EQ(agx_d11_genmips_states(DXGI_RGBA8, 64, 64, 4, 7, 1, 2, t->cur->va, a, b, w), 0);
    CHECK_MEM(x.c->list.cl.disp[0].tex_state[0], a, 32);              /* slice 1, source level 1 */
    CHECK_MEM(x.c->list.cl.disp[0].img_state[1], w, 32);
    CHECK_EQ(agx_d11_genmips_states(DXGI_RGBA8, 64, 64, 4, 7, 2, 6, t->cur->va, a, b, w), 0);
    CHECK_MEM(x.c->list.cl.disp[9].img_state[1], w, 32);              /* slice 2, level 6: the last dispatch */
    fx_close(&x);
    gm_open(&x);                                                       /* the view's MipLevels: 2 levels from the base = one level generated */
    t = mkres(&x, 64, 64, DXGI_RGBA8, 0x40000);
    t->mips = 7; t->cur->mips = 7; t->dim = AGX_D11_DIM_TEX2D; t->cur->rtview = 1;
    v = mkview(t, AGX_D11_VK_SRV);
    v->d.mip = 1; v->d.nmips = 2;
    agx_d11_genmips_set_pso(x.c, 7);
    CHECK_EQ(agx_d11_genmips(x.c, v), 0);
    CHECK_EQ(agx_cl_dispatch_count(&x.c->list.cl), 1u);
    fx_close(&x);
    gm_open(&x);                                                       /* an integer format with a render-target row (R32_UINT, 42): nothing recorded, no refusal */
    CHECK(agx_gen1_rt_format(42) != NULL);
    t = mkres(&x, 64, 64, 42, 0x40000);
    t->mips = 7; t->cur->mips = 7; t->dim = AGX_D11_DIM_TEX2D; t->cur->rtview = 1;
    v = mkview(t, AGX_D11_VK_SRV);
    v->d.nmips = 7;
    agx_d11_genmips_set_pso(x.c, 7);
    CHECK_EQ(agx_d11_genmips(x.c, v), 0);
    CHECK_EQ(agx_cl_dispatch_count(&x.c->list.cl), 0u);
    fx_close(&x);
    agx_gg_set(was);
}

/* RTVGEN: the target of an RTV of one level of an rtview allocation carries the row bytes as its pitch (package 195 wrote 0 and the KMD validator refused every such pass: vstatus 16 = E_TARGET,
 * render_target_views x 14).  The extents the validator checks: pitch >= width x bpp, size >= pitch x height */
TEST(rtvgen_rtview_rtv_target_has_a_pitch_the_validator_accepts)
{
    fx x;
    agx_d11_res *t;
    agx_d11_view *v;
    const agx_target *g;
    const uint64_t was = agx_gg_bits();

    agx_gg_set(AGX_GG_DEFAULT);
    fx_open(&x);
    t = mkres(&x, 32, 32, DXGI_RGBA8, 0x20000);
    t->mips = 2; t->cur->mips = 2; t->array = 2; t->cur->array = 2; t->dim = AGX_D11_DIM_TEX2D; t->cur->rtview = 1; t->cur->layout = AGX_LAYOUT_COMPRESSED;
    for (uint32_t level = 0; level < 2; level++) {
        v = mkview(t, AGX_D11_VK_RTV);
        v->d.mip = level; v->d.first_slice = 1; v->d.nslices = 1;
        g = agx_d11_view_target(v);
        CHECK(g != NULL);
        if (g) {
            CHECK_EQ(g->width, 32u >> level);
            CHECK_EQ(g->pitch_bytes, (32u >> level) * 4u);
            CHECK(g->pitch_bytes >= g->width * 4u);
            CHECK(g->size_bytes >= (uint64_t)g->pitch_bytes * g->height);
        }
    }
    fx_close(&x);
    agx_gg_set(was);
}

/* integration review T3-1: the args buffer is touched BEFORE the state is recorded; a touch that flushes (H1: the args were written by a POST copy in the open list) must leave the whole state in the new list */
TEST(draw_indirect_args_touch_flush_leaves_full_state_in_the_new_list)
{
    fx x;
    agx_d11_res *args;
    uint32_t l0;

    fx_open(&x);
    fx_bind_basic(&x, 16, 16);
    args = mkres(&x, 1, 1, 0, 64);
    agx_d11_touch(x.c, args->cur, AGX_D11_A_POST_W);
    agx_flist_barrier(&x.c->list, args->cur->id, 0, 0);
    agx_d11_op_recorded(x.c, 0);
    l0 = x.c->list_id;
    agx_d11_draw_indirect(x.c, 0, args, 0);
    CHECK(x.c->list_id > l0);                                         /* H1 flushed the list that wrote the args */
    CHECK_EQ(x.c->flush_count[AGX_D11_FR_H1], 1);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_PIPELINE), 1);          /* the new list has the pipeline, the viewport and the draw: nothing was left in the old one */
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_VIEWPORT), 1);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW), 1);
    CHECK_EQ(args->cur->use_list, x.c->list_id);
    fx_close(&x);
}

/* integration review T3-2: removing a destroyed object's cache entries cannot fail halfway and leaves no key that a recycled small id could match */
TEST(destroyed_object_cache_entries_become_tombstones_and_ids_are_recycled)
{
    fx x;
    agx_d11_sobj a, b;
    agx_front_shader fs;
    agx_d11_sstats st;
    uint32_t sid;

    fx_open(&x);
    fx_bind_basic(&x, 16, 16);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    agx_d11_sdev_stats(x.s, &st);
    CHECK_EQ(st.pso_entries, 1);
    fake_shader(&fs, 0x5555, 1);
    CHECK_EQ(agx_d11_shader_adopt(x.s, AGX_D11_OK_VS, &fs, &a), 0);
    sid = a.h.sid;
    agx_d11_set_shader(x.c, AGX_D11_S_VS, &a);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    agx_d11_sdev_stats(x.s, &st);
    CHECK_EQ(st.pso_entries, 2);
    agx_d11_set_shader(x.c, AGX_D11_S_VS, &x.vs);
    CHECK_EQ(agx_d11_obj_destroy(x.c, &a), 0);
    agx_d11_sdev_stats(x.s, &st);
    CHECK_EQ(st.pso_entries, 1);                                       /* the entry is gone (a tombstone), the other key is intact */
    agx_d11_flush(x.c, AGX_D11_FR_FLUSH);
    fake_shader(&fs, 0x6666, 1);
    CHECK_EQ(agx_d11_shader_adopt(x.s, AGX_D11_OK_VS, &fs, &b), 0);
    CHECK_EQ(b.h.sid, sid);                                            /* the id is recycled ... */
    agx_d11_set_shader(x.c, AGX_D11_S_VS, &b);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    agx_d11_sdev_stats(x.s, &st);
    CHECK_EQ(st.pso_entries, 2);                                       /* ... and the new shader builds its own pipeline instead of hitting a stale key */
    agx_d11_set_shader(x.c, AGX_D11_S_VS, &x.vs);
    agx_d11_obj_destroy(x.c, &b);
    fx_close(&x);
}

/* GG1 item 4: the one support gate.  A draw with a bound view over a MEMORY-ONLY resource is skipped (logged once per device and reason, counted in skipped_support), never a device error;
 * the next draw without it records */
TEST(draw_with_a_memory_only_view_is_skipped_and_the_next_draw_records)
{
    fx x;
    agx_d11_res *mem;
    agx_d11_view *srv, *none = NULL;
    agx_d11_sstats a, b;
    unsigned lines;

    fx_open(&x);
    fx_bind_basic(&x, 16, 16);
    mem = mkres(&x, 64, 64, 27 /* R8G8B8A8_TYPELESS */, 0x4000);
    mem->cur->gpu_class = AGX_D11_GPU_MEMORY;
    mem->cur->gpu_why = "format has no GPU path (test)";
    srv = mkview(mem, AGX_D11_VK_SRV);
    agx_d11_set_srvs(x.c, AGX_D11_S_PS, 0, 1, &srv);
    agx_d11_sdev_stats(x.s, &a);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    agx_d11_sdev_stats(x.s, &b);
    CHECK_EQ(b.draws, a.draws);                                      /* nothing recorded */
    CHECK_EQ(b.skipped - a.skipped, 2);
    CHECK_EQ(x.c->skipped_support, 2);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW), 0);
    lines = count_lines("d3d11 draw skipped: pixel SRV slot 0 view of a MEMORY-ONLY resource (format has no GPU path (test)");
    CHECK_EQ(lines, 1);                                              /* once per (device, reason) */
    CHECK_EQ(g_fx_nerr, 0);                                          /* no device error */
    agx_d11_set_srvs(x.c, AGX_D11_S_PS, 0, 1, &none);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW), 1);                 /* the next draw records */
    {   /* a memory-only render target skips too */
        agx_d11_view *rtv = mkview(mem, AGX_D11_VK_RTV);

        agx_d11_set_rts(x.c, 1, &rtv, NULL);
        agx_d11_draw(x.c, 3, 1, 0, 0);
        CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW), 1);
        CHECK_EQ(x.c->skipped_support, 3);
        CHECK_EQ(count_lines("view of a MEMORY-ONLY resource"), 1);       /* same reason: still the one line */
    }
    CHECK_EQ(g_fx_nerr, 0);
    fx_close(&x);
}

TEST(uav_counter_initial_count_and_copy)                        /* GG5SPEC K.2 */
{
    fx x;
    agx_d11_res *buf;
    agx_d11_view *u, *nu;
    uint32_t cell = 0, cell2 = 0, keep = AGX_D11_CTR_KEEP, cnt = 8;
    uint64_t va;
    unsigned w0, w1;

    fx_open(&x);
    agx_gg_set(AGX_GG_DEFAULT);
    buf = mkres(&x, 64, 1, 0, 64);
    u = mkview(buf, AGX_D11_VK_UAV);
    nu = mkview(buf, AGX_D11_VK_UAV);
    CHECK_EQ(agx_d11_ctr_alloc(x.s, &cell), 0);
    CHECK_EQ(cell, 1);
    CHECK_EQ(agx_d11_ctr_alloc(x.s, &cell2), 0);
    CHECK_EQ(cell2, 2);
    va = agx_d11_ctr_va(x.s, cell);
    CHECK(va != 0);
    CHECK_EQ(agx_d11_ctr_va(x.s, cell2), va + 16);                 /* 16-byte cells */
    CHECK_EQ(agx_d11_ctr_va(x.s, 0), 0);
    u->d.ctr_cell = cell;
    w0 = count_ops(&x.c->list, AGX_OP_WRITE_IMM);
    agx_d11_set_uav_counts(x.c, 1, &u, &keep);                      /* -1 keeps the counter: nothing recorded */
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_WRITE_IMM), w0);
    agx_d11_set_uav_counts(x.c, 1, &nu, &cnt);                      /* a view without a counter: nothing */
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_WRITE_IMM), w0);
    agx_d11_set_uav_counts(x.c, 1, &u, &cnt);                       /* the initial count: one immediate write */
    w1 = count_ops(&x.c->list, AGX_OP_WRITE_IMM);
    CHECK_EQ(w1, w0 + 1);
    CHECK_EQ(agx_d11_copy_structure_count(x.c, buf->cur, 16, u), 0);   /* CopyStructureCount: the cell into the buffer at 16 (a buffer copy op) */
    CHECK_EQ(agx_d11_copy_structure_count(x.c, buf->cur, 16, nu), 0);  /* no counter: 0 is written (an immediate write) */
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_WRITE_IMM), w1 + 1);
    agx_gg_set(AGX_GG_DEFAULT);
    agx_d11_ctr_free(x.s, cell);                                    /* a freed cell is reused first */
    CHECK_EQ(agx_d11_ctr_alloc(x.s, &cell), 0);
    CHECK_EQ(cell, 1);
    for (uint32_t i = 2; i < AGX_D11_NCTR; i++)                     /* 256 live counters, the 257th is refused */
        CHECK_EQ(agx_d11_ctr_alloc(x.s, &cell2), 0);
    CHECK(agx_d11_ctr_alloc(x.s, &cell2) != 0);
    agx_gg_set(AGX_GG_DEFAULT);
    fx_close(&x);
}

/* GG4SPEC Q.3: a PIPELINE_STATISTICS query counts the recorded draws on the CPU (OCCL): a 4-vertex strip is 4 vertices / 2 primitives, a 6-index triangle list x 3 instances is 18 / 6 */
TEST(pipeline_statistics_are_counted_on_the_cpu)
{
    fx x;
    agx_d3d11_query q;
    uint64_t data[11];

    {
        agx_gg_set(AGX_GG_DEFAULT);
        fx_open(&x);
        fx_bind_basic(&x, 16, 16);
        agx_d3d11_query_init(&q, AGX_D3D11_Q_PIPELINESTATS);
        agx_d3d11_query_begin(NULL, &q);
        agx_d11_query_begin(x.c, &q);
        agx_d11_set_topology(x.c, 5);
        agx_d11_draw(x.c, 4, 1, 0, 0);
        agx_d11_set_topology(x.c, 4);
        agx_d11_draw(x.c, 6, 3, 0, 0);
        agx_d11_query_end(x.c, &q);
        agx_d11_flush(x.c, AGX_D11_FR_QUERY);
        memset(data, 0xff, sizeof data);
        CHECK_EQ(agx_d11_query_get(x.c, &q, data, sizeof data, 0), 0);
        CHECK_EQ(data[0], 22u); CHECK_EQ(data[1], 8u); CHECK_EQ(data[2], 22u);
        CHECK_EQ(data[3], 0u); CHECK_EQ(data[5], 8u); CHECK_EQ(data[6], 8u); CHECK_EQ(data[8], 0u); CHECK_EQ(data[10], 0u);
        CHECK_EQ(agx_d3d11_query_data_size(AGX_D3D11_Q_PIPELINESTATS), 88u);
        fx_close(&x);
    }
    agx_gg_set(AGX_GG_DEFAULT);
}

/* ---- GG6F (GG6SPEC 8): GS / HS / DS / SO state, the support gate, split-mode recording ---- */
static fx *g_gg6f_fx;
static agx_d11_res *gg6f_heap_alloc(agx_d11_ctx *c, uint64_t bytes)
{
    (void)c;
    return mkres(g_gg6f_fx, 1, 1, 0, bytes);
}

static void gg6f_gs(fx *x, agx_d11_sobj *o)
{
    static const uint8_t code[16] = {'D', 'X', 'B', 'C'};
    agx_dxbc_sig_entry in[2], out[3];
    agx_dxbc_sigs sg;
    uint32_t i;

    memset(in, 0, sizeof in);
    memset(out, 0, sizeof out);
    for (i = 0; i < 2; i++) in[i].reg = i;
    for (i = 0; i < 3; i++) out[i].reg = i;
    memset(&sg, 0, sizeof sg);
    sg.in = in; sg.nin = 2; sg.out = out; sg.nout = 3;
    CHECK_EQ(agx_d11_stage_create(x->s, AGX_D11_OK_GS, code, sizeof code, &sg, NULL, o), 0);
}

TEST(gg6f_stage_objects_and_so_binds)
{
    fx x;
    agx_d11_sobj gs, hs;
    agx_d11_res *so = NULL;
    uint32_t off = 0;

    fx_open(&x);
    gg6f_gs(&x, &gs);
    CHECK_EQ(gs.kind, AGX_D11_OK_GS);
    CHECK_EQ(gs.u.stage->nin, 2);
    CHECK_EQ(gs.u.stage->dxbc_bytes, 16);
    CHECK_EQ(agx_d11_stage_create(x.s, AGX_D11_OK_HS, NULL, 0, NULL, NULL, &hs), AGX_FRONT_E_ARG);   /* no code and no SO declaration */
    agx_d11_set_shader(x.c, AGX_D11_S_GS, &gs);
    CHECK(x.c->st.gs == (agx_d11_obj *)&gs);
    CHECK(x.c->st.vs == NULL);
    so = mkres(&x, 1, 1, 0, 4096);
    agx_d11_set_so(x.c, 1, &so, &off);
    CHECK_EQ(so->nbind[AGX_D11_BC_SO], 1);
    agx_d11_set_so(x.c, 0, NULL, NULL);
    CHECK_EQ(so->nbind[AGX_D11_BC_SO], 0);
    {
        agx_d11_res *cb = mkres(&x, 1, 1, 0, 256);
        uint32_t f16 = 0, n16 = 16;

        agx_d11_set_cbs(x.c, AGX_D11_S_GS, 0, 1, &cb, &f16, &n16);
        CHECK_EQ(cb->nbind[AGX_D11_BC_CB_GS], 1);
        CHECK_EQ(cb->nbind[AGX_D11_BC_CB_VS + 2], 0);
        agx_d11_res_ident_changed(x.c, cb);
        CHECK(x.c->st.cb_dirty[AGX_D11_S_GS] & 1u);
    }
    agx_d11_set_shader(x.c, AGX_D11_S_GS, NULL);
    CHECK_EQ(agx_d11_obj_destroy(x.c, &gs), 0);
    CHECK_EQ(gs.magic, 0);
    fx_close(&x);
}

TEST(gg6f_skip_reasons)
{
    fx x;
    agx_d11_sobj gs;
    agx_d11_res *ds;
    agx_d11_view *dsv;

    fx_open(&x);
    agx_gg_set(AGX_GG_DEFAULT);
    fx_bind_basic(&x, 8, 8);
    gg6f_gs(&x, &gs);
    agx_d11_set_shader(x.c, AGX_D11_S_GS, &gs);
    CHECK(agx_d11_prerast_bound(x.c));
    agx_d11_draw(x.c, 3, 1, 0, 0);
    CHECK_STR(x.c->prerast_why, "geometry shader: no input primitive / output topology / maxvertexcount declaration");   /* GG6G reads the declarations; this GS has none */
    ds = mkres(&x, 8, 8, 40u, 256);
    dsv = mkview(ds, AGX_D11_VK_DSV);
    agx_d11_set_rts(x.c, 1, (agx_d11_view *const *)&x.c->st.rtv[0], dsv);
    agx_gg_set(AGX_GG_DEFAULT);
    agx_d11_set_shader(x.c, AGX_D11_S_GS, NULL);
    agx_d11_obj_destroy(x.c, &gs);
    fx_close(&x);
}

TEST(gg6f_split_order_and_transient_state_restored)
{
    fx x;
    agx_d11_sobj gs;
    agx_d11_state *st;
    agx_d11_res *vb, *ib, *t;
    uint32_t stride = 32, off = 0, lid, i, ndisp = 0, nimm = 0;

    fx_open(&x);
    g_gg6f_fx = &x;
    agx_gg_set(AGX_GG_DEFAULT);
    st = &x.c->st;
    fx_bind_basic(&x, 8, 8);
    vb = mkres(&x, 1, 1, 0, 4096);
    ib = mkres(&x, 1, 1, 0, 256);
    agx_d11_set_il(x.c, &x.il);
    agx_d11_set_vbs(x.c, 0, 1, &vb, &stride, &off);
    agx_d11_set_ib(x.c, ib, 42u, 0);
    agx_d11_set_topology(x.c, 1);
    /* GG6S: a GS-with-SO object whose code is the VS: OUTPUT register 1 (xyzw) to SO slot 0, stride 16, rasterised stream 0 */
    {
        static const uint32_t code[4] = {0x00010050u, 4u};        /* vs_5_0 token stream: the object's code is a VS */
        agx_d11_so_decl so;
        agx_prerast_so_in e = {0, 0, 1, 0xf};
        agx_dxbc_sig_entry out[2];
        agx_dxbc_sigs sg;
        const char *why;
        uint32_t o0 = 0;

        CHECK_EQ(agx_prerast_so_parse(&e, 1, NULL, 0, 0, &so, &why), 0);
        memset(out, 0, sizeof out);
        out[0].system_value = 1;
        out[1].reg = 1;
        memset(&sg, 0, sizeof sg);
        sg.out = out; sg.nout = 2;
        CHECK_EQ(agx_d11_stage_create(x.s, AGX_D11_OK_GS, code, sizeof code, &sg, &so, &gs), 0);
        agx_d11_set_shader(x.c, AGX_D11_S_GS, &gs);
        t = mkres(&x, 1, 1, 0, 4096);
        t->bind = 0x10u;                                          /* D3D10_DDI_BIND_STREAM_OUTPUT */
        t->width = 4096;
        agx_d11_set_so(x.c, 1, &t, &o0);
    }
    x.c->prerast_pso[AGX_PRK_VS_CS] = 900;                         /* the fixed VS_CS pipeline (no compiler in the host tests) */
    x.c->prh_alloc = gg6f_heap_alloc;                              /* the test's allocator (the default one is agx_d11_prh_alloc_default) */
    agx_d11_draw(x.c, 5, 1, 0, 0);
    CHECK(x.c->prh_res != NULL);
    CHECK_EQ(t->so_filled, 80);
    lid = x.c->list_id;
    agx_d11_draw_indexed(x.c, 5, 2, 1, 3, 0);
    CHECK_EQ(x.c->prerast_draws, 2);
    CHECK_EQ(x.c->prh.size, AGX_PR_HEAP_MIN);
    CHECK(x.c->prh.used > 0);
    CHECK(x.c->list_id > lid);                                  /* the compute list was closed before the render list */
    CHECK_EQ(x.c->kind, AGX_D11_KIND_RENDER);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW_INDEXED), 1);    /* the app's draw (VS + SO keeps the app's VS) */
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DISPATCH), 0);
    CHECK(st->vb[0].res == vb && st->ib.res == ib && st->topology == 1);
    CHECK(st->gs == (agx_d11_obj *)&gs);
    /* 5 + 10 points written: filled size 240, statistics 15 / 15 */
    CHECK_EQ(t->so_filled, 240);
    CHECK_EQ(x.c->so_written[0], 15);
    CHECK_EQ(x.c->so_needed[0], 15);
    /* append (offset -1): the next draw continues at 240; 241 more points fit in 4096 bytes: 300 overflow */
    {
        uint32_t app = 0xffffffffu;

        agx_d3d11_query qs, qo;
        uint64_t sd[2] = {0, 0};
        uint32_t ov = 0;

        agx_d11_set_so(x.c, 1, &t, &app);
        CHECK_EQ(t->so_filled, 240);
        agx_d3d11_query_init(&qs, 6u);                            /* GG6SPEC 4.3: SO_STATISTICS and SO_OVERFLOW_PREDICATE around the overflowing draw */
        agx_d3d11_query_init(&qo, 7u);
        agx_d11_query_begin(x.c, &qs);
        agx_d11_query_begin(x.c, &qo);
        agx_d11_draw(x.c, 300, 1, 0, 0);
        agx_d11_query_end(x.c, &qs);
        agx_d11_query_end(x.c, &qo);
        CHECK_EQ(agx_d11_query_get(x.c, &qs, sd, sizeof sd, 0), 0);
        CHECK_EQ(sd[0], 241);                                     /* NumPrimitivesWritten */
        CHECK_EQ(sd[1], 300);                                     /* PrimitivesStorageNeeded */
        CHECK_EQ(agx_d11_query_get(x.c, &qo, &ov, sizeof ov, 0), 0);
        CHECK_EQ(ov, 1);
        CHECK_EQ(t->so_filled, 4096);
        CHECK_EQ(x.c->so_written[0], 15 + 241);
        CHECK_EQ(x.c->so_needed[0], 315);
        CHECK_EQ(x.c->so_overflow[0], 1);
    }
    for (i = 0; i < x.c->list.cl.count; i++) {
        ndisp += x.c->list.cl.ops[i].kind == AGX_OP_DISPATCH;
        nimm += x.c->list.cl.ops[i].kind == AGX_OP_WRITE_IMM;
    }
    CHECK_EQ(ndisp, 0);                                            /* the last op of the open list is the app's draw (split: compute lists were flushed) */
    (void)nimm;
    /* DrawAuto with the SO buffer as vertex buffer 0 (stride 16, offset 32): (4096 - 32) / 16 vertices */
    agx_d11_set_so(x.c, 0, NULL, NULL);
    agx_d11_set_shader(x.c, AGX_D11_S_GS, NULL);
    {
        uint32_t s16 = 16, o32 = 32;
        unsigned nd = count_ops(&x.c->list, AGX_OP_DRAW);

        agx_d11_set_vbs(x.c, 0, 1, &t, &s16, &o32);
        agx_d11_draw_auto(x.c);
        if (count_ops(&x.c->list, AGX_OP_DRAW) == nd + 1)
            for (i = x.c->list.cl.count; i-- > 0;)
                if (x.c->list.cl.ops[i].kind == AGX_OP_DRAW) {
                    CHECK_EQ(x.c->list.cl.ops[i].u.draw.vertex_count, (4096u - 32u) / 16u);
                    break;
                }
        agx_d11_set_vbs(x.c, 0, 1, &vb, &stride, &off);
        nd = count_ops(&x.c->list, AGX_OP_DRAW);
        agx_d11_draw_auto(x.c);                                    /* not an SO buffer: nothing */
        CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW), nd);
    }
    agx_gg_set(AGX_GG_DEFAULT);
    agx_d11_obj_destroy(x.c, &gs);
    fx_close(&x);
}

/* GG6G2: a heap with a CPU view (an identity of kind SUB over test memory): the CPU readback of pre_gs's result block */
static agx_d11_res *gg6g2_heap_alloc(agx_d11_ctx *c, uint64_t bytes)
{
    agx_d11_res *r = mkres(g_gg6f_fx, 1, 1, 0, bytes);

    (void)c;
    r->cur->kind = AGX_D11_ID_SUB;
    r->cur->cpu = (uint8_t *)pool_add(calloc(1, (size_t)bytes));
    return r;
}

/* GG6G: a 4-stream point GS (Wine so_statistics_query's shape) with SO into 4 buffers and no rasterised stream: static counts give the filled sizes / SO statistics on the CPU and the
 * chain vs_cs -> gs_cs; data-dependent counts add gs_count -> prefix_sum -> pre_gs; a rasterised stream needs the passthrough objects (open) */
TEST(gg6g_gs_four_streams_so)
{
    static const uint32_t code[] = {0x00020050u, 22u, 0x0100085du, 0x0300008fu, 0x00110000u, 0u, 0x0100085cu, 0x0300008fu, 0x00110000u, 1u, 0x0100085cu,
                                    0x0300008fu, 0x00110000u, 2u, 0x0100085cu, 0x0300008fu, 0x00110000u, 3u, 0x0100085cu, 0x0200005eu, 32u, 0x0100003eu};
    fx x;
    agx_d11_sobj gs;
    agx_d11_stage *g;
    agx_d11_res *vb, *t[4];
    agx_d11_so_decl so;
    agx_prerast_so_in e[4];
    agx_dxbc_sig_entry in1[1], out[4];
    agx_dxbc_sigs sg;
    const uint32_t strides[4] = {16, 16, 16, 16}, o0[4] = {0, 0, 0, 0};
    uint32_t stride = 16, off = 0, i;
    const char *why;

    fx_open(&x);
    g_gg6f_fx = &x;
    agx_gg_set(AGX_GG_DEFAULT);
    fx_bind_basic(&x, 8, 8);
    vb = mkres(&x, 1, 1, 0, 4096);
    agx_d11_set_il(x.c, &x.il);
    agx_d11_set_vbs(x.c, 0, 1, &vb, &stride, &off);
    agx_d11_set_topology(x.c, 1);
    for (i = 0; i < 4; i++) {
        e[i].stream = i; e[i].slot = i; e[i].reg = i; e[i].mask = 0xf;
        t[i] = mkres(&x, 1, 1, 0, 256);
        t[i]->bind = 0x10u;
        t[i]->width = i == 3 ? 64u : 256u;
    }
    CHECK_EQ(agx_prerast_so_parse(e, 4, strides, 4, AGX_D11_SO_NO_RAST, &so, &why), 0);
    memset(in1, 0, sizeof in1);
    memset(out, 0, sizeof out);
    for (i = 0; i < 4; i++) { out[i].reg = i; out[i].stream = i; }
    memset(&sg, 0, sizeof sg);
    sg.in = in1; sg.nin = 1; sg.out = out; sg.nout = 4;
    CHECK_EQ(agx_d11_stage_create(x.s, AGX_D11_OK_GS, code, sizeof code, &sg, &so, &gs), 0);
    g = gs.u.stage;
    g->gs_props = 1; g->gs_static[0] = 1; g->gs_static[1] = 2; g->gs_static[2] = 1; g->gs_static[3] = 0;
    agx_d11_set_shader(x.c, AGX_D11_S_GS, &gs);
    agx_d11_set_so(x.c, 4, t, o0);
    x.c->prh_alloc = gg6g2_heap_alloc;
    x.c->prerast_pso[AGX_PRK_VS_CS] = 900;
    x.c->prerast_pso[AGX_PRK_GS_CS] = 901;
    agx_d11_draw(x.c, 10, 1, 0, 0);
    CHECK_EQ(x.c->prerast_draws, 1);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW), 0);           /* no rasterised stream */
    CHECK_EQ(t[0]->so_filled, 160); CHECK_EQ(t[1]->so_filled, 256); CHECK_EQ(t[2]->so_filled, 160); CHECK_EQ(t[3]->so_filled, 0);
    CHECK_EQ(x.c->so_written[1], 16); CHECK_EQ(x.c->so_needed[1], 20); CHECK_EQ(x.c->so_overflow[1], 1);
    CHECK_EQ(x.c->so_written[0], 10); CHECK_EQ(x.c->so_overflow[0], 0);
    /* data-dependent counts: the GPU chain; the count kernel goes through rtc (GG6G2: no compiler in this test) */
    g->gs_props = 0;
    agx_d11_draw(x.c, 10, 1, 0, 0);
    CHECK_STR(x.c->prerast_why, "compute shaders need the runtime compiler (shader mode compile) (the geometry shader as a compute kernel)");
    x.c->prerast_pso[AGX_PRK_GS_COUNT] = 902; x.c->prerast_pso[AGX_PRK_PREFIX_SUM] = 903; x.c->prerast_pso[AGX_PRK_PRE_GS] = 904;
    agx_d11_set_so(x.c, 4, t, o0);                            /* offsets 0 again: filled0 = 0 */
    agx_d11_draw(x.c, 10, 1, 0, 0);
    CHECK_EQ(x.c->prerast_draws, 2);
    CHECK_EQ(t[1]->so_filled, 0);                             /* GG6G2: pending until the list completed */
    CHECK_EQ(x.c->nso_pend, 1);
    {   /* what pre_gs writes (generated 7 / 24 / 0 / 9, written 7 / 16 / 0 / 4, overflow, bytes per buffer), read back at the next reader (here a query End) */
        static const uint32_t r[16] = {7, 24, 0, 9, 7, 16, 0, 4, 0, 1, 0, 1, 112, 256, 0, 64};
        uint64_t w1 = x.c->so_written[1], n3 = x.c->so_needed[3];

        memcpy(x.c->prh_res->cur->cpu + x.c->so_pend[0].off, r, sizeof r);
        agx_d11_so_resolve(x.c, 1);
        CHECK_EQ(x.c->nso_pend, 0);
        CHECK_EQ(t[0]->so_filled, 112); CHECK_EQ(t[1]->so_filled, 256); CHECK_EQ(t[2]->so_filled, 0); CHECK_EQ(t[3]->so_filled, 64);
        CHECK_EQ(x.c->so_written[1], w1 + 16); CHECK_EQ(x.c->so_needed[3], n3 + 9);
    }
    /* the draw topology must give the GS's input primitive */
    agx_d11_set_topology(x.c, 4);
    agx_d11_draw(x.c, 9, 1, 0, 0);
    CHECK_STR(x.c->prerast_why, "geometry shader: the draw topology does not give the shader's input primitive (D3D11 leaves the draw undefined)");
    /* a rasterised stream: the final draw over the GS records with the passthrough objects (GG6G2: made by the context; their PSO needs the compiler, absent here) and the app's state back */
    agx_d11_set_topology(x.c, 1);
    g->so.rast_stream = 0;
    {
        agx_d11_obj *vs0 = x.c->st.vs, *il0 = x.c->st.il;

        agx_d11_draw(x.c, 10, 1, 0, 0);
        CHECK(x.c->prerast_ptvs[5] != NULL && x.c->prerast_ptil[5] != NULL);   /* records of 1 + 4 cells */
        CHECK_EQ(x.c->prerast_ptvs[5]->u.sh.fs.ptvs_nout, 5);
        CHECK_EQ(x.c->prerast_ptil[5]->u.il.n, 5);
        CHECK_EQ(x.c->prerast_ptil[5]->u.il.el[4].offset, 64);
        CHECK(x.c->st.vs == vs0 && x.c->st.il == il0 && x.c->st.topology == 1 && x.c->st.vb[0].res == vb);
    }
    agx_gg_set(AGX_GG_DEFAULT);
    agx_d11_obj_destroy(x.c, &gs);
    fx_close(&x);
}

/* ---- GG6T2: the two-chain tessellation draw (VS + HS + DS [+ GS + SO]) on the state level, with fixed pipelines (no compiler in the host tests) ---- */
static uint32_t g_ts_tot[2];                     /* what chain 1's prefix_sum would leave in the last patch's count words: indices, points */
static uint64_t g_ts_cnt_off;
static agx_d11_res *gg6t2_heap_alloc(agx_d11_ctx *c, uint64_t bytes)
{
    agx_d11_res *r = gg6g2_heap_alloc(c, bytes);

    memcpy(r->cur->cpu + g_ts_cnt_off, g_ts_tot, sizeof g_ts_tot);   /* the first draw takes the heap from offset 0 */
    return r;
}

/* the value of the last CPU write at va in the open list (0xdeadbeef: none) */
static uint32_t wimm_at(const agx_flist *l, uint64_t va)
{
    uint32_t i, k, v = 0xdeadbeefu;

    for (i = 0; i < l->cl.count; i++)
        if (l->cl.ops[i].kind == AGX_OP_WRITE_IMM)
            for (k = 0; k < l->cl.ops[i].u.wimm.n; k++)
                if (l->cl.ops[i].u.wimm.va[k] == va)
                    v = l->cl.ops[i].u.wimm.value[k];
    return v;
}

typedef struct gg6t2_fx { fx x; agx_d11_sobj hs, ds, gs; agx_d11_res *t; } gg6t2_fx;

/* Wine test_quad_tessellation's objects: HS / DS on SV_Position (register 0), a gs_4_0 triangle -> triangle strip GS (maxvertexcount 3) with SO of o0 into slot 0 (stride 16).  The fixed
 * HS properties: quad domain, integer, triangle_ccw, 4 output control points of 2 cells, no patch constants (stride 32 + 16 * 4 * 2) */
static void gg6t2_open(gg6t2_fx *f, int with_gs, uint32_t rast)
{
    static const uint32_t hs_tok[2] = {0x00030050u, 2u}, ds_tok[2] = {0x00040050u, 2u};
    static const uint32_t gs_tok[] = {0x00020040u, 7u, 0x0100185du, 0x0100285cu, 0x0200005eu, 3u, 0x0100003eu};
    agx_dxbc_sig_entry pos[1];
    agx_dxbc_sigs sg;
    agx_prerast_so_in e = {0, 0, 0, 0xf};
    agx_d11_so_decl so;
    const char *why;
    uint32_t stride = 16, off = 0, o0 = 0;
    agx_d11_res *vb;
    static const unsigned hts[8] = {1, 2, 0, 1, 4, 2, 0, 160};
    agx_prerast_in in;
    agx_prerast_plan p;

    memset(f, 0, sizeof *f);
    fx_open(&f->x);
    g_gg6f_fx = &f->x;
    agx_gg_set(AGX_GG_DEFAULT);
    fx_bind_basic(&f->x, 8, 8);
    vb = mkres(&f->x, 1, 1, 0, 4096);
    agx_d11_set_il(f->x.c, &f->x.il);
    agx_d11_set_vbs(f->x.c, 0, 1, &vb, &stride, &off);
    agx_d11_set_topology(f->x.c, 36);                            /* 4-control-point patch list */
    memset(pos, 0, sizeof pos);
    pos[0].system_value = 1;
    memset(&sg, 0, sizeof sg);
    sg.in = pos; sg.nin = 1; sg.out = pos; sg.nout = 1;
    CHECK_EQ(agx_d11_stage_create(f->x.s, AGX_D11_OK_HS, hs_tok, sizeof hs_tok, &sg, NULL, &f->hs), 0);
    CHECK_EQ(agx_d11_stage_create(f->x.s, AGX_D11_OK_DS, ds_tok, sizeof ds_tok, &sg, NULL, &f->ds), 0);
    agx_d11_set_shader(f->x.c, AGX_D11_S_HS, &f->hs);
    agx_d11_set_shader(f->x.c, AGX_D11_S_DS, &f->ds);
    f->x.c->prerast_pso[AGX_PRK_VS_CS] = 900;
    f->x.c->prerast_pso[AGX_PRK_HS_CS] = 910;
    f->x.c->prerast_pso[AGX_PRK_DS_CS] = 911;
    f->x.c->prerast_pso[AGX_PRK_PREFIX_SUM] = 903;
    f->x.c->tess_pso[2] = 912; f->x.c->tess_pso[3] = 913; f->x.c->tess_pso[6] = 914;   /* quad count / emit / emit indices (GEO2) */
    memcpy(f->x.c->prerast_ts[0], hts, sizeof hts);
    f->x.c->prh_alloc = gg6t2_heap_alloc;
    memset(&in, 0, sizeof in);
    in.shape = with_gs ? AGX_PR_VS_TESS_GS : AGX_PR_VS_TESS;
    in.topology = 36; in.index_bytes = 4; in.count = 4; in.instances = 1; in.vs_nout = 2; in.ds_nout = 2; in.hs_ncp_out = 4; in.hs_stride = 160; in.ts_domain = 1;
    if (with_gs) {
        CHECK_EQ(agx_prerast_so_parse(&e, 1, &stride, 1, rast, &so, &why), 0);
        CHECK_EQ(agx_d11_stage_create(f->x.s, AGX_D11_OK_GS, gs_tok, sizeof gs_tok, &sg, &so, &f->gs), 0);
        f->gs.u.stage->gs_props = 1;
        f->gs.u.stage->gs_static[0] = 1;                         /* one triangle per GS thread */
        agx_d11_set_shader(f->x.c, AGX_D11_S_GS, &f->gs);
        f->t = mkres(&f->x, 1, 1, 0, 1024);
        f->t->bind = 0x10u;
        f->t->width = 1024;
        agx_d11_set_so(f->x.c, 1, &f->t, &o0);
        f->x.c->prerast_pso[AGX_PRK_GS_CS] = 901;
        in.gs_nout = 2; in.gs_maxvert = 3; in.gs_instances = 1; in.gs_out_topo = 3; in.gs_nrs = 1; in.so = 1;
    }
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    g_ts_cnt_off = p.counts_off;
    g_ts_tot[0] = 6; g_ts_tot[1] = 4;                            /* factors 1: two triangles over the 4 corners */
}

static void gg6t2_close(gg6t2_fx *f)
{
    agx_gg_set(AGX_GG_DEFAULT);
    agx_d11_set_so(f->x.c, 0, NULL, NULL);
    agx_d11_set_shader(f->x.c, AGX_D11_S_GS, NULL);
    agx_d11_set_shader(f->x.c, AGX_D11_S_HS, NULL);
    agx_d11_set_shader(f->x.c, AGX_D11_S_DS, NULL);
    if (f->gs.magic)
        agx_d11_obj_destroy(f->x.c, &f->gs);
    agx_d11_obj_destroy(f->x.c, &f->hs);
    agx_d11_obj_destroy(f->x.c, &f->ds);
    fx_close(&f->x);
}

/* VS + HS + DS: chain 1 is flushed and waited, the totals are read through the heap's CPU view, chain 2 + the final draw over the DS records follow; the app's state is back after the draw */
/* HSSPLIT: with the bit the hull shader of the draw runs as 4 control-point launches + the patch-constant launch */
TEST(hssplit_hull_shader_runs_as_five_launches)
{
    gg6t2_fx f;

    gg6t2_open(&f, 0, 0);
    agx_d11_draw(f.x.c, 4, 1, 0, 0);
    CHECK_EQ(f.x.c->ts_hs_launches, 1);                          /* the bit clear: one HS launch as before */
    agx_gg_set(AGX_GG_DEFAULT | AGX_GG_HSSPLIT);
    agx_d11_draw(f.x.c, 4, 1, 0, 0);
    CHECK_EQ(f.x.c->ts_hs_launches, 1 + 5);                      /* ncp_out (4) control-point launches + the patch-constant launch */
    CHECK_EQ(f.x.c->ts_hs_invocations, 2);                       /* the patches through the HS are still counted once per draw */
    agx_d11_draw(f.x.c, 4, 1, 0, 0);
    CHECK_EQ(f.x.c->ts_hs_launches, 1 + 10);
    gg6t2_close(&f);
}

/* TSTEX: the DS_CS launch of a draw carries the stage's SRV textures in table 1 and its samplers in table 3; the bit clear leaves both tables as before */
TEST(tstex_domain_shader_launch_has_texture_and_sampler_tables)
{
    gg6t2_fx f;
    agx_d11_res *tex;
    agx_d11_view *srv, *vv[1];
    agx_sampler_desc sd;
    agx_d11_sobj smp, *sp[1];
    const agx_cd_args *ca;

    gg6t2_open(&f, 0, 0);
    tex = mkres(&f.x, 8, 8, DXGI_RGBA8, 256);
    srv = mkview(tex, AGX_D11_VK_SRV);
    vv[0] = srv;
    agx_d11_set_srvs(f.x.c, AGX_D11_S_DS, 0, 1, vv);
    memset(&sd, 0, sizeof sd);
    sd.filter = 0x15; sd.addr_u = sd.addr_v = sd.addr_w = 1; sd.max_lod = 9.0f; sd.max_anisotropy = 1; sd.compare_func = 8;
    CHECK_EQ(agx_d11_sampler_create(f.x.s, &sd, &smp), 0);
    sp[0] = &smp;
    agx_d11_set_samplers(f.x.c, AGX_D11_S_DS, 0, 1, sp);
    ca = &f.x.c->list.cd_args;
    agx_d11_draw(f.x.c, 4, 1, 0, 0);                             /* the bit clear: nothing of the stage's textures reaches a table */
    CHECK(ca->a[1].d[0].kind != AGX_CD_D_TEXTURE);
    CHECK(ca->a[3].d[0].kind != AGX_CD_D_SAMPLER);
    agx_gg_set(AGX_GG_DEFAULT | AGX_GG_TSTEX);
    g_ts_tot[0] = 6; g_ts_tot[1] = 4;
    agx_d11_draw(f.x.c, 4, 1, 0, 0);
    CHECK_EQ(ca->a[1].d[0].kind, AGX_CD_D_TEXTURE);              /* t0 of the DS */
    CHECK_EQ(ca->a[1].d[0].cls, 0);
    CHECK_EQ(ca->a[1].d[0].tx.w, 8);
    CHECK_EQ(ca->a[3].d[0].kind, AGX_CD_D_SAMPLER);              /* s0 of the DS */
    CHECK_EQ(ca->a[3].d[0].cls, 3);
    CHECK_EQ(ca->a[3].d[1].kind, 0);                             /* s1: not bound */
    agx_d11_set_samplers(f.x.c, AGX_D11_S_DS, 0, 1, (agx_d11_sobj *const[1]){NULL});
    agx_d11_obj_destroy(f.x.c, &smp);
    gg6t2_close(&f);
}

TEST(gg6t2_two_chain_tessellation_draw)
{
    gg6t2_fx f;
    uint32_t lid;

    gg6t2_open(&f, 0, 0);
    lid = f.x.c->list_id;
    agx_d11_draw(f.x.c, 4, 1, 0, 0);
    CHECK(f.x.c->list_id > lid);                                 /* chain 1 went out before the totals were read */
    CHECK_EQ(f.x.c->ts_hs_invocations, 1);
    CHECK_EQ(f.x.c->ts_ds_invocations, 4);
    CHECK(f.x.c->prerast_ptvs[2] != NULL);                       /* the passthrough objects over 2-cell DS records (their PSO needs the compiler: no final draw op here) */
    CHECK(f.x.c->st.topology == 36 && f.x.c->st.hs == (agx_d11_obj *)&f.hs && f.x.c->st.ds == (agx_d11_obj *)&f.ds && f.x.c->st.vs == (agx_d11_obj *)&f.x.vs);
    /* every patch culled (totals 0): no chain 2, no final draw, counted as drawn */
    g_ts_tot[0] = g_ts_tot[1] = 0;
    memcpy(f.x.c->prh_res->cur->cpu + g_ts_cnt_off, g_ts_tot, sizeof g_ts_tot);
    agx_d11_draw(f.x.c, 4, 1, 0, 0);
    CHECK_EQ(f.x.c->ts_hs_invocations, 2);
    CHECK_EQ(f.x.c->ts_ds_invocations, 4);
    /* deferred contexts: the UMD reports no driver command lists (THREADING caps 0), so the runtime replays a deferred context's commands on the immediate context and the
     * flush + wait between the chains happens there (D3D11 emulated command lists) */
    {
        uint32_t th = 0xffffffffu;
        int known = 0;

        CHECK_EQ(agx_d3d11_caps(AGX_D3D11_CAPS_THREADING, &th, sizeof th, &known), 0);
        CHECK(known);
        CHECK_EQ(th, 0);                                         /* DriverConcurrentCreates 0, DriverCommandLists 0 */
    }
    gg6t2_close(&f);
}

/* VS + HS + DS + GS + SO (Wine quad_tessellation): ds_cs one thread per index (AGX3C_DS_P_IB), the GS chain in chain 2 over the DS records as a triangle list, static SO on the CPU */
TEST(gg6t2_domain_shader_into_a_geometry_shader_with_stream_output)
{
    gg6t2_fx f;
    agx_prerast_in in;
    agx_prerast_plan p;
    uint32_t ds_po, gs_po;
    uint64_t va;
    const agx_flist *l;

    /* rasterised stream 0: the final draw over the GS records (passthrough of 2 cells), the SO of 2 triangles */
    gg6t2_open(&f, 1, 0);
    agx_d11_draw(f.x.c, 4, 1, 0, 0);
    CHECK_STR(f.x.c->prerast_why ? f.x.c->prerast_why : "", "");
    CHECK_EQ(f.x.c->prerast_draws, 1);
    CHECK_EQ(f.t->so_filled, 2 * 3 * 16);
    CHECK_EQ(f.x.c->so_written[0], 2);
    CHECK_EQ(f.x.c->so_needed[0], 2);
    CHECK(f.x.c->prerast_ptvs[2] != NULL);
    CHECK(f.x.c->st.gs == (agx_d11_obj *)&f.gs && f.x.c->st.topology == 36);
    gg6t2_close(&f);

    /* no rasterised stream: chain 2 stays in the open compute list (no final draw); its parameter words (the fixed pipelines are not compiled kernels, so the front records no dispatch) */
    gg6t2_open(&f, 1, AGX_D11_SO_NO_RAST);
    agx_d11_draw(f.x.c, 4, 1, 0, 0);
    CHECK_EQ(f.t->so_filled, 96);
    l = &f.x.c->list;
    memset(&in, 0, sizeof in);
    in.shape = AGX_PR_VS_TESS_GS; in.topology = 36; in.index_bytes = 4; in.count = 4; in.instances = 1; in.vs_nout = 2; in.ds_nout = 2; in.hs_ncp_out = 4; in.hs_stride = 160;
    in.ts_domain = 1; in.gs_nout = 2; in.gs_maxvert = 3; in.gs_instances = 1; in.gs_out_topo = 3; in.gs_nrs = 0; in.so = 1;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(agx_prerast_tess_chain2(&p, 6, 4, 2), 0);
    va = f.x.c->prh.va;                                          /* the draw's area is at heap offset 0; the second area follows it */
    ds_po = (uint32_t)p.l[6].param_off; gs_po = (uint32_t)p.l[7].param_off;   /* GEO2: quad = tess_emit + tess_emit2 before ds_cs */
    CHECK_EQ(wimm_at(l, va + ds_po), 6);                          /* AGX3C_DS_P_COUNT = indices */
    CHECK_EQ(wimm_at(l, va + ds_po + 20), (uint32_t)(p.bytes + p.ts2_ib_off - ds_po));   /* AGX3C_DS_P_IB */
    CHECK_EQ(wimm_at(l, va + ds_po + 16), (uint32_t)(p.bytes + p.ts2_ds_off - ds_po));   /* AGX3C_DS_P_OUT: one record per index */
    CHECK_EQ(wimm_at(l, va + gs_po), 2);                          /* GSCS_P_COUNT: 2 triangles */
    CHECK_EQ(wimm_at(l, va + gs_po + 8), 2);                      /* NPRIM */
    CHECK_EQ(wimm_at(l, va + gs_po + 12), 6);                     /* NVERT = indices */
    CHECK_EQ(wimm_at(l, va + gs_po + 16), (uint32_t)(p.bytes + p.ts2_ds_off - gs_po));   /* GSCS_P_VSOUT = the DS records */
    CHECK_EQ(wimm_at(l, va + gs_po + 28), (uint32_t)(p.bytes + p.ts2_gscnt_off - gs_po));
    CHECK_EQ(wimm_at(l, va + gs_po + 48), 2);                     /* the SO limit of stream 0 (static: the CPU's written count) */
    gg6t2_close(&f);

    /* a code-less SO object after the DS: skipped by name */
    {
        gg6t2_fx g;
        agx_d11_sobj so_obj;
        static const uint32_t vs_tok[2] = {0x00010050u, 2u};
        agx_prerast_so_in e = {0, 0, 1, 0xf};
        agx_d11_so_decl so;
        const char *why;

        gg6t2_open(&g, 0, 0);
        CHECK_EQ(agx_prerast_so_parse(&e, 1, NULL, 0, 0, &so, &why), 0);
        CHECK_EQ(agx_d11_stage_create(g.x.s, AGX_D11_OK_GS, vs_tok, sizeof vs_tok, NULL, &so, &so_obj), 0);
        agx_d11_set_shader(g.x.c, AGX_D11_S_GS, &so_obj);
        agx_d11_draw(g.x.c, 4, 1, 0, 0);
        CHECK_STR(g.x.c->prerast_why, "a domain shader feeding stream output without a geometry shader (GG6X)");
        agx_d11_set_shader(g.x.c, AGX_D11_S_GS, NULL);
        agx_d11_obj_destroy(g.x.c, &so_obj);
        gg6t2_close(&g);
    }
}

/* LEDGER1.md (P190: test_depth_bias 1248 draw.nops): PSSetShader(NULL) with the back buffer and a DSV bound.  Bit clear: a skip, the ledger names the form.  AGX_GG_LEDGER1: the draw asks for
 * the depth-only pipeline (no pixel shader, no render target, the DSV's format: the ZONLY class; the host has no compiler, so it is refused here with that key).  A pixel shader again: the
 * colour target is sent again although OMSetRenderTargets did not change. */
/* GG6FIX: Wine test_index_buffer_offset's gs_4_0 token stream (SHDR of the container): no dcl_stream, o0 = SV_Position, o1 */
static const uint32_t gg6fix_gs40[] = {0x00020040u, 0x00000025u, 0x05000061u, 0x002010f2u, 0x00000001u, 0x00000000u, 0x00000001u, 0x0400005fu, 0x002010f2u, 0x00000001u,
                                       0x00000001u, 0x0100085du, 0x0100085cu, 0x04000067u, 0x001020f2u, 0x00000000u, 0x00000001u, 0x03000065u, 0x001020f2u, 0x00000001u,
                                       0x0200005eu, 0x00000001u, 0x06000036u, 0x001020f2u, 0x00000000u, 0x00201e46u, 0x00000000u, 0x00000000u, 0x06000036u, 0x001020f2u,
                                       0x00000001u, 0x00201e46u, 0x00000000u, 0x00000001u, 0x01000013u, 0x01000009u, 0x0100003eu};

/* P191: CreateGeometryShaderWithStreamOutput arrives without an output signature and dxilconv crashed on the SM4 GS; the signature is read from the declarations */
TEST(gg6fix_gs_output_signature_from_the_declarations)
{
    /* gs_5_0: dcl_stream m1, dcl_output_siv o0.xyzw position, dcl_output o2.xy, dcl_output_siv o3.x primitive_id, ret */
    static const uint32_t sm5[] = {0x00020050u, 17u, 0x0300008fu, 0x00110000u, 1u, 0x04000067u, 0x001020f2u, 0u, 1u, 0x03000065u, 0x00102032u, 2u,
                                   0x04000067u, 0x00102012u, 3u, 7u, 0x0100003eu};
    static const uint32_t vs[] = {0x00010040u, 3u, 0x0100003eu};
    static const uint32_t bad[] = {0x00020040u, 8u, 0x09000065u, 0x001020f2u};
    agx_dxbc_sig_entry e[8];

    CHECK_EQ(agx_dxbc_gs_out_sig(gg6fix_gs40, sizeof gg6fix_gs40 / 4, e, 8), 2);
    CHECK_EQ(e[0].system_value, 1); CHECK_EQ(e[0].reg, 0); CHECK_EQ(e[0].mask, 15); CHECK_EQ(e[0].stream, 0); CHECK_EQ(e[0].component_type, 3);
    CHECK_EQ(e[1].system_value, 0); CHECK_EQ(e[1].reg, 1); CHECK_EQ(e[1].mask, 15);
    CHECK_EQ(agx_dxbc_gs_out_sig(sm5, sizeof sm5 / 4, e, 8), 3);
    CHECK_EQ(e[0].stream, 1); CHECK_EQ(e[1].reg, 2); CHECK_EQ(e[1].mask, 3); CHECK_EQ(e[1].system_value, 0);
    CHECK_EQ(e[2].reg, 3); CHECK_EQ(e[2].system_value, 7); CHECK_EQ(e[2].mask, 1); CHECK_EQ(e[2].component_type, 1);   /* SV_PrimitiveID: uint */
    CHECK_EQ(agx_dxbc_gs_out_sig(sm5, sizeof sm5 / 4, e, 2), -1);           /* no room */
    CHECK_EQ(agx_dxbc_gs_out_sig(vs, 3, e, 8), 0);                          /* not a GS */
    CHECK_EQ(agx_dxbc_gs_out_sig(bad, 4, e, 8), -1);                        /* an instruction past the end */
}

TEST(gg6fix_gs_object_without_a_runtime_output_signature)
{
    fx x;
    agx_d11_sobj gs;
    agx_dxbc_sig_entry in[2];
    agx_dxbc_sigs sg;
    agx_d11_so_decl so;
    agx_prerast_so_in e[2] = {{0, 0, 0, 0xf}, {0, 0, 1, 0xf}};
    const uint32_t stride = 32;
    const char *why;

    fx_open(&x);
    agx_gg_set(AGX_GG_DEFAULT);
    memset(in, 0, sizeof in);
    in[0].system_value = 1; in[1].reg = 1;
    memset(&sg, 0, sizeof sg);
    sg.in = in; sg.nin = 2;                                                 /* what the runtime gives: inputs only */
    CHECK_EQ(agx_prerast_so_parse(e, 2, &stride, 1, AGX_D11_SO_NO_RAST, &so, &why), 0);
    CHECK_EQ(agx_d11_stage_create(x.s, AGX_D11_OK_GS, gg6fix_gs40, sizeof gg6fix_gs40, &sg, &so, &gs), 0);
    CHECK_EQ(gs.u.stage->nout, 2);
    CHECK_EQ(gs.u.stage->out[0].system_value, 1);
    CHECK_EQ(gs.u.stage->out[1].reg, 1);
    CHECK_EQ(gs.u.stage->nin, 2);
    agx_d11_obj_destroy(x.c, &gs);
    agx_gg_set(AGX_GG_DEFAULT);
    fx_close(&x);
}

/* CRASH193: Wine test_stream_output_resume. GSSetShader(NULL) with a stream-output target still bound is a plain draw (it dereferenced the NULL GS in vscs_key: c0000005 on package 193) */
TEST(crash193_so_target_bound_without_a_gs_is_a_plain_draw)
{
    fx x;
    agx_d11_res *t1, *t2;
    uint32_t o0 = 0, ops;

    fx_open(&x);
    agx_skip_reset();
    fx_bind_basic(&x, 8, 8);
    agx_gg_set(AGX_GG_DEFAULT);
    t1 = mkres(&x, 1, 1, 0, 1024); t1->bind = 0x10u; t1->width = 1024;
    t2 = mkres(&x, 1, 1, 0, 1024); t2->bind = 0x10u; t2->width = 1024;
    agx_d11_set_so(x.c, 1, &t2, &o0);
    agx_d11_set_so(x.c, 1, &t1, &o0);                    /* the second target replaces the first: it is released by the application */
    CHECK(!agx_d11_prerast_bound(x.c));
    agx_d11_draw(x.c, 3, 1, 0, 0);
    ops = (uint32_t)count_ops(&x.c->list, AGX_OP_DRAW);
    CHECK_EQ(ops, 1u);
    CHECK_EQ(x.c->prerast_skipped, 0);
    agx_d11_set_so(x.c, 1, NULL, &o0);                   /* SOSetTargets(1, {NULL}) */
    agx_d11_draw(x.c, 3, 1, 0, 0);
    CHECK_EQ((uint32_t)count_ops(&x.c->list, AGX_OP_DRAW), 2u);
    agx_gg_set(AGX_GG_DEFAULT);
    fx_close(&x);
}

/* CRASH193: Wine test_clear_state / device_context_state / quad_tessellation / clip_distance crashed at CreateHullShader (run = 0 checks): dxilconv's ConvertInDriver needs the patch-constant signature of a
 * hull shader, the DDI path did not pass it on.  The conversion decision is host-testable; the DDI plumbing (pPatchConstantSignature -> agx_dxbc_sigs.pc) is read in code */
TEST(crash193_hull_shader_conversion_needs_a_patch_constant_signature)
{
    agx_dxbc_sig_entry pc[2];
    agx_dxbc_sigs sg;

    memset(pc, 0, sizeof pc);
    memset(&sg, 0, sizeof sg);
    CHECK(!agx_d11_stage_convertible(AGX_D11_OK_HS, NULL));
    CHECK(!agx_d11_stage_convertible(AGX_D11_OK_HS, &sg));                  /* none given: not converted (skip by name at the draw), no dxilconv call */
    sg.pc = pc;
    CHECK(!agx_d11_stage_convertible(AGX_D11_OK_HS, &sg));                  /* pointer without entries */
    sg.npc = 2;
    CHECK(agx_d11_stage_convertible(AGX_D11_OK_HS, &sg));
    sg.pc = NULL;
    CHECK(!agx_d11_stage_convertible(AGX_D11_OK_HS, &sg));
    memset(&sg, 0, sizeof sg);
    CHECK(agx_d11_stage_convertible(AGX_D11_OK_DS, &sg));                   /* a domain shader may use no patch constants */
    CHECK(agx_d11_stage_convertible(AGX_D11_OK_GS, &sg));
}

/* the same tests' state traffic: every stage's bind points, HS / DS / GS included, set and cleared with the full slot counts of ClearState (128 SRVs, 15 samplers, 14 CBs), then the draw */
TEST(crash193_every_stage_state_set_and_cleared_with_hs_ds_gs_bound)
{
    fx x;
    agx_d11_sobj gs, hs, ds;
    agx_d11_view *srv[128];
    agx_d11_sobj *smp[16];
    agx_d11_res *cb[14];
    uint32_t stage, i;

    fx_open(&x);
    agx_gg_set(AGX_GG_DEFAULT);
    fx_bind_basic(&x, 8, 8);
    gg6f_gs(&x, &gs);
    gg6f_gs(&x, &hs);
    gg6f_gs(&x, &ds);
    hs.kind = AGX_D11_OK_HS;
    ds.kind = AGX_D11_OK_DS;
    for (i = 0; i < 128; i++) srv[i] = i < 4 ? mkview(mkres(&x, 4, 4, 28u, 64), AGX_D11_VK_SRV) : NULL;
    for (i = 0; i < 16; i++) smp[i] = NULL;
    for (i = 0; i < 14; i++) cb[i] = i < 2 ? mkres(&x, 1, 1, 0, 256) : NULL;
    agx_d11_set_shader(x.c, AGX_D11_S_GS, &gs);
    agx_d11_set_shader(x.c, AGX_D11_S_HS, &hs);
    agx_d11_set_shader(x.c, AGX_D11_S_DS, &ds);
    for (stage = 0; stage < 6u; stage++) {
        agx_d11_set_srvs(x.c, stage, 0, 128, srv);
        agx_d11_set_samplers(x.c, stage, 0, 16, smp);
        agx_d11_set_cbs(x.c, stage, 0, 14, cb, NULL, NULL);
    }
    agx_d11_draw(x.c, 3, 1, 0, 0);                                           /* HS without DS pairing etc.: a skip by name, never a crash */
    for (stage = 0; stage < 6u; stage++) {
        for (i = 0; i < 128; i++) srv[i] = NULL;
        for (i = 0; i < 14; i++) cb[i] = NULL;
        agx_d11_set_srvs(x.c, stage, 0, 128, srv);
        agx_d11_set_samplers(x.c, stage, 0, 16, smp);
        agx_d11_set_cbs(x.c, stage, 0, 14, cb, NULL, NULL);
    }
    agx_d11_set_shader(x.c, AGX_D11_S_GS, NULL);
    agx_d11_set_shader(x.c, AGX_D11_S_HS, NULL);
    agx_d11_set_shader(x.c, AGX_D11_S_DS, NULL);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    CHECK_EQ((uint32_t)count_ops(&x.c->list, AGX_OP_DRAW), 1u);              /* the second draw is a plain VS + PS draw */
    agx_gg_set(AGX_GG_DEFAULT);
    agx_d11_obj_destroy(x.c, &gs);
    agx_d11_obj_destroy(x.c, &hs);
    agx_d11_obj_destroy(x.c, &ds);
    fx_close(&x);
}

/* LEDGER1.md: P190's flush.list_refused_front (2481) counted every executed list; only a list the front drops counts, with the form it failed on (here generator v0's first reason:
 * the host front has no generator v1) */
TEST(ledger1_only_a_dropped_list_counts_as_refused_by_the_front_with_its_form)
{
    fx x;
    char b[1024];

    fx_open(&x);
    agx_skip_reset();
    agx_flist_barrier(&x.c->list, 0, 0, 0);                 /* a list the front runs (nothing to draw) */
    CHECK(x.c->list.cl.count > 0);
    agx_d11_flush(x.c, AGX_D11_FR_FLUSH);
    agx_skip_format(b, sizeof b, 1);
    CHECK(strstr(b, "flush.list_refused_front") == NULL);
    fx_bind_basic(&x, 8, 8);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW), 1);
    agx_d11_flush(x.c, AGX_D11_FR_FLUSH);
    agx_skip_format(b, sizeof b, 1);
    CHECK(strstr(b, " flush.list_refused_front:v0_render_target_8x8_layout_0=1") != NULL);
    agx_skip_reset();
    fx_close(&x);
}

/* GENMIPS3: Wine's test_generate_mips flow on the UMD side, over a real RTVIEW allocation (not a hand-made identity): UpdateSubresource of the base level and the zeros of the level below, GenerateMips
 * (genmips_gpu), then the CopyResource to a staging texture that get_resource_readback does.  The identity must be marked GPU-written and read, the copy takes the CPU codec side (agx_d11_copy_mem),
 * and it flushes the open list and waits for its fence BEFORE it decodes the chain: the UMD side of the level-1 zeros is not the cause (GENMIPS3.md) */
TEST(genmips3_the_readback_of_a_generated_chain_flushes_and_waits_before_it_decodes)
{
    static uint32_t px[32 * 32], zero[16 * 16], got[32 * 32];
    fx x;
    agx_d11_create c;
    agx_d11_res a, st;
    agx_d11_view *v;
    agx_d11_ident *id;
    agx_d11_mapped m;
    const uint64_t was = agx_gg_bits();
    uint32_t i, lid, nmap;

    for (i = 0; i < 32 * 32; i++)
        px[i] = 0xff00ff00u ^ (i & 1u ? 0xffu : 0u);
    agx_gg_set(AGX_GG_DEFAULT);
    {
        agx_rtc_prog p;
        char why[200];
        const uint32_t code[2] = { 0x0000000e, 0 };

        fx_open(&x);
        memset(&p, 0, sizeof p);
        p.code = (uint8_t *)code; p.code_size = 4; p.local[0] = p.local[1] = 8; p.local[2] = 1; p.nbuf = 4; p.tex_pairs = 3;
        p.nbindings = 3;
        p.binding[0].cls = 3; p.binding[0].slot = 0;
        p.binding[1].cls = 4; p.binding[1].slot = 1;
        p.binding[2].cls = 2; p.binding[2].slot = 3;
        CHECK_EQ(agx_cfront_pso_add(agx_front_cfront(x.f), 7, &p, why, sizeof why), 0);
    }
    memset(&c, 0, sizeof c);
    c.dim = AGX_D11_DIM_TEX2D; c.usage = AGX_D11_USAGE_DEFAULT; c.bind = AGX_D11_BIND_RT | AGX_D11_BIND_SRV; c.width = c.height = 32; c.depth = 1; c.mips = 6; c.array = 1; c.samples = 1;
    c.dxgi_format = DXGI_RGBA8; c.rt_resource = (void *)(uintptr_t)0x2000;
    x.d11.log = cap_log;
    CHECK_EQ(agx_d11_res_create(&x.d11, &a, &c), 0);
    id = a.cur;
    CHECK_EQ(id->rtview, 1);
    CHECK_EQ(id->l3d, 1);
    CHECK_EQ(agx_d11_update(&x.d11, &a, 0, NULL, px, 128, 4096, 0), 0);
    CHECK_EQ(agx_d11_update(&x.d11, &a, 1, NULL, zero, 64, 1024, 0), 0);
    v = mkview(&a, AGX_D11_VK_SRV);
    v->d.nmips = 6;
    agx_d11_genmips_set_pso(x.c, 7);
    lid = x.c->list_id;
    CHECK_EQ(agx_d11_genmips(x.c, v), 0);
    CHECK_EQ(agx_cl_dispatch_count(&x.c->list.cl), 5u);
    CHECK_EQ(id->use_list, lid);                                    /* in the open list ... */
    CHECK((id->use_bits & AGX_D11_U_GW) != 0);                      /* ... written by the GPU (a draw's mark) ... */
    CHECK((id->use_bits & AGX_D11_U_GR) != 0);                      /* ... and read */
    c.usage = AGX_D11_USAGE_STAGING; c.bind = 0; c.cpu_access = 0x20000;
    CHECK_EQ(agx_d11_res_create(&x.d11, &st, &c), 0);
    CHECK(agx_d11_res_cpuside(&a));                                 /* the chain is a CPU-side (codec) source: the copy is agx_d11_copy_mem */
    CHECK(agx_d11_res_cpuside(&st));
    nmap = x.c->flush_count[AGX_D11_FR_MAP];
    CHECK_EQ(agx_d11_copy_mem(&x.d11, &st, 0, 0, 0, 0, &a, 0, NULL, 1), 1);
    CHECK_EQ(x.c->flush_count[AGX_D11_FR_MAP], nmap + 1u);          /* the copy flushed the list with the dispatches ... */
    CHECK(x.c->list_id > lid);
    CHECK(id->busy_fence != 0);                                     /* ... stamped the chain with the submission's fence ... */
    CHECK(id->wfence != 0);                                         /* ... as written by the GPU ... */
    CHECK(agx_d11_fence_done(&x.d11, id->busy_fence));              /* ... and had waited for it before the codec read the levels */
    CHECK_EQ(agx_d11_map(&x.d11, &st, 0, 1, 0, &m), 0);
    memcpy(got, m.data, sizeof got);
    CHECK_EQ(got[0], px[0]);                                        /* level 0 read back through the codec after the wait */
    CHECK_EQ(got[33], px[33]);
    CHECK(strstr(g_log, "genmips raw (recorded): identity") != NULL);       /* the GENMIPS3 raw dump: once before the GPU runs, once after the wait */
    CHECK(strstr(g_log, "genmips raw (after): identity") != NULL);
    CHECK(strstr(g_log, " level 1 ") != NULL);
    agx_d11_unmap(&x.d11, &st, 0);
    agx_d11_res_destroy(&x.d11, &st);
    agx_d11_res_destroy(&x.d11, &a);
    fx_close(&x);
    agx_gg_set(was);
}

/* OCCL32 (OCCL.md): P200 hardware: the slot of 100 draws of 2^26 samples read 0x90000000 (the count's low 32 bits) while the estimate is 0x190000000; the test of Wine accepts 0x190000000 (or the
 * all-ones answer) only.  With the bit the answer is the largest value <= the estimate with the slot's low 32 bits; without it the slot value as before.  Pure function and the query answer */
TEST(occl32_unwrap_pure)
{
    CHECK_EQ(agx_d11_occl_unwrap(0x90000000ull, 0x190000000ull), 0x190000000ull);
    CHECK_EQ(agx_d11_occl_unwrap(0x90000000ull, 0x90000000ull), 0x90000000ull);
    CHECK_EQ(agx_d11_occl_unwrap(0x90000000ull, 0x18fffffffull), 0x90000000ull);          /* the estimate is below the next wrap */
    CHECK_EQ(agx_d11_occl_unwrap(0x90000000ull, 0x290000005ull), 0x290000000ull);          /* two wraps */
    CHECK_EQ(agx_d11_occl_unwrap(0x1ull, 0x5ull), 0x1ull);                                   /* a plain small count */
    CHECK_EQ(agx_d11_occl_unwrap(0x100000010ull, 0x100000020ull), 0x100000010ull);       /* a hardware value with a high dword stays */
    CHECK_EQ(agx_d11_occl_unwrap(0x50ull, 0x10ull), 0x50ull);                                /* above the estimate stays */
}

/* PREDIC (MISC.md): SetPredication reads the predicate query and sets pred_skip when the result differs from the predicate value; NULL clears; a non-predicate query leaves the commands running */
TEST(predic_set_predication_resolves_an_occlusion_predicate)
{
    fx x;
    agx_d3d11_query q, ev;
    uint64_t hwv;
    void *cpu = NULL;

    agx_gg_set(AGX_GG_D202);
    fx_open(&x);
    fx_bind_basic(&x, 16, 16);
    agx_d11_set_topology(x.c, 5);
    agx_d3d11_query_init(&q, AGX_D3D11_Q_OCCLUSIONPREDICATE);
    agx_d11_query_begin(x.c, &q);
    agx_d11_draw(x.c, 4, 1, 0, 0);
    agx_d11_query_end(x.c, &q);
    agx_d11_flush(x.c, AGX_D11_FR_QUERY);
    CHECK(q.occl_slot1 != 0);
    hwv = 5;                                                      /* the hardware sum of the slot: samples passed */
    CHECK_EQ(agx_kmt_lock(x.k, &x.c->occl_res->cur->alloc, &cpu), AGX_KMT_OK);
    if (cpu) {
        memcpy(cpu, &hwv, 8);
        agx_kmt_unlock(x.k, &x.c->occl_res->cur->alloc);
    }
    agx_d11_set_predication(x.c, &q, 0);                          /* result TRUE != value FALSE: commands run (SetPredication(p, FALSE) draws what is visible) */
    CHECK_EQ(x.c->pred_skip, 0u);
    agx_d11_set_predication(x.c, &q, 1);                          /* result TRUE == value: commands are skipped */
    CHECK_EQ(x.c->pred_skip, 1u);
    hwv = 0;                                                      /* a hardware zero is a zero (the CPU estimate of the draw is not 0 and must not be taken) */
    CHECK_EQ(agx_kmt_lock(x.k, &x.c->occl_res->cur->alloc, &cpu), AGX_KMT_OK);
    if (cpu) {
        memcpy(cpu, &hwv, 8);
        agx_kmt_unlock(x.k, &x.c->occl_res->cur->alloc);
    }
    agx_d11_set_predication(x.c, &q, 0);                          /* result FALSE == value FALSE: skipped */
    CHECK_EQ(x.c->pred_skip, 1u);
    agx_d11_set_predication(x.c, &q, 1);
    CHECK_EQ(x.c->pred_skip, 0u);
    agx_d11_set_predication(x.c, NULL, 1);
    CHECK_EQ(x.c->pred_skip, 0u);
    agx_d3d11_query_init(&ev, AGX_D3D11_Q_EVENT);
    agx_d11_query_end(x.c, &ev);
    agx_d11_set_predication(x.c, &ev, 0);                         /* not a predicate query */
    CHECK_EQ(x.c->pred_skip, 0u);
    agx_d3d11_query_init(&q, AGX_D3D11_Q_OCCLUSIONPREDICATE);
    agx_d11_set_predication(x.c, &q, 0);                          /* never ended: reads FALSE (WARP), so value FALSE skips and TRUE draws */
    CHECK_EQ(x.c->pred_skip, 1u);
    agx_d11_set_predication(x.c, &q, 1);
    CHECK_EQ(x.c->pred_skip, 0u);
    fx_close(&x);
    agx_gg_set(AGX_GG_DEFAULT);
}

TEST(occl32_query_answer_follows_the_bit)
{
    fx x;
    agx_d3d11_query a;
    uint64_t v, hw = 0x90000000ull;
    void *cpu = NULL;

    agx_gg_set(AGX_GG_D202);
    fx_open(&x);
    fx_bind_basic(&x, 16, 16);
    agx_d11_set_topology(x.c, 5);
    agx_d3d11_query_init(&a, AGX_D3D11_Q_OCCLUSION);
    agx_d11_query_begin(x.c, &a);
    agx_d11_draw(x.c, 4, 1, 0, 0);
    agx_d11_query_end(x.c, &a);
    a.stats[0] = 0x190000000ull;                                    /* what 100 draws of 8192 x 8192 estimate */
    agx_d11_flush(x.c, AGX_D11_FR_QUERY);
    CHECK_EQ(agx_kmt_lock(x.k, &x.c->occl_res->cur->alloc, &cpu), AGX_KMT_OK);
    if (cpu) {
        memcpy(cpu, &hw, 8);
        agx_kmt_unlock(x.k, &x.c->occl_res->cur->alloc);
    }
    CHECK_EQ(agx_d11_query_get(x.c, &a, &v, 8, 0), 0);
    CHECK_EQ(v, 0x190000000ull);                                    /* GEO3: OCCL32 is unconditional code since its retirement */
    fx_close(&x);
    agx_gg_set(AGX_GG_DEFAULT);
}

/* G7IMPLA2 (G8, G7DECA 6): two occlusion queries on two slots of one pass: every counted draw is recorded under its query's slot (Begin gives the next slot of the one visibility buffer), the draw
 * outside both queries counts into none; the scene of the pass carries one buffer VA and the per-draw slots (the generator turns them into query_index per draw FR record, test_gg4u).  The hardware
 * sum of a slot (the fake KMT runs no GPU: written into the buffer here) answers the query; a slot that reads 0 answers the estimate; the bit clear keeps the old answer and records no slot */
TEST(g7impla2_two_occlusion_queries_in_one_pass_count_into_their_own_slots)
{
    fx x;
    agx_d3d11_query a, b;
    agx_scene *sc = (agx_scene *)calloc(1, sizeof *sc);
    char why[200];
    uint64_t v, hw[2] = { 4096u, 2048u };
    unsigned i, nsets = 0;
    const agx_op *ops;

    agx_gg_set(AGX_GG_DEFAULT);
    fx_open(&x);
    fx_bind_basic(&x, 16, 16);
    agx_d11_set_topology(x.c, 5);
    agx_d3d11_query_init(&a, AGX_D3D11_Q_OCCLUSION);
    agx_d3d11_query_init(&b, AGX_D3D11_Q_OCCLUSION);
    agx_d11_query_begin(x.c, &a);
    agx_d11_draw(x.c, 4, 1, 0, 0);                                  /* slot 0 */
    agx_d11_query_end(x.c, &a);
    agx_d11_draw(x.c, 4, 1, 0, 0);                                  /* none */
    agx_d11_query_begin(x.c, &b);
    agx_d11_draw(x.c, 4, 1, 0, 0);                                  /* slot 1 */
    agx_d11_draw(x.c, 4, 1, 0, 0);
    agx_d11_query_end(x.c, &b);
    CHECK_EQ(a.occl_slot1, 1u);
    CHECK_EQ(b.occl_slot1, 2u);
    ops = x.c->list.cl.ops;
    {
        static const uint32_t want[3] = { 1u, 0u, 2u };

        for (i = 0; i < x.c->list.cl.count; i++)
            if (ops[i].kind == AGX_OP_SET_OCCL) {
                CHECK(nsets < 3);
                if (nsets < 3)
                    CHECK_EQ(ops[i].u.occl.slot1, want[nsets]);
                nsets++;
            }
        CHECK_EQ(nsets, 3u);
    }
    CHECK(sc != NULL);
    if (sc) {
        CHECK_EQ(agx_front_scene(x.f, &x.c->list, 0, sc, why, sizeof why), 0);
        CHECK_EQ(sc->ndraws, 4u);
        CHECK(sc->vis_va != 0);
        CHECK(sc->draws[0].vis && sc->draws[0].vis_slot == 0);
        CHECK(!sc->draws[1].vis);
        CHECK(sc->draws[2].vis && sc->draws[2].vis_slot == 1);
        CHECK(sc->draws[3].vis && sc->draws[3].vis_slot == 1);
    }
    agx_d11_flush(x.c, AGX_D11_FR_QUERY);
    CHECK_EQ(agx_d11_query_get(x.c, &a, &v, 8, 0), 0);
    CHECK_EQ(v, a.stats[0]);                                        /* the slot reads 0 here: the estimate */
    {
        void *cpu = NULL;

        CHECK_EQ(agx_kmt_lock(x.k, &x.c->occl_res->cur->alloc, &cpu), AGX_KMT_OK);
        if (cpu) {                                                  /* the hardware sums of slots 0 and 1 (g7_q_occl_slots: 4096 / 2048, stride 8) */
            memcpy(cpu, &hw[0], 8);
            memcpy((uint8_t *)cpu + 8, &hw[1], 8);
            agx_kmt_unlock(x.k, &x.c->occl_res->cur->alloc);
        }
        CHECK_EQ(agx_d11_query_get(x.c, &a, &v, 8, 0), 0);
        CHECK_EQ(v, 4096u);
        CHECK_EQ(agx_d11_query_get(x.c, &b, &v, 8, 0), 0);
        CHECK_EQ(v, 2048u);
    }
    free(sc);
    fx_close(&x);
    agx_gg_set(AGX_GG_DEFAULT);
}
