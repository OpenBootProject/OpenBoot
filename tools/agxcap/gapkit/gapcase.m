// gapcase: macOS capture kit for render features the corpus lacks (CAPTURE-GAPKIT.md). One process = ONE case: gapcase <name> | list | listwhy
// build: see build.sh. Run under the interposer (run-all.sh): OBCAP_DIR=<dir> OBCAP_HOLDARM=1 DYLD_INSERT_LIBRARIES=obcap_interpose.dylib ./gapcase <name>
// Every case: 64x64 RGBA8Unorm shared target, runtime-compiled MSL, fixed values (colours are n/255 so the unorm8 result is exact), a CPU
// pixel check (CHECK lines in scene.txt), the commit(s) armed like obcap_common.h commit_wait (HOLDARM). Output files follow the corpus layout:
// scene.txt, stdout.txt, calls.log, dNNN/, regions-dNNN.txt, rt-<tex>.bin, pipelines.metallib.
#import <Metal/Metal.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>

#define MSL(...) @#__VA_ARGS__

// ---------------------------------------------------------------- helpers (same behaviour as obcap_common.h) ----------------------------------
static NSString *capdir(void) { const char *d = getenv("OBCAP_DIR"); return [NSString stringWithUTF8String:d ? d : "."]; }
static void note_file(NSString *name, NSData *d) { [d writeToFile:[capdir() stringByAppendingPathComponent:name] atomically:NO]; }
static void sceneln(NSString *s) {
  NSString *p = [capdir() stringByAppendingPathComponent:@"scene.txt"];
  NSFileHandle *h = [NSFileHandle fileHandleForWritingAtPath:p];
  if (!h) { [@"" writeToFile:p atomically:NO encoding:NSUTF8StringEncoding error:nil]; h = [NSFileHandle fileHandleForWritingAtPath:p]; }
  [h seekToEndOfFile]; [h writeData:[[s stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding]]; [h closeFile];
  NSLog(@"%@", s);
}
#define SCN(...) sceneln([NSString stringWithFormat:__VA_ARGS__])
static void mark(const char *l) { void (*m)(const char *) = dlsym(RTLD_DEFAULT, "obcap_mark"); if (m) m(l); }
static void dump_now(const char *l) { void (*d)(const char *) = dlsym(RTLD_DEFAULT, "obcap_dump"); if (d) d(l); }
static double now_ms(void) { static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb); return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6; }
static void describe_buf(NSString *name, id<MTLBuffer> b) { SCN(@"BUFFER %@ gpu=0x%llx cpu=%p length=%lu", name, (unsigned long long)b.gpuAddress, b.contents, (unsigned long)b.length); }
static void describe_tex(NSString *name, id<MTLTexture> t) {
  SCN(@"TEXTURE %@ %lux%lu fmt=%lu samples=%lu storage=%lu usage=0x%lx gpuResourceID=0x%llx", name, (unsigned long)t.width, (unsigned long)t.height,
      (unsigned long)t.pixelFormat, (unsigned long)t.sampleCount, (unsigned long)t.storageMode, (unsigned long)t.usage, (unsigned long long)t.gpuResourceID._impl);
}
// rt-<name>.bin = level 0 pixels, 4 bytes per pixel (row-major, 64x64 RGBA8)
static NSData *save_tex(NSString *name, id<MTLTexture> t) {
  size_t w = t.width, h = t.height, row = w * 4;
  NSMutableData *d = [NSMutableData dataWithLength:row * h];
  [t getBytes:d.mutableBytes bytesPerRow:row fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
  note_file([NSString stringWithFormat:@"rt-%@.bin", name], d);
  SCN(@"RT %@ %zux%zu bytesPerPixel=4 rowBytes=%zu fmt=%lu", name, w, h, row, (unsigned long)t.pixelFormat);
  return d;
}
static int commit_wait(id<MTLCommandBuffer> cb, const char *label) {
  dispatch_semaphore_t sem = dispatch_semaphore_create(0);
  [cb addCompletedHandler:^(id<MTLCommandBuffer> c) { dispatch_semaphore_signal(sem); }];
  const char *hv = getenv("OBCAP_HOLDARM"); BOOL hold = hv && atoi(hv) > 0;   // stay armed until the job completed (interposer: HOLDARM)
  mark(label); setenv("OBCAP_ARM", "1", 1);
  double t0 = now_ms();
  [cb commit];
  if (!hold) setenv("OBCAP_ARM", "0", 1);
  if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 40ll * NSEC_PER_SEC)) != 0) { SCN(@"TIMEOUT after 40 s (GPU hang?) - leaving"); dump_now("timeout"); _exit(9); }
  double wall = now_ms() - t0;
  if (hold) setenv("OBCAP_ARM", "0", 1);
  dump_now("after-complete");
  SCN(@"SUBMIT %s status=%ld error=%@ wall_ms=%.3f gpu_ms=%.3f", label, (long)cb.status, cb.error, wall, (cb.GPUEndTime - cb.GPUStartTime) * 1000.0);
  return cb.status == MTLCommandBufferStatusCompleted ? 0 : 5;
}

// one binary archive for all pipelines of the case -> pipelines.metallib (the shader code the driver compiled)
static id<MTLBinaryArchive> gar;
static void archive_add(id<MTLDevice> dev, MTLRenderPipelineDescriptor *rd) {
  NSError *err = nil;
  if (!gar) { gar = [dev newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&err]; if (!gar) { SCN(@"binary archive unavailable: %@", err); return; } }
  if (![gar addRenderPipelineFunctionsWithDescriptor:rd error:&err]) SCN(@"archive add failed: %@", err);
}
static void archive_add_c(id<MTLDevice> dev, MTLComputePipelineDescriptor *cd) {
  NSError *err = nil;
  if (!gar) { gar = [dev newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&err]; if (!gar) { SCN(@"binary archive unavailable: %@", err); return; } }
  if (![gar addComputePipelineFunctionsWithDescriptor:cd error:&err]) SCN(@"archive add (compute) failed: %@", err);
}
static void archive_save(void) {
  if (!gar) return;
  NSError *err = nil;
  if (![gar serializeToURL:[NSURL fileURLWithPath:[capdir() stringByAppendingPathComponent:@"pipelines.metallib"]] error:&err]) SCN(@"archive serialize failed: %@", err);
  else SCN(@"pipelines.metallib written");
}

// ---------------------------------------------------------------- shaders ----------------------------------------------------------------
static NSString *kSrc = MSL(
  struct VO { float4 pos [[position]]; };
  struct U2 { float4 col; uint mode; float scale; float2 pad; };
  vertex VO vs_g(uint v [[vertex_id]], const device float4 *p [[buffer(0)]]) { VO o; o.pos = p[v]; return o; }
  fragment float4 fs_one(constant float4 &t [[buffer(0)]]) { return t; }
  fragment float4 fs_mixed(constant float4 &a [[buffer(0)]], constant U2 &b [[buffer(1)]]) {
    return b.mode == 1u ? float4(a.rgb * b.scale + b.col.rgb, 1.0f) : float4(1.0f, 0.0f, 1.0f, 1.0f); }
);

// ---------------------------------------------------------------- scene data ----------------------------------------------------------------
typedef struct { float c[4]; } F4;
static F4 col8(int r, int g, int b) { F4 f = {{ r / 255.0f, g / 255.0f, b / 255.0f, 1.0f }}; return f; }
static const int CLR[4] = {32, 64, 96, 255};                 // the pass clear colour of every case (exact in unorm8)
static void pix(float x, float y, int *px, int *py) { *px = (int)((x + 1.0f) * 32.0f); *py = (int)((1.0f - y) * 32.0f); }   // NDC -> pixel (origin top left)
// V[0..11]: four triangles, centres TL TR BL BR (vertices 3k..3k+2); V[12..15] unused
static void quad_verts(float v[16][4]) {
  float cx[4] = {-0.5f, 0.5f, -0.5f, 0.5f}, cy[4] = {0.5f, 0.5f, -0.5f, -0.5f};
  memset(v, 0, 16 * 16);
  for (int k = 0; k < 4; k++) {
    float p[3][2] = {{cx[k] - 0.35f, cy[k] - 0.35f}, {cx[k] + 0.35f, cy[k] - 0.35f}, {cx[k], cy[k] + 0.35f}};
    for (int i = 0; i < 3; i++) { v[3 * k + i][0] = p[i][0]; v[3 * k + i][1] = p[i][1]; v[3 * k + i][2] = 0.5f; v[3 * k + i][3] = 1.0f; }
  }
  for (int i = 12; i < 16; i++) { v[i][2] = 0.5f; v[i][3] = 1.0f; }
}
static void quad_centroid(int k, int *px, int *py) { float cx[4] = {-0.5f, 0.5f, -0.5f, 0.5f}, cy[4] = {0.5f, 0.5f, -0.5f, -0.5f}; pix(cx[k], cy[k] - 0.35f / 3.0f, px, py); }

typedef struct { int x, y; int c[4]; const char *what; } Ex;
static int check(NSData *d, const Ex *ex, int n) {
  const uint8_t *p = d.bytes; int bad = 0;
  for (int i = 0; i < n; i++) {
    const uint8_t *q = p + (ex[i].y * 64 + ex[i].x) * 4; int ok = 1;
    for (int k = 0; k < 4; k++) if (abs((int)q[k] - ex[i].c[k]) > 1) ok = 0;
    SCN(@"CHECK %s px(%d,%d) got %02x%02x%02x%02x want %02x%02x%02x%02x %@", ex[i].what, ex[i].x, ex[i].y, q[0], q[1], q[2], q[3], ex[i].c[0], ex[i].c[1], ex[i].c[2], ex[i].c[3], ok ? @"PASS" : @"FAIL");
    bad += !ok;
  }
  SCN(@"CHECKS %d failed of %d", bad, n);
  return bad;
}

// ---------------------------------------------------------------- the cases ----------------------------------------------------------------
typedef struct { const char *name, *why; } Case;
static const Case kCases[] = {
  {"g_a_load_1cb",     "(a) pass 1 Clear + triangle A, pass 2 Load + triangle B (own encoder), both in ONE command buffer; Store, 64x64 RGBA8"},
  {"g_a_load_2cb",     "(a) same two passes in TWO command buffers (each commit armed); rt-p1.bin = target after pass 1"},
  {"g_c_fsbytes",      "(c) fragment shader reads a float4 from setFragmentBytes (index 0)"},
  {"g_c_fsbuf",        "(c) fragment shader reads a float4 from setFragmentBuffer (offset 0, index 0)"},
  {"g_c_fsbuf_off",    "(c) setFragmentBuffer at byte offset 256 (decoy colour at offset 0)"},
  {"g_c_fsmixed",      "(c) two fragment arguments: setFragmentBytes index 0 (float4) + setFragmentBuffer index 1 at offset 256 (32-byte struct: float4, uint, float)"},
  {"g_e_multidraw",    "(e) 4 draws in one encoder; per draw: vertex buffer offset, vertexStart, fragment bytes colour (0/0, 48/0, 0/6, 80/4)"},
  {"g_e_multidraw_idx","(e) 4 indexed draws in one encoder; per draw: indexBufferOffset, baseVertex (negative too), vertex buffer offset, fragment bytes"},
  {"g_e_fsbuf_offs",   "(e) one setFragmentBuffer, then setFragmentBufferOffset 0 / 256 / 512 between three draws (per-draw uniform stream)"},
  {"g_k_tex",          "E1: compute kernel with one SRV (read int coords lod 0 and lod 2, sample nearest, sample level(1), gather) + one write-only and one read_write texture"},
  {"g_k_imgatom",      "E1: compute image atomics (r32Uint texture, atomic_fetch_add / atomic_fetch_max with result); needs Metal 3.1"},
  {"g_k_cfloop",       "E3: compute if-with-store inside loops (nest 2, 3), break in a nested if, else arm with read-modify-write, nested loops, barrier inside a uniform loop"},
  {"g_k_sqrt",         "E6: sqrt over an edge table (0, -0, inf, NaN, -1, denormal, FLT_MAX, ...) with fast math off (sqrt, precise::sqrt, fast::sqrt, x*rsqrt(x)) and fast math on (sqrt, fast::sqrt)"},
  {"g_k_round",        "E7: floor / ceil / trunc / round / rint / fract over an edge table (+-0, +-0.5, +-1.5, +-2^23, +-2^24, inf, NaN, ...), fast math off"},
  {"g_k_atomret",      "E12: atomics with a result and colliding lanes (device add on one address, on 4 addresses, max, or, exchange, divergent add, threadgroup add), 2 threadgroups of 64"},
  {"g_k_unalign",      "E14: loads below the element alignment (packed_uchar4 / packed_uchar2 at odd byte offsets, and a misaligned uint / ushort pointer cast)"},
  {"g_v_mesh",         "E4: vertex fetch float3 + float3 + float2 (buffer 0) and float2, half2, uchar2n, uchar4 -> uint4, float4 (buffer 1); 7 varyings of 1..4 components (20 components)"},
  {"g_v_cflow",        "E11: vertex shader with if / else-if / loop on an attribute (3 triangles, one path each)"},
  {"g_r_flat",         "E8: flat uint + flat float4 + smooth float4 varyings in one shader (provoking vertex, two triangles)"},
  {"g_r_tex9",         "E9: fragment texture forms: level(), bias(), offset, computed coordinate (uv*2, repeat), two textures in one shader, gradient2d (6 triangles)"},
  {"g_c_discard",      "discard_fragment() when texture alpha < cutoff (cutoff = setFragmentBytes float4 index 0), 2x2 checker alpha 51/204, one quad"},
  {"g_c_discard_vary", "discard_fragment() when an interpolated varying (x+1)/2 < cutoff (fragment bytes), one quad: left half discarded"},
  {"g_v_attr5",        "VARYINGS 1: one buffer stride 52: float3@0 float4@12 float2@28 float3@36 float@48; VS out col(4) uv(2) nrm(3) k(1); FS reads all"},
  {"g_v_attr5_part",   "VARYINGS 2: same VS, FS reads only col.b col.a nrm.x nrm.z (are unread components exported?)"},
  {"g_v_varycnt",      "VARYINGS 3: four draws, VS->FS with 2, 3, 6, 7 float4 varyings"},
  {"g_v_many",         "VARYINGS 10: 16 float4 varyings (68 outputs)"},
  {"g_r_np_mix",       "VARYINGS 5: center_no_perspective float2 + smooth float4 in one table, clip w = 1, 2, 4"},
  {"g_r_cent_mix",     "VARYINGS 6: centroid_perspective float4 + smooth float2 in one table, clip w = 1, 2, 4"},
  {"g_v_fmt_norm",     "VARYINGS 7: UChar4n, UShort2n, Half2, Half4, Short4n, UInt, Int, Half, UInt1010102n, UChar4n_BGRA + float4 position (2 buffers)"},
  {"g_v_attr_bigoff",  "VARYINGS 8: attributes at offsets 0, 0x120, 0x1000 in a 0x1100-byte vertex; then a runtime stride (setVertexBuffer:offset:attributeStride:, MTLBufferLayoutStrideDynamic)"},
  {"g_v_vbuf_two",     "VARYINGS 9: slot 0 stride 16 per vertex, slot 1 stride 32 per instance step rate 2, slot 2 constant step (stride 16, step rate 0); 4 instances"},
  {"g_f_rt_bgra8srgb", "FORMATS s8: BGRA8Unorm_sRGB colour attachment"},
  {"g_f_rt_rg32f", "FORMATS s8: RG32Float colour attachment"},
  {"g_f_rt_r16uint", "FORMATS s8: R16Uint colour attachment (uint4 fragment output)"},
  {"g_f_tex_bgra8srgb", "FORMATS s8: BGRA8Unorm_sRGB sampled"},
  {"g_f_tex_r16f", "FORMATS s8: R16Float sampled"},
  {"g_f_tex_r32f", "FORMATS s8: R32Float sampled"},
  {"g_f_tex_rg16f", "FORMATS s8: RG16Float sampled"},
  {"g_f_tex_rg32f", "FORMATS s8: RG32Float sampled"},
  {"g_f_tex_r32uint", "FORMATS s8: R32Uint sampled (texture2d<uint>)"},
  {"g_f_tex_r16uint", "FORMATS s8: R16Uint sampled"},
  {"g_f_tex_bc2", "FORMATS s8: BC2_RGBA sampled"},
  {"g_f_tex_bc1srgb", "FORMATS s8: BC1_RGBA_sRGB sampled"},
  {"g_f_tex_bc3srgb", "FORMATS s8: BC3_RGBA_sRGB sampled"},
  {"g_f_tex_bc7srgb", "FORMATS s8: BC7_RGBAUnorm_sRGB sampled (mode 6 blocks)"},
  {"g_f_tex_bc4snorm", "FORMATS s8: BC4_RSnorm sampled"},
  {"g_f_tex_bc5snorm", "FORMATS s8: BC5_RGSnorm sampled"},
  {"g_f_tex_bc6hsf", "FORMATS s8: BC6H_RGBFloat (signed) sampled"},
  {"g_f_tex_bc1_mips", "FORMATS s8: BC1_RGBA 16x16, 5 mip levels, level(l) per triangle"},
  {"g_f_tex_bc7_mips", "FORMATS s8: BC7_RGBAUnorm 16x16, 5 mip levels, level(l) per triangle"},
  {"g_e_2pso_tex",     "MULTIDRAW part 3: two render pipelines in one encoder, each sampling its own texture (A: texture(0)=texA, B: texture(1)=texB), draws A, B, A"},
};
#define NCASES (sizeof kCases / sizeof kCases[0])

static id<MTLRenderPipelineState> mkpso(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *vs, NSString *fs) {
  MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = [lib newFunctionWithName:vs]; pd.fragmentFunction = [lib newFunctionWithName:fs];
  pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
  NSError *err = nil;
  id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
  if (!p) SCN(@"PIPELINE FAILED %@/%@: %@", vs, fs, err); else archive_add(dev, pd);
  return p;
}
static MTLRenderPassDescriptor *rpass(id<MTLTexture> t, MTLLoadAction la) {
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = la; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  rp.colorAttachments[0].clearColor = MTLClearColorMake(CLR[0] / 255.0, CLR[1] / 255.0, CLR[2] / 255.0, 1.0);
  return rp;
}

