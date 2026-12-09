// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avdkmd core: VP9 (Lgh) pure logic, see avd_vp9.h. Sources: AVD.md "VP9 (Lgh) contract (2026-11-26)" (Q1 fp layout, Q2 buffers, Q3 probabilities), vp9_fp.py
 * (a development stream ca368462: sizes(), ref_layout(), kernel_pio(), m3_command(), adapt(), Seq) which this file is checked against by the host test. */
#include "avd_core.h"
#include "avd_dart.h"
#include "avd_vp9.h"

static u32 ld32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static u32 ld16(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8); }
static void st32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }

static void mcopy(u8 *d, const u8 *s, u32 n)
{
    u32 i;
    for (i = 0; i < n; i++)
        d[i] = s[i];
}

/* ---- buffer plan ---- */

static u32 clog2(u32 n)
{
    u32 r = 0;
    if (n <= 1)
        return 0;
    for (n -= 1; n; n >>= 1)
        r++;
    return r;
}

static u64 r128(u64 n) { return (n + 127u) & ~127ull; }

#define FLOOR64K(x) ((x) < 0x10000u ? 0x10000u : (u32)(x))
#define SLACK 0x10000u

int avd_v9_plan(u32 w, u32 h, u32 tcl2, u32 trl2, u32 nslots, u32 bs_max, struct avd_v9_plan *p)
{
    u32 tc1, sb, bd2 = 8, i, s, w32, hp, ls, hc;
    u64 v[AVD_SEQ_BUF_COUNT], hl, hch;
    u32 *raw = p->raw;
    for (i = 0; i < sizeof(*p) / 4; i++)
        ((u32 *)(void *)p)[i] = 0;
    if (w < 8 || w > 8192 || h < 8 || h > 8192 || tcl2 > 6 || trl2 > 2 || !nslots || nslots > AVD_V9_SLOTS_MAX || !bs_max || bs_max > AVD_BUF_MAX)
        return -1;
    for (i = 0; i < AVD_SEQ_BUF_COUNT; i++)
        v[i] = 0;
    tc1 = (1u << tcl2) - 1u;
    sb = ((h + 63u) >> 6) * ((w + 63u) >> 6);
    v[AVD_V9_WORK_A] = (u64)((w + 15u) >> 4) * (0x20u * bd2 >> 3) + (u64)tc1 * 0x80u;
    v[AVD_V9_WORK_A + 1] = (0xc0ull << trl2) + (u64)((w + 7u) >> 3) * bd2 * 16u - 0xc0u;
    v[AVD_V9_WORK_A + 2] = (u64)((h + 7u) >> 3) * bd2 * 16u;              /* work_c */
    v[AVD_V9_WORK_A + 3] = (u64)((h + 63u) >> 2) & ~0xfull;               /* work_d */
    v[AVD_V9_WORK_A + 4] = (u64)((w + 15u) >> 4) * 0x18u + 0x1eu;         /* work_e */
    v[AVD_V9_WORK_A + 5] = (u64)bd2 * 0xc0u + (u64)(((h + 7u) >> 3) + 2u) * 0x408u; /* work_f */
    v[AVD_V9_WORK_LF] = (u64)((w + 63u) >> 6) * 0x120u + (u64)tc1 * 0x80u;
    for (i = 0; i < 4; i++)
        v[AVD_V9_PROBS0 + i] = AVD_V9_PROBS_BYTES;
    for (i = 0; i < 8; i++)
        v[AVD_V9_SEGMAP0 + i] = (u64)sb * 0x18u;
    for (i = 0; i < 5; i++)
        v[AVD_V9_MV0 + i] = (u64)sb * 0x240u;
    v[AVD_V9_COUNTS] = AVD_V9_COUNTS_BYTES;
    for (i = 0; i < 15; i++)
        v[AVD_V9_FIFO0 + i] = 0x100000u;
    hl = r128(32ull << (clog2((w + 31u) >> 5) + clog2((h + 31u) >> 5)));
    {
        u64 a = 8ull << (clog2((2u * w + 31u) >> 5) + clog2((h + 15u) >> 4)), b = 8ull << (clog2((w + 31u) >> 5) + clog2((h + 15u) >> 4));
        hch = r128(a > b ? a : b);
    }
    for (s = 0; s < nslots; s++) {
        v[AVD_V9_PIC(s, AVD_V9_PIC_HDR_LUMA)] = hl;
        v[AVD_V9_PIC(s, AVD_V9_PIC_HDR_CHROMA)] = hch;
    }
    for (i = 0; i < AVD_SEQ_BUF_COUNT; i++) {
        if (v[i] > AVD_BUF_MAX)
            return -1;
        raw[i] = (u32)v[i];
    }
    /* output surface and reference geometry */
    ls = ((w + 1u) & ~1u);
    ls = (ls + 63u) & ~63u;
    p->w = w; p->h = h; p->tcl2 = tcl2; p->trl2 = trl2; p->nslots = nslots;
    p->ls = ls; p->cs = ls;
    hc = (h + 1u) & ~1u;
    p->out_chroma_off = ls * hc;
    p->out_bytes = p->out_chroma_off + ls * (hc / 2u);
    w32 = (w + 31u) & ~31u;
    hp = (h + 31u) & ~31u;
    {
        u32 b = 2u * ((((h + 1u) >> 1) + 15u) & ~15u);
        if (b > hp)
            hp = b;
    }
    p->ref_stride = (w32 + 63u) & ~63u;
    p->ref_chroma_off = (p->ref_stride * hp + 255u) & ~255u;
    p->ref_total = p->ref_chroma_off + p->ref_stride * (hp >> 1);
    if ((u64)p->ref_total + SLACK > AVD_BUF_MAX || (u64)p->out_bytes + SLACK > AVD_BUF_MAX)
        return -1;
    /* allocation sizes */
    p->size[AVD_V9_FP] = AVD_V9_FP_SIZE;
    p->size[AVD_V9_BS] = bs_max + AVD_BS_PAD;
    p->size[AVD_V9_OUT] = p->out_bytes + SLACK;
    for (i = AVD_V9_FIFO0; i < AVD_V9_PIC0; i++)
        p->size[i] = FLOOR64K(raw[i]);
    for (s = 0; s < nslots; s++) {
        p->size[AVD_V9_PIC(s, AVD_V9_PIC_REF)] = p->ref_total + SLACK;
        p->size[AVD_V9_PIC(s, AVD_V9_PIC_HDR_LUMA)] = FLOOR64K(raw[AVD_V9_PIC(s, AVD_V9_PIC_HDR_LUMA)]);
        p->size[AVD_V9_PIC(s, AVD_V9_PIC_HDR_CHROMA)] = FLOOR64K(raw[AVD_V9_PIC(s, AVD_V9_PIC_HDR_CHROMA)]);
    }
    return 0;
}

