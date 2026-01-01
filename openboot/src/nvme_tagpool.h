/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef NVME_TAGPOOL_H
#define NVME_TAGPOOL_H

#include "types.h"

/* Pure: the free list of up to 32 hardware tag slots of one caller (the G2b bench and the vANS mediator, one pool each). Slots leave in the order they
 * were freed (FIFO), so a slot is reused as late as the pool allows and never while live; put() of a slot that is not live is refused, which is
 * how a completion delivered twice is told from a real one. It only changes behaviour below depth 32: at depth == tag count the one free slot is
 * always the one just reaped, so this is an experiment (does slack help?), not a fix for the qd32 duplicate tag; that cause is open. */
struct nvme_tagpool {
    u32 live;
    u8 fifo[32];
    u8 head, count, n;
};
void nvme_tagpool_init(struct nvme_tagpool *p, u32 n);
int nvme_tagpool_get(struct nvme_tagpool *p);       /* a free slot, or -1 when all n are live */
bool nvme_tagpool_put(struct nvme_tagpool *p, u32 slot); /* false: slot out of range or not live (nothing changes) */
int nvme_tagpool_peek(const struct nvme_tagpool *p);     /* the slot the next get() returns, or -1; changes nothing */

#endif
