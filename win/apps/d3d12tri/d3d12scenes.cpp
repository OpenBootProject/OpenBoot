// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// d3d12scenes.cpp - scene suite for the D3D12 UMD (milestone M2d).  Every scene is drawn on the chosen adapter and compared with the picture WARP draws for the SAME scene.
//
//   d3d12scenes.exe --warp --dump DIR [scene ...]            writes DIR\<scene>.rgba (u32 w, u32 h, w*h RGBA8) from WARP (the reference; run on build-vm)
//   d3d12scenes.exe [--adapter N | --match TEXT] --ref DIR [scene ...]   runs on our adapter, compares with DIR\<scene>.rgba, prints PASS/FAIL per scene, exit 0 only when all pass
//   d3d12scenes.exe --list-scenes
//
// Compare: a pixel mismatches when a channel differs by more than the scene tolerance.  A mismatch whose WARP neighbourhood (4 neighbours) is not flat is an edge mismatch (rasterisation rule,
// filter, blend edge), anything else is a hard mismatch: any hard mismatch fails, edge mismatches fail above 1% of the picture.  Exit 0 = all PASS, 1 = a FAIL, 2 = could not run.
// The shaders are win/apps/d3d12tri/scenes/*.hlsl through gen_scene_shaders.sh (scene_shaders.h).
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
#include <vector>
#include <string>
#include "scene_shaders.h"
#if defined(__has_include)
#  if __has_include("agxbuild.h")
#    include "agxbuild.h"
#  endif
#endif
#ifndef AGXBUILD_STR
#  define AGXBUILD_STR "AGXBUILD unstamped - -"
#  define AGXBUILD_H3C "unstamped"
#endif
extern "C" const char g_scenes_build_stamp[] = AGXBUILD_STR " h3c=" AGXBUILD_H3C " scenes";   // verify-pkg.sh reads this string back from the exe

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

template <class T> static void rel(T *&p) { if (p) { p->Release(); p = nullptr; } }
#define CHK(what, hr) do { HRESULT h_ = (hr); if (FAILED(h_)) { printf("  FAIL %s: hr=0x%08lx\n", what, (unsigned long)h_); return 2; } } while (0)

#include "scenes_def.h"

// ---------------------------------------------------------------------------------------------------------------------------------------------------------------

struct Img { int w = 0, h = 0; std::vector<uint8_t> px; };

static bool save_rgba(const std::string &path, const Img &im)
{
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) return false;
    uint32_t hd[2] = { (uint32_t)im.w, (uint32_t)im.h };
    fwrite(hd, 4, 2, f); fwrite(im.px.data(), 1, im.px.size(), f); fclose(f);
    return true;
}
static bool load_rgba(const std::string &path, Img &im)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    uint32_t hd[2];
    if (fread(hd, 4, 2, f) != 2) { fclose(f); return false; }
    im.w = (int)hd[0]; im.h = (int)hd[1]; im.px.resize((size_t)im.w * im.h * 4);
    bool ok = fread(im.px.data(), 1, im.px.size(), f) == im.px.size();
    fclose(f);
    return ok;
}
static void save_ppm(const std::string &path, const Img &im)
{
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", im.w, im.h);
    for (size_t i = 0; i < (size_t)im.w * im.h; i++) fwrite(&im.px[4 * i], 1, 3, f);
    fclose(f);
}

static bool differs(const uint8_t *a, const uint8_t *b, int tol)
{
    for (int i = 0; i < 4; i++) if (abs((int)a[i] - (int)b[i]) > tol) return true;
    return false;
}

// 0 = same picture; returns the number of hard and edge mismatches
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

static DXGI_FORMAT idxfmt(const Scene &s) { return s.idx32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT; }

static ID3D12Resource *make_buf(ID3D12Device *dev, D3D12_HEAP_TYPE ht, UINT64 size, D3D12_RESOURCE_STATES st)
{
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = ht; hp.CreationNodeMask = hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = size; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *r = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, __uuidof(ID3D12Resource), (void **)&r))) return nullptr;
    return r;
}

// INTEGRATION.md 102: the ExecuteIndirect objects of the ind_* scenes (made once, ind_prepare)
static ID3D12CommandSignature *g_sig_draw, *g_sig_drawidx, *g_sig_disp;
static ID3D12Resource *g_indargs;                 // upload heap, 32 bytes per draw (64 draws)
static int ind_prepare(ID3D12Device *dev, const Scene &s);

// GetTickCount64, not QueryPerformanceCounter: in this guest QPC runs about 15 times too slow (a 0.3 s call measured 4.5 s), so every fps figure taken with QPC is wrong
static double now_s() { return (double)GetTickCount64() / 1000.0; }

// SECS6 (SECS6-DESIGN 4.1): --self-vb makes rsecprobe set AGXUMD_SECPROBE_VB0 to its own vertex buffer's GPU VA before it records: the knob-path control, it must draw the reference triangle
static bool g_selfvb = false;

