/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_cm: see obtb_cm.h. A port of tbmon_w.c en_* and cmd_enum onto the obtb ring-0 page; the log lines carry the monitor's
 * wording so that a Windows run compares line by line with the monitor runs. */
#include <string.h>
#include "obtb_cm.h"
#include "obtb_ring0.h"
#include "tb_nhi_layout.h"
#include "cable_word.h"
#include "hpm_decode.h"

#define LOG(m, ...) (m)->io->log((m)->io->ctx, __VA_ARGS__)

static uint32_t ld32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void st32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3]; }

static uint8_t *rxd(struct obtb_cm *m, unsigned i) { return m->page + OBTB_R0_RXD + 16u * i; }
static uint8_t *txd(struct obtb_cm *m, unsigned i) { return m->page + OBTB_R0_TXD + 16u * i; }

static void rx_post(struct obtb_cm *m, unsigned i)
{
	uint64_t b = m->iova + OBTB_R0_RXB + (uint64_t)i * OBTB_R0_FRAME;
	uint8_t *d = rxd(m, i);

	st32(d + 0, (uint32_t)b);
	st32(d + 4, (uint32_t)(b >> 32));
	st32(d + 8, OBTB_R0_D_POSTED | OBTB_R0_D_INTERRUPT);
	st32(d + 12, 0);
}

static void rx_kick(struct obtb_cm *m)
{
	m->io->sync(m->io->ctx);
	m->io->wr(m->io->ctx, nhi_rx_desc(0) + NHI_DESC_INDEX, m->rx_head);
}

void obtb_cm_init(struct obtb_cm *m, const struct obtb_cm_io *io, const struct tb_ops *ops, uint8_t *page, uint64_t iova,
		  uint32_t tx_index_word)
{
	memset(m, 0, sizeof *m);
	m->io = io;
	m->page = page;
	m->iova = iova;
	m->tx = tx_index_word & 0xffffu;
	m->rx_tail = 1; /* the router-0 read consumed descriptor 0 */
	m->rx_head = OBTB_R0_NRX; /* and posted 0..3 */
	while ((m->rx_head + 1) % OBTB_CM_NENT != m->rx_tail) {
		rx_post(m, m->rx_head);
		m->rx_head = (m->rx_head + 1) % OBTB_CM_NENT;
	}
	rx_kick(m);
	m->xp.ctx = m;
	m->xp.xfer = obtb_cm_xfer;
	obcm_cfg_init(&m->cfg, ops, &m->xp, OBTB_CM_XFER_US);
}

/* 0 = sent and completed (TX consumer reached the producer), else a negative code */
int obtb_cm_tx(struct obtb_cm *m, const uint8_t *f, size_t n, unsigned pdf)
{
	unsigned slot = m->tx % OBTB_CM_NENT, next = (m->tx + 1) % OBTB_CM_NENT;
	uint64_t b = m->iova + OBTB_CM_TXB + (uint64_t)slot * OBTB_R0_FRAME, end;
	uint32_t idx = 0;
	uint8_t *d = txd(m, slot);

	if (m->stuck)
		return TB_ERR_TIMEOUT;
	if (n > OBTB_R0_FRAME)
		return TB_ERR_INVAL;
	memcpy(m->page + OBTB_CM_TXB + slot * OBTB_R0_FRAME, f, n);
	st32(d + 0, (uint32_t)b);
	st32(d + 4, (uint32_t)(b >> 32));
	st32(d + 8, (uint32_t)n | (pdf << 12) | (pdf << 16) | OBTB_R0_D_POSTED | OBTB_R0_D_INTERRUPT);
	st32(d + 12, 0);
	m->io->sync(m->io->ctx);
	m->tx = next;
	m->io->wr(m->io->ctx, nhi_tx_desc(0) + NHI_DESC_INDEX, nhi_tx_index_word((uint16_t)next, 0));
	end = m->io->now_us(m->io->ctx) + OBTB_CM_TX_US;
	for (;;) {
		idx = m->io->rd(m->io->ctx, nhi_tx_desc(0) + NHI_DESC_INDEX);
		if ((idx & 0xffffu) == next || m->io->now_us(m->io->ctx) >= end)
			break;
		m->io->pause_us(m->io->ctx, 2);
	}
	if ((idx & 0xffffu) != next) {
		m->stuck = 1;
		LOG(m, "obtb: enum: tx stuck slot=%u idx=0x%08x", slot, (unsigned)idx);
		return TB_ERR_TIMEOUT;
	}
	return TB_OK;
}

