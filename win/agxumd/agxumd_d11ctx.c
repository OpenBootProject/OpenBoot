// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_d11ctx.c - the immediate context of the native D3D11 UMD: hazard tracker (H1-H7), flush and the list-to-fence map, copies through the tracker, clears, queries on the list model
 * (D3D11-UMD-NOTES.md N2.2, N2.3, N2.5, N2.4 "Copies" / "Clears").  Portable: no Windows header.  The state shadow, predraw and the PSO cache are T3 (agxumd_d11state.c). */
#include <stdlib.h>
#include <string.h>
#include "agxumd_skip.h"
#include "agxumd_d11ctx.h"
#include "agxumd_gen1.h"
#include "agxumd_d11state.h"
#include "agxumd_gg.h"
#include "agxumd_lat3.h"
#include "agxumd_ledger.h"

#define THRESH_OPS    8192u
#define THRESH_PASSES 32u
#define SUMMARY_EVERY 1024u

#define CLOG(c, ...) do { if ((c)->log) (c)->log(__VA_ARGS__); } while (0)

static const char *const g_reason_name[AGX_D11_FLUSH_REASONS] = {
    "flush", "present", "map", "query", "fence", "h1", "h2", "h4", "setmode", "resolve", "chunks", "threshold", "destroy"
};

static void flist_error(void *user, int err)
{
    agx_d11_ctx *ctx = (agx_d11_ctx *)user;

    ctx->flist_errors++;
    agx_skip_note(AGX_SK_FLUSH_LIST_ERR);
    CLOG(ctx, "d3d11 flush: command list error %d (counted, no device error)", err);
}

int agx_d11_ctx_init(agx_d11_ctx *ctx, agx_d3d11_dev *dev, agx_d11_dev *d11, agx_front *front, agx_d3d11_log_fn log)
{
    memset(ctx, 0, sizeof *ctx);
    ctx->dev = dev;
    ctx->front = front;
    ctx->k = agx_d3d11_dev_kmt(dev);
    ctx->kctx = agx_d3d11_dev_ctx(dev);
    ctx->d11 = d11;
    ctx->log = log;
    ctx->list_id = 1;
    ctx->kind = AGX_D11_KIND_NONE;
    ctx->st.dirty = AGX_D11_D_ALL;
    if (d11)
        d11->open_list = ctx->list_id;
    agx_flist_init(&ctx->list, front, flist_error, ctx);
    ctx->list.soft_errors = 1;                      /* GG1 item 8 */
    ctx->captouched = 1024;
    ctx->touched = (agx_d11_ident **)malloc(ctx->captouched * sizeof *ctx->touched);
    ctx->captchunks = 16;
    ctx->tchunks = (agx_d11_chunk **)malloc(ctx->captchunks * sizeof *ctx->tchunks);
    if (!ctx->touched || !ctx->tchunks) {
        agx_d11_ctx_fini(ctx);
        return -1;
    }
    /* H7: a PRE op of a later list may only run inside the next agx_front_execute after async_settle; AsyncDeep (Busy bit 1) builds while the previous submission runs */
    if (agx_kmt_knob("AGXUMD_BUSY", "Busy", AGXUMD_DEF_BUSY) & 2)
        CLOG(ctx, "d3d11: Busy bit 1 (AsyncDeep) breaks the PRE-op order of D3D11-UMD-NOTES H7");
    return 0;
}

void agx_d11_ctx_fini(agx_d11_ctx *ctx)
{
    free(ctx->touched);
    free(ctx->tchunks);
    free(ctx->after_flush);
    ctx->touched = NULL;
    ctx->tchunks = NULL;
    ctx->after_flush = NULL;
    ctx->ntouched = ctx->ntchunks = ctx->nafter_flush = 0;
    agx_flist_free(&ctx->list);
}

/* ------------------------------------------------------------------------------------------------ */
/* list-to-fence map                                                                                 */
/* ------------------------------------------------------------------------------------------------ */

uint64_t agx_d11_fence_of_list(const agx_d11_ctx *ctx, uint32_t list_id)
{
    uint64_t oldest = 0;
    uint32_t i;
    int have = 0;

    if (list_id == 0)
        return 0;
    if (ctx->lf[list_id & 63u].list_id == list_id)
        return ctx->lf[list_id & 63u].fence;
    /* left the ring: older than every list in it, fences are monotonic, so the oldest fence of the ring is a safe upper bound */
    for (i = 0; i < 64; i++) {
        if (ctx->lf[i].list_id == 0)
            continue;
        if (!have || ctx->lf[i].fence < oldest)
            oldest = ctx->lf[i].fence;
        have = 1;
    }
    return oldest;
}

int agx_d11_list_done(agx_d11_ctx *ctx, uint32_t list_id)
{
    if (list_id == 0)
        return 1;
    if (list_id >= ctx->list_id)
        return 0;                                    /* still open */
    return agx_d3d11_dev_fence_done(ctx->dev, agx_d11_fence_of_list(ctx, list_id));
}

/* ------------------------------------------------------------------------------------------------ */
/* flush (N2.3)                                                                                      */
/* ------------------------------------------------------------------------------------------------ */

