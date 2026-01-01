// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#define _CRT_SECURE_NO_WARNINGS
/* msblend: 4x MSAA destination-reading blend vs the same blend at 1x (MSCOLOR5's deciding experiment).
 *
 * Usage: msblend.exe [--adapter hw|warp|nvidia|N] [--only MODE] [--opaque] [--list]
 *   hw (default): the first DXGI adapter that is not a software / Basic Render adapter; nvidia: first vendor 0x10DE adapter;
 *   N: DXGI adapter index (--list prints them); warp: the WARP device.  No window: runs over ssh.
 * For each of 13 modes (none, alpha add pre sub rsub min max mul bc sat inv dstc; the state of each is the MODES table of
 * tools/agx3c/tests/test_mscolor5.py): a 64x64 RGBA8 target is filled with a known opaque-colour gradient (blend off), then a
 * triangle (0,0)-(64,0)-(0,64) with a known source colour and the mode's blend covers its upper-left half.  4x: the target has
 * 4 samples and is resolved; 1x: the same on a 1-sample target.  Reference images (1x): D = gradient only, B = the blend over
 * the whole target (the full-coverage blend result), H = the half triangle.  A separate 4x pass (white on black, no blend)
 * gives the per-pixel sample count c (0..4) by resolve.  Checks, per pixel:
 *   c == 4: 4x equals 1x half H (within 1 LSB); c == 0: equals D (1 LSB); 0 < c < 4 (edge): equals (c*B + (4-c)*D)/4 (2 LSB).
 *   The 1x half itself must be B where covered and D elsewhere (else the 1x side is not trustworthy: reported as 1x-BAD).
 * Dest alpha varies (0.25 .. 1.0 along x) so the alpha factors of mul / sat / inv are not degenerate; --opaque makes it 1.
 * Output: one line per mode: "mode NAME: PASS|FAIL <counts> first (x,y) c C got R G B A exp R G B A", then "msblend: summary P/T".
 * Exit code = the number of failing modes (not-run modes count as failing). */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 64
#define H 64

struct mode {
    const char *name;
    int blend; /* 0 = blend off */
    D3D11_BLEND_OP op, opa;
    D3D11_BLEND sc, dc, sa, da;
};
#define B_(n, op, sc, dc, opa, sa, da) { n, 1, D3D11_BLEND_OP_##op, D3D11_BLEND_OP_##opa, D3D11_BLEND_##sc, D3D11_BLEND_##dc, D3D11_BLEND_##sa, D3D11_BLEND_##da }
static const struct mode g_modes[] = {
    { "none", 0, 0, 0, 0, 0, 0, 0 },
    B_("alpha", ADD, SRC_ALPHA, INV_SRC_ALPHA, ADD, ONE, INV_SRC_ALPHA),
    B_("add", ADD, ONE, ONE, ADD, ONE, ONE),
    B_("pre", ADD, ONE, INV_SRC_ALPHA, ADD, ONE, INV_SRC_ALPHA),
    B_("sub", SUBTRACT, SRC_ALPHA, ONE, SUBTRACT, ONE, ONE),
    B_("rsub", REV_SUBTRACT, SRC_ALPHA, ONE, REV_SUBTRACT, ONE, ONE),
    B_("min", MIN, ONE, ONE, MIN, ONE, ONE),
    B_("max", MAX, ONE, ONE, MAX, ONE, ONE),
    B_("mul", ADD, DEST_COLOR, ZERO, ADD, DEST_ALPHA, ZERO),
    B_("bc", ADD, BLEND_FACTOR, INV_BLEND_FACTOR, ADD, SRC_ALPHA, INV_SRC_ALPHA),
    B_("sat", ADD, SRC_ALPHA_SAT, ONE, ADD, ONE, ONE),
    B_("inv", ADD, INV_SRC_ALPHA, SRC_ALPHA, ADD, INV_SRC_ALPHA, SRC_ALPHA),
    B_("dstc", ADD, ZERO, SRC_COLOR, ADD, ZERO, SRC_ALPHA),
};
#define NMODES ((int)(sizeof g_modes / sizeof g_modes[0]))