/* ---- input blob ---- */

int avd_v9_split(const void *blob, u32 len, struct avd_v9_job *job)
{
    const struct avd_v9_in *in = blob;
    u64 off_f;
    if (!blob || len < sizeof(*in))
        return -1;
    if (in->magic != AVD_V9_MAGIC || in->version != AVD_V9_VERSION || !in->nframes || in->nframes > AVD_V9_FRAMES_MAX)
        return -2;
    off_f = AVD_DEC_ALIGN8(sizeof(*in));
    if (off_f + (u64)in->nframes * sizeof(struct avd_v9_frame) > len)
        return -3;
    job->in = in;
    job->fr = (const struct avd_v9_frame *)(const void *)((const u8 *)blob + off_f);
    job->blob = blob;
    job->len = len;
    return 0;
}

static int sect_ok(const struct avd_v9_job *job, u32 off, u64 size)
{
    return !(off & 7u) && (u64)off + size <= job->len && off >= AVD_DEC_ALIGN8(sizeof(struct avd_v9_in)) + job->in->nframes * (u64)sizeof(struct avd_v9_frame);
}

const char *avd_v9_ctl_check(const struct avd_v9_ctl *c, u32 ctl_size)
{
    const struct avd_v9_delta *dl = (const struct avd_v9_delta *)(const void *)(c + 1);
    u32 i;
    if (ctl_size < sizeof(*c) || c->ndelta > AVD_V9_DELTAS_MAX || ctl_size != sizeof(*c) + (u32)c->ndelta * sizeof(*dl))
        return "a frame's control block has the wrong size for its delta count";
    if (c->key > 1 || c->intra > 1 || c->error_res > 1 || c->reset_ctx > 3 || c->fci > 3 || c->refresh_ctx > 1 || c->parallel > 1 || c->tx_mode > 4 || c->interp > 4 ||
        c->allow_hp > 1 || c->last_was_key > 1 || c->probs_idx > 3 || c->seg_update_map > 1 || c->pad || c->pad2 || (c->key && !c->intra))
        return "a frame's control block has a field out of range";
    for (i = 0; i < c->ndelta; i++)
        if (dl[i].off >= AVD_V9_CTX || dl[i].kind > 1 || (dl[i].kind == 0 && dl[i].val > 254) || (dl[i].kind == 1 && !(dl[i].val & 1)))
            return "a probability delta is out of range";
    return 0;
}