void agx_d11_flush(agx_d11_ctx *ctx, uint32_t reason)
{
    agx_flist *lp = &ctx->list;
    uint64_t fence;
    uint32_t dropped = 0, i;

    if (reason >= AGX_D11_FLUSH_REASONS)
        reason = AGX_D11_FR_FLUSH;
    if (ctx->list.cl.count == 0) {                   /* step 1: nothing recorded */
        ctx->flush_empty++;
        ctx->kind = AGX_D11_KIND_NONE;
        for (i = 0; i < ctx->ntouched; i++)          /* nothing recorded: no recorded op references what the list touched, so it is not "in the open list" and needs no fence */
            ctx->touched[i]->use_list = 0;
        for (i = 0; i < ctx->ntchunks; i++)
            ctx->tchunks[i]->use_list = 0;
        ctx->ntouched = ctx->ntchunks = 0;
        ctx->ops_since_flush = ctx->passes_since_flush = 0;
        if (ctx->d11)
            agx_d11_dev_retire_drain(ctx->d11);
        agx_d11_run_after_flush(ctx);
        return;
    }
    ctx->flush_count[reason]++;
    ctx->flush_total++;
    ctx->ops_total += ctx->ops_since_flush;
    ctx->passes_total += ctx->passes_since_flush;
    if (AGX_UL_ON())                                 /* NATIVE-PERF S0: the pass-end reason of every flush that executes a list */
        agx_ul_flush(reason, g_reason_name[reason], ctx->ops_since_flush, ctx->passes_since_flush);
    /* step 2 */
    fence = agx_d3d11_dev_fence_mark(ctx->dev);
    (void)agx_flist_close(lp);
    if (lp->cl.error || lp->refused) {
        dropped = 1;                                 /* agx_front_execute skips an errored list silently: count it here */
        agx_skip_note(AGX_SK_FLUSH_REC_REFUSED);
        CLOG(ctx, "d3d11 flush: list %u refused while recording (reason %s)", (unsigned)ctx->list_id, g_reason_name[reason]);
    } else {
        agx_lat3_enter();                            /* PERF8: the LAT3 line of the D3D11 flush (switch AGXUMD_LATLOG, default off) */
        const unsigned cpu0 = agx_kmt_cpu_now();   /* PERF9 HOMECPU */
        dropped = agx_front_execute(ctx->front, ctx->kctx, &lp, 1, &fence);
        agx_lat3_exit(NULL, NULL);
        if (agx_gg_bits() & AGX_GG_HOMECPU)
            agx_kmt_home_cpu(cpu0);          /* PERF9: the thread was moved by the scheduler during the flush: see agx_kmt_home_cpu */
        if (dropped) {                               /* LEDGER1.md: only a dropped list counts (P190's 2481 were every executed list), with the form it failed on */
            agx_skip_note_why(AGX_SK_FLUSH_FRONT_REFUSED, agx_front_drop_why(ctx->front));
            CLOG(ctx, "d3d11 flush: list %u refused by the front (reason %s)", (unsigned)ctx->list_id, g_reason_name[reason]);
        }
    }
    if (dropped)
        ctx->flush_refused++;                        /* no device error: a removed device would crash-loop DWM (D.21) */
    agx_d3d11_dev_set_fence_mark(ctx->dev, fence);
    fence = agx_d3d11_dev_fence_mark(ctx->dev);
    /* step 3: stamp */
    for (i = 0; i < ctx->ntouched; i++) {
        agx_d11_ident *id = ctx->touched[i];

        id->busy_fence = fence;
        if (id->use_bits & (AGX_D11_U_GW | AGX_D11_U_POST_W))
            id->wfence = fence;
    }
    for (i = 0; i < ctx->ntchunks; i++)
        ctx->tchunks[i]->busy_fence = fence;
    ctx->lf[ctx->list_id & 63u].list_id = ctx->list_id;
    ctx->lf[ctx->list_id & 63u].fence = fence;
    /* step 4 */
    agx_flist_reset(lp);
    ctx->list_id++;
    ctx->kind = AGX_D11_KIND_NONE;
    ctx->ntouched = ctx->ntchunks = 0;
    ctx->ops_since_flush = ctx->passes_since_flush = 0;
    agx_d11_state_dirty_all(&ctx->st);              /* N2.3 step 4: the next list knows no state (T3 setters) */
    if (ctx->d11)
        ctx->d11->open_list = ctx->list_id;
    /* step 5: the retire FIFO (the deferred core destroys of N2.4 step 7 are T3's: they register in after_flush) */
    if (ctx->d11)
        agx_d11_dev_retire_drain(ctx->d11);
    agx_d11_run_after_flush(ctx);                    /* N2.4 step 7: deferred core destroys of the state objects (T3) */
    /* step 6 */
    if (ctx->flush_total % SUMMARY_EVERY == 0) {
        const uint32_t *c = ctx->flush_count;

        CLOG(ctx, "d3d11 flush: %u (flush %u present %u map %u query %u fence %u h1 %u h2 %u kind %u ops %u passes %u chunks %u setmode %u resolve %u)", (unsigned)ctx->flush_total,
             (unsigned)c[AGX_D11_FR_FLUSH], (unsigned)c[AGX_D11_FR_PRESENT], (unsigned)c[AGX_D11_FR_MAP], (unsigned)c[AGX_D11_FR_QUERY], (unsigned)c[AGX_D11_FR_FENCE],
             (unsigned)c[AGX_D11_FR_H1], (unsigned)c[AGX_D11_FR_H2], (unsigned)c[AGX_D11_FR_H4], (unsigned)ctx->ops_total, (unsigned)ctx->passes_total,
             (unsigned)c[AGX_D11_FR_CHUNKS], (unsigned)c[AGX_D11_FR_SETMODE], (unsigned)c[AGX_D11_FR_RESOLVE]);
    }
}

void agx_d11_fence_flush(agx_d11_ctx *ctx)
{
    agx_d11_flush(ctx, AGX_D11_FR_FENCE);
}

void agx_d11_raw_hazard(agx_d11_ctx *ctx)
{
    ctx->raw_hazards++;
}

void agx_d11_op_recorded(agx_d11_ctx *ctx, uint32_t passes)
{
    ctx->ops_since_flush++;
    ctx->passes_since_flush += passes;
    if (ctx->ops_since_flush > THRESH_OPS || ctx->passes_since_flush > THRESH_PASSES)
        agx_d11_flush(ctx, AGX_D11_FR_THRESHOLD);
}

/* ------------------------------------------------------------------------------------------------ */
/* the tracker (N2.2)                                                                                */
/* ------------------------------------------------------------------------------------------------ */

/* the flush reason the access needs before it may be recorded, or -1 */
static int hazard_reason(uint32_t bits, uint32_t access)
{
    switch (access) {
    case AGX_D11_A_GR:
        return (bits & AGX_D11_U_POST_W) ? AGX_D11_FR_H1 : -1;                       /* H1 */
    case AGX_D11_A_GW:
        return (bits & (AGX_D11_U_POST_W | AGX_D11_U_POST_R)) ? AGX_D11_FR_H1 : -1;  /* H1, H1b */
    case AGX_D11_A_PRE_R:
        if (bits & AGX_D11_U_POST_W)
            return AGX_D11_FR_H1;
        return (bits & AGX_D11_U_GW) ? AGX_D11_FR_H2 : -1;                           /* H2: the PRE op would read before the GPU wrote it */
    case AGX_D11_A_PRE_W:
        if (bits & (AGX_D11_U_POST_W | AGX_D11_U_POST_R))
            return AGX_D11_FR_H1;
        return (bits & (AGX_D11_U_GR | AGX_D11_U_GW)) ? AGX_D11_FR_H2 : -1;          /* H2: it would land before the GPU work that reads / writes it */
    default:
        return -1;                                                                   /* H3: POST_R / POST_W never flush before */
    }
}

static uint32_t access_bit(uint32_t access)
{
    switch (access) {
    case AGX_D11_A_GR: return AGX_D11_U_GR;
    case AGX_D11_A_GW: return AGX_D11_U_GW;
    case AGX_D11_A_PRE_R: case AGX_D11_A_PRE_W: return AGX_D11_U_PRE;
    case AGX_D11_A_POST_R: return AGX_D11_U_POST_R;
    default: return AGX_D11_U_POST_W;
    }
}

