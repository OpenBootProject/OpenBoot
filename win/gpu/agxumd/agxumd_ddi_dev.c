// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_ddi_dev.c - device-table DDI: fixed-function state objects, shaders, PSO, root signature,
 * descriptor heaps and RTVs, heaps and committed resources, residency, allocation queries.
 * Object lifetime model: the runtime allocates the private block (size from pfnCalcPrivate*), we construct
 * in place on Create and tear down in place on Destroy. */
#include <stdlib.h>
#include <string.h>
#include "agxumd_ddi.h"
#include "agxumd_m2.h"
#include "agxumd_ddi_gen.h"
#include "agxumd_kmt_win.h"   /* PRIMARYLOSS.md: g_agx_primary_in, agxumd_primary.h */

#define PAGE AGX_GPU_PAGE_SIZE
#define ALIGN_UP(v, a) (((v) + (a) - 1) & ~((UINT64)(a) - 1))
#define MIN_RESOURCE_ALIGN 0x10000u        /* D3D12 default placement alignment (64 KiB), a multiple of the 16 KiB GPU page */

agx_device *agx_device_from_handle(D3D12DDI_HDEVICE h)
{
    agx_device *d = (agx_device *)h.pDrvPrivate;

    return (d && d->magic == AGX_MAGIC_DEVICE) ? d : NULL;
}

/* ---------------- format / multisample queries ---------------- */

AGX_STATIC_ASSERT(AGX_FSUP_SHADER_SAMPLE == D3D12DDI_FORMAT_SUPPORT_SHADER_SAMPLE && AGX_FSUP_RENDERTARGET == D3D12DDI_FORMAT_SUPPORT_RENDERTARGET &&
                  AGX_FSUP_VERTEX_BUFFER == D3D12DDI_FORMAT_SUPPORT_VERTEX_BUFFER && AGX_FSUP_DISPLAY == D3D12DDI_FORMAT_SUPPORT_DISPLAY &&
                  AGX_FSUP_BLENDABLE == D3D12DDI_FORMAT_SUPPORT_BLENDABLE, format_support_bits);
AGX_STATIC_ASSERT(AGX_FSUP_VP_INPUT == D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT && AGX_FSUP_VP_OUTPUT == D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_OUTPUT &&
                  AGX_FSUP_DECODER_OUTPUT == D3D12DDI_FORMAT_SUPPORT_DECODER_OUTPUT, format_support_video_bits);
AGX_STATIC_ASSERT((UINT)D3D12DDI_RD_BUFFER == AGX_UAVDIM_BUFFER && (UINT)D3D12DDI_RD_TEXTURE2D == AGX_UAVDIM_TEXTURE2D && (UINT)D3D12DDI_RD_TEXTURE3D == AGX_UAVDIM_TEXTURE3D, uav_dimension_values);
AGX_STATIC_ASSERT((UINT)D3D12DDI_QUERY_TYPE_TIMESTAMP == AGX_QTYPE_TIMESTAMP && (UINT)D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS1 == AGX_QTYPE_PIPELINE_STATS1 &&
                  (UINT)D3D12DDI_QUERY_TYPE_SO_STATISTICS_STREAM3 == AGX_QTYPE_SO_STATS_3, query_type_values);
AGX_STATIC_ASSERT(sizeof(D3D12DDI_QUERY_DATA_PIPELINE_STATISTICS) == 11 * 8, pipeline_statistics_size);

/* the caps of the formats D3D11On12 / DWM ask for are decided in agx_format_support (agxumd_d3d11.c, host-tested): only what the texture and render-target paths do */
VOID APIENTRY agx_device_pfnCheckFormatSupport(D3D12DDI_HDEVICE hDevice, DXGI_FORMAT Format, UINT *pFormatSupport)
{
    (void)hDevice;
    if (pFormatSupport) {
        *pFormatSupport = agx_format_support((uint32_t)Format);
        if (!agx_video_decode_enabled())   /* AVD-WDDM.md B2: the NV12 decoder output only while the H.264 profile is reported (VideoDecode on) */
            *pFormatSupport &= ~(UINT)D3D12DDI_FORMAT_SUPPORT_DECODER_OUTPUT;
    }
}

VOID APIENTRY agx_device_pfnCheckMultisampleQualityLevels(D3D12DDI_HDEVICE hDevice, DXGI_FORMAT Format, UINT SampleCount,
                                                          D3D12DDI_MULTISAMPLE_QUALITY_LEVEL_FLAGS Flags, UINT *pNumQualityLevels)
{
    (void)hDevice;
    (void)Flags;
    if (!pNumQualityLevels)
        return;
    *pNumQualityLevels = (SampleCount == 1 && (agx_gen1_rt_format((uint32_t)Format) != NULL || agx_gen1_zs_class((uint32_t)Format) != 0)) ? 1 : 0;   /* D32_FLOAT / the depth32 + stencil8 formats: the depth planes of the generator */
}

/* ---------------- fixed-function state objects: keep a copy of the description ---------------- */

#define STATE_FUNCS(NAME, DESC, HANDLE, CALC, CREATE, DESTROY)                                              \
    SIZE_T APIENTRY agx_device_pfnCalcPrivate##CALC(D3D12DDI_HDEVICE h, CONST DESC *d)                      \
    {                                                                                                       \
        (void)h; (void)d;                                                                                   \
        return ALIGN_UP(sizeof(agx_state_obj), 16) + sizeof(DESC);                                          \
    }                                                                                                       \
    VOID APIENTRY agx_device_pfn##CREATE(D3D12DDI_HDEVICE h, CONST DESC *d, HANDLE o)                       \
    {                                                                                                       \
        agx_state_obj *s = (agx_state_obj *)o.pDrvPrivate;                                                  \
        (void)h;                                                                                            \
        s->magic = AGX_MAGIC_STATE;                                                                         \
        s->size = sizeof(DESC);                                                                             \
        memcpy((uint8_t *)s + ALIGN_UP(sizeof(agx_state_obj), 16), d, sizeof(DESC));                        \
    }                                                                                                       \
    VOID APIENTRY agx_device_pfn##DESTROY(D3D12DDI_HDEVICE h, HANDLE o)                                     \
    {                                                                                                       \
        agx_state_obj *s = (agx_state_obj *)o.pDrvPrivate;                                                  \
        (void)h;                                                                                            \
        if (s)                                                                                              \
            s->magic = 0;                                                                                   \
    }

STATE_FUNCS(blend, D3D12DDI_BLEND_DESC_0010, D3D12DDI_HBLENDSTATE, BlendStateSize, CreateBlendState, DestroyBlendState)
STATE_FUNCS(depth, D3D12DDI_DEPTH_STENCIL_DESC_0025, D3D12DDI_HDEPTHSTENCILSTATE, DepthStencilStateSize, CreateDepthStencilState, DestroyDepthStencilState)
STATE_FUNCS(raster, D3D12DDI_RASTERIZER_DESC_0010, D3D12DDI_HRASTERIZERSTATE, RasterizerStateSize, CreateRasterizerState, DestroyRasterizerState)

SIZE_T APIENTRY agx_device_pfnCalcPrivateElementLayoutSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *a)
{
    (void)h;
    return ALIGN_UP(sizeof(agx_state_obj), 16) + (SIZE_T)a->NumElements * sizeof(D3D12DDIARG_INPUT_ELEMENT_DESC);
}

VOID APIENTRY agx_device_pfnCreateElementLayout(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *a, D3D12DDI_HELEMENTLAYOUT o)
{
    agx_state_obj *s = (agx_state_obj *)o.pDrvPrivate;

    (void)h;
    s->magic = AGX_MAGIC_STATE;
    s->size = a->NumElements * (UINT)sizeof(D3D12DDIARG_INPUT_ELEMENT_DESC);
    if (a->NumElements)
        memcpy((uint8_t *)s + ALIGN_UP(sizeof(agx_state_obj), 16), a->pVertexElements, s->size);
}

VOID APIENTRY agx_device_pfnDestroyElementLayout(D3D12DDI_HDEVICE h, D3D12DDI_HELEMENTLAYOUT o)
{
    agx_state_obj *s = (agx_state_obj *)o.pDrvPrivate;

    (void)h;
    if (s)
        s->magic = 0;
}

/* ---------------- shaders ---------------- */

SIZE_T APIENTRY agx_device_pfnCalcPrivateShaderSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_SHADER_0026 *a)
{
    (void)h;
    (void)a;
    return sizeof(agx_shader);
}

static void create_shader(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_SHADER_0026 *a, D3D12DDI_HSHADER o, agx_shader_stage stage)
{
    agx_device *d = agx_device_from_handle(h);
    agx_shader *s = (agx_shader *)o.pDrvPrivate;
    int rc;

    memset(s, 0, sizeof *s);
    s->dev = d;
    if (!d || !a || !a->pShaderCode) {
        agx_set_device_error(d, E_INVALIDARG);
        return;
    }
    /* the hash of the exact bytes the runtime handed over is looked up in the shader cache (agxumd_front.c); a miss logs the hash and fails the create */
    {
        size_t clen = 0;
        const unsigned char *cont = agx_m2_restore_container(a->pShaderCode, &clen);

        if (cont)
            agx_log("CreateShader: the runtime handed a bare DXIL program; the container of the M2 sample behind it is used (%zu bytes)", clen);
        agx_dxbc_sigs sigs, *ps = NULL;

        /* a tokenised SM4/SM5 program comes with its signatures (D3D12DDIARG_STAGE_IO_SIGNATURES; layout of D3D12DDIARG_SIGNATURE_ENTRY_0012 = agx_dxbc_sig_entry) */
        if (a->IOSignatures.Standard) {
            const D3D12DDIARG_STAGE_IO_SIGNATURES *io = a->IOSignatures.Standard;

            memset(&sigs, 0, sizeof sigs);
            sigs.in = (const agx_dxbc_sig_entry *)io->pInputSignature;
            sigs.nin = io->NumInputSignatureEntries;
            sigs.out = (const agx_dxbc_sig_entry *)io->pOutputSignature;
            sigs.nout = io->NumOutputSignatureEntries;
            ps = &sigs;
        }
        rc = agx_front_shader_create_sig(d->front, stage, cont ? (const void *)cont : (const void *)a->pShaderCode, 0, ps, &s->fs);
    }
    if (rc != AGX_FRONT_OK) {
        agx_set_device_error(d, rc == AGX_FRONT_E_NOMEM ? E_OUTOFMEMORY : rc == AGX_FRONT_E_BYTES ? E_INVALIDARG : E_NOTIMPL);
        return;
    }
    s->magic = AGX_MAGIC_SHADER;
}

VOID APIENTRY agx_device_pfnCreateVertexShader(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_SHADER_0026 *a, D3D12DDI_HSHADER o)
{
    create_shader(h, a, o, AGX_STAGE_VERTEX);
}

VOID APIENTRY agx_device_pfnCreatePixelShader(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_SHADER_0026 *a, D3D12DDI_HSHADER o)
{
    create_shader(h, a, o, AGX_STAGE_PIXEL);
}

/* The runtime builds compute shaders (and compute pipelines) of its own while D3D12CreateDevice runs; the object has to exist.  The bytes are kept (the pipeline compiles them: COMPUTE.md); a shader whose bytes are
 * not a DXBC / DXIL object is kept without them and a pipeline made of it cannot dispatch. */
VOID APIENTRY agx_device_pfnCreateComputeShader(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_SHADER_0026 *a, D3D12DDI_HSHADER o)
{
    agx_device *d = agx_device_from_handle(h);
    agx_shader *s = (agx_shader *)o.pDrvPrivate;
    int rc;

    memset(s, 0, sizeof *s);
    s->dev = d;
    if (!d || !a || !a->pShaderCode) {
        agx_set_device_error(d, E_INVALIDARG);
        return;
    }
    rc = agx_front_cshader_create(d->front, a->pShaderCode, 0, &s->fs);
    if (rc != AGX_FRONT_OK)
        agx_log("CreateComputeShader: the bytes are not kept (%d): a compute pipeline made of this shader cannot dispatch", rc);
    s->magic = AGX_MAGIC_SHADER;
}

/* INTEGRATION.md 101: the stages the back end does not have.  Creating their shaders used to set the device error (E_NOTIMPL), which removes the device; now the object exists without
 * bytes and a pipeline that names it is an object that cannot draw (agx_device_pfnCreatePipelineState).  Logged once per stage. */
static void create_unsupported_shader(D3D12DDI_HDEVICE h, D3D12DDI_HSHADER o, const char *what)
{
    agx_shader *s = (agx_shader *)o.pDrvPrivate;

    agx_stub_log(what);
    if (!s)
        return;
    memset(s, 0, sizeof *s);
    s->dev = agx_device_from_handle(h);
    s->magic = AGX_MAGIC_SHADER;
}

SIZE_T APIENTRY agx_device_pfnCalcPrivateGeometryShaderWithStreamOutput(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026 *a)
{
    (void)h; (void)a;
    return sizeof(agx_shader);
}

SIZE_T APIENTRY agx_device_pfnCalcPrivateTessellationShaderSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_SHADER_0026 *a)
{
    (void)h; (void)a;
    return sizeof(agx_shader);
}

