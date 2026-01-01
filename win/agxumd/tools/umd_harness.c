// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* umd_harness.c - drives agxumd.dll the way the D3D12 runtime does at adapter / device / resource creation, against FAKE kernel callbacks, on any Windows box (x64 build of the DLL).
 * It is NOT a replacement for the real runtime: it checks that the entry points exist, answer validly, fill their tables, and that the allocation private data and the fixed-VA mapping that
 * the DLL hands the callbacks have the format agx_submit_abi.h defines.  Usage: umd_harness.exe path\to\agxumd.dll     (exit 0 = all checks passed) */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <d3d12umddi.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "agx_submit_abi.h"
#include "agx_m2.h"

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); g_fail++; } } while (0)

/* ---------------- fake runtime ---------------- */
static UINT64 g_pfence;
#define MAXA 32
static struct { D3DKMT_HANDLE h; void *mem; UINT64 size; agx_alloc_priv priv; int live; } g_al[MAXA];
static int g_nal, g_nfixed, g_bad_priv, g_bad_base, g_kmd_refused, g_low_unaliased, g_alias_maps;
static UINT64 g_next_va = 0x100000000ull;
static UINT64 g_last_fixed_base;
static UINT64 g_map_base[MAXA], g_map_size[MAXA];          /* the fixed mappings in order: base and the allocation's size (overlap report of the depth plane) */
static int g_nmap, g_seterr, g_listerr;

static HRESULT APIENTRY cb_createpagingqueue(HANDLE h, D3DDDICB_CREATEPAGINGQUEUE *a)
{
    (void)h;
    a->hPagingQueue = 0x51; a->hSyncObject = 0x52; a->FenceValueCPUVirtualAddress = &g_pfence;
    return S_OK;
}
static HRESULT APIENTRY cb_destroypagingqueue(HANDLE h, const D3DDDI_DESTROYPAGINGQUEUE *a) { (void)h; (void)a; return S_OK; }
static HRESULT APIENTRY cb_allocate(D3D12DDI_HRTDEVICE h, D3D12DDICB_ALLOCATE_0022 *a)
{
    agx_alloc_priv *p = (agx_alloc_priv *)a->pAllocationInfo[0].pPrivateDriverData;
    int i = g_nal++;

    (void)h;
    if (i >= MAXA || a->pAllocationInfo[0].PrivateDriverDataSize != sizeof(agx_alloc_priv)) { g_bad_priv++; return E_FAIL; }
    memcpy(&g_al[i].priv, p, sizeof *p);
    /* the KMD (m1b) reads *(UINT64 *)priv as the size: it must be the same as size_bytes and a positive multiple of 64 KB for the fixed mappings */
    if (*(UINT64 *)p != p->size_bytes || p->size_bytes == 0 || p->magic != AGX_ALLOC_MAGIC || p->version != AGX_PRIV_VERSION || p->mbz != 0) g_bad_priv++;
    { /* the KMD's own checker (core/agx_m2.c, compiled into the harness): what AgxDdiCreateAllocation would answer */
        enum agx_m2_priv_why why;
        if (agx_m2_alloc_priv_check(p, a->pAllocationInfo[0].PrivateDriverDataSize, NULL, &why) != AGX_OK) { g_kmd_refused++; printf("  KMD checker refuses allocation %d: %s\n", i, agx_m2_priv_why_str(why)); }
    }
    g_al[i].h = 0x100 + i; g_al[i].size = p->size_bytes; g_al[i].mem = VirtualAlloc(NULL, (SIZE_T)p->size_bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); g_al[i].live = 1;
    a->pAllocationInfo[0].hAllocation = g_al[i].h;
    return S_OK;
}
static HRESULT APIENTRY cb_deallocate(D3D12DDI_HRTDEVICE h, const D3D12DDICB_DEALLOCATE_0022 *a) { (void)h; for (UINT i = 0; i < MAXA; i++) if (g_al[i].h == a->HandleList[0]) g_al[i].live = 0; return S_OK; }
static HRESULT APIENTRY cb_map(HANDLE h, D3DDDI_MAPGPUVIRTUALADDRESS *m)
{
    (void)h;
    if (m->BaseAddress) {
        g_nfixed++;
        g_last_fixed_base = m->BaseAddress;
        if (g_nmap < MAXA) {
            g_map_base[g_nmap] = m->BaseAddress;
            g_map_size[g_nmap] = 0;
            for (int i = 0; i < MAXA; i++) if (g_al[i].h == m->hAllocation) g_map_size[g_nmap] = g_al[i].size;
            g_nmap++;
        }
        if (m->BaseAddress & 0xFFFF) g_bad_base++;               /* VidMm maps 64 KB pages at 64 KB aligned VAs */
        if (m->BaseAddress < AGX_M2_LOW_LIMIT) g_low_unaliased++;   /* root entry 0: VidMm never maps there (MEMORY-MODEL 4) */
        if (agx_m2_in_alias(m->BaseAddress, 0x10000)) g_alias_maps++;
        m->VirtualAddress = m->BaseAddress;
    } else { m->VirtualAddress = g_next_va; g_next_va += 0x100000; }
    m->PagingFenceValue = 0;
    return S_OK;
}
static HRESULT APIENTRY cb_lock2(HANDLE h, D3DDDICB_LOCK2 *l)
{
    (void)h;
    for (int i = 0; i < MAXA; i++) if (g_al[i].live && g_al[i].h == l->hAllocation) { l->pData = g_al[i].mem; return S_OK; }
    return E_INVALIDARG;
}
static HRESULT APIENTRY cb_unlock2(HANDLE h, const D3DDDICB_UNLOCK2 *u) { (void)h; (void)u; return S_OK; }
static HRESULT APIENTRY cb_makeresident(D3D12DDI_HRTDEVICE h, D3D12DDI_HRTPAGINGQUEUE q, D3DDDI_MAKERESIDENT *m) { (void)h; (void)q; m->PagingFenceValue = 0; return S_OK; }
static HRESULT APIENTRY cb_ctxvirtual(D3D12DDI_HRTCOMMANDQUEUE q, D3DDDICB_CREATECONTEXTVIRTUAL *c)
{
    const agx_ctx_priv *p = (const agx_ctx_priv *)c->pPrivateDriverData;
    (void)q;
    if (!p || c->PrivateDriverDataSize != sizeof *p || p->magic != AGX_CTX_MAGIC || p->usc_exec_base != AGX_UMD_USC_EXEC_BASE) g_bad_priv++;
    { enum agx_m2_priv_why why; if (agx_m2_ctx_priv_check(p, c->PrivateDriverDataSize, NULL, &why) != AGX_OK) { g_kmd_refused++; printf("  KMD checker refuses the context private data: %s\n", agx_m2_priv_why_str(why)); } }
    c->hContext = (HANDLE)(ULONG_PTR)0x77;
    return S_OK;
}
static HRESULT APIENTRY cb_destroyctx(D3D12DDI_HRTCOMMANDQUEUE q, const D3DDDICB_DESTROYCONTEXT *d) { (void)q; (void)d; return S_OK; }
static VOID APIENTRY cb_seterror(D3D10DDI_HRTDEVICE h, HRESULT hr) { (void)h; g_seterr++; printf("  runtime: SetError 0x%08lx\n", (unsigned long)hr); }
static VOID APIENTRY cb_setlisterror(D3D12DDI_HRTCOMMANDLIST h, HRESULT hr) { (void)h; g_listerr++; printf("  runtime: SetCommandListError 0x%08lx\n", (unsigned long)hr); }
static VOID APIENTRY cb_setlisttable(D3D12DDI_HRTCOMMANDLIST h, D3D12DDI_HRTTABLE t) { (void)h; (void)t; }

static int nulls(const void *tbl, size_t bytes, const char *name)
{
    const void *const *p = (const void *const *)tbl;
    size_t n = bytes / sizeof(void *), z = 0;
    for (size_t i = 0; i < n; i++) if (!p[i]) z++;
    printf("  table %-14s %4zu entries, %zu NULL\n", name, n, z);
    return (int)z;
}

typedef HRESULT (APIENTRY *PFN_OPEN)(D3D12DDIARG_OPENADAPTER *);

static unsigned char *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *b;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = (unsigned char *)malloc((size_t)n + 4);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}


/* Depth resources (agx-depth, AGXHARNESS_DEPTH=1): the committed D32_FLOAT depth-stencil resource of the colour target's size.  Checks, independently of the DLL: the allocation = the size rule of a 4-byte plane,
 * the private data (compressed, ABI id AGX_FMT_D32_FLOAT, the fixed VA the layout gives = next_va(colour VA, colour allocation)), the KMD checker (counted by the allocation callback), the tag pre-fill, the
 * DSV descriptor; and the refusals: every other depth format, MSAA, arrays, mips -> DXGI_ERROR_UNSUPPORTED with nothing allocated. */
