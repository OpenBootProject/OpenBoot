/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* SMC engine transport over the raw ASC mailbox: no RTKit, no ASC page, never waits. The glue (BS-4) binds the register
 * table to MMIO; the host tests bind it to fake_mbox. Pure: types.h, smc_engine.h and this header only, no clock, no MMIO,
 * no printf, no store helper of its own.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a
 * native Windows driver.
 *
 * Sends only on endpoints 0x00 and 0x20 (a post for any other endpoint is refused, nothing touched). Receive hands endpoint
 * 0x20 messages to the engine and counts and drops every other endpoint's message unanswered (D 21.3 item 3), at most
 * SMC_MBOX_SKIP_MAX per try_recv so one call is bounded.
 *
 * Mailbox (PROVEN F-S6): PA 0x28c608000 = /arm-io/smc reg[0] (the ASC base) + 0x8000 (asc.c:53). Send: SEND0 = message, then
 * SEND1 = endpoint. Receive: RECV0 then RECV1, endpoint = RECV1 & 0xff (asc.c:94-96, :125-127; ui_mtp_probe.c@22d7368:1035-1036,
 * :1280-1281). That the RECV1 load pops the entry is INFERRED (the AFE path reads both words and never reads RECV0 alone). */
#ifndef SMC_XPORT_MBOX_H
#define SMC_XPORT_MBOX_H

#include "smc_engine.h"
#include "types.h"

#define SMC_MBOX_PA_T6050   0x28c608000ULL /* PROVEN: ui_mtp_probe.c@22d7368:1010 SMC_PA_MBOX (every boot, r14-con.log:167); /arm-io/smc reg[0] + 0x8000 (asc.c:53) */
#define SMC_MBOX_A2I_CTRL   0x110u  /* PROVEN asc.c:14, ui_mtp_probe.c@22d7368:381 */
#define SMC_MBOX_I2A_CTRL   0x114u  /* PROVEN asc.c:20, ui_mtp_probe.c@22d7368:382 */
#define SMC_MBOX_A2I_SEND0  0x800u  /* PROVEN asc.c:15, ui_mtp_probe.c@22d7368:383 */
#define SMC_MBOX_A2I_SEND1  0x808u  /* PROVEN asc.c:16, ui_mtp_probe.c@22d7368:384 */
#define SMC_MBOX_I2A_RECV0  0x830u  /* PROVEN asc.c:23, ui_mtp_probe.c@22d7368:385 */
#define SMC_MBOX_I2A_RECV1  0x838u  /* PROVEN asc.c:24, ui_mtp_probe.c@22d7368:386 */
#define SMC_MBOX_CTRL_FULL  (1u << 16) /* PROVEN asc.c:11 */
#define SMC_MBOX_CTRL_EMPTY (1u << 17) /* PROVEN asc.c:12, ui_mtp_probe.c@22d7368:387 */
#define SMC_MBOX_EP_MGMT    0x00u
#define SMC_MBOX_EP_SMC     0x20u   /* PROVEN smc.c:32 SMC_ENDPOINT */
#define SMC_MBOX_SKIP_MAX   8u      /* other-endpoint messages skipped per try_recv (design choice, D 21.3 item 3) */

struct smc_mbox_io {                 /* the glue (BS-4) binds these to MMIO; tests bind them to fake_mbox */
    u32 (*rd32)(void *ctx, u32 off);          /* off: SMC_MBOX_A2I_CTRL or SMC_MBOX_I2A_CTRL */
    u64 (*rd64)(void *ctx, u32 off);          /* off: SMC_MBOX_I2A_RECV0 or SMC_MBOX_I2A_RECV1 */
    void (*wr64)(void *ctx, u32 off, u64 v);  /* off: SMC_MBOX_A2I_SEND0 or SMC_MBOX_A2I_SEND1 */
    void (*wmb)(void *ctx);                   /* write barrier before the SEND0 store (asc.c:125) */
    void (*rmb)(void *ctx);                   /* read barrier after the RECV1 load (asc.c:96) */
    u64 (*now_us)(void *ctx);
    void *ctx;
};

struct smc_mbox_xport {
    const struct smc_mbox_io *io;
    u32 other_ep;   /* popped messages for an endpoint other than 0x20, dropped unanswered */
    u32 full;       /* posts refused because A2I was full */
    u32 refused;    /* posts refused for an endpoint other than 0x00 / 0x20 */
    u32 dead;       /* I2A control read with FULL and EMPTY both set */
    struct smc_xport x;  /* the engine's view: endpoint 0x20 only */
};

/* NULL if t, io or any io member is NULL. Returns &t->x. */
const struct smc_xport *smc_mbox_xport_init(struct smc_mbox_xport *t, const struct smc_mbox_io *io);
/* true: SEND0 and SEND1 written. One A2I control read, no loop. */
bool smc_mbox_post(struct smc_mbox_xport *t, u8 ep, u64 msg);
/* 1 popped (*ep, *msg set), 0 empty, -1 dead (FIFO flags FULL and EMPTY both set: a FIFO cannot be both; an all-ones read
 * of a dead block lands here). */
int smc_mbox_pop(struct smc_mbox_xport *t, u8 *ep, u64 *msg);

#endif
