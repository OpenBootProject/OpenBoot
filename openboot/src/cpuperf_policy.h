/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Launch and runtime policy of the cluster p-states, and the any-vCPU dead-man (design D§5.4.4, D§5.5,
 * D§13 A2-A5; ). Pure: types.h and the cpuperf headers only, reads no clock (time is an
 * argument or a caller callback), touches no MMIO of its own (every PSC access goes through the
 * caller's struct psc_io, and every write through psc_begin), no printf, no floating point.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with
 * EL2-backed registers), later a native Windows driver.
 *
 * Launch (boot core, once): cpuperf_launch_apply reads every cluster's PSC word, asks
 * cpuperf_launch_plan and, when the plan allows it, sets the clusters one at a time in the order
 * 1, 0, 2 (begin, then check until DONE or 400 us). Step L1 raises the E clusters to
 * CPUPERF_CEIL_IDX and leaves the P cluster alone; step L2 (refused by the Makefile until U-B13 and
 * U-B14 are answered, D§13 A3-A4) also raises the P cluster, and only under the A2 rule.
 *
 * Runtime (the runtime host, one call per step: the service core in the svc host, or the vCPU that holds
 * the step lock in the tick host, cpuperf_tick.h, design.md section 26): once the guard is armed EL2 owns
 * every cluster for lowering. One psc_begin or one psc_check per call, or nothing.
 *
 * Dead-man (every vCPU tick, both hosts; design.md 26.3): a raised cluster is dropped to index 0 when no
 * guard round completed for more than 5000 ms (struct cpuperf_svc round_ok_ms), judged by one vCPU per
 * CPUPERF_TICK_JUDGE_MS (cpuperf_tick_deadman), outside the step lock.
 *
 * Cross-core rule (final-review S-8, reviews T8 finding 8, T12 finding 6, T13 m1; design.md 26.5, rules R1-R5).
 * After the hand-over the judging vCPU (cpuperf_deadman) and the runtime host (cpuperf_runtime_step) share
 * one policy; "both cores" below means the judging vCPU's core and the runtime host's core:
 *   R4 raised, raise_issued  stored only by the boot core in cpuperf_launch_apply, before the release
 *             hand-over that both cores acquire; every later access is an __atomic load (no tearing, no
 *             data race even if a later change stores them after the hand-over). The one later store is
 *             cpuperf_raise_exec (CPUPERF_RAISE images): the main core's monitor command, run on the core that is the
 *             runtime host AND the judge in a probe image (the probe UI tick), with __atomic stores.
 *   R1 deadman  stored only by the judging vCPU (seq_cst, then a full fence) BEFORE its first drop access;
 *             the runtime acquire-loads it in the desired index and again after psc_begin read the word, right
 *             before a store of an index above 0 to a dead-man cluster, and withholds that store when set.
 *   R2 Every other field is the runtime host's alone after the hand-over (the judge reads only ncl, cl, io):
 *             in the svc host the service core is the only caller; in the tick host the step lock (ACQUIRE
 *             exchange, RELEASE store, cpuperf_tick.c) admits one vCPU at a time and orders one holder's
 *             accesses before the next holder's.
 *   R3 round_ok_ms (struct cpuperf_svc) is __atomic RELAXED only: stored by each completed round and by the
 *             hand-over, loaded by the judge; a stale value only makes the judge drop early.
 *   R5 the judge claim (struct cpuperf_tick judge_ms) changes only by an ACQ_REL compare-and-swap.
 *   Both cores may still reach psc_begin on one word. What is left: a runtime store that passed
 *   its re-check just before the judge's drop lands after it (one store). The runtime's next visit of
 *   that cluster confirms it and drops it (desired 0 from then on), and while no round completes the
 *   judge drops it again every CPUPERF_TICK_JUDGE_MS; host tests race_* in test_cpuperf.c and
 *   interleave_* in test_cputick.c. That a normal-memory store
 *   on one core is seen by another core before a device store that follows a full fence reaches the PSC
 *   is the AArch64 barrier model applied to these words, INFERRED (not measured); the bound above does
 *   not depend on it.
 *   BUSY in that window (review task-FR2-S8 M-1): both cores can pass psc_begin's BUSY check on the same
 *   word before either store lands, so one store can land while the other core's transition is BUSY.
 *   "No write while BUSY" (design.md 5.4.1) therefore holds for each core, not across the two. The
 *   wait-for-BUSY-clear rule is INFERRED from Linux v7.3 drivers/cpufreq/apple-soc-cpufreq.c:182-186
 *   (c03c1a14, blob 7c50ce74; local clone ./scratch/cpu-perf/unk-Q4-r2/linux): it polls bit 31 clear (400 us,
 *   -EIO, no store) before its one store; m1n1 cf37927 src/cpufreq.c:120-125 polls bit 31 clear after
 *   each store. Neither stores during BUSY, so neither says what the PSC then does.
 *   UNRESOLVED U-B27: does a PSC store while bit 31 is set take effect, get dropped, or leave BUSY stuck?
 *   The host fake assumes last write wins (tests/dbg_host/fake_psc.c f_wr64 replaces the word and starts
 *   BUSY again), so race_deadman_around_runtime_store_bounded shows the bound only under that assumption.
 *   The code reports each outcome, it never guesses one: the runtime's next psc_check of its pending
 *   index reads DONE, MISMATCH (fault: drops only) or PENDING past CPUPERF_RT_PEND_MAX (fault); a later
 *   drop that finds BUSY stores nothing and is retried (the runtime counts busy and retries on its next
 *   visit, the judge retries every CPUPERF_TICK_JUDGE_MS while no round completes); a BUSY that never clears would stop every later store to
 *   that word, the drops included.
 *   Read-only question: hw-queue.md HWQ-B-U27-1.
 *
 * Hardware facts used here: the PSC word layout ([4:0] = idx + 2, BUSY bit 31, APSC_PND bit 7) is
 * PROVEN for the code path (D§2 F1-F2, see cpuperf_psc.h). The 400 us bound of the launch spin and
 * the two-poll bound at runtime are design bounds (D§13 A5), not Apple values. No cpm word is ever
 * accessed: every access goes through psc_begin/psc_check or psc_addr_allowed. */
