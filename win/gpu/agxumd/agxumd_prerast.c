// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_prerast.c - GG6SPEC 3 (GG6F): the prerast heap and the planner.  Pure functions; see agxumd_prerast.h. */
#include <string.h>
#include "agxumd_prerast.h"

static const char *const g_kname[AGX_PRK_COUNT] = {
    "none", "vs_cs", "gs_count", "prefix_sum", "pre_gs", "gs_cs", "hs_cs", "tess_count", "tess_emit", "ds_cs", "so_advance", "tess_emit2",
};

const char *agx_prerast_kernel_name(uint32_t k) { return k < AGX_PRK_COUNT ? g_kname[k] : "?"; }

/* D3D11_PRIMITIVE_TOPOLOGY: 1 point list, 2 line list, 3 line strip, 4 triangle list, 5 triangle strip, 10..13 the adjacency forms, 33..64 patch lists of 1..32 control points */
uint32_t agx_prerast_prims(uint32_t t, uint32_t n)
{
    switch (t) {
    case 1:  return n;
    case 2:  return n / 2u;
    case 3:  return n >= 2u ? n - 1u : 0;
    case 4:  return n / 3u;
    case 5:  return n >= 3u ? n - 2u : 0;
    case 10: return n / 4u;
    case 11: return n >= 4u ? n - 3u : 0;
    case 12: return n / 6u;
    case 13: return n >= 6u ? (n - 4u) / 2u : 0;
    default: return t >= 33u && t <= 64u ? n / (t - 32u) : 0;
    }
}

/* Mesa poly_nir_lower_gs.c calculate_max_indices: points need no restart, strips one restart per primitive emitted one by one */
uint32_t agx_prerast_gs_index_window(uint32_t out_topo, uint32_t maxvert)
{
    return out_topo == 1u ? maxvert : maxvert + maxvert / (out_topo == 2u ? 2u : 3u);
}

static uint64_t al256(uint64_t x) { return (x + 255u) & ~(uint64_t)255u; }

static int refuse(agx_prerast_plan *p, const char *why) { p->why = why; return -1; }

/* one kernel over `threads` threads: split into launches of at most AGX_PR_MAX_GROUPS groups, each with its own base thread and parameter block */
static int add_grid(agx_prerast_plan *p, uint32_t kernel, uint32_t chain, uint64_t threads, const uint8_t *slots, uint32_t nslot)
{
    const uint64_t per = (uint64_t)AGX_PR_MAX_GROUPS * AGX_PR_LOCAL;
    uint64_t base = 0;

    do {
        uint64_t t = threads - base > per ? per : threads - base;
        agx_prerast_launch *l;

        if (p->nlaunch == AGX_PR_MAX_LAUNCH)
            return refuse(p, "prerast: more launches than the plan holds");
        l = &p->l[p->nlaunch++];
        memset(l, 0, sizeof *l);
        l->kernel = kernel;
        l->chain = chain;
        l->threads = (uint32_t)t;
        l->base = (uint32_t)base;
        l->groups = chain == 2 ? 0 : (uint32_t)((t + AGX_PR_LOCAL - 1) / AGX_PR_LOCAL);
        l->nslot = nslot;
        memcpy(l->slot, slots, nslot);
        base += t;
    } while (base < threads);
    return 0;
}

static uint32_t strip_topology(uint32_t out_topo) { return out_topo == 1u ? 1u : out_topo == 2u ? 3u : 5u; }   /* GS output primitive -> D3D11 strip topology of the final draw */

