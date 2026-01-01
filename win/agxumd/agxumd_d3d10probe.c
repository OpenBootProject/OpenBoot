// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_d3d10probe.c - OpenAdapter10_2: the D3D10.1 probe adapter of the DX10 UserModeDriverName slot (D3D11-PATH.md "DWM").
 * Why: dwmcore takes DWM's feature-level ceiling from IDXGIAdapter::CheckInterfaceSupport(IID_ID3D10Device1).  dxgi answers it with D3D11CreateDevice(adapter, FL {10_1}, ppDevice NULL), and d3d11.dll never
 * falls back to D3D11On12 below FL 11_0.  With "<>" in the DX10 and DX11 slots the probe fails, DWM asks for FL 10_0 at most, never reaches the D3D11On12 fallback and fails fast (0x889800b0).
 * With agxumd.dll in the DX10 slot d3d11.dll loads this adapter for FL 10_1: OpenAdapter10_2, GetSupportedVersions (D3D10.1 DDI) and the version match are all the probe needs (no device pointer: no
 * device is created).  A real CreateDevice (an application that asks for FL 10_1 only) is refused with DXGI_ERROR_UNSUPPORTED, the answer such an application got before.  The DX11 slot stays "<>", so FL 11_0
 * and up still go to D3D11On12 over OpenAdapter12.  Included by agxumd_win_unity.c (the D3D10 DDI header has non-static objects). */
#include "agxumd_win.h"
#include "agxumd_ddi.h"
#include "agxumd_d3d11.h"

#define AGX_D3D10P_MAGIC 0x50303141u   /* 'A10P' */
#define AGX_HR_DXGI_UNSUPPORTED ((HRESULT)0x887A0004L)

typedef struct agx_d3d10p { uint32_t magic; D3D10DDI_HRTADAPTER rt; } agx_d3d10p;

static agx_d3d10p *agx_d3d10p_of(D3D10DDI_HADAPTER h)
{
    agx_d3d10p *p = (agx_d3d10p *)h.pDrvPrivate;

    return p && p->magic == AGX_D3D10P_MAGIC ? p : NULL;
}

static SIZE_T APIENTRY agx_d3d10p_CalcPrivateDeviceSize(D3D10DDI_HADAPTER h, CONST D3D10DDIARG_CALCPRIVATEDEVICESIZE *a)
{
    (void)h;
    (void)a;
    return 64;
}

static HRESULT APIENTRY agx_d3d10p_CreateDevice(D3D10DDI_HADAPTER h, D3D10DDIARG_CREATEDEVICE *a)
{
    (void)a;
    agx_log("d3d10 probe adapter: CreateDevice (interface 0x%08x) refused with DXGI_ERROR_UNSUPPORTED: this adapter answers dxgi's FL 10_1 probe only; FL 11_0 goes to D3D11On12 (D3D11-PATH DWM)",
            a ? (unsigned)a->Interface : 0u);
    return agx_d3d10p_of(h) ? AGX_HR_DXGI_UNSUPPORTED : E_INVALIDARG;
}

static HRESULT APIENTRY agx_d3d10p_CloseAdapter(D3D10DDI_HADAPTER h)
{
    agx_d3d10p *p = agx_d3d10p_of(h);

    if (!p)
        return E_INVALIDARG;
    p->magic = 0;
    free(p);
    return S_OK;
}

static HRESULT APIENTRY agx_d3d10p_GetSupportedVersions(D3D10DDI_HADAPTER h, UINT32 *puEntries, UINT64 *pVersions)
{
    uint32_t n;

    if (!agx_d3d10p_of(h) || !puEntries)
        return E_INVALIDARG;
    n = *puEntries;
    if (agx_d3d10probe_versions(&n, (uint64_t *)pVersions))
        return E_INVALIDARG;
    *puEntries = n;
    return S_OK;
}

static HRESULT APIENTRY agx_d3d10p_GetCaps(D3D10DDI_HADAPTER h, CONST D3D10_2DDIARG_GETCAPS *a)
{
    if (!agx_d3d10p_of(h) || !a)
        return E_INVALIDARG;
    if (agx_d3d10probe_caps((uint32_t)a->Type, a->pData, a->DataSize))
        return E_INVALIDARG;
    return S_OK;
}

