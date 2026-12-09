/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obcm_enum.c: see obcm_enum.h. Order and numbers follow the observed behaviour of the reference system
 * (macOS); nothing is taken from Linux. */
#include <string.h>
#include "obcm_enum.h"

#define LOG(e, ...) do { const struct tb_ops *o_ = (e)->cfg->ops; if (o_->log) o_->log(o_->ctx, 3, __VA_ARGS__); } while (0)

/* ---- DROM helpers ---- */

uint8_t obcm_drom_crc8(const uint8_t *uid8)
{
	unsigned i, k;
	uint8_t c = 0xff;

	for (i = 0; i < 8; i++) {
		c ^= uid8[i];
		for (k = 0; k < 8; k++)
			c = (uint8_t)((c & 0x80) ? ((c << 1) ^ 0x07) : (c << 1));
	}
	return c;
}

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

int obcm_drom_check(const uint8_t *drom, size_t len, int *which)
{
	unsigned dl;

	if (which)
		*which = 0;
	if (!drom || len < OBCM_DROM_HDR)
		return OBCM_ERR_LEN;
	dl = ((unsigned)drom[14] | (unsigned)drom[15] << 8) & 0xfffu;
	if (OBCM_DROM_CRC_START + dl > len)
		return OBCM_ERR_LEN;
	if (drom[0] != obcm_drom_crc8(drom + 1)) {
		if (which)
			*which = 1;
		return OBCM_ERR_CRC;
	}
	if (le32(drom + 9) != obcm_crc32c(drom + OBCM_DROM_CRC_START, dl)) {
		if (which)
			*which = 2;
		return OBCM_ERR_CRC;
	}
	return TB_OK;
}

int obcm_drom_set_uid(uint8_t *drom, size_t len, uint64_t uid)
{
	unsigned i;

	if (!drom || len < OBCM_DROM_HDR)
		return OBCM_ERR_LEN;
	for (i = 0; i < 8; i++)
		drom[1 + i] = (uint8_t)(uid >> (8 * i));
	drom[0] = obcm_drom_crc8(drom + 1);
	return TB_OK;
}

/* Entries from byte 22: [len][byte1][data...]. byte1 bit 7 set = port entry (bits 5:0 = adapter), clear =
 * generic entry (idx 1 vendor name, 2 device name). Port data: d0 bit 4 = link_nr, bit 7 = has dual link,
 * d1 bits 5:0 = dual-link adapter. INFERRED from decoding the device-tree thunderbolt-drom bytes, which
 * reproduces the ADT portmap lane layout (ports 1 / 2 = link 0 / 1, duals 2 / 1). */
static void drom_parse(struct obcm_router *r)
{
	const uint8_t *b = r->drom;
	size_t p = OBCM_DROM_HDR, n = r->drom_len;
	unsigned i;

	if (n < OBCM_DROM_HDR)
		return;
	r->uid = 0;
	for (i = 0; i < 8; i++)
		r->uid |= (uint64_t)b[1 + i] << (8 * i);
	r->vendor_id = (uint16_t)(b[16] | b[17] << 8);
	r->model_id = (uint16_t)(b[18] | b[19] << 8);
	while (p + 2 <= n) {
		unsigned len = b[p], idx;

		if (len < 2 || p + len > n)
			break;
		if (b[p + 1] & 0x80) {
			idx = b[p + 1] & 0x3fu;
			if (len >= 4 && idx >= 1 && idx < OBCM_ENUM_MAX_ADAPTERS) {
				struct obcm_adapter *a = &r->ad[idx];

				a->lane = (uint8_t)(((b[p + 2] >> 4) & 1) + 1);
				a->dual = (b[p + 2] & 0x80) ? (uint8_t)(b[p + 3] & 0x3f) : 0;
			}
		}
		p += len;
	}
}

/* ---- config helpers ---- */

static int rd(struct obcm_enum *e, uint64_t route, unsigned space, unsigned adp, unsigned off,
	      unsigned n, uint32_t *v)
{
	return obcm_cfg_read(e->cfg, route, (uint8_t)space, (uint8_t)adp, (uint16_t)off, n, v);
}

static int wr(struct obcm_enum *e, uint64_t route, unsigned space, unsigned adp, unsigned off,
	      unsigned n, const uint32_t *v)
{
	return obcm_cfg_write(e->cfg, route, (uint8_t)space, (uint8_t)adp, (uint16_t)off, n, v);
}

/* Read-modify-write; the write is skipped when the value does not change (INFERRED: macOS `modify`; the
 * observed behaviour does not say whether an unchanged value is written). */
static int modify(struct obcm_enum *e, uint64_t route, unsigned adp, unsigned off, uint32_t mask, uint32_t val)
{
	uint32_t v;
	int rc = rd(e, route, OBCM_SPACE_ADAPTER, adp, off, 1, &v);

	if (rc)
		return rc;
	if (((v & ~mask) | val) == v)
		return TB_OK;
	v = (v & ~mask) | val;
	return wr(e, route, OBCM_SPACE_ADAPTER, adp, off, 1, &v);
}

/* Capability search: first pointer from ADP_CS_1 (adapter) or ROUTER_CS_1 (router), then the chain. *off = 0
 * when absent. A cap is found when (header & mask) == want. */
