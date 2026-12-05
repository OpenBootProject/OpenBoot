/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* S13a: the first-light sequence for a kernel driver, over the shared device functions of agx_gpu.h / agx_gpu_render (the ones the EL2 monitor calls): device
 * start with BOTH firmware roles and the inputs of boot word 818941774 (AGX_GPU_START_WORD; WORDS.md of the hardware run), the queue setup, one
 * compute job from the kernel table, one render job from a replay set, and a stop that is refused. Plain C, no OS include: the glues (wddm/agx_wddm.c, sys/agx_sys.c)
 * call it with their agx_os and their own inputs, and tests/agxkmd_host drives the same functions over the fake OS and the scripted firmware.
 *
 * Everything Windows cannot provide yet is an explicit AGX UNRESOLVED(<what>) return with a log line, never a guess:
 *   UNRESOLVED(adt-power-tables)  the ADT power values of the start word (perf-states + perf-state-count, gpu-num-perf-states, gpu-perf-base-pstate,
 *                                 gpu-pwr-sample-period-aic-clks, gpu-power-sample-period): the glue passes none (cfg.adt zeroed) and the fill and the controller bits stay off;
 *                                 the start is then word 818941774 without them = effectively word 78/206 class, which has NOT been cleared for render on hardware. One log line says so
 *   UNRESOLVED(replay-source)     where the replay set bytes of a render job come from in a driver (the monitor reads them from a stick): agx_gpu_light_render without
 *                                 bytes returns AGX_EUNRESOLVED
 *   UNRESOLVED(restart)           stop / restart within one boot does not work on hardware (#1662, #1846, #1854, #1860): agx_gpu_light_stop refuses
 * The glue's own unresolved points (TLBI from the guest, MMIO fault guard, interrupts instead of polling) are in agx_os_wdm.c / agx_wddm.c / agx_sys.c. */
#ifndef AGX_GPU_LIGHT_H
#define AGX_GPU_LIGHT_H

#include "agx_gpu.h"

struct agx_gpu_light_cfg {
    uint64_t gfx_base, gfx_len, asc_base;    /* the GPU window and the gfx-asc core block (from _CRS) */
    uint64_t handoff_pa, handoff_size;       /* the _DSM region table rows (0 = absent: the ladder stops at the handoff step by design) */
    uint64_t shl2_pa, shl2_size;
    uint64_t fwroot_pa;                      /* 0 = not read back */
    uint64_t winram_top;                     /* the exclusive end of Windows-owned RAM (S1-B); 0 refuses the start unless read_only */
    struct agx_logbuf *logbuf;               /* the armed guest-RAM log mirror (agx_logbuf_armed) or NULL: agx_gpu_light_start sets g->bu.logbuf from it, so the ladder publishes the page PA at
                                              * handoff+0x10 and the tail slot (H2-INIT6 P-LOG; the EL2 monitor reads it back with `hwprobe agxlog`). The monitor's start never sets it. */
    _Bool ksm_gen_valloc;                    /* word bit 128 on top (`agxfw boot 206`-style): the five KSM buffers take their VAs from the driver's allocator window instead of the AGX_KSM_GEN_* constants.
                                              * agxsys 1 (M3C-WIN2, as before the refactor), WDDM 0 (it never had a KSM before); the monitor's own start does not use this struct */
    _Bool read_only;                         /* the unarmed start of the WDDM glue (AgxArmed absent / 0): the ladder stops after the read-only probe (step 1), agx_gpu_light_start
                                              * returns AGX_EPOLICY with g->bu.reached == AGX_BS_PROBE and nothing was written */
    uint32_t perf_floor;                     /* PERF.md section 10, registry PerfFloor: 1..13 = the request-9 floor PB+0x22cc / +0x22d0 = f * 100 in the init image (needs the power fill);
                                              * 0 (default) = none, byte-identical. Not part of the boot word: the descriptor check is unchanged */
    /* AGX UNRESOLVED(adt-power-tables): the ADT values of the start word's bits, each with its validity flag. Unless ALL are valid (agx_gpu_light_adt_complete) none is used */
    struct agx_gpu_adt_power adt;
};

/* The driver's start word: 818941774 = 0x30d00f4e = 2 + 4 + 8 + 64 + 256 + 512 + 1024 + 2048 + 0x100000 + 0x400000 + 0x800000 + 0x10000000 + 0x20000000. Hardware session ruling of
 * 2026-11-22 (WORDS.md): SAFE on 321 sets and 128 repeats. Word 1614 (the same without 256, 2048, 0x100000, 0x400000, 0x800000, 0x10000000, 0x20000000) is retired: its frequency
 * controller runs without caps, the firmware gates the GPU in 8.333 ms windows and a 3D job at a window edge hangs. */
#define AGX_GPU_START_WORD 818941774ull

/* All ADT values the start word reads are valid (perf tables with a count, the three fill words, the sample period). */
_Bool agx_gpu_light_adt_complete(const struct agx_gpu_adt_power *a);

/* The input set of AGX_GPU_START_WORD: the word's bits through agx_gpu_in_from_word (the monitor's decode, with c->adt) plus the fields that are not word bits (bases, regwin_fwva,
 * rtkit_buf_flags 0x3, shl2_write_ok, pio_regions, init_magic 3514.60) and the glue's ksm_gen_valloc. With an incomplete c->adt the ADT-dependent bits are off as a whole. */
void agx_gpu_light_inputs(struct agx_gpu_in *in, const struct agx_gpu_light_cfg *c);

/* The kernel the compute control word runs on hardware (`agxfw kern 240`, BRIEF section 4). The kernel driver defines no AGX_KTAB_WIN, so the whole table is compiled in and
 * agx_ktab_any(240) resolves (tests/agxkmd_host test_light); only a monitor image built with a window that leaves 240 out says AGX UNRESOLVED(ktab-window) (the monitor needs
 * AGX_KTAB_WIN=240247 for it). The driver's compute step stays this built-in table self-test; a real compute record (AGX_CMD_COMPUTE) is reserved, not built. */
#define AGX_GPU_LIGHT_KERNEL 240u

/* Device start: agx_gpu_setup, agx_gpu_bringup, agx_gpu_after_ready (both roles). One attempt per boot (#1662): refused with AGX_EPOLICY once g was ready or the firmware
 * is live. AGX_EINVAL = the inputs were refused (no winram_top, VA allocator or core config); else the ladder's status (g->bu.stop names the step). On AGX_OK the
 * caller starts its polling. */
agx_status agx_gpu_light_start(struct agx_gpu *g, agx_os *os, const struct agx_gpu_light_cfg *c);

/* Queue setup (record 0xf through the DataMaster ring, #1110) and the wait until the firmware took it: AGX_OK, the send status, or AGX_ETIMEDOUT. The wait is agx_gpu_wait:
 * polling in 1-ms steps at PASSIVE_LEVEL, up to ms. */
agx_status agx_gpu_light_queue_setup(struct agx_gpu *g, uint32_t ms);

/* One compute job of the kernel table (the KSM hardware configuration once, agx_gpu_compute_run with the recovery and the single resend, the verdict of agx_ktab_check on the
 * out buffer): AGX_OK = the stamp arrived and every checked word is right; AGX_EIO = it completed with wrong words (res->bad / stray); AGX_ETIMEDOUT = no stamp (also after the
 * recovery); AGX_EUNRESOLVED = the table has no such kernel (AGX UNRESOLVED(ktab-window): not the kernel driver's build, see AGX_GPU_LIGHT_KERNEL); AGX_EPOLICY = no queue setup / generated
 * layout, or the DVFS guard refused the kick (outcome NOT_SENT; the guard takes ~2 ms: PASSIVE_LEVEL only); else the send status. */
struct agx_gpu_light_job {
    enum agx_gpu_job_outcome outcome;
    uint32_t bad, stray;
    uint32_t steps;
};
agx_status agx_gpu_light_compute(struct agx_gpu *g, uint32_t kidx, uint32_t ms, struct agx_gpu_light_job *res);

#ifndef AGX_RENDER_OFF
/* One render job: agx_rnd_alloc (range 6) and the TA / 3D queues if not done, the replay set staged (mode 1), then the run of stage C (TA + 3D, both kicks) with the type-4 tail
 * (REC_AFTER recovery, #1121). replay / len = the container (AGX UNRESOLVED(replay-source): NULL returns AGX_EUNRESOLVED before anything is allocated); knobs (may be NULL) are
 * set before the stage (agx_rnd_cfg_set); job_n = the 1-based job number of this boot (stamps 0x5a5a1000 + 2n). AGX_OK = both stamps arrived; AGX_ETIMEDOUT = they did not
 * (res->done = 0); else the failing step's status. The stamps are not pixels (#1366): comparing the render target is the caller's. */
struct agx_gpu_light_knob {
    uint32_t id;
    uint64_t v;
};
struct agx_gpu_light_render {
    _Bool done;
    uint32_t steps, faults, new_faults;
    int rec_after;  /* -1: no recovery ran after the job, else agx_gpu_recover's return (0 = the handshake completed) */
    enum agx_gpu_job_outcome outcome; /* DONE / HUNG after a send; NOT_SENT when the send or the DVFS guard refused (AGX_EPOLICY for the guard) */
    uint32_t partial_renders;         /* S1+0x70 after the job; non-zero = the level-1 recovery (agx_gpu_partial_recover) ran: partial_rec says how it ended */
    enum agx_gpu_prec partial_rec;    /* NONE / DONE ("partial renders: N, recovered") / BUSY / FAILED (the last two: AGX_EIO, g->partial_latched, later render jobs are refused) */
};
/* the common start of a render job (checks, latch, DVFS guard, driver heap policy, allocation, queues); see agx_gpu_light.c */
void agx_gpu_light_adt_m5pro(struct agx_gpu_adt_power *a); /* the M5 Pro ADT power values as a constant set (guest without an ADT) */
agx_status agx_gpu_light_render_prepare(struct agx_gpu *g, uint32_t ms, const char *what, enum agx_gpu_job_outcome *outcome);
agx_status agx_gpu_light_render(struct agx_gpu *g, const void *replay, size_t len, const struct agx_gpu_light_knob *knobs, unsigned nknobs, uint32_t job_n, uint32_t ms,
                                struct agx_gpu_light_render *res);
#endif

/* Stop: refused. A stop (and with it a restart within one boot) does not work on hardware: the halted gfx-asc does not start again and the GFX domain does not power up
 * (hardware fact); the firmware stays live, the driver keeps running or the machine is rebooted. Logs and returns AGX_EPOLICY; touches nothing.
 * AGX UNRESOLVED(restart). */
agx_status agx_gpu_light_stop(struct agx_gpu *g);

#endif
