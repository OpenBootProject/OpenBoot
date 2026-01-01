// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_cmd.c - command list IR recorder and IR -> submission blob (see agxumd_cmd.h). Portable C. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agxumd_cmd.h"

static agx_op *push(agx_cl *cl, agx_op_kind kind)
{
    agx_op *o;

    if (cl->count == cl->cap) {
        uint32_t ncap = cl->cap ? cl->cap * 2 : 32;
        agx_op *n = (agx_op *)realloc(cl->ops, (size_t)ncap * sizeof *n);
        if (!n) {
            cl->error = 1;
            return NULL;
        }
        cl->ops = n;
        cl->cap = ncap;
    }
    o = &cl->ops[cl->count++];
    memset(o, 0, sizeof *o);
    o->kind = kind;
    return o;
}

static agx_pass_ex *push_pex(agx_cl *cl)
{
    if (cl->npex == cl->pexcap) {
        uint32_t ncap = cl->pexcap ? cl->pexcap * 2 : 4;
        agx_pass_ex *n = (agx_pass_ex *)realloc(cl->pex, (size_t)ncap * sizeof *n);
        if (!n) {
            cl->error = 1;
            return NULL;
        }
        cl->pex = n;
        cl->pexcap = ncap;
    }
    memset(&cl->pex[cl->npex], 0, sizeof cl->pex[0]);
    return &cl->pex[cl->npex++];
}

void agx_cl_init(agx_cl *cl)
{
    memset(cl, 0, sizeof *cl);
}

void agx_cl_reset(agx_cl *cl)
{
    agx_op *ops = cl->ops;
    uint32_t cap = cl->cap;
    agx_pass_ex *pex = cl->pex;
    uint32_t pexcap = cl->pexcap;
    agx_dispatch *disp = cl->disp;
    uint32_t dispcap = cl->dispcap;
    const int noatt_ok = cl->noatt_ok;
    const int pass_merge = cl->pass_merge;
    int (*const pso_tile_read)(void *, uint32_t) = cl->pso_tile_read;
    void *const pso_user = cl->pso_user;

    memset(cl, 0, sizeof *cl);
    cl->noatt_ok = noatt_ok;
    cl->pass_merge = pass_merge;
    cl->pso_tile_read = pso_tile_read;
    cl->pso_user = pso_user;
    cl->ops = ops;
    cl->cap = cap;
    cl->pex = pex;
    cl->pexcap = pexcap;
    cl->disp = disp;
    cl->dispcap = dispcap;
}

void agx_cl_free(agx_cl *cl)
{
    free(cl->ops);
    free(cl->pex);
    free(cl->disp);
    memset(cl, 0, sizeof *cl);
}

static int usable(agx_cl *cl)
{
    if (cl->closed)
        cl->error = 1;
    return !cl->error;
}

/* PERFPIPE 2: why passes end.  Every end_pass call site counts the passes it closes under its source line (a statistic, not a decision; read by agx_cl_endpass_top, logged by the front's PIPEPASS line) */
#define AGX_ENDPASS_LINES 4096u
static uint32_t g_endpass_n[AGX_ENDPASS_LINES];

uint32_t agx_cl_endpass_top(uint32_t rank, uint32_t *line)
{
    uint32_t best[8] = { 0 }, bl[8] = { 0 }, i, j;

    for (i = 0; i < AGX_ENDPASS_LINES; i++) {
        if (!g_endpass_n[i])
            continue;
        for (j = 0; j < 8 && g_endpass_n[i] <= best[j]; j++)
            ;
        if (j < 8) {
            memmove(&best[j + 1], &best[j], (7 - j) * sizeof best[0]);
            memmove(&bl[j + 1], &bl[j], (7 - j) * sizeof bl[0]);
            best[j] = g_endpass_n[i];
            bl[j] = i;
        }
    }
    if (rank >= 8 || !best[rank])
        return 0;
    if (line)
        *line = bl[rank];
    return best[rank];
}

static void end_pass_at(agx_cl *cl, uint32_t line)
{
    agx_op *o;

    if (!cl->pass_open)
        return;
    if (line < AGX_ENDPASS_LINES)
        g_endpass_n[line]++;
    if (cl->pass_draws == 0) {
        /* ZVAL3 ZCLRSPLIT (Wine depth_stencil_sampling stencil rows, ZV3 diag of ht1129T092823): a clear-only pass with a colour Clear AND a stencil-only clear over a Loaded depth (ZLS 0xc8154 / flags
         * 0x1000001) has no captured pair (the DROPZ comment: colour Clear + depth Load); the validator refuses it (24) and the stencil plane stays 0.  The captured forms are the colourless
         * Load + stencil Clear pass (g8_d32s8_dload_sclear_draw: 0xc8155 / 0x1010001) and the colour-only clear.  The pass is cut in two: the depth / stencil half (the colourless form
         * ZCLRPASS builds, which the front gives its zero-area draw) and the colour half (a clear-only pass of its own, folded into the next pass by fold_clear_passes as before) */
        agx_pass_ex *ex = &cl->pex[cl->ops[cl->begin_op].u.begin.ex];
        uint32_t i, rc = 0, rs = 0;

        for (i = 0; i < ex->num_rt; i++) {
            rc |= ex->rt_load[i] == AGX_LOAD_CLEAR;
            rs |= ex->rt[i].ms.samples > 1;
        }
        if (ex->num_rt && ex->has_dsv && rc && !rs && (ex->depth_load == AGX_LOAD_CLEAR || ex->stencil_load == AGX_LOAD_CLEAR)) {   /* ZV3 run 2: every colour Clear + depth / stencil Clear no-draw pass, not only the Load + stencil Clear one */
            agx_pass_ex colour = *ex, *n;

            ex->num_rt = 0;
            cl->ops[cl->begin_op].u.begin.target = ex->dsv;
            cl->ops[cl->begin_op].u.begin.load_action = AGX_LOAD_LOAD;
            o = push(cl, AGX_OP_END_PASS);
            if (o)
                o->u.end.draws = 0;
            colour.has_dsv = 0;
            colour.depth_load = colour.stencil_load = AGX_LOAD_LOAD;
            n = push_pex(cl);
            if (n) {
                *n = colour;
                o = push(cl, AGX_OP_BEGIN_PASS);
                if (o) {
                    o->u.begin.target = colour.rt[0];
                    o->u.begin.load_action = colour.rt_load[0];
                    memcpy(o->u.begin.clear_rgba, colour.rt_clear[0], sizeof o->u.begin.clear_rgba);
                    o->u.begin.ex = cl->npex - 1;
                    o = push(cl, AGX_OP_END_PASS);
                    if (o)
                        o->u.end.draws = 0;
                }
            }
            cl->pass_open = 0;
            cl->pass_draws = 0;
            return;
        }
    }
    if (cl->pass_draws == 0) {
        /* S1-W1 ZCLRPASS (Wine depth_stencil_sampling / sample_c_lz): a ClearDepthStencilView with colour targets bound but not cleared is a depth-only pass: the colour Load + Store of a target nothing draws
         * into changes nothing, and the colour target of another placement is what the generator refuses (rt-placement) for the whole pass.  The pass keeps its depth / stencil clear only */
        agx_pass_ex *ex = &cl->pex[cl->ops[cl->begin_op].u.begin.ex];
        uint32_t i, rc = 0, rs = 0;

        for (i = 0; i < ex->num_rt; i++) {
            rc |= ex->rt_load[i] == AGX_LOAD_CLEAR;
            rs |= ex->rt[i].ms.samples > 1;
        }
        if (ex->num_rt && ex->has_dsv && !rc && !rs && (ex->depth_load == AGX_LOAD_CLEAR || ex->stencil_load == AGX_LOAD_CLEAR)) {
            ex->num_rt = 0;
            cl->ops[cl->begin_op].u.begin.target = ex->dsv;
            cl->ops[cl->begin_op].u.begin.load_action = AGX_LOAD_LOAD;
        }
    }
    if (cl->pass_draws == 0) {
        /* S1-W1 DROPZ (Wine stencil_separate): a colour clear-only pass with a Loaded depth target: the depth Load + Store changes nothing, and colour Clear + depth Load has no captured pair, so the
         * clear is a colour-only pass (draw_common splits the pass in front of the first draw) */
        agx_pass_ex *ex = &cl->pex[cl->ops[cl->begin_op].u.begin.ex];
        uint32_t i, rc = 0;

        for (i = 0; i < ex->num_rt; i++)
            rc |= ex->rt_load[i] == AGX_LOAD_CLEAR;
        if (ex->nofold && rc && ex->has_dsv && ex->depth_load == AGX_LOAD_LOAD && ex->stencil_load == AGX_LOAD_LOAD)
            ex->has_dsv = 0;
    }
    o = push(cl, AGX_OP_END_PASS);
    if (o)
        o->u.end.draws = cl->pass_draws;
    cl->pass_open = 0;
    cl->pass_draws = 0;
}
#define end_pass(cl) end_pass_at((cl), (uint32_t)__LINE__)

static int same_target(const agx_target *a, const agx_target *b);

/* INTEGRATION.md 034: D3D11On12 clears a render target and a depth target with their own ClearRenderTargetView / ClearDepthStencilView before it binds them (OMSetRenderTargets comes with the first draw), so a
 * D3D11 frame starts with clear-only passes (no draw) and the draws pass loads what they cleared.  D3D12 semantics allow the clear to be the load action of the next pass that uses the target when nothing sits
 * in between (Metal: loadAction = clear), and a depth-only pass has no generator class anyway.  Called while the new pass `ex` is being opened: the clear-only passes at the tail of the op list (BEGIN, END with
 * no draw; only barriers and buffer copies between or behind them) whose cleared targets are all attachments of `ex` are removed and their clears become the load actions of `ex`; a clear-only pass with a target `ex` does not
 * have is kept, in order. */
/* MSFOLD: a zero-draw pass that loads a multisample target and resolves it (agx_cl_msaa_load_resolve) is no clear-only pass: the clear folds must not take it out of the list */
static int pass_is_load_resolve(const agx_pass_ex *p)
{
    uint32_t i;

    for (i = 0; i < p->num_rt; i++)
        if (p->rt_load[i] == AGX_LOAD_LOAD && p->rt[i].ms.samples > 1 && p->rt[i].ms.res_on)
            return 1;
    return 0;
}

static int fold_skippable(const agx_op *o)
{
    return o->kind == AGX_OP_BARRIER || (o->kind == AGX_OP_COPY_RESOURCE && o->u.copy_res.is_buffer);   /* state only / a buffer is never a render target: the clear may move behind it */
}

static void fold_clear_passes(agx_cl *cl, agx_pass_ex *ex)
{
    uint32_t first = cl->count, w, r;

    for (;;) {
        if (first >= 1 && fold_skippable(&cl->ops[first - 1])) {
            first--;
        } else if (first >= 2 && cl->ops[first - 1].kind == AGX_OP_END_PASS && cl->ops[first - 1].u.end.draws == 0) {
            uint32_t b = first - 1;                       /* a resource barrier of another resource sits inside an open pass (UpdateSubresource: COMMON -> COPY_DEST of the constant buffer) */

            while (b > 0 && cl->ops[b - 1].kind == AGX_OP_BARRIER)
                b--;
            if (b == 0 || cl->ops[b - 1].kind != AGX_OP_BEGIN_PASS || pass_is_load_resolve(&cl->pex[cl->ops[b - 1].u.begin.ex]) || cl->pex[cl->ops[b - 1].u.begin.ex].nofold)
                break;
            first = b - 1;
        } else {
            break;
        }
    }
    for (w = r = first; r < cl->count;) {
        const agx_pass_ex *p;
        int rtm[AGX_SCENE_MAX_RT], ok = 1, zc;
        uint32_t i, j, e;

        if (cl->ops[r].kind != AGX_OP_BEGIN_PASS) {      /* a barrier / buffer copy between the passes stays where it is */
            if (w != r)
                cl->ops[w] = cl->ops[r];
            w++;
            r++;
            continue;
        }
        for (e = r + 1; cl->ops[e].kind != AGX_OP_END_PASS; e++)
            ;
        p = &cl->pex[cl->ops[r].u.begin.ex];
        zc = p->depth_load == AGX_LOAD_CLEAR || p->stencil_load == AGX_LOAD_CLEAR;
        for (i = 0; i < p->num_rt && ok; i++) {
            rtm[i] = -1;
            if (p->rt_load[i] != AGX_LOAD_CLEAR)
                continue;
            for (j = 0; j < ex->num_rt; j++)
                if (same_target(&ex->rt[j], &p->rt[i])) {
                    rtm[i] = (int)j;
                    break;
                }
            ok = rtm[i] >= 0;
        }
        if (ok && zc)
            ok = ex->has_dsv && p->has_dsv && same_target(&ex->dsv, &p->dsv);
        if (!ok) {                                    /* kept: BEGIN, the barriers inside, END */
            for (; r <= e; r++, w++)
                if (w != r)
                    cl->ops[w] = cl->ops[r];
            continue;
        }
        for (i = 0; i < p->num_rt; i++)
            if (rtm[i] >= 0) {
                ex->rt_load[rtm[i]] = AGX_LOAD_CLEAR;
                memcpy(ex->rt_clear[rtm[i]], p->rt_clear[i], sizeof ex->rt_clear[0]);
            }
        if (p->depth_load == AGX_LOAD_CLEAR) { ex->depth_load = AGX_LOAD_CLEAR; ex->depth_clear = p->depth_clear; }
        if (p->stencil_load == AGX_LOAD_CLEAR) { ex->stencil_load = AGX_LOAD_CLEAR; ex->stencil_clear = p->stencil_clear; }
        for (r++; r < e; r++, w++)                    /* the barriers inside stay (state only), BEGIN and END go */
            cl->ops[w] = cl->ops[r];
        r = e + 1;
    }
    cl->count = w;
}

