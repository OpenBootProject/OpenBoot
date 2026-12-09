// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_ddi_list.c - command list recording DDI: every entry translates its arguments to the portable IR
 * (agxumd_cmd.h) and calls agx_cl_*(). */
#include <stdio.h>
#include <string.h>
#include "agxumd_ddi.h"
#include "agxumd_ddi_gen.h"
#include "agxumd_gen1.h"
#include "agxumd_gg.h"

static agx_cmdlist *L(D3D12DDI_HCOMMANDLIST h)
{
    return agx_list_from_handle(h);
}

/* INTEGRATION.md 102: a bundle records the call instead (end of this file) */
static int brec(agx_cmdlist *l, uint32_t fn, const uint32_t *u, uint32_t nu, int32_t i0, uint64_t q0, void *p0, const void *data, size_t bytes);
enum { BC_DRAW = 1, BC_DRAWIDX, BC_DISPATCH, BC_TOPO, BC_PSO, BC_GRS, BC_CRS, BC_HEAPS, BC_GTABLE, BC_CTABLE, BC_GCONST, BC_CCONST, BC_GCBV, BC_GSRV, BC_GUAV, BC_CCBV, BC_CSRV, BC_CUAV,
       BC_VB, BC_IB, BC_BLEND, BC_SREF, BC_INDIRECT };
#define BREC(fn, nu, i0, q0, p0, data, bytes, ...) do { const uint32_t bu_[] = { 0, __VA_ARGS__ }; if (brec(l, fn, bu_ + 1, nu, i0, q0, p0, data, bytes)) return; } while (0)

VOID APIENTRY agx_list3d_pfnCloseCommandList(D3D12DDI_HCOMMANDLIST h)
{
    agx_cmdlist *l = L(h);

    if (!l)
        return;
    (void)agx_flist_close(&l->fl);                  /* the error callback ran when it failed */
}

VOID APIENTRY agx_list3d_pfnResetCommandList(D3D12DDI_HCOMMANDLIST h, CONST D3D12DDIARG_RESETCOMMANDLIST_0040 *a)
{
    agx_cmdlist *l = L(h);

    if (!l)
        return;
    agx_flist_reset(&l->fl);
    agx_bundle_free(l);                             /* INTEGRATION.md 102: a bundle records again */
    l->recorder = (a && a->hDrvCommandRecorder.pDrvPrivate) ? (agx_recorder *)a->hDrvCommandRecorder.pDrvPrivate : NULL;
}

VOID APIENTRY agx_list3d_pfnDrawInstanced(D3D12DDI_HCOMMANDLIST h, UINT vertexCount, UINT instanceCount, UINT startVertex, UINT startInstance)
{
    agx_cmdlist *l = L(h);

    BREC(BC_DRAW, 4, 0, 0, NULL, NULL, 0, vertexCount, instanceCount, startVertex, startInstance);
    if (!l)
        return;
    agx_flist_draw(&l->fl, vertexCount, instanceCount, startVertex, startInstance);
}

VOID APIENTRY agx_list3d_pfnClearRenderTargetView(D3D12DDI_HCOMMANDLIST h, D3D12DDI_CPU_DESCRIPTOR_HANDLE view, CONST FLOAT rgba[4],
                                                  UINT numRects, CONST D3D12DDI_RECT *rects)
{
    agx_cmdlist *l = L(h);
    agx_target t;

    (void)rects;
    if (!l)
        return;
    if (agx_target_from_cpu_descriptor(view, &t) != 0) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "ClearRenderTargetView: the descriptor is not a render target view");
        return;
    }
    agx_flist_clear_rtv(&l->fl, &t, rgba, numRects);
}

VOID APIENTRY agx_list3d_pfnResourceBarrier(D3D12DDI_HCOMMANDLIST h, UINT count, CONST D3D12DDIARG_RESOURCE_BARRIER_0022 *b)
{
    agx_cmdlist *l = L(h);
    UINT i;

    if (!l)
        return;
    for (i = 0; i < count; i++) {
        if (b[i].Type == D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION) {
            agx_resource *r = (agx_resource *)b[i].Transition.hResource.pDrvPrivate;

            if (!r || r->magic != AGX_MAGIC_RESOURCE) {
                agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "ResourceBarrier: unknown resource");
                return;
            }
            agx_flist_barrier(&l->fl, r->id, (uint32_t)b[i].Transition.StateBefore, (uint32_t)b[i].Transition.StateAfter);
        } else {
            /* UAV / aliasing / ranged barriers: treated as "all resources" (resource id 0), which ends the open pass.
             * Conservative, not wrong. */
            agx_flist_barrier(&l->fl, 0, 0, 0);
        }
    }
}

VOID APIENTRY agx_list3d_pfnIaSetTopology(D3D12DDI_HCOMMANDLIST h, D3D12DDI_PRIMITIVE_TOPOLOGY t)
{
    agx_cmdlist *l = L(h);
    int topo = -1;

    BREC(BC_TOPO, 1, 0, 0, NULL, NULL, 0, (uint32_t)t);
    if (!l)
        return;
    if (t == D3D12DDI_PRIMITIVE_TOPOLOGY_UNDEFINED)
        topo = AGX_TOPO_UNDEFINED;     /* the runtime sets it as the list's initial state: no state change, a draw without a topology is refused there */
    else if (t == D3D12DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST)
        topo = AGX_TOPO_TRIANGLELIST;
    else if (t == D3D12DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP)
        topo = AGX_TOPO_TRIANGLESTRIP;
    else if (t == D3D12DDI_PRIMITIVE_TOPOLOGY_LINELIST)
        topo = AGX_TOPO_LINELIST;
    else if (t == D3D12DDI_PRIMITIVE_TOPOLOGY_LINESTRIP)
        topo = AGX_TOPO_LINESTRIP;
    else if (t == D3D12DDI_PRIMITIVE_TOPOLOGY_POINTLIST)
        topo = AGX_TOPO_POINTLIST;
    agx_flist_set_topology(&l->fl, topo);
}

VOID APIENTRY agx_list3d_pfnRsSetViewports(D3D12DDI_HCOMMANDLIST h, UINT count, CONST D3D12DDI_VIEWPORT *v)
{
    agx_cmdlist *l = L(h);
    agx_viewport vp[16];   /* the recorder keeps at most 16 slots; it reads count of them */
    UINT i, n = count > 16u ? 16u : count;

    if (!l || count == 0)
        return;
    for (i = 0; i < n; i++) {
        vp[i].x = v[i].TopLeftX; vp[i].y = v[i].TopLeftY; vp[i].w = v[i].Width; vp[i].h = v[i].Height;
        vp[i].zmin = v[i].MinDepth; vp[i].zmax = v[i].MaxDepth;
    }
    agx_flist_set_viewports(&l->fl, n, vp);
}

VOID APIENTRY agx_list3d_pfnRsSetScissorRects(D3D12DDI_HCOMMANDLIST h, UINT count, CONST D3D12DDI_RECT *r)
{
    agx_cmdlist *l = L(h);
    agx_rect sc[16];
    UINT i, n = count > 16u ? 16u : count;

    if (!l || count == 0)
        return;
    for (i = 0; i < n; i++) {
        sc[i].left = r[i].left; sc[i].top = r[i].top; sc[i].right = r[i].right; sc[i].bottom = r[i].bottom;
    }
    agx_flist_set_scissors(&l->fl, n, sc);
}

VOID APIENTRY agx_list3d_pfnSetPipelineState(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HPIPELINESTATE hp)
{
    agx_cmdlist *l = L(h);
    agx_pso *p = (agx_pso *)hp.pDrvPrivate;

    BREC(BC_PSO, 0, 0, 0, hp.pDrvPrivate, NULL, 0, 0);
    if (!l)
        return;
    if (!p || p->magic != AGX_MAGIC_PSO) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "SetPipelineState: unknown pipeline state");
        return;
    }
    if (p->is_compute)
        agx_flist_set_compute_pipeline(&l->fl, p->cs_id);     /* a compute pipeline that is not a compiled kernel has cs_id 0: a dispatch with it is refused */
    else
        agx_flist_set_pipeline(&l->fl, p->id);
}

VOID APIENTRY agx_list3d_pfnSetGraphicsRootSignature(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HROOTSIGNATURE hr)
{
    agx_cmdlist *l = L(h);
    agx_rootsig *r = (agx_rootsig *)hr.pDrvPrivate;

    BREC(BC_GRS, 0, 0, 0, hr.pDrvPrivate, NULL, 0, 0);
    if (!l)
        return;
    if (!r || r->magic != AGX_MAGIC_ROOTSIG) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "SetGraphicsRootSignature: unknown root signature");
        return;
    }
    l->cur_root = r;
    agx_flist_set_root_signature(&l->fl, r->id);
    for (uint32_t k = 0; k < r->nstat; k++)
        agx_flist_set_sampler_reg(&l->fl, 0, r->stat_reg[k], &r->stat_smp[k]);       /* the static samplers: the pixel sampler array element of their register */
}

/* SetGraphicsRootConstantBufferView: the root parameter is resolved to the b register (0..2, space 0) through the layout of the root signature in force (agxumd_bind.c); a root CBV the layout
 * does not serve (b3+, another space) was logged when the root signature was created and is dropped here with a refusal of the list: its data would be missing from the draw. */
VOID APIENTRY agx_list3d_pfnSetGraphicsRootConstantBufferView(D3D12DDI_HCOMMANDLIST h, UINT RootParameterIndex, D3D12DDI_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    agx_cmdlist *l = L(h);
    const agx_rootsig *r;
    uint32_t n;

    BREC(BC_GCBV, 1, 0, (uint64_t)BufferLocation, NULL, NULL, 0, RootParameterIndex);
    if (!l)
        return;
    r = l->cur_root;
    if (!r) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "SetGraphicsRootConstantBufferView: no root signature set");
        return;
    }
    for (n = 0; n < AGX_BIND_CBV_SLOTS; n++)
        if (r->bind.cbv_param[n] == RootParameterIndex && !r->bind.cbv_in_table[n]) {
            agx_flist_set_cbv(&l->fl, n, (uint64_t)BufferLocation, 0);
            return;
        }
    agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, "SetGraphicsRootConstantBufferView: the root parameter is not a CBV b0..b2 of space 0 (agxumd_bind: not served)");
}

/* SetGraphicsRootShaderResourceView: the root parameter is resolved to the t register (0..15, space 0) through the layout in force; the buffer is what the vertex shader pulls from (agx3_binding.h
 * vertex-stage SRV, the pointer pair U0/8).  A root SRV the layout does not serve refuses the list: the draw would read a buffer that was never bound. */
