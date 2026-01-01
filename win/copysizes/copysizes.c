// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* copysizes: does the red channel survive a STAGING -> DEFAULT copy, per source size / pitch / format?  (GLOBALGEN 6, RED.md)
 *
 * Usage: copysizes.exe [--adapter hw|warp] [--format 87|88|28] [--only SUBSTR]
 *   hw (default): the first DXGI adapter that is not the Basic Render Driver; warp: the WARP device.
 * No window, no swap chain: runs over ssh.
 * For each format (B8G8R8A8 87, B8G8R8X8 88, R8G8B8A8 28) and shape: a STAGING source texture is filled through Map
 * (B = x, G = y, R = 0x80, A = 0xff), CopySubresourceRegion'ed into a 2048x2048 DEFAULT RENDER_TARGET|SHADER_RESOURCE
 * texture at (8, 8), read back through a STAGING texture.  Mode "copy" compares that copy.  Mode "draw" samples the
 * DEFAULT texture (Load, point) with a full-screen triangle into a second RT of the same format and reads that back,
 * which separates the copy write from a sampling read.
 * "aw" is the allocated staging width: the box copied is w x h, so aw > w gives a larger row pitch (66 with aw 80 = 320).
 * Output: one line per (format, shape, mode), then "copysizes: summary P/T"; exit 0 if all match.
 * A copy line reads: fmt 87 26x1470 aw 26 pitch 104 copy: OK | MISMATCH bad R n G n B n A n first (x,y) got R G B A exp R G B A
 * (channel values, not memory order).  The A channel of format 88 is not compared (X). */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TGT 2048
#define OFF 8

struct shape { const char *name; UINT w, h, aw; };
static const struct shape g_shapes[] = {
    { "1x1", 1, 1, 1 },
    { "26x1470", 26, 1470, 26 },   /* natural pitch 104 (or the driver's alignment) */
    { "26x1470", 26, 1470, 32 },   /* pitch 128 */
    { "38x38", 38, 38, 38 },
    { "50x50", 50, 50, 50 },
    { "66x66", 66, 66, 66 },
    { "66x66", 66, 66, 80 },       /* pitch 320 */
    { "128x128", 128, 128, 128 },
    { "129x129", 129, 129, 129 },
    { "362x362", 362, 362, 362 },
};
#define NSHAPES ((int)(sizeof g_shapes / sizeof g_shapes[0]))

static const char g_hlsl[] =
    "Texture2D<float4> t0 : register(t0);\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }\n"
    "float4 ps(float4 pos : SV_Position) : SV_Target { return t0.Load(int3(pos.xy, 0)); }\n";

static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;
static int g_pass, g_total;

/* byte offsets of R, G, B, A inside a texel */
static void chan_off(int fmt, int *r, int *g, int *b, int *a)
{
    if (fmt == DXGI_FORMAT_R8G8B8A8_UNORM) { *r = 0; *g = 1; *b = 2; *a = 3; }
    else { *b = 0; *g = 1; *r = 2; *a = 3; }
}

static ID3D11Texture2D *mk_tex(UINT w, UINT h, int fmt, D3D11_USAGE usage, UINT bind, UINT cpu)
{
    D3D11_TEXTURE2D_DESC d;
    ID3D11Texture2D *t = NULL;
    HRESULT hr;

    memset(&d, 0, sizeof d);
    d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = fmt;
    d.SampleDesc.Count = 1; d.Usage = usage; d.BindFlags = bind; d.CPUAccessFlags = cpu;
    hr = ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &t);
    if (FAILED(hr)) { printf("  CreateTexture2D %ux%u fmt %d usage %d: hr 0x%08lx\n", w, h, fmt, (int)usage, (unsigned long)hr); return NULL; }
    return t;
}