uint32_t agx_cl_take_tail_clears(agx_cl *cl, const agx_target *rt, const agx_target *ds, agx_cl_tail_clears *out)
{
    uint32_t first, w, r, taken = 0;

    if (!cl || !out)
        return 0;
    memset(out, 0, sizeof *out);
    if (cl->error || cl->closed || cl->pass_open)
        return 0;
    for (first = cl->count;;) {                          /* the tail as fold_clear_passes sees it */
        if (first >= 1 && fold_skippable(&cl->ops[first - 1])) {
            first--;
        } else if (first >= 2 && cl->ops[first - 1].kind == AGX_OP_END_PASS && cl->ops[first - 1].u.end.draws == 0) {
            uint32_t b = first - 1;

            while (b > 0 && cl->ops[b - 1].kind == AGX_OP_BARRIER)
                b--;
            if (b == 0 || cl->ops[b - 1].kind != AGX_OP_BEGIN_PASS || pass_is_load_resolve(&cl->pex[cl->ops[b - 1].u.begin.ex]))
                break;
            first = b - 1;
        } else {
            break;
        }
    }
    for (w = r = first; r < cl->count;) {
        const agx_pass_ex *p;
        uint32_t e, i;
        int rtc = 0, dsc, ok = 1;

        if (cl->ops[r].kind != AGX_OP_BEGIN_PASS) {
            if (w != r)
                cl->ops[w] = cl->ops[r];
            w++;
            r++;
            continue;
        }
        for (e = r + 1; cl->ops[e].kind != AGX_OP_END_PASS; e++)
            ;
        p = &cl->pex[cl->ops[r].u.begin.ex];
        for (i = 0; i < p->num_rt && ok; i++) {
            if (p->rt_load[i] != AGX_LOAD_CLEAR)
                continue;
            ok = rt && same_target(&p->rt[i], rt);
            rtc = ok;
        }
        dsc = p->has_dsv && (p->depth_load == AGX_LOAD_CLEAR || p->stencil_load == AGX_LOAD_CLEAR);
        if (ok && dsc)
            ok = ds && same_target(&p->dsv, ds);
        if (!ok || (!rtc && !dsc)) {                    /* another target, or nothing cleared: kept */
            for (; r <= e; r++, w++)
                if (w != r)
                    cl->ops[w] = cl->ops[r];
            continue;
        }
        if (rtc) {
            for (i = 0; i < p->num_rt; i++)
                if (p->rt_load[i] == AGX_LOAD_CLEAR)
                    memcpy(out->rgba, p->rt_clear[i], sizeof out->rgba);
            out->rt = 1;
        }
        if (dsc && p->depth_load == AGX_LOAD_CLEAR) { out->ds_flags |= AGX_CLEAR_DEPTH; out->depth = p->depth_clear; }
        if (dsc && p->stencil_load == AGX_LOAD_CLEAR) { out->ds_flags |= AGX_CLEAR_STENCIL; out->stencil = p->stencil_clear; }
        for (r++; r < e; r++, w++)                       /* the barriers inside stay, BEGIN and END go */
            cl->ops[w] = cl->ops[r];
        r = e + 1;
        taken++;
    }
    cl->count = w;
    return taken;
}

/* opens a pass on the bound targets, every target loading what is in it; clears are applied by mark_*() */
static void begin_pass(agx_cl *cl)
{
    agx_op *o;
    agx_pass_ex *ex = push_pex(cl);
    uint32_t i;

    if (!ex)
        return;
    ex->num_rt = cl->num_rt;
    for (i = 0; i < cl->num_rt; i++) {
        ex->rt[i] = cl->rt[i];
        ex->rt_load[i] = AGX_LOAD_LOAD;
        if (cl->rt[i].fresh) {   /* LOADZERO: the first pass on a never-written target loads zeros: a Clear to 0 is the same content (and has a program for every format) */
            ex->rt_load[i] = AGX_LOAD_CLEAR;
            memset(ex->rt_clear[i], 0, sizeof ex->rt_clear[i]);
        }
    }
    ex->has_dsv = cl->have_dsv;
    if (cl->have_dsv)
        ex->dsv = cl->dsv;
    ex->depth_load = ex->stencil_load = AGX_LOAD_LOAD;
    fold_clear_passes(cl, ex);
    o = push(cl, AGX_OP_BEGIN_PASS);
    if (!o)
        return;
    cl->begin_op = cl->count - 1;
    o->u.begin.target = cl->num_rt ? cl->rt[0] : cl->dsv;
    if (!cl->num_rt && !cl->have_dsv && cl->noatt_ok)
        memset(&o->u.begin.target, 0, sizeof o->u.begin.target);   /* CAPIMPL4 P2: no attachment: the record's descriptor is the generator's (agx_pass_gpu.noatt_target) */
    o->u.begin.load_action = AGX_LOAD_LOAD;
    if (ex->num_rt && ex->rt_load[0] == AGX_LOAD_CLEAR) {   /* folded in: the fields older callers read */
        o->u.begin.load_action = AGX_LOAD_CLEAR;
        memcpy(o->u.begin.clear_rgba, ex->rt_clear[0], sizeof o->u.begin.clear_rgba);
    }
    o->u.begin.ex = cl->npex - 1;
    cl->pass_open = 1;
    cl->pass_draws = 0;
    cl->pass_sc_n = 0;
    cl->root_sig_emitted = cl->pipeline_emitted = cl->viewport_emitted = 0;
    cl->scissor_emitted = cl->topology_emitted = cl->vb_emitted = 0;
    cl->vb_dirty = cl->vb_have;
    cl->ib_emitted = cl->srv_emitted = cl->smp_emitted = 0;
    cl->srvx_dirty[0] = cl->srvx_have[0]; cl->srvx_dirty[1] = cl->srvx_have[1];
    cl->smpx_dirty = cl->smpx_have;
    cl->bf_emitted = 0;
    cl->sref_emitted = 0;
    cl->occl_emitted = 0;
    cl->cbv_dirty = cl->cbv_have;
    cl->srvb_dirty[0] = cl->srvb_have[0]; cl->srvb_dirty[1] = cl->srvb_have[1];
    cl->psimg_dirty = cl->psimg_have;
}

static agx_pass_ex *open_ex(agx_cl *cl)
{
    return &cl->pex[cl->ops[cl->begin_op].u.begin.ex];
}

static void mark_rt_clear(agx_cl *cl, uint32_t i, const float rgba[4])
{
    agx_pass_ex *ex = open_ex(cl);

    ex->rt_load[i] = AGX_LOAD_CLEAR;
    memcpy(ex->rt_clear[i], rgba, sizeof ex->rt_clear[i]);
    if (i == 0) {                               /* the fields older callers read */
        cl->ops[cl->begin_op].u.begin.load_action = AGX_LOAD_CLEAR;
        memcpy(cl->ops[cl->begin_op].u.begin.clear_rgba, rgba, sizeof cl->ops[cl->begin_op].u.begin.clear_rgba);
    }
}

static int same_target(const agx_target *a, const agx_target *b)
{
    return a->gpu_va == b->gpu_va && a->resource_id == b->resource_id && a->width == b->width &&
           a->height == b->height && a->pitch_bytes == b->pitch_bytes && a->format == b->format && a->layout == b->layout &&
           a->dxgi_format == b->dxgi_format && a->linrt == b->linrt && a->nocomp == b->nocomp && a->ro_depth == b->ro_depth &&
           a->ms.samples == b->ms.samples && a->rtv.on == b->rtv.on && (!a->rtv.on || (a->rtv.level == b->rtv.level && a->rtv.slice == b->rtv.slice)) &&
           (a->zv.on == b->zv.on && (!a->zv.on || (a->zv.level == b->zv.level && a->zv.slice == b->zv.slice)));   /* ZCLRPASS: two views of one depth allocation are two targets */   /* R.1: two views of one allocation are two targets */
}

static int resolve_dst_ok(const agx_target *src, const agx_target *dst)
{
    return dst->layout == AGX_LAYOUT_COMPRESSED && dst->dxgi_format == src->dxgi_format && dst->width == src->width && dst->height == src->height && !dst->rtv.on && dst->gpu_va != src->gpu_va;
}

static void set_resolve(agx_msaa *m, const agx_target *dst, uint32_t resfmt)
{
    m->res_on = 1;
    m->res_va = dst->gpu_va;
    m->res_size = dst->size_bytes;
    m->res_pitch = dst->pitch_bytes;
    m->res_id = dst->resource_id;
    m->res_dxgi = resfmt ? resfmt : dst->dxgi_format;
    m->res_nocomp = dst->nocomp != 0;
}

/* GG3SPEC M.2 (a): ResolveSubresource folded into the last pass.  The source is the multisample colour target of the last closed pass of the list (only barriers / buffer copies behind it: nothing read or wrote
 * it since), the destination a compressed single-sample target of the same size and format: the pass stores AND resolves (rule msaa_surface, r3_ms4_sr).  0 = folded, -1 = not foldable (the caller keeps the
 * stub / refuses: a compute resolve is not built) */
int agx_cl_msaa_resolve(agx_cl *cl, const agx_target *src, const agx_target *dst)
{
    return agx_cl_msaa_resolve_ex(cl, src, dst, 0);
}

int agx_cl_msaa_resolve_ex(agx_cl *cl, const agx_target *src, const agx_target *dst, int several)
{
    return agx_cl_msaa_resolve_fmt(cl, src, dst, several, 0);
}

/* MSTYPE: `resfmt` != 0 = the format the resolve reads and writes as (a typeless resolve, ResolveSubresource's Format).  The pass may have rendered the source through ANY view of the storage (an sRGB RTV over a
 * UNORM texture and the reverse): the source is matched with the pass target's own format / ABI (resource, VA, size and layout still equal), and the resolve's format is recorded in ms.res_dxgi, which the
 * generator reads for the destination's sRGB marks.  A plain (uncompressed) destination is recorded in ms.res_nocomp.  resfmt 0: the old rule (the pass rendered the source as the destination's format) */
