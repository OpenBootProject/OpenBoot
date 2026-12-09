/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: rtkit_lite.c
// TB_TESTSRC: rtkmock.c
/* rtkit_lite host test: rtkit_lite against the scripted, interrupt-driven mailbox mock (rtkmock.c).
 * GOLDEN DATA: every 64-bit word below is composed BY HAND from the field layout in
 * rtkit_lite.h (type << 52, fields at the listed bit positions) and written as a literal; none is produced by
 * the code under test. Evidence labels: the register offsets and the type-field start (bit 52) are PROVEN;
 * message type numbers, endpoint numbers, field positions and power-state values are
 * INFERRED from the public Asahi RTKit (the macOS side of this layer was not examined).
 * Hand arithmetic used below:
 *   HELLO 11..12 from the IOP        = (1<<52) | (12<<16) | 11            = 0x00 000c 000b
 *   HELLO_ACK min=max=12             = (2<<52) | (12<<16) | 12            = 0x0020 0000 000c 000c
 *   EPMAP last, base 0, eps 0,1,2    = (8<<52) | (1<<51) | 0x7            = 0x0088 0000 0000 0007
 *   EPMAP reply last, base 0         = (8<<52) | (1<<51)                  = 0x0088 0000 0000 0000
 *   EPMAP not last, base 0 / reply MORE = (8<<52) | 7 / (8<<52) | 1       = 0x0080 ...0007 / 0x0080 ...0001
 *   EPMAP last, base 1, ep 0x20      = (8<<52) | (1<<51) | (1<<32) | 1    = 0x0088 0001 0000 0001
 *   STARTEP ep 1 / ep 2              = (5<<52) | (ep<<32) | 2             = 0x0050 0001 0000 0002 / ...0002 0000 0002
 *   IOP_PWR INIT / ack ON            = (6<<52) | 0x220 / (7<<52) | 0x20   = 0x0060 0000 0000 0220 / 0x0070 ... 0020
 *   AP_PWR ON (both ways)            = (0xb<<52) | 0x20                   = 0x00b0 0000 0000 0020
 *   buffer request 4 pages, iova 0   = (1<<52) | (4<<44)                  = 0x00 0000 0000
 *   its reply with iova 0x10000000   = (1<<52) | (4<<44) | 0x10000000     = 0x00 1000 0000
 *   syslog 1 page / reply iova 0x10010000 = 0x00 0000 0000 / 0x00 1001 0000
 *   syslog init 4 entries, size 0x20 = (8<<52) | (0x20<<24) | 4           = 0x0080 0000 2000 0004
 *   syslog log entry 1               = (5<<52) | 1                        = 0x0050 0000 0000 0001
 *   crash message                    = (1<<52)                            = 0x00 0000 0000 */
#include <stdio.h>
#include <string.h>
#include "rtkit_lite.h"
#include "rtkmock.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

#define M(ep, m0) ((struct rkm_msg){ (m0), (ep) })
#define ADD(m, ap, n, ...) rkm_add((m), (ap), (n), (n) ? (struct rkm_msg[]){ __VA_ARGS__ } : NULL)

#define BASE 0x2a9108000ull
#define RUNREG 0x2a9100028ull

struct tctx {
	struct rkm *m;
	unsigned bufs, arm_on, arm_off, crashes, sysidx_n, ep_rx_n;
	uint64_t crash_iova; uint32_t crash_size;
	uint8_t sysidx[8];
	uint8_t last_buf_ep[8];
	uint32_t last_buf_size[8];
	int buf_fail;
};

static int cb_buf(void *c, uint8_t ep, uint32_t size, uint64_t req, uint64_t *out)
{
	struct tctx *t = c;
	(void)req;
	if (t->buf_fail) return TB_ERR_NOMEM;
	if (t->bufs < 8) { t->last_buf_ep[t->bufs] = ep; t->last_buf_size[t->bufs] = size; }
	*out = 0x10000000ull + 0x10000ull * t->bufs++;
	return TB_OK;
}
static void cb_crash(void *c, uint64_t iova, uint32_t size) { struct tctx *t = c; t->crashes++; t->crash_iova = iova; t->crash_size = size; }
static void cb_sys(void *c, uint8_t idx, uint32_t n, uint32_t sz) { struct tctx *t = c; (void)n; (void)sz; if (t->sysidx_n < 8) t->sysidx[t->sysidx_n] = idx; t->sysidx_n++; }
static void cb_ep(void *c, uint8_t ep, uint64_t m0) { struct tctx *t = c; (void)ep; (void)m0; t->ep_rx_n++; }
static void cb_inbox(void *c, int on) { struct tctx *t = c; t->m->inbox_armed = on; if (on) t->arm_on++; else t->arm_off++; }

