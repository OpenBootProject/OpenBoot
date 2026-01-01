// agxoracle host (runs on the M1, compile only): reads a jobs file, compiles every job's pipelines for the G17X target with Apple's own
// compiler stack and writes <outdir>/<job>/pipelines.metallib (same container as the M5 gapkit captures) + result.json.
// usage: MTL_SHADER_CACHE_SIZE=0 oracle_host <jobsdir> <outdir>         jobsdir/jobs.json = [{name, msl, fast, lang, pipelines:[...]}]
//   pipeline: {kind:"compute", function}  |  {kind:"render", vertex, fragment?, colors:[fmt], depth?, vattrs:[{i, fmt}]}   (function names are in the job's msl)
#define AGXORACLE_NO_CTOR 1
#include "oracle_interpose.m"

static NSDictionary *pixfmt(void) {
  static NSDictionary *d; static dispatch_once_t o; dispatch_once(&o, ^{ d = @{
    @"RGBA8Unorm": @(MTLPixelFormatRGBA8Unorm), @"RGBA8Unorm_sRGB": @(MTLPixelFormatRGBA8Unorm_sRGB), @"BGRA8Unorm": @(MTLPixelFormatBGRA8Unorm),
    @"BGRA8Unorm_sRGB": @(MTLPixelFormatBGRA8Unorm_sRGB), @"RGBA16Float": @(MTLPixelFormatRGBA16Float), @"RGBA32Float": @(MTLPixelFormatRGBA32Float),
    @"RG16Float": @(MTLPixelFormatRG16Float), @"RG32Float": @(MTLPixelFormatRG32Float), @"R16Float": @(MTLPixelFormatR16Float), @"R32Float": @(MTLPixelFormatR32Float),
    @"R8Unorm": @(MTLPixelFormatR8Unorm), @"RG8Unorm": @(MTLPixelFormatRG8Unorm), @"RGB10A2Unorm": @(MTLPixelFormatRGB10A2Unorm),
    @"RG11B10Float": @(MTLPixelFormatRG11B10Float), @"R32Uint": @(MTLPixelFormatR32Uint), @"RG32Uint": @(MTLPixelFormatRG32Uint),
    @"RGBA32Uint": @(MTLPixelFormatRGBA32Uint), @"RGBA16Uint": @(MTLPixelFormatRGBA16Uint), @"RGBA8Uint": @(MTLPixelFormatRGBA8Uint),
    @"R32Sint": @(MTLPixelFormatR32Sint), @"RG32Sint": @(MTLPixelFormatRG32Sint), @"RGBA32Sint": @(MTLPixelFormatRGBA32Sint),
    @"Depth32Float": @(MTLPixelFormatDepth32Float), @"Depth32Float_Stencil8": @(MTLPixelFormatDepth32Float_Stencil8), @"Invalid": @(MTLPixelFormatInvalid)}; });
  return d;
}
static NSDictionary *vtxfmt(void) {
  static NSDictionary *d; static dispatch_once_t o; dispatch_once(&o, ^{ d = @{
    @"float": @[@(MTLVertexFormatFloat), @4], @"float2": @[@(MTLVertexFormatFloat2), @8], @"float3": @[@(MTLVertexFormatFloat3), @12], @"float4": @[@(MTLVertexFormatFloat4), @16],
    @"int": @[@(MTLVertexFormatInt), @4], @"int2": @[@(MTLVertexFormatInt2), @8], @"int3": @[@(MTLVertexFormatInt3), @12], @"int4": @[@(MTLVertexFormatInt4), @16],
    @"uint": @[@(MTLVertexFormatUInt), @4], @"uint2": @[@(MTLVertexFormatUInt2), @8], @"uint3": @[@(MTLVertexFormatUInt3), @12], @"uint4": @[@(MTLVertexFormatUInt4), @16],
    @"half2": @[@(MTLVertexFormatHalf2), @4], @"half4": @[@(MTLVertexFormatHalf4), @8], @"short2": @[@(MTLVertexFormatShort2), @4], @"short4": @[@(MTLVertexFormatShort4), @8],
    @"ushort2": @[@(MTLVertexFormatUShort2), @4], @"ushort4": @[@(MTLVertexFormatUShort4), @8], @"uchar4": @[@(MTLVertexFormatUChar4), @4]}; });
  return d;
}
static MTLLanguageVersion langver(NSString *s) {
  if ([s isEqual:@"2.3"]) return MTLLanguageVersion2_3; if ([s isEqual:@"2.4"]) return MTLLanguageVersion2_4;
  if ([s isEqual:@"3.0"]) return MTLLanguageVersion3_0; if ([s isEqual:@"3.1"]) return MTLLanguageVersion3_1; if ([s isEqual:@"3.2"]) return MTLLanguageVersion3_2;
  return MTLLanguageVersion2_3;
}
static void dumpjson(NSString *p, id o) { [[NSJSONSerialization dataWithJSONObject:o options:NSJSONWritingPrettyPrinted error:nil] writeToFile:p atomically:NO]; }

