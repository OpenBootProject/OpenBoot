// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* hoverpass: the Explorer ribbon hover pass (HOVERDEC P2, RIBBON.md).  Explorer redraws one ribbon button (Sort 790,185-965,259, not 32-aligned) into one of its 3 shared GPU-only RGBA8 2272x288
 * layout-1 surfaces: copy-forward of the button rect from the previous buffer, an opaque rect, a translucent nine-slice rounded rect (pipeline 4c27c6 / cc4a9f: t0 = a 1024 BGRA8 atlas, t1 = a 704 A8 mask,
 * premultiplied blend) and a glyph pass (A8 mask x colour).  Result on the panel: exact (255,0,255) / (0,255,0) pixels in an 8-px frame and at glyph edges.
 *
 * Usage: copysizes_hoverpass.exe [--phase tex|frame|math|all] [--all] [--fmt 28|87] [--sc 0|1] [--cf 0|1] [--mask draw|upload] [--when same|earlier] [--f16 0|1] [--nonshared]
 *                                [--size WxH] [--frames N] [--verbose] [--selftest] [--dump]
 *   Runs every cell on the hardware adapter and on a WARP device in one process and compares the WHOLE target after every frame (tolerance 2), and counts the exact magenta / green pixels near the button.
 * Cells (the first mismatching cell names the cause, see RIBBON.md):
 *   tex   : the atlas and the mask are written (upload by UpdateSubresource at non-32-aligned boxes = the gpu_only_blit_from copy pass, or drawn into), then Load()ed 1:1 into a plain RT and compared:
 *           stale / partially stored / wrongly decompressed texels show here, before any later draw is involved.  Variants: when=same (the sampling pass follows in the same list) / earlier (Flush between).
 *   frame : the hover sequence above, 12 frames over 3 buffers (hover, unhover alternating), per cell:  fmt 28 / 87, sc 1 (scissor = button) / 0 (none), cf 1 / 0 (copy-forward), mask draw / upload,
 *           when same / earlier (the mask is rewritten every frame before the passes, or once at start), f16 (min16float varyings in the nine-slice pixel shader).  --all runs the 2^6 matrix, default the 6 axis cells.
 *   math  : the pixel shader arithmetic of a rounded-rect distance (NaN / inf / 0 cases, saturate, min, max, normalize, rcp, f16) on a 64x1 RT: tests 'saturated 0 / 255 = inf / NaN'.
 * Output: one line per cell "cell <name> : MATCH | MISMATCH ..." and "hoverpass: summary P/T"; exit 0 if all MATCH. */
#define _CRT_SECURE_NO_WARNINGS
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define NB 3
#define AT 1024
#define MK 704
#define SPW 34   /* the nine-slice sprite of the atlas: 34x34, corner 8 */

