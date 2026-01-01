// Metal compute dispatch. usage: obcap_test [empty|store|args|iota|copy]  (empty/store/args: 1x1x1; iota/copy: 64 threads in one threadgroup)
// Arms the interposer (OBCAP_ARM=1) right before commit so only the submit calls dump memory.
#import <Metal/Metal.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdlib.h>
int main(int argc, char **argv) {
  @autoreleasepool {
    NSString *mode = [NSString stringWithUTF8String:argc > 1 ? argv[1] : "store"];
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) { fprintf(stderr, "no Metal device\n"); return 2; }
    NSLog(@"device %@", dev.name);
    NSString *src =
      @"#include <metal_stdlib>\nusing namespace metal;\n"
      "kernel void k_empty() {}\n"
      "kernel void k_store(device uint *out [[buffer(0)]]) { out[0] = 0x12345678u; }\n"
      "kernel void k_args(device uint *out [[buffer(0)]], constant uint &v [[buffer(1)]]) { out[0] = v; }\n"
      "kernel void k_iota(device uint *out [[buffer(0)]], uint tid [[thread_position_in_grid]]) { out[tid] = tid; }\n"
      "kernel void k_copy(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]], uint tid [[thread_position_in_grid]]) { out[tid] = in[tid]; }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    if (!lib) { NSLog(@"lib error %@", err); return 3; }
    NSString *fn = [mode isEqualToString:@"empty"] ? @"k_empty" : [mode isEqualToString:@"args"] ? @"k_args" : [mode isEqualToString:@"iota"] ? @"k_iota" : [mode isEqualToString:@"copy"] ? @"k_copy" : @"k_store";
    BOOL multi = [mode isEqualToString:@"iota"] || [mode isEqualToString:@"copy"];
    BOOL isCopy = [mode isEqualToString:@"copy"];
    id<MTLFunction> f = [lib newFunctionWithName:fn];
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:f error:&err];
    if (!pso) { NSLog(@"pso error %@", err); return 4; }
    id<MTLBuffer> out = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    memset(out.contents, 0, 4096);
    id<MTLBuffer> inb = nil;
    if (isCopy) { /* source: in[i] = 0x1000 + i */
        inb = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        for (uint32_t i = 0; i < 1024; i++) ((uint32_t *)inb.contents)[i] = 0x1000 + i;
    }
    uint32_t v = 0x0badf00d;
    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:pso];
    if (isCopy) { [e setBuffer:inb offset:0 atIndex:0]; [e setBuffer:out offset:0 atIndex:1]; }
    else if (![mode isEqualToString:@"empty"]) [e setBuffer:out offset:0 atIndex:0];
    if ([mode isEqualToString:@"args"]) [e setBytes:&v length:4 atIndex:1];
    if (multi) [e dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
    else [e dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [e endEncoding];
    // metadata for the diff
    NSLog(@"pso: maxTotalThreadsPerThreadgroup=%lu simdWidth=%lu staticTG=%lu", (unsigned long)pso.maxTotalThreadsPerThreadgroup,
          (unsigned long)pso.threadExecutionWidth, (unsigned long)pso.staticThreadgroupMemoryLength);
    NSLog(@"out buffer CPU %p GPU 0x%llx", out.contents, out.gpuAddress);
    setenv("OBCAP_ARM", "1", 1);   // the submit call(s) now dump all mapped memory
    [cb commit];
    setenv("OBCAP_ARM", "0", 1);
    [cb waitUntilCompleted];
    void (*dump)(const char *) = dlsym(RTLD_DEFAULT, "obcap_dump");
    if (dump) dump("after-complete");
    NSLog(@"status %ld error %@ out[0]=0x%x out[1]=0x%x out[63]=0x%x", (long)cb.status, cb.error, ((uint32_t *)out.contents)[0], ((uint32_t *)out.contents)[1], ((uint32_t *)out.contents)[63]);
  }
  return 0;
}
