// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avdkmd core: decode one H.264 frame on the Hibiscus AVD (AVD.md A3; Q2 2.2-2.4, 2.6, T2). One call allocates the DMA buffers, builds the dart-avd0
 * page tables, copies the frame params + bitstream, applies the patch list with the real DVAs, enables the DART streams, sends the 96-byte M3 decode
 * command, waits (bounded) for the frame-done record, reads the output surface back and tears everything down again.
 *
 * Cache policy: every DMA buffer and every page-table page is write-combined memory (normal non-cacheable), so the CPU never holds dirty lines of it
 * and no cache maintenance is needed; the only ordering primitive is a dsb before each MMIO write that releases the device (ops.dsb).
 *
 * Sub-step numbers (AVD_INFO_DEC_STEP / res.step): 1 validate, 2 allocate, 3 DVA + page tables, 4 populate (copy, pio headers, patches), 5 DART
 * enable, 6 command, 7 reply wait, 8 read-back, 9 DART teardown. Failures before step 5 touch no hardware. */
#include "avd_core.h"
#include "avd_dart.h"

#define MS 1000u
#define TBL_BYTES AVD_DART_PG_SIZE
#define DVA_GUARD AVD_DART_PG_SIZE /* one unmapped page between two buffers: an overrun faults in the DART instead of corrupting a neighbour */
#define DVA_SKIP 0x100000ull       /* the first MiB of the window stays unmapped */
#define DVA_DEFAULT3 0x10000000000ull /* 1 TiB: the vm-base of dart-avd0 in the ADT */
#define DVA_DEFAULT2 0x10000000ull
#define DART_SIDS_MASK 0x7u        /* SIDs 0 (avd0), 1 (piodma), 2 (adsbuf) share one table tree */

static void mzero(void *p, u32 n)
{
    u8 *b = p;
    u32 i;
    for (i = 0; i < n; i++)
        b[i] = 0;
}

static void mcopy(void *dst, const void *src, u32 n)
{
    u8 *d = dst;
    const u8 *s = src;
    u32 i;
    for (i = 0; i < n; i++)
        d[i] = s[i];
}

static u32 ld32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static u32 ld16(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8); }
static void st32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }
static void st16(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }

/* ---- input layout and validation (pure) ---- */

int avd_dec_split(const void *blob, u32 len, struct avd_dec_job *job)
{
    const u8 *b = blob;
    const struct avd_dec_in *in = blob;
    u64 off_p, off_fp, off_bs, end;
    if (!b || len < sizeof(*in))
        return -1;
    if (in->magic != AVD_DEC_MAGIC || in->version != AVD_DEC_VERSION || in->npatch > AVD_PATCH_MAX)
        return -2;
    off_p = AVD_DEC_ALIGN8(sizeof(*in));
    off_fp = AVD_DEC_ALIGN8(off_p + (u64)in->npatch * sizeof(struct avd_patch));
    off_bs = AVD_DEC_ALIGN8(off_fp + in->fp_size);
    end = off_bs + in->bs_size;
    if (in->fp_size > AVD_FP_MAX || in->bs_size > AVD_BUF_MAX || end > len)
        return -3;
    job->in = in;
    job->patches = (const struct avd_patch *)(const void *)(b + off_p);
    job->fp = b + off_fp;
    job->bs = b + off_bs;
    return 0;
}

static u32 eff_size(const struct avd_dec_in *in, u32 id)
{
    if (id == AVD_BUF_FP)
        return in->fp_size;
    if (id == AVD_BUF_BITSTREAM)
        return in->bs_size + AVD_BS_PAD;
    return in->buf_size[id];
}

static u32 round16k(u32 n) { return (n + AVD_DART_PG_SIZE - 1u) & ~(AVD_DART_PG_SIZE - 1u); }

/* the fields validateAvcFields and the command builder depend on (kext <kext address>); fp_size = bytes of fp that exist */
const char *avd_fp_validate(const u8 *fp, u32 fp_size, u32 bs_size)
{
    u32 nsl, nwu;
    if (ld32(fp + 4) != 1)
        return "fp[4] (codec) is not 1 (AVC)";
    nsl = ld16(fp + 0x1a);
    nwu = ld16(fp + 0x1c);
    if (nsl < 1 || nsl > 0x384)
        return "fp[0x1a] slice count outside 1..900";
    if (nwu < 1 || nwu > 3000 || ld16(fp + 0x1e) != 0 || ld32(fp + 0x24) != 0)
        return "fp work-unit counts invalid (VP0 1..3000, VP1 0)";
    if (ld32(fp + 0x20) != AVD_FP_MIN || AVD_FP_MIN + (u64)nwu * 0x2c > fp_size)
        return "fp[0x20] is not 0xd2a08 or the work units do not fit in fp_size";
    if (0x918 + (u64)nsl * 0x3bc > fp_size)
        return "the slice records do not fit in fp_size";
    /* the work-unit fields the M3 turns into instructions (avdM3-hibiscus vendor function): +8 = slice record index, +0x1c = slice-data bytes,
     * +0x24 = first MB of the slice (emitted as 0x2c000000 | mb / PicWidthInMbs << 12 | mb % PicWidthInMbs; +0x20 carries the same value).
     * A3 001 had the NAL length (3030) there: MB (5, 275) of an 11x9 picture. */
    {
        u32 w28 = ld32(fp + 0x28), mbs = (((w28 >> 1) & 0xfffu) + 1u) * (((w28 >> 17) & 0xfffu) + 1u), j;
        for (j = 0; j < nwu; j++) {
            const u8 *u = fp + AVD_FP_MIN + j * 0x2cu;
            if (ld16(u + 8) >= nsl)
                return "work unit names a slice record beyond fp[0x1a]";
            if (ld32(u + 0x24) >= mbs || ld32(u + 0x20) != ld32(u + 0x24))
                return "work unit +0x24 (first MB of the slice) is outside the picture or differs from +0x20";
            if (!ld32(u + 0x1c) || ld32(u + 0x1c) > bs_size)
                return "work unit +0x1c (slice-data bytes) is 0 or larger than the bitstream";
        }
    }
    return 0;
}

/* sizes[id] = bytes of buffer id (0 = not allocated); with head_size != 0 every patched field must lie in the fp head [0, head_size) or in the
 * work-unit area [wu_base, wu_base + wu_size) (A4 / VP9 sectioned fp) */
const char *avd_patch_check_wu(const struct avd_patch *patches, u32 n, u32 fp_size, const u32 *sizes, u32 nbuf, u32 head_size, u32 wu_base, u32 wu_size)
{
    u32 i;
    if (n > AVD_PATCH_MAX)
        return "too many patches";
    for (i = 0; i < n; i++) {
        const struct avd_patch *p = &patches[i];
        if (p->size != 2 && p->size != 4)
            return "patch size is not 2 or 4";
        if ((u64)p->fp_off + p->size > fp_size || (p->fp_off % p->size))
            return "patch offset outside fp or misaligned";
        if (head_size && !((u64)p->fp_off + p->size <= head_size || (p->fp_off >= wu_base && (u64)p->fp_off + p->size <= (u64)wu_base + wu_size)))
            return "patch offset outside the fp head and the work units";
        if (p->shift > 63 || !p->mask || !p->bitfield || !(p->bitfield & (p->size == 4 ? 0xffffffffu : 0xffffu)) || p->pad)
            return "patch shift, mask or bitfield invalid";
        if (p->buf >= nbuf || p->buf == AVD_BUF_FP || sizes[p->buf] == 0)
            return "patch names a buffer that is not allocated";
        if (p->addend >= sizes[p->buf])
            return "patch addend is outside its buffer";
    }
    return 0;
}

const char *avd_patch_check(const struct avd_patch *patches, u32 n, u32 fp_size, const u32 *sizes, u32 nbuf, u32 head_size, u32 wu_size)
{
    return avd_patch_check_wu(patches, n, fp_size, sizes, nbuf, head_size, AVD_FP_MIN, wu_size);
}

const char *avd_dec_validate(const struct avd_dec_in *in, const struct avd_patch *patches, const u8 *fp)
{
    u32 i, total = 0;
    const char *why;
    if (in->magic != AVD_DEC_MAGIC || in->version != AVD_DEC_VERSION)
        return "bad magic or version";
    if (in->flags & ~(AVD_DEC_F_LEVELS2 | AVD_DEC_F_LEVELS3 | AVD_DEC_F_NO_TUNABLES | AVD_DEC_F_DART_DIAG))
        return "unknown flag";
    if ((in->flags & AVD_DEC_F_LEVELS2) && (in->flags & AVD_DEC_F_LEVELS3))
        return "both 2 and 3 DART levels requested";
    if (in->fp_size < AVD_FP_MIN + 0x2c || in->fp_size > AVD_FP_MAX || (in->fp_size & 3))
        return "fp_size outside 0xd2a34 .. 0x113148";
    if (!in->bs_size || in->bs_size > AVD_BUF_MAX)
        return "bs_size is zero or too large";
    if (!in->out_size || in->out_size > in->buf_size[AVD_BUF_OUT])
        return "out_size is zero or larger than the output buffer";
    if (in->npatch > AVD_PATCH_MAX)
        return "too many patches";
    for (i = 0; i < AVD_BUF_COUNT; i++) {
        u32 s = eff_size(in, i);
        if (s > AVD_BUF_MAX)
            return "a buffer is larger than 64 MiB";
        total += (s + 0x7fffu) >> 14; /* pages, coarse */
    }
    if (total > (320u << 20) >> 14)
        return "total buffer size exceeds 320 MiB";
    if (in->dva_base & (AVD_DART_PG_SIZE - 1))
        return "dva_base is not 16 KiB aligned";
    why = avd_fp_validate(fp, in->fp_size, in->bs_size);
    if (why)
        return why;
    {
        u32 sizes[AVD_BUF_COUNT];
        for (i = 0; i < AVD_BUF_COUNT; i++)
            sizes[i] = eff_size(in, i);
        why = avd_patch_check(patches, in->npatch, in->fp_size, sizes, AVD_BUF_COUNT, 0, 0);
        if (why)
            return why;
    }
    return 0;
}

/* AppleAVDCommandPatcher::patchCommand (kext <kext address>):
 * v = (((dva + addend) & mask) >> shift) << (ffs(bitfield) - 1); field = (field & ~bitfield) | (v & bitfield), on a 4 or 2 byte field. */
int avd_apply_patch(u8 *fp, u32 fp_size, const struct avd_patch *p, u64 dva)
{
    u64 v;
    u32 bf, sh = 0, field, m;
    if ((p->size != 2 && p->size != 4) || (u64)p->fp_off + p->size > fp_size || (p->fp_off % p->size) || !p->mask || !p->bitfield || p->shift > 63)
        return -1;
    v = ((dva + p->addend) & p->mask) >> p->shift;
    bf = p->bitfield;
    while (!((bf >> sh) & 1u))
        sh++;
    v <<= sh;
    m = p->size == 4 ? bf : (bf & 0xffffu);
    if (p->size == 4) {
        field = ld32(fp + p->fp_off);
        field = (field & ~m) | ((u32)v & m);
        st32(fp + p->fp_off, field);
    } else {
        field = ld16(fp + p->fp_off);
        field = (field & ~m) | ((u32)v & m);
        st16(fp + p->fp_off, field);
    }
    return 0;
}

/* The AVC DVA fields of the fp as (low word offset, low shift, high word offset); plugin 0xc53f8 / 0xc42c8 / 0xc7b44 vendor function pairs. The low word
 * holds DVA bits [shift..31] in place, the high word DVA bits [32..41] in its bits 0-9. */