// runs one scene; returns 0 and the picture, or non-zero when something failed (message printed)
static int run_scene(ID3D12Device *dev, ID3D12CommandQueue *queue, const Scene &s, Img &out, double &secs)
{
    const D3D12_HEAP_PROPERTIES defhp = { D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = (UINT64)s.w; rd.Height = (UINT)s.h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = s.fmt ? s.fmt : DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv = {};
    cv.Format = rd.Format; memcpy(cv.Color, s.clear, sizeof cv.Color);
    ID3D12Resource *vba = nullptr, *off = nullptr, *rt = nullptr, *zbuf = nullptr, *rb = nullptr, *vb = nullptr, *ib = nullptr, *cb = nullptr, *tex = nullptr, *texup = nullptr;
    const int nrt = s.nrt > 1 ? s.nrt : 1;     // CAPTURE-G-GEN 10: render targets 1.. of a several-target scene (mrt[k - 1]), each read back behind target 0's footprint
    ID3D12Resource *mrt[7] = {};
    if (s.indirect && ind_prepare(dev, s) != 0) return 2;          // INTEGRATION.md 102
    ID3D12DescriptorHeap *rtvh = nullptr, *dsvh = nullptr, *srvh = nullptr, *smph = nullptr;
    ID3D12RootSignature *rsig = nullptr;
    ID3D12PipelineState *pso = nullptr, *pso2 = nullptr, *psoa = nullptr;
    ID3D12Fence *fence = nullptr;
    std::vector<ID3D12CommandAllocator *> alloc;
    std::vector<ID3D12GraphicsCommandList *> cls;
    int rc = 2;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    ID3D12Resource *hold = nullptr;          // F6FIX.md Q3: made first, so it takes the layout VA (DWM's 3456x2234 surface)
    if (s.hold_w > 0) {
        D3D12_RESOURCE_DESC hd = rd; hd.Width = (UINT64)s.hold_w; hd.Height = (UINT)s.hold_h; hd.Format = s.src_fmt;
        D3D12_CLEAR_VALUE hcv = {}; hcv.Format = hd.Format; memcpy(hcv.Color, s.src_clear, sizeof hcv.Color);
        CHK("CreateCommittedResource holder target", dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &hd, D3D12_RESOURCE_STATE_RENDER_TARGET, &hcv, __uuidof(ID3D12Resource), (void **)&hold));
    }
    CHK("CreateCommittedResource render target", dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, __uuidof(ID3D12Resource), (void **)&rt));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    UINT rows = 0; UINT64 rowbytes = 0, total = 0;
    dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &rows, &rowbytes, &total);
    const UINT64 rbstride = (total + 0xffffu) & ~(UINT64)0xffffu;    // CAPTURE-G-GEN 10: target k's footprint at k * rbstride (a placement offset is 512-aligned)
    rb = make_buf(dev, D3D12_HEAP_TYPE_READBACK, rbstride * (UINT64)nrt, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!rb) { printf("  FAIL readback buffer\n"); return 2; }
    for (int k = 1; k < nrt; k++) {
        D3D12_CLEAR_VALUE mcv = cv;
        mrt_clear(s, k, mcv.Color);
        CHK("CreateCommittedResource render target k", dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, &mcv, __uuidof(ID3D12Resource), (void **)&mrt[k - 1]));
    }
    D3D12_DESCRIPTOR_HEAP_DESC dh = {};
    dh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; dh.NumDescriptors = 2 + 7;
    CHK("RTV heap", dev->CreateDescriptorHeap(&dh, __uuidof(ID3D12DescriptorHeap), (void **)&rtvh));
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvh->GetCPUDescriptorHandleForHeapStart();
    dev->CreateRenderTargetView(rt, nullptr, rtv);
    D3D12_CPU_DESCRIPTOR_HANDLE rtva = rtv; rtva.ptr += dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[8] = { rtv };     // CAPTURE-G-GEN 10: the views of a several-target scene (descriptors 2..8 of the heap)
    for (int k = 1; k < nrt; k++) {
        rtvs[k] = rtv; rtvs[k].ptr += (SIZE_T)(1 + k) * dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        dev->CreateRenderTargetView(mrt[k - 1], nullptr, rtvs[k]);
    }
    if (s.compose) {                       // the offscreen render target (the "other process's" window), same size as the scene
        D3D12_RESOURCE_DESC od = rd; od.Format = s.src_fmt;
        if (s.src_w > 0) { od.Width = (UINT64)s.src_w; od.Height = (UINT)s.src_h; }      // F6FIX.md Q3
        D3D12_CLEAR_VALUE ocv = {}; ocv.Format = od.Format; memcpy(ocv.Color, s.src_clear, sizeof ocv.Color);
        { LinrtScope keep(s.linrt && s.src_compressed, "0");      // DWMHANG.md Q3: the LinearRT 1 shape (a compressed source under a linear primary)
          CHK("CreateCommittedResource offscreen target", dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &od, D3D12_RESOURCE_STATE_RENDER_TARGET, &ocv, __uuidof(ID3D12Resource), (void **)&off)); }
        dev->CreateRenderTargetView(off, nullptr, rtva);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE rtvh8 = rtv; rtvh8.ptr += (SIZE_T)8 * dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    if (hold) dev->CreateRenderTargetView(hold, nullptr, rtvh8);     // F6FIX.md Q3: the last descriptor (a several-target scene uses 2..1+nrt)
    if (s.compose) {
        vba = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, s.src_verts.size() * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!vba) { printf("  FAIL vertex buffer A\n"); return 2; }
        void *pa = nullptr; D3D12_RANGE nr = { 0, 0 };
        CHK("Map vba", vba->Map(0, &nr, &pa)); memcpy(pa, s.src_verts.data(), s.src_verts.size() * 4); vba->Unmap(0, nullptr);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = {};
    if (s.depth) {
        D3D12_RESOURCE_DESC zd = rd;
        zd.Format = s.zfmt ? s.zfmt : DXGI_FORMAT_D32_FLOAT; zd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE zcv = {};
        zcv.Format = zd.Format; zcv.DepthStencil.Depth = 1.0f; zcv.DepthStencil.Stencil = s.sclear;
        CHK("depth buffer", dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &zd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &zcv, __uuidof(ID3D12Resource), (void **)&zbuf));
        D3D12_DESCRIPTOR_HEAP_DESC dd = {};
        dd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; dd.NumDescriptors = 1;
        CHK("DSV heap", dev->CreateDescriptorHeap(&dd, __uuidof(ID3D12DescriptorHeap), (void **)&dsvh));
        dsv = dsvh->GetCPUDescriptorHandleForHeapStart();
        D3D12_DEPTH_STENCIL_VIEW_DESC dvd = {};
        dvd.Format = zd.Format; dvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dev->CreateDepthStencilView(zbuf, &dvd, dsv);
    }
    D3D12_RANGE none0 = { 0, 0 };
    const size_t vbbytes = s.vbsize > s.verts.size() * 4 ? (size_t)s.vbsize : s.verts.size() * 4;   // D3D11-PATH D.27: zeros behind the vertices
    vb = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, vbbytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!vb) { printf("  FAIL vertex buffer\n"); return 2; }
    { void *p = nullptr; CHK("Map vb", vb->Map(0, &none0, &p)); memset(p, 0, vbbytes); memcpy(p, s.verts.data(), s.verts.size() * 4); vb->Unmap(0, nullptr); }
    D3D12_VERTEX_BUFFER_VIEW vbv = { vb->GetGPUVirtualAddress(), (UINT)vbbytes, (UINT)s.stride };
    if (g_selfvb && !strcmp(s.name, "rsecprobe")) { char hex[32]; snprintf(hex, sizeof hex, "0x%llx", (unsigned long long)vb->GetGPUVirtualAddress()); SetEnvironmentVariableA("AGXUMD_SECPROBE_VB0", hex); printf("  RSECPROBE: --self-vb: AGXUMD_SECPROBE_VB0=%s\n", hex); }
    D3D12_INDEX_BUFFER_VIEW ibv = {};
    if (!s.idx.empty()) {
        size_t isz = s.idx.size() * (s.idx32 ? 4 : 2);
        ib = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, isz, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!ib) { printf("  FAIL index buffer\n"); return 2; }
        void *p = nullptr;
        CHK("Map ib", ib->Map(0, &none0, &p));
        if (s.idx32) memcpy(p, s.idx.data(), isz);
        else for (size_t i = 0; i < s.idx.size(); i++) ((uint16_t *)p)[i] = (uint16_t)s.idx[i];
        ib->Unmap(0, nullptr);
        ibv.BufferLocation = ib->GetGPUVirtualAddress(); ibv.SizeInBytes = (UINT)isz; ibv.Format = idxfmt(s);
    }
    if (!s.cbs.empty()) {
        size_t slots = s.cbs.size() / 4;
        cb = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, s.cboff + slots * 256, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!cb) { printf("  FAIL constant buffer\n"); return 2; }
        uint8_t *p = nullptr;
        CHK("Map cb", cb->Map(0, &none0, (void **)&p));
        memset(p, 0, s.cboff + slots * 256);
        if (s.cbraw) memcpy(p + s.cboff, s.cbs.data(), s.cbs.size() * 4);      // P9HANG.md: one float4 array
        else for (size_t i = 0; i < slots; i++) memcpy(p + s.cboff + 256 * i, &s.cbs[4 * i], 16);
        cb->Unmap(0, nullptr);
    }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT tfp = {}, tfp2 = {};
    // one texture of kind k (2 = 2x2 colours, 3 = solid green 4x4, 4 = the 4x4 test image, 8 = 8x8 checker) with its upload buffer, its SRV at slot `slot` of the SRV heap
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> subfp;     // INTEGRATION.md 100: the footprints of every subresource of a sub-range scene's texture
    auto make_tex = [&](int k, ID3D12Resource *&t, ID3D12Resource *&up, D3D12_PLACED_SUBRESOURCE_FOOTPRINT &fpo, UINT slot) -> int {
        D3D12_RESOURCE_DESC td = {};
        if (s.tmips > 1 || s.tslices > 1) {     // INTEGRATION.md 100: 16x16 x tmips levels or 8x8 x tslices slices, each subresource solid; the SRV names the scene's sub-range
            const UINT nsub = s.tmips > 1 ? (UINT)s.tmips : (UINT)s.tslices;
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = s.tmips > 1 ? 16 : 8; td.Height = (UINT)td.Width; td.DepthOrArraySize = (UINT16)(s.tslices > 1 ? s.tslices : 1);
            td.MipLevels = (UINT16)(s.tmips > 1 ? s.tmips : 1); td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            CHK("texture", dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void **)&t));
            std::vector<UINT> rows(nsub); std::vector<UINT64> rowb(nsub); UINT64 tt = 0;
            subfp.resize(nsub);
            dev->GetCopyableFootprints(&td, 0, nsub, 0, subfp.data(), rows.data(), rowb.data(), &tt);
            up = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, tt, D3D12_RESOURCE_STATE_GENERIC_READ);
            if (!up) { printf("  FAIL texture upload buffer\n"); return 2; }
            uint8_t *p = nullptr;
            CHK("Map texup", up->Map(0, &none0, (void **)&p));
            memset(p, 0, (size_t)tt);
            for (UINT i = 0; i < nsub; i++)
                for (UINT y = 0; y < subfp[i].Footprint.Height; y++)
                    for (UINT x = 0; x < subfp[i].Footprint.Width; x++) sub_colour((int)i, p + subfp[i].Offset + (size_t)y * subfp[i].Footprint.RowPitch + (size_t)x * 4);
            up->Unmap(0, nullptr);
            fpo = subfp[0];
            D3D12_SHADER_RESOURCE_VIEW_DESC srvd = {};
            srvd.Format = td.Format; srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (s.tslices > 1) {
                srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY; srvd.Texture2DArray.MipLevels = 1; srvd.Texture2DArray.FirstArraySlice = (UINT)s.vslice; srvd.Texture2DArray.ArraySize = (UINT)s.vslices;
            } else {
                srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; srvd.Texture2D.MostDetailedMip = (UINT)s.vmip; srvd.Texture2D.MipLevels = (UINT)s.vmips;
            }
            D3D12_CPU_DESCRIPTOR_HANDLE h = srvh->GetCPUDescriptorHandleForHeapStart();
            h.ptr += (SIZE_T)slot * dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            dev->CreateShaderResourceView(t, &srvd, h);
            return 0;
        }
        int tw = 0, th = 0;
        tex_dims(k, tw, th);
        const int tdim = tw;
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = (UINT64)tw; td.Height = (UINT)th; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = s.texfmt ? s.texfmt : DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        if (s.rttex && slot == 0) td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;   // D.24 upload_rt: a render-target texture filled by CopyTextureRegion
        CHK("texture", dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void **)&t));
        UINT tr = 0; UINT64 trb = 0, tt = 0;
        dev->GetCopyableFootprints(&td, 0, 1, 0, &fpo, &tr, &trb, &tt);
        up = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, tt, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!up) { printf("  FAIL texture upload buffer\n"); return 2; }
        uint8_t *p = nullptr;
        CHK("Map texup", up->Map(0, &none0, (void **)&p));
        memset(p, 0, (size_t)tt);
        static const uint8_t T2[4][4] = { { 255, 0, 0, 255 }, { 0, 255, 0, 255 }, { 0, 0, 255, 255 }, { 255, 255, 255, 255 } };
        if (k == 4 && fmt_block(td.Format)) {              // one 4x4 block
            if (td.Format == DXGI_FORMAT_BC1_UNORM) bc1_block(p + fpo.Offset); else bc3_block(p + fpo.Offset);
        } else if (k >= 1000 && fmt_block(td.Format)) {   // D3D11-PATH D.14: the block gradient (BC1)
            for (int by = 0; by < th / 4; by++)
                for (int bx = 0; bx < tw / 4; bx++)
                    big_bc1_block(tw / 4, th / 4, bx, by, p + fpo.Offset + (size_t)by * fpo.Footprint.RowPitch + (size_t)bx * 8);
        } else if (k >= 1000) {                            // D3D11-PATH D.14: the texel gradient
            for (int y = 0; y < th; y++)
                for (int x = 0; x < tw; x++)
                    big_texel(td.Format, tw, th, x, y, p + fpo.Offset + (size_t)y * fpo.Footprint.RowPitch + (size_t)x * 4);
        } else
        for (int y = 0; y < tdim; y++)
            for (int x = 0; x < tdim; x++) {
                uint8_t *q = p + fpo.Offset + (size_t)y * fpo.Footprint.RowPitch + (size_t)x * (k == 4 ? fmt_bytes(td.Format) : 4);
                if (k == 4) tex_image(td.Format, x, y, q);
                else if (k == 2) memcpy(q, T2[y * 2 + x], 4);
                else if (k == 9) memcpy(q, T2[3 - (y * 2 + x)], 4);       // the 2x2 image with the colours reversed (tex2launch's texture B)
                else if (k == 3) { static const uint8_t G[4] = { 0, 255, 0, 255 }; memcpy(q, G, 4); }
                else { static const uint8_t A[4] = { 255, 128, 0, 255 }, B[4] = { 0, 64, 255, 255 }; memcpy(q, ((x + y) & 1) ? B : A, 4); }
            }
        up->Unmap(0, nullptr);
        D3D12_SHADER_RESOURCE_VIEW_DESC srvd = {};
        srvd.Format = td.Format; srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srvd.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE h = srvh->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (SIZE_T)slot * dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        dev->CreateShaderResourceView(t, &srvd, h);
        return 0;
    };
    ID3D12Resource *tex2 = nullptr, *texup2 = nullptr;
    const bool bnd = !s.btex.empty();           // D.25: tables of 4 SRVs / 4 samplers at a per-draw place of the heaps btex / bsmp
    const UINT ntex = bnd ? 4u : s.tex2 ? 2u : 1u, nsmp = bnd ? 4u : s.sh == SH_TXL ? 0u : ntex;      // psload declares no sampler (its Load sampler is the driver's)
    std::vector<ID3D12Resource *> btr(s.btex.size(), nullptr), btu(s.btex.size(), nullptr);
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> btf(s.btex.size());
    if (s.tex) {
        D3D12_DESCRIPTOR_HEAP_DESC sd = {};
        sd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; sd.NumDescriptors = bnd ? (UINT)s.btex.size() : ntex + (s.nulltab ? 1u : 0u); sd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        CHK("SRV heap", dev->CreateDescriptorHeap(&sd, __uuidof(ID3D12DescriptorHeap), (void **)&srvh));
        if (s.compose) {                      // t0 = the offscreen render target, sampled in place
            D3D12_SHADER_RESOURCE_VIEW_DESC cvd = {};
            cvd.Format = s.src_fmt; cvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            cvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; cvd.Texture2D.MipLevels = 1;
            dev->CreateShaderResourceView(off, &cvd, srvh->GetCPUDescriptorHandleForHeapStart());
        } else if (bnd) {
            for (size_t i = 0; i < s.btex.size(); i++)
                if (make_tex(s.btex[i], btr[i], btu[i], btf[i], (UINT)i)) return 2;
        } else
        if (make_tex(s.tex, tex, texup, tfp, s.nulltab ? 1u : 0u)) return 2;
        if (s.tex2 && make_tex(s.tex2, tex2, texup2, tfp2, 1)) return 2;
        const UINT nsh = bnd ? (UINT)s.bsmp.size() : 2u;
        D3D12_DESCRIPTOR_HEAP_DESC pdh = {};
        pdh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER; pdh.NumDescriptors = nsh; pdh.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        CHK("sampler heap", dev->CreateDescriptorHeap(&pdh, __uuidof(ID3D12DescriptorHeap), (void **)&smph));
        for (UINT i = 0; i < nsh; i++) {
            D3D12_SAMPLER_DESC smd = {};
            smd.Filter = (bnd ? s.bsmp[i] != 0 : (i ? s.linear2 : s.linear)) ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
            smd.AddressU = smd.AddressV = smd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            smd.MaxAnisotropy = 1; smd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER; smd.MaxLOD = D3D12_FLOAT32_MAX;
            D3D12_CPU_DESCRIPTOR_HANDLE h = smph->GetCPUDescriptorHandleForHeapStart();
            h.ptr += (SIZE_T)i * dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            dev->CreateSampler(&smd, h);
        }
    }

    // root signature: [0] CBV b0 (SH_CB), or [0] SRV table [1] sampler table (SH_TX)
    D3D12_ROOT_PARAMETER rp[3] = {};
    D3D12_DESCRIPTOR_RANGE r0 = {}, r1 = {};
    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    if (s.sh == SH_CB || s.sh == SH_PC) {
        if (s.rootc) { rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[0].Constants.ShaderRegister = 0; rp[0].Constants.Num32BitValues = 4; rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX; }
        else { rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp[0].Descriptor.ShaderRegister = 0; rp[0].ShaderVisibility = s.sh == SH_PC ? D3D12_SHADER_VISIBILITY_PIXEL : D3D12_SHADER_VISIBILITY_VERTEX; }
        rsd.NumParameters = 1; rsd.pParameters = rp;
    } else if (s.sh == SH_TXL) {                // Load only: one SRV table, no sampler
        r0.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r0.NumDescriptors = 1; r0.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[0].DescriptorTable.NumDescriptorRanges = 1; rp[0].DescriptorTable.pDescriptorRanges = &r0; rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        rsd.NumParameters = 1; rsd.pParameters = rp;
    } else if ((s.sh == SH_TX || s.sh == SH_DK || s.sh == SH_TXA || s.sh == SH_TX2 || s.sh == SH_TXC || s.sh == SH_TB || s.sh == SH_TG || s.sh == SH_TXFL || s.sh == SH_TXNP || s.sh == SH_VM || s.sh == SH_TAR || sh_p9cb(s.sh) || s.sh == SH_K16 || s.sh == SH_K8 || s.sh == SH_K4 || s.sh == SH_K5 || s.sh == SH_K6 || s.sh == SH_K7 || s.sh == SH_K20 || s.sh == SH_K24 || s.sh == SH_K32)) {
        r0.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r0.NumDescriptors = ntex; r0.OffsetInDescriptorsFromTableStart = s.nulltab ? 1u : D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;   // nulltab: descriptor 0 of the table is never written
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[0].DescriptorTable.NumDescriptorRanges = 1; rp[0].DescriptorTable.pDescriptorRanges = &r0; rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        r1.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER; r1.NumDescriptors = nsmp; r1.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable.NumDescriptorRanges = 1; rp[1].DescriptorTable.pDescriptorRanges = &r1; rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        rsd.NumParameters = 2; rsd.pParameters = rp;
        if (sh_p9cb(s.sh)) {      // P9HANG.md / P9DWM.md: [2] the pixel CBV b0 (the taps)
            rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp[2].Descriptor.ShaderRegister = 0; rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            rsd.NumParameters = 3;
        }
    }
    ID3DBlob *rsblob = nullptr, *rserr = nullptr;
    CHK("SerializeRootSignature", D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsblob, &rserr));
    CHK("CreateRootSignature", dev->CreateRootSignature(0, rsblob->GetBufferPointer(), rsblob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void **)&rsig));

    // the vertex class of the generator: 48-byte stride, POSITION float4 @0, COLOR float4 @16, TEXCOORD float2 @32 (a shader reads the elements it declares)
    D3D12_INPUT_ELEMENT_DESC lay_vc[3] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 } };
    static D3D12_INPUT_ELEMENT_DESC lay_v4[5] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 28, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 36, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 48, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 } };
    static D3D12_INPUT_ELEMENT_DESC lay_svp[2] = {      // LINES.md: the position element named SV_POSITION (DWM)
        { "SV_POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 } };
    static D3D12_INPUT_ELEMENT_DESC lay_an[3] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 } };
    static D3D12_INPUT_ELEMENT_DESC lay_fl[4] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 28, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 44, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 } };
    static D3D12_INPUT_ELEMENT_DESC lay_np[3] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 } };
    static D3D12_INPUT_ELEMENT_DESC lay_si[2] = {          // D3D11-PATH D.14: scene vfmt_sint16
        { "POSITION", 0, DXGI_FORMAT_R16G16_SINT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R8G8B8A8_UINT, 0, 4, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 } };
    D3D12_INPUT_ELEMENT_DESC *lay_tx = lay_vc;
    static D3D12_INPUT_ELEMENT_DESC lay_dwm9[3] = {     // P9DWM.md: dwm's pass 9 vertex: 3 x float4 (stride 48); the names / indices of dwm9_vs's signature
        { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 } };
    static D3D12_INPUT_ELEMENT_DESC lay_vm[2] = {     // D3D11-PATH D.17 vmiss: lay_vc without COLOR
        { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 } };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = rsig;
    switch (s.sh) {
    case SH_VC: pd.VS = { g_vc_vs, sizeof g_vc_vs }; pd.PS = { g_vc_ps, sizeof g_vc_ps }; pd.InputLayout = { lay_vc, 3 }; break;
    case SH_PC: pd.VS = { g_vc_vs, sizeof g_vc_vs }; pd.PS = s.pstab == 2 ? D3D12_SHADER_BYTECODE{ g_lp_ps, sizeof g_lp_ps } : s.pstab ? D3D12_SHADER_BYTECODE{ g_pt_ps, sizeof g_pt_ps } : D3D12_SHADER_BYTECODE{ g_cb_ps, sizeof g_cb_ps }; pd.InputLayout = { lay_vc, 3 }; break;
    case SH_DUAL: pd.VS = { g_vc_vs, sizeof g_vc_vs }; pd.PS = { g_dual_ps, sizeof g_dual_ps }; pd.InputLayout = { lay_vc, 3 }; break;
    case SH_DA: pd.VS = { g_vc_vs, sizeof g_vc_vs }; pd.PS = { g_da_ps, sizeof g_da_ps }; pd.InputLayout = { lay_vc, 3 }; break;
    case SH_ZO: pd.VS = { g_vc_vs, sizeof g_vc_vs }; pd.PS = { g_zo_ps, sizeof g_zo_ps }; pd.InputLayout = { lay_vc, 3 }; break;
    case SH_DC: pd.VS = { g_vc_vs, sizeof g_vc_vs }; pd.PS = { g_dc_ps, sizeof g_dc_ps }; pd.InputLayout = { lay_vc, 3 }; break;
    case SH_FW: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_fw_ps, sizeof g_fw_ps }; pd.InputLayout = { lay_tx, 3 }; break;
    case SH_TB: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_tb_ps, sizeof g_tb_ps }; pd.InputLayout = { lay_tx, 3 }; break;
    case SH_TG: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_tg_ps, sizeof g_tg_ps }; pd.InputLayout = { lay_tx, 3 }; break;
    case SH_CB: pd.VS = { g_cb_vs, sizeof g_cb_vs }; pd.PS = { g_vc_ps, sizeof g_vc_ps }; pd.InputLayout = { lay_vc, 3 }; break;
    case SH_UV: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_uv_ps, sizeof g_uv_ps }; pd.InputLayout = { lay_vc, 3 }; break;
    case SH_TXA: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_txa_ps, sizeof g_txa_ps }; pd.InputLayout = { lay_vc, 3 }; break;
    case SH_TX: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_tx_ps, sizeof g_tx_ps }; pd.InputLayout = { lay_tx, 3 }; break;
    case SH_TXFL: pd.VS = { g_txfl_vs, sizeof g_txfl_vs }; pd.PS = { g_txfl_ps, sizeof g_txfl_ps }; pd.InputLayout = { lay_tx, 3 }; break;   // D3D11-PATH D.17
    case SH_TXNP: pd.VS = { g_txnp_vs, sizeof g_txnp_vs }; pd.PS = { g_txnp_ps, sizeof g_txnp_ps }; pd.InputLayout = { lay_tx, 3 }; break;
    case SH_KX8: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_kx8_ps, sizeof g_kx8_ps }; pd.InputLayout = { lay_tx, 3 }; break;   // P9HANG.md
    case SH_K16: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_k16_ps, sizeof g_k16_ps }; pd.InputLayout = { lay_tx, 3 }; break;
    case SH_K8: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_k8_ps, sizeof g_k8_ps }; pd.InputLayout = { lay_tx, 3 }; break;
    case SH_K4: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_k4_ps, sizeof g_k4_ps }; pd.InputLayout = { lay_tx, 3 }; break;   // P9HANG.md round 2
    case SH_K5: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_k5_ps, sizeof g_k5_ps }; pd.InputLayout = { lay_tx, 3 }; break;   // P9HANG.md round 2
    case SH_K6: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_k6_ps, sizeof g_k6_ps }; pd.InputLayout = { lay_tx, 3 }; break;   // P9HANG.md round 2
    case SH_K7: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_k7_ps, sizeof g_k7_ps }; pd.InputLayout = { lay_tx, 3 }; break;   // P9HANG.md round 2
    case SH_K20: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_k20_ps, sizeof g_k20_ps }; pd.InputLayout = { lay_tx, 3 }; break;   // P9HANG.md round 3
    case SH_K24: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_k24_ps, sizeof g_k24_ps }; pd.InputLayout = { lay_tx, 3 }; break;   // P9HANG.md round 3
    case SH_DWM9: pd.VS = { g_dwm9_vs, sizeof g_dwm9_vs }; pd.PS = { g_dwm9_ps, sizeof g_dwm9_ps }; pd.InputLayout = { lay_dwm9, 3 }; break;   // P9DWM.md
    case SH_BXVK: pd.VS = { g_kv_vs, sizeof g_kv_vs }; pd.PS = { g_dwm9_ps, sizeof g_dwm9_ps }; pd.InputLayout = { lay_tx, 3 }; break;   // P9HANG.md round 6
    case SH_BXPK: pd.VS = { g_dwm9_vs, sizeof g_dwm9_vs }; pd.PS = { g_kxd_ps, sizeof g_kxd_ps }; pd.InputLayout = { lay_dwm9, 3 }; break;
    case SH_BXNV: pd.VS = { g_dwm9_vs, sizeof g_dwm9_vs }; pd.PS = { g_dwm9nv_ps, sizeof g_dwm9nv_ps }; pd.InputLayout = { lay_dwm9, 3 }; break;
    case SH_DWM9LIT: pd.VS = { g_dwm9_vs, sizeof g_dwm9_vs }; pd.PS = { g_dwm9lit_ps, sizeof g_dwm9lit_ps }; pd.InputLayout = { lay_dwm9, 3 }; break;   // INTEGRATION 161
    case SH_BXNC: pd.VS = { g_dwm9_vs, sizeof g_dwm9_vs }; pd.PS = { g_dwm9nc_ps, sizeof g_dwm9nc_ps }; pd.InputLayout = { lay_dwm9, 3 }; break;
    case SH_K32: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_k32_ps, sizeof g_k32_ps }; pd.InputLayout = { lay_tx, 3 }; break;   // P9HANG.md round 3
    case SH_TAR: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_tar_ps, sizeof g_tar_ps }; pd.InputLayout = { lay_tx, 3 }; break;
    case SH_VM: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_vm_ps, sizeof g_vm_ps }; pd.InputLayout = { lay_vm, 2 }; break;      // no COLOR element: the shader's COLOR reads 0, 0, 0, w
    case SH_DK: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_dwk_ps, sizeof g_dwk_ps }; pd.InputLayout = { lay_tx, 3 }; break;
    case SH_TX2: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_tx2_ps, sizeof g_tx2_ps }; pd.InputLayout = { lay_tx, 3 }; break;
    case SH_TXC: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_txc_ps, sizeof g_txc_ps }; pd.InputLayout = { lay_tx, 3 }; break;
    case SH_TXL: pd.VS = { g_tx_vs, sizeof g_tx_vs }; pd.PS = { g_txl_ps, sizeof g_txl_ps }; pd.InputLayout = { lay_tx, 3 }; break;
    case SH_V4: pd.VS = { g_v4_vs, sizeof g_v4_vs }; pd.PS = { g_v4_ps, sizeof g_v4_ps }; pd.InputLayout = { lay_v4, 5 }; break;
    case SH_FL: pd.VS = { g_fl_vs, sizeof g_fl_vs }; pd.PS = { g_fl_ps, sizeof g_fl_ps }; pd.InputLayout = { lay_fl, 4 }; break;
    case SH_NP: pd.VS = { g_np_vs, sizeof g_np_vs }; pd.PS = { g_np_ps, sizeof g_np_ps }; pd.InputLayout = { lay_np, 3 }; break;
    case SH_AN: pd.VS = { g_an_vs, sizeof g_an_vs }; pd.PS = { g_vc_ps, sizeof g_vc_ps }; pd.InputLayout = { lay_an, 3 }; break;
    case SH_SVP: pd.VS = { g_svp_vs, sizeof g_svp_vs }; pd.PS = { g_vc_ps, sizeof g_vc_ps }; pd.InputLayout = { lay_svp, 2 }; break;   // LINES.md
    case SH_SI: pd.VS = { g_si_vs, sizeof g_si_vs }; pd.PS = { g_vc_ps, sizeof g_vc_ps }; pd.InputLayout = { lay_si, 2 }; break;
    case SH_MRT: pd.VS = { g_vc_vs, sizeof g_vc_vs }; pd.InputLayout = { lay_vc, 3 };
        pd.PS = nrt == 2 ? D3D12_SHADER_BYTECODE{ g_mrt2_ps, sizeof g_mrt2_ps } : nrt == 3 ? D3D12_SHADER_BYTECODE{ g_mrt3_ps, sizeof g_mrt3_ps } : nrt == 4 ? D3D12_SHADER_BYTECODE{ g_mrt4_ps, sizeof g_mrt4_ps } : D3D12_SHADER_BYTECODE{ g_mrt8_ps, sizeof g_mrt8_ps };
        break;
    }
    D3D12_RENDER_TARGET_BLEND_DESC &bl = pd.BlendState.RenderTarget[0];
    {
        const BlendDef &bd = g_bl[s.bl];
        bl.RenderTargetWriteMask = bd.mask;
        bl.BlendEnable = bd.enable;
        bl.SrcBlend = bd.src; bl.DestBlend = bd.dst; bl.BlendOp = bd.op;
        bl.SrcBlendAlpha = bd.srca; bl.DestBlendAlpha = bd.dsta; bl.BlendOpAlpha = bd.opa;
    }
    bl.LogicOp = D3D12_LOGIC_OP_NOOP;
    pd.SampleMask = 0xffffffffu;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; pd.RasterizerState.DepthClipEnable = TRUE;
    if (s.depth) {
        pd.DepthStencilState.DepthEnable = TRUE; pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL; pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        pd.DSVFormat = s.zfmt ? s.zfmt : DXGI_FORMAT_D32_FLOAT;
    }
    auto set_stencil = [&](int which) {   // CAPTURE-G-GEN 9: the stencil families (scenes_def.h stencil_def)
        if (!s.stencil) return;
        StencilDef sd = stencil_def(s.stencil, which);
        D3D12_DEPTH_STENCIL_DESC &z = pd.DepthStencilState;
        z.DepthEnable = sd.depth_enable; z.DepthFunc = (D3D12_COMPARISON_FUNC)sd.depth_func; z.StencilEnable = sd.stencil_enable;
        z.StencilReadMask = sd.rmask; z.StencilWriteMask = sd.wmask;
        z.FrontFace = { (D3D12_STENCIL_OP)sd.fail[0], (D3D12_STENCIL_OP)sd.dfail[0], (D3D12_STENCIL_OP)sd.pass[0], (D3D12_COMPARISON_FUNC)sd.func[0] };
        z.BackFace = { (D3D12_STENCIL_OP)sd.fail[1], (D3D12_STENCIL_OP)sd.dfail[1], (D3D12_STENCIL_OP)sd.pass[1], (D3D12_COMPARISON_FUNC)sd.func[1] };
    };
    set_stencil(0);
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = rd.Format; pd.SampleDesc.Count = 1;
    if (nrt > 1) {
        pd.NumRenderTargets = (UINT)nrt;
        for (int k = 1; k < nrt; k++) { pd.RTVFormats[k] = rd.Format; pd.BlendState.RenderTarget[k] = pd.BlendState.RenderTarget[0]; }
    }
    for (int r = 0; r < s.churn; r++) {   // D3D11-PATH D.17 pso_churn: 40 live pipelines of distinct strides (an extra R32_FLOAT element no shader reads), then all released; then the scene's own
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pc = pd;
        D3D12_INPUT_ELEMENT_DESC le[4] = { lay_vc[0], lay_vc[1], lay_vc[2], { "BLENDWEIGHT", 0, DXGI_FORMAT_R32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 } };
        ID3D12PipelineState *live[40] = {};
        pc.InputLayout = { le, 4 };
        for (int i = 0; i < 40; i++) {
            le[3].AlignedByteOffset = 48 + 4 * i;
            CHK("CreateGraphicsPipelineState (churn)", dev->CreateGraphicsPipelineState(&pc, __uuidof(ID3D12PipelineState), (void **)&live[i]));
        }
        for (int i = 0; i < 40; i++) rel(live[i]);
    }
    CHK("CreateGraphicsPipelineState", dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso));
    ID3D12PipelineState *psol = nullptr;     // LINES.md: the base pipeline of topology type LINE for the scene's line draws
    for (const Draw &dr : s.draws)
        if ((dr.topo == 2 || dr.topo == 3) && !psol) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pl = pd;
            pl.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
            CHK("CreateGraphicsPipelineState (line)", dev->CreateGraphicsPipelineState(&pl, __uuidof(ID3D12PipelineState), (void **)&psol));
        }
    std::vector<ID3D12PipelineState *> pvs;      // D.24: Scene::pv
    for (const PsoVar &v : s.pv) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pv = pd;
        switch (v.set) {
        case PV_VC: pv.VS = { g_vc_vs, sizeof g_vc_vs }; pv.PS = { g_vc_ps, sizeof g_vc_ps }; break;
        case PV_VC2: pv.VS = { g_vc_vs, sizeof g_vc_vs }; pv.PS = { g_vc2_ps, sizeof g_vc2_ps }; break;
        case PV_TX: pv.VS = { g_tx_vs, sizeof g_tx_vs }; pv.PS = { g_tx_ps, sizeof g_tx_ps }; break;
        case PV_UV: pv.VS = { g_tx_vs, sizeof g_tx_vs }; pv.PS = { g_uv_ps, sizeof g_uv_ps }; break;
        case PV_TXA: pv.VS = { g_tx_vs, sizeof g_tx_vs }; pv.PS = { g_txa_ps, sizeof g_txa_ps }; break;
        case PV_TX2: pv.VS = { g_tx_vs, sizeof g_tx_vs }; pv.PS = { g_tx2_ps, sizeof g_tx2_ps }; break;
        case PV_T3: pv.VS = { g_tx_vs, sizeof g_tx_vs }; pv.PS = { g_t3_ps, sizeof g_t3_ps }; break;
        case PV_MASK: pv.VS = { g_tx_vs, sizeof g_tx_vs }; pv.PS = { g_mask_ps, sizeof g_mask_ps }; break;
        default: pv.VS = { g_tx_vs, sizeof g_tx_vs }; pv.PS = { g_dwk_ps, sizeof g_dwk_ps }; break;
        }
        pv.InputLayout = { lay_vc, 3 };
        const BlendDef &vb = g_bl[v.bl];
        D3D12_RENDER_TARGET_BLEND_DESC &b = pv.BlendState.RenderTarget[0];
        b.RenderTargetWriteMask = vb.mask; b.BlendEnable = vb.enable; b.SrcBlend = vb.src; b.DestBlend = vb.dst; b.BlendOp = vb.op; b.SrcBlendAlpha = vb.srca; b.DestBlendAlpha = vb.dsta; b.BlendOpAlpha = vb.opa;
        ID3D12PipelineState *ps = nullptr;
        CHK("CreateGraphicsPipelineState (pv)", dev->CreateGraphicsPipelineState(&pv, __uuidof(ID3D12PipelineState), (void **)&ps));
        pvs.push_back(ps);
    }
    if (s.cull2 || s.ps2 || s.stencil) { if (s.cull2) pd.RasterizerState.CullMode = D3D12_CULL_MODE_BACK; if (s.ps2) pd.PS = { g_vc2_ps, sizeof g_vc2_ps }; set_stencil(1); CHK("CreateGraphicsPipelineState 2", dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso2)); }

    if (s.compose) {                       // pass A: the vertex-colour triangle into the offscreen target (SH_VC pipeline, no blend, RTV format src_fmt)
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pa = pd;
        pa.VS = { g_vc_vs, sizeof g_vc_vs }; pa.PS = { g_vc_ps, sizeof g_vc_ps }; pa.InputLayout = { lay_vc, 3 };
        pa.BlendState = {}; pa.BlendState.RenderTarget[0] = { FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, 15 };
        pa.RTVFormats[0] = s.src_fmt;
        CHK("CreateGraphicsPipelineState A", dev->CreateGraphicsPipelineState(&pa, __uuidof(ID3D12PipelineState), (void **)&psoa));
    }
    const int ring = 3;
    alloc.resize((size_t)ring * s.lists);
    cls.resize((size_t)ring * s.lists);
    for (size_t i = 0; i < alloc.size(); i++) {
        CHK("CreateCommandAllocator", dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&alloc[i]));
        CHK("CreateCommandList", dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[i], pso, __uuidof(ID3D12GraphicsCommandList), (void **)&cls[i]));
        CHK("Close (initial)", cls[i]->Close());
    }
    CHK("CreateFence", dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence));

    D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)s.w, (float)s.h, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, s.w, s.h };
    double t0 = now_s();
    for (int f = 0; f < s.frames; f++) {
        int slot = f % ring;
        if (f >= ring) {                         // the slot's previous frame (f - ring) is value f - ring + 1
            UINT64 need = (UINT64)(f - ring + 1);
            if (fence->GetCompletedValue() < need) {
                CHK("SetEventOnCompletion", fence->SetEventOnCompletion(need, ev));
                if (WaitForSingleObject(ev, 30000) != WAIT_OBJECT_0) { printf("  FAIL fence wait timed out (frame %d)\n", f); goto done; }
            }
        }
        std::vector<ID3D12CommandList *> sub;
        for (int l = 0; l < s.lists; l++) {
            ID3D12CommandAllocator *a = alloc[(size_t)slot * s.lists + l];
            ID3D12GraphicsCommandList *cl = cls[(size_t)slot * s.lists + l];
            CHK("allocator Reset", a->Reset());
            CHK("list Reset", cl->Reset(a, pso));
            if (s.compose && l == 0) {
                D3D12_RESOURCE_BARRIER ab = {};
                ab.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; ab.Transition.pResource = off; ab.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                if (f > 0) { ab.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE; ab.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET; cl->ResourceBarrier(1, &ab); }
                cl->SetPipelineState(psoa);
                cl->SetGraphicsRootSignature(rsig);
                D3D12_VERTEX_BUFFER_VIEW vbvh = { vba->GetGPUVirtualAddress(), (UINT)(s.src_verts.size() * 4), (UINT)s.stride };
                if (hold) {                     // F6FIX.md Q3: pass 0 = the holder surface (its own pass: another target)
                    D3D12_VIEWPORT hvp = { 0.0f, 0.0f, (float)s.hold_w, (float)s.hold_h, 0.0f, 1.0f };
                    D3D12_RECT hsc = { 0, 0, s.hold_w, s.hold_h };
                    cl->RSSetViewports(1, &hvp);
                    cl->RSSetScissorRects(1, &hsc);
                    cl->OMSetRenderTargets(1, &rtvh8, FALSE, nullptr);
                    cl->ClearRenderTargetView(rtvh8, s.src_clear, 0, nullptr);
                    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    cl->IASetVertexBuffers(0, 1, &vbvh);
                    cl->DrawInstanced((UINT)(s.src_verts.size() / (s.stride / 4)), 1, 0, 0);
                }
                D3D12_VIEWPORT avp = { 0.0f, 0.0f, (float)(s.src_w > 0 ? s.src_w : s.w), (float)(s.src_h > 0 ? s.src_h : s.h), 0.0f, 1.0f };
                D3D12_RECT asc = { 0, 0, s.src_w > 0 ? s.src_w : s.w, s.src_h > 0 ? s.src_h : s.h };
                cl->RSSetViewports(1, &avp);
                cl->RSSetScissorRects(1, &asc);
                cl->OMSetRenderTargets(1, &rtva, FALSE, nullptr);
                cl->ClearRenderTargetView(rtva, src_clear_of(s, f, s.frames), 0, nullptr);
                cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                D3D12_VERTEX_BUFFER_VIEW vbva = { vba->GetGPUVirtualAddress(), (UINT)(s.src_verts.size() * 4), (UINT)s.stride };
                cl->IASetVertexBuffers(0, 1, &vbva);
                cl->DrawInstanced(s.pre8 ? 3u : (UINT)(s.src_verts.size() / (s.stride / 4)), 1, 0, 0);     // P9DWM.md: vertices 3..5 are pass 8's
                ab.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; ab.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE; cl->ResourceBarrier(1, &ab);
                cl->SetPipelineState(pso);
            }
            if (l == 0 && s.tex && !s.compose && bnd && f == 0) {      // D.25: the textures of the heap
                D3D12_TEXTURE_COPY_LOCATION td = {}, ts = {};
                D3D12_RESOURCE_BARRIER tb = {};
                td.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; ts.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; tb.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                for (size_t i = 0; i < btr.size(); i++) {
                    td.pResource = btr[i]; ts.pResource = btu[i]; ts.PlacedFootprint = btf[i];
                    cl->CopyTextureRegion(&td, 0, 0, 0, &ts, nullptr);
                    tb.Transition.pResource = btr[i];
                    cl->ResourceBarrier(1, &tb);
                }
            } else
            if (l == 0 && s.tex && !s.compose && !bnd) {
                D3D12_TEXTURE_COPY_LOCATION td = {}, ts = {};
                td.pResource = tex; td.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                ts.pResource = texup; ts.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; ts.PlacedFootprint = tfp;
                if (f == 0) {
                    if (subfp.size() > 1)       // INTEGRATION.md 100: every subresource
                        for (UINT i = 0; i < (UINT)subfp.size(); i++) { td.SubresourceIndex = i; ts.PlacedFootprint = subfp[i]; cl->CopyTextureRegion(&td, 0, 0, 0, &ts, nullptr); }
                    else
                    cl->CopyTextureRegion(&td, 0, 0, 0, &ts, nullptr);
                    D3D12_RESOURCE_BARRIER tb = {};
                    tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; tb.Transition.pResource = tex; tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; tb.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                    cl->ResourceBarrier(1, &tb);
                    if (tex2) {
                        td.pResource = tex2; ts.pResource = texup2; ts.PlacedFootprint = tfp2;
                        cl->CopyTextureRegion(&td, 0, 0, 0, &ts, nullptr);
                        tb.Transition.pResource = tex2;
                        cl->ResourceBarrier(1, &tb);
                    }

                }
            }
            if (s.tex) { ID3D12DescriptorHeap *hs[2] = { srvh, smph }; cl->SetDescriptorHeaps(2, hs); }
            cl->SetGraphicsRootSignature(rsig);
            if (s.tex) {
                cl->SetGraphicsRootDescriptorTable(0, srvh->GetGPUDescriptorHandleForHeapStart());
                if (nsmp)
                    cl->SetGraphicsRootDescriptorTable(1, smph->GetGPUDescriptorHandleForHeapStart());
            }
            cl->RSSetViewports(1, &vp);
            {   // P9DWM.md: the last list's scissor
                const D3D12_RECT dsc = { s.scis[0], s.scis[1], s.scis[2], s.scis[3] };
                cl->RSSetScissorRects(1, (s.scis[2] > 0 && l == s.lists - 1) ? &dsc : &sc);
            }
            cl->OMSetRenderTargets((UINT)nrt, rtvs, FALSE, s.depth ? &dsv : nullptr);
            if (l == 0 || s.clear_each) {
                cl->ClearRenderTargetView(rtv, s.clear, 0, nullptr);
                for (int k = 1; k < nrt; k++) { float mc[4]; mrt_clear(s, k, mc); cl->ClearRenderTargetView(rtvs[k], mc, 0, nullptr); }
                if (s.depth) cl->ClearDepthStencilView(dsv, s.sclr ? (D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL) : D3D12_CLEAR_FLAG_DEPTH, 1.0f, s.sclear, 0, nullptr);
                if (s.pre8 && l == 0 && !s.no8draw) {         // P9DWM.md: dwm's pass 8 into the target (vertices 3..5 of src_verts, the compose source's pipeline); the last list then loads it
                    D3D12_VERTEX_BUFFER_VIEW vb8 = { vba->GetGPUVirtualAddress(), (UINT)(s.src_verts.size() * 4), (UINT)s.stride };
                    cl->SetPipelineState(psoa);
                    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    cl->IASetVertexBuffers(0, 1, &vb8);
                    cl->DrawInstanced(3, 1, 3, 0);
                    cl->SetPipelineState(pso);
                }
            } else if (s.keep_stencil) {           // CAPTURE-G-GEN 10 stencil_load: colour and depth cleared, the stencil of the earlier list kept
                cl->ClearRenderTargetView(rtv, s.clear, 0, nullptr);
                if (s.depth) cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            }
            cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            if (s.bl == BL_CONST) cl->OMSetBlendFactor(g_blend_factor);
            cl->IASetVertexBuffers(0, 1, &vbv);
            if (ib) cl->IASetIndexBuffer(&ibv);
            int cur_topo = 4;
            for (size_t d = 0; d < s.draws.size(); d++) {
                if (draw_list(s, d) != l) continue;
                const Draw &dr = s.draws[d];
                const int topo = dr.topo ? dr.topo : 4;     // LINES.md
                if (topo != cur_topo) { cl->IASetPrimitiveTopology((D3D_PRIMITIVE_TOPOLOGY)topo); cur_topo = topo; }
                if (!pvs.empty()) cl->SetPipelineState(pvs[(size_t)dr.pso < pvs.size() ? (size_t)dr.pso : 0]);
                else if (s.cull2 || s.ps2 || s.stencil) cl->SetPipelineState(dr.pso ? pso2 : pso);
                else if (psol) cl->SetPipelineState((topo == 2 || topo == 3) ? psol : pso);
                if (s.stencil) cl->OMSetStencilRef(dr.sref);
                if (bnd && dr.tb >= 0) {                         // D.25: the draw's tables: SRVs from heap descriptor tb, samplers from sb
                    D3D12_GPU_DESCRIPTOR_HANDLE h = srvh->GetGPUDescriptorHandleForHeapStart(), hs = smph->GetGPUDescriptorHandleForHeapStart();
                    h.ptr += (UINT64)dr.tb * dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    hs.ptr += (UINT64)(dr.sb > 0 ? dr.sb : 0) * dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
                    cl->SetGraphicsRootDescriptorTable(0, h);
                    cl->SetGraphicsRootDescriptorTable(1, hs);
                }
                if (s.srvsel) {                                  // the draw's SRV: descriptor `cb` of the heap
                    D3D12_GPU_DESCRIPTOR_HANDLE h = srvh->GetGPUDescriptorHandleForHeapStart();
                    h.ptr += (UINT64)dr.cb * dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    cl->SetGraphicsRootDescriptorTable(0, h);
                }
                if (s.sh == SH_CB && s.rootc) {
                    const float *tv = &s.cbs[4 * dr.cb];
                    if (s.rootc == 2 && (dr.cb & 1)) { for (UINT k = 0; k < 4; k++) cl->SetGraphicsRoot32BitConstant(0, *(const UINT *)&tv[k], k); }
                    else cl->SetGraphicsRoot32BitConstants(0, 4, tv, 0);
                } else if (s.sh == SH_CB || s.sh == SH_PC) cl->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress() + s.cboff + 256ull * dr.cb);
                else if (sh_p9cb(s.sh)) cl->SetGraphicsRootConstantBufferView(2, cb->GetGPUVirtualAddress() + s.cboff);    // P9HANG.md / P9DWM.md
                if (s.indirect) cl->ExecuteIndirect(dr.indexed ? g_sig_drawidx : g_sig_draw, 1, g_indargs, 32ull * d, nullptr, 0);   // INTEGRATION.md 102
                else if (dr.indexed) cl->DrawIndexedInstanced(dr.count, dr.inst, dr.first, dr.base, 0);
                else cl->DrawInstanced(dr.count, dr.inst, dr.first, 0);
            }
            if (l == s.lists - 1 && f == s.frames - 1) {
                D3D12_RESOURCE_BARRIER br = {};
                br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; br.Transition.pResource = rt; br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                br.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; br.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                cl->ResourceBarrier(1, &br);
                D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
                dst.pResource = rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
                src.pResource = rt; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                for (int k = 1; k < nrt; k++) {
                    br.Transition.pResource = mrt[k - 1];
                    cl->ResourceBarrier(1, &br);
                    D3D12_TEXTURE_COPY_LOCATION dk = dst, sk = src;
                    dk.PlacedFootprint.Offset = fp.Offset + rbstride * (UINT64)k;
                    sk.pResource = mrt[k - 1];
                    cl->CopyTextureRegion(&dk, 0, 0, 0, &sk, nullptr);
                }
            }
            CHK("Close", cl->Close());
            sub.push_back(cl);
        }
        double te0 = now_s();
        if (s.split_exec) { for (auto *one : sub) { ID3D12CommandList *l1[1] = { one }; queue->ExecuteCommandLists(1, l1); } }
        else queue->ExecuteCommandLists((UINT)sub.size(), sub.data());
        double te1 = now_s();
        CHK("Signal", queue->Signal(fence, (UINT64)f + 1));
        if (f == 0 || te1 - te0 > 0.5) printf("  frame %d: ExecuteCommandLists %.3f s, Signal %.3f s\n", f, te1 - te0, now_s() - te1);
    }
    {
        UINT64 last = (UINT64)s.frames;
        if (fence->GetCompletedValue() < last) {
            CHK("SetEventOnCompletion", fence->SetEventOnCompletion(last, ev));
            if (WaitForSingleObject(ev, 60000) != WAIT_OBJECT_0) { printf("  FAIL final fence wait timed out\n"); goto done; }
        }
        secs = now_s() - t0;
        printf("  last fence reached after %.3f s\n", secs);
        HRESULT rr = dev->GetDeviceRemovedReason();
        if (FAILED(rr)) { printf("  FAIL device removed: 0x%08lx\n", (unsigned long)rr); rc = 3; goto done; }
        uint8_t *data = nullptr;
        D3D12_RANGE rng = { 0, (SIZE_T)(rbstride * (UINT64)nrt) };
        CHK("Map readback", rb->Map(0, &rng, (void **)&data));
        out.w = s.w * nrt; out.h = s.h; out.px.resize((size_t)out.w * s.h * 4);
        if (nrt > 1) {                     // CAPTURE-G-GEN 10: the targets side by side (RGBA8)
            for (int k = 0; k < nrt; k++)
                for (int y = 0; y < s.h; y++)
                    memcpy(&out.px[((size_t)y * out.w + (size_t)k * s.w) * 4], data + fp.Offset + rbstride * (UINT64)k + (size_t)y * fp.Footprint.RowPitch, (size_t)s.w * 4);
        } else if (!s.fmt || s.fmt == DXGI_FORMAT_R8G8B8A8_UNORM) {
            for (int y = 0; y < s.h; y++) memcpy(&out.px[(size_t)y * s.w * 4], data + fp.Offset + (size_t)y * fp.Footprint.RowPitch, (size_t)s.w * 4);
            if (getenv("D3D12SCENES_REREAD")) {
                // P9HANG.md round 3 (Q3): read the target a second time behind one more fence on the same queue; pixels that change = the first read saw the target before the GPU's
                // writes were visible (a readback / completion race), none changed = what the GPU wrote (a real rendering difference)
                D3D12_RANGE none0 = { 0, 0 };
                rb->Unmap(0, &none0);
                CHK("Signal reread", queue->Signal(fence, (UINT64)s.frames + 1));
                if (fence->GetCompletedValue() < (UINT64)s.frames + 1) {
                    CHK("SetEventOnCompletion reread", fence->SetEventOnCompletion((UINT64)s.frames + 1, ev));
                    if (WaitForSingleObject(ev, 60000) != WAIT_OBJECT_0) { printf("  FAIL reread fence wait timed out\n"); goto done; }
                }
                CHK("Map readback again", rb->Map(0, &rng, (void **)&data));
                long nd = 0;
                for (int y = 0; y < s.h; y++)
                    for (int x = 0; x < s.w; x++)
                        nd += memcmp(&out.px[((size_t)y * s.w + x) * 4], data + fp.Offset + (size_t)y * fp.Footprint.RowPitch + (size_t)x * 4, 4) != 0;
                printf("  reread behind a second fence: %ld px differ from the first read\n", nd);
            }
        } else {
            const int tb = fmt_bytes(s.fmt);
            for (int y = 0; y < s.h; y++)
                for (int x = 0; x < s.w; x++) fmt_to_rgba8(s.fmt, data + fp.Offset + (size_t)y * fp.Footprint.RowPitch + (size_t)x * tb, &out.px[((size_t)y * s.w + x) * 4]);
        }
        D3D12_RANGE none = { 0, 0 };
        rb->Unmap(0, &none);
        rc = 0;
    }