static const char g_hlsl[] =
    "cbuffer C : register(b0) { float4 rect; float4 tgt; float4 col; float4 par; };\n"
    "Texture2D<float4> t0 : register(t0);\n"
    "Texture2D<float4> t1 : register(t1);\n"
    "SamplerState sl : register(s0);\n"
    "SamplerState sp : register(s1);\n"
    "struct VO { float4 pos : SV_Position; float2 loc : TEXCOORD0; };\n"
    "VO vs(uint id : SV_VertexID) {\n"
    "  float2 c = float2(id & 1, id >> 1);\n"
    "  float2 p = lerp(rect.xy, rect.zw, c);\n"
    "  VO o; o.pos = float4(p.x / tgt.x * 2 - 1, 1 - p.y / tgt.y * 2, 0, 1); o.loc = p - rect.xy; return o; }\n"
    "float4 ps_solid(VO i) : SV_Target { return col; }\n"
    /* the nine-slice rounded rect: atlas sprite at (par.x, par.y) 34x34, corner 8; the mask sampled at the same fractional position (par.z, par.w) */
    "float4 ps_nine(VO i) : SV_Target {\n"
    "  float2 sz = rect.zw - rect.xy; float2 l = i.loc;\n"
    "  float2 u;\n"
    "  u.x = l.x < 8 ? l.x : (l.x >= sz.x - 8 ? 34 - (sz.x - l.x) : 8 + (l.x - 8) * (18 / (sz.x - 16)));\n"
    "  u.y = l.y < 8 ? l.y : (l.y >= sz.y - 8 ? 34 - (sz.y - l.y) : 8 + (l.y - 8) * (18 / (sz.y - 16)));\n"
    "  float4 a = t0.Sample(sl, (par.xy + u) / float2(1024, 1024));\n"
    "  float m = t1.Sample(sl, (par.zw + u * 0.5) / float2(704, 704)).a;\n"
    "  return a * (0.5 + 0.5 * m) * col; }\n"
    "struct VH { float4 pos : SV_Position; min16float2 loc : TEXCOORD0; };\n"
    "float4 ps_nine16(VO i) : SV_Target {\n"
    "  min16float2 sz = (min16float2)(rect.zw - rect.xy); min16float2 l = (min16float2)i.loc;\n"
    "  min16float2 u;\n"
    "  u.x = l.x < 8 ? l.x : (l.x >= sz.x - 8 ? 34 - (sz.x - l.x) : 8 + (l.x - 8) * (18 / (sz.x - 16)));\n"
    "  u.y = l.y < 8 ? l.y : (l.y >= sz.y - 8 ? 34 - (sz.y - l.y) : 8 + (l.y - 8) * (18 / (sz.y - 16)));\n"
    "  float4 a = t0.Sample(sl, (par.xy + (float2)u) / float2(1024, 1024));\n"
    "  float m = t1.Sample(sl, (par.zw + (float2)u * 0.5) / float2(704, 704)).a;\n"
    "  return a * (0.5 + 0.5 * m) * col; }\n"
    /* the glyph: 18x18 of the A8 mask at (par.zw), 1:1, colour x coverage, premultiplied */
    "float4 ps_glyph(VO i) : SV_Target {\n"
    "  float m = t1.Sample(sp, (par.zw + i.loc) / float2(704, 704)).a;\n"
    "  return float4(col.rgb * m, m); }\n"
    /* exact texel reads, 1:1, into a plain RT */
    "float4 ps_ldatlas(VO i) : SV_Target { return t0.Load(int3((int2)(par.xy + i.loc), 0)); }\n"
    "float4 ps_ldmask(VO i) : SV_Target { float a = t1.Load(int3((int2)(par.zw + i.loc), 0)).a; return float4(a, a, a, 1); }\n"
    /* sources of the uploaded / drawn content */
    "float4 ps_cov(VO i) : SV_Target { float d = length(i.loc - 8.5); float c = saturate(1.0 - abs(d - 5.0) * 0.45); c = max(c, saturate(1.5 - length(i.loc - float2(13, 9)) * 0.5)); return float4(0, 0, 0, c); }\n"
    /* the arithmetic cases: x = pixel index, z = 0, o = 1 from the constant buffer (no folding) */
    "float4 ps_math(VO i) : SV_Target {\n"
    "  float z = par.x, o = par.y, n = z / z, inf = o / z; uint k = (uint)i.pos.x; float v = 0;\n"
    "  min16float h = (min16float)z, hn = h / h;\n"
    "  if (k == 0) v = saturate(n); else if (k == 1) v = max(n, 0.5); else if (k == 2) v = min(n, 0.5); else if (k == 3) v = saturate(inf); else if (k == 4) v = saturate(-inf);\n"
    "  else if (k == 5) v = saturate(z * inf); else if (k == 6) v = saturate(rcp(length(float2(z, z)))); else if (k == 7) v = saturate(normalize(float2(z, z)).x);\n"
    "  else if (k == 8) v = saturate(sqrt(-o)); else if (k == 9) v = saturate(pow(z, z)); else if (k == 10) v = clamp(n, 0, 1); else if (k == 11) v = saturate(hn);\n"
    "  else if (k == 12) v = saturate((float)(hn + (min16float)0.5)); else if (k == 13) v = saturate(o - n); else if (k == 14) v = max(0.25, min(0.75, n));\n"
    "  else if (k == 15) v = saturate(lerp(0.25, 0.75, n)); else if (k == 16) v = saturate(0.5 - abs(n)); else if (k == 17) v = saturate(0.5 / max(z, 0.0));\n"
    "  else if (k == 18) v = (n == n) ? 1.0 : 0.25; else if (k == 19) v = (inf > 1e30) ? 1.0 : 0.25; else if (k == 20) v = saturate(step(0.5, n));\n"
    "  else if (k == 21) v = saturate(smoothstep(0, 1, n)); else if (k == 22) v = saturate(frac(n)); else if (k == 23) v = saturate(floor(inf) * 0 + 0.5);\n"
    "  else v = saturate((k & 1) ? n : inf);\n"
    "  return float4(v, v, v, 1); }\n";

struct dev {
    const char *name;
    ID3D11Device *d;
    ID3D11DeviceContext *c;
    ID3D11DeviceContext1 *c1;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *solid, *nine, *nine16, *glyph, *ldatlas, *ldmask, *cov, *math;
    ID3D11BlendState *bopaque, *bpm;
    ID3D11RasterizerState *rs[2];
    ID3D11SamplerState *sl, *sp;
    ID3D11Buffer *cb;
    /* per cell */
    ID3D11Texture2D *buf[NB], *atlas, *mask, *plain, *stg;
    ID3D11RenderTargetView *rtv[NB], *atlasrtv, *maskrtv, *plainrtv;
    ID3D11ShaderResourceView *atlassrv, *masksrv;
    int shared_ok;
};

struct cell {
    int fmt, sc, cf, maskupload, same, f16, nonshared;
    int W, H, frames;
};

static int g_pass, g_total, g_verbose, g_dump;
static int g_fmt = 28, g_sc = 1, g_cf = 1, g_mu = 0, g_same = 0, g_f16 = 0, g_nonshared = 0, g_all = 0, g_frames = 12, W = 2272, H = 288;

static ID3DBlob *compile(const char *entry, const char *target)
{
    ID3DBlob *b = NULL, *e = NULL;
    HRESULT hr = D3DCompile(g_hlsl, sizeof g_hlsl - 1, "hoverpass.hlsl", NULL, NULL, entry, target, 0, 0, &b, &e);

    if (FAILED(hr)) { printf("hoverpass: D3DCompile %s hr 0x%08lx %s\n", entry, (unsigned long)hr, e ? (char *)ID3D10Blob_GetBufferPointer(e) : ""); return NULL; }
    return b;
}

static int mkps(struct dev *v, const char *entry, ID3D11PixelShader **out)
{
    ID3DBlob *b = compile(entry, "ps_5_0");

    if (!b) b = compile(entry, "ps_4_0");
    if (!b) return 0;
    return SUCCEEDED(ID3D11Device_CreatePixelShader(v->d, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, out));
}

