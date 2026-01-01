// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_ddi_d3d11.c - the native D3D11 + DXGI DDI of agxumd (D3D11-UMD.md, phase U0: skeleton).  The D3D10DDI / DXGI DDI types are mapped onto the portable device (agxumd_d3d11dev.c); every table
 * entry that has no implementation is a generated stub (agxumd_ddi11_gen.c) that logs "d3d11.<name>" once and sets a device error.  Included by agxumd_win_unity.c (the DDI headers have non-static objects).
 * The DDI-level behaviour is UNPROVEN on hardware; the host test drives the portable half only. */
#include <stdlib.h>
#include <string.h>
#include "agxumd_skip.h"
#include "agxumd_ledger.h"
#include "agxumd_gg.h"
#include "agxumd_ddi11.h"
#include "agxumd_ddi11_gen.h"
#include "agxumd_d3d11dev.h"
#include "agxumd_d11ctx.h"
#include "agxumd_d11dxgi.h"
#include "agxumd_kmt_win.h"
#include "agxumd_d11res.h"
#include "agxumd_d11state.h"
#include "agxumd_vdec11.h"
#include "agxumd_gg.h"

#define AGX_D3D11_ADAPTER_MAGIC 0x41443131u   /* 'AD11' */
#define AGX_D3D11_DEVICE_MAGIC  0x44563131u   /* 'DV11' */
#define AGX_DXGI_DDI_ERR_WASSTILLDRAWING ((HRESULT)0x887B0001L)
#define AGX_HR_DXGI_UNSUPPORTED ((HRESULT)0x887A0004L)

AGX_STATIC_ASSERT(AGX_D3D11_DDI_2_7 == D3DWDDM2_7_DDI_SUPPORTED, ddi11_2_7);
AGX_STATIC_ASSERT(AGX_D3D11_DDI_2_6 == D3DWDDM2_6_DDI_SUPPORTED, ddi11_2_6);
AGX_STATIC_ASSERT(AGX_D3D11_DDI_2_0 == D3DWDDM2_0_DDI_SUPPORTED, ddi11_2_0);
AGX_STATIC_ASSERT(AGX_D3D11_IFACE_2_7 == D3DWDDM2_7_DDI_INTERFACE_VERSION && AGX_D3D11_IFACE_2_6 == D3DWDDM2_6_DDI_INTERFACE_VERSION && AGX_D3D11_IFACE_2_0 == D3DWDDM2_0_DDI_INTERFACE_VERSION, ddi11_iface);
AGX_STATIC_ASSERT(AGX_D3D11_CAPS_3DPIPELINE == (uint32_t)D3D11DDICAPS_3DPIPELINESUPPORT && AGX_D3D11_CAPS_THREADING == (uint32_t)D3D11DDICAPS_THREADING && AGX_D3D11_CAPS_SHADER == (uint32_t)D3D11DDICAPS_SHADER &&
                  AGX_D3D11_CAPS_OPTIONS == (uint32_t)D3D11_1DDICAPS_D3D11_OPTIONS && AGX_D3D11_CAPS_ARCHITECTURE_INFO == (uint32_t)D3D11_1DDICAPS_ARCHITECTURE_INFO &&
                  AGX_D3D11_CAPS_MIN_PRECISION == (uint32_t)D3D11_1DDICAPS_SHADER_MIN_PRECISION_SUPPORT && AGX_D3D11_CAPS_OPTIONS1 == (uint32_t)D3DWDDM1_3DDICAPS_D3D11_OPTIONS1 &&
                  AGX_D3D11_CAPS_MEMORY_ARCHITECTURE == (uint32_t)D3DWDDM2_0DDICAPS_MEMORY_ARCHITECTURE, ddi11_caps_types);
AGX_STATIC_ASSERT(AGX_D3D11_PIPELINE_CAPS == (D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_0) | D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_1) |
                  D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_11_0)), ddi11_pipeline_caps);
AGX_STATIC_ASSERT(AGX_D3D11_SHADER_CAPS == D3D11DDICAPS_SHADER_COMPUTE_PLUS_RAW_AND_STRUCTURED_BUFFERS_IN_SHADER_4_X && AGX_D3D11_CAPS_GPUVA == (uint32_t)D3DWDDM2_0DDICAPS_GPUVA_CAPS &&
                  sizeof(D3D11DDI_SHADER_CAPS) == 4 && sizeof(D3DWDDM2_0DDI_GPUVA_CAPS_DATA) == 4, ddi11_shader_gpuva);
AGX_STATIC_ASSERT(sizeof(D3D11DDI_THREADING_CAPS) == 4 && sizeof(D3D11_1DDI_D3D11_OPTIONS_DATA) == 8 && sizeof(D3D11_1DDI_ARCHITECTURE_INFO_DATA) == 4 && sizeof(D3D11_DDI_SHADER_MIN_PRECISION_SUPPORT_DATA) == 8 &&
                  sizeof(D3DWDDM2_0DDI_MEMORY_ARCHITECTURE_CAPS) == 8 && sizeof(D3DWDDM1_3DDI_D3D11_OPTIONS_DATA1) == 4, ddi11_caps_sizes);
AGX_STATIC_ASSERT(AGX_D3D11_Q_EVENT == (uint32_t)D3D10DDI_QUERY_EVENT && AGX_D3D11_Q_OCCLUSION == (uint32_t)D3D10DDI_QUERY_OCCLUSION && AGX_D3D11_Q_TIMESTAMP == (uint32_t)D3D10DDI_QUERY_TIMESTAMP &&
                  AGX_D3D11_Q_TIMESTAMPDISJOINT == (uint32_t)D3D10DDI_QUERY_TIMESTAMPDISJOINT && AGX_D3D11_Q_OCCLUSIONPREDICATE == (uint32_t)D3D10DDI_QUERY_OCCLUSIONPREDICATE, ddi11_query_types);

typedef struct agx_d3d11_wadapter {
    uint32_t magic;
    D3D10DDI_HRTADAPTER rt;
    uint32_t interface_field, version;
} agx_d3d11_wadapter;

typedef struct agx_d3d11_wdev {
    uint32_t magic;
    agx_d3d11_dev *dev;
    agx_front *front;
    D3D10DDI_HRTCORELAYER hRTCoreLayer;
    PFND3D10DDI_SETERROR_CB seterr;
    agx_d11_dev d11;                  /* the identity state (N1); T2 fills the fields the context needs at CreateDevice */
    agx_d11_ctx ctx;                  /* the immediate context: tracker, open list, flush (N2) */
    DXGI_DDI_BASE_CALLBACKS *dxgi_cb;              /* pDXGIBaseCallbacks (pfnPresentCb) */
    CONST D3DDDI_DEVICECALLBACKS *kt;              /* pKTCallbacks (pfnSetDisplayModeCb) */
    HANDLE rt_device;                              /* hRTDevice.handle, the first argument of every callback above */
    agx_vd11_reg vreg;                             /* AVDDDI: the decoders of this device (agx_d11_dev.dec_u) */
    int vd_node;                                   /* AVDDDI: 0 = not probed, 1 = AVDDEC on and the KMD accepts a node-1 context, 2 = off / no node */
} agx_d3d11_wdev;

/* the immediate context of the device for T3's glue (agxumd_ddi_d3d11_draw.c); NULL for an unknown handle */
agx_d11_ctx *agx_d3d11_ctx_of(D3D10DDI_HDEVICE h);

static agx_d3d11_wdev *agx_d3d11_wdev_of(D3D10DDI_HDEVICE h)
{
    agx_d3d11_wdev *w = (agx_d3d11_wdev *)h.pDrvPrivate;

    return (w && w->magic == AGX_D3D11_DEVICE_MAGIC) ? w : NULL;
}

agx_d11_ctx *agx_d3d11_ctx_of(D3D10DDI_HDEVICE h)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(h);

    return w ? &w->ctx : NULL;
}

static void agx_d3d11_seterr_trampoline(void *user, int32_t hr)
{
    agx_d3d11_wdev *w = (agx_d3d11_wdev *)user;

    agx_skip_emit();                                       /* TOOLSKIP: the ledger as it stands at a device error (a test that crashes next keeps it) */
    if (w && w->seterr)
        w->seterr(w->hRTCoreLayer, (HRESULT)hr);
}

void agx_d3d11_stub_hit(D3D10DDI_HDEVICE h, const char *name, int *once, int set_error)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(h);
    char nm[48];
    size_t k = 0;

    for (; name && name[k] && name[k] != ' ' && k + 1 < sizeof nm; k++)       /* TOOLSKIP: the entry point only, without the explanation that follows it */
        nm[k] = name[k];
    nm[k] = 0;
    agx_skip_note_why(AGX_SK_STUB_HIT, nm);
    if (w) {
        agx_d3d11_dev_unimpl(w->dev, name, once, set_error);
        return;
    }
    agx_d3d11_stub_hit_nodev(name, once);
}

void agx_d3d11_stub_hit_nodev(const char *name, int *once)
{
    if (once && !*once) {
        *once = 1;
        agx_log("%s: not implemented (d3d11 native U0)", name);
    }
}

/* ---------------- adapter ---------------- */

static agx_d3d11_wadapter *agx_d3d11_adapter_of(D3D10DDI_HADAPTER h)
{
    agx_d3d11_wadapter *a = (agx_d3d11_wadapter *)h.pDrvPrivate;

    return (a && a->magic == AGX_D3D11_ADAPTER_MAGIC) ? a : NULL;
}

static SIZE_T APIENTRY agx_d3d11_CalcPrivateDeviceSize(D3D10DDI_HADAPTER h, CONST D3D10DDIARG_CALCPRIVATEDEVICESIZE *a)
{
    (void)h;
    agx_log("d3d11 native: CalcPrivateDeviceSize interface 0x%08x -> %u", a ? (unsigned)a->Interface : 0u, (unsigned)sizeof(agx_d3d11_wdev));
    return sizeof(agx_d3d11_wdev);
}

static HRESULT APIENTRY agx_d3d11_CloseAdapter(D3D10DDI_HADAPTER h)
{
    agx_d3d11_wadapter *a = agx_d3d11_adapter_of(h);

    if (!a)
        return E_INVALIDARG;
    a->magic = 0;
    free(a);
    agx_log("d3d11 native: CloseAdapter");
    agx_log_flush();
    return S_OK;
}

