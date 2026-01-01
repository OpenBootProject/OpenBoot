// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avdkmd core: AV1 (Avx) pure logic, see avd_av1.h. Sources: AVD.md "AV1 (Avx) contract (2026-11-26)" (Q1 fp layout, Q2 buffers, Q3 CDF rules), av1_fp.py
 * (a development stream af5f191c: sizes(), ref_layout(), kernel_pio(), build_frame(), decode_stream()) which this file is checked against by the host test, and the
 * kext analyses PrepareM3DecodeCommandAvx <kext address> / ConfigurePioHdrAvx <kext address> / validateAvxFields <kext address>. */
#include "avd_core.h"
#include "avd_dart.h"
#include "avd_av1.h"

static u32 ld32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static u32 ld16(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8); }
static void st32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }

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

static u64 rup(u64 n, u64 a) { return (n + a - 1u) / a * a; }

#define FLOOR64K(x) ((x) < 0x10000u ? 0x10000u : (u32)(x))
#define SLACK 0x10000u

int avd_a1_plan(u32 w, u32 h, u32 sb128, u32 npool, u32 bs_max, struct avd_a1_plan *p)
{
    u32 i, s, sb, nsb, line;
    u64 v[AVD_SEQ_BUF_COUNT], yh, ch, w32, hh, st, coff;
    for (i = 0; i < sizeof(*p) / 4; i++)
        ((u32 *)(void *)p)[i] = 0;
    if (w < 8 || w > 8192 || h < 8 || h > 8192 || (w & 1u) || (h & 1u) || sb128 > 1 || !npool || npool > AVD_A1_POOL || !bs_max || bs_max > AVD_BUF_MAX)
        return -1;
    for (i = 0; i < AVD_SEQ_BUF_COUNT; i++)
        v[i] = 0;
    sb = sb128 ? 128u : 64u;
    nsb = ((w + sb - 1u) / sb) * ((h + sb - 1u) / sb);
    yh = rup(32ull << (clog2((w + 31u) / 32u) + clog2((h + 31u) / 32u)), 128);
    ch = rup(8ull << (clog2((w + 31u) / 32u) + clog2((((h + 1u) >> 1) + 15u) / 16u)), 128);
    line = ((w + 15u) / 16u + 8u) * 64u * 2u;
    for (i = 0; i < 4; i++)
        v[AVD_A1_CDFQ0 + i] = AVD_A1_CDF;
    for (s = 0; s < npool; s++) {
        v[AVD_A1_CDF0 + s] = AVD_A1_CDF;
        v[AVD_A1_SEG0 + s] = (u64)nsb * (sb128 ? 0x180u : 0x60u);
        v[AVD_A1_MV0 + s] = (u64)nsb << (sb128 ? 10 : 8);
        v[AVD_A1_PIC(s, AVD_A1_PIC_HDR_LUMA)] = yh;
        v[AVD_A1_PIC(s, AVD_A1_PIC_HDR_CHROMA)] = ch;
    }
    for (i = 0; i < 3; i++) {
        u64 x = (u64)((w + sb - 1u) / sb) * (sb128 ? 800u : 400u);
        v[AVD_A1_WC18 + i] = x < 0x4000u ? 0x4000u : x;
    }
    {
        u64 x = (u64)((w + 15u) >> 4) * 0x14u;
        v[AVD_A1_W1668] = x < 0x4000u ? 0x4000u : x;
    }
    for (i = 0; i < 10; i++)
        v[AVD_A1_WS0 + i] = rup(4ull * line < 0x10000u ? 0x10000u : 4ull * line, 0x4000);
    for (i = 0; i < 15; i++)
        v[AVD_A1_FIFO0 + i] = AVD_A1_FIFO_SIZE;
    for (i = 0; i < AVD_SEQ_BUF_COUNT; i++) {
        if (v[i] > AVD_BUF_MAX)
            return -1;
        p->raw[i] = (u32)v[i];
    }
    p->w = w; p->h = h; p->sb128 = sb128; p->npool = npool;
    p->ls = (u32)rup((w + 1u) & ~1u, 64);
    p->out_bytes = p->ls * h + p->ls * (h / 2u);
    w32 = rup(w, 32);
    hh = rup(h, 32);
    if (2u * rup(h / 2u, 16) > hh)
        hh = 2u * rup(h / 2u, 16);
    st = rup(w32, 64);
    coff = rup(st * hh, 256);
    p->ref_stride = (u32)st;
    p->ref_chroma_off = (u32)coff;
    p->ref_total = (u32)rup(coff + st * (hh / 2u), 0x4000);
    if ((u64)p->ref_total + SLACK > AVD_BUF_MAX || (u64)p->out_bytes + SLACK > AVD_BUF_MAX)
        return -1;
    p->size[AVD_A1_FP] = AVD_A1_FP_SIZE;
    p->size[AVD_A1_BS] = bs_max + AVD_BS_PAD;
    p->size[AVD_A1_OUT] = p->out_bytes + SLACK;
    for (i = AVD_A1_FIFO0; i < AVD_A1_PIC0; i++)
        if (p->raw[i])
            p->size[i] = FLOOR64K(p->raw[i]);
    for (s = 0; s < npool; s++) {
        p->size[AVD_A1_PIC(s, AVD_A1_PIC_REF)] = p->ref_total + SLACK;
        p->size[AVD_A1_PIC(s, AVD_A1_PIC_HDR_LUMA)] = FLOOR64K(p->raw[AVD_A1_PIC(s, AVD_A1_PIC_HDR_LUMA)]);
        p->size[AVD_A1_PIC(s, AVD_A1_PIC_HDR_CHROMA)] = FLOOR64K(p->raw[AVD_A1_PIC(s, AVD_A1_PIC_HDR_CHROMA)]);
    }
    return 0;
}

