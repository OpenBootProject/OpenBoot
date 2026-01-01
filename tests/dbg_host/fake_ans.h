// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Fake hardware ops and fake guest RAM for the mediator host tests (nvme_med*). The hardware side only records its calls; a test
 * that expects "the hardware saw nothing" checks hw_calls. */
#ifndef FAKE_ANS_H
#define FAKE_ANS_H

#include "types.h"
#include "nvme_med.h"
#include "nvme.h"

struct fake_ans;

struct fake_ans {
    u32 hw_calls;                      /* submit + reap calls */
    u32 gread, gwrite;                 /* guest accessor calls */
    u32 spi_calls;
    bool spi_level;
    u32 n_submit;                      /* submit calls and the last one */
    u32 refuse_next;                   /* the next this many submits return false and record nothing (the hardware op refused the command) */
    u32 last_tag, last_bytes;
    bool last_dev;
    struct nvme_sqe last_sqe;
    struct nvme_sqe sub[16];           /* the first 16 submitted commands, in order */
    struct nvme_cqe cq[64];            /* completions the hardware has "finished": reap pops them in order (fake_ans_complete pushes) */
    u32 cq_head, cq_n;
    void (*after_read)(struct fake_ans *f, u64 pa, u32 len); /* a guest that changes its memory right after EL2 read it (TOCTOU tests) */
    u64 ram_base;                      /* guest RAM: [ram_base, ram_base + ram_size) backed by ram */
    u64 ram_size;
    u8 *ram;
};

/* ram is host memory of ram_size bytes standing for guest physical [ram_base, ram_base + ram_size). */
void fake_ans_init(struct fake_ans *f, u8 *ram, u64 ram_base, u64 ram_size);
/* the hardware finished hardware tag cid: a CQE with dw0 and status field sf (bits 15:1 of the CQE status word) waits for the next reap; false if the 64-slot queue is full */
bool fake_ans_complete(struct fake_ans *f, u32 cid, u32 dw0, u32 sf);
void fake_ans_ops(struct fake_ans *f, struct nvme_med_hw *hw, struct nvme_med_guest *g);

/* A fake NVMMU register page for nvme_tcb_inval: a write to 0x28118 is an invalidation of that tag, a read of 0x28120 (the Linux apple-nvme
 * TCB_STAT) is 1 while the invalidation was refused (tag >= 64, the TCB array size) and 0 when it took. Every other offset reads 0 and is
 * counted in other, so a driver that reads a different register sees an idle NVMMU. log keeps the access order: 'W' tag, 'R' offset. */
struct fake_nvmmu {
    u32 last_tag;
    u32 other;
    u32 n;
    struct { char op; u32 v; } log[8];
};
void fake_nvmmu_io(struct fake_nvmmu *n, struct nvme_reg_io *io);

#endif
