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
#define REGION_CAP (128ull << 20)
#define MAXDUMP 24
#define MAXHASH 8192
static struct { uint64_t addr, size, h; } hc[MAXHASH];
static int nhc;
static uint64_t fnv(const void *b, uint64_t n) {
  const unsigned char *p = b; uint64_t h = 1469598103934665603ull;
  for (uint64_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
  return h;
}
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
// round 2 (SESSION2.md): sparse file, all-zero 16 KiB pages are skipped (holes read back as zeros, same bytes for every extractor)
static int env_int(const char *name, int d) { const char *v = getenv(name); return v && *v ? atoi(v) : d; }
static void wfile_sparse(const char *name, const void *buf, size_t n) {
  if (!env_int("OBCAP_SPARSE", 1)) { wfile(name, buf, n); return; }
  char p[1280]; snprintf(p, sizeof p, "%s/%s", dir(), name);
  FILE *f = fopen(p, "wb"); if (!f) return;
  const unsigned char *b = buf; size_t o = 0;
  while (o < n) {
    size_t c = n - o < 0x4000 ? n - o : 0x4000; int z = 1;
    for (size_t i = 0; i < c; i += 8) { uint64_t w; size_t k = c - i < 8 ? c - i : 8; w = 0; memcpy(&w, b + o + i, k); if (w) { z = 0; break; } }
    if (!z) { fseeko(f, (off_t)o, SEEK_SET); fwrite(b + o, 1, c, f); }
    o += c;
  }
  fflush(f); if (ftruncate(fileno(f), (off_t)n) != 0) { /* size stays at the last written byte */ }
  fclose(f);
}
// OBCAP_BASELINE=<file with lines "<size hex> <fnv hex>">: regions with the same size and hash as in the baseline scene are not written again
// (listed as BASE in regions-dNNN.txt; unbase.py copies them back from the baseline scene)
static int in_baseline(uint64_t size, uint64_t h) {
  static int loaded; static uint64_t bs[8192], bh[8192]; static int nb;
  if (!loaded) {
    loaded = 1; const char *bf = getenv("OBCAP_BASELINE");
    FILE *f = bf && *bf ? fopen(bf, "r") : NULL;
    if (f) { unsigned long long a, b; while (nb < 8192 && fscanf(f, "%llx %llx", &a, &b) == 2) { bs[nb] = a; bh[nb] = b; nb++; } fclose(f); }
  }
  for (int i = 0; i < nb; i++) if (bs[i] == size && bh[i] == h) return 1;
  return 0;
}
static int safe_copy(uint64_t addr, void *dst, uint64_t n) {
  mach_vm_size_t out = 0;
  return mach_vm_read_overwrite(mach_task_self(), addr, n, (mach_vm_address_t)dst, &out) == KERN_SUCCESS && out == n;
}
static FILE *regf;
// Dumps a region unless its content is unchanged since the last time this (addr,size) was written.
// Unchanged regions are listed in regions.txt as SAME so extract.py keeps the earlier file.
static void dump_region(const char *tag, uint64_t addr, uint64_t size) {
  uint64_t cap = (uint64_t)env_int("OBCAP_REGION_MB", (int)(REGION_CAP >> 20)) << 20;   // round 2: scenes lower this (default 16 MiB, light 4 MiB)
  if (size > cap) size = cap;
  void *b = malloc(size); if (!b) return;
  memset(b, 0, size);              // unreadable holes stay zero
  uint64_t got = 0;
  for (uint64_t o = 0; o < size; o += 0x4000) {
    uint64_t n = size - o < 0x4000 ? size - o : 0x4000;
    if (safe_copy(addr + o, (char *)b + o, n)) got += n;
  }
  uint64_t h = fnv(b, size);
  int same = 0, slot = -1;
  for (int i = 0; i < nhc; i++) if (hc[i].addr == addr && hc[i].size == size) { slot = i; same = hc[i].h == h; break; }
  if (slot < 0 && nhc < MAXHASH) { slot = nhc++; hc[slot].addr = addr; hc[slot].size = size; }
  if (slot >= 0) hc[slot].h = h;
  int base = !same && in_baseline(size, h);
  if (regf) fprintf(regf, "%s %012llx %llx readable=%llx fnv=%016llx %s\n", tag, addr, size, got, h, same ? "SAME" : (base ? "BASE" : "WRITTEN"));
  if (!same && !base) {
    char nm[256]; snprintf(nm, sizeof nm, "d%03d/%s-%012llx-%llx.bin", dumpno, tag, addr, size);
    wfile_sparse(nm, b, size);
  }
  free(b);
}
static int epoch_t4;   // OBCAP_HOLDARM: a before-trap4 dump was taken in the current arm epoch (an epoch ends with the after-complete dump)
void obcap_dump(const char *label) {
  pthread_mutex_lock(&mu);
  // session 3: OBCAP_HOLDARM=1 means the test program keeps OBCAP_ARM=1 from before commit until the job completed (the submit trap may run on a
  // Metal worker thread after commit returned: with the arm switched off right after commit, 64 of 292 round 1/2 scenes lost their before-trap4 dump).
  // In that mode the only "before" dump is the first before-trap4 of the epoch (exempt from the OBCAP_MAXDUMP cap), other before-* labels are skipped.
  int after = label && !strncmp(label, "after", 5), isbefore = label && !strncmp(label, "before", 6), t4 = label && !strncmp(label, "before-trap4", 12);
  int hold = env_int("OBCAP_HOLDARM", 0);
  if (hold) {
    if (isbefore && (!t4 || epoch_t4)) { pthread_mutex_unlock(&mu); return; }
    if (t4) epoch_t4 = 1;
    if (after) epoch_t4 = 0;
  }
  // cap: first OBCAP_MAXDUMP dumps (default MAXDUMP); the dump after the job completed is always taken
  if (dumpno >= env_int("OBCAP_MAXDUMP", MAXDUMP) && !after && !(hold && t4)) { pthread_mutex_unlock(&mu); return; }
  logopen();
  char sub[1100]; snprintf(sub, sizeof sub, "%s/d%03d", dir(), dumpno); mkdir(sub, 0755);
  if (logf) { fprintf(logf, "DUMP d%03d %s (seq %d), %d mapped regions\n", dumpno, label ? label : "", seq, nmaps); fflush(logf); }
  { char rp[1200]; snprintf(rp, sizeof rp, "%s/regions-d%03d.txt", dir(), dumpno); regf = fopen(rp, "w"); }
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
  if (regf) { fclose(regf); regf = NULL; }
  dumpno++;
  pthread_mutex_unlock(&mu);
}

// log a phase marker (the test program calls this through dlsym)
void obcap_mark(const char *label) {
  pthread_mutex_lock(&mu); logopen();
  if (logf) { fprintf(logf, "MARK %s (seq %d)\n", label ? label : "", seq); fflush(logf); }
  pthread_mutex_unlock(&mu);
}
// Every call argument that looks like a readable user pointer: save 0x400 bytes (submit arguments are often
// passed by pointer in trap parameters, not as a struct that IOConnectCall* would record).
static void snap_params(const char *tag, int s, const uint64_t *v, int n) {
  for (int i = 0; i < n; i++) {
    if (v[i] < 0x100000000ull || v[i] > 0x7fffffffffffull) continue;
    unsigned char b[0x400];
    if (!safe_copy(v[i] & ~7ull, b, sizeof b)) continue;
    char nm[200]; snprintf(nm, sizeof nm, "param%04d-%s-p%d-%llx.bin", s, tag, i, (unsigned long long)v[i]);
    wfile(nm, b, sizeof b);
  }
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
  if (in && nin) snap_params(name, s, in, nin > 7 ? 7 : nin);
  char nm[200];
  if (sin && nsin) { snprintf(nm, sizeof nm, "call%04d-%s-sel%u.in.bin", s, name, sel); wfile(nm, sin, nsin); }
  if (sout && nsout) { snprintf(nm, sizeof nm, "call%04d-%s-sel%u.out.bin", s, name, sel); wfile(nm, sout, nsout); }
  pthread_mutex_unlock(&mu);
}
static int armed(void);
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

// IOConnectTrap0..6: the render/compute submit may use the trap fast path (IOGPUCommandQueueSubmitCommandBuffers,
// one command buffer of <= 0x40 argument bytes), which IOConnectCall* never sees.
static void trapnote(const char *name, mach_port_t c, uint32_t idx, const uint64_t *p, int n, kern_return_t kr) {
  pthread_mutex_lock(&mu); logopen();
  int s = seq++;
  if (logf) {
    fprintf(logf, "#%d %s conn=%u idx=%u kr=0x%x p[%d]=", s, name, c, idx, kr, n);
    for (int i = 0; i < n; i++) fprintf(logf, "%llx ", p[i]);
    fprintf(logf, "\n"); fflush(logf);
  }
  snap_params(name, s, p, n);
  pthread_mutex_unlock(&mu);
}
static kern_return_t my_T0(mach_port_t c, uint32_t idx) {
  uint64_t p[7] = {0}; 
  if (armed()) obcap_dump("before-trap0");
  kern_return_t kr = IOConnectTrap0(c, idx);
  trapnote("Trap0", c, idx, p, 0, kr); return kr;
}
INTERPOSE(my_T0, IOConnectTrap0);
static kern_return_t my_T1(mach_port_t c, uint32_t idx, uintptr_t a1) {
  uint64_t p[7] = {0}; p[0]=a1;
  if (armed()) obcap_dump("before-trap1");
  kern_return_t kr = IOConnectTrap1(c, idx, a1);
  trapnote("Trap1", c, idx, p, 1, kr); return kr;
}
INTERPOSE(my_T1, IOConnectTrap1);
static kern_return_t my_T2(mach_port_t c, uint32_t idx, uintptr_t a1, uintptr_t a2) {
  uint64_t p[7] = {0}; p[0]=a1; p[1]=a2;
  if (armed()) obcap_dump("before-trap2");
  kern_return_t kr = IOConnectTrap2(c, idx, a1, a2);
  trapnote("Trap2", c, idx, p, 2, kr); return kr;
}
INTERPOSE(my_T2, IOConnectTrap2);
static kern_return_t my_T3(mach_port_t c, uint32_t idx, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
  uint64_t p[7] = {0}; p[0]=a1; p[1]=a2; p[2]=a3;
  if (armed()) obcap_dump("before-trap3");
  kern_return_t kr = IOConnectTrap3(c, idx, a1, a2, a3);
  trapnote("Trap3", c, idx, p, 3, kr); return kr;
}
INTERPOSE(my_T3, IOConnectTrap3);
static kern_return_t my_T4(mach_port_t c, uint32_t idx, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4) {
  uint64_t p[7] = {0}; p[0]=a1; p[1]=a2; p[2]=a3; p[3]=a4;
  if (armed()) obcap_dump("before-trap4");
  kern_return_t kr = IOConnectTrap4(c, idx, a1, a2, a3, a4);
  trapnote("Trap4", c, idx, p, 4, kr); return kr;
}
INTERPOSE(my_T4, IOConnectTrap4);
static kern_return_t my_T5(mach_port_t c, uint32_t idx, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5) {
  uint64_t p[7] = {0}; p[0]=a1; p[1]=a2; p[2]=a3; p[3]=a4; p[4]=a5;
  if (armed()) obcap_dump("before-trap5");
  kern_return_t kr = IOConnectTrap5(c, idx, a1, a2, a3, a4, a5);
  trapnote("Trap5", c, idx, p, 5, kr); return kr;
}
INTERPOSE(my_T5, IOConnectTrap5);
static kern_return_t my_T6(mach_port_t c, uint32_t idx, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6) {
  uint64_t p[7] = {0}; p[0]=a1; p[1]=a2; p[2]=a3; p[3]=a4; p[4]=a5; p[5]=a6;
  if (armed()) obcap_dump("before-trap6");
  kern_return_t kr = IOConnectTrap6(c, idx, a1, a2, a3, a4, a5, a6);
  trapnote("Trap6", c, idx, p, 6, kr); return kr;
}
INTERPOSE(my_T6, IOConnectTrap6);
