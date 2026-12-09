/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: obcm_pkt.c obcm_enum.c
// TB_TESTSRC: fabsim.c
/* test_obcm_enum: libobcm enumeration and link bring-up (obcm_enum).
 *
 * GOLDEN DATA: nothing below is produced by obcm_enum.c:
 *  - the Apple DROM vectors (adt_* / live_*) are captured bytes of the M5 with the machine-unique ID replaced by a
 *    synthetic one (drom_vectors.inc);
 *  - the write sequences in test_golden_* were derived by hand from the observed behaviour of the reference system
 *    (the derivation is in the comment above each list),
 *    starting from the initial register values that this file puts into fabsim (all of those initial values
 *    are GUESS, the register NAMES, bit positions and the ORDER are PROVEN by the observed behaviour);
 *  - the TS5 DROM bytes were computed with an independent Python CRC and pasted;
 *  - the request frames are parsed here with this file's own bit extraction (not obcm_pkt.c).
 * Topology rows for the TS5 Plus and the Studio Display XDR are GUESS until a hardware capture exists.
 * A differential run against hardware captures does not exist yet; it replaces the GUESS initial values later.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "obcm_enum.h"
#include "fabsim.h"
#include "drom_vectors.inc"

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

struct be { unsigned delays, allocs, frees, polls; };
static uint32_t b_read(void *c, uint64_t a) { (void)c; (void)a; return 0; }
static void b_write(void *c, uint64_t a, uint32_t v) { (void)c; (void)a; (void)v; }
static int b_poll(void *c, uint64_t a, uint32_t m, uint32_t w, uint32_t t) { (void)a; (void)m; (void)w; (void)t; ((struct be *)c)->polls++; return TB_ERR_TIMEOUT; }
static void b_delay(void *c, uint32_t us) { (void)us; ((struct be *)c)->delays++; }
static void *b_alloc(void *c, size_t n) { ((struct be *)c)->allocs++; return malloc(n); }
static void b_free(void *c, void *p) { ((struct be *)c)->frees++; free(p); }

/* ---- recording transport (own frame parsing) ---- */
struct op { int w; uint32_t hi, lo, space, adp, off, n; uint32_t d[17]; };
#define LOGMAX 1024
struct rec {
	struct fabsim *sim;
	struct op log[LOGMAX];
	unsigned n, writes;
	int unplug_at_write, unplug_router, unplug_adapter;   /* inject a hot unplug after the Nth write frame */
};

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static int rec_xfer(void *ctx, const uint8_t *req, size_t len, uint8_t pdf, uint8_t *resp, size_t cap,
		    size_t *rl, uint8_t *rp, uint32_t t)
{
	struct rec *r = ctx;
	int rc;

	if (r->n < LOGMAX && len >= 16) {
		struct op *o = &r->log[r->n++];
		uint32_t h = be32(req + 8), i;

		o->w = pdf == 2;
		o->hi = be32(req); o->lo = be32(req + 4);
		o->off = h & 0x1fff; o->n = (h >> 13) & 0x3f; o->adp = (h >> 19) & 0x3f; o->space = (h >> 25) & 3;
		if (pdf == 2)
			for (i = 0; i < o->n && i < 17; i++)
				o->d[i] = be32(req + 12 + 4 * i);
	}
	rc = fabsim_xfer(r->sim, req, len, pdf, resp, cap, rl, rp, t);
	if (pdf == 2) {
		r->writes++;
		if (r->unplug_at_write && r->writes == (unsigned)r->unplug_at_write)
			fabsim_unplug(r->sim, r->unplug_router, (unsigned)r->unplug_adapter);
	}
	return rc;
}

/* ---- world ---- */
struct world {
	struct be be;
	struct tb_ops ops;
	struct fabsim *sim;
	struct rec rec;
	struct obcm_xport xp;
	struct obcm_cfg cfg;
	struct obcm_enum *e;
	struct obcm_host_static hs;
	int host, ts5, xdr, xdr2;
};

/* ADT acio1 static data, PROVEN */
static const uint32_t adt_portmap[11] = { 1, 1, 0x100101, 0x200101, 0xe0101, 0xe0101, 2, 0xe0102, 0xe0101, 0xe0101, 0x210101 };
static const uint32_t adt_defaults[11] = { 0x2d00b016, 0x2d00b016, 0x2d004008, 0x2d004008, 0x2d004809, 0x2d004809,
					   0x2d00580b, 0x2d004809, 0x2d004809, 0x2d004809, 0x2d00b817 };

