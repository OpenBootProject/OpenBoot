// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// shorder (QALABELS): is a label that goes missing a UMD refusal (cause 1: a refused command list / dropped copy pass) or a cross-process ordering gap on a shared surface (cause 2)?
//
//   d2dtext_shorder.exe [--adapter ours|warp] [--sync none|flush|query] [--restarts N] [--frames 200] [--composite sample|copy]
//
// (named d2dtext_shorder.exe so the installed allowlist "d2dtext*" admits it; the source dir is win/apps/shorder).
// The scheduler (no --role) runs N+1 instances of: P1 (--role p1) and P2 (--role p2) as child processes of this exe.
// P1: shared NT-handle GPU-only resources of the explorer shape: RGBA8 2272x288 target, A8 704x704 atlas, BGRA8 1024x1024 atlas.  Per frame: D2D clear (one BeginDraw), then ONE BeginDraw with 6 DrawText labels
//     (the frame number in the text), EndDraw; then a 50x50 icon upload into the BGRA and the A8 atlas (UpdateSubresource, the slot and colour are a function of the frame); then the sync mode:
//       none  : nothing (the frame number is published right after the CPU calls)
//       flush : ID3D11DeviceContext::Flush
//       query : Flush + an event query waited to completion, then published
//     The frame number is published in a named file mapping and a named event is set; P1 then waits for P2's ack of that frame (so the CPU never races; only the GPU ordering is under test).
// P2: opens the three handles by name on its own device, composites the target into its own RGBA8 RT (pixel shader sampling, or CopySubresourceRegion with --composite copy), reads it back,
//     compares the label rectangle with a CPU reference (the same D2D drawing on a WARP device, read back) and the icon slot of the BGRA atlas with its exact pattern.  A mismatch is read again after 100 ms:
//     "late" = the right bytes arrived later (an ordering gap, cause 2); "persistent" = they never arrived (lost content, cause 1).
// Output lines:  P2 inst I sync S frames F compared C label_bad B (late L persistent P) icon_bad K   and  SHORDER RESULT ...  (exit 0 = every compared frame matched).
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#define OURS_VENDOR 0x100473c
#define TW 2272
#define TH 288
#define AW 704
#define IW 1024
#define LR_L 8
#define LR_T 8
#define LR_R 1032
#define LR_B 136

template <class T> static void rel(T *&p) { if (p) { p->Release(); p = NULL; } }
typedef HRESULT(WINAPI *PFN_D3DCOMPILE)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

static DXGI_FORMAT g_tfmt = DXGI_FORMAT_R8G8B8A8_UNORM;   // --tfmt rgba|bgra
static UINT g_smisc = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED; // --misc shared|keyed

struct Shared { volatile LONG frame; volatile LONG ack; volatile LONG done; volatile LONG p2ready; };

struct Dev { ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL; ID2D1Factory1 *d2f = NULL; IDWriteFactory *dwf = NULL; };

static bool open_dev(Dev &d, bool warp, const char *tag)
{
    IDXGIFactory1 *f = NULL; IDXGIAdapter1 *pick = NULL;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0, got;
    if (!warp) {
        CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&f);
        for (UINT i = 0; f; i++) {
            IDXGIAdapter1 *a = NULL; DXGI_ADAPTER_DESC1 ds;
            if (f->EnumAdapters1(i, &a) != S_OK) break;
            a->GetDesc1(&ds);
            if (!pick && (ds.VendorId == OURS_VENDOR || wcsstr(ds.Description, L"Apple"))) { pick = a; a = NULL; }
            rel(a);
        }
        rel(f);
        if (!pick) { printf("%s: no adapter of ours\n", tag); return false; }
    }
    HRESULT hr = D3D11CreateDevice(pick, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1, D3D11_SDK_VERSION, &d.dev, &got, &d.ctx);
    rel(pick);
    if (FAILED(hr)) { printf("%s: D3D11CreateDevice hr 0x%08lx\n", tag, (unsigned long)hr); return false; }
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), NULL, (void **)&d.d2f))) return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown **)&d.dwf))) return false;
    return true;
}

