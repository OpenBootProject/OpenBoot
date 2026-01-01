// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// gb_gate.h - the gpubench scenes (tools/gpubench of a development stream: our own D3D12 benchmark app, shaders in tools/gb/gpubench.hlsl) in the scene gate.  Included by umd_scenes.cpp.
//
// Every scene of gpubench's table (src/common.h) is replayed through agxumd.dll the way src/d3d12bench.cpp records it with the D3D12 runtime: the same root signature (root CBV b0, root constants b1,
// root SRV t4, root UAV u5, root SRV t6, a pixel SRV table t2, a static sampler s3), the same resources, the same command list (timestamp EndQuery before and after, ResolveQueryData into a readback buffer),
// the same state and draws, against the fake kernel.  Nothing is drawn: the gate is about refusals (any pipeline the DLL refuses, any SetError / SetCommandListError, a list that executes without a
// submission, a blob agx_submit_validate refuses).  Besides that every list with GPU work checks its two timestamps: non-zero, increasing, and a plausible time in the clock the KMD calibrates (QPC).
// The compute scenes run with 1/64 of the element counts (the fake kernel allocates real memory); the render scenes keep their size.  Frames: at most 2 (the first is the warm-up the app has too).
#pragma once
#include <math.h>
#include "gb_shaders.h"