int agx_cl_msaa_resolve_fmt(agx_cl *cl, const agx_target *src, const agx_target *dst, int several, uint32_t resfmt)
{
    uint32_t e, b, k = 0, j;
    agx_pass_ex *p;
    agx_target sv;

    if (!cl || !src || !dst || cl->error || cl->closed || src->ms.samples < 2 || dst->ms.samples > 1)
        return -1;
    if (cl->pass_open)                       /* the application resolved: nothing renders into the surface any more in this pass */
        end_pass(cl);
    for (e = cl->count; e > 0 && fold_skippable(&cl->ops[e - 1]); e--)
        ;
    if (e == 0 || cl->ops[e - 1].kind != AGX_OP_END_PASS)
        return -1;
    for (b = e - 1; b > 0 && cl->ops[b].kind != AGX_OP_BEGIN_PASS; b--)
        ;
    if (cl->ops[b].kind != AGX_OP_BEGIN_PASS)
        return -1;
    p = &cl->pex[cl->ops[b].u.begin.ex];
    if (several) {
        /* GENGAP item 4: the pass may have several colour targets; the source names one of them (each ResolveSubresource folds into its own target), every destination is another allocation than
         * the pass's targets and the other resolves of the pass (gen1 builds the pass once every MSAA target has its resolve: G3FB I7) */
        if (p->num_rt < 1 || (p->has_dsv && (p->dsv.ms.samples != 4 || p->num_rt != 1)))   /* MSDEPTH: 4x colour + 4x depth, one target (g4_ms4_d32) */
            return -1;
        for (k = 0; k < p->num_rt; k++) {
            sv = *src;
            if (resfmt) { sv.dxgi_format = p->rt[k].dxgi_format; sv.format = p->rt[k].format; }
            if (same_target(&p->rt[k], &sv) && !p->rt[k].ms.res_on)
                break;
        }
        if (k == p->num_rt)
            return -1;
        for (j = 0; j < p->num_rt; j++)
            if (p->rt[j].gpu_va == dst->gpu_va || (p->rt[j].ms.res_on && p->rt[j].ms.res_va == dst->gpu_va))
                return -1;
    } else {
        sv = *src;
        if (resfmt && p->num_rt) { sv.dxgi_format = p->rt[0].dxgi_format; sv.format = p->rt[0].format; }
        if (p->num_rt != 1 || (p->has_dsv && p->dsv.ms.samples != 4) || !same_target(&p->rt[0], &sv) || p->rt[0].ms.res_on)   /* MSDEPTH (a 4x depth exists only behind the bit): the captured pass is 4x colour + 4x D32 stored and resolved (g4_ms4_d32) */
            return -1;
    }
    if (!resolve_dst_ok(src, dst))
        return -1;
    set_resolve(&p->rt[k].ms, dst, resfmt);
    return 0;
}

/* MSFOLD: a ResolveSubresource of a multisample target whose pass has already ended (Wine's alpha_to_coverage resolves target 0, reads it back = a flush, then resolves targets 1 and 2; or the same surface
 * resolved twice) has no pass to fold into.  Its content is in memory: every pass of the generator stores the multisample surface at the target's own allocation (store, or store-and-resolve), so a pass of
 * its own LOADS that surface and resolves it into the destination (the Load / Resolve class, g3_ms4_lr), without a draw (the front gives it the internal zero-area draw like a clear-only pass).  The source
 * is matched as the caller describes it (`resfmt` != 0: the caller set the format the resolve reads); the destination rules are the fold's.  0 = pass appended, -1 = not buildable (nothing changed) */
int agx_cl_msaa_load_resolve(agx_cl *cl, const agx_target *src, const agx_target *dst, uint32_t resfmt)
{
    agx_pass_ex *ex;
    agx_op *o;

    if (!cl || !src || !dst || cl->error || cl->closed || src->ms.samples < 2 || dst->ms.samples > 1 || src->layout != AGX_LAYOUT_COMPRESSED || src->rtv.on || !resolve_dst_ok(src, dst))
        return -1;
    if (cl->pass_open)
        end_pass(cl);
    ex = push_pex(cl);
    if (!ex)
        return -1;
    ex->num_rt = 1;
    ex->rt[0] = *src;
    ex->rt_load[0] = AGX_LOAD_LOAD;
    ex->depth_load = ex->stencil_load = AGX_LOAD_LOAD;
    set_resolve(&ex->rt[0].ms, dst, resfmt);
    o = push(cl, AGX_OP_BEGIN_PASS);
    if (!o)
        return -1;
    o->u.begin.target = ex->rt[0];
    o->u.begin.load_action = AGX_LOAD_LOAD;
    o->u.begin.ex = cl->npex - 1;
    cl->pass_draws = 0;
    o = push(cl, AGX_OP_END_PASS);
    if (o)
        o->u.end.draws = 0;
    return cl->error ? -1 : 0;
}

void agx_cl_set_render_targets(agx_cl *cl, uint32_t num, const agx_target *targets, const agx_target *dsv)
{
    uint32_t i;
    int changed;

    if (!usable(cl))
        return;
    if (num > AGX_SCENE_MAX_RT || (num && !targets)) {
        cl->error = 1;
        return;
    }
    changed = num != cl->num_rt || (dsv != NULL) != (cl->have_dsv != 0);
    for (i = 0; !changed && i < num; i++)
        changed = !same_target(&cl->rt[i], &targets[i]);
    if (!changed && dsv && cl->have_dsv)
        changed = !same_target(&cl->dsv, dsv);
    if (changed)
        end_pass(cl);
    cl->num_rt = num;
    for (i = 0; i < num; i++)
        cl->rt[i] = targets[i];
    cl->have_dsv = dsv != NULL;
    if (dsv)
        cl->dsv = *dsv;
    cl->have_target = num > 0;
    if (num)
        cl->target = targets[0];
}

void agx_cl_set_render_target(agx_cl *cl, const agx_target *t)
{
    if (!usable(cl))
        return;
    if (!t) {
        end_pass(cl);
        cl->have_target = 0;
        cl->num_rt = 0;
        cl->have_dsv = 0;
        return;
    }
    agx_cl_set_render_targets(cl, 1, t, NULL);
}

/* state setters: remember and mark dirty; the change reaches the IR at the next draw (flush_state), so a
 * pass shows each state change once, in canonical order, right before the draw that needs it */
void agx_cl_set_root_signature(agx_cl *cl, uint32_t id)
{
    if (!usable(cl))
        return;
    cl->root_sig = id;
    cl->have_root_sig = 1;
    cl->root_sig_emitted = 0;
}

void agx_cl_set_pipeline(agx_cl *cl, const agx_pipeline_ref *p)
{
    if (!usable(cl))
        return;
    cl->pipeline = *p;
    cl->have_pipeline = 1;
    cl->pipeline_emitted = 0;
}

void agx_cl_set_viewport(agx_cl *cl, const agx_viewport *v)
{
    if (!usable(cl))
        return;
    cl->viewport = *v;
    cl->have_viewport = 1;
    cl->viewport_emitted = 0;
    cl->nvpx = 0;
}

void agx_cl_set_viewports(agx_cl *cl, uint32_t n, const agx_viewport *v)
{
    if (!usable(cl) || n == 0)
        return;
    agx_cl_set_viewport(cl, v);
    cl->nvpx = n > 16u ? 15u : n - 1u;
    memcpy(cl->vpx, v + 1, cl->nvpx * sizeof cl->vpx[0]);
}

void agx_cl_set_scissors(agx_cl *cl, uint32_t n, const agx_rect *r)
{
    if (!usable(cl) || n == 0)
        return;
    agx_cl_set_scissor(cl, r);
    cl->nscx = n > 16u ? 15u : n - 1u;
    memcpy(cl->scx, r + 1, cl->nscx * sizeof cl->scx[0]);
}

void agx_cl_set_scissor(agx_cl *cl, const agx_rect *r)
{
    if (!usable(cl))
        return;
    cl->scissor = *r;
    cl->have_scissor = 1;
    cl->scissor_emitted = 0;
    cl->nscx = 0;
}

void agx_cl_set_topology(agx_cl *cl, agx_topology t)
{
    if (!usable(cl))
        return;
    cl->topology = t;
    cl->have_topology = 1;
    cl->topology_emitted = 0;
}

void agx_cl_set_vertex_buffer(agx_cl *cl, const agx_vertex_buffer *vb)
{
    if (!usable(cl))
        return;
    if (vb->slot >= AGX_SCENE_MAX_VB) {
        cl->error = 1;
        return;
    }
    cl->vbs[vb->slot] = *vb;
    cl->vb_have |= 1u << vb->slot;
    cl->vb_dirty |= 1u << vb->slot;
    if (vb->slot == 0) {
        cl->vb = *vb;
        cl->have_vb = 1;
    }
}

void agx_cl_set_index_buffer(agx_cl *cl, const agx_index_buffer_view *ib)
{
    if (!usable(cl))
        return;
    cl->ib = *ib;
    cl->have_ib = 1;
    cl->ib_emitted = 0;
}

void agx_cl_set_srv(agx_cl *cl, uint32_t root_param, const agx_srv *srv)
{
    if (!usable(cl))
        return;
    cl->srv = *srv;
    cl->srv_param = root_param;
    cl->have_srv = 1;
    cl->srv_emitted = 0;
}

void agx_cl_set_stencil_ref(agx_cl *cl, uint32_t ref)
{
    if (!usable(cl))
        return;
    if (cl->have_sref && cl->sref == ref)
        return;
    cl->sref = ref;
    cl->have_sref = 1;
    cl->sref_emitted = 0;
}

void agx_cl_set_occl(agx_cl *cl, uint32_t slot1, uint64_t va)
{
    if (!usable(cl))
        return;
    if (cl->have_occl && cl->occl_slot1 == slot1 && cl->occl_va == va)
        return;
    cl->occl_slot1 = slot1;
    cl->occl_va = va;
    cl->have_occl = 1;
    cl->occl_emitted = 0;
}

void agx_cl_set_blend_factor(agx_cl *cl, const float f[4])
{
    if (!usable(cl))
        return;
    if (cl->have_bf && !memcmp(cl->bf, f, sizeof cl->bf))
        return;
    memcpy(cl->bf, f, sizeof cl->bf);
    cl->have_bf = 1;
    cl->bf_emitted = 0;
}

/* a legacy (both stages) entry written later wins over the stage-specific entries of its register: they are dropped, so replaying the entries in index order is the order they were set in */
static void cbv_supersede(agx_cl *cl, int ix)
{
    if (ix < 3) {
        uint32_t m = 1u << (3 + ix) | (ix < 2 ? 1u << (6 + ix) : 0u);

        cl->cbv_have &= ~m;
        cl->cbv_dirty &= ~m;
    }
}

void agx_cl_set_cbv(agx_cl *cl, uint32_t slot, uint64_t gpu_va, uint32_t size_bytes)
{
    if (!usable(cl))
        return;
    int ix = agx_cbv_index(slot);

    if (ix < 0) {
        cl->error = 1;
        return;
    }
    cbv_supersede(cl, ix);
    cl->cbv[ix].gpu_va = gpu_va;
    cl->cbv[ix].size_bytes = size_bytes;
    cl->cbv[ix].nwords = 0;
    cl->cbv_have |= 1u << ix;
    cl->cbv_dirty |= 1u << ix;
}

void agx_cl_set_psimg(agx_cl *cl, const agx_psimg *t)
{
    if (!usable(cl))
        return;
    if (!t || t->k >= AGX_CL_MAX_PSIMG) {
        cl->error = 1;
        return;
    }
    cl->psimg[t->k] = *t;
    cl->psimg_have |= 1u << t->k;
    cl->psimg_dirty |= 1u << t->k;
}

void agx_cl_set_srv_buf(agx_cl *cl, uint32_t reg, uint64_t gpu_va, uint32_t size_bytes)
{
    if (!usable(cl))
        return;
    if (reg >= agx_cl_tex_limit()) {
        cl->error = 1;
        return;
    }
    cl->srvb[reg].gpu_va = gpu_va;
    cl->srvb[reg].size_bytes = size_bytes;
    AGX_TBIT_SET(cl->srvb_have, reg);
    AGX_TBIT_SET(cl->srvb_dirty, reg);
}

void agx_cl_query_stamp(agx_cl *cl, uint64_t *slot)
{
    agx_op *o;

    if (!usable(cl) || !slot)
        return;
    o = push(cl, AGX_OP_QUERY_STAMP);         /* no end_pass: a timestamp between two draws does not split the pass (it is placed by the position of the work in the list) */
    if (o)
        o->u.qstamp.slot = slot;
}

void agx_cl_set_root_consts(agx_cl *cl, uint32_t slot, uint32_t dest_off, uint32_t n, const uint32_t *data)
{
    uint32_t i;

    if (!usable(cl))
        return;
    if (slot >= 3 || dest_off + n > AGX_ROOT_CONST_MAX || (n && !data)) {
        cl->error = 1;
        return;
    }
    if (cl->cbv[slot].nwords == 0) {
        memset(cl->cbv[slot].w, 0, sizeof cl->cbv[slot].w);
        cl->cbv[slot].gpu_va = 0;
        cl->cbv[slot].size_bytes = 0;
    }
    for (i = 0; i < n; i++)
        cl->cbv[slot].w[dest_off + i] = data[i];
    if (dest_off + n > cl->cbv[slot].nwords)
        cl->cbv[slot].nwords = dest_off + n;
    cbv_supersede(cl, (int)slot);
    cl->cbv_have |= 1u << slot;
    cl->cbv_dirty |= 1u << slot;
}

