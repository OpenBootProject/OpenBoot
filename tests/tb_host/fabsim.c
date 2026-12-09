/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* fabsim.c: see fabsim.h. Host test code; independent of obcm_pkt.c (own CRC, own bit parsing). */
#include <string.h>
#include "fabsim.h"

/* ---- independent CRC32C: table built per call site from the reflected polynomial; the polynomial
 * 0x82F63B78 is PROVEN. Different algorithm from obcm_crc32c (table, not bitwise). */
static uint32_t sim_crc(const uint8_t *p, size_t n)
{
	uint32_t tab[256], c = 0xffffffffu, i, k;

	for (i = 0; i < 256; i++) {
		uint32_t v = i;
		for (k = 0; k < 8; k++)
			v = (v & 1) ? 0x82F63B78u ^ (v >> 1) : v >> 1;
		tab[i] = v;
	}
	while (n--)
		c = tab[(c ^ *p++) & 0xff] ^ (c >> 8);
	return ~c;
}

/* DROMs observed on the reference system (macOS, 2026-12): structure and content byte for byte as read from the
 * dock and the display, except the unique-ID field (bytes 1..8), which is a synthetic value, with crc8 recomputed.
 * The data CRC32C does not cover the UID and is unchanged. Layout: 22-byte header (vendor 0x003d / model 0x0029 /
 * rev 2 / eeprom 1 for the dock), disabled port entries 13, 14, 16, DP entries 11, 12, 19 (5 bytes), eight 8-byte
 * lane entries (pairs 1-2, 3-4, 5-6, 7-8), PCIe entries 9, 10, 17, 18, NUL-terminated name strings (idx 1, 2),
 * idx 8, product blob idx 9, USB port map idx 11. The meaning of the PCIe entry data, idx 8 and idx 11 is UNKNOWN. */
/* TS5 Plus */
static const uint8_t ts5_drom[190] = {
	0xb7, 0x01, 0xa0, 0x00, 0x00, 0x00, 0x00, 0x87, 0x80, 0x94, 0x17, 0x8a,
	0x37, 0x01, 0xb1, 0x00, 0x3d, 0x00, 0x29, 0x00, 0x02, 0x01, 0x02, 0xcd,
	0x02, 0xce, 0x02, 0xd0, 0x05, 0x8b, 0x00, 0x00, 0x00, 0x05, 0x8c, 0x00,
	0x00, 0x00, 0x05, 0x93, 0x00, 0x00, 0x00, 0x08, 0x81, 0x80, 0x02, 0x00,
	0x00, 0x00, 0x00, 0x08, 0x82, 0x90, 0x01, 0x00, 0x00, 0x00, 0x00, 0x08,
	0x83, 0x80, 0x04, 0x00, 0x00, 0x00, 0x00, 0x08, 0x84, 0x90, 0x03, 0x00,
	0x00, 0x00, 0x00, 0x08, 0x85, 0x80, 0x06, 0x00, 0x00, 0x00, 0x00, 0x08,
	0x86, 0x90, 0x05, 0x00, 0x00, 0x00, 0x00, 0x08, 0x87, 0x80, 0x08, 0x00,
	0x00, 0x00, 0x00, 0x08, 0x88, 0x90, 0x07, 0x00, 0x00, 0x00, 0x00, 0x0b,
	0x89, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x8a,
	0x40, 0x03, 0x91, 0x60, 0x03, 0x92, 0x80, 0x11, 0x01, 0x43, 0x61, 0x6c,
	0x44, 0x69, 0x67, 0x69, 0x74, 0x2c, 0x20, 0x49, 0x6e, 0x63, 0x2e, 0x00,
	0x0b, 0x02, 0x54, 0x53, 0x35, 0x20, 0x50, 0x6c, 0x75, 0x73, 0x00, 0x03,
	0x08, 0x09, 0x0f, 0x09, 0x20, 0x04, 0x88, 0x21, 0x29, 0x00, 0x01, 0x71,
	0x00, 0x00, 0x00, 0x00, 0x02, 0x11, 0x0b, 0x01, 0x81, 0x94, 0x02, 0x82,
	0x95, 0x03, 0x83, 0x96, 0x04, 0x84, 0x97, 0x05, 0x00, 0x00,
};