int agx_prerast_plan_make(const agx_prerast_in *in, agx_prerast_plan *p)
{
    uint8_t vs_slots[8] = {AGX_PRS_HEAP, AGX_PRS_VB0, AGX_PRS_NONE};
    const uint8_t heap_only[1] = {AGX_PRS_HEAP};
    uint32_t ninst, ncb, prims, i;
    uint64_t vthreads;

    memset(p, 0, sizeof *p);
    if (!in || in->shape == AGX_PR_NONE || in->shape > AGX_PR_VS_TESS_GS)
        return refuse(p, "prerast: no emulated stage");
    ninst = in->instances ? in->instances : 1u;
    if (!in->count)
        return refuse(p, "prerast: empty draw");
    if (!in->vs_nout || in->vs_nout > 32u)
        return refuse(p, "prerast: vertex shader outputs out of range (1..32 registers)");
    if (in->indexed && in->index_bytes != 2u && in->index_bytes != 4u)
        return refuse(p, "prerast: index size");
    ncb = in->vs_ncb;
    if (3u + ncb > 8u)
        return refuse(p, "prerast: vs_cs needs more than 8 buffer slots (GG5 lifts the limit)");
    vs_slots[2] = in->indexed ? AGX_PRS_IB : AGX_PRS_NONE;
    for (i = 0; i < ncb; i++)
        vs_slots[3 + i] = (uint8_t)(AGX_PRS_CB0 + i);

    /* chain 1: the VS as compute, one thread per (vertex or index, instance) */
    vthreads = (uint64_t)in->count * ninst;
    if (vthreads > 0xffffffffull)
        return refuse(p, "prerast: more than 2^32 vertex threads");
    if (add_grid(p, AGX_PRK_VS_CS, 1, vthreads, vs_slots, 3u + ncb))
        return -1;
    p->vsout_bytes = vthreads * 16u * in->vs_nout;

    switch (in->shape) {
    case AGX_PR_VS_SO:                           /* GG6S: vs_cs writes SO itself from its records (static count: the filled sizes are known on the CPU, agx_prerast_so_static); the app's VS + PS draw */
        p->final_app_vs = 1;
        p->final_topology = in->topology;
        p->final_indexed = in->indexed;
        p->final_count = in->count;
        p->final_instances = ninst;
        break;
    case AGX_PR_VS_GS: {
        /* GG6G (Mesa's model): one thread per (input primitive, draw instance), [instance(n)] a loop inside it; nrs record areas of maxv = maxvert * n vertex slots per thread, the index window
         * of the rasterised stream, the state words; every area sized for whole groups (threads past the count write the spare tail of the last group) */
        uint32_t win, gsi = in->gs_instances ? in->gs_instances : 1u, nrs = in->gs_nrs ? in->gs_nrs : 1u;
        uint64_t thr, thr_al, maxv;

        if (!in->gs_nout || in->gs_nout > 32u)       /* GG6G2: an SO-only GS may have up to 32 cells; a rasterised record over 8 is refused by the d11 layer (the passthrough limit) */
            return refuse(p, "prerast: geometry shader record of more than 32 cells");
        if (!in->gs_maxvert || in->gs_out_topo < 1u || in->gs_out_topo > 3u)
            return refuse(p, "prerast: geometry shader maxvertexcount / output topology");
        prims = agx_prerast_prims(in->topology, in->count);
        if (in->topology >= 33u || !agx_prerast_topo_verts(in->topology))
            return refuse(p, "prerast: a patch list is not a geometry shader input");
        thr = (uint64_t)prims * ninst;
        if (!thr)
            return refuse(p, "prerast: no complete input primitive");
        maxv = (uint64_t)in->gs_maxvert * gsi;
        if (maxv > 1024u)
            return refuse(p, "prerast: geometry shader emits more than 1024 vertices per primitive");
        win = agx_prerast_gs_index_window(in->gs_out_topo, (uint32_t)maxv);
        thr_al = (thr + AGX_PR_LOCAL - 1u) / AGX_PR_LOCAL * AGX_PR_LOCAL;
        if (in->so && in->gs_dynamic) {
            if (add_grid(p, AGX_PRK_GS_COUNT, 1, thr, heap_only, 1) || add_grid(p, AGX_PRK_PREFIX_SUM, 1, AGX_PR_LOCAL, heap_only, 1) ||
                add_grid(p, AGX_PRK_PRE_GS, 1, 1, heap_only, 1))
                return -1;
        }
        p->counts_bytes = thr_al * 16u + 64u + 64u;   /* per thread the SO primitives of 4 streams (prefix sums), prefix_sum's spare words, pre_gs's result block */
        if (add_grid(p, AGX_PRK_GS_CS, 1, thr, heap_only, 1))
            return -1;
        p->gsout_bytes = thr_al * nrs * maxv * 16u * in->gs_nout;
        p->ib_bytes = thr_al * win * 4u;
        p->gs_threads = (uint32_t)thr;
        p->gs_win = win;
        p->gs_maxv = (uint32_t)maxv;
        p->final_topology = strip_topology(in->gs_out_topo);
        p->final_indexed = 1;
        p->final_count = (uint32_t)(thr * win);
        p->final_instances = 1;
        p->final_nout = in->gs_nout;
        break;
    }
    case AGX_PR_VS_TESS:
    case AGX_PR_VS_TESS_GS: {
        uint32_t ncp = in->topology >= 33u && in->topology <= 64u ? in->topology - 32u : 0;
        uint64_t patches;

        if (!ncp)
            return refuse(p, "prerast: hull / domain shaders need a patch-list topology");
        if (in->shape == AGX_PR_VS_TESS && (!in->ds_nout || in->ds_nout > AGX_PR_MAX_FINAL))
            return refuse(p, "prerast: domain shader record of more than 8 cells (GG6X)");
        if (!in->ds_nout || in->ds_nout > 32u)       /* GG6T2: DS records read by a GS (D3D11's 32 registers) */
            return refuse(p, "prerast: domain shader record of more than 32 cells");
        if (in->shape == AGX_PR_VS_TESS_GS && (!in->gs_nout || in->gs_nout > 32u || !in->gs_maxvert || in->gs_out_topo < 1u || in->gs_out_topo > 3u))
            return refuse(p, "prerast: geometry shader record / maxvertexcount / output topology");
        if (in->shape == AGX_PR_VS_TESS_GS && (uint64_t)in->gs_maxvert * (in->gs_instances ? in->gs_instances : 1u) > 1024u)
            return refuse(p, "prerast: geometry shader emits more than 1024 vertices per primitive");
        if (!in->hs_ncp_out || in->hs_ncp_out > 32u)
            return refuse(p, "prerast: hull shader output control points out of range (1..32)");
        patches = (uint64_t)(in->count / ncp) * ninst;
        if (!patches)
            return refuse(p, "prerast: no complete patch");
        if (patches > AGX_PR_MAX_GROUPS)
            return refuse(p, "prerast: more than 65535 patches in one draw (GG6T: one HS group per patch)");
        if (!in->hs_stride)
            return refuse(p, "prerast: the hull shader's output layout is not known");
        /* GG6T: hs_cs runs one group of hs_ncp_out threads per patch (its grid is in groups) */
        if (in->hs_split && in->hs_split != in->hs_ncp_out + 1u)
            return refuse(p, "prerast: hull shader split into the wrong number of kernels (HSSPLIT)");
        for (uint32_t q = 0; q < (in->hs_split ? in->hs_split : 1u); q++) {   /* HSSPLIT: control point 0 .. n-1, then the patch constants, in order (the dispatch boundary orders them) */
            if (add_grid(p, AGX_PRK_HS_CS, 1, patches, heap_only, 1))
                return -1;
            p->l[p->nlaunch - 1].groups = (uint32_t)patches;
            if (in->hs_split)
                p->l[p->nlaunch - 1].sub = q + 1u == in->hs_split ? 0xffffu : q + 1u;
        }
        if (add_grid(p, AGX_PRK_TESS_COUNT, 1, patches, heap_only, 1) || add_grid(p, AGX_PRK_PREFIX_SUM, 1, AGX_PR_LOCAL, heap_only, 1) ||
            add_grid(p, AGX_PRK_TESS_EMIT, 2, patches, heap_only, 1) || (in->ts_domain == 1u && add_grid(p, AGX_PRK_TESS_EMIT2, 2, patches, heap_only, 1)) ||
            add_grid(p, AGX_PRK_DS_CS, 2, 1, heap_only, 1))
            return -1;
        p->l[p->nlaunch - 2].groups = (uint32_t)((patches + AGX_PR_LOCAL - 1) / AGX_PR_LOCAL);   /* tess_emit: sized now, run after the CPU read */
        if (in->ts_domain == 1u)                                                                    /* the quad domain's second emit kernel (GEO2) */
            p->l[p->nlaunch - 3].groups = p->l[p->nlaunch - 2].groups;
        p->ts_patches = (uint32_t)patches;
        p->gsout_bytes = patches * in->hs_stride;  /* the HS outputs: factors, patch constants, control points */
        p->counts_bytes = patches * 16u + 64u;     /* per patch: indices, points, 0, 0 (inclusive sums after prefix_sum), prefix_sum's spare words */
        p->cpu_read = 1;
        p->final_topology = agx_prerast_tess_topology(in->ts_domain, in->ts_points);
        p->final_indexed = 1;
        p->final_instances = 1;
        p->final_nout = in->ds_nout;
        if (in->shape == AGX_PR_VS_TESS_GS) {      /* GG6T2: the GS chain over the DS records, sized by agx_prerast_tess_chain2 */
            uint32_t gsi = in->gs_instances ? in->gs_instances : 1u;

            if (in->so && in->gs_dynamic && (add_grid(p, AGX_PRK_GS_COUNT, 2, 1, heap_only, 1) || add_grid(p, AGX_PRK_PREFIX_SUM, 2, 1, heap_only, 1) ||
                                             add_grid(p, AGX_PRK_PRE_GS, 2, 1, heap_only, 1)))
                return -1;
            if (add_grid(p, AGX_PRK_GS_CS, 2, 1, heap_only, 1))
                return -1;
            p->ts_gs = 1;
            p->ts_gs_topo = p->final_topology;
            p->ts_gs_nout = in->gs_nout;
            p->ts_gs_nrs = in->gs_nrs ? in->gs_nrs : 1u;
            p->gs_maxv = in->gs_maxvert * gsi;
            p->gs_win = agx_prerast_gs_index_window(in->gs_out_topo, p->gs_maxv);
            p->final_topology = strip_topology(in->gs_out_topo);
            p->final_nout = in->gs_nout;
        }
        break;
    }
    }
    /* the area of the draw: parameter blocks, VS records, GS records, GS index buffer, counters */
    p->params_bytes = al256((uint64_t)p->nlaunch * AGX_PR_PARAM_BYTES);
    p->vsout_off = p->params_bytes;
    p->gsout_off = p->vsout_off + al256(p->vsout_bytes);
    p->ib_off = p->gsout_off + al256(p->gsout_bytes);
    p->counts_off = p->ib_off + al256(p->ib_bytes);
    p->bytes = p->counts_off + al256(p->counts_bytes);
    p->result_off = p->counts_bytes >= 64u ? p->counts_off + p->counts_bytes - 64u : 0;
    for (i = 0; i < p->nlaunch; i++)
        p->l[i].param_off = (uint64_t)i * AGX_PR_PARAM_BYTES;
    p->final_stride = 16u * p->final_nout;
    p->final_vb_off = in->shape == AGX_PR_VS_GS ? p->gsout_off : 0;
    if (p->bytes > AGX_PR_HEAP_MAX)
        return refuse(p, "prerast heap: the draw needs more than 256 MiB");
    return 0;
}

