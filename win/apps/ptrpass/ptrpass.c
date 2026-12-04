// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* ptrpass: the dwm pointer pass.  Does a small Load pass with a 34x41 scissor on a big shared render target survive? (DESKFIX-PLAN item 1, PTRPASS)
 *
 * Usage: copysizes_ptrpass.exe [--phase 8|grid|all] [--every N] [--size WxH] [--buffers 1|3] [--nonshared] [--variant A|B|C|D|E|F|all]
 *                              [--scissor 0|1|2|all] [--align N] [--verbose]
 *   Runs the same frame sequence on the hardware adapter and on a WARP device in one process and compares the WHOLE target after every frame.
 * Model of dwm: NB (3) BGRA8 targets, GPU only, shared (NT handle), filled once with a known pattern (a full-target draw).  A "move" to position P =
 *   NB consecutive frames, frame k on buffer k: erase the old pointer rect (pattern drawn again inside a scissor), draw the pointer quad (premultiplied
 *   alpha, arrow with a soft edge) at P, Flush.  The readback is of that same buffer (staging copy), not of a scanout.
 *   variant D: as A but the erase draw has the blend state ON; E: pointer first, erase second (one pass); F: as A, the pointer pixel shader gets its rect as a flat varying (no constant buffer read in the pixel stage)
 *   variant A: erase + pointer in ONE pass (two draws, RSSetScissorRects between them)   B: erase and pointer as two passes (Flush between)
 *   C: pointer only (no erase; the old pointer stays: tests the pass itself)
 *   scissor 2: ONE scissor = union of the old and new rect for both draws (dwm damage rect)  1: RS scissor = the rect of the draw; 0: no scissor (the quad geometry alone limits the draw)
 * Output: one line per (position, variant, scissor, buffer): "pos x y var A sc 1 buf k: MATCH | MISMATCH n px bbox ..." and "ptrpass: summary P/T"; exit 0 if all MATCH. */
#define _CRT_SECURE_NO_WARNINGS
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PW 34
#define PH 41
#define MAXB 3

static const char g_hlsl[] =
    "cbuffer C : register(b0) { float4 rect; float4 tgt; };\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
    "  float2 c = float2(id & 1, id >> 1);\n"
    "  float2 p = lerp(rect.xy, rect.zw, c);\n"
    "  return float4(p.x / tgt.x * 2 - 1, 1 - p.y / tgt.y * 2, 0, 1); }\n"
    "float4 ps_pat(float4 pos : SV_Position) : SV_Target {\n"
    "  uint x = (uint)pos.x, y = (uint)pos.y;\n"
    "  return float4(((x * 7 + y * 3) & 255) / 255.0, ((x ^ y) & 255) / 255.0, (((x >> 3) ^ (y >> 3)) & 255) / 255.0, 1); }\n"
    "float4 ps_ptr(float4 pos : SV_Position) : SV_Target {\n"
    "  float dx = pos.x - rect.x, dy = pos.y - rect.y;\n"
    "  float lim = dy * 0.6;\n"
    "  if (dy < 38 && dx <= lim) {\n"
    "    if (dx < 2 || dx > lim - 2 || dy > 36) return float4(0, 0, 0, 1);\n"
    "    return float4(1, 1, 1, 1); }\n"
    "  if (dy < 40 && dx <= lim + 2) return float4(0, 0, 0, 0.25);\n"
    "  return float4(0, 0, 0, 0); }\n"
    /* variant F (PIPESWITCH2): the pointer pixel shader gets the rect as a flat varying from the vertex shader instead of reading the constant buffer itself */
    "float4 vs2(uint id : SV_VertexID, out nointerpolation float4 rr : TEXCOORD0) : SV_Position {\n"
    "  rr = rect;\n"
    "  float2 c = float2(id & 1, id >> 1);\n"
    "  float2 p = lerp(rect.xy, rect.zw, c);\n"
    "  return float4(p.x / tgt.x * 2 - 1, 1 - p.y / tgt.y * 2, 0, 1); }\n"
    "float4 ps_ptr2(float4 pos : SV_Position, nointerpolation float4 rr : TEXCOORD0) : SV_Target {\n"
    "  float dx = pos.x - rr.x, dy = pos.y - rr.y;\n"
    "  float lim = dy * 0.6;\n"
    "  if (dy < 38 && dx <= lim) {\n"
    "    if (dx < 2 || dx > lim - 2 || dy > 36) return float4(0, 0, 0, 1);\n"
    "    return float4(1, 1, 1, 1); }\n"
    "  if (dy < 40 && dx <= lim + 2) return float4(0, 0, 0, 0.25);\n"
    "  return float4(0, 0, 0, 0); }\n";

