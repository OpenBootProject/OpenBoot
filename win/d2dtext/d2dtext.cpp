// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// d2dtext: the text pipeline of Windows stage by stage, on our adapter and on WARP, pixels compared (P9HANG.md round 26).
//
//   d2dtext.exe [--outdir DIR] [--only S] [--adapter ours|warp|both] [--umd C:\path\agxumd.dll]
//
// --umd (P9HANG round 28): this process only loads the given UMD instead of the installed one (D3DKMTQueryAdapterInfo(UMDRIVERNAME) is answered with that path in the
// import tables of d3d11 / dxgi / d2d1): a candidate UMD is checked against the installed KMD in user mode, with no install, no swap, no registry change.
//
// Every stage renders into a 128x64 BGRA8 target (D2D needs BGRA), is read back through a STAGING copy and compared with the same stage on WARP.
// Per stage one line:  STAGE <name> ours_cov <n> warp_cov <n> diff <pixels with a channel off by more than 8> max <largest channel difference> <MATCH|MISMATCH|OURS-FAIL ...>
// cov = pixels that differ from the clear colour (did anything draw at all).  Dumps: DIR\<stage>_ours.ppm / _warp.ppm (RGB) and _ours_a.pgm / _warp_a.pgm (alpha).
// Shaders are compiled at run time by d3dcompiler_47.dll (ps_5_0 / vs_5_0).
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

#define W 128
#define H 64
#define OURS_VENDOR 0x100473c

typedef HRESULT(WINAPI *PFN_D3DCOMPILE)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);
static PFN_D3DCOMPILE g_compile;
static std::string g_outdir = ".";
static const float CLEAR[4] = { 0.2f, 0.4f, 0.6f, 1.0f };

template <class T> static void rel(T *&p) { if (p) { p->Release(); p = NULL; } }

struct Img { std::vector<unsigned char> px; std::string err; };   // BGRA, W*H*4; err non-empty = the stage could not run

struct Dev {
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    ID2D1Factory1 *d2f = NULL;
    IDWriteFactory *dwf = NULL;
    const char *name = "";
};

static ID3DBlob *compile(const char *src, const char *entry, const char *target, std::string &err)
{
    ID3DBlob *b = NULL, *e = NULL;
    HRESULT hr = g_compile(src, strlen(src), entry, NULL, NULL, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b, &e);
    if (FAILED(hr)) {
        char t[600];
        snprintf(t, sizeof t, "compile %s %s hr 0x%08lx %s", entry, target, (unsigned long)hr, e ? (const char *)e->GetBufferPointer() : "");
        err = t;
    }
    rel(e);
    return SUCCEEDED(hr) ? b : NULL;
}

/* ---------------- shaders ---------------- */
static const char *SRC = R"(
struct VO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VO vs_quad(float2 p : POSITION) { VO o; o.pos = float4(p, 0, 1); o.uv = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5); return o; }
float4 ps_solid(VO i) : SV_Target { return float4(1.0, 0.5, 0.25, 1.0); }
Texture2D t0 : register(t0);
SamplerState s0 : register(s0);
// S1: A8 sampled = (0, 0, 0, a); the shader moves alpha to red so it shows in RGB
float4 ps_a8(VO i) : SV_Target { float4 s = t0.Sample(s0, i.uv); return float4(s.a, s.r + s.g + s.b, 0.25, 1); }
// S1d: A8 as a coverage mask with premultiplied blending (dwm / XAML glyph mask form)
float4 ps_a8mask(VO i) : SV_Target { float a = t0.Sample(s0, i.uv).a; return float4(1.0 * a, 0.9 * a, 0.1 * a, a); }
// S1c: writes into an A8 target
float4 ps_a8write(VO i) : SV_Target { return float4(0, 0, 0, frac(i.uv.x * 3.0) * i.uv.y); }
// S2a: R8 sampled = (r, 0, 0, 1)
float4 ps_r8(VO i) : SV_Target { return t0.Sample(s0, i.uv); }
// S2b..f: typed buffer loads, index from the pixel position
Buffer<uint> bu : register(t0);
float4 ps_buf32(VO i) : SV_Target { uint x = (uint)i.pos.x, y = (uint)i.pos.y; uint v = bu.Load(x + y * 128u); return float4((v & 255u) / 255.0, ((v >> 8) & 255u) / 255.0, ((v >> 16) & 255u) / 255.0, 1); }
// D2D's packed glyph form: one bit per pixel in an R8_UINT buffer, stride 16 bytes per row
float4 ps_bitmask(VO i) : SV_Target { uint x = (uint)i.pos.x, y = (uint)i.pos.y; uint v = bu.Load((x >> 3) + y * 16u); float b = (v >> (x & 7u)) & 1u; return float4(b, b * 0.5, (v & 255u) / 255.0, 1); }
float4 ps_r8u(VO i) : SV_Target { uint x = (uint)i.pos.x, y = (uint)i.pos.y; uint v = bu.Load(x + y * 128u); return float4(v / 255.0, 0, 0.5, 1); }
Buffer<int> bi : register(t0);
float4 ps_r16s(VO i) : SV_Target { uint x = (uint)i.pos.x, y = (uint)i.pos.y; int v = bi.Load(x + y * 128u); return float4((v & 255) / 255.0, v < 0 ? 1.0 : 0.0, ((uint)(v >> 8) & 127u) / 127.0, 1); }
Buffer<uint2> bu2 : register(t0);
float4 ps_rg16u(VO i) : SV_Target { uint x = (uint)i.pos.x, y = (uint)i.pos.y; uint2 v = bu2.Load(x + y * 128u); return float4((v.x & 255u) / 255.0, (v.y & 255u) / 255.0, (v.x >> 8) / 255.0, 1); }
Buffer<float2> bf2 : register(t0);
float4 ps_rg32f(VO i) : SV_Target { uint x = (uint)i.pos.x, y = (uint)i.pos.y; float2 v = bf2.Load(x + y * 128u); return float4(frac(v.x), frac(v.y), 0.5, 1); }
// S3: instance data in vertex-buffer slot 1 (AtlasEngine's QuadInstance: R16_UINT shadingType, R8G8_UINT renditionScale, R16G16_SINT position, R16G16_UINT size, R16G16_UINT texcoord, R8G8B8A8_UNORM color)
struct IVO { float4 pos : SV_Position; nointerpolation float4 col : COLOR0; float2 tc : TEXCOORD0; nointerpolation uint st : SHADING; };
IVO vs_inst(float2 corner : POSITION, uint st : SHADINGTYPE, uint2 rs : RENDITIONSCALE, int2 p : POSITION1, uint2 sz : SIZE, uint2 tc : TEXCOORD, float4 c : COLOR, uint iid : SV_InstanceID)
{
    IVO o; float2 px = (float2)p + corner * (float2)sz * (float2)rs;
    o.pos = float4(px.x / 64.0 - 1.0, 1.0 - px.y / 32.0, 0, 1);
    o.col = float4(c.rgb, 1) * (0.5 + 0.5 * (float)((iid & 1u) ^ (st & 1u)));
    o.col.a = 1; o.tc = (float2)tc + corner * (float2)sz; o.st = st; return o;
}
float4 ps_inst(IVO i) : SV_Target { return i.col; }
// S3c: slot 0 only, SV_InstanceID drives the offset
IVO vs_iid(float2 corner : POSITION, uint iid : SV_InstanceID)
{
    IVO o; float2 px = float2(4 + (iid % 8u) * 15, 4 + (iid / 8u) * 15) + corner * 12;
    o.pos = float4(px.x / 64.0 - 1.0, 1.0 - px.y / 32.0, 0, 1);
    o.col = float4((iid % 8u) / 7.0, (iid / 8u) / 3.0, 1, 1); o.tc = corner; o.st = 0; return o;
}
// S4: blending forms
struct DS { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };
DS ps_dual(VO i) { DS o; float3 m = float3(i.uv.x, frac(i.uv.x * 2), i.uv.y); float3 fg = float3(1.0, 0.9, 0.1); o.c0 = float4(fg * m, 1); o.c1 = float4(m, 1); return o; }
float4 ps_premul(VO i) : SV_Target { float a = i.uv.x; return float4(0.9 * a, 0.1 * a, 0.8 * a, a); }
// S6: the atlas pass: AtlasEngine-like instanced quads sample a glyph atlas drawn by D2D, ClearType blending
Texture2D atlas : register(t0);
DS ps_atlas(IVO i) { DS o; float4 g = atlas.Load(int3(i.tc, 0)); float3 fg = float3(1.0, 1.0, 0.2); o.c0 = float4(fg * g.rgb, g.a); o.c1 = float4(g.rgb, g.a); return o; }
float4 ps_atlas_gray(IVO i) : SV_Target { float4 g = atlas.Load(int3(i.tc, 0)); return float4(float3(1.0, 1.0, 0.2) * g.a, g.a); }
)";

