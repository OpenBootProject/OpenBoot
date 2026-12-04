// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* presentsmoke.c - KFIX.md hardware gate: windowed D3D11 swap chains of every swap effect, 30 cleared frames each, one line per case.
 *
 * The first Blt Present of a windowed blt-model swap chain (DISCARD / SEQUENTIAL) bugchecked the M5 guest (0x3B in dxgmms2 AddDmaBufferToPool, KFIX.md); flip-model chains never
 * reached it. Cases, in order: DISCARD 1 buffer, SEQUENTIAL 1, SEQUENTIAL 3 (the Wine test_swapchain_flip shape), FLIP_SEQUENTIAL 2, FLIP_DISCARD 2.
 *
 * Usage: presentsmoke.exe [--adapter hw|warp] [--only N] [--frames N]
 *   --adapter hw (default): the first DXGI adapter that is not the Microsoft Basic Render Driver; warp: the WARP device (host smoke on any Windows).
 *   --only N: run case N (1..5) alone (the hardware gate runs the blt cases one at a time).
 * Output: "presentsmoke: adapter <name> vendor 0x.. device 0x..", then per case "case N <effect> buffers B: OK frames F" or "case N ...: FAIL <step> hr 0x........", then "presentsmoke: done P/T".
 * Exit code: 0 when every case run passed. Nothing is read back. */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct pcase {
    const char *name;
    DXGI_SWAP_EFFECT effect;
    UINT buffers;
};

static const struct pcase g_cases[] = {
    {"DISCARD", DXGI_SWAP_EFFECT_DISCARD, 1},
    {"SEQUENTIAL", DXGI_SWAP_EFFECT_SEQUENTIAL, 1},
    {"SEQUENTIAL", DXGI_SWAP_EFFECT_SEQUENTIAL, 3},
    {"FLIP_SEQUENTIAL", DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, 2},
    {"FLIP_DISCARD", DXGI_SWAP_EFFECT_FLIP_DISCARD, 2},
};
#define NCASES ((int)(sizeof g_cases / sizeof g_cases[0]))

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    return DefWindowProcW(h, m, w, l);
}

static void pump(void)
{
    MSG msg;

    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static IDXGIAdapter1 *pick_hw_adapter(IDXGIFactory1 *f)
{
    IDXGIAdapter1 *a = NULL;

    for (UINT i = 0; IDXGIFactory1_EnumAdapters1(f, i, &a) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d;

        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(a, &d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && !(d.VendorId == 0x1414 && d.DeviceId == 0x8c))
            return a;
        IDXGIAdapter1_Release(a);
        a = NULL;
    }
    return NULL;
}

/* one case: a fresh device, window and swap chain (the crash was on the FIRST Present of a context), cleared and presented `frames` times */
static int run_case(int idx, int warp, int frames)
{
    const struct pcase *pc = &g_cases[idx];
    IDXGIFactory1 *fac = NULL;
    IDXGIAdapter1 *ad = NULL;
    IDXGIDevice *dd = NULL;
    IDXGIAdapter *dad = NULL;
    IDXGIFactory *sfac = NULL;
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    IDXGISwapChain *sc = NULL;
    ID3D11Texture2D *bb = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    D3D_FEATURE_LEVEL fl;
    DXGI_SWAP_CHAIN_DESC sd;
    HWND wnd;
    HRESULT hr;
    const char *step = "CreateDXGIFactory1";
    int done = 0;

    wnd = CreateWindowExW(0, L"presentsmoke", L"presentsmoke", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40 + 30 * idx, 40 + 30 * idx, 320, 240, NULL, NULL, GetModuleHandleW(NULL), NULL);
    if (!wnd) {
        printf("case %d %s buffers %u: FAIL CreateWindow err %lu\n", idx + 1, pc->name, pc->buffers, GetLastError());
        return 0;
    }
    pump();
    hr = CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac);
    if (FAILED(hr))
        goto fail;
    step = "pick adapter";
    if (!warp && (ad = pick_hw_adapter(fac)) == NULL) {
        hr = E_FAIL;
        goto fail;
    }
    step = "D3D11CreateDevice";
    hr = D3D11CreateDevice(warp ? NULL : (IDXGIAdapter *)ad, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (FAILED(hr))
        goto fail;
    step = "device factory";
    hr = ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice, (void **)&dd);
    if (SUCCEEDED(hr))
        hr = IDXGIDevice_GetAdapter(dd, &dad);
    if (SUCCEEDED(hr))
        hr = IDXGIAdapter_GetParent(dad, &IID_IDXGIFactory, (void **)&sfac);
    if (FAILED(hr))
        goto fail;
    memset(&sd, 0, sizeof sd);
    sd.BufferDesc.Width = 320;
    sd.BufferDesc.Height = 240;
    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT;
    sd.BufferCount = pc->buffers;
    sd.OutputWindow = wnd;
    sd.Windowed = TRUE;
    sd.SwapEffect = pc->effect;
    step = "CreateSwapChain";
    hr = IDXGIFactory_CreateSwapChain(sfac, (IUnknown *)dev, &sd, &sc);
    if (FAILED(hr))
        goto fail;
    for (; done < frames; done++) {
        const float col[4] = {(float)(done & 1), (float)((idx + 1) & 1), (float)(done % 3) / 2.0f, 1.0f};

        /* DISCARD / SEQUENTIAL: buffer 0 is the only one the app may touch; FLIP_*: the current one is buffer 0 too after each Present through GetBuffer(0) of D3D11 */
        step = "GetBuffer";
        hr = IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&bb);
        if (FAILED(hr))
            goto fail;
        step = "CreateRenderTargetView";
        hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)bb, NULL, &rtv);
        if (FAILED(hr))
            goto fail;
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, col);
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
        ID3D11RenderTargetView_Release(rtv);
        rtv = NULL;
        ID3D11Texture2D_Release(bb);
        bb = NULL;
        step = "Present";
        hr = IDXGISwapChain_Present(sc, 1, 0);
        if (FAILED(hr))
            goto fail;
        pump();
    }
    printf("case %d %s buffers %u: OK frames %d\n", idx + 1, pc->name, pc->buffers, done);
    fflush(stdout);
    hr = S_OK;
    goto out;