void agx_d11_touch(agx_d11_ctx *ctx, agx_d11_ident *id, uint32_t access)
{
    int pass;

    if (!id)
        return;
    if (!ctx->rtbind_nomark)
        id->gpu_touched = 1;
    for (pass = 0; pass < 2; pass++) {
        int why;

        if (id->use_list != ctx->list_id) {
            id->use_list = ctx->list_id;
            id->use_bits = 0;
            if (ctx->ntouched == ctx->captouched) {
                agx_d11_ident **n = (agx_d11_ident **)realloc(ctx->touched, ctx->captouched * 2u * sizeof *n);

                if (!n)
                    return;                          /* out of memory: the identity stays unregistered, the list still runs */
                ctx->touched = n;
                ctx->captouched *= 2u;
            }
            ctx->touched[ctx->ntouched++] = id;
        }
        why = hazard_reason(id->use_bits, access);
        if (why < 0)
            break;
        agx_d11_flush(ctx, (uint32_t)why);           /* the list is new now: the identity registers again and no rule can fire */
    }
    id->use_bits |= access_bit(access);
}

void agx_d11_touch_chunk(agx_d11_ctx *ctx, agx_d11_chunk *chunk)
{
    if (!chunk || chunk->use_list == ctx->list_id)
        return;
    chunk->use_list = ctx->list_id;
    if (ctx->ntchunks == ctx->captchunks) {
        agx_d11_chunk **n = (agx_d11_chunk **)realloc(ctx->tchunks, ctx->captchunks * 2u * sizeof *n);

        if (!n)
            return;
        ctx->tchunks = n;
        ctx->captchunks *= 2u;
    }
    ctx->tchunks[ctx->ntchunks++] = chunk;
}

/* H4 */
void agx_d11_set_kind(agx_d11_ctx *ctx, uint32_t kind)
{
    if (ctx->kind != AGX_D11_KIND_NONE && ctx->kind != kind)
        agx_d11_flush(ctx, AGX_D11_FR_H4);
    ctx->kind = kind;
}

/* two identities of one op: a flush caused by the second touch leaves the first one registered in the executed list, so both register again */
static void touch2(agx_d11_ctx *ctx, agx_d11_ident *a, uint32_t aa, agx_d11_ident *b, uint32_t ba)
{
    uint32_t lid;

    do {
        lid = ctx->list_id;
        agx_d11_touch(ctx, a, aa);
        agx_d11_touch(ctx, b, ba);
    } while (lid != ctx->list_id);
}

/* H5 */
int agx_d11_h5_check(agx_d11_ctx *ctx, const agx_d11_ident *srv, uint32_t slot, const agx_d11_ident *const *attach, uint32_t nattach)
{
    uint32_t i;

    if (!srv)
        return 0;
    for (i = 0; i < nattach; i++)
        if (attach[i] == srv)
            break;
    if (i == nattach)
        return 0;
    ctx->skipped_draws++;
    for (i = 0; i < ctx->nh5_seen; i++)
        if (ctx->h5_seen[i].id == srv->id && ctx->h5_seen[i].slot == slot)
            return 1;
    if (ctx->nh5_seen < sizeof ctx->h5_seen / sizeof ctx->h5_seen[0]) {
        ctx->h5_seen[ctx->nh5_seen].id = srv->id;
        ctx->h5_seen[ctx->nh5_seen].slot = slot;
        ctx->nh5_seen++;
    }
    CLOG(ctx, "d3d11 hazard H5: identity %u is bound as SRV slot %u and as an attachment of the same draw: the draw is skipped (the core refuses a pass that samples its own target)", (unsigned)srv->id,
         (unsigned)slot);
    return 1;
}

/* H4 + H6 */
void agx_d11_dispatch_prep(agx_d11_ctx *ctx, agx_d11_ident *const *uavs, uint32_t nuav)
{
    uint32_t i;

    agx_d11_set_kind(ctx, AGX_D11_KIND_COMPUTE);
    for (i = 0; i < nuav; i++) {
        agx_d11_ident *u = uavs[i];
        uint32_t lid = ctx->list_id;
        int prior;

        if (!u)
            continue;
        prior = u->use_list == lid && (u->use_bits & AGX_D11_U_GW) != 0;
        agx_d11_touch(ctx, u, AGX_D11_A_GW);
        if (prior && lid == ctx->list_id)
            agx_flist_barrier(&ctx->list, u->id, AGX_D11_ST_UAV, AGX_D11_ST_UAV);
    }
}

/* ------------------------------------------------------------------------------------------------ */
/* copies and clears                                                                                 */
/* ------------------------------------------------------------------------------------------------ */

int agx_d11_ident_target(const agx_d11_ident *id, agx_target *out)
{
    const agx_gen1_rtfmt *rf;

    if (!id || !out)
        return -1;
    memset(out, 0, sizeof *out);
    out->gpu_va = id->va;
    out->size_bytes = id->size;
    out->width = id->width;
    out->height = id->height;
    out->pitch_bytes = id->pitch;
    rf = agx_gen1_rt_format(id->dxgi_format);
    out->format = rf ? agx_gen1_rt_abi(rf) : agx_gen1_zs_class(id->dxgi_format) ? AGX_FMT_D32_FLOAT : AGX_FMT_RGBA8_UNORM;   /* as agx_target_from_resource */
    out->dxgi_format = id->dxgi_format;
    out->resource_id = id->id;
    out->layout = id->layout;
    out->linrt = id->linrt;
    out->nocomp = id->nocomp;                /* TYPELESS2 */
    out->ms.samples = id->msaa;              /* GG3M */
    return 0;
}

/* GG3SPEC M.2 (a): ResolveSubresource of an MSAA texture folded into the last pass of the list (store-and-resolve).  0 = folded; -1 = not (no MSAA identity, the destination is no compressed render target of the
 * same size and format, or the source is not the colour target of the last pass: a compute resolve is not built).  The caller logs and drops. */
int agx_d11_resolve_msaa(agx_d11_ctx *ctx, agx_d11_ident *dst, agx_d11_ident *src, uint32_t fmt)
{
    agx_target ts, td;

    if (!ctx || !dst || !src || !src->msaa || !(agx_gg_bits() & AGX_GG_MSAA) || agx_d11_ident_target(src, &ts) != 0 || agx_d11_ident_target(dst, &td) != 0)
        return -1;
    if (ts.nocomp)                           /* the MS surface is never plain (typeless MSAA surfaces keep the compressed private surface) */
        return -1;
    if (td.nocomp && !(agx_gg_bits() & AGX_GG_TYPELESS2))
        return -1;
    if (fmt) {                               /* TYPELESS: the resolve reads and writes both storages as `fmt`.  MSTYPE: the pass may have rendered the source through another view of the storage (an sRGB RTV over UNORM and the reverse); the pass keeps its own format, the resolve's format reaches the generator through ms.res_dxgi */
        const agx_gen1_rtfmt *rf = agx_gen1_rt_format(fmt);

        if (!rf || !agx_d11_typeless_view_ok(ts.dxgi_format, fmt) || !agx_d11_typeless_view_ok(td.dxgi_format, fmt))
            return -1;
        td.dxgi_format = ts.dxgi_format;     /* both are stored as the same member (typeless_view_ok: one family, one layout) */
        td.format = ts.format;
    }
    if (agx_cl_msaa_resolve_fmt(&ctx->list.cl, &ts, &td, 1, fmt) != 0) {
        /* MSFOLD: no pass of the list to fold into (it was flushed, e.g. by the readback of another resolve target, or already resolved): a Load / Resolve pass of the stored surface.  The pass
         * target is the source viewed as the resolve's format (a typeless resolve has no RTV of its own here) */
        agx_target tl = ts;

        if (fmt) {
            const agx_gen1_rtfmt *rf = agx_gen1_rt_format(fmt);

            tl.dxgi_format = td.dxgi_format = fmt;
            tl.format = agx_gen1_rt_abi(rf);
        }
        agx_d11_touch(ctx, src, AGX_D11_A_GR);                    /* the list reads the surface the earlier list stored (may flush a list that still writes it) */
        if (agx_cl_msaa_load_resolve(&ctx->list.cl, &tl, &td, fmt) != 0)
            return -1;
    }
    agx_d11_touch(ctx, dst, AGX_D11_A_GW);    /* after the fold: a flush inside the touch executes the pass with its resolve */
    agx_d11_set_kind(ctx, AGX_D11_KIND_RENDER);
    agx_d11_op_recorded(ctx, 1);
    return 0;
}