static void world_init(struct world *w, unsigned speed, int with_xdr)
{
	unsigned a;

	memset(w, 0, sizeof(*w));
	w->ops.ctx = &w->be;
	w->ops.read32 = b_read; w->ops.write32 = b_write; w->ops.poll32 = b_poll; w->ops.delay_us = b_delay;
	w->ops.alloc = b_alloc; w->ops.free = b_free;
	w->sim = fabsim_create(&w->ops);
	w->rec.sim = w->sim;
	w->host = fabsim_preset_host(w->sim);
	for (a = 1; a <= 2; a++) {
		fabsim_add_lane_caps(w->sim, w->host, a, 2, 0xe);
		fabsim_lock_adapter(w->sim, w->host, a);   /* GUESS: ports may still be locked after reset (ASAHI patch 10) */
	}
	fabsim_set_dual(w->sim, w->host, 1, 2);
	w->ts5 = fabsim_preset_ts5(w->sim, w->host);
	for (a = 1; a <= 4; a++)
		fabsim_add_lane_caps(w->sim, w->ts5, a, 2, 0xe);
	fabsim_set_dual(w->sim, w->ts5, 1, 2);
	fabsim_set_dual(w->sim, w->ts5, 3, 4);
	fabsim_add_router_cap(w->sim, w->ts5, 3, 0x10);   /* TMU capability, id 3 */
	fabsim_link_lanes(w->sim, w->host, 1, w->ts5, 1, speed);
	fabsim_link_lanes(w->sim, w->host, 2, w->ts5, 2, speed);
	w->xdr = -1;
	if (with_xdr) {
		w->xdr = fabsim_preset_xdr(w->sim, w->ts5, 3);
		fabsim_link_lanes(w->sim, w->ts5, 3, w->xdr, 1, speed);
	}
	w->xdr2 = -1;
	if (with_xdr >= 2) {   /* the observed chain: host -> TS5 -> XDR1 -> XDR2 */
		w->xdr2 = fabsim_preset_xdr(w->sim, w->xdr, 3);
		fabsim_link_lanes(w->sim, w->xdr, 3, w->xdr2, 1, speed);
	}
	w->xp.ctx = &w->rec;
	w->xp.xfer = rec_xfer;
	obcm_cfg_init(&w->cfg, &w->ops, &w->xp, 1000000);
	w->hs.vid = 0x05ac; w->hs.did = 0x2012; w->hs.spec_version = 0x40;
	w->hs.link_width_default = 0x00020100; w->hs.link_speed_default = 0x000e0e00;
	w->hs.nports = 11; w->hs.portmap = adt_portmap; w->hs.port_defaults = adt_defaults;
	w->hs.drom = adt_drom1; w->hs.drom_len = sizeof(adt_drom1);
}

static void world_enum(struct world *w, const struct obcm_enum_opts *o)
{
	w->e = obcm_enum_create(&w->cfg, o);
}

static void world_done(struct world *w)
{
	obcm_enum_destroy(w->e);
	fabsim_destroy(w->sim);
	CHECK(w->be.allocs == w->be.frees);
}

/* ---- golden comparison ---- */
#define A OBCM_SPACE_ADAPTER
#define R OBCM_SPACE_ROUTER
struct gw { uint32_t lo; unsigned space, adp, off, n; uint32_t d[17]; };

static unsigned collect_writes(const struct rec *r, struct op *out, unsigned max)
{
	unsigned i, k = 0;

	for (i = 0; i < r->n && k < max; i++)
		if (r->log[i].w)
			out[k++] = r->log[i];
	return k;
}

static void expect_writes(const struct rec *r, const struct gw *g, unsigned ng, int line)
{
	static struct op ws[LOGMAX];
	unsigned nw = collect_writes(r, ws, LOGMAX), i, k, bad = 0;

	if (nw != ng) {
		printf("FAIL line %d: %u writes, expected %u\n", line, nw, ng);
		for (i = 0; i < nw; i++)
			printf("  got  lo=%x sp=%u adp=%u off=0x%x n=%u d0=%08x\n", ws[i].lo, ws[i].space, ws[i].adp, ws[i].off, ws[i].n, ws[i].d[0]);
		g_fail++;
		return;
	}
	for (i = 0; i < ng; i++) {
		int ok = ws[i].hi == 0 && ws[i].lo == g[i].lo && ws[i].space == g[i].space && ws[i].adp == g[i].adp &&
			 ws[i].off == g[i].off && ws[i].n == g[i].n;

		for (k = 0; ok && k < g[i].n; k++)
			ok = ws[i].d[k] == g[i].d[k];
		if (!ok) {
			printf("FAIL line %d: write %u differs: got lo=%x sp=%u adp=%u off=0x%x n=%u d0=%08x d1=%08x, want lo=%x sp=%u adp=%u off=0x%x n=%u d0=%08x d1=%08x\n",
			       line, i, ws[i].lo, ws[i].space, ws[i].adp, ws[i].off, ws[i].n, ws[i].d[0], ws[i].d[1],
			       g[i].lo, g[i].space, g[i].adp, g[i].off, g[i].n, g[i].d[0], g[i].d[1]);
			bad++;
		}
	}
	if (bad)
		g_fail++;
}

/* ---- tests ---- */

