// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_ddi_video11.c - the D3D11 video sub-object of the native D3D11 UMD (VIDEO.md; unity TU, included after agxumd_ddi_d3d11.c and uses its statics).
 *
 * The runtime builds ID3D11VideoDevice / ID3D11VideoContext lazily: it calls pfnRetrieveSubObject(SubDeviceID 7 = D3DWDDM2_4DDI_VIDEO_FUNCTIONS) with a
 * D3DWDDM2_4DDI_VIDEO_INPUT { Relocate, pWDDM2_4VideoDeviceFuncs }; the runtime allocates the function table, the driver fills the pointers in place.
 * Without it QueryInterface(ID3D11VideoDevice) fails (ffmpeg d3d11va device creation, Chromium's video path).
 *
 * What is served (VIDEO11, retired: always on):
 *   decoder     H.264 VLD no-FGT + NV12 is LISTED (1 profile, 1 config: VIDEO11FIX, Wine test_h264_decoder), CreateVideoDecoder E_INVALIDARG = "not supported" (the default).  With AGX_GG_AVDDEC and a KMD
 *               node 1 (AvdNode 1, agx_vid11_node_ready): HEVC Main is listed too, CreateVideoDecoder / DecoderBeginFrame / SubmitDecoderBuffers / DecoderEndFrame run the AVD (agxumd_vdec11.c), the output
 *               views name slices of a BIND_DECODER NV12 array (planar 3, agxumd_d11res.c)
 *   processor   an enumerator (content description), caps (one stream, no filters), format support from agxumd_video.c, a processor object that stores the output /
 *               stream state of stream 0, input / output views, VideoProcessorBlt on the CPU: the immediate context is flushed, the source (and the destination, for
 *               the pixels outside the target rectangle) is read back through a STAGING copy of the regular copy path, agx_vid_convert converts / scales it, the result
 *               goes back through agx_d11_update (the UPLOADPLAIN path).  Speed is irrelevant for this scope (a software-decoded frame must be presentable).
 *   crypto      no: every entry that is not listed is one E_NOTIMPL stub (void-returning entries get a harmless garbage x0 / eax; the ABI of x64 and arm64 passes the
 *               arguments in registers and the caller cleans up, so ONE stub serves every signature)
 * No Apple word is involved (CPU-side object management, VIDEO-DECODE.md 3 C1). */

#include <stdarg.h>
#include <stdio.h>

#define VID11_MAGIC_ENUM 0x31314556u    /* "VE11" */
#define VID11_MAGIC_VP   0x31315056u    /* "VP11" */
#define VID11_MAGIC_VIEW 0x31314956u    /* "VI11" */

#define VID11_MAGIC_DEC  0x31314456u    /* "VD11" */
#define VID11_MAGIC_DVW  0x31315756u    /* "VW11" */

typedef void (APIENTRY *vid11_fn)(void);

typedef struct vid11_dec {
    uint32_t magic;
    agx_vd11_dec *d;
    uint32_t codec;
} vid11_dec;

typedef struct vid11_dview {
    uint32_t magic;
    agx_d11_res *res;
    UINT slice;
} vid11_dview;

typedef struct vid11_enum {
    uint32_t magic;
    D3D11_1DDI_VIDEO_PROCESSOR_CONTENT_DESC desc;
} vid11_enum;

typedef struct vid11_vp {
    uint32_t magic;
    vid11_enum *en;
    BOOL tgt_en;  RECT tgt;                                  /* output target rectangle */
    float bg[4];                                             /* background colour, RGBA */
    UINT alpha_mode;
    D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE ocs, scs;         /* output / stream 0 colour space (the 2.0 DDI sets a DXGI colour space instead: ocs1 / scs1, -1 = unset) */
    int ocs1, scs1;
    BOOL src_en;  RECT src;                                  /* stream 0 source / destination rectangle */
    BOOL dst_en;  RECT dst;
} vid11_vp;

typedef struct vid11_view {
    uint32_t magic;
    agx_d11_res *res;
    UINT slice, mip;
} vid11_view;

/* ---------------- the stub every unlisted entry points at ---------------- */
static HRESULT APIENTRY vid11_stub(void) { return E_NOTIMPL; }

/* ---------------- AVDDDI: the node and the clock ---------------- */
static uint64_t vid11_now_ms(void) { return (uint64_t)GetTickCount64(); }
static void vid11_sleep_ms(uint32_t ms) { Sleep(ms); }
static void vid11_vlog(const char *fmt, ...)
{
    char b[256];
    va_list ap;

    va_start(ap, fmt);
    _vsnprintf_s(b, sizeof b, _TRUNCATE, fmt, ap);
    va_end(ap);
    agx_log("%s", b);
}

/* AGX_GG_AVDDEC and a node-1 context: probed once per device (a context made and destroyed).  Arms the decoder registry of agx_d11_dev (the array creation and the CPU consumers need it) */
static int agx_vid11_node_ready(agx_d3d11_wdev *w)
{
    if (!w)
        return 0;
    if (w->vd_node == 0) {
        w->vd_node = 2;
        if ((agx_gg_bits() & AGX_GG_AVDDEC) && w->d11.k) {
            agx_vd11_env e;

            e.now_ms = vid11_now_ms; e.sleep_ms = vid11_sleep_ms; e.log = vid11_vlog;
            agx_vd11_set_env(&e);
            if (agx_vd11_probe(w->d11.k)) {
                w->vd_node = 1;
                w->d11.dec_u = &w->vreg;
                w->d11.dec_wait = agx_vd11_reg_wait;
            }
            agx_log("d3d11 video: AVDDEC on, node-1 context %s", w->vd_node == 1 ? "available: the decoder is served" : "refused (the KMD reports no video-decode node): no decoder");
        }
    }
    return w->vd_node == 1;
}

static int vid11_hevc_listed(D3D10DDI_HDEVICE h) { return (agx_gg_bits() & AGX_GG_AVDDEC) && agx_vid11_node_ready(agx_d3d11_wdev_of(h)); }

/* ---------------- decoder ---------------- */
static VOID APIENTRY vid11_GetVideoDecoderProfileCount(D3D10DDI_HDEVICE h, UINT *n) { if (n) *n = agx_vid_dec_profile_count_h(vid11_hevc_listed(h)); }
static VOID APIENTRY vid11_GetVideoDecoderProfile(D3D10DDI_HDEVICE h, UINT i, GUID *g)
{
    uint8_t b[16];

    if (g && agx_vid_dec_profile_h(i, b, vid11_hevc_listed(h)) == 0)
        memcpy(g, b, 16);
}
static VOID APIENTRY vid11_CheckVideoDecoderFormat(D3D10DDI_HDEVICE h, CONST GUID *g, DXGI_FORMAT f, BOOL *ok) { if (ok) *ok = g && agx_vid_dec_format_ok_h((const uint8_t *)g, (uint32_t)f, vid11_hevc_listed(h)) ? TRUE : FALSE; }
static VOID APIENTRY vid11_GetVideoDecoderConfigCount(D3D10DDI_HDEVICE h, CONST D3D11_1DDI_VIDEO_DECODER_DESC *d, UINT *n) { if (n) *n = d ? agx_vid_dec_config_count_h((const uint8_t *)&d->Guid, (uint32_t)d->OutputFormat, vid11_hevc_listed(h)) : 0; }
static VOID APIENTRY vid11_GetVideoDecoderConfig(D3D10DDI_HDEVICE h, CONST D3D11_1DDI_VIDEO_DECODER_DESC *d, UINT i, D3D11_1DDI_VIDEO_DECODER_CONFIG *c)
{
    agx_vid_dec_cfg k;

    if (!d || !c || agx_vid_dec_config_h((const uint8_t *)&d->Guid, (uint32_t)d->OutputFormat, i, &k, vid11_hevc_listed(h)) != 0)
        return;
    memset(c, 0, sizeof *c);
    memcpy(&c->guidConfigBitstreamEncryption, k.bitstream_enc, 16);
    memcpy(&c->guidConfigMBcontrolEncryption, k.mbcontrol_enc, 16);
    memcpy(&c->guidConfigResidDiffEncryption, k.residdiff_enc, 16);
    c->ConfigBitstreamRaw = k.bitstream_raw;
    c->ConfigResidDiffAccelerator = k.residdiff_accel;
    c->ConfigHostInverseScan = k.host_inverse_scan;
    c->ConfigSpecificIDCT = k.specific_idct;
    c->ConfigMinRenderTargetBuffCount = k.min_rt_buffers;
}
/* the buffer types of DXVA H.264 / HEVC VLD (short slices): picture parameters, inverse quantization matrix, slice control, bitstream.  The runtime creates one resource of the reported size and usage per type
 * and hands it to the app through GetDecoderBuffer (Map); SubmitDecoderBuffers names the resources back.  Without the decoder: none (as before) */
static VOID APIENTRY vid11_GetVideoDecoderBufferTypeCount(D3D10DDI_HDEVICE h, CONST D3D11_1DDI_VIDEO_DECODER_DESC *d, UINT *n)
{
    if (n)
        *n = (d && vid11_hevc_listed(h) && agx_vid_dec_format_ok_h((const uint8_t *)&d->Guid, (uint32_t)d->OutputFormat, 1)) ? AGX_VD11_BUF_TYPES : 0u;
}
static VOID APIENTRY vid11_GetVideoDecoderBufferInfo(D3D10DDI_HDEVICE h, CONST D3D11_1DDI_VIDEO_DECODER_DESC *d, UINT i, D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO *b)
{
    static const UINT types[AGX_VD11_BUF_TYPES] = {AGX_VD11_BUF_PICTURE_PARAMETERS, AGX_VD11_BUF_INVERSE_QUANTIZATION_MATRIX, AGX_VD11_BUF_SLICE_CONTROL, AGX_VD11_BUF_BITSTREAM};
    static const UINT sizes[AGX_VD11_BUF_TYPES] = {AGX_VD11_PP_BYTES, AGX_VD11_QM_BYTES, AGX_VD11_SLICE_BYTES, AGX_VD11_BS_BYTES};

    (void)d;
    if (!b || i >= AGX_VD11_BUF_TYPES || !vid11_hevc_listed(h))
        return;
    b->Type = (D3D11_1DDI_VIDEO_DECODER_BUFFER_TYPE)types[i];
    b->Size = sizes[i];
    b->Usage = (UINT)D3D10_DDI_USAGE_DYNAMIC;                /* [O] the usage the runtime creates the buffer resources with (Map WRITE_DISCARD): unproven until the first run */
}
static SIZE_T APIENTRY vid11_CalcPrivateVideoDecoderSize(D3D10DDI_HDEVICE h, CONST D3D11_1DDIARG_CREATEVIDEODECODER *a) { (void)h; (void)a; return sizeof(vid11_dec) < 16 ? 16 : sizeof(vid11_dec); }
static HRESULT APIENTRY vid11_CreateVideoDecoder(D3D10DDI_HDEVICE h, CONST D3D11_1DDIARG_CREATEVIDEODECODER *a, D3D11_1DDI_HDECODE hd, D3D11_1DDI_HRTDECODE rt)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(h);
    vid11_dec *v = (vid11_dec *)hd.pDrvPrivate;
    const char *why = NULL;
    uint32_t codec;
    agx_vid_dec_cfg k;

    (void)rt;
    if (!w || !a || !v || !(agx_gg_bits() & AGX_GG_AVDDEC) || !agx_vid11_node_ready(w))
        return E_INVALIDARG;                                 /* the default: the listed profile has no decoder behind it: the caller (Wine test, ffmpeg) treats E_INVALIDARG as "not supported" */
    codec = agx_vid_dec_is_hevc((const uint8_t *)&a->Desc.Guid) ? AGX_VD11_HEVC : AGX_VD11_H264;
    if (!agx_vid_dec_format_ok_h((const uint8_t *)&a->Desc.Guid, (uint32_t)a->Desc.OutputFormat, 1) || agx_vid_dec_config_h((const uint8_t *)&a->Desc.Guid, (uint32_t)a->Desc.OutputFormat, 0, &k, 1) != 0) {
        agx_log("CreateVideoDecoder refused: profile / format not listed");
        return E_INVALIDARG;
    }
    if (a->Config.ConfigBitstreamRaw != k.bitstream_raw || a->Config.ConfigMBcontrolRasterOrder || a->Config.ConfigResidDiffHost) {
        agx_log("CreateVideoDecoder refused: config raw %u (served %u), mb raster %u, resid host %u", (unsigned)a->Config.ConfigBitstreamRaw, (unsigned)k.bitstream_raw, (unsigned)a->Config.ConfigMBcontrolRasterOrder,
                (unsigned)a->Config.ConfigResidDiffHost);
        return E_INVALIDARG;
    }
    memset(v, 0, sizeof *v);
    v->d = agx_vd11_create(&w->vreg, w->d11.k, codec, a->Desc.SampleWidth, a->Desc.SampleHeight, &why);
    if (!v->d) {
        agx_log("CreateVideoDecoder refused (%s %ux%u): %s", codec == AGX_VD11_HEVC ? "HEVC" : "H.264", (unsigned)a->Desc.SampleWidth, (unsigned)a->Desc.SampleHeight, why ? why : "?");
        return E_INVALIDARG;
    }
    v->magic = VID11_MAGIC_DEC;
    v->codec = codec;
    return S_OK;
}
static VOID APIENTRY vid11_DestroyVideoDecoder(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE hd)
{
    vid11_dec *v = (vid11_dec *)hd.pDrvPrivate;

    (void)h;
    if (v && v->magic == VID11_MAGIC_DEC) {
        agx_vd11_destroy(v->d);
        v->d = NULL;
        v->magic = 0;
    }
}
static vid11_dec *vid11_dec_of(D3D11_1DDI_HDECODE hd)
{
    vid11_dec *v = (vid11_dec *)hd.pDrvPrivate;

    return (v && v->magic == VID11_MAGIC_DEC && v->d) ? v : NULL;
}
static SIZE_T APIENTRY vid11_CalcPrivateDecoderOutputViewSize(D3D10DDI_HDEVICE h, CONST D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW *a) { (void)h; (void)a; return sizeof(vid11_dview); }
static HRESULT APIENTRY vid11_CreateDecoderOutputView(D3D10DDI_HDEVICE h, CONST D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW *a, D3D11_1DDI_HVIDEODECODEROUTPUTVIEW hv, D3D11_1DDI_HRTVIDEODECODEROUTPUTVIEW rt)
{
    vid11_dview *v = (vid11_dview *)hv.pDrvPrivate;
    agx_d11_res *r = a ? (agx_d11_res *)a->hDrvResource.pDrvPrivate : NULL;
    agx_d11_decsurf ds;

    (void)h; (void)rt;
    if (!v || !r || r->magic != AGX_D11_MAGIC_RES || agx_d11_decsurf_get(r, a->FirstArraySlice, &ds) != 0 || a->ArraySize > 1u || a->MipSlice != 0) {
        agx_log("CreateVideoDecoderOutputView refused: not one slice of a decoder array of ours");
        return E_INVALIDARG;
    }
    v->magic = VID11_MAGIC_DVW;
    v->res = r;
    v->slice = a->FirstArraySlice;
    return S_OK;
}
static VOID APIENTRY vid11_DestroyDecoderOutputView(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEODECODEROUTPUTVIEW hv) { vid11_dview *v = (vid11_dview *)hv.pDrvPrivate; (void)h; if (v) v->magic = 0; }

