// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3_binding.h: the binding contract between the AGX3 shader back end (tools/agx3c/be) and the D3D12 UMD (a development stream, win/gpu/agxumd).
 *
 * The UMD includes this header (add tools/agx3c/be to its include path, or copy it verbatim) and
 *   - fills a `struct agx3_pipeline_key` before it calls `agx3_compile_shader_key` (be/agx3_ir.h),
 *   - writes the uniform words below into the stage's preloaded uniform window (the ESL uniform table of the draw) with the values named here.
 * Nothing in this contract has run on hardware: each line says what proves it (P = captured in an Apple-compiled shader, H = hardware-passed form, U = our choice, unproven).
 *"Back end gaps". */
#ifndef AGX3_BINDING_H
#define AGX3_BINDING_H

/* ------------------------------------------------------------------ vertex stage: preloaded uniforms ------------------------------------------------------------------
 * Uniform words are 32 bits, U<n>/8 is the pair U<n>, U<n+1> holding a 64-bit GPU virtual address, low word first.
 *   U0/8   vertex buffer 0 base VA (the fetch template of the captured vs_main: `imadd32 R0_R1 = vid * stride + U0/8`; P+H: r_tri replay PASS). Present when the program has attribute inputs.
 *   U2/8, U4/8, U6/8   CBV slot 0, 1, 2: the GPU VA of the constant buffer (root CBV: the VA in the root parameter; descriptor-table CBV: the UMD resolves the descriptor to its
 *                      VA at draw time; arrays of CBVs / dynamic indexing are refused). Read with the device-load forms (lddev, `U<2k>/8` + index register + byte offset, the form of
 *                      the hardware-passed vs_buf / compute kernels: H for the load form, U for "a constant buffer is such a pointer"; P: Apple's vs_main reads buffer(0) exactly so).
 *   U8/4   first vertex: StartVertexLocation (non-indexed) or BaseVertexLocation (indexed), as u32. Read only when the shader subtracts it (SV_VertexID zero base, see below). U.
 *   U9/4   base instance: StartInstanceLocation, u32 (P: Apple's vs_inst / vs_binst read the base instance as one preloaded uniform word, `iadd32 R4 = U4/4 + SR_INSTID`; the register number is
 *          chosen by Apple's driver per shader, ours is fixed here). U.
 * The output staging registers U0..U7 are written only by the output block at the end of the program (the captured copies), after every read of the preloaded words.
 */
#define AGX3_VS_UNI_VBUF0        0u
#define AGX3_VS_CBV_SLOTS        3u            /* b0..b2 of register space 0 */
#define AGX3_VS_UNI_CBV(n)       (2u + 2u * (n))   /* uniform word number of the VA pair of CBV slot n */
#define AGX3_VS_UNI_FIRST_VERTEX 8u
#define AGX3_VS_UNI_BASE_INSTANCE 9u
/* buffer slot numbers of the back end (`U(2 * slot)/8`): slot 0 = vertex buffer / first storage buffer, CBV register bN -> slot 1 + N */
#define AGX3_CBV_BUFFER_SLOT(n)  (1u + (n))

/* ------------------------------------------------------------------ vertex stage: system values ------------------------------------------------------------------
 * SR_VERTEXID = the vertex index INCLUDING the base vertex (P: r3_basevertex, baseVertex 3, indices 0,1,2 fetch vertices 3,4,5 with a shader that only reads SR_VERTEXID).
 * SR_INSTID   = the instance index counted from 0, WITHOUT the base instance (P: r3_baseinst: `iid - base_instance` is `int2flt SR_INSTID`; the instance_id value is SR_INSTID + base).
 * NIR load_vertex_id (non-zero-based, like Vulkan's VertexIndex) = SR_VERTEXID; load_instance_id (zero-based: Mesa's definition; Vulkan's InstanceIndex is `load_instance_id + load_base_instance`
 * by nir_lower_system_values) = SR_INSTID; load_first_vertex = U8/4; load_base_instance = U9/4.
 * D3D12: the DXIL front end (dxil-spirv) turns SV_VertexID into `load_vertex_id - load_first_vertex` and SV_InstanceID into `load_instance_id - load_base_instance`, so the D3D value is
 * zero based; the UMD only has to supply U8 / U9 (a draw without base values writes 0). */

