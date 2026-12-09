// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_vdec.c - see agxumd_vdec.h */
#include <string.h>
#include "agxumd_vdec.h"
#include "agxumd_avd_job.h"

static uint64_t al(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

uint32_t agx_vdec_nv12_pitch(uint32_t width) { return (uint32_t)al(width, 64); }

/* the CbCr plane starts after align32(height) luma rows: a decoder that writes whole macroblock rows (1088 for 1080) stays out of it (AVD-WDDM.md 2.4, Q10) */
uint64_t agx_vdec_nv12_uv_offset(uint32_t pitch, uint32_t height) { return (uint64_t)pitch * al(height, 32); }

uint64_t agx_vdec_nv12_bytes(uint32_t pitch, uint32_t height) { return agx_vdec_nv12_uv_offset(pitch, height) + (uint64_t)pitch * (al(height, 32) / 2); }

/* D3D12_VIDEO_DECODE_PROFILE_H264 {1b81be68-a0c7-11d3-b984-00c04f2e73c5} and D3D12DDI_VIDEO_DECODE_BITSTREAM_ENCRYPTION_NONE {1b81bed0-...} as GUID bytes (Data1..3 little-endian) */
const uint8_t agx_vdec_guid_h264[16] = {0x68, 0xbe, 0x81, 0x1b, 0xc7, 0xa0, 0xd3, 0x11, 0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5};
const uint8_t agx_vdec_guid_noencrypt[16] = {0xd0, 0xbe, 0x81, 0x1b, 0xc7, 0xa0, 0xd3, 0x11, 0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5};

int agx_vdec_config_is_h264(const uint8_t profile[16], const uint8_t encryption[16], uint32_t interlace)
{
    static const uint8_t none[16] = {0};

    return memcmp(profile, agx_vdec_guid_h264, 16) == 0 && (memcmp(encryption, none, 16) == 0 || memcmp(encryption, agx_vdec_guid_noencrypt, 16) == 0) && interlace == 0;
}

int agx_vdec_layout_of(uint32_t width, uint32_t height, uint32_t max_dpb, agx_vdec_layout *l, const char **why)
{
    avd_h264_facts f;
    uint64_t o = 0;
    unsigned i;

    memset(l, 0, sizeof *l);
    if (width < AGX_VDEC_MIN_DIM || height < AGX_VDEC_MIN_DIM || width > AGX_VDEC_MAX_W || height > AGX_VDEC_MAX_H) {
        *why = "decode size outside 16..4096 x 16..2304";
        return -1;
    }
    if (max_dpb + 1 > AGX_VDEC_MAX_SLOTS) {
        *why = "MaxDecodePictureBufferCount above 32";
        return -1;
    }
    memset(&f, 0, sizeof f);
    f.wmb = (width + 15) / 16;
    f.hmb = (height + 15) / 16;
    f.chroma_format_idc = 1;
    (void)avd_h264_sizes_of(&f, &l->z);
    l->wmb = f.wmb;
    l->hmb = f.hmb;
    l->nslots = (max_dpb ? max_dpb : 16) + 1;
    for (i = 0; i < 4; i++) { l->off_tile[i] = o; o = al(o + l->z.pps_tile, AGX_VDEC_ALIGN); }
    l->off_work[0] = o; o = al(o + l->z.work0, AGX_VDEC_ALIGN);
    l->off_work[1] = o; o = al(o + l->z.work1, AGX_VDEC_ALIGN);
    l->off_work[2] = o; o = al(o + l->z.work2, AGX_VDEC_ALIGN);
    l->off_sps = o; o = al(o + l->z.sps_work, AGX_VDEC_ALIGN);
    l->slot_base = o;
    /* the reference store: the firmware writes its own (not the uncompressed '420v') layout (A4-002) and reads it back correctly; its size is not known
     * (risk R5), so the slot gives it twice the uncompressed size */
    l->ref_bytes = al((uint64_t)l->z.ref_total * 2, AGX_VDEC_ALIGN);
    l->off_coloc = 0;
    l->off_hdr_luma = al(l->z.coloc_mv, AGX_VDEC_ALIGN);
    l->off_hdr_chroma = al(l->off_hdr_luma + l->z.hdr_luma, AGX_VDEC_ALIGN);
    l->off_ref = al(l->off_hdr_chroma + l->z.hdr_chroma, AGX_VDEC_ALIGN);
    l->slot_bytes = al(l->off_ref + l->ref_bytes, AGX_VDEC_ALIGN);
    l->total = l->slot_base + l->slot_bytes * l->nslots;
    return 0;
}

static int flat_qm(const agx_dxva_qm_h264 *qm)
{
    unsigned i;

    if (!qm)
        return 1;
    for (i = 0; i < sizeof qm->bScalingLists4x4; i++)
        if (((const uint8_t *)qm->bScalingLists4x4)[i] != 16)
            return 0;
    for (i = 0; i < sizeof qm->bScalingLists8x8; i++)
        if (((const uint8_t *)qm->bScalingLists8x8)[i] != 16)
            return 0;
    return 1;
}

int agx_vdec_facts_from_dxva(const agx_dxva_pp_h264 *pp, const agx_dxva_qm_h264 *qm, avd_h264_facts *f, const char **why)
{
    memset(f, 0, sizeof *f);
    if (AGX_DXVA_PP_FIELD(pp) || AGX_DXVA_PP_MBAFF(pp) || !AGX_DXVA_PP_FMBS(pp)) { *why = "field pictures / MBAFF / frame_mbs_only 0: not supported by AVD"; return -1; }
    if (AGX_DXVA_PP_CF(pp) != 1) { *why = "chroma_format_idc other than 4:2:0 (the output is NV12)"; return -1; }
    if (pp->bit_depth_luma_minus8 || pp->bit_depth_chroma_minus8) { *why = "bit depth above 8 (P010 output is B6)"; return -1; }
    if (pp->num_slice_groups_minus1) { *why = "slice groups (FMO): not handled"; return -1; }
    if (!flat_qm(qm)) { *why = "a non-flat scaling matrix: not ported (h264_fp.py refuses it too)"; return -1; }
    f->wmb = (uint32_t)pp->wFrameWidthInMbsMinus1 + 1;
    f->hmb = (uint32_t)pp->wFrameHeightInMbsMinus1 + 1;
    f->chroma_format_idc = 1;
    f->separate_colour_plane = 0;
    f->transform_8x8 = (uint8_t)AGX_DXVA_PP_T8X8(pp);
    f->direct_8x8_inference = pp->direct_8x8_inference_flag;
    f->entropy = pp->entropy_coding_mode_flag;
    f->frame_mbs_only = 1;
    f->log2_max_frame_num = (uint8_t)(pp->log2_max_frame_num_minus4 + 4);
    f->poc_type = pp->pic_order_cnt_type;
    f->log2_max_poc_lsb = (uint8_t)(pp->log2_max_pic_order_cnt_lsb_minus4 + 4);
    f->delta_pic_order_always_zero = pp->delta_pic_order_always_zero_flag;
    f->bottom_field_pic_order = pp->pic_order_present_flag;
    f->redundant_pic_cnt_present = pp->redundant_pic_cnt_present_flag;
    f->weighted_pred = (uint8_t)AGX_DXVA_PP_WP(pp);
    f->weighted_bipred_idc = (uint8_t)AGX_DXVA_PP_WBIPRED(pp);
    f->deblocking_filter_control_present = pp->deblocking_filter_control_present_flag;
    f->num_ref_idx_l0_default = (uint8_t)(pp->num_ref_idx_l0_active_minus1 + 1);
    f->num_ref_idx_l1_default = (uint8_t)(pp->num_ref_idx_l1_active_minus1 + 1);
    f->pic_init_qp_minus26 = pp->pic_init_qp_minus26;
    f->chroma_qp_index_offset = pp->chroma_qp_index_offset;
    f->second_chroma_qp_index_offset = pp->second_chroma_qp_index_offset;
    f->max_num_ref_frames = pp->num_ref_frames;
    if (f->log2_max_frame_num > 16 || f->log2_max_poc_lsb > 16 || f->poc_type > 2) { *why = "log2_max_frame_num / log2_max_poc_lsb / poc type out of range"; return -1; }
    return 0;
}

/* the NAL of slice i: skips the start code (zero bytes, then 0x01) inside [loc, loc + bytes) */
static int slice_nal(const agx_vdec_frame_in *in, uint32_t i, const uint8_t **nal, uint32_t *nal_len, uint32_t *nal_off, const char **why)
{
    const agx_dxva_slice_h264_short *s = &in->sl[i];
    uint64_t p = s->BSNALunitDataLocation, end = (uint64_t)s->BSNALunitDataLocation + s->SliceBytesInBuffer;
    unsigned z = 0;

    if (end > in->bs_len || s->SliceBytesInBuffer < 4) { *why = "a slice lies outside the bitstream buffer"; return -1; }
    while (p < end && in->bs[p] == 0) { p++; z++; }
    if (p >= end || in->bs[p] != 1 || z < 2) { *why = "a slice does not start with a start code (short slice format: 00 00 01 + NAL)"; return -1; }
    p++;
    *nal = in->bs + p;
    *nal_len = (uint32_t)(end - p);
    *nal_off = (uint32_t)p;
    return 0;
}

typedef struct vctx { const agx_vdec_heap *h; const agx_vdec_frame_in *in; const agx_vdec_frame *fr; } vctx;

static uint64_t agx_vdec_op_buf(void *u, unsigned buf, unsigned idx)
{
    const vctx *c = (const vctx *)u;

    return agx_vdec_buf_va(c->h, c->in, buf, idx);
}

static uint64_t agx_vdec_op_add(void *u, unsigned add, unsigned idx)
{
    const vctx *c = (const vctx *)u;

    return agx_vdec_addend(c->h, c->in, c->fr, add, idx);
}

static int build(agx_vdec_heap *h, const agx_vdec_frame_in *in, agx_vdec_frame *fr, int with_va, const char **why)
{
    const agx_dxva_pp_h264 *pp = in->pp;
    avd_h264_pic *pic = &fr->pic;
    uint32_t i, busy = 0, cur = 0;
    uint32_t nconceal = 0;

    memset(fr, 0, offsetof(agx_vdec_frame, fp));
    fr->concealed = 0;                   /* behind fp, so not cleared above: the caller counts it per frame */
    fr->fp.nslices = 0;
    if (!pp || !in->sl || in->nsl == 0 || !in->bs) { *why = "no picture parameters, slice control or bitstream"; return -1; }
    if (in->nsl > AVD_H264_MAX_SLICES) { *why = "more than 60 slices in one picture (the 64 KiB job; the overflow path is not built)"; return -1; }
    if (agx_vdec_facts_from_dxva(pp, in->qm, &fr->f, why) != 0)
        return -1;
    if (fr->f.wmb > h->l.wmb || fr->f.hmb > h->l.hmb) { *why = "the picture is larger than the decoder heap"; return -1; }
    if ((uint64_t)fr->f.wmb * 16 > (uint64_t)in->out_pitch || fr->f.wmb * 16 > al(in->out_width, 16) || fr->f.hmb * 16 > al(in->out_height, 32)) {
        *why = "the output texture is smaller than the coded picture";
        return -1;
    }
    if ((in->out_pitch & 63) || (in->out_chroma_off & 63) || (in->out_va & 63) || in->out_pitch > 0x3ffc0) { *why = "output pitch / plane not 64-byte aligned or pitch above 256 KiB"; return -1; }
    /* slices */
    for (i = 0; i < in->nsl; i++) {
        const uint8_t *nal;
        uint32_t nal_len, nal_off;

        if (slice_nal(in, i, &nal, &nal_len, &nal_off, why) != 0)
            return -1;
        if (avd_h264_parse_slice(&fr->f, nal, nal_len, &fr->sl[i], why) != 0)
            return -1;
        if (fr->sl[i].first_mb >= fr->f.wmb * fr->f.hmb) { *why = "first_mb_in_slice outside the picture"; return -1; }
        if (i && fr->sl[i].first_mb <= fr->sl[i - 1].first_mb) { *why = "slices out of order (ASO): not handled"; return -1; }
        fr->slice_off[i] = (uint64_t)nal_off + fr->sl[i].data_start;
    }
    if (fr->sl[0].first_mb != 0) { *why = "the first slice does not start at macroblock 0 (lost slices)"; return -1; }
    pic->idr = fr->sl[0].nal_type == 5;
    pic->poc = pp->CurrFieldOrderCnt[0] < pp->CurrFieldOrderCnt[1] ? pp->CurrFieldOrderCnt[0] : pp->CurrFieldOrderCnt[1];
    pic->frame_num = fr->sl[0].frame_num;
    /* the DPB: DXVA's marked reference frames -> companion slots (design 2.3 step 3) */
    if (!pic->idr) {
        for (i = 0; i < 16; i++) {
            const uint8_t e = pp->RefFrameList[i].b;
            const unsigned used = (pp->UsedForReferenceFlags >> (2 * i)) & 3u;
            avd_h264_ref *r;
            uint32_t idx, s;

            if (e == 0xff || used == 0 || ((pp->NonExistingFrameFlags >> i) & 1u))
                continue;
            if (used != 3) { *why = "a field reference (UsedForReferenceFlags != 3)"; return -1; }
            idx = e & 0x7fu;
            if (idx >= in->nref_tex || !in->ref_res_id) { *why = "a RefFrameList index outside ReferenceFrames"; return -1; }
            for (s = 0; s < h->l.nslots; s++)
                if (h->slot[s].bound && h->slot[s].res_id == in->ref_res_id[idx] && h->slot[s].subres == (in->ref_subres ? in->ref_subres[idx] : 0))
                    break;
            if (s == h->l.nslots) {          /* never decoded here: a free slot stands in (concealment), taken below */
                s = 0x80000000u | nconceal++;
            } else {
                busy |= 1u << s;
            }
            if (pic->nref == AVD_H264_MAX_REFS) { *why = "more than 16 references"; return -1; }
            r = &pic->refs[pic->nref++];
            r->slot = s;
            r->poc = pp->FieldOrderCntList[i][0] < pp->FieldOrderCntList[i][1] ? pp->FieldOrderCntList[i][0] : pp->FieldOrderCntList[i][1];
            r->frame_num = pp->FrameNumList[i];
            r->lt = (uint8_t)(e >> 7);
            r->col_intra = (s & 0x80000000u) ? 0 : h->slot[s].col_intra;
            r->order = (s & 0x80000000u) ? 0 : h->slot[s].order;
        }
    }
    for (i = 0; i < pic->nref; i++) {           /* concealed references: the lowest free slots, oldest decoding order */
        avd_h264_ref *r = &pic->refs[i];

        if (r->slot & 0x80000000u) {
            uint32_t s;

            for (s = 0; s < h->l.nslots && (busy >> s) & 1u; s++)
                ;
            if (s == h->l.nslots) { *why = "no free slot for a reference that was never decoded here"; return -1; }
            busy |= 1u << s;
            r->slot = s;
            fr->concealed = 1;
        }
    }
    avd_h264_sort_refs(pic);
    /* the output slot: the lowest slot no reference holds (h264_fp.pick_slot) */
    for (cur = 0; cur < h->l.nslots && (busy >> cur) & 1u; cur++)
        ;
    if (cur == h->l.nslots) { *why = "no free decoder-heap slot (MaxDecodePictureBufferCount too small)"; return -1; }
    pic->cur_slot = cur;
    if (avd_h264_lists(&fr->f, pic, fr->sl, in->nsl, why) != 0)
        return -1;
    if (avd_h264_build_fp(&fr->f, fr->sl, in->nsl, pic, &fr->fp, why) != 0)
        return -1;
    if (with_va) {
        vctx u = {h, in, fr};
        avd_va_ops ops = {&u, agx_vdec_op_buf, agx_vdec_op_add};

        avd_fp_resolve(&fr->fp, &ops);
        /* the output strides are the texture's (the plugin's ctx+8 "surface strides" path), not getSWRStride of the coded width */
        {
            uint8_t *p260 = fr->fp.head + 0x260;
            const uint32_t ys = (in->out_pitch >> 6 & 0xfff) << 6, cs = (in->out_pitch >> 6 & 0x1fff) << 6;

            p260[0] = (uint8_t)ys; p260[1] = (uint8_t)(ys >> 8); p260[2] = (uint8_t)(ys >> 16); p260[3] = (uint8_t)(ys >> 24);
            p260[4] = (uint8_t)cs; p260[5] = (uint8_t)(cs >> 8); p260[6] = (uint8_t)(cs >> 16); p260[7] = (uint8_t)(cs >> 24);
        }
    }
    /* commit: unbind any slot holding this output, bind the chosen slot */
    for (i = 0; i < h->l.nslots; i++)
        if (h->slot[i].bound && h->slot[i].res_id == in->out_res_id && h->slot[i].subres == in->out_subres)
            h->slot[i].bound = 0;
    h->slot[cur].bound = 1;
    h->slot[cur].res_id = in->out_res_id;
    h->slot[cur].subres = in->out_subres;
    h->slot[cur].order = ++h->next_order;
    h->slot[cur].col_intra = (uint8_t)(!pic->idr && pic->nref == 0);
    h->frames++;
    return 0;
}

uint64_t agx_vdec_buf_va(const agx_vdec_heap *h, const agx_vdec_frame_in *in, unsigned buf, unsigned idx)
{
    const agx_vdec_layout *l = &h->l;
    const uint64_t slot = h->va + l->slot_base + (uint64_t)idx * l->slot_bytes;

    switch (buf) {
    case AVD_BUF_VP_FIFO: return 0;                                   /* kernel-owned: the KMD writes fp 0x5c.. / 0x268.. (design D4) */
    case AVD_BUF_PPS_TILE: return idx < 4 ? h->va + l->off_tile[idx] : 0;
    case AVD_BUF_WORK: return idx < 3 ? h->va + l->off_work[idx] : 0;
    case AVD_BUF_SPS_WORK: return h->va + l->off_sps;
    case AVD_BUF_COLOC_MV: return idx < l->nslots ? slot + l->off_coloc : 0;
    case AVD_BUF_HDR_LUMA: return idx < l->nslots ? slot + l->off_hdr_luma : 0;
    case AVD_BUF_HDR_CHROMA: return idx < l->nslots ? slot + l->off_hdr_chroma : 0;
    case AVD_BUF_REF_PIC: return idx < l->nslots ? slot + l->off_ref : 0;
    case AVD_BUF_OUT: return in->out_va;
    case AVD_BUF_BITSTREAM: return in->bs_va;
    default: return 0;
    }
}

uint64_t agx_vdec_addend(const agx_vdec_heap *h, const agx_vdec_frame_in *in, const agx_vdec_frame *fr, unsigned add, unsigned idx)
{
    switch (add) {
    case AVD_ADD_REF_CHROMA: return h->l.z.ref_chroma_off;
    case AVD_ADD_OUT_CHROMA: return in->out_chroma_off;
    case AVD_ADD_SLICE: return idx < AVD_H264_MAX_SLICES ? fr->slice_off[idx] : 0;
    default: return 0;
    }
}

int agx_vdec_h264_frame(agx_vdec_heap *h, const agx_vdec_frame_in *in, agx_vdec_frame *fr, const char **why)
{
    const int rc = build(h, in, fr, 1, why);

    if (rc != 0)
        h->refused++;
    return rc;
}

int agx_vdec_h264_frame_nopatch(agx_vdec_heap *h, const agx_vdec_frame_in *in, agx_vdec_frame *fr, const char **why)
{
    const int rc = build(h, in, fr, 0, why);

    if (rc != 0)
        h->refused++;
    return rc;
}

uint32_t agx_vdec_nop_job(uint8_t *out, uint32_t cap)
{
    struct agx_avd_job j;

    if (cap < sizeof j)
        return 0;
    memset(&j, 0, sizeof j);
    j.magic = AGX_AVD_JOB_MAGIC;
    j.version = AGX_AVD_JOB_VERSION;
    j.size = sizeof j;
    j.codec = AGX_AVD_CODEC_NOP;
    memcpy(out, &j, sizeof j);
    return sizeof j;
}

/* AVD.md "B1 node-1 submit format": agx_avd_job + agx_avd_h264 + ranges + fp head + slice records + work units. One AFTER range on the output: this UMD's
 * copies out of a texture run on the CPU (agx_front_execute), so a readback of the decode output reads what AVD wrote through the CPU caches */
int agx_vdec_h264_job(const agx_vdec_frame *fr, const agx_vdec_frame_in *in, uint32_t flags, uint64_t status_va, uint64_t cookie, uint8_t *out, uint32_t cap, uint32_t *len,
                      const char **why)
{
    struct agx_avd_job j;
    struct agx_avd_h264 b;
    struct agx_avd_range r;
    const uint32_t n = fr->fp.nslices, nr = in->out_len ? 1u : 0u;
    const uint32_t srec = n * AVD_FP_SLICE_STRIDE, wus = n * AVD_FP_WORK_STRIDE;
    const uint32_t total = AGX_AVD_H264_BYTES(nr, n, n);
    uint32_t o = 0;

    if (total > cap || total > AGX_AVD_JOB_PRIV_MAX) { *why = "the job is larger than the node-1 private data (64 KiB)"; return -1; }
    if (in->bs_len == 0 || in->bs_len > AGX_AVD_BS_MAX) { *why = "bitstream size outside 1 byte .. 64 MiB"; return -1; }
    if (in->out_len > AGX_AVD_RANGE_BYTES_MAX) { *why = "output larger than 256 MiB"; return -1; }
    if ((status_va & 7) || (status_va && (status_va & 0xfff) > 0x1000 - sizeof(struct agx_avd_status))) { *why = "status record not 8-aligned or crossing a 4 KiB page"; return -1; }
    memset(&j, 0, sizeof j);
    memset(&b, 0, sizeof b);
    j.magic = AGX_AVD_JOB_MAGIC;
    j.version = AGX_AVD_JOB_VERSION;
    j.size = total;
    j.codec = AGX_AVD_CODEC_H264;
    j.flags = flags;
    b.head_bytes = AGX_AVD_H264_HEAD;
    b.n_slices = n;
    b.n_wu = n;
    b.n_ranges = nr;
    b.bs_va = in->bs_va;
    b.bs_bytes = (uint32_t)in->bs_len;
    b.status_va = status_va;
    b.cookie = cookie;
    memcpy(out + o, &j, sizeof j); o += sizeof j;
    memcpy(out + o, &b, sizeof b); o += sizeof b;
    if (nr) {
        r.va = in->out_va;
        r.bytes = (uint32_t)in->out_len;
        r.flags = AGX_AVD_RANGE_AFTER;
        memcpy(out + o, &r, sizeof r); o += sizeof r;
    }
    memcpy(out + o, fr->fp.head, AGX_AVD_H264_HEAD + srec); o += AGX_AVD_H264_HEAD + srec;
    memcpy(out + o, fr->fp.wu, wus); o += wus;
    *len = o;
    return 0;
}