const char *avd_v9_validate(const struct avd_v9_job *job, struct avd_v9_plan *plan)
{
    const struct avd_v9_in *in = job->in;
    u32 i, k, total = 0;
    const char *why;
    if (in->flags & ~(AVD_DEC_F_LEVELS2 | AVD_DEC_F_LEVELS3 | AVD_DEC_F_NO_TUNABLES | AVD_DEC_F_DART_DIAG | AVD_V9_F_DUMP_COUNTS | AVD_V9_F_KEEP_GOING | AVD_V9_F_BIG_HDR))
        return "unknown flag";
    if ((in->flags & AVD_DEC_F_LEVELS2) && (in->flags & AVD_DEC_F_LEVELS3))
        return "both 2 and 3 DART levels requested";
    if (in->dva_base & (AVD_DART_PG_SIZE - 1u))
        return "dva_base is not 16 KiB aligned";
    if (avd_v9_plan(in->w, in->h, in->tile_cols_log2, in->tile_rows_log2, in->nslots, in->bs_max, plan) != 0)
        return "the VP9 buffer plan parameters (size, tile logs, slots, bs_max) are out of range";
    if (in->flags & AVD_V9_F_BIG_HDR)
        for (i = 0; i < in->nslots; i++) {
            plan->size[AVD_V9_PIC(i, AVD_V9_PIC_HDR_LUMA)] *= 4u;
            plan->size[AVD_V9_PIC(i, AVD_V9_PIC_HDR_CHROMA)] *= 4u;
        }
    if (in->out_size != plan->out_bytes)
        return "out_size is not the plan's output surface size";
    for (i = 0; i < AVD_SEQ_BUF_COUNT; i++)
        total += (plan->size[i] + 0x7fffu) >> 14;
    if (total > (512u << 20) >> 14)
        return "total buffer size exceeds 512 MiB";
    for (i = 0; i < 4; i++)
        if (i < in->poke_n && (in->poke_off[i] >= AVD_V9_HEAD || (in->poke_off[i] & 3u)))
            return "a poke offset is outside the fp head or not word aligned";
    if (in->poke_n > AVD_V9_POKES)
        return "too many pokes";
    for (k = 0; k < 4; k++)
        if (in->reserved[k])
            return "reserved header words are not zero";
    for (i = 0; i < in->nframes; i++) {
        const struct avd_v9_frame *f = &job->fr[i];
        u32 fsizes[AVD_SEQ_BUF_COUNT];
        if (f->head_size != AVD_V9_HEAD || !sect_ok(job, f->head_off, f->head_size))
            return "a frame's fp head section is outside the input or not 0x40c bytes";
        if (!f->wu_size || f->wu_size % AVD_V9_WU_SIZE || f->wu_size > AVD_V9_TILES_MAX * AVD_V9_WU_SIZE || !sect_ok(job, f->wu_off, f->wu_size))
            return "a frame's work-unit section is outside the input or not 1..256 units";
        if (!f->bs_size || f->bs_size > in->bs_max || !sect_ok(job, f->bs_off, f->bs_size))
            return "a frame's bitstream is empty, larger than bs_max or outside the input";
        if (f->npatch > AVD_PATCH_MAX || !sect_ok(job, f->patch_off, (u64)f->npatch * sizeof(struct avd_patch)))
            return "a frame's patch list is outside the input";
        if (f->ctl_size < sizeof(struct avd_v9_ctl) || !sect_ok(job, f->ctl_off, f->ctl_size))
            return "a frame's control block is outside the input";
        if (f->cur_slot >= in->nslots || (f->nref != 0 && f->nref != 3))
            return "a frame's slot or reference count is out of range";
        for (k = 0; k < f->nref; k++)
            if (f->ref_slot[k] >= in->nslots || f->ref_slot[k] == f->cur_slot)
                return "a frame names a reference slot beyond nslots or its own slot";
        if (f->ref_slot[3])
            return "a frame record's fourth reference slot is not zero";
        for (k = 0; k < 5; k++)
            if (f->reserved[k])
                return "a frame record's reserved words are not zero";
        {
            const struct avd_v9_ctl *c = (const struct avd_v9_ctl *)(const void *)((const u8 *)job->blob + f->ctl_off);
            why = avd_v9_ctl_check(c, f->ctl_size);
            if (why)
                return why;
        }
        for (k = 0; k < AVD_SEQ_BUF_COUNT; k++)
            fsizes[k] = plan->size[k];
        fsizes[AVD_V9_BS] = in->bs_max + AVD_BS_PAD;
        why = avd_patch_check_wu((const struct avd_patch *)(const void *)((const u8 *)job->blob + f->patch_off), f->npatch, AVD_V9_FP_SIZE, fsizes, AVD_SEQ_BUF_COUNT,
                                 f->head_size, AVD_V9_WU_BASE, f->wu_size);
        if (why)
            return why;
    }
    return 0;
}

/* ---- fp ---- */

void avd_v9_fix_pio(u8 *fp, u32 slot)
{
    u32 b = (slot & 0x3fu) * 0x188cu, i, n = ld16(fp + 0x1a), nt = ld16(fp + 0x278) * ld16(fp + 0x27a);
    st32(fp, ((b + 0x270fcu) & 0x3fffcu) | 0x3080001u);
    if (nt > AVD_V9_TILES_MAX)
        nt = AVD_V9_TILES_MAX;
    for (i = 0; i < (nt ? nt : 1u); i++)
        st32(fp + AVD_V9_TILEREC + 0xcu * i, ((b + 0x2740cu) & 0x3fffcu) | 0x40001u);
    if (n > AVD_V9_TILES_MAX)
        n = AVD_V9_TILES_MAX;
    for (i = 0; i < (n ? n : 1u); i++)
        st32(fp + AVD_V9_WU_BASE + AVD_V9_WU_SIZE * i, (b + 0x27424u) | 0x1c0001u);
    st32(fp + 0x310, 0xdf1c29u);
    st32(fp + 0x3f4, 0x131d09u);
}

const char *avd_v9_poke(u8 *fp, const struct avd_v9_in *in)
{
    u32 i;
    if (in->poke_n > AVD_V9_POKES)
        return "too many pokes";
    for (i = 0; i < in->poke_n; i++) {
        u32 o = in->poke_off[i];
        if (o >= AVD_V9_HEAD || (o & 3u))
            return "a poke offset is outside the fp head or not word aligned";
        st32(fp + o, (ld32(fp + o) & ~in->poke_mask[i]) | (in->poke_val[i] & in->poke_mask[i]));
    }
    return 0;
}

