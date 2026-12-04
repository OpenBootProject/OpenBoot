// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// d3d11scenes.cpp - offscreen D3D11 scene suite for the Apple M5 Pro GPU driver (D3D11-PATH.md section 7).  Our D3D12 UMD runs D3D11 through Windows' built-in D3D11On12; D3D11On12 passes the
// fxc DXBC (SM5, dxbc_shaders.h) on to the UMD, which converts it with dxilconv.  Every scene is drawn on the chosen adapter and compared with the picture WARP draws for the SAME scene
// (same reference format as d3d12scenes: DIR\<scene>.rgba = u32 w, u32 h, w*h RGBA8; same compare rule: hard / edge mismatches).
//   d3d11scenes.exe --adapter warp --dump DIR [scene ...]    writes the reference pictures (run on build-vm)
//   d3d11scenes.exe --adapter ours --ref DIR [scene ...]     our adapter (VendorId 0x100473c), compares with DIR, PASS/FAIL per scene, exit 0 only when all pass
//   d3d11scenes.exe --adapter warp --ref DIR                 sanity: WARP against its own references
//   d3d11scenes.exe --adapter N | --list-scenes | --outdir DIR (PPM of each picture)
// The compute scene (cs_sbuf) and the round trip scenes also carry an exact CPU check, which is the verdict for them whatever the reference says.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include <functional>
#include <algorithm>
#include "dxbc_shaders.h"

using Microsoft::WRL::ComPtr;
#define OURS_VENDOR 0x100473cu

struct Img { int w = 0, h = 0; std::vector<uint8_t> px; };
static const int W = 64, H = 64;

static bool save_rgba(const std::string &path, const Img &im)
{
    FILE *f = fopen(path.c_str(), "wb"); if (!f) return false;
    uint32_t hd[2] = { (uint32_t)im.w, (uint32_t)im.h };
    fwrite(hd, 4, 2, f); fwrite(im.px.data(), 1, im.px.size(), f); fclose(f); return true;
}
static bool load_rgba(const std::string &path, Img &im)
{
    FILE *f = fopen(path.c_str(), "rb"); if (!f) return false;
    uint32_t hd[2];
    if (fread(hd, 4, 2, f) != 2) { fclose(f); return false; }
    im.w = (int)hd[0]; im.h = (int)hd[1]; im.px.resize((size_t)im.w * im.h * 4);
    bool ok = fread(im.px.data(), 1, im.px.size(), f) == im.px.size(); fclose(f); return ok;
}
static void save_ppm(const std::string &path, const Img &im)
{
    FILE *f = fopen(path.c_str(), "wb"); if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", im.w, im.h);
    for (size_t i = 0; i < (size_t)im.w * im.h; i++) fwrite(&im.px[4 * i], 1, 3, f);
    fclose(f);
}
static bool differs(const uint8_t *a, const uint8_t *b, int tol) { for (int i = 0; i < 4; i++) if (abs((int)a[i] - (int)b[i]) > tol) return true; return false; }
// hard = a mismatch whose reference neighbourhood is flat; edge = a mismatch next to an edge in the reference (rasterisation rule)
static void compare(const Img &got, const Img &ref, int tol, long &hard, long &edge, int fh[2])
{
    hard = edge = 0; fh[0] = fh[1] = -1;
    for (int y = 0; y < ref.h; y++)
        for (int x = 0; x < ref.w; x++) {
            const uint8_t *g = &got.px[((size_t)y * got.w + x) * 4], *r = &ref.px[((size_t)y * ref.w + x) * 4];
            if (!differs(g, r, tol)) continue;
            bool flat = true;
            static const int dx[4] = { -1, 1, 0, 0 }, dy[4] = { 0, 0, -1, 1 };
            for (int k = 0; k < 4; k++) {
                int nx = x + dx[k], ny = y + dy[k];
                if (nx < 0 || ny < 0 || nx >= ref.w || ny >= ref.h) continue;
                if (differs(r, &ref.px[((size_t)ny * ref.w + nx) * 4], tol)) flat = false;
            }
            if (flat) { hard++; if (fh[0] < 0) { fh[0] = x; fh[1] = y; } } else edge++;
        }
}

#define HR(what, e) do { HRESULT _h = (e); if (FAILED(_h)) { printf("  %s failed 0x%08x\n", what, (unsigned)_h); return 1; } } while (0)

struct Dev { ComPtr<ID3D11Device> d; ComPtr<ID3D11DeviceContext> c; };

static ComPtr<ID3D11Texture2D> make_tex(Dev &v, UINT w, UINT h, DXGI_FORMAT f, D3D11_USAGE u, UINT bind, UINT cpu, const D3D11_SUBRESOURCE_DATA *init = nullptr)
{
    D3D11_TEXTURE2D_DESC d = {}; d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = f; d.SampleDesc.Count = 1; d.Usage = u; d.BindFlags = bind; d.CPUAccessFlags = cpu;
    ComPtr<ID3D11Texture2D> t; HRESULT hr = v.d->CreateTexture2D(&d, init, &t);
    if (FAILED(hr)) printf("  CreateTexture2D %ux%u fmt %d usage %d failed 0x%08x\n", w, h, (int)f, (int)u, (unsigned)hr);
    return t;
}
static ComPtr<ID3D11Buffer> make_buf(Dev &v, UINT size, D3D11_USAGE u, UINT bind, UINT cpu, UINT misc, UINT stride, const void *init)
{
    D3D11_BUFFER_DESC d = {}; d.ByteWidth = size; d.Usage = u; d.BindFlags = bind; d.CPUAccessFlags = cpu; d.MiscFlags = misc; d.StructureByteStride = stride;
    D3D11_SUBRESOURCE_DATA sd = { init, 0, 0 }; ComPtr<ID3D11Buffer> b; HRESULT hr = v.d->CreateBuffer(&d, init ? &sd : nullptr, &b);
    if (FAILED(hr)) printf("  CreateBuffer %u failed 0x%08x\n", size, (unsigned)hr);
    return b;
}
// CopyResource to a STAGING texture, Map READ, copy the rows out
static int readback(Dev &v, ID3D11Texture2D *src, Img &out)
{
    D3D11_TEXTURE2D_DESC d; src->GetDesc(&d);
    ComPtr<ID3D11Texture2D> st = make_tex(v, d.Width, d.Height, d.Format, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
    if (!st) return 1;
    v.c->CopyResource(st.Get(), src);
    D3D11_MAPPED_SUBRESOURCE m; HR("Map(READ)", v.c->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m));
    out.w = d.Width; out.h = d.Height; out.px.resize((size_t)out.w * out.h * 4);
    for (int y = 0; y < out.h; y++) memcpy(&out.px[(size_t)y * out.w * 4], (const uint8_t *)m.pData + (size_t)y * m.RowPitch, (size_t)out.w * 4);
    v.c->Unmap(st.Get(), 0);
    return 0;
}