static int find_cap(struct obcm_enum *e, uint64_t route, unsigned space, unsigned adp,
		    uint32_t mask, uint32_t want, uint8_t *off)
{
	uint32_t v;
	unsigned n, ptr;
	int rc = rd(e, route, space, adp, space == OBCM_SPACE_ROUTER ? OBCM_ROUTER_CS_1 : OBCM_ADP_CS_1, 1, &v);

	*off = 0;
	if (rc)
		return rc;
	ptr = v & OBCM_CAP_NEXT_MASK;
	for (n = 0; ptr && n < OBCM_CAP_CHAIN_MAX; n++) {
		rc = rd(e, route, space, adp, ptr, 1, &v);
		if (rc)
			return rc;
		if ((v & mask) == want) {
			*off = (uint8_t)ptr;
			return TB_OK;
		}
		ptr = v & OBCM_CAP_NEXT_MASK;
	}
	return TB_OK;
}

/* Bounded poll of one config dword. Bring-up only: `tries` reads separated by ops->delay_us; the event that
 * could replace it is UNKNOWN for every poll in this file (no interrupt is documented for these bits). */
static int poll_cfg(struct obcm_enum *e, uint64_t route, unsigned space, unsigned adp, unsigned off,
		    uint32_t mask, uint32_t want, uint32_t interval_us, uint32_t tries)
{
	uint32_t v, i;
	int rc;

	for (i = 0; i < tries; i++) {
		rc = rd(e, route, space, adp, off, 1, &v);
		if (rc)
			return rc;
		if ((v & mask) == want)
			return TB_OK;
		if (i + 1 < tries && e->cfg->ops->delay_us)
			e->cfg->ops->delay_us(e->cfg->ops->ctx, interval_us);
	}
	return TB_ERR_TIMEOUT;
}

/* ---- model helpers ---- */

static int is_lane(const struct obcm_adapter *a)
{
	return a->present && (a->type & OBCM_ADP_TYPE_MASK) == OBCM_ADP_LANE;
}

static int has_type(const struct obcm_router *r, uint32_t type)
{
	unsigned a;

	for (a = 1; a < OBCM_ENUM_MAX_ADAPTERS; a++)
		if (r->ad[a].present && !r->ad[a].disabled && (r->ad[a].type & OBCM_ADP_TYPE_MASK) == type)
			return 1;
	return 0;
}

static int alloc_router(struct obcm_enum *e)
{
	unsigned i;

	for (i = 0; i < OBCM_ENUM_MAX_ROUTERS; i++)
		if (!e->rt[i].used) {
			memset(&e->rt[i], 0, sizeof(e->rt[i]));
			e->rt[i].used = 1;
			if (i + 1 > e->nrt)
				e->nrt = i + 1;
			return (int)i;
		}
	return TB_ERR_NOMEM;
}

static void init_adapters(struct obcm_router *r)
{
	unsigned a;

	for (a = 0; a < OBCM_ENUM_MAX_ADAPTERS; a++) {
		r->ad[a].lane = 1;
		r->ad[a].dual = 0;
	}
}

static void drop_subtree(struct obcm_enum *e, unsigned idx)
{
	struct obcm_router *r = &e->rt[idx];
	unsigned a;

	for (a = 1; a < OBCM_ENUM_MAX_ADAPTERS; a++)
		if (r->ad[a].child) {
			drop_subtree(e, (unsigned)r->ad[a].child - 1u);
			r->ad[a].child = 0;
		}
	if (!r->is_host && r->parent < OBCM_ENUM_MAX_ROUTERS && e->rt[r->parent].used) {
		struct obcm_adapter *pa = &e->rt[r->parent].ad[r->parent_adapter];

		pa->child = 0;
		pa->link_up = 0;
		if (pa->dual)
			e->rt[r->parent].ad[pa->dual].link_up = 0;
	}
	r->used = 0;
}

static void child_route(const struct obcm_router *p, unsigned adapter, uint64_t *route)
{
	uint8_t path[OBCM_ROUTE_MAX_DEPTH];
	unsigned i, d = p->depth;

	for (i = 0; i < d; i++)
		path[i] = (uint8_t)obcm_route_level(p->route, i);
	path[d] = (uint8_t)adapter;
	if (obcm_route_from_path(path, d + 1, route))
		*route = 0;
	*route &= OBCM_ROUTE_BITS_MASK;
}

/* ---- host router from ADT static data, ---- */

static int build_host(struct obcm_enum *e, const struct obcm_host_static *hs)
{
	struct obcm_router *r;
	unsigned i;

	if (!hs || hs->nports == 0 || hs->nports >= OBCM_ENUM_MAX_ADAPTERS || !hs->portmap)
		return TB_ERR_INVAL;
	memset(e->rt, 0, sizeof(e->rt));
	e->nrt = 1;
	r = &e->rt[0];
	r->used = 1;
	r->is_host = 1;
	r->vid = hs->vid;
	r->did = hs->did;
	r->cs4 = hs->spec_version << 24;
	r->v2 = (r->cs4 & OBCM_CS4_USB4V2_MASK) != 0;
	r->max_adapter = (uint8_t)hs->nports;
	r->link_width_default = hs->link_width_default;
	r->link_speed_default = hs->link_speed_default;
	init_adapters(r);
	for (i = 0; i < hs->nports; i++) {
		struct obcm_adapter *a = &r->ad[i + 1];

		a->present = 1;
		a->type = hs->portmap[i];
		a->hop_defaults = hs->port_defaults ? hs->port_defaults[i] : 0;
		if ((a->type & OBCM_ADP_TYPE_MASK) == OBCM_ADP_NHI)
			r->upstream = (uint8_t)(i + 1);
		/* DP-OUT (0xe0102) is disabled by the CM itself: a flag plus a republish, no register write
		 * (PROVEN: configureFromStaticData, getActualAdapterType == 0xe0102). */
		if (a->type == OBCM_ADP_DP_OUT)
			a->disabled = 1;
	}
	if (hs->drom && hs->drom_len >= OBCM_DROM_HDR && hs->drom_len <= OBCM_DROM_MAX) {
		memcpy(r->drom, hs->drom, hs->drom_len);
		r->drom_len = (uint16_t)hs->drom_len;
		if (hs->have_uid)
			obcm_drom_set_uid(r->drom, r->drom_len, hs->uid);
		r->drom_ok = obcm_drom_check(r->drom, r->drom_len, NULL) == TB_OK;
		drom_parse(r);
	}
	return TB_OK;
}

