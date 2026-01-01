// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Round 2 render scenes (r2_*): see SESSION2.md. Build order: obcap_common.h, obcap_render.h (Vtx, make_verts, mkds, save_tex, ...), obcap_common2.h, then this file.
// One pass per scene. Targets are shared RGBA8 (or the scene's format), 64x64 unless the scene says otherwise. Load/DontCare scenes first run an
// unarmed fill pass (colour 0.9 0.1 0.3 0.7, depth 0.25, stencil 0x33) so the loaded or undefined content is visible in the read-back.
// Scene clear values: colour 0x11 0x22 0x33 0x44, depth 0.75, stencil 0x55.

enum { P_CLEAR = 1, P_GEOM, P_MINTRI, P_2PSO, P_NODRAW, P_DRAW0, P_GEO, P_LAYER, P_TILE };
enum { LA_DONTCARE = 0, LA_LOAD = 1, LA_CLEAR = 2, SA_DONTCARE = 0, SA_STORE = 1 };
typedef struct {
  const char *name, *why;
  int prog;
  MTLPixelFormat fmt, dfmt;     // colour (0 none), depth/stencil (0 none)
  int ns, w, h;
  int cload, cstore, dload, dstore, sload, sstore;
  int prefill;
  const char *vs, *fs, *vs2, *fs2;     // fs "" = no fragment function; vs2/fs2 = second pipeline (P_2PSO)
  const char *seq;                      // P_2PSO: pipeline per draw, e.g. "AB" "ABA"
  int geom;                             // P_GEOM: G_* of obcap_render.h
  uint32_t tris; float tsize;           // P_GEO
  int vbo_off;                          // P_MINTRI with vs_buf: byte offset of the vertex data
  int vp, sc, cull, wind, bias, wmask0, depthtest, draws, nverts;   // state presets, see run_render2
  int capmb, maxdump, bench, tier;
} RS2;
static RS2 rs2[300]; static int nrs2; static int r2_tier = 6;

static RS2 *R2add(const char *name, const char *why, int prog) {
  RS2 *r = &rs2[nrs2++]; memset(r, 0, sizeof *r);
  r->name = strdup(name); r->why = strdup(why); r->prog = prog; r->fmt = MTLPixelFormatRGBA8Unorm; r->ns = 1; r->w = r->h = 64;
  r->cload = LA_CLEAR; r->cstore = SA_STORE; r->dload = LA_CLEAR; r->dstore = SA_STORE; r->sload = LA_CLEAR; r->sstore = SA_STORE;
  r->vs = "vs_min"; r->fs = "fs_min"; r->draws = 1; r->nverts = 3; r->tier = r2_tier;
  return r;
}
#define NAMEF(...) [[NSString stringWithFormat:__VA_ARGS__] UTF8String]

