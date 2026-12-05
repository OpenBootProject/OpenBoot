/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* S10 of the driver-night refactor: the job-side power policy of the EL2 monitor, moved into the core so that a kernel driver calls the same code:
 *  - the DVFS guard (monitor: dvfs_guard): refuse a kick that hardware showed to freeze or time out (agx_dvfs.h agx_dvfs_kick_check5 and its facts);
 *  - the later-wake demand reset after a busy job (monitor: wake_reset_after, wr_state, wr_wait_parked; agx_dvfs.h struct agx_wake_reset);
 *  - the two accessors of the power and config blocks and the GFX1 crash read the guard needs (monitor: dvfs_pb, dvfs_cfg, gfx1_crash).
 * Nothing here prints: the functions return verdicts and the numbers behind them, the monitor prints its lines from them (openboot/src/agx_fwboot.c). Freestanding,
 * no OS include. */
#ifndef AGX_GPU_JOB_H
#define AGX_GPU_JOB_H

#include "agx_gpu.h"
#include "agx_crash.h"

#define AGX_WAKE_RESET_KERN 279u          /* the short job of mode 1 (wake-cost-report.md wc-4 / wc-5 ran it as a real job; as the hook after a busy job it did not reset the word, fp-wr1) */
#define AGX_WAKE_RESET_KERN_FALLBACK 240u /* the health-check kernel, built into every image whatever AGX_KTAB_WIN */

/* agx_dvfs.h words of GFX1's power block (0x12728 bytes) and of the config block (0x1000 bytes), from the host's copy (cleaned and invalidated first: GFX1 writes the power block). Undefined when the
 * resource T1 / CFG is not allocated: the caller checks g->fw.res[AGX_FWRES_T1].va / [AGX_FWRES_CFG].va first, as agx_gpu_dvfs_guard and the wake reset do. */
uint8_t *agx_gpu_dvfs_pb(struct agx_gpu *g);
uint8_t *agx_gpu_dvfs_cfg(struct agx_gpu *g);

/* Has GFX1 crashed? Its crashlog buffer holds 'CLHE' only after a crash (the boot offer leaves the 0xef fill). Reads only, DRAM only (the buffer is mapped with the
 * OS layer's map_phys for the read): 1 crashed (*o decoded), 0 not, -1 'CLHE' without a usable register section, -2 not knowable (role 1 not booted, no offer,
 * not mappable, no map_phys hook). */
int agx_gpu_gfx1_crash(struct agx_gpu *g, struct agx_dvfs_crash *o);

/* ---- the DVFS guard ---- */
enum agx_guard_note {
    AGX_GUARD_UNJUDGED,   /* no power / config block: nothing to judge, the kick may go (v = AGX_DVFS_OK) */
    AGX_GUARD_CRASHED,    /* refused: GFX1 crashed (v = AGX_DVFS_GFX1_CRASHED, crash_pc); the force word does not override this */
    AGX_GUARD_REFUSED,    /* refused by agx_dvfs_kick_check5 (v = its verdict) */
    AGX_GUARD_SAFE_PARKED,/* v OK, GPU parked OFF by the firmware, AFR limiter off */
    AGX_GUARD_SAFE_QUANTUM,/* v OK, quantum set, AFR limiter off, tick moving */
    AGX_GUARD_FORCED,     /* v OK although the class is not safe: the force word was used */
    AGX_GUARD_OK          /* v OK, nothing special to say (quantum 0, no idle-off) */
};

struct agx_gpu_verdict {
    int v;                 /* AGX_DVFS_OK, or the refusing class (AGX_DVFS_NO_CAP ... AGX_DVFS_GFX1_CRASHED, agx_dvfs.h) */
    const char *reason;    /* agx_dvfs_check3_name(v): "SAFE", "UNSAFE: quantum set and a cap word < 100", ... (static string) */
    enum agx_guard_note note;
    _Bool parked;          /* idle power-off: the tick is not judged */
    _Bool ticked;          /* the tick clock was read twice (quantum set and not parked): tick, t0, t1 are valid */
    int tick;              /* agx_dvfs_tick_moved: 1 moved, 0 stopped, -1 not measured */
    uint64_t q, t0, t1;    /* PB quantum and the two reads of PB+0x12188 */
    uint32_t cur, sub;     /* PB+0x38, PB+0x10 */
    uint32_t lim1, pwrmgt; /* config +0x7f4, config +0x30 */
    uint32_t mode, target, min_cap; /* PB+0xc, PB+0x50, the lowest cap word (agx_dvfs_min_cap): valid when the check ran (note != UNJUDGED / CRASHED) */
    uint64_t crash_pc;     /* CRASHED: GFX1's pc */
};

