// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avdkmd core: the bring-up steps of AVD.md T3.2 behind a small MMIO interface, so the same code runs in the KMDF driver and in the host test.
 * Safety rules (host-tested, test/avd_host_test.c):
 *  R1 no AVD register (B block, dart-avd0, DKEY nub) is touched unless the last live PS read showed AVD_SYS actual == 0xf;
 *  R2 every access is on an allow-list (two PMGR words, the AVD block, the DKEY nub); anything else is dropped and counted;
 *  R3 every failing step (not an order refusal) halts the M3 if it may run and writes the recorded original power words back;
 *  R4 out-of-order calls are refused before any hardware access. */
#ifndef AVD_CORE_H
#define AVD_CORE_H
#include "avd_types.h"
#include "avd_hw.h"
#include "avd_ioctl.h"
#include "avd_vp9.h"
#include "avd_av1.h"

enum avd_state {
    AVD_S_NEW = 0,       /* nothing known */
    AVD_S_SEEN_OFF = 1,  /* POWER_READ ran, AVD_SYS not on */
    AVD_S_POWERED = 2,   /* AVD_SYS actual == 0xf verified */
    AVD_S_IDENT = 3,     /* version ok */
    AVD_S_INIT = 4,      /* steps 3,5,7,8,10 done, M3 halted */
    AVD_S_FW = 5,        /* blob in code SRAM */
    AVD_S_M3_UP = 6,     /* M3 ready flag seen, initAvdWrap done */
    AVD_S_STARTED = 7    /* start command round trip passed (A2 gate) */
};

struct avd_ops {
    void *ctx;
    u32 (*rd32)(void *ctx, u64 pa);
    void (*wr32)(void *ctx, u64 pa, u32 v);
    void (*delay_us)(void *ctx, u32 us);
    /* DMA memory (A3). dma_alloc returns zeroed, physically contiguous memory whose PA is 16 KiB aligned, mapped write-combined (normal
     * non-cacheable, so no cache maintenance is needed, only dsb); NULL on failure. pa < 2^42. */
    void *(*dma_alloc)(void *ctx, u32 bytes, u64 *pa);
    void (*dma_free)(void *ctx, void *va, u32 bytes);
    void (*dsb)(void *ctx); /* data synchronization barrier: makes CPU stores to DMA memory visible before the next MMIO write */
    u64 (*now_us)(void *ctx); /* monotonic microseconds; NULL = the sum of the requested delays */
    /* agxkmd node 1 (AVD-WDDM.md B1): OPTIONAL (may be NULL = avdkmd's 1 ms polling). Sleep until the outbox interrupt (AIC 2418) was seen or `us` passed;
     * 1 = woken by the interrupt, 0 = timeout. Before sleeping the reply wait re-enables the RX source (B+0x10a8048 bit 3), which the ISR clears when it
     * claims the line (level line: masked at the source until the thread has read the outbox). The wait never trusts the wake: it re-reads the outbox. */
    u32 (*wait_irq)(void *ctx, u32 us);
    /* agxkmd node 1: OPTIONAL. Called right before the core writes the recorded power words back (every restore, also the R3 failure paths), so the
     * glue can stop its ISR from reading AVD registers of a block that is about to be power-gated. */
    void (*pre_power_off)(void *ctx);
};

struct avd_dev {
    struct avd_ops ops;
    enum avd_state state;
    u32 fab0, ps0;          /* original power words, valid when the flag is set */
    u8 have_fab0, have_ps0;
    u8 avd_ok;              /* R1: live PS read showed actual == 0xf */
    u8 m3_touched;          /* the MCPU control was written: halt it on cleanup */
    u32 violations;
    u32 ring_q;             /* next M3 command ring slot (the start command used slot 0) */
    u32 seq;                /* next decode sequence number (low 6 bits = M3 slot) */
    u64 slept_us;           /* sum of the delays requested (clock fallback) */
    struct avd_result *res; /* result of the call in progress */
    u32 irq_replies;        /* B1: frame-done replies found right after an interrupt wake (wait_irq returned 1) */
    u32 poll_replies;       /* B1: frame-done replies found by a read without a preceding wake (first read, or after a wait_irq timeout) */
    u32 irq_wakes, irq_timeouts;
};

