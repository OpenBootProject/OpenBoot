// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// cssortprobe.exe - CSSORT2: the ComputeShaderSort11 kernels (BitonicSort, MatrixTranspose) one dispatch at a time with a read-back after every dispatch, compared with a CPU model of the
// same HLSL.  Finds the first wrong dispatch of the sample's 45-dispatch sequence (each dispatch is its own submission: no chaining, no hang).  Own probe (corpus_ prefix: allowlisted).
// Usage: cssortprobe [--adapter ours|warp|N] [--mode all|bit|tr|trbig|tgm|steps|micro|san] [--noresync]   exit 0 = every PASS line passed.
//   bit    : BitonicSort alone, random data, several (level, mask), 1..4 groups
//   tr     : MatrixTranspose alone, 16x16 .. 64x64
//   steps  : the sample's sequence (262144 elements, 45 dispatches); after each dispatch the GPU buffer is read back and compared with the CPU model; unless --noresync the buffers are
//            then re-uploaded with the CPU result so that each dispatch is judged on correct input
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <algorithm>
#include <vector>
using Microsoft::WRL::ComPtr;

static const UINT OURS_VENDOR = 0x100473c;
static int g_fail;
#define GATE(ok, ...) do { bool _ok = (ok); printf("%s ", _ok ? "PASS" : "FAIL"); printf(__VA_ARGS__); printf("\n"); fflush(stdout); if (!_ok) g_fail++; } while (0)

static const char *HLSL =
"#define BITONIC_BLOCK_SIZE 512\n#define TRANSPOSE_BLOCK_SIZE 16\n"
"cbuffer CB : register( b0 ) { unsigned int g_iLevel; unsigned int g_iLevelMask; unsigned int g_iWidth; unsigned int g_iHeight; };\n"
"StructuredBuffer<unsigned int> Input : register( t0 );\nRWStructuredBuffer<unsigned int> Data : register( u0 );\n"
"groupshared unsigned int shared_data[BITONIC_BLOCK_SIZE];\n"
"[numthreads(BITONIC_BLOCK_SIZE, 1, 1)]\n"
"void BitonicSort( uint3 Gid : SV_GroupID, uint3 DTid : SV_DispatchThreadID, uint3 GTid : SV_GroupThreadID, uint GI : SV_GroupIndex )\n"
"{\n shared_data[GI] = Data[DTid.x];\n GroupMemoryBarrierWithGroupSync();\n"
" for (unsigned int j = g_iLevel >> 1 ; j > 0 ; j >>= 1)\n {\n"
"  unsigned int result = ((shared_data[GI & ~j] <= shared_data[GI | j]) == (bool)(g_iLevelMask & DTid.x))? shared_data[GI ^ j] : shared_data[GI];\n"
"  GroupMemoryBarrierWithGroupSync();\n  shared_data[GI] = result;\n  GroupMemoryBarrierWithGroupSync();\n }\n Data[DTid.x] = shared_data[GI];\n}\n"
"groupshared unsigned int transpose_shared_data[TRANSPOSE_BLOCK_SIZE * TRANSPOSE_BLOCK_SIZE];\n"
"[numthreads(TRANSPOSE_BLOCK_SIZE, TRANSPOSE_BLOCK_SIZE, 1)]\n"
"void MatrixTranspose( uint3 Gid : SV_GroupID, uint3 DTid : SV_DispatchThreadID, uint3 GTid : SV_GroupThreadID, uint GI : SV_GroupIndex )\n"
"{\n transpose_shared_data[GI] = Input[DTid.y * g_iWidth + DTid.x];\n GroupMemoryBarrierWithGroupSync();\n"
" uint2 XY = DTid.yx - GTid.yx + GTid.xy;\n Data[XY.y * g_iHeight + XY.x] = transpose_shared_data[GTid.x * TRANSPOSE_BLOCK_SIZE + GTid.y];\n}\n";

struct Ctx {
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11ComputeShader> csBit, csTr;
    ComPtr<ID3D11Buffer> buf[2], cb, stg;
    ComPtr<ID3D11UnorderedAccessView> uav[2]; ComPtr<ID3D11ShaderResourceView> srv[2];
    UINT n = 0;
};

