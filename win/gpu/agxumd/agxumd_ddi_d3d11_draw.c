// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_ddi_d3d11_draw.c - the D3D11 DDI entries of task T3 (D3D11-UMD-NOTES.md N2.4 / N2.6 / section 4): state objects, views, shaders, the Set* family, draws, dispatches, GenMips.
 * Every entry maps the D3D10 / D3D11 DDI arguments onto the portable half in agxumd_d11state.c (host-tested by tests/agxumd_host/test_d3d11state.c).  Included by agxumd_win_unity.c after
 * agxumd_ddi_d3d11.c.  UNPROVEN on hardware: this file has not been compiled with the WDK (T3 ran without the Windows build VM); the first build of the integration step is its first compile.
 *
 * What this file needs from the other tasks (named in T3-REPORT.md):
 *   - agx_d3d11_ctx_of(hDevice): the immediate context (agx_d11_ctx, T2) of the device, NULL before CreateDevice finished;
 *   - the resource handle's pDrvPrivate is an agx_d11_res (T1: CalcPrivateResourceSize = sizeof(agx_d11_res));
 *   - T2's flush calls agx_d11_run_after_flush(ctx) (deferred destroys) and re-dirties with agx_d11_state_dirty_all(&ctx->st). */
#include "agxumd_skip.h"
#include "agxumd_d11state.h"
#include "agxumd_gg.h"

extern agx_d11_ctx *agx_d3d11_ctx_of(D3D10DDI_HDEVICE h);

/* the D3D10 / D3D11 enums the notes say have the D3D12 values the core stores */
AGX_STATIC_ASSERT((int)D3D10_DDI_COMPARISON_NEVER == 1 && (int)D3D10_DDI_COMPARISON_ALWAYS == 8, d11_cmp_values);
AGX_STATIC_ASSERT((int)D3D10_DDI_BLEND_ZERO == 1 && (int)D3D10_DDI_BLEND_ONE == 2 && (int)D3D10_DDI_BLEND_OP_ADD == 1, d11_blend_values);
AGX_STATIC_ASSERT((int)D3D10_DDI_STENCIL_OP_KEEP == 1 && (int)D3D10_DDI_STENCIL_OP_DECR == 8, d11_stencil_values);
AGX_STATIC_ASSERT((int)D3D10_DDI_FILL_WIREFRAME == 2 && (int)D3D10_DDI_FILL_SOLID == 3 && (int)D3D10_DDI_CULL_NONE == 1 && (int)D3D10_DDI_CULL_BACK == 3, d11_raster_values);
AGX_STATIC_ASSERT(sizeof(D3D11_1DDIARG_SIGNATURE_ENTRY2) == sizeof(agx_dxbc_sig_entry) && sizeof(D3D11_1DDIARG_SIGNATURE_ENTRY) == 20, d11_sig_sizes);
AGX_STATIC_ASSERT(sizeof(D3D10_DDI_RECT) == sizeof(agx_rect) && sizeof(D3D10_DDI_VIEWPORT) == 6 * sizeof(float), d11_rect_vp);

#define T3_MAXBIND 128u

static agx_d11_ctx *t3_ctx(D3D10DDI_HDEVICE h)
{
    agx_d11_ctx *c = agx_d3d11_ctx_of(h);

    if (!c)
        return NULL;
    if (!c->sdev) {                                   /* created on first use, destroyed by the context owner with agx_d11_sdev_destroy */
        c->sdev = agx_d11_sdev_create(c->front, c->d11, agx_log);
        if (!c->sdev)
            return NULL;
    }
    return c;
}

static agx_d11_res *t3_res(D3D10DDI_HRESOURCE h)
{
    agx_d11_res *r = (agx_d11_res *)h.pDrvPrivate;

    return (r && r->magic == AGX_D11_MAGIC_RES) ? r : NULL;
}

static agx_d11_view *t3_view_of(void *p)
{
    agx_d11_view *v = (agx_d11_view *)p;

    return (v && v->magic == AGX_D11_VIEW_MAGIC) ? v : NULL;
}

static agx_d11_sobj *t3_obj_of(void *p, uint32_t kind)
{
    agx_d11_sobj *o = (agx_d11_sobj *)p;

    return (o && o->magic == AGX_D11_OBJ_MAGIC && o->kind == kind) ? o : NULL;
}

static void t3_err(agx_d11_ctx *c, HRESULT hr)
{
    if (c && c->dev)
        agx_d3d11_dev_error(c->dev, (int32_t)hr);
}

/* ---------------- state objects ---------------- */

static void t3_destroy(D3D10DDI_HDEVICE h, void *p)
{
    agx_d11_ctx *c = t3_ctx(h);

    if (agx_d11_obj_destroy(c, (agx_d11_sobj *)p) != 0)
        t3_err(c, E_OUTOFMEMORY);                      /* the object is gone, but the deferral did not fit in memory: tell the runtime */
}

SIZE_T APIENTRY agx_d3d11_pfnCalcPrivateBlendStateSize(D3D10DDI_HDEVICE h, CONST D3D11_1_DDI_BLEND_DESC *d) { (void)h; (void)d; return sizeof(agx_d11_sobj); }
SIZE_T APIENTRY agx_d3d11_pfnCalcPrivateDepthStencilStateSize(D3D10DDI_HDEVICE h, CONST D3D10_DDI_DEPTH_STENCIL_DESC *d) { (void)h; (void)d; return sizeof(agx_d11_sobj); }
SIZE_T APIENTRY agx_d3d11_pfnCalcPrivateRasterizerStateSize(D3D10DDI_HDEVICE h, CONST D3DWDDM2_0DDI_RASTERIZER_DESC *d) { (void)h; (void)d; return sizeof(agx_d11_sobj); }
SIZE_T APIENTRY agx_d3d11_pfnCalcPrivateSamplerSize(D3D10DDI_HDEVICE h, CONST D3D10_DDI_SAMPLER_DESC *d) { (void)h; (void)d; return sizeof(agx_d11_sobj); }
SIZE_T APIENTRY agx_d3d11_pfnCalcPrivateElementLayoutSize(D3D10DDI_HDEVICE h, CONST D3D10DDIARG_CREATEELEMENTLAYOUT *d) { (void)h; (void)d; return sizeof(agx_d11_sobj); }
SIZE_T APIENTRY agx_d3d11_pfnCalcPrivateShaderSize(D3D10DDI_HDEVICE h, CONST UINT *code, CONST D3D11_1DDIARG_STAGE_IO_SIGNATURES *s) { (void)h; (void)code; (void)s; return sizeof(agx_d11_sobj); }

VOID APIENTRY agx_d3d11_pfnCreateBlendState(D3D10DDI_HDEVICE h, CONST D3D11_1_DDI_BLEND_DESC *d, D3D10DDI_HBLENDSTATE o, D3D10DDI_HRTBLENDSTATE rt)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_blend_desc bd;
    UINT i;

    (void)rt;
    if (!c || !d || !o.pDrvPrivate) {
        t3_err(c, E_INVALIDARG);                          /* a failed create must not look like success: the private memory would stay uninitialised */
        return;
    }
    memset(&bd, 0, sizeof bd);
    bd.alpha_to_coverage = d->AlphaToCoverageEnable;
    bd.independent = d->IndependentBlendEnable;
    for (i = 0; i < AGX_SCENE_MAX_RT; i++) {
        /* IndependentBlendEnable FALSE: the first entry is replicated (the runtime may already have done it; do it anyway) */
        const D3D11_1_DDI_RENDER_TARGET_BLEND_DESC *e = &d->RenderTarget[d->IndependentBlendEnable ? i : 0];

        bd.rt[i].enable = e->BlendEnable;
        bd.rt[i].logic_enable = e->LogicOpEnable;
        bd.rt[i].src = (uint32_t)e->SrcBlend;
        bd.rt[i].dst = (uint32_t)e->DestBlend;
        bd.rt[i].op = (uint32_t)e->BlendOp;
        bd.rt[i].src_alpha = (uint32_t)e->SrcBlendAlpha;
        bd.rt[i].dst_alpha = (uint32_t)e->DestBlendAlpha;
        bd.rt[i].op_alpha = (uint32_t)e->BlendOpAlpha;
        bd.rt[i].logic_op = (uint32_t)e->LogicOp;
        bd.rt[i].write_mask = (uint32_t)e->RenderTargetWriteMask & 0xfu;
    }
    if (agx_d11_blend_create(c->sdev, &bd, (agx_d11_sobj *)o.pDrvPrivate) != 0)
        t3_err(c, E_OUTOFMEMORY);
}

