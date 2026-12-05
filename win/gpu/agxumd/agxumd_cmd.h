// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_cmd.h - the recorded command list as a small IR, and the step that turns recorded render passes
 * into the kernel private-data blob (agx_submit_abi.h).  Portable C, no Windows headers.
 *
 * The D3D12 DDI recorder entry points (agxumd_ddi_list.c) translate their arguments into the plain
 * structures below and call agx_cl_*().  A "pass" is what the hardware renders in one TA + 3D job pair:
 *   - a clear that precedes the first draw of a target opens a pass with load_action CLEAR;
 *   - a draw with no open pass opens one with load_action LOAD;
 *   - a pass ends when the render target changes, when a clear of the same target follows a draw,
 *     when a resource barrier names the target (or "all resources", resource_id 0), and at close.
 * State (root signature, pipeline, viewport, scissor, topology, vertex buffers, index buffer, SRV, sampler) is remembered when set and
 * emitted into the pass, in that fixed order, right before the next draw that follows a change.
 * A pass keeps EVERY draw (AGX_OP_DRAW / AGX_OP_DRAW_INDEXED ops in order); agx_ir_pass.draw is only the last one, for the generator of the template triangle.
 * Several colour targets (up to 8) and a depth target can be bound; each carries its own load action and clear value in the pass (agx_pass_ex).
 */
#ifndef AGXUMD_CMD_H
#define AGXUMD_CMD_H

#include <stddef.h>
#include <stdint.h>
#include "agx_submit_abi.h"
#include "agxumd_scene.h"
#include "agxumd_gg.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct agx_viewport { float x, y, w, h, zmin, zmax; } agx_viewport;
typedef struct agx_rect { int32_t left, top, right, bottom; } agx_rect;

typedef struct agx_target {
    uint64_t gpu_va;           /* base of the render target in the context address space */
    uint64_t size_bytes;
    uint32_t width, height;
    uint32_t pitch_bytes;
    uint32_t format;           /* AGX_FMT_* */
    uint32_t resource_id;      /* identity for barriers; nonzero */
    uint32_t layout;           /* AGX_LAYOUT_*; 0 = linear (what the committed-resource code creates today) */
    uint32_t dxgi_format;      /* the resource's DXGI_FORMAT; 0 = not recorded (older callers) */
    uint32_t linrt;            /* DISPLAY.md 12.9 (LinearRT): a LINEAR render target the DDI made on purpose (agx_resource.linrt); layout stays AGX_LAYOUT_LINEAR */
    uint32_t nocomp;           /* TYPELESS2: a PixelFormatView-usage texture: stored plain twiddled, never compressed (no tag plane, marks clear); 0 with the bit clear */
    agx_msaa ms;               /* GG3SPEC M (AGX_GG_MSAA): samples > 1 = the allocation is the private multisample surface; ms.res_* = the folded resolve destination (agx_cl_msaa_resolve) */
    agx_zview zv;              /* GG3SPEC Z.2 (AGX_GG_ZSHAPE): a depth-stencil view of one level / slice (gpu_va = the allocation, width / height = the level's extent); zv.on = 0: the whole plane */
    agx_rtview rtv;            /* GG3SPEC R.1 (AGX_GG_RTVIEW): the subresource this target is a view of (gpu_va = the allocation, width / height = the level's extent); rtv.on = 0: no view */
    uint32_t fresh;            /* LOADZERO (AGX_GG_LOADZERO): the identity was never written / touched before this bind: the pass's Load of it is a Clear to 0 (set per bind by the D3D11 layer, not part of same_target) */
    uint32_t ro_depth;         /* G4A S3 (AGX_GG_DEPTHSRV): a read-only depth view of a D32 plane (D3D11_DSV_READ_ONLY_DEPTH): the pass loads the plane and does not store it; 0 with the bit clear */
} agx_target;

typedef struct agx_pipeline_ref {
    uint32_t pso_id;           /* identity (nonzero), stable for the life of the PSO */
    uint64_t vs_code_va;       /* GPU VA of the compiled vertex shader, 0 while the shader path is a stub */
    uint64_t ps_code_va;
} agx_pipeline_ref;

typedef struct agx_vertex_buffer {
    uint32_t slot;
    uint64_t gpu_va;
    uint32_t size_bytes;
    uint32_t stride_bytes;
} agx_vertex_buffer;

typedef struct agx_index_buffer_view {
    uint64_t gpu_va;
    uint32_t size_bytes;
    uint32_t format;           /* AGX_INDEX_U16 / AGX_INDEX_U32 */
} agx_index_buffer_view;

/* a shader resource view of a 2D texture, as read from the descriptor when the root descriptor table is set */
typedef struct agx_srv {
    uint32_t resource_id;
    uint64_t gpu_va;
    uint64_t size_bytes;
    uint32_t width, height, pitch_bytes;
    uint32_t dxgi_format;      /* the resource's format */
    uint32_t view_format;
    uint32_t layout;
    uint32_t mip_levels, most_detailed_mip;
    uint32_t swizzle;          /* Shader4ComponentMapping */
    uint32_t layers;           /* section 16: slices of a Texture2DArray view (0 = a 2-D texture) */
    uint32_t res_mips;         /* mip levels the resource's own allocation holds as a linear chain (agx_gen1_mip_offset), 0 / 1 = level 0 only */
    uint32_t linrt;            /* DISPLAY.md 12.9: the resource is a linear render target (sampled in place, never CPU-swizzled) */
    uint32_t nocomp;           /* TYPELESS2: the resource is stored plain twiddled (agx_target.nocomp) */
    uint32_t first_slice;      /* INTEGRATION.md 100: the view's first array slice (most_detailed_mip: its first level); the scene rebases the texture onto them */
    uint32_t null_view;        /* INTEGRATION.md 100: a view CreateShaderResourceView could not build: sampled as a 1x1 texture of zeros (is_array: a Texture2DArray one) */
    uint32_t is_array;
    uint32_t desc_valid;       /* GG2C3 (AGX_GG_TEXGPU): desc[] is the finished 32-byte TexStateRead of a GPU-tiled texture (agx_texdesc_read); the other fields only name the resource */
    uint8_t  desc[32];
} agx_srv;

