// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// video_gate.h - VIDEO.md step 2 scenes of the scene gate (umd_scenes.cpp): the D3D12 video DDI of agxumd driven the way the D3D12 runtime and D3D11On12's TranslationLayer drive it
// (VideoDevice::Initialize: extended feature VIDEO, the video tables, DECODE_PROFILE_COUNT, a VIDEO_DECODE and a VIDEO_PROCESS queue with a list each; VideoProcess: MAX_INPUT_STREAMS,
// PROCESS_SUPPORT, CreateVideoProcessor, ProcessFrames1 on the process queue).  The fake kernel of umd_scenes.cpp; nothing here needs the real d3d11 / d3d12 runtime, so the
// D3D11CreateDevice(VIDEO_SUPPORT) path itself is NOT run here (it needs the OS runtime over an installed adapter: the M5 gate of VIDEO.md).
// Included by umd_scenes.cpp after its helpers (make_tex, make_buf, priv, execute, transition, g_why, af, dt, l3, hdev, g_ad, g_al).
#pragma once

namespace vg {

static D3D12DDI_DEVICE_FUNCS_VIDEO_0043 vdev;
static D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_PROCESS_0043 vpl;
static D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_DECODE_0041_1 vdl;
static D3D12DDI_COMMAND_QUEUE_FUNCS_VIDEO_0020 vq;
static D3D12DDI_EXTENDED_FEATURES_FUNCS_0021 ext;
static int g_ctx_made;

static bool fail(const char *w) { g_why += w; g_why += "; "; return false; }

// the runtime's order: the extended features of the device, EnableExtendedFeature(VIDEO, version), then FillDDITable of the video tables
static bool tables()
{
    D3D12DDI_HRTTABLE ht = { (void *)0x2 };
    UINT32 n = 0, ver[4] = {};
    D3D12DDI_FEATURE_0020 feat[4] = {};

    if (af.pfnFillDDITable(g_ad, D3D12DDI_TABLE_TYPE_0020_EXTENDED_FEATURES, &ext, sizeof ext, 0, ht) != S_OK) return fail("FillDDITable(EXTENDED_FEATURES)");
    if (ext.pfnGetSupportedExtendedFeatures(hdev, &n, nullptr) != S_OK || n != 1) return fail("GetSupportedExtendedFeatures: not one feature");
    if (ext.pfnGetSupportedExtendedFeatures(hdev, &n, feat) != S_OK || feat[0] != D3D12DDI_FEATURE_0020_VIDEO) return fail("the feature is not VIDEO");
    n = 0;
    if (ext.pfnGetSupportedExtendedFeatureVersions(hdev, D3D12DDI_FEATURE_0020_VIDEO, &n, nullptr) != S_OK || n != 1) return fail("VIDEO: not one version");
    if (ext.pfnGetSupportedExtendedFeatureVersions(hdev, D3D12DDI_FEATURE_0020_VIDEO, &n, ver) != S_OK || ver[0] != D3D12DDI_FEATURE_VERSION_VIDEO_0043_0) return fail("VIDEO version is not 0043_0");
    if (ext.pfnEnableExtendedFeature(hdev, D3D12DDI_FEATURE_0020_VIDEO, D3D12DDI_FEATURE_VERSION_VIDEO_0060_0) == S_OK) return fail("EnableExtendedFeature took a version it did not offer");
    if (ext.pfnEnableExtendedFeature(hdev, D3D12DDI_FEATURE_0020_VIDEO, D3D12DDI_FEATURE_VERSION_VIDEO_0043_0) != S_OK) return fail("EnableExtendedFeature(VIDEO 0043_0)");
    if (af.pfnFillDDITable(g_ad, D3D12DDI_TABLE_TYPE_0020_DEVICE_VIDEO, &vdev, sizeof vdev, 0, ht) != S_OK ||
        af.pfnFillDDITable(g_ad, D3D12DDI_TABLE_TYPE_0022_COMMAND_QUEUE_VIDEO_DECODE, &vq, sizeof vq, 0, ht) != S_OK ||
        af.pfnFillDDITable(g_ad, D3D12DDI_TABLE_TYPE_0022_COMMAND_QUEUE_VIDEO_PROCESS, &vq, sizeof vq, 0, ht) != S_OK ||
        af.pfnFillDDITable(g_ad, D3D12DDI_TABLE_TYPE_0022_COMMAND_LIST_VIDEO_DECODE, &vdl, sizeof vdl, 0, ht) != S_OK ||
        af.pfnFillDDITable(g_ad, D3D12DDI_TABLE_TYPE_0022_COMMAND_LIST_VIDEO_PROCESS, &vpl, sizeof vpl, 0, ht) != S_OK)
        return fail("FillDDITable of a video table");
    {
        char tiny[16];
        if (af.pfnFillDDITable(g_ad, D3D12DDI_TABLE_TYPE_0020_DEVICE_VIDEO, tiny, sizeof tiny, 0, ht) == S_OK) return fail("a too small video table was filled");
    }
    const void *const *p = (const void *const *)&vdev;
    for (size_t i = 0; i < sizeof vdev / sizeof(void *); i++) if (!p[i]) return fail("a NULL entry in the video device table");
    p = (const void *const *)&vpl;
    for (size_t i = 0; i < sizeof vpl / sizeof(void *); i++) if (!p[i]) return fail("a NULL entry in the video-process list table");
    p = (const void *const *)&vdl;
    for (size_t i = 0; i < sizeof vdl / sizeof(void *); i++) if (!p[i]) return fail("a NULL entry in the video-decode list table");
    p = (const void *const *)&vq;
    for (size_t i = 0; i < sizeof vq / sizeof(void *); i++) if (!p[i]) return fail("a NULL entry in the video queue table");
    return true;
}

template <class T> static HRESULT caps(D3D12DDICAPS_TYPE_VIDEO_0020 t, T &d)
{
    D3D12DDIARG_VIDEO_GETCAPS_0020 a = {};
    a.Type = t; a.pData = &d; a.DataSize = (UINT)sizeof d;
    return vdev.pfnGetCaps(hdev, &a);
}

static bool process_supported(DXGI_FORMAT in, DXGI_COLOR_SPACE_TYPE ics, UINT w, UINT h, DXGI_FORMAT out, DXGI_COLOR_SPACE_TYPE ocs, D3D12DDI_VIDEO_PROCESS_SUPPORT_DATA_0032 *o = nullptr)
{
    D3D12DDI_VIDEO_PROCESS_SUPPORT_DATA_0032 s = {};
    s.InputSample.Width = w; s.InputSample.Height = h; s.InputSample.Format.Format = in; s.InputSample.Format.ColorSpace = ics;
    s.InputFrameRate = { 30, 1 }; s.OutputFrameRate = { 30, 1 };
    s.OutputFormat.Format = out; s.OutputFormat.ColorSpace = ocs;
    if (caps(D3D12DDICAPS_TYPE_VIDEO_0020_PROCESS_SUPPORT, s) != S_OK) return false;
    if (o) *o = s;
    return (s.SupportFlags & D3D12DDI_VIDEO_PROCESS_SUPPORT_FLAG_0022_SUPPORTED) != 0;
}

// video_caps: what VideoDevice::Initialize and VideoProcessEnum ask
static bool run_caps()
{
    if (!tables()) return false;
    D3D12DDI_VIDEO_DECODE_PROFILE_COUNT_DATA_0032 pc = {}; pc.ProfileCount = 77;
    if (caps(D3D12DDICAPS_TYPE_VIDEO_0032_DECODE_PROFILE_COUNT, pc) != S_OK || pc.ProfileCount != 0) return fail("DECODE_PROFILE_COUNT is not 0");
    D3D12DDI_VIDEO_DECODE_PROFILES_DATA_0020 pr = {};
    if (caps(D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_PROFILES, pr) != S_OK) return fail("DECODE_PROFILES with count 0");
    D3D12DDI_VIDEO_DECODE_SUPPORT_DATA_0020 ds = {}; ds.Configuration.DecodeProfile = { 0x1b81be68, 0xa0c7, 0x11d3, { 0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5 } };   // D3D12DDI_VIDEO_DECODE_PROFILE_H264 (no INITGUID here) ds.Width = 1920; ds.Height = 1080; ds.DecodeFormat = DXGI_FORMAT_NV12;
    ds.SupportFlags = D3D12DDI_VIDEO_DECODE_SUPPORT_FLAG_0020_SUPPORTED;
    if (caps(D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_SUPPORT, ds) != S_OK || ds.SupportFlags != D3D12DDI_VIDEO_DECODE_SUPPORT_FLAG_0020_NONE) return fail("DECODE_SUPPORT for H.264 is not 'unsupported'");
    D3D12DDI_VIDEO_PROCESS_MAX_INPUT_STREAMS_DATA_0020 mi = {};
    if (caps(D3D12DDICAPS_TYPE_VIDEO_0020_PROCESS_MAX_INPUT_STREAMS, mi) != S_OK || mi.MaxInputStreams != 1) return fail("PROCESS_MAX_INPUT_STREAMS is not 1");
    D3D12DDI_VIDEO_PROCESS_REFERENCE_INFO_DATA_0020 ri = {}; ri.PastFrames = 9; ri.FutureFrames = 9;
    if (caps(D3D12DDICAPS_TYPE_VIDEO_0020_PROCESS_REFERENCE_INFO, ri) != S_OK || ri.PastFrames || ri.FutureFrames) return fail("PROCESS_REFERENCE_INFO is not 0 / 0");
    D3D12DDI_VIDEO_PROCESS_SUPPORT_DATA_0032 ps = {};
    if (!process_supported(DXGI_FORMAT_NV12, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, 1920, 1080, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, &ps))
        return fail("NV12 709 -> BGRA is not supported");
    if (ps.ScaleSupport.OutputSizeRange.MaxWidth != 16384 || ps.ScaleSupport.OutputSizeRange.MinWidth != 1) return fail("scale range is not 1..16384");
    if (!process_supported(DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, 64, 64, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)) return fail("BGRA -> BGRA is not supported");
    if (!process_supported(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)) return fail("RGBA -> RGBA is not supported");
    if (process_supported(DXGI_FORMAT_P010, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, 64, 64, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)) return fail("P010 claimed");
    if (process_supported(DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, 64, 64, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)) return fail("FP16 output claimed");
    D3D12DDI_VIDEO_PROCESSOR_SIZE_DATA_0043 sz = {}; sz.MemoryPoolL0Size = 5;
    if (caps(D3D12DDICAPS_TYPE_VIDEO_0032_PROCESSOR_SIZE, sz) != S_OK || sz.MemoryPoolL0Size || sz.MemoryPoolL1Size) return fail("PROCESSOR_SIZE is not 0");
    D3D12DDIARG_CREATE_VIDEO_DECODER_0032 dd = {};
    D3D12DDI_HVIDEODECODER_0020 hd = { priv(vdev.pfnCalcPrivateVideoDecoderSize(hdev, &dd)) };
    if (vdev.pfnCreateVideoDecoder(hdev, &dd, hd) == S_OK) return fail("a video decoder was created");
    // the format answers of the processor's formats (CheckFormatSupport, D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_*)
    UINT fs = 0;
    dt->pfnCheckFormatSupport(hdev, DXGI_FORMAT_NV12, &fs);
    // PKG209: VIDEO11 is in the default, so NV12 is also a processor output and a video-encoder bind (0x40 | 0x1000, AGX_FSUP_VP_OUTPUT / AGX_FSUP_VIDEO_ENCODER); with the bit clear it is the input only
    if (fs != D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT && fs != (D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT | D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_OUTPUT | 0x1000u)) { char b[96]; snprintf(b, sizeof b, "CheckFormatSupport(NV12) = 0x%x, expected VIDEO_PROCESSOR_INPUT (+ OUTPUT and 0x1000 with VIDEO11)", fs); return fail(b); }
    dt->pfnCheckFormatSupport(hdev, DXGI_FORMAT_B8G8R8A8_UNORM, &fs);
    if ((fs & (D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT | D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_OUTPUT)) != (D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT | D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_OUTPUT))
        return fail("BGRA is not a processor input and output");
    dt->pfnCheckFormatSupport(hdev, DXGI_FORMAT_P010, &fs);
    if (fs) return fail("P010 reports support");
    return true;
}

static bool vqueue(UINT flags, D3D12DDI_HCOMMANDQUEUE &hq, D3D12DDI_HCOMMANDLIST &cl)
{
    D3D12DDIARG_CREATECOMMANDQUEUE_0050 qa = {};
    D3D12DDI_HRTCOMMANDQUEUE hrq = { (void *)0x75 };
    D3D12DDIARG_CREATE_COMMAND_LIST_0040 cla = {};
    D3D12DDI_HRTCOMMANDLIST hrl = { (void *)0x76 };
    qa.QueueFlags = (D3D12DDI_COMMAND_QUEUE_FLAGS)flags;
    hq.pDrvPrivate = priv(dt->pfnCalcPrivateCommandQueueSize(hdev, &qa));
    if (dt->pfnCreateCommandQueue(hdev, &qa, hq, hrq) != S_OK) return fail("CreateCommandQueue(video) refused");
    cla.Type = D3D12DDI_COMMAND_LIST_TYPE_DIRECT; cla.QueueFlags = (D3D12DDI_COMMAND_QUEUE_FLAGS)flags;
    cl.pDrvPrivate = priv(dt->pfnCalcPrivateCommandListSize(hdev, &cla));
    if (dt->pfnCreateCommandList(hdev, &cla, cl, hrl) != S_OK) return fail("CreateCommandList(video) refused");
    return true;
}

// video_queues: the two queues InitializeVideo makes, an empty list executed on each (Reset / Close / Execute as CommandListManager does), no GPU submission, a context each
static bool run_queues()
{
    if (!tables()) return false;
    int s0 = g_submits;
    D3D12DDI_HCOMMANDQUEUE qd, qp; D3D12DDI_HCOMMANDLIST ld, lp;
    if (!vqueue(D3D12DDI_COMMAND_QUEUE_FLAG_0022_VIDEO_DECODE, qd, ld)) return false;
    if (!vqueue(D3D12DDI_COMMAND_QUEUE_FLAG_0022_VIDEO_PROCESS, qp, lp)) return false;
    for (int round = 0; round < 3; round++) {
        D3D12DDIARG_RESETCOMMANDLIST_0040 ra = {};
        vdl.pfnResetCommandList(ld, &ra); vdl.pfnCloseCommandList(ld);
        vpl.pfnResetCommandList(lp, &ra); vpl.pfnCloseCommandList(lp);
        vq.pfnExecuteCommandLists(qd, 1, &ld);
        vq.pfnExecuteCommandLists(qp, 1, &lp);
    }
    if (g_submits != s0) return fail("an empty video list made a GPU submission");
    {   // a bad queue type is still refused
        D3D12DDIARG_CREATECOMMANDQUEUE_0050 qa = {};
        D3D12DDI_HCOMMANDQUEUE hq; D3D12DDI_HRTCOMMANDQUEUE hrq = { (void *)0x77 };
        qa.QueueFlags = (D3D12DDI_COMMAND_QUEUE_FLAGS)(D3D12DDI_COMMAND_QUEUE_FLAG_0022_VIDEO_DECODE | D3D12DDI_COMMAND_QUEUE_FLAG_0022_VIDEO_PROCESS);
        hq.pDrvPrivate = priv(dt->pfnCalcPrivateCommandQueueSize(hdev, &qa));
        if (dt->pfnCreateCommandQueue(hdev, &qa, hq, hrq) == S_OK) return fail("a decode|process queue was created");
        qa.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_0053_VIDEO_ENCODE;
        if (dt->pfnCreateCommandQueue(hdev, &qa, hq, hrq) == S_OK) return fail("an encode queue was created");
    }
    dt->pfnDestroyCommandList(hdev, ld); dt->pfnDestroyCommandList(hdev, lp);
    dt->pfnDestroyCommandQueue(hdev, qd); dt->pfnDestroyCommandQueue(hdev, qp);
    return true;
}

static bool upload(D3D12DDI_HCOMMANDQUEUE q3q, D3D12DDI_HCOMMANDLIST cl, const Res &t, UINT sub, DXGI_FORMAT ff, UINT w, UINT h, UINT bpp, const unsigned char *px)
{
    Res up;
    const UINT pitch = (w * bpp + 255) & ~255u;
    if (!make_buf((UINT64)pitch * h, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE, up)) return false;
    for (UINT y = 0; y < h; y++) memcpy((unsigned char *)up.cpu + (size_t)y * pitch, px + (size_t)y * w * bpp, (size_t)w * bpp);
    D3D12DDIARG_BUFFER_PLACEMENT dp = {}, sp = {};
    D3D12DDIARG_PLACED_RESOURCE dpr = {}, spr = {};
    D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT fp = {};
    dp.BaseAddress.UMD.hResource = t.hr; dp.BaseAddress.UMD.Offset = sub; sp.BaseAddress.UMD.hResource = up.hr;
    dpr.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE;
    fp.Format = ff; fp.PhysicalWidth = w; fp.PhysicalHeight = h; fp.PhysicalDepth = 1; fp.Pitch = pitch; fp.SlicePitch = pitch * h;
    spr.Layout = D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED; spr.pLayout = &fp;
    D3D12DDIARG_RESETCOMMANDLIST_0040 ra = {};
    l3->pfnResetCommandList(cl, &ra);
    l3->pfnCopyTextureRegion(cl, &dp, dpr, 0, 0, 0, &sp, spr, NULL);
    l3->pfnCloseCommandList(cl);
    return execute(q3q, cl, 0);
}

static bool readback(D3D12DDI_HCOMMANDQUEUE q3q, D3D12DDI_HCOMMANDLIST cl, const Res &t, DXGI_FORMAT f, UINT w, UINT h, std::vector<unsigned char> &out)
{
    Res rb;
    const UINT pitch = (w * 4 + 255) & ~255u;
    if (!make_buf((UINT64)pitch * h, D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK, rb)) return false;
    D3D12DDIARG_BUFFER_PLACEMENT dp = {}, sp = {};
    D3D12DDIARG_PLACED_RESOURCE dpr = {}, spr = {};
    D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT fp = {};
    dp.BaseAddress.UMD.hResource = rb.hr; sp.BaseAddress.UMD.hResource = t.hr;
    fp.Format = f; fp.PhysicalWidth = w; fp.PhysicalHeight = h; fp.PhysicalDepth = 1; fp.Pitch = pitch; fp.SlicePitch = pitch * h;
    dpr.Layout = D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED; dpr.pLayout = &fp;
    spr.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE;
    D3D12DDIARG_RESETCOMMANDLIST_0040 ra = {};
    l3->pfnResetCommandList(cl, &ra);
    l3->pfnCopyTextureRegion(cl, &dp, dpr, 0, 0, 0, &sp, spr, NULL);
    l3->pfnCloseCommandList(cl);
    if (!execute(q3q, cl, 0)) return false;
    out.resize((size_t)w * h * 4);
    for (UINT y = 0; y < h; y++) memcpy(&out[(size_t)y * w * 4], (const unsigned char *)rb.cpu + (size_t)y * pitch, (size_t)w * 4);
    return true;
}

static bool make_vp(DXGI_FORMAT in, DXGI_COLOR_SPACE_TYPE ics, DXGI_FORMAT out, D3D12DDI_HVIDEOPROCESSOR_0020 &hp)
{
    D3D12DDI_VIDEO_PROCESSOR_INPUT_STREAM_DESC_0043 is = {};
    is.Format = in; is.ColorSpace = ics; is.FrameRate = { 30, 1 }; is.SourceAspectRatio = { 1, 1 }; is.DestinationAspectRatio = { 1, 1 };
    is.SourceSizeRange = { 16384, 16384, 1, 1 }; is.DestinationSizeRange = { 16384, 16384, 1, 1 };
    D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0043 ca = {};
    ca.NodeMask = 1; ca.OutputStream.Format = out; ca.OutputStream.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709; ca.OutputStream.FrameRate = { 30, 1 };
    ca.OutputStream.AlphaFillMode = D3D12DDI_VIDEO_PROCESS_ALPHA_FILL_MODE_0020_OPAQUE;
    ca.pInputStreams = &is; ca.NumInputStreams = 1;
    hp.pDrvPrivate = priv(vdev.pfnCalcPrivateVideoProcessorSize(hdev, &ca));
    if (vdev.pfnCreateVideoProcessor(hdev, &ca, hp) != S_OK) return fail("CreateVideoProcessor refused");
    D3D12DDI_HVIDEOPROCESSOR_0020 h2 = { priv(vdev.pfnCalcPrivateVideoProcessorSize(hdev, &ca)) };
    is.EnableAlphaBlending = TRUE;
    if (vdev.pfnCreateVideoProcessor(hdev, &ca, h2) == S_OK) return fail("a processor with alpha blending was created");
    return true;
}

static bool process(D3D12DDI_HCOMMANDQUEUE qp, D3D12DDI_HCOMMANDLIST lp, D3D12DDI_HVIDEOPROCESSOR_0020 hp, const Res &in, const Res &out, RECT src, RECT dst, RECT target)
{
    D3D12DDIARG_VIDEO_PROCESS_OUTPUT_STREAM_ARGUMENTS_0032 oa = {};
    D3D12DDIARG_VIDEO_PROCESS_INPUT_STREAM_ARGUMENTS_0043 ia = {};
    oa.OutputStream[0].hDrvTexture2D = out.hr; oa.TargetRectangle = target;
    ia.InputStream[0].hDrvInputTexture = in.hr; ia.Transform.SourceRectangle = src; ia.Transform.DestinationRectangle = dst;
    D3D12DDIARG_RESETCOMMANDLIST_0040 ra = {};
    vpl.pfnResetCommandList(lp, &ra);
    vpl.pfnProcessFrame(lp, hp, &oa, &ia, 1);
    vpl.pfnCloseCommandList(lp);
    int s0 = g_submits;
    vq.pfnExecuteCommandLists(qp, 1, &lp);
    if (g_submits != s0) return fail("ProcessFrames made a GPU submission (it runs on the CPU)");
    return true;
}

// an independent reference of the BT.709 studio conversion (doubles), compared with a tolerance of 1
static void ref709(int y, int cb, int cr, int rgb[3])
{
    const double Y = (y - 16) * 255.0 / 219.0, U = (cb - 128) * 255.0 / 224.0, V = (cr - 128) * 255.0 / 224.0;
    const double r = Y + 1.5748 * V, g = Y - 0.187324 * U - 0.468124 * V, b = Y + 1.8556 * U;
    auto c = [](double v) { int i = (int)(v + 0.5); return i < 0 ? 0 : i > 255 ? 255 : i; };
    rgb[0] = c(r); rgb[1] = c(g); rgb[2] = c(b);
}

// video_vp_nv12: NV12 32x16 uploaded plane by plane (R8 / R8G8 footprints) -> BGRA 32x16 render target (compressed), read back through the UMD's readback decode
static bool run_nv12()
{
    if (!tables()) return false;
    const UINT w = 32, h = 16;
    Res nv, outt;
    if (!make_tex(w, h, DXGI_FORMAT_NV12, D3D12DDI_RESOURCE_FLAG_0003_NONE, nv)) return fail("NV12 texture");
    if (!make_tex(w, h, DXGI_FORMAT_B8G8R8A8_UNORM, D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET, outt)) return fail("BGRA output texture");
    {   // the NV12 refusals: odd size, render target
        Res bad;
        size_t keep = g_why.size();
        if (make_tex(31, 16, DXGI_FORMAT_NV12, D3D12DDI_RESOURCE_FLAG_0003_NONE, bad)) return fail("an odd-width NV12 texture was created");
        if (make_tex(32, 16, DXGI_FORMAT_NV12, D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET, bad)) return fail("an NV12 render target was created");
        g_why.resize(keep);
        g_seterr = 0;                   // CheckResourceAllocationInfo of the refused ones sets the device error by design
    }
    std::vector<unsigned char> yp(w * h), uvp(w * h / 2);
    for (UINT y = 0; y < h; y++) for (UINT x = 0; x < w; x++) yp[y * w + x] = (unsigned char)(16 + (x * 7 + y * 3) % 220);
    for (UINT y = 0; y < h / 2; y++) for (UINT x = 0; x < w / 2; x++) { uvp[(y * (w / 2) + x) * 2] = (unsigned char)(64 + x * 9); uvp[(y * (w / 2) + x) * 2 + 1] = (unsigned char)(200 - y * 11); }
    D3D12DDI_HCOMMANDQUEUE q3q; D3D12DDI_HCOMMANDLIST cl;
    if (!queue_and_list(q3q, cl)) return false;
    if (!upload(q3q, cl, nv, 0, DXGI_FORMAT_R8_TYPELESS, w, h, 1, yp.data())) return fail("Y plane upload");
    if (!upload(q3q, cl, nv, 1, DXGI_FORMAT_R8G8_TYPELESS, w / 2, h / 2, 2, uvp.data())) return fail("CbCr plane upload");
    D3D12DDI_HCOMMANDQUEUE qp; D3D12DDI_HCOMMANDLIST lp;
    if (!vqueue(D3D12DDI_COMMAND_QUEUE_FLAG_0022_VIDEO_PROCESS, qp, lp)) return false;
    D3D12DDI_HVIDEOPROCESSOR_0020 hp;
    if (!make_vp(DXGI_FORMAT_NV12, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, DXGI_FORMAT_B8G8R8A8_UNORM, hp)) return false;
    RECT full = { 0, 0, (LONG)w, (LONG)h };
    if (!process(qp, lp, hp, nv, outt, full, full, full)) return false;
    std::vector<unsigned char> o;
    if (!readback(q3q, cl, outt, DXGI_FORMAT_B8G8R8A8_UNORM, w, h, o)) return fail("readback");
    int bad = 0;
    for (UINT y = 0; y < h; y++) for (UINT x = 0; x < w; x++) {
        int rgb[3]; const unsigned char *c = &uvp[((y / 2) * (w / 2) + x / 2) * 2], *p = &o[(y * w + x) * 4];
        ref709(yp[y * w + x], c[0], c[1], rgb);
        if (abs(p[2] - rgb[0]) > 1 || abs(p[1] - rgb[1]) > 1 || abs(p[0] - rgb[2]) > 1 || p[3] != 255) bad++;
    }
    if (bad) { char b[80]; snprintf(b, sizeof b, "%d of %u pixels differ from the BT.709 reference by more than 1", bad, w * h); return fail(b); }
    return true;
}

// video_vp_bgra_scale: BGRA 16x16 (linear) -> BGRA 64x64 render target: scaled 2x into a 32x32 rectangle at (8,8), the target rectangle (4,4)-(48,48) filled with the background
static bool run_bgra()
{
    if (!tables()) return false;
    Res in, outt;
    if (!make_tex(16, 16, DXGI_FORMAT_B8G8R8A8_UNORM, D3D12DDI_RESOURCE_FLAG_0003_NONE, in)) return fail("input texture");
    if (!make_tex(64, 64, DXGI_FORMAT_B8G8R8A8_UNORM, D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET, outt)) return fail("output texture");
    std::vector<unsigned char> px(16 * 16 * 4);
    for (UINT i = 0; i < 16 * 16; i++) { px[i * 4] = (unsigned char)(i * 3); px[i * 4 + 1] = (unsigned char)(i * 5 + 1); px[i * 4 + 2] = (unsigned char)(255 - i); px[i * 4 + 3] = 255; }
    D3D12DDI_HCOMMANDQUEUE q3q; D3D12DDI_HCOMMANDLIST cl;
    if (!queue_and_list(q3q, cl)) return false;
    if (!upload(q3q, cl, in, 0, DXGI_FORMAT_B8G8R8A8_UNORM, 16, 16, 4, px.data())) return fail("upload");
    std::vector<unsigned char> before;
    if (!readback(q3q, cl, outt, DXGI_FORMAT_B8G8R8A8_UNORM, 64, 64, before)) return fail("readback before");
    D3D12DDI_HCOMMANDQUEUE qp; D3D12DDI_HCOMMANDLIST lp;
    if (!vqueue(D3D12DDI_COMMAND_QUEUE_FLAG_0022_VIDEO_PROCESS, qp, lp)) return false;
    D3D12DDI_HVIDEOPROCESSOR_0020 hp;
    if (!make_vp(DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, DXGI_FORMAT_B8G8R8A8_UNORM, hp)) return false;
    RECT src = { 0, 0, 16, 16 }, dst = { 8, 8, 40, 40 }, tgt = { 4, 4, 48, 48 };
    if (!process(qp, lp, hp, in, outt, src, dst, tgt)) return false;
    std::vector<unsigned char> o;
    if (!readback(q3q, cl, outt, DXGI_FORMAT_B8G8R8A8_UNORM, 64, 64, o)) return fail("readback");
    int bad = 0;
    for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) {
        const unsigned char *p = &o[(y * 64 + x) * 4];
        unsigned char e[4];
        if (x >= 8 && x < 40 && y >= 8 && y < 40) memcpy(e, &px[(((y - 8) / 2) * 16 + (x - 8) / 2) * 4], 4);
        else if (x >= 4 && x < 48 && y >= 4 && y < 48) { e[0] = e[1] = e[2] = 0; e[3] = 255; }      // background (0,0,0), alpha opaque
        else memcpy(e, &before[(y * 64 + x) * 4], 4);                                              // outside the target: kept
        if (memcmp(p, e, 4)) bad++;
    }
    if (bad) { char b[80]; snprintf(b, sizeof b, "%d of 4096 pixels differ", bad); return fail(b); }
    return true;
}