/* Unlock: clear ADP_CS_4.LCK. Write only when set. */
static int unlock_port(struct obcm_enum *e, const struct obcm_router *r, unsigned a)
{
	uint32_t v;
	int rc = rd(e, r->route, OBCM_SPACE_ADAPTER, a, OBCM_ADP_CS_4, 1, &v);

	if (rc)
		return rc;
	if (!(v & OBCM_ADP_CS_4_LCK))
		return TB_OK;
	v &= ~OBCM_ADP_CS_4_LCK;
	return wr(e, r->route, OBCM_SPACE_ADAPTER, a, OBCM_ADP_CS_4, 1, &v);
}

static int scan_lane_caps(struct obcm_enum *e, struct obcm_router *r, unsigned a)
{
	struct obcm_adapter *ad = &r->ad[a];
	int rc;

	if (!ad->cap_lane) {
		rc = find_cap(e, r->route, OBCM_SPACE_ADAPTER, a, OBCM_CAP_ID_MASK << OBCM_CAP_ID_SHIFT,
			      OBCM_CAPID_LANE << OBCM_CAP_ID_SHIFT, &ad->cap_lane);
		if (rc)
			return rc;
	}
	if (!ad->cap_usb4) {
		rc = find_cap(e, r->route, OBCM_SPACE_ADAPTER, a, OBCM_CAP_ID_MASK << OBCM_CAP_ID_SHIFT,
			      OBCM_CAPID_USB4_PORT << OBCM_CAP_ID_SHIFT, &ad->cap_usb4);
		if (rc)
			return rc;
	}
	return TB_OK;
}

/* ---- link state ---- */

static int lane_cs1(struct obcm_enum *e, const struct obcm_router *r, unsigned a, uint32_t *v)
{
	if (!r->ad[a].cap_lane)
		return TB_ERR_INVAL;
	return rd(e, r->route, OBCM_SPACE_ADAPTER, a, r->ad[a].cap_lane + OBCM_LANE_CS_1, 1, v);
}

static unsigned lstate(uint32_t cs1) { return (cs1 >> OBCM_LANE1_STATE_SHIFT) & OBCM_LANE1_STATE_MASK; }
static unsigned lwidth(uint32_t cs1) { return (cs1 >> OBCM_LANE1_WIDTH_SHIFT) & OBCM_LANE1_WIDTH_MASK; }
static unsigned lspeed(uint32_t cs1) { return (cs1 >> OBCM_LANE1_SPEED_SHIFT) & OBCM_LANE1_SPEED_MASK; }

/* Wait for a lane adapter to train: state 0 = nothing there, 1 = training (wait), 2..6 = up.
 * Bounded by link_train_ms (default 2000 ms = tb-link-training-timeout-ms, PROVEN). Bring-up only; the event
 * that replaces it is the plug event for the link coming up. State 0 meaning "no link" is INFERRED (spec numbering). */
static int wait_link(struct obcm_enum *e, struct obcm_router *r, unsigned a, int *up)
{
	uint32_t ms = e->opt.link_train_ms ? e->opt.link_train_ms : OBCM_LINK_TRAIN_TIMEOUT_MS, i, v;
	int rc;

	*up = 0;
	for (i = 0; i < ms; i++) {
		unsigned st;

		rc = lane_cs1(e, r, a, &v);
		if (rc)
			return rc;
		st = lstate(v);
		if (st >= OBCM_LANE_STATE_CL0 && st <= OBCM_LANE_STATE_UP_MAX) {
			*up = 1;
			return TB_OK;
		}
		if (st != OBCM_LANE_STATE_TRAINING)
			return TB_OK;
		if (i + 1 < ms && e->cfg->ops->delay_us)
			e->cfg->ops->delay_us(e->cfg->ops->ctx, 1000);
	}
	return TB_OK;
}

/* ---- device router bring-up, macOS order ---- */

static int read_drom(struct obcm_enum *e, unsigned idx)
{
	struct obcm_router *r = &e->rt[idx];
	uint32_t d[OBCM_ROUTER_OP_DATA_DW];
	unsigned total, off, i, n, dl;
	int rc;

	r->drom_ok = 0;
	/* first 4 dwords give the length */
	rc = obcm_drom_read(e->cfg, r->route, 0, OBCM_DROM_HEAD_DW, d);
	if (rc == OBCM_ERR_NOTSUP || rc == OBCM_ERR_OPSTATUS)
		return TB_OK;           /* no DROM: lanes default to 1, no dual links (UNKNOWN handling in macOS) */
	if (rc)
		return rc;
	for (i = 0; i < OBCM_DROM_HEAD_DW; i++) {
		r->drom[4 * i] = (uint8_t)d[i];
		r->drom[4 * i + 1] = (uint8_t)(d[i] >> 8);
		r->drom[4 * i + 2] = (uint8_t)(d[i] >> 16);
		r->drom[4 * i + 3] = (uint8_t)(d[i] >> 24);
	}
	dl = ((unsigned)r->drom[14] | (unsigned)r->drom[15] << 8) & 0xfffu;
	total = (OBCM_DROM_CRC_START + dl + 3u) & ~3u;   /* data_len counts from byte 13; dword rounded (Apple: 105 -> 108) */
	if (total < OBCM_DROM_HDR || total > OBCM_DROM_MAX) {
		LOG(e, "obcm: DROM length %u unusable", total);
		return TB_OK;
	}
	for (off = 16; off < total; off += 4 * n) {
		n = (total - off) / 4;
		if (n > OBCM_ROUTER_OP_DATA_DW)
			n = OBCM_ROUTER_OP_DATA_DW;
		rc = obcm_drom_read(e->cfg, r->route, (uint16_t)off, n, d);
		if (rc)
			return rc;
		for (i = 0; i < n; i++) {
			r->drom[off + 4 * i] = (uint8_t)d[i];
			r->drom[off + 4 * i + 1] = (uint8_t)(d[i] >> 8);
			r->drom[off + 4 * i + 2] = (uint8_t)(d[i] >> 16);
			r->drom[off + 4 * i + 3] = (uint8_t)(d[i] >> 24);
		}
	}
	r->drom_len = (uint16_t)total;
	r->drom_crc8_ok = r->drom[0] == obcm_drom_crc8(r->drom + 1);
	r->drom_ok = obcm_drom_check(r->drom, r->drom_len, NULL) == TB_OK;   /* mismatch handling UNKNOWN: kept, flagged */
	drom_parse(r);
	return TB_OK;
}