VOID APIENTRY agx_device_pfnCreateGeometryShader(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_SHADER_0026 *a, D3D12DDI_HSHADER o)
{
    (void)a;
    create_unsupported_shader(h, o, "device.pfnCreateGeometryShader (kept as a shader no pipeline can draw with)");
}

VOID APIENTRY agx_device_pfnCreateGeometryShaderWithStreamOutput(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026 *a, D3D12DDI_HSHADER o)
{
    (void)a;
    create_unsupported_shader(h, o, "device.pfnCreateGeometryShaderWithStreamOutput (kept as a shader no pipeline can draw with)");
}

VOID APIENTRY agx_device_pfnCreateHullShader(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_SHADER_0026 *a, D3D12DDI_HSHADER o)
{
    (void)a;
    create_unsupported_shader(h, o, "device.pfnCreateHullShader (kept as a shader no pipeline can draw with)");
}

VOID APIENTRY agx_device_pfnCreateDomainShader(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_SHADER_0026 *a, D3D12DDI_HSHADER o)
{
    (void)a;
    create_unsupported_shader(h, o, "device.pfnCreateDomainShader (kept as a shader no pipeline can draw with)");
}

/* INTEGRATION.md 101: no tiled resources are reported (TiledResourcesTier NOT_SUPPORTED), so the runtime has no reason to ask; if it does, no packed mips */
VOID APIENTRY agx_device_pfnGetMipPacking(D3D12DDI_HDEVICE h, D3D12DDI_HRESOURCE r, UINT *pNumPackedMips, UINT *pNumTilesForPackedMips)
{
    (void)h; (void)r;
    agx_stub_log("device.pfnGetMipPacking (no tiled resources: 0 packed mips)");
    if (pNumPackedMips)
        *pNumPackedMips = 0;
    if (pNumTilesForPackedMips)
        *pNumTilesForPackedMips = 0;
}

/* INTEGRATION.md 101: the debug layer's allocation query: nothing to report (0 entries) instead of a device removal */
VOID APIENTRY agx_device_pfnGetDebugAllocationInfo(D3D12DDI_HDEVICE h, D3D12DDI_HANDLE_AND_TYPE o, UINT *pNumVirtualAddressInfos, D3D12DDI_DEBUG_VIRTUAL_ADDRESS_ALLOCATION_INFO_0012 *pVirtualAddressInfos,
                                               UINT *pNumKMTInfos, D3D12DDI_DEBUG_KMT_ALLOCATION_INFO_0014 *pKMTInfos)
{
    (void)h; (void)o; (void)pVirtualAddressInfos; (void)pKMTInfos;
    agx_stub_log("device.pfnGetDebugAllocationInfo (0 entries)");
    if (pNumVirtualAddressInfos)
        *pNumVirtualAddressInfos = 0;
    if (pNumKMTInfos)
        *pNumKMTInfos = 0;
}

VOID APIENTRY agx_device_pfnDestroyShader(D3D12DDI_HDEVICE h, D3D12DDI_HSHADER o)
{
    agx_shader *s = (agx_shader *)o.pDrvPrivate;

    (void)h;
    if (!s)
        return;
    agx_front_shader_free(&s->fs);
    s->magic = 0;
}

/* ---------------- root signature ---------------- */

#define AGX_ROOTSIG_MAX_PARAMS 32u
#define AGX_ROOTSIG_MAX_RANGES 64u
static void agx_bind_log_cb(void *user, const char *line)
{
    (void)user;
    agx_log("%s", line);
}

SIZE_T APIENTRY agx_device_pfnCalcPrivateRootSignatureSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 *a)
{
    (void)h;
    (void)a;
    return sizeof(agx_rootsig);
}

HRESULT APIENTRY agx_device_pfnCreateRootSignature(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 *a, D3D12DDI_HROOTSIGNATURE o)
{
    agx_device *d = agx_device_from_handle(h);
    agx_rootsig *r = (agx_rootsig *)o.pDrvPrivate;

    if (!d || !a || !a->pRootSignature_1_1)
        return E_INVALIDARG;
    memset(r, 0, sizeof *r);
    r->magic = AGX_MAGIC_ROOTSIG;
    r->id = agx_next_id(d);
    r->num_params = a->pRootSignature_1_1->NumParameters;
    r->num_static_samplers = a->pRootSignature_1_1->NumStaticSamplers;
    r->flags = (UINT)a->pRootSignature_1_1->Flags;
    {   /* static samplers: a sampler of the root signature itself; served like a table sampler of the same register (agx_cl_set_sampler_reg at SetGraphicsRootSignature) */
        UINT i;

        for (i = 0; i < a->pRootSignature_1_1->NumStaticSamplers && a->pRootSignature_1_1->pStaticSamplers; i++) {
            const D3D12DDI_STATIC_SAMPLER *ss = &a->pRootSignature_1_1->pStaticSamplers[i];
            agx_sampler_desc *sm;

            if (ss->RegisterSpace != 0 || ss->ShaderRegister >= agx_bind_tex_limit() || r->nstat == AGX_ROOTSIG_MAX_STATIC) {
                agx_log("CreateRootSignature: static sampler s%u space %u is not served (s0..s%u of space 0, at most %u)", ss->ShaderRegister, ss->RegisterSpace, agx_bind_tex_limit() - 1, (UINT)AGX_ROOTSIG_MAX_STATIC);
                continue;
            }
            sm = &r->stat_smp[r->nstat];
            memset(sm, 0, sizeof *sm);
            sm->filter = (uint32_t)ss->Filter;
            sm->addr_u = (uint32_t)ss->AddressU;
            sm->addr_v = (uint32_t)ss->AddressV;
            sm->addr_w = (uint32_t)ss->AddressW;
            sm->mip_lod_bias = ss->MipLODBias;
            sm->max_anisotropy = ss->MaxAnisotropy;
            sm->compare_func = (uint32_t)ss->ComparisonFunc;
            sm->border[3] = ss->BorderColor == D3D12DDI_STATIC_BORDER_COLOR_TRANSPARENT_BLACK ? 0.0f : 1.0f;                       /* transparent black, opaque black / white (float and uint forms) */
            sm->border[0] = sm->border[1] = sm->border[2] = (ss->BorderColor == D3D12DDI_STATIC_BORDER_COLOR_OPAQUE_WHITE || ss->BorderColor == D3D12DDI_STATIC_BORDER_COLOR_OPAQUE_WHITE_UINT) ? 1.0f : 0.0f;
            sm->min_lod = ss->MinLOD;
            sm->max_lod = ss->MaxLOD;
            r->stat_reg[r->nstat++] = ss->ShaderRegister;
        }
    }
    /* the binding contract of the shader back end (agxumd_bind.h): which parameters the M2 path serves; every item it cannot serve is logged */
    {
        agx_bind_param bp[AGX_ROOTSIG_MAX_PARAMS];
        agx_bind_range br[AGX_ROOTSIG_MAX_RANGES];
        UINT i, k, nr = 0, np = r->num_params;

        if (np > AGX_ROOTSIG_MAX_PARAMS) {
            agx_log("CreateRootSignature: %u root parameters, the binding analysis reads the first %u", np, (UINT)AGX_ROOTSIG_MAX_PARAMS);
            np = AGX_ROOTSIG_MAX_PARAMS;
        }
        memset(bp, 0, sizeof bp);
        for (i = 0; i < np; i++) {
            const D3D12DDI_ROOT_PARAMETER_0013 *p = &a->pRootSignature_1_1->pRootParameters[i];

            switch (p->ParameterType) {
            case D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                bp[i].kind = AGX_BIND_PARAM_TABLE;
                bp[i].vis = (uint32_t)p->ShaderVisibility;       /* D3D12_SHADER_VISIBILITY: ALL 0, VERTEX 1, HULL 2, DOMAIN 3, GEOMETRY 4, PIXEL 5 (AGX_BIND_VIS_*) */
                bp[i].ranges = br + nr;
                for (k = 0; k < p->DescriptorTable.NumDescriptorRanges && nr < AGX_ROOTSIG_MAX_RANGES; k++, nr++) {
                    const D3D12DDI_DESCRIPTOR_RANGE_0013 *g = &p->DescriptorTable.pDescriptorRanges[k];

                    br[nr].type = (uint32_t)g->RangeType;       /* SRV 0, UAV 1, CBV 2, SAMPLER 3: the enumeration of agxumd_bind.h */
                    br[nr].num = g->NumDescriptors;
                    br[nr].base_register = g->BaseShaderRegister;
                    br[nr].space = g->RegisterSpace;
                    br[nr].has_offset = g->OffsetInDescriptorsFromTableStart != D3D12DDI_DESCRIPTOR_RANGE_OFFSET_APPEND;   /* INTEGRATION.md 101 */
                    br[nr].offset = br[nr].has_offset ? g->OffsetInDescriptorsFromTableStart : 0u;
                    bp[i].nranges++;
                }
                break;
            case D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                bp[i].kind = AGX_BIND_PARAM_CONSTANTS;
                bp[i].shader_register = p->Constants.ShaderRegister;
                bp[i].space = p->Constants.RegisterSpace;
                bp[i].num32 = p->Constants.Num32BitValues;
                break;
            case D3D12DDI_ROOT_PARAMETER_TYPE_CBV:
                bp[i].kind = AGX_BIND_PARAM_CBV;
                bp[i].shader_register = p->Descriptor.ShaderRegister;
                bp[i].space = p->Descriptor.RegisterSpace;
                break;
            case D3D12DDI_ROOT_PARAMETER_TYPE_SRV:
                bp[i].kind = AGX_BIND_PARAM_SRV;
                bp[i].shader_register = p->Descriptor.ShaderRegister;
                bp[i].space = p->Descriptor.RegisterSpace;
                break;
            default:
                bp[i].kind = AGX_BIND_PARAM_UAV;
                bp[i].shader_register = p->Descriptor.ShaderRegister;
                bp[i].space = p->Descriptor.RegisterSpace;
                break;
            }
        }
        agx_bind_analyze(bp, np, &r->bind, agx_bind_log_cb, NULL);
        r->cd_ok = agx_cd_sig_build(&r->cd, bp, np) == 0 && np == r->num_params;   /* COMPUTE.md: the compute dispatch resolves its arguments through this copy */
    }
    return S_OK;
}

VOID APIENTRY agx_device_pfnDestroyRootSignature(D3D12DDI_HDEVICE h, D3D12DDI_HROOTSIGNATURE o)
{
    agx_rootsig *r = (agx_rootsig *)o.pDrvPrivate;

    (void)h;
    if (r)
        r->magic = 0;
}

/* ---------------- pipeline state ---------------- */

SIZE_T APIENTRY agx_device_pfnCalcPrivatePipelineStateSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_PIPELINE_STATE_0033 *a)
{
    (void)h;
    (void)a;
    return sizeof(agx_pso);
}

static agx_shader *shader_of(D3D12DDI_HSHADER h)
{
    agx_shader *s = (agx_shader *)h.pDrvPrivate;

    return (s && s->magic == AGX_MAGIC_SHADER) ? s : NULL;
}

static const void *state_desc(const agx_state_obj *s, SIZE_T size)
{
    if (!s || s->magic != AGX_MAGIC_STATE || s->size != size)
        return NULL;
    return (const uint8_t *)s + ALIGN_UP(sizeof(agx_state_obj), 16);
}

