// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#define _CRT_SECURE_NO_WARNINGS
/* zfprobe: the cross-process zero-fill test (ZEROFILL-DESIGN.md section 5; CORPUS-TRIAGE S, PERFCPU D1).
 *
 * Usage: zfprobe.exe --writer|--reader [--mib N] [--adapter hw|warp|nvidia|N] [--only KIND[,KIND...]] [--bb N] [--list]
 *   --writer  process A: creates resources of every kind up to N MiB, fills each with the signature word 0xA5000000 | (index << 8) | 0x5A,
 *             waits for the GPU (EVENT query), exits normally (its memory goes back to VidMm).
 *   --reader  process B (N >= A's N + 25 %): for every new resource, BEFORE any write by B:
 *             (1) CPU first read of its STAGING twin (before the copy), (2) GPU read by CopyResource into the twin, (3) a compute pass that counts non-zero words
 *             (a second GPU read path), then the survival half: B writes its own pattern (0xB6 bytes) on the GPU, waits, allocates 25 % more to force eviction,
 *             and reads the pattern back (it must be exactly B's: not zeros, not A's).
 * Kinds: bbflip bbblt rtfl tex2d buf ds stg dyn.   Output: "zf: KIND RESULT ..." rows, "zf-csv" rows, "zf: summary".  Exit code = the number of failing kinds.
 * Verdicts: PASS | LEAK n words (asig m) | LOST n words | SKIP why.  Nothing sleeps: waits are EVENT queries. */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { K_BBFLIP, K_BBBLT, K_RTFL, K_TEX2D, K_BUF, K_DS, K_STG, K_DYN, NK };
static const char *g_kname[NK] = { "bbflip", "bbblt", "rtfl", "tex2d", "buf", "ds", "stg", "dyn" };
#define W 1280
#define H 720
#define BUFBYTES (4u << 20)
#define PATB 0xB6B6B6B6u
#define DSA 0.3f
#define DSB 0.25f

static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;
static ID3D11VertexShader *g_vs;
static ID3D11PixelShader *g_ps;
static ID3D11Buffer *g_cb;
static ID3D11ComputeShader *g_cs_tex, *g_cs_dep, *g_cs_buf;
static ID3D11BlendState *g_bs_add;
static ID3D11Query *g_ev;
static const D3D11_DEPTH_STENCIL_VIEW_DESC g_dsvd = { DXGI_FORMAT_D32_FLOAT, D3D11_DSV_DIMENSION_TEXTURE2D, 0, { 0 } };
static char g_bbwhy[96];

struct res {
    int kind, idx;
    UINT bytes;
    ID3D11Resource *r;      /* texture / buffer (the swap chain's buffer 0 for bb) */
    IDXGISwapChain *sc;
    HWND wnd;
};
struct stat { int n, skip, leak_words, asig, lost_words, cpu_leak, comp_leak; char why[160]; };
static struct stat g_st[NK];

static const char g_hlsl[] =
    "static const float2 fp[3] = { float2(-1, 1), float2(3, 1), float2(-1, -3) };\n"
    "float4 vsf(uint id : SV_VertexID) : SV_Position { return float4(fp[id], 0, 1); }\n"
    "cbuffer c0 : register(b0) { float4 g_col; };\n"
    "float4 psc(float4 p : SV_Position) : SV_Target { return g_col; }\n"
    "Texture2D<float4> t4 : register(t0); Texture2D<float> t1 : register(t0); ByteAddressBuffer bb : register(t0);\n"
    "RWByteAddressBuffer o : register(u0);\n"
    "[numthreads(8,8,1)] void cst(uint3 id : SV_DispatchThreadID) { if (any(t4.Load(int3(id.xy, 0)) != 0)) o.InterlockedAdd(0, 1); }\n"
    "[numthreads(8,8,1)] void csd(uint3 id : SV_DispatchThreadID) { if (t1.Load(int3(id.xy, 0)) != 0) o.InterlockedAdd(0, 1); }\n"
    "[numthreads(64,1,1)] void csb(uint3 id : SV_DispatchThreadID) { if (bb.Load(id.x * 4) != 0) o.InterlockedAdd(0, 1); }\n";

