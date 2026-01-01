// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxkmd node 1 = the AVD video decoder (AVD-WDDM.md B1): the pure, host-tested half of the WDDM integration. No OS include; the WDDM glue
 * (wddm/agx_wavd.c) owns threads, locks, mappings and the dxgkrnl callbacks and calls these functions for every decision it can make without hardware:
 *   - the platform record: GPU0 _DSM function 4 (B0, 120-byte payload, uefi AvdFwCore.h) and the AVD resources of GPU0's _CRS (B0: the three AVD lines are
 *     the LAST three interrupt descriptors, the windows come after them, split around dart-avd0 with OPENBOOT_AVD_F_SPLIT_WINDOW);
 *   - the firmware gate (size, vector table, sha256 allowlist; the KMD copies the blob once and never trusts the region again, D7);
 *   - the power state machine of node 1 (power on at the first job, off after AGX_AVD_IDLE_MS without work, failure latch);
 *   - the node-1 queue with its own fence order (dxgkrnl's SubmissionFenceId is per node), preemption (drop the queued jobs, the running one finishes),
 *     engine reset (abort all, LastAbortedFenceId) - a decode hang never touches node 0;
 *   - the job ABI of node-1 DMA buffers (agx_avd_abi.h) and the self-test escape envelope;
 *   - sha256 (firmware) and md5 (per-frame self-test digests). */
#ifndef AGX_AVD_H
#define AGX_AVD_H

#include <stddef.h>
#include <stdint.h>
#include "agx_avd_abi.h"

#define AGX_AVD_NODE 1u           /* node ordinal of the video decode engine; node 0 stays the 3D node */
#define AGX_AVD_IDLE_MS 2500u     /* macOS powers AVD off 2.5 s after the last job (AVD.md T1.3) */

/* ---- platform ---- */
#define AGX_AVD_DSM_FN 4u             /* _DSM function 4 (B0; function 3 is the SMC telemetry pair) */
#define AGX_AVD_DSM_QUERY_BIT 0x10u   /* bit 4 of the function 0 mask */
#define AGX_AVD_PAYLOAD_BYTES 120u
#define AGX_AVD_DSM_OUT_BYTES (12u + 4u + AGX_AVD_PAYLOAD_BYTES)
#define AGX_AVD_F_SPLIT_WINDOW 1u     /* OPENBOOT_AVD_F_SPLIT_WINDOW */
/* the PAs the moved core addresses directly (avd/core/avd_hw.h AVD_B, AVD_DKEY; dart-avd0 = AVD_B + 0x1020000): the record must name exactly these */
#define AGX_AVD_BASE 0x2308000000ull
#define AGX_AVD_SIZE 0x1404000ull
#define AGX_AVD_DART_BASE 0x2309020000ull
#define AGX_AVD_DART_SIZE 0x20000ull
#define AGX_AVD_DKEY_BASE 0x2388090000ull
#define AGX_AVD_DKEY_SIZE 0x4000ull
#define AGX_AVD_PMGR_PAGE 0x2380600000ull /* AVD_SYS 0x23806001d8 and FAB1_SOC 0x23806001b0 (not in _CRS: the glue maps the page itself, as avdkmd did) */
#define AGX_AVD_FW_SIZE 61432u
#define AGX_AVD_FW_VERSION 0x990bfe27u

struct agx_avd_plat {
    uint64_t avd_base, avd_size, dart_base, dart_size, dkey_base, dkey_size, fw_base, fw_size;
    uint32_t fw_version;
    uint8_t fw_sha256[32];
    uint32_t intid[3]; /* outbox record, dart-avd0 fault, inbox room */
    uint32_t flags;
};

/* the 120-byte payload: little-endian fields as AvdFwCore.h; windows must equal the constants above (the core uses fixed PAs). NULL = ok, else why.
 * fw_size 0 is accepted here (the FD found no usable firmware): agx_avd_fw_check then refuses the node. */
const char *agx_avd_payload_parse(const uint8_t *p, size_t n, struct agx_avd_plat *o);
/* the ACPI_EVAL_OUTPUT_BUFFER of _DSM(4): 'BoeA', Length in [16 + 120, len], Count 1, one BUFFER of exactly 120 bytes, then agx_avd_payload_parse */
const char *agx_avd_dsm_reply(const uint8_t *out, size_t len, struct agx_avd_plat *o);

#define AGX_AVD_CRS_MEMORY 1u
#define AGX_AVD_CRS_INTERRUPT 2u
struct agx_avd_crs_item {
    uint32_t type;
    uint64_t start, len; /* memory */
    uint32_t vector;     /* interrupt (translated) */
};
struct agx_avd_crs {
    unsigned irq_index[3];  /* index among the interrupt descriptors (= the order the ISR sees them; line-based: all share one ISR) */
    uint32_t vector[3];
    unsigned nirq;          /* interrupt descriptors in the list */
    _Bool vectors_match;    /* the vectors equal the payload's INTIDs (a cross-check only: the role is by position) */
    _Bool split;            /* the AVD block came as two windows around dart-avd0 */
};
/* B0 order: [GPU window, GPU lines ...] then the 3 AVD lines, then the AVD windows. The AVD lines = the LAST three interrupt descriptors; there must be at
 * least 3 more before them (the GPU's 140/141/142). The memory descriptors must cover the AVD block (one window, or low + dart + high halves), dart-avd0
 * and the DKEY nub exactly. NULL = ok. */
const char *agx_avd_crs_pick(const struct agx_avd_crs_item *it, unsigned n, const struct agx_avd_plat *p, struct agx_avd_crs *o);

/* ---- the node-1 probe (B1 start path, pure) ----
 * The whole decision chain of agx_wavd_start before any register is touched: _DSM(4) (4-argument form, then 3), the _CRS check, the firmware fetch + gate. Each step
 * is announced through ops->step BEFORE it runs (the glue writes a crumb line and flushes the crumb ring, so a crash leaves a trace naming the step) and every failure
 * ends as {step, why, status} - never an exception, never a NULL dereference. The OS side (evaluator, mapping, pool) is behind the ops. */
struct agx_avd_probe_ops {
    void *ctx;
    void (*step)(void *ctx, const char *name);                                  /* optional */
    int32_t (*dsm)(void *ctx, unsigned nargs, uint8_t *out, uint32_t cap);       /* nargs 4 then 3; out zeroed, cap >= AGX_AVD_DSM_OUT_BYTES; < 0 = the call failed */
    const char *(*fw_fetch)(void *ctx, uint64_t pa, uint32_t size, void **buf);  /* map + copy size bytes into a new buffer (*buf); NULL = ok, else why */
    void (*fw_free)(void *ctx, void *buf);
};
struct agx_avd_probe {
    struct agx_avd_plat plat;
    struct agx_avd_crs crs;
    const char *step; /* NULL = the node may be reported; else the failed step: "dsm", "crs", "fw-map", "fw-check" */
    const char *why;
    int32_t status;   /* the last _DSM call status */
    void *fw;         /* the checked firmware copy (owned by the caller on success) */
};
_Bool agx_avd_probe(const struct agx_avd_probe_ops *ops, const struct agx_avd_crs_item *it, unsigned n, struct agx_avd_probe *r);

/* ---- firmware ---- */
void agx_avd_sha256(const uint8_t *d, size_t n, uint8_t out[32]);
void agx_avd_md5(const uint8_t *d, size_t n, uint8_t out[16]);
/* the blob the region holds: exact size, SP 0x10012000 / reset 0x275, sha256 == the payload's digest, digest on the allowlist (one entry: 5ed0398a...,
 * version 0x990bfe27) or equal to `extra` (the registry value AgxAvdFwAllow, 32 bytes, NULL = none). NULL = ok. */
const char *agx_avd_fw_check(const uint8_t *blob, size_t n, const struct agx_avd_plat *p, const uint8_t *extra);

/* ---- power state machine ---- */
enum agx_avd_pw { AGX_AVD_PW_OFF = 0, AGX_AVD_PW_ON = 1, AGX_AVD_PW_FAILED = 2 };
enum agx_avd_pm_act { AGX_AVD_ACT_NONE = 0, AGX_AVD_ACT_POWER_ON = 1, AGX_AVD_ACT_POWER_OFF = 2, AGX_AVD_ACT_REFUSE = 3 };
struct agx_avd_pm {
    enum agx_avd_pw st;
    uint64_t last_ms;    /* end of the last job (or the power-on) */
    uint32_t idle_ms;
    uint32_t on_n, off_n, fail_n;
    uint32_t fail_streak; /* consecutive failed power-ons; AGX_AVD_PM_MAX_FAILS of them latch FAILED: jobs are refused without touching hardware */
};
#define AGX_AVD_PM_MAX_FAILS 3u
void agx_avd_pm_init(struct agx_avd_pm *pm, uint32_t idle_ms);
enum agx_avd_pm_act agx_avd_pm_work(const struct agx_avd_pm *pm);                 /* a job is about to run */
void agx_avd_pm_powered(struct agx_avd_pm *pm, _Bool ok, uint64_t now_ms);          /* result of the power-on (cold sequence) */
void agx_avd_pm_done(struct agx_avd_pm *pm, uint64_t now_ms, _Bool hw_lost);       /* a job finished; hw_lost = the core restored power itself (hard failure) */
enum agx_avd_pm_act agx_avd_pm_tick(const struct agx_avd_pm *pm, uint64_t now_ms, _Bool queue_empty);
void agx_avd_pm_off(struct agx_avd_pm *pm);                                         /* powered off (idle, reset, stop) */
uint32_t agx_avd_pm_sleep_ms(const struct agx_avd_pm *pm, uint64_t now_ms, _Bool queue_empty); /* how long the worker may sleep: 0xffffffff = until work */

/* ---- node-1 queue ---- */
#define AGX_AVD_Q_MAX 64u
enum agx_avd_kind { AGX_AVD_K_NOP = 0, AGX_AVD_K_DECODE = 1, AGX_AVD_K_SELFTEST = 2 };
struct agx_avd_req {
    uint32_t fence;
    uint32_t kind;
    void *payload; /* owned by the glue (freed by it after completion / drop) */
    uint32_t len;
};
struct agx_avd_q {
    struct agx_avd_req r[AGX_AVD_Q_MAX];
    unsigned head, n;
    uint32_t submitted, completed; /* node-1 fence ids (0 = none yet) */
    uint32_t running;              /* fence of the job taken by the worker, valid while run_valid */
    _Bool run_valid;
};
void agx_avd_q_init(struct agx_avd_q *q);
/* 0 = queued; -1 = full; -2 = fence not above the last submitted one (dxgkrnl's order rule; the caller completes it at once, never queues out of order) */
int agx_avd_q_push(struct agx_avd_q *q, uint32_t fence, uint32_t kind, void *payload, uint32_t len);
_Bool agx_avd_q_take(struct agx_avd_q *q, struct agx_avd_req *out); /* oldest job -> running */
void agx_avd_q_done(struct agx_avd_q *q);                          /* the running job completed: completed = its fence */
/* PreemptCommand: every queued (not running) job is dropped into out[] (cap entries; the caller frees their payloads); submitted falls back to the last
 * fence that will complete (running, else completed), so dxgkrnl's resubmission of the dropped fences is in order again. Returns the number dropped.
 * *wait = 1 when a job is running: the DMA_PREEMPTED report waits for its completion. */
unsigned agx_avd_q_preempt(struct agx_avd_q *q, struct agx_avd_req *out, unsigned cap, _Bool *wait);
/* AVD.md "B2 fix 2": a preemption while the running job has not reached the hardware drops it too: submitted = completed, nothing running (the
 * caller keeps the payload, dxgkrnl resubmits the fence). 1 when a job was dropped. Call after agx_avd_q_preempt. */
_Bool agx_avd_q_drop_running(struct agx_avd_q *q);
/* ResetEngine / ResetFromTimeout: everything (queued and running) is aborted into out[]; returns LastAbortedFenceId (the last submitted fence, or the
 * last completed when nothing was pending) and sets completed = submitted. *nout = jobs moved. */
uint32_t agx_avd_q_reset(struct agx_avd_q *q, struct agx_avd_req *out, unsigned cap, unsigned *nout);

/* ---- node-1 DMA buffer private data (agx_avd_abi.h) ---- */
/* 0 bytes = NOP. Otherwise a struct agx_avd_job header: magic, version 1, size == len, codec 0 = NOP,
 * codec 1 = AGX_AVD_K_DECODE (the H.264 job of agx_avd_abi.h 1b; checked on the worker), codecs 2 / 3 = AGX_AVD_JOB_E_CODEC_LATER. Returns the kind or -(reason). */
int agx_avd_job_kind(const void *priv, uint32_t len, uint32_t *why);
const char *agx_avd_job_why_str(uint32_t why);

/* ---- self-test escape ---- */
/* the in half of the envelope: magic / version / op, ioctl one of the avdkmd codes the self-test maps, NUL-terminated paths of <= 259 chars when the op needs
 * them, in_bytes <= AGX_AVD_ESC_MAX_IN. NULL = ok. */
const char *agx_avd_esc_check(const struct agx_avd_esc *e, size_t size);
/* which output size the ioctl needs, from its input header (decode-seq / vp9 / av1: struct avd_seq_out + frames x (out_size + extra)); 0 = refuse */
uint64_t agx_avd_esc_out_bytes(uint32_t ioctl, const void *in, uint32_t in_len);

#endif