static HRESULT APIENTRY agx_d3d11_GetSupportedVersions(D3D10DDI_HADAPTER h, UINT32 *puEntries, UINT64 *pVersions)
{
    uint32_t n;
    int rc;

    if (!agx_d3d11_adapter_of(h) || !puEntries) {
        agx_log("d3d11 native: GetSupportedVersions: bad adapter or NULL count (E_INVALIDARG)");
        return E_INVALIDARG;
    }
    n = *puEntries;
    rc = agx_d3d11_versions(&n, (uint64_t *)pVersions);
    agx_log("d3d11 native: GetSupportedVersions room %u list %s -> %u entries%s", (unsigned)*puEntries, pVersions ? "given" : "NULL", (unsigned)n,
            rc ? " (room too small: ERROR_INSUFFICIENT_BUFFER)" : "");
    if (rc)
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    *puEntries = n;
    return S_OK;
}

static HRESULT APIENTRY agx_d3d11_GetCaps(D3D10DDI_HADAPTER h, CONST D3D10_2DDIARG_GETCAPS *a)
{
    int known = 0, rc;
    static unsigned logged;

    if (!agx_d3d11_adapter_of(h) || !a)
        return E_INVALIDARG;
    rc = agx_d3d11_caps((uint32_t)a->Type, a->pData, a->DataSize, &known);
    if (logged++ < 128)
        agx_log("d3d11 native: GetCaps type %u size %u: %s, word0 0x%08x", (unsigned)a->Type, (unsigned)a->DataSize, rc ? "refused (data too small)" : known ? "answered" : "not listed: zero-filled",
                (!rc && a->pData && a->DataSize >= 4) ? (unsigned)*(const UINT *)a->pData : 0u);
    return rc ? E_INVALIDARG : S_OK;
}

static int agx_vid11_retrieve(UINT32 id, SIZE_T psize, void *params, HRESULT *hr);          /* agxumd_ddi_video11.c (unity TU, included after this file) */
static int agx_vid11_node_ready(agx_d3d11_wdev *w);                                      /* AVDDDI: AGX_GG_AVDDEC and a node-1 context (agxumd_ddi_video11.c) */
static HRESULT APIENTRY agx_d3d11_RetrieveSubObject(D3D10DDI_HDEVICE h, UINT32 SubDeviceID, SIZE_T ParamSize, void *pParams, SIZE_T OutputParamSize, void *pOut)
{
    static int once;
    HRESULT vhr = E_NOTIMPL;

    (void)OutputParamSize; (void)pOut;
    if (agx_vid11_retrieve(SubDeviceID, ParamSize, pParams, &vhr))        /* VIDEO11 (VIDEO.md): the video function table of the runtime */
        return vhr;
    agx_d3d11_stub_hit(h, "d3d11.RetrieveSubObject(video, D3D11-UMD.md 2.3)", &once, 0);
    return E_NOTIMPL;
}

static HRESULT APIENTRY agx_d3d11_CreateDevice(D3D10DDI_HADAPTER h, D3D10DDIARG_CREATEDEVICE *a)
{
    agx_d3d11_wadapter *ad = agx_d3d11_adapter_of(h);
    agx_d3d11_wdev *w;
    agx_kmt_win_args ka;
    agx_d3d11_dev_config cfg;
    agx_kmt *kmt;

    agx_log("d3d11 native: CreateDevice entry (adapter %s, args %p, hDrvDevice %p)", ad ? "ok" : "BAD", (void *)a, a ? a->hDrvDevice.pDrvPrivate : NULL);
    if (!ad || !a || !a->hDrvDevice.pDrvPrivate)
        return E_INVALIDARG;
    agx_log("d3d11 native: CreateDevice interface 0x%08x version 0x%08x flags 0x%08x (adapter opened with interface 0x%08x)", (unsigned)a->Interface, (unsigned)a->Version, (unsigned)a->Flags,
            (unsigned)ad->interface_field);
    if ((a->Interface >> 16) != 11u) {
        agx_skip_note(AGX_SK_DEVICE_UNSUPPORTED);
        agx_log("d3d11 native: CreateDevice refused: interface 0x%08x is not a D3D11 interface (a D3D10 device is not offered)", (unsigned)a->Interface);
        return AGX_HR_DXGI_UNSUPPORTED;
    }
    if (a->Interface != D3DWDDM2_7_DDI_INTERFACE_VERSION && a->Interface != D3DWDDM2_6_DDI_INTERFACE_VERSION) {
        agx_log("d3d11 native: CreateDevice refused: interface 0x%08x (only WDDM 2.7 / 2.6 tables are implemented; 2.0 is listed by GetSupportedVersions for the runtime's negotiation only)", (unsigned)a->Interface);
        return AGX_HR_DXGI_UNSUPPORTED;
    }
    if (!a->pWDDM2_6DeviceFuncs || !a->DXGIBaseDDI.pDXGIDDIBaseFunctions6_1 || !a->pWDDM2_6UMCallbacks || !a->pKTCallbacks) {
        agx_log("d3d11 native: CreateDevice: a table or callback pointer is NULL (funcs %p dxgi %p um %p kt %p)", (void *)a->pWDDM2_6DeviceFuncs, (void *)a->DXGIBaseDDI.pDXGIDDIBaseFunctions6_1,
                (const void *)a->pWDDM2_6UMCallbacks, (const void *)a->pKTCallbacks);
        return E_INVALIDARG;
    }
    w = (agx_d3d11_wdev *)a->hDrvDevice.pDrvPrivate;
    memset(w, 0, sizeof *w);
    w->hRTCoreLayer = a->hRTCoreLayer;
    w->seterr = a->pWDDM2_6UMCallbacks->pfnSetErrorCb;     /* the first member of every core-layer callback table */
    w->dxgi_cb = a->DXGIBaseDDI.pDXGIBaseCallbacks;
    w->kt = a->pKTCallbacks;
    w->rt_device = (HANDLE)a->hRTDevice.handle;
    agx_d11dxgi_set_log(agx_log);
    memset(&ka, 0, sizeof ka);
    ka.hRTDevice.handle = a->hRTDevice.handle;
    ka.hRTAdapter.handle = ad->rt.handle;
    ka.kt = a->pKTCallbacks;
    ka.um = NULL;
    ka.d3d11 = 1;
    kmt = agx_kmt_win_open(&ka);
    if (!kmt) {
        agx_log("d3d11 native: CreateDevice: kernel interface (paging queue) failed");
        return E_FAIL;
    }
    w->front = agx_make_front(kmt);
    if (!w->front) {
        agx_log("d3d11 native: CreateDevice: out of memory (front)");
        agx_kmt_close(kmt);
        return E_OUTOFMEMORY;
    }
    memset(&cfg, 0, sizeof cfg);
    cfg.kmt = kmt;
    cfg.own_kmt = 1;
    cfg.on_error = agx_d3d11_seterr_trampoline;
    cfg.error_user = w;
    cfg.log = agx_log;
    cfg.interface_version = a->Interface;
    cfg.create_flags = a->Flags;
    w->dev = agx_d3d11_dev_create(&cfg, a->Version);
    if (!w->dev) {
        agx_front_destroy(w->front);
        agx_kmt_close(kmt);
        w->front = NULL;
        return E_FAIL;
    }
    agx_d11_dev_init(&w->d11, w->dev, w->front, kmt, agx_d3d11_dev_ctx(w->dev), agx_log);
    if (agx_d11_ctx_init(&w->ctx, w->dev, &w->d11, w->front, agx_log) != 0) {
        agx_log("d3d11 native: CreateDevice: out of memory (immediate context)");
        agx_front_destroy(w->front);                       /* before the device: the kmt it releases pass memory through goes with the device */
        agx_d3d11_dev_destroy(w->dev);
        w->dev = NULL;
        w->front = NULL;
        return E_OUTOFMEMORY;
    }
    w->d11.ctx = &w->ctx;   /* T1 reaches the immediate context through d11.ctx */
    w->magic = AGX_D3D11_DEVICE_MAGIC;
    *a->pWDDM2_6DeviceFuncs = g_agx_d3d11_ddi;                   /* every entry filled: implemented or a logging stub */
    *a->DXGIBaseDDI.pDXGIDDIBaseFunctions6_1 = g_agx_dxgi11_ddi;
    if (a->ppfnRetrieveSubObject)
        *a->ppfnRetrieveSubObject = agx_d3d11_RetrieveSubObject;
    /* pKTCallbacks / p11UMCallbacks (= pWDDM2_6UMCallbacks) / pDXGIBaseCallbacks stay with the runtime for the life of the device: the kmt keeps pKTCallbacks, the error channel keeps seterr */
    agx_log("d3d11 native: CreateDevice done: %u + %u table entries (d3d11 real %d stub %d, dxgi real %d stub/null %d)", (unsigned)AGX_DDI11_D3D11_TOTAL, (unsigned)AGX_DDI11_DXGI_TOTAL,
            AGX_DDI11_D3D11_REAL, AGX_DDI11_D3D11_STUB, AGX_DDI11_DXGI_REAL, AGX_DDI11_DXGI_STUB);
    return S_OK;
}