static bool setup(Ctx &c, UINT n, const std::string &pick)
{
    ComPtr<IDXGIFactory1> fac; CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    ComPtr<IDXGIAdapter1> ad;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 d; ad->GetDesc1(&d);
        bool ok = pick == "ours" ? d.VendorId == OURS_VENDOR : pick == "warp" ? (d.VendorId == 0x1414 && d.DeviceId == 0x8c) : (UINT)atoi(pick.c_str()) == i;
        if (ok) break;
        ad.Reset();
    }
    if (!ad) { printf("FAIL no adapter matched \"%s\"\n", pick.c_str()); return false; }
    DXGI_ADAPTER_DESC1 d; ad->GetDesc1(&d); printf("cssortprobe: adapter \"%ls\" vendor 0x%x device 0x%x\n", d.Description, d.VendorId, d.DeviceId);
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &c.dev, &fl, &c.ctx);
    if (FAILED(hr)) { printf("FAIL D3D11CreateDevice 0x%08x\n", (unsigned)hr); return false; }
    ComPtr<ID3DBlob> b, e;
    hr = D3DCompile(HLSL, strlen(HLSL), "css.hlsl", nullptr, nullptr, "BitonicSort", "cs_5_0", 0, 0, &b, &e);
    if (FAILED(hr)) { printf("FAIL compile bit %s\n", e ? (char *)e->GetBufferPointer() : ""); return false; }
    c.dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &c.csBit); b.Reset();
    hr = D3DCompile(HLSL, strlen(HLSL), "css.hlsl", nullptr, nullptr, "MatrixTranspose", "cs_5_0", 0, 0, &b, &e);
    if (FAILED(hr)) { printf("FAIL compile tr %s\n", e ? (char *)e->GetBufferPointer() : ""); return false; }
    c.dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &c.csTr);
    c.n = n;
    D3D11_BUFFER_DESC bd = {}; bd.ByteWidth = n * 4; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; bd.StructureByteStride = 4;
    for (int i = 0; i < 2; i++) {
        if (FAILED(c.dev->CreateBuffer(&bd, nullptr, &c.buf[i]))) { printf("FAIL CreateBuffer\n"); return false; }
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {}; ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = n;
        c.dev->CreateUnorderedAccessView(c.buf[i].Get(), &ud, &c.uav[i]);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {}; sd.Format = DXGI_FORMAT_UNKNOWN; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; sd.Buffer.NumElements = n;
        c.dev->CreateShaderResourceView(c.buf[i].Get(), &sd, &c.srv[i]);
    }
    D3D11_BUFFER_DESC cd = {}; cd.ByteWidth = 16; cd.Usage = D3D11_USAGE_DYNAMIC; cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; cd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    c.dev->CreateBuffer(&cd, nullptr, &c.cb);
    D3D11_BUFFER_DESC sb = {}; sb.ByteWidth = n * 4; sb.Usage = D3D11_USAGE_STAGING; sb.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sb.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; sb.StructureByteStride = 4;
    c.dev->CreateBuffer(&sb, nullptr, &c.stg);
    return c.csBit && c.csTr && c.buf[0] && c.buf[1] && c.uav[1] && c.srv[1] && c.cb && c.stg;
}

