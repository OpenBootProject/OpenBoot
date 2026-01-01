// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Render scenes: one property each against the baseline triangle (r_tri). Shader functions are compiled one library per function.
// Every scene saves its colour targets (rt-*.bin), the final depth where it is a 32/16-bit float or unorm format, the visibility
// buffer for occlusion scenes, and scene.txt with five sample pixels per target.
static NSString *RPRE = @"struct Vtx { float4 pos; float4 col; float2 uv; float2 pad; };\n"
  "struct VOut { float4 pos [[position]]; float4 col; float2 uv; };\n"
  "struct VOutP { float4 pos [[position]]; float4 col; float2 uv; float psize [[point_size]]; };\n"
  "struct VBig { float4 pos [[position]]; float4 a; float4 b; float4 c; float4 d; float4 e; float4 f; float4 g; float4 h; };\n";
typedef struct { const char *name; __unsafe_unretained NSString *src; } RFN;
static RFN rfns[] = {
  {"vs_main", MSL(vertex VOut vs_main(const device Vtx *v [[buffer(0)]], uint vid [[vertex_id]]) { VOut o; o.pos = v[vid].pos; o.col = v[vid].col; o.uv = v[vid].uv; return o; })},
  {"vs_inst", MSL(vertex VOut vs_inst(const device Vtx *v [[buffer(0)]], uint vid [[vertex_id]], uint iid [[instance_id]]) {
    VOut o; o.pos = v[vid].pos; o.pos.xy = o.pos.xy * 0.4f + float2((float(iid) - 1.0f) * 0.6f, 0.0f); o.col = v[vid].col * float4(1.0f - 0.4f * float(iid), 0.4f * float(iid), 0.5f, 1.0f); o.uv = v[vid].uv; return o; })},
  {"vs_point", MSL(vertex VOutP vs_point(const device Vtx *v [[buffer(0)]], uint vid [[vertex_id]]) { VOutP o; o.pos = v[vid].pos; o.col = v[vid].col; o.uv = v[vid].uv; o.psize = 6.0f; return o; })},
  {"vs_proc", MSL(vertex VBig vs_proc(uint vid [[vertex_id]]) {
    uint tri = vid / 3u, corner = vid % 3u; uint h = tri * 2654435761u; h ^= h >> 15; h *= 2246822519u; h ^= h >> 13;
    float cx = float(h & 0xffffu) / 32768.0f - 1.0f, cy = float((h >> 16) & 0xffffu) / 32768.0f - 1.0f;
    float2 off = corner == 0u ? float2(-0.03f, -0.03f) : (corner == 1u ? float2(0.03f, -0.03f) : float2(0.0f, 0.03f));
    VBig o; o.pos = float4(cx + off.x, cy + off.y, 0.5f, 1.0f); float f = float(corner);
    o.a = float4(f, 0.0f, 0.0f, 1.0f); o.b = float4(0.0f, f, 0.0f, 1.0f); o.c = float4(0.0f, 0.0f, f, 1.0f); o.d = float4(cx, cy, 0.0f, 1.0f);
    o.e = float4(cy, cx, 1.0f, 1.0f); o.f = float4(f, f, cx, 1.0f); o.g = float4(1.0f, f, cy, 1.0f); o.h = float4(0.1f * f, 0.2f, 0.3f, 1.0f); return o; })},
  {"fs_big", MSL(fragment float4 fs_big(VBig in [[stage_in]]) { return (in.a + in.b + in.c + in.d + in.e + in.f + in.g + in.h) * 0.125f; })},
  {"fs_const", MSL(fragment float4 fs_const(VOut in [[stage_in]]) { return float4(1.0f, 0.5f, 0.25f, 1.0f); })},
  {"fs_vary", MSL(fragment float4 fs_vary(VOut in [[stage_in]]) { return in.col; })},
  {"fs_tex", MSL(fragment float4 fs_tex(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, in.uv); })},
  {"fs_texlod", MSL(fragment float4 fs_texlod(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, in.uv, level(2.0f)); })},
  {"fs_tex_arr", MSL(fragment float4 fs_tex_arr(VOut in [[stage_in]], texture2d_array<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, in.uv, 2u); })},
  {"fs_tex_cube", MSL(fragment float4 fs_tex_cube(VOut in [[stage_in]], texturecube<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, float3(in.uv * 2.0f - 1.0f, 1.0f)); })},
  {"fs_tex_3d", MSL(fragment float4 fs_tex_3d(VOut in [[stage_in]], texture3d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, float3(in.uv, 0.5f)); })},
  {"fs_mrt", MSL(struct FM { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; float4 c2 [[color(2)]]; float4 c3 [[color(3)]]; };
    fragment FM fs_mrt(VOut in [[stage_in]]) { FM o; o.c0 = in.col; o.c1 = in.col.gbra; o.c2 = float4(in.uv, 0.25f, 1.0f); o.c3 = float4(0.1f, 0.2f, 0.3f, 0.4f); return o; })},
  {"fs_dual", MSL(struct FD { float4 a [[color(0), index(0)]]; float4 b [[color(0), index(1)]]; };
    fragment FD fs_dual(VOut in [[stage_in]]) { FD o; o.a = in.col; o.b = float4(0.25f, 0.5f, 0.75f, 0.5f); return o; })},
  {"fs_sample", MSL(fragment float4 fs_sample(VOut in [[stage_in]], uint sid [[sample_id]]) { return float4(float(sid) * 0.25f, 1.0f - float(sid) * 0.25f, 0.5f, 1.0f); })},
  {"fs_depthout", MSL(struct FO { float4 c [[color(0)]]; float d [[depth(any)]]; }; fragment FO fs_depthout(VOut in [[stage_in]]) { FO o; o.c = in.col; o.d = 0.4f; return o; })},
  {"fs_discard", MSL(fragment float4 fs_discard(VOut in [[stage_in]]) { if ((((uint)in.pos.x ^ (uint)in.pos.y) & 4u) != 0u) discard_fragment(); return in.col; })},
  {"vs_tess", MSL(struct CP { float4 pos [[attribute(0)]]; float4 col [[attribute(1)]]; };
    [[patch(triangle, 3)]] vertex VOut vs_tess(patch_control_point<CP> cp [[stage_in]], float3 l [[position_in_patch]]) {
      VOut o; o.pos = cp[0].pos * l.x + cp[1].pos * l.y + cp[2].pos * l.z; o.col = float4(l, 1.0f); o.uv = l.xy; return o; })},
  {"fs_mesh", MSL(struct MV { float4 pos [[position]]; float4 col; }; fragment float4 fs_mesh(MV in [[stage_in]]) { return in.col; })},
};
static id<MTLFunction> rfunc(id<MTLDevice> dev, const char *name) {
  for (size_t i = 0; i < sizeof rfns / sizeof rfns[0]; i++) if (!strcmp(rfns[i].name, name)) {
    id<MTLLibrary> l = mklib(dev, [RPRE stringByAppendingString:rfns[i].src], YES, NO, [NSString stringWithUTF8String:name]);
    return l ? [l newFunctionWithName:[NSString stringWithUTF8String:name]] : nil;
  }
  SCN(@"unknown shader function %s", name); return nil;
}