static void test_drom(void)
{
	static uint8_t buf[108];
	const uint8_t *adt[3] = { adt_drom0, adt_drom1, adt_drom2 };
	const uint8_t *live[3] = { live_drom0, live_drom1, live_drom2 };
	uint8_t uid[8];
	int i, which;

	for (i = 0; i < 3; i++) {
		/* CRC8 and CRC32C of captured Apple DROMs: both PROVEN by the stored values, which Apple wrote */
		CHECK(obcm_drom_check(adt[i], 108, &which) == TB_OK && which == 0);
		CHECK(obcm_drom_check(live[i], 108, &which) == TB_OK);
		CHECK(obcm_drom_crc8(adt[i] + 1) == adt[i][0]);
		CHECK(obcm_drom_crc8(live[i] + 1) == live[i][0]);
	}
	CHECK(adt_drom1[9] == 0xe8 && adt_drom1[12] == 0xb3);        /* CRC32 0xb39561e8 */
	/* UID fill: the live DROM is the ADT template with the UID replaced and CRC8 recomputed; CRC32 untouched */
	for (i = 0; i < 3; i++) {
		memcpy(buf, adt[i], 108);
		CHECK(obcm_drom_set_uid(buf, 108, 0x05ac0123456789a0ull + (uint64_t)i) == TB_OK);
		CHECK(memcmp(buf, live[i], 108) == 0);
	}
	/* corruption is caught and attributed */
	memcpy(buf, adt_drom1, 108);
	buf[30] ^= 1;
	CHECK(obcm_drom_check(buf, 108, &which) == OBCM_ERR_CRC && which == 2);
	memcpy(buf, adt_drom1, 108);
	buf[3] ^= 1;
	CHECK(obcm_drom_check(buf, 108, &which) == OBCM_ERR_CRC && which == 1);
	memcpy(buf, adt_drom1, 108);
	buf[14] = 0xff; buf[15] = 0x0f;                                /* data_len 4095 does not fit */
	CHECK(obcm_drom_check(buf, 108, &which) == OBCM_ERR_LEN);
	CHECK(obcm_drom_check(buf, 10, &which) == OBCM_ERR_LEN);
	CHECK(obcm_drom_set_uid(buf, 10, 1) == OBCM_ERR_LEN);
	memset(uid, 0, 8);
	/* acio0 template has UID 0 and CRC8 0xdb */
	CHECK(obcm_drom_crc8(uid) == 0xdb);
}

/* Host from static data: adapter map, DP-OUT disabled, lane roles from the captured DROM, nothing written
 * to the router, only the unlock of host lane adapters 1 and 2 (hand-derived). */
static void test_host_static(void)
{
	struct world w;
	static const struct gw g[] = {
		/* unlock: ADP_CS_4 (adapter offset 4) bit 31 cleared on host lane adapters 1 then 2; sim has LCK only there */
		{ 0, A, 1, 4, 1, { 0 } },
		{ 0, A, 2, 4, 1, { 0 } },
	};
	struct obcm_router *h;
	unsigned i;

	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	/* detach the TS5 so that only the host exists */
	fabsim_unplug(w.sim, w.host, 1);
	w.rec.n = 0; w.rec.writes = 0;
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	h = &w.e->rt[0];
	CHECK(w.e->nrt == 1 && h->used && h->is_host && h->vid == 0x05ac && h->did == 0x2012 && h->v2);
	CHECK(h->upstream == 7 && h->max_adapter == 11);
	CHECK(h->ad[8].disabled && h->ad[8].type == 0xe0102);
	for (i = 1; i <= 11; i++)
		if (i != 8)
			CHECK(!h->ad[i].disabled);
	CHECK(h->ad[1].lane == 1 && h->ad[1].dual == 2 && h->ad[2].lane == 2 && h->ad[2].dual == 1);
	CHECK(h->drom_ok && h->drom_len == 108 && h->uid == 1);
	CHECK(h->ad[3].hop_defaults == 0x2d004008 && h->link_width_default == 0x00020100 && h->link_speed_default == 0x000e0e00);
	CHECK(h->ad[1].cap_lane == 8 && h->ad[1].cap_usb4 == 0x10);
	expect_writes(&w.rec, g, 2, __LINE__);
	/* the DP-OUT adapter 8 is never touched, not even read */
	for (i = 0; i < w.rec.n; i++)
		CHECK(!(w.rec.log[i].space == A && w.rec.log[i].adp == 8));
	/* with the UID fill option the CM-side DROM is the live one */
	w.hs.have_uid = 1; w.hs.uid = 0x05ac0123456789a1ull;
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK && w.e->rt[0].uid == 0x05ac0123456789a1ull);
	CHECK(memcmp(w.e->rt[0].drom, live_drom1, 108) == 0);
	w.hs.nports = 0;
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_ERR_INVAL);
	world_done(&w);
}

/* Golden A: M5 -> TS5 over a bondable Gen3 link, default options.
 *
 * Initial sim values (GUESS, placed in fabsim): host adapters 1 / 2 ADP_CS_4 = 0x80000000 (locked); lane cap at adapter
 * dword 8, USB4 port cap at 0x10 (so LANE_ADP_CS_1 = dword 9, PORT_CS_19 = dword 0x23); LANE_ADP_CS_1 of all linked lanes =
 * state 2 << 26 | Gen3 (4) << 16 | width 1 << 20 | target 0x10 = 0x08140010; TS5 ROUTER_CS_0 = 0x57860000,
 * ROUTER_CS_1 = upstream 1 << 8 | max adapter 11 << 14 | depth 1 << 20 | cap pointer 0x10 = 0x0012c110,
 * ROUTER_CS_4 = 0x40000000, ROUTER_CS_5 = 0.
 *
 * Derivation (order from A..D):
 *  1,2  unlock host adapters 1, 2: ADP_CS_4 0x80000000 -> 0.
 *  3    B2 ROUTER_CS_1..4 of route 0x1 in one 4-dword write: CS_1 = (0x0012c110 & 0xff8fc0ff) | 1 << 20 | 1 << 8 =
 *       0x0012c110; CS_2 = route low = 1; CS_3 = route high 0 | V = 0x80000000; CS_4 = (0x40000000 & ~0xff00) | 0x20 << 8 =
 *       0x40002000 (USB4 v2: CMUV = 0x20).
 *  4..7 B7 DROM, router op 0x24: write CS_9..25 (16 zero data dwords + metadata), then CS_26 = 0x80000000 | 0x24. The first
 *       read is 4 dwords from 0 (metadata 4 << 15 = 0x20000); data_len = 31 gives 13 + 31 = 44 bytes, so the second read is
 *       (44 - 16) / 4 = 7 dwords from byte 16 (metadata 16 | 7 << 15 = 0x38010).
 *  8    C4 on the host router: PORT_CS_19 (dword 0x23) bits 4:3 -> PC (0x8) on host adapter 1 (the only one with a child).
 *  9..12 C1 should_bond holds (last 0, widths 2 / 2, both child lanes CL0, speed Gen3, width 1): setTargetLinkWidthToMax on
 *       parent1 = host a1, parent2 = host a2, child1 = TS5 a1, child2 = TS5 a2: old & 0xfffffc0f | 0x30
 *       = 0x08140030 each, to LANE_ADP_CS_1.
 *  13   LB on the entry port = parent2 = host adapter 2: 0x08140030 | 0x8000 = 0x08148030.
 *  14..16 C4 PC on the TS5 lane adapters 1, 2 (0x8 each); the parent's adapter 1 already has it, adapter 2 gets it.
 *  17,18 D finishConfigureRouter: PCIe-down adapters 6, 7 present -> 0x05000000, USB3-down adapter 9 present -> | 0x06000000,
 *       no Gen-T adapter -> 0x07000000; then | CV = 0x87000000 (CS_5).
 */