static int full_scan(struct obcm_enum *e, unsigned idx, uint32_t hdr[5])
{
	struct obcm_router *r = &e->rt[idx];
	uint32_t w[4], v;
	unsigned a, ver;
	int rc;

	/* B1: V already set = restored (read of CS_0..4 done by the caller) */
	r->restored = (hdr[3] & OBCM_CS3_VALID) != 0;
	/* B2: ROUTER_CS_1..4 in one 4-dword write; skipped when nothing changes */
	ver = (r->cs4 & OBCM_CS4_USB4V2_MASK) ? OBCM_CM_VERSION : OBCM_CM_VERSION_V1;
	w[0] = (hdr[1] & OBCM_CS1_KEEP_MASK) | ((uint32_t)(r->depth & 7u) << OBCM_CS1_DEPTH_SHIFT) |
	       ((uint32_t)r->upstream << OBCM_CS1_UPSTREAM_SHIFT);
	w[1] = (uint32_t)(r->route & 0xffffffffu);
	w[2] = (uint32_t)((r->route & OBCM_ROUTE_BITS_MASK) >> 32) | OBCM_CS3_VALID;
	/* a Thunderbolt 1/2/3 router has no CM version field: its CS_4 is written back as read */
	w[3] = r->legacy ? hdr[4] : (hdr[4] & ~(0xffu << OBCM_CS4_CM_VERSION_SHIFT)) | (ver << OBCM_CS4_CM_VERSION_SHIFT);
	if (w[0] != hdr[1] || w[1] != hdr[2] || w[2] != hdr[3] || w[3] != hdr[4]) {
		rc = wr(e, r->route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_1, 4, w);
		if (rc)
			return rc;
	}
	rc = rd(e, r->route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_0, 5, hdr);
	if (rc)
		return rc;
	r->cs4 = hdr[4];
	/* B3: router TMU capability, id 3 (consumed by obcm_policy); a legacy router is left without TMU */
	rc = r->legacy ? TB_OK : find_cap(e, r->route, OBCM_SPACE_ROUTER, 0, OBCM_CAP_ID_MASK << OBCM_CAP_ID_SHIFT,
		      OBCM_CAPID_TMU << OBCM_CAP_ID_SHIFT, &r->tmu_cap);
	if (rc)
		return rc;
	/* B4: preConfigureRouter is host only; nothing to do for a device router */
	/* B5: configureRouter: upstream PORT_CS_18 (TCM), then poll ROUTER_CS_6.RR */
	rc = find_cap(e, r->route, OBCM_SPACE_ADAPTER, r->upstream, OBCM_CAP_ID_MASK << OBCM_CAP_ID_SHIFT,
		      OBCM_CAPID_USB4_PORT << OBCM_CAP_ID_SHIFT, &r->ad[r->upstream].cap_usb4);
	if (rc)
		return rc;
	if (r->ad[r->upstream].cap_usb4) {
		rc = rd(e, r->route, OBCM_SPACE_ADAPTER, r->upstream, r->ad[r->upstream].cap_usb4 + OBCM_PORTCAP_CS18, 1, &v);
		if (rc)
			return rc;
		r->tcm = (v & OBCM_PORT_CS18_TCM) != 0;
	}
	rc = r->legacy ? TB_OK : poll_cfg(e, r->route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_6, OBCM_CS6_ROUTER_READY,
		      OBCM_CS6_ROUTER_READY, OBCM_CS_POLL_INTERVAL_US, OBCM_CS_POLL_TRIES);
	if (rc)
		return rc;
	/* B6: postConfigureRouter / readSelfResetCount: not implemented (UNKNOWN fields) */
	/* B7: DROM */
	rc = r->legacy ? TB_OK : read_drom(e, idx);       /* a legacy DROM sits behind the EEPROM capability, not router operations: not read, lanes default to single */
	if (rc)
		return rc;
	/* B9: cable word is host only */
	/* B10: port scan, adapter headers (size GUESS) and the lane / USB4 port capabilities */
	for (a = 1; a <= r->max_adapter; a++) {
		uint32_t h[OBCM_ADP_HDR_DW];

		rc = rd(e, r->route, OBCM_SPACE_ADAPTER, a, 0, OBCM_ADP_HDR_DW, h);
		if (rc == OBCM_ERR_DEVICE && (e->cfg->last_error & 0xffu) == OBCM_NOTIF_ERR_ADDR) {
			r->ad[a].type = 0;          /* adapter not implemented (HW tb5-w6a-7: TS5 adapter 15): skipped */
			r->ad[a].present = 0;
			continue;
		}
		if (rc)
			return rc;
		r->ad[a].type = h[OBCM_ADP_CS_2] & OBCM_ADP_TYPE_MASK;
		r->ad[a].present = r->ad[a].type != 0;
		if (is_lane(&r->ad[a])) {
			rc = scan_lane_caps(e, r, a);
			if (rc)
				return rc;
		}
	}
	/* B11 setupTMU / B12 updateDeviceID: obcm_policy / not needed */
	return TB_OK;
}