static HRESULT APIENTRY vid11_DecoderBeginFrame(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE hd, CONST D3DWDDM2_4DDIARG_VIDEODECODERBEGINFRAME *a)
{
    vid11_dec *v = vid11_dec_of(hd);
    vid11_dview *vw = a ? (vid11_dview *)a->hOutputView.pDrvPrivate : NULL;
    agx_d11_decsurf ds;
    agx_vd11_surf s;
    const char *why = NULL;

    (void)h;
    if (!v || !vw || vw->magic != VID11_MAGIC_DVW || agx_d11_decsurf_get(vw->res, vw->slice, &ds) != 0) {
        agx_log("DecoderBeginFrame refused: no decoder / output view of ours");
        return E_INVALIDARG;
    }
    s.id = ds.id; s.slice = ds.slice; s.width = ds.width; s.height = ds.height; s.pitch = ds.pitch; s.va = ds.va; s.uv_off = ds.uv_off; s.bytes = ds.bytes;
    if (agx_vd11_begin(v->d, &s, &why) != 0) {
        agx_log("DecoderBeginFrame refused: %s", why ? why : "?");
        return E_INVALIDARG;
    }
    return S_OK;
}

typedef struct vid11_buf { agx_d11_res *res; UINT type, off, size; } vid11_buf;