uint32_t agx_prerast_tess_topology(uint32_t domain, uint32_t points) { return points ? 1u : domain == 2u ? 2u : 4u; }

int agx_prerast_tess_chain2(agx_prerast_plan *p, uint32_t nidx, uint32_t npts, uint32_t ds_nout)
{
    uint32_t i, dthr = p->ts_gs ? nidx : npts;   /* GG6T2: before a GS, one DS thread (and record) per index */
    uint64_t pal = ((uint64_t)dthr + AGX_PR_LOCAL - 1u) / AGX_PR_LOCAL * AGX_PR_LOCAL, thr = 0, thr_al = 0;

    if (!p->cpu_read)
        return refuse(p, "prerast: not a tessellation plan");
    if (pal / AGX_PR_LOCAL > AGX_PR_MAX_GROUPS)
        return refuse(p, "prerast: more than 65535 x 64 tessellated points in one draw");
    p->ts2_pts_off = 0;
    p->ts2_ib_off = al256(16u * (uint64_t)npts);
    p->ts2_ds_off = p->ts2_ib_off + al256(4u * (uint64_t)nidx);
    p->ts2_bytes = p->ts2_ds_off + al256(pal * 16u * ds_nout);
    if (p->ts_gs) {                              /* GG6T2: the GS chain's areas (the GG6G layout: count words + result block, records, index windows), whole groups */
        thr = nidx / agx_prerast_topo_verts(p->ts_gs_topo);
        thr_al = (thr + AGX_PR_LOCAL - 1u) / AGX_PR_LOCAL * AGX_PR_LOCAL;
        if (thr_al / AGX_PR_LOCAL > AGX_PR_MAX_GROUPS)
            return refuse(p, "prerast: more than 65535 x 64 tessellated primitives into a geometry shader");
        p->ts2_gscnt_off = p->ts2_bytes;
        p->ts2_result_off = p->ts2_gscnt_off + thr_al * 16u + 64u;
        p->ts2_gsout_off = p->ts2_gscnt_off + al256(thr_al * 16u + 128u);
        p->ts2_gsib_off = p->ts2_gsout_off + al256(thr_al * p->ts_gs_nrs * p->gs_maxv * 16u * p->ts_gs_nout);
        p->ts2_bytes = p->ts2_gsib_off + al256(thr_al * p->gs_win * 4u);
        p->gs_threads = (uint32_t)thr;
    }
    for (i = 0; i < p->nlaunch; i++) {
        agx_prerast_launch *l = &p->l[i];

        if (l->kernel == AGX_PRK_DS_CS) {
            l->threads = dthr;
            l->groups = (uint32_t)(pal / AGX_PR_LOCAL);
        } else if (l->chain == 2 && (l->kernel == AGX_PRK_GS_COUNT || l->kernel == AGX_PRK_GS_CS)) {
            l->threads = (uint32_t)thr;
            l->groups = (uint32_t)(thr_al / AGX_PR_LOCAL);
        } else if (l->chain == 2 && l->kernel == AGX_PRK_PREFIX_SUM) {
            l->threads = AGX_PR_LOCAL;
            l->groups = 1;
        } else if (l->chain == 2 && l->kernel == AGX_PRK_PRE_GS) {
            l->threads = 1;
            l->groups = 1;
        }
    }
    p->final_count = p->ts_gs ? (uint32_t)(thr * p->gs_win) : nidx;
    return 0;
}