typedef agx_scene_sampler agx_sampler_desc;
#define AGX_CL_MAX_TEX 128u        /* capacity of the t register arrays of the pixel stage the IR records (agx_cl_set_srv_reg); G7IMPLB3: 64, S5B-W2 (high_resource_count, 100 SRVs): 128; the served count is agx_cl_tex_limit() */
#define AGX_CL_MAX_SMP 64u         /* capacity of the s register arrays (D3D11 has s0..s15; the masks are one word) */
#define AGX_CL_MAX_VTEX 16u        /* the vertex-stage elements (CAPIMPL2): not raised by AGX_GG_HIRES */
#define AGX_CL_LO_TEX 16u          /* the registers the blend path serves (the old array size) */
static inline uint32_t agx_cl_tex_limit(void) { return AGX_CL_MAX_TEX; }
static inline uint32_t agx_cl_smp_limit(void) { return AGX_CL_MAX_SMP; }
/* the t-register bitmaps are two words (registers 0..63, 64..127) */
#define AGX_TBIT_GET(a, r) (((a)[(r) >> 6] >> ((r) & 63u)) & 1ull)
#define AGX_TBIT_SET(a, r) ((a)[(r) >> 6] |= 1ull << ((r) & 63u))
#define AGX_TBIT_CLR(a, r) ((a)[(r) >> 6] &= ~(1ull << ((r) & 63u)))

/* CopyTextureRegion from a buffer (an upload heap) into a texture */
typedef struct agx_copy_texture {
    uint32_t dst_resource_id;
    uint32_t dst_subresource, dst_x, dst_y, dst_z;
    uint32_t dst_width, dst_height, dst_format;
    uint64_t src_va;           /* GPU VA of the first byte of the source footprint (buffer base + placement offset) */
    uint32_t src_resource_id;
    uint32_t src_format, src_width, src_height, src_depth, src_row_pitch, src_slice_pitch;   /* physical footprint, block dimensions */
    uint32_t has_box;
    int32_t box[6];            /* left top front right bottom back */
    uint64_t dst_va;           /* GPU VA of the texture's storage (resource base); the CPU upload of the front writes the footprint here (linear rows of dst_pitch) so a later list can sample it */
    uint32_t dst_pitch, dst_layout;
    uint32_t dst_mips;         /* mip levels of the destination's allocation (a linear chain, agx_gen1_mip_offset); 0 / 1 = one level */
    uint32_t dst_layers;       /* G4B (AGX_GG_RTVIEW): array slices of a linear sampled array texture (> 1: dst_va is the slice's rows, no twiddled copy: the generator reads the rows, build_array_one); 0 / 1 = one */
} agx_copy_texture;

typedef struct agx_copy_buffer {
    uint32_t dst_resource_id, src_resource_id;
    uint64_t dst_va, src_va, bytes;
} agx_copy_buffer;

/* CopyTextureRegion of a texture subresource into a pitched buffer footprint (the readback of a render target); executed by the UMD on the CPU after the passes of the
 * same ExecuteCommandLists (agx_front_execute), because the target is stored compressed (data plane + tag plane) and only a CPU decode makes it a row-major image. */
typedef struct agx_copy_readback {
    uint32_t src_resource_id, dst_resource_id;
    uint64_t src_va;           /* GPU VA of the texture's storage (resource base) */
    uint32_t src_layout;       /* AGX_LAYOUT_* of the texture */
    uint32_t src_width, src_height, src_format, src_subresource;
    uint32_t src_pitch;        /* INTEGRATION.md 026: the row pitch of a LINEAR source whose rows the UMD wrote (a RW texture after its write-back); 0 = rows of src_width texels (a render target) */
    uint64_t dst_va;           /* GPU VA of the first byte of the destination footprint (buffer base + placement offset) */
    uint32_t dst_row_pitch, dst_format;
    uint32_t has_box;
    int32_t box[6];            /* left top front right bottom back */
    agx_zview zv;              /* GG3B (AGX_GG_ZSHAPE): the source is a depth allocation of levels / layers: the plane of the (level 0) slice inside it (zv.on); src_va = the allocation */
    uint8_t *dst_buf;          /* DSCOPYSRV: the decoded texels go to this host buffer (rows of dst_row_pitch) instead of the allocation named by dst_va */
} agx_copy_readback;

/* CopyResource / CopyTextureRegion between two resources the generators do not touch (buffer -> buffer, texture -> texture; the CPU copy of the front, agx_front_execute): a buffer pair copies
 * `bytes`; a texture pair copies the box (the whole of mip 0 without one) row by row.  A compressed source (a rendered target) is decoded after the passes of the list, every other copy runs before them. */
typedef struct agx_copy_resource {
    uint32_t dst_resource_id, src_resource_id;
    uint32_t is_buffer;        /* 1: buffer -> buffer of `bytes` at dst_va / src_va (already offset); 0: texture -> texture */
    uint64_t dst_va, src_va, bytes;
    uint32_t width, height, format;            /* the source's extent and DXGI format (the destination must match) */
    uint32_t dst_width, dst_height, dst_format;
    uint32_t src_pitch, dst_pitch, src_layout, dst_layout;
    uint32_t dst_x, dst_y;     /* texture: where the box lands */
    uint32_t has_box;
    int32_t box[6];            /* left top front right bottom back (source coordinates) */
    uint32_t src_linrt;        /* DISPLAY.md 12.9: the source is a linear render target: the GPU writes it, so the copy runs after the passes of the list */
    uint32_t dst_mips;         /* D3D11-PATH D.14: mip levels of the destination (a texture sampled in place from twiddled storage has its level 0 swizzled again after the copy) */
    /* DWMCOPY.md: what the copy pass (agx_cl_blit) needs of the two textures */
    uint64_t src_bytes, dst_bytes;
    uint32_t src_mips, dst_linrt;
    uint32_t dst_tiled;        /* DSCOPYSRV: the destination is a GPU-tiled sampled texture (agx_d11_ident.tiled): its texels are written through the CPU tiler */
    uint32_t src_sub, src_layers, src_zshape;   /* GG3B: the D3D11 subresource (mip + slice * mips) of a depth allocation of levels / layers (src_zshape), its layer count */
    uint32_t dst_rt_ok;        /* dst_rt holds the destination as a colour target (agx_target_from_resource) */
    agx_target dst_rt;
} agx_copy_resource;