static HRESULT vid11_submit(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE hd, UINT n, const vid11_buf *b)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(h);
    vid11_dec *v = vid11_dec_of(hd);
    const char *why = NULL;
    HRESULT hr = S_OK;
    UINT i;

    if (!w || !v || (n && !b))
        return E_INVALIDARG;
    for (i = 0; i < n && hr == S_OK; i++) {
        const uint8_t *p = NULL;
        uint32_t bytes = 0;

        if (!b[i].res || b[i].res->magic != AGX_D11_MAGIC_RES || agx_d11_buf_cpu(&w->d11, b[i].res, &p, &bytes) != 0) {
            agx_log("SubmitDecoderBuffers: buffer %u (type %u) is not a CPU-readable buffer of ours", (unsigned)i, (unsigned)b[i].type);
            return E_INVALIDARG;
        }
        if ((uint64_t)b[i].off + b[i].size > bytes) {
            agx_log("SubmitDecoderBuffers: buffer %u (type %u) range %u + %u is outside its %u bytes", (unsigned)i, (unsigned)b[i].type, (unsigned)b[i].off, (unsigned)b[i].size, (unsigned)bytes);
            hr = E_INVALIDARG;
        } else if (agx_vd11_buffer(v->d, b[i].type, p + b[i].off, b[i].size, &why) != 0) {
            agx_log("SubmitDecoderBuffers: buffer %u (type %u) refused: %s", (unsigned)i, (unsigned)b[i].type, why ? why : "?");
            hr = E_INVALIDARG;
        }
        agx_d11_buf_cpu_end(&w->d11, b[i].res);
    }
    if (hr == S_OK && agx_vd11_translate(v->d, &why) != 0) {
        agx_log("SubmitDecoderBuffers: the stream is refused: %s (the app falls back to software decoding)", why ? why : "?");
        hr = E_INVALIDARG;
    }
    return hr;
}
static HRESULT APIENTRY vid11_SubmitDecoderBuffers(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE hd, UINT n, CONST D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC *d)
{
    vid11_buf b[8];
    UINT i;

    if (n > 8 || (n && !d))
        return E_INVALIDARG;
    for (i = 0; i < n; i++) { b[i].res = (agx_d11_res *)d[i].hResource.pDrvPrivate; b[i].type = (UINT)d[i].BufferType; b[i].off = d[i].DataOffset; b[i].size = d[i].DataSize; }
    return vid11_submit(h, hd, n, b);
}
static HRESULT APIENTRY vid11_SubmitDecoderBuffers2(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE hd, UINT n, CONST D3DWDDM2_4DDI_VIDEO_DECODER_BUFFER_DESC *d)
{
    vid11_buf b[8];
    UINT i;

    if (n > 8 || (n && !d))
        return E_INVALIDARG;
    for (i = 0; i < n; i++) { b[i].res = (agx_d11_res *)d[i].hResource.pDrvPrivate; b[i].type = (UINT)d[i].BufferType; b[i].off = d[i].DataOffset; b[i].size = d[i].DataSize; }
    return vid11_submit(h, hd, n, b);
}
static VOID APIENTRY vid11_DecoderEndFrame(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE hd)
{
    vid11_dec *v = vid11_dec_of(hd);
    const char *why = NULL;

    (void)h;
    if (v && agx_vd11_end(v->d, &why) < 0)
        agx_log("DecoderEndFrame: %s", why ? why : "?");
}
static HRESULT APIENTRY vid11_GetContentProtectionCaps(D3D10DDI_HDEVICE h, CONST GUID *ct, CONST GUID *dp, D3D11_1DDI_VIDEO_CONTENT_PROTECTION_CAPS *c)
{
    (void)h; (void)ct; (void)dp;
    if (c)
        memset(c, 0, sizeof *c);
    return S_OK;
}
static VOID APIENTRY vid11_QueryVideoCapabilities(D3D10DDI_HDEVICE h, D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY q, UINT size, VOID *data)
{
    (void)h; (void)q;
    if (data && size)
        memset(data, 0, size);                               /* no decoder caps, no downsampling, no histogram */
}

