// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// umd_scenes.cpp - the scene gate: EVERY scene of d3d12scenes.exe (win/apps/d3d12tri/scenes_def.h, the same table the app builds) pushed through agxumd.dll (x64 build: the real DDI layer, front end,
// runtime compiler and generator) the way the D3D12 runtime would call it, against FAKE kernel callbacks: resources, views, root signature, shaders, pipelines, command lists recorded as the app
// records them, ExecuteCommandLists with a fake submission that validates the blob and completes it at once.  Nothing is drawn: the gate is about refusals.  A scene FAILS on any pipeline the DLL
// refuses, any SetError / SetCommandListError callback, a list that executes without a submission, a blob agx_submit_validate refuses.  WARP never loads agxumd, so a WARP pass says nothing about
// our UMD; this gate is what has to be green before a package goes to hardware (tools/agxpkg/build-all.sh).
//
//   umd_scenes.exe agxumd.dll [scene ...]        exit 0 = every scene PASS.  AGXUMD_LOGFILE (set by the caller) holds the DLL's log; the refusal lines of a scene are printed under it.
//
// The shaders are handed over as the runtime does (the bare DXIL program of the 'DXIL' part, no container, no IO signatures for SM 6); input registers come from the vertex shader's input
// signature (ISG1) as the runtime computes them from the semantics.  Frames: at most 3 per scene (the app's ring depth), lists reset between frames as the app does.
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <winternl.h>        // NTSTATUS for d3dkmddi.h (C++)
#include <d3d12umddi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <vector>
#include <string>
#include "scene_shaders.h"
#include "scenes_def.h"
extern "C" {
#include "agx_submit_abi.h"
}

typedef HRESULT(APIENTRY *PFN_OPEN)(D3D12DDIARG_OPENADAPTER *);

// ---------------- fake runtime ----------------
struct Alloc { D3DKMT_HANDLE h; void *mem; UINT64 size; UINT64 va; int live; int res; int stolen; };   // stolen: another allocation was mapped over its range (INTEGRATION.md 100)   // res: made for an application resource (D3D12DDICB_ALLOCATE hResource set)
static std::vector<Alloc> g_al;
static UINT64 g_next_va = 0x100000000ull, g_pfence;
static int g_seterr, g_listerr, g_submits, g_badblob, g_allocfail;
static volatile UINT64 *g_compl;          // the completion word (AGX_COMPL_VA): the fake KMD finishes every submission at once
// D3D11-PATH D.15: since 097 each context has its own word (agx_ctx_priv.compl_va, a buffer at a VA the fake VidMm chose): the fake KMD counts per context, like agxkmd
struct Ctx { HANDLE h; UINT64 va; volatile UINT64 *word; };
static std::vector<Ctx> g_ctx;
static UINT_PTR g_next_ctx = 0x61;
static std::string g_why;
static int g_overlap_remapped;     // D3D11-PATH D.9: fixed mappings over a live mapping (VidMm takes them and remaps: 079d); printed per scene
static int g_aliased;              // ... of which over another APPLICATION resource: two resources at one VA = a scene failure
static int g_stolen_live;          // INTEGRATION.md 100: submissions made while an allocation whose range was remapped is still live (parked in the keep cache for reuse)

static Alloc *al_by_handle(D3DKMT_HANDLE h) { for (auto &a : g_al) if (a.live && a.h == h) return &a; return nullptr; }
static HRESULT APIENTRY cb_createpagingqueue(HANDLE, D3DDDICB_CREATEPAGINGQUEUE *a) { a->hPagingQueue = 0x51; a->hSyncObject = 0x52; a->FenceValueCPUVirtualAddress = &g_pfence; return S_OK; }
static HRESULT APIENTRY cb_destroypagingqueue(HANDLE, const D3DDDI_DESTROYPAGINGQUEUE *) { return S_OK; }
static HRESULT APIENTRY cb_allocate(D3D12DDI_HRTDEVICE, D3D12DDICB_ALLOCATE_0022 *a)
{
    const agx_alloc_priv *p = (const agx_alloc_priv *)a->pAllocationInfo[0].pPrivateDriverData;
    Alloc n = {};

    if (!p || a->pAllocationInfo[0].PrivateDriverDataSize != sizeof(agx_alloc_priv) || !p->size_bytes) { g_allocfail++; return E_FAIL; }
    n.h = 0x100 + (D3DKMT_HANDLE)g_al.size(); n.size = p->size_bytes; n.live = 1; n.res = a->hResource != NULL;
    n.mem = VirtualAlloc(NULL, (SIZE_T)p->size_bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!n.mem) { g_allocfail++; return E_OUTOFMEMORY; }
    g_al.push_back(n);
    a->pAllocationInfo[0].hAllocation = n.h;
    return S_OK;
}
static HRESULT APIENTRY cb_deallocate(D3D12DDI_HRTDEVICE, const D3D12DDICB_DEALLOCATE_0022 *a)
{
    for (UINT i = 0; i < a->NumAllocations; i++) { Alloc *x = al_by_handle(a->HandleList[i]); if (x) { if ((void *)g_compl == x->mem) g_compl = nullptr; for (auto &c : g_ctx) if ((void *)c.word == x->mem) c.word = nullptr; VirtualFree(x->mem, 0, MEM_RELEASE); x->live = 0; } }
    return S_OK;
}
static HRESULT APIENTRY cb_map(HANDLE, D3DDDI_MAPGPUVIRTUALADDRESS *m)
{
    Alloc *x = al_by_handle(m->hAllocation);

    if (m->BaseAddress && x) {          // D3D11-PATH D.9: VidMm does NOT refuse a fixed mapping over a live one: on the M5 (079d) it returned E_PENDING and the range then belonged to the new
                                        // allocation (the compose scenes' two render targets at one VA).  The fake does the same; the UMD has to refuse such a request itself (agxumd_vamap.h)
        const UINT64 b0 = m->BaseAddress, e0 = b0 + ((x->size + 0xffff) & ~0xffffull);
        for (auto &o : g_al)
            if (o.live && o.va && &o != x && b0 < o.va + ((o.size + 0xffff) & ~0xffffull) && o.va < e0) {
                g_overlap_remapped++;
                if (getenv("GATE_REMAP_LOG")) printf("     remap: alloc 0x%x (res %d) at 0x%llx+0x%llx over live 0x%x (res %d) at 0x%llx+0x%llx\n", (unsigned)x->h, x->res, (unsigned long long)b0, (unsigned long long)(e0 - b0),
                                                      (unsigned)o.h, o.res, (unsigned long long)o.va, (unsigned long long)((o.size + 0xffff) & ~0xffffull));
                if (o.res && x->res) {
                    char ob[200];
                    snprintf(ob, sizeof ob, "fake VidMm: resource allocation 0x%x mapped at 0x%llx+0x%llx over the live resource allocation 0x%x at 0x%llx (two resources at one VA); ", (unsigned)x->h,
                             (unsigned long long)b0, (unsigned long long)(e0 - b0), (unsigned)o.h, (unsigned long long)o.va);
                    g_why += ob;
                    g_aliased++;
                }
                o.va = 0;                // its range is the new allocation's now
                o.stolen = 1;
            }
    }
    if (m->BaseAddress) m->VirtualAddress = m->BaseAddress;
    else { m->VirtualAddress = g_next_va; g_next_va += x ? (x->size + 0xffff) & ~0xffffull : 0x100000; }
    if (x) { x->va = m->VirtualAddress; if (m->VirtualAddress == AGX_COMPL_VA) g_compl = (volatile UINT64 *)x->mem; }
    m->PagingFenceValue = 0;
    return S_OK;
}
static HRESULT APIENTRY cb_freeva(HANDLE, const D3DDDICB_FREEGPUVIRTUALADDRESS *) { return S_OK; }
static HRESULT APIENTRY cb_lock2(HANDLE, D3DDDICB_LOCK2 *l) { Alloc *x = al_by_handle(l->hAllocation); if (!x) return E_INVALIDARG; l->pData = x->mem; return S_OK; }
static HRESULT APIENTRY cb_unlock2(HANDLE, const D3DDDICB_UNLOCK2 *) { return S_OK; }
static HRESULT APIENTRY cb_makeresident(D3D12DDI_HRTDEVICE, D3D12DDI_HRTPAGINGQUEUE, D3DDDI_MAKERESIDENT *m) { m->PagingFenceValue = 0; return S_OK; }
static HRESULT APIENTRY cb_evict(D3D12DDI_HRTDEVICE, const D3DDDICB_EVICT *) { return S_OK; }
static HRESULT APIENTRY cb_ctxvirtual(D3D12DDI_HRTCOMMANDQUEUE, D3DDDICB_CREATECONTEXTVIRTUAL *c)
{
    const agx_ctx_priv *p = (const agx_ctx_priv *)c->pPrivateDriverData;
    Ctx n = {};

    n.h = (HANDLE)g_next_ctx++;
    if (p && c->PrivateDriverDataSize == sizeof *p && p->compl_va) {
        for (auto &a : g_al)
            if (a.live && a.va == p->compl_va) {
                n.va = p->compl_va;
                n.word = (volatile UINT64 *)a.mem;
                if (n.word[AGX_COMPL_COOKIE_OFF / 8] != AGX_COMPL_COOKIE(p->compl_va)) { g_why += "fake KMD: the context's completion buffer has no cookie; "; g_badblob++; }
            }
        if (!n.word) { g_why += "fake KMD: compl_va names no mapped allocation; "; g_badblob++; }
    }
    g_ctx.push_back(n);
    c->hContext = n.h;
    return S_OK;
}
static HRESULT APIENTRY cb_destroyctx(D3D12DDI_HRTCOMMANDQUEUE, const D3DDDICB_DESTROYCONTEXT *d)
{
    for (size_t i = 0; i < g_ctx.size(); i++) if (g_ctx[i].h == d->hContext) { g_ctx.erase(g_ctx.begin() + i); break; }
    return S_OK;
}
static HRESULT APIENTRY cb_submit(HANDLE, const D3DDDICB_SUBMITCOMMAND *s)
{
    agx_submit_limits lim = {};      // what agxkmd's WDDM submit path passes (agx_wddm.c: user half 0 .. 2^41, the USC window, 8 passes)
    lim.user_va_min = 0; lim.user_va_max = 1ull << 41; lim.usc_exec_base = AGX_UMD_USC_EXEC_BASE; lim.max_passes = AGX_SUBMIT_MAX_PASSES; lim.max_total_size = AGX_SUBMIT_SIZE(AGX_SUBMIT_MAX_PASSES);
    agx_submit_status st = agx_submit_validate_mapped(s->pPrivateDriverData, s->PrivateDriverDataSize, &lim);

    g_submits++;
    for (auto &a : g_al)
        if (a.live && a.stolen) {
            char b[160]; snprintf(b, sizeof b, "submission %d: allocation 0x%x is still live although its VA range was remapped to another allocation; ", g_submits, (unsigned)a.h);
            g_why += b; g_stolen_live++; a.stolen = 0;
        }
    if (st != AGX_SUBMIT_OK) { g_badblob++; char b[96]; snprintf(b, sizeof b, "submission %d: agx_submit_validate status %d; ", g_submits, (int)st); g_why += b; }
    {
        Ctx *c = nullptr;

        for (auto &x : g_ctx) if (s->BroadcastContextCount && x.h == s->BroadcastContext[0]) c = &x;
        if (c && c->va) { if (c->word) (*c->word)++; }   // its own word (D.15)
        else if (g_compl) (*g_compl)++;                  // an old UMD: the process word at AGX_COMPL_VA
    }
    return S_OK;
}
static HRESULT APIENTRY cb_syncobj(HANDLE, D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 *c) { c->hSyncObject = 0x71; return S_OK; }
static HRESULT APIENTRY cb_syncdestroy(HANDLE, const D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT *) { return S_OK; }
static HRESULT APIENTRY cb_syncsignal(HANDLE, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *) { return S_OK; }
static HRESULT APIENTRY cb_syncwait(HANDLE, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *) { return S_OK; }
static HRESULT APIENTRY cb_escape(HANDLE, const D3DDDICB_ESCAPE *) { return E_NOTIMPL; }
static VOID APIENTRY cb_seterror(D3D10DDI_HRTDEVICE, HRESULT hr) { char b[64]; g_seterr++; snprintf(b, sizeof b, "SetError 0x%08lx; ", (unsigned long)hr); g_why += b; }
static VOID APIENTRY cb_setlisterror(D3D12DDI_HRTCOMMANDLIST, HRESULT hr) { char b[64]; g_listerr++; snprintf(b, sizeof b, "SetCommandListError 0x%08lx; ", (unsigned long)hr); g_why += b; }
static VOID APIENTRY cb_setlisttable(D3D12DDI_HRTCOMMANDLIST, D3D12DDI_HRTTABLE) {}

// ---------------- the DLL ----------------
static D3D12DDI_DEVICE_FUNCS_CORE_0052 *dt;
static D3D12DDI_COMMAND_LIST_FUNCS_3D_0052 *l3;
static D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 *q3;
static D3D12DDI_ADAPTERFUNCS af;
static D3D12DDI_HADAPTER g_ad;
static D3D12DDI_HDEVICE hdev;
static D3DDDI_DEVICECALLBACKS kt;
static D3D12DDI_CORELAYER_DEVICECALLBACKS_0050 um;
static void *g_devmem;

static int open_dll(const char *path)
{
    static char dev[16384], l3d[16384], q3d[1024];
    HMODULE m = LoadLibraryA(path);
    PFN_OPEN open;
    D3D12DDIARG_OPENADAPTER oa = {};
    static D3DDDI_ADAPTERCALLBACKS acb;
    D3D12DDI_HRTADAPTER rta = { (void *)0xA1 };
    D3D12DDI_HRTTABLE ht = { (void *)0x1 };

    if (!m) { printf("FAIL LoadLibrary %s: %lu\n", path, GetLastError()); return -1; }
    open = (PFN_OPEN)GetProcAddress(m, "OpenAdapter12");
    if (!open) { printf("FAIL no OpenAdapter12\n"); return -1; }
    oa.hRTAdapter = rta; oa.pAdapterCallbacks = &acb; oa.pAdapterFuncs = &af;
    if (open(&oa) != S_OK) { printf("FAIL OpenAdapter12\n"); return -1; }
    g_ad = oa.hAdapter;
    if (af.pfnFillDDITable(g_ad, D3D12DDI_TABLE_TYPE_DEVICE_CORE, dev, sizeof(D3D12DDI_DEVICE_FUNCS_CORE_0052), 0, ht) != S_OK ||
        af.pfnFillDDITable(g_ad, D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D, l3d, sizeof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0052), 0, ht) != S_OK ||
        af.pfnFillDDITable(g_ad, D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D, q3d, sizeof(D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001), 0, ht) != S_OK) {
        printf("FAIL FillDDITable\n");
        return -1;
    }
    dt = (D3D12DDI_DEVICE_FUNCS_CORE_0052 *)dev; l3 = (D3D12DDI_COMMAND_LIST_FUNCS_3D_0052 *)l3d; q3 = (D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 *)q3d;
    kt.pfnCreatePagingQueueCb = cb_createpagingqueue; kt.pfnDestroyPagingQueueCb = cb_destroypagingqueue; kt.pfnMapGpuVirtualAddressCb = cb_map; kt.pfnLock2Cb = cb_lock2; kt.pfnUnlock2Cb = cb_unlock2;
    kt.pfnFreeGpuVirtualAddressCb = cb_freeva; kt.pfnSubmitCommandCb = cb_submit; kt.pfnCreateSynchronizationObject2Cb = cb_syncobj; kt.pfnDestroySynchronizationObjectCb = cb_syncdestroy;
    kt.pfnSignalSynchronizationObjectFromGpuCb = cb_syncsignal; kt.pfnWaitForSynchronizationObjectFromCpuCb = cb_syncwait; kt.pfnEscapeCb = cb_escape;
    um.pfnSetErrorCb = cb_seterror; um.pfnSetCommandListErrorCb = cb_setlisterror; um.pfnSetCommandListDDITableCb = cb_setlisttable; um.pfnCreateContextVirtualCb = cb_ctxvirtual; um.pfnDestroyContextCb = cb_destroyctx;
    um.pfnMakeResidentCb = cb_makeresident; um.pfnAllocateCb = cb_allocate; um.pfnDeallocateCb = cb_deallocate; um.pfnEvictCb = cb_evict;
    return 0;
}

static int device_open()
{
    D3D12DDIARG_CALCPRIVATEDEVICESIZE cs = { D3D12DDI_INTERFACE_VERSION_R5, 0, D3D12DDI_CREATE_DEVICE_FLAG_NONE };
    D3D12DDIARG_CREATEDEVICE_0003 cd = {};
    SIZE_T dsz = af.pfnCalcPrivateDeviceSize(g_ad, &cs);

    for (auto &o : g_al) o.live = 0;          // a new device = a new GPU address space (the old device's allocations are gone for the overlap check)
    g_devmem = calloc(1, dsz);
    cd.hRTDevice.handle = (void *)0xD1; cd.Interface = D3D12DDI_INTERFACE_VERSION_R5; cd.pKTCallbacks = &kt; cd.hDrvDevice.pDrvPrivate = g_devmem; cd.p12UMCallbacks_0050 = &um;
    if (af.pfnCreateDevice(g_ad, &cd) != S_OK) return -1;
    hdev.pDrvPrivate = g_devmem;
    return 0;
}
static void device_close() { af.pfnDestroyDevice(hdev); free(g_devmem); g_devmem = nullptr; }

// ---------------- runtime-side objects ----------------
struct Res { D3D12DDI_HHEAP hh; D3D12DDI_HRESOURCE hr; void *cpu; UINT64 va; UINT64 size; };
static std::vector<void *> g_keep;      // driver-private blocks of the scene (freed at the end of the scene)
static void *priv(SIZE_T n) { void *p = calloc(1, n ? n : 16); g_keep.push_back(p); return p; }
static void free_keep() { for (void *p : g_keep) free(p); g_keep.clear(); }