// ---- a small draw harness: 64x64 RGBA8 render target (+ optional D32), one pipeline, a list of draws ----
enum Vtx { VX_COLOR, VX_UV };
struct Pipe {
    ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps; ComPtr<ID3D11InputLayout> il; ComPtr<ID3D11BlendState> bs; ComPtr<ID3D11DepthStencilState> ds; ComPtr<ID3D11RasterizerState> rs; ComPtr<ID3D11SamplerState> ss;
    UINT stride = 0;
};
static int make_pipe(Dev &v, Pipe &p, Vtx vx, const unsigned char *vsb, size_t vsn, const unsigned char *psb, size_t psn, bool blend, bool depth)
{
    HR("CreateVertexShader", v.d->CreateVertexShader(vsb, vsn, nullptr, &p.vs));
    HR("CreatePixelShader", v.d->CreatePixelShader(psb, psn, nullptr, &p.ps));
    static const D3D11_INPUT_ELEMENT_DESC ilc[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 }, { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
    static const D3D11_INPUT_ELEMENT_DESC ilu[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 }, { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
    HR("CreateInputLayout", v.d->CreateInputLayout(vx == VX_COLOR ? ilc : ilu, 2, vsb, vsn, &p.il));
    p.stride = vx == VX_COLOR ? 28 : 20;
    D3D11_BLEND_DESC bd = {}; bd.RenderTarget[0].RenderTargetWriteMask = 15;
    if (blend) { auto &r = bd.RenderTarget[0]; r.BlendEnable = TRUE; r.SrcBlend = D3D11_BLEND_SRC_ALPHA; r.DestBlend = D3D11_BLEND_INV_SRC_ALPHA; r.BlendOp = D3D11_BLEND_OP_ADD; r.SrcBlendAlpha = D3D11_BLEND_ONE; r.DestBlendAlpha = D3D11_BLEND_ZERO; r.BlendOpAlpha = D3D11_BLEND_OP_ADD; }
    HR("CreateBlendState", v.d->CreateBlendState(&bd, &p.bs));
    D3D11_DEPTH_STENCIL_DESC dd = {}; dd.DepthEnable = depth; dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; dd.DepthFunc = D3D11_COMPARISON_LESS;
    HR("CreateDepthStencilState", v.d->CreateDepthStencilState(&dd, &p.ds));
    D3D11_RASTERIZER_DESC rd = {}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
    HR("CreateRasterizerState", v.d->CreateRasterizerState(&rd, &p.rs));
    return 0;
}
struct Target { ComPtr<ID3D11Texture2D> tex, dtex; ComPtr<ID3D11RenderTargetView> rtv; ComPtr<ID3D11DepthStencilView> dsv; };
static int make_target(Dev &v, Target &t, bool depth)
{
    t.tex = make_tex(v, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0); if (!t.tex) return 1;
    HR("CreateRenderTargetView", v.d->CreateRenderTargetView(t.tex.Get(), nullptr, &t.rtv));
    if (depth) {
        t.dtex = make_tex(v, W, H, DXGI_FORMAT_D32_FLOAT, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0); if (!t.dtex) return 1;
        HR("CreateDepthStencilView", v.d->CreateDepthStencilView(t.dtex.Get(), nullptr, &t.dsv));
    }
    return 0;
}
static void bind_common(Dev &v, Target &t, Pipe &p, ID3D11Buffer *vb)
{
    D3D11_VIEWPORT vp = { 0, 0, (float)W, (float)H, 0, 1 }; v.c->RSSetViewports(1, &vp); v.c->RSSetState(p.rs.Get());
    ID3D11RenderTargetView *rt = t.rtv.Get(); v.c->OMSetRenderTargets(1, &rt, t.dsv.Get());
    const float bf[4] = { 0, 0, 0, 0 }; v.c->OMSetBlendState(p.bs.Get(), bf, 0xffffffff); v.c->OMSetDepthStencilState(p.ds.Get(), 0);
    v.c->IASetInputLayout(p.il.Get()); v.c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11Buffer *b = vb; UINT off = 0; v.c->IASetVertexBuffers(0, 1, &b, &p.stride, &off);
    v.c->VSSetShader(p.vs.Get(), nullptr, 0); v.c->PSSetShader(p.ps.Get(), nullptr, 0);
}
static void clear(Dev &v, Target &t, float r, float g, float b, float a)
{
    const float c[4] = { r, g, b, a }; v.c->ClearRenderTargetView(t.rtv.Get(), c);
    if (t.dsv) v.c->ClearDepthStencilView(t.dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
}

// vertex builders
static void vc(std::vector<float> &o, float x, float y, float z, float r, float g, float b, float a) { float v[7] = { x, y, z, r, g, b, a }; o.insert(o.end(), v, v + 7); }
static void quad_vc(std::vector<float> &o, float x0, float y0, float x1, float y1, float z, float r, float g, float b, float a)
{
    vc(o, x0, y0, z, r, g, b, a); vc(o, x0, y1, z, r, g, b, a); vc(o, x1, y1, z, r, g, b, a);
    vc(o, x0, y0, z, r, g, b, a); vc(o, x1, y1, z, r, g, b, a); vc(o, x1, y0, z, r, g, b, a);
}
static void tri_vc(std::vector<float> &o)
{
    vc(o, -0.8f, -0.8f, 0.5f, 1, 0, 0, 1); vc(o, 0.0f, 0.8f, 0.5f, 0, 1, 0, 1); vc(o, 0.8f, -0.8f, 0.5f, 0, 0, 1, 1);
}

typedef std::function<int(Dev &, Img &)> SceneFn;
struct Scene { const char *name; int tol; bool cpu_only; SceneFn fn; };

// ---- scenes ----
static int sc_clear(Dev &v, Img &out)
{
    Target t; if (make_target(v, t, false)) return 1;
    clear(v, t, 0.25f, 0.5f, 0.75f, 1.0f);
    return readback(v, t.tex.Get(), out);
}
static int sc_tri(Dev &v, Img &out)
{
    Target t; if (make_target(v, t, false)) return 1;
    Pipe p; if (make_pipe(v, p, VX_COLOR, g_vc_vs, sizeof g_vc_vs, g_vc_ps, sizeof g_vc_ps, false, false)) return 1;
    std::vector<float> vt; tri_vc(vt);
    ComPtr<ID3D11Buffer> vb = make_buf(v, (UINT)(vt.size() * 4), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0, vt.data()); if (!vb) return 1;
    clear(v, t, 0.1f, 0.1f, 0.2f, 1); bind_common(v, t, p, vb.Get()); v.c->Draw(3, 0);
    return readback(v, t.tex.Get(), out);
}
// constant buffer transform: the vertex shader scales/offsets and tints; the buffer is rewritten with UpdateSubresource between two draws
static int sc_cbuf(Dev &v, Img &out)
{
    Target t; if (make_target(v, t, false)) return 1;
    Pipe p; if (make_pipe(v, p, VX_COLOR, g_cb_vs, sizeof g_cb_vs, g_vc_ps, sizeof g_vc_ps, false, false)) return 1;
    std::vector<float> vt; tri_vc(vt);
    ComPtr<ID3D11Buffer> vb = make_buf(v, (UINT)(vt.size() * 4), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0, vt.data()); if (!vb) return 1;
    float cb0[8] = { 0.5f, 0.5f, -0.25f, 0.25f, 1.0f, 1.0f, 1.0f, 1.0f };
    ComPtr<ID3D11Buffer> cb = make_buf(v, 32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0, cb0); if (!cb) return 1;
    clear(v, t, 0.1f, 0.1f, 0.2f, 1); bind_common(v, t, p, vb.Get());
    ID3D11Buffer *b = cb.Get(); v.c->VSSetConstantBuffers(0, 1, &b); v.c->Draw(3, 0);
    float cb1[8] = { 0.4f, -0.4f, 0.4f, -0.4f, 1.0f, 0.5f, 0.25f, 1.0f };
    v.c->UpdateSubresource(cb.Get(), 0, nullptr, cb1, 0, 0); v.c->Draw(3, 0);
    return readback(v, t.tex.Get(), out);
}
static void quad_uv(std::vector<float> &o, float x0, float y0, float x1, float y1)
{
    auto u = [&](float x, float y, float s, float t) { float a[5] = { x, y, 0.5f, s, t }; o.insert(o.end(), a, a + 5); };
    u(x0, y1, 0, 0); u(x0, y0, 0, 1); u(x1, y0, 1, 1); u(x0, y1, 0, 0); u(x1, y0, 1, 1); u(x1, y1, 1, 0);
}
static int textured(Dev &v, Img &out, int n, D3D11_FILTER filter)
{
    Target t; if (make_target(v, t, false)) return 1;
    Pipe p; if (make_pipe(v, p, VX_UV, g_tx_vs, sizeof g_tx_vs, g_tx_ps, sizeof g_tx_ps, false, false)) return 1;
    std::vector<uint32_t> img(n * n);
    for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) {
        uint8_t r = (uint8_t)(40 + 190 * x / (n - 1)), g = (uint8_t)(40 + 190 * y / (n - 1)), b = ((x + y) & 1) ? 220 : 30;
        img[y * n + x] = 0xff000000u | (uint32_t)b << 16 | (uint32_t)g << 8 | r;
    }
    D3D11_SUBRESOURCE_DATA sd = { img.data(), (UINT)(n * 4), 0 };
    ComPtr<ID3D11Texture2D> tx = make_tex(v, n, n, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, &sd); if (!tx) return 1;
    ComPtr<ID3D11ShaderResourceView> srv; HR("CreateShaderResourceView", v.d->CreateShaderResourceView(tx.Get(), nullptr, &srv));
    D3D11_SAMPLER_DESC sm = {}; sm.Filter = filter; sm.AddressU = sm.AddressV = sm.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sm.MaxLOD = D3D11_FLOAT32_MAX; sm.ComparisonFunc = D3D11_COMPARISON_NEVER; sm.MaxAnisotropy = 1;
    HR("CreateSamplerState", v.d->CreateSamplerState(&sm, &p.ss));
    std::vector<float> vt; quad_uv(vt, -0.75f, -0.75f, 0.75f, 0.75f);
    ComPtr<ID3D11Buffer> vb = make_buf(v, (UINT)(vt.size() * 4), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0, vt.data()); if (!vb) return 1;
    clear(v, t, 0, 0, 0, 1); bind_common(v, t, p, vb.Get());
    ID3D11ShaderResourceView *sv = srv.Get(); v.c->PSSetShaderResources(0, 1, &sv); ID3D11SamplerState *ss = p.ss.Get(); v.c->PSSetSamplers(0, 1, &ss);
    v.c->Draw(6, 0);
    return readback(v, t.tex.Get(), out);
}
static int sc_texquad(Dev &v, Img &out) { return textured(v, out, 4, D3D11_FILTER_MIN_MAG_MIP_POINT); }
static int sc_texquad_lin(Dev &v, Img &out) { return textured(v, out, 2, D3D11_FILTER_MIN_MAG_MIP_LINEAR); }
static int sc_blend(Dev &v, Img &out)
{
    Target t; if (make_target(v, t, false)) return 1;
    Pipe p; if (make_pipe(v, p, VX_COLOR, g_vc_vs, sizeof g_vc_vs, g_vc_ps, sizeof g_vc_ps, true, false)) return 1;
    std::vector<float> vt; quad_vc(vt, -0.75f, -0.5f, 0.25f, 0.75f, 0.5f, 1, 0, 0, 0.5f); quad_vc(vt, -0.25f, -0.75f, 0.75f, 0.5f, 0.5f, 0, 0, 1, 0.25f);
    ComPtr<ID3D11Buffer> vb = make_buf(v, (UINT)(vt.size() * 4), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0, vt.data()); if (!vb) return 1;
    clear(v, t, 0.2f, 0.6f, 0.2f, 1); bind_common(v, t, p, vb.Get()); v.c->Draw(12, 0);
    return readback(v, t.tex.Get(), out);
}
// depth test LESS: the near red quad is drawn first, the far green quad second (hidden where they overlap), the nearest blue one last on top
static int sc_depth(Dev &v, Img &out)
{
    Target t; if (make_target(v, t, true)) return 1;
    Pipe p; if (make_pipe(v, p, VX_COLOR, g_vc_vs, sizeof g_vc_vs, g_vc_ps, sizeof g_vc_ps, false, true)) return 1;
    std::vector<float> vt; quad_vc(vt, -0.75f, -0.5f, 0.25f, 0.75f, 0.3f, 1, 0, 0, 1); quad_vc(vt, -0.25f, -0.75f, 0.75f, 0.5f, 0.7f, 0, 1, 0, 1); quad_vc(vt, 0.0f, 0.0f, 0.5f, 0.25f, 0.1f, 0, 0, 1, 1);
    ComPtr<ID3D11Buffer> vb = make_buf(v, (UINT)(vt.size() * 4), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0, vt.data()); if (!vb) return 1;
    clear(v, t, 0.1f, 0.1f, 0.1f, 1); bind_common(v, t, p, vb.Get()); v.c->Draw(18, 0);
    return readback(v, t.tex.Get(), out);
}
// compute: 4 groups of 64 write a structured buffer (uint4 x 256); exact CPU check
static int sc_cs(Dev &v, Img &out)
{
    const UINT N = 256;
    ComPtr<ID3D11ComputeShader> cs; HR("CreateComputeShader", v.d->CreateComputeShader(g_sb_cs, sizeof g_sb_cs, nullptr, &cs));
    ComPtr<ID3D11Buffer> buf = make_buf(v, N * 16, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16, nullptr); if (!buf) return 1;
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {}; ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = N;
    ComPtr<ID3D11UnorderedAccessView> uav; HR("CreateUnorderedAccessView", v.d->CreateUnorderedAccessView(buf.Get(), &ud, &uav));
    v.c->CSSetShader(cs.Get(), nullptr, 0); ID3D11UnorderedAccessView *u = uav.Get(); v.c->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
    v.c->Dispatch(N / 64, 1, 1);
    ComPtr<ID3D11Buffer> st = make_buf(v, N * 16, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0, nullptr); if (!st) return 1;
    v.c->CopyResource(st.Get(), buf.Get());
    D3D11_MAPPED_SUBRESOURCE m; HR("Map(READ)", v.c->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m));
    const uint32_t *p = (const uint32_t *)m.pData; int bad = 0;
    for (UINT i = 0; i < N; i++) {
        UINT gi = i & 63; uint32_t e[4] = { i, i * 3 + 1, (63 - gi) * 3 + 1, 0xC0DE0000u | gi };
        if (memcmp(&p[i * 4], e, 16)) { if (bad < 3) printf("  element %u: got %08x %08x %08x %08x want %08x %08x %08x %08x\n", i, p[i*4], p[i*4+1], p[i*4+2], p[i*4+3], e[0], e[1], e[2], e[3]); bad++; }
    }
    v.c->Unmap(st.Get(), 0);
    if (bad) printf("  %d of %u elements wrong\n", bad, N);
    return bad ? 1 : 0;
}
// UpdateSubresource (full + box) -> CopyResource -> readback; exact CPU check on top of the reference
static void gradient(std::vector<uint32_t> &g)
{
    g.resize(W * H);
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) g[y * W + x] = 0xff000000u | (uint32_t)((x * 7 + y) & 255) << 16 | (uint32_t)(y * 4 & 255) << 8 | (uint32_t)(x * 4 & 255);
}
static int check_exact(const Img &got, const std::vector<uint32_t> &want)
{
    int bad = 0; for (int i = 0; i < W * H; i++) if (memcmp(&got.px[i * 4], &want[i], 4)) { if (!bad) printf("  first exact mismatch px %d: got %08x want %08x\n", i, *(const uint32_t *)&got.px[i * 4], want[i]); bad++; }
    return bad;
}
static int sc_copy_roundtrip(Dev &v, Img &out)
{
    std::vector<uint32_t> g; gradient(g);
    ComPtr<ID3D11Texture2D> a = make_tex(v, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0);
    ComPtr<ID3D11Texture2D> b = make_tex(v, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0); if (!a || !b) return 1;
    v.c->UpdateSubresource(a.Get(), 0, nullptr, g.data(), W * 4, 0);
    std::vector<uint32_t> box(16 * 16, 0xff00ff80u); D3D11_BOX bx = { 24, 24, 0, 40, 40, 1 };
    v.c->UpdateSubresource(a.Get(), 0, &bx, box.data(), 16 * 4, 0);
    for (int y = 24; y < 40; y++) for (int x = 24; x < 40; x++) g[y * W + x] = 0xff00ff80u;
    v.c->CopyResource(b.Get(), a.Get());
    if (readback(v, b.Get(), out)) return 1;
    int bad = check_exact(out, g); if (bad) printf("  %d pixels wrong\n", bad);
    return bad ? 1 : 0;
}
// a STAGING texture written through Map(WRITE) -> CopyResource to DEFAULT -> readback through a second STAGING texture (Map READ); a dynamic vertex buffer then draws via WRITE_DISCARD
static int sc_staging_map(Dev &v, Img &out)
{
    std::vector<uint32_t> g; gradient(g);
    ComPtr<ID3D11Texture2D> sw = make_tex(v, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_WRITE);
    ComPtr<ID3D11Texture2D> dst = make_tex(v, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, 0, 0); if (!sw || !dst) return 1;
    D3D11_MAPPED_SUBRESOURCE m; HR("Map(WRITE)", v.c->Map(sw.Get(), 0, D3D11_MAP_WRITE, 0, &m));
    for (int y = 0; y < H; y++) memcpy((uint8_t *)m.pData + (size_t)y * m.RowPitch, &g[y * W], W * 4);
    v.c->Unmap(sw.Get(), 0);
    v.c->CopyResource(dst.Get(), sw.Get());
    if (readback(v, dst.Get(), out)) return 1;
    int bad = check_exact(out, g); if (bad) printf("  %d pixels wrong\n", bad);
    return bad ? 1 : 0;
}
static int sc_map_dynamic(Dev &v, Img &out)
{
    Target t; if (make_target(v, t, false)) return 1;
    Pipe p; if (make_pipe(v, p, VX_COLOR, g_cb_vs, sizeof g_cb_vs, g_vc_ps, sizeof g_vc_ps, false, false)) return 1;
    ComPtr<ID3D11Buffer> vb = make_buf(v, 3 * 28, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0, nullptr);
    ComPtr<ID3D11Buffer> cb = make_buf(v, 32, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0, nullptr); if (!vb || !cb) return 1;
    clear(v, t, 0.1f, 0.1f, 0.2f, 1); bind_common(v, t, p, vb.Get());
    ID3D11Buffer *b = cb.Get(); v.c->VSSetConstantBuffers(0, 1, &b);
    for (int pass = 0; pass < 2; pass++) {
        std::vector<float> vt; tri_vc(vt);
        D3D11_MAPPED_SUBRESOURCE m; HR("Map(vb)", v.c->Map(vb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)); memcpy(m.pData, vt.data(), 3 * 28); v.c->Unmap(vb.Get(), 0);
        float c[8] = { 0.45f, 0.45f, pass ? 0.5f : -0.5f, pass ? -0.5f : 0.5f, 1, pass ? 0.4f : 1.0f, 1, 1 };
        HR("Map(cb)", v.c->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)); memcpy(m.pData, c, 32); v.c->Unmap(cb.Get(), 0);
        v.c->Draw(3, 0);
    }
    return readback(v, t.tex.Get(), out);
}

