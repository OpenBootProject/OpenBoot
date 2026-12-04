// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// dwmprobe.exe - replays dwmcore's hardware D3D11 device bring-up on one adapter, step by step, without DWM (D3D11-PATH.md "DWM").
// Source of every step: dwmcore.dll 10.0.28000.3501 arm64 + PDB (CD3DDevice::GetAdapterInfo rva 0x2885c0, CreateD3D11Device 0x287da0, Init 0x288a70, GatherSupportedTextureFormats 0x2883e0,
// CheckTextureFormatSupported 0x1819e8, InitSystemDevice 0x285030, EnsureCrossAdapterFence 0x2882f8, OpenSharedTexture 0x185010).
// Usage: dwmprobe [--adapter ours|warp|N] [--expect-native]   --expect-native (D3D11-UMD.md U0): d3d11on12.dll loaded after D3D11CreateDevice is a FAIL (the DX11 slot must be our native D3D11 UMD).  exit 0 = every step DWM fails fast on passed.
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <stdio.h>
#include <string>
using Microsoft::WRL::ComPtr;

static const UINT OURS_VENDOR = 0x100473c;
static int g_fail = 0;
static void step(const char *name, HRESULT hr, const char *why_needed)
{
    printf("%s %s: 0x%08lx  (%s)\n", SUCCEEDED(hr) ? "PASS" : "FAIL", name, (unsigned long)hr, why_needed);
    if (FAILED(hr)) g_fail++;
}