// ---------------------------------------------------------------- shaders ----------------------------------------------------------------
static NSMutableDictionary *rsrc2;
static void rs2_add(NSString *n, NSString *src) { [rsrc2 setObject:src forKey:n]; }
static void build_rfns2(void) {
  rsrc2 = [NSMutableDictionary dictionary];
  // the smallest possible pair: no buffers, no varyings; six positions so that "2 triangles" is the same shader
  rs2_add(@"vs_min", MSL(vertex float4 vs_min(uint v [[vertex_id]]) {
    const float2 p[6] = { float2(-0.8f, -0.8f), float2(0.8f, -0.8f), float2(0.0f, 0.8f), float2(-0.8f, 0.1f), float2(0.8f, 0.1f), float2(0.0f, 0.9f) }; return float4(p[v], 0.5f, 1.0f); }));
  rs2_add(@"vs_min2", MSL(vertex float4 vs_min2(uint v [[vertex_id]]) {   // same first triangle as vs_min, different code
    float x = (v == 1u) ? 0.8f : ((v == 2u) ? 0.0f : -0.8f); float y = (v == 2u) ? 0.8f : -0.8f; return float4(x, y, 0.5f, 1.0f); }));
  rs2_add(@"vs_buf", MSL(vertex float4 vs_buf(uint v [[vertex_id]], const device float4 *pos [[buffer(0)]]) { return pos[v]; }));
  rs2_add(@"vs_full", MSL(vertex float4 vs_full(uint v [[vertex_id]]) { const float2 p[3] = { float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f) }; return float4(p[v], 0.5f, 1.0f); }));
  rs2_add(@"vs_tilt", MSL(vertex float4 vs_tilt(uint v [[vertex_id]]) {   // depth differs per vertex so slope scaled bias has an effect
    const float2 p[3] = { float2(-0.8f, -0.8f), float2(0.8f, -0.8f), float2(0.0f, 0.8f) }; return float4(p[v], 0.3f + 0.2f * float(v), 1.0f); }));
  rs2_add(@"vs_geo", MSL(vertex float4 vs_geo(uint vid [[vertex_id]], constant float &sz [[buffer(0)]]) {
    uint tri = vid / 3u, corner = vid % 3u; uint h = tri * 2654435761u; h ^= h >> 15; h *= 2246822519u; h ^= h >> 13;
    float cx = float(h & 0xffffu) / 32768.0f - 1.0f, cy = float((h >> 16) & 0xffffu) / 32768.0f - 1.0f; float2 off = corner == 0u ? float2(-sz, -sz) : (corner == 1u ? float2(sz, -sz) : float2(0.0f, sz));
    return float4(cx + off.x, cy + off.y, float((h >> 5) & 0xfffu) / 4096.0f * 0.9f + 0.05f, 1.0f); }));
  rs2_add(@"vs_layer", MSL(struct VL { float4 pos [[position]]; uint layer [[render_target_array_index]]; };
    vertex VL vs_layer(uint v [[vertex_id]], uint i [[instance_id]]) { const float2 p[3] = { float2(-0.8f, -0.8f), float2(0.8f, -0.8f), float2(0.0f, 0.8f) }; VL o; o.pos = float4(p[v] * (0.4f + 0.2f * float(i)), 0.5f, 1.0f); o.layer = i; return o; }));
  rs2_add(@"fs_min", MSL(fragment float4 fs_min() { return float4(1.0f, 0.5f, 0.25f, 1.0f); }));
  rs2_add(@"fs_min2", MSL(fragment float4 fs_min2() { return float4(0.25f, 0.5f, 1.0f, 1.0f); }));
  rs2_add(@"fs_pos", MSL(fragment float4 fs_pos(float4 p [[position]]) { return float4(p.x / 64.0f, p.y / 64.0f, 0.25f, 1.0f); }));
  rs2_add(@"fs_layer", MSL(fragment float4 fs_layer() { return float4(0.2f, 0.9f, 0.4f, 1.0f); }));
  // fragment shader scenes on the round-1 vertex data (Vtx buffer, VOut)
  rs2_add(@"fs_dfdx", MSL(fragment float4 fs_dfdx(VOut in [[stage_in]]) { return float4(abs(dfdx(in.uv)) * 32.0f, 0.5f, 1.0f); }));
  rs2_add(@"fs_dfdy", MSL(fragment float4 fs_dfdy(VOut in [[stage_in]]) { return float4(abs(dfdy(in.uv)) * 32.0f, 0.5f, 1.0f); }));
  rs2_add(@"fs_fwidth", MSL(fragment float4 fs_fwidth(VOut in [[stage_in]]) { return float4(fwidth(in.col.xyz) * 8.0f, 1.0f); }));
  rs2_add(@"fs_quad", MSL(fragment float4 fs_quad(VOut in [[stage_in]]) { float s = quad_sum(in.col.x + in.col.y); float m = quad_max(in.col.z); return float4(s * 0.25f, m, quad_broadcast(in.col.x, 1u), 1.0f); }));
  rs2_add(@"fs_half", MSL(fragment float4 fs_half(VOut in [[stage_in]]) { half4 c = half4(in.col) * 0.5h + half4(in.uv.xyxy); c = c * c + half4(0.1h); return float4(sqrt(c) * 0.5h); }));
  rs2_add(@"fs_smask", MSL(struct FSM { float4 c [[color(0)]]; uint m [[sample_mask]]; }; fragment FSM fs_smask(VOut in [[stage_in]]) { FSM o; o.c = in.col; o.m = 0x5u; return o; }));
  rs2_add(@"fs_fbf", MSL(fragment float4 fs_fbf(VOut in [[stage_in]], float4 prev [[color(0)]]) { return float4(in.col.rgb * 0.5f + prev.rgb * 0.5f, 1.0f); }));
  rs2_add(@"fs_pc", MSL(fragment float4 fs_pc(VOut in [[stage_in]], float2 pc [[point_coord]]) { return float4(pc, 0.5f, 1.0f); }));
  rs2_add(@"fs_front", MSL(fragment float4 fs_front(VOut in [[stage_in]], bool ff [[front_facing]]) { return ff ? float4(0.0f, 1.0f, 0.0f, 1.0f) : float4(1.0f, 0.0f, 0.0f, 1.0f); }));
  rs2_add(@"fs_bary", MSL(fragment float4 fs_bary(VOut in [[stage_in]], float3 b [[barycentric_coord]]) { return float4(b, 1.0f); }));
  const char *q[4] = {"[[flat]]", "[[center_no_perspective]]", "[[centroid_perspective]]", "[[sample_perspective]]"}; const char *tn[4] = {"flat", "noperspective", "centroid", "sample"};
  for (int i = 0; i < 4; i++) {   // interpolation qualifiers: one property per scene, the same vertex data
    rs2_add([NSString stringWithFormat:@"vs_i_%s", tn[i]], [NSString stringWithFormat:@"struct VI%d { float4 pos [[position]]; float4 col %s; };\n"
      "vertex VI%d vs_i_%s(const device Vtx *v [[buffer(0)]], uint vid [[vertex_id]]) { VI%d o; o.pos = v[vid].pos; o.col = v[vid].col; return o; }\n", i, q[i], i, tn[i], i]);
    rs2_add([NSString stringWithFormat:@"fs_i_%s", tn[i]], [NSString stringWithFormat:@"struct VI%d { float4 pos [[position]]; float4 col %s; };\n"
      "fragment float4 fs_i_%s(VI%d in [[stage_in]]) { return in.col; }\n", i, q[i], tn[i], i]);
  }
}
static id<MTLFunction> rfunc2(id<MTLDevice> dev, const char *name) {
  if (!name || !name[0]) return nil;
  NSString *src = rsrc2[[NSString stringWithUTF8String:name]];
  if (!src) return rfunc(dev, name);
  id<MTLLibrary> l = mklib2(dev, [RPRE stringByAppendingString:src], YES, 0, [NSString stringWithUTF8String:name]);
  return l ? [l newFunctionWithName:[NSString stringWithUTF8String:name]] : nil;
}