/* ResolveQueryData: the query results are written by the CPU when the list is executed (no GPU query is proven): occlusion = 1 sample (never "culled"), timestamp = a monotonic tick, statistics = 0 */
typedef struct agx_query_resolve {
    uint32_t type;             /* D3D12DDI_QUERY_TYPE */
    uint32_t start, count;
    uint32_t dst_resource_id;
    uint64_t dst_va;           /* destination buffer base + DestinationOffset */
    const uint64_t *src;       /* timestamp: the heap's cells [start, start + count) (EndQuery stamps); NULL = no cells, the elements are made by agx_query_fill */
} agx_query_resolve;

/* constant-buffer slot codes of AGX_OP_SET_CBV / agx_cl_set_cbv: 0..2 = b<n> of the vertex AND pixel stage (root CBVs, root constants, ALL-visibility tables), AGX_CBV_VS(n) = vertex stage b0..b2 only,
 * AGX_CBV_PS(n) = pixel stage b0..b1 only (D3D11On12 binds a CBV table per stage with its own registers) */
#define AGX_CBV_VS(n) (8u + (n))
#define AGX_CBV_PS(n) (16u + (n))
/* BINDLIM (AGX_GG_BINDLIM): AGX_CBV_VS(3..13) = codes 35..45, AGX_CBV_PS(2..13) = codes 50..61 (AGX_CBV_VSX / AGX_CBV_PSX: the old codes keep their values) */
#define AGX_CBV_VSX(n) (32u + (n))
#define AGX_CBV_PSX(n) (48u + (n))
#define AGX_CBV_NB 14u               /* b0..b13 per stage with the bit */
#define AGX_CBV_ENTRIES 31u
/* state entry of a slot code, -1 = not a slot (entries 8..18 = vertex b3..b13, 19..30 = pixel b2..b13) */
static inline int agx_cbv_index(uint32_t slot)
{
    if (slot < 3) return (int)slot;
    if (slot >= 8 && slot < 11) return (int)(3 + slot - 8);
    if (slot >= 16 && slot < 18) return (int)(6 + slot - 16);
    if (slot >= 35 && slot < 46) return (int)(8 + slot - 35);
    if (slot >= 50 && slot < 62) return (int)(19 + slot - 50);
    return -1;
}
static inline uint32_t agx_cbv_code(uint32_t idx) { return idx < 3 ? idx : idx < 6 ? 8 + idx - 3 : idx < 8 ? 16 + idx - 6 : idx < 19 ? 35 + idx - 8 : 50 + idx - 19; }

/* LINES.md: 3..5 added (D3D LINELIST / LINESTRIP / POINTLIST); the numbers are the UMD's own, not D3D's (the 122 log's "topology 2" is TRIANGLESTRIP) */
typedef enum agx_topology { AGX_TOPO_UNDEFINED = 0, AGX_TOPO_TRIANGLELIST = 1, AGX_TOPO_TRIANGLESTRIP = 2, AGX_TOPO_LINELIST = 3, AGX_TOPO_LINESTRIP = 4, AGX_TOPO_POINTLIST = 5 } agx_topology;

#define AGX_ROOT_CONST_MAX 16u     /* 32-bit values of the root constants of one b register the M2 path serves (64 bytes) */

typedef enum agx_op_kind {
    AGX_OP_BEGIN_PASS = 1,
    AGX_OP_END_PASS,
    AGX_OP_SET_ROOT_SIG,
    AGX_OP_SET_PIPELINE,
    AGX_OP_SET_VIEWPORT,
    AGX_OP_SET_SCISSOR,
    AGX_OP_SET_TOPOLOGY,
    AGX_OP_SET_VERTEX_BUFFER,
    AGX_OP_DRAW,
    AGX_OP_BARRIER,
    AGX_OP_SET_INDEX_BUFFER,
    AGX_OP_DRAW_INDEXED,
    AGX_OP_SET_SRV,
    AGX_OP_SET_SAMPLER,
    AGX_OP_COPY_TEXTURE,
    AGX_OP_COPY_BUFFER,
    AGX_OP_COPY_READBACK,
    AGX_OP_COPY_RESOURCE,
    AGX_OP_QUERY_RESOLVE,
    AGX_OP_DISPATCH,          /* COMPUTE.md: one compute dispatch, u.disp.index into agx_cl.disp (everything resolved at record time); ends the open pass */
    AGX_OP_SET_CBV,           /* generator v2: SetGraphicsRootConstantBufferView / a CBV of a descriptor table, resolved to the b-register 0..2 by the DDI (root-signature layout) */
    AGX_OP_SET_BLEND_FACTOR,  /* OMSetBlendFactor: the blend constant of the draws that follow (BLEND.md) */
    AGX_OP_SET_SRV_BUF,       /* SetGraphicsRootShaderResourceView: the buffer of root SRV t<reg> (a vertex-stage pulled buffer, agx3_binding.h), resolved to the register by the DDI */
    AGX_OP_QUERY_STAMP,       /* EndQuery(TIMESTAMP): *slot is written when the list is executed (the GPU clock of the list boundary, agx_front_execute); not part of a pass */
    AGX_OP_SET_VIEWPORT_N,    /* GG4U2 P.2: viewport u.vpn.index (1..15) of RSSetViewports, after the SET_VIEWPORT of index 0 (which resets the list to one) */
    AGX_OP_SET_SCISSOR_N,     /* GG4U2 P.2: scissor rectangle u.scn.index (1..15), after the SET_SCISSOR of index 0 */
    AGX_OP_SET_STENCIL_REF,   /* OMSetStencilRef: the stencil reference of the draws that follow (CAPTURE-G-GEN 9), u.stencil_ref */
    AGX_OP_SET_OCCL,          /* G7IMPLA2 (G8, AGX_GG_QUERYSTAT): the occlusion query the draws that follow count into: u.occl.slot1 = slot + 1 of the pass's visibility buffer (0 = no query), u.occl.va = the buffer */
    /* INTEGRATION.md 102 (D3D11-PATH D.23): work the CPU does when the list is executed, in list order against the GPU work (agx_front_execute: before the passes when no pass / dispatch precedes it,
     * after them otherwise; between the passes of a multi-pass list in order) */
    AGX_OP_UAV_CLEAR,         /* ClearUnorderedAccessViewUint / Float: u.uclr (the value already packed into the view's element bytes) */
    AGX_OP_WRITE_IMM,         /* WriteBufferImmediate: u.wimm (32-bit values at GPU VAs) */
    AGX_OP_NOP,               /* ExecuteIndirect: a reserved op every consumer ignores (the front turns it into the null draw of a pass whose indirect commands all resolved to zero) */
    AGX_OP_SET_PSIMG          /* CAPIMPL5 (AGX_GG_PSUAV): RW texture element u.psimg.k of the pixel program (the texture gen1 writes the read / write states of, agx_gen1_psuav_tex_d5) */
} agx_op_kind;

