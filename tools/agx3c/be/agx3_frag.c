// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* s1a: tables of the fragment stage (docs/FRAGMENT.md).
 *
 * Nothing here is guessed: every row names the capture it comes from (code records of the blob store, `tools/agxgen/blobs/items.json`, black-box dis) or is absent.
 *
 * 1. packflt immediate codes (E21.2): only the five values that a capture shows together with the source value that produced them (s1-design.md F1).
 * 2. render target formats: the pack / store epilogue per format. Only formats whose epilogue we can emit are listed; every other name is refused by agx3_rtfmt_find.
 */
#include <math.h>
#include <string.h>
#include "agx3_ir.h"
#include "agx3_binding.h"

struct code_row {
   uint32_t bits;       /* IEEE-754 binary32 */
   unsigned code;
   const char *cite;
};

static const struct code_row codes[] = {
   {0x00000000u, 0x00, "fs_front alpha pair (0, 1) -> #0x0, #0x30: code/4af078dad9100bc9; fs_sample"},
   {0x3e800000u, 0x10, "fs_min (1, .5, .25, 1) -> .b = 0.25 = #0x10: code/691bc61bec028d0a; fs_min2 code/6126c706587cdf67"},
   {0x3f000000u, 0x20, "fs_min .g = 0.5 = #0x20: code/691bc61bec028d0a"},
   {0x3f400000u, 0x28, "fs_sample per sample (s/4, 1 - s/4): #0x10,#0x28 (0.75): rb / sample-count capture, s1-design.md F1"},
   {0x3f800000u, 0x30, "fs_min .r = .a = 1.0 = #0x30: code/691bc61bec028d0a"},
};

int agx3_imm_code(uint32_t f32bits)
{
   for (unsigned i = 0; i < sizeof(codes) / sizeof(codes[0]); i++)
      if (codes[i].bits == f32bits)
         return (int)codes[i].code;
   return -1;
}

/* Render target formats. `ncomp` colour components are packed pairwise into the low / high half of one register; `pack_mode` is operand 2 of packflt
 * (#0x4 = unorm8, E21.2 / s1-design.md F2); lstcol is `op13971 R, #0x10, #mask, #0, #1, #0, #0, #0` (mask #0xf0 = rgba). */
