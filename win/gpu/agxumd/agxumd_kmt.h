// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_kmt.h - the one small kernel interface the UMD logic sits on.  Portable C, no Windows headers.
 *
 * Two implementations, linked one at a time:
 *   agxumd_kmt_win.c   uses the callbacks the D3D12 runtime gives the UMD (D3DDDI_DEVICECALLBACKS and
 *                      D3D12DDI_CORELAYER_DEVICECALLBACKS_0050): allocate, map GPU VA, lock, submit, escape.
 *                      Its constructor takes Windows types and lives in agxumd_kmt_win.h.
 *   agxumd_kmt_fake.c  a host fake: allocations are malloc'd, "GPU virtual addresses" are handed out from a
 *                      16 KiB-granular bump allocator, submissions are captured for the tests.
 *
 * All sizes are bytes; every allocation is rounded up to the 16 KiB GPU page size by the implementation.
 * Return values: 0 = success, negative = failure (AGX_KMT_E_*).
 */
#ifndef AGXUMD_KMT_H
#define AGXUMD_KMT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_KMT_OK        0
#define AGX_KMT_E_FAIL   -1
#define AGX_KMT_E_NOMEM  -2
#define AGX_KMT_E_ARG    -3
#define AGX_KMT_E_NOSYS  -4
/* D3D11-PATH D.27: the two refusals of an application allocation that its caller treats differently (agx_heap_alloc): TAKEN = the fixed range overlaps a live resource allocation (no runtime call
 * was made: try another VA); DENIED = the runtime / VidMm refused the allocation itself (pfnAllocateCb: rule 0x33bb, a shared target that may not be CPU-visible: another VA gives the same answer) */
#define AGX_KMT_E_TAKEN  -5
#define AGX_KMT_E_DENIED -6

#define AGX_KMT_ALLOC_CPU_VISIBLE 1u
#define AGX_KMT_ALLOC_PRIMARY     4u   /* DISPLAY.md 2A: a scan-out surface (D3D12 heap flag PRIMARY): agx_alloc_priv AGX_ALLOC_FLAG_PRIMARY and the runtime's PRIMARY allocation flag on VidPN source 0. With either of the two above. */
#define AGX_KMT_ALLOC_GPU_ONLY    2u   /* swap2: never locked; agx_alloc_priv says AGX_ALLOC_FLAG_GPU_ONLY (the KMD's SharedGpuOnly reports it CpuVisible 0). Not with CPU_VISIBLE. */

typedef struct agx_kmt agx_kmt;
typedef struct agx_kmt_ctx agx_kmt_ctx;   /* one GPU context = one D3D12 command queue = one firmware queue */

typedef struct agx_kmt_alloc {
    uint64_t handle;       /* D3DKMT_HANDLE on Windows (opaque otherwise); 0 = invalid */
    uint64_t gpu_va;       /* address in the context's address space (GpuMmu: mapped by pfnMapGpuVirtualAddressCb) */
    uint64_t size;         /* rounded size */
    void *cpu;             /* valid between lock and unlock, NULL otherwise */
    uint32_t flags;
    uint32_t kind;         /* AGX_ALLOC_KIND_* */
    uint32_t map_off;      /* Windows: a fixed-VA allocation is mapped over whole 64 KB pages; the usable range starts this many bytes into the mapping (cpu = locked pointer + map_off) */
    uint32_t held;         /* PERF.md section 7 (PoolMap): cpu is a lock kept across submissions (agx_kmt_lock_held); released by the free, kept by agx_kmt_free_keep */
    uint32_t wr_role;      /* PERF.md section 7 (PoolMap bit 1, generator v1): 1 + the pool role that wrote it last, when only that role's data may be non-zero (0 = not known) */
    uint64_t wr_bytes;     /*   the bytes from the start that role's write may have left non-zero (the rest is zero) */
    uint32_t code_role;    /* PERF.md section 8 (CodeSame): 1 + the program pool role whose bytes [0, code_nd) the kept view holds (the rest zero), 0 = not known */
    uint32_t code_nd;
    uint64_t hkm_res;      /* FEATURES K1: the kernel resource handle pfnAllocateCb returned (0 = none / not known); a shared resource's allocation is freed through it */
} agx_kmt_alloc;

