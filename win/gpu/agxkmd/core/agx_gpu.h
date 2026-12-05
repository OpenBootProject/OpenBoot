/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* S3 of the driver-night refactor: the device state of one AGX GPU, split out of the EL2 monitor's struct agx_fwboot (openboot/src/agx_fwboot.h).
 * Everything here is what the portable core (agx_bringup, agx_chan, agx_render, agx_fwring, ...) operates on and what a driver keeps per adapter;
 * the monitor keeps its own state (command state, stick files, verdict buffers, restart bookkeeping) around it in struct agx_fwboot and reaches
 * these fields as s->g.<field>. The field set, order and meaning are exactly the device part of the old struct agx_fwboot: nothing was added. */
#ifndef AGX_GPU_H
#define AGX_GPU_H

#include "agx_bringup.h"
#include "agx_fwring.h"
#include "agx_submit.h"
#include "agx_render.h"
#include "agx_dvfs.h"
#include "agx_kicklat.h"
#include "agx_perfmon.h"
#include "agx_gpufloor.h"
#include "agx_jobsnap.h"
#include "agx_umag.h"

/* User contexts 1..AGX_GPU_UCTX_N (g->uctx[]). A build parameter because it sizes struct agx_gpu: every object that includes this header must see the same value.
 * Default 20 (the drivers; 3 in the monitor's `agxfw nop 0x10000000 | id` image); the monitor's AGX_MULTI=1 image (`agxfw render 20 <test>`, task F) passes 8 to every object
 * (openboot/Makefile, tests/agx_el2_host/Makefile). */
#ifndef AGX_GPU_UCTX_N
#define AGX_GPU_UCTX_N 31u /* the Windows drivers (no -D): one user context per render slot, AGX_RND_S6_SLOTS = 31 (pool-001; 20 in the contexts task); the monitor's objects pass 3 or 8 explicitly (openboot/Makefile) */
#endif

/* The inputs of the bring-up (S5): the ADT-derived GPU/ASC addresses and the switches that become fw.params / ksm / bringup fields in agx_gpu_setup. Moved from the
 * monitor's struct agx_fwboot_in unchanged; budget_us and fw_snap_* are read by the monitor only (the core ignores them). */
struct agx_gpu_in {
    uint64_t gfx_base, gfx_len, asc_base; /* the GPU window and the gfx-ASC core block inside it */
    uint64_t handoff_pa, handoff_size;    /* /arm-io/sgx gfx-handoff-base / -size */
    uint64_t shl2_pa, shl2_size;          /* gfx-shared-l2-region-base / -size */
    uint64_t fwroot_pa;                   /* gfx-shared-region-base (0 = not read back) */
    uint64_t regwin_fwva;                 /* 0 = none: the ladder stops at fw-regwin */
    uint32_t rtkit_buf_flags;             /* 0 = RTKit buffer requests stay unanswered */
    _Bool shl2_write_ok;
    _Bool pio_regions;                    /* also supply and map the other PIO regions (struct agx_bringup.pio_regions) */
    _Bool ksm_cs_user;                    /* struct agx_ksm.cs_user */
    _Bool ksm_gen_layout;                 /* struct agx_ksm.gen_layout: generated store-kernel layout at our own VAs (agxfw boot 64) */
    _Bool ksm_gen_valloc;                 /* struct agx_ksm.gen_valloc: those VAs from the driver's allocator window instead of the AGX_KSM_GEN_* constants (agxfw boot 128, implies 64) */
    _Bool ksm_r6;                         /* struct agx_ksm.gpu_r6: the kext's GPU-side placement of the KSM queues */
    _Bool fw1_absent;                     /* fw->params.fw1_absent: the role-0 power-up step must not wait for GFX1 */
    _Bool fw1_pwrctl;                     /* fw->params.fw1_pwrctl (with fw1_boot) */
    uint32_t perf_n, perf_mhz[16], perf_mhz1[16]; /* gate 9: from the ADT perf-states (agxfw boot +256) */
    _Bool pwr_fill;                       /* gate 9b: fw->params.pwr_fill (agxfw boot +512) */
    uint32_t pwr_max_state, pwr_base_pstate, pwr_aic_clks; /* fw->params.pwr from the ADT: gpu-num-perf-states, gpu-perf-base-pstate, gpu-pwr-sample-period-aic-clks */
    _Bool pwr_fill2;                      /* gate 9c: fw->params.pwr_fill2 (agxfw boot +1024, needs +512) */
    uint32_t pwr_sample_ms;               /* gpu-power-sample-period */
    _Bool dvfs_caps;                      /* fw->params.dvfs_caps (agxfw boot +2048, needs +512): config perf cap / limiter words (agx_dvfs.h) */
    _Bool dvfs_fixed;                     /* fw->params.dvfs_fixed (agxfw boot +0x80000): 0x2850 +0xfc8 = 1, GFX1 stays on the fixed-state branch */
    _Bool dvfs_nolimit;                   /* fw->params.dvfs_nolimit (agxfw boot +0x100000, needs +512): PB model caps = max * 100 */
    _Bool dvfs_fixcaps;                   /* fw->params.dvfs_fixcaps (agxfw boot +0x800000, needs +512): model fixed caps = max * 100 */
    _Bool dvfs_lim1_off;                  /* fw->params.dvfs_lim1_off (agxfw boot +0x400000, needs +2048): config +0x7f4 = 0, AFR limiter off (quantum-freeze-report.md) */
    uint32_t dvfs_floor;                  /* fw->params.dvfs_floor (agxfw boot +(f << 24), needs +512): PB request-9 floor = f * 100 */
    _Bool pwr_idle_off;                   /* fw->params.pwr_idle_off (agxfw boot +0x200000, needs +12): GPU idle power-off per job (agx_dvfs.h) */
    uint32_t idle_off_ms, fender_off_ms, early_wake_ms; /* config +0x9c0 / +0x9c4 / +0x9c8 (ADT or the kext defaults 2 / 40 / 5) */
    _Bool dvfs_perf_pct;                  /* fw->params.dvfs_perf_pct (agxfw boot +0x10000000, needs +256 and +512): 0x2850 +0x1a24 perf-percent table */
    _Bool dvfs_util;                      /* fw->params.dvfs_util (agxfw boot +0x20000000, needs +512): 0x2850 +0x27e8 = 1, role 0 serves the utilisation */
    uint32_t hw_afr;                      /* fw->params.hw_afr: GFX1 power block +0xa8 (with fw1_boot) */
    uint32_t blk0_300;                    /* fw->params.blk0_300 (agxfw boot +0x80000000): role-1 state block +0x300 = 4 (register 0x14898 keeps its reset fields) */
    uint32_t hw_on_state;                 /* fw->params.hw_on_state (agxfw boot +0x40000000): GFX1 power block +0xa4 = 1, a real first power-on (the analysis notes (not published)) */
    _Bool fw1_boot;                       /* boot the role-1 firmware on gfx1-asc too (struct agx_bringup.fw1); implies the macOS init
                                           * words, so fw1_absent is ignored */
    uint64_t init_magic;                  /* 0 = the core's default (the analysed image); else the resident image's value */
    uint32_t core_cfg;                    /* fw->params.core_cfg (AGX_FWINIT_CORECFG_*): the 0x2850 block's core count / core mask / CRE words, M5 Pro values (2 mGPUs x 10) */
    uint64_t budget_us;                   /* time the step may spend waiting; 0 = the core's own timeouts */
    /* AGX_FW_SNAPSHOT: the DRAM extents of the two
     * firmware images iBoot loaded, and an EL2 buffer of that many bytes for each (owned by the glue, which allocates it once; it must outlive the struct resets
     * of a stop). The first agx_fwboot_boot of a session copies each extent into its buffer before the first ASC RUN; a boot after a stop copies it back first. */
    uint64_t fw_snap_pa[2], fw_snap_bytes[2];
    void *fw_snap_buf[2];
};

/* The ADT power values a boot word may need, already read by the host (the monitor reads the live ADT, a Windows driver has no source yet). Every value has a validity flag:
 * a flag is set when the property exists with the right size (the perf tables: count != 0, <= 16 and enough bytes); a missing property leaves the matching word bit's fill off. */
struct agx_gpu_adt_power {
    _Bool perf_valid;                     /* perf-state-count and perf-states (bin 0 then bin 1, MHz per state) */
    uint32_t perf_n, perf_mhz[16], perf_mhz1[16];
    _Bool num_states_valid, base_pstate_valid, aic_clks_valid, sample_ms_valid;
    uint32_t num_states;                  /* gpu-num-perf-states */
    uint32_t base_pstate;                 /* gpu-perf-base-pstate */
    uint32_t aic_clks;                    /* gpu-pwr-sample-period-aic-clks */
    uint32_t sample_ms;                   /* gpu-power-sample-period */
    _Bool idle_valid[3];                  /* gpu-idle-off-delay-ms, gpu-fender-idle-off-delay-ms, gpu-fw-early-wake-timeout-ms (a value above 1000 counts as absent) */
    uint32_t idle_ms[3];
};

/* The boot word (`agxfw boot <word>`, bit meanings at the definition in agx_gpu.c) mapped onto the word-derived fields of struct agx_gpu_in, with the ADT values the
 * bits need. ONE decode for the EL2 monitor and the Windows driver. Sets every word-derived field (also to 0); the fields that are not word bits (bases, regwin,
 * rtkit_buf_flags, shl2_write_ok, pio_regions, init_magic, the monitor's budget and snapshot fields) are not touched. adt may be NULL (= nothing valid). */
void agx_gpu_in_from_word(struct agx_gpu_in *in, uint64_t word, const struct agx_gpu_adt_power *adt);

struct agx_gpu_prec_hooks;
#define AGX_FSCAN_SEL 64u /* 16 banks x 4 sub-selectors: the d800 selects of rec_fault_snap */

/* FAULTREC3: how a compute stamp wait ended, and when. Times are microseconds since the kick, AGX_CWAIT_NEVER = it did not happen in the wait. Filled by the done predicate of the wait, read by the CWAIT line */
enum agx_cwait_end { AGX_CWAIT_STAMP = 0, AGX_CWAIT_FAULT_STOP, AGX_CWAIT_BUDGET };
#define AGX_CWAIT_NEVER 0xffffffffu
struct agx_cwait {
    _Bool armed;        /* a user-context compute attempt is waiting (ctx_sel != 0) */
    uint64_t k0;        /* agx_now_ticks at the kick */
    uint32_t t4_us;     /* the first time the wait saw a type-4 of this attempt (the ring entry's own tick) */
    uint32_t st1_us;    /* the first time it saw REC_ST == 1 */
    uint32_t rec1_us;   /* the first time a NEW valid MMU fault record (plain read, no select write) showed */
    uint64_t rec_st;    /* that record's status word */
    uint64_t samp;      /* the tick of the last plain record sample */
    uint64_t st0, aw0;  /* the record at the kick: only a different one is new */
    uint32_t end_us;    /* the wait's end */
    uint32_t end;       /* enum agx_cwait_end */
    uint32_t job;       /* g->nops of the attempt */
};

/* SECS6 (SECS6-DESIGN.md): the runtime knobs (agxlog -k, core/agx_knob.h; all default 0 = nothing runs, byte-identical) and the counters of the UMA guard and of P-SNAP.
 * psnap 1: one line before and after every render / compute / kernel job (agx_gpu_s6_line); uma_guard 1 = check at every change of the submitting context and log a violation, 2 = also repair it;
 * rfault_attr 1: a render fault-stop (FAULTREC3 C exit) is attributed to its context (agx_gpu_render_run) like the compute LOST path does. */
struct agx_s6_line_state {
    uint64_t u0[8], u1[8];
    uint32_t dig[6]; /* ring, blk, tab, pbd, ctx, hwm */
    _Bool valid;
};
struct agx_s6 {
    uint32_t psnap, uma_guard, rfault_attr;
    uint32_t umag_last;     /* the context the guard last ran for; UINT32_MAX = check the next job whatever its context */
    uint32_t psnap_n;       /* lines printed since the knob was set (the first 128 are all printed) */
    uint32_t psnap_lines, psnap_changes, psnap_gbad;
    uint32_t umag_checks, umag_bad, umag_repairs, umag_last_rule;
    int32_t umag_last_at;
    uint32_t umag_us_last, umag_us_max;
    uint32_t rfsattr_hits;
    uint32_t rfa_ok;        /* SECNEXT: set by the glue per render submission: 1 = the request's process is named and is not dwm.exe (agx_secnext_rfa_ok); a render fault-stop is attributed only then */
    uint32_t umag_lines;    /* SECNEXT: `umaguard:` lines printed (mode 1 prints at most AGX_UMAG_MODE1_LOG_MAX per boot; the counters keep counting) */
    uint32_t snap_seq;      /* snapshots served (agxlog -S) */
    struct agx_s6_line_state last[3]; /* the last printed line per kind: before, after, idle */
    uint32_t bm[1024]; /* the window bitmap of rule 5: 32768 pages = AGX_UMA_BLOCKS 32 at most (agx_chan.h) */
};

