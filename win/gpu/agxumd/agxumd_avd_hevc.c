// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_avd_hevc.c - the C port of tests/agxumd_host/tools/avd/hevc_fp.py (see agxumd_avd_hevc.h). Function names follow the Python ones; the order of the writes and of the
 * patches is the Python order, so that the host test can compare the patch list as a sequence. */
#include <string.h>
#include <stdio.h>
#include "agxumd_avd_hevc.h"

#define M32 0xffffffffu
#define NAL_BLA_W_LP 16u
#define NAL_IDR_W_RADL 19u
#define NAL_IDR_N_LP 20u
#define B_SLICE 0u
#define P_SLICE 1u
#define I_SLICE 2u
#define M42 0x3ffffffffffull

static unsigned clog2(uint32_t n)
{
    unsigned b = 0;

    if (n <= 1)
        return 0;
    for (n -= 1; n; n >>= 1)
        b++;
    return b;
}

static uint32_t a64(uint32_t v) { return (v + 0x3fu) & ~0x3fu; }

/* ---------------------------------------------------------------- DXVA -> facts */
static unsigned bits_of(uint32_t w, unsigned lo, unsigned n) { return (w >> lo) & ((1u << n) - 1u); }

int avd_hevc_facts_from_dxva(const agx_dxva_pp_hevc *pp, avd_hevc_facts *f, const char **why)
{
    const uint32_t c = pp->coding, s = pp->setting;
    const unsigned fm = pp->format;
    uint32_t min_cb;

    memset(f, 0, sizeof *f);
    f->chroma_format_idc = (uint8_t)bits_of(fm, AGX_HEVC_F_CHROMA, 2);
    f->separate_colour_plane = (uint8_t)bits_of(fm, AGX_HEVC_F_SEPARATE, 1);
    f->bd_luma_m8 = (uint8_t)bits_of(fm, AGX_HEVC_F_BD_LUMA, 3);
    f->bd_chroma_m8 = (uint8_t)bits_of(fm, AGX_HEVC_F_BD_CHROMA, 3);
    f->log2_max_poc_lsb = (uint8_t)(bits_of(fm, AGX_HEVC_F_LOG2_POC_LSB, 4) + 4);
    if (bits_of(c, AGX_HEVC_C_SCALING, 1)) { *why = "scaling lists not supported"; return -1; }
    if (f->separate_colour_plane) { *why = "separate colour planes not supported"; return -1; }
    if (f->chroma_format_idc != 1) { *why = "only 4:2:0 supported"; return -1; }
    if (f->bd_luma_m8 != 0 || f->bd_chroma_m8 != 0) { *why = "only 8-bit supported"; return -1; }
    if (bits_of(s, AGX_HEVC_S_TILES, 1)) { *why = "tiles not supported"; return -1; }
    f->log2_min_cb_m3 = pp->log2_min_luma_coding_block_size_minus3;
    f->log2_diff_cb = pp->log2_diff_max_min_luma_coding_block_size;
    f->log2_min_tb_m2 = pp->log2_min_transform_block_size_minus2;
    f->log2_diff_tb = pp->log2_diff_max_min_transform_block_size;
    if (f->log2_min_cb_m3 > 3 || f->log2_diff_cb > 3) { *why = "CTB size must be 16, 32 or 64"; return -1; }
    min_cb = (uint32_t)f->log2_min_cb_m3 + 3u;
    f->ctb_log2 = (uint8_t)(min_cb + f->log2_diff_cb);
    if (f->ctb_log2 < 4 || f->ctb_log2 > 6) { *why = "CTB size must be 16, 32 or 64"; return -1; }
    f->ctb = 1u << f->ctb_log2;
    f->width = (uint32_t)pp->PicWidthInMinCbsY << min_cb;
    f->height = (uint32_t)pp->PicHeightInMinCbsY << min_cb;
    if (f->width < 16 || f->height < 16 || f->width > 8192 || f->height > 4352) { *why = "picture size out of range"; return -1; }
    f->wc = (f->width + f->ctb - 1) >> f->ctb_log2;
    f->hc = (f->height + f->ctb - 1) >> f->ctb_log2;
    f->max_th_inter = pp->max_transform_hierarchy_depth_inter;
    f->max_th_intra = pp->max_transform_hierarchy_depth_intra;
    f->amp = (uint8_t)bits_of(c, AGX_HEVC_C_AMP, 1);
    f->sao = (uint8_t)bits_of(c, AGX_HEVC_C_SAO, 1);
    f->pcm = (uint8_t)bits_of(c, AGX_HEVC_C_PCM, 1);
    if (f->pcm) {   /* hevc_fp: the pcm fields are 0 without pcm */
        f->pcm_bd_luma_m1 = (uint8_t)bits_of(c, AGX_HEVC_C_PCM_BD_LUMA, 4);
        f->pcm_bd_chroma_m1 = (uint8_t)bits_of(c, AGX_HEVC_C_PCM_BD_CHROMA, 4);
        f->log2_min_pcm_m3 = (uint8_t)bits_of(c, AGX_HEVC_C_PCM_LOG2_MIN, 2);
        f->log2_diff_pcm = (uint8_t)bits_of(c, AGX_HEVC_C_PCM_LOG2_DIFF, 2);
        f->pcm_lf_disabled = (uint8_t)bits_of(c, AGX_HEVC_C_PCM_LF_DISABLED, 1);
    }
    f->num_st_rps = pp->num_short_term_ref_pic_sets;
    if (f->num_st_rps > 64) { *why = "too many st_ref_pic_sets"; return -1; }
    f->long_term_refs = (uint8_t)bits_of(c, AGX_HEVC_C_LONG_TERM, 1);
    f->num_lt_sps = f->long_term_refs ? pp->num_long_term_ref_pics_sps : 0;
    f->tmvp = (uint8_t)bits_of(c, AGX_HEVC_C_TMVP, 1);
    f->strong_intra = (uint8_t)bits_of(c, AGX_HEVC_C_STRONG_INTRA, 1);
    f->dependent_slices = (uint8_t)bits_of(c, AGX_HEVC_C_DEPENDENT_SLICES, 1);
    f->output_flag_present = (uint8_t)bits_of(c, AGX_HEVC_C_OUTPUT_FLAG, 1);
    f->extra_bits = (uint8_t)bits_of(c, AGX_HEVC_C_EXTRA_BITS, 3);
    f->sdh = (uint8_t)bits_of(c, AGX_HEVC_C_SDH, 1);
    f->cabac_init_present = (uint8_t)bits_of(c, AGX_HEVC_C_CABAC_INIT, 1);
    f->num_ref_l0_def = (uint8_t)(pp->num_ref_idx_l0_default_active_minus1 + 1u);
    f->num_ref_l1_def = (uint8_t)(pp->num_ref_idx_l1_default_active_minus1 + 1u);
    f->init_qp_m26 = pp->init_qp_minus26;
    f->cip = (uint8_t)bits_of(s, AGX_HEVC_S_CIP, 1);
    f->transform_skip = (uint8_t)bits_of(s, AGX_HEVC_S_TSKIP, 1);
    f->cu_qp_delta = (uint8_t)bits_of(s, AGX_HEVC_S_CU_QP_DELTA, 1);
    f->diff_cu_qp_delta_depth = f->cu_qp_delta ? pp->diff_cu_qp_delta_depth : 0;
    f->slice_chroma_qp_offsets = (uint8_t)bits_of(s, AGX_HEVC_S_SLICE_CHROMA_QP, 1);
    f->weighted_pred = (uint8_t)bits_of(s, AGX_HEVC_S_WP, 1);
    f->weighted_bipred = (uint8_t)bits_of(s, AGX_HEVC_S_WBP, 1);
    f->transquant_bypass = (uint8_t)bits_of(s, AGX_HEVC_S_TQBYPASS, 1);
    f->wpp = (uint8_t)bits_of(s, AGX_HEVC_S_WPP, 1);
    f->cb_qp_offset = pp->pps_cb_qp_offset;
    f->cr_qp_offset = pp->pps_cr_qp_offset;
    f->lf_across_slices = (uint8_t)bits_of(s, AGX_HEVC_S_LF_SLICES, 1);
    f->dbf_override_enabled = (uint8_t)bits_of(s, AGX_HEVC_S_DBF_OVERRIDE, 1);
    f->dbf_disabled = (uint8_t)bits_of(s, AGX_HEVC_S_DBF_DISABLED, 1);
    f->beta = f->dbf_disabled ? 0 : pp->pps_beta_offset_div2;   /* hevc_fp: beta / tc are 0 when the PPS disables the filter */
    f->tc = f->dbf_disabled ? 0 : pp->pps_tc_offset_div2;
    f->lists_mod = (uint8_t)bits_of(s, AGX_HEVC_S_LISTS_MOD, 1);
    f->log2_pml_m2 = pp->log2_parallel_merge_level_minus2;
    f->slice_hdr_ext = (uint8_t)bits_of(s, AGX_HEVC_S_HDR_EXT, 1);
    f->st_bits = pp->wNumBitsForShortTermRPSInSlice;
    f->num_delta_pocs = pp->ucNumDeltaPocsOfRefRpsIdx;
    return 0;
}

