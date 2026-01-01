/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef NVME_SERR_H
#define NVME_SERR_H

#include "types.h"

/* Forensics of the SError the mediator absorbs (the cause of that SError is not established). Nothing here prints: the record is filled in the SError
 * handler, published in the `monitor nvme` snapshot and dumped by the FATAL path. Times are CNTPCT ticks in the trace and microseconds in the record. */
#define NVME_SERR_NEVER 0xffffffffu /* a time field: the event did not happen before the SError; a PMGR word: no such device */

/* The register access nvme.c made last, set immediately before it (an async SError is taken later, so this is the newest candidate, not a proof). */
enum nvme_hw_op {
    NVME_HWOP_NONE = 0,
    NVME_HWOP_SQE_TCB = 1,   /* SQ entry and TCB written to the DMA queue memory (no device register yet) */
    NVME_HWOP_SQ_DB = 2,     /* write LINEAR_IOSQ_DB (0x24910) with the hardware tag */
    NVME_HWOP_TCB_INVAL = 3, /* write NVMMU_TCB_INVAL (tag = the CQE cid) */
    NVME_HWOP_TCB_STAT = 4,  /* read NVMMU_TCB_STAT */
    NVME_HWOP_CQ_DB = 5,     /* write the IO CQ head doorbell */
    NVME_HWOP_MBOX = 6       /* the RTKit mailbox of the real ANS (drain) */
};

struct nvme_hw_trace {
    u64 t_init;        /* nvme_init finished */
    u64 t_op;          /* the access `op` was started */
    u64 t_submit;      /* the last SQ doorbell write, and the one before it */
    u64 t_prev_submit;
    u64 t_reap;        /* the last CQE reaped */
    u64 t_drain;       /* the last mailbox drain */
    u32 n_submit, n_reap, n_drain;
    u32 op, tag;
    u32 ps_init[2];    /* PMGR power-state words of the ANS and ANS2 devices right after nvme_init (NVME_SERR_NEVER: not found) */
};

struct nvme_serr_rec {
    u32 valid;         /* 1 once an SError was absorbed; the first one fills it, later ones leave it */
    u32 cpu, crumb, last_real; /* the core, its per-exit breadcrumb, the last real ANS access of any core (nvme_med crumb format) */
    u32 op, tag;       /* nvme_hw_op in flight and its tag */
    u32 n_submit, n_reap, n_drain; /* hardware doorbells, reaped CQEs and mailbox drains before the SError (n_submit - 1 = the guest IO the SError hit) */
    u32 us_op, us_submit, us_prev_submit, us_reap, us_drain, us_init; /* microseconds from that event to the SError */
    u32 ps_init[2], ps_now[2]; /* PMGR words at the end of nvme_init and at the SError: bit 8 was power-gated, bit 9 was clock-gated, bits 7:4 actual state, bit 28 auto */
};

/* Pure (host-tested): the microsecond ages of the trace's events at now_ticks. A zero stamp is NVME_SERR_NEVER; a stamp after now reads 0; a value
 * that does not fit saturates at NVME_SERR_NEVER - 1. ticks_per_us 0 is taken as 1. */
void nvme_serr_rec_build(struct nvme_serr_rec *r, const struct nvme_hw_trace *t, u64 now_ticks, u64 ticks_per_us, const u32 ps_now[2]);

#endif