/* ---- input blob ---- */

int avd_a1_split(const void *blob, u32 len, struct avd_a1_job *job)
{
    const struct avd_a1_in *in = blob;
    u64 off_f;
    if (!blob || len < sizeof(*in))
        return -1;
    if (in->magic != AVD_A1_MAGIC || in->version != AVD_A1_VERSION || !in->nframes || in->nframes > AVD_A1_FRAMES_MAX)
        return -2;
    off_f = AVD_DEC_ALIGN8(sizeof(*in));
    if (off_f + (u64)in->nframes * sizeof(struct avd_a1_frame) > len)
        return -3;
    job->in = in;
    job->fr = (const struct avd_a1_frame *)(const void *)((const u8 *)blob + off_f);
    job->blob = blob;
    job->len = len;
    return 0;
}

static int sect_ok(const struct avd_a1_job *job, u32 off, u64 size)
{
    return !(off & 7u) && (u64)off + size <= job->len && off >= AVD_DEC_ALIGN8(sizeof(struct avd_a1_in)) + job->in->nframes * (u64)sizeof(struct avd_a1_frame);
}

const char *avd_a1_ctl_check(const struct avd_a1_ctl *c, u32 ctl_size, u32 npool)
{
    u32 i;
    if (ctl_size != sizeof(*c))
        return "a frame's control block is not 32 bytes";
    if (c->pool >= npool || c->intra > 1 || c->nmf > 3 || (c->primary_slot > 7 && c->primary_slot != AVD_A1_NONE) || c->qctx > 3 ||
        c->fe_update > 1 || c->type > 3)
        return "a frame's control block has a field out of range";
    for (i = 0; i < sizeof(c->reserved); i++)
        if (c->reserved[i])
            return "a frame's control block has non-zero reserved bytes";
    if (c->intra && (c->nmf || c->primary_slot != AVD_A1_NONE || c->seg_prev != AVD_A1_NONE))
        return "an intra frame names motion-field sources, a primary reference or a previous segment map";
    for (i = 0; i < 7; i++) {
        if (c->intra ? c->ref_pool[i] != AVD_A1_NONE : (c->ref_pool[i] >= npool || c->ref_pool[i] == c->pool))
            return "a frame's reference pool slots are invalid for its type (intra: none; inter: below npool and not its own slot)";
    }
    for (i = 0; i < 3; i++)
        if (i < c->nmf ? (c->mf_pool[i] >= npool || c->mf_pool[i] == c->pool) : c->mf_pool[i] != AVD_A1_NONE)
            return "a motion-field source pool slot is invalid";
    if ((c->seg_cur != AVD_A1_NONE && c->seg_cur != c->pool) || (c->seg_prev != AVD_A1_NONE && (c->seg_prev >= npool || c->seg_prev == c->pool)))
        return "a segment-map pool slot is invalid";
    return 0;
}