/* Studio Display XDR (header vendor 0x0001 / model 0x8024: meaning UNKNOWN; product 05ac:7901 rev 3 in idx 9) */
static const uint8_t xdr_drom[191] = {
	0x64, 0x01, 0xb0, 0x00, 0x00, 0x00, 0x00, 0x87, 0x80, 0xa6, 0xa0, 0x6b,
	0x2f, 0x01, 0xb2, 0x00, 0x01, 0x00, 0x24, 0x80, 0x03, 0x14, 0x02, 0xcd,
	0x02, 0xce, 0x02, 0xd0, 0x05, 0x8b, 0x00, 0x00, 0x00, 0x05, 0x8c, 0x00,
	0x00, 0x00, 0x05, 0x93, 0x00, 0x00, 0x00, 0x08, 0x81, 0x80, 0x02, 0x00,
	0x00, 0x00, 0x00, 0x08, 0x82, 0x90, 0x01, 0x00, 0x00, 0x00, 0x00, 0x08,
	0x83, 0x80, 0x04, 0x00, 0x00, 0x00, 0x00, 0x08, 0x84, 0x90, 0x03, 0x00,
	0x00, 0x00, 0x00, 0x08, 0x85, 0x80, 0x06, 0x00, 0x00, 0x00, 0x00, 0x08,
	0x86, 0x90, 0x05, 0x00, 0x00, 0x00, 0x00, 0x08, 0x87, 0x80, 0x08, 0x00,
	0x00, 0x00, 0x00, 0x08, 0x88, 0x90, 0x07, 0x00, 0x00, 0x00, 0x00, 0x0b,
	0x89, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x8a,
	0x40, 0x03, 0x91, 0x60, 0x03, 0x92, 0x80, 0x08, 0x01, 0x41, 0x70, 0x70,
	0x6c, 0x65, 0x00, 0x15, 0x02, 0x53, 0x74, 0x75, 0x64, 0x69, 0x6f, 0x20,
	0x44, 0x69, 0x73, 0x70, 0x6c, 0x61, 0x79, 0x20, 0x58, 0x44, 0x52, 0x00,
	0x03, 0x08, 0x09, 0x0f, 0x09, 0x20, 0x04, 0xac, 0x05, 0x01, 0x79, 0x14,
	0x66, 0x00, 0x00, 0x00, 0x00, 0x03, 0x11, 0x0b, 0x01, 0x81, 0x94, 0x02,
	0x82, 0x95, 0x03, 0x83, 0x96, 0x04, 0x84, 0x97, 0x05, 0x00, 0x00,
};

