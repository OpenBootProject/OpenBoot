// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avdkmd core: AV1 (Avx, codec word 3) pure logic (AVD.md "AV1 driver build (2026-11-26)"): IOCTL structures, buffer plan, fp checks, PIO headers, the
 * M3 command, CDF slot bookkeeping. No hardware access; host-tested (test/avd_host_test.c) against gen/av1_fp.py / gen/av1_prep.py. */
#ifndef AVD_AV1_H
#define AVD_AV1_H
#include "avd_types.h"
#include "avd_ioctl.h"

/* ---- IOCTL_AVD_DECODE_AV1 (METHOD_OUT_DIRECT) ------------------------------------------------------------------------------------------------------
 * Input: struct avd_a1_in, nframes * struct avd_a1_frame, then the data the frame records point at (offsets from the start of the input, 8-byte aligned):
 * the four default CDF images (in->cdf_off, 4 * 0x23d0 bytes), per frame the fp head [0, 0x674), the work units (fp 0xc674 + 0x24 u), the patch list (struct
 * avd_patch, buffer ids = enum avd_a1_buf_id), the bitstream bytes the tile windows point into and the control block (struct avd_a1_ctl). The rest of the fp is
 * zero except the kernel PIO headers the driver writes (ConfigurePioHdrAvx). One call = one sequence: buffers are allocated and DART-mapped once and kept
 * across frames (CDF images, segment maps, MV stores, reference pictures); the driver replays the CDF save / load rules (avd_a1_cdf_*) and refuses a frame whose
 * patch list does not match them. Output: struct avd_seq_out (reused), then per decoded frame out_size bytes of the output surface (+ AVD_A1_CDF bytes with
 * AVD_A1_F_DUMP_CDF: the frame's own CDF buffer after the hardware wrote it). */
#define AVD_A1_MAGIC 0x31415641u /* 'AVA1' */
#define AVD_A1_VERSION 1u

#define AVD_A1_POOL 9u           /* pool slots: the lowest slot not held by one of the 8 reference slots is < 9 */
#define AVD_A1_CDF 0x23d0u       /* bytes of one CDF image */
#define AVD_A1_FP_SIZE 0x306bcu  /* validateAvxFields bound = plugin fp size */
#define AVD_A1_HEAD 0x674u       /* fp [0, 0x674) comes from the host (picture block, tile info, buffer ids) */
#define AVD_A1_TILEREC 0x674u    /* per-tile record (3 words), kernel PIO header only */
#define AVD_A1_WU_BASE 0xc674u
#define AVD_A1_WU_SIZE 0x24u
#define AVD_A1_TILES_MAX 256u
#define AVD_A1_FRAMES_MAX 64u
#define AVD_A1_FIFO_SIZE 0x100000u

enum avd_a1_buf_id {
    AVD_A1_FP = 0,
    AVD_A1_BS = 1,
    AVD_A1_OUT = 2,           /* linear NV12 output surface */
    AVD_A1_FIFO0 = 3,         /* 3..17: the 15 VP instruction FIFOs (1 MiB each) */
    AVD_A1_CDFQ0 = 18,        /* 18..21: default CDF images of q-context 0..3 (fp 0x290 when there is no primary reference) */
    AVD_A1_CDF0 = 22,         /* 22..30: the CDF buffer of pool slot p (fp 0x288 out, 0x290 in) */
    AVD_A1_SEG0 = 31,         /* 31..39: segmentation map of pool slot p (fp 0x2b0 write / 0x2b8 read) */
    AVD_A1_MV0 = 40,          /* 40..48: MV store of pool slot p (fp 0x2c0, motion-field sources 0x2c8..) */
    AVD_A1_WC18 = 49,         /* 49..51: fp 0x298..0x2a0 (p[0] of getPPSWorkBufSize) */
    AVD_A1_W1668 = 52,        /* fp 0x378 (p[5]) */
    AVD_A1_WS0 = 53,          /* 53..62: the ten session work buffers fp 0x2e8 .. 0x330 (sizes not ported: over-allocated) */
    AVD_A1_PIC0 = 63          /* pool slot p: 63 + 3 p + {0 reference picture, 1 luma tile header store, 2 chroma tile header store} */
};
#define AVD_A1_PIC(p, k) (AVD_A1_PIC0 + 3u * (p) + (k))
#define AVD_A1_PIC_REF 0u
#define AVD_A1_PIC_HDR_LUMA 1u
#define AVD_A1_PIC_HDR_CHROMA 2u
#define AVD_A1_BUF_END AVD_A1_PIC(AVD_A1_POOL, 0) /* 90 <= AVD_SEQ_BUF_COUNT */

#define AVD_A1_F_DUMP_CDF 0x10u   /* return the frame's own CDF buffer after every frame (bytes_per_frame = out_size + 0x23d0) */
#define AVD_A1_F_KEEP_GOING 0x40u /* go on after a frame whose ack is failed (2) */
#define AVD_A1_F_BIG_WORK 0x200u  /* variant: the ten unported session work buffers allocated 4x (a DART fault in a guard page names the one that is too small) */

