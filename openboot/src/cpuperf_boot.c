/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Boot-core call site and runtime hooks (cpuperf_boot.h, cpuperf_hooks.h; plan Tasks 11 and 13). Hardware glue,
 * SMC_INIT_PROBE images only; the guard, launch and hooks only with CPUPERF_GUARD.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers),
 * later a native Windows driver.
 *
 * Every PSC access goes through the policy's struct psc_io (cpuperf_psc_hw_io: read64, and the gated store only in a
 * CPUPERF_PSC_WRITE image), every SMC message through the engine's opcode allowlist (0x10, 0x12, 0x13). No cpm word. */

#include "cpuperf_boot.h"
#include "dbg/dbg_config.h" /* SMC_INIT_PROBE, SMC_KEY_PROBE, CPUPERF_* come from build/dbg_cfg.h */
#if defined(CPUPERF_FANS) || defined(CPUPERF_SMC_POKE) || defined(SMC_TELEM)
#define CPUPERF_SMC_SESSION_ONLY 1 /* the image needs the SMC session, not the 3600-key walk, and starts the session at boot */
#endif
#include "errno.h"
#include "iodev.h" /* iodev_console_trylock: the no-wait console admission of the notes drain */

#ifdef SMC_INIT_PROBE
#include "smc.h"
#include "smc_session.h"
#include "ui.h" /* ui_clock_ms: SMC_PROBE_UI only */
#include "utils.h"
#if defined(SMC_KEY_PROBE) || defined(CPUPERF_GUARD)
#include "smc_engine.h"
#endif
#ifdef SMC_KEY_PROBE
#include "smc_probe.h"
#endif
#ifdef CPUPERF_GUARD
#include "adt.h"
#include "cpuperf_guard.h"
#include "cpuperf_hooks.h"
#include "cpuperf_policy.h"
#include "cpuperf_psc_hw.h"
#include "cpuperf_raise.h"
#include "cpuperf_greq.h"
#ifdef CPUPERF_RAISE
#include "dbg/dbg_main.h" /* dbg_main_heartbeat: the main core's heartbeat while a command waits */
#endif
#ifdef CPUPERF_CPPC
#include "el2_cppc.h"
#endif
#include "cpuperf_status.h"
#include "cpuperf_svc.h"
#include "soc/t6050/cpuperf_t6050.h"
#include "cpuperf_tick.h"
#ifdef CPUPERF_FANS
#include "fanctl.h"
#endif
#ifdef SMC_TELEM
#include "el2_smctelem.h"
#include "el2_floor_lease.h"
#endif
#ifdef CPUPERF_SMC_POKE
#include "smcpoke.h"
#endif
#include "smc_proto.h"
#include "smc_restart.h"
#include "smc_value.h"
#include "string.h"
#endif
#ifdef CPUPERF_TSENS
#include "cpuperf_gts_host.h" /* g_gts_pub, published by cpuperf_gts_host_step (the EL2 service core's tick) */
#include "tsens_gts.h"
#endif

#if defined(SMC_KEY_PROBE) || defined(CPUPERF_GUARD)
/* Static: the engine outlives the boot (the guard hands it on); its transport is smc.c's session transport. */
static struct smc_engine g_smc_eng;
#endif

#ifdef SMC_KEY_PROBE
/* One byte load per window byte (utils.h read8), so no merged or unaligned access reaches the SMC session window. */
static u8 shmem_rd8(const u8 *addr)
{
    return read8((u64)(uintptr_t)addr);
}

static void probe_put(void *ctx, const char *line)
{
    (void)ctx;
    printf("%s\n", line);
}

static struct smc_probe g_smc_probe;
/* BU1-3: phase A stores every key name here, phase B reads it back (16 KiB of .bss, SMC_KEY_PROBE images only). */
static __attribute__((unused)) u32 g_smc_probe_names[SMC_PROBE_MAX_KEYS]; /* unused in a CPUPERF_FANS or CPUPERF_SMC_POKE image (no walk) */
#ifdef SMC_PROBE_UI
static u64 g_pu_win;               /* the session window of the first walk, for the repeat walk */
static struct smc_engine *g_pu_eng; /* the engine of the first walk; NULL when no session opened */
#endif
#endif

#ifdef CPUPERF_GUARD
/* The state the boot core builds and hands to the runtime host with cpuperf_svc_handover (release): the service core (svc
 * host) or the vCPU holding g_tick's step lock (tick host, design.md section 26). Every vCPU's dead-man judgement reads g_pol
 * and g_svc.round_ok_ms only after an acquire load of g_svc.owner == CPUPERF_OWNER_SVC. */
static struct psc_dry g_psc_dry;
static struct cpuperf_policy g_pol;
static struct cpuperf_svc g_svc;
static struct cpuperf_tick g_tick;
static struct cpuperf_status g_page;
static bool g_page_ready;    /* boot core: the page's boot fields are written, the address may be published */
static bool g_deadman_said; /* any vCPU: the dead-man line was printed (taken with one atomic exchange) */
#ifdef CPUPERF_RAISE
static void greq_pre_poll(struct cpuperf_svc *s); /* serves the debug core's guard requests at the top of every poll (defined with the other RAISE commands) */
#endif

static u64 now_ms(void)
{
    return ticks_to_msecs(get_ticks());
}

/* The applier's queued lines (cpuperf_policy.h), printed by the core that runs cpuperf_svc_poll (the service core, or the probe tick). */
static void cpuperf_events_drain(void)
{
    struct cpuperf_event e;

    while (cpuperf_event_pop(&g_pol, &e)) {
        switch (e.kind) {
        case CPEV_NOT_TAKEN:
            printf("cpuperf: c%u idx %u not taken (status 0x%x), capped at %u\n", (u32)e.cl, (u32)e.a, e.status, (u32)e.b);
            break;
        case CPEV_STUCK:
            printf("cpuperf: c%u idx %u not taken again and again (status 0x%x): cluster stuck, only drops to idx 0 from now on\n", (u32)e.cl,
                   (u32)e.a, e.status);
            break;
        case CPEV_HW_LIMITED:
            printf("cpuperf: c%u idx %u hw-limited at idx %u (status 0x%x), native limit, delivered idx %u\n", (u32)e.cl, (u32)e.a, (u32)e.b, e.status, (u32)e.b);
            break;
        case CPEV_RESYNC_OK:
            printf("cpuperf: c%u re-sync to idx %u taken\n", (u32)e.cl, (u32)e.a);
            break;
        case CPEV_HWLIM_RETRY:
            printf("cpuperf: c%u hw-limited cap lifted: running vCPUs %u -> %u (all clusters %u -> %u)\n", (u32)e.cl, (u32)e.a, (u32)e.b, (e.status >> 8) & 0xffu, e.status & 0xffu);
            break;
        default:
            printf("cpuperf: c%u idx %u store refused (status 0x%x), cluster faulted\n", (u32)e.cl, (u32)e.a, e.status);
            break;
        }
    }
    if (g_pol.ev_lost) {
        printf("cpuperf: %u applier lines lost\n", g_pol.ev_lost);
        g_pol.ev_lost = 0;
    }
}

static u64 launch_now_us(void *clk)
{
    (void)clk;
    return ticks_to_usecs(get_ticks());
}

#ifndef CPUPERF_TSENS /* mode_name, sensor_read, arm_rounds: the boot-time arming on SMC keys; a CPUPERF_TSENS guard arms at runtime */
static const char *mode_name(enum guard_mode m)
{
    switch (m) {
    case GUARD_DISARMED:
        return "DISARMED";
    case GUARD_NORMAL:
        return "NORMAL";
    case GUARD_CTRL:
        return "CTRL";
    case GUARD_EMERG:
        return "EMERG";
    }
    return "?";
}
#endif

static u32 build_flags(void)
{
    u32 f = CPUPERF_BF_GUARD | CPUPERF_BF_SMC_INIT_PROBE;
#ifdef CPUPERF_PSC_WRITE
    f |= CPUPERF_BF_PSC_WRITE;
#endif
#ifdef SMC_KEY_PROBE
    f |= CPUPERF_BF_SMC_KEY_PROBE;
#endif
#ifdef HWPROBE
    f |= CPUPERF_BF_HWPROBE;
#endif
#if CPUPERF_TICK_HOSTED
    f |= CPUPERF_BF_TICK_HOST;
#endif
#ifdef CPUPERF_TSENS
    f |= CPUPERF_BF_TSENS;
#endif
#ifdef CPUPERF_CPPC
    f |= CPUPERF_BF_CPPC;
#endif
#ifdef CPUPERF_FANS
    f |= CPUPERF_BF_FANS;
#endif
#ifdef CPUPERF_SMC_POKE
    f |= CPUPERF_BF_SMC_POKE;
#endif
    return f;
}