static bool make_res(const D3D12DDIARG_CREATERESOURCE_0003 &rd, D3D12DDI_CPU_PAGE_PROPERTY cpu, Res &o, const D3D12DDI_CLEAR_VALUES *clear = nullptr)
{
    D3D12DDIARG_CREATEHEAP_0001 hd = {};
    D3D12DDI_HEAP_AND_RESOURCE_SIZES sz;
    D3D12DDI_HRTRESOURCE hrt = { (void *)0x97 };
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 ps = {};
    D3D12DDI_CLEAR_VALUES cv = {};
    D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 info = {};
    size_t n0 = g_al.size();

    if (clear) cv = *clear;
    sz = dt->pfnCalcPrivateHeapAndResourceSizes(hdev, &hd, &rd, ps);
    o.hh.pDrvPrivate = priv(sz.Heap); o.hr.pDrvPrivate = priv(sz.Resource);
    dt->pfnCheckResourceAllocationInfo(hdev, &rd, (D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS)0, 1, 1, &info);
    hd.ByteSize = info.ResourceDataSize ? info.ResourceDataSize : 0x10000; hd.Alignment = 0x10000; hd.MemoryPool = D3D12DDI_MEMORY_POOL_L0; hd.CPUPageProperty = cpu; hd.CreationNodeMask = hd.VisibleNodeMask = 1;
    if (dt->pfnCreateHeapAndResource(hdev, &hd, o.hh, hrt, &rd, &cv, ps, o.hr) != S_OK || g_al.size() == n0) { g_why += "CreateHeapAndResource refused; "; return false; }
    o.cpu = g_al.back().mem; o.va = g_al.back().va; o.size = g_al.back().size;
    return true;
}
static bool make_buf(UINT64 bytes, D3D12DDI_CPU_PAGE_PROPERTY cpu, Res &o)
{
    D3D12DDIARG_CREATERESOURCE_0003 rd = {};
    rd.ResourceType = D3D12DDI_RT_BUFFER; rd.Width = bytes; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12DDI_TL_ROW_MAJOR;
    rd.InitialResourceState = D3D12DDI_RESOURCE_STATE_COMMON;
    return make_res(rd, cpu, o);
}
static bool make_tex(UINT w, UINT h, DXGI_FORMAT f, D3D12DDI_RESOURCE_FLAGS_0003 fl, Res &o, const D3D12DDI_CLEAR_VALUES *clear = nullptr, UINT layers = 1)
{
    D3D12DDIARG_CREATERESOURCE_0003 rd = {};
    rd.ResourceType = D3D12DDI_RT_TEXTURE2D; rd.Width = w; rd.Height = h; rd.DepthOrArraySize = (UINT16)layers; rd.MipLevels = 1; rd.Format = f; rd.SampleDesc.Count = 1; rd.Layout = D3D12DDI_TL_UNDEFINED; rd.Flags = fl;
    rd.InitialResourceState = D3D12DDI_RESOURCE_STATE_COMMON;
    return make_res(rd, D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE, o, clear);
}

struct Heap { D3D12DDI_HDESCRIPTORHEAP h; D3D12DDI_CPU_DESCRIPTOR_HANDLE cpu; D3D12DDI_GPU_DESCRIPTOR_HANDLE gpu; UINT inc; };
static Heap make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE t, UINT n, bool shader_visible)
{
    D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 a = {};
    Heap o = {};
    a.Type = t; a.NumDescriptors = n; a.Flags = shader_visible ? D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12DDI_DESCRIPTOR_HEAP_FLAG_NONE;
    o.h.pDrvPrivate = priv(dt->pfnCalcPrivateDescriptorHeapSize(hdev, &a));
    if (dt->pfnCreateDescriptorHeap(hdev, &a, o.h) != S_OK) g_why += "CreateDescriptorHeap refused; ";
    o.cpu = dt->pfnGetCPUDescriptorHandleForHeapStart(hdev, o.h);
    if (shader_visible) o.gpu = dt->pfnGetGPUDescriptorHandleForHeapStart(hdev, o.h);
    o.inc = dt->pfnGetDescriptorSizeInBytes(hdev, t);
    return o;
}
static D3D12DDI_CPU_DESCRIPTOR_HANDLE at(const Heap &h, UINT i) { D3D12DDI_CPU_DESCRIPTOR_HANDLE c = h.cpu; c.ptr += (SIZE_T)i * h.inc; return c; }
static D3D12DDI_GPU_DESCRIPTOR_HANDLE gat(const Heap &h, UINT i) { D3D12DDI_GPU_DESCRIPTOR_HANDLE g = h.gpu; g.ptr += (UINT64)i * h.inc; return g; }

static D3D12DDI_HROOTSIGNATURE make_rootsig(const D3D12DDI_ROOT_PARAMETER_0013 *rp, UINT n)
{
    D3D12DDI_ROOT_SIGNATURE_0013 rsd = {};
    D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 rsa = {};
    D3D12DDI_HROOTSIGNATURE h;
    rsd.NumParameters = n; rsd.pRootParameters = rp; rsd.Flags = D3D12DDI_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    rsa.Version = D3D12DDI_ROOT_SIGNATURE_VERSION_1_1; rsa.pRootSignature_1_1 = &rsd;
    h.pDrvPrivate = priv(dt->pfnCalcPrivateRootSignatureSize(hdev, &rsa));
    if (dt->pfnCreateRootSignature(hdev, &rsa, h) != S_OK) g_why += "CreateRootSignature refused; ";
    return h;
}