static int discover_port(struct obcm_enum *e, unsigned pidx, unsigned a);

/* A: child discovery on one lane adapter */
static int discover_port(struct obcm_enum *e, unsigned pidx, unsigned a)
{
	struct obcm_router *p = &e->rt[pidx];
	struct obcm_router *r;
	uint32_t hdr[5];
	uint64_t route;
	int up, rc, idx;
	unsigned usb4;

	if (p->depth >= OBCM_ROUTE_MAX_DEPTH)
		return TB_OK;
	rc = wait_link(e, p, a, &up);
	if (rc || !up)
		return TB_OK;                    /* nothing plugged (or the port itself failed): no child */
	p->ad[a].link_up = 1;
	rc = unlock_port(e, p, a);
	if (rc)
		return TB_OK;
	child_route(p, a, &route);
	rc = rd(e, route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_0, 5, hdr);
	if (rc) {
		p->ad[a].link_up = 0;
		return TB_OK;                    /* no answer from the far end: no router */
	}
	usb4 = (hdr[4] >> 29) & 7u;
	if (!usb4 && e->opt.no_legacy) {
		LOG(e, "obcm: legacy router at route 0x%llx skipped", (unsigned long long)route);
		e->unsupported++;
		return TB_OK;
	}
	idx = alloc_router(e);
	if (idx < 0) {
		e->last_error = idx;
		return TB_OK;
	}
	r = &e->rt[idx];
	init_adapters(r);
	r->parent = (uint8_t)pidx;
	r->parent_adapter = (uint8_t)a;
	r->depth = (uint8_t)(p->depth + 1);
	r->route = route;
	r->vid = (uint16_t)(hdr[0] & 0xffffu);
	r->did = (uint16_t)(hdr[0] >> 16);
	r->upstream = (uint8_t)((hdr[1] >> OBCM_CS1_UPSTREAM_SHIFT) & 0x3fu);   /* INFERRED: the router's own value is kept */
	r->max_adapter = (uint8_t)((hdr[1] >> OBCM_CS1_MAXADP_SHIFT) & 0x3fu);
	r->cs4 = hdr[4];
	r->v2 = (hdr[4] & OBCM_CS4_USB4V2_MASK) != 0;
	r->legacy = usb4 == 0;
	if (r->legacy) {
		e->legacy_routers++;
		LOG(e, "obcm: Thunderbolt 1/2/3 router at route 0x%llx (vid %04x did %04x), no USB4 steps", (unsigned long long)route, (unsigned)r->vid, (unsigned)r->did);
	}
	r->jhl9580 = r->v2 && r->did == OBCM_DID_JHL9580;   /* class choice; CM version 0x20 >= 0x20 */
	p->ad[a].child = (uint8_t)(idx + 1);
	if (r->max_adapter >= OBCM_ENUM_MAX_ADAPTERS || r->upstream == 0 || r->upstream > r->max_adapter) {
		rc = TB_ERR_INVAL;
	} else {
		rc = full_scan(e, (unsigned)idx, hdr);
	}
	if (rc) {
		LOG(e, "obcm: router at route 0x%llx dropped (%d)", (unsigned long long)route, rc);
		e->last_error = rc;
		e->lost++;
		drop_subtree(e, (unsigned)idx);
		return TB_OK;
	}
	/* recursion into the new router's own lane ports (primary lanes only) */
	for (a = 1; a <= r->max_adapter; a++) {
		struct obcm_adapter *ad = &r->ad[a];

		if (is_lane(ad) && !ad->disabled && a != r->upstream && ad->lane == 1 && !ad->child) {
			rc = discover_port(e, (unsigned)idx, a);
			if (rc)
				return rc;
		}
	}
	return TB_OK;
}

/* ---- C: link bring-up, top down,, ---- */

static unsigned umin(unsigned a, unsigned b) { return a < b ? a : b; }

/* setTargetLinkWidthToMax: w = min(LANE_ADP_CS_0 supported, controller max, last negotiated if nonzero);
 * LANE_ADP_CS_1 = old & 0xfffffc0f | (w == 2 ? 0x30 : w << 4) (PROVEN). */
static int set_target_width(struct obcm_enum *e, const struct obcm_router *r, unsigned a, unsigned maxw, unsigned last)
{
	const struct obcm_adapter *ad = &r->ad[a];
	uint32_t c0, c1, nv;
	unsigned w;
	int rc;

	if (!ad->cap_lane)
		return TB_OK;
	rc = rd(e, r->route, OBCM_SPACE_ADAPTER, a, ad->cap_lane + OBCM_LANE_CS_0, 1, &c0);
	if (rc)
		return rc;
	rc = rd(e, r->route, OBCM_SPACE_ADAPTER, a, ad->cap_lane + OBCM_LANE_CS_1, 1, &c1);
	if (rc)
		return rc;
	w = umin((c0 >> OBCM_LANE0_SUPPORTED_WIDTH_SHIFT) & OBCM_LANE0_SUPPORTED_WIDTH_MASK, maxw);
	if (last)
		w = umin(w, last);
	if (w == 0)
		w = 1;
	nv = (c1 & OBCM_LANE1_TARGET_MASK_KEEP) | (w == 2 ? OBCM_LANE1_TARGET_DUAL : (w << OBCM_LANE1_TARGET_SHIFT));
	return wr(e, r->route, OBCM_SPACE_ADAPTER, a, ad->cap_lane + OBCM_LANE_CS_1, 1, &nv);
}