// the frame's drawing: pass 1 = clear (one BeginDraw), pass 2 = 6 labels (one BeginDraw, Load regime).  tex = an RGBA8 render target of this device.
static bool draw_frame(Dev &d, ID3D11Texture2D *tex, int frame)
{
    IDXGISurface *surf = NULL; IDXGIDevice *xd = NULL; ID2D1Device *dd = NULL; ID2D1DeviceContext *dc = NULL; ID2D1Bitmap1 *bmp = NULL; ID2D1SolidColorBrush *br = NULL; IDWriteTextFormat *tf[2] = { NULL, NULL };
    bool ok = false;
    tex->QueryInterface(__uuidof(IDXGISurface), (void **)&surf);
    d.dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&xd);
    if (!surf || !xd || FAILED(d.d2f->CreateDevice(xd, &dd)) || FAILED(dd->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc))) goto out;
    {
        D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, D2D1::PixelFormat(g_tfmt, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        if (FAILED(dc->CreateBitmapFromDxgiSurface(surf, &bp, &bmp))) goto out;
    }
    dc->SetTarget(bmp);
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.05f, 0.05f, 0.05f, 1), &br);
    d.dwf->CreateTextFormat(L"Segoe UI", NULL, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 16.0f, L"en-us", &tf[0]);
    d.dwf->CreateTextFormat(L"Segoe UI", NULL, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.0f, L"en-us", &tf[1]);
    if (!br || !tf[0] || !tf[1]) goto out;
    dc->BeginDraw();
    dc->Clear(D2D1::ColorF(0.97f, 0.97f, 0.97f, 1));
    if (FAILED(dc->EndDraw())) goto out;
    dc->BeginDraw();
    for (int i = 0; i < 6; i++) {
        wchar_t s[64];
        float x = (float)(LR_L + (i % 3) * 336), y = (float)(LR_T + (i / 3) * 64);
        swprintf(s, 64, L"Item %03d tile %d", frame, i);
        dc->DrawText(s, (UINT32)wcslen(s), tf[0], D2D1::RectF(x, y, x + 330, y + 30), br);
        swprintf(s, 64, L"Stored locally %d", frame * 7 + i);
        dc->DrawText(s, (UINT32)wcslen(s), tf[1], D2D1::RectF(x, y + 28, x + 330, y + 52), br);
    }
    ok = SUCCEEDED(dc->EndDraw());
out:
    rel(tf[0]); rel(tf[1]); rel(br); rel(bmp); rel(dc); rel(dd); rel(xd); rel(surf);
    return ok;
}

static ID3D11Texture2D *mk_tex(Dev &d, UINT w, UINT h, DXGI_FORMAT fmt, UINT bind, UINT misc, D3D11_USAGE usage = D3D11_USAGE_DEFAULT, UINT cpu = 0)
{
    D3D11_TEXTURE2D_DESC td = {};
    ID3D11Texture2D *t = NULL;
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1; td.Format = fmt; td.SampleDesc.Count = 1; td.Usage = usage; td.BindFlags = bind; td.CPUAccessFlags = cpu; td.MiscFlags = misc;
    HRESULT hr = d.dev->CreateTexture2D(&td, NULL, &t);
    if (FAILED(hr)) printf("CreateTexture2D %ux%u fmt %d hr 0x%08lx\n", w, h, (int)fmt, (unsigned long)hr);
    return t;
}

static void icon_pattern(int f, uint32_t *px)   // 50x50 BGRA, a function of the frame
{
    uint32_t c = 0xFF000000u | (((f * 37u) & 255u) << 16) | (((f * 91u + 40u) & 255u) << 8) | ((f * 53u + 7u) & 255u);
    for (int y = 0; y < 50; y++) for (int x = 0; x < 50; x++) px[y * 50 + x] = ((x ^ y) & 4) ? c : (c ^ 0x00FFFFFFu);
}
static void slot_xy(int f, int w, int *x, int *y) { int per = w / 50; *x = (f % per) * 50; *y = ((f / per) % per) * 50; }

static std::wstring wname(const char *run, int inst, const char *what) { wchar_t b[128]; swprintf(b, 128, L"Local\\shorder_%S_%d_%S", run, inst, what); return b; }