/* INTEGRATION.md 102: one ClearUnorderedAccessView* on the CPU.  A buffer view is `bytes` from va filled with the element pattern; a texture view is the rows of the rectangles (none = the whole
 * level) of a linear 2-D texture (rows of `pitch` from va = the slice's base), or of a compressed render target (decoded, filled, encoded with raw records). */
#define AGX_UCLR_MAX_RECTS 8u
typedef struct agx_uav_clear {
    uint32_t resource_id;
    uint32_t is_buffer;
    uint64_t va;               /* buffer: the first element; texture: the slice's first row */
    uint64_t bytes;            /* buffer: the bytes the view covers */
    uint32_t width, height, pitch, layout, dxgi_format, mips;   /* texture: level 0 of the slice; mips = levels of the resource's chain (the in-place twiddled copy is refreshed like after a copy) */
    uint32_t linrt;            /* the texture is a linear render target: the GPU writes it, so a clear after GPU work of the list runs after it (as every CPU op) */
    uint32_t elem_bytes;       /* bytes of one element of pattern[] (1, 2, 4, 8, 12, 16) */
    uint8_t pattern[16];
    uint32_t nrects;
    agx_rect rects[AGX_UCLR_MAX_RECTS];
} agx_uav_clear;

#define AGX_WIMM_MAX 16u
typedef struct agx_write_imm {
    uint32_t n;
    uint64_t va[AGX_WIMM_MAX];
    uint32_t value[AGX_WIMM_MAX];
} agx_write_imm;

/* one resolved compute dispatch (agxumd_cdisp.h builds it): the kernel's buffer slots hold the 64-bit values the pointer table gets, a slot with cbv_words != 0 is a root-constant buffer
 * (the CS buffer's pool holds the copy), data[] are the extents of the buffers the slots name (the KMD checks them against the process's mapped memory) */
#define AGX_DISP_SLOTS 8u
#define AGX_DISP_CONST_WORDS 64u
typedef struct agx_dispatch {
    uint32_t pso_id;
    uint32_t groups[3];
    uint32_t nslots;
    uint64_t slot[AGX_DISP_SLOTS];
    uint32_t cbv_words[AGX_DISP_SLOTS];
    uint32_t cbv_data[AGX_DISP_SLOTS][AGX_DISP_CONST_WORDS];
    uint32_t ndata;
    agx_va_range data[AGX_CS_MAX_DATA];
    /* E1 compute textures (agxumd_cs.h AGX_CSB_TEXSTATE ...): the pairs of the kernel and the states the root signature's tables named */
    uint32_t pairs, ntex, nsmp, load_sampler;
    uint8_t tex_state[8][32], img_state[8][32];
    uint64_t smp_state[17];
    /* SRV textures the DDI named (agxumd_cdisp.h AGX_CD_D_TEXTURE with tx.w != 0): bit i of tex_src_mask = element i's state is built at run time by agx_cfront_run from the texture's linear
     * allocation (swizzled into a shadow in the GPU layout, agx_gen1_tex_build) instead of tex_state[i] */
    uint32_t tex_src_mask;
    struct { uint64_t va; uint32_t w, h, pitch, fmt, layout, levels, layers, nocomp; } tex_src[8];   /* layers > 1: a 2-D array texture (section 16) */
    /* INTEGRATION.md 026: RW textures (UAV views of the DDI): bit i = element i is a RW texture described by tex_src[i]; agx_cfront_run builds the uncompressed image, the texture state AND the image
     * (write) state of element i over the shadow, and writes the image back into the linear rows when the dispatch is complete */
    uint32_t img_src_mask;
    uint32_t img_inplace;   /* GENMIPS: a UAV texture of prebuilt hardware states (agx_cd_desc.ext): the kernel writes the GPU's own image in place; the CDM barrier word gets bit 12 (IMGSTORE.md) */
    /* PERF.md section 7 (compute cache scope): bit i = data[i] is bound as a UAV (the kernel may write it). uav_known = agx_cd_resolve filled the mask (a dispatch built elsewhere has 0: the front then
     * sends no range table and the KMD does the full phases) */
    uint32_t uav_mask;
    uint32_t uav_known;
} agx_dispatch;