void agx_cl_set_sampler(agx_cl *cl, uint32_t root_param, const agx_sampler_desc *smp)
{
    if (!usable(cl))
        return;
    cl->smp = *smp;
    cl->smp_param = root_param;
    cl->have_smp = 1;
    cl->smp_emitted = 0;
}

void agx_cl_set_srv_reg(agx_cl *cl, uint32_t root_param, uint32_t reg, const agx_srv *srv)
{
    if (!usable(cl))
        return;
    if (reg == 0) {
        agx_cl_set_srv(cl, root_param, srv);
        return;
    }
    if (reg >= agx_cl_tex_limit()) {
        cl->error = 1;
        return;
    }
    cl->srvx[reg] = *srv;
    cl->srvx_param[reg] = root_param;
    AGX_TBIT_SET(cl->srvx_have, reg);
    AGX_TBIT_SET(cl->srvx_dirty, reg);
}

void agx_cl_set_vs_srv(agx_cl *cl, uint32_t k, const agx_srv *srv)
{
    if (!usable(cl))
        return;
    if (k >= AGX_CL_MAX_VTEX) {
        cl->error = 1;
        return;
    }
    cl->vsrv[k] = *srv;
    cl->vsrv_dirty |= 1ull << k;
}

void agx_cl_set_vs_sampler(agx_cl *cl, uint32_t k, const agx_sampler_desc *smp)
{
    if (!usable(cl))
        return;
    if (k >= AGX_CL_MAX_VTEX) {
        cl->error = 1;
        return;
    }
    cl->vsmp[k] = *smp;
    cl->vsmp_dirty |= 1ull << k;
}

void agx_cl_set_sampler_reg(agx_cl *cl, uint32_t root_param, uint32_t reg, const agx_sampler_desc *smp)
{
    if (!usable(cl))
        return;
    if (reg == 0) {
        agx_cl_set_sampler(cl, root_param, smp);
        return;
    }
    if (reg >= agx_cl_smp_limit()) {
        cl->error = 1;
        return;
    }
    cl->smpx[reg] = *smp;
    cl->smpx_param[reg] = root_param;
    cl->smpx_have |= 1ull << reg;
    cl->smpx_dirty |= 1ull << reg;
}

/* emit every remembered state that this pass has not seen yet, in the canonical order */
static void flush_state(agx_cl *cl)
{
    agx_op *o;
    uint32_t i;

    if (cl->have_root_sig && !cl->root_sig_emitted && (o = push(cl, AGX_OP_SET_ROOT_SIG))) {
        o->u.root_sig.id = cl->root_sig;
        cl->root_sig_emitted = 1;
    }
    if (cl->have_pipeline && !cl->pipeline_emitted && (o = push(cl, AGX_OP_SET_PIPELINE))) {
        o->u.pipeline = cl->pipeline;
        cl->pipeline_emitted = 1;
    }
    if (cl->have_viewport && !cl->viewport_emitted && (o = push(cl, AGX_OP_SET_VIEWPORT))) {
        o->u.viewport = cl->viewport;
        cl->viewport_emitted = 1;
        for (i = 0; i < cl->nvpx && (o = push(cl, AGX_OP_SET_VIEWPORT_N)); i++) {
            o->u.vpn.index = i + 1;
            o->u.vpn.vp = cl->vpx[i];
        }
    }
    if (cl->have_scissor && !cl->scissor_emitted && (o = push(cl, AGX_OP_SET_SCISSOR))) {
        o->u.scissor = cl->scissor;
        cl->scissor_emitted = 1;
        for (i = 0; i < cl->nscx && (o = push(cl, AGX_OP_SET_SCISSOR_N)); i++) {
            o->u.scn.index = i + 1;
            o->u.scn.rc = cl->scx[i];
        }
    }
    if (cl->have_topology && !cl->topology_emitted && (o = push(cl, AGX_OP_SET_TOPOLOGY))) {
        o->u.topology = cl->topology;
        cl->topology_emitted = 1;
    }
    for (i = 0; i < AGX_SCENE_MAX_VB; i++) {
        if ((cl->vb_dirty & (1u << i)) && (o = push(cl, AGX_OP_SET_VERTEX_BUFFER))) {
            o->u.vb = cl->vbs[i];
            cl->vb_dirty &= ~(1u << i);
        }
    }
    if (cl->have_ib && !cl->ib_emitted && (o = push(cl, AGX_OP_SET_INDEX_BUFFER))) {
        o->u.ib = cl->ib;
        cl->ib_emitted = 1;
    }
    if (cl->have_srv && !cl->srv_emitted && (o = push(cl, AGX_OP_SET_SRV))) {
        o->u.srv.param = cl->srv_param;
        o->u.srv.srv = cl->srv;
        cl->srv_emitted = 1;
    }
    if (cl->have_smp && !cl->smp_emitted && (o = push(cl, AGX_OP_SET_SAMPLER))) {
        o->u.sampler.param = cl->smp_param;
        o->u.sampler.smp = cl->smp;
        cl->smp_emitted = 1;
    }
    for (i = 1; i < AGX_CL_MAX_TEX; i++) {
        if (AGX_TBIT_GET(cl->srvx_dirty, i) && (o = push(cl, AGX_OP_SET_SRV))) {
            o->u.srv.param = cl->srvx_param[i];
            o->u.srv.srv = cl->srvx[i];
            o->u.srv.reg = i;
            AGX_TBIT_CLR(cl->srvx_dirty, i);
        }
        if (i < AGX_CL_MAX_SMP && (cl->smpx_dirty >> i & 1ull) && (o = push(cl, AGX_OP_SET_SAMPLER))) {
            o->u.sampler.param = cl->smpx_param[i];
            o->u.sampler.smp = cl->smpx[i];
            o->u.sampler.reg = i;
            cl->smpx_dirty &= ~(1ull << i);
        }
    }
    for (i = 0; i < AGX_CL_MAX_VTEX; i++) {                  /* CAPIMPL2: vertex-stage elements */
        if ((cl->vsrv_dirty >> i & 1ull) && (o = push(cl, AGX_OP_SET_SRV))) {
            o->u.srv.srv = cl->vsrv[i];
            o->u.srv.reg = AGX_CL_VS_REG | i;
            cl->vsrv_dirty &= ~(1ull << i);
        }
        if ((cl->vsmp_dirty >> i & 1ull) && (o = push(cl, AGX_OP_SET_SAMPLER))) {
            o->u.sampler.smp = cl->vsmp[i];
            o->u.sampler.reg = AGX_CL_VS_REG | i;
            cl->vsmp_dirty &= ~(1ull << i);
        }
    }
    if (cl->have_bf && !cl->bf_emitted && (o = push(cl, AGX_OP_SET_BLEND_FACTOR))) {
        memcpy(o->u.blend_factor, cl->bf, sizeof cl->bf);
        cl->bf_emitted = 1;
    }
    if (cl->have_sref && !cl->sref_emitted && (o = push(cl, AGX_OP_SET_STENCIL_REF))) {
        o->u.stencil_ref = cl->sref;
        cl->sref_emitted = 1;
    }
    if (cl->have_occl && !cl->occl_emitted && (o = push(cl, AGX_OP_SET_OCCL))) {
        o->u.occl.slot1 = cl->occl_slot1;
        o->u.occl.va = cl->occl_va;
        cl->occl_emitted = 1;
    }
    for (i = 0; i < AGX_CL_MAX_TEX; i++)
        if (AGX_TBIT_GET(cl->srvb_dirty, i) && (o = push(cl, AGX_OP_SET_SRV_BUF))) {
            o->u.srvb.reg = i;
            o->u.srvb.gpu_va = cl->srvb[i].gpu_va;
            o->u.srvb.size_bytes = cl->srvb[i].size_bytes;
            AGX_TBIT_CLR(cl->srvb_dirty, i);
        }
    for (i = 0; i < AGX_CL_MAX_PSIMG; i++)
        if ((cl->psimg_dirty >> i & 1u) && (o = push(cl, AGX_OP_SET_PSIMG))) {
            o->u.psimg = cl->psimg[i];
            cl->psimg_dirty &= ~(1u << i);
        }
    for (i = 0; i < AGX_CBV_ENTRIES; i++)
        if ((cl->cbv_dirty & (1u << i)) && (o = push(cl, AGX_OP_SET_CBV))) {
            o->u.cbv.slot = agx_cbv_code(i);
            o->u.cbv.gpu_va = cl->cbv[i].gpu_va;
            o->u.cbv.size_bytes = cl->cbv[i].size_bytes;
            o->u.cbv.nwords = cl->cbv[i].nwords;
            memcpy(o->u.cbv.w, cl->cbv[i].w, sizeof o->u.cbv.w);
            cl->cbv_dirty &= ~(1u << i);
        }
}

/* a pass of its own for a clear of a target that is not the bound one; the binding is not changed */
static void standalone_clear_pass(agx_cl *cl, const agx_target *rt, const float rgba[4], const agx_target *dsv, uint32_t flags, float depth, uint32_t stencil)
{
    uint32_t num = cl->num_rt, i;
    agx_target keep[AGX_SCENE_MAX_RT], keep_dsv = cl->dsv, keep_target = cl->target;
    int had_dsv = cl->have_dsv, had_target = cl->have_target;

    end_pass(cl);
    for (i = 0; i < num; i++)
        keep[i] = cl->rt[i];
    cl->num_rt = rt ? 1 : 0;
    if (rt)
        cl->rt[0] = *rt;
    cl->have_dsv = dsv != NULL;
    if (dsv)
        cl->dsv = *dsv;
    begin_pass(cl);
    if (cl->pass_open) {
        agx_pass_ex *ex = open_ex(cl);

        if (rt)
            mark_rt_clear(cl, 0, rgba);
        if (dsv) {
            if (flags & AGX_CLEAR_DEPTH) { ex->depth_load = AGX_LOAD_CLEAR; ex->depth_clear = depth; }
            if (flags & AGX_CLEAR_STENCIL) { ex->stencil_load = AGX_LOAD_CLEAR; ex->stencil_clear = stencil; }
        }
        end_pass(cl);
    }
    cl->num_rt = num;
    for (i = 0; i < num; i++)
        cl->rt[i] = keep[i];
    cl->have_dsv = had_dsv;
    cl->dsv = keep_dsv;
    cl->have_target = had_target;
    cl->target = keep_target;
}

void agx_cl_clear_rtv(agx_cl *cl, const agx_target *t, const float rgba[4])
{
    uint32_t i;
    int idx = -1;
    float a8[4];

    if (t && t->dxgi_format == 65u) {          /* round 21a: A8_UNORM is r8 storage holding alpha: the clear value of its one channel is the colour's alpha */
        a8[0] = a8[1] = a8[2] = a8[3] = rgba[3];
        rgba = a8;
    }

    if (!usable(cl))
        return;
    if (!t) {
        cl->error = 1;
        return;
    }
    if (cl->num_rt == 0) {                       /* nothing bound: the clear binds its target */
        end_pass(cl);
        cl->rt[0] = *t;
        cl->num_rt = 1;
        cl->target = *t;
        cl->have_target = 1;
        idx = 0;
    } else {
        for (i = 0; i < cl->num_rt; i++)
            if (same_target(&cl->rt[i], t)) {
                idx = (int)i;
                break;
            }
    }
    if (idx < 0) {
        standalone_clear_pass(cl, t, rgba, NULL, 0, 0.0f, 0);
        return;
    }
    /* a clear after a draw ends the pass */
    if (cl->pass_open && cl->pass_draws > 0)
        end_pass(cl);
    if (!cl->pass_open)
        begin_pass(cl);
    if (cl->pass_open)
        mark_rt_clear(cl, (uint32_t)idx, rgba);     /* a clear before any draw replaces the pending load action and colour */
}