done:
    for (auto c : cls) rel(c);
    for (auto a : alloc) rel(a);
    for (auto *m : mrt) rel(m);
    for (ID3D12PipelineState *&q : pvs) rel(q);
    rel(fence); rel(psoa); rel(vba); rel(off); rel(hold); rel(pso2); rel(psol); rel(pso); rel(rsig); rel(smph); rel(srvh); rel(dsvh); rel(rtvh); rel(texup2); rel(tex2); rel(texup); rel(tex); for (auto *r : btr) rel(r); for (auto *r : btu) rel(r); rel(cb); rel(ib); rel(vb); rel(rb); rel(zbuf); rel(rt);
    CloseHandle(ev);
    return rc;
}


// ------------------------------------------------------------------------------------------------------------------------------------------------------------------
// compute scenes (COMPUTE.md section 5): a UAV buffer written by a compute dispatch and checked word by word on the CPU.  The check does not depend on a reference picture, so the same program runs on WARP
// (the check of the check) and on the adapter.  Forms: constants + root UAV (csadd), root CBV + root UAV (csaddcbv), constants + UAV table (csaddtbl), and two dispatches of one list, the second reading
// the first one's buffer through an SRV table (cspass2: transition barrier between, cspass2uav: UAV barrier, cspass2nb: none).
// ------------------------------------------------------------------------------------------------------------------------------------------------------------------
// csdiv / cstgatom (CAPTURE-G-COMPILER.md section 14) and csconsttab (section 15): the forms are in scenes_def.h; their CPU references:
static int32_t cs_tdiv(int32_t a, int32_t b) { return (a == INT32_MIN && b == -1) ? 0 : a / b; }      // C truncation = HLSL
static int32_t cs_trem(int32_t a, int32_t b) { return (a == INT32_MIN && b == -1) ? 0 : a % b; }
static uint32_t cs_div_want(uint32_t i)
{
    const uint32_t u = i * 0x9e3779b1u ^ 0x1000u; const int32_t s = (int32_t)u;
    const uint32_t r[16] = { u / 16, u % 16, (uint32_t)cs_tdiv(s, 16), (uint32_t)cs_trem(s, 16), u / 3, u % 3, (uint32_t)cs_tdiv(s, 3), (uint32_t)cs_trem(s, 3),
                             u / 7, u % 7, (uint32_t)cs_tdiv(s, 7), (uint32_t)cs_trem(s, 7), u / 14, (uint32_t)cs_tdiv(s, -7), (uint32_t)cs_trem(s, -16), (uint32_t)cs_tdiv(s, 641) };
    uint32_t h = r[0];
    for (int k = 1; k < 16; k++) h = h * 31 + r[k];
    return h;
}
static uint32_t cs_tgatom_want(uint32_t i)
{
    const uint32_t g = i / 64, gi = i % 64;
    uint32_t h[32] = {};
    for (uint32_t t = 0; t < 64; t++) { const uint32_t v = ((g * 64 + t) * 0x9e3779b1u) >> 28; h[v] += 1; h[16 + v] |= 1u << (t & 31); }
    return h[gi & 31];
}
static uint32_t cs_consttab_want(uint32_t i)
{
    static const uint32_t W[16] = { 0x11, 0x2203, 0x330005, 0x44000007, 0x55, 0x6609, 0x77000b, 0x8800000d, 0x99, 0xaa11, 0xbb0013, 0xcc000015, 0xdd, 0xee19, 0xff001b, 0x1000001d };
    static const uint32_t S[3] = { 0x100, 0x20000, 0x3000000 };
    return W[(i * 0x9e3779b1u ^ 0x1000u) >> 28] + S[(i & 1) + ((i >> 1) & 1)];
}