#ifndef CPUPERF_TSENS
/* One synchronous read of a guard sensor (arming rounds only): the same rules as the service core's round
 * (cpuperf_svc.c): only keys of 1 to 4 bytes (reply VALUE), a failed, timed-out or undecodable read is missing. */
static bool sensor_read(struct smc_engine *e, const struct cpuperf_sensor *k, s32 *mc)
{
    u64 cmd = 0, reply = 0;

    if (!e || k->size == 0 || k->size > 4 || smc_enc_read_key(k->key, k->size, &cmd) != 0)
        return false;
    if (smc_eng_run(e, cmd, &reply) != 0)
        return false;
    return cpuperf_sensor_decode(k, reply, mc);
}

/* D§5.2: CPUPERF_ARM_ROUNDS rounds CPUPERF_ARM_GAP_MS apart, one guard_step each. */
static void arm_rounds(struct guard_state *gs, const struct guard_cfg *gc, struct smc_engine *e)
{
    u32 n = cpuperf_nsensors < GUARD_MAX_SENSORS ? cpuperf_nsensors : GUARD_MAX_SENSORS;

    for (u32 r = 0; r < CPUPERF_ARM_ROUNDS; r++) {
        struct guard_sample smp[GUARD_MAX_SENSORS];

        if (r)
            mdelay(CPUPERF_ARM_GAP_MS);
        memset(smp, 0, sizeof smp);
        for (u32 i = 0; i < n; i++) {
            s32 mc = 0;
            bool ok = sensor_read(e, &cpuperf_sensors[i], &mc);

            smp[i].present = ok;
            smp[i].mc = ok ? mc : 0;
            smp[i].t_ms = now_ms();
        }
        guard_step(gs, gc, smp, cpuperf_nsensors, now_ms());
    }
    if (gs->t_eff_mc == INT32_MAX)
        printf("cpuperf: guard %s t_eff=bad\n", mode_name(gs->mode));
    else
        printf("cpuperf: guard %s t_eff=%d\n", mode_name(gs->mode), gs->t_eff_mc);
}
#endif

/* D§5.4.3 on the boot core (cpu0, cluster 0): the PSC0 word through the policy's io, then the timed loop. */
static u32 convention(u32 *mhz)
{
    const struct cpuperf_cluster_desc *c0 = &cpuperf_t6050[0];
    u64 psc0 = g_pol.io->rd64(g_pol.io->ctx, c0->psc_pa);
    u64 iters = 0, ticks = cpuscan_loop_ticks(&iters);
    int rc = cpuperf_convention(c0, psc0, iters, ticks, mrs(CNTFRQ_EL0), mhz);

    switch (rc) {
    case CPUPERF_CONV_OK:
        printf("cpuperf: convention ok %u MHz\n", *mhz);
        return CPUPERF_CONVST_OK;
    case CPUPERF_CONV_BUSY:
        printf("cpuperf: convention fail busy\n");
        return CPUPERF_CONVST_BUSY;
    case CPUPERF_CONV_INDEX:
        printf("cpuperf: convention fail index\n");
        return CPUPERF_CONVST_INDEX;
    case CPUPERF_CONV_FREQ:
        printf("cpuperf: convention fail freq\n");
        return CPUPERF_CONVST_FREQ;
    default:
        printf("cpuperf: convention fail clock\n");
        return CPUPERF_CONVST_CLOCK;
    }
}

/* D§13 A2 (G1): /arm-io/pmgr `mcx-fast-pcpu-frequency` is a u32 (PROVEN, recon-gap-G1.md section 3: 4 bytes, value 0 on
 * this machine) and `function-mcc_ctrl` absent. A missing node, a missing key or a key of another length refuses. */
static bool p_raise_allowed(void)
{
    int node = adt ? adt_path_offset(adt, "/arm-io/pmgr") : -1;
    u32 len = 0, mcx = 0;
    const void *v = node >= 0 ? adt_getprop(adt, node, "mcx-fast-pcpu-frequency", &len) : NULL;
    bool have_mcx = v && len == sizeof mcx;
    bool have_mcc = false;

    if (have_mcx)
        memcpy(&mcx, v, sizeof mcx); /* ADT integers are little-endian, as the CPU */
    if (node >= 0)
        have_mcc = adt_getprop(adt, node, "function-mcc_ctrl", &len) != NULL;
    return cpuperf_p_raise_allowed(have_mcx, mcx, have_mcc);
}

static void launch_lines(enum cpuperf_why why)
{
    bool any = false;

    if (why != CPF_OK) {
        printf("cpuperf: launch refused %s\n", cpuperf_why_str(why));
        return;
    }
    for (u32 i = 0; i < g_pol.ncl; i++) {
        const struct cpuperf_cl_state *st = &g_pol.st[i];

        if (!st->writes && !st->fault)
            continue;
        any = true;
        if (st->boot_idx == CPUPERF_IDX_UNKNOWN)
            printf("cpuperf: launch c%u idx ?->%u %s\n", i, st->target, st->fault ? "fault" : "done");
        else
            printf("cpuperf: launch c%u idx %u->%u %s\n", i, st->boot_idx, st->target, st->fault ? "fault" : "done");
    }
    if (!any)
        printf("cpuperf: launch ok, nothing written\n");
}

/* Boot fields of the page (cpuperf_status.h): written before the address is published and before the hand-over.
 * smc_fail_step carries the session's why code (enum smc_sess_why), smc_shmem the session window, smc_src the session source
 * (enum smc_sess_src). */
static void boot_fields(const struct smc_sess_result *r, u32 conv, u32 mhz, enum cpuperf_why why)
{
    g_page.build_flags = build_flags();
    g_page.smc_state = r->why == SMC_SESS_OK ? CPUPERF_SMC_INIT_OK : CPUPERF_SMC_INIT_FAIL;
    g_page.smc_fail_step = r->why;
    g_page.smc_shmem = r->win;
    g_page.smc_src = r->src;
    g_page.convention_ok = conv;
    g_page.convention_mhz = mhz;
    g_page.policy_why = (u32)why;
}

#ifdef CPUPERF_FANS
static struct fanctl g_fanctl; /* the EL2 fan controller, polled by the guard's host (cpuperf_svc_poll) */
#endif
#ifdef CPUPERF_SMC_POKE
static struct smcpoke g_poke; /* the test-only SMC poke/feed, polled by the guard's host after the fan controller */
#endif
static bool g_svc_ready; /* set (release) by the boot core after cpuperf_svc_init and the boot publish; read by the hook */

/* host_present: the runtime host is present (cpuperf_host_running): a running service core, or, in a tick-host image, an EL1
 * launch. It is the policy's svc_present (the CPF_NO_SVC refusal) and the hand-over's condition. */
