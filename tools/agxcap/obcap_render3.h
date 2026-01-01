// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Round 3 render scenes (r3_*): see capture3-scenes-report.md. Build order: obcap_common.h, obcap_render.h (Vtx, V, make_verts, mkds, save_tex, mksampler, ...), obcap_common2.h,
// obcap_render2.h (RS2/R2add/run_render2, rs2_add, rfunc2, save_ds2), then this file.
// Design rule: 64x64 target unless the property needs otherwise, colour attachments Clear + Store, ONE property different from the base triangle scene, deterministic contents.
// New shaders go into the round 2 dictionary (rs2_add) so that rfunc2 finds them; the pass programs are run_r3_geom, run_r3_tess, run_r3_mesh, run_r3_rtfrag.
// Gate 21 scenes (r3_geo_*_256) are plain RS2 scenes (P_GEO) run by run_render2.
// There is no Metal compiler on the Linux host: nothing here was compiled when it was written.

// ==== R3 TABLES BEGIN
enum { Q_GEOM = 1, Q_TESS, Q_MESH, Q_RTFRAG };
enum { X_PROC3 = 100, X_PROC3_I2, X_RESTART16, X_RESTART32, X_BASEV, X_BASEI, X_ATTR16, X_MBUF };
enum { CT_NONE = 0, CT_ETC2_RGB8, CT_EAC_R11, CT_EAC_RG11, CT_EAC_RGBA8, CT_BC4, CT_BC5, CT_BC6H, CT_BC7, CT_ASTC8, CT_ASTC8HDR };
enum { RT_NONE = 0, RT_MIP1, RT_SLICE1, RT_CUBE3, RT_3D2 };
enum { TV_TRI_POW2 = 0, TV_QUAD, TV_ODD, TV_EVEN, TV_GPU };
enum { SA_RESOLVE = 2, SA_STORE_RESOLVE = 3 };    // MTLStoreActionMultisampleResolve = 2, StoreAndMultisampleResolve = 3 (SA_STORE = 1, SA_DONTCARE = 0 from obcap_render2.h)
typedef struct {
  const char *name, *why, *gate;
  int prog;
  MTLPixelFormat fmt, dfmt;          // colour (0 none), depth/stencil (0 none)
  int ns, w, h;
  int geom, ds;                      // G_* of obcap_render.h or X_*, D_* of obcap_render.h (0 none)
  const char *vs, *fs;               // fs "" = no fragment function
  int cstore, dstore, sstore;        // MTLStoreAction values (1 Store, 2 MultisampleResolve, 3 both)
  int readout;                       // 1: per-sample read-out of the MSAA colour surface after the pass, 2: also of the MSAA depth surface
  int a2c, clamp, occl;              // alphaToCoverageEnabled, depthClipMode Clamp, visibilityResultMode (1 boolean, 2 counting)
  int ctex, rt, sub;                 // compressed source texture kind, render-target view (mip 1 / slice 1 / cube face 3 / 3-D plane 2), program variant
  int noopt, lossy;                  // allowGPUOptimizedContents NO, compressionType lossy
  int tier;
} R3;
static R3 r3s[160]; static int nr3;

static R3 *R3add(const char *name, const char *why, const char *gate, int prog) {
  R3 *r = &r3s[nr3++]; memset(r, 0, sizeof *r);
  r->name = strdup(name); r->why = strdup(why); r->gate = strdup(gate); r->prog = prog; r->fmt = MTLPixelFormatRGBA8Unorm; r->ns = 1; r->w = r->h = 64;
  r->geom = G_VARY; r->vs = "vs_main"; r->fs = "fs_vary"; r->cstore = SA_STORE; r->dstore = SA_STORE; r->sstore = SA_STORE; r->tier = 1;
  return r;
}

static void build_r3_shaders(void) {
  rs2_add(@"fs_a2c", MSL(fragment float4 fs_a2c(VOut in [[stage_in]]) { return float4(1.0f, 0.5f, 0.25f, in.uv.x); }));
  rs2_add(@"vs_zout", MSL(vertex VOut vs_zout(uint vid [[vertex_id]]) { const float3 p[3] = { float3(-0.8f, -0.8f, -0.5f), float3(0.8f, -0.8f, 1.5f), float3(0.0f, 0.8f, 0.5f) };
    VOut o; o.pos = float4(p[vid], 1.0f); o.col = float4(1.0f, 0.5f, 0.25f, 1.0f); o.uv = float2(0.0f); return o; }));
  rs2_add(@"vs_vparr", MSL(struct VV { float4 pos [[position]]; float4 col; float2 uv; uint vp [[viewport_array_index]]; };
    vertex VV vs_vparr(uint vid [[vertex_id]], uint iid [[instance_id]]) { const float2 p[3] = { float2(-0.9f, -0.9f), float2(0.9f, -0.9f), float2(0.0f, 0.9f) };
      VV o; o.pos = float4(p[vid], 0.5f, 1.0f); o.col = iid == 0u ? float4(1.0f, 0.0f, 0.0f, 1.0f) : float4(0.0f, 1.0f, 0.0f, 1.0f); o.uv = float2(0.0f); o.vp = iid; return o; }));
  rs2_add(@"vs_binst", MSL(vertex VOut vs_binst(const device Vtx *v [[buffer(0)]], uint vid [[vertex_id]], uint iid [[instance_id]], uint bi [[base_instance]]) {
    VOut o; o.pos = v[vid].pos; o.pos.xy = o.pos.xy * 0.4f + float2((float(iid - bi) - 0.5f) * 0.8f, 0.0f); o.col = float4(float(iid) * 0.25f, 1.0f - float(iid) * 0.25f, 0.5f, 1.0f); o.uv = v[vid].uv; return o; }));
  rs2_add(@"vs_attr16", MSL(struct A16 { float a0 [[attribute(0)]]; float2 a1 [[attribute(1)]]; float3 a2 [[attribute(2)]]; float4 a3 [[attribute(3)]]; half2 a4 [[attribute(4)]]; half4 a5 [[attribute(5)]];
      float4 a6 [[attribute(6)]]; float4 a7 [[attribute(7)]]; float2 a8 [[attribute(8)]]; short2 a9 [[attribute(9)]]; int a10 [[attribute(10)]]; uint a11 [[attribute(11)]]; float4 a12 [[attribute(12)]];
      uchar4 a13 [[attribute(13)]]; float4 a14 [[attribute(14)]]; float2 a15 [[attribute(15)]]; };
    vertex VOut vs_attr16(A16 in [[stage_in]]) { VOut o; o.pos = in.a3;
      float r = in.a0 + in.a1.x + in.a2.x + float(in.a4.x) + float(in.a5.x) + in.a6.x + in.a7.x + in.a8.x + float(in.a9.x) * 0.001f + float(in.a10) * 0.01f + float(in.a11) * 0.01f + in.a12.x + float(in.a13.x) * 0.01f + in.a14.x + in.a15.x;
      float g = in.a1.y + in.a2.y + float(in.a4.y) + float(in.a5.y) + in.a6.y + in.a7.y + in.a8.y + float(in.a9.y) * 0.001f + in.a12.y + float(in.a13.y) * 0.01f + in.a14.y + in.a15.y;
      float b = in.a2.z + float(in.a5.z) + in.a6.z + in.a7.z + in.a12.z + float(in.a13.z) * 0.01f + in.a14.z + float(in.a5.w) + in.a6.w + in.a12.w + float(in.a13.w) * 0.01f + in.a14.w + in.a3.x;
      o.col = float4(fract(abs(r)), fract(abs(g)), fract(abs(b)), 1.0f); o.uv = float2(0.0f); return o; }));
  rs2_add(@"vs_multibuf", MSL(struct MB { float4 pos [[attribute(0)]]; float4 col [[attribute(1)]]; float2 uv [[attribute(2)]]; };
    vertex VOut vs_multibuf(MB in [[stage_in]]) { VOut o; o.pos = in.pos; o.col = in.col; o.uv = in.uv; return o; }));
  rs2_add(@"fs_uint", MSL(fragment uint4 fs_uint(VOut in [[stage_in]]) { return uint4(in.col * 200.0f); }));
  rs2_add(@"fs_sint", MSL(fragment int4 fs_sint(VOut in [[stage_in]]) { return int4(in.col * 100.0f) - int4(50); }));
  rs2_add(@"vs_tessq", MSL(struct CPQ { float4 pos [[attribute(0)]]; float4 col [[attribute(1)]]; };
    [[patch(quad, 4)]] vertex VOut vs_tessq(patch_control_point<CPQ> cp [[stage_in]], float2 uv [[position_in_patch]]) {
      float4 p0 = mix(cp[0].pos, cp[1].pos, uv.x); float4 p1 = mix(cp[3].pos, cp[2].pos, uv.x); VOut o; o.pos = mix(p0, p1, uv.y); o.col = float4(uv, 0.5f, 1.0f); o.uv = uv; return o; }));
}

