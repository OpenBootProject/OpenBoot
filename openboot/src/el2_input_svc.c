/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "el2_input_svc.h"
#include "arm_cpu_regs.h"
#include "el2_obhid.h"
#include "el2_usbpt_kick.h"
#include "input_svc_tick.h"
#include "ui_mtp.h"
#include "utils.h"

static struct input_svc_tick g_svc;
static struct input_status *g_status; /* published with a release store by el2_input_svc_start */
static u64 g_period_ticks;

static u64 svc_now(void)
{
    return mrs(CNTPCT_EL0);
}

/* One round of the old loop (S1, S2): the MTP mailbox and DockChannel frames. Progress is any frame the round took, good or not. */
static u32 svc_round(void *ctx)
{
    struct input_status *s = ctx;
    u32 before = s->frames + s->bad_csum + s->ignored + s->desync;

    if (el2_obhid_claim_take(s))
        return 0;
    ui_mtp_service(ui_clock_ms());
    return s->frames + s->bad_csum + s->ignored + s->desync != before;
}

/* S5: the deferred half of the USBPT PHY kick. The line it prints in a `core` image is a counter here (el2_usbpt_stat.kick). */
static void svc_late(void *ctx)
{
    (void)ctx;
    el2_usbpt_kick_poll();
}

static struct input_svc_ops g_ops = {svc_now, svc_round, svc_late, 0}; /* ctx set once, before the release store */

void el2_input_svc_start(struct input_status *s)
{
    g_ops.ctx = s;
    g_period_ticks = (u64)INPUT_SVC_TICK_PERIOD_US * mrs(CNTFRQ_EL0) / 1000000;
    __atomic_store_n(&g_status, s, __ATOMIC_RELEASE);
}

s64 el2_input_svc_claim(struct input_status *s, u64 bound_ticks)
{
    return input_svc_claim_inline(&g_svc, s, svc_now, bound_ticks);
}

void el2_input_svc_tick(void)
{
    struct input_status *s = __atomic_load_n(&g_status, __ATOMIC_ACQUIRE);

    if (s)
        input_svc_tick_run(&g_svc, s, &g_ops, g_period_ticks);
}

struct input_status *el2_input_svc_status(void)
{
    return __atomic_load_n(&g_status, __ATOMIC_ACQUIRE);
}