static unsigned max_width(const struct obcm_enum *e)
{
	return e->opt.max_link_width ? e->opt.max_link_width : 2u;
}

/* supported width of one lane adapter, bounded by the controller maximum (getMaxLinkWidth) */
static int lane_max_width(struct obcm_enum *e, const struct obcm_router *r, unsigned a, unsigned *mw)
{
	uint32_t c0;
	int rc;

	*mw = 0;
	if (!r->ad[a].cap_lane)
		return TB_ERR_INVAL;
	rc = rd(e, r->route, OBCM_SPACE_ADAPTER, a, r->ad[a].cap_lane + OBCM_LANE_CS_0, 1, &c0);
	if (rc)
		return rc;
	*mw = umin((c0 >> OBCM_LANE0_SUPPORTED_WIDTH_SHIFT) & OBCM_LANE0_SUPPORTED_WIDTH_MASK, max_width(e));
	return TB_OK;
}

/* syncTargetAndNegotiatedWidth for the child router `cidx`, whose upstream lane adapter is `param_1`. */
static int sync_width(struct obcm_enum *e, unsigned cidx)
{
	struct obcm_router *c = &e->rt[cidx];
	struct obcm_router *p = &e->rt[c->parent];
	unsigned ca = c->upstream, pa = c->parent_adapter;
	unsigned c1, c2, p1, p2;
	uint32_t r1 = 0, s1 = 0, s2 = 0, v;
	unsigned maxP = 0, maxC = 0, last, spd = 0, w = 0, i;
	int ok = 1, should_bond, rc;
	struct { struct obcm_router *r; unsigned a; } four[4];

	if (!is_lane(&c->ad[ca]) || !is_lane(&p->ad[pa]))
		return TB_OK;
	/* roles: lane 1 of the child is param_1 or its dual; the parent side mirrors */
	if (c->ad[ca].lane == 1) {
		c1 = ca; c2 = c->ad[ca].dual; p1 = pa; p2 = p->ad[pa].dual;
	} else {
		c2 = ca; c1 = c->ad[ca].dual; p2 = pa; p1 = p->ad[pa].dual;
	}
	if (!c1 || !p1) {
		return TB_OK;   /* roles cannot be resolved without DROM lane data */
	}
	last = c->ad[c1].last_width;
	/* reads: lane state of child primary / secondary, parent primary link word */
	rc = lane_cs1(e, p, p1, &r1);
	if (rc)
		return rc;
	rc = lane_cs1(e, c, c1, &s1);
	if (rc)
		return rc;
	if (c2) {
		rc = lane_cs1(e, c, c2, &s2);
		if (rc)
			return rc;
	} else {
		ok = 0;       /* no secondary lane known: single-lane link */
	}
	c->ad[c1].link_up = lstate(s1) >= OBCM_LANE_STATE_CL0 && lstate(s1) <= OBCM_LANE_STATE_UP_MAX;
	if (c2)
		c->ad[c2].link_up = lstate(s2) >= OBCM_LANE_STATE_CL0 && lstate(s2) <= OBCM_LANE_STATE_UP_MAX;
	p->ad[p1].link_up = c->ad[c1].link_up;
	if (p2)
		p->ad[p2].link_up = c2 ? c->ad[c2].link_up : 0;
	if (lane_max_width(e, p, p1, &maxP) || lane_max_width(e, c, c1, &maxC))
		ok = 0;
	spd = lspeed(r1);
	w = lwidth(r1);
	/* should_bond (PROVEN); Gen4 (speed code 2) never bonds */
	should_bond = ok && last != 1 && (maxP & 2u) && (maxC & 2u) && lstate(s1) == OBCM_LANE_STATE_CL0 &&
		      lstate(s2) == OBCM_LANE_STATE_CL0 && (spd == OBCM_LANE_SPEED_GEN2 || spd == OBCM_LANE_SPEED_GEN3) &&
		      w != OBCM_LANE_WIDTH_DUAL && p2;
	if (should_bond) {
		unsigned entry = e->opt.bond_entry_lane0 ? p1 : p2;

		four[0].r = p; four[0].a = p1;
		four[1].r = p; four[1].a = p2;
		four[2].r = c; four[2].a = c1;
		four[3].r = c; four[3].a = c2;
		for (i = 0; i < 4; i++) {
			rc = set_target_width(e, four[i].r, four[i].a, max_width(e), last);
			if (rc)
				return rc;
		}
		/* LB on the entry port: the parent's second-lane adapter (macOS getBondingEntryPort returns its
		 * second argument); the Linux choice (lane 1) is behind bond_entry_lane0 */
		rc = lane_cs1(e, p, entry, &v);
		if (rc)
			return rc;
		v |= OBCM_LANE1_LB;
		rc = wr(e, p->route, OBCM_SPACE_ADAPTER, entry, p->ad[entry].cap_lane + OBCM_LANE_CS_1, 1, &v);
		if (rc)
			return rc;
		rc = poll_cfg(e, p->route, OBCM_SPACE_ADAPTER, entry, p->ad[entry].cap_lane + OBCM_LANE_CS_1,
			      OBCM_BOND_POLL_MASK, OBCM_BOND_POLL_WANT, OBCM_BOND_POLL_INTERVAL_US, OBCM_BOND_POLL_TRIES);
		if (rc && rc != TB_ERR_TIMEOUT)
			return rc;
		if (rc == TB_ERR_TIMEOUT)
			LOG(e, "obcm: bonding timed out at route 0x%llx, continuing single lane", (unsigned long long)c->route);
	}
	/* record the negotiated width on the four ports (done with or without bonding) */
	rc = lane_cs1(e, c, ca, &v);
	if (rc)
		return rc;
	w = lwidth(v);
	c->ad[c1].last_width = (uint8_t)w;
	p->ad[p1].last_width = (uint8_t)w;
	if (c2)
		c->ad[c2].last_width = (uint8_t)w;
	if (p2)
		p->ad[p2].last_width = (uint8_t)w;
	if (should_bond) {
		if (w == OBCM_LANE_WIDTH_DUAL) {
			e->bonded++;
		} else if (c2 && p2) {
			/* disableUnusedLinks: the rule is UNKNOWN; we only mark the secondary lanes in the
			 * CM state and write nothing */
			c->ad[c2].unused = 1;
			p->ad[p2].unused = 1;
		}
	}
	/* Gen4 link recovery: PORT_CS_19 bit 31 on the parent port, then this port (PROVEN). The macOS
	 * guards are UNKNOWN owners; assumed set (opt.no_gen4_recovery). */
	if (!e->opt.no_gen4_recovery && spd == OBCM_LANE_SPEED_GEN4) {
		if (p->ad[pa].cap_usb4) {
			rc = modify(e, p->route, pa, p->ad[pa].cap_usb4 + OBCM_PORTCAP_CS19,
				    OBCM_PORT_CS19_ENABLE_GEN4_RECOVERY, OBCM_PORT_CS19_ENABLE_GEN4_RECOVERY);
			if (rc)
				return rc;
		}
		if (c->ad[ca].cap_usb4) {
			rc = modify(e, c->route, ca, c->ad[ca].cap_usb4 + OBCM_PORTCAP_CS19,
				    OBCM_PORT_CS19_ENABLE_GEN4_RECOVERY, OBCM_PORT_CS19_ENABLE_GEN4_RECOVERY);
			if (rc)
				return rc;
		}
	}
	return TB_OK;
}

