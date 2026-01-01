// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "dbg/dbg_region.h"
#include "openboot_usb_ports.h"

#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "CHECK failed at %d: %s\n", __LINE__, #x); return 1; } } while (0)

/* usb-drd0, the debug port. Its blocks (and dart-usb0 and atc-phy0) live in 0x2a2... */
#define DEBUG_PORT DBG_PORT_DEFAULT
#define DEBUG_REGION 0x2a2000000ULL

static uint64_t region(uint64_t base) { return base & ~0xffffffULL; }

static int bases_in_one_region(const struct openboot_usb_port *p)
{
    uint64_t r = region(p->drd_base);
    return region(p->config_base) == r && region(p->pipe_base) == r && region(p->power_base) == r &&
           region(p->dart_base) == r && region(p->phy_base) == r;
}

static int touches_debug_port(const struct openboot_usb_port *p)
{
    return p->drd == DEBUG_PORT || region(p->drd_base) == DEBUG_REGION ||
           region(p->config_base) == DEBUG_REGION || region(p->pipe_base) == DEBUG_REGION ||
           region(p->power_base) == DEBUG_REGION || region(p->dart_base) == DEBUG_REGION ||
           region(p->phy_base) == DEBUG_REGION;
}

static struct openboot_usb_dart_probe good(void)
{
    struct openboot_usb_dart_probe probe = {
        .children = 1, .child_name = "mapper-usb2", .has_reg = 1, .reg = 1,
        .has_phandle = 1, .phandle = 0x2ae, .has_iommu_parent = 1, .iommu_parent = 0x2ae,
    };
    return probe;
}