static ID3DBlob *comp(const char *entry, const char *prof)
{
    ID3DBlob *b = NULL, *e = NULL;
    if (FAILED(D3DCompile(g_hlsl, sizeof(g_hlsl) - 1, "zf", NULL, NULL, entry, prof, 0, 0, &b, &e))) {
        if (e) printf("zf: compile %s: %s\n", entry, (char *)ID3D10Blob_GetBufferPointer(e));
        return NULL;
    }
    return b;
}

static int make_shaders(void)
{
    ID3DBlob *b;
    D3D11_BUFFER_DESC bd = { 16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
    D3D11_BLEND_DESC bl;
    D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0 };

    if (!(b = comp("vsf", "vs_5_0"))) return 0;
    ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_vs);
    if (!(b = comp("psc", "ps_5_0"))) return 0;
    ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_ps);
    if ((b = comp("cst", "cs_5_0"))) ID3D11Device_CreateComputeShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_cs_tex);
    if ((b = comp("csd", "cs_5_0"))) ID3D11Device_CreateComputeShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_cs_dep);
    if ((b = comp("csb", "cs_5_0"))) ID3D11Device_CreateComputeShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_cs_buf);
    ID3D11Device_CreateBuffer(g_dev, &bd, NULL, &g_cb);
    memset(&bl, 0, sizeof(bl));
    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE; bl.RenderTarget[0].DestBlend = D3D11_BLEND_ONE; bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE; bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE; bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].RenderTargetWriteMask = 0xf;
    ID3D11Device_CreateBlendState(g_dev, &bl, &g_bs_add);
    ID3D11Device_CreateQuery(g_dev, &qd, &g_ev);
    return g_vs && g_ps && g_cb && g_bs_add && g_ev;
}

/* the EVENT query: the GPU is idle when it reports (no sleep) */
static void wait_gpu(void)
{
    BOOL done = FALSE;
    ID3D11DeviceContext_End(g_ctx, (ID3D11Asynchronous *)g_ev);
    ID3D11DeviceContext_Flush(g_ctx);
    while (ID3D11DeviceContext_GetData(g_ctx, (ID3D11Asynchronous *)g_ev, &done, sizeof(done), 0) != S_OK || !done)
        SwitchToThread();
}

static void draw_col(ID3D11RenderTargetView *rtv, const float c[4], int additive)
{
    D3D11_VIEWPORT vp = { 0, 0, W, H, 0, 1 };
    float zero[4] = { 0, 0, 0, 0 };
    ID3D11DeviceContext_UpdateSubresource(g_ctx, (ID3D11Resource *)g_cb, 0, NULL, c, 0, 0);
    ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &rtv, NULL);
    ID3D11DeviceContext_OMSetBlendState(g_ctx, additive ? g_bs_add : NULL, zero, 0xffffffff);
    ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &vp);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_IASetInputLayout(g_ctx, NULL);
    ID3D11DeviceContext_VSSetShader(g_ctx, g_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(g_ctx, g_ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(g_ctx, 0, 1, &g_cb);
    ID3D11DeviceContext_Draw(g_ctx, 3, 0);
    ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 0, NULL, NULL);
}

static ID3D11Resource *mk_tex(UINT bind, DXGI_FORMAT fmt, D3D11_USAGE u, UINT cpu)
{
    D3D11_TEXTURE2D_DESC d;
    ID3D11Texture2D *t = NULL;
    memset(&d, 0, sizeof(d));
    d.Width = W; d.Height = H; d.MipLevels = 1; d.ArraySize = 1; d.Format = fmt; d.SampleDesc.Count = 1; d.Usage = u; d.BindFlags = bind; d.CPUAccessFlags = cpu;
    return SUCCEEDED(ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &t)) ? (ID3D11Resource *)t : NULL;
}

static ID3D11Resource *mk_buf(UINT bind, D3D11_USAGE u, UINT cpu, UINT misc)
{
    D3D11_BUFFER_DESC d = { BUFBYTES, u, bind, cpu, misc, 0 };
    ID3D11Buffer *b = NULL;
    return SUCCEEDED(ID3D11Device_CreateBuffer(g_dev, &d, NULL, &b)) ? (ID3D11Resource *)b : NULL;
}

