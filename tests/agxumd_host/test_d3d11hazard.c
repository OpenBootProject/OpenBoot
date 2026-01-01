// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of the immediate context of the native D3D11 UMD (D3D11-UMD-NOTES.md N2.2, N2.3, N2.5; T2): the hazard tracker H1-H7, flush and the list-to-fence map, copies through the
 * tracker, queries on the list model.  The context runs over the real front and the fake kmt; ops that need no render pass (barriers, copies, stamps) stand in for GPU work, so the
 * tests need no generator data. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_d11ctx.h"
#include "agxumd_kmt_fake.h"

static char g_log[16384];

static void cap_log(const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(g_log);

    va_start(ap, fmt);
    vsnprintf(g_log + n, sizeof g_log - n - 2, fmt, ap);
    va_end(ap);
    strcat(g_log, "\n");
}

/* the identity layer (agxumd_d11res.c, T1) is not part of this group: a flush drains an empty retire FIFO */

typedef struct env {
    agx_kmt *k;
    agx_d3d11_dev *dev;
    agx_front *front;
    agx_d11_dev d11;
    agx_d11_ctx ctx;
    uint32_t next_id;
} env;

static void env_open(env *e)
{
    agx_d3d11_dev_config cfg;
    agx_front_config fc;

    memset(e, 0, sizeof *e);
    g_log[0] = 0;
    e->k = agx_kmt_fake_open();
    memset(&cfg, 0, sizeof cfg);
    cfg.kmt = e->k;
    cfg.own_kmt = 1;
    cfg.log = cap_log;
    cfg.interface_version = AGX_D3D11_IFACE_2_7;
    e->dev = agx_d3d11_dev_create(&cfg, 0x1234);
    CHECK(e->dev != NULL);
    memset(&fc, 0, sizeof fc);
    e->front = agx_front_create(e->k, &fc);
    CHECK(e->front != NULL);
    e->d11.dev = e->dev;
    e->d11.front = e->front;
    e->d11.k = e->k;
    e->d11.kctx = agx_d3d11_dev_ctx(e->dev);
    e->d11.ident_counter = 1;
    CHECK_EQ(agx_d11_ctx_init(&e->ctx, e->dev, &e->d11, e->front, cap_log), 0);
    e->next_id = 100;
}

static void env_close(env *e)
{
    agx_d11_ctx_fini(&e->ctx);
    agx_front_destroy(e->front);
    agx_d3d11_dev_destroy(e->dev);
}

static void mk_ident(env *e, agx_d11_ident *id)
{
    memset(id, 0, sizeof *id);
    id->id = e->next_id++;
    id->kind = AGX_D11_ID_OWN;
    id->size = 4096;
}

/* one op that stands for recorded work: a barrier (any list takes it, no render pass) */
static void rec(env *e)
{
    agx_flist_barrier(&e->ctx.list, 0xfffffff0u, 0, 0);
    agx_d11_op_recorded(&e->ctx, 0);
}

/* a GPU op on id: kind RENDER, touch, record */
static void gpu_op(env *e, agx_d11_ident *id, uint32_t access)
{
    agx_d11_set_kind(&e->ctx, AGX_D11_KIND_RENDER);
    agx_d11_touch(&e->ctx, id, access);
    rec(e);
}

/* a submission on the device context: raises the fence mark by one, so the next flush stamps a fresh fence */
static uint64_t bump(env *e)
{
    uint8_t blob[16] = { 1 };
    agx_kmt_submit_args s = { 0x300000000ull, 256, blob, sizeof blob };

    CHECK_EQ(agx_d3d11_dev_submit(e->dev, &s), 0);
    return agx_d3d11_dev_fence_mark(e->dev);
}

static uint32_t count_ops(const agx_flist *l, int kind, uint32_t resource_id)
{
    uint32_t n = 0, i;

    for (i = 0; i < l->cl.count; i++)
        if ((int)l->cl.ops[i].kind == kind && (kind != AGX_OP_BARRIER || l->cl.ops[i].u.barrier.resource_id == resource_id))
            n++;
    return n;
}