static const char g_hlsl[] =
    "static const float2 hp[3] = { float2(-1, 1), float2(1, 1), float2(-1, -1) };\n"   /* upper-left half of the target */
    "static const float2 fp[3] = { float2(-1, 1), float2(3, 1), float2(-1, -3) };\n"   /* the whole target */
    "float4 vsh(uint id : SV_VertexID) : SV_Position { return float4(hp[id], 0, 1); }\n"
    "float4 vsf(uint id : SV_VertexID) : SV_Position { return float4(fp[id], 0, 1); }\n"
    "float4 vshd(uint id : SV_VertexID) : SV_Position { return float4(hp[id], 0.7, 1); }\n"     /* MSDEPTH: the half triangle behind the gradient */
    "float4 vshn(uint id : SV_VertexID) : SV_Position { return float4(hp[id], 0.3, 1); }\n"     /* MSDEPTH: the half triangle in front of it */
    "float4 vsfd(uint id : SV_VertexID) : SV_Position { return float4(fp[id], 0.5, 1); }\n"     /* MSDEPTH: the gradient at 0.5 */
    "float g_opaque;\n"
    "float4 psgrad(float4 p : SV_Position) : SV_Target { float2 q = floor(p.xy) / 63.0;\n"
    "  return float4(q.x, q.y, frac((floor(p.x) + 2.0 * floor(p.y)) / 16.0), g_opaque > 0.5 ? 1.0 : 0.25 + 0.75 * q.x); }\n"
    "float4 pssrc(float4 p : SV_Position) : SV_Target { return float4(0.8, 0.4, 0.2, 0.6); }\n"
    "cbuffer cs : register(b1) { float4 g_src; };\n"
    "float4 pssrcb(float4 p : SV_Position) : SV_Target { return g_src; }\n"
    "float4 pssrcm(float4 p : SV_Position) : SV_Target { return float4(0.8, 0.4, 0.2, 0.6) * g_src; }\n"
    "float4 pswhite(float4 p : SV_Position) : SV_Target { return float4(1, 1, 1, 1); }\n";

static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;
static ID3D11VertexShader *g_vsh, *g_vsf, *g_vshd, *g_vshn, *g_vsfd;
static ID3D11PixelShader *g_psgrad, *g_pssrc, *g_pswhite;
static ID3D11Buffer *g_cb, *g_cb1;

typedef unsigned char img_t[H][W][4];

static int compile(const char *entry, const char *prof, ID3DBlob **b)
{
    ID3DBlob *err = NULL;
    HRESULT hr = D3DCompile(g_hlsl, sizeof g_hlsl - 1, "msblend", NULL, NULL, entry, prof, 0, 0, b, &err);
    if (FAILED(hr)) { printf("D3DCompile %s: 0x%08lx %s\n", entry, (unsigned long)hr, err ? (char *)ID3D10Blob_GetBufferPointer(err) : ""); return 0; }
    return 1;
}

static int make_shaders(int opaque)
{
    ID3DBlob *b;
    D3D11_BUFFER_DESC bd;
    D3D11_SUBRESOURCE_DATA sd;
    float cb[4] = { opaque ? 1.0f : 0.0f, 0, 0, 0 };

    if (!compile("vsh", "vs_5_0", &b)) return 0;
    ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_vsh);
    if (!compile("vsf", "vs_5_0", &b)) return 0;
    ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_vsf);
    if (!compile("vshd", "vs_5_0", &b)) return 0;
    ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_vshd);
    if (!compile("vshn", "vs_5_0", &b)) return 0;
    ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_vshn);
    if (!compile("vsfd", "vs_5_0", &b)) return 0;
    ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_vsfd);
    if (!compile("psgrad", "ps_5_0", &b)) return 0;
    ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_psgrad);
    if (!compile(getenv("MSB_CBSRC") ? (getenv("MSB_CBSRC")[0] == '2' ? "pssrcm" : "pssrcb") : "pssrc", "ps_5_0", &b)) return 0;     /* S9: MSB_CBSRC = the source colour from the constant buffer b1 (the g8_ms4_blend shape) */
    ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_pssrc);
    if (!compile("pswhite", "ps_5_0", &b)) return 0;
    ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_pswhite);
    memset(&bd, 0, sizeof bd); bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_IMMUTABLE; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    sd.pSysMem = cb; sd.SysMemPitch = sd.SysMemSlicePitch = 0;
    if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, &sd, &g_cb))) return 0;
    {
        float cb1[4] = { 0.8f, 0.4f, 0.2f, 0.6f };

        if (getenv("MSB_CBSRC") && getenv("MSB_CBSRC")[0] == '2') cb1[0] = cb1[1] = cb1[2] = cb1[3] = 1.0f;

        sd.pSysMem = cb1;
        if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, &sd, &g_cb1))) return 0;
    }
    return g_vsh && g_vsf && g_psgrad && g_pssrc && g_pswhite;
}