int main(int argc, char **argv) {
  @autoreleasepool {
    if (argc < 3) { fprintf(stderr, "usage: oracle_host <jobsdir> <outdir>\n"); return 2; }
    NSString *jd = [NSString stringWithUTF8String:argv[1]], *od = [NSString stringWithUTF8String:argv[2]];
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice(); if (!dev) return 2;
    ao_install(dev);
    NSArray *jobs = [NSJSONSerialization JSONObjectWithData:[NSData dataWithContentsOfFile:[jd stringByAppendingPathComponent:@"jobs.json"]] options:0 error:nil];
    if (!jobs) { fprintf(stderr, "bad jobs.json\n"); return 2; }
    int nok = 0;
    for (NSDictionary *job in jobs) @autoreleasepool {
      NSString *name = job[@"name"]; NSString *dir = [od stringByAppendingPathComponent:name];
      [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
      NSMutableDictionary *res = [@{@"name": name, @"ok": @NO} mutableCopy]; NSMutableArray *pres = [NSMutableArray array]; res[@"pipelines"] = pres;
      NSError *err = nil;
      NSString *src = [NSString stringWithContentsOfFile:[jd stringByAppendingPathComponent:job[@"msl"]] encoding:NSUTF8StringEncoding error:&err];
      MTLCompileOptions *co = [MTLCompileOptions new];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
      co.fastMathEnabled = job[@"fast"] ? [job[@"fast"] boolValue] : YES;
#pragma clang diagnostic pop
      co.languageVersion = langver(job[@"lang"]);
      id<MTLLibrary> lib = src ? [dev newLibraryWithSource:src options:co error:&err] : nil;
      if (!lib) { res[@"error"] = [@"library: " stringByAppendingString:err ? err.localizedDescription : @"no source"]; dumpjson([dir stringByAppendingPathComponent:@"result.json"], res); continue; }
      id<MTLBinaryArchive> ar = [dev newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&err];
      if (!ar) { res[@"error"] = [@"archive: " stringByAppendingString:err.localizedDescription]; dumpjson([dir stringByAppendingPathComponent:@"result.json"], res); continue; }
      int added = 0;
      for (NSDictionary *p in job[@"pipelines"]) {
        NSError *pe = nil; BOOL ok = NO;
        if ([p[@"kind"] isEqual:@"compute"]) {
          MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
          d.computeFunction = [lib newFunctionWithName:p[@"function"]];
          ok = d.computeFunction ? [ar addComputePipelineFunctionsWithDescriptor:d error:&pe] : NO;
          if (!d.computeFunction) pe = [NSError errorWithDomain:@"agxoracle" code:1 userInfo:@{NSLocalizedDescriptionKey: [@"no function " stringByAppendingString:p[@"function"]]}];
        } else {
          MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
          d.vertexFunction = [lib newFunctionWithName:p[@"vertex"]];
          if (p[@"fragment"]) d.fragmentFunction = [lib newFunctionWithName:p[@"fragment"]]; else d.rasterizationEnabled = NO;
          NSArray *colors = p[@"colors"]; for (NSUInteger i = 0; i < colors.count; i++) d.colorAttachments[i].pixelFormat = (MTLPixelFormat)[pixfmt()[colors[i]] unsignedIntegerValue];
          if (p[@"depth"]) d.depthAttachmentPixelFormat = (MTLPixelFormat)[pixfmt()[p[@"depth"]] unsignedIntegerValue];
          if ([p[@"depth"] hasSuffix:@"Stencil8"]) d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
          NSArray *va = p[@"vattrs"];
          if (va.count) {
            MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
            for (NSDictionary *a in va) {
              NSArray *f = vtxfmt()[a[@"fmt"]]; int i = [a[@"i"] intValue]; int bi = 30 - i;
              vd.attributes[i].format = (MTLVertexFormat)[f[0] unsignedIntegerValue]; vd.attributes[i].offset = 0; vd.attributes[i].bufferIndex = bi;
              vd.layouts[bi].stride = [f[1] unsignedIntegerValue]; vd.layouts[bi].stepFunction = MTLVertexStepFunctionPerVertex;
            }
            d.vertexDescriptor = vd;
          }
          ok = d.vertexFunction ? [ar addRenderPipelineFunctionsWithDescriptor:d error:&pe] : NO;
          if (!d.vertexFunction) pe = [NSError errorWithDomain:@"agxoracle" code:1 userInfo:@{NSLocalizedDescriptionKey: @"no vertex function"}];
        }
        if (ok) added++;
        [pres addObject:ok ? @{@"ok": @YES} : @{@"ok": @NO, @"error": pe.localizedDescription ?: @"?"}];
      }
      if (added) {
        NSURL *u = [NSURL fileURLWithPath:[dir stringByAppendingPathComponent:@"pipelines.metallib"]];
        // serializeToURL: is not hooked here (AGXORACLE_EXIT unset)
        if ([ar serializeToURL:u error:&err]) { res[@"ok"] = @YES; nok++; } else res[@"error"] = [@"serialize: " stringByAppendingString:err.localizedDescription];
      } else res[@"error"] = @"no pipeline compiled";
      dumpjson([dir stringByAppendingPathComponent:@"result.json"], res);
    }
    fprintf(stderr, "oracle_host: %d of %lu jobs ok\n", nok, (unsigned long)jobs.count);
  }
  return 0;
}