static int dev_init(struct dev *v, const char *name, IDXGIAdapter1 *ad, int warp)
{
    D3D11_BLEND_DESC bd;
    D3D11_RASTERIZER_DESC rd;
    D3D11_BUFFER_DESC cd;
    D3D11_SAMPLER_DESC sd;
    ID3DBlob *vb;
    int i;
    D3D_FEATURE_LEVEL fl[1] = { D3D_FEATURE_LEVEL_11_0 }, got;

    memset(v, 0, sizeof *v);
    v->name = name;
    if (FAILED(D3D11CreateDevice(warp ? NULL : (IDXGIAdapter *)ad, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, fl, 1, D3D11_SDK_VERSION, &v->d, &got, &v->c))) { printf("hoverpass: %s D3D11CreateDevice failed\n", name); return 0; }
    ID3D11DeviceContext_QueryInterface(v->c, &IID_ID3D11DeviceContext1, (void **)&v->c1);
    vb = compile("vs", "vs_4_0");
    if (!vb || FAILED(ID3D11Device_CreateVertexShader(v->d, ID3D10Blob_GetBufferPointer(vb), ID3D10Blob_GetBufferSize(vb), NULL, &v->vs))) return 0;
    if (!mkps(v, "ps_solid", &v->solid) || !mkps(v, "ps_nine", &v->nine) || !mkps(v, "ps_glyph", &v->glyph) || !mkps(v, "ps_ldatlas", &v->ldatlas) || !mkps(v, "ps_ldmask", &v->ldmask) ||
        !mkps(v, "ps_cov", &v->cov) || !mkps(v, "ps_math", &v->math))
        return 0;
    if (!mkps(v, "ps_nine16", &v->nine16)) { printf("hoverpass: %s: min16float shader not compiled, f16 cells use the f32 shader\n", name); v->nine16 = v->nine; }
    memset(&bd, 0, sizeof bd);
    bd.RenderTarget[0].RenderTargetWriteMask = 0xf;
    if (FAILED(ID3D11Device_CreateBlendState(v->d, &bd, &v->bopaque))) return 0;
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE; bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA; bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE; bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA; bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    if (FAILED(ID3D11Device_CreateBlendState(v->d, &bd, &v->bpm))) return 0;
    for (i = 0; i < 2; i++) {
        memset(&rd, 0, sizeof rd);
        rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE; rd.ScissorEnable = i;
        if (FAILED(ID3D11Device_CreateRasterizerState(v->d, &rd, &v->rs[i]))) return 0;
    }
    memset(&sd, 0, sizeof sd);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX; sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    if (FAILED(ID3D11Device_CreateSamplerState(v->d, &sd, &v->sl))) return 0;
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    if (FAILED(ID3D11Device_CreateSamplerState(v->d, &sd, &v->sp))) return 0;
    memset(&cd, 0, sizeof cd);
    cd.ByteWidth = 64; cd.Usage = D3D11_USAGE_DEFAULT; cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    return SUCCEEDED(ID3D11Device_CreateBuffer(v->d, &cd, NULL, &v->cb));
}

#define REL(p) do { if (p) { IUnknown_Release((IUnknown *)(p)); (p) = NULL; } } while (0)

static void cell_free(struct dev *v)
{
    int i;

    for (i = 0; i < NB; i++) { REL(v->rtv[i]); REL(v->buf[i]); }
    REL(v->atlasrtv); REL(v->maskrtv); REL(v->plainrtv); REL(v->atlassrv); REL(v->masksrv);
    REL(v->atlas); REL(v->mask); REL(v->plain); REL(v->stg);
    if (v->c) ID3D11DeviceContext_Flush(v->c);
}

static ID3D11Texture2D *mktex(struct dev *v, int w, int h, DXGI_FORMAT f, int shared, int rtsrv)
{
    D3D11_TEXTURE2D_DESC d;
    ID3D11Texture2D *t = NULL;
    HRESULT hr;

    memset(&d, 0, sizeof d);
    d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = f; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = rtsrv ? (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE) : D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = shared ? (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE) : 0;
    hr = ID3D11Device_CreateTexture2D(v->d, &d, NULL, &t);
    if (FAILED(hr) && d.MiscFlags) { d.MiscFlags = 0; hr = ID3D11Device_CreateTexture2D(v->d, &d, NULL, &t); shared = 0; }
    if (FAILED(hr)) { printf("hoverpass: %s CreateTexture2D %dx%d fmt %d hr 0x%08lx\n", v->name, w, h, (int)f, (unsigned long)hr); return NULL; }
    if (shared) {
        IDXGIResource1 *r1 = NULL; HANDLE h = NULL;
        if (SUCCEEDED(ID3D11Texture2D_QueryInterface(t, &IID_IDXGIResource1, (void **)&r1))) {
            if (SUCCEEDED(IDXGIResource1_CreateSharedHandle(r1, NULL, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL, &h)) && h) { CloseHandle(h); v->shared_ok = 1; }
            IDXGIResource1_Release(r1);
        }
    }
    return t;
}

static void setcb(struct dev *v, float x0, float y0, float x1, float y1, int tw, int th, const float col[4], const float par[4])
{
    float f[16] = { x0, y0, x1, y1, (float)tw, (float)th, 0, 0, col[0], col[1], col[2], col[3], par[0], par[1], par[2], par[3] };

    ID3D11DeviceContext_UpdateSubresource(v->c, (ID3D11Resource *)v->cb, 0, NULL, f, 0, 0);
}

