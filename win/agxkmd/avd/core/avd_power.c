// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avdkmd core: power (AVD.md T1.2, T3.2 step 1, T4 S1-S3 and S6). Only the two PMGR words are touched here. */
#include "avd_core.h"

#define PWR_POLLS 1000u /* x 10 us = 10 ms, the T3.2 bound */

u32 avd_power_read(struct avd_dev *d, struct avd_result *res)
{
    u32 fab, ps;
    avd_begin(d, res);
    fab = avd_rd(d, PMGR_FAB1_SOC);
    ps = avd_rd(d, PMGR_AVD_SYS);
    (void)fab;
    if (PS_ACTUAL(ps) == 0xf) {
        d->avd_ok = 1;
        if (d->state < AVD_S_POWERED)
            d->state = AVD_S_POWERED;
        avd_msg(d, "AVD_SYS actual == 0xf: powered");
    } else {
        d->avd_ok = 0;
        d->m3_touched = 0; /* power is gone, so is the M3 run */
        d->state = AVD_S_SEEN_OFF;
        avd_msg(d, "AVD_SYS actual != 0xf: off, no AVD register may be touched");
    }
    return avd_finish(d, AVD_ST_OK);
}

u32 avd_power_on(struct avd_dev *d, struct avd_result *res)
{
    u32 fab, ps, last;
    avd_begin(d, res);
    if (d->state == AVD_S_NEW)
        return avd_refuse(d, AVD_ST_ORDER, "refused: POWER_READ must run first");
    fab = avd_rd(d, PMGR_FAB1_SOC);
    ps = avd_rd(d, PMGR_AVD_SYS);
    if (PS_ACTUAL(ps) == 0xf) {
        d->avd_ok = 1;
        if (d->state < AVD_S_POWERED)
            d->state = AVD_S_POWERED;
        avd_msg(d, "already on, no writes");
        return avd_finish(d, AVD_ST_OK);
    }
    d->avd_ok = 0;
    if (PS_ACTUAL(fab) != 0xf) {
        if (!d->have_fab0) {
            d->fab0 = fab;
            d->have_fab0 = 1;
        }
        avd_wr(d, PMGR_FAB1_SOC, (fab & ~PS_ON_CLEAR) | 0xf);
        if (!avd_poll(d, PMGR_FAB1_SOC, 0xf0, 0xf0, PWR_POLLS, 10, &last))
            return avd_fail(d, AVD_ST_POWER, 1, "FAB1_SOC actual never reached 0xf; power words restored");
    }
    if (!d->have_ps0) {
        d->ps0 = ps;
        d->have_ps0 = 1;
    }
    avd_wr(d, PMGR_AVD_SYS, (ps & ~PS_ON_CLEAR) | 0xf);
    if (!avd_poll(d, PMGR_AVD_SYS, 0xf0, 0xf0, PWR_POLLS, 10, &last))
        return avd_fail(d, AVD_ST_POWER, 1, "AVD_SYS actual never reached 0xf; power words restored");
    d->avd_ok = 1;
    if (d->state < AVD_S_POWERED)
        d->state = AVD_S_POWERED;
    avd_msg(d, "AVD_SYS on; original words recorded for restore");
    return avd_finish(d, AVD_ST_OK);
}

/* S6: AVD_SYS first, then its parent; a failed poll is harmless (the block stays on) and keeps the record for another try */
int avd_power_restore_words(struct avd_dev *d)
{
    int ok = 1;
    u32 last;
    if ((d->have_ps0 || d->have_fab0) && d->ops.pre_power_off)
        d->ops.pre_power_off(d->ops.ctx);
    if (d->have_ps0) {
        avd_wr(d, PMGR_AVD_SYS, d->ps0);
        if (avd_poll(d, PMGR_AVD_SYS, 0xf0, d->ps0 & 0xf0, PWR_POLLS, 10, &last))
            d->have_ps0 = 0;
        else
            ok = 0;
    }
    if (d->have_fab0) {
        avd_wr(d, PMGR_FAB1_SOC, d->fab0);
        if (avd_poll(d, PMGR_FAB1_SOC, 0xf0, d->fab0 & 0xf0, PWR_POLLS, 10, &last))
            d->have_fab0 = 0;
        else
            ok = 0;
    }
    d->avd_ok = 0;
    return ok;
}

u32 avd_power_restore(struct avd_dev *d, struct avd_result *res)
{
    int had, ok = 1;
    avd_begin(d, res);
    avd_halt_m3(d);
    had = d->have_fab0 || d->have_ps0;
    if (!had) {
        res->flags |= AVD_FL_NO_RESTORE;
        if (d->state > AVD_S_POWERED)
            d->state = AVD_S_POWERED; /* M3 halted: the sequence has to start again from IDENTITY */
        avd_msg(d, "nothing recorded to restore (power was already on, or never switched by us)");
        return avd_finish(d, AVD_ST_OK);
    }
    ok = avd_power_restore_words(d);
    res->flags |= AVD_FL_RESTORED;
    d->state = AVD_S_NEW;
    if (!ok) {
        avd_msg(d, "restore poll did not reach the original level (harmless; block stays on, record kept)");
        return avd_finish(d, AVD_ST_POWER);
    }
    avd_msg(d, "power words restored");
    return avd_finish(d, AVD_ST_OK);
}