VOID APIENTRY agx_d3d11_pfnCreateDepthStencilState(D3D10DDI_HDEVICE h, CONST D3D10_DDI_DEPTH_STENCIL_DESC *d, D3D10DDI_HDEPTHSTENCILSTATE o, D3D10DDI_HRTDEPTHSTENCILSTATE rt)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_dss_desc dd;

    (void)rt;
    if (!c || !d || !o.pDrvPrivate) {
        t3_err(c, E_INVALIDARG);                          /* a failed create must not look like success: the private memory would stay uninitialised */
        return;
    }
    memset(&dd, 0, sizeof dd);
    dd.depth_enable = d->DepthEnable;
    dd.depth_write = d->DepthWriteMask == D3D10_DDI_DEPTH_WRITE_MASK_ALL;
    dd.depth_func = (uint32_t)d->DepthFunc;
    dd.stencil_enable = d->StencilEnable;
    dd.stencil_read_mask = d->StencilReadMask;
    dd.stencil_write_mask = d->StencilWriteMask;
    dd.front.func = (uint32_t)d->FrontFace.StencilFunc; dd.front.fail_op = (uint32_t)d->FrontFace.StencilFailOp;
    dd.front.depth_fail_op = (uint32_t)d->FrontFace.StencilDepthFailOp; dd.front.pass_op = (uint32_t)d->FrontFace.StencilPassOp;
    dd.back.func = (uint32_t)d->BackFace.StencilFunc; dd.back.fail_op = (uint32_t)d->BackFace.StencilFailOp;
    dd.back.depth_fail_op = (uint32_t)d->BackFace.StencilDepthFailOp; dd.back.pass_op = (uint32_t)d->BackFace.StencilPassOp;
    if (agx_d11_dss_create(c->sdev, &dd, (agx_d11_sobj *)o.pDrvPrivate) != 0)
        t3_err(c, E_OUTOFMEMORY);
}

VOID APIENTRY agx_d3d11_pfnCreateRasterizerState(D3D10DDI_HDEVICE h, CONST D3DWDDM2_0DDI_RASTERIZER_DESC *d, D3D10DDI_HRASTERIZERSTATE o, D3D10DDI_HRTRASTERIZERSTATE rt)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_rs_desc rd;

    (void)rt;
    if (!c || !d || !o.pDrvPrivate) {
        t3_err(c, E_INVALIDARG);                          /* a failed create must not look like success: the private memory would stay uninitialised */
        return;
    }
    memset(&rd, 0, sizeof rd);
    rd.fill_mode = (uint32_t)d->FillMode;
    rd.cull_mode = (uint32_t)d->CullMode;
    rd.front_ccw = d->FrontCounterClockwise;
    rd.depth_bias = d->DepthBias;
    rd.depth_bias_clamp = d->DepthBiasClamp;
    rd.slope_scaled_depth_bias = d->SlopeScaledDepthBias;
    rd.depth_clip_enable = d->DepthClipEnable;
    rd.scissor_enable = d->ScissorEnable;
    rd.multisample_enable = d->MultisampleEnable;
    if (agx_d11_rs_create(c->sdev, &rd, (agx_d11_sobj *)o.pDrvPrivate) != 0)
        t3_err(c, E_OUTOFMEMORY);
}

VOID APIENTRY agx_d3d11_pfnCreateSampler(D3D10DDI_HDEVICE h, CONST D3D10_DDI_SAMPLER_DESC *d, D3D10DDI_HSAMPLER o, D3D10DDI_HRTSAMPLER rt)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_sampler_desc sd;

    (void)rt;
    if (!c || !d || !o.pDrvPrivate) {
        t3_err(c, E_INVALIDARG);                          /* a failed create must not look like success: the private memory would stay uninitialised */
        return;
    }
    memset(&sd, 0, sizeof sd);
    sd.filter = (uint32_t)d->Filter;
    sd.addr_u = (uint32_t)d->AddressU; sd.addr_v = (uint32_t)d->AddressV; sd.addr_w = (uint32_t)d->AddressW;
    sd.mip_lod_bias = d->MipLODBias;
    sd.max_anisotropy = d->MaxAnisotropy;
    sd.compare_func = (uint32_t)d->ComparisonFunc;
    memcpy(sd.border, d->BorderColor, sizeof sd.border);
    sd.min_lod = d->MinLOD;
    sd.max_lod = d->MaxLOD;
    if (agx_d11_sampler_create(c->sdev, &sd, (agx_d11_sobj *)o.pDrvPrivate) != 0)
        t3_err(c, E_OUTOFMEMORY);
}

VOID APIENTRY agx_d3d11_pfnCreateElementLayout(D3D10DDI_HDEVICE h, CONST D3D10DDIARG_CREATEELEMENTLAYOUT *a, D3D10DDI_HELEMENTLAYOUT o, D3D10DDI_HRTELEMENTLAYOUT rt)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_front_elem el[AGX_D11_IL_MAX];
    UINT i;

    (void)rt;
    if (!c || !a || !o.pDrvPrivate) {
        t3_err(c, E_INVALIDARG);                          /* a failed create must not look like success: the private memory would stay uninitialised */
        return;
    }
    if (a->NumElements > AGX_D11_IL_MAX || (a->NumElements && !a->pVertexElements)) {
        t3_err(c, E_INVALIDARG);
        return;
    }
    for (i = 0; i < a->NumElements; i++) {
        const D3D10DDIARG_INPUT_ELEMENT_DESC *e = &a->pVertexElements[i];

        el[i].slot = e->InputSlot;
        el[i].offset = e->AlignedByteOffset;                /* AGX_D11_APPEND_ALIGNED (0xffffffff) is resolved by agx_d11_il_create */
        el[i].format = (uint32_t)e->Format;
        el[i].per_instance = e->InputSlotClass == D3D10_DDI_INPUT_PER_INSTANCE_DATA;
        el[i].input_register = e->InputRegister;
        el[i].step_rate = e->InstanceDataStepRate;
    }
    if (agx_d11_il_create(c->sdev, el, a->NumElements, (agx_d11_sobj *)o.pDrvPrivate) != 0)
        t3_err(c, E_OUTOFMEMORY);
}

VOID APIENTRY agx_d3d11_pfnDestroyBlendState(D3D10DDI_HDEVICE h, D3D10DDI_HBLENDSTATE o) { t3_destroy(h, o.pDrvPrivate); }
VOID APIENTRY agx_d3d11_pfnDestroyDepthStencilState(D3D10DDI_HDEVICE h, D3D10DDI_HDEPTHSTENCILSTATE o) { t3_destroy(h, o.pDrvPrivate); }
VOID APIENTRY agx_d3d11_pfnDestroyRasterizerState(D3D10DDI_HDEVICE h, D3D10DDI_HRASTERIZERSTATE o) { t3_destroy(h, o.pDrvPrivate); }
VOID APIENTRY agx_d3d11_pfnDestroySampler(D3D10DDI_HDEVICE h, D3D10DDI_HSAMPLER o) { t3_destroy(h, o.pDrvPrivate); }
VOID APIENTRY agx_d3d11_pfnDestroyElementLayout(D3D10DDI_HDEVICE h, D3D10DDI_HELEMENTLAYOUT o) { t3_destroy(h, o.pDrvPrivate); }
VOID APIENTRY agx_d3d11_pfnDestroyShader(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER o) { t3_destroy(h, o.pDrvPrivate); }

/* BSOD176 (P9HANG round 29, Wine CRASH group 2): hull / domain / geometry shaders are not built, but their create no longer fails. The old answer (E_OUTOFMEMORY through pfnSetErrorCb)
 * handed the application a NULL shader, and Wine's test_create_shader / test_device_context_state / test_clear_state / test_layered_rendering crashed on it in their own code.
 * The object is inert: zeroed (no AGX_D11_OBJ_MAGIC, so pfnDestroyShader leaves it alone), its stage's binds are the NOOP stubs, and a draw runs VS + PS only (logged once here). */
static void inert_stage_shader(D3D10DDI_HDEVICE h, void *p, const char *what, int *once)
{
    (void)h;
    if (p)
        memset(p, 0, sizeof(agx_d11_sobj));
    if (!*once) {
        *once = 1;
        agx_log("d3d11 %s: accepted as an inert object (the stage is not built; draws run without it, no device error)", what);
    }
}

/* GG6F (AGX_GG_SO / GS / TESS): a real stage object (agx_d11_stage: DXBC kept, signatures, the SO declaration of GG6S); bit clear: the inert object of 184 below.  The DXBC token stream's
 * length is token 1 (DWORDs).  Returns 1 when the object was built (or the create failed with a device error), 0 = the caller makes the inert object */