void agx_cl_clear_dsv(agx_cl *cl, const agx_target *t, uint32_t flags, float depth, uint32_t stencil)
{
    if (!usable(cl))
        return;
    if (!t || !(flags & (AGX_CLEAR_DEPTH | AGX_CLEAR_STENCIL))) {
        cl->error = 1;
        return;
    }
    if (!cl->have_dsv || !same_target(&cl->dsv, t)) {
        if (!cl->have_dsv && cl->num_rt == 0) {      /* nothing bound at all: the clear binds the depth target */
            end_pass(cl);
            cl->dsv = *t;
            cl->have_dsv = 1;
        } else {
            standalone_clear_pass(cl, NULL, NULL, t, flags, depth, stencil);
            return;
        }
    }
    if (cl->pass_open && cl->pass_draws > 0)
        end_pass(cl);
    if (!cl->pass_open)
        begin_pass(cl);
    if (cl->pass_open) {
        agx_pass_ex *ex = open_ex(cl);

        if (flags & AGX_CLEAR_DEPTH) { ex->depth_load = AGX_LOAD_CLEAR; ex->depth_clear = depth; }
        if (flags & AGX_CLEAR_STENCIL) { ex->stencil_load = AGX_LOAD_CLEAR; ex->stencil_clear = stencil; }
    }
}

/* TDRDEV: generator v1 builds ONE viewport and ONE scissor per pass (agxumd_gen1.c: "another viewport / scissor than draw 0" refuses the whole list, the D3D12 device is removed and DWM
 * fail-fasts in a loop after a recovery, when it re-renders its full scene in one list). A draw whose viewport / scissor differs from the previous draw's of the open pass therefore opens a new pass
 * (the same targets, loaded: the contents of the first pass are the load of the second, as with any D3D12 render pass split). */
static uint32_t g_pm_moved, g_pm_skipped, g_pm_left, g_pm_vpkept;

void agx_cl_passmerge_stats(uint32_t *moved, uint32_t *skipped, uint32_t *left, uint32_t *vpkept)
{
    if (moved) *moved = g_pm_moved;
    if (skipped) *skipped = g_pm_skipped;
    if (left) *left = g_pm_left;
    if (vpkept) *vpkept = g_pm_vpkept;
}

/* PASSMERGE: does the open pass already hold this scissor rectangle (or is there room for one more)?  The generator keeps one entry per distinct rectangle (G1_MAX_SCE 255, a viewport-array draw takes two) */
static int pm_scissor_room(agx_cl *cl)
{
    uint32_t i;

    if (!cl->have_scissor)
        return 1;
    for (i = 0; i < cl->pass_sc_n; i++)
        if (memcmp(&cl->pass_scs[i], &cl->scissor, sizeof cl->scissor) == 0)
            return 1;
    return cl->pass_sc_n < sizeof cl->pass_scs / sizeof cl->pass_scs[0];
}

static void split_pass_on_vp_change(agx_cl *cl)
{
    int vp_diff, sc_diff;

    if (!cl->pass_open || cl->pass_draws == 0)
        return;
    vp_diff = cl->pass_vp_have && cl->have_viewport && memcmp(&cl->viewport, &cl->pass_vp, sizeof cl->pass_vp) != 0;   /* a draw before any viewport was set is the generator's own refusal, not a split */
    sc_diff = cl->pass_sc_have && cl->have_scissor && memcmp(&cl->scissor, &cl->pass_sc, sizeof cl->pass_sc) != 0;
    if (!vp_diff && !sc_diff)
        return;
    /* PASSMERGE: the generator emits the viewport / region clip / scissor entry of every draw (GG4SPEC P.1); the pass goes on.  Only for the same pipeline as the draw before, or a draw whose pipeline cannot read the tile colour (no blend, full write mask): a pipeline change inside a pass
     * before a blending draw loses the blend of the fractional-alpha pixels on hardware (ALPHA2DRAW / PTRPASS, variants A and D), and a viewport / scissor change used to keep such draws in two passes (A1 / B right) */
    if (cl->pass_merge && cl->have_pipeline && (cl->pipeline.pso_id == cl->pass_pso || (cl->pso_tile_read && !cl->pso_tile_read(cl->pso_user, cl->pipeline.pso_id))) && pm_scissor_room(cl)) {
        g_pm_vpkept++;
        return;
    }
    end_pass(cl);
    begin_pass(cl);
}

static void note_pass_vp(agx_cl *cl)
{
    cl->pass_pso = cl->have_pipeline ? cl->pipeline.pso_id : 0;
    cl->pass_vp_have = cl->have_viewport;
    cl->pass_sc_have = cl->have_scissor;
    if (cl->have_viewport)
        cl->pass_vp = cl->viewport;
    if (cl->have_scissor) {
        cl->pass_sc = cl->scissor;
        if (cl->pass_merge && pm_scissor_room(cl)) {
            uint32_t i;

            for (i = 0; i < cl->pass_sc_n; i++)
                if (memcmp(&cl->pass_scs[i], &cl->scissor, sizeof cl->scissor) == 0)
                    break;
            if (i == cl->pass_sc_n && cl->pass_sc_n < sizeof cl->pass_scs / sizeof cl->pass_scs[0])
                cl->pass_scs[cl->pass_sc_n++] = cl->scissor;
        }
    }
}

static void draw_common(agx_cl *cl, agx_op_kind kind, uint32_t count, uint32_t instance_count, uint32_t first, int32_t base_vertex, uint32_t first_instance)
{
    agx_op *o;

    if (!usable(cl))
        return;
    if (!cl->have_target && !cl->have_dsv && !cl->noatt_ok) {   /* CAPIMPL4 P2: with PSUAV a draw with neither opens a pass without attachments */
        cl->error = 1;
        return;
    }
    split_pass_on_vp_change(cl);
    if (!cl->pass_open)
        begin_pass(cl);
    if (cl->pass_open && cl->pass_draws == 0 && cl->have_dsv) {
        /* S1-W1 DROPZ: a colour Clear pass (no draw yet) over a Loaded depth target is split in front of its first draw: the colour clear is a pass of its own and the draws pass loads colour and depth
         * (the captured colour Load + depth Load pair); the stored fields of a separate clear stay out of fold_clear_passes (nofold) */
        agx_pass_ex *ex = open_ex(cl);
        uint32_t i, rc = 0;

        for (i = 0; i < ex->num_rt; i++)
            rc |= ex->rt_load[i] == AGX_LOAD_CLEAR;
        if (rc && ex->has_dsv && ex->depth_load == AGX_LOAD_LOAD && ex->stencil_load == AGX_LOAD_LOAD) {
            ex->nofold = 1;
            end_pass(cl);
        }
    }
    if (!cl->pass_open)
        begin_pass(cl);
    flush_state(cl);
    note_pass_vp(cl);
    o = push(cl, kind);
    if (!o)
        return;
    o->u.draw.vertex_count = count;
    o->u.draw.instance_count = instance_count;
    o->u.draw.first_vertex = first;
    o->u.draw.first_instance = first_instance;
    o->u.draw.base_vertex = base_vertex;
    o->u.draw.topology = cl->have_topology ? cl->topology : AGX_TOPO_UNDEFINED;
    cl->pass_draws++;
}

void agx_cl_draw(agx_cl *cl, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex, uint32_t first_instance)
{
    draw_common(cl, AGX_OP_DRAW, vertex_count, instance_count, first_vertex, 0, first_instance);
}

void agx_cl_draw_indexed(agx_cl *cl, uint32_t index_count, uint32_t instance_count, uint32_t first_index, int32_t base_vertex, uint32_t first_instance)
{
    draw_common(cl, AGX_OP_DRAW_INDEXED, index_count, instance_count, first_index, base_vertex, first_instance);
}

void agx_cl_copy_texture(agx_cl *cl, const agx_copy_texture *c)
{
    agx_op *o;

    if (!usable(cl))
        return;
    end_pass(cl);                                /* a copy is never inside a render pass */
    o = push(cl, AGX_OP_COPY_TEXTURE);
    if (o)
        o->u.copy_tex = *c;
}

void agx_cl_copy_buffer(agx_cl *cl, const agx_copy_buffer *c)
{
    agx_op *o;

    if (!usable(cl))
        return;
    end_pass(cl);
    o = push(cl, AGX_OP_COPY_BUFFER);
    if (o)
        o->u.copy_buf = *c;
}

void agx_cl_copy_readback(agx_cl *cl, const agx_copy_readback *c)
{
    agx_op *o;

    if (!usable(cl))
        return;
    end_pass(cl);
    o = push(cl, AGX_OP_COPY_READBACK);
    if (o)
        o->u.copy_rb = *c;
}

void agx_cl_copy_resource(agx_cl *cl, const agx_copy_resource *c)
{
    agx_op *o;

    if (!usable(cl))
        return;
    end_pass(cl);
    o = push(cl, AGX_OP_COPY_RESOURCE);
    if (o)
        o->u.copy_res = *c;
}

void agx_cl_query_resolve(agx_cl *cl, const agx_query_resolve *q)
{
    agx_op *o;

    if (!usable(cl))
        return;
    end_pass(cl);
    o = push(cl, AGX_OP_QUERY_RESOLVE);
    if (o)
        o->u.qres = *q;
}

void agx_cl_dispatch(agx_cl *cl, const agx_dispatch *d)
{
    agx_op *o;

    if (!usable(cl))
        return;
    end_pass(cl);
    if (cl->ndisp == cl->dispcap) {
        uint32_t ncap = cl->dispcap ? cl->dispcap * 2 : 4;
        agx_dispatch *n = (agx_dispatch *)realloc(cl->disp, (size_t)ncap * sizeof *n);

        if (!n) {
            cl->error = 1;
            return;
        }
        cl->disp = n;
        cl->dispcap = ncap;
    }
    o = push(cl, AGX_OP_DISPATCH);
    if (!o)
        return;
    cl->disp[cl->ndisp] = *d;
    o->u.disp.index = cl->ndisp++;
}

uint32_t agx_cl_dispatch_count(const agx_cl *cl) { return cl->ndisp; }

/* INTEGRATION.md 102 (D3D11-PATH D.23): CPU work done when the list is executed (agx_front_execute orders it against the passes and dispatches) */
void agx_cl_uav_clear(agx_cl *cl, const agx_uav_clear *c)
{
    agx_op *o;

    if (!usable(cl))
        return;
    end_pass(cl);
    o = push(cl, AGX_OP_UAV_CLEAR);
    if (o)
        o->u.uclr = *c;
}

void agx_cl_write_imm(agx_cl *cl, const agx_write_imm *w)
{
    agx_op *o;

    if (!usable(cl))
        return;
    end_pass(cl);
    o = push(cl, AGX_OP_WRITE_IMM);
    if (o)
        o->u.wimm = *w;
}

void agx_cl_draw_indirect(agx_cl *cl, int indexed, uint32_t max, uint64_t args_va, uint32_t stride, uint64_t count_va)
{
    const agx_op_kind kind = indexed ? AGX_OP_DRAW_INDEXED : AGX_OP_DRAW;
    agx_op *o;
    uint32_t i;

    if (!usable(cl) || max == 0)
        return;
    if (!cl->have_target && !cl->have_dsv && !cl->noatt_ok) {   /* CAPIMPL4 P2: with PSUAV a draw with neither opens a pass without attachments */
        cl->error = 1;
        return;
    }
    split_pass_on_vp_change(cl);
    if (!cl->pass_open)
        begin_pass(cl);
    flush_state(cl);
    note_pass_vp(cl);
    for (i = 0; i < 3; i++)
        if (!push(cl, AGX_OP_NOP))
            return;
    for (i = 0; i < max; i++) {
        o = push(cl, kind);
        if (!o)
            return;
        o->u.draw.topology = cl->have_topology ? cl->topology : AGX_TOPO_UNDEFINED;
        o->u.draw.ind_va = args_va + (uint64_t)i * stride;
        o->u.draw.ind_count_va = count_va;
        o->u.draw.ind_index = i;
        o->u.draw.ind_max = max;
        o->u.draw.ind_kind = (uint32_t)kind;
        cl->pass_draws++;
    }
}

void agx_cl_dispatch_indirect(agx_cl *cl, const agx_dispatch *d, uint32_t max, uint64_t args_va, uint32_t stride, uint64_t count_va)
{
    for (uint32_t i = 0; i < max && usable(cl); i++) {
        agx_op *o;

        agx_cl_dispatch(cl, d);
        if (cl->error || cl->count == 0)
            return;
        o = &cl->ops[cl->count - 1];
        o->u.disp.ind_va = args_va + (uint64_t)i * stride;
        o->u.disp.ind_count_va = count_va;
        o->u.disp.ind_index = i;
    }
}