static uint8_t sim_crc8(const uint8_t *p, size_t n)
{
	uint8_t c = 0xff;
	size_t i, k;

	for (i = 0; i < n; i++) {
		c ^= p[i];
		for (k = 0; k < 8; k++)
			c = (c & 0x80) ? (uint8_t)((c << 1) ^ 0x07) : (uint8_t)(c << 1);
	}
	return c;
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void wbe32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

struct fabsim *fabsim_create(const struct tb_ops *ops)
{
	struct fabsim *s = ops->alloc(ops->ctx, sizeof(*s));

	if (!s)
		return NULL;
	memset(s, 0, sizeof(*s));
	s->ops = ops;
	return s;
}

void fabsim_destroy(struct fabsim *s)
{
	int i;

	if (!s)
		return;
	for (i = 0; i < FABSIM_MAX_ROUTERS; i++) {
		int a;

		if (s->r[i].drom)
			s->ops->free(s->ops->ctx, s->r[i].drom);
		for (a = 0; a < FABSIM_MAX_ADAPTERS; a++) {
			if (s->r[i].ad[a].hop)
				s->ops->free(s->ops->ctx, s->r[i].ad[a].hop);
			if (s->r[i].ad[a].ctr)
				s->ops->free(s->ops->ctx, s->r[i].ad[a].ctr);
		}
	}
	s->ops->free(s->ops->ctx, s);
}

int fabsim_add_router(struct fabsim *s, int parent_router, int parent_adapter, uint16_t vid, uint16_t did,
		      unsigned max_adapter, unsigned upstream_adapter)
{
	int idx = s->nrouters;
	struct fabsim_router *r;
	unsigned a, depth = 0;

	if (idx >= FABSIM_MAX_ROUTERS || max_adapter >= FABSIM_MAX_ADAPTERS)
		return TB_ERR_INVAL;
	r = &s->r[idx];
	memset(r, 0, sizeof(*r));
	r->used = 1;
	r->parent_router = parent_router;
	r->parent_adapter = parent_adapter;
	r->max_adapter = max_adapter;
	for (a = 0; a < FABSIM_MAX_ADAPTERS; a++)
		{ r->ad[a].peer_router = -1; r->ad[a].bond_reads_left = -1; }
	if (parent_router >= 0) {
		struct fabsim_router *p = &s->r[parent_router];
		/* the parent's downstream adapter and our upstream adapter are linked */
		p->ad[parent_adapter].peer_router = idx;
		p->ad[parent_adapter].peer_adapter = (int)upstream_adapter;
		r->ad[upstream_adapter].peer_router = parent_router;
		r->ad[upstream_adapter].peer_adapter = parent_adapter;
		depth = 1;
		{ int q = parent_router; while (s->r[q].parent_router >= 0) { depth++; q = s->r[q].parent_router; } }
	}
	/* ROUTER_CS_0: vendor 15:0, product 31:16 (PROVEN, ROUTER_CS_0 layout) */
	r->cs[0] = (uint32_t)vid | (uint32_t)did << 16;
	/* ROUTER_CS_1: upstream adapter 13:8, max adapter 19:14, depth 22:20 (PROVEN, ROUTER_CS_1 layout) */
	r->cs[1] = (upstream_adapter & 0x3f) << 8 | (max_adapter & 0x3f) << 14 | (depth & 7) << 20;
	/* ROUTER_CS_4: USB4Version 31:24 = 0x40 (USB4 v2; PROVEN for the host: ADT spec-version 0x40).
	 * For device routers GUESS. */
	r->cs[4] = 0x40u << 24;
	/* ROUTER_CS_6: RouterReady bit 24 (PROVEN bit; "ready from the start" is a GUESS) */
	r->cs[6] = 1u << 24;
	s->nrouters++;
	return idx;
}

int fabsim_set_adapter(struct fabsim *s, int r, unsigned a, uint32_t type)
{
	if (r < 0 || r >= s->nrouters || a == 0 || a > s->r[r].max_adapter)
		return TB_ERR_INVAL;
	s->r[r].ad[a].type = type;
	s->r[r].ad[a].cs[2] = type & 0xffffff; /* ADP_CS_2 holds the adapter type: GUESS (spec convention, not established) */
	return TB_OK;
}

int fabsim_set_drom(struct fabsim *s, int r, const uint8_t *drom, size_t len)
{
	uint8_t *c;

	if (r < 0 || r >= s->nrouters)
		return TB_ERR_INVAL;
	c = s->ops->alloc(s->ops->ctx, len ? len : 1);
	if (!c)
		return TB_ERR_NOMEM;
	memcpy(c, drom, len);
	if (s->r[r].drom)
		s->ops->free(s->ops->ctx, s->r[r].drom);
	s->r[r].drom = c;
	s->r[r].drom_len = len;
	return TB_OK;
}

void fabsim_set_bar(struct fabsim *s, int r, const uint32_t *dw7)
{
	unsigned i;

	for (i = 0; i < 7; i++)
		s->r[r].bar[i] = dw7[i];
	s->r[r].bar_valid = 1;
}

void fabsim_set_caps(struct fabsim *s, int r, uint32_t supported)
{
	s->r[r].cap_supported = supported;
}

/* ---- presets ---- */

int fabsim_preset_host(struct fabsim *s)
{
	/* PROVEN (ADT acio1 portmap):
	 * 1,2 lane (0x1); 3 PCIe down (0x100101); 4 USB3 down (0x200101); 5,6,9,10 DP IN (0x0e0101);
	 * 7 NHI (0x2); 8 DP OUT (0x0e0102, disabled by the macOS CM); 11 USB Gen T (0x210101).
	 * VID 0x05AC, DID 0x2012 (ADT vid-did). Upstream adapter = NHI = 7. The macOS capture (2026-12) matched this map. One
	 * difference kept on purpose: macOS reports adapter 8 with type 0 ("inactive"); whether the hardware reads 0 or macOS
	 * reports 0 for a disabled adapter is not visible, so the type stays 0xe0102 + disabled here. Adapter 7 (NHI) is not
	 * shown by macOS. */
	static const uint32_t types[12] = { 0, 0x1, 0x1, 0x100101, 0x200101, 0xe0101, 0xe0101, 0x2,
					    0xe0102, 0xe0101, 0xe0101, 0x210101 };
	int r = fabsim_add_router(s, -1, 0, 0x05AC, 0x2012, 11, 7), a;

	if (r < 0)
		return r;
	for (a = 1; a <= 11; a++)
		fabsim_set_adapter(s, r, (unsigned)a, types[a]);
	s->r[r].ad[8].disabled = 1;          /* the CM disables it; the router itself does not: GUESS */
	s->r[r].cap_supported = 0x3;         /* GUESS: which router capabilities answer "supported" */
	return r;
}

static uint32_t *lane1(struct fabsim *s, int r, unsigned a);

/* Shared by the dock and the display: the JHL9580-class router observed on the reference system (macOS, 2026-12).
 * Vendor 0x8087, device 0x5786, revision 0x85, max adapter 23, upstream adapter 1, USB4 v2. Adapters (observed):
 * 1-8 lane pairs, 9 PCIe up (0x100102), 0xA / 0x11 / 0x12 PCIe down (0x100101), 0xB / 0xC / 0x13 DP OUT (0xe0102),
 * 0x14 USB3 up (0x200102), 0x15-0x17 USB3 down (0x200101); 0xD-0x10 absent (types not in the capture, hot-plug
 * packets were seen for 13, 14, 16). Lane capability placement: GUESS. No router TMU capability is added (placement UNKNOWN; tests add it where they need it). Op 0x33 answers
 * (observed: supported); the id order of the five observed values is GUESS. */
static int jhl9580(struct fabsim *s, int parent, unsigned padp, const uint8_t *drom, size_t dlen, uint64_t uid)
{
	static const uint32_t types[24] = { 0, 1, 1, 1, 1, 1, 1, 1, 1, 0x100102, 0x100101, 0xe0102, 0xe0102, 0, 0, 0, 0,
					    0x100101, 0x100101, 0xe0102, 0x200102, 0x200101, 0x200101, 0x200101 };
	/* observed: Max USB3 20, Min DP Main 6, Max PCIe 76, Reserved 0, Min DP Aux 1 */
	static const uint32_t bar[7] = { 1u | 20u << 16, 2u | 6u << 16, 3u | 76u << 16, 4u | 0u << 16, 5u | 1u << 16, 0, 0 };
	uint8_t *d;
	unsigned a;
	int r = fabsim_add_router(s, parent, (int)padp, 0x8087, 0x5786, 23, 1);

	if (r < 0)
		return r;
	for (a = 1; a <= 23; a++)
		if (types[a])
			fabsim_set_adapter(s, r, a, types[a]);
	for (a = 1; a <= 8; a++) {
		fabsim_add_lane_caps(s, r, a, 2, 0xe);
		if (a & 1)
			fabsim_set_dual(s, r, a, a + 1);
	}
	s->r[r].cap_supported = 0x1;            /* GUESS: which capabilities answer "supported" */
	fabsim_set_bar(s, r, bar);
	d = s->ops->alloc(s->ops->ctx, dlen);
	if (!d)
		return TB_ERR_NOMEM;
	memcpy(d, drom, dlen);
	{
		unsigned i;
		for (i = 0; i < 8; i++)
			d[1 + i] = (uint8_t)(uid >> (8 * i));
		d[0] = sim_crc8(d + 1, 8);
	}
	fabsim_set_drom(s, r, d, dlen);
	s->ops->free(s->ops->ctx, d);
	return r;
}

int fabsim_preset_ts5(struct fabsim *s, int host)
{
	/* observed on the reference system (macOS, 2026-12): CalDigit TS5 Plus behind host adapter 1; the UID is synthetic */
	return jhl9580(s, host, 1, ts5_drom, sizeof(ts5_drom), 0x808700000000A001ull);
}

int fabsim_preset_xdr(struct fabsim *s, int parent, unsigned parent_adapter)
{
	/* observed on the reference system (macOS, 2026-12): a Studio Display XDR enumerates as a router, same silicon and
	 * layout as the dock, product 05ac:7901 rev 3 (in its DROM); two of them chain behind the dock (routes 0x301,
	 * 0x30301). The UID is synthetic and differs per call. */
	return jhl9580(s, parent, parent_adapter, xdr_drom, sizeof(xdr_drom), 0x808700000000B001ull + (uint64_t)s->nrouters);
}

/* Observed link state (macOS, 2026-12), Gen4 on all three links: host 1-2 <-> dock 1-2 and dock 3-4 <-> XDR1 1-2
 * asymmetric (3 TX / 1 RX: width field 4 on the host side, 8 on the device side), XDR1 3-4 <-> XDR2 1-2 symmetric
 * dual (width 2). Both lanes of a pair show the same width. The field encoding of the width is GUESS (read as the
 * LANE_ADP_CS_1 current width bits 25:20). */
int fabsim_link_h0_chain(struct fabsim *s, int host, int ts5, int xdr1, int xdr2)
{
	static const unsigned w_up[3] = { 4, 4, 2 }, w_dn[3] = { 8, 8, 2 };
	int ra[3] = { host, ts5, xdr1 }, rb[3] = { ts5, xdr1, xdr2 };
	unsigned pa[3] = { 1, 3, 3 }, k, l;

	for (k = 0; k < 3; k++) {
		if (ra[k] < 0 || rb[k] < 0)
			return TB_ERR_INVAL;
		for (l = 0; l < 2; l++) {
			uint32_t *v1, *v2;

			fabsim_link_lanes(s, ra[k], pa[k] + l, rb[k], 1 + l, 2 /* Gen4 */);
			v1 = lane1(s, ra[k], pa[k] + l); v2 = lane1(s, rb[k], 1 + l);
			if (v1) *v1 = (*v1 & ~(0x3fu << 20)) | w_up[k] << 20;
			if (v2) *v2 = (*v2 & ~(0x3fu << 20)) | w_dn[k] << 20;
		}
	}
	return TB_OK;
}

/* Route string to a router: level i = the adapter taken on the i-th router of the chain (own packing:
 * 6 bits per level, 8-bit stride, levels 4..6 in the upper dword). */
int fabsim_route_of(const struct fabsim *s, int router, uint64_t *route)
{
	int chain[8], n = 0, q = router, i;
	uint64_t rt = 0;

	if (router < 0 || router >= s->nrouters)
		return TB_ERR_INVAL;
	while (s->r[q].parent_router >= 0) {
		if (n >= 7)
			return TB_ERR_INVAL;
		chain[n++] = s->r[q].parent_adapter;
		q = s->r[q].parent_router;
	}
	for (i = 0; i < n; i++) {
		unsigned lvl = (unsigned)(n - 1 - i);
		unsigned sh = lvl < 4 ? lvl * 8 : 32 + (lvl - 4) * 8;
		rt |= (uint64_t)chain[i] << sh;
	}
	*route = rt;
	return TB_OK;
}

/* ---- request handling ---- */

/* Walk a route (hand-rolled): returns the router index or -1. A zero level ends the route. */
static int walk(const struct fabsim *s, uint32_t hi, uint32_t lo)
{
	int cur = 0, lvl;

	if (s->nrouters == 0)
		return -1;
	for (lvl = 0; lvl < 7; lvl++) {
		uint32_t w = lvl < 4 ? lo : hi;
		unsigned sh = (unsigned)(lvl % 4) * 8, a;
		const struct fabsim_router *r = &s->r[cur];

		a = (w >> sh) & 0x3f;
		if (a == 0)
			break;
		if (a > r->max_adapter || r->ad[a].peer_router < 0 || r->ad[a].disabled)
			return -1;
		/* only a link from a downstream adapter to a child is walked */
		if (s->r[r->ad[a].peer_router].parent_router != cur)
			return -1;
		cur = r->ad[a].peer_router;
	}
	/* anything non-zero after a zero level is malformed */
	for (; lvl < 7; lvl++) {
		uint32_t w = lvl < 4 ? lo : hi;
		if (((w >> ((unsigned)(lvl % 4) * 8)) & 0x3f) != 0)
			return -1;
	}
	return cur;
}

/* GUESS: error-ack layout (UNKNOWN) and codes: we put a nonzero code in the low byte. */
#define SIM_ERR_BAD_TARGET 1  /* GUESS */
#define SIM_ERR_BAD_ADDR 2    /* GUESS */

static size_t build_err(uint8_t *out, uint32_t hi, uint32_t lo, uint32_t code)
{
	wbe32(out, hi); wbe32(out + 4, lo); wbe32(out + 8, code);
	wbe32(out + 12, sim_crc(out, 12));
	return 16;
}

static void op_complete(struct fabsim_router *r)
{
	r->cs[26] = r->op_result;
	r->op_pending = 0;
}

/* Execute an accepted router operation (GUESS semantics except DROM read / capabilities shapes from). */
static void op_start(struct fabsim *s, struct fabsim_router *r, uint32_t cmd)
{
	uint32_t opc = cmd & 0xff, meta = r->cs[25], status = 0, ons = 0;
	unsigned i;

	if (opc == OBCM_OP_DROM_READ) {
		/* obcm_enum fix: bit 15 belongs to the length field (dwords << 15), so the offset field is bits 14:2 (GUESS width; macOS masks with 0xfffc) */
		uint32_t off = meta & 0x7ffc, n = (meta >> 15) & 0x1f;
		/* the chunk limit 16 is PROVEN for macOS reads; behaviour above it is a GUESS (status 1) */
		if (n == 0 || n > 16) {
			status = 1;
		} else {
			for (i = 0; i < n; i++) {
				uint8_t b[4] = { 0, 0, 0, 0 };
				size_t k, p = off + 4u * i;
				for (k = 0; k < 4; k++)
					if (r->drom && p + k < r->drom_len)
						b[k] = r->drom[p + k];
				/* data dwords are stored little-endian in config space (GUESS) */
				r->cs[9 + i] = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
			}
		}
	} else if (opc == OBCM_OP_GET_CAPABILITIES) {
		uint32_t cap = meta & 0xf;
		/* result bit 31 = supported (PROVEN for the macOS reading); the set of supported caps is a GUESS */
		r->cs[25] = cap | ((r->cap_supported >> cap & 1) ? 1u << 31 : 0);
	} else if (opc == OBCM_OP_SET_CAPABILITIES) {
		uint32_t cap = meta & 0xf;
		if (!(r->cap_supported >> cap & 1))
			ons = 1;
		else if (meta & 0x100)
			r->cap_enabled |= 1u << cap;
		else
			r->cap_enabled &= ~(1u << cap);
	} else if (opc == OBCM_OP_BUFFER_ALLOC_REQUEST && r->bar_valid) {
		for (i = 0; i < 7; i++)
			r->cs[9 + i] = r->bar[i];
	} else {
		/* DP resource 0x10/0x11/0x12, 0x33 and the rest: semantics UNKNOWN, answered "not supported" */
		ons = 1;
	}
	s->ops_done++;
	r->op_result = opc | (status << 24) | (ons ? 1u << 30 : 0);
	if (s->op_hang) {
		r->op_pending = 1;
		r->op_reads_left = 0xffffffffu;
		r->cs[26] = (1u << 31) | opc;
		return;
	}
	if (s->op_busy_reads) {
		r->op_pending = 1;
		r->op_reads_left = s->op_busy_reads;
		r->cs[26] = (1u << 31) | opc;
	} else {
		op_complete(r);
	}
}


/* ---- obcm_enum: lane adapters and bonding (GUESS model; the bonding trigger LB = LANE_ADP_CS_1 bit 15 is PROVEN) ---- */

static uint32_t *lane1(struct fabsim *s, int r, unsigned a)
{
	struct fabsim_adapter *ad = &s->r[r].ad[a];

	return ad->lane_cap ? &ad->cs[ad->lane_cap + 1] : NULL;
}

/* A bond succeeds when both lane pairs are linked, up, target width is dual on all four adapters and the speed
 * is Gen2 / Gen3 (GUESS: the hardware condition; the CM predicate is PROVEN). */
static int bond_possible(struct fabsim *s, int r, unsigned a)
{
	struct fabsim_adapter *ad = &s->r[r].ad[a];
	unsigned set[2] = { a, (unsigned)ad->dual }, k;

	if (!ad->dual || ad->peer_router < 0)
		return 0;
	for (k = 0; k < 2; k++) {
		struct fabsim_adapter *x = &s->r[r].ad[set[k]];
		uint32_t *v = lane1(s, r, set[k]), *pv;

		if (!v || x->peer_router < 0 || !(pv = lane1(s, x->peer_router, (unsigned)x->peer_adapter)))
			return 0;
		if (((*v >> 4) & 0x3f) != 0x3 || ((*pv >> 4) & 0x3f) != 0x3 || ((*v >> 26) & 0xf) != 2)
			return 0;
		if (((*v >> 16) & 0xf) == 2)
			return 0;
	}
	return 1;
}

static void bond_complete(struct fabsim *s, int r, unsigned a)
{
	struct fabsim_adapter *ad = &s->r[r].ad[a];
	unsigned set[2] = { a, (unsigned)ad->dual }, k;

	ad->bond_reads_left = -1;
	if (s->bond_never || !bond_possible(s, r, a))
		return;
	for (k = 0; k < 2; k++) {
		struct fabsim_adapter *x = &s->r[r].ad[set[k]];
		uint32_t *v = lane1(s, r, set[k]), *pv = lane1(s, x->peer_router, (unsigned)x->peer_adapter);

		*v = (*v & ~(0x3fu << 20)) | 2u << 20;
		*pv = (*pv & ~(0x3fu << 20)) | 2u << 20;
	}
}

static void lb_written(struct fabsim *s, int r, unsigned a)
{
	if (s->bond_delay_reads)
		s->r[r].ad[a].bond_reads_left = (int)s->bond_delay_reads;
	else
		bond_complete(s, r, a);
}

void fabsim_add_lane_caps(struct fabsim *s, int r, unsigned a, unsigned widths, unsigned speeds)
{
	struct fabsim_adapter *ad = &s->r[r].ad[a];

	ad->lane_cap = 8;
	ad->cs[1] = (ad->cs[1] & ~0xffu) | 8u;   /* first capability pointer: ADP_CS_1 bits 7:0 (HW tb5-w6a-2) */
	ad->cs[8] = 1u << 8 | 0x10u | (speeds & 0xf) << 16 | (widths & 0x3f) << 20;
	ad->cs[9] = 0x10u;                    /* target width single: GUESS initial value */
	ad->cs[0x10] = 6u << 8;               /* USB4 port capability, id 6, end of chain */
}

void fabsim_set_dual(struct fabsim *s, int r, unsigned a, unsigned b)
{
	s->r[r].ad[a].dual = (int)b;
	s->r[r].ad[b].dual = (int)a;
}

int fabsim_link_lanes(struct fabsim *s, int r1, unsigned a1, int r2, unsigned a2, unsigned speed)
{
	uint32_t *v1, *v2;

	if (r1 < 0 || r2 < 0 || r1 >= s->nrouters || r2 >= s->nrouters)
		return TB_ERR_INVAL;
	s->r[r1].ad[a1].peer_router = r2; s->r[r1].ad[a1].peer_adapter = (int)a2;
	s->r[r2].ad[a2].peer_router = r1; s->r[r2].ad[a2].peer_adapter = (int)a1;
	v1 = lane1(s, r1, a1); v2 = lane1(s, r2, a2);
	if (v1) *v1 = (*v1 & ~0x3fff0000u) | 2u << 26 | (speed & 0xf) << 16 | 1u << 20;
	if (v2) *v2 = (*v2 & ~0x3fff0000u) | 2u << 26 | (speed & 0xf) << 16 | 1u << 20;
	return TB_OK;
}

void fabsim_lock_adapter(struct fabsim *s, int r, unsigned a)
{
	s->r[r].ad[a].cs[4] |= 1u << 31;
}

void fabsim_add_adapter_cap(struct fabsim *s, int r, unsigned a, unsigned id, unsigned off)
{
	struct fabsim_adapter *ad = &s->r[r].ad[a];

	ad->cs[off] = id << 8 | (ad->cs[1] & 0xffu);
	ad->cs[1] = (ad->cs[1] & ~0xffu) | off;
}

void fabsim_add_dp_cap(struct fabsim *s, int r, unsigned a, unsigned off)
{
	fabsim_add_adapter_cap(s, r, a, 4, off);
	s->r[r].ad[a].dp_cap = off;
}

void fabsim_add_router_cap(struct fabsim *s, int r, unsigned id, unsigned off)
{
	struct fabsim_router *x = &s->r[r];

	x->cs[off] = id << 8 | (x->cs[1] & 0xffu);
	x->cs[1] = (x->cs[1] & ~0xffu) | off;
}

int fabsim_handle(struct fabsim *s, const uint8_t *req, size_t len, uint8_t pdf,
		  uint8_t *resp, size_t cap, size_t *rlen, uint8_t *rpdf)
{
	uint32_t hi, lo, h, off, n, adp, spc, seq, i;
	struct fabsim_router *r;
	int ri;
	size_t out = 0;

	*rlen = 0;
	*rpdf = pdf;
	s->frames++;
	if (cap < 256)
		return TB_ERR_INVAL;
	if (s->drop_next) { s->drop_next = 0; return TB_OK; }
	if ((pdf != 1 && pdf != 2) || len < 16 || (len & 3) || len > 256)
		return TB_OK;                                   /* GUESS: malformed -> silence */
	if (be32(req + len - 4) != sim_crc(req, len - 4))
		return TB_OK;                                   /* GUESS: bad CRC -> silence */
	hi = be32(req); lo = be32(req + 4); h = be32(req + 8);
	off = h & 0x1fff; n = (h >> 13) & 0x3f; adp = (h >> 19) & 0x3f; spc = (h >> 25) & 3; seq = (h >> 27) & 3;
	if (pdf == 1 && len != 16)
		return TB_OK;
	if (pdf == 2 && len != 16 + 4 * n)
		return TB_OK;
	if (n == 0 || n > 60)
		return TB_OK;
	/* the cm bit does not take part in routing */
	ri = walk(s, hi & 0x7fffffffu, lo);
	if (ri < 0) {
		out = build_err(resp, hi, lo, SIM_ERR_BAD_TARGET);
		*rpdf = 4; s->errors_sent++;
		goto finish;
	}
	r = &s->r[ri];
	{
		uint32_t *cs = NULL;
		uint32_t lim = FABSIM_CS_DW;

		if (spc == 2 && adp == 0) {
			cs = r->cs;
		} else if (spc == 1 && adp >= 1 && adp <= r->max_adapter && !r->ad[adp].not_impl) {
			cs = r->ad[adp].cs;
		} else if ((spc == 0 || spc == 3) && adp >= 1 && adp <= r->max_adapter && r->ad[adp].type) {
			/* obcm_tunnel: path space 2 dwords per HopID (HopID up to 0x7ff), counter space 3 dwords per counter (256 counters): GUESS sizes */
			uint32_t **pp = spc == 0 ? &r->ad[adp].hop : &r->ad[adp].ctr;

			lim = spc == 0 ? 4096u : 768u;
			/* counter space: ADP_CS_1 bits 18:8 counter sets when non-zero (HW tb5-w6d-4: host DP IN 1 set, ERR_ADDR on set 1) */
			if (spc == 3 && ((r->ad[adp].cs[1] >> 8) & 0x7ffu))
				lim = 3u * ((r->ad[adp].cs[1] >> 8) & 0x7ffu);
			if (!*pp) {
				*pp = s->ops->alloc(s->ops->ctx, lim * sizeof(uint32_t));
				if (*pp)
					memset(*pp, 0, lim * sizeof(uint32_t));
			}
			cs = *pp;
		}
		if (!cs || off + n > lim) {
			out = build_err(resp, hi, lo, SIM_ERR_BAD_ADDR);
			*rpdf = 4; s->errors_sent++;
			goto finish;
		}
		if (pdf == 1) {
			s->reads++;
			if (spc == 2 && off <= 26 && off + n > 26 && r->op_pending) {
				if (r->op_reads_left && r->op_reads_left != 0xffffffffu)
					r->op_reads_left--;
				if (r->op_reads_left == 0)
					op_complete(r);
			}
			wbe32(resp, hi); wbe32(resp + 4, lo);
			wbe32(resp + 8, (h & ~(3u << 27)) | ((s->wrong_seq_next ? seq + 1 : seq) & 3) << 27);
			for (i = 0; i < n; i++) {
				uint32_t v = cs[off + i], idx = off + i;

				if (spc == 2 && idx == 6) {
					/* obcm_enum: delayed / hung RouterReady and ConfigReady (GUESS: whether the router shows them late) */
					if (r->rr_delay_reads) { r->rr_delay_reads--; v &= ~(1u << 24); }
					else if (r->rr_hang) v &= ~(1u << 24);
					if (r->slp_armed) {
						if (r->slp_delay_reads) r->slp_delay_reads--;
						else if (!r->slp_hang) v |= 1u;
					}
					if (r->cr_armed) {
						if (r->cr_delay_reads) r->cr_delay_reads--;
						else if (!r->cr_hang) v |= 1u << 25;
					}
				}
				if (spc == 1 && r->ad[adp].lane_cap && idx == r->ad[adp].lane_cap + 1u) {
					struct fabsim_adapter *la = &r->ad[adp];

					if (la->bond_reads_left > 0 && --la->bond_reads_left == 0)
						bond_complete(s, ri, (unsigned)adp);
					v = cs[idx];
					if (la->train_reads) { la->train_reads--; v = (v & ~(0xfu << 26)) | 1u << 26; }
				}
				wbe32(resp + 12 + 4 * i, v);
			}
			out = 12 + 4 * n + 4;
			*rpdf = 1;
		} else {
			int deact = spc == 0 && r->ad[adp].hop_deact_err && !(off & 1) && !(be32(req + 12) & (1u << 31));

			s->writes++;
			if (deact && r->ad[adp].hop_deact_err == 2) {
				out = build_err(resp, hi, lo, SIM_ERR_BAD_ADDR);
				*rpdf = 4; s->errors_sent++;
				goto finish;
			}
			for (i = 0; i < n; i++) {
				uint32_t v = be32(req + 12 + 4 * i), idx = off + i;
				/* GUESS: read-only registers ignore writes */
				if (spc == 2 && (idx == 0 || idx == 6))
					continue;
				if (spc == 2 && idx == 1)
					v = (cs[1] & ~(7u << 20)) | (v & (7u << 20));   /* obcm_enum: only the depth field is writable (GUESS) */
				if (spc == 1 && idx == 2)
					continue;
				if (spc == 1 && r->ad[adp].lane_cap && idx == r->ad[adp].lane_cap + 1u) {
					/* obcm_enum: state 29:26, speed 19:16, width 25:20 are read-only (GUESS: positions PROVEN) */
					v = (cs[idx] & 0x3fff0000u) | (v & ~0x3fff0000u);
					cs[idx] = v;
					if (v & (1u << 15))
						lb_written(s, ri, (unsigned)adp);
					continue;
				}
				cs[idx] = v;
				if (spc == 1 && r->ad[adp].dp_cap && idx == r->ad[adp].dp_cap + 6u && (v & (1u << 25)) && !r->ad[adp].cmhs_hang)
					cs[idx] &= ~(1u << 25); /* obtb_dp: CM handshake done */
				if (spc == 2 && idx == 5 && (v & (1u << 31)))
					r->cr_armed = 1;
				if (spc == 2 && idx == 5)
					r->slp_armed = (v & 1u) != 0;
				if (spc == 2 && idx == 26 && (v & (1u << 31)))
					op_start(s, r, v);
			}
			if (deact) {
				out = build_err(resp, hi, lo, SIM_ERR_BAD_ADDR);
				*rpdf = 4; s->errors_sent++;
				goto finish;
			}
			wbe32(resp, hi); wbe32(resp + 4, lo);
			wbe32(resp + 8, (h & ~(3u << 27)) | ((s->wrong_seq_next ? seq + 1 : seq) & 3) << 27);
			out = 16;                    /* header echoed incl. length field: GUESS */
			*rpdf = 2;
		}
		if (*rpdf != 4) {
			s->wrong_seq_next = 0;
			wbe32(resp + out - 4, sim_crc(resp, out - 4));
		}
	}
finish:
	if (s->corrupt_next) { s->corrupt_next = 0; resp[out - 1] ^= 0x10; }
	if (s->truncate_next) { s->truncate_next = 0; out -= 4; }
	*rlen = out;
	return TB_OK;
}

int fabsim_xfer(void *ctx, const uint8_t *req, size_t reqlen, uint8_t pdf, uint8_t *resp, size_t cap,
		size_t *resplen, uint8_t *resp_pdf, uint32_t timeout_us)
{
	struct fabsim *s = ctx;
	uint8_t tmp[256];
	int rc;

	(void)timeout_us;
	rc = fabsim_handle(s, req, reqlen, pdf, tmp, sizeof(tmp), resplen, resp_pdf);
	if (rc)
		return rc;
	if (*resplen == 0)
		return TB_ERR_TIMEOUT;
	if (*resplen > cap)
		return TB_ERR_INVAL;
	memcpy(resp, tmp, *resplen);
	return TB_OK;
}

/* ---- events ---- */

static void queue_ev(struct fabsim *s, const uint8_t *f)
{
	unsigned slot = (s->ev_head + s->ev_count) % FABSIM_EVQ;

	if (s->ev_count == FABSIM_EVQ)
		return;                          /* GUESS: overflow drops the newest */
	memcpy(s->evq[slot], f, 16);
	s->ev_count++;
}

static void break_link(struct fabsim *s, int r, unsigned a)
{
	struct fabsim_adapter *ad = &s->r[r].ad[a];
	int peer = ad->peer_router;

	if (peer < 0)
		return;
	{
		struct fabsim_adapter *pa = &s->r[peer].ad[ad->peer_adapter];
		uint32_t *v = lane1(s, r, a), *pv = lane1(s, peer, (unsigned)ad->peer_adapter);

		ad->saved_peer_router = peer; ad->saved_peer_adapter = ad->peer_adapter; ad->saved_valid = 1;
		pa->saved_peer_router = r; pa->saved_peer_adapter = (int)a; pa->saved_valid = 1;
		pa->peer_router = -1;
		ad->peer_router = -1;
		if (v) *v &= ~(0xfu << 26);       /* lane state 0 = no link (INFERRED numbering) */
		if (pv) *pv &= ~(0xfu << 26);
	}
}

int fabsim_unplug(struct fabsim *s, int r, unsigned a)
{
	uint64_t rt;
	uint8_t f[16];

	if (r < 0 || r >= s->nrouters || a == 0 || a > s->r[r].max_adapter)
		return TB_ERR_INVAL;
	if (fabsim_route_of(s, r, &rt))
		return TB_ERR_INVAL;
	if (s->r[r].ad[a].dual)
		break_link(s, r, (unsigned)s->r[r].ad[a].dual);
	break_link(s, r, a);
	/* plug event: route of the router that stays, adapter 5:0, bit 31 = unplug (PROVEN layout, INFERRED polarity) */
	wbe32(f, (uint32_t)(rt >> 32)); wbe32(f + 4, (uint32_t)rt); wbe32(f + 8, a | 1u << 31);
	wbe32(f + 12, sim_crc(f, 12));
	queue_ev(s, f);
	return TB_OK;
}

int fabsim_replug(struct fabsim *s, int r, unsigned a)
{
	uint64_t rt;
	uint8_t f[16];
	unsigned k, set[2];
	uint32_t *v;
	unsigned speed = 8;

	if (r < 0 || r >= s->nrouters || a == 0 || a > s->r[r].max_adapter || !s->r[r].ad[a].saved_valid)
		return TB_ERR_INVAL;
	if (fabsim_route_of(s, r, &rt))
		return TB_ERR_INVAL;
	set[0] = a; set[1] = (unsigned)s->r[r].ad[a].dual;
	for (k = 0; k < 2; k++) {
		struct fabsim_adapter *ad;

		if (!set[k])
			continue;
		ad = &s->r[r].ad[set[k]];
		if (!ad->saved_valid)
			continue;
		v = lane1(s, r, set[k]);
		/* the speed the link had before is kept in the speed field (bits 19:16 are not cleared by the unplug) */
		if (v && ((*v >> 16) & 0xf)) speed = (*v >> 16) & 0xf;
		fabsim_link_lanes(s, r, set[k], ad->saved_peer_router, (unsigned)ad->saved_peer_adapter, speed);
		ad->saved_valid = 0;
	}
	wbe32(f, (uint32_t)(rt >> 32)); wbe32(f + 4, (uint32_t)rt); wbe32(f + 8, a);
	wbe32(f + 12, sim_crc(f, 12));
	queue_ev(s, f);
	return TB_OK;
}

int fabsim_pop_event(struct fabsim *s, uint8_t *buf, size_t cap, size_t *len, uint8_t *pdf)
{
	if (!s->ev_count || cap < 16)
		return TB_ERR_TIMEOUT;
	memcpy(buf, s->evq[s->ev_head], 16);
	s->ev_head = (s->ev_head + 1) % FABSIM_EVQ;
	s->ev_count--;
	*len = 16;
	*pdf = 5;
	return TB_OK;
}
