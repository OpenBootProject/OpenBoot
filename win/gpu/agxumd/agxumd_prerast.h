// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_prerast.h - GG6SPEC 3 / 5.1 (GG6F foundation): geometry shaders, stream output and tessellation emulated in compute ("prerast" kernels, Mesa's poly / asahi model).
 * Portable: no Windows header.  Pure parts (host-tested, tests/agxumd_host/test_prerast.c): the per-context prerast heap (a CPU bump allocator, 16 MiB doubled up to 256 MiB) and the planner
 * agx_prerast_plan (which kernels, grids, heap areas, slot tables, the final draw).  The d11 layer (agxumd_d11state.c agx_d11_prerast_draw) records a plan in split mode (5.1).
 * Everything here runs only under AGX_GG_SO / GS / TESS (agxumd_gg.h). */
#ifndef AGXUMD_PRERAST_H
#define AGXUMD_PRERAST_H

#include <stdint.h>

/* pipeline shapes (GG6SPEC 3.2) */
enum { AGX_PR_NONE = 0, AGX_PR_VS_SO, AGX_PR_VS_GS, AGX_PR_VS_TESS, AGX_PR_VS_TESS_GS };

/* kernels of a chain; AGX_PRK_COUNT sizes the per-context internal PSO table */
enum { AGX_PRK_NONE = 0, AGX_PRK_VS_CS, AGX_PRK_GS_COUNT, AGX_PRK_PREFIX_SUM, AGX_PRK_PRE_GS, AGX_PRK_GS_CS, AGX_PRK_HS_CS, AGX_PRK_TESS_COUNT, AGX_PRK_TESS_EMIT,
       AGX_PRK_DS_CS, AGX_PRK_SO_ADVANCE, AGX_PRK_TESS_EMIT2, AGX_PRK_COUNT };   /* TESS_EMIT2: the quad emit kernel is two (points, indices; GEO2) */
const char *agx_prerast_kernel_name(uint32_t k);

/* kernel buffer slots (GG6SPEC 6 "internal descriptor model"): slot k of a launch names one of these */
enum { AGX_PRS_NONE = 0, AGX_PRS_HEAP, AGX_PRS_VB0, AGX_PRS_IB, AGX_PRS_SO0, AGX_PRS_SO1, AGX_PRS_SO2, AGX_PRS_SO3, AGX_PRS_CB0 /* + n: the stage's b<n> */ };

#define AGX_PR_LOCAL        64u          /* threads per group of every 1-D prerast kernel */
#define AGX_PR_MAX_GROUPS   65535u       /* groups per dimension (COMPUTE.md 6.5): a longer grid is split into launches with a base thread */
#define AGX_PR_MAX_LAUNCH   48u        /* HSSPLIT: a split hull shader is up to 32 + 1 launches */
#define AGX_PR_MAX_FINAL    8u           /* cells of the final record (the general vertex mode limit) */
#define AGX_PR_P_WORDS      7u           /* = AGX3C_VSCS_P_WORDS of agx3c.h: count, base, vertices per instance, first, base vertex, first instance, record offset */
#define AGX_PR_P_SO_WORDS   13u          /* = AGX3C_VSCS_P_SO_WORDS: + SO primitives per instance, primitives to write, SO byte offset of slots 0..3 (GG6S) */
#define AGX_PR_PARAM_BYTES  128u         /* one parameter block per launch (AGX3C_VSCS_P_* 13 words, AGX3C_GSCS_P_* 16, AGX3C_PG_P_* 21); each launch's heap slot 0 starts at its block */
#define AGX_PR_HEAP_MIN     (16ull << 20)
#define AGX_PR_HEAP_MAX     (256ull << 20)

