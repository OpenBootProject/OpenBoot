// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// DYLD_INSERT_LIBRARIES interposer: logs every IOKit user-client call of the process,
// records IOConnectMapMemory64 mappings, and when armed (env OBCAP_ARM=1, or obcap_dump())
// dumps all mapped regions + the call structs. Own process only.
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/vm_statistics.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#define INTERPOSE(rep, orig) \
  __attribute__((used)) static struct { const void *r; const void *o; } _ip_##orig \
  __attribute__((section("__DATA,__interpose"))) = { (const void *)(unsigned long)&rep, (const void *)(unsigned long)&orig }

#define MAXMAP 4096
#define REGION_CAP (32ull << 20)
static struct { uint64_t addr, size; uint32_t type; } maps[MAXMAP];
static int nmaps;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static int seq, dumpno;
static FILE *logf;

static const char *dir(void) { const char *d = getenv("OBCAP_DIR"); return d ? d : "."; }
static void logopen(void) {
  if (logf) return;
  char p[1024]; mkdir(dir(), 0755);
  snprintf(p, sizeof p, "%s/calls.log", dir());
  logf = fopen(p, "a");
}
static void wfile(const char *name, const void *buf, size_t n) {
  char p[1280]; snprintf(p, sizeof p, "%s/%s", dir(), name);
  FILE *f = fopen(p, "wb"); if (!f) return; fwrite(buf, 1, n, f); fclose(f);
}
static int safe_copy(uint64_t addr, void *dst, uint64_t n) {
  mach_vm_size_t out = 0;
  return mach_vm_read_overwrite(mach_task_self(), addr, n, (mach_vm_address_t)dst, &out) == KERN_SUCCESS && out == n;
}
static void dump_region(const char *tag, uint64_t addr, uint64_t size) {
  if (size > REGION_CAP) size = REGION_CAP;
  void *b = malloc(size); if (!b) return;
  // copy page by page so unreadable holes are zero
  memset(b, 0, size);
  uint64_t got = 0;
  for (uint64_t o = 0; o < size; o += 0x4000) {
    uint64_t n = size - o < 0x4000 ? size - o : 0x4000;
    if (safe_copy(addr + o, (char *)b + o, n)) got += n;
  }
  char nm[256]; snprintf(nm, sizeof nm, "d%03d/%s-%012llx-%llx.bin", dumpno, tag, addr, size);
  wfile(nm, b, size);
  free(b);
}
void obcap_dump(const char *label) {
  pthread_mutex_lock(&mu);
  if (dumpno >= 4) { pthread_mutex_unlock(&mu); return; }  // cap: first 4 dumps
  logopen();
  char sub[1100]; snprintf(sub, sizeof sub, "%s/d%03d", dir(), dumpno); mkdir(sub, 0755);
  if (logf) { fprintf(logf, "DUMP d%03d %s (seq %d), %d mapped regions\n", dumpno, label ? label : "", seq, nmaps); fflush(logf); }
  for (int i = 0; i < nmaps; i++) dump_region("iomap", maps[i].addr, maps[i].size);
  // plus every VM_MEMORY_IOKIT-tagged region not already covered
  mach_vm_address_t a = 0;
  for (;;) {
    mach_vm_size_t sz = 0; natural_t depth = 0; vm_region_submap_info_data_64_t info; mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
    if (mach_vm_region_recurse(mach_task_self(), &a, &sz, &depth, (vm_region_recurse_info_t)&info, &cnt) != KERN_SUCCESS) break;
    if (info.is_submap) { a += 0; depth++; /* ignore submaps */ a += sz; continue; }
    if ((info.protection & VM_PROT_READ) && info.user_tag != VM_MEMORY_MALLOC_LARGE && info.user_tag != VM_MEMORY_STACK && sz >= 0x4000 && sz <= (64ull<<20)) {
      int dup = 0; for (int i = 0; i < nmaps; i++) if (maps[i].addr <= a && a < maps[i].addr + maps[i].size) dup = 1;
      if (!dup) dump_region("iokit", a, sz);
    }
    a += sz;
  }
  dumpno++;
  pthread_mutex_unlock(&mu);
}

static void note(const char *name, io_connect_t c, uint32_t sel, const uint64_t *in, uint32_t nin,
                 const void *sin, size_t nsin, const uint64_t *out, uint32_t *nout, const void *sout, size_t nsout, kern_return_t kr) {
  pthread_mutex_lock(&mu);
  logopen();
  int s = seq++;
  if (logf) {
    fprintf(logf, "#%d %s conn=%u sel=%u kr=0x%x in[%u]=", s, name, c, sel, kr, nin);
    for (uint32_t i = 0; in && i < nin; i++) fprintf(logf, "%llx ", in[i]);
    fprintf(logf, "structin=%zu structout=%zu", nsin, nsout);
    if (out && nout) { fprintf(logf, " out[%u]=", *nout); for (uint32_t i = 0; i < *nout; i++) fprintf(logf, "%llx ", out[i]); }
    fprintf(logf, "\n"); fflush(logf);
  }
  char nm[200];
  if (sin && nsin) { snprintf(nm, sizeof nm, "call%04d-%s-sel%u.in.bin", s, name, sel); wfile(nm, sin, nsin); }
  if (sout && nsout) { snprintf(nm, sizeof nm, "call%04d-%s-sel%u.out.bin", s, name, sel); wfile(nm, sout, nsout); }
  pthread_mutex_unlock(&mu);
}
static int armed(void) { const char *a = getenv("OBCAP_ARM"); return a && a[0] == '1'; }