static const struct agx3_rtfmt formats[] = {
   {"rgba8_unorm", 4, 0xf0,
    "const: code/691bc61bec028d0a (r2_t0, r_tri; hardware replay gen_t0 byte-exact, g12_rtri); code/6126c706587cdf67 (fs_min2); vary: code/e903c53751da5bb3 (r_vary; hardware replay g12_depth); "
    "position: code/b350b6bfe17f3b02; front: code/4af078dad9100bc9; uniforms: code/6a06918f9959eaaf (r2_f_layered, hardware replay b3_layered)",
    {4, 4}, 13971, false},
   /* gaps item 4: the formats below are read from the capture corpus (scene names in the cite); only the pack mode / store id / mask differ from rgba8_unorm. None has run through our compiler on hardware. */
   {"bgra8_unorm", 4, 0xf0, "r_fmt_bgra8 code/12f3d5d44af3: byte-identical code to rgba8_unorm (the swizzle is in the render-target descriptor; b2_bgra8 replay PASS on hardware)", {4, 4}, 13971, false},
   {"rgba8_snorm", 4, 0xf0, "r3_fmt_rgba8snorm: packflt mode #0x5 for both pairs (capture)", {5, 5}, 13971, false},
   {"rgba8_srgb", 4, 0xf0, "r_fmt_srgb8: packflt mode #0x10 (r, g) and #0x11 (b, a) (capture)", {0x10, 0x11}, 13971, false},
   {"r8_unorm", 1, 0x10, "r_fmt_r8: `packflt 10245 R0L, #0, #4, Rx` + `lstcol 13963 R0L, #0x10, #0x10` (capture)", {4, 4}, 13963, true},
   {"rg8_unorm", 2, 0x30, "r_fmt_rg8: `packflt 10246 R0L, #0, #4, Rx, Ry` + `lstcol 13963 R0L, #0x10, #0x30` (capture)", {4, 4}, 13963, true},
   /* formats beyond 8 bits: the epilogues of the capture corpus (scene names in the cite).  Apple's code for all of them replays PASS on hardware (HW #1504 / b2 / gate12); ours has not run yet. */
   {"bgra8_srgb", 4, 0xf0, "composite: the srgb pack modes of r_fmt_srgb8 (#0x10 r, g / #0x11 b, a) with the bgra8 rule (r_fmt_bgra8: same code as rgba8, the swizzle is in the render-target descriptor); no capture of the pair", {0x10, 0x11}, 13971, false},
   {"rgba16_float", 4, 0xf1, "r_fmt_rgba16f code/14d816c06b6f: four `f16fma 990 R0L/R0H/R1L/R1H, #0, Rx, #m, #0x80` + `lstcol 13987 R0_R1, #0x10, #0xf1`", {0, 0}, 13987, false, AGX3_PK_F16, 2},
   {"rg16_float", 2, 0x31, "r_fmt_rg16f code/c087821158f4: two `f16fma 990` into R0L / R0H + `lstcol 13971 R0, #0x10, #0x31`", {0, 0}, 13971, false, AGX3_PK_F16, 0},
   {"r16_float", 1, 0x11, "r_fmt_r16f code/5f340c3d78f5: `f16fma 990 R0L` + `lstcol 13963 R0L, #0x10, #0x11`", {0, 0}, 13963, true, AGX3_PK_F16, 0},
   {"r32_float", 1, 0x12, "r_fmt_r32f code/69c6da57879b: no pack, `lstcol 13995 R0, #0x10, #0x12`", {0, 0}, 13995, false, AGX3_PK_NONE, 0},
   {"r32_uint", 1, 0x12, "r3_fmt_r32uint: `lstcol 13995 R0, #0x10, #0x12` (Metal's own flt2int 10225 is the shader's conversion; a D3D uint output is stored as it is)", {0, 0}, 13995, false, AGX3_PK_NONE, 0},
   {"rgba32_float", 4, 0xf2, "r_fmt_rgba32f code/3983ceac5434: no pack, `lstcol 14019 R0_R1_R2_R3, #0x10, #0xf2`", {0, 0}, 14019, false, AGX3_PK_NONE, 4},
   {"rgb10a2_unorm", 4, 0x12, "r_fmt_rgb10a2 code/e318a5564ffe: `packflt 14568 R0, #0, #8, Rr, Rg, Rb, Ra` + `lstcol 13995 R0, #0x10, #0x12`", {8, 8}, 13995, false, AGX3_PK_RGB10A2, 0},
   /* GG3R R.3: oracle rows of ./scratch/gg3spec/probes/rtfmt (capg_rows_gg3r.tsv).  32-bit integer formats store the value as it is; 8 / 16-bit integers are clamped per pixel (INTRT, AGX3_PK_INT) */
   {"r8_snorm", 1, 0x10, "oracle R8Snorm: `op10245 R0L, #0x40, #0x5, Rx` + `lstcol 13963 R0L, #0x10, #0x10`", {5, 5}, 13963, true},
   {"rg8_snorm", 2, 0x30, "oracle RG8Snorm: `op10246 R0L, #0x40, #0x5, Rx, Ry` + `lstcol 13963 R0L, #0x10, #0x30`", {5, 5}, 13963, true},
   {"r8_uint", 1, 0x10, "oracle R8Uint (INTRT v_R8Uint, a per-pixel value): op12289 umin #0xff + op454 & 0xff + `lstcol 13963 R0L, #0x10, #0x10`", {8, 0}, 13963, true, AGX3_PK_INT, 0},
   {"r8_sint", 1, 0x10, "oracle R8Sint (INTRT v_R8Sint): op12289 smin #0x7f + op12300 smax -128 + op454 + lstcol 13963 #0x10", {8, 1}, 13963, true, AGX3_PK_INT, 0},
   {"r16_unorm", 1, 0x11, "oracle R16Unorm: `op10245 R0L, #0x40, #0x6, Rx` + `lstcol 13963 R0L, #0x10, #0x11`", {6, 6}, 13963, true, AGX3_PK_P16, 0},
   {"r16_snorm", 1, 0x11, "oracle R16Snorm: mode #0x7", {7, 7}, 13963, true, AGX3_PK_P16, 0},
   {"r16_uint", 1, 0x11, "oracle R16Uint (INTRT v_R16Uint): op12300 umin 0xffff + `lstcol 13963 R0L, #0x10, #0x11`", {16, 0}, 13963, true, AGX3_PK_INT, 0},
   {"r16_sint", 1, 0x11, "oracle R16Sint (INTRT v_R16Sint): op12300 smin 0x7fff / smax -0x8000 + lstcol 13963 #0x11", {16, 1}, 13963, true, AGX3_PK_INT, 0},
   {"rg16_unorm", 2, 0x31, "oracle RG16Unorm: `op10257 R0, #0x40, #0x6, Rx, Ry` + `lstcol 13971 R0, #0x10, #0x31`", {6, 6}, 13971, false, AGX3_PK_P16, 0},
   {"rg16_snorm", 2, 0x31, "oracle RG16Snorm: mode #0x7", {7, 7}, 13971, false, AGX3_PK_P16, 0},
   {"rgba16_unorm", 4, 0xf1, "oracle RGBA16Unorm: two `op10257 Rk, #0x40, #0x6, Rx, Ry` + `lstcol 13987 R0_R1, #0x10, #0xf1`", {6, 6}, 13987, false, AGX3_PK_P16, 2},
   {"rgba16_snorm", 4, 0xf1, "oracle RGBA16Snorm: mode #0x7", {7, 7}, 13987, false, AGX3_PK_P16, 2},
   {"r32_sint", 1, 0x12, "oracle R32Sint: `lstcol 13995 R0, #0x10, #0x12`", {0, 0}, 13995, false, AGX3_PK_NONE, 0},
   {"rg32_float", 2, 0x32, "oracle RG32Float: `lstcol 14003 R0_R1, #0x10, #0x32`", {0, 0}, 14003, false, AGX3_PK_NONE, 2},
   {"rg32_uint", 2, 0x32, "oracle RG32Uint: as rg32_float", {0, 0}, 14003, false, AGX3_PK_NONE, 2},
   {"rg32_sint", 2, 0x32, "oracle RG32Sint: as rg32_float", {0, 0}, 14003, false, AGX3_PK_NONE, 2},
   {"rgba32_uint", 4, 0xf2, "oracle RGBA32Uint: `lstcol 14019 R0_R1_R2_R3, #0x10, #0xf2`", {0, 0}, 14019, false, AGX3_PK_NONE, 4},
   {"rgba32_sint", 4, 0xf2, "oracle RGBA32Sint: as rgba32_uint", {0, 0}, 14019, false, AGX3_PK_NONE, 4},
   {"rg11b10_float", 3, 0x12, "oracle RG11B10Float: `op14567 R0, #0x40, #0xe, Rr, Rg, Rb` + `lstcol 13995 R0, #0x10, #0x12`", {0xe, 0xe}, 13995, false, AGX3_PK_RG11B10, 0},
   /* INTRT: integer targets of several 8 / 16-bit channels (oracle ./scratch/intrt/probes v_* m*_* mrt_*, rows capg_rows_intrt.tsv; frag_int_prepare has the forms) */
   {"rgba8_uint", 4, 0xf0, "oracle INTRT v_RGBA8Uint: op12289 umin #0xff x4, op15359 R0L / R0H, `lstcol 13971 R0, #0x10, #0xf0`", {8, 0}, 13971, false, AGX3_PK_INT, 0},
   {"rgba8_sint", 4, 0xf0, "oracle INTRT v_RGBA8Sint: op12289 smin #0x7f, op12300 smax -128, op454 & 0xff x4, op15359 x2, lstcol 13971 #0xf0", {8, 1}, 13971, false, AGX3_PK_INT, 0},
   {"rg8_uint", 2, 0x30, "oracle INTRT v_RG8Uint: op12289 x2, op454 x2, op15359 R0L, `lstcol 13963 R0L, #0x10, #0x30`", {8, 0}, 13963, true, AGX3_PK_INT, 0},
   {"rg8_sint", 2, 0x30, "oracle INTRT v_RG8Sint: as rg8_uint with the signed clamp", {8, 1}, 13963, true, AGX3_PK_INT, 0},
   {"rg16_uint", 2, 0x31, "oracle INTRT v_RG16Uint: op12300 umin 0xffff x2, op610 R0H <- R1L, `lstcol 13971 R0, #0x10, #0x31`", {16, 0}, 13971, false, AGX3_PK_INT, 0},
   {"rg16_sint", 2, 0x31, "oracle INTRT v_RG16Sint: op12300 smin 0x7fff / smax -0x8000, op610, lstcol 13971 #0x31", {16, 1}, 13971, false, AGX3_PK_INT, 0},
   {"rgba16_uint", 4, 0xf1, "oracle INTRT v_RGBA16Uint: two clamped pairs, `lstcol 13987 R0_R1, #0x10, #0xf1`", {16, 0}, 13987, false, AGX3_PK_INT, 2},
   {"rgba16_sint", 4, 0xf1, "oracle INTRT v_RGBA16Sint: as rgba16_uint with the signed clamp", {16, 1}, 13987, false, AGX3_PK_INT, 2},
   {"rgb10a2_uint", 4, 0xf1, "oracle INTRT v_RGB10A2Uint: Apple's program is RGBA16Uint's (clamp 0xffff, lstcol 13987 #0xf1; tile offset of a following target 8, mrt_a); ours clamps to 1023 / 3", {10, 0}, 13987, false, AGX3_PK_INT, 2},
};

