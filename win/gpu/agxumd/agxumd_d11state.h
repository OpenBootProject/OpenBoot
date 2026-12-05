// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_d11state.h - state objects, views, shaders, the state shadow setters, the PSO-key cache, predraw and the draw / dispatch entries of the native D3D11 UMD
 * (D3D11-UMD-NOTES.md N2.4, N2.6; task T3).  Portable: no Windows header.  The WDK glue (agxumd_ddi_d3d11_draw.c) fills the *_desc structs below from the D3D10 / D3D11 DDI
 * arguments (the enum values of comparison, blend, stencil op, cull, fill, filter and address are the D3D12 values the core stores) and calls these functions.
 * Bodies: agxumd_d11state.c.  The tracker (agx_d11_touch / set_kind / flush) and the identities (agx_d11_bind_note) are T2 / T1 bodies. */
#ifndef AGXUMD_D11STATE_H
#define AGXUMD_D11STATE_H
#include "agxumd_prerast.h"

#include <stdint.h>
#include <stddef.h>
#include "agxumd_d11ctx.h"
#include "agxumd_dxbc.h"

#define AGX_D11_OBJ_MAGIC 0x4f424a31u      /* "OBJ1" */
#define AGX_D11_VIEW_MAGIC 0x56455731u     /* "VEW1" */
#define AGX_D11_IL_MAX 32u
#define AGX_D11_SIG_MAX 64u
#define AGX_D11_PSO_TABLE0 2048u
#define AGX_D11_APPEND_ALIGNED 0xffffffffu

/* kinds of state object (one small-id free list per kind) */
enum { AGX_D11_OK_NONE = 0, AGX_D11_OK_BLEND, AGX_D11_OK_DSS, AGX_D11_OK_RS, AGX_D11_OK_SAMPLER, AGX_D11_OK_IL, AGX_D11_OK_VS, AGX_D11_OK_PS, AGX_D11_OK_CS, AGX_D11_OK_GS, AGX_D11_OK_HS, AGX_D11_OK_DS, AGX_D11_OK_COUNT };
/* stage indexes of the shadow */
enum { AGX_D11_S_VS = 0, AGX_D11_S_PS = 1, AGX_D11_S_CS = 2, AGX_D11_S_GS = 3, AGX_D11_S_HS = 4, AGX_D11_S_DS = 5 };
/* kinds of view */
enum { AGX_D11_VK_RTV = 1, AGX_D11_VK_DSV, AGX_D11_VK_SRV, AGX_D11_VK_UAV };

/* ---- descriptions the glue fills (D3D12-valued enums) ---- */
typedef struct agx_d11_blend_desc {
    uint32_t alpha_to_coverage, independent;
    agx_scene_blend_rt rt[AGX_SCENE_MAX_RT];
} agx_d11_blend_desc;
typedef struct agx_d11_dss_desc {
    uint32_t depth_enable, depth_write, depth_func, stencil_enable, stencil_read_mask, stencil_write_mask;
    struct agx_stencil_face front, back;
} agx_d11_dss_desc;
typedef struct agx_d11_rs_desc {
    uint32_t fill_mode, cull_mode, front_ccw;
    int32_t depth_bias;
    float depth_bias_clamp, slope_scaled_depth_bias;
    uint32_t depth_clip_enable, scissor_enable, multisample_enable;
} agx_d11_rs_desc;
typedef struct agx_d11_view_desc {
    uint32_t kind;                       /* AGX_D11_VK_* */
    uint32_t format;                     /* DXGI view format, 0 = the resource's */
    uint32_t mip, nmips, first_slice, nslices;
    uint32_t first_elem, num_elem, elem_bytes;   /* buffer views: element window, bytes per element (structured stride, 4 raw, format bytes) */
    uint32_t swizzle;                    /* Shader4ComponentMapping, 0 = identity */
    uint32_t is_buffer, is_array;
    uint32_t ctr_cell;                   /* GG5SPEC K.2 (AGX_GG_CSATOM): 1 + the cell of this UAV's append / consume counter in the device's counter pool, 0 = no counter */
    uint32_t ro;                         /* G4A S3: the DSV's D3D11 flags (1 = read-only depth, 2 = read-only stencil); 0 for every other view */
    uint32_t vdim;                       /* GG2C3: AGX_D11_DIM_* of the VIEW (TEX1D / TEX2D / TEX3D / CUBE), 0 = not given (views made before the support bit); cube views count first_slice / nslices in faces */
} agx_d11_view_desc;

