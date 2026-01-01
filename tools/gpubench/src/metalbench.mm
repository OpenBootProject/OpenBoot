// gpubench Metal host. Shaders: MSL generated from the same HLSL (dxc -spirv + SPIRV-Cross, see README),
// compiled at run time with newLibraryWithSource (no Xcode needed).  Same scenes and JSON as the D3D12 host.
#import <Metal/Metal.h>
#import <Foundation/Foundation.h>
#include <chrono>
#include <stdexcept>
#include <map>
#include <unistd.h>
#include <mach-o/dyld.h>
#include <sys/stat.h>
#include "common.h"

using namespace gb;

static double now_ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

static std::string g_shaders;

static id<MTLFunction> load_fn(id<MTLDevice> dev, const char* entry) {
    std::string path = g_shaders + "/" + entry + ".msl";
    NSString* src = [NSString stringWithContentsOfFile:[NSString stringWithUTF8String:path.c_str()] encoding:NSUTF8StringEncoding error:nil];
    if (!src) throw std::runtime_error("cannot read " + path);
    NSError* err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    if (!lib) throw std::runtime_error(std::string("MSL compile ") + entry + ": " + [[err localizedDescription] UTF8String]);
    id<MTLFunction> fn = [lib newFunctionWithName:[NSString stringWithUTF8String:entry]];
    if (!fn) throw std::runtime_error(std::string("no function ") + entry);
    return fn;
}

static id<MTLBuffer> buf_from(id<MTLDevice> dev, const void* p, size_t n) {
    return [dev newBufferWithBytes:p length:n options:MTLResourceStorageModeShared];
}

static double run_cb(id<MTLCommandBuffer> cb, double& gpu_ms) {
    [cb commit];
    [cb waitUntilCompleted];
    if ([cb status] != MTLCommandBufferStatusCompleted)
        throw std::runtime_error(std::string("command buffer failed: ") + ([cb error] ? [[[cb error] localizedDescription] UTF8String] : "?"));
    gpu_ms = ([cb GPUEndTime] - [cb GPUStartTime]) * 1000.0;
    return 0;
}