uint32_t agx_prerast_topo_verts(uint32_t t)
{
    return t == 1u ? 1u : t == 2u || t == 3u ? 2u : t == 4u || t == 5u ? 3u : t == 10u || t == 11u ? 4u : t == 12u || t == 13u ? 6u : 0u;
}

/* the tokenised program: version token (program type 2 = GS in bits 16..31), length token, then instructions (opcode bits 0..10, length bits 24..30; customdata: length in the next token) */
int agx_prerast_gs_parse(const void *tokens, uint32_t nbytes, agx_prerast_gs_info *gi)
{
    const uint32_t *t = (const uint32_t *)tokens;
    uint32_t n, i, seen = 0;

    memset(gi, 0, sizeof *gi);
    gi->instances = 1;
    if (!t || nbytes < 8u || ((t[0] >> 16) & 0xffffu) != 2u)
        return -1;
    n = t[1] < nbytes / 4u ? t[1] : nbytes / 4u;
    for (i = 2; i < n;) {
        uint32_t op = t[i] & 0x7ffu, len = (t[i] >> 24) & 0x7fu;

        if (op == 0x35u)                         /* customdata */
            len = i + 1u < n ? t[i + 1] : 0;
        if (!len)
            return -1;
        if (op == 0x5du) {                       /* dcl_inputprimitive: 1 point, 2 line, 3 triangle, 6 line adj, 7 triangle adj */
            uint32_t pr = (t[i] >> 11) & 0x3fu;
            gi->in_verts = pr == 1u ? 1u : pr == 2u ? 2u : pr == 3u ? 3u : pr == 6u ? 4u : pr == 7u ? 6u : 0u;
            seen |= 1u;
        } else if (op == 0x5cu) {                /* dcl_outputtopology: 1 point list, 3 line strip, 5 triangle strip */
            uint32_t tp = (t[i] >> 11) & 0x7fu;
            gi->out_topo = tp == 1u ? 1u : tp == 3u ? 2u : tp == 5u ? 3u : 0u;
            seen |= 2u;
        } else if (op == 0x5eu && len >= 2u && i + 1u < n) {   /* dcl_maxout */
            gi->maxvert = t[i + 1];
            seen |= 4u;
        } else if (op == 0xceu && len >= 2u && i + 1u < n) {   /* dcl_gsinstances */
            gi->instances = t[i + 1] ? t[i + 1] : 1u;
        } else if (op == 0x8fu && len >= 3u && i + 2u < n) {   /* dcl_stream m<n>: the operand's index token */
            gi->streams |= 1u << (t[i + 2] & 3u);
        }
        i += len;   /* an operand word past n (a truncated stream) is not read: the declaration then does not count */
    }
    if (!gi->streams)
        gi->streams = 1u;
    return seen == 7u && gi->in_verts && gi->out_topo && gi->maxvert ? 0 : -1;
}