// video_caps_runtime (AVD.md "B2 fix"): the decode half of d3d12core's CDevice::CacheVideoCaps (28000 arm64, VIDEO version 12), the calls EnsureVideoSupported makes before
// QueryInterface(ID3D12VideoDevice) can succeed.  Any failing call, a zero DECODE_PROFILE_COUNT or a zero DECODE_FORMAT_COUNT for {profile, ENCRYPTION_NONE, NONE} on a device that
// is not feature level 1_0_CORE / 1_0_GENERIC, or a decode output format without DECODER_OUTPUT makes the runtime throw: E_NOINTERFACE (the agx-int-129 vdec12 failure).
// With AGXUMD_VIDEODECODE=1 (the gate's decode run) every rule must hold; without it the scene checks the decode-off answer (count 0: no ID3D12VideoDevice on hardware).
static bool run_caps_runtime()
{
    static const GUID noenc = { 0x1b81bed0, 0xa0c7, 0x11d3, { 0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5 } };   // D3D12DDI_VIDEO_DECODE_BITSTREAM_ENCRYPTION_NONE
    static const GUID h264 = { 0x1b81be68, 0xa0c7, 0x11d3, { 0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5 } };
    const char *e = getenv("AGXUMD_VIDEODECODE");
    const bool on = e && atoi(e) != 0;
    char b[160];

    if (!tables()) return false;
    D3D12DDI_VIDEO_DECODE_PROFILE_COUNT_DATA_0032 pc = {};
    if (caps(D3D12DDICAPS_TYPE_VIDEO_0032_DECODE_PROFILE_COUNT, pc) != S_OK) return fail("DECODE_PROFILE_COUNT failed");
    if (!on) {
        if (pc.ProfileCount != 0) return fail("decode off: DECODE_PROFILE_COUNT is not 0");
        printf("     video_caps_runtime: decode off: 0 profiles, d3d12core refuses ID3D12VideoDevice on such a device (run with AGXUMD_VIDEODECODE=1 for the full replay)\n");
        return true;
    }
    if (pc.ProfileCount == 0) return fail("DECODE_PROFILE_COUNT 0: the runtime throws (PFND3D12DDI_VIDEO_GET_DECODE_PROFILE_COUNT)");
    std::vector<GUID> prof(pc.ProfileCount);
    D3D12DDI_VIDEO_DECODE_PROFILES_DATA_0020 pr = {}; pr.ProfileCount = pc.ProfileCount; pr.pProfiles = prof.data();
    if (caps(D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_PROFILES, pr) != S_OK) return fail("DECODE_PROFILES failed");
    D3D12DDI_VIDEO_PROCESS_MAX_INPUT_STREAMS_DATA_0020 mi = {};
    if (caps(D3D12DDICAPS_TYPE_VIDEO_0020_PROCESS_MAX_INPUT_STREAMS, mi) != S_OK) return fail("PROCESS_MAX_INPUT_STREAMS failed");
    for (const GUID &g : prof) {
        if (memcmp(&g, &h264, sizeof g) != 0) return fail("a profile other than H.264 VLD NoFGT");
        for (UINT il = 0; il < 2; il++) {   // CacheVideoDecodeFormatCaps(..., NONE) then (..., FIELD_BASED)
            D3D12DDI_VIDEO_DECODE_FORMAT_COUNT_DATA_0032 fc = {};
            fc.Configuration.DecodeProfile = g; fc.Configuration.BitstreamEncryption = noenc; fc.Configuration.InterlaceType = (D3D12DDI_VIDEO_CODED_INTERLACE_TYPE_0020)il;
            if (caps(D3D12DDICAPS_TYPE_VIDEO_0032_DECODE_FORMAT_COUNT, fc) != S_OK) return fail("DECODE_FORMAT_COUNT failed");
            if (il == 0 && fc.FormatCount == 0) return fail("DECODE_FORMAT_COUNT 0 for {H.264, ENCRYPTION_NONE, progressive}: the runtime throws (the 129 E_NOINTERFACE)");
            if (fc.FormatCount == 0) continue;
            std::vector<DXGI_FORMAT> fmts(fc.FormatCount);
            D3D12DDI_VIDEO_DECODE_FORMATS_DATA_0020 fd = {};
            fd.Configuration = fc.Configuration; fd.FormatCount = fc.FormatCount; fd.pOutputFormats = fmts.data();
            if (caps(D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_FORMATS, fd) != S_OK) return fail("DECODE_FORMATS failed");
            for (DXGI_FORMAT f : fmts) {
                UINT fs = 0;
                dt->pfnCheckFormatSupport(hdev, f, &fs);
                if (!(fs & D3D12DDI_FORMAT_SUPPORT_DECODER_OUTPUT)) { snprintf(b, sizeof b, "decode format %u lacks DECODER_OUTPUT (0x%x): the runtime throws", (unsigned)f, fs); return fail(b); }
            }
        }
        // what an application asks next (vdec12 / D3D11On12 CheckVideoDecoderFormat): the configuration with ENCRYPTION_NONE must be supported
        D3D12DDI_VIDEO_DECODE_SUPPORT_DATA_0020 ds = {};
        ds.Configuration.DecodeProfile = g; ds.Configuration.BitstreamEncryption = noenc; ds.Width = 176; ds.Height = 144; ds.DecodeFormat = DXGI_FORMAT_NV12;
        if (caps(D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_SUPPORT, ds) != S_OK || !(ds.SupportFlags & D3D12DDI_VIDEO_DECODE_SUPPORT_FLAG_0020_SUPPORTED))
            return fail("DECODE_SUPPORT {H.264, ENCRYPTION_NONE, NV12 176x144} is not supported");
    }
    return true;
}

} // namespace vg