/* ---------------- processor enumerator ---------------- */
static SIZE_T APIENTRY vid11_CalcPrivateVideoProcessorEnumSize(D3D10DDI_HDEVICE h, CONST D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM *a) { (void)h; (void)a; return sizeof(vid11_enum); }
static HRESULT APIENTRY vid11_CreateVideoProcessorEnum(D3D10DDI_HDEVICE h, CONST D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM *a, D3D11_1DDI_HVIDEOPROCESSORENUM he, D3D11_1DDI_HRTVIDEOPROCESSORENUM rt)
{
    vid11_enum *e = (vid11_enum *)he.pDrvPrivate;

    (void)h; (void)rt;
    if (!e || !a)
        return E_INVALIDARG;
    e->magic = VID11_MAGIC_ENUM;
    e->desc = a->Desc;
    return S_OK;
}
static VOID APIENTRY vid11_DestroyVideoProcessorEnum(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM he)
{
    vid11_enum *e = (vid11_enum *)he.pDrvPrivate;

    (void)h;
    if (e)
        e->magic = 0;
}
static VOID APIENTRY vid11_CheckVideoProcessorFormat(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM he, DXGI_FORMAT f, UINT *flags)
{
    (void)h; (void)he;
    if (flags)
        *flags = (agx_vid_input_format((uint32_t)f) ? (UINT)D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT : 0u) | ((agx_vid_output_format((uint32_t)f) || agx_vid_output_format_nv12((uint32_t)f)) ? (UINT)D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT : 0u);
}
static VOID APIENTRY vid11_GetVideoProcessorCaps(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM he, D3D11_1DDI_VIDEO_PROCESSOR_CAPS *c)
{
    (void)h; (void)he;
    if (!c)
        return;
    memset(c, 0, sizeof *c);
    c->DeviceCaps = D3D11_1DDI_VIDEO_PROCESSOR_DEVICE_CAPS_RGB_RANGE_CONVERSION | D3D11_1DDI_VIDEO_PROCESSOR_DEVICE_CAPS_YCbCr_MATRIX_CONVERSION | D3D11_1DDI_VIDEO_PROCESSOR_DEVICE_CAPS_NOMINAL_RANGE;
    c->FeatureCaps = D3D11_1DDI_VIDEO_PROCESSOR_FEATURE_CAPS_ALPHA_FILL;
    c->RateConversionCapsCount = 1;
    c->MaxInputStreams = 1;                                  /* the same limit as the D3D12 processor: the runtime / TranslationLayer blits the other streams itself */
    c->MaxStreamStates = 1;
}
static VOID APIENTRY vid11_GetVideoProcessorRateConversionCaps(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM he, UINT i, D3D11_1DDI_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS *c)
{
    (void)h; (void)he; (void)i;
    if (c)
        memset(c, 0, sizeof *c);
}
static VOID APIENTRY vid11_GetVideoProcessorCustomRate(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM he, UINT i, UINT j, D3D11_1DDI_VIDEO_PROCESSOR_CUSTOM_RATE *c)
{
    (void)h; (void)he; (void)i; (void)j;
    if (c)
        memset(c, 0, sizeof *c);
}
static VOID APIENTRY vid11_GetVideoProcessorFilterRange(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM he, D3D11_1DDI_VIDEO_PROCESSOR_FILTER f, D3D11_1DDI_VIDEO_PROCESSOR_FILTER_RANGE *r)
{
    (void)h; (void)he; (void)f;
    if (r)
        memset(r, 0, sizeof *r);
}
static VOID APIENTRY vid11_CheckVideoProcessorFormatConversion(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM he, D3DWDDM2_0DDI_CHECK_VIDEO_PROCESSOR_FORMAT_CONVERSION *c)
{
    (void)h; (void)he;
    if (c)
        c->Supported = agx_vid_input_format((uint32_t)c->InputFormat) && (agx_vid_output_format((uint32_t)c->OutputFormat) || agx_vid_output_format_nv12((uint32_t)c->OutputFormat)) &&
                       agx_vid_colorspace_ok((uint32_t)c->InputFormat, (uint32_t)c->InputColorSpace) && agx_vid_colorspace_ok((uint32_t)c->OutputFormat, (uint32_t)c->OutputColorSpace);
}