typedef struct agx_op {
    agx_op_kind kind;
    union {
        struct { agx_target target; uint32_t load_action; float clear_rgba[4]; uint32_t ex; } begin;   /* target / load_action / clear_rgba = colour target 0; ex = index of the agx_pass_ex */
        struct { uint32_t draws; } end;
        struct { uint32_t id; } root_sig;
        agx_pipeline_ref pipeline;
        agx_viewport viewport;
        agx_rect scissor;
        struct { uint32_t index; agx_viewport vp; } vpn;
        struct { uint32_t index; agx_rect rc; } scn;
        agx_topology topology;
        agx_vertex_buffer vb;
        /* AGX_OP_DRAW: vertex_count / first_vertex.  AGX_OP_DRAW_INDEXED: vertex_count = IndexCountPerInstance, first_vertex = StartIndexLocation, base_vertex */
        /* ind_va != 0 (INTEGRATION.md 102, ExecuteIndirect): the counts are read at execution from the argument record at ind_va (D3D12_DRAW_ARGUMENTS / D3D12_DRAW_INDEXED_ARGUMENTS), command ind_index of
         * the call; ind_count_va != 0: the call's count word; a command at or past the count, or with a zero count, becomes AGX_OP_NOP for that execution (ind_kind remembers the draw kind) */
        struct { uint32_t vertex_count, instance_count, first_vertex, first_instance; agx_topology topology; int32_t base_vertex;
                 uint64_t ind_va, ind_count_va; uint32_t ind_index, ind_max, ind_kind; } draw;
        struct { uint32_t resource_id, state_before, state_after; } barrier;
        agx_index_buffer_view ib;
        struct { uint32_t param; agx_srv srv; uint32_t reg; } srv;            /* reg: the t register (0 for the one-texture interface agx_cl_set_srv) */
        struct { uint32_t param; agx_sampler_desc smp; uint32_t reg; } sampler;   /* reg: the s register */
        agx_copy_texture copy_tex;
        agx_copy_buffer copy_buf;
        agx_copy_readback copy_rb;
        agx_copy_resource copy_res;
        agx_query_resolve qres;
        struct { uint32_t index; uint64_t ind_va, ind_count_va; uint32_t ind_index, skip; } disp;   /* ind_va: ExecuteIndirect (D3D12_DISPATCH_ARGUMENTS at ind_va); skip: resolved to no work this execution */
        struct { uint32_t slot; uint32_t size_bytes; uint64_t gpu_va; uint32_t nwords; uint32_t w[AGX_ROOT_CONST_MAX]; } cbv;   /* nwords > 0: root 32-bit constants of b<slot> (gpu_va unused) */
        float blend_factor[4];
        uint32_t stencil_ref;
        struct { uint32_t slot1; uint64_t va; } occl;
        struct { uint32_t reg, size_bytes; uint64_t gpu_va; } srvb;
        struct { uint64_t *slot; } qstamp;      /* the timestamp cell of the query heap element (stays valid until the list is executed) */
        agx_uav_clear uclr;
        agx_write_imm wimm;
        struct { uint32_t pass_ops; } nop;      /* ExecuteIndirect: the first of a reserved triple (pipeline, viewport, draw) */
        agx_psimg psimg;
    } u;
} agx_op;

/* what a pass renders into and how it starts */
typedef struct agx_pass_ex {
    uint32_t num_rt;
    agx_target rt[AGX_SCENE_MAX_RT];
    uint32_t rt_load[AGX_SCENE_MAX_RT];          /* AGX_LOAD_* */
    float rt_clear[AGX_SCENE_MAX_RT][4];
    int has_dsv;
    agx_target dsv;
    uint32_t depth_load, stencil_load;           /* AGX_LOAD_* */
    float depth_clear;
    uint32_t stencil_clear;
    int nofold;                                  /* S1-W1 DROPZ: a clear-only pass that must stay its own pass (fold_clear_passes keeps it) */
} agx_pass_ex;

typedef struct agx_cl {
    agx_op *ops;
    uint32_t count, cap;
    agx_pass_ex *pex;          /* one per BEGIN_PASS, in order */
    uint32_t npex, pexcap;
    agx_dispatch *disp;        /* one per AGX_OP_DISPATCH, in order */
    uint32_t ndisp, dispcap;
    int closed;
    int error;                 /* sticky: out of memory, recording after close */
    /* recorder state */
    int have_target;  agx_target target;                 /* colour target 0 (the one older callers know) */
    uint32_t num_rt;  agx_target rt[AGX_SCENE_MAX_RT];  /* the bound colour targets */
    int have_dsv;     agx_target dsv;
    int (*pso_tile_read)(void *user, uint32_t pso_id); void *pso_user;   /* PASSMERGE: 1 = the pipeline may read the tile colour (a blend / write mask state: pass type Translucent); kept by agx_cl_reset */
    int pass_merge;    /* PASSMERGE (AGX_GG_PASSMERGE, set by agx_flist_init): a viewport / scissor change between draws keeps the pass; agx_cl_close moves clear-only passes into a later pass on the same target; kept by agx_cl_reset */
    uint32_t pass_pso, pass_sc_n; agx_rect pass_scs[64];   /* PASSMERGE: the distinct scissor rectangles of the open pass (the generator takes 255 entries a pass; more = the pass is split) */
    int noatt_ok;      /* CAPIMPL4 P2 (AGX_GG_PSUAV, set by agx_flist_init): a draw with no colour target and no depth view opens a pass without attachments (g4_psuav_noatt); kept by agx_cl_reset */
    int pass_open;    uint32_t pass_draws;  uint32_t begin_op;   /* index of the open pass's BEGIN_PASS op */
    int pass_vp_have, pass_sc_have;  agx_viewport pass_vp;  agx_rect pass_sc;   /* TDRDEV: the viewport / scissor in force at the last draw of the open pass (a later draw with another one starts a new pass) */
    int have_root_sig;  uint32_t root_sig;       int root_sig_emitted;
    int have_pipeline;  agx_pipeline_ref pipeline; int pipeline_emitted;
    int have_viewport;  agx_viewport viewport;   int viewport_emitted;
    uint32_t nvpx, nscx; agx_viewport vpx[15]; agx_rect scx[15];   /* GG4U2 P.2: viewports / scissors 1..15 of the last RSSetViewports / RSSetScissorRects */
    int have_scissor;   agx_rect scissor;        int scissor_emitted;
    int have_topology;  agx_topology topology;   int topology_emitted;
    int have_vb;        agx_vertex_buffer vb;    int vb_emitted;      /* slot 0 (the older single-slot interface) */
    uint32_t vb_have, vb_dirty;  agx_vertex_buffer vbs[AGX_SCENE_MAX_VB];   /* bit i: slot i */
    int have_ib;        agx_index_buffer_view ib; int ib_emitted;
    int have_srv;       uint32_t srv_param; agx_srv srv;           int srv_emitted;
    int have_smp;       uint32_t smp_param; agx_sampler_desc smp;  int smp_emitted;
    /* registers t1.. / s1.. of a pixel program that samples several textures (CAPTURE-G-COMPILER.md 12.3: agx3c_result.ps_gentex); register 0 is have_srv / have_smp above */
    uint64_t srvx_have[2], srvx_dirty[2];  uint32_t srvx_param[AGX_CL_MAX_TEX]; agx_srv srvx[AGX_CL_MAX_TEX];
    uint64_t smpx_have, smpx_dirty;  uint32_t smpx_param[AGX_CL_MAX_SMP]; agx_sampler_desc smpx[AGX_CL_MAX_SMP];
    uint64_t vsrv_dirty, vsmp_dirty; agx_srv vsrv[AGX_CL_MAX_VTEX]; agx_sampler_desc vsmp[AGX_CL_MAX_VTEX];   /* CAPIMPL2: vertex-stage elements (agx_cl_set_vs_srv), sent with reg | AGX_CL_VS_REG */
    int have_bf;        float bf[4];             int bf_emitted;
    int have_sref;      uint32_t sref;           int sref_emitted;
    int have_occl;      uint32_t occl_slot1;     uint64_t occl_va;        int occl_emitted;
    uint64_t srvb_have[2], srvb_dirty[2];  struct { uint32_t size_bytes; uint64_t gpu_va; } srvb[AGX_CL_MAX_TEX];   /* bit n: root SRV buffer t<n> bound */
    uint32_t psimg_have, psimg_dirty; agx_psimg psimg[AGX_CL_MAX_PSIMG];   /* CAPIMPL5: bit k: pixel RW texture element k bound (agx_cl_set_psimg) */
    uint32_t cbv_have, cbv_dirty;  struct { uint32_t size_bytes; uint64_t gpu_va; uint32_t nwords; uint32_t w[AGX_ROOT_CONST_MAX]; } cbv[AGX_CBV_ENTRIES];   /* bit i: entry i bound (agx_cbv_index: legacy 0..2 = b<n> of both stages, 3..5 = vertex-only, 6..7 = pixel-only) */
} agx_cl;