VOID APIENTRY agx_list3d_pfnSetGraphicsRootShaderResourceView(D3D12DDI_HCOMMANDLIST h, UINT RootParameterIndex, D3D12DDI_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    agx_cmdlist *l = L(h);
    const agx_rootsig *r;
    uint32_t n;

    BREC(BC_GSRV, 1, 0, (uint64_t)BufferLocation, NULL, NULL, 0, RootParameterIndex);
    if (!l)
        return;
    r = l->cur_root;
    if (!r) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "SetGraphicsRootShaderResourceView: no root signature set");
        return;
    }
    for (n = 0; n < AGX_BIND_TEX_SLOTS; n++)
        if (r->bind.srv_root[n] == RootParameterIndex) {
            agx_flist_set_srv_buf(&l->fl, n, (uint64_t)BufferLocation);
            return;
        }
    agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, "SetGraphicsRootShaderResourceView: the root parameter is not a root SRV t0..t15 of space 0 (agxumd_bind: not served)");
}

/* SetGraphicsRootUnorderedAccessView: buffer writes in the vertex / pixel stage have no encoding in the shader back end (compute only): the list is refused with that reason */
VOID APIENTRY agx_list3d_pfnSetGraphicsRootUnorderedAccessView(D3D12DDI_HCOMMANDLIST h, UINT RootParameterIndex, D3D12DDI_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    agx_cmdlist *l = L(h);

    BREC(BC_GUAV, 1, 0, (uint64_t)BufferLocation, NULL, NULL, 0, RootParameterIndex);
    (void)RootParameterIndex;
    (void)BufferLocation;
    if (l)
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, "SetGraphicsRootUnorderedAccessView: a UAV in a graphics stage is not served (the back end has no buffer store in the vertex / pixel stage)");
}

/* SetGraphicsRoot32BitConstant(s): the parameter must be root constants the layout serves as b0..b2 (up to 16 values); anything else refuses the list (its data would be missing from the draw) */
static void set_root_consts(agx_cmdlist *l, UINT param, UINT n, const UINT *data, UINT dest, const char *what)
{
    const agx_rootsig *r = l->cur_root;
    uint32_t s;
    char msg[200];

    if (!r) {
        snprintf(msg, sizeof msg, "%s: no root signature set", what);
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, msg);
        return;
    }
    for (s = 0; s < AGX_BIND_CBV_SLOTS; s++)
        if (r->bind.cbv_param[s] == param && r->bind.cbv_const[s]) {
            if ((uint64_t)dest + n > r->bind.cbv_const[s]) {
                snprintf(msg, sizeof msg, "%s: values %u..%u of a parameter with %u", what, (unsigned)dest, (unsigned)(dest + n), (unsigned)r->bind.cbv_const[s]);
                agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, msg);
                return;
            }
            agx_flist_set_root_consts(&l->fl, s, dest, n, data);
            return;
        }
    snprintf(msg, sizeof msg, "%s: the root parameter is not 32-bit constants of b0..b2 of space 0 with up to 16 values (agxumd_bind: not served)", what);
    agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, msg);
}

VOID APIENTRY agx_list3d_pfnSetGraphicsRoot32BitConstant(D3D12DDI_HCOMMANDLIST h, UINT RootParameterIndex, UINT SrcData, UINT DestOffsetIn32BitValues)
{
    agx_cmdlist *l = L(h);

    BREC(BC_GCONST, 3, 0, 0, NULL, &SrcData, 4, RootParameterIndex, 1, DestOffsetIn32BitValues);
    if (l)
        set_root_consts(l, RootParameterIndex, 1, &SrcData, DestOffsetIn32BitValues, "SetGraphicsRoot32BitConstant");
}

VOID APIENTRY agx_list3d_pfnSetGraphicsRoot32BitConstants(D3D12DDI_HCOMMANDLIST h, UINT RootParameterIndex, UINT Num32BitValuesToSet, CONST void *pSrcData, UINT DestOffsetIn32BitValues)
{
    agx_cmdlist *l = L(h);

    BREC(BC_GCONST, 3, 0, 0, NULL, pSrcData, (size_t)Num32BitValuesToSet * 4u, RootParameterIndex, Num32BitValuesToSet, DestOffsetIn32BitValues);
    if (l && pSrcData)
        set_root_consts(l, RootParameterIndex, Num32BitValuesToSet, (const UINT *)pSrcData, DestOffsetIn32BitValues, "SetGraphicsRoot32BitConstants");
}

VOID APIENTRY agx_list3d_pfnIASetVertexBuffers(D3D12DDI_HCOMMANDLIST h, UINT start, UINT num, CONST D3D12DDI_VERTEX_BUFFER_VIEW *views)
{
    agx_cmdlist *l = L(h);
    agx_vertex_buffer vb[16];
    UINT i;

    BREC(BC_VB, 2, 0, 0, NULL, views, views ? (size_t)num * sizeof *views : 0, start, num);
    if (!l)
        return;
    if (num > 16) {
        /* the runtime clears all 32 slots as the list's initial state: views that are empty (no address / size, or no array at all) past slot 15 are no state; a real one there is refused */
        for (i = 16; i < num; i++)
            if (views && (views[i].BufferLocation || views[i].SizeInBytes)) {
                agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "IASetVertexBuffers: a view in a slot above 15");
                return;
            }
        if (start >= 16)
            return;
        num = 16 - start < 16 ? 16 - start : 16;
        if (num > 16)
            num = 16;
    }
    for (i = 0; views && i < num; i++) {
        if (!views[i].BufferLocation && !views[i].SizeInBytes && !views[i].StrideInBytes)
            continue;                       /* an unbind (the runtime does it for all slots at list reset): not a bound buffer */
        vb[0].slot = start + i;
        vb[0].gpu_va = views[i].BufferLocation;
        vb[0].size_bytes = views[i].SizeInBytes;
        vb[0].stride_bytes = views[i].StrideInBytes;
        agx_flist_set_vertex_buffers(&l->fl, start + i, 1, vb);
    }
}

/* stream output is not supported; the runtime unbinds it (0 views, or all views empty) as the list's initial state: no state */
VOID APIENTRY agx_list3d_pfnSOSetTargets(D3D12DDI_HCOMMANDLIST h, UINT start, UINT num, CONST D3D12DDI_STREAM_OUTPUT_BUFFER_VIEW *views)
{
    agx_cmdlist *l = L(h);
    UINT i;

    (void)start;
    if (!l)
        return;
    for (i = 0; views && i < num; i++)
        if (views[i].BufferLocation || views[i].SizeInBytes) {
            agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, "SOSetTargets: stream output is not supported");
            return;
        }
}

/* Initial list state the runtime sets with defaults; the blend factor is recorded (BLEND.md: a pipeline whose equation names it takes it from the draw), stencil and depth bounds are not (a pipeline that uses them is refused at its creation / draw).  Markers are debug annotations. */
VOID APIENTRY agx_list3d_pfnOmSetBlendFactor(D3D12DDI_HCOMMANDLIST h, CONST FLOAT f[4])
{
    agx_cmdlist *l = L(h);
    float v[4];

    BREC(BC_BLEND, 0, 0, 0, NULL, f, 4 * sizeof(FLOAT), 0);
    if (!l || !f)
        return;
    v[0] = f[0]; v[1] = f[1]; v[2] = f[2]; v[3] = f[3];
    agx_flist_set_blend_factor(&l->fl, v);
}

VOID APIENTRY agx_list3d_pfnOmSetStencilRef(D3D12DDI_HCOMMANDLIST h, UINT ref)
{
    agx_cmdlist *l = L(h);

    BREC(BC_SREF, 1, 0, 0, NULL, NULL, 0, ref);
    if (!l)
        return;
    agx_flist_set_stencil_ref(&l->fl, (uint32_t)ref);      /* CAPTURE-G-GEN 9: the draws that follow take it (the hardware compares 8 bits) */
}

VOID APIENTRY agx_list3d_pfnOMSetDepthBounds(D3D12DDI_HCOMMANDLIST h, FLOAT mn, FLOAT mx)
{
    (void)h;
    (void)mn;
    (void)mx;
}

VOID APIENTRY agx_list3d_pfnSetMarker(D3D12DDI_HCOMMANDLIST h, UINT64 m)
{
    (void)h;
    (void)m;
}

/* the other initial states of a list: no predication (a NULL resource), no sample positions (0 samples), the default view-instance mask; a real one is refused */
VOID APIENTRY agx_list3d_pfnSetPredication(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HRESOURCE res, UINT64 off, D3D12DDI_PREDICATION_OP op)
{
    agx_cmdlist *l = L(h);

    (void)off;
    (void)op;
    if (l && res.pDrvPrivate)
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, "SetPredication: predication is not supported");
}

VOID APIENTRY agx_list3d_pfnClearRootArguments(D3D12DDI_HCOMMANDLIST h)
{
    (void)h;      /* the runtime's list-reset state; the root arguments of this UMD are set explicitly before a draw */
}

VOID APIENTRY agx_list3d_pfnSetViewInstanceMask(D3D12DDI_HCOMMANDLIST h, UINT mask)
{
    agx_cmdlist *l = L(h);

    if (l && mask != 0 && mask != 1)
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, "SetViewInstanceMask: view instancing is not supported");
}

VOID APIENTRY agx_list3d_pfnSetSamplePositions(D3D12DDI_HCOMMANDLIST h, UINT nsamples, UINT npixels, D3D12DDI_SAMPLE_POSITION *pos)
{
    agx_cmdlist *l = L(h);

    (void)npixels;
    (void)pos;
    if (l && nsamples != 0)
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, "SetSamplePositions: programmable sample positions are not supported");
}

VOID APIENTRY agx_list3d_pfnOMSetRenderTargets(D3D12DDI_HCOMMANDLIST h, UINT num, CONST D3D12DDI_CPU_DESCRIPTOR_HANDLE *rtvs,
                                               BOOL singleHandleToRange, CONST D3D12DDI_CPU_DESCRIPTOR_HANDLE *dsv)
{
    agx_cmdlist *l = L(h);
    agx_target t[8], dt;
    UINT i;

    if (!l)
        return;
    if (num > 8 || (num && !rtvs)) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "OMSetRenderTargets: bad target count");
        return;
    }
    for (i = 0; i < num; i++) {
        D3D12DDI_CPU_DESCRIPTOR_HANDLE hd = rtvs[singleHandleToRange ? 0 : i];

        if (singleHandleToRange)
            hd.ptr += (SIZE_T)i * sizeof(agx_descriptor);       /* one handle names the first of num contiguous descriptors */
        if (agx_target_from_cpu_descriptor(hd, &t[i]) != 0) {
            agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "OMSetRenderTargets: the descriptor is not a render target view");
            return;
        }
    }
    if (dsv && agx_depth_from_cpu_descriptor(*dsv, &dt) != 0) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "OMSetRenderTargets: the descriptor is not a depth stencil view");
        return;
    }
    agx_flist_set_render_targets(&l->fl, num, t, dsv ? &dt : NULL);
}

VOID APIENTRY agx_list3d_pfnDrawIndexedInstanced(D3D12DDI_HCOMMANDLIST h, UINT indexCount, UINT instanceCount, UINT startIndex, INT baseVertex, UINT startInstance)
{
    agx_cmdlist *l = L(h);

    BREC(BC_DRAWIDX, 4, baseVertex, 0, NULL, NULL, 0, indexCount, instanceCount, startIndex, startInstance);
    if (!l)
        return;
    agx_flist_draw_indexed(&l->fl, indexCount, instanceCount, startIndex, (int32_t)baseVertex, startInstance);
}