static void setup(struct rkm *m, struct tctx *t, struct rtkl *r, unsigned depth)
{
	struct rtkl_cfg cfg;
	rkm_init(m, BASE, depth);
	m->run_addr = RUNREG;
	memset(t, 0, sizeof *t);
	t->m = m;
	memset(&cfg, 0, sizeof cfg);
	cfg.ops = &m->ops; cfg.mbox_base = BASE; cfg.cb_ctx = t;
	cfg.buf_get = cb_buf; cfg.crashed = cb_crash; cfg.syslog = cb_sys; cfg.ep_rx = cb_ep; cfg.inbox_irq = cb_inbox;
	CHECK(rtkl_init(r, &cfg) == TB_OK);
}

/* The interrupt controller of the test: service lines while a level is asserted. */
static unsigned pump(struct rkm *m, struct rtkl *r)
{
	unsigned i, calls = 0;
	for (i = 0; i < 200; i++) {
		if (rkm_irq_outbox(m)) { rtkl_outbox_irq(r); calls++; }
		else if (rkm_irq_inbox(m)) { rtkl_inbox_irq(r); calls++; }
		else break;
	}
	return calls;
}

/* Script of the full session, IOP_PWR INIT start, ACIO-style endpoint set {0,1,2}. */
static void script_full(struct rkm *m)
{
	ADD(m, M(0, 0x0060000000000220ull), 2, M(0, 0x0070000000000020ull), M(0, 0x00100000000c000bull));
	ADD(m, M(0, 0x00200000000c000cull), 1, M(0, 0x0088000000000007ull));
	ADD(m, M(0, 0x0088000000000000ull), 0);
	ADD(m, M(0, 0x0050000100000002ull), 1, M(1, 0x0010400000000000ull));
	ADD(m, M(0, 0x0050000200000002ull), 2, M(2, 0x0010100000000000ull), M(2, 0x0080000020000004ull));
	ADD(m, M(0, 0x00b0000000000020ull), 1, M(0, 0x00b0000000000020ull));
	ADD(m, M(1, 0x0010400010000000ull), 0);
	ADD(m, M(2, 0x0010100010010000ull), 0);
}

static void t_full_session(void)
{
	struct rkm m; struct tctx t; struct rtkl r;
	unsigned reads0, writes0;

	setup(&m, &t, &r, 4);
	script_full(&m);
	CHECK(rtkl_start(&r, RTKL_START_INIT) == TB_OK);
	CHECK(r.state == RTKL_WAIT_HELLO);
	pump(&m, &r);
	CHECK(m.mismatches == 0);
	CHECK(m.pos == m.nscript);
	CHECK(r.state == RTKL_RUNNING);
	CHECK(r.version == 12);
	CHECK(rtkl_ep_advertised(&r, 0) && rtkl_ep_advertised(&r, 1) && rtkl_ep_advertised(&r, 2) && !rtkl_ep_advertised(&r, 3));
	CHECK(t.bufs == 2 && t.last_buf_ep[0] == 1 && t.last_buf_size[0] == 0x4000 && t.last_buf_ep[1] == 2 && t.last_buf_size[1] == 0x1000);
	CHECK(m.polls == 0);           /* interrupt driven: no poll32 anywhere */
	CHECK(m.bad_access == 0 && m.overruns == 0 && m.run_writes == 0);
	CHECK(t.arm_on == 0);          /* the inbox line is never armed while the inbox has room */

	/* syslog entry: client sees the index, the message is echoed back as ack */
	ADD(&m, M(2, 0x0050000000000001ull), 0);
	rkm_push(&m, 2, 0x0050000000000001ull);
	pump(&m, &r);
	CHECK(t.sysidx_n == 1 && t.sysidx[0] == 1);
	CHECK(m.mismatches == 0);
	/* an entry index beyond the announced 4 entries is acked but not reported */
	ADD(&m, M(2, 0x0050000000000009ull), 0);
	rkm_push(&m, 2, 0x0050000000000009ull);
	pump(&m, &r);
	CHECK(t.sysidx_n == 1 && m.mismatches == 0);

	/* idle costs nothing: no interrupt, no register access) */
	reads0 = m.reads; writes0 = m.writes;
	CHECK(pump(&m, &r) == 0);
	CHECK(m.reads == reads0 && m.writes == writes0);
	/* a spurious outbox interrupt on an empty outbox costs exactly one register read */
	rtkl_outbox_irq(&r);
	CHECK(m.reads == reads0 + 1 && m.writes == writes0);

	/* crash message after the buffer is known */
	rkm_push(&m, 1, 0x0010000000000000ull);
	pump(&m, &r);
	CHECK(r.state == RTKL_CRASHED && t.crashes == 1 && t.crash_iova == 0x10000000ull && t.crash_size == 0x4000);
}

