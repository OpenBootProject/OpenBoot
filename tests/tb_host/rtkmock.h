/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* rtkmock.h: scripted, interrupt-driven mock of an Apple A7IOP-style mailbox + RTKit firmware.
 * Host test code only. Registers: PROVEN offsets of (inbox full 0x110 b16, send 0x800/0x808, outbox
 * empty 0x114 b17, recv 0x830/0x838, reading 0x838 pops). It knows NOTHING of rtkit_lite.c): the script
 * is a list of exact expected AP messages with the IOP messages each one triggers, typed by hand by the test.
 * Interrupt lines are exposed as levels: rkm_irq_outbox (outbox not empty, ADT idx 2) and
 * rkm_irq_inbox (inbox empty AND armed by the client, ADT idx 1). */
#ifndef RTKMOCK_H
#define RTKMOCK_H

#include <stdint.h>
#include "tbcore_ops.h"

#define RKM_Q 64
#define RKM_MAXREP 6
#define RKM_MAXSTEP 24

struct rkm_msg { uint64_t m0; uint8_t ep; };
struct rkm_step { struct rkm_msg ap; int nrep; struct rkm_msg rep[RKM_MAXREP]; };

struct rkm {
	struct tb_ops ops;
	uint64_t base, run_addr;
	uint32_t run_reg;
	unsigned depth;              /* inbox depth (messages the IOP has not consumed yet) */
	int hold;                    /* IOP stalled: inbox fills, nothing is consumed */
	int sticky_out;              /* outbox never reports empty (guards the attach drain bound) */
	struct rkm_msg in[RKM_Q]; unsigned in_n;
	struct rkm_msg out[RKM_Q]; unsigned out_h, out_n;
	uint32_t lo, hi;
	struct rkm_step script[RKM_MAXSTEP]; unsigned nscript, pos;
	unsigned mismatches, first_mismatch, overruns, bad_access, run_writes;
	unsigned reads, writes, polls, consumed;
	int inbox_armed;             /* set by the client through the inbox_irq hook (see the test) */
	struct rkm_msg last_ap;
};

void rkm_init(struct rkm *m, uint64_t base, unsigned depth);
void rkm_add(struct rkm *m, struct rkm_msg ap, int nrep, const struct rkm_msg *rep); /* append a script step */
void rkm_push(struct rkm *m, uint8_t ep, uint64_t m0);   /* unsolicited IOP -> AP message */
void rkm_release(struct rkm *m);                          /* un-hold: IOP consumes the whole inbox */
int rkm_irq_outbox(const struct rkm *m);
int rkm_irq_inbox(const struct rkm *m);
unsigned rkm_pending_out(const struct rkm *m);

#endif