/* ------------------------------------------------------------------ fragment stage: texture / sampler ------------------------------------------------------------------
 * One texture + one sampler per program (the captured fs_tex block: SRV t0 and sampler s0; H: g12 textured fragment, nearest and linear, PASS #1460).
 * The descriptors are not in the program: the fragment ESL block loads D5+0xb80 = { texture-state array pointer, sampler array pointer } (P #1313). The UMD writes them when it creates the
 * descriptors (D3D12 SRV / sampler descriptor heap entries ARE these records):
 *   texture state, 32 bytes (compute format, `texfmt.build_state` reproduces 44 of 44 captured states byte for byte): word0 byte0 = type (0x22 2-D) + format bits, byte1 = format low byte,
 *   read swizzle bits 16..27 (0x688 RGBA), base address >> 4 in w2 / w3 low 12 bits, w3 bit 31 (compressed), tag plane address in w4 / w5 (P #1016 #1202 #1203 #1327).
 *   sampler state, 8 bytes at stride 0x20: lod 0..19, aniso 20..22, mag linear 23, min linear 25, mip nearest 27 / linear 28, wrap S/T/R 29..37 (P #1314 #1768; H nearest / linear).
 * Texture slot and sampler slot of the shader are the fixed slot 0 of both arrays.  Unknown: texture slots > 0, descriptor arrays, 3-D / cube / array / lod forms (captures exist, no template).
 * Varying slots: the texture coordinate varying always takes interpolation slots 1, 2 (the template's), whatever its location; the other varyings of the pixel shader take slots
 * 3, 4, ... in (location, component) order (agx3_shader_info.frag_slot_base = 2; the JSON `varyings` of `agx3c fragment` carry the final slot numbers). */
#define AGX3_PS_TEX_SLOT         0u
#define AGX3_PS_TEX_COORD_SLOTS  2u
/* TEXOPS (AGX3_GG_TEXOPS): a pixel-shader size query reads words of texture state t<n> as `load_ubo` of block AGX3_PS_TSTATE_UBO, byte offset 32 * n + 4 * word, lowered to the device load
 * `U0/8 + offset` (the texture-state array pair, AGX3_PS_TEX_SLOT): Apple's preamble reads the same words (oracle ./scratch/texops/orc/sq: op13570 at +0x0 / +0x10 of state n). */
#define AGX3_PS_TSTATE_UBO       0x7000u
/* PSIMGSZ (AGX3_GG_PSIMGSZ, UAV.md): the size query of a pixel RW texture reads the words of its READ state (the same 32-byte layout, Apple's preamble arithmetic, UAV-DECODE section 2.1) as `load_ubo` of
 * block AGX3_PS_IMGST_UBO, byte offset 32 * k + 4 * word (k = the texture's rank among the RW textures); the back end turns it into the device load from the read-state pair of the window (c->u_tex). */
#define AGX3_PS_IMGST_UBO        0x7001u

/* ------------------------------------------------------------------ fragment stage: constant buffers (PS CBV) ------------------------------------------------------------------
 * A pixel shader that reads a constant buffer reads it like the vertex stage does: the GPU VA of the buffer is a pair in the preloaded fragment uniform window and the program device-loads
 * from `U<2k>/8 + offset` (lddev, the form of the hardware-passed vs_buf / compute kernels).  The fragment window is U0..U7:
 *   U0..U3  the first four words loaded by the fragment ESL block from [D5 + 0xb80] (P: every captured fragment block that has a window: r_tex_*: texture-state array VA U0/8, sampler array VA U2/8;
 *           r_bl_const: the blend constant colour; plain programs without any: no window at all)
 *   U4..U7  four words loaded from the ETAB record `fs_const` + 0x20 (P: r_tex_cube, fs_const record 0x80 bytes, ESL pair r14 -> record + 0x20, `rld r14 <- [r14] n=4`, moves U4..U7 = r14..r17).
 *           OURS: U4/8 = CBV b0, U6/8 = CBV b1 (two root CBVs at most, the one hardware-shaped 4-word table).
 * What a capture proves and what it does not: the ESL shape (pair, rld n=4, 8 moves) is P (r_tex_cube); a fragment program reading a device pointer from that window is U (no capture: Q24.2,
 * settled by the macOS captures g_c_fsbuf / g_c_fsbuf_off / g_c_fsmixed of CAPTURE-GAPKIT.md, which show where Apple puts a fragment buffer pointer and how the program reads it).
 * Slot arithmetic of the back end: buffer slot k = U(2k)/8, so CBV b<n> of a pixel shader is buffer slot 2 + n. */
