/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obcm_pkt.c: libobcm packet layer. See obcm_pkt.h for the evidence conventions.
 * Portable C99, no globals, no allocation. */
#include <string.h>
#include "obcm_pkt.h"

static uint32_t get_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

/* Bitwise, not table driven: control packets are rare (bring-up, hot-plug) and a table would be a
 * global. Same algorithm as the Windows USB4 host router driver: per byte xor into the
 * low byte, 8 shift steps with the reflected polynomial, final invert. */
uint32_t obcm_crc32c(const uint8_t *p, size_t n)
{
	uint32_t c = OBCM_CRC32C_INIT;
	unsigned i;

	while (n--) {
		c ^= *p++;
		for (i = 0; i < 8; i++)
			c = (c & 1u) ? (c >> 1) ^ OBCM_CRC32C_POLY : c >> 1;
	}
	return ~c;
}

/* ---- route string ---- */

static unsigned level_shift(unsigned level)
{
	return level < 4 ? level * 8u : 32u + (level - 4) * 8u;
}

unsigned obcm_route_level(uint64_t route, unsigned level)
{
	if (level >= OBCM_ROUTE_MAX_DEPTH)
		return 0;
	return (unsigned)((route >> level_shift(level)) & 0x3fu);
}

unsigned obcm_route_depth(uint64_t route)
{
	unsigned d = 0;

	while (d < OBCM_ROUTE_MAX_DEPTH && obcm_route_level(route, d) != 0)
		d++;
	return d;
}

/* Valid = no bits outside the seven 6-bit levels and the cm flag, and no non-zero level after a zero one. */
int obcm_route_valid(uint64_t route)
{
	unsigned d = obcm_route_depth(route), i;
	uint64_t used = OBCM_ROUTE_CM;

	for (i = 0; i < OBCM_ROUTE_MAX_DEPTH; i++)
		used |= (uint64_t)0x3f << level_shift(i);
	if (route & ~used)
		return 0;
	for (i = d; i < OBCM_ROUTE_MAX_DEPTH; i++)
		if (obcm_route_level(route, i))
			return 0;
	return 1;
}

int obcm_route_from_path(const uint8_t *adapters, unsigned n, uint64_t *route)
{
	uint64_t r = 0;
	unsigned i;

	if (n > OBCM_ROUTE_MAX_DEPTH || (n && !adapters))
		return TB_ERR_INVAL;
	for (i = 0; i < n; i++) {
		if (adapters[i] == 0 || adapters[i] > 63)
			return TB_ERR_INVAL;
		r |= (uint64_t)adapters[i] << level_shift(i);
	}
	*route = r;
	return TB_OK;
}

/* ---- encode ---- */

static int hdr_ok(const struct obcm_hdr *h, unsigned min_ndw)
{
	return h && obcm_route_valid(h->route) && h->space <= 3 && h->adapter <= 63 &&
	       h->offset <= OBCM_HDR_OFF_MASK && h->ndw >= min_ndw && h->ndw <= OBCM_MAX_DWORDS &&
	       h->seq <= 3;
}

static uint32_t hdr_word(const struct obcm_hdr *h)
{
	return ((uint32_t)h->offset & OBCM_HDR_OFF_MASK) << OBCM_HDR_OFF_SHIFT |
	       ((uint32_t)h->ndw & OBCM_HDR_LEN_MASK) << OBCM_HDR_LEN_SHIFT |
	       ((uint32_t)h->adapter & OBCM_HDR_ADP_MASK) << OBCM_HDR_ADP_SHIFT |
	       ((uint32_t)h->space & OBCM_HDR_SPC_MASK) << OBCM_HDR_SPC_SHIFT |
	       ((uint32_t)h->seq & OBCM_HDR_SEQ_MASK) << OBCM_HDR_SEQ_SHIFT;
}

static void put_route(uint8_t *p, uint64_t route)
{
	put_be32(p, (uint32_t)(route >> 32));
	put_be32(p + 4, (uint32_t)route);
}

static uint64_t get_route(const uint8_t *p)
{
	return ((uint64_t)get_be32(p) << 32) | get_be32(p + 4);
}

/* Seal a frame of `len` bytes: CRC32C over len-4 bytes, stored big-endian in the last dword. */
static int seal(uint8_t *buf, size_t len)
{
	put_be32(buf + len - 4, obcm_crc32c(buf, len - 4));
	return (int)len;
}

