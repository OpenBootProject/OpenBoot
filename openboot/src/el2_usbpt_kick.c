/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* USBPT_PHY_KICK: after a device DISCONNECT the passed dwc3 port never detects a connection again (portsc1 stays 0x2a0, no events); replaying the pre-boot
 * USB2 PHY bring-up on that port's atc-phy block (usb_phy2_sequence) makes the next device enumerate at once (hardware, drd2, r11). The xHCI is Windows'.
 *
 * SHIM, a stated exception to "EL2 does not write the PHY at runtime".
 *   Reason:    Windows has no model for the ATC USB2 PHY until obusbc.
 *   Exit path: obusbc owns the PHY; then remove this file, usb_phy2's second caller and USBPT_PHY_KICK.
 *
 * What it touches. Reads: CAPLENGTH, PORTSC1 and PORTSC2 of the passed port's own xHCI (plain loads; PORTSC is never written and no change bit is cleared:
 * those belong to the guest). Writes: the six stores of usb_phy2_sequence to that port's atc-phy block, through kick_wr, and nothing else: no dwc3 core, DART,
 * xHCI operational register, port controller, PMGR or clock, and nothing on drd0 (the debug link): drd0 is never armed. check_usbpt_phykick.sh holds that.
 *
 * Flow. el2_usbpt_kick_note runs in the forwarded-interrupt path of a guest core and only reads and records: a disconnect (usbpt_phykick_due on the sample before
 * and after) sets the port's bit in g_pend. The edge is the once-per-disconnect guard: the previous sample moves on every interrupt, a new kick needs CCS 1 again.
 * el2_usbpt_kick_poll runs on the EL2 service core (input_poll_once), or in an INPUT_SVC=tick image from the vCPU tick (el2_input_svc.c, under its trylock, at
 * most once per INPUT_SVC_TICK_PERIOD_US): after USBPT_KICK_SETTLE_MS it decides again on a fresh read, and either cancels (a device is back or the port is
 * in reset) or runs the sequence and prints (a tick image counts it in el2_usbpt_stat.kick instead). Without either (no MTP) a requested kick stays pending
 * and does nothing. */

#include "el2_usbpt_kick.h"
#include "arm_cpu_regs.h"
#include "el2_usbpt.h"
#include "usb.h"
#include "usb_phy2.h"
#include "usbpt_phykick.h"
#include "utils.h"

#if defined(USBPT) && defined(USBPT_PHY_KICK) && USBPT_PHY_KICK

#define XHCI_PORTSC_OFF 0x400u /* from the operational base: PORTSC1 at +0x400, PORTSC2 at +0x410 */

struct kick_port {
    u64 psc1, psc2, atc; /* atc 0: not armed */
    u32 prev1, prev2;    /* the last sample, moved on every forwarded interrupt */
    u32 saved1, saved2;  /* the sample pair that asked for the kick */
    u64 due_at, last_kick; /* last_kick: CNTPCT of the last replay, 0 none */
};

static struct kick_port g_kp[USBPT_MAX_PORTS];
static u32 g_pend;    /* bit N: port N has a requested kick */
static u32 g_running; /* the poll is inside */

/* the one PHY write site of the kick (usb_phy2_sequence's writer): the offset is one of the five of usb_phy2.h, the base is a passed port's atc-phy */
static void kick_wr(void *ctx, u32 off, u32 val)
{
    write32((u64)(uintptr_t)ctx + off, val);
}

int el2_usbpt_kick_arm(u32 drd, u64 xhci)
{
    struct usb_drd_regs r;
    struct kick_port *k;
    u64 op;

    if (drd == 0 || drd >= USBPT_MAX_PORTS)
        return -1;
    k = &g_kp[drd];
    if (usb_drd_get_regs(drd, &r) < 0 || !r.atc || !xhci) {
        printf("usbpt: drd%u usb2 phy kick not armed (no atc-phy block)\n", drd);
        return -1;
    }
    op = xhci + (read32(xhci) & 0xffu);
    k->psc1 = op + XHCI_PORTSC_OFF;
    k->psc2 = op + XHCI_PORTSC_OFF + 0x10u;
    k->prev1 = read32(k->psc1);
    k->prev2 = read32(k->psc2);
    k->atc = r.atc;
    return 0;
}

void el2_usbpt_kick_note(u32 port)
{
    struct kick_port *k;
    u32 c1, c2, p1, p2;

    if (port >= USBPT_MAX_PORTS)
        return;
    k = &g_kp[port];
    if (!k->atc)
        return;
    c1 = read32(k->psc1);
    c2 = read32(k->psc2);
    p1 = __atomic_exchange_n(&k->prev1, c1, __ATOMIC_RELAXED);
    p2 = __atomic_exchange_n(&k->prev2, c2, __ATOMIC_RELAXED);
    /* another core may have stored a newer sample before our older one: read again and keep the newest as prev */
    if (read32(k->psc1) != c1)
        __atomic_store_n(&k->prev1, read32(k->psc1), __ATOMIC_RELAXED);
    if (read32(k->psc2) != c2)
        __atomic_store_n(&k->prev2, read32(k->psc2), __ATOMIC_RELAXED);
    if (!usbpt_phykick_due(p1, c1, p2, c2) || (__atomic_load_n(&g_pend, __ATOMIC_RELAXED) & BIT(port)))
        return;
    k->saved1 = p1;
    k->saved2 = p2;
    k->due_at = mrs(CNTPCT_EL0) + (u64)USBPT_KICK_SETTLE_MS * (mrs(CNTFRQ_EL0) / 1000);
    __atomic_fetch_or(&g_pend, (u32)BIT(port), __ATOMIC_RELEASE);
}

void el2_usbpt_kick_poll(void)
{
    u32 pend = __atomic_load_n(&g_pend, __ATOMIC_ACQUIRE);

    if (!pend || __atomic_exchange_n(&g_running, 1, __ATOMIC_ACQUIRE))
        return;
    for (u32 i = 1; i < USBPT_MAX_PORTS; i++) {
        struct kick_port *k = &g_kp[i];
        u32 c1, c2, s1 = k->saved1, s2 = k->saved2;
        u64 now = mrs(CNTPCT_EL0);

        if (!(pend & BIT(i)) ||
            (s64)(now - usbpt_phykick_run_at(k->due_at, k->last_kick, (u64)USBPT_KICK_MIN_GAP_MS * (mrs(CNTFRQ_EL0) / 1000))) < 0)
            continue; /* not due, or inside the gap after the last kick: stays pending */
        /* clear first, read after: a disconnect that lands later makes a fresh request, one that landed before is in the read */
        __atomic_fetch_and(&g_pend, ~(u32)BIT(i), __ATOMIC_ACQ_REL);
        c1 = read32(k->psc1);
        c2 = read32(k->psc2);
        if (!usbpt_phykick_due(s1, c1, s2, c2)) {
            __atomic_fetch_add(&el2_usbpt_stat.kick_cancel[i], 1, __ATOMIC_RELAXED);
            continue;
        }
        usb_phy2_sequence(kick_wr, (void *)(uintptr_t)k->atc);
        sysop("dsb sy");
        k->last_kick = now;
        __atomic_fetch_add(&el2_usbpt_stat.kick[i], 1, __ATOMIC_RELAXED);
#ifndef INPUT_SVC_TICK /* INPUT_SVC=tick: this runs on a guest core in EL2, where nothing prints; el2_usbpt_stat.kick counts it */
        printf("usbpt: drd%u usb2 phy kick (portsc1 0x%x -> 0x%x)\n", i, s1, c1);
#endif
    }
    __atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);
}

#endif
