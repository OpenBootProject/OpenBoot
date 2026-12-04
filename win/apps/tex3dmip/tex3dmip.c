// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* tex3dmip: tag probe of Texture3D R32_UINT with MipLevels > 1 (TEXMIP3D).  Every texel holds its own id (L<<24 | z<<16 | y<<8 | x); a pixel shader Loads
 * every (x,y,z,L) of the SRV and writes the id it read to an R32_UINT render target; the exe prints where each Load landed ("got id" decoded) and a summary.
 * Usage: copysizes_tex3dmip.exe [--selftest] [--shape WxHxD] [--levels N] [--init] [--verbose]
 *   default: shapes 2x2x4, 4x4x4, 8x4x2, 5x3x3 at 2 and 3 levels (levels clipped to the full chain).  --init: initial data instead of UpdateSubresource.
 * Output lines: "case SHAPE lv N upload U: OK | n BAD" and, per BAD Load, "  L l z z y y x x -> got L' z' y' x'" (or "got 0x........" for a non-id value).  Exit 0 if all OK. */
#define _CRT_SECURE_NO_WARNINGS
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char g_hlsl[] =
    "cbuffer C : register(b0) { uint4 dim; uint4 cnt; };\n"          /* dim = (w,h,d,levels) of level 0 */
    "Texture3D<uint> t : register(t0);\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
    "  float2 c = float2(id & 1, id >> 1);\n"
    "  return float4(c.x * 2 - 1, 1 - c.y * 2, 0, 1); }\n"
    "uint ps(float4 pos : SV_Position) : SV_Target {\n"
    "  uint idx = (uint)pos.x, L = (uint)pos.y;\n"
    "  uint lw = max(dim.x >> L, 1u), lh = max(dim.y >> L, 1u), ld = max(dim.z >> L, 1u);\n"
    "  if (L >= dim.w || idx >= lw * lh * ld) return 0xffffffffu;\n"
    "  uint x = idx % lw, y = (idx / lw) % lh, z = idx / (lw * lh);\n"
    "  return t.Load(int4(x, y, z, L)).r; }\n";

static int g_verbose, g_init, g_map;
static int g_total, g_pass;

static unsigned long long our_off(unsigned w, unsigned h, unsigned dp, unsigned L, unsigned z)
{   /* make_linear: row 64 aligned, level offsets 256 aligned, slice = rb * rows */
    unsigned long long off = 0, rb, so = 0;
    for (unsigned l = 0; l <= L; l++) {
        unsigned lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1, ld = dp >> l ? dp >> l : 1;
        rb = ((unsigned long long)lw * 4 + 63) / 64 * 64; so = rb * lh;
        if (l == L) return off + z * so;
        off = (off + so * ld + 255) / 256 * 256;
    }
    return 0;
}

static unsigned mx(unsigned v, int l) { v >>= l; return v ? v : 1; }

static ID3DBlob *compile(const char *entry, const char *target)
{
    ID3DBlob *b = NULL, *e = NULL;
    HRESULT hr = D3DCompile(g_hlsl, sizeof g_hlsl - 1, "tex3dmip.hlsl", NULL, NULL, entry, target, 0, 0, &b, &e);

    if (FAILED(hr)) { printf("tex3dmip: D3DCompile %s hr 0x%08lx %s\n", entry, (unsigned long)hr, e ? (char *)ID3D10Blob_GetBufferPointer(e) : ""); return NULL; }
    return b;
}

struct dev { ID3D11Device *d; ID3D11DeviceContext *c; ID3D11VertexShader *vs; ID3D11PixelShader *ps; ID3D11Buffer *cb; };

static int dev_init(struct dev *v, IDXGIAdapter *ad, int warp)
{
    ID3DBlob *vb, *pb;
    D3D11_BUFFER_DESC cd;
    HRESULT hr = D3D11CreateDevice(warp ? NULL : ad, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &v->d, NULL, &v->c);

    if (FAILED(hr)) { printf("tex3dmip: D3D11CreateDevice hr 0x%08lx\n", (unsigned long)hr); return 0; }
    vb = compile("vs", "vs_4_0"); pb = compile("ps", "ps_4_0");
    if (!vb || !pb) return 0;
    if (FAILED(ID3D11Device_CreateVertexShader(v->d, ID3D10Blob_GetBufferPointer(vb), ID3D10Blob_GetBufferSize(vb), NULL, &v->vs)) ||
        FAILED(ID3D11Device_CreatePixelShader(v->d, ID3D10Blob_GetBufferPointer(pb), ID3D10Blob_GetBufferSize(pb), NULL, &v->ps))) { printf("tex3dmip: shader create failed\n"); return 0; }
    memset(&cd, 0, sizeof cd);
    cd.ByteWidth = 32; cd.Usage = D3D11_USAGE_DEFAULT; cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    return SUCCEEDED(ID3D11Device_CreateBuffer(v->d, &cd, NULL, &v->cb));
}