struct dva_field { u16 lo, hi; u8 shift, n, step; };
static const struct dva_field dva_fields[] = {
    {0x5c, 0x268, 8, 15, 4},   /* VP instruction FIFOs */
    {0xd4, 0x2a4, 8, 1, 0},    /* fp 0x34 bit 19 buffer */
    {0xd8, 0x2a8, 8, 4, 4},    /* pps tiles */
    {0xe8, 0x2b8, 8, 5, 4},    /* work0..2 (+ 0xf4/0xf8, unused for AVC) */
    {0x100, 0x2d0, 8, 1, 0}, {0x104, 0x2d4, 8, 1, 0},
    {0x108, 0x2d8, 7, 4, 4},   /* current picture: header Y, luma, header C, chroma */
    {0x158, 0x2e8, 7, 16, 4}, {0x198, 0x328, 7, 16, 4}, {0x1d8, 0x368, 7, 16, 4}, {0x218, 0x3a8, 7, 16, 4},   /* references */
    {0x258, 0x3e8, 6, 2, 4},   /* output luma / chroma */
};

static int dva_owner(u64 a, const u64 *dva, const u32 *bytes, u32 n)
{
    u32 i;
    for (i = 0; i < n; i++)
        if (bytes[i] && a >= dva[i] && a < dva[i] + bytes[i])
            return (int)i;
    return -1;
}

const char *avd_fp_dva_check(const u8 *fp, u32 fp_size, const u64 *dva, const u32 *bytes, u32 n, u32 bs, u32 bs_len)
{
    u32 i, k, nsl, nwu;
    for (i = 0; i < sizeof(dva_fields) / sizeof(dva_fields[0]); i++)
        for (k = 0; k < dva_fields[i].n; k++) {
            u32 lo = ld32(fp + dva_fields[i].lo + k * dva_fields[i].step), hi = ld32(fp + dva_fields[i].hi + k * dva_fields[i].step) & 0x3ffu;
            u64 a = ((u64)hi << 32) | (lo & ~((1u << dva_fields[i].shift) - 1u));
            if (!a)
                continue;
            if (!(lo & ~((1u << dva_fields[i].shift) - 1u)) && hi)
                return "an fp DVA field has its high part set but no low word";
            if (dva_owner(a, dva, bytes, n) < 0)
                return "an fp DVA field points outside every buffer";
        }
    nsl = ld16(fp + 0x1a);
    nwu = ld16(fp + 0x1c);
    if (AVD_FP_MIN + (u64)nwu * 0x2c > fp_size || 0x918 + (u64)nsl * 0x3bc > fp_size)
        return "slice records or work units beyond fp_size";
    for (i = 0; i < nsl; i++) {
        const u8 *r = fp + 0x918 + i * 0x3bcu;
        u64 a = ((u64)(ld32(r + 0x39c) & 0x3ffu) << 32) | ld32(r + 0x3a4), w = ((u64)(ld32(r + 0x3b8) & 0x3ffu) << 32) | (ld32(r + 0x398) & ~0xffu);
        if (dva_owner(a, dva, bytes, n) != (int)bs || a - dva[bs] + ld32(r + 0x3a8) > bs_len)
            return "a slice record's data window (+0x39c/+0x3a4, +0x3a8 bytes) is not inside the bitstream";
        if (w && dva_owner(w, dva, bytes, n) < 0)
            return "a slice record's work buffer (+0x398/+0x3b8) points outside every buffer";
    }
    for (i = 0; i < nwu; i++) {
        const u8 *u = fp + AVD_FP_MIN + i * 0x2cu, *r = fp + 0x918 + ld16(u + 8) * 0x3bcu;
        u64 a = ((u64)(ld16(u + 0x16) & 0x3ffu) << 32) | ld32(u + 0x18);
        if (a != (((u64)(ld32(r + 0x39c) & 0x3ffu) << 32) | ld32(r + 0x3a4)) || ld32(u + 0x1c) != ld32(r + 0x3a8))
            return "a work unit's slice data (+0x16/+0x18, +0x1c) disagrees with its slice record";
    }
    return 0;
}

/* B1 part 2 (agxkmd node 1, dart-avd0 mirror: DVA = the process GPU VA). The fp was assembled from the UMD's sections; the KMD wrote the 15 FIFO fields
 * (kernel range). Every other non-zero DVA field must lie outside the kernel range [kva, kva + kbytes) and its first byte must be mapped in the process
 * (mapped(ctx, va, 1)); the FIFO fields must lie inside the kernel range; every slice data window inside [bs, bs + bs_len); each slice work buffer
 * likewise outside the kernel range and mapped; each work unit agrees with its slice record. NULL = ok. Pure. */
const char *avd_fp_va_check(const u8 *fp, u32 fp_size, u64 kva, u64 kbytes, u64 bs, u32 bs_len, int (*mapped)(void *ctx, u64 va, u64 bytes), void *ctx)
{
    u32 i, k, nsl, nwu;
    for (i = 0; i < sizeof(dva_fields) / sizeof(dva_fields[0]); i++)
        for (k = 0; k < dva_fields[i].n; k++) {
            u32 lo = ld32(fp + dva_fields[i].lo + k * dva_fields[i].step), hi = ld32(fp + dva_fields[i].hi + k * dva_fields[i].step) & 0x3ffu;
            u64 a = ((u64)hi << 32) | (lo & ~((1u << dva_fields[i].shift) - 1u));
            int in_k = a >= kva && a - kva < kbytes;
            if (!a)
                continue;
            if (!(lo & ~((1u << dva_fields[i].shift) - 1u)) && hi)
                return "an fp DVA field has its high part set but no low word";
            if (i == 0) {
                if (!in_k)
                    return "a VP FIFO field is not a kernel FIFO";
                continue;
            }
            if (in_k)
                return "an fp DVA field points into the kernel range";
            if (!mapped(ctx, a, 1))
                return "an fp DVA field is not mapped in the process";
        }
    nsl = ld16(fp + 0x1a);
    nwu = ld16(fp + 0x1c);
    if (AVD_FP_MIN + (u64)nwu * 0x2c > fp_size || 0x918 + (u64)nsl * 0x3bc > fp_size)
        return "slice records or work units beyond fp_size";
    for (i = 0; i < nsl; i++) {
        const u8 *r = fp + 0x918 + i * 0x3bcu;
        u64 a = ((u64)(ld32(r + 0x39c) & 0x3ffu) << 32) | ld32(r + 0x3a4), w = ((u64)(ld32(r + 0x3b8) & 0x3ffu) << 32) | (ld32(r + 0x398) & ~0xffu);
        if (a < bs || a - bs > bs_len || (u64)ld32(r + 0x3a8) > bs_len - (a - bs))
            return "a slice record's data window (+0x39c/+0x3a4, +0x3a8 bytes) is not inside the bitstream";
        if (w && ((w >= kva && w - kva < kbytes) || !mapped(ctx, w, 1)))
            return "a slice record's work buffer (+0x398/+0x3b8) is not mapped in the process or points into the kernel range";
    }
    for (i = 0; i < nwu; i++) {
        const u8 *u = fp + AVD_FP_MIN + i * 0x2cu, *r = fp + 0x918 + ld16(u + 8) * 0x3bcu;
        u64 a = ((u64)(ld16(u + 0x16) & 0x3ffu) << 32) | ld32(u + 0x18);
        if (ld16(u + 8) >= nsl)
            return "work unit names a slice record beyond fp[0x1a]";
        if (a != (((u64)(ld32(r + 0x39c) & 0x3ffu) << 32) | ld32(r + 0x3a4)) || ld32(u + 0x1c) != ld32(r + 0x3a8))
            return "a work unit's slice data (+0x16/+0x18, +0x1c) disagrees with its slice record";
    }
    return 0;
}

/* the kernel-owned FIFO fields: pointer i at fp 0x5c + 4i (DVA bits 8..31) / high 0x268 + 4i (bits 32..41), size fp 0x98 + 4i (h264_fp.py: (size >> 9) << 9) */
void avd_fp_set_fifos(u8 *fp, const u64 *fifo_dva, u32 fifo_bytes)
{
    u32 i;
    for (i = 0; i < 15; i++) {
        st32(fp + 0x5c + 4 * i, (u32)fifo_dva[i] & ~0xffu);
        st32(fp + 0x268 + 4 * i, (u32)(fifo_dva[i] >> 32) & 0x3ffu);
        st32(fp + 0x98 + 4 * i, (fifo_bytes >> 9) << 9);
    }
}

/* CAvdApCommHibiscus::ConfigurePioHdrAvc (kext <kext address>): the PIO header words the kernel writes into the fp for M3 slot `slot` */
void avd_fix_pio(u8 *fp, u32 slot)
{
    u32 b = (slot & 0x3f) * 0x188c, i, nsl = ld16(fp + 0x1a), nw = ld16(fp + 0x1c), nw1 = ld16(fp + 0x1e);
    st32(fp, (b + 0x270fcu) | 0x44c0001u);
    st32(fp + 0x454, 0x1df0445u);
    st32(fp + 0x638, 0x1df0445u);
    for (i = 0; i < (nsl ? nsl : 1u); i++)
        st32(fp + 0x918 + (u64)i * 0x3bc, ((b + 0x27550u) & 0x3fffcu) | 0x3b40001u);
    for (i = 0; i < (nw ? nw : 1u); i++)
        st32(fp + AVD_FP_MIN + (u64)i * 0x2c, ((b + 0x287fcu) & 0x3fffcu) | 0x240001u);
    for (i = 0; i < nw1; i++)
        st32(fp + AVD_FP_MIN + (u64)(i + 3000u) * 0x2c, ((b + 0x287fcu) & 0x3fffcu) | 0x240001u);
    st32(fp + 0x81c, 0xdf1c29u);
    st32(fp + 0x900, 0x131d09u);
}

/* The 24-word M3 decode command: AVDDecodeOneFrame (word 0..3, kext <kext address>) + CAvdApCommHibiscus::PrepareM3DecodeCommandAvc
 * (<kext address>, constants read from the kext: 0x638 / 0x918, 0x81c / 0x900, M3 slot offsets 0x1097154 / 0x10974e8). The PrepareM3 code
 * addresses the record from +0x10, so its offsets are shifted by 0x10 against the AVD.md 2.4 table (AVD.md A3 build, section on the command). */
void avd_build_decode_cmd(u32 w[24], const u8 *fp, u64 fp_dva, u32 seq, u32 client)
{
    u32 i, fp450 = ld32(fp + 0x450), fp20 = ld32(fp + 0x20), lo = (u32)fp_dva, so = (seq & 0x3f) * 0x188cu;
    u64 hi1, hi2;
    for (i = 0; i < 24; i++)
        w[i] = 0;
    w[0] = (client << 22) | ((ld32(fp + 4) & 0xf) << 10) | 1u;                 /* type 1 = decode, resend flag 0x200 not set */
    w[1] = ((u32)(((fp_dva >> 26) & 0xffc0u) | (seq & 0x3f)) << 16) | 0u;      /* u16 +4 = frame-param slot 0, u16 +6 = seq | DVA[41:32] << 6 */
    w[2] = lo;
    w[3] = ld32(fp + 0x10);
    w[4] = (fp[0x18] & 1u) | ((fp[0x19] & 1u) << 1) | ((fp450 & 0x7fu) << 2) | (ld16(fp + 0x1a) << 16);
    w[5] = ld16(fp + 0x1c);
    w[7] = so + 0x1097120u;
    w[8] = lo + 0x454u;
    w[9] = w[7] + 0xcu;
    w[10] = lo + 0x638u;
    w[11] = lo + 0x918u;
    w[12] = lo + fp20;
    w[14] = so + 0x1097154u;
    w[15] = so + 0x10974e8u;
    w[16] = so + 0x1097544u;
    w[17] = lo + 0x81cu;
    w[18] = lo + 0x900u;
    hi1 = (((fp_dva + 0x454) >> 22) & 0xffc00ull) | ((fp_dva + 0x638) & 0x3ff00000000ull) | ((fp_dva * 0x400 + 0x246000ull) & 0xffc0000000000ull) |
          ((((fp_dva + fp20) >> 32) & 0x3ffull) << 52);
    hi2 = ((fp_dva * 0x400 + 0x240000ull) & 0xffc0000000000ull) | ((fp_dva + 0x81c) & 0x3ff00000000ull);
    w[19] = (u32)hi1;
    w[20] = (u32)(hi1 >> 32);
    w[21] = (u32)hi2;
    w[22] = (u32)(hi2 >> 32);
}

/* ---- A4a: references and the sequence input (pure) ---- */