/* MISC170: a GPU-only source (VidMm rule 0x33bb: no CPU view) cannot be read by the CPU copy ("readback: the source ... is not a registered allocation", a class-3 list).  A linear CPU-visible
 * destination of one level whose rows are the LinearRT form of its format (pitch and allocation of agx_gen1_linrt_size: STAGING textures are made so) is written by the copy pass instead, as a
 * LinearRT target; the CPU reads it after the fence (Map of a STAGING resource waits). */
static int staging_takes_linrt_copy(const agx_d11_ident *dst)
{
    uint32_t lp = 0;
    uint64_t la = 0;

    return dst && !dst->gpu_only && !dst->linrt && dst->layout == AGX_LAYOUT_LINEAR && dst->mips <= 1 && dst->array <= 1 &&
           agx_gen1_linrt_size(agx_gen1_rt_format(dst->dxgi_format), dst->width, dst->height, &lp, &la) == 0 && lp == dst->pitch && dst->size >= la;
}

/* P9HANG round 23 (taskbar patches): ResourceCopyRegion inside one compressed texture (explorer 171: DWMH copy list `texture(cpu post) ... res 15 -> res 15`, 4 class-3 lists) through the scratch */
static int copy_within(agx_d11_ctx *ctx, agx_d11_ident *id, const agx_d11_copy_desc *d)
{
    uint32_t x0 = 0, y0 = 0, x1 = id->width, y1 = id->height, w, h;
    agx_d11_copy_desc a, b;

    if (d->has_box) {
        if (d->box[0] < 0 || d->box[1] < 0 || d->box[3] <= d->box[0] || d->box[4] <= d->box[1] || (uint32_t)d->box[3] > id->width || (uint32_t)d->box[4] > id->height)
            return -1;
        x0 = (uint32_t)d->box[0]; y0 = (uint32_t)d->box[1]; x1 = (uint32_t)d->box[3]; y1 = (uint32_t)d->box[4];
    }
    w = x1 - x0;
    h = y1 - y0;
    if (!ctx->sc_res || ctx->sc_w < w || ctx->sc_h < h || ctx->sc_fmt != id->dxgi_format) {
        agx_d11_create c;
        agx_d11_res *r = (agx_d11_res *)calloc(1, sizeof *r);
        uint32_t nw = ctx->sc_res && ctx->sc_fmt == id->dxgi_format && ctx->sc_w > w ? ctx->sc_w : w, nh = ctx->sc_res && ctx->sc_fmt == id->dxgi_format && ctx->sc_h > h ? ctx->sc_h : h;

        if (!r)
            return -1;
        memset(&c, 0, sizeof c);
        c.dim = 3; c.usage = 0; c.bind = 0x28; c.dxgi_format = id->dxgi_format;      /* TEXTURE2D, DEFAULT, RENDER_TARGET | SHADER_RESOURCE */
        c.width = nw; c.height = nh; c.depth = 1; c.mips = 1; c.array = 1; c.samples = 1;
        if (agx_d11_res_create(ctx->d11, r, &c) < 0 || !r->cur) {
            free(r);
            CLOG(ctx, "d3d11 copy: the %ux%u scratch (fmt %u) of a copy inside one texture could not be created", nw, nh, id->dxgi_format);
            return -1;
        }
        if (ctx->sc_res) {
            agx_d11_res_destroy(ctx->d11, ctx->sc_res);         /* retired: freed when its fence passes */
            free(ctx->sc_res);
        }
        ctx->sc_res = r; ctx->sc_w = nw; ctx->sc_h = nh; ctx->sc_fmt = id->dxgi_format;
        CLOG(ctx, "d3d11 copy: scratch %ux%u fmt %u for copies inside one compressed texture", nw, nh, id->dxgi_format);
    }
    a = *d; a.has_box = 1; a.box[0] = (int32_t)x0; a.box[1] = (int32_t)y0; a.box[2] = 0; a.box[3] = (int32_t)x1; a.box[4] = (int32_t)y1; a.box[5] = 1; a.dst_x = 0; a.dst_y = 0;
    memset(&b, 0, sizeof b);
    b.has_box = 1; b.box[3] = (int32_t)w; b.box[4] = (int32_t)h; b.box[5] = 1; b.dst_x = d->dst_x; b.dst_y = d->dst_y;
    if (agx_d11_copy(ctx, ctx->sc_res->cur, id, &a) != 0)
        return -1;
    return agx_d11_copy(ctx, id, ctx->sc_res->cur, &b);
}