#define AVD_A1_POKES 4u
struct avd_a1_in {
    u32 magic, version, flags, timeout_ms; /* flags: AVD_DEC_F_* | AVD_A1_F_*; timeout per frame, 0 = 2000 */
    u64 dva_base;
    u32 nframes, npool;
    u32 w, h, sb128;            /* the allocation plan (the only frame size of the job; 8-bit 4:2:0) */
    u32 out_size;               /* bytes of AVD_A1_OUT returned per frame (must equal the plan's out_bytes) */
    u32 bs_max;                 /* the bitstream buffer holds bs_max + AVD_BS_PAD bytes */
    u32 cdf_off;                /* 4 default CDF images, 4 * AVD_A1_CDF bytes */
    /* diagnostic fp edits, applied to the head after the patches and the PIO headers and before every check: word = (word & ~mask) | (val & mask) at off < 0x674 */
    u32 poke_n, poke_off[AVD_A1_POKES], poke_mask[AVD_A1_POKES], poke_val[AVD_A1_POKES];
    u32 reserved[4];
};

struct avd_a1_frame {
    u32 head_off, head_size;   /* head_size = 0x674 */
    u32 wu_off, wu_size;       /* n * 0x24 */
    u32 patch_off, npatch;
    u32 bs_off, bs_size;
    u32 ctl_off, ctl_size;     /* struct avd_a1_ctl */
    u32 reserved[6];           /* 64 bytes */
};

#define AVD_A1_NONE 0xffu
struct avd_a1_ctl {            /* 32 bytes: what the host decided, replayed and checked by the driver */
    u8 pool;                   /* pool slot of the picture this frame decodes (= its CDF / MV / segmap / picture buffers) */
    u8 intra;                  /* FrameIsIntra */
    u8 ref_pool[7];            /* pool slot of LAST..ALTREF (0xff when intra) */
    u8 nmf, mf_pool[3];        /* motion-field sources (pool slots of their MV stores) */
    u8 seg_cur, seg_prev;      /* pool slot of the segment map written / read (0xff = none) */
    u8 primary_slot;           /* reference slot ref_frame_idx[primary_ref_frame] (0..7) or 0xff = no primary reference -> default CDF of qctx */
    u8 qctx;                   /* default CDF image 0..3 */
    u8 fe_update;              /* !disable_frame_end_update_cdf: the frame writes its own CDF buffer */
    u8 refresh;                /* refresh_frame_flags */
    u8 type;                   /* 0 key, 1 inter, 2 intra-only, 3 switch */
    u8 reserved[12];
};

struct avd_a1_job {
    const struct avd_a1_in *in;
    const struct avd_a1_frame *fr;
    const void *blob;
    u32 len;
};

/* ---- buffer plan (plugin allocators FUN_000c9..., AVD.md AV1 Q2; av1_fp.sizes() / ref_layout()) ---- */
struct avd_a1_plan {
    u32 w, h, sb128, npool;
    u32 ls;                      /* NV12 output stride: align64(align2(W)), both planes */
    u32 out_bytes;               /* luma ls * H then chroma ls * H / 2 */
    u32 ref_stride, ref_chroma_off, ref_total; /* '420v' pool geometry of a reference picture (the hardware writes its own layout) */
    u32 raw[AVD_SEQ_BUF_COUNT];  /* the formula sizes (0 for buffers without one) */
    u32 size[AVD_SEQ_BUF_COUNT]; /* allocation sizes: raw with a 64 KiB floor, + 64 KiB slack on pictures and the output; 0 = not allocated */
};
/* 0 = ok, -1 = parameters out of range (w, h even 16..8192, npool 1..9, bs_max 1..64 MiB) */
int avd_a1_plan(u32 w, u32 h, u32 sb128, u32 npool, u32 bs_max, struct avd_a1_plan *p);

/* patch-list buffer names (vp_fifo<i>, cdf_q<q>, cdf<p>, segmap<p>, mv<p>, w_c18_<i>, w_e28 .. w_15b8, w_1668, hdr_luma<p>, hdr_chroma<p>, ref_pic<p>, out, bitstream); -1 = unknown.
 * Header-only (avdctl links no core code). */

static inline int a1_streq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static inline int a1_num_after(const char *n, const char *pre, u32 max)
{
    u32 l = 0, k = 0;
    while (pre[l]) {
        if (n[l] != pre[l])
            return -1;
        l++;
    }
    if (n[l] < '0' || n[l] > '9')
        return -1;
    while (n[l] >= '0' && n[l] <= '9') {
        k = k * 10u + (u32)(n[l] - '0');
        if (k >= max)
            return -1;
        l++;
    }
    return n[l] ? -1 : (int)k;
}