/* the STAGING twin (CPU read) of a resource, same shape */
static ID3D11Resource *twin(struct res *x, UINT cpu)
{
    D3D11_RESOURCE_DIMENSION dim;
    ID3D11Resource *t = NULL;
    ID3D11Resource_GetType(x->r, &dim);
    if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC d;
        ID3D11Buffer_GetDesc((ID3D11Buffer *)x->r, &d);
        d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = cpu; d.MiscFlags = 0;
        ID3D11Device_CreateBuffer(g_dev, &d, NULL, (ID3D11Buffer **)&t);
    } else {
        D3D11_TEXTURE2D_DESC d;
        ID3D11Texture2D_GetDesc((ID3D11Texture2D *)x->r, &d);
        d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = cpu; d.MiscFlags = 0; d.SampleDesc.Count = 1;
        ID3D11Device_CreateTexture2D(g_dev, &d, NULL, (ID3D11Texture2D **)&t);
    }
    return t;
}

/* count over a mapped STAGING resource: words != expect (all 0 for a first read), words matching the writer's signature */
struct cnt { unsigned bad, asig, words; };
static int scan(ID3D11Resource *t, int is_buf, unsigned expect, int depth, struct cnt *c)
{
    D3D11_MAPPED_SUBRESOURCE m;
    unsigned y, x, rows = is_buf ? 1 : H, rw = is_buf ? BUFBYTES / 4 : W;
    memset(c, 0, sizeof(*c));
    if (FAILED(ID3D11DeviceContext_Map(g_ctx, t, 0, D3D11_MAP_READ, 0, &m))) return 0;
    for (y = 0; y < rows; y++) {
        const unsigned *p = (const unsigned *)((const char *)m.pData + (size_t)y * m.RowPitch);
        for (x = 0; x < rw; x++) {
            const unsigned w = p[x];
            c->words++;
            if (w != expect) c->bad++;
            if ((w >> 24) == 0xA5 && (w & 0xff) == 0x5A) c->asig++;
        }
    }
    (void)depth;
    ID3D11DeviceContext_Unmap(g_ctx, t, 0);
    return 1;
}

static void sig_col(int idx, float c[4])
{
    c[0] = 0x5A / 255.0f; c[1] = (float)(idx & 0xff) / 255.0f; c[2] = 0; c[3] = 0xA5 / 255.0f;
}

static ID3D11RenderTargetView *rtv_of(ID3D11Resource *r)
{
    ID3D11RenderTargetView *v = NULL;
    ID3D11Device_CreateRenderTargetView(g_dev, r, NULL, &v);
    return v;
}

static HWND mkwnd(void)
{
    HWND w = CreateWindowExA(WS_EX_TOOLWINDOW, "STATIC", "zfprobe", WS_POPUP, 0, 0, W, H, NULL, NULL, NULL, NULL);
    if (w) ShowWindow(w, SW_SHOWNA);
    return w;
}

static ID3D11Resource *mk_bb(struct res *x, int flip)
{
    IDXGIDevice *dd = NULL; IDXGIAdapter *ad = NULL; IDXGIFactory *fa = NULL;
    DXGI_SWAP_CHAIN_DESC sd;
    ID3D11Resource *b = NULL;
    HRESULT hr;
    memset(&sd, 0, sizeof(sd));
    sd.BufferDesc.Width = W; sd.BufferDesc.Height = H; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = flip ? 2 : 1; sd.Windowed = TRUE;
    sd.SwapEffect = flip ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_DISCARD;
    if (!(x->wnd = mkwnd())) { snprintf(g_bbwhy, sizeof(g_bbwhy), "CreateWindow failed (%lu): no desktop", GetLastError()); return NULL; }
    sd.OutputWindow = x->wnd;
    ID3D11Device_QueryInterface(g_dev, &IID_IDXGIDevice, (void **)&dd);
    IDXGIDevice_GetAdapter(dd, &ad);
    IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory, (void **)&fa);
    hr = IDXGIFactory_CreateSwapChain(fa, (IUnknown *)g_dev, &sd, &x->sc);
    IDXGIFactory_Release(fa); IDXGIAdapter_Release(ad); IDXGIDevice_Release(dd);
    if (FAILED(hr)) { snprintf(g_bbwhy, sizeof(g_bbwhy), "CreateSwapChain 0x%08lx", (unsigned long)hr); DestroyWindow(x->wnd); x->wnd = NULL; return NULL; }
    IDXGISwapChain_GetBuffer(x->sc, 0, &IID_ID3D11Resource, (void **)&b);
    return b;
}