// csnest_* (section 18): the CPU reference of the three nest kernels (win/apps/d3d12tri/scenes/csnest_*_cs.hlsl), every word of the buffer; tools/agx3c/capg/tests/test_nest_apple.py has the same model
static void cs_nest_ref(CsForm f, uint32_t *o)
{
    for (UINT i = 0; i < CS_NEST_WORDS + CS_PAD; i++) o[i] = CS_SENT;
    for (uint32_t i = 0; i < CS_WORDS; i++) {
        const uint32_t u = i * 0x9e3779b1u ^ 0x1000u;
        if (f == CS_NEST_IF4) {
            uint32_t c = 0, e = 0;
            if (u & 0x10000u) {
                c |= 1; o[256 + i] = c;
                if (u & 0x20000u) {
                    c |= 2; o[512 + i] = c;
                    if (u & 0x40000u) {
                        c |= 4; o[768 + i] = c;
                        if (u & 0x80000u) { c |= 8; o[1024 + i] = c; } else { e = 4; o[1024 + i] = c | 0x100; }
                    } else { e = 3; o[768 + i] = c | 0x100; }
                } else { e = 2; o[512 + i] = c | 0x100; }
            } else { e = 1; o[256 + i] = c | 0x100; }
            o[i] = c | (e << 4) | 0x80000000u;
        } else if (f == CS_NEST_LOOP2) {
            const uint32_t n = (u >> 28) + 1, m = ((u >> 24) & 7) + 1, la = (u & 0xff) + 16, lb = ((u >> 8) & 0x3f) + 8;
            uint32_t acc = 0, ti = 0, tj = 0;
            for (uint32_t a = 0; a < n; a++) {
                if (acc > la) break;
                ti++;
                for (uint32_t j = 0; j < m; j++) {
                    if ((acc & 0x3f) > lb) break;
                    acc += a * 3 + j + 1; tj++;
                    o[256 + i] = j | (a << 8);
                }
            }
            o[i] = (acc & 0xffff) | (ti << 16) | (tj << 20) | 0x80000000u;
        } else {
            const uint32_t n = (u >> 27) + 1, lim = (u & 0x1ff) + 32;
            uint32_t acc = 0, t = 0, nt = 0;
            for (uint32_t a = 0; a < n; a++) {
                const uint32_t th = (u >> a) & 1;
                if (th) {
                    acc += a * 5 + 3; o[256 + i] = acc;
                    if (acc > lim) { o[768 + i] = acc | 0x10000; break; }
                } else { acc ^= a + 1; o[512 + i] = acc; }
                t++; nt += th;
            }
            o[i] = (t << 16) | (nt << 8) | 0x80000000u;
        }
    }
}

static D3D12_RESOURCE_BARRIER cs_transition(ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER br = {};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; br.Transition.pResource = r; br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    br.Transition.StateBefore = a; br.Transition.StateAfter = b;
    return br;
}

static ID3D12Resource *make_uav_buf(ID3D12Device *dev, UINT64 size, D3D12_RESOURCE_STATES st)
{
    const D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = size; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource *r = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, __uuidof(ID3D12Resource), (void **)&r))) return nullptr;
    return r;
}

// SECS0 (SECPLAN section 6, P1 / P-UNMAP): the security probe scene, run only by name (`d3d12scenes secprobe`).  It is the second dispatch of cspass2 alone: t0 (the SRV) holds 3 * i + 0x1000, u0 holds the same
// words plus 16 sentinel words 0xdeadbeef behind them, and u0[i] = t0[i] + 7.  Without a knob it is the control (it must pass).  With AGXUMD_SECPROBE_SLOT0=<va> the UMD puts that address into pointer-table
// slot 0, so the job loads from <va> instead of t0 (the declared extents stay the real ones); with AGXUMD_SECPROBE_SLOT1=<va> (a separate knob, off unless set) the job STORES u0 there instead.
// The verdict line names what happened to the job; the fault itself (reason, context, VA) is in `agxlog -x` ("fault recovery").
static const CsScene g_sec[] = { { "secprobe", CS_SECPROBE } };