void agx_prerast_gs_so_static(uint32_t threads, const int32_t stat[4], uint32_t npv, const uint32_t buf_stream[4], const agx_prerast_so_buf buf[4], agx_prerast_gs_so *r)
{
    uint64_t fit[4] = {~0ull, ~0ull, ~0ull, ~0ull};
    uint32_t b, s;

    memset(r, 0, sizeof *r);
    for (b = 0; b < 4; b++) {
        uint64_t per = (uint64_t)npv * buf[b].stride;

        r->off[b] = r->filled[b] = buf[b].filled;
        if (!buf[b].used || !buf[b].bound || !per || buf_stream[b] > 3u)
            continue;
        if ((buf[b].size > buf[b].filled ? (buf[b].size - buf[b].filled) / per : 0u) < fit[buf_stream[b]])
            fit[buf_stream[b]] = buf[b].size > buf[b].filled ? (buf[b].size - buf[b].filled) / per : 0u;
    }
    for (s = 0; s < 4; s++) {
        r->generated[s] = stat[s] > 0 ? (uint64_t)threads * (uint32_t)stat[s] : 0u;
        r->written[s] = r->generated[s] < fit[s] ? r->generated[s] : fit[s];
        r->overflow[s] = r->written[s] < r->generated[s];
    }
    for (b = 0; b < 4; b++)
        if (buf[b].used && buf[b].bound && buf_stream[b] <= 3u)
            r->filled[b] = buf[b].filled + (uint32_t)(r->written[buf_stream[b]] * npv * buf[b].stride);
}