void avd_dev_init(struct avd_dev *d, const struct avd_ops *ops);

/* guarded access (R1, R2); the test uses them directly */
u32 avd_rd(struct avd_dev *d, u64 pa);
void avd_wr(struct avd_dev *d, u64 pa, u32 v);

/* one function per IOCTL; each fills res (status, step, state, flags, msg, log) and returns res->status */
u32 avd_power_read(struct avd_dev *d, struct avd_result *res);
u32 avd_power_on(struct avd_dev *d, struct avd_result *res);
u32 avd_identity(struct avd_dev *d, struct avd_result *res);
u32 avd_init(struct avd_dev *d, struct avd_result *res);
u32 avd_fw_load(struct avd_dev *d, const u8 *blob, u32 size, struct avd_result *res);
u32 avd_mcpu_start(struct avd_dev *d, struct avd_result *res);
u32 avd_start_cmd(struct avd_dev *d, struct avd_result *res);
u32 avd_power_restore(struct avd_dev *d, struct avd_result *res);

/* A3: decode one frame (avd_dec.c). The caller has validated the input blob layout (avd_dec_split); nv12 has room for in->out_size bytes. */
struct avd_dec_job {
    const struct avd_dec_in *in;
    const struct avd_patch *patches;
    const u8 *fp;
    const u8 *bs;
};
int avd_dec_split(const void *blob, u32 blob_len, struct avd_dec_job *job); /* 0 = ok; layout check only */
u32 avd_decode(struct avd_dev *d, const struct avd_dec_job *job, struct avd_dec_out *out, u8 *nv12);

/* pure logic, host-tested (avd_dec.c) */
const char *avd_dec_validate(const struct avd_dec_in *in, const struct avd_patch *patches, const u8 *fp); /* NULL = ok, else a reason */
int avd_apply_patch(u8 *fp, u32 fp_size, const struct avd_patch *p, u64 dva); /* 0 = ok */
void avd_fix_pio(u8 *fp, u32 slot);
/* after the patches: every 42-bit DVA field the M3 reads (AVD.md A3 debug, Q2) must be 0 or inside one of the n buffers [dva[i], dva[i] + bytes[i]),
 * and the slice-data window of each work unit must lie inside buffer `bs` (bs_len bytes of real data). NULL = ok, else a reason. Pure. */
const char *avd_fp_dva_check(const u8 *fp, u32 fp_size, const u64 *dva, const u32 *bytes, u32 n, u32 bs, u32 bs_len);
/* B1 part 2 (agxkmd node 1): the fp names process GPU VAs (dart-avd0 mirror). NULL = ok (avd_dec.c). */
const char *avd_fp_va_check(const u8 *fp, u32 fp_size, u64 kva, u64 kbytes, u64 bs, u32 bs_len, int (*mapped)(void *ctx, u64 va, u64 bytes), void *ctx);
void avd_fp_set_fifos(u8 *fp, const u64 *fifo_dva, u32 fifo_bytes); /* the 15 kernel FIFO pointers / sizes */
/* one frame on a dart-avd0 tree the caller owns: bind = write TTBR (+ TCR 3 levels, streams on; tunables too when `tunables`), else just flush the TLB of
 * SIDs 0-2; then the command for the fp at fp_dva with sequence d->seq (the caller ran avd_fix_pio(fp, d->seq & 0x3f)), then the reply wait. A timeout /
 * full inbox halts the M3 and restores power (avd_fail, R3) like the self-test decodes. Returns AVD_ST_*; AVD_ST_REPLY = ack >= 2 (m->ack). */