/* updateConfiguredStateForPort: PORT_CS_19 bits 4:3 (PID, PC), mask 0x18. PC = 1; PID = 1 when the
 * port is disabled in the CM. The value macOS writes is not established (INFERRED: PC set on lane adapters). */
static int update_configured(struct obcm_enum *e, const struct obcm_router *r, unsigned a)
{
	const struct obcm_adapter *ad = &r->ad[a];

	if (!is_lane(ad) || !ad->link_up || !ad->cap_usb4)
		return TB_OK;
	return modify(e, r->route, a, ad->cap_usb4 + OBCM_PORTCAP_CS19, OBCM_PORT_CS19_CFG_MASK,
		      OBCM_PORT_CS19_PC | (ad->disabled ? OBCM_PORT_CS19_PID : 0));
}

/* D: finishConfigureRouter (device routers only) */
static int finish_configure(struct obcm_enum *e, unsigned idx)
{
	struct obcm_router *r = &e->rt[idx];
	uint32_t v, nv = 0;
	int rc;

	rc = rd(e, r->route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_5, 1, &v);
	if (rc)
		return rc;
	if (v & OBCM_CS5_CV) {
		r->configured = 1;     /* restored: macOS builds a value only when CV is clear */
		return TB_OK;
	}
	/* "paths disabled by port type": INFERRED as no enabled adapter of that type, or a policy flag */
	if (!e->opt.no_pcie && has_type(r, OBCM_ADP_PCIE_DOWN))
		nv |= 0x05000000u;                       /* PTO (24) + HCO (26) */
	if (!e->opt.no_usb_parents && !e->opt.no_usb3 && has_type(r, OBCM_ADP_USB3_DOWN))
		nv |= 0x06000000u;                       /* UTO (25) + HCO */
	if (!e->opt.no_gent && has_type(r, OBCM_ADP_GENT_DOWN))
		nv |= 0x14000000u;                       /* bit 28 ("HSGT") + HCO */
	rc = wr(e, r->route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_5, 1, &nv);
	if (rc)
		return rc;
	r->cs5_written = nv;
	nv |= OBCM_CS5_CV;
	rc = wr(e, r->route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_5, 1, &nv);
	if (rc)
		return rc;
	rc = poll_cfg(e, r->route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_6, OBCM_CS6_CONFIG_READY,
		      OBCM_CS6_CONFIG_READY, OBCM_CS_POLL_INTERVAL_US, OBCM_CS_POLL_TRIES);
	if (rc)
		return rc;
	r->configured = 1;
	return TB_OK;
}

static int link_all(struct obcm_enum *e, unsigned idx)
{
	struct obcm_router *r = &e->rt[idx];
	unsigned a;
	int rc;

	if (!r->is_host) {
		rc = sync_width(e, idx);
		if (rc)
			goto fail;
	}
	for (a = 1; a <= r->max_adapter; a++) {
		rc = update_configured(e, r, a);
		if (rc)
			goto fail;
	}
	if (!r->is_host) {
		const struct obcm_router *p = &e->rt[r->parent];
		unsigned pa = r->parent_adapter, d = p->ad[pa].dual;

		rc = update_configured(e, p, pa);
		if (!rc && d)
			rc = update_configured(e, p, d);
		if (rc)
			goto fail;
		/* TMU setup (obcm_policy) sits here in the macOS order, between the lane steps and the router configuration */
		if (e->opt.router_hook) {
			rc = e->opt.router_hook(e->opt.hook_ctx, e, idx);
			if (rc)
				goto fail;
		}
		if (r->legacy) {
			r->configured = 1;              /* no ROUTER_CS_5: the CV step does not exist before USB4 */
		} else {
			rc = finish_configure(e, idx);
			if (rc)
				goto fail;
		}
	}
	for (a = 1; a <= r->max_adapter; a++)
		if (r->ad[a].child) {
			(void)link_all(e, (unsigned)r->ad[a].child - 1u);   /* a failing child is dropped inside */
		}
	return TB_OK;
fail:
	if (r->is_host)
		return rc;
	LOG(e, "obcm: link bring-up failed at route 0x%llx (%d), router dropped", (unsigned long long)r->route, rc);
	e->last_error = rc;
	e->lost++;
	drop_subtree(e, idx);
	return TB_OK;
}

