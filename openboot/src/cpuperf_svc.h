/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Service-core scheduler of the SMC sensor readout, the thermal guard and the PSC applier, and the publisher of the
 * status page (design D§5.2, D§5.3.4, D§5.5, D§5.6). Pure: types.h and the cpuperf/SMC
 * headers only; reads no clock (now_ms is an argument, the engine has its transport clock), touches no MMIO of its own
 * (SMC words go through the engine's transport, PSC words through the policy's struct psc_io), no printf, no floating
 * point. Cross-core order uses __atomic builtins only.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers),
 * later a native Windows driver.
 *
 * One cpuperf_svc_poll does at most, in this order: one smc_eng_pump; one smc_eng_submit or one smc_eng_poll for the
 * current key of the round; one guard evaluation when CPUPERF_EVAL_MS has passed since the last one (with the last
 * samples, not a new sensor round); one cpuperf_runtime_step (one psc_begin or one psc_check); the heartbeat and the
 * publish of the page. No spin, no wait (stream C's input timing).
 * The caller is the runtime host: the service core (svc host) or, in a tick-host image, the vCPU that holds the step lock
 * of cpuperf_tick.h (design.md section 26); the dead-man watches round_ok_ms, the clock of the last completed round.
 *
 * Rounds: a round starts when the previous one started CPUPERF_SAMPLE_MS ago (the first at the first poll after the
 * hand-over) and reads the sensor keys one after the other, then, every CPUPERF_SLOW_EVERY rounds (round 0 included),
 * the slow keys (fans, power). A round completing is bookkeeping only (the round count, the dead-man's heartbeat):
 * the guard itself evaluates on the CPUPERF_EVAL_MS cadence with the last samples and their real timestamps
 * (freshness ages them out); one sensor round is no longer one guard evaluation. Slow keys never reach the guard. A key whose read fails, times out or does not decode leaves its sample present = false for that
 * round. A round still open CPUPERF_SAMPLE_MS after its start (mailbox full, no free ID) is closed with every key not
 * yet read missing. A dead engine (or none) marks every sample missing and closes the round; a blind guard holds the
 * last good controlled state (cpuperf_guard.h: bad data never manufactures an emergency), and a host that completes no
 * rounds at all is the dead-man's. Only keys of 1 to 4 bytes are read (reply VALUE); a key that would need the SMC
 * shmem is never sent and stays missing.
 *
 * Thresholds and the round period are design values (D§5.2, D§5.3.3), not Apple facts; the T6050 sensor table is
 * empty until hardware gate H2 names a key (UNRESOLVED U-B1), so on hardware the guard cannot arm yet. */
#ifndef CPUPERF_SVC_H
#define CPUPERF_SVC_H

#include "types.h"
#include "cpuperf_guard.h"
#include "cpuperf_policy.h"
#include "cpuperf_psc.h"
#include "cpuperf_status.h"
#include "soc/t6050/cpuperf_t6050.h"
#include "smc_engine.h"
#include "tsens_gts.h"

struct fanctl; /* fanctl.h, CPUPERF_FANS=1 images */
struct smcpoke; /* smcpoke.h, CPUPERF_SMC_POKE=1 images */
struct smct; /* smc_telem.h, SMC_TELEM=1 images */

#define CPUPERF_SAMPLE_MS 1000u
#define CPUPERF_EVAL_MS 200u /* the guard evaluates at most this often, with the last samples (owner review
                              * 2026-11-15: the 500/200 ms controller rates must be real time, not 1 Hz) */
#define CPUPERF_SLOW_EVERY 10u /* fan and power keys once per 10 rounds; never feed the guard */
#define CPUPERF_SVC_MAX_SLOW 8u
#define CPUPERF_SVC_IDLE 0xffffffffu /* round_i between rounds */
/* plan BU4-3: a G-TS reader that published no new round for more than this counts as a round with every cluster missing (a hung
 * reading core cannot leave an armed guard blind). Design value, 3 missed rounds. */
#define CPUPERF_GTS_SILENT_MS (3u * GTS_ROUND_MS)

enum { CPUPERF_OWNER_BOOT = 0, CPUPERF_OWNER_SVC = 1 };

struct cpuperf_svc {
    struct smc_engine *eng;
    struct cpuperf_policy *pol;
    struct guard_state gs;
    struct guard_cfg gc;
    const struct cpuperf_sensor *sens;
    u32 nsens;
    const struct cpuperf_sensor *slow;
    u32 nslow;
    struct guard_sample samples[GUARD_MAX_SENSORS];
    u32 round_i;                       /* key of the open round (sensors, then slow keys); CPUPERF_SVC_IDLE between rounds */
    u64 round_start_ms, last_round_ms; /* start of the open round; start of the most recent round */
    s8 inflight_id;                    /* engine ID of the key in flight, -1 none */
    u16 orphan_mask;                   /* IDs the round deadline gave up on: polled one per poll until the engine frees them */
    u32 rounds;                        /* completed rounds = guard_step calls */
    u32 owner;                         /* CPUPERF_OWNER_*; only through __atomic (acquire load, release store) */
    u64 round_ok_ms;                   /* clock of the last completed round, or of the hand-over: the dead-man's heartbeat
                                        * (design.md 26.3); only through __atomic, RELAXED (rule R3, cpuperf_policy.h) */
    struct cpuperf_status *page;
    /* beyond the plan's field list (rulings) */
    s32 slow_mc[CPUPERF_SVC_MAX_SLOW]; /* last value of each slow key, CPUPERF_ST_MC_UNKNOWN when its read failed */
    const u32 *other_ep;               /* optional transport counter for smc_other_ep (set by the caller after init) */
    const struct psc_io *psc_inner;    /* the policy's PSC io before init put the recorder in front of it */
    struct psc_io psc_rec;             /* pass-through that keeps the last word read per cluster for psc_last */
    u64 psc_last[CPUPERF_POL_MAX_CLUSTERS];
    /* plan BU4-3 (task B8-GUARD): the guard input from the cluster temperature sensors (G-TS, tsens_gts.h). Set by the caller
     * after init (as other_ep). NULL: the SMC sensor keys feed the guard, as before. Not NULL: each poll first consumes a new
     * published round and steps the guard on its three cluster samples (out[] order MACC0, MACC1, PACC); the SMC key round still
     * runs, its values reach the page (sensor slots 3..7) but never the guard. */
    const struct tsens_gts_pub *gts;
    u32 gts_round;                          /* the last round consumed (tsens_gts_pub round), 0 none */
    u32 key_rounds;                         /* completed SMC key rounds (= rounds when gts is NULL) */
    u64 gts_ok_ms;                          /* clock of the last consumed or silent G-TS round */
    bool gts_started;                       /* gts_ok_ms holds the first poll's clock */
    u32 gts_silent;                         /* all-missing guard rounds of a silent reader */
    struct guard_sample gts_in[GTS_NCLUSTER]; /* the guard's input in gts mode: the last consumed (or silent) round */
    struct tsens_gts_info gts_info;         /* status fields published with the last consumed round */
    /* `cpuperf bias` / `cpuperf raise` (CPUPERF_RAISE images; main core only, the same core that hosts the guard in a probe image).
     * bias_mc is TEST ONLY: added to every present guard sample before guard_step (guard_bias_samples); it lives in this struct, which
     * cpuperf_svc_init zeroes and cpuperf_svc_handover clears, so no reboot and no hand-over inherits it. trip_*: the last guard entry
     * into CTRL or EMERG (trip_mode 0 none; trip_round = the guard round count then; trip_t_mc = t_eff then). */
    s32 bias_mc;
    /* CPUPERF_RAISE=1: called at the top of every poll that runs (owner = SVC), on the host's core, before the guard's step: serves the debug core's guard requests
     * (cpuperf_greq.h) while the main core serves no mailbox command. Set by the caller after init. NULL: none. */
    void (*pre_poll)(struct cpuperf_svc *s);
    u32 trip_mode, trip_round;
    s32 trip_t_mc;
    /* all-cores plan T5: the guard's reaction time. bias_ms is the clock of the first guard round that saw the current nonzero bias (bias_stamp_mc is the bias it was stamped for, so
     * a later round of the same bias does not restamp it), trip_ms the clock of the latest entry into CTRL or EMERG; cpuperf_reaction_ms (el2_lat.h) subtracts them. */
    s32 bias_stamp_mc;
    u64 bias_ms, trip_ms;
    /* The controller cap steps (one record per guard evaluation that moved a pcap; the controller spaces them 200 ms-1 s apart): the
     * last 8, index pstep_n % 8; pstep_n is atomic (release), the host core fills the record first; cpuperf_boot prints them
     * (guard_notes). 0xff in from: the step entered the controller. mode: enum guard_mode of the step. round = the evaluation. */
    u32 pstep_n;
    struct { s32 t_mc; u32 round; u8 mode; u8 from[3], to[3]; } pstep[8];
    /* The guard evaluation clock (owner review 2026-11-15): evals counts the evaluations, eval_ms is the last one's clock.
     * The transition ring records EVERY mode change (entries and exits), index trans_n % 8; cpuperf_boot prints it. */
    u32 evals;
    u64 eval_ms;
    u32 trans_n;
    struct { u32 from, to; s32 t_mc; u32 eval; } trans[8];
    /* CPUPERF_FANS=1: the fan controller (fanctl.h); set by the caller after init, polled after the key round with the guard's t_eff. NULL: none. */
    struct fanctl *fans;
    /* CPUPERF_SMC_POKE=1: the read-only SMC diagnostic (smcpoke.h), polled after the fan controller. NULL: none. */
    struct smcpoke *poke;
    /* SMC_TELEM=1: the read-only telemetry sampler (smc_telem.h), polled last, only while no other engine request is in flight. NULL: none. */
    struct smct *telem;
};

/* Zeroes s and stores the parameters. gs NULL: guard_init(gc) (DISARMED); gc NULL: an all-zero cfg, which
 * guard_cfg_valid rejects (a guard that never arms, or goes EMERG when gs is already armed). A sensor table with
 * nsens > GUARD_MAX_SENSORS, or sens NULL with nsens > 0, is stored as no sensor (an armed guard then goes blind and
 * fails safe); a slow table with nslow > CPUPERF_SVC_MAX_SLOW or slow NULL is stored as no slow key. When pol has
 * a psc_io, init puts a pass-through recorder in front of it (pol->io = &s->psc_rec): every access still reaches the
 * same rd64/wr64 once, the recorder only keeps the last word read for the page. owner = CPUPERF_OWNER_BOOT, no
 * round open, every sample missing, every slow value unknown. Writes nothing to page. */
/* Pure decode of one guard sensor reply, shared by the service round and the boot arming rounds.
 * D§16 V2: macOS stores a zero-length reply as 0; a length that differs from the sensor size is a missing sample
 * (hot), never a value. */
bool cpuperf_sensor_decode(const struct cpuperf_sensor *k, u64 reply, s32 *mc);

void cpuperf_svc_init(struct cpuperf_svc *s, struct smc_engine *eng, struct cpuperf_policy *pol,
                      const struct guard_state *gs, const struct guard_cfg *gc, const struct cpuperf_sensor *sens,
                      u32 nsens, const struct cpuperf_sensor *slow, u32 nslow, struct cpuperf_status *page);

/* Boot core, last step of the boot sequence: round_ok_ms = now_ms (relaxed; the dead-man's first window starts here, design.md
 * 26.3), then release-store owner = CPUPERF_OWNER_SVC. Everything the boot core wrote into s, the engine, the policy and the
 * page before this call is visible to the runtime host's next poll (the service core, or the vCPU holding the step lock). */
void cpuperf_svc_handover(struct cpuperf_svc *s, u64 now_ms);

/* The same, only when the runtime host is present (T13 fix 2, F1; cpuperf_host_running): without one owner stays
 * CPUPERF_OWNER_BOOT, as on the disarmed path, and nothing is stored. Returns whether it handed over. */
bool cpuperf_svc_handover_if(struct cpuperf_svc *s, bool host_present, u64 now_ms);

/* The runtime host, one call per step: the service core once per input_poll_once (svc host), or cpuperf_tick_step under its
 * try-lock (tick host, cpuperf_tick.h). Acquire-load of owner; nothing at all unless CPUPERF_OWNER_SVC. Each completed round
 * (a guard_step) stores round_ok_ms = now_ms (relaxed), the dead-man's heartbeat in both hosts.
 * With gts set (plan BU4-3) the poll first tries one tsens_gts_consume: a new round is one guard_step on its three samples
 * (a sample stamped after now_ms counts at now_ms: the reading core may have stamped it after this host read its clock); no new
 * round for more than CPUPERF_GTS_SILENT_MS (or a clock that went back) is one guard_step with all three missing. Only these
 * guard steps are rounds and stamp the heartbeat; the SMC key round then only refreshes the page. At most one guard_step per poll
 * in both modes. */
void cpuperf_svc_poll(struct cpuperf_svc *s, u64 now_ms);

/* seq odd (release), fields, seq even (release). Called by cpuperf_svc_poll with s->page; a caller-owned page is
 * written only by its current owner. NULL page or s: nothing. */
void cpuperf_status_publish(struct cpuperf_status *page, const struct cpuperf_svc *s, u64 now_ms);

/* The deferred console notes of the guard (owner review 2026-11-15): every mode transition (entries and exits) and
 * every controller step, drained by whoever ran the step (the svc hook, the probe tick, the vCPU tick after a RAN
 * step). say(ctx, line) prints one line (printf on hardware; snprintf only here); *trans_said and *step_said are the
 * caller's cursors. Prints at most 8 lines per call; returns the count. Pure apart from the say callback. */
typedef void (*guard_note_say)(void *ctx, const char *line);
u32 cpuperf_guard_notes(const struct cpuperf_svc *s, u32 *trans_said, u32 *step_said, guard_note_say say, void *ctx);

#endif
