/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef OPENBOOT_USB_MANAGER_H
#define OPENBOOT_USB_MANAGER_H

#include <stdbool.h>

#include "openboot_boot_media.h"

enum openboot_usb_state {
    OPENBOOT_USB_ABSENT,
    OPENBOOT_USB_ENUMERATE,
    OPENBOOT_USB_DISCOVER,
    OPENBOOT_USB_READY,
    OPENBOOT_USB_ERROR,
};

/* What init() returns when the port finishes its init by itself over the next ticks: the manager stays in ABSENT and
 * asks again once the port has set 'initialized'. 0 is done, negative is an error. */
#define OPENBOOT_USB_INIT_PENDING 1

struct openboot_usb_manager_ops {
    uint32_t (*connected)(void *context);
    int (*init)(void *context);
    int (*enumerate)(void *context);
    int (*discover)(void *context, struct openboot_media_description *description);
    void (*entry)(void *context, int enabled, const struct openboot_media_description *description);
};

struct openboot_usb_manager {
    const struct openboot_usb_manager_ops *ops;
    void *context;
    uint32_t state;
    uint32_t next_retry_ms;
    uint32_t initialized;
};

void openboot_usb_manager_init(struct openboot_usb_manager *manager,
                               const struct openboot_usb_manager_ops *ops, void *context);
void openboot_usb_manager_tick(struct openboot_usb_manager *manager, uint32_t now_ms);
void openboot_usb_start(void);
void openboot_usb_tick(uint32_t now_ms);
/* usb-drd2 starts by itself 3 s after openboot_usb_start(); these two monitor commands (main core) run it by hand for debugging. */
int openboot_usb2_start(void);
int openboot_usb2_tick(void);
/* For the sideload gate (sideload_gate.h): no port is in a bring-up or between a plug and its boot-media verdict; *state is where drd2 ended
 * ("boot media ready", "no device", "skipped", "parked", "failed", "device error", or the bring-up it is in). */
bool openboot_usb_settled(const char **state);
/* A bring-up runs from the tick now (drd2's automatic one or the init after a plug). */
bool openboot_usb_bringup_running(void);

#endif
