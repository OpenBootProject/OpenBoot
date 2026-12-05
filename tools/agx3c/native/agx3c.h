// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c.h: the public C API of the native shader compile path (static library libagx3c).
 *
 *   agx3c_compile(dxil container | SPIR-V, key) -> program bytes + properties, in one call: no Python, no black box, no file I/O.
 *
 * Thread safety: every call is independent (the back end keeps its switches in per-thread variables; the encoder's tables are read-only after the first call, which maps them once);
 * results are malloc'ed and released with agx3c_result_free. Bytes are the bytes of tools/agx3c's Python path (frag/dxil_vs.py, frag/dxil_ps.py, asm/kernelbytes.py) for the same shader and key.
 **/
#ifndef AGX3C_H
#define AGX3C_H
#include <stddef.h>
#include <stdint.h>
#include "agx3_binding.h"        /* struct agx3_pipeline_key (render-target formats), the uniform contract with the UMD */
#define AGX3C_VPIDX_LOC 30u      /* GEO4 (VPARRAY): the user varying location (VAR30) the pixel program reads the viewport index from (VAR31 is ZONLYPIPE's) */

#ifdef __cplusplus
extern "C" {
#endif

/* GLOBALGEN support bits of agx3c_key.gg_mask (the same values as AGX_GG_* of win/gpu/agxumd/agxumd_gg.h): a form a GG round added is compiled only with its bit; a clear bit refuses it exactly as before */
/* BEGIN GENERATED gg_bits.tsv (tools/agxpkg/gen_gg_bits.py; edit win/gpu/agxumd/gg_bits.tsv, not this block) */
#define AGX3C_GG_INTRT    (1u << 27)  /* INTRT: 8 / 16-bit integer render targets clamped and merged per pixel (rgba8 / rg8 / rg16 / rgba16 uint / sint, rgb10a2 uint; r8 / r16 uint / sint get the clamp), an integer target's blend state ignored (the same value as AGX_GG_INTRT) */
#define AGX3C_GG_CAPIMPL  (1ull << 42) /* CAPIMPL.md / CAPIMPL2.md (G4DEC 8 B1 / B2): the vertex 32-word window from the per-launch D0 table; vertex-stage textures (U0/8 states, U2/8 samplers, buffers and draw words 4 words up). Opt-in: unproven on hardware (the same value as AGX_GG_CAPIMPL) */
#define AGX3C_GG_BLENDAPL (1ull << 49) /* MSCOLOR4.md: Apple's form of blending at multisample: the 4x per-colour-group wrapper over the 1x blend arithmetic (oracle bl_*_s4); the compiler twin names the case; with it clear nothing changes. STATUS: reserved for the wrapper, the 4x blend is still refused (the CF scopes of the wrapper are not built); the op14753 / op585 encodings of the wrapper are in the compiler already. (the same value as AGX_GG_BLENDAPL) */
#define AGX3C_GG_MSWM0    (1ull << 21) /* MSAA202: a bound render target the pixel shader does not write gets no store (oracle wm0_s1/s4) (the same value as AGX_GG_MSWM0) */
#define AGX3C_GG_TSLOOP   (1ull << 23) /* GEO2 (see GEO2.md) (the same value as AGX_GG_TSLOOP) */
#define AGX3C_GG_ZCMPREF  (1ull << 32) /* ZCMPREF: a 2-D / array SampleCmp, SampleCmpLevelZero and GatherCmp stage the f32 reference as 'copy U<w+2>/4 <- ref' (Apple, g8_dgather_cmp / g8_dcube_cmp), no op14741 #0xa pack in word 3 In the default from package 203 (whole-suite hwtry run ht1129T074909 at the 203 default over package 202, 141 pass / 22 fail / 2 crash against 132 / 31 / 2, VERDICT BETTER, no test worse; NEUTRAL in the suite (its gather_c flip needs DEPTHUP and the 203 KMD pairs; sample-compare rows PASS in the dev lane): no regression; rollback: UmdGG = the package 203 default minus this bit). (the same value as AGX_GG_ZCMPREF) */
#define AGX3C_GG_S1SAMPID (1ull << 3) /* 1x load_sample_id = 0 in agx3c_frag (MSAA4 S1) (the same value as AGX_GG_S1SAMPID) */
#define AGX3C_GG_SMPLUT   (1ull << 16) /* MSAA5 G-B: GetRenderTargetSamplePosition / SampleCount LUT with a constant index lowered to the entry, and the pipeline sample count passed as spec constant 0; with it clear nothing changes (the same value as AGX_GG_SMPLUT) */
#define AGX3C_GG_CSIMGATOM (1ull << 6) /* UAVATOM1: compute RW texture atomics (op16257 texel address + op10918/10966/10967) (the same value as AGX_GG_CSIMGATOM) */
#define AGX3C_GG_OITCHAIN (1ull << 35) /* OITCHAIN (OITCHAIN-DECODE): the OIT chain of directxtk sdk_oit11: pixel RWBuffer<uint4> R8G8B8A8_UINT (packed store), pixel InterlockedAdd with a used result beside CBV + UAV buffers, compute SRV of a one-level GPU-tiled R32_UINT 2-D texture (one bit: the three flip together; no free bit number for three) (the same value as AGX_GG_OITCHAIN) */
#define AGX3C_GG_PSINARR  (1ull << 2) /* PSINARR: pixel input arrays (dcl_indexrange) rebuilt as one multi-row DXIL element; constant / dynamic row loads lowered in agx3c (LINKAGE2 wip) (the same value as AGX_GG_PSINARR) */
#define AGX3C_GG_MRT4U    (1ull << 7) /* matrix-semantics: trailing unwritten MRT targets (nt>3) compile + FR2 colour_mask word (the same value as AGX_GG_MRT4U) */
#define AGX3C_GG_FRAGW    (1ull << 20) /* SV_Position.w read next to varyings: W entry at cf0 and the PPP fragment binding count taken from the pack (FRAGW2) (the same value as AGX_GG_FRAGW) */
#define AGX3C_GG_VKD3DCSLOC (1ull << 30) /* VKD3DCSLOC (VKD3DB.md): a dynamically indexed function-local array of a compute shader becomes if-else trees (the OITCHAIN B3 lowering alone: vkd3d tgsm :420-435) (the same value as AGX_GG_VKD3DCSLOC) */
#define AGX3C_GG_CBIDX    (1ull << 37) /* SUBD11: a vertex / geometry / hull shader whose constant buffer index is a mov / vec of constants (dxilconv cb handle: vec2(1,0).x) resolves to the constant instead of the 'indirect constant buffer index' refusal (sdk_subd11 VS_CS); opt-in (the same value as AGX_GG_CBIDX) */
#define AGX3C_GG_MSLOOP4  (1ull << 39) /* MSLOOP4: Apple's 4x per-sample loop frame for pixel programs with UAV stores / SV_SampleIndex (oracle atom_s4 / scol_s4; Wine test_sample_shading) (the same value as AGX_GG_MSLOOP4) */
/* END GENERATED gg_bits.tsv */

enum agx3c_input { AGX3C_INPUT_DXIL = 0, AGX3C_INPUT_SPIRV = 1 };   /* DXIL / DXBC container (needs the front end, AGX3C_WITH_DXIL) or Vulkan-flavoured SPIR-V (stage in key) */
enum agx3c_stage { AGX3C_STAGE_AUTO = 0, AGX3C_STAGE_VS = 1, AGX3C_STAGE_PS = 2, AGX3C_STAGE_CS = 3,
                   AGX3C_STAGE_VS_CS = 4 /* GG6SPEC 7.2 (AGX3C_GG_SO): a vertex shader as a compute kernel writing vertex records (prerast); the container is a VS */,
                   AGX3C_STAGE_GS_CS = 5 /* GG6SPEC 7.2 (AGX3C_GG_GS): a geometry shader as a compute kernel over (input primitive, instance); the container is a GS (gscs_* key fields) */,
                   AGX3C_STAGE_HS_CS = 6 /* GG6T (AGX3C_GG_TESS): a hull shader as a compute kernel, one group per patch, one thread per output control point (ts_* key fields) */,
                   AGX3C_STAGE_DS_CS = 7 /* GG6T (AGX3C_GG_TESS): a domain shader as a compute kernel, one thread per tessellated point (ts_* key fields) */ };
/* captured vertex programs whose fetch template / output block / record the vertex stage is built on (frag/vertex.py BASES) */
enum agx3c_vs_base { AGX3C_VSB_COL = 0 /* code/c090d9489102e05c: position + varying 0 (the default) */, AGX3C_VSB_NONE = 1 /* code/8fa00e6ba853a9fe: position only */,
                     AGX3C_VSB_UV = 2 /* code/dba086f48e3cc0ae: position + varying 1 */, AGX3C_VSB_COL_UV = 3 /* code/4e5e44df53aa4cdc: both */, AGX3C_VSB_COUNT };

/* vertex attribute formats of the general vertex mode (agx3c_key.vs_attr[].fmt): the memory element and the conversion to what the shader sees (float for the normalized and half forms).
 * Every load / unpack instruction form is a captured one (capture session G: g_v_fmt_norm, g_v_mesh). */
enum agx3c_vfmt { AGX3C_VF_F32 = 0 /* 1..4 32-bit words: R32.._FLOAT / UINT / SINT (no conversion) */, AGX3C_VF_UNORM8X4, AGX3C_VF_UNORM8X4_BGRA, AGX3C_VF_UNORM8X2, AGX3C_VF_UNORM16X2, AGX3C_VF_SNORM16X2,
                  AGX3C_VF_UNORM16X4, AGX3C_VF_SNORM16X4, AGX3C_VF_HALF1, AGX3C_VF_HALF2, AGX3C_VF_HALF4, AGX3C_VF_UNORM10_10_10_2,
                  /* D3D11-PATH D.14: the integer and snorm8 forms of Apple's G17X compiler (agxoracle, MTLVertexFormat Short2 / UShort2 / Short4 / UShort4 / Char4 / UChar4 / Char4Normalized):
                   * the shader sees 32-bit integers (sign / zero extended) or snorm floats */
                  AGX3C_VF_SINT16X2, AGX3C_VF_UINT16X2, AGX3C_VF_SINT16X4, AGX3C_VF_UINT16X4, AGX3C_VF_SINT8X4, AGX3C_VF_UINT8X4, AGX3C_VF_SNORM8X4,
                  /* P9HANG round 25 (Windows Terminal's AtlasEngine instance layout; oracle v_ushortbits / v_shortbits / v_uchar2bits: a 16-bit element load, then the integer of a half):
                   * R16_UINT, R16_SINT, R8G8_UINT */
                  AGX3C_VF_UINT16X1, AGX3C_VF_SINT16X1, AGX3C_VF_UINT8X2,
                  /* GG2SPEC B.3 (GG2B, gated by AGX3C_GG_VFMT; oracle probes/vfmt): R8_UNORM / R8_SNORM / R8_UINT / R8_SINT, R8G8_SNORM / R8G8_SINT, R16_UNORM / R16_SNORM, R11G11B10_FLOAT, R10G10B10A2_UINT */
                  AGX3C_VF_UNORM8X1, AGX3C_VF_SNORM8X1, AGX3C_VF_UINT8X1, AGX3C_VF_SINT8X1, AGX3C_VF_SNORM8X2, AGX3C_VF_SINT8X2, AGX3C_VF_UNORM16X1, AGX3C_VF_SNORM16X1, AGX3C_VF_RG11B10F, AGX3C_VF_UINT10_10_10_2,
                  AGX3C_VF_COUNT };
struct agx3c_key {
   enum agx3c_stage stage;              /* AUTO: the DXIL container says; required for SPIR-V */
   struct agx3_pipeline_key pipeline;   /* render-target formats of a pixel shader (rt_format[0] = AGX3_RTF_NONE is taken as RGBA8_UNORM for a pixel shader) */
   /* vertex stage: the base capture, the attribute fetch template, and the maps from the shader's NIR locations to the base's (frag/dxil_vs.py --vin / --vout) */
   enum agx3c_vs_base vs_base;
   int vs_fetch;                        /* 1: the base's attribute fetch template is part of the program (the shader reads vertex attributes); 0: SV_VertexID shaders */
   unsigned nvin;   struct { unsigned nir_loc, attr_loc; } vin[8];      /* NIR input location -> base attribute location */
   unsigned nvout;  struct { unsigned nir_slot, base_varying; } vout[8];/* NIR varying slot (VARYING_SLOT_VAR0 + n -> n) -> base varying location */
   unsigned uav_base;                   /* DXIL front end: UAV binding = register + uav_base (compute: 1, the agx3c slot convention) */
   unsigned want_listing;               /* 1: also return the program as a text listing (agx3c_result.listing; tests, documentation) */
   /* vertex stage, general mode (docs VARYINGS.md): fetch block and export block are built from these lists instead of a base capture; vs_base / vin / vout are not used */
   unsigned vs_generic;
   unsigned vs_stride;                  /* bytes between vertices of vertex buffer slot 0 (baked into the address arithmetic: `vertex id * stride + U0/8`) */
   unsigned vs_nattr;  struct { unsigned nir_loc, offset, ncomp, fmt, slot; } vs_attr[16];   /* up to 8 attributes (16 with AGX3C_GG_VSLOTS); slot = the vertex buffer slot (AGX3C_GG_VSLOTS table mode only) */   /* attributes of slot 0: NIR input location, byte offset in the vertex, components fetched (1..4; implied by fmt unless fmt is AGX3C_VF_F32), fmt = enum agx3c_vfmt */
   unsigned gscs_in_nclip, gscs_in_ncull;   /* CLIPGS: SV_ClipDistance / SV_CullDistance components of the GS INPUT signature: VS_CS record cells (the VS_CS key carries them in rec_nclip / rec_ncull) after the register cells, read by the GS_CS as rec_clip_cell(slot, gscs_vs_nout, in_nclip, in_ncull) */
   unsigned rec_nclip, rec_ncull;   /* GEO3 (PTVS0): the DS / GS record's SV_ClipDistance / SV_CullDistance components: record cells after the register cells (cell nout - ceil4(nclip) - ceil4(ncull) + k), and the passthrough vertex program's record layout */
   unsigned rec_vp;         /* GEO4 (VPARRAY): the GS record has one more cell, the LAST (nout - 1): SV_ViewportArrayIndex (a uint in component 0); a GS store to VARYING_SLOT_VIEWPORT fills it */
   unsigned vs_vpidx;       /* GEO4 (VPARRAY, passthrough vertex program): the record's last cell is the viewport index; the pixel slot of location 30 (AGX3C_VPIDX_LOC) reads it raw, and it is exported again clamped to 0xffff as the LAST output (the hardware viewport select) */
   unsigned ps_vpidx;       /* GEO4 (VPARRAY, pixel program): a read of SV_ViewportArrayIndex becomes a flat uint varying at location 30 (refused when the program also reads VAR30) */
   unsigned vs_ptvs_exact;   /* GEO3 PTVS0: the passthrough vertex program exports exactly vs_vary[0..vs_nvary) (none when 0), not every record cell */
   unsigned vs_nvary;  struct { unsigned location, component; } vs_vary[32];     /* exported varying components in export order: output index 4 + k = (VARYING_SLOT_VAR0 + location, component); the pixel stage's interpolation slot k + 1 */
   unsigned compact_slots;              /* DXIL front end, compute: 1 = each SRV / UAV / CBV takes the next buffer slot in declaration order (slot = binding); 0 = binding = register (+ uav_base); 2 = TSTEX (HS_CS / DS_CS): only textures / RW textures / samplers take compact set 1 / 2 slots (binding classes 3 / 4 / 5), buffers and CBVs keep binding = register */
   unsigned io_by_semantic;             /* DXIL front end: stage input / output locations by semantic (agx3c_io_elem.loc: COLOR n = 1 + n, TEXCOORD n = 2 + n), for shaders without container signatures; 0 = the converter's default numbering */
   /* general vertex mode, vertex buffer slot 1 (P9HANG round 23: D2D's glyph pipelines read per-instance data from slot 1): vs_slot1_mask bit a = vs_attr[a] is in slot 1, fetched at
    * `(vs_inst1 ? instance id : vertex id) * vs_stride1 + U6/8` (U6/8 = the CBV b2 cell of the binding window, which the UMD fills with slot 1's VA when the shader does not read b2); 0 = slot 0 only */
   unsigned vs_slot1_mask, vs_stride1, vs_inst1;
   uint64_t gg_mask;                    /* AGX3C_GG_* bits (GLOBALGEN round 2 B): 0 = the compiler of package 177 */
   /* GG5SPEC T.1 (AGX3C_GG_UAVTEX, compute): the DXGI format of the view bound to each typed buffer register: index = t<n> for SRVs (n < 16), 16 + u<n> for UAVs (n < 8); 0 = one 32-bit word of the declared
    * return type.  R32 / R32G32 / R32G32B32 / R32G32B32A32 x FLOAT / UINT / SINT are lowered to raw buffer accesses of 4 / 8 / 12 / 16 bytes per element; any other format is refused by name */
   unsigned typed_fmt[24];
   /* GG4SPEC V.1 (AGX3C_GG_VSLOTS, general vertex mode): table mode when vs_nslot > 1 or any vs_attr[].slot > 0.  U0/8 is then the VA of the draw's slot table: 8 bytes per USED slot, in slot order (entry i = the VA
    * of the i-th used slot, the UMD adds first_instance * stride for a per-instance slot); the program loads each pointer with one 8-byte load and fetches `index * stride + pointer`.  vs_slot[s].step: 0 = per vertex,
    * else 1 + the instance step rate (rate 0 = constant element: the address is the slot pointer itself; rates > 4096 refused).  vs_stride / vs_slot1_* are not used in table mode. */
   unsigned vs_nslot;  struct { unsigned stride, step; } vs_slot[16];
   /* GG4SPEC C.2 (AGX3C_GG_CLIPCULL): vertex stage: the number of SV_ClipDistance / SV_CullDistance components lowered to extra varyings (see ps_nclip); pixel stage: the same two counts of the linked vertex shader */
   unsigned vs_nclip, vs_ncull, ps_nclip, ps_ncull;
   /* the lowered components are ordinary varying components: clip component k = (varying location clip_loc + k / 4, component k % 4), smooth; cull component k = (cull_loc + k / 4, k % 4), noperspective, value
    * `(c < 0) ? 1.0 : 0.0` (vertex stage) and discard when >= 1 - 2^-10 (pixel stage).  The UMD lists these (location, component) pairs in vs_vary like any other varying, in export order, after the app's */
   unsigned vs_clip_loc, vs_cull_loc, ps_clip_loc, ps_cull_loc;
   /* CULLRD (clip-cull-distance-1): 1 + the varying location (0 = off) where the vertex stage ALSO exports the raw SV_CullDistance values (smooth, same component layout as cull_loc) and the pixel stage reads an explicit SV_CullDistance as a value from; both stages carry the same number */
   unsigned vs_cullval_loc, ps_cullval_loc;
   /* GG6SPEC 7.2 (AGX3C_STAGE_VS_CS, AGX3C_GG_SO): the vertex shader as a 1-D compute kernel of 64 threads, one thread per (vertex or index, instance).  Slots: 0 = the prerast heap (UAV; the
    * parameter block AGX3C_VSCS_P_* at byte 0), 1 = vertex buffer 0 (SRV; vs_stride / vs_attr as in the general vertex mode, slot 0, 32-bit formats only), 2 = the index buffer (SRV, indexed draws),
    * 3 + n = constant buffer b<n>.  Record: vscs_nout float4 cells per vertex at heap + P_OUT + ((instance * P_NVERT + i) * vscs_nout + cell) * 16, cell 0 = SV_Position, cell 1 + n = output register n. */
   unsigned vscs_nout, vscs_indexed, vscs_index16;
   /* GG6S (AGX3C_GG_SO): every attribute format of enum agx3c_vfmt, vertex buffer slots and instance step rates (vs_nslot / vs_slot / vs_attr[].slot as in table mode; vs_nslot 0 = slot 0 alone with
    * vs_stride, per vertex).  The k-th used slot (ascending) is kernel slot 1 (k = 0) or 2 + k; the SO buffers and then the constant buffers follow (agx3c_vscs_slots).  Stream output with a static count:
    * vscs_so_prim = vertices per primitive (1 point, 2 line, 3 triangle; 0 = no SO), vscs_so_strip = the draw topology is a strip (every vertex is written to each primitive it belongs to, D3D11 order:
    * odd triangles of a strip swap their first two vertices).  Entry e writes record cell vscs_so[e].cell components comp0 .. comp0 + ncomp - 1 to SO buffer vscs_so[e].buf at byte
    * P_SO_OFF<buf> + (primitive * vscs_so_prim + vertex) * vscs_so_stride[buf] + vscs_so[e].off; primitive = instance * P_SO_PPI + i / vscs_so_prim (lists), written when < P_SO_NPRIM (the fit of
    * the bound buffers: D3D11's overflow rule for primitives of one size) */
   unsigned vscs_so_prim, vscs_so_strip, vscs_nso, vscs_so_nbuf, vscs_so_stride[4];
   struct { unsigned buf, cell, comp0, ncomp, off; } vscs_so[64];
   /* GG6G (AGX3C_STAGE_GS_CS, AGX3C_GG_GS): the geometry shader as a 1-D kernel of 64 threads, one thread per (input primitive, draw instance); [instance(n)] is a loop inside the thread (Mesa
    * lower_gs_instancing).  gscs_count 1 = the count kernel (writes only the SO primitives of each stream to the count buffer, Mesa create_geometry_count_shader).  gscs_in_topo = the D3D11 IA
    * topology of the draw (1..13: the software input assembly of Mesa poly_vertex_id_for_*_class, provoking vertex first); input record = gscs_vs_nout cells of the VS_CS record layout; output record =
    * gscs_nout cells (cell 0 = SV_Position, 1 + n = output register n).  gscs_rast = the rasterised stream (4 = none).  Slots: 0 = the heap (parameter block AGX3C_GSCS_P_*), 1 + b = SO buffer b
    * (b < vscs_so_nbuf), then b<n>.  SO entries: vscs_nso / vscs_so[] / vscs_so_stride[] as for VS_CS (cell = GS output cell), buffer b fed by stream gscs_buf_stream[b] */
   unsigned gscs_count, gscs_in_topo, gscs_vs_nout, gscs_nout, gscs_rast, gscs_buf_stream[4];
   /* LAYERED4 (GSLAYER): GS_CS: 1 + the record cell that VARYING_SLOT_LAYER (SV_RenderTargetArrayIndex, one uint in component 0) is stored in; 0 = the store is refused as before.  PS: 1 + the varying location (VAR0 + n) the
    * pixel program reads its layer from, as a flat uint (GSLAYERPS: load_layer_id is replaced by that input); 0 = refused as before.  Passthrough VS (GSLAYERHW): 1 + the record cell whose value min(v, 0xffff) is the hardware
    * layer, the LAST output slot after the varyings */
   unsigned vs_points;   /* GSPOINT (POINTS, general vertex mode): the draw is a point list: the program exports a constant 1.0f point size as the output after position (Apple r_points: position, point size, varyings) */
   unsigned vscs_drop;   /* GSPOINT (VSDROP): 1 = a VS_CS output register above the record's cells (the consumer GS / SO declares fewer input registers) is dropped instead of refused */
   unsigned gscs_primid, ps_primid;   /* GSPOINT (GSPRIMID): 1 + the record cell of the GS's SV_PrimitiveID output / 1 + the flat varying location the pixel program reads SV_PrimitiveID from */
   unsigned gscs_layer, ps_layer, vs_hwlayer, vs_layer_n;   /* vs_layer_n: GSLAYERHW: the array size; the layer is clamped to n - 1 (0 = 0xffff, Apple's clamp) */
   /* GG6T (AGX3C_STAGE_HS_CS / DS_CS, AGX3C_GG_TESS).  Slot 0 = the heap (parameter block AGX3C_HS_P_* / AGX3C_DS_P_* at byte 0), 1 + n = b<n>.  The HS output of a patch (ts_hs_stride
    * bytes, at heap P_HSOUT + patch * stride): 8 words of tess factors (outer[4], inner[2], the tessellator's layout: D3D11 SV_TessFactor / SV_InsideTessFactor order), ts_npc patch-constant cells
    * (cell n = patch-constant register n), then the output control points (ts_hs_ncp_out x ts_cp_nout cells, cell 0 = SV_Position, 1 + n = register n).
    * HS: ts_vs_nout = cells of an input (VS_CS) record, ts_ncp_in = input control points (the patch list), ts_cp_nout / ts_npc as above (from the shader when 0).
    * DS: ts_cp_nout / ts_npc / ts_hs_ncp_out = the HS's, ts_nout = cells of the output record (cell 0 = SV_Position, 1 + n = output register n).
    * GG6T2: ts_ds_ib 1 = the DS before a GS: one thread per index of the tessellator's index buffer (AGX3C_DS_P_IB), record t = the point that index names (a plain list for the GS chain). */
   unsigned ts_vs_nout, ts_ncp_in, ts_cp_nout, ts_npc, ts_hs_ncp_out, ts_nout, ts_ds_ib;
   /* HSSPLIT (hs_cs): 0 = the whole hull shader; k + 1 = only the control-point phase of output control point k (workgroup size 1, the invocation id is the constant k); 0xffff = only the patch-constant phase.
    * Both write / read the patch's heap output area (no shared copy, no phase barrier): an HS whose single kernel is over the 45056-byte compute limit (16-arm switch on the control point id) runs as ncp_out + 1 launches */
   unsigned ts_cp_sel;
};
/* GG6G: the parameter block of a GS_CS launch: threads of the launch, first thread, input primitives per instance, VS records per instance, heap byte offsets of the VS records, the GS records, the
 * index buffer (u32, restart 0xffffffff, gs_win words per thread) and the count buffer (4 words per thread: SO primitives of streams 0..3, inclusive prefix sums after prefix_sum); the byte offset of
 * the draw's first primitive in SO buffer 0..3; the SO primitives of stream 0..3 the draw may write (the D3D11 overflow rule; pre_gs writes them for dynamic counts) */
enum { AGX3C_GSCS_P_COUNT = 0, AGX3C_GSCS_P_BASE, AGX3C_GSCS_P_NPRIM, AGX3C_GSCS_P_NVERT, AGX3C_GSCS_P_VSOUT, AGX3C_GSCS_P_GSOUT, AGX3C_GSCS_P_IB, AGX3C_GSCS_P_COUNTS,
       AGX3C_GSCS_P_SO_OFF0, AGX3C_GSCS_P_SO_LIM0 = AGX3C_GSCS_P_SO_OFF0 + 4, AGX3C_GSCS_P_WORDS = AGX3C_GSCS_P_SO_LIM0 + 4 };
/* GG6G internal kernels (agx3c_compile_gs_internal), heap slot 0 only, parameters at heap byte 0:
 *   prefix_sum (one group of 64 threads): the count buffer of PS_N threads (4 words each) at heap byte PS_COUNTS becomes the inclusive prefix sum of each stream (Mesa libagx_prefix_sum_geom, as a
 *     shared-memory scan: our isel has no subgroup operations);
 *   pre_gs (one thread, Mesa poly_pre_gs): per stream the SO primitives the draw generates (static: PG_N * PG_STATIC<s>; dynamic: the last prefix sum), the fit of every SO buffer of the stream
 *     (PG_ROOM<b> bytes left / (PG_NPV * PG_STRIDE<b>)), written = min(generated, fits) (D3D11: a primitive that does not fit in every buffer of its stream is written to none); it stores
 *     written<s> into the GS_CS parameter block at heap byte PG_GSPARAM (AGX3C_GSCS_P_SO_LIM0 + s) and the result block at heap byte PG_RESULT: generated[4], written[4], overflow[4], bytes added to
 *     buffer 0..3 [4] */
enum { AGX3C_PS_P_N = 0, AGX3C_PS_P_COUNTS, AGX3C_PS_P_WORDS };
enum { AGX3C_PG_P_N = 0, AGX3C_PG_P_COUNTS, AGX3C_PG_P_GSPARAM, AGX3C_PG_P_RESULT, AGX3C_PG_P_NPV, AGX3C_PG_P_STATIC0, AGX3C_PG_P_BUFSTREAM0 = AGX3C_PG_P_STATIC0 + 4,
       AGX3C_PG_P_STRIDE0 = AGX3C_PG_P_BUFSTREAM0 + 4, AGX3C_PG_P_ROOM0 = AGX3C_PG_P_STRIDE0 + 4, AGX3C_PG_P_WORDS = AGX3C_PG_P_ROOM0 + 4 };
enum { AGX3C_GSK_PREFIX_SUM = 0, AGX3C_GSK_PRE_GS = 1 };
/* the parameter block of a VS_CS launch (32-bit words at heap byte 4 * index): threads of the launch range, the first thread, vertices per instance, first vertex / index, base vertex, first instance, record offset */
enum { AGX3C_VSCS_P_COUNT = 0, AGX3C_VSCS_P_BASE, AGX3C_VSCS_P_NVERT, AGX3C_VSCS_P_FIRST, AGX3C_VSCS_P_BASEVTX, AGX3C_VSCS_P_FIRSTINST, AGX3C_VSCS_P_OUT, AGX3C_VSCS_P_WORDS };
/* GG6S: the stream-output words after them (primitives per instance, primitives to write in the whole draw, byte offset of the draw's first primitive in SO buffer 0..3) */
enum { AGX3C_VSCS_P_SO_PPI = AGX3C_VSCS_P_WORDS, AGX3C_VSCS_P_SO_NPRIM, AGX3C_VSCS_P_SO_OFF0, AGX3C_VSCS_P_SO_WORDS = AGX3C_VSCS_P_SO_OFF0 + 4 };

#define AGX3C_MAX_CS_BINDINGS 16u
#define AGX3C_CONST_WORDS 64u       /* section 15: the compute constant-data buffer (binding class 6) holds at most this many words (one root-constant pool slot of the UMD's CS buffer) */
struct agx3c_varying { unsigned slot, location, component, mode, cf; };   /* mode 0 smooth, 1 flat, 2 noperspective; cf = the pixel program's cf register (slot = the vertex output slot) */
struct agx3c_result {
   enum agx3c_stage stage;
   uint8_t *code;   size_t code_size;     /* the program: vertex = fetch template + body + output block, pixel = (template +) body, compute = body with the alignment nop. Ends with `end`. */
   uint8_t *record; size_t record_size;   /* render stages: the code record (u16 size, preamble at +0x40, program at +0x80, padded to 0x40; vertex: the base's record with the program replaced); NULL for compute */
   unsigned ninstr;                       /* instructions of code */
   unsigned num_gprs;
   unsigned nbuf;                         /* compute / vertex / pixel: highest buffer slot + 1 (pixel: CBV b<n> is slot 2 + n, agx3_binding.h) */
   unsigned tgmem_bytes, frame_words;     /* compute */
   unsigned local_size[3];                /* compute: numthreads (threads per group); the dispatch's group counts multiply it into the CDM thread counts */
   unsigned nbindings;                    /* compute with compact_slots: the resources the shader uses, one buffer slot each (the kernel's pointer table slot k = U(2k)/8) */
   struct agx3c_cs_binding { unsigned cls, space, reg, slot; } binding[AGX3C_MAX_CS_BINDINGS];   /* cls 0 = SRV (tN), 1 = UAV (uN), 2 = CBV (bN): slot = pointer-table slot (after the descriptor pairs); 3 = SRV texture, 4 = UAV texture (one index space: slot = element of P_tex / P_img), 5 = sampler (slot = element of P_smp), 6 = the constant-data buffer of const_data (slot = pointer-table slot; section 15), 7 = the array-texture clamp words (slot = pointer-table slot, value AGX3_CS_ARR_QWORD of agx3_binding.h; only with AGX3C_ARRAY_CLAMP=1), 10 = the handle words of the RW textures of the compute image atomics (UAVATOM1, only with AGX3C_GG_CSIMGATOM; reg = the pair of words (texture elements 2 reg, 2 reg + 1), slot = pointer-table slot, absolute: the UMD writes the handle value of each word), 9 = the size table (GG5SPEC T.3, slot = pointer-table slot): 16 bytes per entry of binding[] in this array's order, {w, h, depth or layers, levels} of that resource (a buffer: word 0 = bytes (raw / structured) or elements (typed)), 8 = the hidden append / consume counter of UAV uN (a one-word buffer slot, only with AGX3C_GG_CSATOM; GG5SPEC K.1) */
   unsigned const_words;                  /* compute (section 15): words of the kernel's constant-data buffer (local constant tables read with a dynamic index); binding class 6 names its slot. The UMD copies
                                           * const_data into the root-constant pool of that slot (as for root constants); 0 = none */
   uint32_t const_data[AGX3C_CONST_WORDS];
   unsigned load_sampler;                 /* compute with P_tex: element of P_smp that the Load instructions name (= the kernel's sampler count): the UMD puts a default sampler state there [needs evidence: Apple's state for it] */
   unsigned tex_pairs;                    /* compute: descriptor pairs in front of the buffers (agx3_binding.h AGX3_CS_PAIR_*): bit 0 P_tex, bit 1 P_img, bit 2 P_smp; slot k of the table = U(2k) */
   unsigned ustage_end;                   /* compute (IMGSTORE.md 6): highest uniform staging word + 1 the program writes or names as a texture / image-store window (0 = none); the UMD's LDSHDR sizes byte 1 = ustage_end >> 3 */
   unsigned uses_barrier;
   unsigned record_grows;                 /* vertex: the record is larger than the base's (Q27.2) */
   unsigned nouts;                        /* pixel: render targets written (lstcol) */
   unsigned blend_const;                  /* pixel: the equation reads the blend constant: the pipeline's fragment ESL block must load D5 + 0xba0 into U0..U3 and U4..U6 (the r_bl_const block) */
   unsigned ms_loop;                      /* pixel, MSLOOP4: the program has Apple's 4x per-sample loop frame (oracle atom_s4 / scol_s4): the pipeline takes the pass words of the capture g10_ms4_psatom */
   unsigned blend_tile;                   /* pixel: the program reads the tile colour (lldcol): the pass type (FR2 bits 31:29) of the pipeline is 1 = Translucent, and the pipeline needs the blend constants when the key names them */
   unsigned nvarying;  struct agx3c_varying varying[32];   /* pixel: interpolation slots */
   unsigned ps_zero_word;                 /* pixel (INTEGRATION.md 015): the program reads the zero 16-bit half U8/2 of the pixel window (discard frame): the UMD loads the 9-word window */
   unsigned ps_tmask;                     /* pixel (MSAADEC203): bit t = the program writes a component of render target t */
   unsigned ps_depth_out;                 /* pixel (section 19): the program writes depth (op622 frame): the pipeline's pass type is PunchThrough with flag_26 and conservative depth 0 (hardware fact) */
   unsigned ps_gentex;                    /* pixel: textures through the general path (CAPTURE-G-COMPILER.md section 12): fs_tex record (pairs U0/8 texture states, U2/8 samplers, indexed by the t / s register), no coordinate slots; load_sampler = the Load sampler element */
   unsigned bl_ntex, bl_nsmp;             /* BINDLIM (AGX3C_GG_BINDLIM, graphics): the program's texture / sampler array element k is register bl_tex_reg[k] / bl_smp_reg[k] (t / s); 0 = not compacted */
   unsigned char bl_tex_reg[128], bl_smp_reg[16];
   unsigned tex_loc, has_tex;            /* pixel: the template's texture coordinate varying (slots 1, 2) is VARYING_SLOT_VAR0 + tex_loc; has_tex = 1 when the program samples */
   unsigned tex_reg1, smp_reg1;           /* pixel (D3D11-PATH D.25): the template's one sample names t<tex_reg1 - 1> / s<smp_reg1 - 1> (0 = not known); the UMD binds that register's view */
   unsigned ps_uav;                       /* pixel (PSUAV): bit 0 = the program stores to / atomically updates a UAV (side effects), bit 1 = Apple's early-test frame ([earlydepthstencil]: the coverage is tested before the body),
                                           * bit 2 = the late frame (the depth frame writes gl_FragCoord.z after the body: ps_depth_out is set).  Binding class 1 entries: reg = u register, slot = pixel buffer slot (U(2 slot)/8) */
   unsigned ps_img_form;                  /* pixel (PSUAVF, G7IMPLB2): the RW-texture window form: AGX3_PSF_* bits of agx3_binding.h (early: no DepthOut pair; write-only: no read-state pair; atomic; plain image ops); 0 = the CAPIMPL5 form */
   unsigned ps_img;                       /* pixel (PSUAV, CAPIMPL5): the program's RW textures (count); binding class 4 entries: reg = u register, slot = element of the read / write state arrays (U2/8 / U4/8,
                                           * samplers U6/8, CBV b<m> at U(8 + 2m)/8: agx3_binding.h AGX3_PS_IMG_*) */
   unsigned vs_tex;                       /* vertex (CAPIMPL2, AGX3C_GG_CAPIMPL): the program samples: U0/8 = texture-state array, U2/8 = sampler array (Apple's g4_vtex_* vertex window); the vertex buffer pointer, the CBV pairs and
                                           * U8 / U9 sit 4 words up (U4/8 ..); load_sampler = the Load sampler element (= the sampler count, no default slot: g4_vtex_lod C); bl_* = the dense map (BINDLIM) */
   unsigned nlegalized;                   /* hint words the encoder refused and were replaced (frag/compile.py legalize) */
   /* GG6G (GS_CS): the geometry shader's properties for the planner: maxvertexcount, [instance(n)], output primitive (1 point, 2 line strip, 3 triangle strip), streams emitted (bit s), vertices per
    * input primitive; gs_maxv = vertices of one thread (gs_maxvert * gs_invocations), gs_win = index words per thread (Mesa calculate_max_indices of gs_maxv), gs_nrs = record areas per thread
    * (the rasterised stream first, then the SO streams); gs_static[s] = SO primitives of stream s one thread emits when that is a constant, else -1 (then gs_count + prefix_sum + pre_gs run) */
   unsigned gs_maxvert, gs_invocations, gs_out_prim, gs_stream_mask, gs_in_verts, gs_maxv, gs_win, gs_nrs;
   int gs_static[4];
   /* GG6T (HS_CS / DS_CS): the tessellation properties for the planner: domain (0 tri, 1 quad, 2 isoline), partitioning (AGX3C_TS_P_PART values), point output, triangle_ccw output, output
    * control points, cells of an output control point, patch-constant cells, bytes of one patch's HS output (AGX3C key ts_* layout) */
   unsigned ts_domain, ts_part, ts_points, ts_ccw, ts_ncp_out, ts_cp_nout, ts_npc, ts_hs_stride;
   char *listing;                         /* want_listing: the final instructions, one `opN operands` line each (physical registers, flags words with the wait bits); freed by agx3c_result_free */
   char error[512];                       /* set when agx3c_compile fails */
};

/* The signature of a DXIL shader (a DXBC container or the bare program the D3D12 runtime hands a UMD), as dxil-spirv reports it while converting: the semantic names the bare program has but the
 * runtime's register-only signature lacks.  `row` is the D3D signature register (start_row).  Needs the DXIL front end; returns 0 or 1 with `err` filled. */
#define AGX3C_IO_MAX 16
struct agx3c_sig_elem { char name[32]; unsigned index, row, rows, loc; };   /* loc: the location agx3c_key.io_by_semantic gives the element (the NIR varying slot of the key's vout map) */
struct agx3c_sig { int stage; unsigned nin, nout; struct agx3c_sig_elem in[AGX3C_IO_MAX], out[AGX3C_IO_MAX]; };
int agx3c_dxil_probe_io(const void *bin, size_t len, struct agx3c_sig *io, char *err, size_t errsz);

/* 0 = ok, otherwise error (`error` filled, no allocation left). `bin`/`len`: the shader. */
int agx3c_compile(const void *bin, size_t len, enum agx3c_input kind, const struct agx3c_key *key, struct agx3c_result *out);
void agx3c_result_free(struct agx3c_result *r);
/* GG6SPEC 7.2 (AGX3C_GG_SO in key->gg_mask): the passthrough vertex program of the prerast final draw: nout float4 cells per vertex (stride 16 * nout, cell i at 16 * i, cell 0 = SV_Position), every
 * cell fetched as 32-bit words (cell_type[i]: 0 float, 1 uint, 2 sint: no conversion either way) and exported unchanged in the general vertex mode (position, then varying location i - 1).  1 <= nout <= 8 */
int agx3c_compile_passthrough_vs(unsigned nout, const uint8_t *cell_type, const struct agx3c_key *key, struct agx3c_result *out);
/* GG6G (AGX3C_GG_GS in key->gg_mask): the internal kernels of the GS chain, AGX3C_GSK_PREFIX_SUM / AGX3C_GSK_PRE_GS (parameter blocks above; no other key field is read) */
int agx3c_compile_gs_internal(unsigned kind, const struct agx3c_key *key, struct agx3c_result *out);
/* GG6T (AGX3C_GG_TESS in key->gg_mask): the tessellator kernels (tools/agx3c/tess/agx_tess.cl: Microsoft's D3D11 reference tessellator as adapted by Mesa, MIT), one thread per patch, 64 per group,
 * heap slot 0 only, the parameter block AGX3C_TS_P_* at heap byte 0 (= struct agx_tess_params of tools/agx3c/tess/agx_tess_prelude.h; offsets are heap byte offsets):
 *   COUNT: counts[4 * patch] = {indices, points, 0, 0} of the patch (a culled patch: 0, 0); the GS chain's prefix_sum (AGX3C_GSK_PREFIX_SUM, PS_N = patches) makes them inclusive sums;
 *   EMIT: the patch's points ({u, v} 16.16 fixed point, patch, 0: 16 bytes each) at points + 16 * (points before the patch), its u32 indices (triangle / line / point list; an index is the global
 *     point number) at ib + 4 * (indices before the patch).  P_PART = 0 fractional_odd, 1 fractional_even, 2 integer (D3D11 pow2 as integer); P_POINTS = point output; P_CCW = triangle_ccw output */
enum { AGX3C_TSK_TRI_COUNT = 0, AGX3C_TSK_TRI_EMIT, AGX3C_TSK_QUAD_COUNT, AGX3C_TSK_QUAD_EMIT, AGX3C_TSK_ISOLINE_COUNT, AGX3C_TSK_ISOLINE_EMIT, AGX3C_TSK_QUAD_EMIT_IDX, AGX3C_TSK_N };
enum { AGX3C_TS_P_COUNT = 0, AGX3C_TS_P_BASE, AGX3C_TS_P_FACTORS, AGX3C_TS_P_FSTRIDE, AGX3C_TS_P_COUNTS, AGX3C_TS_P_POINTS, AGX3C_TS_P_IB, AGX3C_TS_P_PART, AGX3C_TS_P_POINTS_MODE, AGX3C_TS_P_CCW,
       AGX3C_TS_P_WORDS };
int agx3c_compile_tess_internal(unsigned kind, const struct agx3c_key *key, struct agx3c_result *out);
/* GG6T: the HS_CS parameter block: patches of the launch, first patch, input patches per draw instance, VS records per instance, heap byte offsets of the VS records and of the HS outputs;
 * the DS_CS one: points of the launch, first point, heap byte offsets of the points (struct agx_tess_point), of the HS outputs and of the DS records (ts_nout cells per point) */
enum { AGX3C_HS_P_COUNT = 0, AGX3C_HS_P_BASE, AGX3C_HS_P_PPI, AGX3C_HS_P_NVERT, AGX3C_HS_P_VSOUT, AGX3C_HS_P_OUT, AGX3C_HS_P_WORDS };
enum { AGX3C_DS_P_COUNT = 0, AGX3C_DS_P_BASE, AGX3C_DS_P_POINTS, AGX3C_DS_P_HSOUT, AGX3C_DS_P_OUT, AGX3C_DS_P_WORDS, AGX3C_DS_P_IB = AGX3C_DS_P_WORDS /* GG6T2: ts_ds_ib only */ };
/* build stamp (agx3c_stamp.c): "AGXBUILD <branch> <commit> <date> h3c=<hash of this header> lib", and the hash alone; the UMD compares the hash with its own copy of this header */
const char *agx3c_build_stamp(void);
const char *agx3c_header_hash(void);

#ifdef __cplusplus
}
#endif
#endif