static void guard_boot(bool host_present, const struct smc_sess_result *r, struct smc_engine *eng, bool probe_timeout_ok)
{
    struct guard_cfg gc;
    struct guard_state gs;
    u32 conv, mhz = 0;
    enum cpuperf_why why;

    if (!probe_timeout_ok) {
        /* BU1-3: the engine still has the probe's 3 s timeout, so the guard's missing-sample rule would wait 150 times
         * longer than designed: no arming, no policy, no PSC access, no service core hand-over (g_svc_ready stays
         * false, owner stays boot, the dead-man and the hook return at once). */
        printf("cpuperf: guard disarmed (probe timeout)\n");
        return;
    }

    cpuperf_guard_cfg_t6050(&gc);
#ifdef CPUPERF_CPPC
    if (el2_cppc_src()) { /* native CPU control: the NORMAL cap is the cluster's Highest, so a guest request up to it stands; CTRL (smooth PI cap from the ceiling at 106 C, down one idx per 500 ms, up per 1 s, floor idx 8) and EMERG (one idx per 200 ms below the floor from 110 C, never a jump; a valid t_eff >= 115 C for 2 s may go to idx 0) are the last-resort net */
        gc.cl[0].ceil_idx = gc.cl[1].ceil_idx = EL2_CPPC_MAX_IDX_M;
        gc.cl[2].ceil_idx = EL2_CPPC_MAX_IDX_P;
        gc.cl[0].floor_idx = gc.cl[1].floor_idx = GUARD_CTRL_FLOOR_IDX_M; /* the CTRL floor (maintainer 2026-11-15): only EMERG goes below it */
        gc.cl[2].floor_idx = GUARD_CTRL_FLOOR_IDX_P;
    }
#endif
    guard_init(&gs, &gc);
    /* the policy first: cpuperf_svc_init puts its recorder in front of pol->io, which nobody replaces afterwards */
    cpuperf_policy_init(&g_pol, cpuperf_t6050, CPUPERF_NCLUSTERS, cpuperf_psc_hw_io(&g_psc_dry));
#ifdef CPUPERF_PSC_WRITE
    g_pol.write_build = true;
#endif
#ifdef CPUPERF_LAUNCH
    g_pol.launch_step = CPUPERF_LAUNCH;
#endif
#ifdef CPUPERF_TSENS
    g_pol.own_on_arm = true; /* the guard arms at runtime on G-TS rounds: from then on the runtime applier owns the clusters (dry in a build without CPUPERF_PSC_WRITE) */
#endif
    g_pol.svc_present = host_present;
#ifdef CPUPERF_CPPC
    g_pol.cppc = el2_cppc_src(); /* NULL before the window is served (the monitor-hosted probe): the old applier */
    if (g_pol.cppc)
        printf("cpuperf: CPPC applier on: the guest's requests drive the PSC behind the guard\n");
#endif

#ifndef CPUPERF_TSENS
    if (cpuperf_nsensors == 0) {
        /* no sensor key until H2 names one (UNRESOLVED U-B1). Nothing touches a PSC word; the page shows why. */
        printf("cpuperf: guard disarmed (no sensor table)\n");
        cpuperf_svc_init(&g_svc, eng, &g_pol, &gs, &gc, cpuperf_sensors, 0, NULL, 0, &g_page);
        g_svc.other_ep = smc_session_other_ep();
        boot_fields(r, CPUPERF_CONVST_NONE, 0, CPF_NOT_ARMED);
        cpuperf_status_publish(&g_page, &g_svc, now_ms());
        g_page_ready = true;
        return;
    }

    if (!eng) {
        /* design.md 21.6: no SMC session, so no sensor can be read. Nothing touches a PSC word and nothing is handed to the
         * service core (g_svc_ready stays false, owner stays boot); the page shows the session's why code. */
        printf("cpuperf: guard disarmed (no smc session)\n");
        cpuperf_svc_init(&g_svc, NULL, &g_pol, &gs, &gc, cpuperf_sensors, cpuperf_nsensors, NULL, 0, &g_page);
        g_svc.other_ep = smc_session_other_ep();
        boot_fields(r, CPUPERF_CONVST_NONE, 0, CPF_NOT_ARMED);
        cpuperf_status_publish(&g_page, &g_svc, now_ms());
        g_page_ready = true;
        return;
    }

    arm_rounds(&gs, &gc, eng);
#else
    /* plan BU4-3 (CPUPERF_TSENS): the guard's input is G-TS, published by the EL2 service core's sweep (cpuperf_gts_host.h); it needs neither an SMC sensor key nor an
     * SMC session (a missing engine only leaves the key round's page slots unknown). No boot-time arming rounds: the launch below
     * sees a DISARMED guard (CPF_NOT_ARMED, nothing written, nothing owned) and the guard arms at runtime on fresh G-TS rounds
     * (design 23.2 G6: a dry run until HWQ-B-R4-1/-R4-2 and a rise under load are answered). */
    printf("cpuperf: guard arms on G-TS at runtime\n");
#endif
    cpuperf_svc_init(&g_svc, eng, &g_pol, &gs, &gc, cpuperf_sensors, cpuperf_nsensors, NULL, 0, &g_page);
    g_svc.other_ep = smc_session_other_ep();
#ifdef CPUPERF_RAISE
    g_svc.pre_poll = greq_pre_poll;
#endif
#ifdef CPUPERF_TSENS
    g_svc.gts = &g_gts_pub;
#endif
#ifdef CPUPERF_FANS
    fanctl_init(&g_fanctl, fanctl_hw_put);
    if (eng)
        fanctl_set_window(&g_fanctl, r->win); /* smc_window_ok has passed for a live session */
    g_svc.fans = &g_fanctl;
    printf("cpuperf: fan controller on (SMC auto owns the fans, F0md/F1md untouched; the early override takes them at once at t_eff >= 88 C: F0 linear min->Mx by 100 C, fast ramp (800 RPM/s up, Mx in seconds), F1 = 1.08 x F0 clamped per fan; back to auto below 80 C for 60 s and on the park paths; `cpuperf fans hybrid|curve|max|auto` are manual test modes)\n");
#endif
#ifdef SMC_RESTART
    printf("restart: platform restart on (guest SYSTEM_RESET and monitor `reboot`: PMU boot_stage := 0, SMC MBSE := rest then phra, watchdog after 1000 ms; `reboot wdt` and SMC_RESTART=0 are the off switches)\n");
#endif
#ifdef CPUPERF_SMC_POKE
    smcpoke_init(&g_poke, smcpoke_hw_get);
    if (eng)
        smcpoke_set_window(&g_poke, r->win); /* smc_window_ok has passed for a live session */
    g_svc.poke = &g_poke;
    printf("cpuperf: SMC read diagnostic on (`cpuperf smc read <key>`; read-only, no writes)\n");
#endif
#ifdef SMC_TELEM
    g_svc.telem = el2_smct(); /* NULL when el2_smct_prepare did not run (not an EL1 launch): no sampler, the window is not served either */
    if (g_svc.telem)
        printf("cpuperf: SMC telemetry sampler on (read-only; page at IPA 0x%lx)\n", (u64)SMCT_WIN_BASE);
#endif
    conv = convention(&mhz);
    g_pol.convention_ok = conv == CPUPERF_CONVST_OK;
    g_pol.p_raise_allowed = p_raise_allowed();
    why = cpuperf_launch_apply(&g_pol, &g_svc.gs, launch_now_us, NULL);
    launch_lines(why);
    boot_fields(r, conv, mhz, why);
    cpuperf_status_publish(&g_page, &g_svc, now_ms());
    g_page_ready = true;
    /* the service core may already poll the hook (cpuperf_boot runs after input_handover): it ignores g_svc until here */
    /* without the runtime host nothing is handed over: owner stays boot (T13 fix 2, F1) */
    if (host_present) {
        __atomic_store_n(&g_svc_ready, true, __ATOMIC_RELEASE);
        /* the dead-man's first window starts now: CPUPERF_DEADMAN_MS for the first completed round (design.md 26.3) */
        cpuperf_svc_handover_if(&g_svc, host_present, now_ms());
        printf("cpuperf: host %s\n", CPUPERF_TICK_HOSTED ? "tick" : "svc");
    }
}

u64 cpuperf_status_addr(void)
{
    return g_page_ready ? (u64)(uintptr_t)&g_page : 0;
}

static void guard_note_print(void *ctx, const char *line)
{
    (void)ctx;
    printf("%s", line);
}

/* Console lines of the guard: every mode transition (entries and exits) and the controller steps (the guard host core
 * never prints; cpuperf_svc records them in the deferred rings, cpuperf_guard_notes formats them). The rings keep 8
 * and a call prints at most 8 lines, so this is rate-limited by construction. Called where fan_notes is. In a DARK
 * tick-host boot the lines reach the console through the TX tick relay like everything else; a debug core drains them
 * on its own cadence. */
static __attribute__((unused)) void guard_notes(void)
{
    static u32 said, trans_said;
    (void)cpuperf_guard_notes(&g_svc, &trans_said, &said, guard_note_print, NULL);
}

#ifdef CPUPERF_FANS
/* Console notes of the fan controller (which runs on the guard's host core and never prints): every auto<->manual
 * switch, every accepted fan target change (owner review 2026-11-15; bounded by the >= 1 s SMC write rate) and the
 * first target each fan accepted; plus the first failed operation. Called by the svc hook and by the probe tick, both
 * after a poll, and from the tick-host drain. */
