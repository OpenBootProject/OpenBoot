/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* `cpuperf raise <cluster> <idx>`: one non-persistent PSC request for a cluster, behind the thermal guard (CPUPERF_RAISE=1 images; stream B,
 * Pure: types.h and the cpuperf headers only; no clock of its own
 * (the caller passes now_us), no MMIO of its own (every PSC access goes through the policy's struct psc_io, and the one store through
 * psc_begin: allowlist, BUSY check and convention check included), no printf (lines go to the caller's say callback), no floating
 * point. The only word it can store is a cluster's PSC word, the same word and the same encoding (psc_compose) the guard's lowering
 * store uses. It writes no voltage register, no SMC key, no NVRAM: what the rail does when the PMP is not running is UNRESOLVED
 * (U-B13, U-B14), the command asks for the p-state exactly as the launch and the guard do.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a native
 * Windows driver.
 *
 * Refusals (cpuperf_raise_check), in this order, each one line and NO store:
 *   bad-cluster      cluster >= the policy's cluster count
 *   bad-idx          idx above the cluster's table top (idx >= nstates)
 *   no-write-build   the policy's store is the dry one
 *   psc-busy         the PSC word shows BUSY or APSC pending
 *   psc-convention   PSC[4:0] outside [2, nstates + 1]
 *   pending          the applier still has a check outstanding on this cluster
 *   cppc-applier     the CPPC applier owns the clusters (CPUPERF_CPPC image with a served window): the guest's requests decide, a manual store would fight it
 * A request at or below the cluster's current index (a revert, `raise <c> 0` or the boot index) stops here: lowering is never refused
 * for guard reasons. A request above it is a raise and is refused further, in this order:
 *   not-armed        the hand-over has not happened, the guard is DISARMED, or EL2 does not own the clusters yet (it could not lower it)
 *   not-normal       the guard is in CTRL or EMERG
 *   no-fresh-data    the last guard round was not made of fresh G-TS data on all three clusters (fresh mask, bad mask, t_eff)
 *   trip-state       a hardware-trip state: the guard latched (EMERG entries), the G-TS reader dead (fault or SError), the dead-man latched, or the
 *                    cluster itself faulted
 *   bias-negative    a negative test bias would hide heat from the guard
 *   p-cluster        the P cluster, unless the A2 rule (cpuperf_p_raise_allowed) allows it
 *   convention       the boot-time PSC/clock convention check did not pass
 *   adt-table        the ADT p-state table of the cluster differs from the compiled one (a missing table is only noted)
 * A raise keeps the guard armed: the cluster's ceiling becomes max(CPUPERF_CEIL_IDX, idx) so the NORMAL cap lets the index stand, the
 * CTRL cap (the smooth walked cap at a 106 C target, cpuperf_guard.h) and the EMERG cap (fast steps from 110 C) are untouched, and the policy's target moves with it, so a trip lowers the cluster
 * through the ordinary applier and the recovery to NORMAL re-asserts the target. The cluster joins the dead-man mask while above its
 * boot index. */
#ifndef CPUPERF_RAISE_H
#define CPUPERF_RAISE_H

#include "types.h"
#include "cpuperf_guard.h"
#include "cpuperf_policy.h"
#include "cpuperf_svc.h"
#include "soc/t6050/cpuperf_t6050.h"

#define CPUPERF_BIAS_MAX_MC 100000 /* `cpuperf bias` takes -100000 .. 100000 */
#define CPUPERF_RAISE_SPIN_US 2000u /* bounded wait for the store to leave BUSY (a command may wait; the launch's design bound is 400 us) */
#define CPUPERF_RAISE_SPIN_MAX 100000u /* software bound on the polls, in case the clock does not advance */

enum cpuperf_raise_why {
    CRW_OK,
    CRW_BAD_CLUSTER,
    CRW_BAD_IDX,
    CRW_NO_WRITE_BUILD,
    CRW_PSC_BUSY,
    CRW_PSC_CONVENTION,
    CRW_PENDING,
    CRW_NOT_ARMED,
    CRW_NOT_NORMAL,
    CRW_NO_FRESH,
    CRW_TRIP,
    CRW_BIAS_NEG,
    CRW_P_CLUSTER,
    CRW_CONVENTION,
    CRW_ADT_TABLE,
    CRW_STORE, /* psc_begin did not write after the check passed (BUSY at the store, refused, range, convention) */
    CRW_APSC_SAME, /* `cpuperf apsc`: bit 23 already has the requested value */
    CRW_NOT_LATCHED, /* `cpuperf unlatch`: the guard is not latched */
    CRW_TOO_HOT,     /* `cpuperf unlatch`: t_eff is not below the control target (ctrl_mc) */
    CRW_CPPC,        /* `cpuperf raise`: the CPPC applier owns the PSC (the guest's requests decide); a manual store would fight it */
};

/* "ok", "bad-cluster", "bad-idx", "no-write-build", "psc-busy", "psc-convention", "pending", "not-armed", "not-normal",
 * "no-fresh-data", "trip-state", "bias-negative", "p-cluster", "convention", "adt-table", "store-refused"; anything else "?". */
const char *cpuperf_raise_why_str(enum cpuperf_raise_why w);

/* What the caller knows, as plain values (cpuperf_raise_state_of fills it from the live objects). */
struct cpuperf_raise_state {
    bool write_build, svc_owner, owned, convention_ok, p_raise_allowed, deadman_latched, cluster_fault, cluster_pending, cppc_active;
    int adt_table; /* 1 the ADT table matches, 0 it could not be read (noted, not refused), -1 it differs (refused) */
    bool have_gts; /* the guard's input is G-TS */
    enum guard_mode mode;
    bool latched;  /* the guard latched (hard_entries reached hard_latch) */
    u32 bad_mask;  /* the guard's last round: sensors missing, stale or implausible */
    s32 t_eff_mc;  /* the guard's last effective temperature, INT32_MAX for a bad round */
    u32 gts_state, gts_why, gts_fresh_mask; /* tsens_gts.h: enum gts_state, enum gts_why, bit c = cluster c fresh */
    s32 bias_mc;
};

struct cpuperf_raise_plan {
    u8 cur_idx;    /* the index the PSC word holds now */
    bool raising;  /* idx above cur_idx */
    bool noop;     /* idx == cur_idx: nothing to store */
    u8 new_ceil;   /* the cluster's guard ceiling after the request: max(CPUPERF_CEIL_IDX, idx), clamped to the table */
};

/* The pure decision: the refusal rules above. d NULL, cl >= ncl or idx >= d->nstates are refusals too. psc is the word read just
 * before. *plan is filled whenever the result is CRW_OK. */
enum cpuperf_raise_why cpuperf_raise_check(const struct cpuperf_cluster_desc *d, u32 cl, u32 ncl, u32 idx, u64 psc,
                                           const struct cpuperf_raise_state *st, struct cpuperf_raise_plan *plan);

/* The guard rules of a raise from "not-armed" to "adt-table" above, in that order (CRW_OK when all hold); also the gate of `cpuperf apsc off`. */
enum cpuperf_raise_why cpuperf_raise_gate(const struct cpuperf_cluster_desc *d, const struct cpuperf_raise_state *st);

/* `cpuperf apsc <cluster> off|on` (PSC bit 23, the APSC-disable bit, as macOS enableAPSC(false/true); bit 22 and everything else is kept): the
 * checks, pure. bad-cluster, no-write-build, psc-busy, psc-convention, pending, then apsc-unchanged (bit 23 already as asked), then for OFF only
 * the raise gate (armed, NORMAL, fresh data, no trip state, no negative bias, P-cluster rule, convention, ADT table). ON is the boot state and is
 * never refused for guard reasons. `cpuperf raise` keeps bit 23 as this command left it (psc_compose keeps every bit but [4:0] and SET). */
enum cpuperf_raise_why cpuperf_apsc_check(const struct cpuperf_cluster_desc *d, u32 cl, u32 ncl, bool disable, u64 psc,
                                          const struct cpuperf_raise_state *st);

/* `cpuperf unlatch`: clears the guard's latch (struct guard_state latched and hard_entries) after a latch that real heat did not earn. Pure check,
 * in this order: not-armed (no hand-over, or DISARMED), not-latched (nothing to clear), no-fresh-data (the last round was not fresh G-TS data on all
 * three clusters, bad mask or t_eff bad), trip-state (G-TS reader dead, dead-man latched: those are not cleared here), too-hot (t_eff not below
 * ctrl_mc). Clearing it does not change the mode: EMERG still needs its clear rounds, CTRL then returns to NORMAL as usual. */
enum cpuperf_raise_why cpuperf_unlatch_check(const struct cpuperf_raise_state *st, s32 ctrl_mc);

/* [4:0] - 2 of a PSC word when inside [2, nstates + 1] (BUSY is not looked at: the caller shows the word too), else
 * CPUPERF_IDX_UNKNOWN. d NULL: unknown. */
u8 cpuperf_psc_idx(const struct cpuperf_cluster_desc *d, u64 psc);
/* The table speed of idx in MHz (khz / 1000); 0 for an unknown or out-of-table index or d NULL. */
u32 cpuperf_idx_mhz(const struct cpuperf_cluster_desc *d, u32 idx);

/* A test bias in milli-C: true and *out set when mc is within +-CPUPERF_BIAS_MAX_MC. */
bool cpuperf_bias_valid(s64 mc, s32 *out);

/* Fills *st from the live objects (no PSC access). adt_table as in the struct. */
void cpuperf_raise_state_of(struct cpuperf_raise_state *st, const struct cpuperf_svc *s, u32 cl, int adt_table);

/* Line sink: one call per line, no trailing newline. */
struct cpuperf_raise_io {
    void (*say)(void *ctx, const char *line);
    u64 (*now_us)(void *ctx); /* may be NULL: no wait for the store to settle beyond one check */
    void *ctx;
};

/* The command on the main core, in the order: read the word; cpuperf_raise_check (a refusal prints `cpuperf: raise c<k> refused <why>
 * ... (no store)` and returns -1); an unchanged index prints `already at` and returns 0; else print `cpuperf: raise c<k> psc 0x<old> ->
 * 0x<new> (idx <a> -> <b>, <MHz> MHz)`, ONE psc_begin (the store), move the policy and the guard ceiling to the new index (so the
 * applier agrees with it), wait until the word leaves BUSY or CPUPERF_RAISE_SPIN_US, then read back and print `cpuperf: raise c<k>
 * readback psc 0x<word> idx <n> (<MHz> MHz)`. Returns 0 when the store was issued (a readback that differs from the request is
 * reported, the applier's check then decides), -1 for a refusal. The caller (the host of the guard) must call this on the core that
 * calls cpuperf_svc_poll, outside of it. */
int cpuperf_raise_exec(struct cpuperf_svc *s, u32 cl, u32 idx, int adt_table, const struct cpuperf_raise_io *io);

/* The APSC command: read the word, check, print `cpuperf: apsc c<k> psc 0x<old> -> 0x<new> (APSC off|on, bit 23 set|clear)`, ONE store of the
 * word with bit 23 changed (through the policy's io: allowlisted PSC word only), wait for bit 7 (APSC busy) and bit 31 to clear (bounded), print the
 * read-back. 0: stored or already as asked; -1: refused (no store). */
int cpuperf_apsc_exec(struct cpuperf_svc *s, u32 cl, bool disable, int adt_table, const struct cpuperf_raise_io *io);

/* `cpuperf unlatch`: check (above), print what it saw, clear the latch, print the result. 0 cleared, -1 refused (nothing changed). */
int cpuperf_unlatch_exec(struct cpuperf_svc *s, const struct cpuperf_raise_io *io);

#endif