enum { G_NONE, G_TRI, G_TRI2, G_VARY, G_QIDX16, G_QIDX32, G_INST, G_IND, G_INDIDX, G_POINTS, G_LINES, G_LSTRIP, G_TSTRIP, G_QUAD, G_QSMALL, G_QANISO, G_QUV2, G_BLEND, G_OVL, G_OVLREV, G_COPL, G_TILER };
enum { B_NONE, B_ALPHA, B_PREMUL, B_ADD, B_REVSUB, B_MIN, B_MAX, B_MULT, B_CONST, B_DUAL, B_MASK };
enum { D_NONE, D_LESS, D_LESS_NOW, D_GREATER, D_ALWAYS, D_EQUAL, D_BIAS, D_ST_INC, D_ST_REPL, D_ST_INV, D_ST_TWO };
enum { S_NEAREST, S_LINEAR, S_MIPLIN, S_ANISO, S_REPEAT, S_MIRROR, S_BORDER };
enum { F_SCISSOR = 1, F_VIEWPORT = 2, F_CULL = 4, F_WIRE = 8, F_OCCL = 16, F_BENCH = 32, F_CLEARVAL = 64, F_BIAS = 128 };
typedef struct {
  const char *name, *vs, *fs;
  MTLPixelFormat fmt; int ncolor;
  MTLPixelFormat dfmt;    // 0 none
  int samples, geom, blend, ds, tex, samp, flags;
  int w, h;               // 0 -> 64
} RS;
#define RB MTLPixelFormatRGBA8Unorm
static RS rscenes[] = {
  // name, vs, fs, colour format, #targets, depth format, samples, geom, blend, ds, texture kind, sampler, flags, w, h
  {"r_clear",     "vs_main", "fs_const", RB, 1, 0, 1, G_NONE, 0, 0, 0, 0, F_CLEARVAL},
  {"r_clear50",   "vs_main", "fs_const", RB, 1, 0, 1, G_NONE, 0, 0, 0, 0, F_CLEARVAL, 50, 37},
  {"r_clear_ms4", "vs_main", "fs_const", RB, 1, 0, 4, G_NONE, 0, 0, 0, 0, F_CLEARVAL},
  {"r_tri",       "vs_main", "fs_const", RB, 1, 0, 1, G_TRI, 0, 0, 0, 0, 0},                // baseline
  {"r_tri50",     "vs_main", "fs_const", RB, 1, 0, 1, G_TRI, 0, 0, 0, 0, 0, 50, 37},
  {"r_vary",      "vs_main", "fs_vary",  RB, 1, 0, 1, G_VARY, 0, 0, 0, 0, 0},
  {"r_tri2",      "vs_main", "fs_vary",  RB, 1, 0, 1, G_TRI2, 0, 0, 0, 0, 0},
  {"r_idx16",     "vs_main", "fs_vary",  RB, 1, 0, 1, G_QIDX16, 0, 0, 0, 0, 0},
  {"r_idx32",     "vs_main", "fs_vary",  RB, 1, 0, 1, G_QIDX32, 0, 0, 0, 0, 0},
  {"r_inst",      "vs_inst", "fs_vary",  RB, 1, 0, 1, G_INST, 0, 0, 0, 0, 0},
  {"r_indirect",  "vs_inst", "fs_vary",  RB, 1, 0, 1, G_IND, 0, 0, 0, 0, 0},
  {"r_indirect_idx", "vs_inst", "fs_vary", RB, 1, 0, 1, G_INDIDX, 0, 0, 0, 0, 0},
  {"r_points",    "vs_point", "fs_vary", RB, 1, 0, 1, G_POINTS, 0, 0, 0, 0, 0},
  {"r_lines",     "vs_main", "fs_vary",  RB, 1, 0, 1, G_LINES, 0, 0, 0, 0, 0},
  {"r_lstrip",    "vs_main", "fs_vary",  RB, 1, 0, 1, G_LSTRIP, 0, 0, 0, 0, 0},
  {"r_tstrip",    "vs_main", "fs_vary",  RB, 1, 0, 1, G_TSTRIP, 0, 0, 0, 0, 0},
  // colour target formats (gate 16)
  {"r_fmt_bgra8",   "vs_main", "fs_vary", MTLPixelFormatBGRA8Unorm, 1, 0, 1, G_VARY, 0, 0, 0, 0, 0},
  {"r_fmt_srgb8",   "vs_main", "fs_vary", MTLPixelFormatRGBA8Unorm_sRGB, 1, 0, 1, G_VARY, 0, 0, 0, 0, 0},
  {"r_fmt_rgba16f", "vs_main", "fs_vary", MTLPixelFormatRGBA16Float, 1, 0, 1, G_VARY, 0, 0, 0, 0, 0},
  {"r_fmt_rgba32f", "vs_main", "fs_vary", MTLPixelFormatRGBA32Float, 1, 0, 1, G_VARY, 0, 0, 0, 0, 0},
  {"r_fmt_r8",      "vs_main", "fs_vary", MTLPixelFormatR8Unorm, 1, 0, 1, G_VARY, 0, 0, 0, 0, 0},
  {"r_fmt_rg8",     "vs_main", "fs_vary", MTLPixelFormatRG8Unorm, 1, 0, 1, G_VARY, 0, 0, 0, 0, 0},
  {"r_fmt_rgb10a2", "vs_main", "fs_vary", MTLPixelFormatRGB10A2Unorm, 1, 0, 1, G_VARY, 0, 0, 0, 0, 0},
  {"r_fmt_r16f",    "vs_main", "fs_vary", MTLPixelFormatR16Float, 1, 0, 1, G_VARY, 0, 0, 0, 0, 0},
  {"r_fmt_rg16f",   "vs_main", "fs_vary", MTLPixelFormatRG16Float, 1, 0, 1, G_VARY, 0, 0, 0, 0, 0},
  {"r_fmt_r32f",    "vs_main", "fs_vary", MTLPixelFormatR32Float, 1, 0, 1, G_VARY, 0, 0, 0, 0, 0},
  {"r_fmt_rgba16u", "vs_main", "fs_vary", MTLPixelFormatRGBA16Unorm, 1, 0, 1, G_VARY, 0, 0, 0, 0, 0},
  // depth / stencil formats and compare modes
  {"r_dep_d32",   "vs_main", "fs_vary", RB, 1, MTLPixelFormatDepth32Float, 1, G_OVL, 0, D_LESS, 0, 0, 0},
  {"r_dep_d16",   "vs_main", "fs_vary", RB, 1, MTLPixelFormatDepth16Unorm, 1, G_OVL, 0, D_LESS, 0, 0, 0},
  {"r_dep_d32s8", "vs_main", "fs_vary", RB, 1, MTLPixelFormatDepth32Float_Stencil8, 1, G_OVL, 0, D_LESS, 0, 0, 0},
  {"r_dep_d24s8", "vs_main", "fs_vary", RB, 1, MTLPixelFormatDepth24Unorm_Stencil8, 1, G_OVL, 0, D_LESS, 0, 0, 0},   // skipped if the device has none
  {"r_dep_s8",    "vs_main", "fs_vary", RB, 1, MTLPixelFormatStencil8, 1, G_OVL, 0, D_ST_INC, 0, 0, 0},
  {"r_depth_nowrite", "vs_main", "fs_vary", RB, 1, MTLPixelFormatDepth32Float, 1, G_OVL, 0, D_LESS_NOW, 0, 0, 0},
  {"r_depth_greater", "vs_main", "fs_vary", RB, 1, MTLPixelFormatDepth32Float, 1, G_OVL, 0, D_GREATER, 0, 0, 0},
  {"r_depth_always",  "vs_main", "fs_vary", RB, 1, MTLPixelFormatDepth32Float, 1, G_OVL, 0, D_ALWAYS, 0, 0, 0},
  {"r_depth_equal",   "vs_main", "fs_vary", RB, 1, MTLPixelFormatDepth32Float, 1, G_COPL, 0, D_EQUAL, 0, 0, 0},
  {"r_depth_out",     "vs_main", "fs_depthout", RB, 1, MTLPixelFormatDepth32Float, 1, G_OVL, 0, D_LESS, 0, 0, 0},
  {"r_depth_bias",    "vs_main", "fs_vary", RB, 1, MTLPixelFormatDepth32Float, 1, G_COPL, 0, D_BIAS, 0, 0, F_BIAS},
  {"r_st_inc_eq",     "vs_main", "fs_vary", RB, 1, MTLPixelFormatDepth32Float_Stencil8, 1, G_OVL, 0, D_ST_INC, 0, 0, 0},
  {"r_st_repl_ne",    "vs_main", "fs_vary", RB, 1, MTLPixelFormatDepth32Float_Stencil8, 1, G_OVL, 0, D_ST_REPL, 0, 0, 0},
  {"r_st_invert",     "vs_main", "fs_vary", RB, 1, MTLPixelFormatDepth32Float_Stencil8, 1, G_OVL, 0, D_ST_INV, 0, 0, 0},
  {"r_st_twosided",   "vs_main", "fs_vary", RB, 1, MTLPixelFormatDepth32Float_Stencil8, 1, G_OVLREV, 0, D_ST_TWO, 0, 0, 0},
  // blend families (clear colour 0.2 0.4 0.6 0.8, source colour 0.9 0.3 0.1 alpha 0.5)
  {"r_bl_off",    "vs_main", "fs_vary", RB, 1, 0, 1, G_BLEND, B_NONE, 0, 0, 0, 0},
  {"r_bl_alpha",  "vs_main", "fs_vary", RB, 1, 0, 1, G_BLEND, B_ALPHA, 0, 0, 0, 0},
  {"r_bl_premul", "vs_main", "fs_vary", RB, 1, 0, 1, G_BLEND, B_PREMUL, 0, 0, 0, 0},
  {"r_bl_add",    "vs_main", "fs_vary", RB, 1, 0, 1, G_BLEND, B_ADD, 0, 0, 0, 0},
  {"r_bl_revsub", "vs_main", "fs_vary", RB, 1, 0, 1, G_BLEND, B_REVSUB, 0, 0, 0, 0},
  {"r_bl_min",    "vs_main", "fs_vary", RB, 1, 0, 1, G_BLEND, B_MIN, 0, 0, 0, 0},
  {"r_bl_max",    "vs_main", "fs_vary", RB, 1, 0, 1, G_BLEND, B_MAX, 0, 0, 0, 0},
  {"r_bl_mult",   "vs_main", "fs_vary", RB, 1, 0, 1, G_BLEND, B_MULT, 0, 0, 0, 0},
  {"r_bl_const",  "vs_main", "fs_vary", RB, 1, 0, 1, G_BLEND, B_CONST, 0, 0, 0, 0},
  {"r_bl_dual",   "vs_main", "fs_dual", RB, 1, 0, 1, G_BLEND, B_DUAL, 0, 0, 0, 0},
  {"r_bl_mask",   "vs_main", "fs_vary", RB, 1, 0, 1, G_BLEND, B_MASK, 0, 0, 0, 0},
  {"r_bl_f16",    "vs_main", "fs_vary", MTLPixelFormatRGBA16Float, 1, 0, 1, G_BLEND, B_ALPHA, 0, 0, 0, 0},
  // multisampling
  {"r_ms2",        "vs_main", "fs_const", RB, 1, 0, 2, G_TRI, 0, 0, 0, 0, 0},
  {"r_ms4",        "vs_main", "fs_const", RB, 1, 0, 4, G_TRI, 0, 0, 0, 0, 0},
  {"r_ms8",        "vs_main", "fs_const", RB, 1, 0, 8, G_TRI, 0, 0, 0, 0, 0},
  {"r_ms4_depth",  "vs_main", "fs_vary",  RB, 1, MTLPixelFormatDepth32Float, 4, G_OVL, 0, D_LESS, 0, 0, 0},
  {"r_ms4_sample", "vs_main", "fs_sample", RB, 1, 0, 4, G_TRI, 0, 0, 0, 0, 0},
  // textures in the fragment shader (gates 12, 16, 17)
  {"r_tex_nearest", "vs_main", "fs_tex", RB, 1, 0, 1, G_QUAD, 0, 0, TK_2D, S_NEAREST, 0},
  {"r_tex_linear",  "vs_main", "fs_tex", RB, 1, 0, 1, G_QUAD, 0, 0, TK_2D, S_LINEAR, 0},
  {"r_tex_mip",     "vs_main", "fs_tex", RB, 1, 0, 1, G_QSMALL, 0, 0, TK_2D, S_MIPLIN, 0},
  {"r_tex_aniso",   "vs_main", "fs_tex", RB, 1, 0, 1, G_QANISO, 0, 0, TK_2D, S_ANISO, 0},
  {"r_tex_repeat",  "vs_main", "fs_tex", RB, 1, 0, 1, G_QUV2, 0, 0, TK_2D, S_REPEAT, 0},
  {"r_tex_mirror",  "vs_main", "fs_tex", RB, 1, 0, 1, G_QUV2, 0, 0, TK_2D, S_MIRROR, 0},
  {"r_tex_border",  "vs_main", "fs_tex", RB, 1, 0, 1, G_QUV2, 0, 0, TK_2D, S_BORDER, 0},
  {"r_tex_lod",     "vs_main", "fs_texlod", RB, 1, 0, 1, G_QUAD, 0, 0, TK_2D, S_MIPLIN, 0},
  {"r_tex_array",   "vs_main", "fs_tex_arr", RB, 1, 0, 1, G_QUAD, 0, 0, TK_ARR, S_NEAREST, 0},
  {"r_tex_cube",    "vs_main", "fs_tex_cube", RB, 1, 0, 1, G_QUAD, 0, 0, TK_CUBE, S_NEAREST, 0},
  {"r_tex_3d",      "vs_main", "fs_tex_3d", RB, 1, 0, 1, G_QUAD, 0, 0, TK_3D, S_NEAREST, 0},
  {"r_tex_astc",    "vs_main", "fs_tex", RB, 1, 0, 1, G_QUAD, 0, 0, TK_ASTC4, S_NEAREST, 0},
  {"r_tex_bc1",     "vs_main", "fs_tex", RB, 1, 0, 1, G_QUAD, 0, 0, TK_BC1, S_NEAREST, 0},
  {"r_tex_bc3",     "vs_main", "fs_tex", RB, 1, 0, 1, G_QUAD, 0, 0, TK_BC3, S_NEAREST, 0},
  {"r_texf_rgba16f", "vs_main", "fs_tex", RB, 1, 0, 1, G_QUAD, 0, 0, TK_RGBA16F, S_NEAREST, 0},
  {"r_texf_rgba32f", "vs_main", "fs_tex", RB, 1, 0, 1, G_QUAD, 0, 0, TK_RGBA32F, S_NEAREST, 0},
  {"r_texf_r8",      "vs_main", "fs_tex", RB, 1, 0, 1, G_QUAD, 0, 0, TK_R8, S_NEAREST, 0},
  {"r_texf_rg8",     "vs_main", "fs_tex", RB, 1, 0, 1, G_QUAD, 0, 0, TK_RG8, S_NEAREST, 0},
  {"r_texf_rgb10a2", "vs_main", "fs_tex", RB, 1, 0, 1, G_QUAD, 0, 0, TK_RGB10A2, S_NEAREST, 0},
  {"r_texf_bgra8",   "vs_main", "fs_tex", RB, 1, 0, 1, G_QUAD, 0, 0, TK_BGRA8, S_NEAREST, 0},
  {"r_texf_srgb",    "vs_main", "fs_tex", RB, 1, 0, 1, G_QUAD, 0, 0, TK_SRGB, S_LINEAR, 0},
  // rasteriser state, queries, targets
  {"r_scissor",   "vs_main", "fs_vary", RB, 1, 0, 1, G_VARY, 0, 0, 0, 0, F_SCISSOR},
  {"r_viewport",  "vs_main", "fs_vary", RB, 1, 0, 1, G_VARY, 0, 0, 0, 0, F_VIEWPORT},
  {"r_cull",      "vs_main", "fs_vary", RB, 1, 0, 1, G_OVLREV, 0, 0, 0, 0, F_CULL},
  {"r_wire",      "vs_main", "fs_vary", RB, 1, 0, 1, G_VARY, 0, 0, 0, 0, F_WIRE},
  {"r_discard",   "vs_main", "fs_discard", RB, 1, 0, 1, G_VARY, 0, 0, 0, 0, 0},
  {"r_occl",      "vs_main", "fs_vary", RB, 1, MTLPixelFormatDepth32Float, 1, G_OVL, 0, D_LESS, 0, 0, F_OCCL},
  {"r_mrt4",      "vs_main", "fs_mrt",  RB, 4, 0, 1, G_VARY, 0, 0, 0, 0, 0},
  {"r_mrt4_f16",  "vs_main", "fs_mrt",  MTLPixelFormatRGBA16Float, 4, 0, 1, G_VARY, 0, 0, 0, 0, 0},
  // tiler under load: 600k small triangles (2 draws of 300k) with 8 varyings each, 2048x2048 (parameter buffer growth, partial render)
  {"r_tiler_big", "vs_proc", "fs_big",  RB, 1, 0, 1, G_TILER, 0, 0, 0, 0, F_BENCH, 2048, 2048},
};
#define NRS ((int)(sizeof rscenes / sizeof rscenes[0]))