/* ---- objects ---- */
/* GG5SPEC T.1: the compute pipeline variants of one compute shader for the typed buffer formats of the views bound at a dispatch (at most 4; a fifth distinct set refuses the dispatch) */
typedef struct agx_d11_cvars { uint32_t n, id[4], fmt[4][24]; } agx_d11_cvars;
/* GG6F: a geometry / hull / domain shader object (or a GS object with stream output whose code is a VS or NULL): the DXBC is kept for the prerast compiles of later rounds */
/* the SO declaration (agx_d11_so_decl) is in agxumd_prerast.h (GG6S: parsed there, host-tested) */
typedef struct agx_d11_stage {
    void *dxbc; uint32_t dxbc_bytes;     /* NULL: a GS-with-SO object without code (the bound VS's outputs are captured) */
    uint32_t nin, nout;                  /* signature entries */
    agx_dxbc_sig_entry in[32], out[32];
    uint32_t has_so; agx_d11_so_decl so;
    uint32_t code_vs;                    /* GG6S: the code is a vertex shader (D3D10_SB program type 1: a VS-only stream-output object, Wine stream_output_vs / vertex_id) */
    /* GG6G: the compiler's static SO primitive counts per stream of one GS thread (agx3c_result.gs_static; -1 = data dependent); gs_props 0 = not known (the chain then counts on the GPU) */
    uint32_t gs_props; int32_t gs_static[4];
    agx_front_shader gfs;                /* GG6G2 (AGX_GG_GS): the GS's code as the compiler takes it (agx_front_gshader_create: DXIL from dxilconv, or the container); code NULL = not converted */
} agx_d11_stage;
typedef struct agx_d11_sobj {
    agx_d11_obj h;                       /* sid (the key of the PSO cache) */
    uint32_t magic, kind;                /* AGX_D11_OBJ_MAGIC, AGX_D11_OK_* */
    union {
        agx_pso_state ps;                /* BLEND / DSS / RS: the fields of its own piece are meaningful, the rest hold the defaults */
        agx_sampler_desc smp;
        struct { agx_front_elem el[AGX_D11_IL_MAX]; uint32_t n; } il;
        struct { agx_front_shader fs; uint32_t cpso, cpso_state; agx_d11_cvars *cv; uint32_t out_nreg, out_pos; } sh;   /* GG6FIX: VS output registers (max + 1) and SV_Position's register (0xff none), from the DDI signature */
        agx_d11_stage *stage;            /* GG6F: GS / HS / DS */   /* VS / PS: fs; CS: fs + the lazily built compute pipeline id (state 0 none, 1 built, -1 refused) */
    } u;
} agx_d11_sobj;

struct agx_d11_view {
    uint32_t magic;
    agx_d11_view_desc d;
    agx_d11_res *res;                    /* NULL: a null view */
    uint32_t cached_id;                  /* ident id the cache below was built from (0 = none) */
    int cache_ok;                        /* 1 = tgt / srv valid for cached_id, -1 = the identity cannot be resolved (logged) */
    agx_target tgt;                      /* RTV / DSV */
    agx_srv srv;                         /* SRV */
};

/* ---- the device-level T3 state (small ids, PSO cache, counters), attached to the context as ctx->sdev ---- */
typedef struct agx_d11_sdev agx_d11_sdev;
agx_d11_sdev *agx_d11_sdev_create(agx_front *front, agx_d11_dev *d11, agx_d3d11_log_fn log);
void agx_d11_sdev_destroy(agx_d11_sdev *s);
/* statistics for the host tests and the flush summary */
typedef struct agx_d11_sstats { uint32_t pso_created, pso_hits, pso_refused, pso_entries, allocs, draws, skipped, objs_live, deferred_pending, cpso_created; } agx_d11_sstats;
void agx_d11_sdev_stats(const agx_d11_sdev *s, agx_d11_sstats *out);