// DWM compose (win/apps/d3d12tri dwm_compose_premul): an offscreen RGBA8 render target is cleared and drawn with the vertex-colour triangle (pass A), then sampled in place (SRV, point sampler) by a textured
// quad blended premultiplied (ONE / INV_SRC_ALPHA) into a BGRA8 target (pass B); the picture is converted to RGBA8
// Tolerance 5 (147, evidence from the 146 hardware run, 114 px, all with delta exactly 5, hard 0): the point-sampled quad covers 48 of 64 pixels, so the texel coordinate of output row y is
// (y - 7.5) * 4/3, an EXACT integer for every row y = 0 mod 3 (rows 27..45: 26.0, 28.0, ...).  At such a tie the texel is floor(26.0) = 26 in exact arithmetic (pixel centre y_ndc = 0.140625, v = 0.40625,
// both binary-exact); WARP's interpolation lands a hair below and takes texel 25.  Pass A's gradient steps 5 per texel in green (ours = ref's texel 26 value 155, WARP's = texel 25 value 160), so a
// tie costs exactly one gradient step.  Ours is the exact answer, the difference is WARP's; no other pixel differs (columns tie at x = 0 mod 3 too, and agree).
static int sc_compose(Dev &v, Img &out)
{
    Target a; if (make_target(v, a, false)) return 1;
    Pipe pa; if (make_pipe(v, pa, VX_COLOR, g_vc_vs, sizeof g_vc_vs, g_vc_ps, sizeof g_vc_ps, false, false)) return 1;
    std::vector<float> va; tri_vc(va);
    ComPtr<ID3D11Buffer> vba = make_buf(v, (UINT)(va.size() * 4), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0, va.data()); if (!vba) return 1;
    clear(v, a, 0.1f, 0.1f, 0.1f, 0.9f); bind_common(v, a, pa, vba.Get()); v.c->Draw(3, 0);
    Target t;
    t.tex = make_tex(v, W, H, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0); if (!t.tex) return 1;
    HR("CreateRenderTargetView", v.d->CreateRenderTargetView(t.tex.Get(), nullptr, &t.rtv));
    Pipe pb; if (make_pipe(v, pb, VX_UV, g_tx_vs, sizeof g_tx_vs, g_tx_ps, sizeof g_tx_ps, false, false)) return 1;
    {
        D3D11_BLEND_DESC bd = {}; auto &r = bd.RenderTarget[0]; r.RenderTargetWriteMask = 15; r.BlendEnable = TRUE;
        r.SrcBlend = D3D11_BLEND_ONE; r.DestBlend = D3D11_BLEND_INV_SRC_ALPHA; r.BlendOp = D3D11_BLEND_OP_ADD; r.SrcBlendAlpha = D3D11_BLEND_ONE; r.DestBlendAlpha = D3D11_BLEND_ZERO; r.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        pb.bs.Reset(); HR("CreateBlendState", v.d->CreateBlendState(&bd, &pb.bs));
    }
    ComPtr<ID3D11ShaderResourceView> srv; HR("CreateShaderResourceView", v.d->CreateShaderResourceView(a.tex.Get(), nullptr, &srv));
    D3D11_SAMPLER_DESC sm = {}; sm.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT; sm.AddressU = sm.AddressV = sm.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sm.MaxLOD = D3D11_FLOAT32_MAX; sm.ComparisonFunc = D3D11_COMPARISON_NEVER; sm.MaxAnisotropy = 1;
    HR("CreateSamplerState", v.d->CreateSamplerState(&sm, &pb.ss));
    std::vector<float> vt; quad_uv(vt, -0.75f, -0.75f, 0.75f, 0.75f);
    ComPtr<ID3D11Buffer> vb = make_buf(v, (UINT)(vt.size() * 4), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0, vt.data()); if (!vb) return 1;
    clear(v, t, 0.2f, 0.4f, 0.6f, 1.0f); bind_common(v, t, pb, vb.Get());
    ID3D11ShaderResourceView *sv = srv.Get(); v.c->PSSetShaderResources(0, 1, &sv); ID3D11SamplerState *ss = pb.ss.Get(); v.c->PSSetSamplers(0, 1, &ss);
    v.c->Draw(6, 0);
    if (readback(v, t.tex.Get(), out)) return 1;
    for (size_t i = 0; i < out.px.size(); i += 4) std::swap(out.px[i], out.px[i + 2]);      // BGRA -> RGBA
    return 0;
}

