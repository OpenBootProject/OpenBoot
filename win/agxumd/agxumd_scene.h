// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_scene.h - the "scene": the state of ONE render pass as the front layer captured it, as a plain C struct.
 *
 * Built by agx_scene_build() (agxumd_scene.c) from the command-list IR of agxumd_cmd.h plus the pipelines the front registered.  The pass generator of the later
 * slices consumes it; the JSON dump for the Python parity gate is written over it later too (the writer waits until the agxgen side has fixed its scene format).
 * The struct mirrors what a D3D12 application sets, field for field; nothing here is derived, rounded or defaulted by the generator's limits - what generator v0
 * cannot draw is stated by agx_front_execute() as a refusal with a reason, not by leaving things out here.
 *
 * Formats are the numeric values of the public DXGI_FORMAT enum, enumerations (blend, comparison, cull, fill, filter, address) are the numeric values of the
 * public D3D12DDI enums of d3d12umddi.h; the named constants below are the ones the checks name.  Portable C, no Windows headers.
 */
#ifndef AGXUMD_SCENE_H
#define AGXUMD_SCENE_H

#include <stddef.h>
#include <stdint.h>
#include "agxumd_bind.h"
#include "agxumd_msaa.h"
#include "agxumd_rtview.h"

/* CAPIMPL5: a pixel RW texture: element k, a one-level 2-D texture (DXGI format, size, base VA, tag plane VA or 0 = uncompressed); layout of agx_gen1_psuav_tex */
#define AGX_CL_MAX_PSIMG 8u
typedef struct agx_psimg { uint32_t k, dxgi, width, height; uint64_t base_va, tag_va; } agx_psimg;

