// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The shared DWM-like call trace (D3D11-UMD-NOTES.md section 4, row T3): bind the frame state once, then 20 textured quads with a constant buffer per quad updated through Map DISCARD
 * (a rename of the buffer's identity), then Present (a flush).  T3's half: the op stream the state path produces and the submit count.  The clear, the dirty-rect copy and the Present itself
 * are T2 / T4 entries: the trace marks where they go (TRACE-T2 lines) and the tracker stand-in (d11_t3_stubs.c) closes the list at Present. */
#include "d11_t3_fx.h"

#define NQUAD 20

TEST(dwm_like_frame_op_stream_and_submit_count)
{
    fx x;
    agx_d11_view *rtv, *srv, *vv[1];
    agx_d11_res *vb, *cb, *tex, *rs[1];
    agx_d11_ident *ring[NQUAD];
    uint32_t stride = 32, off = 0, z = 0;
    agx_d11_sstats st0, st;
    unsigned q, draws_before, cbv_before;
    agx_d11_sobj il, bs;
    agx_front_elem el[2];
    agx_d11_blend_desc bd;
    static const float bf[4] = { 0, 0, 0, 0 };

    fx_open(&x);
    rtv = fx_bind_basic(&x, 1920, 1080);
    (void)rtv;
    memset(el, 0, sizeof el);
    el[0].format = DXGI_R32G32F; el[0].offset = 0; el[0].input_register = 0;
    el[1].format = DXGI_R32G32F; el[1].offset = 8; el[1].input_register = 1;
    CHECK_EQ(agx_d11_il_create(x.s, el, 2, &il), 0);
    agx_d11_set_il(x.c, &il);
    memset(&bd, 0, sizeof bd);
    bd.rt[0].enable = 1; bd.rt[0].src = 2; bd.rt[0].dst = 5; bd.rt[0].op = 1; bd.rt[0].src_alpha = 2; bd.rt[0].dst_alpha = 5; bd.rt[0].op_alpha = 1; bd.rt[0].write_mask = 0xf;
    CHECK_EQ(agx_d11_blend_create(x.s, &bd, &bs), 0);
    agx_d11_set_blend(x.c, &bs, bf, 0xffffffffu);
    vb = mkres(&x, 1, 1, 0, 4096);
    cb = mkres(&x, 1, 1, 0, 256);
    tex = mkres(&x, 256, 256, DXGI_BGRA8, 256 * 256 * 4);
    srv = mkview(tex, AGX_D11_VK_SRV);
    for (q = 0; q < NQUAD; q++) {                                      /* the ring Map DISCARD walks: one identity per quad */
        ring[q] = (agx_d11_ident *)pool_add(calloc(1, sizeof **ring));
        *ring[q] = *cb->cur;
        ring[q]->id = x.d11.ident_counter++;
        ring[q]->va = cb->cur->va + 0x1000u * (q + 1u);
    }
    rs[0] = vb;
    agx_d11_set_vbs(x.c, 0, 1, rs, &stride, &off);
    vv[0] = srv;
    agx_d11_set_srvs(x.c, AGX_D11_S_PS, 0, 1, vv);
    rs[0] = cb;
    agx_d11_set_cbs(x.c, AGX_D11_S_VS, 0, 1, rs, &z, &z);
    /* TRACE-T2: ClearRenderTargetView(rtv) goes here */
    agx_d11_sdev_stats(x.s, &st0);
    draws_before = count_ops(&x.c->list, AGX_OP_DRAW);
    cbv_before = count_ops(&x.c->list, AGX_OP_SET_CBV);
    for (q = 0; q < NQUAD; q++) {
        cb->cur = ring[q];                                             /* Map(DISCARD) + Unmap: a new identity ... */
        agx_d11_res_ident_changed(x.c, cb);                            /* ... and the binding follows it (N1.4) */
        agx_d11_draw(x.c, 6, 1, 0, 0);
    }
    agx_d11_sdev_stats(x.s, &st);
    CHECK_EQ(st.pso_created, 1);                                       /* one pipeline for the whole frame */
    CHECK_EQ(st.pso_created - st0.pso_created, 1);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW) - draws_before, NQUAD);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_CBV) - cbv_before, NQUAD);   /* a CBV per quad, each at the quad's own identity */
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_SRV), 1);                /* the texture is bound once */
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_PIPELINE), 1);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_VERTEX_BUFFER), 1);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_VIEWPORT), 1);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_BLEND_FACTOR), 1);
    /* the last CBV names the last identity's address */
    {
        unsigned i, last = 0;

        for (i = 0; i < x.c->list.cl.count; i++)
            if (x.c->list.cl.ops[i].kind == AGX_OP_SET_CBV)
                last = i;
        CHECK_EQ(x.c->list.cl.ops[last].u.cbv.gpu_va, ring[NQUAD - 1]->va);
    }
    CHECK_EQ(x.c->flush_total, 0);                                      /* draws never flush by themselves */
    /* TRACE-T2: CopyResource(dirty rect) here; TRACE-T4: Present -> flush */
    agx_d11_flush(x.c, AGX_D11_FR_PRESENT);
    CHECK_EQ(x.c->flush_total, 1);                                      /* one submission per frame */
    /* the next frame re-sends everything once (a flush starts a list that knows no state) and then repeats the same shape */
    cb->cur = ring[0];
    agx_d11_res_ident_changed(x.c, cb);
    agx_d11_draw(x.c, 6, 1, 0, 0);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_PIPELINE), 1);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_SRV), 1);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_SET_CBV), 1);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW), 1);
    agx_d11_sdev_stats(x.s, &st);
    CHECK_EQ(st.pso_created, 1);                                       /* the PSO cache survives the flush */
    fx_close(&x);
}