HRESULT agx_d3d11_open_adapter(D3D10DDIARG_OPENADAPTER *pArgs)
{
    agx_d3d11_wadapter *a;
    char why[512];

    if (!pArgs || !pArgs->pAdapterFuncs_2)
        return E_INVALIDARG;
    if (agxumd_check_stamp(why, sizeof why)) {
        agx_log("d3d11 native: OpenAdapter10_2 refused: %s", why);
        return E_FAIL;
    }
    {
        LARGE_INTEGER fq;

        if (QueryPerformanceFrequency(&fq) && fq.QuadPart > 0)
            agx_query_set_clock(agx_qpc_now, (uint64_t)fq.QuadPart);        /* the clock the KMD calibrates (see OpenAdapter12) */
    }
    a = (agx_d3d11_wadapter *)calloc(1, sizeof *a);
    if (!a)
        return E_OUTOFMEMORY;
    a->magic = AGX_D3D11_ADAPTER_MAGIC;
    a->rt = pArgs->hRTAdapter;
    a->interface_field = pArgs->Interface;
    a->version = pArgs->Version;
    pArgs->hAdapter.pDrvPrivate = a;
    pArgs->pAdapterFuncs_2->pfnCalcPrivateDeviceSize = agx_d3d11_CalcPrivateDeviceSize;
    pArgs->pAdapterFuncs_2->pfnCreateDevice = agx_d3d11_CreateDevice;
    pArgs->pAdapterFuncs_2->pfnCloseAdapter = agx_d3d11_CloseAdapter;
    pArgs->pAdapterFuncs_2->pfnGetSupportedVersions = agx_d3d11_GetSupportedVersions;
    pArgs->pAdapterFuncs_2->pfnGetCaps = agx_d3d11_GetCaps;
    agx_log("d3d11 native: OpenAdapter10_2 (interface 0x%08x version 0x%08x): the D3D11 adapter, DDI 2_7 / 2_6 / 2_0 listed, FL 10_0 .. 11_0", (unsigned)pArgs->Interface, (unsigned)pArgs->Version);
    return S_OK;
}

/* ---------------- device table: the implemented entries ---------------- */

VOID APIENTRY agx_d3d11_pfnDestroyDevice(D3D10DDI_HDEVICE hDevice)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);

    if (!w)
        return;
    agx_skip_emit();                                 /* TOOLSKIP: the ledger of the process so far (the last line of a pid is its total) */
    agx_ul_emit();                                   /* NATIVE-PERF S0: the perf ledger likewise (no-op with the switch off) */
    w->magic = 0;
    while (w->vreg.head)                            /* AVDDDI: a decoder the app did not destroy (the runtime destroys them first): waits for its jobs, frees its buffers */
        agx_vd11_destroy(w->vreg.head);
    agx_d11_dev_fini(&w->d11);                      /* N1.10: flush, wait, free every identity and chunk while the front and the kmt are alive */
    if (w->ctx.sdev) {
        agx_d11_run_after_flush(&w->ctx);           /* the deferred core destroys of the state objects, then the device-level state (T3) */
        agx_d11_sdev_destroy(w->ctx.sdev);
        w->ctx.sdev = NULL;
    }
    agx_d11_ctx_fini(&w->ctx);
    agx_front_destroy(w->front);                    /* releases the pass memory through the kmt: before the device (and its kmt) go */
    w->front = NULL;
    agx_d3d11_dev_destroy(w->dev);
    w->dev = NULL;
    agx_log_flush();
}

BOOL APIENTRY agx_d3d11_pfnFlush(D3D10DDI_HDEVICE hDevice, UINT contextType, UINT FlushFlags)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);

    (void)contextType;
    (void)FlushFlags;
    if (!w)
        return FALSE;
    agx_d11_flush(&w->ctx, AGX_D11_FR_FLUSH);        /* N2.3: close the open list and execute it (the list-to-fence map records its fence) */
    return TRUE;
}

VOID APIENTRY agx_d3d11_pfnCheckFormatSupport(D3D10DDI_HDEVICE hDevice, DXGI_FORMAT Format, UINT *pFormatSupport)
{
    if (pFormatSupport) {
        *pFormatSupport = agx_d3d11_format_support((uint32_t)Format);
        if ((uint32_t)Format == 103u && (agx_gg_bits() & AGX_GG_AVDDEC) && agx_vid11_node_ready(agx_d3d11_wdev_of(hDevice)))   /* AVDDDI: NV12 as a decoder output (R8: only with the bit and a node) */
            *pFormatSupport |= AGX_FSUP_DECODER_OUTPUT;
    }
}

VOID APIENTRY agx_d3d11_pfnCheckMultisampleQualityLevels(D3D10DDI_HDEVICE hDevice, DXGI_FORMAT Format, UINT SampleCount, UINT Flags, UINT *pNumQualityLevels)
{
    (void)hDevice;
    (void)Flags;
    if (pNumQualityLevels)
        *pNumQualityLevels = agx_d3d11_msaa_levels((uint32_t)Format, SampleCount);
}

VOID APIENTRY agx_d3d11_pfnCheckCounterInfo(D3D10DDI_HDEVICE hDevice, D3D10DDI_COUNTER_INFO *pInfo)
{
    (void)hDevice;
    if (pInfo)
        memset(pInfo, 0, sizeof *pInfo);                 /* no counters */
}

VOID APIENTRY agx_d3d11_pfnCheckCounter(D3D10DDI_HDEVICE hDevice, D3D10DDI_QUERY q, D3D10DDI_COUNTER_TYPE *t, UINT *a, LPSTR n, UINT *nl, LPSTR u, UINT *ul, LPSTR d, UINT *dl)
{
    static int once;

    (void)hDevice; (void)q;
    if (t)
        *t = (D3D10DDI_COUNTER_TYPE)0;                   /* CheckCounterInfo reported none: the answer is "no such counter", never a device error (D3D11 stub audit, INTEGRATION 151) */
    if (a)
        *a = 0;
    if (nl)
        *nl = 0;
    if (ul)
        *ul = 0;
    if (dl)
        *dl = 0;
    (void)n; (void)u; (void)d;
    if (!once) {
        once = 1;
        agx_log("d3d11 CheckCounter: no counters, answered with zeros (no device error)");
    }
}

/* query-style entries that were generated stubs with a device error (stub audit, INTEGRATION 151): the answer is "not supported" through the out parameters */
VOID APIENTRY agx_d3d11_pfnCheckDeferredContextHandleSizes(D3D10DDI_HDEVICE hDevice, UINT *pHSizes, D3D11DDI_HANDLESIZE *pSizes)
{
    static int once;

    (void)hDevice; (void)pSizes;
    if (pHSizes)
        *pHSizes = 0;                                    /* no command lists: no handle sizes */
    if (!once) {
        once = 1;
        agx_log("d3d11 CheckDeferredContextHandleSizes: 0 handle sizes (no deferred contexts, no device error)");
    }
}

VOID APIENTRY agx_d3d11_pfnGetMipPacking(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hTiledResource, UINT *pNumPackedMips, UINT *pNumTilesForPackedMips)
{
    static int once;

    (void)hDevice; (void)hTiledResource;
    if (pNumPackedMips)
        *pNumPackedMips = 0;                             /* no tiled resources */
    if (pNumTilesForPackedMips)
        *pNumTilesForPackedMips = 0;
    if (!once) {
        once = 1;
        agx_log("d3d11 GetMipPacking: 0 / 0 (no tiled resources, no device error)");
    }
}

#if D3D11DDI_MINOR_HEADER_VERSION >= 6
VOID APIENTRY agx_d3d11_pfnGetResourceLayout(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource, UINT SubresourceCount, D3DKMT_HANDLE *pHandle, D3DWDDM2_0DDI_TEXTURE_LAYOUT *pLayout,
                                             UINT *pMipLevelSwizzleTransition, D3DWDDM2_0DDI_SUBRESOURCE_LAYOUT *pSubLayouts)
#else
VOID APIENTRY agx_d3d11_pfnGetResourceLayout(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource, UINT SubresourceCount, D3DKMT_HANDLE *pHandle, D3DWDDM2_0DDI_TEXTURE_LAYOUT *pLayout,
                                             D3DWDDM2_0DDI_SUBRESOURCE_LAYOUT *pSubLayouts)
#endif
{
    static int once;

    (void)hDevice; (void)hResource;
    if (pHandle)
        *pHandle = 0;                                    /* no standard-swizzle layout is exposed: zeros (the resource has no cross-adapter layout) */
    if (pLayout)
        memset(pLayout, 0, sizeof *pLayout);
#if D3D11DDI_MINOR_HEADER_VERSION >= 6
    if (pMipLevelSwizzleTransition)
        *pMipLevelSwizzleTransition = 0;
#endif
    if (pSubLayouts && SubresourceCount)
        memset(pSubLayouts, 0, SubresourceCount * sizeof *pSubLayouts);
    if (!once) {
        once = 1;
        agx_log("d3d11 GetResourceLayout: zeros (layout not exposed, no device error)");
    }
}

VOID APIENTRY agx_d3d11_pfnSetTextFilterSize(D3D10DDI_HDEVICE hDevice, UINT w, UINT h)
{
    (void)hDevice; (void)w; (void)h;
}

VOID APIENTRY agx_d3d11_pfnRelocateDeviceFuncs(D3D10DDI_HDEVICE hDevice, struct D3DWDDM2_6DDI_DEVICEFUNCS *p)
{
    (void)hDevice; (void)p;                              /* the table is only read by the runtime: nothing of ours points into it */
}

VOID APIENTRY agx_d3d11_pfnCheckDirectFlipSupport(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE r1, D3D10DDI_HRESOURCE r2, UINT CheckDirectFlipFlags, BOOL *pSupported)
{
    (void)hDevice; (void)r1; (void)r2; (void)CheckDirectFlipFlags;
    if (pSupported)
        *pSupported = FALSE;                             /* phase 1: no DirectFlip (D3D11-UMD.md 2.2) */
}

/* WDDM 2.6 scan-out caps (D3D11-SUBMIT-PRESENT.md): DXGI asks before it flips DWM's primary.  The generated stub set E_NOTIMPL through pfnSetErrorCb, d3d11.dll answered with
 * "Removing device due to bad UMD error" (DRIVER_INTERNAL_ERROR), and every later SubmitCommandCB / PresentCB of that device was dropped (agx-int-150) */
static agx_d11_res *agx_d11_res_of_handle(D3D10DDI_HRESOURCE h);

VOID APIENTRY agx_d3d11_pfnQueryScanoutCaps(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource, UINT Subresource, D3DDDI_VIDEO_PRESENT_SOURCE_ID VidPnSourceId, UINT PlaneIdx,
                                            D3DWDDM2_6DDI_SCANOUT_FLAGS *pFlags)
{
    (void)hDevice;
    if (pFlags)
        *pFlags = (D3DWDDM2_6DDI_SCANOUT_FLAGS)agx_d11_scanout_flags(agx_d11_res_of_handle(hResource), (uint32_t)Subresource, (uint32_t)VidPnSourceId, (uint32_t)PlaneIdx);
}

