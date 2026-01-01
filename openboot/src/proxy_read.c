/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "proxy_read.h"

size_t proxy_read_bounded(const struct proxy_read_ops *ops, void *buf, size_t len)
{
    u8 *p = buf;
    size_t got = 0;

    while (got < len) {
        ssize_t avail;

        if (ops->events)
            ops->events(ops->ctx);
        avail = ops->can_read(ops->ctx);
        if (avail > 0) {
            size_t n = (size_t)avail < len - got ? (size_t)avail : len - got;
            ssize_t r = ops->read(ops->ctx, p + got, n);

            if (r <= 0)
                break;
            got += (size_t)r;
        } else if (ops->stop(ops->ctx)) {
            break;
        }
    }
    return got;
}