void agx_cl_init(agx_cl *cl);
void agx_cl_reset(agx_cl *cl);          /* ResetCommandList: drop ops and state, keep the buffer */
void agx_cl_free(agx_cl *cl);

void agx_cl_set_render_target(agx_cl *cl, const agx_target *t);   /* NULL clears the binding */
/* num targets (0..8) and an optional depth target; a change of the bound set ends the open pass */
void agx_cl_set_render_targets(agx_cl *cl, uint32_t num, const agx_target *targets, const agx_target *dsv);
void agx_cl_set_root_signature(agx_cl *cl, uint32_t id);
void agx_cl_set_pipeline(agx_cl *cl, const agx_pipeline_ref *p);
void agx_cl_set_viewport(agx_cl *cl, const agx_viewport *v);
void agx_cl_set_viewports(agx_cl *cl, uint32_t n, const agx_viewport *v);   /* GG4U2 P.2: all n (1..16) of them */
void agx_cl_set_scissors(agx_cl *cl, uint32_t n, const agx_rect *r);
void agx_cl_set_scissor(agx_cl *cl, const agx_rect *r);
void agx_cl_set_occl(agx_cl *cl, uint32_t slot1, uint64_t va);   /* G7IMPLA2: the occlusion slot (+ 1) the following draws count into, 0 = none; va = the pass's visibility buffer */
void agx_cl_set_stencil_ref(agx_cl *cl, uint32_t ref);           /* OMSetStencilRef (CAPTURE-G-GEN 9; recorded like the blend factor) */
void agx_cl_set_blend_factor(agx_cl *cl, const float f[4]);      /* OMSetBlendFactor (recorded once per pass when it has been set; the runtime's default (1, 1, 1, 1) is a value like another) */
void agx_cl_set_topology(agx_cl *cl, agx_topology t);
void agx_cl_set_vertex_buffer(agx_cl *cl, const agx_vertex_buffer *vb);      /* vb->slot 0..15 */
void agx_cl_set_index_buffer(agx_cl *cl, const agx_index_buffer_view *ib);
void agx_cl_set_srv(agx_cl *cl, uint32_t root_param, const agx_srv *srv);
void agx_cl_set_sampler(agx_cl *cl, uint32_t root_param, const agx_sampler_desc *smp);
/* the same for register t<reg> / s<reg> (reg < AGX_CL_MAX_TEX; 0 = agx_cl_set_srv / agx_cl_set_sampler); another register is recorded as an error */
void agx_cl_set_srv_reg(agx_cl *cl, uint32_t root_param, uint32_t reg, const agx_srv *srv);
/* CAPIMPL2 (AGX_GG_CAPIMPL): element k of the vertex program's texture-state / sampler array (the dense map of agx3c: vs_tex); recorded as AGX_OP_SET_SRV / AGX_OP_SET_SAMPLER with reg = AGX_CL_VS_REG | k */
#define AGX_CL_VS_REG 0x100u
void agx_cl_set_vs_srv(agx_cl *cl, uint32_t k, const agx_srv *srv);
void agx_cl_set_vs_sampler(agx_cl *cl, uint32_t k, const agx_sampler_desc *smp);
void agx_cl_set_sampler_reg(agx_cl *cl, uint32_t root_param, uint32_t reg, const agx_sampler_desc *smp);
void agx_cl_set_root_consts(agx_cl *cl, uint32_t slot, uint32_t dest_off, uint32_t n, const uint32_t *data);   /* root 32-bit constants of b<slot>: values dest_off..+n of the shadow; error when off + n exceeds AGX_ROOT_CONST_MAX */
void agx_cl_set_psimg(agx_cl *cl, const agx_psimg *t);     /* CAPIMPL5: pixel RW texture element t->k (< AGX_CL_MAX_PSIMG), sent with the next draw */
void agx_cl_set_srv_buf(agx_cl *cl, uint32_t reg, uint64_t gpu_va, uint32_t size_bytes);            /* a root SRV t<reg> (reg < AGX_CL_MAX_TEX): a buffer the vertex stage pulls from */
void agx_cl_query_stamp(agx_cl *cl, uint64_t *slot);                                                /* EndQuery(TIMESTAMP): the cell is filled at execution */
void agx_cl_set_cbv(agx_cl *cl, uint32_t slot, uint64_t gpu_va, uint32_t size_bytes);       /* slot = b register 0..2 (both stages) or AGX_CBV_VS(n) / AGX_CBV_PS(n); others are recorded as an error */
/* clear of one colour target: of a bound target it sets the load action of that target (before the first draw) or ends the pass (after a draw); of an unbound
 * target (with another set bound) it is a pass of its own; with nothing bound it binds the target */
