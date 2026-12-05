// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_vdec11.h - the portable half of the D3D11 video decoder (AVDDDI, AGX_GG_AVDDEC): one decoder object per ID3D11VideoDecoder, H.264 (agxumd_vdec.c / agxumd_avd_h264.c) and HEVC Main
 * (agxumd_avd_hevc.c) over the node-1 (AVD) context of the KMD (agx_avd_abi.h).  No Windows headers: the DDI glue (agxumd_ddi_video11.c) turns DecoderBeginFrame / SubmitDecoderBuffers / DecoderEndFrame into
 * agx_vd11_begin / agx_vd11_buffer / agx_vd11_end; tests/agxumd_host/test_vdec11.c drives the same calls on the fake kmt and compares the job bytes with the direct translator calls (which are byte-exact
 * against h264_fp.py / hevc_fp.py).
 *
 * The frame: Begin names the output surface (one slice of a BIND_DECODER NV12 array, agx_d11_decsurf), the buffers (picture parameters 1, inverse quantization matrix 5, slice control 6, bitstream 7;
 * D3D11_1DDI_VIDEO_DECODER_BUFFER_TYPE) are accumulated, and the AVD job is built when the frame has them all (the translation errors, field / MBAFF / scaling lists / tiles ..., come back from the
 * buffer call that completes the frame: the app falls back to software) and queued at End.  References: DXVA's Index7Bits = the array slice of the output surface in the same array (ffmpeg
 * ff_dxva2_get_surface_index, Chromium); the hidden reference stores are the decoder's own heap, keyed by (array, slice) - agx_vdec_heap's companion slots for H.264, a per-surface {slot, irap} record for
 * HEVC (RE-ANSWER-HEVC.md).  The bitstream is copied into a decoder-owned ring of 2 GPU buffers, so the app may reuse its buffer at once.
 * Completion: the KMD writes a 64-byte status record (agx_avd_status) after every job; consumers of a decoded surface (copy to a CPU readable texture, the video processor's pull) call
 * agx_vd11_reg_wait through agx_d11_dev.dec_wait, which polls the record (a CPU wait first, AVD-WDDM.md C: a GPU wait later). */
#ifndef AGXUMD_VDEC11_H
#define AGXUMD_VDEC11_H

#include <stdint.h>
#include "agxumd_kmt.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_VD11_H264 1u
#define AGX_VD11_HEVC 2u

/* D3D11_1DDI_VIDEO_DECODER_BUFFER_TYPE (d3d10umddi.h, WDK 28000) */
#define AGX_VD11_BUF_PICTURE_PARAMETERS 1u
#define AGX_VD11_BUF_INVERSE_QUANTIZATION_MATRIX 5u
#define AGX_VD11_BUF_SLICE_CONTROL 6u
#define AGX_VD11_BUF_BITSTREAM 7u
#define AGX_VD11_BUF_TYPES 4u

/* the sizes GetVideoDecoderBufferInfo reports (the runtime allocates the buffers of this size); the bitstream cap is also the decoder's own ring size */
#define AGX_VD11_BS_BYTES (16u << 20)
#define AGX_VD11_PP_BYTES 1040u        /* DXVA_PicParams_H264 (HEVC 232 fits) */
#define AGX_VD11_QM_BYTES 224u         /* DXVA_Qmatrix_H264 */
#define AGX_VD11_SLICE_BYTES (10u * 1024u)   /* 1024 slice entries of DXVA_Slice_*_Short (the translators accept 60 / 64 per picture) */

#define AGX_VD11_SURF_MAX 160u
#define AGX_VD11_WAIT_ALL 0xffffffffu

/* one slice of the decoder array as the AVD writes it (a copy of agx_d11_decsurf: this module does not include the resource header) */
typedef struct agx_vd11_surf {
    uint32_t id, slice, width, height, pitch;
    uint64_t va, uv_off, bytes;
} agx_vd11_surf;

/* the services of the Windows glue (the host test sets fakes): a millisecond clock and a sleep; without them a wait polls once */
typedef struct agx_vd11_env {
    uint64_t (*now_ms)(void);
    void (*sleep_ms)(uint32_t ms);
    void (*log)(const char *fmt, ...);
} agx_vd11_env;
void agx_vd11_set_env(const agx_vd11_env *e);

typedef struct agx_vd11_dec agx_vd11_dec;
/* the per-device list of decoders (agx_d11_dev.dec_u): decoded surfaces are waited for through it */
typedef struct agx_vd11_reg { agx_vd11_dec *head; } agx_vd11_reg;
int agx_vd11_reg_wait(void *reg, uint32_t array_id, uint32_t slice);   /* 0 = every job that writes the slice is done (or none); -1 = timeout */

/* 1 when the KMD accepts a node-1 context (the AVD node is reported): a context is made and destroyed (the result is the caller's to cache) */
int agx_vd11_probe(agx_kmt *k);

/* codec AGX_VD11_*, decode size from the decoder description (16..4096 x 16..2304).  NULL with *why on failure (no node-1 context, no memory, a size outside the limits) */
agx_vd11_dec *agx_vd11_create(agx_vd11_reg *reg, agx_kmt *k, uint32_t codec, uint32_t width, uint32_t height, const char **why);
void agx_vd11_destroy(agx_vd11_dec *d);   /* waits for the jobs in flight first */

/* DecoderBeginFrame: 0, or -1 with *why (a frame is open already) */
int agx_vd11_begin(agx_vd11_dec *d, const agx_vd11_surf *out, const char **why);
/* one buffer of a SubmitDecoderBuffers call (the DDI's BufferDesc: DataOffset .. + DataSize of the runtime buffer, read by the glue).  Types 1 / 5 / 6 / 7 are accumulated; others are ignored (0).
 * -1 with *why = the buffer does not fit (a bitstream above AGX_VD11_BS_BYTES, more than 1024 slice entries, a short picture-parameters buffer, no open frame) */
int agx_vd11_buffer(agx_vd11_dec *d, uint32_t type, const uint8_t *data, uint32_t size, const char **why);
/* the end of one SubmitDecoderBuffers call: when the frame has its picture parameters, slice control and bitstream, the translation runs (on a scratch copy of the decoder state: nothing is committed
 * before DecoderEndFrame).  0 = accepted (or incomplete: more buffers may follow), -1 with *why = the stream is refused (the glue answers E_INVALIDARG and logs; the app falls back to software) */
int agx_vd11_translate(agx_vd11_dec *d, const char **why);
/* DecoderEndFrame: queues the built job (a frame that never got its buffers is dropped, logged).  0 = queued, 1 = nothing to queue, -1 = the kmt submission failed */
int agx_vd11_end(agx_vd11_dec *d, const char **why);

/* diagnostics for the tests / the log */
typedef struct agx_vd11_stats {
    uint32_t jobs, done, refused, concealed, failed, timeouts;
    uint32_t last_slot;       /* the AVD slot of the last built picture */
    uint64_t heap_va, bs_va, status_va;  /* the session heap, the bitstream ring buffer and the status record the last queued job used */
    uint32_t last_ack;
} agx_vd11_stats;
void agx_vd11_stats_get(const agx_vd11_dec *d, agx_vd11_stats *s);
/* the slot / irap recorded for a surface (tests); 0 = known */
int agx_vd11_surf_info(const agx_vd11_dec *d, uint32_t array_id, uint32_t slice, uint32_t *slot, uint8_t *irap);
/* the VAs a built frame used, for the test's reference computation: heap base and the layout accessors (H.264: agx_vdec_layout; HEVC: below) */
uint64_t agx_vd11_hevc_buf_va(const agx_vd11_dec *d, const agx_vd11_surf *out, uint64_t bs_va, unsigned buf, unsigned idx);
const void *agx_vd11_h264_heap(const agx_vd11_dec *d);   /* agx_vdec_heap * (after the frame was built: slots advanced) */

#ifdef __cplusplus
}
#endif
#endif
