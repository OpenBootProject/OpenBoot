/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* rtkit_lite.c: see rtkit_lite.h for labels, sources and the performance contract. */
#include <string.h>
#include "rtkit_lite.h"

#define MSG_TYPE_SHIFT 52u            /* management / crashlog / syslog / ioreport type field start */
#define MSG_TYPE_MASK 0xffu           /* 8 bits, bits 59:52 (INFERRED width; ciof decodes 4 bits at 55:52) */
#define IOVA_MASK 0x00000fffffffffffull /* buffer request iova, bits 43:0 (INFERRED) */
#define ST_STATE_MASK 0xffffu         /* power state value, bits 15:0 (INFERRED) */

static uint32_t rd(const struct rtkl *r, uint32_t off) { return r->cfg.ops->read32(r->cfg.ops->ctx, r->cfg.mbox_base + off); }
static void wr(const struct rtkl *r, uint32_t off, uint32_t v) { r->cfg.ops->write32(r->cfg.ops->ctx, r->cfg.mbox_base + off, v); }

static uint64_t mtype(uint64_t msg) { return (msg >> MSG_TYPE_SHIFT) & MSG_TYPE_MASK; }
static uint64_t mk(uint64_t type, uint64_t rest) { return (type << MSG_TYPE_SHIFT) | rest; }

/* One hardware send; RTKL_ERR_BUSY when the inbox is full. */
static int tx_hw(struct rtkl *r, uint8_t ep, uint64_t m0)
{
	if (rd(r, RTKL_A2I_CTRL) & RTKL_CTRL_FULL) return RTKL_ERR_BUSY;
	wr(r, RTKL_A2I_SEND0, (uint32_t)m0);
	wr(r, RTKL_A2I_SEND0 + 4, (uint32_t)(m0 >> 32));
	wr(r, RTKL_A2I_SEND1, ep);
	r->tx_total++;
	return TB_OK;
}

static void arm_inbox(struct rtkl *r, int on)
{
	if (r->inbox_armed == on) return;
	r->inbox_armed = on;
	if (r->cfg.inbox_irq) r->cfg.inbox_irq(r->cfg.cb_ctx, on);
}

int rtkl_send(struct rtkl *r, uint8_t ep, uint64_t msg0)
{
	unsigned tail;
	int rc;

	if (ep >= RTKL_EP_APP_START && r->state != RTKL_RUNNING) return RTKL_ERR_STATE;
	if (r->tx_n == 0) {
		rc = tx_hw(r, ep, msg0);
		if (rc != RTKL_ERR_BUSY) return rc;
	}
	if (r->tx_n >= RTKL_TXQ) return RTKL_ERR_BUSY;
	tail = (r->tx_head + r->tx_n) % RTKL_TXQ;
	r->txq[tail].m0 = msg0;
	r->txq[tail].ep = ep;
	r->tx_n++;
	r->tx_queued++;
	arm_inbox(r, 1);
	return TB_OK;
}

int rtkl_inbox_irq(struct rtkl *r)
{
	int n = 0;

	r->irq_calls++;
	while (r->tx_n) {
		if (tx_hw(r, r->txq[r->tx_head].ep, r->txq[r->tx_head].m0) != TB_OK) break;
		r->tx_head = (r->tx_head + 1) % RTKL_TXQ;
		r->tx_n--;
		n++;
	}
	if (r->tx_n == 0) arm_inbox(r, 0); /* one-shot, like macOS _inboxHandler) */
	return n;
}

static void fail(struct rtkl *r)
{
	r->state = RTKL_FAILED;
}

static void mgmt_send(struct rtkl *r, uint64_t type, uint64_t rest)
{
	(void)rtkl_send(r, RTKL_EP_MGMT, mk(type, rest));
}

static void try_ap_on(struct rtkl *r)
{
	if (!r->epmap_done || r->ap_sent) return;
	if (r->need_iop_ack && (r->iop_pwr & 0xffu) != RTKL_PWR_ON) return;
	r->ap_sent = 1;
	mgmt_send(r, RTKL_MGMT_AP_PWR, RTKL_PWR_ON);
}