void agx_cl_clear_rtv(agx_cl *cl, const agx_target *t, const float rgba[4]);
/* clear of the bound depth / stencil target, flags AGX_CLEAR_DEPTH | AGX_CLEAR_STENCIL */
void agx_cl_clear_dsv(agx_cl *cl, const agx_target *t, uint32_t flags, float depth, uint32_t stencil);
/* 149: the clears of the closed clear-only passes at the tail of the list (only barriers / buffer copies between them) whose every cleared target is `rt` or `ds` (either may be NULL): those passes
 * are removed (their barriers stay) and their clears returned, later ones overriding earlier ones; the number of passes taken.  Nothing is taken from an open pass or a list in error. */
typedef struct agx_cl_tail_clears {
    int rt;                  float rgba[4];   /* a clear of rt */
    uint32_t ds_flags;       float depth;     uint32_t stencil;   /* AGX_CLEAR_DEPTH | AGX_CLEAR_STENCIL of ds */
} agx_cl_tail_clears;
uint32_t agx_cl_take_tail_clears(agx_cl *cl, const agx_target *rt, const agx_target *ds, agx_cl_tail_clears *out);
void agx_cl_draw(agx_cl *cl, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex, uint32_t first_instance);
void agx_cl_draw_indexed(agx_cl *cl, uint32_t index_count, uint32_t instance_count, uint32_t first_index, int32_t base_vertex, uint32_t first_instance);
void agx_cl_copy_texture(agx_cl *cl, const agx_copy_texture *c);
void agx_cl_copy_buffer(agx_cl *cl, const agx_copy_buffer *c);
void agx_cl_copy_readback(agx_cl *cl, const agx_copy_readback *c);
void agx_cl_copy_resource(agx_cl *cl, const agx_copy_resource *c);
void agx_cl_query_resolve(agx_cl *cl, const agx_query_resolve *q);
void agx_cl_barrier(agx_cl *cl, uint32_t resource_id, uint32_t state_before, uint32_t state_after);
/* INTEGRATION.md 102: CPU work at execution (ends the open pass like a copy) */
void agx_cl_uav_clear(agx_cl *cl, const agx_uav_clear *c);
void agx_cl_write_imm(agx_cl *cl, const agx_write_imm *w);
/* ExecuteIndirect: `max` draw commands (indexed or not) whose arguments are read at execution from args_va + i * stride (count_va: the count word, 0 = none); three AGX_OP_NOP ops are reserved
 * in front of them (the null draw of an all-zero pass).  The dispatch form records `max` copies of *d with their argument addresses. */
void agx_cl_draw_indirect(agx_cl *cl, int indexed, uint32_t max, uint64_t args_va, uint32_t stride, uint64_t count_va);
void agx_cl_dispatch_indirect(agx_cl *cl, const agx_dispatch *d, uint32_t max, uint64_t args_va, uint32_t stride, uint64_t count_va);
/* records a compute dispatch (a copy of *d); the open render pass ends first.  AGX_OP_DISPATCH ops are not passes: agx_cl_pass_count does not count them. */
void agx_cl_dispatch(agx_cl *cl, const agx_dispatch *d);
uint32_t agx_cl_dispatch_count(const agx_cl *cl);
int agx_cl_close(agx_cl *cl);           /* ends the open pass; returns 0, or -1 if the list is in error */

/* A pass as seen by the submission builder. */
int agx_cl_msaa_resolve(agx_cl *cl, const agx_target *src, const agx_target *dst);   /* GG3M: fold ResolveSubresource into the last pass (store-and-resolve); 0 or -1 */
/* GENGAP item 4: the same; several != 0 = the last pass may have several colour targets, the source is the unresolved one it names (one call per target) */
int agx_cl_msaa_resolve_ex(agx_cl *cl, const agx_target *src, const agx_target *dst, int several);
int agx_cl_msaa_resolve_fmt(agx_cl *cl, const agx_target *src, const agx_target *dst, int several, uint32_t resfmt);   /* MSTYPE: resfmt = the format of a typeless resolve (0 = the resources' own) */
int agx_cl_msaa_load_resolve(agx_cl *cl, const agx_target *src, const agx_target *dst, uint32_t resfmt);   /* MSFOLD: a late ResolveSubresource: a zero-draw Load / Resolve pass of the stored multisample surface; 0 or -1 */

typedef struct agx_ir_pass {
    agx_target target;
    uint32_t load_action;
    float clear_rgba[4];
    uint32_t draw_count;
    uint32_t first_op, op_count;        /* BEGIN_PASS .. END_PASS inclusive, indexes into cl->ops */
    int has_pipeline;  agx_pipeline_ref pipeline;     /* the pipeline in force at the last draw */
    /* state in force at the last draw of the pass (state ops are emitted into the pass before the draw that needs them) */
    int has_viewport;  agx_viewport viewport;
    int has_scissor;   agx_rect scissor;
    int has_vb;        agx_vertex_buffer vb;      /* slot 0 */
    int has_topology;  agx_topology topology;
    struct { uint32_t vertex_count, instance_count, first_vertex, first_instance; } draw;   /* the last draw (indexed or not) */
    int last_draw_indexed;
    agx_pass_ex ex;                    /* every bound target, load actions, clear values, depth */
    const agx_cl *cl;                  /* the list the pass came from and its index (agx_cl_get_pass): generator v1 builds the whole scene of the pass (agx_scene_build) */
    uint32_t pass_index;
} agx_ir_pass;

