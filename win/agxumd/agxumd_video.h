// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_video.h - the video side of the D3D12 DDI (VIDEO.md step 2), portable part: no decoder, one video processor that copies / converts / scales one stream on the CPU.
 *
 * Why the CPU: the processor exists so D3D11On12 can build ID3D11VideoDevice (TranslationLayer VideoDevice::Initialize needs VIDEO_DECODE and VIDEO_PROCESS queues and the
 * caps; VideoProcess needs a driver processor with at least one stream).  Chromium with software decode does not use VideoProcessorBlt unless it promotes video to an overlay,
 * and we claim no overlay, so the speed of this path does not matter yet.  It runs when the video-process queue executes, after the device's GPU work in flight is complete
 * (agx_front_video_blit), so the frame the 3D queue rendered or uploaded before is there.
 *
 *   input   B8G8R8A8 / R8G8B8A8 / B8G8R8X8 (linear, or a compressed render target: decoded), NV12 (linear planes: Y rows of `pitch`, then the CbCr rows at `uv_offset`)
 *   output  B8G8R8A8 / R8G8B8A8 / B8G8R8X8 (linear, or a compressed render target: decoded, changed, encoded with raw records, the record type of the pre-fill)
 *   colour  RGB full / studio (G22 P709) in and out; YCbCr BT.601 / BT.709, studio or full range (G22) in.  No gamma, no HDR, no P2020.
 *   scale   nearest texel (pixel centres), any source / destination rectangle; the target rectangle outside the destination rectangle gets the background colour.
 *   not     deinterlacing, filters, rotation / flip, stereo, alpha blending, luma key, several streams (MaxInputStreams 1: the TranslationLayer blits the others with its 3D helper).
 */
#ifndef AGXUMD_VIDEO_H
#define AGXUMD_VIDEO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_VID_DXGI_NV12 103u
#define AGX_VID_MAX_DIM   16384u

/* DXGI_COLOR_SPACE_TYPE values the processor knows (dxgicommon.h) */
#define AGX_VID_CS_RGB_FULL_G22_P709        0u
#define AGX_VID_CS_RGB_STUDIO_G22_P709      2u
#define AGX_VID_CS_YCBCR_FULL_G22_P709_X601 5u
#define AGX_VID_CS_YCBCR_STUDIO_G22_P601    6u
#define AGX_VID_CS_YCBCR_FULL_G22_P601      7u
#define AGX_VID_CS_YCBCR_STUDIO_G22_P709    8u
#define AGX_VID_CS_YCBCR_FULL_G22_P709      9u

/* the versions the extended feature VIDEO reports: one (D3D12DDI_FEATURE_VERSION_VIDEO_0043_0 = 12): device funcs 0043, process list 0043 (ProcessFrames1 with FieldType),
 * decode list 0041_1, video queues 0020.  0043 is the newest version whose UMD minimum (D3D12DDI_SUPPORTED_0040) our core DDI 0052 meets without the encode tables of 0053+. */
#define AGX_VID_FEATURE_VERSION 12u

/* 1 when the format is a processor input / output format */
int agx_vid_input_format(uint32_t dxgi);
int agx_vid_output_format(uint32_t dxgi);
/* 1 when the colour space goes with the format (YCbCr spaces for NV12, the two RGB spaces for the RGB formats) */
int agx_vid_colorspace_ok(uint32_t dxgi, uint32_t cs);
/* PROCESS_SUPPORT: 1 when this input / output pair (formats, colour spaces, input size) is supported; the output size range is then 1..16384 both ways */
int agx_vid_process_supported(uint32_t in_fmt, uint32_t in_cs, uint32_t in_w, uint32_t in_h, uint32_t out_fmt, uint32_t out_cs);

typedef struct agx_vid_rect { int32_t left, top, right, bottom; } agx_vid_rect;

typedef struct agx_vid_surf {
    uint32_t format;            /* DXGI */
    uint32_t width, height;
    uint32_t pitch;             /* bytes per row of the linear plane(s); unused for a compressed surface */
    uint32_t layout;            /* AGX_LAYOUT_LINEAR / AGX_LAYOUT_COMPRESSED (agxumd_cmd.h) */
    uint64_t va;                /* GPU VA of the resource's storage */
    uint64_t uv_offset;         /* NV12: the CbCr plane, bytes from va */
    uint32_t resource_id;
} agx_vid_surf;

typedef struct agx_video_blit {
    agx_vid_surf src, dst;
    agx_vid_rect src_rect, dst_rect, target_rect;   /* target_rect: the part of the output the operation owns (all zero = the whole output) */
    uint32_t src_cs, dst_cs;
    float background[4];        /* the background colour (RGBA in the output's RGB space, 0..1) */
    uint32_t alpha_opaque;      /* 1: the output alpha is 255 (ALPHA_FILL_MODE_OPAQUE); 0: the background alpha outside the destination rectangle */
} agx_video_blit;

/* Checks a recorded blit: formats, colour spaces, rectangles inside the surfaces.  0, or -1 with *why. */
int agx_vid_blit_check(const agx_video_blit *b, const char **why);

/* The conversion itself, on memory: src0 = the source rows (RGB: width*4-byte texels at src_pitch; NV12: the Y plane), src_uv = the NV12 CbCr plane (NULL otherwise),
 * dst = the whole output image as rows of dst_pitch bytes of the output format (read-modify-write: pixels outside the target rectangle are kept).  0, or -1 with *why. */
