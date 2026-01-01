/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Thermal guard: a pure state machine that turns one round of temperature samples into a
 * p-state cap per cluster (design D§5.3). Pure: types.h only, reads no clock (now_ms is an
 * argument), no global, no MMIO, no printf, no floating point.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with
 * EL2-backed registers), later a native Windows driver.
 *
 * Modes (maintainer decision 2026-11-15, "smooth, like macOS"): DISARMED (EL2 controls nothing, cap
 * GUARD_CAP_NONE) -> NORMAL after arm_samples consecutive good rounds below ctrl - hyst; NORMAL
 * -> CTRL (t_eff >= ctrl_mc, one round); any armed mode -> EMERG (t_eff >= emerg_mc, one round, a
 * valid temperature only); EMERG -> CTRL and CTRL -> NORMAL only after clear_samples consecutive
 * good rounds below the exit threshold. A missing, stale, future or implausible sample is a bad
 * round: t_eff = INT32_MAX and every cap and timer holds (a blind round must not manufacture an
 * emergency nor advance the critical clock; the fan controller has its own stale-data rule). Once
 * armed, never DISARMED again. After hard_latch EMERG entries NORMAL is unreachable until reboot.
 *
 * NORMAL holds every cluster at its ceiling. CTRL is a smooth proportional+integral controller,
 * CLPC-style: the per-cluster cap is walked toward base - (P + I), where base is the idx the
 * cluster held at controller entry (the applied idx, else the ceiling), P is 1 idx per
 * GUARD_KP_MC milli-C of error (t_eff - ctrl_mc) and I integrates the error at GUARD_KI_DIV
 * milli-C*ms per milli-idx (guard_i_advance bounds it; guard_step clamps it at the floor: no
 * windup). The walk is rate-limited (one idx per down_ms down, per up_ms up, one step clock for
 * the whole guard) and never goes below the cluster's floor_idx (idx 8 for the T6050) under
 * normal control. EMERG (t_eff >= emerg_mc) steps down one idx per emg_down_ms, is
 * allowed below the floor, and never jumps straight to idx 0; a valid t_eff >= crit_mc
 * continuously for crit_ms may take the clusters to min_idx at once (the one allowed jump).
 * Controller entry starts at the applied idx: no cap jump on a mode change.
 *
 * Blind evaluations (owner review 2026-11-15, amended by the cpu-perf review 2026-11-18): a bad round must not manufacture an emergency - no EMERG
 * entry, no exit-run / critical-clock / integrator advance, no latch; INT32_MAX is a sentinel, never a temperature. The caps hold for GUARD_BLIND_MS
 * of continuous blindness; after that the blind fallback walks every cluster's cap down one idx per down_ms to its floor_idx (the guaranteed state;
 * never below it, and never raising a cap that is already lower) and lifts it one idx per up_ms on good rounds. The dead-man (no LIVE round at all,
 * cpuperf_svc.h) and the G-TS fault/silent accounting stay the protection for a dead path. The integrator clock stamps every evaluation, good or
 * blind, so a good round after a blind gap never integrates the elapsed blind time.
 *
 * LTS cap: a good t_eff >= lts_mc (102 C) caps the clusters that have an lts_idx (the P cluster, idx 11) until t_eff < lts_mc - 2 C; it composes
 * with the controller cap by minimum and never goes below the cluster's floor_idx.
 *
 * Evaluation cadence (owner review 2026-11-15): the service (cpuperf_svc.h) calls guard_step on a
 * bounded <= 200 ms cadence (CPUPERF_EVAL_MS) with the last samples and their real timestamps;
 * the freshness rules (max_age_ms) age them out. The down/up/emergency rates below are real time
 * because of that cadence, independent of the 1 Hz sensor round arrival.
 *
 * The one immediate-to-idx-0 path left is the config-integrity fail-safe: a cfg that turns invalid
 * while the guard is armed drives every cluster to idx 0 at once and latches (temperature rules do
 * not apply to a cfg that cannot be trusted).
 *
 * Threshold provenance: the only evidenced
 * Apple trips on the T6050 are the PMP/SOCHOT alarms 110 C (alarm0) and 125 C (alarm1, the macOS
 * panic path); no autonomous hardware shutdown was found. Our emerg 110 C is AT the alarm0 value,
 * and crit 115 C is NOT demonstrably below any Apple trip: it is a software last resort, not a
 * hardware margin. The control target 106 C leaves the CLPC fast-die setpoint (100 C, design
 * F19) as the fan-first working point; the smooth controller only trims above it (the fan safety
 * jump is at 105 C, fanctl.h FAN_SAFE_MC). These are design defaults, not Apple facts. The sensor key is UNRESOLVED until hardware
 * gate H2 names it, so the T6050 sensor table is empty and the guard stays DISARMED (n == 0)
 * until then. */