struct agx_gpu {
    agx_dev dev;
    struct agx_uat uat;
    struct agx_fwinit fw;
    struct agx_rtkit rtkit;
    struct agx_chans chans;
    struct agx_handoff handoff;
    struct agx_mm mm;
    struct agx_fwring_set fwr;
    struct agx_fwring_set fwr1; /* the role-1 firmware's rings, bound when it was booted */
    struct agx_submit sub;
    uint32_t icache_inv_done, icache_inv_timeout, icache_inv_fail; /* M2-PREP 45 / ICACHE.md: devctl 0x33 sent before each user job */
    _Bool icache_inv_off;        /* ICACHE.md: 1 = no devctl 0x33 before a user job (registry IcacheInv 0); default 0 = sent, three types, waited */
    _Bool icache_wait_last;      /* PERF.md section 6 (registry IcacheInv 2): the three devctls pushed back to back, only the last one waited (the ring is consumed in order) */
    uint32_t uma_reserve_fixed;  /* UMA (registry UmaReserveFixed): 0 = the TA / 3D page-reserve MAX_COUNT is derived per job from the user block; 1 = stays 0x60; >= 2 = forced to that value, clamped 0x60..0x200 (AGX_RK_UMA_FIXED) */
    _Bool uma_bind, uma_trace;   /* UMABIND (registry UmaBind / UmaTrace, default 0): see agx_ksm.uma_bind; the per-job slot-0 trace lines */
    uint32_t uma_log_n;          /* UMA: render jobs logged so far (rate limit) */
    uint32_t cache_scope;        /* PERF.md item 2 (registry CacheScope): bit 0 = honour the cache hints of compute blobs (AGX_SUBMIT_FLAGS_CACHE_HINTS) and their range tables (PERF.md section 7); bit 1 = honour the range table of render blobs (AGX_SUBMIT_FLAGS_RANGES, INTEGRATION.md 029); bit 2 (PERF.md section 8) = honour AGX_SUBMIT_FLAGS_INVAL_DEFER: the invalidate after a scoped render job goes to the cache hook as phase 2 (deferrable) instead of 1; 0 = every extent in both phases, hints ignored */
    _Bool icache_skip_same;      /* PERF.md section 8 (registry IcacheSkip 1): no devctl 0x33 before a render job whose blob says AGX_SUBMIT_FLAGS_CODE_SAME (the program memory is what the previous job had) */
    uint32_t icache_skipped;     /* how many jobs skipped it so */
    uint64_t ic_k0, ic_k1;       /* PERF.md section 8: agx_now_ticks around the icache devctls of the last render job (0 = none sent) */
    /* PERF.md section 9 (registry KickLat / KickSpinUs / KickOnce, all default 0 = the 045 behaviour). kick_lat bit 0: LAT4 record of every render job (agx_kicklat.h); bit 1 (PERF.md section 13, JobStamps): the same record, pushed into `js` (no line).
     * kick_spin_us: after the render kick, poll the stamp words without sleeping for up to this many us before the nap loop (no interrupt -> DPC -> event -> thread wake for a short job).
     * kick_once: one mailbox wake word after the TA and 3D doorbells of a render job instead of one per queue. */
    uint32_t kick_lat;
    uint32_t render_user_off; /* SECS0 (registry RenderUserOff): render buffers kept out of the user context of every slot (AGX_RND_USER_OFF_VALID bits); 0 = today's masks. Reconciled at create, adopt and reuse */
    uint32_t ksm_user_off;    /* SECS0 (registry KsmUserOff): KSM buffers kept out of every user context (AGX_KSM_USER_OFF_VALID bits); 0 = today's set */
    uint32_t kick_spin_us;
    _Bool kick_once;
    uint32_t chain_dep_ta; /* CHAIN stage 0a (RE-ANSWER-PERFPIPE.md, registry / runtime knob ChainDepTa, default 0 = off): 1 = the TA kick also lists the previous 3D TS as a parent (knobs DEP_TA 1, DEPT_TA 1); 2 = same with DEPT_TA 2 (Apple's TA barrier type); a probe of the parent encoding in the serial flow */

    uint32_t chain_passes; /* CHAIN stage 1 (RE-ANSWER-PERFPIPE.md, registry / runtime knob ChainPasses, default 0 = off): slots per render instance (2..8, AGX_RND_CHAIN_SLOTS) for blobs that say AGX_SUBMIT_FLAGS_CHAINOK: the
                            * submit path prepares and kicks every pass of such a blob without waiting for the previous one (submit_passes_chained) and waits once for the last pass's 3D stamp. Read when an instance is created
                            * (agx_gpu_rctx_create_policy allocates the slots) and at every submit; 0 / 1 = today's serial path, byte-identical */
    uint32_t chain_replay, chain_rep_fault, chain_rep_blobs; /* CHAIN stage 1 TEST knobs (runtime only: agxlog -k ChainReplay=N / ChainReplayFault=K, default 0 = off): a one-pass render blob of an instance with chain slots becomes N copies with
                                                              * AGX_SUBMIT_FLAGS_CHAINOK (agx_gpu_submit.c chain_replay_expand); ChainReplayFault K (one shot) makes pass K of the next chain fault (agx_gpu_chain_kick: its VDM stream address is the slot's own PMS VA, unmapped in the user context); chain_rep_blobs counts the expanded blobs */
    uint32_t chain_rtm_cap_kib; /* RTMCAP (registry / runtime knob ChainRtmCap, KiB, default 0 = off, byte-identical): the RTM of an extra pass slot is min(the instance's, this) bytes; read when an instance is created. A chained blob with a pass whose RTM layout need
                                 * is larger than its slot's RTM runs one pass at a time instead (chain_eligible); chain_rtm_serial counts those blobs */
    uint32_t chain_rtm_serial;
    uint32_t chain_late;     /* DWMCHAIN (registry / runtime knob ChainLate, default 0 = off, byte-identical): 1 = agx_gpu_rctx_create_policy's reuse path gives an instance without chain slots (adopted at the attach, or made while ChainPasses was off) its slots before the context is unparked: ChainPasses slots, the RTM of the extra ones capped at ChainRtmCap or, when that is 0, AGX_RND_CHAIN_LATE_RTM_KIB; the memory comes from the OS layer (the Mm overflow once the pool is full). One try per instance */
    uint32_t chain_late_ok, chain_late_refused; /* agxlog -g: instances that got slots late / whose late try was refused (window, memory, mm) */
    uint32_t chain_blobs, chain_passes_run, chain_aborts, chain_busy_refused; /* agxlog -g: chained blobs run, passes kicked in them, chains that ended in a latch / refusal after the first kick (a policy gap shows here), slots refused as busy */
    _Bool rec_pb_release;  /* FWREC2.md Q1 (registry RecPbRelease, default 1): between the firmware's stop and the host's ack, agx_gpu_recover makes every render instance's PB state
                            * consistent (S1+0x00 := S1+0x14, agx_rnd_pb_release) so the recovery's phase 2 resumes the TA queues it paused for the skipped 3D kick; 0 = not done (agx-int-112) */
    struct agx_gpu_rctx_pool *rec_pool; /* the render-context pool of the recovery that runs now (agx_gpu_hang_recover sets it around agx_gpu_recover), NULL outside */
    uint32_t rec_pb_released;  /* how many PB states the last recovery wrote */
    _Bool fw_crashed;          /* SECRF F1: agx_gpu_recover saw the firmware's crash-log offer after its ack (rc 2): no reset will come; the glue marks the GPU LOST at once, agx_gpu_hang_recover refuses */
    _Bool recpool_off;         /* SECRF D1: 1 = no RECPOOL lines before the ack (default 0: they are written, read only) */
    struct agx_gpu_rctx_pool *pool_log; /* SECRF D1: the render-context pool, for the RECPOOL lines only (set by the glue); never released or changed through this pointer (rec_pool does that) */
    _Bool rec_keep_queues; /* FWREC.md Q4 experiment (registry RecKeepQueues): a completed level-2 recovery leaves g->rnd / the pool slots' queue registration (queues, hw[]) as it is, as restartWorkQueue does (it re-sends no record 0xf); 0 = re-register on next use (before) */
    uint32_t kick_spin_hits, kick_spin_miss;
    struct agx_kicklat kl;
    uint32_t js_owner; /* SECFIX1 F9: the user context id of the submitter whose job runs now (0 = none / the device's own instance), recorded with each job stamp */
    struct agx_jobstamp_ring js; /* PERF.md section 13 (kick_lat bit 1 = registry JobStamps): the stamps of the last AGX_JOBSTAMP_RING render jobs, read by the 'AGXJ' escape */
    struct agx_kl_busy busy;     /* NATIVE-PERF S0: the GPU busy union of every pass with CQ stamps (kick_lat != 0), read by the health line */
    uint32_t perf_ledger;        /* NATIVE-PERF S0 (registry / runtime knob PerfLedger): 0 off; 1 = the per-process ledger lines + the GPU busy / P-state health line; 2 = also the histograms. Log-only; the wddm layer reads it, the core never decides on it */
    uint32_t perf_floor_rt;      /* GPUFLOOR K1 (registry / runtime knob PerfFloorRt, 0..13): cfg+0xec = f * 100, the run-time requester-9 floor; 0 = nothing written (the glue writes it, the core never decides on it) */
    uint32_t fa_idle_tol, fa_timer_us, fa_fixed; /* GPUFLOOR K7 (FaIdleTol 0..90, FaTimerUs 0..8000, FaFixed 0..13): the FA override block; all 0 = nothing written */
    _Bool fa_applied;            /* the FA block was written at least once (so a return to all 0 writes the defaults back) */
    _Bool idle_live;             /* GPUFLOOR K8 (registry IdleOffLive): fw.params.pwr_idle_off follows the live cfg+0x30 (agx_gpu_idle_live_sync) */
    uint32_t burst_floor, burst_hold_ms; /* BURSTFLOOR K3 (registry / runtime knobs BurstFloor 0..13, BurstHoldMs 0..5000): the burst policy of core/agx_burstfloor.h; BurstFloor 0 (default) = nothing is ever written (the glue decides and writes through agx_gpu_perf_floor_rt) */
    uint32_t gpu_busy_hint;      /* R29(b) (registry / runtime knob GpuBusyHint, agx_gbh.h): 1 = the submission thread tells the OpenBoot monitor when GPU jobs are in flight (memory floor); 0 (default) = never a hypercall */
    uint32_t uat_user_cached;    /* CACHEMAP (registry / runtime knob UatUserCached): 1 = the UMD allocations of a process created from now on map with UAT flags 0x300 (cacheable, class GPU_RW_CACHED) instead of 0x308; firmware-facing buffers and every CPU cache maintenance are unchanged */
    _Bool devctl_no_pwr_cookie;  /* ICACHE.md: 1 = do not bump the power-assert cookie (cfg +0x1c99) for an asserted opcode (registry DevctlPwrCookie 0); default 0 = the macOS rule */
    uint32_t pwr_cookie_bumps;   /* how many times agx_gpu_devctl_send bumped it in this instance */
    struct agx_bringup bu;
    struct agx_fw1 fw1; /* the gfx1-asc instance when in.fw1_boot */
    _Bool ready;     /* the ladder returned AGX_OK (ready word seen, ack sent) */
    _Bool rings;     /* the firmware->host rings are bound for agx_fwboot_poll */
    /* WORK-SUBMISSION-RE.md section 3/6: the KSM resources of queue 0 (set up by the ladder for the 3514.60 image only) */
    struct agx_ksm ksm;
    _Bool ksm_on;    /* ready with the KSM fields in the init block */
    _Bool dm_done;   /* a Stage A round trip completed in this boot */
    uint32_t nops, nop_v;
    uint64_t rec_n; /* GPU recovery (agx_fwboot_recover): firmware device-recovery count when the stop was sent */
    uint64_t ctx_att; /* user context ids whose TTBAT pair agxfw nop installed */
    struct agx_ksm_uctx uctx[AGX_GPU_UCTX_N]; /* gate 7: user contexts 1..AGX_GPU_UCTX_N with their own tables (`agxfw nop 0x10000000 | spec`, agx_fwboot_ctxcfg) */
    struct agx_rnd rnd;          /* gate 10: render job buffers, knobs and queue state (`agxfw render`): the device's own instance (user context selected by the CTX knob, 0 by default); further instances: struct agx_gpu_rctx below */
    /* agx_gpu_submit_render (core/agx_gpu_submit.c): partial_latched = a job left S2+0x54 non-zero with S1+0x70 zero, ended an event 6 without a block, hung, raised a new type-4
     * event, or its partial-render recovery (S1+0x70 non-zero: agx_gpu_partial_recover) did not complete: every later submission on ANY instance is refused (AGX UNRESOLVED(partial-state),
     * the task notes). Device state because the firmware recovery is device-wide (see the F1 / recovery notes of agx_gpu_submit.h). partial_rec_n = level-1 recoveries completed after jobs with partial renders */
    _Bool partial_latched;
    _Bool latch_hung;            /* M2R: the latch was set by a job that never stamped (a hang) and by nothing else: agx_gpu_hang_recover may clear it after a completed level-2 recovery */
    _Bool latch_pm;              /* SECS2 (F3): every other latch kind (S2+0x54 without S1+0x70, a refused growth without a counted partial render, a failed level-1 recovery, a refused re-run): set by latch(), dropped by the hang / fault branches that own the latch; a completed level-2 recovery clears it like the other two (a recovery that does not complete keeps it for the boot) */
    _Bool latch_fault;           /* TDRDISP: the latch was set by a GPU fault / type-4 event of a job (and by nothing else): agx_gpu_hang_recover clears it like latch_hung; the WDDM glue runs that recovery
                                  * right after the faulted request (no TDR comes for it: the request is reported COMPLETED). Before, it stayed until the next boot and every submission of every process was refused */
    uint32_t partial_rec_n;
    /* the observer the core's own callers of agx_gpu_partial_recover (agx_gpu_submit_render[_ctx], agx_gpu_light_render) pass to it; NULL (the driver) = the core's two lines and the recovery's own lines
     * through agx_log. The EL2 monitor sets it for the duration of `agxfw render 20 0` / `render 23` to the hooks of its own automatic recovery (agx_fwboot.c rnd_rec_partial: its prefix, timing,
     * counter and the mute of the recovery's lines), so every recovery after a partial render, whoever triggers it, prints the same way */
    const struct agx_gpu_prec_hooks *prec_obs;
    uint32_t ctx_sel;            /* context id of the `agxfw kern` jobs; 0 = context 0 (default) */
    struct agx_wake_reset wr;    /* later-wake demand reset after a busy `agxfw kern` (agx_dvfs.h; `agxfw dvfs 13 <mode>`; default AGX_WAKE_RESET in openboot/Makefile) */
    /* CompletionMode 1 (COMPLETION-IRQ.md): the job wait sleeps on the OS wake event (agx_os.wake_wait) instead of stalling the CPU in 1 ms udelay steps, and the DVFS guard reuses a recent
     * proof that GFX1's tick runs. compl_mode 0 (default) = the old loops, byte for byte. compl_slice_us = longest sleep without a signal (the backstop for a completion that raises no interrupt). */
    uint32_t compl_mode, compl_slice_us;
    struct agx_compl_stats { uint32_t waits, woken, timeouts, done_after_wake, done_after_timeout, guard_skips, guard_spins; } cstat;
    uint32_t nap_miss; /* consecutive render jobs that finished after a sleep timeout with no wake: at 3 the render loops stop sleeping and poll as in mode 0 (the firmware raises no interrupt for them) */
    uint64_t guard_t_seen, guard_k_seen; /* PB T_LAST at the last passed guard that saw the tick, and the os tick counter then (0 = none) */
    struct agx_jobsnap jsnap;    /* DWMHANG.md Q4: the pass kicked last (agx_gpu_submit.c), printed by the hang report (agx_gpudiag_job.c) */
    struct agx_faultsnap fsnap;  /* F6V3.md Q1: the MMU fault record of the last firmware-initiated kind-3 stop, read before the ack (agx_gpu_recover), printed by agx_gpudiag_job.c */
    /* FAULTREC2: the bounded bank scan inside the render stamp wait. fscan_st / fscan_aw: the (valid) records the scan has already looked at, per selector (bank | sub << 18 as index 0..63), so a
     * record that was latched before this job is never taken for its fault; cleared when a recovery's reset is done (the reset clears the records). fscan_off: registry FaultScanOff 1 = no scan
     * (the plain read of FAULTREC stays). user_fault_off: set by the glue per request, 1 = never end this request's wait on a fault (dwm.exe, or no process known). */
    uint64_t fscan_st[AGX_FSCAN_SEL], fscan_aw[AGX_FSCAN_SEL];
    uint32_t fscan_scans, fscan_hits;
    _Bool fscan_off, user_fault_off;
    /* FAULTREC3 (FAULTREC3-DESIGN.md): the P-UNMAP probe is a COMPUTE job, which neither FAULTREC nor FAULTREC2 (render wait only) could see. fr3_off: registry FaultRec3Off 1 = the stamp waits of
     * compute and render do not end on the firmware's own fault stop (today's 3 s wait), and the compute LOST verdict neither attributes nor latches. cw_f0 / cw_f1: the type-4 counts of the two
     * roles at the kick of the compute attempt (the done predicate of agx_gpu_wait takes only g). cw: the timeline of the last compute wait (L1 of the design); cwait_*: the counters of agxlog -g. */
    _Bool fr3_off;
    /* KMDLATCH (RE-ANSWER-DILIGENTLATCH.md 2b, K1 / K2): a type-4 can leave the firmware parked at REC_ST 1 with nobody to write the ack (the compute stamp won the race, or the render stamps did). selfstop_off:
     * registry SelfStopRec 0 = none of K1 / K2 runs (today's behaviour); default (1) = K1 (agx_gpu_submit_compute_proc: a DONE job with a counted fault polls REC_ST up to AGX_SELFSTOP_POLL_MS, then recovers inline,
     * attributes and latches like the LOST case) and K2 (every submit entry, the light path, the poll DPC and the render job tail latch a parked firmware for the worker, which recovers it; the innocent submitter
     * is refused, never killed). selfstop_k1 / selfstop_k2: how often each fired (agxlog -g). */
    _Bool selfstop_off;
    uint32_t selfstop_k1, selfstop_k2;
    uint32_t cw_f0, cw_f1;
    struct agx_cwait cw;
    uint32_t cwait_fault_ends, cwait_last_t4_us, cwait_last_end_us;
    struct agx_s6 s6; /* SECS6 */
};


