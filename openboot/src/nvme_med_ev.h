/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The mediator's event ring (stall forensics): one record per submit, reap, post, hold, guest doorbell, refused guest write, reset and death. The ring is frozen 96 records
 * after the first anomaly (an error completion from the hardware, a late/unowned completion, a refused guest write, a second reset, death), so `monitor nvme trace` shows what led
 * to it and what followed. Plain data, shared by the mediator, the S1 snapshot and the monitor. */
#ifndef NVME_MED_EV_H
#define NVME_MED_EV_H

#include "types.h"

#define MED_EV_N 512u
#define MED_EV_AFTER 96u

enum med_ev_kind {
    EV_SUB = 1,    /* guest doorbell accepted and sent: t guest slot, hw hardware slot, n in flight, a slba low, b bytes */
    EV_REAP = 2,   /* hardware completion: t, hw, n in flight, a status field (sf), b dw0 */
    EV_LATE = 3,   /* hardware completion nobody owns: hw tag (raw cid in b), a reason 1 range 2 pool 3 orphan 4 slot not in flight, c orphan mask */
    EV_POST = 4,   /* CQE written to the guest CQ: t, a tail after, b head, n sf!=0 */
    EV_HOLD = 5,   /* completion held, guest CQ full: t, a tail, b head */
    EV_DBCQ = 6,   /* guest IO CQ head doorbell: a head written, b tail, n 1 accepted 0 refused, hw done_mask popcount */
    EV_IGN = 7,    /* guest write nothing took: a offset, b value, t reason 1 size/align 2 register refused, hw csts low byte, n queue flags */
    EV_RESET = 8,  /* vANS reset: a mask of sent commands orphaned, b inflight */
    EV_DEAD = 9,   /* nvme_med_dead: a why (1 tick: RTKit down, 2 system off, 3 SError, 4 prepare, 5 write orphaned by a guest reset not answered in 100 ms, 6 orphan unanswered for CAP.TO), b inflight */
    EV_SPI = 10,   /* SPI 97 line changed: a up, b tail << 16 | head */
    EV_DEFER = 11, /* doorbell parked, no hardware slot: t */
    EV_SQBAD = 12, /* guest SQ doorbell refused or bad: t tag, a reason 1 not ready/CFS/queues off 2 bad tag, hw csts low byte */
};

struct med_ev {
    u32 us; /* microseconds, low 32 bits of the mediator clock */
    u8 kind, t, hw, n;
    u32 a, b;
    u32 c; /* src | cpu << 8: 1 exit poll, 2 WFI spin, 3 guest trap, 4 system off; low byte of c in EV_LATE: reason's companion is the orphan mask (c) */
};

#endif