/* One render: target of `count` samples, gradient (unless clear_only), then the source triangle (half / full / none = 0) with
 * mode m (NULL = no blend), resolve, read back into out.  what: 0 gradient only, 1 half, 2 full, 3 coverage (clear 0, white half). */
static int render(int count, const struct mode *m, int what, img_t out)
{
    D3D11_TEXTURE2D_DESC d;
    ID3D11Texture2D *rt = NULL, *rs = NULL, *st = NULL, *dt = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    ID3D11DepthStencilView *dsv = NULL;
    ID3D11DepthStencilState *dss = NULL;
    const int zmode = (count == 4 && getenv("MSB_DEPTH")) ? atoi(getenv("MSB_DEPTH")) : 0;   /* MSDEPTH (4x only: the 1x references stay depth-less): 1 = a 4x D32_FLOAT depth with the half triangle BEHIND the gradient (hidden), 2 = IN FRONT (as without depth) */
    ID3D11BlendState *bs = NULL;
    D3D11_BLEND_DESC bdsc;
    D3D11_VIEWPORT vp;
    D3D11_MAPPED_SUBRESOURCE mp;
    const float zero4[4] = { 0, 0, 0, 0 }, bf[4] = { 0.3f, 0.6f, 0.9f, 0.5f };
    int y, ok = 0;

    memset(&d, 0, sizeof d);
    d.Width = W; d.Height = H; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = count; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &rt))) { printf("  CreateTexture2D %dx failed\n", count); return 0; }
    d.SampleDesc.Count = 1;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &rs))) goto done;
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &st))) goto done;
    if (FAILED(ID3D11Device_CreateRenderTargetView(g_dev, (ID3D11Resource *)rt, NULL, &rtv))) goto done;

    if (zmode) {
        D3D11_TEXTURE2D_DESC zd = d;
        D3D11_DEPTH_STENCIL_DESC zs;

        zd.Format = DXGI_FORMAT_D32_FLOAT; zd.SampleDesc.Count = count; zd.Usage = D3D11_USAGE_DEFAULT; zd.BindFlags = D3D11_BIND_DEPTH_STENCIL; zd.CPUAccessFlags = 0;
        if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &zd, NULL, &dt))) { printf("  CreateTexture2D D32_FLOAT %dx failed\n", count); goto done; }
        if (FAILED(ID3D11Device_CreateDepthStencilView(g_dev, (ID3D11Resource *)dt, NULL, &dsv))) { printf("  CreateDepthStencilView %dx failed\n", count); goto done; }
        memset(&zs, 0, sizeof zs); zs.DepthEnable = TRUE; zs.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; zs.DepthFunc = D3D11_COMPARISON_LESS;
        if (FAILED(ID3D11Device_CreateDepthStencilState(g_dev, &zs, &dss))) goto done;
    }
    memset(&bdsc, 0, sizeof bdsc);
    bdsc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (m && m->blend) {
        bdsc.RenderTarget[0].BlendEnable = TRUE;
        bdsc.RenderTarget[0].BlendOp = m->op; bdsc.RenderTarget[0].BlendOpAlpha = m->opa;
        bdsc.RenderTarget[0].SrcBlend = m->sc; bdsc.RenderTarget[0].DestBlend = m->dc;
        bdsc.RenderTarget[0].SrcBlendAlpha = m->sa; bdsc.RenderTarget[0].DestBlendAlpha = m->da;
    }
    if (FAILED(ID3D11Device_CreateBlendState(g_dev, &bdsc, &bs))) goto done;
    memset(&vp, 0, sizeof vp); vp.Width = W; vp.Height = H; vp.MaxDepth = 1;
    ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &vp);
    ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &rtv, dsv);
    if (dss) ID3D11DeviceContext_OMSetDepthStencilState(g_ctx, dss, 0);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_PSSetConstantBuffers(g_ctx, 0, 1, &g_cb);
    ID3D11DeviceContext_PSSetConstantBuffers(g_ctx, 1, 1, &g_cb1);
    {   /* S9: MSB_CLEAR=r,g,b,a (0..1) replaces the clear colour of the 4x render only */
        float cc[4] = { 0, 0, 0, 0 };
        const char *ce = count == 4 ? getenv("MSB_CLEAR") : NULL;

        if (ce && sscanf(ce, "%f,%f,%f,%f", &cc[0], &cc[1], &cc[2], &cc[3]) == 4)
            ID3D11DeviceContext_ClearRenderTargetView(g_ctx, rtv, cc);
        else
            ID3D11DeviceContext_ClearRenderTargetView(g_ctx, rtv, zero4);
    }
    if (dsv) ID3D11DeviceContext_ClearDepthStencilView(g_ctx, dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
    if (what != 3 && !(count == 4 && getenv("MSB_NOGRAD"))) {     /* S9: MSB_NOGRAD = the 4x pass is the blend draw alone over the clear */
        ID3D11DeviceContext_OMSetBlendState(g_ctx, NULL, NULL, 0xffffffff);
        ID3D11DeviceContext_VSSetShader(g_ctx, zmode ? g_vsfd : g_vsf, NULL, 0);
        ID3D11DeviceContext_PSSetShader(g_ctx, g_psgrad, NULL, 0);
        ID3D11DeviceContext_Draw(g_ctx, 3, 0);
    }
    if (what == 1 || what == 2 || what == 3) {
        ID3D11DeviceContext_OMSetBlendState(g_ctx, bs, bf, 0xffffffff);
        ID3D11DeviceContext_VSSetShader(g_ctx, what == 2 ? g_vsf : zmode == 1 ? g_vshd : zmode == 2 ? g_vshn : g_vsh, NULL, 0);
        ID3D11DeviceContext_PSSetShader(g_ctx, what == 3 ? g_pswhite : g_pssrc, NULL, 0);
        ID3D11DeviceContext_Draw(g_ctx, 3, 0);
    }
    if (count > 1) ID3D11DeviceContext_ResolveSubresource(g_ctx, (ID3D11Resource *)rs, 0, (ID3D11Resource *)rt, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    else ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)rs, (ID3D11Resource *)rt);
    ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)st, (ID3D11Resource *)rs);
    if (FAILED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &mp))) goto done;
    for (y = 0; y < H; y++) memcpy(out[y], (const unsigned char *)mp.pData + (size_t)y * mp.RowPitch, W * 4);
    ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)st, 0);
    ok = 1;