struct dev {
    const char *name;
    ID3D11Device *d;
    ID3D11DeviceContext *c;
    ID3D11Texture2D *t[MAXB], *stg;
    ID3D11RenderTargetView *rtv[MAXB];
    ID3D11VertexShader *vs, *vs2;
    ID3D11PixelShader *pat, *ptr, *ptr2;
    ID3D11BlendState *bopaque, *bpm;
    ID3D11RasterizerState *rs[2];
    ID3D11Buffer *cb;
    int shared_ok;
};

static int W = 3456, H = 2234, NB = 3, SHARED = 1;
static int g_pass, g_total, g_verbose, g_dump, g_dumped, g_eraseblend, g_f;

static ID3DBlob *compile(const char *entry, const char *target)
{
    ID3DBlob *b = NULL, *e = NULL;
    HRESULT hr = D3DCompile(g_hlsl, sizeof g_hlsl - 1, "ptrpass.hlsl", NULL, NULL, entry, target, 0, 0, &b, &e);

    if (FAILED(hr)) { printf("ptrpass: D3DCompile %s hr 0x%08lx %s\n", entry, (unsigned long)hr, e ? (char *)ID3D10Blob_GetBufferPointer(e) : ""); return NULL; }
    return b;
}

static void setcb(struct dev *v, int x0, int y0, int x1, int y1)
{
    float f[8] = { (float)x0, (float)y0, (float)x1, (float)y1, (float)W, (float)H, 0, 0 };

    ID3D11DeviceContext_UpdateSubresource(v->c, (ID3D11Resource *)v->cb, 0, NULL, f, 0, 0);
}

/* one draw of a rect with shader `ptrshader` (0 pattern / 1 pointer); scissor == rect when sc */
static void draw_rect(struct dev *v, int x0, int y0, int x1, int y1, int ptrshader, int sc, const D3D11_RECT *u)
{
    D3D11_RECT r;

    setcb(v, x0, y0, x1, y1);
    ID3D11DeviceContext_RSSetState(v->c, v->rs[sc != 0]);
    if (sc == 1) { r.left = x0; r.top = y0; r.right = x1; r.bottom = y1; ID3D11DeviceContext_RSSetScissorRects(v->c, 1, &r); }
    else if (sc == 2 && u) ID3D11DeviceContext_RSSetScissorRects(v->c, 1, u);
    ID3D11DeviceContext_PSSetShader(v->c, ptrshader ? (g_f ? v->ptr2 : v->ptr) : v->pat, NULL, 0);
    if (g_f) ID3D11DeviceContext_VSSetShader(v->c, v->vs2, NULL, 0);
    ID3D11DeviceContext_OMSetBlendState(v->c, (ptrshader || g_eraseblend) ? v->bpm : v->bopaque, NULL, 0xffffffff);
    ID3D11DeviceContext_Draw(v->c, 4, 0);
}