static __attribute__((unused)) void fan_notes(void)
{
    static bool err_said;
    static u32 sw_said, tg_said;
    (void)fanctl_notes(&g_fanctl, &sw_said, &tg_said, guard_note_print, NULL);
    if (!err_said && g_fanctl.errs) {
        err_said = true;
        printf("fanctl: first failed op=%u fan=%u rc=%d (errs=%u st=%u why=%u)\n", g_fanctl.err_op, g_fanctl.err_fan, g_fanctl.err_rc, g_fanctl.errs,
               g_fanctl.state, g_fanctl.why);
    }
}
#else
static inline void fan_notes(void)
{
}
#endif

/* The deferred console notes drain: the svc hook (service core), the probe tick (main core), and - through
 * cpuperf_tick_after - every vCPU after a RAN tick step (tick host; the step lock is already released there, never
 * print inside it). The callers never overlap (a service-core image has no tick drain and vice versa; the probe tick
 * ends at the hand-over); the multi-vCPU race on the tick path is serialized by t->notes_lock (cpuperf_tick.c).
 *
 * The tick path admits the console by TRY-LOCK, never a wait (owner review 2026-11-15: the printfs inside the drain
 * take the console lock and could spin on it forever if a hung core held it): cpuperf_tick_after takes
 * cpuperf_notes_admit() first and keeps every record when it fails. spin_lock/spin_trylock are recursive per core, so
 * the drain's printfs re-enter the console lock safely and release only their inner count; cpuperf_notes_release()
 * drops the outer one after the drain. */
bool cpuperf_notes_admit(void)
{
#ifdef TICK_NOTES_RING /* the drain runs on a guest vCPU: its lines go to the log ring only, like those of the other tick writers (el2_tick_status.c, memdvfs.c, dcp_zc.c) */
    if (!iodev_console_trylock())
        return false;
    iodev_console_ring_only(true);
    return true;
#else
    return iodev_console_trylock();
#endif
}

void cpuperf_notes_release(void)
{
#ifdef TICK_NOTES_RING
    iodev_console_ring_only(false);
#endif
    iodev_console_unlock();
}

void cpuperf_notes_drain(void)
{
    cpuperf_events_drain();
    guard_notes();
    fan_notes();
#ifdef SMC_TELEM
    el2_smct_notes();
    el2_floor_lease_notes();
#endif
}

#if !CPUPERF_TICK_HOSTED
/* svc host only; in a tick-host image cpuperf_hooks.h makes this the empty inline. */
void cpuperf_svc_hook(void)
{
#ifdef CPUPERF_TSENS
    /* the G-TS sweep first, whoever owns the guard state: it touches only its own state and the carrier, so it runs before and after the maintainer switch and in a DARK boot
     * (cpuperf_gts_host.h: this call is the one that moves to the CNTHP tick of any core when the service core goes away) */
    cpuperf_gts_host_step(now_ms());
#endif
    if (!__atomic_load_n(&g_svc_ready, __ATOMIC_ACQUIRE))
        return; /* cpuperf_svc_init (a plain struct store) may still be running on the boot core */
    if (__atomic_load_n(&g_svc.owner, __ATOMIC_ACQUIRE) != CPUPERF_OWNER_SVC)
        return;
    cpuperf_svc_poll(&g_svc, now_ms());
    cpuperf_notes_drain();
}
#endif

/* Every vCPU's tick, both hosts (design.md section 26). First the dead-man judgement: no completed guard round for more than
 * CPUPERF_DEADMAN_MS (g_svc.round_ok_ms), claimed by one vCPU per CPUPERF_TICK_JUDGE_MS, taken outside the step lock so a vCPU
 * stuck inside the step cannot stop it. Then, in the tick host only, one go at the gated, try-locked step.
 * The runtime applier (the step's holder or the service core) and this drop can both reach psc_begin on one cluster word only
 * when no round completed for more than CPUPERF_DEADMAN_MS and the host then resumes. cpuperf_deadman publishes the latch
 * before its first drop, and the runtime re-checks it right before each raising store, so at most one store that already
 * passed that check lands after the drop; the runtime's next visit drops it again (cross-core rule in cpuperf_policy.h,
 * final-review S-8). psc_begin does not write while BUSY, but only for its own core: in that window
 * both cores can pass psc_begin's BUSY check on one word, so one store can land while the other's transition is BUSY.
 * What the PSC does with that store is UNRESOLVED U-B27 (the host fake assumes last write wins; review task-FR2-S8 M-1).
 * The drop comes before the one console line (printed once, by the first vCPU that drops; `hb=` is the clock of the last
 * completed round), so a console lock held by a hung vCPU can hold up only the line, never the drop. */
const struct cpuperf_status *cpuperf_boot_page(void)
{
    return &g_page;
}

#if CPUPERF_TICK_HOSTED && defined(CPUPERF_RAISE)
static u32 g_bias_seen; /* the cpuperf_bias_seq this host has taken */
#endif

void cpuperf_tick_hook(void)
{
    u64 us;
    bool dropped = false;

#if defined(CPUPERF_TSENS) && CPUPERF_TICK_HOSTED
    /* the G-TS sweep, in a tick-host image where no service core runs (cpuperf_svc_hook is the empty inline there): this is the CNTHP caller that is the exit path of
     * cpuperf_gts_host.h, on whichever core ticks, before the ready and owner checks (the sweep touches only its own state and the carrier; a second caller returns
     * at the try-lock) */
    cpuperf_gts_host_step(ticks_to_usecs(get_ticks()) / 1000u);
#endif
    if (!__atomic_load_n(&g_svc_ready, __ATOMIC_ACQUIRE))
        return; /* cpuperf_svc_init (a plain struct store) may still be running on the boot core */
    if (__atomic_load_n(&g_svc.owner, __ATOMIC_ACQUIRE) != CPUPERF_OWNER_SVC)
        return;
#if CPUPERF_TICK_HOSTED && defined(CPUPERF_RAISE)
    { /* TEST ONLY: `cpuperf bias` from the debug core once the main core is the guest (dbg_mon.c stores the request, then bumps the sequence); one tick takes each request */
        __typeof__(dbg_main_mbox()) bmb = dbg_main_mbox();
        u32 bseq = bmb ? __atomic_load_n(&bmb->cpuperf_bias_seq, __ATOMIC_ACQUIRE) : 0, seen = __atomic_load_n(&g_bias_seen, __ATOMIC_RELAXED);
        s32 bv;

        if (bmb && bseq != seen && __atomic_compare_exchange_n(&g_bias_seen, &seen, bseq, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED) && cpuperf_bias_valid(bmb->cpuperf_bias_req, &bv))
            g_svc.bias_mc = bv;
    }
#endif
    us = ticks_to_usecs(get_ticks());
    { /* the deferred notes drain after a RAN step, OUTSIDE the step lock (cpuperf_tick_step released it before
         * returning) and one drainer at a time (cpuperf_tick_after's try-lock): the load run sees every guard
         * transition, fan switch and fan target change in a tick-host (production) image */
        u32 rc = cpuperf_tick_run(&g_tick, &g_svc, CPUPERF_TICK_HOSTED, us, &dropped);
        (void)cpuperf_tick_after(&g_tick, rc);
    }
    if (dropped && !__atomic_exchange_n(&g_deadman_said, true, __ATOMIC_RELAXED))
        printf("cpuperf: deadman drop mask=0x%x hb=%llu ms now=%llu ms\n", cpuperf_deadman_mask(&g_pol),
               (unsigned long long)__atomic_load_n(&g_svc.round_ok_ms, __ATOMIC_RELAXED), (unsigned long long)(us / 1000u));
}

#if CPUPERF_TICK_HOSTED
/* The park paths (cpuperf_hooks.h): the same drop as the dead-man, at once, for a core that is about to park for good. Tick host only;
 * in a service-core image cpuperf_hooks.h makes this the empty inline (that core keeps judging and keeps the fans). */
void cpuperf_park_hook(void)
{
#ifdef SMC_TELEM
    el2_floor_lease_park(); /* a held GPU clock floor ends with the guest */
#endif
    if (!__atomic_load_n(&g_svc_ready, __ATOMIC_ACQUIRE))
        return;
#ifdef CPUPERF_FANS
    fanctl_release(&g_fanctl); /* non-blocking: the guard's host writes md=0 (SMC auto) on its next poll */
#endif
    (void)cpuperf_tick_park(&g_svc, CPUPERF_TICK_HOSTED);
}
#endif