// ---------------------------------------------------------------- read-back of depth / stencil ----------------------------------------------------------------
static void log_samples(NSString *name, const uint8_t *p, size_t w, size_t h, size_t bpp) {
  size_t pts[5][2] = {{0, 0}, {w / 2, h / 2}, {w - 1, 0}, {0, h - 1}, {w - 1, h - 1}};
  for (int i = 0; i < 5; i++) { NSMutableString *s = [NSMutableString stringWithFormat:@"  %@ px(%zu,%zu)=", name, pts[i][0], pts[i][1]]; for (size_t k = 0; k < bpp; k++) [s appendFormat:@"%02x", p[(pts[i][1] * w + pts[i][0]) * bpp + k]]; sceneln(s); }
}
static void save_ds2(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLTexture> t, MTLPixelFormat f, size_t w, size_t h) {
  if (f == MTLPixelFormatDepth32Float) { save_tex(@"depth", t, 4); return; }
  if (f == MTLPixelFormatDepth16Unorm) { save_tex(@"depth", t, 2); return; }
  if (f == MTLPixelFormatStencil8) { save_tex(@"stencil", t, 1); return; }
  if (f != MTLPixelFormatDepth32Float_Stencil8) return;
  id<MTLBuffer> d = [dev newBufferWithLength:w * h * 4 options:MTLResourceStorageModeShared]; id<MTLBuffer> st = [dev newBufferWithLength:w * h options:MTLResourceStorageModeShared];
  id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
  [b copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1) toBuffer:d destinationOffset:0 destinationBytesPerRow:w * 4 destinationBytesPerImage:w * h * 4 options:MTLBlitOptionDepthFromDepthStencil];
  [b copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1) toBuffer:st destinationOffset:0 destinationBytesPerRow:w destinationBytesPerImage:w * h options:MTLBlitOptionStencilFromDepthStencil];
  [b endEncoding]; [cb commit]; [cb waitUntilCompleted];
  note_file(@"rt-depth.bin", [NSData dataWithBytes:d.contents length:w * h * 4]); note_file(@"rt-stencil.bin", [NSData dataWithBytes:st.contents length:w * h]);
  SCN(@"RT depth %zux%zu bytesPerPixel=4 (blit from depth/stencil)", w, h); log_samples(@"depth", d.contents, w, h, 4);
  SCN(@"RT stencil %zux%zu bytesPerPixel=1 (blit from depth/stencil)", w, h); log_samples(@"stencil", st.contents, w, h, 1);
}