/* ---- public API ---- */

struct obcm_enum *obcm_enum_create(struct obcm_cfg *cfg, const struct obcm_enum_opts *opt)
{
	struct obcm_enum *e;

	if (!cfg || !cfg->ops || !cfg->ops->alloc)
		return NULL;
	e = cfg->ops->alloc(cfg->ops->ctx, sizeof(*e));
	if (!e)
		return NULL;
	memset(e, 0, sizeof(*e));
	e->cfg = cfg;
	if (opt)
		e->opt = *opt;
	return e;
}

void obcm_enum_destroy(struct obcm_enum *e)
{
	if (e)
		e->cfg->ops->free(e->cfg->ops->ctx, e);
}

struct obcm_router *obcm_enum_find(struct obcm_enum *e, uint64_t route)
{
	unsigned i;

	route &= ~OBCM_ROUTE_CM;
	for (i = 0; i < e->nrt; i++)
		if (e->rt[i].used && e->rt[i].route == route)
			return &e->rt[i];
	return NULL;
}

int obcm_enum_run(struct obcm_enum *e, const struct obcm_host_static *hs)
{
	struct obcm_router *h;
	unsigned a;
	int rc;

	if (!e)
		return TB_ERR_INVAL;
	e->lost = e->bonded = e->unsupported = 0;
	e->last_error = 0;
	rc = build_host(e, hs);
	if (rc)
		return rc;
	h = &e->rt[0];
	/* host router TMU capability (id 3): the root time of every device router's time post is read there (macOS
	 * Switch::getLocalTime on the root switch, PROVEN). Read only. HW tb5dp-s1: host ROUTER_CS_1 chain starts at 0x1b,
	 * header 0x43200335 (id 3). */
	rc = find_cap(e, 0, OBCM_SPACE_ROUTER, 0, OBCM_CAP_ID_MASK << OBCM_CAP_ID_SHIFT, OBCM_CAPID_TMU << OBCM_CAP_ID_SHIFT,
		      &h->tmu_cap);
	if (rc)
		return rc;
	/* host: unlock lane adapters (ASAHI-derived, macOS implicit) and find caps */
	for (a = 1; a <= h->max_adapter; a++) {
		if (!is_lane(&h->ad[a]))
			continue;
		rc = unlock_port(e, h, a);
		if (rc)
			return rc;
		rc = scan_lane_caps(e, h, a);
		if (rc)
			return rc;
	}
	/* Apple VSE cable word: a branch decided by hardware testing. Default off. VSE+0x15 is never written. */
	if (e->opt.cable_word_enable) {
		uint32_t v;

		rc = find_cap(e, 0, OBCM_SPACE_ROUTER, 0, 0xffff00u, (uint32_t)OBCM_CAPID_VSE << OBCM_CAP_ID_SHIFT, &h->vse_cap);
		if (rc)
			return rc;
		if (h->vse_cap) {
			rc = rd(e, 0, OBCM_SPACE_ROUTER, 0, (unsigned)h->vse_cap + 1u, 1, &v);
			if (rc)
				return rc;
			if (v != e->opt.cable_word) {
				v = e->opt.cable_word;
				rc = wr(e, 0, OBCM_SPACE_ROUTER, 0, (unsigned)h->vse_cap + 1u, 1, &v);
				if (rc)
					return rc;
			}
		}
	}
	for (a = 1; a <= h->max_adapter; a++) {
		struct obcm_adapter *ad = &h->ad[a];

		if (is_lane(ad) && !ad->disabled && ad->lane == 1) {
			rc = discover_port(e, 0, a);
			if (rc)
				return rc;
		}
	}
	rc = link_all(e, 0);
	if (e->opt.done_hook)
		e->opt.done_hook(e->opt.hook_ctx, e);
	return rc;
}

int obcm_enum_plug(struct obcm_enum *e, uint64_t route, uint8_t adapter, int unplug)
{
	struct obcm_router *r;
	unsigned idx, a = adapter;
	int rc;

	if (!e)
		return TB_ERR_INVAL;
	r = obcm_enum_find(e, route);
	if (!r || a == 0 || a > r->max_adapter || !is_lane(&r->ad[a]))
		return TB_ERR_INVAL;
	idx = (unsigned)(r - e->rt);
	if (unplug) {
		if (r->ad[a].child)
			drop_subtree(e, (unsigned)r->ad[a].child - 1u);
		r->ad[a].link_up = 0;
		if (r->ad[a].dual)
			r->ad[r->ad[a].dual].link_up = 0;
		if (e->opt.done_hook)
			e->opt.done_hook(e->opt.hook_ctx, e);
		return TB_OK;
	}
	if (r->ad[a].lane != 1 || r->ad[a].disabled || r->ad[a].child || (!r->is_host && a == r->upstream))
		return TB_OK;     /* only a primary downstream lane adapter leads to a child */
	rc = discover_port(e, idx, a);
	if (rc)
		return rc;
	if (!r->ad[a].child)
		return TB_OK;
	rc = link_all(e, (unsigned)r->ad[a].child - 1u);
	if (e->opt.done_hook)
		e->opt.done_hook(e->opt.hook_ctx, e);
	return rc;
}