typedef struct agx_prerast_in {
    uint32_t shape;                      /* AGX_PR_* */
    uint32_t topology;                   /* D3D11 primitive topology of the draw (IA) */
    uint32_t indexed, index_bytes;       /* 2 or 4 */
    uint32_t count, instances;           /* vertices or indices; instances (0 is taken as 1) */
    uint32_t first, first_instance;      /* first vertex / first index */
    int32_t  base_vertex;
    uint32_t vs_nout;                    /* output registers of the VS (record cells, position first) */
    uint32_t gs_nout, gs_maxvert, gs_instances, gs_out_topo;   /* GS: output cells, maxvertexcount, [instance(n)], output primitive 1 point / 2 line strip / 3 triangle strip */
    uint32_t gs_nrs;                     /* GG6G: record areas per GS thread (the rasterised stream + the SO streams, agx3c_result.gs_nrs; 0 is taken as 1) */
    uint32_t gs_dynamic;                 /* GG6G: some SO stream's primitive count is not static: gs_count -> prefix_sum -> pre_gs run before gs_cs (only with SO bound) */
    uint32_t hs_ncp_out, ds_nout;        /* HS output control points, DS output cells */
    uint32_t hs_stride;                  /* GG6T: bytes of one patch's HS output (agx3c_result.ts_hs_stride) */
    uint32_t hs_split;                   /* HSSPLIT: hs_ncp_out + 1 = the hull shader runs as hs_ncp_out control-point launches (sub 1..n) + one patch-constant launch (sub 0xffff); 0 = one launch */
    uint32_t ts_domain, ts_points;       /* GG6T: 0 tri / 1 quad / 2 isoline; point output (the final topology) */
    uint32_t so;                         /* stream output is bound */
    uint32_t vs_ncb;                     /* constant buffers the VS reads (b0..b<n-1>) */
} agx_prerast_in;

typedef struct agx_prerast_launch {
    uint32_t kernel;                     /* AGX_PRK_* */
    uint32_t chain;                      /* 1, or 2 = after the CPU read of the tessellation totals (3.4) */
    uint32_t groups, base;               /* 1-D grid of AGX_PR_LOCAL threads; first thread of the launch; groups 0 = sized after chain 1 */
    uint32_t threads;                    /* threads of the launch (the parameter COUNT) */
    uint32_t sub;                        /* HSSPLIT (HS_CS only): 0 = the whole hull shader, k + 1 = control point k, 0xffff = the patch constants */
    uint64_t param_off;                  /* heap offset of the launch's parameter block */
    uint32_t nslot; uint8_t slot[8];     /* AGX_PRS_* per kernel buffer slot */
} agx_prerast_launch;

typedef struct agx_prerast_plan {
    uint32_t nlaunch; agx_prerast_launch l[AGX_PR_MAX_LAUNCH];
    uint64_t params_bytes;               /* the parameter blocks, at heap offset 0 of the draw's area */
    uint64_t vsout_off, vsout_bytes;     /* VS records */
    uint64_t gsout_off, gsout_bytes;     /* GS records (rasterised stream) */
    uint64_t ib_off, ib_bytes;           /* GS index buffer (u32, restart 0xffffffff) */
    uint64_t counts_off, counts_bytes;   /* GS / tessellation counters, prefix sums */
    uint64_t result_off;                 /* GG6G: pre_gs's result block (generated[4], written[4], overflow[4], bytes per SO buffer[4]) inside the counts area */
    uint32_t gs_threads, gs_win, gs_maxv;   /* GG6G: GS threads (input primitives x draw instances; [instance(n)] is a loop in the thread), index words and vertex slots per thread */
    uint64_t bytes;                      /* the whole area of the draw (sum of the above, 256-byte aligned parts) */
    uint32_t cpu_read;                   /* 1: chain 2 waits for the totals of chain 1 (tessellation) */
    uint32_t ts_patches;                 /* GG6T: patches of the draw (input patches x instances); the HS outputs are in gsout_*, the count words (4 per patch) in counts_* */
    uint64_t ts2_pts_off, ts2_ib_off, ts2_ds_off, ts2_bytes;   /* GG6T: the second area (agx_prerast_tess_chain2), offsets from its start */
    /* GG6T2 (AGX_PR_VS_TESS_GS): ds_cs runs one thread per tessellator index (records = a plain list of ts_gs_topo), the GS kernels run in chain 2 over them; their count words / result
     * block, records and index buffer follow in the second area */
    uint32_t ts_gs, ts_gs_topo, ts_gs_nout, ts_gs_nrs;
    uint64_t ts2_gscnt_off, ts2_result_off, ts2_gsout_off, ts2_gsib_off;
    /* the final draw (3.3) */
    uint32_t final_app_vs;               /* 1: the app's VS + PS as recorded (VS + SO with a rasterised stream) */
    uint32_t final_topology;             /* D3D11 topology of the final draw (list / strip forms) */
    uint32_t final_indexed, final_count, final_instances;
    uint32_t final_nout, final_stride;   /* record cells, 16 * cells */
    uint64_t final_vb_off;               /* heap offset of the records the final draw fetches */
    const char *why;                     /* refusal reason (the plan is not usable), NULL = ok */
} agx_prerast_plan;