void agx_cl_barrier(agx_cl *cl, uint32_t resource_id, uint32_t state_before, uint32_t state_after)
{
    agx_op *o;
    int hit = 0;

    if (!usable(cl))
        return;
    if (cl->pass_open) {
        const agx_pass_ex *ex = open_ex(cl);
        uint32_t i;

        for (i = 0; i < ex->num_rt; i++)
            hit |= ex->rt[i].resource_id == resource_id;
        hit |= ex->has_dsv && ex->dsv.resource_id == resource_id;
        if (resource_id == 0 || hit)
            end_pass(cl);
    }
    o = push(cl, AGX_OP_BARRIER);
    if (o) {
        o->u.barrier.resource_id = resource_id;
        o->u.barrier.state_before = state_before;
        o->u.barrier.state_after = state_after;
    }
}

/* DWMCOPY.md: a copy into a compressed (rendered) texture as a render pass of its own: the destination is the one colour target (loaded, or cleared by a clear-only pass folded in front),
 * the internal copy pipeline samples the source at t0 / s0 (point, clamp) over a viewport that maps the whole source onto the destination at the copy's offset, the scissor is the
 * destination box, one SV_VertexID triangle covers the viewport.  The application's recorder state (targets, pipeline, viewport, scissor, bindings) comes back afterwards: the next draw
 * opens a new pass and emits all of it again (begin_pass), so the copy sits between the application's passes in list order. */
void agx_cl_blit(agx_cl *cl, const agx_cl_blit_desc *b)
{
    agx_cl saved;
    agx_op *o;

    if (!usable(cl))
        return;
    end_pass(cl);
    saved = *cl;
    cl->num_rt = 1;
    cl->rt[0] = b->dst;
    cl->have_target = 1;
    cl->target = b->dst;
    cl->have_dsv = 0;
    cl->have_root_sig = 0;
    cl->have_pipeline = 1; cl->pipeline = b->pso;
    cl->have_viewport = 1; cl->viewport = b->vp;
    cl->have_scissor = 1;  cl->scissor = b->sc;
    cl->have_topology = 1; cl->topology = AGX_TOPO_TRIANGLELIST;
    cl->have_vb = 0; cl->vb_have = 0;
    cl->have_ib = 0;
    cl->have_srv = 1; cl->srv_param = 0; cl->srv = b->src;
    cl->have_smp = 1; cl->smp_param = 0; cl->smp = b->smp;
    cl->srvx_have[0] = cl->srvx_have[1] = 0; cl->smpx_have = 0;
    cl->have_bf = 0; cl->have_sref = 0; cl->have_occl = 0;
    cl->srvb_have[0] = cl->srvb_have[1] = 0; cl->cbv_have = 0; cl->psimg_have = 0;
    cl->pass_vp_have = cl->pass_sc_have = 0;
    if (b->has_src2) {                                       /* VIDGPU: t1 and the pixel constant buffers b0 / b1 of the video pass */
        cl->srvx[1] = b->src2;
        cl->srvx_param[1] = 1;
        AGX_TBIT_SET(cl->srvx_have, 1);
        AGX_TBIT_SET(cl->srvx_dirty, 1);
    }
    for (uint32_t k = 0; k < 2; k++)
        if (b->cbv_size[k])
            agx_cl_set_cbv(cl, AGX_CBV_PS(k), b->cbv_va[k], b->cbv_size[k]);
    begin_pass(cl);
    flush_state(cl);
    o = push(cl, AGX_OP_DRAW);
    if (o) {
        o->u.draw.vertex_count = 3;
        o->u.draw.instance_count = 1;
        o->u.draw.topology = AGX_TOPO_TRIANGLELIST;
        cl->pass_draws++;
    }
    end_pass(cl);
    /* the application's recorder state back; the op arrays, the error and the pass bookkeeping stay as they are now */
    saved.ops = cl->ops; saved.count = cl->count; saved.cap = cl->cap;
    saved.pex = cl->pex; saved.npex = cl->npex; saved.pexcap = cl->pexcap;
    saved.disp = cl->disp; saved.ndisp = cl->ndisp; saved.dispcap = cl->dispcap;
    saved.error = cl->error; saved.closed = cl->closed;
    saved.pass_open = 0; saved.pass_draws = 0; saved.begin_op = cl->begin_op;
    saved.pass_vp_have = saved.pass_sc_have = 0;
    *cl = saved;
}

/* a draw added to a closed list's pass that has none: SetPipeline, a viewport of the first target's size, one 3-vertex triangle-list draw (agxumd_front.c null_draw_passes).  0 ok, -1 not possible */
int agx_cl_inject_null_draw(agx_cl *cl, uint32_t pass_index, uint32_t pso_id, float w, float h)
{
    uint32_t i, n = 0, e = 0;
    int found = 0;

    if (!cl->closed || cl->error)
        return -1;
    for (i = 0; i < cl->count && !found; i++) {
        if (cl->ops[i].kind != AGX_OP_BEGIN_PASS)
            continue;
        if (n++ != pass_index)
            continue;
        for (e = i + 1; e < cl->count && cl->ops[e].kind != AGX_OP_END_PASS; e++)
            if (cl->ops[e].kind == AGX_OP_DRAW || cl->ops[e].kind == AGX_OP_DRAW_INDEXED)
                return -1;
        found = e < cl->count;
    }
    if (!found)
        return -1;
    if (cl->count + 3 > cl->cap) {
        uint32_t ncap = cl->cap ? cl->cap * 2 : 32;
        agx_op *nops = (agx_op *)realloc(cl->ops, (size_t)ncap * sizeof *nops);

        if (!nops)
            return -1;
        cl->ops = nops;
        cl->cap = ncap;
    }
    memmove(&cl->ops[e + 3], &cl->ops[e], (size_t)(cl->count - e) * sizeof cl->ops[0]);
    memset(&cl->ops[e], 0, 3 * sizeof cl->ops[0]);
    cl->ops[e].kind = AGX_OP_SET_PIPELINE;
    cl->ops[e].u.pipeline.pso_id = pso_id;
    cl->ops[e + 1].kind = AGX_OP_SET_VIEWPORT;
    cl->ops[e + 1].u.viewport.w = w;
    cl->ops[e + 1].u.viewport.h = h;
    cl->ops[e + 1].u.viewport.zmax = 1.0f;
    cl->ops[e + 2].kind = AGX_OP_DRAW;
    cl->ops[e + 2].u.draw.vertex_count = 3;
    cl->ops[e + 2].u.draw.instance_count = 1;
    cl->ops[e + 2].u.draw.topology = AGX_TOPO_TRIANGLELIST;
    cl->count += 3;
    cl->ops[e + 3].u.end.draws = 1;
    return 0;
}

int agx_cl_drop_pass(agx_cl *cl, uint32_t pass_index)
{
    uint32_t i, n = 0, e, w, r;

    if (!cl->closed || cl->error)
        return -1;
    for (i = 0; i < cl->count; i++) {
        if (cl->ops[i].kind != AGX_OP_BEGIN_PASS || n++ != pass_index)
            continue;
        for (e = i + 1; e < cl->count && cl->ops[e].kind != AGX_OP_END_PASS; e++)
            ;
        if (e >= cl->count)
            return -1;
        for (w = i, r = i + 1; r < e; r++)                   /* the state-only ops inside stay, BEGIN and END go */
            if (cl->ops[r].kind == AGX_OP_BARRIER)
                cl->ops[w++] = cl->ops[r];
        for (r = e + 1; r < cl->count; r++)
            cl->ops[w++] = cl->ops[r];
        cl->count = w;
        return 0;
    }
    return -1;
}

/* GG3L (spec L.2): the op index range [*b, *e) of pass `pass_index` (BEGIN at *b, END at *e); -1 when there is no such pass */
static int pass_range(const agx_cl *cl, uint32_t pass_index, uint32_t *b, uint32_t *e)
{
    uint32_t i, n = 0;

    for (i = 0; i < cl->count; i++) {
        if (cl->ops[i].kind != AGX_OP_BEGIN_PASS || n++ != pass_index)
            continue;
        for (*e = i + 1; *e < cl->count && cl->ops[*e].kind != AGX_OP_END_PASS; (*e)++)
            ;
        if (*e >= cl->count)
            return -1;
        *b = i;
        return 0;
    }
    return -1;
}

static int is_draw_op(const agx_op *o)
{
    return o->kind == AGX_OP_DRAW || o->kind == AGX_OP_DRAW_INDEXED;
}

static int is_state_op(const agx_op *o)
{
    switch (o->kind) {
    case AGX_OP_SET_ROOT_SIG: case AGX_OP_SET_PIPELINE: case AGX_OP_SET_VIEWPORT: case AGX_OP_SET_SCISSOR: case AGX_OP_SET_TOPOLOGY: case AGX_OP_SET_VIEWPORT_N: case AGX_OP_SET_SCISSOR_N:
    case AGX_OP_SET_VERTEX_BUFFER: case AGX_OP_SET_INDEX_BUFFER: case AGX_OP_SET_SRV: case AGX_OP_SET_SAMPLER: case AGX_OP_SET_CBV:
    case AGX_OP_SET_BLEND_FACTOR: case AGX_OP_SET_SRV_BUF: case AGX_OP_SET_STENCIL_REF: case AGX_OP_SET_PSIMG: case AGX_OP_SET_OCCL:
        return 1;
    default:
        return 0;
    }
}

int agx_cl_drop_draw(agx_cl *cl, uint32_t pass_index, uint32_t draw_in_pass)
{
    uint32_t b, e, i, n = 0;

    if (!cl->closed || cl->error || pass_range(cl, pass_index, &b, &e) != 0)
        return -1;
    for (i = b + 1; i < e; i++) {
        if (!is_draw_op(&cl->ops[i]) || n++ != draw_in_pass)
            continue;
        memmove(&cl->ops[i], &cl->ops[i + 1], (size_t)(cl->count - i - 1) * sizeof cl->ops[0]);
        cl->count--;
        e--;
        if (cl->ops[e].u.end.draws)
            cl->ops[e].u.end.draws--;
        return 0;
    }
    return -1;
}

/* RSFIX: the identity of the state a SET_* op writes: two ops of one identity, the later one makes the earlier dead (the SET_ ops hold complete values: the root-constant shadow, a whole view).  UINT64_MAX = no
 * identity known (kept).  A both-stage CBV and a stage-only CBV of the same b register are different identities on purpose (cbv_supersede is a recording rule, not a replay rule) */
static uint64_t state_key(const agx_op *o)
{
    uint64_t k = (uint64_t)o->kind << 56;

    switch (o->kind) {
    case AGX_OP_SET_ROOT_SIG: case AGX_OP_SET_PIPELINE: case AGX_OP_SET_VIEWPORT: case AGX_OP_SET_SCISSOR: case AGX_OP_SET_TOPOLOGY: case AGX_OP_SET_INDEX_BUFFER:
    case AGX_OP_SET_BLEND_FACTOR: case AGX_OP_SET_STENCIL_REF: case AGX_OP_SET_OCCL:
        return k;
    case AGX_OP_SET_VERTEX_BUFFER: return k | o->u.vb.slot;
    case AGX_OP_SET_SRV: return k | (uint64_t)o->u.srv.param << 32 | o->u.srv.reg;
    case AGX_OP_SET_SAMPLER: return k | (uint64_t)o->u.sampler.param << 32 | o->u.sampler.reg;
    case AGX_OP_SET_CBV: return k | o->u.cbv.slot;
    case AGX_OP_SET_SRV_BUF: return k | o->u.srvb.reg;
    case AGX_OP_SET_VIEWPORT_N: return k | o->u.vpn.index;
    case AGX_OP_SET_SCISSOR_N: return k | o->u.scn.index;
    case AGX_OP_SET_PSIMG: return k | o->u.psimg.k;
    default: return UINT64_MAX;
    }
}

