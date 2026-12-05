/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obusbc core: the only things the core takes from its environment. Plain C99, no kernel headers, no globals, no print.
 * The KMDF glue (and the host tests) provide MMIO and a delay through struct obusbc_os; the types can be overridden by a build
 * that has its own (define OBUSBC_OWN_TYPES first). The WDK build defines OBUSBC_KERNEL (no stdint.h in km\crt). */
#ifndef OBUSBC_OS_H
#define OBUSBC_OS_H

#if defined(OBUSBC_KERNEL) /* WDK km\crt has no stdint.h: the LLP64 builtin types give the same widths */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
#elif !defined(OBUSBC_OWN_TYPES)
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#endif

/* The register windows the core may touch. Offsets are relative to the window; the glue maps each window from its resource.
 *   OBUSBC_W_DWC3    usb-drdN reg[0]     raw host: GLOBAL(h, off) = port->drd_base + off (openboot_usb_raw.c:18)
 *   OBUSBC_W_CONFIG  usb-drdN reg[1]     raw host: CONFIG(h) = port->config_base (openboot_usb_raw.c:19)
 *   OBUSBC_W_PIPE    usb-drdN reg[3]     raw host: PIPE(h) = port->pipe_base, the AUSBC pipe handler (openboot_usb_raw.c:20)
 *   OBUSBC_W_PHY     atc-phyN reg[0]     raw host: port->phy_base, the USB2 PHY (openboot_usb_raw.c:26, usb.c:88 reg index 0 of atc-phyN)
 * usb-drdN reg[5] (the power block) and every PMGR register are not windows: power-up stays at EL2. */
enum obusbc_win { OBUSBC_W_DWC3 = 0 /* the core touches only >= OBUSBC_DWC3_GLOBAL_BASE */, OBUSBC_W_CONFIG, OBUSBC_W_PIPE, OBUSBC_W_PHY, OBUSBC_W_COUNT };

#define OBUSBC_DWC3_GLOBAL_BASE 0xc100u /* below it the xHCI registers belong to USBXHCI */
#define OBUSBC_WIN_LIMIT 0x20000u       /* offsets at or above this are refused */

struct obusbc_os {
    void *ctx;
    u32 (*rd32)(void *, enum obusbc_win, u32 off);
    void (*wr32)(void *, enum obusbc_win, u32 off, u32 v);
    void (*delay_us)(void *, u32 us);
};

#endif