static void set_skip(int k, const char *why) { g_st[k].skip = 1; snprintf(g_st[k].why, sizeof(g_st[k].why), "%s", why); }

/* ---- writer ---- */
static void write_one(struct res *x)
{
    float c[4];
    unsigned i, *buf;
    sig_col(x->idx, c);
    switch (x->kind) {
    case K_BBFLIP: case K_BBBLT: {
        int k;
        for (k = 0; k < 2; k++) {
            ID3D11Resource *b = NULL; ID3D11RenderTargetView *v;
            IDXGISwapChain_GetBuffer(x->sc, 0, &IID_ID3D11Resource, (void **)&b);
            v = rtv_of(b);
            ID3D11DeviceContext_ClearRenderTargetView(g_ctx, v, c);
            draw_col(v, c, 0);
            ID3D11RenderTargetView_Release(v); ID3D11Resource_Release(b);
            IDXGISwapChain_Present(x->sc, 0, 0);
        }
        break; }
    case K_RTFL: { ID3D11RenderTargetView *v = rtv_of(x->r); ID3D11DeviceContext_ClearRenderTargetView(g_ctx, v, c); draw_col(v, c, 0); ID3D11RenderTargetView_Release(v); break; }
    case K_TEX2D: case K_BUF:
        buf = (unsigned *)malloc(x->kind == K_BUF ? BUFBYTES : (size_t)W * H * 4);
        for (i = 0; i < (x->kind == K_BUF ? BUFBYTES / 4 : (unsigned)W * H); i++) buf[i] = 0xA5000000u | ((unsigned)x->idx << 8) | 0x5A;
        ID3D11DeviceContext_UpdateSubresource(g_ctx, x->r, 0, NULL, buf, x->kind == K_BUF ? 0 : W * 4, 0);
        free(buf);
        break;
    case K_DS: { ID3D11DepthStencilView *v = NULL; ID3D11Device_CreateDepthStencilView(g_dev, x->r, &g_dsvd, &v); if (v) { ID3D11DeviceContext_ClearDepthStencilView(g_ctx, v, D3D11_CLEAR_DEPTH, DSA, 0); ID3D11DepthStencilView_Release(v); } break; }
    case K_STG: case K_DYN: {
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ID3D11DeviceContext_Map(g_ctx, x->r, 0, x->kind == K_DYN ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE, 0, &m))) {
            for (i = 0; i < BUFBYTES / 4; i++) ((unsigned *)m.pData)[i] = 0xA5000000u | ((unsigned)x->idx << 8) | 0x5A;
            ID3D11DeviceContext_Unmap(g_ctx, x->r, 0);
        }
        break; }
    }
}

static struct res *g_all;
static int g_nall, g_cap;

static struct res *mk_res(int kind, int idx)
{
    struct res *x;
    if (g_nall == g_cap) { g_cap = g_cap ? g_cap * 2 : 64; g_all = (struct res *)realloc(g_all, g_cap * sizeof(*g_all)); }
    x = &g_all[g_nall]; memset(x, 0, sizeof(*x)); x->kind = kind; x->idx = idx; x->bytes = kind == K_BUF || kind == K_STG || kind == K_DYN ? BUFBYTES : W * H * 4;
    switch (kind) {
    case K_BBFLIP: x->r = mk_bb(x, 1); break;
    case K_BBBLT: x->r = mk_bb(x, 0); break;
    case K_RTFL: x->r = mk_tex(D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, 0); break;
    case K_TEX2D: x->r = mk_tex(D3D11_BIND_SHADER_RESOURCE, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, 0); break;
    case K_BUF: x->r = mk_buf(D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS); break;
    case K_DS: x->r = mk_tex(D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, DXGI_FORMAT_R32_TYPELESS, D3D11_USAGE_DEFAULT, 0); break;
    case K_STG: x->r = mk_buf(0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0); break;
    case K_DYN: x->r = mk_buf(D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE, 0); break;
    }
    if (!x->r) return NULL;
    g_nall++;
    return x;
}