/* S4: the service and wait loops (agx_gpu.c), moved from the EL2 monitor (poll_rtkit, drain_both, pump, dm_done, nop_done, gpu_regs_ok). The core is poll
 * driven: there is no interrupt, so whoever waits on the GPU runs these every ~1 ms. */

/* one outbox poll of each firmware that is booted (gfx-asc, and gfx1-asc with fw1_boot); *ev = gfx event words of both */
agx_status agx_gpu_poll_rtkit(struct agx_gpu *g, uint32_t *ev);
/* drain the firmware->host rings of both roles (role 1 only when bound); returns the entries of role 0 */
unsigned agx_gpu_drain_both(struct agx_gpu *g);
/* the Stage A (queue setup) / NOP round trips completed */
_Bool agx_gpu_dm_done(struct agx_gpu *g);
_Bool agx_gpu_nop_done(struct agx_gpu *g);
/* Idle power-off (boot +0x200000): the GPU window may be read only when the firmware reports the GPU on (PB+0x38 != 0, a DRAM word); without that mode
 * always 1. With the GPU off (or no power block) a register read can hang the AP (guard-fmt-report.md). */
_Bool agx_gpu_regs_ok(struct agx_gpu *g);
/* UMABIND (registry UmaTrace): one log line with UMA descriptor slot 0 (8 qwords), `when` = "before" / "after" a render job; the first 32 jobs, then every 16th line */
void agx_gpu_uma_trace(struct agx_gpu *g, const char *when);
/* SECS6 hooks, all no-ops while the knobs are 0. path 'r' render, 'c' user compute, 'k' kernel compute; ctx = the context the job runs in (0 = the kernel's own); job = the job number.
 * before: the guard (UmaGuard) when the context changed, then the PSnap line; after: the PSnap line. idle: the health tick's line (the caller holds the submit gate). recovered: a completed
 * level-2 recovery, so the next job is checked whatever its context. */
void agx_gpu_s6_before(struct agx_gpu *g, char path, uint32_t ctx, uint32_t job);
void agx_gpu_s6_after(struct agx_gpu *g, char path, uint32_t ctx, uint32_t job);
void agx_gpu_s6_idle(struct agx_gpu *g);
void agx_gpu_s6_recovered(struct agx_gpu *g);
/* the guard once, whatever the knob (host tests and the glue): mode 1 = check, 2 = check and repair; returns the rule that failed (0 = none) */
uint32_t agx_gpu_s6_guard(struct agx_gpu *g, uint32_t ctx, uint32_t mode);
/* IOCTL_AGXSYS_GET_SNAP: bytes [off, off + cap) of the snapshot file (struct agx_psnap_hdr ...); *total = the file's size, *seq = jobs_total of its header. The caller holds the submit gate. 0 = nothing mapped. */
/* SECNEXT: the read-only bank-1 leaf dump (agxlog -B): per named firmware buffer its leaf (fwva, the 2^42 form, PTE, permission index, class, PA), the live render slots' TA and PMS firmware views, and the
 * histogram of every bank-1 leaf of the base UAT. The caller holds the job mutex. pool may be NULL. */
struct agx_gpu_rctx_pool;
void agx_gpu_bank1_dump(struct agx_gpu *g, const struct agx_gpu_rctx_pool *pool);
uint32_t agx_gpu_s6_snap_read(struct agx_gpu *g, uint32_t jobs_total, uint32_t off, uint8_t *dst, uint32_t cap, uint32_t *total);
/* FAULTREC3 / RFaultAttr: read the MMU fault record now (preconditions of rec_fault_snap: firmware stopped itself, kind 3), into g->fsnap */
void agx_gpu_fault_snap_now(struct agx_gpu *g);
/* the attribution half of RFaultAttr: from the fault record g->fsnap (fresh = taken moved since taken_before) set res->user_fault / fault_ctx / fault_va when it names this job's own user context */
struct agx_gpu_render_res;
void agx_gpu_render_fault_attr(struct agx_gpu *g, struct agx_gpu_render_res *res, uint32_t taken_before);
_Bool agx_gpu_perf_state(struct agx_gpu *g, uint32_t *state); /* Task Manager telemetry: PB+0x38 (0 = GPU off); 0 when the power block is not mapped */
/* PERF.md section 10 (agx_perfmon.h): one read-out of the perf words (DRAM), plus the two state registers when hw != 0 and PB+0x38 != 0; 0 when the blocks are not mapped */
_Bool agx_gpu_perf_sample(struct agx_gpu *g, struct agx_perf_sample *s, int hw);
/* PERF.md section 10.10: one PerfTrace sample (agx_ptr_sample); the hardware words only while PB+0x38 != 0. 0 when the blocks are not mapped */
_Bool agx_gpu_perf_trace(struct agx_gpu *g, struct agx_ptr_sample *s);
/* PERF.md section 10.10: the firmware's own run-time controller knobs (F1:0x117e4, the kext's consistent-perf-state path kext):
 * cfg+0xa8 = utilisation target (0 = the init target PB+0xb3c), cfg+0xb0 = requester-0 fixed demand * 100 (0 = the PI controller), then the reload byte
 * role-1 region (table 2 entry 14) +0x680 = 1; GFX1 copies them to PB+0xba0 / PB+0xbd8 at its next tick and clears the byte. The caps (cfg+0x9c, PerfTempC)
 * still bound the result: target = min(demand, caps). before[3] / after: cfg a8, b0 and PB+0xbd8 read before the write. 0 when the blocks are not mapped */
_Bool agx_gpu_perf_util_cfg(struct agx_gpu *g, uint32_t util_tgt, uint32_t demand_state, uint32_t before[3]);
/* cfg+0x9c = clamp(state) * 100 (the run-time cap); returns the state written, 0 when the config block is not mapped */
uint32_t agx_gpu_perf_cap(struct agx_gpu *g, uint32_t state);
/* GPUFLOOR (agx_gpufloor.h). K1: cfg+0xec = clamp(f) * 100 (0 = no floor), the config line cleaned; before[2] = cfg+0xe8 / +0xec before. Returns the word written, 0xffffffff when the config block is not mapped */
uint32_t agx_gpu_perf_floor_rt(struct agx_gpu *g, uint32_t f, uint32_t before[2]);
/* K6 + K7: the FA override block from g->fa_*, written through the one region-line writer (reload word last). 0 = blocks not mapped, 1 = written (defaults when every knob is 0 and a block was written before),
 * 2 = nothing to do (all 0 and never written) */
unsigned agx_gpu_fa_override(struct agx_gpu *g);
/* K4: one read-out of the floor / FA / requester-9 words (DRAM only, no GPU register); 0 when the blocks are not mapped */
_Bool agx_gpu_floor_probe(struct agx_gpu *g, struct agx_gf_probe *p);
/* K8: with g->idle_live set, fw.params.pwr_idle_off = the live cfg+0x30; returns 1 and the live word when it was read, *mismatch = the boot word said otherwise */
_Bool agx_gpu_idle_live_sync(struct agx_gpu *g, uint32_t *live30, _Bool *mismatch);
/* write G+off = p | 0x10 (off = AGX_PERFMON_G_PSTATE / _AFR, p 1..top) and poll (& 0x1f) == p up to 6 ms; *got = the last read. AGX_EPOLICY when the GPU is off (PB+0x38 = 0),
 * AGX_EINVAL for a bad p / no window, AGX_ETIMEDOUT when the state did not follow */
agx_status agx_gpu_perf_hw_set(struct agx_gpu *g, uint32_t off, uint32_t p, uint32_t *got);
/* PERF.md section 12.6: wait (1 ms steps, at most max_ms) until the firmware's own state PB+0x38 is <= cap (1..13). GFX1 applies a new cfg+0x9c at its next tick and then writes
 * G+0xd4c004 itself on the state change (F1:0xe540), which overwrites a PerfPin written before it (059 cap1pin13: PB was 13 from the run before). Returns the elapsed ms,
 * *st = the last PB+0x38 read (0 = off / not mapped) */
uint32_t agx_gpu_perf_settle(struct agx_gpu *g, uint32_t cap, uint32_t max_ms, uint32_t *st);
/* PERF.md section 12.5, registry PerfFwUtil 1: the kext's FwUtil perf-monitor tunables (AGX..AcceleratorX::populateFwUtilPerfTunables kext, written by
 * initPowerAndPerformanceData kext to cfg+0x9e8) into cfg+0x9e8..+0xa07; GFX1 copies them to PB+0x11a23.. while the monitor is off (F1:0x1db88) and runs it
 * from event 0x18 (F1:0x1dd08), which only the power-zone controller posts (PB+0x44a0 != 0, F1:0x2bb74:1846, F1:0x14748:377). before[8] = the 32 bytes as 8 words before the
 * write. Returns PB+0x44a0 (0 = the monitor stays dormant), or 0xffffffff when the blocks are not mapped (nothing written) */
uint32_t agx_gpu_perf_fwutil(struct agx_gpu *g, uint32_t before[8]);
/* up to ms 1-ms steps of outbox polling and ring draining until done(g) (NULL = never), a latched access fault (agx_faulted) or a fatal SAPT fault; step
 * (may be NULL) runs first in every iteration with its index. *events += gfx event words, *drained += drained ring entries (either may be NULL).
 * Returns the steps taken. */