/* RSFIX: keep[i - (b + 1)] = 1 for the state ops in (b, at) that are in force at `at` (the last op of each identity); returns how many.  Without a table (no memory / over 256 identities) every state op is kept */
static uint32_t split_state_keep(const agx_cl *cl, uint32_t b, uint32_t at, uint8_t *keep)
{
    uint64_t seen[256];
    uint32_t ns = 0, nk = 0, i, j;

    for (i = at; i-- > b + 1; ) {
        uint64_t key;

        keep[i - (b + 1)] = 0;
        if (!is_state_op(&cl->ops[i]))
            continue;
        key = state_key(&cl->ops[i]);
        if (key != UINT64_MAX) {
            for (j = 0; j < ns && seen[j] != key; j++)
                ;
            if (j < ns)
                continue;                   /* a later op of this identity wins */
            if (ns < 256u)
                seen[ns++] = key;
        }
        keep[i - (b + 1)] = 1;
        nk++;
    }
    return nk;
}

int agx_cl_split_pass(agx_cl *cl, uint32_t pass_index, uint32_t first_draw_of_second)
{
    uint32_t b, e, i, at = 0, n = 0, nstate = 0, ndraws = 0, add, ex2;
    agx_op *ops;
    agx_pass_ex *x;
    uint8_t *keep = NULL;

    if (!cl->closed || cl->error || first_draw_of_second == 0 || pass_range(cl, pass_index, &b, &e) != 0)
        return -1;
    for (i = b + 1; i < e; i++) {
        if (is_draw_op(&cl->ops[i])) {
            if (n++ == first_draw_of_second)
                at = i;
            ndraws++;
        } else if (!at && is_state_op(&cl->ops[i])) {
            nstate++;
        }
    }
    if (!at)
        return -1;                          /* the pass has no such draw */
    if (at > b + 1 && (keep = (uint8_t *)malloc(at - b - 1)) != NULL)   /* RSFIX: only the state in force, not every op: a list that splits hundreds of times carried the whole history into each later pass (quadratic: 1 s a pass at 400 passes) */
        nstate = split_state_keep(cl, b, at, keep);
    add = 2 + nstate;                       /* END, BEGIN and a copy of every state op in front of the split (RSFIX: the ones in force) */
    if (cl->count + add > cl->cap) {
        uint32_t ncap = cl->cap;

        while (ncap < cl->count + add)
            ncap = ncap ? ncap * 2 : 32;
        ops = (agx_op *)realloc(cl->ops, (size_t)ncap * sizeof *ops);
        if (!ops) {
            free(keep);
            return -1;
        }
        cl->ops = ops;
        cl->cap = ncap;
    }
    if (cl->npex == cl->pexcap) {
        uint32_t ncap = cl->pexcap ? cl->pexcap * 2 : 4;
        agx_pass_ex *nx = (agx_pass_ex *)realloc(cl->pex, (size_t)ncap * sizeof *nx);

        if (!nx) {
            free(keep);
            return -1;
        }
        cl->pex = nx;
        cl->pexcap = ncap;
    }
    ops = cl->ops;
    ex2 = cl->npex++;
    cl->pex[ex2] = cl->pex[ops[b].u.begin.ex];
    x = &cl->pex[ex2];
    for (i = 0; i < x->num_rt; i++) {       /* the second pass loads what the first stored: no clears */
        x->rt_load[i] = AGX_LOAD_LOAD;
        memset(x->rt_clear[i], 0, sizeof x->rt_clear[i]);
    }
    x->depth_load = x->stencil_load = AGX_LOAD_LOAD;
    x->depth_clear = 0;
    x->stencil_clear = 0;
    memmove(&ops[at + add], &ops[at], (size_t)(cl->count - at) * sizeof ops[0]);
    cl->count += add;
    memset(&ops[at], 0, (size_t)add * sizeof ops[0]);
    ops[at].kind = AGX_OP_END_PASS;
    ops[at].u.end.draws = first_draw_of_second;
    ops[at + 1] = ops[b];
    ops[at + 1].u.begin.load_action = AGX_LOAD_LOAD;
    memset(ops[at + 1].u.begin.clear_rgba, 0, sizeof ops[at + 1].u.begin.clear_rgba);
    ops[at + 1].u.begin.ex = ex2;
    for (i = b + 1, n = 0; i < at; i++)
        if (keep ? keep[i - (b + 1)] : is_state_op(&ops[i]))
            ops[at + 2 + n++] = ops[i];
    free(keep);
    for (i = at + add; i < cl->count && ops[i].kind != AGX_OP_END_PASS; i++)
        ;
    if (i < cl->count)
        ops[i].u.end.draws = ndraws - first_draw_of_second;
    return 0;
}


/* PASSMERGE: a clear-only pass (BEGIN, barriers, END, no draw) of a list that is closed moves into the first later pass that touches the cleared targets, as that pass's load action (Clear instead of Load),
 * when that pass has every cleared target as an attachment (same_target) and everything between the two only draws into other memory: passes whose attachments and sampled textures do not overlap the
 * cleared allocations (gpu_va + size_bytes), state ops and barriers of other resources.  A copy, a dispatch, a query, a UAV / RW texture op or an indirect draw in between keeps the pass where it is.
 * (fold_clear_passes does the same for a clear-only pass that sits right in front of the next pass; this one skips over passes.) */
static int pm_ranges_hit(uint64_t a, uint64_t an, uint64_t b, uint64_t bn)
{
    if (an == 0 || bn == 0)
        return 1;                       /* unknown extent: assume it overlaps */
    return a < b + bn && b < a + an;
}

static int pm_target_hit(const agx_target *a, const agx_target *t)
{
    return (a->resource_id && a->resource_id == t->resource_id) || pm_ranges_hit(a->gpu_va, a->size_bytes, t->gpu_va, t->size_bytes);
}

/* the clear-only pass at ops[b..e]: its cleared targets (colour: ct[], depth / stencil: the dsv), 0 when it is not a plain clear-only pass */
static int pm_clear_targets(const agx_cl *cl, uint32_t b, uint32_t e, const agx_pass_ex *p, agx_target ct[AGX_SCENE_MAX_RT], uint32_t cj[AGX_SCENE_MAX_RT], uint32_t *nct, int *zc)
{
    uint32_t i;

    if (p->nofold || pass_is_load_resolve(p) || cl->ops[e].u.end.draws != 0)
        return 0;
    for (i = b + 1; i < e; i++)
        if (cl->ops[i].kind != AGX_OP_BARRIER)
            return 0;
    *nct = 0;
    for (i = 0; i < p->num_rt; i++) {
        if (p->rt_load[i] != AGX_LOAD_CLEAR)
            continue;
        if (p->rt[i].ms.samples > 1 || p->rt[i].fresh)
            return 0;
        ct[*nct] = p->rt[i];
        cj[(*nct)++] = i;
    }
    *zc = p->has_dsv && (p->depth_load == AGX_LOAD_CLEAR || p->stencil_load == AGX_LOAD_CLEAR);
    if (*zc && (p->dsv.ms.samples > 1 || p->dsv.ro_depth))
        return 0;
    return *nct != 0 || *zc;
}

static void merge_clear_passes_late(agx_cl *cl)
{
    uint32_t b, again = 1;

    while (again) {
        again = 0;
        for (b = 0; b < cl->count && !again; b++) {
            agx_target ct[AGX_SCENE_MAX_RT];
            uint32_t cj[AGX_SCENE_MAX_RT], nct, e, i, k, skipped = 0, nb = 0;
            int zc = 0, found = 0, blocked = 0;
            agx_pass_ex *p, *n = NULL;
            uint32_t nbegin = 0;

            if (cl->ops[b].kind != AGX_OP_BEGIN_PASS)
                continue;
            for (e = b + 1; e < cl->count && cl->ops[e].kind != AGX_OP_END_PASS; e++)
                ;
            if (e >= cl->count)
                break;
            p = &cl->pex[cl->ops[b].u.begin.ex];
            if (!pm_clear_targets(cl, b, e, p, ct, cj, &nct, &zc))
                continue;
            for (i = e + 1; i < cl->count && !found && !blocked; i++) {
                const agx_op *o = &cl->ops[i];

                switch (o->kind) {
                case AGX_OP_END_PASS: case AGX_OP_SET_ROOT_SIG: case AGX_OP_SET_PIPELINE: case AGX_OP_SET_VIEWPORT: case AGX_OP_SET_SCISSOR: case AGX_OP_SET_TOPOLOGY:
                case AGX_OP_SET_VERTEX_BUFFER: case AGX_OP_SET_INDEX_BUFFER: case AGX_OP_SET_SAMPLER: case AGX_OP_SET_CBV: case AGX_OP_SET_BLEND_FACTOR: case AGX_OP_SET_STENCIL_REF:
                case AGX_OP_SET_VIEWPORT_N: case AGX_OP_SET_SCISSOR_N:
                    break;
                case AGX_OP_DRAW: case AGX_OP_DRAW_INDEXED:
                    blocked = o->u.draw.ind_va != 0 || o->u.draw.ind_count_va != 0;
                    break;
                case AGX_OP_BARRIER:
                    for (k = 0; k < nct; k++)
                        blocked |= o->u.barrier.resource_id == 0 || o->u.barrier.resource_id == ct[k].resource_id;
                    if (zc)
                        blocked |= o->u.barrier.resource_id == 0 || o->u.barrier.resource_id == p->dsv.resource_id;
                    break;
                case AGX_OP_SET_SRV:
                    for (k = 0; k < nct; k++)
                        blocked |= !o->u.srv.srv.null_view && (o->u.srv.srv.resource_id == ct[k].resource_id || pm_ranges_hit(o->u.srv.srv.gpu_va, o->u.srv.srv.size_bytes, ct[k].gpu_va, ct[k].size_bytes));
                    if (zc)
                        blocked |= !o->u.srv.srv.null_view && (o->u.srv.srv.resource_id == p->dsv.resource_id || pm_ranges_hit(o->u.srv.srv.gpu_va, o->u.srv.srv.size_bytes, p->dsv.gpu_va, p->dsv.size_bytes));
                    break;
                case AGX_OP_SET_SRV_BUF:
                    blocked = 1;     /* a buffer view of unknown extent here: not analysed */
                    break;
                case AGX_OP_BEGIN_PASS: {
                    agx_pass_ex *q = &cl->pex[o->u.begin.ex];
                    int touch = 0, all = 1, ok = 1;

                    for (k = 0; k < nct; k++) {
                        uint32_t j, hit = 0;

                        for (j = 0; j < q->num_rt; j++) {
                            if (same_target(&q->rt[j], &ct[k])) { hit = 1; ok &= q->rt_load[j] == AGX_LOAD_LOAD && q->rt[j].ms.samples <= 1 && !q->rt[j].fresh; }
                            else if (pm_target_hit(&q->rt[j], &ct[k])) blocked = 1;
                        }
                        if (q->has_dsv && !same_target(&q->dsv, &ct[k]) && pm_target_hit(&q->dsv, &ct[k]))
                            blocked = 1;
                        touch |= hit;
                        all &= hit;
                    }
                    if (zc) {
                        uint32_t j, hit = 0;

                        for (j = 0; j < q->num_rt; j++)
                            if (pm_target_hit(&q->rt[j], &p->dsv))
                                blocked = 1;
                        if (q->has_dsv && same_target(&q->dsv, &p->dsv)) {
                            hit = 1;
                            ok &= !q->dsv.ro_depth && (p->depth_load != AGX_LOAD_CLEAR || q->depth_load == AGX_LOAD_LOAD) && (p->stencil_load != AGX_LOAD_CLEAR || q->stencil_load == AGX_LOAD_LOAD);
                        } else if (q->has_dsv && pm_target_hit(&q->dsv, &p->dsv))
                            blocked = 1;
                        touch |= hit;
                        all &= hit;
                    }
                    if (touch && !blocked) {
                        if (all && ok) { found = 1; n = q; nbegin = i; }
                        else blocked = 1;
                    } else if (!blocked)
                        skipped++;
                    break;
                }
                default:                 /* copies, queries, dispatches, UAV / RW texture ops, occlusion, immediates, NOPs: not analysed */
                    blocked = 1;
                    break;
                }
            }
            (void)nb;
            if (!found || blocked)
                continue;
            for (k = 0; k < nct; k++) {
                uint32_t j;

                for (j = 0; j < n->num_rt; j++)
                    if (same_target(&n->rt[j], &ct[k])) {
                        n->rt_load[j] = AGX_LOAD_CLEAR;
                        memcpy(n->rt_clear[j], p->rt_clear[cj[k]], sizeof n->rt_clear[0]);
                    }
            }
            if (p->depth_load == AGX_LOAD_CLEAR) { n->depth_load = AGX_LOAD_CLEAR; n->depth_clear = p->depth_clear; }
            if (p->stencil_load == AGX_LOAD_CLEAR) { n->stencil_load = AGX_LOAD_CLEAR; n->stencil_clear = p->stencil_clear; }
            if (n->num_rt && n->rt_load[0] == AGX_LOAD_CLEAR) {
                cl->ops[nbegin].u.begin.load_action = AGX_LOAD_CLEAR;
                memcpy(cl->ops[nbegin].u.begin.clear_rgba, n->rt_clear[0], sizeof cl->ops[nbegin].u.begin.clear_rgba);
            }
            {   /* remove BEGIN (b) and END (e); the barriers between stay */
                uint32_t w = b, r;

                for (r = b + 1; r < e; r++)
                    cl->ops[w++] = cl->ops[r];
                for (r = e + 1; r < cl->count; r++)
                    cl->ops[w++] = cl->ops[r];
                cl->count = w;
            }
            g_pm_moved++;
            g_pm_skipped += skipped;
            again = 1;
        }
    }
    for (b = 0; b < cl->count; b++)                                  /* what is left: a clear-only pass in a closed list */
        if (cl->ops[b].kind == AGX_OP_BEGIN_PASS) {
            uint32_t e;

            for (e = b + 1; e < cl->count && cl->ops[e].kind != AGX_OP_END_PASS; e++)
                ;
            if (e < cl->count && cl->ops[e].u.end.draws == 0)
                g_pm_left++;
            b = e;
        }
}