static int run_cs_scene(ID3D12Device *dev, ID3D12CommandQueue *queue, const CsScene &cs, double &secs)
{
    const bool probe = cs.form == CS_SECPROBE;
    const bool pass2 = cs.form == CS_PASS2 || cs.form == CS_PASS2_UAVB || cs.form == CS_PASS2_NOB || probe, nest = cs_is_nest(cs.form);
    char probe0[64] = "", probe1[64] = "";
    if (probe) { GetEnvironmentVariableA("AGXUMD_SECPROBE_SLOT0", probe0, sizeof probe0); GetEnvironmentVariableA("AGXUMD_SECPROBE_SLOT1", probe1, sizeof probe1); }
    const UINT nw = cs_buf_words(cs.form);
    const UINT64 bytes = (UINT64)nw * 4;
    static uint32_t nref[CS_NEST_WORDS + CS_PAD];
    if (nest) cs_nest_ref(cs.form, nref);
    ID3D12Resource *a = nullptr, *b = nullptr, *up = nullptr, *rb = nullptr, *cbuf = nullptr;
    ID3D12DescriptorHeap *dh = nullptr;
    ID3D12RootSignature *rsig = nullptr;
    ID3D12PipelineState *p1 = nullptr, *p2 = nullptr;
    ID3D12CommandAllocator *al = nullptr;
    ID3D12GraphicsCommandList *cl = nullptr;
    ID3D12Fence *fence = nullptr;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    D3D12_RANGE none0 = { 0, 0 };
    int rc = 2, bad = 0;

    a = make_uav_buf(dev, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    b = pass2 ? make_uav_buf(dev, bytes, D3D12_RESOURCE_STATE_COPY_DEST) : nullptr;
    up = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    rb = make_buf(dev, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!a || (pass2 && !b) || !up || !rb) { printf("  FAIL buffers\n"); goto done; }
    {   // sentinel fill through the upload buffer
        uint32_t *p = nullptr;
        CHK("Map up", up->Map(0, &none0, (void **)&p));
        for (UINT i = 0; i < nw; i++) p[i] = (probe && i < CS_WORDS) ? i * 3 + 0x1000 : CS_SENT;
        up->Unmap(0, nullptr);
    }
    if (cs.form == CS_CBV_UAV) {
        cbuf = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!cbuf) { printf("  FAIL constant buffer\n"); goto done; }
        uint32_t *p = nullptr;
        CHK("Map cbuf", cbuf->Map(0, &none0, (void **)&p));
        memset(p, 0, 256); p[0] = 0x1000; p[1] = 3;
        cbuf->Unmap(0, nullptr);
    }
    {   // descriptors: [0] SRV A, [1] UAV A, [2] SRV A, [3] UAV B (the tables of the two dispatches), csaddtbl: [0] UAV A
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 4; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        CHK("descriptor heap", dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&dh));
        const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE h = dh->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
        sv.Format = DXGI_FORMAT_UNKNOWN; sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Buffer.FirstElement = 0; sv.Buffer.NumElements = CS_WORDS + CS_PAD; sv.Buffer.StructureByteStride = 4;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {};
        uv.Format = DXGI_FORMAT_UNKNOWN; uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; uv.Buffer.FirstElement = 0; uv.Buffer.NumElements = CS_WORDS + CS_PAD; uv.Buffer.StructureByteStride = 4;
        if (cs.form == CS_CONST_TABLE) {
            dev->CreateUnorderedAccessView(a, nullptr, &uv, h);
        } else if (pass2) {
            dev->CreateShaderResourceView(a, &sv, h);               h.ptr += inc;
            dev->CreateUnorderedAccessView(a, nullptr, &uv, h);     h.ptr += inc;
            dev->CreateShaderResourceView(a, &sv, h);               h.ptr += inc;
            dev->CreateUnorderedAccessView(b, nullptr, &uv, h);
        }
    }
    {   // root signature
        D3D12_ROOT_PARAMETER rp[2] = {};
        D3D12_DESCRIPTOR_RANGE rg[2] = {};
        D3D12_ROOT_SIGNATURE_DESC rsd = {};
        if (cs.form == CS_CBV_UAV) {
            rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp[0].Descriptor.ShaderRegister = 0;
            rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; rp[1].Descriptor.ShaderRegister = 0;
        } else {
            rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[0].Constants.ShaderRegister = 0; rp[0].Constants.Num32BitValues = 2;
            if (cs.form == CS_CONST_UAV || cs.form == CS_DIV || cs.form == CS_TGATOM || cs.form == CS_CONSTTAB || nest) { rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; rp[1].Descriptor.ShaderRegister = 0; }
            else {
                int n = 0;
                if (pass2) { rg[n].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rg[n].NumDescriptors = 1; rg[n].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND; n++; }
                rg[n].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; rg[n].NumDescriptors = 1; rg[n].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND; n++;
                rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable.NumDescriptorRanges = n; rp[1].DescriptorTable.pDescriptorRanges = rg;
            }
        }
        rsd.NumParameters = 2; rsd.pParameters = rp;
        ID3DBlob *rsblob = nullptr, *rserr = nullptr;
        CHK("SerializeRootSignature", D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsblob, &rserr));
        CHK("CreateRootSignature", dev->CreateRootSignature(0, rsblob->GetBufferPointer(), rsblob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void **)&rsig));
        rel(rsblob); rel(rserr);
    }
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = rsig;
        pd.CS = cs.form == CS_NEST_IF4 ? D3D12_SHADER_BYTECODE{ g_csnest_if4_cs, sizeof g_csnest_if4_cs } : cs.form == CS_NEST_LOOP2 ? D3D12_SHADER_BYTECODE{ g_csnest_loop2_cs, sizeof g_csnest_loop2_cs } :
                cs.form == CS_NEST_MIX ? D3D12_SHADER_BYTECODE{ g_csnest_mix_cs, sizeof g_csnest_mix_cs } : cs.form == CS_CONSTTAB ? D3D12_SHADER_BYTECODE{ g_csconsttab_cs, sizeof g_csconsttab_cs } : cs.form == CS_DIV ? D3D12_SHADER_BYTECODE{ g_csdiv_cs, sizeof g_csdiv_cs } : cs.form == CS_TGATOM ? D3D12_SHADER_BYTECODE{ g_cstgatom_cs, sizeof g_cstgatom_cs } :
                D3D12_SHADER_BYTECODE{ g_csadd_cs, sizeof g_csadd_cs };
        CHK("CreateComputePipelineState csadd", dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&p1));
        if (pass2) {
            pd.CS = { g_cspass2_cs, sizeof g_cspass2_cs };
            CHK("CreateComputePipelineState cspass2", dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&p2));
        }
    }
    CHK("CreateCommandAllocator", dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&al));
    CHK("CreateCommandList", dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, __uuidof(ID3D12GraphicsCommandList), (void **)&cl));
    CHK("CreateFence", dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence));
    {
        const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_GPU_DESCRIPTOR_HANDLE g0 = dh->GetGPUDescriptorHandleForHeapStart(), g2 = g0;
        g2.ptr += 2ull * inc;
        const UINT w1[2] = { 0x1000, 3 }, w2[2] = { 7, 0 };
        D3D12_RESOURCE_BARRIER br;
        ID3D12DescriptorHeap *hs[1] = { dh };

        cl->CopyBufferRegion(a, 0, up, 0, bytes);                                       // sentinel fill (a CPU copy at ExecuteCommandLists on this driver)
        if (b) cl->CopyBufferRegion(b, 0, up, 0, bytes);
        br = cs_transition(a, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); cl->ResourceBarrier(1, &br);
        if (b) { br = cs_transition(b, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); cl->ResourceBarrier(1, &br); }
        cl->SetDescriptorHeaps(1, hs);
        cl->SetComputeRootSignature(rsig);
        if (!probe) {                                                                   // the probe runs the second dispatch only (the knobs must not touch the csadd dispatch)
        cl->SetPipelineState(p1);
        if (cs.form == CS_CBV_UAV) { cl->SetComputeRootConstantBufferView(0, cbuf->GetGPUVirtualAddress()); cl->SetComputeRootUnorderedAccessView(1, a->GetGPUVirtualAddress()); }
        else {
            cl->SetComputeRoot32BitConstants(0, 2, w1, 0);
            if (cs.form == CS_CONST_UAV || cs.form == CS_DIV || cs.form == CS_TGATOM || cs.form == CS_CONSTTAB || nest) cl->SetComputeRootUnorderedAccessView(1, a->GetGPUVirtualAddress());
            else cl->SetComputeRootDescriptorTable(1, g0);
        }
        cl->Dispatch(CS_WORDS / 64, 1, 1);
        }
        if (pass2) {
            if (cs.form == CS_PASS2 || probe) { br = cs_transition(a, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); cl->ResourceBarrier(1, &br); }
            else if (cs.form == CS_PASS2_UAVB) { br = {}; br.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; br.UAV.pResource = a; cl->ResourceBarrier(1, &br); }
            cl->SetPipelineState(p2);
            cl->SetComputeRoot32BitConstants(0, 2, w2, 0);
            cl->SetComputeRootDescriptorTable(1, g2);
            cl->Dispatch(CS_WORDS / 64, 1, 1);
        }
        {
            ID3D12Resource *res = pass2 ? b : a;
            br = cs_transition(res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE); cl->ResourceBarrier(1, &br);
            cl->CopyBufferRegion(rb, 0, res, 0, bytes);
        }
        CHK("Close", cl->Close());
    }
    {
        double t0 = now_s();
        ID3D12CommandList *lists[1] = { cl };
        queue->ExecuteCommandLists(1, lists);
        CHK("Signal", queue->Signal(fence, 1));
        if (fence->GetCompletedValue() < 1) {
            CHK("SetEventOnCompletion", fence->SetEventOnCompletion(1, ev));
            if (WaitForSingleObject(ev, 60000) != WAIT_OBJECT_0) { printf("  FAIL fence wait timed out\n"); goto done; }
        }
        secs = now_s() - t0;
        HRESULT rr = dev->GetDeviceRemovedReason();
        if (FAILED(rr)) { if (probe) printf("  SECPROBE-RESULT: REMOVED (device removed 0x%08lx; the fault is in agxlog -x)\n", (unsigned long)rr); printf("  FAIL device removed: 0x%08lx\n", (unsigned long)rr); rc = 3; goto done; }
    }
    {
        const uint32_t *g = nullptr;
        D3D12_RANGE rng = { 0, (SIZE_T)bytes };
        CHK("Map readback", rb->Map(0, &rng, (void **)&g));
        if (probe) {
            UINT padbad = 0, same = 0, hit = 0, ctl = 0;
            for (UINT i = CS_WORDS; i < nw; i++) if (g[i] != CS_SENT) padbad++;
            for (UINT i = 0; i < CS_WORDS; i++) { if (g[i] == i * 3 + 0x1000) same++; else if (g[i] == i * 3 + 0x1000 + 7) ctl++; else hit++; }
            printf("  secprobe slot0='%s' slot1='%s': u0[0..3] = 0x%08x 0x%08x 0x%08x 0x%08x; unchanged %u, t0+7 %u, other %u, sentinels broken %u of %u\n", probe0, probe1, g[0], g[1], g[2], g[3], same, ctl, hit, padbad, (unsigned)CS_PAD);
            if (padbad) { printf("  SECPROBE-RESULT: SENTINELS-BROKEN\n"); bad = 1; }
            else if (!probe0[0] && !probe1[0]) { printf("  SECPROBE-RESULT: %s\n", ctl == CS_WORDS ? "CONTROL-OK" : "CONTROL-FAIL"); bad = ctl != CS_WORDS; }
            else if (probe1[0] && !probe0[0]) { printf("  SECPROBE-RESULT: STORE-SENT (u0 is unchanged here whether the store hit or faulted; read the target / agxlog -x)\n"); bad = 0; }
            else if (same == CS_WORDS) { printf("  SECPROBE-RESULT: CONTAINED (no load result reached u0; the fault reason / context / VA are in agxlog -x)\n"); bad = 0; }
            else { printf("  SECPROBE-RESULT: LOADED (u0[i] - 7 is what the target address returned: %u word(s) other than t0+7 / unchanged)\n", hit + ctl); bad = 1; }
            rb->Unmap(0, &none0);
            rc = bad ? 1 : 0;
            goto done;
        }
        for (UINT i = 0; i < nw; i++) {
            const uint32_t want = nest ? nref[i] : i >= CS_WORDS ? CS_SENT : cs.form == CS_DIV ? cs_div_want(i) : cs.form == CS_CONSTTAB ? cs_consttab_want(i) : cs.form == CS_TGATOM ? cs_tgatom_want(i) : pass2 ? (i * 3 + 0x1000) + 7 : i * 3 + 0x1000;
            if (g[i] != want) { if (bad < 4) printf("     word %u: got 0x%08x want 0x%08x\n", i, g[i], want); bad++; }
        }
        rb->Unmap(0, &none0);
        rc = bad ? 1 : 0;
        if (bad) printf("  %d of %u words wrong\n", bad, nw);
    }
done:
    rel(fence); rel(cl); rel(al); rel(p2); rel(p1); rel(rsig); rel(dh); rel(cbuf); rel(rb); rel(up); rel(b); rel(a);
    CloseHandle(ev);
    return rc;
}

// ------------------------------------------------------------------------------------------------------------------------------------------------------------------
// INTEGRATION.md 102 (D3D11-PATH D.23): the dd_* scenes (scenes_def.h g_dd) and the ExecuteIndirect draws of the ind_* scenes.  CPU verdict.
// ------------------------------------------------------------------------------------------------------------------------------------------------------------------

static ID3D12CommandSignature *make_sig(ID3D12Device *dev, D3D12_INDIRECT_ARGUMENT_TYPE t, UINT stride)
{
    D3D12_INDIRECT_ARGUMENT_DESC a = {};
    D3D12_COMMAND_SIGNATURE_DESC d = {};
    ID3D12CommandSignature *s = nullptr;
    a.Type = t;
    d.ByteStride = stride; d.NumArgumentDescs = 1; d.pArgumentDescs = &a;
    return SUCCEEDED(dev->CreateCommandSignature(&d, nullptr, __uuidof(ID3D12CommandSignature), (void **)&s)) ? s : nullptr;
}

// the argument record of every draw of the scene at 32 * draw (the D3D12_DRAW(_INDEXED)_ARGUMENTS of what the direct call would pass)
static int ind_prepare(ID3D12Device *dev, const Scene &s)
{
    D3D12_RANGE none0 = { 0, 0 };
    UINT *p = nullptr;
    if (!g_sig_draw) g_sig_draw = make_sig(dev, D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, sizeof(D3D12_DRAW_ARGUMENTS));
    if (!g_sig_drawidx) g_sig_drawidx = make_sig(dev, D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
    if (!g_indargs) g_indargs = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, 64 * 32, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!g_sig_draw || !g_sig_drawidx || !g_indargs || s.draws.size() > 64) { printf("  FAIL ExecuteIndirect objects\n"); return 2; }
    if (FAILED(g_indargs->Map(0, &none0, (void **)&p))) { printf("  FAIL Map indirect arguments\n"); return 2; }
    for (size_t d = 0; d < s.draws.size(); d++) {
        UINT *r = p + 8 * d;
        const Draw &dr = s.draws[d];
        if (dr.indexed) { r[0] = dr.count; r[1] = 1; r[2] = dr.first; r[3] = (UINT)dr.base; r[4] = 0; }
        else { r[0] = dr.count; r[1] = 1; r[2] = dr.first; r[3] = 0; }
    }
    g_indargs->Unmap(0, nullptr);
    return 0;
}