// ---------------------------------------------------------------- scenes ----------------------------------------------------------------
static void build_r2(void) {
  build_rfns2();
  typedef struct { const char *tag; int load; int store; } LS;
  const LS ls[6] = {{"L_S", LA_LOAD, SA_STORE}, {"L_D", LA_LOAD, SA_DONTCARE}, {"D_S", LA_DONTCARE, SA_STORE}, {"D_D", LA_DONTCARE, SA_DONTCARE}, {"C_S", LA_CLEAR, SA_STORE}, {"C_D", LA_CLEAR, SA_DONTCARE}};
  // ---- tier 5: clear variants ----
  r2_tier = 5;
  for (int i = 0; i < 6; i++) { RS2 *r = R2add(NAMEF(@"r2_clr_%s", ls[i].tag), "R7.7: colour load/store action combination, no draw, prefilled target", P_CLEAR); r->cload = ls[i].load; r->cstore = ls[i].store; r->prefill = 1; }
  for (int i = 0; i < 3; i++) { RS2 *r = R2add(NAMEF(@"r2_clrdraw_%s", ls[i * 2].tag), "R7.7: load action with one triangle drawn (store = Store)", P_MINTRI); r->cload = ls[i * 2].load; r->cstore = SA_STORE; r->prefill = 1; }
  { int sel[4] = {4, 5, 0, 2}; for (int k = 0; k < 4; k++) { RS2 *r = R2add(NAMEF(@"r2_clrd_%s", ls[sel[k]].tag), "R7.7 clear of depth alone (no colour attachment)", P_CLEAR); r->fmt = 0; r->dfmt = MTLPixelFormatDepth32Float; r->dload = ls[sel[k]].load; r->dstore = ls[sel[k]].store; r->prefill = 1; } }
  { int sel[3] = {4, 0, 2}; for (int k = 0; k < 3; k++) { RS2 *r = R2add(NAMEF(@"r2_clrs_%s", ls[sel[k]].tag), "R7.7 clear of stencil alone (Stencil8)", P_CLEAR); r->fmt = 0; r->dfmt = MTLPixelFormatStencil8; r->sload = ls[sel[k]].load; r->sstore = ls[sel[k]].store; r->prefill = 1; } }
  { RS2 *r = R2add("r2_clrds_CC", "R7.7 clear depth and stencil together (D32S8)", P_CLEAR); r->fmt = 0; r->dfmt = MTLPixelFormatDepth32Float_Stencil8; r->prefill = 1;
    r = R2add("r2_clrds_CL", "R7.7 depth Clear, stencil Load (D32S8)", P_CLEAR); r->fmt = 0; r->dfmt = MTLPixelFormatDepth32Float_Stencil8; r->sload = LA_LOAD; r->prefill = 1;
    r = R2add("r2_clrds_LC", "R7.7 depth Load, stencil Clear (D32S8)", P_CLEAR); r->fmt = 0; r->dfmt = MTLPixelFormatDepth32Float_Stencil8; r->dload = LA_LOAD; r->prefill = 1;
    r = R2add("r2_clrcds", "R7.7 colour + depth + stencil clear in one pass (no draw)", P_CLEAR); r->dfmt = MTLPixelFormatDepth32Float_Stencil8; r->prefill = 1; }
  struct { int w, h; } sz[] = {{1, 1}, {31, 31}, {33, 33}, {64, 64}, {65, 65}, {100, 100}, {255, 255}, {256, 256}, {257, 257}, {1000, 600}, {1920, 1080}, {3840, 2160}};
  for (size_t i = 0; i < sizeof sz / sizeof sz[0]; i++) {
    RS2 *r = R2add(NAMEF(@"r2_clrsz_%dx%d", sz[i].w, sz[i].h), "R7.7: clear at a target size (tile count, non multiples of the tile)", P_CLEAR); r->w = sz[i].w; r->h = sz[i].h;
    if (sz[i].w >= 1920) { r->capmb = 64; r->maxdump = 4; }
  }
  { RS2 *r = R2add("r2_clrsz_ms4_1920x1080", "R7.7: 4x MSAA clear + resolve at 1080p", P_CLEAR); r->w = 1920; r->h = 1080; r->ns = 4; r->capmb = 64; r->maxdump = 4; }
  { RS2 *r = R2add("r2_clrsz_dcs_1920x1080", "R7.7: colour+depth+stencil clear at 1080p", P_CLEAR); r->w = 1920; r->h = 1080; r->dfmt = MTLPixelFormatDepth32Float_Stencil8; r->capmb = 64; r->maxdump = 4; }
  struct { const char *tag; MTLPixelFormat f; } cf[] = {{"bgra8", MTLPixelFormatBGRA8Unorm}, {"srgb8", MTLPixelFormatRGBA8Unorm_sRGB}, {"rgba16f", MTLPixelFormatRGBA16Float}, {"rgba32f", MTLPixelFormatRGBA32Float}, {"r8", MTLPixelFormatR8Unorm},
    {"rg8", MTLPixelFormatRG8Unorm}, {"rgb10a2", MTLPixelFormatRGB10A2Unorm}, {"r16f", MTLPixelFormatR16Float}, {"r32f", MTLPixelFormatR32Float}, {"rg16f", MTLPixelFormatRG16Float}, {"rgba16u", MTLPixelFormatRGBA16Unorm}};
  for (size_t i = 0; i < sizeof cf / sizeof cf[0]; i++) { RS2 *r = R2add(NAMEF(@"r2_clrfmt_%s", cf[i].tag), "G16: clear of a colour target in each format (clear value encoding in the attachment page)", P_CLEAR); r->fmt = cf[i].f; }
  { RS2 *r = R2add("r2_clrfmt_rgba16f_1920x1080", "G16: 1080p rgba16f clear (compressed colour target layout)", P_CLEAR); r->fmt = MTLPixelFormatRGBA16Float; r->w = 1920; r->h = 1080; r->capmb = 64; r->maxdump = 4; }
  { RS2 *r = R2add("r2_clrfmt_bgra8_1920x1080", "G16: 1080p bgra8 clear", P_CLEAR); r->fmt = MTLPixelFormatBGRA8Unorm; r->w = 1920; r->h = 1080; r->capmb = 64; r->maxdump = 4; }

  // ---- tier 6: the triangle and its one-change variants (all 64x64 RGBA8, vs_min + fs_min unless said otherwise) ----
  r2_tier = 6;
  R2add("r2_t0", "R7.1 R7.2: the smallest triangle, baseline for every r2_t_* diff", P_MINTRI);
  R2add("r2_t_vs2", "R7.2: another vertex shader, same fragment shader and same output", P_MINTRI)->vs = "vs_min2";
  { RS2 *r = R2add("r2_t_vsbuf", "R7.2: vertex shader reading positions from a vertex buffer at offset 0", P_MINTRI); r->vs = "vs_buf"; r->vbo_off = 0; }
  R2add("r2_t_fs2", "R7.2: another fragment shader (other constants), same vertex shader", P_MINTRI)->fs = "fs_min2";
  R2add("r2_t_fspos", "R7.2: another fragment shader (reads the position), same vertex shader", P_MINTRI)->fs = "fs_pos";
  R2add("r2_t_2tri", "R7.1: two triangles in one draw of 6 vertices", P_MINTRI)->nverts = 6;
  R2add("r2_t_2draw", "R7.1: two draws of one triangle each (vertexStart 0 and 3)", P_MINTRI)->draws = 2;
  { int offs[] = {16, 64, 256, 4096}; for (int i = 0; i < 4; i++) { RS2 *r = R2add(NAMEF(@"r2_t_vbo%d", offs[i]), "R7.1: vertex buffer bound at another byte offset (state word with the shifted VA)", P_MINTRI); r->vs = "vs_buf"; r->vbo_off = offs[i]; } }
  R2add("r2_t_vp", "R7.1: smaller viewport (8,8,48,40)", P_MINTRI)->vp = 1;
  { RS2 *r = R2add("r2_t_vp_depth", "R7.1: viewport with depth range 0.25..0.75 (depth attachment)", P_MINTRI); r->vp = 2; r->dfmt = MTLPixelFormatDepth32Float; r->depthtest = 1; }
  R2add("r2_t_scissor", "R7.1: scissor 16,16,32,32", P_MINTRI)->sc = 1;
  { RS2 *r = R2add("r2_t_vp_scissor", "R7.1: viewport and scissor together", P_MINTRI); r->vp = 1; r->sc = 1; }
  { int cc[4][2] = {{1, 1}, {1, 0}, {2, 1}, {2, 0}}; const char *tg[4] = {"back_ccwfront", "back_cwfront", "front_ccwfront", "front_cwfront"};
    for (int i = 0; i < 4; i++) { RS2 *r = R2add(NAMEF(@"r2_t_cull_%s", tg[i]), "R7.1: cull mode x front-face winding (the triangle is counter-clockwise on screen)", P_MINTRI); r->cull = cc[i][0]; r->wind = cc[i][1] + 1; } }
  { int cw[2] = {1, 2}; for (int i = 0; i < 2; i++) { RS2 *r = R2add(NAMEF(@"r2_t_cull_none_%s", i ? "ccw" : "cw"), "R7.1: winding set, culling off", P_MINTRI); r->wind = cw[i]; } }
  { RS2 *r = R2add("r2_t_depth0", "R7.1: depth attachment and test, no bias (baseline for the bias scenes)", P_MINTRI); r->vs = "vs_tilt"; r->dfmt = MTLPixelFormatDepth32Float; r->depthtest = 1; }
  { int b[4] = {1, 2, 3, 4}; const char *bn[4] = {"const", "slope", "slope_clamp", "const_half"};
    for (int i = 0; i < 4; i++) { RS2 *r = R2add(NAMEF(@"r2_t_bias_%s", bn[i]), "R7.1 G20: depth bias constant / slope scale / clamp on a tilted triangle", P_MINTRI); r->vs = "vs_tilt"; r->dfmt = MTLPixelFormatDepth32Float; r->depthtest = 1; r->bias = b[i]; } }
  { RS2 *r = R2add("r2_t_wmask0", "R7.1: colour write mask none (the draw writes nothing)", P_MINTRI); r->wmask0 = 1; }
  { RS2 *r = R2add("r2_t_depthonly", "R7.1: depth-only draw, no colour attachment, no fragment function", P_MINTRI); r->fmt = 0; r->dfmt = MTLPixelFormatDepth32Float; r->fs = ""; r->depthtest = 1; r->prefill = 0; }
  int tiles[] = {16, 32, 48, 64, 128, 256};
  for (size_t i = 0; i < 6; i++) { RS2 *r = R2add(NAMEF(@"r2_t_scis%d", tiles[i]), "R7.1: one fullscreen triangle, scissor NxN at the origin of a 256x256 target (tile count steps; tile size unknown)", P_MINTRI); r->vs = "vs_full"; r->w = r->h = 256; r->sc = 100 + tiles[i]; }
  { RS2 *r = R2add("r2_t_2pso_fs", "R7.3: two pipelines in one pass, same vertex shader, different fragment shaders (A then B)", P_2PSO); r->vs2 = "vs_min"; r->fs2 = "fs_min2"; r->seq = "AB"; }
  { RS2 *r = R2add("r2_t_2pso_vs", "R7.3: two pipelines in one pass, different vertex shaders, same fragment shader", P_2PSO); r->vs2 = "vs_min2"; r->fs2 = "fs_min"; r->seq = "AB"; }
  { RS2 *r = R2add("r2_t_2pso_both", "R7.3: two pipelines in one pass, both shaders differ", P_2PSO); r->vs2 = "vs_min2"; r->fs2 = "fs_pos"; r->seq = "AB"; }
  { RS2 *r = R2add("r2_t_2pso_aba", "R7.3: pipeline A, B, then A again (re-bind, shader selection per draw)", P_2PSO); r->vs2 = "vs_min"; r->fs2 = "fs_min2"; r->seq = "ABA"; }
  { RS2 *r = R2add("r2_t_2pso_same", "R7.3: the same pipeline bound twice (control for the A/B scenes)", P_2PSO); r->vs2 = "vs_min"; r->fs2 = "fs_min"; r->seq = "AB"; }
  { RS2 *r = R2add("r2_t_nodraw_vp", "R7.7: pass with a pipeline, viewport and scissor set but zero draws", P_NODRAW); r->vp = 1; r->sc = 1; }
  R2add("r2_t_nodraw_plain", "R7.7: pass with a pipeline set and zero draws", P_NODRAW);
  R2add("r2_t_draw0", "R7.7: one draw call with vertexCount 0", P_DRAW0)->vp = 1;

  // ---- tier 8: the rest of render: fragment shader forms (unseen mnemonics), layered, tile function ----
  r2_tier = 8;
  const char *wd = "ISA:frag (f32dfdx, f32dfdy, qRed*, quadbfly, pixinfo, imgwci, ldcfr, cem_calc): ";
  struct { const char *n; const char *fs; const char *w; int ns; int geom; const char *vs; } fr[] = {
    {"r2_f_dfdx", "fs_dfdx", "dfdx of a varying", 1, G_VARY, "vs_main"}, {"r2_f_dfdy", "fs_dfdy", "dfdy of a varying", 1, G_VARY, "vs_main"}, {"r2_f_fwidth", "fs_fwidth", "fwidth of a colour varying", 1, G_VARY, "vs_main"},
    {"r2_f_quad", "fs_quad", "quad_sum / quad_max / quad_broadcast in a fragment shader", 1, G_VARY, "vs_main"}, {"r2_f_half", "fs_half", "half-precision fragment math", 1, G_VARY, "vs_main"},
    {"r2_f_smask", "fs_smask", "[[sample_mask]] output, 4x MSAA", 4, G_VARY, "vs_main"}, {"r2_f_pointcoord", "fs_pc", "[[point_coord]]", 1, G_POINTS, "vs_point"}, {"r2_f_front", "fs_front", "[[front_facing]]", 1, G_OVLREV, "vs_main"},
    {"r2_f_bary", "fs_bary", "[[barycentric_coord]]", 1, G_VARY, "vs_main"}, {"r2_f_interp_flat", "fs_i_flat", "flat interpolation", 1, G_VARY, "vs_i_flat"},
    {"r2_f_interp_noperspective", "fs_i_noperspective", "center_no_perspective interpolation", 1, G_VARY, "vs_i_noperspective"}, {"r2_f_interp_centroid", "fs_i_centroid", "centroid_perspective, 4x MSAA", 4, G_VARY, "vs_i_centroid"},
    {"r2_f_interp_sample", "fs_i_sample", "sample_perspective, 4x MSAA", 4, G_VARY, "vs_i_sample"},
  };
  for (size_t i = 0; i < sizeof fr / sizeof fr[0]; i++) { RS2 *r = R2add(fr[i].n, NAMEF(@"%s%s", wd, fr[i].w), P_GEOM); r->fs = fr[i].fs; r->vs = fr[i].vs; r->ns = fr[i].ns; r->geom = fr[i].geom; }
  { RS2 *r = R2add("r2_f_fbfetch", "ISA:frag: fragment shader reading the framebuffer ([[color(0)]] input, programmable blending), load action Load", P_GEOM); r->fs = "fs_fbf"; r->vs = "vs_main"; r->geom = G_VARY; r->cload = LA_LOAD; r->prefill = 1; }
  { RS2 *r = R2add("r2_f_layered", "G18: layered rendering, 4 slices, instance id selects the layer ([[render_target_array_index]])", P_LAYER); r->vs = "vs_layer"; r->fs = "fs_layer"; }
#ifndef OBCAP_NO_TILE
  { RS2 *r = R2add("r2_tile_fn", "ISA:tile (allocate_uvb, ldtps, sttps, atomictps, imageblock): a tile function after a draw", P_TILE); r->vs = "vs_min"; r->fs = "fs_min"; }
#endif
  // large geometry: triangles 1k..1M with a one-varying-less shader, and with 8 varyings (vs_proc / fs_big); tiler heap growth, parameter buffer
  { uint32_t n[4] = {1000, 10000, 100000, 1000000}; const char *nn[4] = {"1k", "10k", "100k", "1m"};
    for (int i = 0; i < 4; i++) {
      RS2 *r = R2add(NAMEF(@"r2_geo_%s", nn[i]), "G21 R7.8: n small triangles in one draw (no varyings), 2048x2048: tiler heap growth, steps", P_GEO); r->vs = "vs_geo"; r->fs = "fs_min"; r->w = r->h = 2048; r->tris = n[i]; r->tsize = 0.01f; r->bench = 3; r->capmb = 8; r->maxdump = 4;
      r = R2add(NAMEF(@"r2_geo8_%s", nn[i]), "G21 R7.8: n triangles with 8 varyings each (vs_proc/fs_big), 2048x2048", P_GEO); r->vs = "vs_proc"; r->fs = "fs_big"; r->w = r->h = 2048; r->tris = n[i]; r->tsize = 0; r->bench = 3; r->capmb = 8; r->maxdump = 4;
    } }
  // ---- tier 9: the heavy ones, last ----
  r2_tier = 9;
  { RS2 *r = R2add("r2_geo_4m", "G21: 4M tiny triangles, no varyings (parameter buffer growth beyond the default)", P_GEO); r->vs = "vs_geo"; r->fs = "fs_min"; r->w = r->h = 2048; r->tris = 4000000; r->tsize = 0.005f; r->bench = 2; r->capmb = 8; r->maxdump = 4; }
  { RS2 *r = R2add("r2_geo_partial", "G21 R7.8: 1M large overlapping triangles with depth test at 4096x4096 (overdraw, partial render)", P_GEO); r->vs = "vs_geo"; r->fs = "fs_min"; r->w = r->h = 4096; r->dfmt = MTLPixelFormatDepth32Float; r->depthtest = 1;
    r->tris = 1000000; r->tsize = 0.1f; r->bench = 2; r->capmb = 8; r->maxdump = 4; }
  { RS2 *r = R2add("r2_geo8_4m", "G21: 4M triangles with 8 varyings (12M vertices: forces tiler heap growth / partial render)", P_GEO); r->vs = "vs_proc"; r->fs = "fs_big"; r->w = r->h = 2048; r->tris = 4000000; r->bench = 1; r->capmb = 8; r->maxdump = 4; }
}

