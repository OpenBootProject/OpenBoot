/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* `agxfw` (AGX_FWBOOT=1): the armed bring-up ladder of the AGX driver core (win/gpu/agxkmd/core, agx_bringup_run) hosted at EL2, before
 * any guest, so the gfx-ASC firmware start is tried on hardware without Windows (design GPU-DRIVER-DESIGN.md section 8, milestone 1).
 * Pure over struct agx_el2_io (agx_os_el2.h): the hardware glue is agx_fwboot_hw.c, the host test is tests/agx_el2_host/test_fwboot.c.
 *
 * Shim reason: none at run time (a bring-up host; the shipped owner of this sequence is the Windows driver). Exit path: build without
 * AGX_FWBOOT.
 *
 * Writes, all volatile: the PMGR PS words of AFR/GPX/GFX (only when off), the Fender gating word, the UAT ctx-0 record and its
 * invalidate, zero entries of the shared-L2 page, the two handoff magic qwords, the gfx-ASC CPU_CONTROL and mailbox, and RAM of the
 * caller's pool. Nothing is powered off and the firmware is left running: the boot must end in a reset, and a guest must not be
 * launched after a boot attempt (agx_fwboot_attempted; the monitor refuses `uefi prepare/launch`). Task E adds `agxfw stop` and
 * `agxfw restart` (agx_fwboot_stop, plan in agx_restart.h): after a clean stop the firmware is halted, our tables and the pool are reset,
 * `attempted` is clear and the next `agxfw boot` runs the ladder again; every step that is UNKNOWN on hardware is a build flag, default off.
 *
 * The three bring-up inputs the Windows glue keeps behind owner switches are explicit here and logged as inputs, not facts:
 * shl2_write_ok, rtkit_buf_flags (expected 0x3) and regwin_fwva (expected AGX_MM_REGWIN_BASE). */
#ifndef AGX_FWBOOT_H
#define AGX_FWBOOT_H

#include "agx_rplfile.h"
#include "agx_bringup.h"
#include "agx_fwring.h"
#include "agx_fbc_cmd.h"
#include "agx_submit.h"
#include "agx_render.h"
#include "agx_os_el2.h"
#include "agx_dvfs.h"
#include "agx_restart.h"
#include "agx_gpu.h"
#include "agx_multi.h"

/* AGX_MULTI (openboot/Makefile, default 0): the `agxfw render 20` family (task F) and with it 8 user contexts instead of 3. AGX_MULTI_DESTROY_INFLIGHT: the experiment of test d. */
#ifndef AGX_MULTI
#define AGX_MULTI 0
#endif
#ifndef AGX_MULTI_DESTROY_INFLIGHT
#define AGX_MULTI_DESTROY_INFLIGHT 0
#endif
#define AGX_FWBOOT_UCTX_N (AGX_MULTI ? 8u : 3u) /* = AGX_GPU_UCTX_N of the core (agx_gpu.h; openboot/Makefile passes -DAGX_GPU_UCTX_N=8 to every object with AGX_MULTI=1, a static assert in agx_fwboot.c checks it) */


/* What survives a stop (the task notes C1, C17; agx_fwboot.c prepare carries it over the struct wipe of the next boot). */
struct agx_restart_keep {
    _Bool stopped_ok;     /* the last `agxfw stop` ended STOPPED and no boot consumed it yet: the next boot is a restart */
    _Bool stopped_full;   /* ... and it powered the GPU domains off */
    _Bool pulsed;         /* the last stop ran the GFX reset pulse (AGX_STOP_GFX_RESET): the next boot says so and prints the extended block first */
    _Bool keep_log;       /* `agxfw restart`: the next boot keeps the log text (the stop lines stay in front of the boot lines) */
    _Bool snap_done[2];   /* the image snapshot of that firmware exists */
    _Bool snap_taken;     /* at least one snapshot exists and every extent that was asked for has one */
    unsigned cycles;      /* completed stops in this monitor session */
    unsigned boots;       /* agx_fwboot_boot calls that ran (not refused) */
    struct agx_stop_leak leak;
    /* AGX_STOP_RTKIT_WAKE (Q3 candidate): per role, did the last stop send the RTKit power-state messages and get both acks; and what the boot's wake word got */
    _Bool pwr_acked[2];
    _Bool wake_sent[2], wake_ack_seen[2];
    uint64_t wake_word[2], wake_ack[2];
};