const char *avd_v9_fp_validate(const u8 *fp, const struct avd_v9_plan *p, u32 wu_size, u32 bs_len)
{
    u32 n, tc, tr, j, w, h, v;
    if (ld32(fp + 4) != 2)
        return "fp[4] (codec) is not 2 (Lgh = VP9)";
    n = ld16(fp + 0x1a);
    if (n < 1 || n > AVD_V9_TILES_MAX || n * AVD_V9_WU_SIZE != wu_size)
        return "fp[0x1a] (work units) is 0, above 256 or differs from the work-unit section";
    if (ld16(fp + 0x1c) != 0 || ld32(fp + 0x24) != 0 || ld32(fp + 0x20) != AVD_V9_WU_BASE || AVD_V9_WU_BASE + (u64)n * AVD_V9_WU_SIZE > AVD_V9_FP_SIZE)
        return "fp work-unit fields invalid (validateLghFields: fp[0x1c] = 0, fp[0x24] = 0, fp[0x20] = 0x100c)";
    if (fp[0x18] > 1 || fp[0x19] > 1)
        return "fp[0x18] / fp[0x19] are not 0 or 1";
    tc = ld16(fp + 0x278);
    tr = ld16(fp + 0x27a);
    if (!tc || !tr || tc * tr > AVD_V9_TILES_MAX || tc > (1u << p->tcl2) || tr > (1u << p->trl2) || n > tc * tr)
        return "fp tile counts (0x278 / 0x27a) are outside the plan or fewer than the work units";
    v = ld32(fp + 0x28);
    w = (v & 0xffffu) + 1u;
    h = (v >> 16) + 1u;
    if (w > p->w || h > p->h || ld32(fp + 0x38) != v)
        return "fp picture size (0x28 / 0x38) is larger than the plan or inconsistent";
    if (ld32(fp + 0x94) != ((((w + 1u) & ~1u) - 1u) | ((((h + 1u) & ~1u) - 1u) << 16)))
        return "fp 0x94 (aligned size) does not match the picture size";
    if (ld32(fp + 0x1b0) != (((p->ls >> 6) & 0xfffu) << 6) || ld32(fp + 0x1b4) != (((p->cs >> 6) & 0x1fffu) << 6))
        return "fp output strides (0x1b0 / 0x1b4) differ from the plan";
    for (j = 0; j < 15; j++)
        if (ld32(fp + 0xe4 + 4u * j) > 0x100000u)
            return "a VP FIFO size word is larger than the FIFO buffer";
    for (j = 0; j < n; j++) {
        const u8 *u = fp + AVD_V9_WU_BASE + (u64)j * AVD_V9_WU_SIZE;
        if (ld16(u + 4) != j || ld16(u + 0xa) != j)
            return "a work unit's index words are wrong";
        if (!ld32(u + 0x18) || ld32(u + 0x18) > bs_len)
            return "a work unit's tile size is 0 or larger than the bitstream";
    }
    return 0;
}

static u64 fld(const u8 *fp, u32 lo, u32 hi, u32 shift)
{
    return ((u64)(ld32(fp + hi) & 0x3ffu) << 32) | (ld32(fp + lo) & ~((1u << shift) - 1u));
}

static int in_buf(const u64 *dva, const u32 *bytes, u32 id, u64 a)
{
    return dva[id] && bytes[id] && a >= dva[id] && a < dva[id] + bytes[id];
}

/* a field that must be non-zero and inside buffer ids [id, id + n) */
static const char *own(const u8 *fp, const u64 *dva, const u32 *bytes, u32 lo, u32 hi, u32 sh, u32 id, u32 n)
{
    u64 a = fld(fp, lo, hi, sh);
    u32 i;
    for (i = 0; i < n; i++)
        if (in_buf(dva, bytes, id + i, a))
            return 0;
    return "an fp DVA field is zero or points outside the buffer it belongs to";
}