/* compare a w x h region of a texture (read through staging `rb`, sized w x h) with the pattern; print the verdict */
static int compare(ID3D11Texture2D *rb, int fmt, UINT w, UINT h, const char *head, const char *mode)
{
    D3D11_MAPPED_SUBRESOURCE m;
    int ro, go, bo, ao, bad[4] = { 0, 0, 0, 0 }, have_first = 0, fx = 0, fy = 0, fgot[4] = { 0 }, fexp[4] = { 0 };
    UINT x, y;
    HRESULT hr = ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)rb, 0, D3D11_MAP_READ, 0, &m);

    g_total++;
    if (FAILED(hr)) { printf("%s %s: FAIL Map readback hr 0x%08lx\n", head, mode, (unsigned long)hr); return 0; }
    chan_off(fmt, &ro, &go, &bo, &ao);
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            const unsigned char *p = (const unsigned char *)m.pData + (size_t)y * m.RowPitch + (size_t)x * 4;
            int got[4] = { p[ro], p[go], p[bo], p[ao] }, exp[4] = { 0x80, (int)(y & 0xff), (int)(x & 0xff), 0xff }, c, any = 0;

            for (c = 0; c < 4; c++)
                if (got[c] != exp[c] && !(c == 3 && fmt == DXGI_FORMAT_B8G8R8X8_UNORM)) { bad[c]++; any = 1; }
            if (any && !have_first) { have_first = 1; fx = (int)x; fy = (int)y; memcpy(fgot, got, sizeof got); memcpy(fexp, exp, sizeof exp); }
        }
    ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)rb, 0);
    if (!have_first) { printf("%s %s: OK\n", head, mode); g_pass++; return 1; }
    printf("%s %s: MISMATCH bad R %d G %d B %d A %d of %u first (%d,%d) got %02x %02x %02x %02x exp %02x %02x %02x %02x\n", head, mode,
           bad[0], bad[1], bad[2], bad[3], w * h, fx, fy, fgot[0], fgot[1], fgot[2], fgot[3], fexp[0], fexp[1], fexp[2], fexp[3]);
    return 0;
}

static int run_shape(int fmt, const struct shape *s, ID3D11Texture2D *dst, ID3D11ShaderResourceView *srv, ID3D11RenderTargetView *rtv2,
                     ID3D11Texture2D *dst2, ID3D11VertexShader *vs, ID3D11PixelShader *ps, int do_draw)
{
    char head[160];
    ID3D11Texture2D *src, *rb;
    D3D11_MAPPED_SUBRESOURCE m;
    D3D11_BOX box;
    int ro, go, bo, ao;
    UINT x, y;
    HRESULT hr;

    src = mk_tex(s->aw, s->h, fmt, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_WRITE);
    rb = mk_tex(s->w, s->h, fmt, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
    if (!src || !rb) { g_total++; printf("fmt %d %s aw %u: FAIL create\n", fmt, s->name, s->aw); return 0; }
    hr = ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)src, 0, D3D11_MAP_WRITE, 0, &m);
    if (FAILED(hr)) { g_total++; printf("fmt %d %s aw %u: FAIL Map source hr 0x%08lx\n", fmt, s->name, s->aw, (unsigned long)hr); return 0; }
    chan_off(fmt, &ro, &go, &bo, &ao);
    for (y = 0; y < s->h; y++) {
        unsigned char *row = (unsigned char *)m.pData + (size_t)y * m.RowPitch;

        memset(row, 0xee, (size_t)s->aw * 4); /* pad outside the box is poisoned */
        for (x = 0; x < s->w; x++) { row[x * 4 + ro] = 0x80; row[x * 4 + go] = (unsigned char)y; row[x * 4 + bo] = (unsigned char)x; row[x * 4 + ao] = 0xff; }
    }
    snprintf(head, sizeof head, "fmt %d %s aw %u pitch %u", fmt, s->name, s->aw, (unsigned)m.RowPitch);
    ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)src, 0);

    /* copy */
    box.left = 0; box.top = 0; box.front = 0; box.right = s->w; box.bottom = s->h; box.back = 1;
    ID3D11DeviceContext_CopySubresourceRegion(g_ctx, (ID3D11Resource *)dst, 0, OFF, OFF, 0, (ID3D11Resource *)src, 0, &box);
    box.left = OFF; box.top = OFF; box.right = OFF + s->w; box.bottom = OFF + s->h;
    ID3D11DeviceContext_CopySubresourceRegion(g_ctx, (ID3D11Resource *)rb, 0, 0, 0, 0, (ID3D11Resource *)dst, 0, &box);
    compare(rb, fmt, s->w, s->h, head, "copy");

    if (do_draw) {
        D3D11_VIEWPORT vp;
        float zero[4] = { 0, 0, 0, 0 };

        ID3D11DeviceContext_ClearRenderTargetView(g_ctx, rtv2, zero);
        ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &rtv2, NULL);
        vp.TopLeftX = 0; vp.TopLeftY = 0; vp.Width = TGT; vp.Height = TGT; vp.MinDepth = 0; vp.MaxDepth = 1;
        ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &vp);
        ID3D11DeviceContext_IASetPrimitiveTopology(g_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_VSSetShader(g_ctx, vs, NULL, 0);
        ID3D11DeviceContext_PSSetShader(g_ctx, ps, NULL, 0);
        ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 1, &srv);
        ID3D11DeviceContext_Draw(g_ctx, 3, 0);
        ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 0, NULL, NULL);
        ID3D11DeviceContext_CopySubresourceRegion(g_ctx, (ID3D11Resource *)rb, 0, 0, 0, 0, (ID3D11Resource *)dst2, 0, &box);
        compare(rb, fmt, s->w, s->h, head, "draw");
    }
    ID3D11Texture2D_Release(src);
    ID3D11Texture2D_Release(rb);
    return 1;
}