uint64_t agx_prerast_heap_size_for(const agx_prerast_heap *h, uint64_t need)
{
    uint64_t want = h->used + need, sz = h->size ? h->size : AGX_PR_HEAP_MIN;

    while (sz < want && sz < AGX_PR_HEAP_MAX)
        sz *= 2u;
    return sz >= want ? sz : 0;
}

uint64_t agx_prerast_heap_take(agx_prerast_heap *h, uint64_t bytes)
{
    uint64_t off = h->used;

    bytes = al256(bytes);
    if (off + bytes > h->size) {
        h->refusals++;
        return ~(uint64_t)0;
    }
    h->used = off + bytes;
    return off;
}

void agx_prerast_heap_reset(agx_prerast_heap *h) { h->used = 0; }

/* ---------------- GG6S stream output ---------------- */

int agx_prerast_so_parse(const agx_prerast_so_in *e, uint32_t n, const uint32_t *strides, uint32_t nstrides, uint32_t rast_stream, agx_d11_so_decl *out, const char **why)
{
    uint32_t i, off[4] = {0, 0, 0, 0};

    memset(out, 0, sizeof *out);
    *why = NULL;
    if (n > AGX_D11_SO_MAX || (n && !e)) {
        *why = "stream output: more than 64 declaration entries";
        return -1;
    }
    if (rast_stream > 3u && rast_stream != AGX_D11_SO_NO_RAST) {
        *why = "stream output: rasterized stream out of range";
        return -1;
    }
    for (i = 0; i < n; i++) {
        agx_d11_so_ent *t = &out->ent[i];
        uint32_t m = e[i].mask & 15u, c0 = 0, nc = 0;

        if (e[i].slot > 3u || e[i].stream > 3u) {
            *why = "stream output: output slot or stream out of range";
            return -1;
        }
        while (m && !(m & 1u)) {
            m >>= 1;
            c0++;
        }
        while (m & 1u) {
            m >>= 1;
            nc++;
        }
        if (!nc || m) {
            *why = "stream output: an entry's component mask is empty or not contiguous";
            return -1;
        }
        t->stream = (uint8_t)e[i].stream;
        t->slot = (uint8_t)e[i].slot;
        t->gap = e[i].reg == 0xffffffffu;
        if (!t->gap && e[i].reg > 31u) {
            *why = "stream output: output register out of range";
            return -1;
        }
        t->reg = t->gap ? 0xffu : (uint8_t)e[i].reg;
        t->comp0 = t->gap ? 0u : (uint8_t)c0;
        t->ncomp = (uint8_t)(t->gap ? c0 + nc : nc);  /* a gap's mask is its component count from x */
        t->off = (uint16_t)off[t->slot];
        off[t->slot] += 4u * t->ncomp;
    }
    out->nent = n;
    for (i = 0; i < 4; i++)
        out->stride[i] = i < nstrides && strides ? strides[i] : off[i];
    for (i = 0; i < 4; i++)
        if (off[i] > out->stride[i]) {
            *why = "stream output: the entries of a slot exceed its stride";
            return -1;
        }
    out->rast_stream = rast_stream;
    return 0;
}

