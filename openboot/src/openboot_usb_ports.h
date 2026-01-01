/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef OPENBOOT_USB_PORTS_H
#define OPENBOOT_USB_PORTS_H

#include <stddef.h>
#include <stdint.h>

/* The USB host ports of the raw EL2 stack. Only usb-drd1 (lower left) and usb-drd2 (right) are
 * host ports; usb-drd0 is the debug port, owned by the debug core in device mode, and has no
 * entry here: neither it, its DART dart-usb0 nor atc-phy0 is ever touched by the host stack. */

/* The stream the host DART recipe programs (TCR/TTBR +4, enable bit 1). The ADT mapper node of
 * the port must be this SID. */
#define OPENBOOT_USB_DART_SID 1

/* One PMGR device of a port's power chain, with its PS register. */
struct openboot_usb_pmgr_step {
    const char *name;
    uint32_t id;
    uint64_t ps;
};

/* One dart-tunables-instance record: reg = (reg & ~mask) | value. */
struct openboot_usb_dart_tunable {
    uint32_t offset;
    uint32_t mask;
    uint32_t value;
};

struct openboot_usb_port {
    uint32_t drd;         /* N of usb-drdN, atc-phyN, dart-usbN */
    uint32_t guarded;     /* run the K49 steps below before any register is written */
    uint64_t drd_base;    /* usb-drdN reg[0]: DWC3 core and tunables */
    uint64_t config_base; /* usb-drdN reg[1] */
    uint64_t pipe_base;   /* usb-drdN reg[3]: AUSBC pipe handler */
    uint64_t power_base;  /* usb-drdN reg[5] */
    uint64_t dart_base;   /* dart-usbN reg[1]: the DART block the host programs */
    uint64_t phy_base;    /* atc-phyN reg[0]: USB2 PHY */
    const struct openboot_usb_pmgr_step *chain; /* PS-bearing devices, parent first */
    uint32_t chain_count;
    const struct openboot_usb_dart_tunable *tunables;
    uint32_t tunable_count;
};

#define OPENBOOT_USB_PORT_COUNT 2

extern const struct openboot_usb_port openboot_usb_ports[OPENBOOT_USB_PORT_COUNT];

/* The host port for usb-drd<drd>, or NULL (usb-drd0 and anything unknown are never host ports). */
const struct openboot_usb_port *openboot_usb_port_find(uint32_t drd);

/* What the ADT shows around dart-usbN, filled by the caller. */
struct openboot_usb_dart_probe {
    int32_t children;              /* child nodes of dart-usbN */
    const char *child_name;        /* name of the first child, NULL if none */
    int has_reg;                   /* the child has a u32 reg (its SID) */
    uint32_t reg;
    int has_phandle;               /* the child has AAPL,phandle */
    uint32_t phandle;
    int has_iommu_parent;          /* usb-drdN has iommu-parent */
    uint32_t iommu_parent;
};

enum {
    OPENBOOT_USB_DART_OK = 0,
    OPENBOOT_USB_DART_NO_CHILD = -1,
    OPENBOOT_USB_DART_MANY_CHILDREN = -2,
    OPENBOOT_USB_DART_NOT_MAPPER = -3,
    OPENBOOT_USB_DART_BAD_SID = -4,
    OPENBOOT_USB_DART_BAD_IOMMU = -5,
};

/* dart-usbN is safe to program SID OPENBOOT_USB_DART_SID on when it shows exactly one child, a
 * "mapper-*" node whose reg is that SID and whose phandle is usb-drdN's iommu-parent. */
int openboot_usb_dart_check(const struct openboot_usb_dart_probe *probe);
const char *openboot_usb_dart_reason(int result);

#endif