/* run one case; got[L][z][y][x] filled (0xffffffff = not read).  Returns 0 ok. */
static int run_case(struct dev *v, unsigned w, unsigned h, unsigned dp, int levels, unsigned *out /* [4 * 512] */, unsigned *cpu /* per level cpu readback ok count */)
{
    D3D11_TEXTURE3D_DESC td;
    D3D11_TEXTURE2D_DESC rd;
    D3D11_SUBRESOURCE_DATA sd[5];
    ID3D11Texture3D *t = NULL, *stg = NULL;
    ID3D11Texture2D *rt = NULL, *rstg = NULL;
    ID3D11ShaderResourceView *srv = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    D3D11_VIEWPORT vp;
    D3D11_MAPPED_SUBRESOURCE m;
    unsigned *data[5] = { 0 }, cb[8];
    int l, rc = 1;

    memset(&td, 0, sizeof td);
    td.Width = w; td.Height = h; td.Depth = dp; td.MipLevels = levels; td.Format = DXGI_FORMAT_R32_UINT; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    for (l = 0; l < levels; l++) {
        unsigned lw = mx(w, l), lh = mx(h, l), ld = mx(dp, l), x, y, z;
        data[l] = (unsigned *)malloc((size_t)lw * lh * ld * 4);
        for (z = 0; z < ld; z++) for (y = 0; y < lh; y++) for (x = 0; x < lw; x++) data[l][(z * lh + y) * lw + x] = 0x80000000u | ((unsigned)l << 24) | (z << 16) | (y << 8) | x;
        sd[l].pSysMem = data[l]; sd[l].SysMemPitch = lw * 4; sd[l].SysMemSlicePitch = lw * lh * 4;
    }
    if (FAILED(ID3D11Device_CreateTexture3D(v->d, &td, g_init ? sd : NULL, &t))) { printf("tex3dmip: CreateTexture3D failed\n"); goto done; }
    if (!g_init)
        for (l = 0; l < levels; l++) {
            unsigned lw = mx(w, l), lh = mx(h, l);
            ID3D11DeviceContext_UpdateSubresource(v->c, (ID3D11Resource *)t, (UINT)l, NULL, data[l], lw * 4, lw * lh * 4);
        }
    if (FAILED(ID3D11Device_CreateShaderResourceView(v->d, (ID3D11Resource *)t, NULL, &srv))) { printf("tex3dmip: SRV failed\n"); goto done; }
    memset(&rd, 0, sizeof rd);
    rd.Width = 512; rd.Height = 4; rd.MipLevels = 1; rd.ArraySize = 1; rd.Format = DXGI_FORMAT_R32_UINT; rd.SampleDesc.Count = 1; rd.Usage = D3D11_USAGE_DEFAULT; rd.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(ID3D11Device_CreateTexture2D(v->d, &rd, NULL, &rt)) || FAILED(ID3D11Device_CreateRenderTargetView(v->d, (ID3D11Resource *)rt, NULL, &rtv))) { printf("tex3dmip: RT failed\n"); goto done; }
    rd.Usage = D3D11_USAGE_STAGING; rd.BindFlags = 0; rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateTexture2D(v->d, &rd, NULL, &rstg))) { printf("tex3dmip: staging failed\n"); goto done; }
    cb[0] = w; cb[1] = h; cb[2] = dp; cb[3] = levels; cb[4] = cb[5] = cb[6] = cb[7] = 0;
    ID3D11DeviceContext_UpdateSubresource(v->c, (ID3D11Resource *)v->cb, 0, NULL, cb, 0, 0);
    { ID3D11Buffer *b = v->cb; ID3D11DeviceContext_VSSetConstantBuffers(v->c, 0, 1, &b); ID3D11DeviceContext_PSSetConstantBuffers(v->c, 0, 1, &b); }
    ID3D11DeviceContext_OMSetRenderTargets(v->c, 1, &rtv, NULL);
    vp.TopLeftX = 0; vp.TopLeftY = 0; vp.Width = 512; vp.Height = 4; vp.MinDepth = 0; vp.MaxDepth = 1;
    ID3D11DeviceContext_RSSetViewports(v->c, 1, &vp);
    ID3D11DeviceContext_IASetPrimitiveTopology(v->c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_VSSetShader(v->c, v->vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(v->c, v->ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(v->c, 0, 1, &srv);
    ID3D11DeviceContext_Draw(v->c, 4, 0);
    ID3D11DeviceContext_CopyResource(v->c, (ID3D11Resource *)rstg, (ID3D11Resource *)rt);
    if (FAILED(ID3D11DeviceContext_Map(v->c, (ID3D11Resource *)rstg, 0, D3D11_MAP_READ, 0, &m))) { printf("tex3dmip: Map failed\n"); goto done; }
    for (l = 0; l < 4; l++) memcpy(out + l * 512, (char *)m.pData + (size_t)l * m.RowPitch, 512 * 4);
    ID3D11DeviceContext_Unmap(v->c, (ID3D11Resource *)rstg, 0);
    /* the CPU side: CopySubresourceRegion of each level to a staging 3-D and Map: should always be the ids (upload / readback share the layout) */
    for (l = 0; l < levels; l++) {
        D3D11_TEXTURE3D_DESC sg = td;
        unsigned lw = mx(w, l), lh = mx(h, l), ld = mx(dp, l), x, y, z, ok = 0;

        sg.MipLevels = 1; sg.Width = lw; sg.Height = lh; sg.Depth = ld; sg.Usage = D3D11_USAGE_STAGING; sg.BindFlags = 0; sg.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture3D(v->d, &sg, NULL, &stg))) { cpu[l] = 0xffffffffu; continue; }
        ID3D11DeviceContext_CopySubresourceRegion(v->c, (ID3D11Resource *)stg, 0, 0, 0, 0, (ID3D11Resource *)t, (UINT)l, NULL);
        if (SUCCEEDED(ID3D11DeviceContext_Map(v->c, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &m))) {
            for (z = 0; z < ld; z++) for (y = 0; y < lh; y++) for (x = 0; x < lw; x++)
                ok += *(unsigned *)((char *)m.pData + (size_t)z * m.DepthPitch + (size_t)y * m.RowPitch + x * 4) == (0x80000000u | ((unsigned)l << 24) | (z << 16) | (y << 8) | x);
            ID3D11DeviceContext_Unmap(v->c, (ID3D11Resource *)stg, 0);
            cpu[l] = ok;
        } else cpu[l] = 0xffffffffu;
        ID3D11Texture3D_Release(stg); stg = NULL;
    }
    rc = 0;
done:
    for (l = 0; l < 5; l++) free(data[l]);
    if (srv) ID3D11ShaderResourceView_Release(srv);
    if (rtv) ID3D11RenderTargetView_Release(rtv);
    if (rt) ID3D11Texture2D_Release(rt);
    if (rstg) ID3D11Texture2D_Release(rstg);
    if (t) ID3D11Texture3D_Release(t);
    return rc;
}

