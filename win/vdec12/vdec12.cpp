// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// vdec12.exe - AVD-WDDM.md B2 gate app: hardware H.264 decode through the D3D12 video decode DDI (--d3d12, default) or through ID3D11VideoDecoder over
// D3D11On12 (--d3d11), with a per-frame md5 of the cropped NV12 output (W*H luma, then W*H/2 CbCr; the A4 jobs' ref.md5 form).
//
// Input: a job directory made on the host from an Annex-B stream by tests/agxumd_host/tools/avd/dxva_pack.py (the DXVA buffers packed as Chromium packs them:
// fNNN/pp.bin DXVA_PicParams_H264, qm.bin DXVA_Qmatrix_H264, sl.bin DXVA_Slice_H264_Short[], bs.bin the bitstream buffer, frame.txt with the output surface
// index, the surface count, the size and the PyAV reference md5). The surface indices of pp.bin are the indices of this app's NV12 surfaces.
//
// usage: vdec12.exe <jobdir> [--d3d11] [--frames N] [--adapter I] [--dump FILE]
// exit 0 = every frame with a reference md5 matched and no API call failed.
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <bcrypt.h>
#include <d3d12.h>
#include <d3d12video.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d11on12.h>
#include <dxgi1_6.h>
#include <dxva.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#define CK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { printf("FAIL %s: 0x%08lx (line %d)\n", #x, (unsigned long)hr_, __LINE__); return 2; } } while (0)

static const GUID kH264 = {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};

