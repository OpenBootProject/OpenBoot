/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "arm_cpu_regs.h"
#include "cpuperf_hooks.h"
#include "input_core.h"
#include "el2_obhid.h"
#include "el2_usbpt_kick.h"
#include "input_ring.h"
#include "ui_mtp.h"
#include "utils.h"
#ifdef INPUT_SVC_TICK
#include "el2_smp.h"
#include "el2_work.h"
#include "input_svc_tick.h"
#include "smp.h"
#endif

/* The status page, for input_vectors.S: a fault on this core is recorded there. */
u64 input_fault_page;

extern const char input_vectors[];

#ifndef INPUT_SVC_TICK
void input_poll_once(struct input_status *s, u64 gap_ticks, u32 wakes)
{
    u64 t0 = mrs(CNTPCT_EL0), t1;

    ui_mtp_service(ui_clock_ms());
    t1 = mrs(CNTPCT_EL0);
    input_cmd_poll(s);
    s->core_hb++;
    s->core_hb_t = mrs(CNTPCT_EL0);
    input_svc_account(&s->ext.core, t1 - t0, gap_ticks, wakes);
    el2_usbpt_kick_poll(); /* USBPT_PHY_KICK: after the accounting, so a kick's print does not count as MTP service time; an empty inline otherwise */
    cpuperf_svc_hook();    /* CPUPERF_GUARD: one SMC/guard/PSC action per poll (cpuperf_hooks.h); an empty inline otherwise */
}
#endif

extern void _deep_wfi_helper(void);

/* Waits period_us in wfi on this core's own CNTHP deadline. A pending timer FIQ wakes wfi although PSTATE masks it. Returns the
 * ticks the wait took and, in *wakes, how many times wfi returned. A wait with cut_on_post (the launch helper's) ends at once when the guest's
 * CPU_ON for this core is in its spin-table slot: that IPI stays pending until the vCPU entry acknowledges it, so every wfi returns at once and the
 * wait would otherwise spin out its period. */
static u64 wait_wfi(u32 period_us, bool cut_on_post, u32 *wakes)
{
    u64 t0 = mrs(CNTPCT_EL0), cval = t0 + (u64)period_us * mrs(CNTFRQ_EL0) / 1000000;
    u32 n = 0;

    msr(SYS_CNTHP_CVAL_EL2, cval);
    msr(SYS_CNTHP_CTL_EL2, CNTx_CTL_ENABLE);
    sysop("isb");
    while (mrs(CNTPCT_EL0) < cval) {
        sysop("dsb sy");
        /* The helper, not a bare wfi: this core does not keep its GPRs across a bare EL2 wfi. It goes away with the service core. */
        _deep_wfi_helper();
        n++;
#ifdef INPUT_SVC_TICK
        if (cut_on_post) {
            u64 f, a0, a1;

            if (smp_posted((int)mrs(TPIDR_EL2), &f, &a0, &a1) && helper_next(f, (u64)(uintptr_t)el2_vcpu_boot) == HELPER_BECOME_VCPU)
                break;
        }
#else
        (void)cut_on_post;
#endif
    }
    msr(SYS_CNTHP_CTL_EL2, CNTx_CTL_IMASK);
    sysop("isb");
    *wakes = n;
    return mrs(CNTPCT_EL0) - t0;
}

#ifndef INPUT_SVC_TICK
/* The fallback wait: busy-wait INPUT_POLL_US. */
static u64 wait_spin(u32 *wakes)
{
    u64 t0 = mrs(CNTPCT_EL0);

    udelay(INPUT_POLL_US);
    *wakes = 0;
    return mrs(CNTPCT_EL0) - t0;
}

/* The obhid claim was taken (el2_obhid_claim_take took the request and wrote HANDED; a request the claimant withdrew after BUSY is no claim): this core never touches the mailbox, the FIFO or the command ring
 * again (a command left in the ring stays PENDING). It waits in wait_wfi for good; between two waits it runs the USBPT PHY-kick poll (not MTP; it must go on for the passed
 * USB ports; an empty inline without USBPT_PHY_KICK) and cpuperf_svc_hook: the SMC session, the CPPC applier, the guard, PSC and the fans are not MTP and must go on while Windows
 * owns the trackpad, or the vCPU dead-man (no guard round for 5 s) drops every cluster to idx 0 as soon as obhid.sys loads (an empty inline without CPUPERF_GUARD; check_svc_park.sh). */
static void __attribute__((noreturn)) park(void)
{
    u32 wakes;

    for (;;) {
        wait_wfi(INPUT_POLL_US, false, &wakes);
        el2_usbpt_kick_poll();
        cpuperf_svc_hook();
    }
}