/* S3: the device state of the GPU is struct agx_gpu g (win/gpu/agxkmd/core/agx_gpu.h, access s->g.<field>); this struct is the monitor's own state around it. */
#if AGX_MULTI
/* test a of `agxfw render 20` (agx_fwboot.c): the job state of a render instance that is not the monitor's single `rnd` (swapped into `rnd` / `rplf_*` while a single-job function runs on it) */
struct agx_mu_slot {
    struct agx_gpu_rctx rc; /* the instance (core, U1): rc.rnd = the job state, rc.ctx / rc.hwbuf / rc.slot */
    void *rplf_buf, *rplf_exp;
    uint64_t rplf_len;
    uint32_t rplf_id, rplf_staged, rplf_exp_cap;
    struct agx_exp rplf_x;
    struct agx_exp2 rplf_x2;
    const char *rplf_xname;
    _Bool rplf_x_ok, rplf_x2_on;
    _Bool ready;
    _Bool staged;          /* a set is staged (test e SETUP without staging leaves it 0 until RESTAGE) */
    unsigned set;          /* context and HW-buffer ID: rc.ctx / rc.hwbuf */
    uint32_t value;
    unsigned bound_after;  /* jobs kicked in this boot when the channels (record 0xf) were registered */
    int adopted_from;      /* -1 none, else the slot whose staging arena this one took over (test e RESTAGE with ADOPT) */
};
extern struct agx_mu_slot agx_mu_slots[2];
#endif

struct agx_fwboot {
    struct agx_os_el2 os;
    struct agx_gpu g;
#define AGX_FWBOOT_PW_REGS 4u
    uint32_t pw_last[AGX_FWBOOT_PW_REGS], pw_logs; /* pw_sample */
    struct agx_gpu_in in;
    _Bool attempted; /* a boot ran past its input checks: registers may have been written */
    void *rplf_buf;              /* `agxfw render 11`: the container read from the carrier stick (AGX_RPLF_MAX bytes of the EL2 pool, taken on the first load) */
    uint64_t rplf_len;           /* its size, 0 = none loaded (render 9 / 10 use the linked-in container) */
    void *rtq_buf;               /* `agxfw kern 505..509`: the Q4 container read from the carrier stick (AGX_RTQ_MAX + AGX_RTQ_WORK bytes of the EL2 pool, taken on the first load; agx_rtqfile.h) */
    uint32_t rtq_id;             /* the table id whose container is in rtq_buf (0 = none) */
    uint32_t rplf_id;
    uint32_t rplf_staged;        /* the rplf_id (0 = the linked-in container) that the staged replay was built from: run and verdict refuse when the loaded one differs */
    void *rplf_exp;              /* `agxfw render 11 <set>`: the expected render target(s) (AGXEXP01 / AGXEXP02, agx_rplfile.h), an AGX_EXP_MAX-byte pool buffer taken on first use */
    uint32_t rplf_exp_cap;       /* its size: 64 KiB, or a gate 12 expectation's size rounded up to 64 KiB (at most AGX_EXP_MAX) */
    struct agx_exp rplf_x;       /* its parsed header; rplf_x_ok 0 = none loaded */
    _Bool rplf_x_ok;
    _Bool rplf_x2_on;            /* the loaded expectation is AGXEXP02 (gate 12 sets: every target, rplf_x2) instead of AGXEXP01 (rplf_x) */
    struct agx_exp2 rplf_x2;
    const char *rplf_xname;
    struct agx_fbc_state fbc;    /* `agxfw render 16..18` family: expected image + decode buffers (agx_fbc_cmd.h) */
    uint32_t rnd_n, rnd_seen, rnd_which; /* runs, type-6 events handled, which jobs the running stage waits for */
#if AGX_MULTI
    struct agx_mu_hist mu_h; /* the render jobs kicked in this boot, for the `agxfw multi share:` lines */
#endif
    uint8_t rnd_grow_mode; /* `agxfw render 25` (their `render 23`, renumbered in the merge: 23 is the bridge in a user context): 0 = never set = the build default (AGX_RND_GROW, 1 = heap-growth service ON), 1 = off (the old behaviour), 2 = on */
    uint8_t rnd_fb_mode;   /* `agxfw render 24`: 0 = never set = ON (the default), 1 = off: the fallback re-run of a job that exhausted the tiler heap (rnd_run, the task notes) */
    uint8_t rnd_fb_active; /* 1 while the fallback run executes (its configuration line says so) */
    uint32_t rnd_fb_n;     /* fallback re-runs started in this boot */
    uint32_t rnd_rec_partial, rnd_rec_partial_n; /* `agxfw render 22`: 0 = never set = ON quiet (default), 1 = off, 2 = on quiet, 3 = on with the recovery's lines; recover level 1 after every render job whose S1 +0x70 is non-zero; how many ran */
    uint32_t *rnd_snap, rnd_snap_cap;    /* MEMSCAN: chunk hashes of the render buffers + replay stage before the kick (clear-nothing-report.md) */
    uint64_t rnd_snap_pa;
    _Bool rnd_snapped;
    uint32_t dvfs_force;         /* `agxfw dvfs 9 0x464f5243`: lets the next kern past the lq5-e2 class of the DVFS guard (agx_dvfs_kick_check3), used once */
    uint32_t pwr_trace_ms;       /* `agxfw dvfs 10 ms`: every following kern samples PB+0x38 for ms after the kick (gpu-power-report.md); 0 = off */
    _Bool util_x;                /* `agxfw dvfs 12 1`: the trace also samples the utilisation page, G+0xc120/0xc128 and dumps the exchange globals (wake-p13-report.md) */
    uint64_t trc_go_t;           /* wake trace: counter at the doorbell (agx_ksm go_hook), its PB+0x38 / PB+0x10, set = trc_go */
    uint32_t trc_go_st, trc_go_sub;
    _Bool trc_go;
    agx_status st;   /* the ladder's status */
    uint32_t polls, events, drained;
    struct agx_restart_keep rk; /* Task E: kept across prepare() */
    /* Task E: which ASCs a stop still has to see halted. Taken from dev.asc_started at the first stop attempt of a boot (agx_rtkit_rx_disarm clears that flag as its first
     * act, so a retry after a failed step must not read it again) and cleared only when the halt verdict is OK. */
    _Bool stop_init, stop_asc0, stop_asc1;
    uint32_t kern_ran, kern_pass; /* the last `agxfw kern` call: kernels run and PASSed (task F: the multi tests read them) */
};