typedef struct { float pos[4]; float col[4]; float uv[2]; float pad[2]; } Vtx;
static Vtx V(float x, float y, float z, float r, float g, float b, float a, float u, float v) { Vtx t = { {x, y, z, 1}, {r, g, b, a}, {u, v}, {0, 0} }; return t; }
static NSUInteger make_verts(int g, Vtx *v) {
  NSUInteger n = 0;
  switch (g) {
    case G_TRI:  v[n++] = V(-0.8f, -0.8f, 0.5f, 1, 0.5f, 0.25f, 1, 0, 1); v[n++] = V(0.8f, -0.8f, 0.5f, 1, 0.5f, 0.25f, 1, 1, 1); v[n++] = V(0.0f, 0.8f, 0.5f, 1, 0.5f, 0.25f, 1, 0.5f, 0); break;
    case G_VARY: case G_INST: case G_IND:
      v[n++] = V(-0.8f, -0.8f, 0.5f, 1, 0, 0, 1, 0, 1); v[n++] = V(0.8f, -0.8f, 0.5f, 0, 1, 0, 1, 1, 1); v[n++] = V(0.0f, 0.8f, 0.5f, 0, 0, 1, 1, 0.5f, 0); break;
    case G_TRI2:
      v[n++] = V(-0.9f, -0.9f, 0.5f, 1, 0, 0, 1, 0, 0); v[n++] = V(-0.1f, -0.9f, 0.5f, 1, 0, 0, 1, 0, 0); v[n++] = V(-0.5f, -0.1f, 0.5f, 1, 0, 0, 1, 0, 0);
      v[n++] = V(0.1f, 0.1f, 0.5f, 0, 1, 0, 1, 0, 0); v[n++] = V(0.9f, 0.1f, 0.5f, 0, 1, 0, 1, 0, 0); v[n++] = V(0.5f, 0.9f, 0.5f, 0, 1, 0, 1, 0, 0); break;
    case G_QIDX16: case G_QIDX32: case G_INDIDX:
      v[n++] = V(-0.7f, -0.7f, 0.5f, 1, 0, 0, 1, 0, 1); v[n++] = V(0.7f, -0.7f, 0.5f, 0, 1, 0, 1, 1, 1); v[n++] = V(0.7f, 0.7f, 0.5f, 0, 0, 1, 1, 1, 0); v[n++] = V(-0.7f, 0.7f, 0.5f, 1, 1, 0, 1, 0, 0); break;
    case G_POINTS: v[n++] = V(-0.6f, -0.6f, 0.5f, 1, 0, 0, 1, 0, 0); v[n++] = V(0.6f, -0.6f, 0.5f, 0, 1, 0, 1, 0, 0); v[n++] = V(0.6f, 0.6f, 0.5f, 0, 0, 1, 1, 0, 0); v[n++] = V(-0.6f, 0.6f, 0.5f, 1, 1, 0, 1, 0, 0); break;
    case G_LINES: v[n++] = V(-0.8f, -0.8f, 0.5f, 1, 0, 0, 1, 0, 0); v[n++] = V(0.8f, 0.8f, 0.5f, 0, 1, 0, 1, 0, 0); v[n++] = V(-0.8f, 0.8f, 0.5f, 0, 0, 1, 1, 0, 0); v[n++] = V(0.8f, -0.8f, 0.5f, 1, 1, 0, 1, 0, 0); break;
    case G_LSTRIP: v[n++] = V(-0.8f, -0.8f, 0.5f, 1, 0, 0, 1, 0, 0); v[n++] = V(-0.4f, 0.8f, 0.5f, 0, 1, 0, 1, 0, 0); v[n++] = V(0.0f, -0.8f, 0.5f, 0, 0, 1, 1, 0, 0); v[n++] = V(0.8f, 0.8f, 0.5f, 1, 1, 0, 1, 0, 0); break;
    case G_TSTRIP: v[n++] = V(-0.8f, -0.8f, 0.5f, 1, 0, 0, 1, 0, 0); v[n++] = V(-0.8f, 0.8f, 0.5f, 0, 1, 0, 1, 0, 0); v[n++] = V(0.0f, -0.8f, 0.5f, 0, 0, 1, 1, 0, 0);
      v[n++] = V(0.0f, 0.8f, 0.5f, 1, 1, 0, 1, 0, 0); v[n++] = V(0.8f, -0.8f, 0.5f, 1, 0, 1, 1, 0, 0); break;
    case G_QUAD: case G_QSMALL: case G_QANISO: case G_QUV2: {
      float hx = 0.9f, hy = 0.9f, uvm = 1.0f;
      if (g == G_QSMALL) { hx = hy = 0.0625f; } else if (g == G_QANISO) { hx = 0.9f; hy = 0.1f; } else if (g == G_QUV2) uvm = 2.0f;
      v[n++] = V(-hx, -hy, 0.5f, 1, 1, 1, 1, 0, uvm); v[n++] = V(hx, -hy, 0.5f, 1, 1, 1, 1, uvm, uvm); v[n++] = V(hx, hy, 0.5f, 1, 1, 1, 1, uvm, 0);
      v[n++] = V(-hx, -hy, 0.5f, 1, 1, 1, 1, 0, uvm); v[n++] = V(hx, hy, 0.5f, 1, 1, 1, 1, uvm, 0); v[n++] = V(-hx, hy, 0.5f, 1, 1, 1, 1, 0, 0); break; }
    case G_BLEND: v[n++] = V(-0.8f, -0.8f, 0.5f, 0.9f, 0.3f, 0.1f, 0.5f, 0, 0); v[n++] = V(0.8f, -0.8f, 0.5f, 0.9f, 0.3f, 0.1f, 0.5f, 0, 0); v[n++] = V(0.0f, 0.8f, 0.5f, 0.9f, 0.3f, 0.1f, 0.5f, 0, 0); break;
    case G_OVL: case G_OVLREV: case G_COPL: {   // A (green, near) first, B (red, far) second; COPL: same depth; OVLREV: B has reversed winding
      float za = 0.2f, zb = 0.6f; if (g == G_COPL) za = zb = 0.5f;
      v[n++] = V(-0.8f, -0.8f, za, 0, 1, 0, 1, 0, 0); v[n++] = V(0.4f, -0.8f, za, 0, 1, 0, 1, 0, 0); v[n++] = V(-0.2f, 0.6f, za, 0, 1, 0, 1, 0, 0);
      if (g == G_OVLREV) { v[n++] = V(-0.4f, -0.6f, zb, 1, 0, 0, 1, 0, 0); v[n++] = V(0.2f, 0.8f, zb, 1, 0, 0, 1, 0, 0); v[n++] = V(0.8f, -0.6f, zb, 1, 0, 0, 1, 0, 0); }
      else { v[n++] = V(-0.4f, -0.6f, zb, 1, 0, 0, 1, 0, 0); v[n++] = V(0.8f, -0.6f, zb, 1, 0, 0, 1, 0, 0); v[n++] = V(0.2f, 0.8f, zb, 1, 0, 0, 1, 0, 0); }
      break; }
  }
  return n;
}
static size_t fmt_bpp(MTLPixelFormat f) {
  switch (f) { case MTLPixelFormatR8Unorm: return 1; case MTLPixelFormatRG8Unorm: case MTLPixelFormatR16Float: return 2;
    case MTLPixelFormatRGBA16Float: case MTLPixelFormatRG32Float: case MTLPixelFormatRGBA16Unorm: return 8; case MTLPixelFormatRGBA32Float: return 16; default: return 4; }
}
static void setstencil(MTLStencilDescriptor *d, MTLCompareFunction c, MTLStencilOperation fail, MTLStencilOperation dfail, MTLStencilOperation pass, uint32_t rm, uint32_t wm) {
  d.stencilCompareFunction = c; d.stencilFailureOperation = fail; d.depthFailureOperation = dfail; d.depthStencilPassOperation = pass; d.readMask = rm; d.writeMask = wm;
}
// depth/stencil state for draw number `draw` (0 or 1); *ref gets the stencil reference, *clearDepth the depth clear value
static id<MTLDepthStencilState> mkds(id<MTLDevice> dev, int ds, BOOL hasStencil, int draw, uint32_t *ref, double *clearDepth) {
  MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
  d.depthCompareFunction = MTLCompareFunctionAlways; d.depthWriteEnabled = NO; *ref = 0; *clearDepth = 1.0;
  switch (ds) {
    case D_LESS: d.depthCompareFunction = MTLCompareFunctionLess; d.depthWriteEnabled = YES; break;
    case D_LESS_NOW: d.depthCompareFunction = MTLCompareFunctionLess; break;
    case D_GREATER: d.depthCompareFunction = MTLCompareFunctionGreater; d.depthWriteEnabled = YES; *clearDepth = 0.0; break;
    case D_ALWAYS: d.depthWriteEnabled = YES; break;
    case D_EQUAL: if (draw == 0) d.depthWriteEnabled = YES; else d.depthCompareFunction = MTLCompareFunctionEqual; break;
    case D_BIAS: if (draw == 0) d.depthWriteEnabled = YES; else d.depthCompareFunction = MTLCompareFunctionLess; break;
    case D_ST_INC: if (hasStencil) { if (draw == 0) setstencil(d.frontFaceStencil, MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationIncrementClamp, 0xff, 0xff);
        else { setstencil(d.frontFaceStencil, MTLCompareFunctionEqual, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationKeep, 0xff, 0xff); *ref = 1; }
        d.backFaceStencil = d.frontFaceStencil; } break;
    case D_ST_REPL: if (hasStencil) { if (draw == 0) { setstencil(d.frontFaceStencil, MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationReplace, 0xff, 0xff); *ref = 5; }
        else { setstencil(d.frontFaceStencil, MTLCompareFunctionNotEqual, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationKeep, 0xff, 0xff); *ref = 5; }
        d.backFaceStencil = d.frontFaceStencil; } break;
    case D_ST_INV: if (hasStencil) { if (draw == 0) setstencil(d.frontFaceStencil, MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationInvert, 0xff, 0xff);
        else { setstencil(d.frontFaceStencil, MTLCompareFunctionEqual, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationKeep, 0xf0, 0xff); *ref = 0xff; }
        d.backFaceStencil = d.frontFaceStencil; } break;
    case D_ST_TWO: if (hasStencil) { if (draw == 0) {
          setstencil(d.frontFaceStencil, MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationIncrementWrap, 0xff, 0xff);
          setstencil(d.backFaceStencil, MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationDecrementWrap, 0xff, 0xff);
        } else { setstencil(d.frontFaceStencil, MTLCompareFunctionEqual, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationKeep, 0xff, 0xff); d.backFaceStencil = d.frontFaceStencil; *ref = 1; } } break;
  }
  return [dev newDepthStencilStateWithDescriptor:d];
}
static BOOL fmt_has_stencil(MTLPixelFormat f) { return f == MTLPixelFormatDepth32Float_Stencil8 || f == MTLPixelFormatDepth24Unorm_Stencil8 || f == MTLPixelFormatStencil8; }
static BOOL fmt_has_depth(MTLPixelFormat f) { return f != 0 && f != MTLPixelFormatStencil8; }