int avd_hevc_pic_from_dxva(const agx_dxva_pp_hevc *pp, avd_hevc_surf_fn map, void *user, avd_hevc_pic *pic, const char **why)
{
    unsigned i, k;
    avd_hevc_surf sf;
    const uint8_t *sets[3];
    uint8_t *cnt[3];
    uint8_t *dst[3];

    memset(pic, 0, sizeof *pic);
    pic->poc = pp->CurrPicOrderCntVal;
    pic->irap = (uint8_t)bits_of(pp->setting, AGX_HEVC_S_IRAP, 1);
    pic->idr = (uint8_t)bits_of(pp->setting, AGX_HEVC_S_IDR, 1);
    pic->intra = (uint8_t)bits_of(pp->setting, AGX_HEVC_S_INTRA, 1);
    if (pp->CurrPic == 0xff || map(user, pp->CurrPic & 0x7fu, &sf) != 0) { *why = "CurrPic is not a known surface"; return -1; }
    if (sf.slot >= AVD_HEVC_SLOTS) { *why = "slot out of range"; return -1; }
    pic->cur_slot = sf.slot;
    for (i = 0; i < AVD_HEVC_DPB; i++) {
        if (pp->RefPicList[i] == 0xff)
            continue;
        if (map(user, pp->RefPicList[i] & 0x7fu, &sf) != 0) { *why = "RefPicList names an unknown surface"; return -1; }
        if (sf.slot >= AVD_HEVC_SLOTS) { *why = "slot out of range"; return -1; }
        if (sf.slot == pic->cur_slot) { *why = "a reference picture shares the current picture's slot"; return -1; }
        pic->dpb[i].valid = 1;
        pic->dpb[i].lt = (uint8_t)(pp->RefPicList[i] >> 7);
        pic->dpb[i].irap = sf.irap;
        pic->dpb[i].slot = sf.slot;
        pic->dpb[i].poc = pp->PicOrderCntValList[i];
        for (k = 0; k < i; k++)
            if (pic->dpb[k].valid && pic->dpb[k].slot == sf.slot) { *why = "two RefPicList entries share a slot"; return -1; }
    }
    sets[0] = pp->RefPicSetStCurrBefore; sets[1] = pp->RefPicSetStCurrAfter; sets[2] = pp->RefPicSetLtCurr;
    cnt[0] = &pic->n_before; cnt[1] = &pic->n_after; cnt[2] = &pic->n_lt;
    dst[0] = pic->before; dst[1] = pic->after; dst[2] = pic->lt_curr;
    for (k = 0; k < 3; k++)
        for (i = 0; i < 8; i++) {
            if (sets[k][i] == 0xff)
                continue;
            if (sets[k][i] >= AVD_HEVC_DPB || !pic->dpb[sets[k][i]].valid) { *why = "RPS entry names no RefPicList picture"; return -1; }
            dst[k][(*cnt[k])++] = sets[k][i];
        }
    return 0;
}

int avd_hevc_find_nal(const uint8_t *bs, size_t bs_len, const agx_dxva_slice_hevc_short *s, size_t *nal_off, size_t *nal_len, const char **why)
{
    uint64_t p = s->BSNALunitDataLocation, end = (uint64_t)s->BSNALunitDataLocation + s->SliceBytesInBuffer;
    unsigned z = 0;

    if (end > bs_len || s->SliceBytesInBuffer < 4) { *why = "a slice lies outside the bitstream buffer"; return -1; }
    while (p < end && bs[p] == 0) { p++; z++; }
    if (p >= end || bs[p] != 1 || z < 2) { *why = "a slice does not start with a start code (short slice format: 00 00 01 + NAL)"; return -1; }
    p++;
    while (end > p && bs[end - 1] == 0)
        end--;
    if (end - p < 3) { *why = "empty slice NAL"; return -1; }
    *nal_off = (size_t)p;
    *nal_len = (size_t)(end - p);
    return 0;
}

/* ---------------------------------------------------------------- bits (RBSP read straight from the NAL, emulation-prevention bytes skipped) */
typedef struct br {
    const uint8_t *nal;
    size_t len, pos, cur_idx;
    unsigned zeros, nbits;
    uint8_t cur;
    int bad;
} br;

