// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_m2.h - the M2 shader pack: the one shader pair of d3d12tri.exe and the data the UMD needs to draw with it.  Portable C.
 *
 * WHAT THIS IS (and is not).  The D3D12 runtime hands CreateVertexShader / CreatePixelShader the DXIL containers dxc made from win/gpu/agxumd/m2/m2_vs.hlsl and m2_ps.hlsl.  Our compiler cannot compile
 * m2_vs.hlsl: it refuses "vertex intrinsic load_vertex_id" (checked on the host, M2-PREP.md section 2).  The pack therefore ALIASES the proven pair: the program record of
 * tools/agxdxil/hlsl/tri_vs.hlsl / tri_ps.hlsl (hardware: exact 3940 px, hardware fact), which fetches its vertex from a vertex buffer.  The UMD supplies that buffer itself ("implicit vertex
 * data", agx_front_add_implicit_vb) with the three vertices the HLSL tables hold, so that the pack computes what the HLSL says.  This equivalence is by construction and by comparing images, NOT by
 * compilation: a DXIL change that is not mirrored here is an error nobody detects.  The pixel shader is byte-identical to the proven one (same container, same key).
 *
 * The key of a shader is agx_shader_key (FNV-1a 64) of the container bytes.
 */
#ifndef AGXUMD_M2_H
#define AGXUMD_M2_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_M2_VS_KEY 0xd68a33ac4e664762ull     /* m2_vs.hlsl, dxc 1.9.2609 -Od vs_6_0, 3332 bytes */
#define AGX_M2_PS_KEY 0x4cffd7d70456775cull     /* m2_ps.hlsl == tri_ps.hlsl, 3048 bytes */

#define AGX_M2_VB_STRIDE 48u
#define AGX_M2_VB_BYTES  144u
/* the implicit vertex buffer: per vertex pos4 (x, y, 0.5, 1), colour4 (0, 0.5, 1, 1) = B, G, R, A of the triangle colour, uv2, 2 pad floats */
extern const uint32_t agx_m2_vb_words[36];

/* the embedded program pack (agxumd_m2_pack_data.c, generated from the agxgen pack at build time: win/gpu/agxumd/m2/gen_m2_pack_c.py); size 0 when the build has none (host builds, the stub) */
extern const unsigned char *const agx_m2_pack_data;
extern const size_t agx_m2_pack_size;

/* the textured-class template pack (agxgen s3_tex_own.pack: texture + sampler, the class generator v2 registers a compiled textured pair against; third argument of gen_m2_pack_c.py); size 0 when absent.
 * Its keys are identifiers of the template inside the front (never a shader the runtime hands over): FNV-1a 64 of "agxumd-template-tex-vs" / "agxumd-template-tex-ps" (test_rtc checks it). */
#define AGX_M2_TEX_VS_KEY 0xd49e3b548dfbe0c8ull
#define AGX_M2_TEX_PS_KEY 0xd4b343548e0e4a6aull
extern const unsigned char *const agx_m2_tex_pack_data;
extern const size_t agx_m2_tex_pack_size;

/* the depth-class template pack (agx-depth; agxgen s3_depth_a_own.pack: plain triangle class + a cleared depth32_float target, the class a compiled pair is registered against for a pass with a
 * depth target; fourth argument of gen_m2_pack_c.py); size 0 when absent.  Keys: FNV-1a 64 of "agxumd-template-depth-vs" / "agxumd-template-depth-ps" (test_rtc checks it). */
#define AGX_M2_DEPTH_VS_KEY 0x7ffe99646636e1f4ull
#define AGX_M2_DEPTH_PS_KEY 0x7ff791646630b5aeull
extern const unsigned char *const agx_m2_depth_pack_data;
extern const size_t agx_m2_depth_pack_size;

/* the indexed-class template pack (agxgen s3_idx16_own.pack: the plain triangle class drawn with an index buffer; sixth argument of gen_m2_pack_c.py); size 0 when absent.  Keys: FNV-1a 64 of
 * "agxumd-template-idx-vs" / "agxumd-template-idx-ps". */
#define AGX_M2_IDX_VS_KEY 0x1e48343627a2fff6ull
#define AGX_M2_IDX_PS_KEY 0x1e4f3c3627a92c3cull
extern const unsigned char *const agx_m2_idx_pack_data;
extern const size_t agx_m2_idx_pack_size;

/* the Load-class template pack (agx-load, LOAD.md; the pack of tools/agxload/make-load-pack.sh, s2_r6_both_own_load.pack: the plain triangle class drawn by a pass that loads the colour target, pass
 * programs of the donor r2_f_fbfetch; seventh argument of gen_m2_pack_c.py); size 0 when absent.  Keys: FNV-1a 64 of "agxumd-template-load-vs" / "agxumd-template-load-ps". */
#define AGX_M2_LOAD_VS_KEY 0x97f68703ae7f28b5ull
#define AGX_M2_LOAD_PS_KEY 0x97ef9703ae792537ull
extern const unsigned char *const agx_m2_load_pack_data;
extern const size_t agx_m2_load_pack_size;

/* the zonly-class template pack (GG2SPEC A.1; tools/agxzonly/make-zonly-pack.py -> s3_zonly_own.pack: the donor r3_d32_only, a depth-only pass with ONE vertex program and no fragment function; eleventh argument
 * of gen_m2_pack_c.py); size 0 when absent.  Registered only behind AGX_GG_ZONLY (agxumd_gg.h).  Keys: FNV-1a 64 of "agxumd-template-zonly-vs" / "agxumd-template-zonly-ps" (test_rtc checks it);
 * the ps key is never a real shader: a pair with no pixel shader is registered against it. */
#define AGX_M2_ZONLY_VS_KEY 0xde82512c462a505bull
#define AGX_M2_ZONLY_PS_KEY 0xde6e512c4619a751ull
extern const unsigned char *const agx_m2_zonly_pack_data;
extern const size_t agx_m2_zonly_pack_size;
/* the MSAA template packs (GG3SPEC M.2; tools/agxmsaa/make-msaa-pack.py -> s3_r3_ms{2,4,8}_sr.pack: the donors r3_ms2_sr / r3_ms4_sr / r3_ms8_sr, one colour target cleared and stored-and-resolved; arguments 12 .. 14 of
 * gen_m2_pack_c.py); size 0 when absent.  Registered only behind AGX_GG_MSAA.  Keys: FNV-1a 64 of "agxumd-template-ms<n>-vs" / "-ps" (test_msaa checks them) */
#define AGX_M2_MS2_VS_KEY 0x90cbffaafa3d333dull
#define AGX_M2_MS2_PS_KEY 0x90c4efaafa36f95full
#define AGX_M2_MS4_VS_KEY 0x0c47a3dcd9049c83ull
#define AGX_M2_MS4_PS_KEY 0x0c32a3dcd8f24079ull
#define AGX_M2_MS8_VS_KEY 0xf98a3b7a2d7d8107ull
#define AGX_M2_MS8_PS_KEY 0xf9912b7a2d838485ull
extern const unsigned char *const agx_m2_ms_pack_data[3];   /* 2x, 4x, 8x */
extern const size_t agx_m2_ms_pack_size[3];
/* G3FB I3 (G3DEC 3): the 4x MSAA Load templates (tools/agxmsaa/make-msaa-load-pack.py of the captures g3_ms4_ls / g3_ms4_lr -> s3_g3_ms4_ls.pack = Load / Store, class 72; s3_g3_ms4_lr.pack = Load / Resolve, class 328;
 * arguments 15 / 16 of gen_m2_pack_c.py); size 0 when absent.  Registered only behind AGX_GG_MSAA.  Keys: FNV-1a 64 of "agxumd-template-msls-vs" / "-ps" and "agxumd-template-mslr-vs" / "-ps" (test_rtc checks them) */
#define AGX_M2_MSLS_VS_KEY 0xf60734f55c48fba6ull
#define AGX_M2_MSLS_PS_KEY 0xf60e3cf55c4f27ecull
#define AGX_M2_MSLR_VS_KEY 0x6a4940febbe111cbull
#define AGX_M2_MSLR_PS_KEY 0x6a3540febbd068c1ull
extern const unsigned char *const agx_m2_msload_pack_data[2];   /* Load / Store, Load / Resolve */
extern const size_t agx_m2_msload_pack_size[2];

/* PACKS G3 / R3 (G4DEC 8): the Load templates of the g4 / g5 captures (tools/agxpacks/make-view-pack.py -> s4_g4_mrt2_d32_ld.pack = 2 x rgba8 Load + D32 Load, class bit 512, behind AGX_GG_GENGAP;
 * s4_g5_rtv_slice_load.pack = Load into an array slice, 1024; s4_g5_rtv_3d_load.pack = Load into a 3-D plane, 2048, both behind AGX_GG_RTVIEW).  Own generated file (m2/gen_m2_vpack_c.py ->
 * agxumd_m2_vpack_data.c, agxumd_m2_vpack_stub.c when absent) so the other pack data stays byte-equal without them.  Keys: FNV-1a 64 of "agxumd-template-mrtl-vs" / "-ps", "-vsl-", "-v3l-" (test_rtc checks them) */
#define AGX_M2_MRTL_VS_KEY 0xe22a55994e893238ull
#define AGX_M2_MRTL_PS_KEY 0xe23e5d994e99e8daull
#define AGX_M2_VSL_VS_KEY 0xbc77f8096d2f1118ull
#define AGX_M2_VSL_PS_KEY 0xbc8d00096d417abaull
#define AGX_M2_V3L_VS_KEY 0xe73a46d3dd5a6058ull
#define AGX_M2_V3L_PS_KEY 0xe74e4ed3dd6b16faull
/* CAPIMPL3 P2: the no-attachment template (tools/agxpacks/make-view-pack.py ... noatt -> s4_g4_psuav_noatt.pack: no colour, no depth, the stop EOT 6a5e8b3a; class 16 | 4096) behind AGX_GG_PSUAV,
 * element 3 of the arrays; keys FNV-1a 64 of "agxumd-template-noatt-vs" / "-ps" */
#define AGX_M2_NOATT_VS_KEY 0xf6277af2fb39774dull
#define AGX_M2_NOATT_PS_KEY 0xf6206af2fb333d6full
/* MSAA6 B1 (MSSTORE2): the 4x three-target store-only template (tools/agxmsaa/make-x3st-pack.py -> m2/packs/s5_g10_ms4_x3_sar_st.pack, Apple's g10_ms4_x3_sar_st pass programs + ETAB blocks; class 64 | 16384),
 * emitted by m2/gen_m2_vpack_c.py into the same generated file; size 0 in the stub.  Keys FNV-1a 64 of "agxumd-template-x3st-vs" / "-ps" */
#define AGX_M2_X3ST_VS_KEY 0xee071e47aa9631ffull
#define AGX_M2_X3ST_PS_KEY 0xee0e2e47aa9c6bddull
extern const unsigned char *const agx_m2_x3st_pack_data;
extern const size_t agx_m2_x3st_pack_size;
extern const unsigned char *const agx_m2_vpack_data[4];   /* mrt2 Load, slice Load, 3-D Load, no attachment */
extern const size_t agx_m2_vpack_size[4];

/* PERF.md sections 11 / 11.7 (ClearHist): the DUAL forms of the plain / textured / indexed Clear packs (tools/agxfill/make-clearh-pack.py: every item of the class pack plus r2_clrdraw_C_S's
 * later-pass programs as kind pass_program_hist; key "passprog":"dual_history"; arguments 8 / 9 / 10 of gen_m2_pack_c.py); size 0 when absent.  Registered INSTEAD of the class pack (same keys)
 * when the knob AGXUMD_CLEARHIST / HKLM\SOFTWARE\AgxUmd ClearHist is non-zero; the generator then places per pass the history or the generic set (agxumd_gen1.c hist_form). */
extern const unsigned char *const agx_m2_clrh_pack_data;
extern const size_t agx_m2_clrh_pack_size;
extern const unsigned char *const agx_m2_clrh_tex_pack_data;
extern const size_t agx_m2_clrh_tex_pack_size;
extern const unsigned char *const agx_m2_clrh_idx_pack_data;
extern const size_t agx_m2_clrh_idx_pack_size;

/* the DXBC containers of the shaders of the M2 samples (win/apps/d3d12tri/m2_shaders.h, embedded by gen_m2_pack_c.py as its fifth argument; count 0 when absent).  The D3D12 runtime of build 28000 hands the UMD only the
 * DXIL program part of a container (ProgramVersion, size, "DXIL", bitcode): the input / output signature parts the runtime compile derives its keys from are gone (M2-PREP 28).  agx_m2_restore_container() gives
 * the container whose DXIL part is byte-identical to `prog` (NULL when none): a stand-in until the signatures are read from the DXIL metadata. */
extern const unsigned char *const agx_m2_known_containers[];
extern const size_t agx_m2_known_container_lens[];
extern const size_t agx_m2_known_container_count;
const unsigned char *agx_m2_restore_container(const void *prog, size_t *len);

#ifdef __cplusplus
}
#endif
#endif