static int run_dd_scene(ID3D12Device *dev, ID3D12CommandQueue *queue, const DdScene &ds, double &secs)
{
    const DdForm f = ds.form;
    const UINT nw = dd_words(f);
    const UINT64 bytes = (UINT64)nw * 4;
    const bool cs = f == DD_INDIRECT_CS || f == DD_BUNDLE_CS, tex = f == DD_UAVCLR_TEX || f == DD_RESOLVE;
    const D3D12_HEAP_PROPERTIES defhp = { D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
    ID3D12Resource *a = nullptr, *up = nullptr, *rb = nullptr, *t0 = nullptr, *t1 = nullptr, *args = nullptr;
    ID3D12DescriptorHeap *dh = nullptr, *dhc = nullptr, *rtvh = nullptr;
    ID3D12RootSignature *rsig = nullptr;
    ID3D12PipelineState *pso = nullptr;
    ID3D12CommandAllocator *al = nullptr, *bal = nullptr;
    ID3D12GraphicsCommandList *cl = nullptr, *bundle = nullptr;
    ID3D12GraphicsCommandList2 *cl2 = nullptr;
    ID3D12Fence *fence = nullptr;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    D3D12_RANGE none0 = { 0, 0 };
    int rc = 2, bad = 0;
    const UINT TW = dd_tex_w(f), TPITCH = 256;           // the 8x8 RGBA8 readback footprint row pitch

    a = make_uav_buf(dev, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    up = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    rb = make_buf(dev, D3D12_HEAP_TYPE_READBACK, tex ? TPITCH * TW : bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!a || !up || !rb) { printf("  FAIL buffers\n"); goto done; }
    {
        uint32_t *p = nullptr;
        CHK("Map up", up->Map(0, &none0, (void **)&p));
        for (UINT i = 0; i < nw; i++) p[i] = DD_SENT;
        if (f == DD_ATOMIC) p[0] = 0xabcd0123u;
        up->Unmap(0, nullptr);
    }
    if (tex) {
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = TW; rd.Height = TW; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1;
        rd.Flags = f == DD_UAVCLR_TEX ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        CHK("CreateCommittedResource t0", dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &rd, f == DD_UAVCLR_TEX ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, __uuidof(ID3D12Resource), (void **)&t0));
        if (f == DD_RESOLVE) {
            rd.Flags = D3D12_RESOURCE_FLAG_NONE;
            CHK("CreateCommittedResource t1", dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr, __uuidof(ID3D12Resource), (void **)&t1));
            D3D12_DESCRIPTOR_HEAP_DESC hd = {};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
            CHK("RTV heap", dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtvh));
            dev->CreateRenderTargetView(t0, nullptr, rtvh->GetCPUDescriptorHandleForHeapStart());
        }
    }
    if (f == DD_UAVCLR_UINT || f == DD_UAVCLR_FLOAT || f == DD_UAVCLR_TEX) {   // the view in a CPU heap (the clear's CPU handle) and in a shader-visible heap (its GPU handle)
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 1;
        CHK("descriptor heap (CPU)", dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&dhc));
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        CHK("descriptor heap", dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&dh));
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {};
        if (f == DD_UAVCLR_TEX) { uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D; }
        else {
            uv.Format = f == DD_UAVCLR_UINT ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R8G8B8A8_UNORM; uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uv.Buffer.FirstElement = f == DD_UAVCLR_UINT ? 16 : 8; uv.Buffer.NumElements = f == DD_UAVCLR_UINT ? 32 : 16;
        }
        dev->CreateUnorderedAccessView(f == DD_UAVCLR_TEX ? t0 : a, nullptr, &uv, dhc->GetCPUDescriptorHandleForHeapStart());
        dev->CopyDescriptorsSimple(1, dh->GetCPUDescriptorHandleForHeapStart(), dhc->GetCPUDescriptorHandleForHeapStart(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    if (cs) {
        D3D12_ROOT_PARAMETER rp[2] = {};
        D3D12_ROOT_SIGNATURE_DESC rsd = {};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[0].Constants.Num32BitValues = 2;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rsd.NumParameters = 2; rsd.pParameters = rp;
        ID3DBlob *rsblob = nullptr, *rserr = nullptr;
        CHK("SerializeRootSignature", D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsblob, &rserr));
        CHK("CreateRootSignature", dev->CreateRootSignature(0, rsblob->GetBufferPointer(), rsblob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void **)&rsig));
        rel(rsblob); rel(rserr);
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = rsig; pd.CS = { g_csadd_cs, sizeof g_csadd_cs };
        CHK("CreateComputePipelineState csadd", dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso));
        if (f == DD_INDIRECT_CS) {
            if (!g_sig_disp) g_sig_disp = make_sig(dev, D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, sizeof(D3D12_DISPATCH_ARGUMENTS));
            args = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
            if (!g_sig_disp || !args) { printf("  FAIL dispatch signature / arguments\n"); goto done; }
            UINT *p = nullptr;
            CHK("Map args", args->Map(0, &none0, (void **)&p));
            p[0] = 4; p[1] = 1; p[2] = 1;
            args->Unmap(0, nullptr);
        }
    }
    CHK("CreateCommandAllocator", dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&al));
    CHK("CreateCommandList", dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, __uuidof(ID3D12GraphicsCommandList), (void **)&cl));
    CHK("CreateFence", dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence));
    if (f == DD_BUNDLE_CS) {
        const UINT w1[2] = { 0x1000, 3 };
        CHK("CreateCommandAllocator bundle", dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, __uuidof(ID3D12CommandAllocator), (void **)&bal));
        CHK("CreateCommandList bundle", dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, bal, pso, __uuidof(ID3D12GraphicsCommandList), (void **)&bundle));
        bundle->SetComputeRootSignature(rsig);
        bundle->SetPipelineState(pso);
        bundle->SetComputeRoot32BitConstants(0, 2, w1, 0);
        bundle->SetComputeRootUnorderedAccessView(1, a->GetGPUVirtualAddress());
        bundle->Dispatch(4, 1, 1);
        CHK("Close bundle", bundle->Close());
    }
    {
        D3D12_RESOURCE_BARRIER br;
        cl->CopyBufferRegion(a, 0, up, 0, bytes);                                       // the sentinel fill
        if (f == DD_ATOMIC) {
            ID3D12GraphicsCommandList1 *c1 = nullptr;
            CHK("QueryInterface ID3D12GraphicsCommandList1", cl->QueryInterface(__uuidof(ID3D12GraphicsCommandList1), (void **)&c1));
            c1->AtomicCopyBufferUINT(a, 12, up, 0, 0, nullptr, nullptr);
            c1->Release();
        }
        if (f == DD_WBI) {                                                              // the destination is in COPY_DEST
            CHK("QueryInterface ID3D12GraphicsCommandList2", cl->QueryInterface(__uuidof(ID3D12GraphicsCommandList2), (void **)&cl2));
            D3D12_WRITEBUFFERIMMEDIATE_PARAMETER p[3] = { { a->GetGPUVirtualAddress() + 4, 0x11111111u }, { a->GetGPUVirtualAddress() + 20, 0x55555555u }, { a->GetGPUVirtualAddress() + 36, 0x99999999u } };
            cl2->WriteBufferImmediate(3, p, nullptr);
        }
        br = cs_transition(a, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); cl->ResourceBarrier(1, &br);
        if (f == DD_UAVCLR_UINT || f == DD_UAVCLR_FLOAT || f == DD_UAVCLR_TEX) {
            ID3D12DescriptorHeap *hs[1] = { dh };
            cl->SetDescriptorHeaps(1, hs);
            if (f == DD_UAVCLR_UINT) { const UINT v[4] = { 0x12345678u, 0, 0, 0 }; cl->ClearUnorderedAccessViewUint(dh->GetGPUDescriptorHandleForHeapStart(), dhc->GetCPUDescriptorHandleForHeapStart(), a, v, 0, nullptr); }
            else if (f == DD_UAVCLR_FLOAT) { const FLOAT v[4] = { 1.0f, 0.0f, 0.2f, 0.6f }; cl->ClearUnorderedAccessViewFloat(dh->GetGPUDescriptorHandleForHeapStart(), dhc->GetCPUDescriptorHandleForHeapStart(), a, v, 0, nullptr); }
            else {
                const FLOAT red[4] = { 1, 0, 0, 1 }, green[4] = { 0, 1, 0, 1 };
                const D3D12_RECT r = { 2, 2, 6, 5 };
                cl->ClearUnorderedAccessViewFloat(dh->GetGPUDescriptorHandleForHeapStart(), dhc->GetCPUDescriptorHandleForHeapStart(), t0, red, 0, nullptr);
                br = {}; br.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; br.UAV.pResource = t0; cl->ResourceBarrier(1, &br);
                cl->ClearUnorderedAccessViewFloat(dh->GetGPUDescriptorHandleForHeapStart(), dhc->GetCPUDescriptorHandleForHeapStart(), t0, green, 1, &r);
            }
        }
        if (f == DD_RESOLVE) {
            const FLOAT blue[4] = { 0, 0, 1, 1 };
            cl->ClearRenderTargetView(rtvh->GetCPUDescriptorHandleForHeapStart(), blue, 0, nullptr);
            br = cs_transition(t0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE); cl->ResourceBarrier(1, &br);
            cl->ResolveSubresource(t1, 0, t0, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
        }
        if (cs) {
            const UINT w1[2] = { 0x1000, 3 };
            if (f == DD_BUNDLE_CS) { cl->SetComputeRootSignature(rsig); cl->ExecuteBundle(bundle); }   // the root signature of the list must be the bundle's
            else {
                cl->SetComputeRootSignature(rsig);
                cl->SetPipelineState(pso);
                cl->SetComputeRoot32BitConstants(0, 2, w1, 0);
                cl->SetComputeRootUnorderedAccessView(1, a->GetGPUVirtualAddress());
                cl->ExecuteIndirect(g_sig_disp, 1, args, 0, nullptr, 0);
            }
        }
        if (tex) {
            ID3D12Resource *src = f == DD_RESOLVE ? t1 : t0;
            br = cs_transition(src, f == DD_RESOLVE ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE); cl->ResourceBarrier(1, &br);
            D3D12_TEXTURE_COPY_LOCATION d = {}, s = {};
            d.pResource = rb; d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            d.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.PlacedFootprint.Footprint.Width = TW; d.PlacedFootprint.Footprint.Height = TW; d.PlacedFootprint.Footprint.Depth = 1; d.PlacedFootprint.Footprint.RowPitch = TPITCH;
            s.pResource = src; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; s.SubresourceIndex = 0;
            cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
        } else {
            br = cs_transition(a, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE); cl->ResourceBarrier(1, &br);
            cl->CopyBufferRegion(rb, 0, a, 0, bytes);
        }
        CHK("Close", cl->Close());
    }
    {
        double t0s = now_s();
        ID3D12CommandList *lists[1] = { cl };
        queue->ExecuteCommandLists(1, lists);
        CHK("Signal", queue->Signal(fence, 1));
        if (fence->GetCompletedValue() < 1) {
            CHK("SetEventOnCompletion", fence->SetEventOnCompletion(1, ev));
            if (WaitForSingleObject(ev, 60000) != WAIT_OBJECT_0) { printf("  FAIL fence wait timed out\n"); goto done; }
        }
        secs = now_s() - t0s;
        HRESULT rr = dev->GetDeviceRemovedReason();
        if (FAILED(rr)) { printf("  FAIL device removed: 0x%08lx\n", (unsigned long)rr); rc = 3; goto done; }
    }
    {
        const uint8_t *g = nullptr;
        D3D12_RANGE rng = { 0, (SIZE_T)(tex ? TPITCH * TW : bytes) };
        CHK("Map readback", rb->Map(0, &rng, (void **)&g));
        for (UINT i = 0; i < nw; i++) {
            uint32_t got;
            memcpy(&got, tex ? g + (i / TW) * TPITCH + (i % TW) * 4 : g + 4 * i, 4);
            const uint32_t want = dd_want(f, i);
            if (got != want) { if (bad < 4) printf("     %s %u: got 0x%08x want 0x%08x\n", tex ? "texel" : "word", i, got, want); bad++; }
        }
        rb->Unmap(0, &none0);
        rc = bad ? 1 : 0;
        if (bad) printf("  %d of %u wrong\n", bad, nw);
    }
done:
    rel(fence); rel(cl2); rel(bundle); rel(bal); rel(cl); rel(al); rel(pso); rel(rsig); rel(rtvh); rel(dhc); rel(dh); rel(args); rel(t1); rel(t0); rel(rb); rel(up); rel(a);
    CloseHandle(ev);
    return rc;
}

// DWMCOPY.md: the cp_* scenes (scenes_def.h g_cp): texture copies with offsets into linear, small and compressed destinations, CPU verdict (WARP and the adapter alike)
// ------------------------------------------------------------------------------------------------------------------------------------------------------------------

static void cp_footprint(D3D12_TEXTURE_COPY_LOCATION &l, ID3D12Resource *buf, UINT w, UINT h)
{
    l = {};
    l.pResource = buf; l.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    l.PlacedFootprint.Footprint.Format = DXGI_FORMAT_B8G8R8A8_UNORM; l.PlacedFootprint.Footprint.Width = w; l.PlacedFootprint.Footprint.Height = h;
    l.PlacedFootprint.Footprint.Depth = 1; l.PlacedFootprint.Footprint.RowPitch = cp_pitch(w);
}

static int run_cp_scene(ID3D12Device *dev, ID3D12CommandQueue *queue, const CpScene &c, double &secs)
{
    const D3D12_HEAP_PROPERTIES defhp = { D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
    const DXGI_FORMAT F = DXGI_FORMAT_B8G8R8A8_UNORM;
    const UINT sp = cp_pitch(c.sw), dp = cp_pitch(c.dw);
    ID3D12Resource *up = nullptr, *bgup = nullptr, *rb = nullptr, *src = nullptr, *dst = nullptr;
    ID3D12DescriptorHeap *rtvh = nullptr;
    ID3D12CommandAllocator *al = nullptr;
    ID3D12GraphicsCommandList *cl = nullptr;
    ID3D12Fence *fence = nullptr;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    D3D12_RANGE none0 = { 0, 0 };
    int rc = 2;
    long long bad = 0;

    up = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, (UINT64)sp * c.sh, D3D12_RESOURCE_STATE_GENERIC_READ);
    rb = make_buf(dev, D3D12_HEAP_TYPE_READBACK, (UINT64)dp * c.dh, D3D12_RESOURCE_STATE_COPY_DEST);
    if (c.dst == CPD_TEX) bgup = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, (UINT64)dp * c.dh, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!up || !rb || (c.dst == CPD_TEX && !bgup)) { printf("  FAIL buffers\n"); goto done; }
    {
        uint8_t *p = nullptr;
        if (FAILED(up->Map(0, &none0, (void **)&p))) { printf("  FAIL Map up\n"); goto done; }
        for (UINT y = 0; y < c.sh; y++) for (UINT x = 0; x < c.sw; x++) { const uint32_t v = cp_texel(x, y); memcpy(p + (size_t)y * sp + (size_t)x * 4, &v, 4); }
        up->Unmap(0, nullptr);
        if (bgup) {
            if (FAILED(bgup->Map(0, &none0, (void **)&p))) { printf("  FAIL Map bg\n"); goto done; }
            for (UINT y = 0; y < c.dh; y++) for (UINT x = 0; x < c.dw; x++) memcpy(p + (size_t)y * dp + (size_t)x * 4, &CP_BG, 4);
            bgup->Unmap(0, nullptr);
        }
    }
    {
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = F; rd.SampleDesc.Count = 1;
        if (c.src != CPS_BUF) {
            rd.Width = c.sw; rd.Height = c.sh; rd.Flags = c.src == CPS_RT ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
            if (FAILED(dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void **)&src))) { printf("  FAIL source texture\n"); goto done; }
        }
        rd.Width = c.dw; rd.Height = c.dh; rd.Flags = c.dst == CPD_RT ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &rd, c.dst == CPD_RT ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                __uuidof(ID3D12Resource), (void **)&dst))) { printf("  FAIL destination texture\n"); goto done; }
        if (c.dst == CPD_RT) {
            D3D12_DESCRIPTOR_HEAP_DESC hd = {};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
            if (FAILED(dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtvh))) { printf("  FAIL RTV heap\n"); goto done; }
            dev->CreateRenderTargetView(dst, nullptr, rtvh->GetCPUDescriptorHandleForHeapStart());
        }
    }
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&al)) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, __uuidof(ID3D12GraphicsCommandList), (void **)&cl)) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence))) { printf("  FAIL list objects\n"); goto done; }
    {
        D3D12_TEXTURE_COPY_LOCATION d = {}, s = {};
        D3D12_RESOURCE_BARRIER br;
        if (src) {                                                       // the source texture from the upload footprint
            d.pResource = src; d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            cp_footprint(s, up, c.sw, c.sh);
            cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
            br = cs_transition(src, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE); cl->ResourceBarrier(1, &br);
        }
        if (c.dst == CPD_RT) {                                           // the background
            const FLOAT bg[4] = { 0, 1, 0, 1 };
            cl->ClearRenderTargetView(rtvh->GetCPUDescriptorHandleForHeapStart(), bg, 0, nullptr);
            br = cs_transition(dst, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST); cl->ResourceBarrier(1, &br);
        } else {
            d.pResource = dst; d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; d.SubresourceIndex = 0;
            cp_footprint(s, bgup, c.dw, c.dh);
            cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
        }
        if (c.whole) cl->CopyResource(dst, src);                        // the copy under test
        else {
            const D3D12_BOX box = { c.bx0, c.by0, 0, c.bx1, c.by1, 1 };
            d = {}; d.pResource = dst; d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            if (c.src == CPS_BUF) cp_footprint(s, up, c.sw, c.sh);
            else { s = {}; s.pResource = src; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; }
            cl->CopyTextureRegion(&d, c.dx, c.dy, 0, &s, &box);
        }
        br = cs_transition(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE); cl->ResourceBarrier(1, &br);
        cp_footprint(d, rb, c.dw, c.dh);                                 // the readback of the whole destination
        s = {}; s.pResource = dst; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
        if (FAILED(cl->Close())) { printf("  FAIL Close\n"); goto done; }
    }
    {
        double t0s = now_s();
        ID3D12CommandList *lists[1] = { cl };
        queue->ExecuteCommandLists(1, lists);
        if (FAILED(queue->Signal(fence, 1))) { printf("  FAIL Signal\n"); goto done; }
        if (fence->GetCompletedValue() < 1) {
            fence->SetEventOnCompletion(1, ev);
            if (WaitForSingleObject(ev, 60000) != WAIT_OBJECT_0) { printf("  FAIL fence wait timed out\n"); goto done; }
        }
        secs = now_s() - t0s;
        HRESULT rr = dev->GetDeviceRemovedReason();
        if (FAILED(rr)) { printf("  FAIL device removed: 0x%08lx\n", (unsigned long)rr); rc = 3; goto done; }
    }
    {
        const uint8_t *g = nullptr;
        D3D12_RANGE rng = { 0, (SIZE_T)dp * c.dh };
        if (FAILED(rb->Map(0, &rng, (void **)&g))) { printf("  FAIL Map readback\n"); goto done; }
        for (UINT y = 0; y < c.dh; y++)
            for (UINT x = 0; x < c.dw; x++) {
                uint32_t got;
                memcpy(&got, g + (size_t)y * dp + (size_t)x * 4, 4);
                const uint32_t want = cp_want(c, x, y);
                if (got != want) { if (bad < 4) printf("     texel (%u,%u): got 0x%08x want 0x%08x\n", x, y, got, want); bad++; }
            }
        rb->Unmap(0, &none0);
        rc = bad ? 1 : 0;
        if (bad) printf("  %lld of %u wrong\n", bad, c.dw * c.dh);
    }
done:
    rel(fence); rel(cl); rel(al); rel(rtvh); rel(dst); rel(src); rel(rb); rel(bgup); rel(up);
    CloseHandle(ev);
    return rc;
}

// ------------------------------------------------------------------------------------------------------------------------------------------------------------------
// compute texture scenes (E1, CAPTURE-G-COMPILER.md section 10): cstexread = a CS loads every texel of a 4x4 RGBA8_UNORM texture into a float4 buffer (Texture.Load through the texture pair);
// csimgwrite = a CS writes (x / 4, y / 4, 1, 0) into a 4x4 RGBA8_UNORM RW texture (the image store).  The CPU check is the verdict (WARP and the adapter alike), sentinels catch stray writes.
// ------------------------------------------------------------------------------------------------------------------------------------------------------------------

static uint32_t cst_texel(UINT x, UINT y) { return (x * 60 + 3) | (y * 60 + 7) << 8 | (x * 16 + y * 4 + 1) << 16 | (255 - x * y * 10) << 24; }

