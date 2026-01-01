// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* twodev: TWO D3D11 devices in ONE process on the same adapter (the explorer shape), drawn on alternately or from two threads (PVASALIAS, 2026-11-30).
 *
 * DESK219 / QALABELS: Explorer's missing Quick access labels are whole command lists refused by "gen1: kmt_fail pool role 0 va 0x0 size 0x10000: alloc failed rc -5" (AGX_KMT_E_TAKEN, the PVAS pv_clear
 * check: the low-window alias VA of device 2 meets a pool of ANOTHER device of the same process).  Neither d2dtext nor copysizes has a second device, so neither reproduced it.
 *
 * Usage: copysizes_twodev.exe [--adapter hw|warp] [--iters N] [--passes P] [--threads 1|2] [--mode alt|batch] [--size N]
 *   (the exe is named copysizes_* so the UMD allowlist "copysizes*" admits it.)
 * Each device owns two RT|SRV textures A and B (size x size BGRA8), a staging readback, a constant buffer and the same shaders.  One "scene" per device and iteration:
 *   P passes (alternately into A and B): clear, 3 flat-colour rectangles; every second pass copies a rectangle of the other texture (Load, exact); then B is read back.
 * All values are integers on pixel boundaries, so a hardware / WARP comparison is exact.  The reference is the same scene on a WARP device in this process.
 * --mode alt:   dev1 scene, dev2 scene, dev1, dev2 ... each with its own readback (Map waits).
 * --mode batch: both devices issue their scene and Flush, the readbacks follow (device 2 builds while device 1's last list is still the "placed pass" of its generator).
 * --threads 2:  each device is driven by its own thread (the loop runs concurrently).
 * Output: per device and iteration "devN it I: MATCH | MISMATCH n px first (x,y) got .. exp ..", then "twodev: summary M/T ALL MATCH|MISMATCH"; exit 0 if all match.  The UMD log (AGXUMD_LOGFILE) counts the refused lists. */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char g_hlsl[] =
    "cbuffer c : register(b0) { float4 rect; float4 col; float4 mode; };\n"
    "Texture2D<float4> t0 : register(t0);\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
    "  uint c = (id < 3) ? id : ((id == 3) ? 2u : ((id == 4) ? 1u : 3u));\n"
    "  float px = (c & 1) ? rect.z : rect.x; float py = (c & 2) ? rect.w : rect.y;\n"
    "  return float4(px * mode.y * 2 - 1, 1 - py * mode.y * 2, 0, 1); }\n"
    "float4 psflat(float4 pos : SV_Position) : SV_Target { return col; }\n"
    "float4 pstex(float4 pos : SV_Position) : SV_Target { return t0.Load(int3(pos.xy + int2((int)mode.z, (int)mode.w), 0)); }\n";

typedef struct dev {
    int id;
    ID3D11Device *d;
    ID3D11DeviceContext *c;
    ID3D11Texture2D *t[2], *rb;
    ID3D11RenderTargetView *rtv[2];
    ID3D11ShaderResourceView *srv[2];
    ID3D11Buffer *cb;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *psf, *pst;
    unsigned char *img;               /* size * size * 4 readback copy */
    HWND hwnd;                        /* --present: a window and a Blt-model swap chain per device (Present waits for the GPU outside the UMD's pass lock) */
    IDXGISwapChain *sc;
    ID3D11RenderTargetView *bbrtv;
} dev;

static int g_size = 256, g_passes = 3, g_iters = 20, g_heavy = 0, g_present = 0, g_pheavy = 0;

static ID3DBlob *compile(const char *entry, const char *target)
{
    ID3DBlob *b = NULL, *e = NULL;
    HRESULT hr = D3DCompile(g_hlsl, sizeof g_hlsl - 1, "twodev.hlsl", NULL, NULL, entry, target, 0, 0, &b, &e);

    if (FAILED(hr)) { printf("twodev: D3DCompile %s hr 0x%08lx %s\n", entry, (unsigned long)hr, e ? (char *)ID3D10Blob_GetBufferPointer(e) : ""); return NULL; }
    return b;
}

static int dev_make(dev *v, int id, IDXGIAdapter *ad, int warp)
{
    D3D11_TEXTURE2D_DESC td;
    D3D11_BUFFER_DESC bd;
    ID3DBlob *vb, *fb, *tb;
    HRESULT hr;
    int i;

    memset(v, 0, sizeof *v);
    v->id = id;
    hr = D3D11CreateDevice(warp ? NULL : ad, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &v->d, NULL, &v->c);
    if (FAILED(hr)) { printf("twodev: dev%d D3D11CreateDevice hr 0x%08lx\n", id, (unsigned long)hr); return 0; }
    memset(&td, 0, sizeof td);
    td.Width = td.Height = (UINT)g_size; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    for (i = 0; i < 2; i++)
        if (FAILED(ID3D11Device_CreateTexture2D(v->d, &td, NULL, &v->t[i])) || FAILED(ID3D11Device_CreateRenderTargetView(v->d, (ID3D11Resource *)v->t[i], NULL, &v->rtv[i])) ||
            FAILED(ID3D11Device_CreateShaderResourceView(v->d, (ID3D11Resource *)v->t[i], NULL, &v->srv[i]))) { printf("twodev: dev%d texture %d failed\n", id, i); return 0; }
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateTexture2D(v->d, &td, NULL, &v->rb))) { printf("twodev: dev%d staging failed\n", id); return 0; }
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = 48; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(ID3D11Device_CreateBuffer(v->d, &bd, NULL, &v->cb))) { printf("twodev: dev%d cb failed\n", id); return 0; }
    vb = compile("vs", "vs_4_0"); fb = compile("psflat", "ps_4_0"); tb = compile("pstex", "ps_4_0");
    if (!vb || !fb || !tb || FAILED(ID3D11Device_CreateVertexShader(v->d, ID3D10Blob_GetBufferPointer(vb), ID3D10Blob_GetBufferSize(vb), NULL, &v->vs)) ||
        FAILED(ID3D11Device_CreatePixelShader(v->d, ID3D10Blob_GetBufferPointer(fb), ID3D10Blob_GetBufferSize(fb), NULL, &v->psf)) ||
        FAILED(ID3D11Device_CreatePixelShader(v->d, ID3D10Blob_GetBufferPointer(tb), ID3D10Blob_GetBufferSize(tb), NULL, &v->pst))) { printf("twodev: dev%d shaders failed\n", id); return 0; }
    v->img = (unsigned char *)malloc((size_t)g_size * g_size * 4);
    return v->img != NULL;
}