/* DWMCOPY.md: a copy drawn as a render pass of its own (agxumd_cmd.c agx_cl_blit; the front makes the pipeline and fills the description) */
typedef struct agx_cl_blit_desc {
    agx_target dst;            /* the destination (one colour target, loaded) */
    agx_pipeline_ref pso;      /* the internal copy pipeline (SV_VertexID triangle, t0 sampled at s0) */
    agx_viewport vp;           /* the whole source mapped onto the destination: (dst_x - box.left, dst_y - box.top, source width, source height) */
    agx_rect sc;               /* the destination box */
    agx_srv src;               /* the source, register t0 */
    agx_sampler_desc smp;      /* point, clamp, register s0 */
    /* VIDGPU: the video pass.  has_src2: a second texture at register t1 (the chroma plane); cbv_size[k] != 0: the pixel-stage constant buffer b<k> at cbv_va[k] (a CPU-written block the front keeps registered).
     * Inline root constants are NOT used: the generator serves them to the vertex stage only (draw_uni) */
    int has_src2;  agx_srv src2;
    uint64_t cbv_va[2];  uint32_t cbv_size[2];
} agx_cl_blit_desc;
void agx_cl_blit(agx_cl *cl, const agx_cl_blit_desc *b);
int agx_cl_inject_null_draw(agx_cl *cl, uint32_t pass_index, uint32_t pso_id, float w, float h);   /* closed list: one zero-area-triangle draw into a pass that has none */
/* GG1 item 8: removes pass `pass_index` of a closed list (its BEGIN / END; barriers inside stay in place).  0 ok, -1 not possible */
int agx_cl_drop_pass(agx_cl *cl, uint32_t pass_index);
/* PERFPIPE 2: the rank-th most frequent pass-ending source line of agxumd_cmd.c (rank 0..7) and how many passes it closed; 0 = none */
uint32_t agx_cl_endpass_top(uint32_t rank, uint32_t *line);
/* PASSMERGE: statistics of this process: clear-only passes moved into a later pass (count, passes skipped over), clear-only passes left in a closed list, passes that stayed one across a viewport / scissor change */
void agx_cl_passmerge_stats(uint32_t *moved, uint32_t *skipped, uint32_t *left, uint32_t *vpkept);
/* GG3L (spec L.2): removes draw `draw_in_pass` (counted over the DRAW / DRAW_INDEXED ops of the pass) of a closed list; the state ops stay.  A pass left with no draw is built by the front's null_draw_passes.  0 ok, -1 not possible */
int agx_cl_drop_draw(agx_cl *cl, uint32_t pass_index, uint32_t draw_in_pass);
/* GG3L (spec L.2): ends pass `pass_index` in front of its draw `first_draw_of_second` (>= 1) and opens a second pass on the same attachments with every load action Load and no clears; the state ops in force
 * (every SET_* op in front of the split) are repeated at its start.  The first pass keeps its clears.  0 ok, -1 not possible */
int agx_cl_split_pass(agx_cl *cl, uint32_t pass_index, uint32_t first_draw_of_second);
uint32_t agx_cl_pass_count(const agx_cl *cl);
int agx_cl_get_pass(const agx_cl *cl, uint32_t index, agx_ir_pass *out);   /* 0 ok, -1 out of range */

/* ---- IR -> submission blob ---- */

/* What the stream generator (the part of the UMD that writes the TA control stream, state records and
 * shader records into GPU memory; NOT written yet) hands back for one pass. */
typedef struct agx_pass_gpu {
    agx_va_range vdm_stream, state, shaders;
    uint32_t bg_program_off, eot_program_off;
    uint32_t utile_w, utile_h;
    uint8_t user[AGX_USER_BLOCK_BYTES];     /* ABI v2: the user block of this pass, every address word already a GPU VA */
    /* CAPIMPL4 P2: a pass with no colour target and no depth view (AGX_GG_PSUAV) names this descriptor in its record: the generator's zero buffer as an R8 linear plane of the pass extent (the user
     * block's size words; nothing writes it: colour mask 0, no store).  size_bytes 0 = not set (every other pass) */
    agx_target_desc noatt;
} agx_pass_gpu;

/* Generator callback: fill *out for pass *p. Returns 0, or nonzero for "cannot generate" (the UMD's stub
 * generator always returns AGX_GEN_NOT_IMPLEMENTED). */
#define AGX_GEN_NOT_IMPLEMENTED 1
typedef int (*agx_pass_gen_fn)(void *user, const agx_ir_pass *p, agx_pass_gpu *out);

/* Builds the record of ONE pass from the IR pass plus generator output. */
void agx_render_record_from_pass(agx_cmd_render *r, const agx_ir_pass *p, const agx_pass_gpu *g);
/* DWMHANG.md Q4: one text record of pass `pass` of a built render blob, for the per-pass log line ("target va+size WxH pitch P fmt F layout L load A stream va+size state va+size shaders va+size
 * barrier B"); the length, or 0 when the blob has no such pass (buf gets "" then) */
size_t agx_pass_record_fmt(char *buf, size_t cap, const void *blob, size_t len, uint32_t pass);   /* head only; the user block is g->user */

/* Builds a whole submission blob (every pass of cl, in order, no inter-pass barriers except that each
 * pass whose target equals the previous pass's target gets render_barrier = previous index).
 * Returns 0 and *out_size, or a negative error: -1 buffer too small / too many passes, -2 generator failed
 * (the generator's status is stored in *gen_status if non-NULL), -3 list not closed or in error, -4 no passes. */
int agx_submit_from_cl(const agx_cl *cl, agx_pass_gen_fn gen, void *gen_user, uint64_t usc_exec_base,
                       void *buf, size_t cap, size_t *out_size, int *gen_status);
/* the same for the passes [first, first + count) only (a barrier to the pass before `first` is not set: the caller submits them in order and waits) */
int agx_submit_from_cl_passes(const agx_cl *cl, uint32_t first, uint32_t count, agx_pass_gen_fn gen, void *gen_user, uint64_t usc_exec_base,
                              void *buf, size_t cap, size_t *out_size, int *gen_status);

/* CHAINBLOB: a blob that ends in front of the pass a generator status (stop_a / stop_b, non-zero) refused, when that pass is not the first of the blob; see agxumd_cmd.c */
int agx_submit_from_cl_chain(const agx_cl *cl, uint32_t first, uint32_t count, agx_pass_gen_fn gen, void *gen_user, uint64_t usc_exec_base,
                             void *buf, size_t cap, size_t *out_size, int *gen_status, int stop_a, int stop_b, uint32_t *consumed, uint32_t *failed);

#ifdef __cplusplus
}
#endif
#endif /* AGXUMD_CMD_H */
