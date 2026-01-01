// agxoracle shim: makes the Metal device report another GPU target, so the compiler stack (Metal -> MTLCompilerService -> AGXCompilerCore)
// compiles for that GPU instead of the one in the machine. The device only gets as far as MTLBinaryArchive compile + serialize; nothing
// compiled for the other GPU can run here, so the shim also refuses to let a command buffer commit when AGXORACLE_EXIT is set.
//
//   AGXORACLE_SUB   CPU subtype of the target (default 355 = 0x163 = G17X, the Apple M5 Pro / Max GPU)
//   AGXORACLE_EXIT  _exit(0) right after the first MTLBinaryArchive serializeToURL (for unmodified capture programs such as gapcase);
//                   _exit(8) if a command buffer is committed first
//   AGXORACLE_DEBUG print every query of the target
// Needs MTL_SHADER_CACHE_SIZE=0 in the environment: the on-disk shader cache is keyed per real device arch and would hand back the code
// compiled for the machine's own GPU.
// Use: DYLD_INSERT_LIBRARIES=oracle_interpose.dylib <program>, or #include this file into the host (oracle_host.m).
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <unistd.h>
typedef struct { unsigned short major; unsigned char minor, update; } AOVer;
@interface AOTDA : NSObject
@property unsigned cpuType; @property unsigned subType; @property AOVer version; @property unsigned long long driverVersion;
@end
@interface AOArch : NSObject
@property (readonly) int cpuType; @property (readonly) int cpuSubtype; @property (readonly) NSString *revision;
- (instancetype)initWithCPUType:(int)a cpuSubtype:(int)b revision:(NSString *)r;
@end
static unsigned gSub = 355;
static int gDbg;
static id (*origTDA)(id, SEL);
static id (*origArch)(id, SEL);
static id newTDA(id self, SEL _cmd) {
  AOTDA *o = origTDA(self, _cmd);
  if (gDbg) fprintf(stderr, "agxoracle: targetDeviceArchitecture %u -> %u\n", o.subType, gSub);
  AOTDA *n = [[NSClassFromString(@"MTLTargetDeviceArchitecture") alloc] init];
  n.cpuType = o.cpuType; n.subType = gSub; n.version = o.version; n.driverVersion = o.driverVersion; return n;
}
static id newArch(id self, SEL _cmd) {
  AOArch *o = origArch(self, _cmd);
  if (gDbg) fprintf(stderr, "agxoracle: architecture %d -> %u\n", o.cpuSubtype, gSub);
  return [(AOArch *)[NSClassFromString(@"MTLArchitecture") alloc] initWithCPUType:o.cpuType cpuSubtype:(int)gSub revision:o.revision];
}
static void hookSerialize(Class c) {
  unsigned n; Method *ms = class_copyMethodList(c, &n);
  for (unsigned i = 0; i < n; i++) {
    SEL s = method_getName(ms[i]);
    if (strcmp(sel_getName(s), "serializeToURL:error:") == 0) {
      IMP orig = method_getImplementation(ms[i]);
      method_setImplementation(ms[i], imp_implementationWithBlock(^BOOL(id self, NSURL *u, NSError **e) {
        BOOL r = ((BOOL (*)(id, SEL, id, NSError **))orig)(self, s, u, e);
        fprintf(stderr, "agxoracle: serialized %s ok=%d\n", u.fileSystemRepresentation, r); _exit(r ? 0 : 7); }));
    }
  }
  free(ms);
}
static void ao_install(id dev) {
  if (getenv("AGXORACLE_SUB")) gSub = (unsigned)atoi(getenv("AGXORACLE_SUB"));
  gDbg = getenv("AGXORACLE_DEBUG") != NULL;
  Class dc = object_getClass(dev);
  Method m = class_getInstanceMethod(dc, NSSelectorFromString(@"targetDeviceArchitecture")); origTDA = (void *)method_getImplementation(m); method_setImplementation(m, (IMP)newTDA);
  m = class_getInstanceMethod(dc, NSSelectorFromString(@"architecture")); origArch = (void *)method_getImplementation(m); method_setImplementation(m, (IMP)newArch);
  if (getenv("AGXORACLE_EXIT")) {
    id ar = [dev newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:nil];
    if (ar) for (Class c = object_getClass(ar); c && c != [NSObject class]; c = class_getSuperclass(c)) hookSerialize(c);
    id cb = [[dev newCommandQueue] commandBuffer];
    Method cm = class_getInstanceMethod(object_getClass(cb), @selector(commit));
    method_setImplementation(cm, imp_implementationWithBlock(^(id self) { fprintf(stderr, "agxoracle: commit before serialize, refusing\n"); _exit(8); }));
  }
}
#ifndef AGXORACLE_NO_CTOR
__attribute__((constructor)) static void ao_init(void) { @autoreleasepool { id dev = MTLCreateSystemDefaultDevice(); if (dev) ao_install(dev); } }
#endif