/* the DDI's blend / depth-stencil / rasterizer objects -> the pipeline state of the scene; an absent object keeps the defaults of agx_front_default_state() */
static void fill_pso_state(const D3D12DDIARG_CREATE_PIPELINE_STATE_0033 *a, agx_pso_state *st)
{
    const D3D12DDI_BLEND_DESC_0010 *bd = (const D3D12DDI_BLEND_DESC_0010 *)state_desc((const agx_state_obj *)a->hBlendState.pDrvPrivate, sizeof(D3D12DDI_BLEND_DESC_0010));
    const D3D12DDI_DEPTH_STENCIL_DESC_0025 *ds =
        (const D3D12DDI_DEPTH_STENCIL_DESC_0025 *)state_desc((const agx_state_obj *)a->hDepthStencilState.pDrvPrivate, sizeof(D3D12DDI_DEPTH_STENCIL_DESC_0025));
    const D3D12DDI_RASTERIZER_DESC_0010 *rs =
        (const D3D12DDI_RASTERIZER_DESC_0010 *)state_desc((const agx_state_obj *)a->hRasterizerState.pDrvPrivate, sizeof(D3D12DDI_RASTERIZER_DESC_0010));
    uint32_t i;

    agx_front_default_state(st);
    if (bd) {
        st->have_blend = 1;
        st->alpha_to_coverage = bd->AlphaToCoverageEnable != 0;
        st->independent_blend = bd->IndependentBlendEnable != 0;
        for (i = 0; i < AGX_SCENE_MAX_RT; i++) {
            const D3D12DDI_RENDER_TARGET_BLEND_DESC *t = &bd->RenderTarget[bd->IndependentBlendEnable ? i : 0];

            st->blend[i].enable = t->BlendEnable != 0;
            st->blend[i].logic_enable = t->LogicOpEnable != 0;
            st->blend[i].src = (uint32_t)t->SrcBlend;
            st->blend[i].dst = (uint32_t)t->DestBlend;
            st->blend[i].op = (uint32_t)t->BlendOp;
            st->blend[i].src_alpha = (uint32_t)t->SrcBlendAlpha;
            st->blend[i].dst_alpha = (uint32_t)t->DestBlendAlpha;
            st->blend[i].op_alpha = (uint32_t)t->BlendOpAlpha;
            st->blend[i].logic_op = (uint32_t)t->LogicOp;
            st->blend[i].write_mask = (uint32_t)t->RenderTargetWriteMask & 0xfu;
        }
    }
    if (ds) {
        st->have_depth = 1;
        st->depth_enable = ds->DepthEnable != 0;
        st->depth_write = ds->DepthWriteMask == D3D12DDI_DEPTH_WRITE_MASK_ALL;
        st->depth_func = (uint32_t)ds->DepthFunc;
        st->stencil_enable = ds->StencilEnable != 0;
        st->stencil_read_mask = ds->StencilReadMask;
        st->stencil_write_mask = ds->StencilWriteMask;
        /* CAPTURE-G-GEN 9: the faces (FrontEnable / BackEnable of the 0025 desc are not read: StencilEnable decides, D3D12's meaning) */
        st->stencil_front.func = (uint32_t)ds->FrontFace.StencilFunc;
        st->stencil_front.fail_op = (uint32_t)ds->FrontFace.StencilFailOp;
        st->stencil_front.depth_fail_op = (uint32_t)ds->FrontFace.StencilDepthFailOp;
        st->stencil_front.pass_op = (uint32_t)ds->FrontFace.StencilPassOp;
        st->stencil_back.func = (uint32_t)ds->BackFace.StencilFunc;
        st->stencil_back.fail_op = (uint32_t)ds->BackFace.StencilFailOp;
        st->stencil_back.depth_fail_op = (uint32_t)ds->BackFace.StencilDepthFailOp;
        st->stencil_back.pass_op = (uint32_t)ds->BackFace.StencilPassOp;
    }
    if (rs) {
        st->have_raster = 1;
        st->fill_mode = (uint32_t)rs->FillMode;
        st->cull_mode = (uint32_t)rs->CullMode;
        st->front_ccw = rs->FrontCounterClockwise != 0;
        st->depth_bias = rs->DepthBias;
        st->depth_bias_clamp = rs->DepthBiasClamp;
        st->slope_scaled_depth_bias = rs->SlopeScaledDepthBias;
        st->depth_clip_enable = rs->DepthClipEnable != 0;
        st->scissor_enable = rs->ScissorEnable != 0;
        st->multisample_enable = rs->MultisampleEnable != 0;
    }
}

/* D.17: a pipeline OUR compiler or derivation cannot build is not the application's error.  098: CreatePipelineState returned E_INVALIDARG for it and the runtime removed DWM's device right
 * after ("D3D12: Removing Device", then D3D11On12's), 52 times in 25 s: D3D11On12 creates its pipelines lazily at draw and has no way to fail a draw.  So the pipeline exists as an object that
 * cannot draw (id 0, like the vertex-only pipeline); its draws are skipped (agx_flist_draw), the reason is the front's log line before.  Device removal stays for real GPU or device faults. */
static HRESULT pso_undrawable(agx_device *d, agx_pso *p, agx_shader *vs, agx_shader *ps, CONST D3D12DDIARG_CREATE_PIPELINE_STATE_0033 *a)
{
    agx_log("CreatePipelineState: the pipeline is accepted as an object that cannot draw (the reason is in the line before); its draws are skipped, the device stays");
    memset(p, 0, sizeof *p);
    p->dev = d;
    p->id = 0;
    p->vs = vs;
    p->ps = ps;
    p->root = (agx_rootsig *)a->hRootSignature.pDrvPrivate;
    p->topology_type = a->PrimitiveTopologyType;
    p->num_rt = a->NumRenderTargets;
    memcpy(p->rtv_format, a->RTVFormats, sizeof p->rtv_format);
    p->magic = AGX_MAGIC_PSO;
    return S_OK;
}

HRESULT APIENTRY agx_device_pfnCreatePipelineState(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_PIPELINE_STATE_0033 *a,
                                                   D3D12DDI_HPIPELINESTATE o, D3D12DDI_HRTPIPELINESTATE rt)
{
    agx_device *d = agx_device_from_handle(h);
    agx_pso *p = (agx_pso *)o.pDrvPrivate;
    agx_shader *vs, *ps;
    agx_state_obj *lay;
    agx_front_pso_desc fd;
    agx_pso_state st;
    agx_front_elem elem[AGX_SCENE_MAX_ELEMS];
    uint32_t id, i;
    int rc;

    (void)rt;
    if (!d || !a)
        return E_INVALIDARG;
    if (a->hComputeShader.pDrvPrivate && !a->hDomainShader.pDrvPrivate && !a->hHullShader.pDrvPrivate && !a->hGeometryShader.pDrvPrivate && !a->hVertexShader.pDrvPrivate && !a->hPixelShader.pDrvPrivate) {
        /* a compute pipeline (COMPUTE.md): compiled now; one the compiler refuses (or a runtime-made one with no bytes) stays an object that cannot dispatch, with the reason in the log, so that
         * the runtime's own pipelines of D3D12CreateDevice still exist */
        agx_shader *cs = (agx_shader *)a->hComputeShader.pDrvPrivate;
        char why[300] = "";

        memset(p, 0, sizeof *p);
        p->dev = d;
        p->id = 0;
        p->is_compute = 1;
        p->root = (agx_rootsig *)a->hRootSignature.pDrvPrivate;
        p->magic = AGX_MAGIC_PSO;
        if (cs && cs->magic == AGX_MAGIC_SHADER && cs->fs.code) {
            uint32_t cid = agx_next_id(d);

            if (agx_front_cpso_create(d->front, cid, cs->fs.code, cs->fs.size, why, sizeof why) == AGX_FRONT_OK) {
                p->cs_id = cid;
                agx_log("CreatePipelineState: compute pipeline %u compiled (%zu bytes of DXIL)", cid, cs->fs.size);
            } else {
                agx_log("CreatePipelineState: compute pipeline accepted as an object that cannot dispatch: %s", why);
            }
        } else {
            agx_log("CreatePipelineState: compute pipeline accepted as an object that cannot dispatch (no shader bytes)");
        }
        return S_OK;
    }
    if (a->hComputeShader.pDrvPrivate) {
        agx_log("CreatePipelineState: a compute shader together with graphics stages is not a valid pipeline");
        return E_INVALIDARG;
    }
    if (a->hDomainShader.pDrvPrivate || a->hHullShader.pDrvPrivate || a->hGeometryShader.pDrvPrivate) {
        /* INTEGRATION.md 101: the back end has no geometry / tessellation stage.  The pipeline is an object that cannot draw (D.17 policy), not a device removal */
        agx_log("CreatePipelineState: a geometry / hull / domain stage (the back end has none)");
        return pso_undrawable(d, p, shader_of(a->hVertexShader), shader_of(a->hPixelShader), a);
    }
    lay = (agx_state_obj *)a->hElementLayout.pDrvPrivate;
    vs = shader_of(a->hVertexShader);
    ps = shader_of(a->hPixelShader);
    if (!vs || a->NumRenderTargets > 8)
        return E_INVALIDARG;
    if (!ps) {
        /* The D3D12 runtime itself creates a vertex-only pipeline while D3D12CreateDevice runs (umd.log of the M2 009 run); failing it removes the device (0x887a0005).  The object exists, nothing is registered with
         * the front: a draw that finds no pipeline under this id is refused when the list executes, like every other pipeline the template generator cannot draw. */
        agx_log("CreatePipelineState: a pipeline without a pixel shader (accepted as an object that cannot draw: the template renders colour)");
        memset(p, 0, sizeof *p);
        p->dev = d;
        p->id = 0;
        p->vs = vs;
        p->ps = NULL;
        p->root = (agx_rootsig *)a->hRootSignature.pDrvPrivate;
        p->topology_type = a->PrimitiveTopologyType;
        p->num_rt = a->NumRenderTargets;
        memcpy(p->rtv_format, a->RTVFormats, sizeof p->rtv_format);
        p->magic = AGX_MAGIC_PSO;
        return S_OK;
    }
    memset(&fd, 0, sizeof fd);
    id = agx_next_id(d);
    fd.id = id;
    fd.num_rt = a->NumRenderTargets;
    fd.rtv_format = (uint32_t)a->RTVFormats[0];
    for (i = 0; i < 8; i++)
        fd.rtv_formats[i] = (uint32_t)a->RTVFormats[i];
    fd.dsv_format = (uint32_t)a->DSVFormat;
    fd.sample_mask = a->SampleMask;
    fd.sample_count = a->SampleDesc.Count;
    fd.topology_type = (uint32_t)a->PrimitiveTopologyType;
    fd.topology_is_triangle = a->PrimitiveTopologyType == D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    if (lay && lay->magic == AGX_MAGIC_STATE) {
        const D3D12DDIARG_INPUT_ELEMENT_DESC *e = (const D3D12DDIARG_INPUT_ELEMENT_DESC *)((const uint8_t *)lay + ALIGN_UP(sizeof(agx_state_obj), 16));
        uint32_t n = lay->size / (uint32_t)sizeof(D3D12DDIARG_INPUT_ELEMENT_DESC);

        if (n > AGX_SCENE_MAX_ELEMS) {
            agx_log("CreatePipelineState: an input layout of %u elements (the pipeline keeps %u)", n, AGX_SCENE_MAX_ELEMS);
            return pso_undrawable(d, p, vs, ps, a);
        }
        fd.have_layout = 1;
        fd.nelem = n;
        for (i = 0; i < fd.nelem; i++) {
            elem[i].slot = e[i].InputSlot;
            elem[i].offset = e[i].AlignedByteOffset;
            elem[i].format = (uint32_t)e[i].Format;
            elem[i].per_instance = e[i].InputSlotClass != D3D12DDI_INPUT_CLASSIFICIATION_PER_VERTEX_DATA;
            elem[i].input_register = e[i].InputRegister;
            elem[i].step_rate = e[i].InstanceDataStepRate;
        }
        fd.elem = elem;
    }
    fill_pso_state(a, &st);
    fd.state = &st;
    /* The whole description is kept (agx_front_pso_find); what the template generator cannot draw is refused when a list that draws with the pipeline is executed. */
    rc = agx_front_pso_create(d->front, &fd, &vs->fs, &ps->fs);
    if (rc == AGX_FRONT_E_NO_SHADER || rc == AGX_FRONT_E_SHADER_UNKNOWN || rc == AGX_FRONT_E_UNSUPPORTED)
        return pso_undrawable(d, p, vs, ps, a);
    if (rc != AGX_FRONT_OK)       /* a malformed description is the caller's error; memory is memory */
        return rc == AGX_FRONT_E_ARG ? E_INVALIDARG : rc == AGX_FRONT_E_NOMEM ? E_OUTOFMEMORY : E_NOTIMPL;
    memset(p, 0, sizeof *p);
    p->dev = d;
    p->id = id;
    p->vs = vs;
    p->ps = ps;
    p->root = (agx_rootsig *)a->hRootSignature.pDrvPrivate;
    p->topology_type = a->PrimitiveTopologyType;
    p->num_rt = a->NumRenderTargets;
    memcpy(p->rtv_format, a->RTVFormats, sizeof p->rtv_format);
    p->magic = AGX_MAGIC_PSO;
    return S_OK;
}

VOID APIENTRY agx_device_pfnDestroyPipelineState(D3D12DDI_HDEVICE h, D3D12DDI_HPIPELINESTATE o)
{
    agx_device *d = agx_device_from_handle(h);
    agx_pso *p = (agx_pso *)o.pDrvPrivate;

    if (p) {
        if (d && p->magic == AGX_MAGIC_PSO && p->id)
            agx_front_pso_destroy(d->front, p->id);
        if (d && p->magic == AGX_MAGIC_PSO && p->cs_id)
            agx_front_cpso_destroy(d->front, p->cs_id);
        p->magic = 0;
    }
}

/* ---------------- fence: the runtime's monitored fences do the work; the object only has to exist ---------------- */

SIZE_T APIENTRY agx_device_pfnCalcPrivateFenceSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_FENCE *a)
{
    (void)h;
    (void)a;
    return sizeof(agx_stub_obj);
}

HRESULT APIENTRY agx_device_pfnCreateFence(D3D12DDI_HDEVICE h, D3D12DDI_HFENCE o, CONST D3D12DDIARG_CREATE_FENCE *a)
{
    agx_stub_obj *f = (agx_stub_obj *)o.pDrvPrivate;

    (void)h;
    (void)a;
    if (!f)
        return E_INVALIDARG;
    memset(f, 0, sizeof *f);
    f->magic = AGX_MAGIC_FENCE;
    return S_OK;
}

VOID APIENTRY agx_device_pfnDestroyFence(D3D12DDI_HDEVICE h, D3D12DDI_HFENCE o)
{
    agx_stub_obj *f = (agx_stub_obj *)o.pDrvPrivate;

    (void)h;
    if (f)
        f->magic = 0;
}

/* ---------------- descriptor heaps ---------------- */

SIZE_T APIENTRY agx_device_pfnCalcPrivateDescriptorHeapSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *a)
{
    (void)h;
    if (a->NumDescriptors > (1u << 20))
        return AGX_DESCHEAP_HDR;
    return AGX_DESCHEAP_HDR + (SIZE_T)a->NumDescriptors * sizeof(agx_descriptor);
}