static void fill_tex(agx_d11_ident *t, uint32_t layout)
{
    t->width = t->height = 4;
    t->dxgi_format = 87;                 /* B8G8R8A8_UNORM */
    t->pitch = 16;
    t->layout = layout;
    t->mips = 1;
}

/* N2.7 1 (H2) */
TEST(upload_after_draw_that_samples_it_flushes_first)
{
    env e;
    agx_d11_ident t;

    env_open(&e);
    mk_ident(&e, &t);
    gpu_op(&e, &t, AGX_D11_A_GR);                         /* a draw that samples T */
    CHECK_EQ(e.ctx.list_id, 1);
    agx_d11_touch(&e.ctx, &t, AGX_D11_A_PRE_W);           /* UpdateSubresource(T) on path C */
    CHECK_EQ(e.ctx.flush_count[AGX_D11_FR_H2], 1);
    CHECK_EQ(e.ctx.list_id, 2);                           /* the draw's list is a list of its own */
    CHECK(t.busy_fence == agx_d3d11_dev_fence_mark(e.dev));
    CHECK_EQ(t.use_list, 2);
    CHECK((t.use_bits & AGX_D11_U_PRE) != 0 && (t.use_bits & AGX_D11_U_GR) == 0);
    env_close(&e);
}

/* N2.7 2 (H2 negative) */
TEST(upload_into_unrelated_texture_no_flush)
{
    env e;
    agx_d11_ident t, u;

    env_open(&e);
    mk_ident(&e, &t);
    mk_ident(&e, &u);
    gpu_op(&e, &t, AGX_D11_A_GR);
    agx_d11_touch(&e.ctx, &u, AGX_D11_A_PRE_W);
    rec(&e);
    agx_d11_touch(&e.ctx, &u, AGX_D11_A_PRE_W);           /* PRE ops among themselves keep list order */
    CHECK_EQ(e.ctx.flush_total, 0);
    CHECK_EQ(e.ctx.list_id, 1);
    env_close(&e);
}

/* N2.7 3 (H1): the copy source is compressed, so the copy is POST; a draw that samples its destination afterwards must flush first */
TEST(post_copy_then_draw_sampling_dst_flushes)
{
    env e;
    agx_d11_ident rt, tex;

    env_open(&e);
    mk_ident(&e, &rt);
    mk_ident(&e, &tex);
    fill_tex(&rt, AGX_LAYOUT_COMPRESSED);
    fill_tex(&tex, AGX_LAYOUT_LINEAR);
    CHECK_EQ(agx_d11_copy(&e.ctx, &tex, &rt, NULL), 0);
    CHECK((rt.use_bits & AGX_D11_U_POST_R) != 0 && (tex.use_bits & AGX_D11_U_POST_W) != 0);
    CHECK_EQ(e.ctx.flush_total, 0);
    agx_d11_set_kind(&e.ctx, AGX_D11_KIND_RENDER);
    agx_d11_touch(&e.ctx, &tex, AGX_D11_A_GR);            /* the draw */
    CHECK_EQ(e.ctx.flush_count[AGX_D11_FR_H1], 1);
    CHECK_EQ(e.ctx.list_id, 2);
    env_close(&e);
}

/* N2.7 4 (H1b) */
TEST(post_copy_then_write_to_src_flushes)
{
    env e;
    agx_d11_ident rt, tex;

    env_open(&e);
    mk_ident(&e, &rt);
    mk_ident(&e, &tex);
    fill_tex(&rt, AGX_LAYOUT_COMPRESSED);
    fill_tex(&tex, AGX_LAYOUT_LINEAR);
    CHECK_EQ(agx_d11_copy(&e.ctx, &tex, &rt, NULL), 0);
    agx_d11_set_kind(&e.ctx, AGX_D11_KIND_RENDER);
    agx_d11_touch(&e.ctx, &rt, AGX_D11_A_GW);             /* the next frame renders into the source */
    CHECK_EQ(e.ctx.flush_count[AGX_D11_FR_H1], 1);
    CHECK_EQ(e.ctx.list_id, 2);
    env_close(&e);
}