static void build_r3(void) {
  build_r3_shaders();
  R3 *r;
  // ---- gate 21: the tiler under load on a target that fits AGX_EXP_MAX (256x256 rgba8), Clear/Store; RS2 scenes run by run_render2 (before dump + after dump, tiler pool included) ----
  { uint32_t n[3] = {10000, 100000, 1000000}; const char *nn[3] = {"10k", "100k", "1m"};
    for (int i = 0; i < 3; i++) {
      RS2 *g = R2add(NAMEF(@"r3_geo_%s_256", nn[i]), "G21: n small triangles in one draw (vs_geo, no varyings) on a 256x256 rgba8 target, Clear/Store: tiler pool growth with a target that fits the replay", P_GEO);
      g->vs = "vs_geo"; g->fs = "fs_min"; g->w = g->h = 256; g->tris = n[i]; g->tsize = 0.01f; g->bench = 2; g->capmb = 16; g->maxdump = 4; g->tier = 9;
    } }
  // ---- gate 20: rasteriser state ----
  r = R3add("r3_a2c", "G20: alphaToCoverageEnabled, 4x MSAA, fragment alpha = u across a quad, StoreAndMultisampleResolve + per-sample read-out", "20", Q_GEOM);
  r->ns = 4; r->geom = G_QUAD; r->fs = "fs_a2c"; r->a2c = 1; r->cstore = SA_STORE_RESOLVE; r->readout = 1;
  r = R3add("r3_a2c_off", "G20: control for r3_a2c: same shader and 4x MSAA, alphaToCoverage off", "20", Q_GEOM);
  r->ns = 4; r->geom = G_QUAD; r->fs = "fs_a2c"; r->cstore = SA_STORE_RESOLVE; r->readout = 1;
  r = R3add("r3_a2c_1x", "G20: alphaToCoverageEnabled at 1 sample (alpha dithering / threshold without MSAA)", "20", Q_GEOM);
  r->geom = G_QUAD; r->fs = "fs_a2c"; r->a2c = 1;
  r = R3add("r3_depthclamp", "G20: depthClipMode Clamp, triangle with vertex z -0.5 / 1.5 / 0.5, D32F depth Always+write", "20", Q_GEOM);
  r->dfmt = MTLPixelFormatDepth32Float; r->geom = X_PROC3; r->vs = "vs_zout"; r->ds = D_ALWAYS; r->clamp = 1;
  r = R3add("r3_depthclip", "G20: control for r3_depthclamp: same triangle, default depth clip (clipped at z<0 and z>1)", "20", Q_GEOM);
  r->dfmt = MTLPixelFormatDepth32Float; r->geom = X_PROC3; r->vs = "vs_zout"; r->ds = D_ALWAYS;
  r = R3add("r3_scis_array", "G20: two viewports and two scissor rects (setViewports/setScissorRects count 2), vertex shader writes [[viewport_array_index]] = instance id, 2 instances", "20", Q_GEOM);
  r->geom = X_PROC3_I2; r->vs = "vs_vparr"; r->fs = "fs_vary";
  { struct { const char *n; int ds; int geom; const char *w; } st[4] = {
      {"r3_st_inc_store", D_ST_INC, G_OVL, "increment-clamp then compare equal 1"}, {"r3_st_repl_store", D_ST_REPL, G_OVL, "replace with ref 5 then compare not-equal"},
      {"r3_st_invert_store", D_ST_INV, G_OVL, "invert then compare with read mask 0xf0"}, {"r3_st_twosided_store", D_ST_TWO, G_OVLREV, "front increment-wrap, back decrement-wrap"} };
    for (int i = 0; i < 4; i++) { r = R3add(st[i].n, NAMEF(@"G20: stencil op %s, D32S8 with depth Store and stencil Store (the r_st_* scenes stored the stencil as DontCare)", st[i].w), "20", Q_GEOM);
      r->dfmt = MTLPixelFormatDepth32Float_Stencil8; r->geom = st[i].geom; r->ds = st[i].ds; } }
  r = R3add("r3_st_s8_store", "G20: stencil increment-clamp on a Stencil8 attachment with Store, colour target present", "20", Q_GEOM);
  r->dfmt = MTLPixelFormatStencil8; r->geom = G_OVL; r->ds = D_ST_INC;
  r = R3add("r3_occl_bool", "G20: visibilityResultMode Boolean, 2 draws (A near, B far and partly hidden), own 256-byte buffer, dumped before and after", "20", Q_GEOM);
  r->dfmt = MTLPixelFormatDepth32Float; r->geom = G_OVL; r->ds = D_LESS; r->occl = 1;
  r = R3add("r3_occl_count", "G20: control for r3_occl_bool: Counting mode, same two draws", "20", Q_GEOM);
  r->dfmt = MTLPixelFormatDepth32Float; r->geom = G_OVL; r->ds = D_LESS; r->occl = 2;
  // ---- gate 18: vertex fetch and draw forms ----
  r = R3add("r3_restart16", "G18: triangle strip with u16 indices, 0xffff (primitive restart) in the middle: two strips of 4 vertices", "18", Q_GEOM); r->geom = X_RESTART16;
  r = R3add("r3_restart32", "G18: triangle strip with u32 indices, 0xffffffff (primitive restart) in the middle", "18", Q_GEOM); r->geom = X_RESTART32;
  r = R3add("r3_basevertex", "G18: drawIndexedPrimitives baseVertex 3 (indices 0,1,2 -> vertices 3,4,5)", "18", Q_GEOM); r->geom = X_BASEV;
  r = R3add("r3_baseinst", "G18: drawPrimitives instanceCount 2 baseInstance 2 (instance_id includes the base, base_instance given)", "18", Q_GEOM); r->geom = X_BASEI; r->vs = "vs_binst";
  r = R3add("r3_vattr16", "G18: 16 vertex attributes in one MTLVertexDescriptor (float, float2/3/4, half2/4, uchar4n, char4n, ushort2n, short2, int, uint, uint1010102n, uchar4, short4n) + one per-instance attribute stepRate 2", "18", Q_GEOM);
  r->geom = X_ATTR16; r->vs = "vs_attr16";
  r = R3add("r3_vbuf_multi", "G18: [[stage_in]] from 3 vertex buffers with different strides (16, 32, 12), buffer offsets (32, 64, 24) and attribute offsets (0, 8, 4)", "18", Q_GEOM);
  r->geom = X_MBUF; r->vs = "vs_multibuf";
  // ---- gate 19: tessellation and mesh ----
  r = R3add("r3_tess_quad", "G19: quad domain, pow2, factors 4 (4 edges, 2 inside), 1 patch of 4 control points", "19", Q_TESS); r->sub = TV_QUAD;
  r = R3add("r3_tess_frac_odd", "G19: triangle domain, fractionalOdd partition, edge factors 3.5, inside 4.5", "19", Q_TESS); r->sub = TV_ODD;
  r = R3add("r3_tess_frac_even", "G19: triangle domain, fractionalEven partition, same factors as r3_tess_frac_odd", "19", Q_TESS); r->sub = TV_EVEN;
  r = R3add("r3_tess_gpu_factors", "G19: triangle pow2 factors 4 written by a compute pass in the same command buffer (factor buffer is GPU data)", "19", Q_TESS); r->sub = TV_GPU;
  r = R3add("r3_mesh_object", "G19: object shader (payload with 2 offsets, set_threadgroups_per_grid 2) + mesh shader, one triangle per mesh threadgroup, grid 1 object threadgroup", "19", Q_MESH);
  // ---- gate 16: target formats and views ----
  { struct { const char *n; MTLPixelFormat f; const char *fs; } fm[8] = {
      {"r3_fmt_rgba16unorm", MTLPixelFormatRGBA16Unorm, "fs_vary"}, {"r3_fmt_rg16unorm", MTLPixelFormatRG16Unorm, "fs_vary"}, {"r3_fmt_r16unorm", MTLPixelFormatR16Unorm, "fs_vary"},
      {"r3_fmt_r32uint", MTLPixelFormatR32Uint, "fs_uint"}, {"r3_fmt_rgba8uint", MTLPixelFormatRGBA8Uint, "fs_uint"}, {"r3_fmt_rgba32sint", MTLPixelFormatRGBA32Sint, "fs_sint"},
      {"r3_fmt_rgba8snorm", MTLPixelFormatRGBA8Snorm, "fs_vary"}, {"r3_fmt_rg11b10f", MTLPixelFormatRG11B10Float, "fs_vary"} };
    for (int i = 0; i < 8; i++) { r = R3add(fm[i].n, "G16: the r_tri vertex-colour triangle on a colour target of this format (16-bit norm, integer, snorm, packed float)", "16", Q_GEOM); r->fmt = fm[i].f; r->fs = fm[i].fs; } }
  r = R3add("r3_rt_mip1", "G16: render into mip level 1 of a 64x64 texture with 4 levels (the other levels are prefilled by an unarmed pass); all levels read back", "16", Q_GEOM); r->rt = RT_MIP1;
  r = R3add("r3_rt_slice1", "G16: render into slice 1 of a 4-slice 2-D array (other slices prefilled)", "16", Q_GEOM); r->rt = RT_SLICE1;
  r = R3add("r3_rt_cube3", "G16: render into face 3 of a cube texture (other faces prefilled)", "16", Q_GEOM); r->rt = RT_CUBE3;
  r = R3add("r3_rt_3d2", "G16: render into depth plane 2 of a 64x64x4 3-D texture (other planes prefilled)", "16", Q_GEOM); r->rt = RT_3D2;
  { struct { const char *n; MTLPixelFormat f; int ds; const char *w; } dd[4] = {
      {"r3_d16_only", MTLPixelFormatDepth16Unorm, D_LESS, "D16 depth-only pass"}, {"r3_s8_only", MTLPixelFormatStencil8, D_ST_INC, "S8 stencil-only pass"},
      {"r3_d32_only", MTLPixelFormatDepth32Float, D_LESS, "D32F depth-only pass"}, {"r3_d32s8_only", MTLPixelFormatDepth32Float_Stencil8, D_ST_INC, "D32S8 depth+stencil-only pass"} };
    for (int i = 0; i < 4; i++) { r = R3add(dd[i].n, NAMEF(@"G16: %s, no colour attachment, no fragment function: the target is the only allocation (cross-check of the sub-range path)", dd[i].w), "16", Q_GEOM);
      r->fmt = 0; r->dfmt = dd[i].f; r->geom = G_OVL; r->ds = dd[i].ds; r->fs = ""; } }
  r = R3add("r3_fbc_off", "G17: colour target with allowGPUOptimizedContents = NO (no lossless compression), Clear/Store on the r_tri triangle", "17", Q_GEOM); r->noopt = 1;
  r = R3add("r3_fbc_lossy", "G17: colour target with compressionType = lossy (set by KVC if the SDK has the property), Clear/Store on the r_tri triangle", "17", Q_GEOM); r->lossy = 1;
  // ---- gate 17: compressed textures sampled in a fragment shader (quad, nearest, fs_tex) ----
  { struct { const char *n; int k; } tx[10] = {
      {"r3_tex_etc2_rgb8", CT_ETC2_RGB8}, {"r3_tex_eac_r11", CT_EAC_R11}, {"r3_tex_eac_rg11", CT_EAC_RG11}, {"r3_tex_eac_rgba8", CT_EAC_RGBA8}, {"r3_tex_bc4", CT_BC4},
      {"r3_tex_bc5", CT_BC5}, {"r3_tex_bc6h", CT_BC6H}, {"r3_tex_bc7", CT_BC7}, {"r3_tex_astc_8x8", CT_ASTC8}, {"r3_tex_astc_hdr", CT_ASTC8HDR} };
    for (int i = 0; i < 10; i++) { r = R3add(tx[i].n, "G17: block-compressed texture of this format (hash blocks, valid encodings) sampled with nearest filtering over a full-target quad", "17", Q_GEOM);
      r->geom = G_QUAD; r->fs = "fs_tex"; r->ctex = tx[i].k; } }
  // ---- gate 25 ----
  r = R3add("r3_rt_frag", "G25: ray-triangle intersection in a fragment shader of a render pass (one primitive acceleration structure built before, 8x8 target, one ray per pixel as in r_rt)", "25", Q_RTFRAG); r->w = r->h = 8;
  // ---- MSAA with a per-sample read-out (compute kernel reading texture2d_ms after the pass) ----
  { int nsv[3] = {2, 4, 8}; for (int i = 0; i < 3; i++) {
      r = R3add(NAMEF(@"r3_ms%d_sr", nsv[i]), "G16/G20: MSAA triangle with StoreAndMultisampleResolve (the multisample surface is really stored), per-sample read-out", "16", Q_GEOM);
      r->ns = nsv[i]; r->cstore = SA_STORE_RESOLVE; r->readout = 1; } }
  r = R3add("r3_ms4_store", "G16: 4x MSAA triangle, storeAction Store only (no resolve), per-sample read-out", "16", Q_GEOM); r->ns = 4; r->cstore = SA_STORE; r->readout = 1;
  r = R3add("r3_ms4_resolve", "G16: 4x MSAA triangle, storeAction MultisampleResolve only, per-sample read-out of the (undefined) surface afterwards", "16", Q_GEOM); r->ns = 4; r->cstore = SA_RESOLVE; r->readout = 1;
  r = R3add("r3_ms4_smask", "G20: [[sample_mask]] 0x5 output at 4x, StoreAndMultisampleResolve, per-sample read-out", "20", Q_GEOM); r->ns = 4; r->fs = "fs_smask"; r->cstore = SA_STORE_RESOLVE; r->readout = 1;
  r = R3add("r3_ms4_sample", "G20: per-sample shading ([[sample_id]]) at 4x, StoreAndMultisampleResolve, per-sample read-out", "20", Q_GEOM); r->ns = 4; r->fs = "fs_sample"; r->cstore = SA_STORE_RESOLVE; r->readout = 1;
  r = R3add("r3_ms4_depth", "G16/G20: 4x MSAA colour + D32F depth, both Stored, depth Less with 2 overlapping triangles, per-sample read-out of colour and depth", "16", Q_GEOM);
  r->ns = 4; r->dfmt = MTLPixelFormatDepth32Float; r->geom = G_OVL; r->ds = D_LESS; r->cstore = SA_STORE_RESOLVE; r->readout = 2;
}
// ==== R3 TABLES END