typedef struct agx_kmt_submit_args {
    uint64_t dma_va;           /* GPU VA of the first stream (the "DMA buffer" dxgkrnl tracks) */
    uint32_t dma_length;
    const void *priv;          /* agx_submit blob */
    uint32_t priv_size;
} agx_kmt_submit_args;

/* rt_resource: the runtime's resource handle the allocation belongs to (D3D12 passes one per heap/resource),
 * NULL for allocations the UMD makes for itself (stream buffers, descriptor memory). */
int  agx_kmt_alloc_buffer(agx_kmt *k, uint64_t size, uint32_t kind, uint32_t flags, void *rt_resource, agx_kmt_alloc *out);
/* Same, but the allocation is mapped at exactly gpu_va (16 KiB aligned; 0 is a legal address for the fake).  AGX_KMT_E_ARG for a misaligned address or a
 * wrapping range, AGX_KMT_E_TAKEN when the range overlaps a live allocation (D.27; AGX_KMT_E_FAIL otherwise) or the address space cannot place it there.  The generators use it to put the
 * pass memory at the VAs of the only layout that is proven on hardware (agxgen layout.py: VA 0 table, USC heap at 2^40, ...).
 * AGX UNRESOLVED(win-fixed-va): the Windows implementation passes the address as BaseAddress of pfnMapGpuVirtualAddressCb; that a process address space
 * honours it, and can map VA 0 at all (0 means "any" in that field: refused with AGX_KMT_E_NOSYS), is not shown by any document of ours. */
int  agx_kmt_alloc_buffer_at(agx_kmt *k, uint64_t gpu_va, uint64_t size, uint32_t kind, uint32_t flags, void *rt_resource, agx_kmt_alloc *out);
/* The general form (the two above are wrappers): everything the KMD gets in the allocation private data (agx_alloc_priv, agx_submit_abi.h).  fixed != 0: map at gpu_va.
 * layout / width / height / pitch / format describe the texture inside (all 0 for a buffer). */
typedef struct agx_kmt_alloc_req {
    int fixed;
    uint64_t gpu_va;
    uint64_t size;
    uint32_t kind, flags;                  /* AGX_ALLOC_KIND_*, AGX_KMT_ALLOC_* (also AGX_ALLOC_FLAG_READBACK / UPLOAD are derived from heap_type below) */
    uint32_t layout, width, height, pitch_bytes, format;
    uint32_t heap_type;                    /* 0 default, 1 upload, 2 readback (D3D12 heap type; informational) */
    void *rt_resource;
    uint32_t vidpn_source;                 /* W3: the VidPN source a PRIMARY allocation belongs to (0 = the internal panel); dxgkrnl compares the primary with that source's committed mode */
    uint64_t prefill;                      /* swap2: GPU_ONLY compressed target: AGX_PREFILL_PACK (agx_submit_abi.h) the KMD writes at first residency, else 0 */
} agx_kmt_alloc_req;
int  agx_kmt_alloc_ex(agx_kmt *k, const agx_kmt_alloc_req *req, agx_kmt_alloc *out);
/* D3D11-PATH D.27: 1 when a fixed application request at [gpu_va, gpu_va + size) would be refused AGX_KMT_E_TAKEN (the Windows kmt: the mapped ranges of live resource allocations and opened ones,
 * widened to 64 KB pages; the fake: any live allocation), else 0.  The allocation ladder asks first instead of making the call and logging a refusal. */
int  agx_kmt_va_taken(agx_kmt *k, uint64_t gpu_va, uint64_t size);
/* POOLFIX.md: 1 when [gpu_va, gpu_va + size) (widened to 64 KB pages, a low-window VA at its alias) meets the mapping of a live APPLICATION allocation: a resource (render target, heap of a
 * resource, AGX_ALLOC_KIND_TARGET) or an opened shared one.  UMD-internal pools (parked or placed) do not count.  Generator v1 asks before it places its pools: a pool over a resource would have VidMm
 * remap the resource's pages silently (D3D11-PATH D.9), the resource's GPU writes would land in the pool and its reads would see the pool.  The Windows kmt: the 085 resource table (= agx_kmt_va_taken). */