static Result run_scene(id<MTLDevice> dev, id<MTLCommandQueue> q, const Scene& s, const Opts& o) {
    Result r; r.name = s.name; r.api = "metal"; r.device = [[dev name] UTF8String]; r.w = s.w; r.h = s.h;
    r.unit = s.unit; r.work = s.work;
    int frames = o.frames ? o.frames : s.frames; r.frames = frames;

    Globals g = make_globals(s);
    id<MTLBuffer> cbuf = buf_from(dev, &g, sizeof g);
    std::vector<double> gpu, cpu, wall;

    id<MTLTexture> rt = nil, dt = nil, tex = nil;
    id<MTLBuffer> vbuf = nil, in0 = nil, in1 = nil, outb = nil;
    id<MTLRenderPipelineState> rps = nil;
    id<MTLDepthStencilState> dss = nil;
    id<MTLSamplerState> smp = nil;
    id<MTLComputePipelineState> cp1 = nil, cp2 = nil;
    size_t outBytes = 0;
    const uint32_t n = s.n;

    if (s.kind != K_COMPUTE) {
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:s.w height:s.h mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
        rt = [dev newTextureWithDescriptor:td];
        if (s.depth) {
            MTLTextureDescriptor* dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:s.w height:s.h mipmapped:NO];
            dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
            dt = [dev newTextureWithDescriptor:dd];
            MTLDepthStencilDescriptor* dsd = [MTLDepthStencilDescriptor new];
            dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
            dss = [dev newDepthStencilStateWithDescriptor:dsd];
        }
        outBytes = (size_t)s.w * s.h * 4;
        if (s.kind == K_DRAW) {
            if (s.vdata != VD_NONE) { auto v = make_vertices(s.vdata); vbuf = buf_from(dev, v.data(), v.size() * sizeof(Vtx)); }
            if (s.tex) {
                int tw, th; auto t = make_texture(tw, th);
                MTLTextureDescriptor* xd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:tw height:th mipmapped:NO];
                tex = [dev newTextureWithDescriptor:xd];
                [tex replaceRegion:MTLRegionMake2D(0, 0, tw, th) mipmapLevel:0 withBytes:t.data() bytesPerRow:tw * 4];
                MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
                sd.minFilter = sd.magFilter = s.tex == 2 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
                sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
                sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
                smp = [dev newSamplerStateWithDescriptor:sd];
            }
            MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = load_fn(dev, s.vs); pd.fragmentFunction = load_fn(dev, s.ps);
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            if (s.blend) {
                auto* c = pd.colorAttachments[0];
                c.blendingEnabled = YES; c.rgbBlendOperation = c.alphaBlendOperation = MTLBlendOperationAdd;
                c.sourceRGBBlendFactor = c.sourceAlphaBlendFactor = MTLBlendFactorOne;
                c.destinationRGBBlendFactor = c.destinationAlphaBlendFactor = MTLBlendFactorOne;
            }
            if (s.depth) pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            NSError* err = nil;
            rps = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            if (!rps) throw std::runtime_error(std::string("render pipeline: ") + [[err localizedDescription] UTF8String]);
        }
    } else {
        std::string c1 = s.cs1;
        auto mkc = [&](const char* e) {
            NSError* err = nil;
            id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:load_fn(dev, e) error:&err];
            if (!p) throw std::runtime_error(std::string("compute pipeline: ") + [[err localizedDescription] UTF8String]);
            return p;
        };
        cp1 = mkc(s.cs1); if (s.cs2) cp2 = mkc(s.cs2);
        if (c1 == "cs_saxpy") {
            auto a = make_f0(n), b = make_f1(n);
            in0 = buf_from(dev, a.data(), n * 4); in1 = buf_from(dev, b.data(), n * 4); outBytes = (size_t)n * 4;
        } else if (c1 == "cs_reduce1") {
            auto a = make_u(n); in0 = buf_from(dev, a.data(), n * 4); outBytes = ((size_t)n / 1024 + 1) * 4;
        } else {
            auto a = make_v4(n); in0 = buf_from(dev, a.data(), (size_t)n * 16); outBytes = (size_t)n * 16;
        }
        outb = [dev newBufferWithLength:outBytes options:MTLResourceStorageModeShared];
        memset([outb contents], 0, outBytes);
    }

    for (int f = 0; f < o.warmup + frames; f++) {
        double t0 = now_ms();
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            if (s.kind == K_CLEAR) {
                for (int k = 0; k < s.repeat; k++) {
                    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    bool last = k == s.repeat - 1; float m = last ? 1.0f : 0.5f;
                    rp.colorAttachments[0].clearColor = MTLClearColorMake(CLEAR_SCENE[0] * m, CLEAR_SCENE[1] * m, CLEAR_SCENE[2] * m, 1.0);
                    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                    [e endEncoding];
                }
            } else if (s.kind == K_DRAW) {
                MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(CLEARCOL[0], CLEARCOL[1], CLEARCOL[2], 1.0);
                if (dt) { rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
                          rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0; }
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                [e setRenderPipelineState:rps];
                if (dss) [e setDepthStencilState:dss];
                [e setCullMode:MTLCullModeNone];
                [e setVertexBuffer:cbuf offset:0 atIndex:0]; [e setFragmentBuffer:cbuf offset:0 atIndex:0];
                if (vbuf) [e setVertexBuffer:vbuf offset:0 atIndex:4];
                if (tex) { [e setFragmentTexture:tex atIndex:2]; [e setFragmentSamplerState:smp atIndex:3]; }
                for (int i = 0; i < s.draws; i++) {
                    if (s.draws > 1) { uint32_t dc[4] = {(uint32_t)i, 0, 0, 0}; [e setVertexBytes:dc length:16 atIndex:1]; }
                    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:s.verts instanceCount:s.instances];
                }
                [e endEncoding];
            } else {
                id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
                [e setBuffer:cbuf offset:0 atIndex:0]; [e setBuffer:in0 offset:0 atIndex:4];
                if (in1) [e setBuffer:in1 offset:0 atIndex:6];
                [e setBuffer:outb offset:0 atIndex:5];
                for (int k = 0; k < s.repeat; k++) {
                    [e setComputePipelineState:cp1];
                    if (s.cs2) {
                        [e dispatchThreadgroups:MTLSizeMake(n / 1024, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
                        [e setComputePipelineState:cp2];
                        [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
                    } else [e dispatchThreadgroups:MTLSizeMake((n + 255) / 256, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
                }
                [e endEncoding];
            }
            double t1 = now_ms();
            double gms; run_cb(cb, gms);
            double t2 = now_ms();
            if (f >= o.warmup) { gpu.push_back(gms); cpu.push_back(t1 - t0); wall.push_back(t2 - t0); }
        }
    }

    if (s.kind != K_COMPUTE) {
        id<MTLBuffer> rb = [dev newBufferWithLength:outBytes options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(s.w, s.h, 1)
                   toBuffer:rb destinationOffset:0 destinationBytesPerRow:s.w * 4 destinationBytesPerImage:outBytes];
        [be endEncoding];
        double d; run_cb(cb, d);
        const uint8_t* p = (const uint8_t*)[rb contents];
        r.hash = fnv1a(p, outBytes);
        if (!o.dump.empty()) write_ppm(o.dump + "/" + s.name + ".ppm", p, s.w, s.h);
    } else r.hash = fnv1a([outb contents], outBytes);

    r.expect = expected_hash(s);
    if (r.expect && r.expect != r.hash) { r.ok = false; r.error = "output differs from CPU reference"; }
    r.gpu_med = pct(gpu, 0.5); r.gpu_p95 = pct(gpu, 0.95);
    r.cpu_med = pct(cpu, 0.5); r.cpu_p95 = pct(cpu, 0.95); r.wall_med = pct(wall, 0.5);
    return r;
}

int main(int argc, char** argv) {
    Opts o = parse_args(argc, argv);
    if (o.list) { for (auto& s : scenes()) printf("%s\n", s.name); return 0; }
    char exe[4096]; uint32_t sz = sizeof exe; _NSGetExecutablePath(exe, &sz);
    std::string dir = exe; dir = dir.substr(0, dir.find_last_of('/'));
    g_shaders = o.shaders.empty() ? dir + "/msl" : o.shaders;
    if (!o.dump.empty()) mkdir(o.dump.c_str(), 0755);
    FILE* out = o.out.empty() ? stdout : fopen(o.out.c_str(), "w");
    if (!out) { fprintf(stderr, "cannot open %s\n", o.out.c_str()); return 2; }
    int fails = 0;
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "no Metal device\n"); return 1; }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        fprintf(stderr, "device: %s\n", [[dev name] UTF8String]);
        for (auto& s : scenes()) {
            if (!scene_selected(o, s.name)) continue;
            Result r;
            try { r = run_scene(dev, q, s, o); }
            catch (std::exception& e) { r.name = s.name; r.api = "metal"; r.device = [[dev name] UTF8String]; r.ok = false; r.error = e.what(); fails++; }
            std::string j = to_json(r);
            fprintf(out, "%s\n", j.c_str()); fflush(out);
            fprintf(stderr, "%-18s %s gpu %.3f ms cpu %.3f ms hash %016llx %s\n", r.name.c_str(), r.ok ? "ok  " : "FAIL",
                    r.gpu_med, r.cpu_med, (unsigned long long)r.hash, r.error.c_str());
        }
    }
    return fails ? 1 : 0;
}
