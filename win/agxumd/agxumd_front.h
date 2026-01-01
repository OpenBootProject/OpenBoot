// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_front.h - the logic between the D3D12 DDI entry points and the command-list IR, portable (libc + the other portable agxumd files, no Windows headers).
 *
 * The DDI files (agxumd_ddi_dev.c, agxumd_ddi_list.c, agxumd_ddi_queue.c, agxumd_adapter.c) are thin: they unpack the runtime's structures into the plain
 * arguments below and map the result codes to HRESULTs.  Everything else lives here and is driven by the host tests with the kmt fake:
 *   - shader registration by hash (CreateVertexShader / CreatePixelShader): the exact bytes the runtime handed over are hashed (agx_shader_key) and looked up in
 *     the shader cache; a miss logs ONE line naming the hash, so the offline tool (tests/agxumd_host/tools/agxumd_shcache.py) can be fed, and fails the create;
 *   - the pipeline state (vertex layout, target format, topology class) and its registration with the generator;
 *   - the render-target layout rule of a committed resource;
 *   - the recording of a command list: the state is CAPTURED faithfully into the IR (every draw of a pass, indexed draws, vertex / index buffers, up to 8 colour
 *     targets and a depth target, clears per target, one SRV + one sampler, texture uploads; agxumd_cmd.h) and can be serialised into the scene struct
 *     (agx_front_scene, agxumd_scene.h).  Only what cannot be captured at all (more than one viewport, a fan topology, clear rectangles ...) is refused at
 *     recording through the list's error callback;
 *   - ExecuteCommandLists: generator v1 first (the scene classes of agxumd_gen1.h, built from the program pack registered for the pass's shader pair; its refusals carry a reason);
 *     a list v1 refuses (no pack for the pair, or outside its class) goes to generator v0 when there is one, else it is refused with v1's reason.  Generator v0 stays as the fallback
 *     and as the test oracle of the template path.  The generator-v0 check: whatever the template generator cannot draw (other target size, several targets, depth, more than one
 *     draw or pass, indexed draws, other vertex layout, a texture, blending ...) is refused HERE, with a log line "command list refused: <reason>" per reason,
 *     the list's error callback and a count, never dropped silently; then the generator instead of the stub, the ABI v2 blob through kmt.
 *
 * AGX UNRESOLVED(blob-source): the template (.rpl) and the shader cache file are loaded by the Windows side at CreateDevice from a path in the registry or next
 * to the DLL (agxumd_blob_win.c) and handed in here as bytes.  Captured bytes are not shipped in this repository; no document of ours says where a release would
 * get them from.  Without them the front still exists, every shader create fails with a log line, nothing is submitted.
 */
#ifndef AGXUMD_FRONT_H
#define AGXUMD_FRONT_H

#include <stddef.h>
#include <stdint.h>
#include "agxumd_cmd.h"
#include "agxumd_scene.h"
#include "agxumd_gen.h"
#include "agxumd_gen1.h"
#include "agxumd_kmt.h"
#include "agxumd_shader.h"
#include "agxumd_dxbc.h"
#include "agxumd_rtc.h"
#include "agxumd_cdisp.h"
#include "agxumd_cfront.h"
#include "agxumd_video.h"

#ifdef __cplusplus
extern "C" {
#endif

/* result codes */
#define AGX_FRONT_OK 0
#define AGX_FRONT_E_ARG        -1
#define AGX_FRONT_E_BYTES      -2   /* the shader bytes are not a recognisable object */
#define AGX_FRONT_E_NOMEM      -3
#define AGX_FRONT_E_SHADER_UNKNOWN -4   /* hash not in the cache (or no cache loaded): logged */
#define AGX_FRONT_E_UNSUPPORTED -5  /* the template cannot express it: logged */
#define AGX_FRONT_E_NOGEN      -6
#define AGX_FRONT_E_NO_SHADER  -7   /* runtime compile refused and no pack / cache entry to fall back to: the pipeline is not created (logged) */

/* error classes reported through a list's callback; the Windows side maps them to E_NOTIMPL / E_INVALIDARG / E_FAIL */
#define AGX_FRONT_ERR_NOTIMPL    1
#define AGX_FRONT_ERR_INVALIDARG 2
#define AGX_FRONT_ERR_FAIL       3
/* LINES.md: or'ed into the class when the list fails inside ExecuteCommandLists (a closed list the runtime already accepted).  The Windows side then reports DEVICE REMOVED through the
 * DEVICE's error callback instead of the list's (a list error after Close is not a state D3D11On12 survives: agx-int-122, dwm AV at d3d11on12+0x384a0); the refusal is logged and counted
 * (agx_front_exec_refusals) as before */
#define AGX_FRONT_ERR_EXEC       0x100

/* the DXGI_FORMAT values the layout / target rules name are in agxumd_scene.h (AGX_DXGI_*) */

typedef void (*agx_front_log_fn)(void *user, const char *line);

/* a program pack (agxumd_progpack.h) for the pair of shaders with these keys (FNV-1a of the bytes the runtime hands over: logged by CreateVertexShader / CreatePixelShader).  Generator v1
 * builds the passes of the scene class it covers from the pack; the bytes are copied. */
typedef struct agx_front_pack { uint64_t vs_key, ps_key; const void *data; size_t len; } agx_front_pack;

/* shader mode (runtime compile, agxumd_rtc.h): OFF = the program packs only (the M2 pack aliasing included), AUTO = compile through libagx3c, a pipeline the compiler refuses uses the pack of its
 * shader pair when there is one, ONLY = compile or fail the pipeline creation */
#define AGX_RTC_MODE_OFF  0
#define AGX_RTC_MODE_AUTO 1
#define AGX_RTC_MODE_ONLY 2

typedef struct agx_front_config {
    const void *tpl;  size_t tpl_len;      /* AGXRPL01 template container; copied */
    const void *shc;  size_t shc_len;      /* AGXSHC01 shader cache; copied */
    agx_front_log_fn log;  void *log_user; /* one finished line per call, no trailing newline */
    const agx_front_pack *packs;  uint32_t npacks;   /* generator v1: one pack per shader pair */
    int rtc_mode;                          /* AGX_RTC_MODE_*; not OFF: the front owns an agx_rtc */
    const char *shader_override_dir;       /* INTEGRATION.md 013: AGXUMD_SHADER_OVERRIDE / ShaderOverridePath (NULL or "" = off): <dir>/<hash>.<vs|ps|cs>.bin replaces a compiled program */
    const char *shader_cache_dir, *shader_cache_fallback;   /* SHADERCACHE (AGX_GG_SHADERCACHE): the on-disk cache directory and the one used when it is not writable; NULL = off.  Used only with the bit */
    uint64_t shader_cache_cap;             /* SHADERCACHE: size cap in bytes, 0 = the default (256 MB) */
    uint64_t rtc_tpl_depth_vs, rtc_tpl_depth_ps; /* agx-depth: the pair of the pack that is the template of the plain class with a depth32_float target (0, 0 = none) */
    uint64_t rtc_tpl_ms_vs[3], rtc_tpl_ms_ps[3]; /* GG3SPEC M.2 (AGX_GG_MSAA): the pairs of the packs that are the templates of the 2x / 4x / 8x MSAA classes (0, 0 = none) */
    uint64_t rtc_tpl_zonly_vs, rtc_tpl_zonly_ps; /* GG2SPEC A.1 (AGX_GG_ZONLY): the pair of the pack that is the template of the zonly class: a pass with no colour target and a pipeline with no pixel shader (0, 0 = none) */
    uint64_t rtc_tpl_vl_vs[4], rtc_tpl_vl_ps[4];   /* PACKS G3 / R3: the pairs of the capture-derived Load templates (2-target + depth Load, array slice, 3-D plane), CAPIMPL3 P2: [3] the no-attachment template; 0, 0 = none */
    uint64_t rtc_tpl_x3_vs, rtc_tpl_x3_ps;   /* MSAA6 B1 (AGX_GG_MSSTORE2): the pair of the 4x three-target store-only template (x3st, class 19; 0, 0 = none) */
    uint64_t rtc_tpl_msl_vs[2], rtc_tpl_msl_ps[2]; /* G3FB I3 (AGX_GG_MSAA): the pairs of the 4x MSAA Load templates, Load / Store and Load / Resolve (0, 0 = none) */
    uint64_t rtc_tpl_load_vs, rtc_tpl_load_ps; /* agx-load: the pair of the pack that is the template of the plain class drawn into a loaded colour target (0, 0 = none) */
    uint64_t rtc_tpl_idx_vs, rtc_tpl_idx_ps;   /* the pair of the pack that is the template of the indexed class (0, 0 = none) */
    uint64_t rtc_tpl_tex_vs, rtc_tpl_tex_ps;   /* generator v2: the pair of the pack that is the template of the textured class (0, 0 = none); compiled pairs are also registered against it */
    uint64_t rtc_tpl_vs, rtc_tpl_ps;       /* the pair of the pack (in `packs`) that is the template of the plain triangle class: compiled records replace its vertex / fragment code records */
} agx_front_config;

typedef struct agx_front agx_front;

/* Always returns a front (NULL only for out of memory).  Missing / invalid blobs are logged and leave the generator absent. */
agx_front *agx_front_create(agx_kmt *kmt, const agx_front_config *cfg);
void agx_front_destroy(agx_front *f);
int agx_front_has_generator(const agx_front *f);        /* generator v0 (template + shader cache) */
int agx_front_has_gen1(const agx_front *f);             /* generator v1 (at least one program pack) */
agx_rtc *agx_front_rtc(agx_front *f);                   /* NULL when the mode is OFF (for tests) */
agx_gen1 *agx_front_gen1(agx_front *f);                 /* for tests */
agx_gen *agx_front_gen(agx_front *f);                  /* for tests */

/* ---- shaders ---- */
typedef struct agx_front_shader {
    agx_shader_stage stage;
    agx_shader_info info;
    uint8_t *code;                 /* copy of the bytes, malloc'ed */
    size_t size;
    uint64_t key;                  /* agx_shader_key of the bytes the runtime handed over (also when code was converted) */
    uint8_t out_mask[16];          /* converted tokenised shader: component mask of each output register from the DDI signature (vertex key, agx_rtc_vs_key_ex) */
    int converted;                 /* 1: code is the DXIL dxilconv made of an SM4/SM5 DXBC shader */
    uint8_t nclip, ncull;          /* GEOMISC (CLIPCULLU): components of SV_ClipDistance / SV_CullDistance in the DDI output signature */
    uint32_t ptvs_layer, ptvs_hw;  /* LAYERED4: passthrough VS: the record cell of SV_RenderTargetArrayIndex in bits 0..7 of ptvs_layer (0 = none; PS key: location cell - 1, flat) and 1 = it is also the hardware layer (GSLAYERHW); GSPOINT GSPRIMID: bits 8..15 = the record cell of the GS's SV_PrimitiveID (0 = none) */
    uint32_t ptvs_nout;            /* GG6G2: 1..8 = the passthrough vertex program of the prerast final draw over records of that many cells (code = agx_rtc_gsk_bytes, no DXIL) */
    uint8_t vpidx;                 /* GEO4 (VPARRAY): the passthrough vertex object of a prerast final draw whose GS records carry SV_ViewportArrayIndex in their last cell (clip_key() puts it into the vertex and pixel keys) */
} agx_front_shader;
int agx_front_test_keep_shaders(const agx_front_shader *vs, const agx_front_shader *ps, agx_front_shader *vo, agx_front_shader *po);   /* for tests: the shader keeping of a compiled pipeline */

/* bytes: what the runtime handed over; len: their length, or 0 = the runtime gave no length, read as much as the object itself declares (DXBC / DXIL).
 * Returns AGX_FRONT_OK, AGX_FRONT_E_BYTES, AGX_FRONT_E_NOMEM or AGX_FRONT_E_SHADER_UNKNOWN (after one log line naming the hash). */
int agx_front_shader_create(agx_front *f, agx_shader_stage stage, const void *bytes, size_t len, agx_front_shader *out);
/* The same with the signatures of the D3D12 DDI (D3D12DDIARG_STAGE_IO_SIGNATURES): a tokenised SM5 program is converted to DXIL with them (agxumd_dxbc.h); sigs may be NULL for everything else. */
int agx_front_shader_create_sig(agx_front *f, agx_shader_stage stage, const void *bytes, size_t len, const agx_dxbc_sigs *sigs, agx_front_shader *out);
void agx_front_shader_free(agx_front_shader *s);

/* ---- pipeline state ---- */
/* input_register / step_rate come after the four fields older callers set */
typedef struct agx_front_elem { uint32_t slot, offset, format, per_instance, input_register, step_rate; } agx_front_elem;

typedef struct agx_front_pso_desc {
    uint32_t id;                   /* nonzero */
    uint32_t num_rt;
    uint32_t rtv_format;           /* DXGI value of RTV 0 (used when rtv_formats[0] is 0) */
    int topology_is_triangle;
    int have_layout;
    uint32_t nelem;
    const agx_front_elem *elem;
    /* the rest of the pipeline description, all zero for callers that predate it */
    uint32_t topology_type;        /* D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE */
    uint32_t rtv_formats[AGX_SCENE_MAX_RT];
    uint32_t typed_fmt[24];        /* PSTBUF: typed buffer formats of the pixel UAV views, u<n> = 16 + n (agx_rtc_key.typed_fmt); all zero = the old key */
    uint32_t dsv_format;
    uint32_t sample_mask, sample_count;
    const agx_pso_state *state;    /* NULL: no blend / depth / raster objects, the D3D12 defaults */
    /* front-internal (stride variants, 0 for the DDI): compile the general vertex mode for this vertex-buffer stride; the application pipeline the variant belongs to */
    uint32_t vb_stride, base_id;
    uint32_t vb_tuple, vb_strides[16];   /* GG4U2 V.2: compile the table-mode program for these slot strides (0 = the extent, 0xffffffff = stride 0) */
} agx_front_pso_desc;

/* Registers the pipeline: the whole description is kept (agx_front_pso_find, the scene) whatever it asks for.  What the template generator cannot draw (not one
 * RGBA8 target, not triangles, another vertex layout, depth / stencil test, blending, wireframe, culling, depth bias, alpha to coverage) is NOT refused here:
 * it is stated as a reason (agx_front_pso_v0_reason) and refused when a list that draws with the pipeline is executed.  Only pipelines the generator can
 * draw are registered with it.  Returns AGX_FRONT_OK, AGX_FRONT_E_ARG, AGX_FRONT_E_NOMEM, or AGX_FRONT_E_SHADER_UNKNOWN (the generator refused the shaders). */
/* 146: 1 when the pixel program of the pipeline samples a texture (or is unknown), 0 when it provably does not */
int agx_front_pso_ps_samples(const agx_front *f, uint32_t id);
/* PSUAV (AGX_GG_PSUAV): the pixel program's UAV buffers: u<reg[k]> is read / written through pixel buffer slot slot[k] (the pair U(2 slot)/8 = the pixel CBV cell b<slot - 2>); flags = agx3c_result.ps_uav
 * (bit 0 side effects, bit 1 early-test frame, bit 2 late depth frame).  Returns the number of UAVs (0: none, or no such pipeline) */
uint32_t agx_front_pso_ps_imgf(const agx_front *f, uint32_t id);       /* G7IMPLB2: AGX3_PSF_* of the pipeline's RW textures (0 without AGX_GG_PSUAVF) */
int agx_front_pso_ps_roimgs(const agx_front *f, uint32_t id, uint8_t ureg[8], uint8_t treg[8]);   /* PSIMGRO: the pipeline's read-only RW textures (u register -> the pixel texture register t it compiled as), their count; 0 = none */
int agx_front_pso_ps_bufsz(const agx_front *f, uint32_t id, uint32_t *cell, uint8_t key[4]);   /* PSBUFSZ: the pixel CBV cell b<cell> of the size table and the keys of its entries (t<n> = n, u<n> = 16 + n), their count; 0 = none */
int agx_front_pso_ps_imgs(const agx_front *f, uint32_t id, uint8_t reg[8]);   /* CAPIMPL5: the pipeline's pixel RW textures (u register of element k), their count; 0 = none */
int agx_front_pso_ps_uavs(const agx_front *f, uint32_t id, uint8_t reg[8], uint8_t slot[8], uint32_t *flags);
/* BINDLIM: 1 and the pixel program's dense texture / sampler map (element k = register tex_reg[k] / smp_reg[k]) when the pipeline was compiled with AGX_GG_BINDLIM; 0 = element = register */
int agx_front_pso_ps_texmap(const agx_front *f, uint32_t id, uint8_t tex_reg[128], uint32_t *ntex, uint8_t smp_reg[16], uint32_t *nsmp);
/* CAPIMPL2: the vertex program's dense texture / sampler map (0 = the vertex program does not sample) */
int agx_front_pso_vs_texmap(const agx_front *f, uint32_t id, uint8_t tex_reg[128], uint32_t *ntex, uint8_t smp_reg[16], uint32_t *nsmp);
void agx_front_pso_force_ps_samples(agx_front *f, uint32_t id, int samples);   /* for tests, id 0 = every pipeline: the host fakes have no compiler to tell */
int agx_front_pso_create(agx_front *f, const agx_front_pso_desc *d, const agx_front_shader *vs, const agx_front_shader *ps);
int agx_front_blendhang_refuses_class(const agx_front_pso_desc *d, int cls);   /* BLENDHANG: 1 = the class (2, 12, 13, 14, 18: the depth ones) is not derived for an sRGB-RTV pipeline whose program reads the tile */
/* the state of a pipeline created without blend / depth-stencil / rasterizer objects: the D3D12 defaults of the public documentation, have_* = 0 */
void agx_front_default_state(agx_pso_state *st);
void agx_front_pso_destroy(agx_front *f, uint32_t id);
const agx_scene_pipeline *agx_front_pso_find(const agx_front *f, uint32_t id);
/* "" when generator v0 can draw with the pipeline, else the reason; NULL for an unknown id */
const char *agx_front_pso_v0_reason(const agx_front *f, uint32_t id);

/* ---- resources ---- */
/* The layout of a texture the application made and the bytes it needs.  A 64x64 RGBA8 render target is the one compressed target the template knows (data
 * plane + tag plane, 0x8000 bytes); every other texture keeps the linear size and layout (AGX UNRESOLVED(compressed-extent) of agx_submit_abi.h: the tag plane
 * rule of other sizes). */
void agx_front_texture_layout(uint32_t width, uint32_t height, int render_target, uint64_t linear_bytes, uint32_t *layout, uint64_t *bytes);
void agx_front_texture_layout_ex(uint32_t width, uint32_t height, uint32_t dxgi_format, int render_target, uint64_t linear_bytes, uint32_t *layout, uint64_t *bytes);

/* CPU visible allocations the generator may read vertex data from (a heap's allocation, whole) */
int agx_front_heap_register(agx_front *f, const agx_kmt_alloc *a);
void agx_front_heap_unregister(agx_front *f, uint64_t handle);

/* ---- M2 additions ---- */
/* Memory registry: every allocation whose CPU view the front may need (render targets for the readback decode, readback buffers).  The front finds the allocation by the GPU VA a
 * command refers to.  The allocation must be CPU visible; the front locks / unlocks it around a copy when its cpu pointer is NULL. */
int agx_front_mem_register(agx_front *f, const agx_kmt_alloc *a);
void agx_front_mem_unregister(agx_front *f, uint64_t handle);
/* "Implicit vertex data": a vertex shader (by key) whose program record reads its vertices from a vertex buffer the application does not have (the M2 shaders take positions from
 * SV_VertexID; the proven program pack's vertex program fetches them).  The front keeps one internal CPU visible vertex buffer holding `data`; a pipeline with this vertex shader and no
 * input layout gets the template layout (position float4 @0, colour float4 @16, uv float2 @32, stride `stride`), and a draw recorded with it while no vertex buffer is bound in slot 0
 * gets the internal buffer bound (recorded in the IR like any SetVertexBuffers).  0, or an AGX_FRONT_E_*. */
int agx_front_add_implicit_vb(agx_front *f, uint64_t vs_key, const void *data, uint32_t bytes, uint32_t stride);
/* the driver's pre-fill of a new compressed RGBA8 render target: data plane zero, tag plane raw (0x7f, hardware fact).  Locks / unlocks the allocation. */
void agx_front_prefill_target(agx_front *f, const agx_kmt_alloc *a, uint32_t width, uint32_t height);
/* A depth-stencil resource of the generator's class (agx-depth): depth32_float only (DXGI 40), any size 1..16384, one mip / slice, one sample.  Returns 0 and the allocation of the size rule
 * (agx_gen1_depth_size: the plane of a 4-byte colour target, data + tag rounded up to 0x4000) in *bytes and the VA the layout puts the plane at (agx_gen1_depth_va: behind the allocation of a
 * 4-byte colour target of the same size) in *va; -1 and *why for everything else (D16, D24S8, D32S8X24, typeless, MSAA, mips: not built, refused with the reason, never approximated). */
int agx_front_depth_layout(uint32_t width, uint32_t height, uint32_t dxgi_format, uint32_t samples, uint32_t mips, uint64_t *bytes, uint64_t *va, const char **why);
void agx_front_prefill_target_ex(agx_front *f, const agx_kmt_alloc *a, uint32_t width, uint32_t height, uint32_t dxgi_format);
/* swap2: the pre-fill of a compressed target as AGX_PREFILL_PACK for the KMD (a GPU-only target the UMD cannot lock); 0 = none */
uint64_t agx_front_prefill_desc(uint32_t width, uint32_t height, uint32_t dxgi_format, uint64_t alloc_bytes);
/* number of CopyTextureRegion uploads (buffer -> texture) executed on the CPU so far */
uint32_t agx_front_uploads_done(const agx_front *f);
/* number of CopyTextureRegion readbacks executed on the CPU so far / the last failure text ("" = none) */
uint32_t agx_front_readbacks_done(const agx_front *f);
/* PERF.md section 8: render jobs sent with AGX_SUBMIT_FLAGS_INVAL_DEFER (RenderDefer) / AGX_SUBMIT_FLAGS_CODE_SAME (CodeSame) */
uint32_t agx_front_defer_jobs(const agx_front *f);
/* PERF.md section 13 (UMD switch Busy bit 1): render lists built while the previous submission was still on the GPU (the wait moved to the placement) */
uint32_t agx_front_deep_jobs(const agx_front *f);
uint32_t agx_front_code_same_jobs(const agx_front *f);
/* CopyResource / CopyBufferRegion / texture-to-texture CopyTextureRegion done on the CPU, ResolveQueryData done */
uint32_t agx_front_copies_done(const agx_front *f);
uint32_t agx_front_blit_copies(const agx_front *f);   /* DWMCOPY.md: texture copies recorded as a render pass */
uint32_t agx_front_queries_done(const agx_front *f);

/* ---- command list ---- */
typedef void (*agx_flist_error_fn)(void *user, int agx_front_err);

typedef struct agx_flist {
    agx_cl cl;
    agx_front *front;
    agx_flist_error_fn on_error;
    void *err_user;
    int refused;                   /* sticky: something the template cannot express was recorded; the list is not submitted */
    uint32_t refusals;
    /* compute state (COMPUTE.md): the compute root signature in force, its arguments, the compute pipeline */
    int cd_have_sig;  uint32_t cd_sig_id;  agx_cd_sig cd_sig;
    agx_cd_args cd_args;
    uint32_t cd_pso;
    uint32_t zero_draws;           /* D.24: draws with a zero count dropped by the recorder (a D3D12 no-op) */
    uint32_t cpu_done_upto;        /* INTEGRATION.md 102: transient during agx_front_execute: the CPU ops (UAV clears, immediate writes) below this op index already ran in list order */
    int soft_errors;               /* GG1 item 8: set by the native D3D11 immediate context: a failure inside agx_front_execute is logged and counted, never reported as device removal (LINES.md's reason is D3D11On12's un-Resettable list: it does not apply here) */
    uint32_t skipped_draws;        /* D.17: draws recorded with a pipeline that cannot draw (pipeline id 0: the DDI accepted it as an object after a refused compile / derivation); skipped, the list stays valid */
} agx_flist;

void agx_flist_init(agx_flist *l, agx_front *f, agx_flist_error_fn on_error, void *err_user);
void agx_flist_reset(agx_flist *l);
void agx_flist_free(agx_flist *l);
int agx_flist_close(agx_flist *l);                       /* 0, or -1 (the error callback ran) */

void agx_flist_set_root_signature(agx_flist *l, uint32_t id);
void agx_flist_set_pipeline(agx_flist *l, uint32_t pso_id);
void agx_flist_set_viewports(agx_flist *l, uint32_t count, const agx_viewport *first);
void agx_flist_set_scissors(agx_flist *l, uint32_t count, const agx_rect *first);
/* topology: AGX_TOPO_TRIANGLELIST / AGX_TOPO_TRIANGLESTRIP, anything else (pass -1) is refused */
void agx_flist_set_topology(agx_flist *l, int topology);
/* the views [start, start + num): slots 0..15 */
void agx_flist_set_vertex_buffers(agx_flist *l, uint32_t start, uint32_t num, const agx_vertex_buffer *views);
/* IASetIndexBuffer: dxgi_format must be R16_UINT (57) or R32_UINT (42), anything else is refused */
void agx_flist_set_index_buffer(agx_flist *l, uint64_t gpu_va, uint32_t size_bytes, uint32_t dxgi_format);
/* targets: num resolved colour targets (up to 8; the caller failed with INVALIDARG when one did not resolve), dsv: the resolved depth target or NULL */
void agx_flist_set_render_targets(agx_flist *l, uint32_t num, const agx_target *targets, const agx_target *dsv);
void agx_flist_clear_rtv(agx_flist *l, const agx_target *t, const float rgba[4], uint32_t num_rects);
void agx_flist_clear_dsv(agx_flist *l, const agx_target *t, uint32_t clear_flags, float depth, uint32_t stencil, uint32_t num_rects);
void agx_flist_draw(agx_flist *l, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex, uint32_t first_instance);
void agx_flist_draw_indexed(agx_flist *l, uint32_t index_count, uint32_t instance_count, uint32_t first_index, int32_t base_vertex, uint32_t first_instance);
/* SetGraphicsRootDescriptorTable, decoded by the DDI wrapper: the SRV / the sampler the table's first descriptor holds */
void agx_flist_set_srv(agx_flist *l, uint32_t root_param, const agx_srv *srv);
void agx_flist_set_sampler(agx_flist *l, uint32_t root_param, const agx_sampler_desc *smp);
void agx_flist_set_srv_reg(agx_flist *l, uint32_t root_param, uint32_t reg, const agx_srv *srv);
void agx_flist_set_vs_srv(agx_flist *l, uint32_t k, const agx_srv *srv);                                    /* CAPIMPL2: vertex element k (agx_cl_set_vs_srv) */
void agx_flist_set_vs_sampler(agx_flist *l, uint32_t k, const agx_sampler_desc *smp);              /* t<reg> / s<reg> (agx_cl_set_srv_reg) */
void agx_flist_set_sampler_reg(agx_flist *l, uint32_t root_param, uint32_t reg, const agx_sampler_desc *smp);
/* SetGraphicsRootConstantBufferView / a CBV descriptor of a table: slot = the b register (0..2) the DDI resolved from the root signature */
#define AGX_FRONT_SRV_BUF_MAX (16u << 20)      /* bytes of a root SRV buffer the generator copies behind a pulling vertex shader */
void agx_flist_set_srv_buf(agx_flist *l, uint32_t reg, uint64_t gpu_va);     /* root SRV t<reg> (graphics): the vertex stage's pulled buffer */
void agx_flist_set_cbv(agx_flist *l, uint32_t slot, uint64_t gpu_va, uint32_t size_bytes);
void agx_flist_set_psimg(agx_flist *l, const agx_psimg *t);                                             /* CAPIMPL5: a pixel RW texture element (agx_cl_set_psimg) */
void agx_flist_set_blend_factor(agx_flist *l, const float f[4]);       /* OMSetBlendFactor */
void agx_flist_set_occl(agx_flist *l, uint32_t slot1, uint64_t va);     /* G7IMPLA2: the occlusion slot (+ 1) of the draws that follow, 0 = none */
void agx_flist_set_stencil_ref(agx_flist *l, uint32_t ref);             /* OMSetStencilRef (CAPTURE-G-GEN 9) */
/* SetGraphicsRoot32BitConstant(s) of a root parameter the layout serves as constants of b<slot>: values dest_off .. dest_off + n - 1 */
void agx_flist_set_root_consts(agx_flist *l, uint32_t slot, uint32_t dest_off, uint32_t n, const uint32_t *data);
/* the upload path of a texture: CopyTextureRegion from a buffer footprint into a texture, CopyBufferRegion */
void agx_flist_copy_texture(agx_flist *l, const agx_copy_texture *c);
void agx_flist_copy_buffer(agx_flist *l, const agx_copy_buffer *c);
void agx_flist_copy_readback(agx_flist *l, const agx_copy_readback *c);
void agx_flist_copy_resource(agx_flist *l, const agx_copy_resource *c);
/* D3D11 UMD (D3D11-UMD-NOTES.md, new entry points, prototypes only until T1 / T2 / T4 add the bodies): */
/* N1.6: run what run_upload runs for one agx_copy_texture, now, outside agx_front_execute.  The caller guarantees the destination is idle.  0 = done, -1 = per-list state is involved: record the copy op instead */
int  agx_front_upload_now(agx_front *f, const agx_copy_texture *c);
int  agx_front_nocomp_set(agx_front *f, uint32_t resource_id, int on);   /* TYPELESS2: mark / unmark a resource id as a plain (never compressed) render-target allocation; -1 = no memory */
int  agx_front_nocomp_get(const agx_front *f, uint32_t resource_id);
int  agx_front_make_plain(agx_front *f, uint64_t va, uint32_t rid, uint32_t w, uint32_t h, uint32_t dxgi);   /* UPLOADPLAIN */
/* UPFAST test hook: the plain upload encoder of run_upload_compressed (rt_put with the bit set), for a plain surface `s` (agx_fbc_layout compressed = 0): 0 = encoded into base */
struct agx_fbc_surf;
int  agx_front_plain_put_test(const struct agx_fbc_surf *s, const uint8_t *img, size_t n, uint8_t *base);
/* N2.2: the predicates agx_front_execute / blit_copy use: 1 = the copy runs AFTER all passes of its list (compressed or LinearRT source), 0 = before them */
int  agx_front_copy_is_post(const agx_copy_resource *c);
/* N2.4: 1 = agx_flist_copy_resource records this copy as a blit render pass (blit_copy accepts it; a GPU op), 0 = a CPU copy.  Non-const: it may create the blit pipeline */
int  agx_front_copy_is_blit(agx_front *f, const agx_copy_resource *c);
/* N3.5: a sampled copy pass, src rect -> dst rect, point or linear filter, any blit format pair (the sampler converts to float, the PBE writes dst's format).  0 = recorded, -1 = refused */
int  agx_flist_blit(agx_flist *l, const agx_srv *src, const agx_rect *src_rect, const agx_target *dst, const agx_rect *dst_rect, int linear);
int  agx_flist_video_blit(agx_flist *l, const agx_srv *ysrv, const agx_srv *csrv, const agx_target *dst, const agx_rect *target, uint64_t cbv0_va, uint32_t cbv0_size, uint64_t cbv1_va, uint32_t cbv1_size);   /* VIDGPU: the NV12 -> RGB video pass */
void agx_front_video_pso_test_set(agx_front *f, uint32_t dxgi, uint32_t id);   /* host tests: name the video pipeline of a format without compiling it */
void agx_front_blit_pso_test_set(agx_front *f, uint32_t dxgi, uint32_t id);   /* host tests: name the copy pipeline of a format without compiling it */
void agx_flist_query_resolve(agx_flist *l, const agx_query_resolve *q);
void agx_flist_query_stamp(agx_flist *l, uint64_t *slot);       /* EndQuery(TIMESTAMP) */
void agx_front_fill_stamps(const agx_flist *l, uint64_t t0, uint64_t t1);   /* what agx_front_execute does with the stamps of a closed list: stamps before any pass / dispatch = t0, after = t1 (exported for the host tests) */
void agx_flist_barrier(agx_flist *l, uint32_t resource_id, uint32_t before, uint32_t after);
/* INTEGRATION.md 102 (D3D11-PATH D.23): ClearUnorderedAccessView* / WriteBufferImmediate as CPU work at execution, ExecuteIndirect read on the CPU at execution */
void agx_flist_uav_clear(agx_flist *l, const agx_uav_clear *c);
void agx_flist_write_imm(agx_flist *l, const agx_write_imm *w);
void agx_flist_draw_indirect(agx_flist *l, int indexed, uint32_t max, uint64_t args_va, uint32_t stride, uint64_t count_va);
void agx_flist_dispatch_indirect(agx_flist *l, uint32_t max, uint64_t args_va, uint32_t stride, uint64_t count_va);
/* the element bytes of a UAV clear: the view's DXGI format (0 / R32_TYPELESS with raw = one 32-bit word of u[0]); is_float picks v[] (FLOAT / UNORM / SNORM formats only).  0 and *bytes, or -1 with *why */
int agx_uav_clear_pack(uint32_t dxgi, int raw, int is_float, const uint32_t u[4], const float v[4], uint8_t out[16], uint32_t *bytes, const char **why);
/* UAV clears and immediate writes done so far, indirect commands resolved so far (draws + dispatches) */
uint32_t agx_front_cpu_ops_done(const agx_front *f);
uint32_t agx_front_indirect_done(const agx_front *f);
/* a refusal made by the DDI wrapper itself (a handle that did not resolve, ...) */
void agx_flist_fail(agx_flist *l, int agx_front_err, const char *what);

/* ---- compute (COMPUTE.md; agxumd_cdisp.h, agxumd_cfront.h) ---- */
/* The bytes of a compute shader (DXBC container or the runtime's bare DXIL program; len 0 = as much as the object declares): copied into *out (code, size, key), no cache lookup.  AGX_FRONT_OK, E_BYTES, E_NOMEM */
int agx_front_cshader_create(agx_front *f, const void *bytes, size_t len, agx_front_shader *out);
/* GG6G2: a geometry shader's code (tokens + signatures through dxilconv, or a container kept as it is): *out (code, size, key).  AGX_FRONT_OK, E_BYTES, E_NOMEM */
int agx_front_gshader_create(agx_front *f, const void *bytes, size_t len, const agx_dxbc_sigs *sigs, agx_front_shader *out);
agx_cfront *agx_front_cfront(agx_front *f);
/* PERF.md section 6 (AsyncSubmit): render submissions left in flight by ExecuteCommandLists, and the waits for them (at the next list or the front's end) */
void agx_front_async_counts(const agx_front *f, uint32_t *left, uint32_t *waits);
/* PERF.md section 7 (ComputeScope): compute submissions sent with a range table / without one while the switch was on (a part not known: the full phases) */
void agx_front_cscope_counts(const agx_front *f, uint32_t *tables, uint32_t *full);
/* CreateComputeShader + CreatePipelineState of a compute pipeline in one: compiles the DXIL (runtime compiler) and registers it under id.  0, or an AGX_FRONT_E_*; *why gets the reason. */
int agx_front_cpso_create(agx_front *f, uint32_t id, const void *dxil, size_t len, char *why, size_t whycap);
int agx_front_cpso_create_key(agx_front *f, uint32_t id, const void *dxil, size_t len, const struct agx_rtc_key *key, char *why, size_t whycap);   /* GG6S: a caller-built compile key (AGX_RTC_VSCS) */
int agx_front_cpso_create_t(agx_front *f, uint32_t id, const void *dxil, size_t len, const uint32_t *typed_fmt, char *why, size_t whycap);   /* GG5SPEC T.1: a variant for the typed buffer formats (24 entries) */
void agx_front_cpso_destroy(agx_front *f, uint32_t id);
/* SetComputeRootSignature: the layout of the signature id (the DDI built it with agx_cd_sig_build); the arguments of the previous signature are dropped */
void agx_flist_set_compute_root_signature(agx_flist *l, uint32_t id, const agx_cd_sig *sig);
void agx_flist_set_compute_pipeline(agx_flist *l, uint32_t pso_id);
/* the root arguments (a failure refuses the list through the error callback) */
void agx_flist_set_compute_root_consts(agx_flist *l, uint32_t param, uint32_t dest_off, uint32_t n, const uint32_t *data);
void agx_flist_set_compute_root_view(agx_flist *l, uint32_t param, uint64_t va, uint64_t size);
void agx_flist_set_compute_table(agx_flist *l, uint32_t param, const agx_cd_desc *d, uint32_t n);
/* Dispatch: resolves the kernel's slots against the arguments in force and records the dispatch (a dispatch of 0 groups records nothing) */
void agx_flist_dispatch(agx_flist *l, uint32_t x, uint32_t y, uint32_t z);

/* ---- scene ---- */
/* Serialises pass `pass` of the closed list into *out with the front's pipelines (agx_scene_build); 0 or -1 with a reason in why */
int agx_front_scene(const agx_front *f, const agx_flist *l, uint32_t pass, agx_scene *out, char *why, size_t whycap);

/* bytes per pixel of the 2D texture formats the resource code accepts (RGBA8 / BGRA8 / D32_FLOAT 4, D16_UNORM 2), 0 for any other */
uint32_t agx_front_format_bytes(uint32_t dxgi_format);
int agx_front_d16_rows(agx_front *f, uint32_t rid, uint64_t va, uint32_t w, uint32_t h, uint8_t *rows, int store);   /* D16COPY */
int agx_front_retwiddle_level0(agx_front *f, uint64_t va, uint32_t w, uint32_t h, uint32_t dxgi, uint32_t mips);   /* COPYFMT: re-twiddle level 0 from its linear rows after a CPU write (0 = ok / nothing to do) */
int agx_front_fmtall_codec(uint32_t dxgi, unsigned *fbc);   /* FMTALL: the agx_fbc storage derived from agx_fmt_hw; -1 = none / bit clear */
/* the framebuffer codec's (agx_fbc) storage format of a render-target format (readback, tag pre-fill); 0, or -1 when the DXGI format is no render-target format */
int agx_front_rt_fbc_format(uint32_t dxgi, unsigned *fbc);

/* ---- video (VIDEO.md step 2, agxumd_video.h) ---- */
/* One ProcessFrames on the CPU: waits for the device's submission in flight, reads the input (linear, NV12 planes, or a compressed target decoded), writes the output (linear, or a
 * compressed target decoded / changed / encoded).  0, or -1 with the reason in why. */
int agx_front_video_blit(agx_front *f, const agx_video_blit *b, char *why, size_t cap);
uint32_t agx_front_video_blits(const agx_front *f);

/* ---- ExecuteCommandLists ---- */
/* Builds the ABI v2 blob of every usable list (closed, no error, not refused, at least one pass) with the generator and submits it on ctx.  A list the generator
 * refuses is logged with the generator's reason, reported through ITS error callback and counted.  Returns the number of lists not submitted;
 * *last_fence gets the fence value of the last successful submission (untouched otherwise).
 * AGX UNRESOLVED(pass-memory-lifetime): the pass memory is freed when agx_kmt_completed_fence() has passed the submission's fence; the Windows kmt does not expose
 * that value yet (returns 0), so there a second submission is refused ("a pass is still placed"). */
uint32_t agx_front_execute(agx_front *f, agx_kmt_ctx *ctx, agx_flist *const *lists, uint32_t count, uint64_t *last_fence);
uint32_t agx_front_exec_refusals(const agx_front *f);
const char *agx_front_drop_why(const agx_front *f);      /* LEDGER1.md: the form the last dropped list of agx_front_execute failed on ("unnamed" when no site named one) */
uint32_t agx_front_skipped_depth_only(const agx_front *f);     /* GG1 item 8: depth-only clear passes dropped from lists */     /* LINES.md: lists failed inside agx_front_execute (AGX_FRONT_ERR_EXEC) */
void agx_front_listdraw_counts(const agx_front *f, uint32_t *draws, uint32_t *splits, uint32_t *passes);   /* GG3L: draws dropped / passes split / passes dropped by AGX_GG_LISTDRAW (device totals) */

#ifdef __cplusplus
}
#endif
#endif /* AGXUMD_FRONT_H */