/* N2.7 5 (H3 negative): the draws came first, the POST copy runs after all passes anyway */
TEST(post_copy_after_draws_no_flush)
{
    env e;
    agx_d11_ident rt, tex;

    env_open(&e);
    mk_ident(&e, &rt);
    mk_ident(&e, &tex);
    fill_tex(&rt, AGX_LAYOUT_COMPRESSED);
    fill_tex(&tex, AGX_LAYOUT_LINEAR);
    gpu_op(&e, &rt, AGX_D11_A_GW);
    gpu_op(&e, &tex, AGX_D11_A_GR);
    CHECK_EQ(agx_d11_copy(&e.ctx, &tex, &rt, NULL), 0);
    CHECK_EQ(e.ctx.flush_total, 0);
    CHECK_EQ(e.ctx.list_id, 1);
    CHECK_EQ(count_ops(&e.ctx.list, AGX_OP_COPY_RESOURCE, 0), 1);
    env_close(&e);
}

/* a buffer copy is a PRE op: it flushes after GPU work on its source (H2), not before */
TEST(buffer_copy_is_pre_and_follows_h2)
{
    env e;
    agx_d11_ident a, b;
    agx_d11_copy_desc d;

    env_open(&e);
    mk_ident(&e, &a);
    mk_ident(&e, &b);
    memset(&d, 0, sizeof d);
    d.is_buffer = 1;
    CHECK_EQ(agx_d11_copy(&e.ctx, &b, &a, &d), 0);
    CHECK_EQ(e.ctx.flush_total, 0);
    CHECK((a.use_bits & AGX_D11_U_PRE) != 0 && (b.use_bits & AGX_D11_U_PRE) != 0);
    gpu_op(&e, &b, AGX_D11_A_GW);                         /* a draw writes b ... */
    CHECK_EQ(agx_d11_copy(&e.ctx, &a, &b, &d), 0);        /* ... and a PRE copy reads it: the copy would run before the draw */
    CHECK_EQ(e.ctx.flush_count[AGX_D11_FR_H2], 1);
    d.src_off = 5000;                                     /* past the end */
    CHECK_EQ(agx_d11_copy(&e.ctx, &a, &b, &d), -1);
    CHECK_EQ(e.ctx.copy_refused, 1);
    env_close(&e);
}

/* N2.7 6 (H4): render, compute, render = three lists */
TEST(dispatch_after_draw_flushes_and_back)
{
    env e;
    agx_d11_ident rt, uav;

    env_open(&e);
    mk_ident(&e, &rt);
    mk_ident(&e, &uav);
    gpu_op(&e, &rt, AGX_D11_A_GW);
    agx_d11_ident *u[1];
    u[0] = &uav;
    agx_d11_dispatch_prep(&e.ctx, u, 1);                  /* render -> compute */
    CHECK_EQ(e.ctx.flush_count[AGX_D11_FR_H4], 1);
    CHECK_EQ(e.ctx.kind, AGX_D11_KIND_COMPUTE);
    rec(&e);                                              /* the dispatch */
    gpu_op(&e, &rt, AGX_D11_A_GW);                        /* compute -> render */
    CHECK_EQ(e.ctx.flush_count[AGX_D11_FR_H4], 2);
    CHECK_EQ(e.ctx.list_id, 3);
    CHECK_EQ(e.ctx.flush_refused, 0);
    env_close(&e);
}

/* N2.7 7 (H6) */
TEST(two_dispatches_same_uav_get_barrier)
{
    env e;
    agx_d11_ident uav, other;
    agx_d11_ident *u[2];

    env_open(&e);
    mk_ident(&e, &uav);
    mk_ident(&e, &other);
    u[0] = &uav;
    u[1] = &other;
    agx_d11_dispatch_prep(&e.ctx, u, 1);
    rec(&e);
    CHECK_EQ(count_ops(&e.ctx.list, AGX_OP_BARRIER, uav.id), 0);     /* the first dispatch needs none */
    agx_d11_dispatch_prep(&e.ctx, u, 2);                             /* the second reads / writes what the first wrote */
    CHECK_EQ(count_ops(&e.ctx.list, AGX_OP_BARRIER, uav.id), 1);
    CHECK_EQ(count_ops(&e.ctx.list, AGX_OP_BARRIER, other.id), 0);   /* `other` was not written before */
    {
        uint32_t i;

        for (i = 0; i < e.ctx.list.cl.count; i++)
            if (e.ctx.list.cl.ops[i].kind == AGX_OP_BARRIER && e.ctx.list.cl.ops[i].u.barrier.resource_id == uav.id) {
                CHECK_EQ(e.ctx.list.cl.ops[i].u.barrier.state_before, AGX_D11_ST_UAV);
                CHECK_EQ(e.ctx.list.cl.ops[i].u.barrier.state_after, AGX_D11_ST_UAV);
            }
    }
    CHECK_EQ(e.ctx.flush_total, 0);
    env_close(&e);
}