static void depth_checks(D3D12DDI_DEVICE_FUNCS_CORE_0052 *dt, D3D12DDI_HDEVICE hdev, UINT tw, UINT th, UINT64 want_data, UINT64 want_tag, UINT64 want_alloc)
{
    D3D12DDIARG_CREATEHEAP_0001 hd;
    D3D12DDIARG_CREATERESOURCE_0003 zd;
    D3D12DDI_HEAP_AND_RESOURCE_SIZES sz;
    D3D12DDI_HHEAP hh; D3D12DDI_HRESOURCE hres; D3D12DDI_HRTRESOURCE hrt = { (void *)0x98 };
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 ps; D3D12DDI_CLEAR_VALUES cv;
    D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 info;
    UINT64 dva = (0x10000080000ull + want_alloc + 0x4000 + 0x7fff) & ~(UINT64)0x7fff;          /* py layout.next_va after the colour target ... */
    UINT64 dpg = (0x10000080000ull + want_alloc + 0xffff) & ~(UINT64)0xffff;                    /* ... and the 64 KB page rule (the colour mapping is widened to whole pages): the later of the two */
    int before = g_nal, nbefore = g_nmap, err0 = g_seterr;
    HRESULT hr;

    if (dpg > dva) dva = dpg;
    memset(&hd, 0, sizeof hd); memset(&zd, 0, sizeof zd); memset(&ps, 0, sizeof ps); memset(&cv, 0, sizeof cv);
    zd.ResourceType = D3D12DDI_RT_TEXTURE2D; zd.Width = tw; zd.Height = th; zd.DepthOrArraySize = 1; zd.MipLevels = 1; zd.Format = DXGI_FORMAT_D32_FLOAT; zd.SampleDesc.Count = 1;
    zd.Layout = D3D12DDI_TL_UNDEFINED; zd.Flags = D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL; zd.InitialResourceState = D3D12DDI_RESOURCE_STATE_DEPTH_WRITE;
    sz = dt->pfnCalcPrivateHeapAndResourceSizes(hdev, &hd, &zd, ps);
    hh.pDrvPrivate = calloc(1, sz.Heap); hres.pDrvPrivate = calloc(1, sz.Resource);
    dt->pfnCheckResourceAllocationInfo(hdev, &zd, (D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS)0, 1, 1, &info);
    CHECK(info.ResourceDataSize == (want_alloc + 0xffff) / 0x10000 * 0x10000 || info.ResourceDataSize == want_alloc);
    printf("ok   CheckResourceAllocationInfo depth D32_FLOAT %ux%u: ResourceDataSize 0x%llx (rule allocation 0x%llx), layout va 0x%llx\n", tw, th, (unsigned long long)info.ResourceDataSize, (unsigned long long)want_alloc, (unsigned long long)dva);
    hd.ByteSize = info.ResourceDataSize; hd.Alignment = 0x10000; hd.MemoryPool = D3D12DDI_MEMORY_POOL_L0; hd.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE; hd.CreationNodeMask = hd.VisibleNodeMask = 1;
    hr = dt->pfnCreateHeapAndResource(hdev, &hd, hh, hrt, &zd, &cv, ps, hres);
    CHECK(hr == S_OK);
    CHECK(g_nal == before + 1 && g_nmap == nbefore + 1);
    if (hr == S_OK && g_nal == before + 1) {
        const agx_alloc_priv *p = &g_al[g_nal - 1].priv;
        const unsigned char *mem = (const unsigned char *)g_al[g_nal - 1].mem + (dva - (dva & ~(UINT64)0xffff));     /* the plane starts map_off bytes into the 64 KB-widened mapping */

        printf("ok   CreateHeapAndResource depth: kind %u layout %u format %u fixed_va 0x%llx flags 0x%x size 0x%llx; map BaseAddress 0x%llx\n", p->kind, p->layout, p->format, (unsigned long long)p->fixed_va, p->flags,
               (unsigned long long)p->size_bytes, (unsigned long long)g_last_fixed_base);
        CHECK(p->kind == AGX_ALLOC_KIND_TARGET && p->layout == AGX_LAYOUT_COMPRESSED && p->format == AGX_FMT_D32_FLOAT && p->pitch_bytes == 0);
        CHECK((p->flags & AGX_ALLOC_FLAG_FIXED_VA) != 0 && p->fixed_va == (dva & ~(UINT64)0xffff) && g_last_fixed_base == (dva & ~(UINT64)0xffff));
        CHECK(p->width == tw && p->height == th && p->size_bytes >= want_data + want_tag);
        CHECK(mem[want_data] == 0x7f && mem[want_data + want_tag - 1] == 0x7f && mem[0] == 0);                   /* the pre-fill of a 4-byte plane: raw tag 0x7f, data zero */
        /* do the two mappings (colour, depth) share a 64 KB page?  The widening of fixed mappings to whole pages overlaps whenever the colour allocation is not a multiple of 64 KB (256x256: 0x44000) */
        for (int i = 0; i + 1 < g_nmap; i++)
            if (g_map_base[i] && g_map_base[g_nmap - 1] < g_map_base[i] + g_map_size[i] && g_map_base[i] < g_map_base[g_nmap - 1] + g_map_size[g_nmap - 1]) {
                printf("NOTE the mapping of the depth plane [0x%llx, +0x%llx) overlaps the mapping at 0x%llx (+0x%llx): colour allocation 0x%llx is not a multiple of 64 KB; VidMm would refuse the second mapping (known limit, M2-PREP Depth 18.6)\n",
                       (unsigned long long)g_map_base[g_nmap - 1], (unsigned long long)g_map_size[g_nmap - 1], (unsigned long long)g_map_base[i], (unsigned long long)g_map_size[i], (unsigned long long)want_alloc);
                CHECK(want_alloc % 0x10000 != 0);              /* an overlap is only allowed where the colour allocation is not 64 KB aligned */
            }
        {   /* the DSV: a descriptor that names the resource */
            D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW dv;
            static unsigned char dbuf[512];
            unsigned char *d128 = (unsigned char *)(((ULONG_PTR)dbuf + 127) & ~(ULONG_PTR)127);
            D3D12DDI_CPU_DESCRIPTOR_HANDLE dst;
            unsigned int magic = 0;
            int e1 = g_seterr;

            memset(&dv, 0, sizeof dv);
            dv.hDrvResource = hres; dv.Format = DXGI_FORMAT_D32_FLOAT; dv.ResourceDimension = D3D12DDI_RD_TEXTURE2D;
            dst.ptr = (SIZE_T)d128;
            dt->pfnCreateDepthStencilView(hdev, &dv, dst);
            memcpy(&magic, d128, 4);
            CHECK(magic != 0 && g_seterr == e1);
            printf("ok   CreateDepthStencilView D32_FLOAT: descriptor magic 0x%08x\n", magic);
            memset(d128, 0, 128);
            dv.Format = DXGI_FORMAT_D16_UNORM;                  /* a view in another format: refused, logged, device error */
            dt->pfnCreateDepthStencilView(hdev, &dv, dst);
            CHECK(g_seterr == e1 + 1);
        }
        dt->pfnDestroyHeapAndResource(hdev, hh, hres);
    }
    {   /* what is not built: no allocation, DXGI_ERROR_UNSUPPORTED, the reason in the log */
        static const struct { DXGI_FORMAT f; UINT samples, mips, arr; const char *what; } bad[] = {
            { DXGI_FORMAT_D16_UNORM, 1, 1, 1, "D16_UNORM" }, { DXGI_FORMAT_D24_UNORM_S8_UINT, 1, 1, 1, "D24_UNORM_S8_UINT" }, { DXGI_FORMAT_D32_FLOAT_S8X24_UINT, 1, 1, 1, "D32_FLOAT_S8X24_UINT" },
            { DXGI_FORMAT_R32_TYPELESS, 1, 1, 1, "R32_TYPELESS" }, { DXGI_FORMAT_D32_FLOAT, 4, 1, 1, "D32_FLOAT x4 samples" }, { DXGI_FORMAT_D32_FLOAT, 1, 3, 1, "D32_FLOAT 3 mips" }, { DXGI_FORMAT_D32_FLOAT, 1, 1, 2, "D32_FLOAT array of 2" },
        };
        for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
            D3D12DDIARG_CREATERESOURCE_0003 b = zd;
            D3D12DDI_HHEAP bh; D3D12DDI_HRESOURCE bres;
            int n0 = g_nal, e1 = g_seterr;

            b.Format = bad[i].f; b.SampleDesc.Count = bad[i].samples; b.MipLevels = (UINT16)bad[i].mips; b.DepthOrArraySize = (UINT16)bad[i].arr;
            hd.ByteSize = 0x10000;
            bh.pDrvPrivate = calloc(1, sz.Heap); bres.pDrvPrivate = calloc(1, sz.Resource);
            hr = dt->pfnCreateHeapAndResource(hdev, &hd, bh, hrt, &b, &cv, ps, bres);
            printf("%s CreateHeapAndResource depth %-22s -> hr 0x%08lx (refused, nothing allocated: %s)\n", hr == DXGI_ERROR_UNSUPPORTED && g_nal == n0 ? "ok  " : "FAIL", bad[i].what, (unsigned long)hr, g_nal == n0 ? "yes" : "NO");
            CHECK(hr == DXGI_ERROR_UNSUPPORTED && g_nal == n0);
            (void)e1;
            free(bh.pDrvPrivate); free(bres.pDrvPrivate);
        }
    }
    free(hh.pDrvPrivate); free(hres.pDrvPrivate);
    (void)err0;
}