/* Run the ladder once. Returns 0 when it reached ready, 1 when it stopped (s->bu.stop / s->st say where), -1 when nothing ran (bad
 * arguments, a second attempt, a pool or io the EL2 host refuses); every outcome is logged into the os log. pool: 16 KiB aligned at
 * both addresses, at least AGX_FWBOOT_POOL_MIN bytes. */
#define AGX_FWBOOT_POOL_MIN 0x400000u
int agx_fwboot_boot(struct agx_fwboot *s, const struct agx_el2_io *io, const struct agx_gpu_in *in, void *pool, uint64_t pool_pa,
                    size_t pool_bytes, char *log, size_t log_cap);
/* After a boot that reached ready: poll the outbox and drain the firmware->host rings for about ms milliseconds (1 ms steps), then log
 * the counters. Returns 0, or -1 when no firmware is ready (nothing touched). */
int agx_fwboot_poll(struct agx_fwboot *s, uint32_t ms);
/* After a ready boot: one device-control request (the core's allowlist decides: today opcode 0x1b only, agx_submit_devctl_allowed)
 * pushed into the role-0 devctl ring with its kick, then up to ms milliseconds of outbox polling, completion polling and ring draining
 * until the firmware's read index reaches the entry; logs the ring header before and after, the drained entries and the ring counters.
 * Returns 0 when the request completed, 1 when it did not (refused, timed out, fault), -1 when no firmware is ready. */
int agx_fwboot_devctl(struct agx_fwboot *s, uint32_t opcode, uint32_t ms);
/* Stage A of WORK-SUBMISSION-RE.md section 6 (after a ready boot with KSM): record 0xf for queue 0 through the channel array, one CL ring
 * k = 0 entry, kick 0x0083000000000002, then up to ms of polling until the ring read index == write index and H+0x00, H+0x30, P+0x1c all
 * equal H+0x40. Returns 0 completed, 1 not (or not sent), -1 no ready KSM boot (nothing touched). */
int agx_fwboot_dmring(struct agx_fwboot *s, uint32_t ms, uint32_t etype); /* etype: the ring entry's +0x10 (AGX_DM_CL = the kext's) */
/* Stage B (needs a completed Stage A): configureHardware words and the queue-0 enable bit (once), a NOP record with stamp value
 * 0x5a5a0001 + n, its kick entry at slot TS, the addKicks pair, kick 0x0083000000000010; up to ms of polling until the stamp word holds the
 * value. Logs the stamp word, the drained type-1 stamp masks and the counters; on failure the crashlog and the UAT fault words. Returns
 * like agx_fwboot_dmring. */