#ifdef __cplusplus
extern "C" {
#endif

/* DXGI_FORMAT values */
#define AGX_DXGI_UNKNOWN            0u
#define AGX_DXGI_R32G32B32A32_FLOAT 2u
#define AGX_DXGI_R32G32B32_FLOAT    6u
#define AGX_DXGI_R32G32_FLOAT       16u
#define AGX_DXGI_D32_FLOAT_S8X24    20u
#define AGX_DXGI_D32_FLOAT          40u
#define AGX_DXGI_R8G8B8A8_UNORM     28u
#define AGX_DXGI_R8G8B8A8_UNORM_SRGB 29u
#define AGX_DXGI_R8G8B8A8_SNORM     31u
#define AGX_DXGI_R8G8_UNORM         49u
#define AGX_DXGI_R8_UNORM           61u
#define AGX_DXGI_A8_UNORM           65u   /* round 21a: r8 storage, alpha only */
#define AGX_DXGI_D24_UNORM_S8_UINT  45u
#define AGX_DXGI_D16_UNORM          55u
#define AGX_DXGI_B8G8R8A8_UNORM     87u
#define AGX_DXGI_R16G16B16A16_FLOAT 10u
#define AGX_DXGI_R10G10B10A2_UNORM  24u
#define AGX_DXGI_R32_UINT           42u
#define AGX_DXGI_R32_FLOAT          41u
#define AGX_DXGI_R16G16_FLOAT       34u
#define AGX_DXGI_R16_FLOAT          54u
#define AGX_DXGI_BC1_UNORM          71u
#define AGX_DXGI_BC3_UNORM          77u
#define AGX_DXGI_BC4_UNORM          80u
#define AGX_DXGI_BC5_UNORM          83u
#define AGX_DXGI_B8G8R8X8_UNORM     88u
#define AGX_DXGI_B8G8R8A8_UNORM_SRGB 91u
#define AGX_DXGI_BC6H_UF16          95u
#define AGX_DXGI_BC7_UNORM          98u

#define AGX_SCENE_MAX_RT     8u
#define AGX_SCENE_MAX_VB     16u        /* vertex buffer slots */
#define AGX_SCENE_MAX_ELEMS  32u        /* input layout elements */
#define AGX_SCENE_MAX_PIPES  128u       /* distinct pipelines in one pass (D.24: was 8; DWM's composition passes change the pipeline per quad) */
/* P-3: 10240 draws in one pass (gpubench many_draws_10k issues 10000).  The macOS captures have at most 64 per pass (g_e_multidraw 4, r2_t_2draw 2): the control stream has no draw count, each draw is an
 * index-list block, so the cap is the generator's memory, not a format limit.  draws[] is the LAST member and agx_scene_build clears only what it uses (the scene is ~1 KiB per draw: malloc it). */
#define AGX_SCENE_MAX_DRAWS  10240u

/* index buffer formats (agx_index_buffer.format) */
#define AGX_INDEX_NONE 0u
#define AGX_INDEX_U16  1u
#define AGX_INDEX_U32  2u

/* load actions of a target in a pass */
#define AGX_SCENE_LOAD  0u
#define AGX_SCENE_CLEAR 1u

/* clear flags of ClearDepthStencilView (the D3D12 values) */
#define AGX_CLEAR_DEPTH   1u
#define AGX_CLEAR_STENCIL 2u

typedef struct agx_scene_target {
    uint64_t gpu_va;
    uint64_t size_bytes;
    uint32_t width, height, pitch_bytes;
    uint32_t dxgi_format;
    uint32_t layout;               /* AGX_LAYOUT_* */
    uint32_t resource_id;
    uint32_t load_action;          /* AGX_SCENE_LOAD / AGX_SCENE_CLEAR */
    float clear_rgba[4];           /* meaningful with AGX_SCENE_CLEAR */
    uint32_t linrt;                /* DISPLAY.md 12.9 (LinearRT): 1 = a LINEAR render target the DDI made on purpose (rows of pitch_bytes, no tag plane): the generator stores it linear; 0 = the old rule */
    uint32_t nocomp;               /* TYPELESS2: see agx_target */
    agx_msaa ms;                   /* GG3SPEC M (AGX_GG_MSAA): see agx_target */
    agx_rtview rtv;                /* GG3SPEC R.1 (AGX_GG_RTVIEW): a view of one subresource of the allocation at gpu_va (width / height = the level's extent); rtv.on = 0: the whole target (package 182) */
} agx_scene_target;

typedef struct agx_scene_depth {
    uint32_t present;
    uint64_t gpu_va;
    uint64_t size_bytes;
    uint32_t width, height, pitch_bytes;
    uint32_t dxgi_format;
    uint32_t layout;
    uint32_t resource_id;
    uint32_t depth_load, stencil_load;   /* AGX_SCENE_LOAD / AGX_SCENE_CLEAR */
    float clear_depth;
    uint32_t clear_stencil;
    agx_zview zv;                  /* GG3SPEC Z.2 (AGX_GG_ZSHAPE): the DSV names one level / slice of the allocation at gpu_va (width / height = the level's extent); zv.on = 0: the whole plane (package 183) */
    uint32_t read_only;            /* G4A S3: agx_target.ro_depth of the DSV (a read-only depth view: Load, no store) */
    uint32_t samples;              /* MSDEPTH: 4 = the allocation is the stretched 4x plane (agx_front_depth_layout), 0 / 1 = a plain plane */
} agx_scene_depth;

typedef struct agx_scene_elem {
    uint32_t input_register;       /* the DDI gives the input register, not a semantic name (the name is in the shader's input signature) */
    uint32_t slot, offset, dxgi_format;
    uint32_t per_instance, step_rate;
} agx_scene_elem;

typedef struct agx_scene_blend_rt {
    uint32_t enable, logic_enable;
    uint32_t src, dst, op, src_alpha, dst_alpha, op_alpha;   /* D3D12DDI_BLEND / D3D12DDI_BLEND_OP values */
    uint32_t logic_op;
    uint32_t write_mask;                                     /* 4 bits */
} agx_scene_blend_rt;

/* The fixed-function state a pipeline carries (the DDI's blend / depth-stencil / rasterizer state objects).  have_* = 0: the pipeline was created without that
 * object and the D3D12 defaults of the public documentation apply; the fields are then the defaults, written out by the front. */
typedef struct agx_pso_state {
    uint32_t have_blend, have_depth, have_raster;
    /* depth-stencil */
    uint32_t depth_enable, depth_write, depth_func;          /* write: 0 / 1 (D3D12DDI_DEPTH_WRITE_MASK_ALL); func: D3D12DDI_COMPARISON_FUNC 1..8 */
    uint32_t stencil_enable, stencil_read_mask, stencil_write_mask;
    /* CAPTURE-G-GEN 9 (stencil): the two faces of D3D12DDI_DEPTH_STENCILOP_DESC: func = D3D12DDI_COMPARISON_FUNC 1..8, the ops D3D12DDI_STENCIL_OP 1..8 (the defaults: ALWAYS, KEEP) */
    struct agx_stencil_face { uint32_t func, fail_op, depth_fail_op, pass_op; } stencil_front, stencil_back;
    /* blend */
    uint32_t alpha_to_coverage, independent_blend;
    agx_scene_blend_rt blend[AGX_SCENE_MAX_RT];
    /* rasterizer */
    uint32_t fill_mode;                                      /* 2 wireframe, 3 solid */
    uint32_t cull_mode;                                      /* 1 none, 2 front, 3 back */
    uint32_t front_ccw;
    int32_t depth_bias;
    float depth_bias_clamp, slope_scaled_depth_bias;
    uint32_t depth_clip_enable, scissor_enable, multisample_enable;
} agx_pso_state;

/* GG4U2 V.2 (AGX_GG_VSLOTS): the slot table of a table-mode vertex program: n used slots in slot order, slot[i] = the D3D11 slot of entry i, stride[i] = the compiled stride, step[i] = 0 per vertex, else 1 + step rate
 * (1 = constant element); req[s] = the stride tuple the program was compiled for (0 = the extent of the elements, 0xffffffff = bound with stride 0): the variant key of agxumd_front.c stride_variant */
typedef struct agx_scene_vtab { uint32_t n, slot[16], stride[16], step[16], req[16]; } agx_scene_vtab;

typedef struct agx_scene_pipeline {
    uint32_t pso_id;
    uint64_t vs_key, ps_key;       /* agx_shader_key of the shader bytes */
    uint32_t vs_srv;               /* 1 + the t register of the buffer the compiled vertex shader pulls its vertices from (agx3_binding.h vertex-stage SRV, U0/8); 0 = none */
    uint32_t vs_no_fetch;          /* the compiled vertex shader reads no vertex attribute (SV_VertexID only, or it pulls from an SRV): the vertex buffers bound at the draw are not its input */
    uint32_t vs_stride;            /* compiled vertex stride of the general vertex mode (VARYINGS.md); 0 = the template's 48 */
    uint32_t vs_stride1, vs_inst1; /* P9HANG round 23: the compiled program fetches from vertex buffer slot 1 with this stride (0 = it does not), per instance (1) or per vertex; its VA is the U6/8 cell */
    agx_scene_vtab vt;             /* GG4U2: n = 0 unless the vertex program reads its attributes through a slot table (U0/8 = the table, see agx_scene_draw.vtab) */
    uint32_t topology_type;        /* D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE as the DDI gave it (0 undefined, 1 point, 2 line, 3 triangle, 4 patch) */
    uint32_t num_rt;
    uint32_t rtv_format[AGX_SCENE_MAX_RT];
    uint32_t dsv_format;
    uint32_t sample_mask, sample_count;
    uint32_t nelem;
    agx_scene_elem elem[AGX_SCENE_MAX_ELEMS];
    agx_pso_state state;
} agx_scene_pipeline;

typedef struct agx_scene_vb {
    uint64_t gpu_va;
    uint32_t size_bytes, stride_bytes;
} agx_scene_vb;

typedef struct agx_scene_ib {
    uint64_t gpu_va;
    uint32_t size_bytes;
    uint32_t format;               /* AGX_INDEX_U16 / AGX_INDEX_U32 */
} agx_scene_ib;

typedef struct agx_scene_viewport { float x, y, w, h, zmin, zmax; } agx_scene_viewport;
typedef struct agx_scene_rect { int32_t left, top, right, bottom; } agx_scene_rect;

#define AGX_SCENE_MAX_MIPS 16u
#define AGX_SCENE_MAX_VTEX 16u        /* the vertex-stage elements of a pass (CAPIMPL2): not raised by AGX_GG_HIRES */
#define AGX_SCENE_MAX_TEX  128u       /* capacity of the pixel t register arrays of one pass (agxumd_cmd.h AGX_CL_MAX_TEX; 16 are served without AGX_GG_HIRES; S5B-W2: 128, masks of two words: tex_mask + tex_mask_hi) */
#define AGX_SCENE_MAX_SMP  64u        /* the s register arrays (agxumd_cmd.h AGX_CL_MAX_SMP) */

/* the last CopyTextureRegion recorded into one subresource (mip level of slice 0) of a texture before the pass */
typedef struct agx_scene_mip_upload {
    uint32_t present;
    uint64_t va;                   /* GPU VA of the first byte of the source footprint */
    uint32_t row_pitch, width, height, format;
} agx_scene_mip_upload;

/* One texture the pass samples: the view and the allocation behind it, and where its bytes came from when the same list copied them in from an upload heap */
typedef struct agx_scene_texture {
    uint32_t resource_id;
    uint64_t gpu_va;               /* the allocation of the texture */
    uint64_t size_bytes;
    uint32_t width, height, pitch_bytes;
    uint32_t dxgi_format;          /* the resource's format */
    uint32_t view_format;          /* the view's format (UNKNOWN in the DDI = the resource's) */
    uint32_t layout;
    uint32_t mip_levels, most_detailed_mip;
    uint32_t swizzle;              /* Shader4ComponentMapping as the DDI gave it */
    uint32_t upload;               /* 1: a CopyTextureRegion into this texture was recorded earlier in the list */
    uint64_t upload_va;            /* GPU VA of the first byte read from the source buffer */
    uint32_t upload_row_pitch, upload_width, upload_height;   /* the source footprint */
    uint32_t upload_format;
    agx_scene_mip_upload mip_up[AGX_SCENE_MAX_MIPS];   /* by subresource index (mip level of array slice 0): every level the application uploaded */
    uint32_t res_mips;             /* mip levels of the resource's own allocation (linear chain): a level no CopyTextureRegion of the list uploaded whole is read from there */
    uint32_t layers;               /* section 16: > 1 = a 2-D array texture of that many slices (one level, linear slices in the texture's own allocation) */
    uint32_t linrt;                /* DISPLAY.md 12.9: a linear render target (rows of pitch_bytes) sampled where it is, like a compressed rendered target */
    uint32_t nocomp;               /* TYPELESS2: the rendered target sampled in place is plain twiddled */
    uint32_t view_shift;           /* INTEGRATION.md 100: the view starts at a later level / slice: gpu_va, sizes, pitch, mip_up and res_mips are rebased onto it (no in-place twiddled form) */
    uint32_t null_view;            /* INTEGRATION.md 100: a view the DDI could not build: the generator samples a 1x1 texture of zeros (layers 2 when is_array) */
    uint32_t is_array;
    uint32_t desc_valid;           /* GG2C3: desc[] is the texture state to use as it is (a GPU-tiled texture sampled in place); no format row, no rebase, no upload */
    uint8_t  desc[32];
} agx_scene_texture;

typedef struct agx_scene_sampler {
    uint32_t filter, addr_u, addr_v, addr_w;     /* D3D12DDI_FILTER, D3D12DDI_TEXTURE_ADDRESS_MODE */
    float mip_lod_bias;
    uint32_t max_anisotropy, compare_func;
    float border[4];
    float min_lod, max_lod;
} agx_scene_sampler;

/* D.25: one set of pixel t / s registers in force at a draw (the general pixel texture path indexes the arrays by register).  Set 0 is agx_scene.ps_tex / ps_smp (draw 0's), sets 1.. are
 * agx_scene.ps_xsets[k - 1]; agx_scene_draw.ps_set names the draw's */
typedef struct agx_scene_psset {
    uint64_t tex_mask, smp_mask;
    uint64_t tex_mask_hi;          /* t64..t127 (S5B-W2) */
    agx_scene_texture tex[AGX_SCENE_MAX_TEX];
    agx_scene_sampler smp[AGX_SCENE_MAX_SMP];
} agx_scene_psset;
#define AGX_SCENE_MAX_PSSETS 32u      /* distinct register sets of one pass (DWM: a handful); a pass with more sets is refused by the generator (ps_sets_over) */

typedef struct agx_scene_draw {
    uint32_t indexed;
    uint32_t topology;             /* AGX_TOPO_* of agxumd_cmd.h */
    uint32_t count;                /* vertex count, or index count when indexed */
    uint32_t instance_count;
    uint32_t first;                /* first vertex, or first index (StartIndexLocation) when indexed */
    int32_t base_vertex;           /* indexed only */
    uint32_t first_instance;
    uint32_t pipeline;             /* index into agx_scene.pipes, or 0xffffffff when no pipeline was set */
    uint32_t vb_mask;              /* bit i: vb[i] was set */
    uint32_t vtab_n;               /* GG4U2 V.2: a table-mode pipeline: the n slot pointers of the draw (0 = a slot the pipeline reads has no buffer; the generator refuses the draw); U0/8 is the VA of the placed table */
    uint64_t vtab[16];
    agx_scene_vb vb[AGX_SCENE_MAX_VB];
    agx_scene_ib ib;               /* format AGX_INDEX_NONE when none was set */
    uint32_t has_viewport, has_scissor;
    agx_scene_viewport viewport;
    agx_scene_rect scissor;
    uint32_t vis;                  /* GG4U2 Q.2: the draw is inside an active occlusion query (counting mode, query_index 0 of the pass slot) */
    uint32_t vis_slot;             /* G7IMPLA2 (QUERYSTAT, G7DECA 6): the 8-byte slot of the pass's visibility buffer the draw counts into (FragmentControl occlusion.query_index); 0 without QUERYSTAT */
    uint32_t nvp, nsc;             /* GG4U2 P.2: the viewports / scissors of RSSetViewports / RSSetScissorRects (index 0 = viewport / scissor above; 0 = none, 1 = only that one) */
    agx_scene_viewport vp[16];
    agx_scene_rect sc[16];
    uint32_t has_texture, has_sampler;
    agx_scene_texture texture;
    agx_scene_sampler sampler;
    /* the vertex-stage uniform window of the binding contract (agxumd_bind.h): U0/8 = vb[0] VA, U8 first vertex (BaseVertexLocation when indexed), U9 base instance.  The CBV pairs (U2/8 ..
     * U6/8) are the VAs recorded by AGX_OP_SET_CBV (0 = unbound).  Written by agx_scene_build; generator v2 writes U2..U9 into the vertex uniform table of the pack when the vertex ESL block loads them. */
    uint32_t vs_uni[AGX_BIND_UNI_WORDS];
    /* root 32-bit constants bound to b<n> (the DDI resolved the root parameter to the register): rc_n[n] values rc_w[n][]; the CBV pair of that slot in vs_uni is 0, the generator places the values
     * in the constants pool and writes their address there */
    uint32_t rc_n[AGX_BIND_CBV_SLOTS];
    uint32_t rc_w[AGX_BIND_CBV_SLOTS][16];
    /* D.25: the set of pixel t / s registers in force at the draw (0 = draw 0's: agx_scene.ps_tex / ps_smp; k = agx_scene.ps_xsets[k - 1]) */
    uint32_t ps_set;
    /* the pixel-stage window of the contract (agxumd_bind.h): U4/8 = CBV b0, U6/8 = CBV b1; generator v2 writes U4..U7 into the fs_const ETAB record when the pixel ESL block loads them */
    uint32_t fs_uni[AGX_BIND_PS_UNI_WORDS];
    /* BINDLIM (AGX_GG_BINDLIM): the rest of the 32-word windows: vs_unix[i] = U(10 + i) (vertex b3..b13 = U10/8..U30/8), fs_unix[i] = U(8 + i) (pixel b2..b13 = U8/8..U30/8); 0 without the bit */
    uint32_t vs_unix[22];
    uint32_t fs_unix[24];
    /* OMSetBlendFactor in force at the draw (1, 1, 1, 1 = the runtime's default when the list never set one); only a blending pipeline that names BLEND_FACTOR reads it */
    uint32_t has_blend_factor;
    float blend_factor[4];
    /* OMSetStencilRef in force at the draw (0 = the runtime's default; CAPTURE-G-GEN 9) */
    uint32_t stencil_ref;
} agx_scene_draw;

typedef struct agx_scene {
    uint32_t pass_index;           /* the pass of the list this scene describes */
    uint64_t vis_va;               /* GG4U2 Q.2 (AGX_GG_OCCL): the 8-byte visibility slot of this pass (D0 +0x0 and user +0x6c0); 0 = the pass counts nothing.  Draws with `vis` set count into it (counting mode) */
    uint32_t num_rt;
    agx_scene_target rt[AGX_SCENE_MAX_RT];
    agx_scene_depth depth;
    uint32_t npipes;
    agx_scene_pipeline pipes[AGX_SCENE_MAX_PIPES];
    uint32_t ndraws;
    /* the pixel stage's t / s registers in force at draw 0 (a pixel program of the general texture path indexes the texture-state / sampler arrays by register: agx3c_result.ps_gentex,
     * CAPTURE-G-COMPILER.md 12.3); register 0 is also draws[].texture / sampler.  ps_varies = a later draw of the pass binds other views.
     * D.25: every distinct set of the pass is kept: set 0 here, sets 1 .. ps_nsets - 1 in ps_xsets, draws[].ps_set names a draw's (each launch gets its own D5 slot); ps_sets_over = the pass has
     * more than AGX_SCENE_MAX_PSSETS sets (the later draws name the last set: refused by the generator).  ps_nsets 0 = 1 (a scene written by hand) */
    uint64_t ps_tex_mask, ps_smp_mask;
    uint64_t ps_tex_mask_hi;       /* t64..t127 (S5B-W2) */
    uint32_t ps_varies;
    agx_scene_texture ps_tex[AGX_SCENE_MAX_TEX];
    agx_scene_sampler ps_smp[AGX_SCENE_MAX_SMP];
    uint32_t ps_nsets, ps_sets_over;
    /* CAPIMPL2 (AGX_GG_CAPIMPL): the vertex program's texture-state / sampler array elements in force at draw 0 (element k of the dense map, AGX_OP_SET_SRV / SAMPLER with reg AGX_CL_VS_REG | k);
     * vs_varies = a later draw of the pass binds other vertex elements (the generator refuses it: one D0 array set per pass) */
    uint64_t vs_tex_mask, vs_smp_mask;
    uint32_t vs_varies;
    agx_scene_texture vs_tex[AGX_SCENE_MAX_VTEX];
    agx_scene_sampler vs_smp[AGX_SCENE_MAX_VTEX];
    /* CAPIMPL5 (AGX_GG_PSUAV): the pixel RW textures in force at draw 0 (AGX_OP_SET_PSIMG, element k = bit k); ps_img_varies = a later draw binds other ones (gen1 refuses it: one D5 block) */
    uint32_t ps_img_mask, ps_img_varies;
    agx_psimg ps_img[AGX_CL_MAX_PSIMG];
    uint32_t fail_kind, fail_draw;       /* GG3L: set with a refusal of agx_scene_build: AGX_G1F_DRAW / AGX_G1F_SPLIT (0 = AGX_G1F_PASS) and the draw index (the draw the refusal names / the first draw over a limit) */
    agx_scene_psset ps_xsets[AGX_SCENE_MAX_PSSETS - 1];
    agx_scene_draw draws[AGX_SCENE_MAX_DRAWS];   /* last: only the first ndraws entries are written */
} agx_scene;

/* GG3L (spec L.1): what a refusal of the generator names.  PASS = the pass as a whole (or the reason is unknown); DRAW = one draw (agx_cl_drop_draw cures it); SPLIT = a count limit (agx_cl_split_pass at the draw cures it) */
#define AGX_G1F_PASS  0
#define AGX_G1F_DRAW  1
#define AGX_G1F_SPLIT 2

/* ---- the serialiser (agxumd_scene.c) ---- */
struct agx_cl;
typedef const agx_scene_pipeline *(*agx_pipe_lookup_fn)(void *user, uint32_t pso_id);

/* Serialises pass `pass_index` of the closed command list `cl` into *out (fully overwritten).  lookup resolves the pipeline ids of the IR to the pipelines the
 * front registered.  Returns 0, or -1 with a reason in why (a pass or draw index out of range, an unknown pipeline, more than AGX_SCENE_MAX_PIPES distinct
 * pipelines or AGX_SCENE_MAX_DRAWS draws in the pass). */
int agx_scene_build(const struct agx_cl *cl, uint32_t pass_index, agx_pipe_lookup_fn lookup, void *user, agx_scene *out, char *why, size_t whycap);

#ifdef __cplusplus
}
#endif
#endif /* AGXUMD_SCENE_H */