typedef _Bool (*agx_gpu_done_fn)(struct agx_gpu *g);
/* CompletionMode 1 sleep for the render-side loops (agx_gpu_render.c). One struct agx_nap per wait loop. agx_gpu_nap sleeps on the wake event for at most min(max_us, slice) when the event wait is
 * usable (mode 1, hooks, tick clock, not blind), else it is agx_udelay(poll_us) exactly as before. agx_gpu_nap_end(done) books done-after-wake/timeout. agx_gpu_nap_on tells which unit the
 * loop must count in: ticks (on) or rounds (off). */
struct agx_nap { uint8_t slept, woke; };
_Bool agx_gpu_nap_on(const struct agx_gpu *g);
void agx_gpu_nap_begin(struct agx_gpu *g, struct agx_nap *n);
void agx_gpu_nap(struct agx_gpu *g, struct agx_nap *n, uint32_t max_us, uint32_t poll_us);
void agx_gpu_nap_end(struct agx_gpu *g, const struct agx_nap *n, _Bool done);
/* true while the loop has budget left: `steps` rounds of `step_us` in poll mode, ticks since t0 in event mode */
_Bool agx_gpu_nap_left(const struct agx_gpu *g, uint32_t t, uint64_t t0, uint32_t steps, uint32_t step_us);

/* KMDLATCH: REC_ST == 1 with no host ack and nothing latched yet (and the knob on). selfstop_wait: a bounded poll (agx_gpu_wait steps: the wake event in CompletionMode, else 1 ms polls, never a blind sleep) of at most
 * `ms` ms for REC_ST == 1, true when it reads 1. selfstop_latch (K2): when pending, latch it as a fault for the worker (partial_latched + latch_fault) and return 1; the caller's latch check then refuses. */
#define AGX_SELFSTOP_POLL_MS 2u
_Bool agx_gpu_selfstop_pending(struct agx_gpu *g);
_Bool agx_gpu_selfstop_wait(struct agx_gpu *g, uint32_t ms);
_Bool agx_gpu_selfstop_latch(struct agx_gpu *g, const char *where);
uint32_t agx_gpu_wait(struct agx_gpu *g, uint32_t ms, agx_gpu_done_fn done, void (*step)(void *ctx, uint32_t i), void *ctx, uint32_t *events,
                      uint32_t *drained);

/* S5: device start, in three steps so that the host can log between them. Call order = the monitor's agx_fwboot_boot:
 *  1. agx_gpu_setup: wire g (dev incl. os and the GPU / ASC windows of `in`, uat, rtkit, fw, chans, mm, handoff, bringup) to the OS and map `in` onto fw.params / ksm / bringup. winram_top = the first PA the
 *     firmware may NOT be handed (pool_pa + pool_bytes): the core's S1-B bound checks every table page and buffer against it. 0, or -1 (VA allocator or core
 *     config refused; nothing written to hardware yet). Poll mode only: asc_outbox_late = 1. The host's optional bring-up hooks (b->pre_hello ...) are set after it.
 *  2. agx_gpu_bringup: the armed ladder agx_bringup_run (one attempt per boot is the host's rule); g->ready = ladder OK and no latched access fault. Returns the
 *     ladder's status.
 *  3. agx_gpu_after_ready (only when ready): wake-reset init (wake_mode = AGX_WAKE_RESET_* of agx_dvfs.h), bind the firmware rings of both roles, ksm_on. */
int agx_gpu_setup(struct agx_gpu *g, agx_os *os, const struct agx_gpu_in *in, uint64_t winram_top);
agx_status agx_gpu_bringup(struct agx_gpu *g);
void agx_gpu_after_ready(struct agx_gpu *g, unsigned wake_mode);

/* S6: queue setup and the NOP / compute send side (moved from agx_fwboot_dmring, nop_run, kern_run). These need a completed queue setup
 * (g->dm_done) for the job calls; the host checks that and refuses with its own text. */

/* the per-job stamp value: 0x5a5a0001 + n for the n-th job of this boot (g->nops counts them); also left in g->nop_v, which agx_gpu_nop_done waits on */
uint32_t agx_gpu_next_stamp(struct agx_gpu *g);
/* the KSM hardware configuration (configureHardware doorbell words, queue enable) once per boot (and again after a recovery clears ksm.hw): 1 when it was written
 * now, 0 when it was already done or failed */
_Bool agx_gpu_hw_config_once(struct agx_gpu *g);
/* Queue setup (record 0xf through the DataMaster ring, #1110): sends it (etype = the ring entry's +0x10, AGX_DM_CL is the kext's), then waits up to ms
 * 1-ms steps (agx_gpu_wait with step/ctx) for it to complete and sets g->dm_done. Returns the send status; anything but AGX_OK means nothing was sent and
 * nothing waited for. *steps = steps waited. */
agx_status agx_gpu_queue_setup(struct agx_gpu *g, uint32_t etype, uint32_t ms, void (*step)(void *ctx, uint32_t i), void *ctx, uint32_t *events,
                               uint32_t *drained, uint32_t *steps);
/* a user context id's TTBAT pair (same tables as ctx 0), recorded in g->ctx_att on success */
agx_status agx_gpu_ctx_attach(struct agx_gpu *g, uint32_t id);
/* send one test job. kind 0: the NOP job (record 0x11); 0x100|ctx: a type-3 CL record the hardware skips; 0x200|ctx / 0x300|ctx: with register lists (skipped / run);
 * 0x400|ctx / 0x500|ctx: CDM launch of a one-thread `stop` shader (bare end instruction as state block for 0x500); bits 16-18: store kernel class (0x10000 macOS
 * store with the four register moves, 0x20000 without, 0x30000 iota, 0x40000 copy, 0x50000 addk, 0x60000 mulk; the last four need the generated layout); the
 * other bits are the knobs of the ksm cl_* fields (0x800 scratch VA, 0x1000 UMA pool 1, 0x2000 zero thread counts, 0x4000 user base, 0x8000 tail). The value of
 * the stamp is g->nop_v (agx_gpu_next_stamp first). Returns the send status. */
agx_status agx_gpu_nop_send(struct agx_gpu *g, uint32_t kind);

/* S8: user contexts 1..3 with their own tables (moved from agx_fwboot_ctxcfg; gate 7, #47-#51). Context 0 is the boot's own and always selected until
 * agx_gpu_ctx_select says otherwise. Own tables need the generated store-kernel layout and the GPU-side KSM placement (ksm.gen_layout and ksm.gpu_r6). */
_Bool agx_gpu_ctx_usable(const struct agx_gpu *g, uint32_t id);                   /* id 1..AGX_GPU_UCTX_N and the layout above */
_Bool agx_gpu_ctx_ready(const struct agx_gpu *g, uint32_t id);                    /* the context's tables exist in this boot */
agx_status agx_gpu_ctx_create(struct agx_gpu *g, uint32_t id, uint32_t mirror, _Bool no_out); /* own tables + a private OUT buffer (agx_ksm_uctx_create) */

/* write its TTBAT record (agx_uat_ctx_install; inv / flags = AGX_UAT_INV_*, the CPU TLBI goes through the agx_os tlbi_asid hook: a kernel without it is refused by the
 * core), return the two record words in rec[]. Success records the id in g->ctx_att; failure clears the context's `ready`. */
agx_status agx_gpu_ctx_install(struct agx_gpu *g, uint32_t id, uint32_t inv, uint32_t flags, uint64_t rec[2]);
/* Park / unpark a context for reuse (K1 of the fourth driver-night list; no allocation, nothing freed). park: the TTBAT record is removed and the CPU TLBI by ASID runs (agx_uat_ctx_remove, the step of
 * test c), then the private OUT buffer is zeroed; the context's tables stay (their user-half leaves are the caller's to remove, agx_rnd_park), g->uctx[id-1].ready = 0, .parked = 1, the attach bit cleared.
 * AGX_EUNRESOLVED with nothing changed when the OS layer has no tlbi_asid hook (the Windows glue today: AGX UNRESOLVED(tlbi_asid under Windows)): a record cannot be reused without the invalidate.
 * AGX_EINVAL: not ready (or already parked). unpark: the record is written again with the replace sequence and the CPU TLBI (mode 6 of test c, rounds 2 on); AGX_EINVAL when not parked. */
agx_status agx_gpu_ctx_park(struct agx_gpu *g, uint32_t id);
agx_status agx_gpu_ctx_unpark(struct agx_gpu *g, uint32_t id, uint64_t rec[2]);
/* TLB.md discriminator (b2), TlbInvAll 2: the park / unpark record cycle on a READY context between two of its jobs: the GPTBAT record removed (valid bit cleared) + CPU TLBI by ASID, then written
 * again + CPU TLBI. Separate processes on the same slot always passed (M2-PREP 46): this is the step they have and a same-process pair has not. AGX_EINVAL: not ready / parked / no tlbi hook;
 * another status: the record could not be written again and the context is no longer ready. */
agx_status agx_gpu_ctx_cycle(struct agx_gpu *g, uint32_t id);
/* the context the next jobs run in (0 = context 0); the caller has checked agx_gpu_ctx_usable and agx_gpu_ctx_ready */
void agx_gpu_ctx_select(struct agx_gpu *g, uint32_t id);

/* S6b: one compute job of the kernel table, from the send to the verdict of the wait, with the recovery and the single resend (moved from the monitor's kern_run;
 * hardware fact: the periodic hang every ~13 jobs hits any kernel, a real hang repeats). Prerequisites (the caller checks and refuses with its own text):
 * g->ready, ksm_on, dm_done, gen_layout, and the KSM hardware configuration (agx_gpu_hw_config_once).
 * Per attempt: [before_send hook] -> agx_gpu_next_stamp -> agx_ksm_ktab_send -> [after_send] -> wait up to ms 1-ms steps for the stamp -> [after_wait] -> drain the
 * rings of both roles, take the stamps -> [after_drain]. Stamp reached: AGX_GPU_JOB_DONE (the caller reads the result with its own table: agx_ktab_check). Not reached:
 * [on_timeout] (diagnostics), then, when no UAT fault was counted since the attempt began, the level-2 recovery (agx_gpu_recover; the 3000 ms of the monitor): recovered
 * -> [on_recovered(retry)] and, the first time (*retried == 0), the job is sent once more (the whole attempt again); the second time AGX_GPU_JOB_HUNG_REAL. When a
 * fault WAS counted and the selected context is a user context (ctx_sel != 0, gate 7b: its page fault kills the job, not the GPU) the same recovery runs and the
 * outcome is AGX_GPU_JOB_LOST ([on_lost]); anything else leaves the GPU as it is: AGX_GPU_JOB_HUNG.
 * *retried is the caller's chain state (the monitor's `retried`): it carries over to the next job after a LOST one, as the monitor's loop did. */
#define AGX_GPU_RECOVER_LEVEL 2u
#define AGX_GPU_RECOVER_MS 3000u
/* SECRF F1: the in-job REC_AFTER recovery of a render fault-stop runs inside the core call that dxgkrnl times (2 s). Hardware: 16-31 ms (P204), compute about 20 ms. 3000 ms (AGX_GPU_RECOVER_MS)
 * outlasted dxgkrnl's timeout and cost two TDRs in P205-SEC (the firmware had crashed in the ack). A recovery that needs more than this is not a healthy one. */
#define AGX_GPU_REC_AFTER_MS 1000u
enum agx_gpu_job_outcome {
    AGX_GPU_JOB_DONE,      /* the stamp arrived (res->faulted: a UAT fault was counted meanwhile) */
    AGX_GPU_JOB_NOT_SENT,  /* agx_ksm_ktab_send refused: res->send_st */
    AGX_GPU_JOB_ABANDONED, /* the before_send hook asked to stop the chain */
    AGX_GPU_JOB_HUNG_REAL, /* hung, recovered, hung again after the resend, recovered */
    AGX_GPU_JOB_LOST,      /* a user context's fault, the GPU recovered, the job is lost */
    AGX_GPU_JOB_HUNG       /* no stamp and no (successful) recovery */
};
struct agx_gpu_compute_hooks {
    const struct agx_gpu_hooks *wait;    /* wait_begin / step / drained of the stamp wait (its event is not used); may be NULL */
    const struct agx_gpu_hooks *recover; /* the hooks of agx_gpu_recover; may be NULL */
    int (*before_send)(void *ctx, uint32_t attempt); /* nonzero = abandon the chain */
    void (*after_send)(void *ctx);                    /* sent, the wait starts next */
    void (*after_wait)(void *ctx, uint32_t steps);    /* the wait is over, rings not drained yet */
    void (*after_drain)(void *ctx, _Bool done, uint32_t steps, const uint32_t stamps[4]);
    void (*on_timeout)(void *ctx);                    /* no stamp: the diagnostics, before the recovery */
    void (*on_recovered)(void *ctx, _Bool resend);    /* the GPU was recovered after a hang; resend = the job goes out once more */
    void (*on_lost)(void *ctx);
    void *ctx;
};
struct agx_gpu_compute_res {
    agx_status send_st;
    uint32_t steps;       /* 1-ms steps the last wait took */
    uint32_t stamps[4];   /* agx_fwring_take_stamps after the last wait */
    _Bool faulted;        /* DONE only: the fault counters of either role moved since the attempt began */
};
enum agx_gpu_job_outcome agx_gpu_compute_run(struct agx_gpu *g, uint32_t kidx, uint32_t ms, const struct agx_gpu_compute_hooks *h, _Bool *retried,
                                             struct agx_gpu_compute_res *res);