/* the planner (GG6SPEC 3.2 / 3.4): 0 = ok, -1 = refused (plan->why) */
int agx_prerast_plan_make(const agx_prerast_in *in, agx_prerast_plan *plan);
/* GG6T (3.4): chain 2 of a tessellation plan once the CPU has read the totals of chain 1 (indices, points): the second area (points 16 bytes each, the u32 index buffer, the DS records for whole
 * groups) is laid out from its offset 0 in plan->ts2_*; the DS_CS launch gets its grid and the final draw its count.  0 = ok, -1 = refused (plan->why) */
int agx_prerast_tess_chain2(agx_prerast_plan *plan, uint32_t nidx, uint32_t npts, uint32_t ds_nout);
/* (AGX_PR_VS_TESS_GS: the DS records are one per index, then the GS areas; the GS launches get their grids, gs_threads and the final count are set) */
/* GG6T2: the D3D11 list topology of the tessellator's output (1 point / 2 line / 4 triangle list) for a domain (0 tri, 1 quad, 2 isoline) and point mode */
uint32_t agx_prerast_tess_topology(uint32_t domain, uint32_t points);
/* primitives of `count` vertices in a D3D11 topology (lists, strips, adjacency, patch lists), 0 for an unknown topology */
uint32_t agx_prerast_prims(uint32_t topology, uint32_t count);
/* Mesa's DYNAMIC_INDEXED index window of one GS thread (calculate_max_indices: maxvert vertices of the output topology incl. one restart per primitive; no power-of-two rounding) */
uint32_t agx_prerast_gs_index_window(uint32_t out_topo, uint32_t maxvert);

/* GG6G: what the tokenised GS program declares (dcl_inputprimitive, dcl_outputtopology, dcl_maxout, dcl_gsinstances, dcl_stream): 0 = ok, -1 = not a GS program / a declaration missing.
 * in_verts = vertices per input primitive (1, 2, 3, 4 adjacent lines, 6 adjacent triangles), out_topo = 1 point / 2 line strip / 3 triangle strip, streams = bit s per declared stream (none = stream 0) */