static int dev_swapchain(dev *v, IDXGIFactory1 *fac)
{
    DXGI_SWAP_CHAIN_DESC sd;
    ID3D11Texture2D *bb = NULL;

    v->hwnd = CreateWindowA("STATIC", "twodev", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40 + 40 * v->id, 40, g_size, g_size, NULL, NULL, GetModuleHandle(NULL), NULL);
    if (!v->hwnd) { printf("twodev: dev%d CreateWindow failed\n", v->id); return 0; }
    memset(&sd, 0, sizeof sd);
    sd.BufferDesc.Width = (UINT)g_size; sd.BufferDesc.Height = (UINT)g_size; sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 1; sd.OutputWindow = v->hwnd; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    if (FAILED(IDXGIFactory1_CreateSwapChain(fac, (IUnknown *)v->d, &sd, &v->sc))) { printf("twodev: dev%d CreateSwapChain failed\n", v->id); return 0; }
    if (FAILED(IDXGISwapChain_GetBuffer(v->sc, 0, &IID_ID3D11Texture2D, (void **)&bb)) || FAILED(ID3D11Device_CreateRenderTargetView(v->d, (ID3D11Resource *)bb, NULL, &v->bbrtv))) {
        printf("twodev: dev%d backbuffer failed\n", v->id); return 0; }
    ID3D11Texture2D_Release(bb);
    return 1;
}