int agx_d11_copy(agx_d11_ctx *ctx, agx_d11_ident *dst, agx_d11_ident *src, const agx_d11_copy_desc *d)
{
    if (dst && dst == src && d && !d->is_buffer && dst->layout == AGX_LAYOUT_COMPRESSED && !dst->linrt && d->dst_z == 0 && (!d->has_box || (d->box[2] == 0 && d->box[5] == 1)))
        return copy_within(ctx, dst, d);
    agx_copy_resource c;
    agx_d11_copy_desc whole;
    uint32_t acc_src, acc_dst;
    int is_gpu = 0;

    if (!dst || !src) {
        ctx->copy_refused++;
        return -1;
    }
    memset(&whole, 0, sizeof whole);
    if (!d)
        d = &whole;
    memset(&c, 0, sizeof c);
    c.dst_resource_id = dst->id;
    c.src_resource_id = src->id;
    if (d->is_buffer) {
        uint64_t n = d->bytes ? d->bytes : (src->size > d->src_off ? src->size - d->src_off : 0);

        if (d->src_off > src->size || d->dst_off > dst->size || n > src->size - d->src_off || n > dst->size - d->dst_off) {
            CLOG(ctx, "d3d11 copy: buffer range refused (src %u off %llu, dst %u off %llu, %llu bytes of %llu / %llu)", (unsigned)src->id, (unsigned long long)d->src_off, (unsigned)dst->id,
                 (unsigned long long)d->dst_off, (unsigned long long)n, (unsigned long long)src->size, (unsigned long long)dst->size);
            ctx->copy_refused++;
            return -1;
        }
        c.is_buffer = 1;
        c.src_va = src->va + d->src_off;
        c.dst_va = dst->va + d->dst_off;
        c.bytes = n;
        if (n == 0)
            return 0;
    } else {
        if (d->dst_z != 0 || (d->has_box && (d->box[2] != 0 || d->box[5] != 1))) {
            CLOG(ctx, "d3d11 copy: a 3-D / array slice copy is not served (src %u dst %u): dropped", (unsigned)src->id, (unsigned)dst->id);
            ctx->copy_refused++;
            return -1;
        }
        if (d->src_sub && (!src->zshape)) {
            CLOG(ctx, "d3d11 copy: source subresource %u of a texture that is not a depth allocation of levels / layers is not served (src %u dst %u): dropped", (unsigned)d->src_sub, (unsigned)src->id, (unsigned)dst->id);
            ctx->copy_refused++;
            return -1;
        }
        c.src_sub = d->src_sub; c.src_zshape = src->zshape; c.src_layers = src->array;
        c.dst_va = dst->va;
        c.src_va = src->va;
        c.width = src->width; c.height = src->height; c.format = src->dxgi_format;
        c.dst_width = dst->width; c.dst_height = dst->height; c.dst_format = dst->dxgi_format;
        c.src_pitch = src->pitch; c.dst_pitch = dst->pitch;
        c.src_layout = src->layout; c.dst_layout = dst->layout;
        c.src_linrt = src->linrt;
        c.dst_mips = dst->mips;
        c.src_bytes = src->size; c.dst_bytes = dst->size;
        c.src_mips = src->mips; c.dst_linrt = dst->linrt;
        c.dst_tiled = dst->tiled;
        c.dst_x = d->dst_x; c.dst_y = d->dst_y;
        c.has_box = d->has_box;
        memcpy(c.box, d->box, sizeof c.box);
        c.dst_rt_ok = agx_d11_ident_target(dst, &c.dst_rt) == 0;
        if (src->gpu_only && staging_takes_linrt_copy(dst)) {    /* MISC170: the readback of a GPU-only texture (notepad, 169: 188 class-3 lists) is a copy pass into the staging rows */
            c.dst_linrt = 1;
            c.dst_rt.linrt = 1;
        }
    }
    /* classify with the core's own predicates, then touch */
    if (!c.is_buffer && agx_front_copy_is_blit(ctx->front, &c)) {       /* a blit pass: a GPU op (the kind is set AFTER the touches: a touch can flush and a flush resets the kind) */
        acc_src = AGX_D11_A_GR; acc_dst = AGX_D11_A_GW;
        is_gpu = 1;
    } else if (!c.is_buffer && agx_front_copy_is_post(&c)) {           /* H3 */
        acc_src = AGX_D11_A_POST_R; acc_dst = AGX_D11_A_POST_W;
    } else {
        acc_src = AGX_D11_A_PRE_R; acc_dst = AGX_D11_A_PRE_W;
    }
    touch2(ctx, src, acc_src, dst, acc_dst);
    if (is_gpu)
        agx_d11_set_kind(ctx, AGX_D11_KIND_RENDER);
    agx_flist_copy_resource(&ctx->list, &c);
    agx_d11_op_recorded(ctx, acc_dst == AGX_D11_A_GW ? 1u : 0u);
    return 0;
}

void agx_d11_clear_rtv(agx_d11_ctx *ctx, agx_d11_ident *id, const agx_target *t, const float rgba[4])
{
    agx_d11_touch(ctx, id, AGX_D11_A_GW);
    agx_d11_set_kind(ctx, AGX_D11_KIND_RENDER);           /* after the touch: a flush inside it resets the kind */
    agx_flist_clear_rtv(&ctx->list, t, rgba, 0);
    agx_d11_op_recorded(ctx, 1);
}

void agx_d11_clear_dsv(agx_d11_ctx *ctx, agx_d11_ident *id, const agx_target *t, uint32_t clear_flags, float depth, uint32_t stencil)
{
    agx_d11_touch(ctx, id, AGX_D11_A_GW);
    agx_d11_set_kind(ctx, AGX_D11_KIND_RENDER);           /* after the touch: a flush inside it resets the kind */
    agx_flist_clear_dsv(&ctx->list, t, clear_flags, depth, stencil, 0);
    agx_d11_op_recorded(ctx, 1);
}

void agx_d11_uav_clear(agx_d11_ctx *ctx, agx_d11_ident *id, const agx_uav_clear *c)
{
    agx_d11_touch(ctx, id, AGX_D11_A_PRE_W);
    agx_flist_uav_clear(&ctx->list, c);
    agx_d11_op_recorded(ctx, 0);
}

void agx_d11_write_imm(agx_d11_ctx *ctx, agx_d11_ident *id, uint64_t va, uint32_t value)
{
    agx_write_imm w;

    memset(&w, 0, sizeof w);
    w.n = 1;
    w.va[0] = va;
    w.value[0] = value;
    agx_d11_touch(ctx, id, AGX_D11_A_PRE_W);
    agx_flist_write_imm(&ctx->list, &w);
    agx_d11_op_recorded(ctx, 0);
}

/* ------------------------------------------------------------------------------------------------ */
/* queries (N2.5)                                                                                    */
/* ------------------------------------------------------------------------------------------------ */

/* GG6SPEC 4.3 (AGX_GG_SO): the context's record-time counters.  GG6FIX: the DDI numbering (D3D10DDI_QUERY), not the API's: 6 STREAMOUTPUTSTATS = stream 0 (Wine
 * so_statistics_query: vertex_count[0] decides it), 7 STREAMOVERFLOWPREDICATE = any stream, 8 = D3D11DDI_QUERY_PIPELINESTATS (not ours), 9..12 statistics of stream 0..3,
 * 13..16 overflow predicate of stream 0..3 (agx_d3d11_so_query_stream) */
static int so_query(uint32_t type) { return agx_d3d11_so_query_stream(type, NULL) >= 0; }
static void so_counts(const agx_d11_ctx *ctx, uint32_t type, uint64_t v[3])
{
    uint32_t s;
    const int qs = agx_d3d11_so_query_stream(type, NULL);

    v[0] = v[1] = v[2] = 0;
    for (s = 0; s < 4; s++)
        if (qs == 4 || (uint32_t)qs == s) {
            v[0] += ctx->so_written[s];
            v[1] += ctx->so_needed[s];
            v[2] += ctx->so_overflow[s];
        }
}