/* ---- state objects (N2.4 "converted once, at Create") ---- 0 = ok, negative = refused */
int agx_d11_blend_create(agx_d11_sdev *s, const agx_d11_blend_desc *d, agx_d11_sobj *o);
int agx_d11_dss_create(agx_d11_sdev *s, const agx_d11_dss_desc *d, agx_d11_sobj *o);
int agx_d11_rs_create(agx_d11_sdev *s, const agx_d11_rs_desc *d, agx_d11_sobj *o);
int agx_d11_sampler_create(agx_d11_sdev *s, const agx_sampler_desc *d, agx_d11_sobj *o);
/* elements as the DDI gives them (AlignedByteOffset may be AGX_D11_APPEND_ALIGNED: resolved here per slot from the format sizes) */
int agx_d11_il_create(agx_d11_sdev *s, const agx_front_elem *el, uint32_t n, agx_d11_sobj *o);
/* kind AGX_D11_OK_VS / PS / CS.  sigs may be NULL (a DXIL / container shader).  AGX_FRONT_OK = 0, else the AGX_FRONT_E_* the core returned (the object is left unusable, magic 0) */
int agx_d11_shader_create(agx_d11_sdev *s, uint32_t kind, const void *bytes, const agx_dxbc_sigs *sigs, agx_d11_sobj *o);
/* the object takes over an already built core shader (host tests, and a glue that built it with its own front call): *fs is copied, ownership moves to the object */
int agx_d11_shader_adopt(agx_d11_sdev *s, uint32_t kind, const agx_front_shader *fs, agx_d11_sobj *o);
/* GG6F: kind AGX_D11_OK_GS / HS / DS; bytes may be NULL (a stream-output object without code); sigs / so may be NULL.  0 = ok, AGX_FRONT_E_* */
int agx_d11_stage_convertible(uint32_t kind, const agx_dxbc_sigs *sigs);          /* CRASH193 */
int agx_d11_stage_create(agx_d11_sdev *s, uint32_t kind, const void *bytes, uint32_t nbytes, const agx_dxbc_sigs *sigs, const agx_d11_so_decl *so, agx_d11_sobj *o);
/* D3D11.1 signature conversion: entry_bytes 12 (D3D11_1DDIARG_SIGNATURE_ENTRY: no stream / type / precision) or 20 (..._ENTRY2, the layout of agx_dxbc_sig_entry); out has room for cap entries.  Returns n, or -1 */
int agx_d11_sig_convert(const void *entries, uint32_t n, uint32_t entry_bytes, agx_dxbc_sig_entry *out, uint32_t cap);
/* DestroyXxx: the core objects go to ctx->after_flush when the open list may reference them (ops_since_flush != 0), else at once.  The runtime frees the object's memory after the call. */
/* 0 = ok; -1 = no memory for the deferral: the object was destroyed at once (nothing leaks), the caller reports a device error */
int agx_d11_obj_destroy(agx_d11_ctx *ctx, agx_d11_sobj *o);
/* run by the flush (N2.3 step 5) after the list was executed: performs the deferred destroys */
void agx_d11_run_after_flush(agx_d11_ctx *ctx);

/* ---- views (identity-tagged cache, N1.1) ---- */
void agx_d11_view_init(agx_d11_view *v, agx_d11_res *res, const agx_d11_view_desc *d);

/* ---- GG5SPEC K.2: UAV append / consume counters (AGX_GG_CSATOM).  One 4 KiB suballocation per device, 16-byte cells, AGX_D11_NCTR live counters; the counter belongs to the UAV view ---- */
#define AGX_D11_NCTR 256u
#define AGX_D11_CTR_KEEP 0xffffffffu          /* an initial count of -1 keeps the counter */
/* take a cell for a new counter view: 0 + *cell1 (1-based), or -1 (the pool is full / has no memory) */
int  agx_d11_ctr_alloc(agx_d11_sdev *s, uint32_t *cell1);
void agx_d11_ctr_free(agx_d11_sdev *s, uint32_t cell1);
/* the GPU address of a cell (0 for cell1 == 0 or before the pool exists) and the pool's identity */
uint64_t agx_d11_ctr_va(const agx_d11_sdev *s, uint32_t cell1);
agx_d11_ident *agx_d11_ctr_ident(const agx_d11_sdev *s);
/* Set*UnorderedAccessViews with initial counts: views[i] (NULL allowed) gets counts[i] unless it is AGX_D11_CTR_KEEP; the writes are recorded in list order (CPU immediate writes) */
void agx_d11_set_uav_counts(agx_d11_ctx *ctx, uint32_t n, agx_d11_view *const *views, const uint32_t *counts);
/* CopyStructureCount: the 4-byte counter of `uav` into dst_ident at dst_off (0 for a view without a counter, as WARP does); 0 = recorded, -1 = refused (logged) */
int  agx_d11_copy_structure_count(agx_d11_ctx *ctx, agx_d11_ident *dst, uint32_t dst_off, const agx_d11_view *uav);
/* the agx_target (RTV / DSV) or agx_srv (SRV) of the view's resource's CURRENT identity: rebuilt when res->cur->id != cached_id.  NULL = cannot be resolved (logged once per view by the caller) */
const agx_target *agx_d11_view_target(agx_d11_view *v);
const agx_srv *agx_d11_view_srv(agx_d11_view *v);
/* DEPTHSRV (AGX_GG_DEPTHSRV): the read state of a colour-typed SRV over a depth allocation of the generator (a resource of a depth class, agx_gen1_zs_class): the compressed 2-D read state of the
 * plane's colour twin over the plane the ZLS store wrote, data then tag plane (DEPTHSRV.md 1).  `res_dxgi` = the resource format, `view_dxgi` = the SRV format, `va` = the allocation.
 * NULL = ok (out = the 32-byte state); else the reason the view has no state (the caller skips the draw with it) */