static int fetch(br *r)
{
    while (r->pos < r->len) {
        const uint8_t c = r->nal[r->pos];
        const size_t i = r->pos++;

        if (r->zeros >= 2 && c == 3) {
            r->zeros = 0;
            continue;
        }
        r->zeros = c == 0 ? r->zeros + 1 : 0;
        r->cur = c;
        r->cur_idx = i;
        r->nbits = 8;
        return 1;
    }
    return 0;
}

static uint32_t bu(br *r, unsigned n)
{
    uint32_t v = 0;

    while (n--) {
        if (r->bad)
            return 0;
        if (r->nbits == 0 && !fetch(r)) {
            r->bad = 1;
            return 0;
        }
        r->nbits--;
        v = (v << 1) | (uint32_t)((r->cur >> r->nbits) & 1u);
    }
    return v;
}

static void bskip(br *r, uint32_t n)
{
    while (n-- && !r->bad)
        (void)bu(r, 1);
}

static uint32_t bue(br *r)
{
    unsigned z = 0;

    while (bu(r, 1) == 0) {
        if (r->bad || ++z >= 32) {
            r->bad = 1;
            return 0;
        }
    }
    return (uint32_t)(((1ull << z) - 1) + bu(r, z));
}

static int32_t bse(br *r)
{
    const uint32_t k = bue(r);

    return (k & 1) ? (int32_t)((k + 1) / 2) : -(int32_t)(k / 2);
}

/* ---------------------------------------------------------------- reference lists (8.3.4, hevc_fp.Seq._lists) */
static int make_lists(const avd_hevc_pic *pic, avd_hevc_slice *s, const char **why)
{
    unsigned lx, i;
    const unsigned ncur = (unsigned)pic->n_before + pic->n_after + pic->n_lt;

    if (ncur == 0) { *why = "no current references for a P/B slice"; return -1; }
    s->nlist[0] = s->nlist[1] = 0;
    for (lx = 0; lx < 2; lx++) {
        uint8_t order[24], temp[AVD_HEVC_MAX_REFIDX + 16];
        const uint8_t *g[3];
        unsigned gn[3], n, tlen, k = 0, gi;

        if (lx == 1 && s->slice_type != B_SLICE)
            break;
        n = s->num_ref[lx];
        if (lx == 0) { g[0] = pic->before; gn[0] = pic->n_before; g[1] = pic->after; gn[1] = pic->n_after; }
        else         { g[0] = pic->after; gn[0] = pic->n_after; g[1] = pic->before; gn[1] = pic->n_before; }
        g[2] = pic->lt_curr; gn[2] = pic->n_lt;
        for (gi = 0; gi < 3; gi++)
            for (i = 0; i < gn[gi]; i++)
                order[k++] = g[gi][i];
        tlen = n > ncur ? n : ncur;
        for (i = 0; i < tlen; i++)
            temp[i] = order[i % ncur];
        for (i = 0; i < n; i++) {
            const unsigned e = s->has_mod[lx] ? s->mod[lx][i] : i;

            if (e >= tlen) { *why = "list_entry out of range"; return -1; }
            s->list[lx][i] = temp[e];
        }
        s->nlist[lx] = (uint8_t)n;
    }
    return 0;
}

/* ---------------------------------------------------------------- slice header (7.3.6) */
static int pred_weight_table(br *b, avd_hevc_slice *h, const avd_hevc_pic *pic)
{
    unsigned lx, i, c;

    h->luma_log2 = (int32_t)bue(b);
    h->chroma_log2 = h->luma_log2 + bse(b);
    for (lx = 0; lx < (h->slice_type == B_SLICE ? 2u : 1u); lx++) {
        const unsigned n = h->num_ref[lx];
        uint8_t lf[AVD_HEVC_MAX_REFIDX], cf[AVD_HEVC_MAX_REFIDX];

        for (i = 0; i < n; i++)
            lf[i] = pic->dpb[h->list[lx][i]].poc == pic->poc ? 0 : (uint8_t)bu(b, 1);
        for (i = 0; i < n; i++)
            cf[i] = pic->dpb[h->list[lx][i]].poc == pic->poc ? 0 : (uint8_t)bu(b, 1);
        for (i = 0; i < n; i++) {
            avd_hevc_wt *w = &h->wt[lx][i];

            memset(w, 0, sizeof *w);
            w->lflag = lf[i]; w->cflag = cf[i];
            if (lf[i]) { w->lw = bse(b); w->lo = bse(b); }
            if (cf[i])
                for (c = 0; c < 2; c++) { w->cw[c] = bse(b); w->co[c] = bse(b); }
        }
    }
    return b->bad ? -1 : 0;
}