void agx_d11_so_resolve(agx_d11_ctx *ctx, int flush)
{
    uint32_t i, n = 0, b;

    if (!ctx->nso_pend)
        return;
    if (flush) {
        if (ctx->so_pend[ctx->nso_pend - 1].list_id == ctx->list_id)
            agx_d11_flush(ctx, AGX_D11_FR_QUERY);
        for (i = 0; i < ctx->nso_pend; i++)
            if (!agx_d11_list_done(ctx, ctx->so_pend[i].list_id))
                (void)agx_d3d11_dev_wait(ctx->dev, agx_d11_fence_of_list(ctx, ctx->so_pend[i].list_id));
    }
    for (i = 0; i < ctx->nso_pend; i++) {
        uint32_t r[16];

        if (!agx_d11_list_done(ctx, ctx->so_pend[i].list_id)) {
            ctx->so_pend[n++] = ctx->so_pend[i];
            continue;
        }
        if (!ctx->so_pend[i].heap || agx_d11_ident_read(ctx->d11, ctx->so_pend[i].heap->cur, ctx->so_pend[i].off, r, sizeof r)) {
            CLOG(ctx, "d3d11 draw: GS stream output: pre_gs's result block has no CPU view: filled sizes / SO statistics not advanced");
            continue;
        }
        for (b = 0; b < 4; b++) {             /* AGX3C_PG_P_RESULT: generated[4], written[4], overflow[4], bytes added to buffer 0..3 [4] */
            ctx->so_needed[b] += r[b];
            if (!ctx->so_pend[i].count_only) {      /* SOCOUNT: a count-only draw wrote nothing */
                ctx->so_written[b] += r[4 + b];
                ctx->so_overflow[b] += r[8 + b];
            }
            if (ctx->so_pend[i].buf[b])
                ctx->so_pend[i].buf[b]->so_filled = ctx->so_pend[i].filled0[b] + r[12 + b];
        }
    }
    ctx->nso_pend = n;
}

/* QUERYSTAT: occlusion / predicate queries answer the CPU coverage estimate of the draws between Begin and End (an upper bound, see QUERYSTAT.md); EVENT stays 1 */
static int occl_est_query(uint32_t type)
{
    return (type == AGX_D3D11_Q_OCCLUSION || type == AGX_D3D11_Q_OCCLUSIONPREDICATE);
}

void agx_d11_query_begin(agx_d11_ctx *ctx, agx_d3d11_query *q)
{
    agx_d3d11_query_begin(ctx->dev, q);
    if (so_query(q->type))
        agx_d11_so_resolve(ctx, 1);
    if (so_query(q->type))
        so_counts(ctx, q->type, q->stats);
    if (agx_d3d11_query_is_pstats(q->type)) {
        memset(q->stats, 0, sizeof q->stats);
        ctx->stats_q = q;                                    /* one statistics query is active at a time (D3D11 allows one per type) */
    }
    if (occl_est_query(q->type)) {
        memset(q->stats, 0, sizeof q->stats);
        q->stats[0] = ctx->occl_est;                         /* End takes the difference; stats[1] = 1 once it has */
        q->occl_slot1 = 0;
        if (!ctx->occl_q && ctx->occl_next < AGX_D11_OCCL_SLOTS) {      /* G7IMPLA2: one slot per query; one active slot owner at a time (D3D11: one active query per type) */
            if (!ctx->occl_res)
                ctx->occl_res = agx_d11_prh_alloc_default(ctx, AGX_D11_OCCL_SLOTS * 8u);      /* freed with the device (agxumd_d11res.c) */
            if (ctx->occl_res && ctx->occl_res->cur) {
                q->occl_slot1 = ++ctx->occl_next;
                ctx->occl_q = q;
            }
        }
    }
}

void agx_d11_occl_commit(agx_d11_ctx *ctx, agx_flist *l)
{
    if (!ctx->occl_res || !ctx->occl_res->cur)
        return;                                              /* no occlusion query was ever begun: the list carries no visibility state (output unchanged) */
    if (ctx->occl_q) {
        agx_d11_touch(ctx, ctx->occl_res->cur, AGX_D11_A_GW);
        agx_flist_set_occl(l, ctx->occl_q->occl_slot1, ctx->occl_res->cur->va);
    } else
        agx_flist_set_occl(l, 0, 0);
}

/* the primitives a topology builds from n indices / vertices (D3D_PRIMITIVE_TOPOLOGY numbers; the IA counts them as the pipeline-statistics definition does) */
static uint64_t ia_primitives(uint32_t topo, uint32_t n)
{
    switch (topo) {
    case 1: return n;                                        /* points */
    case 2: return n / 2u;                                   /* line list */
    case 3: return n >= 1u ? n - 1u : 0u;                    /* line strip */
    case 5: return n >= 2u ? n - 2u : 0u;                   /* triangle strip */
    case 10: return n / 4u;                                  /* line list with adjacency */
    case 11: return n >= 3u ? n - 3u : 0u;                   /* line strip with adjacency */
    case 12: return n / 6u;                                  /* triangle list with adjacency */
    case 13: return n >= 6u ? (n - 4u) / 2u : 0u;            /* triangle strip with adjacency */
    default:
        if (topo >= 33u && topo <= 64u)
            return n / (topo - 32u);                         /* patch list: n / control points */
        return n / 3u;                                       /* triangle list */
    }
}

static uint64_t cover_estimate(const agx_d11_ctx *ctx, uint32_t topo, uint64_t prims);
static void stats_draw_ext(agx_d11_ctx *ctx, agx_d3d11_query *q, uint32_t topo, uint64_t prims, uint64_t verts);

void agx_d11_stats_draw(agx_d11_ctx *ctx, uint32_t d3d_topology, uint32_t count, uint32_t instances)
{
    agx_d3d11_query *q = ctx->stats_q;
    uint64_t verts, prims;

    verts = (uint64_t)count * instances;
    prims = ia_primitives(d3d_topology, count) * instances;
    ctx->occl_est += cover_estimate(ctx, d3d_topology, prims);
    if (!q)
        return;
    q->stats[0] += verts;                                    /* IAVertices */
    q->stats[1] += prims;                                    /* IAPrimitives */
    q->stats[2] += verts;                                    /* VSInvocations (no vertex reuse is modelled: one per fetched vertex) */
    q->stats[5] += prims;                                    /* CInvocations */
    q->stats[6] += prims;                                    /* CPrimitives (no clipping / culling is modelled) */
    stats_draw_ext(ctx, q, d3d_topology, prims, verts);
    /* without QUERYSTAT: GS / HS / DS / CS / PS = 0 */
}

/* QUERYSTAT: the samples a draw can cover = viewport 0 (and scissor 0 when the rasteriser enables it) clipped to the first bound target, x1 per draw (upper bound: the
 * geometry is not rasterised on the CPU).  Points cover at most one sample each, lines at most the longer viewport side each.  0 = nothing can be written. */