HRESULT APIENTRY agx_device_pfnCreateDescriptorHeap(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *a, D3D12DDI_HDESCRIPTORHEAP o)
{
    agx_descheap *dh = (agx_descheap *)o.pDrvPrivate;

    (void)h;
    if (!a || a->NumDescriptors > (1u << 20))
        return E_INVALIDARG;
    memset(dh, 0, AGX_DESCHEAP_HDR + (SIZE_T)a->NumDescriptors * sizeof(agx_descriptor));
    dh->magic = AGX_MAGIC_DESCHEAP;
    dh->type = a->Type;
    dh->num = a->NumDescriptors;
    dh->flags = (UINT)a->Flags;
    return S_OK;
}

VOID APIENTRY agx_device_pfnDestroyDescriptorHeap(D3D12DDI_HDEVICE h, D3D12DDI_HDESCRIPTORHEAP o)
{
    agx_descheap *dh = (agx_descheap *)o.pDrvPrivate;

    (void)h;
    if (dh)
        dh->magic = 0;
}

UINT APIENTRY agx_device_pfnGetDescriptorSizeInBytes(D3D12DDI_HDEVICE h, D3D12DDI_DESCRIPTOR_HEAP_TYPE t)
{
    (void)h;
    (void)t;
    return (UINT)sizeof(agx_descriptor);
}

D3D12DDI_CPU_DESCRIPTOR_HANDLE APIENTRY agx_device_pfnGetCPUDescriptorHandleForHeapStart(D3D12DDI_HDEVICE h, D3D12DDI_HDESCRIPTORHEAP o)
{
    D3D12DDI_CPU_DESCRIPTOR_HANDLE r;

    (void)h;
    r.ptr = (SIZE_T)((uint8_t *)o.pDrvPrivate + AGX_DESCHEAP_HDR);
    return r;
}

