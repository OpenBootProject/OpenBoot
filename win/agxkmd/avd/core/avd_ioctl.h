// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avdkmd: IOCTL contract between avdctl.exe and the driver (AVD.md T3.3). Fixed layout, no pointers. */
#ifndef AVD_IOCTL_H
#define AVD_IOCTL_H
#include "avd_types.h"

#define AVD_FN_POWER_READ    0x800
#define AVD_FN_POWER_ON      0x801
#define AVD_FN_IDENTITY      0x802
#define AVD_FN_INIT          0x803
#define AVD_FN_FW_LOAD       0x804
#define AVD_FN_MCPU_START    0x805
#define AVD_FN_START_CMD     0x806
#define AVD_FN_POWER_RESTORE 0x807
#define AVD_FN_DECODE        0x808
#define AVD_FN_DECODE_SEQ    0x809
#define AVD_FN_DECODE_VP9    0x80a
#define AVD_FN_DECODE_AV1    0x80b

#ifdef CTL_CODE
#define AVD_IOCTL(fn) CTL_CODE(FILE_DEVICE_UNKNOWN, (fn), METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_AVD_POWER_READ    AVD_IOCTL(AVD_FN_POWER_READ)
#define IOCTL_AVD_POWER_ON      AVD_IOCTL(AVD_FN_POWER_ON)
#define IOCTL_AVD_IDENTITY      AVD_IOCTL(AVD_FN_IDENTITY)
#define IOCTL_AVD_INIT          AVD_IOCTL(AVD_FN_INIT)
#define IOCTL_AVD_FW_LOAD       AVD_IOCTL(AVD_FN_FW_LOAD)
#define IOCTL_AVD_MCPU_START    AVD_IOCTL(AVD_FN_MCPU_START)
#define IOCTL_AVD_START_CMD     AVD_IOCTL(AVD_FN_START_CMD)
#define IOCTL_AVD_POWER_RESTORE AVD_IOCTL(AVD_FN_POWER_RESTORE)
/* METHOD_OUT_DIRECT: the input (fp, bitstream) stays in the system buffer while the output is written through the caller's own pages; with METHOD_BUFFERED
 * both would share one buffer and the first output byte would destroy the input. */
#define IOCTL_AVD_DECODE        CTL_CODE(FILE_DEVICE_UNKNOWN, AVD_FN_DECODE, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)
#define IOCTL_AVD_DECODE_SEQ    CTL_CODE(FILE_DEVICE_UNKNOWN, AVD_FN_DECODE_SEQ, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)
#define IOCTL_AVD_DECODE_VP9    CTL_CODE(FILE_DEVICE_UNKNOWN, AVD_FN_DECODE_VP9, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)
#define IOCTL_AVD_DECODE_AV1    CTL_CODE(FILE_DEVICE_UNKNOWN, AVD_FN_DECODE_AV1, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)
#endif

#define AVD_DEVICE_PATH "\\\\.\\avdkmd"
#define AVD_FW_PATH_MAX 260 /* WCHARs, NUL-terminated Win32 path; the driver prefixes \??\ */

struct avd_fw_load_in {
    unsigned short path[AVD_FW_PATH_MAX];
};

/* status */
#define AVD_ST_OK 0u
#define AVD_ST_ORDER 1u       /* refused: a predecessor step has not passed; no hardware access happened */
#define AVD_ST_POWER 2u       /* AVD_SYS is not on (read-back actual != 0xf) or a power poll failed */
#define AVD_ST_TIMEOUT 3u     /* a bounded wait ran out */
#define AVD_ST_IDENT 4u       /* version register is not the Hibiscus value */
#define AVD_ST_FW 5u          /* blob refused (size, vector table, read-back) */
#define AVD_ST_VERIFY 6u      /* a read-back did not match */
#define AVD_ST_REPLY 7u       /* start-command reply not as expected */
#define AVD_ST_IO 8u          /* file or mapping error in the driver */
#define AVD_ST_GUARD 9u       /* the core refused an access (guard violation); should never happen */
#define AVD_ST_INPUT 10u      /* decode input refused (layout, sizes, patch list); no hardware access */
#define AVD_ST_ALLOC 11u      /* DMA memory could not be allocated; no hardware access */
#define AVD_ST_DART 12u       /* dart-avd0 page tables or registers */

