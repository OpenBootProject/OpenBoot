/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* cpuperf status page: the EL2 state of the SMC readout, the thermal guard and the PSC applier, published under a
 * seqlock for the read-only `cpuperf` monitor command (design D§5.6; ). The debug core reads it like the
 * other status pages: retry while seq is odd or changed across the copy. ABI only: types.h and smc_engine.h (for
 * struct smc_engine_ctr), no code.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers),
 * later a native Windows driver.
 *
 * Writers: only the current owner (cpuperf_svc.h owner: the boot core until the hand-over, then the runtime host: the
 * service core, or in a tick-host image the vCPU that holds the step lock, cpuperf_tick.h).
 * cpuperf_status_publish (cpuperf_svc.c) writes every field except the boot fields build_flags, smc_fail_step,
 * smc_shmem, smc_src, convention_ok, convention_mhz and policy_why, which the boot owner fills before the hand-over; it sets
 * smc_state only to CPUPERF_SMC_DEAD (when the engine is dead) and otherwise leaves it as the boot owner wrote it.
 * svc_hb_ms (the host's last publish) is stored single-copy atomic; the dead-man no longer reads it (design.md 26.3: it
 * watches struct cpuperf_svc round_ok_ms). */
#ifndef CPUPERF_STATUS_H
#define CPUPERF_STATUS_H

#include "types.h"
#include "smc_engine.h"

