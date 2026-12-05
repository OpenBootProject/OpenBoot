// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avdkmd core: VP9 (Lgh) pure logic (AVD.md "VP9 driver build (2026-11-26)"): buffer plan, fp checks, PIO headers, M3 command, probability contexts
 * and the libvpx backward adaptation from the hardware count buffer. No hardware access; host-tested (test/avd_host_test.c). */
#ifndef AVD_VP9_H
#define AVD_VP9_H
#include "avd_types.h"
#include "avd_ioctl.h"

/* generated tables (gen/gen_vp9_tables.py) */
extern const unsigned char avd_v9_default_ctx[AVD_V9_CTX];
extern const unsigned char avd_v9_kf_uv[90];
extern const unsigned char avd_v9_kf_partition[48];
extern const unsigned char avd_v9_inv_map[255];

/* context offsets (vp9_fp.py) */
#define V9_SEG_TREE 0u
#define V9_SEG_PRED 7u
#define V9_TX8 10u
#define V9_TX16 12u
#define V9_TX32 16u
#define V9_COEF 0x16u
#define V9_SKIP 0x646u
#define V9_INTER_MODE 0x649u
#define V9_INTERP 0x65eu
#define V9_INTRA_INTER 0x666u
#define V9_COMP_INTER 0x66au
#define V9_SINGLE_REF 0x66fu
#define V9_COMP_REF 0x679u
#define V9_Y_MODE 0x67eu
#define V9_UV_MODE 0x6a2u
#define V9_PARTITION 0x6fcu
#define V9_MV_JOINT 0x72cu
#define V9_MV_COMP 0x72fu
#define V9_MV_FP 0x75bu
#define V9_MV_HP 0x76du

/* ---- buffer plan (plugin allocators 0x862b0 / 0x865e8, AVD.md Q2) ---- */
struct avd_v9_plan {
    u32 w, h, tcl2, trl2, nslots;
    u32 ls, cs;                 /* NV12 output strides (getSWRStride: align64(align2(W))) */
    u32 out_chroma_off, out_bytes; /* chroma plane at ls * align2(H); bytes of the cropped-height surface */
    u32 ref_stride, ref_chroma_off, ref_total; /* '420v' pool geometry of a reference store (the hardware writes its own layout into it) */
    u32 raw[AVD_SEQ_BUF_COUNT];  /* the formula sizes by buffer id (work buffers, MV, segmap, probs, counts, hdr stores, fifo); 0 for the others */
    u32 size[AVD_SEQ_BUF_COUNT]; /* allocation sizes: raw with a 64 KiB floor, + 64 KiB slack on pictures and the output; 0 = not allocated */
};
/* 0 = ok, -1 = parameters out of range (w, h 8..8192, tile logs <= 6 / 2, nslots 1..17, bs_max 1..64 MiB) */
int avd_v9_plan(u32 w, u32 h, u32 tcl2, u32 trl2, u32 nslots, u32 bs_max, struct avd_v9_plan *p);
/* patch-list buffer names (vp_fifo<i>, counts, work_a..work_f, work_lf, probs<k>, segmap<k>, mv<k>, ref_pic<s>, hdr_luma<s>, hdr_chroma<s>, out_nv12, bitstream); -1 = unknown */
static inline int v9_num_after(const char *n, const char *pre, u32 max)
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

