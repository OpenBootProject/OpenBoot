// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#define _CRT_SECURE_NO_WARNINGS
/* rtvprobe: plane-readback probe of 3-D render targets (LAYERED2; the S4-W1 / LAYERED reports' step 1).
 *
 * Usage: rtvprobe.exe [--adapter hw|warp|nvidia|N] [--only CASE[,CASE...]] [--list]
 * Each case makes a Texture3D (or a 2-D array, kind "arr") of W x H x D, renders colour k into depth slice k through an RTV with
 * FirstWSlice = k / WSize = 1 (a fullscreen triangle with the colour from a cbuffer, or ClearRenderTargetView), then
 *   a. CopyResource -> STAGING of the same shape, Map, prints plane k's first texel and counts texels equal to colour k
 *      (the answer to "do the plane WRITES land"),
 *   b. (samp cases) draws a quad into a 64x64 RGBA8 target with the PS of Wine's test_rtv_depth_slice
 *      (t[int3(0, 0, y * 4 / 64)], ld lod 0) and prints the pixel of each slice (the answer to "does the 3-D read work").
 * Colours: (1,0,0,1) (0,1,0,1) (0,0,1,1) (1,1,1,1) for k = 0..3.  Output per case: "case NAME: PASS|FAIL ..." and one plane line per k.
 * Exit code = the number of failing cases. */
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
    "static const float2 fp[3] = { float2(-1, 1), float2(3, 1), float2(-1, -3) };\n"
    "float4 vsf(uint id : SV_VertexID) : SV_Position { return float4(fp[id], 0, 1); }\n"
    "cbuffer c0 : register(b0) { float4 g_col; };\n"
    "float4 psc(float4 p : SV_Position) : SV_Target { return g_col; }\n"
    "Texture3D<float4> t3 : register(t0);\n"
    "float4 ps3(float4 p : SV_Position) : SV_Target { return t3[int3(0, 0, (int)(p.y * 4.0 / 64.0))]; }\n";

struct cs {
    const char *name;
    int w, h, d;
    DXGI_FORMAT fmt;
    int bpp;          /* bytes per texel */
    int arr;          /* 1 = Texture2D array of d slices instead of a 3-D texture */
    int clear;        /* 1 = ClearRenderTargetView instead of a draw */
    int srv;          /* 1 = bind SRV too (the test's bind flags); and run the sampling pass (3-D only) */
    int samp;         /* run the sampling pass */
    unsigned only;    /* nonzero: bit k set = plane k is rendered, others are not */
    int pre;          /* 1 = ClearRenderTargetView every plane to grey first */
    int whole;        /* LAYERED4: 1 = ONE RTV over every slice (ArraySize d), one draw of colour 0; only plane 0 is expected to land (no layer output) */
};
#define RGBA32F DXGI_FORMAT_R32G32B32A32_FLOAT
#define RGBA8 DXGI_FORMAT_R8G8B8A8_UNORM
static const struct cs g_cases[] = {
    /* name        w   h  d  fmt     bpp arr clr srv samp only pre */
    { "t32f",      32, 32, 4, RGBA32F, 16, 0, 0, 1, 1, 0, 0 },   /* the test's shape: draw + sample */
    { "t32f_clr",  32, 32, 4, RGBA32F, 16, 0, 1, 1, 0, 0, 0 },
    { "t32f_rtv",  32, 32, 4, RGBA32F, 16, 0, 0, 0, 0, 0, 0 },   /* RTV only */
    { "t32f_clrs", 32, 32, 4, RGBA32F, 16, 0, 1, 1, 1, 0, 0 },   /* clear + sample */
    { "t8_8",       8,  8, 4, RGBA8,    4, 0, 0, 1, 1, 0, 0 },   /* Apple's g8_rt3d_rgba8 shape */
    { "t32f_8",     8,  8, 4, RGBA32F, 16, 0, 0, 1, 1, 0, 0 },   /* g8_rt3d_rgba32f */
    { "t8_32",     32, 32, 4, RGBA8,    4, 0, 0, 1, 1, 0, 0 },
    { "t32f_16",   16, 16, 4, RGBA32F, 16, 0, 0, 1, 1, 0, 0 },
    { "t8_64",     64, 64, 4, RGBA8,    4, 0, 0, 1, 1, 0, 0 },   /* r3_rt_3d2 */
    { "t32f_d1",   32, 32, 1, RGBA32F, 16, 0, 0, 1, 0, 0, 0 },
    { "t32f_p3",   32, 32, 4, RGBA32F, 16, 0, 0, 1, 0, 8, 0 },   /* only plane 3 drawn */
    { "t32f_p0",   32, 32, 4, RGBA32F, 16, 0, 0, 1, 0, 1, 0 },   /* only plane 0 drawn */
    { "t32f_pre",  32, 32, 4, RGBA32F, 16, 0, 0, 1, 1, 0, 1 },   /* grey ClearRTV first, then the draws */
    { "a32f",      32, 32, 4, RGBA32F, 16, 1, 0, 1, 0, 0, 0 },   /* control: 2-D array, per-slice RTV */
    { "a8_16",     16, 16, 4, RGBA8,    4, 1, 0, 1, 0, 0, 0 },
    { "lay4",      32, 32, 4, RGBA32F, 16, 1, 0, 0, 0, 1, 0, 1 },   /* LAYERED4 stage 0: whole-array RTV, one draw, no layer output: slice 0 only */
    { "lay8",      32, 32, 8, RGBA32F, 16, 1, 0, 0, 0, 1, 0, 1 },
};
#define NCASES ((int)(sizeof g_cases / sizeof g_cases[0]))