#ifndef CPUPERF_GUARD_H
#define CPUPERF_GUARD_H

#include "types.h"

#define GUARD_MAX_SENSORS 8
#define GUARD_MAX_CLUSTERS 4
#define GUARD_CAP_NONE 0xff /* DISARMED: EL2 controls nothing */

/* Smooth-controller defaults (maintainer-approved 2026-11-15). ctrl_mc is both the engage line and the
 * PI target; emerg steps fast below the floor; crit is the one case that may go to idx 0. The
 * T6050 floors are idx 8 of the M table (3696 MHz) and of the P table (3648 MHz). */
#define GUARD_CTRL_C 106 /* the control target, whole C, for status text */
#define GUARD_EMERG_C 110 /* emergency entry, whole C */
#define GUARD_CRIT_C 115 /* the critical (may go idx 0), whole C */
#define GUARD_HYST_C 5 /* arming, CTRL -> NORMAL and EMERG -> CTRL exits */
#define GUARD_CTRL_DOWN_MS 500u   /* one idx down per this while the controller pulls down */
#define GUARD_CTRL_UP_MS 1000u    /* one idx up per this while the controller releases */
#define GUARD_EMERG_DOWN_MS 200u  /* emergency: one idx down per this, below the floor allowed */
#define GUARD_CRIT_MS 2000u       /* t_eff >= crit_mc continuously for this may go idx 0 */
#define GUARD_CTRL_FLOOR_IDX_M 8  /* clusters c0, c1 */
#define GUARD_CTRL_FLOOR_IDX_P 8  /* cluster c2 */
/* After an EMERG (HW 2026-11-16, all-core stress: one 110 C touch took the caps 14/14/18 -> 0/0/4, then CTRL climbed +1 per s: ~10 s near
 * zero). Below the floor an EMERG step needs a NEW sensor round still at/above emerg_mc (the 1 Hz round was re-read on the 200 ms cadence,
 * so one hot reading made five steps); above the floor it stays one idx per emg_down_ms. Back in CTRL, while t_eff is at least
 * GUARD_RECOVER_MARGIN_MC below the target, a cap under its pre-EMERG value minus one climbs one idx per GUARD_RECOVER_UP_MS (bumpless:
 * the integrator is set so the PI wants the new cap); at/above that line the ordinary PI rates apply. 110 / 115 C are unchanged. */
#define GUARD_RECOVER_UP_MS 250u
#define GUARD_RECOVER_MARGIN_MC 2000

/* The PI gains: the proportional loss is err_mc * 1000 / GUARD_KP_MC milli-idx (1 idx per 4 C of
 * error); the integrator gains err_mc * dt_ms / GUARD_KI_DIV milli-idx (1 idx per 5 s at 4 C).
 * Design values, host-test-covered; no Apple provenance. */
#define GUARD_KP_MC 4000
#define GUARD_KI_DIV 20000
#define GUARD_I_DT_MAX_MS 10000u /* the integrator step is capped (a blind gap cannot burst) */

/* Blind fallback (cpu-perf review 2026-11-18, safety item 1): an armed guard that has seen no good evaluation for GUARD_BLIND_MS walks
 * every cluster's cap down one idx per down_ms to its floor_idx (never below it, never an EMERG, never a latch) and lifts it one idx per up_ms
 * once good rounds return. It replaces "hold the last caps for ever" (owner review 2026-11-15), which left a dead sensor path unguarded. */
#define GUARD_BLIND_MS 1000u
/* LTS voltage cap (ioreg lts-clpc-voltage = {978 mV, 102.0 C, PACC}; the P cluster at 978 mV is idx 11, derived): a good t_eff at/above lts_mc
 * caps every cluster with an lts_idx at it (never below its floor) until t_eff falls GUARD_LTS_HYST_MC below the line. */
#define GUARD_LTS_C 102
#define GUARD_LTS_HYST_MC 2000
#define GUARD_LTS_IDX_P 11

