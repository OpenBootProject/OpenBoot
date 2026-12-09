/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* test_tbsvc_hpm.c: TB_HPM_GET (P2c plan 3.2): the answer comes from a fake snapshot, ports 1 and 4 are refused before the handler,
 * a failed read answers NODATA, byte 4 is returned, and the handler source holds no bus access. Live events (EVENTS-PORTS A.4): a queued
 * event answers GET before the snapshot (LIVE flag, seq, 0x14 bytes, plug count, data word), ACK releases it, TB_HPM_ACK passes ENABLE ..
 * STAT to the EL2 op with the port and refuses bad ops / arguments, and answers NOSYS without a live path. */
// TB_SOURCES: tbsvc.c tbsvc_allow.c tbsvc_hpm.c tbsvc_allow_t6050.c hpm_mediator.c hpm_decode.c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tbsvc_hpm.h"

static int fails;
static uint8_t regs[2][0x60][11];
static unsigned last_op, last_port, op_calls;

static int fake_rd(void *ctx, unsigned port, uint8_t reg, uint8_t *buf, unsigned len)
{
	(void)ctx;
	memcpy(buf, regs[port - 2][reg], len);
	return TB_OK;
}

static int fake_wr(void *ctx, unsigned port, uint8_t reg, const uint8_t *buf, unsigned len)
{
	unsigned i;

	(void)ctx;
	if (reg == 0x18) /* clear: W1C of 0x14 */
		for (i = 0; i < len; i++)
			regs[port - 2][0x14][i] &= (uint8_t)~buf[i];
	else
		memcpy(regs[port - 2][reg], buf, len);
	return TB_OK;
}