static std::vector<Scene> g_scenes = {
    { "clear", 1, false, sc_clear }, { "tri_vc", 3, false, sc_tri }, { "cbuf", 3, false, sc_cbuf }, { "texquad", 2, false, sc_texquad }, { "texquad_lin", 4, false, sc_texquad_lin },
    { "blend", 3, false, sc_blend }, { "depth", 3, false, sc_depth }, { "cs_sbuf", 0, true, sc_cs }, { "copy_roundtrip", 0, false, sc_copy_roundtrip },
    { "staging_map", 0, false, sc_staging_map }, { "map_dynamic", 3, false, sc_map_dynamic }, { "dwm_compose", 5, false, sc_compose },
};


// ---- CHAIN stage 0b (RE-ANSWER-PERFPIPE.md): --gpustamps [FILE]: the GPU's own KSM completion stamps (24 MHz) of this process's render jobs, read through the driver-private escape 'AGXJ' (D3DKMTEscape;
// KMD registry JobStamps 1, a ring of the newest 256 jobs; the layout is core/agx_kicklat.h struct agx_jobstamp, as gpubench's --gpustamps reads it). The gdi32 entry points are bound at run time (no WDK link). ----
static bool g_stamps = false; static std::string g_stampfile; static LUID g_luid = {};
struct JobStamp { uint64_t seq, ta_start, ta_end, d3_start, d3_end; uint32_t found, which; };
static_assert(sizeof(JobStamp) == 48, "agx_jobstamp layout");
struct KmtOpen { LUID l; UINT h; };
struct KmtEsc { UINT hAdapter, hDevice, Type, Flags; void *pData; UINT Size, hContext; };
struct KmtClose { UINT h; };
struct KmtDev { uint64_t adapter; UINT flags, hDevice; uint8_t rest[48]; }; // D3DKMT_CREATEDEVICE (x64 / arm64 layout: the adapter handle in a pointer-sized union, hDevice at +12)
struct KmtDestroy { UINT h; };
struct Kmt {
    UINT h = 0, hdev = 0; std::string why;
    LONG (WINAPI *CreateDev)(KmtDev *) = nullptr; LONG (WINAPI *DestroyDev)(KmtDestroy *) = nullptr;
    LONG (WINAPI *Open)(KmtOpen *) = nullptr; LONG (WINAPI *Esc)(KmtEsc *) = nullptr; LONG (WINAPI *Close)(KmtClose *) = nullptr;
    bool open() {
        HMODULE g = LoadLibraryA("gdi32.dll"); if (!g) { why = "no gdi32"; return false; }
        Open = (decltype(Open))GetProcAddress(g, "D3DKMTOpenAdapterFromLuid"); Esc = (decltype(Esc))GetProcAddress(g, "D3DKMTEscape"); Close = (decltype(Close))GetProcAddress(g, "D3DKMTCloseAdapter");
        if (!Open || !Esc || !Close) { why = "no D3DKMT entry points"; return false; }
        KmtOpen o = {}; o.l = g_luid; LONG st = Open(&o); if (st) { char b[64]; snprintf(b, sizeof b, "D3DKMTOpenAdapterFromLuid 0x%08lx", (unsigned long)st); why = b; return false; }
        h = o.h;
        // SECFIX1 F9: the KMD serves only the stamps of the caller's own process, found through the device handle of the escape: a D3DKMT device of this process
        CreateDev = (decltype(CreateDev))GetProcAddress(g, "D3DKMTCreateDevice"); DestroyDev = (decltype(DestroyDev))GetProcAddress(g, "D3DKMTDestroyDevice");
        if (CreateDev) { KmtDev d = {}; d.adapter = h; st = CreateDev(&d); if (st == 0) hdev = d.hDevice; }
        return true;
    }
    ~Kmt() { if (hdev && DestroyDev) { KmtDestroy d = { hdev }; DestroyDev(&d); } if (h && Close) { KmtClose c = { h }; Close(&c); } }
    bool read(uint64_t from, std::vector<JobStamp> &out, uint64_t *total) {
        std::vector<uint32_t> w((32 + 256 * sizeof(JobStamp)) / 4, 0); out.clear();
        w[0] = 0x4A584741u; w[4] = (uint32_t)from; w[5] = (uint32_t)(from >> 32);
        KmtEsc e = {}; e.hAdapter = h; e.hDevice = hdev; e.Type = 0; e.pData = w.data(); e.Size = (UINT)(w.size() * 4);
        LONG st = Esc(&e); if (st) { char b[64]; snprintf(b, sizeof b, "D3DKMTEscape 0x%08lx", (unsigned long)st); why = b; return false; }
        if (w[3] != 1 || w[2] != sizeof(JobStamp)) { why = w[3] != 1 ? "JobStamps is off in the KMD" : "record size differs"; return false; }
        *total = (uint64_t)w[4] | (uint64_t)w[5] << 32;
        const JobStamp *r = (const JobStamp *)((const uint8_t *)w.data() + 32);
        for (uint32_t i = 0; i < w[1] && i < 256; i++) out.push_back(r[i]);
        return true;
    }
};
static double medd(std::vector<double> v) { if (v.empty()) return -1; std::sort(v.begin(), v.end()); return v[v.size() / 2]; }
// per job: TA = ta_end - ta_start, ta->3d = d3_start - ta_end, 3D = d3_end - d3_start; between jobs: next ta_start - d3_end (us). Frame boundaries show as the large gaps (the host's Flush + wait + the next frame's CPU work).
static void report_stamps(Kmt &k, uint64_t from, int passes)
{
    std::vector<JobStamp> js; uint64_t total = 0;
    if (!k.read(from, js, &total)) { printf("GPUSTAMPS not available (%s)\n", k.why.c_str()); return; }
    std::vector<double> ta, t2d, d3, gap, gapin, job;
    FILE *fp = g_stampfile.empty() ? nullptr : fopen(g_stampfile.c_str(), "w");
    if (fp) fprintf(fp, "seq found ta_start_us ta_us ta_to_3d_us d3_us gap_to_next_ta_start_us\n");
    const JobStamp *prev = nullptr; uint64_t t0 = js.empty() ? 0 : js[0].ta_start;
    for (size_t i = 0; i < js.size(); i++) {
        const JobStamp &j = js[i];
        double a = (double)(j.ta_end - j.ta_start) / 24.0, b = (double)(j.d3_start - j.ta_end) / 24.0, c = (double)(j.d3_end - j.d3_start) / 24.0, g = -1;
        bool ok = (j.found & 3) == 3 && j.ta_end >= j.ta_start && j.d3_start >= j.ta_end && j.d3_end >= j.d3_start;
        if (ok && prev && prev->seq + 1 == j.seq && ((prev->found & 3) == 3) && j.ta_start >= prev->d3_end) g = (double)(j.ta_start - prev->d3_end) / 24.0;
        if (ok) { ta.push_back(a); t2d.push_back(b); d3.push_back(c); job.push_back((double)(j.d3_end - j.ta_start) / 24.0); if (g >= 0) gap.push_back(g); }
        if (fp) fprintf(fp, "%llu %u %.1f %.1f %.1f %.1f %.1f\n", (unsigned long long)j.seq, j.found, (double)(j.ta_start - t0) / 24.0, a, b, c, g);
        prev = &j;
    }
    if (fp) fclose(fp);
    // the in-frame gaps: the 12 passes of a frame are kicked in one Flush; gaps above 3 x the median gap start a new frame (reported separately)
    double mg = medd(gap); for (double g : gap) if (g <= 3 * mg + 50) gapin.push_back(g);
    printf("GPUSTAMPS {\"jobs_total\":%llu,\"jobs_read\":%d,\"valid\":%d,\"passes\":%d,\"ta_us_med\":%.1f,\"ta_to_3d_us_med\":%.1f,\"d3_us_med\":%.1f,\"job_us_med\":%.1f,\"gap_us_med\":%.1f,\"gap_in_frame_us_med\":%.1f,\"gap_max_us\":%.1f}\n",
           (unsigned long long)total, (int)js.size(), (int)ta.size(), passes, medd(ta), medd(t2d), medd(d3), medd(job), mg, medd(gapin), gap.empty() ? -1.0 : *std::max_element(gap.begin(), gap.end()));
}