/* Shaders and pipelines (runtime compile): argv[2] / argv[3] = the vertex / pixel DXIL containers of the M2 pair, argv[4] = what a pipeline with an unsupported render-target format must do:
 * "ok" (the default shader mode falls back to the program pack) or "invalid" (AGXUMD_SHADER_MODE=compile-only: E_INVALIDARG, nothing registered). */
static void pso_checks(D3D12DDI_DEVICE_FUNCS_CORE_0052 *dt, D3D12DDI_HDEVICE hdev, const char *vsf, const char *psf, const char *bad_expect)
{
    size_t vl = 0, pl = 0;
    unsigned char *vs = slurp(vsf, &vl), *ps = slurp(psf, &pl);
    D3D12DDIARG_CREATE_SHADER_0026 sa;
    D3D12DDI_HSHADER hvs, hps;
    D3D12DDI_HROOTSIGNATURE hrs;
    D3D12DDIARG_CREATE_PIPELINE_STATE_0033 pa;
    D3D12DDI_HPIPELINESTATE hp1, hp2;
    D3D12DDI_HRTPIPELINESTATE hrtp = { (void *)0x77 };
    D3D12DDI_ROOT_PARAMETER_0013 rp[3];
    D3D12DDI_DESCRIPTOR_RANGE_0013 rg[2];
    D3D12DDI_ROOT_SIGNATURE_0013 rsd;
    D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 rsa;
    HRESULT hr;

    CHECK(vs && ps);
    if (!vs || !ps)
        return;
    /* root signature: root CBV b0, a table with SRV t0 + sampler s0, root constants (the last one is unsupported and must only be logged) */
    memset(rp, 0, sizeof rp); memset(rg, 0, sizeof rg); memset(&rsd, 0, sizeof rsd); memset(&rsa, 0, sizeof rsa);
    rp[0].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_CBV; rp[0].Descriptor.ShaderRegister = 0;
    rg[0].RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV; rg[0].NumDescriptors = 1;
    rg[1].RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SAMPLER; rg[1].NumDescriptors = 1;
    rp[1].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable.NumDescriptorRanges = 2; rp[1].DescriptorTable.pDescriptorRanges = rg;
    rp[2].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[2].Constants.Num32BitValues = 4;
    rsd.NumParameters = 3; rsd.pRootParameters = rp;
    rsa.Version = D3D12DDI_ROOT_SIGNATURE_VERSION_1_1; rsa.pRootSignature_1_1 = &rsd;
    hrs.pDrvPrivate = calloc(1, dt->pfnCalcPrivateRootSignatureSize(hdev, &rsa));
    hr = dt->pfnCreateRootSignature(hdev, &rsa, hrs);
    CHECK(hr == S_OK);
    printf("ok   CreateRootSignature (CBV + table t0/s0 + root constants): hr 0x%08lx\n", (unsigned long)hr);
    {   /* generator v2: CreateConstantBufferView writes a descriptor (kind CBV: GPU VA + size) that SetGraphicsRootDescriptorTable / the root CBV path read */
        D3D12DDI_CONSTANT_BUFFER_VIEW_DESC cv;
        D3D12DDI_CPU_DESCRIPTOR_HANDLE dst;
        static unsigned char dbuf[256];
        unsigned char *d128 = (unsigned char *)(((ULONG_PTR)dbuf + 127) & ~(ULONG_PTR)127);
        unsigned int magic = 0;

        memset(&cv, 0, sizeof cv);
        cv.BufferLocation = 0x200001000ull;
        cv.SizeInBytes = 256;
        dst.ptr = (SIZE_T)d128;
        dt->pfnCreateConstantBufferView(hdev, &cv, dst);
        memcpy(&magic, d128, 4);
        CHECK(magic != 0);
        CHECK(*(const unsigned long long *)(d128 + 24) == 0x200001000ull || *(const unsigned long long *)(d128 + 32) == 0x200001000ull);
        printf("ok   CreateConstantBufferView: descriptor magic 0x%08x, VA recorded\n", magic);
    }
    memset(&sa, 0, sizeof sa);
    sa.hRootSignature = hrs;
    sa.pShaderCode = (const UINT *)vs;
    hvs.pDrvPrivate = calloc(1, dt->pfnCalcPrivateShaderSize(hdev, &sa));
    dt->pfnCreateVertexShader(hdev, &sa, hvs);
    sa.pShaderCode = (const UINT *)ps;
    hps.pDrvPrivate = calloc(1, dt->pfnCalcPrivateShaderSize(hdev, &sa));
    dt->pfnCreatePixelShader(hdev, &sa, hps);
    memset(&pa, 0, sizeof pa);
    pa.hVertexShader = hvs; pa.hPixelShader = hps; pa.hRootSignature = hrs;
    pa.SampleMask = 0xffffffffu; pa.PrimitiveTopologyType = D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; pa.NumRenderTargets = 1; pa.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; pa.SampleDesc.Count = 1;
    hp1.pDrvPrivate = calloc(1, dt->pfnCalcPrivatePipelineStateSize(hdev, &pa));
    hr = dt->pfnCreatePipelineState(hdev, &pa, hp1, hrtp);
    CHECK(hr == S_OK);
    printf("ok   CreatePipelineState (VS SV_VertexID + PS, RGBA8, no input layout): hr 0x%08lx\n", (unsigned long)hr);
    if (getenv("AGXHARNESS_DEPTH")) {   /* agx-depth: a pipeline with a depth-stencil state (DepthEnable, LESS, write all) and a D32_FLOAT DSV format compiles and derives in the depth class */
        D3D12DDI_DEPTH_STENCIL_DESC_0025 dsd;
        D3D12DDI_HDEPTHSTENCILSTATE hds;
        D3D12DDI_HPIPELINESTATE hp3;
        D3D12DDIARG_CREATE_PIPELINE_STATE_0033 pz = pa;
        const char *lf = getenv("AGXUMD_LOGFILE");

        memset(&dsd, 0, sizeof dsd);
        dsd.DepthEnable = TRUE; dsd.DepthWriteMask = D3D12DDI_DEPTH_WRITE_MASK_ALL; dsd.DepthFunc = D3D12DDI_COMPARISON_FUNC_LESS;
        hds.pDrvPrivate = calloc(1, dt->pfnCalcPrivateDepthStencilStateSize(hdev, &dsd));
        dt->pfnCreateDepthStencilState(hdev, &dsd, hds);
        pz.hDepthStencilState = hds; pz.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        hp3.pDrvPrivate = calloc(1, dt->pfnCalcPrivatePipelineStateSize(hdev, &pz));
        hr = dt->pfnCreatePipelineState(hdev, &pz, hp3, hrtp);
        CHECK(hr == S_OK);
        printf("ok   CreatePipelineState with depth (DepthEnable LESS write all, DSV D32_FLOAT): hr 0x%08lx\n", (unsigned long)hr);
        if (lf) {
            size_t ll = 0;
            unsigned char *lg = slurp(lf, &ll);

            if (lg) {
                lg[ll] = 0;
                CHECK(strstr((const char *)lg, "derived (depth class)") != NULL || strstr((const char *)lg, "no template pack") != NULL);
                printf("%s the log names the depth class derivation (%s)\n", strstr((const char *)lg, "derived (depth class)") ? "ok  " : "NOTE", lf);
                free(lg);
            }
        }
        dt->pfnDestroyPipelineState(hdev, hp3);
        dt->pfnDestroyDepthStencilState(hdev, hds);
        pz.hDepthStencilState.pDrvPrivate = NULL; pz.DSVFormat = DXGI_FORMAT_D16_UNORM;         /* a depth format that is not built: refused like an unsupported colour format */
        hp3.pDrvPrivate = calloc(1, dt->pfnCalcPrivatePipelineStateSize(hdev, &pz));
        hr = dt->pfnCreatePipelineState(hdev, &pz, hp3, hrtp);
        if (strcmp(bad_expect, "invalid") == 0)
            CHECK(hr == E_INVALIDARG);
        else
            CHECK(hr == S_OK);
        printf("ok   CreatePipelineState with DSV D16_UNORM: hr 0x%08lx (expected %s)\n", (unsigned long)hr, bad_expect);
        if (hr == S_OK)
            dt->pfnDestroyPipelineState(hdev, hp3);
    }
    pa.RTVFormats[0] = DXGI_FORMAT_R32G32_FLOAT;                             /* a format the binding contract does not list: the compile key is refused (RGBA16F is a target format since a development stream) */
    hp2.pDrvPrivate = calloc(1, dt->pfnCalcPrivatePipelineStateSize(hdev, &pa));
    hr = dt->pfnCreatePipelineState(hdev, &pa, hp2, hrtp);
    if (strcmp(bad_expect, "invalid") == 0)
        CHECK(hr == E_INVALIDARG);
    else
        CHECK(hr == S_OK);
    printf("ok   CreatePipelineState with an unsupported target format: hr 0x%08lx (expected %s)\n", (unsigned long)hr, bad_expect);
    if (hr == S_OK)
        dt->pfnDestroyPipelineState(hdev, hp2);
    dt->pfnDestroyPipelineState(hdev, hp1);
    dt->pfnDestroyShader(hdev, hvs);
    dt->pfnDestroyShader(hdev, hps);
    dt->pfnDestroyRootSignature(hdev, hrs);
    free(vs); free(ps);
}