/* flags */
#define AVD_FL_RESTORED 0x1u      /* the recorded power words were written back on this call */
#define AVD_FL_WARN 0x2u          /* the step passed with a warning (see log / msg) */
#define AVD_FL_POWERED_BY_US 0x4u /* a power word is currently recorded for restore */
#define AVD_FL_NO_RESTORE 0x8u    /* restore had nothing recorded */

/* log kinds */
#define AVD_LK_READ 0u
#define AVD_LK_WRITE 1u
#define AVD_LK_INFO 2u     /* pa = info id (AVD_INFO_*), val = value */
#define AVD_LK_MISMATCH 3u /* pa = register, val = read value; next entry is INFO AVD_INFO_EXPECTED */

#define AVD_INFO_EXPECTED 1u
#define AVD_INFO_ATTEMPTS 2u   /* polls used by the last wait */
#define AVD_INFO_TUN_WRITTEN 3u
#define AVD_INFO_TUN_MISMATCH 4u
#define AVD_INFO_FW_WORDS 5u
#define AVD_INFO_REPLY_OFF 6u
#define AVD_INFO_REPLY_W0 7u
#define AVD_INFO_REPLY_ACK 8u
#define AVD_INFO_SRAM_WORD 9u  /* val = data SRAM word dumped on a failed M3 boot */
#define AVD_INFO_TUN_VERIFIED 10u

#define AVD_INFO_DEC_STEP 11u     /* val = decode sub-step number reached (see avd_dec.c) */
#define AVD_INFO_DART_ERR 12u     /* INFO entries: (unsigned)pa = id; pa >> 32 = the sub index (here the DART register offset), val = value */
#define AVD_INFO_REPLY_W 13u      /* pa >> 32 = reply word index, val = word */
#define AVD_INFO_DART_TUN 15u     /* DART tunables: val = mismatches */
#define AVD_INFO_POLL_US 16u      /* microseconds spent waiting for the reply */
#define AVD_INFO_DART_PARAMS 17u  /* dart-avd0 +0x8 (PARAMS: bits 21:16 = input address bits) */
#define AVD_INFO_DART_TCR 18u     /* the TCR value written to SIDs 0-2 */

#define AVD_LOG_MAX 200u
#define AVD_MSG_MAX 120u

struct avd_log_ent {
    u64 pa;
    u32 val;
    u32 kind;
};

struct avd_result {
    u32 version;      /* 1 */
    u32 status;       /* AVD_ST_* */
    u32 step;         /* T3.2 step number of the failing step, 0 when ok */
    u32 state;        /* enum avd_state after the call */
    u32 flags;
    u32 nlog;
    u32 dropped;      /* log entries that did not fit */
    u32 violations;   /* guard violations so far (must stay 0) */
    char msg[AVD_MSG_MAX];
    struct avd_log_ent log[AVD_LOG_MAX];
};


/* ---- A3: one-frame decode (AVD.md A3 build) ----------------------------------------------------------------
 * IOCTL_AVD_DECODE input (METHOD_BUFFERED): struct avd_dec_in, then npatch * struct avd_patch, then fp_size bytes of fp, then bs_size bytes of
 * bitstream (every part starts at an 8-byte aligned offset from the start of the input; see AVD_DEC_ALIGN8). Output: struct avd_dec_out followed by
 * nv12_bytes of picture data (the output surface as the hardware wrote it, stride-padded). */
#define AVD_DEC_MAGIC 0x4a445641u /* 'AVDJ' */
#define AVD_DEC_VERSION 1u