VOID APIENTRY agx_list3d_pfnIASetIndexBuffer(D3D12DDI_HCOMMANDLIST h, CONST D3D12DDI_INDEX_BUFFER_VIEW *pDesc)
{
    agx_cmdlist *l = L(h);

    BREC(BC_IB, 0, 0, 0, NULL, pDesc, pDesc ? sizeof *pDesc : 0, 0);
    if (!l || !pDesc)                       /* a NULL view unbinds: nothing is recorded (an indexed draw without a buffer is the application's error) */
        return;
    agx_flist_set_index_buffer(&l->fl, pDesc->BufferLocation, pDesc->SizeInBytes, (uint32_t)pDesc->Format);
}

VOID APIENTRY agx_list3d_pfnClearDepthStencilView(D3D12DDI_HCOMMANDLIST h, D3D12DDI_CPU_DESCRIPTOR_HANDLE view, UINT clearFlags, FLOAT depth, UINT8 stencil,
                                                  UINT numRects, CONST D3D12DDI_RECT *rects)
{
    agx_cmdlist *l = L(h);
    agx_target t;

    (void)rects;
    if (!l)
        return;
    if (agx_depth_from_cpu_descriptor(view, &t) != 0) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "ClearDepthStencilView: the descriptor is not a depth stencil view");
        return;
    }
    agx_flist_clear_dsv(&l->fl, &t, (uint32_t)clearFlags, depth, (uint32_t)stencil, numRects);
}

/* The heaps are named by the descriptors themselves (the shader-visible GPU handle is the CPU address of the descriptor, see GetGPUDescriptorHandleForHeapStart),
 * so there is nothing to record. */
VOID APIENTRY agx_list3d_pfnSetDescriptorHeaps(D3D12DDI_HCOMMANDLIST h, UINT NumDescriptorHeaps, D3D12DDI_HDESCRIPTORHEAP *heaps)
{
    (void)h;
    (void)NumDescriptorHeaps;
    (void)heaps;
}

/* an SRV descriptor a draw can bind: a view of a live resource, or a NULL view CreateShaderResourceView wrote for a view it cannot build (INTEGRATION.md 100: sampled as zeros) */
static int srv_bindable(const agx_descriptor *c)
{
    return c->magic == AGX_MAGIC_DESC && c->kind == AGX_DESC_SRV && ((c->res && c->res->magic == AGX_MAGIC_RESOURCE) || (!c->res && c->u.srv.null_view));
}

static void srv_of(const agx_descriptor *ds, agx_srv *srv)
{
    const agx_resource *r = ds->res;

    memset(srv, 0, sizeof *srv);
    if (!r) {
        srv->null_view = 1;
        srv->is_array = ds->u.srv.array_size > 1;
        srv->layers = ds->u.srv.array_size > 1 ? ds->u.srv.array_size : 0;
        srv->mip_levels = 1;
        srv->swizzle = ds->u.srv.swizzle;
        return;
    }
    srv->resource_id = r->id;
    srv->gpu_va = r->gpu_va;
    srv->size_bytes = r->size_bytes;
    srv->width = (uint32_t)r->width;
    srv->height = r->height;
    srv->pitch_bytes = r->pitch_bytes;
    srv->dxgi_format = (uint32_t)r->format;
    srv->view_format = ds->format;
    srv->layout = r->layout;
    srv->mip_levels = ds->u.srv.mip_levels;
    srv->most_detailed_mip = ds->u.srv.most_detailed_mip;
    srv->swizzle = ds->u.srv.swizzle;
    srv->layers = ds->u.srv.array_size > 1 ? ds->u.srv.array_size : 0;
    srv->res_mips = r->mip_levels;
    srv->linrt = r->linrt;
    srv->first_slice = ds->u.srv.first_slice;
    srv->is_array = ds->u.srv.array_size > 1;
}

/* Descriptor tables of any mix of CBV / SRV / sampler ranges, in any order, with offsets (D3D11On12 gives each stage its own CBV, SRV and sampler table and one UAV table).  The layout of the root
 * signature in force (agxumd_bind.c) says which registers this parameter serves and at which descriptor index:
 *   - pixel t / s registers: decoded into the IR (agx_cl_set_srv_reg / agx_cl_set_sampler_reg: the general pixel texture path indexes the state arrays by register); a slot without a written
 *     descriptor of its kind is skipped (D3D12 requires only the descriptors a shader reads to be valid; D3D11On12 leaves unbound slots null);
 *   - CBVs: vertex b0..b2 and pixel b0..b1 of this table (a table both stages see sets both); an unwritten slot is skipped;
 *   - a table the draw path does not use (vertex t / s, GS / HS / DS, the UAV table) is accepted and records nothing, except a UAV table that holds a written UAV: no graphics stage can store, refused.
 * Without a layout entry the first descriptor decides (an SRV or a sampler = register 0, a CBV = ...), as before; anything else is refused with its reason. */
static void set_table_cbv(agx_cmdlist *l, uint32_t slot, const agx_descriptor *c)
{
    if (c->magic == AGX_MAGIC_DESC && c->kind == AGX_DESC_CBV)
        agx_flist_set_cbv(&l->fl, slot, c->u.cbv.gpu_va, c->u.cbv.size_bytes);
}

VOID APIENTRY agx_list3d_pfnSetGraphicsRootDescriptorTable(D3D12DDI_HCOMMANDLIST h, UINT RootParameterIndex, D3D12DDI_GPU_DESCRIPTOR_HANDLE BaseDescriptor)
{
    agx_cmdlist *l = L(h);
    const agx_descriptor *ds = (const agx_descriptor *)(ULONG_PTR)BaseDescriptor.ptr;
    uint32_t n, served = 0;

    BREC(BC_GTABLE, 1, 0, (uint64_t)BaseDescriptor.ptr, NULL, NULL, 0, RootParameterIndex);
    if (!l)
        return;
    if (!ds) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "SetGraphicsRootDescriptorTable: a null handle");
        return;
    }
    if (ds->magic != AGX_MAGIC_DESC) {
        /* INTEGRATION.md 100: a table whose first descriptor was never written (099: DWM after a refused CreateShaderResourceView, 34 removals) reads as null descriptors: the layout below
         * binds only the written slots of the table, an unwritten t register samples zeros (the zero state of an unbound register); without a layout nothing is bound.  Logged, not refused. */
        static volatile LONG logged;

        if (InterlockedIncrement(&logged) <= 32)
            agx_log("SetGraphicsRootDescriptorTable: parameter %u names an unwritten descriptor: read as a null descriptor (nothing bound there), the list stays", (unsigned)RootParameterIndex);
        if (!l->cur_root)
            return;
    }
    if (l->cur_root) {
        const agx_bind_layout *b = &l->cur_root->bind;

        for (n = 0; n < AGX_BIND_TEX_SLOTS; n++) {
            if (b->srv_param[n] == RootParameterIndex) {
                const agx_descriptor *c = ds + b->srv_offset[n];

                served++;
                if (srv_bindable(c)) {
                    agx_srv srv;

                    srv_of(c, &srv);
                    agx_flist_set_srv_reg(&l->fl, RootParameterIndex, n, &srv);
                }
            }
            if (b->smp_param[n] == RootParameterIndex) {
                const agx_descriptor *c = ds + b->smp_offset[n];

                served++;
                if (c->magic == AGX_MAGIC_DESC && c->kind == AGX_DESC_SAMPLER)
                    agx_flist_set_sampler_reg(&l->fl, RootParameterIndex, n, &c->u.smp);
            }
        }
        /* constant buffers: a table entry both stages see (same table, same descriptor) is one legacy slot, otherwise the stage-specific slot codes */
        {
            agx_bind_cbv_use use[AGX_BIND_CBV_SLOTS + AGX_BIND_PS_CBV_SLOTS];
            uint32_t k, nu = agx_bind_table_cbvs(b, RootParameterIndex, use);

            for (k = 0; k < nu; k++, served++)
                set_table_cbv(l, use[k].stages == 3 ? use[k].reg : use[k].stages == 1 ? AGX_CBV_VS(use[k].reg) : AGX_CBV_PS(use[k].reg), ds + use[k].offset);
        }
        if (served || ds->magic != AGX_MAGIC_DESC)
            return;
        if (RootParameterIndex < 32 && b->ignored_param[RootParameterIndex]) {
            if (ds->kind == AGX_DESC_UAV && ds->res)       /* a null UAV (D3D11On12 fills the table with them) is nothing to store to */
                agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, "SetGraphicsRootDescriptorTable: a written UAV in a graphics root signature: the vertex and pixel stages have no store, only a compute dispatch writes a UAV");
            return;
        }
    }
    if (srv_bindable(ds)) {
        agx_srv srv;

        srv_of(ds, &srv);
        agx_flist_set_srv(&l->fl, RootParameterIndex, &srv);
    } else if (ds->kind == AGX_DESC_SAMPLER) {
        agx_flist_set_sampler(&l->fl, RootParameterIndex, &ds->u.smp);
    } else if (ds->kind == AGX_DESC_CBV) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, "SetGraphicsRootDescriptorTable: a CBV table whose registers the root-signature layout does not serve (vertex b0..b2, pixel b0..b1 of space 0)");
    } else if (ds->kind == AGX_DESC_UAV) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, "SetGraphicsRootDescriptorTable: a UAV table in a graphics stage is not served (the back end has no buffer or texture store in the vertex / pixel stage)");
    } else {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, "SetGraphicsRootDescriptorTable: a table the root-signature layout does not serve whose first descriptor is not an SRV, a sampler or a CBV");
    }
}

static agx_resource *list_res(D3D12DDI_HRESOURCE h)
{
    agx_resource *r = (agx_resource *)h.pDrvPrivate;

    return (r && r->magic == AGX_MAGIC_RESOURCE) ? r : NULL;
}

/* the copies below record a CPU copy (agx_front_execute, run_copy_resource): buffer -> buffer, texture -> texture of one format */
static void fill_tex_copy(agx_copy_resource *c, const agx_resource *dr, const agx_resource *sr)
{
    memset(c, 0, sizeof *c);
    c->dst_resource_id = dr->id; c->src_resource_id = sr->id;
    c->dst_va = dr->gpu_va; c->src_va = sr->gpu_va;
    c->width = (uint32_t)sr->width; c->height = sr->height; c->format = (uint32_t)sr->format;
    c->dst_width = (uint32_t)dr->width; c->dst_height = dr->height; c->dst_format = (uint32_t)dr->format;
    c->src_pitch = sr->pitch_bytes; c->dst_pitch = dr->pitch_bytes;
    c->src_layout = sr->layout; c->dst_layout = dr->layout;
    c->src_linrt = sr->linrt;
    c->dst_mips = dr->mip_levels;
    c->src_bytes = sr->size_bytes; c->dst_bytes = dr->size_bytes;      /* DWMCOPY.md: the copy pass into a compressed destination */
    c->src_mips = sr->mip_levels; c->dst_linrt = dr->linrt;
    c->dst_rt_ok = agx_target_from_resource(dr, &c->dst_rt) == 0;
}