const char *agx_d11_depth_srv_desc(uint32_t res_dxgi, uint32_t view_dxgi, uint32_t w, uint32_t h, uint32_t mips, uint32_t layers, uint32_t first_mip, uint64_t va, uint8_t out[32]);
/* G7IMPLA2: the same for a depth plane of levels / layers (the zshape allocation).  `mips` / `layers` = the resource, `first_mip` / `nmips` = the view's level range, `first_slice` / `nslices` = its slices
 * (array_view: a Texture2DArray view of the whole array), `zshape` = the resource is the zshape allocation (agx_zview_make) */
typedef struct agx_d11_depth_srv_shape { uint32_t mips, layers, first_mip, nmips, first_slice, nslices, array_view, zshape; } agx_d11_depth_srv_shape;   /* array_view 2 (ZVALCUBE): a whole one-cube view (layers = 6) of a cube depth allocation */
const char *agx_d11_depth_srv_desc_ex(uint32_t res_dxgi, uint32_t view_dxgi, uint32_t w, uint32_t h, const agx_d11_depth_srv_shape *sh, uint64_t va, uint8_t out[32]);
/* the identity a view reads / writes now (NULL for a null view) */
agx_d11_ident *agx_d11_view_ident(const agx_d11_view *v);

/* ClearView (D3D11.1) of a render target or a 2-D unordered access view: color[4] float, rects = the D3D rectangles (NULL / 0 = the whole view).  A render target with no rectangle (or one that covers
 * it) takes the GPU clear pass; partial rectangles and UAVs are CPU fills (PRE op).  0 = done or accepted as nothing to clear (null, buffer, mip > 0, depth, video views), -1 = refused with a
 * log line (a format the packer does not know): never a device error. */
int agx_d11_clear_view(agx_d11_ctx *ctx, agx_d11_view *v, const float color[4], const agx_rect *rects, uint32_t nrects);
/* GG1: the clear of a view over a MEMORY-ONLY texture (CPU fill when the format packs trivially, else logged and skipped).  1 = handled, 0 = the view is not over a memory-only resource.  `u` for an integer UAV
 * clear (is_float 0), `f` for a colour; rects in texels (NULL / 0 = whole level) */
int agx_d11_clear_memonly(agx_d11_ctx *ctx, agx_d11_view *v, int is_float, const uint32_t u[4], const float f[4], const agx_rect *rects, uint32_t nrects);
/* ClearUnorderedAccessViewUint / Float: the whole view (buffer window or every slice of level 0).  0 = done, -1 = refused with a log line */
int agx_d11_clear_uav(agx_d11_ctx *ctx, agx_d11_view *v, int is_float, const uint32_t u[4], const float f[4]);