enum avd_buf_id {
    AVD_BUF_FP = 0,        /* frame params; size = fp_size */
    AVD_BUF_BITSTREAM = 1, /* slice data; size = bs_size + AVD_BS_PAD */
    AVD_BUF_OUT = 2,       /* linear NV12 output surface */
    AVD_BUF_REF = 3,       /* current-picture reference store (luma + chroma planes) */
    AVD_BUF_COLOC = 4,     /* co-located MV store */
    AVD_BUF_HDR_LUMA = 5,
    AVD_BUF_HDR_CHROMA = 6,
    AVD_BUF_SPS_WORK = 7,
    AVD_BUF_WORK0 = 8,     /* 8..10 */
    AVD_BUF_PPS_TILE0 = 11, /* 11..14 */
    AVD_BUF_FIFO0 = 15,    /* 15..29: the 15 VP instruction FIFOs */
    AVD_BUF_COUNT = 30
};
#define AVD_BS_PAD 0x10000u
#define AVD_FP_MAX 0x113148u  /* validateAvcFields: workOffset[0] + numWorks * 0x2c <= 0x113148 */
#define AVD_FP_MIN 0xd2a08u   /* the work-unit area starts at 0xd2a08 */
#define AVD_BUF_MAX (64u << 20)
#define AVD_PATCH_MAX 512u
#define AVD_DEC_ALIGN8(x) (((x) + 7u) & ~7u)

#define AVD_DEC_F_LEVELS2 0x1u  /* DART: 2 levels (the default since 0.2.1.0; kept so old command lines still mean the same) */
#define AVD_DEC_F_LEVELS3 0x8u  /* DART: 3 levels (TCR bit 3) with the ADT window at 1 TiB; A3 001 showed TCR = 1 walks 2 levels (AVD.md A3 debug) */
#define AVD_DEC_F_NO_TUNABLES 0x2u /* skip the 22 dart-tunables-instance-0 writes (diagnosis only) */
#define AVD_DEC_F_DART_DIAG 0x4u   /* read the DART exception / error registers also when the decode passed (they are read after a failure or warning anyway; whether they all exist on dart-avd0 is [O]) */

struct avd_patch {      /* AppleAVDCommandPatcher::patchCommand request with the buffer named by id (AVD.md 2.2) */
    u32 fp_off;         /* byte offset in fp of the 4 or 2 byte field */
    u32 buf;            /* enum avd_buf_id */
    u64 addend;         /* byte offset inside that buffer (< its size) */
    u64 mask;
    u32 shift;
    u32 bitfield;
    u32 size;           /* 4 or 2 */
    u32 pad;
};

struct avd_dec_in {
    u32 magic;
    u32 version;
    u32 flags;          /* AVD_DEC_F_* */
    u32 timeout_ms;     /* reply wait, 0 = 2000 */
    u64 dva_base;       /* 0 = default */
    u32 fp_size;
    u32 npatch;
    u32 bs_size;
    u32 out_size;       /* bytes of AVD_BUF_OUT returned to the caller (<= buf_size[AVD_BUF_OUT]) */
    u32 buf_size[AVD_BUF_COUNT]; /* bytes, 0 = not allocated; FP and BITSTREAM are derived from fp_size / bs_size and ignored here */
    u32 reserved[6];
};

#define AVD_REPLY_WORDS 20u
#define AVD_M3_LOG_WORDS 256u
struct avd_dec_out {
    struct avd_result res;
    u64 dva[AVD_BUF_COUNT];
    u64 pa[AVD_BUF_COUNT];
    u32 cmd[24];                 /* the 96-byte command that was written to the ring */
    u32 reply[AVD_REPLY_WORDS];  /* the frame-done record (80 bytes) when reply_valid */
    u32 reply_valid;
    u32 reply_off;               /* outbox data of the frame-done message */
    u32 nmsg;                    /* outbox messages seen (all types) */
    u32 dart_levels;
    u32 dart_exc;                /* DART exception word 0 after the run */
    u32 tables;                  /* page-table pages used */
    u32 m3_ctl, m3_ready, inbox0, outbox;
    u32 nv12_bytes;              /* bytes following this struct */
    u32 m3_log_idx;              /* the M3 firmware's trace index (data SRAM 0x10a2908 = M3 0x1000e908), read after a failure or with --dart-diag */
    u32 m3_log[AVD_M3_LOG_WORDS];/* the last AVD_M3_LOG_WORDS words of its 1024-word trace ring at data SRAM +0 (M3 0x10000000), oldest first */
    u32 pad;
};