/* One round of the loop: the claim check first, then the MTP round. */
static void round_or_park(struct input_status *s, u64 gap, u32 wakes)
{
    if (el2_obhid_claim_take(s))
        park();
    input_poll_once(s, gap, wakes);
}

u64 input_core_main(u64 status, u64 a1, u64 a2, u64 a3)
{
    struct input_status *s = (struct input_status *)(uintptr_t)status;
    u64 gap = 0, gap_max = 0;
    u32 wakes = 0, mode;

    (void)a1;
    (void)a2;
    (void)a3;
    asm volatile("msr daifset, #0xf" ::: "memory");
    input_fault_page = status;
    msr(VBAR_EL2, (u64)input_vectors);
    sysop("isb");
    if (!el2_obhid_core_start(s)) /* STARTING -> SERVICED; a claim that came first (HANDED) parks this core before any round */
        park();
    for (u32 i = 0; i < INPUT_IDLE_TRIALS; i++) {
        round_or_park(s, gap, wakes);
        gap = wait_wfi(INPUT_POLL_US, false, &wakes);
        if (gap > gap_max)
            gap_max = gap;
    }
    mode = input_idle_verdict(gap_max, mrs(CNTFRQ_EL0));
    s->ext.core.idle_mode = mode;
    for (;;) {
        round_or_park(s, gap, wakes);
        gap = mode == INPUT_IDLE_WFI ? wait_wfi(INPUT_POLL_US, false, &wakes) : wait_spin(&wakes);
    }
}
#else

/* INPUT_SVC=tick, the launch helper. The launch tail (input_handover to the guest's first tick) runs on the main core with nothing ticking: the MTP FIFO
 * overflows within ~160 ms of no service, and 8 desyncs end the driver. So input_handover starts the last guest core here (smp_call4_bounded through the
 * spin table, like the former service core) and this loop does what a vCPU tick does, el2_work_tick, every INPUT_SVC_TICK_PERIOD_US. It is a guest core: the
 * guest's PSCI CPU_ON for it posts el2_vcpu_boot into the same spin-table slot (el2_smp_cpu_on), the loop sees it between two calls and becomes that vCPU
 * (el2_vcpu_boot, which clears the slot itself); from then on the vCPU ticks serve. A guest that never starts the core (numproc, WinPE with fewer CPUs) keeps
 * this loop serving for good, today's service core. It takes no part in the obhid claim: that is taken inline under the try-lock (input_svc_claim_inline),
 * which this loop's el2_work_tick also takes. The fault vectors stay input_vectors until the core becomes the vCPU, whose el2_vcpu_prepare saves the vector
 * base it finds as the host's (a CPU_OFF puts it back), so the ones this entry found are restored first. */
u64 input_core_main(u64 status, u64 a1, u64 a2, u64 a3)
{
    struct input_status *s = (struct input_status *)(uintptr_t)status;
    u64 vbar = mrs(VBAR_EL2), t_start = mrs(CNTPCT_EL0), t_prev = t_start, gap_max = 0, per_ms = mrs(CNTFRQ_EL0) / 1000;
    u32 wakes, self = (u32)mrs(TPIDR_EL2);

    (void)a1;
    (void)a2;
    (void)a3;
    asm volatile("msr daifset, #0xf" ::: "memory");
    input_fault_page = status;
    msr(VBAR_EL2, (u64)input_vectors);
    sysop("isb");
    __atomic_store_n(&s->ext.core.helper_cpu, self, __ATOMIC_RELEASE);
    for (;;) {
        u64 f, a0, a1p, now = mrs(CNTPCT_EL0);
        bool vcpu = smp_posted((int)self, &f, &a0, &a1p) && helper_next(f, (u64)(uintptr_t)el2_vcpu_boot) == HELPER_BECOME_VCPU;

        if (now - t_prev > gap_max) { /* the spacing of two calls, the last one up to the start of the vCPU */
            gap_max = now - t_prev;
            __atomic_store_n(&s->ext.tick.launch_gap_max_us, (u32)(gap_max * 1000000 / mrs(CNTFRQ_EL0)), __ATOMIC_RELAXED);
        }
        if (vcpu) {
            __atomic_store_n(&s->ext.core.helper_vcpu_ms, (u32)((now - t_start) / per_ms), __ATOMIC_RELAXED);
            msr(VBAR_EL2, vbar);
            sysop("isb");
            el2_vcpu_boot(a0, a1p, 0, 0);
        }
        t_prev = now;
        el2_work_tick_helper(ticks_to_usecs(now));
        __atomic_store_n(&s->ext.core.helper_runs, s->ext.core.helper_runs + 1, __ATOMIC_RELAXED);
        wait_wfi(INPUT_SVC_TICK_PERIOD_US, true, &wakes);
    }
}
#endif
