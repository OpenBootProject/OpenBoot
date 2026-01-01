// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxkmd node 1 (AVD-WDDM.md B1): the two user-visible formats, shared by the KMD (wddm/agx_wavd.c, avd/agx_avd.c), the self-test tool
 * (avd/tool/agxavd.c) and the host tests. Fixed-width, little-endian, no pointers.
 *
 * 1. Node-1 DMA buffer private data (DmaBufferUmdPrivateDataSize bytes of SubmitCommandVirtual on a node-1 context). Codec 0 is a NOP job (completes the
 *    fence). Codec 1 (H.264) is a decode job whose fp names GPU VAs of the submitting process: B1 part 2 mirrors the process GPU VA space into dart-avd0
 *    (DVA = GPU VA), so the M3 reads the process's own allocations at the addresses the UMD wrote ("B1 node-1 submit format", AVD.md). Codecs 2 / 3
 *    (VP9 / AV1) are refused (AGX_AVD_JOB_E_CODEC_LATER) until their fp checks exist on this path.
 * 2. The self-test escape (DxgkDdiEscape, admin only): one fixed-size in/out envelope. Big data never rides in the escape: the caller names a file with the
 *    input blob (the avdkmd IOCTL input, byte for byte) and a file the KMD writes the avdkmd IOCTL output to; the escape returns the summary and one md5 per
 *    frame (of the raw out_size bytes of the frame; the tool crops and compares itself, as avdctl did). */
#ifndef AGX_AVD_ABI_H
#define AGX_AVD_ABI_H

#include <stdint.h>

/* ---- 1. job ---- */
#define AGX_AVD_JOB_MAGIC 0x314a5641u /* 'AVJ1' (avdkmd's 'AVDJ' is the A3 IOCTL input) */
#define AGX_AVD_JOB_VERSION 1u
#define AGX_AVD_JOB_PRIV_MAX 0x10000u  /* DmaBufferPrivateDataSize of a node-1 context (design 1.4: 64 KiB; dxgkrnl's limit is open question Q2) */
enum agx_avd_codec { AGX_AVD_CODEC_NOP = 0, AGX_AVD_CODEC_H264 = 1, AGX_AVD_CODEC_VP9 = 2, AGX_AVD_CODEC_AV1 = 3, AGX_AVD_CODEC_HEVC = 4 /* AVDDDI: the UMD builds it (agxumd_vdec11.c); the KMD refuses it (E_CODEC) until the HEVC job path is ported, section 1c */ };
struct agx_avd_job {
    uint32_t magic, version, size, codec;
    uint32_t flags;      /* bit 0 first job of a session, bit 1 decode statistics wanted (B2) */
    uint32_t reserved[3];
};
enum agx_avd_job_why {
    AGX_AVD_JOB_OK = 0,
    AGX_AVD_JOB_E_SHORT = 1,     /* fewer bytes than the header */
    AGX_AVD_JOB_E_MAGIC = 2,
    AGX_AVD_JOB_E_VERSION = 3,
    AGX_AVD_JOB_E_SIZE = 4,      /* header size != private data size, or above AGX_AVD_JOB_PRIV_MAX */
    AGX_AVD_JOB_E_CODEC = 5,
    AGX_AVD_JOB_E_NO_MIRROR = 6, /* the process has no dart-avd0 mirror (no node-1 user context of this process, or a system context) */
    /* B1 part 2: decode-job refusals. A refused job completes its fence (status record: AGX_AVD_ST_REFUSED + this reason); nothing reaches the M3 */
    AGX_AVD_JOB_E_CODEC_LATER = 7, /* VP9 / AV1 on node 1: not yet (the self-test escape runs them) */
    AGX_AVD_JOB_E_LAYOUT = 8,      /* section counts / sizes do not add up to the private data size, head_bytes != 0x918, too many ranges */
    AGX_AVD_JOB_E_FP = 9,          /* the assembled fp fails the validateAvcFields set (avd_fp_validate) or a section rule (counts vs fp 0x1a / 0x1c) */
    AGX_AVD_JOB_E_DRM = 10,        /* fp byte 0x450 != 0 (protected streams are not supported) */
    AGX_AVD_JOB_E_VA = 11,         /* an fp DVA field is not mapped in the process, points into the kernel range, or a slice window leaves the bitstream */
    AGX_AVD_JOB_E_BITSTREAM = 12,  /* [bs_va, bs_va + bs_bytes) is not mapped in the process (or bs_bytes is 0 / too large) */
    AGX_AVD_JOB_E_STATUS_VA = 13,  /* status_va is not 8-byte aligned, crosses a 4 KiB page, or is not mapped */
    AGX_AVD_JOB_E_RANGE = 14,      /* a cache range is not mapped, has bad flags, or the ranges exceed AGX_AVD_RANGE_BYTES_MAX in total */
    AGX_AVD_JOB_E_POWER = 15,      /* AVD could not be powered on (cold sequence failed or latched FAILED) */
    AGX_AVD_JOB_E_PROCESS = 16,    /* the submitting process is being destroyed */
};