/* buffer footprint -> texture subresource, the upload path of a small texture; every other combination is refused */
VOID APIENTRY agx_list3d_pfnCopyTextureRegion(D3D12DDI_HCOMMANDLIST h, CONST D3D12DDIARG_BUFFER_PLACEMENT *dst, D3D12DDIARG_PLACED_RESOURCE dstPlaced,
                                              UINT dstX, UINT dstY, UINT dstZ, CONST D3D12DDIARG_BUFFER_PLACEMENT *src, D3D12DDIARG_PLACED_RESOURCE srcPlaced,
                                              CONST D3D12DDI_BOX *box)
{
    agx_cmdlist *l = L(h);
    agx_resource *dr, *sr;
    const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *fp;
    agx_copy_texture c;

    if (!l)
        return;
    if (dst && src && dstPlaced.Layout == D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED && dstPlaced.pLayout && srcPlaced.Layout == D3D12DDI_RL_SELECT_SUBRESOURCE) {
        /* texture subresource -> pitched buffer footprint: the readback of a render target */
        agx_copy_readback rb;
        agx_resource *tr = list_res(src->BaseAddress.UMD.hResource), *br = list_res(dst->BaseAddress.UMD.hResource);
        const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *dfp = (const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *)dstPlaced.pLayout;

        if (!tr || !br || tr->type != D3D12DDI_RT_TEXTURE2D || br->type != D3D12DDI_RT_BUFFER) {
            agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "CopyTextureRegion: readback needs a 2D texture source and a buffer destination");
            return;
        }
        memset(&rb, 0, sizeof rb);
        rb.src_resource_id = tr->id; rb.dst_resource_id = br->id;
        rb.src_va = tr->gpu_va; rb.src_layout = tr->layout;
        rb.src_width = (uint32_t)tr->width; rb.src_height = tr->height; rb.src_format = (uint32_t)tr->format;
        rb.src_subresource = (uint32_t)src->BaseAddress.UMD.Offset;
        if (tr->layout == AGX_LAYOUT_LINEAR && (tr->flags & D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS) && !(tr->flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET))
            rb.src_pitch = tr->pitch_bytes;          /* a RW texture: the compute write-back put its rows at the resource pitch (INTEGRATION.md 026) */
        if (tr->linrt)
            rb.src_pitch = tr->pitch_bytes;          /* DISPLAY.md 12.9: a linear render target: the GPU stored its rows at the resource pitch */
        rb.dst_va = br->gpu_va + dst->BaseAddress.UMD.Offset;
        rb.dst_row_pitch = dfp->Pitch; rb.dst_format = (uint32_t)dfp->Format;
        if (tr->format == DXGI_FORMAT_NV12) {
            /* AVD-WDDM.md B2: the readback of a decoded NV12 plane: plane 0 = R8 W x H at the start, plane 1 = R8G8 W/2 x H/2 at pitch * align32(H), linear rows of pitch_bytes */
            const UINT plane = rb.src_subresource;
            const DXGI_FORMAT pf = plane == 0 ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8G8_UNORM;

            if (plane > 1 || (dfp->Format != pf && dfp->Format != (plane == 0 ? DXGI_FORMAT_R8_TYPELESS : DXGI_FORMAT_R8G8_TYPELESS))) {
                agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, "CopyTextureRegion: NV12 readback of a subresource other than plane 0 (R8) / plane 1 (R8G8)");
                return;
            }
            rb.src_subresource = 0;
            rb.src_format = rb.dst_format = (uint32_t)pf;
            rb.src_pitch = tr->pitch_bytes;
            if (plane == 1) {
                rb.src_va += agx_vid_nv12_uv_offset(tr->pitch_bytes, tr->height);
                rb.src_width = (uint32_t)(tr->width / 2);
                rb.src_height = tr->height / 2;
            }
        }
        if (box) {
            rb.has_box = 1;
            rb.box[0] = box->Left; rb.box[1] = box->Top; rb.box[2] = box->Front; rb.box[3] = box->Right; rb.box[4] = box->Bottom; rb.box[5] = box->Back;
        }
        agx_flist_copy_readback(&l->fl, &rb);
        return;
    }
    if (dst && src && dstPlaced.Layout == D3D12DDI_RL_SELECT_SUBRESOURCE && srcPlaced.Layout == D3D12DDI_RL_SELECT_SUBRESOURCE) {
        /* texture subresource -> texture subresource (D3D11On12's CopyResource / CopySubresourceRegion): mip 0 / slice 0 of two 2D textures of one format */
        agx_resource *d2 = list_res(dst->BaseAddress.UMD.hResource), *s2 = list_res(src->BaseAddress.UMD.hResource);
        agx_copy_resource cr;

        if (!d2 || !s2 || d2->type != D3D12DDI_RT_TEXTURE2D || s2->type != D3D12DDI_RT_TEXTURE2D || dst->BaseAddress.UMD.Offset != 0 || src->BaseAddress.UMD.Offset != 0 || dstZ != 0) {
            agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, "CopyTextureRegion: texture to texture needs two 2D textures, subresource 0, z 0");
            return;
        }
        fill_tex_copy(&cr, d2, s2);
        cr.dst_x = dstX; cr.dst_y = dstY;
        if (box) {
            cr.has_box = 1;
            cr.box[0] = box->Left; cr.box[1] = box->Top; cr.box[2] = box->Front; cr.box[3] = box->Right; cr.box[4] = box->Bottom; cr.box[5] = box->Back;
        }
        agx_flist_copy_resource(&l->fl, &cr);
        return;
    }
    if (!dst || !src || dstPlaced.Layout != D3D12DDI_RL_SELECT_SUBRESOURCE || srcPlaced.Layout != D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED ||
        !srcPlaced.pLayout) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, "CopyTextureRegion: only a pitched buffer footprint -> texture subresource copy is recorded");
        return;
    }
    dr = list_res(dst->BaseAddress.UMD.hResource);
    sr = list_res(src->BaseAddress.UMD.hResource);
    if (!dr || !sr || dr->type != D3D12DDI_RT_TEXTURE2D || sr->type != D3D12DDI_RT_BUFFER) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "CopyTextureRegion: the destination is not a 2D texture or the source is not a buffer");
        return;
    }
    fp = (const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *)srcPlaced.pLayout;
    memset(&c, 0, sizeof c);
    c.dst_resource_id = dr->id;
    c.dst_subresource = (uint32_t)dst->BaseAddress.UMD.Offset;      /* D3D12DDI_RL_SELECT_SUBRESOURCE: Offset names the subresource */
    c.dst_x = dstX; c.dst_y = dstY; c.dst_z = dstZ;
    c.dst_width = (uint32_t)dr->width; c.dst_height = dr->height; c.dst_format = (uint32_t)dr->format;
    c.dst_va = dr->gpu_va; c.dst_pitch = dr->pitch_bytes; c.dst_layout = dr->layout;
    c.dst_mips = dr->mip_levels;
    if (dr->array_size > 1) {       /* section 16: one level per slice: subresource s = slice s, linear at s * pitch * height; the copy names the slice's memory as a subresource 0 */
        if (c.dst_subresource >= dr->array_size) {
            char msg[120];

            snprintf(msg, sizeof msg, "CopyTextureRegion: subresource %u of a %u-slice array texture with one level", c.dst_subresource, (unsigned)dr->array_size);
            agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, msg);
            return;
        }
        c.dst_va += (uint64_t)c.dst_subresource * dr->pitch_bytes * dr->height;
        c.dst_subresource = 0;
    }
    c.src_va = sr->gpu_va + src->BaseAddress.UMD.Offset;
    c.src_resource_id = sr->id;
    c.src_format = (uint32_t)fp->Format;
    if (dr->format == DXGI_FORMAT_NV12) {
        /* VIDEO.md step 2: plane 0 (Y) = an R8 image at the start, plane 1 (CbCr) = an R8G8 image of half the extent at pitch * height; the footprint names the plane's typeless or UNORM format */
        const UINT plane = c.dst_subresource;
        const DXGI_FORMAT pf = plane == 0 ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8G8_UNORM;

        if (plane > 1 || (fp->Format != pf && fp->Format != (plane == 0 ? DXGI_FORMAT_R8_TYPELESS : DXGI_FORMAT_R8G8_TYPELESS))) {
            char msg[140];

            snprintf(msg, sizeof msg, "CopyTextureRegion: NV12 subresource %u from a footprint of format %u (plane 0 = R8, plane 1 = R8G8)", plane, (unsigned)fp->Format);
            agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, msg);
            return;
        }
        c.dst_subresource = 0;
        c.dst_format = (uint32_t)pf;
        c.src_format = (uint32_t)pf;
        c.dst_mips = 1;
        if (plane == 1) {
            c.dst_va += agx_vid_nv12_uv_offset(dr->pitch_bytes, dr->height);   /* AVD-WDDM.md 2.4: pitch * align32(height) */
            c.dst_width = (uint32_t)(dr->width / 2);
            c.dst_height = dr->height / 2;
        }
    }
    c.src_width = fp->PhysicalWidth; c.src_height = fp->PhysicalHeight; c.src_depth = fp->PhysicalDepth;
    c.src_row_pitch = fp->Pitch; c.src_slice_pitch = fp->SlicePitch;
    if (box) {
        c.has_box = 1;
        c.box[0] = box->Left; c.box[1] = box->Top; c.box[2] = box->Front; c.box[3] = box->Right; c.box[4] = box->Bottom; c.box[5] = box->Back;
    }
    agx_flist_copy_texture(&l->fl, &c);
}

VOID APIENTRY agx_list3d_pfnResourceCopy(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HRESOURCE hDst, D3D12DDI_HRESOURCE hSrc)
{
    agx_cmdlist *l = L(h);
    agx_resource *dr = list_res(hDst), *sr = list_res(hSrc);
    agx_copy_resource c;

    if (!l)
        return;
    if (!dr || !sr || dr->type != sr->type) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "ResourceCopy: the resources are not two of ours of one kind");
        return;
    }
    if (sr->type == D3D12DDI_RT_BUFFER) {
        memset(&c, 0, sizeof c);
        c.dst_resource_id = dr->id; c.src_resource_id = sr->id; c.is_buffer = 1;
        c.dst_va = dr->gpu_va; c.src_va = sr->gpu_va;
        c.bytes = sr->size_bytes < dr->size_bytes ? sr->size_bytes : dr->size_bytes;
    } else if (sr->type == D3D12DDI_RT_TEXTURE2D) {
        if (sr->width != dr->width || sr->height != dr->height || sr->format != dr->format) {
            agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "ResourceCopy: the two textures differ in extent or format");
            return;
        }
        fill_tex_copy(&c, dr, sr);
    } else {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, "ResourceCopy: only buffers and 2D textures exist");
        return;
    }
    agx_flist_copy_resource(&l->fl, &c);
}