int avd_hevc_parse_slice(const avd_hevc_facts *f, const avd_hevc_pic *pic, const uint8_t *nal, size_t len, const avd_hevc_slice *prev_independent,
                         avd_hevc_slice *s, const char **why)
{
    br b;
    avd_hevc_slice *h = s;
    unsigned t, i;
    uint32_t addr_n;

    memset(h, 0, sizeof *h);
    if (len < 3) { *why = "NAL too short"; return -1; }
    memset(&b, 0, sizeof b);
    b.nal = nal; b.len = len; b.pos = 2;
    t = (nal[0] >> 1) & 0x3fu;
    h->nal_type = (uint8_t)t;
    h->tid = (uint8_t)((nal[1] & 7u) - 1u);
    h->first = (uint8_t)bu(&b, 1);
    if (t >= NAL_BLA_W_LP && t <= 23)
        (void)bu(&b, 1);
    (void)bue(&b);                                   /* slice_pic_parameter_set_id: DXVA carries one PPS per picture */
    h->address = 0;
    if (!h->first) {
        if (f->dependent_slices)
            h->dependent = (uint8_t)bu(&b, 1);
        addr_n = f->wc * f->hc;
        h->address = bu(&b, clog2(addr_n));
    }
    if (b.bad) { *why = "slice header overrun"; return -1; }
    if (h->dependent) {
        const uint8_t first = h->first, dep = 1;
        const uint32_t address = h->address;

        if (!prev_independent) { *why = "dependent slice segment without an independent one"; return -1; }
        *h = *prev_independent;
        h->first = first; h->dependent = dep; h->address = address;
    } else {
        for (i = 0; i < f->extra_bits; i++)
            (void)bu(&b, 1);
        h->slice_type = (uint8_t)bue(&b);
        if (h->slice_type > 2) { *why = "bad slice_type"; return -1; }
        if (f->output_flag_present)
            (void)bu(&b, 1);
        if (t != NAL_IDR_W_RADL && t != NAL_IDR_N_LP) {
            (void)bu(&b, f->log2_max_poc_lsb);
            if (!bu(&b, 1)) {                         /* short_term_ref_pic_set_sps_flag = 0: the RPS coded in the slice, skipped with DXVA's bit count */
                bskip(&b, f->st_bits);
            } else if (f->num_st_rps > 1) {
                (void)bu(&b, clog2(f->num_st_rps));
            }
            if (f->long_term_refs) {
                const uint32_t nsps = f->num_lt_sps ? bue(&b) : 0;
                const uint32_t npic = bue(&b);

                if (b.bad || nsps > 32 || npic > 32) { *why = "too many long-term pictures in the slice header"; return -1; }
                for (i = 0; i < nsps + npic; i++) {
                    if (i < nsps) {
                        if (f->num_lt_sps > 1)
                            (void)bu(&b, clog2(f->num_lt_sps));
                    } else {
                        (void)bu(&b, f->log2_max_poc_lsb);
                        (void)bu(&b, 1);
                    }
                    if (bu(&b, 1))
                        (void)bue(&b);
                }
            }
            if (f->tmvp)
                h->tmvp = (uint8_t)bu(&b, 1);
        }
        if (f->sao) {
            h->sao_luma = (uint8_t)bu(&b, 1);
            h->sao_chroma = (uint8_t)bu(&b, 1);
        }
        h->col_l0 = 1;
        h->max_merge = 5;
        if (b.bad) { *why = "slice header overrun"; return -1; }
        if (h->slice_type != I_SLICE) {
            unsigned ntot = (unsigned)pic->n_before + pic->n_after + pic->n_lt;
            uint32_t mm;

            h->num_ref[0] = f->num_ref_l0_def;
            if (h->slice_type == B_SLICE)
                h->num_ref[1] = f->num_ref_l1_def;
            if (bu(&b, 1)) {
                const uint32_t a = bue(&b) + 1u;
                const uint32_t c = h->slice_type == B_SLICE ? bue(&b) + 1u : 0;

                if (b.bad || a > AVD_HEVC_MAX_REFIDX || c > AVD_HEVC_MAX_REFIDX) { *why = "num_ref_idx too large"; return -1; }
                h->num_ref[0] = (uint8_t)a;
                if (h->slice_type == B_SLICE)
                    h->num_ref[1] = (uint8_t)c;
            }
            if (h->num_ref[0] > AVD_HEVC_MAX_REFIDX || h->num_ref[1] > AVD_HEVC_MAX_REFIDX) { *why = "num_ref_idx too large"; return -1; }
            if (ntot == 0) { *why = "P/B slice without current references"; return -1; }
            if (f->lists_mod && ntot > 1) {
                const unsigned w = clog2(ntot);

                if (bu(&b, 1))
                    for (i = 0; i < h->num_ref[0]; i++) { h->mod[0][i] = (uint8_t)bu(&b, w); h->has_mod[0] = 1; }
                if (h->slice_type == B_SLICE && bu(&b, 1))
                    for (i = 0; i < h->num_ref[1]; i++) { h->mod[1][i] = (uint8_t)bu(&b, w); h->has_mod[1] = 1; }
            }
            if (h->slice_type == B_SLICE)
                h->mvd_l1_zero = (uint8_t)bu(&b, 1);
            if (f->cabac_init_present)
                h->cabac_init = (uint8_t)bu(&b, 1);
            if (h->tmvp) {
                if (h->slice_type == B_SLICE)
                    h->col_l0 = (uint8_t)bu(&b, 1);
                if ((h->col_l0 && h->num_ref[0] > 1) || (!h->col_l0 && h->num_ref[1] > 1)) {
                    const uint32_t cr = bue(&b);

                    if (cr > 14) { *why = "collocated_ref_idx out of range"; return -1; }
                    h->col_ref = (uint8_t)cr;
                }
            }
            if (b.bad) { *why = "slice header overrun"; return -1; }
            if (make_lists(pic, h, why) != 0)
                return -1;
            if ((f->weighted_pred && h->slice_type == P_SLICE) || (f->weighted_bipred && h->slice_type == B_SLICE)) {
                if (pred_weight_table(&b, h, pic) != 0) { *why = "slice header overrun"; return -1; }
            }
            mm = bue(&b);
            if (b.bad || mm > 4) { *why = "five_minus_max_num_merge_cand out of range"; return -1; }
            h->max_merge = 5 - (int32_t)mm;
        }
        h->qp_delta = bse(&b);
        if (f->slice_chroma_qp_offsets) { h->cb_qp = bse(&b); h->cr_qp = bse(&b); }
        h->dbf_disabled = f->dbf_disabled; h->beta = f->beta; h->tc = f->tc;
        if (f->dbf_override_enabled)
            h->dbf_override = (uint8_t)bu(&b, 1);
        if (h->dbf_override) {
            h->dbf_disabled = (uint8_t)bu(&b, 1);
            if (!h->dbf_disabled) { h->beta = bse(&b); h->tc = bse(&b); }
        }
        h->lf_across_slices = f->lf_across_slices;
        if (f->lf_across_slices && (h->sao_luma || h->sao_chroma || !h->dbf_disabled))
            h->lf_across_slices = (uint8_t)bu(&b, 1);
    }
    if (f->wpp) {                                    /* tiles are refused: entry points only with WPP */
        const uint32_t n = bue(&b);

        if (n) {
            const uint32_t ln = bue(&b) + 1u;
            uint32_t k;

            for (k = 0; k < n && !b.bad; k++)
                bskip(&b, ln);
        }
    }
    if (f->slice_hdr_ext) {
        uint32_t n = bue(&b);

        while (n-- && !b.bad)
            (void)bu(&b, 8);
    }
    if (b.bad) { *why = "slice header overrun"; return -1; }
    if (bu(&b, 1) != 1) { *why = "slice header byte_alignment bit"; return -1; }
    while (b.nbits != 0 && !b.bad)
        if (bu(&b, 1) != 0) { *why = "slice header alignment zero bits"; return -1; }
    if (b.bad || !fetch(&b)) { *why = "slice without data"; return -1; }
    h->data_start = (uint32_t)b.cur_idx;
    h->data_size = (uint32_t)(len - b.cur_idx);
    return 0;
}