static int t3_create_stage(D3D10DDI_HDEVICE h, CONST UINT *code, D3D10DDI_HSHADER o, CONST void *in_sig, UINT nin, CONST void *out_sig, UINT nout, CONST void *pc_sig, UINT npc_in, uint32_t kind, int with_so,
                           UINT rast_stream, CONST D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *soa)
{
    agx_d11_ctx *c;
    agx_dxbc_sig_entry in[AGX_D11_SIG_MAX], out[AGX_D11_SIG_MAX], pc[AGX_D11_SIG_MAX];
    agx_dxbc_sigs sigs;
    agx_d11_so_decl so;
    int ni, no, np, rc;

    c = t3_ctx(h);
    if (!c || !o.pDrvPrivate || (!code && !with_so)) {
        t3_err(c, E_INVALIDARG);
        return 1;
    }
    ni = in_sig ? agx_d11_sig_convert(in_sig, nin, 20u, in, AGX_D11_SIG_MAX) : 0;
    no = out_sig ? agx_d11_sig_convert(out_sig, nout, 20u, out, AGX_D11_SIG_MAX) : 0;
    np = pc_sig ? agx_d11_sig_convert(pc_sig, npc_in, 20u, pc, AGX_D11_SIG_MAX) : 0;     /* CRASH193: the patch-constant signature of a hull / domain shader (dxilconv looks tess factors up in it) */
    if (ni < 0 || no < 0 || np < 0) {
        t3_err(c, E_NOTIMPL);
        return 1;
    }
    memset(&sigs, 0, sizeof sigs);
    sigs.in = in; sigs.nin = (uint32_t)ni; sigs.out = out; sigs.nout = (uint32_t)no;
    sigs.pc = pc; sigs.npc = (uint32_t)np;
    memset(&so, 0, sizeof so);
    so.rast_stream = rast_stream;
    if (soa) {         /* GG6SPEC 4.1: the declaration (a refused one leaves an object that writes nothing, logged: the runtime validated it already) */
        agx_prerast_so_in e[AGX_D11_SO_MAX];
        const char *why = NULL;
        UINT i;

        for (i = 0; i < soa->NumEntries && i < AGX_D11_SO_MAX && soa->pOutputStreamDecl; i++) {
            e[i].stream = soa->pOutputStreamDecl[i].Stream; e[i].slot = soa->pOutputStreamDecl[i].OutputSlot;
            e[i].reg = soa->pOutputStreamDecl[i].RegisterIndex; e[i].mask = soa->pOutputStreamDecl[i].RegisterMask;
        }
        if (agx_prerast_so_parse(e, soa->NumEntries, (const uint32_t *)soa->BufferStridesInBytes, soa->NumStrides, rast_stream, &so, &why) != 0) {
            agx_skip_note(AGX_SK_SHADER_REFUSED);
            agx_log("d3d11 CreateGeometryShaderWithStreamOutput: declaration refused (%s): no stream output is written", why);
            memset(&so, 0, sizeof so);
            so.rast_stream = rast_stream;
        }
    }
    rc = agx_d11_stage_create(c->sdev, kind, code, code ? code[1] * 4u : 0u, &sigs, with_so ? &so : NULL, (agx_d11_sobj *)o.pDrvPrivate);
    if (rc != AGX_FRONT_OK) {
        agx_skip_note(AGX_SK_SHADER_REFUSED);
        agx_log("d3d11 Create stage shader kind %u refused (%d)", (unsigned)kind, rc);
        t3_err(c, rc == AGX_FRONT_E_NOMEM ? E_OUTOFMEMORY : E_INVALIDARG);
    }
    return 1;
}

SIZE_T APIENTRY agx_d3d11_pfnCalcPrivateTessellationShaderSize(D3D10DDI_HDEVICE h, CONST UINT *code, CONST D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *s) { (void)h; (void)code; (void)s; return sizeof(agx_d11_sobj); }
SIZE_T APIENTRY agx_d3d11_pfnCalcPrivateGeometryShaderWithStreamOutput(D3D10DDI_HDEVICE h, CONST D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *a, CONST D3D11_1DDIARG_STAGE_IO_SIGNATURES *s)
{
    (void)h; (void)a; (void)s;
    return sizeof(agx_d11_sobj);
}

VOID APIENTRY agx_d3d11_pfnCreateGeometryShader(D3D10DDI_HDEVICE h, CONST UINT *code, D3D10DDI_HSHADER o, D3D10DDI_HRTSHADER rt, CONST D3D11_1DDIARG_STAGE_IO_SIGNATURES *s)
{
    static int once;

    (void)rt;
    if (t3_create_stage(h, code, o, s ? s->pInputSignature : NULL, s ? s->NumInputSignatureEntries : 0, s ? s->pOutputSignature : NULL, s ? s->NumOutputSignatureEntries : 0, NULL, 0, AGX_D11_OK_GS, 0, 0, NULL))
        return;
    inert_stage_shader(h, o.pDrvPrivate, "CreateGeometryShader", &once);
}

VOID APIENTRY agx_d3d11_pfnCreateGeometryShaderWithStreamOutput(D3D10DDI_HDEVICE h, CONST D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *a, D3D10DDI_HSHADER o, D3D10DDI_HRTSHADER rt,
                                                               CONST D3D11_1DDIARG_STAGE_IO_SIGNATURES *s)
{
    static int once;

    (void)rt;
    if (a && t3_create_stage(h, a->pShaderCode, o, s ? s->pInputSignature : NULL, s ? s->NumInputSignatureEntries : 0, s ? s->pOutputSignature : NULL, s ? s->NumOutputSignatureEntries : 0,
                             NULL, 0, AGX_D11_OK_GS, 1, a->RasterizedStream, a))
        return;
    inert_stage_shader(h, o.pDrvPrivate, "CreateGeometryShaderWithStreamOutput (no stream output is written)", &once);
}

VOID APIENTRY agx_d3d11_pfnCreateHullShader(D3D10DDI_HDEVICE h, CONST UINT *code, D3D10DDI_HSHADER o, D3D10DDI_HRTSHADER rt, CONST D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *s)
{
    static int once;

    (void)rt;
    if (t3_create_stage(h, code, o, s ? s->pInputSignature : NULL, s ? s->NumInputSignatureEntries : 0, s ? s->pOutputSignature : NULL, s ? s->NumOutputSignatureEntries : 0, s ? s->pPatchConstantSignature : NULL, s ? s->NumPatchConstantSignatureEntries : 0, AGX_D11_OK_HS, 0, 0, NULL))
        return;
    inert_stage_shader(h, o.pDrvPrivate, "CreateHullShader", &once);
}

VOID APIENTRY agx_d3d11_pfnCreateDomainShader(D3D10DDI_HDEVICE h, CONST UINT *code, D3D10DDI_HSHADER o, D3D10DDI_HRTSHADER rt, CONST D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *s)
{
    static int once;

    (void)rt;
    if (t3_create_stage(h, code, o, s ? s->pInputSignature : NULL, s ? s->NumInputSignatureEntries : 0, s ? s->pOutputSignature : NULL, s ? s->NumOutputSignatureEntries : 0, s ? s->pPatchConstantSignature : NULL, s ? s->NumPatchConstantSignatureEntries : 0, AGX_D11_OK_DS, 0, 0, NULL))
        return;
    inert_stage_shader(h, o.pDrvPrivate, "CreateDomainShader", &once);
}

/* ---------------- shaders ---------------- */

/* the D3D11.1 signatures -> agx_dxbc_sigs (about 30 lines, D3D11-UMD.md 3).  The runtime fills ENTRY2 (the D3D12 layout) on the 2_6 / 2_7 interfaces we accept [OPEN: confirm with the first CreateShader log] */
static int t3_sigs(CONST D3D11_1DDIARG_STAGE_IO_SIGNATURES *io, agx_dxbc_sig_entry *in, agx_dxbc_sig_entry *out, agx_dxbc_sigs *sigs)
{
    int ni, no;

    memset(sigs, 0, sizeof *sigs);
    if (!io)
        return 0;
    ni = agx_d11_sig_convert(io->pInputSignature, io->NumInputSignatureEntries, 20u, in, AGX_D11_SIG_MAX);
    no = agx_d11_sig_convert(io->pOutputSignature, io->NumOutputSignatureEntries, 20u, out, AGX_D11_SIG_MAX);
    if (ni < 0 || no < 0)
        return -1;
    sigs->in = in; sigs->nin = (uint32_t)ni;
    sigs->out = out; sigs->nout = (uint32_t)no;
    return 1;
}

static void t3_create_shader(D3D10DDI_HDEVICE h, CONST UINT *code, D3D10DDI_HSHADER o, CONST D3D11_1DDIARG_STAGE_IO_SIGNATURES *io, uint32_t kind)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_dxbc_sig_entry in[AGX_D11_SIG_MAX], out[AGX_D11_SIG_MAX];
    agx_dxbc_sigs sigs;
    int have, rc;

    if (!c || !code || !o.pDrvPrivate) {
        t3_err(c, E_INVALIDARG);
        return;
    }
    have = t3_sigs(io, in, out, &sigs);
    if (have < 0) {
        agx_skip_note(AGX_SK_SHADER_REFUSED);
        agx_log("d3d11 CreateShader: more than %u signature entries: refused", (unsigned)AGX_D11_SIG_MAX);
        t3_err(c, E_NOTIMPL);
        return;
    }
    rc = agx_d11_shader_create(c->sdev, kind, code, have ? &sigs : NULL, (agx_d11_sobj *)o.pDrvPrivate);
    if (rc != AGX_FRONT_OK) {
        agx_skip_note(AGX_SK_SHADER_REFUSED);
        agx_log("d3d11 CreateShader kind %u refused (%d)", (unsigned)kind, rc);
        t3_err(c, rc == AGX_FRONT_E_NOMEM ? E_OUTOFMEMORY : rc == AGX_FRONT_E_BYTES ? E_INVALIDARG : E_NOTIMPL);
    }
}

VOID APIENTRY agx_d3d11_pfnCreateVertexShader(D3D10DDI_HDEVICE h, CONST UINT *code, D3D10DDI_HSHADER o, D3D10DDI_HRTSHADER rt, CONST D3D11_1DDIARG_STAGE_IO_SIGNATURES *io)
{
    (void)rt;
    t3_create_shader(h, code, o, io, AGX_D11_OK_VS);
}

VOID APIENTRY agx_d3d11_pfnCreatePixelShader(D3D10DDI_HDEVICE h, CONST UINT *code, D3D10DDI_HSHADER o, D3D10DDI_HRTSHADER rt, CONST D3D11_1DDIARG_STAGE_IO_SIGNATURES *io)
{
    (void)rt;
    t3_create_shader(h, code, o, io, AGX_D11_OK_PS);
}

VOID APIENTRY agx_d3d11_pfnCreateComputeShader(D3D10DDI_HDEVICE h, CONST UINT *code, D3D10DDI_HSHADER o, D3D10DDI_HRTSHADER rt)
{
    (void)rt;
    t3_create_shader(h, code, o, NULL, AGX_D11_OK_CS);
}