VOID APIENTRY agx_list3d_pfnCopyBufferRegion(D3D12DDI_HCOMMANDLIST h, D3D12DDIARG_BUFFER_PLACEMENT Dst, D3D12DDIARG_BUFFER_PLACEMENT Src, UINT64 SrcBytes)
{
    agx_cmdlist *l = L(h);
    agx_resource *dr, *sr;
    agx_copy_resource c;

    if (!l)
        return;
    dr = list_res(Dst.BaseAddress.UMD.hResource);
    sr = list_res(Src.BaseAddress.UMD.hResource);
    if (!dr || !sr || dr->type != D3D12DDI_RT_BUFFER || sr->type != D3D12DDI_RT_BUFFER) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "CopyBufferRegion: both sides must be buffers");
        return;
    }
    if (Dst.BaseAddress.UMD.Offset + SrcBytes > dr->size_bytes || Src.BaseAddress.UMD.Offset + SrcBytes > sr->size_bytes) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "CopyBufferRegion: the range leaves a buffer");
        return;
    }
    memset(&c, 0, sizeof c);
    c.dst_resource_id = dr->id; c.src_resource_id = sr->id; c.is_buffer = 1;
    c.dst_va = dr->gpu_va + Dst.BaseAddress.UMD.Offset;
    c.src_va = sr->gpu_va + Src.BaseAddress.UMD.Offset;
    c.bytes = SrcBytes;
    agx_flist_copy_resource(&l->fl, &c);
}

/* queries: nothing to record at BeginQuery.  EndQuery(TIMESTAMP) records a stamp cell of the heap: the front fills it when the list is executed with the clock of the list boundary (agx_front_execute:
 * the start of the list = the time just before its submission, the end = the time the submission is complete); the other types are made by ResolveQueryData (agx_query_fill) */
VOID APIENTRY agx_list3d_pfnBeginQuery(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HQUERYHEAP hq, D3D12DDI_QUERY_TYPE type, UINT index)
{
    (void)h; (void)hq; (void)type; (void)index;
}

VOID APIENTRY agx_list3d_pfnEndQuery(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HQUERYHEAP hq, D3D12DDI_QUERY_TYPE type, UINT index)
{
    agx_cmdlist *l = L(h);
    agx_queryheap *q = (agx_queryheap *)hq.pDrvPrivate;

    if (!l || (uint32_t)type != AGX_QTYPE_TIMESTAMP)
        return;
    if (!q || q->magic != AGX_MAGIC_QUERYHEAP || index >= q->count) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "EndQuery: the heap or the index is not valid");
        return;
    }
    agx_flist_query_stamp(&l->fl, &q->ts[index]);
}

VOID APIENTRY agx_list3d_pfnResolveQueryData(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HQUERYHEAP hq, D3D12DDI_QUERY_TYPE type, UINT start, UINT count,
                                             D3D12DDI_HRESOURCE hDst, UINT64 dstOffset)
{
    agx_cmdlist *l = L(h);
    agx_resource *dr = list_res(hDst);
    const agx_queryheap *q = (const agx_queryheap *)hq.pDrvPrivate;
    agx_query_resolve r;
    uint32_t es = agx_query_elem_size((uint32_t)type);

    if (!l)
        return;
    if (!dr || dr->type != D3D12DDI_RT_BUFFER || !q || q->magic != AGX_MAGIC_QUERYHEAP || !es || dstOffset + (UINT64)es * count > dr->size_bytes) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "ResolveQueryData: the heap, the type or the destination range is not valid");
        return;
    }
    memset(&r, 0, sizeof r);
    r.type = (uint32_t)type; r.start = start; r.count = count; r.dst_resource_id = dr->id;
    r.dst_va = dr->gpu_va + dstOffset;
    if ((uint32_t)type == AGX_QTYPE_TIMESTAMP && start + count <= q->count)
        r.src = q->ts + start;                  /* the cells EndQuery filled (execution order: the stamps of this list come first) */
    agx_flist_query_resolve(&l->fl, &r);
}


/* ---------------- compute (COMPUTE.md): the compute root signature, its arguments, Dispatch ---------------- */

VOID APIENTRY agx_list3d_pfnSetComputeRootSignature(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HROOTSIGNATURE hr)
{
    agx_cmdlist *l = L(h);
    agx_rootsig *r = (agx_rootsig *)hr.pDrvPrivate;

    BREC(BC_CRS, 0, 0, 0, hr.pDrvPrivate, NULL, 0, 0);
    if (!l)
        return;
    if (!r || r->magic != AGX_MAGIC_ROOTSIG) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "SetComputeRootSignature: unknown root signature");
        return;
    }
    l->cur_croot = r;
    agx_flist_set_compute_root_signature(&l->fl, r->id, r->cd_ok ? &r->cd : NULL);
}

VOID APIENTRY agx_list3d_pfnSetComputeRootConstantBufferView(D3D12DDI_HCOMMANDLIST h, UINT RootParameterIndex, D3D12DDI_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    agx_cmdlist *l = L(h);

    BREC(BC_CCBV, 1, 0, (uint64_t)BufferLocation, NULL, NULL, 0, RootParameterIndex);
    if (l)
        agx_flist_set_compute_root_view(&l->fl, RootParameterIndex, (uint64_t)BufferLocation, 0);
}

VOID APIENTRY agx_list3d_pfnSetComputeRootShaderResourceView(D3D12DDI_HCOMMANDLIST h, UINT RootParameterIndex, D3D12DDI_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    agx_cmdlist *l = L(h);

    BREC(BC_CSRV, 1, 0, (uint64_t)BufferLocation, NULL, NULL, 0, RootParameterIndex);
    if (l)
        agx_flist_set_compute_root_view(&l->fl, RootParameterIndex, (uint64_t)BufferLocation, 0);
}

VOID APIENTRY agx_list3d_pfnSetComputeRootUnorderedAccessView(D3D12DDI_HCOMMANDLIST h, UINT RootParameterIndex, D3D12DDI_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    agx_cmdlist *l = L(h);

    BREC(BC_CUAV, 1, 0, (uint64_t)BufferLocation, NULL, NULL, 0, RootParameterIndex);
    if (l)
        agx_flist_set_compute_root_view(&l->fl, RootParameterIndex, (uint64_t)BufferLocation, 0);
}

VOID APIENTRY agx_list3d_pfnSetComputeRoot32BitConstant(D3D12DDI_HCOMMANDLIST h, UINT RootParameterIndex, UINT SrcData, UINT DestOffsetIn32BitValues)
{
    agx_cmdlist *l = L(h);

    BREC(BC_CCONST, 3, 0, 0, NULL, &SrcData, 4, RootParameterIndex, 1, DestOffsetIn32BitValues);
    if (l)
        agx_flist_set_compute_root_consts(&l->fl, RootParameterIndex, DestOffsetIn32BitValues, 1, &SrcData);
}

VOID APIENTRY agx_list3d_pfnSetComputeRoot32BitConstants(D3D12DDI_HCOMMANDLIST h, UINT RootParameterIndex, UINT Num32BitValuesToSet, CONST void *pSrcData, UINT DestOffsetIn32BitValues)
{
    agx_cmdlist *l = L(h);

    BREC(BC_CCONST, 3, 0, 0, NULL, pSrcData, (size_t)Num32BitValuesToSet * 4u, RootParameterIndex, Num32BitValuesToSet, DestOffsetIn32BitValues);
    if (l && pSrcData)
        agx_flist_set_compute_root_consts(&l->fl, RootParameterIndex, DestOffsetIn32BitValues, Num32BitValuesToSet, (const uint32_t *)pSrcData);
}

/* a descriptor as the compute binding sees it: a buffer view of the class its table range says, a 2-D (array) texture SRV, a RWTexture2D UAV (026), a sampler; anything else (a typed buffer view, a null view, an unwritten
 * slot) is kind NONE and refused with the reason when a kernel binding reads it */
static void compute_desc(agx_cd_desc *out, const agx_descriptor *d, int cls)
{
    memset(out, 0, sizeof *out);
    if (d->magic != AGX_MAGIC_DESC)
        return;
    if (cls == 2 && d->kind == AGX_DESC_CBV) {
        out->kind = AGX_CD_D_BUFFER; out->cls = 2; out->va = d->u.cbv.gpu_va; out->size = d->u.cbv.size_bytes;
    } else if (cls == 0 && d->kind == AGX_DESC_BSRV) {
        out->kind = AGX_CD_D_BUFFER; out->cls = 0; out->va = d->u.bsrv.gpu_va; out->size = d->u.bsrv.size_bytes;
    } else if (cls == 1 && d->kind == AGX_DESC_UAV && !d->u.uav.is_null && d->u.uav.dimension == AGX_UAVDIM_BUFFER && (d->u.uav.format == 0 || d->u.uav.raw)) {
        out->kind = AGX_CD_D_BUFFER; out->cls = 1; out->va = d->u.uav.gpu_va; out->size = d->u.uav.size_bytes;    } else if (cls == 0 && d->kind == AGX_DESC_SRV && d->res && d->res->magic == AGX_MAGIC_RESOURCE) {
        /* E1: a 2-D texture view; the state is built when the dispatch runs (agx_cfront_run swizzles the texture's linear rows into the slot's shadow, agx_gen1_tex_build) */
        const agx_resource *r = d->res;

        out->kind = AGX_CD_D_TEXTURE; out->cls = 0; out->va = r->gpu_va; out->size = r->size_bytes;
        out->tx.w = (uint32_t)r->width; out->tx.h = r->height; out->tx.pitch = r->pitch_bytes; out->tx.layout = r->layout;
        out->tx.fmt = d->format ? (uint32_t)d->format : (uint32_t)r->format;
        out->tx.levels = d->u.srv.mip_levels ? d->u.srv.mip_levels : 1;
        out->tx.layers = d->u.srv.array_size > 1 ? d->u.srv.array_size : 0;     /* section 16: a Texture2DArray view */
    } else if (cls == 1 && d->kind == AGX_DESC_UAV && !d->u.uav.is_null && d->u.uav.dimension == AGX_UAVDIM_TEXTURE2D && d->u.uav.mip == 0 && d->u.uav.first_slice == 0 &&
               d->u.uav.array_size <= 1 && d->res && d->res->magic == AGX_MAGIC_RESOURCE && d->res->type == D3D12DDI_RT_TEXTURE2D && d->res->array_size <= 1) {
        /* INTEGRATION.md 026: a RWTexture2D view (mip 0 of a 2-D texture): agx_cfront_run builds the image over the slot's shadow and writes it back after the dispatch (agx_gen1_img_build) */
        const agx_resource *r = d->res;

        out->kind = AGX_CD_D_TEXTURE; out->cls = 1; out->va = r->gpu_va; out->size = r->size_bytes;
        out->tx.w = (uint32_t)r->width; out->tx.h = r->height; out->tx.pitch = r->pitch_bytes; out->tx.layout = r->layout;
        out->tx.fmt = d->u.uav.format ? d->u.uav.format : (uint32_t)r->format;
        out->tx.levels = 1;
    } else if (cls == 3 && d->kind == AGX_DESC_SAMPLER) {
        uint64_t w = 0;
        char why[200];

        if (agx_gen1_sampler_state(&d->u.smp, &w, why, sizeof why) == 0) {
            out->kind = AGX_CD_D_SAMPLER; out->cls = 3;
            for (unsigned q = 0; q < 8; q++)
                out->state[q] = (uint8_t)(w >> (8 * q));
        } else
            agx_log("SetComputeRootDescriptorTable: sampler refused: %s", why);
    }

}

