// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// d3d12tri.cpp - milestone M2 test: D3D12 device on our adapter, clear an offscreen render target, draw one triangle, read it back, compare pixels.
//
//   d3d12tri.exe [--warp] [--list] [--adapter N] [--match TEXT] [--vendor 0xHHHH] [--size 64|256] [--out FILE.ppm] [--tol N] [--no-draw] [--depth] [--depth-off] [--tex]
//
// --depth (milestone M4, agx-depth): two overlapping solid triangles at different z through a vertex buffer (position + colour, 48-byte stride), a D32_FLOAT depth-stencil resource + DSV,
// ClearDepthStencilView(1.0), OMSetRenderTargets with the DSV, DepthEnable / LESS / write all.  The NEAR triangle (z 0.4, green) is drawn FIRST, the FAR one (z 0.8, red) second: with the depth
// test the nearer one wins in the overlap; without it the far one would cover it (--depth-off: that negative control, expected to FAIL).  The geometry is the one of the bridge container ub_v2_4 (tests/agxumd_host/test_bridge_v2.c).
//
// --tex (agx-tex): a textured quad: 4x4 R8G8B8A8_UNORM checkerboard texture (DEFAULT heap, filled from an UPLOAD buffer by CopyTextureRegion, then PIXEL_SHADER_RESOURCE), SRV in a CBV_SRV_UAV heap and one POINT / CLAMP
// sampler in a SAMPLER heap, a constant buffer (identity matrix + white tint) as root CBV b0, SRV and sampler as descriptor tables (root parameters 0 / 1 / 2), the pair vs_cbuffer + ps_textured, a vertex buffer
// with the quad (NDC x, y in [-0.75, 0.75], two triangles, one DrawInstanced(6), uv v = 0 at the top).  Cell (x + y) even = white, odd = blue.  Geometry = ub_v2_5 (tests/agxumd_host/test_bridge_v2.c make_quad_vertices;
// tests/agxumd_host/tools/bridge_v2_tex_exp.py): keep the three equal.  Judge: pixels inside the quad (not on its 1-pixel border ring or the diagonal) = the checkerboard texel, pixels more than 1 px outside = clear (0,0,0,1).
//
// Default: the first adapter whose description contains "AGX", "Apple" or "OpenBoot" (--match overrides; --vendor picks by PCI-style vendor id; --adapter by index).
// --warp runs the same sequence on the WARP software adapter (reference; validates this test).  Exit 0 = PASS, 1 = FAIL, 2 = could not run (no adapter, device creation failed).
// No dependencies beyond the Windows SDK (d3d12.dll, dxgi.dll).  The two shaders are the dxc containers of win/gpu/agxumd/m2 (m2_shaders.h).
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <wchar.h>
#include <stdarg.h>
#include "m2_shaders.h"

// Every printf goes to stdout AND to the log file (default d3d12tri.log in the current directory, --log FILE to change, "--log -" for stdout only); flushed per line, so a run over ssh that hangs or crashes keeps its last line.
static FILE *g_log = nullptr;
static int tprintf(const char *fmt, ...)
{
    va_list ap, ap2;
    va_start(ap, fmt); va_copy(ap2, ap);
    int n = vprintf(fmt, ap);
    fflush(stdout);
    if (g_log) { vfprintf(g_log, fmt, ap2); fflush(g_log); }
    va_end(ap); va_end(ap2);
    return n;
}
#define printf tprintf

#define EXPECT_VS_KEY 0xd68a33ac4e664762ull
#define EXPECT_PS_KEY 0x4cffd7d70456775cull

// geometry of the triangle after the vertex shader (m2_vs.hlsl): clip = (p.xy * p.z, p.z, p.w) with p = (+-0.8, ..., 0.5, 1) -> NDC (-0.4,-0.4) (0.4,-0.4) (0.0,0.4)
static const double TRI[3][2] = { { -0.4, -0.4 }, { 0.4, -0.4 }, { 0.0, 0.4 } };
static const float CLEAR[4] = { 0.2f, 0.4f, 0.6f, 1.0f };           // 51 102 153 255
static const uint8_t CLEAR8[4] = { 51, 102, 153, 255 };
static const uint8_t TRI8[4] = { 255, 128, 0, 255 };                 // R=1.0 G=0.5 B=0.0 A=1.0 (G 127 or 128 both accepted by the tolerance)

// --depth: NDC xy of the two triangles (near first, far second: the order of the vertex buffer), their z and solid colours (R G B A as read back)
static const double DTRI[2][3][2] = { { { -0.4, -0.5 }, { 0.9, -0.5 }, { 0.25, 0.6 } }, { { -0.8, -0.7 }, { 0.8, -0.7 }, { 0.0, 0.8 } } };
static const float DZ[2] = { 0.4f, 0.8f };
static const uint8_t DCOL8[2][4] = { { 0, 255, 0, 255 }, { 255, 0, 0, 255 } };     // near green, far red

