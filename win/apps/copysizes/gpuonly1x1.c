// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* gpuonly1x1 (CYANPROBE, DESKCYAN.md section 5): does a tiny write into a shared GPU-only render target lose the red channel?
 *
 * The desktop's cyan (R = 0, G / B / A right) comes from explorer's shared RGBA8 2272x288 strip and BGRA8 32x32 icon surfaces.  A shared render target that VidMm refuses CPU-visible
 * (rule 0x33bb) is a GPU-only ident in our UMD (dst->gpu_only), and every write into it goes through the copy pass (agxumd_d11res.c gpu_only_blit_from: a linear staged source sampled
 * into the target box), never through the CPU path that copysizes covers.  This probe writes 1x1 / 50x50 / 66x66 texels into such a target and reads them back.
 *
 * Usage: copysizes_gpuonly1x1.exe [--adapter hw|warp] [--format 87|88|28|65] [--size small|large] [--only SUBSTR] [--nonshared] [--nodev2] [--base clear|upd] [--flushbase] [--selftest] [--basenz] [--verbose]
 *   hw (default): the first DXGI adapter that is not the Basic Render Driver; warp: WARP (the reference: must print ALL MATCH).
 *   The exe name must start with "copysizes" (UmdAllowExe).  No window, runs over ssh.
 * For each format (BGRA8 87, BGRX8 88, RGBA8 28, A8 65) and target size (small 32x32, large 2272x288), a shared (D3D11_RESOURCE_MISC_SHARED) DEFAULT RENDER_TARGET | SHADER_RESOURCE
 * texture is cleared to a base colour, one operation (UpdateSubresource / CopySubresourceRegion from STAGING or DEFAULT / ClearView; 1x1 at odd offsets, strip-like rect, and 16 / 50 / 30 / 66
 * controls) is applied, then the whole target is read back two ways: "draw" (a Load pixel shader samples it into a CPU-readable RT; the sampled stage-SRV path) and "copy" (CopyResource into a STAGING texture).
 * The expected image is computed here, so every line is an absolute verdict.  Variant dev2 does the operation on a SECOND device that opened the shared handle (cross-device ordering by Flush + event query).
 * A line reads: fmt 87 32x32 op NAME dev1 draw: OK | MISMATCH bad R n G n B n A n of N first (x,y) got R G B A exp R G B A
 * Summary: "gpuonly1x1: summary P/T" and "R-only losses n" (cases where only the red channel is wrong = the desktop's cyan). */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct dev { ID3D11Device *d; ID3D11DeviceContext *c; ID3D11DeviceContext1 *c1; };

static const char g_hlsl[] =
    "Texture2D<float4> t0 : register(t0);\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }\n"
    "float4 ps(float4 pos : SV_Position) : SV_Target { return t0.Load(int3(pos.xy, 0)); }\n";

static struct dev g_a, g_b;
static ID3D11VertexShader *g_vs;
static ID3D11PixelShader *g_ps;
static int g_pass, g_total, g_ronly, g_verbose, g_shared = 1, g_basemode, g_flushbase;  /* base: 0 ClearRenderTargetView, 1 UpdateSubresource of the whole target */

typedef struct { int fmt, bpp, ro, go, bo, ao; } finfo;  /* byte offsets of the channels inside a texel, -1 = none */

static finfo get_finfo(int fmt)
{
    finfo f;
    f.fmt = fmt; f.bpp = 4; f.ro = 0; f.go = 1; f.bo = 2; f.ao = 3;
    if (fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8X8_UNORM) { f.bo = 0; f.go = 1; f.ro = 2; f.ao = 3; }
    if (fmt == DXGI_FORMAT_A8_UNORM) { f.bpp = 1; f.ro = f.go = f.bo = -1; f.ao = 0; }
    return f;
}

typedef struct { unsigned char v[4]; } px;  /* channel space R G B A */

static void pack(const finfo *f, px p, unsigned char *out)
{
    if (f->ro >= 0) out[f->ro] = p.v[0];
    if (f->go >= 0) out[f->go] = p.v[1];
    if (f->bo >= 0) out[f->bo] = p.v[2];
    out[f->ao] = p.v[3];
}
static px unpack(const finfo *f, const unsigned char *in)
{
    px p = { { 0, 0, 0, 0 } };
    if (f->ro >= 0) p.v[0] = in[f->ro];
    if (f->go >= 0) p.v[1] = in[f->go];
    if (f->bo >= 0) p.v[2] = in[f->bo];
    p.v[3] = in[f->ao];
    return p;
}
static px mkpx(int r, int g, int b, int a) { px p; p.v[0] = (unsigned char)r; p.v[1] = (unsigned char)g; p.v[2] = (unsigned char)b; p.v[3] = (unsigned char)a; return p; }
static px k0(const finfo *f) { (void)f; return mkpx(0x80, 0x40, 0x20, 0xff); }       /* the opaque colour: R = 0x80 */
static px k1(const finfo *f) { (void)f; return mkpx(0xb0, 0xb0, 0xb0, 0xb0); }       /* premultiplied translucent white (the search box, a = 11 / 16) */
static px pat(const finfo *f, int x, int y) { return mkpx(0x80, (y * 5 + 1) & 255, (x * 3 + 2) & 255, f->fmt == DXGI_FORMAT_A8_UNORM ? ((x + y * 7 + 1) & 255) : 0xff); }
static int g_basenz;   /* --basenz: a non-zero base colour (ClearRenderTargetView of a non-zero colour reads back zeros on the installed UMD, see CYANPROBE.md; copysizes clears to zero too) */
static px base(const finfo *f) { return g_basenz ? mkpx(0x10, 0x20, 0x30, f->fmt == DXGI_FORMAT_A8_UNORM ? 0x40 : 0xff) : mkpx(0, 0, 0, 0); }
static int chan_ok(const finfo *f, int c) { return c == 3 ? (f->fmt != DXGI_FORMAT_B8G8R8X8_UNORM) : (c == 0 ? f->ro >= 0 : c == 1 ? f->go >= 0 : f->bo >= 0); }

static ID3D11Texture2D *mk_tex(struct dev *D, UINT w, UINT h, int fmt, D3D11_USAGE usage, UINT bind, UINT cpu, UINT misc, const D3D11_SUBRESOURCE_DATA *init)
{
    D3D11_TEXTURE2D_DESC d;
    ID3D11Texture2D *t = NULL;
    HRESULT hr;

    memset(&d, 0, sizeof d);
    d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = fmt;
    d.SampleDesc.Count = 1; d.Usage = usage; d.BindFlags = bind; d.CPUAccessFlags = cpu; d.MiscFlags = misc;
    hr = ID3D11Device_CreateTexture2D(D->d, &d, init, &t);
    if (FAILED(hr)) { printf("  CreateTexture2D %ux%u fmt %d usage %d misc 0x%x: hr 0x%08lx\n", w, h, fmt, (int)usage, misc, (unsigned long)hr); return NULL; }
    return t;
}

static void wait_gpu(struct dev *D)
{
    D3D11_QUERY_DESC qd;
    ID3D11Query *q = NULL;
    BOOL done = FALSE;
    int i;

    ID3D11DeviceContext_Flush(D->c);
    qd.Query = D3D11_QUERY_EVENT; qd.MiscFlags = 0;
    if (FAILED(ID3D11Device_CreateQuery(D->d, &qd, &q))) return;
    ID3D11DeviceContext_End(D->c, (ID3D11Asynchronous *)q);
    for (i = 0; i < 20000 && ID3D11DeviceContext_GetData(D->c, (ID3D11Asynchronous *)q, &done, sizeof done, 0) != S_OK; i++) Sleep(1);
    ID3D11Query_Release(q);
}

/* a w x h x bpp texel image with row pitch `pitch`, filled by fn */
static unsigned char *mk_img(const finfo *f, int w, int h, int pitch, int kind, px (*fn)(const finfo *, int, int), px flat)
{
    unsigned char *b = (unsigned char *)malloc((size_t)pitch * (size_t)h);
    int x, y;

    memset(b, 0xee, (size_t)pitch * (size_t)h);
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            pack(f, kind ? fn(f, x, y) : flat, b + (size_t)y * pitch + (size_t)x * f->bpp);
    return b;
}
static px flat_unused(const finfo *f, int x, int y) { (void)f; (void)x; (void)y; return mkpx(0, 0, 0, 0); }

static void paint(px *model, int tw, int x0, int y0, int w, int h, int kind, const finfo *f, px flat, int sx, int sy)
{
    int x, y;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            model[(size_t)(y0 + y) * tw + x0 + x] = kind ? pat(f, sx + x, sy + y) : flat;
}

/* ---- the operations: each writes into `tex` through device D and paints the expected image `model` ---- */
enum { OP_UPD1, OP_UPD1K1, OP_UPD1P264, OP_CPY1STG, OP_CPY1STG66, OP_CPY1DEF, OP_CLV1, OP_CLV1K1, OP_CLV2, OP_CLVBIG, OP_CLVWHOLE, OP_UPDC1, OP_CPYC1, OP_UPDC2, OP_CPYC2, OP_CLVC1, OP_CLVC2, OP_N };
static const char *const g_opname[OP_N] = { "upd1x1@1,2", "upd1x1@4,2 premul", "upd1x1@1,2 pitch264", "cpy1x1 staging1x1 ->1,2", "cpy1x1 staging66 (5,7)->4,2", "cpy1x1 default1x1 ->1,2",
    "clearview1x1@1,2", "clearview1x1@4,2 premul", "clearview 2 rects", "clearview strip rect premul", "clearview whole", "upd c1", "cpy c1 staging", "upd c2", "cpy c2 staging",
    "clearview c1 rect", "clearview c2 rect premul" };

static void clearview(struct dev *D, ID3D11RenderTargetView *rtv, px c, const finfo *f, const D3D11_RECT *r, UINT n)
{
    float col[4] = { c.v[0] / 255.0f, c.v[1] / 255.0f, c.v[2] / 255.0f, c.v[3] / 255.0f };
    (void)f;
    ID3D11DeviceContext1_ClearView(D->c1, (ID3D11View *)rtv, col, r, n);
}

static int do_upd(struct dev *D, ID3D11Texture2D *tex, const finfo *f, int dx, int dy, int w, int h, int pitch, int kind, px flat)
{
    unsigned char *img = mk_img(f, w, h, pitch, kind, pat, flat);
    D3D11_BOX b;
    b.left = dx; b.top = dy; b.front = 0; b.right = dx + w; b.bottom = dy + h; b.back = 1;
    ID3D11DeviceContext_UpdateSubresource(D->c, (ID3D11Resource *)tex, 0, &b, img, pitch, 0);
    free(img);
    return 1;
}

/* a STAGING source aw x ah filled with fn (kind) / flat; box (sx, sy, w, h) copied to (dx, dy) */
static int do_cpy(struct dev *D, ID3D11Texture2D *tex, const finfo *f, int dx, int dy, int aw, int ah, int sx, int sy, int w, int h, int kind, px flat, int usage_default)
{
    ID3D11Texture2D *src;
    D3D11_BOX b;
    int x, y;

    if (usage_default) {
        D3D11_SUBRESOURCE_DATA sd;
        unsigned char *img = mk_img(f, aw, ah, aw * f->bpp, kind, pat, flat);
        sd.pSysMem = img; sd.SysMemPitch = (UINT)(aw * f->bpp); sd.SysMemSlicePitch = 0;
        src = mk_tex(D, aw, ah, f->fmt, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0, &sd);
        free(img);
    } else {
        D3D11_MAPPED_SUBRESOURCE m;
        src = mk_tex(D, aw, ah, f->fmt, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_WRITE, 0, NULL);
        if (src && SUCCEEDED(ID3D11DeviceContext_Map(D->c, (ID3D11Resource *)src, 0, D3D11_MAP_WRITE, 0, &m))) {
            for (y = 0; y < ah; y++) {
                unsigned char *row = (unsigned char *)m.pData + (size_t)y * m.RowPitch;
                memset(row, 0xee, (size_t)aw * f->bpp);
                for (x = 0; x < aw; x++) pack(f, kind ? pat(f, x, y) : flat, row + (size_t)x * f->bpp);
            }
            ID3D11DeviceContext_Unmap(D->c, (ID3D11Resource *)src, 0);
        } else { if (src) ID3D11Texture2D_Release(src); src = NULL; }
    }
    if (!src) return 0;
    b.left = sx; b.top = sy; b.front = 0; b.right = sx + w; b.bottom = sy + h; b.back = 1;
    ID3D11DeviceContext_CopySubresourceRegion(D->c, (ID3D11Resource *)tex, 0, dx, dy, 0, (ID3D11Resource *)src, 0, &b);
    ID3D11Texture2D_Release(src);
    return 1;
}

static int apply_op(struct dev *D, ID3D11Texture2D *tex, ID3D11RenderTargetView *rtv, const finfo *f, int tw, int th, int op, px *model)
{
    const int S1 = tw > 64 ? 50 : 16, S2 = tw > 64 ? 66 : 30;
    px a = k0(f), b = k1(f);
    D3D11_RECT r[2];
    px dummy = mkpx(0, 0, 0, 0);

    switch (op) {
    case OP_UPD1: paint(model, tw, 1, 2, 1, 1, 0, f, a, 0, 0); return do_upd(D, tex, f, 1, 2, 1, 1, f->bpp, 0, a);
    case OP_UPD1K1: paint(model, tw, 4, 2, 1, 1, 0, f, b, 0, 0); return do_upd(D, tex, f, 4, 2, 1, 1, f->bpp, 0, b);
    case OP_UPD1P264: paint(model, tw, 1, 2, 1, 1, 0, f, a, 0, 0); return do_upd(D, tex, f, 1, 2, 1, 1, 264, 0, a);
    case OP_CPY1STG: paint(model, tw, 1, 2, 1, 1, 0, f, a, 0, 0); return do_cpy(D, tex, f, 1, 2, 1, 1, 0, 0, 1, 1, 0, a, 0);
    case OP_CPY1STG66: paint(model, tw, 4, 2, 1, 1, 1, f, dummy, 5, 7); return do_cpy(D, tex, f, 4, 2, 66, 66, 5, 7, 1, 1, 1, dummy, 0);
    case OP_CPY1DEF: paint(model, tw, 1, 2, 1, 1, 0, f, b, 0, 0); return do_cpy(D, tex, f, 1, 2, 1, 1, 0, 0, 1, 1, 0, b, 1);
    case OP_CLV1: r[0].left = 1; r[0].top = 2; r[0].right = 2; r[0].bottom = 3; paint(model, tw, 1, 2, 1, 1, 0, f, a, 0, 0); clearview(D, rtv, a, f, r, 1); return 1;
    case OP_CLV1K1: r[0].left = 4; r[0].top = 2; r[0].right = 5; r[0].bottom = 3; paint(model, tw, 4, 2, 1, 1, 0, f, b, 0, 0); clearview(D, rtv, b, f, r, 1); return 1;
    case OP_CLV2: r[0].left = 1; r[0].top = 2; r[0].right = 2; r[0].bottom = 3; r[1].left = 4; r[1].top = 2; r[1].right = 5; r[1].bottom = 3;
        paint(model, tw, 1, 2, 1, 1, 0, f, a, 0, 0); paint(model, tw, 4, 2, 1, 1, 0, f, a, 0, 0); clearview(D, rtv, a, f, r, 2); return 1;
    case OP_CLVBIG: { int x0 = tw > 64 ? 8 : 2, y0 = tw > 64 ? 21 : 2, x1 = tw > 64 ? 2120 : 30, y1 = tw > 64 ? 240 : 30;
        r[0].left = x0; r[0].top = y0; r[0].right = x1; r[0].bottom = y1; paint(model, tw, x0, y0, x1 - x0, y1 - y0, 0, f, b, 0, 0); clearview(D, rtv, b, f, r, 1); return 1; }
    case OP_CLVWHOLE: paint(model, tw, 0, 0, tw, th, 0, f, a, 0, 0); clearview(D, rtv, a, f, NULL, 0); return 1;
    case OP_UPDC1: paint(model, tw, 1, 2, S1, S1, 1, f, dummy, 0, 0); return do_upd(D, tex, f, 1, 2, S1, S1, S1 * f->bpp, 1, dummy);
    case OP_CPYC1: paint(model, tw, 1, 2, S1, S1, 1, f, dummy, 0, 0); return do_cpy(D, tex, f, 1, 2, S1, S1, 0, 0, S1, S1, 1, dummy, 0);
    case OP_UPDC2: paint(model, tw, 1, 2, S2, S2, 1, f, dummy, 0, 0); return do_upd(D, tex, f, 1, 2, S2, S2, S2 * f->bpp, 1, dummy);
    case OP_CPYC2: paint(model, tw, 1, 2, S2, S2, 1, f, dummy, 0, 0); return do_cpy(D, tex, f, 1, 2, S2, S2, 0, 0, S2, S2, 1, dummy, 0);
    case OP_CLVC1: r[0].left = 1; r[0].top = 2; r[0].right = 1 + S1; r[0].bottom = 2 + S1; paint(model, tw, 1, 2, S1, S1, 0, f, a, 0, 0); clearview(D, rtv, a, f, r, 1); return 1;
    case OP_CLVC2: r[0].left = 1; r[0].top = 2; r[0].right = 1 + S2; r[0].bottom = 2 + S2; paint(model, tw, 1, 2, S2, S2, 0, f, b, 0, 0); clearview(D, rtv, b, f, r, 1); return 1;
    }
    return 0;
}

/* compare a mapped readback with the model; print the verdict line */
static int compare(ID3D11Texture2D *rb, struct dev *D, const finfo *f, const px *model, int tw, int th, const char *head, const char *mode)
{
    D3D11_MAPPED_SUBRESOURCE m;
    int bad[4] = { 0, 0, 0, 0 }, have = 0, fx = 0, fy = 0, got[4] = { 0 }, exp[4] = { 0 }, c, x, y, nbad = 0;
    HRESULT hr = ID3D11DeviceContext_Map(D->c, (ID3D11Resource *)rb, 0, D3D11_MAP_READ, 0, &m);

    g_total++;
    if (FAILED(hr)) { printf("%s %s: FAIL Map readback hr 0x%08lx\n", head, mode, (unsigned long)hr); return 0; }
    for (y = 0; y < th; y++)
        for (x = 0; x < tw; x++) {
            px p = unpack(f, (const unsigned char *)m.pData + (size_t)y * m.RowPitch + (size_t)x * f->bpp);
            const px e = model[(size_t)y * tw + x];
            int any = 0;

            for (c = 0; c < 4; c++)
                if (chan_ok(f, c) && p.v[c] != e.v[c]) { bad[c]++; any = 1; }
            if (any && !have) { have = 1; fx = x; fy = y; for (c = 0; c < 4; c++) { got[c] = p.v[c]; exp[c] = e.v[c]; } }
            nbad += any;
        }
    ID3D11DeviceContext_Unmap(D->c, (ID3D11Resource *)rb, 0);
    if (!have) { if (g_verbose) printf("%s %s: OK\n", head, mode); g_pass++; return 1; }
    if (bad[0] && !bad[1] && !bad[2] && !bad[3]) g_ronly++;
    printf("%s %s: MISMATCH bad R %d G %d B %d A %d of %d first (%d,%d) got %02x %02x %02x %02x exp %02x %02x %02x %02x\n", head, mode, bad[0], bad[1], bad[2], bad[3], tw * th, fx, fy,
           got[0], got[1], got[2], got[3], exp[0], exp[1], exp[2], exp[3]);
    return 0;
}

static void clear_base(struct dev *D, ID3D11Texture2D *tex, ID3D11RenderTargetView *rtv, const finfo *f, int tw, int th)
{
    px p = base(f);
    if (g_basemode == 1) {   /* the whole target by one UpdateSubresource (no clear pass) */
        unsigned char *img = mk_img(f, tw, th, tw * f->bpp, 0, pat, p);
        ID3D11DeviceContext_UpdateSubresource(D->c, (ID3D11Resource *)tex, 0, NULL, img, (UINT)(tw * f->bpp), 0);
        free(img);
        if (g_flushbase) wait_gpu(D);
        return;
    }
    float col[4] = { p.v[0] / 255.0f, p.v[1] / 255.0f, p.v[2] / 255.0f, p.v[3] / 255.0f };
    ID3D11DeviceContext_ClearRenderTargetView(D->c, rtv, col);
    if (g_flushbase) wait_gpu(D);
}

static void read_back(struct dev *D, ID3D11Texture2D *tex, ID3D11ShaderResourceView *srv, ID3D11Texture2D *rt2, ID3D11RenderTargetView *rtv2, ID3D11Texture2D *rb, const finfo *f,
                      const px *model, int tw, int th, const char *head)
{
    D3D11_VIEWPORT vp;
    float zero[4] = { 0, 0, 0, 0 };

    ID3D11DeviceContext_ClearRenderTargetView(D->c, rtv2, zero);
    ID3D11DeviceContext_OMSetRenderTargets(D->c, 1, &rtv2, NULL);
    vp.TopLeftX = 0; vp.TopLeftY = 0; vp.Width = (float)tw; vp.Height = (float)th; vp.MinDepth = 0; vp.MaxDepth = 1;
    ID3D11DeviceContext_RSSetViewports(D->c, 1, &vp);
    ID3D11DeviceContext_IASetPrimitiveTopology(D->c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(D->c, g_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(D->c, g_ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(D->c, 0, 1, &srv);
    ID3D11DeviceContext_Draw(D->c, 3, 0);
    ID3D11DeviceContext_OMSetRenderTargets(D->c, 0, NULL, NULL);
    ID3D11DeviceContext_CopyResource(D->c, (ID3D11Resource *)rb, (ID3D11Resource *)rt2);
    compare(rb, D, f, model, tw, th, head, "draw");
    ID3D11DeviceContext_CopyResource(D->c, (ID3D11Resource *)rb, (ID3D11Resource *)tex);
    compare(rb, D, f, model, tw, th, head, "copy");
}

static void run_combo(int fmt, int tw, int th, const char *only)
{
    finfo f = get_finfo(fmt);
    ID3D11Texture2D *tex = NULL, *texb = NULL, *rt2 = NULL, *rb = NULL;
    ID3D11ShaderResourceView *srv = NULL;
    ID3D11RenderTargetView *rtv = NULL, *rtv2 = NULL, *rtvb = NULL;
    px *model = (px *)malloc(sizeof(px) * (size_t)tw * (size_t)th);
    char head[200];
    int op, variant, x, nvar = (g_shared && g_b.d) ? 2 : 1;
    const UINT misc = g_shared ? D3D11_RESOURCE_MISC_SHARED : 0;

    tex = mk_tex(&g_a, tw, th, fmt, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, misc, NULL);
    rt2 = mk_tex(&g_a, tw, th, fmt, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0, NULL);
    rb = mk_tex(&g_a, tw, th, fmt, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, NULL);
    if (!tex || !rt2 || !rb || FAILED(ID3D11Device_CreateShaderResourceView(g_a.d, (ID3D11Resource *)tex, NULL, &srv)) || FAILED(ID3D11Device_CreateRenderTargetView(g_a.d, (ID3D11Resource *)tex, NULL, &rtv)) ||
        FAILED(ID3D11Device_CreateRenderTargetView(g_a.d, (ID3D11Resource *)rt2, NULL, &rtv2))) {
        g_total++; printf("fmt %d %dx%d: FAIL create target / views\n", fmt, tw, th); return;
    }
    if (nvar == 2) {
        IDXGIResource *dr = NULL;
        HANDLE h = NULL;

        if (SUCCEEDED(ID3D11Texture2D_QueryInterface(tex, &IID_IDXGIResource, (void **)&dr))) { IDXGIResource_GetSharedHandle(dr, &h); IDXGIResource_Release(dr); }
        if (!h || FAILED(ID3D11Device_OpenSharedResource(g_b.d, h, &IID_ID3D11Texture2D, (void **)&texb)) || FAILED(ID3D11Device_CreateRenderTargetView(g_b.d, (ID3D11Resource *)texb, NULL, &rtvb))) {
            printf("fmt %d %dx%d: dev2 open of the shared handle failed, variant skipped\n", fmt, tw, th); nvar = 1;
        }
    }
    for (x = 0; x < tw * th; x++) model[x] = base(&f);
    clear_base(&g_a, tex, rtv, &f, tw, th);
    snprintf(head, sizeof head, "fmt %d %dx%d op base dev1", fmt, tw, th);
    read_back(&g_a, tex, srv, rt2, rtv2, rb, &f, model, tw, th, head);
    for (op = 0; op < OP_N; op++) {
        if (only && !strstr(g_opname[op], only)) continue;
        for (variant = 0; variant < nvar; variant++) {
            struct dev *D = variant ? &g_b : &g_a;
            ID3D11Texture2D *t = variant ? texb : tex;
            ID3D11RenderTargetView *v = variant ? rtvb : rtv;

            for (x = 0; x < tw * th; x++) model[x] = base(&f);
            clear_base(&g_a, tex, rtv, &f, tw, th);
            if (variant) wait_gpu(&g_a);
            if (!apply_op(D, t, v, &f, tw, th, op, model)) { g_total++; printf("fmt %d %dx%d op %s dev%d: FAIL source create / map\n", fmt, tw, th, g_opname[op], variant + 1); continue; }
            if (variant) wait_gpu(&g_b);
            snprintf(head, sizeof head, "fmt %d %dx%d op %s dev%d", fmt, tw, th, g_opname[op], variant + 1);
            read_back(&g_a, tex, srv, rt2, rtv2, rb, &f, model, tw, th, head);
        }
    }
    ID3D11ShaderResourceView_Release(srv); ID3D11RenderTargetView_Release(rtv); ID3D11RenderTargetView_Release(rtv2);
    if (rtvb) ID3D11RenderTargetView_Release(rtvb);
    if (texb) ID3D11Texture2D_Release(texb);
    ID3D11Texture2D_Release(tex); ID3D11Texture2D_Release(rt2); ID3D11Texture2D_Release(rb);
    free(model);
}


/* --selftest: which way of making a known image in a render target works at all (the probe's base step), nonshared or shared per --nonshared */
static void selftest(int fmt)
{
    finfo f = get_finfo(fmt);
    const int tw = 32, th = 32;
    ID3D11Texture2D *tex = mk_tex(&g_a, tw, th, fmt, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, g_shared ? D3D11_RESOURCE_MISC_SHARED : 0, NULL);
    ID3D11Texture2D *rb = mk_tex(&g_a, tw, th, fmt, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, NULL);
    ID3D11RenderTargetView *rtv = NULL;
    static const float cols[5][4] = { { 0.25f, 0.5f, 0.75f, 1.0f }, { 1, 1, 1, 1 }, { 0, 0, 0, 0 }, { 1, 0, 0, 1 }, { 0.0627451f, 0.1254902f, 0.1882353f, 1.0f } };
    int i, k;

    if (!tex || !rb || FAILED(ID3D11Device_CreateRenderTargetView(g_a.d, (ID3D11Resource *)tex, NULL, &rtv))) { printf("selftest: create failed\n"); return; }
    for (i = 0; i < 5; i++)
        for (k = 0; k < 2; k++) {
            D3D11_MAPPED_SUBRESOURCE m;
            px p0, p1;

            ID3D11DeviceContext_ClearRenderTargetView(g_a.c, rtv, cols[i]);
            if (k) wait_gpu(&g_a);
            ID3D11DeviceContext_CopyResource(g_a.c, (ID3D11Resource *)rb, (ID3D11Resource *)tex);
            if (FAILED(ID3D11DeviceContext_Map(g_a.c, (ID3D11Resource *)rb, 0, D3D11_MAP_READ, 0, &m))) { printf("selftest: map failed\n"); continue; }
            p0 = unpack(&f, (const unsigned char *)m.pData); p1 = unpack(&f, (const unsigned char *)m.pData + 16 * m.RowPitch + 16 * f.bpp);
            printf("selftest fmt %d ClearRTV(%.3f %.3f %.3f %.3f)%s -> copy readback px(0,0) %02x %02x %02x %02x px(16,16) %02x %02x %02x %02x\n", fmt, cols[i][0], cols[i][1], cols[i][2], cols[i][3], k ? " +wait" : "",
                   p0.v[0], p0.v[1], p0.v[2], p0.v[3], p1.v[0], p1.v[1], p1.v[2], p1.v[3]);
            ID3D11DeviceContext_Unmap(g_a.c, (ID3D11Resource *)rb, 0);
        }
}

static IDXGIAdapter1 *pick_hw_adapter(IDXGIFactory1 *fc)
{
    IDXGIAdapter1 *a = NULL;
    UINT i;

    for (i = 0; IDXGIFactory1_EnumAdapters1(fc, i, &a) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d;
        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(a, &d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && !(d.VendorId == 0x1414 && d.DeviceId == 0x8c)) return a;
        IDXGIAdapter1_Release(a); a = NULL;
    }
    return NULL;
}

static ID3DBlob *compile(const char *entry, const char *target)
{
    ID3DBlob *b = NULL, *e = NULL;
    HRESULT hr = D3DCompile(g_hlsl, sizeof g_hlsl - 1, "gpuonly1x1.hlsl", NULL, NULL, entry, target, 0, 0, &b, &e);
    if (FAILED(hr)) { printf("gpuonly1x1: D3DCompile %s hr 0x%08lx %s\n", entry, (unsigned long)hr, e ? (char *)ID3D10Blob_GetBufferPointer(e) : ""); return NULL; }
    return b;
}

static int mk_dev(struct dev *D, IDXGIAdapter1 *ad, int warp)
{
    HRESULT hr = D3D11CreateDevice(warp ? NULL : (IDXGIAdapter *)ad, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &D->d, NULL, &D->c);
    if (FAILED(hr)) { printf("gpuonly1x1: D3D11CreateDevice hr 0x%08lx\n", (unsigned long)hr); return 0; }
    if (FAILED(ID3D11DeviceContext_QueryInterface(D->c, &IID_ID3D11DeviceContext1, (void **)&D->c1))) { printf("gpuonly1x1: no ID3D11DeviceContext1 (ClearView)\n"); return 0; }
    return 1;
}

int main(int argc, char **argv)
{
    int warp = 0, only_fmt = 0, i, size_sel = 0, nodev2 = 0, selftest_on = 0;
    const char *only = NULL;
    static const int fmts[4] = { DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8X8_UNORM, DXGI_FORMAT_A8_UNORM };
    IDXGIFactory1 *fac = NULL;
    IDXGIAdapter1 *ad = NULL;
    ID3DBlob *vb, *pb;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--adapter") && i + 1 < argc) warp = !strcmp(argv[++i], "warp");
        else if (!strcmp(argv[i], "--format") && i + 1 < argc) only_fmt = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) size_sel = !strcmp(argv[++i], "small") ? 1 : 2;
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "--nonshared")) g_shared = 0;
        else if (!strcmp(argv[i], "--nodev2")) nodev2 = 1;
        else if (!strcmp(argv[i], "--base") && i + 1 < argc) g_basemode = !strcmp(argv[++i], "upd");
        else if (!strcmp(argv[i], "--flushbase")) g_flushbase = 1;
        else if (!strcmp(argv[i], "--selftest")) selftest_on = 1;
        else if (!strcmp(argv[i], "--basenz")) g_basenz = 1;
        else if (!strcmp(argv[i], "--verbose")) g_verbose = 1;
        else { fprintf(stderr, "usage: gpuonly1x1 [--adapter hw|warp] [--format 87|88|28|65] [--size small|large] [--only SUBSTR] [--nonshared] [--nodev2] [--base clear|upd] [--flushbase] [--selftest] [--basenz] [--verbose]\n"); return 2; }
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac))) { printf("gpuonly1x1: CreateDXGIFactory1 failed\n"); return 1; }
    if (!warp && (ad = pick_hw_adapter(fac)) == NULL) { printf("gpuonly1x1: no hardware adapter\n"); return 1; }
    if (!mk_dev(&g_a, ad, warp)) return 1;
    if (!nodev2 && g_shared && !mk_dev(&g_b, ad, warp)) { printf("gpuonly1x1: second device failed, dev2 variant skipped\n"); memset(&g_b, 0, sizeof g_b); }
    if (warp) printf("gpuonly1x1: adapter WARP\n");
    else { DXGI_ADAPTER_DESC1 d; IDXGIAdapter1_GetDesc1(ad, &d); printf("gpuonly1x1: adapter %ls vendor 0x%04x device 0x%04x shared %d dev2 %d\n", d.Description, d.VendorId, d.DeviceId, g_shared, g_b.d != NULL); }
    vb = compile("vs", "vs_4_0"); pb = compile("ps", "ps_4_0");
    if (!vb || !pb || FAILED(ID3D11Device_CreateVertexShader(g_a.d, ID3D10Blob_GetBufferPointer(vb), ID3D10Blob_GetBufferSize(vb), NULL, &g_vs)) ||
        FAILED(ID3D11Device_CreatePixelShader(g_a.d, ID3D10Blob_GetBufferPointer(pb), ID3D10Blob_GetBufferSize(pb), NULL, &g_ps))) { printf("gpuonly1x1: shader setup failed\n"); return 1; }
    if (selftest_on) { selftest(only_fmt ? only_fmt : 87); return 0; }
    for (i = 0; i < 4; i++) {
        if (only_fmt && only_fmt != fmts[i]) continue;
        if (size_sel != 2) run_combo(fmts[i], 32, 32, only);
        if (size_sel != 1) run_combo(fmts[i], 2272, 288, only);
    }
    printf("gpuonly1x1: R-only losses %d\n", g_ronly);
    printf("gpuonly1x1: summary %d/%d %s\n", g_pass, g_total, g_pass == g_total ? "ALL MATCH" : "MISMATCH");
    return g_pass == g_total ? 0 : 1;
}