/* GS / HS / DS: pfnCreateGeometryShader / CreateHullShader / CreateDomainShader stay the generated stubs: they log "d3d11.<name>" once and set E_NOTIMPL (G2 is out of U1) */

/* ---------------- views ---------------- */

SIZE_T APIENTRY agx_d3d11_pfnCalcPrivateRenderTargetViewSize(D3D10DDI_HDEVICE h, CONST D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW *a) { (void)h; (void)a; return sizeof(agx_d11_view); }
SIZE_T APIENTRY agx_d3d11_pfnCalcPrivateDepthStencilViewSize(D3D10DDI_HDEVICE h, CONST D3D11DDIARG_CREATEDEPTHSTENCILVIEW *a) { (void)h; (void)a; return sizeof(agx_d11_view); }
SIZE_T APIENTRY agx_d3d11_pfnCalcPrivateShaderResourceViewSize(D3D10DDI_HDEVICE h, CONST D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW *a) { (void)h; (void)a; return sizeof(agx_d11_view); }
SIZE_T APIENTRY agx_d3d11_pfnCalcPrivateUnorderedAccessViewSize(D3D10DDI_HDEVICE h, CONST D3DWDDM2_0DDIARG_CREATEUNORDEREDACCESSVIEW *a) { (void)h; (void)a; return sizeof(agx_d11_view); }

VOID APIENTRY agx_d3d11_pfnCreateRenderTargetView(D3D10DDI_HDEVICE h, CONST D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW *a, D3D10DDI_HRENDERTARGETVIEW o, D3D10DDI_HRTRENDERTARGETVIEW rt)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_view_desc d;

    (void)rt;
    if (!c || !a || !o.pDrvPrivate) {
        t3_err(c, E_INVALIDARG);                          /* a failed create must not look like success: the private memory would stay uninitialised */
        return;
    }
    memset(&d, 0, sizeof d);
    d.kind = AGX_D11_VK_RTV;
    d.format = (uint32_t)a->Format;
    d.nmips = 1;
    if (t3_res(a->hDrvResource) && t3_res(a->hDrvResource)->planar == 3) {           /* AVDDEC: a decoder array has no shader / render views */
        t3_err(c, E_OUTOFMEMORY);
        return;
    }
    if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D && t3_res(a->hDrvResource) && t3_res(a->hDrvResource)->planar == 1) {   /* NV12PLANES: the view of a plane is a view of the plane's own resource */
        agx_d11_res *pl = agx_d11_nv12_plane(t3_res(a->hDrvResource), a->Tex2D.PlaneSlice);

        d.mip = a->Tex2D.MipSlice; d.first_slice = 0; d.nslices = 1;
        if (!pl) {
            t3_err(c, E_INVALIDARG);
            return;
        }
        if (agx_d11_nv12_plane_rt(c->d11, pl) != 0) {                  /* NV12LIN: a plane created plain linear takes its render-target class now */
            t3_err(c, E_FAIL);
            return;
        }
        agx_d11_view_init((agx_d11_view *)o.pDrvPrivate, pl, &d);
        return;
    }
    if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) {
        d.mip = a->Tex2D.MipSlice; d.first_slice = a->Tex2D.FirstArraySlice; d.nslices = a->Tex2D.ArraySize;
    } else if (a->ResourceDimension == D3D10DDIRESOURCE_BUFFER) {
        d.is_buffer = 1;
    } else {
        if (agx_d11_res_memonly(t3_res(a->hDrvResource)) || agx_d11_res_l3d_views(t3_res(a->hDrvResource))) {
            /* GG1: the range of a memory-only view (the CPU clear reads it); a draw with it is skipped by the support gate.  LAYOUT3D: a codec allocation's 1-D / 3-D views name their range too */
            if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE1D) {
                d.mip = a->Tex1D.MipSlice; d.first_slice = a->Tex1D.FirstArraySlice; d.nslices = a->Tex1D.ArraySize;
            } else if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE3D) {
                d.mip = a->Tex3D.MipSlice; d.first_slice = a->Tex3D.FirstW; d.nslices = a->Tex3D.WSize;
            } else {
                d.mip = 0xffffu;
            }
        } else if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE1D) {
            d.mip = a->Tex1D.MipSlice; d.first_slice = a->Tex1D.FirstArraySlice; d.nslices = a->Tex1D.ArraySize;   /* RTV1D: a plain GPU 1-D allocation names its range like a 2-D one (a 1-row target) */
        } else {
            agx_log("d3d11 CreateRenderTargetView: resource dimension %u is not drawn into yet: the view cannot be resolved", (unsigned)a->ResourceDimension);
            d.mip = 0xffffu;
        }
    }
    agx_d11_view_init((agx_d11_view *)o.pDrvPrivate, t3_res(a->hDrvResource), &d);
}

VOID APIENTRY agx_d3d11_pfnCreateDepthStencilView(D3D10DDI_HDEVICE h, CONST D3D11DDIARG_CREATEDEPTHSTENCILVIEW *a, D3D10DDI_HDEPTHSTENCILVIEW o, D3D10DDI_HRTDEPTHSTENCILVIEW rt)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_view_desc d;

    (void)rt;
    if (!c || !a || !o.pDrvPrivate) {
        t3_err(c, E_INVALIDARG);                          /* a failed create must not look like success: the private memory would stay uninitialised */
        return;
    }
    memset(&d, 0, sizeof d);
    d.kind = AGX_D11_VK_DSV;
    d.format = (uint32_t)a->Format;
    d.ro = (uint32_t)a->Flags & 3u;                       /* G4A S3: D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH / _STENCIL */
    d.nmips = 1;
    if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D || a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE) {   /* ZVALCUBE: a DSV of a cube face is a Texture2DArray view (the Tex2D fields) of the depth allocation */
        d.mip = a->Tex2D.MipSlice; d.first_slice = a->Tex2D.FirstArraySlice; d.nslices = a->Tex2D.ArraySize;
    } else if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE1D && agx_d11_res_memonly(t3_res(a->hDrvResource))) {
        d.mip = a->Tex1D.MipSlice; d.first_slice = a->Tex1D.FirstArraySlice; d.nslices = a->Tex1D.ArraySize;      /* GG1: a memory-only view */
    } else
        d.mip = 0xffffu;
    agx_d11_view_init((agx_d11_view *)o.pDrvPrivate, t3_res(a->hDrvResource), &d);
}

VOID APIENTRY agx_d3d11_pfnCreateShaderResourceView(D3D10DDI_HDEVICE h, CONST D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW *a, D3D10DDI_HSHADERRESOURCEVIEW o, D3D10DDI_HRTSHADERRESOURCEVIEW rt)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_view_desc d;
    agx_d11_res *r;

    (void)rt;
    if (!c || !a || !o.pDrvPrivate) {
        t3_err(c, E_INVALIDARG);                          /* a failed create must not look like success: the private memory would stay uninitialised */
        return;
    }
    r = t3_res(a->hDrvResource);
    memset(&d, 0, sizeof d);
    d.kind = AGX_D11_VK_SRV;
    d.format = (uint32_t)a->Format;
    d.nmips = 1;
    if (r && r->planar == 3) {                              /* AVDDEC: a decoder array has no shader views yet (the linear VIDGPU source is a follow-up) */
        t3_err(c, E_OUTOFMEMORY);
        return;
    }
    if (r && r->planar == 1 && a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D && !(r = agx_d11_nv12_plane(r, a->Tex2D.PlaneSlice))) {   /* NV12PLANES: a plane view samples the plane's own resource */
        t3_err(c, E_INVALIDARG);
        return;
    }
    if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) {
        d.mip = a->Tex2D.MostDetailedMip; d.nmips = a->Tex2D.MipLevels; d.first_slice = a->Tex2D.FirstArraySlice; d.nslices = a->Tex2D.ArraySize;
        d.is_array = a->Tex2D.ArraySize > 1u;
        d.vdim = AGX_D11_DIM_TEX2D;
    } else if (agx_d11_res_tiled(r) && a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE1D) {      /* GG2C3: views of a GPU-tiled texture keep their shape for the descriptor */
        d.mip = a->Tex1D.MostDetailedMip; d.nmips = a->Tex1D.MipLevels; d.first_slice = a->Tex1D.FirstArraySlice; d.nslices = a->Tex1D.ArraySize;
        d.is_array = a->Tex1D.ArraySize > 1u;
        d.vdim = AGX_D11_DIM_TEX1D;
    } else if ((agx_d11_res_tiled(r) || agx_d11_res_l3d_views(r)) && a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE3D) {   /* LAYOUT3D: the whole-allocation Tex3D read state of a codec allocation */
        d.mip = a->Tex3D.MostDetailedMip; d.nmips = a->Tex3D.MipLevels;
        d.vdim = AGX_D11_DIM_TEX3D;
    } else if ((agx_d11_res_tiled(r) || (r && r->cur && r->cur->zshape)) && a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE) {   /* ZCUBESRV (ZVAL4, sample_c_lz cube): the cube view of a zshape depth cube allocation (ZVALCUBE) is not a GPU-tiled texture, the old test made it a null view that samples zeros (hardware ht1129T134112) */
        d.mip = a->TexCube.MostDetailedMip; d.nmips = a->TexCube.MipLevels; d.first_slice = a->TexCube.First2DArrayFace; d.nslices = a->TexCube.NumCubes * 6u;
        d.is_array = a->TexCube.NumCubes > 1u;
        d.vdim = AGX_D11_DIM_CUBE;
    } else if (a->ResourceDimension == D3D10DDIRESOURCE_BUFFER || ((unsigned)a->ResourceDimension == 6u)) {      /* S5W1: 6 = D3D11DDIRESOURCE_BUFFEREX (a raw view, Wine unaligned_raw_buffer_access) */
        d.is_buffer = 1;
        d.first_elem = a->BufferEx.FirstElement; d.num_elem = a->BufferEx.NumElements;
        d.elem_bytes = agx_d11_buf_elem_bytes(r, a->Format, (a->BufferEx.Flags & D3D11_DDI_BUFFEREX_SRV_FLAG_RAW) != 0);
        {
            static volatile long nlog;              /* round 21a: what the text paths view as Buffer<T> (the format decides whether a sampled row exists) */
            if (nlog < 16) {
                nlog++;
                agx_log("d3d11 CreateShaderResourceView: buffer view fmt %u first %u count %u elem %u bytes flags 0x%x", (unsigned)a->Format, (unsigned)d.first_elem, (unsigned)d.num_elem,
                        (unsigned)d.elem_bytes, (unsigned)a->BufferEx.Flags);
            }
        }
    } else if (agx_d11_res_memonly(r) && a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE3D) {
        d.mip = a->Tex3D.MostDetailedMip; d.nmips = a->Tex3D.MipLevels;   /* GENMIPS3D: the level range of a memory-only 3-D view (GenerateMips reads it; a draw is skipped by the support gate as before) */
    } else if (agx_d11_res_memonly(r)) {                     /* GG1: 1-D / 3-D / cube views over a memory-only resource keep the resource: the support gate skips the draws that bind it */
        d.mip = 0xffffu;
    } else {
        agx_log("d3d11 CreateShaderResourceView: resource dimension %u is not supported yet: the view samples zeros", (unsigned)a->ResourceDimension);
        r = NULL;                                            /* a null view */
    }
    agx_d11_view_init((agx_d11_view *)o.pDrvPrivate, r, &d);
}

