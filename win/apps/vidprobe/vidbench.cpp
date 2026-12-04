// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// vidbench.exe - VIDGPU (S3a) target proof and timing: one NV12 stream through the D3D11 video processor, the way a player does per frame
//   UpdateSubresource(NV12 DEFAULT texture, whole frame) -> VideoProcessorBlt (NV12 -> BGRA render target, optionally scaled) -> Flush -> wait for the GPU (an EVENT query), timed per frame.
// The content is a deterministic function of (x, y, frame); the last frame is written to --out as raw BGRA (w*h*4 bytes) and its FNV-1a hash printed, so the same run on another adapter (WARP through
// D3D11On12: its own D3D11 driver has no video DDI) can be compared pixel by pixel (vidcmp.py).
// --ref: the reference image: no video device (WARP has none); the same conversion as a pixel shader on this adapter (R8 + R8G8 planes sampled bilinear, BT.601 / BT.709, studio / full), last frame only.
// Usage: vidbench [--adapter ours|warp|N] [--11on12] [--size WxH] [--dst WxH] [--frames N] [--warmup N] [--pattern smooth|bars] [--cs 709s|601s|709f|601f] [--out file] [--nosync]
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11_1.h>
#include <d3d12.h>
#include <d3d11on12.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <algorithm>
#include <string>
#include <vector>
using Microsoft::WRL::ComPtr;

static const UINT OURS_VENDOR = 0x100473c;

static void fill_frame(std::vector<unsigned char> &nv, UINT w, UINT h, UINT f, bool bars)
{
    nv.assign((size_t)w * h * 3 / 2, 0);
    for (UINT y = 0; y < h; y++)
        for (UINT x = 0; x < w; x++) {
            int v;
            if (bars) v = 40 + (int)(((x / 64 + y / 64 + f) % 8) * 24);
            else v = 20 + (int)((x * 180) / w) + (int)((y * 30) / h) + (int)(f % 16);
            nv[(size_t)y * w + x] = (unsigned char)(v > 235 ? 235 : v < 16 ? 16 : v);
        }
    unsigned char *c = nv.data() + (size_t)w * h;
    for (UINT y = 0; y < h / 2; y++)
        for (UINT x = 0; x < w / 2; x++) {
            int cb, cr;
            if (bars) { cb = 64 + (int)(((x / 32 + f) % 6) * 32); cr = 200 - (int)(((y / 32 + x / 64) % 5) * 30); }
            else { cb = 96 + (int)((x * 64) / (w / 2)); cr = 180 - (int)((y * 64) / (h / 2)); }
            c[(size_t)y * w + x * 2] = (unsigned char)cb;
            c[(size_t)y * w + x * 2 + 1] = (unsigned char)cr;
        }
}

