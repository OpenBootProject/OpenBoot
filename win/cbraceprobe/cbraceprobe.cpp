// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// cbraceprobe.exe - RELATCH: the vec3 constant-buffer load race.  The agx3c back end lowers a 32-bit vec3 load_ubo / load_ssbo (agx3_isel.c, n == 3) to three scalar ld32 of
// components 0..2; when only .z is read, the dead .x / .y loads get the SAME register as the live .z load (all token 8, one wait), so the register can end with .x or .y.
// The probe stores the cbuffer word c (= cb0[0].z) to o[tid]; the address never depends on a cbuffer value (no fault possible).  Each dispatch is its own submission with a read-back.
// Usage: cbraceprobe [--adapter ours|warp|N] [--threads N] [--reps N] [--mode z|y]  (z = the race shape, y = control: one ld64 pair)   exit 0 = no wrong word.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
using Microsoft::WRL::ComPtr;

static const UINT OURS_VENDOR = 0x100473c;
static const char *HLSL_Z =
"cbuffer CB : register(b0) { uint a; uint b; uint c; uint d; };\n"
"RWStructuredBuffer<uint> o : register(u0);\n"
"[numthreads(256, 1, 1)] void main(uint3 t : SV_DispatchThreadID) { o[t.x] = c; }\n";
static const char *HLSL_Y =   // .y only: a vec2 load, one ld64 pair tuple, no scalar split (control)
"cbuffer CB : register(b0) { uint a; uint b; uint c; uint d; };\n"
"RWStructuredBuffer<uint> o : register(u0);\n"
"[numthreads(256, 1, 1)] void main(uint3 t : SV_DispatchThreadID) { o[t.x] = b; }\n";

int main(int argc, char **argv)
{
    std::string pick = "ours", mode = "z";
    UINT threads = 1u << 20, reps = 8;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--adapter") && i + 1 < argc) pick = argv[++i];
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) threads = (UINT)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--reps") && i + 1 < argc) reps = (UINT)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--mode") && i + 1 < argc) mode = argv[++i];
    }
    threads = (threads + 255) / 256 * 256;
    ComPtr<IDXGIFactory1> fac; CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    ComPtr<IDXGIAdapter1> ad;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 d; ad->GetDesc1(&d);
        bool ok = pick == "ours" ? d.VendorId == OURS_VENDOR : pick == "warp" ? (d.VendorId == 0x1414 && d.DeviceId == 0x8c) : (UINT)atoi(pick.c_str()) == i;
        if (ok) { wprintf(L"adapter %u: %s vendor 0x%x\n", i, d.Description, d.VendorId); break; }
        ad.Reset();
    }
    if (!ad) { printf("FAIL no adapter %s\n", pick.c_str()); return 2; }
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, &fl, 1, D3D11_SDK_VERSION, &dev, NULL, &ctx);
    if (FAILED(hr)) { printf("FAIL device 0x%08lx\n", hr); return 2; }
    const char *src = mode == "y" ? HLSL_Y : HLSL_Z;
    const UINT want_i = mode == "y" ? 1 : 2;
    ComPtr<ID3DBlob> code, err;
    hr = D3DCompile(src, strlen(src), "cbrace", NULL, NULL, "main", "cs_5_0", 0, 0, &code, &err);
    if (FAILED(hr)) { printf("FAIL compile %s\n", err ? (const char *)err->GetBufferPointer() : ""); return 2; }
    ComPtr<ID3D11ComputeShader> cs;
    if (FAILED(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), NULL, &cs))) { printf("FAIL cs\n"); return 2; }
    const UINT cbv[4] = {0xAAAA0001u, 0xBBBB0002u, 0xCCCC0003u, 0xDDDD0004u};
    D3D11_BUFFER_DESC bd = {}; bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA sd = {cbv, 0, 0};
    ComPtr<ID3D11Buffer> cb; dev->CreateBuffer(&bd, &sd, &cb);
    bd = {}; bd.ByteWidth = threads * 4; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS; bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; bd.StructureByteStride = 4;
    ComPtr<ID3D11Buffer> ob; dev->CreateBuffer(&bd, NULL, &ob);
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {}; ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = threads;
    ComPtr<ID3D11UnorderedAccessView> uav; dev->CreateUnorderedAccessView(ob.Get(), &ud, &uav);
    bd = {}; bd.ByteWidth = threads * 4; bd.Usage = D3D11_USAGE_STAGING; bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Buffer> stg; dev->CreateBuffer(&bd, NULL, &stg);
    const UINT want = cbv[want_i];
    unsigned long long total_bad = 0, hist[6] = {0};
    for (UINT r = 0; r < reps; r++) {
        const UINT zero[4] = {0, 0, 0, 0};
        ctx->ClearUnorderedAccessViewUint(uav.Get(), zero);
        ctx->CSSetShader(cs.Get(), NULL, 0);
        ctx->CSSetConstantBuffers(0, 1, cb.GetAddressOf());
        ctx->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), NULL);
        ctx->Dispatch(threads / 256, 1, 1);
        ctx->CopyResource(stg.Get(), ob.Get());
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m))) { printf("FAIL map rep %u\n", r); return 2; }
        const UINT *p = (const UINT *)m.pData;
        UINT bad = 0, first = ~0u;
        for (UINT i = 0; i < threads; i++)
            if (p[i] != want) {
                bad++; if (first == ~0u) first = i;
                hist[p[i] == cbv[0] ? 0 : p[i] == cbv[1] ? 1 : p[i] == cbv[2] ? 2 : p[i] == cbv[3] ? 3 : p[i] == 0 ? 4 : 5]++;
            }
        printf("rep %u: %u of %u words wrong (first %d: 0x%08x)\n", r, bad, threads, first == ~0u ? -1 : (int)first, first == ~0u ? 0 : p[first]);
        ctx->Unmap(stg.Get(), 0);
        total_bad += bad;
    }
    printf("histogram of wrong words: a(.x)=%llu b(.y)=%llu c(.z)=%llu d(.w)=%llu zero=%llu other=%llu\n", hist[0], hist[1], hist[2], hist[3], hist[4], hist[5]);
    printf("%s mode %s: %llu wrong words in %u reps of %u threads\n", total_bad ? "FAIL" : "PASS", mode.c_str(), total_bad, reps, threads);
    fflush(stdout);
    return total_bad ? 1 : 0;
}