static IDXGIAdapter *pick_hw_adapter(IDXGIFactory *f)
{
    IDXGIAdapter *a = NULL;

    for (UINT i = 0; IDXGIFactory_EnumAdapters(f, i, &a) == S_OK; i++) {
        DXGI_ADAPTER_DESC d;

        if (SUCCEEDED(IDXGIAdapter_GetDesc(a, &d)) && !(d.VendorId == 0x1414)) return a;
        IDXGIAdapter_Release(a);
        a = NULL;
    }
    return NULL;
}

int main(int argc, char **argv)
{
    static const unsigned shapes[][3] = { { 2, 2, 4 }, { 4, 4, 4 }, { 8, 4, 2 }, { 5, 3, 3 }, { 4, 2, 8 }, { 8, 8, 8 }, { 16, 4, 4 }, { 16, 2, 4 }, { 16, 2, 8 }, { 16, 1, 8 }, { 16, 1, 4 }, { 16, 8, 2 }, { 16, 4, 8 } };
    int selftest = 0, i, ns, nshape = 13, ls;
    unsigned w0 = 0, h0 = 0, d0 = 0, lmin = 2, lmax = 4;
    struct dev v;
    IDXGIFactory *fac = NULL;
    IDXGIAdapter *ad = NULL;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--selftest")) selftest = 1;
        else if (!strcmp(argv[i], "--init")) g_init = 1;
        else if (!strcmp(argv[i], "--verbose")) g_verbose = 1;
        else if (!strcmp(argv[i], "--levels") && i + 1 < argc) lmin = lmax = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--map")) g_map = 1;
        else if (!strcmp(argv[i], "--shape") && i + 1 < argc) sscanf(argv[++i], "%ux%ux%u", &w0, &h0, &d0);
        else { fprintf(stderr, "usage: tex3dmip [--selftest] [--shape WxHxD] [--init] [--verbose]\n"); return 2; }
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!selftest) {
        if (FAILED(CreateDXGIFactory(&IID_IDXGIFactory, (void **)&fac))) { printf("tex3dmip: CreateDXGIFactory failed\n"); return 1; }
        ad = pick_hw_adapter(fac);
        if (!ad) { printf("tex3dmip: no hardware adapter\n"); return 1; }
        { DXGI_ADAPTER_DESC d; IDXGIAdapter_GetDesc(ad, &d); printf("tex3dmip: adapter %ls vendor 0x%04x upload %s\n", d.Description, d.VendorId, g_init ? "initdata" : "UpdateSubresource"); }
    } else printf("tex3dmip: selftest WARP\n");
    if (!dev_init(&v, ad, selftest)) return 1;
    if (w0) { nshape = 1; }
    for (ns = 0; ns < nshape; ns++) {
        unsigned w = w0 ? w0 : shapes[ns][0], h = w0 ? h0 : shapes[ns][1], dp = w0 ? d0 : shapes[ns][2];
        for (ls = (int)lmin; ls <= (int)lmax; ls++) {
            unsigned out[4 * 512], cpu[5] = { 0 }, nbad = 0, ntot = 0;
            int l;

            { unsigned full = 1, m = w > h ? w : h; m = m > dp ? m : dp; while (m > 1) { m >>= 1; full++; } if ((unsigned)ls > full) continue; }
            memset(out, 0xff, sizeof out);
            if (run_case(&v, w, h, dp, ls, out, cpu)) { printf("case %ux%ux%u lv %d: ERROR\n", w, h, dp, ls); g_total++; continue; }
            for (l = 0; l < ls; l++) {
                unsigned lw = mx(w, l), lh = mx(h, l), ld = mx(dp, l), x, y, z;
                for (z = 0; z < ld; z++) {
                    unsigned g0 = out[l * 512 + (z * lh) * lw], same = 0, bad = 0, wantid;
                    for (y = 0; y < lh; y++) for (x = 0; x < lw; x++) {
                        unsigned want = 0x80000000u | ((unsigned)l << 24) | (z << 16) | (y << 8) | x, got = out[l * 512 + (z * lh + y) * lw + x];
                        ntot++;
                        if (got != want) nbad++, bad++;
                        if ((got & 0x80000000u) && ((got >> 24) & 0x7f) == ((g0 >> 24) & 0x7f) && ((got >> 16) & 0xff) == ((g0 >> 16) & 0xff) && ((got >> 8) & 0xff) == y && (got & 0xff) == x) same++;
                        if (g_verbose && got != want) printf("    L %d z %u y %u x %u -> got 0x%08x\n", l, z, y, x, got);
                    }
                    if (g_map) {
                        static const unsigned pts[4][2] = { { 0, 0 }, { 0, 1 }, { 1, 0 }, { 1, 1 } };
                        printf("    map L %d z %u:", l, z);
                        for (int k = 0; k < 4; k++) {
                            unsigned py = pts[k][0], px = pts[k][1], g;
                            if (py >= lh || px >= lw) { printf(" -"); continue; }
                            g = out[l * 512 + (z * lh + py) * lw + px];
                            if (g & 0x80000000u) printf(" %llu", (unsigned long long)our_off(w, h, dp, (g >> 24) & 0x7f, (g >> 16) & 0xff) + ((g >> 8) & 0xff) * (((unsigned long long)mx(w, (g >> 24) & 0x7f) * 4 + 63) / 64 * 64) + (g & 0xff) * 4);
                            else printf(" Z");
                        }
                        printf("\n");
                    }
                    wantid = 0;
                    if (g0 & 0x80000000u) printf("  L %d z %u: y0x0 -> L %u z %u (our off %llu), %u of %u texels follow (y,x) there, %u bad%s\n", l, z, (g0 >> 24) & 0x7f, (g0 >> 16) & 0xff, (unsigned long long)our_off(w, h, dp, (g0 >> 24) & 0x7f, (g0 >> 16) & 0xff), same, lw * lh, bad, bad ? " *" : "");
                    else printf("  L %d z %u: y0x0 -> 0x%08x (not an id), %u bad *\n", l, z, g0, bad);
                    (void)wantid;
                }
            }
            g_total++;
            if (!nbad) g_pass++;
            printf("case %ux%ux%u lv %d: %s (%u of %u BAD)  cpu-readback ok per level %u %u %u\n", w, h, dp, ls, nbad ? "BAD" : "OK", nbad, ntot, cpu[0], cpu[1], cpu[2]);
        }
    }
    printf("tex3dmip: summary %d/%d cases OK\n", g_pass, g_total);
    return g_pass == g_total ? 0 : 1;
}