int main(int argc, char **argv)
{
    std::string pick = "ours", pattern = "smooth", cs = "709s", outfile;
    bool on12 = false, sync = true, ref = false, noupdate = false, staging = false, trace = false;
    UINT w = 1920, h = 1080, dw = 0, dh = 0, frames = 120, warmup = 10;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--adapter" && i + 1 < argc) pick = argv[++i];
        else if (a == "--11on12") on12 = true;
        else if (a == "--nosync") sync = false;
        else if (a == "--ref") ref = true;
        else if (a == "--noupdate") noupdate = true;
        else if (a == "--trace") { trace = true; setvbuf(stdout, nullptr, _IONBF, 0); }   // unbuffered, one line per step: a process that is killed mid-run still shows where
        else if (a == "--staging") staging = true;   // the Chromium shape: Map a STAGING NV12 texture, memcpy the frame, CopySubresourceRegion into the DEFAULT NV12 texture
        else if (a == "--size" && i + 1 < argc) { char *e = nullptr; w = (UINT)strtoul(argv[++i], &e, 10); if (e && *e) h = (UINT)strtoul(e + 1, nullptr, 10); }
        else if (a == "--dst" && i + 1 < argc) { char *e = nullptr; dw = (UINT)strtoul(argv[++i], &e, 10); if (e && *e) dh = (UINT)strtoul(e + 1, nullptr, 10); }
        else if (a == "--frames" && i + 1 < argc) frames = (UINT)strtoul(argv[++i], nullptr, 10);
        else if (a == "--warmup" && i + 1 < argc) warmup = (UINT)strtoul(argv[++i], nullptr, 10);
        else if (a == "--pattern" && i + 1 < argc) pattern = argv[++i];
        else if (a == "--cs" && i + 1 < argc) cs = argv[++i];
        else if (a == "--out" && i + 1 < argc) outfile = argv[++i];
        else { printf("usage: vidbench [--adapter ours|warp|N] [--11on12] [--size WxH] [--dst WxH] [--frames N] [--warmup N] [--pattern smooth|bars] [--cs 709s|601s|709f|601f] [--out file] [--nosync] [--ref] [--noupdate] [--staging] [--trace]\n"); return 2; }
    }
    if (!dw) { dw = w; dh = h; }
    ComPtr<IDXGIFactory1> fac;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&fac))) { printf("FAIL CreateDXGIFactory1\n"); return 2; }
    ComPtr<IDXGIAdapter1> ad;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 d; ad->GetDesc1(&d);
        bool warp = d.VendorId == 0x1414 && d.DeviceId == 0x8c;
        bool ok = pick == "warp" ? warp : pick == "ours" ? (d.VendorId == OURS_VENDOR || wcsstr(d.Description, L"Apple") != nullptr) : (isdigit((unsigned char)pick[0]) && atoi(pick.c_str()) == (int)i);
        if (ok) break;
        ad.Reset();
    }
    if (!ad) { printf("FAIL no adapter matched \"%s\"\n", pick.c_str()); return 2; }
    DXGI_ADAPTER_DESC1 desc; ad->GetDesc1(&desc);
    printf("vidbench: adapter \"%ls\" vendor 0x%x device 0x%x, NV12 %ux%u -> BGRA %ux%u, %u frames (+%u warm-up), pattern %s, cs %s, %s\n", desc.Description, desc.VendorId, desc.DeviceId, w, h, dw, dh, frames, warmup,
           pattern.c_str(), cs.c_str(), sync ? "per-frame sync" : "no sync");
    static const D3D_FEATURE_LEVEL fl[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx; D3D_FEATURE_LEVEL got = (D3D_FEATURE_LEVEL)0;
    HRESULT hr;
    if (on12) {
        ComPtr<ID3D12Device> d12; ComPtr<ID3D12CommandQueue> q12;
        hr = D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&d12);
        if (SUCCEEDED(hr)) { D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT; hr = d12->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&q12); }
        if (SUCCEEDED(hr)) { IUnknown *qs[] = { q12.Get() }; hr = D3D11On12CreateDevice(d12.Get(), D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, fl, 4, qs, 1, 0, &dev, &ctx, &got); }
    } else
        hr = D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | (ref ? 0u : D3D11_CREATE_DEVICE_VIDEO_SUPPORT), fl, 4, D3D11_SDK_VERSION, &dev, &got, &ctx);
    if (FAILED(hr)) { printf("FAIL device 0x%08lx\n", (unsigned long)hr); return 1; }
    if (ref) {
        static const char *src =
            "Texture2D<float> ty : register(t0); Texture2D<float2> tc : register(t1); SamplerState s0 : register(s0);\n"
            "cbuffer C : register(b0) { float4 map; float4 yc; float4 m; float4 o; };\n"
            "struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n"
            "V vs(uint id : SV_VertexID) { V r; float2 p = float2((id << 1) & 2, id & 2); r.uv = p; r.p = float4(p.x * 2 - 1, 1 - p.y * 2, 0, 1); return r; }\n"
            "float4 ps(V i) : SV_Target { float2 uv = i.p.xy * map.xy; float y = (ty.SampleLevel(s0, uv, 0) - yc.x) * yc.y; float2 c = (tc.SampleLevel(s0, uv, 0) - 128.0 / 255.0) * yc.z;\n"
            "  float3 rgb = float3(y + m.x * c.y, y - m.y * c.x - m.z * c.y, y + m.w * c.x); return float4(saturate(rgb), 1); }\n";
        ComPtr<ID3DBlob> vsb, psb, err;
        if (FAILED(D3DCompile(src, strlen(src), "ref", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsb, &err)) || FAILED(D3DCompile(src, strlen(src), "ref", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psb, &err))) {
            printf("FAIL ref shader: %s\n", err ? (const char *)err->GetBufferPointer() : "?"); return 1; }
        ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps;
        dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
        dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
        std::vector<unsigned char> nv2;
        fill_frame(nv2, w, h, frames + warmup - 1, pattern == "bars");
        std::vector<unsigned char> yp((size_t)w * h), cp((size_t)(w / 2) * (h / 2) * 2);
        for (size_t i = 0; i < yp.size(); i++) yp[i] = nv2[i];
        for (UINT y = 0; y < h / 2; y++) memcpy(&cp[(size_t)y * (w / 2) * 2], &nv2[(size_t)w * h + (size_t)y * w], (size_t)(w / 2) * 2);
        D3D11_TEXTURE2D_DESC t = {}; t.Width = w; t.Height = h; t.MipLevels = 1; t.ArraySize = 1; t.Format = DXGI_FORMAT_R8_UNORM; t.SampleDesc.Count = 1; t.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA sd = { yp.data(), w, 0 };
        ComPtr<ID3D11Texture2D> ty, tc, rt, st2; ComPtr<ID3D11ShaderResourceView> sy, sc; ComPtr<ID3D11RenderTargetView> rtv;
        dev->CreateTexture2D(&t, &sd, &ty);
        t.Width = w / 2; t.Height = h / 2; t.Format = DXGI_FORMAT_R8G8_UNORM; sd.pSysMem = cp.data(); sd.SysMemPitch = (w / 2) * 2;
        dev->CreateTexture2D(&t, &sd, &tc);
        t.Width = dw; t.Height = dh; t.Format = DXGI_FORMAT_B8G8R8A8_UNORM; t.BindFlags = D3D11_BIND_RENDER_TARGET;
        dev->CreateTexture2D(&t, nullptr, &rt);
        t.BindFlags = 0; t.Usage = D3D11_USAGE_STAGING; t.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        dev->CreateTexture2D(&t, nullptr, &st2);
        if (!ty || !tc || !rt || !st2) { printf("FAIL ref textures\n"); return 1; }
        dev->CreateShaderResourceView(ty.Get(), nullptr, &sy); dev->CreateShaderResourceView(tc.Get(), nullptr, &sc); dev->CreateRenderTargetView(rt.Get(), nullptr, &rtv);
        D3D11_SAMPLER_DESC sm = {}; sm.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; sm.AddressU = sm.AddressV = sm.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sm.MaxLOD = D3D11_FLOAT32_MAX; sm.ComparisonFunc = D3D11_COMPARISON_NEVER;
        ComPtr<ID3D11SamplerState> ss; dev->CreateSamplerState(&sm, &ss);
        const bool m709 = cs[0] == '7', full = cs.size() > 3 && cs[3] == 'f';
        float k[16] = { 1.0f / (float)dw, 1.0f / (float)dh, 0, 0,   full ? 0.0f : 16.0f / 255.0f, full ? 1.0f : 255.0f / 219.0f, full ? 1.0f : 255.0f / 224.0f, 1,
                        m709 ? 1.5748f : 1.402f, m709 ? 0.187324f : 0.344136f, m709 ? 0.468124f : 0.714136f, m709 ? 1.8556f : 1.772f,   1, 0, 0, 0 };
        D3D11_BUFFER_DESC bd = {}; bd.ByteWidth = sizeof k; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; D3D11_SUBRESOURCE_DATA kd = { k, 0, 0 };
        ComPtr<ID3D11Buffer> cb; dev->CreateBuffer(&bd, &kd, &cb);
        D3D11_VIEWPORT vp2 = { 0, 0, (float)dw, (float)dh, 0, 1 };
        ID3D11RenderTargetView *rtvs[] = { rtv.Get() }; ID3D11ShaderResourceView *srvs[] = { sy.Get(), sc.Get() }; ID3D11SamplerState *sss[] = { ss.Get() }; ID3D11Buffer *cbs[] = { cb.Get() };
        ctx->OMSetRenderTargets(1, rtvs, nullptr); ctx->RSSetViewports(1, &vp2); ctx->VSSetShader(vs.Get(), nullptr, 0); ctx->PSSetShader(ps.Get(), nullptr, 0);
        ctx->PSSetShaderResources(0, 2, srvs); ctx->PSSetSamplers(0, 1, sss); ctx->PSSetConstantBuffers(0, 1, cbs); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->Draw(3, 0);
        ctx->CopyResource(st2.Get(), rt.Get());
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(st2.Get(), 0, D3D11_MAP_READ, 0, &m))) { printf("FAIL ref readback\n"); return 1; }
        std::vector<unsigned char> o((size_t)dw * dh * 4);
        unsigned long long hsh = 1469598103934665603ull;
        for (UINT y = 0; y < dh; y++) memcpy(&o[(size_t)y * dw * 4], (const unsigned char *)m.pData + (size_t)y * m.RowPitch, (size_t)dw * 4);
        ctx->Unmap(st2.Get(), 0);
        for (unsigned char b : o) { hsh ^= b; hsh *= 1099511628211ull; }
        printf("HASH last frame %016llx  first pixel B %u G %u R %u A %u\n", hsh, o[0], o[1], o[2], o[3]);
        if (!outfile.empty()) { FILE *fp = nullptr; fopen_s(&fp, outfile.c_str(), "wb"); if (fp) { fwrite(o.data(), 1, o.size(), fp); fclose(fp); printf("INFO wrote %s\n", outfile.c_str()); } }
        printf("PASS vidbench --ref\n");
        return 0;
    }
    ComPtr<ID3D11VideoDevice> vd; ComPtr<ID3D11VideoContext> vc;
    if (FAILED(dev.As(&vd)) || FAILED(ctx.As(&vc))) { printf("FAIL no video device\n"); return 1; }
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd = {}; cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE; cd.InputWidth = w; cd.InputHeight = h; cd.OutputWidth = dw; cd.OutputHeight = dh; cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    cd.InputFrameRate.Numerator = 60; cd.InputFrameRate.Denominator = 1; cd.OutputFrameRate = cd.InputFrameRate;
    ComPtr<ID3D11VideoProcessorEnumerator> en; ComPtr<ID3D11VideoProcessor> vp;
    if (FAILED(vd->CreateVideoProcessorEnumerator(&cd, &en)) || FAILED(vd->CreateVideoProcessor(en.Get(), 0, &vp))) { printf("FAIL video processor\n"); return 1; }
    {   // the stream is BT.709 / BT.601, studio / full range as asked; the output is full range RGB
        const bool m709 = cs[0] == '7', full = cs.size() > 3 && cs[3] == 'f';
        ComPtr<ID3D11VideoContext1> vc1;
        if (SUCCEEDED(vc.As(&vc1))) {
            DXGI_COLOR_SPACE_TYPE sc = m709 ? (full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709)
                                            : (full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601);
            vc1->VideoProcessorSetStreamColorSpace1(vp.Get(), 0, sc);
            vc1->VideoProcessorSetOutputColorSpace1(vp.Get(), DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        } else {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE c = {}; c.YCbCr_Matrix = m709 ? 1 : 0; c.Nominal_Range = full ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255 : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            vc->VideoProcessorSetStreamColorSpace(vp.Get(), 0, &c);
        }
    }
    D3D11_TEXTURE2D_DESC td = {}; td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_NV12; td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;   // as vidprobe: RT | SRV first, then none
    ComPtr<ID3D11Texture2D> in, out, stg;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &in))) { td.BindFlags = 0; if (FAILED(dev->CreateTexture2D(&td, nullptr, &in))) { printf("FAIL NV12 texture\n"); return 1; } }
    ComPtr<ID3D11Texture2D> sin;
    if (staging) {
        D3D11_TEXTURE2D_DESC sd = td; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev->CreateTexture2D(&sd, nullptr, &sin))) { printf("FAIL NV12 staging texture\n"); return 1; }
    }
    td.Width = dw; td.Height = dh; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &out))) { printf("FAIL BGRA texture\n"); return 1; }
    td.BindFlags = 0; td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &stg))) { printf("FAIL staging texture\n"); return 1; }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv = {}; iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov = {}; ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorInputView> inv; ComPtr<ID3D11VideoProcessorOutputView> outv;
    HRESULT hiv = vd->CreateVideoProcessorInputView(in.Get(), en.Get(), &iv, &inv), hov = vd->CreateVideoProcessorOutputView(out.Get(), en.Get(), &ov, &outv);
    if (FAILED(hiv) || FAILED(hov)) { printf("FAIL views: input 0x%08lx output 0x%08lx\n", (unsigned long)hiv, (unsigned long)hov); return 1; }
    RECT sr = { 0, 0, (LONG)w, (LONG)h }, dr = { 0, 0, (LONG)dw, (LONG)dh };
    vc->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &sr);
    vc->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &dr);
    vc->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &dr);
    vc->VideoProcessorSetStreamFrameFormat(vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    D3D11_QUERY_DESC qd = {}; qd.Query = D3D11_QUERY_EVENT; ComPtr<ID3D11Query> q; dev->CreateQuery(&qd, &q);
    LARGE_INTEGER fq, t0, t1;
    QueryPerformanceFrequency(&fq);
    std::vector<unsigned char> nv;
    std::vector<double> ms, msu, msb;
    int failed = 0;
    for (UINT f = 0; f < frames + warmup; f++) {
        if (!noupdate || f == 0) fill_frame(nv, w, h, f, pattern == "bars");
        QueryPerformanceCounter(&t0);
        if (trace) printf("TRACE frame %u begin\n", f);
        if (staging) {
            D3D11_MAPPED_SUBRESOURCE mm;
            if (FAILED(ctx->Map(sin.Get(), 0, D3D11_MAP_WRITE, 0, &mm))) { printf("FAIL Map NV12 staging frame %u\n", f); failed++; break; }
            for (UINT y = 0; y < h; y++) memcpy((unsigned char *)mm.pData + (size_t)y * mm.RowPitch, &nv[(size_t)y * w], w);
            for (UINT y = 0; y < h / 2; y++) memcpy((unsigned char *)mm.pData + (size_t)(h + y) * mm.RowPitch, &nv[(size_t)(h + y) * w], w);
            ctx->Unmap(sin.Get(), 0);
            ctx->CopySubresourceRegion(in.Get(), 0, 0, 0, 0, sin.Get(), 0, nullptr);
        } else if (!noupdate || f == 0) ctx->UpdateSubresource(in.Get(), 0, nullptr, nv.data(), w, 0);
        LARGE_INTEGER tu; QueryPerformanceCounter(&tu);
        if (trace) printf("TRACE frame %u uploaded\n", f);
        D3D11_VIDEO_PROCESSOR_STREAM s = {}; s.Enable = TRUE; s.pInputSurface = inv.Get();
        HRESULT hb = vc->VideoProcessorBlt(vp.Get(), outv.Get(), 0, 1, &s);
        if (FAILED(hb)) { printf("FAIL VideoProcessorBlt frame %u: 0x%08lx\n", f, (unsigned long)hb); failed++; break; }
        LARGE_INTEGER tb; QueryPerformanceCounter(&tb);
        if (trace) printf("TRACE frame %u blt done\n", f);
        ctx->Flush();
        if (sync && q) { ctx->End(q.Get()); BOOL done = FALSE; while (ctx->GetData(q.Get(), &done, sizeof done, 0) != S_OK || !done) { } }
        QueryPerformanceCounter(&t1);
        if (f >= warmup) {
            ms.push_back((double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart);
            msu.push_back((double)(tu.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart);
            msb.push_back((double)(tb.QuadPart - tu.QuadPart) * 1000.0 / (double)fq.QuadPart);
        }
    }
    auto stat = [](std::vector<double> v, const char *name) {
        if (v.empty()) return;
        std::sort(v.begin(), v.end());
        double sum = 0; for (double x : v) sum += x;
        printf("TIME %-22s avg %8.3f ms  median %8.3f  p95 %8.3f  min %8.3f  max %8.3f\n", name, sum / (double)v.size(), v[v.size() / 2], v[(size_t)((double)v.size() * 0.95)], v.front(), v.back());
    };
    stat(ms, "frame (update+blt+wait)");
    stat(msu, staging ? "Map+memcpy+CopyRegion" : "UpdateSubresource");
    stat(msb, "VideoProcessorBlt call");
    // the last frame: read the output back and hash it
    ctx->CopyResource(stg.Get(), out.Get());
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        std::vector<unsigned char> o((size_t)dw * dh * 4);
        unsigned long long hsh = 1469598103934665603ull;
        for (UINT y = 0; y < dh; y++) memcpy(&o[(size_t)y * dw * 4], (const unsigned char *)m.pData + (size_t)y * m.RowPitch, (size_t)dw * 4);
        ctx->Unmap(stg.Get(), 0);
        for (unsigned char b : o) { hsh ^= b; hsh *= 1099511628211ull; }
        printf("HASH last frame %016llx  first pixel B %u G %u R %u A %u\n", hsh, o[0], o[1], o[2], o[3]);
        if (!outfile.empty()) { FILE *fp = nullptr; fopen_s(&fp, outfile.c_str(), "wb"); if (fp) { fwrite(o.data(), 1, o.size(), fp); fclose(fp); printf("INFO wrote %s\n", outfile.c_str()); } }
    } else { printf("FAIL readback\n"); failed++; }
    printf("%s vidbench\n", failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}