static bool slurp(const std::string &p, std::vector<unsigned char> &out)
{
    FILE *f = fopen(p.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    out.resize((size_t)n);
    bool ok = n == 0 || fread(out.data(), 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    return ok;
}

static std::string kv(const std::vector<unsigned char> &t, const char *key)
{
    std::string s(t.begin(), t.end()), k = std::string(key) + " ";
    size_t p = 0;
    while (p < s.size()) {
        size_t e = s.find('\n', p); if (e == std::string::npos) e = s.size();
        if (s.compare(p, k.size(), k) == 0) return s.substr(p + k.size(), e - p - k.size());
        p = e + 1;
    }
    return "";
}

static std::string md5hex(const unsigned char *d, size_t n)
{
    BCRYPT_ALG_HANDLE a = nullptr; BCRYPT_HASH_HANDLE h = nullptr; unsigned char m[16]; char out[33];
    BCryptOpenAlgorithmProvider(&a, BCRYPT_MD5_ALGORITHM, nullptr, 0);
    BCryptCreateHash(a, &h, nullptr, 0, nullptr, 0, 0);
    BCryptHashData(h, (PUCHAR)d, (ULONG)n, 0);
    BCryptFinishHash(h, m, 16, 0);
    BCryptDestroyHash(h); BCryptCloseAlgorithmProvider(a, 0);
    for (int i = 0; i < 16; i++) sprintf(out + 2 * i, "%02x", m[i]);
    return out;
}

struct Frame { std::vector<unsigned char> pp, qm, sl, bs, txt; UINT out = 0; std::string ref; };

static bool load(const std::string &dir, UINT i, Frame &f)
{
    char b[600]; snprintf(b, sizeof b, "%s\\f%03u\\", dir.c_str(), i);
    std::string d = b;
    if (!slurp(d + "pp.bin", f.pp) || !slurp(d + "qm.bin", f.qm) || !slurp(d + "sl.bin", f.sl) || !slurp(d + "bs.bin", f.bs) || !slurp(d + "frame.txt", f.txt)) return false;
    f.out = (UINT)atoi(kv(f.txt, "out").c_str());
    f.ref = kv(f.txt, "ref_md5");
    return f.pp.size() == sizeof(DXVA_PicParams_H264) && f.qm.size() == sizeof(DXVA_Qmatrix_H264) && f.sl.size() % sizeof(DXVA_Slice_H264_Short) == 0;
}

static int verdict(UINT i, const std::vector<unsigned char> &nv, const Frame &f, int &match, int &diff, FILE *dump)
{
    std::string m = md5hex(nv.data(), nv.size());
    const bool has = f.ref.size() == 32;
    printf("frame %u md5 %s ref %s %s\n", i, m.c_str(), has ? f.ref.c_str() : "-", !has ? "NOREF" : (m == f.ref ? "MATCH" : "DIFF"));
    if (has) { if (m == f.ref) match++; else diff++; }
    if (dump) fwrite(nv.data(), 1, nv.size(), dump);
    return 0;
}

// ---------------------------------------------------------------- D3D12
static int run12(IDXGIAdapter1 *ad, const std::string &dir, UINT nfr, UINT W, UINT H, UINT nsurf, FILE *dump, int &match, int &diff)
{
    ID3D12Device *dev = nullptr; ID3D12VideoDevice *vd = nullptr;
    CK(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
    CK(dev->QueryInterface(IID_PPV_ARGS(&vd)));
    D3D12_FEATURE_DATA_VIDEO_DECODE_PROFILE_COUNT pc = {};
    CK(vd->CheckFeatureSupport(D3D12_FEATURE_VIDEO_DECODE_PROFILE_COUNT, &pc, sizeof pc));
    printf("d3d12: decode profiles %u\n", pc.ProfileCount);
    D3D12_FEATURE_DATA_VIDEO_DECODE_SUPPORT ds = {};
    ds.Configuration = {kH264, D3D12_BITSTREAM_ENCRYPTION_TYPE_NONE, D3D12_VIDEO_FRAME_CODED_INTERLACE_TYPE_NONE};
    ds.Width = W; ds.Height = H; ds.DecodeFormat = DXGI_FORMAT_NV12; ds.FrameRate = {30, 1}; ds.BitRate = 0;
    CK(vd->CheckFeatureSupport(D3D12_FEATURE_VIDEO_DECODE_SUPPORT, &ds, sizeof ds));
    printf("d3d12: H.264 %ux%u NV12: support 0x%x tier %d config flags 0x%x\n", W, H, ds.SupportFlags, ds.DecodeTier, ds.ConfigurationFlags);
    if (!(ds.SupportFlags & D3D12_VIDEO_DECODE_SUPPORT_FLAG_SUPPORTED)) { printf("FAIL: H.264 decode not supported (VideoDecode = 1 in HKLM\\SOFTWARE\\AgxUmd?)\n"); return 2; }
    D3D12_VIDEO_DECODER_DESC dd = {0, ds.Configuration};
    ID3D12VideoDecoder *dec = nullptr; CK(vd->CreateVideoDecoder(&dd, IID_PPV_ARGS(&dec)));
    D3D12_VIDEO_DECODER_HEAP_DESC hd = {0, ds.Configuration, W, H, DXGI_FORMAT_NV12, {30, 1}, 0, nsurf};
    ID3D12VideoDecoderHeap *vh = nullptr;
    {
        /* AVD.md "B2 fix 2": 131 got E_INVALIDARG here from d3d12core before the UMD (no DDI call). Its ValidateVideoDecoderHeapDesc repeats DECODE_SUPPORT
         * with the heap desc and needs SUPPORTED; print what the runtime answers to the same questions, then try the variants one by one. */
        D3D12_FEATURE_DATA_VIDEO_DECODE_SUPPORT hs = {};
        hs.Configuration = hd.Configuration; hs.Width = hd.DecodeWidth; hs.Height = hd.DecodeHeight; hs.DecodeFormat = hd.Format; hs.FrameRate = hd.FrameRate; hs.BitRate = hd.BitRate;
        HRESULT h1 = vd->CheckFeatureSupport(D3D12_FEATURE_VIDEO_DECODE_SUPPORT, &hs, sizeof hs);
        printf("d3d12: heap-desc DECODE_SUPPORT: hr 0x%08lx support 0x%x tier %d config flags 0x%x\n", (unsigned long)h1, hs.SupportFlags, hs.DecodeTier, hs.ConfigurationFlags);
        D3D12_FEATURE_DATA_VIDEO_DECODER_HEAP_SIZE hz = {hd};
        HRESULT h2 = vd->CheckFeatureSupport(D3D12_FEATURE_VIDEO_DECODER_HEAP_SIZE, &hz, sizeof hz);
        printf("d3d12: DECODER_HEAP_SIZE: hr 0x%08lx L0 %llu L1 %llu\n", (unsigned long)h2, (unsigned long long)hz.MemoryPoolL0Size, (unsigned long long)hz.MemoryPoolL1Size);
        D3D12_FEATURE_DATA_VIDEO_DECODE_FORMAT_COUNT fc = {0, hd.Configuration};
        HRESULT h3 = vd->CheckFeatureSupport(D3D12_FEATURE_VIDEO_DECODE_FORMAT_COUNT, &fc, sizeof fc);
        printf("d3d12: DECODE_FORMAT_COUNT: hr 0x%08lx count %u\n", (unsigned long)h3, fc.FormatCount);
        struct { const char *name; D3D12_VIDEO_DECODER_HEAP_DESC d; } var[] = {
            {"as built", hd}, {"FrameRate 0/0", hd}, {"FrameRate 0/0 dpb 16", hd}, {"NodeMask 1", hd}, {"dpb 0", hd}};
        var[1].d.FrameRate = {0, 0}; var[2].d.FrameRate = {0, 0}; var[2].d.MaxDecodePictureBufferCount = 16; var[3].d.NodeMask = 1; var[4].d.MaxDecodePictureBufferCount = 0;
        HRESULT hr = E_FAIL;
        for (auto &v : var) {
            hr = vd->CreateVideoDecoderHeap(&v.d, IID_PPV_ARGS(&vh));
            printf("d3d12: CreateVideoDecoderHeap (%s): 0x%08lx; device removed reason 0x%08lx\n", v.name, (unsigned long)hr, (unsigned long)dev->GetDeviceRemovedReason());
            if (SUCCEEDED(hr)) { hd = v.d; break; }
        }
        ID3D12VideoDevice2 *vd1 = nullptr;
        if (FAILED(hr) && SUCCEEDED(vd->QueryInterface(IID_PPV_ARGS(&vd1)))) {
            hr = vd1->CreateVideoDecoderHeap1(&hd, nullptr, IID_PPV_ARGS(&vh));
            printf("d3d12: CreateVideoDecoderHeap1 (no session): 0x%08lx\n", (unsigned long)hr);
            vd1->Release();
        }
        CK(hr);
    }
    std::vector<ID3D12Resource *> surf(nsurf);
    D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT}, up = {D3D12_HEAP_TYPE_UPLOAD}, rb = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    for (UINT s = 0; s < nsurf; s++) CK(dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&surf[s])));
    const UINT64 bsmax = 4 << 20;
    D3D12_RESOURCE_DESC bd = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, bsmax, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ID3D12Resource *bsbuf = nullptr; CK(dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&bsbuf)));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[2]; UINT rows[2]; UINT64 rowb[2], total = 0;
    dev->GetCopyableFootprints(&td, 0, 2, 0, fp, rows, rowb, &total);
    bd.Width = total;
    ID3D12Resource *rbbuf = nullptr; CK(dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbbuf)));
    D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE};
    ID3D12CommandQueue *vq = nullptr, *cq = nullptr; CK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&vq)));
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT; CK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&cq)));
    ID3D12CommandAllocator *va = nullptr, *ca = nullptr;
    CK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE, IID_PPV_ARGS(&va)));
    CK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca)));
    ID3D12VideoDecodeCommandList *vl = nullptr; ID3D12GraphicsCommandList *gl = nullptr;
    CK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE, va, nullptr, IID_PPV_ARGS(&vl))); vl->Close();
    CK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_PPV_ARGS(&gl))); gl->Close();
    ID3D12Fence *fence = nullptr; UINT64 fv = 0; CK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    auto wait = [&](ID3D12CommandQueue *q) -> bool { q->Signal(fence, ++fv); if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, ev); if (WaitForSingleObject(ev, 10000) != WAIT_OBJECT_0) return false; } return true; };
    std::vector<UINT> subs(nsurf, 0); std::vector<ID3D12VideoDecoderHeap *> heaps(nsurf, vh);
    for (UINT i = 0; i < nfr; i++) {
        Frame f; if (!load(dir, i, f)) { printf("FAIL frame %u: job files\n", i); return 2; }
        if (f.bs.size() > bsmax || f.out >= nsurf) { printf("FAIL frame %u: bitstream too large or bad surface\n", i); return 2; }
        void *p = nullptr; D3D12_RANGE r0 = {0, 0}; CK(bsbuf->Map(0, &r0, &p)); memcpy(p, f.bs.data(), f.bs.size()); bsbuf->Unmap(0, nullptr);
        CK(va->Reset()); CK(vl->Reset(va));
        std::vector<D3D12_RESOURCE_BARRIER> bar;
        for (UINT s = 0; s < nsurf; s++) {
            D3D12_RESOURCE_BARRIER b = {D3D12_RESOURCE_BARRIER_TYPE_TRANSITION}; b.Transition.pResource = surf[s]; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON; b.Transition.StateAfter = s == f.out ? D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE : D3D12_RESOURCE_STATE_VIDEO_DECODE_READ;
            bar.push_back(b);
        }
        vl->ResourceBarrier((UINT)bar.size(), bar.data());
        D3D12_VIDEO_DECODE_OUTPUT_STREAM_ARGUMENTS out = {}; out.pOutputTexture2D = surf[f.out]; out.OutputSubresource = 0;
        D3D12_VIDEO_DECODE_INPUT_STREAM_ARGUMENTS in = {};
        in.NumFrameArguments = 3;
        in.FrameArguments[0] = {D3D12_VIDEO_DECODE_ARGUMENT_TYPE_PICTURE_PARAMETERS, (UINT)f.pp.size(), f.pp.data()};
        in.FrameArguments[1] = {D3D12_VIDEO_DECODE_ARGUMENT_TYPE_INVERSE_QUANTIZATION_MATRIX, (UINT)f.qm.size(), f.qm.data()};
        in.FrameArguments[2] = {D3D12_VIDEO_DECODE_ARGUMENT_TYPE_SLICE_CONTROL, (UINT)f.sl.size(), f.sl.data()};
        in.ReferenceFrames.NumTexture2Ds = nsurf; in.ReferenceFrames.ppTexture2Ds = surf.data(); in.ReferenceFrames.pSubresources = subs.data(); in.ReferenceFrames.ppHeaps = heaps.data();
        in.CompressedBitstream.pBuffer = bsbuf; in.CompressedBitstream.Offset = 0; in.CompressedBitstream.Size = f.bs.size();
        in.pHeap = vh;
        vl->DecodeFrame(dec, &out, &in);
        for (auto &b : bar) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        vl->ResourceBarrier((UINT)bar.size(), bar.data());
        CK(vl->Close());
        ID3D12CommandList *ls[] = {vl}; vq->ExecuteCommandLists(1, ls);
        if (!wait(vq)) { printf("FAIL frame %u: decode did not complete in 10 s\n", i); return 2; }
        CK(ca->Reset()); CK(gl->Reset(ca, nullptr));
        for (UINT pl = 0; pl < 2; pl++) {
            D3D12_TEXTURE_COPY_LOCATION dst = {rbbuf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, src = {surf[f.out], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            dst.PlacedFootprint = fp[pl]; src.SubresourceIndex = pl;
            gl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        CK(gl->Close());
        ID3D12CommandList *gs[] = {gl}; cq->ExecuteCommandLists(1, gs);
        if (!wait(cq)) { printf("FAIL frame %u: readback did not complete\n", i); return 2; }
        CK(dev->GetDeviceRemovedReason());
        D3D12_RANGE rr = {0, (SIZE_T)total}; unsigned char *m = nullptr; CK(rbbuf->Map(0, &rr, (void **)&m));
        std::vector<unsigned char> nv((size_t)W * H * 3 / 2);
        for (UINT y = 0; y < H; y++) memcpy(&nv[(size_t)y * W], m + fp[0].Offset + (size_t)y * fp[0].Footprint.RowPitch, W);
        for (UINT y = 0; y < H / 2; y++) memcpy(&nv[(size_t)W * H + (size_t)y * W], m + fp[1].Offset + (size_t)y * fp[1].Footprint.RowPitch, W);
        D3D12_RANGE w0 = {0, 0}; rbbuf->Unmap(0, &w0);
        verdict(i, nv, f, match, diff, dump);
    }
    CK(dev->GetDeviceRemovedReason());
    return 0;
}

// ---------------------------------------------------------------- D3D11 on 12
static int run11(IDXGIAdapter1 *ad, const std::string &dir, UINT nfr, UINT W, UINT H, UINT nsurf, FILE *dump, int &match, int &diff)
{
    ID3D12Device *d12 = nullptr; CK(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12)));
    D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT}; ID3D12CommandQueue *q12 = nullptr; CK(d12->CreateCommandQueue(&qd, IID_PPV_ARGS(&q12)));
    ID3D11Device *dev = nullptr; ID3D11DeviceContext *ctx = nullptr; IUnknown *qs[] = {q12};
    CK(D3D11On12CreateDevice(d12, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0, qs, 1, 0, &dev, &ctx, nullptr));
    /* AVD.md "B2 fix 2": 131 got DEVICE_REMOVED at the first CreateTexture2D after CreateVideoDecoder; say which step removed the device and why */
