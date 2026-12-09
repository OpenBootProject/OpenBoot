/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obatc_phycpu: the CIO80 PHY CPU RTKit cold boot of the PHY bring-up step D4 (tb_phy_cio_seq hook mbi_ready) as pure logic: which
 * message answers which. A port of the monitor's hook_phy_cpu (openboot/src/soc/t6050/tbmon_w.c, tb phyup; HW PASS tb5-w6a-8 and
 * tb5-w9f-6: eps=0x3 on=1 b=1) for the obatc driver; host-tested by tests/tb_host/test_obatc_phycpu.c against the tb5-w9f-6 trace.
 * The glue does the mailbox (outbox empty = +0x114 bit 17, outbox +0x830 / +0x838, inbox +0x800 / +0x808), the CPU start (mailbox
 * +0x114 |= 1, control +0x28 = 0x10) and the waits.
 *
 * Order (the one the ACIO M3 needed): HELLO (ep 0 type 1) acked with min <= v = min(max, 12); EPMAP (type 8) acked per base, the
 * endpoint bits of base 0 kept; after the last EPMAP the crashlog endpoint (bit 1) is started (type 5, ep 1); the crashlog buffer
 * request (ep 1 type 1) answered with address 0; the IOP power ack (type 7) answered once with AP power ON (type 0xb, 0x20); type 0xb
 * back = booted. When nothing comes for 200 ms after the endpoint map and no IOP power state was asked yet, it is asked (type 6,
 * 0x20, the m1n1 order). Bounds: 32 messages, 1.5 s for the whole boot (the glue's clock). */
#ifndef OBATC_PHYCPU_H
#define OBATC_PHYCPU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OBATC_PHYCPU_MAXMSG 32u
#define OBATC_PHYCPU_TOTAL_US 1500000u
#define OBATC_PHYCPU_STALE 8u   /* stale outbox messages drained before the start */

struct obatc_phycpu {
	uint32_t eps;     /* endpoints announced in the roll call (bit = ep, 0..31) */
	int sent_on, sent_iop, epmap_done, got_b;
	unsigned k;       /* messages handled */
};

struct obatc_phycpu_tx {
	uint64_t m0, m1;
};

void obatc_phycpu_start(struct obatc_phycpu *s);
/* the wait for the next message, in us: 200 ms after the endpoint map while no IOP power state was asked, else 1 s */
uint32_t obatc_phycpu_wait_us(const struct obatc_phycpu *s);
/* One message from the outbox: the answers in tx (at most 2), their count returned. */
unsigned obatc_phycpu_rx(struct obatc_phycpu *s, uint64_t m0, uint64_t m1, struct obatc_phycpu_tx *tx);
/* Nothing came within obatc_phycpu_wait_us: 1 and the IOP power request in tx[0] when it is owed, 0 = stop waiting. */
unsigned obatc_phycpu_timeout(struct obatc_phycpu *s, struct obatc_phycpu_tx *tx);
/* ---- the stop (HW PASS tb5-reen-16: tb phystop / tb phyup, the second start in one boot reaches UC_TNBL_DONE): the CIO80 power-down
 * message (endpoint 0x20, started first), IOP power state QUIESCED (type 6, 0x10), the run word back to 2; the firmware DATA window
 * (atc-phy row 37) is restored from the snapshot of the first start before the next one (obatc_drv.c). ---- */
#define OBATC_PHYCPU_PD_EP 0x20u
#define OBATC_PHYCPU_RUN_STOPPED 0x2u /* the run word of a PHY CPU that was never started (bit 4 = run) */
/* STARTEP of the CIO80 endpoint (tx[0]) and the power-down message (tx[1]) */
void obatc_phycpu_pd_msgs(struct obatc_phycpu_tx *tx);
int obatc_phycpu_pd_ack(uint64_t m0, uint64_t m1);   /* the byte-checked ack of the power-down on the CIO80 endpoint */
void obatc_phycpu_quiesce_msg(struct obatc_phycpu_tx *tx);
int obatc_phycpu_quiesce_ack(uint64_t m0, uint64_t m1); /* IOP power state ack (type 7) with state 0x10 */

/* 1 while the boot loop goes on: no type 0xb yet and fewer than OBATC_PHYCPU_MAXMSG messages */
int obatc_phycpu_more(const struct obatc_phycpu *s);

#ifdef __cplusplus
}
#endif

#endif
