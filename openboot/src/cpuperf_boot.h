/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Boot-core call site of the CPU performance work and the two runtime hooks (plan Tasks 11 and 13; design D§3,
 * D§5.4.3, D§5.4.4, D§5.5). Hardware glue: linked only into images built with SMC_INIT_PROBE=1 and called from
 * uefi_launch.c on the boot core, after input_handover (T13 fix 1) and before the guest is entered.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers),
 * later a native Windows driver.
 *
 *   CPUPERF_GUARD=1  first line `cpuperf: build PSC_WRITE=0` or `cpuperf: build PSC_WRITE=1 gate=<gate>` (D§5.4.2).
 *   SMC_INIT_PROBE=1 (H1, hw-queue Q-BD2): smc_session_open (smc.h, design.md section 21) and one line,
 *                    `smc: session afe win=0x<16 hex> first_id=<n> in <us> us` (the trackpad AFE session adopted, nothing
 *                    sent), `smc: session own win=0x<16 hex> first_id=<n> in <us> us` (SMC_SESSION_OWN builds only), or
 *                    `smc: session fail <taken|afe-off|afe-fail|afe-busy|region|mbox|send|timeout|window>`, followed by
 *                    ` win=0x<16 hex>` for window. No key message.
 *   SMC_KEY_PROBE=1  (H2, hw-queue Q-BD3): then, only with a session, the read-only key walk of smc_probe.h over the
 *                    session's mailbox transport, one console line per key, key-info from the session window. Without a
 *                    session nothing more is printed.
 *   CPUPERF_GUARD=1  then (D§3 steps 2-6), with an empty sensor table (cpuperf_nsensors == 0):
 *                    `cpuperf: guard disarmed (no sensor table)`, the boot fields of the status page, and nothing
 *                    more: no PSC access and no hand-over (the service core's hook stays a single load). Without a
 *                    session (and a non-empty table) `cpuperf: guard disarmed (no smc session)`, the boot fields and
 *                    nothing more, as above. Otherwise three
 *                    arming rounds 200 ms apart (synchronous reads, guard_step; `cpuperf: guard <mode> t_eff=<mC|bad>`),
 *                    the convention check on cluster 0 (`cpuperf: convention ok <mhz> MHz` or
 *                    `cpuperf: convention fail <busy|index|freq|clock>`), the ADT A2 rule (/arm-io/pmgr
 *                    mcx-fast-pcpu-frequency, function-mcc_ctrl), cpuperf_launch_apply (`cpuperf: launch c<n> idx <a>-><b>
 *                    done|fault` per written or faulted cluster, `cpuperf: launch ok, nothing written`, or
 *                    `cpuperf: launch refused <why>`), the boot fields of the status page, and the release hand-over to
 *                    the runtime host (cpuperf_svc_handover) with the line `cpuperf: host svc` (the service core) or
 *                    `cpuperf: host tick` (the per-vCPU tick, CPUPERF_HOST=tick or INPUT_SVC=tick; design.md section 26).
 * Never sends WRITE_KEY or RW_KEY, never quiesces, sleeps or shuts down the SMC; the boot continues in every case. A PSC
 * store exists only in a CPUPERF_PSC_WRITE=1 CPUPERF_PSC_GATE=<gate name> image (cpuperf_psc_hw.c); every other image
 * binds the dry-run store, and its launch is refused (`no-write-build`). */
#ifndef CPUPERF_BOOT_H
#define CPUPERF_BOOT_H

#include "types.h"

/* The deferred console notes drain (cpuperf_boot.c): policy events, guard transitions/steps and fan switches/targets.
 * Called by the svc hook, the probe tick and - after a RAN step, outside the step lock - by every vCPU through
 * cpuperf_tick_after (cpuperf_tick.c). The tick path admits the console first: cpuperf_notes_admit is a TRY-LOCK
 * (false: refuse, every record is kept for the next RAN step; no wait, no sleep), cpuperf_notes_release follows a
 * drain. Host tests stub all three. */
bool cpuperf_notes_admit(void);
void cpuperf_notes_release(void);
void cpuperf_notes_drain(void);

#define CPUPERF_ARM_ROUNDS 3u                /* D§5.2: three arming rounds (guard_cfg arm_samples) */
#define CPUPERF_ARM_GAP_MS 200u              /* D§5.2: 200 ms apart (a design value, not an Apple one) */

/* svc_present: the runtime host is present (cpuperf_host_running). In a tick-host image that is an EL1 launch (every vCPU
 * ticks; design.md 26.6). In the svc host, a service core is RUNNING: an EL1 launch whose input_handover returned >= 0 (cpuperf_svc_running). A picked
 * core (g_guest_svc_cpu >= 0) is not enough: input_handover can still fail, and a legacy EL2 launch never starts one. The
 * launch is refused without a running service core (D§5.4.4; D§5.4.4 and U-B12 say g_guest_svc_cpu, superseded, T13 fix 1).
 * So cpuperf_boot is called after input_handover, and the service core may already be polling the hook: the hook ignores
 * the service state until cpuperf_boot has set its ready flag (release). */
void cpuperf_boot(bool svc_present);

/* SMC_PROBE_UI images (thermal probe): the probe stage's own call site. The UI loop of the boot core calls cpuperf_probe_ui_tick
 * with the uptime in ms; it runs the SMC session and key walk of cpuperf_boot once, then a second walk of the keys it reads.
 * The pure timing rule is cpuperf_probe_ui_due (host-tested). Defined only with SMC_PROBE_UI=1 (needs SMC_INIT_PROBE=1). */
#define CPUPERF_PROBE_UI_DELAY_MS 40000u  /* the first walk: after the trackpad AFE session is done and the debug core's hwprobe passes ran */
#define CPUPERF_PROBE_UI_REPEAT_MS 8000u  /* the second walk starts this long after the first one ended */
void cpuperf_probe_ui_tick(u32 now_ms);
/* The probe stage does NOTHING of that until this is called (SMC_PROBE_UI_AUTO=1 builds: at once): the mailbox command `cpuperf start`, main core. */
int cpuperf_probe_start(char *out, u32 max);
/* CPUPERF_SMC_POKE=1 (diagnostic, read-only): `cpuperf smc read <key>`, main core; text: the key. */
int cpuperf_mon_smc(const char *text, char *out, u32 max);
/* CPUPERF_FANS=1: `cpuperf fans auto|curve|max|hybrid` (fanctl.h enum fan_mode; manual test modes, the default is auto), main core. */
int cpuperf_mon_fans(u32 mode, char *out, u32 max);

/* first walk (after_first false): due once now_ms >= delay_ms; repeat walk (after_first true): due once t_first + delay_ms <= now_ms
 * (unsigned wrap: a clock that ran backwards is not due). */
static inline bool cpuperf_probe_ui_due(bool after_first, u32 now_ms, u32 t_first, u32 delay_ms)
{
    if (!after_first)
        return now_ms >= delay_ms;
    return now_ms >= t_first && now_ms - t_first >= delay_ms;
}

/* The launch precondition 'service core present' as a pure function (host-tested). */
static inline bool cpuperf_svc_running(bool el1_launch, int handover_rc)
{
    return el1_launch && handover_rc >= 0;
}

/* The launch precondition 'runtime host present' (design.md 26.6): the svc host needs a running service core
 * (cpuperf_svc_running); the tick host needs only an EL1 launch, where every vCPU has its EL2 tick. */
static inline bool cpuperf_host_running(bool tick_host, bool el1_launch, int handover_rc)
{
    return tick_host ? el1_launch : cpuperf_svc_running(el1_launch, handover_rc);
}

/* CPUPERF_GUARD images: the address of the status page once the boot core has filled it (written into the debug
 * mailbox for `monitor cpuperf`), 0 before that. Not defined in other images. */
u64 cpuperf_status_addr(void);

/* CPUPERF_RAISE=1 images (src/cpuperf_raise.h), main core, from dbg_mbox_service (the mailbox commands `cpuperf raise <cluster> <idx>` and
 * `cpuperf bias <milli-C>`), on the core that hosts the guard in a probe image (cpuperf_probe_ui_tick). Each fills out with the lines
 * it printed to the console (one per line, NUL-terminated, cut to max) and returns 0, or a negative errno-like value for a refusal. */
int cpuperf_mon_raise(u64 cluster, u64 idx, char *out, u32 max);
int cpuperf_mon_bias(s64 milli_c, char *out, u32 max);
/* `cpuperf apsc off|on <cluster>`: PSC bit 23 of one cluster (cpuperf_raise.h cpuperf_apsc_exec). */
int cpuperf_mon_unlatch(char *out, u32 max); /* `cpuperf unlatch` (cpuperf_raise.h cpuperf_unlatch_exec) */
int cpuperf_mon_apsc(u64 cluster, bool disable, char *out, u32 max);

/* cpuscan.c, CPUPERF_GUARD images only: the dependent-add loop of `monitor cpuscan` on the calling core (one iteration
 * per core cycle, PROVEN by the G0 measurement, design D§2 F4, D§5.4.3); *iters = its iterations, returns CNTPCT ticks. */
u64 cpuscan_loop_ticks(u64 *iters);

/* The status page this core publishes (read by the tick status line, el2_tick_status.c). */
const struct cpuperf_status *cpuperf_boot_page(void);

#endif