/* COMPUTE.md: the same for one compute launch of a submitter in user context ctx (1..; g->ctx_sel must be ctx for the LOST verdict), the CS buffer and the data extents of rec already validated and mapped. */
struct agx_cmd_compute;
enum agx_gpu_job_outcome agx_gpu_compute_run_user(struct agx_gpu *g, uint32_t ctx, const struct agx_cmd_compute *rec, uint32_t ms, const struct agx_gpu_compute_hooks *h, _Bool *retried,
                                                  struct agx_gpu_compute_res *res);

/* S9 (core/agx_gpu_render.c, first part: render setup; the staging and run loop are not moved, see REFACTOR-REPORT.md): the TA / 3D queue registration (record 0xf with the PB binding,
 * #1100, #1110) after agx_rnd_alloc (range-6 buffers, #1099, #1120, #1397), then up to ms 1-ms steps of service until the firmware has taken them. Sets g->rnd.queues
 * (1 = completed). Returns the send status (anything but AGX_OK: nothing waited for). *steps = steps waited, *events += gfx event words, *drained += ring entries.
 * Its wait loop is the monitor's original one (no SAPT-fatal test, no step hook), not agx_gpu_wait. */
_Bool agx_gpu_render_chan_done(struct agx_gpu *g);
agx_status agx_gpu_render_queues(struct agx_gpu *g, uint32_t ms, uint32_t *events, uint32_t *drained, uint32_t *steps);
/* DWMCHAIN: on the instance that is g->rnd (agx_gpu_rctx_enter), whose queues are registered: bind the extra chain slots' HW-buffer IDs (agx_rnd_chain_bind) and wait up to ms for the firmware to consume the
 * ring entries (as agx_gpu_render_queues does for slot 0's). AGX_OK = bound (chain.unbound cleared); anything else = the slots are NOT usable (the caller drops them: chain.n 0). */
agx_status agx_gpu_render_chain_bind(struct agx_gpu *g, uint32_t ms, uint32_t *events, uint32_t *drained, uint32_t *steps);

/* S7: GPU recovery without a reboot (moved from the monitor's agx_fwboot_recover; static RE 2026-11-19: kext AGXAccelerator::restartWorkQueue + armfw
 * vendor function/2a4f4; hardware fact). The firmware owns the reset. Handshake on the 0xe730 region (AGX_FWINIT_T2_E730 of resource T2):
 * +0x4ad0 u64 device-recovery count, +0x4ae0 u32 state (0 run, 1 firmware stopped, 2 host acknowledged, 3 firmware reset done, back to 0 = host releases),
 * +0x4af0 u32 host-requested flag. Host side of a hang: mailbox word 0x86<<48 | count on endpoint 0x21 (role 0); the firmware sets 4af0 = 1, 4ae0 = 1, count++,
 * spins for 2, clears its channel state tables, sets 3, spins for 0. */
#define AGX_GPU_REC_CNT 0x4ad0u
#define AGX_GPU_REC_ST 0x4ae0u
#define AGX_GPU_REC_HOST 0x4af0u
#define AGX_GPU_REC_PROG 0x4b00u
/* FWREC.md: the recovery info list (AGFIRecoveryInfo) the firmware's walk F:0xf99c appends to: 8-byte entries from +0x4298, the count at +0x4a98 (256 entries fit) */
#define AGX_E730_RINFO 0x4298u
#define AGX_E730_RINFO_N 0x4a98u

/* the handshake words are shared with an uncached coprocessor view: every read first writes back / drops the AP's copy of the line */
volatile uint8_t *agx_gpu_rec_blk(struct agx_gpu *g);
void agx_gpu_rec_sync(struct agx_gpu *g, uint32_t off);
uint64_t agx_gpu_rec_cnt(struct agx_gpu *g);
uint32_t agx_gpu_rec_u32(struct agx_gpu *g, uint32_t off);

/* ICACHE.md: one device-control record the macOS way (AGXFirmware::submitDeviceControl, 27.3 kext): copy into the role's devctl ring, for an
 * opcode of AGX_DEVCTL_PWR_ASSERT_MASK bump the power-assert cookie (cfg +0x1c99) unless g->devctl_no_pwr_cookie, barrier, publish the write index, clean, doorbell;
 * then, when wait_us != 0, poll the ring's read index for the record in 10 us steps (waitForDeviceControlCompletion waits on the same index). *waited (may be
 * NULL) = the microseconds polled. AGX_OK = pushed and kicked (and consumed when waited), AGX_ETIMEDOUT = not consumed in wait_us, AGX_EINVAL = no ring /
 * submission off / not a role-0 opcode, or the push / kick status. Only the role-0 (GFX) ring: 0x08 and 0x33 are role 0. */
#define AGX_E730_E71C 0xe71cu /* role 0's "GPU in use" word: 1 from its power kick F:0x2411c on, 0 at idle (gpu-power-report.md 2); PERF.md section 9 reads it */
#define AGX_E730_PWR_E718 0xe718u /* the firmware's count of handled counted records, design.md 6 "e718": INFERRED offset in the e730 region, read for the log only */
agx_status agx_gpu_devctl_send(struct agx_gpu *g, const agx_devctl_entry *de, uint32_t wait_us, uint32_t *waited);

/* Events the core reports to the host while it recovers; `a` is the value named in the comment. A driver passes NULL hooks (or a NULL event); the monitor
 * prints its log lines and the AGX_DIAG watches from them, in exactly the places the old code did. */
enum agx_gpu_rec_ev {
    AGX_GPU_REC_EV_BEFORE,         /* entry, before the state is read */
    AGX_GPU_REC_EV_REFUSED,        /* the handshake state is not 0 (and not the firmware's own stop) */
    AGX_GPU_REC_EV_SELF,           /* the firmware already stopped itself (state 1): no stop word */
    AGX_GPU_REC_EV_LEVEL3,         /* level >= 3 experiment hook, `a` = level: the host may poke the firmware's data before the stop word (the core does nothing) */
    AGX_GPU_REC_EV_STOP_NOT_SENT,  /* the stop word was refused, a = the status */
    AGX_GPU_REC_EV_STOP_TIMEOUT,   /* no stop after a = ms */
    AGX_GPU_REC_EV_STOPPED,        /* the firmware stopped after a = ms */
    AGX_GPU_REC_EV_WATCH_OPEN,     /* state 2 written, the wait for the reset starts */
    AGX_GPU_REC_EV_WATCH_STEP,     /* a = ms waited so far (after each wait slice) */
    AGX_GPU_REC_EV_WATCH_END,      /* a = ms waited (the wait is over, either way) */
    AGX_GPU_REC_EV_RESET_TIMEOUT,  /* the firmware reset did not complete */
    AGX_GPU_REC_EV_RESET_DONE,     /* the firmware reset completed after a = ms */
    AGX_GPU_REC_EV_RECONFIGURED,   /* the KSM hardware configuration was written again (level >= 2) */
    AGX_GPU_REC_EV_AFTER,          /* the state was released (or the wait for it ended) */
    AGX_GPU_REC_EV_COMPLETE,       /* a = level */
    AGX_GPU_REC_EV_RENDER_INVALID  /* the render queue registration and doorbell words were dropped (level >= 2 with a render context) */
};
struct agx_gpu_hooks {
    void (*wait_begin)(void *ctx);                    /* before every wait the core starts (the monitor resets its power-sample log budget) */
    void (*step)(void *ctx, uint32_t i);              /* agx_gpu_wait's step hook */
    uint32_t *drained;                                /* agx_gpu_wait's *drained, may be NULL */
    void (*event)(void *ctx, enum agx_gpu_rec_ev ev, uint32_t a);
    void *ctx;
};

/* the e730 recovery handshake. level 1: stop + ack; level >= 2: also write the KSM hardware configuration again and, with a render context, invalidate its queue
 * registration (g->rnd.hw[], .queues: the next render runs its full setup); ms = the wait per handshake step. 0 = complete, 1 = refused / timeout / not sent,
 * -1 = not ready (no ready boot with KSM). */
int agx_gpu_recover(struct agx_gpu *g, uint32_t level, uint32_t ms, const struct agx_gpu_hooks *h);

/* S9b: render staging and the run loop (core/agx_gpu_render.c; moved from the monitor's rnd_replay, rnd_run, rnd_event6, rnd_after_type4). The replay SET bytes
 * (the container: segments, relocation sites, user block) come from the caller: the monitor reads them from the stick (rnd_load), a driver from wherever it gets
 * them (AGX UNRESOLVED(replay-source) in the WDDM glue). The facts: #1099, #1100, #1110, #1120, #1121, #1289, #1366, #1397, #1408, #1409, #1416. */

/* The knobs the monitor selects today (struct agx_rnd cfg ids of agx_render.h), as fields; agx_gpu_render_params_default fills exactly the monitor's
 * defaults: a knob that was set by hand (g->rnd.cfg) or else the table default. A driver takes the defaults; the monitor passes the same, and may override a field. */
struct agx_gpu_render_params {
    uint32_t which;     /* 1 = TA only (stage A), 2 = TA + 3D (stages B, C): the jobs the wait is for */
    _Bool force_run;    /* stage C: both jobs run unless the SKIP_TA / SKIP_3D knobs were set by hand */
    uint32_t n;         /* the job number (the monitor's rnd_n after its ++): the stamp base is 0x5a5a1000 + 2n */
    uint32_t *ev6_seen; /* the caller's count of type-6 events answered so far (NULL: the loop keeps its own, answering nothing already seen is then not possible) */
    uint64_t grow;      /* knob GROW: 0 = the type-6 event is logged, not answered; 1 = answer "grown" after listing one more PM block; else answer "not grown" (devctl 8) */
    uint64_t pm_expose; /* knob PM_EXPOSE (0 when unset): PM blocks listed so far when none was exposed by an answer yet */
    uint64_t t4_wait;   /* knob T4_WAIT: ms to keep draining after the stamps for the firmware's type-4 event (0 = none) */
    uint64_t rec_after; /* knob REC_AFTER: after a type-4 with the firmware stopped itself (recover state 1), run the level-2 recovery */
    uint32_t chain_n;   /* CHAIN stage 1: passes kicked before this wait (0 / 1 = one job): LAT4 / JobStamps take one record per pass */
};
void agx_gpu_render_params_default(const struct agx_gpu *g, uint32_t which, struct agx_gpu_render_params *p);

/* The DRIVER's render-heap policy (the kernel driver's entry points: agx_gpu_rctx_create_policy, agx_gpu_light_render when it allocates, agx_gpu_submit_render[_ctx] for a heap that has a pool);
 * the monitor's own commands (`render 3` / 4..6 / 19, the multi tests) never call it: since the merge of a feature branch (2ad55dba) they have a growth default of their own
 * (agx_rnd_grow_plan / _apply, agx_render.h: gate on, reply on, 4 blocks listed, the maximum = what the EL2 pool holds, up to 128; `agxfw render 25 0` = the old knob defaults GROW 0, PM_BLOCKS 4,
 * PM_EXPOSE 0, TA_PMFLAG 0). `render 20 0` runs on the heap `render 3` allocated with that default (agx_gpu_render_policy_apply_run below: it has a pool, its knobs are kept).
 * Order (hardware, the task notes "Closing the partial render", image 4358cd56, labels pc-E3 / pc-E4): partial renders are AVOIDED, not recovered:
 *   1. the growth service is always on (GROW 1: event 6 is answered with a block; TA_PMFLAG 1 lets the firmware raise it at all, without it the firmware partial-renders instead of asking);
 *   2. the initial heap has headroom: knob 0x3001 = PM_BLOCKS (knob id 0x30, low byte 1 = "set"; default 4 blocks of 512 KiB = 2 MiB) = 96 (48 MiB): pc-E3, set 343 rb_geo_1m_256 (20 partial
 *      renders with the default heap) runs with S1+0x70 0 and the next job completes; pc-E4: PM_BLOCKS 96 with PM_EXPOSE 4, GROW 1, TA_PMFLAG 1: set 78 b3_geo100k answers 3 requests per job
 *      (6 in two jobs, replies status 0), S1+0x70 0, the second job completes;
 *   3. the level-1 recovery (agx_gpu_partial_recover) runs only when a partial render happened anyway (S1+0x70 != 0 after the job): unchanged, in agx_gpu_submit.c and agx_gpu_light.c.
 * The growth blocks come from the heap allocation itself, not from a separate pool: PM_BLOCKS blocks are allocated once (agx_rnd_alloc, ONE agx_alloc_coherent of PM_BLOCKS * 512 KiB), PM_EXPOSE of
 * them are listed at the start of every job (agx_rnd_pm_fill), and each answered request lists one more (agx_gpu_render_event6_reply; the count starts again at every job, agx_rnd_prepare).
 * When all PM_BLOCKS are listed and the firmware asks again, the reply says "not grown" (event6.no_block). That is NOT a safe outcome (the task notes: a refused request makes the firmware do a partial render with
 * empty lists, the picture is wrong, and the next job hangs without the level-1 recovery). The submit path's defined behaviour for a scene beyond the heap: the level-1 recovery when a partial render was
 * counted (S1+0x70 non-zero), then the SAME pass runs once more with growth OFF (GROW 0, TA_PMFLAG 0: partial renders + recovery, the hardware-proven slow path) and that run is the result
 * (res.grow_rerun, "rerun after refused growth"; hardware: the task notes Part A, the monitor's fallback re-run of the same job on six million-triangle sets, every picture PASS); the instance stays at growth
 * OFF for its following submissions (struct agx_rnd.grow_fallback). Without a counted partial render: AGX_EIO, AGX_SUBMIT_WHY_GROW_REFUSED, latched (not covered by the results).
 * Blocks a million-triangle scene needs (FACT, the task notes Part B, image 5f88d8e8, 128-block pool, growth service on with 4 blocks listed): the six million-triangle sets pass with no refusal, no
 * partial render and no recovery; sets 343 / 79 / 319 / 353 (256x256 and 1080p scenes) end with 67 blocks listed (63 requests), sets 337 / 347 (27 partial renders before) with 81 (77 requests); the
 * same 67 on set 343 under this policy (dn-16c, dn-17c: 3 requests from 64 listed). The policy's 96 blocks (64 listed + 32 growth) cover both: 81 < 96. Beyond 96 blocks the refusal handling above applies.
 * Memory per render instance (per context) under the policy: 48 MiB of contiguous coherent memory for the heap (AGX_UNRESOLVED(contiguous-alloc) of the Windows glue: ONE 48 MiB request per
 * instance, not 2 MiB), of which 32 MiB are listed at the start and 16 MiB (32 blocks) are the growth pool; it must also fit the instance's 64 MiB window (AGX_RND_S6_STRIDE) with the
 * render target and the other buffers (about 1 MiB without the target: a target above ~15 MiB makes agx_rnd_alloc return AGX_ENOMEM, a 1920x1080 RGBA8 target of 8 MiB fits); the 2 MiB
 * default heap left 62 MiB. The monitor's EL2 pool must hold it per instance (AGX_POOL_EXTRA_MB, 48 MiB per user context plus the device's own instance).
 * AGX UNRESOLVED(heap-split): the hardware proves the two ends (96 listed and no request on set 343; 4 listed and 3 requests per job on set 78) and two splits: 64 listed + 32 growth on set 343
 * (dn-16c, dn-17c: 3 requests, 67 blocks, PASS) and 4 listed + growth, which works the same (the task notes Part B: 4 listed, 63 / 77 requests, 67 / 81 blocks, no partial render, PASS; dn-16g: 4 of
 * 96 listed, 63 requests, 67 blocks); which split is best (the cost of listing 64 blocks at every job start against the request round trips) is not measured. The heap cannot be 96 listed AND a pool of
 * its own, because 128 blocks (64 MiB) do not fit the instance window. Change the two numbers below only with a hardware result. */