// ===================================================== compiler-evidence cases (COMPILER-COVERAGE.md E1..E14) =====================================
// g_k_*: compute kernels (outputs in buffers / textures, checked on the CPU), g_v_* / g_r_* / g_e_2pso_tex: render cases. Each case archives its pipelines (pipelines.metallib).
static int gN, gBad, gGN, gGBad;
static void grp_begin(void) { gGN = 0; gGBad = 0; }
#define EL(ok, ...) do { gGN++; if (!(ok)) { gGBad++; if (gGBad <= 6) SCN(@"  mismatch: %@", [NSString stringWithFormat:__VA_ARGS__]); } } while (0)
static void grp_end(NSString *what) { gN++; if (gGBad) gBad++; SCN(@"CHECK %@ %d/%d elements %@", what, gGN - gGBad, gGN, gGBad ? @"FAIL" : @"PASS"); }
#define INFO(...) SCN(@"INFO %@", [NSString stringWithFormat:__VA_ARGS__])
static int ck_done(void) { SCN(@"CHECKS %d failed of %d", gBad, gN); return gBad; }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static int64_t ordf(float f) { int32_t i; memcpy(&i, &f, 4); return i < 0 ? (int64_t)0x80000000LL - (int64_t)i : (int64_t)i; }
static int64_t ulpd(float a, float b) { int64_t d = ordf(a) - ordf(b); return d < 0 ? -d : d; }
static int cmpu(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }
// the values (gathered with stride) form exactly base, base+1, ..., base+n-1 in some order
static BOOL is_perm(const uint32_t *v, int stride, int n, uint32_t base) {
  uint32_t *t = malloc(n * 4); for (int i = 0; i < n; i++) t[i] = v[i * stride];
  qsort(t, n, 4, cmpu); BOOL ok = YES; for (int i = 0; i < n; i++) if (t[i] != base + i) ok = NO; free(t); return ok;
}
static uint32_t lcg(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s; }

static id<MTLLibrary> mklib(id<MTLDevice> dev, NSString *src, BOOL fast, BOOL v31) {
  MTLCompileOptions *o = [MTLCompileOptions new];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  o.fastMathEnabled = fast;
#pragma clang diagnostic pop
#if defined(__MAC_14_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
  if (v31) o.languageVersion = MTLLanguageVersion3_1;
#endif
  NSError *err = nil;
  id<MTLLibrary> l = [dev newLibraryWithSource:[@"#include <metal_stdlib>\nusing namespace metal;\n" stringByAppendingString:src] options:o error:&err];
  if (!l) SCN(@"LIBRARY FAILED: %@", err);
  return l;
}
static id<MTLComputePipelineState> mkcomp(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
  MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
  d.computeFunction = [lib newFunctionWithName:fn];
  NSError *err = nil;
  id<MTLComputePipelineState> p = [dev newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:nil error:&err];
  if (!p) SCN(@"COMPUTE PIPELINE FAILED %@: %@", fn, err); else { SCN(@"pso %@: maxThreads=%lu simdWidth=%lu", fn, (unsigned long)p.maxTotalThreadsPerThreadgroup, (unsigned long)p.threadExecutionWidth); archive_add_c(dev, d); }
  return p;
}
static id<MTLBuffer> mkbuf(id<MTLDevice> dev, NSString *name, const void *init, size_t len) {
  id<MTLBuffer> b = [dev newBufferWithLength:len options:MTLResourceStorageModeShared];
  if (init) memcpy(b.contents, init, len); else memset(b.contents, 0, len);
  describe_buf(name, b); return b;
}
static void fill_edge(float *v, int n, const float *e, int ne, float span) {
  for (int i = 0; i < ne && i < n; i++) v[i] = e[i];
  uint32_t s = 12345u; for (int i = ne; i < n; i++) v[i] = (float)(lcg(&s) >> 8) / 16777216.0f * span;
}
// run one compute dispatch of a case: one command buffer, one encoder
static int dispatch1(id<MTLCommandQueue> q, id<MTLComputePipelineState> p, NSArray<id<MTLBuffer>> *bufs, NSArray<id<MTLTexture>> *texs, MTLSize groups, MTLSize tg, const char *label) {
  id<MTLCommandBuffer> cb = [q commandBuffer];
  id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
  [e setComputePipelineState:p];
  for (NSUInteger i = 0; i < bufs.count; i++) [e setBuffer:bufs[i] offset:0 atIndex:i];
  for (NSUInteger i = 0; i < texs.count; i++) [e setTexture:texs[i] atIndex:i];
  [e dispatchThreadgroups:groups threadsPerThreadgroup:tg]; [e endEncoding];
  return commit_wait(cb, label);
}

// ---- E1 texture: pixel data of the source texture (5 mip levels, 16x16 .. 1x1) ----
static void texel_src(int lvl, int x, int y, uint8_t c[4]) {
  switch (lvl) {
    case 0: c[0] = x * 16 + y; c[1] = y * 16 + x; c[2] = (x ^ y) * 17; c[3] = 255; break;
    case 1: c[0] = x * 32 + y; c[1] = y * 32 + x; c[2] = 100 + x; c[3] = 255; break;
    case 2: c[0] = x * 64 + y; c[1] = y * 64 + x; c[2] = 50; c[3] = 255; break;
    case 3: c[0] = x * 100; c[1] = y * 100; c[2] = 9; c[3] = 255; break;
    default: c[0] = 7; c[1] = 8; c[2] = 9; c[3] = 255; break;
  }
}
static uint32_t pack4(const uint8_t c[4]) { return c[0] | (c[1] << 8) | (c[2] << 16) | ((uint32_t)c[3] << 24); }