static u64 fld(const u8 *fp, u32 lo, u32 hi, u32 shift)
{
    return ((u64)(ld32(fp + hi) & 0x3ffu) << 32) | (ld32(fp + lo) & ~((1u << shift) - 1u));
}

/* After the patches. The current picture's MV store and tile-header stores (fp 0x104 / 0x108 / 0x110) and its reference store (0x10c / 0x114) must
 * be the buffers of cur_slot; reference r (fp 0x118 + 4r header, planes 0x158 / 0x198 / 0x1d8 / 0x218 + 4r) must be the same four buffers of
 * ref_slot[r] with the current picture's plane offsets; the header count ((word 0 >> 28) + 1, what the M3 forwards, avdM3-hibiscus vendor function
 * case 6) must be nref; entries >= nref zero; each slice list word (0x2dc....) names a reference < nref; a slice co-located MV store (+0x398) is
 * the MV store of a reference slot. dva[id] = DVA of buffer id (0 = not allocated). NULL = ok. */
const char *avd_fp_ref_check(const u8 *fp, const u64 *dva, u32 nbuf, u32 cur_slot, const u8 *ref_slot, u32 nref, u32 nslots)
{
    u32 r, i, k, nsl = ld16(fp + 0x1a);
    u64 rp, lo_off, ch_off;
    if (nbuf < AVD_SEQ_BUF_COUNT || cur_slot >= nslots || nslots > AVD_SEQ_SLOTS || nref > 16)
        return "reference check: slot numbers out of range";
    rp = dva[AVD_SLOT_BUF(cur_slot, AVD_SLOT_REF)];
    if (!rp || fld(fp, 0x104, 0x2d4, 8) != dva[AVD_SLOT_BUF(cur_slot, AVD_SLOT_COLOC)] || fld(fp, 0x108, 0x2d8, 7) != dva[AVD_SLOT_BUF(cur_slot, AVD_SLOT_HDR_LUMA)] ||
        fld(fp, 0x110, 0x2e0, 7) != dva[AVD_SLOT_BUF(cur_slot, AVD_SLOT_HDR_CHROMA)] || fld(fp, 0x10c, 0x2dc, 7) < rp || fld(fp, 0x114, 0x2e4, 7) < rp)
        return "the current picture fields (fp 0x104..0x114) are not the buffers of its DPB slot";
    lo_off = fld(fp, 0x10c, 0x2dc, 7) - rp;
    ch_off = fld(fp, 0x114, 0x2e4, 7) - rp;
    if ((ld32(fp + 0x118) ? (ld32(fp + 0x118) >> 28) + 1u : 0u) != nref)
        return "fp 0x118 reference count differs from the frame's reference list";
    for (r = 0; r < 16; r++) {
        u64 a0 = fld(fp, 0x158 + 4 * r, 0x2e8 + 4 * r, 7), a1 = fld(fp, 0x198 + 4 * r, 0x328 + 4 * r, 7), a2 = fld(fp, 0x1d8 + 4 * r, 0x368 + 4 * r, 7),
            a3 = fld(fp, 0x218 + 4 * r, 0x3a8 + 4 * r, 7);
        u32 h = ld32(fp + 0x118 + 4 * r), s;
        if (r >= nref) {
            if (a0 || a1 || a2 || a3 || h)
                return "a reference entry beyond the count is not zero";
            continue;
        }
        s = ref_slot[r];
        if (s >= nslots || s == cur_slot)
            return "a reference names the current slot or a slot beyond nslots";
        for (k = 0; k < r; k++)
            if (ref_slot[k] == s)
                return "two references name the same DPB slot";
        if ((h >> 28) + 1u != nref || !(h & 0x1000000u))
            return "a reference header word has the wrong count or lacks bit 24";
        if (a0 != dva[AVD_SLOT_BUF(s, AVD_SLOT_HDR_LUMA)] || a1 != dva[AVD_SLOT_BUF(s, AVD_SLOT_REF)] + lo_off ||
            a2 != dva[AVD_SLOT_BUF(s, AVD_SLOT_HDR_CHROMA)] || a3 != dva[AVD_SLOT_BUF(s, AVD_SLOT_REF)] + ch_off)
            return "reference planes are not the buffers of its DPB slot";
    }
    for (i = 0; i < nsl; i++) {
        const u8 *rec = fp + 0x918 + i * 0x3bcu;
        u64 col = fld(rec, 0x398, 0x3b8, 8);
        for (k = 0; k < 32; k++) {
            u32 w = ld32(rec + 8 + 4 * k);
            if ((w >> 20) == 0x2dcu && (w & 0xfu) >= (nref ? nref : 1u))
                return "a slice reference-list word names a reference beyond the count";
        }
        if (col) {
            for (k = 0; k < nref; k++)
                if (col == dva[AVD_SLOT_BUF(ref_slot[k], AVD_SLOT_COLOC)])
                    break;
            if (k == nref)
                return "a slice co-located MV store (+0x398) is not the MV store of a reference";
        }
    }
    return 0;
}

int avd_seq_split(const void *blob, u32 len, struct avd_seq_job *job)
{
    const struct avd_seq_in *in = blob;
    u64 off_f;
    if (!blob || len < sizeof(*in))
        return -1;
    if (in->magic != AVD_SEQ_MAGIC || in->version != AVD_SEQ_VERSION || !in->nframes || in->nframes > AVD_SEQ_FRAMES_MAX)
        return -2;
    off_f = AVD_DEC_ALIGN8(sizeof(*in));
    if (off_f + (u64)in->nframes * sizeof(struct avd_seq_frame) > len)
        return -3;
    job->in = in;
    job->fr = (const struct avd_seq_frame *)(const void *)((const u8 *)blob + off_f);
    job->blob = blob;
    job->len = len;
    return 0;
}

static u32 seq_size(const struct avd_seq_in *in, u32 id)
{
    if (id == AVD_BUF_FP)
        return AVD_FP_MAX;
    if (id == AVD_BUF_BITSTREAM)
        return in->bs_max + AVD_BS_PAD;
    return in->buf_size[id];
}

static int sect_ok(const struct avd_seq_job *job, u32 off, u64 size)
{
    return !(off & 7u) && (u64)off + size <= job->len && off >= AVD_DEC_ALIGN8(sizeof(struct avd_seq_in)) + job->in->nframes * (u64)sizeof(struct avd_seq_frame);
}

/* header, sizes and every frame record (sections inside the blob, patches against the buffer sizes, slots); the fp content is checked after it
 * is assembled (avd_fp_validate, avd_fp_dva_check, avd_fp_ref_check). NULL = ok. */
const char *avd_seq_validate(const struct avd_seq_job *job)
{
    const struct avd_seq_in *in = job->in;
    u32 i, s, k, total = 0, sizes[AVD_SEQ_BUF_COUNT];
    const char *why;
    if (in->flags & ~(AVD_DEC_F_LEVELS2 | AVD_DEC_F_LEVELS3 | AVD_DEC_F_NO_TUNABLES | AVD_DEC_F_DART_DIAG | AVD_SEQ_F_DUMP_REF | AVD_SEQ_F_ZERO_SLOT | AVD_SEQ_F_KEEP_GOING))
        return "unknown flag";
    if ((in->flags & AVD_DEC_F_LEVELS2) && (in->flags & AVD_DEC_F_LEVELS3))
        return "both 2 and 3 DART levels requested";
    if (!in->nslots || in->nslots > AVD_SEQ_SLOTS)
        return "nslots outside 1..17";
    if (!in->bs_max || in->bs_max > AVD_BUF_MAX)
        return "bs_max is zero or too large";
    if (in->dva_base & (AVD_DART_PG_SIZE - 1))
        return "dva_base is not 16 KiB aligned";
    if (!in->out_size || in->out_size > in->buf_size[AVD_BUF_OUT])
        return "out_size is zero or larger than the output buffer";
    if (!(in->flags & AVD_SEQ_F_DUMP_REF) && in->ref_dump)
        return "ref_dump without AVD_SEQ_F_DUMP_REF";
    for (i = 0; i < AVD_SEQ_BUF_COUNT; i++) {
        sizes[i] = seq_size(in, i);
        if (sizes[i] > AVD_BUF_MAX)
            return "a buffer is larger than 64 MiB";
        total += (sizes[i] + 0x7fffu) >> 14;
    }
    if (total > (512u << 20) >> 14)
        return "total buffer size exceeds 512 MiB";
    for (s = 0; s < AVD_SEQ_SLOTS; s++)
        for (k = 0; k < 4; k++)
            if ((s < in->nslots) != (sizes[AVD_SLOT_BUF(s, k)] != 0))
                return "the four buffers of every slot below nslots must be allocated, none above";
    for (s = 0; s < in->nslots; s++)
        if (in->ref_dump > sizes[AVD_SLOT_BUF(s, AVD_SLOT_REF)])
            return "ref_dump is larger than a reference store";
    for (i = 0; i < in->nframes; i++) {
        const struct avd_seq_frame *f = &job->fr[i];
        if (f->head_size < 0x918u + 0x3bcu || f->head_size > AVD_FP_MIN || (f->head_size & 3) || !sect_ok(job, f->head_off, f->head_size))
            return "a frame's fp head section is outside the input or not 0xcd4..0xd2a08 bytes";
        if (!f->wu_size || f->wu_size % 0x2cu || f->wu_size > 3000u * 0x2cu || !sect_ok(job, f->wu_off, f->wu_size))
            return "a frame's work-unit section is outside the input or not 1..3000 units";
        if (!f->bs_size || f->bs_size > in->bs_max || !sect_ok(job, f->bs_off, f->bs_size))
            return "a frame's bitstream is empty, larger than bs_max or outside the input";
        if (f->npatch > AVD_PATCH_MAX || !sect_ok(job, f->patch_off, (u64)f->npatch * sizeof(struct avd_patch)))
            return "a frame's patch list is outside the input";
        if (f->cur_slot >= in->nslots || f->nref > 16)
            return "a frame's slot or reference count is out of range";
        for (k = 0; k < f->nref; k++)
            if (f->ref_slot[k] >= in->nslots || f->ref_slot[k] == f->cur_slot)
                return "a frame names a reference slot beyond nslots or its own slot";
        for (k = 0; k < 4; k++)
            if (f->reserved[k])
                return "a frame record's reserved words are not zero";
        why = avd_patch_check((const struct avd_patch *)(const void *)((const u8 *)job->blob + f->patch_off), f->npatch, AVD_FP_MAX, sizes, AVD_SEQ_BUF_COUNT,
                              f->head_size, f->wu_size);
        if (why)
            return why;
    }
    return 0;
}

/* ---- hardware side ---- */

struct dec_buf {
    void *va;
    u64 pa;
    u64 dva;
    u32 bytes; /* allocated, 16 KiB multiple */
};

struct dec {
    struct avd_dev *d;
    struct dec_buf b[AVD_SEQ_BUF_COUNT];
    u64 dv[AVD_SEQ_BUF_COUNT]; /* seq_fp: DVA / size tables for the fp checks (kept here, not on the kernel stack) */
    u32 by[AVD_SEQ_BUF_COUNT];
    struct avd_dart_pt pt;
    int pt_ok;
    int dart_on;
    u32 orig_tcr[3], orig_ttbr[3];
};

struct rwait {
    u32 reply[AVD_REPLY_WORDS];
    u32 off, valid, nmsg, poll_us;
};

static u64 *tbl_alloc(void *ctx, u64 *pa)
{
    struct avd_dev *d = ctx;
    return (u64 *)d->ops.dma_alloc(d->ops.ctx, TBL_BYTES, pa);
}

static void tbl_release(void *ctx, u64 *va)
{
    struct avd_dev *d = ctx;
    d->ops.dma_free(d->ops.ctx, va, TBL_BYTES);
}

static void free_all(struct dec *c)
{
    u32 i;
    if (c->pt_ok)
        avd_dart_release(&c->pt);
    c->pt_ok = 0;
    for (i = 0; i < AVD_SEQ_BUF_COUNT; i++)
        if (c->b[i].va) {
            c->d->ops.dma_free(c->d->ops.ctx, c->b[i].va, c->b[i].bytes);
            c->b[i].va = 0;
        }
}