struct agx_gpu_render_policy {
    uint32_t heap_blocks;    /* PM_BLOCKS: blocks allocated (512 KiB each) */
    uint32_t listed_blocks;  /* PM_EXPOSE: blocks listed at the start of every job; heap_blocks - listed_blocks = the growth pool of one job */
    uint32_t grow;           /* GROW */
    uint32_t ta_pmflag;      /* TA_PMFLAG */
};
#define AGX_GPU_POLICY_HEAP_BLOCKS 96u
#define AGX_GPU_POLICY_LISTED_BLOCKS 64u
struct agx_gpu_render_policy agx_gpu_render_policy_driver(void);
/* bytes of the heap allocation / of the growth pool of one job under a policy (a block is the PM_BLOCK_BYTES default, 512 KiB) */
uint64_t agx_gpu_render_policy_heap_bytes(const struct agx_gpu_render_policy *p);
uint64_t agx_gpu_render_policy_pool_bytes(const struct agx_gpu_render_policy *p);
/* At instance creation, before agx_rnd_alloc: set the four knobs on cfg (a policy value replaces a hand value: the heap is allocated from it) */
void agx_gpu_render_policy_apply_create(struct agx_rnd_cfg *cfg, const struct agx_gpu_render_policy *p);
/* On an instance whose heap is already allocated (the device's own, made by `render 3` / agx_rnd_alloc with other knobs): the heap cannot change without a new boot (the GPU MMU is grow-only), so
 * only the growth service is switched on, and only when the heap HAS a pool (PM_EXPOSE set and below PM_BLOCKS: answering with no block to give would latch the submit path where an unanswered
 * request is a partial render that the level-1 recovery handles); a knob set by hand wins. Returns 1 when it set the knobs. */
_Bool agx_gpu_render_policy_apply_run(struct agx_rnd_cfg *cfg, const struct agx_gpu_render_policy *p);

/* S9b staging of an already loaded replay set: map its segments, relocate, set the knobs (agx_rnd_replay; mode as `render 9`); then, for an expected-image set,
 * the pre-pass images of the compared targets (agx_gpu_render_pre_set after agx_gpu_render_stage_off found where each target lies in the stage). */
agx_status agx_gpu_render_stage(struct agx_gpu *g, const void *img, size_t len, unsigned mode);
agx_status agx_gpu_render_pre_set(struct agx_gpu *g, const struct agx_rnd_pre *pre, unsigned n);
/* the stage offset of a captured GPU range in the staged replay (segment by captured VA); -1 when no segment holds all of it */
int64_t agx_gpu_render_stage_off(const struct agx_gpu *g, uint64_t gpu, uint32_t len);

/* The firmware's type-6 event (heap growth request): decode request number `seen` (agx_fwring_memreq_nth), and answer it with devctl 8 as p->grow says. The decode is separate
 * so that a host can log it before the reply goes out. The reply counts the request in the job counters of g->rnd (gj_req, gj_ok = grown, gj_denied = answered "not grown" because
 * no block was left, gj_unanswered = GROW 0); the monitor resets them at every job start and prints them, the submit path reads gj_denied. */
struct agx_gpu_event6 {
    _Bool answered;   /* p->grow != 0: a reply was attempted */
    _Bool grown;      /* the grown flag of the reply */
    _Bool no_block;   /* grown was asked for but no PM block could be listed: expose_st is why, the reply says "not grown" */
    agx_status expose_st;
    agx_status reply_st; /* push + kick of the reply */
};
/* request number `seen` (1-based, as g->fwr.memreqs counts; the newest when it is no longer kept or not seen): its dwords (n = the number they are, may be NULL) and its decode */
const uint32_t *agx_gpu_render_event6_dwords(const struct agx_gpu *g, uint32_t seen, uint32_t *n);
void agx_gpu_render_event6_decode(const struct agx_gpu *g, uint32_t seen, struct agx_rnd_grow *d);
void agx_gpu_render_event6_reply(struct agx_gpu *g, const struct agx_gpu_render_params *p, const struct agx_rnd_grow *d, struct agx_gpu_event6 *r);

/* The run: [knob overrides, hooks->staged] agx_rnd_prepare -> [hooks->before_kick] agx_rnd_kick of the TA then 3D (dependency type 1, stamps 0x5a5a1000 + 2n) -> restore the
 * SKIP knobs -> service up to ms 1-ms steps (poll both roles, drain, answer new type-6 events, [hooks->on_poll]) until the stamps of p->which arrived -> the T4 wait
 * -> the stamps. A refused prepare / kick: AGX_GPU_RENDER_NOT_SENT with res->send_st, nothing waited for. The verdict (stamps are not pixels, #1366) is the caller's. */
enum agx_gpu_render_outcome {
    AGX_GPU_RENDER_DONE,      /* the stamps of p->which arrived (or not: res->done says; the loop is over either way) */
    AGX_GPU_RENDER_NOT_READY, /* no render context / queues (agx_rnd_alloc, agx_gpu_render_queues first) */
    AGX_GPU_RENDER_NOT_SENT
};
struct agx_gpu_render_hooks {
    uint32_t *drained;                                         /* += drained ring entries; may be NULL */
    const struct agx_gpu_hooks *recover;                       /* for the REC_AFTER recovery; may be NULL */
    void (*staged)(void *ctx);                                 /* knobs overridden, before the prepare */
    void (*before_kick)(void *ctx);                            /* prepared, before the kick */
    void (*on_event6)(void *ctx, const struct agx_rnd_grow *d);              /* before the reply */
    void (*on_event6_done)(void *ctx, const struct agx_gpu_event6 *r);       /* after the reply */
    void (*on_poll)(void *ctx, uint32_t t, uint32_t faults0);  /* after every service step (t = ms into the run), and once more after the loop */
    void (*on_type4)(void *ctx, uint32_t new_faults, uint32_t recover_state);  /* agx_gpu_render_after_type4 */
    void (*on_rec_after)(void *ctx, int rc);
    void *ctx;
};
struct agx_gpu_render_res {
    agx_status send_st;
    uint32_t steps;      /* ms the service loop ran */
    uint32_t events;     /* gfx event words seen */
    uint32_t stamps[4];  /* agx_fwring_take_stamps (type-1 masks) */
    uint32_t faults0;    /* the type-4 count at the kick */
    _Bool done;          /* the stamps arrived */
    uint32_t t4_steps;   /* ms the T4_WAIT loop ran after the stamps */
    uint64_t k0, k1, k2; /* agx_now_ticks: after prepare (before the kick), when the stamp loop ended, when the T4 loop ended */
    uint64_t kp;         /* PERF.md: agx_now_ticks before agx_rnd_prepare */
    _Bool user_fault;    /* FAULTREC: the stamp wait ended early because the GPU MMU latched a NEW fault attributed to this instance's user context (no type-4 event, no stamps) */
    uint32_t fault_ctx;  /* its context id (status bits 22:17) */
    uint64_t fault_va;   /* its address */
    _Bool fault_stop;    /* FAULTREC3: the stamp wait ended early because a type-4 event arrived and the firmware stopped itself (REC_ST 1) in a user context: no stamps will come */
};
enum agx_gpu_render_outcome agx_gpu_render_run(struct agx_gpu *g, const struct agx_gpu_render_params *p, uint32_t ms, const struct agx_gpu_render_hooks *h,
                                               struct agx_gpu_render_res *res);
/* #1121: every completed render so far raised one firmware type-4 event with zero fault registers and left the firmware stopped (recover state 1). With new type-4
 * events since faults0: [on_type4], and with p->rec_after and state 1 the level-2 recovery, then [on_rec_after(rc)]. Returns 1 when there were new events. */
int agx_gpu_render_after_type4(struct agx_gpu *g, uint32_t faults0, const struct agx_gpu_render_params *p, const struct agx_gpu_render_hooks *h);

/* The shared tail of a driver render job (agx_gpu_light_render and agx_gpu_submit_render): the replay is staged and the knobs are set; this runs stage C with the default
 * parameters (force_run, stamps 0x5a5a1000 + 2 * job_n), answers only the type-6 events that arrive during this job (the counter starts at g->fwr.memreqs: earlier events
 * belong to earlier work, F7 of the review), and finishes with the type-4 tail (REC_AFTER recovery, #1121). run_hooks (may be NULL) are the hooks of the run loop only. */
struct agx_gpu_job_res {
    _Bool done;        /* both stamps arrived */
    uint32_t steps;    /* ms the service loop ran */
    uint32_t faults;   /* g->fwr.faults after the job */
    uint32_t new_faults;
    int rec_after;     /* -1: no recovery ran after the job, else agx_gpu_recover's return (0 = the handshake completed) */
    agx_status send_st;/* NOT_SENT / NOT_READY: why (AGX_EPOLICY for not ready) */
    _Bool sent;        /* the kicks went out (false: nothing was waited for) */
    uint32_t t4_steps; /* ms the T4_WAIT loop ran */
    uint64_t k0, k1, k2, k3; /* agx_now_ticks: kick, stamps seen, T4 loop end, job end */
    uint64_t kp;             /* PERF.md: agx_now_ticks before agx_rnd_prepare (kp -> k0 = the prepare) */
    _Bool user_fault;  /* FAULTREC: not done, and the GPU MMU latched a new fault attributed to this instance's user context (agx_gpu_render_res.user_fault) */
    uint32_t fault_ctx;
    uint64_t fault_va;
    _Bool fault_stop;  /* FAULTREC3: not done, and the wait ended on a type-4 event with the firmware stopped by itself (agx_gpu_render_res.fault_stop) */
    _Bool selfstop;    /* KMDLATCH K2: done, no type-4 counted, and REC_ST reads 1 after the stamps: the firmware is parked without a host ack */
    uint32_t s2_54, s1_70; /* PM state buffer S2+0x54 / S1+0x70 (the partial-render indicators), read right after the wait loop and BEFORE the type-4 tail, whose recovery may clear them
                              (valid when sent). AGX UNRESOLVED(partial-indicator-order): that the firmware has written S2+0x54 by the time the 3D stamp is visible is not proven; a
                              job that stamps and writes the word later is read as 0 here. */
};
void agx_gpu_render_job(struct agx_gpu *g, uint32_t job_n, uint32_t ms, const struct agx_gpu_render_hooks *run_hooks, struct agx_gpu_job_res *res);

/* CHAIN stage 1 (RE-ANSWER-PERFPIPE.md section 2): the passes of a chained blob. agx_gpu_chain_begin starts a chain on the instance that is g->rnd (it must have chain.n >= 2); agx_gpu_chain_kick prepares pass `slot` in its
 * own slot (agx_rnd_prepare_slot) and rings the doorbells (agx_rnd_kick) WITHOUT waiting: the stamp values are 0x5a5a1000 + 2 * job_n, one job number per pass, the kick-ring TS and the parents carry the order
 * (TA <- previous 3D and own previous TA, 3D <- its TA and own previous 3D; the caller sets DEP_TA / DEPT_TA 1 in the knobs). The first kick takes the type-4 / MMU-fault baselines of the whole chain. A refused prepare /
 * kick returns its status with that slot untouched by the firmware (the earlier passes are in flight: the caller waits for them). agx_gpu_chain_wait selects slot 0, runs the stamp loop ONCE for the last kicked
 * pass (event 6 of any slot is answered in it, by HW-buffer ID), reads S2+0x54 / S1+0x70 of EVERY kicked slot before the type-4 tail, and finishes with the tail of agx_gpu_render_job (selfstop read once, the type-4 /
 * REC_AFTER tail once). res is filled like agx_gpu_render_job's (s1_70 / s2_54 = the sum over the slots; done = the last pass's stamps). Never reruns anything. */