#define AGX3_PS_CBV_SLOTS        2u
#define AGX3_PS_CBV_FIRST_SLOT   2u
#define AGX3_PS_UNI_CBV(n)       (4u + 2u * (n))        /* uniform word number of the VA pair of pixel CBV slot n */
#define AGX3_PS_CBV_BUFFER_SLOT(n) (AGX3_PS_CBV_FIRST_SLOT + (n))
#define AGX3_PS_UNI_WORDS        8u
/* BINDLIM (AGX3C_GG_BINDLIM, BINDLIM.md): constant buffers b0..b13 of both stages.  Apple's G17X compiler keeps buffer(n) at U(2n)/8 in both stages (oracle cb14: b13 dynamic = U26/8).
 * Ours keeps the old cells and appends: vertex b3..b13 = U10/8..U30/8 (slot n + 2, behind U8 / U9), pixel b2..b13 = U8/8..U30/8 (slot 2 + n, the 32-word pixel window of Apple's dwm9lit form). */
#define AGX3_BL_CBV_SLOTS        14u
#define AGX3_BL_VS_CBV_BUFFER_SLOT(n) ((n) + 2u)        /* n >= 3 */
#define AGX3_BL_VS_UNI_CBV(n)    (2u * ((n) + 2u))     /* n >= 3: U10 .. U30 */
#define AGX3_BL_UNI_WORDS        32u                   /* both windows: U0..U31 */
/* PSUAV (AGX3C_GG_PSUAV, PSUAV.md): pixel-shader UAV buffers u<n> (raw / structured).  The DXIL front end gives them the SSBO binding AGX3_PS_UAV_BIND0 + n; the pixel front end then puts each UAV,
 * in register order, into the first pixel CBV cell b<m> the program does not read (its own CBVs and the constant-data buffer keep their cells): buffer slot 2 + m = the pair U(4 + 2m)/8.  Cells b0 / b1
 * are the 8-word window (U4..U7), b2..b13 the 32-word window of BINDLIM (fs_xl).  Apple's form is the same (a device pointer pair of the fragment window, read and written with the compute stdev / lddev /
 * atomic forms: oracle fs_store / fs_ldst / fs_hist, rows capg_rows_psuav.tsv); the cell numbers are ours (Apple: buffer(n) at U(2n)/8 or U(2n + 2)/8 behind its DepthOutBlock pointer). */
#define AGX3_PS_UAV_BIND0        64u
#define AGX3_PS_UAV_MAX          8u
/* CAPIMPL5 (AGX3C_GG_PSUAV, CAPIMPL5.md): a pixel shader with RW textures (RWTexture2D u<n>) takes Apple's late-frame window of g4_psuav_tex (C; oracle fs_pst = the capture byte for byte):
 *   U0/8 = D5 table entry 0 (Apple's DepthOutBlock pointer; our program does not read it), U2/8 = the read-state array, U4/8 = the write-state array, U6/8 = the sampler array
 *   (element 0 the default sampler, element 1 the Load sampler: the program has no sampler of its own).  RW texture u<n> = element k of both state arrays, k = its rank among the
 *   program's RW textures in register order (Apple: texture(0), texture(1) of fs_pst).  The CBV cells move up by two: CBV b<m> = cell m + 2 = the pair U(8 + 2m)/8 (b0..b11), and the
 *   UAV buffers take the free cells from cell 2 on (cells 0 / 1 = U4..U7 hold the write states and samplers).  Not with SRV textures / samplers or the constant-data buffer (refused). */
#define AGX3_PS_IMG_MAX          8u
#define AGX3_PS_IMG_CELLS        2u                     /* pixel CBV cells 0, 1 (U4..U7) taken by the write-state and sampler pairs */
#define AGX3_PS_IMG_U_TEX        2u
#define AGX3_PS_IMG_U_IMG        4u
#define AGX3_PS_IMG_U_SMP        6u
#define AGX3_PS_IMG_LOAD_SMP     1u
/* G7IMPLB2 (AGX3C_GG_PSUAVF, G7DECB section 2a; captures g7_psuav_r32s_early / _uavonly C): the pairs of the window are {DepthOut block (late forms only), read states (a program that loads), write states, samplers}.
 * Early-test program: U0 read, U2 write, U4 samplers (g7_psuav_r32s_early); write-only late program: U0 block, U2 write, U4 samplers (g7_psuav_uavonly); early + write-only: U0 write, U2 samplers (I, the two
 * captured drops composed).  The CBV cells follow the last pair: b<m> = U(2 npairs + 2m)/8.  Image atomics: U0 block, U2 = the encoder-wide state table (read at +0x20 i, write at +0x200 + 0x20 i), U4 samplers
 * (g7_psuav_cmpx); the compiler still refuses them (the op16257 reduction shape is not modelled), the form bit is reported for the UMD. */