/* ---------------- helpers per device ---------------- */
struct Target {
    ID3D11Texture2D *tex = NULL, *stg = NULL;
    ID3D11RenderTargetView *rtv = NULL;
};

static bool mk_target(Dev &d, Target &t, std::string &err, DXGI_FORMAT fmt = DXGI_FORMAT_B8G8R8A8_UNORM, UINT extra_bind = 0)
{
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1; td.Format = fmt; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET | extra_bind;
    HRESULT hr = d.dev->CreateTexture2D(&td, NULL, &t.tex);
    if (FAILED(hr)) { char b[80]; snprintf(b, sizeof b, "target create hr 0x%08lx", (unsigned long)hr); err = b; return false; }
    hr = d.dev->CreateRenderTargetView(t.tex, NULL, &t.rtv);
    if (FAILED(hr)) { char b[80]; snprintf(b, sizeof b, "rtv create hr 0x%08lx", (unsigned long)hr); err = b; return false; }
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = d.dev->CreateTexture2D(&td, NULL, &t.stg);
    if (FAILED(hr)) { char b[80]; snprintf(b, sizeof b, "staging create hr 0x%08lx", (unsigned long)hr); err = b; return false; }
    return true;
}

static void free_target(Target &t) { rel(t.tex); rel(t.stg); rel(t.rtv); }

static bool readback(Dev &d, Target &t, Img &img)
{
    d.ctx->CopyResource(t.stg, t.tex);
    D3D11_MAPPED_SUBRESOURCE m;
    HRESULT hr = d.ctx->Map(t.stg, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr)) { char b[80]; snprintf(b, sizeof b, "readback map hr 0x%08lx", (unsigned long)hr); img.err = b; return false; }
    img.px.resize(W * H * 4);
    for (int y = 0; y < H; y++)
        memcpy(&img.px[y * W * 4], (unsigned char *)m.pData + (size_t)y * m.RowPitch, W * 4);
    d.ctx->Unmap(t.stg, 0);
    HRESULT rr = d.dev->GetDeviceRemovedReason();
    if (FAILED(rr)) { char b[80]; snprintf(b, sizeof b, "device removed 0x%08lx", (unsigned long)rr); img.err = b; return false; }
    return true;
}

struct Pipe {
    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    ID3D11InputLayout *il = NULL;
    ~Pipe() { rel(vs); rel(ps); rel(il); }
};