// ---------------------------------------------------------------- runner ----------------------------------------------------------------
static id<MTLRenderPipelineState> mkpso2(id<MTLDevice> dev, id<MTLFunction> vs, id<MTLFunction> fs, RS2 *s, BOOL archive, NSError **err) {
  MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = vs; if (fs) pd.fragmentFunction = fs;
  if (s->fmt) { pd.colorAttachments[0].pixelFormat = s->fmt; if (s->wmask0) pd.colorAttachments[0].writeMask = MTLColorWriteMaskNone; }
  if (s->ns > 1) pd.rasterSampleCount = s->ns;
  if (fmt_has_depth(s->dfmt)) pd.depthAttachmentPixelFormat = s->dfmt;
  if (fmt_has_stencil(s->dfmt)) pd.stencilAttachmentPixelFormat = s->dfmt;
  if (s->geom == G_POINTS) pd.inputPrimitiveTopology = MTLPrimitiveTopologyClassPoint;
  if (s->prog == P_LAYER) pd.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;   // session 3: round 2 failed here ("writes render_target_array_index but inputPrimitiveTopology is not specified")
  id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:pd error:err];
  if (p && archive) save_archive(dev, pd, nil, nil);
  return p;
}

static int run_render2(id<MTLDevice> dev, RS2 *s) {
  set_dump_caps(s->capmb ? s->capmb : 16, s->maxdump ? s->maxdump : 40);
  SCN(@"WHY %s", s->why ? s->why : "");
  NSError *err = nil; NSUInteger W = s->w, H = s->h; int ns = s->ns; BOOL hasC = s->fmt != 0, hasD = fmt_has_depth(s->dfmt), hasS = fmt_has_stencil(s->dfmt);
  if (ns > 1 && ![dev supportsTextureSampleCount:ns]) { SCN(@"SKIP: sample count %d not supported", ns); return 7; }
  id<MTLCommandQueue> q = [dev newCommandQueue];
  // targets
  id<MTLTexture> color = nil, msaa = nil, dtex = nil;
  if (hasC) {
    MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:s->fmt width:W height:H mipmapped:NO];
    if (s->prog == P_LAYER) { cd.textureType = MTLTextureType2DArray; cd.arrayLength = 4; }
    cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; cd.storageMode = MTLStorageModeShared;
    color = [dev newTextureWithDescriptor:cd]; if (!color) { SCN(@"colour target alloc failed"); return 6; } describe_tex(@"color0", color);
    if (ns > 1) {
      MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:s->fmt width:W height:H mipmapped:NO];
      md.textureType = MTLTextureType2DMultisample; md.sampleCount = ns; md.usage = MTLTextureUsageRenderTarget; md.storageMode = MTLStorageModePrivate;
      msaa = [dev newTextureWithDescriptor:md]; if (!msaa) { SCN(@"msaa target alloc failed"); return 6; } describe_tex(@"msaa0", msaa);
    }
  }
  if (s->dfmt) {
    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:s->dfmt width:W height:H mipmapped:NO];
    dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModeShared;
    dtex = [dev newTextureWithDescriptor:dd]; if (!dtex) { SCN(@"depth target alloc failed"); return 6; } describe_tex(@"depth", dtex);
  }
  // unarmed fill pass: every attachment gets a known pattern and is stored
  if (s->prefill && ns == 1) {
    MTLRenderPassDescriptor *fp = [MTLRenderPassDescriptor renderPassDescriptor];
    if (hasC) { fp.colorAttachments[0].texture = color; fp.colorAttachments[0].loadAction = MTLLoadActionClear; fp.colorAttachments[0].clearColor = MTLClearColorMake(0.9, 0.1, 0.3, 0.7); fp.colorAttachments[0].storeAction = MTLStoreActionStore; }
    if (hasD) { fp.depthAttachment.texture = dtex; fp.depthAttachment.loadAction = MTLLoadActionClear; fp.depthAttachment.clearDepth = 0.25; fp.depthAttachment.storeAction = MTLStoreActionStore; }
    if (hasS) { fp.stencilAttachment.texture = dtex; fp.stencilAttachment.loadAction = MTLLoadActionClear; fp.stencilAttachment.clearStencil = 0x33; fp.stencilAttachment.storeAction = MTLStoreActionStore; }
    id<MTLCommandBuffer> fcb = [q commandBuffer]; id<MTLRenderCommandEncoder> fe = [fcb renderCommandEncoderWithDescriptor:fp]; [fe endEncoding]; [fcb commit]; [fcb waitUntilCompleted];
    SCN(@"PREFILL status=%ld", (long)fcb.status);
  }
  // the scene's pass
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  if (hasC) {
    MTLRenderPassColorAttachmentDescriptor *ca = rp.colorAttachments[0]; ca.loadAction = (MTLLoadAction)s->cload; ca.clearColor = MTLClearColorMake(0x11 / 255.0, 0x22 / 255.0, 0x33 / 255.0, 0x44 / 255.0);
    if (ns > 1) { ca.texture = msaa; ca.resolveTexture = color; ca.storeAction = MTLStoreActionMultisampleResolve; ca.loadAction = MTLLoadActionClear; }
    else { ca.texture = color; ca.storeAction = (MTLStoreAction)s->cstore; }
  }
  if (hasD) { rp.depthAttachment.texture = dtex; rp.depthAttachment.loadAction = (MTLLoadAction)s->dload; rp.depthAttachment.clearDepth = s->depthtest ? 1.0 : 0.75; rp.depthAttachment.storeAction = (MTLStoreAction)s->dstore; }
  if (hasS) { rp.stencilAttachment.texture = dtex; rp.stencilAttachment.loadAction = (MTLLoadAction)s->sload; rp.stencilAttachment.clearStencil = 0x55; rp.stencilAttachment.storeAction = (MTLStoreAction)s->sstore; }
  if (s->prog == P_LAYER) rp.renderTargetArrayLength = 4;
  BOOL drawing = s->prog != P_CLEAR;
  id<MTLFunction> vs = nil, fs = nil, vs2 = nil, fs2 = nil;
  if (drawing) {
    vs = rfunc2(dev, s->vs); fs = rfunc2(dev, s->fs); if (!vs || (s->fs[0] && !fs)) return 3;
    if (s->prog == P_2PSO) { vs2 = rfunc2(dev, s->vs2); fs2 = rfunc2(dev, s->fs2); if (!vs2 || !fs2) return 3; }
  }
  id<MTLRenderPipelineState> pso = nil, pso2 = nil, tpso = nil;
  if (drawing) {
    pso = mkpso2(dev, vs, fs, s, YES, &err); if (!pso) { SCN(@"PIPELINE FAILED: %@", err); return 4; }
    if (s->prog == P_2PSO) { pso2 = mkpso2(dev, vs2, fs2, s, NO, &err); if (!pso2) { SCN(@"PIPELINE FAILED (second): %@", err); return 4; } }
  }