/* ---- reader ---- */
static void leak(struct res *x, const struct cnt *c, int cpu_path)
{
    struct stat *s = &g_st[x->kind];
    s->leak_words += (int)(c->bad > 0x7fffffff ? 0x7fffffff : c->bad);
    s->asig += (int)c->asig;
    if (cpu_path) s->cpu_leak += c->bad != 0; else s->comp_leak += c->bad != 0;
}

/* the compute pass: count non-zero words of x (a second GPU read path); returns -1 when it cannot run */
static int comp_count(struct res *x)
{
    ID3D11ShaderResourceView *srv = NULL; ID3D11UnorderedAccessView *uav = NULL;
    ID3D11Resource *ob = NULL, *os = NULL;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd; D3D11_UNORDERED_ACCESS_VIEW_DESC ud; D3D11_BUFFER_DESC bd;
    D3D11_MAPPED_SUBRESOURCE m;
    unsigned zero = 0; int res = -1;
    ID3D11ComputeShader *cs = x->kind == K_BUF ? g_cs_buf : x->kind == K_DS ? g_cs_dep : g_cs_tex;
    if (!cs) return -1;
    memset(&sd, 0, sizeof(sd)); memset(&ud, 0, sizeof(ud)); memset(&bd, 0, sizeof(bd));
    if (x->kind == K_BUF) { sd.Format = DXGI_FORMAT_R32_TYPELESS; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX; sd.BufferEx.NumElements = BUFBYTES / 4; sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW; }
    else { sd.Format = x->kind == K_DS ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM; sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1; }
    if (FAILED(ID3D11Device_CreateShaderResourceView(g_dev, x->r, &sd, &srv))) return -1;
    bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS; bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, NULL, (ID3D11Buffer **)&ob))) goto out;
    ud.Format = DXGI_FORMAT_R32_TYPELESS; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = 4; ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    if (FAILED(ID3D11Device_CreateUnorderedAccessView(g_dev, ob, &ud, &uav))) goto out;
    ID3D11DeviceContext_UpdateSubresource(g_ctx, ob, 0, NULL, &zero, 0, 0);
    ID3D11DeviceContext_CSSetShader(g_ctx, cs, NULL, 0);
    ID3D11DeviceContext_CSSetShaderResources(g_ctx, 0, 1, &srv);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(g_ctx, 0, 1, &uav, NULL);
    if (x->kind == K_BUF) ID3D11DeviceContext_Dispatch(g_ctx, BUFBYTES / 4 / 64, 1, 1); else ID3D11DeviceContext_Dispatch(g_ctx, W / 8, H / 8, 1);
    { ID3D11UnorderedAccessView *nu = NULL; ID3D11ShaderResourceView *ns = NULL; ID3D11DeviceContext_CSSetUnorderedAccessViews(g_ctx, 0, 1, &nu, NULL); ID3D11DeviceContext_CSSetShaderResources(g_ctx, 0, 1, &ns); }
    bd.Usage = D3D11_USAGE_STAGING; bd.BindFlags = 0; bd.MiscFlags = 0; bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, NULL, (ID3D11Buffer **)&os))) goto out;
    ID3D11DeviceContext_CopyResource(g_ctx, os, ob);
    if (SUCCEEDED(ID3D11DeviceContext_Map(g_ctx, os, 0, D3D11_MAP_READ, 0, &m))) { res = (int)*(unsigned *)m.pData; ID3D11DeviceContext_Unmap(g_ctx, os, 0); }
out:
    if (os) ID3D11Resource_Release(os);
    if (uav) ID3D11UnorderedAccessView_Release(uav);
    if (ob) ID3D11Resource_Release(ob);
    if (srv) ID3D11ShaderResourceView_Release(srv);
    return res;
}

