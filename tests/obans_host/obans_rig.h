// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The rig of the obans host tests: the real mediator (nvme_med*.c) over fake hardware (fake_ans.c) and fake guest RAM, an obans core on top, and a
 * hardware simulator that holds submitted commands until the test completes them (or completes at once). Every register access of the core is an
 * "EL2 exit": the mediator's completion walk runs first, as 's glue does. */
#ifndef OBANS_RIG_H
#define OBANS_RIG_H

#include "dbg_test.h"
#include "fake_ans.h"
#include "nvme_med.h"
#include "obans.h"

#define RAM_BASE 0x800000000ull
#define RAM_SIZE (8u << 20)
#define RESV_BASE (RAM_BASE + 0x600000) /* the EL2 reservation: the mediator's shadow pages */
#define DATA_BASE (RAM_BASE + 0x140000) /* guest data buffers; everything below is the driver's queues, lists and bounce buffer */
#define NSZE_4K 0x1000000ull            /* 64 GiB at 4 KiB */

struct rig_pend {
    bool used;
    u32 hwtag;
    struct nvme_sqe sqe;
};

struct rig {
    struct fake_ans f;
    struct nvme_med_hw hw, fake_hw;
    struct nvme_med_guest g;
    struct nvme_med m;
    struct nvme_med_cfg cfg;
    struct med_range ram_r, resv_r;
    struct obans a;
    struct obans_os os;
    struct obans_mem mem;
    u32 lba_bytes;
    u64 nsze;
    bool hold;   /* the hardware keeps commands until rig_complete */
    bool no_rdy; /* CSTS.RDY reads 0: a controller that never comes up */
    u64 clock, stall_total;
    u32 n_cqdb;                             /* writes of the IO CQ head doorbell */
    void (*on_wr)(struct rig *r, u32 off);  /* optional: runs at the start of every register write, before the mediator sees it */
    struct rig_pend pend[64];
};

extern struct rig R; /* one rig, static: the mediator keeps pointers into it */
extern u8 rig_ram[RAM_SIZE];

void rig_init(struct rig *r, u32 lba_bytes); /* nothing started: the core's obans_start is the test's own call */
int rig_start(struct rig *r);                /* rig_init'd rig: obans_start with the rig's os and mem */
u8 *rig_va(u64 pa);                          /* host pointer of a guest physical address in guest RAM */
u8 rig_disk_byte(u64 off);                   /* the fake disk: byte at a disk byte offset */
void rig_complete(struct rig *r, u32 hwtag, u32 sf); /* the hardware finishes the held command of hwtag: DMA (READ), then a CQE */
u32 rig_held(struct rig *r);                 /* commands the hardware holds */
int rig_pend_by_slot(struct rig *r, u32 n);  /* index of the n-th held command in submit order, -1 */
void rig_disk_check(const u8 *buf, u64 lba, u32 bytes, u32 *bad); /* *bad += bytes that differ from the fake disk */

/* one SCSI request of the core on the rig */
enum obans_rc rig_scsi(struct rig *r, const u8 *cdb, u32 cdb_len, const struct obans_sg *sg, u32 n_sg, u8 *buf_va, u32 bytes, bool data_in, u32 *tag, u8 *st,
                       u8 sense[18]);
u32 rig_poll(struct rig *r, u64 *done); /* obans_poll, a few rounds are not needed: the walk runs on every access */

/* CDB builders */
void cdb_rw10(u8 *c, u8 op, u32 lba, u32 blocks);
void cdb_rw16(u8 *c, u8 op, u64 lba, u32 blocks);

#endif