/* ---- 1b. B1 part 2: the H.264 decode job (codec 1). AVD.md "B1 node-1 submit format" is the normative text; this is the same, field by field.
 * Private data = struct agx_avd_job (32 bytes) + struct agx_avd_h264 (64 bytes) + n_ranges x struct agx_avd_range + fp head (head_bytes = 0x918 bytes =
 * fp [0, 0x918)) + n_slices x 0x3bc (fp [0x918, 0x918 + n_slices * 0x3bc)) + n_wu x 0x2c (fp [0xd2a08, 0xd2a08 + n_wu * 0x2c)). job.size = the exact total.
 * Every address is a GPU VA of the submitting process (the VA the UMD mapped with MapGpuVirtualAddress), written into the fp exactly as the plugin writes a
 * DVA (low word bits [shift..31] in place, high word bits 0-9 = VA bits [32..41]). The KMD:
 *   - zeroes its kernel fp buffer, copies the three sections, then OWNS these fields (whatever the UMD sent there is overwritten): fp[4] = 1 (codec),
 *     the 15 VP instruction FIFO pointers fp 0x5c + 4i / highs 0x268 + 4i and sizes fp 0x98 + 4i (kernel FIFOs, 1 MiB each, in the kernel range), every
 *     PIO header (avd_fix_pio: fp 0x0, 0x454, 0x638, 0x81c, 0x900, word 0 of each slice record and each work unit);
 *   - checks: fp u16 0x1a == n_slices (1..900), u16 0x1c == n_wu (1..3000), u16 0x1e == 0, u32 0x24 == 0, u32 0x20 == 0xd2a08 (the UMD writes these), byte
 *     0x450 == 0 (no DRM), the validateAvcFields set (avd_fp_validate, with bs_bytes as the bitstream size); every non-zero DVA field of the fp (0xd4, the
 *     pps tiles 0xd8.., work 0xe8.., 0x100, 0x104, the current picture 0x108..0x114, the 64 reference planes 0x158.., the output 0x258 / 0x25c, each slice
 *     record's work buffer +0x398) lies OUTSIDE the kernel range and its first byte is mapped in the process; each slice record's data window
 *     (+0x39c / +0x3a4, +0x3a8 bytes) lies inside [bs_va, bs_va + bs_bytes); each work unit's slice data (+0x16 / +0x18, +0x1c) equals its slice record's;
 *     [bs_va, bs_va + bs_bytes) is mapped;
 *   - cache maintenance: clean + invalidate of the whole bitstream range before the kick (always), plus each range with AGX_AVD_RANGE_BEFORE; invalidate of
 *     each AGX_AVD_RANGE_AFTER range after the frame-done (a CPU readback of a decode output). Device-only (GPU-read) outputs need no range;
 *   - after the frame: writes struct agx_avd_status at status_va (when non-zero), through the process's mapping as it is THEN (re-resolved).
 * DPB / reference stores, co-located MV stores, header stores, work buffers, output: ordinary allocations of the process (the UMD's decoder heap). */