static const struct gw golden_head[] = {
	{ 0, A, 1, 4, 1, { 0 } },
	{ 0, A, 2, 4, 1, { 0 } },
	{ 1, R, 0, 1, 4, { 0x0015c110, 0x00000001, 0x80000000, 0x40002000 } },
	/* the observed 190-byte DROM: head (4 dwords) then 16 + 16 + 12 dwords; meta = offset | dwords << 15 */
	{ 1, R, 0, 9, 17, { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x00020000 } },
	{ 1, R, 0, 26, 1, { 0x80000024 } },
	{ 1, R, 0, 9, 17, { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x00080010 } },
	{ 1, R, 0, 26, 1, { 0x80000024 } },
	{ 1, R, 0, 9, 17, { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x00080050 } },
	{ 1, R, 0, 26, 1, { 0x80000024 } },
	{ 1, R, 0, 9, 17, { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x00060090 } },
	{ 1, R, 0, 26, 1, { 0x80000024 } },
	{ 0, A, 1, 0x23, 1, { 0x8 } },
};

static void test_golden_bond(void)
{
	static const struct gw tail[] = {
		{ 0, A, 1, 9, 1, { 0x08140030 } },
		{ 0, A, 2, 9, 1, { 0x08140030 } },
		{ 1, A, 1, 9, 1, { 0x08140030 } },
		{ 1, A, 2, 9, 1, { 0x08140030 } },
		{ 0, A, 2, 9, 1, { 0x08148030 } },
		{ 1, A, 1, 0x23, 1, { 0x8 } },
		{ 1, A, 2, 0x23, 1, { 0x8 } },
		{ 0, A, 2, 0x23, 1, { 0x8 } },
		{ 1, R, 0, 5, 1, { 0x07000000 } },
		{ 1, R, 0, 5, 1, { 0x87000000 } },
	};
	struct gw g[40];
	struct world w;
	struct obcm_router *t;
	unsigned nh = sizeof(golden_head) / sizeof(golden_head[0]), nt = sizeof(tail) / sizeof(tail[0]), i;

	memcpy(g, golden_head, sizeof(golden_head));
	memcpy(g + nh, tail, sizeof(tail));
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	expect_writes(&w.rec, g, nh + nt, __LINE__);
	t = obcm_enum_find(w.e, 1);
	CHECK(t && t->depth == 1 && t->upstream == 1 && t->max_adapter == 23 && t->did == 0x5786 && t->jhl9580 && t->v2);
	CHECK(t && t->tmu_cap == 0x10 && t->drom_ok && t->drom_crc8_ok && t->configured && !t->restored && !t->tcm);
	CHECK(t && t->ad[1].lane == 1 && t->ad[1].dual == 2 && t->ad[2].lane == 2 && t->ad[3].dual == 4);
	CHECK(t && t->ad[1].last_width == 2 && t->ad[2].last_width == 2 && w.e->rt[0].ad[1].last_width == 2);
	CHECK(w.e->bonded == 1 && w.e->lost == 0 && !t->ad[2].unused);
	/* the sim agrees that the link is bonded (independent view of the end state) */
	CHECK(((w.sim->r[w.ts5].ad[1].cs[9] >> 20) & 0x3f) == 2 && ((w.sim->r[w.host].ad[2].cs[9] >> 20) & 0x3f) == 2);
	CHECK(w.sim->r[w.ts5].cs[5] == 0x87000000u && w.sim->r[w.ts5].cs[3] == 0x80000000u && (w.sim->r[w.ts5].cs[4] >> 8 & 0xff) == 0x20);
	/* VSE+0x15 and the host router space are never written: no write to route 0 router space at all */
	for (i = 0; i < w.rec.n; i++)
		CHECK(!(w.rec.log[i].w && w.rec.log[i].lo == 0 && w.rec.log[i].space == R));
	/* ordering of reads against writes: the RR poll (read of CS_6) comes after the CS_1..4 write and before the DROM op */
	{
		int iw = -1, ir = -1, id = -1, ic = -1, ir5 = -1;

		for (i = 0; i < w.rec.n; i++) {
			const struct op *o = &w.rec.log[i];

			if (o->lo != 1 || o->space != R)
				continue;
			if (o->w && o->off == 1 && o->n == 4 && iw < 0) iw = (int)i;
			if (!o->w && o->off == 6 && ir < 0) ir = (int)i;
			if (o->w && o->off == 26 && id < 0) id = (int)i;
			if (o->w && o->off == 5 && ir5 < 0) ir5 = (int)i;
			if (!o->w && o->off == 6) ic = (int)i;       /* last CS_6 read = CR poll */
		}
		CHECK(iw >= 0 && ir > iw && id > ir && ir5 > id && ic > ir5);
	}
	/* the module never uses the MMIO poll op: every wait is a bounded config-read loop with ops->delay_us */
	CHECK(w.be.polls == 0);
	world_done(&w);
}