static id<MTLSamplerState> mksampler(id<MTLDevice> dev, int sp) {
  MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
  sd.minFilter = sp == S_NEAREST ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear; sd.magFilter = sd.minFilter;
  sd.mipFilter = (sp == S_MIPLIN || sp == S_ANISO) ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNotMipmapped;
  if (sp == S_ANISO) sd.maxAnisotropy = 16;
  MTLSamplerAddressMode am = sp == S_REPEAT ? MTLSamplerAddressModeRepeat : sp == S_MIRROR ? MTLSamplerAddressModeMirrorRepeat : sp == S_BORDER ? MTLSamplerAddressModeClampToBorderColor : MTLSamplerAddressModeClampToEdge;
  sd.sAddressMode = am; sd.tAddressMode = am; sd.rAddressMode = am;
  if (sp == S_BORDER) sd.borderColor = MTLSamplerBorderColorOpaqueWhite;
  return [dev newSamplerStateWithDescriptor:sd];
}
static void setblend(MTLRenderPipelineColorAttachmentDescriptor *c, int b) {
  if (b == B_NONE) return;
  if (b == B_MASK) { c.writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskAlpha; return; }
  c.blendingEnabled = YES; c.rgbBlendOperation = MTLBlendOperationAdd; c.alphaBlendOperation = MTLBlendOperationAdd;
  c.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha; c.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
  c.sourceAlphaBlendFactor = MTLBlendFactorOne; c.destinationAlphaBlendFactor = MTLBlendFactorZero;
  switch (b) {
    case B_PREMUL: c.sourceRGBBlendFactor = MTLBlendFactorOne; break;
    case B_ADD: c.sourceRGBBlendFactor = MTLBlendFactorOne; c.destinationRGBBlendFactor = MTLBlendFactorOne; c.sourceAlphaBlendFactor = MTLBlendFactorOne; c.destinationAlphaBlendFactor = MTLBlendFactorOne; break;
    case B_REVSUB: c.rgbBlendOperation = MTLBlendOperationReverseSubtract; c.alphaBlendOperation = MTLBlendOperationReverseSubtract; c.sourceRGBBlendFactor = MTLBlendFactorOne; c.destinationRGBBlendFactor = MTLBlendFactorOne; c.destinationAlphaBlendFactor = MTLBlendFactorOne; break;
    case B_MIN: c.rgbBlendOperation = MTLBlendOperationMin; c.alphaBlendOperation = MTLBlendOperationMin; c.sourceRGBBlendFactor = MTLBlendFactorOne; c.destinationRGBBlendFactor = MTLBlendFactorOne; break;
    case B_MAX: c.rgbBlendOperation = MTLBlendOperationMax; c.alphaBlendOperation = MTLBlendOperationMax; c.sourceRGBBlendFactor = MTLBlendFactorOne; c.destinationRGBBlendFactor = MTLBlendFactorOne; break;
    case B_MULT: c.sourceRGBBlendFactor = MTLBlendFactorDestinationColor; c.destinationRGBBlendFactor = MTLBlendFactorZero; break;
    case B_CONST: c.sourceRGBBlendFactor = MTLBlendFactorBlendColor; c.destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor; break;
    case B_DUAL: c.sourceRGBBlendFactor = MTLBlendFactorSource1Color; c.destinationRGBBlendFactor = MTLBlendFactorOneMinusSource1Color; c.sourceAlphaBlendFactor = MTLBlendFactorSource1Alpha; break;
  }
}