#define CPUPERF_STATUS_VERSION 13 /* v2 (plan BS-5): smc_src appended; smc_fail_step, smc_shmem and smc_other_ep re-defined below;
                                  * v3 (plan BU4-3): the G-TS fields appended; v4: bias, last trip, per-cluster idx and MHz appended;
                                  * v5 (native CPU control): the CPPC applier and the guest's CPPC registers appended;
                                  * v6: the _OSC trace words and the per-register CPPC access counts appended;
                                  * v7: ca_hwlim appended (raises the SoC accepted but holds below TGT);
                                  * v8: the fan controller (fanctl.h) appended;
                                  * v9: fan_why, fan_polls appended;
                                  * v10: the real fan mode registers and the emergency override flag (fanctl.h) appended (v10 was the zETM feed state; removed 2026-11-14)
                                  * v11: the per-CPU CPPC arrays hold CPUPERF_STATUS_CPUS = 18 entries (were 16), every later field moved;
                                  * v12: bias_ms and trip_ms appended (the guard's reaction clock, all-cores plan T5)
                                  * v13 (maintainer 2026-11-15, the smooth controller): the guard's control target, error, per-cluster
                                  * controller caps (pcap), integrators and the critical clock appended; fan_emg became the early
                                  * override flag (the same slot, renamed) */

#define CPUPERF_STATUS_CPUS 18u /* the per-CPU CPPC arrays; el2_cppc.c asserts it equals CPPC_MAX_CPUS */

/* build_flags (D§5.6) */
#define CPUPERF_BF_GUARD (1u << 0)
#define CPUPERF_BF_PSC_WRITE (1u << 1)
#define CPUPERF_BF_SMC_INIT_PROBE (1u << 2)
#define CPUPERF_BF_SMC_KEY_PROBE (1u << 3)
#define CPUPERF_BF_HWPROBE (1u << 4)
#define CPUPERF_BF_TICK_HOST (1u << 5) /* design.md 26.6: the runtime runs on the per-vCPU tick, not on a service core */
#define CPUPERF_BF_CPPC (1u << 7)      /* native CPU frequency control: the CPPC applier drives the PSC (CPUPERF_CPPC=1) */
#define CPUPERF_BF_FANS (1u << 8)      /* the EL2 fan controller is in the image (CPUPERF_FANS=1) */
#define CPUPERF_BF_SMC_POKE (1u << 9)  /* the read-only SMC diagnostic `cpuperf smc read` is in the image (CPUPERF_SMC_POKE=1) */
#define CPUPERF_BF_TSENS (1u << 6)     /* plan BU4-3 (its "bit 5" was taken by B8-TICK): the guard input is G-TS (CPUPERF_TSENS=1) */


/* smc_state (D§5.6) */
enum { CPUPERF_SMC_OFF = 0, CPUPERF_SMC_INIT_OK = 1, CPUPERF_SMC_INIT_FAIL = 2, CPUPERF_SMC_DEAD = 3 };

/* convention_ok: 0 the check did not run, 1 ok, else the check that failed (cpuperf_t6050.h
 * CPUPERF_CONV_*); convention_mhz is the measured MHz on OK and FREQ and 0 otherwise. */
enum {
    CPUPERF_CONVST_NONE = 0,
    CPUPERF_CONVST_OK = 1,
    CPUPERF_CONVST_BUSY = 2,
    CPUPERF_CONVST_INDEX = 3,
    CPUPERF_CONVST_FREQ = 4,
    CPUPERF_CONVST_CLOCK = 5,
};

#define CPUPERF_ST_MC_UNKNOWN INT32_MIN    /* sensor_mc, fan_rpm_m: no value this round */
#define CPUPERF_ST_AGE_UNKNOWN 0xffffffffu /* sensor_age_ms: no value this round */

struct cpuperf_status { /* in the EL2 image; seqlock like el2_vcpu_sum (dbg_mon.c:675-679) */
    u32 seq, version;
    u32 build_flags; /* bit0 GUARD, bit1 PSC_WRITE, bit2 SMC_INIT_PROBE, bit3 SMC_KEY_PROBE, bit4 HWPROBE */
    u32 owner;       /* 0 boot, 1 runtime host (the service core, or the vCPU ticks with CPUPERF_BF_TICK_HOST) */
    u32 smc_state;   /* 0 off, 1 init ok, 2 init fail, 3 dead */
    u32 smc_fail_step; /* enum smc_sess_why of smc_session.h (0 ok .. 9 window); meaningful with smc_state INIT_FAIL */
    u64 smc_shmem;     /* the SMC session window (the refused one for why WINDOW), 0 when there is none */
    struct smc_engine_ctr smc; /* section 5.1.2 */
    u32 guard_mode, guard_bad_mask, guard_hard_entries, guard_latched;
    s32 t_eff_mc;
    s32 sensor_mc[8]; /* SMC sensor key i; with CPUPERF_BF_TSENS slots 0..2 = G-TS MACC0, MACC1, PACC and slots 3..7 = keys 0..4 */
    u32 sensor_age_ms[8];
    s32 fan_rpm_m[2]; /* F0Ac, F1Ac in milli-rpm; INT32_MIN unknown */
    u8 cap[4], target[4];
    u64 psc_last[4];
    u32 psc_writes[4], psc_busy[4], psc_reassert[4], psc_fault[4], would_write;
    u32 convention_ok, convention_mhz; /* convention_ok: CPUPERF_CONVST_* */
    u32 deadman;
    u64 svc_hb_ms;
    /* additions, at the end */
    u32 smc_other_ep; /* transport messages for another endpoint (smc_xport_mbox.h other_ep) */
    u32 policy_why;   /* enum cpuperf_why of the launch (boot field) */
    /* plan BS-5 addition (version 2), at the end */
    u32 smc_src;      /* enum smc_sess_src of smc_session.h: 0 none, 1 adopted trackpad AFE session, 2 own recipe (boot field) */
    /* plan BU4-3 addition (version 3), at the end: the last G-TS round the host consumed (tsens_gts.h); 0 without CPUPERF_TSENS */
    u32 gts_state;      /* enum gts_state: 0 idle, 1 reading, 2 dead */
    u32 gts_rounds;     /* tsens_gts_pub round: rounds the reading core published (DEAD periods included) */
    u32 gts_fresh_mask; /* bit c: cluster c fresh by G3b */
    u32 gts_why;        /* enum gts_why: 0 none, 1 fault, 2 serror */
    u64 gts_dead_pa;    /* the load that faulted, 0 none */
    /* version 4, at the end: `cpuperf bias`, the last trip, and what psc_last means as an index and a speed */
    s32 bias_mc;        /* the TEST ONLY bias added to every guard sample (cpuperf_svc.h bias_mc); 0 normally */
    u32 trip_mode;      /* enum guard_mode of the last entry into CTRL or EMERG, 0 none */
    u32 trip_round;     /* guard evaluations completed when it happened (cpuperf_svc.h evals) */
    s32 trip_t_mc;      /* t_eff then (INT32_MAX: a bad round) */
    u8 psc_idx[4];      /* psc_last[i] [4:0] - 2 when idle-valid and inside the cluster's table, 0xff otherwise (BUSY, unknown, out of range) */
    u32 psc_mhz[4];     /* the table speed of psc_idx[i] in MHz (cpuperf_t6050.c, the ADT table), 0 when psc_idx is 0xff */
    /* version 5: the CPPC applier (cpuperf_policy.h struct cpuperf_ca_state) per cluster, and the guest's CPPC registers. All zero /
     * 0xff without CPUPERF_BF_CPPC. */
    u8 ca_req[4];       /* the guest's request as an idx (max over the cluster's enabled CPUs, clamped to Highest), 0xff none */
    u8 ca_want[4];      /* the wanted idx after the guard and the not-taken cap, 0xff none */
    u8 ca_cap[4];       /* the not-taken cap, 0xff none */
    u8 ca_cur[4];       /* the idx the DVFS status shows (CUR), 0xff outside the table */
    u8 ca_state[4];     /* bit0 a store is being verified, bit1 re-sync due, bit2 dead (only dropped to 0), bit3 hw-limited now (v7) */
    u8 ca_pad[4];
    u32 ca_cur_mhz[4], ca_req_mhz[4];
    u32 ca_taken[4], ca_refused[4], ca_stores[4], ca_lowers[4], ca_raises[4], ca_parks[4], ca_noop[4];
    u64 ca_status[4];   /* the DVFS status word (block + 0x50 = PSC word + 0x30) at the last step: TGT 4:0, CUR 9:5, busy 31 */
    u32 ev_lost;
    u32 cppc_present;   /* 1: the window is live and cppc_* below are valid */
    u32 cppc_ncpu;
    u32 cppc_reads, cppc_writes, cppc_bad_access, cppc_ro_writes, cppc_retry;
    u32 cppc_guaranteed[4]; /* MHz, per cluster */
    u8 cppc_cluster[CPUPERF_STATUS_CPUS];
    u32 cppc_desired[CPUPERF_STATUS_CPUS], cppc_min[CPUPERF_STATUS_CPUS], cppc_max[CPUPERF_STATUS_CPUS];
    u32 cppc_flags[CPUPERF_STATUS_CPUS]; /* bit0 ENABLE, bit1 PERF_LIMITED desired, bit2 PERF_LIMITED minimum */
    /* version 6: cppc_model.h struct cppc_acct. The \_SB._OSC trace words (last value written to each, accepted accesses) and the accepted
     * reads / writes per CPPC register slot (CPPC_ACCT_*), summed over the CPUs. Zero without CPUPERF_BF_CPPC. */
    u32 cppc_osc_n, cppc_osc_w[4];
    u32 cppc_reg_rd[10], cppc_reg_wr[10];
    /* version 7: per cluster, requests the hardware accepted (TGT moved) but settled below (CUR < TGT, not busy): native thermal / power
     * limiting, counted apart from ca_refused. ca_state bit3: hw-limited now. ca_cap is only live until its back-off ends. */
    u32 ca_hwlim[4];
    /* version 8: the fan controller (fanctl.h). fan_state 0 (enum fan_state FAN_ST_OFF) in a build without CPUPERF_FANS; all milli-RPM, INT32_MIN unknown. */
    u32 fan_state, fan_mode, fan_manual_mask, fan_present_mask; /* fan_mode: enum fan_mode in force; masks: bit i = fan i */
    s32 fan_t_mc;       /* the temperature of the last decision, INT32_MAX none */
    u32 fan_max_now;    /* the last decision was forced to Mx (>= 105 C, guard EMERG, MAX mode, or no temperature) */
    s32 fan_ac_m[2], fan_tg_m[2], fan_want_m[2], fan_mn_m[2], fan_mx_m[2];
    u32 fan_writes, fan_reads, fan_errs, fan_rb_bad;
    /* version 9: why the controller sends nothing (enum fan_why of fanctl.h) and how often the host polled it; valid with CPUPERF_BF_FANS */
    u32 fan_why, fan_polls;
    /* version 10: the real F<n>md read once a cycle (raw, INT32_MIN unknown) and the early override (fanctl.h struct fan_early; 1 = engaged, md=1 by us).
     * Valid with CPUPERF_BF_FANS. */
    s32 fan_md[2];
    u32 fan_emg; /* v13: the early override engaged flag (was the emergency flag; same slot) */
    /* version 12: the guard's reaction clock (cpuperf_svc.h bias_ms / trip_ms, ms of the guard's clock); 0 unset. `cpuperf` prints reaction=<trip - bias>. */
    u32 pad_v12;
    u64 bias_ms, trip_ms;
    /* version 13: the smooth controller (cpuperf_guard.h), appended; valid in every build. guard_err_mc/guard_crit_ms are
     * CPUPERF_ST_MC_UNKNOWN / 0 on a bad round or outside the controller. */
    s32 guard_target_mc;  /* the control target (cfg ctrl_mc) */
    s32 guard_err_mc;     /* t_eff - guard_target_mc (the controller error); unknown on a bad round */
    u8 guard_pcap[4];     /* the per-cluster controller caps (GUARD_CAP_NONE outside CTRL/EMERG) */
    u8 guard_pbase[4];    /* the no-loss reference per cluster (the ceiling) */
    s32 guard_i_midx[4];  /* the PI integrators, milli-idx */
    u32 guard_crit_ms;    /* how long t_eff sat at/above crit_mc now (0 none); 0xffffffff once the critical took the caps to min */
    u32 pad_v13;
};

#endif