int agx_cl_close(agx_cl *cl)
{
    if (cl->closed)
        return cl->error ? -1 : 0;
    if (!cl->error)
        end_pass(cl);
    if (!cl->error && cl->pass_merge)
        merge_clear_passes_late(cl);
    cl->closed = 1;
    return cl->error ? -1 : 0;
}

uint32_t agx_cl_pass_count(const agx_cl *cl)
{
    uint32_t n = 0;

    for (uint32_t i = 0; i < cl->count; i++)
        if (cl->ops[i].kind == AGX_OP_BEGIN_PASS)
            n++;
    return n;
}

int agx_cl_get_pass(const agx_cl *cl, uint32_t index, agx_ir_pass *out)
{
    uint32_t n = 0;

    for (uint32_t i = 0; i < cl->count; i++) {
        uint32_t j;

        if (cl->ops[i].kind != AGX_OP_BEGIN_PASS)
            continue;
        if (n++ != index)
            continue;
        memset(out, 0, sizeof *out);
        out->target = cl->ops[i].u.begin.target;
        out->load_action = cl->ops[i].u.begin.load_action;
        memcpy(out->clear_rgba, cl->ops[i].u.begin.clear_rgba, sizeof out->clear_rgba);
        out->ex = cl->pex[cl->ops[i].u.begin.ex];
        out->first_op = i;
        out->cl = cl;
        out->pass_index = index;
        for (j = i + 1; j < cl->count && cl->ops[j].kind != AGX_OP_END_PASS; j++) {
            switch (cl->ops[j].kind) {
            case AGX_OP_SET_VIEWPORT: out->has_viewport = 1; out->viewport = cl->ops[j].u.viewport; break;
            case AGX_OP_SET_SCISSOR: out->has_scissor = 1; out->scissor = cl->ops[j].u.scissor; break;
            case AGX_OP_SET_VERTEX_BUFFER:
                if (cl->ops[j].u.vb.slot == 0) { out->has_vb = 1; out->vb = cl->ops[j].u.vb; }
                break;
            case AGX_OP_SET_TOPOLOGY: out->has_topology = 1; out->topology = cl->ops[j].u.topology; break;
            default: break;
            }
            if (cl->ops[j].kind == AGX_OP_DRAW || cl->ops[j].kind == AGX_OP_DRAW_INDEXED) {
                out->draw.vertex_count = cl->ops[j].u.draw.vertex_count;
                out->draw.instance_count = cl->ops[j].u.draw.instance_count;
                out->draw.first_vertex = cl->ops[j].u.draw.first_vertex;
                out->draw.first_instance = cl->ops[j].u.draw.first_instance;
                out->last_draw_indexed = cl->ops[j].kind == AGX_OP_DRAW_INDEXED;
                out->draw_count++;
            }
            if (cl->ops[j].kind == AGX_OP_SET_PIPELINE) {
                out->has_pipeline = 1;
                out->pipeline = cl->ops[j].u.pipeline;
            }
        }
        out->op_count = (j < cl->count ? j + 1 : j) - i;
        return 0;
    }
    return -1;
}

void agx_render_record_from_pass(agx_cmd_render *r, const agx_ir_pass *p, const agx_pass_gpu *g)
{
    memset(r, 0, sizeof *r);
    r->hdr.render_barrier = AGX_SUBMIT_NO_BARRIER;
    r->hdr.compute_barrier = AGX_SUBMIT_NO_BARRIER;
    r->vdm_stream = g->vdm_stream;
    r->state = g->state;
    r->shaders = g->shaders;
    r->color.va = p->target.gpu_va;
    r->color.size_bytes = p->target.size_bytes;
    r->color.width = p->target.width;
    r->color.height = p->target.height;
    r->color.pitch_bytes = p->target.pitch_bytes;
    r->color.format = p->target.format;
    r->color.samples = 1;
    r->color.layers = 1;
    r->color.layout = p->target.layout;
    if (p->ex.num_rt == 0 && p->ex.has_dsv) {
        /* GG2SPEC A (AGX_GG_ZONLY): a pass with no colour target is submitted with its depth plane named in the record's target descriptor: the descriptor must be valid (a 4-byte format, a compressed layout, the plane's own VA and
         * extent; the validator of the core is unchanged) and the invalidate after the job covers the plane the GPU writes.  The user block's size words equal the plane's size (the generator wrote the DSV extent) */
        /* KREJ: a D16 plane (DXGI 55, resource R16_TYPELESS 53) has 2 bytes per pixel, and its allocation is smaller than width * height * 4: a 4-byte descriptor over it was refused by the validator (E_TARGET, size below
         * pitch * height: 415 of test_depth_bias's passes on the M5). The descriptor names the plane as a 2-byte format; the pass writes no colour (rule nocolour_attach, colour mask 0) */
        const int d16 = p->target.dxgi_format == 55u || p->target.dxgi_format == 53u;   /* D16_UNORM, or its R16_TYPELESS resource */

        r->color.format = d16 ? AGX_FMT_R16_FLOAT : AGX_FMT_RGBA8_UNORM;
        r->color.pitch_bytes = p->target.width * (d16 ? 2u : AGX_FMT_BYTES_PER_PIXEL_RGBA8);
        if (r->color.layout == 0)
            r->color.layout = AGX_LAYOUT_COMPRESSED;
    }
    if (p->ex.num_rt == 0 && !p->ex.has_dsv && g->noatt.size_bytes)
        r->color = g->noatt;              /* CAPIMPL4 P2: no attachment (g4_psuav_noatt): the generator's descriptor */
    r->bg_program_off = g->bg_program_off;
    r->eot_program_off = g->eot_program_off;
    memcpy(r->clear_rgba, p->clear_rgba, sizeof r->clear_rgba);   /* float bits as written */
    r->load_action = p->load_action;
    r->utile_w = g->utile_w;
    r->utile_h = g->utile_h;
}

size_t agx_pass_record_fmt(char *buf, size_t cap, const void *blob, size_t len, uint32_t pass)
{
    agx_submit_hdr h;
    agx_cmd_render r;
    const size_t off = sizeof h + (size_t)pass * AGX_RENDER_REC_BYTES;
    int n;

    if (!buf || cap == 0)
        return 0;
    buf[0] = 0;
    if (!blob || len < sizeof h)
        return 0;
    agx_abi_copy(&h, blob, sizeof h);
    if (h.magic != AGX_SUBMIT_MAGIC || (h.flags & AGX_SUBMIT_FLAGS_COMPUTE) || pass >= h.pass_count || off + sizeof r > len)
        return 0;
    agx_abi_copy(&r, (const unsigned char *)blob + off, sizeof r);
    n = snprintf(buf, cap, "target 0x%llx+0x%llx %ux%u pitch %u fmt %u layout %u load %u stream 0x%llx+0x%x state 0x%llx+0x%x shaders 0x%llx+0x%x barrier %u",
                 (unsigned long long)r.color.va, (unsigned long long)r.color.size_bytes, r.color.width, r.color.height, r.color.pitch_bytes, r.color.format, r.color.layout, r.load_action,
                 (unsigned long long)r.vdm_stream.va, r.vdm_stream.size, (unsigned long long)r.state.va, r.state.size, (unsigned long long)r.shaders.va, r.shaders.size, (unsigned)r.hdr.render_barrier);
    if (n < 0)
        return 0;
    return (size_t)n < cap ? (size_t)n : cap - 1;
}

int agx_submit_from_cl(const agx_cl *cl, agx_pass_gen_fn gen, void *gen_user, uint64_t usc_exec_base,
                       void *buf, size_t cap, size_t *out_size, int *gen_status)
{
    return agx_submit_from_cl_passes(cl, 0, agx_cl_pass_count(cl), gen, gen_user, usc_exec_base, buf, cap, out_size, gen_status);
}

/* the passes [first, first + count) of the list in one blob (INTEGRATION.md 034: the front submits a multi-pass list one pass per blob, the generator places one pass at a time) */
int agx_submit_from_cl_passes(const agx_cl *cl, uint32_t first, uint32_t count, agx_pass_gen_fn gen, void *gen_user, uint64_t usc_exec_base,
                              void *buf, size_t cap, size_t *out_size, int *gen_status)
{
    return agx_submit_from_cl_chain(cl, first, count, gen, gen_user, usc_exec_base, buf, cap, out_size, gen_status, 0, 0, NULL, NULL);
}

/* CHAINBLOB: the same, but a generator status `stop_a` / `stop_b` (non-zero) at a pass AFTER the first ends the blob in front of that pass instead of failing it: *consumed = the passes in the blob
 * (the blob is complete and valid), *failed = the index of the pass that stopped it (first + *consumed).  At the first pass the status is the failure as before (-2, *gen_status).  A pass that
 * failed after the generator placed passes before it leaves their memory placed: the caller releases it or submits the shortened blob. */
int agx_submit_from_cl_chain(const agx_cl *cl, uint32_t first, uint32_t count, agx_pass_gen_fn gen, void *gen_user, uint64_t usc_exec_base,
                             void *buf, size_t cap, size_t *out_size, int *gen_status, int stop_a, int stop_b, uint32_t *consumed, uint32_t *failed)
{
    agx_submit_builder b;
    uint32_t n = agx_cl_pass_count(cl), i;
    agx_ir_pass prev_pass;

    memset(&prev_pass, 0, sizeof prev_pass);
    if (gen_status)
        *gen_status = 0;
    if (!cl->closed || cl->error)
        return -3;
    if (n == 0 || count == 0 || first >= n)
        return -4;
    if (count > n - first)
        count = n - first;
    n = first + count;
    if (agx_submit_begin(&b, buf, cap, usc_exec_base) != 0)
        return -1;
    for (i = first; i < n; i++) {
        agx_ir_pass p;
        agx_pass_gpu g;
        agx_cmd_render r;
        int gs;

        agx_cl_get_pass(cl, i, &p);
        if (!gen)
            return -2;
        memset(&g, 0, sizeof g);
        gs = gen(gen_user, &p, &g);
        if (gs) {
            if (gen_status)
                *gen_status = gs;
            if (i > first && ((stop_a && gs == stop_a) || (stop_b && gs == stop_b))) {
                if (failed)
                    *failed = i;
                n = i;                                   /* the blob ends in front of pass i */
                break;
            }
            return -2;
        }
        agx_render_record_from_pass(&r, &p, &g);
        /* a pass on the same colour target as the one before it must wait for it */
        if (i > first && prev_pass.target.gpu_va == p.target.gpu_va && prev_pass.target.resource_id == p.target.resource_id)
            r.hdr.render_barrier = (uint16_t)(i - first - 1u);   /* the index inside the blob (first = 0: the list index, as always) */
        if (agx_submit_add_render(&b, &r, g.user) != 0)
            return -1;
        prev_pass = p;
    }
    if (consumed)
        *consumed = n - first;
    return agx_submit_finish(&b, out_size) == 0 ? 0 : -1;
}