/* acks go out without the cm bit (HW tb5-w6a-7) */
static void ack_plug(struct obtb_cm *m, const struct obcm_plug *p)
{
	struct obcm_notif a;
	uint8_t f[OBCM_SHORT_FRAME];
	int n;

	memset(&a, 0, sizeof a);
	a.route = p->route & ~OBCM_ROUTE_CM;
	a.event_code = 7;
	a.adapter = p->adapter;
	a.pg = p->unplug ? OBCM_NOTIF_PG_UNPLUG : OBCM_NOTIF_PG_PLUG;
	n = obcm_encode_notif(f, sizeof f, &a);
	if (n > 0)
		(void)obtb_cm_tx(m, f, (size_t)n, OBCM_PDF_NOTIFICATION);
}

/* one received frame, if any: 1 = a frame is in buf (len, pdf), 0 = nothing completed */
static int rx_one(struct obtb_cm *m, uint8_t *buf, size_t *len, unsigned *pdf)
{
	uint32_t w = ld32(rxd(m, m->rx_tail) + 8);
	size_t n;

	if (!(w & OBTB_R0_D_DONE))
		return 0;
	n = w & 0xfffu;
	if (n > OBTB_R0_FRAME)
		n = OBTB_R0_FRAME;
	memcpy(buf, m->page + OBTB_R0_RXB + m->rx_tail * OBTB_R0_FRAME, n);
	*len = n;
	*pdf = (w >> 12) & 0xfu;
	m->rx_tail = (m->rx_tail + 1) % OBTB_CM_NENT;
	rx_post(m, m->rx_head);
	m->rx_head = (m->rx_head + 1) % OBTB_CM_NENT;
	rx_kick(m);
	return 1;
}

/* frames that are not a response: plug events (recorded, acknowledged), notifications (acknowledged when not an error), the rest */
static void side(struct obtb_cm *m, const uint8_t *f, size_t n, unsigned pdf)
{
	if (pdf == OBCM_PDF_PLUG_EVENT) {
		struct obcm_plug p;

		if (obcm_decode_plug(f, n, &p) == TB_OK) {
			if (m->nplug < OBTB_CM_NPLUG) {
				m->plug[m->nplug].route = p.route & ~OBCM_ROUTE_CM;
				m->plug[m->nplug].adapter = p.adapter;
				m->plug[m->nplug].unplug = (uint8_t)p.unplug;
			}
			m->nplug++;
			if (m->verbose)
				LOG(m, "obtb: enum: plug route=0x%llx adp=%u %s", (unsigned long long)(p.route & ~OBCM_ROUTE_CM), (unsigned)p.adapter,
				    p.unplug ? "unplug" : "plug");
			ack_plug(m, &p);
			if (m->ev) {
				m->ev_frames++;
				(void)obcm_ev_frame(m->ev, f, n, (uint8_t)pdf); /* queued only; the owner drains with obcm_ev_run outside this transaction */
			}
			return;
		}
	}
	if (pdf == OBCM_PDF_NOTIFICATION) {
		struct obcm_notif q;

		if (obcm_decode_notif(f, n, &q) == TB_OK) {
			if (q.event_code >= 0x20) { /* a notification (not an error): notification ack, pdf 4, the route header only */
				uint8_t a[12];
				uint64_t rt = q.route & ~OBCM_ROUTE_CM;
				uint32_t crc;
				unsigned k;

				for (k = 0; k < 8; k++)
					a[k] = (uint8_t)(rt >> (56 - 8 * k));
				crc = obcm_crc32c(a, 8);
				for (k = 0; k < 4; k++)
					a[8 + k] = (uint8_t)(crc >> (24 - 8 * k));
				(void)obtb_cm_tx(m, a, sizeof a, OBCM_PDF_ERROR_ACK);
			}
			m->nnotif++;
			if (m->ev && q.event_code == OBCM_NOTIF_PLUG_EVENT_DIS) {
				m->ev_frames++;
				(void)obcm_ev_frame(m->ev, f, n, (uint8_t)pdf);
			}
			if (m->verbose)
				LOG(m, "obtb: enum: notif route=0x%llx ev=0x%x adp=%u pg=%u", (unsigned long long)(q.route & ~OBCM_ROUTE_CM),
				    (unsigned)q.event_code, (unsigned)q.adapter, (unsigned)q.pg);
			return;
		}
	}
	m->nother++;
	LOG(m, "obtb: enum: frame pdf=%u len=%u %08x %08x %08x", pdf, (unsigned)n, n >= 4 ? be32(f) : 0u, n >= 8 ? be32(f + 4) : 0u,
	    n >= 12 ? be32(f + 8) : 0u);
	if (pdf == OBCM_PDF_INTER_DOMAIN_REQ && n >= 32) /* a host behind a downstream port asks (route, sequence, request type; its UUID is not logged); not answered */
		LOG(m, "obtb: enum: inter-domain request from route 0x%llx seq=%u type=%u",
		    (unsigned long long)(((uint64_t)be32(f) << 32 | be32(f + 4)) & ~OBCM_ROUTE_CM), (unsigned)(be32(f + 8) >> 27) & 3u, be32(f + 28));
}