static void dart_flush(struct avd_dev *d, u32 sid)
{
    u32 last = 0;
    avd_wr_quiet(d, R_DART + DART_TLB_CMD, (1u << 8) | sid);
    if (!avd_poll(d, R_DART + DART_TLB_CMD, 0x80000000u, 0, 100, 10, &last)) {
        d->res->flags |= AVD_FL_WARN;
        avd_msg(d, "DART TLB flush BUSY did not clear (warning)");
    }
}

/* after a failure (or with --dart-diag): the DART error block of SIDs 0-2 and the tail of the M3 firmware trace ring */
static void dart_errors(struct avd_dev *d, u32 *dart_exc, u32 *m3_log_idx, u32 *m3_log)
{
    u32 sid, w, idx, i;
    *dart_exc = avd_rd_quiet(d, R_DART + DART_EXC);
    for (sid = 0; sid < DART_NSID; sid++) {
        u32 base = DART_ERR_STATUS + 0x40u * sid;
        for (w = 0; w < 16; w++) {
            u32 v;
            if (w == 4 || w == 5)
                continue; /* +0x10/+0x14 exist only with an SMMU companion (AppleT8110DART _dartCaptureRegs) */
            v = avd_rd_quiet(d, R_DART + base + 4u * w);
            if (v || w == 0) /* +0x18/+0x1c AXI id, +0x20.. AXI user (versions >= 0x202) */
                avd_log(d, AVD_LK_INFO, ((u64)(base + 4u * w) << 32) | AVD_INFO_DART_ERR, v);
        }
    }
    idx = avd_rd_quiet(d, M3_LOG_IDX);
    *m3_log_idx = idx;
    for (i = 0; i < AVD_M3_LOG_WORDS; i++)
        m3_log[i] = avd_rd_quiet(d, M3_DATA + 4ull * ((idx - AVD_M3_LOG_WORDS + i) & 0x3ffu));
}

/* tear the DART side down: streams off first (no translation, so no DMA into memory that is about to be freed), then TTBR/TCR back to what they were */
static void dart_off(struct dec *c)
{
    struct avd_dev *d = c->d;
    u32 sid;
    if (!c->dart_on)
        return;
    avd_wr_quiet(d, R_DART + DART_DISABLE_STREAMS, DART_SIDS_MASK);
    for (sid = 0; sid < DART_NSID; sid++) {
        avd_wr_quiet(d, R_DART + DART_TTBR + 4u * sid, c->orig_ttbr[sid]);
        avd_wr_quiet(d, R_DART + DART_TCR + 4u * sid, c->orig_tcr[sid]);
        dart_flush(d, sid);
    }
    c->dart_on = 0;
}

static u32 reply_wait(struct avd_dev *d, struct rwait *rw, u32 timeout_ms)
{
    u32 i, woke = 0;
    u64 t0 = avd_now_us(d);
    for (;;) {
        u32 st = avd_rd_quiet(d, R_OUTBOX);
        if (!(st & 0x20000u)) {
            u32 off = avd_rd_quiet(d, R_OUTBOX_DATA), type = 0xffu;
            u32 buf[AVD_REPLY_WORDS];
            int ok = off >= 0x1094000u && off + 4u * AVD_REPLY_WORDS <= 0x10a6000u && !(off & 3);
            rw->nmsg++;
            if (ok) {
                for (i = 0; i < AVD_REPLY_WORDS; i++)
                    buf[i] = avd_rd_quiet(d, AVD_B + off + 4ull * i);
                type = buf[0] & 0x1f;
            }
            avd_wr_quiet(d, R_INT_CLR, 8);
            avd_log(d, AVD_LK_INFO, AVD_INFO_REPLY_OFF, off);
            if (ok && type == 4) {
                if (woke)
                    d->irq_replies++;
                else
                    d->poll_replies++;
                for (i = 0; i < AVD_REPLY_WORDS; i++)
                    rw->reply[i] = buf[i];
                rw->off = off;
                rw->valid = 1;
                rw->poll_us = (u32)(avd_now_us(d) - t0);
                avd_log(d, AVD_LK_INFO, AVD_INFO_POLL_US, rw->poll_us);
                return 1;
            }
            if (ok && rw->nmsg <= 4)
                for (i = 0; i < 5; i++)
                    avd_log(d, AVD_LK_INFO, ((u64)i << 32) | AVD_INFO_REPLY_W, buf[i]); /* an unexpected message: keep its first words */
            continue;
        }
        if (avd_now_us(d) - t0 >= (u64)timeout_ms * MS)
            return 0;
        if (d->ops.wait_irq) {
            /* B1: RX source back on (the ISR masked it when it claimed the line), then sleep until the interrupt or 1 ms; the outbox is re-read either way */
            avd_wr_quiet(d, R_INT_B, avd_rd_quiet(d, R_INT_B) | 0x8u);
            woke = d->ops.wait_irq(d->ops.ctx, MS);
            if (woke)
                d->irq_wakes++;
            else
                d->irq_timeouts++;
            if (!d->ops.now_us)
                d->slept_us += MS; /* the clock fallback counts the bounded sleep */
        } else {
            avd_delay(d, MS);
        }
    }
}

/* allocate buffer i (sizes[i] bytes, 0 = none) for i < n, then DVAs (id order, guard page between) and the page tables. 0 = ok, else the step that
 * failed (2 allocation, 3 tables / window); everything is freed again on failure. No hardware access. */
static u32 bufs_and_tables(struct dec *c, const u32 *sizes, u32 n, u32 levels, u64 base, u64 *dva_out, u64 *pa_out)
{
    struct avd_dev *d = c->d;
    u64 cursor, lim = avd_dart_iova_limit(levels);
    u32 i;
    for (i = 0; i < n; i++) {
        if (!sizes[i])
            continue;
        c->b[i].bytes = round16k(sizes[i]);
        c->b[i].va = d->ops.dma_alloc(d->ops.ctx, c->b[i].bytes, &c->b[i].pa);
        if (!c->b[i].va || (c->b[i].pa & (AVD_DART_PG_SIZE - 1)) || c->b[i].pa >= AVD_DART_PA_LIM) {
            if (c->b[i].va)
                d->ops.dma_free(d->ops.ctx, c->b[i].va, c->b[i].bytes);
            c->b[i].va = 0;
            free_all(c);
            return 2;
        }
    }
    cursor = base + DVA_SKIP;
    for (i = 0; i < n; i++) {
        if (!c->b[i].va)
            continue;
        c->b[i].dva = cursor;
        cursor += (u64)c->b[i].bytes + DVA_GUARD;
        dva_out[i] = c->b[i].dva;
        pa_out[i] = c->b[i].pa;
    }
    if (cursor >= lim || cursor >= (1ull << 42) || avd_dart_init(&c->pt, levels, tbl_alloc, tbl_release, d) != 0) {
        free_all(c);
        return 3;
    }
    c->pt_ok = 1;
    for (i = 0; i < n; i++)
        if (c->b[i].va && avd_dart_map(&c->pt, c->b[i].dva, c->b[i].pa, c->b[i].bytes) != 0) {
            free_all(c);
            return 4;
        }
    return 0;
}

/* step 5: tunables, TTBR/TCR of SIDs 0-2, flush, then enable the streams. 0 = on; 1 = PROTECT set (nothing written); 2 = TTBR read-back mismatch
 * (streams never enabled, TTBR/TCR restored) */
static u32 dart_enable(struct dec *c, u32 flags, u32 levels, u32 *res_flags)
{
    struct avd_dev *d = c->d;
    u32 i, nerr = 0;
    if (avd_rd(d, R_DART + DART_PROTECT) & 1u)
        return 1;
    if (!(flags & AVD_DEC_F_NO_TUNABLES)) {
        u32 mis = 0;
        for (i = 0; i < avd_dart_tunables_count; i++) {
            const struct avd_dart_tun *t = &avd_dart_tunables[i];
            u32 old = avd_rd_quiet(d, R_DART + t->off), nv = (old & ~t->mask) | (t->value & t->mask);
            avd_wr_quiet(d, R_DART + t->off, nv);
            if ((avd_rd_quiet(d, R_DART + t->off) & t->mask) != (t->value & t->mask))
                mis++;
        }
        avd_log(d, AVD_LK_INFO, AVD_INFO_DART_TUN, mis);
        if (mis) {
            *res_flags |= AVD_FL_WARN;
            avd_msg(d, "dart-avd0 tunable read-back mismatches (warning, see log)");
        }
    }
    {
        u32 ttbr = avd_dart_ttbr(avd_dart_root_pa(&c->pt)), sid, tcr = 1u | (levels == 3 ? DART_TCR_3LVL : 0u);
        avd_log(d, AVD_LK_INFO, AVD_INFO_DART_PARAMS, avd_rd_quiet(d, R_DART + DART_PARAMS));
        avd_log(d, AVD_LK_INFO, AVD_INFO_DART_TCR, tcr);
        for (sid = 0; sid < DART_NSID; sid++) {
            c->orig_tcr[sid] = avd_rd_quiet(d, R_DART + DART_TCR + 4u * sid);
            c->orig_ttbr[sid] = avd_rd_quiet(d, R_DART + DART_TTBR + 4u * sid);
        }
        c->dart_on = 1; /* from here dart_off restores */
        for (sid = 0; sid < DART_NSID; sid++) {
            avd_wr(d, R_DART + DART_TTBR + 4u * sid, ttbr);
            avd_wr(d, R_DART + DART_TCR + 4u * sid, tcr);
        }
        for (sid = 0; sid < DART_NSID; sid++)
            if (avd_rd_quiet(d, R_DART + DART_TTBR + 4u * sid) != ttbr)
                nerr++;
        if (nerr) {
            avd_rd(d, R_DART + DART_TTBR);
            dart_off(c);
            return 2;
        }
        for (sid = 0; sid < DART_NSID; sid++)
            dart_flush(d, sid);
        avd_wr(d, R_DART + DART_ENABLE_STREAMS, DART_SIDS_MASK); /* only now, with the tables in place */
    }
    return 0;
}

/* step 6: write the command into ring slot d->ring_q and ring the doorbell. 0 = sent; 1 = inbox 0 stayed full (nothing sent) */
static u32 send_cmd(struct avd_dev *d, const u32 *cmd, u32 *ring_used)
{
    u32 i, ring = d->ring_q & 7u;
    for (i = 0; i < 24; i++)
        avd_wr_quiet(d, M3_CMD_RING + 0x60ull * ring + 4ull * i, cmd[i]);
    avd_log(d, AVD_LK_WRITE, M3_CMD_RING + 0x60ull * ring, cmd[0]);
    if (!avd_poll(d, R_INBOX0, 0x10000u, 0, 100, 100, &i))
        return 1;
    d->ops.dsb(d->ops.ctx);
    avd_wr(d, R_INBOX0_DATA, AVD_CMD_DOORBELL_OFF + 0x60u * ring);
    d->ring_q = (ring + 1u) & 7u;
    *ring_used = ring;
    return 0;
}

