/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "el2_crumb_follow.h"
#include "dbg/dbg_config.h" /* AGX_EXT, USBPT: defined only via build/dbg_cfg.h */
#include "el2_crumb_core.h"
#include "iodev.h"
#include "lifeline.h"
#include "memory.h"
#include "utils.h"
#if defined(AGX_EXT) && defined(USBPT)
#include "el2_usbpt.h"
#endif

#define CRUMB_FOLLOW_PERIOD_MS 50u
#define CRUMB_FOLLOW_PAGE_PA   0x10b56c04000ULL /* the reserved range 0x10b56c00000 (uefi_launch.c) + 0x4000: AGX_OS_WDM_LOG_OFF, the page hwprobe agxlog falls back to */
#define CRUMB_FOLLOW_PER_TICK  6u

static struct crumb_follow g_f;
static u64 g_due_ms;
static u64 g_fwd_due_ms;
static u32 g_busy;
static u32 g_isr_seen;
static u32 g_skips;
static int g_readable = -1;

static bool page_readable(void)
{
    if (g_readable < 0) {
        int ok = 1;

        for (u64 a = CRUMB_FOLLOW_PAGE_PA; a < CRUMB_FOLLOW_PAGE_PA + CRUMB_PAGE_SIZE; a += 0x1000)
            if (!mmu_el2_readable(a))
                ok = 0;
        g_readable = ok;
    }
    return g_readable == 1;
}

/* the caller owns g_busy and holds the console lock */
static u32 drain(u32 max_lines)
{
    char line[CRUMB_TEXT + 40];
    u32 total = 0;

    for (u32 i = 0; i < max_lines; i++) {
        u32 n = crumb_follow_next(&g_f, (const volatile u8 *)(uintptr_t)CRUMB_FOLLOW_PAGE_PA, line, sizeof line);

        if (!n)
            break;
        lifeline_log_write(line, n);
        total++;
    }
    for (u32 i = 0; i < max_lines; i++) {
        u32 n = crumb_follow_next_isr(&g_f, (const volatile u8 *)(uintptr_t)CRUMB_FOLLOW_PAGE_PA, line, sizeof line);

        if (g_f.isr_last == g_isr_seen && !n)
            break;
        g_isr_seen = g_f.isr_last;
        if (n) {
            lifeline_log_write(line, n);
            total++;
        }
    }
    return total;
}

void el2_crumb_follow_tick(u64 now_ms)
{
    u64 due = __atomic_load_n(&g_due_ms, __ATOMIC_RELAXED);

    if (now_ms < due)
        return;
    if (!__atomic_compare_exchange_n(&g_due_ms, &due, now_ms + CRUMB_FOLLOW_PERIOD_MS, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;
    if (!page_readable() || __atomic_exchange_n(&g_busy, 1, __ATOMIC_ACQUIRE))
        return;
    if (iodev_console_trylock()) {
        drain(CRUMB_FOLLOW_PER_TICK);
#if defined(AGX_EXT) && defined(USBPT)
        if (now_ms >= g_fwd_due_ms) { /* the GPU forwarder rows once a second: taken / injected / eoi / unmasked of rows 0..2 (outbox, MCW, SAPT) say whether a level line storms */
            char l[160];
            int n;

            g_fwd_due_ms = now_ms + 1000;
            n = snprintf(l, sizeof l, "crumb fwd t=%lu r0 %u/%u/%u/%u r1 %u/%u/%u/%u r2 %u/%u/%u/%u\n", (unsigned long)(now_ms / 1000), el2_usbpt_stat.agx_take[0], el2_usbpt_stat.agx_inj[0],
                         el2_usbpt_stat.agx_eoi[0], el2_usbpt_stat.agx_unmask[0], el2_usbpt_stat.agx_take[1], el2_usbpt_stat.agx_inj[1], el2_usbpt_stat.agx_eoi[1], el2_usbpt_stat.agx_unmask[1],
                         el2_usbpt_stat.agx_take[2], el2_usbpt_stat.agx_inj[2], el2_usbpt_stat.agx_eoi[2], el2_usbpt_stat.agx_unmask[2]);
            if (n > 0 && n < (int)sizeof l)
                lifeline_log_write(l, (size_t)n);
        }
#endif
        iodev_console_unlock();
    } else {
        g_skips++;
    }
    __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
}

void el2_crumb_follow_flush(void)
{
    bool own = false;

    if (!page_readable())
        return;
    for (u32 spin = 0; spin < 2000000 && !own; spin++)
        own = !__atomic_exchange_n(&g_busy, 1, __ATOMIC_ACQUIRE);
    if (!own)
        return;
    for (u32 spin = 0; spin < 2000000; spin++) {
        if (iodev_console_trylock()) {
            while (drain(16) == 16)
                ;
            iodev_console_unlock();
            break;
        }
    }
    __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
}