static void ep_start(struct rtkl *r, uint8_t ep)
{
	mgmt_send(r, RTKL_MGMT_STARTEP, ((uint64_t)ep << 32) | 2u); /* flag bit 1 = start */
}

int rtkl_ep_advertised(const struct rtkl *r, uint8_t ep)
{
	return (r->ep_map[ep >> 5] >> (ep & 31u)) & 1u;
}

static void rx_hello(struct rtkl *r, uint64_t msg)
{
	uint32_t min = (uint32_t)(msg & 0xffffu), max = (uint32_t)((msg >> 16) & 0xffffu);
	uint32_t want = max < RTKL_VER_MAX ? max : RTKL_VER_MAX;

	if (r->state != RTKL_WAIT_HELLO) { r->rx_dropped++; return; }
	if (min > RTKL_VER_MAX || max < RTKL_VER_MIN) { fail(r); return; }
	r->version = (uint8_t)want;
	mgmt_send(r, RTKL_MGMT_HELLO_ACK, ((uint64_t)want << 16) | want);
	r->state = RTKL_WAIT_EPMAP;
}

static void rx_epmap(struct rtkl *r, uint64_t msg)
{
	uint32_t base = (uint32_t)((msg >> 32) & 7u), bits = (uint32_t)msg;
	uint64_t last = (msg >> 51) & 1u;
	uint8_t ep;
	static const uint8_t sys[] = { RTKL_EP_CRASHLOG, RTKL_EP_SYSLOG, RTKL_EP_DEBUG, RTKL_EP_IOREPORT, RTKL_EP_OSLOG };
	unsigned i;

	if (r->state != RTKL_WAIT_EPMAP) { r->rx_dropped++; return; }
	r->ep_map[base] |= bits;
	mgmt_send(r, RTKL_MGMT_EPMAP, ((uint64_t)base << 32) | (last ? (1ull << 51) : 1u)); /* LAST, or MORE = bit 0 */
	if (!last) return;
	for (i = 0; i < sizeof sys; i++) { /* ascending order of endpoint number: 1, 2, 3, 4, 8 */
		ep = sys[i];
		if (rtkl_ep_advertised(r, ep)) ep_start(r, ep);
	}
	r->epmap_done = 1;
	r->state = RTKL_WAIT_PWR;
	try_ap_on(r);
}

static void rx_mgmt(struct rtkl *r, uint64_t msg)
{
	uint32_t st = (uint32_t)(msg & ST_STATE_MASK);

	switch (mtype(msg)) {
	case RTKL_MGMT_HELLO: rx_hello(r, msg); break;
	case RTKL_MGMT_EPMAP: rx_epmap(r, msg); break;
	case RTKL_MGMT_IOP_PWR_ACK:
		r->iop_pwr = st;
		try_ap_on(r);
		break;
	case RTKL_MGMT_AP_PWR:
		r->ap_pwr = st;
		if (st == RTKL_PWR_ON && r->state == RTKL_WAIT_PWR) r->state = RTKL_RUNNING;
		break;
	default: r->rx_dropped++; break;
	}
}

/* Shared buffer request. Layout of crashlog / syslog / ioreport: size in pages bits 51:44, iova bits 43:0;
 * oslog: type bits 63:56, size bits 55:36, iova >> 12 bits 35:0 (all INFERRED, public RTKit). */
