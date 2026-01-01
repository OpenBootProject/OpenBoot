// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_avd_h264.c - the C port of tools/avd-re/h264_fp.py (see agxumd_avd_h264.h). Function names follow the Python ones; the order of the writes and of the
 * patches is the Python order, so that the host test can compare the patch list as a sequence. */
#include <string.h>
#include <stdio.h>
#include "agxumd_avd_h264.h"

/* ---------------------------------------------------------------- bits */
typedef struct bits { const uint8_t *b; size_t nbits, p; int bad; } bits;

static uint32_t bu(bits *r, unsigned n)
{
    uint32_t v = 0;

    while (n--) {
        if (r->p >= r->nbits) {
            r->bad = 1;
            return 0;
        }
        v = (v << 1) | ((r->b[r->p >> 3] >> (7 - (r->p & 7))) & 1u);
        r->p++;
    }
    return v;
}

static uint32_t bue(bits *r)
{
    unsigned z = 0;

    while (bu(r, 1) == 0) {
        if (r->bad || ++z > 31) {
            r->bad = 1;
            return 0;
        }
    }
    return (uint32_t)((1ull << z) - 1 + bu(r, z));
}

static int32_t bse(bits *r)
{
    const uint32_t k = bue(r);

    return (k & 1) ? (int32_t)((k + 1) / 2) : -(int32_t)(k / 2);
}

size_t avd_h264_rbsp(const uint8_t *nal, size_t nal_len, uint8_t *rbsp, uint32_t *map, size_t cap)
{
    size_t k, n = 0;
    unsigned z = 0;

    for (k = 1; k < nal_len && n < cap; k++) {
        const uint8_t c = nal[k];

        if (z >= 2 && c == 3) {
            z = 0;
            continue;
        }
        rbsp[n] = c;
        if (map)
            map[n] = (uint32_t)k;
        n++;
        z = c == 0 ? z + 1 : 0;
    }
    return n;
}

#define RBSP_CAP 4096u   /* a slice header is far shorter; the parser reads only the header */

static size_t strip_trailing_zeros(const uint8_t *nal, size_t len)
{
    while (len > 1 && nal[len - 1] == 0)
        len--;
    return len;
}

/* ---------------------------------------------------------------- SPS / PPS (host test and tools) */
int avd_h264_parse_sps(const uint8_t *nal, size_t len, avd_h264_facts *f, const char **why)
{
    uint8_t r[RBSP_CAP];
    bits b;
    uint32_t profile, i, n;

    memset(&b, 0, sizeof b);
    b.b = r;
    b.nbits = avd_h264_rbsp(nal, strip_trailing_zeros(nal, len), r, NULL, sizeof r) * 8;
    profile = bu(&b, 8);
    bu(&b, 8);
    bu(&b, 8);
    bue(&b);
    f->chroma_format_idc = 1;
    f->bd_luma_m8 = f->bd_chroma_m8 = 0;
    f->separate_colour_plane = 0;
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 || profile == 86 || profile == 118 || profile == 128 ||
        profile == 138 || profile == 139 || profile == 134 || profile == 135) {
        f->chroma_format_idc = (uint8_t)bue(&b);
        if (f->chroma_format_idc == 3)
            f->separate_colour_plane = (uint8_t)bu(&b, 1);
        f->bd_luma_m8 = (uint8_t)bue(&b);
        f->bd_chroma_m8 = (uint8_t)bue(&b);
        bu(&b, 1);
        if (bu(&b, 1)) {
            *why = "SPS scaling matrices: not handled";
            return -1;
        }
    }
    f->log2_max_frame_num = (uint8_t)(bue(&b) + 4);
    f->poc_type = (uint8_t)bue(&b);
    f->delta_pic_order_always_zero = 0;
    if (f->poc_type == 0) {
        f->log2_max_poc_lsb = (uint8_t)(bue(&b) + 4);
    } else if (f->poc_type == 1) {
        f->delta_pic_order_always_zero = (uint8_t)bu(&b, 1);
        bse(&b);
        bse(&b);
        n = bue(&b);
        for (i = 0; i < n && !b.bad; i++)
            bse(&b);
    }
    f->max_num_ref_frames = (uint8_t)bue(&b);
    bu(&b, 1);
    f->wmb = bue(&b) + 1;
    f->hmb = bue(&b) + 1;
    f->frame_mbs_only = (uint8_t)bu(&b, 1);
    if (!f->frame_mbs_only) {
        *why = "interlaced: not supported by AVD";
        return -1;
    }
    f->direct_8x8_inference = (uint8_t)bu(&b, 1);
    if (b.bad) {
        *why = "SPS truncated";
        return -1;
    }
    return 0;
}