static void bind(struct dev *v, int k)
{
    D3D11_VIEWPORT vp;
    ID3D11Buffer *cb = v->cb;

    ID3D11DeviceContext_OMSetRenderTargets(v->c, 1, &v->rtv[k], NULL);
    vp.TopLeftX = 0; vp.TopLeftY = 0; vp.Width = (float)W; vp.Height = (float)H; vp.MinDepth = 0; vp.MaxDepth = 1;
    ID3D11DeviceContext_RSSetViewports(v->c, 1, &vp);
    ID3D11DeviceContext_IASetPrimitiveTopology(v->c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_VSSetShader(v->c, v->vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(v->c, 0, 1, &cb);
    ID3D11DeviceContext_PSSetConstantBuffers(v->c, 0, 1, &cb);
}

static int dev_init(struct dev *v, const char *name, IDXGIAdapter1 *ad, int warp)
{
    D3D11_TEXTURE2D_DESC d;
    D3D11_BLEND_DESC bd;
    D3D11_RASTERIZER_DESC rd;
    D3D11_BUFFER_DESC cd;
    ID3DBlob *vb, *pb1, *pb2, *vb2, *pb3;
    HRESULT hr;
    int i;

    memset(v, 0, sizeof *v);
    v->name = name;
    hr = D3D11CreateDevice(warp ? NULL : (IDXGIAdapter *)ad, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &v->d, NULL, &v->c);
    if (FAILED(hr)) { printf("ptrpass: %s D3D11CreateDevice hr 0x%08lx\n", name, (unsigned long)hr); return 0; }
    vb = compile("vs", "vs_4_0"); pb1 = compile("ps_pat", "ps_4_0"); pb2 = compile("ps_ptr", "ps_4_0");
    vb2 = compile("vs2", "vs_4_0"); pb3 = compile("ps_ptr2", "ps_4_0");
    if (!vb || !pb1 || !pb2 || !vb2 || !pb3) return 0;
    if (FAILED(ID3D11Device_CreateVertexShader(v->d, ID3D10Blob_GetBufferPointer(vb2), ID3D10Blob_GetBufferSize(vb2), NULL, &v->vs2)) ||
        FAILED(ID3D11Device_CreatePixelShader(v->d, ID3D10Blob_GetBufferPointer(pb3), ID3D10Blob_GetBufferSize(pb3), NULL, &v->ptr2))) { printf("ptrpass: %s shader2 create failed\n", name); return 0; }
    if (FAILED(ID3D11Device_CreateVertexShader(v->d, ID3D10Blob_GetBufferPointer(vb), ID3D10Blob_GetBufferSize(vb), NULL, &v->vs)) ||
        FAILED(ID3D11Device_CreatePixelShader(v->d, ID3D10Blob_GetBufferPointer(pb1), ID3D10Blob_GetBufferSize(pb1), NULL, &v->pat)) ||
        FAILED(ID3D11Device_CreatePixelShader(v->d, ID3D10Blob_GetBufferPointer(pb2), ID3D10Blob_GetBufferSize(pb2), NULL, &v->ptr))) { printf("ptrpass: %s shader create failed\n", name); return 0; }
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
    memset(&cd, 0, sizeof cd);
    cd.ByteWidth = 32; cd.Usage = D3D11_USAGE_DEFAULT; cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(ID3D11Device_CreateBuffer(v->d, &cd, NULL, &v->cb))) return 0;
    memset(&d, 0, sizeof d);
    d.Width = W; d.Height = H; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    for (i = 0; i < NB; i++) {
        d.MiscFlags = (SHARED && !warp) ? (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE) : 0;
        hr = ID3D11Device_CreateTexture2D(v->d, &d, NULL, &v->t[i]);
        if (FAILED(hr) && d.MiscFlags) { printf("ptrpass: %s shared target hr 0x%08lx, plain target instead\n", name, (unsigned long)hr); d.MiscFlags = 0; hr = ID3D11Device_CreateTexture2D(v->d, &d, NULL, &v->t[i]); }
        if (FAILED(hr)) { printf("ptrpass: %s CreateTexture2D %dx%d hr 0x%08lx\n", name, W, H, (unsigned long)hr); return 0; }
        if (d.MiscFlags) {
            IDXGIResource1 *r1 = NULL; HANDLE h = NULL;
            if (SUCCEEDED(ID3D11Texture2D_QueryInterface(v->t[i], &IID_IDXGIResource1, (void **)&r1))) {
                if (SUCCEEDED(IDXGIResource1_CreateSharedHandle(r1, NULL, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL, &h)) && h) { CloseHandle(h); v->shared_ok = 1; }
                IDXGIResource1_Release(r1);
            }
        }
        if (FAILED(ID3D11Device_CreateRenderTargetView(v->d, (ID3D11Resource *)v->t[i], NULL, &v->rtv[i]))) { printf("ptrpass: %s RTV failed\n", name); return 0; }
    }
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    if (FAILED(ID3D11Device_CreateTexture2D(v->d, &d, NULL, &v->stg))) { printf("ptrpass: %s staging failed\n", name); return 0; }
    /* the known pattern, once per buffer: ONE pass, no scissor */
    for (i = 0; i < NB; i++) {
        bind(v, i);
        draw_rect(v, 0, 0, W, H, 0, 0, NULL);
        ID3D11DeviceContext_Flush(v->c);
    }
    return 1;
}

/* one frame on buffer k: old rect (erase) and new rect; variant 'A' one pass, 'B' two passes, 'C' pointer only */
static void frame(struct dev *v, int k, int hasold, int ox, int oy, int nx, int ny, char var, int sc)
{
    D3D11_RECT u;

    u.left = nx; u.top = ny; u.right = nx + PW; u.bottom = ny + PH;
    if (hasold) { if (ox < u.left) u.left = ox; if (oy < u.top) u.top = oy; if (ox + PW > u.right) u.right = ox + PW; if (oy + PH > u.bottom) u.bottom = oy + PH; }
    bind(v, k);
    g_eraseblend = var == 'D'; g_f = var == 'F';
    if (var != 'C' && var != 'E' && hasold) draw_rect(v, ox, oy, ox + PW, oy + PH, 0, sc, &u);
    if (var == 'B') { ID3D11DeviceContext_Flush(v->c); bind(v, k); }
    draw_rect(v, nx, ny, nx + PW, ny + PH, 1, sc, &u);
    if (var == 'E' && hasold) draw_rect(v, ox, oy, ox + PW, oy + PH, 0, sc, &u);
    g_eraseblend = 0; g_f = 0;
    ID3D11DeviceContext_Flush(v->c);
}

static unsigned *readback(struct dev *v, int k)
{
    D3D11_MAPPED_SUBRESOURCE m;
    unsigned *out = (unsigned *)malloc((size_t)W * H * 4);
    int y;

    ID3D11DeviceContext_CopyResource(v->c, (ID3D11Resource *)v->stg, (ID3D11Resource *)v->t[k]);
    if (FAILED(ID3D11DeviceContext_Map(v->c, (ID3D11Resource *)v->stg, 0, D3D11_MAP_READ, 0, &m))) { free(out); return NULL; }
    for (y = 0; y < H; y++) memcpy(out + (size_t)y * W, (char *)m.pData + (size_t)y * m.RowPitch, (size_t)W * 4);
    ID3D11DeviceContext_Unmap(v->c, (ID3D11Resource *)v->stg, 0);
    return out;
}

static int cmp(const unsigned *a, const unsigned *b, int px, int py, char *msg, size_t msz)
{
    long n = 0, nin = 0, nsmall = 0;
    int minx = W, miny = H, maxx = -1, maxy = -1, x, y, fx = -1, fy = -1;
    unsigned fa = 0, fb = 0;

    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            unsigned p = a[(size_t)y * W + x], q = b[(size_t)y * W + x];
            int c, mx = 0;

            if (p == q) continue;
            for (c = 0; c < 32; c += 8) { int dlt = (int)((p >> c) & 255) - (int)((q >> c) & 255); if (dlt < 0) dlt = -dlt; if (dlt > mx) mx = dlt; }
            if (mx <= 2) { nsmall++; continue; }
            if (!n) { fx = x; fy = y; fa = p; fb = q; }
            n++;
            if (x >= px && x < px + PW && y >= py && y < py + PH) nin++;
            if (x < minx) minx = x; if (x > maxx) maxx = x; if (y < miny) miny = y; if (y > maxy) maxy = y;
        }
    if (!n) { snprintf(msg, msz, "MATCH (%ld px within 2)", nsmall); return 1; }
    snprintf(msg, msz, "MISMATCH %ld px (%ld inside the pointer rect) bbox %d,%d-%d,%d first (%d,%d) ours %08x warp %08x", n, nin, minx, miny, maxx, maxy, fx, fy, fa, fb);
    return 0;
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

/* move to position (x, y): NB frames.  Returns number of mismatching frames */
static int move_to(struct dev *hw, struct dev *wp, int *hasold, int *ox, int *oy, int x, int y, char var, int sc, const char *tag)
{
    int k, bad = 0;

    for (k = 0; k < NB; k++) {
        unsigned *a, *b;
        char msg[320];
        int ok;

        frame(hw, k, *hasold, *ox, *oy, x, y, var, sc);
        frame(wp, k, *hasold, *ox, *oy, x, y, var, sc);
        a = readback(hw, k); b = readback(wp, k);
        g_total++;
        if (!a || !b) { printf("pos %d %d %s var %c sc %d buf %d: FAIL readback\n", x, y, tag, var, sc, k); free(a); free(b); bad++; continue; }
        ok = cmp(a, b, x, y, msg, sizeof msg);
        if (ok) g_pass++; else bad++;
        if (!ok && g_dump && !g_dumped) {
            int xx, yy;
            g_dumped = 1;
            for (yy = 0; yy < PH; yy++) {
                char line[PW + 1];
                for (xx = 0; xx < PW; xx++) { unsigned p = a[(size_t)(y + yy) * W + x + xx], q = b[(size_t)(y + yy) * W + x + xx]; line[xx] = p == q ? '.' : ((q & 0xffffff) == 0 ? 'k' : (q & 0xffffff) == 0xffffff ? 'w' : 'X'); }
                line[PW] = 0; printf("  dump %s\n", line);
            }
            printf("  ours(0,0..3,0) %08x %08x %08x %08x  warp %08x %08x %08x %08x\n", a[(size_t)y * W + x], a[(size_t)y * W + x + 1], a[(size_t)y * W + x + 2], a[(size_t)y * W + x + 3], b[(size_t)y * W + x], b[(size_t)y * W + x + 1], b[(size_t)y * W + x + 2], b[(size_t)y * W + x + 3]);
        }
        if (!ok || g_verbose) printf("pos %d %d %s var %c sc %d buf %d: %s\n", x, y, tag, var, sc, k, msg);
        free(a); free(b);
    }
    *hasold = 1; *ox = x; *oy = y;
    return bad;
}

int main(int argc, char **argv)
{
    static const int known[8][2] = { { 3300, 800 }, { 3100, 1500 }, { 2500, 1600 }, { 3200, 1300 }, { 3000, 1000 }, { 2300, 900 }, { 2001, 302 }, { 3000, 300 } };
    const char *phase = "all", *vsel = "all", *ssel = "all";
    int every = 9, align = 1, i, vi, si, nbad = 0, selftest = 0;
    IDXGIFactory1 *fac = NULL;
    IDXGIAdapter1 *ad;
    struct dev hw, wp;
    const char *vars = "ABCDEF";

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--phase") && i + 1 < argc) phase = argv[++i];
        else if (!strcmp(argv[i], "--every") && i + 1 < argc) every = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) sscanf(argv[++i], "%dx%d", &W, &H);
        else if (!strcmp(argv[i], "--buffers") && i + 1 < argc) NB = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--nonshared")) SHARED = 0;
        else if (!strcmp(argv[i], "--variant") && i + 1 < argc) vsel = argv[++i];
        else if (!strcmp(argv[i], "--scissor") && i + 1 < argc) ssel = argv[++i];
        else if (!strcmp(argv[i], "--align") && i + 1 < argc) align = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--verbose")) g_verbose = 1;
        else if (!strcmp(argv[i], "--selftest")) selftest = 1;
        else if (!strcmp(argv[i], "--dump")) g_dump = 1;
        else { fprintf(stderr, "usage: ptrpass [--phase 8|grid|all] [--every N] [--size WxH] [--buffers 1|3] [--nonshared] [--variant A|B|C|D|E|F|all] [--scissor 0|1|2|all] [--align N] [--verbose]\n"); return 2; }
    }
    if (NB < 1 || NB > MAXB || every < 1 || align < 1) return 2;
    setvbuf(stdout, NULL, _IONBF, 0);
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac))) { printf("ptrpass: CreateDXGIFactory1 failed\n"); return 1; }
    ad = selftest ? NULL : pick_hw_adapter(fac);
    if (!ad && !selftest) { printf("ptrpass: no hardware adapter\n"); return 1; }
    if (ad) { DXGI_ADAPTER_DESC1 d; IDXGIAdapter1_GetDesc1(ad, &d); printf("ptrpass: adapter %ls vendor 0x%04x, target %dx%d, %d buffers, shared %d\n", d.Description, d.VendorId, W, H, NB, SHARED); }
    else printf("ptrpass: selftest WARP vs WARP, target %dx%d\n", W, H);
    if (!dev_init(&hw, "hw", ad, selftest) || !dev_init(&wp, "warp", NULL, 1)) return 1;
    printf("ptrpass: shared handle %s\n", hw.shared_ok ? "created" : "not created");
    for (vi = 0; vi < 6; vi++) {
        if (strcmp(vsel, "all") && vsel[0] != vars[vi]) continue;
        for (si = 0; si < 3; si++) {
            int hasold = 0, ox = 0, oy = 0, n;

            if (strcmp(ssel, "all") && atoi(ssel) != si) continue;
            if (!strcmp(phase, "8") || !strcmp(phase, "all"))
                for (n = 0; n < 8; n++) {
                    int x = known[n][0], y = known[n][1];
                    if (x + PW > W) x = (x % (W - PW)); if (y + PH > H) y = (y % (H - PH));
                    x -= x % align; y -= y % align;
                    nbad += move_to(&hw, &wp, &hasold, &ox, &oy, x, y, vars[vi], si, "known") > 0;
                }
            if (!strcmp(phase, "grid") || !strcmp(phase, "all")) {
                int gx, gy, idx = 0;
                for (gy = 0; gy + PH <= H; gy += 64)
                    for (gx = 0; gx + PW <= W; gx += 64, idx++) {
                        if (idx % every) continue;
                        nbad += move_to(&hw, &wp, &hasold, &ox, &oy, gx + (align > 1 ? 0 : 0), gy, vars[vi], si, "grid") > 0;
                    }
            }
        }
    }
    printf("ptrpass: summary %d/%d %s (%d moves with a mismatch)\n", g_pass, g_total, g_pass == g_total ? "ALL MATCH" : "MISMATCH", nbad);
    return g_pass == g_total ? 0 : 1;
}
