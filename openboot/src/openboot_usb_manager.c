/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "openboot_usb_manager.h"

#define USB_RETRY_MS 1000

void openboot_usb_manager_init(struct openboot_usb_manager *manager,
                               const struct openboot_usb_manager_ops *ops, void *context)
{
    manager->ops = ops;
    manager->context = context;
    manager->state = OPENBOOT_USB_ABSENT;
    manager->next_retry_ms = 0;
    manager->initialized = 0;
}

static void absent(struct openboot_usb_manager *manager, uint32_t now_ms)
{
    if (manager->state != OPENBOOT_USB_ABSENT)
        manager->ops->entry(manager->context, 0, 0);
    manager->state = OPENBOOT_USB_ABSENT;
    manager->initialized = 0;
    manager->next_retry_ms = now_ms + USB_RETRY_MS;
}

void openboot_usb_manager_tick(struct openboot_usb_manager *manager, uint32_t now_ms)
{
    if (!manager->ops->connected(manager->context)) {
        absent(manager, now_ms);
        return;
    }
    if ((int32_t)(now_ms - manager->next_retry_ms) < 0)
        return;
    switch (manager->state) {
        case OPENBOOT_USB_ABSENT:
            if (!manager->initialized) {
                int result = manager->ops->init(manager->context);
                if (result == OPENBOOT_USB_INIT_PENDING)
                    return;
                manager->initialized = 1;
                if (result) {
                    manager->state = OPENBOOT_USB_ERROR;
                    manager->next_retry_ms = now_ms + USB_RETRY_MS;
                    return;
                }
            }
            manager->state = OPENBOOT_USB_ENUMERATE;
            manager->next_retry_ms = now_ms;
            return;
        case OPENBOOT_USB_ENUMERATE:
            if (manager->ops->enumerate(manager->context)) {
                manager->state = OPENBOOT_USB_ERROR;
                manager->next_retry_ms = now_ms + USB_RETRY_MS;
                return;
            }
            manager->state = OPENBOOT_USB_DISCOVER;
            manager->next_retry_ms = now_ms;
            return;
        case OPENBOOT_USB_DISCOVER: {
            struct openboot_media_description description;
            if (manager->ops->discover(manager->context, &description)) {
                manager->state = OPENBOOT_USB_ERROR;
                manager->next_retry_ms = now_ms + USB_RETRY_MS;
                return;
            }
            manager->state = OPENBOOT_USB_READY;
            manager->ops->entry(manager->context, 1, &description);
            return;
        }
        case OPENBOOT_USB_READY:
            return;
        case OPENBOOT_USB_ERROR:
            manager->state = OPENBOOT_USB_ENUMERATE;
            manager->next_retry_ms = now_ms;
            return;
        default:
            manager->state = OPENBOOT_USB_ERROR;
            manager->next_retry_ms = now_ms + USB_RETRY_MS;
            return;
    }
}