static void bind_rt(struct dev *v, ID3D11RenderTargetView *rtv, int tw, int th)
{
    D3D11_VIEWPORT vp;
    ID3D11Buffer *cb = v->cb;
    ID3D11SamplerState *ss[2];

    ss[0] = v->sl; ss[1] = v->sp;
    ID3D11DeviceContext_OMSetRenderTargets(v->c, 1, &rtv, NULL);
    vp.TopLeftX = 0; vp.TopLeftY = 0; vp.Width = (float)tw; vp.Height = (float)th; vp.MinDepth = 0; vp.MaxDepth = 1;
    ID3D11DeviceContext_RSSetViewports(v->c, 1, &vp);
    ID3D11DeviceContext_IASetPrimitiveTopology(v->c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_VSSetShader(v->c, v->vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(v->c, 0, 1, &cb);
    ID3D11DeviceContext_PSSetConstantBuffers(v->c, 0, 1, &cb);
    ID3D11DeviceContext_PSSetSamplers(v->c, 0, 2, ss);
    ID3D11DeviceContext_PSSetShaderResources(v->c, 0, 1, &v->atlassrv);
    ID3D11DeviceContext_PSSetShaderResources(v->c, 1, 1, &v->masksrv);
}

/* one quad draw: rect (x0,y0)-(x1,y1) in target pixels; sc: scissor = the rect (1) or none (0); blend 0 / 1 */
static void draw(struct dev *v, ID3D11PixelShader *ps, float x0, float y0, float x1, float y1, int tw, int th, const float col[4], const float par[4], int blend, int sc)
{
    D3D11_RECT r;

    setcb(v, x0, y0, x1, y1, tw, th, col, par);
    ID3D11DeviceContext_RSSetState(v->c, v->rs[sc != 0]);
    if (sc) { r.left = (LONG)x0; r.top = (LONG)y0; r.right = (LONG)x1; r.bottom = (LONG)y1; ID3D11DeviceContext_RSSetScissorRects(v->c, 1, &r); }
    ID3D11DeviceContext_PSSetShader(v->c, ps, NULL, 0);
    ID3D11DeviceContext_OMSetBlendState(v->c, blend ? v->bpm : v->bopaque, NULL, 0xffffffff);
    ID3D11DeviceContext_Draw(v->c, 4, 0);
}

/* ---- the content: a premultiplied nine-slice rounded rect sprite (34x34, corner 8, radius 7) and an A8 glyph of 18x18 ---- */
static unsigned sprite_px(int x, int y, int bgra)
{
    float cx = x < 8 ? 7.5f - x : x > 25 ? x - 26.5f : 0.f, cy = y < 8 ? 7.5f - y : y > 25 ? y - 26.5f : 0.f;
    float d = sqrtf(cx * cx + cy * cy), a = 7.5f - d;
    unsigned A, C, ch;

    a = a < 0 ? 0 : a > 1 ? 1 : a;
    if (x == 0 || y == 0 || x == 33 || y == 33) a *= 0.6f;
    A = (unsigned)(a * 0.6875f * 255.f + 0.5f);
    C = (unsigned)(a * 0.6875f * 235.f + 0.5f);
    ch = bgra ? (C | C << 8 | C << 16 | A << 24) : (C | C << 8 | C << 16 | A << 24);
    (void)ch;
    return C | C << 8 | C << 16 | A << 24;
}

static void glyph_px8(unsigned char *out, int w, int h, int shift)
{
    int x, y;

    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            float dx = x + shift * 0.25f - 8.5f, dy = y - 8.5f, d = sqrtf(dx * dx + dy * dy), c = 1.f - fabsf(d - 5.f) * 0.45f, c2 = 1.5f - sqrtf((x - 13.f) * (x - 13.f) + (y - 9.f) * (y - 9.f)) * 0.5f;

            if (c2 > c) c = c2;
            c = c < 0 ? 0 : c > 1 ? 1 : c;
            out[y * w + x] = (unsigned char)(c * 255.f + 0.5f);
        }
}

static void upd(struct dev *v, ID3D11Texture2D *t, int x, int y, int w, int h, const void *data, int pitch)
{
    D3D11_BOX b;

    b.left = x; b.top = y; b.front = 0; b.right = x + w; b.bottom = y + h; b.back = 1;
    ID3D11DeviceContext_UpdateSubresource(v->c, (ID3D11Resource *)t, 0, &b, data, pitch, 0);
}

static void clearview(struct dev *v, ID3D11RenderTargetView *rtv, const float c[4], const RECT *r, int n)
{
    if (v->c1) ID3D11DeviceContext1_ClearView(v->c1, (ID3D11View *)rtv, c, r, n);
    else ID3D11DeviceContext_ClearRenderTargetView(v->c, rtv, c);
}

/* the atlas: cleared (ClearView, whole), then the sprites uploaded at the explorer's unaligned boxes (0,1) 18x18 and (34,19) (68,19) ... 34x34 */
static void write_atlas(struct dev *v, const struct cell *ce)
{
    static const float z[4] = { 0, 0, 0, 0 };
    unsigned px[SPW * SPW];
    unsigned spr18[18 * 18];
    int x, y, i;

    clearview(v, v->atlasrtv, z, NULL, 0);
    for (y = 0; y < SPW; y++) for (x = 0; x < SPW; x++) px[y * SPW + x] = sprite_px(x, y, ce->fmt == 87);
    for (y = 0; y < 18; y++) for (x = 0; x < 18; x++) spr18[y * 18 + x] = sprite_px(x * 2 > 33 ? 33 : x * 2, y * 2 > 33 ? 33 : y * 2, 1);
    upd(v, v->atlas, 0, 1, 18, 18, spr18, 18 * 4);
    for (i = 0; i < 6; i++) upd(v, v->atlas, 34 * i, 19, SPW, SPW, px, SPW * 4);
}

/* the mask: cleared by ClearView of an 18x18 rect (218,2) (the explorer's 1x1 fmt 65 copy pass fill), then the glyph either uploaded (UpdateSubresource, 1 byte / texel) or drawn (ps_cov into the A8 RT) */
static void write_mask(struct dev *v, const struct cell *ce, int shift)
{
    static const float z[4] = { 0, 0, 0, 0 };
    RECT r = { 218, 2, 236, 20 }, r2 = { 0, 0, MK, MK };
    unsigned char g[18 * 18];
    float col[4] = { 0, 0, 0, 1 }, par[4] = { 0, 0, 0, 0 };

    if (shift == 0) clearview(v, v->maskrtv, z, &r2, 1);
    clearview(v, v->maskrtv, z, &r, 1);
    glyph_px8(g, 18, 18, shift);
    if (ce->maskupload) {
        upd(v, v->mask, 218, 2, 18, 18, g, 18);
        upd(v, v->mask, 100 + shift, 301, 18, 18, g, 18);                  /* a second glyph at a non-aligned box */
    } else {
        bind_rt(v, v->maskrtv, MK, MK);
        draw(v, v->cov, 218, 2, 236, 20, MK, MK, col, par, 0, ce->sc);
        draw(v, v->cov, (float)(100 + shift), 301, (float)(118 + shift), 319, MK, MK, col, par, 0, ce->sc);
    }
}

static unsigned *readback(struct dev *v, ID3D11Texture2D *t, int w, int h, int bytes)
{
    D3D11_MAPPED_SUBRESOURCE m;
    unsigned char *out = (unsigned char *)malloc((size_t)w * h * bytes);
    int y;

    if (!v->stg) {
        D3D11_TEXTURE2D_DESC d;
        ID3D11Texture2D_GetDesc(t, &d);
        d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateTexture2D(v->d, &d, NULL, &v->stg))) { free(out); return NULL; }
    }
    ID3D11DeviceContext_CopyResource(v->c, (ID3D11Resource *)v->stg, (ID3D11Resource *)t);
    if (FAILED(ID3D11DeviceContext_Map(v->c, (ID3D11Resource *)v->stg, 0, D3D11_MAP_READ, 0, &m))) { free(out); return NULL; }
    for (y = 0; y < h; y++) memcpy(out + (size_t)y * w * bytes, (char *)m.pData + (size_t)y * m.RowPitch, (size_t)w * bytes);
    ID3D11DeviceContext_Unmap(v->c, (ID3D11Resource *)v->stg, 0);
    return (unsigned *)out;
}