namespace gbg {

enum Kind { K_CLEAR, K_DRAW, K_COMPUTE };
enum VData { VD_NONE, VD_HEX, VD_DEPTH, VD_QUAD };
struct GbScene {
    const char *name; Kind kind; int w, h, frames, repeat;
    const char *vs, *ps; VData vdata; int draws, verts, instances; bool depth; int tex; float tint[4]; bool xform; float alu_iters;
    const char *cs1, *cs2; uint32_t n; bool blend;
};
static const float CLEARCOL[4] = { 0.1f, 0.1f, 0.15f, 1.0f };
static const float CLEAR_SCENE[4] = { 0.25f, 0.5f, 0.75f, 1.0f };

// the table of gpubench src/common.h scenes() (name, kind, w, h, frames, repeat, vs, ps, vdata, draws, verts, instances, depth, tex, tint, xform, alu, cs1, cs2, n)
static const std::vector<GbScene> &table()
{
    static const std::vector<GbScene> v = {
        { "gb_clear",          K_CLEAR, 1280, 720, 120, 50, 0, 0, VD_NONE, 0, 0, 0, false, 0, { 1, 1, 1, 1 }, false, 0, 0, 0, 0, false },
        { "gb_clear_4k",       K_CLEAR, 3840, 2160, 60, 20, 0, 0, VD_NONE, 0, 0, 0, false, 0, { 1, 1, 1, 1 }, false, 0, 0, 0, 0, false },
        { "gb_triangle",       K_DRAW, 1280, 720, 120, 1, "vs_tri", "ps_col", VD_NONE, 1, 3, 1, false, 0, { 0.9f, 0.4f, 0.1f, 1 }, false, 0, 0, 0, 0, false },
        { "gb_triangle_4k",    K_DRAW, 3840, 2160, 60, 1, "vs_tri", "ps_col", VD_NONE, 1, 3, 1, false, 0, { 0.9f, 0.4f, 0.1f, 1 }, false, 0, 0, 0, 0, false },
        { "gb_vertex_colors",  K_DRAW, 1280, 720, 120, 1, "vs_vtx", "ps_col", VD_HEX, 1, 18, 1, false, 0, { 1, 1, 1, 1 }, false, 0, 0, 0, 0, false },
        { "gb_cbv_transform",  K_DRAW, 1280, 720, 120, 1, "vs_xf", "ps_col", VD_HEX, 1, 18, 1, false, 0, { 1.0f, 0.9f, 0.8f, 1 }, true, 0, 0, 0, 0, false },
        { "gb_depth",          K_DRAW, 1280, 720, 120, 1, "vs_vtx", "ps_col", VD_DEPTH, 1, 18, 1, true, 0, { 1, 1, 1, 1 }, false, 0, 0, 0, 0, false },
        { "gb_tex_point",      K_DRAW, 1280, 720, 120, 1, "vs_vtx", "ps_tex", VD_QUAD, 1, 6, 1, false, 1, { 1, 1, 1, 1 }, false, 0, 0, 0, 0, false },
        { "gb_tex_linear",     K_DRAW, 1280, 720, 120, 1, "vs_vtx", "ps_tex", VD_QUAD, 1, 6, 1, false, 2, { 1, 1, 1, 1 }, false, 0, 0, 0, 0, false },
        { "gb_many_draws_10k", K_DRAW, 1280, 720, 60, 1, "vs_draw", "ps_col", VD_NONE, 10000, 3, 1, false, 0, { 1, 1, 1, 1 }, false, 0, 0, 0, 0, false },
        { "gb_fillrate_1080p", K_DRAW, 1920, 1080, 60, 1, "vs_fill", "ps_fill", VD_NONE, 1, 3, 16, false, 0, { 1, 1, 1, 1 }, false, 0, 0, 0, 0, true },
        { "gb_fillrate_4k",    K_DRAW, 3840, 2160, 30, 1, "vs_fill", "ps_fill", VD_NONE, 1, 3, 8, false, 0, { 1, 1, 1, 1 }, false, 0, 0, 0, 0, true },
        { "gb_alu_1080p",      K_DRAW, 1920, 1080, 30, 1, "vs_fill", "ps_alu", VD_NONE, 1, 3, 1, false, 0, { 1, 1, 1, 1 }, false, 128, 0, 0, 0, false },
        { "gb_compute_saxpy",  K_COMPUTE, 0, 0, 30, 10, 0, 0, VD_NONE, 0, 0, 0, false, 0, { 1, 1, 1, 1 }, false, 0, "cs_saxpy", 0, 4u << 20, false },
        { "gb_compute_reduce", K_COMPUTE, 0, 0, 30, 10, 0, 0, VD_NONE, 0, 0, 0, false, 0, { 1, 1, 1, 1 }, false, 0, "cs_reduce1", "cs_reduce2", 8u << 20, false },
        { "gb_compute_copy",   K_COMPUTE, 0, 0, 30, 10, 0, 0, VD_NONE, 0, 0, 0, false, 0, { 1, 1, 1, 1 }, false, 0, "cs_copy", 0, 2u << 20, false },
    };
    return v;
}

struct Globals { float tint[4]; float xf[16]; float params[4]; };
struct Vtx { float pos[4]; float col[4]; };

static Globals make_globals(const GbScene &s, uint32_t n)
{
    Globals g; memset(&g, 0, sizeof g);
    memcpy(g.tint, s.tint, sizeof g.tint);
    const float id[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    memcpy(g.xf, id, sizeof id);
    if (s.xform) { g.xf[0] = 0.8660254f; g.xf[1] = -0.5f; g.xf[4] = 0.5f; g.xf[5] = 0.8660254f; }
    g.params[0] = s.kind == K_COMPUTE ? (float)n : s.alu_iters;
    g.params[1] = 2.0f;
    if (s.kind == K_COMPUTE && s.cs2) g.params[1] = (float)(n / 1024);
    return g;
}

static std::vector<Vtx> make_vertices(VData d)
{
    std::vector<Vtx> v;
    auto push = [&](float x, float y, float z, float r, float g, float b, float a) { Vtx t = { { x, y, z, 1 }, { r, g, b, a } }; v.push_back(t); };
    if (d == VD_HEX) {
        const float cols[6][3] = { { 1, 0, 0 }, { 1, 1, 0 }, { 0, 1, 0 }, { 0, 1, 1 }, { 0, 0, 1 }, { 1, 0, 1 } };
        for (int i = 0; i < 6; i++) {
            int j = (i + 1) % 6;
            float a0 = i * 3.14159265f / 3, a1 = j * 3.14159265f / 3;
            push(0, 0, 0.5f, 1, 1, 1, 1);
            push(0.7f * 0.5625f * cosf(a0), 0.7f * sinf(a0), 0.5f, cols[i][0], cols[i][1], cols[i][2], 1);
            push(0.7f * 0.5625f * cosf(a1), 0.7f * sinf(a1), 0.5f, cols[j][0], cols[j][1], cols[j][2], 1);
        }
    } else if (d == VD_DEPTH) {
        auto quad = [&](float x0, float y0, float x1, float y1, float zl0, float zl1, float r, float g, float b) {
            push(x0, y0, zl0, r, g, b, 1); push(x1, y0, zl1, r, g, b, 1); push(x1, y1, zl1, r, g, b, 1);
            push(x0, y0, zl0, r, g, b, 1); push(x1, y1, zl1, r, g, b, 1); push(x0, y1, zl0, r, g, b, 1);
        };
        quad(-0.8f, -0.6f, 0.8f, 0.6f, 0.2f, 0.9f, 0.2f, 0.9f, 0.3f);
        quad(-0.6f, -0.8f, 0.4f, 0.4f, 0.7f, 0.7f, 0.9f, 0.2f, 0.2f);
        quad(-0.2f, -0.4f, 0.7f, 0.8f, 0.5f, 0.5f, 0.2f, 0.3f, 0.9f);
    } else if (d == VD_QUAD) {
        float x = 0.8f, y = 0.8f;
        auto pv = [&](float px, float py, float u, float w) { push(px, py, 0.5f, u, w, 0, 1); };
        pv(-x, y, 0, 0); pv(x, y, 1, 0); pv(x, -y, 1, 1);
        pv(-x, y, 0, 0); pv(x, -y, 1, 1); pv(-x, -y, 0, 1);
    }
    return v;
}

static const unsigned char *gb_dxil(const char *entry, size_t *len)
{
#define E(n) if (!strcmp(entry, #n)) { *len = sizeof g_gb_##n; return g_gb_##n; }
    E(vs_tri) E(vs_vtx) E(vs_xf) E(vs_draw) E(vs_fill) E(ps_col) E(ps_tex) E(ps_fill) E(ps_alu) E(cs_saxpy) E(cs_reduce1) E(cs_reduce2) E(cs_copy)
#undef E
    *len = 0;
    return nullptr;
}

// the root signature of d3d12bench.cpp mkroot(): b0 CBV, b1 4 root constants, t4 root SRV, u5 root UAV, t6 root SRV, a pixel table with t2, a static sampler s3 (pixel)
static D3D12DDI_HROOTSIGNATURE gb_rootsig(int tex)
{
    D3D12DDI_ROOT_PARAMETER_0013 p[6] = {};
    D3D12DDI_DESCRIPTOR_RANGE_0013 rg = {};
    D3D12DDI_STATIC_SAMPLER ss = {};
    D3D12DDI_ROOT_SIGNATURE_0013 rsd = {};
    D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 rsa = {};
    D3D12DDI_HROOTSIGNATURE h;
    p[0].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_CBV; p[0].Descriptor.ShaderRegister = 0;
    p[1].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; p[1].Constants.ShaderRegister = 1; p[1].Constants.Num32BitValues = 4;
    p[2].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_SRV; p[2].Descriptor.ShaderRegister = 4;
    p[3].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_UAV; p[3].Descriptor.ShaderRegister = 5;
    p[4].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_SRV; p[4].Descriptor.ShaderRegister = 6;
    rg.RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV; rg.NumDescriptors = 1; rg.BaseShaderRegister = 2; rg.OffsetInDescriptorsFromTableStart = (UINT)D3D12DDI_DESCRIPTOR_RANGE_OFFSET_APPEND;
    p[5].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[5].DescriptorTable.NumDescriptorRanges = 1; p[5].DescriptorTable.pDescriptorRanges = &rg;
    for (auto &x : p) x.ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_ALL;
    p[5].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_PIXEL;
    ss.Filter = tex == 2 ? D3D12DDI_FILTER_MIN_MAG_MIP_LINEAR : D3D12DDI_FILTER_MIN_MAG_MIP_POINT;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12DDI_TEXTURE_ADDRESS_MODE_CLAMP; ss.MaxAnisotropy = 1; ss.ComparisonFunc = D3D12DDI_COMPARISON_FUNC_NEVER; ss.MaxLOD = 3.402823466e+38f;
    ss.ShaderRegister = 3; ss.ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_PIXEL;
    rsd.NumParameters = 6; rsd.pRootParameters = p; rsd.NumStaticSamplers = 1; rsd.pStaticSamplers = &ss; rsd.Flags = D3D12DDI_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    rsa.Version = D3D12DDI_ROOT_SIGNATURE_VERSION_1_1; rsa.pRootSignature_1_1 = &rsd;
    h.pDrvPrivate = priv(dt->pfnCalcPrivateRootSignatureSize(hdev, &rsa));
    if (dt->pfnCreateRootSignature(hdev, &rsa, h) != S_OK) g_why += "CreateRootSignature refused; ";
    return h;
}

// the two timestamps the list recorded (EndQuery 0 at its start, EndQuery 1 at its end) are in the readback buffer: non-zero, increasing, and a time of the QPC clock the KMD calibrates
static bool check_stamps(const Res &qrb, bool work)
{
    const uint64_t *ts = (const uint64_t *)qrb.cpu;
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    char b[160];
    if (!ts[0] || !ts[1] || ts[1] < ts[0] || (work && ts[1] <= ts[0]) || ts[1] - ts[0] > 30ull * (UINT64)fq.QuadPart) {
        snprintf(b, sizeof b, "timestamps %llu / %llu (QPC frequency %lld); ", (unsigned long long)ts[0], (unsigned long long)ts[1], (long long)fq.QuadPart);
        g_why += b;
        return false;
    }
    return true;
}

// teardown: release every object of the scene at its end, the way gpubench's run_scene does when its ComPtrs go out of scope (gb_seq: all scenes in ONE device, INTEGRATION.md 100)
static bool run(const GbScene &s, bool teardown = false)
{
    const bool comp = s.kind == K_COMPUTE;
    const uint32_t n = comp ? s.n >> 6 : 0;                     // compute: 1/64 of the elements
    const int frames = 2;
    Res rt = {}, zb = {}, rb = {}, vb = {}, vbup = {}, cb = {}, tex = {}, texup = {}, in0 = {}, in0up = {}, in1 = {}, in1up = {}, outb = {}, outup = {}, qrb = {};
    Heap rtvh = {}, dsvh = {}, srvh = {};
    D3D12DDI_HPIPELINESTATE pso1 = {}, pso2 = {};
    D3D12DDI_HSHADER hsh[4] = {};
    D3D12DDI_HBLENDSTATE hbs = {}; D3D12DDI_HRASTERIZERSTATE hrs = {}; D3D12DDI_HDEPTHSTENCILSTATE hds = {};
    D3D12DDI_HCOMMANDQUEUE hq = {}; D3D12DDI_HCOMMANDLIST cl = {};
    const bool draw = s.kind == K_DRAW, clear = s.kind == K_CLEAR;
    UINT64 outBytes = 0;
    size_t vbytes = 0;
    D3D12DDI_CLEAR_VALUES cv = {};

    D3D12DDI_HROOTSIGNATURE rsig = gb_rootsig(s.tex);
    {   // the constants block (an upload heap in the app)
        Globals g = make_globals(s, n);
        if (!make_buf(256, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, cb)) return false;
        memcpy(cb.cpu, &g, sizeof g);
    }
    // timestamp heap + readback
    D3D12DDIARG_CREATE_QUERY_HEAP_0001 qa = {};
    D3D12DDI_HQUERYHEAP hqh;
    qa.Type = D3D12DDI_QUERY_HEAP_TYPE_TIMESTAMP; qa.Count = 2;
    hqh.pDrvPrivate = priv(dt->pfnCalcPrivateQueryHeapSize(hdev, &qa));
    if (dt->pfnCreateQueryHeap(hdev, &qa, hqh) != S_OK) { g_why += "CreateQueryHeap refused; "; return false; }
    if (!make_buf(16, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK, qrb)) return false;

    if (!comp) {
        memcpy(cv.Color, clear ? CLEAR_SCENE : CLEARCOL, sizeof cv.Color);
        if (!make_tex((UINT)s.w, (UINT)s.h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET, rt, &cv)) return false;
        rtvh = make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
        {
            D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 a = {};
            a.hDrvResource = rt.hr; a.Format = DXGI_FORMAT_R8G8B8A8_UNORM; a.ResourceDimension = D3D12DDI_RD_TEXTURE2D; a.Tex2D.ArraySize = 1;
            dt->pfnCreateRenderTargetView(hdev, &a, rtvh.cpu);
        }
        if (s.depth) {
            D3D12DDI_CLEAR_VALUES zc = {};
            zc.DepthStencil.Depth = 1.0f;
            if (!make_tex((UINT)s.w, (UINT)s.h, DXGI_FORMAT_D32_FLOAT, D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL, zb, &zc)) return false;
            dsvh = make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE_DSV, 1, false);
            D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW a = {};
            a.hDrvResource = zb.hr; a.Format = DXGI_FORMAT_D32_FLOAT; a.ResourceDimension = D3D12DDI_RD_TEXTURE2D; a.Tex2D.ArraySize = 1;
            dt->pfnCreateDepthStencilView(hdev, &a, dsvh.cpu);
        }
    }
    const UINT rbpitch = (UINT)((s.w * 4 + 255) & ~255);
    if (!comp && !make_buf((UINT64)rbpitch * s.h, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK, rb)) return false;

    if (draw) {
        std::vector<Vtx> v = make_vertices(s.vdata);
        vbytes = v.size() * sizeof(Vtx);
        if (vbytes) {       // a default-heap buffer filled by a copy from an upload buffer (mkdata of the app)
            if (!make_buf(vbytes, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, vbup) || !make_buf(vbytes, D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE, vb)) return false;
            memcpy(vbup.cpu, v.data(), vbytes);
        }
        if (s.tex) {        // 64x64 RGBA8 checker + gradient, rows at a 256-byte pitch
            const UINT tw = 64, th = 64;
            if (!make_tex(tw, th, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12DDI_RESOURCE_FLAG_0003_NONE, tex) || !make_buf((UINT64)256 * th, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, texup)) return false;
            for (UINT y = 0; y < th; y++) for (UINT x = 0; x < tw; x++) {
                uint32_t r, g, b;
                if (((x / 8) + (y / 8)) & 1) { r = g = b = 255; } else { r = x * 4; g = y * 4; b = 128; }
                ((uint32_t *)((uint8_t *)texup.cpu + 256 * y))[x] = r | (g << 8) | (b << 16) | (255u << 24);
            }
            srvh = make_heap(D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
            D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 a = {};
            a.hDrvResource = tex.hr; a.Format = DXGI_FORMAT_R8G8B8A8_UNORM; a.ResourceDimension = D3D12DDI_RD_TEXTURE2D; a.Shader4ComponentMapping = 0x1688; a.Tex2D.MipLevels = 1; a.Tex2D.ArraySize = 1;
            dt->pfnCreateShaderResourceView(hdev, &a, srvh.cpu);
        }
        size_t lv, lp;
        const unsigned char *vsb = gb_dxil(s.vs, &lv), *psb = gb_dxil(s.ps, &lp);
        D3D12DDI_HSHADER hvs = make_shader(vsb, lv, 0, rsig), hps = make_shader(psb, lp, 1, rsig);
        hsh[0] = hvs; hsh[1] = hps;
        D3D12DDI_BLEND_DESC_0010 bdesc = {};
        bdesc.RenderTarget[0].RenderTargetWriteMask = 15; bdesc.RenderTarget[0].LogicOp = D3D12DDI_LOGIC_OP_NOOP;
        bdesc.RenderTarget[0].SrcBlend = bdesc.RenderTarget[0].SrcBlendAlpha = D3D12DDI_BLEND_ONE; bdesc.RenderTarget[0].DestBlend = bdesc.RenderTarget[0].DestBlendAlpha = D3D12DDI_BLEND_ZERO;
        bdesc.RenderTarget[0].BlendOp = bdesc.RenderTarget[0].BlendOpAlpha = D3D12DDI_BLEND_OP_ADD;
        if (s.blend) { bdesc.RenderTarget[0].BlendEnable = TRUE; bdesc.RenderTarget[0].DestBlend = bdesc.RenderTarget[0].DestBlendAlpha = D3D12DDI_BLEND_ONE; }
        for (int i = 1; i < 8; i++) bdesc.RenderTarget[i] = bdesc.RenderTarget[0];
        hbs.pDrvPrivate = priv(dt->pfnCalcPrivateBlendStateSize(hdev, &bdesc));
        dt->pfnCreateBlendState(hdev, &bdesc, hbs);
        D3D12DDI_RASTERIZER_DESC_0010 rsd = {};
        rsd.FillMode = D3D12DDI_FILL_MODE_SOLID; rsd.CullMode = D3D12DDI_CULL_MODE_NONE; rsd.DepthClipEnable = TRUE;
        hrs.pDrvPrivate = priv(dt->pfnCalcPrivateRasterizerStateSize(hdev, &rsd)); dt->pfnCreateRasterizerState(hdev, &rsd, hrs);
        D3D12DDI_DEPTH_STENCIL_DESC_0025 dsd = {};
        dsd.DepthEnable = s.depth ? TRUE : FALSE; dsd.DepthWriteMask = D3D12DDI_DEPTH_WRITE_MASK_ALL; dsd.DepthFunc = D3D12DDI_COMPARISON_FUNC_LESS;
        hds.pDrvPrivate = priv(dt->pfnCalcPrivateDepthStencilStateSize(hdev, &dsd)); dt->pfnCreateDepthStencilState(hdev, &dsd, hds);
        D3D12DDIARG_CREATE_PIPELINE_STATE_0033 pa = {};
        D3D12DDI_HRTPIPELINESTATE hrtp = { (void *)0x77 };
        pa.hVertexShader = hvs; pa.hPixelShader = hps; pa.hRootSignature = rsig; pa.hBlendState = hbs; pa.hRasterizerState = hrs; pa.hDepthStencilState = hds;
        pa.SampleMask = 0xffffffffu; pa.PrimitiveTopologyType = D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; pa.NumRenderTargets = 1; pa.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; pa.SampleDesc.Count = 1;
        if (s.depth) pa.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        pso1.pDrvPrivate = priv(dt->pfnCalcPrivatePipelineStateSize(hdev, &pa));
        if (dt->pfnCreatePipelineState(hdev, &pa, pso1, hrtp) != S_OK) { g_why += "CreateGraphicsPipelineState refused; "; return false; }
    } else if (comp) {
        const std::string c1 = s.cs1;
        size_t l1, l2;
        const unsigned char *b1 = gb_dxil(s.cs1, &l1);
        if (!cs_pipeline(b1, l1, rsig, pso1)) return false;
        if (s.cs2) { const unsigned char *b2 = gb_dxil(s.cs2, &l2); if (!cs_pipeline(b2, l2, rsig, pso2)) return false; }
        const UINT64 in0b = c1 == "cs_copy" ? (UINT64)n * 16 : (UINT64)n * 4;
        outBytes = c1 == "cs_saxpy" ? (UINT64)n * 4 : c1 == "cs_reduce1" ? ((UINT64)n / 1024 + 1) * 4 : (UINT64)n * 16;
        if (!make_buf(in0b, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, in0up) || !make_buf(in0b, D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE, in0)) return false;
        for (UINT64 i = 0; i < in0b / 4; i++) ((uint32_t *)in0up.cpu)[i] = c1 == "cs_saxpy" ? 0x40400000u : (uint32_t)(i * 7u + 3u);
        if (c1 == "cs_saxpy" && (!make_buf(in0b, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, in1up) || !make_buf(in0b, D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE, in1))) return false;
        if (in1up.cpu) memset(in1up.cpu, 0, (size_t)in0b);
        if (!make_buf(outBytes, D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE, outb) || !make_buf(outBytes, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, outup) || !make_buf(outBytes, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK, rb)) return false;
        memset(outup.cpu, 0, (size_t)outBytes);
    }

    if (!queue_and_list(hq, cl)) return false;
    if (comp || vbytes || s.tex) {          // the app's setup lists: uploads by copy
        D3D12DDIARG_RESETCOMMANDLIST_0040 ra = {};
        l3->pfnResetCommandList(cl, &ra);
        if (comp) {
            copy_buf(cl, in0, in0up, in0up.size); transition(cl, in0.hr, D3D12DDI_RESOURCE_STATE_COPY_DEST, D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (in1.hr.pDrvPrivate) { copy_buf(cl, in1, in1up, in1up.size); transition(cl, in1.hr, D3D12DDI_RESOURCE_STATE_COPY_DEST, D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); }
            copy_buf(cl, outb, outup, outBytes); transition(cl, outb.hr, D3D12DDI_RESOURCE_STATE_COPY_DEST, D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        if (vbytes) { copy_buf(cl, vb, vbup, vbytes); transition(cl, vb.hr, D3D12DDI_RESOURCE_STATE_COPY_DEST, D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); }
        if (s.tex) {
            D3D12DDIARG_BUFFER_PLACEMENT dp = {}, sp = {};
            D3D12DDIARG_PLACED_RESOURCE dpr = {}, spr = {};
            D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT fp = {};
            dp.BaseAddress.UMD.hResource = tex.hr; sp.BaseAddress.UMD.hResource = texup.hr;
            dpr.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE;
            fp.Format = DXGI_FORMAT_R8G8B8A8_UNORM; fp.PhysicalWidth = 64; fp.PhysicalHeight = 64; fp.PhysicalDepth = 1; fp.Pitch = 256; fp.SlicePitch = 256 * 64;
            spr.Layout = D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED; spr.pLayout = &fp;
            l3->pfnCopyTextureRegion(cl, &dp, dpr, 0, 0, 0, &sp, spr, NULL);
            transition(cl, tex.hr, D3D12DDI_RESOURCE_STATE_COPY_DEST, D3D12DDI_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        l3->pfnCloseCommandList(cl);
        if (!execute(hq, cl, 0)) return false;
    }

    const int reps = comp ? 3 : s.repeat;
    for (int f = 0; f < frames; f++) {
        D3D12DDIARG_RESETCOMMANDLIST_0040 ra = {};
        D3D12DDI_VIEWPORT vp = { 0.0f, 0.0f, (float)s.w, (float)s.h, 0.0f, 1.0f };
        D3D12DDI_RECT sc = { 0, 0, s.w, s.h };
        int want = 1;
        l3->pfnResetCommandList(cl, &ra);
        l3->pfnEndQuery(cl, hqh, D3D12DDI_QUERY_TYPE_TIMESTAMP, 0);
        if (clear) {
            for (int k = 0; k < reps; k++) {
                float c[4] = { CLEAR_SCENE[0] * 0.5f, CLEAR_SCENE[1] * 0.5f, CLEAR_SCENE[2] * 0.5f, 1.0f };
                l3->pfnClearRenderTargetView(cl, rtvh.cpu, k == reps - 1 ? CLEAR_SCENE : c, 0, NULL);
            }
        } else if (draw) {
            l3->pfnSetGraphicsRootSignature(cl, rsig);
            l3->pfnSetPipelineState(cl, pso1);
            if (s.tex) { l3->pfnSetDescriptorHeaps(cl, 1, &srvh.h); l3->pfnSetGraphicsRootDescriptorTable(cl, 5, srvh.gpu); }
            l3->pfnSetGraphicsRootConstantBufferView(cl, 0, cb.va);
            if (vbytes) l3->pfnSetGraphicsRootShaderResourceView(cl, 2, vb.va);
            l3->pfnRsSetViewports(cl, 1, &vp);
            l3->pfnRsSetScissorRects(cl, 1, &sc);
            l3->pfnOMSetRenderTargets(cl, 1, &rtvh.cpu, FALSE, s.depth ? &dsvh.cpu : NULL);
            if (s.depth) l3->pfnClearDepthStencilView(cl, dsvh.cpu, D3D10_DDI_CLEAR_DEPTH, 1.0f, 0, 0, NULL);
            l3->pfnClearRenderTargetView(cl, rtvh.cpu, CLEARCOL, 0, NULL);
            l3->pfnIaSetTopology(cl, (D3D12DDI_PRIMITIVE_TOPOLOGY)4);      // TRIANGLELIST
            for (int i = 0; i < s.draws; i++) {
                if (s.draws > 1) l3->pfnSetGraphicsRoot32BitConstant(cl, 1, (UINT)i, 0);
                l3->pfnDrawInstanced(cl, (UINT)s.verts, (UINT)s.instances, 0, 0);
            }
        } else {
            l3->pfnSetComputeRootSignature(cl, rsig);
            l3->pfnSetComputeRootConstantBufferView(cl, 0, cb.va);
            l3->pfnSetComputeRootShaderResourceView(cl, 2, in0.va);
            if (in1.hr.pDrvPrivate) l3->pfnSetComputeRootShaderResourceView(cl, 4, in1.va);
            l3->pfnSetComputeRootUnorderedAccessView(cl, 3, outb.va);
            want = 0;
            for (int k = 0; k < reps; k++) {
                D3D12DDIARG_RESOURCE_BARRIER_0022 br = {};
                br.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_UAV; br.UAV.hResource = outb.hr;
                l3->pfnSetPipelineState(cl, pso1);
                if (s.cs2) {
                    l3->pfnDispatch(cl, n / 1024, 1, 1); l3->pfnResourceBarrier(cl, 1, &br);
                    l3->pfnSetPipelineState(cl, pso2);
                    l3->pfnDispatch(cl, 1, 1, 1); want += 2;
                } else { l3->pfnDispatch(cl, (n + 255) / 256, 1, 1); want += 1; }
                l3->pfnResourceBarrier(cl, 1, &br);
            }
        }
        l3->pfnEndQuery(cl, hqh, D3D12DDI_QUERY_TYPE_TIMESTAMP, 1);
        l3->pfnResolveQueryData(cl, hqh, D3D12DDI_QUERY_TYPE_TIMESTAMP, 0, 2, qrb.hr, 0);
        l3->pfnCloseCommandList(cl);
        if (!execute(hq, cl, want)) return false;
        if (!check_stamps(qrb, true)) return false;
    }
    // the readback of the final state (the app's last list)
    {
        D3D12DDIARG_RESETCOMMANDLIST_0040 ra = {};
        D3D12DDIARG_BUFFER_PLACEMENT dp = {}, sp = {};
        D3D12DDIARG_PLACED_RESOURCE dpr = {}, spr = {};
        D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT fp = {};
        l3->pfnResetCommandList(cl, &ra);
        if (comp) {
            transition(cl, outb.hr, D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS, D3D12DDI_RESOURCE_STATE_COPY_SOURCE);
            copy_buf(cl, rb, outb, outBytes);
        } else {
            transition(cl, rt.hr, D3D12DDI_RESOURCE_STATE_RENDER_TARGET, D3D12DDI_RESOURCE_STATE_COPY_SOURCE);
            dp.BaseAddress.UMD.hResource = rb.hr; sp.BaseAddress.UMD.hResource = rt.hr;
            fp.Format = DXGI_FORMAT_R8G8B8A8_UNORM; fp.PhysicalWidth = (UINT)s.w; fp.PhysicalHeight = (UINT)s.h; fp.PhysicalDepth = 1; fp.Pitch = rbpitch; fp.SlicePitch = rbpitch * (UINT)s.h;
            dpr.Layout = D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED; dpr.pLayout = &fp;
            spr.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE;
            l3->pfnCopyTextureRegion(cl, &dp, dpr, 0, 0, 0, &sp, spr, NULL);
        }
        l3->pfnCloseCommandList(cl);
        // copies run in the list itself (no pass or dispatch): the call needs no submission
        q3->pfnExecuteCommandLists(hq, 1, &cl);
    }
    if (teardown) {
        if (pso1.pDrvPrivate) dt->pfnDestroyPipelineState(hdev, pso1);
        if (pso2.pDrvPrivate) dt->pfnDestroyPipelineState(hdev, pso2);
        for (auto &h : hsh) if (h.pDrvPrivate) dt->pfnDestroyShader(hdev, h);
        if (hbs.pDrvPrivate) dt->pfnDestroyBlendState(hdev, hbs);
        if (hrs.pDrvPrivate) dt->pfnDestroyRasterizerState(hdev, hrs);
        if (hds.pDrvPrivate) dt->pfnDestroyDepthStencilState(hdev, hds);
        dt->pfnDestroyCommandList(hdev, cl);
        dt->pfnDestroyCommandQueue(hdev, hq);
        for (Heap *h : { &rtvh, &dsvh, &srvh }) if (h->h.pDrvPrivate) dt->pfnDestroyDescriptorHeap(hdev, h->h);
        for (Res *r : { &rt, &zb, &rb, &vb, &vbup, &cb, &tex, &texup, &in0, &in0up, &in1, &in1up, &outb, &outup, &qrb })
            if (r->hh.pDrvPrivate) dt->pfnDestroyHeapAndResource(hdev, r->hh, r->hr);
        dt->pfnDestroyQueryHeap(hdev, hqh);
        dt->pfnDestroyRootSignature(hdev, rsig);
    }
    return true;
}

}   // namespace gbg