typedef struct agx_prerast_gs_info { uint32_t in_verts, out_topo, maxvert, instances, streams; } agx_prerast_gs_info;
int agx_prerast_gs_parse(const void *tokens, uint32_t nbytes, agx_prerast_gs_info *gi);
/* vertices per primitive of a D3D11 GS input topology (1..5, 10..13), 0 = not a GS input */
uint32_t agx_prerast_topo_verts(uint32_t topology);
/* ---- GG6S stream output (GG6SPEC 4.1 - 4.3) ---- */
/* the SO declaration of a GS-with-SO object: entries in declaration order; reg = output register (0xff: a gap of ncomp components), off = byte offset of the entry in a vertex of its output slot */
#define AGX_D11_SO_MAX 64u
#define AGX_D11_SO_NO_RAST 0xffffffffu            /* D3D11_SO_NO_RASTERIZED_STREAM */
typedef struct agx_d11_so_ent { uint8_t stream, slot, reg, comp0, ncomp, gap; uint16_t off; } agx_d11_so_ent;
typedef struct agx_d11_so_decl { uint32_t nent; agx_d11_so_ent ent[AGX_D11_SO_MAX]; uint32_t stride[4]; uint32_t rast_stream; } agx_d11_so_decl;
/* one D3D11DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY: the runtime already resolved the semantic to a register (0xffffffff = gap) and the components to a mask (4 low bits xyzw) */
typedef struct agx_prerast_so_in { uint32_t stream, slot, reg, mask; } agx_prerast_so_in;
/* 0 = ok; -1 = refused (*why): more than 64 entries, slot / stream > 3, a mask that is empty or not contiguous.  nstrides 0 (the D3D10 form): stride = the packed size of the slot's entries */
int agx_prerast_so_parse(const agx_prerast_so_in *e, uint32_t n, const uint32_t *strides, uint32_t nstrides, uint32_t rast_stream, agx_d11_so_decl *out, const char **why);
/* vertices per primitive (1 / 2 / 3) and strip flag of a D3D11 topology for stream output without a GS: 0 = not a VS-SO topology (adjacency, patches, undefined) */
uint32_t agx_prerast_so_prim(uint32_t topology, uint32_t *strip);
/* the static-count SO of one draw (GG6SPEC 4.1 write rule, D3D11 overflow rule for primitives of one size): per SO slot used by the declaration, its buffer (bound, size in bytes, filled size, stride) */
typedef struct agx_prerast_so_buf { uint32_t used, bound, size, filled, stride; } agx_prerast_so_buf;
typedef struct agx_prerast_so_res {
    uint32_t ppi;                                /* primitives per instance */
    uint64_t needed, written;                    /* PrimitivesStorageNeeded / NumPrimitivesWritten of the draw */
    uint32_t overflow;                           /* 1: some primitive did not fit */
    uint32_t off[4], filled[4];                  /* byte offset of the draw's first primitive in slot b, the filled size after the draw */
} agx_prerast_so_res;
int agx_prerast_so_static(uint32_t topology, uint32_t count, uint32_t instances, const agx_prerast_so_buf buf[4], agx_prerast_so_res *r);
/* GG6G static-count SO of a GS draw (D3D11 overflow rule per stream): per stream the primitives one thread emits (static[s] >= 0), the SO slots of each stream; -> per stream generated / written,
 * per slot the offset of the draw's first primitive and the filled size after it.  npv = vertices per output primitive */
typedef struct agx_prerast_gs_so { uint64_t generated[4], written[4]; uint32_t overflow[4], off[4], filled[4]; } agx_prerast_gs_so;
void agx_prerast_gs_so_static(uint32_t threads, const int32_t stat[4], uint32_t npv, const uint32_t buf_stream[4], const agx_prerast_so_buf buf[4], agx_prerast_gs_so *r);

/* DrawAuto (4.2): vertices of a buffer filled to `filled` bytes, bound at `offset` with `stride` (0 when negative or the stride is 0) */
uint32_t agx_prerast_drawauto_count(uint32_t filled, uint32_t offset, uint32_t stride);

/* the prerast heap: one CPU-visible buffer per context (3.1), bump-allocated on the CPU; reset when the list that used it completed */
typedef struct agx_prerast_heap {
    uint64_t va, size, used;
    void *cpu;
    void *alloc_handle;                  /* the d11 layer's allocation */
    uint32_t grows, refusals;
} agx_prerast_heap;
/* the size the heap must have for `need` more bytes (16 MiB, doubled), or 0 when it would exceed AGX_PR_HEAP_MAX */
uint64_t agx_prerast_heap_size_for(const agx_prerast_heap *h, uint64_t need);
/* reserve `bytes` (256-byte aligned) from a heap of sufficient size: the offset, or ~0 when it does not fit (the caller grows first) */
uint64_t agx_prerast_heap_take(agx_prerast_heap *h, uint64_t bytes);
void agx_prerast_heap_reset(agx_prerast_heap *h);

#endif /* AGXUMD_PRERAST_H */