static const float k_col[4][4] = { { 1, 0, 0, 1 }, { 0, 1, 0, 1 }, { 0, 0, 1, 1 }, { 1, 1, 1, 1 } };

static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;
static ID3D11VertexShader *g_vsf;
static ID3D11PixelShader *g_psc, *g_ps3;
static ID3D11Buffer *g_cb;

static ID3DBlob *compile(const char *entry, const char *prof)
{
    ID3DBlob *b = NULL, *err = NULL;
    HRESULT hr = D3DCompile(g_hlsl, sizeof g_hlsl - 1, "rtvprobe", NULL, NULL, entry, prof, 0, 0, &b, &err);
    if (FAILED(hr)) { printf("D3DCompile %s: 0x%08lx %s\n", entry, (unsigned long)hr, err ? (char *)ID3D10Blob_GetBufferPointer(err) : ""); return NULL; }
    return b;
}

static int make_shaders(void)
{
    ID3DBlob *b;
    D3D11_BUFFER_DESC bd;

    if (!(b = compile("vsf", "vs_5_0"))) return 0;
    ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_vsf);
    if (!(b = compile("psc", "ps_5_0"))) return 0;
    ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_psc);
    if (!(b = compile("ps3", "ps_5_0"))) return 0;
    ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_ps3);
    memset(&bd, 0, sizeof bd); bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, NULL, &g_cb))) return 0;
    return g_vsf && g_psc && g_ps3;
}

/* expected texel of colour k as bytes for the format */
static void exp_texel(const struct cs *c, int k, unsigned char *o)
{
    int i;
    if (c->fmt == RGBA32F) memcpy(o, k_col[k], 16);
    else for (i = 0; i < 4; i++) o[i] = (unsigned char)(k_col[k][i] * 255.0f + 0.5f);
}

static void hex_texel(const struct cs *c, const unsigned char *p, char *s)
{
    int i;
    if (c->fmt == RGBA32F) { const float *f = (const float *)p; sprintf(s, "%g,%g,%g,%g", f[0], f[1], f[2], f[3]); }
    else { for (i = 0; i < 4; i++) sprintf(s + i * 2, "%02x", p[i]); }
}

