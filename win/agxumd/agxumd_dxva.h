// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_dxva.h - the DXVA H.264 buffers as the D3D12 video decode DDI hands them (PICTURE_PARAMETERS, INVERSE_QUANTIZATION_MATRIX, SLICE_CONTROL):
 * byte-exact copies of DXVA_PicParams_H264 / DXVA_Qmatrix_H264 / DXVA_Slice_H264_Short of the Windows SDK 10.0.28000 dxva.h (#pragma pack 1), without
 * the Windows types, so the portable decode layer (agxumd_vdec.c) and the host test build anywhere. agxumd_ddi_video.c static-asserts the sizes and the
 * key offsets against dxva.h itself. */
#ifndef AGXUMD_DXVA_H
#define AGXUMD_DXVA_H

#include <stdint.h>
#include <stddef.h>

#pragma pack(push, 1)
typedef struct agx_dxva_picentry { uint8_t b; } agx_dxva_picentry;   /* bits 0-6 Index7Bits, bit 7 AssociatedFlag; 0xff = unused */

typedef struct agx_dxva_pp_h264 {
    uint16_t wFrameWidthInMbsMinus1;
    uint16_t wFrameHeightInMbsMinus1;
    agx_dxva_picentry CurrPic;
    uint8_t num_ref_frames;
    uint16_t wBitFields;        /* bit 0 field_pic_flag, 1 MbaffFrameFlag, 2 residual_colour_transform_flag, 3 sp_for_switch_flag, 4-5 chroma_format_idc, 6 RefPicFlag,
                                   7 constrained_intra_pred_flag, 8 weighted_pred_flag, 9-10 weighted_bipred_idc, 11 MbsConsecutiveFlag, 12 frame_mbs_only_flag,
                                   13 transform_8x8_mode_flag, 14 MinLumaBipredSize8x8Flag, 15 IntraPicFlag */
    uint8_t bit_depth_luma_minus8;
    uint8_t bit_depth_chroma_minus8;
    uint16_t Reserved16Bits;
    uint32_t StatusReportFeedbackNumber;
    agx_dxva_picentry RefFrameList[16];
    int32_t CurrFieldOrderCnt[2];
    int32_t FieldOrderCntList[16][2];
    int8_t pic_init_qs_minus26;
    int8_t chroma_qp_index_offset;
    int8_t second_chroma_qp_index_offset;
    uint8_t ContinuationFlag;
    int8_t pic_init_qp_minus26;
    uint8_t num_ref_idx_l0_active_minus1;
    uint8_t num_ref_idx_l1_active_minus1;
    uint8_t Reserved8BitsA;
    uint16_t FrameNumList[16];
    uint32_t UsedForReferenceFlags;
    uint16_t NonExistingFrameFlags;
    uint16_t frame_num;
    uint8_t log2_max_frame_num_minus4;
    uint8_t pic_order_cnt_type;
    uint8_t log2_max_pic_order_cnt_lsb_minus4;
    uint8_t delta_pic_order_always_zero_flag;
    uint8_t direct_8x8_inference_flag;
    uint8_t entropy_coding_mode_flag;
    uint8_t pic_order_present_flag;
    uint8_t num_slice_groups_minus1;
    uint8_t slice_group_map_type;
    uint8_t deblocking_filter_control_present_flag;
    uint8_t redundant_pic_cnt_present_flag;
    uint8_t Reserved8BitsB;
    uint16_t slice_group_change_rate_minus1;
    uint8_t SliceGroupMap[810];
} agx_dxva_pp_h264;

typedef struct agx_dxva_qm_h264 {
    uint8_t bScalingLists4x4[6][16];
    uint8_t bScalingLists8x8[2][64];
} agx_dxva_qm_h264;

typedef struct agx_dxva_slice_h264_short {
    uint32_t BSNALunitDataLocation;
    uint32_t SliceBytesInBuffer;
    uint16_t wBadSliceChopping;
} agx_dxva_slice_h264_short;
#pragma pack(pop)

#define AGX_DXVA_PP_H264_SIZE 1040u
#define AGX_DXVA_QM_H264_SIZE 224u
#define AGX_DXVA_SLICE_SHORT_SIZE 10u
typedef char agx_dxva_pp_size_ok[sizeof(agx_dxva_pp_h264) == AGX_DXVA_PP_H264_SIZE ? 1 : -1];
typedef char agx_dxva_qm_size_ok[sizeof(agx_dxva_qm_h264) == AGX_DXVA_QM_H264_SIZE ? 1 : -1];
typedef char agx_dxva_sl_size_ok[sizeof(agx_dxva_slice_h264_short) == AGX_DXVA_SLICE_SHORT_SIZE ? 1 : -1];
typedef char agx_dxva_pp_off_ok[offsetof(agx_dxva_pp_h264, FrameNumList) == 0xb0 && offsetof(agx_dxva_pp_h264, SliceGroupMap) == 0xe6 ? 1 : -1];

#define AGX_DXVA_PP_FIELD(pp)   ((pp)->wBitFields & 1u)
#define AGX_DXVA_PP_MBAFF(pp)   (((pp)->wBitFields >> 1) & 1u)
#define AGX_DXVA_PP_CF(pp)      (((pp)->wBitFields >> 4) & 3u)
#define AGX_DXVA_PP_REFPIC(pp)  (((pp)->wBitFields >> 6) & 1u)
#define AGX_DXVA_PP_WP(pp)      (((pp)->wBitFields >> 8) & 1u)
#define AGX_DXVA_PP_WBIPRED(pp) (((pp)->wBitFields >> 9) & 3u)
#define AGX_DXVA_PP_FMBS(pp)    (((pp)->wBitFields >> 12) & 1u)
#define AGX_DXVA_PP_T8X8(pp)    (((pp)->wBitFields >> 13) & 1u)

#endif
