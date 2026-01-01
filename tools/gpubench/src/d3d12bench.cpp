// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// gpubench D3D12 host: plain D3D12, no engine. Shaders are prebuilt DXIL (shaders/gpubench.hlsl).
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <chrono>
#include <stdexcept>
#include <map>
#include <functional>
#include "common.h"

using Microsoft::WRL::ComPtr;
using namespace gb;

#define HR(x) do { HRESULT _hr = (x); if (FAILED(_hr)) { char _b[160]; snprintf(_b, sizeof _b, "%s failed 0x%08lx (line %d)", #x, (unsigned long)_hr, __LINE__); throw std::runtime_error(_b); } } while (0)

static double now_ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

struct Dev {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12Fence> fence;
    UINT64 fv = 0;
    HANDLE ev = 0;
    UINT64 tsFreq = 0;
    std::string name;

    void wait() {
        HR(q->Signal(fence.Get(), ++fv));
        if (fence->GetCompletedValue() < fv) { HR(fence->SetEventOnCompletion(fv, ev)); WaitForSingleObject(ev, INFINITE); }
    }
    void begin() { HR(alloc->Reset()); HR(cl->Reset(alloc.Get(), nullptr)); }
    void submit() { HR(cl->Close()); ID3D12CommandList* l[] = {cl.Get()}; q->ExecuteCommandLists(1, l); }
    void submit_wait() { submit(); wait(); }
};

static std::string narrow(const wchar_t* w) {
    char b[256]; WideCharToMultiByte(CP_UTF8, 0, w, -1, b, sizeof b, nullptr, nullptr); return b;
}

static void make_device(Dev& d, const std::string& which) {
    ComPtr<IDXGIFactory4> fac;
    HR(CreateDXGIFactory1(IID_PPV_ARGS(&fac)));
    ComPtr<IDXGIAdapter1> ad;
    if (which == "warp") {
        HR(fac->EnumWarpAdapter(IID_PPV_ARGS(&ad)));
    } else {
        int want = which == "hw" ? -1 : atoi(which.c_str());
        for (UINT i = 0;; i++) {
            ComPtr<IDXGIAdapter1> a;
            if (fac->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 ds; a->GetDesc1(&ds);
            if (want < 0 ? !(ds.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) : (int)i == want) { ad = a; break; }
        }
        if (!ad) throw std::runtime_error("no matching adapter");
    }
    DXGI_ADAPTER_DESC1 ds; ad->GetDesc1(&ds);
    d.name = narrow(ds.Description);
    HR(D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d.dev)));
    D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    HR(d.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&d.q)));
    HR(d.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&d.alloc)));
    HR(d.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, d.alloc.Get(), nullptr, IID_PPV_ARGS(&d.cl)));
    HR(d.cl->Close());
    HR(d.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&d.fence)));
    d.ev = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    HR(d.q->GetTimestampFrequency(&d.tsFreq));
}

static ComPtr<ID3D12Resource> mkbuf(Dev& d, UINT64 size, D3D12_HEAP_TYPE ht, D3D12_RESOURCE_STATES st,
                                    D3D12_RESOURCE_FLAGS fl = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = ht;
    D3D12_RESOURCE_DESC rd = {}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = size; rd.Height = 1;
    rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; rd.Flags = fl;
    ComPtr<ID3D12Resource> r;
    HR(d.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)));
    return r;
}

static D3D12_RESOURCE_BARRIER trans(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x = {}; x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.pResource = r; x.Transition.StateBefore = a; x.Transition.StateAfter = b;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; return x;
}
static D3D12_RESOURCE_BARRIER uavb(ID3D12Resource* r) {
    D3D12_RESOURCE_BARRIER x = {}; x.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; x.UAV.pResource = r; return x;
}

// Default-heap buffer filled from CPU memory. Final state = `final`.
static ComPtr<ID3D12Resource> mkdata(Dev& d, const void* data, size_t size, D3D12_RESOURCE_STATES fin,
                                     D3D12_RESOURCE_FLAGS fl = D3D12_RESOURCE_FLAG_NONE) {
    auto up = mkbuf(d, size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    void* p; D3D12_RANGE rr = {0, 0}; HR(up->Map(0, &rr, &p)); memcpy(p, data, size); up->Unmap(0, nullptr);
    auto def = mkbuf(d, size, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, fl);
    d.begin();
    d.cl->CopyBufferRegion(def.Get(), 0, up.Get(), 0, size);
    auto b = trans(def.Get(), D3D12_RESOURCE_STATE_COPY_DEST, fin);
    d.cl->ResourceBarrier(1, &b);
    d.submit_wait();
    return def;
}

static std::vector<uint8_t> loadfile(const std::string& p) {
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) throw std::runtime_error("cannot open " + p);
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> v(n); if (fread(v.data(), 1, n, f) != (size_t)n) { fclose(f); throw std::runtime_error("short read " + p); }
    fclose(f); return v;
}