#define AGX3_PSF_EARLY           1u
#define AGX3_PSF_WONLY           2u
#define AGX3_PSF_ATOMIC          4u
#define AGX3_PSF_PLAIN           8u
#define AGX3_PSF_DROPS(f)        ((((f) & AGX3_PSF_EARLY) ? 1u : 0u) + (((f) & AGX3_PSF_ATOMIC) || ((f) & AGX3_PSF_WONLY) ? 1u : 0u))   /* pairs dropped from the four of the CAPIMPL5 window (an atomic program keeps block + table + samplers) */
/* OITCHAIN part B (OITB-DECODE B1): bits 8..15 of ps_img_form (ATOMIC form only, behind the bit): the pair index of the highest CBV / UAV cell of the pixel window; the atomic's handle words sit at 2 * (max(table pairs - 1, it) + 1) + k
 * (oracle fs_result: one buffer, handle U8; fs_oit: CBV + three buffers, handle U14).  0 = none (the handle words follow the samplers). */
#define AGX3_PSF_PAIRS_SHIFT     8u
#define AGX3_PSF_PAIRS(f)        (((f) >> AGX3_PSF_PAIRS_SHIFT) & 0xffu)
#define AGX3_PS_ETAB_TABLE_OFF   0x20u                  /* the 4 CBV words sit at +0x20 of the fs_const ETAB record (P: r_tex_cube) */


/* ------------------------------------------------------------------ compute stage: texture / image / sampler descriptor pairs (E1, CAPTURE-G-COMPILER.md sections 8 / 9 / 10) ------------------------------------------------------------------
 * The compute ESL pointer table is [descriptor pairs][buffers][raw argument slots]; slot k = the uniform pair U(2k)/8. Each descriptor pair is present only when the kernel needs it, in this order
 * (corrected against 137 oracle programs, section 9.2, and the oracle kernels k1..k13 of section 10):
 *   P_tex  = the texture-state array pointer (32-byte states, texfmt.build_state), if any texture is read / sampled, or a RW texture is read (the read of a RW texture goes through the TEXTURE pair)
 *   P_img  = the image-state array pointer, if any RW texture is written (the image-state layout is NOT decoded: c2_twr_* captures hold it)
 *   P_smp  = the sampler-state array pointer (8-byte states at stride 0x20), whenever P_tex or P_img is present (Apple keeps the pair for a Load-only or a write-only kernel too)
 *   then buffer slots (SRV / UAV / CBV in declaration order, agx3c_dxil.c compact mode), then raw argument slots.
 * Apple's numbers: tex only U0 tex, U2 smp, U4 buffer(0) (AverageLuma, k1); tex + img: U0 tex, U2 img, U4 smp, U6 buffer(0) (k6, k7); img only: U0 img, U2 smp, U4 buffer(0) (DoFDebugRed).
 * Instruction operands are triples (pair, #0, #index). SRV textures and RW textures share ONE index space (Metal's [[texture(n)]]): P_tex[i] / P_img[i] are the states of resource i; samplers
 * have their own index space. agx3c_result.binding[] lists class 3 (SRV texture) / 4 (RW texture) with that index and class 5 (sampler) with the sampler index; tex_pairs says which pairs exist.
 * Staging windows (section 10; INTEGRATION.md 015): coordinate pairs rotate over U0 / U2, the words Apple stages in (oracle cstexread_cs: `copy U0/4, U1/4`, then the Load with the window
 * U0/8; U0/8 is the texture pair AND the coordinate window: the texture / sampler operands name the descriptor arrays, they do not read the staged words). Hardware (M2-PREP 54): cstexread
 * with our U16/U17 staging FAILED, Apple's program with U0/U1 behind the same state PASSED (AGXUMD_SHADER_OVERRIDE); the pixel side showed the same for U16 (M2-PREP 48). Why U16 does not
 * work with our state is open (Apple's own g_k_tex stages at U16: a state field we do not set is the candidate). The image-write window is still U24/32 (= U24..U31: x, y, v0, v1, -, -, v2,
 * v3; Apple: U0/32), unproven (csimgwrite is refused before it). */