static NSString *kSrcK = MSL(
  kernel void k_tex(device uint *o [[buffer(0)]], texture2d<float> s [[texture(0)]], texture2d<float, access::write> wr [[texture(1)]],
                    texture2d<float, access::read_write> rw [[texture(2)]], uint2 g [[thread_position_in_grid]]) {
    constexpr sampler nn(coord::normalized, filter::nearest, mip_filter::nearest, address::clamp_to_edge);
    uint i = g.y * 16u + g.x; float2 uv = (float2(g) + 0.5f) / 16.0f;
    float4 a = s.read(g);
    float4 b = s.sample(nn, uv);
    float4 c = s.sample(nn, uv, level(1.0f));
    float4 d = s.read(g >> 2, 2u);
    float4 gt = s.gather(nn, float2(g + 1u) / 16.0f);
    o[i] = pack_float_to_unorm4x8(a); o[256u + i] = pack_float_to_unorm4x8(b); o[512u + i] = pack_float_to_unorm4x8(c);
    o[768u + i] = pack_float_to_unorm4x8(d); o[1024u + i] = pack_float_to_unorm4x8(gt);
    wr.write(float4(a.b, a.g, a.r, 1.0f), g);
    float4 r = rw.read(g);
    rw.write(float4(r.g, r.b, r.r, a.r), g);
  }
  kernel void k_ia(texture2d<uint, access::read_write> t [[texture(0)]], device uint *o [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
    uint4 old = t.atomic_fetch_add(uint2(tid & 3u, 0u), tid + 1u);
    uint4 om = t.atomic_fetch_max(uint2(4u, 0u), tid);
    o[tid] = old.x; o[64u + tid] = om.x;
  }
  kernel void k_cf(device const uint *in [[buffer(0)]], device uint *o [[buffer(1)]], uint t [[thread_position_in_grid]]) {
    uint n = (in[t] & 7u) + 2u; uint x = in[t + 64u]; uint s = 0u;
    for (uint i = 0u; i < n; i++) { if (((x >> i) & 1u) != 0u) { o[256u + t * 16u + i] = i * 3u + 1u; s += i; } }
    o[t * 4u] = s;
    uint c = 0u;
    for (uint i = 0u; i < 12u; i++) {
      if (((x >> i) & 1u) != 0u) { if (i + (t & 3u) > n + 3u) break; o[1280u + t * 16u + i] = 100u + i; c++; }
      else { o[1280u + t * 16u + 12u + (i & 3u)] += 1u; }
    }
    o[t * 4u + 1u] = c;
    threadgroup uint sh[64];
    for (uint r = 0u; r < 3u; r++) { sh[t & 63u] = t + r; threadgroup_barrier(mem_flags::mem_threadgroup); o[t * 4u + 2u] += sh[(t + 1u) & 63u]; threadgroup_barrier(mem_flags::mem_threadgroup); }
    for (uint i = 0u; i < 3u; i++) for (uint j = 0u; j < n; j++) if (((i + j + x) & 3u) == 0u) o[2304u + t * 16u + ((i * 5u + j) & 15u)] += i + j + 1u;
  }
  kernel void k_sq_nf(device const float *in [[buffer(0)]], device float *o [[buffer(1)]], uint t [[thread_position_in_grid]]) {
    float x = in[t]; device float *p = o + t * 4u;
    p[0] = sqrt(x); p[1] = precise::sqrt(x); p[2] = fast::sqrt(x); p[3] = (x == 0.0f) ? x : x * rsqrt(x);
  }
  kernel void k_sq_f(device const float *in [[buffer(0)]], device float *o [[buffer(1)]], uint t [[thread_position_in_grid]]) {
    float x = in[t]; device float *p = o + t * 4u;
    p[0] = sqrt(x); p[1] = fast::sqrt(x); p[2] = x * rsqrt(x); p[3] = rsqrt(x);
  }
  kernel void k_rnd(device const float *in [[buffer(0)]], device float *o [[buffer(1)]], uint t [[thread_position_in_grid]]) {
    float x = in[t]; device float *p = o + t * 8u;
    p[0] = floor(x); p[1] = ceil(x); p[2] = trunc(x); p[3] = round(x); p[4] = rint(x); p[5] = fract(x);
  }
  kernel void k_at(device atomic_uint *a [[buffer(0)]], device uint *o [[buffer(1)]], uint t [[thread_position_in_grid]], uint l [[thread_position_in_threadgroup]]) {
    threadgroup atomic_uint sh[4];
    if (l < 4u) atomic_store_explicit(&sh[l], 0u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    o[t * 8u + 0u] = atomic_fetch_add_explicit(&a[0], 1u, memory_order_relaxed);
    o[t * 8u + 1u] = atomic_fetch_add_explicit(&a[1u + (t & 3u)], 1u, memory_order_relaxed);
    o[t * 8u + 2u] = atomic_fetch_max_explicit(&a[8], t, memory_order_relaxed);
    o[t * 8u + 3u] = atomic_fetch_or_explicit(&a[9], 1u << (t & 31u), memory_order_relaxed);
    o[t * 8u + 4u] = atomic_fetch_add_explicit(&sh[0], 1u, memory_order_relaxed);
    o[t * 8u + 5u] = atomic_fetch_add_explicit(&a[16u + t], t, memory_order_relaxed);
    o[t * 8u + 6u] = atomic_exchange_explicit(&a[10], t + 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&a[11], 2u, memory_order_relaxed);
    if ((t & 1u) == 0u) o[t * 8u + 7u] = atomic_fetch_add_explicit(&a[12], 1u, memory_order_relaxed);
  }
  kernel void k_ua(device const uchar *in [[buffer(0)]], device uint *o [[buffer(1)]], uint t [[thread_position_in_grid]]) {
    uint off = t * 7u + 1u; device uint *p = o + t * 8u;
    p[0] = as_type<uint>(uchar4(*(device const packed_uchar4 *)(in + off)));
    p[1] = (uint)as_type<ushort>(uchar2(*(device const packed_uchar2 *)(in + off)));
    p[6] = as_type<uint>(uchar4(*(device const packed_uchar4 *)(in + off + 3u)));
    p[7] = (uint)in[off];
  }
  kernel void k_ub(device const uchar *in [[buffer(0)]], device uint *o [[buffer(1)]], uint t [[thread_position_in_grid]]) {
    uint off = t * 7u + 1u; device uint *p = o + t * 8u;
    p[2] = *(device const uint *)(in + off);
    p[3] = (uint)(*(device const ushort *)(in + off));
    uint2 v2 = uint2(*(device const packed_uint2 *)(in + off)); p[4] = v2.x; p[5] = v2.y;
  }
);

static int run_kcase(id<MTLDevice> dev, const char *name) {
  int rc = 0;
  id<MTLCommandQueue> q = [dev newCommandQueue];
  if (!strcmp(name, "g_k_tex")) {
    id<MTLLibrary> lib = mklib(dev, kSrcK, NO, NO); if (!lib) return 3;
    id<MTLComputePipelineState> p = mkcomp(dev, lib, @"k_tex"); if (!p) return 4;
    archive_save();
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
    td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> src = [dev newTextureWithDescriptor:td];
    for (int l = 0; l < 5; l++) {
      int w = 16 >> l; uint8_t buf[16 * 16 * 4];
      for (int y = 0; y < w; y++) for (int x = 0; x < w; x++) texel_src(l, x, y, buf + (y * w + x) * 4);
      [src replaceRegion:MTLRegionMake2D(0, 0, w, w) mipmapLevel:l withBytes:buf bytesPerRow:w * 4];
    }
    MTLTextureDescriptor *tw = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
    tw.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; tw.storageMode = MTLStorageModeShared;
    id<MTLTexture> wr = [dev newTextureWithDescriptor:tw], rw = [dev newTextureWithDescriptor:tw];
    uint8_t init[16 * 16 * 4]; for (int i = 0; i < 256; i++) { init[i * 4] = 10; init[i * 4 + 1] = 20; init[i * 4 + 2] = 30; init[i * 4 + 3] = 255; }
    [rw replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:init bytesPerRow:64];
    memset(init, 0, sizeof init); [wr replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:init bytesPerRow:64];
    describe_tex(@"src", src); describe_tex(@"wr", wr); describe_tex(@"rw", rw);
    id<MTLBuffer> o = mkbuf(dev, @"out", NULL, 1280 * 4);
    if ((rc = dispatch1(q, p, @[o], @[src, wr, rw], MTLSizeMake(2, 2, 1), MTLSizeMake(8, 8, 1), "arm-commit"))) return rc;
    const uint32_t *r = o.contents; uint8_t c[4];
    const char *nm[5] = {"read(g) lod0", "sample nearest", "sample level(1)", "read(g>>2, lod 2)", "gather red"};
    for (int k = 0; k < 5; k++) {
      grp_begin();
      for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) {
        uint32_t want;
        if (k == 0 || k == 1) { texel_src(0, x, y, c); want = pack4(c); }
        else if (k == 2) { texel_src(1, x >> 1, y >> 1, c); want = pack4(c); }
        else if (k == 3) { texel_src(2, x >> 2, y >> 2, c); want = pack4(c); }
        else {   // gather component 0 over (x0,y1) (x1,y1) (x1,y0) (x0,y0), clamped at the edge
          int x1 = x + 1 > 15 ? 15 : x + 1, y1 = y + 1 > 15 ? 15 : y + 1; uint8_t t[4][4];
          texel_src(0, x, y1, t[0]); texel_src(0, x1, y1, t[1]); texel_src(0, x1, y, t[2]); texel_src(0, x, y, t[3]);
          uint8_t gg[4] = {t[0][0], t[1][0], t[2][0], t[3][0]}; want = pack4(gg);
        }
        uint32_t got = r[k * 256 + y * 16 + x]; EL(got == want, @"%s (%d,%d) got %08x want %08x", nm[k], x, y, got, want);
      }
      grp_end([NSString stringWithUTF8String:nm[k]]);
    }
    NSData *wi = save_tex(@"wr", wr), *ri = save_tex(@"rw", rw); const uint8_t *wp = wi.bytes, *rp = ri.bytes;
    grp_begin();
    for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) {
      texel_src(0, x, y, c); const uint8_t *a = wp + (y * 16 + x) * 4; EL(a[0] == c[2] && a[1] == c[1] && a[2] == c[0] && a[3] == 255, @"write (%d,%d) %02x%02x%02x%02x", x, y, a[0], a[1], a[2], a[3]);
    }
    grp_end(@"image write (b,g,r,1)");
    grp_begin();
    for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) {
      texel_src(0, x, y, c); const uint8_t *a = rp + (y * 16 + x) * 4; EL(a[0] == 20 && a[1] == 30 && a[2] == 10 && a[3] == c[0], @"rw (%d,%d) %02x%02x%02x%02x", x, y, a[0], a[1], a[2], a[3]);
    }
    grp_end(@"image read_write (g,b,r of old; a = src r)");
    return ck_done() ? 10 : 0;
  }
  if (!strcmp(name, "g_k_imgatom")) {
    id<MTLLibrary> lib = mklib(dev, kSrcK, NO, YES); if (!lib) return 3;
    id<MTLComputePipelineState> p = mkcomp(dev, lib, @"k_ia"); if (!p) return 4;
    archive_save();
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:8 height:1 mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [dev newTextureWithDescriptor:td]; describe_tex(@"atomtex", t);
    uint32_t z[8] = {0}; [t replaceRegion:MTLRegionMake2D(0, 0, 8, 1) mipmapLevel:0 withBytes:z bytesPerRow:32];
    id<MTLBuffer> o = mkbuf(dev, @"out", NULL, 128 * 4);
    if ((rc = dispatch1(q, p, @[o], @[t], MTLSizeMake(1, 1, 1), MTLSizeMake(64, 1, 1), "arm-commit"))) return rc;
    uint32_t f[8]; [t getBytes:f bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 1) mipmapLevel:0];
    const uint32_t *r = o.contents;
    grp_begin();
    for (int j = 0; j < 4; j++) { uint32_t want = 0; for (int tt = j; tt < 64; tt += 4) want += tt + 1; EL(f[j] == want, @"texel %d got %u want %u", j, f[j], want); }
    EL(f[4] == 63, @"max texel got %u want 63", f[4]); grp_end(@"atomic texel finals (add per column, max)");
    grp_begin();
    for (int j = 0; j < 4; j++) { int zeros = 0; for (int tt = j; tt < 64; tt += 4) zeros += (r[tt] == 0); EL(zeros == 1, @"column %d: %d lanes returned 0", j, zeros); }
    for (int tt = 0; tt < 64; tt++) EL(r[64 + tt] <= 63, @"max return %u", r[64 + tt]);
    grp_end(@"atomic results (one first-lane zero per address, max return <= 63)");
    return ck_done() ? 10 : 0;
  }
  if (!strcmp(name, "g_k_cfloop")) {
    id<MTLLibrary> lib = mklib(dev, kSrcK, NO, NO); if (!lib) return 3;
    id<MTLComputePipelineState> p = mkcomp(dev, lib, @"k_cf"); if (!p) return 4;
    archive_save();
    uint32_t in[128], s = 777u; for (int i = 0; i < 128; i++) in[i] = lcg(&s) >> 8;
    id<MTLBuffer> bi = mkbuf(dev, @"in", in, sizeof in), bo = mkbuf(dev, @"out", NULL, 4096 * 4);
    if ((rc = dispatch1(q, p, @[bi, bo], @[], MTLSizeMake(1, 1, 1), MTLSizeMake(64, 1, 1), "arm-commit"))) return rc;
    uint32_t *want = calloc(4096, 4); const uint32_t *got = bo.contents;
    for (uint32_t t = 0; t < 64; t++) {
      uint32_t n = (in[t] & 7u) + 2u, x = in[t + 64], sum = 0, c = 0;
      for (uint32_t i = 0; i < n; i++) if ((x >> i) & 1u) { want[256 + t * 16 + i] = i * 3 + 1; sum += i; }
      want[t * 4] = sum;
      for (uint32_t i = 0; i < 12; i++) {
        if ((x >> i) & 1u) { if (i + (t & 3u) > n + 3u) break; want[1280 + t * 16 + i] = 100 + i; c++; }
        else want[1280 + t * 16 + 12 + (i & 3u)] += 1;
      }
      want[t * 4 + 1] = c;
      for (uint32_t r = 0; r < 3; r++) want[t * 4 + 2] += ((t + 1) & 63u) + r;
      for (uint32_t i = 0; i < 3; i++) for (uint32_t j = 0; j < n; j++) if (((i + j + x) & 3u) == 0) want[2304 + t * 16 + ((i * 5 + j) & 15u)] += i + j + 1;
    }
    struct { const char *n; int lo, hi; } rg[] = {{"if with store in loop arm, nest 2", 256, 1280}, {"break in nested if, store after it, else-arm read-modify-write (nest 3)", 1280, 2304}, {"nested loops with if + read-modify-write", 2304, 3328}};
    grp_begin(); for (int i = 0; i < 256; i++) EL(got[i] == want[i], @"o[%d] got %u want %u", i, got[i], want[i]); grp_end(@"per-thread results (loop sum, break count, barrier-in-loop sum)");
    for (int k = 0; k < 3; k++) { grp_begin(); for (int i = rg[k].lo; i < rg[k].hi; i++) EL(got[i] == want[i], @"o[%d] got %u want %u", i, got[i], want[i]); grp_end([NSString stringWithUTF8String:rg[k].n]); }
    free(want);
    return ck_done() ? 10 : 0;
  }
  if (!strcmp(name, "g_k_sqrt") || !strcmp(name, "g_k_round")) {
    BOOL sq = !strcmp(name, "g_k_sqrt");
    float in[64];
    if (sq) {
      const float e[] = {0.0f, -0.0f, 1.0f, 2.0f, 4.0f, 0.25f, 9.0f, 1e-30f, 1.17549435e-38f, 3.4028235e38f, INFINITY, NAN, -1.0f, 16777216.0f, 1.5f, 3.0f, 5.0f, 7.0f, 10.0f, 100.0f, 1e10f, 1e-40f, -INFINITY, 1e-20f, 1e20f};
      fill_edge(in, 64, e, sizeof e / sizeof e[0], 1000.0f);
    } else {
      const float e[] = {0.0f, -0.0f, 0.25f, -0.25f, 0.5f, -0.5f, 0.75f, -0.75f, 1.0f, -1.0f, 1.5f, -1.5f, 2.5f, -2.5f, 3.5f, -3.5f, 8388608.0f, -8388608.0f, 8388607.5f, -8388607.5f,
        8388609.0f, 16777216.0f, -16777216.0f, 1e10f, -1e10f, INFINITY, -INFINITY, NAN, 0.49999997f, -0.49999997f, 1.0000001f, 0.99999994f, 1e-30f, -1e-30f, 1e-40f, -1e-40f, 3.4028235e38f};
      fill_edge(in, 64, e, sizeof e / sizeof e[0], 2000.0f);
      for (int i = 37; i < 64; i++) if (i & 1) in[i] -= 1000.0f;
    }
    id<MTLBuffer> bi = mkbuf(dev, @"in", in, sizeof in);
    if (sq) {
      id<MTLLibrary> lnf = mklib(dev, kSrcK, NO, NO), lf = mklib(dev, kSrcK, YES, NO); if (!lnf || !lf) return 3;
      id<MTLComputePipelineState> pn = mkcomp(dev, lnf, @"k_sq_nf"), pf = mkcomp(dev, lf, @"k_sq_f"); if (!pn || !pf) return 4;
      archive_save();
      id<MTLBuffer> on = mkbuf(dev, @"out_nofast", NULL, 256 * 4), of = mkbuf(dev, @"out_fast", NULL, 256 * 4);
      if ((rc = dispatch1(q, pn, @[bi, on], @[], MTLSizeMake(1, 1, 1), MTLSizeMake(64, 1, 1), "arm-commit-nofast"))) return rc;
      if ((rc = dispatch1(q, pf, @[bi, of], @[], MTLSizeMake(1, 1, 1), MTLSizeMake(64, 1, 1), "arm-commit-fast"))) return rc;
      const float *gn = on.contents, *gf = of.contents;
      const char *fn[4] = {"sqrt", "precise::sqrt", "fast::sqrt", "x==0?x:x*rsqrt(x)"};
      for (int k = 0; k < 2; k++) {
        grp_begin();
        for (int i = 0; i < 64; i++) {
          float x = in[i], g = gn[i * 4 + k], w = sqrtf(x); BOOL den = x != 0.0f && fabsf(x) < 1.17549435e-38f;
          if (den) { INFO(@"%s denormal x=%g got %g (bits %08x)", fn[k], x, g, f2u(g)); continue; }
          if (isnan(w)) EL(isnan(g), @"%s(%g) got %g want NaN", fn[k], x, g); else EL(ulpd(g, w) <= 1, @"%s(%g) got %g want %g (%lld ulp)", fn[k], x, g, w, (long long)ulpd(g, w));
        }
        grp_end([NSString stringWithFormat:@"%s fast math off, <= 1 ulp, specials exact", fn[k]]);
      }
      grp_begin();
      for (int i = 0; i < 64; i++) { float x = in[i], g = gn[i * 4 + 3]; if (!(x >= 1.17549435e-38f && x < INFINITY)) { INFO(@"%s special x=%g got %g (bits %08x)", fn[3], x, g, f2u(g)); continue; } EL(ulpd(g, sqrtf(x)) <= 2, @"%s(%g) got %g want %g", fn[3], x, g, sqrtf(x)); }
      grp_end(@"x*rsqrt(x) normals, <= 2 ulp");
      for (int i = 0; i < 64; i++) { float x = in[i]; if (isnan(x) || x < 0 || x == 0 || isinf(x) || fabsf(x) < 1.17549435e-38f) INFO(@"special x=%g: nofast sqrt %g precise %g fast:: %g | fastmath sqrt %g fast:: %g x*rsqrt %g rsqrt %g", x, gn[i * 4], gn[i * 4 + 1], gn[i * 4 + 2], gf[i * 4], gf[i * 4 + 1], gf[i * 4 + 2], gf[i * 4 + 3]); }
      int64_t mx = 0; for (int i = 0; i < 64; i++) { float x = in[i]; if (x >= 1.17549435e-38f && x < INFINITY) { int64_t u = ulpd(gf[i * 4], sqrtf(x)); if (u > mx) mx = u; } }
      INFO(@"fast math on: sqrt max error over normal inputs = %lld ulp", (long long)mx);
      return ck_done() ? 10 : 0;
    }
    id<MTLLibrary> lib = mklib(dev, kSrcK, NO, NO); if (!lib) return 3;
    id<MTLComputePipelineState> p = mkcomp(dev, lib, @"k_rnd"); if (!p) return 4;
    archive_save();
    id<MTLBuffer> bo = mkbuf(dev, @"out", NULL, 512 * 4);
    if ((rc = dispatch1(q, p, @[bi, bo], @[], MTLSizeMake(1, 1, 1), MTLSizeMake(64, 1, 1), "arm-commit"))) return rc;
    const float *g = bo.contents; const char *fn[6] = {"floor", "ceil", "trunc", "round", "rint", "fract"}; int zs = 0;
    for (int k = 0; k < 6; k++) {
      grp_begin();
      for (int i = 0; i < 64; i++) {
        float x = in[i], v = g[i * 8 + k], w;
        switch (k) { case 0: w = floorf(x); break; case 1: w = ceilf(x); break; case 2: w = truncf(x); break; case 3: w = roundf(x); break; case 4: w = rintf(x); break;
          default: w = fminf(x - floorf(x), u2f(0x3f7fffffu)); }
        BOOL den = x != 0.0f && fabsf(x) < 1.17549435e-38f;
        if (den || (k == 5 && (isinf(x) || isnan(x)))) { INFO(@"%s special x=%g got %g (bits %08x) model %g", fn[k], x, v, f2u(v), w); continue; }
        if (isnan(w)) EL(isnan(v), @"%s(%g) got %g want NaN", fn[k], x, v); else { EL(v == w, @"%s(%g) got %g want %g", fn[k], x, v, w); if (v == w && f2u(v) != f2u(w)) zs++; }
      }
      grp_end([NSString stringWithFormat:@"%s over the edge table (value)", fn[k]]);
    }
    INFO(@"sign-of-zero mismatches (value equal, bits differ): %d", zs);
    return ck_done() ? 10 : 0;
  }
  if (!strcmp(name, "g_k_atomret")) {
    id<MTLLibrary> lib = mklib(dev, kSrcK, NO, NO); if (!lib) return 3;
    id<MTLComputePipelineState> p = mkcomp(dev, lib, @"k_at"); if (!p) return 4;
    archive_save();
    id<MTLBuffer> ba = mkbuf(dev, @"atoms", NULL, 1024 * 4), bo = mkbuf(dev, @"out", NULL, 128 * 8 * 4);
    if ((rc = dispatch1(q, p, @[ba, bo], @[], MTLSizeMake(2, 1, 1), MTLSizeMake(64, 1, 1), "arm-commit"))) return rc;
    const uint32_t *a = ba.contents, *o = bo.contents;
    grp_begin();
    EL(a[0] == 128, @"a0 %u", a[0]); EL(is_perm(o + 0, 8, 128, 0), @"a[0] returns not a permutation of 0..127");
    grp_end(@"fetch_add result, 128 lanes on one address");
    grp_begin();
    for (int j = 0; j < 4; j++) { EL(a[1 + j] == 32, @"a%d %u", 1 + j, a[1 + j]); uint32_t v[32]; int n = 0; for (int t = j; t < 128; t += 4) v[n++] = o[t * 8 + 1]; EL(is_perm(v, 1, 32, 0), @"address %d returns not a permutation", j); }
    grp_end(@"fetch_add result, 4 colliding addresses (lane & 3)");
    grp_begin(); EL(a[8] == 127, @"max final %u", a[8]); for (int t = 0; t < 128; t++) EL(o[t * 8 + 2] <= 127, @"max return %u", o[t * 8 + 2]); grp_end(@"fetch_max result");
    grp_begin(); { int z = 0; for (int t = 0; t < 128; t++) z += (o[t * 8 + 3] == 0); EL(a[9] == 0xffffffffu, @"or final %08x", a[9]); EL(z == 1, @"%d lanes saw 0", z); } grp_end(@"fetch_or result, one lane sees 0");
    grp_begin(); for (int g = 0; g < 2; g++) { uint32_t v[64]; for (int t = 0; t < 64; t++) v[t] = o[(g * 64 + t) * 8 + 4]; EL(is_perm(v, 1, 64, 0), @"group %d shared results not a permutation", g); } grp_end(@"threadgroup fetch_add result (per group)");
    grp_begin(); for (int t = 0; t < 128; t++) { EL(o[t * 8 + 5] == 0, @"distinct t=%d ret %u", t, o[t * 8 + 5]); EL(a[16 + t] == (uint32_t)t, @"a[%d]=%u", 16 + t, a[16 + t]); } grp_end(@"fetch_add result, distinct addresses");
    grp_begin(); { uint32_t v[129]; for (int t = 0; t < 128; t++) v[t] = o[t * 8 + 6]; v[128] = a[10]; EL(is_perm(v, 1, 129, 0), @"exchange chain broken"); } grp_end(@"exchange result chain (returns + final = 0..128)");
    grp_begin(); EL(a[11] == 256, @"a11 %u", a[11]); grp_end(@"fetch_add without a result, colliding");
    grp_begin(); { uint32_t v[64]; int n = 0; for (int t = 0; t < 128; t += 2) v[n++] = o[t * 8 + 7]; EL(a[12] == 64, @"a12 %u", a[12]); EL(is_perm(v, 1, 64, 0), @"divergent returns not a permutation"); } grp_end(@"fetch_add result under divergence (even lanes)");
    return ck_done() ? 10 : 0;
  }
  if (!strcmp(name, "g_k_unalign")) {
    id<MTLLibrary> lib = mklib(dev, kSrcK, NO, NO); if (!lib) return 3;
    id<MTLComputePipelineState> p = mkcomp(dev, lib, @"k_ua"), pu = mkcomp(dev, lib, @"k_ub"); if (!p || !pu) return 4;
    archive_save();
    uint8_t in[1024]; for (int i = 0; i < 1024; i++) in[i] = (uint8_t)(i * 37 + 11);
    id<MTLBuffer> bi = mkbuf(dev, @"in", in, sizeof in), bo = mkbuf(dev, @"out", NULL, 64 * 8 * 4);
    if ((rc = dispatch1(q, p, @[bi, bo], @[], MTLSizeMake(1, 1, 1), MTLSizeMake(64, 1, 1), "arm-commit-defined"))) return rc;
    if ((rc = dispatch1(q, pu, @[bi, bo], @[], MTLSizeMake(1, 1, 1), MTLSizeMake(64, 1, 1), "arm-commit-misaligned-ub"))) return rc;
    const uint32_t *o = bo.contents;
    const char *nm[8] = {"packed_uchar4 as uint", "packed_uchar2 as ushort", "uint* cast (misaligned, UB)", "ushort* cast (misaligned, UB)", "packed_uint2.x (UB alignment)", "packed_uint2.y (UB alignment)", "packed_uchar4 at +3", "byte"};
    for (int k = 0; k < 8; k++) {
      int mis = 0, tot = 0, firstbad = -1; uint32_t gb = 0, wb = 0; grp_begin();
      for (int t = 0; t < 64; t++) {
        uint32_t off = t * 7 + 1, want;
        switch (k) { case 0: case 2: want = in[off] | in[off + 1] << 8 | in[off + 2] << 16 | (uint32_t)in[off + 3] << 24; break;
          case 1: case 3: want = in[off] | in[off + 1] << 8; break;
          case 4: want = in[off] | in[off + 1] << 8 | in[off + 2] << 16 | (uint32_t)in[off + 3] << 24; break;
          case 5: want = in[off + 4] | in[off + 5] << 8 | in[off + 6] << 16 | (uint32_t)in[off + 7] << 24; break;
          case 6: want = in[off + 3] | in[off + 4] << 8 | in[off + 5] << 16 | (uint32_t)in[off + 6] << 24; break;
          default: want = in[off]; }
        uint32_t got = o[t * 8 + k]; tot++; if (got != want) { mis++; if (firstbad < 0) { firstbad = t; gb = got; wb = want; } }
        if (k == 0 || k == 1 || k == 6 || k == 7) EL(got == want, @"%s lane %d off %u got %08x want %08x", nm[k], t, off, got, want);
      }
      if (k == 0 || k == 1 || k == 6 || k == 7) grp_end([NSString stringWithUTF8String:nm[k]]);
      else INFO(@"%s: %d of %d lanes differ from the byte-wise little-endian value%s (first lane %d got %08x want %08x)", nm[k], mis, tot, mis ? "" : " - hardware load handles the misalignment", firstbad, gb, wb);
    }
    return ck_done() ? 10 : 0;
  }
  fprintf(stderr, "unknown compute case %s\n", name); return 1;
}