#ifdef CPUPERF_FANS
/* `cpuperf fans auto|curve|max|hybrid` (main core, manual test modes; auto is the default): the mode request; the host applies it at its next fan cycle. */
int cpuperf_mon_fans(u32 mode, char *out, u32 max)
{
    static const char *const nm[] = {"auto", "curve", "max", "hybrid"};

    if (mode > FAN_MODE_HYBRID)
        return -EINVAL;
    fanctl_set_mode(&g_fanctl, mode);
    printf("cpuperf: fans %s requested (state %u; the host applies it at its next poll)\n", nm[mode], g_fanctl.state);
    if (max)
        snprintf(out, max, "cpuperf: fans %s requested (state %u)\n", nm[mode], g_fanctl.state);
    return 0;
}
#endif
#ifdef CPUPERF_RAISE
/* `cpuperf raise` and `cpuperf bias` (cpuperf_raise.h): main-core mailbox commands. They run in dbg_mbox_service, in the same loop and on
 * the same core as cpuperf_probe_ui_tick, so they never overlap the guard's step, the applier or the dead-man judgement. */
struct raise_out {
    char *buf;
    u32 max, len;
};

static void raise_say(void *ctx, const char *line)
{
    struct raise_out *o = ctx;

    printf("%s\n", line); /* the console first: a hang in the store leaves the line there */
    if (o->max && o->len + 1 < o->max) {
        u32 n = (u32)strlen(line);

        if (n > o->max - o->len - 2)
            n = o->max - o->len - 2;
        memcpy(o->buf + o->len, line, n);
        o->len += n;
        o->buf[o->len++] = '\n';
        o->buf[o->len] = '\0';
    }
}

static u64 raise_now_us(void *ctx)
{
    (void)ctx;
    return ticks_to_usecs(get_ticks());
}

/* The guard requests the debug core posts while the main core serves no mailbox command (cpuperf_greq.h); run by cpuperf_svc_poll on whichever core hosts the guard. */
static void greq_pre_poll(struct cpuperf_svc *s)
{
    static struct cpuperf_greq g;
    struct raise_out o = {NULL, 0, 0};
    struct cpuperf_raise_io io = {raise_say, raise_now_us, &o};

    if (!g.req && !dbg_main_greq_words(&g.req, &g.ack))
        return; /* the DBG region is not accepted yet */
#ifdef SMC_RESTART
    g.restart = platform_restart_hosted; /* `reboot` of the monitor: the platform restart, run here because this host already has the engine (smc_restart.h) */
#endif
    (void)cpuperf_greq_serve(s, &g, &io);
}

/* 1 the ADT table of the cluster equals the compiled one, -1 it differs, 0 it is not there to compare (noted, not refused) */
static int raise_adt_table(u32 cl)
{
    int node = adt && cl < CPUPERF_NCLUSTERS ? adt_path_offset(adt, "/arm-io/pmgr") : -1;
    u32 len = 0;
    const void *v = node >= 0 ? adt_getprop(adt, node, cpuperf_t6050[cl].adt_table, &len) : NULL;

    if (!v)
        return 0;
    return cpuperf_table_check(&cpuperf_t6050[cl], v, len) == 0 ? 1 : -1;
}

static const char *raise_mode_name(enum guard_mode m)
{
    return m == GUARD_DISARMED ? "DISARMED" : m == GUARD_NORMAL ? "NORMAL" : m == GUARD_CTRL ? "CTRL" : m == GUARD_EMERG ? "EMERG" : "?";
}

static bool raise_hosted(struct raise_out *o, const char *what)
{
    if (__atomic_load_n(&g_svc_ready, __ATOMIC_ACQUIRE) && __atomic_load_n(&g_svc.owner, __ATOMIC_ACQUIRE) == CPUPERF_OWNER_SVC)
        return true;
    char line[120];

    snprintf(line, sizeof line, "cpuperf: %s refused not-armed (the guard is not hosted yet: `cpuperf start` and `cpuperf gts on` first) (no store)", what);
    raise_say(o, line);
    return false;
}

int cpuperf_mon_raise(u64 cluster, u64 idx, char *out, u32 max)
{
    struct raise_out o = {out, max, 0};
    struct cpuperf_raise_io io = {raise_say, raise_now_us, &o};
    u32 cl = cluster > 0xffffffffu ? 0xffffffffu : (u32)cluster;

    if (max)
        out[0] = '\0';
    if (!raise_hosted(&o, "raise"))
        return -EINVAL;
    return cpuperf_raise_exec(&g_svc, cl, idx > 0xffffffffu ? 0xffffffffu : (u32)idx, raise_adt_table(cl), &io) < 0 ? -EINVAL : 0;
}

int cpuperf_mon_unlatch(char *out, u32 max)
{
    struct raise_out o = {out, max, 0};
    struct cpuperf_raise_io io = {raise_say, raise_now_us, &o};

    if (max)
        out[0] = '\0';
    if (!raise_hosted(&o, "unlatch"))
        return -EINVAL;
    return cpuperf_unlatch_exec(&g_svc, &io) < 0 ? -EINVAL : 0;
}

int cpuperf_mon_apsc(u64 cluster, bool disable, char *out, u32 max)
{
    struct raise_out o = {out, max, 0};
    struct cpuperf_raise_io io = {raise_say, raise_now_us, &o};
    u32 cl = cluster > 0xffffffffu ? 0xffffffffu : (u32)cluster;

    if (max)
        out[0] = '\0';
    if (!raise_hosted(&o, "apsc"))
        return -EINVAL;
    return cpuperf_apsc_exec(&g_svc, cl, disable, raise_adt_table(cl), &io) < 0 ? -EINVAL : 0;
}

/* One iteration of the guard host from inside a command: the same tick the UI loop makes (the dead-man judgement, then one gated step), and
 * the main core's heartbeat, so the debug core's stall check sees a live core while the command waits for an event. */
static void raise_pump(void)
{
    u64 us = ticks_to_usecs(get_ticks());
    bool dropped = false;

    (void)cpuperf_tick_run(&g_tick, &g_svc, true, us, &dropped);
    dbg_main_heartbeat();
}

#define BIAS_ROUND_WAIT_MS 3000u /* failure bound for the wait on a completed guard round (rounds come every 1000 ms) */
#define BIAS_SETTLE_MS 200u      /* failure bound for the applier to finish the stores the new mode asked for */

/* `cpuperf bias`: set the offset, wait for the first guard round that stepped with it (the event; at most BIAS_ROUND_WAIT_MS), then for the
 * applier to settle (no pending check on any cluster, at least two visits per cluster), and say what the guard made of it. */
int cpuperf_mon_bias(s64 milli_c, char *out, u32 max)
{
    struct raise_out o = {out, max, 0};
    char line[200];
    s32 v, old;
    u32 r0, polls = 0;
    u64 t0;
    bool pending;

    if (max)
        out[0] = '\0';
    if (!raise_hosted(&o, "bias"))
        return -EINVAL;
    if (!cpuperf_bias_valid(milli_c, &v)) {
        snprintf(line, sizeof line, "cpuperf: bias refused: %lld mC is outside +-%d", (long long)milli_c, CPUPERF_BIAS_MAX_MC);
        raise_say(&o, line);
        return -EINVAL;
    }
    old = g_svc.bias_mc;
    g_svc.bias_mc = v;
    r0 = g_svc.rounds;
    t0 = ticks_to_msecs(get_ticks());
    while (g_svc.rounds == r0 && ticks_to_msecs(get_ticks()) - t0 < BIAS_ROUND_WAIT_MS)
        raise_pump();
    if (g_svc.rounds == r0) {
        snprintf(line, sizeof line, "cpuperf: bias %d -> %d mC set, but no guard round completed within %u ms (is `cpuperf gts on` set?); mode %s", old, v,
                 BIAS_ROUND_WAIT_MS, raise_mode_name(g_svc.gs.mode));
        raise_say(&o, line);
        return -EINVAL;
    }
    t0 = ticks_to_msecs(get_ticks());
    do {
        raise_pump();
        polls++;
        pending = false;
        for (u32 i = 0; i < g_pol.ncl; i++)
            pending |= g_pol.st[i].pending != 0;
    } while ((pending || polls < 2u * g_pol.ncl) && ticks_to_msecs(get_ticks()) - t0 < BIAS_SETTLE_MS);
    if (g_svc.gs.t_eff_mc == INT32_MAX)
        snprintf(line, sizeof line, "cpuperf: bias %d -> %d mC: round %u hottest bad, mode %s, caps %u/%u/%u, target %u/%u/%u", old, v, g_svc.rounds,
                 raise_mode_name(g_svc.gs.mode), g_svc.gs.cap[0], g_svc.gs.cap[1], g_svc.gs.cap[2], g_pol.st[0].target, g_pol.st[1].target,
                 g_pol.st[2].target);
    else
        snprintf(line, sizeof line, "cpuperf: bias %d -> %d mC: round %u hottest %d mC, mode %s, caps %u/%u/%u, target %u/%u/%u", old, v, g_svc.rounds,
                 g_svc.gs.t_eff_mc, raise_mode_name(g_svc.gs.mode), g_svc.gs.cap[0], g_svc.gs.cap[1], g_svc.gs.cap[2], g_pol.st[0].target,
                 g_pol.st[1].target, g_pol.st[2].target);
    raise_say(&o, line);
    snprintf(line, sizeof line, "cpuperf: bias psc c0=0x%llx c1=0x%llx c2=0x%llx pending=%u", (unsigned long long)g_pol.io->rd64(g_pol.io->ctx, g_pol.cl[0].psc_pa),
             (unsigned long long)g_pol.io->rd64(g_pol.io->ctx, g_pol.cl[1].psc_pa), (unsigned long long)g_pol.io->rd64(g_pol.io->ctx, g_pol.cl[2].psc_pa),
             pending ? 1u : 0u);
    raise_say(&o, line);
    return 0;
}