static void rx_buf(struct rtkl *r, uint8_t ep, uint64_t msg, struct rtkl_buf *b)
{
	uint32_t size;
	uint64_t req, got = 0, reply;
	int rc;

	if (ep == RTKL_EP_OSLOG) {
		size = (uint32_t)((msg >> 36) & 0xfffffu);
		req = (msg & 0xfffffffffull) << 12;
	} else {
		size = (uint32_t)(((msg >> 44) & 0xffu) << 12);
		req = msg & IOVA_MASK;
	}
	if (!r->cfg.buf_get) { fail(r); return; }
	rc = r->cfg.buf_get(r->cfg.cb_ctx, ep, size, req, &got);
	if (rc != TB_OK || (ep != RTKL_EP_OSLOG && (got & ~IOVA_MASK))) { fail(r); return; }
	b->iova = got;
	b->size = size;
	if (ep == RTKL_EP_OSLOG) reply = (1ull << 56) | ((uint64_t)size << 36) | (got >> 12);
	else reply = mk(1, ((uint64_t)(size >> 12) << 44) | got);
	(void)rtkl_send(r, ep, reply);
}

static void rx_crashlog(struct rtkl *r, uint64_t msg)
{
	if (mtype(msg) != 1) { r->rx_dropped++; return; }
	if (!r->crash_buf.size) { rx_buf(r, RTKL_EP_CRASHLOG, msg, &r->crash_buf); return; }
	r->state = RTKL_CRASHED;
	if (r->cfg.crashed) r->cfg.crashed(r->cfg.cb_ctx, r->crash_buf.iova, r->crash_buf.size);
}

static void rx_syslog(struct rtkl *r, uint64_t msg)
{
	uint8_t idx = (uint8_t)msg;

	switch (mtype(msg)) {
	case 1: rx_buf(r, RTKL_EP_SYSLOG, msg, &r->sys_buf); break;
	case 8: /* init: entries bits 7:0, entry message size bits 31:24 (INFERRED); no reply */
		r->syslog_n = (uint32_t)(msg & 0xffu);
		r->syslog_size = (uint32_t)((msg >> 24) & 0xffu);
		break;
	case 5: /* one entry ready: hand the index to the client, then echo the message back as the ack */
		if (r->sys_buf.size && idx < r->syslog_n && r->cfg.syslog) r->cfg.syslog(r->cfg.cb_ctx, idx, r->syslog_n, r->syslog_size);
		(void)rtkl_send(r, RTKL_EP_SYSLOG, msg);
		break;
	default: r->rx_dropped++; break;
	}
}

static void dispatch(struct rtkl *r, uint8_t ep, uint64_t msg)
{
	r->rx_total++;
	switch (ep) {
	case RTKL_EP_MGMT: rx_mgmt(r, msg); break;
	case RTKL_EP_CRASHLOG: rx_crashlog(r, msg); break;
	case RTKL_EP_SYSLOG: rx_syslog(r, msg); break;
	case RTKL_EP_IOREPORT:
		if (mtype(msg) == 1) rx_buf(r, ep, msg, &r->io_buf);
		else if (mtype(msg) == 8 || mtype(msg) == 0xc) (void)rtkl_send(r, ep, msg); /* must be echoed (INFERRED) */
		else r->rx_dropped++;
		break;
	case RTKL_EP_OSLOG:
		if (((msg >> 56) & 0xffu) == 1) rx_buf(r, ep, msg, &r->os_buf); else r->rx_dropped++;
		break;
	default:
		if (r->cfg.ep_rx) r->cfg.ep_rx(r->cfg.cb_ctx, ep, msg); else r->rx_dropped++;
		break;
	}
}

/* Pop one message; TB_ERR_TIMEOUT-free: returns 0 when the outbox is empty. */
static int rx_pop(struct rtkl *r, uint8_t *ep, uint64_t *msg)
{
	uint32_t lo, hi, m1;

	if (rd(r, RTKL_I2A_CTRL) & RTKL_CTRL_EMPTY) return 0;
	lo = rd(r, RTKL_I2A_RECV0);
	hi = rd(r, RTKL_I2A_RECV0 + 4);
	m1 = rd(r, RTKL_I2A_RECV1); /* pops */
	*msg = ((uint64_t)hi << 32) | lo;
	*ep = (uint8_t)m1;
	return 1;
}