/* ---------------- processor object and its state stores ---------------- */
static SIZE_T APIENTRY vid11_CalcPrivateVideoProcessorSize(D3D10DDI_HDEVICE h, CONST D3D11_1DDIARG_CREATEVIDEOPROCESSOR *a) { (void)h; (void)a; return sizeof(vid11_vp); }
static HRESULT APIENTRY vid11_CreateVideoProcessor(D3D10DDI_HDEVICE h, CONST D3D11_1DDIARG_CREATEVIDEOPROCESSOR *a, D3D11_1DDI_HVIDEOPROCESSOR hp, D3D11_1DDI_HRTVIDEOPROCESSOR rt)
{
    vid11_vp *p = (vid11_vp *)hp.pDrvPrivate;

    (void)h; (void)rt;
    if (!p || !a)
        return E_INVALIDARG;
    memset(p, 0, sizeof *p);
    p->magic = VID11_MAGIC_VP;
    p->en = (vid11_enum *)a->hVideoProcessorEnum.pDrvPrivate;
    p->bg[3] = 1.0f;
    p->ocs1 = p->scs1 = -1;
    return S_OK;
}
static VOID APIENTRY vid11_DestroyVideoProcessor(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR hp)
{
    vid11_vp *p = (vid11_vp *)hp.pDrvPrivate;

    (void)h;
    if (p)
        p->magic = 0;
}
static vid11_vp *vid11_vp_of(D3D11_1DDI_HVIDEOPROCESSOR hp)
{
    vid11_vp *p = (vid11_vp *)hp.pDrvPrivate;

    return (p && p->magic == VID11_MAGIC_VP) ? p : NULL;
}
static VOID APIENTRY vid11_SetOutputTargetRect(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR hp, BOOL en, CONST RECT *r)
{
    vid11_vp *p = vid11_vp_of(hp);

    (void)h;
    if (p) { p->tgt_en = en && r; if (p->tgt_en) p->tgt = *r; }
}
static VOID APIENTRY vid11_SetOutputBackgroundColor(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR hp, BOOL ycbcr, CONST D3D11_1DDI_VIDEO_COLOR *c)
{
    vid11_vp *p = vid11_vp_of(hp);

    (void)h;
    if (!p || !c)
        return;
    if (!ycbcr) {
        p->bg[0] = c->RGBA.R; p->bg[1] = c->RGBA.G; p->bg[2] = c->RGBA.B; p->bg[3] = c->RGBA.A;
    } else {                                                 /* full-range BT.601 YCbCr -> RGB, in floats */
        const float y = c->YCbCr.Y, cb = c->YCbCr.Cb - 0.5f, cr = c->YCbCr.Cr - 0.5f;

        p->bg[0] = y + 1.402f * cr; p->bg[1] = y - 0.344136f * cb - 0.714136f * cr; p->bg[2] = y + 1.772f * cb; p->bg[3] = c->YCbCr.A;
    }
}
static VOID APIENTRY vid11_SetOutputColorSpace(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR hp, CONST D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE *cs)
{
    vid11_vp *p = vid11_vp_of(hp);

    (void)h;
    if (p && cs) { p->ocs = *cs; p->ocs1 = -1; }
}
static VOID APIENTRY vid11_SetOutputAlphaFillMode(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR hp, D3D11_1DDI_VIDEO_PROCESSOR_ALPHA_FILL_MODE m, UINT stream)
{
    vid11_vp *p = vid11_vp_of(hp);

    (void)h; (void)stream;
    if (p) p->alpha_mode = (UINT)m;
}
static VOID APIENTRY vid11_SetStreamColorSpace(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR hp, UINT s, CONST D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE *cs)
{
    vid11_vp *p = vid11_vp_of(hp);

    (void)h;
    if (p && s == 0 && cs) { p->scs = *cs; p->scs1 = -1; }
}
static VOID APIENTRY vid11_SetStreamSourceRect(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR hp, UINT s, BOOL en, CONST RECT *r)
{
    vid11_vp *p = vid11_vp_of(hp);

    (void)h;
    if (p && s == 0) { p->src_en = en && r; if (p->src_en) p->src = *r; }
}
static VOID APIENTRY vid11_SetStreamDestRect(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR hp, UINT s, BOOL en, CONST RECT *r)
{
    vid11_vp *p = vid11_vp_of(hp);

    (void)h;
    if (p && s == 0) { p->dst_en = en && r; if (p->dst_en) p->dst = *r; }
}
static VOID APIENTRY vid11_SetOutputColorSpace1(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR hp, D3DDDI_COLOR_SPACE_TYPE cs)
{
    vid11_vp *p = vid11_vp_of(hp);

    (void)h;
    if (p) p->ocs1 = (int)cs;
}
static VOID APIENTRY vid11_SetStreamColorSpace1(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR hp, UINT s, D3DDDI_COLOR_SPACE_TYPE cs)
{
    vid11_vp *p = vid11_vp_of(hp);

    (void)h;
    if (p && s == 0) p->scs1 = (int)cs;
}
static HRESULT APIENTRY vid11_GetBehaviorHints(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR hp, UINT w, UINT ht, DXGI_FORMAT f, UINT n, CONST D3DWDDM2_0DDI_VIDEO_PROCESSOR_STREAM_BEHAVIOR_HINT *s, UINT *hints)
{
    (void)h; (void)hp; (void)w; (void)ht; (void)f; (void)n; (void)s;
    if (hints)
        *hints = 0;
    return S_OK;
}

/* ---------------- views ---------------- */
static SIZE_T APIENTRY vid11_CalcPrivateInputViewSize(D3D10DDI_HDEVICE h, CONST D3D11_1DDIARG_CREATEVIDEOPROCESSORINPUTVIEW *a) { (void)h; (void)a; return sizeof(vid11_view); }
static SIZE_T APIENTRY vid11_CalcPrivateOutputViewSize(D3D10DDI_HDEVICE h, CONST D3D11_1DDIARG_CREATEVIDEOPROCESSOROUTPUTVIEW *a) { (void)h; (void)a; return sizeof(vid11_view); }
static HRESULT APIENTRY vid11_CreateInputView(D3D10DDI_HDEVICE h, CONST D3D11_1DDIARG_CREATEVIDEOPROCESSORINPUTVIEW *a, D3D11_1DDI_HVIDEOPROCESSORINPUTVIEW hv, D3D11_1DDI_HRTVIDEOPROCESSORINPUTVIEW rt)
{
    vid11_view *v = (vid11_view *)hv.pDrvPrivate;

    (void)h; (void)rt;
    if (!v || !a || !a->hDrvResource.pDrvPrivate)
        return E_INVALIDARG;
    v->magic = VID11_MAGIC_VIEW;
    v->res = (agx_d11_res *)a->hDrvResource.pDrvPrivate;
    v->slice = a->FirstArraySlice;
    v->mip = a->MipSlice;
    return S_OK;
}
static HRESULT APIENTRY vid11_CreateOutputView(D3D10DDI_HDEVICE h, CONST D3D11_1DDIARG_CREATEVIDEOPROCESSOROUTPUTVIEW *a, D3D11_1DDI_HVIDEOPROCESSOROUTPUTVIEW hv, D3D11_1DDI_HRTVIDEOPROCESSOROUTPUTVIEW rt)
{
    vid11_view *v = (vid11_view *)hv.pDrvPrivate;

    (void)h; (void)rt;
    if (!v || !a || !a->hDrvResource.pDrvPrivate)
        return E_INVALIDARG;
    v->magic = VID11_MAGIC_VIEW;
    v->res = (agx_d11_res *)a->hDrvResource.pDrvPrivate;
    v->slice = a->FirstArraySlice;
    v->mip = a->MipSlice;
    return S_OK;
}
static VOID APIENTRY vid11_DestroyInputView(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORINPUTVIEW hv) { vid11_view *v = (vid11_view *)hv.pDrvPrivate; (void)h; if (v) v->magic = 0; }
static VOID APIENTRY vid11_DestroyOutputView(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOROUTPUTVIEW hv) { vid11_view *v = (vid11_view *)hv.pDrvPrivate; (void)h; if (v) v->magic = 0; }
static VOID APIENTRY vid11_InputViewReadAfterWriteHazard(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORINPUTVIEW hv, D3D10DDI_HRESOURCE hr) { (void)h; (void)hv; (void)hr; }