static int cmp(const unsigned *a, const unsigned *b, int w, int h, char *msg, size_t msz, long *nmag_a, long *nmag_b)
{
    long n = 0, nsmall = 0, ma = 0, mb = 0;
    int minx = w, miny = h, maxx = -1, maxy = -1, x, y, fx = -1, fy = -1;
    unsigned fa = 0, fb = 0;

    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            unsigned p = a[(size_t)y * w + x], q = b[(size_t)y * w + x];
            int c, mx = 0;

            if ((p & 0xffffff) == 0xff00ff || (p & 0xffffff) == 0x00ff00) ma++;
            if ((q & 0xffffff) == 0xff00ff || (q & 0xffffff) == 0x00ff00) mb++;
            if (p == q) continue;
            for (c = 0; c < 32; c += 8) { int dlt = (int)((p >> c) & 255) - (int)((q >> c) & 255); if (dlt < 0) dlt = -dlt; if (dlt > mx) mx = dlt; }
            if (mx <= 2) { nsmall++; continue; }
            if (!n) { fx = x; fy = y; fa = p; fb = q; }
            n++;
            if (x < minx) minx = x; if (x > maxx) maxx = x; if (y < miny) miny = y; if (y > maxy) maxy = y;
        }
    *nmag_a = ma; *nmag_b = mb;
    if (!n) { snprintf(msg, msz, "MATCH (%ld px within 2)", nsmall); return 1; }
    snprintf(msg, msz, "MISMATCH %ld px bbox %d,%d-%d,%d first (%d,%d) ours %08x warp %08x", n, minx, miny, maxx, maxy, fx, fy, fa, fb);
    return 0;
}

/* the 8-bit single-channel compare of the A8 readback path (mask loaded into a plain RGBA8 RT: use the cmp above on the RGBA8 image) */

static int cell_setup(struct dev *v, const struct cell *ce)
{
    int i;
    DXGI_FORMAT bf = ce->fmt == 87 ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    int sh = !ce->nonshared && strcmp(v->name, "warp");

    for (i = 0; i < NB; i++) {
        if (!(v->buf[i] = mktex(v, ce->W, ce->H, bf, sh, 1))) return 0;
        if (FAILED(ID3D11Device_CreateRenderTargetView(v->d, (ID3D11Resource *)v->buf[i], NULL, &v->rtv[i]))) return 0;
    }
    if (!(v->atlas = mktex(v, AT, AT, DXGI_FORMAT_B8G8R8A8_UNORM, sh, 1)) || !(v->mask = mktex(v, MK, MK, DXGI_FORMAT_A8_UNORM, sh, 1)) || !(v->plain = mktex(v, 256, 64, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 1)))
        return 0;
    if (FAILED(ID3D11Device_CreateRenderTargetView(v->d, (ID3D11Resource *)v->atlas, NULL, &v->atlasrtv)) || FAILED(ID3D11Device_CreateRenderTargetView(v->d, (ID3D11Resource *)v->mask, NULL, &v->maskrtv)) ||
        FAILED(ID3D11Device_CreateRenderTargetView(v->d, (ID3D11Resource *)v->plain, NULL, &v->plainrtv)) ||
        FAILED(ID3D11Device_CreateShaderResourceView(v->d, (ID3D11Resource *)v->atlas, NULL, &v->atlassrv)) || FAILED(ID3D11Device_CreateShaderResourceView(v->d, (ID3D11Resource *)v->mask, NULL, &v->masksrv)))
        return 0;
    return 1;
}