static int encode_cfg(uint8_t *buf, size_t cap, const struct obcm_hdr *h, const uint32_t *data,
		      unsigned ndata, unsigned min_ndw)
{
	size_t len = OBCM_FRAME_FIXED + 4u * ndata, i;

	if (!buf || !hdr_ok(h, min_ndw) || len > cap || len > OBCM_FRAME_MAX || (ndata && !data))
		return TB_ERR_INVAL;
	put_route(buf, h->route);
	put_be32(buf + 8, hdr_word(h));
	for (i = 0; i < ndata; i++)
		put_be32(buf + 12 + 4 * i, data[i]);
	return seal(buf, len);
}

int obcm_encode_read_req(uint8_t *buf, size_t cap, const struct obcm_hdr *h)
{
	return encode_cfg(buf, cap, h, NULL, 0, 1);
}

int obcm_encode_write_req(uint8_t *buf, size_t cap, const struct obcm_hdr *h, const uint32_t *data)
{
	if (!h)
		return TB_ERR_INVAL;
	return encode_cfg(buf, cap, h, data, h->ndw, 1);
}

int obcm_encode_read_resp(uint8_t *buf, size_t cap, const struct obcm_hdr *h, const uint32_t *data)
{
	if (!h)
		return TB_ERR_INVAL;
	return encode_cfg(buf, cap, h, data, h->ndw, 1);
}

int obcm_encode_write_resp(uint8_t *buf, size_t cap, const struct obcm_hdr *h)
{
	return encode_cfg(buf, cap, h, NULL, 0, 0);
}

int obcm_encode_notif(uint8_t *buf, size_t cap, const struct obcm_notif *n)
{
	if (!buf || !n || cap < OBCM_SHORT_FRAME || !obcm_route_valid(n->route) || n->adapter > 63 || n->pg > 3)
		return TB_ERR_INVAL;
	put_route(buf, n->route);
	put_be32(buf + 8, (uint32_t)n->event_code | (uint32_t)n->adapter << 8 | (uint32_t)n->pg << 30);
	return seal(buf, OBCM_SHORT_FRAME);
}

int obcm_encode_plug(uint8_t *buf, size_t cap, const struct obcm_plug *p)
{
	if (!buf || !p || cap < OBCM_SHORT_FRAME || !obcm_route_valid(p->route) || p->adapter > 63 || p->unplug > 1)
		return TB_ERR_INVAL;
	put_route(buf, p->route);
	put_be32(buf + 8, (uint32_t)p->adapter | (uint32_t)p->unplug << 31);
	return seal(buf, OBCM_SHORT_FRAME);
}

int obcm_encode_errack(uint8_t *buf, size_t cap, const struct obcm_errack *e)
{
	if (!buf || !e || cap < OBCM_SHORT_FRAME || !obcm_route_valid(e->route))
		return TB_ERR_INVAL;
	put_route(buf, e->route);
	put_be32(buf + 8, e->raw);
	return seal(buf, OBCM_SHORT_FRAME);
}

/* ---- decode ---- */

/* Common checks: size is a dword multiple within 16..256 and the CRC matches. */
static int frame_ok(const uint8_t *buf, size_t len)
{
	if (!buf || len < OBCM_FRAME_FIXED || len > OBCM_FRAME_MAX || (len & 3u))
		return OBCM_ERR_LEN;
	if (get_be32(buf + len - 4) != obcm_crc32c(buf, len - 4))
		return OBCM_ERR_CRC;
	return TB_OK;
}

static void hdr_parse(const uint8_t *buf, struct obcm_hdr *h)
{
	uint32_t w = get_be32(buf + 8);

	h->route = get_route(buf);
	h->offset = (uint16_t)((w >> OBCM_HDR_OFF_SHIFT) & OBCM_HDR_OFF_MASK);
	h->ndw = (uint8_t)((w >> OBCM_HDR_LEN_SHIFT) & OBCM_HDR_LEN_MASK);
	h->adapter = (uint8_t)((w >> OBCM_HDR_ADP_SHIFT) & OBCM_HDR_ADP_MASK);
	h->space = (uint8_t)((w >> OBCM_HDR_SPC_SHIFT) & OBCM_HDR_SPC_MASK);
	h->seq = (uint8_t)((w >> OBCM_HDR_SEQ_SHIFT) & OBCM_HDR_SEQ_MASK);
}