/* ---------------- VideoProcessorBlt ---------------- */

/* the colour space the processor works in for one side (agxumd_video.h AGX_VID_CS_*): the DXGI colour space of the 2.0 DDI when it is one the converter knows, else the 1.1 bits */
static uint32_t vid11_cs_of(uint32_t fmt, const D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE *cs, int cs1)
{
    if (cs1 >= 0 && agx_vid_colorspace_ok(fmt, (uint32_t)cs1))
        return (uint32_t)cs1;
    if (fmt == AGX_VID_DXGI_NV12) {
        const int full = cs->Nominal_Range == D3D11_1DDI_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255, m709 = cs->YCbCr_Matrix != 0;

        return full ? (m709 ? AGX_VID_CS_YCBCR_FULL_G22_P709 : AGX_VID_CS_YCBCR_FULL_G22_P601) : (m709 ? AGX_VID_CS_YCBCR_STUDIO_G22_P709 : AGX_VID_CS_YCBCR_STUDIO_G22_P601);
    }
    return cs->RGB_Range ? AGX_VID_CS_RGB_STUDIO_G22_P709 : AGX_VID_CS_RGB_FULL_G22_P709;
}

/* a STAGING texture of the shape of `r` filled from it and mapped: the copy goes through the regular copy path, then the immediate context is flushed and the staging
 * texture mapped.  *st is the staging resource (the caller unmaps and destroys it), *m the mapping.  S_OK or an HRESULT */
static HRESULT vid11_pull(D3D10DDI_HDEVICE h, agx_d3d11_wdev *w, agx_d11_res *r, UINT slice, agx_d11_res *st, agx_d11_mapped *m)
{
    agx_d11_create c;
    D3D10DDI_HRESOURCE hs, hr;
    int32_t rc;

    memset(&c, 0, sizeof c);
    c.dim = AGX_D11_DIM_TEX2D; c.usage = AGX_D11_USAGE_STAGING; c.cpu_access = 0x20000u;   /* READ (the value the host tests use) */
    c.width = r->width; c.height = r->height; c.depth = 1; c.mips = 1; c.array = 1; c.samples = 1; c.dxgi_format = r->dxgi_format;
    rc = agx_d11_res_create(&w->d11, st, &c);
    if (rc != 0)
        return E_OUTOFMEMORY;
    hs.pDrvPrivate = st;
    hr.pDrvPrivate = r;
    agx_d3d11_copy_common(h, hs, 0, 0, 0, 0, hr, slice, NULL, 1);      /* slice: a decoder array's slice (AVDDDI; the copy waits for its decode), else 0 */
    agx_d11_flush(&w->ctx, AGX_D11_FR_FLUSH);
    memset(m, 0, sizeof *m);
    rc = agx_d11_map(&w->d11, st, 0, AGX_D11_MAP_READWRITE, 0, m);
    if (rc != 0) {
        agx_d11_res_destroy(&w->d11, st);
        return E_FAIL;
    }
    return S_OK;
}

