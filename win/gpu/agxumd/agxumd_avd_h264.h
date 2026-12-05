// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_avd_h264.h - the Hibiscus (M5 Pro AVD) H.264 frame-params block (fp), built in the UMD (AVD-WDDM.md B2, design 2.3 steps 2-6).
 * A C port of tools/avd-re/h264_fp.py (a development stream 62a12396 + 2a3b1d94; the generator of the A4-002 jobs that decoded 58/58 frames md5-identical on the M5):
 *   - the slice-header parser (7.3.3, frames only), with the SPS / PPS facts the caller provides (from DXVA_PicParams_H264 in the UMD, from the SPS / PPS in the host test);
 *   - the reference lists (8.2.4.2.1 P, 8.2.4.2.3 B incl. the L1 == L0 swap, 8.2.4.3 modification), from a marked DPB the caller provides (DXVA's RefFrameList):
 *     no reference marking here (DXVA already hands the marked DPB);
 *   - build_pic: the picture block, slice records and work units, plus the DVA patch list in h264_fp.py's order and form.
 * Portable C (no Windows headers): the host test (tests/agxumd_host/test_vdec.c) compares the fp and the patch list byte for byte with h264_fp.py.
 * Not ported (refused, as h264_fp.py refuses them): SPS / PPS scaling matrices other than flat, field pictures / MBAFF, slice groups, SP / SI, redundant pictures. */
#ifndef AGXUMD_AVD_H264_H
#define AGXUMD_AVD_H264_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AVD_FP_SLICE_BASE   0x918u
#define AVD_FP_SLICE_STRIDE 0x3bcu
#define AVD_FP_WORK_BASE    0xd2a08u
#define AVD_FP_WORK_STRIDE  0x2cu
#define AVD_FP_SIZE         (0xd2a08u + 2u * 3000u * 0x2cu)   /* h264_fp.FP_SIZE: the work-unit areas of VP0 and VP1 */
#define AVD_FP_FIFO_COUNT   15u
#define AVD_FP_FIFO_SIZE    0x100000u
#define AVD_H264_MAX_SLICES 60u      /* the job private data is 64 KiB (agx_avd_abi.h AGX_AVD_JOB_PRIV_MAX): 0x918 + 60 * (0x3bc + 0x2c) fits */
#define AVD_H264_MAX_REFS   16u
#define AVD_H264_MAX_PATCHES (2u * (15u + 4u + 3u + 1u + 1u + 4u + 4u * 16u + 2u) + 6u * AVD_H264_MAX_SLICES)

/* the SPS / PPS facts build_pic and the slice-header parser need */
typedef struct avd_h264_facts {
    uint32_t wmb, hmb;                     /* PicWidthInMbs, FrameHeightInMbs (frame_mbs_only) */
    uint8_t chroma_format_idc, separate_colour_plane, bd_luma_m8, bd_chroma_m8;
    uint8_t transform_8x8, direct_8x8_inference, entropy, frame_mbs_only;
    uint8_t log2_max_frame_num, poc_type, log2_max_poc_lsb, delta_pic_order_always_zero;
    uint8_t bottom_field_pic_order;        /* PPS bottom_field_pic_order_in_frame_present_flag (DXVA pic_order_present_flag) */
    uint8_t redundant_pic_cnt_present, weighted_pred, weighted_bipred_idc, deblocking_filter_control_present;
    uint8_t num_ref_idx_l0_default, num_ref_idx_l1_default;   /* the PPS defaults, already + 1 */
    int8_t pic_init_qp_minus26, chroma_qp_index_offset, second_chroma_qp_index_offset;
    uint8_t max_num_ref_frames;
} avd_h264_facts;

typedef struct avd_h264_wt { uint8_t lflag, cflag; int16_t lw, lo, cw[2], co[2]; } avd_h264_wt;

typedef struct avd_h264_slice {
    uint32_t first_mb;
    uint8_t slice_type;                    /* % 5: 0 P, 1 B, 2 I */
    uint8_t nal_type, nal_ref_idc;
    uint32_t frame_num, poc_lsb;
    int32_t delta_poc_bottom;
    uint8_t direct_spatial, num_ref_idx_l0, num_ref_idx_l1;
    uint8_t n_mod[2];
    struct { uint8_t idc; uint32_t v; } mod[2][33];   /* idc 0 / 1: abs_diff_pic_num (= minus1 + 1); idc 2: long_term_pic_num */
    uint8_t has_weights, luma_log2, chroma_log2;
    avd_h264_wt w[2][32];
    uint8_t cabac_init_idc;
    int8_t slice_qp_delta;
    uint8_t dbf_idc;
    int8_t alpha, beta;
    uint32_t header_bits;                  /* slice header bits including the NAL header byte */
    uint32_t data_start, data_size;        /* bytes of the NAL (from its header byte): slice_data() start (EPB-aware), bytes from there to the NAL end */
    /* filled by avd_h264_lists */
    int8_t refidx[2][32];                  /* position in the picture-level reference array, -1 = no picture (a missing entry: position 0 in the list word) */
    int8_t col;                            /* B: refidx[1][0] (or -1) */
} avd_h264_slice;

/* one reference frame of the DPB the caller hands over (DXVA RefFrameList entry) */
typedef struct avd_h264_ref {
    uint32_t slot;                         /* DPB / companion slot: names the per-picture buffers */
    int32_t poc;                           /* PicOrderCnt (frames: min(top, bottom)) */
    uint32_t frame_num;                    /* short-term: FrameNum; long-term: LongTermFrameIdx (= LongTermPicNum for frames) */
    uint8_t lt;
    uint8_t col_intra;                     /* the picture was a non-IDR picture decoded without references (plugin ctx+0x1cc) */
    uint64_t order;                        /* decoding order (the picture-level array is in this order, h264_fp.Seq) */
} avd_h264_ref;

typedef struct avd_h264_pic {
    int idr;
    int32_t poc;
    uint32_t frame_num;
    uint32_t cur_slot;
    uint32_t nref;
    avd_h264_ref refs[AVD_H264_MAX_REFS];  /* sorted by decoding order (avd_h264_sort_refs) */
} avd_h264_pic;

/* DVA patch (h264_fp.FP.dva / the slice-data rows): the buffer, the addend kind, and AppleAVDCommandPatcher::patchCommand's mask / shift / bitfield / size */
enum avd_buf {
    AVD_BUF_VP_FIFO = 0,   /* idx 0..14: kernel-owned (the KMD writes them, design D4) */
    AVD_BUF_PPS_TILE,      /* idx 0..3 */
    AVD_BUF_WORK,          /* idx 0..2 */
    AVD_BUF_SPS_WORK,
    AVD_BUF_COLOC_MV,      /* idx = slot */
    AVD_BUF_HDR_LUMA,      /* idx = slot */
    AVD_BUF_HDR_CHROMA,    /* idx = slot */
    AVD_BUF_REF_PIC,       /* idx = slot */
    AVD_BUF_OUT,
    AVD_BUF_BITSTREAM,
    AVD_BUF_COUNT
};
enum avd_add { AVD_ADD_ZERO = 0, AVD_ADD_REF_LUMA, AVD_ADD_REF_CHROMA, AVD_ADD_OUT_LUMA, AVD_ADD_OUT_CHROMA, AVD_ADD_SLICE /* idx = slice */ };

typedef struct avd_patch {
    uint32_t fp_off;
    uint8_t buf, add, shift, size;
    uint16_t idx, add_idx;
    uint32_t bitfield;
    uint64_t mask;
} avd_patch;

/* the fp of one picture: only the sections the KMD copies (AVD.md 2.2: everything else arrives as zero) */
typedef struct avd_fp {
    uint8_t head[AVD_FP_SLICE_BASE + AVD_H264_MAX_SLICES * AVD_FP_SLICE_STRIDE];
    uint8_t wu[AVD_H264_MAX_SLICES * AVD_FP_WORK_STRIDE];
    uint32_t nslices;
    uint32_t npatches;
    avd_patch patches[AVD_H264_MAX_PATCHES];
} avd_fp;

/* where the patches point: the VA of each buffer and the value of each addend kind */
typedef struct avd_va_ops {
    void *user;
    uint64_t (*buf_va)(void *user, unsigned buf, unsigned idx);
    uint64_t (*addend)(void *user, unsigned add, unsigned idx);
} avd_va_ops;

/* ---- parser ---- */
/* the RBSP of a NAL (nal[0] = the header byte) without emulation-prevention bytes; map[k] = the NAL byte index of RBSP byte k. Returns the RBSP length */
size_t avd_h264_rbsp(const uint8_t *nal, size_t nal_len, uint8_t *rbsp, uint32_t *map, size_t cap);
/* the slice header of one NAL; 0, or -1 with *why. Fills header_bits, data_start, data_size (data_size = nal_len - data_start; nal_len without trailing zero bytes) */
int avd_h264_parse_slice(const avd_h264_facts *f, const uint8_t *nal, size_t nal_len, avd_h264_slice *s, const char **why);
/* the SPS / PPS facts from an SPS and a PPS NAL (host test and tools; the UMD takes them from DXVA). 0 or -1 with *why */
int avd_h264_parse_sps(const uint8_t *nal, size_t len, avd_h264_facts *f, const char **why);
int avd_h264_parse_pps(const uint8_t *nal, size_t len, avd_h264_facts *f, const char **why);

/* ---- DPB / lists ---- */
void avd_h264_sort_refs(avd_h264_pic *p);   /* the picture-level reference array in decoding order */
/* the reference lists of every slice (refidx / col); 0 or -1 with *why (a modification names a picture not in the DPB, more than 32 entries) */
int avd_h264_lists(const avd_h264_facts *f, const avd_h264_pic *p, avd_h264_slice *sl, uint32_t n, const char **why);

/* ---- fp ---- */
/* h264_fp.build_pic (output mode 2, linear NV12): 0 or -1 with *why */
int avd_h264_build_fp(const avd_h264_facts *f, const avd_h264_slice *sl, uint32_t n, const avd_h264_pic *p, avd_fp *fp, const char **why);
uint32_t avd_fp_r32(const avd_fp *fp, uint32_t off);
uint16_t avd_fp_r16(const avd_fp *fp, uint32_t off);
/* the patches applied with real addresses (h264_fp.apply_patch); buffers with VA 0 leave their fields alone (the kernel-owned FIFOs) */
void avd_fp_resolve(avd_fp *fp, const avd_va_ops *ops);
uint32_t avd_apply_patch(uint32_t field, uint64_t dva, uint64_t addend, uint64_t mask, unsigned shift, uint32_t bitfield, unsigned size);
/* h264_fp.py's buffer name of a patch ('vp_fifo3', 'ref_pic2', 'bitstream', ...) */
void avd_patch_buf_name(const avd_patch *p, char *out, size_t cap);

/* ---- buffer geometry (h264_fp.sizes / ref_layout / swr_stride) ---- */
typedef struct avd_h264_sizes {
    uint32_t pps_tile, work0, work1, work2, sps_work, coloc_mv, hdr_luma, hdr_chroma;
    uint32_t ref_stride, ref_chroma_off, ref_total;   /* the uncompressed '420v' reference layout */
    uint32_t out_stride_y, out_stride_c;              /* getSWRStride (8-bit) */
} avd_h264_sizes;
int avd_h264_sizes_of(const avd_h264_facts *f, avd_h264_sizes *z);

#ifdef __cplusplus
}
#endif
#endif