#ifdef CPUPERF_SMC_POKE
/* `cpuperf smc read <key>` (read-only diagnostic, smcpoke.h), main core, from dbg_mbox_service. The SMC work runs on the guard's host (the same
 * engine and window as the key round and the fan controller); the command posts it and waits for the answer (3 s) while pumping the host
 * where the host is this core's own tick (CPUPERF_RAISE images, as `cpuperf bias`). */
#define POKE_WAIT_MS 3000u

static void poke_say(char *out, u32 max, u32 *len, const char *line)
{
    printf("%s\n", line);
    if (max && *len + 1 < max) {
        u32 n = (u32)strlen(line);

        if (n > max - *len - 2)
            n = max - *len - 2;
        memcpy(out + *len, line, n);
        out[*len + n] = '\n';
        out[*len + n + 1] = '\0';
        *len += n + 1;
    }
}

static void poke_hex(char *dst, u32 cap, const u8 *b, u32 n)
{
    static const char h[] = "0123456789abcdef";
    u32 k = 0;

    for (u32 i = 0; i < n && k + 3 <= cap; i++) {
        dst[k++] = h[b[i] >> 4];
        dst[k++] = h[b[i] & 15];
    }
    dst[k] = '\0';
}

/* The next space-separated word of *p into w (cap bytes); false when none. */
static bool poke_word(const char **p, char *w, u32 cap)
{
    const char *s = *p;
    u32 n = 0;

    while (*s == ' ')
        s++;
    if (!*s)
        return false;
    while (*s && *s != ' ') {
        if (n + 1 >= cap)
            return false;
        w[n++] = *s++;
    }
    w[n] = '\0';
    *p = s;
    return true;
}

/* Post and wait: 0 answered, SMC_ENG_ETIMEDOUT when the host did not answer, SMC_ENG_EBUSY when an earlier request is still open. */
static int poke_run(u32 key)
{
    u32 seq = 0;
    u64 t0 = ticks_to_msecs(get_ticks());

    if (!smcpoke_post(&g_poke, key, &seq))
        return SMC_ENG_EBUSY;
    while (!smcpoke_done(&g_poke, seq) && ticks_to_msecs(get_ticks()) - t0 < POKE_WAIT_MS) {
#ifdef CPUPERF_RAISE
        raise_pump();
#endif
    }
    return smcpoke_done(&g_poke, seq) ? 0 : SMC_ENG_ETIMEDOUT;
}

static const char *poke_type(const struct smcpoke_res *r, char t[5])
{
    for (u32 i = 0; i < 4; i++)
        t[i] = r->type[i] >= 0x20 && r->type[i] < 0x7f ? r->type[i] : '?';
    t[4] = '\0';
    return t;
}

int cpuperf_mon_smc(const char *text, char *out, u32 max)
{
    char line[400], w1[16], hx[2 * SMCPOKE_MAXLEN + 1], ty[5];
    const char *p = text;
    u32 len = 0, key = 0;
    int rc;

    if (max)
        out[0] = '\0';
    if (!poke_word(&p, w1, sizeof w1))
        return -EINVAL;
    if (!smcpoke_key_parse(w1, &key)) {
        poke_say(out, max, &len, "smc: the key must be exactly four printable characters");
        return -EINVAL;
    }
    rc = poke_run(key);
    if (rc == 0 && g_poke.res.status == SMCPOKE_OK) {
        const struct smcpoke_res *r = &g_poke.res;

        poke_hex(hx, sizeof hx, r->data, r->n);
        snprintf(line, sizeof line, "smc: %s len %u type %s flags 0x%02x value %s", w1, r->len, poke_type(r, ty), r->flags, hx);
    } else {
        snprintf(line, sizeof line, "smc: read %s failed: %s (rc %d)", w1, rc ? (rc == SMC_ENG_EBUSY ? "an earlier request is still open" : "no answer from the host within 3 s") : smcpoke_err_str((int)g_poke.res.status),
                 g_poke.res.rc);
        rc = rc ? rc : SMC_ENG_EIO;
    }
    poke_say(out, max, &len, line);
    return rc;
}
#endif
#endif /* CPUPERF_RAISE */
#endif /* CPUPERF_GUARD */

/* The SMC part of the boot: the session adoption and, in a SMC_KEY_PROBE image, the one read-only key walk. Nothing about the guard. */
struct smc_part {
    struct smc_sess_result r;
    struct smc_engine *eng;
    bool probe_timeout_ok; /* false: the engine still has the probe's 3 s timeout (the guard must not use it) */
};

static void smc_part(struct smc_part *sp)
{
    struct smc_sess_result *r = &sp->r;

    sp->eng = NULL;
    sp->probe_timeout_ok = true;
    printf("smc: breadcrumb 1: session open next (adopts the trackpad AFE session, sends nothing)\n");
    /* design.md section 21: adopt the trackpad AFE session (nothing sent), or the own recipe in SMC_SESSION_OWN builds only */
    const struct smc_xport *x = smc_session_open(r);

    if (x)
        printf("smc: session %s win=0x%016llx first_id=%u in %llu us\n", r->src == SMC_SESS_SRC_OWN ? "own" : "afe",
               (unsigned long long)r->win, r->first_id, (unsigned long long)r->elapsed_us);
    else if (r->why == SMC_SESS_WINDOW)
        printf("smc: session fail %s win=0x%016llx\n", smc_sess_why_str(r->why), (unsigned long long)r->win);
    else
        printf("smc: session fail %s\n", smc_sess_why_str(r->why));

#if defined(SMC_KEY_PROBE) || defined(CPUPERF_GUARD)
    if (x) {
        /* a second open (the launch after the menu's `cpuperf start`) returns the same session: the engine keeps its IDs and
         * requests in flight */
        if (g_smc_eng.x != x)
            smc_eng_init(&g_smc_eng, x, 0, r->first_id);
        sp->eng = &g_smc_eng;
    }
#else
    (void)x;
#endif

#if defined(SMC_KEY_PROBE) && defined(CPUPERF_SMC_SESSION_ONLY)
    /* A CPUPERF_FANS image needs the session, not the 3600-key walk: the walk runs ~14 s on the boot core (3 s request timeout, 20 ms
     * a key), which starved the main-core heartbeat when it overlapped `uefi launch` (hw run cpu-native-fans: "main core not responding"). */
    if (sp->eng)
        printf("smc: key walk skipped (CPUPERF_FANS=1 or CPUPERF_SMC_POKE=1: the session only)\n");
#elif defined(SMC_KEY_PROBE)
    if (sp->eng) {
        /* the session window passed smc_window_ok (64 bytes inside iop-smc-nub, one 16 KiB page); the probe reads at most
         * SMC_SHMEM_USE_LEN bytes of it. Without a session there is no engine and the probe prints nothing (design.md 21.6). */
#ifdef SMC_PROBE_UI
        g_pu_win = r->win;
        g_pu_eng = sp->eng;
#endif
        smc_probe_init(&g_smc_probe, sp->eng, (const u8 *)(uintptr_t)r->win, SMC_SHMEM_USE_LEN, probe_put, NULL);
        smc_probe_set_rd8(&g_smc_probe, shmem_rd8);
        smc_probe_set_names(&g_smc_probe, g_smc_probe_names, SMC_PROBE_MAX_KEYS);
        /* the probe's longer timeout (3 s, D§16 V1) holds for the walk only; the engine is fresh here, so no ID is
         * SENT and the setter cannot refuse */
        (void)smc_eng_set_timeout(sp->eng, SMC_PROBE_REQ_TIMEOUT_US);
        printf("smc: breadcrumb 2: key walk next (read-only SMC key reads over the adopted session)\n");
        while (smc_probe_step(&g_smc_probe))
            ;
        if (!smc_eng_set_timeout(sp->eng, 0)) {
            printf("smc: probe timeout restore fail\n");
            sp->probe_timeout_ok = false;
        }
    }
#endif
}