int  agx_kmt_va_resource(agx_kmt *k, uint64_t gpu_va, uint64_t size);
/* INTEGRATION.md 029 (agxumd_dirty.h): the ranges the CPU may have written since the last take (every lock since then, every allocation still locked), at most cap of them in va[] / size[] (both with
 * room for AGX_DIRTY_MAX = 256 entries). Returns the count (> cap: they did not fit), or -1 when the kmt lost track (no table may be sent). */
int  agx_kmt_dirty_take(agx_kmt *k, uint64_t *va, uint64_t *size, uint32_t cap);
/* PERF.md section 7: the ranges of a take whose submission never reached the kernel, dirty again (agx_dirty_readd) */
void agx_kmt_dirty_readd(agx_kmt *k, uint64_t va, uint64_t size);
/* An allocation another device / process created and the runtime opened here (OpenHeapAndResource): maps the already-open kernel handle into this context's address space at any VA (read/write) and fills
 * *out.  No new allocation exists: agx_kmt_close_opened unmaps the VA again and does NOT free the handle (the runtime owns it).  size = the creator's size_bytes from its agx_alloc_priv. */
int  agx_kmt_open_alloc(agx_kmt *k, uint64_t kmt_handle, uint64_t size, uint32_t kind, uint32_t flags, agx_kmt_alloc *out);
int  agx_kmt_close_opened(agx_kmt *k, agx_kmt_alloc *a);
int  agx_kmt_free(agx_kmt *k, agx_kmt_alloc *a);
/* AGXUMD_DUMP=<dir> (Windows only): at every submit every live GPU allocation + the blob + the notes below are written to <dir>\p<pid>\s<N>\ (M2-PREP 53).  agx_dump_note: one line of the UMD's own view
 * (what the generator placed where), kept until the next submit; a no-op when the knob is off and in the fake. */
void agx_dump_note(const char *fmt, ...);
int  agx_dump_on(void);
void agx_dump_note_reset(void);
/* TLB.md: a DWORD test knob: the environment variable `env` ("0" / "1" ...), else HKLM\SOFTWARE\AgxUmd\<reg> (Windows only), else dflt */
int  agx_kmt_knob(const char *env, const char *reg, int dflt);
/* PERF9 HOMECPU: the CPU the calling thread runs on now (0 on the host); agx_kmt_home_cpu(cpu0): when the thread is on another CPU than cpu0 (the scheduler moved it during the flush: the completion interrupt / KMD work
 * shares cpu0, a 25-30 us stall at the start of the flush on every second tri frame), it is pinned to the CPU it landed on (at most 16 times per process; nothing on the host) */
unsigned agx_kmt_cpu_now(void);
void agx_kmt_home_cpu(unsigned cpu0);
/* INTEGRATION.md 066: the switches kept on hardware are built-in defaults; the environment (AGXUMD_*) or HKLM\SOFTWARE\AgxUmd only overrides them, 0 turns one off.
 * The registry state of every hardware pass from 063 back to 045 (PERF.md 13.6 step 1) plus Busy 1 (M2-PREP 90). */