int avd_h264_parse_pps(const uint8_t *nal, size_t len, avd_h264_facts *f, const char **why)
{
    uint8_t r[RBSP_CAP];
    bits b;
    size_t rl;

    memset(&b, 0, sizeof b);
    b.b = r;
    rl = avd_h264_rbsp(nal, strip_trailing_zeros(nal, len), r, NULL, sizeof r);
    b.nbits = rl * 8;
    bue(&b);
    bue(&b);
    f->entropy = (uint8_t)bu(&b, 1);
    f->bottom_field_pic_order = (uint8_t)bu(&b, 1);
    if (bue(&b) != 0) {
        *why = "slice groups: not handled";
        return -1;
    }
    f->num_ref_idx_l0_default = (uint8_t)(bue(&b) + 1);
    f->num_ref_idx_l1_default = (uint8_t)(bue(&b) + 1);
    f->weighted_pred = (uint8_t)bu(&b, 1);
    f->weighted_bipred_idc = (uint8_t)bu(&b, 2);
    f->pic_init_qp_minus26 = (int8_t)bse(&b);
    bse(&b);
    f->chroma_qp_index_offset = (int8_t)bse(&b);
    f->deblocking_filter_control_present = (uint8_t)bu(&b, 1);
    bu(&b, 1);
    f->redundant_pic_cnt_present = (uint8_t)bu(&b, 1);
    f->transform_8x8 = 0;
    f->second_chroma_qp_index_offset = f->chroma_qp_index_offset;
    if (b.p < rl * 8 - 8) {   /* more_rbsp_data, the approximation h264_fp.parse_pps uses */
        f->transform_8x8 = (uint8_t)bu(&b, 1);
        if (bu(&b, 1)) {
            *why = "PPS scaling matrices: not handled";
            return -1;
        }
        f->second_chroma_qp_index_offset = (int8_t)bse(&b);
    }
    if (b.bad) {
        *why = "PPS truncated";
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- slice header (h264_fp.parse_slice) */
static int mods(bits *b, avd_h264_slice *s, unsigned lx, const char **why)
{
    for (;;) {
        const uint32_t idc = bue(b);
        uint32_t v;

        if (b->bad) {
            *why = "slice header truncated in ref_pic_list_modification";
            return -1;
        }
        if (idc == 3)
            return 0;
        if (idc > 5) {
            *why = "bad modification_of_pic_nums_idc";
            return -1;
        }
        v = bue(b);
        if (s->n_mod[lx] >= 33) {
            *why = "more than 33 reference list modifications";
            return -1;
        }
        s->mod[lx][s->n_mod[lx]].idc = (uint8_t)idc;
        s->mod[lx][s->n_mod[lx]].v = idc <= 1 ? v + 1 : v;
        s->n_mod[lx]++;
    }
}

static void pwt(bits *b, const avd_h264_facts *f, avd_h264_slice *s)
{
    unsigned lx, i;

    s->has_weights = 1;
    s->luma_log2 = (uint8_t)bue(b);
    s->chroma_log2 = f->chroma_format_idc ? (uint8_t)bue(b) : 0;
    for (lx = 0; lx < 2; lx++) {
        const unsigned n = lx ? s->num_ref_idx_l1 : s->num_ref_idx_l0;

        for (i = 0; i < n && i < 32; i++) {
            avd_h264_wt *w = &s->w[lx][i];

            memset(w, 0, sizeof *w);
            w->lflag = (uint8_t)bu(b, 1);
            if (w->lflag) {
                w->lw = (int16_t)bse(b);
                w->lo = (int16_t)bse(b);
            }
            if (f->chroma_format_idc) {
                w->cflag = (uint8_t)bu(b, 1);
                if (w->cflag) {
                    w->cw[0] = (int16_t)bse(b);
                    w->co[0] = (int16_t)bse(b);
                    w->cw[1] = (int16_t)bse(b);
                    w->co[1] = (int16_t)bse(b);
                }
            }
        }
        if (s->slice_type != 1)
            break;
    }
}

int avd_h264_parse_slice(const avd_h264_facts *f, const uint8_t *nal, size_t nal_len, avd_h264_slice *s, const char **why)
{
    uint8_t r[RBSP_CAP];
    uint32_t map[RBSP_CAP];
    bits b;
    size_t rl;
    uint32_t st, hb, k;

    memset(s, 0, sizeof *s);
    memset(s->refidx, -1, sizeof s->refidx);
    s->col = -1;
    nal_len = strip_trailing_zeros(nal, nal_len);
    if (nal_len < 2) {
        *why = "slice NAL too short";
        return -1;
    }
    s->nal_type = nal[0] & 0x1f;
    s->nal_ref_idc = nal[0] >> 5;
    if (s->nal_type != 1 && s->nal_type != 5) {
        *why = "not a slice NAL (type 1 or 5; data partitioning is not handled)";
        return -1;
    }
    memset(&b, 0, sizeof b);
    b.b = r;
    rl = avd_h264_rbsp(nal, nal_len, r, map, RBSP_CAP);
    b.nbits = rl * 8;
    s->first_mb = bue(&b);
    s->slice_type = (uint8_t)(st = bue(&b) % 5);
    bue(&b);
    if (st > 2) {
        *why = "SP/SI slices: not handled";
        return -1;
    }
    s->frame_num = bu(&b, f->log2_max_frame_num);
    if (!f->frame_mbs_only && bu(&b, 1)) {
        *why = "field picture: not supported";
        return -1;
    }
    if (s->nal_type == 5)
        bue(&b);
    if (f->poc_type == 0) {
        s->poc_lsb = bu(&b, f->log2_max_poc_lsb);
        if (f->bottom_field_pic_order)
            s->delta_poc_bottom = bse(&b);
    } else if (f->poc_type == 1 && !f->delta_pic_order_always_zero) {
        bse(&b);
        if (f->bottom_field_pic_order)
            bse(&b);
    }
    if (f->redundant_pic_cnt_present && bue(&b)) {
        *why = "redundant pictures: not handled";
        return -1;
    }
    s->direct_spatial = st == 1 ? (uint8_t)bu(&b, 1) : 0;
    {
        uint32_t l0 = f->num_ref_idx_l0_default, l1 = f->num_ref_idx_l1_default;

        if (st != 2 && bu(&b, 1)) {
            l0 = bue(&b) + 1;
            if (st == 1)
                l1 = bue(&b) + 1;
        }
        if (l0 > 32 || l1 > 32) {
            *why = "num_ref_idx_active above 32";
            return -1;
        }
        s->num_ref_idx_l0 = st != 2 ? (uint8_t)l0 : 0;
        s->num_ref_idx_l1 = st == 1 ? (uint8_t)l1 : 0;
    }
    if (st != 2 && bu(&b, 1) && mods(&b, s, 0, why) != 0)
        return -1;
    if (st == 1 && bu(&b, 1) && mods(&b, s, 1, why) != 0)
        return -1;
    if ((f->weighted_pred && st == 0) || (f->weighted_bipred_idc == 1 && st == 1))
        pwt(&b, f, s);
    if (s->nal_ref_idc) {
        if (s->nal_type == 5) {
            bu(&b, 1);
            bu(&b, 1);
        } else if (bu(&b, 1)) {
            for (;;) {
                const uint32_t op = bue(&b);

                if (op == 0 || b.bad)
                    break;
                if (op == 1 || op == 3)
                    bue(&b);
                if (op == 2)
                    bue(&b);
                if (op == 3 || op == 6)
                    bue(&b);
                if (op == 4)
                    bue(&b);
            }
        }
    }
    s->cabac_init_idc = (f->entropy && st != 2) ? (uint8_t)bue(&b) : 0;
    s->slice_qp_delta = (int8_t)bse(&b);
    if (f->deblocking_filter_control_present) {
        s->dbf_idc = (uint8_t)bue(&b);
        if (s->dbf_idc != 1) {
            s->alpha = (int8_t)bse(&b);
            s->beta = (int8_t)bse(&b);
        }
    }
    if (b.bad) {
        *why = "slice header truncated";
        return -1;
    }
    s->header_bits = (uint32_t)b.p + 8;
    hb = f->entropy ? (s->header_bits + 7) & ~7u : s->header_bits;   /* h264_fp._hb */
    k = (hb - 8) >> 3;
    s->data_start = k < rl ? map[k] : (uint32_t)nal_len;
    s->data_size = (uint32_t)nal_len - s->data_start;
    return 0;
}

/* ---------------------------------------------------------------- reference lists (h264_fp.init_ref_lists / modify_list) */
static int32_t fnw_of(const avd_h264_ref *r, uint32_t cur_fn, uint32_t max_fn)
{
    return r->frame_num > cur_fn ? (int32_t)r->frame_num - (int32_t)max_fn : (int32_t)r->frame_num;
}

void avd_h264_sort_refs(avd_h264_pic *p)
{
    uint32_t i, j;

    for (i = 1; i < p->nref; i++) {   /* stable insertion sort by decoding order */
        avd_h264_ref t = p->refs[i];

        for (j = i; j > 0 && p->refs[j - 1].order > t.order; j--)
            p->refs[j] = p->refs[j - 1];
        p->refs[j] = t;
    }
}

/* stable sort of the index list idx[0..n) by key[] ascending */
static void isort(int *idx, unsigned n, const int64_t *key)
{
    unsigned i, j;

    for (i = 1; i < n; i++) {
        const int t = idx[i];

        for (j = i; j > 0 && key[idx[j - 1]] > key[t]; j--)
            idx[j] = idx[j - 1];
        idx[j] = t;
    }
}

static unsigned init_lists(const avd_h264_pic *p, unsigned st, uint32_t max_fn, int *l0, int *l1, unsigned *n1)
{
    int sts[AVD_H264_MAX_REFS], lts[AVD_H264_MAX_REFS], before[AVD_H264_MAX_REFS], after[AVD_H264_MAX_REFS];
    int64_t key[AVD_H264_MAX_REFS];
    unsigned i, ns = 0, nl = 0, nb = 0, na = 0, n0 = 0;

    for (i = 0; i < p->nref; i++) {
        if (p->refs[i].lt)
            lts[nl++] = (int)i;
        else
            sts[ns++] = (int)i;
    }
    for (i = 0; i < p->nref; i++)
        key[i] = p->refs[i].frame_num;    /* long-term: LongTermPicNum ascending */
    isort(lts, nl, key);
    *n1 = 0;
    if (st == 0) {
        for (i = 0; i < p->nref; i++)
            key[i] = -(int64_t)fnw_of(&p->refs[i], p->frame_num, max_fn);
        isort(sts, ns, key);
        for (i = 0; i < ns; i++)
            l0[n0++] = sts[i];
        for (i = 0; i < nl; i++)
            l0[n0++] = lts[i];
        return n0;
    }
    for (i = 0; i < ns; i++) {
        const avd_h264_ref *r = &p->refs[sts[i]];

        if (r->poc < p->poc)
            before[nb++] = sts[i];
        else if (r->poc > p->poc)
            after[na++] = sts[i];
    }
    for (i = 0; i < p->nref; i++)
        key[i] = -(int64_t)p->refs[i].poc;
    isort(before, nb, key);
    for (i = 0; i < p->nref; i++)
        key[i] = p->refs[i].poc;
    isort(after, na, key);
    for (i = 0; i < nb; i++) l0[n0++] = before[i];
    for (i = 0; i < na; i++) l0[n0++] = after[i];
    for (i = 0; i < nl; i++) l0[n0++] = lts[i];
    for (i = 0; i < na; i++) l1[(*n1)++] = after[i];
    for (i = 0; i < nb; i++) l1[(*n1)++] = before[i];
    for (i = 0; i < nl; i++) l1[(*n1)++] = lts[i];
    if (*n1 > 1 && *n1 == n0 && memcmp(l0, l1, n0 * sizeof *l0) == 0) {
        const int t = l1[0];

        l1[0] = l1[1];
        l1[1] = t;
    }
    return n0;
}

static int modify(const avd_h264_pic *p, const avd_h264_slice *s, unsigned lx, int *lst, unsigned n, uint32_t max_fn, const char **why)
{
    int32_t pred = (int32_t)p->frame_num;
    unsigned m, ref_idx = 0;

    for (m = 0; m < s->n_mod[lx]; m++) {
        const unsigned idc = s->mod[lx][m].idc;
        const uint32_t v = s->mod[lx][m].v;
        int pic = -1;
        unsigned c, k, i;

        if (idc <= 1) {
            int32_t nw = idc == 0 ? pred - (int32_t)v : pred + (int32_t)v;
            int32_t pn;

            nw = nw < 0 ? nw + (int32_t)max_fn : (nw >= (int32_t)max_fn ? nw - (int32_t)max_fn : nw);
            pred = nw;
            pn = nw > (int32_t)p->frame_num ? nw - (int32_t)max_fn : nw;
            for (i = 0; i < p->nref; i++)
                if (!p->refs[i].lt && fnw_of(&p->refs[i], p->frame_num, max_fn) == pn) { pic = (int)i; break; }
        } else if (idc == 2) {
            for (i = 0; i < p->nref; i++)
                if (p->refs[i].lt && p->refs[i].frame_num == v) { pic = (int)i; break; }
        } else {
            *why = "modification idc 4/5 (MVC): not handled";
            return -1;
        }
        if (pic < 0) {
            *why = "reference list modification names a picture not in the DPB";
            return -1;
        }
        lst[n] = -1;                           /* lst = lst + [None] */
        for (c = n; c > ref_idx; c--)
            lst[c] = lst[c - 1];
        lst[ref_idx++] = pic;
        k = ref_idx;
        for (c = ref_idx; c <= n; c++)
            if (lst[c] != pic)
                lst[k++] = lst[c];
    }
    return 0;
}

int avd_h264_lists(const avd_h264_facts *f, const avd_h264_pic *p, avd_h264_slice *sl, uint32_t n, const char **why)
{
    const uint32_t max_fn = 1u << f->log2_max_frame_num;
    uint32_t i;

    for (i = 0; i < n; i++) {
        avd_h264_slice *s = &sl[i];
        int l0[AVD_H264_MAX_REFS + 33], l1[AVD_H264_MAX_REFS + 33], lst[2][34];
        unsigned n0, n1, lx, k;

        memset(s->refidx, -1, sizeof s->refidx);
        s->col = -1;
        if (s->slice_type == 2)
            continue;
        if ((unsigned)s->num_ref_idx_l0 + s->num_ref_idx_l1 > 32) {
            *why = "more than 32 list entries in one slice (l0 + l1)";
            return -1;
        }
        n0 = init_lists(p, s->slice_type, max_fn, l0, l1, &n1);
        for (lx = 0; lx < 2; lx++) {
            const unsigned want = lx ? s->num_ref_idx_l1 : s->num_ref_idx_l0;
            const int *init = lx ? l1 : l0;
            const unsigned have = lx ? n1 : n0;

            if (lx == 1 && s->slice_type != 1)
                break;
            for (k = 0; k < want; k++)
                lst[lx][k] = k < have ? init[k] : -1;
            if (s->n_mod[lx] && modify(p, s, lx, lst[lx], want, max_fn, why) != 0)
                return -1;
            for (k = 0; k < want; k++)
                s->refidx[lx][k] = (int8_t)lst[lx][k];
        }
        if (s->slice_type == 1)
            s->col = s->refidx[1][0];
    }
    return 0;
}

/* ---------------------------------------------------------------- fp */
static uint8_t *at(avd_fp *fp, uint32_t off, unsigned size)
{
    if (off + size <= sizeof fp->head)
        return fp->head + off;
    if (off >= AVD_FP_WORK_BASE && off - AVD_FP_WORK_BASE + size <= sizeof fp->wu)
        return fp->wu + (off - AVD_FP_WORK_BASE);
    return NULL;
}

static const uint8_t *cat(const avd_fp *fp, uint32_t off, unsigned size) { return at((avd_fp *)(uintptr_t)fp, off, size); }

static void w32(avd_fp *fp, uint32_t off, uint32_t v)
{
    uint8_t *p = at(fp, off, 4);

    if (p) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
}

static void w16(avd_fp *fp, uint32_t off, uint32_t v)
{
    uint8_t *p = at(fp, off, 2);

    if (p) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
}

uint32_t avd_fp_r32(const avd_fp *fp, uint32_t off)
{
    const uint8_t *p = cat(fp, off, 4);

    return p ? (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24 : 0;
}

uint16_t avd_fp_r16(const avd_fp *fp, uint32_t off)
{
    const uint8_t *p = cat(fp, off, 2);

    return p ? (uint16_t)(p[0] | p[1] << 8) : 0;
}

static void patch(avd_fp *fp, uint32_t off, unsigned buf, unsigned idx, unsigned add, unsigned add_idx, uint64_t mask, unsigned shift, uint32_t bf, unsigned size)
{
    avd_patch *p;

    if (fp->npatches >= AVD_H264_MAX_PATCHES)
        return;                                /* cannot happen with the bounds the builder checks */
    p = &fp->patches[fp->npatches++];
    p->fp_off = off;
    p->buf = (uint8_t)buf;
    p->idx = (uint16_t)idx;
    p->add = (uint8_t)add;
    p->add_idx = (uint16_t)add_idx;
    p->mask = mask;
    p->shift = (uint8_t)shift;
    p->bitfield = bf;
    p->size = (uint8_t)size;
}

/* FP.dva: a 42-bit DVA split as the VT plugin does it (vendor function pairs) */
static void dva(avd_fp *fp, uint32_t lo, uint32_t hi, unsigned buf, unsigned idx, unsigned add, unsigned shift)
{
    patch(fp, lo, buf, idx, add, 0, 0xffffffffull, shift, (uint32_t)((0xffffffffull << shift) & 0xffffffffull), 4);
    patch(fp, hi, buf, idx, add, 0, 0x3ffffffffffull, 32, 0x3ff, 4);
}

static uint32_t a64(uint32_t v) { return (v + 0x3f) & ~0x3fu; }

static int swr_stride(uint32_t width, unsigned bdl, unsigned bdc, unsigned sub_w, uint32_t *ys, uint32_t *cs)
{
    unsigned d = ((bdl > bdc ? bdl : bdc) + 1) & ~1u;

    d = (d + 7) & ~7u;                         /* mode 2 */
    if (d == 0) { *ys = a64(width); *cs = a64(2 * width / sub_w); return 0; }
    if (d == 8) { *ys = a64(2 * width); *cs = a64(4 * width / sub_w); return 0; }
    return -1;
}

static unsigned clog2(uint32_t n)
{
    unsigned b = 0;

    if (n <= 1)
        return 0;
    n--;
    while (n) { b++; n >>= 1; }
    return b;
}

int avd_h264_sizes_of(const avd_h264_facts *f, avd_h264_sizes *z)
{
    const uint32_t W = f->wmb * 16, H = f->hmb * 16, cf = f->chroma_format_idc;
    const uint32_t bd = ((uint32_t)(f->bd_luma_m8 > f->bd_chroma_m8 ? f->bd_luma_m8 : f->bd_chroma_m8) + 9) & 0x1fe;
    const uint32_t c1 = cf == 0 ? 0x10 : (cf == 3 ? 0x30 : 0x20), c2 = cf == 0 ? 0x40 : (cf == 3 ? 0xc0 : 0x80);
    uint32_t Wp, Hp, st, y;

    memset(z, 0, sizeof *z);
    z->pps_tile = 20 * f->wmb;
    z->work0 = (bd * c1 >> 3) * f->wmb;
    z->work1 = (bd * c2 >> 3) * f->wmb;
    z->work2 = 0x24 * f->wmb;
    z->sps_work = 0x24 * f->wmb;
    z->coloc_mv = 0x4c * f->wmb * f->hmb;
    z->hdr_luma = ((0x20u << (clog2((W + 31) / 32) + clog2((H + 31) / 32))) + 0x7f) & ~0x7fu;
    if (cf) {
        const uint32_t wc = W << (cf == 3), hc = (H + (cf == 1)) >> (cf == 1);

        z->hdr_chroma = ((8u << (clog2((wc + 31) / 32) + clog2((hc + 15) / 16))) + 0x7f) & ~0x7fu;
    }
    Wp = (W + 31) & ~31u;
    Hp = (H + 31) & ~31u;
    if (2 * (((H / 2) + 15) & ~15u) > Hp)
        Hp = 2 * (((H / 2) + 15) & ~15u);
    st = (Wp + 63) & ~63u;
    y = (st * Hp + 0xff) & ~0xffu;
    z->ref_stride = st;
    z->ref_chroma_off = y;
    z->ref_total = y + ((st * (Hp / 2) + 0xff) & ~0xffu);
    return swr_stride(W, f->bd_luma_m8, f->bd_chroma_m8, cf == 3 ? 1 : 2, &z->out_stride_y, &z->out_stride_c);
}

static uint32_t ref_hdr_word(uint32_t nref, int32_t d, unsigned lt)
{
    const uint32_t v = d >= 0x8000 ? 0x7fffu : (d < -0x8000 ? 0x18000u : ((uint32_t)d & 0x1ffffu));

    return ((nref - 1) & 0xf) << 28 | 0x1000000u | (lt & 1u) << 17 | v;
}

static uint32_t slice_word4(const avd_h264_slice *s, uint32_t col_flag)
{
    const unsigned st = s->slice_type;
    uint32_t w = (uint32_t)(s->cabac_init_idc & 3) << 5;

    if (st != 2)
        w |= (uint32_t)((s->num_ref_idx_l0 - 1) & 0xf) << 11;
    if (st == 1) {
        w |= (uint32_t)((s->num_ref_idx_l1 - 1) & 0xf) << 7;
        if (!s->direct_spatial)
            w |= 0x8000;
        w |= col_flag;
    } else if (st == 0) {
        w |= 0x10000;
    } else {
        w |= 0x20000;
    }
    return (w & 0x77ffffu) | 0x2d000000u;
}

int avd_h264_build_fp(const avd_h264_facts *f, const avd_h264_slice *sl, uint32_t n, const avd_h264_pic *p, avd_fp *fp, const char **why)
{
    const uint32_t W = f->wmb * 16, H = f->hmb * 16, cur = p->cur_slot, nref = p->nref;
    avd_h264_sizes z;
    uint32_t x, cmd, i, r;
    int col_loaded = -1;

    if (n < 1 || n > AVD_H264_MAX_SLICES) { *why = "slice count outside 1..60"; return -1; }
    if (nref > AVD_H264_MAX_REFS) { *why = "more than 16 references"; return -1; }
    if (avd_h264_sizes_of(f, &z) != 0) { *why = "packed 10/12-bit output (mode 1): stride formula not ported"; return -1; }
    memset(fp->head, 0, AVD_FP_SLICE_BASE + n * AVD_FP_SLICE_STRIDE);
    memset(fp->wu, 0, n * AVD_FP_WORK_STRIDE);
    fp->nslices = n;
    fp->npatches = 0;
    w32(fp, 0x10, 0);
    fp->head[0x18] = 1;
    fp->head[0x19] = 1;
    w16(fp, 0x1a, n); w16(fp, 0x1c, n); w16(fp, 0x1e, 0); w32(fp, 0x20, AVD_FP_WORK_BASE);
    w32(fp, 0x28, ((f->hmb - 1) & 0xfff) << 17 | ((f->wmb - 1) & 0xfff) << 1 | 0x10001);
    x = (uint32_t)(f->chroma_format_idc & 3) << 24 | (uint32_t)(f->separate_colour_plane & 1) << 23;
    x |= (uint32_t)(f->bd_luma_m8 & 0xf) << 19;
    if (f->chroma_format_idc)
        x |= (uint32_t)(f->bd_chroma_m8 & 0xf) << 15;
    x |= 0x2800 | (uint32_t)(f->transform_8x8 & 1) << 7 | (f->direct_8x8_inference & 1);
    w32(fp, 0x2c, x);
    cmd = 0x2db00000u | 0x2a0 | 0x40;
    if (p->idr || nref == 0)
        cmd |= 0x2000;
    cmd |= 0x1000;                             /* output mode 2: the extra linear output (fp 0x258..0x264) */
    w32(fp, 0x34, cmd);
    w32(fp, 0x38, 0x01000000); w32(fp, 0x3c, 0);
    w32(fp, 0x3c, (H - 1) << 16 | (W - 1)); w32(fp, 0x40, 0);
    w32(fp, 0x44, (uint32_t)(f->entropy & 1) << 20 | (p->idr ? 0 : 0x200000u));
    w32(fp, 0x48, (uint32_t)(f->chroma_qp_index_offset & 0x1f) << 5 | (uint32_t)(f->second_chroma_qp_index_offset & 0x1f));
    w32(fp, 0x50, 0); w32(fp, 0x54, avd_fp_r32(fp, 0x3c));
    w32(fp, 0x58, 0x30003a);
    for (i = 0; i < 15; i++) {
        dva(fp, 0x5c + 4 * i, 0x268 + 4 * i, AVD_BUF_VP_FIFO, i, AVD_ADD_ZERO, 8);
        w32(fp, 0x98 + 4 * i, (AVD_FP_FIFO_SIZE >> 9) << 9);
    }
    for (i = 0; i < 4; i++)
        dva(fp, 0xd8 + 4 * i, 0x2a8 + 4 * i, AVD_BUF_PPS_TILE, i, AVD_ADD_ZERO, 8);
    for (i = 0; i < 3; i++)
        dva(fp, 0xe8 + 4 * i, 0xe8 + 4 * i + 0x1d0, AVD_BUF_WORK, i, AVD_ADD_ZERO, 8);
    dva(fp, 0x100, 0x2d0, AVD_BUF_SPS_WORK, 0, AVD_ADD_ZERO, 8);
    dva(fp, 0x104, 0x2d4, AVD_BUF_COLOC_MV, cur, AVD_ADD_ZERO, 8);
    dva(fp, 0x108, 0x2d8, AVD_BUF_HDR_LUMA, cur, AVD_ADD_ZERO, 7);
    dva(fp, 0x10c, 0x2dc, AVD_BUF_REF_PIC, cur, AVD_ADD_REF_LUMA, 7);
    dva(fp, 0x110, 0x2e0, AVD_BUF_HDR_CHROMA, cur, AVD_ADD_ZERO, 7);
    dva(fp, 0x114, 0x2e4, AVD_BUF_REF_PIC, cur, AVD_ADD_REF_CHROMA, 7);
    for (r = 0; r < nref; r++) {
        const avd_h264_ref *rf = &p->refs[r];

        w32(fp, 0x118 + 4 * r, ref_hdr_word(nref, p->poc - rf->poc, rf->lt));
        dva(fp, 0x158 + 4 * r, 0x2e8 + 4 * r, AVD_BUF_HDR_LUMA, rf->slot, AVD_ADD_ZERO, 7);
        dva(fp, 0x198 + 4 * r, 0x328 + 4 * r, AVD_BUF_REF_PIC, rf->slot, AVD_ADD_REF_LUMA, 7);
        dva(fp, 0x1d8 + 4 * r, 0x368 + 4 * r, AVD_BUF_HDR_CHROMA, rf->slot, AVD_ADD_ZERO, 7);
        dva(fp, 0x218 + 4 * r, 0x3a8 + 4 * r, AVD_BUF_REF_PIC, rf->slot, AVD_ADD_REF_CHROMA, 7);
    }
    dva(fp, 0x258, 0x3e8, AVD_BUF_OUT, 0, AVD_ADD_OUT_LUMA, 6);
    dva(fp, 0x25c, 0x3ec, AVD_BUF_OUT, 0, AVD_ADD_OUT_CHROMA, 6);
    w32(fp, 0x260, ((z.out_stride_y >> 6) & 0xfff) << 6);
    w32(fp, 0x264, ((z.out_stride_c >> 6) & 0x1fff) << 6);
    w32(fp, 0x450, 0);
    for (i = 0; i < n; i++) {
        const avd_h264_slice *s = &sl[i];
        const uint32_t so = AVD_FP_SLICE_BASE + i * AVD_FP_SLICE_STRIDE, u = AVD_FP_WORK_BASE + i * AVD_FP_WORK_STRIDE;
        const unsigned st = s->slice_type;
        uint32_t col_flag = 0, d, ws[96], os[96], nw = 0, hb, bitoff;
        int qp;

        if (st == 1) {
            const int c = s->col;

            if (c >= 0 && !p->refs[c].col_intra) {
                if (col_loaded != c) { col_flag = 0x40000; col_loaded = c; }
            } else {
                col_flag = 0x10;
            }
        }
        w32(fp, so + 0x04, slice_word4(s, col_flag));
        if (st != 2) {
            unsigned k = 0, lx, j;

            for (lx = 0; lx < 2; lx++) {
                const uint32_t base = lx ? 0x2dc00100u : 0x2dc00000u;
                const unsigned cnt = lx ? s->num_ref_idx_l1 : s->num_ref_idx_l0;

                if (lx == 1 && st != 1)
                    break;
                for (j = 0; j < cnt; j++) {
                    const int ri = s->refidx[lx][j];

                    w32(fp, so + 8 + 4 * k, base | (j & 0xf) << 4 | (uint32_t)((ri >= 0 ? ri : 0) & 0xf));
                    k++;
                }
            }
        }
        {   /* weight_words */
            const unsigned flag = st == 0 ? f->weighted_pred : (st == 1 ? f->weighted_bipred_idc : 0);

            d = 0x2dd00000u | (flag & 3) << 6;
            if (s->has_weights)
                d |= (uint32_t)(s->luma_log2 & 7) << 3 | (f->chroma_format_idc ? (uint32_t)(s->chroma_log2 & 7) : 0);
            if (st == 1 && f->weighted_bipred_idc == 2)
                d = (d & 0x2dd000c0u) | 0x2d;
            if (s->has_weights && ((st == 0 && f->weighted_pred == 1) || (st == 1 && f->weighted_bipred_idc == 1))) {
                unsigned lx, j, c;

                for (lx = 0; lx < 2; lx++) {
                    const uint32_t lb = lx ? 0x2de06000u : 0x2de04000u, cb = lx ? 0x2de0a000u : 0x2de08000u;
                    const unsigned cnt = lx ? s->num_ref_idx_l1 : s->num_ref_idx_l0;

                    if (lx == 1 && st != 1)
                        break;
                    for (j = 0; j < cnt; j++) {
                        const avd_h264_wt *w = &s->w[lx][j];

                        if (nw + 3 > 96) { *why = "more than 96 weight words in one slice"; return -1; }
                        if (w->lflag) { ws[nw] = lb | (j & 0xf) << 9 | ((uint32_t)w->lw & 0x1ff); os[nw++] = 0x2df00000u | ((uint32_t)w->lo & 0xffff); }
                        if (w->cflag)
                            for (c = 0; c < 2; c++) { ws[nw] = cb | (j & 0xf) << 9 | c << 14 | ((uint32_t)w->cw[c] & 0x1ff); os[nw++] = 0x2df00000u | ((uint32_t)w->co[c] & 0xffff); }
                    }
                }
            }
            w32(fp, so + 0x88, nw);
            w32(fp, so + 0x8c, d);
            for (r = 0; r < nw; r++) { w32(fp, so + 0x90 + 4 * r, ws[r]); w32(fp, so + 0x210 + 4 * r, os[r]); }
        }
        qp = f->pic_init_qp_minus26 + s->slice_qp_delta;
        w32(fp, so + 0x390, (((uint32_t)(qp * 0x400 + 0x6800)) & 0x1fc00) | 0x2d900000u);
        d = s->dbf_idc ? 0 : 0x20000;
        if (s->dbf_idc != 1)
            d |= 0x10000 | (uint32_t)(s->alpha & 0xf) << 8 | (uint32_t)(s->beta & 0xf) << 12;
        w32(fp, so + 0x394, d | 0x2da00000u);
        if (col_flag == 0x40000)
            dva(fp, so + 0x398, so + 0x3b8, AVD_BUF_COLOC_MV, p->refs[s->col].slot, AVD_ADD_ZERO, 8);
        hb = f->entropy ? (s->header_bits + 7) & ~7u : s->header_bits;
        bitoff = f->entropy ? 0 : (hb & 7);
        w32(fp, so + 0x39c, bitoff << 15 | 0x2d800000u);
        patch(fp, so + 0x39c, AVD_BUF_BITSTREAM, 0, AVD_ADD_SLICE, i, 0x3ffffffffffull, 32, 0x3ff, 4);
        patch(fp, so + 0x3a4, AVD_BUF_BITSTREAM, 0, AVD_ADD_SLICE, i, 0xffffffffull, 0, 0xffffffffu, 4);
        w32(fp, so + 0x3a8, s->data_size);
        w16(fp, u + 4, i); w16(fp, u + 8, i); w16(fp, u + 0xe, i == 0 ? 0xf : 0);
        patch(fp, u + 0x16, AVD_BUF_BITSTREAM, 0, AVD_ADD_SLICE, i, 0x3ffffffffffull, 32, 0xffffffffu, 2);
        patch(fp, u + 0x18, AVD_BUF_BITSTREAM, 0, AVD_ADD_SLICE, i, 0xffffffffull, 0, 0xffffffffu, 4);
        w32(fp, u + 0x1c, avd_fp_r32(fp, so + 0x3a8)); w32(fp, u + 0x20, s->first_mb); w32(fp, u + 0x24, s->first_mb);
    }
    return 0;
}

uint32_t avd_apply_patch(uint32_t field, uint64_t dva_, uint64_t addend, uint64_t mask, unsigned shift, uint32_t bf, unsigned size)
{
    const uint32_t lim = size == 4 ? 0xffffffffu : 0xffffu;
    unsigned ffs = 0;
    uint64_t v;
    uint32_t m;

    while (ffs < 32 && !((bf >> ffs) & 1u))
        ffs++;
    v = (((dva_ + addend) & mask) >> shift) << ffs;
    m = bf & lim;
    return ((field & ~m) | ((uint32_t)v & m)) & lim;
}

void avd_fp_resolve(avd_fp *fp, const avd_va_ops *ops)
{
    uint32_t i;

    for (i = 0; i < fp->npatches; i++) {
        const avd_patch *p = &fp->patches[i];
        const uint64_t va = ops->buf_va(ops->user, p->buf, p->idx);
        const uint64_t add = ops->addend(ops->user, p->add, p->add_idx);

        if (va == 0)
            continue;
        if (p->size == 2)
            w16(fp, p->fp_off, avd_apply_patch(avd_fp_r16(fp, p->fp_off), va, add, p->mask, p->shift, p->bitfield, 2));
        else
            w32(fp, p->fp_off, avd_apply_patch(avd_fp_r32(fp, p->fp_off), va, add, p->mask, p->shift, p->bitfield, 4));
    }
}

void avd_patch_buf_name(const avd_patch *p, char *out, size_t cap)
{
    static const char *const nm[AVD_BUF_COUNT] = {"vp_fifo", "pps_tile", "work", "sps_work", "colocated_mv", "hdr_luma", "hdr_chroma", "ref_pic", "out_nv12", "bitstream"};

    if (p->buf >= AVD_BUF_COUNT)
        snprintf(out, cap, "?%u", p->buf);
    else if (p->buf == AVD_BUF_SPS_WORK || p->buf == AVD_BUF_OUT || p->buf == AVD_BUF_BITSTREAM)
        snprintf(out, cap, "%s", nm[p->buf]);
    else
        snprintf(out, cap, "%s%u", nm[p->buf], (unsigned)p->idx);
}