D3D12DDI_GPU_DESCRIPTOR_HANDLE APIENTRY agx_device_pfnGetGPUDescriptorHandleForHeapStart(D3D12DDI_HDEVICE h, D3D12DDI_HDESCRIPTORHEAP o)
{
    D3D12DDI_GPU_DESCRIPTOR_HANDLE r;
    agx_descheap *dh = (agx_descheap *)o.pDrvPrivate;

    (void)h;
    /* Only shader-visible heaps have a GPU handle. OPEN(real GPU-visible descriptor memory: today the CPU
     * address stands in, which no shader can read). */
    r.ptr = (dh && (dh->flags & D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) ? (UINT64)(ULONG_PTR)((uint8_t *)dh + AGX_DESCHEAP_HDR) : 0;
    return r;
}

VOID APIENTRY agx_device_pfnCopyDescriptorsSimple(D3D12DDI_HDEVICE h, UINT NumDescriptors, D3D12DDI_CPU_DESCRIPTOR_HANDLE Dest,
                                                  D3D12DDI_CPU_DESCRIPTOR_HANDLE Src, D3D12DDI_DESCRIPTOR_HEAP_TYPE Type)
{
    (void)h;
    (void)Type;
    if (NumDescriptors && Dest.ptr && Src.ptr)
        memmove((void *)Dest.ptr, (const void *)Src.ptr, (SIZE_T)NumDescriptors * sizeof(agx_descriptor));
}

static agx_resource *resource_of(D3D12DDI_HRESOURCE h)
{
    agx_resource *r = (agx_resource *)h.pDrvPrivate;

    return (r && r->magic == AGX_MAGIC_RESOURCE) ? r : NULL;
}

VOID APIENTRY agx_device_pfnCreateRenderTargetView(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 *a, D3D12DDI_CPU_DESCRIPTOR_HANDLE dest)
{
    agx_device *d = agx_device_from_handle(h);
    agx_resource *r;
    agx_descriptor *ds = (agx_descriptor *)dest.ptr;

    if (!a || !ds) {
        agx_set_device_error(d, E_INVALIDARG);
        return;
    }
    if (!a->hDrvResource.pDrvPrivate) {  /* null RTV (D3D11On12 device init): a record without a resource, refused at bind time (ds->res NULL) */
        memset(ds, 0, sizeof *ds);
        ds->magic = AGX_MAGIC_DESC;
        ds->kind = AGX_DESC_RTV;
        ds->format = (uint32_t)a->Format;
        return;
    }
    r = resource_of(a->hDrvResource);
    if (!r || r->type != D3D12DDI_RT_TEXTURE2D || !(r->flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET) ||
        a->ResourceDimension != D3D12DDI_RD_TEXTURE2D || a->Tex2D.MipSlice != 0 || a->Tex2D.FirstArraySlice != 0 ||
        agx_gen1_rt_format((uint32_t)r->format) == NULL ||
        (a->Format != DXGI_FORMAT_UNKNOWN && a->Format != r->format)) {
        agx_log("CreateRenderTargetView: only mip 0 / slice 0 of a 2D render target of an agx_gen1_rt_format viewed in its own format is supported");
        agx_set_device_error(d, E_NOTIMPL);
        return;
    }
    memset(ds, 0, sizeof *ds);
    ds->magic = AGX_MAGIC_DESC;
    ds->kind = AGX_DESC_RTV;
    ds->res = r;
    ds->format = (uint32_t)r->format;
}

VOID APIENTRY agx_device_pfnCreateDepthStencilView(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW *a, D3D12DDI_CPU_DESCRIPTOR_HANDLE dest)
{
    agx_device *d = agx_device_from_handle(h);
    agx_resource *r;
    agx_descriptor *ds = (agx_descriptor *)dest.ptr;

    if (!a || !ds) {
        agx_set_device_error(d, E_INVALIDARG);
        return;
    }
    if (!a->hDrvResource.pDrvPrivate) {  /* null DSV: a record without a resource */
        memset(ds, 0, sizeof *ds);
        ds->magic = AGX_MAGIC_DESC;
        ds->kind = AGX_DESC_DSV;
        ds->format = (uint32_t)a->Format;
        return;
    }
    r = resource_of(a->hDrvResource);
    if (!r || r->type != D3D12DDI_RT_TEXTURE2D || !(r->flags & D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL) ||
        a->ResourceDimension != D3D12DDI_RD_TEXTURE2D || a->Tex2D.MipSlice != 0 || a->Tex2D.FirstArraySlice != 0 ||
        !agx_gen1_zs_class((uint32_t)r->format) || r->layout != AGX_LAYOUT_COMPRESSED ||
        (a->Format != DXGI_FORMAT_UNKNOWN && a->Format != r->format && agx_gen1_zs_class((uint32_t)a->Format) != agx_gen1_zs_class((uint32_t)r->format))) {
        agx_log("CreateDepthStencilView: only mip 0 / slice 0 of a D32_FLOAT / D32_FLOAT_S8X24 / D24_UNORM_S8_UINT depth resource (the generator's compressed planes) viewed in a format of its class is supported");
        agx_set_device_error(d, E_NOTIMPL);
        return;
    }
    memset(ds, 0, sizeof *ds);
    ds->magic = AGX_MAGIC_DESC;
    ds->kind = AGX_DESC_DSV;
    ds->res = r;
    ds->format = (uint32_t)r->format;
}

/* D3D11-PATH D.14: the constants-pool class, or an in-place form (agxumd_gen1.h) the resource's allocation was sized for (resource_sizes_ex); LINFIX.md: a LinearRT target by its own rule */
static int srv_texture_buildable(const agx_resource *r)
{
    return agx_gen1_srv_full_view_buildable((uint32_t)r->format, r->width, r->height, r->mip_levels ? r->mip_levels : 1u, r->array_size ? r->array_size : 1u, r->pitch_bytes, r->size_bytes,
                                            r->linrt != 0);
}

VOID APIENTRY agx_device_pfnCreateShaderResourceView(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 *a,
                                                     D3D12DDI_CPU_DESCRIPTOR_HANDLE dest)
{
    agx_device *d = agx_device_from_handle(h);
    agx_resource *r;
    agx_descriptor *ds = (agx_descriptor *)dest.ptr;

    if (!a || !ds) {
        agx_set_device_error(d, E_INVALIDARG);
        return;
    }
    if (!a->hDrvResource.pDrvPrivate) {  /* the null SRV D3D11On12 creates for every dimension at device init: a record that reads zeros (a draw never binds it: ds->res is NULL) */
        memset(ds, 0, sizeof *ds);
        ds->magic = AGX_MAGIC_DESC;
        ds->kind = AGX_DESC_SRV;
        ds->format = (uint32_t)a->Format;
        return;
    }
    r = resource_of(a->hDrvResource);
    if (r && r->type == D3D12DDI_RT_BUFFER && a->ResourceDimension == D3D12DDI_RD_BUFFER) {
        /* COMPUTE.md: a structured / raw buffer view for a compute kernel (StructuredBuffer / ByteAddressBuffer); typed buffer views are not served and are refused when a dispatch reads them */
        const int raw = (a->Buffer.Flags & D3D12DDI_BUFFER_SRV_FLAG_RAW) != 0;
        const uint64_t stride = raw ? 4u : a->Buffer.StructureByteStride;

        if (stride == 0 || a->Buffer.FirstElement > r->size_bytes / stride || (uint64_t)a->Buffer.NumElements > r->size_bytes / stride - a->Buffer.FirstElement) {
            agx_log("CreateShaderResourceView: a buffer view of %u elements from %llu with stride %llu does not fit the %llu-byte buffer", (unsigned)a->Buffer.NumElements,
                    (unsigned long long)a->Buffer.FirstElement, (unsigned long long)stride, (unsigned long long)r->size_bytes);
            agx_set_device_error(d, E_INVALIDARG);
            return;
        }
        memset(ds, 0, sizeof *ds);
        ds->magic = AGX_MAGIC_DESC;
        ds->kind = AGX_DESC_BSRV;
        ds->res = r;
        ds->format = (uint32_t)a->Format;
        ds->u.bsrv.gpu_va = r->gpu_va + a->Buffer.FirstElement * stride;
        ds->u.bsrv.size_bytes = (uint64_t)a->Buffer.NumElements * stride;
        ds->u.bsrv.stride = (uint32_t)stride;
        ds->u.bsrv.raw = raw;
        return;
    }
    {
        /* INTEGRATION.md 100: a 2-D view of any level range (MostDetailedMip / MipLevels) of a one-slice texture, any slice range (FirstArraySlice / ArraySize) of a one-level array texture; the
         * scene rebases the texture onto the view (agxumd_scene.c view_rebase).  A view the texture path cannot build (a cube, 1-D / 3-D, another format, a plane, a level range of a rendered
         * target, a rebased view too large for the constants pool) is a NULL view: S_OK, sampled as zeros, logged; it no longer removes the device (DWM in 099: 80 removals after this refusal). */
        const uint32_t rmips = r && r->mip_levels ? r->mip_levels : 1u, rslices = r && r->array_size ? r->array_size : 1u;
        const D3D12DDIARG_TEX2D_SHADER_RESOURCE_VIEW_0002 *v = &a->Tex2D;
        const uint32_t m = a->ResourceDimension == D3D12DDI_RD_TEXTURE2D ? v->MostDetailedMip : 0u, fs = a->ResourceDimension == D3D12DDI_RD_TEXTURE2D ? v->FirstArraySlice : 0u;
        uint32_t n = a->ResourceDimension == D3D12DDI_RD_TEXTURE2D ? v->MipLevels : 1u, cnt = a->ResourceDimension == D3D12DDI_RD_TEXTURE2D ? v->ArraySize : 1u;
        const char *why = NULL;
        const agx_gen1_texfmt *tf = r ? agx_gen1_tex_format((uint32_t)r->format) : NULL;

        if (r && (n == 0xffffffffu || n == 0) && m < rmips)
            n = rmips - m;
        if (r && (cnt == 0xffffffffu || cnt == 0) && fs < rslices)
            cnt = rslices - fs;
        if (!r || r->type != D3D12DDI_RT_TEXTURE2D)
            why = "the resource is not a 2-D texture";
        else if (a->ResourceDimension != D3D12DDI_RD_TEXTURE2D)
            why = a->ResourceDimension == D3D12DDI_RD_TEXTURECUBE ? "a cube view (the compiler samples no cube)" : "a 1-D / 3-D view";
        else if (v->PlaneSlice != 0)
            why = "a plane slice other than 0";
        else if (a->Format != DXGI_FORMAT_UNKNOWN && a->Format != r->format)
            why = "a view format other than the resource's";
        else if (m >= rmips || n > rmips - m || fs >= rslices || cnt > rslices - fs)
            why = "a level / slice range outside the resource";
        else if ((m != 0 || n != rmips) && rslices > 1)
            why = "a level range of an array texture (the array path builds one level)";
        else if (r->layout == AGX_LAYOUT_COMPRESSED) {
            if (m != 0 || n != 1 || fs != 0 || cnt != 1)
                why = "a level / slice range of a rendered target (the generator renders one level of one slice)";
            else
                why = agx_gen1_rendered_source_refusal((uint32_t)r->format, (uint32_t)r->width, r->height, rmips, rslices);
        } else if (r->layout != AGX_LAYOUT_LINEAR || !tf)
            why = "a texture outside agx_gen1_tex_format / the linear upload storage";
        else if (m == 0 && n == rmips && fs == 0 && cnt == rslices) {
            if (!srv_texture_buildable(r))
                why = "outside what the texture path builds (agx_gen1_tex_buildable, or sampled in place: one linear level of a 16-aligned pitch, a twiddled chain / block texture, D3D11-PATH D.14)";
        } else if (r->linrt)
            why = "a sub-range of a linear render target";
        else {
            /* a rebased view: the pool path of the view's own size, or one linear level read in place (the twiddled in-place storage belongs to the whole chain) */
            const uint32_t vw = (uint32_t)(r->width >> m ? r->width >> m : 1u), vh = r->height >> m ? r->height >> m : 1u;
            const uint32_t pitch = m ? agx_gen1_mip_pitch(tf, (uint32_t)r->width, m) : r->pitch_bytes;
            const uint64_t off = m ? agx_gen1_mip_offset(tf, (uint32_t)r->width, r->height, m) : (uint64_t)fs * r->height * r->pitch_bytes;

            if (off >= r->size_bytes)
                why = "the view starts past the resource's storage";
            else if (!agx_gen1_tex_buildable(tf, vw, vh, n) && !(n == 1 && cnt == 1 && agx_gen1_tex_inplace_linear(tf, vw, vh, 1, 1, pitch, r->size_bytes - off)))
                why = "the rebased view is outside what the texture path builds (the constants pool, or one linear level in place)";
        }
        memset(ds, 0, sizeof *ds);
        ds->magic = AGX_MAGIC_DESC;
        ds->kind = AGX_DESC_SRV;
        ds->format = (uint32_t)a->Format;
        ds->u.srv.swizzle = a->Shader4ComponentMapping;
        if (why) {
            static volatile LONG logged;

            ds->u.srv.null_view = 1;
            ds->u.srv.array_size = cnt > 1 && cnt != 0xffffffffu ? cnt : 1u;
            ds->u.srv.mip_levels = 1;
            if (InterlockedIncrement(&logged) <= 64)
                agx_log("CreateShaderResourceView: NULL view (samples zeros, the device stays): %s; resource %s %llux%u fmt %u mips %u slices %u layout %u, view dim %u fmt %u mips %u+%u slices %u+%u plane %u",
                        why, r ? "2-D" : "none", r ? (unsigned long long)r->width : 0ull, r ? (unsigned)r->height : 0u, r ? (unsigned)r->format : 0u, (unsigned)rmips, (unsigned)rslices,
                        r ? (unsigned)r->layout : 0u, (unsigned)a->ResourceDimension, (unsigned)a->Format, (unsigned)m, (unsigned)n, (unsigned)fs, (unsigned)cnt, (unsigned)v->PlaneSlice);
            return;
        }
        ds->res = r;
        ds->u.srv.array_size = cnt > 1 ? cnt : 1u;        /* section 16: a Texture2DArray view of cnt slices from first_slice */
        ds->u.srv.first_slice = fs;
        ds->u.srv.mip_levels = n;                         /* a chain view: the generator builds those levels */
        ds->u.srv.most_detailed_mip = m;
    }
}

VOID APIENTRY agx_device_pfnCreateConstantBufferView(D3D12DDI_HDEVICE h, CONST D3D12DDI_CONSTANT_BUFFER_VIEW_DESC *a, D3D12DDI_CPU_DESCRIPTOR_HANDLE dest)
{
    agx_device *d = agx_device_from_handle(h);
    agx_descriptor *ds = (agx_descriptor *)dest.ptr;

    if (!a || !ds) {
        agx_set_device_error(d, E_INVALIDARG);
        return;
    }
    memset(ds, 0, sizeof *ds);
    ds->magic = AGX_MAGIC_DESC;
    ds->kind = AGX_DESC_CBV;
    ds->u.cbv.gpu_va = (uint64_t)a->BufferLocation;
    ds->u.cbv.size_bytes = (uint32_t)a->SizeInBytes;
}

/* CreateUnorderedAccessView: a software record only (agx_uav); the null UAV D3D11On12 creates for every dimension at device init needs no resource.  The hardware write state is not encoded (AGX UNRESOLVED(uav-hw-state)) */
VOID APIENTRY agx_device_pfnCreateUnorderedAccessView(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 *a, D3D12DDI_CPU_DESCRIPTOR_HANDLE dest)
{
    agx_device *d = agx_device_from_handle(h);
    agx_descriptor *ds = (agx_descriptor *)dest.ptr;
    agx_resource *r;
    agx_uav_in in;
    const char *why = "";

    if (!a || !ds) {
        agx_set_device_error(d, E_INVALIDARG);
        return;
    }
    memset(&in, 0, sizeof in);
    in.dimension = (uint32_t)a->ResourceDimension;
    in.view_format = (uint32_t)a->Format;
    r = resource_of(a->hDrvResource);
    if (a->hDrvResource.pDrvPrivate && !r) {
        agx_log("CreateUnorderedAccessView: the resource handle is not one of ours");
        agx_set_device_error(d, E_INVALIDARG);
        return;
    }
    if (r) {
        in.has_res = 1;
        in.res_is_buffer = r->type == D3D12DDI_RT_BUFFER;
        in.res_gpu_va = r->gpu_va; in.res_size_bytes = r->size_bytes; in.res_id = r->id;
        in.res_width = (uint32_t)r->width; in.res_height = r->height; in.res_format = (uint32_t)r->format; in.res_layout = r->layout;
    }
    switch (a->ResourceDimension) {
    case D3D12DDI_RD_BUFFER:
        in.first_element = a->Buffer.FirstElement; in.num_elements = a->Buffer.NumElements; in.stride = a->Buffer.StructureByteStride;
        in.raw = (a->Buffer.Flags & D3D12DDI_BUFFER_UAV_FLAG_RAW) != 0;
        break;
    case D3D12DDI_RD_TEXTURE1D:
        in.mip = a->Tex1D.MipSlice; in.first_slice = a->Tex1D.FirstArraySlice; in.array_size = a->Tex1D.ArraySize;
        break;
    case D3D12DDI_RD_TEXTURE2D:
        in.mip = a->Tex2D.MipSlice; in.first_slice = a->Tex2D.FirstArraySlice; in.array_size = a->Tex2D.ArraySize; in.plane_or_wsize = a->Tex2D.PlaneSlice;
        break;
    case D3D12DDI_RD_TEXTURE3D:
        in.mip = a->Tex3D.MipSlice; in.first_w = a->Tex3D.FirstW; in.plane_or_wsize = a->Tex3D.WSize;
        break;
    default:
        break;
    }
    memset(ds, 0, sizeof *ds);
    if (agx_uav_build(&in, &ds->u.uav, &why) != AGX_UAV_OK) {
        agx_log("CreateUnorderedAccessView: %s", why);
        agx_set_device_error(d, E_INVALIDARG);
        return;
    }
    ds->magic = AGX_MAGIC_DESC;
    ds->kind = AGX_DESC_UAV;
    ds->res = r;
    ds->format = (uint32_t)a->Format;
}

/* the descriptors are flat memory: ranges are copied one descriptor at a time, destination ranges filled in order from the source ranges */
VOID APIENTRY agx_device_pfnCopyDescriptors(D3D12DDI_HDEVICE h, UINT NumDestDescriptorRanges, CONST D3D12DDI_CPU_DESCRIPTOR_HANDLE *pDestStarts, CONST UINT *pDestSizes,
                                            UINT NumSrcDescriptorRanges, CONST D3D12DDI_CPU_DESCRIPTOR_HANDLE *pSrcStarts, CONST UINT *pSrcSizes, D3D12DDI_DESCRIPTOR_HEAP_TYPE Type)
{
    UINT di = 0, doff = 0, si = 0, soff = 0;

    (void)h; (void)Type;
    while (di < NumDestDescriptorRanges && si < NumSrcDescriptorRanges) {
        UINT dsz = pDestSizes ? pDestSizes[di] : 1, ssz = pSrcSizes ? pSrcSizes[si] : 1;
        UINT n = dsz - doff < ssz - soff ? dsz - doff : ssz - soff;

        if (n && pDestStarts[di].ptr && pSrcStarts[si].ptr)
            memmove((uint8_t *)pDestStarts[di].ptr + (SIZE_T)doff * sizeof(agx_descriptor), (const uint8_t *)pSrcStarts[si].ptr + (SIZE_T)soff * sizeof(agx_descriptor), (SIZE_T)n * sizeof(agx_descriptor));
        doff += n; soff += n;
        if (doff >= dsz) { di++; doff = 0; }
        if (soff >= ssz) { si++; soff = 0; }
    }
}

VOID APIENTRY agx_device_pfnCreateSampler(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_SAMPLER *a, D3D12DDI_CPU_DESCRIPTOR_HANDLE dest)
{
    agx_device *d = agx_device_from_handle(h);
    agx_descriptor *ds = (agx_descriptor *)dest.ptr;
    const D3D12DDI_SAMPLER_DESC *sd;

    if (!a || !a->pSamplerDesc || !ds) {
        agx_set_device_error(d, E_INVALIDARG);
        return;
    }
    sd = a->pSamplerDesc;
    memset(ds, 0, sizeof *ds);
    ds->magic = AGX_MAGIC_DESC;
    ds->kind = AGX_DESC_SAMPLER;
    ds->u.smp.filter = (uint32_t)sd->Filter;
    ds->u.smp.addr_u = (uint32_t)sd->AddressU;
    ds->u.smp.addr_v = (uint32_t)sd->AddressV;
    ds->u.smp.addr_w = (uint32_t)sd->AddressW;
    ds->u.smp.mip_lod_bias = sd->MipLODBias;
    ds->u.smp.max_anisotropy = sd->MaxAnisotropy;
    ds->u.smp.compare_func = (uint32_t)sd->ComparisonFunc;
    ds->u.smp.border[0] = sd->BorderColor[0];
    ds->u.smp.border[1] = sd->BorderColor[1];
    ds->u.smp.border[2] = sd->BorderColor[2];
    ds->u.smp.border[3] = sd->BorderColor[3];
    ds->u.smp.min_lod = sd->MinLOD;
    ds->u.smp.max_lod = sd->MaxLOD;
}

int agx_target_from_resource(const agx_resource *r, agx_target *out)
{
    if (!r || r->magic != AGX_MAGIC_RESOURCE)
        return -1;
    memset(out, 0, sizeof *out);
    out->gpu_va = r->gpu_va;
    out->size_bytes = r->size_bytes;
    out->width = (uint32_t)r->width;
    out->height = r->height;
    out->pitch_bytes = r->pitch_bytes;
    {
        const agx_gen1_rtfmt *rf = agx_gen1_rt_format((uint32_t)r->format);

        out->format = rf ? rf->abi : agx_gen1_zs_class((uint32_t)r->format) ? AGX_FMT_D32_FLOAT : AGX_FMT_RGBA8_UNORM;     /* the six 8-bit formats have ABI ids, depth32_float has the depth id; another format keeps RGBA8 (the generators refuse it) */
    }
    out->dxgi_format = (uint32_t)r->format;
    out->resource_id = r->id;
    out->layout = r->layout;
    out->linrt = r->linrt;
    return 0;
}

int agx_target_from_cpu_descriptor(D3D12DDI_CPU_DESCRIPTOR_HANDLE h, agx_target *out)
{
    const agx_descriptor *ds = (const agx_descriptor *)h.ptr;

    if (!ds || ds->magic != AGX_MAGIC_DESC || ds->kind != AGX_DESC_RTV || !ds->res)
        return -1;
    return agx_target_from_resource(ds->res, out);
}

int agx_depth_from_cpu_descriptor(D3D12DDI_CPU_DESCRIPTOR_HANDLE h, agx_target *out)
{
    const agx_descriptor *ds = (const agx_descriptor *)h.ptr;

    if (!ds || ds->magic != AGX_MAGIC_DESC || ds->kind != AGX_DESC_DSV || !ds->res)
        return -1;
    return agx_target_from_resource(ds->res, out);
}

/* ---------------- heaps and committed resources ---------------- */

static UINT texture_pitch(UINT64 width, uint32_t bytes_per_pixel)
{
    return (UINT)ALIGN_UP(width * bytes_per_pixel, 64);   /* OPEN(pitch alignment of the hardware) */
}

/* DISPLAY.md 12.9: switch LinearRT (AGXUMD_LINRT, else HKLM\SOFTWARE\AgxUmd LinearRT; read at every resource, so a scene can set it for itself): 0 (default) every render target of a
 * generator format is the compressed target, as before; 1 a render target in a PRIMARY heap (DWM's back buffers, flip-model primaries: what dxgkrnl flips) is a LINEAR target the DCP scans as it is;
 * 2 every such render target is linear (test mode: the scenes against WARP).  Any other value is 0. */
static int linrt_mode(void)
{
    const int v = agx_kmt_knob("AGXUMD_LINRT", "LinearRT", 0);

    return v == 1 || v == 2 ? v : 0;
}

/* size/alignment the runtime should reserve for a resource description.  primary: the heap carries D3D12DDI_HEAP_FLAG_PRIMARY (0 when the caller does not know: CheckResourceAllocationInfo, a
 * placed resource); *linrt (may be NULL) = 1 for a render target made linear by LinearRT (layout AGX_LAYOUT_LINEAR, pitch = the row pitch the GPU stores at, size = agx_gen1_linrt_size) */
static HRESULT resource_sizes_ex(CONST D3D12DDIARG_CREATERESOURCE_0003 *r, int primary, UINT64 *size, UINT *pitch, uint32_t *layout, uint32_t *linrt)
{
    *pitch = 0;
    *layout = AGX_LAYOUT_LINEAR;
    if (linrt)
        *linrt = 0;
    if (r->ResourceType == D3D12DDI_RT_BUFFER) {
        if (r->Width == 0)
            return E_INVALIDARG;
        *size = ALIGN_UP(r->Width, PAGE);
        return S_OK;
    }
    if (r->ResourceType == D3D12DDI_RT_TEXTURE2D) {
        uint32_t bpp = agx_front_format_bytes((uint32_t)r->Format);      /* RGBA8, BGRA8, D32_FLOAT, D16_UNORM */

        if (r->Flags & D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL) {
            /* a depth-stencil resource (agx-depth): depth32_float only, the compressed plane of the size rule at the VA behind the colour allocation of the layout; every other depth format / MSAA /
             * mips / arrays is refused with the reason (never approximated, no linear fallback: the generator cannot read it) */
            uint64_t dbytes = 0, dva = 0;
            const char *why = "";

            if (r->Width == 0 || r->Width > AGX_SUBMIT_MAX_DIM || r->Height == 0 || r->Height > AGX_SUBMIT_MAX_DIM || r->DepthOrArraySize > 1 ||
                agx_front_depth_layout((uint32_t)r->Width, r->Height, (uint32_t)r->Format, r->SampleDesc.Count, r->MipLevels, &dbytes, &dva, &why) != 0) {
                agx_log("CreateResource: depth-stencil resource %llux%u format %u refused: %s", (unsigned long long)r->Width, (unsigned)r->Height, (unsigned)r->Format,
                        why && why[0] ? why : "extent / array size outside the generator's class (1..16384, one slice)");
                return DXGI_ERROR_UNSUPPORTED;
            }
            *layout = AGX_LAYOUT_COMPRESSED;
            *pitch = (UINT)(r->Width * 4);          /* no row pitch in a compressed plane: the row bytes (like the colour target) */
            *size = ALIGN_UP(dbytes, PAGE);
            return S_OK;
        }

        const agx_gen1_texfmt *btf = agx_gen1_tex_format((uint32_t)r->Format);

        if (btf && btf->bw > 1) {                 /* BC1 / 3 / 4 / 5 / 6H / 7: a texture of blocks, one level, sampled only (no render target, no readback) */
            if (r->Width == 0 || r->Width > AGX_SUBMIT_MAX_DIM || r->Height == 0 || r->Height > AGX_SUBMIT_MAX_DIM || r->DepthOrArraySize > 1 || r->MipLevels > 1 ||
                r->SampleDesc.Count > 1 || (r->Flags & (D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET | D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL)))
                return DXGI_ERROR_UNSUPPORTED;
            *pitch = (UINT)ALIGN_UP(agx_gen1_tex_row_bytes(btf, (uint32_t)r->Width), 64);
            *size = ALIGN_UP((UINT64)*pitch * agx_gen1_tex_rows(btf, r->Height), PAGE);
            if (agx_gen1_tex_inplace_tw(btf, r->Width, r->Height, 1, 1))     /* D3D11-PATH D.14: too large for the pool: the twiddled blocks behind the linear rows, sampled in place */
                *size = ALIGN_UP(agx_gen1_tex_tw_alloc(btf, (uint32_t)r->Width, r->Height, 1), PAGE);
            return S_OK;
        }
        if (bpp != 0 && r->DepthOrArraySize > 1 && r->DepthOrArraySize <= AGX_MAX_ARRAY_SLICES && r->Width && r->Width <= AGX_GEN1_MAX_TEX && r->Height && r->Height <= AGX_GEN1_MAX_TEX &&
            r->MipLevels <= 1 && r->SampleDesc.Count <= 1 && !(r->Flags & (D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET | D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL | D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS))) {
            /* section 16: a sampled 2-D array texture (one level): linear slices one behind the other (the CPU upload writes slice s at s * pitch * height); the texture paths swizzle every
             * slice into the array's GPU layout (agxumd_gen1.c build_array_one) */
            *pitch = texture_pitch(r->Width, bpp);
            *size = ALIGN_UP((UINT64)*pitch * r->Height * r->DepthOrArraySize, PAGE);
            return S_OK;
        }
        if (agx_gen1_mip_texture_ok(btf, r->Width, r->Height, r->DepthOrArraySize, r->MipLevels, r->SampleDesc.Count,
                                    (r->Flags & (D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET | D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL | D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS)) != 0)) {
            /* a sampled texture with a mip chain: every level linear in the texture's own allocation (agx_gen1_mip_offset); the CPU upload writes any level, the generator reads the ones no whole-level copy of the list carried */
            *pitch = (UINT)agx_gen1_mip_pitch(btf, (uint32_t)r->Width, 0);
            *size = ALIGN_UP(agx_gen1_mip_chain_bytes(btf, (uint32_t)r->Width, r->Height, r->MipLevels), PAGE);
            if (agx_gen1_tex_inplace_tw(btf, r->Width, r->Height, r->MipLevels, 1))   /* D3D11-PATH D.14: too large for the pool: the twiddled chain behind the linear one, sampled in place */
                *size = ALIGN_UP(agx_gen1_tex_tw_alloc(btf, (uint32_t)r->Width, r->Height, r->MipLevels), PAGE);
            return S_OK;
        }
        if (r->Format == DXGI_FORMAT_NV12) {
            /* VIDEO.md step 2: an NV12 texture is a video-processor input only (agxumd_video.h): linear, the Y rows then the CbCr rows at pitch * height, written by the CPU upload of its two
             * plane subresources (CopyTextureRegion, R8 / R8G8 footprints).  Even extent, one level, one slice; no render target, depth, UAV or decoder output (no SRV of a plane is built) */
            if (r->Width == 0 || r->Width > AGX_SUBMIT_MAX_DIM || r->Height == 0 || r->Height > AGX_SUBMIT_MAX_DIM || ((r->Width | r->Height) & 1) || r->DepthOrArraySize > 1 ||
                r->MipLevels > 1 || r->SampleDesc.Count > 1 ||
                (r->Flags & (D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET | D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL | D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS))) {
                agx_log("CreateResource: NV12 %llux%u (levels %u, slices %u, flags 0x%x) refused: an even-sized one-level texture without target / UAV flags is the processor input that exists",
                        (unsigned long long)r->Width, (unsigned)r->Height, (unsigned)r->MipLevels, (unsigned)r->DepthOrArraySize, (unsigned)r->Flags);
                return DXGI_ERROR_UNSUPPORTED;
            }
            *pitch = texture_pitch(r->Width, 1);
            *size = ALIGN_UP(agx_vid_nv12_bytes(*pitch, r->Height), PAGE);   /* AVD-WDDM.md 2.4: CbCr at pitch * align32(height); also the AVD decode output */
            return S_OK;
        }
        if (bpp == 0 || r->Width == 0 || r->Width > AGX_SUBMIT_MAX_DIM || r->Height == 0 ||
            r->Height > AGX_SUBMIT_MAX_DIM || r->DepthOrArraySize > 1 || r->MipLevels > 1 || r->SampleDesc.Count > 1)
            return DXGI_ERROR_UNSUPPORTED;
        *pitch = texture_pitch(r->Width, bpp);
        *size = ALIGN_UP((UINT64)*pitch * r->Height, PAGE);
        /* a render target of the six 8-bit formats (any size) is the generator's compressed target: data plane + tag plane, the allocation of agx_gen1_rt_size (agx_front_texture_layout_ex) */
        agx_front_texture_layout_ex((uint32_t)r->Width, r->Height, (uint32_t)r->Format, (r->Flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET) != 0, *size, layout, size);
        if (*layout == AGX_LAYOUT_COMPRESSED && !(r->Flags & D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL)) {
            const int mode = linrt_mode();
            uint32_t lp = 0;
            uint64_t la = 0;

            if ((mode == 2 || (mode == 1 && primary)) && agx_gen1_linrt_size(agx_gen1_rt_format((uint32_t)r->Format), (uint32_t)r->Width, r->Height, &lp, &la) == 0) {
                /* DISPLAY.md 12.9: the linear target (rows of lp bytes, no tag plane); the allocation is the larger of the compressed rule and the rows, so a heap the runtime sized with the
                 * compressed rule (CheckResourceAllocationInfo does not know the heap is PRIMARY) holds it at the layout VA */
                *layout = AGX_LAYOUT_LINEAR;
                *pitch = lp;
                *size = ALIGN_UP(la, PAGE);
                if (linrt)
                    *linrt = 1;
                return S_OK;
            }
        }
        if (*layout == AGX_LAYOUT_COMPRESSED)     /* no row pitch in a compressed target: the descriptor's pitch is the row bytes, so pitch * height never exceeds the data plane (a 1 x 16384 target: 64-aligned rows would) */
            *pitch = (UINT)(r->Width * bpp);
        *size = ALIGN_UP(*size, PAGE);
        return S_OK;
    }
    return DXGI_ERROR_UNSUPPORTED;
}

static HRESULT resource_sizes(CONST D3D12DDIARG_CREATERESOURCE_0003 *r, UINT64 *size, UINT *pitch, uint32_t *layout)
{
    return resource_sizes_ex(r, 0, size, pitch, layout, NULL);
}

D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY agx_device_pfnCalcPrivateHeapAndResourceSizes(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATEHEAP_0001 *hd,
                                                                                         CONST D3D12DDIARG_CREATERESOURCE_0003 *rd,
                                                                                         D3D12DDI_HPROTECTEDRESOURCESESSION_0030 ps)
{
    D3D12DDI_HEAP_AND_RESOURCE_SIZES s;

    (void)h; (void)hd; (void)rd; (void)ps;
    s.Heap = sizeof(agx_heap);
    s.Resource = sizeof(agx_resource);
    return s;
}

VOID APIENTRY agx_device_pfnCheckResourceAllocationInfo(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATERESOURCE_0003 *rd,
                                                        D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS flags, UINT32 align, UINT nodes,
                                                        D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *info)
{
    UINT64 size;
    UINT pitch;
    uint32_t layout;
    HRESULT hr;

    (void)flags; (void)nodes;
    memset(info, 0, sizeof *info);
    hr = resource_sizes(rd, &size, &pitch, &layout);
    if (FAILED(hr)) {
        /* D3D11-PATH D.12: this refusal removes the device (DWM's 1024 x 1 x 11-level gradient texture did, silently, 25 times a second): always say which resource it was */
        agx_log("CheckResourceAllocationInfo: type %u %llux%u array/depth %u mips %u format %u samples %u flags 0x%x: 0x%08x, the device is removed", (unsigned)rd->ResourceType,
                (unsigned long long)rd->Width, (unsigned)rd->Height, (unsigned)rd->DepthOrArraySize, (unsigned)rd->MipLevels, (unsigned)rd->Format, (unsigned)rd->SampleDesc.Count,
                (unsigned)rd->Flags, (unsigned)hr);
        agx_set_device_error(agx_device_from_handle(h), hr);
        return;
    }
    info->ResourceDataSize = size;
    info->ResourceDataAlignment = align > MIN_RESOURCE_ALIGN ? align : MIN_RESOURCE_ALIGN;
    info->AdditionalDataHeaderAlignment = 1;
    info->AdditionalDataAlignment = 1;
    info->Layout = D3D12DDI_TL_ROW_MAJOR;      /* the only layout reported in GetCaps */
}

VOID APIENTRY agx_device_pfnCheckExistingResourceAllocationInfo(D3D12DDI_HDEVICE h, D3D12DDI_HRESOURCE hr, D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *info)
{
    agx_resource *r = (agx_resource *)hr.pDrvPrivate;

    memset(info, 0, sizeof *info);
    if (!r || r->magic != AGX_MAGIC_RESOURCE) {
        agx_set_device_error(agx_device_from_handle(h), E_INVALIDARG);
        return;
    }
    info->ResourceDataSize = ALIGN_UP(r->size_bytes, PAGE);
    info->ResourceDataAlignment = MIN_RESOURCE_ALIGN;
    info->AdditionalDataHeaderAlignment = 1;
    info->AdditionalDataAlignment = 1;
    info->Layout = D3D12DDI_TL_ROW_MAJOR;
}

VOID APIENTRY agx_device_pfnCheckSubresourceInfo(D3D12DDI_HDEVICE h, D3D12DDI_HRESOURCE hr, UINT sub, D3D12DDI_SUBRESOURCE_INFO *info)
{
    agx_resource *r = (agx_resource *)hr.pDrvPrivate;

    memset(info, 0, sizeof *info);
    if (!r || r->magic != AGX_MAGIC_RESOURCE) {
        agx_set_device_error(agx_device_from_handle(h), E_INVALIDARG);
        return;
    }
    if (r->type == D3D12DDI_RT_BUFFER) {
        info->RowStride = r->size_bytes;
        info->DepthStride = r->size_bytes;
    } else {
        info->RowStride = r->pitch_bytes;
        info->DepthStride = (UINT64)r->pitch_bytes * r->height;
        if (sub > 0 && r->mip_levels > 1 && sub < r->mip_levels && agx_gen1_tex_format((uint32_t)r->format)) {      /* a level of the linear chain */
            const agx_gen1_texfmt *tf = agx_gen1_tex_format((uint32_t)r->format);

            info->RowStride = agx_gen1_mip_pitch(tf, (uint32_t)r->width, sub);
            info->DepthStride = (UINT64)info->RowStride * agx_gen1_tex_rows(tf, r->height >> sub ? r->height >> sub : 1u);
        }
    }
}

D3D12DDI_GPU_VIRTUAL_ADDRESS APIENTRY agx_device_pfnCheckResourceVirtualAddress(D3D12DDI_HDEVICE h, D3D12DDI_HRESOURCE hr)
{
    agx_resource *r = (agx_resource *)hr.pDrvPrivate;

    (void)h;
    return (r && r->magic == AGX_MAGIC_RESOURCE) ? r->gpu_va : 0;
}

HRESULT APIENTRY agx_device_pfnCreateHeapAndResource(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATEHEAP_0001 *hd, D3D12DDI_HHEAP hheap,
                                                     D3D12DDI_HRTRESOURCE rt, CONST D3D12DDIARG_CREATERESOURCE_0003 *rd,
                                                     CONST D3D12DDI_CLEAR_VALUES *clear, D3D12DDI_HPROTECTEDRESOURCESESSION_0030 ps,
                                                     D3D12DDI_HRESOURCE hres)
{
    agx_device *d = agx_device_from_handle(h);
    agx_heap *heap = (agx_heap *)hheap.pDrvPrivate;
    agx_resource *res = (agx_resource *)hres.pDrvPrivate;
    UINT64 rsize = 0, offset = 0;
    UINT pitch = 0;
    uint32_t layout = AGX_LAYOUT_LINEAR, linrt = 0;
    int created_heap = 0, gpu_only = 0;
    HRESULT hr;

    (void)clear; (void)ps;
    if (!d || (!hd && !rd))
        return E_INVALIDARG;
    if (rd) {
        hr = resource_sizes_ex(rd, hd && (hd->Flags & D3D12DDI_HEAP_FLAG_PRIMARY) && rd->ResourceType == D3D12DDI_RT_TEXTURE2D, &rsize, &pitch, &layout, &linrt);
        if (FAILED(hr))
            return hr;
    }
    if (hd) {
        /* UMA: every allocation lives in the one CpuVisible 64 KB-page segment (MEMORY-MODEL.md 6.2), so all of them are CPU visible; the readback decode and the tag-plane pre-fill lock them */
        uint32_t flags = AGX_KMT_ALLOC_CPU_VISIBLE;
        const uint32_t primary = (hd->Flags & D3D12DDI_HEAP_FLAG_PRIMARY) && rd && rd->ResourceType == D3D12DDI_RT_TEXTURE2D ? AGX_KMT_ALLOC_PRIMARY : 0u; /* DISPLAY.md 2A: a scan-out surface (DWM / flip-model primaries) */
        const agx_gen1_texfmt *btf = (rd && rd->ResourceType == D3D12DDI_RT_TEXTURE2D) ? agx_gen1_tex_format((uint32_t)rd->Format) : NULL;
        const int block_tex = (btf && btf->bw > 1) ||   /* BC: plain memory of blocks, no target semantics in the KMD (the allocation is a buffer, the generator swizzles it when it samples) */
                              (rd && rd->ResourceType == D3D12DDI_RT_TEXTURE2D && rd->Format == DXGI_FORMAT_NV12);   /* VIDEO.md step 2: NV12 planes, CPU-read by the video processor only */
        uint32_t kind = (rd && rd->ResourceType == D3D12DDI_RT_TEXTURE2D && !block_tex) ? AGX_ALLOC_KIND_TARGET : AGX_ALLOC_KIND_BUFFER;
        UINT64 bytes = hd->ByteSize;
        agx_kmt_alloc_req rq;

        if (bytes == 0 || (rd && bytes < rsize))
            bytes = rd ? rsize : 0;
        if (bytes == 0)
            return E_INVALIDARG;
        memset(heap, 0, sizeof *heap);
        heap->dev = d;
        heap->rt = rt;
        heap->byte_size = ALIGN_UP(bytes, PAGE);
        heap->cpu_page = hd->CPUPageProperty;
        heap->heap_flags = (unsigned)hd->Flags;
        memset(&rq, 0, sizeof rq);
        rq.size = heap->byte_size;
        rq.kind = kind;
        rq.flags = flags | (kind == AGX_ALLOC_KIND_TARGET ? primary : 0u);
        rq.rt_resource = rt.handle;
        rq.heap_type = hd->CPUPageProperty == D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE ? 0u : (hd->CPUPageProperty == D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE ? 1u : 2u);
        if (rd)
            agx_log("CreateHeapAndResource: type %u flags 0x%x layout %u rsize 0x%llx heap 0x%llx fmt %u heap flags 0x%x%s%s%s", (unsigned)rd->ResourceType, (unsigned)rd->Flags, (unsigned)layout, (unsigned long long)rsize, (unsigned long long)heap->byte_size, (unsigned)rd->Format,
                    (unsigned)hd->Flags, (hd->Flags & D3D12DDI_HEAP_FLAG_PRIMARY) ? " PRIMARY" : "", (rd->ResourceType == D3D12DDI_RT_TEXTURE2D && rd->Width * (UINT64)rd->Height >= 1000000ull) ? " (large 2-D: DISPLAY.md 19)" : "",
                    linrt ? " LINEAR render target (LinearRT, DISPLAY.md 12.9)" : "");
        if (rd && rd->ResourceType == D3D12DDI_RT_TEXTURE2D && (rd->Flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET) && agx_primary_format_displayable((uint32_t)rd->Format) &&
            rd->Width * (UINT64)rd->Height >= 1000000ull) {
            /* PRIMARYLOSS.md: a screen-sized scan-out-format target (DWM's swap chain buffers are among them): the gate's prediction next to what the runtime passed.  PRIMARY with
             * "strips" = the analysis is wrong; no PRIMARY with "kept" = the primary desc never reached d3d11on12 (or the heap is not a swap chain buffer) */
            struct agx_primary_gate_in gi = g_agx_primary_in;
            const char *why = "";
            int keep;

            gi.cross_adapter = (rd->Flags & D3D12DDI_RESOURCE_FLAG_0003_CROSS_ADAPTER) ? 1 : 0;
            gi.dxgi_format = (uint32_t)rd->Format;
            keep = agx_primary_gate(&gi, &why);
            agx_log("primary gate: %llux%u fmt %u resource flags 0x%x heap flags 0x%x PRIMARY %u: DisplaySupported %d DirectFlip %d cross-adapter %d scan-out format %d -> d3d12core %s (%s)",
                    (unsigned long long)rd->Width, (unsigned)rd->Height, (unsigned)rd->Format, (unsigned)rd->Flags, (unsigned)hd->Flags, (hd->Flags & D3D12DDI_HEAP_FLAG_PRIMARY) ? 1u : 0u,
                    gi.display_supported, gi.direct_flip, gi.cross_adapter, agx_primary_format_displayable(gi.dxgi_format), keep > 0 ? "keeps ALLOW_DISPLAY when asked" : keep == 0 ? "strips ALLOW_DISPLAY" : "unknown", why);
        }
        if (rd && rd->ResourceType == D3D12DDI_RT_TEXTURE2D && !block_tex) {
            rq.layout = layout;
            rq.width = (uint32_t)rd->Width;
            rq.height = rd->Height;
            rq.pitch_bytes = layout == AGX_LAYOUT_COMPRESSED ? 0 : pitch;
            {
                const agx_gen1_rtfmt *rf = agx_gen1_rt_format((uint32_t)rd->Format);

                rq.format = (rd->Flags & D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL) ? AGX_FMT_D32_FLOAT : rf ? rf->abi : 0;
            }
            if (layout == AGX_LAYOUT_COMPRESSED && (rd->Flags & D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL) && (heap->byte_size == rsize || heap->byte_size == ALIGN_UP(rsize, AGX_VIDMM_PAGE))) {
                /* the depth plane is mapped where the layout puts it: behind the allocation of a 4-byte colour target of the same size (agx_gen1_depth_va).  A colour target of another
                 * allocation (r8 / rg8 targets: smaller planes) moves it: the generator refuses that pass with the layout reason (AGX UNRESOLVED(depth-placement)) */
                uint64_t dva = 0;

                if (agx_front_depth_layout((uint32_t)rd->Width, rd->Height, (uint32_t)rd->Format, 1, 1, NULL, &dva, NULL) == 0) {
                    rq.fixed = 1;
                    rq.gpu_va = dva;
                }
            } else if ((layout == AGX_LAYOUT_COMPRESSED || linrt) && (rd->Flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET) && (heap->byte_size == rsize || heap->byte_size == ALIGN_UP(rsize, AGX_VIDMM_PAGE))) {
                /* the render target is mapped where the proven layout puts it (generator v1, AGX_GEN1_RT_VA; AGX UNRESOLVED(win-fixed-va)) */
                rq.fixed = 1;
                rq.gpu_va = AGX_GEN1_RT_VA;
            }
        }
        agx_log("CreateHeapAndResource: alloc request fixed %d va 0x%llx size 0x%llx%s", rq.fixed, (unsigned long long)rq.gpu_va, (unsigned long long)rq.size,
                (rq.flags & AGX_KMT_ALLOC_PRIMARY) ? " PRIMARY (scan-out surface, heap flags 0x10)" : "");
        {
            /* D3D11-PATH D.9: the ladder (layout VA, swapchain window, any VA, the GPU-only retry of a shared target) is agx_heap_alloc (agxumd_d3d11.c, host-tested against the fake kmt) */
            agx_heap_alloc_in in;

            memset(&in, 0, sizeof in);
            in.first = rq;
            in.target = kind == AGX_ALLOC_KIND_TARGET;
            if (rd) {
                in.width = (uint32_t)rd->Width;
                in.height = rd->Height;
                in.dxgi_format = (uint32_t)rd->Format;
            }
            in.layout = layout;
            if (agx_heap_alloc(d->kmt, &in, &d->swap_va_next, &heap->alloc, &gpu_only, agx_log) != 0)
                return E_OUTOFMEMORY;
        }
        heap->has_alloc = 1;
        heap->magic = AGX_MAGIC_HEAP;
        heap->gpu_only = gpu_only;
        created_heap = 1;
        if (gpu_only) {                                          /* no CPU view: not registered for vertex reads or the readback decode; the KMD pre-fills it */
            agx_log("CreateHeapAndResource: GPU-only target created: handle 0x%llx va 0x%llx size 0x%llx", (unsigned long long)heap->alloc.handle, (unsigned long long)heap->alloc.gpu_va,
                    (unsigned long long)heap->alloc.size);
        } else {
            (void)agx_front_heap_register(d->front, &heap->alloc);   /* vertex data in it can be read by the generator */
            (void)agx_front_mem_register(d->front, &heap->alloc);    /* CPU view for the readback decode */
            if (layout == AGX_LAYOUT_COMPRESSED)                     /* the driver's pre-fill of a compressed target (hardware fact) */
                agx_front_prefill_target_ex(d->front, &heap->alloc, (uint32_t)rd->Width, rd->Height, (uint32_t)rd->Format);
        }
    } else {
        if (!heap || heap->magic != AGX_MAGIC_HEAP)
            return E_INVALIDARG;
        /* placed resource: offset inside the existing heap.
         * OPEN(ReuseBufferGPUVA.BaseAddress.UMD.Offset is taken as the offset from the heap start; not verified) */
        if (rd && rd->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate)
            offset = rd->ReuseBufferGPUVA.BaseAddress.UMD.Offset;
    }

    if (rd) {
        if (offset + rsize > heap->byte_size) {
            if (created_heap) {
                agx_front_heap_unregister(d->front, heap->alloc.handle);
                agx_front_mem_unregister(d->front, heap->alloc.handle);
                (void)agx_kmt_free(d->kmt, &heap->alloc);
                heap->magic = 0;
            }
            return E_INVALIDARG;
        }
        memset(res, 0, sizeof *res);
        res->dev = d;
        res->heap = heap;
        res->offset = offset;
        res->gpu_va = heap->alloc.gpu_va + offset;
        res->type = rd->ResourceType;
        res->format = rd->Format;
        res->width = rd->Width;
        res->height = rd->ResourceType == D3D12DDI_RT_BUFFER ? 1 : rd->Height;
        res->pitch_bytes = pitch;
        res->array_size = rd->ResourceType == D3D12DDI_RT_TEXTURE2D && rd->DepthOrArraySize > 1 ? rd->DepthOrArraySize : 1u;
        res->size_bytes = rd->ResourceType == D3D12DDI_RT_BUFFER ? rd->Width : (UINT64)pitch * rd->Height * res->array_size;
        if (rd->ResourceType == D3D12DDI_RT_TEXTURE2D && rd->MipLevels > 1 && layout == AGX_LAYOUT_LINEAR) {
            const agx_gen1_texfmt *mtf = agx_gen1_tex_format((uint32_t)rd->Format);

            if (mtf) {                  /* resource_sizes admitted the chain: a sampled one-slice texture of a non-block format */
                res->mip_levels = rd->MipLevels;
                res->size_bytes = agx_gen1_mip_chain_bytes(mtf, (uint32_t)rd->Width, rd->Height, rd->MipLevels);
            }
        }
        res->layout = layout;
        res->linrt = linrt;
        if (layout == AGX_LAYOUT_COMPRESSED)
            res->size_bytes = rsize;                /* data plane + tag plane */
        res->flags = rd->Flags;
        res->id = agx_next_id(d);
        res->magic = AGX_MAGIC_RESOURCE;
    }
    return S_OK;
}

VOID APIENTRY agx_device_pfnDestroyHeapAndResource(D3D12DDI_HDEVICE h, D3D12DDI_HHEAP hheap, D3D12DDI_HRESOURCE hres)
{
    agx_device *d = agx_device_from_handle(h);
    agx_heap *heap = (agx_heap *)hheap.pDrvPrivate;
    agx_resource *res = (agx_resource *)hres.pDrvPrivate;

    if (res && res->magic == AGX_MAGIC_RESOURCE)
        res->magic = 0;
    if (heap && heap->magic == AGX_MAGIC_HEAP) {
        if (d && heap->has_alloc) {
            agx_front_heap_unregister(d->front, heap->alloc.handle);
            agx_front_mem_unregister(d->front, heap->alloc.handle);
            if (heap->opened)
                (void)agx_kmt_close_opened(d->kmt, &heap->alloc);     /* the runtime owns the opened handle */
            else
                (void)agx_kmt_free(d->kmt, &heap->alloc);
        }
        heap->has_alloc = 0;
        heap->magic = 0;
    }
}

HRESULT APIENTRY agx_device_pfnMapHeap(D3D12DDI_HDEVICE h, D3D12DDI_HHEAP hheap, VOID **ppData)
{
    agx_device *d = agx_device_from_handle(h);
    agx_heap *heap = (agx_heap *)hheap.pDrvPrivate;
    void *p = NULL;

    if (!d || !heap || heap->magic != AGX_MAGIC_HEAP || !ppData)
        return E_INVALIDARG;
    if (agx_kmt_lock(d->kmt, &heap->alloc, &p) != AGX_KMT_OK)
        return E_FAIL;
    heap->mapped = 1;
    *ppData = p;
    return S_OK;
}

VOID APIENTRY agx_device_pfnUnmapHeap(D3D12DDI_HDEVICE h, D3D12DDI_HHEAP hheap)
{
    agx_device *d = agx_device_from_handle(h);
    agx_heap *heap = (agx_heap *)hheap.pDrvPrivate;

    if (!d || !heap || heap->magic != AGX_MAGIC_HEAP || !heap->mapped)
        return;
    (void)agx_kmt_unlock(d->kmt, &heap->alloc);
    heap->mapped = 0;
}

/* ---------------- query heaps (stubs that keep device creation alive; the results are made by ResolveQueryData, see agx_query_fill) ---------------- */

SIZE_T APIENTRY agx_device_pfnCalcPrivateQueryHeapSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_QUERY_HEAP_0001 *a)
{
    (void)h;
    return sizeof(agx_queryheap) + (a && a->Count ? (SIZE_T)(a->Count - 1) * sizeof(uint64_t) : 0);
}