VOID APIENTRY agx_d3d11_pfnCreateUnorderedAccessView(D3D10DDI_HDEVICE h, CONST D3DWDDM2_0DDIARG_CREATEUNORDEREDACCESSVIEW *a, D3D11DDI_HUNORDEREDACCESSVIEW o, D3D11DDI_HRTUNORDEREDACCESSVIEW rt)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_view_desc d;
    agx_d11_res *r;

    (void)rt;
    if (!c || !a || !o.pDrvPrivate) {
        t3_err(c, E_INVALIDARG);                          /* a failed create must not look like success: the private memory would stay uninitialised */
        return;
    }
    r = t3_res(a->hDrvResource);
    memset(&d, 0, sizeof d);
    d.kind = AGX_D11_VK_UAV;
    d.format = (uint32_t)a->Format;
    d.nmips = 1;
    if (r && r->planar == 3) {                              /* AVDDEC */
        t3_err(c, E_OUTOFMEMORY);
        return;
    }
    if (r && r->planar == 1 && a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D && !(r = agx_d11_nv12_plane(r, a->Tex2D.PlaneSlice))) {   /* NV12PLANES */
        t3_err(c, E_INVALIDARG);
        return;
    }
    if (r && r->nv12lin && agx_d11_nv12_plane_rt(c->d11, r) != 0) {   /* NV12LIN: a UAV of a plane that was created plain linear */
        t3_err(c, E_FAIL);
        return;
    }
    if (a->ResourceDimension == D3D10DDIRESOURCE_BUFFER) {
        d.is_buffer = 1;
        d.first_elem = a->Buffer.FirstElement; d.num_elem = a->Buffer.NumElements;
        d.elem_bytes = agx_d11_buf_elem_bytes(r, a->Format, (a->Buffer.Flags & D3D11_DDI_BUFFER_UAV_FLAG_RAW) != 0);
        if ((a->Buffer.Flags & (D3D11_DDI_BUFFER_UAV_FLAG_APPEND | D3D11_DDI_BUFFER_UAV_FLAG_COUNTER)) && c->sdev &&
            agx_d11_ctr_alloc(c->sdev, &d.ctr_cell) != 0) {          /* GG5SPEC K.2: the counter belongs to the view */
            t3_err(c, E_OUTOFMEMORY);
            r = NULL;
        }
    } else if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) {
        d.mip = a->Tex2D.MipSlice; d.first_slice = a->Tex2D.FirstArraySlice; d.nslices = a->Tex2D.ArraySize;
    } else if (agx_d11_res_memonly(r)) {                     /* GG1: a view over a memory-only resource keeps the resource (draws that bind it are skipped) */
        if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE1D) {
            d.mip = a->Tex1D.MipSlice; d.first_slice = a->Tex1D.FirstArraySlice; d.nslices = a->Tex1D.ArraySize;
        } else if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE3D) {
            d.mip = a->Tex3D.MipSlice; d.first_slice = a->Tex3D.FirstW; d.nslices = a->Tex3D.WSize;
        } else {
            d.mip = 0xffffu;
        }
    } else {
        agx_log("d3d11 CreateUnorderedAccessView: resource dimension %u is not supported yet", (unsigned)a->ResourceDimension);
        r = NULL;
    }
    agx_d11_view_init((agx_d11_view *)o.pDrvPrivate, r, &d);
}

/* a view holds no memory of its own: the runtime unbinds it before destroying it */
VOID APIENTRY agx_d3d11_pfnDestroyRenderTargetView(D3D10DDI_HDEVICE h, D3D10DDI_HRENDERTARGETVIEW o) { (void)h; if (o.pDrvPrivate) ((agx_d11_view *)o.pDrvPrivate)->magic = 0; }
VOID APIENTRY agx_d3d11_pfnDestroyDepthStencilView(D3D10DDI_HDEVICE h, D3D10DDI_HDEPTHSTENCILVIEW o) { (void)h; if (o.pDrvPrivate) ((agx_d11_view *)o.pDrvPrivate)->magic = 0; }
VOID APIENTRY agx_d3d11_pfnDestroyShaderResourceView(D3D10DDI_HDEVICE h, D3D10DDI_HSHADERRESOURCEVIEW o) { (void)h; if (o.pDrvPrivate) ((agx_d11_view *)o.pDrvPrivate)->magic = 0; }
VOID APIENTRY agx_d3d11_pfnDestroyUnorderedAccessView(D3D10DDI_HDEVICE h, D3D11DDI_HUNORDEREDACCESSVIEW o)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_view *v = (agx_d11_view *)o.pDrvPrivate;

    if (!v)
        return;
    if (v->d.ctr_cell && c && c->sdev)
        agx_d11_ctr_free(c->sdev, v->d.ctr_cell);                   /* GG5SPEC K.2 */
    v->magic = 0;
}

/* ---------------- the Set* family ---------------- */

VOID APIENTRY agx_d3d11_pfnVsSetShader(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER s) { agx_d11_ctx *c = t3_ctx(h); if (c) agx_d11_set_shader(c, AGX_D11_S_VS, t3_obj_of(s.pDrvPrivate, AGX_D11_OK_VS)); }
VOID APIENTRY agx_d3d11_pfnPsSetShader(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER s) { agx_d11_ctx *c = t3_ctx(h); if (c) agx_d11_set_shader(c, AGX_D11_S_PS, t3_obj_of(s.pDrvPrivate, AGX_D11_OK_PS)); }
VOID APIENTRY agx_d3d11_pfnCsSetShader(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER s) { agx_d11_ctx *c = t3_ctx(h); if (c) agx_d11_set_shader(c, AGX_D11_S_CS, t3_obj_of(s.pDrvPrivate, AGX_D11_OK_CS)); }

static void t3_set_cbs(D3D10DDI_HDEVICE h, uint32_t stage, UINT start, UINT n, CONST D3D10DDI_HRESOURCE *bufs, CONST UINT *first, CONST UINT *num)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_res *rs[AGX_D11_NCB];
    UINT i;

    if (!c || n > AGX_D11_NCB)
        return;
    for (i = 0; i < n; i++)
        rs[i] = bufs ? t3_res(bufs[i]) : NULL;
    agx_d11_set_cbs(c, stage, start, n, rs, (const uint32_t *)first, (const uint32_t *)num);
}
VOID APIENTRY agx_d3d11_pfnVsSetConstantBuffers(D3D10DDI_HDEVICE h, UINT s, UINT n, CONST D3D10DDI_HRESOURCE *b, CONST UINT *f, CONST UINT *c) { t3_set_cbs(h, AGX_D11_S_VS, s, n, b, f, c); }
VOID APIENTRY agx_d3d11_pfnPsSetConstantBuffers(D3D10DDI_HDEVICE h, UINT s, UINT n, CONST D3D10DDI_HRESOURCE *b, CONST UINT *f, CONST UINT *c) { t3_set_cbs(h, AGX_D11_S_PS, s, n, b, f, c); }
VOID APIENTRY agx_d3d11_pfnCsSetConstantBuffers(D3D10DDI_HDEVICE h, UINT s, UINT n, CONST D3D10DDI_HRESOURCE *b, CONST UINT *f, CONST UINT *c) { t3_set_cbs(h, AGX_D11_S_CS, s, n, b, f, c); }