static const D3D11_INPUT_ELEMENT_DESC IL_QUAD[] = { { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
#pragma pack(push, 1)
struct QuadInstance { uint16_t shadingType; uint8_t rs[2]; int16_t pos[2]; uint16_t size[2]; uint16_t tc[2]; uint32_t color; };
#pragma pack(pop)
static const D3D11_INPUT_ELEMENT_DESC IL_INST[] = {
    { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    { "SHADINGTYPE", 0, DXGI_FORMAT_R16_UINT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
    { "RENDITIONSCALE", 0, DXGI_FORMAT_R8G8_UINT, 1, 2, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
    { "POSITION", 1, DXGI_FORMAT_R16G16_SINT, 1, 4, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
    { "SIZE", 0, DXGI_FORMAT_R16G16_UINT, 1, 8, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
    { "TEXCOORD", 0, DXGI_FORMAT_R16G16_UINT, 1, 12, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
    { "COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
};

static bool mk_pipe(Dev &d, Pipe &p, const char *vs, const char *ps, const D3D11_INPUT_ELEMENT_DESC *il, UINT nil, std::string &err)
{
    ID3DBlob *vb = compile(SRC, vs, "vs_5_0", err);
    if (!vb) return false;
    ID3DBlob *pb = compile(SRC, ps, "ps_5_0", err);
    if (!pb) { rel(vb); return false; }
    HRESULT hr = d.dev->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), NULL, &p.vs);
    if (SUCCEEDED(hr)) hr = d.dev->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), NULL, &p.ps);
    if (SUCCEEDED(hr) && il) hr = d.dev->CreateInputLayout(il, nil, vb->GetBufferPointer(), vb->GetBufferSize(), &p.il);
    rel(vb); rel(pb);
    if (FAILED(hr)) { char b[120]; snprintf(b, sizeof b, "shader/layout create %s/%s hr 0x%08lx", vs, ps, (unsigned long)hr); err = b; return false; }
    return true;
}

static ID3D11Buffer *mk_buf(Dev &d, const void *data, UINT bytes, UINT bind, D3D11_USAGE use = D3D11_USAGE_DEFAULT)
{
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = bytes; bd.Usage = use; bd.BindFlags = bind;
    D3D11_SUBRESOURCE_DATA sd = { data, 0, 0 };
    ID3D11Buffer *b = NULL;
    d.dev->CreateBuffer(&bd, data ? &sd : NULL, &b);
    return b;
}

static ID3D11Buffer *quad_vb(Dev &d, float x0 = -0.9f, float y0 = -0.9f, float x1 = 0.9f, float y1 = 0.9f)
{
    const float v[12] = { x0, y1, x1, y1, x0, y0, x1, y1, x1, y0, x0, y0 };
    return mk_buf(d, v, sizeof v, D3D11_BIND_VERTEX_BUFFER);
}

static void begin(Dev &d, Target &t, const float *clear = CLEAR)
{
    d.ctx->ClearState();
    d.ctx->ClearRenderTargetView(t.rtv, clear);
    d.ctx->OMSetRenderTargets(1, &t.rtv, NULL);
    D3D11_VIEWPORT vp = { 0, 0, (float)W, (float)H, 0, 1 };
    d.ctx->RSSetViewports(1, &vp);
}

static void draw_quad(Dev &d, Pipe &p, ID3D11Buffer *vb, UINT nverts = 6)
{
    UINT stride = 8, off = 0;
    d.ctx->IASetInputLayout(p.il);
    d.ctx->IASetVertexBuffers(0, 1, &vb, &stride, &off);
    d.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d.ctx->VSSetShader(p.vs, NULL, 0);
    d.ctx->PSSetShader(p.ps, NULL, 0);
    d.ctx->Draw(nverts, 0);
}

static ID3D11SamplerState *point_sampler(Dev &d)
{
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT; sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState *s = NULL;
    d.dev->CreateSamplerState(&sd, &s);
    return s;
}

static ID3D11BlendState *blend(Dev &d, bool on, D3D11_BLEND src, D3D11_BLEND dst, D3D11_BLEND srca, D3D11_BLEND dsta, UINT8 mask)
{
    D3D11_BLEND_DESC bd = {};
    bd.RenderTarget[0].BlendEnable = on;
    bd.RenderTarget[0].SrcBlend = src; bd.RenderTarget[0].DestBlend = dst; bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = srca; bd.RenderTarget[0].DestBlendAlpha = dsta; bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = mask;
    ID3D11BlendState *b = NULL;
    d.dev->CreateBlendState(&bd, &b);
    return b;
}

#define FAILIF(c, msg) do { if (c) { img.err = msg; goto out; } } while (0)

/* ---------------- stages ---------------- */
static void st_solid(Dev &d, Img &img)
{
    Target t; Pipe p; ID3D11Buffer *vb = NULL;
    if (!mk_target(d, t, img.err) || !mk_pipe(d, p, "vs_quad", "ps_solid", IL_QUAD, 1, img.err)) goto out;
    vb = quad_vb(d, -0.5f, -0.5f, 0.5f, 0.5f);
    begin(d, t); draw_quad(d, p, vb);
    readback(d, t, img);
out:
    rel(vb); free_target(t);
}

// a 16x16 8-bit pattern (alpha / red gradient with a checker)
static void pattern8(unsigned char *b, int w, int h, int pitch)
{
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            b[y * pitch + x] = (unsigned char)(((x * 16 + y * 3) & 0xff) ^ (((x ^ y) & 1) ? 0x80 : 0));
}

enum Up { UP_UPDATE, UP_DISCARD, UP_INIT };
static void st_tex8(Dev &d, Img &img, DXGI_FORMAT fmt, Up how, const char *ps, bool premul_mask)
{
    Target t; Pipe p; ID3D11Buffer *vb = NULL; ID3D11Texture2D *tx = NULL; ID3D11ShaderResourceView *srv = NULL; ID3D11SamplerState *smp = NULL; ID3D11BlendState *bs = NULL;
    unsigned char pat[16 * 16];
    D3D11_TEXTURE2D_DESC td = {};
    D3D11_SUBRESOURCE_DATA sd = { pat, 16, 0 };
    HRESULT hr;
    pattern8(pat, 16, 16, 16);
    if (!mk_target(d, t, img.err) || !mk_pipe(d, p, "vs_quad", ps, IL_QUAD, 1, img.err)) goto out;
    td.Width = 16; td.Height = 16; td.MipLevels = 1; td.ArraySize = 1; td.Format = fmt; td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.Usage = how == UP_DISCARD ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT; td.CPUAccessFlags = how == UP_DISCARD ? D3D11_CPU_ACCESS_WRITE : 0;
    hr = d.dev->CreateTexture2D(&td, how == UP_INIT ? &sd : NULL, &tx);
    FAILIF(FAILED(hr), "texture create failed");
    if (how == UP_UPDATE) {
        d.ctx->UpdateSubresource(tx, 0, NULL, pat, 16, 0);
    } else if (how == UP_DISCARD) {
        D3D11_MAPPED_SUBRESOURCE m;
        hr = d.ctx->Map(tx, 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
        FAILIF(FAILED(hr), "Map WRITE_DISCARD failed");
        for (int y = 0; y < 16; y++) memcpy((unsigned char *)m.pData + y * m.RowPitch, pat + y * 16, 16);
        d.ctx->Unmap(tx, 0);
    }
    hr = d.dev->CreateShaderResourceView(tx, NULL, &srv);
    FAILIF(FAILED(hr), "srv create failed");
    smp = point_sampler(d);
    vb = quad_vb(d);
    begin(d, t);
    if (premul_mask) {
        bs = blend(d, true, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, 0xf);
        d.ctx->OMSetBlendState(bs, NULL, 0xffffffff);
    }
    d.ctx->PSSetShaderResources(0, 1, &srv);
    d.ctx->PSSetSamplers(0, 1, &smp);
    draw_quad(d, p, vb);
    readback(d, t, img);
out:
    rel(vb); rel(tx); rel(srv); rel(smp); rel(bs); free_target(t);
}

// S1c: draw into an A8 render target, then sample it (D2D / DComp glyph-mask surface)
static void st_a8rt(Dev &d, Img &img)
{
    Target t, a; Pipe pw, ps; ID3D11Buffer *vb = NULL; ID3D11ShaderResourceView *srv = NULL; ID3D11SamplerState *smp = NULL;
    const float half[4] = { 0, 0, 0, 0.5f };
    if (!mk_target(d, t, img.err) || !mk_target(d, a, img.err, DXGI_FORMAT_A8_UNORM, D3D11_BIND_SHADER_RESOURCE)) goto out;
    if (!mk_pipe(d, pw, "vs_quad", "ps_a8write", IL_QUAD, 1, img.err) || !mk_pipe(d, ps, "vs_quad", "ps_a8", IL_QUAD, 1, img.err)) goto out;
    FAILIF(FAILED(d.dev->CreateShaderResourceView(a.tex, NULL, &srv)), "a8 srv create failed");
    smp = point_sampler(d);
    vb = quad_vb(d, -0.6f, -0.6f, 0.6f, 0.6f);
    begin(d, a, half);
    draw_quad(d, pw, vb);
    rel(vb);
    vb = quad_vb(d);
    begin(d, t);
    d.ctx->PSSetShaderResources(0, 1, &srv);
    d.ctx->PSSetSamplers(0, 1, &smp);
    draw_quad(d, ps, vb);
    readback(d, t, img);
out:
    rel(vb); rel(srv); rel(smp); free_target(t); free_target(a);
}

// S2b..f: a typed buffer view of one 512 KiB buffer (D2D: R8_UINT, R16_SINT, R16G16_UINT, R32G32_FLOAT views of the same buffer)
static void st_buf(Dev &d, Img &img, DXGI_FORMAT fmt, UINT elem_bytes, const char *ps)
{
    Target t; Pipe p; ID3D11Buffer *vb = NULL, *b = NULL; ID3D11ShaderResourceView *srv = NULL;
    std::vector<unsigned char> data(512 * 1024);
    D3D11_SHADER_RESOURCE_VIEW_DESC vd = {};
    HRESULT hr;
    for (size_t i = 0; i < data.size(); i++) data[i] = (unsigned char)((i * 7 + (i >> 7) * 13) ^ (i >> 9));
    if (fmt == DXGI_FORMAT_R32G32_FLOAT)
        for (size_t i = 0; i < data.size() / 4; i++) { float f = (float)(i % 977) * 0.37f; memcpy(&data[i * 4], &f, 4); }
    if (!mk_target(d, t, img.err) || !mk_pipe(d, p, "vs_quad", ps, IL_QUAD, 1, img.err)) goto out;
    b = mk_buf(d, data.data(), (UINT)data.size(), D3D11_BIND_SHADER_RESOURCE);
    FAILIF(!b, "buffer create failed");
    vd.Format = fmt; vd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; vd.Buffer.FirstElement = 0; vd.Buffer.NumElements = (UINT)data.size() / elem_bytes;
    hr = d.dev->CreateShaderResourceView(b, &vd, &srv);
    FAILIF(FAILED(hr), "buffer srv create failed");
    vb = quad_vb(d, -1, -1, 1, 1);
    begin(d, t);
    d.ctx->PSSetShaderResources(0, 1, &srv);
    draw_quad(d, p, vb);
    readback(d, t, img);
out:
    rel(vb); rel(b); rel(srv); free_target(t);
}

// S3: instanced quads, AtlasEngine layout in slot 1, DrawIndexedInstanced(6, n)
static void st_inst(Dev &d, Img &img, bool slot1, const char *ps_name = "ps_inst", ID3D11ShaderResourceView *atlas = NULL, int blendform = 0, const QuadInstance *qi = NULL, int nqi = 0)
{
    Target t; Pipe p; ID3D11Buffer *vb0 = NULL, *vb1 = NULL, *ib = NULL; ID3D11BlendState *bs = NULL;
    const float corners[8] = { 0, 0, 1, 0, 0, 1, 1, 1 };
    const uint16_t idx[6] = { 0, 1, 2, 2, 1, 3 };
    QuadInstance q[24];
    int n = 24;
    UINT strides[2] = { 8, sizeof(QuadInstance) }, offs[2] = { 0, 0 };
    if (!mk_target(d, t, img.err)) goto out;
    if (slot1 ? !mk_pipe(d, p, "vs_inst", ps_name, IL_INST, 7, img.err) : !mk_pipe(d, p, "vs_iid", ps_name, IL_QUAD, 1, img.err)) goto out;
    if (qi) { memcpy(q, qi, sizeof(QuadInstance) * nqi); n = nqi; }
    else
        for (int i = 0; i < n; i++) {
            q[i].shadingType = (uint16_t)(i % 3); q[i].rs[0] = (uint8_t)(1 + (i & 1)); q[i].rs[1] = 1;
            q[i].pos[0] = (int16_t)(2 + (i % 8) * 15 - (i == 0 ? 4 : 0)); q[i].pos[1] = (int16_t)(2 + (i / 8) * 20);
            q[i].size[0] = 6; q[i].size[1] = (uint16_t)(10 + (i & 3)); q[i].tc[0] = q[i].tc[1] = 0;
            q[i].color = 0xff000000u | (uint32_t)(i * 10) | (uint32_t)(255 - i * 10) << 8 | (uint32_t)(i * 37 & 255) << 16;
        }
    vb0 = mk_buf(d, corners, sizeof corners, D3D11_BIND_VERTEX_BUFFER);
    vb1 = mk_buf(d, q, sizeof(QuadInstance) * n, D3D11_BIND_VERTEX_BUFFER);
    ib = mk_buf(d, idx, sizeof idx, D3D11_BIND_INDEX_BUFFER);
    FAILIF(!vb0 || !vb1 || !ib, "buffer create failed");
    begin(d, t);
    if (blendform == 1) bs = blend(d, true, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC1_COLOR, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC1_ALPHA, 0xf);
    if (blendform == 2) bs = blend(d, true, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, 0xf);
    if (bs) d.ctx->OMSetBlendState(bs, NULL, 0xffffffff);
    if (atlas) d.ctx->PSSetShaderResources(0, 1, &atlas);
    {
        ID3D11Buffer *vbs[2] = { vb0, vb1 };
        d.ctx->IASetInputLayout(p.il);
        d.ctx->IASetVertexBuffers(0, slot1 ? 2 : 1, vbs, strides, offs);
        d.ctx->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);
        d.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d.ctx->VSSetShader(p.vs, NULL, 0);
        d.ctx->PSSetShader(p.ps, NULL, 0);
        d.ctx->DrawIndexedInstanced(6, n, 0, 0, 0);
    }
    readback(d, t, img);
out:
    rel(vb0); rel(vb1); rel(ib); rel(bs); free_target(t);
}

// S4: blend forms over the clear colour
static void st_blend(Dev &d, Img &img, int form)
{
    Target t; Pipe p; ID3D11Buffer *vb = NULL; ID3D11BlendState *bs = NULL;
    const float bf[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    const char *ps = form == 0 ? "ps_dual" : "ps_premul";
    if (!mk_target(d, t, img.err) || !mk_pipe(d, p, "vs_quad", ps, IL_QUAD, 1, img.err)) goto out;
    switch (form) {
    case 0: bs = blend(d, true, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC1_COLOR, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC1_ALPHA, 0xf); break;  // ClearType (AtlasEngine / D2D)
    case 1: bs = blend(d, true, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, 0x7); break;  // RGB-only mask, premultiplied
    case 2: bs = blend(d, true, D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, 0xf); break;
    case 3: bs = blend(d, true, D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, 0x7); break;  // blend factor + RGB mask (notepad's PSO)
    case 4: bs = blend(d, false, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, 0x7); break;  // RGB mask without blending
    }
    FAILIF(!bs, "blend state create failed");
    vb = quad_vb(d);
    begin(d, t);
    d.ctx->OMSetBlendState(bs, bf, 0xffffffff);
    draw_quad(d, p, vb);
    readback(d, t, img);
out:
    rel(vb); rel(bs); free_target(t);
}

// S5: D2D on a D3D11 texture of this device. mode: 0 FillRectangle, 1 DrawText grayscale, 2 DrawText ClearType, 3 DrawGlyphRun grayscale, 4 legacy DXGI surface RT DrawText grayscale
static bool d2d_draw(Dev &d, ID3D11Texture2D *tex, int mode, std::string &err, bool transparent = false, const wchar_t *text = L"Hg text 0123", float size = 16.0f)
{
    IDXGISurface *surf = NULL; IDXGIDevice *xd = NULL; ID2D1Device *d2dev = NULL; ID2D1DeviceContext *dc = NULL; ID2D1Bitmap1 *bmp = NULL; ID2D1RenderTarget *rt = NULL;
    ID2D1SolidColorBrush *br = NULL; IDWriteTextFormat *tf = NULL; IDWriteFontFace *ff = NULL; IDWriteFontCollection *fc = NULL; IDWriteFontFamily *fam = NULL; IDWriteFont *font = NULL;
    HRESULT hr;
    bool ok = false;
    char b[160];
    tex->QueryInterface(__uuidof(IDXGISurface), (void **)&surf);
    if (mode == 4) {
        D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_HARDWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        hr = d.d2f->CreateDxgiSurfaceRenderTarget(surf, &rp, &rt);
        if (FAILED(hr)) { snprintf(b, sizeof b, "CreateDxgiSurfaceRenderTarget hr 0x%08lx", (unsigned long)hr); err = b; goto out; }
    } else {
        d.dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&xd);
        hr = d.d2f->CreateDevice(xd, &d2dev);
        if (SUCCEEDED(hr)) hr = d2dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc);
        if (FAILED(hr)) { snprintf(b, sizeof b, "D2D device / context hr 0x%08lx", (unsigned long)hr); err = b; goto out; }
        D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        hr = dc->CreateBitmapFromDxgiSurface(surf, &bp, &bmp);
        if (FAILED(hr)) { snprintf(b, sizeof b, "CreateBitmapFromDxgiSurface hr 0x%08lx", (unsigned long)hr); err = b; goto out; }
        dc->SetTarget(bmp);
        rt = dc; rt->AddRef();
    }
    rt->SetTextAntialiasMode(mode == 2 ? D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE : D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    rt->BeginDraw();
    rt->Clear(transparent ? D2D1::ColorF(0, 0, 0, 0) : D2D1::ColorF(CLEAR[0], CLEAR[1], CLEAR[2], 1));
    rt->CreateSolidColorBrush(transparent ? D2D1::ColorF(1, 1, 1, 1) : D2D1::ColorF(1.0f, 0.95f, 0.2f, 1), &br);
    if (mode == 0) {
        rt->FillRectangle(D2D1::RectF(10, 10, 60, 40), br);
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(70, 8, 120, 56), 8, 8), br);
    } else if (mode == 3) {
        d.dwf->GetSystemFontCollection(&fc);
        UINT32 fi = 0; BOOL ex = FALSE;
        if (fc) fc->FindFamilyName(L"Segoe UI", &fi, &ex);
        if (fc && ex) fc->GetFontFamily(fi, &fam);
        if (fam) fam->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &font);
        if (font) font->CreateFontFace(&ff);
        if (!ff) { err = "no Segoe UI font face"; rt->EndDraw(); goto out; }
        UINT32 cps[6] = { 'H', 'g', ' ', 'r', 'u', 'n' };
        UINT16 gi[6]; float adv[6];
        ff->GetGlyphIndices(cps, 6, gi);
        for (int i = 0; i < 6; i++) adv[i] = 9.0f;
        DWRITE_GLYPH_RUN gr = {};
        gr.fontFace = ff; gr.fontEmSize = size; gr.glyphCount = 6; gr.glyphIndices = gi; gr.glyphAdvances = adv;
        rt->DrawGlyphRun(D2D1::Point2F(6, 40), &gr, br);
    } else {
        hr = d.dwf->CreateTextFormat(L"Segoe UI", NULL, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &tf);
        if (FAILED(hr)) { snprintf(b, sizeof b, "CreateTextFormat hr 0x%08lx", (unsigned long)hr); err = b; rt->EndDraw(); goto out; }
        rt->DrawText(text, (UINT32)wcslen(text), tf, D2D1::RectF(4, 4, (float)W, (float)H), br);
    }
    hr = rt->EndDraw();
    if (FAILED(hr)) { snprintf(b, sizeof b, "EndDraw hr 0x%08lx", (unsigned long)hr); err = b; goto out; }
    ok = true;
out:
    rel(br); rel(tf); rel(ff); rel(font); rel(fam); rel(fc); rel(bmp); rel(dc); rel(rt); rel(d2dev); rel(xd); rel(surf);
    return ok;
}

static void st_d2d(Dev &d, Img &img, int mode)
{
    Target t;
    if (!mk_target(d, t, img.err)) goto out;
    if (!d2d_draw(d, t.tex, mode, img.err)) goto out;
    readback(d, t, img);
out:
    free_target(t);
}


// S7 (REGIONSPLIT): a Load-regime D2D pass.  The target is filled first (one BeginDraw / EndDraw), then ONE BeginDraw without Clear holds n separate DrawGlyphRun / DrawText calls (different strings, sizes and
// positions) with an opaque fill between every third one and one over a region with no glyphs last.  Every draw of such a D2D pass carries its own GG4U2 vertex slot table (DESKFIX-PLAN 2): the region regime
// refused the several tables and dropped the whole pass.  two = alternate Segoe UI and Segoe Fluent Icons (two glyph textures in the pass).
static bool d2d_multi(Dev &d, ID3D11Texture2D *tex, int n, bool two, std::string &err)
{
    IDXGISurface *surf = NULL; IDXGIDevice *xd = NULL; ID2D1Device *d2dev = NULL; ID2D1DeviceContext *dc = NULL; ID2D1Bitmap1 *bmp = NULL;
    ID2D1SolidColorBrush *br = NULL, *fb = NULL; IDWriteTextFormat *tf[2] = { NULL, NULL }; IDWriteFontFace *ff[2] = { NULL, NULL };
    IDWriteFontCollection *fc = NULL; HRESULT hr; bool ok = false; char b[160];
    const wchar_t *fam_name[2] = { L"Segoe UI", L"Segoe Fluent Icons" };
    static const wchar_t *strs[8] = { L"Hg run", L"Edit", L"View 12", L"B I S", L"Quick", L"Search", L"/30/2026", L"Home" };
    tex->QueryInterface(__uuidof(IDXGISurface), (void **)&surf);
    d.dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&xd);
    hr = d.d2f->CreateDevice(xd, &d2dev);
    if (SUCCEEDED(hr)) hr = d2dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc);
    if (FAILED(hr)) { snprintf(b, sizeof b, "D2D device / context hr 0x%08lx", (unsigned long)hr); err = b; goto out; }
    {
        D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        hr = dc->CreateBitmapFromDxgiSurface(surf, &bp, &bmp);
    }
    if (FAILED(hr)) { snprintf(b, sizeof b, "CreateBitmapFromDxgiSurface hr 0x%08lx", (unsigned long)hr); err = b; goto out; }
    dc->SetTarget(bmp);
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.95f, 0.2f, 1), &br);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.9f, 0.2f, 0.3f, 1), &fb);
    d.dwf->GetSystemFontCollection(&fc);
    for (int f = 0; f < 2; f++) {
        UINT32 fi = 0; BOOL ex = FALSE; IDWriteFontFamily *fam = NULL; IDWriteFont *font = NULL;
        if (fc) fc->FindFamilyName(fam_name[f], &fi, &ex);
        if (!ex) fc->FindFamilyName(L"Segoe UI", &fi, &ex);    // no icon font on this host: both slots use Segoe UI
        if (fc && ex) fc->GetFontFamily(fi, &fam);
        if (fam) fam->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &font);
        if (font) font->CreateFontFace(&ff[f]);
        rel(font); rel(fam);
        d.dwf->CreateTextFormat(fam_name[f], NULL, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 9.0f + f, L"en-us", &tf[f]);
    }
    if (!ff[0] || !tf[0]) { err = "no Segoe UI font"; goto out; }
    dc->BeginDraw();   // 1: fill the target (so the next pass is a Load pass)
    dc->Clear(D2D1::ColorF(CLEAR[0], CLEAR[1], CLEAR[2], 1));
    dc->FillRectangle(D2D1::RectF(0, 0, 128, 3), fb);
    hr = dc->EndDraw();
    if (FAILED(hr)) { snprintf(b, sizeof b, "EndDraw (fill) hr 0x%08lx", (unsigned long)hr); err = b; goto out; }
    dc->BeginDraw();   // 2: no Clear: n draws
    for (int i = 0; i < n; i++) {
        int f = two ? (i & 1) : 0;
        float x = 2.0f + (float)(i % 4) * 31.0f, y = 4.0f + (float)((i / 4) % 7) * 8.0f + (float)(i / 28) * 3.0f;
        if (!(i & 1) || two) {
            UINT32 cps[6]; UINT16 gi[6]; float adv[6]; const wchar_t *st = strs[i & 7];
            for (int k = 0; k < 6; k++) { cps[k] = (UINT32)(f && two ? (0xE700 + ((i * 7 + k) & 0x3f)) : st[k % wcslen(st)]); adv[k] = 5.0f; }
            ff[f]->GetGlyphIndices(cps, 6, gi);
            DWRITE_GLYPH_RUN gr = {};
            gr.fontFace = ff[f]; gr.fontEmSize = 8.0f + (float)(i % 3); gr.glyphCount = 6; gr.glyphIndices = gi; gr.glyphAdvances = adv;
            dc->DrawGlyphRun(D2D1::Point2F(x, y + 7), &gr, br);
        } else {
            const wchar_t *st = strs[(i * 3) & 7];
            dc->DrawText(st, (UINT32)wcslen(st), tf[0], D2D1::RectF(x, y, x + 30, y + 8), br);
        }
        dc->Flush();   // D2D batches calls into 3-4 draws of the same state: Flush makes every call its own draw, each with the slot table of its own dynamic vertex-buffer window (dwm's / Notepad's passes)
        if (i % 3 == 2) dc->FillRectangle(D2D1::RectF(100.0f + (float)(i % 5) * 5.0f, 58.0f, 104.0f + (float)(i % 5) * 5.0f, 61.0f), fb);   // an opaque fill between the runs, in a region with no glyphs
    }
    dc->FillRectangle(D2D1::RectF(118, 50, 128, 64), fb);   // last: over a region that has no glyphs
    hr = dc->EndDraw();
    if (FAILED(hr)) { snprintf(b, sizeof b, "EndDraw hr 0x%08lx", (unsigned long)hr); err = b; goto out; }
    ok = true;