static int run_case(const struct cs *c)
{
    ID3D11Texture3D *t3 = NULL, *s3 = NULL;
    ID3D11Texture2D *ta = NULL, *sa = NULL;
    ID3D11Resource *res = NULL, *stg = NULL;
    ID3D11ShaderResourceView *srv = NULL;
    D3D11_MAPPED_SUBRESOURCE mp;
    D3D11_VIEWPORT vp;
    int k, fail = 0, nland = 0;
    UINT bind = D3D11_BIND_RENDER_TARGET | (c->srv ? D3D11_BIND_SHADER_RESOURCE : 0);

    if (c->arr) {
        D3D11_TEXTURE2D_DESC d;
        memset(&d, 0, sizeof d);
        d.Width = c->w; d.Height = c->h; d.MipLevels = 1; d.ArraySize = c->d; d.Format = c->fmt; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = bind;
        if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &ta))) { printf("case %s: FAIL create\n", c->name); return 0; }
        d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &sa))) { printf("case %s: FAIL create staging\n", c->name); return 0; }
        res = (ID3D11Resource *)ta; stg = (ID3D11Resource *)sa;
    } else {
        D3D11_TEXTURE3D_DESC d;
        memset(&d, 0, sizeof d);
        d.Width = c->w; d.Height = c->h; d.Depth = c->d; d.MipLevels = 1; d.Format = c->fmt; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = bind;
        if (FAILED(ID3D11Device_CreateTexture3D(g_dev, &d, NULL, &t3))) { printf("case %s: FAIL create\n", c->name); return 0; }
        d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture3D(g_dev, &d, NULL, &s3))) { printf("case %s: FAIL create staging\n", c->name); return 0; }
        res = (ID3D11Resource *)t3; stg = (ID3D11Resource *)s3;
    }
    memset(&vp, 0, sizeof vp); vp.Width = (float)c->w; vp.Height = (float)c->h; vp.MaxDepth = 1;
    if (c->pre) {
        static const float grey[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
        for (k = 0; k < c->d; k++) {
            ID3D11RenderTargetView *rtv = NULL;
            D3D11_RENDER_TARGET_VIEW_DESC rd;
            memset(&rd, 0, sizeof rd);
            rd.Format = c->fmt; rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D; rd.Texture3D.FirstWSlice = k; rd.Texture3D.WSize = 1;
            if (SUCCEEDED(ID3D11Device_CreateRenderTargetView(g_dev, res, &rd, &rtv))) { ID3D11DeviceContext_ClearRenderTargetView(g_ctx, rtv, grey); ID3D11RenderTargetView_Release(rtv); }
        }
    }
    for (k = 0; k < c->d; k++) {
        ID3D11RenderTargetView *rtv = NULL;
        if (c->only && !(c->only & (1u << k))) continue;
        if (c->whole && k > 0) break;
        D3D11_RENDER_TARGET_VIEW_DESC rd;
        memset(&rd, 0, sizeof rd);
        rd.Format = c->fmt;
        if (c->arr) { rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY; rd.Texture2DArray.FirstArraySlice = k; rd.Texture2DArray.ArraySize = c->whole ? (UINT)c->d : 1u; }
        else { rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D; rd.Texture3D.FirstWSlice = k; rd.Texture3D.WSize = 1; }
        if (FAILED(ID3D11Device_CreateRenderTargetView(g_dev, res, &rd, &rtv))) { printf("case %s: CreateRenderTargetView %d failed\n", c->name, k); fail = 1; continue; }
        if (c->clear) ID3D11DeviceContext_ClearRenderTargetView(g_ctx, rtv, k_col[k]);
        else {
            ID3D11DeviceContext_UpdateSubresource(g_ctx, (ID3D11Resource *)g_cb, 0, NULL, k_col[k], 0, 0);
            ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &vp);
            ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &rtv, NULL);
            ID3D11DeviceContext_IASetPrimitiveTopology(g_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ID3D11DeviceContext_PSSetConstantBuffers(g_ctx, 0, 1, &g_cb);
            ID3D11DeviceContext_VSSetShader(g_ctx, g_vsf, NULL, 0);
            ID3D11DeviceContext_PSSetShader(g_ctx, g_psc, NULL, 0);
            ID3D11DeviceContext_Draw(g_ctx, 3, 0);
        }
        ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 0, NULL, NULL);
        ID3D11RenderTargetView_Release(rtv);
    }
    /* a. plane readback */
    ID3D11DeviceContext_CopyResource(g_ctx, stg, res);
    if (!c->arr && FAILED(ID3D11DeviceContext_Map(g_ctx, stg, 0, D3D11_MAP_READ, 0, &mp))) { printf("case %s: FAIL map\n", c->name); return 0; }
    for (k = 0; k < c->d; k++) {
        unsigned char e[16];
        int x, y, n = 0;
        char a[64], b[64];
        D3D11_MAPPED_SUBRESOURCE m2;
        const unsigned char *pl;
        if (c->arr) { if (FAILED(ID3D11DeviceContext_Map(g_ctx, stg, k, D3D11_MAP_READ, 0, &m2))) { printf("case %s: FAIL map %d\n", c->name, k); return 0; } mp = m2; pl = (const unsigned char *)m2.pData; }
        else pl = (const unsigned char *)mp.pData + (size_t)k * mp.DepthPitch;
        exp_texel(c, k, e);
        {   static const unsigned char z16[16];
            int nz = 0;
            for (y = 0; y < c->h; y++)
                for (x = 0; x < c->w; x++) {
                    const unsigned char *tx = pl + (size_t)y * mp.RowPitch + (size_t)x * c->bpp;
                    if (!memcmp(tx, e, c->bpp)) n++;
                    if (memcmp(tx, z16, c->bpp)) nz++;
                }
            printf("  plane %d nonzero %d\n", k, nz);
        }
        hex_texel(c, pl, a); hex_texel(c, e, b);
        printf("  plane %d: first %s exp %s match %d/%d\n", k, a, b, n, c->w * c->h);
        if (c->only ? ((c->only & (1u << k)) ? n == c->w * c->h : 1) : n == c->w * c->h) nland++;
        if (c->arr) ID3D11DeviceContext_Unmap(g_ctx, stg, k);
    }
    printf("  rowpitch %u depthpitch %u\n", (unsigned)mp.RowPitch, (unsigned)mp.DepthPitch);
    if (!c->arr) ID3D11DeviceContext_Unmap(g_ctx, stg, 0);
    /* b. sampling pass */
    if (c->samp && !c->arr) {
        D3D11_TEXTURE2D_DESC d;
        ID3D11Texture2D *rt = NULL, *st = NULL;
        ID3D11RenderTargetView *rtv = NULL;
        int nsamp = 0;

        if (FAILED(ID3D11Device_CreateShaderResourceView(g_dev, res, NULL, &srv))) { printf("  CreateShaderResourceView failed\n"); fail = 1; goto out; }
        memset(&d, 0, sizeof d);
        d.Width = 64; d.Height = 64; d.MipLevels = 1; d.ArraySize = 1; d.Format = RGBA8; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET;
        ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &rt);
        d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &st);
        ID3D11Device_CreateRenderTargetView(g_dev, (ID3D11Resource *)rt, NULL, &rtv);
        memset(&vp, 0, sizeof vp); vp.Width = 64; vp.Height = 64; vp.MaxDepth = 1;
        ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &vp);
        ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &rtv, NULL);
        ID3D11DeviceContext_IASetPrimitiveTopology(g_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_VSSetShader(g_ctx, g_vsf, NULL, 0);
        ID3D11DeviceContext_PSSetShader(g_ctx, g_ps3, NULL, 0);
        ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 1, &srv);
        ID3D11DeviceContext_Draw(g_ctx, 3, 0);
        ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 0, NULL, NULL);
        ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)st, (ID3D11Resource *)rt);
        if (SUCCEEDED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &mp))) {
            for (k = 0; k < c->d; k++) {
                const unsigned char *p = (const unsigned char *)mp.pData + (size_t)(8 + 16 * k) * mp.RowPitch + 32 * 4;
                unsigned char e[4];
                int i;
                for (i = 0; i < 4; i++) e[i] = (unsigned char)(k_col[k][i] * 255.0f + 0.5f);
                printf("  sample z%d: got %02x%02x%02x%02x exp %02x%02x%02x%02x\n", k, p[0], p[1], p[2], p[3], e[0], e[1], e[2], e[3]);
                if (!memcmp(p, e, 4)) nsamp++;
            }
            ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)st, 0);
        }
        printf("  samples ok %d/%d\n", nsamp, c->d);
        if (nsamp != c->d) fail = 1;
        if (rtv) ID3D11RenderTargetView_Release(rtv);
        if (st) ID3D11Texture2D_Release(st);
        if (rt) ID3D11Texture2D_Release(rt);
        ID3D11ShaderResourceView_Release(srv);
    }