/* see agx_fwboot.c: one extra type-3 / type-5 kick word after Stage A, same report */
int agx_fwboot_kick(struct agx_fwboot *s, uint32_t type, uint32_t low, uint32_t ms);
/* see agx_fwboot.c: the GPU perf-state power-up GFX1 would do, from the host */
int agx_fwboot_gpuon(struct agx_fwboot *s, uint32_t pstate);
/* `agxfw dvfs <op> [p]` (agx_dvfs.h, dvfs-auto-report.md). op 0: read-only print of the controller's inputs and outputs (power block, config
 * block, GFX1 globals, the current ring slot, the tick rate over 20 ms) and the kick verdict. op 1: run-time perf cap config+0x9c = clamp(p) * 100
 * (the kext's updatePerfStateCap path; clamped to [base, 13]). op 2: read only, the GFX1 tick clock 20 ms apart, GFX1 state and log, the dashboard
 * request word G+0xd10080. op 9 <word>: arm the force word for one kern (dvfs-auto3-report.md). Returns 0, 1 on a refusal, -1 when no firmware is ready. */
int agx_fwboot_dvfs(struct agx_fwboot *s, uint32_t op, uint32_t p);
/* Gate 7 knob: `agxfw nop 0x10000000 | spec` sends no job. spec: bits 7:0 = context id (0 = back to context 0; 1..3 = create once per boot, own tables, TTBAT record,
 * and select it for `agxfw kern`), bits 11:8 = invalidate (1 = 0xd08030 write, 2 = CPU `tlbi aside1os`, 4 = replace a foreign record; 3 = both invalidates), bits 15:12 =
 * mirror level (0 user window + control stream, 1 + UMA/context buffers/HW metrics, 2 + CL record page), bit 16 = leave the OUT VA unmapped in this context
 * (isolation fault test), bits 23:20 = flags of the 0xd08030 write. */
int agx_fwboot_ctxcfg(struct agx_fwboot *s, uint32_t spec);
int agx_fwboot_nop(struct agx_fwboot *s, uint32_t ms, uint32_t kind); /* kind 0 = NOP record; 0x100 | ctx = a skipped type-3 CL record */
/* M3C-23: the op-semantics kernels first .. first + count - 1 of the table (agx_ktab_*), see agx_fwboot.c; count 0 = to the end */
int agx_fwboot_kern(struct agx_fwboot *s, uint32_t first, uint32_t count, uint32_t ms);
/* Load the Q4 container of table id idx (AGX_Q4_BASE ..) from the carrier stick (/agxreplay/<stem>.rtq + .crc) into the EL2 pool, check CRC, format, scene and variant, and install it as the
 * replay of that id (agx_q4_install). 0 = installed; 1 = refused (one logged line, nothing installed, nothing run). `agxfw kern <id>` calls it first. */
int agx_fwboot_rtq_load(struct agx_fwboot *s, uint32_t idx);
/* Gate 10: `agxfw render <ctl> <arg>`; ctl bits 3:0 = action, bits 31:8 = knob id: 0 status (set knobs), 1 set knob id to arg, 2 reset the knobs, 3 allocate + register the TA and 3D queues,
 * 4 stage A (TA job alone), 5 stage B (TA + 3D, kick skip bits as the knobs say: default both skipped), 6 stage C (TA + 3D, both run unless a SKIP knob is set; reads the render target back),
 * 7 dump the first words of the render target and both records, 8 list every knob. Needs `agxfw boot` with the range-6 buffers and a completed dmring.
 * 19 (AGX_DIAG=1 only; the actions 9..18 are documented at their code) `agxfw render 19 <N | gap << 8 | flags << 16>` (agx_rndbench.h: bits 7:0 N, 15:8 gap ms, 16 keep, 17 service, 18 idle-off devctl 0x0a (not sent), 19 warm-up job): time the STAGED TA + 3D pass N times (0 = 8, max 64): doorbell -> TA stamp and -> 3D stamp by busy-poll
 * with no log output inside the interval (agx_rndbench.h), summary after the last repeat; refuses when nothing is staged or the stage is stale.
 * Returns 0 when the stage completed (or the action was done), 1 when not, -1 without a ready KSM boot. */
