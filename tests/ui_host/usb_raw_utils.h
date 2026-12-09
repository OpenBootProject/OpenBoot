/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Host stand-in for utils.h, force-included (-include) so openboot_usb_raw.c builds on x86: MMIO goes to a
 * fake register file, printf to a log buffer, mdelay to a counter, the aarch64 cache barriers vanish. */
#ifndef UTILS_H
#define UTILS_H

#include <stdio.h>
#include "types.h"

u32 read32(u64 addr);
void write32(u64 addr, u32 data);
void usb_test_log(const char *fmt, ...);
void usb_test_delay(u32 ms);
u64 get_ticks(void);
u64 ticks_to_usecs(u64 ticks);

#define printf(...) usb_test_log(__VA_ARGS__)
#define mdelay(m) usb_test_delay(m)
#define asm if (0) __asm__

#endif