static void t3_set_srvs(D3D10DDI_HDEVICE h, uint32_t stage, UINT start, UINT n, CONST D3D10DDI_HSHADERRESOURCEVIEW *views)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_view *vs[T3_MAXBIND];
    UINT i;

    if (!c || n > T3_MAXBIND)
        return;
    for (i = 0; i < n; i++)
        vs[i] = views ? t3_view_of(views[i].pDrvPrivate) : NULL;
    agx_d11_set_srvs(c, stage, start, n, vs);
}
VOID APIENTRY agx_d3d11_pfnVsSetShaderResources(D3D10DDI_HDEVICE h, UINT s, UINT n, CONST D3D10DDI_HSHADERRESOURCEVIEW *v) { t3_set_srvs(h, AGX_D11_S_VS, s, n, v); }
VOID APIENTRY agx_d3d11_pfnPsSetShaderResources(D3D10DDI_HDEVICE h, UINT s, UINT n, CONST D3D10DDI_HSHADERRESOURCEVIEW *v) { t3_set_srvs(h, AGX_D11_S_PS, s, n, v); }
VOID APIENTRY agx_d3d11_pfnCsSetShaderResources(D3D10DDI_HDEVICE h, UINT s, UINT n, CONST D3D10DDI_HSHADERRESOURCEVIEW *v) { t3_set_srvs(h, AGX_D11_S_CS, s, n, v); }

static void t3_set_smps(D3D10DDI_HDEVICE h, uint32_t stage, UINT start, UINT n, CONST D3D10DDI_HSAMPLER *smp)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_sobj *os[AGX_D11_NSMP];
    UINT i;

    if (!c || n > AGX_D11_NSMP)
        return;
    for (i = 0; i < n; i++)
        os[i] = smp ? t3_obj_of(smp[i].pDrvPrivate, AGX_D11_OK_SAMPLER) : NULL;
    agx_d11_set_samplers(c, stage, start, n, os);
}
VOID APIENTRY agx_d3d11_pfnVsSetSamplers(D3D10DDI_HDEVICE h, UINT s, UINT n, CONST D3D10DDI_HSAMPLER *p) { t3_set_smps(h, AGX_D11_S_VS, s, n, p); }
VOID APIENTRY agx_d3d11_pfnPsSetSamplers(D3D10DDI_HDEVICE h, UINT s, UINT n, CONST D3D10DDI_HSAMPLER *p) { t3_set_smps(h, AGX_D11_S_PS, s, n, p); }
VOID APIENTRY agx_d3d11_pfnCsSetSamplers(D3D10DDI_HDEVICE h, UINT s, UINT n, CONST D3D10DDI_HSAMPLER *p) { t3_set_smps(h, AGX_D11_S_CS, s, n, p); }

VOID APIENTRY agx_d3d11_pfnIaSetInputLayout(D3D10DDI_HDEVICE h, D3D10DDI_HELEMENTLAYOUT l) { agx_d11_ctx *c = t3_ctx(h); if (c) agx_d11_set_il(c, t3_obj_of(l.pDrvPrivate, AGX_D11_OK_IL)); }
VOID APIENTRY agx_d3d11_pfnIaSetTopology(D3D10DDI_HDEVICE h, D3D10_DDI_PRIMITIVE_TOPOLOGY t) { agx_d11_ctx *c = t3_ctx(h); if (c) agx_d11_set_topology(c, (uint32_t)t); }

VOID APIENTRY agx_d3d11_pfnIaSetVertexBuffers(D3D10DDI_HDEVICE h, UINT start, UINT n, CONST D3D10DDI_HRESOURCE *bufs, CONST UINT *strides, CONST UINT *offsets)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_res *rs[AGX_D11_NVB];
    UINT i;

    if (!c || n > AGX_D11_NVB)
        return;
    for (i = 0; i < n; i++)
        rs[i] = bufs ? t3_res(bufs[i]) : NULL;
    agx_d11_set_vbs(c, start, n, rs, (const uint32_t *)strides, (const uint32_t *)offsets);
}

VOID APIENTRY agx_d3d11_pfnIaSetIndexBuffer(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE b, DXGI_FORMAT f, UINT offset)
{
    agx_d11_ctx *c = t3_ctx(h);

    if (c)
        agx_d11_set_ib(c, t3_res(b), (uint32_t)f, offset);
}

VOID APIENTRY agx_d3d11_pfnSetViewports(D3D10DDI_HDEVICE h, UINT n, UINT clear, CONST D3D10_DDI_VIEWPORT *vp)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_viewport v[AGX_D11_NVP];
    UINT i;

    (void)clear;
    if (!c || n > AGX_D11_NVP)
        return;
    for (i = 0; i < n; i++) {
        v[i].x = vp[i].TopLeftX; v[i].y = vp[i].TopLeftY; v[i].w = vp[i].Width; v[i].h = vp[i].Height; v[i].zmin = vp[i].MinDepth; v[i].zmax = vp[i].MaxDepth;
    }
    agx_d11_set_viewports(c, n, v);
}

VOID APIENTRY agx_d3d11_pfnSetScissorRects(D3D10DDI_HDEVICE h, UINT n, UINT clear, CONST D3D10_DDI_RECT *rc)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_rect r[AGX_D11_NVP];
    UINT i;

    (void)clear;
    if (!c || n > AGX_D11_NVP)
        return;
    for (i = 0; i < n; i++) {
        r[i].left = rc[i].left; r[i].top = rc[i].top; r[i].right = rc[i].right; r[i].bottom = rc[i].bottom;
    }
    agx_d11_set_scissors(c, n, r);
}

VOID APIENTRY agx_d3d11_pfnSetBlendState(D3D10DDI_HDEVICE h, D3D10DDI_HBLENDSTATE s, CONST FLOAT f[4], UINT mask)
{
    agx_d11_ctx *c = t3_ctx(h);

    if (c)
        agx_d11_set_blend(c, t3_obj_of(s.pDrvPrivate, AGX_D11_OK_BLEND), f, mask);
}
VOID APIENTRY agx_d3d11_pfnSetDepthStencilState(D3D10DDI_HDEVICE h, D3D10DDI_HDEPTHSTENCILSTATE s, UINT ref) { agx_d11_ctx *c = t3_ctx(h); if (c) agx_d11_set_dss(c, t3_obj_of(s.pDrvPrivate, AGX_D11_OK_DSS), ref); }
VOID APIENTRY agx_d3d11_pfnSetRasterizerState(D3D10DDI_HDEVICE h, D3D10DDI_HRASTERIZERSTATE s) { agx_d11_ctx *c = t3_ctx(h); if (c) agx_d11_set_rs(c, t3_obj_of(s.pDrvPrivate, AGX_D11_OK_RS)); }

/* OMSetRenderTargets(AndUnorderedAccessViews): NumRTVs views (NULL entries allowed), the depth view, and a UAV update.  [OPEN] the UAV index arguments are read as: slot = UAVFirsttoSet + i for i < UAVNumberUpdated,
 * handle = phUAVs[slot - UAVIndex]; only pixel-stage UAVs reach this entry and a draw with one is skipped anyway (agx_d11_predraw) */
VOID APIENTRY agx_d3d11_pfnSetRenderTargets(D3D10DDI_HDEVICE h, CONST D3D10DDI_HRENDERTARGETVIEW *rtv, UINT n, UINT clear_slots, D3D10DDI_HDEPTHSTENCILVIEW dsv, CONST D3D11DDI_HUNORDEREDACCESSVIEW *uav, CONST UINT *counts,
                                            UINT uav_start, UINT nuav, UINT uav_first, UINT uav_n)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_view *vs[AGX_D11_NRTV], *us[AGX_D11_NUAV];
    UINT i;

    (void)clear_slots; (void)counts; (void)nuav;
    if (!c || n > AGX_D11_NRTV)
        return;
    for (i = 0; i < n; i++)
        vs[i] = rtv ? t3_view_of(rtv[i].pDrvPrivate) : NULL;
    agx_d11_set_rts(c, n, vs, t3_view_of(dsv.pDrvPrivate));
    if (uav && uav_n && (agx_gg_bits() & AGX_GG_VKD3DUAVFIRST) && uav_first < uav_start && uav_first + uav_n <= AGX_D11_NUAV) {
        /* VKD3DUAVFIRST (VKD3DB.md; hardware vkd3d uav-rwstructuredbuffer, UMD log "SetRenderTargets n=1 uav_start=2 nuav=6 first=1 num=7"): the runtime's first call of a pass names a range that starts one slot
         * below the array (UAVStartSlot 2, UAVFirstToSet 1): the slots below the array are unbound, the others take the array's entries (the old check dropped the whole call: u2 stayed unbound, the draw was skipped) */
        for (i = 0; i < uav_n; i++)
            us[i] = (uav_first + i < uav_start) ? NULL : t3_view_of(uav[uav_first + i - uav_start].pDrvPrivate);
        agx_d11_set_uavs(c, 1, uav_first, uav_n, us);
    } else if (uav && uav_n && uav_first + uav_n <= AGX_D11_NUAV + uav_start && uav_first >= uav_start) {
        for (i = 0; i < uav_n; i++)
            us[i] = t3_view_of(uav[uav_first - uav_start + i].pDrvPrivate);
        agx_d11_set_uavs(c, 1, uav_first, uav_n, us);
    }
}