/* ---- A4a: a sequence of frames with references (AVD.md "A4a build") ------------------------------------------------------------------------
 * IOCTL_AVD_DECODE_SEQ (METHOD_OUT_DIRECT). Input: struct avd_seq_in, nframes * struct avd_seq_frame, then the data the frame records point at
 * (offsets from the start of the input, 8-byte aligned): per frame the fp head [0, head_size) (picture block + slice records), the work units
 * (fp bytes [0xd2a08, 0xd2a08 + wu_size)), the patch list and the bitstream. The rest of the fp is zero, as after the kernel's sectioned copy
 * (AVD.md 2.2). All buffers are allocated and mapped once, the DART is enabled once; the per-picture buffers of every DPB slot (reference store,
 * co-located MVs, two tile-header stores) live for the whole sequence, so frame k reads what frames < k wrote. fp, bitstream and the output
 * surface are refilled per frame. Output: struct avd_seq_out, then per decoded frame out_size bytes of the output surface (+ ref_dump bytes of
 * the current picture's reference store with AVD_SEQ_F_DUMP_REF). */
#define AVD_SEQ_MAGIC 0x53445641u /* 'AVDS' */
#define AVD_SEQ_VERSION 1u
#define AVD_SEQ_SLOTS 17u         /* 16 references + the current picture */
#define AVD_SEQ_FRAMES_MAX 64u
#define AVD_SLOT_REF 0u           /* per-slot buffer kinds, in id order */
#define AVD_SLOT_COLOC 1u
#define AVD_SLOT_HDR_LUMA 2u
#define AVD_SLOT_HDR_CHROMA 3u
#define AVD_SEQ_BUF_COUNT (AVD_BUF_COUNT + 4u * (AVD_SEQ_SLOTS - 1u)) /* 94: slot 0 = ids 3..6 (the A3 ids), slot s >= 1 = 30 + 4 (s - 1) + kind */
#define AVD_SLOT_BUF(s, kind) ((s) == 0 ? AVD_BUF_REF + (kind) : AVD_BUF_COUNT + 4u * ((s) - 1u) + (kind))

#define AVD_SEQ_F_DUMP_REF 0x10u  /* also return the current picture's reference store (ref_dump bytes) after every frame */
#define AVD_SEQ_F_ZERO_SLOT 0x20u /* zero the current slot's four buffers before each frame (diagnosis) */
#define AVD_SEQ_F_KEEP_GOING 0x40u /* go on after a frame whose ack is failed (2); default: stop the sequence there (DART off, no restore) */

struct avd_seq_frame {
    u32 head_off, head_size;   /* fp [0, head_size): 0x918 + nslices * 0x3bc rounded to 8 */
    u32 wu_off, wu_size;       /* fp [0xd2a08, 0xd2a08 + wu_size) */
    u32 patch_off, npatch;     /* struct avd_patch[npatch]; buffer ids < AVD_SEQ_BUF_COUNT */
    u32 bs_off, bs_size;
    u32 cur_slot;              /* DPB slot of the picture decoded by this frame */
    u32 nref;                  /* entries of ref_slot (= the fp 0x118 count) */
    u8 ref_slot[16];           /* DPB slot of fp reference r */
    u32 reserved[4];
};

struct avd_seq_in {
    u32 magic, version, flags, timeout_ms; /* flags: AVD_DEC_F_* | AVD_SEQ_F_*; timeout per frame, 0 = 2000 */
    u64 dva_base;
    u32 nframes, nslots;
    u32 out_size;               /* bytes of AVD_BUF_OUT returned per frame */
    u32 ref_dump;               /* bytes of the current reference store returned per frame with AVD_SEQ_F_DUMP_REF, else 0 */
    u32 bs_max;                 /* the bitstream buffer holds bs_max + AVD_BS_PAD bytes */
    u32 buf_size[AVD_SEQ_BUF_COUNT]; /* 0 = not allocated; FP / BITSTREAM ignored (AVD_FP_MAX / bs_max) */
    u32 reserved[5];
};

