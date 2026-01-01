/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The SoC watchdog's register sequences for wdt-version 3 (AP + AON), observation the vendor watchdog driver
 * and 13.3. They take accessors, so the main core (wdt.c), the debug core
 * (dbg_core.c, no printf, no MMU setup of its own) and the host tests share one copy.
 */

#ifndef WDT_RECIPE_H
#define WDT_RECIPE_H

#include "types.h"

/* /arm-io/wdt reg[0], reg[2] and reg[3]: the main block, the AP deadline and the AP config (observation). */
struct wdt_banks {
    u64 bank0, bank2, bank3;
};

typedef u32 (*wdt_rd_fn)(u64 addr);
typedef void (*wdt_wr_fn)(u64 addr, u32 val);

/* Bank 0 offsets, named as in observation. */
#define WDT_B0_CTRL     0x0c
#define WDT_B0_CMD1     0x10
#define WDT_B0_TIMEOUT1 0x14
#define WDT_B0_GO       0x1c
#define WDT_B0_AON_EN   0x2c

/* observation step 1 on an AP + AON board: the AP config low byte := 0, then AON_EN := 0. */
static inline void wdt_v3_disarm_ap(const struct wdt_banks *b, wdt_rd_fn rd, wdt_wr_fn wr)
{
    wr(b->bank3, rd(b->bank3) & ~0xffu);
    wr(b->bank0 + WDT_B0_AON_EN, 0);
}

/* observation step 3. Step 2, masking the IRQ at the AIC, is the main core's: the debug core has no AIC. */
static inline void wdt_v3_disarm_ctrl(const struct wdt_banks *b, wdt_wr_fn wr)
{
    wr(b->bank0 + WDT_B0_CTRL, 0);
}

/*
 * CTRL bit 0 = enable and AON_EN = 1 are armed (observation); that a non-zero AP config low byte
 * means armed is INFERRED from 13.4 5a, which sets it on arm (K15, K29).
 */
static inline bool wdt_v3_armed(const struct wdt_banks *b, wdt_rd_fn rd)
{
    return (rd(b->bank0 + WDT_B0_CTRL) & 1) || (rd(b->bank0 + WDT_B0_AON_EN) & 1) ||
           (rd(b->bank3) & 0xff);
}

/*
 * One look after the disarm: true when the banks still read armed, in which case the same three writes the debug core's re-disarm makes are
 * done again (disarm_ap, disarm_ctrl, GO := 0). The boot that starts no debug core has nobody else to do it; it never repeats it.
 */
static inline bool wdt_v3_recheck(const struct wdt_banks *b, wdt_rd_fn rd, wdt_wr_fn wr)
{
    if (!b->bank0 || !wdt_v3_armed(b, rd))
        return false;
    wdt_v3_disarm_ap(b, rd, wr);
    wdt_v3_disarm_ctrl(b, wr);
    wr(b->bank0 + WDT_B0_GO, 0);
    return true;
}

/*
 * The EL2 tick's 1 Hz check (wdt_tick_check, el2_work.c), run by whichever vCPU ticks: one due time, claimed by compare-and-swap, so that of all
 * vCPUs in a period exactly one looks (the others return at once, nothing waits). The look is wdt_v3_recheck: a still-armed WDT is disarmed
 * again. true when it was. next_ms starts 0: the first call checks at once.
 */
#define WDT_TICK_PERIOD_MS 1000u

struct wdt_tick {
    u64 next_ms;
};

static inline bool wdt_tick_run(struct wdt_tick *t, const struct wdt_banks *b, u64 now_ms, wdt_rd_fn rd, wdt_wr_fn wr)
{
    u64 due = __atomic_load_n(&t->next_ms, __ATOMIC_RELAXED);

    if ((s64)(now_ms - due) < 0)
        return false;
    if (!__atomic_compare_exchange_n(&t->next_ms, &due, now_ms + WDT_TICK_PERIOD_MS, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return false; /* another vCPU claimed this period */
    return wdt_v3_recheck(b, rd, wr);
}

/* Forced expiry of channel 1 (observation), in the order wdt_reboot() always wrote it. */
static inline void wdt_reboot_seq(const struct wdt_banks *b, wdt_wr_fn wr)
{
    wr(b->bank0 + WDT_B0_TIMEOUT1, 0x100000);
    wr(b->bank0 + WDT_B0_CMD1, 0);
    wr(b->bank0 + WDT_B0_GO, 4);
}

#endif