/* Threadgroup base word (section 14): a kernel with threadgroup memory has one more pointer-table qword behind its slots, written 0 by the UMD (agxumd_cs.c `tgslot`, the kernel table's
 * cfg.tgslot: ptr[nbuf] = 0); it is the uniform pair U(2 * max(nslots, 2)). Its low 16-bit half is the threadgroup base `U<k>/2` of the threadgroup atomics (op12636, Apple's form: the word
 * after the buffer pointers, U6 / U9 / U12 / U35 in the oracle programs). Value 0 = the start of the kernel's threadgroup memory, the address our op13231 / op14203 use without a base.
 * P: the operand form (6 gpudb rows); U: the value 0 (Apple's driver fills the word, value not seen); no hardware run. */
#define AGX3_CS_UNI_TGBASE(nslots) (2u * ((nslots) < 2u ? 2u : (nslots)))
/* Array-texture clamp words (section 15 item 5; HYPOTHESIS of section 14.4, compiled only with AGX3C_ARRAY_CLAMP=1): a kernel that Loads from a 2-D array texture has one more pointer-table
 * slot behind its buffers (binding class 7; the threadgroup qword, if any, follows it) holding U<a> = AGX3_CS_ARR_XWORD (the layer clamp of the 16-bit pack and the x that makes an
 * out-of-range layer read outside the texture) and U<a+1> = AGX3_CS_ARR_LAYER_MAX (the largest layer index; above it x is replaced). Apple keeps the same two words right behind its
 * pointer table (oracle s13 h1..h3: U6/4 + U7/2 high half, one set for every texture of the kernel), values unread. Gate: CAPTURE-G-COMPILER.md section 15 gate e. */
#define AGX3_CS_ARR_XWORD      0xffffu
#define AGX3_CS_ARR_LAYER_MAX  2047u
#define AGX3_CS_ARR_QWORD      ((uint64_t)AGX3_CS_ARR_LAYER_MAX << 32 | AGX3_CS_ARR_XWORD)
#define AGX3_CS_PAIR_TEX 1u
#define AGX3_CS_PAIR_IMG 2u
#define AGX3_CS_PAIR_SMP 4u
#define AGX3_CS_UWIN_COORD0 0u
#define AGX3_CS_UWIN_NCOORD 2u
#define AGX3_CS_UWIN_IMG 24u      /* the csw3 image-store window (AGX3C_IMGST_OLD); the default is Apple's U(8k)/32 (agx3_isel.c, IMGSTORE.md 6) */
/* pixel programs (general texture path): the coordinate windows U0/8, U2/8 (Apple's and the fs_tex template's staging words; agx3_isel.c next_coord_window) */
/* INTEGRATION.md 026: the discard frame's fourth source (op10713 / op10693) is the 16-bit half 0x0100.  Apple's driver gives it from the pipeline's constant block: the word at
 * D-heap +0x160 the pixel ESL loads is 0x00000100 in g_c_discard (read as U7/2) and g_c_discard_vary (U3/2); it is the select's value for a pixel that is KEPT (0 kills: M2-PREP 62 / 65,
 * every pixel discarded with 0).  Our compiler loads it with ldimm into a register and reads the low half: no uniform word is involved (the U8 zero word of 015 is gone). */
#define AGX3_PS_DISCARD_KEEP 0x100u
#define AGX3_PS_UWIN_COORD0 0u
#define AGX3_PS_UWIN_NCOORD 2u

#include <stdint.h>

/* ------------------------------------------------------------------ fragment stage: blending ------------------------------------------------------------------
 * Blending is not fixed-function state on this GPU: a blending pipeline is a different PIXEL PROGRAM that reads the tile colour (lldcol), blends and stores it (lstcol); the pipeline's
 * pass type (FR2 bits 31:29) becomes 1 (Translucent) and, when the equation names the blend constant, the fragment ESL block carries one more address pair (macOS corpus r_bl_*, 11 families;
 *  The compiler builds the program from the key below.
 *   program shape (P: every r_bl_* program):  pixwait #1 #0x200; pixwait #2 #0x8; lldcol Rt (rgba8: op12999, mask #0xf0; flags 0x2000800040 = token 8 + bit 37 + 0x40); the shader body;
 *   per colour pair `unpackflt` (mode #4 = unorm8: low / high half of Rt -> r,g / b,a as f32); the blend arithmetic (f32add / f32mul / f32fma / fsel); the usual packflt pairs;
 *   pixwait #2 #0x4; lstcol; pixrel #0x20c; end.  The interpolation multiplies are op3184 (the 12-byte form of the f32mul with the slot token) in these programs, op3248 elsewhere.
 * Values are the D3D12_BLEND / D3D12_BLEND_OP numbers (the UMD's scene state holds the DDI values, which are the same numbers).  Only render target 0 with the rgba8 / bgra8 unorm formats,
 * the full write mask, no logic op; src1 factors read SV_Target1 of the pixel shader.  Everything else is refused by the compiler with a reason.
 * Blend constants (BLEND_FACTOR / INV_BLEND_FACTOR): the compiler reads U4 / U5 / U6 (= red, green, blue, P: r_bl_const `f32fma ... U4/4`) and U7 (alpha, O round 28); the fragment ESL block of the
 * capture loads 4 floats at D5 + 0xba0 into U0..U3 and a short tail copies the saturated red / green / blue into U4 / U5 / U6.  The pixel window U4..U7 of the constant
 * buffer contract above and the blend constant window are the same words: a program has one or the other (the compiler refuses both). */
