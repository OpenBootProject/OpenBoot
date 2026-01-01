/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* A read of a proxy request's tail that gives up when the debug hold has decided: the hold's 1.5 s + 3 s bound must hold for a host that sends
 * the sync bytes and then stalls, which the blocking iodev_read of the whole request would turn into a hang. */

#ifndef PROXY_READ_H
#define PROXY_READ_H

#include "types.h"

struct proxy_read_ops {
    void (*events)(void *ctx);              /* services the transport (may be NULL) */
    ssize_t (*can_read)(void *ctx);         /* bytes ready to read without blocking */
    ssize_t (*read)(void *ctx, void *buf, size_t len); /* reads at most what can_read reported: never blocks then */
    bool (*stop)(void *ctx);                /* polled while nothing is ready: true = give up (the hold decided) */
    void *ctx;
};

/* Reads len bytes into buf, never blocking: returns how many it got, fewer than len only when stop() said true while waiting for the rest. */
size_t proxy_read_bounded(const struct proxy_read_ops *ops, void *buf, size_t len);

#endif