/* Textured pipeline (agx-tex, AGXHARNESS_TEX=1): the objects of d3d12tri --tex through the DDI.  A 4x4 R8G8B8A8_UNORM texture in a default heap and an upload buffer with its pixels; CreateShaderResourceView (accepted) and the
 * refusals (R16G16B16A16_FLOAT, 256x256: logged, device error, nothing crashes); CreateSampler point / linear x wrap / clamp; a root signature with a root CBV, an SRV table and a sampler table; a pipeline with the compiled
 * pair argv[2] / argv[3] (vs_cbuffer + ps_textured; the log must say "derived (textured class)"); CopyTextureRegion buffer -> texture recorded in a command list, closed, and executed on a queue (a list of copies only is
 * executed by the front without a GPU submission: the harness checks the rows landed in the texture's allocation at the resource pitch).  A draw is not executed here (no GPU submit in this harness): the generator side is
 * the host tests (ub_v2_5) and the bridge container. */
static int make_res(D3D12DDI_DEVICE_FUNCS_CORE_0052 *dt, D3D12DDI_HDEVICE hdev, D3D12DDIARG_CREATERESOURCE_0003 *rd, D3D12DDI_CPU_PAGE_PROPERTY cpu, D3D12DDI_HHEAP *hh, D3D12DDI_HRESOURCE *hres, HRESULT *hrout)
{
    D3D12DDIARG_CREATEHEAP_0001 hd;
    D3D12DDI_HEAP_AND_RESOURCE_SIZES sz;
    D3D12DDI_HRTRESOURCE hrt = { (void *)0x97 };
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 ps;
    D3D12DDI_CLEAR_VALUES cv;
    D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 info;
    int n0 = g_nal;

    memset(&hd, 0, sizeof hd); memset(&ps, 0, sizeof ps); memset(&cv, 0, sizeof cv);
    sz = dt->pfnCalcPrivateHeapAndResourceSizes(hdev, &hd, rd, ps);
    hh->pDrvPrivate = calloc(1, sz.Heap); hres->pDrvPrivate = calloc(1, sz.Resource);
    dt->pfnCheckResourceAllocationInfo(hdev, rd, (D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS)0, 1, 1, &info);
    hd.ByteSize = info.ResourceDataSize ? info.ResourceDataSize : 0x10000; hd.Alignment = 0x10000; hd.MemoryPool = D3D12DDI_MEMORY_POOL_L0; hd.CPUPageProperty = cpu; hd.CreationNodeMask = hd.VisibleNodeMask = 1;
    *hrout = dt->pfnCreateHeapAndResource(hdev, &hd, *hh, hrt, rd, &cv, ps, *hres);
    return g_nal - n0;
}