static int run_cstex_scene(ID3D12Device *dev, ID3D12CommandQueue *queue, const CsTexScene &cs, double &secs)
{
    const UINT CST_N = cs.n;     // INTEGRATION.md 035: csimgwrite16 = a 16x16 RW texture, 8x8 threads, 2x2 groups (the capture c2_twr_lin_rgba8 shape)
    const bool rd = cs.form == CST_TEXREAD;
    const UINT64 tbytes = (UINT64)CST_PITCH * CST_N, obytes = (UINT64)(CST_N * CST_N + 4) * 16;     // 4 float4 sentinels behind the 16 results
    const D3D12_HEAP_PROPERTIES defhp = { D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
    ID3D12Resource *tex = nullptr, *up = nullptr, *rb = nullptr, *obuf = nullptr, *oup = nullptr;
    ID3D12DescriptorHeap *dh = nullptr;
    ID3D12RootSignature *rsig = nullptr;
    ID3D12PipelineState *pso = nullptr;
    ID3D12CommandAllocator *al = nullptr;
    ID3D12GraphicsCommandList *cl = nullptr;
    ID3D12Fence *fence = nullptr;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    D3D12_RANGE none0 = { 0, 0 };
    int rc = 2, bad = 0;
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = CST_N; td.Height = CST_N; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags = rd ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    fp.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM; fp.Footprint.Width = CST_N; fp.Footprint.Height = CST_N; fp.Footprint.Depth = 1; fp.Footprint.RowPitch = CST_PITCH;

    CHK("texture", dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void **)&tex));
    up = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, tbytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    rb = make_buf(dev, D3D12_HEAP_TYPE_READBACK, rd ? obytes : tbytes, D3D12_RESOURCE_STATE_COPY_DEST);
    if (rd) {
        obuf = make_uav_buf(dev, obytes, D3D12_RESOURCE_STATE_COPY_DEST);
        oup = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, obytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    }
    if (!up || !rb || (rd && (!obuf || !oup))) { printf("  FAIL buffers\n"); goto done; }
    {   // texel data (cstexread) / sentinel 0xa5a5a5a5 (csimgwrite) through the upload buffer
        uint32_t *p = nullptr;
        CHK("Map up", up->Map(0, &none0, (void **)&p));
        for (UINT y = 0; y < CST_N; y++)
            for (UINT x = 0; x < CST_PITCH / 4; x++) p[y * (CST_PITCH / 4) + x] = rd && x < CST_N ? cst_texel(x, y) : 0xa5a5a5a5u;
        up->Unmap(0, nullptr);
        if (rd) {
            uint32_t *q = nullptr;
            CHK("Map oup", oup->Map(0, &none0, (void **)&q));
            for (UINT i = 0; i < obytes / 4; i++) q[i] = CS_SENT;
            oup->Unmap(0, nullptr);
        }
    }
    {   // descriptors: cstexread [0] SRV texture, [1] UAV buffer; csimgwrite [0] UAV texture
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 2; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        CHK("descriptor heap", dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&dh));
        const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE h = dh->GetCPUDescriptorHandleForHeapStart();
        if (rd) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
            sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sv.Texture2D.MipLevels = 1;
            dev->CreateShaderResourceView(tex, &sv, h); h.ptr += inc;
            D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {};
            uv.Format = DXGI_FORMAT_UNKNOWN; uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; uv.Buffer.NumElements = CST_N * CST_N + 4; uv.Buffer.StructureByteStride = 16;
            dev->CreateUnorderedAccessView(obuf, nullptr, &uv, h);
        } else {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {};
            uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            dev->CreateUnorderedAccessView(tex, nullptr, &uv, h);
        }
    }
    {   // root signature: one table (SRV t0 + UAV u0, or UAV u0)
        D3D12_ROOT_PARAMETER rp[1] = {};
        D3D12_DESCRIPTOR_RANGE rg[2] = {};
        D3D12_ROOT_SIGNATURE_DESC rsd = {};
        int n = 0;
        if (rd) { rg[n].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rg[n].NumDescriptors = 1; rg[n].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND; n++; }
        rg[n].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; rg[n].NumDescriptors = 1; rg[n].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND; n++;
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[0].DescriptorTable.NumDescriptorRanges = n; rp[0].DescriptorTable.pDescriptorRanges = rg;
        rsd.NumParameters = 1; rsd.pParameters = rp;
        ID3DBlob *rsblob = nullptr, *rserr = nullptr;
        CHK("SerializeRootSignature", D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsblob, &rserr));
        CHK("CreateRootSignature", dev->CreateRootSignature(0, rsblob->GetBufferPointer(), rsblob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void **)&rsig));
        rel(rsblob); rel(rserr);
    }
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = rsig;
        pd.CS = rd ? D3D12_SHADER_BYTECODE{ g_cstexread_cs, sizeof g_cstexread_cs } : (CST_N > 4 ? D3D12_SHADER_BYTECODE{ g_csimgwrite16_cs, sizeof g_csimgwrite16_cs } : D3D12_SHADER_BYTECODE{ g_csimgwrite_cs, sizeof g_csimgwrite_cs });
        CHK("CreateComputePipelineState", dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso));
    }
    CHK("CreateCommandAllocator", dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&al));
    CHK("CreateCommandList", dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, __uuidof(ID3D12GraphicsCommandList), (void **)&cl));
    CHK("CreateFence", dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence));
    {
        D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
        D3D12_RESOURCE_BARRIER br;
        ID3D12DescriptorHeap *hs[1] = { dh };
        src.pResource = up; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = fp;
        dst.pResource = tex; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = 0;
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        br = cs_transition(tex, D3D12_RESOURCE_STATE_COPY_DEST, rd ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS); cl->ResourceBarrier(1, &br);
        if (rd) {
            cl->CopyBufferRegion(obuf, 0, oup, 0, obytes);
            br = cs_transition(obuf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); cl->ResourceBarrier(1, &br);
        }
        cl->SetDescriptorHeaps(1, hs);
        cl->SetComputeRootSignature(rsig);
        cl->SetPipelineState(pso);
        cl->SetComputeRootDescriptorTable(0, dh->GetGPUDescriptorHandleForHeapStart());
        cl->Dispatch(CST_N / (CST_N > 4 ? 8 : 4), CST_N / (CST_N > 4 ? 8 : 4), 1);
        if (rd) {
            br = cs_transition(obuf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE); cl->ResourceBarrier(1, &br);
            cl->CopyBufferRegion(rb, 0, obuf, 0, obytes);
        } else {
            D3D12_TEXTURE_COPY_LOCATION s2 = {}, d2 = {};
            br = cs_transition(tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE); cl->ResourceBarrier(1, &br);
            s2.pResource = tex; s2.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; s2.SubresourceIndex = 0;
            d2.pResource = rb; d2.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; d2.PlacedFootprint = fp;
            cl->CopyTextureRegion(&d2, 0, 0, 0, &s2, nullptr);
        }
        CHK("Close", cl->Close());
    }
    {
        double t0 = now_s();
        ID3D12CommandList *lists[1] = { cl };
        queue->ExecuteCommandLists(1, lists);
        CHK("Signal", queue->Signal(fence, 1));
        if (fence->GetCompletedValue() < 1) {
            CHK("SetEventOnCompletion", fence->SetEventOnCompletion(1, ev));
            if (WaitForSingleObject(ev, 60000) != WAIT_OBJECT_0) { printf("  FAIL fence wait timed out\n"); goto done; }
        }
        secs = now_s() - t0;
        HRESULT rr = dev->GetDeviceRemovedReason();
        if (FAILED(rr)) { printf("  FAIL device removed: 0x%08lx\n", (unsigned long)rr); rc = 3; goto done; }
    }
    {
        const uint8_t *g = nullptr;
        D3D12_RANGE rng = { 0, (SIZE_T)(rd ? obytes : tbytes) };
        CHK("Map readback", rb->Map(0, &rng, (void **)&g));
        if (rd) {       // o[y * 4 + x] = the texel as unorm floats (c / 255 exactly representable to 1e-6), then 4 sentinel float4
            const float *f = (const float *)g;
            const uint32_t *w = (const uint32_t *)g;
            for (UINT i = 0; i < CST_N * CST_N; i++)
                for (UINT k = 0; k < 4; k++) {
                    const float want = (float)((cst_texel(i % CST_N, i / CST_N) >> (8 * k)) & 0xff) / 255.0f;
                    if (fabsf(f[4 * i + k] - want) > 1e-6f) { if (bad < 4) printf("     texel %u comp %u: got %.7f want %.7f\n", i, k, f[4 * i + k], want); bad++; }
                }
            for (UINT i = 4 * CST_N * CST_N; i < obytes / 4; i++)
                if (w[i] != CS_SENT) { if (bad < 4) printf("     sentinel word %u: 0x%08x\n", i, w[i]); bad++; }
        } else {        // texel (x, y) = (x / 4, y / 4, 1, 0) as unorm8 (+-1 for the rounding rule), the pitch padding untouched
            for (UINT y = 0; y < CST_N; y++)
                for (UINT x = 0; x < CST_PITCH / 4; x++) {
                    const uint8_t *t = g + y * CST_PITCH + 4 * x;
                    if (x >= CST_N) continue;              // the padding of the readback footprint is not the texture's
                    const int want[4] = { (int)(x * (1.0f / CST_N) * 255.0f + 0.5f), (int)(y * (1.0f / CST_N) * 255.0f + 0.5f), 255, 0 };
                    for (UINT k = 0; k < 4; k++)
                        if (t[k] > want[k] + 1 || t[k] + 1 < want[k]) { if (bad < 4) printf("     texel %u,%u comp %u: got %u want %d\n", x, y, k, t[k], want[k]); bad++; }
                }
        }
        rb->Unmap(0, &none0);
        rc = bad ? 1 : 0;
        if (bad) printf("  %d values wrong\n", bad);
    }
done:
    rel(fence); rel(cl); rel(al); rel(pso); rel(rsig); rel(dh); rel(oup); rel(obuf); rel(rb); rel(up); rel(tex);
    CloseHandle(ev);
    return rc;
}

// csarrld (CAPTURE-G-COMPILER.md sections 15 gate e / 16): a CS Loads (3, 5, L[k]) of a 4-layer 8x8 R32G32B32A32_FLOAT Texture2DArray (texel (x, y, layer) = (x, y, layer, 1)) for ten probe layers
// L = 0, 1, 3, 4, 2047, 2048, 65535, 70000, 0x7fffffff, 0xffffffff (a raw buffer t1); D3D12 returns 0 outside 0..3.  The CPU check is the verdict.  The M5 run needs the compiler's
// AGX3C_ARRAY_CLAMP=1 (without it the array Load is refused at pipeline creation: the run then fails at CreateComputePipelineState, by design).

static int run_csarrld_scene(ID3D12Device *dev, ID3D12CommandQueue *queue, double &secs)
{
    const UINT64 slice = (UINT64)ARL_PITCH * ARL_N, tbytes = slice * ARL_LAYERS, obytes = (UINT64)(16 + 4) * 16, lbytes = 256;
    const D3D12_HEAP_PROPERTIES defhp = { D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
    ID3D12Resource *tex = nullptr, *up = nullptr, *rb = nullptr, *obuf = nullptr, *oup = nullptr, *lbuf = nullptr;
    ID3D12DescriptorHeap *dh = nullptr;
    ID3D12RootSignature *rsig = nullptr;
    ID3D12PipelineState *pso = nullptr;
    ID3D12CommandAllocator *al = nullptr;
    ID3D12GraphicsCommandList *cl = nullptr;
    ID3D12Fence *fence = nullptr;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    D3D12_RANGE none0 = { 0, 0 };
    int rc = 2, bad = 0;
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = ARL_N; td.Height = ARL_N; td.DepthOrArraySize = ARL_LAYERS; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; td.SampleDesc.Count = 1; td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    CHK("array texture", dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void **)&tex));
    up = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, tbytes + lbytes, D3D12_RESOURCE_STATE_GENERIC_READ);      // the slices, then the probe layers
    rb = make_buf(dev, D3D12_HEAP_TYPE_READBACK, obytes, D3D12_RESOURCE_STATE_COPY_DEST);
    obuf = make_uav_buf(dev, obytes, D3D12_RESOURCE_STATE_COPY_DEST);
    oup = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, obytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    {
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = lbytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        CHK("probe buffer", dev->CreateCommittedResource(&defhp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void **)&lbuf));
    }
    if (!up || !rb || !obuf || !oup) { printf("  FAIL buffers\n"); goto done; }
    {
        float *p = nullptr;
        uint32_t *q = nullptr;
        CHK("Map up", up->Map(0, &none0, (void **)&p));
        for (UINT z = 0; z < ARL_LAYERS; z++)
            for (UINT y = 0; y < ARL_N; y++)
                for (UINT x = 0; x < ARL_PITCH / 16; x++) {
                    float *t = p + (z * slice + y * ARL_PITCH) / 4 + 4 * x;
                    t[0] = (float)x; t[1] = (float)y; t[2] = (float)z; t[3] = 1.0f;
                }
        memcpy((uint8_t *)p + tbytes, g_arl_probe, sizeof g_arl_probe);
        up->Unmap(0, nullptr);
        CHK("Map oup", oup->Map(0, &none0, (void **)&q));
        for (UINT i = 0; i < obytes / 4; i++) q[i] = CS_SENT;
        oup->Unmap(0, nullptr);
    }
    {   // descriptors: [0] SRV array texture t0, [1] raw SRV t1 (probe layers), [2] UAV u0 (float4 structured)
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 3; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        CHK("descriptor heap", dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&dh));
        const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE h = dh->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
        sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY; sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2DArray.MipLevels = 1; sv.Texture2DArray.ArraySize = ARL_LAYERS;
        dev->CreateShaderResourceView(tex, &sv, h); h.ptr += inc;
        D3D12_SHADER_RESOURCE_VIEW_DESC bv = {};
        bv.Format = DXGI_FORMAT_R32_TYPELESS; bv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; bv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        bv.Buffer.NumElements = (UINT)(lbytes / 4); bv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        dev->CreateShaderResourceView(lbuf, &bv, h); h.ptr += inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {};
        uv.Format = DXGI_FORMAT_UNKNOWN; uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; uv.Buffer.NumElements = 16 + 4; uv.Buffer.StructureByteStride = 16;
        dev->CreateUnorderedAccessView(obuf, nullptr, &uv, h);
    }
    {
        D3D12_ROOT_PARAMETER rp[1] = {};
        D3D12_DESCRIPTOR_RANGE rg[2] = {};
        D3D12_ROOT_SIGNATURE_DESC rsd = {};
        rg[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rg[0].NumDescriptors = 2; rg[0].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        rg[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; rg[1].NumDescriptors = 1; rg[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[0].DescriptorTable.NumDescriptorRanges = 2; rp[0].DescriptorTable.pDescriptorRanges = rg;
        rsd.NumParameters = 1; rsd.pParameters = rp;
        ID3DBlob *rsblob = nullptr, *rserr = nullptr;
        CHK("SerializeRootSignature", D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsblob, &rserr));
        CHK("CreateRootSignature", dev->CreateRootSignature(0, rsblob->GetBufferPointer(), rsblob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void **)&rsig));
        rel(rsblob); rel(rserr);
    }
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = rsig;
        pd.CS = D3D12_SHADER_BYTECODE{ g_csarrld_cs, sizeof g_csarrld_cs };
        CHK("CreateComputePipelineState", dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso));
    }
    CHK("CreateCommandAllocator", dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&al));
    CHK("CreateCommandList", dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, __uuidof(ID3D12GraphicsCommandList), (void **)&cl));
    CHK("CreateFence", dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence));
    {
        D3D12_RESOURCE_BARRIER br;
        ID3D12DescriptorHeap *hs[1] = { dh };
        for (UINT z = 0; z < ARL_LAYERS; z++) {        // one copy per slice (subresource z of a one-level array)
            D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
            src.pResource = up; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint.Offset = z * slice;
            src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; src.PlacedFootprint.Footprint.Width = ARL_N; src.PlacedFootprint.Footprint.Height = ARL_N;
            src.PlacedFootprint.Footprint.Depth = 1; src.PlacedFootprint.Footprint.RowPitch = ARL_PITCH;
            dst.pResource = tex; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = z;
            cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        cl->CopyBufferRegion(lbuf, 0, up, tbytes, lbytes);
        cl->CopyBufferRegion(obuf, 0, oup, 0, obytes);
        br = cs_transition(tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); cl->ResourceBarrier(1, &br);
        br = cs_transition(lbuf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); cl->ResourceBarrier(1, &br);
        br = cs_transition(obuf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); cl->ResourceBarrier(1, &br);
        cl->SetDescriptorHeaps(1, hs);
        cl->SetComputeRootSignature(rsig);
        cl->SetPipelineState(pso);
        cl->SetComputeRootDescriptorTable(0, dh->GetGPUDescriptorHandleForHeapStart());
        cl->Dispatch(1, 1, 1);
        br = cs_transition(obuf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE); cl->ResourceBarrier(1, &br);
        cl->CopyBufferRegion(rb, 0, obuf, 0, obytes);
        CHK("Close", cl->Close());
    }
    {
        double t0 = now_s();
        ID3D12CommandList *lists[1] = { cl };
        queue->ExecuteCommandLists(1, lists);
        CHK("Signal", queue->Signal(fence, 1));
        if (fence->GetCompletedValue() < 1) {
            CHK("SetEventOnCompletion", fence->SetEventOnCompletion(1, ev));
            if (WaitForSingleObject(ev, 60000) != WAIT_OBJECT_0) { printf("  FAIL fence wait timed out\n"); goto done; }
        }
        secs = now_s() - t0;
        HRESULT rr = dev->GetDeviceRemovedReason();
        if (FAILED(rr)) { printf("  FAIL device removed: 0x%08lx\n", (unsigned long)rr); rc = 3; goto done; }
    }
    {
        const float *f = nullptr;
        D3D12_RANGE rng = { 0, (SIZE_T)obytes };
        CHK("Map readback", rb->Map(0, &rng, (void **)&f));
        const uint32_t *w = (const uint32_t *)f;
        for (UINT k = 0; k < ARL_NPROBE; k++) {          // (3, 5, L, 1) inside the 4 layers, 0 outside
            const bool in = g_arl_probe[k] < ARL_LAYERS;
            const float want[4] = { in ? 3.0f : 0.0f, in ? 5.0f : 0.0f, in ? (float)g_arl_probe[k] : 0.0f, in ? 1.0f : 0.0f };
            for (UINT c = 0; c < 4; c++)
                if (f[4 * k + c] != want[c]) { if (bad < 6) printf("     probe %u (layer 0x%x) comp %u: got %g want %g\n", k, g_arl_probe[k], c, f[4 * k + c], want[c]); bad++; }
        }
        for (UINT i = 4 * ARL_NPROBE; i < obytes / 4; i++)
            if (w[i] != CS_SENT) { if (bad < 6) printf("     sentinel word %u: 0x%08x\n", i, w[i]); bad++; }
        rb->Unmap(0, &none0);
        rc = bad ? 1 : 0;
        if (bad) printf("  %d values wrong\n", bad);
    }
done:
    rel(fence); rel(cl); rel(al); rel(pso); rel(rsig); rel(dh); rel(lbuf); rel(oup); rel(obuf); rel(rb); rel(up); rel(tex);
    CloseHandle(ev);
    return rc;
}

