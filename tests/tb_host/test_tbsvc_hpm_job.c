/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* test_tbsvc_hpm_job.c: the HPM mediator run as a split job (tbsvc_hpm_job.c). A fake transfer needs several actions per register access; the job
 * must give the same result and the same mediator state as the synchronous run, change no mediator state while a call is pending, spend only a
 * bounded number of actions per visit, and end cleanly on a failed or refused transfer. */
// TB_SOURCES: tbsvc_hpm_job.c hpm_mediator.c hpm_decode.c
#include <stdio.h>
#include <string.h>
#include "tbsvc_hpm_job.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static uint8_t regs[2][0x60][16];
static unsigned actions_per_xfer = 3; /* step() calls (1 = running) before a transfer finishes */
static int fail_reg = -1, fail_write = -1, refuse_reg = -1;
static unsigned cur_left, steps_total, steps_visit_max, steps_this_visit, begins;
static struct { unsigned port; int write; uint8_t reg, len; uint8_t data[16]; } cur;

static int x_begin(void *ctx, unsigned port, int write, uint8_t reg, const uint8_t *buf, unsigned len)
{
	(void)ctx;
	if ((int)reg == refuse_reg)
		return -2;
	cur.port = port;
	cur.write = write;
	cur.reg = reg;
	cur.len = (uint8_t)len;
	if (write)
		memcpy(cur.data, buf, len);
	cur_left = actions_per_xfer;
	begins++;
	return 0;
}

static int x_step(void *ctx, unsigned port, uint8_t *rd)
{
	uint8_t (*r)[16] = regs[port - 2];

	(void)ctx;
	steps_total++;
	steps_this_visit++;
	if (--cur_left)
		return 1;
	if ((int)cur.reg == fail_reg && (fail_write < 0 || fail_write == cur.write))
		return -5;
	if (cur.write) {
		if (cur.reg == 0x18) /* clear: W1C of 0x14 */
			for (unsigned i = 0; i < cur.len; i++)
				r[0x14][i] &= (uint8_t)~cur.data[i];
		else
			memcpy(r[cur.reg], cur.data, cur.len);
	} else
		memcpy(rd, r[cur.reg], cur.len);
	return 0;
}

static const struct hpmj_xfer X = {NULL, x_begin, x_step};

/* the synchronous reference: a bus that finishes inside the call */
static int s_rd(void *ctx, unsigned port, uint8_t reg, uint8_t *buf, unsigned len)
{
	(void)ctx;
	memcpy(buf, regs[port - 2][reg], len);
	return 0;
}
static int s_wr(void *ctx, unsigned port, uint8_t reg, const uint8_t *buf, unsigned len)
{
	(void)ctx;
	if (reg == 0x18)
		for (unsigned i = 0; i < len; i++)
			regs[port - 2][0x14][i] &= (uint8_t)~buf[i];
	else
		memcpy(regs[port - 2][reg], buf, len);
	return 0;
}
static const struct hpm_med_bus SB = {NULL, s_rd, s_wr};

static int fn_enable(struct hpm_med *m, unsigned port) { return hpm_med_enable(m, port); }
static int fn_disable(struct hpm_med *m, unsigned port) { return hpm_med_disable(m, port); }
static int fn_irq(struct hpm_med *m, unsigned port) { return hpm_med_irq(m, port); }

/* run a job to its end by visits; the number of visits, the result in *res */
static unsigned run(struct hpmj *j, struct hpm_med *m, unsigned port, hpmj_fn fn, int *res)
{
	unsigned v = 0;
	int r;

	do {
		steps_this_visit = 0;
		r = hpmj_visit(j, m, port, fn);
		v++;
		if (steps_this_visit > steps_visit_max)
			steps_visit_max = steps_this_visit;
	} while (r == HPM_MED_PENDING && v < 1000);
	*res = r;
	return v;
}

static void seed(void)
{
	memset(regs, 0, sizeof regs);
	regs[0][0x16][0] = 0x40; /* the mask as found */
	regs[0][0x14][0] = 0x02; /* a plug event */
	regs[0][0x14][1] = 0x05;
	regs[0][0x1a][0] = 0x11;
	regs[0][0x5f][0] = 0x13;
	regs[0][0x5f][2] = 0x80;
	regs[0][0x5f][3] = 0x98;
}