out:
    rel(br); rel(fb); for (int f = 0; f < 2; f++) { rel(tf[f]); rel(ff[f]); } rel(fc); rel(bmp); rel(dc); rel(d2dev); rel(xd); rel(surf);
    return ok;
}

static void st_d2d_multi(Dev &d, Img &img, int n, bool two)
{
    Target t;
    if (!mk_target(d, t, img.err)) goto out;
    if (!d2d_multi(d, t.tex, n, two, img.err)) goto out;
    readback(d, t, img);
out:
    free_target(t);
}

// S6: D2D draws white glyphs into a transparent BGRA atlas (128x64), then the instanced pass of S3 samples it with ClearType / premultiplied blending
static void st_atlas(Dev &d, Img &img, int form)
{
    Target at; ID3D11ShaderResourceView *srv = NULL;
    QuadInstance q[4];
    if (!mk_target(d, at, img.err, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE)) goto out;
    if (!d2d_draw(d, at.tex, 1, img.err, true, L"Atlas", 22.0f)) goto out;
    FAILIF(FAILED(d.dev->CreateShaderResourceView(at.tex, NULL, &srv)), "atlas srv failed");
    // two quads: the atlas top-left 64x32 at (2, 2) and (60, 30)
    for (int i = 0; i < 2; i++) {
        memset(&q[i], 0, sizeof q[i]);
        q[i].shadingType = 1; q[i].rs[0] = q[i].rs[1] = 1; q[i].pos[0] = (int16_t)(2 + 58 * i); q[i].pos[1] = (int16_t)(2 + 28 * i);
        q[i].size[0] = 64; q[i].size[1] = 32; q[i].tc[0] = 0; q[i].tc[1] = 0; q[i].color = 0xffffffffu;
    }
    st_inst(d, img, true, form == 1 ? "ps_atlas" : "ps_atlas_gray", srv, form, q, 2);
out:
    rel(srv); free_target(at);
}