#ifndef OBCAP_NO_TILE
  if (s->prog == P_TILE) {
    NSString *tsrc = MSL(struct FragData { half4 color [[color(0)]]; };
      kernel void tile_k(imageblock<FragData, imageblock_layout_implicit> ib, ushort2 tid [[thread_position_in_threadgroup]]) { FragData d = ib.read(tid); d.color = d.color * 0.5h + 0.25h; ib.write(d, tid); });
    id<MTLLibrary> tl = mklib2(dev, tsrc, YES, 0, @"tile_k"); if (!tl) return 3;
    MTLTileRenderPipelineDescriptor *td = [MTLTileRenderPipelineDescriptor new];
    td.tileFunction = [tl newFunctionWithName:@"tile_k"]; td.colorAttachments[0].pixelFormat = s->fmt; td.threadgroupSizeMatchesTileSize = YES;
    tpso = [dev newRenderPipelineStateWithTileDescriptor:td options:MTLPipelineOptionNone reflection:nil error:&err];
    if (!tpso) { SCN(@"PIPELINE FAILED (tile): %@", err); return 4; }
  }
#endif
  // geometry and state
  id<MTLBuffer> vb = nil; NSUInteger nv = s->nverts; MTLPrimitiveType prim = MTLPrimitiveTypeTriangle;
  if (s->prog == P_GEOM) { Vtx vtx[12]; nv = make_verts(s->geom, vtx); vb = [dev newBufferWithBytes:vtx length:sizeof(Vtx) * nv options:MTLResourceStorageModeShared]; describe_buf(@"vertex", vb); if (s->geom == G_POINTS) prim = MTLPrimitiveTypePoint; }
  if (s->prog == P_MINTRI && !strcmp(s->vs, "vs_buf")) {
    size_t len = (size_t)s->vbo_off + 6 * 16 + 64; vb = [dev newBufferWithLength:len options:MTLResourceStorageModeShared]; memset(vb.contents, 0, len);
    float tri[6][4] = {{-0.8f, -0.8f, 0.5f, 1}, {0.8f, -0.8f, 0.5f, 1}, {0.0f, 0.8f, 0.5f, 1}, {-0.8f, 0.1f, 0.5f, 1}, {0.8f, 0.1f, 0.5f, 1}, {0.0f, 0.9f, 0.5f, 1}};
    memcpy((uint8_t *)vb.contents + s->vbo_off, tri, sizeof tri); describe_buf(@"vertex", vb);
  }
  uint32_t ref0 = 0; double cdepth = 1.0; id<MTLDepthStencilState> dss = nil;
  if (hasD && s->depthtest) dss = mkds(dev, D_LESS, hasS, 0, &ref0, &cdepth);
  float geosz = s->tsize; const uint32_t maxv = 3000000;
  void (^encode)(id<MTLRenderCommandEncoder>) = ^(id<MTLRenderCommandEncoder> e) {
    if (s->prog == P_CLEAR) return;
    [e setRenderPipelineState:pso];
    if (dss) [e setDepthStencilState:dss];
    if (vb) [e setVertexBuffer:vb offset:(s->prog == P_MINTRI) ? s->vbo_off : 0 atIndex:0];
    if (s->vp == 1) [e setViewport:(MTLViewport){8, 8, 48, 40, 0, 1}];
    if (s->vp == 2) [e setViewport:(MTLViewport){0, 0, (double)W, (double)H, 0.25, 0.75}];
    if (s->sc == 1) [e setScissorRect:(MTLScissorRect){16, 16, 32, 32}];
    if (s->sc > 100) [e setScissorRect:(MTLScissorRect){0, 0, (NSUInteger)(s->sc - 100), (NSUInteger)(s->sc - 100)}];
    if (s->cull) { [e setCullMode:s->cull == 1 ? MTLCullModeBack : MTLCullModeFront]; }
    if (s->wind) [e setFrontFacingWinding:s->wind == 1 ? MTLWindingClockwise : MTLWindingCounterClockwise];
    switch (s->bias) { case 1: [e setDepthBias:1000000.0f slopeScale:0.0f clamp:0.0f]; break; case 2: [e setDepthBias:0.0f slopeScale:100.0f clamp:0.0f]; break;
      case 3: [e setDepthBias:0.0f slopeScale:100.0f clamp:0.01f]; break; case 4: [e setDepthBias:500000.0f slopeScale:0.0f clamp:0.0f]; break; default: break; }
    switch (s->prog) {
      case P_NODRAW: break;
      case P_DRAW0: [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:0]; break;
      case P_2PSO: { size_t n = strlen(s->seq); for (size_t i = 0; i < n; i++) { [e setRenderPipelineState:s->seq[i] == 'A' ? pso : pso2]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:3 * (i & 1) vertexCount:3]; } break; }
      case P_GEO: {
        if (!strcmp(s->vs, "vs_geo")) [e setVertexBytes:&geosz length:sizeof geosz atIndex:0];
        uint64_t left = (uint64_t)s->tris * 3, start = 0;
        while (left) { uint32_t c = left > maxv ? maxv : (uint32_t)left; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:start vertexCount:c]; start += c; left -= c; }
        break; }
      case P_LAYER: [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4]; break;
      case P_TILE:
