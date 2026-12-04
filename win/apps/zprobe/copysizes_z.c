// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* copysizes_z: what does SV_Position.z read as in a pixel program?  (ZONLYPIPE; the name matches the UmdAllowExe entry copysizes*)
 * Draws a full-screen triangle at z = 0, 0.25, 0.5, 1 into a 64x64 R32G32B32A32_FLOAT target; the pixel program returns float4(pos.z, pos.z * 2, 0, 1).  Prints the centre pixel.
 * Usage: copysizes_z.exe [--adapter hw|warp] */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <wchar.h>

static const char *vs_src = "float4 main(float3 p : POSITION) : SV_Position { return float4(p, 1); }";
static const char *ps_src = "float4 main(float4 p : SV_Position) : SV_Target { return float4(p.z, p.z * 2, 0, 1); }";

int main(int argc, char **argv)
{
    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL; IDXGIFactory1 *fac; IDXGIAdapter1 *ad = NULL, *pick = NULL;
    ID3DBlob *vsb, *psb, *err = NULL; ID3D11VertexShader *vs; ID3D11PixelShader *ps; ID3D11InputLayout *il;
    ID3D11Texture2D *rt, *st; ID3D11RenderTargetView *rtv; ID3D11Buffer *vb;
    D3D11_TEXTURE2D_DESC td; D3D11_INPUT_ELEMENT_DESC ie = { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
    D3D11_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
    int warp = 0, i; UINT u;
    static const float zs[4] = { 0.0f, 0.25f, 0.5f, 1.0f };
    UINT fmt = DXGI_FORMAT_R32G32B32A32_FLOAT;
    D3D_FEATURE_LEVEL fl;

    for (i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--adapter") && i + 1 < argc)
            warp = !strcmp(argv[++i], "warp");
        else if (!strcmp(argv[i], "--fmt") && i + 1 < argc)
            fmt = (UINT)atoi(argv[++i]);
    CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac);
    for (u = 0; IDXGIFactory1_EnumAdapters1(fac, u, &ad) == S_OK; u++) {
        DXGI_ADAPTER_DESC1 d; IDXGIAdapter1_GetDesc1(ad, &d);
        printf("adapter %u: %ls flags %x\n", u, d.Description, d.Flags);
        if (!pick && !warp && wcsstr(d.Description, L"AGX")) pick = ad;
    }
    if (D3D11CreateDevice(warp ? NULL : (IDXGIAdapter *)pick, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx) != S_OK) { printf("no device\n"); return 2; }
    if (D3DCompile(vs_src, strlen(vs_src), NULL, NULL, NULL, "main", "vs_4_0", 0, 0, &vsb, &err) != S_OK || D3DCompile(ps_src, strlen(ps_src), NULL, NULL, NULL, "main", "ps_4_0", 0, 0, &psb, &err) != S_OK) { printf("compile failed\n"); return 2; }
    ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(vsb), ID3D10Blob_GetBufferSize(vsb), NULL, &vs);
    ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(psb), ID3D10Blob_GetBufferSize(psb), NULL, &ps);
    ID3D11Device_CreateInputLayout(dev, &ie, 1, ID3D10Blob_GetBufferPointer(vsb), ID3D10Blob_GetBufferSize(vsb), &il);
    memset(&td, 0, sizeof td); td.Width = td.Height = 64; td.MipLevels = td.ArraySize = 1; td.Format = (DXGI_FORMAT)fmt; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Device_CreateTexture2D(dev, &td, NULL, &rt);
    ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)rt, NULL, &rtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Device_CreateTexture2D(dev, &td, NULL, &st);
    ID3D11DeviceContext_IASetInputLayout(ctx, il);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
    for (i = 0; i < 4; i++) {
        float v[9] = { -1, -1, 0, -1, 3, 0, 3, -1, 0 }, clr[4] = { 0.5f, 0.5f, 0.5f, 0.5f };
        D3D11_BUFFER_DESC bd; D3D11_SUBRESOURCE_DATA sd; D3D11_MAPPED_SUBRESOURCE m; UINT stride = 12, off = 0;
        v[2] = v[5] = v[8] = zs[i];
        memset(&bd, 0, sizeof bd); bd.ByteWidth = sizeof v; bd.BindFlags = D3D11_BIND_VERTEX_BUFFER; sd.pSysMem = v; sd.SysMemPitch = sd.SysMemSlicePitch = 0;
        ID3D11Device_CreateBuffer(dev, &bd, &sd, &vb);
        ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 1, &vb, &stride, &off);
        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, clr);
        ID3D11DeviceContext_Draw(ctx, 3, 0);
        ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)st, (ID3D11Resource *)rt);
        if (ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m) == S_OK) {
            if (fmt == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                const float *p = (const float *)((const char *)m.pData + 32 * m.RowPitch) + 32 * 4;
                printf("z %.4f -> centre rgba %.5f %.5f %.5f %.5f\n", zs[i], p[0], p[1], p[2], p[3]);
            } else {
                const unsigned char *p = (const unsigned char *)m.pData + 32 * m.RowPitch + 32 * 4;
                printf("z %.4f -> centre rgba8 %u %u %u %u\n", zs[i], p[0], p[1], p[2], p[3]);
            }
            ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, 0);
        }
        ID3D11Buffer_Release(vb);
    }
    return 0;
}