u32 avd_decode(struct avd_dev *d, const struct avd_dec_job *job, struct avd_dec_out *out, u8 *nv12)
{
    const struct avd_dec_in *in = job->in;
    struct dec c;
    struct rwait rw;
    const char *why;
    u32 i, levels, seq, timeout, ack, status = AVD_ST_OK, hard = 0, r, ring = 0, sizes[AVD_BUF_COUNT];
    u64 base;
    u8 *fpb;
    u32 cmd[24];

    mzero(out, sizeof(*out));
    avd_begin(d, &out->res);
    if (d->state != AVD_S_STARTED)
        return avd_refuse(d, AVD_ST_ORDER, "refused: DECODE needs the A2 gate (START_CMD passed)");
    why = avd_dec_validate(in, job->patches, job->fp);
    if (why) {
        out->res.step = 1;
        return avd_refuse(d, AVD_ST_INPUT, why);
    }
    if (!d->ops.dma_alloc || !d->ops.dma_free || !d->ops.dsb)
        return avd_refuse(d, AVD_ST_ALLOC, "no DMA memory service in this build");
    if (!avd_live_power_check(d))
        return avd_fail(d, AVD_ST_POWER, 1, "AVD_SYS is no longer on (live PS read)");

    mzero(&c, sizeof(c));
    mzero(&rw, sizeof(rw));
    c.d = d;
    levels = (in->flags & AVD_DEC_F_LEVELS3) ? 3u : 2u; /* A3 001: TCR = 1 walks 2 levels; 3 levels need TCR bit 3 */
    base = in->dva_base ? in->dva_base : (levels == 3 ? DVA_DEFAULT3 : DVA_DEFAULT2);
    timeout = in->timeout_ms ? in->timeout_ms : 2000u;
    if (timeout > 30000u)
        timeout = 30000u;

    /* steps 2, 3: allocate, DVAs and page tables (memory only, no hardware) */
    for (i = 0; i < AVD_BUF_COUNT; i++)
        sizes[i] = eff_size(in, i);
    r = bufs_and_tables(&c, sizes, AVD_BUF_COUNT, levels, base, out->dva, out->pa);
    if (r) {
        out->res.step = r == 2 ? 2 : 3;
        return avd_refuse(d, r == 2 ? AVD_ST_ALLOC : AVD_ST_DART, r == 2 ? "DMA buffer allocation failed (or its PA is not 16 KiB aligned / below 2^42)"
                          : r == 3 ? "page-table root could not be built, or the buffers do not fit the DVA window"
                                   : "mapping a buffer into the DART table tree failed (table pool exhausted or overlap)");
    }
    out->dart_levels = levels;
    out->tables = c.pt.ntbl;

    /* step 4: populate. The fp buffer receives fp, the 'kernel' PIO headers for the M3 slot, then the patches (real DVAs). */
    seq = d->seq;
    fpb = (u8 *)c.b[AVD_BUF_FP].va;
    mcopy(fpb, job->fp, in->fp_size);
    avd_fix_pio(fpb, seq & 0x3f);
    for (i = 0; i < in->npatch; i++)
        if (avd_apply_patch(fpb, in->fp_size, &job->patches[i], c.b[job->patches[i].buf].dva) != 0) {
            free_all(&c);
            out->res.step = 4;
            return avd_refuse(d, AVD_ST_INPUT, "a patch could not be applied");
        }
    {
        u64 dv[AVD_BUF_COUNT];
        u32 by[AVD_BUF_COUNT];
        for (i = 0; i < AVD_BUF_COUNT; i++) {
            dv[i] = c.b[i].dva;
            by[i] = c.b[i].va ? eff_size(in, i) : 0;
        }
        why = avd_fp_dva_check(fpb, in->fp_size, dv, by, AVD_BUF_COUNT, AVD_BUF_BITSTREAM, in->bs_size);
        if (why) {
            free_all(&c);
            out->res.step = 4;
            return avd_refuse(d, AVD_ST_INPUT, why);
        }
    }
    mcopy(c.b[AVD_BUF_BITSTREAM].va, job->bs, in->bs_size);
    avd_build_decode_cmd(cmd, fpb, c.b[AVD_BUF_FP].dva, seq, 0);
    for (i = 0; i < 24; i++)
        out->cmd[i] = cmd[i];
    d->ops.dsb(d->ops.ctx);

    /* step 5: dart-avd0 */
    avd_log(d, AVD_LK_INFO, AVD_INFO_DEC_STEP, 5);
    r = dart_enable(&c, in->flags, levels, &out->res.flags);
    if (r == 1) {
        free_all(&c);
        out->res.step = 5;
        return avd_refuse(d, AVD_ST_DART, "dart-avd0 PROTECT bit 0 is set (TTBR/TCR locked): nothing written");
    }
    if (r == 2) {
        free_all(&c);
        out->res.step = 5;
        return avd_fail(d, AVD_ST_DART, 5, "dart-avd0 TTBR read-back mismatch: streams never enabled; M3 halted, power words restored");
    }

    /* step 6: command */
    avd_log(d, AVD_LK_INFO, AVD_INFO_DEC_STEP, 6);
    if (send_cmd(d, cmd, &ring)) {
        status = AVD_ST_TIMEOUT;
        hard = 1;
        out->res.step = 6;
        avd_msg(d, "inbox 0 stays full");
        goto done;
    }
    d->seq = avd_seq_next(seq);

    /* step 7: frame-done record */
    avd_log(d, AVD_LK_INFO, AVD_INFO_DEC_STEP, 7);
    if (!reply_wait(d, &rw, timeout)) {
        status = AVD_ST_TIMEOUT;
        hard = 1;
        out->res.step = 7;
        avd_msg(d, "no frame-done record from the M3 within the timeout");
    } else {
        for (i = 0; i < AVD_REPLY_WORDS; i++)
            out->reply[i] = rw.reply[i];
        out->reply_off = rw.off;
        out->reply_valid = 1;
        ack = (out->reply[0] >> 5) & 0xfu;
        avd_log(d, AVD_LK_INFO, AVD_INFO_REPLY_ACK, ack);
        for (i = 0; i < AVD_REPLY_WORDS; i++)
            avd_log(d, AVD_LK_INFO, ((u64)i << 32) | AVD_INFO_REPLY_W, out->reply[i]);
        if ((out->reply[0] >> 22) != 0 || ack >= 2) {
            status = AVD_ST_REPLY;
            out->res.step = 7;
            avd_msg(d, ack >= 2 ? "frame-done ack is failed/fatal/discarded (see reply words; word 6 = errStatus)" : "frame-done for another client");
        } else if (ack == 1) {
            out->res.flags |= AVD_FL_WARN;
            avd_msg(d, "frame done, ack field 1 (macOS treats it as success)");
        } else {
            avd_msg(d, "frame done, ack 0");
        }
    }
    out->nmsg = rw.nmsg;

done:
    /* step 8: diagnostics and read-back (also after a failure, whatever the buffer holds) */
    out->m3_ctl = avd_rd_quiet(d, R_MCPU_CTL);
    out->m3_ready = avd_rd_quiet(d, R_M3_READY);
    out->inbox0 = avd_rd_quiet(d, R_INBOX0);
    out->outbox = avd_rd_quiet(d, R_OUTBOX);
    if (status != AVD_ST_OK || (out->res.flags & AVD_FL_WARN) || (in->flags & AVD_DEC_F_DART_DIAG))
        dart_errors(d, &out->dart_exc, &out->m3_log_idx, out->m3_log);
    d->ops.dsb(d->ops.ctx);
    if (c.b[AVD_BUF_OUT].va && nv12) {
        mcopy(nv12, c.b[AVD_BUF_OUT].va, in->out_size);
        out->nv12_bytes = in->out_size;
    }

    /* step 9: teardown. DART off first; a hard failure also halts the M3 (and puts the power words back) before any memory is freed. */
    dart_off(&c);
    if (hard) {
        u32 s = avd_fail(d, status, out->res.step, out->res.msg[0] ? out->res.msg : "decode failed; M3 halted, power words restored");
        free_all(&c);
        return s;
    }
    free_all(&c);
    return avd_finish(d, status);
}

/* the fp of frame f in the fp buffer: zero what the previous frame wrote (head and work units), copy both sections, the PIO headers for M3 slot
 * seq, the patches with the real DVAs; then the checks of the assembled fp. NULL = ok. Memory only. *prev_head / *prev_wu track the dirty part. */
static const char *seq_fp(struct dec *c, const struct avd_seq_job *job, const struct avd_seq_frame *f, u32 seq, u32 *prev_head, u32 *prev_wu)
{
    const struct avd_seq_in *in = job->in;
    u8 *fpb = (u8 *)c->b[AVD_BUF_FP].va;
    const struct avd_patch *pl = (const struct avd_patch *)(const void *)((const u8 *)job->blob + f->patch_off);
    const char *why;
    u64 *dv = c->dv;
    u32 *by = c->by, i;
    mzero(fpb, *prev_head);
    mzero(fpb + AVD_FP_MIN, *prev_wu);
    mcopy(fpb, (const u8 *)job->blob + f->head_off, f->head_size);
    mcopy(fpb + AVD_FP_MIN, (const u8 *)job->blob + f->wu_off, f->wu_size);
    *prev_head = f->head_size;
    *prev_wu = f->wu_size;
    why = avd_fp_validate(fpb, AVD_FP_MAX, f->bs_size);
    if (why)
        return why;
    if (0x918u + ld16(fpb + 0x1a) * 0x3bcu > f->head_size || ld16(fpb + 0x1c) * 0x2cu > f->wu_size)
        return "the fp slice records or work units are not inside the sections sent";
    avd_fix_pio(fpb, seq & 0x3f);
    for (i = 0; i < f->npatch; i++)
        if (avd_apply_patch(fpb, AVD_FP_MAX, &pl[i], c->b[pl[i].buf].dva) != 0)
            return "a patch could not be applied";
    for (i = 0; i < AVD_SEQ_BUF_COUNT; i++) {
        dv[i] = c->b[i].dva;
        by[i] = c->b[i].va ? seq_size(in, i) : 0;
    }
    why = avd_fp_dva_check(fpb, AVD_FP_MAX, dv, by, AVD_SEQ_BUF_COUNT, AVD_BUF_BITSTREAM, f->bs_size);
    if (why)
        return why;
    return avd_fp_ref_check(fpb, dv, AVD_SEQ_BUF_COUNT, f->cur_slot, f->ref_slot, f->nref, in->nslots);
}