int rtkl_outbox_irq(struct rtkl *r)
{
	int n = 0;
	uint8_t ep;
	uint64_t msg;

	r->irq_calls++;
	while ((unsigned)n < RTKL_DRAIN_MAX && rx_pop(r, &ep, &msg)) {
		dispatch(r, ep, msg);
		n++;
	}
	return n;
}

int rtkl_init(struct rtkl *r, const struct rtkl_cfg *cfg)
{
	if (!r || !cfg || !cfg->ops || !cfg->ops->read32 || !cfg->ops->write32 || !cfg->mbox_base) return TB_ERR_INVAL;
	memset(r, 0, sizeof *r);
	r->cfg = *cfg;
	return TB_OK;
}

void rtkl_reset(struct rtkl *r)
{
	struct rtkl_cfg c = r->cfg;
	int armed = r->inbox_armed;

	memset(r, 0, sizeof *r);
	r->cfg = c;
	if (armed && c.inbox_irq) c.inbox_irq(c.cb_ctx, 0);
}

int rtkl_start(struct rtkl *r, int flags)
{
	if (r->state != RTKL_IDLE) return RTKL_ERR_STATE;
	r->state = RTKL_WAIT_HELLO;
	r->need_iop_ack = (flags & RTKL_START_INIT) != 0;
	if (r->need_iop_ack) mgmt_send(r, RTKL_MGMT_IOP_PWR, RTKL_PWR_INIT);
	return TB_OK;
}

int rtkl_attach(struct rtkl *r, uint64_t run_addr, uint32_t run_mask)
{
	unsigned i;
	uint8_t ep;
	uint64_t msg;

	if (r->state != RTKL_IDLE) return RTKL_ERR_STATE; /* a session is live (or must be reset first) */
	if (!run_addr || !run_mask) return RTKL_ERR_STATE;
	if (!(r->cfg.ops->read32(r->cfg.ops->ctx, run_addr) & run_mask)) return RTKL_ERR_STATE; /* core not running */
	for (i = 0; i < RTKL_DRAIN_MAX * 4u; i++) /* drain the stale outbox, bounded */
		if (!rx_pop(r, &ep, &msg)) break;
	if (i == RTKL_DRAIN_MAX * 4u) return TB_ERR_TIMEOUT; /* the outbox never empties: not our session */
	return rtkl_start(r, RTKL_START_INIT);
}

int rtkl_set_ap_power(struct rtkl *r, uint32_t state)
{
	if (state == RTKL_PWR_ON && (r->ap_sent || r->ap_pwr == RTKL_PWR_ON)) return RTKL_ERR_STATE; 
	if (state != RTKL_PWR_ON && r->state != RTKL_RUNNING) return RTKL_ERR_STATE;
	if (state != RTKL_PWR_ON) r->ap_sent = 0;
	else r->ap_sent = 1;
	return rtkl_send(r, RTKL_EP_MGMT, mk(RTKL_MGMT_AP_PWR, state));
}

int rtkl_set_iop_power(struct rtkl *r, uint32_t state)
{
	if (r->state == RTKL_IDLE) return RTKL_ERR_STATE;
	return rtkl_send(r, RTKL_EP_MGMT, mk(RTKL_MGMT_IOP_PWR, state));
}

int rtkl_wait_state(struct rtkl *r, int want, uint32_t timeout_us)
{
	unsigned i;
	int rc;

	for (i = 0; i < 64; i++) {
		if (r->state == want) return TB_OK;
		if (r->state == RTKL_FAILED || r->state == RTKL_CRASHED) return RTKL_ERR_PROTO;
		rc = r->cfg.ops->poll32(r->cfg.ops->ctx, r->cfg.mbox_base + RTKL_I2A_CTRL, RTKL_CTRL_EMPTY, 0, timeout_us);
		if (rc != TB_OK) return rc;
		(void)rtkl_outbox_irq(r);
	}
	return r->state == want ? TB_OK : TB_ERR_TIMEOUT;
}
