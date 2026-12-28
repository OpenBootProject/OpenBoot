/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* OBATC_IF: what obatc publishes to obtb (architecture B, doc 21 section 3.2). Opened as a device interface, like OBHPM_IF.
 * Contract: phy_open completes before obtb starts the coprocessor; phy_close is refused while ACIO is on; both are idempotent. */
#ifndef OBATC_IF_H
#define OBATC_IF_H

#include <ntddk.h>
#include <initguid.h>

/* {6f1c2b5e-3a47-4d0e-9b6f-0b0b5d9c0b12} */
DEFINE_GUID(GUID_OBATC_IF, 0x6f1c2b5e, 0x3a47, 0x4d0e, 0x9b, 0x6f, 0x0b, 0x0b, 0x5d, 0x9c, 0x0b, 0x12);

#define IOCTL_OBATC_GET_IF CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)
#define OBATC_IF_VERSION 5u /* 2: port appended; 3: phy_up appended; 4: u3_mux appended; 5: phy_open(USB) brings the direct USB3 lanes up (same layout) */
#define OBATC_IF_VERSION_USB3 5u

enum obatc_phy_mode { OBATC_MODE_OFF = 0, OBATC_MODE_USB = 1, OBATC_MODE_CIO = 2 };

typedef struct _OBATC_IF {
    ULONG version;
    PVOID ctx;
    /* CIO: the PHY power-up, phy_up does the rest; flip is not used. USB (v5, a build with the PHY sequence): the whole way to a SuperSpeed port without a
     * tunnel: PHY power-up, PHY in USB3 mode for plug orientation flip, pipehandler from the dummy PIPE to the PHY; phy_close undoes all of it. A failure
     * leaves the PHY off and the port on the dummy PIPE. */
    NTSTATUS (*phy_open)(PVOID ctx, enum obatc_phy_mode mode, ULONG flip);
    NTSTATUS (*phy_close)(PVOID ctx);
    NTSTATUS (*acio_state)(PVOID ctx, ULONG acio_on); /* obtb tells obatc whether ACIO is running */
    enum obatc_phy_mode (*phy_mode)(PVOID ctx);
    ULONG port; /* receptacle number from _DSD "port-number" (2 or 3); 0 = unknown. obtb picks its ATC by it */
    /* v3: the rest of the CIO bring-up after phy_open(CIO) (tunables, crossbar, lane overrides, PHY CPU boot, reset release); flip = plug
     * orientation 2. NULL in a build without the PHY sequence. obtb calls it after DOMAINS and before EDGE. */
    NTSTATUS (*phy_up)(PVOID ctx, ULONG flip);
    /* v4: the PIPE mux of this port's usb-drd (core/obatc_u3.c): tunnel = 1 switches it to the USB4 tunnel and waits for PIPE ready and
     * the SS root port connection (read only, PORTSC is never written); tunnel = 0 puts back the value read before the switch. NULL in a
     * build without the PHY sequence. obtb calls it after the USB3 tunnel paths and adapter enables, and before their teardown. */
    NTSTATUS (*u3_mux)(PVOID ctx, ULONG tunnel);
} OBATC_IF, *POBATC_IF;

#endif