#define AGX_AVD_H264_HEAD 0x918u
#define AGX_AVD_H264_SLICE 0x3bcu
#define AGX_AVD_H264_WU 0x2cu
#define AGX_AVD_H264_WU_BASE 0xd2a08u
#define AGX_AVD_H264_SLICES_MAX 900u
#define AGX_AVD_H264_WU_MAX 3000u
#define AGX_AVD_RANGES_MAX 16u
#define AGX_AVD_RANGE_BYTES_MAX (256u << 20) /* sum of the range sizes of one job */
#define AGX_AVD_BS_MAX (64u << 20)
#define AGX_AVD_RANGE_BEFORE 1u /* clean + invalidate before the kick (CPU-written input in cached memory) */
#define AGX_AVD_RANGE_AFTER 2u  /* invalidate after the frame-done (CPU readback of what AVD wrote) */
struct agx_avd_range {
    uint64_t va;
    uint32_t bytes;
    uint32_t flags; /* AGX_AVD_RANGE_BEFORE | AGX_AVD_RANGE_AFTER, at least one */
};
struct agx_avd_h264 {
    uint32_t head_bytes; /* == AGX_AVD_H264_HEAD */
    uint32_t n_slices;   /* == fp u16 0x1a */
    uint32_t n_wu;       /* == fp u16 0x1c */
    uint32_t n_ranges;   /* <= AGX_AVD_RANGES_MAX */
    uint64_t bs_va;      /* bitstream (slice data incl. start codes / NAL headers as h264_fp.py lays it out) */
    uint32_t bs_bytes;   /* 1 .. AGX_AVD_BS_MAX */
    uint32_t reserved0;  /* 0 */
    uint64_t status_va;  /* 0, or 8-byte aligned VA of a struct agx_avd_status (64 bytes, must not cross a 4 KiB page) */
    uint64_t cookie;     /* copied into the status record (the UMD's frame id) */
    uint32_t reserved[4];/* 0 */
};
#define AGX_AVD_JOB_HDR_BYTES 32u
#define AGX_AVD_H264_HDR_BYTES 64u
#define AGX_AVD_H264_BYTES(nr, ns, nw) (AGX_AVD_JOB_HDR_BYTES + AGX_AVD_H264_HDR_BYTES + (nr) * 16u + AGX_AVD_H264_HEAD + (ns) * AGX_AVD_H264_SLICE + (nw) * AGX_AVD_H264_WU)

/* ---- 1c. AVDDDI: the HEVC decode job (codec 4, HEVC Main 8-bit, RE-ANSWER-HEVC.md).  Same shape as 1b with the HEVC fp geometry (agxumd_avd_hevc.h, hevc_fp.py): private data =
 * agx_avd_job (32) + agx_avd_hevc (64) + n_ranges x agx_avd_range + fp head (head_bytes = 0xc3c + n_slices * 0x170 = fp [0, head_bytes)) + n_wu x 0x30 (fp [0x36abc, + n_wu * 0x30));
 * n_wu == n_slices (one work unit per slice segment, one VP lane).  The fp codec word fp[4] is 0 (the hardware's codec id of HEVC, NOT the job codec above).  The UMD resolves the GPU VAs of the
 * process (the 15 VP FIFO fields stay 0); the KMD (not yet ported: it answers AGX_AVD_JOB_E_CODEC) must own the FIFOs and every PIO header word (ConfigurePioHdrHevc: fp 0, 0x378, 0x75c,
 * each slice record, each work unit, 0xb40, 0xc24), check validateHevcFields (slices < 601, u16 fp 0x1c = n_wu <= 0x1000, fp 0x24 = 0x36abc), build the 24-word M3 command (REHEVC.md 7). */
#define AGX_AVD_HEVC_HEAD_BASE 0xc3cu
#define AGX_AVD_HEVC_SLICE 0x170u
#define AGX_AVD_HEVC_WU 0x30u
#define AGX_AVD_HEVC_WU_BASE 0x36abcu
#define AGX_AVD_HEVC_SLICES_MAX 64u
struct agx_avd_hevc {
    uint32_t head_bytes; /* == AGX_AVD_HEVC_HEAD_BASE + n_slices * AGX_AVD_HEVC_SLICE */
    uint32_t n_slices;   /* 1 .. AGX_AVD_HEVC_SLICES_MAX */
    uint32_t n_wu;       /* == n_slices */
    uint32_t n_ranges;   /* <= AGX_AVD_RANGES_MAX */
    uint64_t bs_va;
    uint32_t bs_bytes;   /* 1 .. AGX_AVD_BS_MAX */
    uint32_t reserved0;  /* 0 */
    uint64_t status_va;  /* as 1b */
    uint64_t cookie;
    uint32_t reserved[4];/* 0 */
};
#define AGX_AVD_HEVC_BYTES(nr, ns) (AGX_AVD_JOB_HDR_BYTES + 64u + (nr) * 16u + AGX_AVD_HEVC_HEAD_BASE + (ns) * AGX_AVD_HEVC_SLICE + (ns) * AGX_AVD_HEVC_WU)

