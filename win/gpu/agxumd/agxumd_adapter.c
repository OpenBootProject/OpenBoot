// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_adapter.c - OpenAdapter12 and the adapter function table: version negotiation, caps, DDI tables,
 * device creation.  Structure follows the public compute-only sample (MIT); no code copied. */
#include <stdlib.h>
#include <string.h>
#include "agxumd_lat3.h"
#include "agxumd_ledger.h"
#include "agxumd_ddi.h"
#include "agxumd_ddi_gen.h"
#include "agxumd_kmt_win.h"
#include "agxumd_d3d11.h"
#include "agxumd_gg.h"
#include "agxumd_m2.h"
#include "agxumd_stamp.h"

static int agxumd_exe_refused(char *why, size_t cap); /* agxumd_blob_win.c */
#ifdef AGX_UMD_DEVLANE
static int agxumd_devlane_forward(const char *entry, void *pArgs, HRESULT *hr); /* agxumd_blob_win.c, DEVLANE.md */
#endif
static void agxumd_gg_init(void);                        /* agxumd_blob_win.c */

#define AGX_MAX_RT_TABLES 4

/* the runtime's table handles from FillDDITable(COMMAND_LIST_3D, num, handle); stored in the adapter side
 * block so CreateCommandList can pick one (agxumd_ddi_queue.c) */
D3D12DDI_HRTTABLE g_agx_rt_tables[AGX_MAX_RT_TABLES];
int g_agx_rt_table_valid[AGX_MAX_RT_TABLES];
const int g_agx_rt_table_count = AGX_MAX_RT_TABLES;

/* ---------------- DXGI table: every entry present, all report E_NOTIMPL (no swap chain tonight) ---------------- */
#define DXGI_STUB(NAME, ARGT) \
    static HRESULT __stdcall agx_dxgi_##NAME(ARGT *a) { (void)a; agx_stub_log("dxgi." #NAME); return E_NOTIMPL; }

DXGI_STUB(Present, DXGI_DDI_ARG_PRESENT)
DXGI_STUB(GetGammaCaps, DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS)
DXGI_STUB(SetDisplayMode, DXGI_DDI_ARG_SETDISPLAYMODE)
DXGI_STUB(SetResourcePriority, DXGI_DDI_ARG_SETRESOURCEPRIORITY)
DXGI_STUB(QueryResourceResidency, DXGI_DDI_ARG_QUERYRESOURCERESIDENCY)
DXGI_STUB(RotateResourceIdentities, DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES)
DXGI_STUB(Blt, DXGI_DDI_ARG_BLT)
DXGI_STUB(ResolveSharedResource, DXGI_DDI_ARG_RESOLVESHAREDRESOURCE)
DXGI_STUB(Blt1, DXGI_DDI_ARG_BLT1)
DXGI_STUB(OfferResources, DXGI_DDI_ARG_OFFERRESOURCES)
DXGI_STUB(ReclaimResources, DXGI_DDI_ARG_RECLAIMRESOURCES)
DXGI_STUB(GetMultiplaneOverlayCaps, DXGI_DDI_ARG_GETMULTIPLANEOVERLAYCAPS)
DXGI_STUB(GetMultiplaneOverlayGroupCaps, DXGI_DDI_ARG_GETMULTIPLANEOVERLAYGROUPCAPS)
DXGI_STUB(PresentMultiplaneOverlay, DXGI_DDI_ARG_PRESENTMULTIPLANEOVERLAY)
DXGI_STUB(Present1, DXGI_DDI_ARG_PRESENT1)
DXGI_STUB(CheckPresentDurationSupport, DXGI_DDI_ARG_CHECKPRESENTDURATIONSUPPORT)
DXGI_STUB(TrimResidencySet, DXGI_DDI_ARG_TRIMRESIDENCYSET)
DXGI_STUB(CheckMultiplaneOverlayColorSpaceSupport, DXGI_DDI_ARG_CHECKMULTIPLANEOVERLAYCOLORSPACESUPPORT)
DXGI_STUB(PresentMultiplaneOverlay1, DXGI_DDI_ARG_PRESENTMULTIPLANEOVERLAY1)

const DXGI1_4_DDI_BASE_FUNCTIONS g_agx_dxgi_ddi = {
    agx_dxgi_Present,
    agx_dxgi_GetGammaCaps,
    agx_dxgi_SetDisplayMode,
    agx_dxgi_SetResourcePriority,
    agx_dxgi_QueryResourceResidency,
    agx_dxgi_RotateResourceIdentities,
    agx_dxgi_Blt,
    agx_dxgi_ResolveSharedResource,
    agx_dxgi_Blt1,
    agx_dxgi_OfferResources,
    agx_dxgi_ReclaimResources,
    agx_dxgi_GetMultiplaneOverlayCaps,
    agx_dxgi_GetMultiplaneOverlayGroupCaps,
    NULL,                                /* pfnReserved1 */
    agx_dxgi_PresentMultiplaneOverlay,
    NULL,                                /* pfnReserved2 */
    agx_dxgi_Present1,
    agx_dxgi_CheckPresentDurationSupport,
    agx_dxgi_TrimResidencySet,
    agx_dxgi_CheckMultiplaneOverlayColorSpaceSupport,
    agx_dxgi_PresentMultiplaneOverlay1,
};