/* Judge a job kick. `force` = the caller's force word (AGX_DVFS_FORCE_WORD arms one job; the caller clears its copy after the call, as the monitor does). Reads the power
 * block twice 2 ms apart when the quantum is set and the GPU is not parked (agx_udelay); a driver calls this at passive level. Returns the verdict v; *out is always filled.
 * A kick may go exactly when the result is AGX_DVFS_OK. */
/* CompletionMode 1: a clock word that moved since the last passed check, itself younger than this, replaces the 20 us spin (agx_gpu_dvfs_guard) */
#define AGX_GUARD_REUSE_MS 20u
int agx_gpu_dvfs_guard(struct agx_gpu *g, uint32_t force, struct agx_gpu_verdict *out);
/* INTEGRATION.md 152: the submit paths judge a kick again when the verdict is a refusal (run 151: 35 kicks of DWM's respawned instance were refused once with "tick clock did not move" and the
 * job was lost; a refusal caused by the firmware's park / wake transition is gone a few ms later).  Up to AGX_GUARD_RETRIES judgements, AGX_GUARD_RETRY_US apart; a crashed GFX1 is final.
 * *tries = judgements made (1 = no retry).  A kick may go exactly when the result is AGX_DVFS_OK; *out is the LAST verdict and *first the first refusal (valid when *tries > 1). */
#define AGX_GUARD_RETRIES 20u
#define AGX_GUARD_RETRY_US 5000u
int agx_gpu_dvfs_guard_retry(struct agx_gpu *g, uint32_t force, struct agx_gpu_verdict *out, struct agx_gpu_verdict *first, unsigned *tries);
/* one log line with every input of a verdict: q cur sub pwrmgt lim1 parked tick t0 t1 mode target mincap (what names the caller) */
void agx_gpu_guard_log(struct agx_gpu *g, const char *what, const struct agx_gpu_verdict *v);
/* the whole decision for a driver that has no use for the numbers: 1 when the kick may go */
_Bool agx_gpu_kick_allowed(struct agx_gpu *g);

/* ---- the later-wake demand reset after a busy job ---- */
enum agx_wr_outcome {
    AGX_WR_SKIP,         /* mode off, no idle-off, or no power / config block: nothing happened, nothing to print */
    AGX_WR_NOT_PARKED,   /* not parked after res->waited ms (demand / base valid): nothing done */
    AGX_WR_NOTHING,      /* nothing to do (demand at the base, or already done for this busy job) */
    AGX_WR_WORD,         /* mode 2: PB+0xbd4 written (res->readback is the word read back) */
    AGX_WR_NO_KERN,      /* mode 1: no short kernel is built */
    AGX_WR_JOB_NOT_SENT, /* mode 1: the send was refused (res->st) */
    AGX_WR_JOB_NOT_DONE, /* mode 1: the short job did not complete in res->t ms */
    AGX_WR_JOB_DONE      /* mode 1: it completed; res->parked_again / waited2 / demand_now say whether the GPU parked again */
};

struct agx_gpu_wr_res {
    enum agx_wr_outcome outcome;
    uint32_t waited, demand, base; /* ms waited for the park, PB+0xbd4, PB+0xb94 */
    uint32_t kidx;                 /* kernel of the short job */
    agx_status st;                 /* the send status */
    uint32_t t;                    /* ms the job's wait took */
    _Bool done;                    /* the job's stamp arrived */
    uint32_t readback;             /* WORD: PB+0xbd4 after the write */
    _Bool parked_again;            /* JOB_DONE: the GPU parked after the job */
    uint32_t waited2, demand_now;
};

struct agx_gpu_wr_hooks {
    const struct agx_gpu_hooks *wait; /* wait_begin / step / drained of every 1-ms wait step and of the job wait; may be NULL */
    /* mode 1, after the job wait and its drain, before the wait for the second park (res->outcome / t / done / kidx / waited / demand / base are set): the monitor prints the
     * "mode 1 (job)" line here so that the power samples of the next wait follow it */
    void (*job_waited)(void *ctx, const struct agx_gpu_wr_res *res);
    void *ctx;
};

/* Call when a chain of busy jobs is complete (after agx_wake_reset_busy). The policy is agx_wake_reset_decide on g->wr: wait up to AGX_WAKE_RESET_PARK_MS for the
 * firmware to park the GPU, then write PB+0xbd4 = base (WORD) or send the short kernel AGX_WAKE_RESET_KERN (JOB). A job-mode failure leaves g->wr.done set, as the monitor did. */
void agx_gpu_wake_reset_after(struct agx_gpu *g, const struct agx_gpu_wr_hooks *h, struct agx_gpu_wr_res *res);

#endif