/* N2.7 8 (H5) */
TEST(own_subresource_attachment_draw_skipped_logged_once)
{
    env e;
    agx_d11_ident rt, other;
    const agx_d11_ident *att[1];
    const char *p;

    env_open(&e);
    mk_ident(&e, &rt);
    mk_ident(&e, &other);
    att[0] = &rt;
    CHECK_EQ(agx_d11_h5_check(&e.ctx, &other, 0, att, 1), 0);
    CHECK_EQ(agx_d11_h5_check(&e.ctx, &rt, 3, att, 1), 1);
    CHECK_EQ(agx_d11_h5_check(&e.ctx, &rt, 3, att, 1), 1);
    CHECK_EQ(e.ctx.skipped_draws, 2);
    p = strstr(g_log, "d3d11 hazard H5");
    CHECK(p != NULL);
    CHECK(p && strstr(p + 1, "d3d11 hazard H5") == NULL);            /* logged once for the (identity, slot) pair */
    CHECK_EQ(agx_d11_h5_check(&e.ctx, &rt, 4, att, 1), 1);           /* another slot logs again */
    p = strstr(g_log, "d3d11 hazard H5");
    CHECK(p && strstr(p + 1, "d3d11 hazard H5") != NULL);
    env_close(&e);
}

/* N2.7 9 (U0 defect): an EVENT query over unsubmitted work must not report done */
TEST(event_query_over_open_work_not_done_until_flush)
{
    env e;
    agx_d11_ident t;
    agx_d3d11_query ev;
    uint32_t data = 0;
    uint64_t mark;

    env_open(&e);
    mk_ident(&e, &t);
    mark = bump(&e);                                       /* an earlier, submitted job */
    agx_kmt_fake_set_completed(e.k, mark);                 /* the GPU is done with everything submitted so far */
    gpu_op(&e, &t, AGX_D11_A_GW);                          /* recorded, not submitted */
    agx_d3d11_query_init(&ev, AGX_D3D11_Q_EVENT);
    agx_d11_query_end(&e.ctx, &ev);
    CHECK_EQ(ev.list_id, e.ctx.list_id);
    CHECK(agx_d3d11_dev_fence_done(e.dev, ev.mark));       /* U0's test (the last submitted fence) would say done here */
    CHECK_EQ(agx_d11_query_get(&e.ctx, &ev, &data, 4, AGX_D11_GETDATA_DO_NOT_FLUSH), 1);
    CHECK_EQ(e.ctx.list_id, 1);                            /* DO_NOT_FLUSH keeps the list open (N2.7 9b) */
    CHECK_EQ(e.ctx.flush_total, 0);
    CHECK_EQ(agx_d11_query_get(&e.ctx, &ev, &data, 4, 0), 0);        /* a plain GetData flushes (reason QUERY); the flush's fence is done */
    CHECK_EQ(data, 1);
    CHECK_EQ(e.ctx.flush_count[AGX_D11_FR_QUERY], 1);
    CHECK_EQ(e.ctx.list_id, 2);
    env_close(&e);
}

