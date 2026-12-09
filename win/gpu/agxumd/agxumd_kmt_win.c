// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_kmt_win.c - agxumd_kmt.h on top of the D3D12 runtime callbacks (D3DDDI_DEVICECALLBACKS and
 * D3D12DDI_CORELAYER_DEVICECALLBACKS_0050).  Structure follows the public compute-only sample (MIT,
 * https://github.com/microsoft/graphics-driver-samples, compute-only-sample/cosumd12): the same callback
 * order for heap allocation (allocate, map GPU VA, residency for internal allocations, lock) and for
 * context creation and submission.  No code is copied.
 *
 * NOT RUN on any machine yet: every call here is built from the header and the sample, not from observed
 * behaviour. */
#include <stdlib.h>
#include <string.h>
#include "agxumd_gg.h"
#include "agxumd_kmt_win.h"
#include "agxumd_dirty.h"
#include "agxumd_vamap.h"
#include "agxumd_pvas.h"
#include "agxumd_allocpriv.h"
#include "agxumd_lat3.h"

agx_lat3 g_agx_lat3 = { .on = -1 };   /* PERF.md section 7: defined with the kmt (every binary links one) */
#include "agx_submit_abi.h"
#include "agxumd_kwait.h"
#include <stdarg.h>
#include <stdio.h>

void agx_log(const char *fmt, ...);
/* M2 008: every runtime callback that fails says which one and with what HRESULT (the 007 run lost an allocation with no trace of the callback) */
#define KMTFAIL(cb, hr) agx_log("kmt: %s failed hr=0x%08lx", (cb), (unsigned long)(hr))

/* P9HANG round 19 (agxumd_pvas.h): the GPU VA space is per process, the kmt is per device.  One recursive lock guards the process VA set and every keep cache (another device evicts a parked pool
 * from this one's cache), and is the process's pass lock: agx_kmt_proc_lock is held by the front across the placement and submission of its passes, so no device places while another one is
 * between its placement and its submission. */
static agx_pvas g_pv;
static CRITICAL_SECTION g_pv_cs;
static INIT_ONCE g_pv_once = INIT_ONCE_STATIC_INIT;
static DWORD g_pass_tid;
static unsigned g_pass_depth, g_pv_logged;

static BOOL CALLBACK pv_init(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&g_pv_cs);
    return TRUE;
}
static void pv_lock(void)
{
    (void)InitOnceExecuteOnce(&g_pv_once, pv_init, NULL, NULL);
    if (!AGX_LAT3_ON()) {
        EnterCriticalSection(&g_pv_cs);
        return;
    }
    if (!TryEnterCriticalSection(&g_pv_cs)) {   /* PERF9 LAT3: only a contended entry is stamped */
        const uint64_t t = agx_query_now_ticks();
        EnterCriticalSection(&g_pv_cs);
        g_agx_lat3.p9_pvwait += agx_query_now_ticks() - t;
        g_agx_lat3.p9_pvn++;
    }
}
static void pv_unlock(void) { LeaveCriticalSection(&g_pv_cs); }

void agx_kmt_proc_lock(void)
{
    pv_lock();
    g_pass_tid = GetCurrentThreadId();
    g_pass_depth++;
}

void agx_kmt_proc_unlock(void)
{
    if (g_pass_depth && --g_pass_depth == 0)
        g_pass_tid = 0;
    pv_unlock();
}


struct agx_kmt {
    agx_kmt_win_args a;
    D3DDDICB_CREATEPAGINGQUEUE paging;
    int have_paging;
    uint64_t nsub;                          /* submissions of this device so far (the dump names; the completion counts are per context since D.15) */
    struct agx_kwait kw;                    /* irq2: kernel wait for the submission (agxumd_kwait.h) */
    uint64_t done;                          /* highest fence value known complete (AGX_KMT_SUBMIT_SYNC: see agx_kmt_submit) */
    /* 028: parked pass-memory allocations (agx_kmt_free_keep): a fixed-VA, UMD-internal allocation of the generators is allocated + mapped + made resident per pass (about 22 per frame, each with two paging
     * waits: about 9 ms per frame); the same VA / size comes back next pass, so it is kept and handed out again instead */
    struct { int used; uint64_t va, size; uint32_t kind, flags, seq; agx_kmt_alloc a; } keep[512];   /* PERFPIPE 3: 64 slots in use; POOLFIT: 512 with LRU eviction */
    uint32_t keep_seq, kp_evict, kp_full, kp_ovl;   /* kp_ovl: parked pools freed because a new fixed range overlapped them (keep_free_overlap) */
    uint32_t kp_req, kp_hit, kp_fit, kp_big, kp_small, kp_none;   /* PERFPIPE 3: keep-cache requests; exact hits; hits on a larger parked pool (POOLFIT); misses with a larger / only a smaller parked pool at the VA; misses with none at the VA */
    /* TLB.md: the last freed VA ranges of this process; a fixed-VA allocation over one of them is a REMAP (same VA, new pages) and is logged: the GPU must not keep the old translation */
    struct { uint64_t va, size; } freed[32];
    unsigned nfreed;
    unsigned remaps;
    /* M2-PREP 53 (AGXUMD_DUMP): every live GPU allocation of this process, for the submission dump */
    struct { int used, parked; uint64_t handle, va, size; uint32_t map_off, kind, flags, seq, birth, rt; } live[512];
    uint32_t aseq;
    agx_dirty dirty;                        /* INTEGRATION.md 029: what the CPU may have written since the last render submission (agxumd_dirty.h) */
    /* PERF.md section 6 (AsyncSubmit): the one submission agx_kmt_submit_nowait left in flight (its process count and fence), waited by agx_kmt_wait_fence or seen by agx_kmt_completed_fence */
    int pend;
    uint64_t pend_nsub, pend_fence;
    agx_kmt_ctx *pend_ctx;
    /* PERF.md section 13 (UMD switch Busy bit 0): which handle pair pfnEscapeCb takes. 0 = not chosen yet, 1 = (device, no context): the old call, which the M5 answered
     * E_INVALIDARG (0x80070057, 049 / 045 d3d11 logs) so the RenderDefer probe failed and no job was ever deferred; 2 = (adapter, no context): d3dumddi.h names the first
     * parameter hAdapter; 3 = (device, the last context). -1 = none worked. */
    int esc_mode;
    int esc_ladder;                         /* -1 not read, 0 off (old call only), 1 Busy bit 0 */
    HANDLE last_ctx;                        /* the newest context of the device, for escape mode 3 */
    /* D3D11-PATH D.9: the mapped ranges of the application's heaps and of opened shared allocations; a fixed-VA application request over one is refused here (VidMm remaps it silently) */
    agx_vamap rmap;
    unsigned rmap_logged;
    /* INTEGRATION.md 100: the mapped ranges of the UMD-internal fixed allocations (generator pools), and those of them a later fixed RESOURCE request mapped over (VidMm took their range): a stolen
     * one is freed instead of parked when its pass lets it go (agx_kmt_free_keep), so the keep cache never hands out a pool whose VA range belongs to someone else */
    agx_vamap pmap, stolen;
    /* P9HANG round 19: the front's "finish and release your placed pass" hook (agx_kmt_set_release_hook), called by another device of the process whose pool request meets a live pool of this one */
    void (*rel_fn)(void *);
    void *rel_user;
    /* KFIX.md: the blt-present context (pfnCreateContextCb, not GPU-VA): 0 = not tried, 1 = made, -1 = refused (not tried again) */
    int pctx_state;
    HANDLE pctx;
};

struct agx_kmt_ctx {
    HANDLE hContext;
    D3D12DDI_HRTCOMMANDQUEUE rt;
    uint64_t usc_exec_base;
    uint64_t submitted;
    D3DKMT_HANDLE hFence;      /* irq2: the context's monitored fence (0 = none: the spin wait) */
    /* D3D11-PATH D.15: the context's own completion word buffer, at a VA VidMm chose (agx_ctx_priv.compl_va). Before 097 one buffer per device sat at the fixed AGX_COMPL_VA: every device of a
     * process (DWM has two, and recreates them) mapped its own pages at that one VA, VidMm remapped it silently, and the KMD wrote the word into whichever device mapped last. */
    agx_kmt_alloc compl_alloc;
    volatile const uint64_t *compl_cpu;
    uint64_t compl_va;
    uint64_t nsub;             /* submissions of this context: the value its word reaches when the last one finished */
};

void agx_kmt_set_release_hook(agx_kmt *k, void (*fn)(void *), void *user)
{
    if (!k)
        return;
    pv_lock();
    k->rel_fn = fn;
    k->rel_user = user;
    pv_unlock();
}

/* irq2: the switch back to the old spin wait: environment AGXUMD_KWAIT=0, or the registry DWORD HKLM SOFTWARE\\AgxUmd\\KernelWait = 0. Default on. */
static int kwait_switch_on(void)
{
    char v[8];
    DWORD n, d = 1, sz = sizeof d;

    n = GetEnvironmentVariableA("AGXUMD_KWAIT", v, sizeof v);
    if (n > 0 && n < sizeof v)
        return v[0] != '0';
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\AgxUmd", "KernelWait", RRF_RT_REG_DWORD, NULL, &d, &sz) == ERROR_SUCCESS)
        return d != 0;
    return 1;
}

static int kwait_op_signal(void *ctx, uint64_t value)
{
    struct { agx_kmt *k; agx_kmt_ctx *c; } *p = ctx;
    D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU sg;
    D3DKMT_HANDLE h = p->c->hFence;
    UINT64 v = value;
    HRESULT hr;

    /* pool-001: a monitored fence is signalled through SignalSynchronizationObjectFromGpu, not SignalSynchronizationObject2.
     * dxgkrnl 28000 (static analysis, DxgkSignalSynchronizationObjectInternal -> SignalSynchronizationObjectInternal): the Signal2 entry passes a
     * NULL MonitoredFenceValueArray, and for a sync object of type 5..7 (monitored / periodic / native fence) the internal function
     * needs that array ("MonitoredFenceValueArray ..." triage line 0x424): E_INVALIDARG whatever the broadcast list or the flags say.
     * The FromGpu entry passes its MonitoredFenceValueArray, one context (hContext), flags 0. The signal is queued on the context
     * behind the submission, so VidSch signals the value when the KMD reports DMA_COMPLETED for it. */
    memset(&sg, 0, sizeof sg);
    sg.hContext = p->c->hContext;
    sg.ObjectCount = 1;
    sg.ObjectHandleArray = &h;
    sg.MonitoredFenceValueArray = &v;
    hr = p->k->a.kt->pfnSignalSynchronizationObjectFromGpuCb(p->k->a.hRTDevice.handle, &sg);
    if (FAILED(hr))
        KMTFAIL("pfnSignalSynchronizationObjectFromGpuCb", hr);
    return FAILED(hr) ? -1 : 0;
}

static int kwait_op_wait(void *ctx, uint64_t value, uint32_t ms)
{
    struct { agx_kmt *k; agx_kmt_ctx *c; } *p = ctx;
    D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU w;
    D3DKMT_HANDLE h = p->c->hFence;
    UINT64 v = value;
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    HRESULT hr;
    int r;

    if (ev == NULL)
        return -1;
    memset(&w, 0, sizeof w);
    w.ObjectCount = 1;
    w.ObjectHandleArray = &h;
    w.FenceValueArray = &v;
    w.hAsyncEvent = ev;
    hr = p->k->a.kt->pfnWaitForSynchronizationObjectFromCpuCb(p->k->a.hRTDevice.handle, &w);
    if (FAILED(hr)) {
        KMTFAIL("pfnWaitForSynchronizationObjectFromCpuCb", hr);
        r = -1;
    } else {
        r = WaitForSingleObject(ev, ms) == WAIT_OBJECT_0 ? 1 : 0;
    }
    CloseHandle(ev);
    return r;
}

static uint64_t kwait_op_now(void *ctx) { (void)ctx; return GetTickCount64(); }
static void kwait_op_yield(void *ctx) { (void)ctx; SwitchToThread(); }
static void kwait_op_sleep1(void *ctx) { (void)ctx; Sleep(1); }

static void kwait_fence_create(agx_kmt *k, agx_kmt_ctx *c)
{
    D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 so;
    HRESULT hr;

    if (!k->kw.enabled)
        return;
    memset(&so, 0, sizeof so);
    so.Info.Type = D3DDDI_MONITORED_FENCE;
    so.Info.MonitoredFence.InitialFenceValue = 0;
    hr = k->a.kt->pfnCreateSynchronizationObject2Cb(k->a.hRTDevice.handle, &so);
    if (FAILED(hr) || so.hSyncObject == 0) {
        KMTFAIL("pfnCreateSynchronizationObject2Cb", hr);
        return;
    }
    c->hFence = so.hSyncObject;
}

static void kwait_fence_destroy(agx_kmt *k, agx_kmt_ctx *c)
{
    D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT d;

    if (c->hFence == 0 || k->a.kt->pfnDestroySynchronizationObjectCb == NULL)
        return;
    memset(&d, 0, sizeof d);
    d.hSyncObject = c->hFence;
    {
        const HRESULT dhr = k->a.kt->pfnDestroySynchronizationObjectCb(k->a.hRTDevice.handle, &d);   /* FEATURES K1: the result is logged (keyed-mutex abandon investigation) */
        agx_log("kmt: DestroySynchronizationObject 0x%llx hr=0x%08lx", (unsigned long long)d.hSyncObject, (unsigned long)dhr);
    }
    c->hFence = 0;
}

static int free_handle(agx_kmt *k, agx_kmt_alloc *a);

/* D3D11-UMD.md U0: the six calls that went through the D3D12 core-layer table (p12UMCallbacks_0050: Allocate, Deallocate, CreateContextVirtual, DestroyContext, MakeResident, Evict) all exist in
 * D3DDDI_DEVICECALLBACKS (the kernel-thunk table the D3D11 runtime hands a UMD) with D3D11-era argument structs.  a.d3d11 selects them: the D3D12 path is byte-for-byte what it was. */