const char *avd_v9_fp_check(const u8 *fp, const u64 *dva, const u32 *bytes, const struct avd_v9_plan *p, u32 cur_slot, const u8 *ref_slot, u32 nref, u32 probs_idx,
                            u32 bs_len)
{
    static const u16 wk[6][2] = {{0x128, 0x1fc}, {0x12c, 0x200}, {0x134, 0x208}, {0x138, 0x20c}, {0x13c, 0x210}, {0x140, 0x214}};
    u32 i, r, n = ld16(fp + 0x1a), h = ((ld32(fp + 0x28) >> 16) + 1u);
    u64 a;
    const char *why;
    u64 luma_off, chroma_off;
    if (cur_slot >= p->nslots || probs_idx > 3 || (nref != 0 && nref != 3))
        return "fp check: slot, probability index or reference count out of range";
    for (i = 0; i < 15; i++)
        if ((why = own(fp, dva, bytes, 0xa8 + 4 * i, 0x1b8 + 4 * i, 8, AVD_V9_FIFO0 + i, 1)) != 0)
            return why;
    if ((why = own(fp, dva, bytes, 0x120, 0x1f4, 8, AVD_V9_COUNTS, 1)) != 0 || (why = own(fp, dva, bytes, 0x158, 0x22c, 8, AVD_V9_WORK_LF, 1)) != 0)
        return why;
    for (i = 0; i < 6; i++)
        if ((why = own(fp, dva, bytes, wk[i][0], wk[i][1], 8, AVD_V9_WORK_A + i, 1)) != 0)
            return why;
    if ((why = own(fp, dva, bytes, 0x144, 0x218, 8, AVD_V9_PROBS0 + probs_idx, 1)) != 0 || (why = own(fp, dva, bytes, 0x148, 0x21c, 8, AVD_V9_SEGMAP0, 8)) != 0 ||
        (why = own(fp, dva, bytes, 0x14c, 0x220, 8, AVD_V9_SEGMAP0, 8)) != 0 || (why = own(fp, dva, bytes, 0x150, 0x224, 8, AVD_V9_MV0, 5)) != 0 ||
        (why = own(fp, dva, bytes, 0x154, 0x228, 8, AVD_V9_MV0, 5)) != 0)
        return why;
    if (ld32(fp + 0x130) != 0)
        return "fp 0x130 is not zero";
    /* the current picture */
    if ((why = own(fp, dva, bytes, 0x15c, 0x230, 7, AVD_V9_PIC(cur_slot, AVD_V9_PIC_HDR_LUMA), 1)) != 0 ||
        (why = own(fp, dva, bytes, 0x164, 0x238, 7, AVD_V9_PIC(cur_slot, AVD_V9_PIC_HDR_CHROMA), 1)) != 0 ||
        (why = own(fp, dva, bytes, 0x160, 0x234, 7, AVD_V9_PIC(cur_slot, AVD_V9_PIC_REF), 1)) != 0 ||
        (why = own(fp, dva, bytes, 0x168, 0x23c, 7, AVD_V9_PIC(cur_slot, AVD_V9_PIC_REF), 1)) != 0)
        return why;
    a = dva[AVD_V9_PIC(cur_slot, AVD_V9_PIC_REF)];
    luma_off = fld(fp, 0x160, 0x234, 7) - a;
    chroma_off = fld(fp, 0x168, 0x23c, 7) - a;
    if (luma_off + p->ref_chroma_off > bytes[AVD_V9_PIC(cur_slot, AVD_V9_PIC_REF)] ||
        chroma_off + (p->ref_total - p->ref_chroma_off) > bytes[AVD_V9_PIC(cur_slot, AVD_V9_PIC_REF)])
        return "the reference store planes (fp 0x160 / 0x168) do not fit in the picture buffer";
    /* references: the same four buffers of the slot the job names, the same plane offsets as the current picture */
    for (r = 0; r < 3; r++) {
        u32 lo[4] = {0x178 + 4 * r, 0x184 + 4 * r, 0x190 + 4 * r, 0x19c + 4 * r}, hi[4] = {0x240 + 4 * r, 0x24c + 4 * r, 0x258 + 4 * r, 0x264 + 4 * r};
        if (nref == 0) {
            for (i = 0; i < 4; i++)
                if (ld32(fp + lo[i]) || ld32(fp + hi[i]))
                    return "a reference field is not zero on a frame without references";
            continue;
        }
        {
            u32 s = ref_slot[r];
            u64 base;
            if (s >= p->nslots)
                return "a reference names a slot beyond nslots";
            base = dva[AVD_V9_PIC(s, AVD_V9_PIC_REF)];   /* after the bound check: s is a u8 from the job, dva[] has entries for nslots only */
            if (fld(fp, lo[0], hi[0], 7) != dva[AVD_V9_PIC(s, AVD_V9_PIC_HDR_LUMA)] || fld(fp, lo[2], hi[2], 7) != dva[AVD_V9_PIC(s, AVD_V9_PIC_HDR_CHROMA)] ||
                fld(fp, lo[1], hi[1], 7) != base + luma_off || fld(fp, lo[3], hi[3], 7) != base + chroma_off)
                return "reference planes are not the buffers of its DPB slot";
        }
    }
    /* the output surface: luma then chroma, both inside the output buffer */
    {
        u64 y = fld(fp, 0x1a8, 0x270, 6), c = fld(fp, 0x1ac, 0x274, 6), ob = dva[AVD_V9_OUT];
        u32 hc = (h + 1u) & ~1u;
        if (!in_buf(dva, bytes, AVD_V9_OUT, y) || !in_buf(dva, bytes, AVD_V9_OUT, c))
            return "an output surface DVA is outside the output buffer";
        if (y + (u64)p->ls * hc > c || c + (u64)p->cs * (hc / 2u) > ob + bytes[AVD_V9_OUT])
            return "the output surface planes overlap or do not fit in the output buffer";
    }
    /* tile windows inside the bitstream */
    for (i = 0; i < n; i++) {
        const u8 *u = fp + AVD_V9_WU_BASE + (u64)i * AVD_V9_WU_SIZE;
        u64 t = ((u64)(ld16(u + 0x12) & 0x3ffu) << 32) | ld32(u + 0x14);
        if (!dva[AVD_V9_BS] || t < dva[AVD_V9_BS] || t - dva[AVD_V9_BS] + ld32(u + 0x18) > bs_len)
            return "a work unit's tile window (+0x12/+0x14, +0x18 bytes) is not inside the bitstream";
    }
    return 0;
}