struct avd_seq_fres {
    u32 status;                 /* AVD_ST_OK, AVD_ST_REPLY (ack >= 2 or another client), AVD_ST_TIMEOUT, AVD_ST_INPUT (not run) */
    u32 ack, reply_valid, reply_off, poll_us, nmsg, seq, ring;
    u32 reply[AVD_REPLY_WORDS];
};

struct avd_seq_out {
    struct avd_result res;
    u32 nframes_done;           /* frames whose reply was read (their surfaces follow) */
    u32 failed_frame;           /* first frame that did not pass, or 0xffffffff */
    u32 bytes_per_frame;        /* out_size + ref_dump */
    u32 dart_levels, dart_exc, tables;
    u32 m3_ctl, m3_ready, inbox0, outbox;
    u64 dva[AVD_SEQ_BUF_COUNT];
    u64 pa[AVD_SEQ_BUF_COUNT];
    u32 cmd0[24];               /* the command of frame 0 */
    struct avd_seq_fres fr[AVD_SEQ_FRAMES_MAX];
    u32 m3_log_idx;
    u32 m3_log[AVD_M3_LOG_WORDS];
    u32 pad;
};


/* ---- VP9 (Lgh, codec word 2): a sequence of frames (AVD.md "VP9 driver build (2026-11-26)") --------------------------------------------------------
 * IOCTL_AVD_DECODE_VP9 (METHOD_OUT_DIRECT). Input: struct avd_v9_in, nframes * struct avd_v9_frame, then the data the frame records point at (offsets from the
 * start of the input, 8-byte aligned): per frame the fp head [0, 0x40c), the work units (fp 0x100c + 0x24 j), the patch list, the bitstream (one VP9 frame) and
 * the control block (struct avd_v9_ctl + deltas). The rest of the fp is zero (the tile records at 0x40c are kernel PIO headers the driver writes).
 * Buffers: ids below, allocated once from the plan (avd_v9_plan: frame size, tile logs, slot count), the DART is enabled once. The probability contexts are
 * host state kept INSIDE the call: per frame the driver builds the 0x771-byte probability buffer from the saved contexts + the delta script, runs the frame and,
 * when the frame adapts (error_res = 0 and frame_parallel = 0), merges the hardware count buffer into the saved context (libvpx adaptation, same C code as the
 * host test). Output: struct avd_seq_out (reused: fr[k].status/ack/reply...), then per decoded frame out_size bytes of the output surface (+ AVD_V9_COUNTS_BYTES
 * with AVD_V9_F_DUMP_COUNTS: the count buffer after that frame). */
#define AVD_V9_MAGIC 0x39565641u /* 'AVV9' */
#define AVD_V9_VERSION 1u

enum avd_v9_buf_id {
    AVD_V9_FP = 0,
    AVD_V9_BS = 1,
    AVD_V9_OUT = 2,          /* linear NV12 output surface */
    AVD_V9_FIFO0 = 3,        /* 3..17: the 15 VP instruction FIFOs (1 MiB each) */
    AVD_V9_COUNTS = 18,      /* fp 0x120: symbol counts written by the hardware (0x2ffc, data at +4) */
    AVD_V9_WORK_A = 19,      /* work_a .. work_f = 19..24 (fp 0x128 0x12c 0x134 0x138 0x13c 0x140) */
    AVD_V9_WORK_LF = 25,     /* fp 0x158 */
    AVD_V9_PROBS0 = 26,      /* 26..29: 4 probability buffers (fp 0x144), rotating per frame */
    AVD_V9_SEGMAP0 = 30,     /* 30..37: 8 segmentation maps (fp 0x148 write / 0x14c read) */
    AVD_V9_MV0 = 38,         /* 38..42: 5 MV stores (fp 0x150 current / 0x154 previous) */
    AVD_V9_PIC0 = 43         /* slot s: 43 + 3 s + {0 reference store, 1 luma tile header store, 2 chroma tile header store} */
};
#define AVD_V9_PIC(s, k) (AVD_V9_PIC0 + 3u * (s) + (k))
#define AVD_V9_PIC_REF 0u
#define AVD_V9_PIC_HDR_LUMA 1u
#define AVD_V9_PIC_HDR_CHROMA 2u
#define AVD_V9_SLOTS_MAX 17u     /* AVD_V9_PIC(16, 2) = 93 < AVD_SEQ_BUF_COUNT */
#define AVD_V9_FRAMES_MAX 64u