void obtb_cm_drain(struct obtb_cm *m)
{
	uint8_t f[OBTB_R0_FRAME];
	size_t n;
	unsigned pdf;

	while (rx_one(m, f, &n, &pdf))
		side(m, f, n, pdf);
}

/* obcm_xport.xfer: one request, wait for the read / write response; an error notification meanwhile is the request's error */
int obtb_cm_xfer(void *ctx, const uint8_t *req, size_t reqlen, uint8_t pdf, uint8_t *resp, size_t cap, size_t *resplen,
		 uint8_t *resp_pdf, uint32_t timeout_us)
{
	struct obtb_cm *m = (struct obtb_cm *)ctx;
	uint8_t f[OBTB_R0_FRAME];
	size_t n;
	unsigned p;
	uint64_t end;
	int r;

	if ((r = obtb_cm_tx(m, req, reqlen, pdf)))
		return r;
	end = m->io->now_us(m->io->ctx) + timeout_us + 1;
	while (m->io->now_us(m->io->ctx) < end) {
		if (!rx_one(m, f, &n, &p)) {
			uint64_t now = m->io->now_us(m->io->ctx);

			if (m->io->wait_rx && now < end)
				m->io->wait_rx(m->io->ctx, (uint32_t)(end - now)); /* the RX0 interrupt, ceiling = the rest of the transaction's */
			else
				m->io->pause_us(m->io->ctx, 2);
			continue;
		}
		if (p == OBCM_PDF_NOTIFICATION && n >= 12 && f[11] < 0x20 && f[11] != 7) {
			side(m, f, n, p);
			p = OBCM_PDF_ERROR_ACK; /* obcm_cfg: device error, raw word kept in last_error */
			m->nreqerr++;
			if (m->verbose)
				LOG(m, "obtb: enum: error for request pdf=%u %08x %08x %08x", pdf, reqlen >= 4 ? be32(req) : 0u,
				    reqlen >= 8 ? be32(req + 4) : 0u, reqlen >= 12 ? be32(req + 8) : 0u);
		}
		if (p == pdf || p == OBCM_PDF_ERROR_ACK) {
			if (n > cap)
				n = cap;
			memcpy(resp, f, n);
			*resplen = n;
			*resp_pdf = (uint8_t)p;
			return TB_OK;
		}
		side(m, f, n, p);
	}
	return TB_ERR_TIMEOUT;
}

int obtb_cm_find_cap(struct obtb_cm *m, uint64_t route, unsigned adp, unsigned id, unsigned *off)
{
	uint32_t v;
	unsigned ptr, k;
	int r = obcm_cfg_read(&m->cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, OBCM_ADP_CS_1, 1, &v);

	*off = 0;
	if (r)
		return r;
	for (ptr = v & 0xff, k = 0; ptr && k < 16; k++) {
		if ((r = obcm_cfg_read(&m->cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, (uint16_t)ptr, 1, &v)))
			return r;
		if (((v >> 8) & 0xff) == id) {
			*off = ptr;
			return 0;
		}
		ptr = v & 0xff;
	}
	return 0;
}

