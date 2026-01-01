/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#include "wdt.h"
#include "adt.h"
#include "aic.h"
#include "dbg/dbg_main.h"
#include "types.h"
#include "utils.h"

/* set by wdt_disable, used by wdt_reboot */
static struct wdt_banks wdt;
static bool wdt_is_v3;

int wdt_get_banks(struct wdt_banks *b, u32 *version, u32 *irq)
{
    int path[8];
    int node = adt_path_offset_trace(adt, "/arm-io/wdt", path);

    *b = (struct wdt_banks){0};
    *version = 0;
    *irq = 0;

    if (node < 0) {
        printf("WDT node not found!\n");
        return -1;
    }

    if (adt_get_reg(adt, path, "reg", 0, &b->bank0, NULL)) {
        printf("Failed to get WDT reg property!\n");
        return -1;
    }

    // wdt-version below 2 has only the primary block
    if (ADT_GETPROP(adt, node, "wdt-version", version) < 0 || (*version != 2 && *version != 3))
        return 0;

    if (adt_get_reg(adt, path, "reg", 2, &b->bank2, NULL)) {
        printf("Failed to get WDT reg[2] property!\n");
        return -1;
    }

    if (*version == 3) {
        if (adt_get_reg(adt, path, "reg", 3, &b->bank3, NULL)) {
            printf("Failed to get WDT reg[3] property!\n");
            return -1;
        }
        // only source 0 is wanted; ADT_GETPROP would copy every entry into the single u32
        u32 irq_len;
        const u32 *irqs = adt_getprop(adt, node, "interrupts", &irq_len);
        if (!irqs || irq_len < sizeof(*irqs)) {
            printf("Failed to get WDT interrupts property!\n");
            return -1;
        }
        *irq = irqs[0];
    }

    return 0;
}

void wdt_disable(void)
{
    u32 version, irq;
    int ret = wdt_get_banks(&wdt, &version, &irq);

    if (!wdt.bank0)
        return;

    printf("Primary WDT register @ 0x%lx\n", wdt.bank0);
    write32(wdt.bank0 + WDT_B0_GO, 0);
    printf("Primary WDT disabled\n");

    if (!wdt.bank2)
        return;

    // wdt-version 3 (AP + AON) adds the observation recipe between the primary and the secondary write
    bool v3 = !ret && version == 3;

    wdt_is_v3 = v3;

    printf("Secondary WDT register @ 0x%lx\n", wdt.bank2);
    if (v3) {
        wdt_v3_disarm_ap(&wdt, read32, write32);
        aic_mask_irq(irq);
        wdt_v3_disarm_ctrl(&wdt, write32);
    }
    write32(wdt.bank2, 0);
    printf("Secondary WDT disabled\n");
    if (v3)
        printf("WDT v3 disarm: ctrl=%x ctl1c=%x aon=%x apcfg=%x\n",
               read32(wdt.bank0 + WDT_B0_CTRL), read32(wdt.bank0 + WDT_B0_GO),
               read32(wdt.bank0 + WDT_B0_AON_EN), read32(wdt.bank3));
}

/* One look at whether wdt_disable held, for the boot that starts no debug core (which would have re-disarmed it): a still-armed v3 watchdog is disarmed
 * again and says so. Nothing repeats it. */
void wdt_recheck(void)
{
    if (!wdt_is_v3)
        return;
    if (wdt_v3_recheck(&wdt, read32, write32))
        printf("WDT still armed after wdt_disable: disarmed again\n");
    else
        printf("WDT disarmed\n");
}

/* OB_WDT_ARM=1 (OB_HOLD_PLAIN 1 or 2 only, openboot/Makefile): the watchdog policy of the OBLink debug builds says what it found. The recipe that arms the v3 watchdog with a timeout and the
 * one that pets it are not known (observation, K29: "what a still-armed WDT does is open"), so nothing is armed: the line is the evidence a hardware run needs to ask the right question. */
void wdt_report_arm_request(void)
{
    if (!wdt.bank0) {
        printf("wdt: arm requested (OBLink): no WDT bank found, nothing to arm\n");
        return;
    }
    printf("wdt: arm requested (OBLink): arm/pet recipe unknown, staying disarmed; ctrl=%x go=%x aon=%x apcfg=%x\n", read32(wdt.bank0 + WDT_B0_CTRL), read32(wdt.bank0 + WDT_B0_GO),
           read32(wdt.bank0 + WDT_B0_AON_EN), wdt.bank3 ? read32(wdt.bank3) : 0);
}

static struct wdt_tick wdt_tk;

void wdt_tick_check(u64 now_ms)
{
    if (!wdt_is_v3)
        return;
    if (wdt_tick_run(&wdt_tk, &wdt, now_ms, read32, write32))
        dbg_main_wdt_redisarm_tick();
}

void wdt_reboot(void)
{
    if (!wdt.bank0)
        return;

    wdt_reboot_seq(&wdt, write32);
}