const struct agx3_rtfmt *agx3_rtfmt_find(const char *name)
{
   for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]); i++)
      if (!strcmp(formats[i].name, name))
         return &formats[i];
   return NULL;
}

unsigned agx3_rtfmt_align(const struct agx3_rtfmt *f)
{
   return 1u << (f->lstcol_mask & 3u);
}

unsigned agx3_rtfmt_bytes(const struct agx3_rtfmt *f)
{
   unsigned m = (f->lstcol_mask >> 4) & 0xf, n = 0;      /* no __builtin_popcount: the library is also built with cl */

   for (; m; m >>= 1)
      n += m & 1u;
   return n * agx3_rtfmt_align(f);
}

const char *agx3_rtfmt_list(void)
{
   return "rgba8_unorm, bgra8_unorm, rgba8_snorm, rgba8_srgb, r8_unorm, rg8_unorm, bgra8_srgb, rgba16_float, rg16_float, r16_float, r32_float, r32_uint, rgba32_float, rgb10a2_unorm, r8_snorm, rg8_snorm, r8_uint, r8_sint, r16_unorm, r16_snorm, r16_uint, r16_sint, rg16_unorm, rg16_snorm, rgba16_unorm, rgba16_snorm, r32_sint, rg32_float, rg32_uint, rg32_sint, rgba32_uint, rgba32_sint, rg11b10_float, rgba8_uint, rgba8_sint, rg8_uint, rg8_sint, rg16_uint, rg16_sint, rgba16_uint, rgba16_sint, rgb10a2_uint";
}