/* one line per lane adapter: ADP_CS_0..4 (LCK), lane cap CS_0/CS_1 (state, width, speed), USB4 port cap CS_18/CS_19 */
static int lane(struct obtb_cm *m, uint64_t route, unsigned a, uint32_t *cs1_out, uint32_t *cs4_out)
{
	uint32_t h[8] = {0}, l[2] = {0}, u[2] = {0};
	unsigned lc = 0, uc = 0;
	int r = obcm_cfg_read(&m->cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)a, 0, 8, h);

	if (!r)
		r = obtb_cm_find_cap(m, route, a, OBCM_CAPID_LANE, &lc);
	if (!r && lc)
		r = obcm_cfg_read(&m->cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)a, (uint16_t)lc, 2, l);
	if (!r)
		r = obtb_cm_find_cap(m, route, a, OBCM_CAPID_USB4_PORT, &uc);
	if (!r && uc)
		r = obcm_cfg_read(&m->cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)a, (uint16_t)(uc + OBCM_PORTCAP_CS18), 2, u);
	LOG(m, "obtb: enum: r%llx a%u r=%d cs0-4=%08x %08x %08x %08x %08x lane@%x %08x %08x st=%u w=%u spd=%u usb4@%x cs18=%08x cs19=%08x",
	    (unsigned long long)route, a, r, h[0], h[1], h[2], h[3], h[4], lc, l[0], l[1], (l[1] >> 26) & 0xf, (l[1] >> 20) & 0x3f,
	    (l[1] >> 16) & 0xf, uc, u[0], u[1]);
	if (cs1_out)
		*cs1_out = l[1];
	if (cs4_out)
		*cs4_out = h[4];
	return r ? r : (lc ? 0 : TB_ERR_INVAL);
}

int obtb_cm_cable_word(struct obtb_cm *m, uint32_t raw)
{
	uint32_t n, word, v[3] = {0}, hdr, rb = 0;
	unsigned ptr, k, vse = 0;
	struct cable_state cs;
	int r;

	n = hpm_data_status_normalise(raw, 0);
	cable_state_from_hpm(&cs, n);
	word = cable_word_build(&cs, 0);
	if ((r = obcm_cfg_read(&m->cfg, 0, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_1, 1, &hdr)))
		return r;
	for (ptr = hdr & 0xff, k = 0; ptr && k < 16; k++) {
		if ((r = obcm_cfg_read(&m->cfg, 0, OBCM_SPACE_ROUTER, 0, (uint16_t)ptr, 1, &hdr)))
			return r;
		if ((hdr & 0xffff00u) == 0x500u) {
			vse = ptr;
			break;
		}
		ptr = hdr & 0xff;
	}
	if (!vse) {
		LOG(m, "obtb: enum: cable word: no VSE (data=0x%08x n=0x%08x word=0x%08x)", raw, n, word);
		return -2;
	}
	(void)obcm_cfg_read(&m->cfg, 0, OBCM_SPACE_ROUTER, 0, (uint16_t)vse, 3, v);
	r = 0;
	if (v[1] != word)
		r = obcm_cfg_write(&m->cfg, 0, OBCM_SPACE_ROUTER, 0, (uint16_t)(vse + 1), 1, &word);
	(void)obcm_cfg_read(&m->cfg, 0, OBCM_SPACE_ROUTER, 0, (uint16_t)(vse + 1), 1, &rb);
	LOG(m, "obtb: enum: cable word data=0x%08x n=0x%08x conn=%d gen=%d spd=%d orient=%d active=%d asym=%d word=0x%08x vse@0x%x %08x %08x %08x write r=%d readback=0x%08x",
	    raw, n, cs.connected, cs.cio_generation, cs.cable_speed, cs.orientation, cs.active, cs.asymmetric, word, vse, v[0], v[1], v[2], r, rb);
	return r;
}

static void hex_into(char *s, size_t cap, size_t *l, uint64_t v, unsigned min)
{
	char t[17];
	unsigned n = 0;

	do {
		t[n++] = "0123456789abcdef"[v & 0xf];
		v >>= 4;
	} while ((v || n < min) && n < 16);
	while (n && *l + 1 < cap)
		s[(*l)++] = t[--n];
	s[*l] = 0;
}

static void ch_into(char *s, size_t cap, size_t *l, char c)
{
	if (*l + 1 < cap)
		s[(*l)++] = c;
	s[*l] = 0;
}

void obtb_cm_release(struct obtb_cm *m, struct obcm_enum *e)
{
	if (m->pol) {
		obcm_policy_destroy(m->pol);
		m->pol = NULL;
	}
	if (e)
		obcm_enum_destroy(e);
}