VOID APIENTRY agx_list3d_pfnSetComputeRootDescriptorTable(D3D12DDI_HCOMMANDLIST h, UINT RootParameterIndex, D3D12DDI_GPU_DESCRIPTOR_HANDLE BaseDescriptor)
{
    agx_cmdlist *l = L(h);
    const agx_descriptor *ds = (const agx_descriptor *)(ULONG_PTR)BaseDescriptor.ptr;
    agx_cd_desc d[AGX_CD_MAX_TABLE];
    uint32_t n, i;

    BREC(BC_CTABLE, 1, 0, (uint64_t)BaseDescriptor.ptr, NULL, NULL, 0, RootParameterIndex);
    if (!l)
        return;
    if (!l->cur_croot || !l->cur_croot->cd_ok) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "SetComputeRootDescriptorTable: no usable compute root signature set");
        return;
    }
    if (!ds) {      /* INTEGRATION.md 100: an unwritten first descriptor is a null one (compute_desc: kind NONE, refused only if the kernel's binding reads it) */
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "SetComputeRootDescriptorTable: a null handle");
        return;
    }
    n = agx_cd_table_size(&l->cur_croot->cd, RootParameterIndex);
    if (n > AGX_CD_MAX_TABLE)
        n = AGX_CD_MAX_TABLE;
    for (i = 0; i < n; i++)
        compute_desc(&d[i], ds + i, agx_cd_table_class(&l->cur_croot->cd, RootParameterIndex, i));
    agx_flist_set_compute_table(&l->fl, RootParameterIndex, d, n);
}

VOID APIENTRY agx_list3d_pfnDispatch(D3D12DDI_HCOMMANDLIST h, UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ)
{
    agx_cmdlist *l = L(h);

    BREC(BC_DISPATCH, 3, 0, 0, NULL, NULL, 0, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
    if (l)
        agx_flist_dispatch(&l->fl, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
}

/* agx-p1, PRESENT-PATH P1 (./scratch/h-artifacts/m2/agx-int-019/present-ddi/REPORT.md): D3D12's present DDI is an output-only call. The UMD records no GPU work and calls no callback; it reports the
 * back buffer's kernel allocation handle and the queue's kernel context, and the runtime itself calls D3DKMTPresent (DXGI's flip-model present-history token, RedirectedFlip, composed by DWM;
 * dxgkrnl never calls the KMD's DxgkDdiPresent on that path [re]). p5 (HWQUEUES) is set only on a hardware-scheduled device, p4 (CONTEXTS) otherwise: both may be NULL.
 * The buffer is the AGX-compressed target as rendered: no resolve to linear BGRA yet (Q11; what DWM on another adapter reads from it is open). */
VOID APIENTRY agx_list3d_pfnPresent(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HCOMMANDQUEUE hq, CONST D3D12DDIARG_PRESENT_0001 *a, D3D12DDI_PRESENT_0051 *out, D3D12DDI_PRESENT_CONTEXTS_0051 *ctx,
                                     D3D12DDI_PRESENT_HWQUEUES_0051 *hw)
{
    static volatile LONG logged;
    agx_cmdlist *l = L(h);
    agx_queue *q = (agx_queue *)hq.pDrvPrivate;
    const agx_resource *src = NULL, *dst = NULL;
    UINT flags = 0;

    if (out)
        memset(out, 0, sizeof *out);
    if (ctx)
        memset(ctx, 0, sizeof *ctx);
    if (hw)
        memset(hw, 0, sizeof *hw);
    if (!l || !a || !out)
        return;
    if (a->SurfacesToPresent >= 1 && a->phSurfacesToPresent)
        src = (const agx_resource *)a->phSurfacesToPresent[0].hSurface.pDrvPrivate;
    if (a->hDstResource.pDrvPrivate)
        dst = (const agx_resource *)a->hDstResource.pDrvPrivate;
    if (!src || src->magic != AGX_MAGIC_RESOURCE || !src->heap || !src->heap->has_alloc) {
        agx_log("Present: no back buffer (surfaces %u): refused", a->SurfacesToPresent);
        agx_set_list_error(l, E_INVALIDARG);
        return;
    }
    out->BroadcastSrcAllocation[0] = (D3DKMT_HANDLE)src->heap->alloc.handle;
    out->BroadcastDstAllocation[0] = (dst && dst->magic == AGX_MAGIC_RESOURCE && dst->heap && dst->heap->has_alloc) ? (D3DKMT_HANDLE)dst->heap->alloc.handle : 0;
    out->AddedGpuWork = FALSE;
    out->BackBufferMultiplicity = 1;
    out->SyncIntervalOverrideValid = FALSE;
    if (ctx)
        ctx->hContext = (q && q->ctx) ? (HANDLE)agx_kmt_ctx_os_handle(q->ctx) : NULL;
    memcpy(&flags, &a->Flags, sizeof flags < sizeof a->Flags ? sizeof flags : sizeof a->Flags);
    /* DISPLAY.md 19 (132): the first 64, then one in 64; the heap flags say whether DXGI made the back buffer a primary (0x10), which a flip to the panel needs */
    {
        const LONG n = InterlockedIncrement(&logged);

        if (n <= 64 || (n % 64) == 0 || (agx_gg_bits() & AGX_GG_LOGREG)) /* LOGREG (DESK3): every Present of the process is logged (the ghost pointers: which back buffer, how many dirty rects, in what order) */
            agx_log("Present #%ld: back buffer handle 0x%llx va 0x%llx %ux%u fmt %u layout %u%s, heap flags 0x%x%s, dst 0x%x, flags 0x%x, interval %u, source %u, surfaces %u, compose %d, context %p (%s), dirty rects %u",
                    (long)n, (unsigned long long)src->heap->alloc.handle, (unsigned long long)src->gpu_va, (unsigned)src->width, (unsigned)src->height, (unsigned)src->format, (unsigned)src->layout,
                    src->heap->gpu_only ? " (GPU-only shared)" : "", src->heap->heap_flags, (src->heap->heap_flags & D3D12DDI_HEAP_FLAG_PRIMARY) ? " PRIMARY" : " (not a primary: dxgkrnl cannot flip it to the panel)",
                    (unsigned)out->BroadcastDstAllocation[0], (unsigned)flags, (unsigned)a->FlipInterval, (unsigned)a->VidPnSourceID, (unsigned)a->SurfacesToPresent, (int)a->OptimizeForComposition,
                    ctx ? ctx->hContext : NULL, hw ? "hardware queues" : "contexts", a->DirtyRects);
    }
}

/* INTEGRATION.md 101: DiscardResource only says the contents of the (sub)resource become undefined; keeping them is a valid implementation.  The stub set the list error, and every
 * one of the 42 device removals of DWM in 30 s (100, DisplayMode 3) came right after it */
VOID APIENTRY agx_list3d_pfnDiscardResource(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HRESOURCE r, CONST D3D12DDIARG_DISCARD_RESOURCE_0003 *a)
{
    (void)h; (void)r; (void)a;
    agx_stub_log("list3d.pfnDiscardResource (a no-op: the contents stay, which D3D allows)");
}

/* INTEGRATION.md 101: no protected resource sessions are reported, so the only session the runtime can pass is NULL (= none): nothing to do */
VOID APIENTRY agx_list3d_pfnSetProtectedResourceSession(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HPROTECTEDRESOURCESESSION_0030 s)
{
    (void)h; (void)s;
    agx_stub_log("list3d.pfnSetProtectedResourceSession (no sessions exist: a no-op)");
}

/* INTEGRATION.md 101: EnumerateMetaCommands reports none, so no meta command object exists that these could name: logged, nothing done, the list stays valid */
VOID APIENTRY agx_list3d_pfnInitializeMetaCommand(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HMETACOMMAND_0052 m, CONST void *p, SIZE_T n)
{
    (void)h; (void)m; (void)p; (void)n;
    agx_stub_log("list3d.pfnInitializeMetaCommand (no meta commands are reported: a no-op)");
}

VOID APIENTRY agx_list3d_pfnExecuteMetaCommand(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HMETACOMMAND_0052 m, CONST void *p, SIZE_T n)
{
    (void)h; (void)m; (void)p; (void)n;
    agx_stub_log("list3d.pfnExecuteMetaCommand (no meta commands are reported: a no-op)");
}

/* ======================================================================================================================================================
 * INTEGRATION.md 102 (D3D11-PATH D.23): the D3D12 DDIs that were fatal stubs and that DWM / D3D11On12 / ANGLE can reach.  Each is CPU work at execution
 * (agxumd_front.c orders it against the passes and dispatches) or a copy the front already does.
 * ====================================================================================================================================================== */

static const agx_descriptor *uav_desc(D3D12DDI_CPU_DESCRIPTOR_HANDLE cpu, D3D12DDI_GPU_DESCRIPTOR_HANDLE gpu)
{
    const agx_descriptor *d = (const agx_descriptor *)(ULONG_PTR)cpu.ptr;

    if (!d || d->magic != AGX_MAGIC_DESC)
        d = (const agx_descriptor *)(ULONG_PTR)gpu.ptr;     /* the runtime copied the view into the shader-visible heap too: the same 128-byte record */
    return (d && d->magic == AGX_MAGIC_DESC && d->kind == AGX_DESC_UAV) ? d : NULL;
}

/* ClearUnorderedAccessViewUint / Float (D3D11 ClearUnorderedAccessView* through D3D11On12, ImmediateContext.cpp 1446 / 1468): the view's elements get the value packed into its format; a buffer view is
 * filled over the bytes it covers, a 2-D texture view (level 0, any slices of the view) over its rectangles.  No GPU pass: the memory of every resource is CPU visible (the readback path relies on it) */
static void uav_clear(D3D12DDI_HCOMMANDLIST h, D3D12DDI_GPU_DESCRIPTOR_HANDLE gpu, D3D12DDI_CPU_DESCRIPTOR_HANDLE cpu, D3D12DDI_HRESOURCE hres, int is_float, const UINT *u, const FLOAT *v,
                      UINT nrects, const D3D12DDI_RECT *rects, const char *name)
{
    agx_cmdlist *l = L(h);
    const agx_descriptor *d = uav_desc(cpu, gpu);
    agx_resource *r = list_res(hres);
    const agx_uav *uv;
    agx_uav_clear c;
    const char *why = "";
    uint32_t zero[4] = { 0, 0, 0, 0 }, s, slices;
    float fz[4] = { 0, 0, 0, 0 };
    char msg[240];

    if (!l)
        return;
    if (!d) {
        snprintf(msg, sizeof msg, "%s: the descriptor is not an unordered access view", name);
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, msg);
        return;
    }
    uv = &d->u.uav;
    if (!r)
        r = d->res;
    if (uv->is_null || !r || r->magic != AGX_MAGIC_RESOURCE)
        return;                                       /* a null view: nothing to clear */
    memset(&c, 0, sizeof c);
    c.resource_id = r->id;
    if (agx_uav_clear_pack(uv->format, (int)uv->raw, is_float, is_float ? zero : (const uint32_t *)u, is_float ? (const float *)v : fz, c.pattern, &c.elem_bytes, &why) != 0) {
        snprintf(msg, sizeof msg, "%s: %s (view format %u)", name, why, uv->format);
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, msg);
        return;
    }
    if (uv->dimension == AGX_UAVDIM_BUFFER) {
        c.is_buffer = 1;
        c.va = uv->gpu_va;
        c.bytes = uv->size_bytes;
        if (uv->stride && uv->stride != c.elem_bytes && (uv->format != 0 || uv->stride % 4u != 0)) {
            snprintf(msg, sizeof msg, "%s: element stride %u of a view of %u-byte elements", name, uv->stride, c.elem_bytes);
            agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, msg);
            return;
        }
        agx_flist_uav_clear(&l->fl, &c);              /* rectangles do not apply to buffers (D3D: ignored) */
        return;
    }
    if (uv->dimension != AGX_UAVDIM_TEXTURE2D || r->type != D3D12DDI_RT_TEXTURE2D || uv->mip != 0) {
        snprintf(msg, sizeof msg, "%s: only buffer views and level 0 of 2-D texture views are cleared (dimension %u, mip %u)", name, uv->dimension, uv->mip);
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, msg);
        return;
    }
    if (nrects > AGX_UCLR_MAX_RECTS) {
        snprintf(msg, sizeof msg, "%s: %u rectangles (at most %u)", name, nrects, AGX_UCLR_MAX_RECTS);
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, msg);
        return;
    }
    if (r->layout == AGX_LAYOUT_COMPRESSED && (r->array_size > 1 || uv->first_slice != 0)) {
        snprintf(msg, sizeof msg, "%s: a slice of a compressed array target", name);
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, msg);
        return;
    }
    c.width = (uint32_t)r->width; c.height = r->height; c.pitch = r->pitch_bytes; c.layout = r->layout; c.dxgi_format = (uint32_t)r->format;
    c.mips = r->mip_levels; c.linrt = r->linrt;
    c.nrects = nrects;
    for (s = 0; s < nrects; s++) {
        c.rects[s].left = rects[s].left; c.rects[s].top = rects[s].top; c.rects[s].right = rects[s].right; c.rects[s].bottom = rects[s].bottom;
    }
    slices = uv->array_size ? uv->array_size : 1;
    if (r->array_size <= 1)
        slices = 1;
    for (s = 0; s < slices; s++) {
        c.va = r->gpu_va + (uint64_t)(uv->first_slice + s) * r->pitch_bytes * r->height;   /* section 16: slice k of a linear array texture at k * pitch * height */
        agx_flist_uav_clear(&l->fl, &c);
    }
}