int main(int argc, char **argv)
{
    std::string pick = "ours"; bool expect_native = false;
    for (int i = 1; i < argc; i++) { std::string a = argv[i]; if (a == "--adapter" && i + 1 < argc) pick = argv[++i]; else if (a == "--expect-native") expect_native = true; else { printf("usage: dwmprobe [--adapter ours|warp|N] [--expect-native]\n"); return 2; } }
    ComPtr<IDXGIFactory1> fac;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&fac))) { printf("FAIL CreateDXGIFactory1\n"); return 2; }    // dwmcore imports CreateDXGIFactory1 only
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
    printf("dwmprobe: adapter \"%ls\" vendor 0x%x device 0x%x luid %08lx:%08lx\n", desc.Description, desc.VendorId, desc.DeviceId, (unsigned long)desc.AdapterLuid.HighPart, desc.AdapterLuid.LowPart);

    // 1. GetAdapterInfo: the feature-level ceiling.  CheckInterfaceSupport(ID3D10Device1) S_OK -> 12_1; else (ID3D10Device) S_OK -> 10_0; else 9_3.
    LARGE_INTEGER umdv = {};
    HRESULT h101 = ad->CheckInterfaceSupport(__uuidof(ID3D10Device1), &umdv);
    printf("%s CheckInterfaceSupport(ID3D10Device1): 0x%08lx umd version %u.%u.%u.%u  (dwmcore's FL ceiling: S_OK = 12_1, else 10_0; needs a DX10-slot UMD that takes FL 10_1)\n", SUCCEEDED(h101) ? "PASS" : "FAIL",
           (unsigned long)h101, HIWORD(umdv.HighPart), LOWORD(umdv.HighPart), HIWORD(umdv.LowPart), LOWORD(umdv.LowPart));
    if (FAILED(h101)) g_fail++;
    HRESULT h10 = ad->CheckInterfaceSupport(__uuidof(ID3D10Device), nullptr);
    printf("INFO CheckInterfaceSupport(ID3D10Device): 0x%08lx\n", (unsigned long)h10);
    D3D_FEATURE_LEVEL ceiling = SUCCEEDED(h101) ? D3D_FEATURE_LEVEL_12_1 : SUCCEEDED(h10) ? D3D_FEATURE_LEVEL_10_0 : D3D_FEATURE_LEVEL_9_3;
    static const D3D_FEATURE_LEVEL all[] = { D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
                                             D3D_FEATURE_LEVEL_9_3, D3D_FEATURE_LEVEL_9_2, D3D_FEATURE_LEVEL_9_1 };
    UINT first = 0; while (first < 9 && all[first] > ceiling) first++;
    printf("INFO DWM's feature-level list: 0x%x .. 0x9100 (%u levels)\n", (unsigned)all[first], 9 - first);

    // 2. CreateD3D11Device: D3D11CreateDevice(adapter, UNKNOWN, NULL, 0xa9 (| 0x1000 with increased-priority privileges), levels, SDK 7), then QI ID3D11Device1.
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx; D3D_FEATURE_LEVEL got = (D3D_FEATURE_LEVEL)0;
    const UINT flags = D3D11_CREATE_DEVICE_SINGLETHREADED | D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS | D3D11_CREATE_DEVICE_BGRA_SUPPORT |
                       D3D11_CREATE_DEVICE_PREVENT_ALTERING_LAYER_SETTINGS_FROM_REGISTRY;   // 0xa9
    HRESULT hr = D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, all + first, 9 - first, D3D11_SDK_VERSION, &dev, &got, &ctx);
    printf("%s D3D11CreateDevice(flags 0x%x): 0x%08lx feature level 0x%x  (0x889800b0 in dwmcore when it fails)\n", SUCCEEDED(hr) ? "PASS" : "FAIL", flags, (unsigned long)hr, (unsigned)got);
    if (FAILED(hr)) { g_fail++; printf("dwmprobe: %d failed step(s)\n", g_fail); return 1; }
    {
        HMODULE m = GetModuleHandleW(L"d3d11on12.dll");
        if (expect_native) { printf("%s d3d11on12.dll %s  (--expect-native: the device must be our native D3D11 UMD)\n", m ? "FAIL" : "PASS", m ? "loaded" : "NOT loaded"); if (m) g_fail++; }
        else printf("INFO d3d11on12.dll %s\n", m ? "loaded (the device is D3D11On12 over the D3D12 UMD)" : "NOT loaded");
    }
    ComPtr<ID3D11Device1> dev1; step("QueryInterface(ID3D11Device1)", dev.As(&dev1), "CreateD3D11Device line 0x142");
    ComPtr<IDXGIDevice3> dxgi3; step("QueryInterface(IDXGIDevice3)", dev.As(&dxgi3), "CD2DContext::InitializeD2D takes IDXGIDevice3");

    // 3. GatherSupportedTextureFormats: R8G8B8A8_UNORM, B8G8R8A8_UNORM, B8G8R8X8_UNORM must each have TEXTURE2D | SHADER_SAMPLE | BLENDABLE (0x8220), else fail fast (lines 0x2fa / 0x304 / 0x317)
    struct { DXGI_FORMAT f; const char *n; bool required; } fmts[] = {
        { DXGI_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM", true }, { DXGI_FORMAT_B8G8R8A8_UNORM, "B8G8R8A8_UNORM", true }, { DXGI_FORMAT_B8G8R8X8_UNORM, "B8G8R8X8_UNORM", true },
        { DXGI_FORMAT_R8_UNORM, "R8_UNORM", false }, { DXGI_FORMAT_A8_UNORM, "A8_UNORM", false }, { DXGI_FORMAT_R32G32B32A32_FLOAT, "R32G32B32A32_FLOAT", false },
        { DXGI_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16_FLOAT", false }, { DXGI_FORMAT_R16G16B16A16_UNORM, "R16G16B16A16_UNORM", false }, { DXGI_FORMAT_R10G10B10A2_UNORM, "R10G10B10A2_UNORM", false },
        { DXGI_FORMAT_R9G9B9E5_SHAREDEXP, "R9G9B9E5_SHAREDEXP", false },
    };
    for (auto &f : fmts) {
        UINT s = 0; HRESULT fh = dev->CheckFormatSupport(f.f, &s);
        bool ok = SUCCEEDED(fh) && (s & 0x8220) == 0x8220;
        printf("%s CheckFormatSupport(%s): 0x%08lx support 0x%08x%s\n", ok ? "PASS" : f.required ? "FAIL" : "INFO", f.n, (unsigned long)fh, s, f.required ? "  (required by dwmcore: TEXTURE2D|SHADER_SAMPLE|BLENDABLE)" : "  (optional)");
        if (!ok && f.required) g_fail++;
    }

    // 4. InitSystemDevice / EnsureCrossAdapterFence: shared fences (ID3D11Device5::CreateFence + CreateSharedHandle)
    ComPtr<ID3D11Device5> dev5; step("QueryInterface(ID3D11Device5)", dev.As(&dev5), "CreateSharedHandleFence");
    if (dev5) {
        // InitSystemDevice: NON_MONITORED unless the adapter's DXGI_ADAPTER_DESC flags (CD3DDevice +0x3b8) have bit 3 = DXGI_ADAPTER_FLAG3_SUPPORT_MONITORED_FENCES; CreateSharedHandleFence ORs SHARED in
        UINT aflags = 0; { ComPtr<IDXGIAdapter4> a4; DXGI_ADAPTER_DESC3 d3 = {}; if (SUCCEEDED(ad.As(&a4)) && SUCCEEDED(a4->GetDesc3(&d3))) aflags = (UINT)d3.Flags; }
        const bool monitored = (aflags & DXGI_ADAPTER_FLAG3_SUPPORT_MONITORED_FENCES) != 0;
        printf("INFO adapter flags 0x%x: %s\n", aflags, monitored ? "SUPPORT_MONITORED_FENCES (DWM makes a monitored shared fence)" : "no monitored fences (DWM makes a NON_MONITORED shared fence)");
        const D3D11_FENCE_FLAG ff[2] = { (D3D11_FENCE_FLAG)(D3D11_FENCE_FLAG_SHARED | (monitored ? 0 : D3D11_FENCE_FLAG_NON_MONITORED)), (D3D11_FENCE_FLAG)(D3D11_FENCE_FLAG_SHARED | D3D11_FENCE_FLAG_SHARED_CROSS_ADAPTER) };
        const char *fn[2] = { monitored ? "CreateFence(SHARED) + CreateSharedHandle" : "CreateFence(SHARED|NON_MONITORED) + CreateSharedHandle", "CreateFence(SHARED|SHARED_CROSS_ADAPTER) + CreateSharedHandle" };
        const char *fw[2] = { "InitSystemDevice line 0xbd", "EnsureCrossAdapterFence line 0x1e9 (WDDM >= 2.0)" };
        for (int i = 0; i < 2; i++) {
            ComPtr<ID3D11Fence> fence; HANDLE sh = nullptr;
            HRESULT fh = dev5->CreateFence(0, ff[i], __uuidof(ID3D11Fence), (void **)&fence);
            if (SUCCEEDED(fh)) fh = fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &sh);
            step(fn[i], fh, fw[i]);
            if (sh) CloseHandle(sh);
        }
    }

    // 5. OpenSharedTexture: an application surface (B8G8R8A8, render target + shader resource, NT handle) opened by a second device the way DWM opens it (OpenSharedResource1)
    {
        D3D11_TEXTURE2D_DESC td = {}; td.Width = 256; td.Height = 128; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE; td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
        ComPtr<ID3D11Texture2D> app; HANDLE sh = nullptr;
        HRESULT th = dev->CreateTexture2D(&td, nullptr, &app);
        step("CreateTexture2D(B8G8R8A8 RT|SRV, SHARED_NTHANDLE)", th, "an application window surface");
        ComPtr<IDXGIResource1> r1;
        if (SUCCEEDED(th)) { th = app.As(&r1); if (SUCCEEDED(th)) th = r1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &sh); step("IDXGIResource1::CreateSharedHandle", th, "the handle DComp passes to DWM"); }
        if (sh) {
            ComPtr<ID3D11Device> d2; ComPtr<ID3D11DeviceContext> c2; D3D_FEATURE_LEVEL g2;
            HRESULT h2 = D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, all + first, 9 - first, D3D11_SDK_VERSION, &d2, &g2, &c2);
            step("second D3D11CreateDevice (DWM's own device)", h2, "the opener");
            ComPtr<ID3D11Device1> d21;
            if (SUCCEEDED(h2) && SUCCEEDED(d2.As(&d21))) {
                ComPtr<ID3D11Texture2D> opened;
                HRESULT oh = d21->OpenSharedResource1(sh, __uuidof(ID3D11Texture2D), (void **)&opened);
                step("OpenSharedResource1(NT handle)", oh, "CD3DDevice::OpenSharedTexture line 0x730");
                if (SUCCEEDED(oh)) {
                    ComPtr<ID3D11ShaderResourceView> srv;
                    step("CreateShaderResourceView(opened surface)", d2->CreateShaderResourceView(opened.Get(), nullptr, &srv), "DWM samples every window surface; a rendered (compressed) target is refused by agxumd today");
                }
            }
            CloseHandle(sh);
        }
    }
    printf("dwmprobe: %d failed step(s)\n", g_fail);
    return g_fail ? 1 : 0;
}