int agx_fwboot_render(struct agx_fwboot *s, uint32_t ctl, uint64_t arg, uint32_t ms);
#ifdef AGX_HOST_TEST
/* host tests only: a hook called at each step of `render 19` (agx_fwboot.c RB_HOOK), to assert the sequence of operations; never compiled into the image */
enum { AGX_RB_OP_REPEAT = 1, AGX_RB_OP_PREP_BEGIN, AGX_RB_OP_PREP_END, AGX_RB_OP_GAP_END, AGX_RB_OP_GATE_PRE, AGX_RB_OP_KICK, AGX_RB_OP_SVC, AGX_RB_OP_INTERVAL_END, AGX_RB_OP_GATE_POST, AGX_RB_OP_WORDS, AGX_RB_OP_WARM_BEGIN, AGX_RB_OP_WARM_DONE };
extern void (*agx_rb_test_hook)(int op, unsigned rep, struct agx_fwboot *s);
#endif
/* GPU recovery without a reboot (see agx_fwboot.c): level 1 = the firmware's recovery handshake (mailbox 0x86 stop, ack 2, wait 3, release 0); level 2 adds a
 * re-run of the KSM hardware configuration; 0 = level 1. Returns 0 when the handshake completed, 1 when it did not, -1 without a ready boot. */
int agx_fwboot_recover(struct agx_fwboot *s, uint32_t level, uint32_t ms); /* ms: wait per handshake step */
/* Task E READOUT: the extended read-only block of `agxfw stat` (lines `agxfw stat ext ...`, printed AFTER every line of the plain stat, which is unchanged), also printed once by the boot when it stops at
 * agx_rtkit_boot or agx_power_on. Groups, unsafe last: (A) the PMGR island words that are readable with GFX off (ps_gfx, GPX, AFR, CS, the four die-group words), decoded; (B) only while ps_gfx actual
 * is 0xf: both ASC windows (CPU_CONTROL, CPU_STATUS, IDLE_STATUS, INBOX / OUTBOX control, RVBAR) decoded with the bit names our comments give; (C) only while GFX is on: GPU-window words named in our tree
 * (chip info, UAT config, SAPT error words, Fender dynamic gate, chip config block), the rows the `agxpwr` probe already reads first. A read that faults prints `<name> 0x<addr> fault` and ends the
 * group and everything after it (the access latch drops later accesses; nothing else of the window is touched). Reads only. Returns 0, or -1 when s has no os. */
int agx_fwboot_stat_ext(struct agx_fwboot *s);
/* Log the state block: power words, ASC status (gfx-asc and gfx1-asc, with gfx1's RVBAR), the GPU perf state +0xd4c004, domain word
 * +0xd4c034 and AFR +0xd06160, UAT fault words, the latched access fault, and the memory witnesses (TTBAT ctx-0
 * record, non-zero shared-L2 entries, firmware root qwords 0..2, handoff qwords 0..3). Reads only. Usable before a boot when s was
 * prepared by agx_fwboot_stat_only. Returns 0, or -1 when s has no os. */
int agx_fwboot_stat(struct agx_fwboot *s);
/* Log the IOP's crashlog buffer when the firmware offered one (sections, text, raw register file); nothing when it did not. With the
 * role-1 firmware booted, its own offer (RTKit ep 1 of gfx1-asc) follows as "agxfw gfx1 crashlog ..." lines. Reads only. */
void agx_fwboot_crashlog(struct agx_fwboot *s);
/* Prepare s for agx_fwboot_stat without a boot (no write, no allocation). Returns 0 or -1 like agx_fwboot_boot's argument checks. */
int agx_fwboot_stat_only(struct agx_fwboot *s, const struct agx_el2_io *io, const struct agx_gpu_in *in, void *pool,
                         uint64_t pool_pa, size_t pool_bytes, char *log, size_t log_cap);

/* Task E: `agxfw stop [mode] [force]`. mode 0 = soft (the GPU domains stay on), 1 = full (they are powered off as the last
 * hardware step; needs AGX_STOP_POWER). forced skips the job wait and the RTKit messages (a hung or crashed firmware). Every step prints one verdict line
 * `agxfw stop: step <n> <name>: OK|SKIPPED (<why>)|REFUSED (<row>, <Q>)|FAILED (<what was read>)`, then `agxfw stop: STOPPED (soft|full), <k> of <n> steps, <warnings>` or
 * `agxfw stop: NOT stopped at step <n>: ...`; a leak-check line follows a STOPPED. The plan is decided before anything is touched: a mandatory step whose build flag is off
 * refuses the whole command (nothing read or written). Returns 0 stopped, 1 refused or not stopped, -1 nothing to stop (no boot attempt). summary (may be NULL) gets the final
 * line. After 0 the struct is reset, `attempted` is clear, s->rk.leak holds the leak check and the next agx_fwboot_boot runs the ladder again as a restart. */
int agx_fwboot_stop(struct agx_fwboot *s, uint32_t mode, _Bool forced, char *summary, size_t cap);

#endif