static inline int v9_streq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static inline int avd_v9_buf_id(const char *n)
{
    static const char *const work[7] = {"work_a", "work_b", "work_c", "work_d", "work_e", "work_f", "work_lf"};
    int k;
    u32 i;
    if (v9_streq(n, "bitstream")) return AVD_V9_BS;
    if (v9_streq(n, "out_nv12")) return AVD_V9_OUT;
    if (v9_streq(n, "counts")) return AVD_V9_COUNTS;
    for (i = 0; i < 7; i++)
        if (v9_streq(n, work[i]))
            return (int)(AVD_V9_WORK_A + i);
    if ((k = v9_num_after(n, "vp_fifo", 15)) >= 0) return AVD_V9_FIFO0 + k;
    if ((k = v9_num_after(n, "probs", 4)) >= 0) return AVD_V9_PROBS0 + k;
    if ((k = v9_num_after(n, "segmap", 8)) >= 0) return AVD_V9_SEGMAP0 + k;
    if ((k = v9_num_after(n, "mv", 5)) >= 0) return AVD_V9_MV0 + k;
    if ((k = v9_num_after(n, "ref_pic", AVD_V9_SLOTS_MAX)) >= 0) return (int)AVD_V9_PIC((u32)k, AVD_V9_PIC_REF);
    if ((k = v9_num_after(n, "hdr_luma", AVD_V9_SLOTS_MAX)) >= 0) return (int)AVD_V9_PIC((u32)k, AVD_V9_PIC_HDR_LUMA);
    if ((k = v9_num_after(n, "hdr_chroma", AVD_V9_SLOTS_MAX)) >= 0) return (int)AVD_V9_PIC((u32)k, AVD_V9_PIC_HDR_CHROMA);
    return -1;
}



/* ---- input blob ---- */
struct avd_v9_job {
    const struct avd_v9_in *in;
    const struct avd_v9_frame *fr;
    const void *blob;
    u32 len;
};
int avd_v9_split(const void *blob, u32 len, struct avd_v9_job *job); /* 0 = ok; header + frame array bounds only */
/* header, plan, sections, patches against the plan sizes, ctl blocks, slots. NULL = ok. plan is filled. */
const char *avd_v9_validate(const struct avd_v9_job *job, struct avd_v9_plan *plan);
const char *avd_v9_ctl_check(const struct avd_v9_ctl *c, u32 ctl_size);

/* ---- fp ---- */
void avd_v9_fix_pio(u8 *fp, u32 slot); /* CAvdApCommHibiscus::ConfigurePioHdrLgh (kext <kext address>) for M3 slot `slot` */
const char *avd_v9_poke(u8 *fp, const struct avd_v9_in *in); /* the diagnostic head edits; NULL = ok */
/* validateLghFields + sizes against the plan; wu_size = bytes of work units sent; bs_len = real bitstream bytes */
const char *avd_v9_fp_validate(const u8 *fp, const struct avd_v9_plan *p, u32 wu_size, u32 bs_len);
/* after the patches: every 42-bit DVA field names its own buffer (dva[id], bytes[id] = requested sizes), the picture planes fit, the tile windows lie inside the
 * bitstream. nref = 0 or 3 (ref_slot[3]). NULL = ok. */
const char *avd_v9_fp_check(const u8 *fp, const u64 *dva, const u32 *bytes, const struct avd_v9_plan *p, u32 cur_slot, const u8 *ref_slot, u32 nref, u32 probs_idx,
                            u32 bs_len);
/* the 24-word M3 decode command (PrepareM3DecodeCommandLgh <kext address>) */
void avd_v9_build_cmd(u32 w[24], const u8 *fp, u64 fp_dva, u32 seq, u32 client);

/* ---- probability state (host side of the codec, vp9_fp.py Seq.decode / Seq.done) ---- */
struct avd_v9_state {
    u8 ctx[4][AVD_V9_CTX]; /* the four saved probability contexts */
    u8 used[AVD_V9_CTX];   /* the context the current frame decodes with (before the key-frame table swap) */
    u8 cur[AVD_V9_CTX];    /* adaptation result */
};
void avd_v9_state_init(struct avd_v9_state *s);
/* builds the hardware probability buffer content hw[0x771] of one frame. head10 = the first 10 bytes the buffer holds now. Also saves the context for frames
 * that do not adapt (error_res or frame_parallel with refresh_frame_context). dl = the c->ndelta deltas. */
void avd_v9_frame_probs(struct avd_v9_state *s, const struct avd_v9_ctl *c, const struct avd_v9_delta *dl, const u8 *head10, u8 *hw);
/* after the frame ran: merge the hardware count buffer (buffer start, data at +4) into the saved context (frames with error_res = 0 and frame_parallel = 0) */
void avd_v9_frame_done(struct avd_v9_state *s, const struct avd_v9_ctl *c, const u8 *counts);
int avd_v9_frame_adapts(const struct avd_v9_ctl *c);

#endif