static void t_multi_epmap_plain_start(void)
{
	struct rkm m; struct tctx t; struct rtkl r;

	setup(&m, &t, &r, 4);
	/* plain start: no IOP_PWR from us, the IOP says HELLO itself; two EPMAP words, second one has app ep 0x20 */
	ADD(&m, M(0, 0x00200000000c000cull), 1, M(0, 0x0080000000000007ull));
	ADD(&m, M(0, 0x0080000000000001ull), 1, M(0, 0x0088000100000001ull));
	ADD(&m, M(0, 0x0088000100000000ull), 0);
	ADD(&m, M(0, 0x0050000100000002ull), 0);
	ADD(&m, M(0, 0x0050000200000002ull), 0);
	ADD(&m, M(0, 0x00b0000000000020ull), 1, M(0, 0x00b0000000000020ull));
	ADD(&m, M(0x20, 0x0000000000001234ull), 0);
	CHECK(rtkl_start(&r, RTKL_START_PLAIN) == TB_OK);
	CHECK(m.writes == 0);                      /* nothing sent until the IOP speaks */
	CHECK(rtkl_start(&r, RTKL_START_PLAIN) == RTKL_ERR_STATE);
	rkm_push(&m, 0, 0x00100000000c000bull);
	pump(&m, &r);
	CHECK(m.mismatches == 0 && m.pos == 7 - 1);
	CHECK(r.state == RTKL_RUNNING);
	CHECK(rtkl_ep_advertised(&r, 0x20));
	CHECK(rtkl_send(&r, 0x20, 0x1234) == TB_OK);
	CHECK(m.mismatches == 0 && m.pos == m.nscript);
}

static void t_app_ep_needs_running(void)
{
	struct rkm m; struct tctx t; struct rtkl r;
	setup(&m, &t, &r, 4);
	CHECK(rtkl_send(&r, 0x20, 1) == RTKL_ERR_STATE);
	CHECK(m.writes == 0);
}

static void t_version_window(void)
{
	struct rkm m; struct tctx t; struct rtkl r;

	setup(&m, &t, &r, 4);                     /* firmware max 10 < our min 11 */
	rtkl_start(&r, RTKL_START_PLAIN);
	rkm_push(&m, 0, 0x00100000000a000aull);   /* (1<<52) | (10<<16) | 10 */
	pump(&m, &r);
	CHECK(r.state == RTKL_FAILED && m.writes == 0);

	setup(&m, &t, &r, 4);                     /* firmware min 13 > our max 12 */
	rtkl_start(&r, RTKL_START_PLAIN);
	rkm_push(&m, 0, 0x00100000000d000dull);   /* (1<<52) | (13<<16) | 13 */
	pump(&m, &r);
	CHECK(r.state == RTKL_FAILED && m.writes == 0);

	setup(&m, &t, &r, 4);                     /* firmware window 11..14: we answer 12 (min of maxes) */
	ADD(&m, M(0, 0x00200000000c000cull), 0);
	rtkl_start(&r, RTKL_START_PLAIN);
	rkm_push(&m, 0, 0x00100000000e000bull);   /* (1<<52) | (14<<16) | 11 */
	pump(&m, &r);
	CHECK(r.state == RTKL_WAIT_EPMAP && m.mismatches == 0 && r.version == 12);

	/* HELLO outside WAIT_HELLO is dropped, no reply */
	setup(&m, &t, &r, 4);
	rkm_push(&m, 0, 0x00100000000c000bull);
	pump(&m, &r);
	CHECK(m.writes == 0 && r.rx_dropped == 1 && r.state == RTKL_IDLE);
}

