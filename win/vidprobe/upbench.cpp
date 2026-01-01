// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// upbench.exe - RETWBOX (S3b) target proof and timing: UpdateSubresource of a small box into a large sampled texture with a mip chain (the in-place twiddled class: its level 0 was swizzled again as a whole after every CPU
// write), timed per update, and the content checked exactly at the end by a shader that Loads every texel of level 0 into a render target (point, 1:1) and compares with the CPU model.
// Usage: upbench [--adapter ours|warp|N] [--size N] [--mips N] [--box N] [--updates N] [--warmup N] [--fmt bgra|r8]   exit 0 = PASS (content exact)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11_1.h>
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
static unsigned g_seed = 12345;
static unsigned rnd() { g_seed = g_seed * 1664525u + 1013904223u; return g_seed >> 8; }

int main(int argc, char **argv)
{
    std::string pick = "ours", fmt = "bgra";
    UINT size = 2048, mips = 6, box = 64, updates = 200, warmup = 5;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--adapter" && i + 1 < argc) pick = argv[++i];
        else if (a == "--size" && i + 1 < argc) size = (UINT)strtoul(argv[++i], nullptr, 10);
        else if (a == "--mips" && i + 1 < argc) mips = (UINT)strtoul(argv[++i], nullptr, 10);
        else if (a == "--box" && i + 1 < argc) box = (UINT)strtoul(argv[++i], nullptr, 10);
        else if (a == "--updates" && i + 1 < argc) updates = (UINT)strtoul(argv[++i], nullptr, 10);
        else if (a == "--warmup" && i + 1 < argc) warmup = (UINT)strtoul(argv[++i], nullptr, 10);
        else if (a == "--fmt" && i + 1 < argc) fmt = argv[++i];
        else { printf("usage: upbench [--adapter ours|warp|N] [--size N] [--mips N] [--box N] [--updates N] [--warmup N] [--fmt bgra|r8]\n"); return 2; }
    }
    const bool r8 = fmt == "r8";
    const UINT bpp = r8 ? 1 : 4;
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
    printf("upbench: adapter \"%ls\" vendor 0x%x, %ux%u %s, %u mips, %ux%u box, %u updates (+%u warm-up)\n", desc.Description, desc.VendorId, size, size, r8 ? "R8" : "BGRA8", mips, box, box, updates, warmup);
    static const D3D_FEATURE_LEVEL fl[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx; D3D_FEATURE_LEVEL got;
    if (FAILED(D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fl, 4, D3D11_SDK_VERSION, &dev, &got, &ctx))) { printf("FAIL device\n"); return 1; }
    static const char *src =
        "Texture2D<float4> t : register(t0);\n"
        "float4 vs(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p.x * 2 - 1, 1 - p.y * 2, 0, 1); }\n"
        "float4 ps(float4 p : SV_Position) : SV_Target { return t.Load(int3(int2(p.xy), 0)); }\n";
    ComPtr<ID3DBlob> vsb, psb, err;
    if (FAILED(D3DCompile(src, strlen(src), "up", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsb, &err)) || FAILED(D3DCompile(src, strlen(src), "up", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psb, &err))) { printf("FAIL shader\n"); return 1; }
    ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
    std::vector<unsigned char> model((size_t)size * size * bpp);
    for (size_t i = 0; i < model.size(); i++) model[i] = (unsigned char)rnd();
    D3D11_TEXTURE2D_DESC td = {}; td.Width = size; td.Height = size; td.MipLevels = mips; td.ArraySize = 1; td.Format = r8 ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> tex, rt, stg; ComPtr<ID3D11ShaderResourceView> srv; ComPtr<ID3D11RenderTargetView> rtv;
    HRESULT hr = dev->CreateTexture2D(&td, nullptr, &tex);
    if (FAILED(hr)) { printf("FAIL CreateTexture2D 0x%08lx\n", (unsigned long)hr); return 1; }
    dev->CreateShaderResourceView(tex.Get(), nullptr, &srv);
    td.MipLevels = 1; td.BindFlags = D3D11_BIND_RENDER_TARGET; dev->CreateTexture2D(&td, nullptr, &rt);
    td.BindFlags = 0; td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; dev->CreateTexture2D(&td, nullptr, &stg);
    if (!rt || !stg) { printf("FAIL rt / staging\n"); return 1; }
    dev->CreateRenderTargetView(rt.Get(), nullptr, &rtv);
    ctx->UpdateSubresource(tex.Get(), 0, nullptr, model.data(), size * bpp, 0);
    ctx->Flush();
    LARGE_INTEGER fq, t0, t1;
    QueryPerformanceFrequency(&fq);
    D3D11_QUERY_DESC qd = {}; qd.Query = D3D11_QUERY_EVENT; ComPtr<ID3D11Query> q; dev->CreateQuery(&qd, &q);
    std::vector<double> ms;
    std::vector<unsigned char> patch((size_t)box * box * bpp);
    for (UINT u = 0; u < updates + warmup; u++) {
        const UINT x0 = (rnd() % (size - box)) & ~3u, y0 = rnd() % (size - box);
        for (size_t i = 0; i < patch.size(); i++) patch[i] = (unsigned char)rnd();
        for (UINT y = 0; y < box; y++) memcpy(&model[((size_t)(y0 + y) * size + x0) * bpp], &patch[(size_t)y * box * bpp], (size_t)box * bpp);
        D3D11_BOX b = { x0, y0, 0, x0 + box, y0 + box, 1 };
        QueryPerformanceCounter(&t0);
        ctx->UpdateSubresource(tex.Get(), 0, &b, patch.data(), box * bpp, 0);
        ctx->Flush();
        if (q) { ctx->End(q.Get()); BOOL done = FALSE; while (ctx->GetData(q.Get(), &done, sizeof done, 0) != S_OK || !done) { } }
        QueryPerformanceCounter(&t1);
        if (u >= warmup) ms.push_back((double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart);
    }
    std::sort(ms.begin(), ms.end());
    double sum = 0; for (double x : ms) sum += x;
    if (!ms.empty()) printf("TIME update %ux%u: avg %8.3f ms  median %8.3f  p95 %8.3f  min %8.3f  max %8.3f\n", box, box, sum / (double)ms.size(), ms[ms.size() / 2], ms[(size_t)((double)ms.size() * 0.95)], ms.front(), ms.back());
    // the whole of level 0 through the shader (Load, 1:1)
    D3D11_VIEWPORT vp = { 0, 0, (float)size, (float)size, 0, 1 };
    ID3D11RenderTargetView *rtvs[] = { rtv.Get() }; ID3D11ShaderResourceView *srvs[] = { srv.Get() };
    ctx->OMSetRenderTargets(1, rtvs, nullptr); ctx->RSSetViewports(1, &vp); ctx->VSSetShader(vs.Get(), nullptr, 0); ctx->PSSetShader(ps.Get(), nullptr, 0); ctx->PSSetShaderResources(0, 1, srvs);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->Draw(3, 0);
    ctx->CopyResource(stg.Get(), rt.Get());
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m))) { printf("FAIL readback\n"); return 1; }
    size_t bad = 0, first = (size_t)-1;
    for (UINT y = 0; y < size; y++)
        for (UINT x = 0; x < size; x++) {
            const unsigned char *g = (const unsigned char *)m.pData + (size_t)y * m.RowPitch + (size_t)x * bpp, *e = &model[((size_t)y * size + x) * bpp];
            if (memcmp(g, e, bpp)) { if (first == (size_t)-1) first = (size_t)y * size + x; bad++; }
        }
    ctx->Unmap(stg.Get(), 0);
    if (bad) printf("INFO %zu texel(s) differ from the CPU model, first at (%zu,%zu)\n", bad, first % size, first / size);
    printf("%s upbench: level 0 sampled through a shader equals the CPU model: %zu texel(s) wrong\n", bad ? "FAIL" : "PASS", bad);
    return bad ? 1 : 0;
}
