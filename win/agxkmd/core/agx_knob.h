// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Runtime knobs (FULLRESET.md Q5): a small set of registry parameters that the driver may change while it runs, through the control device
 * (IOCTL_AGXSYS_KNOB, `agxlog -k Name=Value`), instead of a registry write plus a device restart or a reboot.
 *
 * Only parameters whose value is read again for every job are listed. Each one has a copy in the running adapter that StartDevice fills from the
 * registry (agx_wddm.c, the block after agx_params_read); a runtime set writes that copy and the agx_params field, so a later StartDevice of the
 * same instance sees the same value. The registry is not written: the next boot and the next instance start from the registry again.
 *
 * Pure: no OS call, no log. The glue does the locking (the job mutex, so no job sees half a change) and the log line. */
#ifndef AGX_KNOB_H
#define AGX_KNOB_H

#include <stdint.h>

enum agx_knob_id {
    AGX_KNOB_UMA_RESERVE_FIXED, /* g.uma_reserve_fixed (UMA) */
    AGX_KNOB_REC_PB_RELEASE,    /* g.rec_pb_release (FWREC2.md Q1) */
    AGX_KNOB_REC_KEEP_QUEUES,   /* g.rec_keep_queues (FWREC.md Q4) */
    AGX_KNOB_KICK_SPIN_US,      /* g.kick_spin_us (PERF.md) */
    AGX_KNOB_KICK_ONCE,         /* g.kick_once */
    AGX_KNOB_ICACHE_INV,        /* g.icache_inv_off / g.icache_wait_last (ICACHE.md, PERF.md section 6) */
    AGX_KNOB_ICACHE_SKIP,       /* g.icache_skip_same (PERF.md section 8) */
    AGX_KNOB_RTM_ZERO_NEED,     /* g.dev.rtm_zero_need (PERF.md item 1) */
    AGX_KNOB_CACHE_SCOPE,       /* g.cache_scope (PERF.md items 2 and 3) */
    AGX_KNOB_DEVCTL_PWR_COOKIE, /* g.devctl_no_pwr_cookie (inverted) */
    AGX_KNOB_REFUSE_SUBMIT,     /* prm.refuse_submit: refuse the Nth submission counted from the set (026 test hook) */
    AGX_KNOB_TEST_INJECT,       /* TDRDISP test hook, one shot: 1 = the next submission is not run and counts as hung (dxgkrnl's TDR follows), 2 = it is not run and ends as a GPU fault latch; 3 / 4 = the same on the next submission of a process that is not dwm.exe */
    AGX_KNOB_PSNAP,             /* g.s6.psnap: SECS6 P-SNAP, one line before and after every job (read only) */
    AGX_KNOB_UMA_GUARD,         /* g.s6.uma_guard: SECS6 UmaGuard, 0 off, 1 check and log, 2 check and repair at every change of the submitting context */
    AGX_KNOB_RFAULT_ATTR,       /* g.s6.rfault_attr: SECS6 RFaultAttr, attribute a render fault-stop to its context (the FAULTREC kill path) */
    AGX_KNOB_BANK1_DUMP,        /* SECNEXT: a trigger: the value is stored; the glue acts on a set of 1 and clears it. Set 1 = print the read-only bank-1 leaf dump into the log now (agxlog -B); reads back 0 */
    AGX_KNOB_CHAIN_DEP_TA,      /* g.chain_dep_ta: CHAIN stage 0a, TA kick parent on the previous 3D (0 off, 1 type 1, 2 type 2) */
    AGX_KNOB_CHAIN_REPLAY,      /* g.chain_replay: CHAIN stage 1 TEST knob (runtime only): a one-pass blob of an instance with chain slots runs as N copies with CHAINOK (0 off, 2..8) */
    AGX_KNOB_CHAIN_REPLAY_FAULT, /* g.chain_rep_fault: CHAIN stage 1 TEST knob (runtime only, one shot): the next blob is pass K of the N copies, the others are the blob before it (0 off, 1..8) */
    AGX_KNOB_CHAIN_PASSES,      /* g.chain_passes: CHAIN stage 1, slots per render instance for chained blobs (0 / 1 off, 2..8); read when an instance is created, the branch itself reads it at every submit */
    AGX_KNOB_PERF_LEDGER,       /* g.perf_ledger: NATIVE-PERF S0, the KMD perf ledger + the GPU busy / P-state health line (0 off, 1 lines, 2 lines + histograms); log-only. The glue also keeps kick_lat bit 0 (the CQ stamps) in step */
    AGX_KNOB_PERF_FLOOR_RT,     /* g.perf_floor_rt: GPUFLOOR K1, cfg+0xec = f * 100 (0 off, 1..13); the glue writes the config word */
    AGX_KNOB_FA_IDLE_TOL,       /* g.fa_idle_tol: GPUFLOOR K7, FA idle tolerance % (0 = default, 1..90); the glue writes the block */
    AGX_KNOB_FA_TIMER_US,       /* g.fa_timer_us: GPUFLOOR K7, the four FA stage timers in us (0 = defaults, 1..8000; below 1000 is written as 1000) */
    AGX_KNOB_FA_FIXED,          /* g.fa_fixed: GPUFLOOR K7, fixed FA demand state (0 = computed, 1..13) */
    AGX_KNOB_UAT_USER_CACHED,   /* g.uat_user_cached: CACHEMAP, UMD allocations of processes created after the set map with UAT flags 0x300 (cacheable) instead of 0x308 (0 default; no CPU maintenance changes) */
    AGX_KNOB_CHAIN_RTM_CAP,     /* g.chain_rtm_cap_kib: RTMCAP, KiB of RTM per extra chain slot (0 = off = the instance's size, 16..4096); read when an instance is created, so it takes effect for instances created after the change */
    AGX_KNOB_RTM_ZERO_PASS,     /* g.dev.rtm_zero_pass_off (inverted): RTMCAP, 1 (default) = the RTM is zeroed every pass, 0 = not again for a pass of the same need while the slot stayed clean */
    AGX_KNOB_BURST_FLOOR,       /* g.burst_floor: BURSTFLOOR K3, the P-state (1..13, 0 off) written to cfg+0xec while GPU jobs are submitted, dropped to 0 after BurstHoldMs without a job (agx_burstfloor.h) */
    AGX_KNOB_BURST_HOLD_MS,     /* g.burst_hold_ms: BURSTFLOOR K3, ms without a job before the floor is dropped (0 = 100, 20..5000) */
    AGX_KNOB_GPU_BUSY_HINT,     /* g.gpu_busy_hint: R29(b), the GPU-busy hint to the OpenBoot monitor's memory floor (agx_gbh.h; 0 default = no hypercall, 1 = BUSY / IDLE hypercalls; a monitor without MEMDVFS_GPU answers NOT_SUPPORTED and nothing is sent) */
    AGX_KNOB_FLUSH_EXACT,       /* the WDM os hook's flush_exact (BYSTANDER): 1 = a dcache hook flushes the asked range of an MDL block, not the whole block */
    AGX_KNOB_CHAIN_LATE,        /* g.chain_late: DWMCHAIN, 1 = an instance that has no chain slots (adopted at the attach, or created with ChainPasses off / the window refused) gets them when it is handed out again (rctx_reuse), capped RTM (ChainRtmCap, default 512 KiB), from whatever memory the OS layer gives (Mm overflow when the pool is full); needs ChainPasses >= 2; 0 default = as before */
    AGX_KNOB_N
};