enum agx3_blend_factor {
   AGX3_BF_ZERO = 1, AGX3_BF_ONE = 2, AGX3_BF_SRC_COLOR = 3, AGX3_BF_INV_SRC_COLOR = 4, AGX3_BF_SRC_ALPHA = 5, AGX3_BF_INV_SRC_ALPHA = 6, AGX3_BF_DEST_ALPHA = 7,
   AGX3_BF_INV_DEST_ALPHA = 8, AGX3_BF_DEST_COLOR = 9, AGX3_BF_INV_DEST_COLOR = 10, AGX3_BF_SRC_ALPHA_SAT = 11, AGX3_BF_BLEND_FACTOR = 14, AGX3_BF_INV_BLEND_FACTOR = 15,
   AGX3_BF_SRC1_COLOR = 16, AGX3_BF_INV_SRC1_COLOR = 17, AGX3_BF_SRC1_ALPHA = 18, AGX3_BF_INV_SRC1_ALPHA = 19, AGX3_BF_ALPHA_FACTOR = 20, AGX3_BF_INV_ALPHA_FACTOR = 21
};
enum agx3_blend_op { AGX3_BO_ADD = 1, AGX3_BO_SUBTRACT = 2, AGX3_BO_REV_SUBTRACT = 3, AGX3_BO_MIN = 4, AGX3_BO_MAX = 5 };
#define AGX3_PS_UNI_BLEND_R      4u                     /* U4 / U5 / U6: saturated blend constant red / green / blue (P) */
#define AGX3_PS_UNI_BLEND_A      7u                     /* U7: blend constant alpha (O, P9HANG round 28: Apple's G17X compiler reads the raw constants r, g, b, a from U4..U7, bc_tex_full / bc_tex2) */
#define AGX3_D5_BLEND_CONST_OFF  0xba0u                 /* D5 offset of the four f32 blend constants of the first launch (P: r_bl_const; 0xb80 + 0x20 * launches in general) */

struct agx3_blend {
   uint8_t enable;              /* 0: blending off (a write mask still applies) */
   uint8_t op, op_alpha;        /* AGX3_BO_* */
   uint8_t src, dst, src_alpha, dst_alpha;   /* AGX3_BF_* */
   uint8_t write_mask;          /* bit 0 red .. bit 3 alpha; 0 is taken as 0xf (an untouched key) */
};