uint32_t agx_prerast_so_prim(uint32_t topology, uint32_t *strip)
{
    *strip = topology == 3u || topology == 5u;
    switch (topology) {
    case 1: return 1;
    case 2: case 3: return 2;
    case 4: case 5: return 3;
    default: return 0;
    }
}

int agx_prerast_so_static(uint32_t topology, uint32_t count, uint32_t instances, const agx_prerast_so_buf buf[4], agx_prerast_so_res *r)
{
    uint32_t strip, vpp = agx_prerast_so_prim(topology, &strip), b, ninst = instances ? instances : 1u;
    uint64_t fit = ~(uint64_t)0;

    memset(r, 0, sizeof *r);
    if (!vpp)
        return -1;
    r->ppi = count < vpp ? 0u : strip ? count - vpp + 1u : count / vpp;
    r->needed = (uint64_t)r->ppi * ninst;
    for (b = 0; b < 4; b++) {
        uint64_t per = (uint64_t)vpp * buf[b].stride, cap;

        r->off[b] = r->filled[b] = buf[b].filled;
        if (!buf[b].used || !buf[b].bound || !per)
            continue;
        cap = buf[b].size > buf[b].filled ? (buf[b].size - buf[b].filled) / per : 0u;
        if (cap < fit)
            fit = cap;
    }
    r->written = r->needed < fit ? r->needed : fit;
    r->overflow = r->written < r->needed;
    for (b = 0; b < 4; b++)
        if (buf[b].used && buf[b].bound)
            r->filled[b] = buf[b].filled + (uint32_t)(r->written * vpp * buf[b].stride);
    return 0;
}

uint32_t agx_prerast_drawauto_count(uint32_t filled, uint32_t offset, uint32_t stride)
{
    return stride && filled > offset ? (filled - offset) / stride : 0u;
}