static int run_render(id<MTLDevice> dev, RS *s) {
  NSError *err = nil;
  NSUInteger W = s->w ? s->w : 64, H = s->h ? s->h : 64; int ns = s->samples; int g = s->geom; int nc = s->ncolor;
  if (ns > 1 && ![dev supportsTextureSampleCount:ns]) { SCN(@"SKIP: sample count %d not supported", ns); return 7; }
  if (s->dfmt == MTLPixelFormatDepth24Unorm_Stencil8 && !dev.depth24Stencil8PixelFormatSupported) { SCN(@"SKIP: Depth24Unorm_Stencil8 not supported"); return 7; }
  BOOL hasD = fmt_has_depth(s->dfmt), hasS = fmt_has_stencil(s->dfmt);
  id<MTLFunction> vs = rfunc(dev, s->vs), fs = rfunc(dev, s->fs);
  if (!vs || !fs) return 3;
  Vtx vtx[12]; NSUInteger nv = make_verts(g, vtx);
  id<MTLBuffer> vb = nv ? [dev newBufferWithBytes:vtx length:sizeof(Vtx) * nv options:MTLResourceStorageModeShared] : nil;
  if (vb) describe_buf(@"vertex", vb);
  id<MTLBuffer> ib = nil, ind = nil;
  if (g == G_QIDX16 || g == G_INDIDX) { uint16_t i16[6] = {0, 1, 2, 0, 2, 3}; ib = [dev newBufferWithBytes:i16 length:sizeof i16 options:MTLResourceStorageModeShared]; }
  if (g == G_QIDX32) { uint32_t i32[6] = {0, 1, 2, 0, 2, 3}; ib = [dev newBufferWithBytes:i32 length:sizeof i32 options:MTLResourceStorageModeShared]; }
  if (ib) describe_buf(@"index", ib);
  if (g == G_IND) { uint32_t a[4] = {3, 3, 0, 0}; ind = [dev newBufferWithBytes:a length:sizeof a options:MTLResourceStorageModeShared]; }       // vertexCount, instanceCount, vertexStart, baseInstance
  if (g == G_INDIDX) { uint32_t a[5] = {6, 3, 0, 0, 0}; ind = [dev newBufferWithBytes:a length:sizeof a options:MTLResourceStorageModeShared]; }   // indexCount, instanceCount, indexStart, baseVertex, baseInstance
  if (ind) describe_buf(@"indirect-args", ind);

  // targets
  NSMutableArray *color = [NSMutableArray array], *msaa = [NSMutableArray array];
  for (int i = 0; i < nc; i++) {
    MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:s->fmt width:W height:H mipmapped:NO];
    cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; cd.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [dev newTextureWithDescriptor:cd]; if (!t) { SCN(@"colour target alloc failed"); return 6; }
    [color addObject:t]; describe_tex([NSString stringWithFormat:@"color%d", i], t);
    if (ns > 1) {
      MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:s->fmt width:W height:H mipmapped:NO];
      md.textureType = MTLTextureType2DMultisample; md.sampleCount = ns; md.usage = MTLTextureUsageRenderTarget; md.storageMode = MTLStorageModePrivate;
      id<MTLTexture> m = [dev newTextureWithDescriptor:md]; if (!m) { SCN(@"msaa target alloc failed"); return 6; }
      [msaa addObject:m]; describe_tex([NSString stringWithFormat:@"msaa%d", i], m);
    }
  }
  id<MTLTexture> dtex = nil;
  if (s->dfmt) {
    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:s->dfmt width:W height:H mipmapped:NO];
    if (ns > 1) { dd.textureType = MTLTextureType2DMultisample; dd.sampleCount = ns; }
    dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = ns > 1 ? MTLStorageModePrivate : MTLStorageModeShared;
    dtex = [dev newTextureWithDescriptor:dd]; if (!dtex) { SCN(@"depth target alloc failed"); return 6; }
    describe_tex(@"depth", dtex);
  }
  id<MTLTexture> src = nil; id<MTLSamplerState> smp = nil;
  if (s->tex) { src = make_tex(dev, s->tex, @"source"); if (!src) return 6; smp = mksampler(dev, s->samp); }

  // pipeline
  MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = vs; pd.fragmentFunction = fs;
  for (int i = 0; i < nc; i++) pd.colorAttachments[i].pixelFormat = s->fmt;
  setblend(pd.colorAttachments[0], s->blend);
  if (ns > 1) pd.rasterSampleCount = ns;
  if (hasD) pd.depthAttachmentPixelFormat = s->dfmt;
  if (hasS) pd.stencilAttachmentPixelFormat = s->dfmt;
  if (g == G_POINTS) pd.inputPrimitiveTopology = MTLPrimitiveTopologyClassPoint;
  id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
  if (!pso) { SCN(@"PIPELINE FAILED: %@", err); return 4; }
  save_archive(dev, pd, nil, nil);

  // pass
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  for (int i = 0; i < nc; i++) {
    MTLRenderPassColorAttachmentDescriptor *ca = rp.colorAttachments[i];
    ca.loadAction = MTLLoadActionClear;
    if (s->flags & F_CLEARVAL) ca.clearColor = MTLClearColorMake(0x11 / 255.0, 0x22 / 255.0, 0x33 / 255.0, 0x44 / 255.0);
    else if (g == G_BLEND) ca.clearColor = MTLClearColorMake(0.2, 0.4, 0.6, 0.8);
    else ca.clearColor = MTLClearColorMake(0, 0, 0, 1);
    if (ns > 1) { ca.texture = msaa[i]; ca.resolveTexture = color[i]; ca.storeAction = MTLStoreActionMultisampleResolve; }
    else { ca.texture = color[i]; ca.storeAction = MTLStoreActionStore; }
  }
  uint32_t ref0 = 0, ref1 = 0; double cdepth = 1.0, dummy = 1.0;
  id<MTLDepthStencilState> ds0 = nil, ds1 = nil;
  if (s->dfmt) {
    ds0 = mkds(dev, s->ds, hasS, 0, &ref0, &cdepth); ds1 = mkds(dev, s->ds, hasS, 1, &ref1, &dummy);
    if (hasD) { rp.depthAttachment.texture = dtex; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = cdepth; rp.depthAttachment.storeAction = ns > 1 ? MTLStoreActionDontCare : MTLStoreActionStore; }
    if (hasS) { rp.stencilAttachment.texture = dtex; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 0; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; }
  }
  id<MTLBuffer> vis = nil;
  if (s->flags & F_OCCL) { vis = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared]; memset(vis.contents, 0xee, 64); rp.visibilityResultBuffer = vis; describe_buf(@"visibility", vis); }

  id<MTLCommandQueue> q = [dev newCommandQueue];
  id<MTLCommandBuffer> cb = [q commandBuffer];
  id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
  if (g != G_NONE) {
    [e setRenderPipelineState:pso];
    if (vb) [e setVertexBuffer:vb offset:0 atIndex:0];
    if (src) { [e setFragmentTexture:src atIndex:0]; [e setFragmentSamplerState:smp atIndex:0]; }
    if (s->flags & F_SCISSOR) [e setScissorRect:(MTLScissorRect){16, 16, 32, 32}];
    if (s->flags & F_VIEWPORT) [e setViewport:(MTLViewport){8, 8, 48, 40, 0.25, 0.75}];
    if (s->flags & F_CULL) { [e setCullMode:MTLCullModeBack]; [e setFrontFacingWinding:MTLWindingCounterClockwise]; }
    if (s->flags & F_WIRE) [e setTriangleFillMode:MTLTriangleFillModeLines];
    if (s->blend == B_CONST) [e setBlendColorRed:0.75f green:0.5f blue:0.25f alpha:1.0f];
    switch (g) {
      case G_OVL: case G_OVLREV: case G_COPL:
        for (int d = 0; d < 2; d++) {
          if (ds0) [e setDepthStencilState:d ? ds1 : ds0];
          if (hasS) [e setStencilReferenceValue:d ? ref1 : ref0];
          if (d == 1 && (s->flags & F_BIAS)) [e setDepthBias:-1000000.0f slopeScale:0.0f clamp:0.0f];
          if (vis) [e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8 * d];
          [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:3 * d vertexCount:3];
        }
        break;
      case G_QIDX16: [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0]; break;
      case G_QIDX32: [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:0]; break;
      case G_INST: [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:3]; break;
      case G_IND: [e drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ind indirectBufferOffset:0]; break;
      case G_INDIDX: [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 indirectBuffer:ind indirectBufferOffset:0]; break;
      case G_POINTS: [e drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4]; break;
      case G_LINES: [e drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4]; break;
      case G_LSTRIP: [e drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:4]; break;
      case G_TSTRIP: [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:5]; break;
      case G_TILER: for (int d = 0; d < 2; d++) [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:900000]; break;
      default: [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:nv]; break;
    }
  }
  [e endEncoding];
  SCN(@"SCENE %s target %lux%lu fmt=%lu samples=%d targets=%d geom=%d blend=%d ds=%d", s->name, (unsigned long)W, (unsigned long)H, (unsigned long)s->fmt, ns, nc, g, s->blend, s->ds);
  int rc = commit_wait(cb, YES, "arm-commit");
  for (int i = 0; i < nc; i++) save_tex([NSString stringWithFormat:@"color%d", i], color[i], fmt_bpp(s->fmt));
  if (dtex && ns == 1 && (s->dfmt == MTLPixelFormatDepth32Float)) save_tex(@"depth", dtex, 4);
  if (dtex && ns == 1 && (s->dfmt == MTLPixelFormatDepth16Unorm)) save_tex(@"depth", dtex, 2);
  if (vis) { note_file(@"visibility.bin", [NSData dataWithBytes:vis.contents length:64]); uint64_t *p = vis.contents; SCN(@"VISIBILITY slot0=%llu slot1=%llu", (unsigned long long)p[0], (unsigned long long)p[1]); }
  if (s->flags & F_BENCH) for (int r = 0; r < 3; r++) {   // same pass again, unarmed, timing only
    id<MTLCommandBuffer> c2 = [q commandBuffer]; id<MTLRenderCommandEncoder> e2 = [c2 renderCommandEncoderWithDescriptor:rp];
    [e2 setRenderPipelineState:pso]; for (int d = 0; d < 2; d++) [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:900000];
    [e2 endEncoding]; double t0 = now_ms(); [c2 commit]; [c2 waitUntilCompleted];
    SCN(@"BENCH %s run %d wall_ms=%.3f gpu_ms=%.3f status=%ld", s->name, r + 1, now_ms() - t0, (c2.GPUEndTime - c2.GPUStartTime) * 1000.0, (long)c2.status);
  }
  return rc;
}