/* ---------------------------------------------------------------- buffer geometry */
void avd_hevc_sizes_of(const avd_hevc_facts *f, avd_hevc_sizes *z)
{
    const uint32_t W = f->width, H = f->height, w16 = (W + 15) >> 4;
    const uint32_t wc = W, hc = (H + 1) >> 1;
    uint32_t Wa = (W + 63) & ~63u, Ha = (H + 63) & ~63u, Hp, st, y;

    z->w124 = w16 * 0x20u;
    z->w128 = w16 * 0x80u;
    z->w12c = w16 * 0x24u;
    z->w13c = w16 * 0x14u;
    z->w144 = (0x20u + 0x20u * ((W >> 3) >> 1) + 0x7fu) & ~0x7fu;
    z->mv = (f->ctb & ~0xfu) * (f->ctb >> 4) * f->wc * f->hc;
    z->hdr_luma = ((0x20u << (clog2((W + 31) / 32) + clog2((H + 31) / 32))) + 0x7fu) & ~0x7fu;
    z->hdr_chroma = ((8u << (clog2((wc + 31) / 32) + clog2((hc + 15) / 16))) + 0x7fu) & ~0x7fu;
    Hp = (Ha + 31) & ~31u;
    if (2 * (((Ha / 2) + 15) & ~15u) > Hp)
        Hp = 2 * (((Ha / 2) + 15) & ~15u);
    st = (Wa + 63) & ~63u;
    y = (st * Hp + 0xffu) & ~0xffu;
    z->ref_stride = st;
    z->ref_chroma_off = y;
    z->ref_total = 2 * (y + ((st * (Hp / 2) + 0xffu) & ~0xffu));
    z->out_stride_y = a64(W);
    z->out_stride_c = a64(W);
    z->out_chroma_off = z->out_stride_y * H;
    z->out_total = z->out_stride_y * H + z->out_stride_c * ((H + 1) / 2);
}

/* ---------------------------------------------------------------- fp build */
static uint8_t *fp_at(avd_hevc_fp *fp, uint32_t off)
{
    return off >= AVD_HEVC_WORK_BASE ? &fp->wu[off - AVD_HEVC_WORK_BASE] : &fp->head[off];
}

