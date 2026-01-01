/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "native_kis.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_mbox.h"
#include "dbg/dbg_region.h"
#include "dbg/dbg_rsmdart.h"
#include "utils.h"
#include "vsprintf.h"

static u32 g_publishes, g_fails;
static bool g_withdrawn;

void native_kis_post(enum native_ev ev)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    if (!dbg_mbox_core_up(mb))
        return;
    __atomic_fetch_or(&mb->native_ev, native_ev_bit(ev), __ATOMIC_RELEASE); /* a pending mask: a second post does not overwrite one the debug core has not taken */
    __atomic_store_n(&mb->native_ev_seq, mb->native_ev_seq + 1, __ATOMIC_RELEASE);
}

void native_kis_report(void)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    u32 publishes, fails;
    bool withdrawn;

    if (!dbg_mbox_core_up(mb))
        return;
    publishes = __atomic_load_n(&mb->native_publishes, __ATOMIC_ACQUIRE);
    fails = mb->native_fails;
    if (publishes != g_publishes) {
        g_publishes = publishes;
        printf("native: tadfu published iova=0x%llx phys=0x%llx len=0x%llx ttbr=0x%08x\n", (unsigned long long)NATIVE_TADFU_IOVA, (unsigned long long)mb->native_phys,
               (unsigned long long)mb->native_len, dbg_rsmdart_ttbr(DBG_REGION_BASE + DBG_RSMDART_OFF));
    }
    if (fails != g_fails) {
        g_fails = fails;
        printf("native: publish FAILED rc=%d (%s)\n", (int)mb->native_rc, native_rc_name(mb->native_rc));
    }
    withdrawn = mb->native_state == NATIVE_WITHDRAWN;
    /* the monitor's own reply says it when `native withdraw` did it */
    if (withdrawn && !g_withdrawn && mb->native_why != NWHY_MONITOR)
        printf("native: tadfu withdrawn (%s)\n", native_why_name(mb->native_why));
    g_withdrawn = withdrawn;
}

bool native_kis_launch_withdraw(void)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    u32 req;
    u64 t;

    if (!dbg_mbox_core_up(mb))
        return true; /* no debug core, nothing published */
    req = mb->native_launch_req + 1;
    __atomic_store_n(&mb->native_launch_req, req, __ATOMIC_RELEASE);
    t = timeout_calculate(dbg_cfgpage_default.tun.mbox_timeout_ms * 1000);
    while (__atomic_load_n(&mb->native_launch_ack, __ATOMIC_ACQUIRE) != req) {
        if (timeout_expired(t)) {
            printf("native: withdraw before launch not acked, launch refused\n");
            return false;
        }
    }
    native_kis_report();
    return true;
}
