/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The pure half of the platform restart (smc_restart.c): the sequence macOS and Linux's macsmc-reboot use for a system restart, with the SoC watchdog's
 * forced expiry as the fallback. Pure: smc_engine.h and this header only, no MMIO, no printf, the clock and every effect come from the caller.
 *
 * Why: the EL2 restart used to be one primitive, the SoC watchdog (wdt_reboot_seq). macOS on this chip restarts through the PMU hook into the SMC
 * (AppleSPMIPMU::_handlePEHaltRestart, `info-has_phra`): SMC key `MBSE` := `phra`, the PMU logs `target_off_restart`; the watchdog write is macOS's
 * fallback only. Linux (drivers/power/reset/macsmc-reboot.c) warns the SMC with `MBSE` := `rest`, clears the PMU boot_stage byte ("a clean
 * shutdown/reboot") and restarts with `phra`. After a Windows session the watchdog reset left the port controller deaf in 2 of 4 boots
 * the restart below is that path, so the SMC and the PMU see the end of the session.
 *
 * The sequence (maintainer approval 2026-11-18, exactly these writes and no others):
 *   1. the PMU scratchpad byte boot_stage (info-leg_scrpad + 1) := 0, read back (the same SPMI writer as the error counter, pmu_errcount.h);
 *   2. SMC key MBSE := 'rest' (4 bytes, WRITE_KEY through the session window, as the fan controller writes a key);
 *   3. SMC key MBSE := 'phra';
 *   4. up to SMC_RESTART_ALIVE_US after the phra write was sent the SoC is expected to reset (macOS waits 1 s and then panics "SMCFW failed to
 *      handle restart request");
 *   5. still alive: the SoC watchdog, exactly as before (the caller's wdt op).
 * The watchdog is also the answer to every step that cannot be done: no engine, a refused or unsent phra. A failed PMU write or a missing rest
 * reply does not stop the restart (Linux does not stop on them either). With the switch off (cfg.enabled false) only the watchdog runs.
 */
#ifndef SMC_RESTART_CORE_H
#define SMC_RESTART_CORE_H

#include "smc_engine.h"
#include "types.h"

#define SMC_RESTART_OP_WRITE 0x11u        /* the SMC WRITE_KEY opcode, the one the fan controller spells in fanctl.h; this file is the only other place */
#define SMC_RESTART_KEY_MBSE 0x4d425345u  /* 'MBSE' (smc_fourcc order) */
#define SMC_RESTART_VAL_REST 0x72657374u  /* 'rest' */
#define SMC_RESTART_VAL_PHRA 0x70687261u  /* 'phra' */
#define SMC_RESTART_TAKE_US 100000u       /* the engine is another core's for at most a poll step: the wait for it */
#define SMC_RESTART_REPLY_US 250000u      /* per-request timeout of the two writes (the engine's default is 20 ms) */
#define SMC_RESTART_ALIVE_US 1000000u     /* after the phra write was sent: macOS's wait, then the watchdog */

struct smc_restart_win {
    void (*put)(void *ctx, u64 win, u32 v); /* four data bytes, v little endian, into the session window (device memory) */
    void *ctx;
    u64 win;
};

/* One WRITE_KEY of a four-byte value over the engine. 0: accepted (reply RESULT 0). SMC_ENG_ETIMEDOUT: sent, no reply within the engine's timeout. Any other
 * value: not sent or refused (EIO dead or RESULT != 0, EPERM, EBUSY, EINVAL). Opts the write opcode into the engine; synchronous, spins. */
int smc_restart_write(struct smc_engine *e, const struct smc_restart_win *w, u32 key, u32 val);

enum smc_restart_how {
    SMC_RESTART_OFF,    /* the switch is off: the watchdog only */
    SMC_RESTART_NO_SMC, /* no engine to talk to, or it could not be taken: the PMU byte was written, then the watchdog */
    SMC_RESTART_REFUSED, /* phra was not sent or refused: the watchdog at once */
    SMC_RESTART_ALIVE,  /* phra was sent and the SoC lived on for SMC_RESTART_ALIVE_US: the watchdog */
};

struct smc_restart_ops {
    /* the PMU boot_stage clear: 0 written and verified (or acknowledged), -1 not done; *before and *after the byte as read, -1 unread */
    int (*pmu_clear)(void *ctx, int *before, int *after);
    bool (*smc_take)(void *ctx);                      /* the engine, exclusively, at most SMC_RESTART_TAKE_US; false: not available */
    int (*smc_write)(void *ctx, u32 key, u32 val);    /* smc_restart_write's contract */
    void (*smc_give)(void *ctx);
    u64 (*now_us)(void *ctx);
    void (*pause)(void *ctx);                         /* one slice of the wait for the SoC to go down; does not return when it does */
    void (*say)(void *ctx, const char *line);
    void (*wdt)(void *ctx);                           /* the forced expiry; does not return on hardware */
    void *ctx;
};

struct smc_restart_cfg {
    bool enabled; /* false: the watchdog only (the off switch at run time; the build flag SMC_RESTART=0 leaves the code out) */
};

/* Runs the sequence. Returns only when the watchdog op returned (hardware: never). */
enum smc_restart_how smc_restart_run(const struct smc_restart_cfg *cfg, const struct smc_restart_ops *ops);

#endif
