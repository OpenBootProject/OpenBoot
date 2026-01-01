/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* EL2 fan controller (CPUPERF_FANS=1 images only): the stand-in for the SMC fan control that macOS does and Windows cannot, because
 * Windows has no SMC driver. Shim reason: Windows has no SMC model; exit path: a native Windows SMC/fan driver (ACPI thermal zone
 * plus a fan device backed by EL2), after which this controller is switched to AUTO and removed.
 *
 * Runs in the thermal guard's host (cpuperf_svc_poll), on its t_eff (the hottest fresh G-TS site), and talks to the SMC over the guard's
 * engine (smc_engine.h) and the session window. Everything but the shmem store is pure: types.h, smc_engine.h and smc_value.h, no clock
 * of its own (now_ms is an argument), no MMIO, no printf, no float. The window store is a callback (fanctl_hw.c on hardware).
 *
 * Key semantics (SMC keys of the T6050 walk, ./scratch/hwruns-archive/cpu-native-load/console-m1.log "smc: key F"):
 *   F<n>Ac flt actual RPM, F<n>Mn flt min (1350), F<n>Mx flt max (5349 / 5777), F<n>Tg flt target (flags 0xd4, writable),
 *   F<n>md ui8 mode (flags 0xd0, writable): 0 auto, 1 manual. Writing Tg only counts with md=1 (Asahi drivers/hwmon/macsmc-hwmon.c
 *   macsmc_hwmon_write_fan: md=1 first, then Tg; md=0 hands the fan back; "the SMC does no sanity checks on requested fan speeds", so
 *   every target is clamped into [Mn, Mx] here). 'flt ' is little-endian IEEE binary32 (m1n1 fw/smc.py TYPE_MAP "<f"; Asahi
 *   macsmc_hwmon_read_f32_scaled / write_f32). A write is: data bytes into the session window, then WRITE_KEY with the key and the data
 *   length in bits 23:16 and nothing else (m1n1 SMCEndpoint.write; Asahi apple_smc_rw_locked: "size = wsize, wsize = 0"); the reply is
 *   a plain RESULT. The Asahi DT names the mode key "F0Md", our own walk shows "F0md": the walk wins, a wrong name is a failed write.
 *
 * Volatile only: md and Tg are SMC RAM state, the SMC resets them (back to auto) at its own reboot; nothing here writes a key that is
 * saved across a reboot (the only keys written are F0md/F1md and F0Tg/F1Tg). The park paths ask for AUTO (fanctl_release).
 *
 * Policy (maintainer decision 2026-11-15, "fans first and fast, like macOS", replaces the 2026-11-14 safety-only emergency): the default
 * mode AUTO leaves the fans to the SMC for good (md=0, F0md/F1md are never written, no target is written): under macOS the SMC itself
 * runs the fans (zETM is never fed, F0md stays 0; minimum 1350 after about 2 min of CPU load, up to 3455 only at TCMb 110 with GPU+CPU
 * load), and under our EL2 + Windows the SMC in auto is late and weak (the 2026-11-15 stress run: 2500-3100 RPM of max 5349 at 105-110 C).
 * The one exception is the EARLY override (struct fan_early): it engages at once when t_eff (the guard's hottest site) reaches
 * FAN_EARLY_MC (88 C, "around 85-90", owner brief), no waiting: with the die this hot the SMC had its chance. Engaged: md=1 and the
 * F0 target follows t_eff on a linear curve (FAN_F0_MIN at FAN_EARLY_MC, FAN_F0_MAX by FAN_EARLY_FULL_MC = 100 C; F1 = round(1.08 F0),
 * each fan clamped to its own [Mn, Mx]), slewed from the actual F0Ac at FAN_EARLY_UP_M (800 RPM/s up, 400 down: Mx in a few seconds,
 * never a jump). It hands back to auto (md=0) when t_eff stays below FAN_EARLY_GIVE_MC (80 C) for FAN_EARLY_GIVE_MS (60 s). Both
 * transitions print a console line. The park hook (fanctl_release) switches the override off for good.
 * Downward hysteresis (owner follow-up 2026-11-15, the audible repeated fan up/down under sustained load that
 * remained after THERMAL-SMOOTH-1): after the override has raised the target, a decrease is admitted only when
 * t_eff is at least FAN_EARLY_DROP_MC (5 C) below the temperature that produced the CURRENT target (the anchor)
 * and FAN_EARLY_HOLD_MS (30 s) have passed since the last raise; the descent then moves at FAN_EARLY_DROP_M
 * (50 RPM/s), the anchor walking down with the target so a legitimate sustained cooldown keeps stepping instead
 * of stalling, and a temperature recovery re-raises at once at FAN_EARLY_UP_M (800 RPM/s). Bad samples freeze
 * the target and advance no timer. The per-fan mapping (F1 = 1.08 x F0, clamped to [Mn, Mx]) is unchanged.
 * The safety jump is Mx without slew on valid grounds only: t_eff >= FAN_SAFE_MC (105 C) or the guard EMERG. Stale or
 * missing temperature is NOT a safety event (owner review 2026-11-15): it cannot take the fans over, force Mx, or
 * release an override; a blind round holds the state and restarts any running give-back timer, so 60 s of valid <80 C
 * samples are required for the hand-back. The same holds for the hybrid test mode's timers.
 * The manual test modes (`cpuperf fans hybrid|curve|max|auto`, never the default): HYBRID leaves the fans in SMC auto until t_eff is
 * above FAN_TAKE_MC (90 C) for FAN_TAKE_MS (30 s), or at FAN_TAKE_NOW_MC (100 C) at once; then md=1 and the curve (F0: <=90 C 1350,
 * 95 C 2200, 100 C 3455, 105 C 5349; F1 = round(1.08 F0); both clamped to [Mn, Mx]) with a slew of +60 / -30 RPM/s, back to auto below
 * FAN_GIVE_MC (80 C) for FAN_GIVE_MS (60 s); the safety jump is Mx at once. CURVE is manual from the first temperature on, MAX is Mx,
 * AUTO is the default above. A write is: md first, then the target, once per cycle (>= 1 s) and only when it changed. Per cycle and
 * fan: md write (on a change), Ac, Tg and md are read (the status line shows the real md). Nothing is written before the first write
 * Mn, Mx and Ac are read. Failures: FAN_MAX_FAILS operations in a row without an answer put the controller in FAIL (no more traffic
 * until a mode command). */
#ifndef FANCTL_H
#define FANCTL_H

#include "types.h"
#include "smc_engine.h"

#define FAN_N 2
#define FAN_PERIOD_MS 1000u
#define FAN_TAKE_MC 90000     /* hybrid: above this for FAN_TAKE_MS the controller takes the fans over */
#define FAN_TAKE_MS 30000u
#define FAN_TAKE_NOW_MC 100000 /* hybrid: at or above this it takes over at once */
#define FAN_GIVE_MC 80000     /* hybrid: below this for FAN_GIVE_MS the fans go back to the SMC */
#define FAN_GIVE_MS 60000u
#define FAN_EARLY_MC 88000    /* the early override (default AUTO): t_eff at/above this engages it at once (owner: "around 85-90 C") */
#define FAN_EARLY_FULL_MC 100000 /* the curve reaches Mx at this t_eff */
#define FAN_EARLY_GIVE_MC 80000  /* the early override: below this ... */
#define FAN_EARLY_GIVE_MS 60000u /* ... for this long: back to the SMC */
#define FAN_SAFE_MC 105000    /* a valid t_eff at or above this (or the guard EMERG): the safety jump, Mx without slew */
#define FAN_F0_MIN_M 1350000  /* the F0 domain, milli-RPM (F0Mn / F0Mx of the T6050 walk); each fan is clamped to its own Mn/Mx */
#define FAN_F0_MAX_M 5349000
#define FAN_F1_PERMILLE 1080  /* F1 = F0 x 1.08 */
#define FAN_SLEW_UP_M 60      /* the manual test modes' slew, milli-RPM per ms (60 RPM/s up, 30 down) */
#define FAN_SLEW_DOWN_M 30
#define FAN_EARLY_UP_M 800    /* the early override's slew, milli-RPM per ms: 800 RPM/s up, Mx in ~5 s from Mn */
#define FAN_EARLY_DOWN_M 400  /* the generic early slew limiter's downward rate (the override's real descent is FAN_EARLY_DROP_M, gated) */
#define FAN_EARLY_DROP_MC 5000   /* the early override's downward hysteresis: a decrease is admitted only when t_eff is at least this far (milli-C) below the anchor */
#define FAN_EARLY_HOLD_MS 30000u /* ... and at least this long has passed since the target was last raised */
#define FAN_EARLY_DROP_M 50      /* ... then the target moves down at most this many milli-RPM per ms (50 RPM/s) */
#define FAN_SLEW_DT_MAX_MS 2000u
#define FAN_RPM_LIMIT_M 20000000
#define FAN_MAX_FAILS 5u
#define FAN_UNKNOWN INT32_MIN
#define FAN_OP_WRITE 0x11u /* the SMC WRITE_KEY opcode; this file and fanctl.c are the only place it is spelled */

enum fan_mode { FAN_MODE_AUTO = 0, FAN_MODE_CURVE = 1, FAN_MODE_MAX = 2, FAN_MODE_HYBRID = 3 }; /* AUTO (SMC owns the fans, the early override only) is the default; the others are manual test modes */
enum fan_sw_why { FAN_SW_TAKE = 1, FAN_SW_TAKE_NOW, FAN_SW_SAFETY, FAN_SW_CMD, FAN_SW_GIVE, FAN_SW_EARLY_HOT, FAN_SW_EARLY_GIVE }; /* why the controller switched auto<->manual */
enum fan_why { FAN_WHY_NONE = 0, FAN_WHY_NO_ENGINE, FAN_WHY_DEAD, FAN_WHY_NO_WINDOW, FAN_WHY_BUSY, FAN_WHY_FAILED }; /* why the controller sends nothing right now */
enum fan_state { FAN_ST_OFF = 0, FAN_ST_IDLE = 1, FAN_ST_INIT = 2, FAN_ST_RUN = 3, FAN_ST_FAIL = 4 };

/* ---- pure ---- */
/* milli-RPM -> 'flt ' bits, rounded to whole RPM (exact for every value the fans use); negative or zero -> 0.0, above 2^24 RPM saturates */
u32 fan_flt_enc(s32 milli);
/* 'flt ' bits -> milli-RPM (smc_flt_bits_to_milli, truncating); false for NaN/Inf/negative */
bool fan_flt_dec(u32 bits, s32 *milli);
/* The F0 curve over t_eff (milli-C): <=90 C 1350, 95 C 2200, 100 C 3455, 105 C and above 5349 RPM, linear between; INT32_MAX (no temperature) is the top. */
s32 fan_curve_m(s32 t_mc);
/* The early override's F0 target over t_eff (milli-C): FAN_F0_MIN at FAN_EARLY_MC, FAN_F0_MAX at FAN_EARLY_FULL_MC, linear between;
 * below the start MIN, above (and INT32_MAX, no temperature) MAX. Never decreasing. */
s32 fan_early_m(s32 t_mc);
/* One fan's target from the F0 value: fan 0 as is, fan 1 x 1.08 (rounded); clamped into [mn_m, mx_m] (a swapped pair cannot leave the range). */
s32 fan_unit_m(s32 f0_m, u32 fan, s32 mn_m, s32 mx_m);
/* The manual modes' slew limiter: cur moved toward want by at most 60 RPM/s up, 30 RPM/s down over dt_ms (dt capped at 2 s; 0 moves nothing). */
s32 fan_slew_m(s32 cur_m, s32 want_m, u32 dt_ms);
/* The early override's slew limiter: the same with FAN_EARLY_UP_M / FAN_EARLY_DOWN_M (800/400 RPM/s: Mx in a few seconds, never a jump). */
s32 fan_eslew_m(s32 cur_m, s32 want_m, u32 dt_ms);
/* The rate limiter: may a new target be written? have_last false: yes. Else at least FAN_PERIOD_MS since last_ms (a clock that went back
 * counts as elapsed) and want differs from last. */
bool fan_rate_ok(bool have_last, u64 last_ms, s32 last_m, u64 now_ms, s32 want_m);

/* The hybrid state machine's memory. */
struct fan_hyb {
    bool manual;         /* the controller holds the fans */
    bool hot, cool;      /* a take-over / hand-back timer is running */
    u64 hot_ms, cool_ms; /* when it started */
    u32 why;             /* enum fan_sw_why of the last switch */
};
/* One step: t_mc the guard's t_eff (INT32_MAX none), safety: the safety jump is on (guard EMERG or a valid t >= 105 C). Returns
 * the fans' wanted state (true: manual). A blind round holds the state and restarts any running timer. */
bool fan_hyb_step(struct fan_hyb *h, u64 now_ms, s32 t_mc, bool safety);

/* The early override's memory (default mode AUTO). */
struct fan_early {
    bool on;             /* engaged: md=1 */
    bool cool;           /* the hand-back timer is running */
    u64 cool_ms;         /* when it started */
    u32 why;             /* enum fan_sw_why of the last switch */
    /* the downward hysteresis (owner follow-up 2026-11-15, the audible fan up/down under sustained load):
     * anchor_mc is the t_eff that produced the current target (FAN_EARLY_FULL_MC after the safety jump),
     * hold_ms the last time the target was raised. A decrease is admitted only when t_eff is at least
     * FAN_EARLY_DROP_MC below the anchor and FAN_EARLY_HOLD_MS have passed since the raise; the anchor
     * then follows the target down its curve-inverse, so a sustained cooldown keeps stepping at
     * FAN_EARLY_DROP_M instead of stalling, and a recovery re-raises at once at FAN_EARLY_UP_M. */
    bool anchor_have;    /* anchor_mc/hold_ms are valid (false: re-learn from the next valid sample) */
    s32 anchor_mc;       /* the t_eff that produced the current target, milli-C */
    u64 hold_ms;         /* when the target was last raised */
};
/* One step: t_mc the guard's t_eff (INT32_MAX none). Engages at once at/above FAN_EARLY_MC; hands back after FAN_EARLY_GIVE_MS of
 * valid samples below FAN_EARLY_GIVE_MC; a blind round holds the state and restarts the give-back timer (the 60 s are
 * continuous valid samples). Returns true while engaged. */
bool fan_early_step(struct fan_early *e, u64 now_ms, s32 t_mc);

/* The early override's downward hysteresis, one target step (default mode AUTO). cur_m: the current slewed F0 target
 * (milli-RPM), dt_ms the elapsed time (capped at 2 s). Upward movement is unchanged (FAN_EARLY_UP_M) and re-anchors
 * at the current t_eff. Downward movement is admitted only when t_mc is at least FAN_EARLY_DROP_MC below the anchor
 * and FAN_EARLY_HOLD_MS have passed since the last raise; it then moves toward the curve at FAN_EARLY_DROP_M
 * (50 RPM/s) and walks the anchor down with it, so a sustained cooldown keeps stepping instead of one step per hold.
 * t_mc INT32_MAX (blind): cur_m is returned unchanged, no timer advances, no synthesized decrease. */
s32 fan_ehys_m(struct fan_early *e, s32 cur_m, u64 now_ms, s32 t_mc, u32 dt_ms);

struct fan_unit {
    bool present;      /* Mn and Mx read and plausible */
    bool manual;       /* md=1 acknowledged */
    bool wr_have;      /* a target was written since md last changed */
    s32 mn_m, mx_m;
    s32 ac_m, tg_m;    /* last F<n>Ac, F<n>Tg read (FAN_UNKNOWN) */
    s32 md_rd;         /* last F<n>md read, raw (FAN_UNKNOWN) */
    s32 want_m, wr_m;  /* the last wanted target, the last written target */
    u64 wr_ms;
};

struct fanctl {
    u32 state;         /* enum fan_state */
    u32 mode;          /* enum fan_mode in force */
    u32 req_mode;      /* the monitor's request, only through __atomic */
    u32 rel_req;       /* the park hook's AUTO request, only through __atomic */
    u32 req_seq, seen_seq; /* counts monitor requests (req_seq, __atomic) and the ones the host has seen */
    u64 win;           /* the SMC session window (0: no session) */
    void (*put)(u64 win, const u8 *b, u32 n); /* stores n bytes into the window */
    struct fan_unit u[FAN_N];
    s32 t_mc;          /* the temperature of the last decision, INT32_MAX none */
    bool max_now;      /* the last decision was forced to Mx (the safety jump or MAX mode) */
    bool want_man;     /* the last decision: the fans are to be in manual */
    bool t_seen;       /* a temperature has been seen: before that the SMC is left in auto */
    struct fan_hyb hyb;
    struct fan_early early;
    bool slew_have;    /* slew_m is valid since the fans went manual */
    s32 slew_m;        /* the slewed F0 value, milli-RPM */
    u64 slew_ms;
    u32 sw_n, sw_said; /* auto<->manual switches (sw_n atomic) and the ones the console notes printed */
    struct { u32 why; s32 t_mc; u32 manual; } sw[8]; /* the last 8 switches, index sw_n % 8 */
    /* Every accepted fan TARGET change (owner review 2026-11-15): one record per completed F<n>Tg write, bounded by
     * the SMC's >= 1 s write rate; the last 16, index tg_n % 16; drained by the console notes. */
    u32 tg_n;
    struct { u32 fan; s32 m; } tg[16];
    u64 cycle_ms;      /* start of the open or last cycle */
    bool cycle_open;
    u32 step;          /* sequencer position */
    s8 inflight;
    u8 op, op_fan;     /* the operation in flight */
    s32 op_want_m;     /* its value, for a write */
    u32 fails;
    u32 why;           /* enum fan_why of the last poll */
    u32 polls;         /* fanctl_poll calls: 0 means the host never reaches the controller */
    u32 ev_mask, ev_said; /* bit i: fan i wrote its first target (read by the console notes, which set ev_said) */
    s32 ev_tg[FAN_N];  /* that first target, milli-RPM */
    u32 err_op, err_fan; s32 err_rc; /* the first failed operation (enum in fanctl.c, fan, engine result) */
    u32 writes, reads, errs, rb_bad; /* rb_bad: Tg read back differs from the last write by more than 1 RPM */
};

/* The deferred console notes (owner review 2026-11-15): every auto<->manual switch, every accepted target change and
 * the first-target events. say(ctx, line) prints one line (printf on hardware); *sw_said and *tg_said are the caller's
 * cursors (the first-target cursor stays in the struct, ev_said). Prints at most 8 lines per call; returns the count. */
typedef void (*fan_note_say)(void *ctx, const char *line);
u32 fanctl_notes(struct fanctl *f, u32 *sw_said, u32 *tg_said, fan_note_say say, void *ctx);

/* The window store (fanctl_hw.c, device memory); the pure tests pass their own. */
void fanctl_hw_put(u64 win, const u8 *b, u32 n);
void fanctl_init(struct fanctl *f, void (*put)(u64 win, const u8 *b, u32 n));
/* The SMC session window; 0 withdraws it (no traffic). */
void fanctl_set_window(struct fanctl *f, u64 win);
/* Monitor/any core: selects the mode (any state; also clears FAIL and restarts the limit reads). */
void fanctl_set_mode(struct fanctl *f, u32 mode);
/* Park paths (any core, non-blocking): AUTO for good; the host writes md=0 on its next poll. */
void fanctl_release(struct fanctl *f);
/* Does the controller hold a fan in manual (mode not AUTO, or a fan acknowledged md=1)? The SMC poke's feed does not run then. */
bool fanctl_manual(const struct fanctl *f);
/* One host poll, at most one engine action (a poll of the op in flight, or one submit). `idle`: the host has no key of its own in flight.
 * t_mc: the guard's t_eff (INT32_MAX: none), emerg: the guard is EMERG. e NULL or dead: nothing is sent. */
void fanctl_poll(struct fanctl *f, struct smc_engine *e, u64 now_ms, s32 t_mc, bool emerg, bool idle);

#endif