/* Golden B: same topology at Gen4 (speed code 2): should_bond is false (Gen4 never bonds), no LANE_ADP_CS_1 write at all;
 * Gen4 Link Recovery sets PORT_CS_19 bit 31 on the parent port first (host a1, which holds PC 0x8 from), then on the
 * TS5 upstream adapter. Then C4: TS5 a1 0x80000000 -> 0x80000008, TS5 a2 0x8, parent a1 already has PC, parent a2 0x8. */
static void test_golden_gen4(void)
{
	static const struct gw tail[] = {
		{ 0, A, 1, 0x23, 1, { 0x80000008 } },
		{ 1, A, 1, 0x23, 1, { 0x80000000 } },
		{ 1, A, 1, 0x23, 1, { 0x80000008 } },
		{ 1, A, 2, 0x23, 1, { 0x8 } },
		{ 0, A, 2, 0x23, 1, { 0x8 } },
		{ 1, R, 0, 5, 1, { 0x07000000 } },
		{ 1, R, 0, 5, 1, { 0x87000000 } },
	};
	struct gw g[40];
	struct world w;
	unsigned nh = sizeof(golden_head) / sizeof(golden_head[0]), nt = sizeof(tail) / sizeof(tail[0]), i;
	struct obcm_enum_opts o;

	memcpy(g, golden_head, sizeof(golden_head));
	memcpy(g + nh, tail, sizeof(tail));
	world_init(&w, OBCM_LANE_SPEED_GEN4, 0);
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	expect_writes(&w.rec, g, nh + nt, __LINE__);
	CHECK(w.e->bonded == 0 && obcm_enum_find(w.e, 1)->ad[1].last_width == 1);
	CHECK((w.sim->r[w.ts5].ad[1].cs[0x23] & 0x80000000u) && (w.sim->r[w.host].ad[1].cs[0x23] & 0x80000000u));
	CHECK(!(w.sim->r[w.ts5].ad[2].cs[0x23] & 0x80000000u));
	world_done(&w);
	/* option: Gen4 recovery off -> the two bit-31 writes disappear */
	world_init(&w, OBCM_LANE_SPEED_GEN4, 0);
	memset(&o, 0, sizeof(o)); o.no_gen4_recovery = 1;
	world_enum(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	for (i = 0; i < w.rec.n; i++)
		CHECK(!(w.rec.log[i].w && w.rec.log[i].off == 0x23 && (w.rec.log[i].d[0] & 0x80000000u)));
	world_done(&w);
}

static void test_bond_variants(void)
{
	struct world w;
	struct obcm_enum_opts o;
	unsigned i, lb_adp = 0, lb_n = 0;

	/* Linux entry-port variant: LB on the parent's lane-1 adapter (flag) */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	memset(&o, 0, sizeof(o)); o.bond_entry_lane0 = 1;
	world_enum(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK && w.e->bonded == 1);
	for (i = 0; i < w.rec.n; i++)
		if (w.rec.log[i].w && w.rec.log[i].space == A && w.rec.log[i].off == 9 && (w.rec.log[i].d[0] & 0x8000u)) {
			lb_adp = w.rec.log[i].adp; lb_n++;
		}
	CHECK(lb_n == 1 && lb_adp == 1 && w.rec.log[0].lo == 0);
	world_done(&w);

	/* slow bonding: the router needs 3 reads; two delays go through ops, the wait is bounded and event-free after */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	w.sim->bond_delay_reads = 3;
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK && w.e->bonded == 1 && w.be.delays == 2);
	world_done(&w);

	/* bonding never completes: poll bounded at 500 tries (499 delays), the CM carries on single lane, secondary marked unused,
	 * no register write for the marking */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	w.sim->bond_never = 1;
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK && w.e->bonded == 0 && w.e->lost == 0 && w.be.delays == 499);
	{
		struct obcm_router *t = obcm_enum_find(w.e, 1);

		CHECK(t && t->configured && t->ad[2].unused && w.e->rt[0].ad[2].unused && t->ad[1].last_width == 1);
	}
	world_done(&w);

	/* single-lane controller maximum: max_link_width 1 -> maxP & 2 is false, no bonding, no LB */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	memset(&o, 0, sizeof(o)); o.max_link_width = 1;
	world_enum(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK && w.e->bonded == 0);
	for (i = 0; i < w.rec.n; i++)
		CHECK(!(w.rec.log[i].w && w.rec.log[i].space == A && w.rec.log[i].off == 9));
	world_done(&w);

	/* already bonded link (width 2 at the start): should_bond false, no width writes */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	for (i = 1; i <= 2; i++) {
		w.sim->r[w.host].ad[i].cs[9] = (w.sim->r[w.host].ad[i].cs[9] & ~(0x3fu << 20)) | 2u << 20;
		w.sim->r[w.ts5].ad[i].cs[9] = (w.sim->r[w.ts5].ad[i].cs[9] & ~(0x3fu << 20)) | 2u << 20;
	}
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK && w.e->bonded == 0 && obcm_enum_find(w.e, 1)->ad[1].last_width == 2);
	for (i = 0; i < w.rec.n; i++)
		CHECK(!(w.rec.log[i].w && w.rec.log[i].space == A && w.rec.log[i].off == 9));
	world_done(&w);
}