u32 avd_decode_seq(struct avd_dev *d, const struct avd_seq_job *job, struct avd_seq_out *out, u8 *frames)
{
    const struct avd_seq_in *in = job->in;
    struct dec c;
    const char *why;
    u32 i, k, levels, timeout, status = AVD_ST_OK, hard = 0, r, sizes[AVD_SEQ_BUF_COUNT], ph = 0, pw = 0, bpf;
    u64 base;
    u32 cmd[24];

    mzero(out, sizeof(*out));
    avd_begin(d, &out->res);
    out->failed_frame = 0xffffffffu;
    if (d->state != AVD_S_STARTED)
        return avd_refuse(d, AVD_ST_ORDER, "refused: DECODE_SEQ needs the A2 gate (START_CMD passed)");
    why = avd_seq_validate(job);
    if (why) {
        out->res.step = 1;
        return avd_refuse(d, AVD_ST_INPUT, why);
    }
    if (!d->ops.dma_alloc || !d->ops.dma_free || !d->ops.dsb)
        return avd_refuse(d, AVD_ST_ALLOC, "no DMA memory service in this build");
    if (!avd_live_power_check(d))
        return avd_fail(d, AVD_ST_POWER, 1, "AVD_SYS is no longer on (live PS read)");

    mzero(&c, sizeof(c));
    c.d = d;
    bpf = in->out_size + in->ref_dump;
    out->bytes_per_frame = bpf;
    levels = (in->flags & AVD_DEC_F_LEVELS3) ? 3u : 2u;
    base = in->dva_base ? in->dva_base : (levels == 3 ? DVA_DEFAULT3 : DVA_DEFAULT2);
    timeout = in->timeout_ms ? in->timeout_ms : 2000u;
    if (timeout > 30000u)
        timeout = 30000u;
    for (i = 0; i < AVD_SEQ_BUF_COUNT; i++)
        sizes[i] = seq_size(in, i);
    r = bufs_and_tables(&c, sizes, AVD_SEQ_BUF_COUNT, levels, base, out->dva, out->pa);
    if (r) {
        out->res.step = r == 2 ? 2 : 3;
        return avd_refuse(d, r == 2 ? AVD_ST_ALLOC : AVD_ST_DART, r == 2 ? "DMA buffer allocation failed (or its PA is not 16 KiB aligned / below 2^42)"
                                                                        : "page tables could not be built or the buffers do not fit the DVA window");
    }
    out->dart_levels = levels;
    out->tables = c.pt.ntbl;

    /* step 4: assemble and check every frame once before the hardware is touched (the M3 slot numbers are the ones the frames will get) */
    for (k = 0; k < in->nframes; k++) {
        why = seq_fp(&c, job, &job->fr[k], (d->seq + k) % AVD_M3_SLOTS, &ph, &pw);
        if (why) {
            free_all(&c);
            out->res.step = 4;
            out->failed_frame = k;
            return avd_refuse(d, AVD_ST_INPUT, why);
        }
    }

    /* step 5: dart-avd0, once for the sequence */
    avd_log(d, AVD_LK_INFO, AVD_INFO_DEC_STEP, 5);
    r = dart_enable(&c, in->flags, levels, &out->res.flags);
    if (r == 1) {
        free_all(&c);
        out->res.step = 5;
        return avd_refuse(d, AVD_ST_DART, "dart-avd0 PROTECT bit 0 is set (TTBR/TCR locked): nothing written");
    }
    if (r == 2) {
        free_all(&c);
        out->res.step = 5;
        return avd_fail(d, AVD_ST_DART, 5, "dart-avd0 TTBR read-back mismatch: streams never enabled; M3 halted, power words restored");
    }

    /* steps 6, 7 per frame */
    for (k = 0; k < in->nframes; k++) {
        const struct avd_seq_frame *f = &job->fr[k];
        struct avd_seq_fres *fr = &out->fr[k];
        struct rwait rw;
        u32 seq = d->seq, ack;
        why = seq_fp(&c, job, f, seq, &ph, &pw);
        if (why) { /* cannot happen after the pre-pass; stop cleanly */
            fr->status = AVD_ST_INPUT;
            status = AVD_ST_INPUT;
            out->failed_frame = k;
            out->res.step = 4;
            avd_msg(d, why);
            break;
        }
        mzero(c.b[AVD_BUF_BITSTREAM].va, c.b[AVD_BUF_BITSTREAM].bytes);
        mcopy(c.b[AVD_BUF_BITSTREAM].va, (const u8 *)job->blob + f->bs_off, f->bs_size);
        mzero(c.b[AVD_BUF_OUT].va, c.b[AVD_BUF_OUT].bytes);
        if (in->flags & AVD_SEQ_F_ZERO_SLOT)
            for (i = 0; i < 4; i++)
                mzero(c.b[AVD_SLOT_BUF(f->cur_slot, i)].va, c.b[AVD_SLOT_BUF(f->cur_slot, i)].bytes);
        avd_build_decode_cmd(cmd, (const u8 *)c.b[AVD_BUF_FP].va, c.b[AVD_BUF_FP].dva, seq, 0);
        if (k == 0)
            for (i = 0; i < 24; i++)
                out->cmd0[i] = cmd[i];
        fr->seq = seq;
        d->ops.dsb(d->ops.ctx);
        avd_log(d, AVD_LK_INFO, AVD_INFO_DEC_STEP, 6);
        if (send_cmd(d, cmd, &fr->ring)) {
            fr->status = status = AVD_ST_TIMEOUT;
            hard = 1;
            out->res.step = 6;
            out->failed_frame = k;
            avd_msg(d, "inbox 0 stays full");
            break;
        }
        d->seq = avd_seq_next(seq);
        mzero(&rw, sizeof(rw));
        if (!reply_wait(d, &rw, timeout)) {
            fr->status = status = AVD_ST_TIMEOUT;
            fr->nmsg = rw.nmsg;
            hard = 1;
            out->res.step = 7;
            out->failed_frame = k;
            avd_msg(d, "no frame-done record from the M3 within the timeout");
            break;
        }
        for (i = 0; i < AVD_REPLY_WORDS; i++)
            fr->reply[i] = rw.reply[i];
        fr->reply_valid = 1;
        fr->reply_off = rw.off;
        fr->poll_us = rw.poll_us;
        fr->nmsg = rw.nmsg;
        fr->ack = ack = (rw.reply[0] >> 5) & 0xfu;
        avd_log(d, AVD_LK_INFO, AVD_INFO_REPLY_ACK, ack);
        d->ops.dsb(d->ops.ctx);
        if (frames) {
            mcopy(frames + (u64)k * bpf, c.b[AVD_BUF_OUT].va, in->out_size);
            if (in->ref_dump)
                mcopy(frames + (u64)k * bpf + in->out_size, c.b[AVD_SLOT_BUF(f->cur_slot, AVD_SLOT_REF)].va, in->ref_dump);
        }
        out->nframes_done = k + 1;
        if ((rw.reply[0] >> 22) != 0 || ack >= 2) {
            fr->status = AVD_ST_REPLY;
            if (out->failed_frame == 0xffffffffu)
                out->failed_frame = k;
            status = AVD_ST_REPLY;
            out->res.step = 7;
            avd_msg(d, ack >= 2 ? "a frame-done ack is failed/fatal/discarded (see that frame's reply words; word 6 = errStatus)" : "frame-done for another client");
            if (!(in->flags & AVD_SEQ_F_KEEP_GOING))
                break;
        } else if (ack == 1) {
            out->res.flags |= AVD_FL_WARN;
        }
    }
    if (status == AVD_ST_OK)
        avd_msg(d, (out->res.flags & AVD_FL_WARN) ? "all frames done (warnings, see log)" : "all frames done, ack 0");

    /* step 8: diagnostics */
    out->m3_ctl = avd_rd_quiet(d, R_MCPU_CTL);
    out->m3_ready = avd_rd_quiet(d, R_M3_READY);
    out->inbox0 = avd_rd_quiet(d, R_INBOX0);
    out->outbox = avd_rd_quiet(d, R_OUTBOX);
    if (status != AVD_ST_OK || (out->res.flags & AVD_FL_WARN) || (in->flags & AVD_DEC_F_DART_DIAG))
        dart_errors(d, &out->dart_exc, &out->m3_log_idx, out->m3_log);

    /* step 9: teardown, as avd_decode */
    dart_off(&c);
    if (hard) {
        u32 s = avd_fail(d, status, out->res.step, out->res.msg[0] ? out->res.msg : "decode failed; M3 halted, power words restored");
        free_all(&c);
        return s;
    }
    free_all(&c);
    return avd_finish(d, status);
}

/* ---- VP9 (Lgh): a sequence of frames (AVD.md "VP9 driver build (2026-11-26)"; pure logic in avd_vp9.c) ---- */

/* the fp of frame f in the fp buffer: zero what the previous frame wrote (head, tile records, work units), copy head and work units, the PIO headers for M3
 * slot `seq`, the patches with the real DVAs, the diagnostic pokes; then the checks of the assembled fp. NULL = ok. Memory only. */
static const char *v9_fp(struct dec *c, const struct avd_v9_job *job, const struct avd_v9_plan *plan, const struct avd_v9_frame *f, u32 seq, u32 *prev_wu)
{
    const struct avd_v9_in *in = job->in;
    u8 *fpb = (u8 *)c->b[AVD_V9_FP].va;
    const struct avd_patch *pl = (const struct avd_patch *)(const void *)((const u8 *)job->blob + f->patch_off);
    const struct avd_v9_ctl *ctl = (const struct avd_v9_ctl *)(const void *)((const u8 *)job->blob + f->ctl_off);
    const char *why;
    u64 *dv = c->dv;
    u32 *by = c->by, i;
    mzero(fpb, AVD_V9_WU_BASE + *prev_wu);
    mcopy(fpb, (const u8 *)job->blob + f->head_off, f->head_size);
    mcopy(fpb + AVD_V9_WU_BASE, (const u8 *)job->blob + f->wu_off, f->wu_size);
    *prev_wu = f->wu_size;
    avd_v9_fix_pio(fpb, seq & 0x3fu);
    for (i = 0; i < f->npatch; i++)
        if (avd_apply_patch(fpb, AVD_V9_FP_SIZE, &pl[i], c->b[pl[i].buf].dva) != 0)
            return "a patch could not be applied";
    why = avd_v9_poke(fpb, in);
    if (why)
        return why;
    why = avd_v9_fp_validate(fpb, plan, f->wu_size, f->bs_size);
    if (why)
        return why;
    for (i = 0; i < AVD_SEQ_BUF_COUNT; i++) {
        dv[i] = c->b[i].dva;
        by[i] = c->b[i].va ? plan->size[i] : 0;
    }
    return avd_v9_fp_check(fpb, dv, by, plan, f->cur_slot, f->ref_slot, f->nref, ctl->probs_idx, f->bs_size);
}