HRESULT APIENTRY agx_device_pfnCreateQueryHeap(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_QUERY_HEAP_0001 *a, D3D12DDI_HQUERYHEAP o)
{
    agx_queryheap *q = (agx_queryheap *)o.pDrvPrivate;

    (void)h;
    if (!a || !q || a->Count == 0) {
        agx_log("CreateQueryHeap refused (E_INVALIDARG, d3d12core removes the device): type %u count %u", a ? (UINT)a->Type : 0, a ? a->Count : 0);
        return E_INVALIDARG;
    }
    if ((UINT)a->Type >= 4)   /* B2 fix 2: the video query heaps (D3D11On12's decode statistics) are logged once each */
        agx_log("CreateQueryHeap: type %u count %u (no results are produced for it)", (UINT)a->Type, a->Count);
    q->magic = AGX_MAGIC_QUERYHEAP;
    q->type = (uint32_t)a->Type;
    q->count = a->Count;
    memset(q->ts, 0, (size_t)a->Count * sizeof q->ts[0]);
    return S_OK;
}

VOID APIENTRY agx_device_pfnDestroyQueryHeap(D3D12DDI_HDEVICE h, D3D12DDI_HQUERYHEAP o)
{
    agx_queryheap *q = (agx_queryheap *)o.pDrvPrivate;

    (void)h;
    if (q)
        q->magic = 0;
}