void avd_v9_build_cmd(u32 w[24], const u8 *fp, u64 fp_dva, u32 seq, u32 client)
{
    u32 i, slot = (seq & 0x3fu) * 0x188cu, lo = (u32)fp_dva, fp20 = ld32(fp + 0x20);
    u64 wo = fp_dva + fp20;
    for (i = 0; i < 24; i++)
        w[i] = 0;
    w[0] = (client << 22) | ((ld32(fp + 4) & 0xfu) << 10) | 1u;
    w[1] = ((u32)(((fp_dva >> 26) & 0xffc0u) | (seq & 0x3fu)) << 16);
    w[2] = lo;
    w[4] = (fp[0x18] & 1u) | ((u32)(fp[0x19] & 1u) << 1) | ((ld32(fp + 0x30c) & 0x7fu) << 2);
    w[5] = slot + 0x1097120u;
    w[6] = slot + 0x1097128u;
    w[7] = ld16(fp + 0x1a);
    w[8] = (u32)wo;
    w[9] = slot + 0x10971a0u;
    w[10] = slot + 0x1097370u;
    w[11] = slot + 0x1097400u;
    w[12] = lo + AVD_V9_TILEREC;
    w[13] = lo + 0x310u;
    w[14] = lo + 0x3f4u;
    w[15] = (u32)((wo >> 32) & 0x3ffu) << 20;
    w[17] = (u32)((((fp_dva + 0x310u) >> 22) & 0xffc00ull) | (((fp_dva + AVD_V9_TILEREC) >> 32) & 0x3ffull) | (((fp_dva + 0x3f4u) >> 12) & 0x3ff00000ull));
}

/* ---- probability state ---- */

void avd_v9_state_init(struct avd_v9_state *s)
{
    u32 i, k;
    for (i = 0; i < 4; i++)
        for (k = 0; k < AVD_V9_CTX; k++)
            s->ctx[i][k] = avd_v9_default_ctx[k];
    for (k = 0; k < AVD_V9_CTX; k++)
        s->used[k] = s->cur[k] = 0;
}

int avd_v9_frame_adapts(const struct avd_v9_ctl *c) { return !c->error_res && !c->parallel; }

static int inv_recenter_nonneg(int v, int m)
{
    if (v > 2 * m)
        return v;
    return (v & 1) ? m - ((v + 1) >> 1) : m + (v >> 1);
}

static u8 inv_remap_prob(u32 delta, u32 prob)
{
    int v = avd_v9_inv_map[delta], m = (int)prob - 1;
    if ((m << 1) <= 255)
        return (u8)(1 + inv_recenter_nonneg(v, m));
    return (u8)(255 - inv_recenter_nonneg(v, 254 - m));
}

void avd_v9_frame_probs(struct avd_v9_state *s, const struct avd_v9_ctl *c, const struct avd_v9_delta *dl, const u8 *head10, u8 *hw)
{
    u32 i, eff = (c->intra || c->error_res) ? 0u : c->fci;
    if (c->intra || c->error_res) { /* setup_past_independence (libvpx): reset the saved contexts, the frame then loads context 0 */
        if (c->key || c->error_res || c->reset_ctx == 3) {
            for (i = 0; i < 4; i++)
                mcopy(s->ctx[i], avd_v9_default_ctx, AVD_V9_CTX);
        } else if (c->reset_ctx == 2) {
            mcopy(s->ctx[c->fci], avd_v9_default_ctx, AVD_V9_CTX);
        }
    }
    mcopy(s->used, head10, V9_TX8);                                 /* bytes 0..9: whatever the buffer holds (segmentation probabilities) */
    mcopy(s->used + V9_TX8, s->ctx[eff] + V9_TX8, AVD_V9_CTX - V9_TX8);
    if (c->seg_update_map) {
        mcopy(s->used + V9_SEG_TREE, c->seg_tree, 7);
        mcopy(s->used + V9_SEG_PRED, c->seg_pred, 3);
    }
    for (i = 0; i < c->ndelta; i++) {
        if (dl[i].kind == 0)
            s->used[dl[i].off] = inv_remap_prob(dl[i].val, s->used[dl[i].off]);
        else
            s->used[dl[i].off] = dl[i].val;
    }
    mcopy(hw, s->used, AVD_V9_CTX);
    if (c->intra) { /* the key-frame uv_mode / partition tables replace them in the buffer the hardware reads */
        mcopy(hw + V9_UV_MODE, avd_v9_kf_uv, 90);
        mcopy(hw + V9_PARTITION, avd_v9_kf_partition, 48);
    }
    if (!avd_v9_frame_adapts(c) && c->refresh_ctx)                    /* frame_parallel / error_resilient: the post-delta context is saved directly */
        mcopy(s->ctx[eff], s->used, AVD_V9_CTX);
}