static inline int avd_a1_buf_id(const char *n)
{
    static const char *const ws[10] = {"w_e28", "w_ed8", "w_f88", "w_1038", "w_10e8", "w_1198", "w_1248", "w_12f8", "w_13a8", "w_15b8"};
    int k;
    u32 i;
    if (a1_streq(n, "bitstream")) return AVD_A1_BS;
    if (a1_streq(n, "out")) return AVD_A1_OUT;
    if (a1_streq(n, "w_1668")) return AVD_A1_W1668;
    for (i = 0; i < 10; i++)
        if (a1_streq(n, ws[i]))
            return (int)(AVD_A1_WS0 + i);
    if ((k = a1_num_after(n, "vp_fifo", 15)) >= 0) return AVD_A1_FIFO0 + k;
    if ((k = a1_num_after(n, "cdf_q", 4)) >= 0) return AVD_A1_CDFQ0 + k;
    if ((k = a1_num_after(n, "cdf", AVD_A1_POOL)) >= 0) return AVD_A1_CDF0 + k;
    if ((k = a1_num_after(n, "w_c18_", 3)) >= 0) return AVD_A1_WC18 + k;
    if ((k = a1_num_after(n, "segmap", AVD_A1_POOL)) >= 0) return AVD_A1_SEG0 + k;
    if ((k = a1_num_after(n, "mv", AVD_A1_POOL)) >= 0) return AVD_A1_MV0 + k;
    if ((k = a1_num_after(n, "ref_pic", AVD_A1_POOL)) >= 0) return (int)AVD_A1_PIC((u32)k, AVD_A1_PIC_REF);
    if ((k = a1_num_after(n, "hdr_luma", AVD_A1_POOL)) >= 0) return (int)AVD_A1_PIC((u32)k, AVD_A1_PIC_HDR_LUMA);
    if ((k = a1_num_after(n, "hdr_chroma", AVD_A1_POOL)) >= 0) return (int)AVD_A1_PIC((u32)k, AVD_A1_PIC_HDR_CHROMA);
    return -1;
}


int avd_a1_split(const void *blob, u32 len, struct avd_a1_job *job); /* 0 = ok; header + frame array bounds only */
/* header, plan, sections, ctl blocks, patches against the plan sizes. NULL = ok; plan is filled. */
const char *avd_a1_validate(const struct avd_a1_job *job, struct avd_a1_plan *plan);
const char *avd_a1_ctl_check(const struct avd_a1_ctl *c, u32 ctl_size, u32 npool);

/* ---- CDF slot bookkeeping (plugin vendor function / spec 7.20, AVD.md AV1 Q3): which CDF buffer a frame loads and which every reference slot holds afterwards ---- */
struct avd_a1_cdfst {
    u8 buf[8];                   /* buffer id (AVD_A1_CDFQ0 + q or AVD_A1_CDF0 + p) saved with reference slot i; 0 = nothing saved yet */
};
void avd_a1_cdf_init(struct avd_a1_cdfst *s);
/* the CDF buffer the frame loads (fp 0x290); 0 = invalid (primary slot empty) */
u32 avd_a1_cdf_in(const struct avd_a1_cdfst *s, const struct avd_a1_ctl *c);
/* after the frame: every refreshed slot gets this frame's own CDF buffer (frame-end update on) or the buffer it loaded */
void avd_a1_cdf_done(struct avd_a1_cdfst *s, const struct avd_a1_ctl *c, u32 cdf_in);
/* fp 0x570 bits 6-10 / 11-15: buffer id + 1 (0 for a default image) */
u32 avd_a1_cdf_idword(u32 buf);

/* ---- fp ---- */
void avd_a1_fix_pio(u8 *fp, u32 slot); /* ConfigurePioHdrAvx (kext <kext address>) for M3 slot `slot`, one VP group */
const char *avd_a1_poke(u8 *fp, const struct avd_a1_in *in);
/* validateAvxFields + the codec word + sizes against the plan; wu_size = bytes of work units sent; bs_len = real bitstream bytes */
const char *avd_a1_fp_validate(const u8 *fp, const struct avd_a1_plan *p, u32 wu_size, u32 bs_len);
/* after the patches: every 42-bit DVA field names the buffer the control block says (dva[id] = base, bytes[id] = requested sizes), buffer-id words 0x568 / 0x570 /
 * 0x574 agree with it and with the CDF replay (cdf_in), the tile windows lie inside the bitstream. NULL = ok. */
const char *avd_a1_fp_check(const u8 *fp, const u64 *dva, const u32 *bytes, const struct avd_a1_plan *p, const struct avd_a1_ctl *c, u32 cdf_in, u32 bs_len);
/* the 24-word M3 decode command (PrepareM3DecodeCommandAvx <kext address>) */
void avd_a1_build_cmd(u32 w[24], const u8 *fp, u64 fp_dva, u32 seq, u32 client);

#endif