int obtb_cm_topo_ok(const struct obcm_enum *e)
{
	unsigned i;

	for (i = 1; i < e->nrt && i < OBCM_ENUM_MAX_ROUTERS; i++)
		if (e->rt[i].used && !e->rt[i].is_host && e->rt[i].parent == 0 && e->rt[i].configured)
			return 1;
	return 0;
}

/* " <name>=<adapter>,<adapter>" of one adapter type, nothing when the router has none */
static void adps_into(char *s, size_t cap, size_t *l, const struct obcm_router *r, uint32_t type, const char *name)
{
	unsigned a, n = 0;

	for (a = 1; a <= r->max_adapter && a < OBCM_ENUM_MAX_ADAPTERS; a++) {
		if (!r->ad[a].present || (r->ad[a].type & OBCM_ADP_TYPE_MASK) != type)
			continue;
		if (!n++) {
			const char *p;

			ch_into(s, cap, l, ' ');
			for (p = name; *p; p++)
				ch_into(s, cap, l, *p);
			ch_into(s, cap, l, '=');
		} else {
			ch_into(s, cap, l, ',');
		}
		if (a >= 10)
			ch_into(s, cap, l, (char)('0' + a / 10));
		ch_into(s, cap, l, (char)('0' + a % 10));
	}
}

int obtb_cm_enum(struct obtb_cm *m, const struct obcm_host_static *hs, int have_hpm, uint32_t hpm_raw, struct obcm_enum **out_e,
		 struct obtb_cm_res *res)
{
	uint32_t rcs[8] = {0}, d[5] = {0}, cs1 = 0, cs4 = 0, last = 0xffffffffu;
	unsigned i, st = 0, plug1 = 0, nerr = 0, nok = 0, lc = 0;
	uint64_t t0 = m->io->now_us(m->io->ctx), end, t_up = 0;
	struct obcm_enum *e;
	int r;