/* tex cell: write the atlas and the mask, then Load them 1:1 into the plain RT 256x64 (atlas rows 19..52 x 0..203 in two strips; mask 218..236 / 100..) and read it back */
static int tex_cell(struct dev *hw, struct dev *wp, const struct cell *ce, const char *tag)
{
    struct dev *dv[2];
    unsigned *img[2];
    int k, ok;
    char msg[320];
    long ma, mb;
    float col[4] = { 1, 1, 1, 1 }, par[4];

    dv[0] = hw; dv[1] = wp;
    for (k = 0; k < 2; k++) {
        struct dev *v = dv[k];
        static const float z[4] = { 0, 0, 0, 0 };

        if (!cell_setup(v, ce)) { cell_free(v); return -1; }
        write_atlas(v, ce);
        write_mask(v, ce, 0);
        if (!ce->same) { ID3D11DeviceContext_Flush(v->c); }
        ID3D11DeviceContext_ClearRenderTargetView(v->c, v->plainrtv, z);
        bind_rt(v, v->plainrtv, 256, 64);
        par[0] = 0; par[1] = 19; par[2] = 0; par[3] = 0;                          /* atlas row 19.. = the 34x34 sprites, the first 128 texels of the 3 first */
        draw(v, v->ldatlas, 0, 0, 128, 34, 256, 64, col, par, 0, 0);
        par[0] = 0; par[1] = 0; par[2] = 218; par[3] = 2;                         /* the mask glyph */
        draw(v, v->ldmask, 128, 0, 146, 18, 256, 64, col, par, 0, 0);
        par[2] = 100; par[3] = 301;
        draw(v, v->ldmask, 160, 0, 178, 18, 256, 64, col, par, 0, 0);
        ID3D11DeviceContext_Flush(v->c);
        img[k] = readback(v, v->plain, 256, 64, 4);
        REL(v->stg);
        cell_free(v);
    }
    if (!img[0] || !img[1]) { printf("cell %s : FAIL readback\n", tag); free(img[0]); free(img[1]); g_total++; return 0; }
    ok = cmp(img[0], img[1], 256, 64, msg, sizeof msg, &ma, &mb);
    g_total++; if (ok) g_pass++;
    if (!ok && g_dump) {
        int x, y;
        for (y = 0; y < 34; y += 3) { char line[129]; for (x = 0; x < 128; x++) line[x] = img[0][y * 256 + x] == img[1][y * 256 + x] ? '.' : 'X'; line[128] = 0; printf("  dump %s\n", line); }
    }
    printf("cell %s : %s (magenta/green hw %ld warp %ld)\n", tag, msg, ma, mb);
    free(img[0]); free(img[1]);
    return ok;
}

/* one hover frame on buffer k: the button R, hovered colour or not */
static int g_dm = 15, g_spl;
static int g_bm;   /* RIBBON4 (ribshared --bm): bit 0 = the nine-slice draw opaque (no destination read), bit 1 = the glyph draws opaque */

static void frame(struct dev *v, const struct cell *ce, int f, int k, int hov)
{
    float x0 = 790, y0 = 185, x1 = 965, y1 = 259;
    float bgh[4] = { 0.62f, 0.64f, 0.68f, 1.0f }, bgn[4] = { 0.93f, 0.94f, 0.96f, 1.0f }, tint[4] = { 1, 1, 1, 1 }, gcol[4] = { 0.1f, 0.1f, 0.12f, 1 }, par[4];
    D3D11_BOX box;
    int sc = ce->sc;

    {   /* RIBBON7: RIBBOX=x0,y0,x1,y1 moves the button box (tile alignment experiment); the glyph offsets follow x0 / y0 */
        static int init; static float bx[4];
        if (!init) { char *e = getenv("RIBBOX"); init = 1; bx[0] = 790; bx[1] = 185; bx[2] = 965; bx[3] = 259;
            if (e) { float a, b, c, d; if (sscanf(e, "%f,%f,%f,%f", &a, &b, &c, &d) == 4) { bx[0] = a; bx[1] = b; bx[2] = c; bx[3] = d; } } }
        x0 = bx[0]; y0 = bx[1]; x1 = bx[2]; y1 = bx[3];
    }
    if (ce->same) write_mask(v, ce, f % 3);                                    /* the mask rewritten in the list of the passes (before them, no Flush) */
    if (ce->cf && f > 0) {
        box.left = (UINT)x0; box.top = (UINT)y0; box.front = 0; box.right = (UINT)x1; box.bottom = (UINT)y1; box.back = 1;
        ID3D11DeviceContext_CopySubresourceRegion(v->c, (ID3D11Resource *)v->buf[k], 0, (UINT)x0, (UINT)y0, 0, (ID3D11Resource *)v->buf[(k + NB - 1) % NB], 0, &box);
    }
    bind_rt(v, v->rtv[k], ce->W, ce->H);
    par[0] = 0; par[1] = 0; par[2] = 0; par[3] = 0;
    {   /* RIBBON7: RIBDRAWS bitmask of the draws (1 solid, 2 nine-slice, 4 glyph a, 8 glyph b; default 15), RIBSPLIT=1 flushes after every draw (one pass per draw) */
        static int init, dm = 15, spl; if (!init) { char *e = getenv("RIBDRAWS"); init = 1; if (e) dm = (int)strtol(e, NULL, 0); e = getenv("RIBSPLIT"); if (e) spl = atoi(e); }
        g_dm = dm; g_spl = spl; }
    if (g_dm & 1) draw(v, v->solid, x0, y0, x1, y1, ce->W, ce->H, hov ? bgh : bgn, par, 0, sc);
    if (g_spl) ID3D11DeviceContext_Flush(v->c);
    if (hov && (g_dm & 2)) {
        par[0] = 34; par[1] = 19; par[2] = 100; par[3] = 301;
        draw(v, ce->f16 ? v->nine16 : v->nine, x0, y0, x1, y1, ce->W, ce->H, tint, par, !(g_bm & 1), sc);
        if (g_spl) ID3D11DeviceContext_Flush(v->c);
    }
    par[0] = 0; par[1] = 0; par[2] = 218; par[3] = 2;
    if (g_dm & 4) draw(v, v->glyph, x0 + 20, y0 + 20, x0 + 38, y0 + 38, ce->W, ce->H, gcol, par, !(g_bm & 2), sc);
    if (g_spl) ID3D11DeviceContext_Flush(v->c);
    par[2] = 100; par[3] = 301;
    if (g_dm & 8) draw(v, v->glyph, x0 + 60, y0 + 20, x0 + 78, y0 + 38, ce->W, ce->H, gcol, par, !(g_bm & 2), sc);
    ID3D11DeviceContext_Flush(v->c);
}