// --tex: the quad and the checkerboard (one texel = size * 3/16 pixels, the quad spans size/8 .. size * 7/8)
static const uint8_t TEX_WHITE8[4] = { 255, 255, 255, 255 };
static const uint8_t TEX_BLUE8[4] = { 0, 0, 255, 255 };
static const float TEX_CLEAR[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
static const uint8_t TEX_CLEAR8[4] = { 0, 0, 0, 255 };

static uint64_t fnv1a64(const unsigned char *b, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

static int g_fail = 0;
#define STEP(what, hr)                                                                                       \
    do {                                                                                                     \
        HRESULT hr_ = (hr);                                                                                  \
        if (FAILED(hr_)) { printf("FAIL %s: hr=0x%08lx\n", what, (unsigned long)hr_); return 2; }           \
        printf("ok   %s\n", what);                                                                           \
    } while (0)

template <class T> static void rel(T *&p) { if (p) { p->Release(); p = nullptr; } }

static bool contains_ci(const wchar_t *hay, const char *needle)
{
    wchar_t n[128];
    size_t i;
    for (i = 0; needle[i] && i < 127; i++) n[i] = (wchar_t)needle[i];
    n[i] = 0;
    wchar_t h[256];
    for (i = 0; hay[i] && i < 255; i++) h[i] = (wchar_t)towlower(hay[i]);
    h[i] = 0;
    for (i = 0; n[i]; i++) n[i] = (wchar_t)towlower(n[i]);
    return wcsstr(h, n) != nullptr;
}

// signed area test: > 0 means p is to the left of the directed edge a->b (all in pixel space)
static double edge(double ax, double ay, double bx, double by, double px, double py) { return (bx - ax) * (py - ay) - (by - ay) * (px - ax); }

// classification of a pixel centre: +1 inside by more than half a pixel from every edge, -1 outside by more than half a pixel from some edge, 0 within the half-pixel band
static int classify_tri(const double tri[3][2], int x, int y, int w, int h)
{
    double vx[3], vy[3];
    for (int i = 0; i < 3; i++) { vx[i] = (tri[i][0] + 1.0) * 0.5 * w; vy[i] = (1.0 - tri[i][1]) * 0.5 * h; }
    double px = x + 0.5, py = y + 0.5;
    double area = edge(vx[0], vy[0], vx[1], vy[1], vx[2], vy[2]);
    double sgn = area < 0 ? -1.0 : 1.0;
    double mn = 1e30;
    for (int i = 0; i < 3; i++) {
        int j = (i + 1) % 3;
        double len = sqrt((vx[j] - vx[i]) * (vx[j] - vx[i]) + (vy[j] - vy[i]) * (vy[j] - vy[i]));
        double d = sgn * edge(vx[i], vy[i], vx[j], vy[j], px, py) / len;   // signed distance in pixels, > 0 inside
        if (d < mn) mn = d;
    }
    if (mn > 0.75) return 1;
    if (mn < -0.75) return -1;
    return 0;
}

static int classify(int x, int y, int w, int h) { return classify_tri(TRI, x, y, w, h); }

static bool near8(const uint8_t *p, const uint8_t *e, int tol)
{
    for (int i = 0; i < 4; i++) if (abs((int)p[i] - (int)e[i]) > tol) return false;
    return true;
}

int main(int argc, char **argv)
{
    bool warp = false, list = false, nodraw = false, depth = false, depth_off = false, tex = false;
    int adapter_idx = -1, size = 64, tol = 2;
    const char *match = nullptr, *out_path = "d3d12tri.ppm";
    unsigned vendor = 0;
    const char *log_path = "d3d12tri.log";
    for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "--log") && i + 1 < argc) log_path = argv[i + 1];
    if (strcmp(log_path, "-") != 0) g_log = fopen(log_path, "w");
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--warp")) warp = true;
        else if (!strcmp(argv[i], "--list")) list = true;
        else if (!strcmp(argv[i], "--no-draw")) nodraw = true;
        else if (!strcmp(argv[i], "--depth")) depth = true;
        else if (!strcmp(argv[i], "--depth-off")) depth = depth_off = true;           // negative control: the same pass with DepthEnable FALSE; the far triangle then covers the overlap and the run must FAIL
        else if (!strcmp(argv[i], "--tex")) tex = true;
        else if (!strcmp(argv[i], "--adapter") && i + 1 < argc) adapter_idx = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--match") && i + 1 < argc) match = argv[++i];
        else if (!strcmp(argv[i], "--vendor") && i + 1 < argc) vendor = (unsigned)strtoul(argv[++i], nullptr, 0);
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) size = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--tol") && i + 1 < argc) tol = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out_path = argv[++i];
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) ++i;
        else { printf("usage: d3d12tri [--warp] [--list] [--adapter N] [--match TEXT] [--vendor 0xHHHH] [--size 64|256] [--out FILE.ppm] [--tol N] [--no-draw] [--depth] [--depth-off] [--tex] [--log FILE|-]\n"); return 2; }
    }
    if (size != 64 && size != 256) { printf("--size must be 64 or 256\n"); return 2; }
    if (depth && nodraw) { printf("--depth and --no-draw exclude each other\n"); return 2; }

    if (tex && (depth || nodraw)) { printf("--tex excludes --depth and --no-draw\n"); return 2; }

    printf("d3d12tri: shaders vs 0x%016llx (%zu bytes) ps 0x%016llx (%zu bytes)%s\n", (unsigned long long)fnv1a64(g_m2_vs, sizeof g_m2_vs), sizeof g_m2_vs,
           (unsigned long long)fnv1a64(g_m2_ps, sizeof g_m2_ps), sizeof g_m2_ps,
           (fnv1a64(g_m2_vs, sizeof g_m2_vs) == EXPECT_VS_KEY && fnv1a64(g_m2_ps, sizeof g_m2_ps) == EXPECT_PS_KEY) ? " (keys of the M2 pack)" : " (NOT the keys of the M2 pack)");

    IDXGIFactory4 *factory = nullptr;
    STEP("CreateDXGIFactory1", CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void **)&factory));
    IDXGIAdapter1 *adapter = nullptr;
    if (warp) {
        STEP("EnumWarpAdapter", factory->EnumWarpAdapter(__uuidof(IDXGIAdapter1), (void **)&adapter));
    } else {
        IDXGIAdapter1 *a = nullptr;
        for (UINT i = 0; factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d;
            a->GetDesc1(&d);
            printf("adapter %u: \"%ls\" vendor 0x%04x device 0x%04x subsys 0x%08x rev %u flags 0x%x luid %08lx:%08lx vram %llu MiB shared %llu MiB\n", i, d.Description, d.VendorId, d.DeviceId, d.SubSysId,
                   d.Revision, d.Flags, (unsigned long)d.AdapterLuid.HighPart, (unsigned long)d.AdapterLuid.LowPart, (unsigned long long)(d.DedicatedVideoMemory >> 20),
                   (unsigned long long)(d.SharedSystemMemory >> 20));
            bool pick = false;
            if (!adapter) {
                if (adapter_idx >= 0) pick = (int)i == adapter_idx;
                else if (vendor) pick = d.VendorId == vendor;
                else if (match) pick = contains_ci(d.Description, match);
                else pick = contains_ci(d.Description, "AGX") || contains_ci(d.Description, "Apple") || contains_ci(d.Description, "OpenBoot");
            }
            if (pick && !list) { adapter = a; a = nullptr; }
            rel(a);
        }
        if (list) return 0;
        if (!adapter) { printf("FAIL no adapter matched (use --list, then --adapter N / --match TEXT / --vendor 0x...)\n"); return 2; }
    }
    {
        DXGI_ADAPTER_DESC1 d;
        adapter->GetDesc1(&d);
        printf("using adapter \"%ls\" vendor 0x%04x device 0x%04x\n", d.Description, d.VendorId, d.DeviceId);
    }

    ID3D12Device *dev = nullptr;
    STEP("D3D12CreateDevice FL 11_0", D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&dev));

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue *queue = nullptr;
    STEP("CreateCommandQueue", dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&queue));
    ID3D12CommandAllocator *alloc = nullptr;
    STEP("CreateCommandAllocator", dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&alloc));

    // render target: committed, default heap, 2D RGBA8
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = (UINT64)size; rd.Height = (UINT)size; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv = {};
    cv.Format = rd.Format;
    memcpy(cv.Color, CLEAR, sizeof CLEAR);
    ID3D12Resource *rt = nullptr;
    STEP("CreateCommittedResource render target", dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, __uuidof(ID3D12Resource), (void **)&rt));

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    UINT rows = 0;
    UINT64 rowbytes = 0, total = 0;
    dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &rows, &rowbytes, &total);
    printf("footprint: offset %llu format %u %ux%ux%u pitch %u, %llu bytes total\n", (unsigned long long)fp.Offset, fp.Footprint.Format, fp.Footprint.Width, fp.Footprint.Height, fp.Footprint.Depth,
           fp.Footprint.RowPitch, (unsigned long long)total);

    D3D12_HEAP_PROPERTIES rhp = {};
    rhp.Type = D3D12_HEAP_TYPE_READBACK;
    rhp.CreationNodeMask = rhp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *rb = nullptr;
    STEP("CreateCommittedResource readback buffer", dev->CreateCommittedResource(&rhp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void **)&rb));

    D3D12_DESCRIPTOR_HEAP_DESC dh = {};
    dh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    dh.NumDescriptors = 1;
    ID3D12DescriptorHeap *rtvheap = nullptr;
    STEP("CreateDescriptorHeap RTV", dev->CreateDescriptorHeap(&dh, __uuidof(ID3D12DescriptorHeap), (void **)&rtvheap));
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvheap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateRenderTargetView(rt, nullptr, rtv);

    // --depth: D32_FLOAT depth-stencil resource + DSV, and an upload buffer with the six vertices (pos4 col4 uv2 pad2 = 48 bytes each; the shader reads position and colour)
    ID3D12Resource *zbuf = nullptr, *vbuf = nullptr;
    ID3D12DescriptorHeap *dsvheap = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = {};
    D3D12_VERTEX_BUFFER_VIEW vbv = {};
    if (depth) {
        D3D12_RESOURCE_DESC zd = rd;
        zd.Format = DXGI_FORMAT_D32_FLOAT;
        zd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE zcv = {};
        zcv.Format = DXGI_FORMAT_D32_FLOAT;
        zcv.DepthStencil.Depth = 1.0f;
        STEP("CreateCommittedResource depth buffer (D32_FLOAT)", dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &zd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &zcv, __uuidof(ID3D12Resource), (void **)&zbuf));
        D3D12_DESCRIPTOR_HEAP_DESC dd = {};
        dd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dd.NumDescriptors = 1;
        STEP("CreateDescriptorHeap DSV", dev->CreateDescriptorHeap(&dd, __uuidof(ID3D12DescriptorHeap), (void **)&dsvheap));
        dsv = dsvheap->GetCPUDescriptorHandleForHeapStart();
        D3D12_DEPTH_STENCIL_VIEW_DESC dvd = {};
        dvd.Format = DXGI_FORMAT_D32_FLOAT;
        dvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dev->CreateDepthStencilView(zbuf, &dvd, dsv);
        printf("ok   CreateDepthStencilView\n");

        float verts[72];
        memset(verts, 0, sizeof verts);
        for (int t = 0; t < 2; t++)
            for (int i = 0; i < 3; i++) {
                float *v = verts + 12 * (3 * t + i);
                v[0] = (float)DTRI[t][i][0] / DZ[t]; v[1] = (float)DTRI[t][i][1] / DZ[t]; v[2] = DZ[t]; v[3] = 1.0f;     // the shader computes clip = (xy * z, z, 1)
                v[4] = DCOL8[t][2] / 255.0f; v[5] = DCOL8[t][1] / 255.0f; v[6] = DCOL8[t][0] / 255.0f; v[7] = 1.0f;       // the pixel shader swizzles .bgra: stored B, G, R, A
            }
        D3D12_HEAP_PROPERTIES uhp = {};
        uhp.Type = D3D12_HEAP_TYPE_UPLOAD;
        uhp.CreationNodeMask = uhp.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC vd = {};
        vd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        vd.Width = sizeof verts; vd.Height = 1; vd.DepthOrArraySize = 1; vd.MipLevels = 1;
        vd.Format = DXGI_FORMAT_UNKNOWN;
        vd.SampleDesc.Count = 1;
        vd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        STEP("CreateCommittedResource vertex buffer (upload)", dev->CreateCommittedResource(&uhp, D3D12_HEAP_FLAG_NONE, &vd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), (void **)&vbuf));
        void *vp_ = nullptr;
        D3D12_RANGE none0 = { 0, 0 };
        STEP("Map vertex buffer", vbuf->Map(0, &none0, &vp_));
        memcpy(vp_, verts, sizeof verts);
        vbuf->Unmap(0, nullptr);
        vbv.BufferLocation = vbuf->GetGPUVirtualAddress();
        vbv.SizeInBytes = sizeof verts;
        vbv.StrideInBytes = 48;
    }

    // --tex: checkerboard texture, descriptors, constant buffer, vertex buffer
    ID3D12Resource *texres = nullptr, *texup = nullptr, *cbuf = nullptr;
    ID3D12DescriptorHeap *srvheap = nullptr, *smpheap = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT tfp = {};
    if (tex) {
        D3D12_RESOURCE_DESC td = {};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = 4; td.Height = 4; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        td.Flags = D3D12_RESOURCE_FLAG_NONE;
        STEP("CreateCommittedResource texture 4x4 R8G8B8A8_UNORM (default heap)", dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void **)&texres));
        UINT trows = 0;
        UINT64 trowbytes = 0, ttotal = 0;
        dev->GetCopyableFootprints(&td, 0, 1, 0, &tfp, &trows, &trowbytes, &ttotal);
        printf("texture footprint: offset %llu pitch %u, %llu bytes total\n", (unsigned long long)tfp.Offset, tfp.Footprint.RowPitch, (unsigned long long)ttotal);
        D3D12_HEAP_PROPERTIES uhp = {};
        uhp.Type = D3D12_HEAP_TYPE_UPLOAD;
        uhp.CreationNodeMask = uhp.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC ub = {};
        ub.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        ub.Height = 1; ub.DepthOrArraySize = 1; ub.MipLevels = 1;
        ub.Format = DXGI_FORMAT_UNKNOWN;
        ub.SampleDesc.Count = 1;
        ub.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ub.Width = ttotal;
        STEP("CreateCommittedResource texture upload buffer", dev->CreateCommittedResource(&uhp, D3D12_HEAP_FLAG_NONE, &ub, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), (void **)&texup));
        uint8_t *tp = nullptr;
        D3D12_RANGE none0 = { 0, 0 };
        STEP("Map texture upload buffer", texup->Map(0, &none0, (void **)&tp));
        memset(tp, 0, (size_t)ttotal);
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 4; x++) memcpy(tp + tfp.Offset + (size_t)y * tfp.Footprint.RowPitch + (size_t)x * 4, ((x + y) & 1) ? TEX_BLUE8 : TEX_WHITE8, 4);
        texup->Unmap(0, nullptr);

        D3D12_DESCRIPTOR_HEAP_DESC sd = {};
        sd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        sd.NumDescriptors = 1;
        sd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        STEP("CreateDescriptorHeap CBV_SRV_UAV (shader visible)", dev->CreateDescriptorHeap(&sd, __uuidof(ID3D12DescriptorHeap), (void **)&srvheap));
        D3D12_SHADER_RESOURCE_VIEW_DESC srvd = {};
        srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvd.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(texres, &srvd, srvheap->GetCPUDescriptorHandleForHeapStart());
        printf("ok   CreateShaderResourceView\n");
        D3D12_DESCRIPTOR_HEAP_DESC pdh = {};
        pdh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        pdh.NumDescriptors = 1;
        pdh.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        STEP("CreateDescriptorHeap SAMPLER (shader visible)", dev->CreateDescriptorHeap(&pdh, __uuidof(ID3D12DescriptorHeap), (void **)&smpheap));
        D3D12_SAMPLER_DESC smd = {};
        smd.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        smd.AddressU = smd.AddressV = smd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        smd.MaxAnisotropy = 1;
        smd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        smd.MinLOD = 0.0f;
        smd.MaxLOD = D3D12_FLOAT32_MAX;
        dev->CreateSampler(&smd, smpheap->GetCPUDescriptorHandleForHeapStart());
        printf("ok   CreateSampler (point, clamp)\n");

        // constant buffer: float4x4 mvp (identity) + float4 tint (white), 256-byte size
        ub.Width = 256;
        STEP("CreateCommittedResource constant buffer (upload)", dev->CreateCommittedResource(&uhp, D3D12_HEAP_FLAG_NONE, &ub, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), (void **)&cbuf));
        float cb[64];
        memset(cb, 0, sizeof cb);
        cb[0] = cb[5] = cb[10] = cb[15] = 1.0f;
        cb[16] = cb[17] = cb[18] = cb[19] = 1.0f;
        void *cp = nullptr;
        STEP("Map constant buffer", cbuf->Map(0, &none0, &cp));
        memcpy(cp, cb, sizeof cb);
        cbuf->Unmap(0, nullptr);

        // the quad: pos4 col4 uv2 pad2 (48 bytes); the shader reads position (xyz) and uv; z 0.5; uv v = 0 at the top
        static const float qp[6][2] = { { -0.75f, -0.75f }, { 0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, 0.75f } };
        float verts[72];
        memset(verts, 0, sizeof verts);
        for (int i = 0; i < 6; i++) {
            float *v = verts + 12 * i;
            v[0] = qp[i][0]; v[1] = qp[i][1]; v[2] = 0.5f; v[3] = 1.0f;
            v[4] = v[5] = v[6] = v[7] = 1.0f;
            v[8] = (qp[i][0] + 0.75f) / 1.5f; v[9] = (0.75f - qp[i][1]) / 1.5f;
        }
        ub.Width = sizeof verts;
        STEP("CreateCommittedResource vertex buffer (upload)", dev->CreateCommittedResource(&uhp, D3D12_HEAP_FLAG_NONE, &ub, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), (void **)&vbuf));
        void *vp_ = nullptr;
        STEP("Map vertex buffer", vbuf->Map(0, &none0, &vp_));
        memcpy(vp_, verts, sizeof verts);
        vbuf->Unmap(0, nullptr);
        vbv.BufferLocation = vbuf->GetGPUVirtualAddress();
        vbv.SizeInBytes = sizeof verts;
        vbv.StrideInBytes = 48;
    }

    // root signature with no parameters (--tex: CBV b0, SRV table t0, sampler table s0)
    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    rsd.Flags = (depth || tex) ? D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT : D3D12_ROOT_SIGNATURE_FLAG_NONE;      // an input layout needs the flag
    D3D12_ROOT_PARAMETER rparams[3] = {};
    D3D12_DESCRIPTOR_RANGE rsrv = {}, rsmp = {};
    if (tex) {
        rparams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        rparams[0].Descriptor.ShaderRegister = 0;
        rparams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        rsrv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        rsrv.NumDescriptors = 1;
        rsrv.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        rparams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rparams[1].DescriptorTable.NumDescriptorRanges = 1;
        rparams[1].DescriptorTable.pDescriptorRanges = &rsrv;
        rparams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        rsmp.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        rsmp.NumDescriptors = 1;
        rsmp.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        rparams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rparams[2].DescriptorTable.NumDescriptorRanges = 1;
        rparams[2].DescriptorTable.pDescriptorRanges = &rsmp;
        rparams[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        rsd.NumParameters = 3;
        rsd.pParameters = rparams;
    }
    ID3DBlob *rsblob = nullptr, *rserr = nullptr;
    STEP("D3D12SerializeRootSignature (0 parameters)", D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsblob, &rserr));
    ID3D12RootSignature *rsig = nullptr;
    STEP("CreateRootSignature", dev->CreateRootSignature(0, rsblob->GetBufferPointer(), rsblob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void **)&rsig));

    // graphics PSO: fixed VS (positions from SV_VertexID), solid-colour PS, no input layout
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = rsig;
    pd.VS.pShaderBytecode = g_m2_vs; pd.VS.BytecodeLength = sizeof g_m2_vs;
    pd.PS.pShaderBytecode = g_m2_ps; pd.PS.BytecodeLength = sizeof g_m2_ps;
    static const D3D12_INPUT_ELEMENT_DESC layout[3] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };
    if (depth) {
        pd.VS.pShaderBytecode = g_m2_tri_vs; pd.VS.BytecodeLength = sizeof g_m2_tri_vs;
        pd.InputLayout.pInputElementDescs = layout; pd.InputLayout.NumElements = 3;
        pd.DepthStencilState.DepthEnable = depth_off ? FALSE : TRUE;
        pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    }
    if (tex) {
        pd.VS.pShaderBytecode = g_vs_cbuffer; pd.VS.BytecodeLength = sizeof g_vs_cbuffer;
        pd.PS.pShaderBytecode = g_ps_textured; pd.PS.BytecodeLength = sizeof g_ps_textured;
        pd.InputLayout.pInputElementDescs = layout; pd.InputLayout.NumElements = 3;
    }
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = 0xffffffffu;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState *pso = nullptr;
    STEP("CreateGraphicsPipelineState", dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso));

    ID3D12GraphicsCommandList *cl = nullptr;
    STEP("CreateCommandList", dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, pso, __uuidof(ID3D12GraphicsCommandList), (void **)&cl));
    D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)size, (float)size, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, size, size };
    D3D12_RESOURCE_BARRIER tbr = {};
    if (tex) {
        D3D12_TEXTURE_COPY_LOCATION tdst = {}, tsrc = {};
        tdst.pResource = texres;
        tdst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        tdst.SubresourceIndex = 0;
        tsrc.pResource = texup;
        tsrc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        tsrc.PlacedFootprint = tfp;
        cl->CopyTextureRegion(&tdst, 0, 0, 0, &tsrc, nullptr);
        tbr.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        tbr.Transition.pResource = texres;
        tbr.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        tbr.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        tbr.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        cl->ResourceBarrier(1, &tbr);
        ID3D12DescriptorHeap *heaps[2] = { srvheap, smpheap };
        cl->SetDescriptorHeaps(2, heaps);
    }
    cl->SetGraphicsRootSignature(rsig);
    if (tex) {
        cl->SetGraphicsRootConstantBufferView(0, cbuf->GetGPUVirtualAddress());
        cl->SetGraphicsRootDescriptorTable(1, srvheap->GetGPUDescriptorHandleForHeapStart());
        cl->SetGraphicsRootDescriptorTable(2, smpheap->GetGPUDescriptorHandleForHeapStart());
    }
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->OMSetRenderTargets(1, &rtv, FALSE, depth ? &dsv : nullptr);
    cl->ClearRenderTargetView(rtv, tex ? TEX_CLEAR : CLEAR, 0, nullptr);
    if (depth)
        cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    if (!nodraw) {
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        if (depth || tex) {
            cl->IASetVertexBuffers(0, 1, &vbv);
            cl->DrawInstanced(6, 1, 0, 0);                  // (--tex: the quad, two triangles)  // near triangle (vertices 0..2) first, far triangle (3..5) second
        } else {
            cl->DrawInstanced(3, 1, 0, 0);
        }
    }
    D3D12_RESOURCE_BARRIER br = {};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition.pResource = rt;
    br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    br.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    br.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cl->ResourceBarrier(1, &br);
    D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
    dst.pResource = rb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = fp;
    src.pResource = rt;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    STEP("Close command list", cl->Close());

    ID3D12CommandList *lists[1] = { cl };
    queue->ExecuteCommandLists(1, lists);
    ID3D12Fence *fence = nullptr;
    STEP("CreateFence", dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence));
    STEP("Signal", queue->Signal(fence, 1));
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (fence->GetCompletedValue() < 1) {
        STEP("SetEventOnCompletion", fence->SetEventOnCompletion(1, ev));
        DWORD w = WaitForSingleObject(ev, 20000);
        if (w != WAIT_OBJECT_0) { printf("FAIL fence wait timed out (20 s)\n"); return 1; }
    }
    printf("ok   fence reached 1 (completed %llu)\n", (unsigned long long)fence->GetCompletedValue());
    HRESULT rr = dev->GetDeviceRemovedReason();
    if (FAILED(rr)) { printf("FAIL device removed: 0x%08lx\n", (unsigned long)rr); return 1; }

    uint8_t *data = nullptr;
    D3D12_RANGE rng = { 0, (SIZE_T)total };
    STEP("Map readback", rb->Map(0, &rng, (void **)&data));

    // compare
    long inside_ok = 0, inside_bad = 0, outside_ok = 0, outside_bad = 0, band = 0, band_tri = 0, band_clear = 0, band_other = 0;
    int first_bad[3][3] = { { -1, -1, 0 }, { -1, -1, 0 }, { -1, -1, 0 } };
    long dov = 0, dov_near = 0, dov_far = 0, dnear_ok = 0, dnear_bad = 0, dfar_ok = 0, dfar_bad = 0, dclr_ok = 0, dclr_bad = 0, dband = 0, dband_other = 0;
    // --tex judge: the quad is pixels [lo, hi) with lo = size / 8, hi = size * 7 / 8; one texel = size * 3 / 16 pixels; a pixel at distance 1 from the border ring or on the diagonal (within 1 px) is an edge pixel (counted, not judged)
    long tx_ok = 0, tx_bad = 0, tc_ok = 0, tc_bad = 0, tedge = 0;
    int tfirst[2][3] = { { -1, -1, 0 }, { -1, -1, 0 } };
    uint8_t *ppm = (uint8_t *)malloc((size_t)size * size * 3);
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            const uint8_t *p = data + fp.Offset + (size_t)y * fp.Footprint.RowPitch + (size_t)x * 4;
            ppm[((size_t)y * size + x) * 3 + 0] = p[0]; ppm[((size_t)y * size + x) * 3 + 1] = p[1]; ppm[((size_t)y * size + x) * 3 + 2] = p[2];
            if (tex) {
                int lo = size / 8, hi = size * 7 / 8, cell = size * 3 / 16;
                bool core = x > lo && x < hi - 1 && y > lo && y < hi - 1 && abs((x - lo) - (hi - 1 - y)) > 1;
                bool far_out = x < lo - 1 || x > hi || y < lo - 1 || y > hi;
                if (core) {
                    int txl = (x - lo) / cell, tyl = (y - lo) / cell;
                    if (near8(p, ((txl + tyl) & 1) ? TEX_BLUE8 : TEX_WHITE8, tol)) tx_ok++;
                    else { tx_bad++; if (tfirst[0][0] < 0) { tfirst[0][0] = x; tfirst[0][1] = y; tfirst[0][2] = p[0] << 16 | p[1] << 8 | p[2]; } }
                } else if (far_out) {
                    if (near8(p, TEX_CLEAR8, tol)) tc_ok++;
                    else { tc_bad++; if (tfirst[1][0] < 0) { tfirst[1][0] = x; tfirst[1][1] = y; tfirst[1][2] = p[0] << 16 | p[1] << 8 | p[2]; } }
                } else {
                    tedge++;
                }
                continue;
            }
            if (depth) {                                         // two triangles: see the header; a pixel is judged by the classes of both triangles
                int cn = classify_tri(DTRI[0], x, y, size, size), cf = classify_tri(DTRI[1], x, y, size, size);
                bool isn = near8(p, DCOL8[0], tol), isf = near8(p, DCOL8[1], tol), isc = near8(p, CLEAR8, tol);
                if (cn == 1) {
                    if (cf == 1) { dov++; if (isn) dov_near++; else if (isf) dov_far++; }
                    if (isn) dnear_ok++; else { dnear_bad++; if (first_bad[0][0] < 0) { first_bad[0][0] = x; first_bad[0][1] = y; first_bad[0][2] = p[0] << 16 | p[1] << 8 | p[2]; } }
                } else if (cn == -1 && cf == 1) {
                    if (isf) dfar_ok++; else { dfar_bad++; if (first_bad[1][0] < 0) { first_bad[1][0] = x; first_bad[1][1] = y; first_bad[1][2] = p[0] << 16 | p[1] << 8 | p[2]; } }
                } else if (cn == -1 && cf == -1) {
                    if (isc) dclr_ok++; else { dclr_bad++; if (first_bad[2][0] < 0) { first_bad[2][0] = x; first_bad[2][1] = y; first_bad[2][2] = p[0] << 16 | p[1] << 8 | p[2]; } }
                } else {
                    dband++;
                    if (!isn && !isf && !isc) { dband_other++; if (first_bad[2][0] < 0) { first_bad[2][0] = x; first_bad[2][1] = y; first_bad[2][2] = p[0] << 16 | p[1] << 8 | p[2]; } }
                }
                continue;
            }
            int c = nodraw ? -1 : classify(x, y, size, size);
            if (c == 1) { if (near8(p, TRI8, tol)) inside_ok++; else { inside_bad++; if (first_bad[0][0] < 0) { first_bad[0][0] = x; first_bad[0][1] = y; first_bad[0][2] = p[0] << 16 | p[1] << 8 | p[2]; } } }
            else if (c == -1) { if (near8(p, CLEAR8, tol)) outside_ok++; else { outside_bad++; if (first_bad[1][0] < 0) { first_bad[1][0] = x; first_bad[1][1] = y; first_bad[1][2] = p[0] << 16 | p[1] << 8 | p[2]; } } }
            else { band++; if (near8(p, TRI8, tol)) band_tri++; else if (near8(p, CLEAR8, tol)) band_clear++; else { band_other++; if (first_bad[2][0] < 0) { first_bad[2][0] = x; first_bad[2][1] = y; first_bad[2][2] = p[0] << 16 | p[1] << 8 | p[2]; } } }
        }
    }
    D3D12_RANGE none = { 0, 0 };
    rb->Unmap(0, &none);
    FILE *f = fopen(out_path, "wb");
    if (f) { fprintf(f, "P6\n%d %d\n255\n", size, size); fwrite(ppm, 3, (size_t)size * size, f); fclose(f); printf("wrote %s\n", out_path); }
    free(ppm);

    if (tex) {
        printf("tex pixels: quad interior %ld: %ld ok %ld bad | clear (>1 px outside) %ld ok %ld bad | edge band %ld (not judged) | tolerance +-%d\n", tx_ok + tx_bad, tx_ok, tx_bad, tc_ok, tc_bad, tedge, tol);
        if (tfirst[0][0] >= 0) printf("first quad mismatch (%d,%d) = %06x\n", tfirst[0][0], tfirst[0][1], tfirst[0][2]);
        if (tfirst[1][0] >= 0) printf("first clear mismatch (%d,%d) = %06x\n", tfirst[1][0], tfirst[1][1], tfirst[1][2]);
        bool tpass = tx_bad == 0 && tc_bad == 0 && tx_ok > 0 && tc_ok > 0;
        printf("%s d3d12tri --tex %dx%d on \"%s\": 4x4 checkerboard, point / clamp, quad pixels %ld ok, clear pixels %ld ok, %ld mismatches\n", tpass ? "PASS" : "FAIL", size, size, warp ? "WARP" : "adapter", tx_ok, tc_ok, tx_bad + tc_bad);
        rel(rb); rel(rt); rel(texres); rel(texup); rel(cbuf); rel(srvheap); rel(smpheap); rel(vbuf); rel(fence); rel(cl); rel(pso); rel(rsig); rel(rtvheap); rel(alloc); rel(queue); rel(dev); rel(adapter); rel(factory);
        return tpass ? 0 : 1;
    }
    if (depth) {
        printf("depth pixels: near triangle %ld ok %ld bad | far-only %ld ok %ld bad | clear %ld ok %ld bad | edge band %ld (neither colour: %ld) | overlap %ld: near %ld far %ld | tolerance +-%d\n",
               dnear_ok, dnear_bad, dfar_ok, dfar_bad, dclr_ok, dclr_bad, dband, dband_other, dov, dov_near, dov_far, tol);
        if (first_bad[0][0] >= 0) printf("first near-triangle mismatch (%d,%d) = %06x, expected %02x%02x%02x\n", first_bad[0][0], first_bad[0][1], first_bad[0][2], DCOL8[0][0], DCOL8[0][1], DCOL8[0][2]);
        if (first_bad[1][0] >= 0) printf("first far-only mismatch (%d,%d) = %06x, expected %02x%02x%02x\n", first_bad[1][0], first_bad[1][1], first_bad[1][2], DCOL8[1][0], DCOL8[1][1], DCOL8[1][2]);
        if (first_bad[2][0] >= 0) printf("first clear / edge mismatch (%d,%d) = %06x\n", first_bad[2][0], first_bad[2][1], first_bad[2][2]);
        bool dpass = dnear_bad == 0 && dfar_bad == 0 && dclr_bad == 0 && dband_other == 0 && dnear_ok > 0 && dfar_ok > 0 && dclr_ok > 0 && dov > 0 && dov_near == dov;
        printf("%s d3d12tri --depth %dx%d on \"%s\": %s, near triangle wins the overlap in %ld of %ld pixels, %ld mismatches\n", dpass ? "PASS" : "FAIL", size, size, warp ? "WARP" : "adapter",
               depth_off ? "depth test OFF (negative control: FAIL expected)" : "depth LESS", dov_near, dov,
               dnear_bad + dfar_bad + dclr_bad + dband_other);
        rel(rb); rel(rt); rel(zbuf); rel(vbuf); rel(dsvheap); rel(fence); rel(cl); rel(pso); rel(rsig); rel(rtvheap); rel(alloc); rel(queue); rel(dev); rel(adapter); rel(factory);
        return dpass ? 0 : 1;
    }
    printf("pixels: inside %ld ok %ld bad %ld | outside ok %ld bad %ld | edge band %ld (triangle %ld clear %ld other %ld) | tolerance +-%d\n", inside_ok + inside_bad, inside_ok, inside_bad, outside_ok, outside_bad,
           band, band_tri, band_clear, band_other, tol);
    if (first_bad[0][0] >= 0) printf("first inside mismatch (%d,%d) = %06x, expected %02x%02x%02x\n", first_bad[0][0], first_bad[0][1], first_bad[0][2], TRI8[0], TRI8[1], TRI8[2]);
    if (first_bad[1][0] >= 0) printf("first outside mismatch (%d,%d) = %06x, expected %02x%02x%02x\n", first_bad[1][0], first_bad[1][1], first_bad[1][2], CLEAR8[0], CLEAR8[1], CLEAR8[2]);
    if (first_bad[2][0] >= 0) printf("first edge pixel that is neither colour (%d,%d) = %06x\n", first_bad[2][0], first_bad[2][1], first_bad[2][2]);
    bool pass;
    if (nodraw) {                         // a debugging aid: the ppm is the result
        printf("done (--no-draw: look at %s)\n", out_path);
        return 0;
    }
    pass = inside_bad == 0 && outside_bad == 0 && band_other == 0 && inside_ok > 0 && outside_ok > 0;
    printf("%s d3d12tri %dx%d on \"%s\": %ld triangle px, %ld clear px, %ld mismatches\n", pass ? "PASS" : "FAIL", size, size, warp ? "WARP" : "adapter", inside_ok, outside_ok,
           inside_bad + outside_bad + band_other);
    rel(rb); rel(rt); rel(fence); rel(cl); rel(pso); rel(rsig); rel(rtvheap); rel(alloc); rel(queue); rel(dev); rel(adapter); rel(factory);
    return pass ? 0 : 1;
}