#ifndef CPUPERF_POLICY_H
#define CPUPERF_POLICY_H

#include "types.h"
#include "cpuperf_guard.h"
#include "cpuperf_plan.h"
#include "cpuperf_psc.h"
#include "soc/t6050/cpuperf_t6050.h"

struct cpuperf_status;

#define CPUPERF_POL_MAX_CLUSTERS 4
#define CPUPERF_LAUNCH_SPIN_US 400u    /* D§5.4.4, A5: bounded BUSY wait at launch */
#define CPUPERF_RT_PEND_MAX 2u         /* A5: a runtime check may read PENDING twice; the third is a fault */
#define CPUPERF_DEADMAN_MS 5000u       /* D§5.5 */
#define CPUPERF_IDX_UNKNOWN 0xffu

enum cpuperf_why { CPF_OK, CPF_NO_WRITE_BUILD, CPF_CONVENTION, CPF_NOT_ARMED, CPF_NO_SVC, CPF_MCC_CTRL, CPF_STEP0 };

/* "ok", "no-write-build", "convention", "not-armed", "no-service-core", "mcc_ctrl", "launch-0";
 * any other value: "?". */
const char *cpuperf_why_str(enum cpuperf_why w);

/* Per cluster. Indices are table indices (PSC[4:0] - 2); CPUPERF_IDX_UNKNOWN when not known.
 *   boot_idx  read by cpuperf_launch_apply before anything is written; UNKNOWN when the boot word
 *             was BUSY, pending or outside [2, nstates + 1] (the cluster is then faulted).
 *   cur_idx   the uncapped index the applier holds a non-raised cluster at: boot_idx, or the index
 *             the launch confirmed (DONE or NOOP). Runtime caps never change it.
 *   target    the launch plan's index (boot_idx when the plan refused or left the cluster alone).
 *   raised    the launch confirmed an index above boot_idx (only such clusters feed the dead-man).
 *   raise_issued  launch_one wrote an index above boot_idx (confirmed or not); never cleared. With
 *             raised it forms the dead-man mask; desired_of uses raised only.
 *   raised and raise_issued are shared with the judging vCPU: __atomic access only (cross-core rule above).
 *   fault     an unexpected PSC state was seen; from then on only drops to index 0 are written.
 *   pending   a runtime psc_begin wrote pend_idx and the check is outstanding (pend_polls PENDINGs).
 *   at_idx    the index last confirmed by the applier (NOOP or DONE); a write while at_idx equals
 *             the desired index is a re-assert.
 * Counters: writes (PSC_WRITTEN), busy (BUSY at begin or a launch spin timeout), reassert, faults,
 * would_write (a dry store refused a write in a build without the PSC store). */
struct cpuperf_cl_state {
    u8 boot_idx, cur_idx, target, raised, raise_issued, fault, pending, pend_polls;
    u8 at_idx, pend_idx;
    u32 writes, busy, reassert, faults, would_write;
};

