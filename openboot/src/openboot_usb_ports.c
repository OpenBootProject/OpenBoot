/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "openboot_usb_ports.h"

/* The bases are the usb-drd reg[] index table of XDCIARM 14.1 (drd1 works on them) and
 * dart-usbN reg[1] (T8110DART 11d.4); drd2 sits at its own 0x382... region with the same indices.
 * drd0 (0x2a2...) is the debug port and is deliberately absent. */

/* DART tunables, identical on dart-usb0/1/2 (dart-tunables-instance-0). The drd1 recipe
 * runs without them and translates; drd2 replays them. */
static const struct openboot_usb_dart_tunable dart_tunables[] = {
    {0x20c, 0x80000121, 0x80000121}, {0x220, 0x0f0f, 0x0f0f},         {0x224, 0xffff, 0x0909},
    {0x300, 0x1f31, 0x0001},         {0x308, 0x3ffffffc, 0x10000000}, {0x310, 0x3ffffffc, 0x3ffffffc},
};

/* ATC2 chain, parent first as usb_phy_bringup() enables atc-phy2, then usb-drd2:
 * atc-phy2's gates (ATC2_USB_AON, ATC2_COMMON, ATC2_PHYMXWRAP), then ATC2_USB; the DART gate
 * 0x24b (ATC2_USB_DART) has no PS of its own and hangs under 0x10b. */
static const struct openboot_usb_pmgr_step atc2_chain[] = {
    {"ATC2_USB_AON", 0x10a, 0x288300178ULL},
    {"ATC2_COMMON", 0x03d, 0x280600238ULL},
    {"ATC2_PHYMXWRAP", 0x10c, 0x288300188ULL},
    {"ATC2_USB", 0x10b, 0x288300180ULL},
};

const struct openboot_usb_port openboot_usb_ports[OPENBOOT_USB_PORT_COUNT] = {
    /* usb-drd1, lower left: the proven sequence. usb_init() powers it (ATC1_USB 0x108, PS
     * 0x288300168) and no extra step runs, so no chain or tunables here. */
    {
        .drd = 1,
        .guarded = 0,
        .drd_base = 0x2aa280000ULL,
        .config_base = 0x2aa200000ULL,
        .pipe_base = 0x2aaa84000ULL,
        .power_base = 0x2aaa80000ULL,
        .dart_base = 0x2aaf80000ULL,
        .phy_base = 0x2aaa90000ULL,
    },
    /* usb-drd2, right: a straight base swap of the drd1 sequence plus the guarded steps. */
    {
        .drd = 2,
        .guarded = 1,
        .drd_base = 0x382280000ULL,
        .config_base = 0x382200000ULL,
        .pipe_base = 0x382a84000ULL,
        .power_base = 0x382a80000ULL,
        .dart_base = 0x382f80000ULL,
        .phy_base = 0x382a90000ULL,
        .chain = atc2_chain,
        .chain_count = sizeof(atc2_chain) / sizeof(atc2_chain[0]),
        .tunables = dart_tunables,
        .tunable_count = sizeof(dart_tunables) / sizeof(dart_tunables[0]),
    },
};

const struct openboot_usb_port *openboot_usb_port_find(uint32_t drd)
{
    for (uint32_t i = 0; i < OPENBOOT_USB_PORT_COUNT; i++)
        if (openboot_usb_ports[i].drd == drd)
            return &openboot_usb_ports[i];
    return 0;
}

static int has_prefix(const char *name, const char *prefix)
{
    if (!name)
        return 0;
    while (*prefix)
        if (*name++ != *prefix++)
            return 0;
    return 1;
}

int openboot_usb_dart_check(const struct openboot_usb_dart_probe *probe)
{
    if (probe->children < 1)
        return OPENBOOT_USB_DART_NO_CHILD;
    if (probe->children > 1)
        return OPENBOOT_USB_DART_MANY_CHILDREN;
    if (!has_prefix(probe->child_name, "mapper-"))
        return OPENBOOT_USB_DART_NOT_MAPPER;
    if (!probe->has_reg || probe->reg != OPENBOOT_USB_DART_SID)
        return OPENBOOT_USB_DART_BAD_SID;
    if (!probe->has_phandle || !probe->has_iommu_parent || probe->phandle != probe->iommu_parent)
        return OPENBOOT_USB_DART_BAD_IOMMU;
    return OPENBOOT_USB_DART_OK;
}

const char *openboot_usb_dart_reason(int result)
{
    switch (result) {
        case OPENBOOT_USB_DART_OK: return "one mapper child, SID and iommu-parent match";
        case OPENBOOT_USB_DART_NO_CHILD: return "no mapper child";
        case OPENBOOT_USB_DART_MANY_CHILDREN: return "more than one child";
        case OPENBOOT_USB_DART_NOT_MAPPER: return "child is not a mapper-* node";
        case OPENBOOT_USB_DART_BAD_SID: return "mapper reg is not the recipe SID";
        case OPENBOOT_USB_DART_BAD_IOMMU: return "mapper phandle is not usb-drd iommu-parent";
        default: return "unknown";
    }
}