static uint64_t cover_estimate(const agx_d11_ctx *ctx, uint32_t topo, uint64_t prims)
{
    const agx_d11_state *st = &ctx->st;
    const agx_d11_view *tv = NULL;
    const agx_d11_sobj *rs = (const agx_d11_sobj *)st->rs;
    float x0, y0, x1, y1, tw, th;
    uint32_t i;
    uint64_t area;

    for (i = 0; i < st->nrtv && !tv; i++)
        if (st->rtv[i] && st->rtv[i]->res)
            tv = st->rtv[i];
    if (!tv && st->dsv && st->dsv->res)
        tv = st->dsv;
    if (!tv || !prims)
        return 0;
    tw = (float)(tv->res->width >> tv->d.mip > 0 ? tv->res->width >> tv->d.mip : 1u);
    th = (float)(tv->res->height >> tv->d.mip > 0 ? tv->res->height >> tv->d.mip : 1u);
    x0 = 0.0f; y0 = 0.0f; x1 = tw; y1 = th;
    if (st->nvp) {
        const agx_viewport *v = &st->vp[0];

        if (v->x > x0) x0 = v->x;
        if (v->y > y0) y0 = v->y;
        if (v->x + v->w < x1) x1 = v->x + v->w;
        if (v->y + v->h < y1) y1 = v->y + v->h;
    }
    if (rs && rs->u.ps.scissor_enable && st->nsc) {
        const agx_rect *r = &st->sc[0];

        if ((float)r->left > x0) x0 = (float)r->left;
        if ((float)r->top > y0) y0 = (float)r->top;
        if ((float)r->right < x1) x1 = (float)r->right;
        if ((float)r->bottom < y1) y1 = (float)r->bottom;
    }
    if (x1 <= x0 || y1 <= y0)
        return 0;
    area = (uint64_t)(x1 - x0) * (uint64_t)(y1 - y0);
    if (topo == 1u)
        return prims < area ? prims : area;
    if (topo == 2u || topo == 3u || topo == 10u || topo == 11u) {
        const uint64_t side = (uint64_t)(x1 - x0 > y1 - y0 ? x1 - x0 : y1 - y0);

        return prims * side < area ? prims * side : area;
    }
    return area;
}

/* QUERYSTAT: one recorded draw, the counts beyond the 184 set (called after agx_d11_stats_draw's own fields; HS / GS / PS need the bound state) */
static void stats_draw_ext(agx_d11_ctx *ctx, agx_d3d11_query *q, uint32_t topo, uint64_t prims, uint64_t verts)
{
    const agx_d11_state *st = &ctx->st;
    const agx_d11_stage *gs = st->gs ? ((const agx_d11_sobj *)st->gs)->u.stage : NULL;
    const agx_d11_stage *hs = st->hs ? ((const agx_d11_sobj *)st->hs)->u.stage : NULL;
    uint64_t cover = cover_estimate(ctx, topo, prims);

    (void)verts;
    if (gs && gs->dxbc && !gs->code_vs) {                    /* a real geometry shader: one invocation per input primitive */
        q->stats[3] += prims;
        q->stats[5] -= prims; q->stats[6] -= prims;          /* the clipper sees the GS output, not the IA primitives */
        if (gs->gs_props && gs->gs_static[0] >= 0) {         /* exact only when the compiler knows the stream-0 count of one thread (agx3c gs_static) */
            q->stats[4] += prims * (uint64_t)gs->gs_static[0];
            q->stats[5] += prims * (uint64_t)gs->gs_static[0];
            q->stats[6] += prims * (uint64_t)gs->gs_static[0];
        }
    }
    if (hs && hs->dxbc) {                                    /* one HS invocation per patch; the clipper sees the tessellator output, which is not known here */
        q->stats[8] += prims;
        q->stats[5] -= prims; q->stats[6] -= prims;
    }
    if (st->ps)
        q->stats[7] += cover;                                /* PSInvocations: coverage upper bound (hardware also counts helper lanes) */
}

void agx_d11_stats_dispatch(agx_d11_ctx *ctx, uint32_t gx, uint32_t gy, uint32_t gz)
{
    if (ctx->stats_q)
        ctx->stats_q->stats[10] += (uint64_t)gx * gy * gz * ctx->cs_local;
}

void agx_d11_stats_tess(agx_d11_ctx *ctx, uint64_t points)
{
    if (ctx->stats_q)
        ctx->stats_q->stats[9] += points;
}

void agx_d11_query_end(agx_d11_ctx *ctx, agx_d3d11_query *q)
{
    if (ctx->occl_q == q)
        ctx->occl_q = NULL;                                  /* the draws recorded from here on count into no slot (the state is committed with the next draw) */
    if (ctx->stats_q == q)
        ctx->stats_q = NULL;
    if (so_query(q->type)) {                                 /* the counts between Begin and End (a query ended without a Begin counts from zero) */
        uint64_t v[3];
        uint32_t k;

        agx_d11_so_resolve(ctx, 1);
        so_counts(ctx, q->type, v);
        for (k = 0; k < 3; k++)
            q->stats[k] = v[k] - q->stats[k];
    }
    if (occl_est_query(q->type) && !q->stats[1]) {          /* the samples estimated between Begin and End (a query ended without a Begin counts from zero) */
        q->stats[0] = ctx->occl_est - q->stats[0];
        q->stats[1] = 1;
    }
    q->ended = 1;
    q->stamp_open = 0;
    q->mark = agx_d3d11_dev_fence_mark(ctx->dev);
    switch (q->type) {
    case AGX_D3D11_Q_TIMESTAMP:
        q->ticks = 0;
        agx_flist_query_stamp(&ctx->list, &q->ticks);        /* the core fills it when the list executes (agx_front_fill_stamps) */
        q->list_id = ctx->list_id;
        q->stamp_open = 1;
        agx_d11_op_recorded(ctx, 0);
        break;
    case AGX_D3D11_Q_TIMESTAMPDISJOINT:
        q->list_id = 0;                                      /* the clock frequency: nothing to wait for */
        break;
    default:
        /* EVENT / OCCLUSION: everything recorded so far.  An open list with ops: that list; an empty one: the last executed list (0 = none yet, done) */
        q->list_id = ctx->list.cl.count != 0 ? ctx->list_id : ctx->list_id - 1u;
        break;
    }
}

/* OCCL32 (OCCL.md): the hardware sum of a slot reaches the UMD with a zero high dword: P200's first run of the slot read answered 0x0000000090000000 for 100 full draws of an 8192 x 8192 target
 * (Wine test_occlusion_query, 100 x 2^26 = 0x190000000 samples; the estimate is exactly that, the answer is its low 32 bits).  The slot value is the count modulo 2^32.  The estimate is an upper bound of
 * the count (it counts every pixel of every draw's coverage), so the count is the largest value <= the estimate that has the hardware's low 32 bits.  A hardware value with a high dword, or one above the
 * estimate, is returned as it is. */
uint64_t agx_d11_occl_unwrap(uint64_t hw, uint64_t est)
{
    if ((hw >> 32) != 0 || hw > est)
        return hw;
    return hw + ((est - hw) & ~0xffffffffull);
}

/* the samples of an occlusion query: with a slot of the visibility buffer (G7IMPLA2, G7DECA 6) the hardware sum the passes accumulated there (the list that carried the draws is done), else the CPU estimate.
 * A slot that reads 0 falls back to the estimate until the first hardware run shows the counter live in D3D11 passes (a real 0, a draw behind a nearer depth, is then answered as the estimate: an upper bound, as before) */