static void t_attach_running_core(void)
{
	struct rkm m; struct tctx t; struct rtkl r;

	/* guard 1: RUN clear -> refuse, send nothing, leave the stale outbox alone */
	setup(&m, &t, &r, 4);
	m.run_reg = 0;
	rkm_push(&m, 0, 0x00100000000c000bull);
	CHECK(rtkl_attach(&r, RUNREG, 0x10) == RTKL_ERR_STATE);
	CHECK(m.writes == 0 && rkm_pending_out(&m) == 1 && r.state == RTKL_IDLE);
	/* guard 2: no guard address / mask = no attach */
	m.run_reg = 0x10;
	CHECK(rtkl_attach(&r, 0, 0x10) == RTKL_ERR_STATE);
	CHECK(rtkl_attach(&r, RUNREG, 0) == RTKL_ERR_STATE);
	CHECK(m.writes == 0 && rkm_pending_out(&m) == 1);

	/* RUN set: drain three stale messages, then IOP_PWR 0x220, HELLO, EPMAP {0}, AP ON */
	rkm_push(&m, 2, 0x0050000000000003ull);
	rkm_push(&m, 1, 0x0010000000000000ull);
	ADD(&m, M(0, 0x0060000000000220ull), 2, M(0, 0x0070000000000020ull), M(0, 0x00100000000c000bull));
	ADD(&m, M(0, 0x00200000000c000cull), 1, M(0, 0x0088000000000001ull));
	ADD(&m, M(0, 0x0088000000000000ull), 0);
	ADD(&m, M(0, 0x00b0000000000020ull), 1, M(0, 0x00b0000000000020ull));
	CHECK(rtkl_attach(&r, RUNREG, 0x10) == TB_OK);
	CHECK(rkm_pending_out(&m) == 2);          /* stale 3 drained (not dispatched); the 2 left are the IOP answers to our INIT */
	CHECK(r.rx_total == 0 && t.crashes == 0 && t.sysidx_n == 0);
	pump(&m, &r);
	CHECK(m.mismatches == 0 && m.pos == m.nscript && r.state == RTKL_RUNNING);
	CHECK(m.run_writes == 0);                 /* CPU control never written /) */
	CHECK(t.bufs == 0);                       /* only mgmt advertised: nothing else started */

	/* guard 3: a live session refuses a second attach, and a second AP_PWR ON */
	{
		unsigned w = m.writes;
		CHECK(rtkl_attach(&r, RUNREG, 0x10) == RTKL_ERR_STATE);
		CHECK(rtkl_set_ap_power(&r, RTKL_PWR_ON) == RTKL_ERR_STATE);
		CHECK(rtkl_start(&r, RTKL_START_PLAIN) == RTKL_ERR_STATE);
		CHECK(m.writes == w);
	}

	/* an outbox that never empties is not our session: bounded drain, no send */
	setup(&m, &t, &r, 4);
	m.run_reg = 0x10; m.sticky_out = 1;
	CHECK(rtkl_attach(&r, RUNREG, 0x10) == TB_ERR_TIMEOUT);
	CHECK(m.writes == 0 && m.reads <= 4 * 64 + 2);
}