/* ---------------- adapter functions ---------------- */

static agx_adapter *adapter_from(D3D12DDI_HADAPTER h)
{
    agx_adapter *a = (agx_adapter *)h.pDrvPrivate;

    return (a && a->magic == AGX_MAGIC_ADAPTER) ? a : NULL;
}

static SIZE_T APIENTRY agx_CalcPrivateDeviceSize(D3D12DDI_HADAPTER hAdapter, CONST D3D12DDIARG_CALCPRIVATEDEVICESIZE *pArgs)
{
    (void)hAdapter;
    (void)pArgs;
    return sizeof(agx_device);
}

/* the front of a device (the D3D12 CreateDevice and the native D3D11 CreateDevice share it): blobs, packs, switches, then agx_front_create; NULL only for out of memory */
static agx_front *agx_make_front(agx_kmt *kmt)
{
    agx_front *front = NULL;

    { /* AGX UNRESOLVED(blob-source): template and shader cache are files, found by the registry or next to the DLL */
        agx_blobs b;
        agx_front_config fc;

        if (!g_agx_lat3.emit)
            g_agx_lat3.emit = agx_lat3_line;   /* PERF8: LAT3 lines of the D3D11 flush go to their own file (agxumd_log.c) */
        g_agx_ul.periodic = agx_ul_emit;   /* NATIVE-PERF S0: the ledger line while the process keeps flushing */
        agx_blobs_load(&b);
        memset(&fc, 0, sizeof fc);
        fc.tpl = b.tpl; fc.tpl_len = b.tpl_len;
        fc.shc = b.shc; fc.shc_len = b.shc_len;
        fc.log = agx_log_enabled() ? agx_front_log_cb : NULL;     /* INTEGRATION.md 028: no callback = the front never formats a log line */
        {   /* generator v1: the program packs of the manifest (the front copies the bytes) */
            agx_front_pack fp[AGX_BLOBS_MAX_PACKS];
            uint32_t i;
            unsigned clrh;

            for (i = 0; i < b.npacks; i++) {
                fp[i].vs_key = b.packs[i].vs_key;
                fp[i].ps_key = b.packs[i].ps_key;
                fp[i].data = b.packs[i].data;
                fp[i].len = b.packs[i].len;
            }
            fc.npacks = b.npacks;
            clrh = (unsigned)agx_kmt_knob("AGXUMD_CLEARHIST", "ClearHist", AGXUMD_DEF_CLEARHIST);
            if (clrh)
                agx_log("CreateDevice: ClearHist %u: dual-form packs (generic + history pass programs) for the plain%s%s class; history form: %s%s%s", clrh,
                        agx_m2_clrh_tex_pack_size ? " / textured" : "", agx_m2_clrh_idx_pack_size ? " / indexed" : "",
                        (clrh & 1) ? "rgba8 / bgra8 / bgrx8" : "none", (clrh & 3) == 3 ? " + rgba8 sRGB / bgra8 sRGB / rgb10a2" : "", (clrh & 5) == 5 ? ", textured + indexed class too" : ", plain class only");
            if (agx_m2_pack_size && fc.npacks < AGX_BLOBS_MAX_PACKS) {   /* the embedded M2 pack (agxumd_m2.h): the registry / manifest packs come first */
                fp[fc.npacks].vs_key = AGX_M2_VS_KEY;
                fp[fc.npacks].ps_key = AGX_M2_PS_KEY;
                fp[fc.npacks].data = agx_m2_pack_data;
                fp[fc.npacks].len = agx_m2_pack_size;
                if (agx_m2_clrh_pack_size && clrh) {   /* PERF.md 11.7: the dual pack (generic + history pass programs); the generator picks the form per pass (agxumd_gen1.c hist_form) */
                    fp[fc.npacks].data = agx_m2_clrh_pack_data;
                    fp[fc.npacks].len = agx_m2_clrh_pack_size;
                }
                fc.npacks++;
            }
            if (agx_m2_tex_pack_size && fc.npacks < AGX_BLOBS_MAX_PACKS) {   /* the template of the textured class (generator v2): a compiled textured pair is registered against it too */
                fp[fc.npacks].vs_key = AGX_M2_TEX_VS_KEY;
                fp[fc.npacks].ps_key = AGX_M2_TEX_PS_KEY;
                fp[fc.npacks].data = agx_m2_tex_pack_data;
                fp[fc.npacks].len = agx_m2_tex_pack_size;
                if (agx_m2_clrh_tex_pack_size && clrh) {
                    fp[fc.npacks].data = agx_m2_clrh_tex_pack_data;
                    fp[fc.npacks].len = agx_m2_clrh_tex_pack_size;
                }
                fc.npacks++;
                fc.rtc_tpl_tex_vs = AGX_M2_TEX_VS_KEY;
                fc.rtc_tpl_tex_ps = AGX_M2_TEX_PS_KEY;
            }
            if (agx_m2_depth_pack_size && fc.npacks < AGX_BLOBS_MAX_PACKS) {   /* the template of the depth class (agx-depth): a compiled pair is registered against it for a pass with a depth32_float target */
                fp[fc.npacks].vs_key = AGX_M2_DEPTH_VS_KEY;
                fp[fc.npacks].ps_key = AGX_M2_DEPTH_PS_KEY;
                fp[fc.npacks].data = agx_m2_depth_pack_data;
                fp[fc.npacks].len = agx_m2_depth_pack_size;
                fc.npacks++;
                fc.rtc_tpl_depth_vs = AGX_M2_DEPTH_VS_KEY;
                fc.rtc_tpl_depth_ps = AGX_M2_DEPTH_PS_KEY;
            }
            if (agx_m2_idx_pack_size && fc.npacks < AGX_BLOBS_MAX_PACKS) {     /* the template of the indexed class: a compiled pair is registered against it for an indexed draw */
                fp[fc.npacks].vs_key = AGX_M2_IDX_VS_KEY;
                fp[fc.npacks].ps_key = AGX_M2_IDX_PS_KEY;
                fp[fc.npacks].data = agx_m2_idx_pack_data;
                fp[fc.npacks].len = agx_m2_idx_pack_size;
                if (agx_m2_clrh_idx_pack_size && clrh) {
                    fp[fc.npacks].data = agx_m2_clrh_idx_pack_data;
                    fp[fc.npacks].len = agx_m2_clrh_idx_pack_size;
                }
                fc.npacks++;
                fc.rtc_tpl_idx_vs = AGX_M2_IDX_VS_KEY;
                fc.rtc_tpl_idx_ps = AGX_M2_IDX_PS_KEY;
            }
            if (agx_m2_load_pack_size && fc.npacks < AGX_BLOBS_MAX_PACKS) {    /* the template of the Load class (LOAD.md): a compiled pair is registered against it for a pass that loads the colour target */
                fp[fc.npacks].vs_key = AGX_M2_LOAD_VS_KEY;
                fp[fc.npacks].ps_key = AGX_M2_LOAD_PS_KEY;
                fp[fc.npacks].data = agx_m2_load_pack_data;
                fp[fc.npacks].len = agx_m2_load_pack_size;
                fc.npacks++;
                fc.rtc_tpl_load_vs = AGX_M2_LOAD_VS_KEY;
                fc.rtc_tpl_load_ps = AGX_M2_LOAD_PS_KEY;
            }
            if (agx_m2_zonly_pack_size && fc.npacks < AGX_BLOBS_MAX_PACKS) {   /* GG2SPEC A.1: the template of the zonly class (no colour target, no pixel shader), only with the support bit */
                fp[fc.npacks].vs_key = AGX_M2_ZONLY_VS_KEY;
                fp[fc.npacks].ps_key = AGX_M2_ZONLY_PS_KEY;
                fp[fc.npacks].data = agx_m2_zonly_pack_data;
                fp[fc.npacks].len = agx_m2_zonly_pack_size;
                fc.npacks++;
                fc.rtc_tpl_zonly_vs = AGX_M2_ZONLY_VS_KEY;
                fc.rtc_tpl_zonly_ps = AGX_M2_ZONLY_PS_KEY;
            }
            if (agx_gg_bits() & AGX_GG_MSAA) {   /* GG3SPEC M.2: the templates of the MSAA classes (one pack per sample count: the pass programs differ), only with the support bit */
                static const uint64_t mvs[3] = { AGX_M2_MS2_VS_KEY, AGX_M2_MS4_VS_KEY, AGX_M2_MS8_VS_KEY }, mps[3] = { AGX_M2_MS2_PS_KEY, AGX_M2_MS4_PS_KEY, AGX_M2_MS8_PS_KEY };
                unsigned mi;

                for (mi = 0; mi < 3; mi++)
                    if (agx_m2_ms_pack_size[mi] && fc.npacks < AGX_BLOBS_MAX_PACKS) {
                        fp[fc.npacks].vs_key = mvs[mi];
                        fp[fc.npacks].ps_key = mps[mi];
                        fp[fc.npacks].data = agx_m2_ms_pack_data[mi];
                        fp[fc.npacks].len = agx_m2_ms_pack_size[mi];
                        fc.npacks++;
                        fc.rtc_tpl_ms_vs[mi] = mvs[mi];
                        fc.rtc_tpl_ms_ps[mi] = mps[mi];
                    }
                {   /* G3FB I3: the 4x MSAA Load templates (Load / Store, Load / Resolve) */
                    static const uint64_t lvs[2] = { AGX_M2_MSLS_VS_KEY, AGX_M2_MSLR_VS_KEY }, lps[2] = { AGX_M2_MSLS_PS_KEY, AGX_M2_MSLR_PS_KEY };

                    for (mi = 0; mi < 2; mi++)
                        if (agx_m2_msload_pack_size[mi] && fc.npacks < AGX_BLOBS_MAX_PACKS) {
                            fp[fc.npacks].vs_key = lvs[mi];
                            fp[fc.npacks].ps_key = lps[mi];
                            fp[fc.npacks].data = agx_m2_msload_pack_data[mi];
                            fp[fc.npacks].len = agx_m2_msload_pack_size[mi];
                            fc.npacks++;
                            fc.rtc_tpl_msl_vs[mi] = lvs[mi];
                            fc.rtc_tpl_msl_ps[mi] = lps[mi];
                        }
                }
            }
            if ((agx_gg_bits() & AGX_GG_MSAA) && (agx_gg_bits() & AGX_GG_MSSTORE2) && agx_m2_x3st_pack_size && fc.npacks < AGX_BLOBS_MAX_PACKS) {   /* MSAA6 B1: Apple's x3_sar_st pass-program unit (class 64 | 16384) */
                fp[fc.npacks].vs_key = AGX_M2_X3ST_VS_KEY;
                fp[fc.npacks].ps_key = AGX_M2_X3ST_PS_KEY;
                fp[fc.npacks].data = agx_m2_x3st_pack_data;
                fp[fc.npacks].len = agx_m2_x3st_pack_size;
                fc.npacks++;
                fc.rtc_tpl_x3_vs = AGX_M2_X3ST_VS_KEY;
                fc.rtc_tpl_x3_ps = AGX_M2_X3ST_PS_KEY;
            }
            {   /* PACKS G3 / R3: the capture-derived Load templates (g4_mrt2_d32_ld behind GENGAP, the slice / 3-D plane Load behind RTVIEW); CAPIMPL3 P2: g4_psuav_noatt behind PSUAV */
                static const uint64_t vvs[4] = { AGX_M2_MRTL_VS_KEY, AGX_M2_VSL_VS_KEY, AGX_M2_V3L_VS_KEY, AGX_M2_NOATT_VS_KEY }, vps[4] = { AGX_M2_MRTL_PS_KEY, AGX_M2_VSL_PS_KEY, AGX_M2_V3L_PS_KEY, AGX_M2_NOATT_PS_KEY };
                                unsigned vi;

                for (vi = 0; vi < 4; vi++)
                    if (agx_m2_vpack_size[vi] && fc.npacks < AGX_BLOBS_MAX_PACKS) {
                        fp[fc.npacks].vs_key = vvs[vi];
                        fp[fc.npacks].ps_key = vps[vi];
                        fp[fc.npacks].data = agx_m2_vpack_data[vi];
                        fp[fc.npacks].len = agx_m2_vpack_size[vi];
                        fc.npacks++;
                        fc.rtc_tpl_vl_vs[vi] = vvs[vi];
                        fc.rtc_tpl_vl_ps[vi] = vps[vi];
                    }
            }
            fc.packs = fc.npacks ? fp : NULL;
            fc.rtc_mode = agx_shader_mode();
            fc.shader_override_dir = agx_shader_override_dir();
            if (agx_gg_bits() & AGX_GG_SHADERCACHE)
                agx_shader_disk_cache(&fc.shader_cache_dir, &fc.shader_cache_fallback, &fc.shader_cache_cap);
            fc.rtc_tpl_vs = AGX_M2_VS_KEY;           /* the embedded M2 pack is the template of the plain triangle class: compiled records replace its own */
            fc.rtc_tpl_ps = AGX_M2_PS_KEY;
            front = agx_front_create(kmt, &fc);        /* copies the bytes */
        }
        agx_blobs_free(&b);
        if (front && agx_m2_pack_size && agx_front_add_implicit_vb(front, AGX_M2_VS_KEY, agx_m2_vb_words, AGX_M2_VB_BYTES, AGX_M2_VB_STRIDE) != AGX_FRONT_OK)
            agx_log("CreateDevice: the implicit vertex buffer of the M2 pack could not be made");
    }
    return front;
}