/* ------------------------------------------------------------------ pipeline key (item 4) ------------------------------------------------------------------ */
enum agx3_rt_format {
   AGX3_RTF_NONE = 0,         /* not a fragment compile / no colour target */
   AGX3_RTF_RGBA8_UNORM,      /* P+H: r_tri / r2_t0 replay byte-exact */
   AGX3_RTF_BGRA8_UNORM,      /* P+H: r_fmt_bgra8: the code is the rgba8 code, the swizzle is in the render-target descriptor (b2_bgra8 PASS) */
   AGX3_RTF_RGBA8_SNORM,      /* P: r3_fmt_rgba8snorm, packflt mode #0x5 */
   AGX3_RTF_RGBA8_SRGB,       /* P: r_fmt_srgb8, packflt modes #0x10 (r, g) / #0x11 (b, a) */
   AGX3_RTF_R8_UNORM,         /* P: r_fmt_r8, packflt 10245 + lstcol 13963 mask #0x10 */
   AGX3_RTF_RG8_UNORM,        /* P: r_fmt_rg8, packflt 10246 + lstcol 13963 mask #0x30 */
   AGX3_RTF_RGBA32_FLOAT,     /* P: r_fmt_rgba32f, no pack, lstcol 14019 mask #0xf2 on R0_R1_R2_R3 */
   AGX3_RTF_BGRA8_SRGB,       /* H: composite of AGX3_RTF_RGBA8_SRGB and AGX3_RTF_BGRA8_UNORM (no capture of the pair) */
   AGX3_RTF_RGBA16_FLOAT,     /* P: r_fmt_rgba16f, f16fma x4 + lstcol 13987 mask #0xf1 on R0_R1 */
   AGX3_RTF_RG16_FLOAT,       /* P: r_fmt_rg16f, f16fma x2 + lstcol 13971 mask #0x31 */
   AGX3_RTF_R16_FLOAT,        /* P: r_fmt_r16f, f16fma + lstcol 13963 R0L mask #0x11 */
   AGX3_RTF_R32_FLOAT,        /* P: r_fmt_r32f, no pack, lstcol 13995 mask #0x12 */
   AGX3_RTF_R32_UINT,         /* P: r3_fmt_r32uint, lstcol 13995 mask #0x12 */
   AGX3_RTF_RGB10A2_UNORM,    /* P: r_fmt_rgb10a2, packflt 14568 mode #8 + lstcol 13995 mask #0x12 */
   AGX3_RTF_A8_UNORM,         /* P9HANG round 21a: the r8 storage; the pixel's alpha is the stored channel, the blend uses the alpha equation (D3D A8_UNORM: Metal A8Unorm writes alpha) */
   /* GG3R R.3 (oracle probes ./scratch/gg3spec/probes/rtfmt, rows capg_rows_gg3r.tsv): the epilogues that need no half-merge (the 8 / 16-bit integer formats: INTRT below; 565 / 5551 / 4444 are not here) */
   AGX3_RTF_R8_SNORM,         /* O: R8Snorm: op10245 mode #5 + lstcol 13963 #0x10 */
   AGX3_RTF_RG8_SNORM,        /* O: RG8Snorm: op10246 mode #5 + lstcol 13963 #0x30 */
   AGX3_RTF_R8_UINT,          /* O: R8Uint (INTRT v_R8Uint): op12289 umin #0xff, op454, lstcol 13963 #0x10 */
   AGX3_RTF_R8_SINT,          /* O: R8Sint: as r8_uint */
   AGX3_RTF_R16_UNORM,        /* O: R16Unorm: op10245 mode #6 + lstcol 13963 #0x11 */
   AGX3_RTF_R16_SNORM,        /* O: R16Snorm: mode #7 */
   AGX3_RTF_R16_UINT,         /* O: R16Uint (INTRT v_R16Uint): op12300 umin 0xffff, lstcol 13963 #0x11 */
   AGX3_RTF_R16_SINT,
   AGX3_RTF_RG16_UNORM,       /* O: RG16Unorm: op10257 mode #6 + lstcol 13971 #0x31 */
   AGX3_RTF_RG16_SNORM,       /* O: RG16Snorm: mode #7 */
   AGX3_RTF_RGBA16_UNORM,     /* O: RGBA16Unorm: two op10257 + lstcol 13987 #0xf1 */
   AGX3_RTF_RGBA16_SNORM,
   AGX3_RTF_R32_SINT,         /* O: R32Sint: lstcol 13995 #0x12 */
   AGX3_RTF_RG32_FLOAT,       /* O: RG32Float: lstcol 14003 R0_R1 #0x32 */
   AGX3_RTF_RG32_UINT,
   AGX3_RTF_RG32_SINT,
   AGX3_RTF_RGBA32_UINT,      /* O: RGBA32Uint: lstcol 14019 #0xf2 (as rgba32f) */
   AGX3_RTF_RGBA32_SINT,
   AGX3_RTF_RG11B10_FLOAT,    /* O: RG11B10Float: op14567 mode #0xe + lstcol 13995 #0x12 */
   /* INTRT (oracle ./scratch/intrt/probes, rows capg_rows_intrt.tsv): integer targets of two to four 8 / 16-bit channels.  The clamp and the merge are per pixel (flat-varying probes); GG3R's
    * constant-buffer probes showed them hoisted into the uniform preamble, which is all the "merge in the preamble" was */
   AGX3_RTF_RGBA8_UINT,       /* O: RGBA8Uint: op12289 umin #0xff per channel, op15359 byte merge of two halves x2, lstcol 13971 #0xf0 */
   AGX3_RTF_RGBA8_SINT,       /* O: RGBA8Sint: op12289 smin #0x7f, op12300 smax -128, op454 & 0xff, op15359, lstcol 13971 #0xf0 */
   AGX3_RTF_RG8_UINT,         /* O: RG8Uint: clamp, op454, op15359, lstcol 13963 #0x30 */
   AGX3_RTF_RG8_SINT,
   AGX3_RTF_RG16_UINT,        /* O: RG16Uint: op12300 umin 0xffff, op610 high-half copy, lstcol 13971 #0x31 */
   AGX3_RTF_RG16_SINT,        /* O: RG16Sint: op12300 smin 0x7fff / smax -0x8000 */
   AGX3_RTF_RGBA16_UINT,      /* O: RGBA16Uint: two pairs, lstcol 13987 #0xf1 */
   AGX3_RTF_RGBA16_SINT,
   AGX3_RTF_RGB10A2_UINT,     /* O: RGB10A2Uint: Apple's program is RGBA16Uint's (lstcol 13987 #0xf1 of four 16-bit values: the tile format packs) */
   AGX3_RTF_COUNT
};