static int run_format(int fmt, const char *only, int do_draw, ID3D11VertexShader *vs, ID3D11PixelShader *ps)
{
    ID3D11Texture2D *dst, *dst2 = NULL;
    ID3D11ShaderResourceView *srv = NULL;
    ID3D11RenderTargetView *rtv = NULL, *rtv2 = NULL;
    float zero[4] = { 0, 0, 0, 0 };
    int i;

    dst = mk_tex(TGT, TGT, fmt, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
    dst2 = mk_tex(TGT, TGT, fmt, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0);
    if (!dst || !dst2 || FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)dst, NULL, &srv)) ||
        FAILED(ID3D11Device_CreateRenderTargetView(g_dev, (ID3D11Resource *)dst, NULL, &rtv)) ||
        FAILED(ID3D11Device_CreateRenderTargetView(g_dev, (ID3D11Resource *)dst2, NULL, &rtv2))) {
        g_total++; printf("fmt %d: FAIL create target / views\n", fmt); return 0;
    }
    ID3D11DeviceContext_ClearRenderTargetView(g_ctx, rtv, zero);
    for (i = 0; i < NSHAPES; i++) {
        char nm[64];

        snprintf(nm, sizeof nm, "%s aw %u", g_shapes[i].name, g_shapes[i].aw);
        if (only && !strstr(nm, only)) continue;
        run_shape(fmt, &g_shapes[i], dst, srv, rtv2, dst2, vs, ps, do_draw);
    }
    ID3D11ShaderResourceView_Release(srv); ID3D11RenderTargetView_Release(rtv); ID3D11RenderTargetView_Release(rtv2);
    ID3D11Texture2D_Release(dst); ID3D11Texture2D_Release(dst2);
    return 1;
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

static ID3DBlob *compile(const char *entry, const char *target)
{
    ID3DBlob *b = NULL, *e = NULL;
    HRESULT hr = D3DCompile(g_hlsl, sizeof g_hlsl - 1, "copysizes.hlsl", NULL, NULL, entry, target, 0, 0, &b, &e);

    if (FAILED(hr)) { printf("copysizes: D3DCompile %s hr 0x%08lx %s\n", entry, (unsigned long)hr, e ? (char *)ID3D10Blob_GetBufferPointer(e) : ""); return NULL; }
    return b;
}

int main(int argc, char **argv)
{
    int warp = 0, only_fmt = 0, i, drawok = 1;
    const char *only = NULL;
    static const int fmts[3] = { DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8X8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM };
    IDXGIFactory1 *fac = NULL;
    IDXGIAdapter1 *ad = NULL;
    ID3DBlob *vb, *pb;
    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    HRESULT hr;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--adapter") && i + 1 < argc) warp = !strcmp(argv[++i], "warp");
        else if (!strcmp(argv[i], "--format") && i + 1 < argc) only_fmt = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
        else { fprintf(stderr, "usage: copysizes [--adapter hw|warp] [--format 87|88|28] [--only SUBSTR]\n"); return 2; }
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac))) { printf("copysizes: CreateDXGIFactory1 failed\n"); return 1; }
    if (!warp && (ad = pick_hw_adapter(fac)) == NULL) { printf("copysizes: no hardware adapter\n"); return 1; }
    hr = D3D11CreateDevice(warp ? NULL : (IDXGIAdapter *)ad, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &g_dev, NULL, &g_ctx);
    if (FAILED(hr)) { printf("copysizes: D3D11CreateDevice hr 0x%08lx\n", (unsigned long)hr); return 1; }
    if (warp) printf("copysizes: adapter WARP\n");
    else { DXGI_ADAPTER_DESC1 d; IDXGIAdapter1_GetDesc1(ad, &d); printf("copysizes: adapter %ls vendor 0x%04x device 0x%04x\n", d.Description, d.VendorId, d.DeviceId); }

    vb = compile("vs", "vs_4_0"); pb = compile("ps", "ps_4_0");
    if (!vb || !pb || FAILED(ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(vb), ID3D10Blob_GetBufferSize(vb), NULL, &vs)) ||
        FAILED(ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(pb), ID3D10Blob_GetBufferSize(pb), NULL, &ps))) {
        printf("copysizes: shader setup failed, draw mode skipped\n"); drawok = 0; g_total++;
    }
    for (i = 0; i < 3; i++)
        if (!only_fmt || only_fmt == fmts[i]) run_format(fmts[i], only, drawok, vs, ps);
    printf("copysizes: summary %d/%d %s\n", g_pass, g_total, (g_pass == g_total && drawok) ? "ALL MATCH" : "MISMATCH");
    return (g_pass == g_total && drawok) ? 0 : 1;
}