static void rect(dev *v, float x0, float y0, float x1, float y1, float r, float g, float b, float a, int tex, int dx, int dy)
{
    float cb[12];

    cb[0] = x0; cb[1] = y0; cb[2] = x1; cb[3] = y1; cb[4] = r; cb[5] = g; cb[6] = b; cb[7] = a;
    cb[8] = 0; cb[9] = 1.0f / (float)g_size; cb[10] = (float)dx; cb[11] = (float)dy;
    ID3D11DeviceContext_UpdateSubresource(v->c, (ID3D11Resource *)v->cb, 0, NULL, cb, 0, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(v->c, 0, 1, &v->cb);
    ID3D11DeviceContext_PSSetConstantBuffers(v->c, 0, 1, &v->cb);
    ID3D11DeviceContext_PSSetShader(v->c, tex ? v->pst : v->psf, NULL, 0);
    ID3D11DeviceContext_Draw(v->c, 6, 0);
}

/* the scene of device v, iteration it: issued only (no readback) */
static void scene_issue(dev *v, int it)
{
    D3D11_VIEWPORT vp;
    int p, h;

    vp.TopLeftX = 0; vp.TopLeftY = 0; vp.Width = (float)g_size; vp.Height = (float)g_size; vp.MinDepth = 0; vp.MaxDepth = 1;
    ID3D11DeviceContext_RSSetViewports(v->c, 1, &vp);
    ID3D11DeviceContext_IASetPrimitiveTopology(v->c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(v->c, v->vs, NULL, 0);
    for (p = 0; p < g_passes; p++) {
        const int dst = p & 1, src = dst ^ 1;
        const int s = (v->id * 37 + it * 11 + p * 5);
        float clr[4];
        ID3D11ShaderResourceView *none = NULL;

        clr[0] = (float)((s * 3) & 3) / 3.0f; clr[1] = (float)((s * 5) & 3) / 3.0f; clr[2] = (float)(s & 3) / 3.0f; clr[3] = 1.0f;
        ID3D11DeviceContext_PSSetShaderResources(v->c, 0, 1, &none);
        ID3D11DeviceContext_OMSetRenderTargets(v->c, 1, &v->rtv[dst], NULL);
        ID3D11DeviceContext_ClearRenderTargetView(v->c, v->rtv[dst], clr);
        for (h = 0; h < g_heavy; h++)   /* GPU time: full-target overdraw that the three rectangles below cover again where they matter */
            rect(v, 0, 0, (float)g_size, (float)g_size, (float)(h & 1), 0.5f, 0, 1, 0, 0, 0);
        rect(v, 8, 8, 120, 60, 1, 0, 0, 1, 0, 0, 0);
        rect(v, 40 + (float)(p & 7) * 8, 70, 200, 130, 0, 1, 0, 1, 0, 0, 0);
        rect(v, 16, 140 + (float)(it & 15), 90, 200, 0, 0, 1, 1, 0, 0, 0);
        if (p & 1) {   /* a pass that samples the texture the pass before drew */
            ID3D11DeviceContext_PSSetShaderResources(v->c, 0, 1, &v->srv[src]);
            rect(v, 100, 150, 220, 230, 0, 0, 0, 1, 1, 8, (p & 3));
            ID3D11DeviceContext_PSSetShaderResources(v->c, 0, 1, &none);
        }
        ID3D11DeviceContext_OMSetRenderTargets(v->c, 0, NULL, NULL);
    }
}

/* a render pass into the swap chain's back buffer (GPU time), then a Blt Present: the Present waits for that submission on the calling thread, outside the pass lock */
static void present_issue(dev *v, int it)
{
    D3D11_VIEWPORT vp;
    ID3D11ShaderResourceView *none = NULL;
    float clr[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    int h;

    if (!v->sc) return;
    vp.TopLeftX = 0; vp.TopLeftY = 0; vp.Width = (float)g_size; vp.Height = (float)g_size; vp.MinDepth = 0; vp.MaxDepth = 1;
    ID3D11DeviceContext_RSSetViewports(v->c, 1, &vp);
    ID3D11DeviceContext_IASetPrimitiveTopology(v->c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(v->c, v->vs, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(v->c, 0, 1, &none);
    ID3D11DeviceContext_OMSetRenderTargets(v->c, 1, &v->bbrtv, NULL);
    ID3D11DeviceContext_ClearRenderTargetView(v->c, v->bbrtv, clr);
    for (h = 0; h < g_pheavy + 4; h++)
        rect(v, (float)(h & 7), (float)(h & 3), (float)g_size, (float)g_size, (float)((h + it) & 1), 0.25f, 0.5f, 1, 0, 0, 0);
    ID3D11DeviceContext_OMSetRenderTargets(v->c, 0, NULL, NULL);
    IDXGISwapChain_Present(v->sc, 0, 0);
}

static int last_tex(void) { return (g_passes - 1) & 1; }

static int scene_read(dev *v)
{
    D3D11_MAPPED_SUBRESOURCE m;
    int y;

    ID3D11DeviceContext_CopyResource(v->c, (ID3D11Resource *)v->rb, (ID3D11Resource *)v->t[last_tex()]);
    if (FAILED(ID3D11DeviceContext_Map(v->c, (ID3D11Resource *)v->rb, 0, D3D11_MAP_READ, 0, &m))) return 0;
    for (y = 0; y < g_size; y++)
        memcpy(v->img + (size_t)y * g_size * 4, (const unsigned char *)m.pData + (size_t)y * m.RowPitch, (size_t)g_size * 4);
    ID3D11DeviceContext_Unmap(v->c, (ID3D11Resource *)v->rb, 0);
    return 1;
}

static int verdict(const dev *v, const dev *ref, int it, int *bad_total)
{
    int n = 0, fx = -1, fy = -1, i, np = g_size * g_size;

    for (i = 0; i < np; i++)
        if (memcmp(v->img + (size_t)i * 4, ref->img + (size_t)i * 4, 4)) { if (!n) { fx = i % g_size; fy = i / g_size; } n++; }
    if (!n) { printf("dev%d it %d: MATCH\n", v->id, it); return 1; }
    printf("dev%d it %d: MISMATCH %d px first (%d,%d) got %02x%02x%02x%02x exp %02x%02x%02x%02x\n", v->id, it, n, fx, fy,
           v->img[((size_t)fy * g_size + fx) * 4], v->img[((size_t)fy * g_size + fx) * 4 + 1], v->img[((size_t)fy * g_size + fx) * 4 + 2], v->img[((size_t)fy * g_size + fx) * 4 + 3],
           ref->img[((size_t)fy * g_size + fx) * 4], ref->img[((size_t)fy * g_size + fx) * 4 + 1], ref->img[((size_t)fy * g_size + fx) * 4 + 2], ref->img[((size_t)fy * g_size + fx) * 4 + 3]);
    (*bad_total)++;
    return 0;
}

static dev g_hw[2], g_ref[2];
static int g_tot, g_ok;
static int g_threads = 1, g_batch;

typedef struct tjob { int i; int tot, ok; } tjob;

static DWORD WINAPI thread_main(LPVOID p)
{
    tjob *j = (tjob *)p;
    int it, bad = 0;

    for (it = 0; it < g_iters; it++) {
        scene_issue(&g_hw[j->i], it);
        present_issue(&g_hw[j->i], it);
        scene_read(&g_hw[j->i]);
        scene_issue(&g_ref[j->i], it);
        scene_read(&g_ref[j->i]);
        j->tot++;
        if (verdict(&g_hw[j->i], &g_ref[j->i], it, &bad)) j->ok++;
    }
    return 0;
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

int main(int argc, char **argv)
{
    int warp = 0, i, it, bad = 0;
    IDXGIFactory1 *fac = NULL;
    IDXGIAdapter1 *ad = NULL;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--adapter") && i + 1 < argc) warp = !strcmp(argv[++i], "warp");
        else if (!strcmp(argv[i], "--iters") && i + 1 < argc) g_iters = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--passes") && i + 1 < argc) g_passes = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--present")) g_present = 1;
        else if (!strcmp(argv[i], "--pheavy") && i + 1 < argc) g_pheavy = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--heavy") && i + 1 < argc) g_heavy = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) g_size = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) g_threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--mode") && i + 1 < argc) g_batch = !strcmp(argv[++i], "batch");
        else { fprintf(stderr, "usage: twodev [--adapter hw|warp] [--iters N] [--passes P] [--threads 1|2] [--mode alt|batch] [--size N] [--heavy N] [--present] [--pheavy N]\n"); return 2; }
    }
    if (g_size < 256 || g_passes < 1) { printf("twodev: --size >= 256, --passes >= 1\n"); return 2; }
    setvbuf(stdout, NULL, _IONBF, 0);
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac))) { printf("twodev: CreateDXGIFactory1 failed\n"); return 1; }
    if (!warp && (ad = pick_hw_adapter(fac)) == NULL) { printf("twodev: no hardware adapter\n"); return 1; }
    if (warp) printf("twodev: adapter WARP x2\n");
    else { DXGI_ADAPTER_DESC1 d; IDXGIAdapter1_GetDesc1(ad, &d); printf("twodev: adapter %ls vendor 0x%04x device 0x%04x, two devices, iters %d passes %d threads %d mode %s\n", d.Description, d.VendorId, d.DeviceId, g_iters, g_passes, g_threads, g_batch ? "batch" : "alt"); }
    for (i = 0; i < 2; i++)
        if (!dev_make(&g_hw[i], i + 1, (IDXGIAdapter *)ad, warp) || !dev_make(&g_ref[i], i + 1, NULL, 1)) return 1;
    if (g_present && !warp)
        for (i = 0; i < 2; i++)
            if (!dev_swapchain(&g_hw[i], fac)) return 1;
    if (g_threads == 2) {
        HANDLE th[2];
        tjob j[2];

        memset(j, 0, sizeof j);
        for (i = 0; i < 2; i++) { j[i].i = i; th[i] = CreateThread(NULL, 0, thread_main, &j[i], 0, NULL); }
        WaitForMultipleObjects(2, th, TRUE, INFINITE);
        g_tot = j[0].tot + j[1].tot; g_ok = j[0].ok + j[1].ok;
    } else {
        for (it = 0; it < g_iters; it++) {
            if (g_batch) {
                scene_issue(&g_hw[0], it); present_issue(&g_hw[0], it); ID3D11DeviceContext_Flush(g_hw[0].c);
                scene_issue(&g_hw[1], it); present_issue(&g_hw[1], it); ID3D11DeviceContext_Flush(g_hw[1].c);
                for (i = 0; i < 2; i++) { scene_read(&g_hw[i]); scene_issue(&g_ref[i], it); scene_read(&g_ref[i]); g_tot++; if (verdict(&g_hw[i], &g_ref[i], it, &bad)) g_ok++; }
            } else {
                for (i = 0; i < 2; i++) {
                    scene_issue(&g_hw[i], it); present_issue(&g_hw[i], it); scene_read(&g_hw[i]);
                    scene_issue(&g_ref[i], it); scene_read(&g_ref[i]);
                    g_tot++; if (verdict(&g_hw[i], &g_ref[i], it, &bad)) g_ok++;
                }
            }
        }
    }
    printf("twodev: summary %d/%d %s\n", g_ok, g_tot, g_ok == g_tot ? "ALL MATCH" : "MISMATCH");
    return g_ok == g_tot ? 0 : 1;
}
