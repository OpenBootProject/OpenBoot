// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "openboot_usb_manager.h"

#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "CHECK failed at %d: %s\n", __LINE__, #x); return 1; } } while (0)

static uint32_t present;
static int init_result, enumerate_result, discover_result;
static unsigned init_calls, enumerate_calls, discover_calls, enabled_calls;
static int enabled;

static uint32_t connected(void *context) { (void)context; return present; }
static int init(void *context) { (void)context; init_calls++; return init_result; }
static int enumerate(void *context) { (void)context; enumerate_calls++; return enumerate_result; }
static int discover(void *context, struct openboot_media_description *description)
{
    (void)context;
    discover_calls++;
    if (!discover_result) {
        strcpy(description->volume, "TESTVOLUME");
        strcpy(description->fs, "UDF");
        strcpy(description->layout, "raw ISO");
        strcpy(description->payload, "AArch64 BOOTAA64.EFI");
    }
    return discover_result;
}
static void entry(void *context, int enable, const struct openboot_media_description *description)
{
    (void)context;
    enabled = enable;
    enabled_calls++;
    if (enable > 0 && (!description || strcmp(description->volume, "TESTVOLUME")))
        enabled = -2;
}

int main(void)
{
    struct openboot_usb_manager manager;
    struct openboot_usb_manager_ops ops = {connected, init, enumerate, discover, entry};
    openboot_usb_manager_init(&manager, &ops, 0);
    present = 0;
    openboot_usb_manager_tick(&manager, 0);
    CHECK(manager.state == OPENBOOT_USB_ABSENT && !init_calls);

    present = 1;
    openboot_usb_manager_tick(&manager, 1000);
    CHECK(init_calls == 1 && manager.state == OPENBOOT_USB_ENUMERATE);
    openboot_usb_manager_tick(&manager, 1001);
    CHECK(enumerate_calls == 1 && manager.state == OPENBOOT_USB_DISCOVER);
    openboot_usb_manager_tick(&manager, 1002);
    CHECK(discover_calls == 1 && manager.state == OPENBOOT_USB_READY && enabled == 1);

    present = 0;
    openboot_usb_manager_tick(&manager, 1003);
    CHECK(manager.state == OPENBOOT_USB_ABSENT && enabled == 0);
    present = 1;
    openboot_usb_manager_tick(&manager, 2004);
    CHECK(init_calls == 2 && manager.state == OPENBOOT_USB_ENUMERATE);

    enumerate_result = -1;
    openboot_usb_manager_tick(&manager, 2005);
    CHECK(manager.state == OPENBOOT_USB_ERROR);
    openboot_usb_manager_tick(&manager, 2006);
    CHECK(enumerate_calls == 2);
    openboot_usb_manager_tick(&manager, 3004);
    CHECK(enumerate_calls == 2);
    openboot_usb_manager_tick(&manager, 3005);
    CHECK(enumerate_calls == 2 && manager.state == OPENBOOT_USB_ENUMERATE);
    enumerate_result = 0;
    openboot_usb_manager_tick(&manager, 3006);
    CHECK(enumerate_calls == 3 && manager.state == OPENBOOT_USB_DISCOVER);

    openboot_usb_manager_tick(&manager, 3007);
    CHECK(manager.state == OPENBOOT_USB_READY && enabled == 1);
    present = 0;
    openboot_usb_manager_tick(&manager, 3008);
    CHECK(enabled == 0 && enabled_calls >= 3);

    present = 1;
    init_result = -1;
    openboot_usb_manager_tick(&manager, 4008);
    CHECK(manager.state == OPENBOOT_USB_ERROR);
    openboot_usb_manager_tick(&manager, 4009);
    CHECK(init_calls == 3);
    openboot_usb_manager_tick(&manager, 5008);
    CHECK(init_calls == 3 && manager.state == OPENBOOT_USB_ENUMERATE);
    openboot_usb_manager_tick(&manager, 5009);
    CHECK(init_calls == 3 && manager.state == OPENBOOT_USB_DISCOVER);

    /* init pending: a port that finishes its init by itself keeps the manager in ABSENT until it sets 'initialized' */
    present = 0;
    openboot_usb_manager_tick(&manager, 5010);
    CHECK(manager.state == OPENBOOT_USB_ABSENT && !manager.initialized);
    present = 1;
    init_result = OPENBOOT_USB_INIT_PENDING;
    openboot_usb_manager_tick(&manager, 6010);
    CHECK(init_calls == 4 && manager.state == OPENBOOT_USB_ABSENT && !manager.initialized);
    openboot_usb_manager_tick(&manager, 6011);
    CHECK(init_calls == 5 && manager.state == OPENBOOT_USB_ABSENT && !manager.initialized);
    manager.initialized = 1; /* the port is done */
    openboot_usb_manager_tick(&manager, 6012);
    CHECK(init_calls == 5 && manager.state == OPENBOOT_USB_ENUMERATE);
    puts("USB manager hotplug/backoff tests passed");
    return 0;
}