// ---- render cases ----
static NSString *kSrcR = MSL(
  struct CO { float4 pos [[position]]; float4 c; };
  struct VIn { float2 p [[attribute(0)]]; uint sel [[attribute(1)]]; float4 col [[attribute(2)]]; };
  vertex CO vs_cf(VIn v [[stage_in]]) {
    CO o; float2 p = v.p; float4 c = v.col;
    if (v.sel == 1u) { p = p * 0.5f + float2(0.0f, -0.25f); c = c.bgra; }
    else if (v.sel == 2u) { for (uint i = 0u; i < 3u; i++) { c.g += 0.0625f; } }
    o.pos = float4(p, 0.5f, 1.0f); o.c = c; return o;
  }
  fragment float4 fs_c(CO i [[stage_in]]) { return i.c; }
  struct MIn { float3 pos [[attribute(0)]]; float3 nrm [[attribute(1)]]; float2 uv0 [[attribute(2)]]; float2 uv1 [[attribute(3)]]; half2 uv2 [[attribute(4)]];
               float2 uv3 [[attribute(5)]]; uint4 bi [[attribute(6)]]; float4 bw [[attribute(7)]]; };
  struct MV { float4 pos [[position]]; float v0; float2 v1; float3 v2; float4 v3; float2 v4; float4 v5; float4 v6; };
  vertex MV vs_mesh(MIn v [[stage_in]]) {
    MV o; o.pos = float4(v.pos, 1.0f); o.v0 = v.nrm.x; o.v1 = v.uv0; o.v2 = v.nrm; o.v3 = float4(v.uv1, float2(v.uv2)); o.v4 = v.uv3;
    o.v5 = float4(v.bi) / 10.0f; o.v6 = v.bw; return o;
  }
  fragment float4 fs_mesh2(MV i [[stage_in]]) {
    return float4(i.v2.x + i.v3.z + i.v4.x, i.v2.y * 0.5f + i.v1.y + i.v5.y + i.v6.x, 0.5f * i.v5.w + 0.5f * i.v6.w + i.v3.w + i.v1.x, 1.0f);
  }
  struct FV { float4 pos; float4 sm; float4 fl; uint id; uint pad0; uint pad1; uint pad2; };
  struct FO { float4 pos [[position]]; float4 sm; float4 fl [[flat]]; uint id [[flat]]; };
  vertex FO vs_fl(uint v [[vertex_id]], const device FV *p [[buffer(0)]]) { FO o; o.pos = p[v].pos; o.sm = p[v].sm; o.fl = p[v].fl; o.id = p[v].id; return o; }
  fragment float4 fs_fl(FO i [[stage_in]]) { return float4(float(i.id) / 255.0f, i.fl.y, i.sm.z, 1.0f); }
  struct TO { float4 pos [[position]]; };
  vertex TO vs_t(uint v [[vertex_id]], const device float4 *p [[buffer(0)]]) { TO o; o.pos = p[v]; return o; }
  constexpr sampler nnm(coord::normalized, filter::nearest, mip_filter::nearest, address::clamp_to_edge);
  constexpr sampler rep(coord::normalized, filter::nearest, address::repeat);
  fragment float4 fs_t_lod(TO i [[stage_in]], texture2d<float> t0 [[texture(0)]]) { return t0.sample(nnm, i.pos.xy / 64.0f, level(1.0f)); }
  fragment float4 fs_t_bias(TO i [[stage_in]], texture2d<float> t0 [[texture(0)]]) { return t0.sample(nnm, i.pos.xy / 64.0f, bias(4.0f)); }
  fragment float4 fs_t_off(TO i [[stage_in]], texture2d<float> t0 [[texture(0)]]) { return t0.sample(nnm, i.pos.xy / 64.0f, int2(1, 0)); }
  fragment float4 fs_t_comp(TO i [[stage_in]], texture2d<float> t1 [[texture(1)]]) { return t1.sample(rep, (i.pos.xy / 64.0f) * 2.0f); }
  fragment float4 fs_t_two(TO i [[stage_in]], texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]]) {
    float2 uv = i.pos.xy / 64.0f; float4 a = t0.sample(nnm, uv, level(0.0f)); float4 b = t1.sample(rep, uv); return float4(a.r, b.g, a.b, 1.0f);
  }
  fragment float4 fs_t_grad(TO i [[stage_in]], texture2d<float> t0 [[texture(0)]]) { return t0.sample(nnm, i.pos.xy / 64.0f, gradient2d(float2(0.25f, 0.0f), float2(0.0f, 0.25f))); }
  fragment float4 fs_dc_tex(TO i [[stage_in]], texture2d<float> t [[texture(0)]], constant float4 &cut [[buffer(0)]]) {
    float4 c = t.sample(nnm, i.pos.xy / 64.0f); if (c.a < cut.x) discard_fragment(); return float4(c.rgb, 1.0f);
  }
  struct DV { float4 pos [[position]]; float t; };
  vertex DV vs_dv(uint v [[vertex_id]], const device float4 *p [[buffer(0)]]) { DV o; o.pos = p[v]; o.t = (p[v].x + 1.0f) * 0.5f; return o; }
  fragment float4 fs_dc_vary(DV i [[stage_in]], constant float4 &cut [[buffer(0)]]) { if (i.t < cut.x) discard_fragment(); return float4(0.78431374f, 0.39215687f, 0.19607843f, 1.0f); }
  fragment float4 fs_2a(TO i [[stage_in]], texture2d<float> ta [[texture(0)]]) { return ta.sample(nnm, i.pos.xy / 64.0f); }
  fragment float4 fs_2b(TO i [[stage_in]], texture2d<float> tb [[texture(1)]]) { return tb.sample(nnm, i.pos.xy / 64.0f); }
);

static void tex9_t0(int lvl, int x, int y, uint8_t c[4]) { c[0] = x * 32 + (lvl ? 3 : 0); c[1] = y * 32 + (lvl ? 5 : 0); c[2] = lvl * 40 + 20 + x; c[3] = 255; }
static void tex9_t1(int x, int y, uint8_t c[4]) { c[0] = 255 - x * 60; c[1] = y * 60 + 20; c[2] = x * y * 10 + 7; c[3] = 255; }
// g_e_2pso_tex: two 2x2 textures, texel (x,y) of A and of B
static void tex2_a(int x, int y, uint8_t c[4]) { c[0] = 40 + x * 100; c[1] = 20 + y * 90; c[2] = 10; c[3] = 255; }
static void texd(int x, int y, uint8_t c[4]) { static const uint8_t a[2][2] = {{51, 204}, {204, 51}}; c[0] = 30 + x * 120; c[1] = 60 + y * 100; c[2] = 90; c[3] = a[y][x]; }
static void tex2_b(int x, int y, uint8_t c[4]) { c[0] = 200 - y * 70; c[1] = 15; c[2] = 60 + x * 120; c[3] = 255; }

static id<MTLRenderPipelineState> mkpso_vd(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *vs, NSString *fs, MTLVertexDescriptor *vd) {
  MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = [lib newFunctionWithName:vs]; pd.fragmentFunction = [lib newFunctionWithName:fs]; pd.vertexDescriptor = vd;
  pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
  NSError *err = nil;
  id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
  if (!p) SCN(@"PIPELINE FAILED %@/%@: %@", vs, fs, err); else archive_add(dev, pd);
  return p;
}

static int run_rcase(id<MTLDevice> dev, const char *name) {
  int rc = 0; NSError *err = nil;
  id<MTLCommandQueue> q = [dev newCommandQueue];
  id<MTLLibrary> lib = [dev newLibraryWithSource:[@"#include <metal_stdlib>\nusing namespace metal;\n" stringByAppendingString:kSrcR] options:nil error:&err];
  if (!lib) { SCN(@"LIBRARY FAILED: %@", err); return 3; }
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
  id<MTLTexture> color = [dev newTextureWithDescriptor:td]; if (!color) { SCN(@"target alloc failed"); return 6; }
  describe_tex(@"color0", color);
  id<MTLCommandBuffer> cb = [q commandBuffer];
  id<MTLRenderCommandEncoder> e = nil; Ex ex[16]; int nex = 0;
  if (!strcmp(name, "g_v_cflow")) {
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatUInt; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
    vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 16; vd.attributes[2].bufferIndex = 0;
    vd.layouts[0].stride = 32;
    id<MTLRenderPipelineState> p = mkpso_vd(dev, lib, @"vs_cf", @"fs_c", vd); if (!p) return 4; archive_save();
    typedef struct { float p[2]; uint32_t sel, pad; float col[4]; } CV;
    CV v[9]; float cxs[3] = {-0.6f, 0.0f, 0.6f}, cy = 0.4f, s = 0.3f;
    for (int k = 0; k < 3; k++) {
      float px[3][2] = {{cxs[k] - s, cy - s}, {cxs[k] + s, cy - s}, {cxs[k], cy + s}};
      for (int i = 0; i < 3; i++) { CV c = {{px[i][0], px[i][1]}, (uint32_t)k, 0, {0.25f, 0.5f, 0.75f, 1.0f}}; v[k * 3 + i] = c; }
    }
    id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof v options:MTLResourceStorageModeShared]; describe_buf(@"vertex", vb);
    e = [cb renderCommandEncoderWithDescriptor:rpass(color, MTLLoadActionClear)];
    [e setRenderPipelineState:p]; [e setVertexBuffer:vb offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:9]; [e endEncoding];
    SCN(@"DRAW 9 vertices: sel 0 (plain), sel 1 (if: shrink + swizzle), sel 2 (else-if with a 3-trip loop: g += 3/16)");
    if ((rc = commit_wait(cb, "arm-commit"))) return rc;
    NSData *img = save_tex(@"color0", color);
    int want[3][4] = {{64, 128, 191, 255}, {191, 128, 64, 255}, {64, 175, 191, 255}};
    for (int k = 0; k < 3; k++) {
      float gx = cxs[k], gy = cy - s / 3.0f; if (k == 1) { gx = gx * 0.5f; gy = gy * 0.5f - 0.25f; }
      Ex x = {0, 0, {want[k][0], want[k][1], want[k][2], 255}, k == 0 ? "sel0 plain" : (k == 1 ? "sel1 if-arm" : "sel2 else-if loop")}; pix(gx, gy, &x.x, &x.y); ex[nex++] = x;
    }
    { int ox, oy; pix(0.0f, 0.3f, &ox, &oy); Ex x = {ox, oy, {CLR[0], CLR[1], CLR[2], 255}, "background where sel1 would sit without the shrink"}; ex[nex++] = x; }
    return check(img, ex, nex) ? 10 : 0;
  }
  if (!strcmp(name, "g_v_mesh")) {
    typedef struct __attribute__((packed)) { float p[3], n[3], uv0[2]; } M0;
    typedef struct __attribute__((packed)) { float uv1[2]; _Float16 uv2[2]; uint8_t uv3[2]; uint8_t pad[2]; uint8_t idx[4]; float w[4]; } M1;
    _Static_assert(sizeof(M0) == 32 && sizeof(M1) == 36, "layout");
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    struct { MTLVertexFormat f; int off, buf; } at[8] = {{MTLVertexFormatFloat3, 0, 0}, {MTLVertexFormatFloat3, 12, 0}, {MTLVertexFormatFloat2, 24, 0}, {MTLVertexFormatFloat2, 0, 1},
      {MTLVertexFormatHalf2, 8, 1}, {MTLVertexFormatUChar2Normalized, 12, 1}, {MTLVertexFormatUChar4, 16, 1}, {MTLVertexFormatFloat4, 20, 1}};
    for (int i = 0; i < 8; i++) { vd.attributes[i].format = at[i].f; vd.attributes[i].offset = at[i].off; vd.attributes[i].bufferIndex = at[i].buf; }
    vd.layouts[0].stride = 32; vd.layouts[1].stride = 36;
    id<MTLRenderPipelineState> p = mkpso_vd(dev, lib, @"vs_mesh", @"fs_mesh2", vd); if (!p) return 4; archive_save();
    float T[3][3] = {{-0.8f, -0.8f, 0.5f}, {0.8f, -0.8f, 0.5f}, {0.0f, 0.8f, 0.5f}};
    M0 a[3]; M1 b[3];
    for (int i = 0; i < 3; i++) {
      M0 m0 = {{T[i][0], T[i][1], T[i][2]}, {0.25f, 0.5f, 0.0f}, {0.125f, 0.0625f}}; a[i] = m0;
      M1 m1 = {{0.25f, 0.5f}, {(_Float16)0.5f, (_Float16)0.25f}, {51, 102}, {0, 0}, {1, 2, 3, 4}, {0.1f, 0.2f, 0.3f, 0.4f}}; b[i] = m1;
    }
    id<MTLBuffer> b0 = [dev newBufferWithBytes:a length:sizeof a options:MTLResourceStorageModeShared], b1 = [dev newBufferWithBytes:b length:sizeof b options:MTLResourceStorageModeShared];
    describe_buf(@"vb0", b0); describe_buf(@"vb1", b1);
    e = [cb renderCommandEncoderWithDescriptor:rpass(color, MTLLoadActionClear)];
    [e setRenderPipelineState:p]; [e setVertexBuffer:b0 offset:0 atIndex:0]; [e setVertexBuffer:b1 offset:0 atIndex:1];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
    SCN(@"DRAW 1 triangle, 8 attributes in 2 buffers, 7 varyings (1+2+3+4+2+4+4 = 20 components)");
    if ((rc = commit_wait(cb, "arm-commit"))) return rc;
    NSData *img = save_tex(@"color0", color);
    float n[3] = {0.25f, 0.5f, 0.0f}, uv0[2] = {0.125f, 0.0625f}, uv2[2] = {0.5f, 0.25f}, uv3[2] = {51 / 255.0f, 102 / 255.0f}, bi[4] = {0.1f, 0.2f, 0.3f, 0.4f}, bw[4] = {0.1f, 0.2f, 0.3f, 0.4f};
    float r = n[0] + uv2[0] + uv3[0], g = n[1] * 0.5f + uv0[1] + bi[1] + bw[0], bl = 0.5f * bi[3] + 0.5f * bw[3] + uv2[1] + uv0[0];
    int cx, cy; pix(0.0f, -0.8f / 3.0f, &cx, &cy);
    Ex x = {cx, cy, {(int)lroundf(r * 255), (int)lroundf(g * 255), (int)lroundf(bl * 255), 255}, "all 8 attributes and 7 varyings combined"}; ex[nex++] = x;
    Ex bgx = {1, 1, {CLR[0], CLR[1], CLR[2], 255}, "background"}; ex[nex++] = bgx;
    return check(img, ex, nex) ? 10 : 0;
  }
  if (!strcmp(name, "g_r_flat")) {
    typedef struct { float pos[4], sm[4], fl[4]; uint32_t id, pad[3]; } FV;
    _Static_assert(sizeof(FV) == 64, "FV");
    id<MTLRenderPipelineState> p = mkpso_vd(dev, lib, @"vs_fl", @"fs_fl", nil); if (!p) return 4; archive_save();
    float P[2][3][2] = {{{-0.9f, -0.9f}, {-0.1f, -0.9f}, {-0.5f, 0.9f}}, {{0.1f, -0.9f}, {0.9f, -0.9f}, {0.5f, 0.9f}}};
    uint32_t ID[2][3] = {{20, 60, 100}, {10, 50, 90}}; float FY[2][3] = {{0.25f, 0.5f, 0.75f}, {0.75f, 0.5f, 0.25f}}; float SZ[3] = {0.0f, 0.5f, 1.0f};
    FV v[6]; memset(v, 0, sizeof v);
    for (int t = 0; t < 2; t++) for (int i = 0; i < 3; i++) {
      FV *f = &v[t * 3 + i]; f->pos[0] = P[t][i][0]; f->pos[1] = P[t][i][1]; f->pos[2] = 0.5f; f->pos[3] = 1.0f;
      f->sm[2] = SZ[i]; f->fl[1] = FY[t][i]; f->id = ID[t][i];
    }
    id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof v options:MTLResourceStorageModeShared]; describe_buf(@"vertex", vb);
    e = [cb renderCommandEncoderWithDescriptor:rpass(color, MTLLoadActionClear)];
    [e setRenderPipelineState:p]; [e setVertexBuffer:vb offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e endEncoding];
    SCN(@"DRAW 2 triangles: flat uint id (20,60,100 / 10,50,90), flat float4 .y, smooth float4 .z (0, .5, 1)");
    if ((rc = commit_wait(cb, "arm-commit"))) return rc;
    NSData *img = save_tex(@"color0", color);
    for (int t = 0; t < 2; t++) {
      float gx = (P[t][0][0] + P[t][1][0] + P[t][2][0]) / 3.0f, gy = (P[t][0][1] + P[t][1][1] + P[t][2][1]) / 3.0f;
      Ex x = {0, 0, {(int)ID[t][0], (int)lroundf(FY[t][0] * 255), 0, 255}, t ? "tri1: flat from the first vertex, smooth .z by barycentrics at the pixel centre" : "tri0: flat from the first vertex, smooth .z by barycentrics at the pixel centre"};
      pix(gx, gy, &x.x, &x.y);
      float X = (x.x + 0.5f) / 32.0f - 1.0f, Y = 1.0f - (x.y + 0.5f) / 32.0f;
      float x0 = P[t][0][0], y0 = P[t][0][1], x1 = P[t][1][0], y1 = P[t][1][1], x2 = P[t][2][0], y2 = P[t][2][1];
      float dd = (y1 - y2) * (x0 - x2) + (x2 - x1) * (y0 - y2), l0 = ((y1 - y2) * (X - x2) + (x2 - x1) * (Y - y2)) / dd, l1 = ((y2 - y0) * (X - x2) + (x0 - x2) * (Y - y2)) / dd, l2 = 1.0f - l0 - l1;
      x.c[2] = (int)lroundf((l0 * SZ[0] + l1 * SZ[1] + l2 * SZ[2]) * 255.0f); ex[nex++] = x;
    }
    return check(img, ex, nex) ? 10 : 0;
  }
  if (!strcmp(name, "g_r_tex9")) {
    const char *fsn[6] = {"fs_t_lod", "fs_t_bias", "fs_t_off", "fs_t_comp", "fs_t_two", "fs_t_grad"};
    id<MTLRenderPipelineState> ps[6]; for (int k = 0; k < 6; k++) { ps[k] = mkpso_vd(dev, lib, @"vs_t", [NSString stringWithUTF8String:fsn[k]], nil); if (!ps[k]) return 4; }
    archive_save();
    MTLTextureDescriptor *d0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:YES]; d0.usage = MTLTextureUsageShaderRead; d0.storageMode = MTLStorageModeShared;
    MTLTextureDescriptor *d1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO]; d1.usage = MTLTextureUsageShaderRead; d1.storageMode = MTLStorageModeShared;
    id<MTLTexture> t0 = [dev newTextureWithDescriptor:d0], t1 = [dev newTextureWithDescriptor:d1]; describe_tex(@"t0", t0); describe_tex(@"t1", t1);
    for (int l = 0; l < 4; l++) { int w = 8 >> l; uint8_t buf[8 * 8 * 4]; for (int y = 0; y < w; y++) for (int x = 0; x < w; x++) tex9_t0(l, x, y, buf + (y * w + x) * 4); [t0 replaceRegion:MTLRegionMake2D(0, 0, w, w) mipmapLevel:l withBytes:buf bytesPerRow:w * 4]; }
    { uint8_t buf[4 * 4 * 4]; for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) tex9_t1(x, y, buf + (y * 4 + x) * 4); [t1 replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:buf bytesPerRow:16]; }
    float V[18][4]; float cc[6][2];
    for (int k = 0; k < 6; k++) {
      int col = k % 3, row = k / 3; float x0 = -1.0f + 2.0f * col / 3.0f, x1 = x0 + 2.0f / 3.0f, y0 = -1.0f + row, y1 = y0 + 1.0f, w = x1 - x0, h = y1 - y0;
      float px[3][2] = {{x0 + 0.1f * w, y0 + 0.1f * h}, {x1 - 0.1f * w, y0 + 0.1f * h}, {(x0 + x1) / 2, y1 - 0.1f * h}};
      for (int i = 0; i < 3; i++) { V[k * 3 + i][0] = px[i][0]; V[k * 3 + i][1] = px[i][1]; V[k * 3 + i][2] = 0.5f; V[k * 3 + i][3] = 1.0f; }
      cc[k][0] = (px[0][0] + px[1][0] + px[2][0]) / 3.0f; cc[k][1] = (px[0][1] + px[1][1] + px[2][1]) / 3.0f;
    }
    id<MTLBuffer> vb = [dev newBufferWithBytes:V length:sizeof V options:MTLResourceStorageModeShared]; describe_buf(@"vertex", vb);
    e = [cb renderCommandEncoderWithDescriptor:rpass(color, MTLLoadActionClear)];
    [e setVertexBuffer:vb offset:0 atIndex:0]; [e setFragmentTexture:t0 atIndex:0]; [e setFragmentTexture:t1 atIndex:1];
    for (int k = 0; k < 6; k++) { [e setRenderPipelineState:ps[k]]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:k * 3 vertexCount:3]; }
    [e endEncoding];
    SCN(@"DRAW 6 triangles, one fragment function each: level(1), bias(4), offset int2(1,0), computed coord uv*2 (repeat, 4x4 texture 1), two textures, gradient2d(.25)");
    if ((rc = commit_wait(cb, "arm-commit"))) return rc;
    NSData *img = save_tex(@"color0", color);
    const char *what[6] = {"sample level(1) (mip 1)", "sample bias(4) (lod -3+4 = mip 1)", "sample offset (1,0) (level 0)", "computed coordinate uv*2, repeat, texture 1", "two textures in one shader (t0.r, t1.g, t0.b)", "gradient2d 0.25 (mip 1)"};
    for (int k = 0; k < 6; k++) {
      Ex x = {0, 0, {0, 0, 0, 255}, what[k]}; pix(cc[k][0], cc[k][1], &x.x, &x.y); int px = x.x, py = x.y;
      int l0x = (int)floorf((px + 0.5f) / 8.0f), l0y = (int)floorf((py + 0.5f) / 8.0f), l1x = (int)floorf((px + 0.5f) / 16.0f), l1y = (int)floorf((py + 0.5f) / 16.0f);
      uint8_t c[4], c2[4];
      if (k == 0 || k == 1 || k == 5) tex9_t0(1, l1x, l1y, c);
      else if (k == 2) { int xx = l0x + 1 > 7 ? 7 : l0x + 1; tex9_t0(0, xx, l0y, c); }
      else if (k == 3) { tex9_t1(l0x & 3, l0y & 3, c); }
      else { tex9_t0(0, l0x, l0y, c); tex9_t1(l1x, l1y, c2); c[1] = c2[1]; }
      x.c[0] = c[0]; x.c[1] = c[1]; x.c[2] = c[2]; ex[nex++] = x;
    }
    return check(img, ex, nex) ? 10 : 0;
  }
  if (!strcmp(name, "g_c_discard") || !strcmp(name, "g_c_discard_vary")) {
    BOOL vary = !strcmp(name, "g_c_discard_vary");
    id<MTLRenderPipelineState> p = mkpso_vd(dev, lib, vary ? @"vs_dv" : @"vs_t", vary ? @"fs_dc_vary" : @"fs_dc_tex", nil); if (!p) return 4; archive_save();
    float Q[6][4] = {{-0.95f, -0.95f, 0.5f, 1}, {0.95f, -0.95f, 0.5f, 1}, {-0.95f, 0.95f, 0.5f, 1}, {0.95f, -0.95f, 0.5f, 1}, {0.95f, 0.95f, 0.5f, 1}, {-0.95f, 0.95f, 0.5f, 1}};
    id<MTLBuffer> vb = [dev newBufferWithBytes:Q length:sizeof Q options:MTLResourceStorageModeShared]; describe_buf(@"vertex", vb);
    float cut[4] = {0.5f, 0, 0, 0};
    id<MTLTexture> tx = nil;
    if (!vary) {
      MTLTextureDescriptor *d2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:2 height:2 mipmapped:NO]; d2.usage = MTLTextureUsageShaderRead; d2.storageMode = MTLStorageModeShared;
      tx = [dev newTextureWithDescriptor:d2]; uint8_t b[16]; for (int y = 0; y < 2; y++) for (int x = 0; x < 2; x++) texd(x, y, b + (y * 2 + x) * 4);
      [tx replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:b bytesPerRow:8]; describe_tex(@"tex", tx);
    }
    e = [cb renderCommandEncoderWithDescriptor:rpass(color, MTLLoadActionClear)];
    [e setRenderPipelineState:p]; [e setVertexBuffer:vb offset:0 atIndex:0]; [e setFragmentBytes:cut length:16 atIndex:0]; if (tx) [e setFragmentTexture:tx atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e endEncoding];
    SCN(vary ? @"FRAGMENT discard_fragment() when an interpolated varying t = (x+1)/2 < cutoff 0.5 (fragment bytes index 0); left half discarded" : @"FRAGMENT discard_fragment() when texture alpha < cutoff 0.5 (fragment bytes index 0); 2x2 checker alpha 51/204");
    if ((rc = commit_wait(cb, "arm-commit"))) return rc;
    NSData *img = save_tex(@"color0", color);
    int px[4][2] = {{16, 16}, {48, 16}, {16, 48}, {48, 48}};
    for (int k = 0; k < 4; k++) {
      Ex x = {px[k][0], px[k][1], {0, 0, 0, 255}, "quadrant centre"};
      if (vary) { BOOL keep = px[k][0] >= 32; x.c[0] = keep ? 200 : CLR[0]; x.c[1] = keep ? 100 : CLR[1]; x.c[2] = keep ? 50 : CLR[2]; x.what = keep ? "t >= cutoff: kept" : "t < cutoff: discarded (background)"; }
      else { uint8_t c[4]; texd(px[k][0] >> 5, px[k][1] >> 5, c); BOOL keep = c[3] / 255.0f >= 0.5f; x.c[0] = keep ? c[0] : CLR[0]; x.c[1] = keep ? c[1] : CLR[1]; x.c[2] = keep ? c[2] : CLR[2]; x.what = keep ? "alpha >= cutoff: kept" : "alpha < cutoff: discarded (background)"; }
      ex[nex++] = x;
    }
    return check(img, ex, nex) ? 10 : 0;
  }
  if (!strcmp(name, "g_e_2pso_tex")) {
    id<MTLRenderPipelineState> pa = mkpso_vd(dev, lib, @"vs_t", @"fs_2a", nil), pb = mkpso_vd(dev, lib, @"vs_t", @"fs_2b", nil); if (!pa || !pb) return 4;
    archive_save();
    MTLTextureDescriptor *d2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:2 height:2 mipmapped:NO]; d2.usage = MTLTextureUsageShaderRead; d2.storageMode = MTLStorageModeShared;
    id<MTLTexture> ta = [dev newTextureWithDescriptor:d2], tb = [dev newTextureWithDescriptor:d2];
    uint8_t ba[16], bb[16]; for (int y = 0; y < 2; y++) for (int x = 0; x < 2; x++) { tex2_a(x, y, ba + (y * 2 + x) * 4); tex2_b(x, y, bb + (y * 2 + x) * 4); }
    [ta replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:ba bytesPerRow:8]; [tb replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:bb bytesPerRow:8];
    describe_tex(@"texA", ta); describe_tex(@"texB", tb);
    float V[16][4]; quad_verts(V);
    id<MTLBuffer> vb = [dev newBufferWithBytes:V length:sizeof V options:MTLResourceStorageModeShared]; describe_buf(@"vertex", vb);
    e = [cb renderCommandEncoderWithDescriptor:rpass(color, MTLLoadActionClear)];
    [e setVertexBuffer:vb offset:0 atIndex:0]; [e setFragmentTexture:ta atIndex:0]; [e setFragmentTexture:tb atIndex:1];
    [e setRenderPipelineState:pa]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e setRenderPipelineState:pb]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:3 vertexCount:3];
    [e setRenderPipelineState:pa]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:6 vertexCount:3];
    [e endEncoding];
    SCN(@"DRAWS A B A in one encoder: PSO A samples texture(0)=texA, PSO B samples texture(1)=texB (2x2 nearest, uv = frag pos / 64); triangles TL, TR, BL");
    if ((rc = commit_wait(cb, "arm-commit"))) return rc;
    NSData *img = save_tex(@"color0", color);
    for (int k = 0; k < 3; k++) {
      Ex x = {0, 0, {0, 0, 0, 255}, k == 1 ? "draw1 PSO B samples texB" : (k == 0 ? "draw0 PSO A samples texA" : "draw2 PSO A again samples texA")};
      quad_centroid(k, &x.x, &x.y); uint8_t c[4]; int tx = x.x >> 5, ty = x.y >> 5;
      if (k == 1) tex2_b(tx, ty, c); else tex2_a(tx, ty, c);
      x.c[0] = c[0]; x.c[1] = c[1]; x.c[2] = c[2]; ex[nex++] = x;
    }
    { Ex b0 = {1, 1, {CLR[0], CLR[1], CLR[2], 255}, "background"}; ex[nex++] = b0; }
    return check(img, ex, nex) ? 10 : 0;
  }
  fprintf(stderr, "unknown render case %s\n", name); return 1;
}