static int frame_cell(struct dev *hw, struct dev *wp, const struct cell *ce, const char *tag)
{
    struct dev *dv[2];
    int k, f, bad = 0;
    long mha = 0, mwa = 0;
    static const float z[4] = { 0, 0, 0, 0 };

    dv[0] = hw; dv[1] = wp;
    for (k = 0; k < 2; k++) {
        struct dev *v = dv[k];
        int i;

        if (!cell_setup(v, ce)) { cell_free(v); printf("cell %s : FAIL setup\n", tag); g_total++; return 0; }
        for (i = 0; i < NB; i++) { float bg[4] = { 0.93f, 0.94f, 0.96f, 1.0f }; ID3D11DeviceContext_ClearRenderTargetView(v->c, v->rtv[i], bg); }
        (void)z;
        write_atlas(v, ce);
        if (!ce->same) write_mask(v, ce, 0);
        ID3D11DeviceContext_Flush(v->c);
    }
    for (f = 0; f < ce->frames; f++) {
        unsigned *a, *b;
        char msg[320];
        long ma, mb;
        int ok, buf = f % NB, hov = (f / NB) % 2 == 0;

        frame(hw, ce, f, buf, hov);
        frame(wp, ce, f, buf, hov);
        a = readback(hw, hw->buf[buf], ce->W, ce->H, 4);
        b = readback(wp, wp->buf[buf], ce->W, ce->H, 4);
        if (!a || !b) { printf("cell %s frame %d buf %d: FAIL readback\n", tag, f, buf); free(a); free(b); bad++; continue; }
        ok = cmp(a, b, ce->W, ce->H, msg, sizeof msg, &ma, &mb);
        mha += ma; mwa += mb;
        if (!ok) bad++;
        if (!ok || g_verbose) printf("  cell %s frame %d buf %d hov %d: %s (magenta/green hw %ld warp %ld)\n", tag, f, buf, hov, msg, ma, mb);
        free(a); free(b);
    }
    g_total++; if (!bad) g_pass++;
    printf("cell %s : %s (%d of %d frames differ; magenta/green hw %ld warp %ld)\n", tag, bad ? "MISMATCH" : "MATCH", bad, ce->frames, mha, mwa);
    for (k = 0; k < 2; k++) { REL(dv[k]->stg); cell_free(dv[k]); }
    return !bad;
}

static int math_cell(struct dev *hw, struct dev *wp)
{
    struct dev *dv[2];
    unsigned *img[2];
    int k, ok, i;
    char msg[320];
    long ma, mb;
    float col[4] = { 0, 0, 0, 1 }, par[4] = { 0, 1, 0, 0 };

    dv[0] = hw; dv[1] = wp;
    for (k = 0; k < 2; k++) {
        struct dev *v = dv[k];

        v->plain = mktex(v, 64, 1, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 1);
        if (!v->plain || FAILED(ID3D11Device_CreateRenderTargetView(v->d, (ID3D11Resource *)v->plain, NULL, &v->plainrtv))) return -1;
        bind_rt(v, v->plainrtv, 64, 1);
        draw(v, v->math, 0, 0, 64, 1, 64, 1, col, par, 0, 0);
        ID3D11DeviceContext_Flush(v->c);
        img[k] = readback(v, v->plain, 64, 1, 4);
        REL(v->stg); REL(v->plainrtv); REL(v->plain);
    }
    if (!img[0] || !img[1]) { printf("cell math : FAIL readback\n"); g_total++; return 0; }
    ok = cmp(img[0], img[1], 64, 1, msg, sizeof msg, &ma, &mb);
    g_total++; if (ok) g_pass++;
    printf("cell math : %s\n", msg);
    for (i = 0; i < 25; i++) if (img[0][i] != img[1][i] || g_verbose) printf("  case %2d: hw %08x warp %08x\n", i, img[0][i], img[1][i]);
    free(img[0]); free(img[1]);
    return ok;
}

static IDXGIAdapter1 *pick_hw_adapter(IDXGIFactory1 *f)
{
    IDXGIAdapter1 *a = NULL;

    for (UINT i = 0; IDXGIFactory1_EnumAdapters1(f, i, &a) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d;

        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(a, &d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && !(d.VendorId == 0x1414 && d.DeviceId == 0x8c)) return a;
        IDXGIAdapter1_Release(a);
        a = NULL;
    }
    return NULL;
}