#define AGXUMD_DEF_COMPUTEBATCH 1   /* M2-PREP 78 */
#define AGXUMD_DEF_ASYNC        1   /* AsyncSubmit: M2-PREP 78 (no gain alone, left on; every later hardware regression ran with it; Busy bit 1 needs it) */
#define AGXUMD_DEF_RENDERSCOPE  1   /* M2-PREP 73 (needs the KMD CacheScope bit 1, default 7) */
#define AGXUMD_DEF_COMPUTESCOPE 1   /* M2-PREP 81 */
#define AGXUMD_DEF_GENFAST      15  /* M2-PREP 81 (1), 83 (3 / 7 / 15) */
#define AGXUMD_DEF_POOLMAP      3   /* M2-PREP 81 */
#define AGXUMD_DEF_GENARENA     1   /* M2-PREP 83 */
#define AGXUMD_DEF_RENDERDEFER  3   /* M2-PREP 83, real since Busy 1 (M2-PREP 90); DEF219: bit 1 (NP-S1: swapchain-window / own-VA targets too) joins with the KMD LazyInval 7 default (NP-M120 arm B); RenderDefer 1 = the 218 behaviour */
#define AGXUMD_DEF_CODESAME     1   /* M2-PREP 83 (with the KMD IcacheSkip 1, default 1) */
#define AGXUMD_DEF_CLEARHIST    7   /* M2-PREP 89 (inert without the dual packs: hist_form needs g->dual) */
#define AGXUMD_DEF_BUSY         1   /* M2-PREP 90: bit 0 (settle escape through the adapter handle); bit 1 AsyncDeep not kept */
/* 028: free that may park a fixed-VA agx_kmt_alloc_buffer_at allocation for reuse (contents are then stale: callers clear what they rely on to be zero) */
int  agx_kmt_free_keep(agx_kmt *k, agx_kmt_alloc *a);
int  agx_kmt_lock(agx_kmt *k, agx_kmt_alloc *a, void **cpu);
int  agx_kmt_unlock(agx_kmt *k, agx_kmt_alloc *a);
/* PERF.md section 7 (UMD switch PoolMap bit 0): a CPU view kept across submissions. The first call locks (one Lock2; the whole allocation is CPU-written until the next dirty take, as after a lock +
 * unlock), later calls return the kept pointer without a kernel call and mark nothing: the caller names what it writes with agx_kmt_note_written. The view stays until agx_kmt_free; agx_kmt_free_keep
 * parks it with the allocation, and agx_kmt_alloc_buffer_at hands it out again with it. Never mixed with agx_kmt_lock / unlock on the same allocation. */
int  agx_kmt_lock_held(agx_kmt *k, agx_kmt_alloc *a, void **cpu);
/* [va, va + len) was written by the CPU through a held view: dirty until the next take */
void agx_kmt_note_written(agx_kmt *k, uint64_t va, uint64_t len);
/* Make a set of allocations resident (WDDM residency). Returns 0, or AGX_KMT_E_PENDING when the work is
 * queued: *paging_fence is then the paging fence to wait for. */
#define AGX_KMT_E_PENDING 1
int  agx_kmt_make_resident(agx_kmt *k, void *rt_paging_queue, const uint64_t *handles, uint32_t count, uint64_t *paging_fence);
int  agx_kmt_evict(agx_kmt *k, const uint64_t *handles, uint32_t count);
/* D3D11-UMD-NOTES.md N1.3: wait on the CPU for the paging fence an agx_kmt_make_resident returned AGX_KMT_E_PENDING for.  AGX_KMT_OK, or an error after the bounded wait (the fake returns OK at once) */
int  agx_kmt_wait_paging(agx_kmt *k, uint64_t paging_fence);
/* rt_queue: the runtime's command queue handle (D3D12DDI_HRTCOMMANDQUEUE.handle). usc_exec_base is fixed for
 * the life of the context and must equal agx_submit_hdr.usc_exec_base of every submission on it. */
int  agx_kmt_ctx_create(agx_kmt *k, void *rt_queue, uint64_t usc_exec_base, agx_kmt_ctx **out);
/* AVD-WDDM.md B2: the same on another engine node (1 = the AVD video-decode node of agxkmd B1; NodeOrdinal of the context) */
int  agx_kmt_ctx_create_node(agx_kmt *k, void *rt_queue, uint32_t node, uint64_t usc_exec_base, agx_kmt_ctx **out);
/* AVD-WDDM.md B2: one node-1 submission (the job in the private data, a dummy DMA buffer): SubmitCommandCb only, no completion-word wait (the node-1 KMD
 * completes through dxgkrnl's fences, which the runtime waits on) */