// ---- PERFCPU.md: --bench <scene> [--frames N]: per-frame CPU / wall of D3D11 immediate-context work, one Flush + event-query wait per frame (Metal does commit + waitUntilCompleted) ----
static double qpc_ms(LONGLONG d) { static LARGE_INTEGER f; if (!f.QuadPart) QueryPerformanceFrequency(&f); return 1000.0 * (double)d / (double)f.QuadPart; }
static LONGLONG qpc_now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static double med(std::vector<double> &a) { if (a.empty()) return 0; std::sort(a.begin(), a.end()); return a[a.size() / 2]; }
static double p95(std::vector<double> &a) { if (a.empty()) return 0; std::sort(a.begin(), a.end()); return a[(a.size() * 95) / 100]; }
static int run_bench(Dev &v, const std::string &name, int frames)
{
    UINT bw = 1280, bh = 720; int ndraw = 1, fill = 0, percb = 0;
    if (name == "tri") {} else if (name == "tri_4k") { bw = 3840; bh = 2160; }
    else if (name == "many") { ndraw = 10000; percb = 1; } else if (name == "many_nocb") { ndraw = 10000; }
    else if (name == "fill") { bw = 1920; bh = 1080; ndraw = 16; fill = 1; } else { printf("bench: unknown scene %s (tri tri_4k many many_nocb fill)\n", name.c_str()); return 2; }
    ComPtr<ID3D11Texture2D> rt = make_tex(v, bw, bh, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0); if (!rt) return 1;
    ComPtr<ID3D11RenderTargetView> rtv; HR("CreateRenderTargetView", v.d->CreateRenderTargetView(rt.Get(), nullptr, &rtv));
    Pipe p; if (make_pipe(v, p, VX_COLOR, percb ? g_cb_vs : g_vc_vs, percb ? sizeof g_cb_vs : sizeof g_vc_vs, g_vc_ps, sizeof g_vc_ps, fill != 0, false)) return 1;
    std::vector<float> vt; tri_vc(vt);
    ComPtr<ID3D11Buffer> vb = make_buf(v, (UINT)(vt.size() * 4), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0, vt.data()); if (!vb) return 1;
    float cb0[8] = { 0.01f, 0.01f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f };
    ComPtr<ID3D11Buffer> cb = make_buf(v, 32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0, cb0);
    D3D11_QUERY_DESC qd = {}; qd.Query = D3D11_QUERY_EVENT; ComPtr<ID3D11Query> q; HR("CreateQuery", v.d->CreateQuery(&qd, &q));
    std::vector<double> cpu, wall;
    for (int f = 0; f < frames + 5; f++) {
        LONGLONG t0 = qpc_now();
        const float cc[4] = { 0.1f, 0.1f, 0.2f, 1 }; v.c->ClearRenderTargetView(rtv.Get(), cc);
        D3D11_VIEWPORT vp = { 0, 0, (float)bw, (float)bh, 0, 1 }; v.c->RSSetViewports(1, &vp); v.c->RSSetState(p.rs.Get());
        ID3D11RenderTargetView *r = rtv.Get(); v.c->OMSetRenderTargets(1, &r, nullptr);
        const float bf[4] = { 0, 0, 0, 0 }; v.c->OMSetBlendState(p.bs.Get(), bf, 0xffffffff); v.c->OMSetDepthStencilState(p.ds.Get(), 0);
        v.c->IASetInputLayout(p.il.Get()); v.c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11Buffer *b = vb.Get(); UINT off = 0; v.c->IASetVertexBuffers(0, 1, &b, &p.stride, &off);
        v.c->VSSetShader(p.vs.Get(), nullptr, 0); v.c->PSSetShader(p.ps.Get(), nullptr, 0);
        if (percb) { ID3D11Buffer *c = cb.Get(); v.c->VSSetConstantBuffers(0, 1, &c); }
        for (int d = 0; d < ndraw; d++) {
            if (percb) { cb0[2] = (float)(d % 100) * 0.001f; v.c->UpdateSubresource(cb.Get(), 0, nullptr, cb0, 0, 0); }
            v.c->Draw(3, 0);
        }
        v.c->Flush();
        LONGLONG t1 = qpc_now();
        v.c->End(q.Get());
        BOOL done = FALSE; while (v.c->GetData(q.Get(), &done, sizeof done, 0) != S_OK || !done) { }
        LONGLONG t2 = qpc_now();
        if (f >= 5) { cpu.push_back(qpc_ms(t1 - t0)); wall.push_back(qpc_ms(t2 - t0)); }
    }
    printf("{\"name\":\"d11_%s\",\"api\":\"d3d11\",\"frames\":%d,\"w\":%u,\"h\":%u,\"draws\":%d,\"cpu_ms_median\":%.4f,\"cpu_ms_p95\":%.4f,\"wall_ms_median\":%.4f,\"wall_ms_p95\":%.4f}\n", name.c_str(), frames, bw, bh, ndraw, med(cpu), p95(cpu), med(wall), p95(wall));
    return 0;
}