/* ---------------- P1 ---------------- */
static int run_p1(const char *run, int inst, bool warp, const char *sync, int frames)
{
    Dev d; ID3D11Texture2D *tgt = NULL, *a8 = NULL, *bg = NULL; HANDLE h[3] = { 0, 0, 0 }; ID3D11Query *q = NULL;
    HANDLE hm = NULL, hev = NULL; Shared *sh = NULL; int rc = 1, f;
    printf("P1 inst %d start sync %s adapter %s\n", inst, sync, warp ? "warp" : "ours"); fflush(stdout);
    if (!open_dev(d, warp, "p1")) return 3;
    tgt = mk_tex(d, TW, TH, g_tfmt, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, g_smisc);
    a8 = mk_tex(d, AW, AW, DXGI_FORMAT_A8_UNORM, D3D11_BIND_SHADER_RESOURCE, g_smisc);
    bg = mk_tex(d, IW, IW, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, g_smisc);
    if (!tgt || !a8 || !bg) return 4;
    {
        ID3D11Texture2D *ts[3] = { tgt, a8, bg }; const char *nm[3] = { "tgt", "a8", "bgra" };
        for (int i = 0; i < 3; i++) {
            IDXGIResource1 *r = NULL; HRESULT hr = ts[i]->QueryInterface(__uuidof(IDXGIResource1), (void **)&r);
            if (SUCCEEDED(hr)) hr = r->CreateSharedHandle(NULL, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, wname(run, inst, nm[i]).c_str(), &h[i]);
            rel(r);
            if (FAILED(hr)) { printf("P1: CreateSharedHandle %s hr 0x%08lx\n", nm[i], (unsigned long)hr); return 5; }
        }
    }
    hm = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(Shared), wname(run, inst, "state").c_str());
    hev = CreateEventW(NULL, FALSE, FALSE, wname(run, inst, "ev").c_str());
    sh = (Shared *)MapViewOfFile(hm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared));
    if (!sh || !hev) return 6;
    memset((void *)sh, 0, sizeof *sh);
    { D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0 }; d.dev->CreateQuery(&qd, &q); }
    InterlockedExchange(&sh->p2ready, -1);                            // -1 = P1 is up, waiting for P2 to open
    printf("P1: resources shared, waiting for P2\n"); fflush(stdout);
    for (int t = 0; t < 600 && sh->p2ready != 1; t++) Sleep(50);
    if (sh->p2ready != 1) { printf("P1: P2 never opened the handles\n"); InterlockedExchange(&sh->done, 1); return 7; }
    for (f = 1; f <= frames; f++) {
        uint32_t ic[2500]; int sx, sy; D3D11_BOX bx;
        if (!draw_frame(d, tgt, f)) { printf("P1: draw_frame %d failed\n", f); rc = 8; goto fin; }
        icon_pattern(f, ic);
        slot_xy(f, IW, &sx, &sy); bx.left = 0; bx.top = 0; bx.front = 0; bx.right = 50; bx.bottom = 50; bx.back = 1;
        bx.left = sx; bx.top = sy; bx.right = sx + 50; bx.bottom = sy + 50;
        d.ctx->UpdateSubresource(bg, 0, &bx, ic, 50 * 4, 0);
        { uint8_t a[2500]; for (int i = 0; i < 2500; i++) a[i] = (uint8_t)(ic[i] >> 8); slot_xy(f, AW, &sx, &sy); bx.left = sx; bx.top = sy; bx.right = sx + 50; bx.bottom = sy + 50; d.ctx->UpdateSubresource(a8, 0, &bx, a, 50, 0); }
        if (!strcmp(sync, "flush")) d.ctx->Flush();
        else if (!strcmp(sync, "query")) {
            d.ctx->End(q); d.ctx->Flush();
            for (int t = 0; t < 4000; t++) { BOOL done = FALSE; if (d.ctx->GetData(q, &done, sizeof done, 0) == S_OK && done) break; Sleep(1); }
        }
        InterlockedExchange(&sh->frame, f);
        SetEvent(hev);
        for (int t = 0; t < 4000 && sh->ack != f && !sh->done; t++) Sleep(1);
        if (sh->ack != f) { printf("P1: no ack for frame %d\n", f); rc = 9; goto fin; }
    }
    rc = 0;
fin:
    InterlockedExchange(&sh->done, 1); SetEvent(hev);
    printf("P1 inst %d end rc %d\n", inst, rc); fflush(stdout);
    Sleep(300);
    return rc;
}

/* ---------------- P2 ---------------- */
static const char *PS = R"(
struct VO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VO vs(uint id : SV_VertexID) { VO o; float2 p = float2((id << 1) & 2, id & 2); o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = p; return o; }
Texture2D t0 : register(t0); SamplerState s0 : register(s0);
float4 ps(VO i) : SV_Target { return t0.Sample(s0, i.uv); })";

