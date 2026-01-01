/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The pure half of the platform restart (smc_restart_core.h). */

#include "smc_restart_core.h"
#include <stdio.h>

int smc_restart_write(struct smc_engine *e, const struct smc_restart_win *w, u32 key, u32 val)
{
    u64 reply = 0;

    smc_eng_allow_op(e, (u8)SMC_RESTART_OP_WRITE);
    w->put(w->ctx, w->win, val);
    /* WRITE_KEY: the key in bits 63:32 and the data length (four bytes) in bits 23:16, nothing else (fanctl.c submit; m1n1 SMCEndpoint.write) */
    return smc_eng_run(e, (u64)SMC_RESTART_OP_WRITE | 4ULL << 16 | (u64)key << 32, &reply);
}

/* the firmware's stdio has snprintf and no vsnprintf: one line, formatted where it is said */
#define SAYF(o, ...)                                \
    do {                                            \
        char line_[160];                            \
                                                    \
        snprintf(line_, sizeof line_, __VA_ARGS__); \
        (o)->say((o)->ctx, line_);                  \
    } while (0)

static const char *rc_text(int rc)
{
    return rc == 0 ? "accepted" : rc == SMC_ENG_ETIMEDOUT ? "sent, no reply" : "not done";
}

enum smc_restart_how smc_restart_run(const struct smc_restart_cfg *cfg, const struct smc_restart_ops *o)
{
    int before = -1, after = -1, rc, rest, phra;
    u64 t_phra;

    if (!cfg->enabled) {
        o->say(o->ctx, "restart: SMC restart is off, watchdog only");
        o->wdt(o->ctx);
        return SMC_RESTART_OFF;
    }
    rc = o->pmu_clear(o->ctx, &before, &after);
    if (before < 0 || after < 0)
        SAYF(o, "restart: pmu boot_stage before=%d after=%d (-1: not read) rc=%d", before, after, rc);
    else
        SAYF(o, "restart: pmu boot_stage 0x%02x->0x%02x rc=%d", before, after, rc);
    if (!o->smc_take(o->ctx)) {
        o->say(o->ctx, "restart: smc engine not available, watchdog");
        o->wdt(o->ctx);
        return SMC_RESTART_NO_SMC;
    }
    rest = o->smc_write(o->ctx, SMC_RESTART_KEY_MBSE, SMC_RESTART_VAL_REST);
    SAYF(o, "restart: smc MBSE=rest rc=%d (%s)", rest, rc_text(rest));
    t_phra = o->now_us(o->ctx);
    phra = o->smc_write(o->ctx, SMC_RESTART_KEY_MBSE, SMC_RESTART_VAL_PHRA);
    SAYF(o, "restart: smc MBSE=phra rc=%d (%s)", phra, rc_text(phra));
    if (phra != 0 && phra != SMC_ENG_ETIMEDOUT) { /* not sent, or the SMC said no: nothing to wait for */
        o->smc_give(o->ctx);
        o->say(o->ctx, "restart: phra not taken, watchdog");
        o->wdt(o->ctx);
        return SMC_RESTART_REFUSED;
    }
    /* the SMC has the request: the SoC goes down by itself; the same wait as macOS's, measured from the send */
    while (o->now_us(o->ctx) - t_phra < SMC_RESTART_ALIVE_US)
        o->pause(o->ctx);
    o->smc_give(o->ctx);
    SAYF(o, "restart: SoC still up %u ms after phra, watchdog", SMC_RESTART_ALIVE_US / 1000u);
    o->wdt(o->ctx);
    return SMC_RESTART_ALIVE;
}