/* ---- backward adaptation (libvpx vp9_adapt_coef_probs / mode_probs / mv_probs as vp9_fp.py adapt()) ---- */

static u32 bprob(u32 n0, u32 n1)
{
    u64 den = (u64)n0 + n1, v;
    if (!den)
        return 128;
    v = ((den >> 1) + (u64)n0 * 256u) / den;
    return v < 1 ? 1u : (v > 255 ? 255u : (u32)v);
}

static u8 merge_mode(u32 pre, u32 n0, u32 n1)
{
    u64 den = (u64)n0 + n1, fac;
    if (!den)
        return (u8)pre;
    fac = 128u * (den < 20u ? den : 20u) / 20u;
    return (u8)((pre * (256u - fac) + bprob(n0, n1) * fac + 128u) >> 8);
}

static const s8 t_intra[18] = {0, 2, -9, 4, -1, 6, 8, 12, -2, 10, -4, -5, -3, 14, -8, 16, -6, -7};
static const s8 t_inter[6] = {-2, 2, 0, 4, -1, -3};
static const s8 t_part[6] = {0, 2, -1, 4, -2, -3};
static const s8 t_interp[4] = {0, 2, -1, -2};
static const s8 t_joint[6] = {0, 2, -1, 4, -2, -3};
static const s8 t_class[20] = {0, 2, -1, 4, 6, 8, -2, -3, 10, 12, -4, -5, -6, 14, 16, 18, -7, -8, -9, -10};
static const s8 t_class0[2] = {0, -1};
static const s8 t_fp[6] = {0, 2, -1, 4, -2, -3};

static u32 walk(const s8 *tree, u32 i, const u8 *pre, const u32 *cnt, u8 *out)
{
    int l = tree[i], r = tree[i + 1];
    u32 lc = l <= 0 ? cnt[-l] : walk(tree, (u32)l, pre, cnt, out), rc = r <= 0 ? cnt[-r] : walk(tree, (u32)r, pre, cnt, out);
    out[i >> 1] = merge_mode(pre[i >> 1], lc, rc);
    return lc + rc;
}

static void tree_merge(const s8 *tree, const u8 *pre, const u8 *counts, u32 off, u32 n, u8 *cur, u32 base)
{
    u32 cnt[12], q;
    for (q = 0; q < n; q++)
        cnt[q] = ld32(counts + 4u + off + 4u * q);
    walk(tree, 0, pre + base, cnt, cur + base);
}

#define U(off) ld32(counts + 4u + (off))

