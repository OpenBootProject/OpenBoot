/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The on-demand debug hold (hold_ondemand.h): the glue between hpm_arm.c's VDM watch, the pure rules (hold_ondemand_core.c) and the debug core's late start. */

#include "hold_ondemand.h"
#include "dbg/dbg_core.h"
#include "dbg/dbg_mbox.h"
#include "dbg/dbg_prepare.h"
#include "dbg_hold.h"
#include "hpm_arm.h"
#include "native_kis.h"
#include "pmu_errcount.h"
#include "sideload_main.h"
#include "smp.h"
#include "ui.h"
#include "utils.h"
#include "vsprintf.h"

static struct od g_od;

void hold_ondemand_init(int dbg_rc)
{
    struct od_boot b = {
        .verdict = hold_verdict,
        .core_reclaimable = dbg_rc == DBG_PREPARE_DARK && smp_dbg_core_startable(),
        .hpm_open = hpm_arm_is_open(),
    };

    od_init(&g_od, &b);
    if (g_od.st == OD_WAIT)
        printf("hold: on-demand watch live: a debugusb record in hpm0 0x4d (read only, every %u ms) starts the debug core and makes this dark boot a debug hold\n", HPM_POLL_MS);
    else if (b.verdict == HOLD_DARK)
        printf("hold: on-demand watch off (%s)\n", od_why_name(g_od.why));
}

void hold_ondemand_vdm_seen(enum hpm_vdm_ev ev, const char *tag, bool plug)
{
    if (od_record(&g_od, ev, tag, plug))
        printf("hold: debugusb record in a dark boot (%s), the debug core starts from the main loop\n", ev == HPM_VDM_BASELINE ? "found at the first look" : "new");
}

static void screen_up(void)
{
    if (!ui_ok)
        return;
    snprintf(ui_st.tile_sub[UIS_USB], sizeof ui_st.tile_sub[UIS_USB], "debug core up (on demand)");
    ui_status_force_refresh();
    ui_dirty_all();
}

void hold_ondemand_service(void)
{
    struct od_env env;
    int rc;

    if (g_od.st != OD_REQUESTED) /* the common case, every pass of the main loop */
        return;
    env.core_reclaimable = smp_dbg_core_startable();
    if (od_service(&g_od, &env) != OD_ACT_START) {
        if (g_od.st == OD_FAILED) { /* a launch started the core meanwhile: said once, the state is final */
            printf("hold: on-demand start refused: %s\n", od_why_name(g_od.why));
            ui_log(UIL_WARN, "hold", "debugusb in a dark boot: the debug core cannot be started any more");
        }
        return;
    }
    ui_log(UIL_INFO, "hold", "debugusb in a dark boot: starting the debug core");
    rc = dbg_prepare_late();
    od_started(&g_od, rc == 0);
    if (rc) {
        printf("hold: on-demand start FAILED: %s (%s)\n", dbg_prepare_why, hold_verdict == HOLD_DEBUG ? "verdict=debug, autoboot off" : "the boot stays dark");
        ui_log(UIL_ERROR, "hold", "on-demand debug core start FAILED");
        dbg_prepare_show_failure(rc);
        return;
    }
    printf("hold: verdict=debug (on demand, debugusb record): KIS up, autoboot off\n");
    sideload_window_verify(); /* the debug core proves the block it writes, as at boot */
    if (g_od.nev >= 0) { /* the debug core was not up when hpm_arm.c's watch posted the record: it is told now */
        native_kis_post((enum native_ev)g_od.nev);
        printf("native: debugusb record (%s), tadfu wanted\n", g_od.nev == NEV_RECORD ? "changed" : "at boot");
    }
    pmu_errcount_stable(PMU_EC_HOLD_UP); /* a debug hold that is up, as at boot: iBoot's error counter */
    screen_up();
    ui_log(UIL_INFO, "hold", "debug core up (on demand), autoboot off");
}

int hold_ondemand_show(char *buf, size_t max)
{
    const char *why = od_why_name(g_od.why);

    if (!max)
        return 0;
    return snprintf(buf, max, "hold: on-demand debugusb watch=%s%s%s%s records=%u later=%u starts=%u\n", od_state_name(g_od.st), why[0] ? " (" : "", why, why[0] ? ")" : "", g_od.seen,
                    g_od.later, g_od.starts);
}