// ---------------------------------------------------------------- helpers ----------------------------------------------------------------
static size_t r3_bpp(MTLPixelFormat f) {
  switch (f) {
    case MTLPixelFormatR8Unorm: return 1;
    case MTLPixelFormatRG8Unorm: case MTLPixelFormatR16Float: case MTLPixelFormatR16Unorm: return 2;
    case MTLPixelFormatRGBA16Float: case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRG32Float: return 8;
    case MTLPixelFormatRGBA32Float: case MTLPixelFormatRGBA32Sint: return 16;
    default: return 4;   // rgba8 (unorm/uint/snorm/srgb), bgra8, rg16unorm, r32uint, rg11b10f
  }
}
static NSUInteger r3_nvert(int g, Vtx *v) {
  NSUInteger n = 0;
  if (g == X_RESTART16 || g == X_RESTART32) {   // two strips of 4 vertices (left and right half), one colour per vertex
    v[n++] = V(-0.8f, -0.8f, 0.5f, 1, 0, 0, 1, 0, 0); v[n++] = V(-0.8f, 0.8f, 0.5f, 0, 1, 0, 1, 0, 0); v[n++] = V(-0.1f, -0.8f, 0.5f, 0, 0, 1, 1, 0, 0); v[n++] = V(-0.1f, 0.8f, 0.5f, 1, 1, 0, 1, 0, 0);
    v[n++] = V(0.1f, -0.8f, 0.5f, 1, 0, 1, 1, 0, 0); v[n++] = V(0.1f, 0.8f, 0.5f, 0, 1, 1, 1, 0, 0); v[n++] = V(0.8f, -0.8f, 0.5f, 1, 1, 1, 1, 0, 0); v[n++] = V(0.8f, 0.8f, 0.5f, 0.5f, 0.5f, 0.5f, 1, 0, 0);
    return n;
  }
  if (g == X_BASEV) return make_verts(G_TRI2, v);     // 6 vertices: base vertex 3 selects the second triangle
  if (g == X_BASEI) return make_verts(G_VARY, v);
  if (g >= X_PROC3) return 0;
  return make_verts(g, v);
}
#define R3_ATTR_STRIDE 92
static void r3_attr16_data(uint8_t *p) {   // 3 vertices of R3_ATTR_STRIDE bytes; layout: see r3_vdesc
  float pos[3][4] = {{-0.8f, -0.8f, 0.5f, 1.0f}, {0.8f, -0.8f, 0.5f, 1.0f}, {0.0f, 0.8f, 0.5f, 1.0f}};
  for (int i = 0; i < 3; i++) {
    uint8_t *v = p + i * R3_ATTR_STRIDE; memset(v, 0, R3_ATTR_STRIDE);
    float a0 = 0.1f * (float)(i + 1); float a1[2] = {0.2f + 0.05f * i, 0.3f}; float a2[3] = {0.05f, 0.1f * i, 0.15f};
    __fp16 a4[2] = {(__fp16)0.25f, (__fp16)(0.125f * (float)(i + 1))}; __fp16 a5[4] = {(__fp16)0.5f, (__fp16)0.125f, (__fp16)0.375f, (__fp16)0.0625f};
    uint8_t a6[4] = {(uint8_t)(10 + i), 20, 30, 255}; int8_t a7[4] = {(int8_t)(-10 + i), 20, -30, 127}; uint16_t a8[2] = {(uint16_t)(1000 * i + 500), 40000}; int16_t a9[2] = {(int16_t)(-100 + i), 200};
    int32_t a10 = -5 + i; uint32_t a11 = 7u + (uint32_t)i; uint32_t a12 = (300u + i) | ((200u + i) << 10) | ((100u + i) << 20) | (2u << 30); uint8_t a13[4] = {(uint8_t)(1 + i), 2, 3, 4};
    int16_t a14[4] = {1000, (int16_t)-2000, 3000, (int16_t)(4000 + i)};
    memcpy(v + 0, &a0, 4); memcpy(v + 4, a1, 8); memcpy(v + 12, a2, 12); memcpy(v + 24, pos[i], 16); memcpy(v + 40, a4, 4); memcpy(v + 44, a5, 8); memcpy(v + 52, a6, 4); memcpy(v + 56, a7, 4);
    memcpy(v + 60, a8, 4); memcpy(v + 64, a9, 4); memcpy(v + 68, &a10, 4); memcpy(v + 72, &a11, 4); memcpy(v + 76, &a12, 4); memcpy(v + 80, a13, 4); memcpy(v + 84, a14, 8);
  }
}
static MTLVertexDescriptor *r3_vdesc(int g) {
  MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
  if (g == X_ATTR16) {
    struct { MTLVertexFormat f; int off; } a[15] = {
      {MTLVertexFormatFloat, 0}, {MTLVertexFormatFloat2, 4}, {MTLVertexFormatFloat3, 12}, {MTLVertexFormatFloat4, 24}, {MTLVertexFormatHalf2, 40}, {MTLVertexFormatHalf4, 44},
      {MTLVertexFormatUChar4Normalized, 52}, {MTLVertexFormatChar4Normalized, 56}, {MTLVertexFormatUShort2Normalized, 60}, {MTLVertexFormatShort2, 64}, {MTLVertexFormatInt, 68},
      {MTLVertexFormatUInt, 72}, {MTLVertexFormatUInt1010102Normalized, 76}, {MTLVertexFormatUChar4, 80}, {MTLVertexFormatShort4Normalized, 84} };
    for (int i = 0; i < 15; i++) { vd.attributes[i].format = a[i].f; vd.attributes[i].offset = a[i].off; vd.attributes[i].bufferIndex = 0; }
    vd.attributes[15].format = MTLVertexFormatFloat2; vd.attributes[15].offset = 0; vd.attributes[15].bufferIndex = 1;
    vd.layouts[0].stride = R3_ATTR_STRIDE; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex; vd.layouts[0].stepRate = 1;
    vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 2;
  } else {   // X_MBUF: pos from buffer 0 (stride 16), colour from buffer 1 (stride 32, attribute offset 8), uv from buffer 2 (stride 12, attribute offset 4)
    vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 1;
    vd.attributes[2].format = MTLVertexFormatFloat2; vd.attributes[2].offset = 4; vd.attributes[2].bufferIndex = 2;
    vd.layouts[0].stride = 16; vd.layouts[1].stride = 32; vd.layouts[2].stride = 12;
    for (int i = 0; i < 3; i++) { vd.layouts[i].stepFunction = MTLVertexStepFunctionPerVertex; vd.layouts[i].stepRate = 1; }
  }
  return vd;
}
// block-compressed source texture: 16x16 texels for the 4x4 formats, 32x32 for ASTC 8x8; hash blocks with valid encodings
static id<MTLTexture> r3_ctex(id<MTLDevice> dev, int kind) {
  MTLPixelFormat f; uint32_t bw = 4, bytes = 8, tw = 16;
  switch (kind) {
    case CT_ETC2_RGB8: f = MTLPixelFormatETC2_RGB8; break;
    case CT_EAC_R11: f = MTLPixelFormatEAC_R11Unorm; break;
    case CT_EAC_RG11: f = MTLPixelFormatEAC_RG11Unorm; bytes = 16; break;
    case CT_EAC_RGBA8: f = MTLPixelFormatEAC_RGBA8; bytes = 16; break;
    case CT_BC4: f = MTLPixelFormatBC4_RUnorm; break;
    case CT_BC5: f = MTLPixelFormatBC5_RGUnorm; bytes = 16; break;
    case CT_BC6H: f = MTLPixelFormatBC6H_RGBUfloat; bytes = 16; break;
    case CT_BC7: f = MTLPixelFormatBC7_RGBAUnorm; bytes = 16; break;
    case CT_ASTC8: f = MTLPixelFormatASTC_8x8_LDR; bw = 8; bytes = 16; tw = 32; break;
    default: f = MTLPixelFormatASTC_8x8_HDR; bw = 8; bytes = 16; tw = 32; break;
  }
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:tw height:tw mipmapped:NO];
  td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
  id<MTLTexture> t = [dev newTextureWithDescriptor:td];
  if (!t) { SCN(@"compressed texture kind %d (format %lu) not available", kind, (unsigned long)f); return nil; }
  uint32_t nb = tw / bw, n = nb * nb; NSMutableData *d = [NSMutableData dataWithLength:(size_t)n * bytes]; uint8_t *p = d.mutableBytes;
  for (uint32_t k = 0; k < n; k++) {
    uint8_t *b = p + (size_t)k * bytes;
    for (uint32_t i = 0; i < bytes; i++) b[i] = (uint8_t)hash32(k * 131u + i * 7u + (uint32_t)kind * 977u + 3u);
    if (kind == CT_BC6H) b[0] = (uint8_t)(b[0] & 0xfc);                 // mode bits 00 = mode 1 (two regions, 10-bit endpoints)
    if (kind == CT_BC7) b[0] = (uint8_t)(0x40 | (b[0] & 0x80));          // mode 6 (one subset, 7-bit RGBA endpoints)
    if (kind == CT_ASTC8 || kind == CT_ASTC8HDR) {                       // void-extent block: constant colour, 16-bit channels (LDR unorm16, HDR fp16)
      memset(b, 0xff, 8); b[0] = 0xfc; b[1] = kind == CT_ASTC8 ? 0xfd : 0xff;
      uint16_t c[4];
      if (kind == CT_ASTC8) { c[0] = (uint16_t)(0x1000 * (k % 16)); c[1] = (uint16_t)(0x0800 * (k % 7) + 0x4000); c[2] = (uint16_t)(0x3000 + 0x200 * (k % 9)); c[3] = 0xffff; }
      else { const uint16_t hv[8] = {0x3400, 0x3800, 0x3a00, 0x3b00, 0x3c00, 0x3000, 0x2c00, 0x3900}; c[0] = hv[k % 8]; c[1] = hv[(k / 2) % 8]; c[2] = hv[(k / 3) % 8]; c[3] = 0x3c00; }
      memcpy(b + 8, c, 8);
    }
  }
  [t replaceRegion:MTLRegionMake2D(0, 0, tw, tw) mipmapLevel:0 withBytes:p bytesPerRow:(size_t)nb * bytes];
  note_file(@"texture-source-level0.bin", d); describe_tex(@"source", t);
  return t;
}
// per-sample read-out of a multisample texture: o[(y * W + x) * ns + s] = packed rgba8 of sample s (colour) or the float depth (depth)
static void r3_readout(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLTexture> t, NSUInteger W, NSUInteger H, int ns, BOOL depth) {
  NSString *src = depth ?
    MSL(kernel void k(depth2d_ms<float, access::read> t [[texture(0)]], device float *o [[buffer(0)]], constant uint3 &p [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {
      for (uint s = 0u; s < p.y; s++) o[(g.y * p.x + g.x) * p.y + s] = t.read(g, s); }) :
    MSL(kernel void k(texture2d_ms<float, access::read> t [[texture(0)]], device uint *o [[buffer(0)]], constant uint3 &p [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {
      for (uint s = 0u; s < p.y; s++) o[(g.y * p.x + g.x) * p.y + s] = pack_float_to_unorm4x8(t.read(g, s)); });
  id<MTLLibrary> lib = mklib2(dev, src, YES, 0, depth ? @"msrd_depth" : @"msrd_color"); if (!lib) return;
  NSError *err = nil; id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k"] error:&err];
  if (!pso) { SCN(@"MSRD pipeline failed: %@", err); return; }
  id<MTLBuffer> ob = [dev newBufferWithLength:W * H * ns * 4 options:MTLResourceStorageModeShared]; memset(ob.contents, 0, ob.length);
  uint32_t pp[4] = {(uint32_t)W, (uint32_t)ns, 0, 0};
  id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
  [e setComputePipelineState:pso]; [e setTexture:t atIndex:0]; [e setBuffer:ob offset:0 atIndex:0]; [e setBytes:pp length:sizeof pp atIndex:1];
  [e dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
  note_file(depth ? @"out-b2.bin" : @"out-b1.bin", [NSData dataWithBytes:ob.contents length:ob.length]);
  SCN(@"MSRD %s %lux%lu samples=%d status=%ld words per pixel=%d (out-b%d.bin)", depth ? "depth" : "color", (unsigned long)W, (unsigned long)H, ns, (long)cb.status, ns, depth ? 2 : 1);
  const uint32_t *w = ob.contents; size_t pts[3][2] = {{W / 2, H / 2}, {W / 2 + 7, H / 2 - 3}, {1, 1}};
  for (int i = 0; i < 3; i++) { NSMutableString *s = [NSMutableString stringWithFormat:@"  msrd px(%zu,%zu)=", pts[i][0], pts[i][1]]; for (int k = 0; k < ns; k++) [s appendFormat:@" %08x", w[(pts[i][1] * W + pts[i][0]) * ns + k]]; sceneln(s); }
}
// every level / slice / plane of the render-target-view textures, CPU read (shared storage)
static void r3_save_views(id<MTLTexture> t, int rt, size_t bpp, NSUInteger W) {
  NSUInteger nlev = rt == RT_MIP1 ? 4 : 1, nsl = rt == RT_SLICE1 ? 4 : (rt == RT_CUBE3 ? 6 : (rt == RT_3D2 ? 4 : 1));
  for (NSUInteger l = 0; l < nlev; l++) for (NSUInteger s = 0; s < nsl; s++) {
    NSUInteger lw = W >> l; size_t row = lw * bpp, img = row * lw; NSMutableData *d = [NSMutableData dataWithLength:img];
    if (rt == RT_3D2) [t getBytes:d.mutableBytes bytesPerRow:row bytesPerImage:img fromRegion:MTLRegionMake3D(0, 0, s, lw, lw, 1) mipmapLevel:l slice:0];
    else [t getBytes:d.mutableBytes bytesPerRow:row bytesPerImage:img fromRegion:MTLRegionMake2D(0, 0, lw, lw) mipmapLevel:l slice:s];
    note_file([NSString stringWithFormat:@"rt-L%luS%lu.bin", (unsigned long)l, (unsigned long)s], d);
    const uint8_t *p = d.bytes; NSMutableString *ln = [NSMutableString stringWithFormat:@"SUBRES level=%lu slice=%lu %lux%lu px(0,0)=", (unsigned long)l, (unsigned long)s, (unsigned long)lw, (unsigned long)lw];
    for (size_t k = 0; k < bpp; k++) [ln appendFormat:@"%02x", p[k]];
    [ln appendString:@" px(mid)="]; size_t mid = (lw / 2 * lw + lw / 2) * bpp; for (size_t k = 0; k < bpp; k++) [ln appendFormat:@"%02x", p[mid + k]];
    sceneln(ln);
  }
}

// ---------------------------------------------------------------- the generic pass ----------------------------------------------------------------
static int run_r3_geom(id<MTLDevice> dev, R3 *s) {
  set_dump_caps(16, 8);
  NSError *err = nil; NSUInteger W = s->w, H = s->h; int ns = s->ns; BOOL hasC = s->fmt != 0, hasD = fmt_has_depth(s->dfmt), hasS = fmt_has_stencil(s->dfmt); size_t bpp = r3_bpp(s->fmt);
  if (ns > 1 && ![dev supportsTextureSampleCount:ns]) { SCN(@"SKIP: sample count %d not supported", ns); return 7; }
  id<MTLCommandQueue> q = [dev newCommandQueue];
  id<MTLTexture> color = nil, msaa = nil, dtex = nil;
  if (hasC) {
    MTLTextureDescriptor *cd;
    if (s->rt == RT_CUBE3) cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:s->fmt size:W mipmapped:NO];
    else cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:s->fmt width:W height:H mipmapped:(s->rt == RT_MIP1)];
    if (s->rt == RT_MIP1) cd.mipmapLevelCount = 4;
    if (s->rt == RT_SLICE1) { cd.textureType = MTLTextureType2DArray; cd.arrayLength = 4; }
    if (s->rt == RT_3D2) { cd.textureType = MTLTextureType3D; cd.depth = 4; }
    cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; cd.storageMode = MTLStorageModeShared;
    if (s->noopt) cd.allowGPUOptimizedContents = NO;
    if (s->lossy) { cd.storageMode = MTLStorageModePrivate; if ([cd respondsToSelector:NSSelectorFromString(@"setCompressionType:")]) { [cd setValue:@(1) forKey:@"compressionType"]; SCN(@"compressionType lossy set"); } else SCN(@"compressionType not available in this SDK"); }
    color = [dev newTextureWithDescriptor:cd]; if (!color) { SCN(@"colour target alloc failed"); return 6; } describe_tex(@"color0", color);
    if (ns > 1) {
      MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:s->fmt width:W height:H mipmapped:NO];
      md.textureType = MTLTextureType2DMultisample; md.sampleCount = ns; md.usage = MTLTextureUsageRenderTarget | (s->readout ? MTLTextureUsageShaderRead : 0); md.storageMode = MTLStorageModePrivate;
      msaa = [dev newTextureWithDescriptor:md]; if (!msaa) { SCN(@"msaa target alloc failed"); return 6; } describe_tex(@"msaa0", msaa);
    }
  }
  if (s->dfmt) {
    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:s->dfmt width:W height:H mipmapped:NO];
    if (ns > 1) { dd.textureType = MTLTextureType2DMultisample; dd.sampleCount = ns; }
    dd.usage = MTLTextureUsageRenderTarget | (s->readout == 2 ? MTLTextureUsageShaderRead : 0); dd.storageMode = ns > 1 ? MTLStorageModePrivate : MTLStorageModeShared;
    dtex = [dev newTextureWithDescriptor:dd]; if (!dtex) { SCN(@"depth target alloc failed"); return 6; } describe_tex(@"depth", dtex);
  }
  // render-target views: an unarmed pass gives every level / slice / plane a known colour, so that the untouched ones can be told from the rendered one
  if (s->rt && hasC) {
    NSUInteger nlev = s->rt == RT_MIP1 ? 4 : 1, nsl = s->rt == RT_SLICE1 ? 4 : (s->rt == RT_CUBE3 ? 6 : (s->rt == RT_3D2 ? 4 : 1));
    for (NSUInteger l = 0; l < nlev; l++) for (NSUInteger z = 0; z < nsl; z++) {
      MTLRenderPassDescriptor *fp = [MTLRenderPassDescriptor renderPassDescriptor]; MTLRenderPassColorAttachmentDescriptor *fa = fp.colorAttachments[0];
      fa.texture = color; fa.level = l; if (s->rt == RT_3D2) fa.depthPlane = z; else fa.slice = z;
      fa.loadAction = MTLLoadActionClear; fa.clearColor = MTLClearColorMake(0.9, 0.1, 0.3, 0.7); fa.storeAction = MTLStoreActionStore;
      id<MTLCommandBuffer> fcb = [q commandBuffer]; id<MTLRenderCommandEncoder> fe = [fcb renderCommandEncoderWithDescriptor:fp]; [fe endEncoding]; [fcb commit]; [fcb waitUntilCompleted];
    }
    SCN(@"PREFILL of %lu levels x %lu slices done", (unsigned long)nlev, (unsigned long)nsl);
  }
  // pipeline
  id<MTLFunction> vs = rfunc2(dev, s->vs), fs = s->fs[0] ? rfunc2(dev, s->fs) : nil;
  if (!vs || (s->fs[0] && !fs)) return 3;
  MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = vs; if (fs) pd.fragmentFunction = fs;
  if (hasC) pd.colorAttachments[0].pixelFormat = s->fmt;
  if (ns > 1) pd.rasterSampleCount = ns;
  if (hasD) pd.depthAttachmentPixelFormat = s->dfmt;
  if (hasS) pd.stencilAttachmentPixelFormat = s->dfmt;
  if (s->a2c) pd.alphaToCoverageEnabled = YES;
  if (s->geom == X_PROC3_I2) pd.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
  if (s->geom == X_ATTR16 || s->geom == X_MBUF) pd.vertexDescriptor = r3_vdesc(s->geom);
  id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
  if (!pso) { SCN(@"PIPELINE FAILED: %@", err); return 4; }
  save_archive(dev, pd, nil, nil);
  // geometry
  Vtx vtx[12]; NSUInteger nv = r3_nvert(s->geom, vtx);
  id<MTLBuffer> vb = nil, vb1 = nil, vb2 = nil, ib = nil;
  if (nv) { vb = [dev newBufferWithBytes:vtx length:sizeof(Vtx) * nv options:MTLResourceStorageModeShared]; describe_buf(@"vertex", vb); }
  if (s->geom == X_RESTART16) { uint16_t ix[9] = {0, 1, 2, 3, 0xffff, 4, 5, 6, 7}; ib = [dev newBufferWithBytes:ix length:sizeof ix options:MTLResourceStorageModeShared]; }
  if (s->geom == X_RESTART32) { uint32_t ix[9] = {0, 1, 2, 3, 0xffffffffu, 4, 5, 6, 7}; ib = [dev newBufferWithBytes:ix length:sizeof ix options:MTLResourceStorageModeShared]; }
  if (s->geom == X_BASEV) { uint16_t ix[3] = {0, 1, 2}; ib = [dev newBufferWithBytes:ix length:sizeof ix options:MTLResourceStorageModeShared]; }
  if (ib) describe_buf(@"index", ib);
  if (s->geom == X_ATTR16) {
    uint8_t data[3 * R3_ATTR_STRIDE]; r3_attr16_data(data); vb = [dev newBufferWithBytes:data length:sizeof data options:MTLResourceStorageModeShared]; describe_buf(@"vertex", vb);
    float inst[4] = {0.5f, 0.25f, 0.75f, 0.125f}; vb1 = [dev newBufferWithBytes:inst length:sizeof inst options:MTLResourceStorageModeShared]; describe_buf(@"instance-attr", vb1);
  }
  if (s->geom == X_MBUF) {   // 2 junk vertices before the 3 real ones in every buffer; the buffer offsets skip them
    float pos[5][4] = {{9, 9, 9, 9}, {9, 9, 9, 9}, {-0.8f, -0.8f, 0.5f, 1}, {0.8f, -0.8f, 0.5f, 1}, {0.0f, 0.8f, 0.5f, 1}}; vb = [dev newBufferWithBytes:pos length:sizeof pos options:MTLResourceStorageModeShared];
    float col[5][8] = {{9, 9, 9, 9, 9, 9, 9, 9}, {9, 9, 9, 9, 9, 9, 9, 9}, {0, 0, 1, 0, 0, 1, 0, 0}, {0, 0, 0, 1, 0, 1, 0, 0}, {0, 0, 0, 0, 1, 1, 0, 0}};   // colour = floats 2..5 (attribute offset 8) vb1 = [dev newBufferWithBytes:col length:sizeof col options:MTLResourceStorageModeShared];
    float uv[5][3] = {{9, 9, 9}, {9, 9, 9}, {0, 0.0f, 1.0f}, {0, 1.0f, 1.0f}, {0, 0.5f, 0.0f}}; vb2 = [dev newBufferWithBytes:uv length:sizeof uv options:MTLResourceStorageModeShared];
    describe_buf(@"pos", vb); describe_buf(@"col", vb1); describe_buf(@"uv", vb2);
  }
  id<MTLTexture> src = nil; id<MTLSamplerState> smp = nil;
  if (s->ctex) { src = r3_ctex(dev, s->ctex); if (!src) return 6; smp = mksampler(dev, S_NEAREST); }
  // pass: colour Clear + the scene's store action; depth / stencil Clear (depth 1.0, stencil 0) + scene store actions
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  if (hasC) {
    MTLRenderPassColorAttachmentDescriptor *ca = rp.colorAttachments[0]; ca.loadAction = MTLLoadActionClear; ca.clearColor = MTLClearColorMake(0x11 / 255.0, 0x22 / 255.0, 0x33 / 255.0, 0x44 / 255.0);
    if (ns > 1) { ca.texture = msaa; if (s->cstore & 2) ca.resolveTexture = color; ca.storeAction = (MTLStoreAction)s->cstore; }
    else {
      ca.texture = color; ca.storeAction = (MTLStoreAction)s->cstore;
      if (s->rt) { ca.level = s->rt == RT_MIP1 ? 1 : 0; ca.slice = s->rt == RT_SLICE1 ? 1 : (s->rt == RT_CUBE3 ? 3 : 0); ca.depthPlane = s->rt == RT_3D2 ? 2 : 0; }
    }
  }
  uint32_t ref0 = 0, ref1 = 0; double cdepth = 1.0, dummy = 1.0; id<MTLDepthStencilState> ds0 = nil, ds1 = nil;
  if (s->dfmt) {
    if (s->ds) { ds0 = mkds(dev, s->ds, hasS, 0, &ref0, &cdepth); ds1 = mkds(dev, s->ds, hasS, 1, &ref1, &dummy); }
    if (hasD) { rp.depthAttachment.texture = dtex; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = cdepth; rp.depthAttachment.storeAction = (MTLStoreAction)s->dstore; }
    if (hasS) { rp.stencilAttachment.texture = dtex; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 0; rp.stencilAttachment.storeAction = (MTLStoreAction)s->sstore; }
  }
  id<MTLBuffer> vis = nil;
  if (s->occl) { vis = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared]; memset(vis.contents, 0xee, 256); rp.visibilityResultBuffer = vis; describe_buf(@"visibility", vis); note_file(@"visibility-before.bin", [NSData dataWithBytes:vis.contents length:256]); }
  id<MTLCommandBuffer> cb = [q commandBuffer];
  id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
  [e setRenderPipelineState:pso];
  if (vb && s->geom != X_ATTR16 && s->geom != X_MBUF) [e setVertexBuffer:vb offset:0 atIndex:0];
  if (src) { [e setFragmentTexture:src atIndex:0]; [e setFragmentSamplerState:smp atIndex:0]; }
  if (s->clamp) [e setDepthClipMode:MTLDepthClipModeClamp];
  switch (s->geom) {
    case G_OVL: case G_OVLREV: case G_COPL:
      for (int d = 0; d < 2; d++) {
        if (ds0) [e setDepthStencilState:d ? ds1 : ds0];
        if (hasS) [e setStencilReferenceValue:d ? ref1 : ref0];
        if (vis) [e setVisibilityResultMode:(s->occl == 1 ? MTLVisibilityResultModeBoolean : MTLVisibilityResultModeCounting) offset:8 * d];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:3 * d vertexCount:3];
      }
      break;
    case X_PROC3:
      if (ds0) [e setDepthStencilState:ds0];
      [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; break;
    case X_PROC3_I2: {
      MTLViewport vps[2] = {{0, 0, 32, 64, 0, 1}, {32, 0, 32, 64, 0, 1}}; MTLScissorRect scs[2] = {{0, 0, 32, 48}, {40, 16, 24, 48}};
      [e setViewports:vps count:2]; [e setScissorRects:scs count:2];
      [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2]; break; }
    case X_RESTART16: [e drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0]; break;
    case X_RESTART32: [e drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:0]; break;
    case X_BASEV: [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 instanceCount:1 baseVertex:3 baseInstance:0]; break;
    case X_BASEI: [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2 baseInstance:2]; break;
    case X_ATTR16:
      [e setVertexBuffer:vb offset:0 atIndex:0]; [e setVertexBuffer:vb1 offset:0 atIndex:1];
      [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2]; break;
    case X_MBUF:
      [e setVertexBuffer:vb offset:32 atIndex:0]; [e setVertexBuffer:vb1 offset:64 atIndex:1]; [e setVertexBuffer:vb2 offset:24 atIndex:2];
      [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; break;
    default: [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:nv]; break;
  }
  [e endEncoding];
  SCN(@"SCENE %s target %lux%lu fmt=%lu depthfmt=%lu samples=%d store=%d/%d/%d geom=%d ds=%d a2c=%d clamp=%d occl=%d ctex=%d rt=%d", s->name, (unsigned long)W, (unsigned long)H, (unsigned long)s->fmt, (unsigned long)s->dfmt,
      ns, s->cstore, s->dstore, s->sstore, s->geom, s->ds, s->a2c, s->clamp, s->occl, s->ctex, s->rt);
  int rc = commit_wait(cb, YES, "arm-commit");
  if (hasC) {
    if (s->rt) r3_save_views(color, s->rt, bpp, W);
    else if (ns == 1 || (s->cstore & 2)) save_tex(@"color0", color, bpp);
  }
  if (dtex && ns == 1) save_ds2(dev, q, dtex, s->dfmt, W, H);
  if (vis) { note_file(@"visibility.bin", [NSData dataWithBytes:vis.contents length:256]); const uint64_t *p = vis.contents; SCN(@"VISIBILITY slot0=%llu slot1=%llu (0xeeee... = untouched)", (unsigned long long)p[0], (unsigned long long)p[1]); }
  if (s->readout && msaa) r3_readout(dev, q, msaa, W, H, ns, NO);
  if (s->readout == 2 && ns > 1 && dtex) r3_readout(dev, q, dtex, W, H, ns, YES);
  return rc;
}

// ---------------------------------------------------------------- tessellation (triangle and quad domain, pow2 / fractional partitions, CPU or GPU factors) ----------------------------------------------------------------
static int run_r3_tess(id<MTLDevice> dev, R3 *s) {
  set_dump_caps(16, 8);
  NSError *err = nil; NSUInteger W = 64, H = 64; int v = s->sub; BOOL quad = v == TV_QUAD;
  id<MTLFunction> vs = rfunc2(dev, quad ? "vs_tessq" : "vs_tess"), fs = rfunc2(dev, "fs_vary");
  if (!vs || !fs) return 3;
  Vtx vtx[4]; NSUInteger ncp = quad ? 4 : 3;
  if (quad) { vtx[0] = V(-0.8f, -0.8f, 0.5f, 1, 0, 0, 1, 0, 0); vtx[1] = V(0.8f, -0.8f, 0.5f, 0, 1, 0, 1, 0, 0); vtx[2] = V(0.8f, 0.8f, 0.5f, 0, 0, 1, 1, 0, 0); vtx[3] = V(-0.8f, 0.8f, 0.5f, 1, 1, 0, 1, 0, 0); }
  else { vtx[0] = V(-0.8f, -0.8f, 0.5f, 1, 0, 0, 1, 0, 0); vtx[1] = V(0.8f, -0.8f, 0.5f, 0, 1, 0, 1, 0, 0); vtx[2] = V(0.0f, 0.8f, 0.5f, 0, 0, 1, 1, 0, 0); }
  id<MTLBuffer> vb = [dev newBufferWithBytes:vtx length:sizeof(Vtx) * ncp options:MTLResourceStorageModeShared]; describe_buf(@"controlpoints", vb);
  uint16_t fac[6] = {0x4400, 0x4400, 0x4400, 0x4400, 0x4400, 0x4400};   // half 4.0: edge factors and inside factors (quad: 4 edges + 2 inside, triangle: 3 edges + 1 inside)
  if (v == TV_ODD || v == TV_EVEN) { fac[0] = fac[1] = fac[2] = 0x4300; fac[3] = 0x4480; }   // 3.5 on the edges, 4.5 inside
  id<MTLBuffer> fb = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared]; memset(fb.contents, 0, 16);
  if (v != TV_GPU) memcpy(fb.contents, fac, sizeof fac); describe_buf(@"tessfactors", fb);
  MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
  cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; cd.storageMode = MTLStorageModeShared;
  id<MTLTexture> color = [dev newTextureWithDescriptor:cd]; describe_tex(@"color0", color);
  MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
  vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
  vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
  vd.layouts[0].stride = sizeof(Vtx); vd.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint; vd.layouts[0].stepRate = 1;
  MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = vs; pd.fragmentFunction = fs; pd.vertexDescriptor = vd; pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
  pd.tessellationPartitionMode = v == TV_ODD ? MTLTessellationPartitionModeFractionalOdd : (v == TV_EVEN ? MTLTessellationPartitionModeFractionalEven : MTLTessellationPartitionModePow2);
  pd.maxTessellationFactor = 16;
  pd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionConstant; pd.tessellationOutputWindingOrder = MTLWindingCounterClockwise;
  pd.tessellationControlPointIndexType = MTLTessellationControlPointIndexTypeNone;
  id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
  if (!pso) { SCN(@"PIPELINE FAILED: %@", err); return 4; }
  save_archive(dev, pd, nil, nil);
  id<MTLComputePipelineState> kpso = nil;
  if (v == TV_GPU) {
    id<MTLLibrary> kl = mklib2(dev, MSL(kernel void k_tf(device half *f [[buffer(0)]], uint t [[thread_position_in_grid]]) { f[t] = 4.0h; }), YES, 0, @"k_tf"); if (!kl) return 3;
    kpso = [dev newComputePipelineStateWithFunction:[kl newFunctionWithName:@"k_tf"] error:&err]; if (!kpso) { SCN(@"PIPELINE FAILED (k_tf): %@", err); return 4; }
  }
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = color; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].clearColor = MTLClearColorMake(0x11 / 255.0, 0x22 / 255.0, 0x33 / 255.0, 0x44 / 255.0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
  if (kpso) { id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder]; [ce setComputePipelineState:kpso]; [ce setBuffer:fb offset:0 atIndex:0]; [ce dispatchThreads:MTLSizeMake(6, 1, 1) threadsPerThreadgroup:MTLSizeMake(6, 1, 1)]; [ce endEncoding]; }
  id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
  [e setRenderPipelineState:pso]; [e setVertexBuffer:vb offset:0 atIndex:0]; [e setTessellationFactorBuffer:fb offset:0 instanceStride:0];
  [e drawPatches:ncp patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
  [e endEncoding];
  SCN(@"SCENE %s tessellation variant %d (0 tri pow2, 1 quad, 2 tri frac odd, 3 tri frac even, 4 tri with GPU-written factors)", s->name, v);
  int rc = commit_wait(cb, YES, "arm-commit");
  save_tex(@"color0", color, 4);
  note_file(@"out-b0-factors.bin", [NSData dataWithBytes:fb.contents length:16]);
  return rc;
}