VOID APIENTRY agx_d3d11_pfnCsSetUnorderedAccessViews(D3D10DDI_HDEVICE h, UINT start, UINT n, CONST D3D11DDI_HUNORDEREDACCESSVIEW *uav, CONST UINT *counts)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_view *us[AGX_D11_NUAV];
    UINT i;

    if (!c || n > AGX_D11_NUAV)
        return;
    for (i = 0; i < n; i++)
        us[i] = uav ? t3_view_of(uav[i].pDrvPrivate) : NULL;
    agx_d11_set_uavs(c, 0, start, n, us);
    if (counts)
        agx_d11_set_uav_counts(c, n, us, counts);                    /* GG5SPEC K.2: the initial counts, in list order */
}

/* GG5SPEC K.2: pfnCopyStructureCount (the table entry of agxumd_ddi11_gen.c calls this when AGX_GG_CSATOM is set, else it is the E_NOTIMPL stub of package 184) */
VOID APIENTRY agx_d3d11_CopyStructureCountImpl(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE dst, UINT dst_off, D3D11DDI_HUNORDEREDACCESSVIEW uav)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_res *r = t3_res(dst);
    agx_d11_view *v = t3_view_of(uav.pDrvPrivate);

    if (!c || !r || !r->cur || !v) {
        t3_err(c, E_INVALIDARG);
        return;
    }
    (void)agx_d11_copy_structure_count(c, r->cur, (uint32_t)dst_off, v);     /* a refused copy is logged and dropped */
}

/* ---------------- draws, dispatches, GenMips ---------------- */

/* ClearRenderTargetView / ClearDepthStencilView (INTEGRATION 145: the context half existed since T2, the table entry was still a stub that removed the device at the first clear of a scene) */
AGX_STATIC_ASSERT((int)D3D10_DDI_CLEAR_DEPTH == 1 && (int)D3D10_DDI_CLEAR_STENCIL == 2, d11_clear_flag_values);

VOID APIENTRY agx_d3d11_pfnClearRenderTargetView(D3D10DDI_HDEVICE h, D3D10DDI_HRENDERTARGETVIEW view, FLOAT rgba[4])
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_view *v = t3_view_of(view.pDrvPrivate);
    agx_d11_ident *id;
    const agx_target *t;

    if (c && c->pred_skip)                               /* PREDIC */
        return;
    if (!c || !v || !v->res)
        return;                                          /* a null view: nothing to clear */
    if (agx_d11_clear_memonly(c, v, 1, NULL, rgba, NULL, 0))     /* GG1: a memory-only texture: CPU fill or a logged skip */
        return;
    id = agx_d11_view_ident(v);
    t = agx_d11_view_target(v);
    if (!id || !t) {
        agx_skip_note(AGX_SK_CLEARRTV_UNRES);
        agx_log("d3d11 ClearRenderTargetView: the view cannot be resolved (refused, the clear is dropped)");
        return;
    }
    if (t->rtv.on && !(agx_gg_bits() & AGX_GG_GPUCLEAR)) {       /* GG3V R.4: the clear of a subresource view is the GPU clear pass behind its own bit */
        agx_skip_note(AGX_SK_CLEARRTV_GPUCLEAR);
        agx_log("d3d11 ClearRenderTargetView: a view of level %u slice %u needs AGX_GG_GPUCLEAR (the clear is dropped)", (unsigned)t->rtv.level, (unsigned)t->rtv.slice);
        return;
    }
    agx_d11_clear_rtv(c, id, t, rgba);
}

VOID APIENTRY agx_d3d11_pfnClearDepthStencilView(D3D10DDI_HDEVICE h, D3D10DDI_HDEPTHSTENCILVIEW view, UINT flags, FLOAT depth, UINT8 stencil)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_view *v = t3_view_of(view.pDrvPrivate);
    agx_d11_ident *id;
    const agx_target *t;

    if (c && c->pred_skip)                               /* PREDIC */
        return;
    if (!c || !v || !v->res)
        return;
    if (agx_d11_clear_memonly(c, v, 1, NULL, NULL, NULL, 0))     /* GG1: logged skip */
        return;
    id = agx_d11_view_ident(v);
    t = agx_d11_view_target(v);
    if (!id || !t) {
        agx_skip_note(AGX_SK_CLEARDSV_UNRES);
        agx_log("d3d11 ClearDepthStencilView: the view cannot be resolved (refused, the clear is dropped)");
        return;
    }
    agx_d11_clear_dsv(c, id, t, (uint32_t)flags, depth, (uint32_t)stencil);
}

/* ClearView (D3D11.1; INTEGRATION 152): run 151 showed D3D11 / DXGI (DWM's second instance, D2D) calling it first, and the generated stub removed the device 170 times a second.  hView is the
 * private pointer of the view handle of viewType.  A render target with no rectangle takes the GPU clear pass, partial rectangles and UAVs are CPU fills; depth / buffer / video views and formats
 * the packer does not know are logged and accepted (never a device error). */
VOID APIENTRY agx_d3d11_pfnClearView(D3D10DDI_HDEVICE h, D3D11DDI_HANDLETYPE viewType, VOID *hView, CONST FLOAT color[4], CONST D3D10_DDI_RECT *rects, UINT nrects)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_rect r[64];
    uint32_t n = 0, i;
    static int once_other;

    if (c && c->pred_skip)                               /* PREDIC */
        return;
    if (!c || !hView || !color)
        return;
    if (viewType != D3D10DDI_HT_RENDERTARGETVIEW && viewType != D3D11DDI_HT_UNORDEREDACCESSVIEW) {
        if (!once_other) {
            once_other = 1;
            agx_log("d3d11 ClearView: view handle type %u (depth / shader resource / video view) is accepted and not cleared", (unsigned)viewType);
        }
        return;
    }
    if (rects && nrects) {
        /* the runtime passes the caller's rectangles; empty ones clear nothing (D3D11.1), the rest are packed */
        for (i = 0; i < nrects; i++) {
            if (rects[i].right <= rects[i].left || rects[i].bottom <= rects[i].top)
                continue;
            if (n < 64) {
                r[n].left = rects[i].left; r[n].top = rects[i].top; r[n].right = rects[i].right; r[n].bottom = rects[i].bottom;
                n++;
            }
        }
        if (n == 0)
            return;                                      /* only empty rectangles: nothing is cleared */
    }
    (void)agx_d11_clear_view(c, t3_view_of(hView), color, n ? r : NULL, n);
}

VOID APIENTRY agx_d3d11_pfnClearUnorderedAccessViewUint(D3D10DDI_HDEVICE h, D3D11DDI_HUNORDEREDACCESSVIEW view, CONST UINT v[4])
{
    agx_d11_ctx *c = t3_ctx(h);

    if (c && v && !c->pred_skip)
        (void)agx_d11_clear_uav(c, t3_view_of(view.pDrvPrivate), 0, v, NULL);
}

VOID APIENTRY agx_d3d11_pfnClearUnorderedAccessViewFloat(D3D10DDI_HDEVICE h, D3D11DDI_HUNORDEREDACCESSVIEW view, CONST FLOAT v[4])
{
    agx_d11_ctx *c = t3_ctx(h);

    if (c && v && !c->pred_skip)
        (void)agx_d11_clear_uav(c, t3_view_of(view.pDrvPrivate), 1, NULL, v);
}

VOID APIENTRY agx_d3d11_pfnDraw(D3D10DDI_HDEVICE h, UINT vc, UINT sv) { agx_d11_ctx *c = t3_ctx(h); if (c && !c->pred_skip) agx_d11_draw(c, vc, 1, sv, 0); }
VOID APIENTRY agx_d3d11_pfnDrawIndexed(D3D10DDI_HDEVICE h, UINT ic, UINT si, INT bv) { agx_d11_ctx *c = t3_ctx(h); if (c && !c->pred_skip) agx_d11_draw_indexed(c, ic, 1, si, bv, 0); }
VOID APIENTRY agx_d3d11_pfnDrawInstanced(D3D10DDI_HDEVICE h, UINT vc, UINT ic, UINT sv, UINT si) { agx_d11_ctx *c = t3_ctx(h); if (c && !c->pred_skip) agx_d11_draw(c, vc, ic, sv, si); }
VOID APIENTRY agx_d3d11_pfnDrawIndexedInstanced(D3D10DDI_HDEVICE h, UINT ic, UINT inst, UINT si, INT bv, UINT sinst) { agx_d11_ctx *c = t3_ctx(h); if (c && !c->pred_skip) agx_d11_draw_indexed(c, ic, inst, si, bv, sinst); }
VOID APIENTRY agx_d3d11_pfnDrawInstancedIndirect(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE a, UINT off) { agx_d11_ctx *c = t3_ctx(h); if (c && !c->pred_skip) agx_d11_draw_indirect(c, 0, t3_res(a), off); }
VOID APIENTRY agx_d3d11_pfnDrawIndexedInstancedIndirect(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE a, UINT off) { agx_d11_ctx *c = t3_ctx(h); if (c && !c->pred_skip) agx_d11_draw_indirect(c, 1, t3_res(a), off); }
VOID APIENTRY agx_d3d11_pfnDispatch(D3D10DDI_HDEVICE h, UINT x, UINT y, UINT z) { agx_d11_ctx *c = t3_ctx(h); if (c && !c->pred_skip) agx_d11_dispatch(c, x, y, z); }
VOID APIENTRY agx_d3d11_pfnDispatchIndirect(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE a, UINT off) { agx_d11_ctx *c = t3_ctx(h); if (c && !c->pred_skip) agx_d11_dispatch_indirect(c, t3_res(a), off); }
VOID APIENTRY agx_d3d11_pfnGenMips(D3D10DDI_HDEVICE h, D3D10DDI_HSHADERRESOURCEVIEW v) { agx_d11_ctx *c = t3_ctx(h); if (c && !c->pred_skip) (void)agx_d11_genmips(c, t3_view_of(v.pDrvPrivate)); }