static HRESULT kcb_allocate(agx_kmt *k, D3D12DDICB_ALLOCATE_0022 *a)
{
    D3DDDICB_ALLOCATE c;
    D3DDDI_ALLOCATIONINFO2 i2[1];
    HRESULT hr;

    if (!k->a.d3d11)
        return k->a.um->pfnAllocateCb(k->a.hRTDevice, a);
    memset(&c, 0, sizeof c);
    memset(i2, 0, sizeof i2);
    i2[0].hAllocation = a->pAllocationInfo[0].hAllocation;
    i2[0].pSystemMem = a->pAllocationInfo[0].pSystemMem;
    i2[0].pPrivateDriverData = a->pAllocationInfo[0].pPrivateDriverData;
    i2[0].PrivateDriverDataSize = a->pAllocationInfo[0].PrivateDriverDataSize;
    i2[0].VidPnSourceId = a->pAllocationInfo[0].VidPnSourceId;
    i2[0].Flags.Primary = (a->pAllocationInfo[0].Flags & D3D12DDI_ALLOCATION_INFO_FLAGS_0022_PRIMARY) ? 1 : 0;
    c.pPrivateDriverData = a->pPrivateDriverData;
    c.PrivateDriverDataSize = a->PrivateDriverDataSize;
    c.hResource = a->hResource;
    c.NumAllocations = 1;
    c.pAllocationInfo2 = i2;
    hr = k->a.kt->pfnAllocateCb(k->a.hRTDevice.handle, &c);
    a->pAllocationInfo[0].hAllocation = i2[0].hAllocation;
    a->hKMResource = c.hKMResource;
    return hr;
}

static HRESULT kcb_deallocate(agx_kmt *k, const D3D12DDICB_DEALLOCATE_0022 *d)
{
    D3DDDICB_DEALLOCATE2 c;

    if (!k->a.d3d11)
        return k->a.um->pfnDeallocateCb(k->a.hRTDevice, d);
    memset(&c, 0, sizeof c);
    c.hResource = d->hResource;
    c.NumAllocations = d->NumAllocations;
    c.HandleList = d->HandleList;
    return k->a.kt->pfnDeallocate2Cb(k->a.hRTDevice.handle, &c);
}

agx_kmt *agx_kmt_win_open(const agx_kmt_win_args *args)
{
    agx_kmt *k;
    HRESULT hr;

    if (!args || !args->kt || (!args->um && !args->d3d11) || !args->kt->pfnCreatePagingQueueCb || (args->d3d11 && !args->kt->pfnDeallocate2Cb))
        return NULL;
    k = (agx_kmt *)calloc(1, sizeof *k);
    if (!k)
        return NULL;
    k->a = *args;
    k->esc_ladder = -1;   /* PERF.md section 13: the Busy switch is read at the first escape */
    k->paging.Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL;
    hr = args->kt->pfnCreatePagingQueueCb(args->hRTDevice.handle, &k->paging);
    if (FAILED(hr)) {
        KMTFAIL("pfnCreatePagingQueueCb", hr);
        free(k);
        return NULL;
    }
    k->have_paging = 1;
    k->kw.enabled = kwait_switch_on() && args->kt->pfnCreateSynchronizationObject2Cb != NULL && args->kt->pfnSignalSynchronizationObjectFromGpuCb != NULL &&
                    args->kt->pfnWaitForSynchronizationObjectFromCpuCb != NULL;
    agx_log("kmt: kernel completion wait %s", k->kw.enabled ? "on (monitored fence per context)" : "off (spin on the completion word)");
    return k;
}

void agx_kmt_close(agx_kmt *k)
{
    if (!k)
        return;
    if (k->pctx_state == 1 && k->pctx && k->a.kt && k->a.kt->pfnDestroyContextCb) {   /* KFIX.md: the blt-present context */
        D3DDDICB_DESTROYCONTEXT d;

        memset(&d, 0, sizeof d);
        d.hContext = k->pctx;
        (void)k->a.kt->pfnDestroyContextCb(k->a.hRTDevice.handle, &d);
        k->pctx = NULL;
        k->pctx_state = 0;
    }
    if (k->have_paging && k->a.kt->pfnDestroyPagingQueueCb) {
        D3DDDI_DESTROYPAGINGQUEUE d;

        memset(&d, 0, sizeof d);
        d.hPagingQueue = k->paging.hPagingQueue;
        const HRESULT phr = k->a.kt->pfnDestroyPagingQueueCb(k->a.hRTDevice.handle, &d);
        agx_log("kmt: DestroyPagingQueue hr=0x%08lx", (unsigned long)phr);   /* FEATURES K1 */
    }
    pv_lock();
    for (unsigned i = 0; i < sizeof k->keep / sizeof k->keep[0]; i++)
        if (k->keep[i].used)
            (void)free_handle(k, &k->keep[i].a);
    {   /* P9HANG round 19: nothing of this device stays in the process VA set (the runtime frees what is left with the device) */
        uint32_t i = 0;

        while (i < g_pv.n)
            if (g_pv.e[i].owner == k)
                g_pv.e[i] = g_pv.e[--g_pv.n];
            else
                i++;
    }
    pv_unlock();
    free(k);
}

/* CPUBURN.md: one kernel wait of a monitored fence object for `v` (pfnWaitForSynchronizationObjectFromCpuCb with an event, at most `ms`): 1 reached, 0 timeout, -1 the call failed */
static int kmt_wait_object(agx_kmt *k, D3DKMT_HANDLE h, uint64_t v, uint32_t ms)
{
    D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU w;
    UINT64 fv = v;
    HANDLE ev;
    HRESULT hr;
    int r;

    if (h == 0 || k->a.kt == NULL || k->a.kt->pfnWaitForSynchronizationObjectFromCpuCb == NULL || (ev = CreateEventA(NULL, FALSE, FALSE, NULL)) == NULL)
        return -1;
    memset(&w, 0, sizeof w);
    w.ObjectCount = 1;
    w.ObjectHandleArray = &h;
    w.FenceValueArray = &fv;
    w.hAsyncEvent = ev;
    hr = k->a.kt->pfnWaitForSynchronizationObjectFromCpuCb(k->a.hRTDevice.handle, &w);
    r = FAILED(hr) ? -1 : WaitForSingleObject(ev, ms) == WAIT_OBJECT_0 ? 1 : 0;
    CloseHandle(ev);
    return r;
}

/* Waits until the paging queue's monitored fence reaches `v` (FenceValueCPUVirtualAddress: a read-only CPU mapping, D3DDDICB_CREATEPAGINGQUEUE); 10 s then AGX_KMT_E_FAIL.
 * CPUBURN.md: it was a SwitchToThread loop for the whole wait (a busy wait: SwitchToThread returns at once on an idle core). Now a short spin, then the kernel wait on the queue's sync object
 * (hSyncObject, the same monitored fence), and if that call fails, 1 ms sleeps. [the kernel wait on the paging fence object: unverified on hardware; the sleep fallback keeps the old result] */
static int wait_paging(agx_kmt *k, uint64_t v)
{
    volatile const UINT64 *p = (volatile const UINT64 *)k->paging.FenceValueCPUVirtualAddress;
    ULONGLONG t0 = GetTickCount64();
    unsigned i;
    int kernel = 1;

    if (!v)
        return AGX_KMT_OK;
    if (!p)
        return AGX_KMT_E_FAIL;
    agx_log("kmt: wait_paging %llu (at %llu)", (unsigned long long)v, (unsigned long long)*p);
    for (i = 0; i < AGX_KWAIT_SPIN_ROUNDS && *p < v; i++) {
    }
    while (*p < v) {
        ULONGLONG el = GetTickCount64() - t0;

        if (el > 10000)
            return AGX_KMT_E_FAIL;
        if (kernel && kmt_wait_object(k, k->paging.hSyncObject, v, (uint32_t)(10001 - el)) < 0) {
            kernel = 0;
            agx_log("kmt: paging fence %llu: the kernel wait on the paging queue's fence failed: 1 ms sleeps", (unsigned long long)v);
        } else if (!kernel) {
            Sleep(1);
        }
    }
    if (GetTickCount64() - t0 > 100)
        agx_log("kmt: paging fence %llu waited %llu ms", (unsigned long long)v, (unsigned long long)(GetTickCount64() - t0));
    return AGX_KMT_OK;
}

/* gpu_va == 0 and fixed == 0: VidMm picks the address; fixed != 0: BaseAddress = gpu_va (see agxumd_kmt.h, AGX UNRESOLVED(win-fixed-va)) */
unsigned agx_kmt_cpu_now(void) { return (unsigned)GetCurrentProcessorNumber(); }

void agx_kmt_home_cpu(unsigned cpu0)
{
    static volatile LONG hops;
    const unsigned cpu1 = (unsigned)GetCurrentProcessorNumber();
    DWORD_PTR pm = 0, sm = 0;

    if (cpu1 == cpu0 || hops >= 16 || cpu1 >= 8u * sizeof(DWORD_PTR))
        return;
    if (GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm) && (pm >> cpu1 & 1u)) {
        InterlockedIncrement(&hops);
        (void)SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1 << cpu1);   /* removing only the CPU it was moved off was measured: no gain; the pin to the CPU it landed on: -27 us */
    }
}