int main(void)
{
	struct hpmj j;
	struct hpm_med ma, mb;
	struct hpm_med_event ea, eb;
	uint8_t regs_sync[2][0x60][16];
	int r, rs;
	unsigned v;

	/* reference run, synchronous */
	seed();
	hpm_med_init(&ma, &SB);
	CHECK(hpm_med_enable(&ma, 2) == 0);
	rs = hpm_med_irq(&ma, 2);
	CHECK(rs == 1);
	CHECK(hpm_med_disable(&ma, 2) == 0);
	memcpy(regs_sync, regs, sizeof regs);
	CHECK(hpm_med_get(&ma, 2, &ea) == 0);

	/* the same sequence as split jobs */
	seed();
	hpmj_init(&j, &X);
	hpm_med_init(&mb, hpmj_bus(&j));
	v = run(&j, &mb, 2, fn_enable, &r);
	CHECK(r == 0 && mb.port[0].enabled == 1);
	CHECK(v > 1); /* more than one visit: the call was pending in between */
	v = run(&j, &mb, 2, fn_irq, &r);
	CHECK(r == 1);
	CHECK(v > 4);
	CHECK(hpm_med_get(&mb, 2, &eb) == 0);
	CHECK(eb.seq == ea.seq && eb.plug_count == ea.plug_count && eb.flags == ea.flags && memcmp(eb.int_raw, ea.int_raw, sizeof eb.int_raw) == 0);
	CHECK(eb.status_raw == ea.status_raw && eb.data_raw == ea.data_raw && eb.data_n == ea.data_n && eb.status_n == ea.status_n);
	CHECK(mb.port[0].irq_count == ma.port[0].irq_count && mb.port[0].err_count == ma.port[0].err_count && mb.port[0].plug_count == ma.port[0].plug_count);
	v = run(&j, &mb, 2, fn_disable, &r);
	CHECK(r == 0 && mb.port[0].enabled == 0);
	CHECK(memcmp(regs, regs_sync, sizeof regs) == 0); /* the same register file at the end */
	CHECK(steps_visit_max <= 2); /* a visit ends a transfer and starts the next: two actions at most */

	/* no state change while pending: a pending irq leaves counters and the queue alone */
	seed();
	hpmj_init(&j, &X);
	hpm_med_init(&mb, hpmj_bus(&j));
	run(&j, &mb, 2, fn_enable, &r);
	CHECK(hpmj_visit(&j, &mb, 2, fn_irq) == HPM_MED_PENDING);
	CHECK(mb.port[0].irq_count == 0 && mb.port[0].count == 0 && mb.port[0].plug_count == 0 && mb.port[0].next_seq == 1);
	hpmj_abort(&j, 2);
	CHECK(hpmj_visits(&j, 2) == 0);
	run(&j, &mb, 2, fn_irq, &r);
	CHECK(r == 1 && mb.port[0].irq_count == 1 && mb.port[0].count == 1); /* a job given up and started again: counted once */

	/* a transfer that fails: the job ends with the mediator's bus error, counted once; the next job is clean */
	seed();
	hpmj_init(&j, &X);
	hpm_med_init(&mb, hpmj_bus(&j));
	run(&j, &mb, 2, fn_enable, &r);
	fail_reg = 0x1a;
	fail_write = 0;
	run(&j, &mb, 2, fn_irq, &r);
	CHECK(r == 1); /* the status read failed: flagged, the event still queued (as the synchronous mediator does) */
	CHECK(hpm_med_get(&mb, 2, &eb) == 0 && (eb.flags & HPM_EV_F_STATUS_ERR) && mb.port[0].err_count == 1);
	fail_reg = 0x14;
	regs[0][0x14][0] = 0x02;
	run(&j, &mb, 2, fn_irq, &r);
	CHECK(r == HPM_MED_ERR_BUS && mb.port[0].err_count == 2);
	fail_reg = -1;
	CHECK(hpmj_visits(&j, 2) == 0);

	/* a refused transfer ends the job at once */
	refuse_reg = 0x14;
	hpmj_init(&j, &X);
	hpm_med_init(&mb, hpmj_bus(&j));
	seed();
	run(&j, &mb, 2, fn_enable, &r);
	CHECK(r == 0);
	CHECK(hpmj_visit(&j, &mb, 2, fn_irq) == HPM_MED_ERR_BUS);
	CHECK(hpmj_visits(&j, 2) == 0);
	refuse_reg = -1;

	/* ports: 3 has its own record; port 1 and 4 are refused */
	hpmj_init(&j, &X);
	hpm_med_init(&mb, hpmj_bus(&j));
	seed();
	memcpy(regs[1], regs[0], sizeof regs[0]);
	run(&j, &mb, 3, fn_enable, &r);
	CHECK(r == 0 && mb.port[1].enabled == 1 && mb.port[0].enabled == 0);
	CHECK(hpmj_visit(&j, &mb, 1, fn_enable) == HPM_MED_ERR_REFUSED);
	CHECK(hpmj_visit(&j, &mb, 4, fn_enable) == HPM_MED_ERR_REFUSED);

	/* one action per transfer (the transfer ends in the visit that began it) still works */
	actions_per_xfer = 1;
	seed();
	hpmj_init(&j, &X);
	hpm_med_init(&mb, hpmj_bus(&j));
	run(&j, &mb, 2, fn_enable, &r);
	CHECK(r == 0);
	run(&j, &mb, 2, fn_irq, &r);
	CHECK(r == 1);

	if (fails)
		return 1;
	printf("test_tbsvc_hpm_job: ok\n");
	return 0;
}