/* ---- the state shadow (N2.4): every setter stores, sets dirty bits when the value changed, and calls agx_d11_bind_note; none records into the list ---- */
void agx_d11_state_dirty_all(agx_d11_state *st);          /* every dirty bit, called by the flush (N2.3 step 4) and by predraw when the list id moved */
void agx_d11_set_shader(agx_d11_ctx *c, uint32_t stage, agx_d11_sobj *o);
void agx_d11_set_il(agx_d11_ctx *c, agx_d11_sobj *o);
void agx_d11_set_blend(agx_d11_ctx *c, agx_d11_sobj *o, const float factor[4], uint32_t sample_mask);
void agx_d11_set_dss(agx_d11_ctx *c, agx_d11_sobj *o, uint32_t stencil_ref);
void agx_d11_set_rs(agx_d11_ctx *c, agx_d11_sobj *o);
void agx_d11_set_topology(agx_d11_ctx *c, uint32_t d3d10_topology);
void agx_d11_set_vbs(agx_d11_ctx *c, uint32_t start, uint32_t n, agx_d11_res *const *res, const uint32_t *stride, const uint32_t *offset);
void agx_d11_set_ib(agx_d11_ctx *c, agx_d11_res *res, uint32_t dxgi_format, uint32_t offset);
/* first16 / num16 in 16-byte constants (D3D11.1 offsets); num16 == 0: the rest of the identity */
void agx_d11_set_cbs(agx_d11_ctx *c, uint32_t stage, uint32_t start, uint32_t n, agx_d11_res *const *res, const uint32_t *first16, const uint32_t *num16);
void agx_d11_set_srvs(agx_d11_ctx *c, uint32_t stage, uint32_t start, uint32_t n, agx_d11_view *const *views);
void agx_d11_set_samplers(agx_d11_ctx *c, uint32_t stage, uint32_t start, uint32_t n, agx_d11_sobj *const *smp);
/* the RT set: n views (NULL entries allowed), dsv */
void agx_d11_set_rts(agx_d11_ctx *c, uint32_t n, agx_d11_view *const *rtv, agx_d11_view *dsv);
void agx_d11_set_uavs(agx_d11_ctx *c, int ps, uint32_t start, uint32_t n, agx_d11_view *const *uav);
/* GG6F: SoSetTargets (n <= 4; offset 0xffffffff = append from the filled-size cell, GG6S) */
void agx_d11_set_so(agx_d11_ctx *c, uint32_t n, agx_d11_res *const *res, const uint32_t *offset);
void agx_d11_set_viewports(agx_d11_ctx *c, uint32_t n, const agx_viewport *vp);
void agx_d11_set_scissors(agx_d11_ctx *c, uint32_t n, const agx_rect *rc);

/* ---- draws and dispatches (T2 / glue call these; each = predraw + record) ---- */
void agx_d11_draw(agx_d11_ctx *c, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex, uint32_t first_instance);
void agx_d11_draw_indexed(agx_d11_ctx *c, uint32_t index_count, uint32_t instance_count, uint32_t first_index, int32_t base_vertex, uint32_t first_instance);
void agx_d11_draw_indirect(agx_d11_ctx *c, int indexed, agx_d11_res *args, uint32_t args_offset);
void agx_d11_dispatch(agx_d11_ctx *c, uint32_t x, uint32_t y, uint32_t z);
void agx_d11_dispatch_indirect(agx_d11_ctx *c, agx_d11_res *args, uint32_t args_offset);

/* ---- GenMips (N2.6): the decision is the GPU blit chain, level i -> i + 1, each level its own sub-identity id.  0 = recorded, -1 = refused (logged) ---- */
int agx_d11_genmips(agx_d11_ctx *c, agx_d11_view *srv);
void agx_d11_genmips_set_pso(agx_d11_ctx *c, uint32_t pso);   /* host tests: use this pipeline id instead of compiling the kernel */
int agx_d11_genmips_states(uint32_t dxgi, uint32_t w, uint32_t h, uint32_t layers, uint32_t mips, uint32_t slice, uint32_t level, uint64_t alloc_va, uint8_t src[32], uint8_t dst_read[32], uint8_t dst_write[32]);   /* GENMIPS: the SRV / UAV states of one dispatch (G6DEC 3) */
int agx_d11_genmips_states_ex(uint32_t dxgi, uint32_t w, uint32_t h, uint32_t layers, uint32_t mips, uint32_t slice, uint32_t level, uint64_t alloc_va, int plain, uint8_t src[32], uint8_t dst_read[32], uint8_t dst_write[32]);   /* GENMIPS4: plain != 0 = the uncompressed states (AGXUMD_GENMIPS_PLAIN) */
/* the plan alone (host test): level l (1 .. nmips - 1) of an RGBA8-class texture: *src / *dst the srv / target of level l - 1 / l with their sub-identity ids from `ids[l]` */
int agx_d11_genmips_plan(const agx_d11_ident *id, uint32_t level, uint32_t ids_prev, uint32_t ids_cur, agx_srv *src, agx_target *dst, agx_rect *srcr, agx_rect *dstr);

#endif /* AGXUMD_D11STATE_H */