static HRESULT APIENTRY vid11_Blt_impl(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR hp, D3D11_1DDI_HVIDEOPROCESSOROUTPUTVIEW hov, UINT frame, UINT nstreams, CONST D3D11_1DDI_VIDEO_PROCESSOR_STREAM *s)
{
    agx_d3d11_wdev *w = agx_d3d11_wdev_of(h);
    vid11_vp *p = vid11_vp_of(hp);
    vid11_view *iv, *ov = (vid11_view *)hov.pDrvPrivate;
    agx_d11_res sstg, dstg;
    agx_d11_mapped sm, dm;
    agx_video_blit b;
    const char *why = NULL;
    HRESULT hr;
    static unsigned logged;

    (void)frame;
    if (!w || !p || !ov || ov->magic != VID11_MAGIC_VIEW || !s || nstreams < 1) {
        agx_log("VideoProcessorBlt refused: device %p processor %p output view %p (magic %x) streams %p n %u", (void *)w, (void *)p, (void *)ov, ov ? (unsigned)ov->magic : 0u, (const void *)s, (unsigned)nstreams);
        return E_INVALIDARG;
    }
    if (!s[0].Enable)
        return S_OK;
    iv = (vid11_view *)s[0].hInputSurface.pDrvPrivate;
    if (!iv || iv->magic != VID11_MAGIC_VIEW || !iv->res || !ov->res) {
        agx_log("VideoProcessorBlt refused: input view %p (magic %x) res %p, output res %p", (void *)iv, iv ? (unsigned)iv->magic : 0u, iv ? (void *)iv->res : NULL, (void *)ov->res);
        return E_INVALIDARG;
    }
    if ((iv->slice != 0 && iv->res->planar != 3) || ov->slice != 0 || iv->mip != 0 || ov->mip != 0) {
        agx_log("VideoProcessorBlt refused: array slice / mip shapes (in %u/%u out %u/%u)", (unsigned)iv->slice, (unsigned)iv->mip, (unsigned)ov->slice, (unsigned)ov->mip);
        return E_INVALIDARG;
    }
    memset(&b, 0, sizeof b);
    b.src.format = iv->res->dxgi_format; b.src.width = iv->res->width; b.src.height = iv->res->height;
    b.dst.format = ov->res->dxgi_format; b.dst.width = ov->res->width; b.dst.height = ov->res->height;
    b.src_rect.right = (int32_t)b.src.width; b.src_rect.bottom = (int32_t)b.src.height;       /* no rectangle set = the whole surface */
    b.dst_rect.right = (int32_t)b.dst.width; b.dst_rect.bottom = (int32_t)b.dst.height;
    if (p->src_en) { b.src_rect.left = p->src.left; b.src_rect.top = p->src.top; b.src_rect.right = p->src.right; b.src_rect.bottom = p->src.bottom; }
    if (p->dst_en) { b.dst_rect.left = p->dst.left; b.dst_rect.top = p->dst.top; b.dst_rect.right = p->dst.right; b.dst_rect.bottom = p->dst.bottom; }
    if (p->tgt_en) { b.target_rect.left = p->tgt.left; b.target_rect.top = p->tgt.top; b.target_rect.right = p->tgt.right; b.target_rect.bottom = p->tgt.bottom; }
    b.src_cs = vid11_cs_of(b.src.format, &p->scs, p->scs1);
    b.dst_cs = vid11_cs_of(b.dst.format, &p->ocs, p->ocs1);
    memcpy(b.background, p->bg, sizeof b.background);
    b.alpha_opaque = p->alpha_mode == D3D11_1DDI_VIDEO_PROCESSOR_ALPHA_FILL_MODE_OPAQUE;
    if (b.dst.format == AGX_VID_DXGI_NV12) {              /* NV12 output: checked inside agx_vid_convert_nv12 (the RGB-only output rule of the D3D12 caps stays) */
        agx_video_blit chk = b;

        chk.dst.format = AGX_DXGI_B8G8R8A8_UNORM; chk.dst_cs = AGX_VID_CS_RGB_FULL_G22_P709;
        if (agx_vid_blit_check(&chk, &why) != 0)
            goto refused;
    } else if (agx_vid_blit_check(&b, &why) != 0) {
    refused:
        agx_log("VideoProcessorBlt refused: %s (in %ux%u fmt %u cs %u, out %ux%u fmt %u cs %u)", why ? why : "?", b.src.width, b.src.height, b.src.format, b.src_cs, b.dst.width, b.dst.height, b.dst.format, b.dst_cs);
        return E_INVALIDARG;
    }
    if ((agx_gg_bits() & AGX_GG_VIDGPU) && b.dst.format != AGX_VID_DXGI_NV12 && agx_d11_video_blt(&w->ctx, iv->res, ov->res, &b) == 0) {   /* VIDGPU: one render pass; the CPU path below is the fallback for every shape the pass refuses */
        if (logged++ < 8)
            agx_log("VideoProcessorBlt: %ux%u fmt %u (cs %u) -> %ux%u fmt %u (cs %u): GPU pass", b.src.width, b.src.height, b.src.format, b.src_cs, b.dst.width, b.dst.height, b.dst.format, b.dst_cs);
        return S_OK;
    }
    agx_d11_flush(&w->ctx, AGX_D11_FR_FLUSH);
    hr = vid11_pull(h, w, iv->res, iv->res->planar == 3 ? iv->slice : 0u, &sstg, &sm);
    if (hr != S_OK)
        return hr;
    hr = vid11_pull(h, w, ov->res, 0u, &dstg, &dm);
    if (hr != S_OK) {
        (void)agx_d11_unmap(&w->d11, &sstg, 0);
        agx_d11_res_destroy(&w->d11, &sstg);
        return hr;
    }
    {
        const uint8_t *s0 = (const uint8_t *)sm.data, *suv = NULL;

        if (b.src.format == AGX_VID_DXGI_NV12)
            suv = s0 + (size_t)sm.row_pitch * b.src.height;
        const int cv = b.dst.format == AGX_VID_DXGI_NV12 ?
            agx_vid_convert_nv12(&b, s0, sm.row_pitch, suv, sm.row_pitch, (uint8_t *)dm.data, dm.row_pitch, (uint8_t *)dm.data + (size_t)dm.row_pitch * b.dst.height, dm.row_pitch, &why) :
            agx_vid_convert(&b, s0, sm.row_pitch, suv, sm.row_pitch, (uint8_t *)dm.data, dm.row_pitch, &why);

        if (cv != 0) {
            agx_log("VideoProcessorBlt: conversion refused: %s", why ? why : "?");
            hr = E_INVALIDARG;
        } else {
            int32_t rc = agx_d11_update(&w->d11, ov->res, 0, NULL, dm.data, dm.row_pitch, 0, 0);

            hr = rc == 0 ? S_OK : E_FAIL;
        }
    }
    (void)agx_d11_unmap(&w->d11, &dstg, 0);
    (void)agx_d11_unmap(&w->d11, &sstg, 0);
    agx_d11_res_destroy(&w->d11, &dstg);
    agx_d11_res_destroy(&w->d11, &sstg);
    if (logged++ < 8)
        agx_log("VideoProcessorBlt: %ux%u fmt %u (cs %u) -> %ux%u fmt %u (cs %u): %s", b.src.width, b.src.height, b.src.format, b.src_cs, b.dst.width, b.dst.height, b.dst.format, b.dst_cs, hr == S_OK ? "done" : "failed");
    return hr;
}

/* NATIVE-PERF S0 (agxumd_ledger.h): the CPU VideoProcessorBlt as calls / us (the pull of both surfaces, the conversion and the upload) / destination texels; a refusal is counted apart */
static HRESULT APIENTRY vid11_Blt(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR hp, D3D11_1DDI_HVIDEOPROCESSOROUTPUTVIEW hov, UINT frame, UINT nstreams, CONST D3D11_1DDI_VIDEO_PROCESSOR_STREAM *s)
{
    const uint64_t t0 = AGX_UL_T0();
    const HRESULT hr = vid11_Blt_impl(h, hp, hov, frame, nstreams, s);

    if (t0 != 0) {
        const vid11_view *ov = (const vid11_view *)hov.pDrvPrivate;

        if (hr != S_OK)
            agx_ul_add(AGX_ULE_VPREFUSED, 0, 0);
        else if (nstreams >= 1 && s && s[0].Enable)
            AGX_UL_END(AGX_ULE_VPBLT, t0, ov && ov->magic == VID11_MAGIC_VIEW && ov->res ? (uint64_t)ov->res->width * ov->res->height : 0);
    }
    return hr;
}