// ---------------------------------------------------------------- object + mesh shader ----------------------------------------------------------------
static NSString *kObjMeshSrc = MSL(
  struct MV { float4 pos [[position]]; float4 col; };
  struct OPayload { float offs[2]; };
  using TM = metal::mesh<MV, void, 3, 1, metal::topology::triangle>;
  [[object]] void os_main(object_data OPayload &pl [[payload]], mesh_grid_properties mgp, uint t [[thread_index_in_threadgroup]]) {
    if (t == 0u) { pl.offs[0] = -0.5f; pl.offs[1] = 0.5f; mgp.set_threadgroups_per_grid(uint3(2, 1, 1)); } }
  [[mesh]] void ms_obj(TM m, const object_data OPayload &pl [[payload]], uint t [[thread_index_in_threadgroup]], uint g [[threadgroup_position_in_grid]]) {
    if (t < 3u) { MV v; float2 p[3] = { float2(-0.4f, -0.6f), float2(0.4f, -0.6f), float2(0.0f, 0.6f) }; v.pos = float4(p[t].x + pl.offs[g], p[t].y, 0.5f, 1.0f); v.col = float4(t == 0u, t == 1u, g == 1u, 1.0f); m.set_vertex(t, v); m.set_index(t, t); }
    if (t == 0u) m.set_primitive_count(1u); }
);
static int run_r3_mesh(id<MTLDevice> dev, R3 *s) {
  set_dump_caps(16, 8);
  NSError *err = nil; NSUInteger W = 64, H = 64;
  id<MTLFunction> fs = rfunc2(dev, "fs_mesh"); id<MTLLibrary> ml = mklib(dev, kObjMeshSrc, YES, YES, @"os_main+ms_obj");
  if (!fs || !ml) return 3;
  MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
  cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; cd.storageMode = MTLStorageModeShared;
  id<MTLTexture> color = [dev newTextureWithDescriptor:cd]; describe_tex(@"color0", color);
  MTLMeshRenderPipelineDescriptor *md = [MTLMeshRenderPipelineDescriptor new];
  md.objectFunction = [ml newFunctionWithName:@"os_main"]; md.meshFunction = [ml newFunctionWithName:@"ms_obj"]; md.fragmentFunction = fs; md.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
  id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithMeshDescriptor:md options:MTLPipelineOptionNone reflection:nil error:&err];
  if (!pso) { SCN(@"PIPELINE FAILED: %@", err); return 4; }
  save_archive(dev, nil, nil, md);
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = color; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].clearColor = MTLClearColorMake(0x11 / 255.0, 0x22 / 255.0, 0x33 / 255.0, 0x44 / 255.0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
  id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
  [e setRenderPipelineState:pso];
  [e drawMeshThreadgroups:MTLSizeMake(1, 1, 1) threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1) threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
  [e endEncoding];
  SCN(@"SCENE %s object shader (1 thread) launches 2 mesh threadgroups, each builds one triangle at x offset -0.5 / +0.5", s->name);
  int rc = commit_wait(cb, YES, "arm-commit");
  save_tex(@"color0", color, 4);
  return rc;
}