// ===================================================== VARYINGS.md section 6 cases =====================================================
static NSString *kSrcV = MSL(
  struct A5I { float3 p [[attribute(0)]]; float4 c [[attribute(1)]]; float2 uv [[attribute(2)]]; float3 n [[attribute(3)]]; float k [[attribute(4)]]; };
  struct A5O { float4 pos [[position]]; float4 col; float2 uv; float3 nrm; float k; };
  vertex A5O vs_a5(A5I v [[stage_in]]) { A5O o; o.pos = float4(v.p, 1.0f); o.col = v.c; o.uv = v.uv; o.nrm = v.n; o.k = v.k; return o; }
  fragment float4 fs_a5(A5O i [[stage_in]]) { return float4(i.col.x + i.uv.x + i.k, i.col.y + i.nrm.x + i.nrm.y, i.col.z + i.nrm.z * 0.5f + i.uv.y * 0.5f, i.col.w + i.nrm.z + i.k); }
  fragment float4 fs_a5p(A5O i [[stage_in]]) { return float4(i.col.z, i.col.w, i.nrm.x, i.nrm.z); }
  struct FVx { float4 pos; float4 a; float4 b; };
  struct NPO { float4 pos [[position]]; float2 np [[center_no_perspective]]; float4 sm; };
  vertex NPO vs_np(uint v [[vertex_id]], const device FVx *p [[buffer(0)]]) { NPO o; o.pos = p[v].pos; o.np = p[v].a.xy; o.sm = p[v].b; return o; }
  fragment float4 fs_np(NPO i [[stage_in]]) { return float4(i.np.x, i.np.y, i.sm.x, i.sm.y); }
  struct CPO { float4 pos [[position]]; float4 cp [[centroid_perspective]]; float2 sm; };
  vertex CPO vs_cp(uint v [[vertex_id]], const device FVx *p [[buffer(0)]]) { CPO o; o.pos = p[v].pos; o.cp = p[v].a; o.sm = p[v].b.xy; return o; }
  fragment float4 fs_cp(CPO i [[stage_in]]) { return float4(i.cp.x, i.cp.y, i.sm.x, i.sm.y); }
  struct FMI { float4 u8 [[attribute(0)]]; float2 us [[attribute(1)]]; half2 h2 [[attribute(2)]]; half4 h4 [[attribute(3)]]; float4 s4 [[attribute(4)]]; uint ui [[attribute(5)]]; int ii [[attribute(6)]];
               half hh [[attribute(7)]]; float4 pk [[attribute(8)]]; float4 bg [[attribute(9)]]; float4 pos [[attribute(10)]]; };
  struct FMO { float4 pos [[position]]; float4 c; };
  vertex FMO vs_fmt(FMI v [[stage_in]]) {
    FMO o; o.pos = v.pos;
    float r = 0.1f * (v.u8.x + v.u8.y + v.u8.z + v.u8.w + v.us.x + v.us.y + float(v.h2.x) + float(v.h2.y) + float(v.h4.x) + float(v.h4.y) + float(v.h4.z) + float(v.h4.w));
    float g = 0.1f * (v.s4.x + v.s4.y + v.s4.z + v.s4.w + float(v.ui) + float(v.ii) + float(v.hh));
    float b = 0.2f * (v.pk.x + v.pk.y + v.pk.z + v.pk.w + v.bg.x + v.bg.y + v.bg.z + v.bg.w);
    o.c = float4(r, g, b, 1.0f); return o;
  }
  fragment float4 fs_fmt(FMO i [[stage_in]]) { return i.c; }
  struct BGI { float4 pos [[attribute(0)]]; float4 col [[attribute(1)]]; float4 tint [[attribute(2)]]; };
  vertex FMO vs_big(BGI v [[stage_in]]) { FMO o; o.pos = v.pos; o.c = float4(v.col.rgb * 0.5f + v.tint.rgb * 0.5f, 1.0f); return o; }
  struct VBI { float4 pos [[attribute(0)]]; float4 col [[attribute(1)]]; float4 tint [[attribute(2)]]; };
  vertex FMO vs_vb2(VBI v [[stage_in]], uint iid [[instance_id]]) {
    FMO o; float2 cen = float2((iid & 1u) ? 0.5f : -0.5f, (iid & 2u) ? -0.5f : 0.5f);
    o.pos = float4(v.pos.xy * 0.4f + cen, 0.5f, 1.0f); o.c = v.col * v.tint; return o;
  }
);
static NSString *vary_src(const int *ns, int nn) {
  NSMutableString *s = [NSMutableString string];
  for (int k = 0; k < nn; k++) {
    int N = ns[k]; float S = N * (N + 1) / 2.0f;
    [s appendFormat:@"struct VN%d { float4 pos [[position]];", N]; for (int i = 0; i < N; i++) [s appendFormat:@" float4 v%d;", i]; [s appendString:@" };\n"];
    [s appendFormat:@"vertex VN%d vs_n%d(uint v [[vertex_id]], const device float4 *p [[buffer(0)]]) { VN%d o; o.pos = p[v];", N, N, N];
    for (int i = 0; i < N; i++) [s appendFormat:@" o.v%d = float4(%.9ff, %.9ff, %.9ff, 1.0f);", i, (i + 1) / S * 0.5f, (N - i) / S * 0.25f, 0.75f / N];
    [s appendString:@" return o; }\n"];
    [s appendFormat:@"fragment float4 fs_n%d(VN%d i [[stage_in]]) { return float4(", N, N];
    for (int c = 0; c < 3; c++) { [s appendString:c ? @", " : @""]; for (int i = 0; i < N; i++) [s appendFormat:@"%si.v%d.%s", i ? " + " : "", i, c == 0 ? "x" : (c == 1 ? "y" : "z")]; }
    [s appendString:@", i.v0.w); }\n"];
  }
  return s;
}
static BOOL vcase_known(const char *n) {
  static const char *k[] = {"g_v_attr5", "g_v_attr5_part", "g_v_varycnt", "g_v_many", "g_r_np_mix", "g_r_cent_mix", "g_v_fmt_norm", "g_v_attr_bigoff", "g_v_vbuf_two"};
  for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) if (!strcmp(n, k[i])) return YES; return NO;
}
static void bary(float X, float Y, const float P[3][2], const float w[3], float lp[3]) {
  float dd = (P[1][1] - P[2][1]) * (P[0][0] - P[2][0]) + (P[2][0] - P[1][0]) * (P[0][1] - P[2][1]);
  float l0 = ((P[1][1] - P[2][1]) * (X - P[2][0]) + (P[2][0] - P[1][0]) * (Y - P[2][1])) / dd, l1 = ((P[2][1] - P[0][1]) * (X - P[2][0]) + (P[0][0] - P[2][0]) * (Y - P[2][1])) / dd, l2 = 1 - l0 - l1;
  float a = l0 / w[0], b = l1 / w[1], c = l2 / w[2], sum = a + b + c; lp[0] = a / sum; lp[1] = b / sum; lp[2] = c / sum;
}
static MTLVertexDescriptor *vdesc(int n, const MTLVertexFormat *f, const int *off, const int *buf) {
  MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
  for (int i = 0; i < n; i++) { vd.attributes[i].format = f[i]; vd.attributes[i].offset = off[i]; vd.attributes[i].bufferIndex = buf[i]; }
  return vd;
}
static int run_vcase(id<MTLDevice> dev, const char *name) {
  int rc = 0; NSError *err = nil; Ex ex[16]; int nex = 0;
  id<MTLCommandQueue> q = [dev newCommandQueue];
  int ns[5] = {2, 3, 6, 7, 16};
  NSString *src = [kSrcV stringByAppendingString:vary_src(ns, 5)];
  id<MTLLibrary> lib = [dev newLibraryWithSource:[@"#include <metal_stdlib>\nusing namespace metal;\n" stringByAppendingString:src] options:nil error:&err];
  if (!lib) { SCN(@"LIBRARY FAILED: %@", err); return 3; }
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
  id<MTLTexture> color = [dev newTextureWithDescriptor:td]; describe_tex(@"color0", color);
  id<MTLCommandBuffer> cb = [q commandBuffer];
  id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rpass(color, MTLLoadActionClear)];
  float T[3][3] = {{-0.8f, -0.8f, 0.5f}, {0.8f, -0.8f, 0.5f}, {0.0f, 0.8f, 0.5f}};
  int cx, cy; pix(0.0f, -0.8f / 3.0f, &cx, &cy);
  NSData *img;
  if (!strcmp(name, "g_v_attr5") || !strcmp(name, "g_v_attr5_part")) {
    BOOL part = strstr(name, "part") != NULL;
    MTLVertexFormat f[5] = {MTLVertexFormatFloat3, MTLVertexFormatFloat4, MTLVertexFormatFloat2, MTLVertexFormatFloat3, MTLVertexFormatFloat}; int off[5] = {0, 12, 28, 36, 48}, bf[5] = {0, 0, 0, 0, 0};
    MTLVertexDescriptor *vd = vdesc(5, f, off, bf); vd.layouts[0].stride = 52;
    id<MTLRenderPipelineState> p = mkpso_vd(dev, lib, @"vs_a5", part ? @"fs_a5p" : @"fs_a5", vd); if (!p) return 4; archive_save();
    uint8_t vb[3][52]; for (int i = 0; i < 3; i++) { float d[13] = {T[i][0], T[i][1], T[i][2], 0.1f, 0.2f, 0.3f, 0.4f, 0.25f, 0.5f, 0.125f, 0.25f, 0.5f, 0.0625f}; memcpy(vb[i], d, 52); }
    id<MTLBuffer> b = [dev newBufferWithBytes:vb length:sizeof vb options:MTLResourceStorageModeShared]; describe_buf(@"vertex", b);
    [e setRenderPipelineState:p]; [e setVertexBuffer:b offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
    SCN(@"DRAW 1: stride 52, float3@0 float4@12 float2@28 float3@36 float@48; VS out col(4) uv(2) nrm(3) k(1) = 10 components%s", part ? "; FS reads only col.b col.a nrm.x nrm.z" : "");
    if ((rc = commit_wait(cb, "arm-commit"))) return rc; img = save_tex(@"color0", color);
    float w[4] = {0.1f + 0.25f + 0.0625f, 0.2f + 0.125f + 0.25f, 0.3f + 0.25f + 0.25f, 0.4f + 0.5f + 0.0625f};
    if (part) { w[0] = 0.3f; w[1] = 0.4f; w[2] = 0.125f; w[3] = 0.5f; }
    Ex x = {cx, cy, {(int)lroundf(w[0] * 255), (int)lroundf(w[1] * 255), (int)lroundf(w[2] * 255), (int)lroundf(w[3] * 255)}, "FS combination of the varyings"}; ex[nex++] = x;
    return check(img, ex, nex) ? 10 : 0;
  }
  if (!strcmp(name, "g_v_varycnt") || !strcmp(name, "g_v_many")) {
    BOOL many = !strcmp(name, "g_v_many"); int sel[4] = {0, 1, 2, 3}; int nsel = many ? 1 : 4;
    float V[16][4]; quad_verts(V); id<MTLBuffer> vb = [dev newBufferWithBytes:V length:sizeof V options:MTLResourceStorageModeShared]; describe_buf(@"vertex", vb);
    [e setVertexBuffer:vb offset:0 atIndex:0];
    for (int k = 0; k < nsel; k++) {
      int N = many ? 16 : ns[sel[k]]; id<MTLRenderPipelineState> p = mkpso_vd(dev, lib, [NSString stringWithFormat:@"vs_n%d", N], [NSString stringWithFormat:@"fs_n%d", N], nil); if (!p) return 4;
      [e setRenderPipelineState:p]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:3 * k vertexCount:3];
    }
    archive_save(); [e endEncoding];
    SCN(@"DRAWS %d: float4 varyings per draw = %s", nsel, many ? "16 (68 outputs)" : "2, 3, 6, 7 (TL, TR, BL, BR)");
    if ((rc = commit_wait(cb, "arm-commit"))) return rc; img = save_tex(@"color0", color);
    for (int k = 0; k < nsel; k++) { Ex x = {0, 0, {128, 64, 191, 255}, "sum of all varyings = (0.5, 0.25, 0.75)"}; quad_centroid(k, &x.x, &x.y); ex[nex++] = x; }
    return check(img, ex, nex) ? 10 : 0;
  }
  if (!strcmp(name, "g_r_np_mix") || !strcmp(name, "g_r_cent_mix")) {
    BOOL cent = !strcmp(name, "g_r_cent_mix");
    id<MTLRenderPipelineState> p = mkpso_vd(dev, lib, cent ? @"vs_cp" : @"vs_np", cent ? @"fs_cp" : @"fs_np", nil); if (!p) return 4; archive_save();
    float P[3][2] = {{-0.8f, -0.8f}, {0.8f, -0.8f}, {0.0f, 0.8f}}, w[3] = {1.0f, 2.0f, 4.0f}, av[3][2] = {{0.0f, 1.0f}, {1.0f, 0.0f}, {0.5f, 0.25f}}, bv[3][2] = {{0.0f, 0.5f}, {0.75f, 0.25f}, {0.25f, 1.0f}};
    float F[3][12] = {{0}};
    for (int i = 0; i < 3; i++) { F[i][0] = P[i][0] * w[i]; F[i][1] = P[i][1] * w[i]; F[i][2] = 0.5f * w[i]; F[i][3] = w[i]; F[i][4] = av[i][0]; F[i][5] = av[i][1]; F[i][8] = bv[i][0]; F[i][9] = bv[i][1]; }
    id<MTLBuffer> vb = [dev newBufferWithBytes:F length:sizeof F options:MTLResourceStorageModeShared]; describe_buf(@"vertex", vb);
    [e setRenderPipelineState:p]; [e setVertexBuffer:vb offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
    SCN(@"DRAW 1 triangle with clip w = 1, 2, 4: %s float2 + smooth float2 (w differs, so perspective-correct and linear interpolation differ)", cent ? "centroid_perspective" : "center_no_perspective");
    if ((rc = commit_wait(cb, "arm-commit"))) return rc; img = save_tex(@"color0", color);
    int pxs[2][2] = {{cx, cy}, {cx - 8, cy + 6}};
    for (int k = 0; k < 2; k++) {
      float X = (pxs[k][0] + 0.5f) / 32 - 1, Y = 1 - (pxs[k][1] + 0.5f) / 32, lp[3], w1[3] = {1, 1, 1}, ll[3]; bary(X, Y, P, w, lp); bary(X, Y, P, w1, ll);
      float *u = cent ? lp : ll, *s = lp; float v[4];
      v[0] = u[0] * av[0][0] + u[1] * av[1][0] + u[2] * av[2][0]; v[1] = u[0] * av[0][1] + u[1] * av[1][1] + u[2] * av[2][1];
      v[2] = s[0] * bv[0][0] + s[1] * bv[1][0] + s[2] * bv[2][0]; v[3] = s[0] * bv[0][1] + s[1] * bv[1][1] + s[2] * bv[2][1];
      Ex x = {pxs[k][0], pxs[k][1], {(int)lroundf(v[0] * 255), (int)lroundf(v[1] * 255), (int)lroundf(v[2] * 255), (int)lroundf(v[3] * 255)}, cent ? "centroid_perspective (=perspective) + smooth" : "linear (no perspective) + perspective-correct"}; ex[nex++] = x;
    }
    return check(img, ex, nex) ? 10 : 0;
  }
  if (!strcmp(name, "g_v_fmt_norm")) {
    MTLVertexFormat f[11] = {MTLVertexFormatUChar4Normalized, MTLVertexFormatUShort2Normalized, MTLVertexFormatHalf2, MTLVertexFormatHalf4, MTLVertexFormatShort4Normalized, MTLVertexFormatUInt, MTLVertexFormatInt, MTLVertexFormatHalf,
      MTLVertexFormatUInt1010102Normalized, MTLVertexFormatUChar4Normalized_BGRA, MTLVertexFormatFloat4};
    int off[11] = {0, 4, 8, 12, 20, 28, 32, 36, 40, 44, 0}, bf[11] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    MTLVertexDescriptor *vd = vdesc(11, f, off, bf); vd.layouts[0].stride = 48; vd.layouts[1].stride = 16;
    id<MTLRenderPipelineState> p = mkpso_vd(dev, lib, @"vs_fmt", @"fs_fmt", vd); if (!p) return 4; archive_save();
    uint8_t d[48]; memset(d, 0, 48); uint8_t u8[4] = {51, 102, 153, 204}; uint16_t us[2] = {13107, 26214}; _Float16 h2[2] = {0.5f, 0.25f}, h4[4] = {0.125f, 0.0625f, 0.5f, 0.25f};
    int16_t s4[4] = {16384, -16384, 8192, 0}; uint32_t ui = 7; int32_t ii = -3; _Float16 hh = 0.375f; uint32_t pk = 256u | (512u << 10) | (128u << 20) | (3u << 30); uint8_t bg[4] = {51, 102, 153, 255};
    memcpy(d, u8, 4); memcpy(d + 4, us, 4); memcpy(d + 8, h2, 4); memcpy(d + 12, h4, 8); memcpy(d + 20, s4, 8); memcpy(d + 28, &ui, 4); memcpy(d + 32, &ii, 4); memcpy(d + 36, &hh, 2); memcpy(d + 40, &pk, 4); memcpy(d + 44, bg, 4);
    uint8_t vb0[3][48]; float pos[3][4]; for (int i = 0; i < 3; i++) { memcpy(vb0[i], d, 48); pos[i][0] = T[i][0]; pos[i][1] = T[i][1]; pos[i][2] = 0.5f; pos[i][3] = 1; }
    id<MTLBuffer> b0 = [dev newBufferWithBytes:vb0 length:sizeof vb0 options:MTLResourceStorageModeShared], b1 = [dev newBufferWithBytes:pos length:sizeof pos options:MTLResourceStorageModeShared]; describe_buf(@"vb0", b0); describe_buf(@"vb1", b1);
    [e setRenderPipelineState:p]; [e setVertexBuffer:b0 offset:0 atIndex:0]; [e setVertexBuffer:b1 offset:0 atIndex:1]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
    SCN(@"DRAW 1: UChar4n, UShort2n, Half2, Half4, Short4n, UInt, Int, Half, UInt1010102n, UChar4n_BGRA (stride 48) + Float4 position (buffer 1)");
    if ((rc = commit_wait(cb, "arm-commit"))) return rc; img = save_tex(@"color0", color);
    float r = 0.1f * (0.2f + 0.4f + 0.6f + 0.8f + 13107 / 65535.0f + 26214 / 65535.0f + 0.5f + 0.25f + 0.125f + 0.0625f + 0.5f + 0.25f);
    float g = 0.1f * (16384 / 32767.0f - 16384 / 32767.0f + 8192 / 32767.0f + 0 + 7 - 3 + 0.375f);
    float bl = 0.2f * (256 / 1023.0f + 512 / 1023.0f + 128 / 1023.0f + 1.0f + 153 / 255.0f + 102 / 255.0f + 51 / 255.0f + 1.0f);
    Ex x = {cx, cy, {(int)lroundf(r * 255), (int)lroundf(g * 255), (int)lroundf(bl * 255), 255}, "all 10 formats decoded and summed"}; ex[nex++] = x;
    return check(img, ex, nex) ? 10 : 0;
  }
  if (!strcmp(name, "g_v_attr_bigoff")) {
    enum { BIGSTRIDE = 0x1100 };
    MTLVertexFormat f[3] = {MTLVertexFormatFloat4, MTLVertexFormatFloat4, MTLVertexFormatFloat4}; int off[3] = {0, 0x120, 0x1000}, bf[3] = {0, 0, 0};
    MTLVertexDescriptor *vd = vdesc(3, f, off, bf); vd.layouts[0].stride = BIGSTRIDE;
    id<MTLRenderPipelineState> p = mkpso_vd(dev, lib, @"vs_big", @"fs_fmt", vd); if (!p) return 4;
    uint8_t *big = calloc(3, BIGSTRIDE); float col[4] = {0.5f, 0.25f, 0.75f, 1}, tint[4] = {0.25f, 0.75f, 0.25f, 1};
    for (int i = 0; i < 3; i++) { float ps[4] = {T[i][0], T[i][1], 0.5f, 1}; memcpy(big + i * BIGSTRIDE, ps, 16); memcpy(big + i * BIGSTRIDE + 0x120, col, 16); memcpy(big + i * BIGSTRIDE + 0x1000, tint, 16); }
    id<MTLBuffer> b = [dev newBufferWithBytes:big length:3 * BIGSTRIDE options:MTLResourceStorageModeShared]; describe_buf(@"vertex_big", b); free(big);
    [e setRenderPipelineState:p]; [e setVertexBuffer:b offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    // second draw: stride set at run time (MTLBufferLayoutStrideDynamic), TR-ish smaller triangle drawn from a 64-byte-stride buffer
    BOOL dyn = NO; id<MTLRenderPipelineState> pd = nil; id<MTLBuffer> b2 = nil;
    if (@available(macOS 14.0, *)) {
      MTLVertexDescriptor *vd2 = vdesc(3, f, (int[]){0, 16, 32}, bf); vd2.layouts[0].stride = MTLBufferLayoutStrideDynamic;
      pd = mkpso_vd(dev, lib, @"vs_big", @"fs_fmt", vd2);
      if (pd) {
        float v2[3][16]; for (int i = 0; i < 3; i++) { float ps[4] = {T[i][0] * 0.3f + 0.0f, T[i][1] * 0.3f - 0.0f, 0.5f, 1}; memcpy(v2[i], ps, 16); memcpy(v2[i] + 4, col, 16); memcpy(v2[i] + 8, tint, 16); memset(v2[i] + 12, 0, 16); }
        b2 = [dev newBufferWithBytes:v2 length:sizeof v2 options:MTLResourceStorageModeShared]; describe_buf(@"vertex_dyn", b2);
        for (int i = 0; i < 3; i++) { }
        [e setRenderPipelineState:pd]; [e setVertexBuffer:b2 offset:0 attributeStride:64 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; dyn = YES;
      }
    }
    archive_save(); [e endEncoding];
    SCN(@"DRAWS: stride 0x1100 with float4 at 0, 0x120, 0x1000; then %s", dyn ? "runtime stride 64 via setVertexBuffer:offset:attributeStride:" : "(dynamic stride unavailable on this OS)");
    if ((rc = commit_wait(cb, "arm-commit"))) return rc; img = save_tex(@"color0", color);
    Ex x = {cx, cy, {(int)lroundf((0.5f * 0.5f + 0.25f * 0.5f) * 255), (int)lroundf((0.25f * 0.5f + 0.75f * 0.5f) * 255), (int)lroundf((0.75f * 0.5f + 0.25f * 0.5f) * 255), 255}, "col@0x120 and tint@0x1000 from a 0x1100-byte vertex (the small second triangle sits inside, same colour)"}; ex[nex++] = x;
    Ex bgx = {1, 1, {CLR[0], CLR[1], CLR[2], 255}, "background"}; ex[nex++] = bgx;
    return check(img, ex, nex) ? 10 : 0;
  }
  if (!strcmp(name, "g_v_vbuf_two")) {
    MTLVertexFormat f[3] = {MTLVertexFormatFloat4, MTLVertexFormatFloat4, MTLVertexFormatFloat4}; int off[3] = {0, 0, 0}, bf[3] = {0, 1, 2};
    MTLVertexDescriptor *vd = vdesc(3, f, off, bf);
    vd.layouts[0].stride = 16; vd.layouts[1].stride = 32; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 2;
    vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionConstant; vd.layouts[2].stepRate = 0;
    id<MTLRenderPipelineState> p = mkpso_vd(dev, lib, @"vs_vb2", @"fs_fmt", vd); if (!p) return 4; archive_save();
    float pos[3][4] = {{-0.5f, -0.5f, 0.5f, 1}, {0.5f, -0.5f, 0.5f, 1}, {0.0f, 0.5f, 0.5f, 1}};
    float cols[2][8] = {{1.0f, 0.5f, 0.0f, 1, 0, 0, 0, 0}, {0.0f, 0.5f, 1.0f, 1, 0, 0, 0, 0}}; float tint[4] = {0.5f, 1.0f, 1.0f, 1.0f};
    id<MTLBuffer> b0 = [dev newBufferWithBytes:pos length:sizeof pos options:MTLResourceStorageModeShared], b1 = [dev newBufferWithBytes:cols length:sizeof cols options:MTLResourceStorageModeShared], b2 = [dev newBufferWithBytes:tint length:16 options:MTLResourceStorageModeShared];
    describe_buf(@"vb0", b0); describe_buf(@"vb1_perinstance_rate2", b1); describe_buf(@"vb2_constant", b2);
    [e setRenderPipelineState:p]; [e setVertexBuffer:b0 offset:0 atIndex:0]; [e setVertexBuffer:b1 offset:0 atIndex:1]; [e setVertexBuffer:b2 offset:0 atIndex:2];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4]; [e endEncoding];
    SCN(@"DRAW 4 instances: slot 0 stride 16 per vertex, slot 1 stride 32 per instance rate 2 (instances 0,1 -> colour 0; 2,3 -> colour 1), slot 2 constant step (stride 16, step rate 0)");
    if ((rc = commit_wait(cb, "arm-commit"))) return rc; img = save_tex(@"color0", color);
    for (int k = 0; k < 4; k++) {
      float cxs = (k & 1) ? 0.5f : -0.5f, cys = (k & 2) ? -0.5f : 0.5f, gx = cxs, gy = cys + (-0.5f * 2 + 0.5f) * 0.4f / 3.0f; int ci = k / 2;
      Ex x = {0, 0, {(int)lroundf(cols[ci][0] * tint[0] * 255), (int)lroundf(cols[ci][1] * tint[1] * 255), (int)lroundf(cols[ci][2] * tint[2] * 255), 255}, "instance colour (per-instance rate 2) * constant tint"}; pix(gx, gy, &x.x, &x.y); ex[nex++] = x;
    }
    return check(img, ex, nex) ? 10 : 0;
  }
  fprintf(stderr, "unknown vary case %s\n", name); return 1;
}

// ===================================================== FORMATS.md section 8 cases (g_f_*) =====================================================
static NSString *kSrcF = MSL(
  struct TO { float4 pos [[position]]; };
  vertex TO vs_f(uint v [[vertex_id]], const device float4 *p [[buffer(0)]]) { TO o; o.pos = p[v]; return o; }
  constexpr sampler nnf(coord::normalized, filter::nearest, mip_filter::nearest, address::clamp_to_edge);
  fragment float4 fs_sf(TO i [[stage_in]], texture2d<float> t [[texture(0)]]) { return t.sample(nnf, i.pos.xy / 64.0f); }
  fragment float4 fs_su(TO i [[stage_in]], texture2d<uint> t [[texture(0)]]) { uint4 u = t.sample(nnf, i.pos.xy / 64.0f); return float4(float(u.x) / 255.0f, 0.0f, 0.0f, 1.0f); }
  fragment float4 fs_lv(TO i [[stage_in]], texture2d<float> t [[texture(0)]], constant float4 &lv [[buffer(0)]]) { return t.sample(nnf, i.pos.xy / 64.0f, level(lv.x)); }
  fragment float4 fs_cf(TO i [[stage_in]], constant float4 &c [[buffer(0)]]) { return c; }
  fragment uint4 fs_ci(TO i [[stage_in]]) { return uint4(1234u, 0u, 0u, 1u); }
);
static float srgb2lin(float x) { return x <= 0.04045f ? x / 12.92f : powf((x + 0.055f) / 1.055f, 2.4f); }
static float lin2srgb(float x) { return x <= 0.0031308f ? x * 12.92f : 1.055f * powf(x, 1.0f / 2.4f) - 0.055f; }
static void c565(int r5, int g6, int b5, uint8_t *o, float rgb[3]) {
  uint16_t c0 = (r5 << 11) | (g6 << 5) | b5, c1 = 0; memcpy(o, &c0, 2); memcpy(o + 2, &c1, 2); memset(o + 4, 0, 4);
  rgb[0] = ((r5 << 3) | (r5 >> 2)) / 255.0f; rgb[1] = ((g6 << 2) | (g6 >> 4)) / 255.0f; rgb[2] = ((b5 << 3) | (b5 >> 2)) / 255.0f;
}
// colour of block (bx, by) at mip level l
static void blk565(int l, int bx, int by, int *r5, int *g6, int *b5) { *r5 = ((l * 7 + bx * 5 + 1) & 31) | 1; *g6 = ((by * 11 + l * 13 + 3) & 63) | 1; *b5 = (bx * 3 + by * 7 + l * 5 + 2) & 31; }
static void blk8(int l, int bx, int by, int c[4]) { c[0] = (l * 37 + bx * 61 + 10) & 255; c[1] = (by * 53 + l * 29 + 70) & 255; c[2] = (bx * 17 + by * 41 + l * 11 + 130) & 255; c[3] = (l * 19 + bx * 23 + by * 31 + 100) & 255; }
static float half_from_bits(uint16_t h) { _Float16 f; memcpy(&f, &h, 2); return (float)f; }
static void bitput(uint8_t *b, int *pos, uint32_t v, int n) { for (int i = 0; i < n; i++, (*pos)++) if ((v >> i) & 1) b[*pos >> 3] |= 1 << (*pos & 7); }
// block generators: write the block, return expected sampled RGBA (linear, as the shader sees it)
static int fblock(const char *kind, int l, int bx, int by, uint8_t *o, float e[4]) {
  int r5, g6, b5; blk565(l, bx, by, &r5, &g6, &b5); float rgb[3]; int c8[4]; blk8(l, bx, by, c8);
  if (!strcmp(kind, "bc1") || !strcmp(kind, "bc1s")) { c565(r5, g6, b5, o, rgb); for (int i = 0; i < 3; i++) e[i] = !strcmp(kind, "bc1s") ? srgb2lin(rgb[i]) : rgb[i]; e[3] = 1; return 8; }
  if (!strcmp(kind, "bc2")) { int a4 = (l * 5 + bx * 3 + by * 7 + 3) & 15; memset(o, a4 | (a4 << 4), 8); c565(r5, g6, b5, o + 8, rgb); e[0] = rgb[0]; e[1] = rgb[1]; e[2] = rgb[2]; e[3] = a4 * 17 / 255.0f; return 16; }
  if (!strcmp(kind, "bc3") || !strcmp(kind, "bc3s")) { int a0 = c8[3] | 1; if (a0 < 2) a0 = 5; memset(o, 0, 16); o[0] = a0; o[1] = 0; c565(r5, g6, b5, o + 8, rgb);
    for (int i = 0; i < 3; i++) e[i] = !strcmp(kind, "bc3s") ? srgb2lin(rgb[i]) : rgb[i]; e[3] = a0 / 255.0f; return 16; }
  if (!strcmp(kind, "bc4s")) { int r0 = 20 + ((l * 13 + bx * 31 + by * 17) & 63); memset(o, 0, 8); o[0] = (uint8_t)r0; o[1] = (uint8_t)(int8_t)-127; e[0] = r0 / 127.0f; e[1] = 0; e[2] = 0; e[3] = 1; return 8; }
  if (!strcmp(kind, "bc5s")) { int r0 = 20 + ((l * 13 + bx * 31 + by * 17) & 63), g0 = 30 + ((l * 7 + bx * 19 + by * 29) & 63); memset(o, 0, 16); o[0] = r0; o[1] = (uint8_t)(int8_t)-127; o[8] = g0; o[9] = (uint8_t)(int8_t)-127; e[0] = r0 / 127.0f; e[1] = g0 / 127.0f; e[2] = 0; e[3] = 1; return 16; }
  if (!strcmp(kind, "bc6s")) {   // mode with 10-bit endpoints, no partition ("00011"), endpoint 0 == endpoint 1, indices 0; signed
    int ev[3] = {0xA0 + bx * 16 + l * 4, 0x80 + by * 16, 0xC0 - bx * 8}; memset(o, 0, 16); int pos = 0; bitput(o, &pos, 3, 5);
    for (int k = 0; k < 2; k++) for (int c = 0; c < 3; c++) bitput(o, &pos, ev[c], 10);   // rw gw bw, rx gx bx (here the header order is rw, gw, bw then rx, gx, bx)
    for (int c = 0; c < 3; c++) { int v = ev[c]; int unq = ((v << 15) + 0x4000) >> 9; int h = (unq * 31) >> 5; e[c] = half_from_bits((uint16_t)h); } e[3] = 1; return 16; }
  if (!strcmp(kind, "bc7") || !strcmp(kind, "bc7s")) {   // mode 6: R0 R1 G0 G1 B0 B1 A0 A1 (7 bits each), P0 P1, 63 index bits = 0
    memset(o, 0, 16); int pos = 0; bitput(o, &pos, 0x40, 7);
    for (int c = 0; c < 4; c++) { bitput(o, &pos, c8[c] >> 1, 7); bitput(o, &pos, c8[c] >> 1, 7); } bitput(o, &pos, c8[0] & 1, 1); bitput(o, &pos, c8[0] & 1, 1);
    for (int c = 0; c < 4; c++) { int v = c8[c]; if (c == 0) v = (c8[0] >> 1) << 1 | (c8[0] & 1); else v = ((c8[c] >> 1) << 1) | (c8[0] & 1); c8[c] = v; }   // the p-bit is shared by all four channels
    for (int c = 0; c < 3; c++) e[c] = !strcmp(kind, "bc7s") ? srgb2lin(c8[c] / 255.0f) : c8[c] / 255.0f; e[3] = c8[3] / 255.0f; return 16; }
  return 0;
}
static int qt(float v) { v = v < 0 ? 0 : (v > 1 ? 1 : v); return (int)lroundf(v * 255.0f); }
static id<MTLRenderPipelineState> mkpso_fmt(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *vs, NSString *fs, MTLPixelFormat pf) {
  MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = [lib newFunctionWithName:vs]; pd.fragmentFunction = [lib newFunctionWithName:fs]; pd.colorAttachments[0].pixelFormat = pf;
  NSError *err = nil; id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
  if (!p) SCN(@"PIPELINE FAILED %@/%@ fmt %lu: %@", vs, fs, (unsigned long)pf, err); else archive_add(dev, pd);
  return p;
}
static int run_fcase(id<MTLDevice> dev, const char *name) {
  int rc = 0; NSError *err = nil; Ex ex[16]; int nex = 0;
  id<MTLCommandQueue> q = [dev newCommandQueue];
  id<MTLLibrary> lib = [dev newLibraryWithSource:[@"#include <metal_stdlib>\nusing namespace metal;\n" stringByAppendingString:kSrcF] options:nil error:&err];
  if (!lib) { SCN(@"LIBRARY FAILED: %@", err); return 3; }
  float V[16][4]; quad_verts(V); id<MTLBuffer> vb = [dev newBufferWithBytes:V length:sizeof V options:MTLResourceStorageModeShared]; describe_buf(@"vertex", vb);
  BOOL isrt = !strncmp(name, "g_f_rt_", 7);
  if (isrt) {
    MTLPixelFormat pf; NSString *fsn = @"fs_cf"; int bpp; const char *what;
    if (!strcmp(name, "g_f_rt_bgra8srgb")) { pf = MTLPixelFormatBGRA8Unorm_sRGB; bpp = 4; what = "BGRA8Unorm_sRGB"; }
    else if (!strcmp(name, "g_f_rt_rg32f")) { pf = MTLPixelFormatRG32Float; bpp = 8; what = "RG32Float"; }
    else if (!strcmp(name, "g_f_rt_r16uint")) { pf = MTLPixelFormatR16Uint; bpp = 2; what = "R16Uint"; fsn = @"fs_ci"; }
    else { fprintf(stderr, "unknown case %s\n", name); return 1; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:64 height:64 mipmapped:NO]; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> tgt = [dev newTextureWithDescriptor:td]; if (!tgt) { SCN(@"target alloc failed"); return 6; } describe_tex(@"color0", tgt);
    id<MTLRenderPipelineState> p = mkpso_fmt(dev, lib, @"vs_f", fsn, pf); if (!p) return 4; archive_save();
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor]; rp.colorAttachments[0].texture = tgt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    float col[4] = {0.5f, 0.25f, 0.75f, 1.0f};
    id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    [e setRenderPipelineState:p]; [e setVertexBuffer:vb offset:0 atIndex:0]; [e setFragmentBytes:col length:16 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
    SCN(@"DRAW 1 triangle into a %s target (fragment colour 0.5 0.25 0.75 1; R16Uint: 1234)", what);
    if ((rc = commit_wait(cb, "arm-commit"))) return rc;
    NSMutableData *d = [NSMutableData dataWithLength:64 * 64 * bpp]; [tgt getBytes:d.mutableBytes bytesPerRow:64 * bpp fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0]; note_file(@"rt-color0.bin", d);
    SCN(@"RT color0 64x64 bytesPerPixel=%d rowBytes=%d fmt=%lu", bpp, 64 * bpp, (unsigned long)pf);
    int px, py; quad_centroid(0, &px, &py); const uint8_t *b = (const uint8_t *)d.bytes + (py * 64 + px) * bpp; int bad = 0;
    if (!strcmp(what, "BGRA8Unorm_sRGB")) { int w[4] = {qt(lin2srgb(0.75f)), qt(lin2srgb(0.25f)), qt(lin2srgb(0.5f)), 255}; for (int k = 0; k < 4; k++) if (abs(b[k] - w[k]) > 1) bad++; SCN(@"CHECK srgb target bytes B G R A got %02x%02x%02x%02x want %02x%02x%02x%02x %@", b[0], b[1], b[2], b[3], w[0], w[1], w[2], w[3], bad ? @"FAIL" : @"PASS"); }
    else if (!strcmp(what, "RG32Float")) { float f[2]; memcpy(f, b, 8); bad = !(f[0] == 0.5f && f[1] == 0.25f); SCN(@"CHECK RG32Float got %g %g want 0.5 0.25 %@", f[0], f[1], bad ? @"FAIL" : @"PASS"); }
    else { uint16_t u; memcpy(&u, b, 2); bad = u != 1234; SCN(@"CHECK R16Uint got %u want 1234 %@", u, bad ? @"FAIL" : @"PASS"); }
    int bx = 1, by = 1; const uint8_t *bgp = (const uint8_t *)d.bytes + (by * 64 + bx) * bpp; BOOL z = YES; for (int k = 0; k < bpp; k++) if (bgp[k]) z = NO; if (!z) bad++; SCN(@"CHECK background cleared to 0 %@", z ? @"PASS" : @"FAIL");
    SCN(@"CHECKS %d failed of 2", bad); return bad ? 10 : 0;
  }
  // ---- sampled cases ----
  MTLPixelFormat pf = MTLPixelFormatInvalid; const char *kind = NULL; int tw = 2, nlev = 1; BOOL uintf = NO, plain = NO; int bsz = 0; BOOL mips = NO;
  const char *nm = name + 8;   // after "g_f_tex_"
  if (!strcmp(nm, "bgra8srgb")) { pf = MTLPixelFormatBGRA8Unorm_sRGB; plain = YES; }
  else if (!strcmp(nm, "r16f")) { pf = MTLPixelFormatR16Float; plain = YES; }
  else if (!strcmp(nm, "r32f")) { pf = MTLPixelFormatR32Float; plain = YES; }
  else if (!strcmp(nm, "rg16f")) { pf = MTLPixelFormatRG16Float; plain = YES; }
  else if (!strcmp(nm, "rg32f")) { pf = MTLPixelFormatRG32Float; plain = YES; }
  else if (!strcmp(nm, "r32uint")) { pf = MTLPixelFormatR32Uint; plain = YES; uintf = YES; }
  else if (!strcmp(nm, "r16uint")) { pf = MTLPixelFormatR16Uint; plain = YES; uintf = YES; }
  else if (!strcmp(nm, "bc2")) { pf = MTLPixelFormatBC2_RGBA; kind = "bc2"; }
  else if (!strcmp(nm, "bc1srgb")) { pf = MTLPixelFormatBC1_RGBA_sRGB; kind = "bc1s"; }
  else if (!strcmp(nm, "bc3srgb")) { pf = MTLPixelFormatBC3_RGBA_sRGB; kind = "bc3s"; }
  else if (!strcmp(nm, "bc7srgb")) { pf = MTLPixelFormatBC7_RGBAUnorm_sRGB; kind = "bc7s"; }
  else if (!strcmp(nm, "bc4snorm")) { pf = MTLPixelFormatBC4_RSnorm; kind = "bc4s"; }
  else if (!strcmp(nm, "bc5snorm")) { pf = MTLPixelFormatBC5_RGSnorm; kind = "bc5s"; }
  else if (!strcmp(nm, "bc6hsf")) { pf = MTLPixelFormatBC6H_RGBFloat; kind = "bc6s"; }
  else if (!strcmp(nm, "bc1_mips")) { pf = MTLPixelFormatBC1_RGBA; kind = "bc1"; mips = YES; }
  else if (!strcmp(nm, "bc7_mips")) { pf = MTLPixelFormatBC7_RGBAUnorm; kind = "bc7"; mips = YES; }
  else { fprintf(stderr, "unknown case %s\n", name); return 1; }
  if (kind) { tw = mips ? 16 : 8; nlev = mips ? 5 : 1; }
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:tw height:tw mipmapped:nlev > 1]; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
  id<MTLTexture> tex = [dev newTextureWithDescriptor:td]; if (!tex) { SCN(@"texture alloc failed for format %lu", (unsigned long)pf); return 6; } describe_tex(@"tex", tex);
  float exp4[4][4]; memset(exp4, 0, sizeof exp4);
  MTLTextureDescriptor *tc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO]; tc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; tc.storageMode = MTLStorageModeShared;
  id<MTLTexture> color = [dev newTextureWithDescriptor:tc]; describe_tex(@"color0", color);
  int cell[6][2]; float ccx[6], ccy[6];
  if (plain) {
    uint8_t data[2][2][16]; int bpt = 4;
    for (int y = 0; y < 2; y++) for (int x = 0; x < 2; x++) {
      uint8_t *t = data[y][x]; float f = (x + 2 * y + 1) / 8.0f, g = (3 - (x + 2 * y) + 1) / 8.0f; float *e = exp4[y * 2 + x]; e[3] = 1;
      switch (pf) {
        case MTLPixelFormatBGRA8Unorm_sRGB: { int r = 60 + x * 120, gg = 30 + y * 100, b = 200 - x * 60; t[0] = b; t[1] = gg; t[2] = r; t[3] = 255; e[0] = srgb2lin(r / 255.0f); e[1] = srgb2lin(gg / 255.0f); e[2] = srgb2lin(b / 255.0f); bpt = 4; break; }
        case MTLPixelFormatR16Float: { _Float16 h = f; memcpy(t, &h, 2); e[0] = f; bpt = 2; break; }
        case MTLPixelFormatR32Float: memcpy(t, &f, 4); e[0] = f; bpt = 4; break;
        case MTLPixelFormatRG16Float: { _Float16 h[2] = {f, g}; memcpy(t, h, 4); e[0] = f; e[1] = g; bpt = 4; break; }
        case MTLPixelFormatRG32Float: { float h[2] = {f, g}; memcpy(t, h, 8); e[0] = f; e[1] = g; bpt = 8; break; }
        case MTLPixelFormatR32Uint: { uint32_t u = 20 + x * 100 + y * 40; memcpy(t, &u, 4); e[0] = u / 255.0f; bpt = 4; break; }
        default: { uint16_t u = 20 + x * 100 + y * 40; memcpy(t, &u, 2); e[0] = u / 255.0f; bpt = 2; break; }
      }
    }
    uint8_t flat[2 * 2 * 16]; for (int y = 0; y < 2; y++) for (int x = 0; x < 2; x++) memcpy(flat + (y * 2 + x) * bpt, data[y][x], bpt);
    [tex replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:flat bytesPerRow:2 * bpt];
  } else {
    for (int l = 0; l < nlev; l++) {
      int w = tw >> l; if (w < 1) w = 1; int nb = (w + 3) / 4; uint8_t buf[4 * 4 * 16]; float e[4]; int bs = 0;
      for (int by = 0; by < nb; by++) for (int bx = 0; bx < nb; bx++) { bs = fblock(kind, l, bx, by, buf + (by * nb + bx) * 16, e); }
      bsz = bs; uint8_t pk[4 * 4 * 16]; for (int i = 0; i < nb * nb; i++) memcpy(pk + i * bs, buf + i * 16, bs);
      [tex replaceRegion:MTLRegionMake2D(0, 0, w, w) mipmapLevel:l withBytes:pk bytesPerRow:nb * bs];
    }
  }
  NSString *fsn = mips ? @"fs_lv" : (uintf ? @"fs_su" : @"fs_sf");
  id<MTLRenderPipelineState> p = mkpso_fmt(dev, lib, @"vs_f", fsn, MTLPixelFormatRGBA8Unorm); if (!p) return 4; archive_save();
  id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rpass(color, MTLLoadActionClear)];
  [e setRenderPipelineState:p]; [e setFragmentTexture:tex atIndex:0];
  if (!mips) {
    [e setVertexBuffer:vb offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
    if (kind) for (int k = 0; k < 4; k++) { uint8_t b[16]; fblock(kind, 0, k & 1, k >> 1, b, exp4[k]); }
  } else {
    float W[18][4];
    for (int k = 0; k < 6; k++) {
      int col = k % 3, row = k / 3; float x0 = -1.0f + 2.0f * col / 3.0f, x1 = x0 + 2.0f / 3.0f, y0 = -1.0f + row, y1 = y0 + 1.0f, w = x1 - x0, h = y1 - y0;
      float px[3][2] = {{x0 + 0.1f * w, y0 + 0.1f * h}, {x1 - 0.1f * w, y0 + 0.1f * h}, {(x0 + x1) / 2, y1 - 0.1f * h}};
      for (int i = 0; i < 3; i++) { W[k * 3 + i][0] = px[i][0]; W[k * 3 + i][1] = px[i][1]; W[k * 3 + i][2] = 0.5f; W[k * 3 + i][3] = 1.0f; }
      ccx[k] = (px[0][0] + px[1][0] + px[2][0]) / 3.0f; ccy[k] = (px[0][1] + px[1][1] + px[2][1]) / 3.0f;
    }
    id<MTLBuffer> wb = [dev newBufferWithBytes:W length:sizeof W options:MTLResourceStorageModeShared]; describe_buf(@"vertex_cells", wb);
    [e setVertexBuffer:wb offset:0 atIndex:0];
    for (int l = 0; l < 5; l++) { float lv[4] = {(float)l, 0, 0, 0}; [e setFragmentBytes:lv length:16 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:l * 3 vertexCount:3]; }
    for (int l = 0; l < 5; l++) { int px, py; pix(ccx[l], ccy[l], &px, &py); int w = 16 >> l; if (w < 1) w = 1; int tx = (int)floorf((px + 0.5f) / 64.0f * w), ty = (int)floorf((py + 0.5f) / 64.0f * w); uint8_t b[16]; fblock(kind, l, tx >> 2, ty >> 2, b, exp4[l]); cell[l][0] = px; cell[l][1] = py; }
  }
  [e endEncoding];
  SCN(@"DRAW sampled %s, texture %dx%d, %d level(s)%s", name + 4, tw, tw, nlev, mips ? " (one triangle per level, level(l) from fragment bytes)" : " (4 triangles, one texel / block each)");
  if ((rc = commit_wait(cb, "arm-commit"))) return rc;
  NSData *img = save_tex(@"color0", color);
  int n = mips ? 5 : 4;
  for (int k = 0; k < n; k++) {
    Ex x = {0, 0, {qt(exp4[k][0]), qt(exp4[k][1]), qt(exp4[k][2]), qt(exp4[k][3])}, mips ? "block of mip level k" : "texel / block k"};
    if (mips) { x.x = cell[k][0]; x.y = cell[k][1]; } else quad_centroid(k, &x.x, &x.y); ex[nex++] = x;
  }
  (void)bsz; return check(img, ex, nex) ? 10 : 0;
}