VOID APIENTRY agx_d3d11_pfnPrepareScanoutTransformation(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource, UINT Subresource, D3DDDI_VIDEO_PRESENT_SOURCE_ID VidPnSourceId, UINT PlaneIdx,
                                                        D3D10_DDI_RECT *pSubRect)
{
    static int once;

    (void)hDevice; (void)hResource; (void)Subresource; (void)VidPnSourceId; (void)PlaneIdx; (void)pSubRect;
    if (!once) {                                         /* QueryScanoutCaps never asks for a transformation, so DXGI has no reason to call this: logged, no device error */
        once = 1;
        agx_log("d3d11 PrepareScanoutTransformation called although QueryScanoutCaps answered NONE: ignored");
    }
}

/* queries: EVENT / TIMESTAMP / TIMESTAMPDISJOINT / OCCLUSION (agxumd_d3d11dev.c) */
SIZE_T APIENTRY agx_d3d11_pfnCalcPrivateQuerySize(D3D10DDI_HDEVICE hDevice, CONST D3DWDDM2_0DDIARG_CREATEQUERY *p)
{
    (void)hDevice; (void)p;
    return sizeof(agx_d3d11_query);
}

VOID APIENTRY agx_d3d11_pfnCreateQuery(D3D10DDI_HDEVICE hDevice, CONST D3DWDDM2_0DDIARG_CREATEQUERY *p, D3D10DDI_HQUERY hQuery, D3D10DDI_HRTQUERY hRTQuery)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);
    agx_d3d11_query *q = (agx_d3d11_query *)hQuery.pDrvPrivate;

    (void)hRTQuery;
    if (!w || !p || !q)
        return;
    agx_d3d11_query_init(q, (uint32_t)p->Query);
    if (agx_d3d11_query_inert((uint32_t)p->Query)) {         /* GG1: pipeline / stream-output statistics and predicates answer zeros; never a device error */
        static volatile long nlog;

        if (nlog < 16) {
            nlog++;
            agx_log("d3d11 CreateQuery: type %u is inert (S_OK, zero data: no counter on the render path yet)", (unsigned)p->Query);
        }
    }
}

VOID APIENTRY agx_d3d11_pfnDestroyQuery(D3D10DDI_HDEVICE hDevice, D3D10DDI_HQUERY hQuery)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);

    if (w && hQuery.pDrvPrivate)
        agx_d11_query_destroy(&w->ctx, (agx_d3d11_query *)hQuery.pDrvPrivate);       /* an open TIMESTAMP stamp points into the query: flush first (N2.5) */
}

VOID APIENTRY agx_d3d11_pfnQueryBegin(D3D10DDI_HDEVICE hDevice, D3D10DDI_HQUERY hQuery)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);

    if (w && hQuery.pDrvPrivate)
        agx_d11_query_begin(&w->ctx, (agx_d3d11_query *)hQuery.pDrvPrivate);
}

VOID APIENTRY agx_d3d11_pfnQueryEnd(D3D10DDI_HDEVICE hDevice, D3D10DDI_HQUERY hQuery)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);

    if (w && hQuery.pDrvPrivate)
        agx_d11_query_end(&w->ctx, (agx_d3d11_query *)hQuery.pDrvPrivate);           /* N2.5: the query ends in the open list */
}

VOID APIENTRY agx_d3d11_pfnQueryGetData(D3D10DDI_HDEVICE hDevice, D3D10DDI_HQUERY hQuery, VOID *pData, UINT DataSize, UINT Flags)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);
    int rc;

    if (!w || !hQuery.pDrvPrivate)
        return;
    rc = agx_d11_query_get(&w->ctx, (agx_d3d11_query *)hQuery.pDrvPrivate, pData, DataSize, (uint32_t)Flags);   /* flushes unless D3D10_DDI_GET_DATA_DO_NOT_FLUSH */
    if (rc > 0)
        w->seterr(w->hRTCoreLayer, AGX_DXGI_DDI_ERR_WASSTILLDRAWING);          /* the DDI reports "not yet" through the error channel */
    else if (rc < 0)
        agx_d3d11_dev_error(w->dev, E_INVALIDARG);
}


/* ---------------- resources: identities, Map, UpdateSubresource (D3D11-UMD-NOTES.md N1; the logic is agxumd_d11res.c) ---------------- */

AGX_STATIC_ASSERT(AGX_D11_DIM_BUFFER == (uint32_t)D3D10DDIRESOURCE_BUFFER && AGX_D11_DIM_TEX2D == (uint32_t)D3D10DDIRESOURCE_TEXTURE2D && AGX_D11_DIM_CUBE == (uint32_t)D3D10DDIRESOURCE_TEXTURECUBE &&
                  AGX_D11_DIM_TEX3D == (uint32_t)D3D10DDIRESOURCE_TEXTURE3D && AGX_D11_DIM_TEX1D == (uint32_t)D3D10DDIRESOURCE_TEXTURE1D, d11_dims);
AGX_STATIC_ASSERT(AGX_D11_USAGE_DYNAMIC == (uint32_t)D3D10_DDI_USAGE_DYNAMIC && AGX_D11_USAGE_STAGING == (uint32_t)D3D10_DDI_USAGE_STAGING && AGX_D11_USAGE_IMMUTABLE == (uint32_t)D3D10_DDI_USAGE_IMMUTABLE, d11_usage);
AGX_STATIC_ASSERT(AGX_D11_BIND_VB == (uint32_t)D3D10_DDI_BIND_VERTEX_BUFFER && AGX_D11_BIND_CB == (uint32_t)D3D10_DDI_BIND_CONSTANT_BUFFER && AGX_D11_BIND_SRV == (uint32_t)D3D10_DDI_BIND_SHADER_RESOURCE &&
                  AGX_D11_BIND_RT == (uint32_t)D3D10_DDI_BIND_RENDER_TARGET && AGX_D11_BIND_DS == (uint32_t)D3D10_DDI_BIND_DEPTH_STENCIL && AGX_D11_BIND_PRESENT == (uint32_t)D3D10_DDI_BIND_PRESENT &&
                  AGX_D11_BIND_UAV == (uint32_t)D3D11_DDI_BIND_UNORDERED_ACCESS && AGX_D11_MISC_SHARED == (uint32_t)D3D10_DDI_RESOURCE_MISC_SHARED &&
                  AGX_D11_MISC_TILED == (uint32_t)D3DWDDM1_3DDI_RESOURCE_MISC_TILED && AGX_D11_MISC_TILE_POOL == (uint32_t)D3DWDDM1_3DDI_RESOURCE_MISC_TILE_POOL &&
                  AGX_D11_MISC_HW_PROTECTED == (uint32_t)D3DWDDM2_0DDI_RESOURCE_MISC_HW_PROTECTED && AGX_D11_MISC_DISPLAYABLE_SURFACE == (uint32_t)D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE, d11_bind);
AGX_STATIC_ASSERT(AGX_D11_MAP_WRITE_DISCARD == (uint32_t)D3D10_DDI_MAP_WRITE_DISCARD && AGX_D11_MAP_WRITE_NOOVERWRITE == (uint32_t)D3D10_DDI_MAP_WRITE_NOOVERWRITE &&
                  AGX_D11_MAP_FLAG_DONOTWAIT == (uint32_t)D3D10_DDI_MAP_FLAG_DONOTWAIT && AGX_D11_COPY_NO_OVERWRITE == (uint32_t)D3D11_1DDI_COPY_NO_OVERWRITE &&
                  AGX_D11_COPY_DISCARD == (uint32_t)D3D11_1DDI_COPY_DISCARD, d11_map);

static void d11_fail(agx_d3d11_wdev *w, int32_t hr)
{
    if (hr == AGX_D11_ERR_WASSTILLDRAWING)
        w->seterr(w->hRTCoreLayer, AGX_DXGI_DDI_ERR_WASSTILLDRAWING);          /* DONOTWAIT: the runtime hands it to the application */
    else if (hr)
        agx_d3d11_dev_error(w->dev, hr);
}

SIZE_T APIENTRY agx_d3d11_pfnCalcPrivateResourceSize(D3D10DDI_HDEVICE hDevice, CONST D3D11DDIARG_CREATERESOURCE *p)
{
    (void)hDevice; (void)p;
    return AGX_D11_RES_BYTES;
}

SIZE_T APIENTRY agx_d3d11_pfnCalcPrivateOpenedResourceSize(D3D10DDI_HDEVICE hDevice, CONST D3D10DDIARG_OPENRESOURCE *p)
{
    (void)hDevice; (void)p;
    return AGX_D11_RES_BYTES;
}

/* GG1: agx_d11_init is read straight out of pInitialDataUP */
AGX_STATIC_ASSERT(sizeof(agx_d11_init) == sizeof(((D3D11DDIARG_CREATERESOURCE *)0)->pInitialDataUP[0]), d11_init_layout);   /* { pSysMem, SysMemPitch, SysMemSlicePitch } */

