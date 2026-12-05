// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_avd_hevc.h - the Hibiscus (M5 Pro AVD) HEVC frame-params block (fp), built in the UMD from the D3D11 / D3D12 DXVA HEVC buffers (AVD-WDDM.md, HEVC after B5).
 * A C port of tests/agxumd_host/tools/avd/hevc_fp.py (the HEVC generator: slice-header parser, 8.3.4 reference lists, build_pic, patch list), with these differences
 * that come from the DXVA contract (the Python walks a whole stream and keeps the DPB itself, the UMD is handed it):
 *   - the SPS / PPS facts come from DXVA_PicParams_HEVC (avd_hevc_facts_from_dxva), not from the parameter-set NALs;
 *   - the DPB comes from RefPicList[15] / PicOrderCntValList[15] / RefPicSetStCurrBefore / StCurrAfter / LtCurr (avd_hevc_pic_from_dxva); the caller maps each DXVA surface index
 *     to an AVD slot (and says whether that picture was an IRAP picture, which DXVA does not carry: the colocated-MV rule needs it);
 *   - the slice header is parsed only for what the fp needs: the short-term RPS coded in the slice is skipped with wNumBitsForShortTermRPSInSlice, the long-term syntax is
 *     parsed to be skipped (its result is DXVA's), NumPicTotalCurr is the number of valid entries of the three RPS arrays.
 * Output mode 2 (linear NV12), one VP lane, one work unit per slice segment (as hevc_fp.build_pic). Portable C (no Windows headers): tests/agxumd_host/test_avd_hevc.c compares
 * the fp head, the work units and every patch row byte for byte / field for field with hevc_fp.py through tools/avd/hevc_dxva.py.
 * Refused (as hevc_fp.py refuses them): tiles, scaling lists, separate colour planes, non-4:2:0, bit depth != 8, CTB not 16 / 32 / 64, picture size out of range,
 * more than 8 distinct references in a picture, more than AVD_HEVC_MAX_SLICES slice segments. Short slice format only (DXVA_Slice_HEVC_Short + start codes in the buffer).
 * Not ported: ConfigurePioHdrHevc / validateHevcFields / PrepareM3DecodeCommandHevc (the KMD owns them; PIO header words stay 0 here). */
#ifndef AGXUMD_AVD_HEVC_H
#define AGXUMD_AVD_HEVC_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- DXVA_PicParams_HEVC / DXVA_Slice_HEVC_Short, byte-exact (Windows SDK dxva.h, #pragma pack 1), bit fields as raw words ---- */
#pragma pack(push, 1)
typedef struct agx_dxva_pp_hevc {
    uint16_t PicWidthInMinCbsY, PicHeightInMinCbsY;
    uint16_t format;                  /* AGX_HEVC_F_* */
    uint8_t CurrPic;                  /* DXVA_PicEntry_HEVC: bits 0-6 index, bit 7 AssociatedFlag; 0xff = none */
    uint8_t sps_max_dec_pic_buffering_minus1;
    uint8_t log2_min_luma_coding_block_size_minus3, log2_diff_max_min_luma_coding_block_size;
    uint8_t log2_min_transform_block_size_minus2, log2_diff_max_min_transform_block_size;
    uint8_t max_transform_hierarchy_depth_inter, max_transform_hierarchy_depth_intra;
    uint8_t num_short_term_ref_pic_sets, num_long_term_ref_pics_sps;
    uint8_t num_ref_idx_l0_default_active_minus1, num_ref_idx_l1_default_active_minus1;
    int8_t init_qp_minus26;
    uint8_t ucNumDeltaPocsOfRefRpsIdx;
    uint16_t wNumBitsForShortTermRPSInSlice, ReservedBits2;
    uint32_t coding;                  /* dwCodingParamToolFlags, AGX_HEVC_C_* */
    uint32_t setting;                 /* dwCodingSettingPicturePropertyFlags, AGX_HEVC_S_* */
    int8_t pps_cb_qp_offset, pps_cr_qp_offset;
    uint8_t num_tile_columns_minus1, num_tile_rows_minus1;
    uint16_t column_width_minus1[19], row_height_minus1[21];
    uint8_t diff_cu_qp_delta_depth;
    int8_t pps_beta_offset_div2, pps_tc_offset_div2;
    uint8_t log2_parallel_merge_level_minus2;
    int32_t CurrPicOrderCntVal;
    uint8_t RefPicList[15];           /* DXVA_PicEntry_HEVC: bits 0-6 surface index, bit 7 AssociatedFlag (long-term); 0xff = unused */
    uint8_t ReservedBits5;
    int32_t PicOrderCntValList[15];
    uint8_t RefPicSetStCurrBefore[8], RefPicSetStCurrAfter[8], RefPicSetLtCurr[8];   /* indices into RefPicList, 0xff = none */
    uint16_t ReservedBits6, ReservedBits7;
    uint32_t StatusReportFeedbackNumber;
} agx_dxva_pp_hevc;

typedef struct agx_dxva_slice_hevc_short {
    uint32_t BSNALunitDataLocation, SliceBytesInBuffer;
    uint16_t wBadSliceChopping;
} agx_dxva_slice_hevc_short;
#pragma pack(pop)

#define AGX_DXVA_PP_HEVC_SIZE 232u
#define AGX_DXVA_SLICE_HEVC_SHORT_SIZE 10u
_Static_assert(sizeof(agx_dxva_pp_hevc) == 232, "DXVA_PicParams_HEVC size");
_Static_assert(sizeof(agx_dxva_slice_hevc_short) == 10, "DXVA_Slice_HEVC_Short size");
_Static_assert(offsetof(agx_dxva_pp_hevc, format) == 4 && offsetof(agx_dxva_pp_hevc, CurrPic) == 6 && offsetof(agx_dxva_pp_hevc, log2_min_luma_coding_block_size_minus3) == 8 &&
               offsetof(agx_dxva_pp_hevc, num_short_term_ref_pic_sets) == 14 && offsetof(agx_dxva_pp_hevc, init_qp_minus26) == 18 &&
               offsetof(agx_dxva_pp_hevc, ucNumDeltaPocsOfRefRpsIdx) == 19 && offsetof(agx_dxva_pp_hevc, wNumBitsForShortTermRPSInSlice) == 20 &&
               offsetof(agx_dxva_pp_hevc, coding) == 24 && offsetof(agx_dxva_pp_hevc, setting) == 28 && offsetof(agx_dxva_pp_hevc, pps_cb_qp_offset) == 32 &&
               offsetof(agx_dxva_pp_hevc, column_width_minus1) == 36 && offsetof(agx_dxva_pp_hevc, row_height_minus1) == 74 &&
               offsetof(agx_dxva_pp_hevc, diff_cu_qp_delta_depth) == 116 && offsetof(agx_dxva_pp_hevc, log2_parallel_merge_level_minus2) == 119 &&
               offsetof(agx_dxva_pp_hevc, CurrPicOrderCntVal) == 120 && offsetof(agx_dxva_pp_hevc, RefPicList) == 124 && offsetof(agx_dxva_pp_hevc, PicOrderCntValList) == 140 &&
               offsetof(agx_dxva_pp_hevc, RefPicSetStCurrBefore) == 200 && offsetof(agx_dxva_pp_hevc, RefPicSetStCurrAfter) == 208 &&
               offsetof(agx_dxva_pp_hevc, RefPicSetLtCurr) == 216 && offsetof(agx_dxva_pp_hevc, StatusReportFeedbackNumber) == 228, "DXVA_PicParams_HEVC offsets");
_Static_assert(offsetof(agx_dxva_slice_hevc_short, SliceBytesInBuffer) == 4 && offsetof(agx_dxva_slice_hevc_short, wBadSliceChopping) == 8, "DXVA_Slice_HEVC_Short offsets");

/* format word (wFormatAndSequenceInfoFlags) */
enum { AGX_HEVC_F_CHROMA = 0 /* 2 bits */, AGX_HEVC_F_SEPARATE = 2, AGX_HEVC_F_BD_LUMA = 3 /* 3 bits */, AGX_HEVC_F_BD_CHROMA = 6 /* 3 bits */,
       AGX_HEVC_F_LOG2_POC_LSB = 9 /* 4 bits, minus 4 */, AGX_HEVC_F_NO_REORDER = 13, AGX_HEVC_F_NO_BIPRED = 14 };
/* dwCodingParamToolFlags */
enum { AGX_HEVC_C_SCALING = 0, AGX_HEVC_C_AMP, AGX_HEVC_C_SAO, AGX_HEVC_C_PCM,
       AGX_HEVC_C_PCM_BD_LUMA = 4 /* 4 bits, minus 1 */, AGX_HEVC_C_PCM_BD_CHROMA = 8 /* 4 bits, minus 1 */, AGX_HEVC_C_PCM_LOG2_MIN = 12 /* 2 bits, minus 3 */,
       AGX_HEVC_C_PCM_LOG2_DIFF = 14 /* 2 bits */, AGX_HEVC_C_PCM_LF_DISABLED = 16, AGX_HEVC_C_LONG_TERM, AGX_HEVC_C_TMVP, AGX_HEVC_C_STRONG_INTRA,
       AGX_HEVC_C_DEPENDENT_SLICES, AGX_HEVC_C_OUTPUT_FLAG, AGX_HEVC_C_EXTRA_BITS = 22 /* 3 bits */, AGX_HEVC_C_SDH = 25, AGX_HEVC_C_CABAC_INIT = 26 };
/* dwCodingSettingPicturePropertyFlags */
enum { AGX_HEVC_S_CIP = 0, AGX_HEVC_S_TSKIP, AGX_HEVC_S_CU_QP_DELTA, AGX_HEVC_S_SLICE_CHROMA_QP, AGX_HEVC_S_WP, AGX_HEVC_S_WBP, AGX_HEVC_S_TQBYPASS, AGX_HEVC_S_TILES,
       AGX_HEVC_S_WPP, AGX_HEVC_S_UNIFORM, AGX_HEVC_S_LF_TILES, AGX_HEVC_S_LF_SLICES, AGX_HEVC_S_DBF_OVERRIDE, AGX_HEVC_S_DBF_DISABLED, AGX_HEVC_S_LISTS_MOD,
       AGX_HEVC_S_HDR_EXT, AGX_HEVC_S_IRAP, AGX_HEVC_S_IDR, AGX_HEVC_S_INTRA };

/* ---- fp geometry (hevc_fp.py) ---- */
#define AVD_HEVC_SLICE_BASE   0xc3cu
#define AVD_HEVC_SLICE_STRIDE 0x170u
#define AVD_HEVC_WORK_BASE    0x36abcu
#define AVD_HEVC_WORK_STRIDE  0x30u
#define AVD_HEVC_FP_SIZE      0x66abcu
#define AVD_HEVC_FIFO_COUNT   15u
#define AVD_HEVC_FIFO_SIZE    0x100000u
#define AVD_HEVC_REFS_MAX     8u          /* distinct references in one picture (the plugin's picture-level array dec+0xf90) */
#define AVD_HEVC_SLOTS        16u         /* per-picture buffer sets */
#define AVD_HEVC_DPB          15u         /* RefPicList entries */
#define AVD_HEVC_MAX_SLICES   64u         /* slice segments per picture the translator accepts (hevc_fp allows 600: the UMD job private data is 64 KiB, agx_avd_abi.h); more is refused */
#define AVD_HEVC_MAX_REFIDX   15u
#define AVD_HEVC_MAX_PATCHES  (2u * (15u + 4u + 1u + 1u + 4u + 4u * AVD_HEVC_REFS_MAX + 2u) + 6u * AVD_HEVC_MAX_SLICES)

/* the SPS / PPS facts build_fp and the slice parser need (hevc_fp parse_sps / parse_pps dict entries), from DXVA */
typedef struct avd_hevc_facts {
    uint32_t width, height;                              /* luma samples (PicWidthInMinCbsY << MinCbLog2SizeY) */
    uint32_t ctb, wc, hc;                                /* CTB size, picture size in CTBs */
    uint8_t ctb_log2, chroma_format_idc, separate_colour_plane, bd_luma_m8, bd_chroma_m8, log2_max_poc_lsb;
    uint8_t log2_min_cb_m3, log2_diff_cb, log2_min_tb_m2, log2_diff_tb, max_th_inter, max_th_intra;
    uint8_t amp, sao, pcm, pcm_bd_luma_m1, pcm_bd_chroma_m1, log2_min_pcm_m3, log2_diff_pcm, pcm_lf_disabled;
    uint8_t long_term_refs, tmvp, strong_intra, num_st_rps, num_lt_sps;
    uint8_t dependent_slices, output_flag_present, extra_bits, sdh, cabac_init_present, num_ref_l0_def, num_ref_l1_def;   /* num_ref_*_def already + 1 */
    int8_t init_qp_m26;
    uint8_t cip, transform_skip, cu_qp_delta, diff_cu_qp_delta_depth, slice_chroma_qp_offsets, weighted_pred, weighted_bipred, transquant_bypass, wpp;
    int8_t cb_qp_offset, cr_qp_offset;
    uint8_t lf_across_slices, dbf_override_enabled, dbf_disabled, lists_mod, log2_pml_m2, slice_hdr_ext;
    int8_t beta, tc;                                     /* pps_beta_offset_div2 / pps_tc_offset_div2 */
    uint16_t st_bits;                                    /* wNumBitsForShortTermRPSInSlice */
    uint8_t num_delta_pocs;                              /* ucNumDeltaPocsOfRefRpsIdx (informational: the RPS itself comes from DXVA) */
} avd_hevc_facts;

/* ---- the DPB view of one picture, from DXVA ---- */
typedef struct avd_hevc_surf {                           /* what the caller knows about a DXVA surface index */
    uint32_t slot;                                       /* the AVD slot (< AVD_HEVC_SLOTS) naming the picture's buffers */
    uint8_t irap;                                        /* the picture was an IRAP picture (its IrapPicFlag when it was decoded): no colocated MV store is loaded from it */
} avd_hevc_surf;
typedef int (*avd_hevc_surf_fn)(void *user, unsigned dxva_index, avd_hevc_surf *out);   /* 0 = known, else the index is unknown (refused) */

typedef struct avd_hevc_pic {
    int32_t poc;                                         /* CurrPicOrderCntVal */
    uint32_t cur_slot;
    uint8_t irap, idr, intra;
    struct { uint8_t valid, lt, irap; uint32_t slot; int32_t poc; } dpb[AVD_HEVC_DPB];   /* RefPicList entries */
    uint8_t n_before, n_after, n_lt;
    uint8_t before[8], after[8], lt_curr[8];             /* indices into dpb[] */
} avd_hevc_pic;

typedef struct avd_hevc_wt { uint8_t lflag, cflag; int32_t lw, lo, cw[2], co[2]; } avd_hevc_wt;

typedef struct avd_hevc_slice {
    uint8_t nal_type, tid, first, dependent;
    uint32_t address;                                    /* slice_segment_address */
    uint8_t slice_type;                                  /* 0 B, 1 P, 2 I */
    uint8_t tmvp, sao_luma, sao_chroma;
    uint8_t num_ref[2];
    uint8_t has_mod[2];
    uint8_t mod[2][AVD_HEVC_MAX_REFIDX];
    uint8_t mvd_l1_zero, cabac_init, col_l0, col_ref;
    int32_t max_merge;
    int32_t luma_log2, chroma_log2;
    avd_hevc_wt wt[2][AVD_HEVC_MAX_REFIDX];
    int32_t qp_delta, cb_qp, cr_qp;
    uint8_t dbf_override, dbf_disabled, lf_across_slices;
    int32_t beta, tc;
    uint32_t data_start, data_size;                      /* bytes of the NAL (from its 2-byte header): slice_segment_data() start (EPB-aware), bytes from there to the NAL end */
    uint8_t nlist[2];                                    /* reference list lengths (0 for I; list 1 empty for P) */
    uint8_t list[2][AVD_HEVC_MAX_REFIDX];                /* indices into avd_hevc_pic.dpb */
} avd_hevc_slice;

/* ---- patches: the buffers the fp points at, as hevc_fp.py names them ---- */
enum avd_hevc_buf {
    AVD_HEVC_BUF_VP_FIFO = 0,   /* idx 0..14: kernel-owned (the KMD writes them) */
    AVD_HEVC_BUF_W124, AVD_HEVC_BUF_W128, AVD_HEVC_BUF_W12C, AVD_HEVC_BUF_W13C, AVD_HEVC_BUF_W144,
    AVD_HEVC_BUF_MV,            /* idx = slot */
    AVD_HEVC_BUF_HDR_LUMA,      /* idx = slot */
    AVD_HEVC_BUF_HDR_CHROMA,    /* idx = slot */
    AVD_HEVC_BUF_REF_PIC,       /* idx = slot */
    AVD_HEVC_BUF_OUT,
    AVD_HEVC_BUF_BITSTREAM,
    AVD_HEVC_BUF_COUNT
};
enum avd_hevc_add { AVD_HEVC_ADD_ZERO = 0, AVD_HEVC_ADD_REF_LUMA, AVD_HEVC_ADD_REF_CHROMA, AVD_HEVC_ADD_OUT_LUMA, AVD_HEVC_ADD_OUT_CHROMA, AVD_HEVC_ADD_SLICE /* add_idx = slice */ };

typedef struct avd_hevc_patch {
    uint32_t fp_off;
    uint8_t buf, add, shift, size;
    uint16_t idx, add_idx;
    uint32_t bitfield;
    uint64_t mask;
} avd_hevc_patch;

/* the fp of one picture: only the sections the KMD copies (everything else arrives as zero): head [0, AVD_HEVC_SLICE_BASE + n * AVD_HEVC_SLICE_STRIDE), work units [AVD_HEVC_WORK_BASE, + n * AVD_HEVC_WORK_STRIDE) */
typedef struct avd_hevc_fp {
    uint8_t head[AVD_HEVC_SLICE_BASE + AVD_HEVC_MAX_SLICES * AVD_HEVC_SLICE_STRIDE];
    uint8_t wu[AVD_HEVC_MAX_SLICES * AVD_HEVC_WORK_STRIDE];
    uint32_t nslices;
    uint32_t npatches;
    avd_hevc_patch patches[AVD_HEVC_MAX_PATCHES];
} avd_hevc_fp;

typedef struct avd_hevc_va_ops {
    void *user;
    uint64_t (*buf_va)(void *user, unsigned buf, unsigned idx);        /* 0 = leave the field alone (the kernel-owned FIFOs) */
    uint64_t (*addend)(void *user, unsigned add, unsigned idx);        /* the value of an addend kind; SLICE: the offset of slice idx's slice_segment_data in the bitstream buffer */
} avd_hevc_va_ops;

/* ---- DXVA -> facts / DPB ---- */
/* the SPS / PPS facts; 0, or -1 with *why (refusals above) */
int avd_hevc_facts_from_dxva(const agx_dxva_pp_hevc *pp, avd_hevc_facts *f, const char **why);
/* the DPB of the picture (RefPicList + POC list + the three RPS index arrays) with every surface index mapped by the caller; 0 or -1 with *why */
int avd_hevc_pic_from_dxva(const agx_dxva_pp_hevc *pp, avd_hevc_surf_fn map, void *user, avd_hevc_pic *pic, const char **why);
/* the NAL of a short-format slice: skips the start code (zero bytes, then 0x01, at least two zeros) inside [loc, loc + bytes), drops trailing zero bytes.
 * *nal_off = offset of the NAL's first byte in bs. 0 or -1 with *why */
int avd_hevc_find_nal(const uint8_t *bs, size_t bs_len, const agx_dxva_slice_hevc_short *s, size_t *nal_off, size_t *nal_len, const char **why);

/* ---- slice header ---- */
/* hevc_fp.parse_slice: the header of one slice segment NAL (nal[0..1] = NAL header). prev_independent: the previous independent segment of the picture (NULL for the first).
 * Builds the reference lists (8.3.4) from pic. 0, or -1 with *why. data_start / data_size as the Python. */
int avd_hevc_parse_slice(const avd_hevc_facts *f, const avd_hevc_pic *pic, const uint8_t *nal, size_t len, const avd_hevc_slice *prev_independent,
                         avd_hevc_slice *s, const char **why);

/* ---- fp ---- */
/* hevc_fp.build_pic (output mode 2): the fp head, the work units and the patch list in the Python order. 0, or -1 with *why (then *fp is all zero) */
int avd_hevc_build_fp(const avd_hevc_facts *f, const avd_hevc_slice *sl, uint32_t n, const avd_hevc_pic *pic, avd_hevc_fp *fp, const char **why);
uint32_t avd_hevc_fp_r32(const avd_hevc_fp *fp, uint32_t off);
uint16_t avd_hevc_fp_r16(const avd_hevc_fp *fp, uint32_t off);
/* the patches applied with real addresses; buffers with VA 0 leave their fields alone */
void avd_hevc_resolve(avd_hevc_fp *fp, const avd_hevc_va_ops *ops);
uint32_t avd_hevc_apply_patch(uint32_t field, uint64_t dva, uint64_t addend, uint64_t mask, unsigned shift, uint32_t bitfield, unsigned size);
/* hevc_fp.py's buffer name of a patch ('vp_fifo3', 'ref_pic2', 'bitstream', ...) and addend name ('0', 'ref_luma_off', 'slice3_off', ...) */
void avd_hevc_patch_buf_name(const avd_hevc_patch *p, char *out, size_t cap);
void avd_hevc_patch_add_name(const avd_hevc_patch *p, char *out, size_t cap);

/* ---- buffer geometry (hevc_fp.sizes / ref_layout / out_layout) ---- */
typedef struct avd_hevc_sizes {
    uint32_t w124, w128, w12c, w13c, w144, mv, hdr_luma, hdr_chroma;
    uint32_t ref_stride, ref_chroma_off, ref_total;      /* ref_layout */
    uint32_t out_stride_y, out_stride_c, out_chroma_off, out_total;   /* out_layout */
} avd_hevc_sizes;
void avd_hevc_sizes_of(const avd_hevc_facts *f, avd_hevc_sizes *z);

#ifdef __cplusplus
}
#endif
#endif