void avd_v9_frame_done(struct avd_v9_state *s, const struct avd_v9_ctl *c, const u8 *counts)
{
    u32 eff = (c->intra || c->error_res) ? 0u : c->fci, fac, t, p, rf, band, cx, k, m, i, j;
    const u8 *pre = s->ctx[eff];
    u8 *cur = s->cur;
    u8 keep[V9_COEF - V9_TX8 + 3];
    if (!avd_v9_frame_adapts(c))
        return;
    mcopy(keep, s->used + V9_TX8, V9_COEF - V9_TX8);
    mcopy(keep + (V9_COEF - V9_TX8), s->used + V9_SKIP, 3);
    mcopy(cur, s->used, AVD_V9_CTX);
    mcopy(cur + V9_TX8, pre + V9_TX8, AVD_V9_CTX - V9_TX8);
    if (c->intra) {
        mcopy(cur + V9_TX8, keep, V9_COEF - V9_TX8);
        mcopy(cur + V9_SKIP, keep + (V9_COEF - V9_TX8), 3);
    }
    fac = c->intra ? 112u : (c->last_was_key ? 128u : 112u);
    for (t = 0; t < 4; t++)
        for (p = 0; p < 2; p++)
            for (rf = 0; rf < 2; rf++) {
                k = 0;
                for (band = 0; band < 6; band++)
                    for (cx = 0; cx < (band == 0 ? 3u : 6u); cx++) {
                        u32 e = 0x888u + t * 0x840u + p * 0x420u + rf * 0x210u + (band == 0 ? 0u : 0x30u + (band - 1u) * 0x60u) + cx * 0x10u;
                        u32 eb = 0x48u + t * 0x210u + p * 0x108u + rf * 0x84u + (band == 0 ? 0u : 0xcu + (band - 1u) * 0x18u) + cx * 4u;
                        u32 n0 = U(e), n1 = U(e + 4), n2 = U(e + 8), ne = U(e + 12), eob = U(eb);
                        u32 ba[3], bb[3];
                        ba[0] = ne; bb[0] = eob > ne ? eob - ne : 0u;   /* libvpx: eob_branch >= the EOB_MODEL count; clamped for a broken buffer */
                        ba[1] = n0; bb[1] = n1 + n2;
                        ba[2] = n1; bb[2] = n2;
                        for (m = 0; m < 3; m++) {
                            u32 o = V9_COEF + t * 0x18cu + p * 0xc6u + rf * 99u + k * 3u + m;
                            u64 den = (u64)ba[m] + bb[m];
                            u32 cn = den < 24u ? (u32)den : 24u, f = fac * cn / 24u;
                            cur[o] = (u8)((pre[o] * (256u - f) + bprob(ba[m], bb[m]) * f + 128u) >> 8);
                        }
                        k++;
                    }
            }
    if (!c->intra) {
        for (i = 0; i < 4; i++)
            cur[V9_INTRA_INTER + i] = merge_mode(pre[V9_INTRA_INTER + i], U(0x2a40u + 8u * i), U(0x2a44u + 8u * i));
        for (i = 0; i < 5; i++)
            cur[V9_COMP_INTER + i] = merge_mode(pre[V9_COMP_INTER + i], U(0x2a60u + 8u * i), U(0x2a64u + 8u * i));
        for (i = 0; i < 5; i++)
            cur[V9_COMP_REF + i] = merge_mode(pre[V9_COMP_REF + i], U(0x2ad8u + 8u * i), U(0x2adcu + 8u * i));
        for (i = 0; i < 5; i++)
            for (j = 0; j < 2; j++) {
                u32 o = 0x2a88u + 0x10u * i + 8u * j;
                cur[V9_SINGLE_REF + 2u * i + j] = merge_mode(pre[V9_SINGLE_REF + 2u * i + j], U(o), U(o + 4));
            }
        for (i = 0; i < 7; i++)
            tree_merge(t_inter, pre, counts, 0x29a0u + 0x10u * i, 4, cur, V9_INTER_MODE + 3u * i);
        for (i = 0; i < 4; i++)
            tree_merge(t_intra, pre, counts, 0x2b00u + 0x28u * i, 10, cur, V9_Y_MODE + 9u * i);
        for (i = 0; i < 10; i++)
            tree_merge(t_intra, pre, counts, 0x2ba0u + 0x28u * i, 10, cur, V9_UV_MODE + 9u * i);
        for (i = 0; i < 16; i++)
            tree_merge(t_part, pre, counts, 0x2d30u + 0x10u * i, 4, cur, V9_PARTITION + 3u * i);
        for (i = 0; i < 3; i++)
            cur[V9_SKIP + i] = merge_mode(pre[V9_SKIP + i], U(0x2988u + 8u * i), U(0x298cu + 8u * i));
        if (c->interp == 4)
            for (i = 0; i < 4; i++)
                tree_merge(t_interp, pre, counts, 0x2a10u + 0xcu * i, 3, cur, V9_INTERP + 2u * i);
        if (c->tx_mode == 4)
            for (i = 0; i < 2; i++) {
                u32 c8[2], c16[3], c32[4];
                for (j = 0; j < 2; j++) c8[j] = U(8u * i + 4u * j);
                for (j = 0; j < 3; j++) c16[j] = U(0x10u + 0xcu * i + 4u * j);
                for (j = 0; j < 4; j++) c32[j] = U(0x28u + 0x10u * i + 4u * j);
                cur[V9_TX8 + i] = merge_mode(pre[V9_TX8 + i], c8[0], c8[1]);
                cur[V9_TX16 + 2u * i] = merge_mode(pre[V9_TX16 + 2u * i], c16[0], c16[1] + c16[2]);
                cur[V9_TX16 + 2u * i + 1] = merge_mode(pre[V9_TX16 + 2u * i + 1], c16[1], c16[2]);
                cur[V9_TX32 + 3u * i] = merge_mode(pre[V9_TX32 + 3u * i], c32[0], c32[1] + c32[2] + c32[3]);
                cur[V9_TX32 + 3u * i + 1] = merge_mode(pre[V9_TX32 + 3u * i + 1], c32[1], c32[2] + c32[3]);
                cur[V9_TX32 + 3u * i + 2] = merge_mode(pre[V9_TX32 + 3u * i + 2], c32[2], c32[3]);
            }
        tree_merge(t_joint, pre, counts, 0x2e30u, 4, cur, V9_MV_JOINT);
        for (i = 0; i < 2; i++) {
            u32 b = 0x2e40u + 0x8cu * i, o = V9_MV_COMP + 22u * i, fb = 0x2f58u + 0x30u * i, fo = V9_MV_FP + 9u * i;
            cur[o] = merge_mode(pre[o], U(b), U(b + 4));
            tree_merge(t_class, pre, counts, b + 8u, 11, cur, o + 1u);
            tree_merge(t_class0, pre, counts, b + 0x34u, 2, cur, o + 11u);
            for (j = 0; j < 10; j++)
                cur[o + 12u + j] = merge_mode(pre[o + 12u + j], U(b + 0x3cu + 8u * j), U(b + 0x40u + 8u * j));
            for (j = 0; j < 2; j++)
                tree_merge(t_fp, pre, counts, fb + 0x10u * j, 4, cur, fo + 3u * j);
            tree_merge(t_fp, pre, counts, fb + 0x20u, 4, cur, fo + 6u);
            if (c->allow_hp) {
                u32 hb = 0x2fb8u + 0x10u * i;
                cur[V9_MV_HP + 2u * i] = merge_mode(pre[V9_MV_HP + 2u * i], U(hb), U(hb + 4));
                cur[V9_MV_HP + 2u * i + 1] = merge_mode(pre[V9_MV_HP + 2u * i + 1], U(hb + 8), U(hb + 12));
            }
        }
    }
    if (c->refresh_ctx)
        mcopy(s->ctx[eff], cur, AVD_V9_CTX);
}