static void tex_checks(D3D12DDI_DEVICE_FUNCS_CORE_0052 *dt, D3D12DDI_COMMAND_LIST_FUNCS_3D_0052 *l3, D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 *q3, D3D12DDI_HDEVICE hdev, const char *vsf, const char *psf)
{
    D3D12DDIARG_CREATERESOURCE_0003 td, ud;
    D3D12DDI_HHEAP th, uh;
    D3D12DDI_HRESOURCE tres, ures;
    HRESULT hr;
    int made, tidx = -1, uidx = -1;
    static unsigned char dbuf[1024];
    unsigned char *d128 = (unsigned char *)(((ULONG_PTR)dbuf + 127) & ~(ULONG_PTR)127);
    D3D12DDI_CPU_DESCRIPTOR_HANDLE dst;
    unsigned int magic = 0;

    /* the texture and the upload buffer */
    memset(&td, 0, sizeof td); memset(&ud, 0, sizeof ud);
    td.ResourceType = D3D12DDI_RT_TEXTURE2D; td.Width = 4; td.Height = 4; td.DepthOrArraySize = 1; td.MipLevels = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Layout = D3D12DDI_TL_UNDEFINED; td.Flags = D3D12DDI_RESOURCE_FLAG_0003_NONE; td.InitialResourceState = D3D12DDI_RESOURCE_STATE_COPY_DEST;
    made = make_res(dt, hdev, &td, D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE, &th, &tres, &hr);
    CHECK(hr == S_OK && made == 1);
    tidx = g_nal - 1;
    printf("ok   CreateHeapAndResource texture 4x4 R8G8B8A8_UNORM (default heap): hr 0x%08lx kind %u layout %u pitch %u size 0x%llx\n", (unsigned long)hr, g_al[tidx].priv.kind, g_al[tidx].priv.layout, g_al[tidx].priv.pitch_bytes,
           (unsigned long long)g_al[tidx].priv.size_bytes);
    ud.ResourceType = D3D12DDI_RT_BUFFER; ud.Width = 4096; ud.Height = 1; ud.DepthOrArraySize = 1; ud.MipLevels = 1; ud.SampleDesc.Count = 1; ud.Layout = D3D12DDI_TL_ROW_MAJOR; ud.InitialResourceState = D3D12DDI_RESOURCE_STATE_COPY_SOURCE;
    made = make_res(dt, hdev, &ud, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, &uh, &ures, &hr);
    CHECK(hr == S_OK && made == 1);
    uidx = g_nal - 1;
    printf("ok   CreateHeapAndResource upload buffer: hr 0x%08lx kind %u flags 0x%x\n", (unsigned long)hr, g_al[uidx].priv.kind, g_al[uidx].priv.flags);
    if (tidx < 0 || uidx < 0 || !g_al[uidx].mem || !g_al[tidx].mem)
        return;

    /* SRV accepted */
    {
        D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 sv;
        int e0 = g_seterr;

        memset(&sv, 0, sizeof sv);
        sv.hDrvResource = tres; sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sv.ResourceDimension = D3D12DDI_RD_TEXTURE2D; sv.Shader4ComponentMapping = 0x1688; sv.Tex2D.MipLevels = 1;
        memset(d128, 0, 128); dst.ptr = (SIZE_T)d128;
        dt->pfnCreateShaderResourceView(hdev, &sv, dst);
        memcpy(&magic, d128, 4);
        CHECK(magic != 0 && g_seterr == e0);
        printf("ok   CreateShaderResourceView 4x4 R8G8B8A8_UNORM: accepted, descriptor magic 0x%08x, no device error\n", magic);
    }
    {   /* a view in another format than the resource's own: refused, device error */
        D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 sv;
        int e0 = g_seterr;

        memset(&sv, 0, sizeof sv);
        sv.hDrvResource = tres; sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; sv.ResourceDimension = D3D12DDI_RD_TEXTURE2D; sv.Shader4ComponentMapping = 0x1688; sv.Tex2D.MipLevels = 1;
        memset(d128, 0, 128); dst.ptr = (SIZE_T)d128;
        dt->pfnCreateShaderResourceView(hdev, &sv, dst);
        memcpy(&magic, d128, 4);
        CHECK(g_seterr == e0 + 1 && magic == 0);
        printf("%s CreateShaderResourceView of the rgba8 texture viewed as R16G16B16A16_FLOAT: refused (device error %d)\n", g_seterr == e0 + 1 ? "ok  " : "FAIL", g_seterr - e0);
    }
    /* SRV refused: a format the texture path does not build, a size above 128 */
    {
        static const struct { DXGI_FORMAT f; UINT w, h; const char *what; } bad[] = { { DXGI_FORMAT_R32G32_FLOAT, 4, 4, "R32G32_FLOAT 4x4" },   /* RGBA16F is a sampled format since a development stream */ { DXGI_FORMAT_R8G8B8A8_UNORM, 256, 256, "R8G8B8A8_UNORM 256x256" } };

        for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
            D3D12DDIARG_CREATERESOURCE_0003 bd = td;
            D3D12DDI_HHEAP bh; D3D12DDI_HRESOURCE bres;
            D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 sv;
            int e0 = g_seterr;

            bd.Format = bad[i].f; bd.Width = bad[i].w; bd.Height = bad[i].h;
            make_res(dt, hdev, &bd, D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE, &bh, &bres, &hr);
            printf("     texture %s created: hr 0x%08lx\n", bad[i].what, (unsigned long)hr);
            if (hr != S_OK) {               /* the resource itself was refused: the SRV cannot name it; the refusal is at creation (counted as the refusal) */
                printf("ok   %s refused already at CreateHeapAndResource\n", bad[i].what);
                continue;
            }
            memset(&sv, 0, sizeof sv);
            sv.hDrvResource = bres; sv.Format = bad[i].f; sv.ResourceDimension = D3D12DDI_RD_TEXTURE2D; sv.Shader4ComponentMapping = 0x1688; sv.Tex2D.MipLevels = 1;
            memset(d128, 0, 128); dst.ptr = (SIZE_T)d128;
            dt->pfnCreateShaderResourceView(hdev, &sv, dst);
            memcpy(&magic, d128, 4);
            CHECK(g_seterr == e0 + 1 && magic == 0);
            printf("%s CreateShaderResourceView %s: refused (device error %d, descriptor left empty)\n", g_seterr == e0 + 1 ? "ok  " : "FAIL", bad[i].what, g_seterr - e0);
            dt->pfnDestroyHeapAndResource(hdev, bh, bres);
        }
    }
    /* samplers: point / linear x wrap / clamp */
    {
        static const struct { D3D12DDI_FILTER f; D3D12DDI_TEXTURE_ADDRESS_MODE a; const char *what; } smp[] = {
            { D3D12DDI_FILTER_MIN_MAG_MIP_POINT, D3D12DDI_TEXTURE_ADDRESS_MODE_CLAMP, "point clamp" }, { D3D12DDI_FILTER_MIN_MAG_MIP_POINT, D3D12DDI_TEXTURE_ADDRESS_MODE_WRAP, "point wrap" },
            { D3D12DDI_FILTER_MIN_MAG_MIP_LINEAR, D3D12DDI_TEXTURE_ADDRESS_MODE_CLAMP, "linear clamp" }, { D3D12DDI_FILTER_MIN_MAG_MIP_LINEAR, D3D12DDI_TEXTURE_ADDRESS_MODE_WRAP, "linear wrap" },
        };

        for (size_t i = 0; i < sizeof smp / sizeof smp[0]; i++) {
            D3D12DDI_SAMPLER_DESC sd;
            D3D12DDIARG_CREATE_SAMPLER sa;
            int e0 = g_seterr;

            memset(&sd, 0, sizeof sd);
            sd.Filter = smp[i].f; sd.AddressU = sd.AddressV = sd.AddressW = smp[i].a; sd.MaxAnisotropy = 1; sd.MaxLOD = 3.4e38f;
            sa.pSamplerDesc = &sd;
            memset(d128, 0, 128); dst.ptr = (SIZE_T)d128;
            dt->pfnCreateSampler(hdev, &sa, dst);
            memcpy(&magic, d128, 4);
            CHECK(magic != 0 && g_seterr == e0);
            printf("ok   CreateSampler %s: descriptor magic 0x%08x\n", smp[i].what, magic);
        }
    }
    /* root signature: root CBV b0, SRV table t0, sampler table s0 (d3d12tri --tex) and the pipeline of the compiled pair */
    {
        size_t vl = 0, pl = 0;
        unsigned char *vs = slurp(vsf, &vl), *ps = slurp(psf, &pl);
        D3D12DDI_ROOT_PARAMETER_0013 rp[3];
        D3D12DDI_DESCRIPTOR_RANGE_0013 rg[2];
        D3D12DDI_ROOT_SIGNATURE_0013 rsd;
        D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 rsa;
        D3D12DDI_HROOTSIGNATURE hrs;
        D3D12DDIARG_CREATE_SHADER_0026 sa;
        D3D12DDI_HSHADER hvs, hps;
        D3D12DDIARG_CREATE_PIPELINE_STATE_0033 pa;
        D3D12DDI_HPIPELINESTATE hp1;
        D3D12DDI_HRTPIPELINESTATE hrtp = { (void *)0x78 };
        D3D12DDIARG_INPUT_ELEMENT_DESC el[3];
        D3D12DDIARG_CREATEELEMENTLAYOUT_0010 ela;
        D3D12DDI_HELEMENTLAYOUT hel;
        const char *lf = getenv("AGXUMD_LOGFILE");

        CHECK(vs && ps);
        if (vs && ps) {
            memset(rp, 0, sizeof rp); memset(rg, 0, sizeof rg); memset(&rsd, 0, sizeof rsd); memset(&rsa, 0, sizeof rsa);
            rp[0].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_CBV; rp[0].Descriptor.ShaderRegister = 0;
            rg[0].RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV; rg[0].NumDescriptors = 1;
            rg[1].RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SAMPLER; rg[1].NumDescriptors = 1;
            rp[1].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable.NumDescriptorRanges = 1; rp[1].DescriptorTable.pDescriptorRanges = &rg[0];
            rp[2].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[2].DescriptorTable.NumDescriptorRanges = 1; rp[2].DescriptorTable.pDescriptorRanges = &rg[1];
            rsd.NumParameters = 3; rsd.pRootParameters = rp;
            rsa.Version = D3D12DDI_ROOT_SIGNATURE_VERSION_1_1; rsa.pRootSignature_1_1 = &rsd;
            hrs.pDrvPrivate = calloc(1, dt->pfnCalcPrivateRootSignatureSize(hdev, &rsa));
            hr = dt->pfnCreateRootSignature(hdev, &rsa, hrs);
            CHECK(hr == S_OK);
            printf("ok   CreateRootSignature (root CBV b0 + SRV table t0 + sampler table s0): hr 0x%08lx\n", (unsigned long)hr);
            memset(&sa, 0, sizeof sa);
            sa.hRootSignature = hrs; sa.pShaderCode = (const UINT *)vs;
            hvs.pDrvPrivate = calloc(1, dt->pfnCalcPrivateShaderSize(hdev, &sa));
            dt->pfnCreateVertexShader(hdev, &sa, hvs);
            sa.pShaderCode = (const UINT *)ps;
            hps.pDrvPrivate = calloc(1, dt->pfnCalcPrivateShaderSize(hdev, &sa));
            dt->pfnCreatePixelShader(hdev, &sa, hps);
            memset(el, 0, sizeof el); memset(&ela, 0, sizeof ela);
            el[0].Format = DXGI_FORMAT_R32G32B32A32_FLOAT; el[0].AlignedByteOffset = 0; el[0].InputRegister = 0;
            el[1].Format = DXGI_FORMAT_R32G32B32A32_FLOAT; el[1].AlignedByteOffset = 16; el[1].InputRegister = 1;
            el[2].Format = DXGI_FORMAT_R32G32_FLOAT; el[2].AlignedByteOffset = 32; el[2].InputRegister = 2;
            ela.pVertexElements = el; ela.NumElements = 3;
            hel.pDrvPrivate = calloc(1, dt->pfnCalcPrivateElementLayoutSize(hdev, &ela));
            dt->pfnCreateElementLayout(hdev, &ela, hel);
            memset(&pa, 0, sizeof pa);
            pa.hVertexShader = hvs; pa.hPixelShader = hps; pa.hRootSignature = hrs; pa.hElementLayout = hel;
            pa.SampleMask = 0xffffffffu; pa.PrimitiveTopologyType = D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; pa.NumRenderTargets = 1; pa.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; pa.SampleDesc.Count = 1;
            hp1.pDrvPrivate = calloc(1, dt->pfnCalcPrivatePipelineStateSize(hdev, &pa));
            hr = dt->pfnCreatePipelineState(hdev, &pa, hp1, hrtp);
            CHECK(hr == S_OK);
            printf("ok   CreatePipelineState (vs_cbuffer + ps_textured, input layout POSITION / COLOR / TEXCOORD, RGBA8): hr 0x%08lx\n", (unsigned long)hr);
            if (lf) {
                size_t ll = 0;
                unsigned char *lg = slurp(lf, &ll);

                if (lg) {
                    lg[ll] = 0;
                    CHECK(strstr((const char *)lg, "derived (textured class)") != NULL || strstr((const char *)lg, "no template pack") != NULL);
                    printf("%s the log names the textured class derivation (%s)\n", strstr((const char *)lg, "derived (textured class)") ? "ok  " : "NOTE", lf);
                    free(lg);
                }
            }
            dt->pfnDestroyPipelineState(hdev, hp1);
            dt->pfnDestroyElementLayout(hdev, hel);
            dt->pfnDestroyShader(hdev, hvs);
            dt->pfnDestroyShader(hdev, hps);
            dt->pfnDestroyRootSignature(hdev, hrs);
        }
        free(vs); free(ps);
    }
    /* CopyTextureRegion buffer -> texture: the 4x4 checkerboard at a 256-byte row pitch, recorded, closed, executed */
    {
        D3D12DDIARG_CREATE_COMMAND_LIST_0040 cla;
        D3D12DDIARG_CREATECOMMANDQUEUE_0050 qa;
        D3D12DDI_HCOMMANDLIST hl;
        D3D12DDI_HRTCOMMANDLIST hrl = { (void *)0x66 };
        D3D12DDI_HCOMMANDQUEUE hq;
        D3D12DDI_HRTCOMMANDQUEUE hrq = { (void *)0x65 };
        D3D12DDIARG_BUFFER_PLACEMENT dp, sp;
        D3D12DDIARG_PLACED_RESOURCE dpr, spr;
        D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT fp;
        unsigned char *um = (unsigned char *)g_al[uidx].mem, *tm = (unsigned char *)g_al[tidx].mem;
        UINT tpitch = g_al[tidx].priv.pitch_bytes;
        int bad = 0, l0 = g_listerr;

        memset(um, 0, 4096);
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 4; x++) {
                unsigned char *p = um + (size_t)y * 256 + (size_t)x * 4;

                if ((x + y) & 1) { p[0] = 0; p[1] = 0; p[2] = 255; p[3] = 255; } else { p[0] = p[1] = p[2] = p[3] = 255; }
            }
        memset(&cla, 0, sizeof cla); memset(&qa, 0, sizeof qa);
        cla.Type = D3D12DDI_COMMAND_LIST_TYPE_DIRECT; cla.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_3D;
        qa.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_3D;
        hl.pDrvPrivate = calloc(1, dt->pfnCalcPrivateCommandListSize(hdev, &cla));
        hr = dt->pfnCreateCommandList(hdev, &cla, hl, hrl);
        CHECK(hr == S_OK);
        printf("ok   CreateCommandList: hr 0x%08lx\n", (unsigned long)hr);
        if (hr == S_OK) {
            memset(&dp, 0, sizeof dp); memset(&sp, 0, sizeof sp); memset(&fp, 0, sizeof fp);
            dp.BaseAddress.UMD.hResource = tres; dp.BaseAddress.UMD.Offset = 0;
            sp.BaseAddress.UMD.hResource = ures; sp.BaseAddress.UMD.Offset = 0;
            dpr.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE; dpr.pLayout = NULL;
            fp.Format = DXGI_FORMAT_R8G8B8A8_UNORM; fp.PhysicalWidth = 4; fp.PhysicalHeight = 4; fp.PhysicalDepth = 1; fp.Pitch = 256; fp.SlicePitch = 1024;
            spr.Layout = D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED; spr.pLayout = &fp;
            l3->pfnCopyTextureRegion(hl, &dp, dpr, 0, 0, 0, &sp, spr, NULL);
            l3->pfnCloseCommandList(hl);
            CHECK(g_listerr == l0);
            printf("%s CopyTextureRegion buffer -> texture recorded and the list closed (list errors %d)\n", g_listerr == l0 ? "ok  " : "FAIL", g_listerr - l0);
            hq.pDrvPrivate = calloc(1, dt->pfnCalcPrivateCommandQueueSize(hdev, &qa));
            hr = dt->pfnCreateCommandQueue(hdev, &qa, hq, hrq);
            CHECK(hr == S_OK);
            printf("ok   CreateCommandQueue: hr 0x%08lx\n", (unsigned long)hr);
            if (hr == S_OK) {
                q3->pfnExecuteCommandLists(hq, 1, &hl);
                for (int y = 0; y < 4; y++)
                    for (int x = 0; x < 4; x++)
                        if (memcmp(tm + (size_t)y * tpitch + (size_t)x * 4, um + (size_t)y * 256 + (size_t)x * 4, 4) != 0)
                            bad++;
                CHECK(bad == 0 && g_listerr == l0);
                printf("%s ExecuteCommandLists of the upload list: %d of 16 texels differ in the texture's allocation (resource pitch %u), list errors %d\n", bad == 0 && g_listerr == l0 ? "ok  " : "FAIL", bad, tpitch, g_listerr - l0);
                dt->pfnDestroyCommandQueue(hdev, hq);
            }
            dt->pfnDestroyCommandList(hdev, hl);
        }
    }
    dt->pfnDestroyHeapAndResource(hdev, th, tres);
    dt->pfnDestroyHeapAndResource(hdev, uh, ures);
}

