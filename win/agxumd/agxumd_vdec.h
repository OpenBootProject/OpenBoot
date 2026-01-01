// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_vdec.h - the portable half of the D3D12 H.264 decoder (AVD-WDDM.md B2, design 2.3 / D5): the decoder heap as the hidden reference pool
 * (companion slots bound to the app's (resource, subresource) outputs), DXVA_PicParams_H264 + DXVA_Slice_H264_Short + the bitstream -> the Hibiscus fp
 * (agxumd_avd_h264.c) with GPU VAs written in place (design D3), and the node-1 job blob (agxumd_avd_job.h).
 * No Windows headers: the DDI glue (agxumd_ddi_video.c) owns the allocations and calls these; the host test (tests/agxumd_host/test_vdec.c) drives the same
 * functions with recorded DXVA buffers and compares with h264_fp.py. */
#ifndef AGXUMD_VDEC_H
#define AGXUMD_VDEC_H

#include <stdint.h>
#include "agxumd_avd_h264.h"
#include "agxumd_dxva.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_VDEC_MAX_SLOTS   33u      /* MaxDecodePictureBufferCount (<= 32) + 1 */
#define AGX_VDEC_MIN_DIM     16u
#define AGX_VDEC_MAX_W       4096u    /* AVD-WDDM.md 2.2: until 4K is measured */
#define AGX_VDEC_MAX_H       2304u
#define AGX_VDEC_ALIGN       0x4000u  /* every sub-buffer starts on a 16 KiB page (the dart-avd0 / UAT leaf) */

/* the decoder heap: [session buffers][slot 0][slot 1]... in one allocation */
typedef struct agx_vdec_layout {
    uint32_t wmb, hmb, nslots;
    avd_h264_sizes z;
    uint64_t off_tile[4], off_work[3], off_sps;       /* session buffers */
    uint64_t slot_base, slot_bytes;                   /* slot s at slot_base + s * slot_bytes */
    uint64_t off_coloc, off_hdr_luma, off_hdr_chroma, off_ref, ref_bytes;   /* inside a slot */
    uint64_t total;
} agx_vdec_layout;

/* heap layout for DecodeWidth x DecodeHeight (pixels) and MaxDecodePictureBufferCount; 0 or -1 with *why */
int agx_vdec_layout_of(uint32_t width, uint32_t height, uint32_t max_dpb, agx_vdec_layout *l, const char **why);

typedef struct agx_vdec_slot {
    int bound;
    uint32_t res_id, subres;          /* the output (resource, subresource) this slot's reference store belongs to */
    uint64_t order;                   /* decoding order of that picture */
    uint8_t col_intra;
} agx_vdec_slot;

typedef struct agx_vdec_heap {
    agx_vdec_layout l;
    uint64_t va;                      /* GPU VA of the heap allocation (0 in host tests that only compare patches) */
    agx_vdec_slot slot[AGX_VDEC_MAX_SLOTS];
    uint64_t next_order;
    uint32_t frames, refused;
} agx_vdec_heap;

/* one DecodeFrame, as the DDI hands it (pointers valid for the call) */
typedef struct agx_vdec_frame_in {
    const agx_dxva_pp_h264 *pp;
    const agx_dxva_qm_h264 *qm;       /* NULL = flat */
    const agx_dxva_slice_h264_short *sl;
    uint32_t nsl;
    const uint8_t *bs;                /* CPU view of the bitstream at CompressedBitstream.Offset */
    uint64_t bs_len, bs_va;           /* bs_va = the GPU VA of bs[0] */
    uint32_t nref_tex;                /* ReferenceFrames.NumTexture2Ds: DXVA Index7Bits index these */
    const uint32_t *ref_res_id, *ref_subres;
    uint32_t out_res_id, out_subres;
    uint64_t out_va, out_chroma_off, out_len;   /* luma at out_va, CbCr at out_va + out_chroma_off */
    uint32_t out_pitch;               /* bytes per row of both planes (64-aligned) */
    uint32_t out_width, out_height;   /* the texture's extent */
} agx_vdec_frame_in;

typedef struct agx_vdec_frame {
    avd_h264_facts f;
    avd_h264_pic pic;
    avd_h264_slice sl[AVD_H264_MAX_SLICES];
    uint64_t slice_off[AVD_H264_MAX_SLICES];   /* bitstream offset of slice i's slice_data() (the AVD_ADD_SLICE addend) */
    avd_fp fp;
    int concealed;                    /* a reference had no companion slot (never decoded here): a free slot stands in */
} agx_vdec_frame;

/* the facts of DXVA_PicParams_H264; 0 or -1 with *why (field / MBAFF / 4:2:2 / 4:4:4 / > 8 bit / slice groups / a non-flat matrix) */
int agx_vdec_facts_from_dxva(const agx_dxva_pp_h264 *pp, const agx_dxva_qm_h264 *qm, avd_h264_facts *f, const char **why);
/* parse, DPB, lists, slot, fp; then the GPU VAs into the fp (heap->va, in->bs_va, in->out_va; the kernel-owned FIFO fields stay 0).
 * Advances the heap state (slot binding, decoding order) only on success. 0 or -1 with *why */
int agx_vdec_h264_frame(agx_vdec_heap *h, const agx_vdec_frame_in *in, agx_vdec_frame *fr, const char **why);
/* the same without writing VAs (the host oracle compares the unpatched fp + patch list) */
int agx_vdec_h264_frame_nopatch(agx_vdec_heap *h, const agx_vdec_frame_in *in, agx_vdec_frame *fr, const char **why);
/* the VA of a patch target (h264 buffers) and of an addend, for frame fr in heap h */
uint64_t agx_vdec_buf_va(const agx_vdec_heap *h, const agx_vdec_frame_in *in, unsigned buf, unsigned idx);
uint64_t agx_vdec_addend(const agx_vdec_heap *h, const agx_vdec_frame_in *in, const agx_vdec_frame *fr, unsigned add, unsigned idx);
/* the job (AVD.md "B1 node-1 submit format", agx_avd_abi.h section 1b) into out[0..cap); *len = its size; 0 or -1 with *why */
int agx_vdec_h264_job(const agx_vdec_frame *fr, const agx_vdec_frame_in *in, uint32_t flags, uint64_t status_va, uint64_t cookie, uint8_t *out, uint32_t cap, uint32_t *len,
                      const char **why);
/* the B1 NOP job (codec 0): 32 bytes */
uint32_t agx_vdec_nop_job(uint8_t *out, uint32_t cap);
/* the NV12 layout of a decoder output (and of every NV12 texture, AVD-WDDM.md 2.4): pitch, CbCr offset, bytes */
uint32_t agx_vdec_nv12_pitch(uint32_t width);
uint64_t agx_vdec_nv12_uv_offset(uint32_t pitch, uint32_t height);
uint64_t agx_vdec_nv12_bytes(uint32_t pitch, uint32_t height);

/* The one decoder configuration (D3D12DDI_VIDEO_DECODE_CONFIGURATION_0020, GUIDs as their 16 bytes in memory): H.264 VLD NoFGT, progressive (interlace 0), no encryption.
 * "No encryption" is GUID_NULL OR D3D12DDI_VIDEO_DECODE_BITSTREAM_ENCRYPTION_NONE (= DXVA_NoEncrypt {1b81bed0-a0c7-11d3-b984-00c04f2e73c5}): d3d12core's
 * CDevice::CacheVideoDecodeFormatCaps asks DECODE_FORMAT_COUNT with the latter, and a zero count for a reported profile makes it refuse the video device
 * (ID3D12VideoDevice E_NOINTERFACE, AVD.md "B2 fix").  1 = ours. */
extern const uint8_t agx_vdec_guid_h264[16], agx_vdec_guid_noencrypt[16];
int agx_vdec_config_is_h264(const uint8_t profile[16], const uint8_t encryption[16], uint32_t interlace);

#ifdef __cplusplus
}
#endif
#endif