// ---- tessellation: post-tessellation vertex function, one triangle patch, factors 4/4/4/4 written by the CPU ----
static int run_tess(id<MTLDevice> dev, BOOL wire) {
  NSError *err = nil; NSUInteger W = 64, H = 64;
  id<MTLFunction> vs = rfunc(dev, "vs_tess"), fs = rfunc(dev, "fs_vary");
  if (!vs || !fs) return 3;
  Vtx vtx[3]; vtx[0] = V(-0.8f, -0.8f, 0.5f, 1, 0, 0, 1, 0, 0); vtx[1] = V(0.8f, -0.8f, 0.5f, 0, 1, 0, 1, 0, 0); vtx[2] = V(0.0f, 0.8f, 0.5f, 0, 0, 1, 1, 0, 0);
  id<MTLBuffer> vb = [dev newBufferWithBytes:vtx length:sizeof vtx options:MTLResourceStorageModeShared]; describe_buf(@"controlpoints", vb);
  uint16_t fac[4] = {0x4400, 0x4400, 0x4400, 0x4400};   // half 4.0: three edge factors and the inside factor
  id<MTLBuffer> fb = [dev newBufferWithBytes:fac length:sizeof fac options:MTLResourceStorageModeShared]; describe_buf(@"tessfactors", fb);
  MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
  cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; cd.storageMode = MTLStorageModeShared;
  id<MTLTexture> color = [dev newTextureWithDescriptor:cd]; describe_tex(@"color0", color);
  MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
  vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
  vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
  vd.layouts[0].stride = sizeof(Vtx); vd.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint; vd.layouts[0].stepRate = 1;
  MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = vs; pd.fragmentFunction = fs; pd.vertexDescriptor = vd; pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
  pd.tessellationPartitionMode = MTLTessellationPartitionModePow2; pd.maxTessellationFactor = 16;
  pd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionConstant; pd.tessellationOutputWindingOrder = MTLWindingCounterClockwise;
  pd.tessellationControlPointIndexType = MTLTessellationControlPointIndexTypeNone;
  id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
  if (!pso) { SCN(@"PIPELINE FAILED: %@", err); return 4; }
  save_archive(dev, pd, nil, nil);
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = color; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
  id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
  [e setRenderPipelineState:pso]; [e setVertexBuffer:vb offset:0 atIndex:0]; [e setTessellationFactorBuffer:fb offset:0 instanceStride:0];
  if (wire) [e setTriangleFillMode:MTLTriangleFillModeLines];
  [e drawPatches:3 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
  [e endEncoding];
  SCN(@"SCENE %s tessellation factor 4, wire=%d", wire ? "r_tess_wire" : "r_tess", wire);
  int rc = commit_wait(cb, YES, "arm-commit");
  save_tex(@"color0", color, 4);
  return rc;
}

// ---- mesh shader (Metal 3): one threadgroup builds one triangle ----
static NSString *kMeshSrc = MSL(
  struct MV { float4 pos [[position]]; float4 col; };
  using TM = metal::mesh<MV, void, 3, 1, metal::topology::triangle>;
  [[mesh]] void ms_tri(TM m, uint t [[thread_index_in_threadgroup]]) {
    if (t < 3u) { MV v; float2 p[3] = { float2(-0.8f, -0.8f), float2(0.8f, -0.8f), float2(0.0f, 0.8f) }; v.pos = float4(p[t], 0.5f, 1.0f); v.col = float4(t == 0u, t == 1u, t == 2u, 1.0f); m.set_vertex(t, v); m.set_index(t, t); }
    if (t == 0u) m.set_primitive_count(1u); }
);
static int run_mesh(id<MTLDevice> dev) {
  NSError *err = nil; NSUInteger W = 64, H = 64;
  id<MTLFunction> fs = rfunc(dev, "fs_mesh");
  id<MTLLibrary> ml = mklib(dev, kMeshSrc, YES, YES, @"ms_tri");
  if (!fs || !ml) return 3;
  id<MTLFunction> mf = [ml newFunctionWithName:@"ms_tri"];
  MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
  cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; cd.storageMode = MTLStorageModeShared;
  id<MTLTexture> color = [dev newTextureWithDescriptor:cd]; describe_tex(@"color0", color);
  MTLMeshRenderPipelineDescriptor *md = [MTLMeshRenderPipelineDescriptor new];
  md.meshFunction = mf; md.fragmentFunction = fs; md.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
  id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithMeshDescriptor:md options:MTLPipelineOptionNone reflection:nil error:&err];
  if (!pso) { SCN(@"PIPELINE FAILED: %@", err); return 4; }
  save_archive(dev, nil, nil, md);
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = color; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
  id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
  [e setRenderPipelineState:pso];
  [e drawMeshThreadgroups:MTLSizeMake(1, 1, 1) threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1) threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
  [e endEncoding];
  SCN(@"SCENE r_mesh mesh-only draw, 1 threadgroup");
  int rc = commit_wait(cb, YES, "arm-commit");
  save_tex(@"color0", color, 4);
  return rc;
}