AGX_STATIC_ASSERT(AGX_D3D10_1_DDI_SUPPORTED == D3D10_1_DDI_SUPPORTED, d3d10_1_ddi_version);
AGX_STATIC_ASSERT(AGX_D3D10_CAPS_3DPIPELINESUPPORT == (uint32_t)D3D11DDICAPS_3DPIPELINESUPPORT, d3d10_caps_type);
AGX_STATIC_ASSERT(AGX_D3D10_PROBE_PIPELINE_CAPS == (D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_0) | D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_1)),
                  d3d10_probe_caps);

static HRESULT agx_d3d10p_open(D3D10DDIARG_OPENADAPTER *pArgs)
{
    agx_d3d10p *p;

    if (!pArgs || !pArgs->pAdapterFuncs_2)
        return E_INVALIDARG;
    p = (agx_d3d10p *)calloc(1, sizeof *p);
    if (!p)
        return E_OUTOFMEMORY;
    p->magic = AGX_D3D10P_MAGIC;
    p->rt = pArgs->hRTAdapter;
    pArgs->hAdapter.pDrvPrivate = p;
    pArgs->pAdapterFuncs_2->pfnCalcPrivateDeviceSize = agx_d3d10p_CalcPrivateDeviceSize;
    pArgs->pAdapterFuncs_2->pfnCreateDevice = agx_d3d10p_CreateDevice;
    pArgs->pAdapterFuncs_2->pfnCloseAdapter = agx_d3d10p_CloseAdapter;
    pArgs->pAdapterFuncs_2->pfnGetSupportedVersions = agx_d3d10p_GetSupportedVersions;
    pArgs->pAdapterFuncs_2->pfnGetCaps = agx_d3d10p_GetCaps;
    agx_log("%s", agxumd_build_stamp);
    agx_log("d3d10 probe adapter: OpenAdapter10_2 (interface 0x%08x version 0x%08x): D3D10.1 DDI, FL 10_0 / 10_1 caps, every CreateDevice refused (D3D11-PATH DWM)",
            (unsigned)pArgs->Interface, (unsigned)pArgs->Version);
    return S_OK;
}

/* D3D11-UMD.md U0: the one export of the DX10 and DX11 slots dispatches on the interface the runtime opens the adapter with: major 10 (d3d10 / d3d10_1) = the probe adapter above, unchanged;
 * 11 (d3d11.dll) and anything unknown = the real D3D11 adapter (agxumd_ddi_d3d11.c).  Every open is logged with the interface field: the first host log settles whether d3d11 passes its interface here
 * or only at CreateDevice (CreateDevice refuses a D3D10 interface either way). */
__declspec(dllexport) HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *pArgs)
{
    char why[512];

    if (!pArgs || !pArgs->pAdapterFuncs_2)
        return E_INVALIDARG;
    agx_log("%s", agxumd_build_stamp);
    /* S1-W1 (hwtry): the installed forwarder marks the process (AGXUMD_DEVLANE_FWD) after its first forward and then treats every later OpenAdapter10_2 of the process as "twice": the Wine tests open the
     * adapter once to enumerate and again for the device under test, so the device ran on the INSTALLED UMD while only the enumeration ran the dev UMD (every hwtry verdict so far).  A dev UMD that is
     * entered clears the marker, so the next open is forwarded again.  The installed build never sets the marker without a forward, so this is a no-op there */
    SetEnvironmentVariableA("AGXUMD_DEVLANE_FWD", NULL);
    if (agxumd_exe_refused(why, sizeof why)) {
        agx_log("OpenAdapter10_2 refused: %s", why);
        return E_FAIL;
    }
#ifdef AGX_UMD_DEVLANE
    {
        HRESULT fwd;

        if (agxumd_devlane_forward("OpenAdapter10_2", pArgs, &fwd))
            return fwd;
    }
#endif
    agxumd_gg_init();
    agx_log("OpenAdapter10_2: interface 0x%08x version 0x%08x -> %s adapter", (unsigned)pArgs->Interface, (unsigned)pArgs->Version,
            agx_d3d11_adapter_kind(pArgs->Interface) == AGX_D3D11_KIND_D3D10 ? "the D3D10.1 probe" : "the native D3D11");
    if (agx_d3d11_adapter_kind(pArgs->Interface) == AGX_D3D11_KIND_D3D11)
        return agx_d3d11_open_adapter(pArgs);
    return agx_d3d10p_open(pArgs);
}