enum guard_mode { GUARD_DISARMED, GUARD_NORMAL, GUARD_CTRL, GUARD_EMERG };

struct guard_cfg {
    s32 ctrl_mc;       /* default 106000: the control target; CTRL engages at/above it */
    s32 emerg_mc;      /* default 110000: EMERG entry */
    s32 crit_mc;       /* default 115000: the critical, continuously for crit_ms may go to min_idx */
    u32 crit_ms;       /* default 2000 */
    s32 hyst_mc;       /* default 5000: arming, CTRL -> NORMAL and EMERG -> CTRL exits */
    u32 down_ms;       /* default 500: min time between controller steps down */
    u32 up_ms;         /* default 1000: min time between controller steps up (both from the last step of any cluster) */
    u32 emg_down_ms;   /* default 200: min time between EMERG steps down (below the floor) */
    s32 plaus_lo_mc;   /* 5000 */
    s32 plaus_hi_mc;   /* 130000 */
    u32 max_age_ms;    /* 3000: three missed 1 s rounds */
    u32 arm_samples;   /* 3 consecutive good rounds below ctrl - hyst */
    u32 clear_samples; /* 3 consecutive good rounds below the exit threshold */
    u32 hard_latch;    /* 3: after this many EMERG entries, NORMAL is never re-entered */
    u32 blind_ms;      /* default GUARD_BLIND_MS: continuous blindness before the blind fallback starts (>= 1) */
    s32 lts_mc;        /* default 102000: the LTS line; must lie below emerg_mc when any cluster has an lts_idx */
    u8 nclusters;
    struct {
        u8 min_idx, floor_idx, ceil_idx;
        u8 lts_idx; /* the LTS cap idx, GUARD_CAP_NONE (default): no LTS cap; an idx below floor_idx acts as floor_idx, above ceil_idx has no effect */
    } cl[GUARD_MAX_CLUSTERS];
};

struct guard_sample {
    bool present;
    s32 mc;
    u64 t_ms;
}; /* one per configured sensor */

struct guard_state {
    enum guard_mode mode;
    u32 good_run, clear_run, hard_entries;
    bool latched;
    s32 t_eff_mc; /* max of the valid fresh samples; INT32_MAX on a bad round */
    u32 bad_mask; /* which sensors were missing, stale or implausible this round */
    u8 cap[GUARD_MAX_CLUSTERS];
    u8 applied[GUARD_MAX_CLUSTERS]; /* input hint: the idx the applier holds each cluster at (GUARD_CAP_NONE: unknown); where a CTRL cap starts */
    u8 pcap[GUARD_MAX_CLUSTERS];    /* the controller cap while the mode is CTRL or EMERG, GUARD_CAP_NONE otherwise */
    u8 pbase[GUARD_MAX_CLUSTERS];   /* the no-loss reference (the cluster ceiling); the PI measures the loss from it */
    u8 pre_emerg[GUARD_MAX_CLUSTERS]; /* the controller cap at the last EMERG entry (GUARD_CAP_NONE: none); CTRL's fast recovery stops one below it */
    s64 i_midx[GUARD_MAX_CLUSTERS]; /* the PI integrator, milli-idx (bounded by guard_i_advance) */
    u64 pstep_ms;                   /* when a controller cap last moved (valid with pstep_have) */
    bool pstep_have;                /* false: no step since entering the controller, the next one is due at once */
    u64 i_ms;                       /* the clock of the last good round that moved the integrator (valid with i_have) */
    bool i_have;
    u64 crit_ms;                    /* when t_eff last sat continuously at/above crit_mc (valid with crit_have) */
    bool crit_have;
    bool new_round;                 /* input hint: the next guard_step consumes a fresh sensor round (cpuperf_svc.h) */
    u8 bcap[GUARD_MAX_CLUSTERS];    /* the blind cap (GUARD_CAP_NONE: inactive); a cap is min(mode cap, bcap, LTS cap) */
    bool blind_have;                /* continuous blindness has started (valid with blind_t0) */
    u64 blind_t0;                   /* when it started */
    u64 bstep_ms;                   /* when the blind cap last moved (valid with bstep_have) */
    bool bstep_have;
    bool lts_on;                    /* the LTS cap is engaged (a good t_eff reached lts_mc; released lts_mc - GUARD_LTS_HYST_MC) */
    u32 transitions;
    bool cfg_bad; /* set by guard_init when the cfg is invalid; such a guard never arms */
};