static void test_restored_and_vse(void)
{
	struct world w;
	struct obcm_enum_opts o;
	unsigned i, vse_writes = 0, vse15 = 0;

	/* router already configured by a previous CM (V set, values equal, CV set): no CS_1..4 write, no CS_5 write */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	w.sim->r[w.ts5].cs[2] = 1; w.sim->r[w.ts5].cs[3] = 0x80000000u; w.sim->r[w.ts5].cs[4] = 0x40002000u;
	w.sim->r[w.ts5].cs[5] = 0x87000000u;
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	{
		struct obcm_router *t = obcm_enum_find(w.e, 1);

		CHECK(t && t->restored && t->configured);
	}
	for (i = 0; i < w.rec.n; i++) {
		const struct op *x = &w.rec.log[i];

		CHECK(!(x->w && x->lo == 1 && x->space == R && x->off == 1));
		CHECK(!(x->w && x->lo == 1 && x->space == R && x->off == 5));
	}
	world_done(&w);

	/* cable word is a branch (default off). Enabled: written to VSE+1 only when it differs; VSE+0x15 never */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	fabsim_add_router_cap(w.sim, w.host, 5, 0x20);   /* Apple VSE: id 5, vsec 0 -> header 0x500 */
	memset(&o, 0, sizeof(o)); o.cable_word_enable = 1; o.cable_word = 0x11;
	world_enum(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK && w.e->rt[0].vse_cap == 0x20);
	for (i = 0; i < w.rec.n; i++) {
		const struct op *x = &w.rec.log[i];

		if (x->w && x->lo == 0 && x->space == R) {
			vse_writes++;
			if (x->off <= 0x20 + 0x15 && x->off + x->n > 0x20 + 0x15)
				vse15++;
			CHECK(x->off == 0x21 && x->n == 1 && x->d[0] == 0x11);
		}
	}
	CHECK(vse_writes == 1 && vse15 == 0 && w.sim->r[w.host].cs[0x21] == 0x11);
	/* second run: value equal, no write */
	w.rec.n = 0;
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	for (i = 0; i < w.rec.n; i++)
		CHECK(!(w.rec.log[i].w && w.rec.log[i].lo == 0 && w.rec.log[i].space == R));
	world_done(&w);
}

static void test_waits_and_faults(void)
{
	struct world w;
	struct obcm_enum_opts o;

	/* training takes 5 reads: five 1 ms waits through ops, then the child appears */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	w.sim->r[w.host].ad[1].train_reads = 5;
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK && obcm_enum_find(w.e, 1) != NULL && w.be.delays == 5);
	world_done(&w);

	/* training never ends: bounded by link_train_ms, no child, no loss */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	w.sim->r[w.host].ad[1].train_reads = 0xffffffffu;
	memset(&o, 0, sizeof(o)); o.link_train_ms = 4;
	world_enum(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK && obcm_enum_find(w.e, 1) == NULL && w.be.delays == 3 && w.e->lost == 0);
	world_done(&w);

	/* RouterReady late: 3 reads without RR = 3 delays, then fine */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	w.sim->r[w.ts5].rr_delay_reads = 3;
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK && obcm_enum_find(w.e, 1) && w.be.delays == 3);
	world_done(&w);

	/* RouterReady never: 1000 tries = 999 delays, router dropped, host intact, enumeration still OK */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	w.sim->r[w.ts5].rr_hang = 1;
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK && obcm_enum_find(w.e, 1) == NULL && w.e->lost == 1 && w.be.delays == 999);
	CHECK(w.e->rt[0].used && w.e->rt[0].ad[1].child == 0 && w.e->last_error == TB_ERR_TIMEOUT);
	world_done(&w);

	/* ConfigReady never after CV: router dropped at the end of bring-up */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	w.sim->r[w.ts5].cr_hang = 1;
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK && obcm_enum_find(w.e, 1) == NULL && w.e->lost == 1 && w.be.delays == 999);
	world_done(&w);

	/* a router that is not USB4 (bits 31:29 of CS_4 zero) is skipped with opt.no_legacy, not an error */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	w.sim->r[w.ts5].cs[4] = 0;
	{
		struct obcm_enum_opts o;

		memset(&o, 0, sizeof o);
		o.no_legacy = 1;
		world_enum(&w, &o);
	}
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK && obcm_enum_find(w.e, 1) == NULL && w.e->unsupported == 1 && w.e->lost == 0);
	world_done(&w);

	/* by default it enters the model as a legacy router: CS_4 written back unchanged, no CV (CS_5), no router TMU lookup, usable */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	w.sim->r[w.ts5].cs[4] = 0;
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK && obcm_enum_find(w.e, 1) != NULL && w.e->unsupported == 0 && w.e->lost == 0 && w.e->legacy_routers == 1);
	CHECK(w.e->rt[1].legacy && w.e->rt[1].configured && !w.e->rt[1].drom_ok && w.e->rt[1].tmu_cap == 0);
	CHECK(w.sim->r[w.ts5].cs[4] == 0 && !(w.sim->r[w.ts5].cs[5] & 0x80000000u) && w.sim->r[w.ts5].cs[3] == 0x80000000u);
	world_done(&w);

	/* a transport failure on the host itself (first frame lost) is returned, not swallowed */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	world_enum(&w, NULL);
	w.sim->drop_next = 1;
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_ERR_TIMEOUT);
	world_done(&w);
}