int agx_kmt_knob(const char *env, const char *reg, int dflt)
{
    char v[16];
    DWORD n, d = 0, sz = sizeof d;

    n = env ? GetEnvironmentVariableA(env, v, sizeof v) : 0;
    if (n > 0 && n < sizeof v)
        return atoi(v);
    if (reg && RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\AgxUmd", reg, RRF_RT_REG_DWORD, NULL, &d, &sz) == ERROR_SUCCESS)
        return (int)d;
    return dflt;
}

/* TLB.md: remember a freed range (ring of the last 32) / log a fixed-VA allocation that lands on one: a remap of a VA inside this process */
static void kmt_note_freed(agx_kmt *k, uint64_t va, uint64_t size)
{
    if (!va || !size)
        return;
    k->freed[k->nfreed % (sizeof k->freed / sizeof k->freed[0])].va = va;
    k->freed[k->nfreed % (sizeof k->freed / sizeof k->freed[0])].size = size;
    k->nfreed++;
}

static void kmt_check_remap(agx_kmt *k, uint64_t va, uint64_t size)
{
    unsigned i, n = k->nfreed < sizeof k->freed / sizeof k->freed[0] ? k->nfreed : (unsigned)(sizeof k->freed / sizeof k->freed[0]);

    for (i = 0; i < n; i++)
        if (va < k->freed[i].va + k->freed[i].size && k->freed[i].va < va + size) {
            if (++k->remaps <= 16)
                agx_log("kmt: REMAP: fixed VA 0x%llx +0x%llx overlaps the freed 0x%llx +0x%llx of this process (new pages at an old VA: needs the GPU TLB invalidate, TLB.md; remap %u)",
                        (unsigned long long)va, (unsigned long long)size, (unsigned long long)k->freed[i].va, (unsigned long long)k->freed[i].size, k->remaps);
            return;
        }
}


/* ---- M2-PREP 53: AGXUMD_DUMP=<dir>: the submission dump ---- */
static char g_dump_dir[260];
static int g_dump_state;                    /* 0 not read, 1 off, 2 on */
static char *g_note;
static size_t g_note_len, g_note_cap;
static SRWLOCK g_note_lock = SRWLOCK_INIT;

int agx_dump_on(void)
{
    if (g_dump_state == 0) {
        DWORD n = GetEnvironmentVariableA("AGXUMD_DUMP", g_dump_dir, sizeof g_dump_dir);

        g_dump_state = (n > 0 && n < sizeof g_dump_dir) ? 2 : 1;
    }
    return g_dump_state == 2;
}

void agx_dump_note(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    int n;

    if (!agx_dump_on())
        return;
    va_start(ap, fmt);
    n = _vsnprintf_s(buf, sizeof buf - 1, _TRUNCATE, fmt, ap);
    va_end(ap);
    if (n < 0)
        n = (int)strlen(buf);
    buf[n++] = '\n';
    AcquireSRWLockExclusive(&g_note_lock);
    if (g_note_len + (size_t)n > g_note_cap) {
        size_t nc = g_note_cap ? g_note_cap * 2 : 65536;
        char *nb = (char *)realloc(g_note, nc);

        if (nb) {
            g_note = nb;
            g_note_cap = nc;
        }
    }
    if (g_note_len + (size_t)n <= g_note_cap) {
        memcpy(g_note + g_note_len, buf, (size_t)n);
        g_note_len += (size_t)n;
    }
    ReleaseSRWLockExclusive(&g_note_lock);
}

void agx_dump_note_reset(void)
{
    AcquireSRWLockExclusive(&g_note_lock);
    g_note_len = 0;
    ReleaseSRWLockExclusive(&g_note_lock);
}

static void live_add(agx_kmt *k, const agx_kmt_alloc *a, void *rt)
{
    unsigned i;

    if (!agx_dump_on())
        return;
    for (i = 0; i < sizeof k->live / sizeof k->live[0]; i++)
        if (!k->live[i].used) {
            k->live[i].used = 1;
            k->live[i].parked = 0;
            k->live[i].handle = a->handle;
            k->live[i].va = a->gpu_va;
            k->live[i].size = a->size;
            k->live[i].map_off = a->map_off;
            k->live[i].kind = a->kind;
            k->live[i].flags = a->flags;
            k->live[i].seq = ++k->aseq;
            k->live[i].birth = (uint32_t)k->nsub;
            k->live[i].rt = rt != NULL;
            return;
        }
}

static void live_del(agx_kmt *k, uint64_t handle)
{
    unsigned i;

    if (!k->aseq && (agx_gg_bits() & AGX_GG_LIVESKIP))   /* PERF8 LIVESKIP: no entry was ever recorded (live_add records only with the allocation dump on): nothing to find */
        return;
    for (i = 0; i < sizeof k->live / sizeof k->live[0]; i++)
        if (k->live[i].used && k->live[i].handle == handle)
            k->live[i].used = 0;
}

static void live_park(agx_kmt *k, uint64_t handle, int parked)
{
    unsigned i;

    if (!k->aseq && (agx_gg_bits() & AGX_GG_LIVESKIP))   /* PERF8 LIVESKIP: as live_del */
        return;
    for (i = 0; i < sizeof k->live / sizeof k->live[0]; i++)
        if (k->live[i].used && k->live[i].handle == handle) {
            k->live[i].parked = parked;
            if (!parked)
                k->live[i].birth = (uint32_t)k->nsub;   /* handed out again: its content is the new owner's */
        }
}

static void dump_file(const char *dir, const char *name, const void *p, size_t n)
{
    char path[400];
    HANDLE f;
    DWORD w;
    const uint8_t *b = (const uint8_t *)p;

    _snprintf_s(path, sizeof path, _TRUNCATE, "%s\\%s", dir, name);
    f = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return;
    while (n) {
        DWORD c = n > 0x1000000 ? 0x1000000 : (DWORD)n;

        if (!WriteFile(f, b, c, &w, NULL) || !w)
            break;
        b += w;
        n -= w;
    }
    CloseHandle(f);
}

/* 146: AGXUMD_DUMP names a directory whose parents may be missing (hardware fact: a missing parent meant silently no dump): create every missing component */
static void dump_mkdirs(const char *path)
{
    char t[300];
    size_t i, n = strlen(path);

    if (n == 0 || n >= sizeof t)
        return;
    memcpy(t, path, n + 1);
    for (i = 1; i < n; i++)
        if ((t[i] == '\\' || t[i] == '/') && t[i - 1] != ':') {
            char c = t[i];

            t[i] = 0;
            CreateDirectoryA(t, NULL);
            t[i] = c;
        }
    CreateDirectoryA(t, NULL);
}

static void dump_submission(agx_kmt *k, agx_kmt_ctx *c, const agx_kmt_submit_args *args)
{
    char d1[300], d2[340], d3[400], name[96];
    char *man;
    size_t mlen = 0, mcap = 1 << 20;
    unsigned i;
    uint32_t nreg = 0;

    dump_mkdirs(g_dump_dir);
    _snprintf_s(d1, sizeof d1, _TRUNCATE, "%s\\p%lu", g_dump_dir, (unsigned long)GetCurrentProcessId());
    CreateDirectoryA(d1, NULL);
    _snprintf_s(d2, sizeof d2, _TRUNCATE, "%s\\s%04llu", d1, (unsigned long long)k->nsub + 1);
    CreateDirectoryA(d2, NULL);
    (void)d3;
    man = (char *)malloc(mcap);
    if (!man)
        return;
#define MAN(...) do { if (mlen + 400 < mcap) mlen += (size_t)_snprintf_s(man + mlen, mcap - mlen, _TRUNCATE, __VA_ARGS__); } while (0)
    MAN("SUBMIT %llu ctx %p dma_va 0x%llx dma_length 0x%x priv_size %u usc_exec_base 0x%llx\n", (unsigned long long)k->nsub + 1, (void *)c->hContext, (unsigned long long)args->dma_va, (unsigned)args->dma_length,
        (unsigned)args->priv_size, (unsigned long long)c->usc_exec_base);
    dump_file(d2, "blob.bin", args->priv, args->priv_size);
    for (i = 0; i < sizeof k->live / sizeof k->live[0]; i++) {
        D3DDDICB_LOCK2 l;
        HRESULT hr;
        size_t n;
        const uint8_t *cpu;

        if (!k->live[i].used)
            continue;
        if (k->live[i].parked) {
            MAN("R va=0x%llx size=0x%llx handle=0x%llx seq=%u birth=%u kind=%u flags=0x%x rt=%d PARKED\n", (unsigned long long)k->live[i].va, (unsigned long long)k->live[i].size, (unsigned long long)k->live[i].handle,
                k->live[i].seq, k->live[i].birth, k->live[i].kind, k->live[i].flags, k->live[i].rt);
            continue;
        }
        memset(&l, 0, sizeof l);
        l.hAllocation = (D3DKMT_HANDLE)k->live[i].handle;
        hr = k->a.kt->pfnLock2Cb(k->a.hRTDevice.handle, &l);
        if (FAILED(hr) || !l.pData) {
            MAN("R va=0x%llx size=0x%llx handle=0x%llx seq=%u birth=%u kind=%u flags=0x%x rt=%d NOLOCK hr=0x%08lx\n", (unsigned long long)k->live[i].va, (unsigned long long)k->live[i].size,
                (unsigned long long)k->live[i].handle, k->live[i].seq, k->live[i].birth, k->live[i].kind, k->live[i].flags, k->live[i].rt, (unsigned long)hr);
            continue;
        }
        cpu = (const uint8_t *)l.pData + k->live[i].map_off;
        n = (size_t)(k->live[i].size > (64u << 20) ? (64u << 20) : k->live[i].size);
        _snprintf_s(name, sizeof name, _TRUNCATE, "r_%llx_%llx.bin", (unsigned long long)k->live[i].va, (unsigned long long)k->live[i].handle);
        dump_file(d2, name, cpu, n);
        MAN("R va=0x%llx size=0x%llx handle=0x%llx seq=%u birth=%u kind=%u flags=0x%x rt=%d map_off=0x%x cpu=%p file=%s\n", (unsigned long long)k->live[i].va, (unsigned long long)k->live[i].size,
            (unsigned long long)k->live[i].handle, k->live[i].seq, k->live[i].birth, k->live[i].kind, k->live[i].flags, k->live[i].rt, k->live[i].map_off, (const void *)cpu, name);
        {
            D3DDDICB_UNLOCK2 u;

            memset(&u, 0, sizeof u);
            u.hAllocation = (D3DKMT_HANDLE)k->live[i].handle;
            (void)k->a.kt->pfnUnlock2Cb(k->a.hRTDevice.handle, &u);
        }
        nreg++;
    }
    MAN("REGIONS %u\n", nreg);
    dump_file(d2, "manifest.txt", man, mlen);
    free(man);
    AcquireSRWLockExclusive(&g_note_lock);
    if (g_note_len)
        dump_file(d2, "notes.txt", g_note, g_note_len);
    ReleaseSRWLockExclusive(&g_note_lock);
    agx_log("kmt: dump: submission %llu -> %s (%u regions)", (unsigned long long)k->nsub + 1, d2, nreg);
#undef MAN
}

/* POOLFIT proof: the two parts of the bit can be told apart by the knob PoolFitParts (HKLM SOFTWARE\\AgxUmd, or AGXUMD_POOLFIT_PARTS): 1 = the keep cache of 512 pools with LRU eviction,
 * 4 = the moved pools' base in 4 MiB steps (agxumd_gen1.c); 2 (a larger parked pool serves) is gone, see agx_kmt_alloc_buffer_at.  Default 5 = the bit; the knob only matters with the bit on. */
static int pf_part(int part)
{
    static volatile LONG v = -1;

    if (v < 0)
        v = agx_kmt_knob("AGXUMD_POOLFIT_PARTS", "PoolFitParts", 5);
    return (agx_gg_bits() & AGX_GG_POOLFIT) && (v & part);
}

/* PERFPIPE 3: how many keep-cache slots are in use.  64 as always; with POOLFIT (or CHAINBLOB: sixteen pool sets) 512 (dwm renders into dozens of targets, the pools behind each target sit at their own VAs: 20 pools a pass, so three layouts filled the 64
 * slots and every other pass freed, allocated, mapped and made resident 3.8 pools again: DESKPERF section 4, the "none at the VA" misses of PERFPIPE) */
static unsigned keep_cap(void)
{
    return (pf_part(1) || (agx_gg_bits() & AGX_GG_CHAINBLOB)) ? (unsigned)(sizeof ((agx_kmt *)0)->keep / sizeof ((agx_kmt *)0)->keep[0]) : 64u;
}

/* M2-PREP 53 + INTEGRATION.md 100: a parked allocation (agx_kmt_free_keep) is still MAPPED at its VA.  A fixed request over part of that range would map a second allocation over a live mapping:
 * VidMm does that silently (D3D11-PATH D.9), the parked one loses its range, and the next pass that takes it back from the keep cache (exact VA / size match) has pools the GPU no longer sees.
 * The 099 gpubench run in one process: the 3840x2160 render target at AGX_GEN1_RT_VA (+0x2060000) over the parked pools of the 1280x720 layout (0x10000450000 ...), then every 720p pass read back
 * zeros.  M2-PREP 53 freed the overlapping parked ones for a new POOL only; every fixed request (render targets, depth planes, pools) needs it.  Freed before the request: `parked ... freed first`. */
static void keep_free_overlap(agx_kmt *k, uint64_t gpu_va, uint64_t size)
{
    uint64_t nb, ne;

    agx_vidmm_range(gpu_va, (size + AGX_GPU_PAGE_SIZE - 1) & ~(uint64_t)(AGX_GPU_PAGE_SIZE - 1), &nb, &ne);
    for (unsigned i = 0, n = keep_cap(); i < n; i++)
        if (k->keep[i].used) {
            uint64_t pb, pe;

            agx_vidmm_range(k->keep[i].va, k->keep[i].size, &pb, &pe);
            if (pb < ne && nb < pe) {
                agx_log("kmt: parked allocation 0x%llx +0x%llx overlaps the new fixed 0x%llx +0x%llx: freed first", (unsigned long long)k->keep[i].va, (unsigned long long)k->keep[i].size,
                        (unsigned long long)gpu_va, (unsigned long long)size);
                k->keep[i].used = 0;
                k->kp_ovl++;
                if (k->keep[i].a.handle)
                    (void)free_handle(k, &k->keep[i].a);
            }
        }
}

/* P9HANG round 19: make [base, end) free of the other devices of this process before a fixed request of k maps there (agxumd_pvas.h).  A parked pool of another device is freed from its keep cache;
 * a placed pool of another device: when k's front holds the pass lock, the maintainer's front is asked once to settle and release its finished pass (its pools park), then the test is repeated.  0 = free,
 * -1 = taken (another device's resource, or a pool that stays placed). */
static int pv_clear(agx_kmt *k, uint64_t base, uint64_t end, int is_pool)
{
    const void *asked[8];
    unsigned nasked = 0;

    for (unsigned round = 0; round < 256; round++) {
        int hit = -1, seen = 0;
        const int v = agx_pvas_verdict(&g_pv, k, base, end, is_pool, &hit);
        agx_kmt *o;
        uint64_t h;
        unsigned i;

        if (v == AGX_PVAS_FREE)
            return 0;
        o = (agx_kmt *)(uintptr_t)g_pv.e[hit].owner;
        h = g_pv.e[hit].handle;
        if (v == AGX_PVAS_EVICT) {
            for (i = 0; i < sizeof o->keep / sizeof o->keep[0]; i++)
                if (o->keep[i].used && o->keep[i].a.handle == h)
                    break;
            if (g_pv_logged++ < 64)
                agx_log("kmt: PVAS: the fixed 0x%llx +0x%llx meets the parked allocation 0x%llx at 0x%llx +0x%llx of another device of this process: freed first", (unsigned long long)base,
                        (unsigned long long)(end - base), (unsigned long long)h, (unsigned long long)g_pv.e[hit].base, (unsigned long long)(g_pv.e[hit].end - g_pv.e[hit].base));
            if (i < sizeof o->keep / sizeof o->keep[0]) {
                o->keep[i].used = 0;
                (void)free_handle(o, &o->keep[i].a);
            }
            agx_pvas_del(&g_pv, o, h);
            continue;
        }
        for (i = 0; i < nasked; i++)
            seen += asked[i] == o;
        /* PVASALIAS (PVASWAIT, retired): an owner that is still BUSY after its release hook is asked again (up to 4 times, a short sleep between): the hook of the first ask can find the maintainer's submission
         * "not in flight" while another thread of the owner is still waiting for it (agx_kmt_wait_fence), and the second ask then waits for real */
        if (v == AGX_PVAS_BUSY && seen < 4 && nasked < 8 && o->rel_fn && g_pass_depth && g_pass_tid == GetCurrentThreadId()) {
            if (seen)
                Sleep(2);
            if (g_pv_logged++ < 64)
                agx_log("kmt: PVAS: the fixed pool 0x%llx +0x%llx meets the placed pool 0x%llx at 0x%llx of another device of this process: that device's finished pass is released first",
                        (unsigned long long)base, (unsigned long long)(end - base), (unsigned long long)h, (unsigned long long)g_pv.e[hit].base);
            asked[nasked++] = o;
            {   /* its one submission in flight (AsyncSubmit) completes first, bounded (the GPU runs the queue in order; a hang is the TDR's) */
                const ULONGLONG t0 = GetTickCount64();

                unsigned spins = 0;

                /* CPUBURN.md: was SwitchToThread for up to 2 s (a busy wait); now a few yields, then 1 ms sleeps */
                while (o->pend && o->pend_ctx != NULL && o->pend_ctx->compl_cpu != NULL && *o->pend_ctx->compl_cpu < o->pend_nsub && GetTickCount64() - t0 < 2000) {
                    if (spins++ < AGX_KWAIT_YIELD_ROUNDS)
                        SwitchToThread();
                    else
                        Sleep(1);
                }
            }
            o->rel_fn(o->rel_user);
            continue;
        }
        if (agx_gg_bits() & AGX_GG_LOGREG)   /* PVASALIAS: the state of the owner that did not give the pool up (never capped; the refused list is rare) */
            agx_log("kmt: PVAS: refusal state: owner %p pend %d pend_nsub %llu pend_fence %llu done %llu compl word %llu rel_fn %d asked %u pass_depth %u same_thread %d placed-handle 0x%llx",
                    (void *)o, (int)o->pend, (unsigned long long)o->pend_nsub, (unsigned long long)o->pend_fence, (unsigned long long)o->done,
                    (unsigned long long)(o->pend_ctx && o->pend_ctx->compl_cpu ? *o->pend_ctx->compl_cpu : 0), o->rel_fn != NULL, nasked, g_pass_depth, g_pass_tid == GetCurrentThreadId(), (unsigned long long)h);
        if (g_pv_logged++ < 64)
            agx_log("kmt: PVAS: the fixed %s 0x%llx +0x%llx meets the %s 0x%llx at 0x%llx +0x%llx of another device of this process: refused (VidMm would remap it silently)", is_pool ? "pool" : "resource",
                    (unsigned long long)base, (unsigned long long)(end - base), g_pv.e[hit].kind == AGX_PVAS_RES ? "resource" : "placed pool", (unsigned long long)h,
                    (unsigned long long)g_pv.e[hit].base, (unsigned long long)(g_pv.e[hit].end - g_pv.e[hit].base));
        return -1;
    }
    return -1;
}

static int alloc_win_body(agx_kmt *k, const agx_kmt_alloc_req *rq, agx_kmt_alloc *out);

/* P9HANG round 19: every allocation of every device goes into the process VA set; a fixed one first clears its range of the other devices (pv_clear) */
static int alloc_win(agx_kmt *k, const agx_kmt_alloc_req *rq, agx_kmt_alloc *out)
{
    uint64_t mb = 0, me = 0, alias = 0;
    int rc;

    if (!k || !rq || !out || rq->size == 0)
        return alloc_win_body(k, rq, out);
    pv_lock();
    if (rq->fixed) {
        agx_vidmm_range(rq->gpu_va, (rq->size + AGX_GPU_PAGE_SIZE - 1) & ~(uint64_t)(AGX_GPU_PAGE_SIZE - 1), &mb, &me);
        if (me <= AGX_LOW_VA_LIMIT)
            alias = AGX_LOW_VA_ALIAS_BASE;
        if (pv_clear(k, mb + alias, me + alias, rq->rt_resource == NULL) != 0) {
            pv_unlock();
            if (agx_gg_bits() & AGX_GG_LOGREG)   /* QALABELS (DESK219): the refusal that failed a whole command list (explorer, "pool role 0 va 0x0": the low-window alias of another device of the process) */
                agx_log("kmt: PVAS pv_clear refused the fixed range 0x%llx +0x%llx (alias 0x%llx, %s): AGX_KMT_E_TAKEN", (unsigned long long)rq->gpu_va, (unsigned long long)rq->size, (unsigned long long)alias,
                        rq->rt_resource ? "application resource" : "internal pool");
            return AGX_KMT_E_TAKEN;
        }
    }
    rc = alloc_win_body(k, rq, out);
    if (rc == AGX_KMT_OK) {
        if (!rq->fixed)
            agx_vidmm_range(out->gpu_va, out->size, &mb, &me);
        /* a fixed UMD-internal allocation is a pool (another device may evict it once parked); everything else (resources, VidMm-chosen VAs) is never taken from its owner */
        if (agx_pvas_add(&g_pv, k, out->handle, mb + alias, me + alias, rq->fixed && !rq->rt_resource ? AGX_PVAS_POOL : AGX_PVAS_RES) != 0 && g_pv_logged++ < 64)
            agx_log("kmt: PVAS: the process VA set is full (%u): 0x%llx is not guarded against the other devices", (unsigned)AGX_PVAS_MAX, (unsigned long long)out->handle);
    }
    pv_unlock();
    return rc;
}

static int alloc_win_body(agx_kmt *k, const agx_kmt_alloc_req *rq, agx_kmt_alloc *out)
{
    const int fixed = rq->fixed;
    const uint64_t gpu_va = rq->gpu_va, size = rq->size;
    const uint32_t kind = rq->kind, flags = rq->flags;
    void *const rt_resource = rq->rt_resource;
    D3D12DDICB_ALLOCATE_0022 allocate;
    D3D12DDI_ALLOCATION_INFO_0022 info;
    agx_alloc_priv priv;
    D3DDDI_MAPGPUVIRTUALADDRESS map;
    HRESULT hr;
    uint64_t rounded, map_base, map_size, alias = 0;

    if (!k || !out || size == 0 || size > (1ull << 36))
        return AGX_KMT_E_ARG;
    if (fixed && (gpu_va & (AGX_GPU_PAGE_SIZE - 1)))
        return AGX_KMT_E_ARG;
    if (fixed) {
        keep_free_overlap(k, gpu_va, size);
        kmt_check_remap(k, gpu_va, size);
    }
    /* every GPU allocation is a whole number of 64 KB pages (AGX_VIDMM_PAGE, the segment's page size): the KMD's CreateAllocation takes sizes of that granularity only */
    rounded = (size + AGX_VIDMM_PAGE - 1) & ~(uint64_t)(AGX_VIDMM_PAGE - 1);
    map_base = gpu_va;
    map_size = rounded;
    if (fixed) {
        /* VidMm maps whole 64 KB pages (the segment's page size, MEMORY-MODEL.md 6.2) at 64 KB aligned VAs; the proven layout's pools are 16 KiB aligned (pool at 0x18000, 0x8000 long, ...).
         * The mapping is widened outward to 64 KB pages and the pool is the part of it that starts map_off bytes in.  The generator's layout (next_va) guarantees that neighbouring pools never share a 64 KB page
         * and checks it on every pass (agxumd_gen1.c); the validator repeats the test for the target] */
        agx_vidmm_range(gpu_va, (size + AGX_GPU_PAGE_SIZE - 1) & ~(uint64_t)(AGX_GPU_PAGE_SIZE - 1), &map_base, &map_size);
        map_size -= map_base;
        if (map_base + map_size <= AGX_LOW_VA_LIMIT)
            alias = AGX_LOW_VA_ALIAS_BASE;  /* the low window (VA 0 table, pools below 32 MiB): VidMm never maps there (root entry 0) and BaseAddress 0 means "choose": map at the alias VA, the KMD writes the same pages at the low VA (core/agx_m2.h) */
        else if (map_base < AGX_LOW_VA_LIMIT)
            return AGX_KMT_E_NOSYS;         /* straddles the window's edge */
    }

    if (fixed) {
        /* D3D11-PATH D.9: VidMm maps a fixed BaseAddress over a live mapping of another allocation without an error (079d: the compose scenes' two render targets both at 0x10000080000), so
         * the overlap test of agxumd_kmt.h is made here, against the live application / opened ranges.  An application request is refused (its caller has a fallback: the swapchain window,
         * any VA).  POOLFIX.md: a UMD-internal pool over one is refused too, like the fake always did (113: dwm's layout pools inside its live 3456x2234 target, the target's pages remapped
         * to the pools).  Generator v1 asks agx_kmt_va_resource first and moves its pools (agxumd_gen1.c pool_fix), so this only fires on a caller that did not. */
        const int hit = agx_vamap_hit(&k->rmap, map_base + alias, map_base + alias + map_size);

        if (hit >= 0) {
            if (k->rmap_logged++ < 32 || (agx_gg_bits() & AGX_GG_LOGREG))   /* QALABELS: under LOGREG the E_TAKEN refusal is never silent */
                agx_log("kmt: fixed VA 0x%llx +0x%llx overlaps the live resource allocation 0x%llx at 0x%llx +0x%llx (VidMm would remap it silently)%s", (unsigned long long)(map_base + alias),
                        (unsigned long long)map_size, (unsigned long long)k->rmap.e[hit].handle, (unsigned long long)k->rmap.e[hit].base,
                        (unsigned long long)(k->rmap.e[hit].end - k->rmap.e[hit].base), rt_resource ? ": refused" : ": an internal pool, refused (POOLFIX.md)");
            return AGX_KMT_E_TAKEN;
        }
        if (rt_resource)                   /* INTEGRATION.md 100: internal pools still placed (the last pass before this resource) lose their range to it */
            for (uint32_t i = 0; i < k->pmap.n; i++)
                if (map_base + alias < k->pmap.e[i].end && k->pmap.e[i].base < map_base + alias + map_size && agx_vamap_hit_handle(&k->stolen, k->pmap.e[i].handle) < 0) {
                    agx_log("kmt: the resource at 0x%llx +0x%llx maps over the live internal allocation 0x%llx at 0x%llx: it is freed, not parked, when its pass releases it", (unsigned long long)(map_base + alias),
                            (unsigned long long)map_size, (unsigned long long)k->pmap.e[i].handle, (unsigned long long)k->pmap.e[i].base);
                    (void)agx_vamap_add(&k->stolen, k->pmap.e[i].handle, k->pmap.e[i].base, k->pmap.e[i].end);
                }
    }

    if (agx_alloc_priv_build(&priv, rq, fixed, map_base, map_size) != 0)   /* D3D11-PATH D.9: agxumd_allocpriv.h (the fake builds the same bytes) */
        return AGX_KMT_E_ARG;

    memset(&info, 0, sizeof info);
    info.pPrivateDriverData = &priv;
    info.PrivateDriverDataSize = sizeof priv;
    if (priv.flags & AGX_ALLOC_FLAG_PRIMARY) {   /* DISPLAY.md 2A: the runtime's primary flag on the one VidPN source of agxkmd (DisplayMode 1); a render-only KMD has no source and the runtime decides what it accepts */
        info.Flags = D3D12DDI_ALLOCATION_INFO_FLAGS_0022_PRIMARY;
        info.VidPnSourceId = rq->vidpn_source; /* W3: the source the primary belongs to (dxgkrnl checks it against that source's committed mode: 0xC01E0005 otherwise) */
    }

    memset(&allocate, 0, sizeof allocate);
    allocate.hResource = rt_resource;
    allocate.NumAllocations = 1;
    allocate.pAllocationInfo = &info;
    if (rt_resource) {
        /* D3D11-PATH D.9: the same description as the resource's private data too.  An opening process gets the allocation's copy in D3DDDI_OPENALLOCATIONINFO and the resource's in
         * D3D12DDIARG_OPENHEAP (pPrivateDriverData); OpenHeapAndResource reads the first and falls back to the second.  The KMD reads neither at the resource level (logged only). */
        allocate.pPrivateDriverData = &priv;
        allocate.PrivateDriverDataSize = sizeof priv;
    }

    hr = kcb_allocate(k, &allocate);
    if (FAILED(hr)) {
        KMTFAIL("pfnAllocateCb", hr);
        agx_log("kmt:   (size 0x%llx priv.size 0x%llx kind %u flags 0x%x fixed %d resource %p)", (unsigned long long)size, (unsigned long long)priv.size_bytes, (unsigned)kind, (unsigned)flags, fixed, rt_resource);
        return hr == E_INVALIDARG ? AGX_KMT_E_DENIED : AGX_KMT_E_FAIL;   /* D3D11-PATH D.27: E_INVALIDARG = VidMm's verdict on the allocation (rule 0x33bb), not on the VA */
    }
    agx_log("kmt: pfnAllocateCb ok: km resource 0x%llx handle 0x%x size 0x%llx (map 0x%llx+0x%llx)", (unsigned long long)allocate.hKMResource, (unsigned)info.hAllocation, (unsigned long long)size, (unsigned long long)map_base, (unsigned long long)map_size);

    /* GpuMmu map: the explicit form first (whole allocation in 4 KB pages, read/write, VA range up to the 42-bit space of QAI 13); when the runtime refuses it, the sparser forms follow (Max 0, then the original all-zero
     * request).  Every refusal is logged with the HRESULT: the 007 run showed no trace of which callback killed the allocation. */
    {
        static const UINT64 va_max = (1ull << 42) - 1;
        int form;

        hr = E_FAIL;
        for (form = 0; form < 3; form++) {
            memset(&map, 0, sizeof map);
            map.hPagingQueue = k->paging.hPagingQueue;
            map.hAllocation = info.hAllocation;
            if (form < 2) {
                map.SizeInPages = map_size / 4096;
                map.Protection.Write = 1;
                if (form == 0)
                    map.MaximumAddress = va_max;
            }
            if (fixed)
                map.BaseAddress = map_base + alias; /* AGX UNRESOLVED(win-fixed-va): built from the header, not observed */
            hr = k->a.kt->pfnMapGpuVirtualAddressCb(k->a.hRTDevice.handle, &map);
            if (hr == E_PENDING || !FAILED(hr)) {
                agx_log("kmt: pfnMapGpuVirtualAddressCb ok (form %d): hr=0x%08lx va 0x%llx fence %llu", form, (unsigned long)hr, (unsigned long long)map.VirtualAddress, (unsigned long long)map.PagingFenceValue);
                break;
            }
            KMTFAIL("pfnMapGpuVirtualAddressCb", hr);
            agx_log("kmt:   (form %d: size %llu pages, base 0x%llx, handle 0x%x, queue 0x%x)", form, (unsigned long long)map.SizeInPages, (unsigned long long)map.BaseAddress, (unsigned)map.hAllocation, (unsigned)map.hPagingQueue);
        }
    }
    if (hr != E_PENDING && FAILED(hr)) {
        D3D12DDICB_DEALLOCATE_0022 d;
        D3DKMT_HANDLE h = info.hAllocation;

        memset(&d, 0, sizeof d);
        d.NumAllocations = 1;
        d.HandleList = &h;
        (void)kcb_deallocate(k, &d);
        return AGX_KMT_E_FAIL;
    }
    /* E_PENDING: the mapping completes on the paging queue; map.PagingFenceValue orders later work after it: waited for here (the UMD uses the VA right away: generator pools, targets). */
    if (hr == E_PENDING && wait_paging(k, map.PagingFenceValue) != AGX_KMT_OK) {
        D3D12DDICB_DEALLOCATE_0022 d;
        D3DKMT_HANDLE h = info.hAllocation;

        agx_log("kmt: paging wait after the map timed out (fence %llu)", (unsigned long long)map.PagingFenceValue);
        memset(&d, 0, sizeof d);
        d.NumAllocations = 1;
        d.HandleList = &h;
        (void)kcb_deallocate(k, &d);
        return AGX_KMT_E_FAIL;
    }
    if (!rt_resource) {                      /* UMD-internal allocation (generator pools, stream buffers): resident from the start, like the runtime does for the application's heaps */
        uint64_t hnd = info.hAllocation, fence = 0;
        int rc = agx_kmt_make_resident(k, NULL, &hnd, 1, &fence);

        if (rc == AGX_KMT_E_PENDING)
            rc = wait_paging(k, fence);
        if (rc != AGX_KMT_OK) {
            D3D12DDICB_DEALLOCATE_0022 d;

            agx_log("kmt: residency of the new allocation 0x%x failed (rc %d)", (unsigned)info.hAllocation, rc);
            D3DKMT_HANDLE h = info.hAllocation;

            memset(&d, 0, sizeof d);
            d.NumAllocations = 1;
            d.HandleList = &h;
            (void)kcb_deallocate(k, &d);
            return AGX_KMT_E_FAIL;
        }
    }
    out->handle = info.hAllocation;
    out->gpu_va = fixed ? gpu_va : map.VirtualAddress;
    out->map_off = fixed ? (uint32_t)(gpu_va - map_base) : 0;
    out->size = (size + AGX_GPU_PAGE_SIZE - 1) & ~(uint64_t)(AGX_GPU_PAGE_SIZE - 1);   /* the size asked for in 16 KiB units (the target size of the ABI blob); the allocation behind it is whole 64 KB pages */
    out->cpu = NULL;
    out->held = 0;
    out->wr_role = 0;
    out->wr_bytes = 0;
    out->flags = flags;
    out->kind = kind;
    out->hkm_res = (uint64_t)(uintptr_t)rt_resource;   /* FEATURES K1: the runtime resource handle (D3DDDICB_DEALLOCATE2.hResource is the RUNTIME handle) */
    if (!rt_resource && fixed)               /* INTEGRATION.md 100 */
        (void)agx_vamap_add(&k->pmap, out->handle, map_base + alias, map_base + alias + map_size);
    if (rt_resource) {                       /* D3D11-PATH D.9: the range a later fixed request must not land on */
        const uint64_t mb = fixed ? map_base + alias : map.VirtualAddress, me = mb + map_size;

        if (agx_vamap_add(&k->rmap, out->handle, mb, me) != 0)
            agx_log("kmt: the resource range table is full (%u): 0x%llx +0x%llx is not guarded against an overlapping fixed request", (unsigned)AGX_VAMAP_MAX, (unsigned long long)mb, (unsigned long long)map_size);
    }
    live_add(k, out, rt_resource);
    return AGX_KMT_OK;
}

int agx_kmt_va_taken(agx_kmt *k, uint64_t gpu_va, uint64_t size)
{
    uint64_t mb, me, alias = 0;

    if (!k || !size || (gpu_va & (AGX_GPU_PAGE_SIZE - 1)))
        return 0;
    agx_vidmm_range(gpu_va, (size + AGX_GPU_PAGE_SIZE - 1) & ~(uint64_t)(AGX_GPU_PAGE_SIZE - 1), &mb, &me);
    if (me <= AGX_LOW_VA_LIMIT)
        alias = AGX_LOW_VA_ALIAS_BASE;      /* the same alias as alloc_win */
    if (agx_vamap_hit(&k->rmap, mb + alias, me + alias) >= 0)
        return 1;
    {   /* P9HANG round 19: a resource of another device of this process */
        int hit;

        pv_lock();
        hit = agx_pvas_other_res(&g_pv, k, mb + alias, me + alias);
        pv_unlock();
        return hit;
    }
}

/* POOLFIX.md: the 085 table holds resource and opened allocations only (internal pools are in pmap): the same test */
int agx_kmt_va_resource(agx_kmt *k, uint64_t gpu_va, uint64_t size)
{
    return agx_kmt_va_taken(k, gpu_va, size);
}

int agx_kmt_alloc_ex(agx_kmt *k, const agx_kmt_alloc_req *req, agx_kmt_alloc *out)
{
    return req ? alloc_win(k, req, out) : AGX_KMT_E_ARG;
}

int agx_kmt_alloc_buffer(agx_kmt *k, uint64_t size, uint32_t kind, uint32_t flags, void *rt_resource, agx_kmt_alloc *out)
{
    agx_kmt_alloc_req rq;

    memset(&rq, 0, sizeof rq);
    rq.size = size; rq.kind = kind; rq.flags = flags; rq.rt_resource = rt_resource;
    return alloc_win(k, &rq, out);
}

/* PERFPIPE 3: one keep-cache request; every 1024th is logged with the counters */
static void kp_note(agx_kmt *k)
{
    /* POOLFIT proof: every 1024th (was 8192, and only with a bit on) so a dwm log of either arm gives creates per submit; a log line only, no effect on the generated output */
    if (++k->kp_req % 1024u == 0)
        agx_log("kmt: PERFPIPE keep cache [dev %p]: %u requests, %u exact hits, %u hits on a larger parked pool, %u misses with a larger one parked (up to 2x), %u with only smaller ones, %u with none at the VA; parks: %u freed because the cache was full, %u evicted (LRU); %u parked pools freed because a new fixed range overlapped them", (void *)k, k->kp_req, k->kp_hit,
                k->kp_fit, k->kp_big, k->kp_small, k->kp_none, k->kp_full, k->kp_evict, k->kp_ovl);
}

int agx_kmt_alloc_buffer_at(agx_kmt *k, uint64_t gpu_va, uint64_t size, uint32_t kind, uint32_t flags, void *rt_resource, agx_kmt_alloc *out)
{
    agx_kmt_alloc_req rq;
    unsigned i;
    const uint64_t rsize = (size + AGX_GPU_PAGE_SIZE - 1) & ~(uint64_t)(AGX_GPU_PAGE_SIZE - 1);

    int big = -1, smaller = 0;
    const unsigned kn = keep_cap();

    if (k && out && !rt_resource) {
        for (i = 0; i < kn; i++)
            if (k->keep[i].used && k->keep[i].va == gpu_va && k->keep[i].size == rsize && k->keep[i].kind == kind && k->keep[i].flags == flags) {
                pv_lock();
                if (!k->keep[i].used) {    /* evicted by another device meanwhile */
                    pv_unlock();
                    break;
                }
                *out = k->keep[i].a;
                k->keep[i].used = 0;
                live_park(k, out->handle, 0);
                agx_pvas_park(&g_pv, k, out->handle, 0);
                k->kp_hit++;
                kp_note(k);
                pv_unlock();
                return AGX_KMT_OK;
            }
        for (i = 0; i < kn; i++)      /* PERFPIPE 3: what is parked at this VA when the size differs */
            if (k->keep[i].used && k->keep[i].va == gpu_va && k->keep[i].kind == kind && k->keep[i].flags == flags) {
                if (k->keep[i].size > rsize && k->keep[i].size <= 2 * rsize && big < 0)
                    big = (int)i;
                else
                    smaller = 1;
            }
        /* POOLFIT used to serve a request from a larger parked pool at the same VA here (part 2).  Removed: it was almost never hit where the churn was (the exact VA missed, not the size), and on hardware (ht1202T075347,
         * Explorer Home look) it made the KMD refuse 3 to 6 submits per look with why RANGE (7: a range of the record not in the staged memory): bit on with parts 2 alone +3, parts 1 and 4 alone 0, bit off 0. */
        kp_note(k);
        if (big >= 0)
            k->kp_big++;
        else if (smaller)
            k->kp_small++;
        else
            k->kp_none++;
    }
    /* M2-PREP 53: no exact match: alloc_win frees every parked allocation the new fixed range overlaps (keep_free_overlap) */
    memset(&rq, 0, sizeof rq);
    rq.fixed = 1; rq.gpu_va = gpu_va; rq.size = size; rq.kind = kind; rq.flags = flags; rq.rt_resource = rt_resource;
    return alloc_win(k, &rq, out);
}

/* OpenHeapAndResource: the creator's allocation, opened by the runtime in this device, mapped into this process' GPU address space (the same three forms as alloc_win).  Unverified on hardware: whether
 * dxgkrnl lets a second process' context map an allocation of the first (GpuMmu maps per context; the KMD's UpdateGpuVirtualAddress sees the per-allocation handle, not the per-device one). */
int agx_kmt_open_alloc(agx_kmt *k, uint64_t kmt_handle, uint64_t size, uint32_t kind, uint32_t flags, agx_kmt_alloc *out)
{
    D3DDDI_MAPGPUVIRTUALADDRESS map;
    HRESULT hr = E_FAIL;
    uint64_t rounded;
    int form;

    if (!k || !out || !kmt_handle || size == 0 || size > (1ull << 36))
        return AGX_KMT_E_ARG;
    rounded = (size + AGX_VIDMM_PAGE - 1) & ~(uint64_t)(AGX_VIDMM_PAGE - 1);
    for (form = 0; form < 3; form++) {
        memset(&map, 0, sizeof map);
        map.hPagingQueue = k->paging.hPagingQueue;
        map.hAllocation = (D3DKMT_HANDLE)kmt_handle;
        if (form < 2) {
            map.SizeInPages = rounded / 4096;
            map.Protection.Write = 1;
            if (form == 0)
                map.MaximumAddress = (1ull << 42) - 1;
        }
        hr = k->a.kt->pfnMapGpuVirtualAddressCb(k->a.hRTDevice.handle, &map);
        if (hr == E_PENDING || !FAILED(hr))
            break;
        KMTFAIL("pfnMapGpuVirtualAddressCb(open)", hr);
    }
    if (hr != E_PENDING && FAILED(hr))
        return AGX_KMT_E_FAIL;
    if (hr == E_PENDING && wait_paging(k, map.PagingFenceValue) != AGX_KMT_OK)
        return AGX_KMT_E_FAIL;
    memset(out, 0, sizeof *out);
    out->handle = kmt_handle;
    out->hkm_res = 0;
    out->gpu_va = map.VirtualAddress;
    out->size = (size + AGX_GPU_PAGE_SIZE - 1) & ~(uint64_t)(AGX_GPU_PAGE_SIZE - 1);
    out->flags = flags;
    out->kind = kind;
    if (agx_vamap_add(&k->rmap, kmt_handle, map.VirtualAddress, map.VirtualAddress + rounded) != 0)   /* D3D11-PATH D.9 */
        agx_log("kmt: the resource range table is full: the opened 0x%llx is not guarded", (unsigned long long)kmt_handle);
    pv_lock();
    (void)agx_pvas_add(&g_pv, k, kmt_handle, map.VirtualAddress, map.VirtualAddress + rounded, AGX_PVAS_RES);   /* P9HANG round 19 */
    pv_unlock();
    live_add(k, out, (void *)1);
    agx_log("kmt: opened allocation 0x%llx mapped at 0x%llx size 0x%llx", (unsigned long long)kmt_handle, (unsigned long long)out->gpu_va, (unsigned long long)out->size);
    return AGX_KMT_OK;
}

int agx_kmt_close_opened(agx_kmt *k, agx_kmt_alloc *a)
{
    D3DDDICB_FREEGPUVIRTUALADDRESS fr;

    if (!k || !a || !a->handle)
        return AGX_KMT_E_ARG;
    memset(&fr, 0, sizeof fr);
    fr.BaseAddress = a->gpu_va;
    fr.Size = (a->size + AGX_VIDMM_PAGE - 1) & ~(uint64_t)(AGX_VIDMM_PAGE - 1);
    if (k->a.kt->pfnFreeGpuVirtualAddressCb && FAILED(k->a.kt->pfnFreeGpuVirtualAddressCb(k->a.hRTDevice.handle, &fr)))
        KMTFAIL("pfnFreeGpuVirtualAddressCb(open)", E_FAIL);
    (void)agx_vamap_del(&k->rmap, a->handle);
    live_del(k, a->handle);
    pv_lock();
    agx_pvas_del(&g_pv, k, a->handle);
    pv_unlock();
    a->handle = 0;
    a->cpu = NULL;
    return AGX_KMT_OK;
}

static int free_handle_body(agx_kmt *k, agx_kmt_alloc *a);

/* P9HANG round 19: the entry leaves the process VA set with the allocation */
static int free_handle(agx_kmt *k, agx_kmt_alloc *a)
{
    const uint64_t h = a ? a->handle : 0;
    int rc;

    const uint64_t p9t = AGX_LAT3_ON() ? agx_query_now_ticks() : 0;   /* PERF9 LAT3 */
    pv_lock();
    rc = free_handle_body(k, a);
    if (rc == AGX_KMT_OK)
        agx_pvas_del(&g_pv, k, h);
    pv_unlock();
    if (p9t) {
        g_agx_lat3.p9_freeh += agx_query_now_ticks() - p9t;
        g_agx_lat3.p9_freehn++;
    }
    return rc;
}

static int free_handle_body(agx_kmt *k, agx_kmt_alloc *a)
{
    D3D12DDICB_DEALLOCATE_0022 d;
    D3DKMT_HANDLE h = (D3DKMT_HANDLE)a->handle;

    (void)agx_kmt_defer_settle(k, a->gpu_va, a->size);   /* PERF.md section 8 (the KMD settles at DestroyAllocation as well) */
    /* M2-PREP 53 experiment (AGXUMD_FREEVA=1 / HKLM SOFTWARE\\AgxUmd\\FreeVa): release the GPU VA mapping explicitly before the allocation goes (the normal free never did: the mapping was left to the
     * deallocation, and the next allocation at the same VA raced the lazy unmap) */
    if (agx_kmt_knob("AGXUMD_FREEVA", "FreeVa", 0) && k->a.kt->pfnFreeGpuVirtualAddressCb) {
        D3DDDICB_FREEGPUVIRTUALADDRESS fr;
        uint64_t b, e;
        HRESULT fhr;

        agx_vidmm_range(a->gpu_va, a->size, &b, &e);
        memset(&fr, 0, sizeof fr);
        fr.BaseAddress = b + (e <= AGX_LOW_VA_LIMIT ? AGX_LOW_VA_ALIAS_BASE : 0);
        fr.Size = e - b;
        fhr = k->a.kt->pfnFreeGpuVirtualAddressCb(k->a.hRTDevice.handle, &fr);
        agx_log("kmt: FreeGpuVirtualAddress 0x%llx +0x%llx: hr=0x%08lx", (unsigned long long)fr.BaseAddress, (unsigned long long)fr.Size, (unsigned long)fhr);
    }
    if (a->held && a->cpu) {   /* PERF.md section 7: the kept view goes first */
        D3DDDICB_UNLOCK2 u;

        memset(&u, 0, sizeof u);
        u.hAllocation = (D3DKMT_HANDLE)a->handle;
        if (FAILED(k->a.kt->pfnUnlock2Cb(k->a.hRTDevice.handle, &u)))
            agx_log("kmt: unlock of the held view of 0x%llx before its free failed", (unsigned long long)a->handle);
        a->cpu = NULL;
        a->held = 0;
    }
    memset(&d, 0, sizeof d);
    d.NumAllocations = 1;
    d.HandleList = &h;
    {
        HRESULT dhr = kcb_deallocate(k, &d);
        if (FAILED(dhr) && a->hkm_res) {
            /* FEATURES K1 (keyed mutex, hwtry ht1129T104952): the allocation of a SHARED resource is refused with E_INVALIDARG when named alone; the runtime's resource has to go as a whole
             * (hResource, no allocation list), else the kernel resource (and the keyed mutex's owner) lives past the device.  Only ever reached after the old call failed. */
            D3D12DDICB_DEALLOCATE_0022 r;

            memset(&r, 0, sizeof r);
            r.hResource = (HANDLE)(uintptr_t)a->hkm_res;   /* the runtime resource handle */
            agx_log("kmt: Deallocate of 0x%llx refused hr=0x%08lx: retry as the whole kernel resource 0x%llx", (unsigned long long)h, (unsigned long)dhr, (unsigned long long)a->hkm_res);
            dhr = kcb_deallocate(k, &r);
            agx_log("kmt: Deallocate of kernel resource 0x%llx hr=0x%08lx", (unsigned long long)a->hkm_res, (unsigned long)dhr);
        }
        if (FAILED(dhr)) {
            agx_log("kmt: Deallocate of 0x%llx failed hr=0x%08lx", (unsigned long long)h, (unsigned long)dhr);   /* FEATURES K1 */
            return AGX_KMT_E_FAIL;
        }
    }
    kmt_note_freed(k, a->gpu_va, a->size);
    agx_dirty_forget(&k->dirty, a->gpu_va, a->size);
    (void)agx_vamap_del(&k->rmap, a->handle);
    (void)agx_vamap_del(&k->pmap, a->handle);
    (void)agx_vamap_del(&k->stolen, a->handle);
    live_del(k, a->handle);
    a->handle = 0;
    a->cpu = NULL;
    return AGX_KMT_OK;
}

int agx_kmt_free(agx_kmt *k, agx_kmt_alloc *a)
{
    if (!k || !a || !a->handle)
        return AGX_KMT_E_ARG;
    return free_handle(k, a);
}

/* 028: like agx_kmt_free for a fixed-VA allocation of agx_kmt_alloc_buffer_at (rt_resource NULL); the allocation is parked and agx_kmt_alloc_buffer_at hands it out again for the same VA / size / kind / flags.
 * The caller must not rely on zero contents of a reused allocation. A full cache frees. */
static int free_keep_body(agx_kmt *k, agx_kmt_alloc *a);

int agx_kmt_free_keep(agx_kmt *k, agx_kmt_alloc *a)
{
    int rc;

    pv_lock();                    /* P9HANG round 19: another device may evict from this cache */
    rc = free_keep_body(k, a);
    pv_unlock();
    return rc;
}

static int free_keep_body(agx_kmt *k, agx_kmt_alloc *a)
{
    unsigned i;

    if (!k || !a || !a->handle)
        return AGX_KMT_E_ARG;
    if (agx_vamap_hit_handle(&k->stolen, a->handle) >= 0)     /* INTEGRATION.md 100: its range belongs to a resource now */
        return free_handle(k, a);
    {
        const unsigned kn = keep_cap();
        unsigned lru = 0;
        int slot = -1;

        for (i = 0; i < kn; i++) {
            if (!k->keep[i].used) {
                slot = (int)i;
                break;
            }
            if ((int32_t)(k->keep[i].seq - k->keep[lru].seq) < 0)
                lru = i;
        }
        if (slot < 0 && (pf_part(1) || (agx_gg_bits() & AGX_GG_CHAINBLOB))) {   /* PERFPIPE 3 (CHAINBLOB: 16 pool sets of about 20 pools each): full: the pool parked the longest ago goes, this one is kept */
            k->keep[lru].used = 0;
            if (k->keep[lru].a.handle)
                (void)free_handle(k, &k->keep[lru].a);
            k->kp_evict++;
            slot = (int)lru;
        }
        if (slot >= 0) {
            i = (unsigned)slot;
            k->keep[i].used = 1;
            k->keep[i].va = a->gpu_va;
            k->keep[i].size = a->size;
            k->keep[i].kind = a->kind;
            k->keep[i].flags = a->flags;
            k->keep[i].seq = ++k->keep_seq;
            k->keep[i].a = *a;
            if (!a->held)
                k->keep[i].a.cpu = NULL;   /* PERF.md section 7: a held view parks with the allocation */
            live_park(k, a->handle, 1);
            agx_pvas_park(&g_pv, k, a->handle, 1);
            a->handle = 0;
            a->cpu = NULL;
            a->held = 0;
            return AGX_KMT_OK;
        }
    }
    k->kp_full++;
    return free_handle(k, a);
}

int agx_kmt_lock(agx_kmt *k, agx_kmt_alloc *a, void **cpu)
{
    D3DDDICB_LOCK2 l;

    if (!k || !a || !cpu || !a->handle)
        return AGX_KMT_E_ARG;
    if (a->flags & AGX_KMT_ALLOC_GPU_ONLY) {   /* swap2: CpuVisible 0 in the KMD: a Lock would fail in dxgkrnl anyway */
        agx_log("kmt: lock of GPU-only allocation 0x%llx refused (shared swapchain target: no CPU view)", (unsigned long long)a->handle);
        return AGX_KMT_E_ARG;
    }
    (void)agx_kmt_defer_settle(k, a->gpu_va, a->size);   /* PERF.md section 8: the deferred target invalidates run before a CPU view of them */
    memset(&l, 0, sizeof l);
    l.hAllocation = (D3DKMT_HANDLE)a->handle;
    {
        HRESULT hr = k->a.kt->pfnLock2Cb(k->a.hRTDevice.handle, &l);

        if (FAILED(hr)) {
            KMTFAIL("pfnLock2Cb", hr);
            agx_log("kmt:   (handle 0x%llx)", (unsigned long long)a->handle);
            return AGX_KMT_E_FAIL;
        }
    }
    a->cpu = (uint8_t *)l.pData + a->map_off;
    *cpu = a->cpu;
    agx_dirty_lock(&k->dirty, a->gpu_va, a->size);
    agx_log("kmt: lock handle 0x%llx gpu_va 0x%llx size 0x%llx cpu %p", (unsigned long long)a->handle, (unsigned long long)a->gpu_va, (unsigned long long)a->size, (void *)a->cpu);
    return AGX_KMT_OK;
}

int agx_kmt_lock_held(agx_kmt *k, agx_kmt_alloc *a, void **cpu)
{
    int rc;

    if (!k || !a || !cpu || !a->handle)
        return AGX_KMT_E_ARG;
    if (a->held && a->cpu) {                  /* kept from an earlier pass: no kernel call */
        *cpu = a->cpu;
        return AGX_KMT_OK;
    }
    rc = agx_kmt_lock(k, a, cpu);
    if (rc != AGX_KMT_OK)
        return rc;
    a->held = 1;
    agx_dirty_unlock(&k->dirty, a->gpu_va, a->size);   /* the dirty record sees the lock window of a write, not the kept view */
    return AGX_KMT_OK;
}

void agx_kmt_note_written(agx_kmt *k, uint64_t va, uint64_t len)
{
    if (!k || !len)
        return;
    agx_dirty_lock(&k->dirty, va, len);
    agx_dirty_unlock(&k->dirty, va, len);
}

int agx_kmt_dirty_take(agx_kmt *k, uint64_t *va, uint64_t *size, uint32_t cap)
{
    return k ? agx_dirty_take(&k->dirty, va, size, cap) : -1;
}

void agx_kmt_dirty_readd(agx_kmt *k, uint64_t va, uint64_t size)
{
    if (k)
        agx_dirty_readd(&k->dirty, va, size);
}

int agx_kmt_unlock(agx_kmt *k, agx_kmt_alloc *a)
{
    D3DDDICB_UNLOCK2 u;

    if (!k || !a || !a->handle)
        return AGX_KMT_E_ARG;
    memset(&u, 0, sizeof u);
    u.hAllocation = (D3DKMT_HANDLE)a->handle;
    a->cpu = NULL;
    a->held = 0;
    agx_dirty_unlock(&k->dirty, a->gpu_va, a->size);
    {
        HRESULT hr = k->a.kt->pfnUnlock2Cb(k->a.hRTDevice.handle, &u);

        if (FAILED(hr)) {
            KMTFAIL("pfnUnlock2Cb", hr);
            return AGX_KMT_E_FAIL;
        }
    }
    return AGX_KMT_OK;
}

int agx_kmt_wait_paging(agx_kmt *k, uint64_t paging_fence)
{
    return k ? wait_paging(k, paging_fence) : AGX_KMT_E_ARG;
}

int agx_kmt_make_resident(agx_kmt *k, void *rt_paging_queue, const uint64_t *handles, uint32_t count, uint64_t *paging_fence)
{
    D3DDDI_MAKERESIDENT mr;
    D3DKMT_HANDLE *list;
    HRESULT hr;
    D3D12DDI_HRTPAGINGQUEUE pq;
    D3DKMT_HANDLE list0;

    if (!k || !paging_fence || (count && !handles))
        return AGX_KMT_E_ARG;
    *paging_fence = 0;
    if (count == 0)
        return AGX_KMT_OK;
    list = (D3DKMT_HANDLE *)malloc(sizeof *list * count);
    if (!list)
        return AGX_KMT_E_NOMEM;
    for (uint32_t i = 0; i < count; i++)
        list[i] = (D3DKMT_HANDLE)handles[i];
    memset(&mr, 0, sizeof mr);
    mr.hPagingQueue = rt_paging_queue ? 0 : k->paging.hPagingQueue;   /* the runtime substitutes its own paging queue (pq below) for the application's heaps; UMD-internal ones use ours (waited on by wait_paging) [unverified] */
    mr.NumAllocations = count;
    mr.AllocationList = list;
    pq.handle = rt_paging_queue;
    list0 = list[0];
    hr = E_FAIL;
    if ((!rt_paging_queue || k->a.d3d11) && k->a.kt->pfnMakeResidentCb) {      /* UMD-internal: our own kernel paging queue (mr.hPagingQueue is a kernel handle), so the kernel-level callback is the matching one; the runtime's callback wants a runtime paging queue handle */
        hr = k->a.kt->pfnMakeResidentCb(k->a.hRTDevice.handle, &mr);
        if (FAILED(hr) && hr != E_PENDING) {
            KMTFAIL("kt->pfnMakeResidentCb", hr);
            mr.NumAllocations = count;
            hr = E_FAIL;
        }
    }
    if (hr == E_FAIL && !k->a.d3d11)
        hr = k->a.um->pfnMakeResidentCb(k->a.hRTDevice, pq, &mr);
    free(list);
    if (hr == E_PENDING) {
        *paging_fence = mr.PagingFenceValue;
        return AGX_KMT_E_PENDING;
    }
    if (FAILED(hr)) {
        KMTFAIL("pfnMakeResidentCb", hr);
        agx_log("kmt:   (%u allocations, first 0x%x, queue 0x%x, trim %llu)", (unsigned)count, (unsigned)list0, (unsigned)mr.hPagingQueue, (unsigned long long)mr.NumBytesToTrim);
        return AGX_KMT_E_FAIL;
    }
    *paging_fence = mr.PagingFenceValue;
    return AGX_KMT_OK;
}

int agx_kmt_evict(agx_kmt *k, const uint64_t *handles, uint32_t count)
{
    D3DDDICB_EVICT ev;
    D3DKMT_HANDLE *list;
    HRESULT hr;

    if (!k || (count && !handles))
        return AGX_KMT_E_ARG;
    if (count == 0)
        return AGX_KMT_OK;
    list = (D3DKMT_HANDLE *)malloc(sizeof *list * count);
    if (!list)
        return AGX_KMT_E_NOMEM;
    for (uint32_t i = 0; i < count; i++)
        list[i] = (D3DKMT_HANDLE)handles[i];
    memset(&ev, 0, sizeof ev);
    ev.NumAllocations = count;
    ev.AllocationList = list;
    hr = k->a.d3d11 ? k->a.kt->pfnEvictCb(k->a.hRTDevice.handle, &ev) : k->a.um->pfnEvictCb(k->a.hRTDevice, &ev);
    free(list);
    if (FAILED(hr)) {
        KMTFAIL("pfnEvictCb", hr);
        return AGX_KMT_E_FAIL;
    }
    return AGX_KMT_OK;
}

int agx_kmt_ctx_create(agx_kmt *k, void *rt_queue, uint64_t usc_exec_base, agx_kmt_ctx **out)
{
    return agx_kmt_ctx_create_node(k, rt_queue, 0, usc_exec_base, out);
}

int agx_kmt_ctx_create_node(agx_kmt *k, void *rt_queue, uint32_t node, uint64_t usc_exec_base, agx_kmt_ctx **out)
{
    D3DDDICB_CREATECONTEXTVIRTUAL cc;
    agx_ctx_priv priv;
    agx_kmt_ctx *c;
    HRESULT hr;

    if (!k || !out || (usc_exec_base & 0xFFFFFFFFull))
        return AGX_KMT_E_ARG;
    c = (agx_kmt_ctx *)calloc(1, sizeof *c);
    if (!c)
        return AGX_KMT_E_NOMEM;
    c->rt.handle = rt_queue;
    c->usc_exec_base = usc_exec_base;
    {   /* D3D11-PATH D.15: the completion word buffer of this context, made before the context so its VA goes into the private data; VidMm chooses the VA (no two live buffers share one) */
        agx_kmt_alloc_req rq;
        void *cpu = NULL;

        memset(&rq, 0, sizeof rq);
        rq.size = AGX_COMPL_BYTES;
        rq.kind = AGX_ALLOC_KIND_BUFFER;
        rq.flags = AGX_KMT_ALLOC_CPU_VISIBLE;
        if (alloc_win(k, &rq, &c->compl_alloc) != AGX_KMT_OK) {
            agx_log("kmt: the context's completion word buffer could not be made: the context is not created");
            free(c);
            return AGX_KMT_E_FAIL;
        }
        if (agx_kmt_lock(k, &c->compl_alloc, &cpu) != AGX_KMT_OK) {
            agx_log("kmt: the context's completion word buffer could not be locked: the context is not created");
            (void)agx_kmt_free(k, &c->compl_alloc);
            free(c);
            return AGX_KMT_E_FAIL;
        }
        c->compl_va = c->compl_alloc.gpu_va;
        memset(cpu, 0, 64);
        ((volatile uint64_t *)cpu)[AGX_COMPL_COOKIE_OFF / 8] = AGX_COMPL_COOKIE(c->compl_va);   /* the KMD writes the word only into the page that holds this */
        MemoryBarrier();
        c->compl_cpu = (volatile const uint64_t *)cpu;
    }
    memset(&priv, 0, sizeof priv);
    priv.magic = AGX_CTX_MAGIC;
    priv.version = AGX_SUBMIT_VERSION;
    priv.node = (uint16_t)node;
    priv.usc_exec_base = usc_exec_base;
    priv.compl_va = c->compl_va;
    memset(&cc, 0, sizeof cc);
    cc.NodeOrdinal = node;
    cc.EngineAffinity = 1;
    cc.pPrivateDriverData = &priv;
    cc.PrivateDriverDataSize = sizeof priv;
    hr = k->a.d3d11 ? k->a.kt->pfnCreateContextVirtualCb(k->a.hRTDevice.handle, &cc) : k->a.um->pfnCreateContextVirtualCb(c->rt, &cc);
    if (FAILED(hr)) {
        KMTFAIL("pfnCreateContextVirtualCb", hr);
        (void)agx_kmt_unlock(k, &c->compl_alloc);
        (void)agx_kmt_free(k, &c->compl_alloc);
        free(c);
        return AGX_KMT_E_FAIL;
    }
    c->hContext = cc.hContext;
    k->last_ctx = cc.hContext;   /* PERF.md section 13: escape mode 3 */
    kwait_fence_create(k, c);
    agx_log("kmt: context 0x%llx: completion word at va 0x%llx, cpu %p, handle 0x%llx, cookie 0x%llx", (unsigned long long)(uintptr_t)cc.hContext, (unsigned long long)c->compl_va,
            (void *)c->compl_cpu, (unsigned long long)c->compl_alloc.handle, (unsigned long long)AGX_COMPL_COOKIE(c->compl_va));
    *out = c;
    return AGX_KMT_OK;
}

void agx_kmt_ctx_destroy(agx_kmt *k, agx_kmt_ctx *c)
{
    D3DDDICB_DESTROYCONTEXT d;

    if (!k || !c)
        return;
    if (c->hContext) {
        memset(&d, 0, sizeof d);
        d.hContext = c->hContext;
        const HRESULT dhr = (k->a.d3d11 ? k->a.kt->pfnDestroyContextCb(k->a.hRTDevice.handle, &d) : k->a.um->pfnDestroyContextCb(c->rt, &d));   /* FEATURES K1: logged */
        agx_log("kmt: DestroyContext 0x%llx hr=0x%08lx", (unsigned long long)d.hContext, (unsigned long)dhr);
    }
    kwait_fence_destroy(k, c);
    if (k->pend_ctx == c) {
        k->pend = 0;   /* its in-flight submission went with the context */
        k->pend_ctx = NULL;   /* also when the submission was already done: the LOGREG line reads pend_ctx whatever pend says */
    }
    if (c->compl_alloc.handle) {   /* D3D11-PATH D.15: after the context, so the KMD never resolves its word to a freed (or reused) VA */
        (void)agx_kmt_unlock(k, &c->compl_alloc);
        (void)agx_kmt_free(k, &c->compl_alloc);
    }
    free(c);
}

/* the completion wait of the submission that made the process count nsub (fence_value on c): the kernel wait on the context's monitored fence, else the bounded spin (agxumd_kwait.h) */
static int wait_done(agx_kmt *k, agx_kmt_ctx *c, uint64_t nsub, uint64_t fence_value, ULONGLONG ts0, ULONGLONG ts1)
{
    {
        struct { agx_kmt *k; agx_kmt_ctx *c; } kc = {k, c};
        struct agx_kwait_ops ops = {&kc, kwait_op_signal, kwait_op_wait, kwait_op_now, kwait_op_yield, kwait_op_sleep1};
        int how = 0;
        struct agx_kwait kw = k->kw;
        const unsigned hits0 = k->kw.kernel_hits;

        if (c->hFence == 0)
            kw.enabled = 0;
        (void)agx_kwait_complete(&kw, &ops, c->compl_cpu, nsub, fence_value, &how);
        k->kw.broken = kw.broken;
        k->kw.kernel_waits = kw.kernel_waits;
        k->kw.kernel_hits = kw.kernel_hits;
        k->kw.spin_rounds_total = kw.spin_rounds_total;
        if (!kw.enabled && k->kw.enabled && c->hFence != 0) {
            k->kw.enabled = 0;
            agx_log("kmt: kernel completion wait dropped after %u wait(s), %u satisfied: spin wait from now on", kw.kernel_waits, kw.kernel_hits);
        }
        if (nsub <= 3 || nsub % 100 == 0)
            agx_log("kmt: kwait %s: %u kernel waits, %u satisfied, %u spin rounds in all", how == 1 ? "kernel" : how == 2 ? "kernel+spin" : how == 3 ? "kernel (fence without the word)" : "spin", kw.kernel_waits, kw.kernel_hits, kw.spin_rounds_total);
        if (nsub <= 3 || ts1 - ts0 > 500 || GetTickCount64() - ts1 > 500)
            agx_log("kmt: submission %llu: SubmitCommand %llu ms, completion wait %llu ms", (unsigned long long)nsub, (unsigned long long)(ts1 - ts0), (unsigned long long)(GetTickCount64() - ts1));
        if (*c->compl_cpu >= nsub) {
            if (fence_value > k->done)
                k->done = fence_value;
        } else if (how == 3) {
            /* D3D11-SUBMIT-PRESENT.md: dxgkrnl signalled the fence but agxkmd never wrote the word.  Seen when the runtime removed the device first (d3d11 SubmitCommandCB returns S_OK without
             * D3DKMTSubmitCommand once its device-removed reason is set; D3DKMTMarkDeviceAsError then signals the context's fences).  dxgkrnl's view is "complete": nothing of ours runs on the
             * GPU, so the fence counts as done (no later wait on it), no 10 s spin; the caller gets a failed submission, never a device error from here */
            if (fence_value > k->done)
                k->done = fence_value;
            agx_log("kmt: submission %llu (fence %llu) ctx 0x%llx: dxgkrnl signalled the fence, the completion word stayed at %llu after %u ms: the job did not run on agxkmd (a device the runtime "
                    "had already removed skips pfnSubmitCommandCb: look for 'd3d11 device error' / 'D3D11: Removing Device' before it; else a refused or discarded packet: KMD SCV crumbs); not waited for",
                    (unsigned long long)nsub, (unsigned long long)fence_value, (unsigned long long)(uintptr_t)c->hContext, (unsigned long long)*c->compl_cpu, (unsigned)AGX_KWAIT_FENCE_GRACE_MS);
            return AGX_KMT_E_FAIL;
        } else {
            agx_log("kmt: the completion word did not reach %llu within 10 s (at %llu)", (unsigned long long)nsub, (unsigned long long)*c->compl_cpu);
            agx_log("kmt:   context 0x%llx: word at va 0x%llx, cpu %p; the cookie there reads 0x%llx (written 0x%llx): compare with the KMD's 'completion word of context' / GPUDIAG ev lines (va -> pa)",
                    (unsigned long long)(uintptr_t)c->hContext, (unsigned long long)c->compl_va, (const void *)c->compl_cpu, (unsigned long long)c->compl_cpu[AGX_COMPL_COOKIE_OFF / 8],
                    (unsigned long long)AGX_COMPL_COOKIE(c->compl_va));
            if (how == 2 && kw.kernel_hits > hits0)   /* D3D11-PATH D.13: this submission's kernel wait was satisfied */
                agx_log("kmt: but the context's fence %llu WAS signalled: dxgkrnl completed the submission without agxkmd running it (a refused DdiSubmitCommandVirtual = device error 0x13, a "
                        "discarded packet, or a refusal that did not write the word): read the KMD's SCV / compl crumbs and the GPUDIAG scv line", (unsigned long long)fence_value);
            return AGX_KMT_E_FAIL;
        }
    }
    return AGX_KMT_OK;
}

static int submit_common(agx_kmt *k, agx_kmt_ctx *c, const agx_kmt_submit_args *args, uint64_t *fence_value, int nowait)
{
    D3DDDICB_SUBMITCOMMAND sc;
    HRESULT hr;

    if (!k || !c || !args || !fence_value || !args->priv || !args->priv_size)
        return AGX_KMT_E_ARG;
    memset(&sc, 0, sizeof sc);
    sc.Commands = args->dma_va;
    sc.CommandLength = args->dma_length;
    sc.BroadcastContextCount = 1;
    sc.BroadcastContext[0] = c->hContext;
    sc.pPrivateDriverData = (VOID *)args->priv;
    sc.PrivateDriverDataSize = args->priv_size;
    if (agx_dump_on())
        dump_submission(k, c, args);
    if (k->nsub < 16) {   /* 149: the first submissions of a device are on disk BEFORE the call: dxgkrnl breaks into the kernel debugger inside D3DKMTSubmitCommand when a DWM submission fails
                           * (NtGdiDdDDISubmitCommand, g_DwmRenderDebugMode), which kills the process with its buffered lines (148 DM3: 0x3B STATUS_BREAKPOINT) */
        agx_log("kmt: SubmitCommand #%llu ctx 0x%llx: dma va 0x%llx len %u, private %u bytes", (unsigned long long)k->nsub + 1, (unsigned long long)(uintptr_t)c->hContext,
                (unsigned long long)sc.Commands, (unsigned)sc.CommandLength, (unsigned)sc.PrivateDriverDataSize);
        agx_log_flush();
    }
    ULONGLONG ts0 = GetTickCount64();
    const uint64_t q0 = AGX_LAT3_ON() ? agx_query_now_ticks() : 0;   /* PERF.md section 7 */
    hr = k->a.kt->pfnSubmitCommandCb(k->a.hRTDevice.handle, &sc);
    const uint64_t q1 = AGX_LAT3_ON() ? agx_query_now_ticks() : 0;
    ULONGLONG ts1 = GetTickCount64();
    if (FAILED(hr)) {
        KMTFAIL("pfnSubmitCommandCb", hr);
        return AGX_KMT_E_FAIL;
    }
    /* the kernel assigns SubmissionFenceId; this is the UMD-side count, monotonic per context */
    *fence_value = ++c->submitted;
    k->nsub++;
    c->nsub++;
    if (c->compl_cpu == NULL) {
        agx_log("kmt: no completion word buffer: the submission cannot be waited for");
        return AGX_KMT_E_FAIL;
    }
    if (nowait) {
        k->pend = 1;
        k->pend_nsub = c->nsub;
        k->pend_fence = *fence_value;
        k->pend_ctx = c;
        agx_lat3_submit(q0, q1, 0);
        return AGX_KMT_OK;
    }
    {
        const int rc = wait_done(k, c, c->nsub, *fence_value, ts0, ts1);

        agx_lat3_submit(q0, q1, AGX_LAT3_ON() ? agx_query_now_ticks() : 0);
        return rc;
    }
}

int agx_kmt_submit(agx_kmt *k, agx_kmt_ctx *c, const agx_kmt_submit_args *args, uint64_t *fence_value)
{
    return submit_common(k, c, args, fence_value, 0);
}

int agx_kmt_submit_raw(agx_kmt *k, agx_kmt_ctx *c, const agx_kmt_submit_args *args)
{
    D3DDDICB_SUBMITCOMMAND sc;
    HRESULT hr;

    if (!k || !c || !args || !args->priv || !args->priv_size)
        return AGX_KMT_E_ARG;
    memset(&sc, 0, sizeof sc);
    sc.Commands = args->dma_va;
    sc.CommandLength = args->dma_length;
    sc.BroadcastContextCount = 1;
    sc.BroadcastContext[0] = c->hContext;
    sc.pPrivateDriverData = (VOID *)args->priv;
    sc.PrivateDriverDataSize = args->priv_size;
    hr = k->a.kt->pfnSubmitCommandCb(k->a.hRTDevice.handle, &sc);
    if (FAILED(hr)) {
        KMTFAIL("pfnSubmitCommandCb (node-1 job)", hr);
        return AGX_KMT_E_FAIL;
    }
    c->submitted++;
    return AGX_KMT_OK;
}

int agx_kmt_submit_nowait(agx_kmt *k, agx_kmt_ctx *c, const agx_kmt_submit_args *args, uint64_t *fence_value)
{
    return submit_common(k, c, args, fence_value, 1);
}

int agx_kmt_wait_fence(agx_kmt *k, uint64_t fence_value)
{
    ULONGLONG t = GetTickCount64();

    if (!k)
        return AGX_KMT_E_ARG;
    if (!k->pend || fence_value <= k->done)
        return AGX_KMT_OK;
    /* PVASWAIT / PVASALIAS (retired, always on): the in-flight record stays until the wait is over.  Cleared first (the old order), a second thread (another device's release hook of the process, agx_kmt_set_release_hook,
     * or this device's Blt Present on its own thread) saw "nothing in flight" while the first still waited, did not release the pass memory, and its own pool request was refused */
    {
        agx_kmt_ctx *const pc = k->pend_ctx;
        const uint64_t pn = k->pend_nsub, pf = k->pend_fence;
        int rc;

        rc = wait_done(k, pc, pn, pf, t, t);
        if (rc == AGX_KMT_OK && k->pend && k->pend_nsub == pn)
            k->pend = 0;
        return rc;
    }
}

/* one pfnEscapeCb with the handle pair of `mode` (see esc_mode); the buffer holds the input on entry */
static HRESULT kmt_escape_call(agx_kmt *k, int mode, void *buf, UINT size)
{
    D3DDDICB_ESCAPE e;

    memset(&e, 0, sizeof e);
    e.pPrivateDriverData = buf;
    e.PrivateDriverDataSize = size;
    if (mode == 3)
        e.hContext = k->last_ctx;
    return k->a.kt->pfnEscapeCb(mode == 2 ? k->a.hRTAdapter.handle : k->a.hRTDevice.handle, &e);
}

int agx_kmt_escape(agx_kmt *k, const void *in, uint32_t in_size, void *out, uint32_t out_size)
{
    HRESULT hr = E_FAIL;
    void *buf;
    const UINT size = in_size > out_size ? in_size : out_size;
    static const int ladder[3] = { 2, 1, 3 };

    if (!k || (in_size && !in) || (out_size && !out))
        return AGX_KMT_E_ARG;
    /* the escape buffer is in/out in place: copy the input in, copy the (possibly rewritten) bytes out */
    buf = malloc(size ? size : 1);
    if (!buf)
        return AGX_KMT_E_NOMEM;
    if (k->esc_ladder < 0)
        k->esc_ladder = agx_kmt_knob("AGXUMD_BUSY", "Busy", AGXUMD_DEF_BUSY) & 1;
    if (!k->esc_ladder || k->esc_mode > 0) {   /* the old call (switch off), or the pair that worked before */
        const int mode = k->esc_ladder ? k->esc_mode : 1;

        memset(buf, 0, size);
        if (in_size)
            memcpy(buf, in, in_size);
        hr = kmt_escape_call(k, mode, buf, size);
        if (FAILED(hr))
            KMTFAIL("pfnEscapeCb", hr);
    } else if (k->esc_mode == 0) {           /* PERF.md section 13: the first escape of the device tries the pairs in order and keeps the first that works */
        for (int i = 0; i < 3; i++) {
            if (ladder[i] == 3 && !k->last_ctx)
                continue;
            memset(buf, 0, size);
            if (in_size)
                memcpy(buf, in, in_size);
            hr = kmt_escape_call(k, ladder[i], buf, size);
            agx_log("kmt: escape handle pair %d (%s) -> hr=0x%08lx", ladder[i], ladder[i] == 2 ? "adapter" : ladder[i] == 1 ? "device" : "device + context", (unsigned long)hr);
            if (SUCCEEDED(hr)) {
                k->esc_mode = ladder[i];
                break;
            }
        }
        if (FAILED(hr))
            k->esc_mode = -1;
    }
    if (SUCCEEDED(hr) && out_size)
        memcpy(out, buf, out_size);
    free(buf);
    return FAILED(hr) ? AGX_KMT_E_FAIL : AGX_KMT_OK;
}

#define agx_kmt_defer_log(k, line) ((void)(k), agx_log("%s", line))

/* ---- PERF.md section 8: pending (deferred) target invalidates ---- */
int agx_kmt_defer_ready(agx_kmt *k)
{
    if (!k)
        return 0;
    if (k->dirty.settle_state == 0) {
        uint32_t w[4] = { AGX_ESCAPE_SETTLE, 0, 0, 0 }, o[4] = { 0, 0, 0, 0 };

        k->dirty.settle_state = agx_kmt_escape(k, w, sizeof w, o, sizeof o) == AGX_KMT_OK && o[3] == 1 ? 1 : -1;
    }
    return k->dirty.settle_state == 1;
}

int agx_kmt_defer_add(agx_kmt *k, uint64_t va, uint64_t size)
{
    return k ? agx_dirty_pend_add(&k->dirty, va, size) : -1;
}

int agx_kmt_defer_locked(agx_kmt *k, uint64_t va, uint64_t size)
{
    return k ? agx_dirty_locked_hit(&k->dirty, va, size) : 0;
}

int agx_kmt_defer_settle(agx_kmt *k, uint64_t va, uint64_t size)
{
    uint32_t w[4] = { AGX_ESCAPE_SETTLE, 0, 0, 0 }, o[4] = { 0, 0, 0, 0 };

    if (!k || !k->dirty.npend || !agx_dirty_pend_hit(&k->dirty, va, size))
        return 0;
    k->dirty.settles++;
    if (agx_kmt_escape(k, w, sizeof w, o, sizeof o) != AGX_KMT_OK || o[3] != 1) {
        agx_kmt_defer_log(k, "kmt: the settle escape FAILED: GPU-written targets may be read stale (RenderDefer)");
        return -1;
    }
    k->dirty.npend = 0;
    return 0;
}

uint64_t agx_kmt_completed_fence(agx_kmt *k)
{
    if (!k)
        return 0;
    if (k->pend && k->pend_ctx != NULL && k->pend_ctx->compl_cpu != NULL && *k->pend_ctx->compl_cpu >= k->pend_nsub) {   /* PERF.md section 6: the submission left in flight is done */
        k->pend = 0;
        if (k->pend_fence > k->done)
            k->done = k->pend_fence;
    }
    return k->done;                          /* AGX_KMT_SUBMIT_SYNC, see agx_kmt_submit */
}

void *agx_kmt_ctx_os_handle(const agx_kmt_ctx *c)
{
    return c ? (void *)c->hContext : NULL;
}

/* KFIX.md: a legacy (non-VA) context of the D3D11 device, for Blt presents only. dxgkrnl 28000 NtGdiDdDDICreateContext (rva 276a70) makes it with the VA byte 0 (node 0, affinity 0);
 * DXGCONTEXT::Initialize (rva 274768) then builds its privileged DMA pool at once (EnsurePriviledgedDmaPool, segment set 0 = contiguous memory, pool flag 0x10 clear), the path the CDD
 * context has taken since 052. The KMD gives a non-VA, non-GDI, non-system context no render instance and completes its submissions at once (AgxDdiSubmitCommand); the blt is the
 * CPU copy of AgxDdiPresent. No private data: the KMD keys on VirtualAddressing == 0. D3D12 has no blt-model swap chain (no device callbacks here): NULL. */
void *agx_kmt_present_ctx(agx_kmt *k)
{
    D3DDDICB_CREATECONTEXT cc;
    HRESULT hr;

    if (!k)
        return NULL;
    if (k->pctx_state != 0)
        return k->pctx_state == 1 ? (void *)k->pctx : NULL;
    k->pctx_state = -1;
    if (!k->a.d3d11 || !k->a.kt || !k->a.kt->pfnCreateContextCb) {
        agx_log("kmt: no blt-present context (not a D3D11 device, or no pfnCreateContextCb)");
        return NULL;
    }
    memset(&cc, 0, sizeof cc);
    cc.NodeOrdinal = 0;
    cc.EngineAffinity = 0;
    hr = k->a.kt->pfnCreateContextCb(k->a.hRTDevice.handle, &cc);
    if (FAILED(hr) || cc.hContext == NULL) {
        KMTFAIL("pfnCreateContextCb (blt-present context)", hr);
        return NULL;
    }
    k->pctx = cc.hContext;
    k->pctx_state = 1;
    agx_log("kmt: blt-present context 0x%llx (not GPU-VA; DMA buffer %u bytes, allocation list %u, patch list %u)", (unsigned long long)(uintptr_t)cc.hContext, (unsigned)cc.CommandBufferSize,
            (unsigned)cc.AllocationListSize, (unsigned)cc.PatchLocationListSize);
    return (void *)k->pctx;
}

/* RIBBON-SYNC SYNCTOKEN (RE-ANSWER-RIBBON-SYNC section 2): the runtime's tracked-fence GPU wait / signal for a WDDM 2.1.2 sync token, on the device's render context */
int agx_kmt_sync_token(agx_kmt *k, void *ctx_os_handle, void *token, int release)
{
    D3DDDICB_SYNCTOKEN st;
    HANDLE ctx = (HANDLE)ctx_os_handle;
    PFND3DDDI_SYNCTOKENCB fn;
    HRESULT hr;

    if (!k || !k->a.kt || !ctx_os_handle || !token)
        return AGX_KMT_E_ARG;
    fn = release ? k->a.kt->pfnReleaseResourceCb : k->a.kt->pfnAcquireResourceCb;
    if (!fn)
        return AGX_KMT_E_FAIL;
    memset(&st, 0, sizeof st);
    st.hSyncToken = (HANDLE)token;
    st.BroadcastContextCount = 1;
    st.BroadcastContextArray = &ctx;
    hr = fn(k->a.hRTDevice.handle, &st);
    if (FAILED(hr)) {
        KMTFAIL(release ? "pfnReleaseResourceCb" : "pfnAcquireResourceCb", hr);
        return AGX_KMT_E_FAIL;
    }
    return AGX_KMT_OK;
}

/* ---- PRIMARYLOSS.md: the inputs of d3d12core's ALLOW_DISPLAY gate, read the way d3d12core reads them (LLOCompleteLayerConstruction 0x18002b008..0x18002b0b8) ---------------------------------- */

/* d3dkmthk.h (SDK shared) ABI, mirrored: that header needs the NTSTATUS world the UMD does not include */
typedef struct agx_kmtq_adapterinfo { UINT hAdapter; LUID AdapterLuid; ULONG NumOfSources; BOOL bPrecisePresentRegionsPreferred; } agx_kmtq_adapterinfo;
typedef struct agx_kmtq_enum2 { ULONG NumAdapters; agx_kmtq_adapterinfo *pAdapters; } agx_kmtq_enum2;
typedef struct agx_kmtq_query { UINT hAdapter; UINT Type; void *pPrivateDriverData; UINT PrivateDriverDataSize; } agx_kmtq_query;
typedef struct agx_kmtq_close { UINT hAdapter; } agx_kmtq_close;
typedef struct agx_kmtq_umdname { UINT Version; WCHAR UmdFileName[MAX_PATH]; } agx_kmtq_umdname;
typedef LONG (APIENTRY *agx_kmtq_fn)(void *);

#define AGX_KMTQAI_UMDRIVERNAME 1u
#define AGX_KMTQAI_ADAPTERTYPE 15u
#define AGX_KMTQAI_DIRECTFLIP_SUPPORT 19u
#define AGX_KMTUMDVERSION_DX12 3u

struct agx_primary_gate_in g_agx_primary_in;

static int agx_wcs_has_agxumd(const WCHAR *w)
{
    for (; *w; w++) {
        static const char k[] = "agxumd";
        int i = 0;

        while (k[i] && w[i] && (w[i] | 0x20) == k[i])
            i++;
        if (!k[i])
            return 1;
    }
    return 0;
}

void agx_kmt_win_display_caps(void)
{
    static LONG once;
    HMODULE g;
    agx_kmtq_fn enum2, query, close_;
    agx_kmtq_adapterinfo ai[16];
    agx_kmtq_enum2 e;
    LONG st;

    if (InterlockedExchange(&once, 1) != 0)
        return;
    g = LoadLibraryExW(L"gdi32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    enum2 = g ? (agx_kmtq_fn)(void *)GetProcAddress(g, "D3DKMTEnumAdapters2") : NULL;
    query = g ? (agx_kmtq_fn)(void *)GetProcAddress(g, "D3DKMTQueryAdapterInfo") : NULL;
    close_ = g ? (agx_kmtq_fn)(void *)GetProcAddress(g, "D3DKMTCloseAdapter") : NULL;
    if (!enum2 || !query || !close_) {
        agx_log("primary gate: gdi32 D3DKMT exports missing (enum %p query %p close %p): the gate inputs stay unknown", (void *)enum2, (void *)query, (void *)close_);
        return;
    }
    memset(ai, 0, sizeof ai);
    e.NumAdapters = (ULONG)(sizeof ai / sizeof ai[0]);
    e.pAdapters = ai;
    st = enum2(&e);
    if (st < 0) {
        agx_log("primary gate: D3DKMTEnumAdapters2 failed 0x%08lx: the gate inputs stay unknown", (unsigned long)st);
        return;
    }
    for (ULONG i = 0; i < e.NumAdapters && i < (ULONG)(sizeof ai / sizeof ai[0]); i++) {
        UINT type = 0;
        BOOL flip = FALSE;
        agx_kmtq_umdname un;
        agx_kmtq_query q;
        agx_kmtq_close c;
        LONG st_t, st_f, st_n;
        int ours;

        memset(&un, 0, sizeof un);
        un.Version = AGX_KMTUMDVERSION_DX12;
        q.hAdapter = ai[i].hAdapter; q.Type = AGX_KMTQAI_UMDRIVERNAME; q.pPrivateDriverData = &un; q.PrivateDriverDataSize = (UINT)sizeof un;
        st_n = query(&q);
        q.hAdapter = ai[i].hAdapter; q.Type = AGX_KMTQAI_ADAPTERTYPE; q.pPrivateDriverData = &type; q.PrivateDriverDataSize = (UINT)sizeof type;
        st_t = query(&q);
        q.hAdapter = ai[i].hAdapter; q.Type = AGX_KMTQAI_DIRECTFLIP_SUPPORT; q.pPrivateDriverData = &flip; q.PrivateDriverDataSize = (UINT)sizeof flip;
        st_f = query(&q);
        ours = st_n >= 0 && agx_wcs_has_agxumd(un.UmdFileName);
        agx_log("primary gate: adapter %lu luid %08lx:%08lx sources %lu: ADAPTERTYPE 0x%x (st 0x%08lx: render %u display %u software %u post %u hybrid-d %u hybrid-i %u indirect %u), "
                "DIRECTFLIP_SUPPORT %d (st 0x%08lx)%s",
                (unsigned long)i, (unsigned long)ai[i].AdapterLuid.HighPart, (unsigned long)ai[i].AdapterLuid.LowPart, (unsigned long)ai[i].NumOfSources, type, (unsigned long)st_t,
                type & 1u, (type >> 1) & 1u, (type >> 2) & 1u, (type >> 3) & 1u, (type >> 4) & 1u, (type >> 5) & 1u, (type >> 6) & 1u, (int)flip, (unsigned long)st_f,
                ours ? " <- agxumd (d3d12core CDevice+0x105c = display && directflip)" : "");
        if (ours && st_t >= 0 && st_f >= 0) {
            g_agx_primary_in.known = 1;
            g_agx_primary_in.display_supported = (type >> 1) & 1u;
            g_agx_primary_in.direct_flip = flip ? 1 : 0;
        }
        c.hAdapter = ai[i].hAdapter;
        (void)close_(&c);
    }
    if (!g_agx_primary_in.known)
        agx_log("primary gate: no adapter answered as agxumd (UMDRIVERNAME DX12): the gate inputs stay unknown");
}