/* Native CPU frequency control (stream cpu-native): the source of the guest's CPPC requests and the sinks of what the applier did.
 * ctx is the EL2 CPPC model (el2_cppc.c). All hooks are optional (NULL: skipped) except target. They run on the runtime host's
 * core, from cpuperf_runtime_step / cpuperf_svc_poll, never from a trap handler.
 *   target   the wanted idx of cluster cl from the guest's requests (max over the cluster's enabled CPUs, clamped to guard_cap and
 *            the cluster's Highest); CPUPERF_IDX_UNKNOWN when the guest asks for nothing (no enabled CPU, or guard_cap is
 *            GUARD_CAP_NONE): the applier then holds the cluster where the launch or `cpuperf raise` left it.
 *   applied  a store of cluster cl was verified: the cluster runs at idx (status CUR == TGT == idx + 2).
 *   guard    once per guard round (cpuperf_svc complete): the model's GUARANTEED / PERF_LIMITED / TMP_DK follow the guard.
 *   snap     fills the cppc_* fields of the status page (during its seqlocked publish). */
struct cpuperf_cppc_src {
    void *ctx;
    u8 (*target)(void *ctx, u32 cl, u8 guard_cap);
    void (*applied)(void *ctx, u32 cl, u8 idx, u64 now_ms);
    void (*guard)(void *ctx, enum guard_mode mode, const u8 caps[4], s32 t_eff_mc, u64 now_ms);
    void (*snap)(void *ctx, struct cpuperf_status *page);
    /* optional (cpuperf-r2): the number of vCPUs of cluster cl that are running guest code right now (not held in a WFI), or CPUPERF_ACTIVE_UNKNOWN. A hw-limited cap is lifted when this
     * count (or the total over the clusters) has dropped below what it was when the cap was set: the SoC's own limit follows the number of active cores (macOS recomputes it per round from
     * the active core count), so a drop is the moment to ask again. NULL: the cap runs its fallback timer only. */
    u32 (*active)(void *ctx, u32 cl);
};
#define CPUPERF_ACTIVE_UNKNOWN 0xffffffffu

/* The CPPC applier's state of one cluster (cpuperf_policy.c cppc_step; runtime host only, plain fields).
 *   verify   a store is out and its status is being polled (issued = the idx stored, from = the settled idx before it, polls =
 *            status reads since, t_issue_ms = when).
 *   resync   a not-taken request left PSC[4:0] holding a value the cluster never took: one store of the last good idx follows
 *            (resync_idx); if that is not taken either, dead is set and the cluster is only ever dropped to idx 0.
 *            A re-sync whose value PSC[4:0] already holds (a no-op store) ends at once: nothing is left to re-sync.
 *   cap      the not-taken / hw-limited cap: the last good idx (CUR), CPUPERF_IDX_UNKNOWN none; the wanted idx never exceeds it
 *            until cap_until_ms, then the cap is dropped and the next guest request above it is tried again. backoff_ms: 2 s at
 *            the first not-taken miss, doubled per further miss in a row up to 30 s, back to 0 when a raise is taken. The same idx is never
 *            re-issued inside the back-off. A HW-LIMITED cap (cap_hwlim) has no such timer as its trigger (cpuperf-r2, item 3 of the cpu-perf
 *            review): it is lifted at once when the number of running vCPUs of the cluster, or of all clusters, has dropped below the count
 *            seen when it was set (cap_act / cap_tot; at least CPUPERF_HWLIM_RETRY_MIN_MS after it was set), and otherwise after the
 *            fallback CPUPERF_HWLIM_FALLBACK_MS. A retry that is limited again sets a new cap with the lower count, so it takes a further drop to retry again.
 *   dead     only after CPUPERF_DEAD_FAILS failures in a row at a lowering, a re-sync or idx 0 (dn_streak); failed raises alone
 *            (refused or hw-limited) never make a cluster dead.
 *   hw_limited  a raise the hardware accepted (TGT moved) but CUR settled below: the SoC limits the cluster (thermal / power); the
 *            delivered idx is CUR (cppc_applied), not "refused". limited: now unsettled-stable with CUR below TGT.
 *   hold_until_ms  no store to this cluster before it (backoff after a not-taken request or a no-op store). */