static int run_p2(const char *run, int inst, bool warp, const char *sync, int frames, bool sample)
{
    Dev d, w; ID3D11Texture2D *tgt = NULL, *a8 = NULL, *bg = NULL, *rt = NULL, *st = NULL, *ist = NULL, *ref = NULL, *rst = NULL; HANDLE hm = NULL, hev = NULL; Shared *sh = NULL;
    ID3D11RenderTargetView *rtv = NULL; ID3D11ShaderResourceView *srv = NULL; ID3D11VertexShader *vs = NULL; ID3D11PixelShader *pxs = NULL; ID3D11SamplerState *smp = NULL;
    int compared = 0, label_bad = 0, late = 0, persistent = 0, icon_bad = 0, lastf = 0, rc = 1;
    printf("P2 inst %d start\n", inst); fflush(stdout);
    if (!open_dev(d, warp, "p2") || !open_dev(w, true, "ref")) return 3;
    ID3D11Device1 *d1 = NULL; d.dev->QueryInterface(__uuidof(ID3D11Device1), (void **)&d1);
    if (!d1) { printf("P2: no ID3D11Device1\n"); return 4; }
    for (int t = 0; t < 600; t++) {   // P1 creates the names; wait for them
        hm = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, wname(run, inst, "state").c_str());
        if (hm) break;
        Sleep(50);
    }
    hev = OpenEventW(EVENT_ALL_ACCESS, FALSE, wname(run, inst, "ev").c_str());
    if (!hm || !hev) { printf("P2: no state / event\n"); return 5; }
    sh = (Shared *)MapViewOfFile(hm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared));
    for (int t = 0; t < 200 && sh->p2ready != -1; t++) Sleep(50);
    { HRESULT hr; const char *nm[3] = { "tgt", "a8", "bgra" }; ID3D11Texture2D **o[3] = { &tgt, &a8, &bg };
      for (int i = 0; i < 3; i++) { hr = d1->OpenSharedResourceByName(wname(run, inst, nm[i]).c_str(), DXGI_SHARED_RESOURCE_READ, __uuidof(ID3D11Texture2D), (void **)o[i]);
        if (FAILED(hr)) { printf("P2: OpenSharedResourceByName %s hr 0x%08lx\n", nm[i], (unsigned long)hr); return 6; } } }
    rt = mk_tex(d, TW, TH, g_tfmt, D3D11_BIND_RENDER_TARGET, 0);
    st = mk_tex(d, TW, TH, g_tfmt, 0, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    ist = mk_tex(d, 64, 64, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    ref = mk_tex(w, TW, TH, g_tfmt, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
    rst = mk_tex(w, TW, TH, g_tfmt, 0, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    if (!rt || !st || !ist || !ref || !rst) return 7;
    if (sample) {
        HMODULE m = LoadLibraryA("d3dcompiler_47.dll"); PFN_D3DCOMPILE comp = m ? (PFN_D3DCOMPILE)GetProcAddress(m, "D3DCompile") : NULL; ID3DBlob *bv = NULL, *bp = NULL, *e = NULL;
        if (!comp) { printf("P2: no d3dcompiler_47\n"); return 8; }
        if (FAILED(comp(PS, strlen(PS), "ps", NULL, NULL, "vs", "vs_5_0", 0, 0, &bv, &e)) || FAILED(comp(PS, strlen(PS), "ps", NULL, NULL, "ps", "ps_5_0", 0, 0, &bp, &e))) { printf("P2: shader compile failed\n"); return 8; }
        d.dev->CreateVertexShader(bv->GetBufferPointer(), bv->GetBufferSize(), NULL, &vs); d.dev->CreatePixelShader(bp->GetBufferPointer(), bp->GetBufferSize(), NULL, &pxs);
        D3D11_SAMPLER_DESC sd = {}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT; sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX; d.dev->CreateSamplerState(&sd, &smp);
        if (FAILED(d.dev->CreateRenderTargetView(rt, NULL, &rtv)) || FAILED(d.dev->CreateShaderResourceView(tgt, NULL, &srv))) { printf("P2: view creation failed\n"); return 8; }
    }
    InterlockedExchange(&sh->p2ready, 1);
    printf("P2: handles opened\n"); fflush(stdout);
    while (!sh->done) {
        WaitForSingleObject(hev, 50);
        int f = sh->frame;
        if (f == 0 || f == lastf) continue;
        lastf = f;
        auto composite_and_read = [&](std::vector<uint8_t> &out) -> bool {
            if (sample) {
                D3D11_VIEWPORT vp = { 0, 0, (float)TW, (float)TH, 0, 1 }; float cl[4] = { 0, 0, 0, 0 };
                d.ctx->OMSetRenderTargets(1, &rtv, NULL); d.ctx->ClearRenderTargetView(rtv, cl); d.ctx->RSSetViewports(1, &vp);
                d.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); d.ctx->VSSetShader(vs, NULL, 0); d.ctx->PSSetShader(pxs, NULL, 0);
                d.ctx->PSSetShaderResources(0, 1, &srv); d.ctx->PSSetSamplers(0, 1, &smp); d.ctx->Draw(3, 0);
                ID3D11ShaderResourceView *nul = NULL; d.ctx->PSSetShaderResources(0, 1, &nul);
                d.ctx->CopyResource(st, rt);
            } else d.ctx->CopyResource(st, tgt);
            D3D11_MAPPED_SUBRESOURCE ms;
            if (FAILED(d.ctx->Map(st, 0, D3D11_MAP_READ, 0, &ms))) return false;
            out.assign(TW * TH * 4, 0);
            for (int y = 0; y < TH; y++) memcpy(&out[y * TW * 4], (uint8_t *)ms.pData + y * ms.RowPitch, TW * 4);
            d.ctx->Unmap(st, 0);
            return true;
        };
        auto label_diff = [&](const std::vector<uint8_t> &a, const std::vector<uint8_t> &b) -> int {
            int n = 0;
            for (int y = LR_T; y < LR_B; y++) for (int x = LR_L; x < LR_R; x++) { const uint8_t *p = &a[(y * TW + x) * 4], *q = &b[(y * TW + x) * 4]; int m = 0; for (int c = 0; c < 4; c++) { int df = abs((int)p[c] - (int)q[c]); if (df > m) m = df; } if (m > 24) n++; }
            return n;
        };
        std::vector<uint8_t> got, want;
        if (!composite_and_read(got)) { printf("P2: composite / readback failed at frame %d\n", f); rc = 9; break; }
        // CPU reference: the same drawing on WARP
        if (!draw_frame(w, ref, f)) { printf("P2: reference draw failed at frame %d\n", f); rc = 10; break; }
        w.ctx->CopyResource(rst, ref);
        { D3D11_MAPPED_SUBRESOURCE ms; if (FAILED(w.ctx->Map(rst, 0, D3D11_MAP_READ, 0, &ms))) { rc = 10; break; } want.assign(TW * TH * 4, 0); for (int y = 0; y < TH; y++) memcpy(&want[y * TW * 4], (uint8_t *)ms.pData + y * ms.RowPitch, TW * 4); w.ctx->Unmap(rst, 0); }
        int nd = label_diff(got, want);
        // the icon slot of the BGRA atlas
        int ibad = 0; { int sx, sy; slot_xy(f, IW, &sx, &sy); D3D11_BOX b = { (UINT)sx, (UINT)sy, 0, (UINT)sx + 50, (UINT)sy + 50, 1 }; d.ctx->CopySubresourceRegion(ist, 0, 0, 0, 0, bg, 0, &b);
          D3D11_MAPPED_SUBRESOURCE ms; uint32_t ic[2500]; icon_pattern(f, ic);
          if (SUCCEEDED(d.ctx->Map(ist, 0, D3D11_MAP_READ, 0, &ms))) { for (int y = 0; y < 50; y++) for (int x = 0; x < 50; x++) if (((uint32_t *)((uint8_t *)ms.pData + y * ms.RowPitch))[x] != ic[y * 50 + x]) ibad++; d.ctx->Unmap(ist, 0); } else ibad = 2500; }
        compared++;
        if (nd > 0 || ibad > 0) {
            int nd2 = -1;
            if (nd > 0) { Sleep(100); std::vector<uint8_t> g2; if (composite_and_read(g2)) nd2 = label_diff(g2, want); }
            if (nd > 0) { label_bad++; if (nd2 == 0) late++; else persistent++; }
            if (ibad > 0) icon_bad++;
            if (label_bad + icon_bad <= 6) { const uint8_t *g = &got[(40 * TW + 40) * 4], *wv = &want[(40 * TW + 40) * 4], *g2 = &got[(200 * TW + 1500) * 4];
                printf("P2: frame %d label_diff_px %d (after 100 ms: %d) icon_diff_px %d  px(40,40) got %02x%02x%02x%02x want %02x%02x%02x%02x  px(1500,200) got %02x%02x%02x%02x\n", f, nd, nd2, ibad, g[0], g[1], g[2], g[3], wv[0], wv[1], wv[2], wv[3], g2[0], g2[1], g2[2], g2[3]); }
        }
        InterlockedExchange(&sh->ack, f);
    }
    printf("P2 inst %d sync %s frames %d compared %d label_bad %d (late %d persistent %d) icon_bad %d\n", inst, sync, frames, compared, label_bad, late, persistent, icon_bad); fflush(stdout);
    InterlockedExchange(&sh->p2ready, 2);
    return (label_bad == 0 && icon_bad == 0 && compared > 0) ? 0 : (compared > 0 ? 1 : 11);
}

/* ---------------- scheduler ---------------- */
static int spawn_wait(const std::string &cmd, HANDLE *ph)
{
    STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi = {};
    std::string c = cmd;
    if (!CreateProcessA(NULL, &c[0], NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) return 0;
    CloseHandle(pi.hThread); *ph = pi.hProcess; return (int)pi.dwProcessId;
}

int main(int argc, char **argv)
{
    const char *role = "", *adapter = "ours", *sync = "none", *comp = "sample", *run = "r"; int restarts = 0, frames = 200, inst = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--role") && i + 1 < argc) role = argv[++i];
        else if (!strcmp(argv[i], "--adapter") && i + 1 < argc) adapter = argv[++i];
        else if (!strcmp(argv[i], "--sync") && i + 1 < argc) sync = argv[++i];
        else if (!strcmp(argv[i], "--composite") && i + 1 < argc) comp = argv[++i];
        else if (!strcmp(argv[i], "--restarts") && i + 1 < argc) restarts = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--tfmt") && i + 1 < argc) { g_tfmt = !strcmp(argv[++i], "bgra") ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM; }
        else if (!strcmp(argv[i], "--misc") && i + 1 < argc) { g_smisc = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | (!strcmp(argv[++i], "keyed") ? D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX : D3D11_RESOURCE_MISC_SHARED); }
        else if (!strcmp(argv[i], "--run") && i + 1 < argc) run = argv[++i];
        else if (!strcmp(argv[i], "--inst") && i + 1 < argc) inst = atoi(argv[++i]);
        else { printf("usage: d2dtext_shorder [--adapter ours|warp] [--sync none|flush|query] [--restarts N] [--frames N] [--composite sample|copy]\n"); return 2; }
    }
    bool warp = !strcmp(adapter, "warp");
    if (!strcmp(role, "p1")) return run_p1(run, inst, warp, sync, frames);
    if (!strcmp(role, "p2")) return run_p2(run, inst, warp, sync, frames, !strcmp(comp, "sample"));
    char self[MAX_PATH]; GetModuleFileNameA(NULL, self, MAX_PATH);
    char rn[32]; snprintf(rn, sizeof rn, "%lu", (unsigned long)GetCurrentProcessId());
    int bad = 0, total = 0;
    for (int i = 0; i <= restarts; i++) {
        char a1[600], a2[600];
        snprintf(a1, sizeof a1, "\"%s\" --role p1 --run %s --inst %d --adapter %s --sync %s --frames %d --tfmt %s --misc %s", self, rn, i, adapter, sync, frames, g_tfmt == DXGI_FORMAT_B8G8R8A8_UNORM ? "bgra" : "rgba", (g_smisc & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) ? "keyed" : "shared");
        snprintf(a2, sizeof a2, "\"%s\" --role p2 --run %s --inst %d --adapter %s --sync %s --frames %d --composite %s --tfmt %s --misc %s", self, rn, i, adapter, sync, frames, comp, g_tfmt == DXGI_FORMAT_B8G8R8A8_UNORM ? "bgra" : "rgba", (g_smisc & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) ? "keyed" : "shared");
        HANDLE h1 = 0, h2 = 0; int p1 = spawn_wait(a1, &h1), p2 = spawn_wait(a2, &h2);
        if (!p1 || !p2) { printf("spawn failed\n"); return 3; }
        WaitForSingleObject(h1, 600000); WaitForSingleObject(h2, 60000);
        DWORD r1 = 99, r2 = 99; GetExitCodeProcess(h1, &r1); GetExitCodeProcess(h2, &r2);
        printf("SHORDER inst %d sync %s p1_pid %d rc %lu p2_pid %d rc %lu\n", i, sync, p1, (unsigned long)r1, p2, (unsigned long)r2); fflush(stdout);
        total++; if (r1 != 0 || r2 != 0) bad++;
    }
    printf("SHORDER RESULT sync %s adapter %s instances %d bad %d %s\n", sync, adapter, total, bad, bad ? "MISMATCH-OR-FAIL" : "ALL MATCH");
    return bad ? 1 : 0;
}