int main(int argc, char **argv)
{
    HMODULE m = LoadLibraryA(argc > 1 ? argv[1] : "agxumd.dll");
    PFN_OPEN open;
    D3D12DDIARG_OPENADAPTER oa;
    D3D12DDI_ADAPTERFUNCS af;
    D3DDDI_ADAPTERCALLBACKS acb;
    D3D12DDI_HRTADAPTER rta = { (void *)0xA1 };
    UINT32 n = 0;
    UINT64 vers[8];
    HRESULT hr;

    if (!m) { printf("FAIL LoadLibrary: %lu\n", GetLastError()); return 2; }
    open = (PFN_OPEN)GetProcAddress(m, "OpenAdapter12");
    CHECK(open != NULL);
    if (!open) return 1;
    memset(&af, 0, sizeof af); memset(&acb, 0, sizeof acb);
    memset(&oa, 0, sizeof oa);
    oa.hRTAdapter = rta; oa.pAdapterCallbacks = &acb; oa.pAdapterFuncs = &af;
    hr = open(&oa);
    CHECK(hr == S_OK);
    CHECK(af.pfnCalcPrivateDeviceSize && af.pfnCreateDevice && af.pfnCloseAdapter && af.pfnGetSupportedVersions && af.pfnGetCaps && af.pfnGetOptionalDDITables && af.pfnFillDDITable && af.pfnDestroyDevice);
    printf("ok   OpenAdapter12\n");

    /* GetSupportedVersions: size query, then fill */
    hr = af.pfnGetSupportedVersions(oa.hAdapter, &n, NULL);
    CHECK(hr == S_OK && n >= 1 && n <= 8);
    hr = af.pfnGetSupportedVersions(oa.hAdapter, &n, vers);
    CHECK(hr == S_OK);
    printf("ok   GetSupportedVersions: %u entries, first 0x%016llx (D3D12DDI_SUPPORTED_0052 = 0x%016llx)\n", n, (unsigned long long)vers[0], (unsigned long long)D3D12DDI_SUPPORTED_0052);
    CHECK(vers[0] == D3D12DDI_SUPPORTED_0052);

    /* GetCaps: every type the runtime asks at device creation for DDI 0052, with the structure sizes of the header */
    {
        D3D12DDIARG_GETCAPS g;
        char buf[512];
        UINT info[2] = { 0, 0 };
        struct { D3D12DDICAPS_TYPE t; UINT size; VOID *pinfo; const char *name; int must; } caps[] = {
            { D3D12DDICAPS_TYPE_3DPIPELINESUPPORT, sizeof(D3D12DDI_3DPIPELINELEVEL), NULL, "3DPIPELINESUPPORT", 1 },
            { D3D12DDICAPS_TYPE_SHADER, sizeof(D3D12DDI_SHADER_CAPS_0042), NULL, "SHADER", 1 },
            { D3D12DDICAPS_TYPE_D3D12_OPTIONS, sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0052), NULL, "D3D12_OPTIONS", 1 },
            { D3D12DDICAPS_TYPE_ARCHITECTURE_INFO, sizeof(D3D12DDI_ARCHITECTURE_INFO_DATA), NULL, "ARCHITECTURE_INFO", 1 },
            { D3D12DDICAPS_TYPE_MEMORY_ARCHITECTURE, sizeof(D3D12DDI_MEMORY_ARCHITECTURE_CAPS_0041), info, "MEMORY_ARCHITECTURE", 1 },
            { D3D12DDICAPS_TYPE_GPUVA_CAPS, sizeof(D3D12DDI_GPUVA_CAPS_0004), NULL, "GPUVA_CAPS", 1 },
            { D3D12DDICAPS_TYPE_0022_TEXTURE_LAYOUT, sizeof(D3D12DDI_TEXTURE_LAYOUT_CAPS_0026), NULL, "0022_TEXTURE_LAYOUT", 1 },
            { D3D12DDICAPS_TYPE_0022_CPU_PAGE_TABLE_FALSE_POSITIVES, sizeof(D3D12DDI_COMMAND_QUEUE_FLAGS), NULL, "CPU_PAGE_TABLE_FALSE_POSITIVES", 1 },
            { D3D12DDICAPS_TYPE_0023_UMD_BASED_COMMAND_QUEUE_PRIORITY, sizeof(D3D12DDICAPS_UMD_BASED_COMMAND_QUEUE_PRIORITY_DATA_0023), NULL, "UMD_BASED_COMMAND_QUEUE_PRIORITY", 1 },
            { D3D12DDICAPS_TYPE_0030_PROTECTED_RESOURCE_SESSION_SUPPORT, sizeof(D3D12DDI_PROTECTED_RESOURCE_SESSION_SUPPORT_DATA_0030), NULL, "PROTECTED_RESOURCE_SESSION_SUPPORT", 1 },
            { D3D12DDICAPS_TYPE_0033_ADAPTER_COMPUTE_ONLY, 4, NULL, "ADAPTER_COMPUTE_ONLY", 1 },
            { D3D12DDICAPS_TYPE_0050_HARDWARE_SCHEDULING_CAPS, sizeof(D3D12DDICAPS_HARDWARE_SCHEDULING_CAPS_0050), NULL, "HARDWARE_SCHEDULING_CAPS", 1 },
            { D3D12DDICAPS_TYPE_TEXTURE_LAYOUT1, sizeof(D3D12DDI_TEXTURE_LAYOUT_CAPS_0001), NULL, "TEXTURE_LAYOUT1 (deprecated)", 0 },
            { D3D12DDICAPS_TYPE_SWIZZLE_PATTERN, 64, NULL, "SWIZZLE_PATTERN (count 0: not asked)", 0 },
        };
        for (size_t i = 0; i < sizeof caps / sizeof caps[0]; i++) {
            memset(buf, 0, sizeof buf);
            g.Type = caps[i].t; g.pInfo = caps[i].pinfo; g.pData = buf; g.DataSize = caps[i].size;
            hr = af.pfnGetCaps(oa.hAdapter, &g);
            printf("  GetCaps %-40s hr=0x%08lx\n", caps[i].name, (unsigned long)hr);
            if (caps[i].must) CHECK(hr == S_OK);
        }
        {   /* shader models: count then list */
            D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 sm;
            UINT cnt = 0;
            D3D12DDI_SHADER_MODEL models[8];

            memset(&sm, 0, sizeof sm);
            sm.pNumShaderModelsSupported = &cnt;
            g.Type = D3D12DDICAPS_TYPE_0011_SHADER_MODELS; g.pInfo = NULL; g.pData = &sm; g.DataSize = sizeof sm;
            hr = af.pfnGetCaps(oa.hAdapter, &g);
            CHECK(hr == S_OK && cnt >= 1 && cnt <= 8);
            sm.pShaderModelsSupported = models;
            hr = af.pfnGetCaps(oa.hAdapter, &g);
            CHECK(hr == S_OK);
            printf("  GetCaps SHADER_MODELS: %u models, last 0x%08x\n", cnt, cnt ? (unsigned)models[cnt - 1] : 0);
        }
    }

    /* tables */
    {
        static char dev[16384], l3d[16384], q3d[1024], dxgi[1024], ext[256];
        D3D12DDI_HRTTABLE ht = { (void *)0x1 };
        UINT32 ne = 7;

        CHECK(af.pfnGetOptionalDDITables(oa.hAdapter, &ne, NULL) == S_OK && ne == 0);
        CHECK(af.pfnFillDDITable(oa.hAdapter, D3D12DDI_TABLE_TYPE_DEVICE_CORE, dev, sizeof(D3D12DDI_DEVICE_FUNCS_CORE_0052), 0, ht) == S_OK);
        CHECK(af.pfnFillDDITable(oa.hAdapter, D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D, l3d, sizeof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0052), 0, ht) == S_OK);
        CHECK(af.pfnFillDDITable(oa.hAdapter, D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D, l3d, sizeof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0052), 1, ht) == S_OK);
        CHECK(af.pfnFillDDITable(oa.hAdapter, D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D, q3d, sizeof(D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001), 0, ht) == S_OK);
        CHECK(af.pfnFillDDITable(oa.hAdapter, D3D12DDI_TABLE_TYPE_DXGI, dxgi, sizeof(DXGI1_4_DDI_BASE_FUNCTIONS), 0, ht) == S_OK);
        CHECK(af.pfnFillDDITable(oa.hAdapter, D3D12DDI_TABLE_TYPE_0020_EXTENDED_FEATURES, ext, sizeof(D3D12DDI_EXTENDED_FEATURES_FUNCS_0021), 0, ht) == S_OK);
        nulls(dev, sizeof(D3D12DDI_DEVICE_FUNCS_CORE_0052), "DEVICE_CORE");
        nulls(l3d, sizeof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0052), "COMMAND_LIST_3D");
        nulls(q3d, sizeof(D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001), "COMMAND_QUEUE_3D");
        printf("ok   FillDDITable x6\n");

        /* device */
        {
            D3D12DDIARG_CALCPRIVATEDEVICESIZE cs = { D3D12DDI_INTERFACE_VERSION_R5, 0, D3D12DDI_CREATE_DEVICE_FLAG_NONE };
            SIZE_T dsz = af.pfnCalcPrivateDeviceSize(oa.hAdapter, &cs);
            D3DDDI_DEVICECALLBACKS kt;
            D3D12DDI_CORELAYER_DEVICECALLBACKS_0050 um;
            D3D12DDIARG_CREATEDEVICE_0003 cd;
            void *dmem = calloc(1, dsz);
            D3D12DDI_DEVICE_FUNCS_CORE_0052 *dt = (D3D12DDI_DEVICE_FUNCS_CORE_0052 *)dev;
            D3D12DDI_HDEVICE hdev;

            CHECK(dsz > 0 && dmem);
            memset(&kt, 0, sizeof kt); memset(&um, 0, sizeof um); memset(&cd, 0, sizeof cd);
            kt.pfnCreatePagingQueueCb = cb_createpagingqueue; kt.pfnDestroyPagingQueueCb = cb_destroypagingqueue; kt.pfnMapGpuVirtualAddressCb = cb_map; kt.pfnLock2Cb = cb_lock2; kt.pfnUnlock2Cb = cb_unlock2;
            um.pfnSetErrorCb = cb_seterror; um.pfnSetCommandListErrorCb = cb_setlisterror; um.pfnSetCommandListDDITableCb = cb_setlisttable; um.pfnCreateContextVirtualCb = cb_ctxvirtual; um.pfnDestroyContextCb = cb_destroyctx;
            um.pfnMakeResidentCb = cb_makeresident; um.pfnAllocateCb = cb_allocate; um.pfnDeallocateCb = cb_deallocate;
            cd.hRTDevice.handle = (void *)0xD1; cd.Interface = D3D12DDI_INTERFACE_VERSION_R5; cd.Version = 0; cd.pKTCallbacks = &kt; cd.hDrvDevice.pDrvPrivate = dmem; cd.p12UMCallbacks_0050 = &um;
            hr = af.pfnCreateDevice(oa.hAdapter, &cd);
            CHECK(hr == S_OK);
            printf("ok   CreateDevice (hr 0x%08lx), %d allocation(s) made by the driver itself, %d fixed-VA map(s)\n", (unsigned long)hr, g_nal, g_nfixed);
            hdev.pDrvPrivate = dmem;
            if (hr == S_OK) {
                /* committed render target (heap + resource), readback buffer.  Default 64x64 RGBA8; AGXHARNESS_RT=<w>x<h>[:<DXGI format number>] picks another size / one of the six 8-bit formats (agx-rtsize) */
                UINT tw = 64, th = 64, tfmt = DXGI_FORMAT_R8G8B8A8_UNORM, tbpp = 4;
                UINT64 want_data, want_tag, want_alloc;
                D3D12DDIARG_CREATEHEAP_0001 hd;
                D3D12DDIARG_CREATERESOURCE_0003 rd;
                D3D12DDI_HEAP_AND_RESOURCE_SIZES sz;
                D3D12DDI_HHEAP hh; D3D12DDI_HRESOURCE hres; D3D12DDI_HRTRESOURCE hrt = { (void *)0x99 };
                D3D12DDI_HPROTECTEDRESOURCESESSION_0030 ps; D3D12DDI_CLEAR_VALUES cv;
                int before = g_nal;

                {
                    const char *e = getenv("AGXHARNESS_RT");

                    if (e) {
                        unsigned w = 0, h = 0, f = 0;

                        if (sscanf(e, "%ux%u:%u", &w, &h, &f) >= 2 && w && h) { tw = w; th = h; if (f) tfmt = f; }
                        tbpp = tfmt == DXGI_FORMAT_R8_UNORM ? 1 : tfmt == DXGI_FORMAT_R8G8_UNORM ? 2 : 4;
                    }
                    /* the size rule, written out independently of the DLL (agxgen formats.Layout): tiles 64x64 / 128x64 / 128x128 at 4 / 2 / 1 B per pixel (one tile or more), else the next powers of two */
                    {
                        UINT tilew = tbpp == 4 ? 64 : 128, tileh = tbpp == 1 ? 128 : 64, pw = 1, ph = 1, mw = 16, mh = 16;

                        if (tw >= tilew && th >= tileh) want_data = (UINT64)((tw + tilew - 1) / tilew * tilew) * ((th + tileh - 1) / tileh * tileh) * tbpp;
                        else { while (pw < tw) pw <<= 1; while (ph < th) ph <<= 1; want_data = (UINT64)pw * ph * tbpp; }
                        want_data = (want_data + 127) / 128 * 128;
                        while (mw < tw) mw <<= 1;
                        while (mh < th) mh <<= 1;
                        want_tag = ((UINT64)(mw / 16) * (mh / 16) * 8 + 127) / 128 * 128;
                        want_alloc = (want_data + want_tag + 0x3fff) / 0x4000 * 0x4000;
                    }
                }
                memset(&hd, 0, sizeof hd); memset(&rd, 0, sizeof rd); memset(&ps, 0, sizeof ps); memset(&cv, 0, sizeof cv);
                rd.ResourceType = D3D12DDI_RT_TEXTURE2D; rd.Width = tw; rd.Height = th; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = (DXGI_FORMAT)tfmt; rd.SampleDesc.Count = 1;
                rd.Layout = D3D12DDI_TL_UNDEFINED; rd.Flags = D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET; rd.InitialResourceState = D3D12DDI_RESOURCE_STATE_RENDER_TARGET;
                sz = dt->pfnCalcPrivateHeapAndResourceSizes(hdev, &hd, &rd, ps);
                CHECK(sz.Heap && sz.Resource);
                hh.pDrvPrivate = calloc(1, sz.Heap); hres.pDrvPrivate = calloc(1, sz.Resource);
                {   /* the runtime asks the driver for the size (CheckResourceAllocationInfo) and makes the heap that big */
                    D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 info;

                    dt->pfnCheckResourceAllocationInfo(hdev, &rd, (D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS)0, 1, 1, &info);
                    CHECK(info.ResourceDataSize >= want_data + want_tag);
                    hd.ByteSize = info.ResourceDataSize;
                    printf("ok   CheckResourceAllocationInfo %ux%u format %u: ResourceDataSize 0x%llx (data 0x%llx + tag 0x%llx, rule allocation 0x%llx)\n", tw, th, tfmt, (unsigned long long)info.ResourceDataSize,
                           (unsigned long long)want_data, (unsigned long long)want_tag, (unsigned long long)want_alloc);
                    CHECK(info.ResourceDataSize == (want_alloc + 0xffff) / 0x10000 * 0x10000 || info.ResourceDataSize == want_alloc);
                }
                hd.Alignment = 0x10000; hd.MemoryPool = D3D12DDI_MEMORY_POOL_L0; hd.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE; hd.CreationNodeMask = hd.VisibleNodeMask = 1;
                hr = dt->pfnCreateHeapAndResource(hdev, &hd, hh, hrt, &rd, &cv, ps, hres);
                CHECK(hr == S_OK);
                CHECK(g_nal == before + 1);
                CHECK(g_nfixed >= 1 && g_last_fixed_base == 0x10000080000ull);
                printf("ok   CreateHeapAndResource render target: kind %u layout %u fixed_va 0x%llx flags 0x%x size 0x%llx; map BaseAddress 0x%llx\n", g_al[g_nal - 1].priv.kind, g_al[g_nal - 1].priv.layout,
                       (unsigned long long)g_al[g_nal - 1].priv.fixed_va, g_al[g_nal - 1].priv.flags, (unsigned long long)g_al[g_nal - 1].priv.size_bytes, (unsigned long long)g_last_fixed_base);
                CHECK(g_al[g_nal - 1].priv.layout == AGX_LAYOUT_COMPRESSED && g_al[g_nal - 1].priv.kind == AGX_ALLOC_KIND_TARGET);
                CHECK(g_al[g_nal - 1].priv.width == tw && g_al[g_nal - 1].priv.height == th && g_al[g_nal - 1].priv.size_bytes >= want_data + want_tag);
                CHECK(((unsigned char *)g_al[g_nal - 1].mem)[want_data] == (tbpp == 4 ? 0x7f : tbpp == 2 ? 0x3f : 0x1f));       /* tag plane pre-filled raw (0x7f 4 B, 0x3f 2 B, 0x1f 1 B per pixel) */
                CHECK(((unsigned char *)g_al[g_nal - 1].mem)[want_data + want_tag - 1] == (tbpp == 4 ? 0x7f : tbpp == 2 ? 0x3f : 0x1f));
                CHECK(((unsigned char *)g_al[g_nal - 1].mem)[0] == 0);               /* data plane zero */
                {   /* readback buffer */
                    D3D12DDIARG_CREATERESOURCE_0003 bd;
                    D3D12DDI_HHEAP bh; D3D12DDI_HRESOURCE bres;

                    memset(&bd, 0, sizeof bd);
                    bd.ResourceType = D3D12DDI_RT_BUFFER; bd.Width = 16384; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12DDI_TL_ROW_MAJOR; bd.InitialResourceState = D3D12DDI_RESOURCE_STATE_COPY_DEST;
                    hd.ByteSize = 16384; hd.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK;
                    bh.pDrvPrivate = calloc(1, sz.Heap); bres.pDrvPrivate = calloc(1, sz.Resource);
                    hr = dt->pfnCreateHeapAndResource(hdev, &hd, bh, hrt, &bd, &cv, ps, bres);
                    CHECK(hr == S_OK);
                    printf("ok   CreateHeapAndResource readback buffer: kind %u flags 0x%x size 0x%llx\n", g_al[g_nal - 1].priv.kind, g_al[g_nal - 1].priv.flags, (unsigned long long)g_al[g_nal - 1].priv.size_bytes);
                    CHECK(g_al[g_nal - 1].priv.kind == AGX_ALLOC_KIND_BUFFER && (g_al[g_nal - 1].priv.flags & AGX_ALLOC_FLAG_READBACK));
                    dt->pfnDestroyHeapAndResource(hdev, bh, bres);
                }
                dt->pfnDestroyHeapAndResource(hdev, hh, hres);
                if (getenv("AGXHARNESS_DEPTH") && tbpp == 4)
                    depth_checks(dt, hdev, tw, th, want_data, want_tag, want_alloc);
                if (getenv("AGXHARNESS_TEX") && argc >= 4)
                    tex_checks(dt, (D3D12DDI_COMMAND_LIST_FUNCS_3D_0052 *)l3d, (D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 *)q3d, hdev, argv[2], argv[3]);
                if (argc >= 4)
                    pso_checks(dt, hdev, argv[2], argv[3], argc >= 5 ? argv[4] : "ok");
            }
            CHECK(g_bad_priv == 0);
            CHECK(g_bad_base == 0);
            CHECK(g_kmd_refused == 0);                                            /* the KMD's checker accepts every private block the UMD sent so far */
            CHECK(g_low_unaliased == 0);                                          /* no BaseAddress below 32 MiB (the low pools are mapped at submit time by the generator: not exercised by this harness, alias maps are only counted) */
            af.pfnDestroyDevice(hdev);
        }
    }
    af.pfnCloseAdapter(oa.hAdapter);
    printf("%s umd_harness: %d failure(s); bad private data %d, unaligned fixed bases %d, KMD checker refusals %d, unaliased low maps %d, alias maps %d\n", g_fail ? "FAIL" : "PASS", g_fail, g_bad_priv, g_bad_base, g_kmd_refused, g_low_unaliased, g_alias_maps);
    return g_fail ? 1 : 0;
}