static HRESULT APIENTRY agx_CreateDevice(D3D12DDI_HADAPTER hAdapter, CONST D3D12DDIARG_CREATEDEVICE_0003 *pArgs)
{
    agx_adapter *a = adapter_from(hAdapter);
    agx_device *d;
    agx_kmt_win_args ka;

    if (!a || !pArgs || !pArgs->hDrvDevice.pDrvPrivate)
        return E_INVALIDARG;
    if (pArgs->Interface != AGX_DDI_INTERFACE) {
        agx_log("CreateDevice: runtime picked interface 0x%x, this driver reports only 0x%x", pArgs->Interface, (UINT)AGX_DDI_INTERFACE);
        return E_INVALIDARG;
    }
    d = (agx_device *)pArgs->hDrvDevice.pDrvPrivate;
    memset(d, 0, sizeof *d);
    d->magic = AGX_MAGIC_DEVICE;
    d->adapter = a;
    d->hRTDevice = pArgs->hRTDevice;
    d->kt = pArgs->pKTCallbacks;
    d->um = pArgs->p12UMCallbacks_0050;
    d->interface_version = pArgs->Interface;
    memset(&ka, 0, sizeof ka);   /* d3d11 = 0: the D3D12 core-layer table */
    ka.hRTDevice = pArgs->hRTDevice;
    ka.hRTAdapter = a->hRTAdapter;   /* PERF.md section 13: the escape callback's handle */
    ka.kt = d->kt;
    ka.um = d->um;
    d->kmt = agx_kmt_win_open(&ka);
    if (!d->kmt) {
        agx_log("CreateDevice: kernel interface (paging queue) failed");
        d->magic = 0;
        return E_FAIL;
    }
    d->front = agx_make_front(d->kmt);
    if (!d->front) {
        agx_log("CreateDevice: out of memory");
        agx_kmt_close(d->kmt);
        d->kmt = NULL;
        d->magic = 0;
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

static VOID APIENTRY agx_DestroyDevice(D3D12DDI_HDEVICE hDevice)
{
    agx_device *d = (agx_device *)hDevice.pDrvPrivate;

    if (!d || d->magic != AGX_MAGIC_DEVICE)
        return;
    agx_skip_emit();
    if (d->dropped_submits)
        agx_log("device destroyed; %ld command lists were not submitted (refused or not generated)", (long)d->dropped_submits);
    agx_front_destroy(d->front);                     /* releases the pass memory through the kmt: before it is closed */
    d->front = NULL;
    agx_kmt_close(d->kmt);
    d->kmt = NULL;
    d->magic = 0;
    agx_log_flush();
}

static HRESULT APIENTRY agx_CloseAdapter(D3D12DDI_HADAPTER hAdapter)
{
    agx_adapter *a = adapter_from(hAdapter);

    if (!a)
        return E_INVALIDARG;
    a->magic = 0;
    free(a);
    agx_log_flush();
    return S_OK;
}

static const UINT64 g_supported_versions[] = { AGX_DDI_SUPPORTED };

static HRESULT APIENTRY agx_GetSupportedVersions(D3D12DDI_HADAPTER hAdapter, UINT32 *puEntries, UINT64 *pVersions)
{
    UINT32 n = (UINT32)(sizeof g_supported_versions / sizeof g_supported_versions[0]);

    (void)hAdapter;
    if (!puEntries)
        return E_INVALIDARG;
    if (pVersions && *puEntries < n)
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    *puEntries = n;
    if (pVersions)
        memcpy(pVersions, g_supported_versions, sizeof g_supported_versions);
    return S_OK;
}

static HRESULT APIENTRY agx_GetCaps(D3D12DDI_HADAPTER hAdapter, CONST D3D12DDIARG_GETCAPS *pCaps)
{
    HRESULT hr = S_OK;

    (void)hAdapter;
    if (!pCaps || !pCaps->pData)
        return E_INVALIDARG;
    {   /* every question the runtime asks is logged once with its size: the first hardware run reads this list against M2-PREP.md section 1 */
        static volatile LONG seen[16];
        UINT t = (UINT)pCaps->Type;
        LONG bit = 1L << (t & 31), *w = (LONG *)&seen[(t >> 5) & 15];

        if (!(InterlockedOr(w, bit) & bit))
            agx_log("GetCaps: type %u datasize %u", t, (UINT)pCaps->DataSize);
    }

    /* Every value below is a first guess for "a small tile-based GPU behind FL 11_0 / resource binding tier 1";
     * none of it is measured. Each OPEN is repeated in UMD-REPORT.md. */
    switch (pCaps->Type) {
    case D3D12DDICAPS_TYPE_TEXTURE_LAYOUT:
    case D3D12DDICAPS_TYPE_0022_TEXTURE_LAYOUT: {
        D3D12DDI_TEXTURE_LAYOUT_CAPS_0026 *c = (D3D12DDI_TEXTURE_LAYOUT_CAPS_0026 *)pCaps->pData;

        if (pCaps->DataSize != sizeof *c)
            return E_UNEXPECTED;
        c->DeviceDependentLayoutCount = 0;
        c->DeviceDependentSwizzleCount = 0;
        c->Supports64KStandardSwizzle = FALSE;
        c->SupportsRowMajorTexture = TRUE;          /* OPEN(the hardware wants tiled/twiddled targets; linear is v1) */
        c->IndexableSwizzlePatterns = FALSE;
        break;
    }
    case D3D12DDICAPS_TYPE_3DPIPELINESUPPORT:
        if (pCaps->DataSize != sizeof(D3D12DDI_3DPIPELINELEVEL))
            return E_UNEXPECTED;
        *(D3D12DDI_3DPIPELINELEVEL *)pCaps->pData = D3D12DDI_3DPIPELINELEVEL_11_0;   /* OPEN(feature level the hardware really meets) */
        break;
    case D3D12DDICAPS_TYPE_SHADER: {
        D3D12DDI_SHADER_CAPS_0042 *c = (D3D12DDI_SHADER_CAPS_0042 *)pCaps->pData;

        if (pCaps->DataSize != sizeof *c)
            return E_UNEXPECTED;
        memset(c, 0, sizeof *c);
        c->MinPrecision = D3D12DDI_SHADER_MIN_PRECISION_NONE;
        c->WaveLaneCountMin = 4;
        c->WaveLaneCountMax = 4;
        c->TotalLaneCount = 4;
        break;
    }
    case D3D12DDICAPS_TYPE_D3D12_OPTIONS: {
        D3D12DDI_D3D12_OPTIONS_DATA_0052 *o = (D3D12DDI_D3D12_OPTIONS_DATA_0052 *)pCaps->pData;

        if (pCaps->DataSize != sizeof *o)
            return E_UNEXPECTED;
        memset(o, 0, sizeof *o);
        o->ResourceBindingTier = D3D12DDI_RESOURCE_BINDING_TIER_1;
        o->ConservativeRasterizationTier = D3D12DDI_CONSERVATIVE_RASTERIZATION_TIER_NOT_SUPPORTED;
        o->TiledResourcesTier = D3D12DDI_TILED_RESOURCES_TIER_NOT_SUPPORTED;
        o->CrossNodeSharingTier = D3D12DDI_CROSS_NODE_SHARING_TIER_NOT_SUPPORTED;
        o->ResourceHeapTier = D3D12DDI_RESOURCE_HEAP_TIER_1;
        o->ProgrammableSamplePositionsTier = D3D12DDI_PROGRAMMABLE_SAMPLE_POSITIONS_TIER_NOT_SUPPORTED;
        /* D3D11-PATH D.27: the runtime validates ID3D12GraphicsCommandList2::WriteBufferImmediate against these flags (D3D12_OPTIONS3.WriteBufferImmediateSupportFlags) and puts the list in
         * the error state when the list's type is not in them: Close then returns E_INVALIDARG (dd_wbi on 104: `Close hr=0x80070057`, also alone; the host gate calls the DDI directly and passed).
         * The DDI is served for every list type (agx_list3d_pfnWriteBufferImmediate: CPU writes ordered after the list's earlier GPU work), and a DIRECT queue carries 3D | COMPUTE | COPY */
        o->WriteBufferImmediateQueueFlags = (D3D12DDI_COMMAND_QUEUE_FLAGS)(D3D12DDI_COMMAND_QUEUE_FLAG_3D | D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE | D3D12DDI_COMMAND_QUEUE_FLAG_COPY);
        o->ViewInstancingTier = D3D12DDI_VIEW_INSTANCING_TIER_NOT_SUPPORTED;
        break;
    }
    case D3D12DDICAPS_TYPE_ARCHITECTURE_INFO: {
        D3D12DDI_ARCHITECTURE_INFO_DATA *c = (D3D12DDI_ARCHITECTURE_INFO_DATA *)pCaps->pData;

        if (pCaps->DataSize != sizeof *c)
            return E_UNEXPECTED;
        c->TileBasedDeferredRenderer = TRUE;        /* the GPU is a tiler: TA job + 3D job per pass */
        break;
    }
    case D3D12DDICAPS_TYPE_0011_SHADER_MODELS: {
        D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 *c = (D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 *)pCaps->pData;
        static const D3D12DDI_SHADER_MODEL models[] = { D3D12DDI_SHADER_MODEL_5_1_RELEASE_0011, D3D12DDI_SHADER_MODEL_6_0_RELEASE_0011 };

        if (pCaps->DataSize < sizeof *c || !c->pNumShaderModelsSupported)
            return E_UNEXPECTED;
        if (c->pShaderModelsSupported)
            memcpy(c->pShaderModelsSupported, models, sizeof models);
        *c->pNumShaderModelsSupported = (UINT)(sizeof models / sizeof models[0]);
        break;
    }
    case D3D12DDICAPS_TYPE_0023_UMD_BASED_COMMAND_QUEUE_PRIORITY: {
        D3D12DDICAPS_UMD_BASED_COMMAND_QUEUE_PRIORITY_DATA_0023 *c = (D3D12DDICAPS_UMD_BASED_COMMAND_QUEUE_PRIORITY_DATA_0023 *)pCaps->pData;

        if (pCaps->DataSize < sizeof *c)
            return E_UNEXPECTED;
        c->SupportedQueueFlagsForGlobalRealtimeQueues = D3D12DDI_COMMAND_QUEUE_FLAG_NONE;
        break;
    }
    case D3D12DDICAPS_TYPE_MEMORY_ARCHITECTURE: {
        D3D12DDI_MEMORY_ARCHITECTURE_CAPS_0041 *c = (D3D12DDI_MEMORY_ARCHITECTURE_CAPS_0041 *)pCaps->pData;

        if (pCaps->DataSize != sizeof *c)
            return E_UNEXPECTED;
        memset(c, 0, sizeof *c);
        c->UMA = TRUE;
        c->IOCoherent = FALSE;                      /* OPEN(CPU/GPU coherence of the unified memory) */
        c->CacheCoherent = FALSE;
        c->HeapSerializationTier = D3D12DDI_HEAP_SERIALIZATION_TIER_0041_0;
        c->ResourceSerializationTier = D3D12DDI_RESOURCE_SERIALIZATION_TIER_0041_0;
        break;
    }
    case D3D12DDICAPS_TYPE_TEXTURE_LAYOUT_SETS: {
        const UINT *info = (const UINT *)pCaps->pInfo;

        if (!info)
            return E_INVALIDARG;
        if (info[0] == D3D12DDI_TL_ROW_MAJOR && info[1] == D3D12DDI_FUNCUNIT_COMBINED) {
            D3D12DDI_ROW_MAJOR_LAYOUT_CAPS *c = (D3D12DDI_ROW_MAJOR_LAYOUT_CAPS *)pCaps->pData;

            if (pCaps->DataSize != sizeof *c)
                return E_UNEXPECTED;
            memset(c, 0, sizeof *c);
            c->SubCaps[0].MaxElementSize = 16;
            c->SubCaps[0].BaseOffsetAlignment = 64;   /* OPEN(alignments the hardware needs for linear targets) */
            c->SubCaps[0].PitchAlignment = 64;
            c->SubCaps[0].DepthPitchAlignment = 64;
            c->Flags = D3D12DDI_ROW_MAJOR_LAYOUT_FLAG_NONE;
        } else {
            hr = E_NOTIMPL;
        }
        break;
    }
    case D3D12DDICAPS_TYPE_0022_CPU_PAGE_TABLE_FALSE_POSITIVES:
        if (pCaps->DataSize != sizeof(D3D12DDI_COMMAND_QUEUE_FLAGS))
            return E_UNEXPECTED;
        *(D3D12DDI_COMMAND_QUEUE_FLAGS *)pCaps->pData = D3D12DDI_COMMAND_QUEUE_FLAG_NONE;   /* OPEN(meaning unclear in the docs) */
        break;
    case D3D12DDICAPS_TYPE_GPUVA_CAPS: {
        D3D12DDI_GPUVA_CAPS_0004 *c = (D3D12DDI_GPUVA_CAPS_0004 *)pCaps->pData;

        if (pCaps->DataSize != sizeof *c)
            return E_UNEXPECTED;
        c->MaxGPUVirtualAddressBitsPerResource = 36;   /* OPEN(size of the user half of the UAT address space) */
        break;
    }
    case D3D12DDICAPS_TYPE_0050_HARDWARE_SCHEDULING_CAPS: {
        D3D12DDICAPS_HARDWARE_SCHEDULING_CAPS_0050 *c = (D3D12DDICAPS_HARDWARE_SCHEDULING_CAPS_0050 *)pCaps->pData;

        if (pCaps->DataSize < sizeof *c)
            return E_UNEXPECTED;
        c->ComputeQueuesPer3DQueue = 0;
        break;
    }
    case D3D12DDICAPS_TYPE_0030_PROTECTED_RESOURCE_SESSION_SUPPORT: {     /* asked from DDI 0030 on: protected sessions are not supported (zero = "not supported", a valid answer) */
        D3D12DDI_PROTECTED_RESOURCE_SESSION_SUPPORT_DATA_0030 *c = (D3D12DDI_PROTECTED_RESOURCE_SESSION_SUPPORT_DATA_0030 *)pCaps->pData;

        if (pCaps->DataSize != sizeof *c)
            return E_UNEXPECTED;
        c->Support = D3D12DDI_PROTECTED_RESOURCE_SESSION_SUPPORT_FLAG_0030_NONE;
        break;
    }
    case D3D12DDICAPS_TYPE_0033_ADAPTER_COMPUTE_ONLY:                      /* no structure in the header; BOOL FALSE: a graphics adapter (zero-filled, whatever the size) */
        memset(pCaps->pData, 0, pCaps->DataSize);
        break;
    case D3D12DDICAPS_TYPE_EXECUTECOMMANDLISTS_PARALLELISM:                /* BOOL (0061+, not asked at 0052; answered anyway) */
        if (pCaps->DataSize != sizeof(BOOL))
            return E_UNEXPECTED;
        *(BOOL *)pCaps->pData = FALSE;
        break;
    case (D3D12DDICAPS_TYPE)1071:                                          /* D3D11-PATH D.27: D3D12DDICAPS_TYPE_0073_SUPPORT_BATCHED_MARKERS, pData = BOOL (82 asks per 30 s from dwm on 104) */
        if (pCaps->DataSize != sizeof(BOOL))
            return E_UNEXPECTED;
        *(BOOL *)pCaps->pData = FALSE;
        break;
    case (D3D12DDICAPS_TYPE)1074: {                                        /* D3D11-PATH D.27: D3D12DDICAPS_TYPE_0081_3DPIPELINESUPPORT1 (82 asks per 30 s from dwm on 104): the input is the highest level the runtime
                                                                            * knows, the output the driver's maximum: the 11_0 of D3D12DDICAPS_TYPE_3DPIPELINESUPPORT above, never above the input */
        struct { D3D12DDI_3DPIPELINELEVEL HighestRuntimeSupportedFeatureLevel, MaximumDriverSupportedFeatureLevel; } *c = pCaps->pData;   /* D3D12DDI_3DPIPELINESUPPORT1_DATA_0081 */

        if (pCaps->DataSize != sizeof *c)
            return E_UNEXPECTED;
        c->MaximumDriverSupportedFeatureLevel = c->HighestRuntimeSupportedFeatureLevel < D3D12DDI_3DPIPELINELEVEL_11_0 ? c->HighestRuntimeSupportedFeatureLevel : D3D12DDI_3DPIPELINELEVEL_11_0;
        break;
    }
    case D3D12DDICAPS_TYPE_TEXTURE_LAYOUT1:                                /* deprecated by 0022_TEXTURE_LAYOUT, answered there; the runtime falls back on E_NOTIMPL */
    case D3D12DDICAPS_TYPE_SWIZZLE_PATTERN:
    case D3D12DDICAPS_TYPE_0022_SWIZZLE_PATTERN:                           /* DeviceDependentSwizzleCount is 0: never asked */
    default:
        agx_log("GetCaps: type %u not implemented (E_NOTIMPL)", (UINT)pCaps->Type);
        hr = E_NOTIMPL;
        break;
    }
    return hr;
}

static HRESULT APIENTRY agx_GetOptionalDdiTables(D3D12DDI_HADAPTER hAdapter, UINT32 *puEntries, D3D12DDI_TABLE_REQUEST *pRequests)
{
    (void)hAdapter;
    (void)pRequests;
    if (!puEntries)
        return E_INVALIDARG;
    *puEntries = 0;
    return S_OK;
}

static HRESULT APIENTRY agx_FillDdiTable(D3D12DDI_HADAPTER hAdapter, D3D12DDI_TABLE_TYPE tableType, VOID *pTable, SIZE_T tableSize, UINT tableNum, D3D12DDI_HRTTABLE hTable)
{
    (void)hAdapter;
    if (!pTable)
        return E_INVALIDARG;
    switch (tableType) {
    case D3D12DDI_TABLE_TYPE_DEVICE_CORE:
        if (tableSize < sizeof g_agx_device_ddi)
            return E_INVALIDARG;
        memcpy(pTable, &g_agx_device_ddi, sizeof g_agx_device_ddi);
        return S_OK;
    case D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D:
        if (tableSize < sizeof g_agx_list3d_ddi || tableNum >= AGX_MAX_RT_TABLES)
            return E_INVALIDARG;
        memcpy(pTable, &g_agx_list3d_ddi, sizeof g_agx_list3d_ddi);
        g_agx_rt_tables[tableNum] = hTable;
        g_agx_rt_table_valid[tableNum] = 1;
        return S_OK;
    case D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D:
        if (tableSize < sizeof g_agx_queue_ddi)
            return E_INVALIDARG;
        memcpy(pTable, &g_agx_queue_ddi, sizeof g_agx_queue_ddi);
        return S_OK;
    case D3D12DDI_TABLE_TYPE_DXGI:
        if (tableSize < sizeof g_agx_dxgi_ddi)
            return E_INVALIDARG;
        memcpy(pTable, &g_agx_dxgi_ddi, sizeof g_agx_dxgi_ddi);
        return S_OK;
    case D3D12DDI_TABLE_TYPE_0020_EXTENDED_FEATURES:
        /* 0020 has three entries, 0021 adds SetExtendedFeatureCallbacks: fill what the runtime has room for */
        if (tableSize < sizeof(D3D12DDI_EXTENDED_FEATURES_FUNCS_0020))
            return E_INVALIDARG;
        memcpy(pTable, &g_agx_extfeat_ddi, tableSize < sizeof g_agx_extfeat_ddi ? tableSize : sizeof g_agx_extfeat_ddi);
        return S_OK;
    default: {
        const HRESULT vh = agx_video_fill_table(tableType, pTable, tableSize, hTable);   /* VIDEO.md step 2: the video tables (S_FALSE = not one of them, or the switch Video is 0) */

        if (vh != S_FALSE) {
            agx_log("FillDdiTable: video table type %d size %u num %u: 0x%08lx", (int)tableType, (UINT)tableSize, tableNum, (unsigned long)vh);
            return vh;
        }
        agx_log("FillDdiTable: table type %d not provided", (int)tableType);
        return E_UNEXPECTED;
    }
    }
}

static uint64_t agx_qpc_now(void)
{
    LARGE_INTEGER c;

    QueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart;
}

__declspec(dllexport) HRESULT APIENTRY OpenAdapter12(D3D12DDIARG_OPENADAPTER *pArgs)
{
    agx_adapter *a;
    char why[512];

    if (!pArgs || !pArgs->pAdapterFuncs || !pArgs->pAdapterCallbacks)
        return E_INVALIDARG;
    agx_log("%s", agxumd_build_stamp);
    if (agxumd_check_stamp(why, sizeof why)) {
        agx_log("OpenAdapter12 refused: %s", why);
        return E_FAIL;
    }
    if (agxumd_exe_refused(why, sizeof why)) {
        agx_log("OpenAdapter12 refused: %s", why);
        return E_FAIL;
    }
#ifdef AGX_UMD_DEVLANE
    {
        HRESULT fwd;

        if (agxumd_devlane_forward("OpenAdapter12", pArgs, &fwd))
            return fwd;
    }
#endif
    agxumd_gg_init();
    {
        LARGE_INTEGER fq;

        if (QueryPerformanceFrequency(&fq) && fq.QuadPart > 0)
            agx_query_set_clock(agx_qpc_now, (uint64_t)fq.QuadPart);        /* the GPU clock the KMD calibrates (CalibrateGpuClock) is this counter */
    }
    agx_kmt_win_display_caps();   /* PRIMARYLOSS.md: d3d12core's ALLOW_DISPLAY gate inputs, once per process */
    a = (agx_adapter *)calloc(1, sizeof *a);
    if (!a)
        return E_OUTOFMEMORY;
    a->magic = AGX_MAGIC_ADAPTER;
    a->hRTAdapter = pArgs->hRTAdapter;
    a->cb = pArgs->pAdapterCallbacks;

    /* OPEN(UMDRIVERPRIVATE: the sample queries the KMD through pfnQueryAdapterInfoCb here; agxkmd has no
     * UMDRIVERPRIVATE answer defined yet, so nothing is queried) */
    pArgs->pAdapterFuncs->pfnCalcPrivateDeviceSize = agx_CalcPrivateDeviceSize;
    pArgs->pAdapterFuncs->pfnCreateDevice = agx_CreateDevice;
    pArgs->pAdapterFuncs->pfnCloseAdapter = agx_CloseAdapter;
    pArgs->pAdapterFuncs->pfnGetSupportedVersions = agx_GetSupportedVersions;
    pArgs->pAdapterFuncs->pfnGetCaps = agx_GetCaps;
    pArgs->pAdapterFuncs->pfnGetOptionalDDITables = agx_GetOptionalDdiTables;
    pArgs->pAdapterFuncs->pfnFillDDITable = agx_FillDdiTable;
    pArgs->pAdapterFuncs->pfnDestroyDevice = agx_DestroyDevice;
    pArgs->hAdapter.pDrvPrivate = a;
    return S_OK;
}
