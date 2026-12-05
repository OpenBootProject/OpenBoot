// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_ddi_video.c - the D3D12 video DDI (VIDEO.md step 2): extended feature VIDEO version 0043_0, no decode profile, one CPU video processor (agxumd_video.h), VIDEO_DECODE / VIDEO_PROCESS
 * queues as contexts on the 3D node.  With this, D3D11On12's TranslationLayer VideoDevice::Initialize finds ID3D12VideoDevice and its two video queues, so ID3D11VideoDevice exists and a
 * D3D11CreateDevice with D3D11_CREATE_DEVICE_VIDEO_SUPPORT does not fail; Chromium enumerates zero decoder profiles and decodes in software.
 * Included in agxumd_win_unity.c after agxumd_ddi_list.c (it uses that file's list_res).  Structures: WDK 10.0.28000 d3d12umddi.h, sections "Version: D3D12DDI_FEATURE_VERSION_VIDEO_00xx". */
#include <stdlib.h>
#include <string.h>
#include "agxumd_ddi.h"
#include "agxumd_ddi_gen.h"
#include "agxumd_video.h"
#include "agxumd_vdec.h"
#include "agxumd_avd_job.h"
#include <dxva.h>

#define AGX_MAGIC_VPROC AGX_MAGIC('V', 'P', 'R', '1')
#define AGX_MAGIC_VDEC  AGX_MAGIC('V', 'D', 'C', '1')
#define AGX_MAGIC_VHEAP AGX_MAGIC('V', 'H', 'P', '1')

/* AVD-WDDM.md B2: the portable DXVA copies (agxumd_dxva.h) are the SDK's structures byte for byte */
AGX_STATIC_ASSERT(sizeof(DXVA_PicParams_H264) == sizeof(agx_dxva_pp_h264) && sizeof(DXVA_Qmatrix_H264) == sizeof(agx_dxva_qm_h264) &&
                  sizeof(DXVA_Slice_H264_Short) == sizeof(agx_dxva_slice_h264_short), dxva_h264_sizes);
AGX_STATIC_ASSERT(offsetof(DXVA_PicParams_H264, FrameNumList) == offsetof(agx_dxva_pp_h264, FrameNumList) &&
                  offsetof(DXVA_PicParams_H264, UsedForReferenceFlags) == offsetof(agx_dxva_pp_h264, UsedForReferenceFlags) &&
                  offsetof(DXVA_PicParams_H264, CurrFieldOrderCnt) == offsetof(agx_dxva_pp_h264, CurrFieldOrderCnt) &&
                  offsetof(DXVA_PicParams_H264, redundant_pic_cnt_present_flag) == offsetof(agx_dxva_pp_h264, redundant_pic_cnt_present_flag), dxva_h264_offsets);

/* D3D12_VIDEO_DECODE_PROFILE_H264 = DXVA2_ModeH264_VLD_NoFGT = D3D11_DECODER_PROFILE_H264_VLD_NOFGT (d3d12video.h): one GUID for D3D12 and, through D3D11On12, for D3D11 callers */
static const GUID g_agx_guid_h264 = {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
/* D3D12DDI_VIDEO_DECODE_BITSTREAM_ENCRYPTION_NONE (d3d12umddi.h DEFINE_GUID; written out: no INITGUID in this unity TU) */
static const GUID g_agx_guid_noencrypt = {0x1b81bed0, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};

typedef struct agx_vdecoder { uint32_t magic; agx_device *dev; } agx_vdecoder;
typedef struct agx_vdheap {
    uint32_t magic;
    agx_device *dev;
    agx_kmt_alloc alloc;           /* [session buffers][slot 0..n] (agx_vdec_layout) */
    int has_alloc;
    agx_vdec_heap h;
} agx_vdheap;

/* one recorded DecodeFrame (the DXVA buffers copied: their pointers are only valid for the call) */
typedef struct agx_vdec_rec {
    agx_vdheap *heap;
    agx_dxva_pp_h264 pp;
    agx_dxva_qm_h264 qm;
    int has_qm;
    agx_dxva_slice_h264_short *sl;
    uint32_t nsl;
    agx_resource *bs;
    uint64_t bs_off, bs_size;
    uint32_t nref;
    uint32_t ref_id[AGX_VDEC_MAX_SLOTS], ref_sub[AGX_VDEC_MAX_SLOTS];
    agx_resource *out;
    uint32_t out_sub;
} agx_vdec_rec;

AGX_STATIC_ASSERT(D3D12DDI_FEATURE_VERSION_VIDEO_0043_0 == AGX_VID_FEATURE_VERSION, video_feature_version);
AGX_STATIC_ASSERT(DXGI_FORMAT_NV12 == AGX_VID_DXGI_NV12 && DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709 == AGX_VID_CS_YCBCR_STUDIO_G22_P709 &&
                  DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709 == AGX_VID_CS_RGB_STUDIO_G22_P709 && DXGI_COLOR_SPACE_YCBCR_FULL_G22_NONE_P709_X601 == AGX_VID_CS_YCBCR_FULL_G22_P709_X601, video_dxgi_values);

/* the runtime's table handles of FillDDITable(COMMAND_LIST_VIDEO_DECODE / _PROCESS): CreateCommandList hands them back for a video list */
static D3D12DDI_HRTTABLE g_vdec_rt, g_vproc_rt;
static int g_vdec_rt_valid, g_vproc_rt_valid;
static volatile LONG g_video_enabled_feature;    /* the version EnableExtendedFeature(VIDEO) chose, 0 = none yet */

typedef struct agx_vproc {
    uint32_t magic;
    agx_device *dev;
    DXGI_FORMAT in_fmt, out_fmt;
    DXGI_COLOR_SPACE_TYPE in_cs, out_cs;
    D3D12DDI_VIDEO_PROCESS_ALPHA_FILL_MODE_0020 alpha_mode;
    FLOAT bg[4];
} agx_vproc;

int agx_video_enabled(void)
{
    static volatile LONG v = -1;

    if (v < 0)
        InterlockedExchange(&v, agx_kmt_knob("AGXUMD_VIDEO", "Video", 1) != 0 ? 1 : 0);
    return v == 1;
}

int agx_video_decode_enabled(void)
{
    static volatile LONG v = -1;

    /* default 0: the node-1 job path of the KMD (AVD-WDDM.md B1 part 2: dart-avd0 mirror, kernel fp copy) does not exist yet, and the B1 KMD completes every
     * decode job unrun; a reported profile would make Chromium pick a decoder that returns nothing */
    if (v < 0)
        InterlockedExchange(&v, agx_video_enabled() && agx_kmt_knob("AGXUMD_VIDEODECODE", "VideoDecode", 0) != 0 ? 1 : 0);
    return v == 1;
}

/* AVD.md "B2 fix": d3d12core (CacheVideoDecodeFormatCaps) asks with BitstreamEncryption = D3D12DDI_VIDEO_DECODE_BITSTREAM_ENCRYPTION_NONE, not GUID_NULL; the 129 UMD
 * answered FORMAT_COUNT 0 to that, the runtime threw and QueryInterface(ID3D12VideoDevice) gave E_NOINTERFACE.  The portable predicate takes both. */
AGX_STATIC_ASSERT(D3D12DDI_VIDEO_CODED_INTERLACE_TYPE_0020_NONE == 0 && sizeof(GUID) == 16, video_config_layout);
static int is_h264_config(const D3D12DDI_VIDEO_DECODE_CONFIGURATION_0020 *c)
{
    return agx_video_decode_enabled() && agx_vdec_config_is_h264((const uint8_t *)&c->DecodeProfile, (const uint8_t *)&c->BitstreamEncryption, (uint32_t)c->InterlaceType);
}

static int decode_size_ok(UINT w, UINT h)
{
    return w >= AGX_VDEC_MIN_DIM && h >= AGX_VDEC_MIN_DIM && w <= AGX_VDEC_MAX_W && h <= AGX_VDEC_MAX_H && !((w | h) & 1);
}

int agx_video_queue_flags(D3D12DDI_COMMAND_QUEUE_FLAGS f)
{
    if (!agx_video_enabled())
        return 0;
    if ((UINT)f == (UINT)D3D12DDI_COMMAND_QUEUE_FLAG_0022_VIDEO_DECODE)
        return 1;
    if ((UINT)f == (UINT)D3D12DDI_COMMAND_QUEUE_FLAG_0022_VIDEO_PROCESS)
        return 2;
    return 0;
}

static void vlog_once(volatile LONG *seen, UINT bit, const char *fmt, UINT a, UINT b)
{
    const LONG m = 1L << (bit & 31);

    if (!(InterlockedOr(seen, m) & m))
        agx_log(fmt, a, b);
}

/* ---------------- extended feature ---------------- */

HRESULT APIENTRY agx_extfeat_pfnEnableExtendedFeature(D3D12DDI_HDEVICE h, D3D12DDI_FEATURE_0020 f, UINT32 version)
{
    (void)h;
    if (f != D3D12DDI_FEATURE_0020_VIDEO || version != AGX_VID_FEATURE_VERSION || !agx_video_enabled()) {
        agx_log("EnableExtendedFeature: feature %d version %u refused (this driver offers VIDEO version %u only)", (int)f, (unsigned)version, AGX_VID_FEATURE_VERSION);
        return E_INVALIDARG;
    }
    if (memcmp(&g_agx_guid_h264, agx_vdec_guid_h264, 16) != 0 || memcmp(&g_agx_guid_noencrypt, agx_vdec_guid_noencrypt, 16) != 0)
        agx_log("EnableExtendedFeature: the portable H.264 / no-encryption GUID bytes differ from the SDK's: no decode configuration will match");
    InterlockedExchange(&g_video_enabled_feature, (LONG)version);
    agx_log("EnableExtendedFeature: VIDEO version %u (0043_0): video tables, %s, one CPU video processor", (unsigned)version, agx_video_decode_enabled() ? "H.264 decode on node 1 (VideoDecode 1)" : "no decode profile (VideoDecode 0: d3d12core then refuses ID3D12VideoDevice)");
    return S_OK;
}

/* ---------------- caps ---------------- */

#define VCAP(T) do { if (a->DataSize != sizeof(T)) { agx_log("video GetCaps type %u: data size %u, expected %u", (UINT)a->Type, a->DataSize, (UINT)sizeof(T)); return E_INVALIDARG; } } while (0)

/* AVD.md "B2 fix 2": the 131 run could not tell whether d3d12core asked again before refusing CreateVideoDecoderHeap (vlog_once hid repeats). The decode
 * caps are now traced per call (first 24 of them), with the answer; every E_INVALIDARG of the video DDIs says why. */
static volatile LONG g_vcap_trace;
static int vtrace(void) { return InterlockedIncrement(&g_vcap_trace) <= 24; }
static HRESULT vrefuse(const char *what, UINT a, UINT b)
{
    agx_log("video DDI refused (E_INVALIDARG): %s (%u, %u)", what, a, b);
    return E_INVALIDARG;
}

static HRESULT APIENTRY agx_video_pfnGetCaps(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_VIDEO_GETCAPS_0020 *a)
{
    static volatile LONG seen[2];

    (void)h;
    if (!a || !a->pData)
        return E_INVALIDARG;
    vlog_once(&seen[0], (UINT)a->Type, "video GetCaps: type %u datasize %u", (UINT)a->Type, a->DataSize);
    switch (a->Type) {
    case D3D12DDICAPS_TYPE_VIDEO_0032_DECODE_PROFILE_COUNT: {
        D3D12DDI_VIDEO_DECODE_PROFILE_COUNT_DATA_0032 *c = (D3D12DDI_VIDEO_DECODE_PROFILE_COUNT_DATA_0032 *)a->pData;

        VCAP(*c);
        c->ProfileCount = agx_video_decode_enabled() ? 1 : 0;   /* B2: H.264 on AVD; 0 (VideoDecode off): Chromium decodes in software (VIDEO.md 1.2) */
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_PROFILES: {
        D3D12DDI_VIDEO_DECODE_PROFILES_DATA_0020 *c = (D3D12DDI_VIDEO_DECODE_PROFILES_DATA_0020 *)a->pData;

        VCAP(*c);
        if (c->ProfileCount != (agx_video_decode_enabled() ? 1u : 0u) || (c->ProfileCount && !c->pProfiles))
            return vrefuse("GetCaps DECODE_PROFILES: count differs from DECODE_PROFILE_COUNT", c->ProfileCount, c->pProfiles != NULL);
        if (c->ProfileCount)
            c->pProfiles[0] = g_agx_guid_h264;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0032_DECODE_FORMAT_COUNT: {
        D3D12DDI_VIDEO_DECODE_FORMAT_COUNT_DATA_0032 *c = (D3D12DDI_VIDEO_DECODE_FORMAT_COUNT_DATA_0032 *)a->pData;

        VCAP(*c);
        c->FormatCount = is_h264_config(&c->Configuration) ? 1 : 0;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_FORMATS: {
        D3D12DDI_VIDEO_DECODE_FORMATS_DATA_0020 *c = (D3D12DDI_VIDEO_DECODE_FORMATS_DATA_0020 *)a->pData;
        const UINT n = is_h264_config(&c->Configuration) ? 1 : 0;

        VCAP(*c);
        if (c->FormatCount != n || (n && !c->pOutputFormats))
            return vrefuse("GetCaps DECODE_FORMATS: count differs from DECODE_FORMAT_COUNT", c->FormatCount, n);
        if (n)
            c->pOutputFormats[0] = DXGI_FORMAT_NV12;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_SUPPORT: {
        D3D12DDI_VIDEO_DECODE_SUPPORT_DATA_0020 *c = (D3D12DDI_VIDEO_DECODE_SUPPORT_DATA_0020 *)a->pData;
        int ok;

        VCAP(*c);
        /* B2 (AVD-WDDM.md 2.2): H.264 progressive, NV12, 16..4096 x 16..2304, tier 2 (the decoder heap is the reference pool, design D5), no reference-only allocations */
        ok = is_h264_config(&c->Configuration) && c->DecodeFormat == DXGI_FORMAT_NV12 && decode_size_ok(c->Width, c->Height);
        c->SupportFlags = ok ? D3D12DDI_VIDEO_DECODE_SUPPORT_FLAG_0020_SUPPORTED : D3D12DDI_VIDEO_DECODE_SUPPORT_FLAG_0020_NONE;
        c->ConfigurationFlags = D3D12DDI_VIDEO_DECODE_CONFIGURATION_FLAG_0020_NONE;
        c->DecodeTier = ok ? D3D12DDI_VIDEO_DECODE_TIER_0020_2 : D3D12DDI_VIDEO_DECODE_TIER_0020_NOT_SUPPORTED;
        if (vtrace())
            agx_log("video GetCaps DECODE_SUPPORT: node %u h264 %d interlace %u %ux%u format %u rate %u/%u bitrate %u -> flags 0x%x tier %u", c->NodeIndex,
                    is_h264_config(&c->Configuration), (UINT)c->Configuration.InterlaceType, c->Width, c->Height, (UINT)c->DecodeFormat, c->FrameRate.Numerator,
                    c->FrameRate.Denominator, c->BitRate, (UINT)c->SupportFlags, (UINT)c->DecodeTier);
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_CONVERSION_SUPPORT: {
        D3D12DDI_VIDEO_DECODE_CONVERSION_SUPPORT_DATA_0032 *c = (D3D12DDI_VIDEO_DECODE_CONVERSION_SUPPORT_DATA_0032 *)a->pData;

        VCAP(*c);
        c->SupportFlags = D3D12DDI_VIDEO_DECODE_CONVERSION_SUPPORT_FLAG_0020_NONE;
        memset(&c->ScaleSupport, 0, sizeof c->ScaleSupport);
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0032_DECODE_BITSTREAM_ENCRYPTION_SCHEME_COUNT: {
        D3D12DDI_VIDEO_DECODE_BITSTREAM_ENCRYPTION_SCHEME_COUNT_DATA_0032 *c = (D3D12DDI_VIDEO_DECODE_BITSTREAM_ENCRYPTION_SCHEME_COUNT_DATA_0032 *)a->pData;

        VCAP(*c);
        c->BitstreamEncryptionSchemeCount = 0;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_BITSTREAM_ENCRYPTION_SCHEMES: {
        D3D12DDI_VIDEO_DECODE_BITSTREAM_ENCRYPTION_SCHEMES_DATA_0020 *c = (D3D12DDI_VIDEO_DECODE_BITSTREAM_ENCRYPTION_SCHEMES_DATA_0020 *)a->pData;

        VCAP(*c);
        return c->EncryptionSchemeCount == 0 ? S_OK : vrefuse("GetCaps DECODE_BITSTREAM_ENCRYPTION_SCHEMES: count is not 0", c->EncryptionSchemeCount, 0);
    }
    case D3D12DDICAPS_TYPE_VIDEO_0032_DECODER_HEAP_SIZE: {
        /* B2: the heap is one allocation of agx_vdec_layout (session buffers + MaxDecodePictureBufferCount + 1 companion slots), in pool L0 */
        agx_vdec_layout l;
        const char *why = NULL;
        D3D12DDI_VIDEO_DECODE_CONFIGURATION_0020 cfg;
        UINT w, hh, n;
        DXGI_FORMAT fmt;
        UINT64 *l0, *l1;

        if (a->DataSize == sizeof(D3D12DDI_VIDEO_DECODER_HEAP_SIZE_DATA_0072)) {
            D3D12DDI_VIDEO_DECODER_HEAP_SIZE_DATA_0072 *c = (D3D12DDI_VIDEO_DECODER_HEAP_SIZE_DATA_0072 *)a->pData;

            cfg = c->Configuration; w = c->DecodeWidth; hh = c->DecodeHeight; fmt = c->Format; n = c->MaxDecodePictureBufferCount; l0 = &c->MemoryPoolL0Size; l1 = &c->MemoryPoolL1Size;
            if (c->Protected)
                return vrefuse("GetCaps DECODER_HEAP_SIZE: protected heap", 1, 0);
        } else if (a->DataSize == sizeof(D3D12DDI_VIDEO_DECODER_HEAP_SIZE_DATA_0033)) {
            D3D12DDI_VIDEO_DECODER_HEAP_SIZE_DATA_0033 *c = (D3D12DDI_VIDEO_DECODER_HEAP_SIZE_DATA_0033 *)a->pData;

            cfg = c->VideoDecoderHeapDesc.Configuration; w = c->VideoDecoderHeapDesc.DecodeWidth; hh = c->VideoDecoderHeapDesc.DecodeHeight; fmt = c->VideoDecoderHeapDesc.Format;
            n = c->VideoDecoderHeapDesc.MaxDecodePictureBufferCount; l0 = &c->MemoryPoolL0Size; l1 = &c->MemoryPoolL1Size;
        } else {
            agx_log("video GetCaps DECODER_HEAP_SIZE: data size %u (neither the 0033 nor the 0072 layout)", a->DataSize);
            return E_INVALIDARG;
        }
        if (!is_h264_config(&cfg) || fmt != DXGI_FORMAT_NV12 || !decode_size_ok(w, hh) || agx_vdec_layout_of(w, hh, n, &l, &why) != 0) {
            agx_log("video GetCaps DECODER_HEAP_SIZE refused: h264 %d format %u %ux%u dpb %u: %s", is_h264_config(&cfg), (UINT)fmt, w, hh, n, why ? why : "config / format / size");
            return E_INVALIDARG;
        }
        *l0 = l.total;
        *l1 = 0;
        if (vtrace())
            agx_log("video GetCaps DECODER_HEAP_SIZE: %ux%u dpb %u -> L0 %llu bytes", w, hh, n, (unsigned long long)l.total);
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_PROCESS_MAX_INPUT_STREAMS: {
        D3D12DDI_VIDEO_PROCESS_MAX_INPUT_STREAMS_DATA_0020 *c = (D3D12DDI_VIDEO_PROCESS_MAX_INPUT_STREAMS_DATA_0020 *)a->pData;

        VCAP(*c);
        c->MaxInputStreams = 1;           /* the TranslationLayer blits further streams with its 3D BlitHelper (VideoProcess.cpp EmulateVPBlit) */
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_PROCESS_REFERENCE_INFO: {
        D3D12DDI_VIDEO_PROCESS_REFERENCE_INFO_DATA_0020 *c = (D3D12DDI_VIDEO_PROCESS_REFERENCE_INFO_DATA_0020 *)a->pData;

        VCAP(*c);
        c->PastFrames = 0;
        c->FutureFrames = 0;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_PROCESS_SUPPORT: {
        D3D12DDI_VIDEO_PROCESS_SUPPORT_DATA_0032 *c = (D3D12DDI_VIDEO_PROCESS_SUPPORT_DATA_0032 *)a->pData;
        int ok;

        VCAP(*c);
        ok = agx_vid_process_supported((uint32_t)c->InputSample.Format.Format, (uint32_t)c->InputSample.Format.ColorSpace, c->InputSample.Width, c->InputSample.Height,
                                       (uint32_t)c->OutputFormat.Format, (uint32_t)c->OutputFormat.ColorSpace) &&
             c->InputFieldType == D3D12DDI_VIDEO_FIELD_TYPE_0020_NONE && c->InputStereoFormat == D3D12DDI_VIDEO_FRAME_STEREO_FORMAT_0020_MONO &&
             c->OutputStereoFormat == D3D12DDI_VIDEO_FRAME_STEREO_FORMAT_0020_MONO;
        c->SupportFlags = ok ? D3D12DDI_VIDEO_PROCESS_SUPPORT_FLAG_0022_SUPPORTED : D3D12DDI_VIDEO_PROCESS_SUPPORT_FLAG_0022_NONE;
        memset(&c->ScaleSupport, 0, sizeof c->ScaleSupport);
        if (ok) {
            c->ScaleSupport.OutputSizeRange.MinWidth = 1;
            c->ScaleSupport.OutputSizeRange.MinHeight = 1;
            c->ScaleSupport.OutputSizeRange.MaxWidth = AGX_VID_MAX_DIM;
            c->ScaleSupport.OutputSizeRange.MaxHeight = AGX_VID_MAX_DIM;
        }
        c->FeatureSupport = D3D12DDI_VIDEO_PROCESS_FEATURE_SUPPORT_FLAG_0022_NONE;
        c->DeinterlaceSupport = D3D12DDI_VIDEO_PROCESS_DEINTERLACE_FLAG_0020_NONE;
        c->AutoProcessingSupport = D3D12DDI_VIDEO_PROCESS_AUTO_PROCESSING_FLAG_0022_NONE;
        c->FilterSupport = D3D12DDI_VIDEO_PROCESS_FILTER_FLAG_0020_NONE;
        memset(c->FilterRangeSupport, 0, sizeof c->FilterRangeSupport);
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0032_PROCESSOR_SIZE:
        if (a->DataSize == sizeof(D3D12DDI_VIDEO_PROCESSOR_SIZE_DATA_0043)) {
            D3D12DDI_VIDEO_PROCESSOR_SIZE_DATA_0043 *c = (D3D12DDI_VIDEO_PROCESSOR_SIZE_DATA_0043 *)a->pData;

            c->MemoryPoolL0Size = 0;      /* the CPU processor keeps no GPU memory */
            c->MemoryPoolL1Size = 0;
            return S_OK;
        }
        agx_log("video GetCaps PROCESSOR_SIZE: data size %u, expected %u", a->DataSize, (UINT)sizeof(D3D12DDI_VIDEO_PROCESSOR_SIZE_DATA_0043));
        return E_INVALIDARG;
    default:
        vlog_once(&seen[1], (UINT)a->Type, "video GetCaps: type %u not implemented (E_NOTIMPL, datasize %u)", (UINT)a->Type, a->DataSize);
        return E_NOTIMPL;
    }
}

/* ---------------- device objects ---------------- */

static SIZE_T APIENTRY agx_video_pfnCalcPrivateVideoDecoderSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_VIDEO_DECODER_0032 *a)
{
    (void)h; (void)a;
    return sizeof(agx_vdecoder);
}

static HRESULT APIENTRY agx_video_pfnCreateVideoDecoder(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_VIDEO_DECODER_0032 *a, D3D12DDI_HVIDEODECODER_0020 o)
{
    agx_device *d = agx_device_from_handle(h);
    agx_vdecoder *v = (agx_vdecoder *)o.pDrvPrivate;

    if (!d || !a || !v)
        return vrefuse("CreateVideoDecoder: device / args / object missing", d != NULL, v != NULL);
    if (!is_h264_config(&a->Configuration)) {
        agx_log("CreateVideoDecoder refused: only H.264 progressive without encryption exists (VideoDecode %d)", agx_video_decode_enabled());
        return E_INVALIDARG;
    }
    memset(v, 0, sizeof *v);
    v->magic = AGX_MAGIC_VDEC;
    v->dev = d;
    agx_log("CreateVideoDecoder: H.264 on AVD (node 1)");
    return S_OK;
}

static VOID APIENTRY agx_video_pfnDestroyVideoDecoder(D3D12DDI_HDEVICE h, D3D12DDI_HVIDEODECODER_0020 o)
{
    agx_vdecoder *v = (agx_vdecoder *)o.pDrvPrivate;

    (void)h;
    if (v && v->magic == AGX_MAGIC_VDEC)
        v->magic = 0;
}

static SIZE_T APIENTRY agx_video_pfnCalcPrivateVideoDecoderHeapSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_VIDEO_DECODER_HEAP_0033 *a)
{
    (void)h;
    agx_log("CalcPrivateVideoDecoderHeapSize: %ux%u dpb %u (d3d12core passed its heap validation)", a ? a->DecodeWidth : 0, a ? a->DecodeHeight : 0,
            a ? a->MaxDecodePictureBufferCount : 0);
    return sizeof(agx_vdheap);
}

static HRESULT APIENTRY agx_video_pfnCreateVideoDecoderHeap(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_VIDEO_DECODER_HEAP_0033 *a, D3D12DDI_HVIDEODECODERHEAP_0032 o)
{
    agx_device *d = agx_device_from_handle(h);
    agx_vdheap *v = (agx_vdheap *)o.pDrvPrivate;
    const char *why = NULL;
    void *cpu = NULL;

    agx_log("CreateVideoDecoderHeap: entered (%ux%u format %u dpb %u)", a ? a->DecodeWidth : 0, a ? a->DecodeHeight : 0, a ? (UINT)a->Format : 0,
            a ? a->MaxDecodePictureBufferCount : 0);
    if (!d || !a || !v)
        return vrefuse("CreateVideoDecoderHeap: device / args / object missing", d != NULL, v != NULL);
    memset(v, 0, sizeof *v);
    if (!is_h264_config(&a->Configuration) || a->Format != DXGI_FORMAT_NV12 || !decode_size_ok(a->DecodeWidth, a->DecodeHeight)) {
        agx_log("CreateVideoDecoderHeap refused: H.264 / NV12 / 16..4096 x 16..2304 only (%ux%u format %u)", a->DecodeWidth, a->DecodeHeight, (UINT)a->Format);
        return E_INVALIDARG;
    }
    if (agx_vdec_layout_of(a->DecodeWidth, a->DecodeHeight, a->MaxDecodePictureBufferCount, &v->h.l, &why) != 0) {
        agx_log("CreateVideoDecoderHeap refused: %s", why);
        return E_INVALIDARG;
    }
    /* the hardware expects zeroed work / MV / header buffers (the plugin's vm_allocate); written once here */
    if (agx_kmt_alloc_buffer(d->kmt, v->h.l.total, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &v->alloc) != AGX_KMT_OK) {
        agx_log("CreateVideoDecoderHeap: %llu bytes could not be allocated", (unsigned long long)v->h.l.total);
        return E_OUTOFMEMORY;
    }
    v->has_alloc = 1;
    if (agx_kmt_lock(d->kmt, &v->alloc, &cpu) == AGX_KMT_OK) {
        memset(cpu, 0, (size_t)v->h.l.total);
        (void)agx_kmt_unlock(d->kmt, &v->alloc);
    }
    v->h.va = v->alloc.gpu_va;
    v->magic = AGX_MAGIC_VHEAP;
    v->dev = d;
    agx_log("CreateVideoDecoderHeap: %ux%u, %u slots of %llu bytes, %llu bytes at va 0x%llx", a->DecodeWidth, a->DecodeHeight, v->h.l.nslots, (unsigned long long)v->h.l.slot_bytes,
            (unsigned long long)v->h.l.total, (unsigned long long)v->h.va);
    return S_OK;
}

static VOID APIENTRY agx_video_pfnDestroyVideoDecoderHeap(D3D12DDI_HDEVICE h, D3D12DDI_HVIDEODECODERHEAP_0032 o)
{
    agx_device *d = agx_device_from_handle(h);
    agx_vdheap *v = (agx_vdheap *)o.pDrvPrivate;

    if (!v || v->magic != AGX_MAGIC_VHEAP)
        return;
    if (d && v->has_alloc)
        (void)agx_kmt_free(d->kmt, &v->alloc);   /* OPEN(B2): freed at once, not after the last job that used it: the runtime destroys a heap only after its fences */
    v->has_alloc = 0;
    v->magic = 0;
}

static SIZE_T APIENTRY agx_video_pfnCalcPrivateVideoProcessorSize(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0043 *a)
{
    (void)h; (void)a;
    return sizeof(agx_vproc);
}

static HRESULT APIENTRY agx_video_pfnCreateVideoProcessor(D3D12DDI_HDEVICE h, CONST D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0043 *a, D3D12DDI_HVIDEOPROCESSOR_0020 o)
{
    agx_device *d = agx_device_from_handle(h);
    agx_vproc *p = (agx_vproc *)o.pDrvPrivate;
    const D3D12DDI_VIDEO_PROCESSOR_INPUT_STREAM_DESC_0043 *in;
    const char *why = NULL;

    if (!d || !a || !p)
        return E_INVALIDARG;
    in = a->pInputStreams;
    if (a->NumInputStreams != 1 || !in)
        why = "one input stream only (MaxInputStreams 1)";
    else if (!agx_vid_input_format((uint32_t)in->Format) || !agx_vid_colorspace_ok((uint32_t)in->Format, (uint32_t)in->ColorSpace))
        why = "input format / colour space outside the processor's set";
    else if (!agx_vid_output_format((uint32_t)a->OutputStream.Format) || !agx_vid_colorspace_ok((uint32_t)a->OutputStream.Format, (uint32_t)a->OutputStream.ColorSpace))
        why = "output format / colour space outside the processor's set";
    else if (in->EnableOrientation || in->FilterFlags != D3D12DDI_VIDEO_PROCESS_FILTER_FLAG_0020_NONE || in->StereoFormat != D3D12DDI_VIDEO_FRAME_STEREO_FORMAT_0020_MONO ||
             in->DeinterlaceMode != D3D12DDI_VIDEO_PROCESS_DEINTERLACE_FLAG_0020_NONE || in->EnableAlphaBlending || in->LumaKey.Enable || in->NumPastFrames || in->NumFutureFrames ||
             in->EnableAutoProcessing || a->OutputStream.EnableStereo)
        why = "a feature the processor does not report (orientation, filters, stereo, deinterlacing, alpha blending, luma key, reference frames, auto processing)";
    else if (a->OutputStream.AlphaFillMode != D3D12DDI_VIDEO_PROCESS_ALPHA_FILL_MODE_0020_OPAQUE && a->OutputStream.AlphaFillMode != D3D12DDI_VIDEO_PROCESS_ALPHA_FILL_MODE_0020_BACKGROUND)
        why = "alpha fill mode other than opaque / background";
    if (why) {
        agx_log("CreateVideoProcessor refused: %s (streams %u, in format %u cs %u, out format %u cs %u)", why, a->NumInputStreams, in ? (UINT)in->Format : 0u, in ? (UINT)in->ColorSpace : 0u,
                (UINT)a->OutputStream.Format, (UINT)a->OutputStream.ColorSpace);
        return E_INVALIDARG;
    }
    memset(p, 0, sizeof *p);
    p->magic = AGX_MAGIC_VPROC;
    p->dev = d;
    p->in_fmt = in->Format; p->in_cs = in->ColorSpace;
    p->out_fmt = a->OutputStream.Format; p->out_cs = a->OutputStream.ColorSpace;
    p->alpha_mode = a->OutputStream.AlphaFillMode;
    memcpy(p->bg, a->OutputStream.BackgroundColor, sizeof p->bg);
    agx_log("CreateVideoProcessor: CPU processor, %u (cs %u) -> %u (cs %u), alpha fill %u", (UINT)p->in_fmt, (UINT)p->in_cs, (UINT)p->out_fmt, (UINT)p->out_cs, (UINT)p->alpha_mode);
    return S_OK;
}

static VOID APIENTRY agx_video_pfnDestroyVideoProcessor(D3D12DDI_HDEVICE h, D3D12DDI_HVIDEOPROCESSOR_0020 o)
{
    agx_vproc *p = (agx_vproc *)o.pDrvPrivate;

    (void)h;
    if (p && p->magic == AGX_MAGIC_VPROC)
        p->magic = 0;
}

static const D3D12DDI_DEVICE_FUNCS_VIDEO_0043 g_agx_video_device_ddi = {
    agx_video_pfnGetCaps,
    agx_video_pfnCalcPrivateVideoDecoderSize,
    agx_video_pfnCreateVideoDecoder,
    agx_video_pfnDestroyVideoDecoder,
    agx_video_pfnCalcPrivateVideoDecoderHeapSize,
    agx_video_pfnCreateVideoDecoderHeap,
    agx_video_pfnDestroyVideoDecoderHeap,
    agx_video_pfnCalcPrivateVideoProcessorSize,
    agx_video_pfnCreateVideoProcessor,
    agx_video_pfnDestroyVideoProcessor,
};

/* ---------------- command lists ---------------- */

HRESULT agx_video_create_list(agx_device *d, CONST D3D12DDIARG_CREATE_COMMAND_LIST_0040 *a, agx_cmdlist *l, D3D12DDI_HRTCOMMANDLIST rt)
{
    const int kind = agx_video_queue_flags(a->QueueFlags);
    const D3D12DDI_HRTTABLE *t = kind == 1 ? (g_vdec_rt_valid ? &g_vdec_rt : NULL) : (g_vproc_rt_valid ? &g_vproc_rt : NULL);

    if (!t || !d->um->pfnSetCommandListDDITableCb) {
        agx_log("CreateCommandList: video %s list but the runtime filled no table for it", kind == 1 ? "decode" : "process");
        return E_FAIL;
    }
    memset(l, 0, sizeof *l);
    l->dev = d;
    l->rt = rt;
    l->type = a->Type;
    l->video = kind;
    agx_flist_init(&l->fl, d->front, agx_list_error_cb, l);      /* barriers / queries of a video list are recorded like a 3D list's (executed by agx_front_execute, no pass) */
    d->um->pfnSetCommandListDDITableCb(rt, *t);
    l->magic = AGX_MAGIC_LIST;
    return S_OK;
}

static VOID APIENTRY agx_vlist_pfnResetCommandList(D3D12DDI_HCOMMANDLIST h, CONST D3D12DDIARG_RESETCOMMANDLIST_0040 *a)
{
    agx_cmdlist *l = agx_list_from_handle(h);

    if (!l)
        return;
    agx_list3d_pfnResetCommandList(h, a);
    l->nvops = 0;
    agx_video_list_free(l);
}

void agx_video_list_free(agx_cmdlist *l)
{
    uint32_t i;

    for (i = 0; i < l->nvrecs; i++)
        free(l->vrecs[i].sl);
    free(l->vrecs);
    l->vrecs = NULL;
    l->nvrecs = l->capvrecs = 0;
}

static VOID APIENTRY agx_vlist_pfnDiscardResource(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HRESOURCE r, CONST D3D12DDIARG_DISCARD_RESOURCE_0003 *a)
{
    (void)h; (void)r; (void)a;                 /* a hint: the content may be dropped; keeping it is valid */
}

static VOID APIENTRY agx_vlist_pfnSetProtectedResourceSession(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HPROTECTEDRESOURCESESSION_0030 s)
{
    if (s.pDrvPrivate)
        agx_stub_cmdlist(h, "video list SetProtectedResourceSession (no protected sessions)");
}

static VOID APIENTRY agx_vlist_pfnWriteBufferImmediate(D3D12DDI_HCOMMANDLIST h, UINT n, CONST D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032 *p, CONST D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_0032 *m)
{
    (void)n; (void)p; (void)m;
    agx_stub_cmdlist(h, "video list WriteBufferImmediate");
}

static VOID APIENTRY agx_vlist_pfnResourceBarrier(D3D12DDI_HCOMMANDLIST h, UINT n, CONST D3D12DDIARG_RESOURCE_BARRIER_0022 *b)
{
    (void)h; (void)n; (void)b;                 /* the CPU processor runs at ExecuteCommandLists after the device's GPU work is complete: no state to change */
}

/* AVD-WDDM.md B2 (design 2.3): DecodeFrame only records (the DXVA buffers copied); the parse, the fp and the node-1 job are made at ExecuteCommandLists, when the
 * bitstream is final and the heap state follows the submission order */
static VOID APIENTRY agx_vlist_pfnDecodeFrame(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HVIDEODECODER_0020 dec, CONST D3D12DDI_VIDEO_DECODE_OUTPUT_STREAM_ARGUMENTS_0041_1 *o,
                                               CONST D3D12DDI_VIDEO_DECODE_INPUT_STREAM_ARGUMENTS_0032 *i)
{
    agx_cmdlist *l = agx_list_from_handle(h);
    agx_vdecoder *v = (agx_vdecoder *)dec.pDrvPrivate;
    agx_vdec_rec r;
    const char *why = NULL;
    UINT k;

    if (!l)
        return;
    memset(&r, 0, sizeof r);
    if (!v || v->magic != AGX_MAGIC_VDEC || !o || !i)
        why = "no decoder of ours";
    else if (!(r.heap = (agx_vdheap *)i->hDrvVideoDecoderHeap.pDrvPrivate) || r.heap->magic != AGX_MAGIC_VHEAP)
        why = "no decoder heap of ours";
    else if (o->ConversionArguments.Enable)
        why = "decode conversion (not reported)";
    else if (i->DecryptionParameters.hDrvCryptoSessionPolicy.pDrvPrivate)
        why = "an encrypted bitstream";
    else if (!(r.out = list_res(o->hDrvOutputTexture2D)) || r.out->type != D3D12DDI_RT_TEXTURE2D || r.out->format != DXGI_FORMAT_NV12)
        why = "the output is not an NV12 texture of ours";
    else if (o->OutputSubresource != 0)
        why = "an output subresource other than 0 (texture arrays: B3)";
    else if (!(r.bs = list_res(i->CompressedBitstream.hDrvBuffer)) || r.bs->type != D3D12DDI_RT_BUFFER || !r.bs->heap ||
             i->CompressedBitstream.Offset + i->CompressedBitstream.Size > r.bs->size_bytes)
        why = "the bitstream is not a buffer of ours, or the range is outside it";
    else if (i->ReferenceFrames.NumTexture2Ds > AGX_VDEC_MAX_SLOTS)
        why = "more than 33 reference textures";
    for (k = 0; !why && k < i->NumFrameArguments && k < D3D12DDI_VIDEO_DECODE_MAX_ARGUMENTS_0020; k++) {
        const D3D12DDI_VIDEO_DECODE_FRAME_ARGUMENT_0020 *fa = &i->FrameArguments[k];

        if (fa->Type == D3D12DDI_VIDEO_DECODE_PARAMETER_TYPE_0020_PICTURE_PARAMETERS) {
            if (fa->Size < sizeof r.pp || !fa->pData) why = "picture parameters smaller than DXVA_PicParams_H264";
            else memcpy(&r.pp, fa->pData, sizeof r.pp);
        } else if (fa->Type == D3D12DDI_VIDEO_DECODE_PARAMETER_TYPE_0020_INVERSE_QUANTIZATION_MATRIX) {
            if (fa->Size < sizeof r.qm || !fa->pData) why = "quantization matrix smaller than DXVA_Qmatrix_H264";
            else { memcpy(&r.qm, fa->pData, sizeof r.qm); r.has_qm = 1; }
        } else if (fa->Type == D3D12DDI_VIDEO_DECODE_PARAMETER_TYPE_0020_SLICE_CONTROL) {
            r.nsl = fa->Size / (UINT)sizeof(agx_dxva_slice_h264_short);
            if (!fa->pData || r.nsl == 0 || fa->Size % sizeof(agx_dxva_slice_h264_short)) why = "slice control is not a DXVA_Slice_H264_Short array (the long format is not reported)";
            else if (!(r.sl = (agx_dxva_slice_h264_short *)malloc(fa->Size))) why = "out of memory";
            else memcpy(r.sl, fa->pData, fa->Size);
        }
    }
    if (!why && (!r.sl || r.pp.wFrameWidthInMbsMinus1 == 0))
        why = "no picture parameters or no slice control";
    for (k = 0; !why && k < i->ReferenceFrames.NumTexture2Ds; k++) {
        agx_resource *rr = i->ReferenceFrames.hDrvTexture2Ds ? list_res(i->ReferenceFrames.hDrvTexture2Ds[k]) : NULL;

        r.ref_id[k] = rr ? rr->id : 0;       /* a NULL entry: never matched by a slot */
        r.ref_sub[k] = i->ReferenceFrames.pSubresources ? i->ReferenceFrames.pSubresources[k] : 0;
    }
    r.nref = i ? i->ReferenceFrames.NumTexture2Ds : 0;
    r.out_sub = o ? o->OutputSubresource : 0;
    if (!why) {
        r.bs_off = r.bs->offset + i->CompressedBitstream.Offset;
        r.bs_size = i->CompressedBitstream.Size;
        if (l->nvrecs == l->capvrecs) {
            const uint32_t cap = l->capvrecs ? l->capvrecs * 2 : 4;
            agx_vdec_rec *nv = (agx_vdec_rec *)realloc(l->vrecs, cap * sizeof *nv);

            if (!nv)
                why = "out of memory";
            else { l->vrecs = nv; l->capvrecs = cap; }
        }
    }
    if (why) {
        agx_log("DecodeFrame refused: %s", why);
        free(r.sl);
        agx_set_list_error(l, E_INVALIDARG);
        return;
    }
    l->vrecs[l->nvrecs++] = r;
}

/* one recorded DecodeFrame -> one node-1 job (agx_vdec_h264_frame + agx_vdec_h264_job). 0, or -1 with the reason logged */
static int vdec_run(agx_queue *q, const agx_vdec_rec *r)
{
    agx_device *d = q->dev;
    agx_heap *bh = r->bs->heap;
    agx_vdec_frame_in in;
    const char *why = NULL;
    void *cpu = NULL;
    int locked = 0, rc = -1;
    uint32_t len = 0;

    if (!q->avd || !q->vjob || !q->vframe) {
        agx_log("video decode: the queue has no node-1 context (VideoDecode off, or the KMD reports no AVD node): DecodeFrame dropped");
        return -1;
    }
    if (bh->mapped && bh->alloc.cpu) {
        cpu = bh->alloc.cpu;
    } else if (agx_kmt_lock(d->kmt, &bh->alloc, &cpu) == AGX_KMT_OK) {
        locked = 1;
    } else {
        agx_log("video decode: the bitstream heap could not be mapped");
        return -1;
    }
    memset(&in, 0, sizeof in);
    in.pp = &r->pp;
    in.qm = r->has_qm ? &r->qm : NULL;
    in.sl = r->sl;
    in.nsl = r->nsl;
    in.bs = (const uint8_t *)cpu + r->bs_off;
    in.bs_len = r->bs_size;
    in.bs_va = bh->alloc.gpu_va + r->bs_off;
    in.nref_tex = r->nref;
    in.ref_res_id = r->ref_id;
    in.ref_subres = r->ref_sub;
    in.out_res_id = r->out->id;
    in.out_subres = r->out_sub;
    in.out_va = r->out->gpu_va;
    in.out_pitch = r->out->pitch_bytes;
    in.out_chroma_off = agx_vdec_nv12_uv_offset(r->out->pitch_bytes, r->out->height);
    in.out_len = agx_vdec_nv12_bytes(r->out->pitch_bytes, r->out->height);
    in.out_width = (uint32_t)r->out->width;
    in.out_height = r->out->height;
    if (agx_vdec_h264_frame(&r->heap->h, &in, q->vframe, &why) != 0) {
        agx_log("video decode: frame %u refused: %s", r->heap->h.frames + r->heap->h.refused, why);
    } else if (agx_vdec_h264_job(q->vframe, &in, r->heap->h.frames == 1 ? 1u : 0u, 0, q->vjobs + 1, q->vjob, AGXUMD_AVD_JOB_PRIV_MAX, &len, &why) != 0) {
        agx_log("video decode: job refused: %s", why);
    } else {
        agx_kmt_submit_args sa;

        memset(&sa, 0, sizeof sa);
        sa.dma_va = q->vdma.gpu_va;
        sa.dma_length = 0x100;
        sa.priv = q->vjob;
        sa.priv_size = len;
        if (agx_kmt_submit_raw(d->kmt, q->ctx, &sa) == AGX_KMT_OK) {
            rc = 0;
            q->vjobs++;
            if (q->vjobs <= 3 || q->vjobs % 300 == 0)
                agx_log("video decode: job %llu: %u slices, %u refs, slot %u, %u bytes, out va 0x%llx pitch %u", (unsigned long long)q->vjobs, q->vframe->fp.nslices,
                        q->vframe->pic.nref, q->vframe->pic.cur_slot, len, (unsigned long long)in.out_va, in.out_pitch);
        }
    }
    if (locked)
        (void)agx_kmt_unlock(d->kmt, &bh->alloc);
    if (rc != 0)
        q->vrefused++;
    return rc;
}

HRESULT agx_video_queue_open(agx_device *d, agx_queue *q)
{
    if (agx_video_decode_enabled()) {
        if (agx_kmt_ctx_create_node(d->kmt, q->rt.handle, 1, AGX_UMD_USC_EXEC_BASE, &q->ctx) == AGX_KMT_OK) {
            q->vjob = (uint8_t *)malloc(AGXUMD_AVD_JOB_PRIV_MAX);
            q->vframe = (agx_vdec_frame *)malloc(sizeof *q->vframe);
            if (q->vjob && q->vframe && agx_kmt_alloc_buffer(d->kmt, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &q->vdma) == AGX_KMT_OK) {
                q->avd = 1;
                agx_log("CreateCommandQueue: video decode queue on node 1 (AVD), dummy DMA buffer at va 0x%llx", (unsigned long long)q->vdma.gpu_va);
                return S_OK;
            }
            agx_log("CreateCommandQueue: node-1 queue buffers could not be made: node 0, decode off for this queue");
            free(q->vjob); free(q->vframe);
            q->vjob = NULL; q->vframe = NULL;
            agx_kmt_ctx_destroy(d->kmt, q->ctx);
            q->ctx = NULL;
        } else {
            agx_log("CreateCommandQueue: no node-1 context (the KMD reports no AVD node, or AvdNode 0): node 0, DecodeFrame will be dropped");
        }
    }
    return agx_kmt_ctx_create(d->kmt, q->rt.handle, AGX_UMD_USC_EXEC_BASE, &q->ctx) == AGX_KMT_OK ? S_OK : E_FAIL;
}

void agx_video_queue_close(agx_device *d, agx_queue *q)
{
    if (q->avd && q->vdma.handle)
        (void)agx_kmt_free(d->kmt, &q->vdma);
    free(q->vjob);
    free(q->vframe);
    q->vjob = NULL;
    q->vframe = NULL;
    if (q->avd || q->vjobs)
        agx_log("video decode queue: %llu jobs submitted, %llu refused", (unsigned long long)q->vjobs, (unsigned long long)q->vrefused);
    q->avd = 0;
}

static int vsurf(const agx_resource *r, agx_vid_surf *s)
{
    memset(s, 0, sizeof *s);
    if (!r || r->type != D3D12DDI_RT_TEXTURE2D)
        return -1;
    s->format = (uint32_t)r->format;
    s->width = (uint32_t)r->width;
    s->height = r->height;
    s->pitch = r->pitch_bytes;
    s->layout = r->layout;
    s->va = r->gpu_va;
    s->resource_id = r->id;
    if (r->format == DXGI_FORMAT_NV12)
        s->uv_offset = agx_vid_nv12_uv_offset(r->pitch_bytes, r->height);
    return 0;
}

static VOID APIENTRY agx_vlist_pfnProcessFrame(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HVIDEOPROCESSOR_0020 hp, CONST D3D12DDIARG_VIDEO_PROCESS_OUTPUT_STREAM_ARGUMENTS_0032 *o,
                                                CONST D3D12DDIARG_VIDEO_PROCESS_INPUT_STREAM_ARGUMENTS_0043 *in, UINT n)
{
    agx_cmdlist *l = agx_list_from_handle(h);
    agx_vproc *p = (agx_vproc *)hp.pDrvPrivate;
    agx_video_blit b;
    const char *why = NULL;

    if (!l)
        return;
    if (!p || p->magic != AGX_MAGIC_VPROC || !o || !in || n != 1) {
        agx_log("ProcessFrames refused: no processor of ours or %u input streams (one only)", n);
        agx_set_list_error(l, E_INVALIDARG);
        return;
    }
    memset(&b, 0, sizeof b);
    if (vsurf(list_res(in->InputStream[0].hDrvInputTexture), &b.src) != 0 || vsurf(list_res(o->OutputStream[0].hDrvTexture2D), &b.dst) != 0)
        why = "the input or the output is not a 2D texture of ours";
    else if (in->InputStream[0].Subresource != 0 || o->OutputStream[0].Subresource != 0 || o->OutputStream[1].hDrvTexture2D.pDrvPrivate || in->InputStream[1].hDrvInputTexture.pDrvPrivate)
        why = "a subresource other than 0, or a second (stereo) view";
    else if (in->Transform.Orientation != D3D12DDI_VIDEO_PROCESS_ORIENTATION_0020_DEFAULT || in->AlphaBlending.Enable || in->FieldType != D3D12DDI_VIDEO_FIELD_TYPE_0020_NONE)
        why = "orientation, alpha blending or an interlaced field (not reported by the caps)";
    if (!why) {
        b.src_rect.left = in->Transform.SourceRectangle.left; b.src_rect.top = in->Transform.SourceRectangle.top;
        b.src_rect.right = in->Transform.SourceRectangle.right; b.src_rect.bottom = in->Transform.SourceRectangle.bottom;
        b.dst_rect.left = in->Transform.DestinationRectangle.left; b.dst_rect.top = in->Transform.DestinationRectangle.top;
        b.dst_rect.right = in->Transform.DestinationRectangle.right; b.dst_rect.bottom = in->Transform.DestinationRectangle.bottom;
        b.target_rect.left = o->TargetRectangle.left; b.target_rect.top = o->TargetRectangle.top; b.target_rect.right = o->TargetRectangle.right; b.target_rect.bottom = o->TargetRectangle.bottom;
        b.src_cs = (uint32_t)p->in_cs;
        b.dst_cs = (uint32_t)p->out_cs;
        memcpy(b.background, p->bg, sizeof b.background);
        b.alpha_opaque = p->alpha_mode == D3D12DDI_VIDEO_PROCESS_ALPHA_FILL_MODE_0020_OPAQUE;
        if (agx_vid_blit_check(&b, &why) == 0)
            why = NULL;
    }
    if (why) {
        agx_log("ProcessFrames refused: %s (in %ux%u format %u, out %ux%u format %u)", why, b.src.width, b.src.height, b.src.format, b.dst.width, b.dst.height, b.dst.format);
        agx_set_list_error(l, E_INVALIDARG);
        return;
    }
    if (l->nvops == l->capvops) {
        const uint32_t cap = l->capvops ? l->capvops * 2 : 4;
        agx_video_blit *v = (agx_video_blit *)realloc(l->vops, cap * sizeof *v);

        if (!v) {
            agx_set_list_error(l, E_OUTOFMEMORY);
            return;
        }
        l->vops = v;
        l->capvops = cap;
    }
    l->vops[l->nvops++] = b;
}

static const D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_DECODE_0041_1 g_agx_vdec_list_ddi = {
    agx_list3d_pfnCloseCommandList,
    agx_vlist_pfnResetCommandList,
    agx_vlist_pfnDiscardResource,
    agx_list3d_pfnSetMarker,
    agx_list3d_pfnSetPredication,
    agx_list3d_pfnBeginQuery,
    agx_list3d_pfnEndQuery,
    agx_list3d_pfnResolveQueryData,
    agx_vlist_pfnResourceBarrier,
    agx_vlist_pfnDecodeFrame,
    agx_vlist_pfnSetProtectedResourceSession,
    agx_vlist_pfnWriteBufferImmediate,
};

static const D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_PROCESS_0043 g_agx_vproc_list_ddi = {
    agx_list3d_pfnCloseCommandList,
    agx_vlist_pfnResetCommandList,
    agx_vlist_pfnDiscardResource,
    agx_list3d_pfnSetMarker,
    agx_list3d_pfnSetPredication,
    agx_list3d_pfnBeginQuery,
    agx_list3d_pfnEndQuery,
    agx_list3d_pfnResolveQueryData,
    agx_vlist_pfnResourceBarrier,
    agx_vlist_pfnProcessFrame,
    agx_vlist_pfnSetProtectedResourceSession,
    agx_vlist_pfnWriteBufferImmediate,
};

/* ---------------- video queues ---------------- */

static VOID APIENTRY agx_vqueue_pfnExecuteCommandLists(D3D12DDI_HCOMMANDQUEUE hq, UINT Count, CONST D3D12DDI_HCOMMANDLIST *pLists)
{
    agx_queue *q = (agx_queue *)hq.pDrvPrivate;
    UINT i, k;

    if (!q || q->magic != AGX_MAGIC_QUEUE || !pLists)
        return;
    for (i = 0; i < Count; i++) {
        agx_cmdlist *l = agx_list_from_handle(pLists[i]);
        agx_flist *fl;
        uint64_t fence = 0;

        if (!l || !l->video)
            continue;
        for (k = 0; k < l->nvrecs; k++)            /* AVD-WDDM.md B2: the DecodeFrames, as node-1 jobs in list order; a refused frame is logged and dropped, not a */
            (void)vdec_run(q, &l->vrecs[k]);      /* device removal (design D6; the decode statistics query that would report it is not built yet) */
        for (k = 0; k < l->nvops; k++) {           /* ProcessFrames on the CPU, in list order (agx_front_video_blit waits for the device's submission in flight first) */
            char why[300];

            if (agx_front_video_blit(q->dev->front, &l->vops[k], why, sizeof why) != 0) {
                agx_log("video ExecuteCommandLists: ProcessFrames %u of list %u failed: %s", k, i, why);
                agx_set_device_error(q->dev, E_FAIL);
            }
        }
        fl = &l->fl;
        (void)agx_front_execute(q->dev->front, q->ctx, &fl, 1, &fence);   /* the list's queries (no pass: nothing is submitted) */
    }
    agx_log_flush();
}

static VOID APIENTRY agx_vqueue_pfnUpdateTileMappings(D3D12DDI_HCOMMANDQUEUE q, D3D12DDI_HRESOURCE r, UINT n, const D3D12DDI_TILED_RESOURCE_COORDINATE *c, const D3D12DDI_TILE_REGION_SIZE *s,
                                                       D3D12DDI_HHEAP hp, UINT nr, const D3D12DDI_TILE_RANGE_FLAGS *f, const UINT *o, const UINT *t, D3D12DDI_TILE_MAPPING_FLAGS fl)
{
    (void)q; (void)r; (void)n; (void)c; (void)s; (void)hp; (void)nr; (void)f; (void)o; (void)t; (void)fl;
    agx_stub_log("video queue UpdateTileMappings (no tiled resources: TiledResourcesTier NOT_SUPPORTED)");
}

static VOID APIENTRY agx_vqueue_pfnCopyTileMappings(D3D12DDI_HCOMMANDQUEUE q, D3D12DDI_HRESOURCE d, const D3D12DDI_TILED_RESOURCE_COORDINATE *dc, D3D12DDI_HRESOURCE s,
                                                     const D3D12DDI_TILED_RESOURCE_COORDINATE *sc, const D3D12DDI_TILE_REGION_SIZE *rs, D3D12DDI_TILE_MAPPING_FLAGS f)
{
    (void)q; (void)d; (void)dc; (void)s; (void)sc; (void)rs; (void)f;
    agx_stub_log("video queue CopyTileMappings (no tiled resources)");
}

static const D3D12DDI_COMMAND_QUEUE_FUNCS_VIDEO_0020 g_agx_vqueue_ddi = {
    agx_vqueue_pfnExecuteCommandLists,
    agx_vqueue_pfnUpdateTileMappings,
    agx_vqueue_pfnCopyTileMappings,
    agx_queue_pfnSignalFence,
    agx_queue_pfnWaitForFence,
};

/* ---------------- tables ---------------- */

static HRESULT vfill(D3D12DDI_TABLE_TYPE t, VOID *dst, SIZE_T size, const void *src, SIZE_T ours)
{
    if (size < ours) {
        agx_log("FillDdiTable: video table %d: the runtime has room for %u bytes, the 0043_0 table is %u", (int)t, (UINT)size, (UINT)ours);
        return E_INVALIDARG;
    }
    if (size > ours)
        agx_log("FillDdiTable: video table %d: the runtime asks %u bytes, the 0043_0 table is %u (the rest is zero: a newer version was not offered)", (int)t, (UINT)size, (UINT)ours);
    memset(dst, 0, size);
    memcpy(dst, src, ours);
    return S_OK;
}

HRESULT agx_video_fill_table(D3D12DDI_TABLE_TYPE t, VOID *pTable, SIZE_T tableSize, D3D12DDI_HRTTABLE hTable)
{
    if (!agx_video_enabled())
        return S_FALSE;
    switch (t) {
    case D3D12DDI_TABLE_TYPE_0020_DEVICE_VIDEO:
        return vfill(t, pTable, tableSize, &g_agx_video_device_ddi, sizeof g_agx_video_device_ddi);
    case D3D12DDI_TABLE_TYPE_0022_COMMAND_QUEUE_VIDEO_DECODE:
    case D3D12DDI_TABLE_TYPE_0022_COMMAND_QUEUE_VIDEO_PROCESS:
        return vfill(t, pTable, tableSize, &g_agx_vqueue_ddi, sizeof g_agx_vqueue_ddi);
    case D3D12DDI_TABLE_TYPE_0022_COMMAND_LIST_VIDEO_DECODE:
        g_vdec_rt = hTable;
        g_vdec_rt_valid = 1;
        return vfill(t, pTable, tableSize, &g_agx_vdec_list_ddi, sizeof g_agx_vdec_list_ddi);
    case D3D12DDI_TABLE_TYPE_0022_COMMAND_LIST_VIDEO_PROCESS:
        g_vproc_rt = hTable;
        g_vproc_rt_valid = 1;
        return vfill(t, pTable, tableSize, &g_agx_vproc_list_ddi, sizeof g_agx_vproc_list_ddi);
    default:
        return S_FALSE;
    }
}