VOID APIENTRY agx_list3d_pfnClearUnorderedAccessViewUint(D3D12DDI_HCOMMANDLIST h, D3D12DDI_GPU_DESCRIPTOR_HANDLE gpu, D3D12DDI_CPU_DESCRIPTOR_HANDLE cpu, D3D12DDI_HRESOURCE hres,
                                                         CONST UINT vals[4], UINT nrects, CONST D3D12DDI_RECT *rects)
{
    uav_clear(h, gpu, cpu, hres, 0, vals, NULL, nrects, rects, "ClearUnorderedAccessViewUint");
}

VOID APIENTRY agx_list3d_pfnClearUnorderedAccessViewFloat(D3D12DDI_HCOMMANDLIST h, D3D12DDI_GPU_DESCRIPTOR_HANDLE gpu, D3D12DDI_CPU_DESCRIPTOR_HANDLE cpu, D3D12DDI_HRESOURCE hres,
                                                          CONST FLOAT vals[4], UINT nrects, CONST D3D12DDI_RECT *rects)
{
    uav_clear(h, gpu, cpu, hres, 1, NULL, vals, nrects, rects, "ClearUnorderedAccessViewFloat");
}

/* ResolveSubresource(Region): every resource has one sample (CheckMultisampleQualityLevels reports none above 1 and CreateResource refuses MSAA), and the resolve of a one-sample source is a copy of
 * it (any resolve mode: average / min / max of one sample is the sample).  DECOMPRESS of a resource into itself is a no-op.  The copy is the texture copy of CopyTextureRegion (subresource 0). */
static void resolve_copy(agx_cmdlist *l, agx_resource *dr, UINT dsub, UINT dx, UINT dy, agx_resource *sr, UINT ssub, const D3D12DDI_RECT *srect, DXGI_FORMAT fmt, const char *name)
{
    agx_copy_resource cr;
    char msg[200];

    if (!dr || !sr || dr->type != D3D12DDI_RT_TEXTURE2D || sr->type != D3D12DDI_RT_TEXTURE2D) {
        snprintf(msg, sizeof msg, "%s: two 2-D textures are needed", name);
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, msg);
        return;
    }
    if (dr == sr && dsub == ssub)
        return;                                       /* an in-place resolve of one sample (D3D12_RESOLVE_MODE_DECOMPRESS): nothing to do */
    if (dsub != 0 || ssub != 0) {
        snprintf(msg, sizeof msg, "%s: subresource %u -> %u (only subresource 0 is copied)", name, ssub, dsub);
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, msg);
        return;
    }
    fill_tex_copy(&cr, dr, sr);
    if (sr->format != dr->format) {                   /* typeless pairs: the resolve names the format both are read as */
        if (fmt == 0 || agx_front_format_bytes((uint32_t)fmt) == 0 || agx_front_format_bytes((uint32_t)fmt) != agx_front_format_bytes((uint32_t)sr->format) ||
            agx_front_format_bytes((uint32_t)fmt) != agx_front_format_bytes((uint32_t)dr->format)) {
            snprintf(msg, sizeof msg, "%s: formats %u -> %u as %u", name, (unsigned)sr->format, (unsigned)dr->format, (unsigned)fmt);
            agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, msg);
            return;
        }
        cr.format = cr.dst_format = (uint32_t)fmt;
    }
    cr.dst_x = dx; cr.dst_y = dy;
    if (srect) {
        cr.has_box = 1;
        cr.box[0] = srect->left; cr.box[1] = srect->top; cr.box[2] = 0; cr.box[3] = srect->right; cr.box[4] = srect->bottom; cr.box[5] = 1;
    } else if (sr->width != dr->width || sr->height != dr->height) {
        snprintf(msg, sizeof msg, "%s: the two textures differ in extent", name);
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, msg);
        return;
    }
    agx_flist_copy_resource(&l->fl, &cr);
}

VOID APIENTRY agx_list3d_pfnResourceResolveSubresource(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HRESOURCE hDst, UINT dsub, D3D12DDI_HRESOURCE hSrc, UINT ssub, DXGI_FORMAT fmt)
{
    agx_cmdlist *l = L(h);

    if (l)
        resolve_copy(l, list_res(hDst), dsub, 0, 0, list_res(hSrc), ssub, NULL, fmt, "ResolveSubresource");
}

VOID APIENTRY agx_list3d_pfnResourceResolveSubresourceRegion(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HRESOURCE hDst, UINT dsub, UINT dx, UINT dy, D3D12DDI_HRESOURCE hSrc, UINT ssub,
                                                             __in_opt D3D12DDI_RECT *srect, DXGI_FORMAT fmt, D3D12DDI_RESOLVE_MODE mode)
{
    agx_cmdlist *l = L(h);

    (void)mode;                                       /* one sample: every mode gives the sample */
    if (l)
        resolve_copy(l, list_res(hDst), dsub, dx, dy, list_res(hSrc), ssub, srect, fmt, "ResolveSubresourceRegion");
}

/* WriteBufferImmediate: the 32-bit values land at their addresses when the list is executed, after the GPU work recorded before them is complete (every mode: the CPU write is ordered after
 * all of it, which is what MARKER_IN / MARKER_OUT promise and more) */
VOID APIENTRY agx_list3d_pfnWriteBufferImmediate(D3D12DDI_HCOMMANDLIST h, UINT n, CONST D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032 *p, CONST D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_0032 *m)
{
    agx_cmdlist *l = L(h);
    agx_write_imm w;
    UINT i;

    (void)m;
    if (!l || !p)
        return;
    memset(&w, 0, sizeof w);
    for (i = 0; i < n; i++) {
        w.va[w.n] = (uint64_t)p[i].Dst;
        w.value[w.n] = p[i].Value;
        if (++w.n == AGX_WIMM_MAX || i + 1 == n) {
            agx_flist_write_imm(&l->fl, &w);
            memset(&w, 0, sizeof w);
        }
    }
}

/* AtomicCopyBufferUINT / UINT64: a copy of 4 / 8 bytes; on this driver every copy is done by the CPU between GPU work that is complete, so it is atomic against the GPU by construction */
VOID APIENTRY agx_list3d_pfnAtomicCopyBufferRegion(D3D12DDI_HCOMMANDLIST h, D3D12DDIARG_BUFFER_PLACEMENT Dst, D3D12DDIARG_BUFFER_PLACEMENT Src, UINT64 SrcBytes)
{
    agx_list3d_pfnCopyBufferRegion(h, Dst, Src, SrcBytes);
}

/* ---- command signatures + ExecuteIndirect: the arguments are read by the CPU when the list is executed (agxumd_front.c resolve_indirect_*) ---- */
SIZE_T APIENTRY agx_device_pfnCalcPrivateCommandSignatureSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *a)
{
    (void)h; (void)a;
    return sizeof(agx_cmdsig);
}

HRESULT APIENTRY agx_device_pfnCreateCommandSignature(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *a, D3D12DDI_HCOMMANDSIGNATURE o)
{
    agx_cmdsig *s = (agx_cmdsig *)o.pDrvPrivate;
    UINT need;

    (void)h;
    if (!a || !s || !a->pArgumentDescs)
        return E_INVALIDARG;
    memset(s, 0, sizeof *s);
    if (a->NumArgumentDescs != 1 || (a->pArgumentDescs[0].Type != D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW && a->pArgumentDescs[0].Type != D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED &&
                                     a->pArgumentDescs[0].Type != D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH)) {
        agx_log("CreateCommandSignature: %u arguments, the first of type %d: only one DRAW, DRAW_INDEXED or DISPATCH argument is served (what D3D11On12 creates)",
                a->NumArgumentDescs, a->NumArgumentDescs ? (int)a->pArgumentDescs[0].Type : -1);
        return E_NOTIMPL;
    }
    need = a->pArgumentDescs[0].Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW ? 16u : a->pArgumentDescs[0].Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED ? 20u : 12u;
    if (a->ByteStride < need || (a->ByteStride & 3u)) {
        agx_log("CreateCommandSignature: stride %u below the %u bytes of the argument", a->ByteStride, need);
        return E_INVALIDARG;
    }
    s->type = (uint32_t)a->pArgumentDescs[0].Type;
    s->stride = a->ByteStride;
    s->magic = AGX_MAGIC_CMDSIG;
    return S_OK;
}