struct agx_gpu_chain {
    struct agx_gpu_render_params p;
    struct agx_gpu_render_hooks h;
    struct agx_gpu_render_res rr;
    uint32_t ev6_seen;
    uint64_t fst0, faw0;
    unsigned kicked;                       /* passes kicked so far = the slots used, 0 .. chain.n - 1 */
    uint32_t s1[AGX_RND_CHAIN_SLOTS], s2[AGX_RND_CHAIN_SLOTS]; /* per slot, as read by agx_gpu_chain_wait */
};
void agx_gpu_chain_begin(struct agx_gpu *g, struct agx_gpu_chain *c, const struct agx_gpu_render_hooks *run_hooks);
agx_status agx_gpu_chain_kick(struct agx_gpu *g, struct agx_gpu_chain *c, uint32_t job_n, unsigned slot);
void agx_gpu_chain_wait(struct agx_gpu *g, struct agx_gpu_chain *c, uint32_t ms, struct agx_gpu_job_res *res);
/* 1 when the 3D stamp of pass `slot` of the chain that ran last has been reached (the stamp word of the 3D queue, compared in 32-bit order against that pass's value: the stamps of a queue are written in order, so the
 * last one proves all of them); 0 for a slot that was never kicked */
_Bool agx_gpu_chain_reached(const struct agx_gpu *g, unsigned slot);

/* The recovery after a job with partial renders (hardware: the task notes X1 / X1b / X1c / R1 on image dbe1b5d5 / 2df0bcad, the task notes "User-context render on 2df0bcad" N5; gpudb
 * #1896 / #1899). After a render job whose counter S1+0x70 (s1_70, as agx_gpu_render_job read it) is non-zero, the FIRST TA job kicked after it hangs (no TA stamp), in ANY context and on
 * ANY queue (same instance, another user context, context 0), and the job after that one runs (the task notes "Context separation", lists V0..V9 on 4358cd56: hypothesis H1; registration
 * time, idle gap, numeric order of context / queue / ID and context class 0 excluded), unless the firmware has reset the GPU side in between with the level-1 handshake (agx_gpu_recover
 * level 1: stop + ack, about 1.9 ms; the queue registration stays); an idle power-off between the jobs does NOT clear the state (R1). Hardware-proven as the monitor's automatic recovery
 * (`agxfw render 22`, default ON and quiet since 0d3cce5a): regression of 394 sets, 9 sets with 143 partial renders, every recovery COMPLETE in about 2.7 ms, every following job ran
 * trigger there = a job that completed (both stamps), S1+0x70 read after the type-4 tail, REC_ST 0, level 1, 3000 ms.
 * Between jobs only: level 1 kills jobs in flight. s1_70 == 0: nothing is done (AGX_PREC_NONE). The handshake state (REC_ST) must be 0, as in the monitor's experiment; otherwise nothing is
 * sent (AGX_PREC_BUSY). AGX_PREC_FAILED = agx_gpu_recover did not complete. h = struct agx_gpu_prec_hooks below (its recover member = the hooks of agx_gpu_recover), may be NULL. Counts the completed recoveries in g->partial_rec_n.
 * Not covered by the results: S2+0x54 non-zero with S1+0x70 zero (the callers keep refusing it: AGX UNRESOLVED(partial-state)). */
enum agx_gpu_prec {
    AGX_PREC_NONE,   /* no partial renders (s1_70 == 0): nothing ran */
    AGX_PREC_DONE,   /* the level-1 recovery completed: the next job may start */
    AGX_PREC_BUSY,   /* due, but the handshake state was not 0: not run */
    AGX_PREC_FAILED  /* due and run, did not complete */
};
/* Optional observer of agx_gpu_partial_recover (all members may be NULL / the pointer itself may be NULL: the core then logs its own two lines). The monitor's automatic recovery
 * (`agxfw render 22`, rnd_rec_partial, merged from a feature branch / a feature branch) times the agx_gpu_recover call between `before` and `after`, mutes the recovery's own lines
 * there unless `render 22 2` (before / after: the console cost 2.3 s against 1.9 ms for the handshake), and prints its own lines, with its own prefix and the times. g->prec_obs passes the
 * same hooks to the core's own callers (submit / light path). */
struct agx_gpu_prec_hooks {
    const struct agx_gpu_hooks *recover;                   /* the hooks of agx_gpu_recover */
    void (*busy)(void *ctx, uint32_t s1_70, uint32_t st);  /* due but not run (AGX_PREC_BUSY), st = the handshake state: replaces the core's "NOT run" line */
    void (*before)(void *ctx);                             /* right before agx_gpu_recover */
    void (*after)(void *ctx, uint32_t s1_70, int rc);      /* right after it (rc = its return): replaces the core's result line */
    void *ctx;
};
enum agx_gpu_prec agx_gpu_partial_recover(struct agx_gpu *g, uint32_t s1_70, const struct agx_gpu_prec_hooks *h);

/* ---- U1 of the third driver-night list: one render instance per submitter ----
 * A render instance (struct agx_rnd: its 16 buffers, knobs, queue pair, replay staging, job counter) belongs to ONE user context. The device keeps its own instance in g->rnd (context 0
 * unless the CTX knob says otherwise: the monitor's single-instance `agxfw render` family and the driver's first-light path); every further submitter gets a struct agx_gpu_rctx made by
 * agx_gpu_rctx_create, the code that was the monitor's mu_slot_setup (agx_fwboot.c, `agxfw render 20 <test a>`), lifted unchanged in what it does and in the order of its steps.
 * Hardware: two instances in two user contexts render at once and one after the other, with
 *   - the kick queues (KQ_TA, KQ_3D) mapped in context 0 ONLY (the firmware's kick state machine reads them through context 0),
 *   - the TA / 3D records, channel pages, PMS / PML / PMB, RTM and the context-store buffer mapped in context 0 AND in the user context at the same address,
 *   - the stream, arrays, target, user buffers and the replay segments in the user context only,
 * every instance in its own 64 MiB window of range 6 (AGX_RND_S6_BASE + slot * AGX_RND_S6_STRIDE), its own queue pair (3 + 2 * slot, 4 + 2 * slot) and its own HW-buffer ID (1 + slot) for the PM heap.
 * Only slots 0 and 1 (contexts 1 and 2) ran on hardware: AGX UNRESOLVED(more-than-two-render-contexts). The mapping rule is implemented once, in agx_rnd_alloc (core/agx_render.c: guat / win6 / c0_mask). */
#define AGX_GPU_RCTX_MAX AGX_RND_S6_SLOTS
struct agx_gpu_rctx {
    struct agx_rnd rnd;   /* the instance. agx_gpu_rctx_enter swaps it with g->rnd so that every function that works on g->rnd (staging, jobs, event 6, partial recovery) runs on it */
    unsigned slot;        /* 0 .. AGX_GPU_RCTX_MAX - 1: window, queue pair and HW-buffer ID are derived from it */
    unsigned ctx;         /* the user context 1 .. AGX_GPU_UCTX_N */
    uint32_t hwbuf;       /* HW-buffer ID of the PM heap (PM_PAGES knob): a type-6 growth request names it, agx_gpu_rctx_events routes by it */
    _Bool ready;          /* context made, buffers allocated, channels completed */
    _Bool parked;         /* agx_gpu_rctx_destroy ran: the slot keeps its kernel-side buffers and its two channels, the user context's record is removed; agx_gpu_rctx_create* on the SAME slot and context reuses it */
    uint32_t owners;      /* how many owners this slot has had (1 after the first create, +1 per reuse) */
    _Bool resume;         /* agx-p1: a create of this slot failed before its channels were set up; the next create keeps rnd (its reservation and finished buffers) and resumes agx_rnd_alloc */
    uint32_t retries;     /* failed resumes so far (AGX_RSLOT_RETRY -> BROKEN after AGX_GPU_RCTX_RETRIES) */
};
/* what agx_gpu_rctx_create did to the context, for the host's log (the monitor prints the lines of `agxfw ctx`) */
enum agx_gpu_rctx_ctx_ev {
    AGX_RCTX_CTX_REFUSED,  /* no such context id or no generated layout */
    AGX_RCTX_CTX_CREATED,  /* agx_gpu_ctx_create: st */
    AGX_RCTX_CTX_INSTALLED,/* agx_gpu_ctx_install: st, rec = the TTBAT record words */
    AGX_RCTX_CTX_EXISTS,   /* the context's tables exist in this boot: kept */
    AGX_RCTX_CTX_READY,    /* the context is usable for the instance */
    AGX_RCTX_CTX_REUSED    /* a parked slot's context record was written again (agx_gpu_ctx_unpark: replace + CPU TLBI by ASID): st, rec = the TTBAT record words */
};
struct agx_gpu_rctx_hooks {
    void (*on_ctx)(void *ctx, unsigned id, enum agx_gpu_rctx_ctx_ev ev, agx_status st, const uint64_t rec[2]);
    void (*on_alloc)(void *ctx, const struct agx_gpu_rctx *rc, agx_status st); /* after agx_rnd_alloc (buffers allocated and mapped when st == AGX_OK); the instance is g->rnd while the hook runs (rc->rnd holds the device's own) */
    void *ctx;
    /* after the instance's knobs (step 2) and before its allocation, a new instance only (not a parked one's reuse): r = the instance (rc->rnd, not swapped in); the host may set knobs of its own. The monitor's multi
     * tests choose their heap here (merge of a feature branch 2ad55dba, their growth default); NULL = nothing */
    void (*on_knobs)(void *ctx, struct agx_rnd *r);
};
struct agx_gpu_rctx_res {
    agx_status ctx_st;     /* the context step (AGX_OK, or the failing create / install status; AGX_EINVAL = refused, AGX_EPOLICY = device not ready) */
    agx_status alloc_st;   /* agx_rnd_alloc (valid when the context step passed) */
    agx_status chan_st;    /* agx_rnd_chan_setup (valid when alloc passed) */
    _Bool alloc_done, chan_done; /* which steps ran */
    uint32_t steps;        /* ms the channel wait ran */
    uint32_t drained;      /* ring entries drained during it */
};
/* Make the instance of `slot` in user context `ctx` (created and installed when it does not exist: own tables, mirror level 1 = the compute-proven set, no invalidate on creation):
 *   1. the context (hooks->on_ctx), 2. the knobs (those of `inherit` that the monitor's operator set - RT_SENTINEL, CLEAR_RGBA, RPL_TAG, SKIP_TA, SKIP_3D - SKIP_* default 0 = the job runs; CTX, Q_TA,
 *   Q_3D, PM_PAGES from the slot), 3. guat / win6, agx_rnd_alloc, 4. agx_rnd_chan_setup and the wait for the channel records (up to ms 1-ms steps), queues = they completed.
 * rc is cleared first (after step 1 passed). The caller stages a replay afterwards with agx_gpu_rctx_enter / agx_gpu_render_stage / agx_gpu_rctx_leave. rc->ready = all four steps passed.
 * Nothing is released on failure (the GPU MMU is grow-only while the firmware runs). Returns AGX_OK when ready, else the first failing status. */
agx_status agx_gpu_rctx_create(struct agx_gpu *g, struct agx_gpu_rctx *rc, unsigned slot, unsigned ctx, const struct agx_rnd_cfg *inherit, uint32_t ms,
                               const struct agx_gpu_rctx_hooks *h, struct agx_gpu_rctx_res *res);
/* The same with the driver's heap policy (agx_gpu_render_policy_driver): step 2 also sets PM_BLOCKS, PM_EXPOSE, GROW and TA_PMFLAG from `pol` (replacing any inherited or hand value: the heap of step 3 is allocated
 * from them). pol == NULL is agx_gpu_rctx_create exactly (the monitor's multi tests, which keep their knob defaults). The kernel driver and the monitor's `render 23` pass the policy. A heap that does not fit
 * the instance window or the pool makes step 3 return AGX_ENOMEM (nothing is released, no retry with a smaller heap is possible: the GPU MMU is grow-only). */
agx_status agx_gpu_rctx_create_policy(struct agx_gpu *g, struct agx_gpu_rctx *rc, unsigned slot, unsigned ctx, const struct agx_rnd_cfg *inherit, uint32_t ms,
                               const struct agx_gpu_rctx_hooks *h, struct agx_gpu_rctx_res *res, const struct agx_gpu_render_policy *pol);