static kern_return_t my_CM(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t nin, const void *sin, size_t nsin,
                           uint64_t *out, uint32_t *nout, void *sout, size_t *nsout) {
  int arm = armed();
  if (arm) obcap_dump("before-call");   // memory state as the driver submits it
  size_t so = nsout ? *nsout : 0;
  kern_return_t kr = IOConnectCallMethod(c, sel, in, nin, sin, nsin, out, nout, sout, nsout);
  note("CallMethod", c, sel, in, nin, sin, nsin, out, nout, sout, so, kr);
  return kr;
}
static kern_return_t my_CSM(mach_port_t c, uint32_t sel, const void *sin, size_t nsin, void *sout, size_t *nsout) {
  int arm = armed();
  if (arm) obcap_dump("before-call");
  size_t so = nsout ? *nsout : 0;
  kern_return_t kr = IOConnectCallStructMethod(c, sel, sin, nsin, sout, nsout);
  note("StructMethod", c, sel, NULL, 0, sin, nsin, NULL, NULL, sout, so, kr);
  return kr;
}
static kern_return_t my_CScM(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t *nout) {
  kern_return_t kr = IOConnectCallScalarMethod(c, sel, in, nin, out, nout);
  note("ScalarMethod", c, sel, in, nin, NULL, 0, out, nout, NULL, 0, kr);
  return kr;
}
static kern_return_t my_CAM(mach_port_t c, uint32_t sel, mach_port_t wp, uint64_t *ref, uint32_t nref,
                            const uint64_t *in, uint32_t nin, const void *sin, size_t nsin,
                            uint64_t *out, uint32_t *nout, void *sout, size_t *nsout) {
  int arm = armed();
  if (arm) obcap_dump("before-call");
  size_t so = nsout ? *nsout : 0;
  kern_return_t kr = IOConnectCallAsyncMethod(c, sel, wp, ref, nref, in, nin, sin, nsin, out, nout, sout, nsout);
  note("AsyncMethod", c, sel, in, nin, sin, nsin, out, nout, sout, so, kr);
  return kr;
}
static kern_return_t my_CASM(mach_port_t c, uint32_t sel, mach_port_t wp, uint64_t *ref, uint32_t nref,
                             const void *sin, size_t nsin, void *sout, size_t *nsout) {
  int arm = armed();
  if (arm) obcap_dump("before-call");
  size_t so = nsout ? *nsout : 0;
  kern_return_t kr = IOConnectCallAsyncStructMethod(c, sel, wp, ref, nref, sin, nsin, sout, nsout);
  note("AsyncStructMethod", c, sel, NULL, 0, sin, nsin, NULL, NULL, sout, so, kr);
  return kr;
}
static kern_return_t my_Map(io_connect_t c, uint32_t type, task_port_t t, mach_vm_address_t *addr, mach_vm_size_t *size, IOOptionBits opt) {
  kern_return_t kr = IOConnectMapMemory64(c, type, t, addr, size, opt);
  pthread_mutex_lock(&mu);
  logopen();
  if (kr == KERN_SUCCESS && nmaps < MAXMAP) { maps[nmaps].addr = *addr; maps[nmaps].size = *size; maps[nmaps].type = type; nmaps++; }
  if (logf) { fprintf(logf, "MAP conn=%u type=%u kr=0x%x addr=%llx size=%llx\n", c, type, kr, kr ? 0 : *addr, kr ? 0 : *size); fflush(logf); }
  pthread_mutex_unlock(&mu);
  return kr;
}
static kern_return_t my_Unmap(io_connect_t c, uint32_t type, task_port_t t, mach_vm_address_t addr) {
  pthread_mutex_lock(&mu);
  for (int i = 0; i < nmaps; i++) if (maps[i].addr == addr) { maps[i] = maps[--nmaps]; break; }
  pthread_mutex_unlock(&mu);
  return IOConnectUnmapMemory64(c, type, t, addr);
}
INTERPOSE(my_CM, IOConnectCallMethod);
INTERPOSE(my_CSM, IOConnectCallStructMethod);
INTERPOSE(my_CScM, IOConnectCallScalarMethod);
INTERPOSE(my_CAM, IOConnectCallAsyncMethod);
INTERPOSE(my_CASM, IOConnectCallAsyncStructMethod);
INTERPOSE(my_Map, IOConnectMapMemory64);
INTERPOSE(my_Unmap, IOConnectUnmapMemory64);

#define TRAPSIG(n, ...) 
static kern_return_t my_T6(mach_port_t c, uint32_t idx, uintptr_t p1, uintptr_t p2, uintptr_t p3, uintptr_t p4, uintptr_t p5, uintptr_t p6) {
  if (armed()) obcap_dump("before-trap6");
  kern_return_t kr = IOConnectTrap6(c, idx, p1, p2, p3, p4, p5, p6);
  pthread_mutex_lock(&mu); logopen();
  if (logf) { fprintf(logf, "TRAP6 conn=%u idx=%u p=%lx %lx %lx %lx %lx %lx kr=0x%x\n", c, idx, p1, p2, p3, p4, p5, p6, kr); fflush(logf); }
  pthread_mutex_unlock(&mu);
  return kr;
}
INTERPOSE(my_T6, IOConnectTrap6);