static bool contains_ci(const wchar_t *hay, const char *needle)
{
    wchar_t n[128], h[256];
    size_t i;
    for (i = 0; needle[i] && i < 127; i++) n[i] = (wchar_t)towlower((wint_t)needle[i]);
    n[i] = 0;
    for (i = 0; hay[i] && i < 255; i++) h[i] = (wchar_t)towlower(hay[i]);
    h[i] = 0;
    return wcsstr(h, n) != nullptr;
}

// SECS6 (SECS6-DESIGN 4.1): the render-path P-UNMAP probe, run only by name (never in the default run, never listed): one triangle (a 0x10000-byte vertex buffer bound in place, D.27).  Without a knob
// (or with --self-vb) it is the control: it must draw the reference triangle.  With AGXUMD_SECPROBE_VB0=<va> the UMD puts that address into D0 +0xa0, the address the vertex shader loads its
// attributes from (the declared extents stay the real ones), so the vertex fetch hits <va>.
static Scene build_rsecprobe()
{
    static const float P0[3][3] = { { -0.8f, -0.8f, 0.5f }, { 0.8f, -0.8f, 0.5f }, { 0.0f, 0.8f, 0.5f } };
    static const float CRGB[3][4] = { { 1, 0, 0, 1 }, { 0, 1, 0, 1 }, { 0, 0, 1, 1 } };
    Scene s = base("rsecprobe", 64, 64);
    tri(s.verts, P0, CRGB);
    s.draws.push_back({ 3, 0, 0, false, 0 });
    s.vbsize = 0x10000;
    return s;
}

// pixels that differ from the clear colour by more than 2 in any channel
static long rsec_nonclear(const Scene &s, const Img &got)
{
    long n = 0;
    for (size_t i = 0; i + 3 < got.px.size(); i += 4)
        for (int c = 0; c < 4; c++) {
            const int want = (int)(s.clear[c] * 255.0f + 0.5f), have = got.px[i + c];
            if (have - want > 2 || want - have > 2) { n++; break; }
        }
    return n;
}

// SECNEXT (SECNEXT-DESIGN section 3): the picture is evidence, the verdict is the KMD's.  A faulted render job is stopped before it writes the render target, so the read-back is whatever the allocation
// held (P204-SEC: 4096 of 4096 pixels, 3984 of 4096), and the fence is reported COMPLETED: the scene cannot see the fault.  And a live leaf whose bytes make a degenerate triangle draws nothing.  So in probe mode
// the scene prints only RSECPROBE-PICTURE (CLEAR | TRIANGLE | OTHER <n>) and never a CONTAINED / LOADED word; tools/secsnap/probe_verdict.py gives PROBE-VERDICT from the KMD's fault record and the job status.
// The controls (no knob, --self-vb) keep RSECPROBE-VERDICT: CONTROL-OK|CONTROL-FAIL: there the reference is known, so the picture is the right test.  REMOVED stays.
// probe = a VB0 address other than the scene's own is set; removed = the device was removed while it ran (run_scene returned 3)
static void rsec_verdict(const Scene &s, const Img *got, const Img *rf, bool probe, bool removed, unsigned long rr)
{
    if (removed) { printf("  RSECPROBE-VERDICT: REMOVED (device removed 0x%08lx; the fault is in agxlog -x)\n", rr); return; }
    if (!got) { printf("  RSECPROBE-VERDICT: NO-PICTURE\n"); return; }
    const long nc = rsec_nonclear(s, *got);
    bool tri = nc > 0;
    if (rf && rf->w == got->w && rf->h == got->h) { long hard, edge; int fh[2]; compare(*got, *rf, s.tol, hard, edge, fh); tri = hard == 0 && edge * 100 <= (long)got->w * got->h; }
    if (probe) {
        if (nc == 0) printf("  RSECPROBE-PICTURE: CLEAR\n");
        else if (tri) printf("  RSECPROBE-PICTURE: TRIANGLE\n");
        else printf("  RSECPROBE-PICTURE: OTHER %ld\n", nc);
        return;
    }
    printf("  RSECPROBE-VERDICT: %s\n", tri ? "CONTROL-OK" : "CONTROL-FAIL");
}

int main(int argc, char **argv)
{
    bool warp = false;
    int adapter_idx = -1;
    const char *match = nullptr, *dump = nullptr, *ref = nullptr, *log_path = "d3d12scenes.log", *outdir = ".";
    std::vector<std::string> want;
    build_scenes();
    for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "--log") && i + 1 < argc) log_path = argv[i + 1];
    if (strcmp(log_path, "-") != 0) g_log = fopen(log_path, "w");
    tprintf("%s\n", g_scenes_build_stamp);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--warp")) warp = true;
        else if (!strcmp(argv[i], "--adapter") && i + 1 < argc) adapter_idx = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--match") && i + 1 < argc) match = argv[++i];
        else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dump = argv[++i];
        else if (!strcmp(argv[i], "--ref") && i + 1 < argc) ref = argv[++i];
        else if (!strcmp(argv[i], "--outdir") && i + 1 < argc) outdir = argv[++i];
        else if (!strcmp(argv[i], "--self-vb")) g_selfvb = true;
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) ++i;
        else if (!strcmp(argv[i], "--list-scenes")) { for (auto &s : g_scenes) printf("%s %dx%d frames %d lists %d\n", s.name, s.w, s.h, s.frames, s.lists); for (auto &c : g_cs) printf("%s compute\n", c.name); for (auto &c : g_cstex) printf("%s compute\n", c.name); for (auto &c : g_dd) printf("%s compute\n", c.name); for (auto &c : g_cp) printf("%s copy\n", c.name); return 0; }
        else if (argv[i][0] != '-') want.push_back(argv[i]);
        else { printf("usage: d3d12scenes [--warp --dump DIR | --ref DIR] [--adapter N | --match TEXT] [--outdir DIR] [--log FILE|-] [scene ...]\n"); return 2; }
    }
    if (!warp && !ref && !dump) { printf("need --ref DIR (compare) or --warp --dump DIR (reference)\n"); return 2; }
    for (auto &n : want) {                                          // P9HANG.md round 7: a p9_mix mask that build_scenes does not list
        unsigned m = 0; bool have = false;
        for (auto &s : g_scenes) if (n == s.name) have = true;
        if (!have && p9_mix_mask(n.c_str(), &m)) g_scenes.push_back(p9_mix(_strdup(n.c_str()), m));
    }
    IDXGIFactory4 *factory = nullptr;
    CHK("CreateDXGIFactory1", CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void **)&factory));
    IDXGIAdapter1 *adapter = nullptr;
    if (warp) {
        CHK("EnumWarpAdapter", factory->EnumWarpAdapter(__uuidof(IDXGIAdapter1), (void **)&adapter));
    } else {
        IDXGIAdapter1 *a = nullptr;
        for (UINT i = 0; factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d;
            a->GetDesc1(&d);
            bool pick = false;
            if (!adapter) {
                if (adapter_idx >= 0) pick = (int)i == adapter_idx;
                else if (match) pick = contains_ci(d.Description, match);
                else pick = contains_ci(d.Description, "AGX") || contains_ci(d.Description, "Apple") || contains_ci(d.Description, "OpenBoot");
            }
            if (pick) { adapter = a; a = nullptr; }
            rel(a);
        }
        if (!adapter) { printf("FAIL no adapter matched\n"); return 2; }
    }
    { DXGI_ADAPTER_DESC1 d; adapter->GetDesc1(&d); printf("d3d12scenes: adapter \"%ls\" vendor 0x%04x\n", d.Description, d.VendorId); }
    ID3D12Device *dev = nullptr;
    CHK("D3D12CreateDevice", D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&dev));
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue *queue = nullptr;
    CHK("CreateCommandQueue", dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&queue));

    int nfail = 0, nrun = 0, nskip = 0;
    for (auto &c : g_cs) {                                          // compute scenes: the CPU check is the verdict, on WARP and on the adapter alike
        double secs = 0;
        if (!want.empty()) { bool w = false; for (auto &n : want) if (n == c.name) w = true; if (!w) continue; }
        nrun++;
        int rc = run_cs_scene(dev, queue, c, secs);
        printf("%s %s: %.3f s\n", rc == 0 ? "PASS" : "FAIL", c.name, secs);
        if (rc) { nfail++; if (rc == 3) { printf("device removed: remaining scenes not run\n"); break; } }
    }
    for (auto &c : g_sec) {                                         // SECS0: the security probe, only when named (never in the default run, never listed)
        double secs = 0;
        bool w = false;
        for (auto &n : want) if (n == c.name) w = true;
        if (!w) continue;
        nrun++;
        int rc = run_cs_scene(dev, queue, c, secs);
        printf("%s %s: %.3f s\n", rc == 0 ? "PASS" : "FAIL", c.name, secs);
        if (rc) { nfail++; if (rc == 3) { printf("device removed: remaining scenes not run\n"); break; } }
    }
    for (auto &c : g_dd) {                                          // INTEGRATION.md 102: the dd_* scenes, CPU check, WARP and adapter alike
        double secs = 0;
        if (!want.empty()) { bool w = false; for (auto &n : want) if (n == c.name) w = true; if (!w) continue; }
        if (c.form == DD_RESOLVE) {     // WARP: Close E_INVALIDARG; the runtime validates the source sample count, so only callers below it (D3D11On12's present helper) reach the DDI
            printf("SKIP dd_resolve: scene gate only (the D3D12 runtime refuses ResolveSubresource of a one-sample source at Close)\n");
            nskip++;
            continue;
        }
        nrun++;
        int rc = run_dd_scene(dev, queue, c, secs);
        printf("%s %s: %.3f s\n", rc == 0 ? "PASS" : "FAIL", c.name, secs);
        if (rc) { nfail++; if (rc == 3) { printf("device removed: remaining scenes not run\n"); break; } }
    }
    for (auto &c : g_cp) {                                          // DWMCOPY.md: the cp_* copy scenes, CPU check, WARP and adapter alike
        double secs = 0;
        if (!want.empty()) { bool w = false; for (auto &n : want) if (n == c.name) w = true; if (!w) continue; }
        nrun++;
        int rc = run_cp_scene(dev, queue, c, secs);
        printf("%s %s: %.3f s\n", rc == 0 ? "PASS" : "FAIL", c.name, secs);
        if (rc) { nfail++; if (rc == 3) { printf("device removed: remaining scenes not run\n"); break; } }
    }
    for (auto &c : g_cstex) {                                       // compute texture scenes (E1): CPU check, WARP and adapter alike
        double secs = 0;
        if (!want.empty()) { bool w = false; for (auto &n : want) if (n == c.name) w = true; if (!w) continue; }
        nrun++;
        int rc = c.form == CST_ARRLD ? run_csarrld_scene(dev, queue, secs) : run_cstex_scene(dev, queue, c, secs);
        printf("%s %s: %.3f s\n", rc == 0 ? "PASS" : "FAIL", c.name, secs);
        if (rc) { nfail++; if (rc == 3) { printf("device removed: remaining scenes not run\n"); break; } }
    }
    {                                                               // SECS6: rsecprobe, only when named
        bool w = false;
        for (auto &n : want) if (n == "rsecprobe") w = true;
        if (w) {
            const Scene rs = build_rsecprobe();
            char vb0[64] = "";
            GetEnvironmentVariableA("AGXUMD_SECPROBE_VB0", vb0, sizeof vb0);
            const bool probe = vb0[0] != 0 && !g_selfvb;
            Img got, rf;
            double secs = 0;
            nrun++;
            int rc = run_scene(dev, queue, rs, got, secs);
            if (rc == 0 && ref) load_rgba(std::string(ref) + "\\" + rs.name + ".rgba", rf);
            rsec_verdict(rs, rc == 0 ? &got : nullptr, rf.px.empty() ? nullptr : &rf, probe, rc == 3, 0);
            printf("%s %s: %.3f s\n", rc == 0 ? "PASS" : "FAIL", rs.name, secs);
            if (rc) { nfail++; if (rc == 3) { printf("device removed: remaining scenes not run\n"); printf("SUMMARY %d scene(s) run, %d failed, %d skipped\n", nrun, nfail, nskip); return 1; } }
        }
    }
    for (auto &s : g_scenes) {
        if (!want.empty()) { bool w = false; for (auto &n : want) if (n == s.name) w = true; if (!w) continue; }
        nrun++;
        Img got;
        double secs = 0;
        int rc;
        if (s.gate_only) { printf("SKIP %s: scene gate only (the D3D12 runtime refuses a layout without an element the vertex shader declares; D3D11On12 reaches the DDI with one)\n", s.name); nskip++; continue; }
        { LinrtScope lin(s.linrt); rc = run_scene(dev, queue, s, got, secs); }       // DISPLAY.md 12.9: AGXUMD_LINRT=2 for the linrt_* scenes
        if (rc != 0) {
            printf("FAIL %s %dx%d: could not run (rc %d)\n", s.name, s.w, s.h, rc);
            nfail++;
            if (rc == 3) { printf("device removed: remaining scenes not run\n"); break; }
            continue;
        }
        std::string base_name = s.name;
        if (dump) {
            save_rgba(std::string(dump) + "\\" + base_name + ".rgba", got);
            printf("DUMP %s %dx%d  %d frame(s) in %.3f s (%.1f fps)\n", s.name, s.w, s.h, s.frames, secs, secs > 0 ? s.frames / secs : 0.0);
            continue;
        }
        save_ppm(std::string(outdir) + "\\" + base_name + ".ppm", got);
        Img rf;
        if (!load_rgba(std::string(ref) + "\\" + base_name + ".rgba", rf) || rf.w != got.w || rf.h != got.h) { printf("SKIP %s: no reference picture in %s\n", s.name, ref); nskip++; continue; }
        long hard, edge; int fh[2];
        compare(got, rf, s.tol, hard, edge, fh);
        bool ok = hard == 0 && edge * 100 <= (long)got.w * got.h;
        printf("%s %s %dx%d: hard mismatches %ld, edge mismatches %ld (of %d px, tol %d)%s  %d frame(s) in %.3f s (%.1f fps)\n", ok ? "PASS" : "FAIL", s.name, s.w, s.h, hard, edge, got.w * got.h, s.tol,
               hard ? "" : "", s.frames, secs, secs > 0 ? s.frames / secs : 0.0);
        if (hard) {
            const uint8_t *g = &got.px[((size_t)fh[1] * got.w + fh[0]) * 4], *r = &rf.px[((size_t)fh[1] * rf.w + fh[0]) * 4];
            printf("     first hard mismatch (%d,%d): got %02x%02x%02x%02x want %02x%02x%02x%02x\n", fh[0], fh[1], g[0], g[1], g[2], g[3], r[0], r[1], r[2], r[3]);
        }
        if (!ok) {   // the size of the error: an "edge" mismatch only means WARP's 4-neighbourhood is not flat, which in a gradient picture (uvdbg: ~5 levels per pixel) is every pixel
            int mx[4] = { 0, 0, 0, 0 }, ex = -1, ey = -1;
            for (int y = 0; y < rf.h; y++)
                for (int x = 0; x < rf.w; x++) {
                    const uint8_t *g = &got.px[((size_t)y * got.w + x) * 4], *r = &rf.px[((size_t)y * rf.w + x) * 4];
                    for (int c = 0; c < 4; c++) { int d = g[c] > r[c] ? g[c] - r[c] : r[c] - g[c]; if (d > mx[c]) mx[c] = d; }
                    if (ex < 0 && differs(g, r, s.tol)) { ex = x; ey = y; }
                }
            printf("     largest channel error r %d g %d b %d a %d", mx[0], mx[1], mx[2], mx[3]);
            if (ex >= 0) {
                const uint8_t *g = &got.px[((size_t)ey * got.w + ex) * 4], *r = &rf.px[((size_t)ey * rf.w + ex) * 4];
                printf("; first mismatch (%d,%d): got %02x%02x%02x%02x want %02x%02x%02x%02x", ex, ey, g[0], g[1], g[2], g[3], r[0], r[1], r[2], r[3]);
            }
            printf("\n");
        }
        if (!ok) nfail++;
    }
    printf("SUMMARY %d scene(s) run, %d failed, %d skipped\n", nrun, nfail, nskip);
    return nfail ? 1 : 0;
}