#define CPUPERF_DEAD_FAILS 3u
#define CPUPERF_CAP_BACKOFF_MIN_MS 2000u
#define CPUPERF_CAP_BACKOFF_MAX_MS 30000u
#define CPUPERF_HWLIM_RETRY_MIN_MS 500u    /* a hw-limited cap is not lifted by a drop of the active count sooner than this after it was set */
#define CPUPERF_HWLIM_FALLBACK_MS 30000u   /* ... and is lifted by the clock after this when the count never dropped (or the policy has no count) */
struct cpuperf_ca_state {
    u8 verify, issued, from, resync, resync_idx, was_resync, dead, cap;
    u8 req, want, cur, nt_streak;
    u8 dn_streak, kind, limited, unsettled;
    u8 cap_hwlim, cap_act, cap_tot; /* the cap came from a hw-limited verdict; the running vCPUs of the cluster / of all clusters when it was set (CPUPERF_ACTIVE_UNKNOWN: u8 0xff) */
    u32 polls;
    u64 t_issue_ms, hold_until_ms, status, cap_until_ms, unsettled_ms, cap_set_ms;
    u32 backoff_ms;
    u32 stores, taken, not_taken, hw_limited, lowers, raises, parks, noop, act_retries;
};

/* A line for the console, queued by the applier and printed by the host (cpuperf_events_drain in cpuperf_boot.c): the pure code
 * has no printf. kind CPEV_*; cl; a, b the two indices of the text; status the status word then. */
enum { CPEV_NOT_TAKEN = 1, CPEV_STUCK, CPEV_RESYNC_OK, CPEV_PARKED, CPEV_FAULT, CPEV_HW_LIMITED, CPEV_HWLIM_RETRY };
#define CPUPERF_EV_MAX 8u
struct cpuperf_event {
    u8 kind, cl, a, b;
    u32 status;
};

struct cpuperf_policy {
    const struct cpuperf_cluster_desc *cl;
    u8 ncl;
    const struct psc_io *io;
    bool write_build, convention_ok, svc_present, p_raise_allowed;
    u8 launch_step;
    bool owned; /* guard armed and launch evaluated: EL2 lowers all clusters from now on */
    /* CPUPERF_TSENS images arm the guard at runtime (G-TS rounds), after cpuperf_launch_apply saw it DISARMED and left `owned` clear, so
     * nothing would ever lower a cluster. With own_on_arm the runtime step takes ownership the first time it sees a guard that is not
     * DISARMED (set by the boot core before the hand-over, read only by the runtime host). Clear: nothing changes (the default). */
    bool own_on_arm;
    u8 rr;      /* runtime round-robin cursor */
    bool deadman; /* stored by the judging vCPU, loaded by the runtime host: __atomic only (cross-core rule above) */
    struct cpuperf_cl_state st[CPUPERF_POL_MAX_CLUSTERS];
    /* native CPU frequency control (cppc_step): NULL = the old applier (hold at cur_idx, lower on a cap) */
    const struct cpuperf_cppc_src *cppc;
    struct cpuperf_ca_state ca[CPUPERF_POL_MAX_CLUSTERS];
    struct cpuperf_event ev[CPUPERF_EV_MAX]; /* ring: ev_w written by the runtime host, ev_r by the same host's drain */
    u8 ev_w, ev_r;
    u32 ev_lost;
    u64 now_ms; /* the host's clock at this step, set right before cpuperf_runtime_step by cpuperf_svc_poll; the CPPC applier's only clock */
};

/* Zeroes p, stores cl, ncl and io; every index UNKNOWN. cl == NULL or ncl > 4 stores ncl = 0 (the
 * policy then never accesses a PSC word). The caller sets write_build, convention_ok,
 * svc_present, p_raise_allowed and launch_step afterwards. */
void cpuperf_policy_init(struct cpuperf_policy *p, const struct cpuperf_cluster_desc *cl, u8 ncl,
                         const struct psc_io *io);

/* Pure decision, no PSC access. Refusals in this order: launch_step not 1 or 2 -> CPF_STEP0;
 * !write_build -> CPF_NO_WRITE_BUILD; !convention_ok -> CPF_CONVENTION; gm != GUARD_NORMAL ->
 * CPF_NOT_ARMED; !svc_present -> CPF_NO_SVC; step 2 and !p_raise_allowed -> CPF_MCC_CTRL.
 * targets[i] (i < 4): on CPF_OK an E cluster gets CPUPERF_CEIL_IDX (clamped to nstates - 1), the
 * P cluster gets CPUPERF_CEIL_IDX in step 2 and st[i].boot_idx in step 1; on a refusal, and for
 * i >= ncl, st[i].boot_idx. */
enum cpuperf_why cpuperf_launch_plan(const struct cpuperf_policy *p, enum guard_mode gm, u8 targets[4]);