#define AVD_V9_FP_SIZE 0x2500cu
#define AVD_V9_HEAD 0x40cu       /* fp [0, 0x40c) comes from the host */
#define AVD_V9_TILEREC 0x40cu    /* tile records (3 words each), kernel PIO header only */
#define AVD_V9_WU_BASE 0x100cu
#define AVD_V9_WU_SIZE 0x24u
#define AVD_V9_TILES_MAX 256u
#define AVD_V9_CTX 0x771u        /* probability context */
#define AVD_V9_PROBS_BYTES 0x779u
#define AVD_V9_COUNTS_BYTES 0x2ffcu
#define AVD_V9_DELTAS_MAX 2048u

#define AVD_V9_F_DUMP_COUNTS 0x10u /* return the count buffer after every frame (bytes_per_frame = out_size + 0x2ffc) */
#define AVD_V9_F_KEEP_GOING 0x40u  /* go on after a frame whose ack is failed (2); its counts are not merged */
#define AVD_V9_F_BIG_HDR 0x200u    /* variant: every tile-header store (luma / chroma, every slot) allocated 4x the planned size (AVD.md open item 3) */

struct avd_v9_delta {   /* one compressed-header update: kind 0 = diff_update (val = delta index, probability inv_remapped), kind 1 = mv_update (val = new probability) */
    u16 off;            /* byte offset in the 0x771-byte context */
    u8 kind;
    u8 val;
};

struct avd_v9_ctl {     /* 28 bytes, followed by ndelta * struct avd_v9_delta */
    u8 key, intra, error_res, reset_ctx;   /* frame_type == KEY, key or intra_only, error_resilient, reset_frame_context */
    u8 fci, refresh_ctx, parallel, tx_mode; /* frame_context_idx as parsed (before setup_past_independence zeroes it), refresh_frame_context, frame_parallel, tx_mode */
    u8 interp, allow_hp, last_was_key, probs_idx; /* interp_filter (4 = switchable), allow_high_precision_mv, previous decoded frame was a key frame, probability buffer index (fp 0x144) */
    u8 seg_update_map;                      /* segmentation enabled and update_map: seg_tree / seg_pred go into bytes 0..9 */
    u8 seg_tree[7], seg_pred[3];
    u8 pad;
    u16 ndelta;
    u16 pad2;
};

struct avd_v9_frame {
    u32 head_off, head_size;   /* head_size = 0x40c */
    u32 wu_off, wu_size;       /* n * 0x24 */
    u32 patch_off, npatch;     /* struct avd_patch[npatch]; buffer ids are enum avd_v9_buf_id */
    u32 bs_off, bs_size;
    u32 ctl_off, ctl_size;     /* struct avd_v9_ctl + deltas */
    u32 cur_slot;
    u32 nref;                  /* 0 (key / intra-only) or 3 (LAST, GOLDEN, ALTREF) */
    u8 ref_slot[4];
    u32 reserved[5];           /* 72 bytes: the records and the sections after them stay 8-byte aligned for any frame count */
};

#define AVD_V9_POKES 4u
struct avd_v9_in {
    u32 magic, version, flags, timeout_ms; /* flags: AVD_DEC_F_* | AVD_V9_F_*; timeout per frame, 0 = 2000 */
    u64 dva_base;
    u32 nframes, nslots;
    u32 w, h, tile_cols_log2, tile_rows_log2; /* the allocation plan (largest frame of the job) */
    u32 out_size;               /* bytes of AVD_V9_OUT returned per frame (must equal the plan's out_bytes) */
    u32 bs_max;                 /* the bitstream buffer holds bs_max + AVD_BS_PAD bytes */
    /* diagnostic fp edits, applied to the head after the patches and the PIO headers and before every check: word = (word & ~mask) | (val & mask) at off < 0x40c */
    u32 poke_n, poke_off[AVD_V9_POKES], poke_mask[AVD_V9_POKES], poke_val[AVD_V9_POKES];
    u32 reserved[4];
};

#endif