#ifndef OBCAP_NO_TILE
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e setRenderPipelineState:tpso]; [e dispatchThreadsPerTile:MTLSizeMake(32, 32, 1)];
#endif
        break;
      default:
        if (s->draws == 2) { [e drawPrimitives:prim vertexStart:0 vertexCount:3]; [e drawPrimitives:prim vertexStart:3 vertexCount:3]; }
        else [e drawPrimitives:prim vertexStart:0 vertexCount:nv];
        break;
    }
  };
  id<MTLCommandBuffer> cb = [q commandBuffer];
  id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
  encode(e);
  [e endEncoding];
  SCN(@"SCENE %s prog=%d target %lux%lu fmt=%lu depthfmt=%lu samples=%d load=%d/%d store=%d/%d", s->name, s->prog, (unsigned long)W, (unsigned long)H, (unsigned long)s->fmt, (unsigned long)s->dfmt, ns, s->cload, s->dload, s->cstore, s->dstore);
  int rc = commit_wait(cb, YES, "arm-commit");
  if (hasC) {
    if (s->prog == P_LAYER) {
      for (int k = 0; k < 4; k++) {
        size_t row = W * 4; NSMutableData *d = [NSMutableData dataWithLength:row * H];
        [color getBytes:d.mutableBytes bytesPerRow:row bytesPerImage:row * H fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 slice:k];
        note_file([NSString stringWithFormat:@"rt-layer%d.bin", k], d); SCN(@"RT layer%d %lux%lu bytesPerPixel=4", k, (unsigned long)W, (unsigned long)H); log_samples([NSString stringWithFormat:@"layer%d", k], d.bytes, W, H, 4);
      }
    } else save_tex(@"color0", color, fmt_bpp(s->fmt));
  }
  if (dtex && ns == 1) save_ds2(dev, q, dtex, s->dfmt, W, H);
  if (s->bench && s->prog == P_GEO) {
    ior_begin();
    for (int r = 0; r < s->bench; r++) {
      MTLRenderPassDescriptor *r2 = rp; id<MTLCommandBuffer> c2 = [q commandBuffer]; id<MTLRenderCommandEncoder> e2 = [c2 renderCommandEncoderWithDescriptor:r2];
      encode(e2); [e2 endEncoding]; double t0 = now_ms(); [c2 commit]; [c2 waitUntilCompleted];
      SCN(@"BENCH %s run %d wall_ms=%.3f gpu_ms=%.3f status=%ld", s->name, r + 1, now_ms() - t0, (c2.GPUEndTime - c2.GPUStartTime) * 1000.0, (long)c2.status);
    }
    ior_end([NSString stringWithUTF8String:s->name]);
  }
  return rc;
}