#define RM(step) printf("d3d11on12: after %s: d3d12 removed reason 0x%08lx, d3d11 0x%08lx\n", step, (unsigned long)d12->GetDeviceRemovedReason(), (unsigned long)dev->GetDeviceRemovedReason())
    RM("D3D11On12CreateDevice");
    ID3D11VideoDevice *vd = nullptr; ID3D11VideoContext *vc = nullptr;
    CK(dev->QueryInterface(IID_PPV_ARGS(&vd))); CK(ctx->QueryInterface(IID_PPV_ARGS(&vc)));
    UINT np = vd->GetVideoDecoderProfileCount(); printf("d3d11on12: decoder profiles %u\n", np);
    BOOL fs = FALSE; CK(vd->CheckVideoDecoderFormat(&kH264, DXGI_FORMAT_NV12, &fs)); printf("d3d11on12: H.264 NV12 output %s\n", fs ? "yes" : "no");
    D3D11_VIDEO_DECODER_DESC dd = {kH264, W, H, DXGI_FORMAT_NV12};
    UINT nc = 0; CK(vd->GetVideoDecoderConfigCount(&dd, &nc));
    D3D11_VIDEO_DECODER_CONFIG cfg = {}; bool got = false;
    for (UINT c = 0; c < nc; c++) { D3D11_VIDEO_DECODER_CONFIG t; CK(vd->GetVideoDecoderConfig(&dd, c, &t)); printf("d3d11on12: config %u ConfigBitstreamRaw %u\n", c, t.ConfigBitstreamRaw); if (t.ConfigBitstreamRaw == 2 && !got) { cfg = t; got = true; } }
    if (!got) { printf("FAIL: no short-slice config (ConfigBitstreamRaw 2)\n"); return 2; }
    RM("GetVideoDecoderConfig");
    ID3D11VideoDecoder *dec = nullptr; CK(vd->CreateVideoDecoder(&dd, &cfg, &dec));
    RM("CreateVideoDecoder");
    D3D11_TEXTURE2D_DESC td = {W, H, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_DECODER, 0, 0};
    std::vector<ID3D11Texture2D *> surf(nsurf); std::vector<ID3D11VideoDecoderOutputView *> ov(nsurf);
    D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC vdesc = {kH264, D3D11_VDOV_DIMENSION_TEXTURE2D}; vdesc.Texture2D.ArraySlice = 0;
    for (UINT s = 0; s < nsurf; s++) {
        HRESULT ht = dev->CreateTexture2D(&td, nullptr, &surf[s]);
        if (FAILED(ht)) { RM("the failed CreateTexture2D"); }
        CK(ht); CK(vd->CreateVideoDecoderOutputView(surf[s], &vdesc, &ov[s]));
    }
    D3D11_TEXTURE2D_DESC sd = td; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *stg = nullptr; CK(dev->CreateTexture2D(&sd, nullptr, &stg));
    for (UINT i = 0; i < nfr; i++) {
        Frame f; if (!load(dir, i, f) || f.out >= nsurf) { printf("FAIL frame %u: job files\n", i); return 2; }
        CK(vc->DecoderBeginFrame(dec, ov[f.out], 0, nullptr));
        const struct { D3D11_VIDEO_DECODER_BUFFER_TYPE t; const std::vector<unsigned char> *d; } bufs[] = {
            {D3D11_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS, &f.pp}, {D3D11_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX, &f.qm},
            {D3D11_VIDEO_DECODER_BUFFER_SLICE_CONTROL, &f.sl}, {D3D11_VIDEO_DECODER_BUFFER_BITSTREAM, &f.bs}};
        D3D11_VIDEO_DECODER_BUFFER_DESC bdesc[4] = {};
        for (int k = 0; k < 4; k++) {
            UINT sz = 0; void *p = nullptr;
            CK(vc->GetDecoderBuffer(dec, bufs[k].t, &sz, &p));
            if (sz < bufs[k].d->size()) { printf("FAIL frame %u: decoder buffer %d is %u bytes, need %zu\n", i, k, sz, bufs[k].d->size()); return 2; }
            memcpy(p, bufs[k].d->data(), bufs[k].d->size());
            CK(vc->ReleaseDecoderBuffer(dec, bufs[k].t));
            bdesc[k].BufferType = bufs[k].t; bdesc[k].DataSize = (UINT)bufs[k].d->size();
            if (bufs[k].t == D3D11_VIDEO_DECODER_BUFFER_SLICE_CONTROL) bdesc[k].NumMBsInBuffer = (UINT)(f.sl.size() / sizeof(DXVA_Slice_H264_Short));
        }
        CK(vc->SubmitDecoderBuffers(dec, 4, bdesc));
        CK(vc->DecoderEndFrame(dec));
        ctx->CopyResource(stg, surf[f.out]);
        D3D11_MAPPED_SUBRESOURCE mp = {}; CK(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &mp));
        std::vector<unsigned char> nv((size_t)W * H * 3 / 2);
        const unsigned char *m = (const unsigned char *)mp.pData;
        for (UINT y = 0; y < H; y++) memcpy(&nv[(size_t)y * W], m + (size_t)y * mp.RowPitch, W);
        for (UINT y = 0; y < H / 2; y++) memcpy(&nv[(size_t)W * H + (size_t)y * W], m + (size_t)mp.RowPitch * H + (size_t)y * mp.RowPitch, W);
        ctx->Unmap(stg, 0);
        verdict(i, nv, f, match, diff, dump);
    }
    CK(dev->GetDeviceRemovedReason());
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) { printf("usage: vdec12 <jobdir> [--d3d11] [--frames N] [--adapter I] [--dump FILE]\n"); return 1; }
    std::string dir = argv[1]; bool d11 = false; UINT nmax = 0, adi = 0; const char *dumpf = nullptr;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--d3d11")) d11 = true;
        else if (!strcmp(argv[i], "--d3d12")) d11 = false;
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) nmax = (UINT)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--adapter") && i + 1 < argc) adi = (UINT)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dumpf = argv[++i];
    }
    std::vector<unsigned char> t;
    if (!slurp(dir + "\\frames.txt", t)) { printf("FAIL: %s\\frames.txt\n", dir.c_str()); return 1; }
    UINT nfr = (UINT)atoi(std::string(t.begin(), t.end()).c_str());
    if (nmax && nmax < nfr) nfr = nmax;
    Frame f0; if (!load(dir, 0, f0)) { printf("FAIL: %s\\f000\n", dir.c_str()); return 1; }
    UINT W = 0, H = 0; sscanf(kv(f0.txt, "dim").c_str(), "%u %u", &W, &H);
    const UINT nsurf = (UINT)atoi(kv(f0.txt, "nsurf").c_str());
    IDXGIFactory1 *fac = nullptr; IDXGIAdapter1 *ad = nullptr; DXGI_ADAPTER_DESC1 desc = {};
    CK(CreateDXGIFactory1(IID_PPV_ARGS(&fac)));
    CK(fac->EnumAdapters1(adi, &ad)); ad->GetDesc1(&desc);
    printf("vdec12: %s, %u frames %ux%u, %u surfaces, adapter %u '%ls'\n", d11 ? "d3d11on12" : "d3d12", nfr, W, H, nsurf, adi, desc.Description);
    FILE *dump = dumpf ? fopen(dumpf, "wb") : nullptr;
    int match = 0, diff = 0;
    int rc = d11 ? run11(ad, dir, nfr, W, H, nsurf, dump, match, diff) : run12(ad, dir, nfr, W, H, nsurf, dump, match, diff);
    if (dump) fclose(dump);
    printf("vdec12: %d MATCH, %d DIFF%s\n", match, diff, rc ? " (stopped by a failure)" : "");
    return rc ? rc : (diff ? 3 : 0);
}