const char *avd_a1_validate(const struct avd_a1_job *job, struct avd_a1_plan *plan)
{
    const struct avd_a1_in *in = job->in;
    u32 i, k, total = 0;
    const char *why;
    if (in->flags & ~(AVD_DEC_F_LEVELS2 | AVD_DEC_F_LEVELS3 | AVD_DEC_F_NO_TUNABLES | AVD_DEC_F_DART_DIAG | AVD_A1_F_DUMP_CDF | AVD_A1_F_KEEP_GOING | AVD_A1_F_BIG_WORK))
        return "unknown flag";
    if ((in->flags & AVD_DEC_F_LEVELS2) && (in->flags & AVD_DEC_F_LEVELS3))
        return "both 2 and 3 DART levels requested";
    if (in->dva_base & (AVD_DART_PG_SIZE - 1u))
        return "dva_base is not 16 KiB aligned";
    if (avd_a1_plan(in->w, in->h, in->sb128, in->npool, in->bs_max, plan) != 0)
        return "the AV1 buffer plan parameters (even size 8..8192, sb128, pool slots 1..9, bs_max) are out of range";
    if (in->flags & AVD_A1_F_BIG_WORK)
        for (i = 0; i < 10; i++)
            plan->size[AVD_A1_WS0 + i] *= 4u;
    if (in->out_size != plan->out_bytes)
        return "out_size is not the plan's output surface size";
    for (i = 0; i < AVD_SEQ_BUF_COUNT; i++)
        total += (plan->size[i] + 0x7fffu) >> 14;
    if (total > (512u << 20) >> 14)
        return "total buffer size exceeds 512 MiB";
    if (in->poke_n > AVD_A1_POKES)
        return "too many pokes";
    for (i = 0; i < in->poke_n; i++)
        if (in->poke_off[i] >= AVD_A1_HEAD || (in->poke_off[i] & 3u))
            return "a poke offset is outside the fp head or not word aligned";
    for (k = 0; k < 4; k++)
        if (in->reserved[k])
            return "reserved header words are not zero";
    if (!sect_ok(job, in->cdf_off, 4u * AVD_A1_CDF))
        return "the default CDF images are outside the input";
    for (i = 0; i < in->nframes; i++) {
        const struct avd_a1_frame *f = &job->fr[i];
        const struct avd_a1_ctl *c;
        u32 fsizes[AVD_SEQ_BUF_COUNT];
        if (f->head_size != AVD_A1_HEAD || !sect_ok(job, f->head_off, f->head_size))
            return "a frame's fp head section is outside the input or not 0x674 bytes";
        if (!f->wu_size || f->wu_size % AVD_A1_WU_SIZE || f->wu_size > AVD_A1_TILES_MAX * AVD_A1_WU_SIZE || !sect_ok(job, f->wu_off, f->wu_size))
            return "a frame's work-unit section is outside the input or not 1..256 units";
        if (!f->bs_size || f->bs_size > in->bs_max || !sect_ok(job, f->bs_off, f->bs_size))
            return "a frame's bitstream is empty, larger than bs_max or outside the input";
        if (f->npatch > AVD_PATCH_MAX || !sect_ok(job, f->patch_off, (u64)f->npatch * sizeof(struct avd_patch)))
            return "a frame's patch list is outside the input";
        if (!sect_ok(job, f->ctl_off, f->ctl_size))
            return "a frame's control block is outside the input";
        for (k = 0; k < 6; k++)
            if (f->reserved[k])
                return "a frame record's reserved words are not zero";
        c = (const struct avd_a1_ctl *)(const void *)((const u8 *)job->blob + f->ctl_off);
        why = avd_a1_ctl_check(c, f->ctl_size, in->npool);
        if (why)
            return why;
        for (k = 0; k < AVD_SEQ_BUF_COUNT; k++)
            fsizes[k] = plan->size[k];
        fsizes[AVD_A1_BS] = in->bs_max + AVD_BS_PAD;
        why = avd_patch_check_wu((const struct avd_patch *)(const void *)((const u8 *)job->blob + f->patch_off), f->npatch, AVD_A1_FP_SIZE, fsizes, AVD_SEQ_BUF_COUNT,
                                 f->head_size, AVD_A1_WU_BASE, f->wu_size);
        if (why)
            return why;
    }
    return 0;
}