/* `with_data`: frame carries ndw data dwords; else exactly 16 bytes. */
static int decode_cfg(const uint8_t *buf, size_t len, struct obcm_hdr *h, uint32_t *data,
		      int with_data, unsigned min_ndw)
{
	struct obcm_hdr t;
	unsigned i;
	int rc = frame_ok(buf, len);

	if (rc)
		return rc;
	if (!h)
		return TB_ERR_INVAL;
	hdr_parse(buf, &t);
	if (t.ndw < min_ndw || t.ndw > OBCM_MAX_DWORDS)
		return OBCM_ERR_LEN;
	if (len != OBCM_FRAME_FIXED + (with_data ? 4u * t.ndw : 0u))
		return OBCM_ERR_LEN;
	if (with_data) {
		if (!data)
			return TB_ERR_INVAL;
		for (i = 0; i < t.ndw; i++)
			data[i] = get_be32(buf + 12 + 4 * i);
	}
	*h = t;
	return TB_OK;
}

int obcm_decode_read_req(const uint8_t *buf, size_t len, struct obcm_hdr *h)
{
	return decode_cfg(buf, len, h, NULL, 0, 1);
}

int obcm_decode_write_req(const uint8_t *buf, size_t len, struct obcm_hdr *h, uint32_t *data)
{
	return decode_cfg(buf, len, h, data, 1, 1);
}

int obcm_decode_read_resp(const uint8_t *buf, size_t len, struct obcm_hdr *h, uint32_t *data)
{
	return decode_cfg(buf, len, h, data, 1, 1);
}

int obcm_decode_write_resp(const uint8_t *buf, size_t len, struct obcm_hdr *h)
{
	return decode_cfg(buf, len, h, NULL, 0, 0);
}

static int short_ok(const uint8_t *buf, size_t len)
{
	int rc = frame_ok(buf, len);

	if (rc)
		return rc;
	return len == OBCM_SHORT_FRAME ? TB_OK : OBCM_ERR_LEN;
}

int obcm_decode_notif(const uint8_t *buf, size_t len, struct obcm_notif *n)
{
	int rc = short_ok(buf, len);
	uint32_t w;

	if (rc)
		return rc;
	if (!n)
		return TB_ERR_INVAL;
	w = get_be32(buf + 8);
	n->route = get_route(buf);
	n->event_code = (uint8_t)(w & 0xffu);
	n->adapter = (uint8_t)((w >> 8) & 0x3fu);
	n->pg = (uint8_t)(w >> 30);
	return TB_OK;
}

int obcm_decode_plug(const uint8_t *buf, size_t len, struct obcm_plug *p)
{
	int rc = short_ok(buf, len);
	uint32_t w;

	if (rc)
		return rc;
	if (!p)
		return TB_ERR_INVAL;
	w = get_be32(buf + 8);
	p->route = get_route(buf);
	p->adapter = (uint8_t)(w & 0x3fu);
	p->unplug = (uint8_t)(w >> 31);
	return TB_OK;
}

int obcm_decode_errack(const uint8_t *buf, size_t len, struct obcm_errack *e)
{
	int rc = short_ok(buf, len);

	if (rc)
		return rc;
	if (!e)
		return TB_ERR_INVAL;
	e->route = get_route(buf);
	e->raw = get_be32(buf + 8);
	e->code = (uint8_t)(e->raw & 0xffu);
	return TB_OK;
}

/* ---- synchronous config client ---- */

void obcm_cfg_init(struct obcm_cfg *c, const struct tb_ops *ops, const struct obcm_xport *xp, uint32_t timeout_us)
{
	memset(c, 0, sizeof(*c));
	c->ops = ops;
	c->xp = xp;
	c->timeout_us = timeout_us;
	c->op_tries = OBCM_OP_POLL_TRIES;
}

/* Send one request and fetch the response frame; maps an error ack to OBCM_ERR_DEVICE. */
static int cfg_exchange(struct obcm_cfg *c, const uint8_t *req, size_t reqlen, uint8_t pdf,
			uint8_t *resp, size_t cap, size_t *rlen)
{
	uint8_t rpdf = 0;
	int rc;

	*rlen = 0;
	rc = c->xp->xfer(c->xp->ctx, req, reqlen, pdf, resp, cap, rlen, &rpdf, c->timeout_us);
	if (rc)
		return rc;
	if (*rlen > cap)
		return OBCM_ERR_LEN;
	if (rpdf == OBCM_PDF_ERROR_ACK) {
		struct obcm_errack e;

		rc = obcm_decode_errack(resp, *rlen, &e);
		if (rc)
			return rc;
		c->last_error = e.raw;
		return OBCM_ERR_DEVICE;
	}
	return rpdf == pdf ? TB_OK : OBCM_ERR_PROTO;
}