VOID APIENTRY agx_device_pfnDestroyCommandSignature(D3D12DDI_HDEVICE h, D3D12DDI_HCOMMANDSIGNATURE o)
{
    agx_cmdsig *s = (agx_cmdsig *)o.pDrvPrivate;

    (void)h;
    if (s)
        s->magic = 0;
}

#define AGX_INDIRECT_MAX_DRAWS 64u
#define AGX_INDIRECT_MAX_DISPATCHES 16u

static void bundle_rec_indirect(agx_cmdlist *l, D3D12DDI_HCOMMANDSIGNATURE hs, UINT max, D3D12DDIARG_BUFFER_PLACEMENT args, D3D12DDIARG_BUFFER_PLACEMENT cnt);

VOID APIENTRY agx_list3d_pfnExecuteIndirect(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HCOMMANDSIGNATURE hs, UINT max, D3D12DDIARG_BUFFER_PLACEMENT args, D3D12DDIARG_BUFFER_PLACEMENT cnt)
{
    agx_cmdlist *l = L(h);
    const agx_cmdsig *s = (const agx_cmdsig *)hs.pDrvPrivate;
    agx_resource *ar, *cr;
    uint64_t ava, cva = 0;
    char msg[200];

    if (!l)
        return;
    if (l->bundle) {
        bundle_rec_indirect(l, hs, max, args, cnt);
        return;
    }
    ar = list_res(args.BaseAddress.UMD.hResource);
    cr = list_res(cnt.BaseAddress.UMD.hResource);
    if (!s || s->magic != AGX_MAGIC_CMDSIG || !ar || ar->type != D3D12DDI_RT_BUFFER) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "ExecuteIndirect: unknown command signature or no argument buffer");
        return;
    }
    if (max == 0)
        return;
    if (max > (s->type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH ? AGX_INDIRECT_MAX_DISPATCHES : AGX_INDIRECT_MAX_DRAWS)) {
        snprintf(msg, sizeof msg, "ExecuteIndirect: MaxCommandCount %u (at most %u %s commands per call are recorded)", max,
                 s->type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH ? AGX_INDIRECT_MAX_DISPATCHES : AGX_INDIRECT_MAX_DRAWS, s->type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH ? "dispatch" : "draw");
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_NOTIMPL, msg);
        return;
    }
    ava = ar->gpu_va + args.BaseAddress.UMD.Offset;
    if (args.BaseAddress.UMD.Offset + (UINT64)(max - 1) * s->stride + 12u > ar->size_bytes) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "ExecuteIndirect: the argument records leave the buffer");
        return;
    }
    if (cr) {
        if (cr->type != D3D12DDI_RT_BUFFER || cnt.BaseAddress.UMD.Offset + 4u > cr->size_bytes) {
            agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "ExecuteIndirect: the count word leaves its buffer");
            return;
        }
        cva = cr->gpu_va + cnt.BaseAddress.UMD.Offset;
    }
    if (s->type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH)
        agx_flist_dispatch_indirect(&l->fl, max, ava, s->stride, cva);
    else
        agx_flist_draw_indirect(&l->fl, s->type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, max, ava, s->stride, cva);
}

/* ---- bundles: the DDI calls a bundle may hold (D3D12: state, root arguments, draws, dispatches, ExecuteIndirect) are recorded with copies of their arrays and replayed by ExecuteBundle into
 * the direct list, so the replay is exactly the calls the direct list would have seen; everything else recorded in a bundle sets the bundle's error ---- */
typedef struct agx_bcall {
    uint32_t fn;
    uint32_t u[5];
    int32_t i0;
    uint64_t q0;
    void *p0;                      /* a handle (pipeline, root signature, command signature) */
    void *data;                    /* malloc'ed array copy */
    D3D12DDIARG_BUFFER_PLACEMENT b0, b1;
    float f[4];
} agx_bcall;

void agx_bundle_free(agx_cmdlist *l)
{
    for (uint32_t i = 0; i < l->nbcalls; i++)
        free(l->bcalls[i].data);
    free(l->bcalls);
    l->bcalls = NULL;
    l->nbcalls = l->capbcalls = 0;
}

static agx_bcall *bpush(agx_cmdlist *l, uint32_t fn, const void *data, size_t bytes)
{
    agx_bcall *c;

    if (l->nbcalls == l->capbcalls) {
        uint32_t ncap = l->capbcalls ? l->capbcalls * 2 : 32;
        agx_bcall *n = (agx_bcall *)realloc(l->bcalls, (size_t)ncap * sizeof *n);

        if (!n) {
            agx_set_list_error(l, E_OUTOFMEMORY);
            return NULL;
        }
        l->bcalls = n;
        l->capbcalls = ncap;
    }
    c = &l->bcalls[l->nbcalls];
    memset(c, 0, sizeof *c);
    if (bytes) {
        c->data = malloc(bytes);
        if (!c->data) {
            agx_set_list_error(l, E_OUTOFMEMORY);
            return NULL;
        }
        memcpy(c->data, data, bytes);
    }
    c->fn = fn;
    l->nbcalls++;
    return c;
}

static void bundle_rec_indirect(agx_cmdlist *l, D3D12DDI_HCOMMANDSIGNATURE hs, UINT max, D3D12DDIARG_BUFFER_PLACEMENT args, D3D12DDIARG_BUFFER_PLACEMENT cnt)
{
    agx_bcall *c = bpush(l, BC_INDIRECT, NULL, 0);

    if (c) { c->p0 = hs.pDrvPrivate; c->u[0] = max; c->b0 = args; c->b1 = cnt; }
}

/* the bundle side of the list entries below: returns 1 when the call was recorded into the bundle */
static int brec(agx_cmdlist *l, uint32_t fn, const uint32_t *u, uint32_t nu, int32_t i0, uint64_t q0, void *p0, const void *data, size_t bytes)
{
    agx_bcall *c;

    if (!l || !l->bundle)
        return 0;
    c = bpush(l, fn, data, bytes);
    if (c) {
        for (uint32_t i = 0; i < nu && i < 5; i++)
            c->u[i] = u[i];
        c->i0 = i0; c->q0 = q0; c->p0 = p0;
    }
    return 1;
}

VOID APIENTRY agx_list3d_pfnExecuteBundle(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HCOMMANDLIST hb)
{
    agx_cmdlist *l = L(h), *b = L(hb);

    if (!l)
        return;
    if (!b || !b->bundle || l->bundle) {
        agx_flist_fail(&l->fl, AGX_FRONT_ERR_INVALIDARG, "ExecuteBundle: the list is not a bundle (or the caller is one)");
        return;
    }
    for (uint32_t i = 0; i < b->nbcalls; i++) {
        const agx_bcall *c = &b->bcalls[i];

        switch (c->fn) {
        case BC_DRAW: agx_list3d_pfnDrawInstanced(h, c->u[0], c->u[1], c->u[2], c->u[3]); break;
        case BC_DRAWIDX: agx_list3d_pfnDrawIndexedInstanced(h, c->u[0], c->u[1], c->u[2], c->i0, c->u[3]); break;
        case BC_DISPATCH: agx_list3d_pfnDispatch(h, c->u[0], c->u[1], c->u[2]); break;
        case BC_TOPO: agx_list3d_pfnIaSetTopology(h, (D3D12DDI_PRIMITIVE_TOPOLOGY)c->u[0]); break;
        case BC_PSO: { D3D12DDI_HPIPELINESTATE p; p.pDrvPrivate = c->p0; agx_list3d_pfnSetPipelineState(h, p); break; }
        case BC_GRS: { D3D12DDI_HROOTSIGNATURE r; r.pDrvPrivate = c->p0; agx_list3d_pfnSetGraphicsRootSignature(h, r); break; }
        case BC_CRS: { D3D12DDI_HROOTSIGNATURE r; r.pDrvPrivate = c->p0; agx_list3d_pfnSetComputeRootSignature(h, r); break; }
        case BC_HEAPS: agx_list3d_pfnSetDescriptorHeaps(h, c->u[0], (D3D12DDI_HDESCRIPTORHEAP *)c->data); break;
        case BC_GTABLE: { D3D12DDI_GPU_DESCRIPTOR_HANDLE g; g.ptr = c->q0; agx_list3d_pfnSetGraphicsRootDescriptorTable(h, c->u[0], g); break; }
        case BC_CTABLE: { D3D12DDI_GPU_DESCRIPTOR_HANDLE g; g.ptr = c->q0; agx_list3d_pfnSetComputeRootDescriptorTable(h, c->u[0], g); break; }
        case BC_GCONST: agx_list3d_pfnSetGraphicsRoot32BitConstants(h, c->u[0], c->u[1], c->data, c->u[2]); break;
        case BC_CCONST: agx_list3d_pfnSetComputeRoot32BitConstants(h, c->u[0], c->u[1], c->data, c->u[2]); break;
        case BC_GCBV: agx_list3d_pfnSetGraphicsRootConstantBufferView(h, c->u[0], c->q0); break;
        case BC_GSRV: agx_list3d_pfnSetGraphicsRootShaderResourceView(h, c->u[0], c->q0); break;
        case BC_GUAV: agx_list3d_pfnSetGraphicsRootUnorderedAccessView(h, c->u[0], c->q0); break;
        case BC_CCBV: agx_list3d_pfnSetComputeRootConstantBufferView(h, c->u[0], c->q0); break;
        case BC_CSRV: agx_list3d_pfnSetComputeRootShaderResourceView(h, c->u[0], c->q0); break;
        case BC_CUAV: agx_list3d_pfnSetComputeRootUnorderedAccessView(h, c->u[0], c->q0); break;
        case BC_VB: agx_list3d_pfnIASetVertexBuffers(h, c->u[0], c->u[1], (const D3D12DDI_VERTEX_BUFFER_VIEW *)c->data); break;
        case BC_IB: agx_list3d_pfnIASetIndexBuffer(h, c->data ? (const D3D12DDI_INDEX_BUFFER_VIEW *)c->data : NULL); break;
        case BC_BLEND: agx_list3d_pfnOmSetBlendFactor(h, (const FLOAT *)c->data); break;
        case BC_SREF: agx_list3d_pfnOmSetStencilRef(h, c->u[0]); break;
        case BC_INDIRECT: { D3D12DDI_HCOMMANDSIGNATURE s; s.pDrvPrivate = c->p0; agx_list3d_pfnExecuteIndirect(h, s, c->u[0], c->b0, c->b1); break; }
        default: break;
        }
    }
}