/* swap the instance with g->rnd (call twice = back); g->rnd's own content is parked in rc->rnd meanwhile. Not reentrant, one instance in at a time */
void agx_gpu_rctx_enter(struct agx_gpu *g, struct agx_gpu_rctx *rc);
void agx_gpu_rctx_leave(struct agx_gpu *g, struct agx_gpu_rctx *rc);
/* Destroy = PARK (K1 of the fourth driver-night list). It is a REUSE scheme, not a release: what the hardware results support is the compute-context destroy / create cycle (test c: record removed, CPU TLBI by
 * ASID, the record written again with the replace mode, 20 rounds, constant leak line) and that a context's record can be removed under an idle instance; no channel teardown message is known and the
 * context-0 mappings of the instance (kick queues, records, PM state, RTM, channel pages and the firmware-side FW9 maps) are grow-only while the firmware is live. So: the instance keeps its slot, its context id
 * (the render channels were registered with it, record 0xf +0x32), queue pair, HW-buffer ID, window and buffers; the context's TTBAT record is removed and the CPU TLBI by ASID run (agx_gpu_ctx_park), the
 * user-half mappings are unmapped and everything a later owner could read is zeroed (agx_rnd_park), rc->parked = 1, rc->ready = 0. agx_gpu_rctx_create[_policy] on the parked slot (same slot, same context,
 * knobs that give the same buffer sizes) writes the record again (agx_gpu_ctx_unpark) and starts a new owner: nothing is allocated, nothing grows.
 * NOT proven on hardware: that the render channels of a parked slot accept a job after the record was removed and written again (`agxfw render 23` destroy, then a submit on the slot is the experiment);
 * that the TLBI by ASID reaches the GPU's translation caches for a render context (only compute and test d showed the record's removal take effect); the render-channel release itself:
 * AGX UNRESOLVED(render-channel-release). The tables of a parked context are kept (a context id is never freed while the firmware is live).
 * Statuses: AGX_EAGAIN = the instance's last job has not stamped (nothing changed); AGX_EINVAL = not created / already parked; AGX_EUNRESOLVED = the OS layer has no tlbi_asid hook (Windows today: AGX UNRESOLVED(tlbi_asid
 * under Windows)), nothing changed, the instance stays usable; a record-removal failure status otherwise. */
agx_status agx_gpu_rctx_destroy(struct agx_gpu *g, struct agx_gpu_rctx *rc);
/* remove the user context's record + CPU TLBI by ASID and clear its state (the destroy step of `agxfw render 20` test c); AGX_OK = gone (g->uctx[id-1] zeroed, ctx_att bit cleared) */
agx_status agx_gpu_ctx_remove(struct agx_gpu *g, uint32_t id);
/* ---- K2 of the fourth driver-night list: the slots of the WDDM glue (one render instance per DXGK context) ----
 * A pool of the instances a driver may hand out, so that the glue stays thin over host-tested code. Slot k = context id k + 1 = queue pair 3 + 2k / 4 + 2k = HW-buffer ID k + 1 (the pairing that ran on hardware).
 * AGX_GPU_RCTX_PROVEN = 2: only slots 0 and 1 ran on hardware; the core would build up to min(AGX_GPU_RCTX_MAX, AGX_GPU_UCTX_N) = 3 in the driver's build, but
 * a third context has never run: AGX UNRESOLVED(more-than-two-render-contexts). The pool's limit is therefore 2; creating a third simultaneous context fails with AGX_EPOLICY (a policy limit, not a hardware fact)
 * and a log line "agx: render contexts: the limit of 2 simultaneous contexts is reached ...". Memory per context: the driver policy's 48 MiB heap + the instance's buffers (agx_gpu_render_policy_driver).
 * acquire: the lowest PARKED slot (a destroyed context's instance, reused: K1) else the lowest never-made slot below the limit. release: agx_gpu_rctx_destroy; success = PARKED (reusable); AGX_EAGAIN (its last job has not
 * stamped), AGX_EUNRESOLVED (no tlbi_asid hook: the Windows glue today) or any other failure = ORPHAN: the instance is not handed out again in this boot (it was not scrubbed), the slot is lost. A failed FIRST create = BROKEN
 * (buffers may be half allocated and are never released while the firmware is live). Not thread safe: the glue serialises create / destroy / submit with its submit gate. */
#define AGX_GPU_RCTX_PROVEN 2u
/* AGX_RSLOT_DYING (contexts task, 2026-11-24): the owner is gone but the slot could not be parked yet (its last job has not stamped, or the glue could not take the device gate): it is retried by
 * agx_gpu_rctx_pool_reap, at every acquire and at the stop; it counts against the limit meanwhile. Before this state such a slot was lost for the boot (ORPHAN), which is how a process that exited
 * with a job in flight used up the pool. */
/* AGX_RSLOT_RETRY (agx-p1, M2-PREP 61: every failed create lost its slot until all 31 were gone): the create failed before the instance's channels were set up (agx_rnd_alloc ran out of memory,
 * VA or extents). Nothing about the slot was told to the firmware, so the slot keeps its half-made instance and the next acquire resumes it (agx_rnd_alloc continues at the first unfinished buffer).
 * After AGX_GPU_RCTX_RETRIES failed resumes it becomes BROKEN. A create that failed before anything was allocated leaves the slot FREE. */
enum agx_gpu_rslot_state { AGX_RSLOT_FREE = 0, AGX_RSLOT_LIVE, AGX_RSLOT_PARKED, AGX_RSLOT_ORPHAN, AGX_RSLOT_BROKEN, AGX_RSLOT_DYING, AGX_RSLOT_RETRY };
#define AGX_GPU_RCTX_RETRIES 4u
/* m1b: the array holds every slot the build can make (min(AGX_GPU_RCTX_MAX, AGX_GPU_UCTX_N) = 3 here); the LIMIT of simultaneous contexts is AGX_GPU_RCTX_PROVEN by default and the glue's registry
 * value MaxRenderCtx may raise it up to the array size (agx_gpu_rctx_pool_set_limit): a hardware experiment, not a proven number. */
#define AGX_GPU_RCTX_SLOTS (AGX_GPU_UCTX_N < AGX_GPU_RCTX_MAX ? AGX_GPU_UCTX_N : AGX_GPU_RCTX_MAX)
struct agx_gpu_rctx_pool {
    struct agx_gpu_rctx rc[AGX_GPU_RCTX_SLOTS];
    uint8_t state[AGX_GPU_RCTX_SLOTS]; /* enum agx_gpu_rslot_state */
    unsigned limit;                    /* simultaneous contexts: AGX_GPU_RCTX_PROVEN by default, at most AGX_GPU_RCTX_SLOTS */
    uint32_t stop_live;                /* SLOTPARK2: bit k = slot k was LIVE or DYING when park_all ran (the others parked earlier: released by their owners) */
    uint32_t carried;                  /* SLOTPARK2: bit k = the last agx_desc_capture_rctx carried slot k */
};
/* SECS0: bring the render slot `rc` (created, parked or adopted; its user context is rc->ctx) in line with the policy words g->render_user_off / g->ksm_user_off: unmap what they keep out of the
 * user context, map what they add, invalidate the context, and log the masks and VAs (`why` = "create" / "adopt" / "reuse"). Returns the number of buffers changed, -1 on an error (the slot is then unusable). */
int agx_gpu_rctx_reconcile(struct agx_gpu *g, struct agx_gpu_rctx *rc, const char *why);
/* Slots below AGX_GPU_RCTX_FULL_SLOTS get the policy the caller passes (the driver's 48 MiB heap); the others a light heap (AGX_GPU_POLICY_LIGHT_*). The sizes of a slot never change (a parked
 * slot is reused only with the buffer sizes it was made with), so the split is by slot number.
 * pool-001 (CONTEXTS.md section 9): a render slot cost 53.6 MiB of contiguous memory (heap 48 MiB + RTM 4 MiB + OPB 1 MiB + kick queues and small buffers 0.6 MiB), the boot's fixed part is 136 MiB (128 MiB of it the
 * UMA pool), so the 256 MiB reserved range held two slots. Light heap now 16 blocks = 8 MiB, 4 listed at the job start (2 MiB = halGetDefaultParameterBufferSizeMin, gpudb #1088, macOS's starting
 * parameter buffer) + 12 for growth (event 6): a light slot is about 13.7 MiB. 4 listed + growth is the hardware-proven split; a pass that needs more than 16 blocks
 * takes the partial-render path (the level-1 recovery), so a heavy scene is slower in a light slot, not wrong. Slot 0 keeps the full heap: the first GPU process of a boot (or the one that reuses
 * slot 0 after it) gets the 96 blocks. AGX UNRESOLVED(light-heap): not run on hardware. */
#define AGX_GPU_RCTX_FULL_SLOTS 1u
#define AGX_GPU_POLICY_LIGHT_HEAP_BLOCKS 16u
#define AGX_GPU_POLICY_LIGHT_LISTED_BLOCKS 4u
/* the policy a slot is made with, from the caller's base policy */
struct agx_gpu_render_policy agx_gpu_rctx_slot_policy(const struct agx_gpu_render_policy *base, unsigned slot);
/* set the limit (clamped to 1 .. AGX_GPU_RCTX_SLOTS); returns the value in force */
unsigned agx_gpu_rctx_pool_set_limit(struct agx_gpu_rctx_pool *p, unsigned n);
void agx_gpu_rctx_pool_init(struct agx_gpu_rctx_pool *p);
unsigned agx_gpu_rctx_pool_live(const struct agx_gpu_rctx_pool *p); /* slots in state LIVE */
agx_status agx_gpu_rctx_pool_acquire(struct agx_gpu *g, struct agx_gpu_rctx_pool *p, const struct agx_rnd_cfg *inherit, uint32_t ms, const struct agx_gpu_render_policy *pol,
                                     struct agx_gpu_rctx **out, struct agx_gpu_rctx_res *res);
agx_status agx_gpu_rctx_pool_release(struct agx_gpu *g, struct agx_gpu_rctx_pool *p, struct agx_gpu_rctx *rc);
/* slots in state DYING: owner gone, park retried by reap */
unsigned agx_gpu_rctx_pool_dying(const struct agx_gpu_rctx_pool *p);
/* retry the park of every DYING slot; returns the number still DYING (their last job has not stamped). A slot whose park fails otherwise becomes ORPHAN */
unsigned agx_gpu_rctx_pool_reap(struct agx_gpu *g, struct agx_gpu_rctx_pool *p);
/* the stop: park every LIVE and DYING slot (nothing submits any more, the owners are being torn down with the device) so that the detach carries them over; returns the number that could not be parked */
unsigned agx_gpu_rctx_pool_park_all(struct agx_gpu *g, struct agx_gpu_rctx_pool *p);
/* SLOTPARK: park_all retries a slot whose last job has not stamped every AGX_GPU_RCTX_STOP_STEP_US for up to AGX_GPU_RCTX_STOP_WAIT_US (the stop only; a hung job keeps it DYING) */
#define AGX_GPU_RCTX_STOP_WAIT_US 200000u
#define AGX_GPU_RCTX_STOP_STEP_US 1000u
/* SLOTPARK: at the attach, after the adopt: every FREE slot whose range-6 window context 0 still maps was made by an earlier instance of this firmware boot and not carried over (its queue
 * pair is registered): BROKEN (quarantined, never handed out: a second registration crashed the firmware, G-SWAP 162). Returns the number. The acquire keeps the same test. */
unsigned agx_gpu_rctx_pool_quarantine_stale(struct agx_gpu *g, struct agx_gpu_rctx_pool *p);
/* bytes of the reserved pool the next acquire would take for its heap: 0 when a PARKED slot below the limit is reused, UINT64_MAX when no slot is available (limit reached) */
uint64_t agx_gpu_rctx_pool_next_heap_bytes(const struct agx_gpu_rctx_pool *p, const struct agx_gpu_render_policy *base);
/* POOLLEAK.md: what the render side holds in the reserved pool, for the log line of a refused CreateContext (the pool itself does not know its consumers). Bytes are the sizes of the buffers
 * the instances own (a block may sit in the Mm overflow instead of the pool: ovf_* of agx_os_wdm tells), not a walk of the pool. */
struct agx_gpu_pool_use {
    unsigned live, parked, other;      /* slots by state: LIVE, PARKED, any other state that holds buffers (DYING / RETRY / ORPHAN / BROKEN) */
    uint64_t slot_bytes;               /* the render buffers of those slots (heap, RTM, queues, records) */
    uint64_t dev_bytes;                /* the device's own render instance (g->rnd) */
    uint64_t replay_arena, replay_own; /* replay staging blocks held by the device instance and the slots (kept for the boot) */
};
void agx_gpu_rctx_pool_use(const struct agx_gpu *g, const struct agx_gpu_rctx_pool *p, struct agx_gpu_pool_use *u);
/* the instance a type-6 request belongs to: the one whose hwbuf equals the request's HW-buffer ID, or (CHAIN stage 1) the ID of one of its extra slots; -1 = none or ambiguous. *slot (may be NULL) = the slot of
 * that instance the ID names (0 = its own buffers, the only one without a chain) */
int agx_gpu_rctx_pick_owner_slot(uint32_t hwbuf_id, struct agx_gpu_rctx *const *rc, unsigned n, unsigned *slot);
int agx_gpu_rctx_pick_owner(uint32_t hwbuf_id, struct agx_gpu_rctx *const *rc, unsigned n);
struct agx_gpu_rctx_ev6_hooks {
    /* a request that no instance owns: not answered (n = the request's ordinal, slot = the HW-buffer ID it names) */
    void (*on_unowned)(void *ctx, uint32_t n, uint32_t slot);
    /* a request answered by the owner (agx_gpu_render_event6_reply on the instance's own knobs): the request's words, its ordinal, the decoded request and the reply */
    void (*on_served)(void *ctx, struct agx_gpu_rctx *rc, const uint32_t *memreq, uint32_t n, const struct agx_rnd_grow *d, const struct agx_gpu_event6 *r);
    void *ctx;
};
/* serve the type-6 events that arrived since *seen (g->fwr.memreqs), each by the instance it names; returns the number nobody owns. Several instances' jobs may be in flight. */
unsigned agx_gpu_rctx_events(struct agx_gpu *g, struct agx_gpu_rctx *const *rc, unsigned n, uint32_t *seen, const struct agx_gpu_rctx_ev6_hooks *h);

#endif