out:
    if (nland != c->d) fail = 1;
    printf("case %s: %s planes_landed %d/%d\n", c->name, fail ? "FAIL" : "PASS", nland, c->d);
    if (t3) ID3D11Texture3D_Release(t3);
    if (s3) ID3D11Texture3D_Release(s3);
    if (ta) ID3D11Texture2D_Release(ta);
    if (sa) ID3D11Texture2D_Release(sa);
    fflush(stdout);
    return !fail;
}

static IDXGIAdapter1 *pick(IDXGIFactory1 *f, const char *sel, int list)
{
    IDXGIAdapter1 *a, *res = NULL;
    UINT i;
    int want = (sel[0] >= '0' && sel[0] <= '9') ? atoi(sel) : -1;

    for (i = 0; IDXGIFactory1_EnumAdapters1(f, i, &a) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d;
        int take = 0;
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
    int i, list = 0, fails = 0, total = 0;
    IDXGIFactory1 *fac = NULL;
    IDXGIAdapter1 *ad = NULL;
    D3D_FEATURE_LEVEL fl;
    HRESULT hr;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--adapter") && i + 1 < argc) sel = argv[++i];
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "--list")) list = 1;
        else { fprintf(stderr, "usage: rtvprobe [--adapter hw|warp|nvidia|N] [--only CASE,CASE] [--list]\n"); return 99; }
    }
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac))) { printf("rtvprobe: no DXGI factory\n"); return 99; }
    if (!strcmp(sel, "warp")) {
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &g_dev, &fl, &g_ctx);
        printf("rtvprobe: adapter WARP\n");
    } else {
        DXGI_ADAPTER_DESC1 d;
        ad = pick(fac, sel, list);
        if (!ad) { printf("rtvprobe: adapter '%s' not found\n", sel); return 99; }
        IDXGIAdapter1_GetDesc1(ad, &d);
        printf("rtvprobe: adapter %ls vendor 0x%04x device 0x%04x\n", d.Description, d.VendorId, d.DeviceId);
        hr = D3D11CreateDevice((IDXGIAdapter *)ad, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &g_dev, &fl, &g_ctx);
    }
    if (FAILED(hr)) { printf("rtvprobe: D3D11CreateDevice 0x%08lx\n", (unsigned long)hr); return 99; }
    if (!make_shaders()) { printf("rtvprobe: shader setup failed\n"); return 99; }
    for (i = 0; i < NCASES; i++) {
        if (only) {
            char buf[512], *tok, *sv = NULL;
            int hit = 0;
            strncpy(buf, only, sizeof buf - 1); buf[sizeof buf - 1] = 0;
            for (tok = strtok_s(buf, ",", &sv); tok; tok = strtok_s(NULL, ",", &sv)) if (!strcmp(tok, g_cases[i].name)) hit = 1;
            if (!hit) continue;
        }
        total++;
        if (!run_case(&g_cases[i])) fails++;
    }
    printf("rtvprobe: summary %d/%d\n", total - fails, total);
    return fails;
}