/* The response must echo the request. Route compared without the cm flag, adapter not compared: HW
 * tb5-h5-default answered a router-space read (request adapter 0) with adapter 7 and the cm flag set
 * (header 0x04382000, route dword 0x80000000). */
static int resp_matches(const struct obcm_hdr *q, const struct obcm_hdr *r, int check_len)
{
	return ((q->route ^ r->route) & ~OBCM_ROUTE_CM) == 0 && q->space == r->space &&
	       q->offset == r->offset && q->seq == r->seq &&
	       (!check_len || q->ndw == r->ndw);
}

int obcm_cfg_read(struct obcm_cfg *c, uint64_t route, uint8_t space, uint8_t adapter,
		  uint16_t offset, uint32_t ndw, uint32_t *out)
{
	uint8_t req[OBCM_FRAME_FIXED], resp[OBCM_FRAME_MAX];
	uint32_t done = 0;

	if (!c || !c->xp || !c->xp->xfer || !out || ndw == 0)
		return TB_ERR_INVAL;
	while (done < ndw) {
		struct obcm_hdr q, r;
		uint32_t n = ndw - done;
		size_t rl;
		int len, rc;

		if (n > OBCM_MAX_DWORDS)
			n = OBCM_MAX_DWORDS;
		q.route = route; q.space = space; q.adapter = adapter;
		q.offset = (uint16_t)(offset + done); q.ndw = (uint8_t)n; q.seq = c->seq & 3u;
		if ((uint32_t)offset + done > OBCM_HDR_OFF_MASK)
			return TB_ERR_INVAL;
		len = obcm_encode_read_req(req, sizeof(req), &q);
		if (len < 0)
			return len;
		c->seq = (uint8_t)((c->seq + 1u) & 3u);
		rc = cfg_exchange(c, req, (size_t)len, OBCM_PDF_READ, resp, sizeof(resp), &rl);
		if (rc)
			return rc;
		rc = obcm_decode_read_resp(resp, rl, &r, out + done);
		if (rc)
			return rc;
		if (!resp_matches(&q, &r, 1))
			return OBCM_ERR_PROTO;
		done += n;
	}
	return TB_OK;
}

int obcm_cfg_write(struct obcm_cfg *c, uint64_t route, uint8_t space, uint8_t adapter,
		   uint16_t offset, uint32_t ndw, const uint32_t *in)
{
	uint8_t req[OBCM_FRAME_MAX], resp[OBCM_FRAME_MAX];
	uint32_t done = 0;

	if (!c || !c->xp || !c->xp->xfer || !in || ndw == 0)
		return TB_ERR_INVAL;
	while (done < ndw) {
		struct obcm_hdr q, r;
		uint32_t n = ndw - done;
		size_t rl;
		int len, rc;

		if (n > OBCM_MAX_DWORDS)
			n = OBCM_MAX_DWORDS;
		if ((uint32_t)offset + done > OBCM_HDR_OFF_MASK)
			return TB_ERR_INVAL;
		q.route = route; q.space = space; q.adapter = adapter;
		q.offset = (uint16_t)(offset + done); q.ndw = (uint8_t)n; q.seq = c->seq & 3u;
		len = obcm_encode_write_req(req, sizeof(req), &q, in + done);
		if (len < 0)
			return len;
		c->seq = (uint8_t)((c->seq + 1u) & 3u);
		rc = cfg_exchange(c, req, (size_t)len, OBCM_PDF_WRITE, resp, sizeof(resp), &rl);
		if (rc)
			return rc;
		rc = obcm_decode_write_resp(resp, rl, &r);
		if (rc)
			return rc;
		/* write-response length field: INFERRED to echo the request, so it is not checked */
		if (!resp_matches(&q, &r, 0))
			return OBCM_ERR_PROTO;
		done += n;
	}
	return TB_OK;
}

/* ---- router operations ---- */

int obcm_router_op_allowed(uint8_t opcode)
{
	switch (opcode) {
	case OBCM_OP_DROM_READ:             /* read-only */
	case OBCM_OP_GET_CAPABILITIES:      /* read-only */
	case OBCM_OP_SET_CAPABILITIES:      /* volatile router state */
	case OBCM_OP_BUFFER_ALLOC_REQUEST:  /* volatile */
		return 1;
	default:
		return 0;
	}
}