/* ---------------- driver ---------------- */
struct Stage { const char *name; void (*fn)(Dev &, Img &); };
#define ST(n, body) static void n(Dev &d, Img &img) { body; }
ST(s0_solid, st_solid(d, img))
ST(s1a_a8_update, st_tex8(d, img, DXGI_FORMAT_A8_UNORM, UP_UPDATE, "ps_a8", false))
ST(s1b_a8_discard, st_tex8(d, img, DXGI_FORMAT_A8_UNORM, UP_DISCARD, "ps_a8", false))
ST(s1c_a8_init, st_tex8(d, img, DXGI_FORMAT_A8_UNORM, UP_INIT, "ps_a8", false))
ST(s1d_a8_rt, st_a8rt(d, img))
ST(s1e_a8_mask_blend, st_tex8(d, img, DXGI_FORMAT_A8_UNORM, UP_UPDATE, "ps_a8mask", true))
ST(s2a_r8_update, st_tex8(d, img, DXGI_FORMAT_R8_UNORM, UP_UPDATE, "ps_r8", false))
ST(s2b_buf_r32u, st_buf(d, img, DXGI_FORMAT_R32_UINT, 4, "ps_buf32"))
ST(s2c_buf_r8u_bitmask, st_buf(d, img, DXGI_FORMAT_R8_UINT, 1, "ps_bitmask"))
ST(s2d_buf_r8u, st_buf(d, img, DXGI_FORMAT_R8_UINT, 1, "ps_r8u"))
ST(s2e_buf_r16s, st_buf(d, img, DXGI_FORMAT_R16_SINT, 2, "ps_r16s"))
ST(s2f_buf_rg16u, st_buf(d, img, DXGI_FORMAT_R16G16_UINT, 4, "ps_rg16u"))
ST(s2g_buf_rg32f, st_buf(d, img, DXGI_FORMAT_R32G32_FLOAT, 8, "ps_rg32f"))
ST(s3a_inst_iid, st_inst(d, img, false))
ST(s3b_inst_slot1, st_inst(d, img, true))
ST(s4a_dual_cleartype, st_blend(d, img, 0))
ST(s4b_mask_rgb_premul, st_blend(d, img, 1))
ST(s4c_blend_factor, st_blend(d, img, 2))
ST(s4d_blend_factor_rgb, st_blend(d, img, 3))
ST(s4e_mask_rgb_noblend, st_blend(d, img, 4))
ST(s5a_d2d_fill, st_d2d(d, img, 0))
ST(s5b_d2d_text_gray, st_d2d(d, img, 1))
ST(s5c_d2d_text_cleartype, st_d2d(d, img, 2))
ST(s5d_d2d_glyphrun, st_d2d(d, img, 3))
ST(s5e_d2d_dxgirt_text, st_d2d(d, img, 4))
ST(s6a_atlas_gray, st_atlas(d, img, 2))
ST(s6b_atlas_cleartype, st_atlas(d, img, 1))
ST(s7a_d2d_multi_n02, st_d2d_multi(d, img, 2, false))
ST(s7b_d2d_multi_2font_n02, st_d2d_multi(d, img, 2, true))
ST(s7a_d2d_multi_n04, st_d2d_multi(d, img, 4, false))
ST(s7b_d2d_multi_2font_n04, st_d2d_multi(d, img, 4, true))
ST(s7a_d2d_multi_n08, st_d2d_multi(d, img, 8, false))
ST(s7b_d2d_multi_2font_n08, st_d2d_multi(d, img, 8, true))
ST(s7a_d2d_multi_n12, st_d2d_multi(d, img, 12, false))
ST(s7b_d2d_multi_2font_n12, st_d2d_multi(d, img, 12, true))
ST(s7a_d2d_multi_n16, st_d2d_multi(d, img, 16, false))
ST(s7b_d2d_multi_2font_n16, st_d2d_multi(d, img, 16, true))
ST(s7a_d2d_multi_n24, st_d2d_multi(d, img, 24, false))
ST(s7b_d2d_multi_2font_n24, st_d2d_multi(d, img, 24, true))
ST(s7a_d2d_multi_n32, st_d2d_multi(d, img, 32, false))
ST(s7b_d2d_multi_2font_n32, st_d2d_multi(d, img, 32, true))
ST(s7a_d2d_multi_n40, st_d2d_multi(d, img, 40, false))
ST(s7b_d2d_multi_2font_n40, st_d2d_multi(d, img, 40, true))
static const Stage STAGES[] = {
    { "s0_solid", s0_solid }, { "s1a_a8_update", s1a_a8_update }, { "s1b_a8_discard", s1b_a8_discard }, { "s1c_a8_init", s1c_a8_init }, { "s1d_a8_rt", s1d_a8_rt },
    { "s1e_a8_mask_blend", s1e_a8_mask_blend }, { "s2a_r8_update", s2a_r8_update }, { "s2b_buf_r32u", s2b_buf_r32u }, { "s2c_buf_r8u_bitmask", s2c_buf_r8u_bitmask },
    { "s2d_buf_r8u", s2d_buf_r8u }, { "s2e_buf_r16s", s2e_buf_r16s }, { "s2f_buf_rg16u", s2f_buf_rg16u }, { "s2g_buf_rg32f", s2g_buf_rg32f }, { "s3a_inst_iid", s3a_inst_iid },
    { "s3b_inst_slot1", s3b_inst_slot1 }, { "s4a_dual_cleartype", s4a_dual_cleartype }, { "s4b_mask_rgb_premul", s4b_mask_rgb_premul }, { "s4c_blend_factor", s4c_blend_factor },
    { "s4d_blend_factor_rgb", s4d_blend_factor_rgb }, { "s4e_mask_rgb_noblend", s4e_mask_rgb_noblend }, { "s5a_d2d_fill", s5a_d2d_fill }, { "s5b_d2d_text_gray", s5b_d2d_text_gray },
    { "s5c_d2d_text_cleartype", s5c_d2d_text_cleartype }, { "s5d_d2d_glyphrun", s5d_d2d_glyphrun }, { "s5e_d2d_dxgirt_text", s5e_d2d_dxgirt_text }, { "s6a_atlas_gray", s6a_atlas_gray },
    { "s6b_atlas_cleartype", s6b_atlas_cleartype },
    { "s7a_d2d_multi_n02", s7a_d2d_multi_n02 }, { "s7b_d2d_multi_2font_n02", s7b_d2d_multi_2font_n02 }, { "s7a_d2d_multi_n04", s7a_d2d_multi_n04 }, { "s7b_d2d_multi_2font_n04", s7b_d2d_multi_2font_n04 }, { "s7a_d2d_multi_n08", s7a_d2d_multi_n08 }, { "s7b_d2d_multi_2font_n08", s7b_d2d_multi_2font_n08 }, { "s7a_d2d_multi_n12", s7a_d2d_multi_n12 }, { "s7b_d2d_multi_2font_n12", s7b_d2d_multi_2font_n12 }, { "s7a_d2d_multi_n16", s7a_d2d_multi_n16 }, { "s7b_d2d_multi_2font_n16", s7b_d2d_multi_2font_n16 }, { "s7a_d2d_multi_n24", s7a_d2d_multi_n24 }, { "s7b_d2d_multi_2font_n24", s7b_d2d_multi_2font_n24 }, { "s7a_d2d_multi_n32", s7a_d2d_multi_n32 }, { "s7b_d2d_multi_2font_n32", s7b_d2d_multi_2font_n32 }, { "s7a_d2d_multi_n40", s7a_d2d_multi_n40 }, { "s7b_d2d_multi_2font_n40", s7b_d2d_multi_2font_n40 },
};