VOID APIENTRY agx_d3d11_pfnCreateResource(D3D10DDI_HDEVICE hDevice, CONST D3D11DDIARG_CREATERESOURCE *a, D3D10DDI_HRESOURCE hResource, D3D10DDI_HRTRESOURCE hRTResource)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);
    agx_d11_res *res = (agx_d11_res *)hResource.pDrvPrivate;
    agx_d11_create c;
    agx_d11_primary_in pin;
    uint32_t pflags = 0;
    int32_t hr;

    if (!w || !a || !res) {
        if (w)
            agx_d3d11_dev_error(w->dev, E_INVALIDARG);
        return;
    }
    memset(&c, 0, sizeof c);
    c.dim = (uint32_t)a->ResourceDimension;
    c.usage = (uint32_t)a->Usage;
    c.bind = (uint32_t)a->BindFlags;
    c.cpu_access = (uint32_t)a->MapFlags;
    c.misc = (uint32_t)a->MiscFlags;
    c.dxgi_format = (uint32_t)a->Format;
    c.samples = a->SampleDesc.Count;
    c.mips = a->MipLevels;
    c.array = a->ArraySize;
    c.byte_stride = a->ByteStride;
    if (a->pMipInfoList) {
        c.width = a->pMipInfoList[0].TexelWidth;
        c.height = a->pMipInfoList[0].TexelHeight;
        c.depth = a->pMipInfoList[0].TexelDepth;
    }
    c.rt_resource = hRTResource.handle;
    if (a->pInitialDataUP) {
        c.init_data = a->pInitialDataUP[0].pSysMem;
        c.init_row_pitch = a->pInitialDataUP[0].SysMemPitch;
        c.init_slice_pitch = a->pInitialDataUP[0].SysMemSlicePitch;
        /* GG1: the whole array, for a memory-only texture (s = level + layer * mips; a 3-D texture has one entry per level) */
        c.init_all = (const agx_d11_init *)a->pInitialDataUP;
        c.ninit = (c.dim == D3D10DDIRESOURCE_TEXTURE3D ? (c.mips ? c.mips : 1u) : (c.mips ? c.mips : 1u) * (c.array ? c.array : 1u));
    }
    if (a->pPrimaryDesc) {                  /* N1.8: T4 decides scan-out vs NO_SCANOUT and creates the identity (agx_d11_primary_create) */
        DXGI_DDI_PRIMARY_DESC *pd = a->pPrimaryDesc;

        memset(&pin, 0, sizeof pin);
        pin.flags = pd->Flags;
        pin.vidpn_source = (uint32_t)pd->VidPnSourceId;
        pin.width = pd->ModeDesc.Width;
        pin.height = pd->ModeDesc.Height;
        pin.format = (uint32_t)pd->ModeDesc.Format;
        pin.rotation = (uint32_t)pd->ModeDesc.Rotation;
        pin.refresh_num = pd->ModeDesc.RefreshRate.Numerator;
        pin.refresh_den = pd->ModeDesc.RefreshRate.Denominator;
        pin.panel_w = AGX_D11_PANEL_W;      /* N3.4: any other size is NO_SCANOUT (DXGI presents it by Blt) */
        pin.panel_h = AGX_D11_PANEL_H;
        c.primary = &pin;
        c.driver_flags_out = &pflags;
    }
    if ((c.bind & AGX_D11_BIND_DECODER) && c.dxgi_format == 103u)
        (void)agx_vid11_node_ready(w);                                  /* AVDDDI: arms the decoder registry (agx_d11_dev.dec_wait) before the array is made */
    hr = agx_d11_res_create(&w->d11, res, &c);
    if (a->pPrimaryDesc)
        a->pPrimaryDesc->DriverFlags = pflags;
    if (hr == 0 && a->pInitialDataUP && c.dim != AGX_D11_DIM_BUFFER && agx_d11_res_cpuside(res)) {
        /* GG1: written by agx_d11_res_create, every subresource */
    } else if (hr == 0 && a->pInitialDataUP && c.dim != AGX_D11_DIM_BUFFER && c.array <= 1) {      /* the lower mip levels of an immutable texture */
        for (uint32_t i = 1; i < (c.mips ? c.mips : 1u) && hr == 0; i++)
            hr = agx_d11_update(&w->d11, res, i, NULL, a->pInitialDataUP[i].pSysMem, a->pInitialDataUP[i].SysMemPitch, a->pInitialDataUP[i].SysMemSlicePitch, AGX_D11_COPY_DISCARD | AGX_D11_COPY_NO_OVERWRITE);
        if (hr != 0)
            agx_d11_res_destroy(&w->d11, res);
    } else if (hr == 0 && a->pInitialDataUP && c.array > 1 && (c.mips ? c.mips : 1u) == 1 && (c.dim == AGX_D11_DIM_TEX2D || c.dim == AGX_D11_DIM_TEX1D)) {
        /* G4B (TEXFIX.md open 1): slices 1.. of a one-level array texture (agx_d11_update writes slice s at s x height x pitch); a refused slice (another layout) is logged, the resource stays */
        for (uint32_t i = 1; i < c.array; i++)
            if (agx_d11_update(&w->d11, res, i, NULL, a->pInitialDataUP[i].pSysMem, a->pInitialDataUP[i].SysMemPitch, a->pInitialDataUP[i].SysMemSlicePitch, AGX_D11_COPY_DISCARD | AGX_D11_COPY_NO_OVERWRITE) != 0) {
                agx_log("d3d11 res: initial data of slice %u of the array texture is not written", i);
                break;
            }
    } else if (hr == 0 && a->pInitialDataUP && c.array > 1 && (c.mips ? c.mips : 1u) * c.array > 1) {
        agx_skip_note(AGX_SK_INITDATA_ARRAY);
        agx_log("d3d11 res: initial data of an array texture beyond slice 0 mip 0 is not written (unsupported)");
    }
    d11_fail(w, hr);
}

VOID APIENTRY agx_d3d11_pfnOpenResource(D3D10DDI_HDEVICE hDevice, CONST D3D10DDIARG_OPENRESOURCE *a, D3D10DDI_HRESOURCE hResource, D3D10DDI_HRTRESOURCE hRTResource)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);
    agx_d11_res *res = (agx_d11_res *)hResource.pDrvPrivate;
    const void *priv;
    uint32_t psize;
    int32_t hr;

    if (!w || !a || !res)
        return;
    if (a->NumAllocations != 1 || !a->pOpenAllocationInfo2) {
        agx_log("d3d11 res: OpenResource with %u allocations refused", (unsigned)a->NumAllocations);
        agx_d3d11_dev_error(w->dev, E_INVALIDARG);
        return;
    }
    priv = a->pOpenAllocationInfo2[0].pPrivateDriverData;
    psize = a->pOpenAllocationInfo2[0].PrivateDriverDataSize;
    if (!priv || !psize) {                                   /* D.9: the resource-level private data */
        priv = a->pPrivateDriverData;
        psize = a->PrivateDriverDataSize;
    }
    hr = agx_d11_res_open(&w->d11, res, hRTResource.handle, priv, psize, (uint64_t)a->pOpenAllocationInfo2[0].hAllocation);
    d11_fail(w, hr);
}

VOID APIENTRY agx_d3d11_pfnDestroyResource(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);

    if (w && hResource.pDrvPrivate)
        agx_d11_res_destroy(&w->d11, (agx_d11_res *)hResource.pDrvPrivate);
}

/* one body for the whole Map family: the usage of the resource decides (N1.6) */
static void d11_map(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource, UINT sub, D3D10_DDI_MAP type, UINT flags, D3D10DDI_MAPPED_SUBRESOURCE *out)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);
    agx_d11_mapped m;
    int32_t hr;

    if (!w || !hResource.pDrvPrivate || !out)
        return;
    hr = agx_d11_map(&w->d11, (agx_d11_res *)hResource.pDrvPrivate, sub, (uint32_t)type, (uint32_t)flags, &m);
    if (hr == 0) {
        out->pData = m.data;
        out->RowPitch = m.row_pitch;
        out->DepthPitch = m.depth_pitch;
    } else {
        memset(out, 0, sizeof *out);
        d11_fail(w, hr);
    }
}

static void d11_unmap(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource, UINT sub)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);

    if (w && hResource.pDrvPrivate)
        d11_fail(w, agx_d11_unmap(&w->d11, (agx_d11_res *)hResource.pDrvPrivate, sub));
}

VOID APIENTRY agx_d3d11_pfnResourceMap(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT s, D3D10_DDI_MAP t, UINT f, D3D10DDI_MAPPED_SUBRESOURCE *o) { d11_map(h, r, s, t, f, o); }
VOID APIENTRY agx_d3d11_pfnResourceUnmap(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT s) { d11_unmap(h, r, s); }
VOID APIENTRY agx_d3d11_pfnDynamicIABufferMapDiscard(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT s, D3D10_DDI_MAP t, UINT f, D3D10DDI_MAPPED_SUBRESOURCE *o) { d11_map(h, r, s, t, f, o); }
VOID APIENTRY agx_d3d11_pfnDynamicIABufferMapNoOverwrite(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT s, D3D10_DDI_MAP t, UINT f, D3D10DDI_MAPPED_SUBRESOURCE *o) { d11_map(h, r, s, t, f, o); }
VOID APIENTRY agx_d3d11_pfnDynamicIABufferUnmap(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT s) { d11_unmap(h, r, s); }
VOID APIENTRY agx_d3d11_pfnDynamicConstantBufferMapDiscard(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT s, D3D10_DDI_MAP t, UINT f, D3D10DDI_MAPPED_SUBRESOURCE *o) { d11_map(h, r, s, t, f, o); }
VOID APIENTRY agx_d3d11_pfnDynamicConstantBufferMapNoOverwrite(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT s, D3D10_DDI_MAP t, UINT f, D3D10DDI_MAPPED_SUBRESOURCE *o) { d11_map(h, r, s, t, f, o); }   /* 152: the D3D11.1 constant buffer NO_OVERWRITE map = the discard / IA forms */

/* Entries the runtime can call in a normal flow that have no effect on the pixels (INTEGRATION 152 stub audit): accepted with one log line each, never a device error */
VOID APIENTRY agx_d3d11_pfnSetMarker(D3D10DDI_HDEVICE h)
{
    static int once;

    (void)h;
    if (!once) { once = 1; agx_log("d3d11 SetMarker: accepted (a profiler marker, nothing to record)"); }
}

VOID APIENTRY agx_d3d11_pfnSetMarkerMode(D3D10DDI_HDEVICE h, D3DWDDM1_3DDI_MARKER_TYPE type, UINT flags)
{
    static int once;

    (void)h; (void)type; (void)flags;
    if (!once) { once = 1; agx_log("d3d11 SetMarkerMode: accepted (profiler markers are not recorded)"); }
}

VOID APIENTRY agx_d3d11_pfnAssignDebugBinary(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER s, UINT size, CONST VOID *bin)
{
    static int once;

    (void)h; (void)s; (void)size; (void)bin;
    if (!once) { once = 1; agx_log("d3d11 AssignDebugBinary: accepted (debug information of a shader, ignored)"); }
}

/* shared-resource sync tokens (WDDM 2.1.2: NDXGI::CDevice::WaitForFence -> pfnAcquireResource, ::Present -> pfnReleaseResource; the resource is NULL).  Without SYNCTOKEN: accepted, no wait, logged once.
 * With SYNCTOKEN (RE-ANSWER-RIBBON-SYNC section 2): flush, then pfnAcquireResourceCb / pfnReleaseResourceCb on this device's render context, so the runtime's GPU wait / signal on its tracked fence happens */