static void upload(Ctx &c, int i, const std::vector<UINT> &v) { c.ctx->UpdateSubresource(c.buf[i].Get(), 0, nullptr, v.data(), 0, 0); }
static bool download(Ctx &c, int i, std::vector<UINT> &v)
{
    c.ctx->CopyResource(c.stg.Get(), c.buf[i].Get());
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(c.ctx->Map(c.stg.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    v.assign((UINT *)m.pData, (UINT *)m.pData + c.n);
    c.ctx->Unmap(c.stg.Get(), 0);
    return true;
}
static void setcb(Ctx &c, UINT lv, UINT mask, UINT w, UINT h)
{
    D3D11_MAPPED_SUBRESOURCE m;
    c.ctx->Map(c.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
    UINT *p = (UINT *)m.pData; p[0] = lv; p[1] = mask; p[2] = w; p[3] = h;
    c.ctx->Unmap(c.cb.Get(), 0);
    ID3D11Buffer *b = c.cb.Get(); c.ctx->CSSetConstantBuffers(0, 1, &b);
}
// the sample's binding: bitonic = UAV only on buffer `u`; transpose = SRV buffer `s`, UAV buffer `u`
static void bitonic(Ctx &c, int u, UINT groups)
{
    ID3D11ShaderResourceView *ns = nullptr; c.ctx->CSSetShaderResources(0, 1, &ns);
    ID3D11UnorderedAccessView *uv = c.uav[u].Get(); UINT ic = 0; c.ctx->CSSetUnorderedAccessViews(0, 1, &uv, &ic);
    c.ctx->CSSetShader(c.csBit.Get(), nullptr, 0); c.ctx->Dispatch(groups, 1, 1);
}
static void transpose(Ctx &c, int s, int u, UINT w, UINT h)
{
    ID3D11UnorderedAccessView *nu = nullptr; UINT ic = 0; c.ctx->CSSetUnorderedAccessViews(0, 1, &nu, &ic);
    ID3D11ShaderResourceView *sv = c.srv[s].Get(); c.ctx->CSSetShaderResources(0, 1, &sv);
    ID3D11UnorderedAccessView *uv = c.uav[u].Get(); c.ctx->CSSetUnorderedAccessViews(0, 1, &uv, &ic);
    c.ctx->CSSetShader(c.csTr.Get(), nullptr, 0); c.ctx->Dispatch(w / 16, h / 16, 1);
}

// CPU models of the two kernels
static void cpu_bitonic(std::vector<UINT> &d, UINT level, UINT mask)
{
    for (size_t g = 0; g < d.size(); g += 512) {
        UINT sh[512], res[512]; memcpy(sh, &d[g], sizeof sh);
        for (UINT j = level >> 1; j > 0; j >>= 1) {
            for (UINT gi = 0; gi < 512; gi++) { UINT dt = (UINT)g + gi; res[gi] = ((sh[gi & ~j] <= sh[gi | j]) == ((mask & dt) != 0)) ? sh[gi ^ j] : sh[gi]; }
            memcpy(sh, res, sizeof sh);
        }
        memcpy(&d[g], sh, sizeof sh);
    }
}
static void cpu_transpose(const std::vector<UINT> &in, std::vector<UINT> &out, UINT w, UINT h)
{
    for (UINT y = 0; y < h; y++) for (UINT x = 0; x < w; x++) out[x * h + y] = in[y * w + x];   // tile-wise transpose of the sample == the full transpose for w, h multiples of 16 (h as the stride)
}

static size_t cmp(const char *what, const std::vector<UINT> &got, const std::vector<UINT> &exp, size_t n)
{
    size_t bad = 0, first = (size_t)-1;
    for (size_t i = 0; i < n; i++) if (got[i] != exp[i]) { if (!bad) first = i; bad++; }
    if (bad) {
        printf("  %s: %zu of %zu words differ, first at %zu\n", what, bad, n, first);
        int shown = 0;
        for (size_t i = first; i < n && shown < 8; i++) if (got[i] != exp[i]) { printf("    [%zu] got %08x exp %08x\n", i, got[i], exp[i]); shown++; }
    }
    return bad;
}

static void test_bit(Ctx &c)
{
    struct { UINT lv, mk; } cs[] = {{2, 2}, {4, 4}, {8, 16}, {16, 16}, {64, 64}, {256, 0}, {512, 0}, {512, 512}, {512, 1024}, {256, 65536}};
    for (UINT groups : {1u, 2u, 4u}) for (auto &t : cs) {
        UINT n = groups * 512; if (n > c.n) continue;
        std::vector<UINT> d(c.n, 0), got; srand(7 + t.lv);
        for (UINT i = 0; i < n; i++) d[i] = ((UINT)rand() << 16) ^ (UINT)rand();
        upload(c, 0, d); setcb(c, t.lv, t.mk, 512, c.n / 512); bitonic(c, 0, groups);
        std::vector<UINT> exp = d; cpu_bitonic(exp, t.lv, t.mk);
        bool ok = download(c, 0, got); size_t bad = ok ? cmp("bitonic", got, exp, n) : 1;
        GATE(ok && bad == 0, "bitonic groups %u level %u mask %u", groups, t.lv, t.mk);
    }
}
static void test_tr(Ctx &c)
{
    UINT dims[][2] = {{16, 16}, {32, 16}, {16, 32}, {32, 32}, {64, 64}, {128, 32}};
    for (auto &dm : dims) {
        UINT w = dm[0], h = dm[1], n = w * h; if (n > c.n) continue;
        std::vector<UINT> d(c.n, 0), z(c.n, 0xdeadbeef), got, exp(c.n, 0xdeadbeef);
        for (UINT i = 0; i < n; i++) d[i] = 0x1000000u + i;
        upload(c, 0, d); upload(c, 1, z); setcb(c, 0, 0, w, h); transpose(c, 0, 1, w, h);
        cpu_transpose(d, exp, w, h);
        bool ok = download(c, 1, got); size_t bad = ok ? cmp("transpose", got, exp, n) : 1;
        GATE(ok && bad == 0, "transpose %ux%u (width %u height %u)", w, h, w, h);
    }
}
static void test_steps(Ctx &c, bool resync)
{
    const UINT N = c.n, W = 512, H = N / 512;
    std::vector<UINT> cur(N), tmp(N), exp, got; srand(1);
    for (UINT i = 0; i < N; i++) cur[i] = (UINT)rand() * 7 + (UINT)rand();
    std::vector<UINT> sorted = cur; std::sort(sorted.begin(), sorted.end());
    upload(c, 0, cur);
    int step = 0, wrong = 0, a = 0;   // a = the buffer that holds the data (0 = buffer 1)
    auto judge = [&](const char *kind, int buf, UINT lv, UINT mk, const std::vector<UINT> &e) {
        step++;
        bool ok = download(c, buf, got); size_t bad = ok ? cmp(kind, got, e, N) : 1;
        GATE(ok && bad == 0, "step %d %s level %u mask %u (buffer %d)", step, kind, lv, mk, buf + 1);
        if (bad) wrong++;
        if (resync && bad) upload(c, buf, e);
        else if (ok) { /* continue on what the GPU produced */ }
        cur = (resync || !ok) ? e : got;
    };
    for (UINT level = 2; level <= 512; level *= 2) {
        setcb(c, level, level, H, W); bitonic(c, 0, N / 512);
        exp = cur; cpu_bitonic(exp, level, level); judge("bitonic", 0, level, level, exp);
    }
    for (UINT level = 1024; level <= N; level *= 2) {
        UINT lv = level / 512, mk = (level & ~N) / 512;
        setcb(c, lv, mk, W, H);
        transpose(c, 0, 1, W, H); exp.assign(N, 0); cpu_transpose(cur, exp, W, H); judge("transpose", 1, lv, mk, exp);
        bitonic(c, 1, N / 512); { std::vector<UINT> e2 = cur; cpu_bitonic(e2, lv, mk); judge("bitonic", 1, lv, mk, e2); }
        setcb(c, 512, level, H, W);
        transpose(c, 1, 0, H, W); exp.assign(N, 0); cpu_transpose(cur, exp, H, W); judge("transpose", 0, 512, level, exp);
        bitonic(c, 0, N / 512); { std::vector<UINT> e2 = cur; cpu_bitonic(e2, 512, level); judge("bitonic", 0, 512, level, e2); }
        a = 0;
    }
    (void)a;
    printf("steps: %d dispatches, %d wrong\n", step, wrong);
    std::vector<UINT> fin; download(c, 0, fin);
    size_t bad = 0; for (UINT i = 0; i < N; i++) if (fin[i] != sorted[i]) bad++;
    GATE(wrong == 0, "no wrong dispatch of the sequence");
    if (!resync) GATE(bad == 0, "final buffer equals the sorted data (%zu words differ)", bad);
}


// ---- micro kernels (CSSORT2 step 2): which piece of the BitonicSort body is wrong on the hardware.  Each one: 1..4 groups of 512 threads over Data (UAV u0), CB = {level, mask, w, h}.
static const char *MICRO =
"cbuffer CB : register( b0 ) { unsigned int g_iLevel; unsigned int g_iLevelMask; unsigned int g_iWidth; unsigned int g_iHeight; };\n"
"RWStructuredBuffer<unsigned int> Data : register( u0 );\n"
"groupshared unsigned int sh[512];\n"
"[numthreads(512,1,1)] void m_copy(uint3 DTid : SV_DispatchThreadID, uint GI : SV_GroupIndex) { sh[GI] = Data[DTid.x]; GroupMemoryBarrierWithGroupSync(); Data[DTid.x] = sh[GI]; }\n"
"[numthreads(512,1,1)] void m_swap1(uint3 DTid : SV_DispatchThreadID, uint GI : SV_GroupIndex) { sh[GI] = Data[DTid.x]; GroupMemoryBarrierWithGroupSync(); Data[DTid.x] = sh[GI ^ 1]; }\n"
"[numthreads(512,1,1)] void m_swapj(uint3 DTid : SV_DispatchThreadID, uint GI : SV_GroupIndex) { sh[GI] = Data[DTid.x]; GroupMemoryBarrierWithGroupSync(); Data[DTid.x] = sh[GI ^ g_iLevel]; }\n"
"[numthreads(512,1,1)] void m_bool(uint3 DTid : SV_DispatchThreadID, uint GI : SV_GroupIndex) { Data[DTid.x] = ((bool)(g_iLevelMask & DTid.x)) ? 0x11111111u : 0x22222222u; }\n"
"[numthreads(512,1,1)] void m_cmp(uint3 DTid : SV_DispatchThreadID, uint GI : SV_GroupIndex) { sh[GI] = Data[DTid.x]; GroupMemoryBarrierWithGroupSync(); Data[DTid.x] = (sh[GI & ~1u] <= sh[GI | 1u]) ? 1u : 0u; }\n"
"[numthreads(512,1,1)] void m_cmpeq(uint3 DTid : SV_DispatchThreadID, uint GI : SV_GroupIndex) { sh[GI] = Data[DTid.x]; GroupMemoryBarrierWithGroupSync(); Data[DTid.x] = ((sh[GI & ~1u] <= sh[GI | 1u]) == (bool)(g_iLevelMask & DTid.x)) ? 1u : 0u; }\n"
"[numthreads(512,1,1)] void m_sel(uint3 DTid : SV_DispatchThreadID, uint GI : SV_GroupIndex) { sh[GI] = Data[DTid.x]; GroupMemoryBarrierWithGroupSync(); Data[DTid.x] = ((sh[GI & ~1u] <= sh[GI | 1u]) == (bool)(g_iLevelMask & DTid.x)) ? sh[GI ^ 1u] : sh[GI]; }\n"
"[numthreads(512,1,1)] void m_one(uint3 DTid : SV_DispatchThreadID, uint GI : SV_GroupIndex) { sh[GI] = Data[DTid.x]; GroupMemoryBarrierWithGroupSync(); unsigned int result = ((sh[GI & ~1u] <= sh[GI | 1u]) == (bool)(g_iLevelMask & DTid.x)) ? sh[GI ^ 1u] : sh[GI]; GroupMemoryBarrierWithGroupSync(); sh[GI] = result; GroupMemoryBarrierWithGroupSync(); Data[DTid.x] = sh[GI]; }\n"
"[numthreads(32,1,1)] void m_one32(uint3 DTid : SV_DispatchThreadID, uint GI : SV_GroupIndex) { sh[GI] = Data[DTid.x]; GroupMemoryBarrierWithGroupSync(); unsigned int result = ((sh[GI & ~1u] <= sh[GI | 1u]) == (bool)(g_iLevelMask & DTid.x)) ? sh[GI ^ 1u] : sh[GI]; GroupMemoryBarrierWithGroupSync(); sh[GI] = result; GroupMemoryBarrierWithGroupSync(); Data[DTid.x] = sh[GI]; }\n"
"[numthreads(512,1,1)] void m_gi(uint3 DTid : SV_DispatchThreadID, uint GI : SV_GroupIndex) { Data[DTid.x] = GI * 4096u + (DTid.x & 0xfffu); }\n";

struct MK { const char *name; UINT threads; };
static const MK MKS[] = {{"m_copy", 512}, {"m_swap1", 512}, {"m_swapj", 512}, {"m_bool", 512}, {"m_cmp", 512}, {"m_cmpeq", 512}, {"m_sel", 512}, {"m_one", 512}, {"m_one32", 32}, {"m_gi", 512}};

static UINT cpu_micro(const char *k, const std::vector<UINT> &d, UINT i, UINT lvl, UINT mask, UINT threads)
{
    UINT gi = i % threads, g0 = i - gi;
    auto S = [&](UINT x) { return d[g0 + x]; };
    bool bm = (mask & i) != 0;
    if (!strcmp(k, "m_copy")) return d[i];
    if (!strcmp(k, "m_swap1")) return S(gi ^ 1);
    if (!strcmp(k, "m_swapj")) return S(gi ^ lvl);
    if (!strcmp(k, "m_bool")) return bm ? 0x11111111u : 0x22222222u;
    if (!strcmp(k, "m_cmp")) return S(gi & ~1u) <= S(gi | 1u) ? 1 : 0;
    if (!strcmp(k, "m_cmpeq")) return ((S(gi & ~1u) <= S(gi | 1u)) == bm) ? 1 : 0;
    if (!strcmp(k, "m_sel") || !strcmp(k, "m_one") || !strcmp(k, "m_one32")) return ((S(gi & ~1u) <= S(gi | 1u)) == bm) ? S(gi ^ 1) : S(gi);
    if (!strcmp(k, "m_gi")) return gi * 4096u + (i & 0xfffu);
    return 0;
}
static void test_micro(Ctx &c)
{
    ComPtr<ID3DBlob> b, e;
    for (auto &mk : MKS) {
        b.Reset(); e.Reset();
        HRESULT hr = D3DCompile(MICRO, strlen(MICRO), "micro.hlsl", nullptr, nullptr, mk.name, "cs_5_0", 0, 0, &b, &e);
        if (FAILED(hr)) { printf("FAIL compile %s %s\n", mk.name, e ? (char *)e->GetBufferPointer() : ""); g_fail++; continue; }
        ComPtr<ID3D11ComputeShader> cs; c.dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &cs);
        struct { UINT lv, mk; } cfg[] = {{2, 2}, {1, 0}, {4, 4}, {2, 0}, {1, 1}};
        for (auto &cf : cfg) for (UINT groups : {1u, 2u}) {
            UINT n = groups * (mk.threads == 512 ? 512u : 32u);
            std::vector<UINT> d(c.n, 0), got; srand(11 + cf.lv);
            for (UINT i = 0; i < n; i++) d[i] = ((UINT)rand() << 16) ^ (UINT)rand();
            upload(c, 0, d); setcb(c, cf.lv, cf.mk, 512, c.n / 512);
            ID3D11ShaderResourceView *ns = nullptr; c.ctx->CSSetShaderResources(0, 1, &ns);
            ID3D11UnorderedAccessView *uv = c.uav[0].Get(); UINT ic = 0; c.ctx->CSSetUnorderedAccessViews(0, 1, &uv, &ic);
            c.ctx->CSSetShader(cs.Get(), nullptr, 0); c.ctx->Dispatch(groups, 1, 1);
            bool ok = download(c, 0, got); size_t bad = 0, first = (size_t)-1; std::string map;
            for (UINT i = 0; ok && i < n; i++) { UINT x = cpu_micro(mk.name, d, i, cf.lv, cf.mk, mk.threads); bool w = got[i] != x; if (w) { if (!bad) first = i; bad++; } if (i < 64) map += w ? 'X' : '.'; }
            GATE(ok && bad == 0, "%s groups %u level %u mask %u: %zu of %u wrong, first %lld, lanes0-63 %s", mk.name, groups, cf.lv, cf.mk, bad, n, (long long)first, map.c_str());
            if (bad) for (UINT i = (UINT)first, shown = 0; i < n && shown < 4; i++) { UINT x = cpu_micro(mk.name, d, i, cf.lv, cf.mk, mk.threads); if (got[i] != x) { printf("    [%u] in %08x got %08x exp %08x\n", i, d[i], got[i], x); shown++; } }
        }
    }
}

// ---- sanity matrix (CSSORT2 step 3): the plain kernel Data[i] = i * 3 + 1 over buffer-creation / upload / group-size / constant-buffer variants
static const char *SAN =
"cbuffer CB : register( b0 ) { unsigned int c0; unsigned int c1; unsigned int c2; unsigned int c3; };\n"
"RWStructuredBuffer<unsigned int> Data : register( u0 );\n"
"[numthreads(64,1,1)] void s64(uint3 DTid : SV_DispatchThreadID) { Data[DTid.x] = DTid.x * 3u + 1u; }\n"
"[numthreads(256,1,1)] void s256(uint3 DTid : SV_DispatchThreadID) { Data[DTid.x] = DTid.x * 3u + 1u; }\n"
"[numthreads(512,1,1)] void s512(uint3 DTid : SV_DispatchThreadID) { Data[DTid.x] = DTid.x * 3u + 1u; }\n"
"[numthreads(512,1,1)] void s512cb(uint3 DTid : SV_DispatchThreadID) { Data[DTid.x] = DTid.x * 3u + 1u + c2; }\n"
"groupshared unsigned int g[512];\n"
"[numthreads(512,1,1)] void s512sh(uint3 DTid : SV_DispatchThreadID, uint GI : SV_GroupIndex) { g[GI] = DTid.x * 3u + 1u; GroupMemoryBarrierWithGroupSync(); Data[DTid.x] = g[GI]; }\n"
"[numthreads(512,1,1)] void s512rev(uint3 DTid : SV_DispatchThreadID, uint GI : SV_GroupIndex) { g[GI] = DTid.x * 3u + 1u; GroupMemoryBarrierWithGroupSync(); Data[DTid.x] = g[GI ^ 1u]; }\n";

static void test_san(Ctx &c)
{
    struct K { const char *name; UINT thr; bool cb; } ks[] = {{"s64", 64, false}, {"s256", 256, false}, {"s512", 512, false}, {"s512cb", 512, true}, {"s512sh", 512, false}, {"s512rev", 512, false}};
    ComPtr<ID3DBlob> b, e;
    for (auto &k : ks) {
        b.Reset(); e.Reset();
        HRESULT hr = D3DCompile(SAN, strlen(SAN), "san.hlsl", nullptr, nullptr, k.name, "cs_5_0", 0, 0, &b, &e);
        if (FAILED(hr)) { printf("FAIL compile %s %s\n", k.name, e ? (char *)e->GetBufferPointer() : ""); g_fail++; continue; }
        ComPtr<ID3D11ComputeShader> cs; c.dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &cs);
        for (int bindsrv = 0; bindsrv < 2; bindsrv++) for (int initdata = 0; initdata < 2; initdata++) for (int docb = 0; docb < 2; docb++) {
            if (k.cb && !docb) continue;
            UINT n = 1024;
            std::vector<UINT> d(n, 0xaaaaaaaau);
            D3D11_BUFFER_DESC bd = {}; bd.ByteWidth = n * 4; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | (bindsrv ? D3D11_BIND_SHADER_RESOURCE : 0);
            bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; bd.StructureByteStride = 4;
            D3D11_SUBRESOURCE_DATA sd = {}; sd.pSysMem = d.data();
            ComPtr<ID3D11Buffer> buf; ComPtr<ID3D11UnorderedAccessView> uv;
            if (FAILED(c.dev->CreateBuffer(&bd, initdata ? &sd : nullptr, &buf))) { printf("FAIL CreateBuffer\n"); g_fail++; continue; }
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {}; ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = n;
            c.dev->CreateUnorderedAccessView(buf.Get(), &ud, &uv);
            if (!initdata) c.ctx->UpdateSubresource(buf.Get(), 0, nullptr, d.data(), 0, 0);
            if (docb) setcb(c, 1, 2, 5, 4);
            UINT ic = (UINT)-1; ID3D11UnorderedAccessView *u = uv.Get(); c.ctx->CSSetUnorderedAccessViews(0, 1, &u, &ic);
            c.ctx->CSSetShader(cs.Get(), nullptr, 0); c.ctx->Dispatch(n / k.thr, 1, 1);
            D3D11_BUFFER_DESC sb = {}; sb.ByteWidth = n * 4; sb.Usage = D3D11_USAGE_STAGING; sb.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sb.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; sb.StructureByteStride = 4;
            ComPtr<ID3D11Buffer> st; c.dev->CreateBuffer(&sb, nullptr, &st);
            c.ctx->CopyResource(st.Get(), buf.Get());
            D3D11_MAPPED_SUBRESOURCE m; size_t bad = n, nones = 0;
            if (SUCCEEDED(c.ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                const UINT *p = (const UINT *)m.pData; bad = 0;
                bool rev = !strcmp(k.name, "s512rev");
                for (UINT i = 0; i < n; i++) { UINT x = (rev ? (i ^ 1u) : i) * 3u + 1u + (k.cb ? 5u : 0u); if (p[i] != x) bad++; if (p[i] == 0xaaaaaaaau) nones++; }
                c.ctx->Unmap(st.Get(), 0);
            }
            GATE(bad == 0, "san %s srv %d initdata %d cb %d: %zu of %u wrong (%zu untouched)", k.name, bindsrv, initdata, docb, bad, n, nones);
        }
    }
}

// ---- san2: the BasicCompute11 differences: shader before UAV, unbind after the dispatch, non-structured staging buffer, CB, SRV bound (null) on t0
static void test_san2(Ctx &c)
{
    struct K { const char *name; UINT thr; } ks[] = {{"s64", 64}, {"s512", 512}, {"s512sh", 512}};
    ComPtr<ID3DBlob> b, e;
    for (auto &k : ks) {
        b.Reset(); e.Reset();
        if (FAILED(D3DCompile(SAN, strlen(SAN), "san.hlsl", nullptr, nullptr, k.name, "cs_5_0", 0, 0, &b, &e))) { printf("FAIL compile\n"); g_fail++; continue; }
        ComPtr<ID3D11ComputeShader> cs; c.dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &cs);
        for (int shfirst = 0; shfirst < 2; shfirst++) for (int unbind = 0; unbind < 2; unbind++) for (int stgmisc = 0; stgmisc < 2; stgmisc++) for (int cbset = 0; cbset < 2; cbset++) for (int flush = 0; flush < 2; flush++) {
            UINT n = 1024; std::vector<UINT> d(n, 0xaaaaaaaau);
            D3D11_BUFFER_DESC bd = {}; bd.ByteWidth = n * 4; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
            bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; bd.StructureByteStride = 4;
            D3D11_SUBRESOURCE_DATA sd = {}; sd.pSysMem = d.data();
            ComPtr<ID3D11Buffer> buf; ComPtr<ID3D11UnorderedAccessView> uv;
            c.dev->CreateBuffer(&bd, &sd, &buf);
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {}; ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = n;
            c.dev->CreateUnorderedAccessView(buf.Get(), &ud, &uv);
            ID3D11UnorderedAccessView *u = uv.Get(), *nu = nullptr;
            if (shfirst) c.ctx->CSSetShader(cs.Get(), nullptr, 0);
            if (cbset) setcb(c, 1, 2, 5, 4);
            c.ctx->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
            if (!shfirst) c.ctx->CSSetShader(cs.Get(), nullptr, 0);
            c.ctx->Dispatch(n / k.thr, 1, 1);
            if (unbind) { c.ctx->CSSetShader(nullptr, nullptr, 0); c.ctx->CSSetUnorderedAccessViews(0, 1, &nu, nullptr); }
            if (flush) c.ctx->Flush();
            D3D11_BUFFER_DESC sb = {}; sb.ByteWidth = n * 4; sb.Usage = D3D11_USAGE_STAGING; sb.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (stgmisc) { sb.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; sb.StructureByteStride = 4; }
            ComPtr<ID3D11Buffer> st; c.dev->CreateBuffer(&sb, nullptr, &st);
            c.ctx->CopyResource(st.Get(), buf.Get());
            D3D11_MAPPED_SUBRESOURCE m; size_t bad = n, nones = 0;
            if (SUCCEEDED(c.ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                const UINT *p = (const UINT *)m.pData; bad = 0;
                for (UINT i = 0; i < n; i++) { UINT x = i * 3u + 1u; if (p[i] != x) bad++; if (p[i] == 0xaaaaaaaau) nones++; }
                c.ctx->Unmap(st.Get(), 0);
            }
            GATE(bad == 0, "san2 %s shaderfirst %d unbind %d stagingstructured %d cb %d flush %d: %zu of %u wrong (%zu untouched)", k.name, shfirst, unbind, stgmisc, cbset, flush, bad, n, nones);
        }
    }
}

// ---- CSSORT3: does the transpose go wrong with the number of groups (co-resident groups on a core)?  Steps showed: 16..128 words wide transposes pass, the 512 x 512 one (1024 groups) has 128..224 wrong words.
// trbig: the sample's transpose at growing sizes (stops after the first wrong size).  tgm: plain groupshared copy kernels (1-D 256 threads / 2-D 16 x 16, 1024 B of groupshared) over 4 .. 1024 groups.
static void test_trbig(Ctx &c)
{
    UINT dims[][2] = {{64, 64}, {128, 128}, {256, 128}, {256, 256}, {512, 128}, {512, 256}, {128, 512}, {512, 512}};
    for (auto &dm : dims) {
        UINT w = dm[0], h = dm[1], n = w * h; if (n > c.n) continue;
        std::vector<UINT> d(c.n, 0), z(c.n, 0xdeadbeef), got, exp(c.n, 0xdeadbeef);
        for (UINT i = 0; i < n; i++) d[i] = 0x1000000u + i;
        upload(c, 0, d); upload(c, 1, z); setcb(c, 0, 0, w, h); transpose(c, 0, 1, w, h);
        cpu_transpose(d, exp, w, h);
        bool ok = download(c, 1, got); size_t bad = ok ? cmp("transpose", got, exp, n) : 1;
        GATE(ok && bad == 0, "trbig %ux%u (%u groups)", w, h, (w / 16) * (h / 16));
        if (bad) break;
    }
}
static const char *TGM =
"RWStructuredBuffer<unsigned int> Data : register( u0 );\n"
"groupshared unsigned int sh[256];\n"
"[numthreads(256,1,1)] void t1d(uint3 DTid : SV_DispatchThreadID, uint GI : SV_GroupIndex) { sh[GI] = Data[DTid.x]; GroupMemoryBarrierWithGroupSync(); Data[DTid.x] = sh[GI ^ 15u]; }\n"
"[numthreads(16,16,1)] void t2d(uint3 DTid : SV_DispatchThreadID, uint GI : SV_GroupIndex, uint3 Gid : SV_GroupID) { sh[GI] = Data[(Gid.y * 32u + Gid.x) * 256u + GI]; GroupMemoryBarrierWithGroupSync(); Data[(Gid.y * 32u + Gid.x) * 256u + GI] = sh[GI ^ 15u]; }\n";
static void test_tgm(Ctx &c)
{
    ComPtr<ID3DBlob> b, e;
    for (int k = 0; k < 2; k++) {
        const char *nm = k ? "t2d" : "t1d";
        b.Reset(); e.Reset();
        if (FAILED(D3DCompile(TGM, strlen(TGM), "tgm.hlsl", nullptr, nullptr, nm, "cs_5_0", 0, 0, &b, &e))) { printf("FAIL compile %s\n", nm); g_fail++; continue; }
        ComPtr<ID3D11ComputeShader> cs; c.dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &cs);
        for (UINT groups : {4u, 16u, 64u, 256u, 1024u}) {
            UINT n = groups * 256; if (n > c.n) continue;
            std::vector<UINT> d(c.n, 0), got; for (UINT i = 0; i < n; i++) d[i] = 0x2000000u + i;
            upload(c, 0, d);
            ID3D11ShaderResourceView *ns = nullptr; c.ctx->CSSetShaderResources(0, 1, &ns);
            ID3D11UnorderedAccessView *uv = c.uav[0].Get(); UINT ic = 0; c.ctx->CSSetUnorderedAccessViews(0, 1, &uv, &ic);
            c.ctx->CSSetShader(cs.Get(), nullptr, 0);
            if (k) c.ctx->Dispatch(groups >= 32 ? 32 : groups, groups >= 32 ? groups / 32 : 1, 1); else c.ctx->Dispatch(groups, 1, 1);
            bool ok = download(c, 0, got); size_t bad = 0, first = (size_t)-1;
            for (UINT i = 0; ok && i < n; i++) { UINT x = d[(i & ~255u) + ((i & 255u) ^ 15u)]; if (got[i] != x) { if (!bad) first = i; bad++; } }
            GATE(ok && bad == 0, "tgm %s groups %u: %zu of %u wrong, first %lld", nm, groups, bad, n, (long long)first);
        }
    }
}

int main(int argc, char **argv)
{
    std::string pick = "ours", mode = "all"; bool resync = true;
    for (int i = 1; i < argc; i++) { std::string a = argv[i]; if (a == "--adapter" && i + 1 < argc) pick = argv[++i]; else if (a == "--mode" && i + 1 < argc) mode = argv[++i]; else if (a == "--noresync") resync = false;
        else { printf("usage: cssortprobe [--adapter ours|warp|N] [--mode all|bit|tr|trbig|tgm|steps|micro|san] [--noresync]\n"); return 2; } }
    Ctx c;
    if (!setup(c, 512 * 512, pick)) return 2;
    if (mode == "all" || mode == "bit") test_bit(c);
    if (mode == "all" || mode == "tr") test_tr(c);
    if (mode == "trbig") test_trbig(c);
    if (mode == "tgm") test_tgm(c);
    if (mode == "micro") test_micro(c);
    if (mode == "san") test_san(c);
    if (mode == "san2") test_san2(c);
    if (mode == "all" || mode == "steps") test_steps(c, resync);
    printf("cssortprobe: %d failure(s)\n", g_fail);
    return g_fail ? 3 : 0;
}