TEST(event_query_waits_for_the_flushed_lists_fence)
{
    env e;
    agx_d11_ident t;
    agx_d3d11_query ev;
    uint32_t data = 0;
    uint64_t f;

    env_open(&e);
    mk_ident(&e, &t);
    gpu_op(&e, &t, AGX_D11_A_GW);
    f = bump(&e);                                          /* the front submitted something for the list */
    agx_kmt_fake_set_completed(e.k, f - 1);
    agx_d3d11_query_init(&ev, AGX_D3D11_Q_EVENT);
    agx_d11_query_end(&e.ctx, &ev);
    CHECK_EQ(agx_d11_query_get(&e.ctx, &ev, &data, 4, 0), 1);        /* flushed, fence not complete yet: still drawing */
    CHECK_EQ(e.ctx.list_id, 2);
    CHECK_EQ(agx_d11_query_get(&e.ctx, &ev, &data, 4, 0), 1);
    CHECK_EQ(e.ctx.flush_total, 1);                                  /* no second flush */
    agx_kmt_fake_set_completed(e.k, f);
    CHECK_EQ(agx_d11_query_get(&e.ctx, &ev, &data, 4, 0), 0);
    CHECK_EQ(data, 1);
    CHECK_EQ(agx_d11_query_get(&e.ctx, &ev, &data, 2, 0), -1);       /* too small */
    env_close(&e);
}

TEST(event_query_on_an_empty_list_is_done_and_timestamp_stamps)
{
    env e;
    agx_d3d11_query ev, ts, dj;
    uint32_t data = 0;
    uint64_t t64 = 0;

    env_open(&e);
    agx_d3d11_query_init(&ev, AGX_D3D11_Q_EVENT);
    agx_d11_query_end(&e.ctx, &ev);                        /* nothing ever recorded */
    CHECK_EQ(agx_d11_query_get(&e.ctx, &ev, &data, 4, 0), 0);
    CHECK_EQ(e.ctx.flush_total, 0);
    agx_d3d11_query_init(&ts, AGX_D3D11_Q_TIMESTAMP);
    agx_d11_query_end(&e.ctx, &ts);                        /* a stamp op in the open list */
    CHECK_EQ(count_ops(&e.ctx.list, AGX_OP_QUERY_STAMP, 0), 1);
    CHECK_EQ(agx_d11_query_get(&e.ctx, &ts, &t64, 8, AGX_D11_GETDATA_DO_NOT_FLUSH), 1);
    CHECK_EQ(agx_d11_query_get(&e.ctx, &ts, &t64, 8, 0), 0);
    CHECK(t64 != 0);
    agx_d3d11_query_init(&dj, AGX_D3D11_Q_TIMESTAMPDISJOINT);
    agx_d11_query_end(&e.ctx, &dj);
    {
        uint64_t d[2] = { 0, 1 };

        CHECK_EQ(agx_d11_query_get(&e.ctx, &dj, d, 16, AGX_D11_GETDATA_DO_NOT_FLUSH), 0);
        CHECK_EQ(d[0], agx_query_ticks_per_sec());
        CHECK_EQ(d[1], 0);
    }
    env_close(&e);
}

TEST(destroy_query_with_open_stamp_flushes)
{
    env e;
    agx_d3d11_query ts;

    env_open(&e);
    agx_d3d11_query_init(&ts, AGX_D3D11_Q_TIMESTAMP);
    agx_d11_query_end(&e.ctx, &ts);
    agx_d11_query_destroy(&e.ctx, &ts);                    /* the open list points at ts.ticks */
    CHECK_EQ(e.ctx.flush_count[AGX_D11_FR_DESTROY], 1);
    agx_d11_query_destroy(&e.ctx, &ts);
    CHECK_EQ(e.ctx.flush_total, 1);
    env_close(&e);
}