/* ---------------- shared resources: the opening side ---------------- */

D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY agx_device_pfnCalcPrivateOpenedHeapAndResourceSizes(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_OPENHEAP_0003 *a, D3D12DDI_HPROTECTEDRESOURCESESSION_0030 ps)
{
    D3D12DDI_HEAP_AND_RESOURCE_SIZES s;

    (void)h; (void)a; (void)ps;
    s.Heap = sizeof(agx_heap);
    s.Resource = sizeof(agx_resource);
    return s;
}

/* The creator's CreateHeapAndResource gave the KMD an agx_alloc_priv (size, layout, extent, format); dxgkrnl hands it back as the private data of the opened allocation.  The resource is rebuilt from
 * it: a buffer, or the 2D texture of the six generator formats / depth32, in the creator's layout (a rendered target stays COMPRESSED and is mapped at any VA here, so a draw into it is refused by the
 * generators' fixed-VA rule; since D3D11-PATH D.7 it can be sampled in place: CreateShaderResourceView accepts it and the generator points the compressed read state at its planes).
 * AGX UNRESOLVED(shared-open): dxgkrnl returning that private data for an allocation the KMD's AgxDdiOpenAllocation accepted is [doc], not observed. */
HRESULT APIENTRY agx_device_pfnOpenHeapAndResource(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_OPENHEAP_0003 *a, D3D12DDI_HHEAP hheap, D3D12DDI_HRTRESOURCE rt,
                                                   D3D12DDI_HPROTECTEDRESOURCESESSION_0030 ps, D3D12DDI_HRESOURCE hres)
{
    agx_device *d = agx_device_from_handle(h);
    agx_heap *heap = (agx_heap *)hheap.pDrvPrivate;
    agx_resource *res = (agx_resource *)hres.pDrvPrivate;
    agx_shared_desc sd;
    const char *why = "";
    const D3DDDI_OPENALLOCATIONINFO *oi;

    (void)ps;
    if (!d || !a || !heap || !res || a->NumAllocations != 1 || !a->pOpenAllocationInfo)
        return E_INVALIDARG;
    oi = &a->pOpenAllocationInfo[0];
    memset(heap, 0, sizeof *heap);
    /* D3D11-PATH D.9: decode + map in agx_shared_open (agxumd_d3d11.c, host-tested create-in-one-process / open-in-another against the fake kmt) */
    if (agx_shared_open(d->kmt, oi->PrivateDriverDataSize ? oi->pPrivateDriverData : a->pPrivateDriverData, oi->PrivateDriverDataSize ? oi->PrivateDriverDataSize : a->PrivateDriverDataSize,
                        (uint64_t)oi->hAllocation, &sd, &heap->alloc, &why) != 0) {
        agx_log("OpenHeapAndResource: allocation 0x%x (private data %u bytes): %s", (unsigned)oi->hAllocation, (unsigned)oi->PrivateDriverDataSize, why);
        return sd.size_bytes ? E_FAIL : E_INVALIDARG;
    }
    agx_log("OpenHeapAndResource: allocation 0x%x opened at 0x%llx: %s %ux%u layout %u%s", (unsigned)oi->hAllocation, (unsigned long long)heap->alloc.gpu_va, sd.is_buffer ? "buffer" : "texture",
            sd.width, sd.height, sd.layout, sd.gpu_only ? " (GPU-only)" : "");
    heap->dev = d;
    heap->rt = rt;
    heap->byte_size = ALIGN_UP(sd.size_bytes, PAGE);
    heap->opened = 1;
    heap->gpu_only = sd.gpu_only;   /* swap2: the creator's GPU-only target (CpuVisible 0 in the KMD): no CPU view here either */
    heap->has_alloc = 1;
    heap->magic = AGX_MAGIC_HEAP;
    if (!heap->gpu_only) {
        (void)agx_front_heap_register(d->front, &heap->alloc);
        (void)agx_front_mem_register(d->front, &heap->alloc);
    }
    memset(res, 0, sizeof *res);
    res->dev = d;
    res->heap = heap;
    res->gpu_va = heap->alloc.gpu_va;
    res->flags = (D3D12DDI_RESOURCE_FLAGS_0003)0;
    if (sd.is_buffer) {
        res->type = D3D12DDI_RT_BUFFER;
        res->format = DXGI_FORMAT_UNKNOWN;
        res->width = sd.size_bytes;
        res->height = 1;
        res->size_bytes = sd.size_bytes;
        res->layout = AGX_LAYOUT_LINEAR;
    } else {
        res->type = D3D12DDI_RT_TEXTURE2D;
        res->format = (DXGI_FORMAT)sd.dxgi_format;
        res->width = sd.width;
        res->height = sd.height;
        res->pitch_bytes = sd.pitch_bytes;
        res->layout = sd.layout;
        res->size_bytes = sd.layout == AGX_LAYOUT_COMPRESSED ? heap->byte_size : (UINT64)sd.pitch_bytes * sd.height;
        if (sd.layout == AGX_LAYOUT_COMPRESSED)
            res->flags = agx_gen1_zs_class(sd.dxgi_format) ? D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL : D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET;
    }
    res->id = agx_next_id(d);
    res->magic = AGX_MAGIC_RESOURCE;
    return S_OK;
}

