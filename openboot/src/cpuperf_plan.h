/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Interlock-safe transition planner of the CPPC applier, the DVFS status decode and the "was the request taken" verdict (native CPU
 * frequency control, stream cpu-native). Pure: types.h only, reads no clock (elapsed time is an argument), no MMIO, no printf, no
 * global state, no floating point.
 *
 * Shim reason: Windows has no Apple DVFS driver (the PSC word is a vendor MMIO word no Windows model knows); exit path: a native
 * Windows driver. The planner exists because the hardware REFUSES some PSC requests silently and may then stop following the PSC
 * word until reboot; the applier must therefore never issue a request that will be refused.
 *
 * Hardware facts (T6050, runs cpu-raise-4/5/6, 2026-11-13; idx = table index, PSC[4:0] = idx + 2):
 *   - DVFS status word at the cluster block + 0x50 (PSC word + 0x30): TGT bits 4:0, CUR bits 9:5 (both hold PSC[4:0] values, idx + 2), bit 31 busy. An accepted
 *     transition moves TGT at once and CUR when the switch is done; a refused request leaves TGT at the old value (PSC[4:0] itself is
 *     only the held copy of the last store, so it proves nothing).
 *   - cluster 1 (the second M cluster) cannot be raised to idx >= 4 while cluster 0 is at idx >= 4 at the moment of the request;
 *     the order "lower c0, raise c1, raise c0" works, and both M clusters then run idx 14 together (c0 raised with c1 high is fine).
 *   - the P cluster above idx 15 follows only with the M clusters low at the moment of the request (idx 18 was taken with both M
 *     clusters at idx 0; with them high the P cluster stopped at idx 15).
 *   - jumps of up to 4 table indices were taken (0 -> 4 -> 8 -> 12 -> 15); nothing larger is known, so a raise never jumps further.
 * The rules are data (struct plan_rules) so a later hardware run that relaxes one changes a constant, not the algorithm.
 *
 * Plan: lowering is never refused, so it goes first (a guard cap or HARD drops at once, one store per cluster, several clusters can
 * be in flight). A raise needs every cluster settled (known index, no transition in flight) and goes in the order P, cluster 1,
 * cluster 0 (the later M cluster before the earlier one). A raise whose rule is not met first PARKS the blocking clusters (lowers
 * them to rules.park, a lowering), and issues the raise only after the next poll shows them parked. A parked cluster is restored by
 * the ordinary raise pass afterwards, because its wanted index is unchanged. */
#ifndef CPUPERF_PLAN_H
#define CPUPERF_PLAN_H

#include "types.h"

/* HW probe image 1 (cpu-perf review 2026-11-18, docs/cpuperf-probes note in the SDD folder): EXTRA_CFLAGS=-DCPUPERF_PROBE_HW1 (one token, fits KC_EXTRA_FLAGS) sets both probe constants:
 * CPUPERF_P_HIGH (cpuperf_plan.c: the P idx from which both M clusters must be parked; 16 shipped) and CPUPERF_HANDOVER_IDX (cpuperf_policy.c: the idx an armed cluster is held at
 * before its first CPPC ENABLE; unset shipped). Never in a production build. */
#ifdef CPUPERF_PROBE_HW1
#ifndef CPUPERF_P_HIGH
#define CPUPERF_P_HIGH 20
#endif
#ifndef CPUPERF_HANDOVER_IDX
#define CPUPERF_HANDOVER_IDX 8
#endif
#endif

#define PLAN_MAX_CL 4u
#define PLAN_IDX_UNKNOWN 0xffu
#define DVFS_STATUS_OFF 0x30u        /* PSC word (block + 0x20) + this = the DVFS status word at block + 0x50; PSC word + 0x50 SErrors (L2C_ERR_ADR 0x210e20070, HW cpu-native-load) */

/* The decoded DVFS status word; tgt and cur are PSC[4:0] values (table index + 2), 0 and 1 are not table states. */
struct dvfs_status {
    bool busy;
    u8 tgt, cur;
};
void dvfs_status_decode(u64 word, struct dvfs_status *out);
/* The table index CUR names when the cluster is settled (not busy, TGT == CUR, inside [2, nstates + 1]); else PLAN_IDX_UNKNOWN. */
u8 dvfs_status_settled_idx(const struct dvfs_status *s, u8 nstates);
/* The table index CUR names whatever TGT says (not busy not required); PLAN_IDX_UNKNOWN when outside the table. */
u8 dvfs_status_cur_idx(const struct dvfs_status *s, u8 nstates);

struct plan_rules {
    u8 m_high;   /* an M cluster at or above this idx is "high" for the c1 rule (4) */
    u8 p_high;   /* a P request at or above this idx needs the M clusters parked (16) */
    u8 park;     /* the idx a blocking cluster is lowered to (0: the only value the experiments ran) */
    u8 max_up;   /* largest raise in one request (4) */
};
extern const struct plan_rules plan_rules_t6050;

/* One cluster as the planner sees it. cur: PLAN_IDX_UNKNOWN when not settled. want: the wanted idx after the guest request, the
 * guard cap and the not-taken cap (0 in HARD). drop_only: the cluster may only be lowered to 0 (faulted, or stuck after a refused
 * request). inflight: a transition issued by the applier is not verified yet. */
struct plan_cl {
    u8 cur, want;
    bool is_p, drop_only, inflight;
};

enum plan_kind { PLAN_NONE = 0, PLAN_LOWER, PLAN_RAISE, PLAN_PARK };
struct plan_step {
    u8 kind, cl, idx;
};

/* True when a request of cluster i to idx (above its cur) meets the interlock rules against the other clusters' cur. */
bool plan_raise_allowed(const struct plan_rules *r, const struct plan_cl cl[], u32 n, u32 i, u8 idx);
/* The next single store, or PLAN_NONE. n <= PLAN_MAX_CL. Never returns a step that the rules above would have the hardware refuse. */
struct plan_step plan_next(const struct plan_rules *r, const struct plan_cl cl[], u32 n);

/* VER_HW_LIMITED: the request WAS accepted (TGT moved) and the cluster settled (not busy) below it: the SoC limits the cluster itself
 * (thermal / power, HW 2026-11-14: TGT idx 14, CUR stopped at idx 13, status 0x1f0, 89 C). The delivered idx is CUR. VER_NOT_TAKEN is a
 * request the hardware dropped (TGT stayed), or one that stayed busy / CUR above TGT: that is a refusal. */
enum verify_res { VER_PENDING = 0, VER_TAKEN, VER_NOT_TAKEN, VER_HW_LIMITED };
struct verify_cfg {
    u32 min_polls;   /* polls before a request that never moved TGT is called not taken (3) */
    u32 latch_ms;    /* and at least this long (2 ms) */
    u32 settle_ms;   /* TGT moved but CUR did not arrive: hw-limited (not busy, CUR below TGT) or not taken (still busy / CUR not below) after this long (100 ms) */
};
extern const struct verify_cfg verify_cfg_default;
/* idx: the table index requested; polls: status reads so far including this one; elapsed_ms: since the store. */
enum verify_res dvfs_verify(const struct verify_cfg *c, const struct dvfs_status *s, u8 idx, u32 polls, u32 elapsed_ms);

#endif
