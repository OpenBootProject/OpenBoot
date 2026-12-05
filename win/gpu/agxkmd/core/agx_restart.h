/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* `agxfw stop` / `agxfw restart` (Task E): the stop PLAN as data. Pure: no hardware access, no
 * allocation, no globals. agx_fwboot.c builds one input struct from the live state, asks this module for the ordered step list, and runs the steps
 * itself; the plan decides BEFORE anything is touched whether the stop can complete, so a missing build flag never leaves the GPU half stopped.
 *
 * Row ids ("A21", "C9", "E6", ...) are the rows of the task notes, question ids ("Q1", ...) the questions of the task notes. Status:
 *   KNOWN     the operation exists in our tree and is hardware-proven (or trivially ours);
 *   OURS      only our own state is touched (pool, struct, tables), no new hardware knowledge;
 *   CANDIDATE the correctness on hardware is UNKNOWN (an inventory row with a Q): off unless the matching build flag turns the documented
 *             candidate on (AGX_STOP_ASC_HALT, _RTKIT_PWR, _DEVCTL, _POWER, _PARKED, _CTX0_CLEAR; AGX_FW_SNAPSHOT at boot).
 * The two orders are INVENTORY section E ("orderly" and "forced"); the list is the same, the forced order marks the message steps SKIPPED. */
#ifndef AGX_RESTART_H
#define AGX_RESTART_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum agx_rs_id {
    AGX_RS_JOBS,       /* E1: no job in flight, no recovery pending, no latched fault */
    AGX_RS_PARKED,     /* E2 / B6: the GPU must not be idle-parked (Q15) */
    AGX_RS_DEVCTL,     /* E3 / A23: the firmware's own power-down request (Q4): not implemented, the message is incomplete */
    AGX_RS_DISARM,     /* E4 / A25 / D7: host RX disarmed, both roles */
    AGX_RS_RTKIT1,     /* E5 / A22a / D2: AP_PWR_STATE QUIESCED then IOP_PWR_STATE, role 1 (Q3) */
    AGX_RS_RTKIT0,     /* the same for role 0 */
    AGX_RS_HALT1,      /* E6 / A24: gfx1-asc halted (Q1, Q12) */
    AGX_RS_HALT0,      /* E6 / A21: gfx-asc halted (Q1, Q11) */
    AGX_RS_LIVE_CLEAR, /* E9 / C3: fw_live cleared, only after both ASCs are verified halted */
    AGX_RS_UCTX,       /* B3 / D8: user context records 1..3 removed + CPU TLBI by ASID */
    AGX_RS_CTX0,       /* A10 / C6 / Q7: the ctx-0 record kept (candidate A) or removed + TLBI (candidate B) */
    AGX_RS_RENDER,     /* B4, B5: render / replay buffers (agx_rnd_free) */
    AGX_RS_RTBUF,      /* A22b: RTKit endpoint buffers released (before the shared-L2 unlink: C7) */
    AGX_RS_BRINGUP,    /* A11..A17: bring-up teardown (KSM, register window, firmware buffers, shared-L2 unlink-all, mm) */
    AGX_RS_POWER,      /* E7 / A7 / D5: GPU power domains off (Q5, Q13, Q14), "full" only, last hardware step (C16) */
    AGX_RS_SNAPSHOT,   /* C10 / Q2: report whether the firmware image snapshot exists (restored by the next boot) */
    AGX_RS_POOL,       /* C5 / Q10: pool cache clean and reset */
    AGX_RS_GFXRESET,   /* Q27 / POWER-PARENTS.md 5(c): the PMGR reset pulse on the GFX PS word (AGX_STOP_GFX_RESET=1|2), soft stop only, after the teardown and leak steps; hidden (not counted, not numbered) when the flag is 0 */
    AGX_RS_RESET,      /* A3, C1, C13, C14, C17: struct reset, static cursors, `attempted` cleared */
    AGX_RS_COUNT
};

enum agx_rs_status { AGX_RS_KNOWN, AGX_RS_OURS, AGX_RS_CANDIDATE };