static bool open_dev(Dev &d, bool warp)
{
    IDXGIFactory1 *f = NULL; IDXGIAdapter1 *pick = NULL;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0, got;
    HRESULT hr;
    d.name = warp ? "warp" : "ours";
    if (!warp) {
        CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&f);
        for (UINT i = 0; f; i++) {
            IDXGIAdapter1 *a = NULL;
            if (f->EnumAdapters1(i, &a) != S_OK) break;
            DXGI_ADAPTER_DESC1 ds; a->GetDesc1(&ds);
            printf("adapter %u \"%ls\" vendor 0x%x device 0x%x luid %08lx:%08lx\n", i, ds.Description, ds.VendorId, ds.DeviceId, (unsigned long)ds.AdapterLuid.HighPart, (unsigned long)ds.AdapterLuid.LowPart);
            if (!pick && (ds.VendorId == OURS_VENDOR || wcsstr(ds.Description, L"Apple"))) { pick = a; a = NULL; }
            rel(a);
        }
        rel(f);
        if (!pick) { printf("ours: no adapter of ours\n"); return false; }
    }
    hr = D3D11CreateDevice(pick, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1, D3D11_SDK_VERSION, &d.dev, &got, &d.ctx);
    rel(pick);
    printf("%s: D3D11CreateDevice hr 0x%08lx feature level 0x%x\n", d.name, (unsigned long)hr, (unsigned)got);
    if (FAILED(hr)) return false;
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), NULL, (void **)&d.d2f))) return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown **)&d.dwf))) return false;
    return true;
}