/* ---- CDF slot bookkeeping ---- */

void avd_a1_cdf_init(struct avd_a1_cdfst *s)
{
    u32 i;
    for (i = 0; i < 8; i++)
        s->buf[i] = 0;
}

u32 avd_a1_cdf_in(const struct avd_a1_cdfst *s, const struct avd_a1_ctl *c)
{
    if (c->primary_slot == AVD_A1_NONE)
        return AVD_A1_CDFQ0 + (u32)c->qctx;
    return c->primary_slot < 8 ? s->buf[c->primary_slot] : 0u;
}

void avd_a1_cdf_done(struct avd_a1_cdfst *s, const struct avd_a1_ctl *c, u32 cdf_in)
{
    u32 i, saved = c->fe_update ? AVD_A1_CDF0 + (u32)c->pool : cdf_in;
    for (i = 0; i < 8; i++)
        if ((c->refresh >> i) & 1u)
            s->buf[i] = (u8)saved;
}

u32 avd_a1_cdf_idword(u32 buf)
{
    return buf >= AVD_A1_CDF0 ? buf - AVD_A1_CDF0 + 1u : 0u;
}

/* ---- fp ---- */

void avd_a1_fix_pio(u8 *fp, u32 slot)
{
    u32 b = (slot & 0x3fu) * 0x188cu, i, n = ld16(fp + 0x1a), nt = ld16(fp + 0x460) * ld16(fp + 0x462);
    st32(fp, ((b + 0x270fcu) & 0x3fffcu) | 0x5700001u);
    if (nt > AVD_A1_TILES_MAX)
        nt = AVD_A1_TILES_MAX;
    for (i = 0; i < (nt ? nt : 1u); i++)
        st32(fp + AVD_A1_TILEREC + 0xcu * i, ((b + 0x27674u) & 0x3fffcu) | 0x40001u);
    if (n > AVD_A1_TILES_MAX)
        n = AVD_A1_TILES_MAX;
    for (i = 0; i < n; i++)
        st32(fp + AVD_A1_WU_BASE + AVD_A1_WU_SIZE * i, (b + 0x276a4u) | 0x1c0001u);
    st32(fp + 0x578, 0xdf1c29u);
    st32(fp + 0x65c, 0x131d09u);
}

const char *avd_a1_poke(u8 *fp, const struct avd_a1_in *in)
{
    u32 i;
    if (in->poke_n > AVD_A1_POKES)
        return "too many pokes";
    for (i = 0; i < in->poke_n; i++) {
        u32 o = in->poke_off[i];
        if (o >= AVD_A1_HEAD || (o & 3u))
            return "a poke offset is outside the fp head or not word aligned";
        st32(fp + o, (ld32(fp + o) & ~in->poke_mask[i]) | (in->poke_val[i] & in->poke_mask[i]));
    }
    return 0;
}