VOID APIENTRY agx_d3d11_pfnAcquireResource(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, HANDLE tok)
{
    static int once;

    (void)r;
    if (agx_gg_bits() & AGX_GG_SYNCTOKEN) {
        agx_d3d11_wdev *w = agx_d3d11_wdev_of(h);

        if (w && tok)
            (void)agx_d11_sync_token(&w->ctx, (void *)tok, 0);
        return;
    }
    if (!once) { once = 1; agx_log("d3d11 AcquireResource: accepted (sync token, no extra wait here)"); }
}

VOID APIENTRY agx_d3d11_pfnReleaseResource(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, HANDLE tok)
{
    static int once;

    (void)r;
    if (agx_gg_bits() & AGX_GG_SYNCTOKEN) {
        agx_d3d11_wdev *w = agx_d3d11_wdev_of(h);

        if (w && tok)
            (void)agx_d11_sync_token(&w->ctx, (void *)tok, 1);
        return;
    }
    if (!once) { once = 1; agx_log("d3d11 ReleaseResource: accepted (sync token, nothing to signal here)"); }
}

VOID APIENTRY agx_d3d11_pfnDynamicConstantBufferUnmap(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT s) { d11_unmap(h, r, s); }
VOID APIENTRY agx_d3d11_pfnDynamicResourceMapDiscard(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT s, D3D10_DDI_MAP t, UINT f, D3D10DDI_MAPPED_SUBRESOURCE *o) { d11_map(h, r, s, t, f, o); }
VOID APIENTRY agx_d3d11_pfnDynamicResourceUnmap(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT s) { d11_unmap(h, r, s); }
VOID APIENTRY agx_d3d11_pfnStagingResourceMap(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT s, D3D10_DDI_MAP t, UINT f, D3D10DDI_MAPPED_SUBRESOURCE *o) { d11_map(h, r, s, t, f, o); }
VOID APIENTRY agx_d3d11_pfnStagingResourceUnmap(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT s) { d11_unmap(h, r, s); }

static void d11_update(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource, UINT sub, CONST D3D10_DDI_BOX *box, CONST VOID *src, UINT rowp, UINT depthp, UINT flags)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);
    agx_d11_box b;

    if (!w || !hResource.pDrvPrivate)
        return;
    if (w->ctx.pred_skip)                                           /* PREDIC */
        return;
    if (box) {
        b.left = (int32_t)box->left; b.top = (int32_t)box->top; b.front = (int32_t)box->front; b.right = (int32_t)box->right; b.bottom = (int32_t)box->bottom; b.back = (int32_t)box->back;
    }
    d11_fail(w, agx_d11_update(&w->d11, (agx_d11_res *)hResource.pDrvPrivate, sub, box ? &b : NULL, src, rowp, depthp, flags));
}

VOID APIENTRY agx_d3d11_pfnResourceUpdateSubresourceUP(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT s, CONST D3D10_DDI_BOX *box, CONST VOID *src, UINT rp, UINT dp, UINT CopyFlags) { d11_update(h, r, s, box, src, rp, dp, CopyFlags); }
VOID APIENTRY agx_d3d11_pfnDefaultConstantBufferUpdateSubresourceUP(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT s, CONST D3D10_DDI_BOX *box, CONST VOID *src, UINT rp, UINT dp, UINT CopyFlags) { d11_update(h, r, s, box, src, rp, dp, CopyFlags); }

BOOL APIENTRY agx_d3d11_pfnResourceIsStagingBusy(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);

    return (w && hResource.pDrvPrivate) ? (BOOL)agx_d11_is_staging_busy(&w->d11, (agx_d11_res *)hResource.pDrvPrivate) : FALSE;
}

/* ---------------- hazard hints, copies, discard (D3D11-UMD-NOTES N2.2 / N2.4, T2) ---------------- */

/* F10: the runtime's hazard hints.  The tracker already orders everything the core cannot, so they are counted and nothing else. */
VOID APIENTRY agx_d3d11_pfnResourceReadAfterWriteHazard(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);

    (void)hResource;
    if (w)
        agx_d11_raw_hazard(&w->ctx);
}

VOID APIENTRY agx_d3d11_pfnShaderResourceViewReadAfterWriteHazard(D3D10DDI_HDEVICE hDevice, D3D10DDI_HSHADERRESOURCEVIEW hView, D3D10DDI_HRESOURCE hResource)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);

    (void)hView; (void)hResource;
    if (w)
        agx_d11_raw_hazard(&w->ctx);
}

/* DiscardView / DiscardResource: a no-op is a valid implementation (D.21) */
VOID APIENTRY agx_d3d11_pfnDiscard(D3D10DDI_HDEVICE hDevice, D3D11DDI_HANDLETYPE HandleType, VOID *hResourceOrView, CONST D3D10_DDI_RECT *pRects, UINT NumRects)
{
    (void)hDevice; (void)HandleType; (void)hResourceOrView; (void)pRects; (void)NumRects;
}

static agx_d11_res *agx_d11_res_of_handle(D3D10DDI_HRESOURCE h)
{
    agx_d11_res *r = (agx_d11_res *)h.pDrvPrivate;

    return (r && r->magic == AGX_D11_MAGIC_RES && r->cur) ? r : NULL;
}

/* ResourceCopy / ResourceCopyRegion / ResourceConvert*: one path.  Texture copies serve mip 0 of slice 0 (the core copies the first level); a copy of another subresource is dropped and logged once. */
static void agx_d3d11_copy_common(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hDst, UINT DstSub, UINT DstX, UINT DstY, UINT DstZ, D3D10DDI_HRESOURCE hSrc, UINT SrcSub, CONST D3D10_DDI_BOX *pBox,
                                  int whole)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);
    agx_d11_res *dr = agx_d11_res_of_handle(hDst), *sr = agx_d11_res_of_handle(hSrc);
    agx_d11_copy_desc d;
    static int once_sub;

    if (!w)
        return;
    if (w->ctx.pred_skip)                                           /* PREDIC */
        return;
    {   /* NV12PLANES: a planar parent has no identity of its own: the planes are copied one by one, or through a flat staging block */
        agx_d11_res *pd = (agx_d11_res *)hDst.pDrvPrivate, *ps = (agx_d11_res *)hSrc.pDrvPrivate;

        if (pd && ps && pd->magic == AGX_D11_MAGIC_RES && ps->magic == AGX_D11_MAGIC_RES && (pd->planar || ps->planar)) {
            agx_d11_box nb;

            if (ps->planar == 3 && (pd->planar == 1 || pd->planar == 2) && !DstSub) {       /* AVDDDI: a slice of a decoder array (subresource = array slice, 1 mip) */
                if (pBox) {
                    nb.left = (int32_t)pBox->left; nb.top = (int32_t)pBox->top; nb.front = (int32_t)pBox->front;
                    nb.right = (int32_t)pBox->right; nb.bottom = (int32_t)pBox->bottom; nb.back = (int32_t)pBox->back;
                }
                d11_fail(w, agx_d11_nv12_copy_dec(&w->d11, pd, DstX, DstY, ps, SrcSub, pBox ? &nb : NULL));
                return;
            }
            if (!pd->planar || !ps->planar || pd->planar == 3 || ps->planar == 3 || (whole ? 0 : (DstSub || SrcSub))) {
                agx_log("d3d11 copy: NV12 and a non-planar resource (or a subresource other than 0): dropped");
                return;
            }
            if (pBox) {
                nb.left = (int32_t)pBox->left; nb.top = (int32_t)pBox->top; nb.front = (int32_t)pBox->front;
                nb.right = (int32_t)pBox->right; nb.bottom = (int32_t)pBox->bottom; nb.back = (int32_t)pBox->back;
            }
            d11_fail(w, agx_d11_nv12_copy(&w->d11, &w->ctx, pd, DstX, DstY, ps, pBox ? &nb : NULL));
            return;
        }
    }
    if (!dr || !sr) {
        agx_d3d11_dev_error(w->dev, E_INVALIDARG);
        return;
    }
    /* REMOVAL2: D3D11 CopySubresourceRegion: an empty source box (right <= left, bottom <= top or back <= front) copies nothing.  Wine test_copy_subresource_region passes (0,0,0)-(4,4,0) for a texture
     * and (0,0,0)-(64,0,1) / (64,1,0) for a buffer and expects the destination unchanged.  A buffer copy used to take left / right alone and copied the bytes anyway */
    if (pBox && (pBox->right <= pBox->left || pBox->bottom <= pBox->top || pBox->back <= pBox->front))
        return;
    if (agx_d11_res_cpuside(dr) || agx_d11_res_cpuside(sr) || (!whole && (DstSub || SrcSub))) {         /* GG1: (COPYFMT: a subresource copy of plain linear array slices too) a CPU copy through the layouts (or a logged skip: the other side has no CPU form); never a device error */
        agx_d11_box mb;

        if (pBox) {
            mb.left = (int32_t)pBox->left; mb.top = (int32_t)pBox->top; mb.front = (int32_t)pBox->front;
            mb.right = (int32_t)pBox->right; mb.bottom = (int32_t)pBox->bottom; mb.back = (int32_t)pBox->back;
        }
        if (agx_d11_copy_mem(&w->d11, dr, DstSub, DstX, DstY, DstZ, sr, SrcSub, pBox ? &mb : NULL, whole))
            return;                                                     /* UAVFIX: 0 = a UAVTEX side whose partner has no CPU form: the regular path below */
    }
    memset(&d, 0, sizeof d);
    d.is_buffer = dr->dim == D3D10DDIRESOURCE_BUFFER;
    if (d.is_buffer) {
        d.dst_off = DstX;
        if (pBox && pBox->right > pBox->left) {
            d.src_off = (uint32_t)pBox->left;
            d.bytes = (uint32_t)(pBox->right - pBox->left);
        }
    } else {
        const int zsub = sr->cur && sr->cur->zshape && DstSub == 0;     /* GG3B: a subresource of a depth allocation of levels / layers reads back (level 0 slices) */

        if (!whole && (DstSub != 0 || (SrcSub != 0 && !zsub))) {
            agx_skip_note(AGX_SK_COPY_SUBRES);
            if (!once_sub) {
                once_sub = 1;
                agx_log("d3d11 copy: subresource %u -> %u: only mip 0 / slice 0 is copied so far, the copy is dropped", (unsigned)SrcSub, (unsigned)DstSub);
            }
            return;
        }
        d.dst_x = DstX; d.dst_y = DstY; d.dst_z = DstZ;
        if (zsub)
            d.src_sub = SrcSub;
        if (pBox) {
            d.has_box = 1;
            d.box[0] = pBox->left; d.box[1] = pBox->top; d.box[2] = pBox->front;
            d.box[3] = pBox->right; d.box[4] = pBox->bottom; d.box[5] = pBox->back;
        }
    }
    agx_d11_res_opened_format(dr, sr->dxgi_format);                /* round 22: an opened A8 surface decodes as R8 */
    agx_d11_res_opened_format(sr, dr->dxgi_format);
    (void)agx_d11_copy(&w->ctx, dr->cur, sr->cur, &d);              /* a refused copy is logged and dropped, no device error (N2.3 step 2) */
}