/* N2.7 10 */
TEST(flush_stamps_touched_and_chunks)
{
    env e;
    agx_d11_ident r, w;
    agx_d11_chunk ch;
    uint64_t f;

    env_open(&e);
    mk_ident(&e, &r);
    mk_ident(&e, &w);
    memset(&ch, 0, sizeof ch);
    gpu_op(&e, &r, AGX_D11_A_GR);
    gpu_op(&e, &w, AGX_D11_A_GW);
    agx_d11_touch_chunk(&e.ctx, &ch);
    agx_d11_touch_chunk(&e.ctx, &ch);                      /* once per list */
    CHECK_EQ(e.ctx.ntchunks, 1);
    CHECK_EQ(e.ctx.ntouched, 2);
    f = bump(&e);
    agx_d11_flush(&e.ctx, AGX_D11_FR_FLUSH);
    CHECK_EQ(r.busy_fence, f);
    CHECK_EQ(r.wfence, 0);                                 /* a GPU read does not count as a write */
    CHECK_EQ(w.busy_fence, f);
    CHECK_EQ(w.wfence, f);
    CHECK_EQ(ch.busy_fence, f);
    CHECK_EQ(e.ctx.ntouched, 0);
    CHECK_EQ(agx_d11_fence_of_list(&e.ctx, 1), f);
    CHECK_EQ(e.d11.open_list, 2);
    agx_d11_flush(&e.ctx, AGX_D11_FR_FLUSH);               /* empty: nothing */
    CHECK_EQ(e.ctx.flush_empty, 1);
    CHECK_EQ(e.ctx.list_id, 2);
    env_close(&e);
}

TEST(list_fence_ring_older_than_64_is_conservative)
{
    env e;
    agx_d11_ident t;
    uint32_t i;

    env_open(&e);
    mk_ident(&e, &t);
    for (i = 0; i < 70; i++) {
        gpu_op(&e, &t, AGX_D11_A_GW);
        agx_d3d11_dev_set_fence_mark(e.dev, i + 1);        /* list i + 1 gets fence i + 1 (the fake kmt keeps 64 submissions only) */
        agx_d11_flush(&e.ctx, AGX_D11_FR_FLUSH);
    }
    CHECK_EQ(e.ctx.list_id, 71);
    CHECK_EQ(agx_d11_fence_of_list(&e.ctx, 70), 70);
    CHECK_EQ(agx_d11_fence_of_list(&e.ctx, 7), 7);         /* the oldest list still in the ring (7..70) */
    CHECK_EQ(agx_d11_fence_of_list(&e.ctx, 1), 7);         /* left the ring: the oldest fence of the ring, an upper bound */
    agx_kmt_fake_set_completed(e.k, 6);
    CHECK(!agx_d11_list_done(&e.ctx, 1));                  /* conservative: list 1 was long complete, the map cannot know */
    agx_kmt_fake_set_completed(e.k, 7);
    CHECK(agx_d11_list_done(&e.ctx, 1));
    CHECK(!agx_d11_list_done(&e.ctx, 71));                 /* the open list is never done */
    CHECK(agx_d11_list_done(&e.ctx, 0));
    env_close(&e);
}

/* N2.7 11 */
TEST(flush_redirties_state)
{
    env e;
    agx_d11_ident t;

    env_open(&e);
    mk_ident(&e, &t);
    e.ctx.st.dirty = 0;
    e.ctx.st.vb_dirty = 0;
    e.ctx.st.cb_dirty[1] = 0;
    e.ctx.st.srv_dirty[1][0] = 0;
    e.ctx.st.smp_dirty[1] = 0;
    e.ctx.st.uav_dirty = 0;
    gpu_op(&e, &t, AGX_D11_A_GW);
    agx_d11_flush(&e.ctx, AGX_D11_FR_FLUSH);
    CHECK_EQ(e.ctx.st.dirty, AGX_D11_D_ALL);
    CHECK(e.ctx.st.vb_dirty != 0 && e.ctx.st.cb_dirty[1] != 0 && e.ctx.st.srv_dirty[1][0] != 0 && e.ctx.st.smp_dirty[1] != 0 && e.ctx.st.uav_dirty != 0);
    env_close(&e);
}

TEST(rename_redirties_only_the_classes_that_hold_the_resource)
{
    env e;
    agx_d11_res res;

    env_open(&e);
    memset(&res, 0, sizeof res);
    e.ctx.st.dirty = 0;
    e.ctx.st.vb_dirty = 0;
    e.ctx.st.cb_dirty[1] = 0;
    res.nbind[AGX_D11_BC_CB_PS] = 1;
    e.ctx.st.cb[1][3].res = &res;                          /* T3's body marks the slots that hold the resource, not the whole class */
    agx_d11_res_ident_changed(&e.ctx, &res);
    CHECK_EQ(e.ctx.st.cb_dirty[1], 1u << 3);
    CHECK_EQ(e.ctx.st.vb_dirty, 0);
    CHECK_EQ(e.ctx.st.dirty, 0);
    res.nbind[AGX_D11_BC_RT] = 1;
    agx_d11_res_ident_changed(&e.ctx, &res);
    CHECK_EQ(e.ctx.st.dirty, AGX_D11_D_RT);
    env_close(&e);
}