static int run_case(id<MTLDevice> dev, const char *name) {
  int rc = 0;
  if (!strncmp(name, "g_f_", 4)) return run_fcase(dev, name);
  if (vcase_known(name)) return run_vcase(dev, name);
  if (!strncmp(name, "g_k_", 4)) return run_kcase(dev, name);
  if (!strncmp(name, "g_v_", 4) || !strncmp(name, "g_r_", 4) || !strcmp(name, "g_e_2pso_tex") || !strncmp(name, "g_c_discard", 11)) return run_rcase(dev, name);
  NSError *err = nil;
  id<MTLCommandQueue> q = [dev newCommandQueue];
  id<MTLLibrary> lib = [dev newLibraryWithSource:[@"#include <metal_stdlib>\nusing namespace metal;\n" stringByAppendingString:kSrc] options:nil error:&err];
  if (!lib) { SCN(@"LIBRARY FAILED: %@", err); return 3; }
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
  id<MTLTexture> color = [dev newTextureWithDescriptor:td]; if (!color) { SCN(@"target alloc failed"); return 6; }
  describe_tex(@"color0", color);
  id<MTLRenderPipelineState> pso = mkpso(dev, lib, @"vs_g", @"fs_one");
  id<MTLRenderPipelineState> pso2 = mkpso(dev, lib, @"vs_g", @"fs_mixed");
  if (!pso || !pso2) return 4;
  archive_save();

  float V[16][4]; quad_verts(V);
  id<MTLBuffer> vb = [dev newBufferWithBytes:V length:sizeof V options:MTLResourceStorageModeShared]; describe_buf(@"vertex", vb);
  F4 RED = col8(255, 0, 0), GRN = col8(0, 255, 0), BLU = col8(0, 0, 255), YEL = col8(255, 255, 0);
  int fails = 0;
  Ex bg = {1, 1, {CLR[0], CLR[1], CLR[2], 255}, "background"};
  NSData *img = nil;

  if (!strcmp(name, "g_a_load_1cb") || !strcmp(name, "g_a_load_2cb")) {
    BOOL two = !strcmp(name, "g_a_load_2cb");
    float A[3][4] = {{-0.9f, -0.9f, 0.5f, 1}, {0.9f, -0.9f, 0.5f, 1}, {-0.9f, 0.9f, 0.5f, 1}};   // lower-left half: x + y <= 0
    float B[3][4] = {{-0.6f, -0.6f, 0.5f, 1}, {0.6f, -0.6f, 0.5f, 1}, {0.0f, 0.6f, 0.5f, 1}};    // overlaps A, reaches outside it
    id<MTLBuffer> ba = [dev newBufferWithBytes:A length:sizeof A options:MTLResourceStorageModeShared];
    id<MTLBuffer> bb = [dev newBufferWithBytes:B length:sizeof B options:MTLResourceStorageModeShared];
    describe_buf(@"triA", ba); describe_buf(@"triB", bb);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rpass(color, MTLLoadActionClear)];
    [e setRenderPipelineState:pso]; [e setVertexBuffer:ba offset:0 atIndex:0]; [e setFragmentBytes:&RED length:16 atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
    SCN(@"PASS1 loadAction=Clear storeAction=Store draw triA red");
    if (two) { if ((rc = commit_wait(cb, "arm-commit-pass1"))) return rc; save_tex(@"p1", color); cb = [q commandBuffer]; }
    e = [cb renderCommandEncoderWithDescriptor:rpass(color, MTLLoadActionLoad)];
    [e setRenderPipelineState:pso]; [e setVertexBuffer:bb offset:0 atIndex:0]; [e setFragmentBytes:&GRN length:16 atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
    SCN(@"PASS2 loadAction=Load storeAction=Store draw triB green");
    if ((rc = commit_wait(cb, two ? "arm-commit-pass2" : "arm-commit"))) return rc;
    img = save_tex(@"color0", color);
    int ax, ay, bx, by, ox, oy, gx, gy;
    pix(-0.7f, -0.7f, &ax, &ay); pix(0.0f, 0.4f, &bx, &by); pix(-0.2f, -0.3f, &ox, &oy); pix(0.7f, 0.7f, &gx, &gy);
    Ex ex[4] = {{ax, ay, {255, 0, 0, 255}, "A only (loaded from pass 1)"}, {bx, by, {0, 255, 0, 255}, "B only"}, {ox, oy, {0, 255, 0, 255}, "overlap (B over A)"},
                {gx, gy, {CLR[0], CLR[1], CLR[2], 255}, "untouched background (loaded clear colour)"}};
    fails = check(img, ex, 4);
  } else if (!strcmp(name, "g_c_fsbytes") || !strcmp(name, "g_c_fsbuf") || !strcmp(name, "g_c_fsbuf_off") || !strcmp(name, "g_c_fsmixed")) {
    float T[3][4] = {{-0.8f, -0.8f, 0.5f, 1}, {0.8f, -0.8f, 0.5f, 1}, {0.0f, 0.8f, 0.5f, 1}};
    id<MTLBuffer> tb = [dev newBufferWithBytes:T length:sizeof T options:MTLResourceStorageModeShared]; describe_buf(@"vertex", tb);
    F4 tint = col8(200, 100, 50), decoy = col8(255, 0, 255);
    typedef struct { float col[4]; uint32_t mode; float scale; float pad[2]; } U2;
    id<MTLBuffer> ub = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
    memset(ub.contents, 0, 1024);
    int want[4] = {200, 100, 50, 255};
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rpass(color, MTLLoadActionClear)];
    [e setVertexBuffer:tb offset:0 atIndex:0];
    if (!strcmp(name, "g_c_fsbytes")) { [e setRenderPipelineState:pso]; [e setFragmentBytes:&tint length:16 atIndex:0]; SCN(@"FRAGMENT setFragmentBytes len 16 index 0 value 200/255 100/255 50/255 1"); }
    else if (!strcmp(name, "g_c_fsbuf")) { memcpy(ub.contents, &tint, 16); describe_buf(@"uniform", ub); [e setRenderPipelineState:pso]; [e setFragmentBuffer:ub offset:0 atIndex:0]; SCN(@"FRAGMENT setFragmentBuffer offset 0 index 0 value 200/255 100/255 50/255 1"); }
    else if (!strcmp(name, "g_c_fsbuf_off")) { memcpy(ub.contents, &decoy, 16); memcpy((uint8_t *)ub.contents + 256, &tint, 16); describe_buf(@"uniform", ub); [e setRenderPipelineState:pso]; [e setFragmentBuffer:ub offset:256 atIndex:0]; SCN(@"FRAGMENT setFragmentBuffer offset 256 index 0 (decoy magenta at 0) value 200/255 100/255 50/255 1"); }
    else {
      F4 a = {{0.5f, 0.5f, 0.0f, 1.0f}}; U2 u = {{0.25f, 0.5f, 0.75f, 1.0f}, 1u, 0.5f, {0, 0}}; U2 ud = {{1, 0, 1, 1}, 0u, 9.0f, {0, 0}};
      memcpy(ub.contents, &ud, sizeof ud); memcpy((uint8_t *)ub.contents + 256, &u, sizeof u); describe_buf(@"uniform", ub);
      [e setRenderPipelineState:pso2]; [e setFragmentBytes:&a length:16 atIndex:0]; [e setFragmentBuffer:ub offset:256 atIndex:1];
      SCN(@"FRAGMENT bytes idx0 float4 0.5 0.5 0 1; buffer idx1 off 256 struct {col .25 .5 .75 1, mode 1, scale .5}: out = a.rgb*scale + col.rgb");
      want[0] = 128; want[1] = 191; want[2] = 191;   // 0.5, 0.75, 0.75 of 255 (+-1)
    }
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
    if ((rc = commit_wait(cb, "arm-commit"))) return rc;
    img = save_tex(@"color0", color);
    int cx, cy; pix(0.0f, -0.8f / 3.0f, &cx, &cy);   // centroid of T: (0, -0.2667)
    Ex ex[2] = {{cx, cy, {want[0], want[1], want[2], 255}, "triangle colour from the fragment argument"}, bg};
    fails = check(img, ex, 2);
  } else if (!strcmp(name, "g_e_multidraw")) {
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rpass(color, MTLLoadActionClear)];
    [e setRenderPipelineState:pso];
    // draw 0: offset 0, start 0 -> V0..2 (TL, red)
    [e setVertexBuffer:vb offset:0 atIndex:0]; [e setFragmentBytes:&RED length:16 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    // draw 1: offset 48 (3 vertices), start 0 -> V3..5 (TR, green); only the offset and the bytes change
    [e setVertexBufferOffset:48 atIndex:0]; [e setFragmentBytes:&GRN length:16 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    // draw 2: offset 0, start 6 -> V6..8 (BL, blue); only start, offset and bytes change
    [e setVertexBufferOffset:0 atIndex:0]; [e setFragmentBytes:&BLU length:16 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:6 vertexCount:3];
    // draw 3: offset 80 (5 vertices), start 4 -> V9..11 (BR, yellow)
    [e setVertexBufferOffset:80 atIndex:0]; [e setFragmentBytes:&YEL length:16 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:4 vertexCount:3];
    [e endEncoding];
    SCN(@"DRAWS 4: (vboff,start,colour) = (0,0,red) (48,0,green) (0,6,blue) (80,4,yellow)");
    if ((rc = commit_wait(cb, "arm-commit"))) return rc;
    img = save_tex(@"color0", color);
    int c[4][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 0, 255}}; Ex ex[5]; int n = 0; const char *w[4] = {"draw0 TL", "draw1 TR", "draw2 BL", "draw3 BR"};
    for (int k = 0; k < 4; k++) { Ex x = {0, 0, {c[k][0], c[k][1], c[k][2], c[k][3]}, w[k]}; quad_centroid(k, &x.x, &x.y); ex[n++] = x; }
    ex[n++] = bg;
    fails = check(img, ex, n);
  } else if (!strcmp(name, "g_e_multidraw_idx")) {
    uint16_t I[16] = {0, 1, 2, 10, 11, 12, 20, 21, 22, 30, 31, 32, 0, 0, 0, 0};
    id<MTLBuffer> ib = [dev newBufferWithBytes:I length:sizeof I options:MTLResourceStorageModeShared]; describe_buf(@"index", ib);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rpass(color, MTLLoadActionClear)];
    [e setRenderPipelineState:pso]; [e setVertexBuffer:vb offset:0 atIndex:0];
    // draw 0: ibOff 0 {0,1,2} base 0 -> V0..2
    [e setFragmentBytes:&RED length:16 atIndex:0];
    [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 instanceCount:1 baseVertex:0 baseInstance:0];
    // draw 1: ibOff 6 {10,11,12} base -7 -> V3..5
    [e setFragmentBytes:&GRN length:16 atIndex:0];
    [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:6 instanceCount:1 baseVertex:-7 baseInstance:0];
    // draw 2: ibOff 12 {20,21,22} base -14 -> V6..8
    [e setFragmentBytes:&BLU length:16 atIndex:0];
    [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:12 instanceCount:1 baseVertex:-14 baseInstance:0];
    // draw 3: vertex buffer offset 32 (2 vertices), ibOff 18 {30,31,32} base -23 -> 2 + 7..9 = V9..11
    [e setVertexBufferOffset:32 atIndex:0]; [e setFragmentBytes:&YEL length:16 atIndex:0];
    [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:18 instanceCount:1 baseVertex:-23 baseInstance:0];
    [e endEncoding];
    SCN(@"DRAWS 4 indexed: (ibOff,baseVertex,vboff,colour) = (0,0,0,red) (6,-7,0,green) (12,-14,0,blue) (18,-23,32,yellow)");
    if ((rc = commit_wait(cb, "arm-commit"))) return rc;
    img = save_tex(@"color0", color);
    int c[4][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 0, 255}}; Ex ex[5]; int n = 0; const char *w[4] = {"draw0 TL", "draw1 TR", "draw2 BL", "draw3 BR"};
    for (int k = 0; k < 4; k++) { Ex x = {0, 0, {c[k][0], c[k][1], c[k][2], c[k][3]}, w[k]}; quad_centroid(k, &x.x, &x.y); ex[n++] = x; }
    ex[n++] = bg;
    fails = check(img, ex, n);
  } else if (!strcmp(name, "g_e_fsbuf_offs")) {
    id<MTLBuffer> ub = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared]; memset(ub.contents, 0, 1024);
    memcpy((uint8_t *)ub.contents + 0, &RED, 16); memcpy((uint8_t *)ub.contents + 256, &GRN, 16); memcpy((uint8_t *)ub.contents + 512, &BLU, 16); describe_buf(@"uniform", ub);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rpass(color, MTLLoadActionClear)];
    [e setRenderPipelineState:pso]; [e setVertexBuffer:vb offset:0 atIndex:0]; [e setFragmentBuffer:ub offset:0 atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e setFragmentBufferOffset:256 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:3 vertexCount:3];
    [e setFragmentBufferOffset:512 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:6 vertexCount:3];
    [e endEncoding];
    SCN(@"DRAWS 3: fragment buffer offset 0 / 256 / 512 = red / green / blue, vertexStart 0 / 3 / 6");
    if ((rc = commit_wait(cb, "arm-commit"))) return rc;
    img = save_tex(@"color0", color);
    int c[3][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}}; Ex ex[4]; int n = 0; const char *w[3] = {"draw0 TL off0", "draw1 TR off256", "draw2 BL off512"};
    for (int k = 0; k < 3; k++) { Ex x = {0, 0, {c[k][0], c[k][1], c[k][2], c[k][3]}, w[k]}; quad_centroid(k, &x.x, &x.y); ex[n++] = x; }
    ex[n++] = bg;
    fails = check(img, ex, n);
  } else { fprintf(stderr, "unknown case %s\n", name); return 1; }
  return fails ? 10 : 0;
}

int main(int argc, char **argv) {
  @autoreleasepool {
    if (argc < 2) { fprintf(stderr, "usage: gapcase <name>|list|listwhy\n"); return 1; }
    if (!strcmp(argv[1], "list")) { for (size_t i = 0; i < NCASES; i++) puts(kCases[i].name); return 0; }
    if (!strcmp(argv[1], "listwhy")) { for (size_t i = 0; i < NCASES; i++) printf("%s\t%s\n", kCases[i].name, kCases[i].why); return 0; }
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) { fprintf(stderr, "no Metal device\n"); return 2; }
    setenv("OBCAP_REGION_MB", "16", 0); setenv("OBCAP_MAXDUMP", "8", 0);   // dump caps read by the interposer (run-all.sh may override)
    SCN(@"device %@ scene %s", dev.name, argv[1]);
    for (size_t i = 0; i < NCASES; i++) if (!strcmp(kCases[i].name, argv[1])) SCN(@"WHY %s", kCases[i].why);
    mark([[@"scene " stringByAppendingString:[NSString stringWithUTF8String:argv[1]]] UTF8String]);
    int rc = run_case(dev, argv[1]);
    SCN(@"RESULT %s rc=%d", argv[1], rc);
    return rc;
  }
}