int obcm_router_op(struct obcm_cfg *c, uint64_t route, uint8_t opcode, uint32_t meta,
		   const uint32_t *in, uint32_t *out, uint32_t *meta_out)
{
	uint32_t blk[OBCM_ROUTER_OP_DATA_DW + 1], cmd = 0, tries;
	unsigned i;
	int rc;

	if (!c || !c->ops)
		return TB_ERR_INVAL;
	if (!obcm_router_op_allowed(opcode))
		return OBCM_ERR_OPCODE;
	for (i = 0; i < OBCM_ROUTER_OP_DATA_DW; i++)
		blk[i] = in ? in[i] : 0;
	blk[OBCM_ROUTER_OP_DATA_DW] = meta;
	rc = obcm_cfg_write(c, route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_OP_DATA,
			    OBCM_ROUTER_OP_DATA_DW + 1, blk);
	if (rc)
		return rc;
	cmd = OBCM_OPCMD_OV | ((uint32_t)opcode & OBCM_OPCMD_OPCODE_MASK);
	rc = obcm_cfg_write(c, route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_OP_CMD, 1, &cmd);
	if (rc)
		return rc;
	/* Bounded completion poll: bring-up only, mirrors macOS (2000 x 500 us). */
	for (tries = 0;; tries++) {
		rc = obcm_cfg_read(c, route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_OP_CMD, 1, &cmd);
		if (rc)
			return rc;
		if (!(cmd & OBCM_OPCMD_OV))
			break;
		if (tries + 1 >= c->op_tries)
			return TB_ERR_TIMEOUT;
		if (c->ops->delay_us)
			c->ops->delay_us(c->ops->ctx, OBCM_OP_POLL_DELAY_US);
	}
	if (cmd & OBCM_OPCMD_ONS)
		return OBCM_ERR_NOTSUP;
	if ((cmd >> OBCM_OPCMD_STATUS_SHIFT) & OBCM_OPCMD_STATUS_MASK)
		return OBCM_ERR_OPSTATUS; /* non-zero status = failure: INFERRED */
	rc = obcm_cfg_read(c, route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_OP_DATA,
			   OBCM_ROUTER_OP_DATA_DW + 1, blk);
	if (rc)
		return rc;
	if (out)
		for (i = 0; i < OBCM_ROUTER_OP_DATA_DW; i++)
			out[i] = blk[i];
	if (meta_out)
		*meta_out = blk[OBCM_ROUTER_OP_DATA_DW];
	return TB_OK;
}

int obcm_drom_read(struct obcm_cfg *c, uint64_t route, uint16_t off, uint32_t ndw, uint32_t *out)
{
	uint32_t d[OBCM_ROUTER_OP_DATA_DW], meta;
	unsigned i;
	int rc;

	if (ndw == 0 || ndw > OBCM_ROUTER_OP_DATA_DW || !out)
		return TB_ERR_INVAL;
	meta = ((uint32_t)off & OBCM_DROM_META_OFF_MASK) | (ndw << OBCM_DROM_META_DW_SHIFT);
	rc = obcm_router_op(c, route, OBCM_OP_DROM_READ, meta, NULL, d, NULL);
	if (rc)
		return rc;
	for (i = 0; i < ndw; i++)
		out[i] = d[i];
	return TB_OK;
}

int obcm_router_cap_get(struct obcm_cfg *c, uint64_t route, uint8_t cap, int *supported)
{
	uint32_t m;
	int rc = obcm_router_op(c, route, OBCM_OP_GET_CAPABILITIES, (uint32_t)cap & OBCM_CAP_META_CAP_MASK,
				NULL, NULL, &m);

	if (rc)
		return rc;
	if (supported)
		*supported = (m & OBCM_CAP_META_SUPPORTED) != 0;
	return TB_OK;
}

int obcm_router_cap_set(struct obcm_cfg *c, uint64_t route, uint8_t cap, int enable)
{
	uint32_t meta = (uint32_t)cap & OBCM_CAP_META_CAP_MASK;

	if (enable)
		meta |= OBCM_CAP_META_ENABLE;
	return obcm_router_op(c, route, OBCM_OP_SET_CAPABILITIES, meta, NULL, NULL, NULL);
}