const char *avd_a1_fp_validate(const u8 *fp, const struct avd_a1_plan *p, u32 wu_size, u32 bs_len)
{
    u32 n, tc, tr, j, w, h, v;
    if (ld32(fp + 4) != 3)
        return "fp[4] (codec) is not 3 (Avx = AV1)";
    n = ld16(fp + 0x1a);
    if (n < 1 || n > AVD_A1_TILES_MAX || n * AVD_A1_WU_SIZE != wu_size)
        return "fp[0x1a] (work units) is 0, above 256 or differs from the work-unit section";
    if (ld16(fp + 0x1c) != 0 || ld16(fp + 0x1e) != 0 || ld32(fp + 0x20) != AVD_A1_WU_BASE || ld32(fp + 0x24) != 0 || ld32(fp + 0x28) != 0 ||
        AVD_A1_WU_BASE + (u64)n * AVD_A1_WU_SIZE > AVD_A1_FP_SIZE)
        return "fp work-unit fields invalid (validateAvxFields, one VP group: fp[0x1c] = fp[0x1e] = 0, fp[0x20] = 0xc674)";
    if (fp[0x18] > 1 || fp[0x19] > 1)
        return "fp[0x18] / fp[0x19] are not 0 or 1";
    tc = ld16(fp + 0x460);
    tr = ld16(fp + 0x462);
    if (!tc || !tr || tc * tr != n)
        return "fp tile counts (0x460 / 0x462) differ from the work units (one work unit per tile)";
    v = ld32(fp + 0x2c);
    w = (v & 0xffffu) + 1u;
    h = (v >> 16) + 1u;
    if (w != p->w || h != p->h || ld32(fp + 0x3c) != (((h - 1u) << 16) | (w - 1u)))
        return "fp picture size (0x2c / 0x3c) differs from the plan or is inconsistent";
    if (ld32(fp + 0xe4) != ((((h + 1u) & ~1u) - 1u) << 16 | (((w + 1u) & ~1u) - 1u)))
        return "fp 0xe4 (even-rounded display size) does not match the picture size";
    if (ld32(fp + 0x368) != (((p->ls >> 6) & 0xfffu) << 6) || ld32(fp + 0x374) != (((p->ls >> 6) & 0x1fffu) << 6))
        return "fp output strides (0x368 / 0x374) differ from the plan";
    for (j = 0; j < 15; j++)
        if (ld32(fp + 0x24c + 4u * j) != AVD_A1_FIFO_SIZE)
            return "a VP FIFO size word differs from the FIFO buffer size";
    for (j = 0; j < n; j++) {
        const u8 *u = fp + AVD_A1_WU_BASE + (u64)j * AVD_A1_WU_SIZE;
        if (ld16(u + 4) != j || ld16(u + 6) != 0 || ld16(u + 0xa) != j)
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

/* the field pair names buffer `id` at byte offset `add` */
static const char *is_at(const u8 *fp, const u64 *dva, const u32 *bytes, u32 lo, u32 hi, u32 sh, u32 id, u64 add)
{
    if (!dva[id] || !bytes[id] || add >= bytes[id] || fld(fp, lo, hi, sh) != dva[id] + add || (ld32(fp + hi) & ~0x3ffu))
        return "an fp DVA field is zero or does not name the buffer (and offset) it belongs to";
    return 0;
}

static const char *is_zero(const u8 *fp, u32 lo, u32 hi)
{
    if (ld32(fp + lo) || ld32(fp + hi))
        return "an fp DVA field is not zero where the frame has no such buffer";
    return 0;
}

const char *avd_a1_fp_check(const u8 *fp, const u64 *dva, const u32 *bytes, const struct avd_a1_plan *p, const struct avd_a1_ctl *c, u32 cdf_in, u32 bs_len)
{
    u32 i, n = ld16(fp + 0x1a), pool = c->pool, x, e;
    u64 coff = p->ref_chroma_off;
    const char *why;
    if (pool >= p->npool || !cdf_in)
        return "fp check: pool slot out of range or no CDF to load (the primary reference slot holds none)";
#define CK(call) do { why = (call); if (why) return why; } while (0)
    for (i = 0; i < 15; i++)
        CK(is_at(fp, dva, bytes, 0x1d4 + 4 * i, 0x210 + 4 * i, 8, AVD_A1_FIFO0 + i, 0));
    CK(is_at(fp, dva, bytes, 0x288, 0x28c, 8, AVD_A1_CDF0 + pool, 0));
    CK(is_at(fp, dva, bytes, 0x290, 0x294, 8, cdf_in, 0));
    for (i = 0; i < 3; i++)
        CK(is_at(fp, dva, bytes, 0x298 + 4 * i, 0x2a4 + 4 * i, 8, AVD_A1_WC18 + i, 0));
    if (c->seg_cur != AVD_A1_NONE) CK(is_at(fp, dva, bytes, 0x2b0, 0x2b4, 8, AVD_A1_SEG0 + c->seg_cur, 0)); else CK(is_zero(fp, 0x2b0, 0x2b4));
    if (c->seg_prev != AVD_A1_NONE) CK(is_at(fp, dva, bytes, 0x2b8, 0x2bc, 8, AVD_A1_SEG0 + c->seg_prev, 0)); else CK(is_zero(fp, 0x2b8, 0x2bc));
    CK(is_at(fp, dva, bytes, 0x2c0, 0x2c4, 8, AVD_A1_MV0 + pool, 0));
    for (i = 0; i < 3; i++) {
        if (i < c->nmf) CK(is_at(fp, dva, bytes, 0x2c8 + 8 * i, 0x2cc + 8 * i, 8, AVD_A1_MV0 + c->mf_pool[i], 0)); else CK(is_zero(fp, 0x2c8 + 8 * i, 0x2cc + 8 * i));
    }
    CK(is_zero(fp, 0x2e0, 0x2e4));
    for (i = 0; i < 10; i++)
        CK(is_at(fp, dva, bytes, 0x2e8 + 8 * i, 0x2ec + 8 * i, 8, AVD_A1_WS0 + i, 0));
    /* the current picture */
    CK(is_at(fp, dva, bytes, 0x338, 0x33c, 7, AVD_A1_PIC(pool, AVD_A1_PIC_HDR_LUMA), 0));
    CK(is_at(fp, dva, bytes, 0x340, 0x344, 7, AVD_A1_PIC(pool, AVD_A1_PIC_REF), 0));
    CK(is_at(fp, dva, bytes, 0x348, 0x34c, 7, AVD_A1_PIC(pool, AVD_A1_PIC_HDR_CHROMA), 0));
    CK(is_at(fp, dva, bytes, 0x350, 0x354, 7, AVD_A1_PIC(pool, AVD_A1_PIC_REF), coff));
    CK(is_zero(fp, 0x358, 0x35c));
    /* the output surface: luma then chroma, both inside the output buffer */
    CK(is_at(fp, dva, bytes, 0x360, 0x364, 6, AVD_A1_OUT, 0));
    CK(is_at(fp, dva, bytes, 0x36c, 0x370, 6, AVD_A1_OUT, (u64)p->ls * p->h));
    if (!c->intra)
        CK(is_at(fp, dva, bytes, 0x378, 0x37c, 8, AVD_A1_W1668, 0)); else CK(is_zero(fp, 0x378, 0x37c));
    /* references: the buffers of the pool slot the control block names, the plane offsets of the current picture */
    for (i = 0; i < 7; i++) {
        u32 o = 0x380 + 4 * i;
        if (c->intra) {
            CK(is_zero(fp, o, o + 0x1c)); CK(is_zero(fp, o + 0x38, o + 0x54)); CK(is_zero(fp, o + 0x70, o + 0x8c)); CK(is_zero(fp, o + 0xa8, o + 0xc4));
        } else {
            u32 r = c->ref_pool[i];
            CK(is_at(fp, dva, bytes, o, o + 0x1c, 7, AVD_A1_PIC(r, AVD_A1_PIC_HDR_LUMA), 0));
            CK(is_at(fp, dva, bytes, o + 0x38, o + 0x54, 7, AVD_A1_PIC(r, AVD_A1_PIC_REF), 0));
            CK(is_at(fp, dva, bytes, o + 0x70, o + 0x8c, 7, AVD_A1_PIC(r, AVD_A1_PIC_HDR_CHROMA), 0));
            CK(is_at(fp, dva, bytes, o + 0xa8, o + 0xc4, 7, AVD_A1_PIC(r, AVD_A1_PIC_REF), coff));
        }
    }
    /* buffer-id words and the CDF replay */
    e = c->fe_update;
    if (ld32(fp + 0x568) != 0xffffffffu && !e)
        return "fp 0x568 (context_update_tile_id) must be 0xffffffff when the frame-end CDF update is off";
    if (e && ld32(fp + 0x568) >= n)
        return "fp 0x568 (context_update_tile_id) is not a tile of the frame";
    x = (e ? 0x20u : 0u) | (avd_a1_cdf_idword(cdf_in) << 6) | (e ? (pool + 1u) << 11 : 0u);
    if (ld32(fp + 0x570) != x)
        return "fp 0x570 (CDF buffer ids) does not match the control block / CDF replay";
    x = 0;
    if (c->seg_cur != AVD_A1_NONE || c->seg_prev != AVD_A1_NONE) {
        x |= 1u;
        if (c->seg_cur != AVD_A1_NONE) x |= ((u32)c->seg_cur + 1u) << 1;
        if (c->seg_prev != AVD_A1_NONE) x |= ((u32)c->seg_prev + 1u) << 6;
    }
    if (!c->intra)
        x |= 0x800u | ((pool + 1u) << 12);
    for (i = 0; i < c->nmf; i++)
        x |= 0x800u | (((u32)c->mf_pool[i] + 1u) << (17 + 5 * i));
    if (ld32(fp + 0x574) != x)
        return "fp 0x574 (segment-map / MV buffer ids) does not match the control block";
    /* tile windows inside the bitstream */
    for (i = 0; i < n; i++) {
        const u8 *u = fp + AVD_A1_WU_BASE + (u64)i * AVD_A1_WU_SIZE;
        u64 t = ((u64)(ld16(u + 0x12) & 0x3ffu) << 32) | ld32(u + 0x14);
        if (!dva[AVD_A1_BS] || t < dva[AVD_A1_BS] || t - dva[AVD_A1_BS] + ld32(u + 0x18) > bs_len)
            return "a work unit's tile window (+0x12/+0x14, +0x18 bytes) is not inside the bitstream";
    }
#undef CK
    return 0;
}

void avd_a1_build_cmd(u32 w[24], const u8 *fp, u64 fp_dva, u32 seq, u32 client)
{
    u32 i, slot = (seq & 0x3fu) * 0x188cu, lo = (u32)fp_dva, x = ld32(fp + 0x570), first = 0, nvp = 0, wo_off;
    u64 wo, v;
    for (i = 0; i < 24; i++)
        w[i] = 0;
    for (i = 0; i < 3; i++)
        if (ld16(fp + 0x1a + 2 * i)) {
            if (!nvp)
                first = i;
            nvp++;
        }
    wo_off = ld32(fp + 0x20 + 4 * first);
    wo = fp_dva + wo_off;
    w[0] = (client << 22) | ((ld32(fp + 4) & 0xfu) << 10) | 1u;
    w[1] = ((u32)(((fp_dva >> 26) & 0xffc0u) | (seq & 0x3fu)) << 16);
    w[2] = lo;
    w[4] = (fp[0x18] & 1u) | ((u32)(fp[0x19] & 1u) << 1) | ((x & 0x1fu) << 2) | (((x >> 5) & 1u) << 7) | (((x >> 6) & 0x1fu) << 8) | (((x >> 11) & 0x1fu) << 13) |
           (((x >> 16) & 1u) << 18) | (((x >> 17) & 1u) << 19);
    w[5] = ld16(fp + 0x1a) | (ld16(fp + 0x1c) << 16);
    w[6] = ld16(fp + 0x1e);
    w[7] = slot + 0x1097124u;
    w[9] = slot + 0x109712cu;
    w[11] = (u32)wo;
    w[12] = nvp >= 2 ? ld32(fp + 0x20 + 4 * (first + 1)) - wo_off : 0u;
    w[13] = slot + 0x10972ccu;
    w[14] = slot + 0x1097558u;
    w[15] = slot + 0x1097664u;
    w[16] = lo + 0x674u;
    w[17] = lo + 0x578u;
    w[18] = lo + 0x65cu;
    w[20] = (u32)((wo >> 32) & 0x3ffu) << 10;
    v = (((fp_dva + 0x674u) >> 12) & 0x3ff00000ull) | ((fp_dva + 0x578u) & 0x3ff00000000ull) | ((fp_dva * 0x400u + 0x197000ull) & 0xffc0000000000ull);
    w[21] = (u32)v;
    w[22] = (u32)(v >> 32);
    w[23] = ld32(fp + 0x574);
}