// the bare DXIL program of a container ('DXIL' part payload): what the runtime hands pfnCreate*Shader
static uint32_t rd32(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static const unsigned char *part(const unsigned char *c, size_t len, const char *fourcc, uint32_t *size)
{
    uint32_t n = rd32(c + 28);
    for (uint32_t i = 0; i < n && 32 + 4 * (size_t)i + 4 <= len; i++) {
        uint32_t off = rd32(c + 32 + 4 * i);
        if (off + 8ull <= len && memcmp(c + off, fourcc, 4) == 0) { *size = rd32(c + off + 4); return c + off + 8; }
    }
    return nullptr;
}
static D3D12DDI_HSHADER make_shader(const unsigned char *c, size_t len, int stage, D3D12DDI_HROOTSIGNATURE rs)
{
    D3D12DDIARG_CREATE_SHADER_0026 sa = {};
    D3D12DDI_HSHADER h;
    uint32_t psz = 0;
    const unsigned char *prog = part(c, len, "DXIL", &psz);
    sa.hRootSignature = rs; sa.pShaderCode = (const UINT *)(prog ? prog : c);
    h.pDrvPrivate = priv(dt->pfnCalcPrivateShaderSize(hdev, &sa));
    if (stage == 0) dt->pfnCreateVertexShader(hdev, &sa, h);
    else if (stage == 1) dt->pfnCreatePixelShader(hdev, &sa, h);
    else dt->pfnCreateComputeShader(hdev, &sa, h);
    return h;
}
// input register of (semantic, index) in the vertex shader's input signature (ISG1: element = stream, name offset, index, sv, type, register, mask ...; 32 bytes)
static UINT input_register(const unsigned char *c, size_t len, const char *sem, UINT idx)
{
    uint32_t sz = 0;
    const unsigned char *p = part(c, len, "ISG1", &sz);
    if (!p) return 0xffffffffu;
    uint32_t n = rd32(p);
    for (uint32_t i = 0; i < n; i++) {
        const unsigned char *e = p + 8 + 32 * i;
        const char *name = (const char *)p + rd32(e + 4);
        if (_stricmp(name, sem) == 0 && rd32(e + 8) == idx) return rd32(e + 20);
    }
    return 0xffffffffu;
}

struct Elem { const char *sem; UINT idx; DXGI_FORMAT f; UINT off; };

// ---------------- graphics scenes (run_scene of d3d12scenes.cpp, call for call) ----------------
// D3D11On12 mode (INTEGRATION.md 030): the scene is bound exactly the way D3D11On12 / D3D12TranslationLayer binds a D3D11 draw (RootSignature.cpp GetAsD3D12Desc, MIT): 16 root parameters, per stage
// (VS, PS, GS, HS, DS) a CBV table, an SRV table and a sampler table with that stage's shader visibility, one UAV table of visibility ALL; the tables are 4 CBVs, 4 SRVs and 4 samplers here (the sizes the
// first hardware run logged), every unbound descriptor is a null descriptor, every table is set before the draw.  One CBV/SRV/UAV heap: stage k has its CBV table at 8k (4 slots) and its SRV table at 8k+4;
// the UAV table is at 40; the sampler heap has the sampler table of stage k at 4k.
static bool g_d11;
static bool d11_ok(const Scene &s) { return !s.nulltab && !s.compose && !s.rootc && !s.srvsel && s.sh != SH_TXL && s.nrt <= 1 && !s.keep_stencil && s.btex.empty(); }   // D.25: per-draw tables only in the D3D12 form
// INTEGRATION.md 034: the sequence D3D11On12 really records for the d3d11scenes `depth` and `cbuf` scenes (named <scene>/d11x): the clears of the render target and the depth target BEFORE the OMSetRenderTargets (the D3D11
// ClearRenderTargetView / ClearDepthStencilView are not tied to a binding: D3D11On12 clears the views, binds with the first draw), and the constant buffer of a draw reaches a DEFAULT buffer by a CopyBufferRegion from the
// upload buffer (UpdateSubresource) between two draws, which ends the pass: a list of several passes with the copy between them.
static bool g_d11x;
static bool d11x_ok(const Scene &s) { return d11_ok(s) && (s.depth || ((s.sh == SH_CB || s.sh == SH_PC) && !s.cbs.empty() && s.draws.size() > 1)); }
static void transition(D3D12DDI_HCOMMANDLIST cl, D3D12DDI_HRESOURCE r, D3D12DDI_RESOURCE_STATES a, D3D12DDI_RESOURCE_STATES b);
enum { D11_HEAP = 41, D11_SMP = 20, D11_PS_CBV = 8, D11_PS_SRV = 12, D11_PS_SMP = 4, D11_UAV = 40 };
static bool ind_setup(const Scene &s, D3D12DDI_HCOMMANDSIGNATURE sig[2], Res &args);
static D3D12DDIARG_BUFFER_PLACEMENT place(const Res *r, UINT64 off);
static bool run_scene(const Scene &s)
{
    const bool d11 = g_d11 && d11_ok(s);
    const bool d11x = g_d11x && d11 && d11x_ok(s);
    const UINT srv0 = d11 ? (UINT)D11_PS_SRV : 0u, smp0 = d11 ? (UINT)D11_PS_SMP : 0u;
    const DXGI_FORMAT rtf = s.fmt ? s.fmt : DXGI_FORMAT_R8G8B8A8_UNORM;
    Res off = {}, vba = {}, rt = {}, zb = {}, rb = {}, vb = {}, ib = {}, cb = {}, cbdef = {}, tex = {}, texup = {}, tex2 = {}, texup2 = {};
    D3D12DDI_CLEAR_VALUES cv = {};
    memcpy(cv.Color, s.clear, sizeof cv.Color);
    Res hold = {};                      // F6FIX.md Q3: made first, so it takes the layout VA (DWM's 3456x2234 surface); drawn in list 0 before pass A
    if (s.hold_w > 0) {
        D3D12DDI_CLEAR_VALUES hcv = {};
        memcpy(hcv.Color, s.src_clear, sizeof hcv.Color);
        if (!make_tex((UINT)s.hold_w, (UINT)s.hold_h, s.src_fmt, D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET, hold, &hcv)) return false;
    }
    if (!make_tex((UINT)s.w, (UINT)s.h, rtf, D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET, rt, &cv)) return false;
    const UINT rbpitch = (UINT)((s.w * fmt_bytes(rtf) + 255) & ~255);
    if (!make_buf((UINT64)rbpitch * s.h, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK, rb)) return false;
    D3D12DDI_HCOMMANDSIGNATURE isig[2] = {};
    Res iargs = {};
    if (s.indirect && !ind_setup(s, isig, iargs)) return false;          // INTEGRATION.md 102
    Heap rtvh = make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV, 2 + 7, false), dsvh = {};
    {
        D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 a = {};
        a.hDrvResource = rt.hr; a.Format = rtf; a.ResourceDimension = D3D12DDI_RD_TEXTURE2D; a.Tex2D.ArraySize = 1;
        dt->pfnCreateRenderTargetView(hdev, &a, rtvh.cpu);
    }
    const int nrt = s.nrt > 1 ? s.nrt : 1;     // CAPTURE-G-GEN 10: targets 1.. of a several-target scene, their views at descriptors 2..
    D3D12DDI_CPU_DESCRIPTOR_HANDLE rtvs[8] = { rtvh.cpu };
    for (int k = 1; k < nrt; k++) {
        Res mr = {};
        D3D12DDI_CLEAR_VALUES mcv = {};
        mrt_clear(s, k, mcv.Color);
        if (!make_tex((UINT)s.w, (UINT)s.h, rtf, D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET, mr, &mcv)) return false;
        D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 a = {};
        a.hDrvResource = mr.hr; a.Format = rtf; a.ResourceDimension = D3D12DDI_RD_TEXTURE2D; a.Tex2D.ArraySize = 1;
        rtvs[k] = at(rtvh, 1 + k);
        dt->pfnCreateRenderTargetView(hdev, &a, rtvs[k]);
    }
    if (s.compose) {                    // the offscreen render target (what another process rendered), sampled in place by the main pass
        D3D12DDI_CLEAR_VALUES ocv = {};
        memcpy(ocv.Color, s.src_clear, sizeof ocv.Color);
        { LinrtScope keep(s.linrt && s.src_compressed, "0");      // DWMHANG.md Q3: the LinearRT 1 shape (a compressed source under a linear primary)
          if (!make_tex((UINT)(s.src_w > 0 ? s.src_w : s.w), (UINT)(s.src_h > 0 ? s.src_h : s.h), s.src_fmt, D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET, off, &ocv)) return false; }
        D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 a = {};
        a.hDrvResource = off.hr; a.Format = s.src_fmt; a.ResourceDimension = D3D12DDI_RD_TEXTURE2D; a.Tex2D.ArraySize = 1;
        dt->pfnCreateRenderTargetView(hdev, &a, at(rtvh, 1));
        if (s.hold_w > 0) {             // F6FIX.md Q3: the holder's view at the last descriptor (a several-target scene uses 2..1+nrt)
            D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 h = {};
            h.hDrvResource = hold.hr; h.Format = s.src_fmt; h.ResourceDimension = D3D12DDI_RD_TEXTURE2D; h.Tex2D.ArraySize = 1;
            dt->pfnCreateRenderTargetView(hdev, &h, at(rtvh, 8));
        }
        if (!make_buf(s.src_verts.size() * 4, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, vba)) return false;
        memcpy(vba.cpu, s.src_verts.data(), s.src_verts.size() * 4);
    }
    if (s.depth) {
        D3D12DDI_CLEAR_VALUES zc = {};
        zc.DepthStencil.Depth = 1.0f; zc.DepthStencil.Stencil = s.sclear;
        if (!make_tex((UINT)s.w, (UINT)s.h, s.zfmt ? s.zfmt : DXGI_FORMAT_D32_FLOAT, D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL, zb, &zc)) return false;
        dsvh = make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE_DSV, 1, false);
        D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW a = {};
        a.hDrvResource = zb.hr; a.Format = s.zfmt ? s.zfmt : DXGI_FORMAT_D32_FLOAT; a.ResourceDimension = D3D12DDI_RD_TEXTURE2D; a.Tex2D.ArraySize = 1;
        dt->pfnCreateDepthStencilView(hdev, &a, dsvh.cpu);
    }
    const size_t vbbytes = s.vbsize > s.verts.size() * 4 ? (size_t)s.vbsize : s.verts.size() * 4;   // D3D11-PATH D.27: zeros behind the vertices
    if (!make_buf(vbbytes, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, vb)) return false;
    memset(vb.cpu, 0, vbbytes);
    memcpy(vb.cpu, s.verts.data(), s.verts.size() * 4);
    size_t isz = s.idx.size() * (s.idx32 ? 4 : 2);
    if (isz) {
        if (!make_buf(isz, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, ib)) return false;
        for (size_t i = 0; i < s.idx.size(); i++) { if (s.idx32) ((uint32_t *)ib.cpu)[i] = s.idx[i]; else ((uint16_t *)ib.cpu)[i] = (uint16_t)s.idx[i]; }
    }
    if (!s.cbs.empty()) {
        size_t slots = s.cbs.size() / 4;
        if (!make_buf(s.cboff + slots * 256, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, cb)) return false;
        memset(cb.cpu, 0, s.cboff + slots * 256);
        if (s.cbraw) memcpy((uint8_t *)cb.cpu + s.cboff, s.cbs.data(), s.cbs.size() * 4);      // P9HANG.md: one float4 array
        else for (size_t i = 0; i < slots; i++) memcpy((uint8_t *)cb.cpu + s.cboff + 256 * i, &s.cbs[4 * i], 16);
        if (d11x && !make_buf(256, D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE, cbdef)) return false;     // the D3D11 constant buffer (DEFAULT usage): one 256-byte slot, rewritten by the copies
    }
    const bool bnd = !s.btex.empty();           // D.25: tables of 4 SRVs / 4 samplers at a per-draw place of the heaps btex / bsmp (d3d12scenes run_scene)
    const UINT ntex = bnd ? 4u : s.tex2 ? 2u : 1u, nsmp = bnd ? 4u : s.sh == SH_TXL ? 0u : ntex;
    std::vector<Res> btr(s.btex.size()), btu(s.btex.size());
    std::vector<UINT> btw(s.btex.size()), bth(s.btex.size());
    Heap srvh = {}, smph = {};
    UINT tdim1 = 0, tdim2 = 0, tht1 = 0, tht2 = 0;
    const DXGI_FORMAT tf = s.texfmt ? s.texfmt : DXGI_FORMAT_R8G8B8A8_UNORM;
    const bool tblk = fmt_block(tf);
    auto tex_pitch = [&](UINT w) -> UINT { return ((tblk ? (w + 3) / 4 * 8 : w * (UINT)fmt_bytes(tf)) + 255u) & ~255u; };   // the footprint row pitch (256-aligned)
    std::vector<UINT64> suboff;        // INTEGRATION.md 100: the upload offset of every subresource of a sub-range scene's texture (rows at a 256-byte pitch)
    auto mk_tex = [&](int k, Res &t, Res &up, UINT slot, UINT &tdim, UINT &tht) -> bool {
        int w = 0, h = 0;
        if (s.tmips > 1 || s.tslices > 1) {
            const UINT nsub = s.tmips > 1 ? (UINT)s.tmips : (UINT)s.tslices, w0 = s.tmips > 1 ? 16u : 8u;
            D3D12DDIARG_CREATERESOURCE_0003 rd = {};
            rd.ResourceType = D3D12DDI_RT_TEXTURE2D; rd.Width = w0; rd.Height = w0; rd.DepthOrArraySize = (UINT16)(s.tslices > 1 ? s.tslices : 1); rd.MipLevels = (UINT16)(s.tmips > 1 ? s.tmips : 1);
            rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1; rd.Layout = D3D12DDI_TL_UNDEFINED; rd.InitialResourceState = D3D12DDI_RESOURCE_STATE_COMMON;
            if (!make_res(rd, D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE, t)) return false;
            UINT64 total = 0;
            suboff.clear();
            for (UINT i = 0; i < nsub; i++) { const UINT lw = s.tmips > 1 ? (w0 >> i ? w0 >> i : 1u) : w0; suboff.push_back(total); total += ((UINT64)256 * lw + 511) & ~511ull; }
            if (!make_buf(total, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, up)) return false;
            for (UINT i = 0; i < nsub; i++) {
                const UINT lw = s.tmips > 1 ? (w0 >> i ? w0 >> i : 1u) : w0;
                for (UINT y = 0; y < lw; y++) for (UINT x = 0; x < lw; x++) sub_colour((int)i, (uint8_t *)up.cpu + suboff[i] + 256 * y + 4 * x);
            }
            tdim = tht = w0;
            D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 a = {};
            a.hDrvResource = t.hr; a.Format = DXGI_FORMAT_R8G8B8A8_UNORM; a.ResourceDimension = D3D12DDI_RD_TEXTURE2D; a.Shader4ComponentMapping = 0x1688;
            if (s.tslices > 1) { a.Tex2D.MipLevels = 1; a.Tex2D.FirstArraySlice = (UINT)s.vslice; a.Tex2D.ArraySize = (UINT)s.vslices; }
            else { a.Tex2D.MostDetailedMip = (UINT)s.vmip; a.Tex2D.MipLevels = (UINT)s.vmips; a.Tex2D.ArraySize = 1; }
            dt->pfnCreateShaderResourceView(hdev, &a, at(srvh, slot));
            return true;
        }
        tex_dims(k, w, h);                             // D3D11-PATH D.14: kind 1000 = DWM's 3456 x 2234 texture
        tdim = (UINT)w; tht = (UINT)h;
        if (!make_tex(tdim, tht, tf, (s.rttex && slot == srv0) ? D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET : D3D12DDI_RESOURCE_FLAG_0003_NONE, t)) return false;   // D.24 upload_rt
        if (!make_buf((UINT64)tex_pitch(tdim) * (tblk ? (tht + 3) / 4 : tht) + 512 < 256 * 16 + 512 ? 256 * 16 + 512 : (UINT64)tex_pitch(tdim) * (tblk ? (tht + 3) / 4 : tht) + 512,
                      D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, up)) return false;
        D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 a = {};
        a.hDrvResource = t.hr; a.Format = tf; a.ResourceDimension = D3D12DDI_RD_TEXTURE2D; a.Shader4ComponentMapping = 0x1688; a.Tex2D.MipLevels = 1; a.Tex2D.ArraySize = 1;
        dt->pfnCreateShaderResourceView(hdev, &a, at(srvh, slot));
        return true;
    };
    if (d11) {
        // null descriptors everywhere (D3D11On12 copies its null CBV / SRV / UAV / sampler descriptors into every unbound slot)
        srvh = make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, D11_HEAP, true);
        smph = make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE_SAMPLER, D11_SMP, true);
        for (UINT i = 0; i < D11_HEAP; i++) { D3D12DDI_CONSTANT_BUFFER_VIEW_DESC nc = {}; dt->pfnCreateConstantBufferView(hdev, &nc, at(srvh, i)); }
        for (UINT i = 0; i < D11_SMP; i++) {
            D3D12DDI_SAMPLER_DESC sd = {};
            D3D12DDIARG_CREATE_SAMPLER sa = {};
            sd.Filter = D3D12DDI_FILTER_MIN_MAG_MIP_POINT; sd.AddressU = sd.AddressV = sd.AddressW = D3D12DDI_TEXTURE_ADDRESS_MODE_CLAMP; sd.MaxAnisotropy = 1; sd.ComparisonFunc = D3D12DDI_COMPARISON_FUNC_NEVER; sd.MaxLOD = 3.402823466e+38f;
            sa.pSamplerDesc = &sd;
            dt->pfnCreateSampler(hdev, &sa, at(smph, i));
        }
    }
    if (s.tex) {
        if (!d11) srvh = make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, bnd ? (UINT)s.btex.size() : ntex + (s.nulltab ? 1u : 0u), true);
        if (s.compose) {
            D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 a = {};
            a.hDrvResource = off.hr; a.Format = s.src_fmt; a.ResourceDimension = D3D12DDI_RD_TEXTURE2D; a.Shader4ComponentMapping = 0x1688; a.Tex2D.MipLevels = 1; a.Tex2D.ArraySize = 1;
            dt->pfnCreateShaderResourceView(hdev, &a, at(srvh, 0));
        } else if (bnd) {
            for (size_t i = 0; i < s.btex.size(); i++)
                if (!mk_tex(s.btex[i], btr[i], btu[i], (UINT)i, btw[i], bth[i])) return false;
        } else
        if (!mk_tex(s.tex, tex, texup, srv0 + (s.nulltab ? 1u : 0u), tdim1, tht1)) return false;
        if (s.tex2 && !mk_tex(s.tex2, tex2, texup2, srv0 + 1, tdim2, tht2)) return false;
        const UINT nsh = bnd ? (UINT)s.bsmp.size() : 2u;
        if (!d11) smph = make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE_SAMPLER, nsh, true);
        for (UINT i = 0; i < nsh; i++) {
            D3D12DDI_SAMPLER_DESC sd = {};
            D3D12DDIARG_CREATE_SAMPLER sa = {};
            sd.Filter = (bnd ? s.bsmp[i] != 0 : (i ? s.linear2 : s.linear)) ? D3D12DDI_FILTER_MIN_MAG_MIP_LINEAR : D3D12DDI_FILTER_MIN_MAG_MIP_POINT;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D12DDI_TEXTURE_ADDRESS_MODE_CLAMP; sd.MaxAnisotropy = 1; sd.ComparisonFunc = D3D12DDI_COMPARISON_FUNC_NEVER; sd.MaxLOD = 3.402823466e+38f;
            sa.pSamplerDesc = &sd;
            dt->pfnCreateSampler(hdev, &sa, at(smph, smp0 + i));
        }
    }
    // root signature
    D3D12DDI_ROOT_PARAMETER_0013 rp[3] = {};
    D3D12DDI_DESCRIPTOR_RANGE_0013 r0 = {}, r1 = {};
    UINT nrp = 0;
    if (s.sh == SH_CB || s.sh == SH_PC) {
        if (s.rootc) { rp[0].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[0].Constants.Num32BitValues = 4; rp[0].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_VERTEX; }
        else { rp[0].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_CBV; rp[0].ShaderVisibility = s.sh == SH_PC ? D3D12DDI_SHADER_VISIBILITY_PIXEL : D3D12DDI_SHADER_VISIBILITY_VERTEX; }
        nrp = 1;
    } else if (s.sh == SH_TXL) {
        r0.RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV; r0.NumDescriptors = 1; r0.OffsetInDescriptorsFromTableStart = (UINT)D3D12DDI_DESCRIPTOR_RANGE_OFFSET_APPEND;
        rp[0].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[0].DescriptorTable.NumDescriptorRanges = 1; rp[0].DescriptorTable.pDescriptorRanges = &r0; rp[0].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_PIXEL;
        nrp = 1;
    } else if (s.sh == SH_TX || s.sh == SH_DK || s.sh == SH_TXA || s.sh == SH_TX2 || s.sh == SH_TXC || s.sh == SH_TB || s.sh == SH_TG || s.sh == SH_TXFL || s.sh == SH_TXNP || s.sh == SH_VM || s.sh == SH_TAR || sh_p9cb(s.sh) || s.sh == SH_K16 || s.sh == SH_K8 || s.sh == SH_K4 || s.sh == SH_K5 || s.sh == SH_K6 || s.sh == SH_K7 || s.sh == SH_K20 || s.sh == SH_K24 || s.sh == SH_K32) {
        r0.RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV; r0.NumDescriptors = ntex; r0.OffsetInDescriptorsFromTableStart = s.nulltab ? 1u : (UINT)D3D12DDI_DESCRIPTOR_RANGE_OFFSET_APPEND;   // nulltab: descriptor 0 of the table is never written
        rp[0].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[0].DescriptorTable.NumDescriptorRanges = 1; rp[0].DescriptorTable.pDescriptorRanges = &r0; rp[0].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_PIXEL;
        r1.RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SAMPLER; r1.NumDescriptors = nsmp; r1.OffsetInDescriptorsFromTableStart = (UINT)D3D12DDI_DESCRIPTOR_RANGE_OFFSET_APPEND;
        rp[1].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable.NumDescriptorRanges = 1; rp[1].DescriptorTable.pDescriptorRanges = &r1; rp[1].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_PIXEL;
        nrp = 2;
        if (sh_p9cb(s.sh)) {      // P9HANG.md / P9DWM.md: [2] the pixel CBV b0 (the taps)
            rp[2].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_CBV; rp[2].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_PIXEL;
            nrp = 3;
        }
    }
    D3D12DDI_ROOT_PARAMETER_0013 rp11[16] = {};
    D3D12DDI_DESCRIPTOR_RANGE_0013 rg11[16] = {};
    if (d11) {
        static const D3D12DDI_SHADER_VISIBILITY vis11[5] = { D3D12DDI_SHADER_VISIBILITY_VERTEX, D3D12DDI_SHADER_VISIBILITY_PIXEL, D3D12DDI_SHADER_VISIBILITY_GEOMETRY, D3D12DDI_SHADER_VISIBILITY_HULL, D3D12DDI_SHADER_VISIBILITY_DOMAIN };
        for (UINT k = 0; k < 5; k++)
            for (UINT t = 0; t < 3; t++) {
                const UINT i = 3 * k + t;
                rg11[i].RangeType = t == 0 ? D3D12DDI_DESCRIPTOR_RANGE_TYPE_CBV : t == 1 ? D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV : D3D12DDI_DESCRIPTOR_RANGE_TYPE_SAMPLER;
                rg11[i].NumDescriptors = 4; rg11[i].BaseShaderRegister = 0; rg11[i].RegisterSpace = 0; rg11[i].OffsetInDescriptorsFromTableStart = (UINT)D3D12DDI_DESCRIPTOR_RANGE_OFFSET_APPEND;
                rp11[i].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp11[i].DescriptorTable.NumDescriptorRanges = 1; rp11[i].DescriptorTable.pDescriptorRanges = &rg11[i]; rp11[i].ShaderVisibility = vis11[k];
            }
        rg11[15].RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_UAV; rg11[15].NumDescriptors = 1; rg11[15].OffsetInDescriptorsFromTableStart = (UINT)D3D12DDI_DESCRIPTOR_RANGE_OFFSET_APPEND;
        rp11[15].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp11[15].DescriptorTable.NumDescriptorRanges = 1; rp11[15].DescriptorTable.pDescriptorRanges = &rg11[15]; rp11[15].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_ALL;
    }
    D3D12DDI_HROOTSIGNATURE rsig = d11 ? make_rootsig(rp11, 16) : make_rootsig(rp, nrp);
    // shaders + input layout (the app's tables)
    static const Elem lay_vc[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0 }, { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 16 }, { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 32 } };
    static const Elem lay_v4[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0 }, { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 12 }, { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 28 },
                                   { "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 36 }, { "TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 48 } };
    static const Elem lay_an[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0 }, { "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 12 }, { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 24 } };
    static const Elem lay_fl[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0 }, { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 12 }, { "TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 28 },
                                   { "TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 44 } };
    static const Elem lay_si[] = { { "POSITION", 0, DXGI_FORMAT_R16G16_SINT, 0 }, { "COLOR", 0, DXGI_FORMAT_R8G8B8A8_UINT, 4 } };   // D3D11-PATH D.14: vfmt_sint16
    static const Elem lay_np[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0 }, { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 16 }, { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 32 } };
    static const Elem lay_svp[] = { { "SV_POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0 }, { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 16 } };   // LINES.md: DWM's SV_POSITION vertex input
    static const Elem lay_dwm9[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0 }, { "COLOR", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 16 }, { "TEXCOORD", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 32 } };   // P9DWM.md
    static const Elem lay_vm[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0 }, { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 32 } };   // D3D11-PATH D.17 vmiss: no COLOR element
    const unsigned char *vsb = nullptr, *psb = nullptr; size_t vsl = 0, psl = 0;
    const Elem *lay = lay_vc; UINT nlay = 3;
#define SH(v, p) do { vsb = v; vsl = sizeof v; psb = p; psl = sizeof p; } while (0)
    switch (s.sh) {
    case SH_VC: SH(g_vc_vs, g_vc_ps); break;
    case SH_PC: if (s.pstab == 2) SH(g_vc_vs, g_lp_ps); else if (s.pstab) SH(g_vc_vs, g_pt_ps); else SH(g_vc_vs, g_cb_ps); break;
    case SH_DUAL: SH(g_vc_vs, g_dual_ps); break;
    case SH_MRT: if (s.nrt == 2) SH(g_vc_vs, g_mrt2_ps); else if (s.nrt == 3) SH(g_vc_vs, g_mrt3_ps); else if (s.nrt == 4) SH(g_vc_vs, g_mrt4_ps); else SH(g_vc_vs, g_mrt8_ps); break;
    case SH_DA: SH(g_vc_vs, g_da_ps); break;
    case SH_ZO: SH(g_vc_vs, g_zo_ps); break;
    case SH_DC: SH(g_vc_vs, g_dc_ps); break;
    case SH_FW: SH(g_tx_vs, g_fw_ps); break;
    case SH_TB: SH(g_tx_vs, g_tb_ps); break;
    case SH_TG: SH(g_tx_vs, g_tg_ps); break;
    case SH_CB: SH(g_cb_vs, g_vc_ps); break;
    case SH_UV: SH(g_tx_vs, g_uv_ps); break;
    case SH_TXA: SH(g_tx_vs, g_txa_ps); break;
    case SH_TX: SH(g_tx_vs, g_tx_ps); break;
    case SH_TXFL: SH(g_txfl_vs, g_txfl_ps); break;     // D3D11-PATH D.17
    case SH_TXNP: SH(g_txnp_vs, g_txnp_ps); break;
    case SH_KX8: SH(g_tx_vs, g_kx8_ps); break;     // P9HANG.md
    case SH_DWM9: SH(g_dwm9_vs, g_dwm9_ps); lay = lay_dwm9; nlay = 3; break;     // P9DWM.md
    case SH_BXVK: SH(g_kv_vs, g_dwm9_ps); break;     // P9HANG.md round 6 (lay_vc = kx8's layout)
    case SH_BXPK: SH(g_dwm9_vs, g_kxd_ps); lay = lay_dwm9; nlay = 3; break;
    case SH_BXNV: SH(g_dwm9_vs, g_dwm9nv_ps); lay = lay_dwm9; nlay = 3; break;
    case SH_BXNC: SH(g_dwm9_vs, g_dwm9nc_ps); lay = lay_dwm9; nlay = 3; break;
    case SH_DWM9LIT: SH(g_dwm9_vs, g_dwm9lit_ps); lay = lay_dwm9; nlay = 3; break;   // INTEGRATION 161
    case SH_K16: SH(g_tx_vs, g_k16_ps); break;
    case SH_K8: SH(g_tx_vs, g_k8_ps); break;
    case SH_K4: SH(g_tx_vs, g_k4_ps); break;
    case SH_K5: SH(g_tx_vs, g_k5_ps); break;
    case SH_K6: SH(g_tx_vs, g_k6_ps); break;
    case SH_K7: SH(g_tx_vs, g_k7_ps); break;
    case SH_K20: SH(g_tx_vs, g_k20_ps); break;   // P9HANG.md round 3
    case SH_K24: SH(g_tx_vs, g_k24_ps); break;
    case SH_K32: SH(g_tx_vs, g_k32_ps); break;
    case SH_VM: SH(g_tx_vs, g_vm_ps); lay = lay_vm; nlay = 2; break;
    case SH_TAR: SH(g_tx_vs, g_tar_ps); break;
    case SH_DK: SH(g_tx_vs, g_dwk_ps); break;
    case SH_TX2: SH(g_tx_vs, g_tx2_ps); break;
    case SH_TXC: SH(g_tx_vs, g_txc_ps); break;
    case SH_TXL: SH(g_tx_vs, g_txl_ps); break;
    case SH_V4: SH(g_v4_vs, g_v4_ps); lay = lay_v4; nlay = 5; break;
    case SH_FL: SH(g_fl_vs, g_fl_ps); lay = lay_fl; nlay = 4; break;
    case SH_NP: SH(g_np_vs, g_np_ps); lay = lay_np; nlay = 3; break;
    case SH_AN: SH(g_an_vs, g_vc_ps); lay = lay_an; nlay = 3; break;
    case SH_SI: SH(g_si_vs, g_vc_ps); lay = lay_si; nlay = 2; break;
    case SH_SVP: SH(g_svp_vs, g_vc_ps); lay = lay_svp; nlay = 2; break;      // LINES.md
    default: g_why += "unknown shader set in the gate (add it to umd_scenes.cpp); "; return false;
    }
#undef SH
    D3D12DDI_HSHADER hvs = make_shader(vsb, vsl, 0, rsig), hps = make_shader(psb, psl, 1, rsig), hps2 = {};
    D3D12DDIARG_INPUT_ELEMENT_DESC el[8] = {};
    for (UINT i = 0; i < nlay; i++) {
        el[i].InputSlot = 0; el[i].AlignedByteOffset = lay[i].off; el[i].Format = lay[i].f; el[i].InputSlotClass = D3D12DDI_INPUT_CLASSIFICIATION_PER_VERTEX_DATA;
        el[i].InputRegister = input_register(vsb, vsl, lay[i].sem, lay[i].idx);
    }
    // the runtime only passes the elements the vertex shader declares (register found)
    UINT nel = 0;
    for (UINT i = 0; i < nlay; i++) if (el[i].InputRegister != 0xffffffffu) el[nel++] = el[i];
    D3D12DDIARG_CREATEELEMENTLAYOUT_0010 ela = {};
    ela.pVertexElements = el; ela.NumElements = nel;
    D3D12DDI_HELEMENTLAYOUT hel; hel.pDrvPrivate = priv(dt->pfnCalcPrivateElementLayoutSize(hdev, &ela));
    dt->pfnCreateElementLayout(hdev, &ela, hel);
    const BlendDef &bd = g_bl[s.bl];
    D3D12DDI_BLEND_DESC_0010 bdesc = {};
    bdesc.RenderTarget[0].BlendEnable = bd.enable; bdesc.RenderTarget[0].SrcBlend = (D3D12DDI_BLEND)bd.src; bdesc.RenderTarget[0].DestBlend = (D3D12DDI_BLEND)bd.dst; bdesc.RenderTarget[0].BlendOp = (D3D12DDI_BLEND_OP)bd.op;
    bdesc.RenderTarget[0].SrcBlendAlpha = (D3D12DDI_BLEND)bd.srca; bdesc.RenderTarget[0].DestBlendAlpha = (D3D12DDI_BLEND)bd.dsta; bdesc.RenderTarget[0].BlendOpAlpha = (D3D12DDI_BLEND_OP)bd.opa;
    bdesc.RenderTarget[0].LogicOp = D3D12DDI_LOGIC_OP_NOOP; bdesc.RenderTarget[0].RenderTargetWriteMask = bd.mask;
    for (int i = 1; i < 8; i++) { bdesc.RenderTarget[i] = bdesc.RenderTarget[0]; }
    D3D12DDI_HBLENDSTATE hbs; hbs.pDrvPrivate = priv(dt->pfnCalcPrivateBlendStateSize(hdev, &bdesc));
    dt->pfnCreateBlendState(hdev, &bdesc, hbs);
    D3D12DDI_RASTERIZER_DESC_0010 rsd = {};
    rsd.FillMode = D3D12DDI_FILL_MODE_SOLID; rsd.CullMode = D3D12DDI_CULL_MODE_NONE; rsd.DepthClipEnable = TRUE;
    D3D12DDI_HRASTERIZERSTATE hrs1, hrs2;
    hrs1.pDrvPrivate = priv(dt->pfnCalcPrivateRasterizerStateSize(hdev, &rsd)); dt->pfnCreateRasterizerState(hdev, &rsd, hrs1);
    rsd.CullMode = D3D12DDI_CULL_MODE_BACK;
    hrs2.pDrvPrivate = priv(dt->pfnCalcPrivateRasterizerStateSize(hdev, &rsd)); dt->pfnCreateRasterizerState(hdev, &rsd, hrs2);
    D3D12DDI_DEPTH_STENCIL_DESC_0025 dsd = {};
    if (s.depth) { dsd.DepthEnable = TRUE; dsd.DepthWriteMask = D3D12DDI_DEPTH_WRITE_MASK_ALL; dsd.DepthFunc = D3D12DDI_COMPARISON_FUNC_LESS; }
    else { dsd.DepthWriteMask = D3D12DDI_DEPTH_WRITE_MASK_ALL; dsd.DepthFunc = D3D12DDI_COMPARISON_FUNC_LESS; }
    auto set_stencil = [&](int which) {   // CAPTURE-G-GEN 9: the stencil families (scenes_def.h stencil_def)
        if (!s.stencil) return;
        StencilDef sd = stencil_def(s.stencil, which);
        dsd.DepthEnable = sd.depth_enable; dsd.DepthFunc = (D3D12DDI_COMPARISON_FUNC)sd.depth_func; dsd.StencilEnable = sd.stencil_enable; dsd.FrontEnable = dsd.BackEnable = sd.stencil_enable;
        dsd.StencilReadMask = sd.rmask; dsd.StencilWriteMask = sd.wmask;
        dsd.FrontFace = { (D3D12DDI_STENCIL_OP)sd.fail[0], (D3D12DDI_STENCIL_OP)sd.dfail[0], (D3D12DDI_STENCIL_OP)sd.pass[0], (D3D12DDI_COMPARISON_FUNC)sd.func[0] };
        dsd.BackFace = { (D3D12DDI_STENCIL_OP)sd.fail[1], (D3D12DDI_STENCIL_OP)sd.dfail[1], (D3D12DDI_STENCIL_OP)sd.pass[1], (D3D12DDI_COMPARISON_FUNC)sd.func[1] };
    };
    set_stencil(0);
    D3D12DDI_HDEPTHSTENCILSTATE hds; hds.pDrvPrivate = priv(dt->pfnCalcPrivateDepthStencilStateSize(hdev, &dsd));
    dt->pfnCreateDepthStencilState(hdev, &dsd, hds);
    D3D12DDI_HDEPTHSTENCILSTATE hds2 = hds;
    if (s.stencil) {
        set_stencil(1);
        hds2.pDrvPrivate = priv(dt->pfnCalcPrivateDepthStencilStateSize(hdev, &dsd));
        dt->pfnCreateDepthStencilState(hdev, &dsd, hds2);
    }
    D3D12DDIARG_CREATE_PIPELINE_STATE_0033 pa = {};
    D3D12DDI_HRTPIPELINESTATE hrtp = { (void *)0x77 };
    pa.hVertexShader = hvs; pa.hPixelShader = hps; pa.hRootSignature = rsig; pa.hElementLayout = hel; pa.hBlendState = hbs; pa.hRasterizerState = hrs1; pa.hDepthStencilState = hds;
    pa.SampleMask = 0xffffffffu; pa.PrimitiveTopologyType = D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; pa.NumRenderTargets = 1; pa.RTVFormats[0] = rtf; pa.SampleDesc.Count = 1;
    if (nrt > 1) { pa.NumRenderTargets = (UINT)nrt; for (int k = 1; k < nrt; k++) pa.RTVFormats[k] = rtf; }
    if (s.depth) pa.DSVFormat = s.zfmt ? s.zfmt : DXGI_FORMAT_D32_FLOAT;
    D3D12DDI_HPIPELINESTATE pso, pso2 = {};
    for (int r = 0; r < s.churn; r++) {   // D3D11-PATH D.17 pso_churn: 40 live pipelines of distinct strides (an element no shader reads at 48 + 4 i), then all destroyed, as d3d12scenes does
        D3D12DDIARG_INPUT_ELEMENT_DESC ce[4] = { el[0], el[1], el[2], {} };
        D3D12DDI_HPIPELINESTATE live[40];
        D3D12DDI_HELEMENTLAYOUT lel[40];
        if (nel != 3) { g_why += "pso_churn needs the three-element layout; "; return false; }
        ce[3].Format = DXGI_FORMAT_R32_FLOAT; ce[3].InputSlotClass = D3D12DDI_INPUT_CLASSIFICIATION_PER_VERTEX_DATA; ce[3].InputRegister = 3;
        for (int i = 0; i < 40; i++) {
            D3D12DDIARG_CREATE_PIPELINE_STATE_0033 pc = pa;
            D3D12DDIARG_CREATEELEMENTLAYOUT_0010 cla = {};
            ce[3].AlignedByteOffset = 48 + 4 * i;
            cla.pVertexElements = ce; cla.NumElements = 4;
            lel[i].pDrvPrivate = priv(dt->pfnCalcPrivateElementLayoutSize(hdev, &cla));
            dt->pfnCreateElementLayout(hdev, &cla, lel[i]);
            pc.hElementLayout = lel[i];
            live[i].pDrvPrivate = priv(dt->pfnCalcPrivatePipelineStateSize(hdev, &pc));
            if (dt->pfnCreatePipelineState(hdev, &pc, live[i], hrtp) != S_OK) { g_why += "CreateGraphicsPipelineState (churn) refused; "; return false; }
        }
        for (int i = 0; i < 40; i++) { dt->pfnDestroyPipelineState(hdev, live[i]); dt->pfnDestroyElementLayout(hdev, lel[i]); }
    }
    pso.pDrvPrivate = priv(dt->pfnCalcPrivatePipelineStateSize(hdev, &pa));
    if (dt->pfnCreatePipelineState(hdev, &pa, pso, hrtp) != S_OK) { g_why += "CreateGraphicsPipelineState refused; "; return false; }
    D3D12DDI_HPIPELINESTATE psol = {};      // LINES.md: the base pipeline of topology type LINE for the scene's line draws
    bool have_psol = false;
    for (const Draw &dr : s.draws) if (dr.topo == 2 || dr.topo == 3) have_psol = true;
    if (have_psol) {
        D3D12DDIARG_CREATE_PIPELINE_STATE_0033 pl = pa;
        pl.PrimitiveTopologyType = D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_LINE;
        psol.pDrvPrivate = priv(dt->pfnCalcPrivatePipelineStateSize(hdev, &pl));
        if (dt->pfnCreatePipelineState(hdev, &pl, psol, hrtp) != S_OK) { g_why += "CreateGraphicsPipelineState (line) refused; "; return false; }
    }
    if (s.cull2 || s.ps2 || s.stencil) {
        if (s.cull2) pa.hRasterizerState = hrs2;
        pa.hDepthStencilState = hds2;
        if (s.ps2) { hps2 = make_shader(g_vc2_ps, sizeof g_vc2_ps, 1, rsig); pa.hPixelShader = hps2; }
        pso2.pDrvPrivate = priv(dt->pfnCalcPrivatePipelineStateSize(hdev, &pa));
        if (dt->pfnCreatePipelineState(hdev, &pa, pso2, hrtp) != S_OK) { g_why += "CreateGraphicsPipelineState 2 refused; "; return false; }
    }
    // D.24: Scene::pv, every pipeline on the scene's root signature with lay_vc and its own blend state
    std::vector<D3D12DDI_HPIPELINESTATE> pvs;
    for (const PsoVar &v : s.pv) {
        const unsigned char *pvb = nullptr, *ppb = nullptr; size_t pvl = 0, ppl = 0;
#define PVSH(a, b) do { pvb = a; pvl = sizeof a; ppb = b; ppl = sizeof b; } while (0)
        switch (v.set) {
        case PV_VC: PVSH(g_vc_vs, g_vc_ps); break;
        case PV_VC2: PVSH(g_vc_vs, g_vc2_ps); break;
        case PV_TX: PVSH(g_tx_vs, g_tx_ps); break;
        case PV_UV: PVSH(g_tx_vs, g_uv_ps); break;
        case PV_TXA: PVSH(g_tx_vs, g_txa_ps); break;
        case PV_TX2: PVSH(g_tx_vs, g_tx2_ps); break;
        case PV_T3: PVSH(g_tx_vs, g_t3_ps); break;
        case PV_MASK: PVSH(g_tx_vs, g_mask_ps); break;
        default: PVSH(g_tx_vs, g_dwk_ps); break;
        }
#undef PVSH
        D3D12DDIARG_INPUT_ELEMENT_DESC pe[3] = {};
        UINT npe = 0;
        for (UINT i = 0; i < 3; i++) {
            pe[npe].AlignedByteOffset = lay_vc[i].off; pe[npe].Format = lay_vc[i].f; pe[npe].InputSlotClass = D3D12DDI_INPUT_CLASSIFICIATION_PER_VERTEX_DATA;
            pe[npe].InputRegister = input_register(pvb, pvl, lay_vc[i].sem, lay_vc[i].idx);
            if (pe[npe].InputRegister != 0xffffffffu) npe++;
        }
        D3D12DDIARG_CREATEELEMENTLAYOUT_0010 pla = {};
        pla.pVertexElements = pe; pla.NumElements = npe;
        D3D12DDI_HELEMENTLAYOUT pel; pel.pDrvPrivate = priv(dt->pfnCalcPrivateElementLayoutSize(hdev, &pla));
        dt->pfnCreateElementLayout(hdev, &pla, pel);
        const BlendDef &vb2 = g_bl[v.bl];
        D3D12DDI_BLEND_DESC_0010 pbd = {};
        pbd.RenderTarget[0].BlendEnable = vb2.enable; pbd.RenderTarget[0].SrcBlend = (D3D12DDI_BLEND)vb2.src; pbd.RenderTarget[0].DestBlend = (D3D12DDI_BLEND)vb2.dst; pbd.RenderTarget[0].BlendOp = (D3D12DDI_BLEND_OP)vb2.op;
        pbd.RenderTarget[0].SrcBlendAlpha = (D3D12DDI_BLEND)vb2.srca; pbd.RenderTarget[0].DestBlendAlpha = (D3D12DDI_BLEND)vb2.dsta; pbd.RenderTarget[0].BlendOpAlpha = (D3D12DDI_BLEND_OP)vb2.opa;
        pbd.RenderTarget[0].LogicOp = D3D12DDI_LOGIC_OP_NOOP; pbd.RenderTarget[0].RenderTargetWriteMask = vb2.mask;
        for (int i = 1; i < 8; i++) pbd.RenderTarget[i] = pbd.RenderTarget[0];
        D3D12DDI_HBLENDSTATE pbs; pbs.pDrvPrivate = priv(dt->pfnCalcPrivateBlendStateSize(hdev, &pbd));
        dt->pfnCreateBlendState(hdev, &pbd, pbs);
        D3D12DDIARG_CREATE_PIPELINE_STATE_0033 pc = pa;
        pc.hVertexShader = make_shader(pvb, pvl, 0, rsig); pc.hPixelShader = make_shader(ppb, ppl, 1, rsig); pc.hElementLayout = pel; pc.hBlendState = pbs;
        pc.hRasterizerState = hrs1; pc.hDepthStencilState = hds;
        D3D12DDI_HPIPELINESTATE ph; ph.pDrvPrivate = priv(dt->pfnCalcPrivatePipelineStateSize(hdev, &pc));
        if (dt->pfnCreatePipelineState(hdev, &pc, ph, hrtp) != S_OK) { g_why += "CreateGraphicsPipelineState (pv) refused; "; return false; }
        pvs.push_back(ph);
    }
    // compose pass A: the vertex-colour triangle into the offscreen target (SH_VC shaders, no blend, RTV format src_fmt)
    D3D12DDI_HPIPELINESTATE psoa = {};
    if (s.compose) {
        D3D12DDI_HSHADER avs = make_shader(g_vc_vs, sizeof g_vc_vs, 0, rsig), aps = make_shader(g_vc_ps, sizeof g_vc_ps, 1, rsig);
        D3D12DDIARG_INPUT_ELEMENT_DESC ae[3] = {};
        for (UINT i = 0; i < 3; i++) { ae[i].AlignedByteOffset = lay_vc[i].off; ae[i].Format = lay_vc[i].f; ae[i].InputSlotClass = D3D12DDI_INPUT_CLASSIFICIATION_PER_VERTEX_DATA; ae[i].InputRegister = input_register(g_vc_vs, sizeof g_vc_vs, lay_vc[i].sem, lay_vc[i].idx); }
        UINT na = 0;
        for (UINT i = 0; i < 3; i++) if (ae[i].InputRegister != 0xffffffffu) ae[na++] = ae[i];
        D3D12DDIARG_CREATEELEMENTLAYOUT_0010 aela = {};
        aela.pVertexElements = ae; aela.NumElements = na;
        D3D12DDI_HELEMENTLAYOUT ahel; ahel.pDrvPrivate = priv(dt->pfnCalcPrivateElementLayoutSize(hdev, &aela));
        dt->pfnCreateElementLayout(hdev, &aela, ahel);
        D3D12DDI_BLEND_DESC_0010 nb = {};
        for (int i = 0; i < 8; i++) { nb.RenderTarget[i].SrcBlend = D3D12DDI_BLEND_ONE; nb.RenderTarget[i].DestBlend = D3D12DDI_BLEND_ZERO; nb.RenderTarget[i].BlendOp = D3D12DDI_BLEND_OP_ADD; nb.RenderTarget[i].SrcBlendAlpha = D3D12DDI_BLEND_ONE; nb.RenderTarget[i].DestBlendAlpha = D3D12DDI_BLEND_ZERO; nb.RenderTarget[i].BlendOpAlpha = D3D12DDI_BLEND_OP_ADD; nb.RenderTarget[i].LogicOp = D3D12DDI_LOGIC_OP_NOOP; nb.RenderTarget[i].RenderTargetWriteMask = 15; }
        D3D12DDI_HBLENDSTATE anb; anb.pDrvPrivate = priv(dt->pfnCalcPrivateBlendStateSize(hdev, &nb));
        dt->pfnCreateBlendState(hdev, &nb, anb);
        D3D12DDIARG_CREATE_PIPELINE_STATE_0033 pb = pa;
        pb.hVertexShader = avs; pb.hPixelShader = aps; pb.hElementLayout = ahel; pb.hBlendState = anb; pb.RTVFormats[0] = s.src_fmt;
        D3D12DDI_HRTPIPELINESTATE hrta = { (void *)0x78 };
        psoa.pDrvPrivate = priv(dt->pfnCalcPrivatePipelineStateSize(hdev, &pb));
        if (dt->pfnCreatePipelineState(hdev, &pb, psoa, hrta) != S_OK) { g_why += "CreateGraphicsPipelineState (compose pass A) refused; "; return false; }
    }
    // queue and lists
    D3D12DDIARG_CREATECOMMANDQUEUE_0050 qa = {};
    qa.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_3D;
    D3D12DDI_HCOMMANDQUEUE hq; D3D12DDI_HRTCOMMANDQUEUE hrq = { (void *)0x65 };
    hq.pDrvPrivate = priv(dt->pfnCalcPrivateCommandQueueSize(hdev, &qa));
    if (dt->pfnCreateCommandQueue(hdev, &qa, hq, hrq) != S_OK) { g_why += "CreateCommandQueue refused; "; return false; }
    D3D12DDIARG_CREATE_COMMAND_LIST_0040 cla = {};
    cla.Type = D3D12DDI_COMMAND_LIST_TYPE_DIRECT; cla.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_3D;
    std::vector<D3D12DDI_HCOMMANDLIST> cls((size_t)s.lists);
    for (auto &hl : cls) {
        D3D12DDI_HRTCOMMANDLIST hrl = { (void *)0x66 };
        hl.pDrvPrivate = priv(dt->pfnCalcPrivateCommandListSize(hdev, &cla));
        if (dt->pfnCreateCommandList(hdev, &cla, hl, hrl) != S_OK) { g_why += "CreateCommandList refused; "; return false; }
        l3->pfnCloseCommandList(hl);
    }
    D3D12DDI_VIEWPORT vp = { 0.0f, 0.0f, (float)s.w, (float)s.h, 0.0f, 1.0f };
    D3D12DDI_RECT sc = { 0, 0, s.w, s.h };
    const int frames = s.frames < 3 ? s.frames : 3;
    for (int f = 0; f < frames; f++) {
        for (int l = 0; l < s.lists; l++) {
            D3D12DDI_HCOMMANDLIST cl = cls[(size_t)l];
            D3D12DDIARG_RESETCOMMANDLIST_0040 ra = {};
            l3->pfnResetCommandList(cl, &ra);
            l3->pfnSetPipelineState(cl, pso);
            if (s.compose && l == 0) {         // pass A into the offscreen target, then RENDER_TARGET -> PIXEL_SHADER_RESOURCE
                D3D12DDIARG_RESOURCE_BARRIER_0022 ab = {};
                ab.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION; ab.Transition.hResource = off.hr; ab.Transition.Subresource = 0xffffffffu;
                if (f > 0) { ab.Transition.StateBefore = D3D12DDI_RESOURCE_STATE_PIXEL_SHADER_RESOURCE; ab.Transition.StateAfter = D3D12DDI_RESOURCE_STATE_RENDER_TARGET; l3->pfnResourceBarrier(cl, 1, &ab); }
                l3->pfnSetPipelineState(cl, psoa);
                l3->pfnSetGraphicsRootSignature(cl, rsig);
                if (s.hold_w > 0) {            // F6FIX.md Q3: pass 0 = the holder surface
                    D3D12DDI_VIEWPORT hvp = { 0.0f, 0.0f, (float)s.hold_w, (float)s.hold_h, 0.0f, 1.0f };
                    D3D12DDI_RECT hsc = { 0, 0, s.hold_w, s.hold_h };
                    D3D12DDI_VERTEX_BUFFER_VIEW hvb = { vba.va, (UINT)(s.src_verts.size() * 4), (UINT)s.stride };
                    l3->pfnRsSetViewports(cl, 1, &hvp);
                    l3->pfnRsSetScissorRects(cl, 1, &hsc);
                    l3->pfnOMSetRenderTargets(cl, 1, &at(rtvh, 8), FALSE, NULL);
                    l3->pfnClearRenderTargetView(cl, at(rtvh, 8), s.src_clear, 0, NULL);
                    l3->pfnIaSetTopology(cl, (D3D12DDI_PRIMITIVE_TOPOLOGY)4);
                    l3->pfnIASetVertexBuffers(cl, 0, 1, &hvb);
                    l3->pfnDrawInstanced(cl, (UINT)(s.src_verts.size() / (s.stride / 4)), 1, 0, 0);
                }
                D3D12DDI_VIEWPORT avp = { 0.0f, 0.0f, (float)(s.src_w > 0 ? s.src_w : s.w), (float)(s.src_h > 0 ? s.src_h : s.h), 0.0f, 1.0f };
                D3D12DDI_RECT asc = { 0, 0, s.src_w > 0 ? s.src_w : s.w, s.src_h > 0 ? s.src_h : s.h };
                l3->pfnRsSetViewports(cl, 1, &avp);
                l3->pfnRsSetScissorRects(cl, 1, &asc);
                l3->pfnOMSetRenderTargets(cl, 1, &at(rtvh, 1), FALSE, NULL);
                l3->pfnClearRenderTargetView(cl, at(rtvh, 1), src_clear_of(s, f, frames), 0, NULL);
                l3->pfnIaSetTopology(cl, (D3D12DDI_PRIMITIVE_TOPOLOGY)4);
                D3D12DDI_VERTEX_BUFFER_VIEW avb = { vba.va, (UINT)(s.src_verts.size() * 4), (UINT)s.stride };
                l3->pfnIASetVertexBuffers(cl, 0, 1, &avb);
                l3->pfnDrawInstanced(cl, s.pre8 ? 3u : (UINT)(s.src_verts.size() / (s.stride / 4)), 1, 0, 0);     // P9DWM.md: vertices 3..5 are pass 8's
                ab.Transition.StateBefore = D3D12DDI_RESOURCE_STATE_RENDER_TARGET; ab.Transition.StateAfter = D3D12DDI_RESOURCE_STATE_PIXEL_SHADER_RESOURCE; l3->pfnResourceBarrier(cl, 1, &ab);
                l3->pfnSetPipelineState(cl, pso);
            }
            if (l == 0 && s.tex && !s.compose && f == 0) {
                auto upload = [&](Res &t, Res &up, UINT tdim, UINT tht) {
                    D3D12DDIARG_BUFFER_PLACEMENT dp = {}, sp = {};
                    D3D12DDIARG_PLACED_RESOURCE dpr = {}, spr = {};
                    D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT fp = {};
                    dp.BaseAddress.UMD.hResource = t.hr; sp.BaseAddress.UMD.hResource = up.hr;
                    dpr.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE;
                    fp.Format = tf; fp.PhysicalWidth = tdim; fp.PhysicalHeight = tht; fp.PhysicalDepth = 1; fp.Pitch = tex_pitch(tdim); fp.SlicePitch = tex_pitch(tdim) * tht;
                    spr.Layout = D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED; spr.pLayout = &fp;
                    l3->pfnCopyTextureRegion(cl, &dp, dpr, 0, 0, 0, &sp, spr, NULL);
                    D3D12DDIARG_RESOURCE_BARRIER_0022 b = {};
                    b.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.hResource = t.hr; b.Transition.Subresource = 0xffffffffu;
                    b.Transition.StateBefore = D3D12DDI_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12DDI_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                    l3->pfnResourceBarrier(cl, 1, &b);
                };
                if (!suboff.empty()) {      // INTEGRATION.md 100: every subresource of the sub-range scene's texture
                    for (UINT i = 0; i < (UINT)suboff.size(); i++) {
                        const UINT lw = s.tmips > 1 ? (tdim1 >> i ? tdim1 >> i : 1u) : tdim1;
                        D3D12DDIARG_BUFFER_PLACEMENT dp = {}, sp = {};
                        D3D12DDIARG_PLACED_RESOURCE dpr = {}, spr = {};
                        D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT fp = {};
                        dp.BaseAddress.UMD.hResource = tex.hr; dp.BaseAddress.UMD.Offset = i; sp.BaseAddress.UMD.hResource = texup.hr; sp.BaseAddress.UMD.Offset = suboff[i];
                        dpr.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE;
                        fp.Format = DXGI_FORMAT_R8G8B8A8_UNORM; fp.PhysicalWidth = lw; fp.PhysicalHeight = lw; fp.PhysicalDepth = 1; fp.Pitch = 256; fp.SlicePitch = 256 * lw;
                        spr.Layout = D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED; spr.pLayout = &fp;
                        l3->pfnCopyTextureRegion(cl, &dp, dpr, 0, 0, 0, &sp, spr, NULL);
                    }
                    D3D12DDIARG_RESOURCE_BARRIER_0022 b = {};
                    b.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.hResource = tex.hr; b.Transition.Subresource = 0xffffffffu;
                    b.Transition.StateBefore = D3D12DDI_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12DDI_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                    l3->pfnResourceBarrier(cl, 1, &b);
                } else if (bnd) {
                    for (size_t i = 0; i < btr.size(); i++) upload(btr[i], btu[i], btw[i], bth[i]);
                } else
                upload(tex, texup, tdim1, tht1);
                if (s.tex2) upload(tex2, texup2, tdim2, tht2);
            }
            if (s.tex || d11) { D3D12DDI_HDESCRIPTORHEAP hs[2] = { srvh.h, smph.h }; l3->pfnSetDescriptorHeaps(cl, 2, hs); }
            l3->pfnSetGraphicsRootSignature(cl, rsig);
            if (d11) {
                for (UINT k = 0; k < 5; k++) {
                    l3->pfnSetGraphicsRootDescriptorTable(cl, 3 * k, gat(srvh, 8 * k));
                    l3->pfnSetGraphicsRootDescriptorTable(cl, 3 * k + 1, gat(srvh, 8 * k + 4));
                    l3->pfnSetGraphicsRootDescriptorTable(cl, 3 * k + 2, gat(smph, 4 * k));
                }
                l3->pfnSetGraphicsRootDescriptorTable(cl, 15, gat(srvh, D11_UAV));
            } else if (s.tex) {
                l3->pfnSetGraphicsRootDescriptorTable(cl, 0, srvh.gpu);
                if (nsmp) l3->pfnSetGraphicsRootDescriptorTable(cl, 1, smph.gpu);
            }
            l3->pfnRsSetViewports(cl, 1, &vp);
            {   // P9DWM.md: the last list's scissor
                const D3D12DDI_RECT dsc = { s.scis[0], s.scis[1], s.scis[2], s.scis[3] };
                l3->pfnRsSetScissorRects(cl, 1, (s.scis[2] > 0 && l == s.lists - 1) ? &dsc : &sc);
            }
            if (d11x && (l == 0 || s.clear_each)) {     // the clears before the bind
                l3->pfnClearRenderTargetView(cl, rtvh.cpu, s.clear, 0, NULL);
                if (s.depth) l3->pfnClearDepthStencilView(cl, dsvh.cpu, s.sclr ? (D3D10_DDI_CLEAR_DEPTH | D3D10_DDI_CLEAR_STENCIL) : D3D10_DDI_CLEAR_DEPTH, 1.0f, s.sclear, 0, NULL);
            }
            l3->pfnOMSetRenderTargets(cl, (UINT)nrt, rtvs, FALSE, s.depth ? &dsvh.cpu : NULL);
            if (!d11x && (l == 0 || s.clear_each)) {
                l3->pfnClearRenderTargetView(cl, rtvh.cpu, s.clear, 0, NULL);
                for (int k = 1; k < nrt; k++) { float mc[4]; mrt_clear(s, k, mc); l3->pfnClearRenderTargetView(cl, rtvs[k], mc, 0, NULL); }
                if (s.depth) l3->pfnClearDepthStencilView(cl, dsvh.cpu, s.sclr ? (D3D10_DDI_CLEAR_DEPTH | D3D10_DDI_CLEAR_STENCIL) : D3D10_DDI_CLEAR_DEPTH, 1.0f, s.sclear, 0, NULL);
                if (s.pre8 && l == 0 && !s.no8draw) {         // P9DWM.md: dwm's pass 8 into the target (vertices 3..5 of src_verts, the compose source's pipeline); the last list then loads it
                    D3D12DDI_VERTEX_BUFFER_VIEW vb8 = { vba.va, (UINT)(s.src_verts.size() * 4), (UINT)s.stride };
                    l3->pfnSetPipelineState(cl, psoa);
                    l3->pfnIaSetTopology(cl, (D3D12DDI_PRIMITIVE_TOPOLOGY)4);
                    l3->pfnIASetVertexBuffers(cl, 0, 1, &vb8);
                    l3->pfnDrawInstanced(cl, 3, 1, 3, 0);
                    l3->pfnSetPipelineState(cl, pso);
                }
            } else if (!d11x && s.keep_stencil) {     // CAPTURE-G-GEN 10 stencil_load: colour and depth cleared, the stencil of the earlier list kept
                l3->pfnClearRenderTargetView(cl, rtvh.cpu, s.clear, 0, NULL);
                if (s.depth) l3->pfnClearDepthStencilView(cl, dsvh.cpu, D3D10_DDI_CLEAR_DEPTH, 1.0f, 0, 0, NULL);
            }
            l3->pfnIaSetTopology(cl, (D3D12DDI_PRIMITIVE_TOPOLOGY)4);      // TRIANGLELIST
            if (s.bl == BL_CONST) l3->pfnOmSetBlendFactor(cl, g_blend_factor);
            D3D12DDI_VERTEX_BUFFER_VIEW vbv = { vb.va, (UINT)vbbytes, (UINT)s.stride };
            l3->pfnIASetVertexBuffers(cl, 0, 1, &vbv);
            if (isz) { D3D12DDI_INDEX_BUFFER_VIEW ibv = { ib.va, (UINT)isz, s.idx32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT }; l3->pfnIASetIndexBuffer(cl, &ibv); }
            int cur_topo = 4;
            for (size_t d = 0; d < s.draws.size(); d++) {
                if (draw_list(s, d) != l) continue;
                const Draw &dr = s.draws[d];
                const int topo = dr.topo ? dr.topo : 4;     // LINES.md
                if (topo != cur_topo) { l3->pfnIaSetTopology(cl, (D3D12DDI_PRIMITIVE_TOPOLOGY)topo); cur_topo = topo; }
                if (!pvs.empty()) l3->pfnSetPipelineState(cl, pvs[(size_t)dr.pso < pvs.size() ? (size_t)dr.pso : 0]);
                else if (s.cull2 || s.ps2 || s.stencil) l3->pfnSetPipelineState(cl, dr.pso ? pso2 : pso);
                else if (have_psol) l3->pfnSetPipelineState(cl, (topo == 2 || topo == 3) ? psol : pso);
                if (s.stencil) l3->pfnOmSetStencilRef(cl, dr.sref);
                if (bnd && dr.tb >= 0) {                   // D.25: the draw's own tables
                    l3->pfnSetGraphicsRootDescriptorTable(cl, 0, gat(srvh, (UINT)dr.tb));
                    l3->pfnSetGraphicsRootDescriptorTable(cl, 1, gat(smph, (UINT)(dr.sb > 0 ? dr.sb : 0)));
                }
                if (s.srvsel) l3->pfnSetGraphicsRootDescriptorTable(cl, 0, gat(srvh, dr.cb));
                if (s.sh == SH_CB && s.rootc) {
                    const float *tv = &s.cbs[4 * dr.cb];
                    if (s.rootc == 2 && (dr.cb & 1)) { for (UINT k = 0; k < 4; k++) l3->pfnSetGraphicsRoot32BitConstant(cl, 0, *(const UINT *)&tv[k], k); }
                    else l3->pfnSetGraphicsRoot32BitConstants(cl, 0, 4, tv, 0);
                } else if (d11 && (s.sh == SH_CB || s.sh == SH_PC)) {
                    // the constant buffer of this draw: the CBV descriptor b0 of the stage's table is rewritten and the table set again (D3D11On12 does the same through its descriptor ring)
                    const UINT base = s.sh == SH_PC ? (UINT)D11_PS_CBV : 0u, par = s.sh == SH_PC ? 3u : 0u;
                    D3D12DDI_CONSTANT_BUFFER_VIEW_DESC cv11 = {};
                    if (d11x) {         // UpdateSubresource of the DEFAULT constant buffer: upload slot -> cbdef (a copy: the pass ends), the CBV always names cbdef
                        D3D12DDIARG_BUFFER_PLACEMENT dp = {}, sp = {};
                        transition(cl, cbdef.hr, D3D12DDI_RESOURCE_STATE_COMMON, D3D12DDI_RESOURCE_STATE_COPY_DEST);
                        dp.BaseAddress.UMD.hResource = cbdef.hr; sp.BaseAddress.UMD.hResource = cb.hr; sp.BaseAddress.UMD.Offset = s.cboff + 256ull * dr.cb;
                        l3->pfnCopyBufferRegion(cl, dp, sp, 256);
                        transition(cl, cbdef.hr, D3D12DDI_RESOURCE_STATE_COPY_DEST, D3D12DDI_RESOURCE_STATE_COMMON);
                    }
                    cv11.BufferLocation = (d11x ? cbdef.va : cb.va + s.cboff + 256ull * dr.cb); cv11.SizeInBytes = 256;
                    dt->pfnCreateConstantBufferView(hdev, &cv11, at(srvh, base));
                    l3->pfnSetGraphicsRootDescriptorTable(cl, par, gat(srvh, base));
                } else if (s.sh == SH_CB || s.sh == SH_PC) l3->pfnSetGraphicsRootConstantBufferView(cl, 0, cb.va + s.cboff + 256ull * dr.cb);
                else if (sh_p9cb(s.sh)) l3->pfnSetGraphicsRootConstantBufferView(cl, 2, cb.va + s.cboff);    // P9HANG.md / P9DWM.md
                if (s.indirect) l3->pfnExecuteIndirect(cl, isig[dr.indexed ? 1 : 0], 1, place(&iargs, 32ull * d), place(nullptr, 0));   // INTEGRATION.md 102
                else if (dr.indexed) l3->pfnDrawIndexedInstanced(cl, dr.count, dr.inst, dr.first, dr.base, 0);
                else l3->pfnDrawInstanced(cl, dr.count, dr.inst, dr.first, 0);
            }
            if (l == s.lists - 1 && f == frames - 1) {
                D3D12DDIARG_RESOURCE_BARRIER_0022 b = {};
                b.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.hResource = rt.hr; b.Transition.Subresource = 0xffffffffu;
                b.Transition.StateBefore = D3D12DDI_RESOURCE_STATE_RENDER_TARGET; b.Transition.StateAfter = D3D12DDI_RESOURCE_STATE_COPY_SOURCE;
                l3->pfnResourceBarrier(cl, 1, &b);
                D3D12DDIARG_BUFFER_PLACEMENT dp = {}, sp = {};
                D3D12DDIARG_PLACED_RESOURCE dpr = {}, spr = {};
                D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT fp = {};
                dp.BaseAddress.UMD.hResource = rb.hr; sp.BaseAddress.UMD.hResource = rt.hr;
                fp.Format = rtf; fp.PhysicalWidth = (UINT)s.w; fp.PhysicalHeight = (UINT)s.h; fp.PhysicalDepth = 1; fp.Pitch = rbpitch; fp.SlicePitch = rbpitch * (UINT)s.h;
                dpr.Layout = D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED; dpr.pLayout = &fp;
                spr.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE;
                l3->pfnCopyTextureRegion(cl, &dp, dpr, 0, 0, 0, &sp, spr, NULL);
            }
            l3->pfnCloseCommandList(cl);
        }
        int s0 = g_submits;
        if (s.split_exec) { for (auto &one : cls) q3->pfnExecuteCommandLists(hq, 1, &one); }
        else q3->pfnExecuteCommandLists(hq, (UINT)cls.size(), cls.data());
        if (g_submits == s0) { g_why += "ExecuteCommandLists made no submission; "; return false; }
    }
    return true;
}

// ---------------- compute scenes ----------------
static bool cs_pipeline(const unsigned char *cs, size_t len, D3D12DDI_HROOTSIGNATURE rsig, D3D12DDI_HPIPELINESTATE &p)
{
    D3D12DDIARG_CREATE_PIPELINE_STATE_0033 pa = {};
    D3D12DDI_HRTPIPELINESTATE hrtp = { (void *)0x79 };
    pa.hComputeShader = make_shader(cs, len, 2, rsig); pa.hRootSignature = rsig;
    p.pDrvPrivate = priv(dt->pfnCalcPrivatePipelineStateSize(hdev, &pa));
    if (dt->pfnCreatePipelineState(hdev, &pa, p, hrtp) != S_OK) { g_why += "CreateComputePipelineState refused; "; return false; }
    return true;
}
static bool queue_and_list(D3D12DDI_HCOMMANDQUEUE &hq, D3D12DDI_HCOMMANDLIST &cl)
{
    D3D12DDIARG_CREATECOMMANDQUEUE_0050 qa = {};
    D3D12DDI_HRTCOMMANDQUEUE hrq = { (void *)0x65 };
    D3D12DDIARG_CREATE_COMMAND_LIST_0040 cla = {};
    D3D12DDI_HRTCOMMANDLIST hrl = { (void *)0x66 };
    qa.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_3D;
    hq.pDrvPrivate = priv(dt->pfnCalcPrivateCommandQueueSize(hdev, &qa));
    if (dt->pfnCreateCommandQueue(hdev, &qa, hq, hrq) != S_OK) { g_why += "CreateCommandQueue refused; "; return false; }
    cla.Type = D3D12DDI_COMMAND_LIST_TYPE_DIRECT; cla.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_3D;
    cl.pDrvPrivate = priv(dt->pfnCalcPrivateCommandListSize(hdev, &cla));
    if (dt->pfnCreateCommandList(hdev, &cla, cl, hrl) != S_OK) { g_why += "CreateCommandList refused; "; return false; }
    return true;
}
static void transition(D3D12DDI_HCOMMANDLIST cl, D3D12DDI_HRESOURCE r, D3D12DDI_RESOURCE_STATES a, D3D12DDI_RESOURCE_STATES b)
{
    D3D12DDIARG_RESOURCE_BARRIER_0022 br = {};
    br.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION; br.Transition.hResource = r; br.Transition.Subresource = 0xffffffffu; br.Transition.StateBefore = a; br.Transition.StateAfter = b;
    l3->pfnResourceBarrier(cl, 1, &br);
}
static void copy_buf(D3D12DDI_HCOMMANDLIST cl, const Res &d, const Res &s, UINT64 n)
{
    D3D12DDIARG_BUFFER_PLACEMENT dp = {}, sp = {};
    dp.BaseAddress.UMD.hResource = d.hr; sp.BaseAddress.UMD.hResource = s.hr;
    l3->pfnCopyBufferRegion(cl, dp, sp, n);
}
static bool execute(D3D12DDI_HCOMMANDQUEUE hq, D3D12DDI_HCOMMANDLIST cl, int want_submits)
{
    int s0 = g_submits;
    const char *cb = getenv("AGXUMD_COMPUTEBATCH");   /* PERF.md section 6: with compute batching the dispatches of a list are one chain submission (up to 8 each) */
    /* INTEGRATION.md 066: ComputeBatch is on by default (agxumd_kmt.h AGXUMD_DEF_COMPUTEBATCH 1; the gate host has no HKLM\SOFTWARE\AgxUmd key), so only "0" turns it off */
    if ((cb && cb[0] ? atoi(cb) > 0 : 1) && want_submits > 1)
        want_submits = (want_submits + 7) / 8;
    q3->pfnExecuteCommandLists(hq, 1, &cl);
    if (g_submits - s0 < want_submits) { char b[96]; snprintf(b, sizeof b, "ExecuteCommandLists made %d of %d submissions; ", g_submits - s0, want_submits); g_why += b; return false; }
    return true;
}

static bool run_cs_scene(const CsScene &cs)
{
    const bool pass2 = cs.form == CS_PASS2 || cs.form == CS_PASS2_UAVB || cs.form == CS_PASS2_NOB;
    const bool const_uav = cs.form == CS_CONST_UAV || cs.form == CS_DIV || cs.form == CS_TGATOM || cs.form == CS_CONSTTAB || cs_is_nest(cs.form);     // the csadd bindings with another program
    const UINT nw = cs_buf_words(cs.form);
    const UINT64 bytes = (UINT64)nw * 4;
    Res a = {}, b = {}, up = {}, rb = {}, cbuf = {};
    if (!make_buf(bytes, D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE, a) || (pass2 && !make_buf(bytes, D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE, b)) ||
        !make_buf(bytes, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, up) || !make_buf(bytes, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK, rb)) return false;
    for (UINT i = 0; i < nw; i++) ((uint32_t *)up.cpu)[i] = CS_SENT;
    if (cs.form == CS_CBV_UAV) { if (!make_buf(256, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, cbuf)) return false; ((uint32_t *)cbuf.cpu)[0] = 0x1000; ((uint32_t *)cbuf.cpu)[1] = 3; }
    Heap dh = make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, true);
    {
        D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 sv = {};
        sv.Format = DXGI_FORMAT_UNKNOWN; sv.ResourceDimension = D3D12DDI_RD_BUFFER; sv.Shader4ComponentMapping = 0x1688; sv.Buffer.NumElements = CS_WORDS + CS_PAD; sv.Buffer.StructureByteStride = 4;
        D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 uv = {};
        uv.Format = DXGI_FORMAT_UNKNOWN; uv.ResourceDimension = D3D12DDI_RD_BUFFER; uv.Buffer.NumElements = CS_WORDS + CS_PAD; uv.Buffer.StructureByteStride = 4;
        if (cs.form == CS_CONST_TABLE) { uv.hDrvResource = a.hr; dt->pfnCreateUnorderedAccessView(hdev, &uv, at(dh, 0)); }
        else if (pass2) {
            sv.hDrvResource = a.hr; dt->pfnCreateShaderResourceView(hdev, &sv, at(dh, 0));
            uv.hDrvResource = a.hr; dt->pfnCreateUnorderedAccessView(hdev, &uv, at(dh, 1));
            sv.hDrvResource = a.hr; dt->pfnCreateShaderResourceView(hdev, &sv, at(dh, 2));
            uv.hDrvResource = b.hr; dt->pfnCreateUnorderedAccessView(hdev, &uv, at(dh, 3));
        }
    }
    D3D12DDI_ROOT_PARAMETER_0013 rp[2] = {};
    D3D12DDI_DESCRIPTOR_RANGE_0013 rg[2] = {};
    if (cs.form == CS_CBV_UAV) { rp[0].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_CBV; rp[1].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_UAV; }
    else {
        rp[0].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[0].Constants.Num32BitValues = 2;
        if (const_uav) rp[1].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_UAV;
        else {
            UINT n = 0;
            if (pass2) { rg[n].RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV; rg[n].NumDescriptors = 1; rg[n].OffsetInDescriptorsFromTableStart = (UINT)D3D12DDI_DESCRIPTOR_RANGE_OFFSET_APPEND; n++; }
            rg[n].RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_UAV; rg[n].NumDescriptors = 1; rg[n].OffsetInDescriptorsFromTableStart = (UINT)D3D12DDI_DESCRIPTOR_RANGE_OFFSET_APPEND; n++;
            rp[1].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable.NumDescriptorRanges = n; rp[1].DescriptorTable.pDescriptorRanges = rg;
        }
    }
    D3D12DDI_HROOTSIGNATURE rsig = make_rootsig(rp, 2);
    D3D12DDI_HPIPELINESTATE p1, p2 = {};
    const unsigned char *csb = cs.form == CS_NEST_IF4 ? g_csnest_if4_cs : cs.form == CS_NEST_LOOP2 ? g_csnest_loop2_cs : cs.form == CS_NEST_MIX ? g_csnest_mix_cs : cs.form == CS_CONSTTAB ? g_csconsttab_cs : cs.form == CS_DIV ? g_csdiv_cs : cs.form == CS_TGATOM ? g_cstgatom_cs : g_csadd_cs;
    const size_t csl = cs.form == CS_NEST_IF4 ? sizeof g_csnest_if4_cs : cs.form == CS_NEST_LOOP2 ? sizeof g_csnest_loop2_cs : cs.form == CS_NEST_MIX ? sizeof g_csnest_mix_cs : cs.form == CS_CONSTTAB ? sizeof g_csconsttab_cs : cs.form == CS_DIV ? sizeof g_csdiv_cs : cs.form == CS_TGATOM ? sizeof g_cstgatom_cs : sizeof g_csadd_cs;
    if (!cs_pipeline(csb, csl, rsig, p1) || (pass2 && !cs_pipeline(g_cspass2_cs, sizeof g_cspass2_cs, rsig, p2))) return false;
    D3D12DDI_HCOMMANDQUEUE hq; D3D12DDI_HCOMMANDLIST cl;
    if (!queue_and_list(hq, cl)) return false;
    const UINT w1[2] = { 0x1000, 3 }, w2[2] = { 7, 0 };
    copy_buf(cl, a, up, bytes);
    if (pass2) copy_buf(cl, b, up, bytes);
    transition(cl, a.hr, D3D12DDI_RESOURCE_STATE_COPY_DEST, D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS);
    if (pass2) transition(cl, b.hr, D3D12DDI_RESOURCE_STATE_COPY_DEST, D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS);
    l3->pfnSetDescriptorHeaps(cl, 1, &dh.h);
    l3->pfnSetComputeRootSignature(cl, rsig);
    l3->pfnSetPipelineState(cl, p1);
    if (cs.form == CS_CBV_UAV) { l3->pfnSetComputeRootConstantBufferView(cl, 0, cbuf.va); l3->pfnSetComputeRootUnorderedAccessView(cl, 1, a.va); }
    else {
        l3->pfnSetComputeRoot32BitConstants(cl, 0, 2, w1, 0);
        if (const_uav) l3->pfnSetComputeRootUnorderedAccessView(cl, 1, a.va);
        else l3->pfnSetComputeRootDescriptorTable(cl, 1, gat(dh, 0));
    }
    l3->pfnDispatch(cl, CS_WORDS / 64, 1, 1);
    if (pass2) {
        if (cs.form == CS_PASS2) transition(cl, a.hr, D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS, D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        else if (cs.form == CS_PASS2_UAVB) { D3D12DDIARG_RESOURCE_BARRIER_0022 br = {}; br.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_UAV; br.UAV.hResource = a.hr; l3->pfnResourceBarrier(cl, 1, &br); }
        l3->pfnSetPipelineState(cl, p2);
        l3->pfnSetComputeRoot32BitConstants(cl, 0, 2, w2, 0);
        l3->pfnSetComputeRootDescriptorTable(cl, 1, gat(dh, 2));
        l3->pfnDispatch(cl, CS_WORDS / 64, 1, 1);
    }
    transition(cl, pass2 ? b.hr : a.hr, D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS, D3D12DDI_RESOURCE_STATE_COPY_SOURCE);
    copy_buf(cl, rb, pass2 ? b : a, bytes);
    l3->pfnCloseCommandList(cl);
    return execute(hq, cl, pass2 ? 2 : 1);
}

// ---------------- INTEGRATION.md 102 (D3D11-PATH D.23): the dd_* scenes and the ExecuteIndirect draws of the ind_* scenes ----------------
static bool make_sig(D3D12DDI_INDIRECT_ARGUMENT_TYPE t, UINT stride, D3D12DDI_HCOMMANDSIGNATURE &o)
{
    D3D12DDI_INDIRECT_ARGUMENT_DESC ad = {};
    D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 a = {};
    ad.Type = t;
    a.ByteStride = stride; a.NumArgumentDescs = 1; a.pArgumentDescs = &ad; a.NodeMask = 1;
    o.pDrvPrivate = priv(dt->pfnCalcPrivateCommandSignatureSize(hdev, &a));
    if (dt->pfnCreateCommandSignature(hdev, &a, o) != S_OK) { g_why += "CreateCommandSignature refused; "; return false; }
    return true;
}
// the argument record of every draw at 32 * draw (scenes_def.h Scene::indirect)
static bool ind_setup(const Scene &s, D3D12DDI_HCOMMANDSIGNATURE sig[2], Res &args)
{
    if (s.draws.size() > 64 || !make_sig(D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW, 16, sig[0]) || !make_sig(D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, 20, sig[1]) ||
        !make_buf(64 * 32, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, args)) return false;
    for (size_t d = 0; d < s.draws.size(); d++) {
        UINT *r = (UINT *)args.cpu + 8 * d;
        const Draw &dr = s.draws[d];
        r[0] = dr.count; r[1] = 1; r[2] = dr.first; r[3] = dr.indexed ? (UINT)dr.base : 0; r[4] = 0;
    }
    return true;
}
static D3D12DDIARG_BUFFER_PLACEMENT place(const Res *r, UINT64 off)
{
    D3D12DDIARG_BUFFER_PLACEMENT p = {};
    if (r) { p.BaseAddress.UMD.hResource = r->hr; p.BaseAddress.UMD.Offset = off; }
    return p;
}

static bool run_dd_scene(const DdScene &ds)
{
    const DdForm f = ds.form;
    const UINT nw = dd_words(f);
    const UINT64 bytes = (UINT64)nw * 4;
    const bool cs = f == DD_INDIRECT_CS || f == DD_BUNDLE_CS, tex = f == DD_UAVCLR_TEX || f == DD_RESOLVE, uav = f == DD_UAVCLR_UINT || f == DD_UAVCLR_FLOAT || f == DD_UAVCLR_TEX;
    const UINT TW = dd_tex_w(f), TPITCH = 256;
    Res a = {}, up = {}, rb = {}, t0 = {}, t1 = {}, args = {};
    if (!make_buf(bytes, D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE, a) || !make_buf(bytes, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, up) ||
        !make_buf(tex ? TPITCH * TW : bytes, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK, rb)) return false;
    for (UINT i = 0; i < nw; i++) ((uint32_t *)up.cpu)[i] = DD_SENT;
    if (f == DD_ATOMIC) ((uint32_t *)up.cpu)[0] = 0xabcd0123u;
    Heap rtvh = {};
    if (tex) {
        D3D12DDI_CLEAR_VALUES cv = {};
        if (!make_tex(TW, TW, DXGI_FORMAT_R8G8B8A8_UNORM, f == DD_UAVCLR_TEX ? D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS : D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET, t0, &cv)) return false;
        if (f == DD_RESOLVE) {
            if (!make_tex(TW, TW, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12DDI_RESOURCE_FLAG_0003_NONE, t1)) return false;
            rtvh = make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
            D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 rv = {};
            rv.hDrvResource = t0.hr; rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rv.ResourceDimension = D3D12DDI_RD_TEXTURE2D; rv.Tex2D.ArraySize = 1;
            dt->pfnCreateRenderTargetView(hdev, &rv, rtvh.cpu);
        }
    }
    Heap dhc = {}, dh = {};
    if (uav) {
        dhc = make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, false);
        dh = make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
        D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 uv = {};
        if (f == DD_UAVCLR_TEX) { uv.hDrvResource = t0.hr; uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; uv.ResourceDimension = D3D12DDI_RD_TEXTURE2D; }
        else {
            uv.hDrvResource = a.hr; uv.Format = f == DD_UAVCLR_UINT ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R8G8B8A8_UNORM; uv.ResourceDimension = D3D12DDI_RD_BUFFER;
            uv.Buffer.FirstElement = f == DD_UAVCLR_UINT ? 16 : 8; uv.Buffer.NumElements = f == DD_UAVCLR_UINT ? 32 : 16;
        }
        dt->pfnCreateUnorderedAccessView(hdev, &uv, dhc.cpu);
        dt->pfnCopyDescriptorsSimple(hdev, 1, dh.cpu, dhc.cpu, D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    D3D12DDI_HROOTSIGNATURE rsig = {};
    D3D12DDI_HPIPELINESTATE pso = {};
    D3D12DDI_HCOMMANDSIGNATURE dsig = {};
    if (cs) {
        D3D12DDI_ROOT_PARAMETER_0013 rp[2] = {};
        rp[0].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[0].Constants.Num32BitValues = 2;
        rp[1].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_UAV;
        rsig = make_rootsig(rp, 2);
        if (!cs_pipeline(g_csadd_cs, sizeof g_csadd_cs, rsig, pso)) return false;
        if (f == DD_INDIRECT_CS) {
            if (!make_sig(D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH, 12, dsig) || !make_buf(256, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, args)) return false;
            ((UINT *)args.cpu)[0] = 4; ((UINT *)args.cpu)[1] = 1; ((UINT *)args.cpu)[2] = 1;
        }
    }
    D3D12DDI_HCOMMANDQUEUE hq; D3D12DDI_HCOMMANDLIST cl, bl = {};
    if (!queue_and_list(hq, cl)) return false;
    const UINT w1[2] = { 0x1000, 3 };
    if (f == DD_BUNDLE_CS) {
        D3D12DDIARG_CREATE_COMMAND_LIST_0040 cla = {};
        D3D12DDI_HRTCOMMANDLIST hrl = { (void *)0x67 };
        cla.Type = D3D12DDI_COMMAND_LIST_TYPE_BUNDLE; cla.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_3D;
        bl.pDrvPrivate = priv(dt->pfnCalcPrivateCommandListSize(hdev, &cla));
        if (dt->pfnCreateCommandList(hdev, &cla, bl, hrl) != S_OK) { g_why += "CreateCommandList (bundle) refused; "; return false; }
        l3->pfnSetComputeRootSignature(bl, rsig);
        l3->pfnSetPipelineState(bl, pso);
        l3->pfnSetComputeRoot32BitConstants(bl, 0, 2, w1, 0);
        l3->pfnSetComputeRootUnorderedAccessView(bl, 1, a.va);
        l3->pfnDispatch(bl, 4, 1, 1);
        l3->pfnCloseCommandList(bl);
    }
    copy_buf(cl, a, up, bytes);
    if (f == DD_ATOMIC) l3->pfnAtomicCopyBufferRegion(cl, place(&a, 12), place(&up, 0), 4);
    if (f == DD_WBI) {
        const D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032 p[3] = { { a.va + 4, 0x11111111u }, { a.va + 20, 0x55555555u }, { a.va + 36, 0x99999999u } };
        l3->pfnWriteBufferImmediate(cl, 3, p, nullptr);
    }
    transition(cl, a.hr, D3D12DDI_RESOURCE_STATE_COPY_DEST, D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS);
    if (uav) {
        l3->pfnSetDescriptorHeaps(cl, 1, &dh.h);
        if (f == DD_UAVCLR_UINT) { const UINT v[4] = { 0x12345678u, 0, 0, 0 }; l3->pfnClearUnorderedAccessViewUint(cl, dh.gpu, dhc.cpu, a.hr, v, 0, nullptr); }
        else if (f == DD_UAVCLR_FLOAT) { const FLOAT v[4] = { 1.0f, 0.0f, 0.2f, 0.6f }; l3->pfnClearUnorderedAccessViewFloat(cl, dh.gpu, dhc.cpu, a.hr, v, 0, nullptr); }
        else {
            const FLOAT red[4] = { 1, 0, 0, 1 }, green[4] = { 0, 1, 0, 1 };
            const D3D12DDI_RECT r = { 2, 2, 6, 5 };
            l3->pfnClearUnorderedAccessViewFloat(cl, dh.gpu, dhc.cpu, t0.hr, red, 0, nullptr);
            D3D12DDIARG_RESOURCE_BARRIER_0022 br = {}; br.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_UAV; br.UAV.hResource = t0.hr; l3->pfnResourceBarrier(cl, 1, &br);
            l3->pfnClearUnorderedAccessViewFloat(cl, dh.gpu, dhc.cpu, t0.hr, green, 1, &r);
        }
    }
    if (f == DD_RESOLVE) {
        const FLOAT blue[4] = { 0, 0, 1, 1 };
        l3->pfnClearRenderTargetView(cl, rtvh.cpu, blue, 0, nullptr);
        transition(cl, t0.hr, D3D12DDI_RESOURCE_STATE_RENDER_TARGET, D3D12DDI_RESOURCE_STATE_RESOLVE_SOURCE);
        l3->pfnResourceResolveSubresource(cl, t1.hr, 0, t0.hr, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    }
    if (cs) {
        l3->pfnSetComputeRootSignature(cl, rsig);
        if (f == DD_BUNDLE_CS) l3->pfnExecuteBundle(cl, bl);
        else {
            l3->pfnSetPipelineState(cl, pso);
            l3->pfnSetComputeRoot32BitConstants(cl, 0, 2, w1, 0);
            l3->pfnSetComputeRootUnorderedAccessView(cl, 1, a.va);
            l3->pfnExecuteIndirect(cl, dsig, 1, place(&args, 0), place(nullptr, 0));
        }
    }
    if (tex) {
        Res &src = f == DD_RESOLVE ? t1 : t0;
        transition(cl, src.hr, f == DD_RESOLVE ? D3D12DDI_RESOURCE_STATE_RESOLVE_DEST : D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS, D3D12DDI_RESOURCE_STATE_COPY_SOURCE);
        D3D12DDIARG_BUFFER_PLACEMENT dp = {}, sp = {};
        D3D12DDIARG_PLACED_RESOURCE dpr = {}, spr = {};
        D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT fp = {};
        dp.BaseAddress.UMD.hResource = rb.hr; sp.BaseAddress.UMD.hResource = src.hr;
        fp.Format = DXGI_FORMAT_R8G8B8A8_UNORM; fp.PhysicalWidth = TW; fp.PhysicalHeight = TW; fp.PhysicalDepth = 1; fp.Pitch = TPITCH; fp.SlicePitch = TPITCH * TW;
        dpr.Layout = D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED; dpr.pLayout = &fp;
        spr.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE;
        l3->pfnCopyTextureRegion(cl, &dp, dpr, 0, 0, 0, &sp, spr, NULL);
    } else {
        transition(cl, a.hr, D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS, D3D12DDI_RESOURCE_STATE_COPY_SOURCE);
        copy_buf(cl, rb, a, bytes);
    }
    l3->pfnCloseCommandList(cl);
    if (!execute(hq, cl, cs || f == DD_RESOLVE ? 1 : 0)) return false;
    if (cs || f == DD_RESOLVE) return true;      // the fake KMD runs no GPU work: refusals only
    int bad = 0;                                 // the CPU work of the UMD is real in the fake memory: the verdict of the app
    for (UINT i = 0; i < nw; i++) {
        uint32_t got;
        memcpy(&got, tex ? (const uint8_t *)rb.cpu + (i / TW) * TPITCH + (i % TW) * 4 : (const uint8_t *)rb.cpu + 4 * i, 4);
        if (got != dd_want(f, i)) { if (bad < 3) { char b[96]; snprintf(b, sizeof b, "%s %u: got 0x%08x want 0x%08x; ", tex ? "texel" : "word", i, got, dd_want(f, i)); g_why += b; } bad++; }
    }
    return bad == 0;
}

// DWMCOPY.md: the cp_* scenes (scenes_def.h g_cp).  The fake KMD runs no GPU work: a copy into a render target (the copy pass, or the CPU encode behind a GPU clear) is checked for
// refusals only; a copy into a plain texture is the UMD's CPU work in the fake memory, checked texel by texel against cp_want.
static void cp_fp(D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT &fp, UINT w, UINT h)
{
    fp = {};
    fp.Format = DXGI_FORMAT_B8G8R8A8_UNORM; fp.PhysicalWidth = w; fp.PhysicalHeight = h; fp.PhysicalDepth = 1; fp.Pitch = cp_pitch(w); fp.SlicePitch = cp_pitch(w) * h;
}
static void cp_copy_from_fp(D3D12DDI_HCOMMANDLIST cl, const Res &dst, UINT dx, UINT dy, const Res &buf, UINT w, UINT h, const D3D12DDI_BOX *box)
{
    D3D12DDIARG_BUFFER_PLACEMENT dp = {}, sp = {};
    D3D12DDIARG_PLACED_RESOURCE dpr = {}, spr = {};
    D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT fp;
    cp_fp(fp, w, h);
    dp.BaseAddress.UMD.hResource = dst.hr; sp.BaseAddress.UMD.hResource = buf.hr;
    dpr.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE;
    spr.Layout = D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED; spr.pLayout = &fp;
    l3->pfnCopyTextureRegion(cl, &dp, dpr, dx, dy, 0, &sp, spr, box);
}
static bool run_cp_scene(const CpScene &c)
{
    const UINT sp = cp_pitch(c.sw), dpitch = cp_pitch(c.dw);
    Res up = {}, bgup = {}, rb = {}, src = {}, dst = {};
    if (!make_buf((UINT64)sp * c.sh, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, up) || !make_buf((UINT64)dpitch * c.dh, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK, rb)) return false;
    if (c.dst == CPD_TEX && !make_buf((UINT64)dpitch * c.dh, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, bgup)) return false;
    for (UINT y = 0; y < c.sh; y++) for (UINT x = 0; x < c.sw; x++) { const uint32_t v = cp_texel(x, y); memcpy((uint8_t *)up.cpu + (size_t)y * sp + (size_t)x * 4, &v, 4); }
    if (bgup.cpu) for (UINT y = 0; y < c.dh; y++) for (UINT x = 0; x < c.dw; x++) memcpy((uint8_t *)bgup.cpu + (size_t)y * dpitch + (size_t)x * 4, &CP_BG, 4);
    D3D12DDI_CLEAR_VALUES cv = {};
    if (c.src != CPS_BUF && !make_tex(c.sw, c.sh, DXGI_FORMAT_B8G8R8A8_UNORM, c.src == CPS_RT ? D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET : D3D12DDI_RESOURCE_FLAG_0003_NONE, src, &cv)) return false;
    if (!make_tex(c.dw, c.dh, DXGI_FORMAT_B8G8R8A8_UNORM, c.dst == CPD_RT ? D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET : D3D12DDI_RESOURCE_FLAG_0003_NONE, dst, &cv)) return false;
    Heap rtvh = {};
    if (c.dst == CPD_RT) {
        rtvh = make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
        D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 rv = {};
        rv.hDrvResource = dst.hr; rv.Format = DXGI_FORMAT_B8G8R8A8_UNORM; rv.ResourceDimension = D3D12DDI_RD_TEXTURE2D; rv.Tex2D.ArraySize = 1;
        dt->pfnCreateRenderTargetView(hdev, &rv, rtvh.cpu);
    }
    D3D12DDI_HCOMMANDQUEUE hq; D3D12DDI_HCOMMANDLIST cl;
    if (!queue_and_list(hq, cl)) return false;
    if (c.src != CPS_BUF) {
        cp_copy_from_fp(cl, src, 0, 0, up, c.sw, c.sh, nullptr);
        transition(cl, src.hr, D3D12DDI_RESOURCE_STATE_COPY_DEST, D3D12DDI_RESOURCE_STATE_COPY_SOURCE);
    }
    if (c.dst == CPD_RT) {
        const FLOAT bg[4] = { 0, 1, 0, 1 };
        l3->pfnClearRenderTargetView(cl, rtvh.cpu, bg, 0, nullptr);
        transition(cl, dst.hr, D3D12DDI_RESOURCE_STATE_RENDER_TARGET, D3D12DDI_RESOURCE_STATE_COPY_DEST);
    } else {
        cp_copy_from_fp(cl, dst, 0, 0, bgup, c.dw, c.dh, nullptr);
    }
    D3D12DDI_BOX box = {};
    box.Left = c.bx0; box.Top = c.by0; box.Front = 0; box.Right = c.bx1; box.Bottom = c.by1; box.Back = 1;
    if (c.whole) l3->pfnResourceCopy(cl, dst.hr, src.hr);
    else if (c.src == CPS_BUF) cp_copy_from_fp(cl, dst, c.dx, c.dy, up, c.sw, c.sh, &box);
    else {
        D3D12DDIARG_BUFFER_PLACEMENT dp = {}, spl = {};
        D3D12DDIARG_PLACED_RESOURCE dpr = {}, spr = {};
        dp.BaseAddress.UMD.hResource = dst.hr; spl.BaseAddress.UMD.hResource = src.hr;
        dpr.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE; spr.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE;
        l3->pfnCopyTextureRegion(cl, &dp, dpr, c.dx, c.dy, 0, &spl, spr, &box);
    }
    transition(cl, dst.hr, D3D12DDI_RESOURCE_STATE_COPY_DEST, D3D12DDI_RESOURCE_STATE_COPY_SOURCE);
    {
        D3D12DDIARG_BUFFER_PLACEMENT dp = {}, spl = {};
        D3D12DDIARG_PLACED_RESOURCE dpr = {}, spr = {};
        D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT fp;
        cp_fp(fp, c.dw, c.dh);
        dp.BaseAddress.UMD.hResource = rb.hr; spl.BaseAddress.UMD.hResource = dst.hr;
        dpr.Layout = D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED; dpr.pLayout = &fp;
        spr.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE;
        l3->pfnCopyTextureRegion(cl, &dp, dpr, 0, 0, 0, &spl, spr, nullptr);
    }
    l3->pfnCloseCommandList(cl);
    if (!execute(hq, cl, c.dst == CPD_RT ? 1 : 0)) return false;
    if (c.dst == CPD_RT) return true;            // the copy pass / the clear are GPU work: refusals only
    long long bad = 0;
    for (UINT y = 0; y < c.dh; y++)
        for (UINT x = 0; x < c.dw; x++) {
            uint32_t got;
            memcpy(&got, (const uint8_t *)rb.cpu + (size_t)y * dpitch + (size_t)x * 4, 4);
            if (got != cp_want(c, x, y)) { if (bad < 3) { char b[96]; snprintf(b, sizeof b, "texel (%u,%u): got 0x%08x want 0x%08x; ", x, y, got, cp_want(c, x, y)); g_why += b; } bad++; }
        }
    return bad == 0;
}

// csarrld (scenes_def.h): the Texture2DArray view + raw buffer SRV + structured UAV, one dispatch; the compiler needs AGX3C_ARRAY_CLAMP=1 (the gate run sets it)
static bool run_csarrld_scene()
{
    const UINT64 slice = (UINT64)ARL_PITCH * ARL_N, tbytes = slice * ARL_LAYERS, obytes = (UINT64)(16 + 4) * 16, lbytes = 256;
    Res tex = {}, uptex = {}, upl = {}, lbuf = {}, rb = {}, obuf = {}, oup = {};
    if (!make_tex(ARL_N, ARL_N, DXGI_FORMAT_R32G32B32A32_FLOAT, (D3D12DDI_RESOURCE_FLAGS_0003)0, tex, nullptr, ARL_LAYERS)) return false;
    if (!make_buf(tbytes, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, uptex) || !make_buf(lbytes, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, upl) || !make_buf(lbytes, D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE, lbuf) ||
        !make_buf(obytes, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK, rb) || !make_buf(obytes, D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE, obuf) || !make_buf(obytes, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, oup)) return false;
    {
        float *p = (float *)uptex.cpu;
        for (UINT z = 0; z < ARL_LAYERS; z++)
            for (UINT y = 0; y < ARL_N; y++)
                for (UINT x = 0; x < ARL_PITCH / 16; x++) {
                    float *t = p + (z * slice + y * ARL_PITCH) / 4 + 4 * x;
                    t[0] = (float)x; t[1] = (float)y; t[2] = (float)z; t[3] = 1.0f;
                }
        memset(upl.cpu, 0, lbytes);
        memcpy(upl.cpu, g_arl_probe, sizeof g_arl_probe);
        for (UINT i = 0; i < obytes / 4; i++) ((uint32_t *)oup.cpu)[i] = CS_SENT;
    }
    Heap dh = make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, true);
    {
        D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 sv = {};
        sv.hDrvResource = tex.hr; sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; sv.ResourceDimension = D3D12DDI_RD_TEXTURE2D; sv.Shader4ComponentMapping = 0x1688; sv.Tex2D.MipLevels = 1; sv.Tex2D.ArraySize = ARL_LAYERS;
        dt->pfnCreateShaderResourceView(hdev, &sv, at(dh, 0));
        D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 bv = {};
        bv.hDrvResource = lbuf.hr; bv.Format = DXGI_FORMAT_R32_TYPELESS; bv.ResourceDimension = D3D12DDI_RD_BUFFER; bv.Shader4ComponentMapping = 0x1688; bv.Buffer.NumElements = (UINT)(lbytes / 4); bv.Buffer.Flags = D3D12DDI_BUFFER_SRV_FLAG_RAW;
        dt->pfnCreateShaderResourceView(hdev, &bv, at(dh, 1));
        D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 uv = {};
        uv.hDrvResource = obuf.hr; uv.Format = DXGI_FORMAT_UNKNOWN; uv.ResourceDimension = D3D12DDI_RD_BUFFER; uv.Buffer.NumElements = 16 + 4; uv.Buffer.StructureByteStride = 16;
        dt->pfnCreateUnorderedAccessView(hdev, &uv, at(dh, 2));
    }
    D3D12DDI_ROOT_PARAMETER_0013 rp[1] = {};
    D3D12DDI_DESCRIPTOR_RANGE_0013 rg[2] = {};
    rg[0].RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV; rg[0].NumDescriptors = 2; rg[0].OffsetInDescriptorsFromTableStart = (UINT)D3D12DDI_DESCRIPTOR_RANGE_OFFSET_APPEND;
    rg[1].RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_UAV; rg[1].NumDescriptors = 1; rg[1].OffsetInDescriptorsFromTableStart = (UINT)D3D12DDI_DESCRIPTOR_RANGE_OFFSET_APPEND;
    rp[0].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[0].DescriptorTable.NumDescriptorRanges = 2; rp[0].DescriptorTable.pDescriptorRanges = rg;
    D3D12DDI_HROOTSIGNATURE rsig = make_rootsig(rp, 1);
    D3D12DDI_HPIPELINESTATE pso;
    if (!cs_pipeline(g_csarrld_cs, sizeof g_csarrld_cs, rsig, pso)) return false;
    D3D12DDI_HCOMMANDQUEUE hq; D3D12DDI_HCOMMANDLIST cl;
    if (!queue_and_list(hq, cl)) return false;
    for (UINT z = 0; z < ARL_LAYERS; z++) {        // one copy per slice (subresource z of a one-level array)
        D3D12DDIARG_BUFFER_PLACEMENT dp = {}, sp = {};
        D3D12DDIARG_PLACED_RESOURCE dpr = {}, spr = {};
        D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT fp = {};
        dp.BaseAddress.UMD.hResource = tex.hr; dp.BaseAddress.UMD.Offset = z; sp.BaseAddress.UMD.hResource = uptex.hr; sp.BaseAddress.UMD.Offset = z * slice;
        dpr.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE;
        fp.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; fp.PhysicalWidth = ARL_N; fp.PhysicalHeight = ARL_N; fp.PhysicalDepth = 1; fp.Pitch = ARL_PITCH; fp.SlicePitch = ARL_PITCH * ARL_N;
        spr.Layout = D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED; spr.pLayout = &fp;
        l3->pfnCopyTextureRegion(cl, &dp, dpr, 0, 0, 0, &sp, spr, NULL);
    }
    copy_buf(cl, lbuf, upl, lbytes);
    copy_buf(cl, obuf, oup, obytes);
    transition(cl, tex.hr, D3D12DDI_RESOURCE_STATE_COPY_DEST, D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(cl, lbuf.hr, D3D12DDI_RESOURCE_STATE_COPY_DEST, D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(cl, obuf.hr, D3D12DDI_RESOURCE_STATE_COPY_DEST, D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS);
    l3->pfnSetDescriptorHeaps(cl, 1, &dh.h);
    l3->pfnSetComputeRootSignature(cl, rsig);
    l3->pfnSetPipelineState(cl, pso);
    l3->pfnSetComputeRootDescriptorTable(cl, 0, dh.gpu);
    l3->pfnDispatch(cl, 1, 1, 1);
    transition(cl, obuf.hr, D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS, D3D12DDI_RESOURCE_STATE_COPY_SOURCE);
    copy_buf(cl, rb, obuf, obytes);
    l3->pfnCloseCommandList(cl);
    return execute(hq, cl, 1);
}

static bool run_cstex_scene(const CsTexScene &cs)
{
    if (cs.form == CST_ARRLD) return run_csarrld_scene();
    const bool rd = cs.form == CST_TEXREAD;
    const UINT64 obytes = (UINT64)(CST_N * CST_N + 4) * 16;
    Res tex = {}, up = {}, rb = {}, obuf = {}, oup = {};
    if (!make_tex(CST_N, CST_N, DXGI_FORMAT_R8G8B8A8_UNORM, (D3D12DDI_RESOURCE_FLAGS_0003)(rd ? 0 : D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS), tex)) return false;
    if (!make_buf((UINT64)CST_PITCH * CST_N, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, up) || !make_buf(rd ? obytes : (UINT64)CST_PITCH * CST_N, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK, rb)) return false;
    if (!rd && up.cpu)          // INTEGRATION.md 026: a texel pattern; the fake GPU writes nothing, so the readback must return it through upload -> image -> write-back -> readback
        for (UINT i = 0; i < CST_PITCH * CST_N / 4; i++) ((uint32_t *)up.cpu)[i] = 0x01000000u * (i & 0xff) + 0x10203u * (i / (CST_PITCH / 4)) + 0x55u;
    if (rd && (!make_buf(obytes, D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE, obuf) || !make_buf(obytes, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, oup))) return false;
    Heap dh = make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, true);
    if (rd) {
        D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 sv = {};
        sv.hDrvResource = tex.hr; sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sv.ResourceDimension = D3D12DDI_RD_TEXTURE2D; sv.Shader4ComponentMapping = 0x1688; sv.Tex2D.MipLevels = 1; sv.Tex2D.ArraySize = 1;
        dt->pfnCreateShaderResourceView(hdev, &sv, at(dh, 0));
        D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 uv = {};
        uv.hDrvResource = obuf.hr; uv.Format = DXGI_FORMAT_UNKNOWN; uv.ResourceDimension = D3D12DDI_RD_BUFFER; uv.Buffer.NumElements = CST_N * CST_N + 4; uv.Buffer.StructureByteStride = 16;
        dt->pfnCreateUnorderedAccessView(hdev, &uv, at(dh, 1));
    } else {
        D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 uv = {};
        uv.hDrvResource = tex.hr; uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; uv.ResourceDimension = D3D12DDI_RD_TEXTURE2D; uv.Tex2D.ArraySize = 1;
        dt->pfnCreateUnorderedAccessView(hdev, &uv, at(dh, 0));
    }
    D3D12DDI_ROOT_PARAMETER_0013 rp[1] = {};
    D3D12DDI_DESCRIPTOR_RANGE_0013 rg[2] = {};
    UINT n = 0;
    if (rd) { rg[n].RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV; rg[n].NumDescriptors = 1; rg[n].OffsetInDescriptorsFromTableStart = (UINT)D3D12DDI_DESCRIPTOR_RANGE_OFFSET_APPEND; n++; }
    rg[n].RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_UAV; rg[n].NumDescriptors = 1; rg[n].OffsetInDescriptorsFromTableStart = (UINT)D3D12DDI_DESCRIPTOR_RANGE_OFFSET_APPEND; n++;
    rp[0].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[0].DescriptorTable.NumDescriptorRanges = n; rp[0].DescriptorTable.pDescriptorRanges = rg;
    D3D12DDI_HROOTSIGNATURE rsig = make_rootsig(rp, 1);
    D3D12DDI_HPIPELINESTATE pso;
    if (!(rd ? cs_pipeline(g_cstexread_cs, sizeof g_cstexread_cs, rsig, pso) : cs_pipeline(g_csimgwrite_cs, sizeof g_csimgwrite_cs, rsig, pso))) return false;
    D3D12DDI_HCOMMANDQUEUE hq; D3D12DDI_HCOMMANDLIST cl;
    if (!queue_and_list(hq, cl)) return false;
    {
        D3D12DDIARG_BUFFER_PLACEMENT dp = {}, sp = {};
        D3D12DDIARG_PLACED_RESOURCE dpr = {}, spr = {};
        D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT fp = {};
        dp.BaseAddress.UMD.hResource = tex.hr; sp.BaseAddress.UMD.hResource = up.hr;
        dpr.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE;
        fp.Format = DXGI_FORMAT_R8G8B8A8_UNORM; fp.PhysicalWidth = CST_N; fp.PhysicalHeight = CST_N; fp.PhysicalDepth = 1; fp.Pitch = CST_PITCH; fp.SlicePitch = CST_PITCH * CST_N;
        spr.Layout = D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED; spr.pLayout = &fp;
        l3->pfnCopyTextureRegion(cl, &dp, dpr, 0, 0, 0, &sp, spr, NULL);
    }
    transition(cl, tex.hr, D3D12DDI_RESOURCE_STATE_COPY_DEST, rd ? D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS);
    if (rd) { copy_buf(cl, obuf, oup, obytes); transition(cl, obuf.hr, D3D12DDI_RESOURCE_STATE_COPY_DEST, D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS); }
    l3->pfnSetDescriptorHeaps(cl, 1, &dh.h);
    l3->pfnSetComputeRootSignature(cl, rsig);
    l3->pfnSetPipelineState(cl, pso);
    l3->pfnSetComputeRootDescriptorTable(cl, 0, dh.gpu);
    l3->pfnDispatch(cl, 1, 1, 1);
    if (rd) { transition(cl, obuf.hr, D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS, D3D12DDI_RESOURCE_STATE_COPY_SOURCE); copy_buf(cl, rb, obuf, obytes); }
    else {      // INTEGRATION.md 026: the readback of the RW texture (d3d12scenes does the same): the write-back's linear rows at the resource pitch into the footprint
        transition(cl, tex.hr, D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS, D3D12DDI_RESOURCE_STATE_COPY_SOURCE);
        D3D12DDIARG_BUFFER_PLACEMENT dp = {}, sp = {};
        D3D12DDIARG_PLACED_RESOURCE dpr = {}, spr = {};
        D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT fp = {};
        dp.BaseAddress.UMD.hResource = rb.hr; sp.BaseAddress.UMD.hResource = tex.hr;
        fp.Format = DXGI_FORMAT_R8G8B8A8_UNORM; fp.PhysicalWidth = CST_N; fp.PhysicalHeight = CST_N; fp.PhysicalDepth = 1; fp.Pitch = CST_PITCH; fp.SlicePitch = CST_PITCH * CST_N;
        dpr.Layout = D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED; dpr.pLayout = &fp;
        spr.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE;
        l3->pfnCopyTextureRegion(cl, &dp, dpr, 0, 0, 0, &sp, spr, NULL);
    }
    l3->pfnCloseCommandList(cl);
    if (!execute(hq, cl, 1)) return false;
    if (!rd && up.cpu && rb.cpu)
        for (UINT y = 0; y < CST_N; y++)
            if (memcmp((const uint8_t *)rb.cpu + y * CST_PITCH, (const uint8_t *)up.cpu + y * CST_PITCH, CST_N * 4)) {
                char b[120]; snprintf(b, sizeof b, "RW texture row %u did not come back through image, write-back and readback; ", y); g_why += b; return false;
            }
    return true;
}

#include "gb_gate.h"          // the gpubench scenes (tools/gb): every scene of our benchmark app through the DDI

// ---------------- main ----------------
static long log_size(const char *p) { FILE *f = p ? fopen(p, "rb") : nullptr; long n = 0; if (f) { fseek(f, 0, SEEK_END); n = ftell(f); fclose(f); } return n; }
static void print_log_refusals(const char *p, long from)
{
    FILE *f = p ? fopen(p, "rb") : nullptr;
    char line[2048];
    int n = 0;
    if (!f) return;
    fseek(f, from, SEEK_SET);
    while (fgets(line, sizeof line, f) && n < 12)
        if (strstr(line, "refus") || strstr(line, "REFUS") || strstr(line, "not served") || strstr(line, "unknown") || strstr(line, "FAIL") || strstr(line, "cannot draw") || strstr(line, "draw: skipped")) { printf("     log: %s", line); n++; }
    fclose(f);
}

// D3D11-PATH D.17: a pipeline the DLL cannot build is now an object that cannot draw (S_OK, so D3D11On12 does not remove the device); for the gate it is still a refusal: the log marks it
static bool log_has(const char *p, long from, const char *what)
{
    FILE *f = p ? fopen(p, "rb") : nullptr;
    char line[2048];
    bool hit = false;
    if (!f) return false;
    fseek(f, from, SEEK_SET);
    while (!hit && fgets(line, sizeof line, f))
        hit = strstr(line, what) != nullptr;
    fclose(f);
    return hit;
}

#include "video_gate.h"      // VIDEO.md step 2: the video DDI scenes

int main(int argc, char **argv)
{
    const char *logf = getenv("AGXUMD_LOGFILE");
    std::vector<std::string> only;
    int fails = 0, runs = 0;

    if (argc < 2) { printf("usage: umd_scenes.exe agxumd.dll [scene ...]\n"); return 2; }
    for (int i = 2; i < argc; i++) only.push_back(argv[i]);
    if (open_dll(argv[1])) return 2;
    build_scenes();
    auto wanted = [&](const char *n) { if (only.empty()) return true; for (auto &o : only) if (o == n) return true; return false; };
    auto one = [&](const char *name, auto &&fn) {
        if (!wanted(name)) return;
        g_why.clear(); g_seterr = g_listerr = g_badblob = g_allocfail = g_aliased = g_stolen_live = 0;
        long lp = log_size(logf);
        if (device_open()) { printf("FAIL %s: CreateDevice\n", name); fails++; runs++; return; }
        bool ok = fn();
        if (g_seterr || g_listerr || g_badblob || g_allocfail || g_aliased || g_stolen_live) ok = false;
        device_close();
        free_keep();
        if (log_has(logf, lp, "its draws are skipped, the device stays")) { ok = false; g_why += "a pipeline was accepted only as an object that cannot draw (refused compile / derivation); "; }
        if (log_has(logf, lp, "draw: skipped:")) { ok = false; g_why += "draws were skipped; "; }
        runs++;
        if (g_overlap_remapped) { printf("     (fake VidMm remapped %d fixed mapping(s) over a live one, %d of them resource over resource)\n", g_overlap_remapped, g_aliased); g_overlap_remapped = 0; }
        if (ok) printf("PASS %s (%d submission(s) so far)\n", name, g_submits);
        else { fails++; printf("FAIL %s: %s\n", name, g_why.empty() ? "(no reason recorded)" : g_why.c_str()); print_log_refusals(logf, lp); }
        fflush(stdout);
    };
    for (const Scene &s : g_scenes) one(s.name, [&] { LinrtScope lin(s.linrt); return run_scene(s); });     // DISPLAY.md 12.9: AGXUMD_LINRT=2 for the linrt_* scenes
    // INTEGRATION.md 030: the same scenes bound the D3D11On12 way (16-parameter root signature, per-stage CBV / SRV / sampler tables, null descriptors); named <scene>/d11
    g_d11 = true;
    for (const Scene &s : g_scenes) {
        std::string nm = std::string(s.name) + "/d11";
        if (d11_ok(s)) one(nm.c_str(), [&] { LinrtScope lin(s.linrt); return run_scene(s); });
    }
    g_d11x = true;
    for (const Scene &s : g_scenes) {
        std::string nm = std::string(s.name) + "/d11x";
        if (d11x_ok(s)) one(nm.c_str(), [&] { LinrtScope lin(s.linrt); return run_scene(s); });
    }
    g_d11x = false;
    g_d11 = false;
    for (const CsScene &c : g_cs) one(c.name, [&] { return run_cs_scene(c); });
    for (const CsTexScene &c : g_cstex) one(c.name, [&] { return run_cstex_scene(c); });
    for (const DdScene &c : g_dd) one(c.name, [&] { return run_dd_scene(c); });          // INTEGRATION.md 102
    for (const CpScene &c : g_cp) one(c.name, [&] { return run_cp_scene(c); });          // DWMCOPY.md
    std::vector<int> gb_subs;          // submissions of each gpubench scene in its own device (the reference of gb_seq)
    for (const gbg::GbScene &g : gbg::table()) { int s0 = g_submits; one(g.name, [&] { return gbg::run(g); }); gb_subs.push_back(g_submits - s0); }
    // INTEGRATION.md 100: the 16 gpubench scenes in ONE device, every object released at the end of its scene (gpubench --adapter hw: run_scene's ComPtrs).  The 099 hardware run gave all-zero
    // readbacks for six scenes in this order only: a render target mapped at the layout VA over the PARKED pools of a smaller target's layout (VidMm remaps silently), which the next pass of that
    // smaller size then took back from the keep cache with its VA range gone.  Fails when the fake VidMm remaps any fixed mapping over a live allocation, or when a scene's submissions differ from
    // its own-device run.
    one("gb_seq", [&] {
        bool ok = true;
        size_t i = 0;
        g_overlap_remapped = 0;
        for (const gbg::GbScene &g : gbg::table()) {
            int s0 = g_submits;
            if (!gbg::run(g, true)) { g_why += std::string(g.name) + " failed; "; ok = false; }
            if (g_stolen_live) {
                char b[200]; snprintf(b, sizeof b, "%s: %d submission(s) with a live allocation whose range the fake VidMm remapped (a pool under a render target kept for reuse); ", g.name, g_stolen_live);
                g_why += b; ok = false; g_stolen_live = 0;
            }
            if (i < gb_subs.size() && gb_subs[i] && g_submits - s0 != gb_subs[i]) {
                char b[160]; snprintf(b, sizeof b, "%s: %d submissions in the sequence, %d in its own device; ", g.name, g_submits - s0, gb_subs[i]);
                g_why += b; ok = false;
            }
            i++;
        }
        return ok;
    });
    one("video_caps", [&] { return vg::run_caps(); });
    one("video_queues", [&] { return vg::run_queues(); });
    one("video_vp_bgra_scale", [&] { return vg::run_bgra(); });
    one("video_vp_nv12", [&] { return vg::run_nv12(); });
    one("video_caps_runtime", [&] { return vg::run_caps_runtime(); });   // AVD.md "B2 fix": d3d12core's CacheVideoCaps replay (full with AGXUMD_VIDEODECODE=1)
    af.pfnCloseAdapter(g_ad);
    printf("SUMMARY umd_scenes: %d scene(s), %d failed\n", runs, fails);
    return fails ? 1 : 0;
}