// ---- ray tracing: build a one-triangle acceleration structure, then an 8x8 grid of rays in a compute kernel (both in one submit) ----
static int run_rt(id<MTLDevice> dev) {
  NSError *err = nil;
  if (!dev.supportsRaytracing) { SCN(@"SKIP: device.supportsRaytracing is NO"); return 7; }
  NSString *src = @"#include <metal_stdlib>\n#include <metal_raytracing>\nusing namespace metal;\nusing namespace metal::raytracing;\n"
    "kernel void k(primitive_acceleration_structure as [[buffer(0)]], device float *o [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
    "  ray r; r.origin = float3((float(g.x) + 0.5f) / 4.0f - 1.0f, (float(g.y) + 0.5f) / 4.0f - 1.0f, -1.0f); r.direction = float3(0.0f, 0.0f, 1.0f); r.min_distance = 0.0f; r.max_distance = 10.0f;\n"
    "  intersector<triangle_data> i; auto h = i.intersect(r, as); o[g.y * 8u + g.x] = h.type == intersection_type::triangle ? h.distance : -1.0f; }\n";
  MTLCompileOptions *co = [MTLCompileOptions new]; co.languageVersion = MTLLanguageVersion3_0;
  id<MTLLibrary> lib = [dev newLibraryWithSource:src options:co error:&err];
  if (!lib) { SCN(@"LIBRARY FAILED r_rt: %@", err); return 3; }
  MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new]; cd.computeFunction = [lib newFunctionWithName:@"k"];
  id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:cd options:MTLPipelineOptionNone reflection:nil error:&err];
  if (!pso) { SCN(@"PIPELINE FAILED: %@", err); return 4; }
  save_archive(dev, nil, cd, nil);
  float tri[9] = {-0.8f, -0.8f, 0.0f, 0.8f, -0.8f, 0.0f, 0.0f, 0.8f, 0.0f};
  id<MTLBuffer> vb = [dev newBufferWithBytes:tri length:sizeof tri options:MTLResourceStorageModeShared]; describe_buf(@"rt-vertices", vb);
  MTLAccelerationStructureTriangleGeometryDescriptor *gd = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
  gd.vertexBuffer = vb; gd.vertexStride = 12; gd.triangleCount = 1;
  MTLPrimitiveAccelerationStructureDescriptor *ad = [MTLPrimitiveAccelerationStructureDescriptor descriptor]; ad.geometryDescriptors = @[gd];
  MTLAccelerationStructureSizes sz = [dev accelerationStructureSizesWithDescriptor:ad];
  SCN(@"AS sizes: structure=%lu scratch=%lu refit=%lu", (unsigned long)sz.accelerationStructureSize, (unsigned long)sz.buildScratchBufferSize, (unsigned long)sz.refitScratchBufferSize);
  id<MTLAccelerationStructure> as = [dev newAccelerationStructureWithSize:sz.accelerationStructureSize];
  id<MTLBuffer> scratch = [dev newBufferWithLength:sz.buildScratchBufferSize ? sz.buildScratchBufferSize : 16 options:MTLResourceStorageModePrivate];
  id<MTLBuffer> out = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared]; memset(out.contents, 0, 256); describe_buf(@"out", out);
  id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
  id<MTLAccelerationStructureCommandEncoder> ae = [cb accelerationStructureCommandEncoder];
  [ae buildAccelerationStructure:as descriptor:ad scratchBuffer:scratch scratchBufferOffset:0]; [ae endEncoding];
  id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce setComputePipelineState:pso]; [ce setAccelerationStructure:as atBufferIndex:0]; [ce setBuffer:out offset:0 atIndex:1]; [ce useResource:as usage:MTLResourceUsageRead];
  [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
  SCN(@"SCENE r_rt build + intersect 8x8 rays (ray z from -1, triangle at z=0: hit distance 1.0 inside the triangle, -1 outside)");
  int rc = commit_wait(cb, YES, "arm-commit");
  note_file(@"out-b1.bin", [NSData dataWithBytes:out.contents length:256]);
  return rc;
}
