/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "dbg/dbg_config.h"
#include "dbg/dbg_dockch.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_mbox.h"
#include "dockchannel_uart.h"
#include "el2_con_relay.h"
#include "el2_con_relay_core.h"
#include "hpm_arm.h"
#include "lifeline.h"
#include "smp.h"
#include "utils.h"
#ifdef TB_SVC_PWR
#include "tbsvc/tbsvc_hpm_el2.h"
#endif

_Static_assert(CON_RELAY_TX_FREE_MASK == DOCKCH_TX_FREE_MASK, "the relay masks TX_FREE as the debug core does");

static struct con_relay g_relay;
static u32 g_busy;     /* one vCPU at a time: a second tick that finds it taken goes on */
static u32 g_dbg_gone; /* dbgcore=give parked the debug core: nothing serves the monitor any more */
static u32 g_native;   /* the tick's own watch saw the debugusb record (a DARK boot has no debug core to latch it) */
static u32 g_started;  /* the relay's first run: from here it is the FIFO's only writer, the direct console sink stays silent */

void el2_con_relay_dbg_gone(void)
{
    __atomic_store_n(&g_dbg_gone, 1, __ATOMIC_RELEASE);
}

/* F2 (g4-give-review.md): the give stands and the relay has not run yet — no guest, no launch-helper tick. A launch refused in this window returns to MAINLOOP with the
 * debug core parked and dbg_mbox_core_up false; the main core's direct console sink must keep writing the FIFO there, a refused launch's line has no other path to the
 * native console. False once the relay started: then the relay is the sole writer and the sink stays silent (no two writers either way). */
bool el2_con_relay_pre_guest(void)
{
    return __atomic_load_n(&g_dbg_gone, __ATOMIC_ACQUIRE) && !__atomic_load_n(&g_started, __ATOMIC_ACQUIRE);
}

/* A debug core serves the monitor on this FIFO: it was started (mailbox says up), is not given away, and its cpu is still reserved. Its RSP packets and this relay never share the FIFO. */
static bool dbg_serving(volatile struct dbg_mbox *mb)
{
    return !__atomic_load_n(&g_dbg_gone, __ATOMIC_ACQUIRE) && smp_dbg_cpu() >= 0 && dbg_mbox_core_up(mb);
}

void el2_con_relay_tick(void)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    volatile lifeline_log_t *h = (volatile lifeline_log_t *)(uintptr_t)LIFELINE_LOG_BASE;
    volatile u32 *lock;
    enum con_relay_gate g;
    u64 base;
    bool serving;

    if (!mb)
        return;
    serving = dbg_serving(mb);
#ifdef TB_SVC_PWR
    /* nub-spmi-a0 carries hpm1 too: the TB HPM service (tbsvc_hpm_el2.c) runs SPMI transactions from the guest's hypercalls; a tick that finds the bus taken skips its watch */
    if (!serving && !mb->native_latched && !__atomic_load_n(&g_native, __ATOMIC_ACQUIRE) && mb->dockch_base && tbsvc_hpm_el2_bus_trylock(0)) {
        bool seen = hpm_arm_tick_watch(); /* read only: hpm0 reg 0x4d, rate limited, one reader */

        tbsvc_hpm_el2_bus_unlock(0);
        if (seen)
            __atomic_store_n(&g_native, 1, __ATOMIC_RELEASE);
    }
#else
    if (!serving && !mb->native_latched && !__atomic_load_n(&g_native, __ATOMIC_ACQUIRE) && mb->dockch_base && hpm_arm_tick_watch()) /* read only: hpm0 reg 0x4d, rate limited, one reader */
        __atomic_store_n(&g_native, 1, __ATOMIC_RELEASE);
#endif
    g = con_relay_gate(mb->native_latched || __atomic_load_n(&g_native, __ATOMIC_ACQUIRE), mb->dockch_base, serving);
    if (g != CRG_RUN) {
        con_relay_note_gate(&g_relay, g);
        return;
    }
    if (__atomic_exchange_n(&g_busy, 1, __ATOMIC_ACQUIRE))
        return;
    /* the FIFO lock the console's write calls take (dbg_dockch.h): a try-lock, and a tick that does not get it goes on (counted) */
    lock = &mb->dockch_lock;
    {
        u32 expect = DOCKCH_LOCK_FREE;
        bool got = __atomic_compare_exchange_n(lock, &expect, DOCKCH_LOCK_CON, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);

        if (con_relay_lock_admit(&g_relay, got) && h->magic == LIFELINE_LOG_MAGIC) {
            base = mb->dockch_base;
            /* from here the relay is the only writer: the console's direct FIFO sink stops, its text reaches the FIFO through the ring. g_started is stored first: the
             * sink's admission test (el2_con_relay_pre_guest, dockchannel_uart.c) must never see the ownership flag without it, or the F2 window after a give would
             * briefly have two writers */
            __atomic_store_n(&g_started, 1, __ATOMIC_RELEASE);
            dockchannel_uart_relay_owns(true);
            u32 n = con_relay_plan(&g_relay, __atomic_load_n(&h->write_off, __ATOMIC_ACQUIRE), LIFELINE_LOG_DATA, con_relay_tx_room(read32(base + DOCKCH_TX_FREE_OFF)), CON_RELAY_BUDGET);

            for (u32 i = 0; i < n; i++)
                write32(base + DOCKCH_TX_OFF, (u8)h->data[(g_relay.pos + i) % LIFELINE_LOG_DATA]);
            con_relay_done(&g_relay, n);
        }
        if (got)
            __atomic_store_n(lock, DOCKCH_LOCK_FREE, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
}
