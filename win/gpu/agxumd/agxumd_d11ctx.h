// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_d11ctx.h - the immediate context of the native D3D11 UMD: hazard tracker, flush and list-to-fence map, state shadow (D3D11-UMD-NOTES.md N2.2-N2.5).
 * Portable: no Windows header.  T2 owns agxumd_d11ctx.c (touch, flush, copies, queries); T3 owns the state shadow bodies (agxumd_d11state.c) and predraw.
 * Types and constants follow N2.3 / N2.4; the parts the notes elide ("...", the shadow's element types) are fixed here and listed in HEADERS.md. */
#ifndef AGXUMD_D11CTX_H
#define AGXUMD_D11CTX_H

#include <stdint.h>
#include <stddef.h>
#include "agxumd_front.h"
#include "agxumd_d3d11dev.h"
#include "agxumd_d11res.h"
#include "agxumd_prerast.h"

/* access kinds for agx_d11_touch (N2.2) */
enum { AGX_D11_A_GR = 0, AGX_D11_A_GW, AGX_D11_A_PRE_R, AGX_D11_A_PRE_W, AGX_D11_A_POST_R, AGX_D11_A_POST_W };

/* list kind (H4) */
enum { AGX_D11_KIND_NONE = 0, AGX_D11_KIND_RENDER, AGX_D11_KIND_COMPUTE };

/* flush reasons (N2.3 "Flush points"); AGX_D11_FLUSH_REASONS sizes ctx->flush_count */
enum {
    AGX_D11_FR_FLUSH = 0, AGX_D11_FR_PRESENT, AGX_D11_FR_MAP, AGX_D11_FR_QUERY, AGX_D11_FR_FENCE,
    AGX_D11_FR_H1, AGX_D11_FR_H2, AGX_D11_FR_H4, AGX_D11_FR_SETMODE, AGX_D11_FR_RESOLVE,
    AGX_D11_FR_CHUNKS, AGX_D11_FR_THRESHOLD, AGX_D11_FR_DESTROY,
    AGX_D11_FLUSH_REASONS
};

/* dirty bits of ctx->st.dirty (N2.4); AGX_D11_D_RT = the render-target set must be re-sent (N1.4) */
#define AGX_D11_D_PSO    0x01u   /* VS, PS, IL, BS, RS, DSS, topology class, sample mask or RT formats changed */
#define AGX_D11_D_RT     0x02u
#define AGX_D11_D_IB     0x04u
#define AGX_D11_D_VP     0x08u
#define AGX_D11_D_SC     0x10u
#define AGX_D11_D_BF     0x20u
#define AGX_D11_D_SREF   0x40u
#define AGX_D11_D_TOPO   0x80u
#define AGX_D11_D_ALL    0xffu

/* the D3D12 resource-state values agx_flist_barrier stores (H6): D3D12_RESOURCE_STATE_UNORDERED_ACCESS */
#define AGX_D11_ST_UAV   0x8u

/* shadow limits (N2.4, F8) */
#define AGX_D11_NSTAGE   6u      /* VS, PS, CS, GS, HS, DS (GG6F: the last three are bound only under AGX_GG_SO / GS / TESS) */
#define AGX_D11_NVB      16u
#define AGX_D11_NCB      14u
#define AGX_D11_NSRV     128u
#define AGX_D11_NSMP     16u
#define AGX_D11_NRTV     8u
#define AGX_D11_NUAV     8u
#define AGX_D11_NVP      16u

/* Objects the shadow points at.  T3 defines their bodies in agxumd_d11state.h; the shadow only needs the pointer and the 16-bit small id (stable, from a per-kind free list). */
typedef struct agx_d11_obj { uint16_t sid; /* T3 appends its converted core struct after this header */ } agx_d11_obj;
typedef struct agx_d11_view agx_d11_view;   /* RTV / DSV / SRV / UAV: identity-tagged cache (T3) */

typedef struct agx_d11_state {
    /* pipeline objects (stage index 0 VS, 1 PS, 2 CS) */
    agx_d11_obj *vs, *ps, *cs, *il, *bs, *dss, *rs;
    agx_d11_obj *gs, *hs, *ds;                    /* GG6F: stage objects (agx_d11_stage), NULL without the phase-6 bits */
    struct { agx_d11_res *res; uint32_t offset; } so[4];   /* GG6F: SoSetTargets (offset 0xffffffff = append) */
    float    blend_factor[4];
    uint32_t sample_mask, stencil_ref, topology;
    struct { agx_d11_res *res; uint32_t stride, offset; } vb[AGX_D11_NVB];
    struct { agx_d11_res *res; uint32_t format, offset; } ib;
    struct { agx_d11_res *res; uint32_t first16, num16; } cb[AGX_D11_NSTAGE][AGX_D11_NCB];
    agx_d11_view *srv[AGX_D11_NSTAGE][AGX_D11_NSRV];
    agx_d11_obj  *smp[AGX_D11_NSTAGE][AGX_D11_NSMP];
    agx_d11_view *rtv[AGX_D11_NRTV], *dsv;  uint32_t nrtv;
    agx_d11_view *uav_ps[AGX_D11_NUAV], *uav_cs[AGX_D11_NUAV];
    agx_viewport vp[AGX_D11_NVP];  uint32_t nvp;
    agx_rect     sc[AGX_D11_NVP];  uint32_t nsc;
    /* dirty words: one global plus per-class slot bitmasks */
    uint32_t dirty;                               /* AGX_D11_D_* */
    uint32_t vb_dirty;                            /* bit per VB slot */
    uint32_t cb_dirty[AGX_D11_NSTAGE];            /* bit per CB slot */
    uint32_t srv_dirty[AGX_D11_NSTAGE][AGX_D11_NSRV / 32u];
    uint32_t smp_dirty[AGX_D11_NSTAGE];
    uint32_t uav_dirty;
    /* PSIMGRO: the synthetic pixel SRVs of the bound pipeline's read-only RW textures (psro_sync): ro_view[k] stands in st->srv[PS][ro_t[k] - 1] (0 = none) while the pipeline has such a texture; ro_saved[k] = the app's view there */
    agx_d11_view *ro_view[8], *ro_saved[8];   /* ro_view: heap, made on first use, freed by agx_d11_prerast_fini */
    uint16_t ro_t[8];
    struct agx_d11_res *bsz_res;                 /* PSBUFSZ: the internal DEFAULT constant buffer that carries the pixel size table (UpdateSubresource per draw), made on first use, freed by agx_d11_prerast_fini */
} agx_d11_state;

typedef struct agx_d11_ctx {
    agx_d3d11_dev *dev;  agx_front *front;  agx_kmt *k;  agx_kmt_ctx *kctx;
    uint8_t rtbind_nomark;   /* LOADZERO: set around the render-target bind touches (a bind is not a use that makes the content nonzero) */
    agx_flist list;      uint32_t list_id;      /* starts at 1; ++ at every flush that executed something */
    uint32_t kind;                              /* H4: AGX_D11_KIND_* */
    agx_d11_ident **touched; uint32_t ntouched, captouched;
    agx_d11_chunk **tchunks; uint32_t ntchunks, captchunks;   /* chunks used by this list */
    struct { uint32_t list_id; uint64_t fence; } lf[64];      /* the fence of executed list ids, ring by list_id & 63 */
    uint32_t ops_since_flush, passes_since_flush;
    uint32_t flush_count[AGX_D11_FLUSH_REASONS];
    agx_d11_state st;                           /* N2.4 */
    /* the elided "..." of N2.3, fixed here */
    agx_d11_dev *d11;                           /* the identity state (N1) this context allocates from */
    uint32_t skipped_draws;                     /* H5 and refused-state draws */
    uint32_t skipped_support;                   /* GG1: draws / dispatches skipped because a bound view is over a MEMORY-ONLY resource (also counted in skipped_draws for draws) */
    uint32_t flush_empty, flush_refused;        /* N2.3 steps 1 and 2 counters */
    void **after_flush;  uint32_t nafter_flush, capafter_flush;   /* deferred core destroys (N2.4), run in N2.3 step 5: agx_d11_run_after_flush(ctx) */
    /* T2 additions (appended; nothing above moved) */
    agx_d3d11_log_fn log;                       /* the UMD's line logger (NULL: silent) */
    uint32_t flush_total, ops_total, passes_total, flist_errors, raw_hazards;
    struct { uint32_t id, slot; } h5_seen[16];  uint32_t nh5_seen;    /* H5: (identity, slot) pairs already logged */
    uint32_t copy_refused;                      /* copies agx_d11_copy refused */
    uint32_t ident_changed_calls;               /* agx_d11_res_ident_changed calls (diagnostic, host tests) */
    struct agx_d11_sdev *sdev;                  /* T3: small ids, PSO-key cache, counters (agxumd_d11state.c) */
    /* P9HANG round 23: the scratch texture of copies inside ONE compressed texture (DComp's retained-content copies of a surface's atlas: the copy pass cannot sample the target it renders, the CPU
     * path has no encoder): src box -> scratch -> dst, two copy passes; grown on demand, freed at DestroyDevice */
    struct agx_d11_res *sc_res;
    uint32_t sc_w, sc_h, sc_fmt;
    /* GG6SPEC 3.1 / 5.1 (GG6F): the prerast heap (an agx_d11_res buffer the allocator hook gives; NULL hook = no heap: such draws are skipped), the internal compute PSO of each kernel
     * (0 = not built: the draw is skipped with the kernel's name) and the passthrough vertex objects of the final draw per cell count (NULL = not built) */
    agx_prerast_heap prh;  agx_d11_res *prh_res;
    agx_d11_res *(*prh_alloc)(struct agx_d11_ctx *ctx, uint64_t bytes);
    uint32_t prerast_pso[AGX_PRK_COUNT];
    struct agx_d11_sobj *prerast_ptvs[AGX_PR_MAX_FINAL + 1], *prerast_ptil[AGX_PR_MAX_FINAL + 1];
    uint32_t prerast_draws, prerast_skipped;  const char *prerast_why;
    uint32_t prh_own;                           /* GG6S: prh_res came from agx_d11_prh_alloc_default (the context frees it) */
    uint32_t prh_list;                          /* GG6S: the list that last took heap space (the heap is reset once it completed) */
    struct agx_d11_vscs_pso *vscs; uint32_t nvscs;   /* GG6S: the VS_CS pipelines built so far (per vertex shader + compile key) */
    struct agx_d11_sobj *prerast_cvs[8], *prerast_cil[8];  uint32_t prerast_cn[8], prerast_cncl[8], prerast_cncu[8], prerast_clay[8], prerast_cvp[8], prerast_cpid[8], prerast_ncv;   /* GEO3 PTVS0: passthrough objects with clip / cull / layer / viewport record cells (cells, nclip, ncull, layer | hw << 8, viewport) */
    uint32_t prerast_pt_own;                    /* GG6G2: bit n = prerast_ptvs[n] / prerast_ptil[n] were made by ptvs_get (freed with the context) */
    struct agx_d11_gscs_pso *gscs; uint32_t ngscs;   /* GG6G2: the GS_CS main / count pipelines built so far (per GS code hash + compile key) */
    struct agx_d11_gscs_pso *tscs; uint32_t ntscs;   /* GG6T: the HS_CS / DS_CS pipelines (per code hash + compile key; ts[] = the HS / DS properties) */
    uint64_t ts_hs_launches;                         /* HSSPLIT: HS_CS dispatches issued (one per draw, ncp_out + 1 per draw of a split hull shader) */
    unsigned prerast_ts[2][8];                       /* GG6T2: the HS / DS properties (agx_rtc_prog.ts) of a host test's fixed HS_CS / DS_CS pipelines (prerast_pso) */
    uint32_t tess_pso[7];                            /* GG6T: the tessellator kernels AGX3C_TSK_* (built once per context; a host test may set them) */
    uint64_t ts_hs_invocations, ts_ds_invocations;   /* GG6T: patches through the HS, tessellated points through the DS (pipeline statistics HSInvocations / DSInvocations) */
    /* GG6G2 (GG6SPEC 4.1-4.3): GS draws with stream output and data-dependent counts: pre_gs's result block is read on the CPU once their list completed (agx_d11_so_resolve), then the
     * filled sizes (filled0 + the bytes pre_gs added) and the SO statistics are right; every reader of them resolves first (flushing the open list when it holds such a draw) */
    struct { uint32_t list_id; uint64_t off; struct agx_d11_res *heap, *buf[4]; uint32_t filled0[4]; uint32_t count_only; } so_pend[16]; uint32_t nso_pend;
    uint32_t pred_skip;   /* PREDIC (MISC.md): SetPredication resolved the predicate: draws / dispatches / clears / copies are skipped while it is 1 */
    uint64_t so_written[4], so_needed[4]; uint32_t so_overflow[4];   /* GG6SPEC 4.3: SO statistics per stream, counted at record time (static counts); queries take differences */   /* recorded / skipped emulated draws, the last skip reason */
    struct agx_d11_res *occl_res;               /* G7IMPLA2: the visibility buffer (AGX_D11_OCCL_SLOTS x 8 bytes, zero at allocation, one slot per Begin of an occlusion query, never reused) */
    uint32_t occl_next;                         /* slots handed out */
    struct agx_d3d11_query *occl_q;             /* the occlusion query between Begin and End that owns a slot: its draws count into it */
    uint64_t occl_est;                          /* QUERYSTAT: running sum of the coverage estimates of the recorded draws (occlusion queries take differences) */
    uint32_t cs_local;                          /* QUERYSTAT: threads per group of the compute pipeline of the last prepared dispatch (0 = unknown) */
    struct agx_d3d11_query *stats_q;            /* GG4SPEC Q.3 (AGX_GG_OCCL): the active PIPELINE_STATISTICS query (between Begin and End), draws are counted into it at record time */
} agx_d11_ctx;

#define AGX_D11_OCCL_SLOTS 4096u                /* 32 KiB of 8-byte slots (G7DECA 6: stride 8, the query_index field is 15 bits) */
/* G7IMPLA2: before a draw is recorded: the active query's slot (or none) into the list, the buffer touched for GPU write */
void agx_d11_occl_commit(agx_d11_ctx *ctx, agx_flist *l);
uint64_t agx_d11_occl_unwrap(uint64_t hw, uint64_t est);  /* OCCL32: the hardware slot sum is the count modulo 2^32 (agxumd_d11ctx.c) */

/* ---- tracker and flush (T2, N2.2 / N2.3) ---- */
/* touch ident in the open list with AGX_D11_A_*; applies H1-H4 (may flush first) and ORs in the bits */
void agx_d11_touch(agx_d11_ctx *ctx, agx_d11_ident *ident, uint32_t access);
/* touch a chunk used by the open list (N1.5 / N2.3) */
void agx_d11_touch_chunk(agx_d11_ctx *ctx, agx_d11_chunk *chunk);
/* classify the list kind before recording a GPU op or a dispatch (H4): flushes on a RENDER/COMPUTE mix; kind = AGX_D11_KIND_RENDER / _COMPUTE */
void agx_d11_set_kind(agx_d11_ctx *ctx, uint32_t kind);
/* closes the list, executes it, stamps fences, resets (N2.3); reason = AGX_D11_FR_*.  Does nothing (counts flush_empty) when the list holds no op. */
void agx_d11_flush(agx_d11_ctx *ctx, uint32_t reason);
/* list-to-fence map: the fence of an executed list id (conservative for ids that left the ring), and whether it is done */
uint64_t agx_d11_fence_of_list(const agx_d11_ctx *ctx, uint32_t list_id);
/* GG6G2: apply the pending GS stream-output results (so_pend) whose lists completed; flush = 1: flush the open list and wait for every pending one first */
void agx_d11_so_resolve(agx_d11_ctx *ctx, int flush);
int      agx_d11_list_done(agx_d11_ctx *ctx, uint32_t list_id);
void     agx_d11_set_predication(agx_d11_ctx *ctx, struct agx_d3d11_query *q, int value);   /* PREDIC: q NULL clears it; an OCCLUSION_PREDICATE / SO overflow predicate query is resolved now (flush + wait) */

/* ---- context lifetime (T2) ---- */
/* d11 may be NULL in a test with no identity layer.  Logs the H7 warning when AGXUMD_BUSY has bit 1 (AsyncDeep) on.  0 = ok, -1 = out of memory */
int  agx_d11_ctx_init(agx_d11_ctx *ctx, agx_d3d11_dev *dev, agx_d11_dev *d11, agx_front *front, agx_d3d11_log_fn log);
/* frees the arrays and the core list; the caller flushes first (agx_d11_flush(ctx, AGX_D11_FR_DESTROY)) */
void agx_d11_ctx_fini(agx_d11_ctx *ctx);
/* an op was recorded (T3 after a draw, T2 after its own): counts it, and flushes at the thresholds (8192 ops / 32 passes, N2.3).  passes = render passes the op started (0 or 1) */
void agx_d11_op_recorded(agx_d11_ctx *ctx, uint32_t passes);

/* ---- hazards the draw path asks for (T2 owns the rules, T3 calls them from predraw / dispatch) ---- */
/* H5: srv is bound at `slot` and is also an attachment of the draw.  Returns 1 = skip the draw (logs once per (identity id, slot), counts skipped_draws) */
int  agx_d11_h5_check(agx_d11_ctx *ctx, const agx_d11_ident *srv, uint32_t slot, const agx_d11_ident *const *attach, uint32_t nattach);
/* H4 + H6 before recording a dispatch: sets the kind COMPUTE (flush on a render list), touches every UAV GW and records agx_flist_barrier(id, UAV, UAV) for each one an earlier dispatch of this list wrote */
void agx_d11_dispatch_prep(agx_d11_ctx *ctx, agx_d11_ident *const *uavs, uint32_t nuav);

/* ---- copies (N2.4 "Copies") ---- */
typedef struct agx_d11_copy_desc {
    uint32_t is_buffer;                 /* 1: buffer -> buffer */
    uint64_t dst_off, src_off, bytes;   /* buffer: byte offsets into the identities, bytes 0 = to the end of the source */
    uint32_t dst_x, dst_y, dst_z;       /* texture mip 0 / slice 0: where the box lands */
    uint32_t src_sub;                   /* GG3B (AGX_GG_ZSHAPE): the source subresource (mip + slice * mips) of a depth allocation of levels / layers; 0 otherwise */
    uint32_t has_box;  int32_t box[6];  /* source box: left top front right bottom back */
} agx_d11_copy_desc;
/* ResourceCopy / ResourceCopyRegion / ResourceConvert*: classify (blit pass = GPU op, post, pre), flush where H1 / H2 / H4 say, touch, record.  desc NULL = whole texture mip 0.
 * 0 = recorded, -1 = refused (logged; the copy is dropped, no device error) */
int  agx_d11_copy(agx_d11_ctx *ctx, agx_d11_ident *dst, agx_d11_ident *src, const agx_d11_copy_desc *desc);
/* the agx_target an identity describes at mip 0 (what agx_target_from_resource makes for the D3D12 path); 0 = ok */
int  agx_d11_ident_target(const agx_d11_ident *id, agx_target *out);

/* ---- clears (N2.4 "Clears"): the caller resolves the view to the identity and to its agx_target ---- */
void agx_d11_clear_rtv(agx_d11_ctx *ctx, agx_d11_ident *id, const agx_target *t, const float rgba[4]);
int  agx_d11_resolve_msaa(agx_d11_ctx *ctx, agx_d11_ident *dst, agx_d11_ident *src, uint32_t fmt);   /* GG3M: ResolveSubresource folded into the last pass (store-and-resolve): 0, or -1 (dropped by the caller); fmt 0 = the resources' formats, else (TYPELESS) the format both are resolved as */
void agx_d11_clear_dsv(agx_d11_ctx *ctx, agx_d11_ident *id, const agx_target *t, uint32_t clear_flags, float depth, uint32_t stencil);
void agx_d11_uav_clear(agx_d11_ctx *ctx, agx_d11_ident *id, const agx_uav_clear *c);     /* a PRE op (H2) */
void agx_d11_write_imm(agx_d11_ctx *ctx, agx_d11_ident *id, uint64_t va, uint32_t value);   /* GG5SPEC K.2: one 32-bit CPU write at va (inside id), recorded in list order */

/* ---- fences: SignalFence / WaitForFence flush first (N2.3) ---- */
void agx_d11_fence_flush(agx_d11_ctx *ctx);
/* pfnResourceReadAfterWriteHazard / pfnShaderResourceViewReadAfterWriteHazard: no-ops, counted (the tracker already orders everything, F10) */
void agx_d11_raw_hazard(agx_d11_ctx *ctx);

/* ---- queries on the list model (N2.5) ---- */
#define AGX_D11_GETDATA_DO_NOT_FLUSH 0x01u   /* D3D10_DDI_GET_DATA_DO_NOT_FLUSH */
void agx_d11_query_begin(agx_d11_ctx *ctx, agx_d3d11_query *q);
void agx_d11_query_end(agx_d11_ctx *ctx, agx_d3d11_query *q);
void agx_d11_stats_dispatch(agx_d11_ctx *ctx, uint32_t gx, uint32_t gy, uint32_t gz);   /* QUERYSTAT: CSInvocations = groups x threads per group */
void agx_d11_stats_tess(agx_d11_ctx *ctx, uint64_t points);                              /* QUERYSTAT: DSInvocations (tessellated points, known after the CPU read of chain 1) */
void agx_d11_stats_draw(agx_d11_ctx *ctx, uint32_t d3d_topology, uint32_t count, uint32_t instances);   /* Q.3: one recorded draw into the active statistics query */
/* 0 = data written, 1 = still drawing (the DDI reports DXGI_DDI_ERR_WASSTILLDRAWING), -1 = bad size / not ended */
int  agx_d11_query_get(agx_d11_ctx *ctx, agx_d3d11_query *q, void *data, uint32_t size, uint32_t flags);
void agx_d11_query_destroy(agx_d11_ctx *ctx, agx_d3d11_query *q);

/* ---- draw path (T3, N2.4): resolves dirty state, creates / looks up the PSO, records the bindings; returns 0 = ok, nonzero = the draw is skipped (state refused or H5) ---- */
int  agx_d11_predraw(agx_d11_ctx *ctx, int is_indexed);
/* GG6F: a GS / HS / DS stage or SO targets are bound (and their bit is set): the draw goes agx_d11_prerast_draw instead of the plain record */
int  agx_d11_prerast_bound(const agx_d11_ctx *ctx);
/* GG6SPEC 5.1 split mode: plan, heap, the compute list of the prerast kernels, then the final draw in a render list.  0 = recorded, 1 = skipped (ctx->prerast_why) */
int  agx_d11_prerast_draw(agx_d11_ctx *ctx, int indexed, uint32_t count, uint32_t instances, uint32_t first, int32_t base_vertex, uint32_t first_instance);
/* GG6SPEC 4.2 (AGX_GG_SO): DrawAuto: vertices from the filled size of the buffer at IA slot 0; a buffer that was never a stream-output target draws nothing */
void agx_d11_draw_auto(agx_d11_ctx *ctx);
/* GG6S: the default prerast heap allocator (an own buffer allocation of the context's identity state) */
agx_d11_res *agx_d11_prh_alloc_default(agx_d11_ctx *ctx, uint64_t bytes);
/* GG6G2: frees the context's GS pipelines table and the passthrough objects it made (DestroyDevice) */
void agx_d11_prerast_fini(agx_d11_ctx *ctx);

#endif /* AGXUMD_D11CTX_H */