static void close_dev(Dev &d) { rel(d.dwf); rel(d.d2f); rel(d.ctx); rel(d.dev); }

static void dump(const char *stage, const char *who, const Img &img)
{
    if (img.px.empty()) return;
    std::string p = g_outdir + "\\" + stage + "_" + who + ".ppm";
    FILE *f = fopen(p.c_str(), "wb");
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", W, H);
        for (int i = 0; i < W * H; i++) { unsigned char rgb[3] = { img.px[i * 4 + 2], img.px[i * 4 + 1], img.px[i * 4 + 0] }; fwrite(rgb, 1, 3, f); }
        fclose(f);
    }
    p = g_outdir + "\\" + stage + "_" + who + "_a.pgm";
    f = fopen(p.c_str(), "wb");
    if (f) {
        fprintf(f, "P5\n%d %d\n255\n", W, H);
        for (int i = 0; i < W * H; i++) fputc(img.px[i * 4 + 3], f);
        fclose(f);
    }
}

static int coverage(const Img &img)
{
    const unsigned char c[4] = { (unsigned char)(CLEAR[2] * 255 + 0.5f), (unsigned char)(CLEAR[1] * 255 + 0.5f), (unsigned char)(CLEAR[0] * 255 + 0.5f), 255 };
    int n = 0;
    for (int i = 0; i < W * H; i++)
        for (int k = 0; k < 4; k++)
            if (abs((int)img.px[i * 4 + k] - (int)c[k]) > 2) { n++; break; }
    return n;
}