static void w32(avd_hevc_fp *fp, uint32_t off, uint32_t v)
{
    uint8_t *p = fp_at(fp, off);

    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void w16(avd_hevc_fp *fp, uint32_t off, uint32_t v)
{
    uint8_t *p = fp_at(fp, off);

    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}

uint32_t avd_hevc_fp_r32(const avd_hevc_fp *fp, uint32_t off)
{
    const uint8_t *p = off >= AVD_HEVC_WORK_BASE ? &fp->wu[off - AVD_HEVC_WORK_BASE] : &fp->head[off];

    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

uint16_t avd_hevc_fp_r16(const avd_hevc_fp *fp, uint32_t off)
{
    const uint8_t *p = off >= AVD_HEVC_WORK_BASE ? &fp->wu[off - AVD_HEVC_WORK_BASE] : &fp->head[off];

    return (uint16_t)(p[0] | p[1] << 8);
}

static void add_patch(avd_hevc_fp *fp, uint32_t off, unsigned buf, unsigned idx, unsigned add, unsigned add_idx, uint64_t mask, unsigned shift, uint32_t bf, unsigned size)
{
    avd_hevc_patch *p = &fp->patches[fp->npatches++];

    p->fp_off = off; p->buf = (uint8_t)buf; p->idx = (uint16_t)idx; p->add = (uint8_t)add; p->add_idx = (uint16_t)add_idx;
    p->mask = mask; p->shift = (uint8_t)shift; p->bitfield = bf; p->size = (uint8_t)size;
}

/* FP.dva: a 42-bit DVA split as the plugin's vendor function pairs: low word DVA[shift..31], high word DVA[32..41] */
static void dva(avd_hevc_fp *fp, uint32_t lo, uint32_t hi, unsigned buf, unsigned idx, unsigned add, unsigned shift)
{
    add_patch(fp, lo, buf, idx, add, 0, M32, shift, (uint32_t)(((uint64_t)M32 << shift) & M32), 4);
    add_patch(fp, hi, buf, idx, add, 0, M42, 32, 0x3ffu, 4);
}

static uint32_t poc_delta_word(int64_t d)
{
    if (d > 0x8000) return 0x8000;
    if (d < -0x8000) return 0x18000;
    return (uint32_t)d & 0x1ffffu;
}

static void sps_words(const avd_hevc_facts *f, uint32_t *w34, uint32_t *w38, uint32_t *w3c, uint32_t *w40)
{
    uint32_t x;

    *w34 = (((f->height << 13) + 0x1fff0000u) & 0x1fff0000u) | (((f->width >> 3) - 1u) & 0x1fffu);
    x = (uint32_t)f->amp & 1u;
    x |= ((uint32_t)f->max_th_intra & 7u) << 1 | ((uint32_t)f->max_th_inter & 7u) << 4;
    x |= (((uint32_t)f->log2_min_tb_m2 + f->log2_diff_tb) & 3u) << 7 | ((uint32_t)f->log2_min_tb_m2 & 3u) << 9;
    x |= (((uint32_t)f->log2_min_cb_m3 + f->log2_diff_cb) & 3u) << 11 | ((uint32_t)f->log2_min_cb_m3 & 3u) << 13;
    x |= ((uint32_t)f->bd_chroma_m8 & 0xfu) << 15 | ((uint32_t)f->bd_luma_m8 & 0xfu) << 19;
    x |= ((uint32_t)f->separate_colour_plane & 1u) << 23 | ((uint32_t)f->chroma_format_idc & 3u) << 24;
    *w38 = x;
    *w3c = 0;
    if (f->pcm) {
        x = (((uint32_t)f->log2_min_pcm_m3 + f->log2_diff_pcm) & 3u) | ((uint32_t)f->log2_min_pcm_m3 & 3u) << 2;
        *w3c = x | ((uint32_t)f->pcm_bd_chroma_m1 & 0xfu) << 4 | ((uint32_t)f->pcm_bd_luma_m1 & 0xfu) << 8 | 0x1000u;
    }
    *w40 = 8u | ((uint32_t)f->strong_intra & 1u) << 9;
}

static uint32_t pps_word68(const avd_hevc_facts *f, unsigned irap)
{
    const int ctbm3 = (int)f->ctb_log2 - 3;
    uint32_t x = ((uint32_t)ctbm3 & 3u) << 3 | ((uint32_t)f->log2_pml_m2 & 7u) << 9 | ((uint32_t)f->wpp & 1u) << 12;   /* tiles are refused: bit 13 = 0 */

    x |= ((uint32_t)f->transquant_bypass & 1u) << 14;
    x |= ((uint32_t)(ctbm3 - (f->cu_qp_delta ? (int)f->diff_cu_qp_delta_depth : 0)) & 3u) << 15;
    x |= ((uint32_t)f->cu_qp_delta & 1u) << 17 | ((uint32_t)f->transform_skip & 1u) << 18 | ((uint32_t)f->cip & 1u) << 19 | ((uint32_t)f->sdh & 1u) << 20;
    if (!irap && f->tmvp)
        x |= 0x200000u;
    return x;
}

static uint32_t slice_word4(const avd_hevc_slice *h, const avd_hevc_facts *f, int col_loaded)
{
    const unsigned st = h->slice_type;
    uint32_t x = 0;

    if (st != I_SLICE) x |= (uint32_t)(10 - 2 * (5 - h->max_merge)) & 0xeu;
    if (st == B_SLICE && h->tmvp && !h->col_l0) x |= 0x10;
    if (st != I_SLICE && f->cabac_init_present) x |= ((uint32_t)h->cabac_init & 1u) << 5;
    if (st == B_SLICE && !h->mvd_l1_zero) x |= 0x40;
    if (h->num_ref[1]) x |= (((uint32_t)h->num_ref[1] - 1u) & 0xfu) << 7;
    if (h->num_ref[0]) x |= (((uint32_t)h->num_ref[0] - 1u) & 0xfu) << 11;
    if (st != I_SLICE && f->tmvp) x |= ((uint32_t)h->tmvp & 1u) << 15;
    x |= (st & 3u) << 16;
    if (col_loaded) x |= 0x40000;
    return (x & 0x77ffffu) | 0x2d000000u;
}

/* slice +0x80 count, +0x84 denominators, +0x88 / +0xe8 weights / offsets: returns the entry count, or -1 (more than 24 entries) */
static int weight_words(const avd_hevc_slice *h, const avd_hevc_facts *f, uint32_t *d, uint32_t ws[24], uint32_t os[24])
{
    const unsigned st = h->slice_type;
    const int flag = st == P_SLICE ? f->weighted_pred : (st == B_SLICE ? f->weighted_bipred : 0);
    int cnt = 0, lx;
    unsigned i, c;
    int32_t lw0, cw0;

    if (!flag) { *d = 0x2dd00000u; return 0; }
    *d = 0x2dd00000u | 0x40u | ((uint32_t)h->luma_log2 & 7u) << 3 | ((uint32_t)h->chroma_log2 & 7u);
    lw0 = 1 << (h->luma_log2 & 7);
    cw0 = 1 << (h->chroma_log2 & 7);
    for (lx = 0; lx < 2; lx++) {
        const uint32_t lb = lx ? 0x2de06000u : 0x2de04000u, cb = lx ? 0x2de0a000u : 0x2de08000u;

        if (lx == 1 && st != B_SLICE)
            break;
        for (i = 0; i < h->num_ref[lx]; i++) {
            const avd_hevc_wt *w = &h->wt[lx][i];

            if (w->lflag) {
                if (cnt >= 24) return -1;
                ws[cnt] = lb | (i & 0xfu) << 9 | ((uint32_t)(w->lw + lw0) & 0x1ffu);
                os[cnt] = 0x2df00000u | ((uint32_t)w->lo & 0xffffu);
                cnt++;
            }
            if (w->cflag) {
                for (c = 0; c < 2; c++) {
                    const int32_t wt = w->cw[c] + cw0;
                    int32_t o = 128 + w->co[c] - ((128 * wt) >> (h->chroma_log2 & 7));

                    if (o < -128) o = -128;
                    if (o > 127) o = 127;
                    if (cnt >= 24) return -1;
                    ws[cnt] = cb | (i & 0xfu) << 9 | c << 14 | ((uint32_t)wt & 0x1ffu);
                    os[cnt] = 0x2df00000u | ((uint32_t)o & 0xffffu);
                    cnt++;
                }
            }
        }
    }
    return cnt;
}

static void clear_fp(avd_hevc_fp *fp)
{
    memset(fp, 0, sizeof *fp);
}

int avd_hevc_build_fp(const avd_hevc_facts *f, const avd_hevc_slice *sl, uint32_t n, const avd_hevc_pic *pic, avd_hevc_fp *fp, const char **why)
{
    uint8_t arr[AVD_HEVC_REFS_MAX];
    unsigned nref = 0, i, r, lx, j, q;
    uint32_t W = f->width, H = f->height, cur = pic->cur_slot, ys, cs;
    uint32_t w34, w38, w3c, w40, cmd, s, k, a;
    int col_done = 0, load;
    uint32_t end_ctb, indep = 0, u;
    avd_hevc_sizes sz;

    clear_fp(fp);
    if (n < 1 || n > AVD_HEVC_MAX_SLICES) { *why = "slice count out of range"; goto fail; }
    if (cur >= AVD_HEVC_SLOTS) { *why = "current slot out of range"; goto fail; }
    /* picture-level reference array (0xde690): per slice, list 0 then list 1 entries not yet present, in order */
    for (i = 0; i < n; i++) {
        const avd_hevc_slice *h = &sl[i];

        if (h->dependent || h->slice_type == I_SLICE)
            continue;
        for (lx = 0; lx < 2; lx++)
            for (j = 0; j < h->nlist[lx]; j++) {
                const uint8_t x = h->list[lx][j];

                for (q = 0; q < nref; q++)
                    if (arr[q] == x)
                        break;
                if (q == nref) {
                    if (nref >= AVD_HEVC_REFS_MAX) { *why = "more than 8 distinct references in one picture"; goto fail; }
                    if (x >= AVD_HEVC_DPB || !pic->dpb[x].valid) { *why = "reference list names no picture"; goto fail; }
                    arr[nref++] = x;
                }
            }
    }
    /* slot 3 (0xe8788) */
    w32(fp, 0x10, 0); fp->head[0x18] = 1; fp->head[0x19] = 1; w16(fp, 0x1a, n);
    w16(fp, 0x1c, n); w32(fp, 0x24, AVD_HEVC_WORK_BASE);
    sps_words(f, &w34, &w38, &w3c, &w40);
    w32(fp, 0x34, w34); w32(fp, 0x38, w38); w32(fp, 0x3c, w3c); w32(fp, 0x40, w40);
    /* slot 8 (0xe8bb8) */
    cmd = 0x2db00000u | 0x40u | 0x2a0u | 0x1000u;
    if (pic->irap || nref == 0) cmd |= 0x2000u;
    w32(fp, 0x58, cmd);
    w32(fp, 0x5c, 0);
    w32(fp, 0x60, ((((W - 1) & 0xffffu) | H << 16) - 0x10000u));
    w32(fp, 0x64, 0);
    w32(fp, 0x68, pps_word68(f, pic->irap));
    w32(fp, 0x6c, ((uint32_t)f->cr_qp_offset & 0x1fu) | ((uint32_t)f->cb_qp_offset & 0x1fu) << 5);
    w32(fp, 0x9c, 0); w32(fp, 0xa0, ((H - 1) << 16) | ((W - 1) & 0xffffu));
    w32(fp, 0xa4, 0x300030);
    for (i = 0; i < AVD_HEVC_FIFO_COUNT; i++) {
        dva(fp, 0xa8 + 4 * i, 0x210 + 4 * i, AVD_HEVC_BUF_VP_FIFO, i, AVD_HEVC_ADD_ZERO, 8);
        w32(fp, 0xe4 + 4 * i, (AVD_HEVC_FIFO_SIZE >> 9) << 9);
    }
    avd_hevc_sizes_of(f, &sz);
    dva(fp, 0x124, 0x250, AVD_HEVC_BUF_W124, 0, AVD_HEVC_ADD_ZERO, 8);
    dva(fp, 0x128, 0x254, AVD_HEVC_BUF_W128, 0, AVD_HEVC_ADD_ZERO, 8);
    dva(fp, 0x12c, 0x258, AVD_HEVC_BUF_W12C, 0, AVD_HEVC_ADD_ZERO, 8);
    dva(fp, 0x13c, 0x268, AVD_HEVC_BUF_W13C, 0, AVD_HEVC_ADD_ZERO, 8);
    dva(fp, 0x140, 0x26c, AVD_HEVC_BUF_MV, cur, AVD_HEVC_ADD_ZERO, 8);
    if (sz.w144)
        dva(fp, 0x144, 0x270, AVD_HEVC_BUF_W144, 0, AVD_HEVC_ADD_ZERO, 8);
    /* current picture: separate header stores + reference store planes, DVA >> 7 */
    dva(fp, 0x150, 0x27c, AVD_HEVC_BUF_HDR_LUMA, cur, AVD_HEVC_ADD_ZERO, 7);
    dva(fp, 0x154, 0x280, AVD_HEVC_BUF_REF_PIC, cur, AVD_HEVC_ADD_REF_LUMA, 7);
    dva(fp, 0x158, 0x284, AVD_HEVC_BUF_HDR_CHROMA, cur, AVD_HEVC_ADD_ZERO, 7);
    dva(fp, 0x15c, 0x288, AVD_HEVC_BUF_REF_PIC, cur, AVD_HEVC_ADD_REF_CHROMA, 7);
    for (r = 0; r < nref; r++) {
        const uint32_t xs = pic->dpb[arr[r]].slot;

        w32(fp, 0x160 + 4 * r, ((nref - 1u) & 0xfu) << 28 | 0x1000000u | (pic->dpb[arr[r]].lt ? 0x20000u : 0u) | poc_delta_word((int64_t)pic->poc - pic->dpb[arr[r]].poc));
        dva(fp, 0x180 + 4 * r, 0x28c + 4 * r, AVD_HEVC_BUF_HDR_LUMA, xs, AVD_HEVC_ADD_ZERO, 7);
        dva(fp, 0x1a0 + 4 * r, 0x2ac + 4 * r, AVD_HEVC_BUF_REF_PIC, xs, AVD_HEVC_ADD_REF_LUMA, 7);
        dva(fp, 0x1c0 + 4 * r, 0x2cc + 4 * r, AVD_HEVC_BUF_HDR_CHROMA, xs, AVD_HEVC_ADD_ZERO, 7);
        dva(fp, 0x1e0 + 4 * r, 0x2ec + 4 * r, AVD_HEVC_BUF_REF_PIC, xs, AVD_HEVC_ADD_REF_CHROMA, 7);
    }
    dva(fp, 0x200, 0x30c, AVD_HEVC_BUF_OUT, 0, AVD_HEVC_ADD_OUT_LUMA, 6);
    dva(fp, 0x204, 0x310, AVD_HEVC_BUF_OUT, 0, AVD_HEVC_ADD_OUT_CHROMA, 6);
    ys = a64(W); cs = a64(W);
    w32(fp, 0x208, ((ys >> 6) & 0xfffu) << 6); w32(fp, 0x20c, ((cs >> 6) & 0x1fffu) << 6);
    /* tile layout (no tiles): 1 x 1, column / row boundaries in CTBs */
    w32(fp, 0x314, 0x10001); w16(fp, 0x318, 0); w16(fp, 0x31a, f->wc); w16(fp, 0x342, 0); w16(fp, 0x344, f->hc);
    w32(fp, 0x374, 0);
    /* slice records (0xb1058) */
    for (i = 0; i < n; i++) {
        const avd_hevc_slice *h = &sl[i];
        const unsigned st = h->slice_type;
        uint32_t ws[24], os[24], d;
        int cnt, col = -1;
        uint32_t cr, cb, qp, x;

        s = AVD_HEVC_SLICE_BASE + i * AVD_HEVC_SLICE_STRIDE;
        if (st != I_SLICE && h->tmvp) {
            const unsigned ln = h->col_l0 ? 0u : 1u;

            if (h->col_ref >= h->nlist[ln]) { *why = "collocated_ref_idx out of range"; goto fail; }
            if (!pic->dpb[h->list[ln][h->col_ref]].irap)
                col = h->list[ln][h->col_ref];
        }
        load = col >= 0 && !col_done;
        w32(fp, s + 0x04, slice_word4(h, f, load));
        if (load) {
            col_done = 1;
            dva(fp, s + 0x150, s + 0x16c, AVD_HEVC_BUF_MV, pic->dpb[col].slot, AVD_HEVC_ADD_ZERO, 8);
        }
        if (st != I_SLICE) {
            k = 0;
            for (lx = 0; lx < 2; lx++) {
                if (lx == 1 && st != B_SLICE)
                    break;
                for (j = 0; j < h->nlist[lx]; j++) {
                    for (q = 0; q < nref; q++)
                        if (arr[q] == h->list[lx][j])
                            break;
                    w32(fp, s + 8 + 4 * k, (lx ? 0x2dc00100u : 0x2dc00000u) | ((uint32_t)j << 4 & 0xf0u) | ((uint32_t)q & 0xfu));
                    k++;
                }
            }
            if (k > 30) { *why = "too many reference list entries"; goto fail; }
        }
        cnt = weight_words(h, f, &d, ws, os);
        if (cnt < 0) { *why = "more than 24 weight entries"; goto fail; }
        w32(fp, s + 0x80, (uint32_t)cnt); w32(fp, s + 0x84, d);
        for (j = 0; j < (unsigned)cnt; j++) { w32(fp, s + 0x88 + 4 * j, ws[j]); w32(fp, s + 0xe8 + 4 * j, os[j]); }
        cr = (uint32_t)((f->slice_chroma_qp_offsets ? h->cr_qp : 0) + f->cr_qp_offset) & 0x1fu;
        cb = (uint32_t)((f->slice_chroma_qp_offsets ? h->cb_qp : 0) + f->cb_qp_offset) & 0x1fu;
        qp = (uint32_t)((int)f->init_qp_m26 + h->qp_delta + 26) & 0x7fu;
        w32(fp, s + 0x148, 0x2d900000u | cr | cb << 5 | qp << 10);
        x = 0;
        if (f->sao) x |= ((uint32_t)h->sao_chroma & 1u) << 6 | ((uint32_t)h->sao_luma & 1u) << 7;
        x |= ((uint32_t)h->tc & 0xfu) << 8 | ((uint32_t)h->beta & 0xfu) << 12;
        if (!h->dbf_disabled) x |= 0x10000;
        x |= ((uint32_t)h->lf_across_slices & 1u) << 17;
        x |= 0x40000;                                                    /* no tiles */
        if (f->pcm && !f->pcm_lf_disabled) x |= 0x80000;
        w32(fp, s + 0x14c, 0x2da00000u | x);
        add_patch(fp, s + 0x154, AVD_HEVC_BUF_BITSTREAM, 0, AVD_HEVC_ADD_SLICE, i, M42, 32, 0x3ffu, 4);
        add_patch(fp, s + 0x158, AVD_HEVC_BUF_BITSTREAM, 0, AVD_HEVC_ADD_SLICE, i, M32, 0, M32, 4);
        w32(fp, s + 0x15c, h->data_size);
        a = h->address;
        w32(fp, s + 0x160, 0x1000000u | ((a / f->wc) & 0xfffu) << 12 | ((a % f->wc) & 0xfffu));
        w32(fp, s + 0x164, 0); w32(fp, s + 0x168, 0);
    }
    /* work units (0xec380, one lane, one unit per slice segment) */
    end_ctb = f->wc * f->hc - 1;
    for (j = 0; j < n; j++) {
        const avd_hevc_slice *h = &sl[j];
        uint32_t fl;

        u = AVD_HEVC_WORK_BASE + j * AVD_HEVC_WORK_STRIDE;
        if (!h->dependent) indep = h->address;
        fl = j == 0 ? 0x10fu : (h->dependent ? 2u : 0x102u);
        w16(fp, u + 4, j); w16(fp, u + 6, 0); w16(fp, u + 8, j); w16(fp, u + 0xa, h->address / f->wc); w16(fp, u + 0xc, 0);
        w16(fp, u + 0xe, fl);
        if (j + 1 < n) {
            w16(fp, u + 0x10, sl[j + 1].dependent ? 2u : 0x102u); w16(fp, u + 0x12, 4);
        } else {
            w32(fp, u + 0x10, 0xe000f);
        }
        add_patch(fp, u + 0x16, AVD_HEVC_BUF_BITSTREAM, 0, AVD_HEVC_ADD_SLICE, j, M42, 32, M32, 2);
        add_patch(fp, u + 0x18, AVD_HEVC_BUF_BITSTREAM, 0, AVD_HEVC_ADD_SLICE, j, M32, 0, M32, 4);
        w32(fp, u + 0x1c, h->data_size);
        w32(fp, u + 0x20, h->address); w32(fp, u + 0x24, indep);
        w32(fp, u + 0x2c, end_ctb);
    }
    fp->nslices = n;
    return 0;
fail:
    clear_fp(fp);
    return -1;
}

/* ---------------------------------------------------------------- patches */
uint32_t avd_hevc_apply_patch(uint32_t field, uint64_t dva_, uint64_t addend, uint64_t mask, unsigned shift, uint32_t bf, unsigned size)
{
    unsigned ffs = 0;
    uint64_t v;
    uint32_t m = size == 4 ? bf : (bf & 0xffffu);

    if (bf == 0)
        return field;
    while (!((bf >> ffs) & 1u))
        ffs++;
    v = (((dva_ + addend) & mask) >> shift) << ffs;
    return size == 4 ? ((field & ~m) | ((uint32_t)v & m)) : (((field & ~m) | ((uint32_t)v & m)) & 0xffffu);
}

void avd_hevc_resolve(avd_hevc_fp *fp, const avd_hevc_va_ops *ops)
{
    uint32_t k;

    for (k = 0; k < fp->npatches; k++) {
        const avd_hevc_patch *p = &fp->patches[k];
        const uint64_t va = ops->buf_va(ops->user, p->buf, p->idx);
        uint64_t add = 0;
        uint32_t v;

        if (va == 0)
            continue;
        if (p->add != AVD_HEVC_ADD_ZERO)
            add = ops->addend(ops->user, p->add, p->add_idx);
        if (p->size == 4) {
            v = avd_hevc_apply_patch(avd_hevc_fp_r32(fp, p->fp_off), va, add, p->mask, p->shift, p->bitfield, 4);
            w32(fp, p->fp_off, v);
        } else {
            v = avd_hevc_apply_patch(avd_hevc_fp_r16(fp, p->fp_off), va, add, p->mask, p->shift, p->bitfield, 2);
            w16(fp, p->fp_off, v);
        }
    }
}

void avd_hevc_patch_buf_name(const avd_hevc_patch *p, char *out, size_t cap)
{
    static const char *const nm[AVD_HEVC_BUF_COUNT] = {"vp_fifo", "w124", "w128", "w12c", "w13c", "w144", "mv", "hdr_luma", "hdr_chroma", "ref_pic", "out", "bitstream"};

    if (p->buf >= AVD_HEVC_BUF_COUNT) { snprintf(out, cap, "?"); return; }
    if (p->buf == AVD_HEVC_BUF_VP_FIFO || (p->buf >= AVD_HEVC_BUF_MV && p->buf <= AVD_HEVC_BUF_REF_PIC))
        snprintf(out, cap, "%s%u", nm[p->buf], (unsigned)p->idx);
    else
        snprintf(out, cap, "%s", nm[p->buf]);
}

void avd_hevc_patch_add_name(const avd_hevc_patch *p, char *out, size_t cap)
{
    switch (p->add) {
    case AVD_HEVC_ADD_ZERO: snprintf(out, cap, "0"); break;
    case AVD_HEVC_ADD_REF_LUMA: snprintf(out, cap, "ref_luma_off"); break;
    case AVD_HEVC_ADD_REF_CHROMA: snprintf(out, cap, "ref_chroma_off"); break;
    case AVD_HEVC_ADD_OUT_LUMA: snprintf(out, cap, "out_luma_off"); break;
    case AVD_HEVC_ADD_OUT_CHROMA: snprintf(out, cap, "out_chroma_off"); break;
    default: snprintf(out, cap, "slice%u_off", (unsigned)p->add_idx); break;
    }
}
