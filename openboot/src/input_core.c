/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "dbg/dbg_main.h"
#include "input_core.h"
#include "input_ring.h"
#include "input_svc_tick.h"
#ifdef INPUT_SVC_TICK
#include "el2_input_svc.h"
#endif
#include "smp.h"
#include "uefi_launch.h"
#include "ui.h"
#include "ui_mtp.h"
#include "utils.h"

struct settle_ctx {
    void (*service)(void);
};

static u32 settle_poll(void *c, struct mtp_snapshot *m)
{
    u32 now = ui_clock_ms();

    (void)c;
    ui_mtp_tick(now);
    ui_mtp_snapshot(m);
    return now;
}

static void settle_service(void *c)
{
    const struct settle_ctx *sc = c;

    sc->service();
}

static void settle_pause(void *c)
{
    (void)c;
    udelay(1000);
}

u32 input_settle(u32 limit_ms, void (*service)(void))
{
    struct input_status *s;
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    struct mtp_snapshot m;
    struct settle_ctx sc = {service};
    struct input_settle_ops ops = {&sc, settle_poll, service ? settle_service : NULL, settle_pause};
    u32 t0, settle_ms;

    ui_mtp_tick(ui_clock_ms()); /* on a boot whose UI never ticked this initialises the page: before the state write below */
    s = ui_mtp_input();
    if (mb)
        mb->input_status = (u64)(uintptr_t)s;
    s->state = INPUT_STATE_SETTLING;
    t0 = ui_clock_ms();
    settle_ms = input_settle_loop(&ops, t0, limit_ms);
    ui_mtp_launch_cut();
    s->settle_ms = settle_ms;
    ui_mtp_snapshot(&m);
    printf("input: settled in %u ms: mtp %s, keyboard %s, trackpad load %s\n", settle_ms, input_mtp_name(m.dstate),
           m.kbd_ready ? "ready" : "not ready", input_load_name(m.load));
    return settle_ms;
}

int input_core_cpu(void)
{
    bool alive[MAX_CPUS];

    for (int i = 0; i < MAX_CPUS; i++)
        alive[i] = smp_cpu_valid(i) && smp_is_alive(i);
    return input_svc_pick_cpu(INPUT_SVC_IS_TICK, MAX_CPUS, boot_cpu_idx, smp_dbg_cpu(), alive);
}

int input_handover(bool el1_launch)
{
    struct input_status *s = ui_mtp_input();
    struct mtp_snapshot m;
    int n;

    ui_mtp_snapshot(&m);
    if (!el1_launch) {
        printf("input: mtp not serviced (not an EL1 launch)\n");
        s->state = INPUT_STATE_UNSERVICED;
        return -1;
    }
    if (m.dstate != MTP_D_RUN) {
        printf("input: mtp not serviced (mtp %s)\n", input_mtp_name(m.dstate));
        s->state = INPUT_STATE_UNSERVICED;
        return -1;
    }
#ifdef INPUT_SVC_TICK
    /* INPUT_SVC=tick: no core is withheld from the guest. The launch tail, until the first vCPU ticks, is served by the last guest core (the launch helper,
     * input_loop.c), which becomes that vCPU when the guest starts it; from then on every vCPU's tick services the driver. The not-EL1 and driver-not-in-RUN
     * refusals above are the same as for a started core. The boot core cannot be the helper (one guest cpu): nothing would serve the tail, so it is refused. */
    n = (int)el2_guest_cpus() - 1;
    if (n <= 0 || n == boot_cpu_idx) {
        printf("input: mtp not serviced (no launch helper: %d guest cpu)\n", n + 1);
        s->state = INPUT_STATE_UNSERVICED;
        return -1;
    }
#else
    n = input_core_cpu();
    if (n < 0) {
        printf("input: mtp not serviced (no free cpu)\n");
        s->state = INPUT_STATE_UNSERVICED;
        return -1;
    }
#endif
    if (!smp_cpu_idle(n)) {
        printf("input: mtp not serviced (cpu %d busy)\n", n);
        s->state = INPUT_STATE_UNSERVICED;
        return -1;
    }
    ui_mtp_set_quiet();
#ifdef INPUT_SVC_TICK
    s->cpu = -1; /* no service core: the page says so, the helper is in core.helper_cpu */
    s->state = INPUT_STATE_SERVICED;
    sysop("dmb ish");
    el2_input_svc_start(s); /* before the helper's first el2_work_tick, and before any vCPU ticks */
    if (!smp_call4_bounded(n, input_core_main, (u64)(uintptr_t)s, 0, 0, 0, INPUT_HANDOVER_MS)) {
        printf("input: mtp serviced from the vCPU tick only (launch helper cpu %d did not answer in %u ms)\n", n, INPUT_HANDOVER_MS);
        return -1;
    }
    printf("input: mtp serviced by the launch helper cpu%d until the guest starts it, then from the vCPU tick (period %u us, %u rounds per run), status at 0x%lx (monitor input)\n",
           n, INPUT_SVC_TICK_PERIOD_US, INPUT_SVC_TICK_ROUNDS, (unsigned long)(uintptr_t)s);
    return -1;
#else
    s->cpu = n;
    s->state = INPUT_STATE_STARTING;
    sysop("dmb ish");
    if (!smp_call4_bounded(n, input_core_main, (u64)(uintptr_t)s, 0, 0, 0, INPUT_HANDOVER_MS)) {
        printf("input: mtp not serviced (cpu %d did not answer in %u ms)\n", n, INPUT_HANDOVER_MS);
        return -1;
    }
    printf("input: mtp serviced by cpu %d (poll %u us), status at 0x%lx (monitor input)\n", n, INPUT_POLL_US,
           (unsigned long)(uintptr_t)s);
    return n;
#endif
}