/* the record the KMD writes at status_va after the job (also for a refused job when status_va itself is usable) */
#define AGX_AVD_STATUS_MAGIC 0x54535641u /* 'AVST' */
enum agx_avd_st {
    AGX_AVD_ST_OK = 0,        /* frame-done ack 0 */
    AGX_AVD_ST_OK_INFO = 1,   /* ack 1 (macOS treats it as success) */
    AGX_AVD_ST_FAILED = 2,    /* ack 2: bitstream error; the next job runs normally (D3D12_VIDEO_DECODE_STATUS_CONTINUE_WITH_ERROR) */
    AGX_AVD_ST_FATAL = 3,     /* ack 3 or 5: the engine is re-initialised before the next job */
    AGX_AVD_ST_DISCARDED = 4, /* ack 4 */
    AGX_AVD_ST_TIMEOUT = 5,   /* no frame-done within the timeout: M3 halted, AVD powered off (next job = cold sequence) */
    AGX_AVD_ST_REFUSED = 6,   /* why = enum agx_avd_job_why */
    AGX_AVD_ST_HWERR = 7,     /* the core refused or failed before the kick (DART bind, inbox full ...): why = the core's AVD_ST_* */
};
struct agx_avd_status {
    uint32_t magic;       /* AGX_AVD_STATUS_MAGIC */
    uint32_t fence;       /* node-1 SubmissionFenceId */
    uint32_t status;      /* enum agx_avd_st */
    uint32_t why;         /* enum agx_avd_job_why for REFUSED, the core status for HWERR, else 0 */
    uint32_t ack;         /* frame-done ack field ((reply0 >> 5) & 0xf), 0xffffffff when no reply */
    uint32_t err_status;  /* reply word 6 (errStatus) */
    uint32_t decode_us;   /* doorbell to frame-done */
    uint32_t seq;         /* the M3 sequence number used */
    uint64_t cookie;      /* agx_avd_h264.cookie */
    uint32_t reply[6];    /* reply words 0..5 */
};
/* ---- 2. self-test escape ---- */
#define AGX_AVD_ESC_MAGIC 0x45445641u /* 'AVDE' = w[0] of the escape buffer (AgxDdiEscape dispatches on w[0]) */
#define AGX_AVD_ESC_VERSION 1u
#define AGX_AVD_ESC_PATH 260u          /* UTF-16 units incl. the NUL; Win32 path, the KMD prefixes \??\ */
#define AGX_AVD_ESC_MAX_IN (256u << 20) /* 256 MiB input blob */
#define AGX_AVD_ESC_MD5_MAX 64u
enum agx_avd_esc_op {
    AGX_AVD_ESC_OP_STATUS = 1, /* no files: the summary only */
    AGX_AVD_ESC_OP_IOCTL = 2,  /* run one avdkmd IOCTL (ioctl = its code) on the node-1 worker; in_path = input blob (none for the step IOCTLs), out_path = output */
    AGX_AVD_ESC_OP_POWER_OFF = 3, /* idle power-off now (the B1 gate's "idle power-off in between" without waiting 2.5 s) */
    AGX_AVD_ESC_OP_POWER_ON = 4,  /* the cold sequence a node-1 job runs when AVD is off (power, identity, init, firmware, M3 start, start command) */
};
struct agx_avd_esc {
    /* in */
    uint32_t magic, version, op, ioctl;
    uint32_t in_bytes;               /* size of the input file (the KMD checks it against the file) */
    uint32_t reserved_in[3];
    uint16_t in_path[AGX_AVD_ESC_PATH];
    uint16_t out_path[AGX_AVD_ESC_PATH];
    /* out */
    int32_t nt_status;               /* of the escape's own work (file I/O, refusals); the IOCTL's own result is in the output file's avd_result */
    uint32_t avd_status;             /* avd_result.status of the IOCTL (AVD_ST_*), 0xffffffff when it did not run */
    uint32_t out_bytes;              /* bytes written to out_path */
    uint32_t node_on;                /* node 1 is reported to dxgkrnl */
    uint32_t pw_state, pw_on_n, pw_off_n, pw_fail_n;
    uint32_t core_state;             /* enum avd_state */
    uint32_t jobs_done, jobs_nop, jobs_refused, preempts, resets;
    uint32_t isr_calls, isr_claimed_outbox, isr_claimed_dart, isr_unclaimed;
    uint32_t irq_replies, poll_replies, irq_wakes, irq_timeouts; /* the core's counters (avd_dev) since the driver started */
    uint32_t dart_err, dart_err_addr_lo, dart_err_addr_hi;      /* the last DART error the ISR cleared (t8110 ERROR 0x100, 0x170/0x174) */
    uint32_t crs_vector[3], crs_vectors_match, crs_split;
    uint32_t q_submitted, q_completed;
    uint32_t nframes;                /* md5 entries below */
    uint32_t bytes_per_frame;
    uint8_t md5[AGX_AVD_ESC_MD5_MAX][16];
    char msg[96];
};

#endif