done:
    ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 0, NULL, NULL);
    if (bs) ID3D11BlendState_Release(bs);
    if (dss) ID3D11DepthStencilState_Release(dss);
    if (dsv) ID3D11DepthStencilView_Release(dsv);
    if (dt) ID3D11Texture2D_Release(dt);
    if (rtv) ID3D11RenderTargetView_Release(rtv);
    if (st) ID3D11Texture2D_Release(st);
    if (rs) ID3D11Texture2D_Release(rs);
    if (rt) ID3D11Texture2D_Release(rt);
    return ok;
}

static int near_(const unsigned char *a, const unsigned char *b, int tol)
{
    int c;
    for (c = 0; c < 4; c++) if (abs((int)a[c] - (int)b[c]) > tol) return 0;
    return 1;
}

static int g_cov[H][W];

static int run_mode(const struct mode *m)
{
    static img_t B, Hh, Q, D;
    int x, y, nc4 = 0, nc0 = 0, ne = 0, bad4 = 0, bad0 = 0, bade = 0, bad1 = 0, fx = -1, fy = -1, fc = 0;
    unsigned char fgot[4] = { 0 }, fexp[4] = { 0 };
    const char *why = "";

    if (!render(1, m, 0, D) || !render(1, m, 2, B) || !render(1, m, 1, Hh) || !render(4, m, 1, Q)) { printf("mode %s: FAIL render error\n", m->name); return 0; }
    if (getenv("MSB_DEPTH") && atoi(getenv("MSB_DEPTH")) == 1) {      /* MSDEPTH: the triangle lies behind the gradient (depth LESS): the 4x result equals the (depth-less 1x) gradient D everywhere */
        int b1 = 0, b4 = 0;   /* b1: unused (the 1x references have no depth) */

        for (y = 0; y < H; y++)
            for (x = 0; x < W; x++) {
                if (!near_(Q[y][x], D[y][x], 1)) { if (!b4) { fx = x; fy = y; memcpy(fgot, Q[y][x], 4); memcpy(fexp, D[y][x], 4); } b4++; }
            }
        printf("mode %s: %s depth-hidden 1x-bad %d 4x-bad %d of %d", m->name, (b1 || b4) ? "FAIL" : "PASS", b1, b4, W * H);
        if (b4) printf(" first (%d,%d) got %02x %02x %02x %02x exp %02x %02x %02x %02x", fx, fy, fgot[0], fgot[1], fgot[2], fgot[3], fexp[0], fexp[1], fexp[2], fexp[3]);
        printf("\n");
        return !(b1 || b4);
    }
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            int c = g_cov[y][x], k;
            unsigned char e[4];
            const unsigned char *got = Q[y][x];
            int ok;

            /* 1x side self-check: covered pixels (centre inside) equal B, the others D */
            if (c == 4 || c == 0) {
                ok = near_(Hh[y][x], c == 4 ? B[y][x] : D[y][x], 1);
                if (!ok) { bad1++; if (fx < 0) { fx = x; fy = y; fc = c; memcpy(fgot, Hh[y][x], 4); memcpy(fexp, c == 4 ? B[y][x] : D[y][x], 4); why = " 1x-BAD"; } }
            }
            if (c == 4) { nc4++; memcpy(e, Hh[y][x], 4); ok = near_(got, e, 1); if (!ok) bad4++; }
            else if (c == 0) { nc0++; memcpy(e, D[y][x], 4); ok = near_(got, e, 1); if (!ok) bad0++; }
            else {
                ne++;
                for (k = 0; k < 4; k++) e[k] = (unsigned char)((c * B[y][x][k] + (4 - c) * D[y][x][k] + 2) / 4);
                ok = near_(got, e, 2); if (!ok) bade++;
            }
            if (!ok && fx < 0) { fx = x; fy = y; fc = c; memcpy(fgot, got, 4); memcpy(fexp, e, 4); why = ""; }
        }
    if (getenv("MSB_MAP")) {     /* S9: per-pixel map of the 4x result: # covered ok, . covered bad, - uncovered ok, u uncovered bad, e / E edge ok / bad */
        for (y = 0; y < H; y++) {
            char row[W + 1];

            for (x = 0; x < W; x++) {
                int c = g_cov[y][x], k;
                unsigned char e[4];

                if (c == 4) row[x] = near_(Q[y][x], Hh[y][x], 1) ? '#' : '.';
                else if (c == 0) row[x] = near_(Q[y][x], D[y][x], 1) ? '-' : 'u';
                else { for (k = 0; k < 4; k++) e[k] = (unsigned char)((c * B[y][x][k] + (4 - c) * D[y][x][k] + 2) / 4); row[x] = near_(Q[y][x], e, 2) ? 'e' : 'E'; }
            }
            row[W] = 0;
            printf("map %02d %s\n", y, row);
        }
        printf("px(8,8) got %02x %02x %02x %02x  px(20,4) got %02x %02x %02x %02x  px(4,20) got %02x %02x %02x %02x\n", Q[8][8][0], Q[8][8][1], Q[8][8][2], Q[8][8][3], Q[4][20][0], Q[4][20][1], Q[4][20][2], Q[4][20][3], Q[20][4][0], Q[20][4][1], Q[20][4][2], Q[20][4][3]);
    }
    {
        int fail = bad4 || bad0 || bade || bad1;
        printf("mode %s: %s covered %d/%d edge %d/%d uncovered %d/%d 1x-bad %d", m->name, fail ? "FAIL" : "PASS", nc4 - bad4, nc4, ne - bade, ne, nc0 - bad0, nc0, bad1);
        if (fail && fx >= 0) printf(" first (%d,%d) c %d%s got %02x %02x %02x %02x exp %02x %02x %02x %02x", fx, fy, fc, why, fgot[0], fgot[1], fgot[2], fgot[3], fexp[0], fexp[1], fexp[2], fexp[3]);
        printf("\n");
        return !fail;
    }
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
    int i, opaque = 0, list = 0, pass = 0, total = 0, fails = 0;
    IDXGIFactory1 *fac = NULL;
    IDXGIAdapter1 *ad = NULL;
    D3D_FEATURE_LEVEL fl;
    UINT q = 0;
    HRESULT hr;
    static img_t Cv;
    int x, y;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--adapter") && i + 1 < argc) sel = argv[++i];
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "--opaque")) opaque = 1;
        else if (!strcmp(argv[i], "--list")) list = 1;
        else { fprintf(stderr, "usage: msblend [--adapter hw|warp|nvidia|N] [--only MODE] [--opaque] [--list]\n"); return 99; }
    }
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac))) { printf("msblend: no DXGI factory\n"); return 99; }
    if (!strcmp(sel, "warp")) {
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &g_dev, &fl, &g_ctx);
        printf("msblend: adapter WARP\n");
    } else {
        DXGI_ADAPTER_DESC1 d;
        ad = pick(fac, sel, list);
        if (!ad) { printf("msblend: adapter '%s' not found\n", sel); return 99; }
        IDXGIAdapter1_GetDesc1(ad, &d);
        printf("msblend: adapter %ls vendor 0x%04x device 0x%04x\n", d.Description, d.VendorId, d.DeviceId);
        hr = D3D11CreateDevice((IDXGIAdapter *)ad, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &g_dev, &fl, &g_ctx);
    }
    if (FAILED(hr)) { printf("msblend: D3D11CreateDevice 0x%08lx\n", (unsigned long)hr); return 99; }
    hr = ID3D11Device_CheckMultisampleQualityLevels(g_dev, DXGI_FORMAT_R8G8B8A8_UNORM, 4, &q);
    if (FAILED(hr) || q == 0) { printf("msblend: 4x RGBA8 not supported (hr 0x%08lx quality %u)\n", (unsigned long)hr, q); return 99; }
    if (!make_shaders(opaque)) { printf("msblend: shader setup failed\n"); return 99; }

    /* coverage pass: white half triangle on black at 4x, resolve -> c = round(v * 4 / 255) */
    if (!render(4, &g_modes[0], 3, Cv)) { printf("msblend: coverage pass failed\n"); return 99; }
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            int v = Cv[y][x][0], c = (v * 4 + 127) / 255;
            if (abs(v - c * 255 / 4) > 2) printf("msblend: warning odd coverage value %d at (%d,%d)\n", v, x, y);
            g_cov[y][x] = c;
        }
    for (i = 0; i < NMODES; i++) {
        if (only && strcmp(only, g_modes[i].name)) continue;
        total++;
        if (run_mode(&g_modes[i])) pass++; else fails++;
    }
    printf("msblend: summary %d/%d\n", pass, total);
    return fails;
}