struct avd_mframe {
    u32 ttbr, bind, tunables, timeout_ms;
    const u8 *fp;
    u64 fp_dva;
    /* out */
    u32 bound, seq, ring, cmd[24], reply[AVD_REPLY_WORDS], reply_valid, ack, poll_us, nmsg, dart_exc;
    struct avd_result res;
};
u32 avd_mirror_frame(struct avd_dev *d, struct avd_mframe *m);
void avd_mirror_unbind(struct avd_dev *d); /* streams off + flush (a destroyed process's tree is about to be freed); no-op when AVD is off */
void avd_build_decode_cmd(u32 w[24], const u8 *fp, u64 fp_dva, u32 seq, u32 client);
const char *avd_fp_validate(const u8 *fp, u32 fp_size, u32 bs_size); /* the fp fields validateAvcFields checks + the work units; NULL = ok */
const char *avd_patch_check(const struct avd_patch *patches, u32 n, u32 fp_size, const u32 *sizes, u32 nbuf, u32 head_size, u32 wu_size);
/* the same with the work-unit area at wu_base (AVC 0xd2a08, VP9 0x100c) */
const char *avd_patch_check_wu(const struct avd_patch *patches, u32 n, u32 fp_size, const u32 *sizes, u32 nbuf, u32 head_size, u32 wu_base, u32 wu_size);

/* A4a: a sequence of frames with references (avd_dec.c, AVD.md "A4a build") */
struct avd_seq_job {
    const struct avd_seq_in *in;
    const struct avd_seq_frame *fr;
    const void *blob;
    u32 len;
};
int avd_seq_split(const void *blob, u32 blob_len, struct avd_seq_job *job); /* 0 = ok; header + frame array bounds only */
const char *avd_seq_validate(const struct avd_seq_job *job);               /* pure: header, sizes, sections, patches, slots */
const char *avd_fp_ref_check(const u8 *fp, const u64 *dva, u32 nbuf, u32 cur_slot, const u8 *ref_slot, u32 nref, u32 nslots); /* pure, after the patches */
/* frames has room for nframes * (out_size + ref_dump) bytes */
u32 avd_decode_seq(struct avd_dev *d, const struct avd_seq_job *job, struct avd_seq_out *out, u8 *frames);

/* VP9: a sequence of frames (avd_dec.c; pure logic in avd_vp9.c). frames has room for nframes * (out_size [+ 0x2ffc with AVD_V9_F_DUMP_COUNTS]) bytes. */
u32 avd_decode_vp9(struct avd_dev *d, const struct avd_v9_job *job, struct avd_seq_out *out, u8 *frames);

/* AV1: a sequence of frames (avd_dec.c; pure logic in avd_av1.c). frames has room for nframes * (out_size [+ 0x23d0 with AVD_A1_F_DUMP_CDF]) bytes. */
u32 avd_decode_av1(struct avd_dev *d, const struct avd_a1_job *job, struct avd_seq_out *out, u8 *frames);

/* internal, shared by the modules */
void avd_begin(struct avd_dev *d, struct avd_result *res);
u32 avd_finish(struct avd_dev *d, u32 status);
u32 avd_fail(struct avd_dev *d, u32 status, u32 step, const char *msg); /* R3: cleanup + restore, then finish */
u32 avd_refuse(struct avd_dev *d, u32 status, const char *msg);          /* R4/no hardware access, no cleanup */
void avd_log(struct avd_dev *d, u32 kind, u64 pa, u32 val);
void avd_msg(struct avd_dev *d, const char *msg);
int avd_live_power_check(struct avd_dev *d); /* PMGR read; sets avd_ok; 1 when AVD_SYS actual == 0xf */
void avd_halt_m3(struct avd_dev *d);
int avd_power_restore_words(struct avd_dev *d); /* writes recorded words back; 1 if all polls reached the original actual level */
void avd_delay(struct avd_dev *d, u32 us);
u64 avd_now_us(struct avd_dev *d);
/* poll rd(pa) & mask == want, up to iters reads with step_us between; returns 1 on success, *last gets the last value */
int avd_poll(struct avd_dev *d, u64 pa, u32 mask, u32 want, u32 iters, u32 step_us, u32 *last);

/* tunables (generated) */
struct avd_tun {
    u32 off;
    u32 mask;
    u32 value;
    u8 verify;
};
extern const struct avd_tun avd_tunables[];
extern const u32 avd_tunables_count;
#endif
void avd_m3_halt_writes(struct avd_dev *d); /* B+0x10a8008 = 0xe, 0x10a8098 = 1, 0x10a8010 = 0, 0x10a8048 = 0 (T3.2 step 8 / 11) */
u32 avd_rd_quiet(struct avd_dev *d, u64 pa);
void avd_wr_quiet(struct avd_dev *d, u64 pa, u32 v);