// ---- --umd: the UMD file name D3D11 asks the kernel for, replaced in this process (P9HANG round 28) ----
typedef LONG (APIENTRY *PFN_QAI)(void *);
struct QAI { UINT hAdapter; UINT Type; VOID *pPrivate; UINT Size; };      // D3DKMT_QUERYADAPTERINFO
static PFN_QAI g_qai_orig;
static WCHAR g_umd_path[MAX_PATH];
static int g_umd_hits;
static LONG APIENTRY qai_hook(void *a)
{
    LONG st = g_qai_orig(a);
    QAI *q = (QAI *)a;
    if (st == 0 && q->Type == 1 /* KMTQAITYPE_UMDRIVERNAME */ && q->pPrivate && q->Size >= sizeof(UINT) + MAX_PATH * sizeof(WCHAR)) {
        WCHAR *name = (WCHAR *)((BYTE *)q->pPrivate + sizeof(UINT));
        if (wcsstr(name, L"agxumd")) { wcscpy(name, g_umd_path); g_umd_hits++; }
    }
    if (st == 0 && q->Type == 48 /* KMTQAITYPE_QUERYREGISTRY */ && q->pPrivate && q->Size > 544) {
        // D3DDDI_QUERYREGISTRY_INFO: QueryType, QueryFlags, ValueName[MAX_PATH], ValueType, PhysicalAdapterIndex, OutputValueSize, Status, then the output at +544
        BYTE *r = (BYTE *)q->pPrivate;
        const WCHAR *vn = (const WCHAR *)(r + 8);
        UINT *osz = (UINT *)(r + 536), *status = (UINT *)(r + 540);
        WCHAR *out = (WCHAR *)(r + 544);
        if (*status == 1 /* SUCCESS */ && !_wcsnicmp(vn, L"UserModeDriverName", 18) && *osz >= 2) {
            UINT cap = (UINT)(q->Size - 544) / sizeof(WCHAR), nch = *osz / sizeof(WCHAR), k = 0;
            std::vector<WCHAR> nw;
            bool hit = false;
            while (k < nch && out[k]) {                      // REG_MULTI_SZ (or REG_SZ): every entry naming agxumd becomes the candidate
                const WCHAR *e = out + k;
                size_t l = wcslen(e);
                const WCHAR *src = wcsstr(e, L"agxumd") ? (hit = true, g_umd_path) : e;
                nw.insert(nw.end(), src, src + wcslen(src)); nw.push_back(0);
                k += (UINT)l + 1;
            }
            nw.push_back(0);
            if (hit && nw.size() <= cap) { memcpy(out, nw.data(), nw.size() * sizeof(WCHAR)); *osz = (UINT)(nw.size() * sizeof(WCHAR)); g_umd_hits++; }
        }
    }
    return st;
}
typedef HMODULE (WINAPI *PFN_LLEXW)(LPCWSTR, HANDLE, DWORD);
static PFN_LLEXW g_llexw_orig;
static HMODULE WINAPI llexw_hook(LPCWSTR f, HANDLE h, DWORD fl)
{
    // the runtime loads the UMD by the name it got from the kernel / registry: a path ending in agxumd.dll that is not the candidate is the installed one
    if (f && g_umd_path[0]) {
        size_t l = wcslen(f);
        if (l >= 10 && !_wcsicmp(f + l - 10, L"agxumd.dll") && _wcsicmp(f, g_umd_path)) {
            g_umd_hits++;
            return g_llexw_orig(g_umd_path, NULL, 0);
        }
    }
    return g_llexw_orig(f, h, fl);
}
/* the replacement for an imported function name, or NULL */
static void *hook_for(const char *fn, void *cur)
{
    if (!strcmp(fn, "D3DKMTQueryAdapterInfo") || !strcmp(fn, "NtGdiDdDDIQueryAdapterInfo")) { if (!g_qai_orig && cur != (void *)qai_hook) g_qai_orig = (PFN_QAI)cur; return (void *)qai_hook; }
    if (!strcmp(fn, "LoadLibraryExW")) { if (!g_llexw_orig && cur != (void *)llexw_hook) g_llexw_orig = (PFN_LLEXW)cur; return (void *)llexw_hook; }
    return NULL;
}
static int patch_thunks(BYTE *base, IMAGE_THUNK_DATA *names, IMAGE_THUNK_DATA *iat)
{
    int n = 0;
    for (; names->u1.AddressOfData; names++, iat++) {
        if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
        const char *fn = (const char *)((IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData))->Name;
        if (!iat->u1.Function) continue;
        void *rep = hook_for(fn, (void *)iat->u1.Function);
        if (!rep) continue;
        DWORD old;
        if (!VirtualProtect(&iat->u1.Function, sizeof(void *), PAGE_READWRITE, &old)) continue;
        iat->u1.Function = (ULONG_PTR)rep;
        VirtualProtect(&iat->u1.Function, sizeof(void *), old, &old);
        n++;
    }
    return n;
}
static int hook_module(HMODULE m)
{
    BYTE *b = (BYTE *)m;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(b + ((IMAGE_DOS_HEADER *)b)->e_lfanew);
    IMAGE_DATA_DIRECTORY *im = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT], *dl = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    int n = 0;
    if (im->VirtualAddress)
        for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(b + im->VirtualAddress); d->Name; d++)
            if (d->OriginalFirstThunk) n += patch_thunks(b, (IMAGE_THUNK_DATA *)(b + d->OriginalFirstThunk), (IMAGE_THUNK_DATA *)(b + d->FirstThunk));
    if (dl->VirtualAddress)
        for (IMAGE_DELAYLOAD_DESCRIPTOR *d = (IMAGE_DELAYLOAD_DESCRIPTOR *)(b + dl->VirtualAddress); d->DllNameRVA; d++) {
            // a delay-load slot that is still the loader stub is resolved first, so the original pointer is the real function
            const char *dll = (const char *)(b + d->DllNameRVA);
            HMODULE t = LoadLibraryA(dll);
            IMAGE_THUNK_DATA *nm = (IMAGE_THUNK_DATA *)(b + d->ImportNameTableRVA), *ia = (IMAGE_THUNK_DATA *)(b + d->ImportAddressTableRVA);
            for (IMAGE_THUNK_DATA *x = nm, *y = ia; x->u1.AddressOfData; x++, y++) {
                if (IMAGE_SNAP_BY_ORDINAL(x->u1.Ordinal)) continue;
                const char *fn = (const char *)((IMAGE_IMPORT_BY_NAME *)(b + x->u1.AddressOfData))->Name;
                if (strcmp(fn, "D3DKMTQueryAdapterInfo") && strcmp(fn, "NtGdiDdDDIQueryAdapterInfo") && strcmp(fn, "LoadLibraryExW")) continue;
                FARPROC real = t ? GetProcAddress(t, fn) : NULL;
                if (!real) continue;
                void *rep = hook_for(fn, (void *)real);
                DWORD old;
                if (!rep || !VirtualProtect(&y->u1.Function, sizeof(void *), PAGE_READWRITE, &old)) continue;
                y->u1.Function = (ULONG_PTR)rep;
                VirtualProtect(&y->u1.Function, sizeof(void *), old, &old);
                n++;
            }
        }
    return n;
}
static bool umd_redirect(const char *path)
{
    MultiByteToWideChar(CP_ACP, 0, path, -1, g_umd_path, MAX_PATH);
    if (GetFileAttributesW(g_umd_path) == INVALID_FILE_ATTRIBUTES) { printf("--umd %s: no such file\n", path); return false; }
    const char *mods[] = { "d3d11.dll", "dxgi.dll", "d2d1.dll", "d3d11on12.dll", "dxcore.dll", "d3d10warp.dll" };
    int n = 0;
    for (const char *m : mods) { HMODULE h = LoadLibraryA(m); if (h) { int k = hook_module(h); if (k) printf("umd redirect: %s %d slot(s)\n", m, k); n += k; } }
    printf("umd redirect: %d import slot(s) -> %s\n", n, path);
    return n > 0;
}

int main(int argc, char **argv)
{
    const char *only = NULL, *adapter = "both";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--outdir") && i + 1 < argc) g_outdir = argv[++i];
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "--adapter") && i + 1 < argc) adapter = argv[++i];
        else if (!strcmp(argv[i], "--umd") && i + 1 < argc) { if (!umd_redirect(argv[++i])) return 6; }
        else if (!strcmp(argv[i], "--list")) { for (auto &s : STAGES) printf("%s\n", s.name); return 0; }
        else { printf("usage: d2dtext [--outdir DIR] [--only PREFIX] [--adapter ours|warp|both] [--umd PATH] [--list]\n"); return 2; }
    }
    CreateDirectoryA(g_outdir.c_str(), NULL);
    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    g_compile = dc ? (PFN_D3DCOMPILE)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!g_compile) { printf("d3dcompiler_47.dll / D3DCompile missing\n"); return 3; }
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    Dev ours, warp;
    bool use_o = strcmp(adapter, "warp") != 0, use_w = strcmp(adapter, "ours") != 0;
    if (use_o && !open_dev(ours, false)) return 4;
    if (use_w && !open_dev(warp, true)) return 5;
    int nmis = 0;
    for (auto &s : STAGES) {
        if (only && strncmp(s.name, only, strlen(only))) continue;
        Img io, iw;
        if (use_o) { printf("RUN %s ours\n", s.name); fflush(stdout); s.fn(ours, io); }
        if (use_w) s.fn(warp, iw);
        dump(s.name, "ours", io);
        dump(s.name, "warp", iw);
        int diff = 0, mx = 0;
        if (!io.px.empty() && !iw.px.empty())
            for (int i = 0; i < W * H; i++) {
                int bad = 0;
                for (int k = 0; k < 4; k++) { int dd = abs((int)io.px[i * 4 + k] - (int)iw.px[i * 4 + k]); if (dd > mx) mx = dd; if (dd > 8) bad = 1; }
                diff += bad;
            }
        const char *v = !io.err.empty() ? "OURS-FAIL" : !iw.err.empty() ? "WARP-FAIL" : (io.px.empty() || iw.px.empty()) ? "ONE-SIDED" : diff ? "MISMATCH" : "MATCH";
        if (strcmp(v, "MATCH")) nmis++;
        printf("STAGE %-24s ours_cov %5d warp_cov %5d diff %5d max %3d %s%s%s%s%s\n", s.name, io.px.empty() ? -1 : coverage(io), iw.px.empty() ? -1 : coverage(iw), diff, mx, v,
               io.err.empty() ? "" : " ours: ", io.err.c_str(), iw.err.empty() ? "" : " warp: ", iw.err.c_str());
        fflush(stdout);
    }
    close_dev(ours); close_dev(warp);
    if (g_umd_path[0]) printf("umd redirect: %d UMD name answer(s) replaced\n", g_umd_hits);
    printf("DONE %d stage(s) not MATCH\n", nmis);
    return nmis ? 1 : 0;
}