int agx_vid_convert(const agx_video_blit *b, const uint8_t *src0, uint32_t src_pitch, const uint8_t *src_uv, uint32_t uv_pitch, uint8_t *dst, uint32_t dst_pitch, const char **why);

/* VIDEO11 C3: NV12 as the output of the D3D11 processor (Y rows of y_pitch, CbCr rows of uvp); 0, or -1 with *why */
int agx_vid_output_format_nv12(uint32_t dxgi);
int agx_vid_convert_nv12(const agx_video_blit *b, const uint8_t *src0, uint32_t src_pitch, const uint8_t *src_uv, uint32_t uv_pitch,
                         uint8_t *dst_y, uint32_t y_pitch, uint8_t *dst_uv, uint32_t uvp, const char **why);

/* VIDEO11FIX: the decoder answers of the D3D11 video table, header-free so the host tests can run them.  The Windows runtime refuses (E_INVALIDARG / S_OK with no config) a
 * GetVideoDecoderConfigCount for a profile the driver does not list, which made Wine's test_h264_decoder FAIL 1 once the video device existed (the test expects the
 * config query to succeed and only then lets CreateVideoDecoder answer E_INVALIDARG = "not supported" -> skip).  So the H.264 VLD no-FGT profile on NV12 is LISTED with
 * one config (the DXVA values the test asks for), and CreateVideoDecoder keeps answering E_INVALIDARG (AVD is a later scope).  GUIDs are the 16 bytes of the Windows layout. */
typedef struct agx_vid_dec_config {
    uint8_t bitstream_enc[16], mbcontrol_enc[16], residdiff_enc[16];   /* DXVA_NoEncrypt */
    uint32_t bitstream_raw, mbcontrol_raster, residdiff_host, spatial_resid8, resid8_subtraction, spatial_host_clip, spatial_resid_interleaved, intra_resid_unsigned;
    uint32_t residdiff_accel, host_inverse_scan, specific_idct, grouped_coefs;
    uint16_t min_rt_buffers, decoder_specific;
} agx_vid_dec_cfg;
uint32_t agx_vid_dec_profile_count(void);                                           /* 1: H264_VLD_NoFGT */
int agx_vid_dec_profile(uint32_t index, uint8_t guid[16]);                          /* 0, or -1 out of range */
int agx_vid_dec_format_ok(const uint8_t guid[16], uint32_t dxgi);                   /* the profile with NV12 */
uint32_t agx_vid_dec_config_count(const uint8_t guid[16], uint32_t dxgi);           /* 1 for the listed profile + NV12, else 0 */
int agx_vid_dec_config(const uint8_t guid[16], uint32_t dxgi, uint32_t index, agx_vid_dec_cfg *c);   /* 0, or -1 */
/* AVDDDI (AGX_GG_AVDDEC, a node-1 context): the same with HEVC Main {5b11d51b-2f4c-4452-bcc3-09f2a1160cc0} listed after H.264 (config: short slices, ConfigBitstreamRaw 1).  hevc = 0 is exactly the four above */
uint32_t agx_vid_dec_profile_count_h(int hevc);
int agx_vid_dec_profile_h(uint32_t index, uint8_t guid[16], int hevc);
int agx_vid_dec_format_ok_h(const uint8_t guid[16], uint32_t dxgi, int hevc);
uint32_t agx_vid_dec_config_count_h(const uint8_t guid[16], uint32_t dxgi, int hevc);
int agx_vid_dec_config_h(const uint8_t guid[16], uint32_t dxgi, uint32_t index, agx_vid_dec_cfg *c, int hevc);
int agx_vid_dec_is_hevc(const uint8_t guid[16]);   /* 1 = the HEVC Main profile GUID */

/* VIDGPU (AGX_GG_VIDGPU): the constants of the GPU video pass (tools/videoblit/videoblit.hlsl, agxumd_d11dxgi.c agx_d11_video_blt) for an NV12 -> RGB blit: b0 = g[12] (uv map, destination rectangle, uv clamp),
 * b1 = c[16] (background, y offset / scale, chroma scale, alpha opaque, matrix, output scale / bias, 2 spare), as float values.  `target` = the rectangle the pass draws (the target rectangle, or the whole output).
 * 0, or -1 with *why (not an NV12 -> RGB case the pass serves; the CPU path then runs).  The pass reproduces agx_vid_convert's mapping with a bilinear filter instead of the nearest texel. */
typedef struct agx_vid_gpu_consts { float g[12]; float c[16]; } agx_vid_gpu_consts;
int agx_vid_gpu_params(const agx_video_blit *b, agx_vid_gpu_consts *k, agx_vid_rect *target, const char **why);

/* one YCbCr sample (8 bit) -> R, G, B (8 bit, full range) in the given YCbCr colour space (exported for the tests) */
void agx_vid_ycbcr_to_rgb(uint32_t cs, int y, int cb, int cr, uint8_t rgb[3]);

/* the bytes an NV12 texture needs at a row pitch (Y rows + half as many CbCr rows); the CbCr plane starts at pitch * height */
uint64_t agx_vid_nv12_bytes(uint32_t pitch, uint32_t height);
uint64_t agx_vid_nv12_uv_offset(uint32_t pitch, uint32_t height);   /* bytes from the Y plane to the CbCr plane: pitch * align32(height) */

#ifdef __cplusplus
}
#endif
#endif /* AGXUMD_VIDEO_H */