// ---------------------------------------------------------------- ray intersection in a fragment shader ----------------------------------------------------------------
static int run_r3_rtfrag(id<MTLDevice> dev, R3 *s) {
#ifdef OBCAP_NO_RTFRAG   // CFLAGS3=-DOBCAP_NO_RTFRAG sh run3.sh build drops the scene if the SDK rejects the render-encoder acceleration structure calls
  return 7;
#else
  set_dump_caps(16, 8);
  NSError *err = nil; NSUInteger W = s->w, H = s->h;
  if (!dev.supportsRaytracing) { SCN(@"SKIP: device.supportsRaytracing is NO"); return 7; }
  NSString *src = @"#include <metal_stdlib>\n#include <metal_raytracing>\nusing namespace metal;\nusing namespace metal::raytracing;\n"
    "struct VF { float4 pos [[position]]; };\n"
    "vertex VF vs_rtf(uint v [[vertex_id]]) { const float2 p[3] = { float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f) }; VF o; o.pos = float4(p[v], 0.5f, 1.0f); return o; }\n"
    "fragment float4 fs_rtf(VF in [[stage_in]], primitive_acceleration_structure as [[buffer(0)]]) {\n"
    "  ray r; r.origin = float3(in.pos.x / 4.0f - 1.0f, in.pos.y / 4.0f - 1.0f, -1.0f); r.direction = float3(0.0f, 0.0f, 1.0f); r.min_distance = 0.0f; r.max_distance = 10.0f;\n"
    "  intersector<triangle_data> i; auto h = i.intersect(r, as); return h.type == intersection_type::triangle ? float4(h.distance * 0.5f, 0.5f, 0.25f, 1.0f) : float4(0.0f, 0.0f, 0.0f, 1.0f); }\n";
  MTLCompileOptions *co = [MTLCompileOptions new]; co.languageVersion = MTLLanguageVersion3_0;
  id<MTLLibrary> lib = [dev newLibraryWithSource:src options:co error:&err];
  if (!lib) { SCN(@"LIBRARY FAILED r3_rt_frag: %@", err); return 3; }
  MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = [lib newFunctionWithName:@"vs_rtf"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_rtf"]; pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
  id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
  if (!pso) { SCN(@"PIPELINE FAILED: %@", err); return 4; }
  save_archive(dev, pd, nil, nil);
  float tri[9] = {-0.8f, -0.8f, 0.0f, 0.8f, -0.8f, 0.0f, 0.0f, 0.8f, 0.0f};
  id<MTLBuffer> vb = [dev newBufferWithBytes:tri length:sizeof tri options:MTLResourceStorageModeShared]; describe_buf(@"rt-vertices", vb);
  MTLAccelerationStructureTriangleGeometryDescriptor *gd = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
  gd.vertexBuffer = vb; gd.vertexStride = 12; gd.triangleCount = 1;
  MTLPrimitiveAccelerationStructureDescriptor *ad = [MTLPrimitiveAccelerationStructureDescriptor descriptor]; ad.geometryDescriptors = @[gd];
  MTLAccelerationStructureSizes sz = [dev accelerationStructureSizesWithDescriptor:ad];
  id<MTLAccelerationStructure> as = [dev newAccelerationStructureWithSize:sz.accelerationStructureSize];
  id<MTLBuffer> scratch = [dev newBufferWithLength:sz.buildScratchBufferSize ? sz.buildScratchBufferSize : 16 options:MTLResourceStorageModePrivate];
  id<MTLCommandQueue> q = [dev newCommandQueue];
  { id<MTLCommandBuffer> bcb = [q commandBuffer]; id<MTLAccelerationStructureCommandEncoder> ae = [bcb accelerationStructureCommandEncoder];   // unarmed build
    [ae buildAccelerationStructure:as descriptor:ad scratchBuffer:scratch scratchBufferOffset:0]; [ae endEncoding]; [bcb commit]; [bcb waitUntilCompleted]; SCN(@"AS build status=%ld structure=%lu bytes", (long)bcb.status, (unsigned long)sz.accelerationStructureSize); }
  MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
  cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; cd.storageMode = MTLStorageModeShared;
  id<MTLTexture> color = [dev newTextureWithDescriptor:cd]; describe_tex(@"color0", color);
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = color; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].clearColor = MTLClearColorMake(0x11 / 255.0, 0x22 / 255.0, 0x33 / 255.0, 0x44 / 255.0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
  [e setRenderPipelineState:pso]; [e setFragmentAccelerationStructure:as atBufferIndex:0]; [e useResource:as usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
  [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
  SCN(@"SCENE %s fragment-shader intersection, 8x8 pixels = 8x8 rays as r_rt (hit distance 1.0 -> red 0.5, miss -> black)", s->name);
  int rc = commit_wait(cb, YES, "arm-commit");
  save_tex(@"color0", color, 4);
  return rc;
#endif
}

static int run_render3(id<MTLDevice> dev, R3 *s) {
  SCN(@"WHY %s", s->why); SCN(@"GATE %s", s->gate);
  switch (s->prog) {
    case Q_TESS: return run_r3_tess(dev, s);
    case Q_MESH: return run_r3_mesh(dev, s);
    case Q_RTFRAG: return run_r3_rtfrag(dev, s);
    default: return run_r3_geom(dev, s);
  }
}
