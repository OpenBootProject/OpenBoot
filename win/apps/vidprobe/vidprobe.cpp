// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// vidprobe.exe - what Chromium / Edge asks of the D3D11 video side on one adapter (VIDEO.md step 2): D3D11CreateDevice with D3D11_CREATE_DEVICE_VIDEO_SUPPORT, ID3D11VideoDevice, the decoder
// profiles, the video processor enumerator of a 1920x1080@60 NV12 stream (Chromium's overlay / swap-chain presenter check), CheckVideoProcessorFormat, and one VideoProcessorBlt each of
// BGRA -> BGRA (2x scale) and NV12 -> BGRA with the result read back and compared.  Plus the format answers Edge / ANGLE care about (R8, R8G8, R16G16B16A16_FLOAT, D24S8, BGRA MSAA).
// --11on12: the device is D3D11On12CreateDevice over a D3D12 device of the adapter (what d3d11.dll does for our adapter inside D3D11CreateDevice; on WARP it is the only way to reach the
// TranslationLayer video path, because WARP's own D3D11 driver has no video DDI and answers VIDEO_SUPPORT with DXGI_ERROR_UNSUPPORTED).
// Usage: vidprobe [--adapter ours|warp|N] [--11on12]   exit 0 = every PASS line passed (INFO lines are answers, not gates).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11_1.h>
#include <d3d12.h>
#include <d3d11on12.h>
#include <d3d12video.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <string>
#include <vector>
using Microsoft::WRL::ComPtr;

static const UINT OURS_VENDOR = 0x100473c;
static int g_fail;
#define GATE(ok, ...) do { bool _ok = (ok); printf("%s ", _ok ? "PASS" : "FAIL"); printf(__VA_ARGS__); printf("\n"); if (!_ok) g_fail++; } while (0)

static bool readback(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *t, UINT w, UINT h, std::vector<unsigned char> &out)
{
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> st;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &st))) return false;
    ctx->CopyResource(st.Get(), t);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    out.resize((size_t)w * h * 4);
    for (UINT y = 0; y < h; y++) memcpy(&out[(size_t)y * w * 4], (const unsigned char *)m.pData + (size_t)y * m.RowPitch, (size_t)w * 4);
    ctx->Unmap(st.Get(), 0);
    return true;
}