/* ---------------- GG6S: the GS / HS / DS setters, SoSetTargets and DrawAuto (GG6SPEC 6) ----------------
 * A stage is live when its bit is set (GS: AGX_GG_SO or AGX_GG_GS, HS / DS: AGX_GG_TESS); otherwise each entry does exactly what the generated NOOP stub of 188 did (one log line, a second
 * one for a non-NULL bind, no error; DrawAuto: E_NOTIMPL), so a process with the bits clear behaves as before. */
static int t3_stage_live(uint32_t stage)
{
    (void)stage;     /* TESS retired (PKG206): every stage is live */
    return 1;
}
static int t3_any_handle(const void *const *h, UINT n)
{
    UINT i;

    for (i = 0; h && i < n; i++)
        if (h[i])
            return 1;
    return 0;
}
#define T3_STAGE_STUB(name, nonnull) do { static int once_, bound_; agx_d3d11_stub_hit(h, "d3d11." name, &once_, AGX_D3D11_STUB_NOOP); \
        if (nonnull) agx_d3d11_stub_hit(h, "d3d11." name " (a non-NULL bind of an unsupported stage, ignored)", &bound_, AGX_D3D11_STUB_NOOP); } while (0)
VOID APIENTRY agx_d3d11_pfnGsSetShader(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER s)
{
    agx_d11_ctx *c = t3_ctx(h);

    if (!t3_stage_live(AGX_D11_S_GS)) {
        T3_STAGE_STUB("pfnGsSetShader", s.pDrvPrivate != NULL);
        return;
    }
    if (c)
        agx_d11_set_shader(c, AGX_D11_S_GS, t3_obj_of(s.pDrvPrivate, AGX_D11_OK_GS));
}
VOID APIENTRY agx_d3d11_pfnGsSetConstantBuffers(D3D10DDI_HDEVICE h, UINT st, UINT n, CONST D3D10DDI_HRESOURCE *b, CONST UINT *f, CONST UINT *nc)
{
    if (!t3_stage_live(AGX_D11_S_GS)) {
        T3_STAGE_STUB("pfnGsSetConstantBuffers", t3_any_handle((const void *const *)b, n));
        return;
    }
    t3_set_cbs(h, AGX_D11_S_GS, st, n, b, f, nc);
}
VOID APIENTRY agx_d3d11_pfnGsSetShaderResources(D3D10DDI_HDEVICE h, UINT st, UINT n, CONST D3D10DDI_HSHADERRESOURCEVIEW *v)
{
    if (!t3_stage_live(AGX_D11_S_GS)) {
        T3_STAGE_STUB("pfnGsSetShaderResources", t3_any_handle((const void *const *)v, n));
        return;
    }
    t3_set_srvs(h, AGX_D11_S_GS, st, n, v);
}
VOID APIENTRY agx_d3d11_pfnGsSetSamplers(D3D10DDI_HDEVICE h, UINT st, UINT n, CONST D3D10DDI_HSAMPLER *p)
{
    if (!t3_stage_live(AGX_D11_S_GS)) {
        T3_STAGE_STUB("pfnGsSetSamplers", t3_any_handle((const void *const *)p, n));
        return;
    }
    t3_set_smps(h, AGX_D11_S_GS, st, n, p);
}

VOID APIENTRY agx_d3d11_pfnHsSetShader(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER s)
{
    agx_d11_ctx *c = t3_ctx(h);

    if (!t3_stage_live(AGX_D11_S_HS)) {
        T3_STAGE_STUB("pfnHsSetShader", s.pDrvPrivate != NULL);
        return;
    }
    if (c)
        agx_d11_set_shader(c, AGX_D11_S_HS, t3_obj_of(s.pDrvPrivate, AGX_D11_OK_HS));
}
VOID APIENTRY agx_d3d11_pfnHsSetConstantBuffers(D3D10DDI_HDEVICE h, UINT st, UINT n, CONST D3D10DDI_HRESOURCE *b, CONST UINT *f, CONST UINT *nc)
{
    if (!t3_stage_live(AGX_D11_S_HS)) {
        T3_STAGE_STUB("pfnHsSetConstantBuffers", t3_any_handle((const void *const *)b, n));
        return;
    }
    t3_set_cbs(h, AGX_D11_S_HS, st, n, b, f, nc);
}
VOID APIENTRY agx_d3d11_pfnHsSetShaderResources(D3D10DDI_HDEVICE h, UINT st, UINT n, CONST D3D10DDI_HSHADERRESOURCEVIEW *v)
{
    if (!t3_stage_live(AGX_D11_S_HS)) {
        T3_STAGE_STUB("pfnHsSetShaderResources", t3_any_handle((const void *const *)v, n));
        return;
    }
    t3_set_srvs(h, AGX_D11_S_HS, st, n, v);
}
VOID APIENTRY agx_d3d11_pfnHsSetSamplers(D3D10DDI_HDEVICE h, UINT st, UINT n, CONST D3D10DDI_HSAMPLER *p)
{
    if (!t3_stage_live(AGX_D11_S_HS)) {
        T3_STAGE_STUB("pfnHsSetSamplers", t3_any_handle((const void *const *)p, n));
        return;
    }
    t3_set_smps(h, AGX_D11_S_HS, st, n, p);
}

VOID APIENTRY agx_d3d11_pfnDsSetShader(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER s)
{
    agx_d11_ctx *c = t3_ctx(h);

    if (!t3_stage_live(AGX_D11_S_DS)) {
        T3_STAGE_STUB("pfnDsSetShader", s.pDrvPrivate != NULL);
        return;
    }
    if (c)
        agx_d11_set_shader(c, AGX_D11_S_DS, t3_obj_of(s.pDrvPrivate, AGX_D11_OK_DS));
}
VOID APIENTRY agx_d3d11_pfnDsSetConstantBuffers(D3D10DDI_HDEVICE h, UINT st, UINT n, CONST D3D10DDI_HRESOURCE *b, CONST UINT *f, CONST UINT *nc)
{
    if (!t3_stage_live(AGX_D11_S_DS)) {
        T3_STAGE_STUB("pfnDsSetConstantBuffers", t3_any_handle((const void *const *)b, n));
        return;
    }
    t3_set_cbs(h, AGX_D11_S_DS, st, n, b, f, nc);
}
VOID APIENTRY agx_d3d11_pfnDsSetShaderResources(D3D10DDI_HDEVICE h, UINT st, UINT n, CONST D3D10DDI_HSHADERRESOURCEVIEW *v)
{
    if (!t3_stage_live(AGX_D11_S_DS)) {
        T3_STAGE_STUB("pfnDsSetShaderResources", t3_any_handle((const void *const *)v, n));
        return;
    }
    t3_set_srvs(h, AGX_D11_S_DS, st, n, v);
}
VOID APIENTRY agx_d3d11_pfnDsSetSamplers(D3D10DDI_HDEVICE h, UINT st, UINT n, CONST D3D10DDI_HSAMPLER *p)
{
    if (!t3_stage_live(AGX_D11_S_DS)) {
        T3_STAGE_STUB("pfnDsSetSamplers", t3_any_handle((const void *const *)p, n));
        return;
    }
    t3_set_smps(h, AGX_D11_S_DS, st, n, p);
}

VOID APIENTRY agx_d3d11_pfnSoSetTargets(D3D10DDI_HDEVICE h, UINT n, UINT clear, CONST D3D10DDI_HRESOURCE *bufs, CONST UINT *offsets)
{
    agx_d11_ctx *c = t3_ctx(h);
    agx_d11_res *rs[4];
    UINT i;

    (void)clear;                                         /* slots n.. are cleared by agx_d11_set_so */
    if (!c || n > 4u)
        return;
    for (i = 0; i < n; i++)
        rs[i] = bufs ? t3_res(bufs[i]) : NULL;
    agx_d11_set_so(c, n, rs, (const uint32_t *)offsets);
}

/* PREDIC (MISC.md): SetPredication.  Without the bit: what the generated stub did (logged once, no error, the predicate ignored) */
VOID APIENTRY agx_d3d11_pfnSetPredication(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY q, BOOL value)
{
    static int once_, bound_;
    agx_d11_ctx *c;

    if (agx_gg_bits() & AGX_GG_PREDIC) {
        c = t3_ctx(h);
        if (c)
            agx_d11_set_predication(c, (agx_d3d11_query *)q.pDrvPrivate, value ? 1 : 0);
        return;
    }
    agx_d3d11_stub_hit(h, "d3d11.pfnSetPredication", &once_, AGX_D3D11_STUB_NOOP);
    if (q.pDrvPrivate != NULL)
        agx_d3d11_stub_hit(h, "d3d11.pfnSetPredication (a non-NULL bind of an unsupported stage, ignored)", &bound_, AGX_D3D11_STUB_NOOP);
}

VOID APIENTRY agx_d3d11_pfnDrawAuto(D3D10DDI_HDEVICE h)
{
    agx_d11_ctx *c = t3_ctx(h);

    if (c && !c->pred_skip)
        agx_d11_draw_auto(c);
}