#if defined(WLAN_UP) || defined(WLAN_BOOT) || defined(SMC_RESTART)
/* The engine is one core's at a time. At the hold the guard's host is the main core's own tick (wlan_up.c); at the launch, once
 * cpuperf_boot has handed the guard over, the launch helper's el2_work_tick runs cpuperf_svc_poll on the same engine while the boot core
 * runs wlan_boot_launch (run wlan2-n1: a gP13 read that completed was followed by one that did not, 20 ms apart). The WLAN client takes
 * the tick's step lock around its SMC traffic: the helper's step is then BUSY and does nothing. Bounded: a step is one engine action. */
bool cpuperf_smc_borrow(bool take, u32 wait_us)
{
#ifdef CPUPERF_GUARD
    u64 t0 = get_ticks();

    if (!take) {
        __atomic_store_n(&g_tick.lock, 0u, __ATOMIC_RELEASE);
        return true;
    }
    while (__atomic_exchange_n(&g_tick.lock, 1u, __ATOMIC_ACQUIRE)) {
        if (ticks_to_usecs(get_ticks() - t0) > wait_us)
            return false;
        udelay(10);
    }
    return true;
#else
    (void)take;
    (void)wait_us;
    return true;
#endif
}

/* The image's one SMC engine and its session window for the WLAN bring-up client (wlan_up.c, main core, at the hold; wlan_boot.c at the
 * launch, under cpuperf_smc_borrow) and for the platform restart (smc_restart.c, under cpuperf_smc_borrow, or as the guard's own host). NULL until a session opened. */
struct smc_engine *cpuperf_smc_engine(u64 *win)
{
#if defined(SMC_KEY_PROBE) || defined(CPUPERF_GUARD)
    struct smc_sess_result r;

    if (!g_smc_eng.x || !smc_session_open(&r))
        return NULL;
    *win = r.win;
    return &g_smc_eng;
#else
    (void)win;
    return NULL;
#endif
}
#endif

void cpuperf_boot(bool svc_present)
{
    struct smc_part sp;

    (void)svc_present; /* the runtime host is present (cpuperf_host_running); read only by the guard */
#ifdef CPUPERF_GUARD
    printf("%s\n", cpuperf_build_banner()); /* D§5.4.2: the first console line of the cpuperf code */
#endif
    smc_part(&sp);
#ifdef CPUPERF_GUARD
    printf("cpuperf: breadcrumb 3: guard_boot next (convention loop on this core, then the guard is armed from G-TS rounds when the debug core publishes them)\n");
    guard_boot(svc_present, &sp.r, sp.eng, sp.probe_timeout_ok);
#endif
}
#if defined(CPUPERF_GUARD) && (!defined(CPUPERF_PSC_WRITE) || defined(CPUPERF_RAISE))
#define CPUPERF_PROBE_HOSTED 1
#endif
#ifdef CPUPERF_PROBE_HOSTED
/* The guard host in a probe image does not need the SMC. `cpuperf gts on` (debug core) is what the guard's input needs; the main core sees the flag
 * here and hosts the guard (guard_boot with no engine: the G-TS source needs no SMC session), so `cpuperf` shows the page and the guard arms from the
 * rounds. `cpuperf start` (the SMC session adoption and key walk) is separate; when the host is already up it only attaches the engine. */
#ifdef CPUPERF_TSENS
static void probe_host_without_smc(void)
{
    struct smc_sess_result r;

    if (__atomic_load_n(&g_svc_ready, __ATOMIC_ACQUIRE) || !cpuperf_gts_hw_enabled())
        return;
    memset(&r, 0, sizeof r);
    printf("%s\n", cpuperf_build_banner());
    printf("cpuperf: gts is on: hosting the guard on this core, no SMC session (`cpuperf start` adds it)\n");
    guard_boot(true, &r, NULL, true);
    g_page.smc_state = CPUPERF_SMC_OFF; /* guard_boot's boot fields say init-ok for a zeroed result */
    g_page.smc_fail_step = 0;
}

/* One console line per G-TS event the main core can see in the debug core's published rounds (it reads the carrier with its own cursor, like the
 * guard host): the first round, a change of state or of the fresh mask, and every 5th round (so that a run sees the values move or stay equal). */
static void probe_gts_note(void)
{
    static u32 cursor, last_fresh = 0xffffffffu, last_state = 0xffffffffu;
    struct guard_sample out[GTS_NCLUSTER];
    struct tsens_gts_info inf;

    if (!tsens_gts_consume_info(&g_gts_pub, &cursor, out, &inf))
        return;
    if (cursor == 1 || inf.fresh_mask != last_fresh || inf.state != last_state || cursor % 5u == 0)
        printf("gts: round %u state=%u fresh=0x%x why=%u mc=%d%s,%d%s,%d%s\n", cursor, inf.state, inf.fresh_mask, inf.why, out[0].mc,
               out[0].present ? "" : "(missing)", out[1].mc, out[1].present ? "" : "(missing)", out[2].mc, out[2].present ? "" : "(missing)");
    last_fresh = inf.fresh_mask;
    last_state = inf.state;
}
#endif

/* The SMC part of a `cpuperf start` after the guard is already hosted: the engine joins the running host (no second guard_boot, which would reset the
 * guard and its dead-man state), and the boot fields of the page that describe the session are refreshed. */
static void probe_attach_smc(const struct smc_part *sp)
{
    struct smc_engine *eng = sp->probe_timeout_ok ? sp->eng : NULL;

    g_svc.eng = eng;
#ifdef CPUPERF_FANS
    if (eng)
        fanctl_set_window(&g_fanctl, sp->r.win);
#endif
#ifdef CPUPERF_SMC_POKE
    if (eng)
        smcpoke_set_window(&g_poke, sp->r.win);
#endif
    g_svc.other_ep = smc_session_other_ep();
    g_page.smc_state = sp->r.why == SMC_SESS_OK ? CPUPERF_SMC_INIT_OK : CPUPERF_SMC_INIT_FAIL;
    g_page.smc_fail_step = sp->r.why;
    g_page.smc_shmem = sp->r.win;
    g_page.smc_src = sp->r.src;
    printf("cpuperf: smc part joined the running guard host (engine %s)\n", eng ? "attached" : "none");
}
#endif
#ifdef SMC_PROBE_UI
#ifdef CPUPERF_PROBE_HOSTED
/* A console line when the hosted guard changes mode: the event a run waits for (DISARMED -> NORMAL once G-TS rounds arm it, the trips of the
 * bias test and their recovery). */