/* pipeline key format -> table name (NULL = no table row: the format has no captured epilogue in the compiler yet) */
const char *agx3_rtf_name(unsigned f)
{
   switch (f) {
   case AGX3_RTF_RGBA8_UNORM: return "rgba8_unorm";
   case AGX3_RTF_BGRA8_UNORM: return "bgra8_unorm";
   case AGX3_RTF_RGBA8_SNORM: return "rgba8_snorm";
   case AGX3_RTF_RGBA8_SRGB: return "rgba8_srgb";
   case AGX3_RTF_R8_UNORM: return "r8_unorm";
   case AGX3_RTF_RG8_UNORM: return "rg8_unorm";
   case AGX3_RTF_RGBA32_FLOAT: return "rgba32_float";
   case AGX3_RTF_BGRA8_SRGB: return "bgra8_srgb";
   case AGX3_RTF_RGBA16_FLOAT: return "rgba16_float";
   case AGX3_RTF_RG16_FLOAT: return "rg16_float";
   case AGX3_RTF_R16_FLOAT: return "r16_float";
   case AGX3_RTF_R32_FLOAT: return "r32_float";
   case AGX3_RTF_R32_UINT: return "r32_uint";
   case AGX3_RTF_RGB10A2_UNORM: return "rgb10a2_unorm";
   case AGX3_RTF_A8_UNORM: return "r8_unorm";            /* round 21a: the r8 epilogue, alpha stored (agx3_opts.rt_alpha) */
   case AGX3_RTF_R8_SNORM: return "r8_snorm";
   case AGX3_RTF_RG8_SNORM: return "rg8_snorm";
   case AGX3_RTF_R8_UINT: return "r8_uint";
   case AGX3_RTF_R8_SINT: return "r8_sint";
   case AGX3_RTF_R16_UNORM: return "r16_unorm";
   case AGX3_RTF_R16_SNORM: return "r16_snorm";
   case AGX3_RTF_R16_UINT: return "r16_uint";
   case AGX3_RTF_R16_SINT: return "r16_sint";
   case AGX3_RTF_RG16_UNORM: return "rg16_unorm";
   case AGX3_RTF_RG16_SNORM: return "rg16_snorm";
   case AGX3_RTF_RGBA16_UNORM: return "rgba16_unorm";
   case AGX3_RTF_RGBA16_SNORM: return "rgba16_snorm";
   case AGX3_RTF_R32_SINT: return "r32_sint";
   case AGX3_RTF_RG32_FLOAT: return "rg32_float";
   case AGX3_RTF_RG32_UINT: return "rg32_uint";
   case AGX3_RTF_RG32_SINT: return "rg32_sint";
   case AGX3_RTF_RGBA32_UINT: return "rgba32_uint";
   case AGX3_RTF_RGBA32_SINT: return "rgba32_sint";
   case AGX3_RTF_RG11B10_FLOAT: return "rg11b10_float";
   case AGX3_RTF_RGBA8_UINT: return "rgba8_uint";
   case AGX3_RTF_RGBA8_SINT: return "rgba8_sint";
   case AGX3_RTF_RG8_UINT: return "rg8_uint";
   case AGX3_RTF_RG8_SINT: return "rg8_sint";
   case AGX3_RTF_RG16_UINT: return "rg16_uint";
   case AGX3_RTF_RG16_SINT: return "rg16_sint";
   case AGX3_RTF_RGBA16_UINT: return "rgba16_uint";
   case AGX3_RTF_RGBA16_SINT: return "rgba16_sint";
   case AGX3_RTF_RGB10A2_UINT: return "rgb10a2_uint";
   default: return NULL;
   }
}