int  agx_kmt_submit_raw(agx_kmt *k, agx_kmt_ctx *c, const agx_kmt_submit_args *args);
void agx_kmt_ctx_destroy(agx_kmt *k, agx_kmt_ctx *c);
/* agx-p1: the OS handle of the context (the HANDLE pfnCreateContextVirtualCb returned; the fake returns the context itself): what list3d.pfnPresent reports in D3D12DDI_PRESENT_CONTEXTS_0051.hContext */
void *agx_kmt_ctx_os_handle(const agx_kmt_ctx *c);
/* KFIX.md: the OS handle of the device's blt-present context (made on first use with pfnCreateContextCb: NOT GPU-VA, no render instance in the KMD), NULL when it cannot be made.
 * dxgkrnl acquires a kernel DMA buffer for every Blt Present before DxgkDdiPresent, from the context's DMA pool; VidMm cannot build that pool for a GPU-VA context on this adapter (no aperture
 * segment: dxgmms2 28000 rva bf5e8 dereferences the NULL VIDMM_ALLOC at +0x38, bugcheck 0x3B), and builds it in contiguous memory for a non-VA one. Flip presents stay on the render context. */
void *agx_kmt_present_ctx(agx_kmt *k);
/* RIBBON-SYNC SYNCTOKEN: the WDDM 2.1.2 sync token of pfnAcquireResource (release 0: a GPU wait on the runtime's tracked fence before the next submission) / pfnReleaseResource (release 1: a GPU signal
 * after the preceding submission): pfnAcquireResourceCb / pfnReleaseResourceCb {token, 1, &ctx_os_handle} on the device's render context.  0 = done, negative = no such callback / the callback failed. */
int agx_kmt_sync_token(agx_kmt *k, void *ctx_os_handle, void *token, int release);
/* Returns the fence value the submission will signal in *fence_value (monotonic per context). */
int  agx_kmt_submit(agx_kmt *k, agx_kmt_ctx *c, const agx_kmt_submit_args *args, uint64_t *fence_value);
/* PERF.md section 6 (UMD switch AsyncSubmit): the same submission without the completion wait; at most ONE may be in flight: the caller waits for it (agx_kmt_wait_fence) before the next submission
 * and before the CPU touches memory the job uses.  agx_kmt_completed_fence sees it complete without waiting. */
int  agx_kmt_submit_nowait(agx_kmt *k, agx_kmt_ctx *c, const agx_kmt_submit_args *args, uint64_t *fence_value);
/* waits (bounded, the kernel wait or the spin of agx_kmt_submit) until fence_value is complete; AGX_KMT_OK at once when it already is */
int  agx_kmt_wait_fence(agx_kmt *k, uint64_t fence_value);
int  agx_kmt_escape(agx_kmt *k, const void *in, uint32_t in_size, void *out, uint32_t out_size);
/* PERF.md section 8 (UMD switch RenderDefer): 1 when the KMD knows the settle escape (probed once with an empty settle), else 0 */
int  agx_kmt_defer_ready(agx_kmt *k);
/* the target ranges [va, va + size) of a render job submitted with AGX_SUBMIT_FLAGS_INVAL_DEFER: pending until a settle. 0, or -1 (no room: do not defer) */
int  agx_kmt_defer_add(agx_kmt *k, uint64_t va, uint64_t size);
/* 1 when a CPU-locked range (a persistent Map) overlaps [va, va + size) */
int  agx_kmt_defer_locked(agx_kmt *k, uint64_t va, uint64_t size);
/* the settle escape when [va, va + size) overlaps a pending range (every CPU view, free, readback): the kept invalidates run, nothing is pending afterwards. 0, or -1 (the escape failed) */
int  agx_kmt_defer_settle(agx_kmt *k, uint64_t va, uint64_t size);
/* Latest completed fence value (CPU view of the monitored fence). */
uint64_t agx_kmt_completed_fence(agx_kmt *k);
void agx_kmt_close(agx_kmt *k);
/* P9HANG round 19 (agxumd_pvas.h): the process pass lock (recursive; the front holds it across the placement and submission of its passes) and the hook another device of the process calls,
 * holding that lock, when its pool request meets a placed pool of this device: settle the submission in flight and release the finished pass.  The fake: no-ops (one device per test). */
void agx_kmt_proc_lock(void);
void agx_kmt_proc_unlock(void);
void agx_kmt_set_release_hook(agx_kmt *k, void (*fn)(void *), void *user);

#ifdef __cplusplus
}
#endif
#endif /* AGXUMD_KMT_H */
