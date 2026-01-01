// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Report queue between the poll (producer) and IOCTL_HID_READ_REPORT (consumer). A full queue drops the oldest report:
 * a busy UI must still get the newest keyboard state, which is the one that carries the key-up (Review Focus 2). */
#include <string.h>
#include "obhid.h"

int obhid_queue_push(struct obhid_queue *q, const uint8_t *r, uint32_t len, struct obhid_diag *d)
{
    if (len == 0 || len > OBHID_REPORT_MAX)
        return -1;
    if (q->tail - q->head == OBHID_QUEUE) {
        q->head++;
        d->dropped++;
    }
    uint32_t i = q->tail % OBHID_QUEUE;
    memcpy(q->slot[i], r, len);
    q->len[i] = (uint16_t)len;
    q->tail++;
    return 0;
}

int obhid_queue_pop(struct obhid_queue *q, uint8_t *out, uint32_t cap)
{
    if (q->tail == q->head)
        return 0;
    uint32_t i = q->head % OBHID_QUEUE, len = q->len[i];
    if (cap < len)
        return 0;
    memcpy(out, q->slot[i], len);
    q->head++;
    return (int)len;
}

int obhid_deliver_enter(struct obhid_deliver *d)
{
    if (d->delivering) {
        d->again = 1;
        return 0;
    }
    d->delivering = 1;
    d->again = 0;
    return 1;
}

int obhid_deliver_leave(struct obhid_deliver *d)
{
    if (d->again) {
        d->again = 0;
        return 1;
    }
    d->delivering = 0;
    return 0;
}