/* Boot core, once. Reads every cluster's word (allowlisted addresses only) into boot_idx, then
 * plans with g->mode (g NULL: DISARMED). On CPF_OK sets the clusters in the order 1, 0, 2 (the P
 * cluster of step 1 is not touched): psc_begin, then psc_check until DONE or
 * CPUPERF_LAUNCH_SPIN_US of now_us; a timeout, MISMATCH, BUSY, RANGE, CONVENTION or REFUSED faults
 * the cluster. Sets owned whenever the guard is armed (mode != DISARMED), even when the plan
 * refused. Returns the plan's reason. */
enum cpuperf_why cpuperf_launch_apply(struct cpuperf_policy *p, const struct guard_state *g,
                                      u64 (*now_us)(void *), void *clk);

/* Runtime host, once per step (cpuperf_svc_poll). Nothing when !owned. Otherwise visits the clusters round-robin from
 * rr and does exactly one psc_begin or psc_check, or nothing:
 *   desired = 0 in HARD (g NULL counts as HARD), or once p->deadman is set for every cluster in
 *   cpuperf_deadman_mask (the drop latches for the rest of the boot, whatever the guard mode), else min(raised ? target : cur_idx, g->cap[i]);
 *   a faulted cluster is only ever written index 0 (design D§5.4.1: the HARD and dead-man drops), so
 *   in PASSIVE a faulted cluster above its cap stays where it is until HARD (T8 review finding 3, kept
 *   by ruling);
 *   a pending check -> psc_check(pend_idx): DONE clears it, PENDING more than CPUPERF_RT_PEND_MAX
 *   times or MISMATCH faults the cluster;
 *   a faulted cluster with desired != 0 is skipped (no access);
 *   else psc_begin(desired): NOOP confirms, WRITTEN starts a check (re-assert when at_idx ==
 *   desired), REFUSED counts would_write when !write_build and faults otherwise, BUSY_NOW counts
 *   busy (retried on the next visit), CONVENTION and RANGE fault. A store of desired > 0 to a
 *   dead-man cluster re-loads deadman right before the store; when it is set the store is withheld
 *   (no write, no count, no fault) and the next call visits the same cluster (desired 0).
 * Never asks for an index above max(cur_idx, target). */
void cpuperf_runtime_step(struct cpuperf_policy *p, const struct guard_state *g);
/* With p->cppc set, cpuperf_runtime_step is the CPPC applier (p->now_ms: the host's clock in ms, set by cpuperf_svc_poll right before the
 * call): the guest's requests, the interlock-safe order of cpuperf_plan.h, every store verified through the DVFS status word; one PSC
 * writer for the runtime, the guard's caps and HARD included. Per call it reads each cluster's status, finishes the verification of
 * a store in flight, and issues at most one new store. Never re-issues the idx a cluster is at, never raises while a store is
 * unverified, never issues a request that the plan rules say the hardware refuses; a request that is not taken is capped (see
 * struct cpuperf_ca_state) and queued as an event. The guard always wins: want is 0 in HARD / dead-man, min(.., g->cap) otherwise,
 * and lowerings are issued before any raise. */
/* The next queued event into *out (false when none). Host side only (the core that calls cpuperf_runtime_step). */
bool cpuperf_event_pop(struct cpuperf_policy *p, struct cpuperf_event *out);

/* The judging vCPU's tick (cpuperf_tick_deadman). When cpuperf_deadman_mask != 0 (confirmed AND unconfirmed raises) and
 * now_ms - round_ok_ms > CPUPERF_DEADMAN_MS (round_ok_ms: the last completed guard round; one at or
 * after now_ms is fresh, never an unsigned wrap): deadman = true (seq_cst store and full fence, before
 * any PSC access), then psc_begin(idx 0) for each cluster in that mask (no spin; a BUSY cluster is
 * retried at the next judgement), returns true. Otherwise no PSC access and false. Writes no field of p but
 * deadman. */
bool cpuperf_deadman(struct cpuperf_policy *p, u64 now_ms, u64 round_ok_ms);

/* Whether the dead-man latch is set (the ACQUIRE load of the cross-core rule above); for the `cpuperf raise` refusal. */
bool cpuperf_deadman_latched(const struct cpuperf_policy *p);

/* Bit i set for each raised (launch-confirmed) cluster i < ncl. Not used by the dead-man. */
u8 cpuperf_raised_mask(const struct cpuperf_policy *p);

/* Bit i set for each cluster with raised || raise_issued: what the dead-man guards and latches. */
u8 cpuperf_deadman_mask(const struct cpuperf_policy *p);

#endif