/* Defaults: 106000, 110000, 115000, 2000 ms, 5000, 500 ms (down), 1000 ms (up), 200 ms (emg down),
 * 5000, 130000, 3000 ms, 3, 3, 3 (see above); every cluster min 0, floor 2 (the default floor),
 * ceil 4. nclusters is stored as given (guard_cfg_valid checks it). */
void guard_cfg_default(struct guard_cfg *c, u8 nclusters);

/* The PI loss in milli-idx for an error and an integrator value: err * 1000 / GUARD_KP_MC + i_midx,
 * clamped to [0, GUARD_MAX_LOSS_MIDX] (saturating; no state, no clock). */
s64 guard_pi_loss_midx(s32 err_mc, s64 i_midx);

/* The integrator advance for one good round of err_mc over dt_ms: i_midx + err_mc * dt /
 * GUARD_KI_DIV, clamped to +-span*1000 milli-idx (the anti-windup bound; the caller passes the
 * cluster's idx span ceil-min+2). dt is capped at GUARD_I_DT_MAX_MS. */
s64 guard_i_advance(s64 i_midx, s32 err_mc, u32 dt_ms, u32 span);

/* The wanted controller cap of cluster cl: base - loss, clamped into [min_idx, ceil_idx] and then
 * to floor_idx unless emerg (the floor does not bind in EMERG). cl must be below
 * GUARD_MAX_CLUSTERS and c valid; no state, no clock. */
u8 guard_ctrl_want(const struct guard_cfg *c, u32 cl, u8 base, s64 loss_midx, bool emerg);

/* hyst_mc > 0; ctrl_mc - hyst_mc > plaus_lo_mc; ctrl_mc < emerg_mc < crit_mc <= plaus_hi_mc;
 * crit_ms, down_ms, up_ms, emg_down_ms >= 1; 1 <= nclusters <= GUARD_MAX_CLUSTERS; per configured
 * cluster min_idx <= floor_idx <= ceil_idx < GUARD_CAP_NONE; arm_samples, clear_samples,
 * hard_latch >= 1. */
bool guard_cfg_valid(const struct guard_cfg *c);

/* Zeroes the whole state (padding included), mode DISARMED, every cap GUARD_CAP_NONE, t_eff
 * INT32_MAX; cfg_bad = !guard_cfg_valid(c). */
void guard_init(struct guard_state *s, const struct guard_cfg *c);

/* One guard evaluation (owner review 2026-11-15: the service runs it on the CPUPERF_EVAL_MS cadence,
 * decoupled from sensor arrival): in[0..n-1], one sample per configured sensor, taken at or before
 * now_ms. n == 0, n > GUARD_MAX_SENSORS or in == NULL with n > 0 is a bad evaluation: every cap and
 * timer holds and no mode change is made on it. new_round: the caller sets it when this evaluation
 * consumes a fresh sensor round (the service: a completed SMC key round or a consumed G-TS round);
 * the arming and exit-run counters count new rounds, not evaluations, so a cached round re-evaluated
 * on the cadence neither advances nor resets them. The controller/emergency rates and the PI are
 * real time: they react to every evaluation with its own now_ms. */
void guard_step(struct guard_state *s, const struct guard_cfg *c, const struct guard_sample *in,
                u32 n, u64 now_ms, bool new_round);

/* TEST ONLY (CPUPERF_RAISE builds): out[i] = in[i] with bias_mc added to a present sample's mc (saturating at INT32_MIN + 1 and
 * INT32_MAX - 1, so a biased reading never collides with the INT32_MAX "bad" mark); a missing sample is copied unchanged, so a bias
 * can neither hide nor create a missing sample. n > GUARD_MAX_SENSORS or a NULL array: nothing is written. bias_mc 0 is a copy. */
void guard_bias_samples(const struct guard_sample *in, u32 n, s32 bias_mc, struct guard_sample *out);

/* Recomputes s->cap[] from s->mode and the cfg, as the end of guard_step does (the caps follow the cfg's per-cluster ceilings);
 * for a cfg change between two rounds (a ceiling raised by `cpuperf raise`). cfg invalid or NULL: no change. */
void guard_apply_caps(struct guard_state *s, const struct guard_cfg *c);

/* true while the blind fallback holds any cluster's cap (the service forces the fans to maximum meanwhile). */
bool guard_blind_active(const struct guard_state *s);

#endif