static std::string g_shaders;
static std::vector<uint8_t> shader(const char* entry) { return loadfile(g_shaders + "\\" + entry + ".dxil"); }

static ComPtr<ID3D12RootSignature> mkroot(Dev& d, int tex) {
    D3D12_ROOT_PARAMETER p[6] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p[0].Descriptor.ShaderRegister = 0;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; p[1].Constants.ShaderRegister = 1; p[1].Constants.Num32BitValues = 4;
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; p[2].Descriptor.ShaderRegister = 4;
    p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; p[3].Descriptor.ShaderRegister = 5;
    p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; p[4].Descriptor.ShaderRegister = 6;
    D3D12_DESCRIPTOR_RANGE rg = {}; rg.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rg.NumDescriptors = 1; rg.BaseShaderRegister = 2;
    rg.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    p[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[5].DescriptorTable.NumDescriptorRanges = 1; p[5].DescriptorTable.pDescriptorRanges = &rg;
    for (auto& x : p) x.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    p[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC ss = {};
    ss.Filter = tex == 2 ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER; ss.MaxLOD = D3D12_FLOAT32_MAX; ss.ShaderRegister = 3;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rs = {}; rs.NumParameters = 6; rs.pParameters = p; rs.NumStaticSamplers = 1; rs.pStaticSamplers = &ss;
    ComPtr<ID3DBlob> blob, err;
    HRESULT hr = D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &err);
    if (FAILED(hr)) throw std::runtime_error(err ? (char*)err->GetBufferPointer() : "root sig serialize");
    ComPtr<ID3D12RootSignature> r;
    HR(d.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&r)));
    return r;
}