static u32 v9_run(struct avd_dev *d, const struct avd_v9_job *job, const struct avd_v9_plan *plan, struct avd_v9_state *st, struct avd_seq_out *out, u8 *frames)
{
    const struct avd_v9_in *in = job->in;
    struct dec c;
    const char *why;
    u32 i, k, levels, timeout, status = AVD_ST_OK, hard = 0, r, pw = 0, bpf, cdump = (in->flags & AVD_V9_F_DUMP_COUNTS) ? AVD_V9_COUNTS_BYTES : 0u;
    u64 base;
    u32 cmd[24];

    mzero(&c, sizeof(c));
    c.d = d;
    bpf = in->out_size + cdump;
    out->bytes_per_frame = bpf;
    levels = (in->flags & AVD_DEC_F_LEVELS3) ? 3u : 2u;
    base = in->dva_base ? in->dva_base : (levels == 3 ? DVA_DEFAULT3 : DVA_DEFAULT2);
    timeout = in->timeout_ms ? in->timeout_ms : 2000u;
    if (timeout > 30000u)
        timeout = 30000u;
    r = bufs_and_tables(&c, plan->size, AVD_SEQ_BUF_COUNT, levels, base, out->dva, out->pa);
    if (r) {
        out->res.step = r == 2 ? 2 : 3;
        return avd_refuse(d, r == 2 ? AVD_ST_ALLOC : AVD_ST_DART, r == 2 ? "DMA buffer allocation failed (or its PA is not 16 KiB aligned / below 2^42)"
                                                                        : "page tables could not be built or the buffers do not fit the DVA window");
    }
    out->dart_levels = levels;
    out->tables = c.pt.ntbl;

    /* step 4: assemble and check every frame once before the hardware is touched (the M3 slot numbers are the ones the frames will get) */
    for (k = 0; k < in->nframes; k++) {
        why = v9_fp(&c, job, plan, &job->fr[k], (d->seq + k) % AVD_M3_SLOTS, &pw);
        if (why) {
            free_all(&c);
            out->res.step = 4;
            out->failed_frame = k;
            return avd_refuse(d, AVD_ST_INPUT, why);
        }
    }

    /* step 5: dart-avd0, once for the sequence */
    avd_log(d, AVD_LK_INFO, AVD_INFO_DEC_STEP, 5);
    r = dart_enable(&c, in->flags, levels, &out->res.flags);
    if (r == 1) {
        free_all(&c);
        out->res.step = 5;
        return avd_refuse(d, AVD_ST_DART, "dart-avd0 PROTECT bit 0 is set (TTBR/TCR locked): nothing written");
    }
    if (r == 2) {
        free_all(&c);
        out->res.step = 5;
        return avd_fail(d, AVD_ST_DART, 5, "dart-avd0 TTBR read-back mismatch: streams never enabled; M3 halted, power words restored");
    }

    avd_v9_state_init(st);
    /* steps 6, 7 per frame */
    for (k = 0; k < in->nframes; k++) {
        const struct avd_v9_frame *f = &job->fr[k];
        const struct avd_v9_ctl *ctl = (const struct avd_v9_ctl *)(const void *)((const u8 *)job->blob + f->ctl_off);
        struct avd_seq_fres *fr = &out->fr[k];
        struct rwait rw;
        u32 seq = d->seq, ack;
        u8 head10[10], *pb = (u8 *)c.b[AVD_V9_PROBS0 + ctl->probs_idx].va;
        why = v9_fp(&c, job, plan, f, seq, &pw);
        if (why) { /* cannot happen after the pre-pass; stop cleanly */
            fr->status = AVD_ST_INPUT;
            status = AVD_ST_INPUT;
            out->failed_frame = k;
            out->res.step = 4;
            avd_msg(d, why);
            break;
        }
        /* the probability buffer: saved contexts + this frame's deltas (the previous frame has been merged already) */
        for (i = 0; i < 10; i++)
            head10[i] = pb[i];
        avd_v9_frame_probs(st, ctl, (const struct avd_v9_delta *)(const void *)(ctl + 1), head10, st->cur);
        mcopy(pb, st->cur, AVD_V9_CTX);
        mzero(c.b[AVD_V9_COUNTS].va, c.b[AVD_V9_COUNTS].bytes);
        mzero(c.b[AVD_V9_BS].va, c.b[AVD_V9_BS].bytes);
        mcopy(c.b[AVD_V9_BS].va, (const u8 *)job->blob + f->bs_off, f->bs_size);
        mzero(c.b[AVD_V9_OUT].va, c.b[AVD_V9_OUT].bytes);
        avd_v9_build_cmd(cmd, (const u8 *)c.b[AVD_V9_FP].va, c.b[AVD_V9_FP].dva, seq, 0);
        if (k == 0)
            for (i = 0; i < 24; i++)
                out->cmd0[i] = cmd[i];
        fr->seq = seq;
        d->ops.dsb(d->ops.ctx);
        avd_log(d, AVD_LK_INFO, AVD_INFO_DEC_STEP, 6);
        if (send_cmd(d, cmd, &fr->ring)) {
            fr->status = status = AVD_ST_TIMEOUT;
            hard = 1;
            out->res.step = 6;
            out->failed_frame = k;
            avd_msg(d, "inbox 0 stays full");
            break;
        }
        d->seq = avd_seq_next(seq);
        mzero(&rw, sizeof(rw));
        if (!reply_wait(d, &rw, timeout)) {
            fr->status = status = AVD_ST_TIMEOUT;
            fr->nmsg = rw.nmsg;
            hard = 1;
            out->res.step = 7;
            out->failed_frame = k;
            avd_msg(d, "no frame-done record from the M3 within the timeout");
            break;
        }
        for (i = 0; i < AVD_REPLY_WORDS; i++)
            fr->reply[i] = rw.reply[i];
        fr->reply_valid = 1;
        fr->reply_off = rw.off;
        fr->poll_us = rw.poll_us;
        fr->nmsg = rw.nmsg;
        fr->ack = ack = (rw.reply[0] >> 5) & 0xfu;
        avd_log(d, AVD_LK_INFO, AVD_INFO_REPLY_ACK, ack);
        d->ops.dsb(d->ops.ctx);
        if (frames) {
            mcopy(frames + (u64)k * bpf, c.b[AVD_V9_OUT].va, in->out_size);
            if (cdump)
                mcopy(frames + (u64)k * bpf + in->out_size, c.b[AVD_V9_COUNTS].va, cdump);
        }
        out->nframes_done = k + 1;
        if ((rw.reply[0] >> 22) != 0 || ack >= 2) {
            fr->status = AVD_ST_REPLY;
            if (out->failed_frame == 0xffffffffu)
                out->failed_frame = k;
            status = AVD_ST_REPLY;
            out->res.step = 7;
            avd_msg(d, ack >= 2 ? "a frame-done ack is failed/fatal/discarded (see that frame's reply words; word 6 = errStatus)" : "frame-done for another client");
            if (!(in->flags & AVD_V9_F_KEEP_GOING))
                break;
            continue; /* its counts are not merged */
        } else if (ack == 1) {
            out->res.flags |= AVD_FL_WARN;
        }
        avd_v9_frame_done(st, ctl, (const u8 *)c.b[AVD_V9_COUNTS].va);
    }
    if (status == AVD_ST_OK)
        avd_msg(d, (out->res.flags & AVD_FL_WARN) ? "all frames done (warnings, see log)" : "all frames done, ack 0");

    /* step 8: diagnostics */
    out->m3_ctl = avd_rd_quiet(d, R_MCPU_CTL);
    out->m3_ready = avd_rd_quiet(d, R_M3_READY);
    out->inbox0 = avd_rd_quiet(d, R_INBOX0);
    out->outbox = avd_rd_quiet(d, R_OUTBOX);
    if (status != AVD_ST_OK || (out->res.flags & AVD_FL_WARN) || (in->flags & AVD_DEC_F_DART_DIAG))
        dart_errors(d, &out->dart_exc, &out->m3_log_idx, out->m3_log);

    /* step 9: teardown, as avd_decode */
    dart_off(&c);
    if (hard) {
        u32 s = avd_fail(d, status, out->res.step, out->res.msg[0] ? out->res.msg : "decode failed; M3 halted, power words restored");
        free_all(&c);
        return s;
    }
    free_all(&c);
    return avd_finish(d, status);
}

u32 avd_decode_vp9(struct avd_dev *d, const struct avd_v9_job *job, struct avd_seq_out *out, u8 *frames)
{
    struct avd_v9_plan plan;
    struct avd_v9_state *st;
    const char *why;
    u64 pa;
    u32 s;

    mzero(out, sizeof(*out));
    avd_begin(d, &out->res);
    out->failed_frame = 0xffffffffu;
    if (d->state != AVD_S_STARTED)
        return avd_refuse(d, AVD_ST_ORDER, "refused: DECODE_VP9 needs the A2 gate (START_CMD passed)");
    why = avd_v9_validate(job, &plan);
    if (why) {
        out->res.step = 1;
        return avd_refuse(d, AVD_ST_INPUT, why);
    }
    if (!d->ops.dma_alloc || !d->ops.dma_free || !d->ops.dsb)
        return avd_refuse(d, AVD_ST_ALLOC, "no DMA memory service in this build");
    if (!avd_live_power_check(d))
        return avd_fail(d, AVD_ST_POWER, 1, "AVD_SYS is no longer on (live PS read)");
    /* the probability contexts (6 x 0x771 bytes) do not go on the kernel stack */
    st = (struct avd_v9_state *)d->ops.dma_alloc(d->ops.ctx, round16k((u32)sizeof(*st)), &pa);
    if (!st) {
        out->res.step = 2;
        return avd_refuse(d, AVD_ST_ALLOC, "DMA scratch for the probability contexts could not be allocated");
    }
    s = v9_run(d, job, &plan, st, out, frames);
    d->ops.dma_free(d->ops.ctx, st, round16k((u32)sizeof(*st)));
    return s;
}

/* ---- AV1 (Avx): a sequence of frames (AVD.md "AV1 driver build (2026-11-26)"; pure logic in avd_av1.c) ---- */

/* the fp of frame f: zero what the previous frame wrote, copy head and work units, the kernel PIO headers for M3 slot `seq`, the patches with the real DVAs,
 * the diagnostic pokes; then the checks of the assembled fp against the control block and the CDF replay (cdf_in). NULL = ok. Memory only. */
static const char *a1_fp(struct dec *c, const struct avd_a1_job *job, const struct avd_a1_plan *plan, const struct avd_a1_frame *f, u32 seq, u32 *prev_wu, u32 cdf_in)
{
    const struct avd_a1_in *in = job->in;
    u8 *fpb = (u8 *)c->b[AVD_A1_FP].va;
    const struct avd_patch *pl = (const struct avd_patch *)(const void *)((const u8 *)job->blob + f->patch_off);
    const struct avd_a1_ctl *ctl = (const struct avd_a1_ctl *)(const void *)((const u8 *)job->blob + f->ctl_off);
    const char *why;
    u64 *dv = c->dv;
    u32 *by = c->by, i;
    mzero(fpb, AVD_A1_WU_BASE + *prev_wu);
    mcopy(fpb, (const u8 *)job->blob + f->head_off, f->head_size);
    mcopy(fpb + AVD_A1_WU_BASE, (const u8 *)job->blob + f->wu_off, f->wu_size);
    *prev_wu = f->wu_size;
    avd_a1_fix_pio(fpb, seq & 0x3fu);
    for (i = 0; i < f->npatch; i++)
        if (avd_apply_patch(fpb, AVD_A1_FP_SIZE, &pl[i], c->b[pl[i].buf].dva) != 0)
            return "a patch could not be applied";
    why = avd_a1_poke(fpb, in);
    if (why)
        return why;
    why = avd_a1_fp_validate(fpb, plan, f->wu_size, f->bs_size);
    if (why)
        return why;
    for (i = 0; i < AVD_SEQ_BUF_COUNT; i++) {
        dv[i] = c->b[i].dva;
        by[i] = c->b[i].va ? plan->size[i] : 0;
    }
    return avd_a1_fp_check(fpb, dv, by, plan, ctl, cdf_in, f->bs_size);
}