/* ---------------- residency ---------------- */

static HRESULT collect_handles(CONST D3D12DDI_HANDLE_AND_TYPE *objs, UINT n, uint64_t **out, uint32_t *count)
{
    uint64_t *list = (uint64_t *)malloc(sizeof *list * (n ? n : 1));
    uint32_t c = 0;
    UINT i;

    if (!list)
        return E_OUTOFMEMORY;
    for (i = 0; i < n; i++) {
        switch (objs[i].Type) {
        case D3D12DDI_HT_HEAP: {
            agx_heap *hp = (agx_heap *)objs[i].Handle;
            if (hp && hp->magic == AGX_MAGIC_HEAP && hp->has_alloc)
                list[c++] = hp->alloc.handle;
            break;
        }
        case D3D12DDI_HT_0012_RESOURCE: {
            agx_resource *r = (agx_resource *)objs[i].Handle;
            if (r && r->magic == AGX_MAGIC_RESOURCE && r->heap && r->heap->has_alloc)
                list[c++] = r->heap->alloc.handle;
            break;
        }
        case D3D12DDI_HT_DESCRIPTOR_HEAP:
        case D3D12DDI_HT_QUERY_HEAP:
            break;                           /* CPU memory only: nothing to make resident */
        default:
            free(list);
            return E_INVALIDARG;
        }
    }
    *out = list;
    *count = c;
    return S_OK;
}

HRESULT APIENTRY agx_device_pfnMakeResident(D3D12DDI_HDEVICE h, D3D12DDIARG_MAKERESIDENT_0001 *a)
{
    agx_device *d = agx_device_from_handle(h);
    uint64_t *list = NULL, fence = 0;
    uint32_t count = 0;
    HRESULT hr;
    int rc;

    if (!d || !a || a->NumAdapters != 1 || !a->pRTPagingQueue || !a->pPagingFenceValue)
        return E_INVALIDARG;
    hr = collect_handles(a->pObjects, a->NumObjects, &list, &count);
    if (FAILED(hr))
        return hr;
    a->WaitMask = 0;
    *a->pPagingFenceValue = 0;
    rc = agx_kmt_make_resident(d->kmt, a->pRTPagingQueue[0].handle, list, count, &fence);
    free(list);
    if (rc == AGX_KMT_E_PENDING) {
        *a->pPagingFenceValue = fence;
        a->WaitMask = 1;
        return E_PENDING;
    }
    if (rc != AGX_KMT_OK)
        return E_FAIL;
    *a->pPagingFenceValue = fence;
    return S_OK;
}

HRESULT APIENTRY agx_device_pfnEvict(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_EVICT *a)
{
    agx_device *d = agx_device_from_handle(h);
    uint64_t *list = NULL;
    uint32_t count = 0;
    HRESULT hr;
    int rc;

    if (!d || !a)
        return E_INVALIDARG;
    hr = collect_handles(a->pObjects, a->NumObjects, &list, &count);
    if (FAILED(hr))
        return hr;
    rc = agx_kmt_evict(d->kmt, list, count);
    free(list);
    return rc == AGX_KMT_OK ? S_OK : E_FAIL;
}

/* ---------------- small adapter-ish queries ---------------- */

UINT APIENTRY agx_device_pfnGetImplicitPhysicalAdapterMask(D3D12DDI_HDEVICE h)
{
    (void)h;
    return 0;                               /* single adapter, no implicit linking (same answer as the compute sample) */
}

UINT APIENTRY agx_device_pfnGetPresentPrivateDriverDataSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_PRESENT_0001 *a)
{
    (void)h;
    (void)a;
    return 0;                               /* no present private data: present is a stub */
}

VOID APIENTRY agx_device_pfnQueryNodeMap(D3D12DDI_HDEVICE h, UINT n, UINT *map)
{
    UINT i;

    (void)h;
    for (i = 0; i < n; i++)
        map[i] = i;
}