	memset(res, 0, sizeof *res);
	*out_e = NULL;
	obtb_cm_drain(m);
	r = obcm_cfg_read(&m->cfg, 0, OBCM_SPACE_ROUTER, 0, 0, 8, rcs);
	LOG(m, "obtb: enum: host cs0-7 r=%d %08x %08x %08x %08x %08x %08x %08x %08x", r, rcs[0], rcs[1], rcs[2], rcs[3], rcs[4], rcs[5], rcs[6], rcs[7]);
	if (r) {
		res->stage = "host-read";
		goto fail;
	}
	if (!(rcs[3] & OBCM_CS3_VALID)) { /* topology ID valid + CM version (HW tb5-w6a-2) */
		uint32_t w[4];

		w[0] = rcs[1];
		w[1] = rcs[2];
		w[2] = rcs[3] | OBCM_CS3_VALID;
		w[3] = (rcs[4] & ~(0xffu << OBCM_CS4_CM_VERSION_SHIFT)) | (OBCM_CM_VERSION << OBCM_CS4_CM_VERSION_SHIFT);
		r = obcm_cfg_write(&m->cfg, 0, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_1, 4, w);
		(void)obcm_cfg_read(&m->cfg, 0, OBCM_SPACE_ROUTER, 0, 0, 8, rcs);
		LOG(m, "obtb: enum: host configure r=%d -> cs3=%08x cs4=%08x cs6=%08x t=%lluus", r, rcs[3], rcs[4], rcs[6],
		    (unsigned long long)(m->io->now_us(m->io->ctx) - t0));
		if (r) {
			res->stage = "host-configure";
			goto fail;
		}
	}
	if (have_hpm)
		(void)obtb_cm_cable_word(m, hpm_raw);
	else
		LOG(m, "obtb: enum: cable word not written (no data status word, %s)", "HpmDataStatus absent");
	obtb_cm_drain(m);
	for (i = 1; i <= 2; i++)
		(void)lane(m, 0, i, i == 1 ? &cs1 : NULL, i == 1 ? &cs4 : NULL);
	for (i = 1; i <= 2; i++) {
		uint32_t v;

		if (obcm_cfg_read(&m->cfg, 0, OBCM_SPACE_ADAPTER, (uint8_t)i, OBCM_ADP_CS_4, 1, &v) == TB_OK && (v & OBCM_ADP_CS_4_LCK)) {
			v &= ~OBCM_ADP_CS_4_LCK;
			r = obcm_cfg_write(&m->cfg, 0, OBCM_SPACE_ADAPTER, (uint8_t)i, OBCM_ADP_CS_4, 1, &v);
			LOG(m, "obtb: enum: unlock host a%u -> 0x%08x r=%d", i, v, r);
		}
	}
	/* link wait: the lane state of host adapter 1, or a plug event for it; poll interval 1 ms, ceiling OBTB_CM_LINK_US */
	end = m->io->now_us(m->io->ctx) + OBTB_CM_LINK_US;
	(void)obtb_cm_find_cap(m, 0, 1, OBCM_CAPID_LANE, &lc);
	while (lc && m->io->now_us(m->io->ctx) < end && !m->stuck) {
		obtb_cm_drain(m);
		for (i = 0; i < m->nplug && i < OBTB_CM_NPLUG; i++)
			if (m->plug[i].route == 0 && m->plug[i].adapter == 1 && !m->plug[i].unplug)
				plug1 = 1;
		if ((r = obcm_cfg_read(&m->cfg, 0, OBCM_SPACE_ADAPTER, 1, (uint16_t)(lc + 1), 1, &cs1))) {
			if (nerr == 0 || (nerr + 1) % 50 == 0)
				LOG(m, "obtb: enum: host a1 lane read r=%d n=%u", r, nerr + 1);
			nerr++;
			continue;
		}
		if (nerr && !nok++)
			LOG(m, "obtb: enum: host a1 lane reads answer again after %u errors", nerr);
		st = (cs1 >> 26) & 0xf;
		if (cs1 != last) {
			LOG(m, "obtb: enum: host a1 lane cs1=0x%08x st=%u w=%u spd=%u t=%lluus", cs1, st, (cs1 >> 20) & 0x3f, (cs1 >> 16) & 0xf,
			    (unsigned long long)(m->io->now_us(m->io->ctx) - t0));
			last = cs1;
		}
		if ((st >= OBCM_LANE_STATE_CL0 && st <= OBCM_LANE_STATE_UP_MAX) || plug1) {
			t_up = m->io->now_us(m->io->ctx) - t0;
			break;
		}
		m->io->pause_us(m->io->ctx, 1000);
	}
	obtb_cm_drain(m);
	res->lane_st = st;
	res->plug1 = (int)plug1;
	r = obcm_cfg_read(&m->cfg, 1, OBCM_SPACE_ROUTER, 0, 0, 5, d);
	res->last_error = m->cfg.last_error;
	LOG(m, "obtb: enum: route 0x1 cs0-4 r=%d last_error=0x%08x %08x %08x %08x %08x %08x link st=%u plug1=%u up_t=%lluus plugs=%u notifs=%u", r,
	    m->cfg.last_error, d[0], d[1], d[2], d[3], d[4], st, plug1, (unsigned long long)t_up, m->nplug, m->nnotif);
	if (r) {
		res->stage = "device-read";
		LOG(m, "obtb: TBV H7 FAIL stage=device-read route=0x1 r=%d last_error=0x%08x lane_st=%u plug1=%u host_a1_cs4=0x%08x", r, m->cfg.last_error,
		    st, plug1, cs4);
		res->r = r;
		return r;
	}
	res->h7 = 1;
	res->vid = (uint16_t)(d[0] & 0xffff);
	res->did = (uint16_t)(d[0] >> 16);
	/* H8: the chain, with the connection manager (tbcore/obcm_enum) */
	if (!hs || !hs->nports || !hs->portmap) {
		res->stage = "adt";
		LOG(m, "obtb: TBV H7 PASS route=0x1 vid=%04x did=%04x; TBV H8 FAIL stage=adt", res->vid, res->did);
		return TB_ERR_INVAL;
	}
	e = obcm_enum_create(&m->cfg, NULL);
	if (!e) {
		res->stage = "alloc";
		LOG(m, "obtb: TBV H7 PASS route=0x1 vid=%04x did=%04x; TBV H8 FAIL stage=alloc", res->vid, res->did);
		return TB_ERR_NOMEM;
	}
	/* the TMU setup runs inside the enumeration, before CV (macOS linkAll order; tbmon `tb enum` default, HW tb5dp-s5) */
	if (m->pol) {
		obcm_policy_destroy(m->pol);
		m->pol = NULL;
	}
	if (!m->no_tmu) {
		m->pol = obcm_policy_create(e, NULL);
		if (m->pol)
			obcm_policy_attach_tmu(m->pol);
	}
	LOG(m, "obtb: enum: TMU inside the enumeration (before CV, macOS order): %s", m->no_tmu ? "off (lab switch)" : m->pol ? "on" : "alloc failed, off");
	r = obcm_enum_run(e, hs);
	obtb_cm_drain(m);
	res->r = r;
	if (m->pol) {
		static const char *const post[] = {"none", "done", "skip-vendor", "skip-nohost", "skip-tspi", "timeout"};

		for (i = 1; i < e->nrt && i < OBCM_ENUM_MAX_ROUTERS; i++)
			if (e->rt[i].used)
				LOG(m, "obtb: enum: tmu r%llx mode %u post %s root_ns 0x%llx", (unsigned long long)e->rt[i].route, m->pol->tmu_mode[i],
				    post[m->pol->tmu_post[i] < 6 ? m->pol->tmu_post[i] : 0], (unsigned long long)m->pol->tmu_post_ns[i]);
		LOG(m, "obtb: enum: tmu host_cap 0x%x nocap %u unsup %u failed %u", e->rt[0].tmu_cap, m->pol->tmu_nocap, m->pol->tmu_unsup, m->pol->tmu_failed);
	}
	LOG(m, "obtb: enum: obcm_enum_run r=%d routers=%u lost=%u unsupported=%u bonded=%u last_error=%d plugs=%u notifs=%u reqerr=%u other=%u t=%lluus",
	    r, e->nrt, e->lost, e->unsupported, e->bonded, e->last_error, m->nplug, m->nnotif, m->nreqerr, m->nother,
	    (unsigned long long)(m->io->now_us(m->io->ctx) - t0));
	{
		size_t l = 0;

		res->ids[0] = 0;
		for (i = 0; i < e->nrt && i < OBCM_ENUM_MAX_ROUTERS; i++) {
			const struct obcm_router *rt = &e->rt[i];

			if (!rt->used)
				continue;
			LOG(m, "obtb: enum: router %u route=0x%llx depth=%u vid=%04x did=%04x up=%u max=%u v2=%u drom=%u vendor=%04x model=%04x configured=%u", i,
			    (unsigned long long)rt->route, rt->depth, rt->vid, rt->did, rt->upstream, rt->max_adapter, rt->v2, rt->drom_ok, rt->vendor_id,
			    rt->model_id, rt->configured);
			if (!rt->is_host) {
				ch_into(res->ids, sizeof res->ids, &l, ' ');
				hex_into(res->ids, sizeof res->ids, &l, rt->route, 1);
				ch_into(res->ids, sizeof res->ids, &l, '=');
				hex_into(res->ids, sizeof res->ids, &l, rt->vid, 4);
				ch_into(res->ids, sizeof res->ids, &l, ':');
				hex_into(res->ids, sizeof res->ids, &l, rt->did, 4);
				res->devs++;
				if (rt->parent == 0) { /* the router at the port: the tunnel ends come from these types, whatever the device is */
					char t[96];
					size_t tl = 0;

					t[0] = 0;
					adps_into(t, sizeof t, &tl, rt, OBCM_ADP_PCIE_UP, "pcie-up");
					adps_into(t, sizeof t, &tl, rt, OBCM_ADP_USB3_UP, "usb3-up");
					adps_into(t, sizeof t, &tl, rt, OBCM_ADP_DP_OUT, "dp-out");
					LOG(m, "obtb: enum: router %u adapters%s", i, tl ? t : " none");
				}
			}
		}
	}
	res->h8 = obtb_cm_topo_ok(e);
	if (!res->h8)
		res->stage = "routers";
	LOG(m, "obtb: TBV H7 PASS route=0x1 vid=%04x did=%04x; TBV H8 %s routers=%u%s r=%d", res->vid, res->did, res->h8 ? "PASS" : "FAIL", res->devs,
	    res->ids, r);
	*out_e = e;
	return res->h8 ? 0 : (r ? r : TB_ERR_INVAL);
fail:
	res->r = r;
	res->last_error = m->cfg.last_error;
	LOG(m, "obtb: TBV H7 FAIL stage=%s r=%d last_error=0x%08x", res->stage, r, m->cfg.last_error);
	return r ? r : TB_ERR_INVAL;
}