static void test_xdr_depth2(void)
{
	struct world w;
	struct obcm_router *x;

	/* observed topology: TS5 adapter 3 (lane 1 of pair 3/4) leads to the XDR router, which has its own DROM */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 1);
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	x = obcm_enum_find(w.e, 0x0301);
	CHECK(x && x->depth == 2 && x->parent_adapter == 3 && x->upstream == 1 && x->drom_ok && x->configured);
	CHECK(w.e->nrt == 3 && w.e->lost == 0);
	CHECK(w.sim->r[w.xdr].cs[3] == 0x80000000u && w.sim->r[w.xdr].cs[2] == 0x0301u);
	CHECK(((w.sim->r[w.xdr].cs[1] >> 20) & 7) == 2);
	world_done(&w);
}

/* The chain observed on the reference system (macOS, 2026-12): host -> TS5 Plus (route 0x1) -> XDR1 (0x301) -> XDR2 (0x30301),
 * JHL9580-class routers with 23 adapters each, Gen4 links (two asymmetric, one symmetric dual). */
static void test_h0_chain(void)
{
	struct world w;
	struct obcm_router *t, *x1, *x2;
	static const uint32_t ty[24] = { 0, 1, 1, 1, 1, 1, 1, 1, 1, 0x100102, 0x100101, 0xe0102, 0xe0102, 0, 0, 0, 0,
					 0x100101, 0x100101, 0xe0102, 0x200102, 0x200101, 0x200101, 0x200101 };
	unsigned a, k;

	world_init(&w, OBCM_LANE_SPEED_GEN4, 2);
	CHECK(fabsim_link_h0_chain(w.sim, w.host, w.ts5, w.xdr, w.xdr2) == TB_OK);
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	t = obcm_enum_find(w.e, 0x1); x1 = obcm_enum_find(w.e, 0x301); x2 = obcm_enum_find(w.e, 0x30301);
	CHECK(t && x1 && x2 && w.e->nrt == 4 && w.e->lost == 0);
	CHECK(t && t->depth == 1 && t->parent_adapter == 1 && x1 && x1->depth == 2 && x1->parent_adapter == 3 &&
	      x2 && x2->depth == 3 && x2->parent_adapter == 3);
	for (k = 0; k < 3; k++) {
		struct obcm_router *r = k == 0 ? t : k == 1 ? x1 : x2;

		CHECK(r && r->vid == 0x8087 && r->did == 0x5786 && r->jhl9580 && r->v2 && r->upstream == 1 && r->max_adapter == 23);
		CHECK(r && r->configured && r->drom_ok && r->drom_crc8_ok && r->drom_len == 192);   /* 13 + data_len 177 / 178, dword rounded */
		for (a = 1; r && a <= 23; a++)
			CHECK(r->ad[a].present == (ty[a] != 0) && r->ad[a].type == ty[a]);
		for (a = 1; r && a <= 8; a++)   /* DROM lane entries: pairs 1-2, 3-4, 5-6, 7-8 */
			CHECK(r->ad[a].lane == ((a & 1) ? 1 : 2) && r->ad[a].dual == ((a & 1) ? a + 1 : a - 1));
	}
	/* product DROMs: dock header vendor 0x003d model 0x0029; display header 0x0001 / 0x8024; synthetic distinct UIDs */
	CHECK(t && t->vendor_id == 0x003d && t->model_id == 0x0029 && t->uid == 0x808700000000A001ull);
	CHECK(x1 && x1->vendor_id == 0x0001 && x1->model_id == 0x8024 && x1->uid != 0 && x2 && x2->uid != x1->uid);
	CHECK(x1 && x2 && memcmp(x1->drom + 9, x2->drom + 9, 4) == 0);   /* the data CRC does not cover the UID */
	/* product blob (generic entry idx 9, 15 bytes at 158 in the 190-byte dock DROM, at 159 in the 191-byte display DROM):
	 * [len 0x0f][idx 9][20 04][vendor LE][model LE][fw][4 zero][rev] */
	CHECK(t && t->drom[158] == 0x0f && t->drom[159] == 9 && t->drom[162] == 0x88 && t->drom[163] == 0x21 && t->drom[164] == 0x29 &&
	      t->drom[165] == 0 && t->drom[172] == 2);                                         /* 2188:0029 rev 2 */
	CHECK(x1 && x1->drom[159] == 0x0f && x1->drom[160] == 9 && x1->drom[163] == 0xac && x1->drom[164] == 0x05 &&
	      x1->drom[165] == 0x01 && x1->drom[166] == 0x79 && x1->drom[173] == 3);           /* 05ac:7901 rev 3 */
	/* Gen4 never bonds in the CM: it records the width the child side reports (observed: 8 on the asymmetric links, 2 on the symmetric dual) */
	CHECK(w.e->bonded == 0 && w.e->rt[0].ad[1].last_width == 8 && t->ad[1].last_width == 8 &&
	      t->ad[3].last_width == 8 && x1->ad[1].last_width == 8 && x1->ad[3].last_width == 2 && x2->ad[1].last_width == 2);
	world_done(&w);
}