VOID APIENTRY agx_d3d11_pfnResourceCopy(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hDst, D3D10DDI_HRESOURCE hSrc)
{
    agx_d3d11_copy_common(hDevice, hDst, 0, 0, 0, 0, hSrc, 0, NULL, 1);
}

VOID APIENTRY agx_d3d11_pfnResourceCopyRegion(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hDst, UINT DstSub, UINT DstX, UINT DstY, UINT DstZ, D3D10DDI_HRESOURCE hSrc, UINT SrcSub,
                                              CONST D3D10_DDI_BOX *pBox, UINT CopyFlags)
{
    (void)CopyFlags;                                                /* NO_OVERWRITE / DISCARD only matter to a driver that renames */
    agx_d3d11_copy_common(hDevice, hDst, DstSub, DstX, DstY, DstZ, hSrc, SrcSub, pBox, 0);
}

/* ResolveSubresource (GG3SPEC M.2 a): with AGX_GG_MSAA the resolve of the multisample colour target of the last pass is folded into that pass (store-and-resolve); every other resolve is logged once and dropped
 * (the compute resolve is not built).  Without the bit: the stub of package 183 (agxumd_ddi11_gen.c) is what the table holds, this function is only reached with the bit */
VOID APIENTRY agx_d3d11_pfnResourceResolveSubresource(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hDst, UINT DstSub, D3D10DDI_HRESOURCE hSrc, UINT SrcSub, DXGI_FORMAT Format)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(hDevice);
    agx_d11_res *dr = agx_d11_res_of_handle(hDst), *sr = agx_d11_res_of_handle(hSrc);
    static int once_drop;

    if (!(agx_gg_bits() & AGX_GG_MSAA)) {
        agx_d3d11_stub_hit(hDevice, "d3d11.pfnResourceResolveSubresource", &once_drop, 1);
        return;
    }
    if (!w)
        return;
    if (w->ctx.pred_skip)                                           /* PREDIC */
        return;
    if (!dr || !sr) {
        agx_d3d11_dev_error(w->dev, E_INVALIDARG);
        return;
    }
    /* TYPELESS: typeless pairs resolve as the format named (both are stored as their family's member) */
    if (DstSub != 0 || SrcSub != 0 || agx_d11_resolve_msaa(&w->ctx, dr->cur, sr->cur, (uint32_t)Format) != 0) {
        agx_skip_note(AGX_SK_RESOLVE_NOFORM);
        if (!once_drop) {
            once_drop = 1;
            agx_log("d3d11 ResolveSubresource: subresource %u <- %u, format %u: not the colour target of the last pass rendered as that format, resolved into a compressed render target of the same size (no compute resolve): the resolve is dropped", (unsigned)DstSub, (unsigned)SrcSub, (unsigned)Format);
        }
    }
}

VOID APIENTRY agx_d3d11_pfnResourceConvert(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hDst, D3D10DDI_HRESOURCE hSrc)
{
    agx_d3d11_copy_common(hDevice, hDst, 0, 0, 0, 0, hSrc, 0, NULL, 1);
}

VOID APIENTRY agx_d3d11_pfnResourceConvertRegion(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hDst, UINT DstSub, UINT DstX, UINT DstY, UINT DstZ, D3D10DDI_HRESOURCE hSrc, UINT SrcSub,
                                                 CONST D3D10_DDI_BOX *pBox, UINT CopyFlags)
{
    (void)CopyFlags;
    agx_d3d11_copy_common(hDevice, hDst, DstSub, DstX, DstY, DstZ, hSrc, SrcSub, pBox, 0);
}

/* ---------------- DXGI base functions: the trivial ones ---------------- */

/* ---------------- DXGI base functions (D3D11-UMD-NOTES.md N3): thin wrappers over agxumd_d11dxgi.c ---------------- */

static agx_d3d11_wdev *agx_dxgi_wdev(DXGI_DDI_HDEVICE h, const char *what)
{
    agx_d3d11_wdev *w = (agx_d3d11_wdev *)(UINT_PTR)h;

    if (!w || w->magic != AGX_D3D11_DEVICE_MAGIC) {
        agx_log("d3d11 %s: bad device handle %p", what, (void *)(UINT_PTR)h);
        return NULL;
    }
    return w;
}

static agx_d11_res *agx_dxgi_res(DXGI_DDI_HRESOURCE h)
{
    agx_d11_res *r = (agx_d11_res *)(UINT_PTR)h;

    return (r && r->magic == AGX_D11_MAGIC_RES && r->cur) ? r : NULL;
}

/* the callback table of N3.8: thunks to the runtime's callbacks (the HRESULT of the runtime comes back unchanged) */
static int32_t agx_dxgi_thunk_setmode(void *user, uint64_t kmt_handle, uint32_t *pdfa_out)
{
    agx_d3d11_wdev *w = (agx_d3d11_wdev *)user;
    D3DDDICB_SETDISPLAYMODE cb;
    HRESULT hr;

    memset(&cb, 0, sizeof cb);
    cb.hPrimaryAllocation = (D3DKMT_HANDLE)kmt_handle;
    if (!w->kt || !w->kt->pfnSetDisplayModeCb)
        return AGX_D11_DXGI_DDI_ERR_UNSUPPORTED;
    hr = w->kt->pfnSetDisplayModeCb(w->rt_device, &cb);
    if (pdfa_out)
        *pdfa_out = cb.PrivateDriverFormatAttribute;
    return (int32_t)hr;
}

static int32_t agx_dxgi_thunk_present(void *user, const agx_d11_present_args *a)
{
    agx_d3d11_wdev *w = (agx_d3d11_wdev *)user;
    DXGIDDICB_PRESENT cb;

    memset(&cb, 0, sizeof cb);                      /* BroadcastContextCount 0, SyncIntervalOverrideValid FALSE: no override */
    cb.hSrcAllocation = (D3DKMT_HANDLE)a->src_handle;
    cb.hDstAllocation = (D3DKMT_HANDLE)a->dst_handle;
    cb.pDXGIContext = a->dxgi_ctx;                  /* DXGI's: it carries the flags and the interval into D3DKMT_PRESENT */
    cb.hContext = (HANDLE)a->ctx_os_handle;
    if (!w->dxgi_cb || !w->dxgi_cb->pfnPresentCb)
        return AGX_D11_DXGI_DDI_ERR_UNSUPPORTED;
    return (int32_t)w->dxgi_cb->pfnPresentCb(w->rt_device, &cb);
}

static agx_d11_dxgi_cb agx_dxgi_cbs(agx_d3d11_wdev *w)
{
    agx_d11_dxgi_cb cb;

    cb.set_display_mode = agx_dxgi_thunk_setmode;
    cb.present = agx_dxgi_thunk_present;
    cb.user = w;
    return cb;
}

HRESULT __stdcall agx_dxgi_pfnSetResourcePriority(DXGI_DDI_ARG_SETRESOURCEPRIORITY *a)
{
    agx_d11_res *r = a ? (agx_d11_res *)(UINT_PTR)a->hResource : NULL;

    if (r && r->magic == AGX_D11_MAGIC_RES)
        r->priority = a->Priority;                   /* stored only: nothing is evicted in phase 1 */
    return S_OK;
}

HRESULT __stdcall agx_dxgi_pfnQueryResourceResidency(DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *a)
{
    if (!a)
        return E_INVALIDARG;
    for (SIZE_T i = 0; i < a->Resources; i++)
        a->pStatus[i] = (DXGI_DDI_RESIDENCY)agx_d11_residency();   /* FULLY_RESIDENT: every identity is made resident at creation */
    return S_OK;
}

HRESULT __stdcall agx_dxgi_pfnResolveSharedResource(DXGI_DDI_ARG_RESOLVESHAREDRESOURCE *a)
{
    agx_d3d11_wdev *w;
    agx_d11_res *r;

    if (!a)
        return E_INVALIDARG;
    w = agx_dxgi_wdev(a->hDevice, "ResolveSharedResource");
    r = agx_dxgi_res(a->hResource);
    if (!w || !r)
        return S_OK;                                 /* nothing recorded yet, nothing to make visible */
    return (HRESULT)agx_d11_resolve_shared((&w->ctx), r);
}

HRESULT __stdcall agx_dxgi_pfnOfferResources1(DXGI_DDI_ARG_OFFERRESOURCES1 *a) { (void)a; return S_OK; }
HRESULT __stdcall agx_dxgi_pfnTrimResidencySet(DXGI_DDI_ARG_TRIMRESIDENCYSET *a) { (void)a; return S_OK; }

HRESULT __stdcall agx_dxgi_pfnReclaimResources(DXGI_DDI_ARG_RECLAIMRESOURCES *a)
{
    if (!a)
        return E_INVALIDARG;
    if (a->pDiscarded)
        for (UINT i = 0; i < a->Resources; i++) {
            int d = 0;

            agx_d11_reclaim_ok(1, &d);
            a->pDiscarded[i] = d ? TRUE : FALSE;
        }
    return S_OK;
}