// ---- PERFPIPE.md: --bench multi | multi_4k: 12 passes a frame, a dependent chain over two targets (pass p samples the target pass p-1 wrote and renders into the other one), one Flush + event wait a frame; prints a hash of the last target ----
// ---- CHAIN stage 1 T3f: --fault-frame F --fault-vb0 HEX --fault-cmd BATFILE: before frame F (the GPU is idle: the previous frame's event query completed) AGXUMD_SECPROBE_VB0=HEX is set in this process
// (the generator reads it per call, SECS6) and the command is run and waited for (the KMD test knob `agxlog -k ChainReplayFault=K`, which makes the next blob pass K of a chain). The first pass of frame F then reads an
// unmapped vertex buffer. Without --fault-frame nothing here runs. ----
static std::string g_hold_file; static int g_hold_max = 0;
static std::string g_go_file, g_ready_file; static int g_go_max = 60;   // CHAIN2-HW: --ready-file F --go-file G: after the device (= the GPU context) exists, F is written and the run waits for G (the bystanders that made this context a NEW instance with chain slots are released meanwhile)
static int g_fault_frame = -1; static std::string g_fault_vb0, g_fault_cmd;
static void arm_fault()
{
    SetEnvironmentVariableA("AGXUMD_SECPROBE_VB0", g_fault_vb0.c_str());
    if (!g_fault_cmd.empty()) {
        STARTUPINFOA si = {}; si.cb = sizeof si; PROCESS_INFORMATION pi = {}; std::string cl = "cmd.exe /c " + g_fault_cmd;
        if (CreateProcessA(nullptr, &cl[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) { WaitForSingleObject(pi.hProcess, 20000); CloseHandle(pi.hProcess); CloseHandle(pi.hThread); }
        else printf("FAULTARM: cannot run \"%s\" (%lu)\n", g_fault_cmd.c_str(), GetLastError());
    }
    printf("FAULTARM: frame armed, VB0 %s\n", g_fault_vb0.c_str()); fflush(stdout);
}

static int run_multi(Dev &v, const std::string &name, int frames)
{
    UINT bw = 1280, bh = 720; const int NP = 12;
    if (name == "multi_4k") { bw = 3456; bh = 2234; }
    ComPtr<ID3D11Texture2D> tex[2]; ComPtr<ID3D11RenderTargetView> rtv[2]; ComPtr<ID3D11ShaderResourceView> srv[2];
    for (int i = 0; i < 2; i++) {
        tex[i] = make_tex(v, bw, bh, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0); if (!tex[i]) return 1;
        HR("CreateRenderTargetView", v.d->CreateRenderTargetView(tex[i].Get(), nullptr, &rtv[i]));
        HR("CreateShaderResourceView", v.d->CreateShaderResourceView(tex[i].Get(), nullptr, &srv[i]));
    }
    Pipe pc; if (make_pipe(v, pc, VX_COLOR, g_vc_vs, sizeof g_vc_vs, g_vc_ps, sizeof g_vc_ps, false, false)) return 1;
    Pipe pt; if (make_pipe(v, pt, VX_UV, g_tx_vs, sizeof g_tx_vs, g_tx_ps, sizeof g_tx_ps, false, false)) return 1;
    D3D11_SAMPLER_DESC sm = {}; sm.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT; sm.AddressU = sm.AddressV = sm.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sm.MaxLOD = D3D11_FLOAT32_MAX; sm.ComparisonFunc = D3D11_COMPARISON_NEVER; sm.MaxAnisotropy = 1;
    HR("CreateSamplerState", v.d->CreateSamplerState(&sm, &pt.ss));
    std::vector<float> vc, vu; tri_vc(vc); quad_uv(vu, -0.9f, -0.9f, 0.9f, 0.9f);
    ComPtr<ID3D11Buffer> vbc = make_buf(v, (UINT)(vc.size() * 4), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0, vc.data()); if (!vbc) return 1;
    ComPtr<ID3D11Buffer> vbu = make_buf(v, (UINT)(vu.size() * 4), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0, vu.data()); if (!vbu) return 1;
    D3D11_QUERY_DESC qd = {}; qd.Query = D3D11_QUERY_EVENT; ComPtr<ID3D11Query> q; HR("CreateQuery", v.d->CreateQuery(&qd, &q));
    std::vector<double> cpu, wall;
    D3D11_VIEWPORT vp = { 0, 0, (float)bw, (float)bh, 0, 1 }; const float bf[4] = { 0, 0, 0, 0 };
    Kmt km; uint64_t st0 = 0; std::vector<JobStamp> sj; bool stamps = g_stamps && km.open() && km.read(~0ull, sj, &st0);
    if (g_stamps && !stamps) printf("GPUSTAMPS not available (%s)\n", km.why.c_str());
    for (int f = 0; f < frames + 5; f++) {
        if (f == g_fault_frame) arm_fault();
        LONGLONG t0 = qpc_now();
        v.c->RSSetViewports(1, &vp); v.c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        for (int k = 0; k < NP; k++) {
            const int dst = k & 1, src = (k + 1) & 1;
            const float cc[4] = { 0.05f * (float)(k % 7), 0.1f, 0.02f * (float)k, 1 };
            ID3D11ShaderResourceView *nsv = nullptr; v.c->PSSetShaderResources(0, 1, &nsv);
            ID3D11RenderTargetView *r = rtv[dst].Get(); v.c->OMSetRenderTargets(1, &r, nullptr);
            v.c->ClearRenderTargetView(r, cc);
            Pipe &p = k == 0 ? pc : pt; ID3D11Buffer *b = (k == 0 ? vbc : vbu).Get(); UINT off = 0;
            v.c->RSSetState(p.rs.Get()); v.c->OMSetBlendState(p.bs.Get(), bf, 0xffffffff); v.c->OMSetDepthStencilState(p.ds.Get(), 0);
            v.c->IASetInputLayout(p.il.Get()); v.c->IASetVertexBuffers(0, 1, &b, &p.stride, &off);
            v.c->VSSetShader(p.vs.Get(), nullptr, 0); v.c->PSSetShader(p.ps.Get(), nullptr, 0);
            if (k) { ID3D11ShaderResourceView *sv = srv[src].Get(); v.c->PSSetShaderResources(0, 1, &sv); ID3D11SamplerState *ss = pt.ss.Get(); v.c->PSSetSamplers(0, 1, &ss); }
            v.c->Draw(k == 0 ? 3 : 6, 0);
        }
        v.c->Flush();
        LONGLONG t1 = qpc_now();
        v.c->End(q.Get());
        BOOL done = FALSE; while (v.c->GetData(q.Get(), &done, sizeof done, 0) != S_OK || !done) { }
        LONGLONG t2 = qpc_now();
        if (f >= 5) { cpu.push_back(qpc_ms(t1 - t0)); wall.push_back(qpc_ms(t2 - t0)); }
    }
    if (stamps) report_stamps(km, st0, NP);
    Img im; if (readback(v, tex[(NP - 1) & 1].Get(), im)) return 1;
    uint64_t h = 1469598103934665603ull; for (size_t i = 0; i < im.px.size(); i++) h = (h ^ (uint64_t)im.px[i]) * 1099511628211ull;
    printf("{\"name\":\"d11_%s\",\"api\":\"d3d11\",\"frames\":%d,\"w\":%u,\"h\":%u,\"passes\":%d,\"hash\":\"%016llx\",\"cpu_ms_median\":%.4f,\"cpu_ms_p95\":%.4f,\"wall_ms_median\":%.4f,\"wall_ms_p95\":%.4f}\n", name.c_str(), frames, bw, bh, NP, (unsigned long long)h, med(cpu), p95(cpu), med(wall), p95(wall));
    return 0;
}

static bool ci_contains(const wchar_t *h, const wchar_t *n) { std::wstring a = h, b = n; for (auto &c : a) c = towlower(c); for (auto &c : b) c = towlower(c); return a.find(b) != std::wstring::npos; }

int main(int argc, char **argv)
{
    std::string adapter_arg = "warp", dump, ref, outdir = ".";
    std::vector<std::string> want; std::string bench; int bframes = 300;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--adapter" && i + 1 < argc) adapter_arg = argv[++i];
        else if (a == "--dump" && i + 1 < argc) dump = argv[++i];
        else if (a == "--ref" && i + 1 < argc) ref = argv[++i];
        else if (a == "--outdir" && i + 1 < argc) outdir = argv[++i];
        else if (a == "--bench" && i + 1 < argc) bench = argv[++i];
        else if (a == "--frames" && i + 1 < argc) bframes = atoi(argv[++i]);
        else if (a == "--hold-file" && i + 1 < argc) g_hold_file = argv[++i];
        else if (a == "--hold-max" && i + 1 < argc) g_hold_max = atoi(argv[++i]);
        else if (a == "--go-file" && i + 1 < argc) g_go_file = argv[++i];
        else if (a == "--ready-file" && i + 1 < argc) g_ready_file = argv[++i];
        else if (a == "--go-max" && i + 1 < argc) g_go_max = atoi(argv[++i]);
        else if (a == "--fault-frame" && i + 1 < argc) g_fault_frame = atoi(argv[++i]);
        else if (a == "--fault-vb0" && i + 1 < argc) g_fault_vb0 = argv[++i];
        else if (a == "--fault-cmd" && i + 1 < argc) g_fault_cmd = argv[++i];
        else if (a == "--gpustamps") { g_stamps = true; if (i + 1 < argc && argv[i + 1][0] != '-') g_stampfile = argv[++i]; }
        else if (a == "--list-scenes") { for (auto &s : g_scenes) printf("%s\n", s.name); return 0; }
        else if (a[0] != '-') want.push_back(a);
        else { printf("usage: d3d11scenes --adapter warp|ours|N [--dump DIR | --ref DIR] [--outdir DIR] [--list-scenes] [scene ...]\n"); return 2; }
    }
    if (dump.empty() && ref.empty() && bench.empty() && g_hold_file.empty()) { printf("need --ref DIR (compare) or --dump DIR (write references)\n"); return 2; }
    ComPtr<IDXGIFactory1> fac; if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&fac))) { printf("FAIL CreateDXGIFactory1\n"); return 2; }
    ComPtr<IDXGIAdapter1> ad;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 d; ad->GetDesc1(&d);
        bool is_warp = d.VendorId == 0x1414 && d.DeviceId == 0x8c;
        bool pick = adapter_arg == "warp" ? is_warp : adapter_arg == "ours" ? (d.VendorId == OURS_VENDOR || ci_contains(d.Description, L"Apple")) : (atoi(adapter_arg.c_str()) == (int)i && isdigit((unsigned char)adapter_arg[0]));
        if (pick) break;
        ad.Reset();
    }
    if (!ad) { printf("FAIL no adapter matched \"%s\"\n", adapter_arg.c_str()); return 2; }
    { DXGI_ADAPTER_DESC1 d; ad->GetDesc1(&d); g_luid = d.AdapterLuid; printf("d3d11scenes: adapter \"%ls\" vendor 0x%x device 0x%x\n", d.Description, d.VendorId, d.DeviceId); }
    Dev v; D3D_FEATURE_LEVEL want_fl = D3D_FEATURE_LEVEL_11_0, got_fl = (D3D_FEATURE_LEVEL)0;
    HRESULT hr = D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &want_fl, 1, D3D11_SDK_VERSION, &v.d, &got_fl, &v.c);
    printf("D3D11CreateDevice: 0x%08x feature level 0x%x\n", (unsigned)hr, (unsigned)got_fl);
    if (FAILED(hr)) { printf("FAIL D3D11CreateDevice\n"); return 2; }
    if (!g_hold_file.empty()) {   // CHAIN1-HW: a bystander that only holds its context (slot 0 of the pool) until the file exists, so that the test process gets a NEW instance (with chain slots) instead of an adopted / parked one
        printf("HOLD: device created, holding until %s exists (max %d s)\n", g_hold_file.c_str(), g_hold_max); fflush(stdout);
        for (int t = 0; t < g_hold_max * 2 && GetFileAttributesA(g_hold_file.c_str()) == INVALID_FILE_ATTRIBUTES; t++) Sleep(500);
        printf("HOLD: released\n"); return 0;
    }
    if (!g_ready_file.empty()) { FILE *rf = fopen(g_ready_file.c_str(), "wb"); if (rf) { fputs("ready\n", rf); fclose(rf); } }
    if (!g_go_file.empty()) {   // CHAIN2-HW: wait for the go file (the device exists: its context keeps its instance)
        printf("GO: device created, waiting for %s (max %d s)\n", g_go_file.c_str(), g_go_max); fflush(stdout);
        for (int t = 0; t < g_go_max * 2 && GetFileAttributesA(g_go_file.c_str()) == INVALID_FILE_ATTRIBUTES; t++) Sleep(500);
    }
    if (bench.rfind("multi", 0) == 0) return run_multi(v, bench, bframes);
    if (!bench.empty()) return run_bench(v, bench, bframes);
    int nfail = 0, nrun = 0, nskip = 0;
    for (auto &s : g_scenes) {
        if (!want.empty()) { bool w = false; for (auto &n : want) if (n == s.name) w = true; if (!w) continue; }
        nrun++;
        Img got; double t0 = (double)GetTickCount64() / 1000.0;
        int rc = s.fn(v, got);
        double secs = (double)GetTickCount64() / 1000.0 - t0;
        if (s.cpu_only) { printf("%s %s: %.3f s\n", rc ? "FAIL" : "PASS", s.name, secs); if (rc) nfail++; continue; }
        if (rc && got.px.empty()) { printf("FAIL %s: could not run\n", s.name); nfail++; continue; }
        save_ppm(outdir + "\\" + s.name + ".ppm", got);
        if (!dump.empty()) { save_rgba(dump + "\\" + s.name + ".rgba", got); printf("%s %s %dx%d: %s (%.3f s)\n", rc ? "FAIL" : "DUMP", s.name, got.w, got.h, rc ? "exact CPU check failed" : "reference written", secs); if (rc) nfail++; continue; }
        Img rf;
        if (!load_rgba(ref + "\\" + s.name + ".rgba", rf) || rf.w != got.w || rf.h != got.h) { printf("SKIP %s: no reference picture in %s\n", s.name, ref.c_str()); nskip++; continue; }
        long hard, edge; int fh[2]; compare(got, rf, s.tol, hard, edge, fh);
        bool ok = hard == 0 && edge * 100 <= (long)got.w * got.h && rc == 0;
        printf("%s %s %dx%d: hard mismatches %ld, edge mismatches %ld (of %d px, tol %d)%s %.3f s\n", ok ? "PASS" : "FAIL", s.name, got.w, got.h, hard, edge, got.w * got.h, s.tol, rc ? " [exact CPU check failed]" : "", secs);
        if (hard) { const uint8_t *g = &got.px[((size_t)fh[1] * got.w + fh[0]) * 4], *r = &rf.px[((size_t)fh[1] * rf.w + fh[0]) * 4]; printf("     first hard mismatch (%d,%d): got %02x%02x%02x%02x want %02x%02x%02x%02x\n", fh[0], fh[1], g[0], g[1], g[2], g[3], r[0], r[1], r[2], r[3]); }
        if (!ok) nfail++;
    }
    printf("SUMMARY %d scene(s) run, %d failed, %d skipped\n", nrun, nfail, nskip);
    return nfail ? 1 : 0;
}