static void probe_guard_note(void)
{
    static u32 last = 0xffffffffu;
    static const char *const nm[] = {"DISARMED", "NORMAL", "CTRL", "EMERG"};
    u32 m = (u32)g_svc.gs.mode;

    if (m == last || m > 3)
        return;
    if (last != 0xffffffffu) {
        if (g_svc.gs.t_eff_mc == INT32_MAX)
            printf("cpuperf: guard mode %s -> %s t_eff=bad round=%u caps=%u/%u/%u\n", nm[last], nm[m], g_svc.rounds, g_svc.gs.cap[0], g_svc.gs.cap[1], g_svc.gs.cap[2]);
        else
            printf("cpuperf: guard mode %s -> %s t_eff=%d round=%u caps=%u/%u/%u\n", nm[last], nm[m], g_svc.gs.t_eff_mc, g_svc.rounds, g_svc.gs.cap[0],
                   g_svc.gs.cap[1], g_svc.gs.cap[2]);
    }
    last = m;
}
#endif
/* The one-time start of the probe stage's SMC work. A probe image does nothing of it on its own (run cpu-thermal-1b: everything went
 * silent a few seconds after `sideload: TADFU ready`, with the SMC probe and the debug core's sweep both suspects): `cpuperf start` (main
 * core, from dbg_mbox_service) sets this, or SMC_PROBE_UI_AUTO=1 builds start it at once, as before. The delay of CPUPERF_PROBE_UI_DELAY_MS
 * after boot still applies. */
#if defined(SMC_PROBE_UI_AUTO) || defined(CPUPERF_SMC_SESSION_ONLY) /* the fan controller needs the session: armed like CPUPERF_GTS_AUTO arms the guard */
static bool g_probe_go = true;
#else
static bool g_probe_go;
#endif

int cpuperf_probe_start(char *out, u32 max)
{
    const char *what = g_probe_go ? "cpuperf: start already requested (the walk starts at the first UI tick after the boot delay)"
                                  : "cpuperf: start requested: the SMC session adoption and the key walk begin at the next UI tick (after the boot delay)";

    g_probe_go = true;
    printf("%s\n", what);
    if (max)
        snprintf(out, max, "%s\n", what);
    return 0;
}

/* Probe-stage hook (thermal probe, branch test/m5-pro-thermal-probe): the boot core's UI loop calls this every tick. A probe image
 * (`monitor uefi launch` never runs) opens the SMC session by adoption and walks the key table once CPUPERF_PROBE_UI_DELAY_MS
 * after boot (the debug core's hwprobe reads come first), then walks the temperature/fan/power keys again
 * CPUPERF_PROBE_UI_REPEAT_MS later (no names buffer: phase A only) so a value can be compared across two reads. Reads only. */
void cpuperf_probe_ui_tick(u32 now_ms)
{
    static u8 stage;      /* 0 = first walk pending, 1 = repeat pending, 2 = done */
    static u32 t_first;   /* now_ms when the first walk ended */
    static bool said;

    if (!said) {
        said = true;
        /* the one line that says what this tick will do: until `cpuperf gts on` / `cpuperf start` it touches nothing (no MMIO, no store, no SMC) */
        printf("cpuperf: probe tick up at %u ms: raise=%u psc_write=%u hosted=%u gts_on=%u; idle until `cpuperf gts on` or `cpuperf start`\n", now_ms,
#ifdef CPUPERF_RAISE
               1u,
#else
               0u,
#endif
#ifdef CPUPERF_PSC_WRITE
               1u,
#else
               0u,
#endif
#ifdef CPUPERF_PROBE_HOSTED
               1u,
#else
               0u,
#endif
#ifdef CPUPERF_TSENS
               cpuperf_gts_hw_enabled() ? 1u : 0u);
#else
               0u);
#endif
    }

#ifdef CPUPERF_TSENS
    /* the G-TS sweep on every boot stage of the main core (hold, menu, probe): cpuperf_svc_hook runs only on the input service core, which starts at launch, so before
     * it nothing else sweeps while probe_host_without_smc below waits for rounds. A second caller (the service core after launch) returns at the try-lock. */
    cpuperf_gts_host_step(ticks_to_msecs(get_ticks()));
#endif
#if defined(CPUPERF_GUARD) && !defined(CPUPERF_PSC_WRITE)
    /* Dry-run host of the guard (design 23.2 G6: "G-TS runs in the H3 dry run only"): from the first walk on, this tick is the runtime
     * host: it consumes the debug core's G-TS rounds and steps the guard, one cpuperf_svc_poll per UI tick. No PSC store exists in this
     * build (cpuperf_psc_hw.c), so the runtime applier can only count would_write; nothing reaches hardware. */
    if (__atomic_load_n(&g_svc_ready, __ATOMIC_ACQUIRE))
        cpuperf_svc_poll(&g_svc, ticks_to_msecs(get_ticks())); /* the clock of guard_boot's now_ms(); the parameter shadows it here */
#endif
    if (__atomic_load_n(&g_svc_ready, __ATOMIC_ACQUIRE)) {
        guard_notes();
        fan_notes();
        }
#ifdef CPUPERF_TSENS
#ifdef CPUPERF_PROBE_HOSTED
    probe_host_without_smc();
#endif
    probe_gts_note();
#endif
#ifdef CPUPERF_PROBE_HOSTED
    if (__atomic_load_n(&g_svc_ready, __ATOMIC_ACQUIRE))
        probe_guard_note();
#endif
#ifdef CPUPERF_RAISE
    /* CPUPERF_RAISE image (a PSC store exists): this tick is the tick host of the guard AND the dead-man's judge, because no vCPU ticks in
     * monitor mode. cpuperf_tick_run judges the dead-man first (no completed guard round for CPUPERF_DEADMAN_MS drops every cluster of the
     * dead-man mask to idx 0), then does one step under the tick gate (CPUPERF_TICK_GATE_US: the applier's psc_check after a store is
     * never closer than one gate period to it, as on every vCPU tick). The step is the same cpuperf_svc_poll. */
    if (__atomic_load_n(&g_svc_ready, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&g_svc.owner, __ATOMIC_ACQUIRE) == CPUPERF_OWNER_SVC) {
        u64 us = ticks_to_usecs(get_ticks());
        bool dropped = false;

        (void)cpuperf_tick_run(&g_tick, &g_svc, true, us, &dropped);
        cpuperf_events_drain();
        guard_notes();
        if (dropped && !__atomic_exchange_n(&g_deadman_said, true, __ATOMIC_RELAXED))
            printf("cpuperf: deadman drop mask=0x%x hb=%llu ms now=%llu ms\n", cpuperf_deadman_mask(&g_pol),
                   (unsigned long long)__atomic_load_n(&g_svc.round_ok_ms, __ATOMIC_RELAXED), (unsigned long long)(us / 1000u));
    }
#endif
    if (stage == 0) {
        if (!g_probe_go || !cpuperf_probe_ui_due(false, now_ms, 0, CPUPERF_PROBE_UI_DELAY_MS))
            return;
        stage = 1;
        printf("smc: probe-ui first walk at %u ms (the session adoption and the key walk start now, nothing was sent to the SMC before)\n", now_ms);
#ifdef CPUPERF_PROBE_HOSTED
        {
            struct smc_part sp;

            smc_part(&sp);
            if (__atomic_load_n(&g_svc_ready, __ATOMIC_ACQUIRE)) {
                probe_attach_smc(&sp); /* `cpuperf gts on` hosted the guard already */
            } else {
                printf("%s\n", cpuperf_build_banner());
                printf("cpuperf: breadcrumb 3: guard_boot next (convention loop on this core, then the guard is armed from G-TS rounds when the debug core publishes them)\n");
                guard_boot(true, &sp.r, sp.eng, sp.probe_timeout_ok); /* this tick hosts the guard (a dry run, or the CPUPERF_RAISE tick host): hand-over and ready flag */
            }
        }
#else
        cpuperf_boot(false);
#endif
        t_first = ui_clock_ms();
        if (!g_pu_eng)
            stage = 2;
    } else if (stage == 1) {
        if (!cpuperf_probe_ui_due(true, now_ms, t_first, CPUPERF_PROBE_UI_REPEAT_MS))
            return;
        stage = 2;
        printf("smc: probe-ui repeat walk at %u ms (%u ms after the first)\n", now_ms, now_ms - t_first);
        smc_probe_init(&g_smc_probe, g_pu_eng, (const u8 *)(uintptr_t)g_pu_win, SMC_SHMEM_USE_LEN, probe_put, NULL);
        smc_probe_set_rd8(&g_smc_probe, shmem_rd8);
        (void)smc_eng_set_timeout(g_pu_eng, SMC_PROBE_REQ_TIMEOUT_US);
        while (smc_probe_step(&g_smc_probe))
            ;
        (void)smc_eng_set_timeout(g_pu_eng, 0);
        printf("smc: probe-ui done\n");
    }
}
#endif /* SMC_PROBE_UI */
#endif /* SMC_INIT_PROBE */