static void tagname(char *s, size_t n, const char *pre, const struct cell *c)
{
    snprintf(s, n, "%s f%d sc%d cf%d mask=%s:%s f16=%d%s", pre, c->fmt, c->sc, c->cf, c->same ? "same" : "earlier", c->maskupload ? "upload" : "draw", c->f16, c->nonshared ? " plain" : " shared");
}

int main(int argc, char **argv)
{
    const char *phase = "all";
    int i, selftest = 0, rc = 0;
    IDXGIFactory1 *fac = NULL;
    IDXGIAdapter1 *ad;
    struct dev hw, wp;
    struct cell ce;
    char tag[160];

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--phase") && i + 1 < argc) phase = argv[++i];
        else if (!strcmp(argv[i], "--fmt") && i + 1 < argc) g_fmt = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--sc") && i + 1 < argc) g_sc = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cf") && i + 1 < argc) g_cf = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--mask") && i + 1 < argc) g_mu = !strcmp(argv[++i], "upload");
        else if (!strcmp(argv[i], "--when") && i + 1 < argc) g_same = !strcmp(argv[++i], "same");
        else if (!strcmp(argv[i], "--f16") && i + 1 < argc) g_f16 = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) g_frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) sscanf(argv[++i], "%dx%d", &W, &H);
        else if (!strcmp(argv[i], "--nonshared")) g_nonshared = 1;
        else if (!strcmp(argv[i], "--all")) g_all = 1;
        else if (!strcmp(argv[i], "--verbose")) g_verbose = 1;
        else if (!strcmp(argv[i], "--selftest")) selftest = 1;
        else if (!strcmp(argv[i], "--dump")) g_dump = 1;
        else { fprintf(stderr, "usage: hoverpass [--phase tex|frame|math|all] [--all] [--fmt 28|87] [--sc 0|1] [--cf 0|1] [--mask draw|upload] [--when same|earlier] [--f16 0|1] [--nonshared] [--size WxH] [--frames N] [--verbose] [--selftest] [--dump]\n"); return 2; }
    }
    if (W < 1024 || H < 270 || g_frames < 1) { fprintf(stderr, "hoverpass: --size must be at least 1024x270 (the button sits at 790,185-965,259)\n"); return 2; }
    setvbuf(stdout, NULL, _IONBF, 0);
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac))) { printf("hoverpass: CreateDXGIFactory1 failed\n"); return 1; }
    ad = selftest ? NULL : pick_hw_adapter(fac);
    if (!ad && !selftest) { printf("hoverpass: no hardware adapter\n"); return 1; }
    if (ad) { DXGI_ADAPTER_DESC1 d; IDXGIAdapter1_GetDesc1(ad, &d); printf("hoverpass: adapter %ls vendor 0x%04x, buffers %dx%d x%d\n", d.Description, d.VendorId, W, H, NB); }
    else printf("hoverpass: selftest WARP vs WARP, buffers %dx%d\n", W, H);
    if (!dev_init(&hw, selftest ? "warp1" : "hw", ad, selftest) || !dev_init(&wp, "warp", NULL, 1)) return 1;
    memset(&ce, 0, sizeof ce);
    ce.W = W; ce.H = H; ce.frames = g_frames;
    if (!strcmp(phase, "tex") || !strcmp(phase, "all")) {
        int n, nn = g_all ? 16 : 4;

        for (n = 0; n < nn; n++) {   /* default: the 4 explorer shapes (upload / draw x same / earlier); --all: x fmt 28 / 87 x scissor 0 / 1 */
            ce.fmt = g_all ? (n & 8 ? 87 : 28) : g_fmt; ce.sc = g_all ? (n >> 2 & 1) : g_sc; ce.cf = 0; ce.maskupload = n & 1; ce.same = n >> 1 & 1; ce.f16 = 0; ce.nonshared = g_nonshared;
            tagname(tag, sizeof tag, "tex", &ce);
            if (tex_cell(&hw, &wp, &ce, tag) < 0) rc = 1;
        }
    }
    if (!strcmp(phase, "frame") || !strcmp(phase, "all")) {
        int n, nn = g_all ? 64 : 7;

        for (n = 0; n < nn; n++) {
            if (g_all) { ce.fmt = n & 1 ? 87 : 28; ce.sc = n >> 1 & 1; ce.cf = n >> 2 & 1; ce.maskupload = n >> 3 & 1; ce.same = n >> 4 & 1; ce.f16 = n >> 5 & 1; }
            else { /* the default cell, then one axis flipped per cell */
                ce.fmt = g_fmt; ce.sc = g_sc; ce.cf = g_cf; ce.maskupload = g_mu; ce.same = g_same; ce.f16 = g_f16;
                if (n == 1) ce.fmt = g_fmt == 28 ? 87 : 28;
                if (n == 2) ce.sc = !g_sc;
                if (n == 3) ce.cf = !g_cf;
                if (n == 4) ce.maskupload = !g_mu;
                if (n == 5) ce.same = !g_same;
                if (n == 6) ce.f16 = !g_f16;
            }
            ce.nonshared = g_nonshared;
            tagname(tag, sizeof tag, "frame", &ce);
            if (frame_cell(&hw, &wp, &ce, tag) < 0) rc = 1;
        }
    }
    if (!strcmp(phase, "math") || !strcmp(phase, "all")) if (math_cell(&hw, &wp) < 0) rc = 1;
    printf("hoverpass: summary %d/%d %s\n", g_pass, g_total, g_pass == g_total ? "ALL MATCH" : "MISMATCH");
    return rc ? rc : (g_pass == g_total ? 0 : 1);
}