static uint64_t occl_count(const agx_d11_ctx *ctx, const agx_d3d11_query *q)
{
    uint64_t hw = 0;

    if (q->occl_slot1 && ctx->occl_res && ctx->occl_res->cur && agx_d11_ident_read(ctx->d11, ctx->occl_res->cur, (uint64_t)(q->occl_slot1 - 1u) * 8u, &hw, 8) == 0) {
        if (hw)
            return agx_d11_occl_unwrap(hw, q->stats[0]);
        return hw ? hw : q->stats[0];
    }
    return q->stats[0];
}

int agx_d11_query_get(agx_d11_ctx *ctx, agx_d3d11_query *q, void *data, uint32_t size, uint32_t flags)
{
    uint32_t need = agx_d3d11_query_data_size(q->type);

    if (!q->ended || !need)
        return -1;
    if (data && size < need) {
        if (!agx_d3d11_query_inert(q->type))
            return -1;
        need = size;                                         /* GG1: an inert query writes zeros into what fits */
    }
    if (!agx_d11_list_done(ctx, q->list_id)) {
        if (q->list_id == ctx->list_id && !(flags & AGX_D11_GETDATA_DO_NOT_FLUSH))
            agx_d11_flush(ctx, AGX_D11_FR_QUERY);
        if (!agx_d11_list_done(ctx, q->list_id))
            return 1;
    }
    if (!data)
        return 0;
    memset(data, 0, need);
    switch (q->type) {
    case AGX_D3D11_Q_EVENT: case AGX_D3D11_Q_OCCLUSIONPREDICATE: {
        uint32_t t = occl_est_query(q->type) ? occl_count(ctx, q) != 0 : 1;                      /* QUERYSTAT: the predicate is the estimate != 0 */

        memcpy(data, &t, 4);
        break;
    }
    case AGX_D3D11_Q_OCCLUSION: { uint64_t v = occl_est_query(q->type) ? occl_count(ctx, q) : 1; memcpy(data, &v, 8); break; }   /* stays 1 until G1 (QUERYSTAT: the slot's hardware sum, else the estimate) */
    case AGX_D3D11_Q_PIPELINESTATS:
        if (agx_d3d11_query_is_pstats(q->type))
            memcpy(data, q->stats, sizeof q->stats < need ? sizeof q->stats : need);      /* GG4SPEC Q.3: all 11 fields, counted at record time */
        break;
    case AGX_D3D11_Q_TIMESTAMP:
        if (q->ticks == 0)
            q->ticks = agx_query_now_ticks();                /* the list was refused: no stamp was written */
        memcpy(data, &q->ticks, 8);
        break;
    case AGX_D3D11_Q_TIMESTAMPDISJOINT: { uint64_t f = agx_query_ticks_per_sec(); memcpy(data, &f, 8); break; }   /* Frequency, Disjoint = FALSE */
    default:
        if (agx_d3d11_query_is_pstats(q->type)) {            /* QUERYSTAT: DDI type 8 */
            memcpy(data, q->stats, sizeof q->stats < need ? sizeof q->stats : need);
            break;
        }
        if (so_query(q->type)) {
            int pred = 0;

            (void)agx_d3d11_so_query_stream(q->type, &pred);
            if (pred) {                                      /* overflow predicate: BOOL */
                uint32_t b = q->stats[2] != 0;

                memcpy(data, &b, need < 4u ? need : 4u);
            } else                                           /* D3D11_QUERY_DATA_SO_STATISTICS {NumPrimitivesWritten, PrimitivesStorageNeeded} */
                memcpy(data, q->stats, need < 16u ? need : 16u);
        }
        break;
    }
    return 0;
}

/* PREDIC (MISC.md): SetPredication(q, value).  Rendering is SKIPPED when the predicate result EQUALS `value` (D3D10 / D3D11: SetPredication(pred, FALSE) draws what is visible).  Found on the hardware
 * against WARP (counter_query_pred: a visible query with value FALSE draws, a hidden one is skipped; a never-ended predicate reads FALSE: value TRUE draws, value FALSE skips).  The result is read now: the
 * query's list is flushed and waited for (the predicate was ended before it predicates).  A query that is not a predicate kind leaves the commands running */
void agx_d11_set_predication(agx_d11_ctx *ctx, agx_d3d11_query *q, int value)
{
    uint32_t b = 0;

    ctx->pred_skip = 0;
    if (!q)
        return;
    if (q->type != AGX_D3D11_Q_OCCLUSIONPREDICATE) {
        int pred = 0;

        if (!so_query(q->type) || agx_d3d11_so_query_stream(q->type, &pred) < 0 || !pred) {
            CLOG(ctx, "d3d11 SetPredication: query type %u is not a predicate: commands run", (unsigned)q->type);
            return;
        }
    }
    if (q->ended) {
        if (so_query(q->type))
            agx_d11_so_resolve(ctx, 1);
        if (!agx_d11_list_done(ctx, q->list_id)) {
            if (q->list_id == ctx->list_id)
                agx_d11_flush(ctx, AGX_D11_FR_QUERY);
            if (!agx_d11_list_done(ctx, q->list_id))
                (void)agx_d3d11_dev_wait(ctx->dev, agx_d11_fence_of_list(ctx, q->list_id));
        }
        if (agx_d11_query_get(ctx, q, &b, sizeof b, AGX_D11_GETDATA_DO_NOT_FLUSH) != 0) {
            CLOG(ctx, "d3d11 SetPredication: query type %u has no result: commands run", (unsigned)q->type);
            return;
        }
        if (q->type == AGX_D3D11_Q_OCCLUSIONPREDICATE && q->occl_slot1 && ctx->occl_res && ctx->occl_res->cur) {
            uint64_t hw = 0;

            /* the hardware sum of the query's slot is exact for zero too (a draw hidden by the depth test reads 0x0, a visible one 0x3a98); query_get answers the CPU coverage estimate for a 0
             * (an upper bound: it cannot be 0 for a hidden draw), which a predicate must not take */
            if (agx_d11_ident_read(ctx->d11, ctx->occl_res->cur, (uint64_t)(q->occl_slot1 - 1u) * 8u, &hw, 8) == 0)
                b = hw != 0;
        }
    }
    ctx->pred_skip = ((b != 0) == (value != 0)) ? 1u : 0u;
    CLOG(ctx, "d3d11 SetPredication: query type %u %s result %u value %d -> %s", (unsigned)q->type, q->ended ? "ended" : "never ended (reads FALSE)", (unsigned)b, value ? 1 : 0, ctx->pred_skip ? "commands skipped" : "commands run");
}

void agx_d11_query_destroy(agx_d11_ctx *ctx, agx_d3d11_query *q)
{
    if (q->stamp_open && q->list_id == ctx->list_id)
        agx_d11_flush(ctx, AGX_D11_FR_DESTROY);              /* the open list holds a pointer to q->ticks */
    q->stamp_open = 0;
}