static int fake_op(void *ctx, unsigned port, unsigned op, uint64_t arg, struct tbsvc_res *res)
{
	(void)ctx;
	(void)arg;
	last_op = op;
	last_port = port;
	op_calls++;
	res->r[0] = 0x77;
	return TBSVC_OK;
}
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
	static struct tbsvc s;
	struct tbsvc_hpm h;
	const uint8_t w2[5] = {0x13, 0x00, 0x80, 0x98, 0x05};
	const uint8_t w3[5] = {0x11, 0x22, 0x33, 0x44, 0x55};
	uint64_t a2[4] = {2, 0, 0, 0}, a3[4] = {3, 0, 0, 0}, a1[4] = {1, 0, 0, 0}, a4[4] = {4, 0, 0, 0}, r[4];
	FILE *fp;
	char buf[8192];
	size_t n;

	memset(&h, 0, sizeof h);
	tbsvc_init(&s, 0, &tbsvc_tabs_default, 0);
	/* no handler: NOSYS */
	CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_GET), a2, r) == TBSVC_E_NOSYS);
	tbsvc_register(&s, TBSVC_CALL_HPM_GET, tbsvc_hpm_handler, &h);
	CHECK(TBSVC_FID(TBSVC_CALL_HPM_GET) == 0xC6000101u);
	/* nothing recorded: NODATA */
	CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_GET), a2, r) == TBSVC_E_NODATA);
	tbsvc_hpm_set(&h, 2, 1, w2);
	tbsvc_hpm_set(&h, 3, 0, w3); /* failed read */
	CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_GET), a2, r) == TBSVC_OK);
	CHECK(r[1] & TBSVC_HPM_F_SNAPSHOT);
	CHECK(r[1] & TBSVC_HPM_F_STALE_POSSIBLE);
	CHECK(((r[1] >> TBSVC_HPM_BYTE4_SHIFT) & 0xff) == 0x05);
	CHECK(r[2] == 0);
	CHECK(r[3] == 0x98800013u);
	CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_GET), a3, r) == TBSVC_E_NODATA && r[3] == 0);
	tbsvc_hpm_set(&h, 3, 1, w3);
	CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_GET), a3, r) == TBSVC_OK && r[3] == 0x44332211u && ((r[1] >> 8) & 0xff) == 0x55);
	/* port 1 and port 4 never reach the handler */
	CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_GET), a1, r) == TBSVC_E_PORT1);
	CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_GET), a4, r) == TBSVC_E_INVAL);
	CHECK(s.count[TBSVC_CALL_HPM_GET] == 4);
	/* tbsvc_hpm_set ignores ports outside 2..3 */
	tbsvc_hpm_set(&h, 1, 1, w2);
	tbsvc_hpm_set(&h, 4, 1, w2);
	CHECK(h.p[0].valid && h.p[1].valid);
	/* live: no live path -> ACK NOSYS, GET the snapshot */
	{
		static struct hpm_med med;
		static const struct hpm_med_bus bus = {0, fake_rd, fake_wr};
		struct tbsvc_hpm_live live = {0, &med, fake_op};
		uint64_t ack[4] = {2, TBHPM_OP_ENABLE, 0, 0};

		tbsvc_register(&s, TBSVC_CALL_HPM_ACK, tbsvc_hpm_ack_handler, &h);
		CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_ACK), ack, r) == TBSVC_E_NOSYS);
		hpm_med_init(&med, &bus);
		h.live = &live;
		CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_GET), a2, r) == TBSVC_OK && (r[1] & TBSVC_HPM_F_SNAPSHOT) && r[3] == 0x98800013u);
		CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_ACK), ack, r) == TBSVC_OK && last_op == TBHPM_OP_ENABLE && last_port == 2 && r[1] == 0x77);
		ack[2] = 1; /* ENABLE takes no argument */
		CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_ACK), ack, r) == TBSVC_E_INVAL);
		ack[1] = TBHPM_NOPS;
		ack[2] = 0;
		CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_ACK), ack, r) == TBSVC_E_INVAL);
		ack[0] = 3;
		ack[1] = TBHPM_OP_SERVICE;
		CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_ACK), ack, r) == TBSVC_OK && last_op == TBHPM_OP_SERVICE && last_port == 3);
		ack[0] = 2;
		ack[1] = TBHPM_OP_COLLECT; /* the result of the job the last START began: reaches the op, no argument */
		CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_ACK), ack, r) == TBSVC_OK && last_op == TBHPM_OP_COLLECT && last_port == 2);
		ack[2] = 1;
		CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_ACK), ack, r) == TBSVC_E_INVAL);
		ack[2] = 0;
		ack[0] = 1;
		CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_ACK), ack, r) == TBSVC_E_PORT1);
		CHECK(op_calls == 3);
		/* a plug event on port 2: the mediator queues it, GET answers it before the snapshot */
		CHECK(hpm_med_enable(&med, 2) == TB_OK);
		regs[0][0x14][0] = 0x02; /* plug */
		regs[0][0x14][1] = 0x04; /* data-status update (bit 10) */
		regs[0][0x5f][0] = 0x13;
		regs[0][0x5f][2] = 0x80;
		CHECK(hpm_med_irq(&med, 2) == 1 && regs[0][0x14][0] == 0 && regs[0][0x14][1] == 0);
		CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_GET), a2, r) == TBSVC_OK);
		CHECK((r[1] & TBSVC_HPM_F_LIVE) && !(r[1] & TBSVC_HPM_F_SNAPSHOT) && !(r[1] & TBSVC_HPM_F_STALE_POSSIBLE));
		CHECK(((r[1] >> TBSVC_HPM_INT_SHIFT) & 0xffffff) == 0x0402 && (r[1] >> TBSVC_HPM_PLUG_SHIFT) == 1);
		CHECK(r[2] == 1 && r[3] == 0x00800013u);
		/* ACK seq 1: released, the next GET is the snapshot again */
		ack[0] = 2;
		ack[1] = TBHPM_OP_ACK;
		ack[2] = 1;
		CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_ACK), ack, r) == TBSVC_OK && r[1] == 0);
		CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_GET), a2, r) == TBSVC_OK && (r[1] & TBSVC_HPM_F_SNAPSHOT));
		ack[2] = 5; /* a seq not issued */
		CHECK(tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_HPM_ACK), ack, r) == TBSVC_E_INVAL);
	}
	/* the handler source has no bus access, lock, print or wait */
	fp = fopen("../../openboot/src/tbsvc/tbsvc_hpm.c", "r");
	CHECK(fp != 0);
	if (fp) {
		n = fread(buf, 1, sizeof buf - 1, fp);
		buf[n] = 0;
		fclose(fp);
		CHECK(!strstr(buf, "printf") && !strstr(buf, "hpm_reg") && !strstr(buf, "spmi") && !strstr(buf, "while") && !strstr(buf, "delay") && !strstr(buf, "lock"));
	}
	if (fails)
		return 1;
	printf("test_tbsvc_hpm: ok\n");
	return 0;
}