fail:
    printf("case %d %s buffers %u: FAIL %s hr 0x%08lx (frame %d)\n", idx + 1, pc->name, pc->buffers, step, (unsigned long)hr, done);
    fflush(stdout);
out:
    if (rtv)
        ID3D11RenderTargetView_Release(rtv);
    if (bb)
        ID3D11Texture2D_Release(bb);
    if (sc)
        IDXGISwapChain_Release(sc);
    if (ctx) {
        ID3D11DeviceContext_ClearState(ctx);
        ID3D11DeviceContext_Flush(ctx);
        ID3D11DeviceContext_Release(ctx);
    }
    if (sfac)
        IDXGIFactory_Release(sfac);
    if (dad)
        IDXGIAdapter_Release(dad);
    if (dd)
        IDXGIDevice_Release(dd);
    if (dev)
        ID3D11Device_Release(dev);
    if (ad)
        IDXGIAdapter1_Release(ad);
    if (fac)
        IDXGIFactory1_Release(fac);
    DestroyWindow(wnd);
    pump();
    return SUCCEEDED(hr);
}

int main(int argc, char **argv)
{
    WNDCLASSW wc;
    int warp = 0, only = 0, frames = 30, pass = 0, total = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--adapter") && i + 1 < argc)
            warp = !strcmp(argv[++i], "warp");
        else if (!strcmp(argv[i], "--only") && i + 1 < argc)
            only = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc)
            frames = atoi(argv[++i]);
        else {
            fprintf(stderr, "usage: presentsmoke [--adapter hw|warp] [--only 1..%d] [--frames N]\n", NCASES);
            return 2;
        }
    }
    if (only < 0 || only > NCASES || frames <= 0) {
        fprintf(stderr, "presentsmoke: bad --only / --frames\n");
        return 2;
    }
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"presentsmoke";
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    RegisterClassW(&wc);
    {
        IDXGIFactory1 *f = NULL;
        IDXGIAdapter1 *a = NULL;
        DXGI_ADAPTER_DESC1 d;

        if (warp)
            printf("presentsmoke: adapter WARP\n");
        else if (SUCCEEDED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&f)) && (a = pick_hw_adapter(f)) != NULL && SUCCEEDED(IDXGIAdapter1_GetDesc1(a, &d)))
            printf("presentsmoke: adapter %ls vendor 0x%04x device 0x%04x\n", d.Description, d.VendorId, d.DeviceId);
        else
            printf("presentsmoke: adapter none (no hardware DXGI adapter)\n");
        if (a)
            IDXGIAdapter1_Release(a);
        if (f)
            IDXGIFactory1_Release(f);
        fflush(stdout);
    }
    for (int i = 0; i < NCASES; i++) {
        if (only && i != only - 1)
            continue;
        total++;
        pass += run_case(i, warp, frames);
    }
    printf("presentsmoke: done %d/%d\n", pass, total);
    return pass == total ? 0 : 1;
}