/* HW tb5-w6a-7: the TS5 answers a read of its adapter 15 (not implemented) with notification ERR_ADDR (event 2); the port scan
 * must skip that adapter, not drop the router */
static void test_adapter_not_implemented(void)
{
	struct world w;
	struct obcm_router *t;

	world_init(&w, OBCM_LANE_SPEED_GEN4, 2);
	CHECK(fabsim_link_h0_chain(w.sim, w.host, w.ts5, w.xdr, w.xdr2) == TB_OK);
	w.sim->r[w.ts5].ad[15].not_impl = 1;
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	t = obcm_enum_find(w.e, 0x1);
	CHECK(t && w.e->lost == 0 && w.e->nrt == 4 && !t->ad[15].present && t->ad[16].present == 0 && t->ad[17].present);
	CHECK(obcm_enum_find(w.e, 0x301) && obcm_enum_find(w.e, 0x30301));
	world_done(&w);
}

/* hot unplug in the middle of the TS5 bring-up (after the CS_1..4 write), then the plug events drive the CM */
static void test_unplug_replug(void)
{
	struct world w;
	uint8_t ev[16];
	size_t el;
	uint8_t pdf;
	struct obcm_plug p;
	struct obcm_router *t;

	world_init(&w, OBCM_LANE_SPEED_GEN3, 1);
	w.rec.unplug_at_write = 3;      /* write 3 = the CS_1..4 write of route 0x1 (golden A) */
	w.rec.unplug_router = w.host; w.rec.unplug_adapter = 1;
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(obcm_enum_find(w.e, 1) == NULL && obcm_enum_find(w.e, 0x0301) == NULL && w.e->lost == 1 && w.e->rt[0].used);
	CHECK(w.e->nrt >= 1 && w.e->rt[0].ad[1].child == 0 && !w.e->rt[0].ad[1].link_up);
	CHECK(fabsim_pop_event(w.sim, ev, sizeof(ev), &el, &pdf) == TB_OK && pdf == OBCM_PDF_PLUG_EVENT);
	CHECK(obcm_decode_plug(ev, el, &p) == TB_OK && p.route == 0 && p.adapter == 1 && p.unplug == 1);
	CHECK(obcm_enum_plug(w.e, p.route, p.adapter, p.unplug) == TB_OK);
	/* re-plug: the event drives a fresh discovery and a complete bring-up of the TS5 and the XDR behind it */
	w.rec.unplug_at_write = 0;
	CHECK(fabsim_replug(w.sim, w.host, 1) == TB_OK);
	CHECK(fabsim_pop_event(w.sim, ev, sizeof(ev), &el, &pdf) == TB_OK);
	CHECK(obcm_decode_plug(ev, el, &p) == TB_OK && p.route == 0 && p.adapter == 1 && p.unplug == 0);
	CHECK(obcm_enum_plug(w.e, p.route, p.adapter, p.unplug) == TB_OK);
	t = obcm_enum_find(w.e, 1);
	CHECK(t && t->configured && t->ad[1].last_width == 2 && obcm_enum_find(w.e, 0x0301) != NULL);
	CHECK(w.e->bonded == 1);
	/* an unplug event drops the subtree (TS5 and XDR) in the CM state */
	fabsim_unplug(w.sim, w.host, 1);
	CHECK(fabsim_pop_event(w.sim, ev, sizeof(ev), &el, &pdf) == TB_OK && obcm_decode_plug(ev, el, &p) == TB_OK);
	CHECK(obcm_enum_plug(w.e, p.route, p.adapter, p.unplug) == TB_OK);
	CHECK(obcm_enum_find(w.e, 1) == NULL && obcm_enum_find(w.e, 0x0301) == NULL);
	/* bad events */
	CHECK(obcm_enum_plug(w.e, 0x55, 1, 0) == TB_ERR_INVAL);
	CHECK(obcm_enum_plug(w.e, 0, 3, 0) == TB_ERR_INVAL);      /* adapter 3 is not a lane adapter */
	CHECK(obcm_enum_plug(NULL, 0, 1, 0) == TB_ERR_INVAL);
	world_done(&w);
}

static void test_misc(void)
{
	struct world w;
	struct obcm_cfg bad;

	world_init(&w, OBCM_LANE_SPEED_GEN3, 0);
	memset(&bad, 0, sizeof(bad));
	CHECK(obcm_enum_create(&bad, NULL) == NULL);
	CHECK(obcm_enum_create(NULL, NULL) == NULL);
	obcm_enum_destroy(NULL);
	CHECK(obcm_enum_run(NULL, &w.hs) == TB_ERR_INVAL);
	world_enum(&w, NULL);
	CHECK(obcm_enum_run(w.e, NULL) == TB_ERR_INVAL);
	/* the model object is the only allocation: one alloc for the context, balanced at the end */
	CHECK(w.be.allocs >= 1);
	world_done(&w);
}

int main(void)
{
	test_drom();
	test_host_static();
	test_golden_bond();
	test_golden_gen4();
	test_bond_variants();
	test_restored_and_vse();
	test_waits_and_faults();
	test_xdr_depth2();
	test_h0_chain();
	test_adapter_not_implemented();
	test_unplug_replug();
	test_misc();
	if (g_fail) {
		printf("test_obcm_enum: %d failure(s)\n", g_fail);
		return 1;
	}
	printf("test_obcm_enum ok\n");
	return 0;
}