static bool blt(ID3D11VideoDevice *vd, ID3D11VideoContext *vc, ID3D11VideoProcessorEnumerator *en, ID3D11VideoProcessor *vp, ID3D11Texture2D *in, ID3D11Texture2D *out, RECT src, RECT dst, HRESULT *phr)
{
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv = {}; iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov = {}; ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorInputView> inv; ComPtr<ID3D11VideoProcessorOutputView> outv;
    HRESULT hr = vd->CreateVideoProcessorInputView(in, en, &iv, &inv);
    if (SUCCEEDED(hr)) hr = vd->CreateVideoProcessorOutputView(out, en, &ov, &outv);
    if (SUCCEEDED(hr)) {
        vc->VideoProcessorSetStreamSourceRect(vp, 0, TRUE, &src);
        vc->VideoProcessorSetStreamDestRect(vp, 0, TRUE, &dst);
        vc->VideoProcessorSetStreamFrameFormat(vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        D3D11_VIDEO_PROCESSOR_STREAM s = {}; s.Enable = TRUE; s.pInputSurface = inv.Get();
        hr = vc->VideoProcessorBlt(vp, outv.Get(), 0, 1, &s);
    }
    *phr = hr;
    return SUCCEEDED(hr);
}

int main(int argc, char **argv)
{
    std::string pick = "ours";
    bool on12 = false, matrix = false;
    UINT enW = 1920, enH = 1080, inBind = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    for (int i = 1; i < argc; i++) { std::string a = argv[i]; if (a == "--adapter" && i + 1 < argc) pick = argv[++i]; else if (a == "--11on12") on12 = true; else if (a == "--nv12matrix") matrix = true;
        else if (a == "--enum" && i + 1 < argc) { char *e = nullptr; enW = (UINT)strtoul(argv[++i], &e, 10); if (e && *e) enH = (UINT)strtoul(e + 1, nullptr, 10); } else if (a == "--inbind" && i + 1 < argc) inBind = (UINT)strtoul(argv[++i], nullptr, 0);
        else { printf("usage: vidprobe [--adapter ours|warp|N] [--11on12] [--enum WxH] [--inbind 0xN]\n"); return 2; } }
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
    printf("vidprobe: adapter \"%ls\" vendor 0x%x device 0x%x\n", desc.Description, desc.VendorId, desc.DeviceId);

    // 1. the device Chromium's GPU process makes: BGRA_SUPPORT | VIDEO_SUPPORT, FL 11_1 .. 9_3 (the flag trap of VIDEO.md 1.1: without a video DDI this call fails)
    static const D3D_FEATURE_LEVEL fl[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_3 };
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx; D3D_FEATURE_LEVEL got = (D3D_FEATURE_LEVEL)0;
    HRESULT hr;
    if (on12) {
        ComPtr<ID3D12Device> d12; ComPtr<ID3D12CommandQueue> q12;
        hr = D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&d12);
        if (SUCCEEDED(hr)) { D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT; hr = d12->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&q12); }
        if (SUCCEEDED(hr)) {   // what TranslationLayer VideoDevice::Initialize needs first: ID3D12VideoDevice on the D3D12 device (the runtime exposes it when the UMD offers the extended feature VIDEO)
            ComPtr<ID3D12VideoDevice> v12;
            HRESULT hv = d12.As(&v12);
            D3D12_FEATURE_DATA_VIDEO_PROCESS_MAX_INPUT_STREAMS mi = {};
            D3D12_FEATURE_DATA_VIDEO_DECODE_PROFILE_COUNT pc = {};
            HRESULT hm = SUCCEEDED(hv) ? v12->CheckFeatureSupport(D3D12_FEATURE_VIDEO_PROCESS_MAX_INPUT_STREAMS, &mi, sizeof mi) : hv;
            HRESULT hp = SUCCEEDED(hv) ? v12->CheckFeatureSupport(D3D12_FEATURE_VIDEO_DECODE_PROFILE_COUNT, &pc, sizeof pc) : hv;
            printf("INFO D3D12: QueryInterface(ID3D12VideoDevice) 0x%08lx, VIDEO_PROCESS_MAX_INPUT_STREAMS 0x%08lx = %u, VIDEO_DECODE_PROFILE_COUNT 0x%08lx = %u\n", (unsigned long)hv, (unsigned long)hm,
                   mi.MaxInputStreams, (unsigned long)hp, pc.ProfileCount);
            D3D12_COMMAND_QUEUE_DESC vq = {}; vq.Type = D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS;
            ComPtr<ID3D12CommandQueue> vpq;
            printf("INFO D3D12: CreateCommandQueue(VIDEO_PROCESS) 0x%08lx\n", (unsigned long)d12->CreateCommandQueue(&vq, __uuidof(ID3D12CommandQueue), (void **)&vpq));
            vq.Type = D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE;
            ComPtr<ID3D12CommandQueue> vdq;
            printf("INFO D3D12: CreateCommandQueue(VIDEO_DECODE) 0x%08lx\n", (unsigned long)d12->CreateCommandQueue(&vq, __uuidof(ID3D12CommandQueue), (void **)&vdq));
        }
        if (SUCCEEDED(hr)) {
            IUnknown *qs[] = { q12.Get() };
            hr = D3D11On12CreateDevice(d12.Get(), D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, fl, 5, qs, 1, 0, &dev, &ctx, &got);
        }
        GATE(SUCCEEDED(hr), "D3D11On12CreateDevice(BGRA_SUPPORT | VIDEO_SUPPORT): 0x%08lx feature level 0x%x", (unsigned long)hr, (unsigned)got);
    } else {
        hr = D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, fl, 5, D3D11_SDK_VERSION, &dev, &got, &ctx);
        GATE(SUCCEEDED(hr), "D3D11CreateDevice(BGRA_SUPPORT | VIDEO_SUPPORT): 0x%08lx feature level 0x%x", (unsigned long)hr, (unsigned)got);
    }
    if (FAILED(hr)) { printf("SUMMARY vidprobe: %d failed\n", g_fail); return 1; }

    // 2. the formats of Edge / ANGLE beyond DWM's (answers, not gates: VIDEO.md step 1 b)
    struct { DXGI_FORMAT f; const char *n; } fmts[] = { { DXGI_FORMAT_R8_UNORM, "R8_UNORM" }, { DXGI_FORMAT_R8G8_UNORM, "R8G8_UNORM" }, { DXGI_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16_FLOAT" },
                                                        { DXGI_FORMAT_D24_UNORM_S8_UINT, "D24_UNORM_S8_UINT" }, { DXGI_FORMAT_B8G8R8A8_UNORM, "B8G8R8A8_UNORM" }, { DXGI_FORMAT_NV12, "NV12" } };
    for (auto &f : fmts) {
        UINT s = 0, q4 = 0;
        dev->CheckFormatSupport(f.f, &s);
        dev->CheckMultisampleQualityLevels(f.f, 4, &q4);
        printf("INFO format %-20s support 0x%08x: rt %u blend %u sample %u depth %u vp-in %u vp-out %u, 4x MSAA quality levels %u\n", f.n, s, !!(s & D3D11_FORMAT_SUPPORT_RENDER_TARGET),
               !!(s & D3D11_FORMAT_SUPPORT_BLENDABLE), !!(s & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE), !!(s & D3D11_FORMAT_SUPPORT_DEPTH_STENCIL), !!(s & D3D11_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT),
               !!(s & D3D11_FORMAT_SUPPORT_VIDEO_PROCESSOR_OUTPUT), q4);
    }

    // 3. ID3D11VideoDevice and its decoder profiles (Chromium's supported_profile_helpers)
    ComPtr<ID3D11VideoDevice> vd; ComPtr<ID3D11VideoContext> vc;
    hr = dev.As(&vd);
    GATE(SUCCEEDED(hr), "QueryInterface(ID3D11VideoDevice): 0x%08lx", (unsigned long)hr);
    if (FAILED(hr) || FAILED(ctx.As(&vc))) { printf("SUMMARY vidprobe: %d failed\n", g_fail + 1); return 1; }
    UINT np = vd->GetVideoDecoderProfileCount();
    printf("INFO decoder profiles: %u%s\n", np, np ? "" : " (no hardware decode: Chromium decodes in software)");
    for (UINT i = 0; i < np && i < 32; i++) { GUID g; if (SUCCEEDED(vd->GetVideoDecoderProfile(i, &g))) printf("INFO   profile %u {%08lx-%04x-%04x}\n", i, g.Data1, g.Data2, g.Data3); }
    ComPtr<ID3D11VideoDevice1> vd1;
    printf("INFO ID3D11VideoDevice1: %s (Chromium's overlay check needs it)\n", SUCCEEDED(vd.As(&vd1)) ? "yes" : "no");

    if (matrix) {                       // which NV12 texture shapes the runtime lets through to the UMD (ffmpeg d3d11va pools): bind x array x size
        const UINT binds[] = { 0, D3D11_BIND_SHADER_RESOURCE, D3D11_BIND_RENDER_TARGET, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0x200, 0x200 | D3D11_BIND_SHADER_RESOURCE, 0x400, 0x400 | D3D11_BIND_RENDER_TARGET, 0x600 };
        const UINT arrays[] = { 1, 4 };
        for (UINT b : binds) for (UINT n : arrays) {
            D3D11_TEXTURE2D_DESC td = {}; td.Width = 64; td.Height = 64; td.MipLevels = 1; td.ArraySize = n; td.Format = DXGI_FORMAT_NV12; td.SampleDesc.Count = 1; td.BindFlags = b;
            ComPtr<ID3D11Texture2D> t; HRESULT r = dev->CreateTexture2D(&td, nullptr, &t);
            printf("INFO NV12 64x64 bind 0x%03x array %u: 0x%08lx\n", b, n, (unsigned long)r);
        }
    }
    // 4. the enumerator of Chromium's overlay / swap-chain presenter check: 1920x1080 @ 60 progressive
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd = {};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE; cd.InputFrameRate = { 60, 1 }; cd.InputWidth = enW; cd.InputHeight = enH; cd.OutputFrameRate = { 60, 1 }; cd.OutputWidth = enW; cd.OutputHeight = enH;
    cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    ComPtr<ID3D11VideoProcessorEnumerator> en;
    hr = vd->CreateVideoProcessorEnumerator(&cd, &en);
    GATE(SUCCEEDED(hr), "CreateVideoProcessorEnumerator(1920x1080@60): 0x%08lx", (unsigned long)hr);
    if (FAILED(hr)) { printf("SUMMARY vidprobe: %d failed\n", g_fail); return 1; }
    D3D11_VIDEO_PROCESSOR_CAPS caps = {};
    en->GetVideoProcessorCaps(&caps);
    printf("INFO processor caps: rate conversion caps count %u, max input streams %u, max stream states %u, feature caps 0x%x, device caps 0x%x\n", caps.RateConversionCapsCount, caps.MaxInputStreams,
           caps.MaxStreamStates, caps.FeatureCaps, caps.DeviceCaps);
    struct { DXGI_FORMAT f; const char *n; } vf[] = { { DXGI_FORMAT_NV12, "NV12" }, { DXGI_FORMAT_YUY2, "YUY2" }, { DXGI_FORMAT_B8G8R8A8_UNORM, "B8G8R8A8" }, { DXGI_FORMAT_R10G10B10A2_UNORM, "R10G10B10A2" }, { DXGI_FORMAT_P010, "P010" } };
    for (auto &f : vf) { UINT s = 0; en->CheckVideoProcessorFormat(f.f, &s); printf("INFO CheckVideoProcessorFormat(%s): input %u output %u\n", f.n, !!(s & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT), !!(s & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)); }
    ComPtr<ID3D11VideoProcessor> vp;
    hr = vd->CreateVideoProcessor(en.Get(), 0, &vp);
    GATE(SUCCEEDED(hr), "CreateVideoProcessor: 0x%08lx", (unsigned long)hr);
    if (FAILED(hr)) { printf("SUMMARY vidprobe: %d failed\n", g_fail); return 1; }

    // 5. BGRA 64x64 -> BGRA 128x128 render target (2x, nearest or linear: compared with a tolerance on a constant-colour 4x4 block pattern so either filter gives the same inside each block)
    {
        const UINT w = 64, h = 64;
        std::vector<unsigned char> px((size_t)w * h * 4);
        for (UINT y = 0; y < h; y++) for (UINT x = 0; x < w; x++) { unsigned char *p = &px[((size_t)y * w + x) * 4]; UINT b = (y / 8) * 8 + x / 8; p[0] = (unsigned char)(b * 4); p[1] = (unsigned char)(255 - b * 3); p[2] = (unsigned char)(b * 7); p[3] = 255; }
        D3D11_TEXTURE2D_DESC td = {}; td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1; td.BindFlags = inBind;
        D3D11_SUBRESOURCE_DATA sd = { px.data(), w * 4, 0 };
        ComPtr<ID3D11Texture2D> in, out;
        HRESULT h1 = dev->CreateTexture2D(&td, &sd, &in);
        td.Width = 2 * w; td.Height = 2 * h; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        HRESULT h2 = dev->CreateTexture2D(&td, nullptr, &out);
        RECT s = { 0, 0, (LONG)w, (LONG)h }, d = { 0, 0, (LONG)(2 * w), (LONG)(2 * h) };
        HRESULT hb = E_FAIL;
        bool ok = SUCCEEDED(h1) && SUCCEEDED(h2) && blt(vd.Get(), vc.Get(), en.Get(), vp.Get(), in.Get(), out.Get(), s, d, &hb);
        std::vector<unsigned char> o;
        int bad = -1;
        if (ok && readback(dev.Get(), ctx.Get(), out.Get(), 2 * w, 2 * h, o)) {
            bad = 0;
            for (UINT y = 0; y < 2 * h; y++) for (UINT x = 0; x < 2 * w; x++) {
                if ((x % 16) < 2 || (x % 16) > 13 || (y % 16) < 2 || (y % 16) > 13) continue;    // block edges: the filter may blend there
                const unsigned char *p = &o[((size_t)y * 2 * w + x) * 4], *e = &px[((size_t)(y / 2) * w + x / 2) * 4];
                for (int c = 0; c < 3; c++) if (abs(p[c] - e[c]) > 2) { bad++; break; }
            }
        }
        GATE(ok && bad == 0, "VideoProcessorBlt BGRA 64x64 -> BGRA 128x128: create 0x%08lx / 0x%08lx, blt 0x%08lx, %d pixel(s) off", (unsigned long)h1, (unsigned long)h2, (unsigned long)hb, bad);
    }

    // 6. NV12 64x64 (constant Y / Cb / Cr per 8x8 block) -> BGRA 64x64 render target, BT.709 studio -> RGB full (the D3D11 defaults: YCbCr 709 for HD content is set explicitly)
    {
        const UINT w = 64, h = 64;
        std::vector<unsigned char> nv((size_t)w * h * 3 / 2);
        for (UINT y = 0; y < h; y++) for (UINT x = 0; x < w; x++) nv[(size_t)y * w + x] = (unsigned char)(32 + ((y / 8) * 8 + x / 8) * 3);
        for (UINT y = 0; y < h / 2; y++) for (UINT x = 0; x < w / 2; x++) { nv[(size_t)w * h + (size_t)y * w + x * 2] = (unsigned char)(96 + (x / 4) * 8); nv[(size_t)w * h + (size_t)y * w + x * 2 + 1] = (unsigned char)(160 - (y / 4) * 6); }
        D3D11_TEXTURE2D_DESC td = {}; td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_NV12; td.SampleDesc.Count = 1; td.BindFlags = inBind;
        D3D11_SUBRESOURCE_DATA sd = { nv.data(), w, 0 };
        ComPtr<ID3D11Texture2D> in, out;
        HRESULT h1 = dev->CreateTexture2D(&td, &sd, &in);
        if (FAILED(h1)) { td.BindFlags = 0; h1 = dev->CreateTexture2D(&td, &sd, &in); }
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        HRESULT h2 = dev->CreateTexture2D(&td, nullptr, &out);
        if (SUCCEEDED(h1)) {                    // the plain copy of the NV12 input to a STAGING NV12 first: does the creation data read back (no video processor involved)?
            D3D11_TEXTURE2D_DESC sd2 = {}; sd2.Width = w; sd2.Height = h; sd2.MipLevels = 1; sd2.ArraySize = 1; sd2.Format = DXGI_FORMAT_NV12; sd2.SampleDesc.Count = 1; sd2.Usage = D3D11_USAGE_STAGING; sd2.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> stg; D3D11_MAPPED_SUBRESOURCE m2;
            if (SUCCEEDED(dev->CreateTexture2D(&sd2, nullptr, &stg))) {
                ctx->CopyResource(stg.Get(), in.Get());
                if (SUCCEEDED(ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m2))) {
                    const unsigned char *Y = (const unsigned char *)m2.pData; int badY = 0, badC = 0;
                    for (UINT y = 0; y < h; y++) for (UINT x = 0; x < w; x++) if (Y[(size_t)y * m2.RowPitch + x] != nv[(size_t)y * w + x]) badY++;
                    const unsigned char *C = Y + (size_t)m2.RowPitch * h;
                    for (UINT y = 0; y < h / 2; y++) for (UINT x = 0; x < w; x++) if (C[(size_t)y * m2.RowPitch + x] != nv[(size_t)w * h + (size_t)y * w + x]) badC++;
                    printf("INFO NV12 create-data readback (copy, no VP): luma bytes off %d, chroma bytes off %d, rowpitch %u; Y[0..3] %u %u %u %u want %u %u %u %u\n", badY, badC, m2.RowPitch, Y[0], Y[1], Y[2], Y[3], nv[0], nv[1], nv[2], nv[3]);
                    ctx->Unmap(stg.Get(), 0);
                }
            }
        }
        ComPtr<ID3D11VideoContext1> vc1;
        if (SUCCEEDED(vc.As(&vc1))) {
            vc1->VideoProcessorSetStreamColorSpace1(vp.Get(), 0, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
            vc1->VideoProcessorSetOutputColorSpace1(vp.Get(), DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        } else {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs = {}; cs.YCbCr_Matrix = 1; cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            vc->VideoProcessorSetStreamColorSpace(vp.Get(), 0, &cs);
        }
        RECT r = { 0, 0, (LONG)w, (LONG)h };
        HRESULT hb = E_FAIL;
        bool ok = SUCCEEDED(h1) && SUCCEEDED(h2) && blt(vd.Get(), vc.Get(), en.Get(), vp.Get(), in.Get(), out.Get(), r, r, &hb);
        std::vector<unsigned char> o;
        int bad = -1;
        if (ok && readback(dev.Get(), ctx.Get(), out.Get(), w, h, o)) {
            bad = 0;
            for (UINT y = 0; y < h; y++) for (UINT x = 0; x < w; x++) {
                if ((x % 8) < 2 || (x % 8) > 5 || (y % 8) < 2 || (y % 8) > 5) continue;           // chroma upsampling may blend at block edges
                const double Y = (nv[(size_t)y * w + x] - 16) * 255.0 / 219.0, U = (nv[(size_t)w * h + (size_t)(y / 2) * w + (x / 2) * 2] - 128) * 255.0 / 224.0,
                             V = (nv[(size_t)w * h + (size_t)(y / 2) * w + (x / 2) * 2 + 1] - 128) * 255.0 / 224.0;
                const double rgb[3] = { Y + 1.5748 * V, Y - 0.187324 * U - 0.468124 * V, Y + 1.8556 * U };
                const unsigned char *p = &o[((size_t)y * w + x) * 4];
                for (int c = 0; c < 3; c++) { double e = rgb[c] < 0 ? 0 : rgb[c] > 255 ? 255 : rgb[c]; if (abs((int)p[2 - c] - (int)(e + 0.5)) > 3) { if (bad < 6) printf("INFO nv12->bgra mismatch (%u,%u) got %u %u %u want %.0f %.0f %.0f  Y %u U %u V %u\n", x, y, p[2], p[1], p[0], rgb[0], rgb[1], rgb[2], nv[(size_t)y * w + x], nv[(size_t)w * h + (size_t)(y / 2) * w + (x / 2) * 2], nv[(size_t)w * h + (size_t)(y / 2) * w + (x / 2) * 2 + 1]); bad++; break; } }
            }
        }
        GATE(ok && bad == 0, "VideoProcessorBlt NV12 64x64 (BT.709 studio) -> BGRA 64x64: create 0x%08lx / 0x%08lx, blt 0x%08lx, %d pixel(s) off by more than 3", (unsigned long)h1, (unsigned long)h2,
             (unsigned long)hb, bad);
    }
    // 7. NV12 as the OUTPUT (ffmpeg scale_d3d11 / hwupload paths): BGRA red 32x32 -> NV12 16x16 (BT.709 studio default of the stream colour space), NV12 -> NV12 scale; read back through a STAGING NV12
    {
        const UINT w = 32, h = 32;
        std::vector<unsigned char> px((size_t)w * h * 4);
        for (UINT i = 0; i < w * h; i++) { px[i * 4] = 0; px[i * 4 + 1] = 0; px[i * 4 + 2] = 255; px[i * 4 + 3] = 255; }
        D3D11_TEXTURE2D_DESC td = {}; td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1; td.BindFlags = inBind;
        D3D11_SUBRESOURCE_DATA sd = { px.data(), w * 4, 0 };
        ComPtr<ID3D11Texture2D> in, out, st;
        HRESULT h1 = dev->CreateTexture2D(&td, &sd, &in);
        td.Width = w / 2; td.Height = h / 2; td.Format = DXGI_FORMAT_NV12; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        HRESULT h2 = dev->CreateTexture2D(&td, nullptr, &out);
        td.BindFlags = 0; td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        HRESULT h3 = dev->CreateTexture2D(&td, nullptr, &st);
        RECT s = { 0, 0, (LONG)w, (LONG)h }, d = { 0, 0, (LONG)(w / 2), (LONG)(h / 2) };
        HRESULT hb = E_FAIL;
        ComPtr<ID3D11VideoContext1> vc1;
        if (SUCCEEDED(vc.As(&vc1))) {
            vc1->VideoProcessorSetStreamColorSpace1(vp.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            vc1->VideoProcessorSetOutputColorSpace1(vp.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        }
        bool ok = SUCCEEDED(h1) && SUCCEEDED(h2) && SUCCEEDED(h3) && blt(vd.Get(), vc.Get(), en.Get(), vp.Get(), in.Get(), out.Get(), s, d, &hb);
        int bad = -1; unsigned y0 = 0, cb0 = 0, cr0 = 0;
        if (ok) {
            ctx->CopyResource(st.Get(), out.Get());
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                const unsigned char *Y = (const unsigned char *)m.pData, *UV = Y + (size_t)m.RowPitch * (h / 2);
                y0 = Y[0]; cb0 = UV[0]; cr0 = UV[1];
                bad = (abs((int)y0 - 63) > 2 || abs((int)cb0 - 102) > 2 || abs((int)cr0 - 240) > 2) ? 1 : 0;    // BT.709 studio red: Y 62.6, Cb 102, Cr 240
                ctx->Unmap(st.Get(), 0);
            }
        }
        GATE(ok && bad == 0, "VideoProcessorBlt BGRA 32x32 -> NV12 16x16 (709 studio): create 0x%08lx / 0x%08lx / 0x%08lx, blt 0x%08lx, Y %u Cb %u Cr %u (want 63 / 102 / 240)", (unsigned long)h1, (unsigned long)h2,
             (unsigned long)h3, (unsigned long)hb, y0, cb0, cr0);
    }
    HRESULT rem = dev->GetDeviceRemovedReason();
    GATE(rem == S_OK, "GetDeviceRemovedReason: 0x%08lx", (unsigned long)rem);
    printf("SUMMARY vidprobe: %d failed\n", g_fail);
    return g_fail ? 1 : 0;
}