static u32 a1_run(struct avd_dev *d, const struct avd_a1_job *job, const struct avd_a1_plan *plan, struct avd_seq_out *out, u8 *frames)
{
    const struct avd_a1_in *in = job->in;
    struct dec c;
    struct avd_a1_cdfst pre, st;
    const char *why;
    u32 i, k, levels, timeout, status = AVD_ST_OK, hard = 0, r, pw = 0, bpf, cdump = (in->flags & AVD_A1_F_DUMP_CDF) ? AVD_A1_CDF : 0u;
    u64 base;
    u32 cmd[24];

    mzero(&c, sizeof(c));
    c.d = d;
    bpf = in->out_size + cdump;
    out->bytes_per_frame = bpf;
    levels = (in->flags & AVD_DEC_F_LEVELS3) ? 3u : 2u;
    base = in->dva_base ? in->dva_base : (levels == 3 ? DVA_DEFAULT3 : DVA_DEFAULT2);
    timeout = in->timeout_ms ? in->timeout_ms : 2000u;
    if (timeout > 30000u)
        timeout = 30000u;
    r = bufs_and_tables(&c, plan->size, AVD_SEQ_BUF_COUNT, levels, base, out->dva, out->pa);
    if (r) {
        out->res.step = r == 2 ? 2 : 3;
        return avd_refuse(d, r == 2 ? AVD_ST_ALLOC : AVD_ST_DART, r == 2 ? "DMA buffer allocation failed (or its PA is not 16 KiB aligned / below 2^42)"
                                                                        : "page tables could not be built or the buffers do not fit the DVA window");
    }
    out->dart_levels = levels;
    out->tables = c.pt.ntbl;
    for (i = 0; i < 4; i++)
        mcopy(c.b[AVD_A1_CDFQ0 + i].va, (const u8 *)job->blob + in->cdf_off + (u64)i * AVD_A1_CDF, AVD_A1_CDF);

    /* step 4: assemble and check every frame once before the hardware is touched (the M3 slot numbers are the ones the frames will get; the CDF replay runs on its own copy) */
    avd_a1_cdf_init(&pre);
    for (k = 0; k < in->nframes; k++) {
        const struct avd_a1_ctl *ctl = (const struct avd_a1_ctl *)(const void *)((const u8 *)job->blob + job->fr[k].ctl_off);
        u32 cin = avd_a1_cdf_in(&pre, ctl);
        why = a1_fp(&c, job, plan, &job->fr[k], (d->seq + k) % AVD_M3_SLOTS, &pw, cin);
        if (why) {
            free_all(&c);
            out->res.step = 4;
            out->failed_frame = k;
            return avd_refuse(d, AVD_ST_INPUT, why);
        }
        avd_a1_cdf_done(&pre, ctl, cin);
    }

    /* step 5: dart-avd0, once for the sequence */
    avd_log(d, AVD_LK_INFO, AVD_INFO_DEC_STEP, 5);
    r = dart_enable(&c, in->flags, levels, &out->res.flags);
    if (r == 1) {
        free_all(&c);
        out->res.step = 5;
        return avd_refuse(d, AVD_ST_DART, "dart-avd0 PROTECT bit 0 is set (TTBR/TCR locked): nothing written");
    }
    if (r == 2) {
        free_all(&c);
        out->res.step = 5;
        return avd_fail(d, AVD_ST_DART, 5, "dart-avd0 TTBR read-back mismatch: streams never enabled; M3 halted, power words restored");
    }

    avd_a1_cdf_init(&st);
    /* steps 6, 7 per frame */
    for (k = 0; k < in->nframes; k++) {
        const struct avd_a1_frame *f = &job->fr[k];
        const struct avd_a1_ctl *ctl = (const struct avd_a1_ctl *)(const void *)((const u8 *)job->blob + f->ctl_off);
        struct avd_seq_fres *fr = &out->fr[k];
        struct rwait rw;
        u32 seq = d->seq, ack, cin = avd_a1_cdf_in(&st, ctl);
        why = a1_fp(&c, job, plan, f, seq, &pw, cin);
        if (why) { /* cannot happen after the pre-pass; stop cleanly */
            fr->status = AVD_ST_INPUT;
            status = AVD_ST_INPUT;
            out->failed_frame = k;
            out->res.step = 4;
            avd_msg(d, why);
            break;
        }
        mzero(c.b[AVD_A1_CDF0 + ctl->pool].va, c.b[AVD_A1_CDF0 + ctl->pool].bytes); /* what the hardware writes into its own CDF buffer shows up in --dump-cdf; stale data does not */
        mzero(c.b[AVD_A1_BS].va, c.b[AVD_A1_BS].bytes);
        mcopy(c.b[AVD_A1_BS].va, (const u8 *)job->blob + f->bs_off, f->bs_size);
        mzero(c.b[AVD_A1_OUT].va, c.b[AVD_A1_OUT].bytes);
        avd_a1_build_cmd(cmd, (const u8 *)c.b[AVD_A1_FP].va, c.b[AVD_A1_FP].dva, seq, 0);
        if (k == 0)
            for (i = 0; i < 24; i++)
                out->cmd0[i] = cmd[i];
        fr->seq = seq;
        d->ops.dsb(d->ops.ctx);
        avd_log(d, AVD_LK_INFO, AVD_INFO_DEC_STEP, 6);
        if (send_cmd(d, cmd, &fr->ring)) {
            fr->status = status = AVD_ST_TIMEOUT;
            hard = 1;
            out->res.step = 6;
            out->failed_frame = k;
            avd_msg(d, "inbox 0 stays full");
            break;
        }
        d->seq = avd_seq_next(seq);
        mzero(&rw, sizeof(rw));
        if (!reply_wait(d, &rw, timeout)) {
            fr->status = status = AVD_ST_TIMEOUT;
            fr->nmsg = rw.nmsg;
            hard = 1;
            out->res.step = 7;
            out->failed_frame = k;
            avd_msg(d, "no frame-done record from the M3 within the timeout");
            break;
        }
        for (i = 0; i < AVD_REPLY_WORDS; i++)
            fr->reply[i] = rw.reply[i];
        fr->reply_valid = 1;
        fr->reply_off = rw.off;
        fr->poll_us = rw.poll_us;
        fr->nmsg = rw.nmsg;
        fr->ack = ack = (rw.reply[0] >> 5) & 0xfu;
        avd_log(d, AVD_LK_INFO, AVD_INFO_REPLY_ACK, ack);
        d->ops.dsb(d->ops.ctx);
        if (frames) {
            mcopy(frames + (u64)k * bpf, c.b[AVD_A1_OUT].va, in->out_size);
            if (cdump)
                mcopy(frames + (u64)k * bpf + in->out_size, c.b[AVD_A1_CDF0 + ctl->pool].va, cdump);
        }
        out->nframes_done = k + 1;
        avd_a1_cdf_done(&st, ctl, cin); /* host bookkeeping is deterministic: the next frame's patch list assumes it even after a failed ack */
        if ((rw.reply[0] >> 22) != 0 || ack >= 2) {
            fr->status = AVD_ST_REPLY;
            if (out->failed_frame == 0xffffffffu)
                out->failed_frame = k;
            status = AVD_ST_REPLY;
            out->res.step = 7;
            avd_msg(d, ack >= 2 ? "a frame-done ack is failed/fatal/discarded (see that frame's reply words; word 6 = errStatus)" : "frame-done for another client");
            if (!(in->flags & AVD_A1_F_KEEP_GOING))
                break;
        } else if (ack == 1) {
            out->res.flags |= AVD_FL_WARN;
        }
    }
    if (status == AVD_ST_OK)
        avd_msg(d, (out->res.flags & AVD_FL_WARN) ? "all frames done (warnings, see log)" : "all frames done, ack 0");

    /* step 8: diagnostics */
    out->m3_ctl = avd_rd_quiet(d, R_MCPU_CTL);
    out->m3_ready = avd_rd_quiet(d, R_M3_READY);
    out->inbox0 = avd_rd_quiet(d, R_INBOX0);
    out->outbox = avd_rd_quiet(d, R_OUTBOX);
    if (status != AVD_ST_OK || (out->res.flags & AVD_FL_WARN) || (in->flags & AVD_DEC_F_DART_DIAG))
        dart_errors(d, &out->dart_exc, &out->m3_log_idx, out->m3_log);

    /* step 9: teardown, as avd_decode */
    dart_off(&c);
    if (hard) {
        u32 s = avd_fail(d, status, out->res.step, out->res.msg[0] ? out->res.msg : "decode failed; M3 halted, power words restored");
        free_all(&c);
        return s;
    }
    free_all(&c);
    return avd_finish(d, status);
}

u32 avd_decode_av1(struct avd_dev *d, const struct avd_a1_job *job, struct avd_seq_out *out, u8 *frames)
{
    struct avd_a1_plan plan;
    const char *why;

    mzero(out, sizeof(*out));
    avd_begin(d, &out->res);
    out->failed_frame = 0xffffffffu;
    if (d->state != AVD_S_STARTED)
        return avd_refuse(d, AVD_ST_ORDER, "refused: DECODE_AV1 needs the A2 gate (START_CMD passed)");
    why = avd_a1_validate(job, &plan);
    if (why) {
        out->res.step = 1;
        return avd_refuse(d, AVD_ST_INPUT, why);
    }
    if (!d->ops.dma_alloc || !d->ops.dma_free || !d->ops.dsb)
        return avd_refuse(d, AVD_ST_ALLOC, "no DMA memory service in this build");
    if (!avd_live_power_check(d))
        return avd_fail(d, AVD_ST_POWER, 1, "AVD_SYS is no longer on (live PS read)");
    return a1_run(d, job, &plan, out, frames);
}

/* ---- B1 part 2: one frame on a dart-avd0 tree the caller owns (agxkmd node 1, the process mirror) ---- */

/* PROTECT clear, (tunables), TTBR / TCR (3 levels) of SIDs 0-2, read-back, flush, streams on. 0 = bound; 1 = PROTECT set (nothing written); 2 = TTBR
 * read-back mismatch (streams disabled again). Unlike dart_enable the previous TTBR / TCR are not kept: the mirror owns dart-avd0 while AVD is powered. */
static u32 mirror_bind(struct avd_dev *d, u32 ttbr, u32 tunables, u32 *res_flags)
{
    u32 i, sid, nerr = 0, tcr = 1u | DART_TCR_3LVL;
    if (avd_rd(d, R_DART + DART_PROTECT) & 1u)
        return 1;
    if (tunables) {
        u32 mis = 0;
        for (i = 0; i < avd_dart_tunables_count; i++) {
            const struct avd_dart_tun *t = &avd_dart_tunables[i];
            u32 old = avd_rd_quiet(d, R_DART + t->off), nv = (old & ~t->mask) | (t->value & t->mask);
            avd_wr_quiet(d, R_DART + t->off, nv);
            if ((avd_rd_quiet(d, R_DART + t->off) & t->mask) != (t->value & t->mask))
                mis++;
        }
        avd_log(d, AVD_LK_INFO, AVD_INFO_DART_TUN, mis);
        if (mis)
            *res_flags |= AVD_FL_WARN;
    }
    avd_wr_quiet(d, R_DART + DART_DISABLE_STREAMS, DART_SIDS_MASK); /* no walk of a half-written TTBR set */
    for (sid = 0; sid < DART_NSID; sid++) {
        avd_wr(d, R_DART + DART_TTBR + 4u * sid, ttbr);
        avd_wr(d, R_DART + DART_TCR + 4u * sid, tcr);
    }
    for (sid = 0; sid < DART_NSID; sid++)
        if (avd_rd_quiet(d, R_DART + DART_TTBR + 4u * sid) != ttbr)
            nerr++;
    if (nerr)
        return 2;
    for (sid = 0; sid < DART_NSID; sid++)
        dart_flush(d, sid);
    avd_wr(d, R_DART + DART_ENABLE_STREAMS, DART_SIDS_MASK);
    return 0;
}

void avd_mirror_unbind(struct avd_dev *d)
{
    u32 sid;
    if (!d->avd_ok)
        return;
    avd_wr_quiet(d, R_DART + DART_DISABLE_STREAMS, DART_SIDS_MASK);
    for (sid = 0; sid < DART_NSID; sid++)
        dart_flush(d, sid);
}

u32 avd_mirror_frame(struct avd_dev *d, struct avd_mframe *m)
{
    struct rwait rw;
    u32 cmd[24], i, r, timeout = m->timeout_ms ? m->timeout_ms : 500u, sid;
    avd_begin(d, &m->res);
    m->reply_valid = 0;
    m->ack = 0xffffffffu;
    m->bound = 0;
    if (d->state != AVD_S_STARTED)
        return avd_refuse(d, AVD_ST_ORDER, "refused: a node-1 frame needs the M3 started (cold sequence)");
    if (!m->fp || !m->ttbr || !d->ops.dsb)
        return avd_refuse(d, AVD_ST_INPUT, "refused: no fp, no tree or no dsb");
    if (!avd_live_power_check(d))
        return avd_fail(d, AVD_ST_POWER, 1, "AVD_SYS is no longer on (live PS read)");
    if (timeout > 30000u)
        timeout = 30000u;
    d->ops.dsb(d->ops.ctx); /* the fp and the tree (write-combined) are complete before the DART or the M3 can read them */
    if (m->bind) {
        r = mirror_bind(d, m->ttbr, m->tunables, &m->res.flags);
        if (r == 1)
            return avd_refuse(d, AVD_ST_DART, "dart-avd0 PROTECT bit 0 is set (TTBR/TCR locked): nothing written");
        if (r == 2) {
            avd_wr_quiet(d, R_DART + DART_DISABLE_STREAMS, DART_SIDS_MASK);
            return avd_fail(d, AVD_ST_DART, 5, "dart-avd0 TTBR read-back mismatch: streams disabled; M3 halted, power words restored");
        }
        m->bound = 1;
    } else {
        for (sid = 0; sid < DART_NSID; sid++)
            dart_flush(d, sid); /* every submit: the tree may have changed since the last job (unmaps / replacements in UPDATE_PAGE_TABLE) */
    }
    m->seq = d->seq;
    avd_build_decode_cmd(cmd, m->fp, m->fp_dva, m->seq, 0);
    for (i = 0; i < 24; i++)
        m->cmd[i] = cmd[i];
    if (send_cmd(d, cmd, &m->ring)) {
        m->dart_exc = avd_rd_quiet(d, R_DART + DART_EXC);
        return avd_fail(d, AVD_ST_TIMEOUT, 6, "inbox 0 stays full; M3 halted, power words restored");
    }
    d->seq = avd_seq_next(m->seq);
    mzero(&rw, sizeof(rw));
    if (!reply_wait(d, &rw, timeout)) {
        m->nmsg = rw.nmsg;
        m->dart_exc = avd_rd_quiet(d, R_DART + DART_EXC);
        return avd_fail(d, AVD_ST_TIMEOUT, 7, "no frame-done record from the M3 within the timeout; M3 halted, power words restored");
    }
    for (i = 0; i < AVD_REPLY_WORDS; i++)
        m->reply[i] = rw.reply[i];
    m->reply_valid = 1;
    m->poll_us = rw.poll_us;
    m->nmsg = rw.nmsg;
    m->ack = (rw.reply[0] >> 5) & 0xfu;
    d->ops.dsb(d->ops.ctx);
    avd_log(d, AVD_LK_INFO, AVD_INFO_REPLY_ACK, m->ack);
    if ((rw.reply[0] >> 22) != 0)
        return avd_refuse(d, AVD_ST_REPLY, "frame-done for another client");
    if (m->ack >= 2)
        return avd_refuse(d, AVD_ST_REPLY, "frame-done ack is failed/fatal/discarded (word 6 = errStatus)");
    return avd_finish(d, AVD_ST_OK);
}