int main(void)
{
    /* port selection: usb-drd1 and usb-drd2 only, never the debug port */
    CHECK(DEBUG_PORT == 0);
    CHECK(OPENBOOT_USB_PORT_COUNT == 2);
    CHECK(openboot_usb_port_find(DEBUG_PORT) == NULL);
    CHECK(openboot_usb_port_find(3) == NULL);
    CHECK(openboot_usb_port_find(0xffffffffU) == NULL);
    const struct openboot_usb_port *drd1 = openboot_usb_port_find(1);
    const struct openboot_usb_port *drd2 = openboot_usb_port_find(2);
    CHECK(drd1 && drd2 && drd1 != drd2);
    CHECK(drd1 == &openboot_usb_ports[0] && drd2 == &openboot_usb_ports[1]);
    for (unsigned i = 0; i < OPENBOOT_USB_PORT_COUNT; i++) {
        const struct openboot_usb_port *p = &openboot_usb_ports[i];
        CHECK(!touches_debug_port(p));
        CHECK(bases_in_one_region(p));
        for (unsigned j = i + 1; j < OPENBOOT_USB_PORT_COUNT; j++) {
            const struct openboot_usb_port *q = &openboot_usb_ports[j];
            CHECK(region(p->drd_base) != region(q->drd_base));
            CHECK(p->drd != q->drd);
        }
    }

    /* usb-drd1: the proven values, unchanged, no extra steps */
    CHECK(drd1->drd_base == 0x2aa280000ULL && drd1->config_base == 0x2aa200000ULL);
    CHECK(drd1->pipe_base == 0x2aaa84000ULL && drd1->power_base == 0x2aaa80000ULL);
    CHECK(drd1->dart_base == 0x2aaf80000ULL && drd1->phy_base == 0x2aaa90000ULL);
    CHECK(!drd1->guarded && !drd1->chain && !drd1->chain_count);
    CHECK(!drd1->tunables && !drd1->tunable_count);

    /* usb-drd2: the K49 table */
    CHECK(drd2->drd_base == 0x382280000ULL && drd2->config_base == 0x382200000ULL);
    CHECK(drd2->pipe_base == 0x382a84000ULL && drd2->power_base == 0x382a80000ULL);
    CHECK(drd2->dart_base == 0x382f80000ULL && drd2->phy_base == 0x382a90000ULL);
    CHECK(drd2->guarded);

    /* the same offsets from the base as drd1: a straight base swap */
    CHECK(drd2->drd_base - drd2->config_base == drd1->drd_base - drd1->config_base);
    CHECK(drd2->pipe_base - drd2->config_base == drd1->pipe_base - drd1->config_base);
    CHECK(drd2->power_base - drd2->config_base == drd1->power_base - drd1->config_base);
    CHECK(drd2->dart_base - drd2->config_base == drd1->dart_base - drd1->config_base);
    CHECK(drd2->phy_base - drd2->config_base == drd1->phy_base - drd1->config_base);

    /* ATC2 chain, parent first: PHY gates, then ATC2_USB */
    CHECK(drd2->chain && drd2->chain_count == 4);
    CHECK(drd2->chain[0].id == 0x10a && drd2->chain[0].ps == 0x288300178ULL);
    CHECK(drd2->chain[1].id == 0x03d && drd2->chain[1].ps == 0x280600238ULL);
    CHECK(drd2->chain[2].id == 0x10c && drd2->chain[2].ps == 0x288300188ULL);
    CHECK(drd2->chain[3].id == 0x10b && drd2->chain[3].ps == 0x288300180ULL);
    CHECK(!strcmp(drd2->chain[3].name, "ATC2_USB"));

    /* the six DART tunables of K49, each value inside its mask */
    static const uint32_t offsets[] = {0x20c, 0x220, 0x224, 0x300, 0x308, 0x310};
    static const uint32_t values[] = {0x80000121, 0x0f0f, 0x0909, 0x0001, 0x10000000, 0x3ffffffc};
    CHECK(drd2->tunables && drd2->tunable_count == 6);
    for (unsigned i = 0; i < 6; i++) {
        CHECK(drd2->tunables[i].offset == offsets[i]);
        CHECK(drd2->tunables[i].value == values[i]);
        CHECK((drd2->tunables[i].value & ~drd2->tunables[i].mask) == 0);
    }

    /* dart-usbN gate: exactly one mapper child, SID 1, the phandle usb-drdN points at */
    struct openboot_usb_dart_probe probe = good();
    CHECK(openboot_usb_dart_check(&probe) == OPENBOOT_USB_DART_OK);
    probe = good();
    probe.children = 0;
    probe.child_name = NULL;
    CHECK(openboot_usb_dart_check(&probe) == OPENBOOT_USB_DART_NO_CHILD);
    probe = good();
    probe.children = -1;
    CHECK(openboot_usb_dart_check(&probe) == OPENBOOT_USB_DART_NO_CHILD);
    probe = good();
    probe.children = 2;
    CHECK(openboot_usb_dart_check(&probe) == OPENBOOT_USB_DART_MANY_CHILDREN);
    probe = good();
    probe.child_name = "sid-usb2";
    CHECK(openboot_usb_dart_check(&probe) == OPENBOOT_USB_DART_NOT_MAPPER);
    probe = good();
    probe.child_name = NULL;
    CHECK(openboot_usb_dart_check(&probe) == OPENBOOT_USB_DART_NOT_MAPPER);
    probe = good();
    probe.reg = 0;
    CHECK(openboot_usb_dart_check(&probe) == OPENBOOT_USB_DART_BAD_SID);
    probe = good();
    probe.has_reg = 0;
    CHECK(openboot_usb_dart_check(&probe) == OPENBOOT_USB_DART_BAD_SID);
    probe = good();
    probe.iommu_parent = 0x2af;
    CHECK(openboot_usb_dart_check(&probe) == OPENBOOT_USB_DART_BAD_IOMMU);
    probe = good();
    probe.has_iommu_parent = 0;
    CHECK(openboot_usb_dart_check(&probe) == OPENBOOT_USB_DART_BAD_IOMMU);
    probe = good();
    probe.has_phandle = 0;
    CHECK(openboot_usb_dart_check(&probe) == OPENBOOT_USB_DART_BAD_IOMMU);

    static const int results[] = {
        OPENBOOT_USB_DART_OK, OPENBOOT_USB_DART_NO_CHILD, OPENBOOT_USB_DART_MANY_CHILDREN,
        OPENBOOT_USB_DART_NOT_MAPPER, OPENBOOT_USB_DART_BAD_SID, OPENBOOT_USB_DART_BAD_IOMMU,
    };
    for (unsigned i = 0; i < 6; i++) {
        CHECK(strcmp(openboot_usb_dart_reason(results[i]), "unknown"));
        for (unsigned j = i + 1; j < 6; j++)
            CHECK(strcmp(openboot_usb_dart_reason(results[i]), openboot_usb_dart_reason(results[j])));
    }
    puts("USB host port table tests passed");
    return 0;
}