HRESULT __stdcall agx_dxgi_pfnReclaimResources1(DXGI_DDI_ARG_RECLAIMRESOURCES1 *a)
{
    if (!a)
        return E_INVALIDARG;
    if (a->pResults)
        for (UINT i = 0; i < a->Resources; i++) {
            uint32_t v = 0;

            agx_d11_reclaim1_ok(1, &v);
            a->pResults[i] = (D3DDDI_RECLAIM_RESULT)v;
        }
    return S_OK;
}

HRESULT __stdcall agx_dxgi_pfnCheckPresentDurationSupport(DXGI_DDI_ARG_CHECKPRESENTDURATIONSUPPORT *a)
{
    uint32_t sm, lg;

    if (!a)
        return E_INVALIDARG;
    agx_d11_present_duration(&sm, &lg);              /* custom durations are unsupported: 0 / 0 */
    a->ClosestSmallerDuration = sm;
    a->ClosestLargerDuration = lg;
    return S_OK;
}

HRESULT __stdcall agx_dxgi_pfnGetGammaCaps(DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS *a)
{
    agx_d11_gamma_caps g;

    if (!a || !a->pGammaCapabilities)
        return E_INVALIDARG;
    agx_d11_gamma_caps_get(&g);                      /* DXGI's SetGammaControl reaches DxgkDdiSetGammaRamp, which agxkmd does not implement (N3.6) */
    a->pGammaCapabilities->ScaleAndOffsetSupported = g.scale_offset ? TRUE : FALSE;
    a->pGammaCapabilities->MaxConvertedValue = g.max_converted;
    a->pGammaCapabilities->MinConvertedValue = g.min_converted;
    a->pGammaCapabilities->NumGammaControlPoints = g.npoints;
    return S_OK;
}

HRESULT __stdcall agx_dxgi_pfnSetDisplayMode(DXGI_DDI_ARG_SETDISPLAYMODE *a)
{
    agx_d3d11_wdev *w;
    agx_d11_res *r;
    agx_d11_dxgi_cb cb;

    if (!a)
        return E_INVALIDARG;
    w = agx_dxgi_wdev(a->hDevice, "SetDisplayMode");
    r = agx_dxgi_res(a->hResource);
    if (!w || !r)
        return E_INVALIDARG;
    cb = agx_dxgi_cbs(w);
    return (HRESULT)agx_d11_set_display_mode((&w->ctx), r, a->SubResourceIndex, &cb);
}

HRESULT __stdcall agx_dxgi_pfnRotateResourceIdentities(DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *a)
{
    agx_d3d11_wdev *w;
    agx_d11_res *list[16], **p = list;
    UINT i;
    HRESULT hr;

    if (!a || !a->pResources || a->Resources < 2)
        return E_INVALIDARG;
    w = agx_dxgi_wdev(a->hDevice, "RotateResourceIdentities");
    if (!w)
        return E_INVALIDARG;
    if (a->Resources > 16)
        p = (agx_d11_res **)malloc(a->Resources * sizeof *p);
    if (!p)
        return E_OUTOFMEMORY;
    for (i = 0; i < a->Resources; i++) {
        p[i] = agx_dxgi_res(a->pResources[i]);
        if (!p[i]) {
            if (p != list)
                free(p);
            return E_INVALIDARG;
        }
    }
    hr = (HRESULT)agx_d11_rotate((&w->ctx), p, a->Resources);
    if (p != list)
        free(p);
    return hr;
}


/* Present / Present1 (N3.3): both end in agx_d11_present_ex */
HRESULT __stdcall agx_dxgi_pfnPresent(DXGI_DDI_ARG_PRESENT *a)
{
    agx_d3d11_wdev *w;
    agx_d11_present_in in;
    agx_d11_dxgi_cb cb;

    if (!a)
        return E_INVALIDARG;
    w = agx_dxgi_wdev(a->hDevice, "Present");
    if (!w)
        return E_INVALIDARG;
    memset(&in, 0, sizeof in);
    in.src = agx_dxgi_res(a->hSurfaceToPresent);
    in.sub = a->SrcSubResourceIndex;
    in.dst = a->hDstResource ? agx_dxgi_res(a->hDstResource) : NULL;
    in.dst_sub = a->DstSubResourceIndex;
    in.dxgi_ctx = a->pDXGIContext;
    in.flags = a->Flags.Value;
    in.interval = (uint32_t)a->FlipInterval;
    in.n_surfaces = 1;
    if (!in.src)
        return E_INVALIDARG;
    cb = agx_dxgi_cbs(w);
    return (HRESULT)agx_d11_present_ex((&w->ctx), &in, &cb);
}

HRESULT __stdcall agx_dxgi_pfnPresent1(DXGI1_6_1_DDI_ARG_PRESENT *a)
{
    agx_d3d11_wdev *w;
    agx_d11_present_in in;
    agx_d11_dxgi_cb cb;
    HRESULT hr;

    if (!a || !a->phSurfacesToPresent || a->SurfacesToPresent == 0)
        return E_INVALIDARG;
    w = agx_dxgi_wdev(a->hDevice, "Present1");
    if (!w)
        return E_INVALIDARG;
    a->BackBufferMultiplicity = 1;                   /* LDA only */
    memset(&in, 0, sizeof in);
    in.src = agx_dxgi_res(a->phSurfacesToPresent[0].hSurface);
    in.sub = a->phSurfacesToPresent[0].SubResourceIndex;
    in.dst = a->hDstResource ? agx_dxgi_res(a->hDstResource) : NULL;
    in.dst_sub = a->DstSubResourceIndex;
    in.dxgi_ctx = a->pDXGIContext;
    in.flags = a->Flags.Value;
    in.interval = (uint32_t)a->FlipInterval;
    in.rotation = (uint32_t)a->RotationHint;
    in.dirty = a->DirtyRects;
    in.n_surfaces = a->SurfacesToPresent;
    if (!in.src)
        return E_INVALIDARG;
    {   /* RIBBON-SYNC: the resources of all N surfaces, for the LOGREG line (first 8) */
        agx_d11_res *srcs[8];
        uint32_t i, n = a->SurfacesToPresent < 8 ? a->SurfacesToPresent : 8;

        for (i = 0; i < n; i++)
            srcs[i] = agx_dxgi_res(a->phSurfacesToPresent[i].hSurface);
        in.srcs = srcs;
        in.n_surfaces = a->SurfacesToPresent;
        cb = agx_dxgi_cbs(w);
        hr = (HRESULT)agx_d11_present_ex((&w->ctx), &in, &cb);
        in.srcs = NULL;
    }
    return hr;
}

/* Blt / Blt1 (N3.5) */
static HRESULT agx_dxgi_blt_common(DXGI_DDI_HDEVICE hdev, const char *what, DXGI_DDI_HRESOURCE hdst, UINT dsub, UINT dl, UINT dt, UINT dr, UINT db,
                                   DXGI_DDI_HRESOURCE hsrc, UINT ssub, int has_rect, UINT sl, UINT st, UINT sr, UINT sb, UINT flags, UINT rotate)
{
    agx_d3d11_wdev *w = agx_dxgi_wdev(hdev, what);
    agx_d11_blt_args b;

    if (!w)
        return E_INVALIDARG;
    memset(&b, 0, sizeof b);
    b.dst = agx_dxgi_res(hdst);
    b.src = agx_dxgi_res(hsrc);
    if (!b.dst || !b.src)
        return E_INVALIDARG;
    b.dst_sub = dsub;
    b.src_sub = ssub;
    b.dl = (int32_t)dl; b.dt = (int32_t)dt; b.dr = (int32_t)dr; b.db = (int32_t)db;
    b.has_src_rect = has_rect;
    b.sl = (int32_t)sl; b.st = (int32_t)st; b.sr = (int32_t)sr; b.sb = (int32_t)sb;
    b.flags = flags;
    b.rotate = rotate;
    return (HRESULT)agx_d11_blt((&w->ctx), &b);
}

HRESULT __stdcall agx_dxgi_pfnBlt(DXGI_DDI_ARG_BLT *a)
{
    if (!a)
        return E_INVALIDARG;
    return agx_dxgi_blt_common(a->hDevice, "Blt", a->hDstResource, a->DstSubresource, a->DstLeft, a->DstTop, a->DstRight, a->DstBottom, a->hSrcResource, a->SrcSubresource, 0, 0, 0, 0, 0,
                               a->Flags.Value, (UINT)a->Rotate);
}

HRESULT __stdcall agx_dxgi_pfnBlt1(DXGI_DDI_ARG_BLT1 *a)
{
    if (!a)
        return E_INVALIDARG;
    return agx_dxgi_blt_common(a->hDevice, "Blt1", a->hDstResource, a->DstSubresource, a->DstLeft, a->DstTop, a->DstRight, a->DstBottom, a->hSrcResource, a->SrcSubresource, 1, a->SrcLeft,
                               a->SrcTop, a->SrcRight, a->SrcBottom, a->Flags.Value, (UINT)a->Rotate);
}

HRESULT __stdcall agx_dxgi_pfnGetMultiplaneOverlayCaps(DXGI_DDI_ARG_GETMULTIPLANEOVERLAYCAPS *a)
{
    if (!a)
        return E_INVALIDARG;
    memset(&a->MultiplaneOverlayCaps, 0, sizeof a->MultiplaneOverlayCaps);   /* 0 planes: DXGI uses Present1 */
    return S_OK;
}

HRESULT __stdcall agx_dxgi_pfnGetMultiplaneOverlayGroupCaps(DXGI_DDI_ARG_GETMULTIPLANEOVERLAYGROUPCAPS *a)
{
    if (a)
        memset(&a->MultiplaneOverlayGroupCaps, 0, sizeof a->MultiplaneOverlayGroupCaps);
    return AGX_HR_DXGI_UNSUPPORTED;
}

HRESULT __stdcall agx_dxgi_pfnCheckMultiplaneOverlayColorSpaceSupport(DXGI_DDI_ARG_CHECKMULTIPLANEOVERLAYCOLORSPACESUPPORT *a)
{
    if (!a)
        return E_INVALIDARG;
    a->Supported = FALSE;
    return S_OK;
}
