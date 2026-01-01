/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef __HPM_DEBUG_H__
#define __HPM_DEBUG_H__

#include "spmi.h"
#include "types.h"

/* One sn201202x port controller on an SPMI bus. */
struct hpm_chip {
    spmi_dev_t *bus;
    u8 addr;
    char name[16];
};

/* Finds the ADT node `name` (hpm0) under /arm-io/nub-spmi-aN with the compatible usbc,sn201202x,spmi, opens its SPMI bus, wakes the chip and waits, by
 * reading, until it answers (bounded). 0, -1 no such node, -2 the bus did not open, -3 the chip did not answer. */
int hpm_chip_open(const char *name, struct hpm_chip *c);
/* One SPMI wake-up of the chip (a chip that stopped answering after a sleep). */
int hpm_chip_wake(const struct hpm_chip *c);

/* Register read: select (ZERO_WRITE 0x80|reg, wait until the chip echoes it with the busy bit clear), then the data window 0x20. 0 or < 0. Every wait is bounded
 * by a few milliseconds: this runs in the main loop. */
int hpm_reg_read(const struct hpm_chip *c, u8 reg, u8 *buf, size_t len);
/* len bytes (at most 16) of a register from byte off on: the read window is 0x20..0x5f, one SPMI read carries 16 bytes, so a long register is read in pieces. */
int hpm_reg_read_at(const struct hpm_chip *c, u8 reg, u8 off, u8 *buf, size_t len);
/* Register write, AppleHPMARMSPMI::writeRegs: wait until the chip is ready, block-write the 0xa0 window, select the register again to commit, wait for the
 * commit. Refuses, with -1 and nothing sent, every register but the two hpm_write_allowed names (hpm_arm_core.h). 0 or < 0. */
int hpm_reg_write(const struct hpm_chip *c, u8 reg, const u8 *buf, size_t len);

#endif
