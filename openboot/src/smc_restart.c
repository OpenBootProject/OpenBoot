/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The platform restart's glue (smc_restart.h): the PMU byte, the SMC engine of the cpuperf session, the console and the watchdog under the pure sequence of
 * smc_restart_core.c. SMC_RESTART=1 images only. */

#include "dbg/dbg_config.h"
#ifdef SMC_RESTART
#include "smc_restart.h"
#include "iodev.h"
#include "pmu_errcount.h"
#include "smc_restart_core.h"
#include "types.h"
#include <stdio.h>

/* cpuperf_boot.c: the image's one SMC engine and its session window (NULL until a session opened), and the tick host's step lock around it. */
struct smc_engine *cpuperf_smc_engine(u64 *win);
bool cpuperf_smc_borrow(bool take, u32 wait_us);

struct rctx {
    bool hosted; /* the caller is the guard's host: it has the engine, nothing to take */
    struct smc_engine *e;
    struct smc_restart_win w;
    bool locked;
};

static int op_pmu_clear(void *c, int *before, int *after)
{
    (void)c;
    return pmu_errcount_clear_boot_stage(before, after);
}

static void win_put(void *c, u64 win, u32 v)
{
    (void)c;
    write32(win, v);
    sysop("dsb sy");
}

static bool op_take(void *c)
{
    struct rctx *x = c;
    u64 win = 0;

    x->e = cpuperf_smc_engine(&win);
    if (!x->e || x->e->dead || !win)
        return false;
    if (!x->hosted) {
        if (!cpuperf_smc_borrow(true, SMC_RESTART_TAKE_US))
            return false;
        x->locked = true;
    }
    x->w = (struct smc_restart_win){.put = win_put, .ctx = NULL, .win = win};
    (void)smc_eng_set_timeout(x->e, SMC_RESTART_REPLY_US); /* refused while a key of the guard's round is in flight: the default timeout then stays */
    return true;
}

static int op_write(void *c, u32 key, u32 val)
{
    struct rctx *x = c;

    return smc_restart_write(x->e, &x->w, key, val);
}

static void op_give(void *c)
{
    struct rctx *x = c;

    if (x->locked)
        (void)cpuperf_smc_borrow(false, 0);
    x->locked = false;
}

static u64 op_now(void *c)
{
    (void)c;
    return ticks_to_usecs(get_ticks());
}

static void op_pause(void *c)
{
    (void)c;
    udelay(1000);
}

static void op_say(void *c, const char *line)
{
    (void)c;
    printf("%s\n", line);
}

static void op_wdt(void *c)
{
    (void)c;
    flush_and_reboot();
}

static void run(bool hosted) __attribute__((noreturn));

static void run(bool hosted)
{
    struct rctx x = {.hosted = hosted};
    const struct smc_restart_ops ops = {.pmu_clear = op_pmu_clear, .smc_take = op_take, .smc_write = op_write, .smc_give = op_give,
                                        .now_us = op_now, .pause = op_pause, .say = op_say, .wdt = op_wdt, .ctx = &x};
    const struct smc_restart_cfg cfg = {.enabled = true};

    printf("restart: platform restart (%s)\n", hosted ? "guard host" : "guest PSCI");
    (void)smc_restart_run(&cfg, &ops);
    flush_and_reboot(); /* smc_restart_run returns only after the watchdog op returned; it does not on hardware */
}

void platform_restart(void)
{
    run(false);
}

void platform_restart_hosted(void)
{
    run(true);
}
#else
typedef int smc_restart_not_built; /* a default image restarts through the watchdog only */
#endif