static Result run_scene(Dev& d, const Scene& s, const Opts& o) {
    Result r; r.name = s.name; r.api = "d3d12"; r.device = d.name; r.w = s.w; r.h = s.h;
    r.unit = s.unit; r.work = s.work;
    int frames = o.frames ? o.frames : s.frames;
    r.frames = frames;

    auto root = mkroot(d, s.tex);
    Globals g = make_globals(s);
    auto cbuf = mkbuf(d, 256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    { void* p; D3D12_RANGE rr = {0, 0}; HR(cbuf->Map(0, &rr, &p)); memcpy(p, &g, sizeof g); cbuf->Unmap(0, nullptr); }

    // timestamps
    D3D12_QUERY_HEAP_DESC qd = {}; qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; qd.Count = 2;
    ComPtr<ID3D12QueryHeap> qh; HR(d.dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&qh)));
    auto qrb = mkbuf(d, 16, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

    std::vector<double> gpu, cpu, wall;
    ComPtr<ID3D12Resource> rt, ds, vbuf, texr, rdb, in0, in1, outb;
    ComPtr<ID3D12DescriptorHeap> rtvh, dsvh, srvh;
    ComPtr<ID3D12PipelineState> pso1, pso2;
    std::function<void()> record;
    size_t outBytes = 0;
    const uint32_t n = s.n;

    D3D12_HEAP_PROPERTIES defhp = {}; defhp.Type = D3D12_HEAP_TYPE_DEFAULT;

    if (s.kind != K_COMPUTE) {
        D3D12_RESOURCE_DESC td = {}; td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = s.w; td.Height = s.h;
        td.DepthOrArraySize = 1; td.MipLevels = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE cv = {}; cv.Format = td.Format;
        const float* cc = s.kind == K_CLEAR ? CLEAR_SCENE : CLEARCOL; memcpy(cv.Color, cc, 16);
        HR(d.dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, IID_PPV_ARGS(&rt)));
        D3D12_DESCRIPTOR_HEAP_DESC hd = {}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
        HR(d.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvh)));
        d.dev->CreateRenderTargetView(rt.Get(), nullptr, rtvh->GetCPUDescriptorHandleForHeapStart());
        if (s.depth) {
            D3D12_RESOURCE_DESC dd = td; dd.Format = DXGI_FORMAT_D32_FLOAT; dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            D3D12_CLEAR_VALUE dc = {}; dc.Format = DXGI_FORMAT_D32_FLOAT; dc.DepthStencil.Depth = 1.0f;
            HR(d.dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc, IID_PPV_ARGS(&ds)));
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
            HR(d.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsvh)));
            d.dev->CreateDepthStencilView(ds.Get(), nullptr, dsvh->GetCPUDescriptorHandleForHeapStart());
        }
        outBytes = (size_t)s.w * s.h * 4;
        rdb = mkbuf(d, (UINT64)((s.w * 4 + 255) / 256 * 256) * s.h, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

        if (s.kind == K_DRAW) {
            if (s.vdata != VD_NONE) {
                auto v = make_vertices(s.vdata);
                vbuf = mkdata(d, v.data(), v.size() * sizeof(Vtx), D3D12_RESOURCE_STATE_GENERIC_READ);
            }
            if (s.tex) {
                int tw, th; auto t = make_texture(tw, th);
                D3D12_RESOURCE_DESC xd = {}; xd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; xd.Width = tw; xd.Height = th;
                xd.DepthOrArraySize = 1; xd.MipLevels = 1; xd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; xd.SampleDesc.Count = 1;
                HR(d.dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &xd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texr)));
                D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp; UINT rows; UINT64 rowSize, total;
                d.dev->GetCopyableFootprints(&xd, 0, 1, 0, &fp, &rows, &rowSize, &total);
                auto up = mkbuf(d, total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
                uint8_t* p; D3D12_RANGE rr = {0, 0}; HR(up->Map(0, &rr, (void**)&p));
                for (int y = 0; y < th; y++) memcpy(p + fp.Footprint.RowPitch * y, &t[y * tw], tw * 4);
                up->Unmap(0, nullptr);
                D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
                dst.pResource = texr.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = 0;
                src.pResource = up.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = fp;
                d.begin();
                d.cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                auto b = trans(texr.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                d.cl->ResourceBarrier(1, &b);
                d.submit_wait();
                D3D12_DESCRIPTOR_HEAP_DESC sh = {}; sh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; sh.NumDescriptors = 1;
                sh.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
                HR(d.dev->CreateDescriptorHeap(&sh, IID_PPV_ARGS(&srvh)));
                D3D12_SHADER_RESOURCE_VIEW_DESC sv = {}; sv.Format = xd.Format; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sv.Texture2D.MipLevels = 1;
                d.dev->CreateShaderResourceView(texr.Get(), &sv, srvh->GetCPUDescriptorHandleForHeapStart());
            }
            auto vs = shader(s.vs), ps = shader(s.ps);
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
            pd.pRootSignature = root.Get();
            pd.VS = {vs.data(), vs.size()}; pd.PS = {ps.data(), ps.size()};
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pd.RasterizerState.DepthClipEnable = TRUE;
            pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            if (s.blend) {
                auto& b = pd.BlendState.RenderTarget[0];
                b.BlendEnable = TRUE; b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE; b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_ONE;
                b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            }
            pd.DepthStencilState.DepthEnable = s.depth; pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
            pd.SampleMask = UINT_MAX; pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            pd.DSVFormat = s.depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_UNKNOWN; pd.SampleDesc.Count = 1;
            HR(d.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso1)));
        }
        record = [&]() {
            auto rtv = rtvh->GetCPUDescriptorHandleForHeapStart();
            if (s.kind == K_CLEAR) {
                for (int k = 0; k < s.repeat; k++) {
                    float c[4] = {CLEAR_SCENE[0] * 0.5f, CLEAR_SCENE[1] * 0.5f, CLEAR_SCENE[2] * 0.5f, 1.0f};
                    d.cl->ClearRenderTargetView(rtv, k == s.repeat - 1 ? CLEAR_SCENE : c, 0, nullptr);
                }
                return;
            }
            d.cl->SetGraphicsRootSignature(root.Get());
            d.cl->SetPipelineState(pso1.Get());
            if (srvh) { ID3D12DescriptorHeap* hs[] = {srvh.Get()}; d.cl->SetDescriptorHeaps(1, hs); d.cl->SetGraphicsRootDescriptorTable(5, srvh->GetGPUDescriptorHandleForHeapStart()); }
            d.cl->SetGraphicsRootConstantBufferView(0, cbuf->GetGPUVirtualAddress());
            if (vbuf) d.cl->SetGraphicsRootShaderResourceView(2, vbuf->GetGPUVirtualAddress());
            D3D12_VIEWPORT vp = {0, 0, (float)s.w, (float)s.h, 0, 1}; D3D12_RECT sc = {0, 0, s.w, s.h};
            d.cl->RSSetViewports(1, &vp); d.cl->RSSetScissorRects(1, &sc);
            if (s.depth) {
                auto dsv = dsvh->GetCPUDescriptorHandleForHeapStart();
                d.cl->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
                d.cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            } else d.cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            d.cl->ClearRenderTargetView(rtv, CLEARCOL, 0, nullptr);
            d.cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            for (int i = 0; i < s.draws; i++) {
                if (s.draws > 1) d.cl->SetGraphicsRoot32BitConstant(1, i, 0);
                d.cl->DrawInstanced(s.verts, s.instances, 0, 0);
            }
        };
    } else {
        std::string c1 = s.cs1;
        auto cs = shader(s.cs1);
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {}; cd.pRootSignature = root.Get(); cd.CS = {cs.data(), cs.size()};
        HR(d.dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pso1)));
        if (s.cs2) { auto c2 = shader(s.cs2); cd.CS = {c2.data(), c2.size()}; HR(d.dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pso2))); }
        const void* zero = nullptr; std::vector<uint8_t> z;
        if (c1 == "cs_saxpy") {
            auto a = make_f0(n), b = make_f1(n);
            in0 = mkdata(d, a.data(), n * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
            in1 = mkdata(d, b.data(), n * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
            outBytes = (size_t)n * 4;
        } else if (c1 == "cs_reduce1") {
            auto a = make_u(n);
            in0 = mkdata(d, a.data(), n * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
            outBytes = ((size_t)n / 1024 + 1) * 4;
        } else {
            auto a = make_v4(n);
            in0 = mkdata(d, a.data(), (size_t)n * 16, D3D12_RESOURCE_STATE_GENERIC_READ);
            outBytes = (size_t)n * 16;
        }
        z.assign(outBytes, 0); zero = z.data();
        outb = mkdata(d, zero, outBytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        rdb = mkbuf(d, outBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        record = [&]() {
            d.cl->SetComputeRootSignature(root.Get());
            d.cl->SetComputeRootConstantBufferView(0, cbuf->GetGPUVirtualAddress());
            d.cl->SetComputeRootShaderResourceView(2, in0->GetGPUVirtualAddress());
            if (in1) d.cl->SetComputeRootShaderResourceView(4, in1->GetGPUVirtualAddress());
            d.cl->SetComputeRootUnorderedAccessView(3, outb->GetGPUVirtualAddress());
            for (int k = 0; k < s.repeat; k++) {
                d.cl->SetPipelineState(pso1.Get());
                if (s.cs2) {
                    d.cl->Dispatch(n / 1024, 1, 1);
                    auto b = uavb(outb.Get()); d.cl->ResourceBarrier(1, &b);
                    d.cl->SetPipelineState(pso2.Get());
                    d.cl->Dispatch(1, 1, 1);
                } else d.cl->Dispatch((n + 255) / 256, 1, 1);
                auto b = uavb(outb.Get()); d.cl->ResourceBarrier(1, &b);
            }
        };
    }

    if (o.inflight > 0) {
        // --inflight N: what a real app does: N command allocators / lists in a ring, a fence value per frame, the CPU waits only for the frame that last used the slot. No per-frame
        // timestamps (a resolve into a readback heap is CPU work after the GPU on our UMD, which keeps such a list synchronous). wall = median interval between successive
        // ExecuteCommandLists returns in steady state (the frame time at this depth); cpu = record + ExecuteCommandLists.
        const int N = o.inflight;
        std::vector<ComPtr<ID3D12CommandAllocator>> al(N);
        std::vector<ComPtr<ID3D12GraphicsCommandList>> cls(N);
        std::vector<UINT64> slotfv(N, 0);
        auto a0 = d.alloc; auto c0 = d.cl;
        double tprev = 0, tstart = 0;
        r.inflight = N;
        for (int i = 0; i < N; i++) {
            HR(d.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al[i])));
            HR(d.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al[i].Get(), nullptr, IID_PPV_ARGS(&cls[i])));
            HR(cls[i]->Close());
        }
        for (int f = 0; f < o.warmup + frames; f++) {
            const int slot = f % N;
            if (slotfv[slot] && d.fence->GetCompletedValue() < slotfv[slot]) { HR(d.fence->SetEventOnCompletion(slotfv[slot], d.ev)); WaitForSingleObject(d.ev, INFINITE); }
            d.alloc = al[slot]; d.cl = cls[slot];
            double t0 = now_ms();
            d.begin();
            record();
            d.submit();
            double t1 = now_ms();
            HR(d.q->Signal(d.fence.Get(), ++d.fv));
            slotfv[slot] = d.fv;
            if (f == o.warmup) tstart = t0;
            if (f >= o.warmup) { cpu.push_back(t1 - t0); if (f > o.warmup) wall.push_back(t1 - tprev); }
            tprev = t1;
        }
        d.alloc = a0; d.cl = c0;
        d.wait();
        double tend = now_ms();
        fprintf(stderr, "%-18s inflight %d: %d frames in %.3f ms = %.3f ms per frame (drain included)\n", s.name, N, frames, tend - tstart, frames > 0 ? (tend - tstart) / frames : 0.0);
    }
    for (int f = 0; o.inflight <= 0 && f < o.warmup + frames; f++) {
        double t0 = now_ms();
        d.begin();
        d.cl->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        record();
        d.cl->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        d.cl->ResolveQueryData(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, qrb.Get(), 0);
        d.submit();
        double t1 = now_ms();
        d.wait();
        double t2 = now_ms();
        UINT64* ts; D3D12_RANGE rr = {0, 16}; HR(qrb->Map(0, &rr, (void**)&ts));
        double gms = (double)(ts[1] - ts[0]) * 1000.0 / (double)d.tsFreq; D3D12_RANGE wr = {0, 0}; qrb->Unmap(0, &wr);
        if (f >= o.warmup) { gpu.push_back(gms); cpu.push_back(t1 - t0); wall.push_back(t2 - t0); }
    }

    // readback of the final state
    d.begin();
    if (s.kind != K_COMPUTE) {
        auto b = trans(rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        d.cl->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
        dst.pResource = rdb.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM; dst.PlacedFootprint.Footprint.Width = s.w;
        dst.PlacedFootprint.Footprint.Height = s.h; dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = (s.w * 4 + 255) / 256 * 256;
        src.pResource = rt.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        d.cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    } else {
        auto b = trans(outb.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        d.cl->ResourceBarrier(1, &b);
        d.cl->CopyBufferRegion(rdb.Get(), 0, outb.Get(), 0, outBytes);
    }
    d.submit_wait();
    {
        uint8_t* p; D3D12_RANGE rr = {0, 0}; HR(rdb->Map(0, &rr, (void**)&p));
        if (s.kind != K_COMPUTE) {
            std::vector<uint8_t> img((size_t)s.w * s.h * 4);
            UINT pitch = (s.w * 4 + 255) / 256 * 256;
            for (int y = 0; y < s.h; y++) memcpy(&img[(size_t)y * s.w * 4], p + (size_t)y * pitch, s.w * 4);
            r.hash = fnv1a(img.data(), img.size());
            if (!o.dump.empty()) write_ppm(o.dump + "\\" + s.name + ".ppm", img.data(), s.w, s.h);
        } else { r.hash = fnv1a(p, outBytes); }
        D3D12_RANGE wr = {0, 0}; rdb->Unmap(0, &wr);
    }
    r.expect = expected_hash(s);
    if (r.expect && r.expect != r.hash) { r.ok = false; r.error = "output differs from CPU reference"; }
    r.gpu_med = pct(gpu, 0.5); r.gpu_p95 = pct(gpu, 0.95);
    r.cpu_med = pct(cpu, 0.5); r.cpu_p95 = pct(cpu, 0.95); r.wall_med = pct(wall, 0.5);
    return r;
}

int main(int argc, char** argv) {
    Opts o = parse_args(argc, argv);
    if (o.list) { for (auto& s : scenes()) printf("%s\n", s.name); return 0; }
    char exe[MAX_PATH]; GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string dir = exe; dir = dir.substr(0, dir.find_last_of('\\'));
    g_shaders = o.shaders.empty() ? dir + "\\dxil" : o.shaders;
    if (!o.dump.empty()) CreateDirectoryA(o.dump.c_str(), nullptr);
    FILE* out = o.out.empty() ? stdout : fopen(o.out.c_str(), "w");
    if (!out) { fprintf(stderr, "cannot open %s\n", o.out.c_str()); return 2; }
    Dev d;
    try { make_device(d, o.adapter); }
    catch (std::exception& e) { fprintf(stderr, "device: %s\n", e.what()); return 1; }
    fprintf(stderr, "device: %s\n", d.name.c_str());
    int fails = 0;
    for (auto& s : scenes()) {
        if (!scene_selected(o, s.name)) continue;
        Result r;
        try { r = run_scene(d, s, o); }
        catch (std::exception& e) { r.name = s.name; r.api = "d3d12"; r.device = d.name; r.ok = false; r.error = e.what(); fails++; }
        std::string j = to_json(r);
        fprintf(out, "%s\n", j.c_str()); fflush(out);
        fprintf(stderr, "%-18s %s gpu %.3f ms cpu %.3f ms hash %016llx %s\n", r.name.c_str(), r.ok ? "ok  " : "FAIL",
                r.gpu_med, r.cpu_med, (unsigned long long)r.hash, r.error.c_str());
    }
    return fails ? 1 : 0;
}