TEST(threshold_flush_and_raw_hazard_counter_and_fence_flush)
{
    env e;
    uint32_t i;

    env_open(&e);
    for (i = 0; i < 8192; i++)
        rec(&e);
    CHECK_EQ(e.ctx.flush_total, 0);
    rec(&e);                                               /* the 8193rd op */
    CHECK_EQ(e.ctx.flush_count[AGX_D11_FR_THRESHOLD], 1);
    agx_d11_raw_hazard(&e.ctx);
    agx_d11_raw_hazard(&e.ctx);
    CHECK_EQ(e.ctx.raw_hazards, 2);
    CHECK_EQ(e.ctx.flush_total, 1);                        /* a no-op: nothing flushed */
    rec(&e);
    agx_d11_fence_flush(&e.ctx);
    CHECK_EQ(e.ctx.flush_count[AGX_D11_FR_FENCE], 1);
    env_close(&e);
}

/* N2.7 16 (H7) */
TEST(busy_bit1_logs_warning)
{
    env e;
    agx_d11_ctx c2;

    setenv("AGXUMD_BUSY", "3", 1);
    env_open(&e);
    CHECK(strstr(g_log, "Busy bit 1 (AsyncDeep) breaks the PRE-op order of D3D11-UMD-NOTES H7") != NULL);
    unsetenv("AGXUMD_BUSY");
    g_log[0] = 0;
    CHECK_EQ(agx_d11_ctx_init(&c2, e.dev, &e.d11, e.front, cap_log), 0);
    CHECK(strstr(g_log, "AsyncDeep") == NULL);
    agx_d11_ctx_fini(&c2);
    g_log[0] = 0;
    setenv("AGXUMD_BUSY", "1", 1);                         /* bit 0 only is the default and is fine */
    CHECK_EQ(agx_d11_ctx_init(&c2, e.dev, &e.d11, e.front, cap_log), 0);
    CHECK(strstr(g_log, "AsyncDeep") == NULL);
    agx_d11_ctx_fini(&c2);
    unsetenv("AGXUMD_BUSY");
    env_close(&e);
}

/* integration review T2-1: the kind is set AFTER the touch.  A touch that flushes (H1: the clear writes what a POST op wrote in the open list) resets the kind; the clear must still leave RENDER,
 * or a following dispatch would land in the list with the render pass. */
TEST(clear_after_flushing_touch_leaves_render_kind_and_dispatch_flushes)
{
    env e;
    agx_d11_ident t, uav, *u[1];
    agx_target tg;
    float rgba[4] = { 0, 0, 0, 0 };

    env_open(&e);
    mk_ident(&e, &t);
    mk_ident(&e, &uav);
    memset(&tg, 0, sizeof tg);
    agx_d11_touch(&e.ctx, &t, AGX_D11_A_POST_W);
    rec(&e);
    agx_d11_clear_rtv(&e.ctx, &t, &tg, rgba);
    CHECK_EQ(e.ctx.flush_count[AGX_D11_FR_H1], 1);                       /* the touch flushed */
    CHECK_EQ(e.ctx.kind, AGX_D11_KIND_RENDER);                           /* and the kind survived it */
    u[0] = &uav;
    agx_d11_dispatch_prep(&e.ctx, u, 1);
    CHECK_EQ(e.ctx.flush_count[AGX_D11_FR_H4], 1);                       /* H4 sees RENDER and flushes */
    agx_d11_touch(&e.ctx, &t, AGX_D11_A_POST_W);
    rec(&e);
    agx_d11_clear_dsv(&e.ctx, &t, &tg, 1, 1.0f, 0);
    CHECK_EQ(e.ctx.kind, AGX_D11_KIND_RENDER);
    env_close(&e);
}