static void first_read(struct res *x)
{
    struct cnt c;
    ID3D11Resource *t;
    int n;
    if (x->kind == K_DYN) {
        D3D11_MAPPED_SUBRESOURCE m; unsigned i, bad = 0, as = 0;
        if (FAILED(ID3D11DeviceContext_Map(g_ctx, x->r, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { set_skip(K_DYN, "Map WRITE_DISCARD failed"); return; }
        for (i = 0; i < BUFBYTES / 4; i++) { unsigned w = ((volatile unsigned *)m.pData)[i]; bad += w != 0; as += (w >> 24) == 0xA5 && (w & 0xff) == 0x5A; }
        ID3D11DeviceContext_Unmap(g_ctx, x->r, 0);
        c.bad = bad; c.asig = as; c.words = BUFBYTES / 4; leak(x, &c, 1);
        return;
    }
    if (x->kind == K_STG) {
        if (scan(x->r, 1, 0, 0, &c)) leak(x, &c, 1); else set_skip(K_STG, "Map READ failed");
        return;
    }
    t = twin(x, D3D11_CPU_ACCESS_READ);
    if (!t) { set_skip(x->kind, "staging twin not created"); return; }
    if (scan(t, x->kind == K_BUF, 0, 0, &c)) leak(x, &c, 1);       /* (1) CPU first read of the new twin */
    if (x->kind == K_RTFL) {                                         /* the GPU LOADS the target: additive blend of colour 0 */
        const float z[4] = { 0, 0, 0, 0 }; ID3D11RenderTargetView *v = rtv_of(x->r);
        draw_col(v, z, 1); ID3D11RenderTargetView_Release(v);
    }
    ID3D11DeviceContext_CopyResource(g_ctx, t, x->r);                /* (2) GPU read through the copy path */
    if (scan(t, x->kind == K_BUF, 0, 0, &c)) leak(x, &c, 0); else set_skip(x->kind, "twin Map READ failed");
    ID3D11Resource_Release(t);
    if (x->kind == K_TEX2D || x->kind == K_BUF || x->kind == K_DS) {  /* (3) the compute path */
        n = comp_count(x);
        if (n > 0) { g_st[x->kind].comp_leak++; g_st[x->kind].leak_words += n; }
    }
}

static void write_pat(struct res *x)
{
    static const float pc[4] = { 0xB6 / 255.0f, 0xB6 / 255.0f, 0xB6 / 255.0f, 0xB6 / 255.0f };
    unsigned i, *buf;
    switch (x->kind) {
    case K_BBFLIP: case K_BBBLT: { ID3D11Resource *b = NULL; ID3D11RenderTargetView *v; IDXGISwapChain_GetBuffer(x->sc, 0, &IID_ID3D11Resource, (void **)&b); v = rtv_of(b); ID3D11DeviceContext_ClearRenderTargetView(g_ctx, v, pc); ID3D11RenderTargetView_Release(v); ID3D11Resource_Release(b); break; }
    case K_RTFL: { ID3D11RenderTargetView *v = rtv_of(x->r); ID3D11DeviceContext_ClearRenderTargetView(g_ctx, v, pc); draw_col(v, pc, 0); ID3D11RenderTargetView_Release(v); break; }
    case K_TEX2D: case K_BUF:
        buf = (unsigned *)malloc(x->kind == K_BUF ? BUFBYTES : (size_t)W * H * 4);
        for (i = 0; i < (x->kind == K_BUF ? BUFBYTES / 4 : (unsigned)W * H); i++) buf[i] = PATB;
        ID3D11DeviceContext_UpdateSubresource(g_ctx, x->r, 0, NULL, buf, x->kind == K_BUF ? 0 : W * 4, 0);
        free(buf);
        break;
    case K_DS: { ID3D11DepthStencilView *v = NULL; ID3D11Device_CreateDepthStencilView(g_dev, x->r, &g_dsvd, &v); if (v) { ID3D11DeviceContext_ClearDepthStencilView(g_ctx, v, D3D11_CLEAR_DEPTH, DSB, 0); ID3D11DepthStencilView_Release(v); } break; }
    default: break;
    }
}

static void survive_read(struct res *x)
{
    struct cnt c;
    ID3D11Resource *b = NULL, *t;
    unsigned expect = x->kind == K_DS ? 0x3e800000u : PATB;
    if (x->kind == K_STG || x->kind == K_DYN) return;
    if (x->sc) IDXGISwapChain_GetBuffer(x->sc, 0, &IID_ID3D11Resource, (void **)&b);
    { struct res tmp = *x; if (b) tmp.r = b; t = twin(&tmp, D3D11_CPU_ACCESS_READ); }
    if (!t) { if (b) ID3D11Resource_Release(b); return; }
    ID3D11DeviceContext_CopyResource(g_ctx, t, b ? b : x->r);
    if (scan(t, x->kind == K_BUF, expect, 0, &c)) g_st[x->kind].lost_words += (int)c.bad;
    ID3D11Resource_Release(t);
    if (b) ID3D11Resource_Release(b);
}

static int cmp_k(const char *only, int k)
{
    char buf[256], *tok, *sv = NULL;
    if (!only) return 1;
    snprintf(buf, sizeof(buf), "%s", only);
    for (tok = strtok_s(buf, ",", &sv); tok; tok = strtok_s(NULL, ",", &sv)) if (!strcmp(tok, g_kname[k])) return 1;
    return 0;
}

static IDXGIAdapter1 *pick(IDXGIFactory1 *f, const char *sel, int list)
{
    IDXGIAdapter1 *a, *res = NULL;
    UINT i;
    int want = (sel[0] >= '0' && sel[0] <= '9') ? atoi(sel) : -1;
    for (i = 0; IDXGIFactory1_EnumAdapters1(f, i, &a) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d; int take;
        IDXGIAdapter1_GetDesc1(a, &d);
        if (list) printf("adapter %u: %ls vendor 0x%04x device 0x%04x flags 0x%x\n", i, d.Description, d.VendorId, d.DeviceId, d.Flags);
        if (want >= 0) take = (int)i == want;
        else if (!strcmp(sel, "nvidia")) take = d.VendorId == 0x10DE;
        else take = !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && !(d.VendorId == 0x1414 && d.DeviceId == 0x8c);
        if (take && !res) { res = a; continue; }
        IDXGIAdapter1_Release(a);
    }
    return res;
}

int main(int argc, char **argv)
{
    const char *sel = "hw", *only = NULL;
    int i, k, list = 0, writer = 0, reader = 0, mib = 0, bbn = 3, fails = 0, per;
    IDXGIFactory1 *fac = NULL; IDXGIAdapter1 *ad = NULL; D3D_FEATURE_LEVEL fl; HRESULT hr;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--adapter") && i + 1 < argc) sel = argv[++i];
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "--mib") && i + 1 < argc) mib = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--bb") && i + 1 < argc) bbn = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--writer")) writer = 1;
        else if (!strcmp(argv[i], "--reader")) reader = 1;
        else if (!strcmp(argv[i], "--list")) list = 1;
        else { fprintf(stderr, "usage: zfprobe --writer|--reader [--mib N] [--adapter hw|warp|nvidia|N] [--only KIND,KIND] [--bb N] [--list]\n"); return 99; }
    }
    if (writer == reader && !list) { fprintf(stderr, "zfprobe: give exactly one of --writer / --reader\n"); return 99; }
    if (mib <= 0) mib = writer ? 160 : 320;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac))) { printf("zf: no DXGI factory\n"); return 99; }
    if (!strcmp(sel, "warp")) {
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &g_dev, &fl, &g_ctx);
        printf("zf: adapter WARP\n");
    } else {
        DXGI_ADAPTER_DESC1 d;
        ad = pick(fac, sel, list);
        if (!ad) { printf("zf: adapter '%s' not found\n", sel); return 99; }
        IDXGIAdapter1_GetDesc1(ad, &d);
        printf("zf: adapter %ls vendor 0x%04x device 0x%04x\n", d.Description, d.VendorId, d.DeviceId);
        hr = D3D11CreateDevice((IDXGIAdapter *)ad, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &g_dev, &fl, &g_ctx);
    }
    if (list && !writer && !reader) return 0;
    if (FAILED(hr)) { printf("zf: D3D11CreateDevice 0x%08lx\n", (unsigned long)hr); return 99; }
    if (!make_shaders()) { printf("zf: shader setup failed\n"); return 99; }
    printf("zf: role %s, %d MiB, signature 0xA5xx5A (A), pattern 0xB6B6B6B6 (B)\n", writer ? "writer" : "reader", mib);
    {   /* kinds share the budget; swap chains are few (each owns a window) */
        int nk = 0;
        for (k = 0; k < NK; k++) nk += cmp_k(only, k);
        per = nk ? mib / nk / 4 : 0;   /* ~4 MiB per instance */
        if (per < 1) per = 1;
    }
    for (k = 0; k < NK; k++) {
        int n = (k == K_BBFLIP || k == K_BBBLT) ? (per < bbn ? per : bbn) : per, j;
        if (!cmp_k(only, k)) continue;
        for (j = 0; j < n; j++) {
            struct res *x = mk_res(k, j + 1);
            if (!x) { set_skip(k, j == 0 ? ((k == K_BBFLIP || k == K_BBBLT) && g_bbwhy[0] ? g_bbwhy : "create failed") : "create failed after some instances (memory pressure)"); break; }
            g_st[k].n++;
            if (writer) write_one(x); else first_read(x);
        }
        if (writer) wait_gpu();
    }
    wait_gpu();
    if (writer) {   /* self-check: the first instance of each kind really holds the signature (a PASS of the reader is not vacuous) */
        for (i = 0; i < g_nall; i++) {
            struct res *x = &g_all[i];
            struct cnt c;
            ID3D11Resource *t;
            unsigned expect = 0xA5000000u | ((unsigned)x->idx << 8) | 0x5A;
            if (x->idx != 1 || x->kind == K_BBFLIP || x->kind == K_BBBLT || x->kind == K_DYN) continue;
            if (x->kind == K_DS) { float f = DSA; memcpy(&expect, &f, 4); }
            t = x->kind == K_STG ? x->r : twin(x, D3D11_CPU_ACCESS_READ);
            if (!t) continue;
            if (x->kind != K_STG) ID3D11DeviceContext_CopyResource(g_ctx, t, x->r);
            if (scan(t, x->kind == K_BUF || x->kind == K_STG, expect, 0, &c))
                printf("zf: %-6s selfcheck %s (%u of %u words differ from the signature)\n", g_kname[x->kind], c.bad ? "BAD" : "ok", c.bad, c.words);
            if (x->kind != K_STG) ID3D11Resource_Release(t);
        }
    }
    if (reader) {   /* survival: B's own pattern, then 25 % more memory (eviction + TRANSFER + restore), then read back */
        int extra = mib / 4 / 4;
        for (i = 0; i < g_nall; i++) write_pat(&g_all[i]);
        wait_gpu();
        for (i = 0; i < extra; i++) {
            ID3D11Resource *p = mk_tex(D3D11_BIND_RENDER_TARGET, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, 0);
            if (!p) break;
            { float c[4] = { 1, 0, 1, 1 }; ID3D11RenderTargetView *v = rtv_of(p); ID3D11DeviceContext_ClearRenderTargetView(g_ctx, v, c); ID3D11RenderTargetView_Release(v); }
            wait_gpu();
        }
        printf("zf: pressure: %d extra targets of 3.5 MiB\n", i);
        for (i = 0; i < g_nall; i++) survive_read(&g_all[i]);
    }
    printf("zf-csv: kind,n,verdict,leak_words,asig_words,cpu_leaks,gpu_copy_or_comp_leaks,lost_words\n");
    for (k = 0; k < NK; k++) {
        struct stat *s = &g_st[k];
        const char *v;
        if (!cmp_k(only, k)) continue;
        if (writer) { printf("zf: %-6s %s n=%d%s%s\n", g_kname[k], s->skip ? "SKIP" : "WROTE", s->n, s->skip ? " " : "", s->skip ? s->why : ""); continue; }
        v = s->n == 0 ? "SKIP" : s->leak_words ? "LEAK" : s->lost_words ? "LOST" : "PASS";
        if (s->n == 0 || (s->skip && !s->leak_words && !s->lost_words)) v = s->n == 0 ? "SKIP" : (s->leak_words ? "LEAK" : "PASS");
        if (!strcmp(v, "LEAK") || !strcmp(v, "LOST")) fails++;
        printf("zf: %-6s %s n=%d leak %d words (asig %d) lost %d words cpu_leaks %d gpu_leaks %d%s%s\n", g_kname[k], v, s->n, s->leak_words, s->asig, s->lost_words, s->cpu_leak, s->comp_leak, s->skip ? " NOTE " : "", s->skip ? s->why : "");
        printf("zf-csv: %s,%d,%s,%d,%d,%d,%d,%d\n", g_kname[k], s->n, v, s->leak_words, s->asig, s->cpu_leak, s->comp_leak, s->lost_words);
    }
    printf("zf: summary %s %s\n", writer ? "writer" : "reader", fails ? "FAIL" : "ok");
    fflush(stdout);
    return writer ? 0 : fails;
}