#define AGX3_MAX_RT 8u
/* round 21a: a texel buffer (Buffer<T> SRV) is read as a linear 2-D texture of this many texels a row (the compiler splits the index, the UMD builds the state) */
#define AGX3_TEXBUF_WIDTH_LOG2 12u
#define AGX3_TEXBUF_WIDTH (1u << AGX3_TEXBUF_WIDTH_LOG2)
/* flags of the key (section 19) */
#define AGX3_PK_MIXED_RT 0x2u         /* GG3R R.2: allow render targets of different formats / gaps in rt_format[] (the mixed-target epilogue); without it the old refusal stays */
/* MSAAFIX3 (UMD bit AGX_GG_MSAAFIX3; set by the UMD only with that bit): AGX3_PK_A2C = alpha to coverage of a single-sample pipeline (D3D: the alpha test at 0.5 on SV_Target0.a, compiled as the
 * discard frame); AGX3_PK_SMASK = the coverage frame of Apple's [[sample_mask]] output (r3_ms4_smask) with the mask AGX3_PK_SMASK_BITS(flags) = the pipeline's D3D sample mask (OMSetBlendState) AND a
 * constant SV_Coverage output of the shader; without AGX3_PK_SMASK an SV_Coverage output stays refused */
#define AGX3_PK_A2C 0x4u
#define AGX3_PK_SMASK 0x8u
#define AGX3_PK_SMASK_OUT 0x10u       /* the frame only when the shader writes SV_Coverage (the pipeline's mask is full: AGX3_PK_SMASK_BITS = all samples) */
#define AGX3_PK_SMASK_SHIFT 16u
#define AGX3_PK_SMASK_BITS(f) (((f) >> AGX3_PK_SMASK_SHIFT) & 0xffu)
/* MSCOLOR (UMD bit AGX_GG_MSAA; set by the UMD only with that bit): the render target's sample count (2, 4 or 8) in bits 24..27 of the flags; 0 = single sample (the key bytes of every 1x pipeline).  A multisample
 * pixel program reads the coverage (rld SR_CVGINFO) and stores the colour with the coverage form of lstcol (op13973 / 13965 / 13989 / 13997 / 14021 = the 1x id + 2, the coverage half as an extra source; M1 oracle
 * fs_col_s2 / s4, capg_rows_mscolor.tsv).  8x: the form is the one of 2x and 4x (the oracle device has no 8x: inferred) */
#define AGX3_PK_SAMPLES_SHIFT 24u
#define AGX3_PK_SAMPLES(f) (((f) >> AGX3_PK_SAMPLES_SHIFT) & 0xfu)
#define AGX3_PK_NO_DEPTH_OUT 0x1u     /* the pipeline has no depth buffer or its depth test is off: an SV_Depth output has no effect (D3D) and the compiler drops it (no op622 frame, no PunchThrough) */
struct agx3_pipeline_key {
   enum agx3_rt_format rt_format[AGX3_MAX_RT];   /* per colour target; AGX3_RTF_NONE for unused targets (several targets: one rgba8-class format, CAPTURE-G-COMPILER.md section 19) */
   uint32_t flags;                     /* AGX3_PK_* */
   struct agx3_blend blend;            /* render target 0 (blending / write mask); all zero = no blending, full mask */
   /* GG3B (AGX_GG_MRT extended): blending / write mask of the render targets 1..7 (entry 0 is not used: `blend` is target 0).  Honoured only with AGX3_PK_MIXED_RT and several targets
    * (the mixed-target epilogue: every blended target reads its own tile bytes with `lldcol` at its tile offset behind its own wait group, oracle ./scratch/gg3b/probes m2_* m3_* m4_*); without the flag a
    * blending / partial-mask entry is refused as before ("blending of a render target other than 0") */
   struct agx3_blend blend_t[AGX3_MAX_RT];
};

#endif