struct agx_knob_def {
    const char *name; /* the registry value name, matched without regard to ASCII case */
    uint32_t min, max;
};

/* status of agx_knob_check and of the IOCTL (struct agxsys_knob_io.status) */
enum agx_knob_status {
    AGX_KNOB_OK = 0,
    AGX_KNOB_UNKNOWN = 1,   /* no runtime knob of that name (a StartDevice-only parameter is "unknown" here on purpose) */
    AGX_KNOB_RANGE = 2,     /* the value is outside [min, max] */
    AGX_KNOB_NOT_READY = 3, /* no running adapter, or it is stopped / detached */
    AGX_KNOB_BAD_REQUEST = 4,
};

const struct agx_knob_def *agx_knob_def(unsigned id); /* NULL for id >= AGX_KNOB_N */
/* the id of `name` (at most cap bytes are read, the name need not be terminated inside them), or -1 */
int agx_knob_find(const char *name, unsigned cap);
/* AGX_KNOB_OK when id is a knob and v lies in its range */
enum agx_knob_status agx_knob_check(unsigned id, uint32_t v);

/* The adapter-side copies one knob writes. The glue points the members at its fields; a NULL member is skipped (host tests use partial sets). */
struct agx_knob_targets {
    uint32_t *uma_reserve_fixed;
    _Bool *rec_pb_release, *rec_keep_queues;
    uint32_t *kick_spin_us;
    _Bool *kick_once;
    _Bool *icache_inv_off, *icache_wait_last, *icache_skip_same;
    _Bool *rtm_zero_need;
    uint32_t *cache_scope;
    _Bool *devctl_no_pwr_cookie;
    uint32_t *refuse_submit; /* the registry-form field; the glue also restarts its counter */
    uint32_t *test_inject;
    uint32_t *psnap, *uma_guard, *rfault_attr; /* SECS6: struct agx_s6 of the adapter */
    uint32_t *chain_dep_ta;
    uint32_t *flush_exact; /* BYSTANDER */
    uint32_t *chain_passes;
    uint32_t *chain_rtm_cap_kib;
    _Bool *rtm_zero_pass_off;
    uint32_t *chain_replay;
    uint32_t *chain_rep_fault;
    uint32_t *perf_ledger; /* NATIVE-PERF S0 */
    uint32_t *perf_floor_rt, *fa_idle_tol, *fa_timer_us, *fa_fixed; /* GPUFLOOR */
    uint32_t *uat_user_cached; /* CACHEMAP */
    uint32_t *burst_floor, *burst_hold_ms; /* BURSTFLOOR */
    uint32_t *gpu_busy_hint;   /* R29(b) */
    uint32_t *chain_late;      /* DWMCHAIN */
    uint32_t *bank1_dump; /* SECNEXT: the trigger's last value (the glue acts on a set and clears it) */
};
/* writes the copies of knob id from v, in the same form StartDevice computes them; v must have passed agx_knob_check */
void agx_knob_apply(const struct agx_knob_targets *t, unsigned id, uint32_t v);
/* the value of knob id as the registry would hold it, read back from the copies (the inverse of agx_knob_apply); 0 for a NULL member */
uint32_t agx_knob_read(const struct agx_knob_targets *t, unsigned id);

#endif
