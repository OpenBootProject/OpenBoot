/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef IODEV_H
#define IODEV_H

#include "types.h"
#include "utils.h"

#define USB_IODEV_COUNT 8

// enum must be kept in sync with IODEV in m1n1/proxyclient/m1n1/proxy.py; IODEV_USB_VUART keeps its number, nothing registers it
typedef enum _iodev_id_t {
    IODEV_UART,
    IODEV_DOCKCHANNEL_UART,
    IODEV_FB,
    IODEV_USB_VUART,
    IODEV_USB0,
    IODEV_MAX = IODEV_USB0 + USB_IODEV_COUNT,
    IODEV_LOG = IODEV_MAX, // hidden log buffer iodev
    IODEV_NUM,
} iodev_id_t;

typedef enum _iodev_usage_t {
    USAGE_CONSOLE = BIT(0),
    USAGE_UARTPROXY = BIT(1),
} iodev_usage_t;

struct iodev_ops {
    ssize_t (*can_read)(void *opaque);
    bool (*can_write)(void *opaque);
    ssize_t (*read)(void *opaque, void *buf, size_t length);
    ssize_t (*write)(void *opaque, const void *buf, size_t length);
    ssize_t (*queue)(void *opaque, const void *buf, size_t length);
    void (*flush)(void *opaque);
    void (*handle_events)(void *opaque);
};

struct iodev {
    const struct iodev_ops *ops;

    spinlock_t lock;
    iodev_usage_t usage;
    void *opaque;
};

void iodev_register_device(iodev_id_t id, struct iodev *dev);
struct iodev *iodev_unregister_device(iodev_id_t id);

ssize_t iodev_can_read(iodev_id_t id);
bool iodev_can_write(iodev_id_t id);
ssize_t iodev_read(iodev_id_t id, void *buf, size_t length);
ssize_t iodev_write(iodev_id_t id, const void *buf, size_t length);
ssize_t iodev_queue(iodev_id_t id, const void *buf, size_t length);
void iodev_flush(iodev_id_t id);
void iodev_handle_events(iodev_id_t id);
void iodev_lock(iodev_id_t id);
void iodev_unlock(iodev_id_t id);

void iodev_console_write(const void *buf, size_t length);
/* The console lock for a writer that must not wait (the EL2 tick): one attempt, true when taken (release with iodev_console_unlock), false when another core holds it or the MMU is off. */
bool iodev_console_trylock(void);
void iodev_console_unlock(void);
/* TICK_NOTES_RING=1 images only. Between iodev_console_trylock and iodev_console_unlock, by the core that holds the lock: while on, console lines go to the log ring (lifeline_log_write)
 * and to no device. The serial port takes 87 us a character (115200 baud) and is polled, so a line of 160 characters holds its core for 14 ms. */
void iodev_console_ring_only(bool on);
void iodev_console_kick(void);
void iodev_console_flush(void);

iodev_usage_t iodev_get_usage(iodev_id_t id);
void iodev_set_usage(iodev_id_t id, iodev_usage_t usage);
void *iodev_get_opaque(iodev_id_t id);

void iodev_reset_rp(iodev_id_t id);

#endif
