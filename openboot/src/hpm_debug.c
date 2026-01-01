/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * sn201202x (Apple HPM over SPMI) register access for the debug-mux arming (hpm_arm.c).
 *
 * The M5's USB-C port controllers are sn201202x parts on the SPMI bus, not TPS6598x on I2C. This file was the sn201202x bring-up harness of the lifeline
 * branch (4CC frames driven by hand from the proxy; commit 9a058c1 took it out of the build after the 4CC experiments coincided with link trouble). What is
 * left is its register transport, the part the hardware had proven (reads of reg 0x03 mode, 0x1a status, 0x20 power state; writes that the chip
 * acknowledges): the 4CC engine and the arming sequence moved to hpm_arm_core.c, where the host tests cover them.
 *
 * Register file :
 *   select register 0x00: ZERO_WRITE 0x80|reg selects (busy bit 7 while it runs, the chip echoes the register number when done)
 *   data window 0x20 for reads, 0xa0 for writes (the kext writes 0xa0; m1n1's tps6598x.c writes 0x20, which no hardware run has settled)
 *   bank-1 4CC mailbox: command/claim 0x08, payload 0x09
 */

#include "hpm_debug.h"
#include "adt.h"
#include "hpm_arm_core.h"
#include "string.h"
#include "utils.h"

#define HPM_SEL_POLLS   200 /* x 10 us: a select that takes longer than 2 ms is a stuck chip */
#define HPM_DONE_POLLS  200
#define HPM_OPEN_POLLS  20 /* x 100 us plus the reads themselves: how long a woken chip may take to answer */

/* Select a register: ZERO_WRITE reg to the select register, then wait until the chip reports it selected (busy bit clear, low bits == reg). */
static int hpm_select(const struct hpm_chip *c, u8 reg)
{
    if (spmi_reg0_write(c->bus, c->addr, reg))
        return -1;
    for (u32 i = 0; i < HPM_SEL_POLLS; i++) {
        u8 v;

        if (spmi_ext_read(c->bus, c->addr, 0x00, &v, 1))
            return -2;
        if (v == reg)
            return 0;
        if (!(v & 0x80))
            return -3; /* not busy and not our reg: the chip disagrees */
        udelay(10);
    }
    return -4;
}

int hpm_reg_read(const struct hpm_chip *c, u8 reg, u8 *buf, size_t len)
{
    if (hpm_select(c, reg))
        return -1;
    if (spmi_ext_read(c->bus, c->addr, 0x20, buf, len))
        return -2;
    return 0;
}

int hpm_reg_read_at(const struct hpm_chip *c, u8 reg, u8 off, u8 *buf, size_t len)
{
    if (len < 1 || len > 16 || off + len > 0x40)
        return -3;
    if (hpm_select(c, reg))
        return -1;
    if (spmi_ext_read(c->bus, c->addr, 0x20 + off, buf, len))
        return -2;
    return 0;
}

int hpm_reg_write(const struct hpm_chip *c, u8 reg, const u8 *buf, size_t len)
{
    if (!hpm_write_allowed(reg))
        return -1;
    if (hpm_select(c, reg)) /* AppleHPMARMSPMI::writeRegs (kext code) selects the register and waits for its echo before the data goes to the write window */
        return -1;
    if (spmi_ext_write(c->bus, c->addr, 0xa0, buf, len))
        return -2;
    if (hpm_select(c, reg)) /* the commit */
        return -3;
    for (u32 i = 0; i < HPM_DONE_POLLS; i++) {
        u8 st = 0;

        if (spmi_ext_read(c->bus, c->addr, 0x00, &st, 1) == 0 && !(st & 0x80))
            return 0;
        udelay(10);
    }
    return -4;
}

int hpm_chip_wake(const struct hpm_chip *c)
{
    return spmi_send_wakeup(c->bus, c->addr);
}

int hpm_chip_open(const char *name, struct hpm_chip *c)
{
    for (int n = 0; n < 4; n++) {
        char bus_path[32];
        u32 len;

        snprintf(bus_path, sizeof(bus_path), "/arm-io/nub-spmi-a%d", n);
        int bus_node = adt_path_offset(adt, bus_path);
        if (bus_node < 0)
            continue;

        int it = bus_node;
        ADT_FOREACH_CHILD(adt, it)
        {
            const char *nm = adt_get_name(adt, it);
            const u8 *reg = adt_getprop(adt, it, "reg", &len);

            if (!nm || strcmp(nm, name) || !adt_is_compatible(adt, it, "usbc,sn201202x,spmi") || !reg)
                continue;
            memset(c, 0, sizeof *c);
            c->addr = reg[0] & 0xf; /* the SPMI slave id: the low nibble of reg (0xc for hpm0), as tps6598x.c reads it */
            snprintf(c->name, sizeof c->name, "%s", nm);
            c->bus = spmi_init(bus_path);
            if (!c->bus)
                return -2;
            spmi_send_wakeup(c->bus, c->addr);
            for (u32 i = 0; i < HPM_OPEN_POLLS; i++) {
                u8 mode[4];

                if (!hpm_reg_read(c, HPM_REG_MODE, mode, sizeof mode))
                    return 0;
                udelay(100);
            }
            return -3;
        }
    }
    return -1;
}