static void t_inbox_full_queue(void)
{
	struct rkm m; struct tctx t; struct rtkl r;
	unsigned i;

	setup(&m, &t, &r, 1);                     /* depth 1, IOP stalled */
	m.hold = 1;
	for (i = 0; i < 4; i++) ADD(&m, M(3, 0x100 + i), 0);
	for (i = 3; i < RTKL_TXQ; i++) ADD(&m, M(3, 0x200 + i), 0);
	CHECK(rtkl_send(&r, 3, 0x100) == TB_OK);   /* goes to the hardware inbox */
	CHECK(t.arm_on == 0 && r.tx_n == 0);
	CHECK(rtkl_send(&r, 3, 0x101) == TB_OK);   /* inbox full: queued, line armed */
	CHECK(rtkl_send(&r, 3, 0x102) == TB_OK);
	CHECK(rtkl_send(&r, 3, 0x103) == TB_OK);
	CHECK(r.tx_n == 3 && t.arm_on == 1 && m.inbox_armed == 1);
	CHECK(!rkm_irq_inbox(&m));                 /* inbox not empty yet: no interrupt */
	/* fill the queue to its limit, then one more is refused */
	for (i = 3; i < RTKL_TXQ; i++) CHECK(rtkl_send(&r, 3, 0x200 + i) == TB_OK);
	CHECK(rtkl_send(&r, 3, 0xffff) == RTKL_ERR_BUSY);
	CHECK(r.tx_n == RTKL_TXQ);
	rkm_release(&m);                           /* IOP consumes: inbox empty, armed -> level asserted */
	CHECK(rkm_irq_inbox(&m));
	pump(&m, &r);
	CHECK(r.tx_n == 0 && m.mismatches == 0 && m.pos == m.nscript);
	CHECK(t.arm_off == 1 && m.inbox_armed == 0); /* disarmed once the queue is empty (one-shot) */
	CHECK(m.overruns == 0 && m.polls == 0);
}

static void t_drain_cap(void)
{
	struct rkm m; struct tctx t; struct rtkl r;
	unsigned i, calls;

	setup(&m, &t, &r, 4);
	for (i = 0; i < 40; i++) rkm_push(&m, 0x30, i);   /* app endpoint, goes to the ep_rx hook */
	CHECK(rtkl_outbox_irq(&r) == (int)RTKL_DRAIN_MAX);
	CHECK(rkm_irq_outbox(&m));                         /* level line still asserted: the rest re-fires */
	calls = 1 + pump(&m, &r);
	CHECK(calls == 3 && t.ep_rx_n == 40 && rkm_pending_out(&m) == 0);
	/* with no ep_rx hook the message is counted as dropped */
	r.cfg.ep_rx = NULL;
	rkm_push(&m, 0x30, 1);
	pump(&m, &r);
	CHECK(r.rx_dropped == 1);
}

static void t_buffer_failure(void)
{
	struct rkm m; struct tctx t; struct rtkl r;

	setup(&m, &t, &r, 4);
	t.buf_fail = 1;
	rtkl_start(&r, RTKL_START_PLAIN);
	r.state = RTKL_RUNNING;                   /* focus: buffer request handling only */
	rkm_push(&m, 1, 0x0010400000000000ull);
	pump(&m, &r);
	CHECK(r.state == RTKL_FAILED && m.writes == 0);
}

static void t_wait_state_bringup(void)
{
	struct rkm m; struct tctx t; struct rtkl r;

	setup(&m, &t, &r, 4);
	script_full(&m);
	rtkl_start(&r, RTKL_START_INIT);
	CHECK(rtkl_wait_state(&r, RTKL_RUNNING, 1000) == TB_OK);   /* bring-up helper: bounded poll on the outbox */
	CHECK(m.polls > 0 && m.mismatches == 0);

	setup(&m, &t, &r, 4);                      /* silent IOP: bounded, times out */
	rtkl_start(&r, RTKL_START_INIT);
	CHECK(rtkl_wait_state(&r, RTKL_RUNNING, 1000) == TB_ERR_TIMEOUT);
	CHECK(m.polls == 1);
}

static void t_init_args(void)
{
	struct rtkl r; struct rtkl_cfg c;
	struct rkm m;
	rkm_init(&m, BASE, 4);
	memset(&c, 0, sizeof c);
	CHECK(rtkl_init(&r, &c) == TB_ERR_INVAL);
	c.ops = &m.ops;
	CHECK(rtkl_init(&r, &c) == TB_ERR_INVAL);   /* no mbox_base */
	c.mbox_base = BASE;
	CHECK(rtkl_init(&r, &c) == TB_OK);
	CHECK(rtkl_set_iop_power(&r, RTKL_PWR_SLEEP) == RTKL_ERR_STATE); /* idle: refused */
}

int main(void)
{
	t_full_session();
	t_multi_epmap_plain_start();
	t_app_ep_needs_running();
	t_version_window();
	t_attach_running_core();
	t_inbox_full_queue();
	t_drain_cap();
	t_buffer_failure();
	t_wait_state_bringup();
	t_init_args();
	if (fails) { printf("test_rtkit_lite: %d FAILED\n", fails); return 1; }
	printf("test_rtkit_lite: ok\n");
	return 0;
}