struct agx_rs_in {
    bool forced;       /* `agxfw stop <mode> 1`: no jobs wait, no messages */
    bool full;         /* mode 1: also power the GPU domains off; mode 0 (soft) keeps them on */
    bool parked;       /* GPU idle-parked by the firmware (PB+0x38 == 0, DRAM words) */
    uint32_t e730;     /* e730 recovery handshake state word (0 run, 1 firmware stopped itself, 2/3 mid-recovery) */
    bool role1;        /* role 1 booted on gfx1-asc and its ASC started */
    bool asc0;         /* gfx-asc started by the ladder (dev.asc_started) */
    bool fw_live;      /* the UAT is grow-only: the ASC RUN was reached */
    bool jobs;         /* a DataMaster / devctl ring still holds an entry the firmware has not consumed */
    bool sapt_fatal;   /* the SAPT access-violation latch (C15, Q8) */
    bool crash;        /* a crashlog with a CLHE record was offered (D6) */
    bool fault_latched;/* the monitor's MMIO fault latch (C16): every register access is dropped */
    bool snap_taken;   /* AGX_FW_SNAPSHOT copy of the firmware images exists */
    bool gfx_on;       /* ps_gfx actual == 0xf at the start of the stop (read only when cand_gfx_reset: the plan of a default build reads nothing) */
    /* the build-flag candidates, all default off */
    bool cand_asc_halt, cand_rtkit_pwr, cand_devctl, cand_power, cand_parked, cand_ctx0_clear, cand_snapshot, cand_gfx_reset;
};

struct agx_rs_step {
    enum agx_rs_id id;
    const char *name;
    const char *row;       /* inventory row; replaced by the refusing row when a precondition refuses the step */
    const char *q;         /* question id, "-" when none */
    enum agx_rs_status status;
    bool mandatory;        /* a restart cannot complete without it */
    bool enabled;          /* will run */
    bool skip;             /* not applicable in this situation (SKIPPED), not a refusal */
    const char *why;       /* the skip or refusal text */
    bool hidden;           /* not part of this plan's list at all (no number, not counted) */
};

struct agx_rs_plan {
    struct agx_rs_step step[AGX_RS_COUNT];
    unsigned n;             /* the number of visible steps (AGX_RS_COUNT less the hidden ones) */
    unsigned num[AGX_RS_COUNT]; /* the 1-based number a visible step prints, 0 for a hidden one */
    bool forced, full;
    bool refused;           /* a mandatory step is disabled or a precondition fails: nothing may be touched */
    int refuse_step;        /* index of the first such step, -1 when not refused */
    uint32_t refused_mask;  /* bit per step index */
    unsigned n_enabled;     /* steps that will run (enabled and not skipped) */
};

void agx_rs_plan_build(struct agx_rs_plan *p, const struct agx_rs_in *in);
const char *agx_rs_status_name(enum agx_rs_status s);

/* The leak check, ONE record and ONE line for every user of a "give everything back" step: `agxfw stop` (task E: prefix "agxfw stop: ") and the destroy rounds of
 * `agxfw render 20 3` (task F, AGX_MULTI: prefix "agxfw multi destroy: "). What must be zero or constant from cycle to cycle. The baselines default to 0, which gives the stop's
 * rule exactly (nothing may remain); a multi round sets them to what the pool / shared-L2 / extents held before the round (and pool_mark to the bump pointer before the first
 * create, keep_mem to skip the pool word when the memory is kept on request). */
struct agx_stop_leak {
    bool valid;
    unsigned cycle;                   /* stop number / round number */
    uint64_t pool_high;               /* pool high-water of the boot that was stopped */
    uint64_t pool_used_before_reset;  /* bump pointer when the teardown ended (not zero: the pool only frees its newest block) */
    uint64_t pool_used_after_reset;   /* must be 0 (stop) / pool_mark (rounds) */
    unsigned leaked_frees;            /* frees of a non-newest block during that boot (informational) */
    unsigned shl2_ours;               /* shared-L2 entries still holding a descriptor that points into our pool: must be shl2_before */
    unsigned ttbat_user_valid;        /* user context records with a valid bit still set: must be 0 */
    unsigned ttbat_user_nonzero;      /* ... any bit set (a removed record keeps its address bits, SPTM remove): informational */
    unsigned mm_extents;              /* agx_mm extents left: must be mm_extents_before */
    /* baselines (rounds of task F; all 0 for a stop) */
    uint64_t pool_mark;               /* what pool_used_after_reset must equal for "clean" */
    unsigned shl2_before, mm_extents_before;
    bool keep_mem;                    /* the memory was kept on request: the pool word is not judged and the line says so */
};
typedef int (*agx_leak_vfmt_fn)(char *buf, size_t size, const char *fmt, va_list ap);
bool agx_leak_clean(const struct agx_stop_leak *l);
/* "<prefix>leak check: cycle N: pool high-water ..: clean|LEAK[ (memory kept on request ...)]"; vfmt = the monitor's vsnprintf (the pure module has none); empty without one */
int agx_leak_line(char *out, size_t cap, agx_leak_vfmt_fn vfmt, const char *prefix, const struct agx_stop_leak *l);
/* two rounds are "constant" when pool high-water, both pool words, shared-L2, valid records and extents are equal (cycle and leaked_frees are not compared) */
bool agx_leak_same(const struct agx_stop_leak *a, const struct agx_stop_leak *b);

#endif