/* ---------------- the table ---------------- */
static void agx_vid11_fill_table(D3DWDDM2_4DDI_VIDEODEVICEFUNCS *t)
{
    vid11_fn *slots = (vid11_fn *)t;
    size_t i;

    for (i = 0; i < sizeof *t / sizeof(vid11_fn); i++)
        slots[i] = (vid11_fn)vid11_stub;
    t->pfnGetVideoDecoderProfileCount = vid11_GetVideoDecoderProfileCount;
    t->pfnGetVideoDecoderProfile = vid11_GetVideoDecoderProfile;
    t->pfnCheckVideoDecoderFormat = vid11_CheckVideoDecoderFormat;
    t->pfnGetVideoDecoderConfigCount = vid11_GetVideoDecoderConfigCount;
    t->pfnGetVideoDecoderConfig = vid11_GetVideoDecoderConfig;
    t->pfnGetVideoDecoderBufferTypeCount = vid11_GetVideoDecoderBufferTypeCount;
    t->pfnGetVideoDecoderBufferInfo = vid11_GetVideoDecoderBufferInfo;
    t->pfnCalcPrivateVideoDecoderSize = vid11_CalcPrivateVideoDecoderSize;
    t->pfnCreateVideoDecoder = vid11_CreateVideoDecoder;
    t->pfnDestroyVideoDecoder = vid11_DestroyVideoDecoder;
    t->pfnVideoDecoderBeginFrame = vid11_DecoderBeginFrame;
    t->pfnVideoDecoderEndFrame = vid11_DecoderEndFrame;
    t->pfnVideoDecoderSubmitBuffers = vid11_SubmitDecoderBuffers;
    t->pfnVideoDecoderSubmitBuffers2 = vid11_SubmitDecoderBuffers2;
    t->pfnCalcPrivateVideoDecoderOutputViewSize = vid11_CalcPrivateDecoderOutputViewSize;
    t->pfnCreateVideoDecoderOutputView = vid11_CreateDecoderOutputView;
    t->pfnDestroyVideoDecoderOutputView = vid11_DestroyDecoderOutputView;
    t->pfnGetContentProtectionCaps = vid11_GetContentProtectionCaps;
    t->pfnQueryVideoCapabilities = vid11_QueryVideoCapabilities;
    t->pfnCalcPrivateVideoProcessorEnumSize = vid11_CalcPrivateVideoProcessorEnumSize;
    t->pfnCreateVideoProcessorEnum = vid11_CreateVideoProcessorEnum;
    t->pfnDestroyVideoProcessorEnum = vid11_DestroyVideoProcessorEnum;
    t->pfnCheckVideoProcessorFormat = vid11_CheckVideoProcessorFormat;
    t->pfnGetVideoProcessorCaps = vid11_GetVideoProcessorCaps;
    t->pfnGetVideoProcessorRateConversionCaps = vid11_GetVideoProcessorRateConversionCaps;
    t->pfnGetVideoProcessorCustomRate = vid11_GetVideoProcessorCustomRate;
    t->pfnGetVideoProcessorFilterRange = vid11_GetVideoProcessorFilterRange;
    t->pfnCheckVideoProcessorFormatConversion = vid11_CheckVideoProcessorFormatConversion;
    t->pfnCalcPrivateVideoProcessorSize = vid11_CalcPrivateVideoProcessorSize;
    t->pfnCreateVideoProcessor = vid11_CreateVideoProcessor;
    t->pfnDestroyVideoProcessor = vid11_DestroyVideoProcessor;
    t->pfnVideoProcessorSetOutputTargetRect = vid11_SetOutputTargetRect;
    t->pfnVideoProcessorSetOutputBackgroundColor = vid11_SetOutputBackgroundColor;
    t->pfnVideoProcessorSetOutputColorSpace = vid11_SetOutputColorSpace;
    t->pfnVideoProcessorSetOutputAlphaFillMode = vid11_SetOutputAlphaFillMode;
    t->pfnVideoProcessorSetStreamColorSpace = vid11_SetStreamColorSpace;
    t->pfnVideoProcessorSetStreamSourceRect = vid11_SetStreamSourceRect;
    t->pfnVideoProcessorSetStreamDestRect = vid11_SetStreamDestRect;
    t->pfnVideoProcessorSetOutputColorSpace1 = vid11_SetOutputColorSpace1;
    t->pfnVideoProcessorSetStreamColorSpace1 = vid11_SetStreamColorSpace1;
    t->pfnVideoProcessorGetBehaviorHints = vid11_GetBehaviorHints;
    t->pfnVideoProcessorBlt = vid11_Blt;
    t->pfnCalcPrivateVideoProcessorInputViewSize = vid11_CalcPrivateInputViewSize;
    t->pfnCreateVideoProcessorInputView = vid11_CreateInputView;
    t->pfnDestroyVideoProcessorInputView = vid11_DestroyInputView;
    t->pfnCalcPrivateVideoProcessorOutputViewSize = vid11_CalcPrivateOutputViewSize;
    t->pfnCreateVideoProcessorOutputView = vid11_CreateOutputView;
    t->pfnDestroyVideoProcessorOutputView = vid11_DestroyOutputView;
    t->pfnVideoProcessorInputViewReadAfterWriteHazard = vid11_InputViewReadAfterWriteHazard;
}

/* RetrieveSubObject body (agxumd_ddi_d3d11.c calls it): 1 = handled (*hr set), 0 = not ours */
static int agx_vid11_retrieve(UINT32 id, SIZE_T psize, void *params, HRESULT *hr)
{
    static unsigned logged;

    if (logged++ < 16)
        agx_log("d3d11.RetrieveSubObject id %u params %u (VIDEO11 on)", (unsigned)id, (unsigned)psize);
    if (id != D3DWDDM2_4DDI_VIDEO_FUNCTIONS || psize < sizeof(D3DWDDM2_4DDI_VIDEO_INPUT) || !params)
        return 0;
    {
        D3DWDDM2_4DDI_VIDEO_INPUT *in = (D3DWDDM2_4DDI_VIDEO_INPUT *)params;

        if (!in->pWDDM2_4VideoDeviceFuncs) {
            *hr = E_INVALIDARG;
            return 1;
        }
        agx_vid11_fill_table(in->pWDDM2_4VideoDeviceFuncs);
    }
    *hr = S_OK;
    return 1;
}
