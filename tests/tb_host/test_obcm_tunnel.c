/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: obcm_pkt.c obcm_enum.c obcm_tunnel.c
// TB_TESTSRC: fabsim.c
/* test_obcm_tunnel: libobcm tunnel path programming (obcm_tunnel).
 *
 * GOLDEN DATA: nothing below is produced by obcm_tunnel.c:
 *  - the hop table words, the credits, the flag bits and the write ORDER were derived from the observed behaviour of
 *    the reference system (macOS: the hop table field layout, the activation write, the NFC / counter clear / hop
 *    activation write order, the path ranges, credits and flags, the PCIe / USB3 / DP createPath arguments) with a
 *    stand-alone Python script (own bit arithmetic, no C code) and pasted below as literals;
 *  - the request frames are parsed here with this file's own bit extraction (not obcm_pkt.c) and the fabric is
 *    fabsim, which has its own CRC and parser.
 * The creation ORDER (PCIe, USB3, DP1, DP2; within a tunnel Tx then Rx, DP video / AUX Tx / AUX Rx) decides the
 * lane HopIDs and counters; it is INFERRED (the real macOS order for a TS5 attach is
 * UNKNOWN). The link HopID model (separate in / out sets per adapter, one value per link) is INFERRED as well.
 * Topology rows for the TS5 Plus and the Studio Display XDR are GUESS until a hardware capture exists.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "obcm_tunnel.h"
#include "fabsim.h"
#include "drom_vectors.inc"

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

struct be { unsigned delays, allocs, frees, polls; uint64_t delay_us; };
static uint32_t b_read(void *c, uint64_t a) { (void)c; (void)a; return 0; }
static void b_write(void *c, uint64_t a, uint32_t v) { (void)c; (void)a; (void)v; }
static int b_poll(void *c, uint64_t a, uint32_t m, uint32_t w, uint32_t t) { (void)a; (void)m; (void)w; (void)t; ((struct be *)c)->polls++; return TB_ERR_TIMEOUT; }
static void b_delay(void *c, uint32_t us) { ((struct be *)c)->delays++; ((struct be *)c)->delay_us += us; }
static void *b_alloc(void *c, size_t n) { ((struct be *)c)->allocs++; return malloc(n); }
static void b_free(void *c, void *p) { ((struct be *)c)->frees++; free(p); }

/* ---- recording transport (own frame parsing) ---- */
struct op { int w; uint32_t hi, lo, space, adp, off, n; uint32_t d[17]; };
#define LOGMAX 2048
struct rec {
	struct fabsim *sim;
	struct op log[LOGMAX];
	unsigned n, wseen;
	unsigned fail_at;      /* 1-based index (counted from the last rec_reset) of the write frame that is lost (timeout), 0 = none */
};

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static int rec_xfer(void *ctx, const uint8_t *req, size_t len, uint8_t pdf, uint8_t *resp, size_t cap,
		    size_t *rl, uint8_t *rp, uint32_t t)
{
	struct rec *r = ctx;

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
	if (pdf == 2) {
		r->wseen++;
		if (r->fail_at && r->wseen == r->fail_at)
			return TB_ERR_TIMEOUT;
	}
	return fabsim_xfer(r->sim, req, len, pdf, resp, cap, rl, rp, t);
}

static void rec_reset(struct rec *r) { r->n = 0; r->wseen = 0; r->fail_at = 0; }

/* ---- world ---- */
struct world {
	struct be be;
	struct tb_ops ops;
	struct fabsim *sim;
	struct rec rec;
	struct obcm_xport xp;
	struct obcm_cfg cfg;
	struct obcm_enum *e;
	struct obcm_tun *t;
	struct obcm_host_static hs;
	int host, ts5, xdr;
};

/* ADT acio1 static data, PROVEN */
static const uint32_t adt_portmap[11] = { 1, 1, 0x100101, 0x200101, 0xe0101, 0xe0101, 2, 0xe0102, 0xe0101, 0xe0101, 0x210101 };
static const uint32_t adt_defaults[11] = { 0x2d00b016, 0x2d00b016, 0x2d004008, 0x2d004008, 0x2d004809, 0x2d004809,
					   0x2d00580b, 0x2d004809, 0x2d004809, 0x2d004809, 0x2d00b817 };

/* Build the fabric, run the enumeration (host + TS5 [+ XDR]) and create the tunnel context. `speed` is the lane
 * speed code the sim links train at (8 Gen2, 4 Gen3, 2 Gen4): it decides the bonding and the far-end credit. */
static void world_init(struct world *w, unsigned speed, int with_xdr, const struct obcm_tun_opts *to)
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
		fabsim_lock_adapter(w->sim, w->host, a);
	}
	fabsim_set_dual(w->sim, w->host, 1, 2);
	w->ts5 = fabsim_preset_ts5(w->sim, w->host);
	/* the goldens below are the op 0x33 not-answered path (credits from the defaults); tests of the answered path call fabsim_set_bar */
	w->sim->r[w->ts5].bar_valid = 0;
	for (a = 1; a <= 4; a++)
		fabsim_add_lane_caps(w->sim, w->ts5, a, 2, 0xe);
	fabsim_set_dual(w->sim, w->ts5, 1, 2);
	fabsim_set_dual(w->sim, w->ts5, 3, 4);
	fabsim_add_router_cap(w->sim, w->ts5, 3, 0x10);
	fabsim_link_lanes(w->sim, w->host, 1, w->ts5, 1, speed);
	fabsim_link_lanes(w->sim, w->host, 2, w->ts5, 2, speed);
	w->xdr = -1;
	if (with_xdr) {
		w->xdr = fabsim_preset_xdr(w->sim, w->ts5, 3);
		w->sim->r[w->xdr].bar_valid = 0;
		fabsim_add_lane_caps(w->sim, w->xdr, 1, 2, 0xe);
		fabsim_add_lane_caps(w->sim, w->xdr, 2, 2, 0xe);
		fabsim_link_lanes(w->sim, w->ts5, 3, w->xdr, 1, speed);
	}
	w->xp.ctx = &w->rec;
	w->xp.xfer = rec_xfer;
	obcm_cfg_init(&w->cfg, &w->ops, &w->xp, 1000000);
	w->hs.vid = 0x05ac; w->hs.did = 0x2012; w->hs.spec_version = 0x40;
	w->hs.link_width_default = 0x00020100; w->hs.link_speed_default = 0x000e0e00;
	w->hs.nports = 11; w->hs.portmap = adt_portmap; w->hs.port_defaults = adt_defaults;
	w->hs.drom = adt_drom1; w->hs.drom_len = sizeof(adt_drom1);
	w->e = obcm_enum_create(&w->cfg, NULL);
	CHECK(w->e && obcm_enum_run(w->e, &w->hs) == TB_OK);
	w->t = obcm_tun_create(w->e, to);
	CHECK(w->t != NULL);
	rec_reset(&w->rec);
	w->be.delays = 0; w->be.delay_us = 0;
}

static void world_done(struct world *w)
{
	obcm_tun_destroy(w->t);
	obcm_enum_destroy(w->e);
	fabsim_destroy(w->sim);
	CHECK(w->be.allocs == w->be.frees);
}

/* ---- golden comparison ---- */
struct gw { uint32_t lo; unsigned space, adp, off, n; uint32_t d[17]; };

static unsigned collect_writes(const struct rec *r, struct op *out, unsigned max)
{
	unsigned i, k = 0;

	for (i = 0; i < r->n && k < max; i++)
		if (r->log[i].w)
			out[k++] = r->log[i];
	return k;
}

#define NG(a) ((unsigned)(sizeof(a) / sizeof((a)[0])))

static void expect_writes(const struct rec *r, const struct gw *g, unsigned ng, int line)
{
	static struct op ws[LOGMAX];
	unsigned nw = collect_writes(r, ws, LOGMAX), i, k, bad = 0;

	if (nw != ng) {
		printf("FAIL line %d: %u writes, expected %u\n", line, nw, ng);
		for (i = 0; i < nw; i++)
			printf("  got  lo=%x sp=%u adp=%u off=0x%x n=%u d0=%08x d1=%08x\n", ws[i].lo, ws[i].space, ws[i].adp, ws[i].off, ws[i].n, ws[i].d[0], ws[i].d[1]);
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
#define EXPECT(w, tab) expect_writes(&(w)->rec, tab, NG(tab), __LINE__)

/* first write to (route, space, adapter, offset) after the reset; NULL if none */
static const struct op *find_write(const struct rec *r, uint32_t lo, unsigned space, unsigned adp, unsigned off, unsigned nth)
{
	unsigned i;

	for (i = 0; i < r->n; i++) {
		const struct op *o = &r->log[i];

		if (o->w && o->lo == lo && o->space == space && o->adp == adp && o->off == off && nth-- == 0)
			return o;
	}
	return NULL;
}

static unsigned count_writes(const struct rec *r, int route_filter, uint32_t lo, int space)
{
	unsigned i, k = 0;

	for (i = 0; i < r->n; i++) {
		const struct op *o = &r->log[i];

		if (o->w && (!route_filter || o->lo == lo) && (space < 0 || (int)o->space == space))
			k++;
	}
	return k;
}

static unsigned use_count(const struct obcm_tun *t)
{
	unsigned i, k = 0;

	for (i = 0; i < OBCM_TUN_USE_MAX; i++)
		k += t->use[i].used;
	return k;
}

/* hop table dword in the sim: router, adapter, HopID, dword (0 / 1) */
static uint32_t sim_hop(const struct world *w, int r, unsigned a, unsigned hop, unsigned dw)
{
	const uint32_t *h = w->sim->r[r].ad[a].hop;

	return h ? h[hop * 2 + dw] : 0;
}

/* ---- golden tables (derived by gen.py, see the header) ---- */
/* Creation order PCIe, USB3, DP1 on a bonded Gen3 link. Each path: NFC first to last (only non-zero), counter clear
 * last to first (space 3, 3 zero dwords, offset counter * 3), hops last to first (space 0, 2 dwords, offset HopID << 1).
 * Columns: route, space, adapter, offset, ndw, data. Host route 0, TS5 route 1. The sim's NFC register starts at 0, so
 * the NFC write value is the credit count itself. */
static const struct gw golden_main[] = {
	/* router op 0x33 on the TS5 before the first tunnel (fabsim format: 17 data dwords at ROUTER_CS_9, then CS_26 = OV | 0x33) */
	{ 0x1, 2, 0, 0x9, 17, { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 } },
	{ 0x1, 2, 0, 0x1a, 1, { 0x80000033, 0, 0 } },
	/* PCIE */
	{ 0x1, 3, 1, 0x0, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x0, 3, 3, 0x0, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x1, 0, 1, 0x10, 2, { 0x80404808, 0x01800301, 0x00000000 } },
	{ 0x0, 0, 3, 0x10, 2, { 0x800e0808, 0x03800301, 0x00000000 } },
	/* PCIE */
	{ 0x0, 3, 1, 0x0, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x1, 3, 9, 0x0, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x0, 0, 1, 0x10, 2, { 0x80401808, 0x01800301, 0x00000000 } },
	{ 0x1, 0, 9, 0x10, 2, { 0x800e0808, 0x03800301, 0x00000000 } },
	/* USB3 */
	{ 0x1, 3, 1, 0x3, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x0, 3, 4, 0x0, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x1, 0, 1, 0x12, 2, { 0x801ca008, 0x01801303, 0x00000000 } },
	{ 0x0, 0, 4, 0x10, 2, { 0x80040809, 0x03800303, 0x00000000 } },
	/* USB3 */
	{ 0x0, 3, 1, 0x3, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x1, 3, 20, 0x0, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x0, 0, 1, 0x12, 2, { 0x801c2008, 0x01801303, 0x00000000 } },
	{ 0x1, 0, 20, 0x10, 2, { 0x80040809, 0x03800303, 0x00000000 } },
	/* VID */
	{ 0x0, 1, 5, 0x4, 1, { 0x00000005, 0x00000000, 0x00000000 } },
	{ 0x1, 1, 1, 0x4, 1, { 0x0000000e, 0x00000000, 0x00000000 } },
	{ 0x1, 3, 1, 0x6, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x0, 3, 5, 0x0, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x1, 0, 1, 0x14, 2, { 0x80005809, 0x00802101, 0x00000000 } },
	{ 0x0, 0, 5, 0x12, 2, { 0x8000080a, 0x00800101, 0x00000000 } },
	/* AUXT */
	{ 0x1, 3, 1, 0x9, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x0, 3, 5, 0x3, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x1, 0, 1, 0x16, 2, { 0x80025808, 0x03803201, 0x00000000 } },
	{ 0x0, 0, 5, 0x10, 2, { 0x8004080b, 0x03801201, 0x00000000 } },
	/* AUXR */
	{ 0x0, 3, 1, 0x6, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x1, 3, 11, 0x0, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x0, 0, 1, 0x14, 2, { 0x80022808, 0x03802201, 0x00000000 } },
	{ 0x1, 0, 11, 0x10, 2, { 0x800e080a, 0x03800201, 0x00000000 } },
};

/* DP2 after the main set: second DP-IN (6) to the second TS5 DP-OUT (11); the TS5 lane adapter 1 already carries 14 NFC
 * credits of DP1, so its NFC register goes 14 -> 28. */
static const struct gw golden_dp2[] = {
	/* VID */
	{ 0x0, 1, 6, 0x4, 1, { 0x00000005, 0x00000000, 0x00000000 } },
	{ 0x1, 1, 1, 0x4, 1, { 0x0000001c, 0x00000000, 0x00000000 } },
	{ 0x1, 3, 1, 0xc, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x0, 3, 6, 0x0, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x1, 0, 1, 0x18, 2, { 0x80006009, 0x00804101, 0x00000000 } },
	{ 0x0, 0, 6, 0x12, 2, { 0x8000080c, 0x00800101, 0x00000000 } },
	/* AUXT */
	{ 0x1, 3, 1, 0xf, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x0, 3, 6, 0x3, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x1, 0, 1, 0x1a, 2, { 0x80026008, 0x03805201, 0x00000000 } },
	{ 0x0, 0, 6, 0x10, 2, { 0x8004080d, 0x03801201, 0x00000000 } },
	/* AUXR */
	{ 0x0, 3, 1, 0x9, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x1, 3, 12, 0x0, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x0, 0, 1, 0x16, 2, { 0x80023008, 0x03803201, 0x00000000 } },
	{ 0x1, 0, 12, 0x10, 2, { 0x800e080b, 0x03800201, 0x00000000 } },
};

/* Closing PCIe: paths in reverse (Rx, Tx), hops last to first with the valid bit clear; the source hop of a PCIe path
 * also loses its next HopID / out adapter (clear ISE, PCU setter 0x1e0 = 8); no NFC credits on PCIe. */
static const struct gw golden_pcie_close[] = {
	{ 0x0, 0, 1, 0x10, 2, { 0x00401808, 0x01800301, 0 } },
	{ 0x1, 0, 9, 0x10, 2, { 0x000e0000, 0x03800301, 0 } },
	{ 0x1, 0, 1, 0x10, 2, { 0x00404808, 0x01800301, 0 } },
	{ 0x0, 0, 3, 0x10, 2, { 0x000e0000, 0x03800301, 0 } },
};

/* Closing USB3 (no clear ISE: the USB3 createPath does not set slot 0x1e0) */
static const struct gw golden_usb_close[] = {
	{ 0x0, 0, 1, 0x12, 2, { 0x001c2008, 0x01801303, 0 } },
	{ 0x1, 0, 20, 0x10, 2, { 0x00040809, 0x03800303, 0 } },
	{ 0x1, 0, 1, 0x12, 2, { 0x001ca008, 0x01801303, 0 } },
	{ 0x0, 0, 4, 0x10, 2, { 0x00040809, 0x03800303, 0 } },
};

/* Closing DP1 alone on a fresh link: AUX Rx, AUX Tx, video; then the NFC credits are given back first hop to last */
static const struct gw golden_dp_close[] = {
	/* close AUXR */
	{ 0x0, 0, 1, 0x10, 2, { 0x00022808, 0x03800201, 0x00000000 } },
	{ 0x1, 0, 11, 0x10, 2, { 0x000e0808, 0x03800201, 0x00000000 } },
	/* close AUXT */
	{ 0x1, 0, 1, 0x12, 2, { 0x00025808, 0x03801201, 0x00000000 } },
	{ 0x0, 0, 5, 0x10, 2, { 0x00040809, 0x03801201, 0x00000000 } },
	/* close VID */
	{ 0x1, 0, 1, 0x10, 2, { 0x00005809, 0x00800101, 0x00000000 } },
	{ 0x0, 0, 5, 0x12, 2, { 0x00000808, 0x00800101, 0x00000000 } },

	{ 0x0, 1, 5, 0x4, 1, { 0x00000000, 0, 0 } },
	{ 0x1, 1, 1, 0x4, 1, { 0x00000000, 0, 0 } },
};

/* DP video to the XDR behind the TS5 (depth 2, route 0x301), fresh link: three hops, NFC 5 / 14 / 14, credits 0 */
static const struct gw golden_xdr[] = {
	/* router op 0x33 on the TS5 and on the XDR */
	{ 0x1, 2, 0, 0x9, 17, { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 } },
	{ 0x1, 2, 0, 0x1a, 1, { 0x80000033, 0, 0 } },
	{ 0x301, 2, 0, 0x9, 17, { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 } },
	{ 0x301, 2, 0, 0x1a, 1, { 0x80000033, 0, 0 } },
	/* VID */
	{ 0x0, 1, 5, 0x4, 1, { 0x00000005, 0x00000000, 0x00000000 } },
	{ 0x1, 1, 1, 0x4, 1, { 0x0000000e, 0x00000000, 0x00000000 } },
	{ 0x301, 1, 1, 0x4, 1, { 0x0000000e, 0x00000000, 0x00000000 } },
	{ 0x301, 3, 1, 0x0, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x1, 3, 1, 0x0, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x0, 3, 5, 0x0, 3, { 0x00000000, 0x00000000, 0x00000000 } },
	{ 0x301, 0, 1, 0x10, 2, { 0x80005809, 0x00800101, 0x00000000 } },
	{ 0x1, 0, 1, 0x10, 2, { 0x80001808, 0x00800101, 0x00000000 } },
	{ 0x0, 0, 5, 0x12, 2, { 0x80000808, 0x00800101, 0x00000000 } },
};

/* ---- tests ---- */

static void test_far_credits(void)
{
	/* tiers PROVEN (observed): > 0x63 -> 16, > 0xc7 -> 24, > 0x18f -> 32, else 7, unit 100 Mb/s */
	CHECK(obcm_tun_far_credits(0) == 7 && obcm_tun_far_credits(0x63) == 7);
	CHECK(obcm_tun_far_credits(0x64) == 16 && obcm_tun_far_credits(0xc7) == 16);
	CHECK(obcm_tun_far_credits(0xc8) == 24 && obcm_tun_far_credits(0x18f) == 24);
	CHECK(obcm_tun_far_credits(0x190) == 32 && obcm_tun_far_credits(1200) == 32);
}

/* The main golden: PCIe, USB3, DP1 then DP2 on a bonded Gen3 link, golden write sequences, model contents, no
 * waiting of any kind). */
static void test_golden_main(void)
{
	struct world w;
	unsigned id_pcie, id_usb, id_dp1, id_dp2;
	struct obcm_tunnel *tn;
	unsigned polls_before;

	world_init(&w, OBCM_LANE_SPEED_GEN3, 0, NULL);
	CHECK(w.e->bonded == 1 && w.e->rt[1].ad[1].last_width == 2);
	polls_before = w.be.polls;
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, &id_pcie) == TB_OK);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_USB3, 1, 4, 20, &id_usb) == TB_OK);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_DP, 1, 5, 11, &id_dp1) == TB_OK);
	EXPECT(&w, golden_main);
	CHECK(w.be.delays == 0 && w.be.polls == polls_before);       /* creation never waits */
	tn = obcm_tun_get(w.t, id_dp1);
	CHECK(tn && tn->kind == OBCM_TUN_DP && tn->npaths == 3 && tn->active);
	/* the end HopIDs the DP-IN adapter registers need (ADP_DP_CS_0 / CS_1): video 9, AUX 8 / 8 */
	CHECK(tn && tn->dp_video_hop == 9 && tn->dp_aux_tx_hop == 8 && tn->dp_aux_rx_hop == 8);
	tn = obcm_tun_get(w.t, id_pcie);
	CHECK(tn && tn->path[0].type == OBCM_PT_PCIE_TX && tn->path[0].hop[0].in_hop == 8 && tn->path[0].hop[1].out_hop == 8);
	CHECK(tn && tn->path[0].hop[0].credits == 7 && tn->path[0].hop[1].credits == 32);   /* far end 32 on a bonded Gen3 link */
	/* the sim's hop tables hold what was written */
	CHECK(sim_hop(&w, w.host, 3, 8, 0) == 0x800e0808u && sim_hop(&w, w.ts5, 1, 8, 0) == 0x80404808u);
	CHECK(sim_hop(&w, w.ts5, 11, 8, 0) == 0x800e080au && sim_hop(&w, w.ts5, 1, 10, 0) == 0x80005809u);

	/* a second DP on the second DP-IN / DP-OUT pair */
	rec_reset(&w.rec);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_DP, 1, 6, 12, &id_dp2) == TB_OK);
	EXPECT(&w, golden_dp2);
	CHECK(w.be.delays == 0 && w.be.polls == polls_before);
	CHECK(id_pcie != id_usb && id_usb != id_dp1 && id_dp1 != id_dp2);
	world_done(&w);
}

/* teardown order and words, HopID / counter release, reuse of the same numbers on a re-open */
static void test_teardown(void)
{
	struct world w;
	unsigned id, id2, n_before, ids[3];

	world_init(&w, OBCM_LANE_SPEED_GEN3, 0, NULL);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, &ids[0]) == TB_OK);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_USB3, 1, 4, 20, &ids[1]) == TB_OK);
	n_before = use_count(w.t);
	CHECK(n_before > 0);
	/* close PCIe: no NFC, no pause; the QNE hook is not set */
	rec_reset(&w.rec);
	CHECK(obcm_tun_close(w.t, ids[0]) == TB_OK);
	EXPECT(&w, golden_pcie_close);
	CHECK(w.be.delays == 0 && obcm_tun_get(w.t, ids[0]) == NULL);
	CHECK((sim_hop(&w, w.host, 3, 8, 0) & 0x80000000u) == 0 && (sim_hop(&w, w.ts5, 5, 8, 0) & 0x80000000u) == 0);
	CHECK(use_count(w.t) < n_before);
	rec_reset(&w.rec);
	CHECK(obcm_tun_close(w.t, ids[1]) == TB_OK);
	EXPECT(&w, golden_usb_close);
	CHECK(use_count(w.t) == 0);
	CHECK(obcm_tun_close(w.t, ids[1]) == TB_ERR_INVAL && obcm_tun_close(w.t, 99) == TB_ERR_INVAL);
	/* everything released: a re-open reproduces the first sequence word for word (HopIDs and counters are free again) */
	rec_reset(&w.rec);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, &id) == TB_OK);
	{
		static const struct gw again[] = {
			{ 0x1, 3, 1, 0x0, 3, { 0, 0, 0 } },
			{ 0x0, 3, 3, 0x0, 3, { 0, 0, 0 } },
			{ 0x1, 0, 1, 0x10, 2, { 0x80404808, 0x01800301, 0 } },
			{ 0x0, 0, 3, 0x10, 2, { 0x800e0808, 0x03800301, 0 } },
			{ 0x0, 3, 1, 0x0, 3, { 0, 0, 0 } },
			{ 0x1, 3, 9, 0x0, 3, { 0, 0, 0 } },
			{ 0x0, 0, 1, 0x10, 2, { 0x80401808, 0x01800301, 0 } },
			{ 0x1, 0, 9, 0x10, 2, { 0x800e0808, 0x03800301, 0 } },
		};
		expect_writes(&w.rec, again, NG(again), __LINE__);
	}
	CHECK(obcm_tun_close(w.t, id) == TB_OK);
	world_done(&w);

	/* DP: NFC credits are given back after the hops, first hop to last, with the 10 ms pause per NFC write; the QNE
	 * hook sees every hop deactivation (the register is UNKNOWN, so the hook is the only way to wire it) */
	{
		struct obcm_tun_opts o;

		memset(&o, 0, sizeof(o));
		world_init(&w, OBCM_LANE_SPEED_GEN3, 0, &o);
		CHECK(obcm_tun_open(w.t, OBCM_TUN_DP, 1, 5, 11, &id2) == TB_OK);
		rec_reset(&w.rec);
		w.be.delays = 0; w.be.delay_us = 0;
		CHECK(obcm_tun_close(w.t, id2) == TB_OK);
		EXPECT(&w, golden_dp_close);
		CHECK(w.be.delays == 2 && w.be.delay_us == 20000);          /* 10 ms sleep per NFC write, PROVEN */
		CHECK(w.sim->r[w.host].ad[5].cs[4] == 0 && w.sim->r[w.ts5].ad[1].cs[4] == 0 && w.be.polls == 0);
		world_done(&w);
	}
}

static int qne_hook(void *ctx, uint64_t route, unsigned adapter)
{
	(void)route; (void)adapter;
	++*(unsigned *)ctx;
	return TB_OK;
}

static void test_qne_hook(void)
{
	struct world w;
	struct obcm_tun_opts o;
	unsigned n = 0, id;

	memset(&o, 0, sizeof(o));
	o.qne_poll = qne_hook; o.qne_ctx = &n; o.nfc_pause_us = 5;
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0, &o);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_DP, 1, 5, 11, &id) == TB_OK);
	CHECK(obcm_tun_close(w.t, id) == TB_OK);
	CHECK(n == 6);                      /* 3 paths x 2 hops */
	CHECK(w.be.delay_us == 10);         /* two NFC writes x 5 us (override of the 10 ms default) */
	world_done(&w);
}

/* far-end credit follows the link speed (the fabsim input) and the bonded width */
static void test_far_credit_by_link(void)
{
	static const struct { unsigned speed; unsigned want; } cases[] = {
		{ OBCM_LANE_SPEED_GEN2, 24 },   /* bonded Gen2: 2 x 100 = 200 > 0xc7 -> 24 */
		{ OBCM_LANE_SPEED_GEN3, 32 },   /* bonded Gen3: 2 x 200 = 400 -> 32 */
		{ OBCM_LANE_SPEED_GEN4, 32 },   /* Gen4: 400 per lane -> 32 */
	};
	unsigned i, id;

	for (i = 0; i < NG(cases); i++) {
		struct world w;
		const struct op *o;

		world_init(&w, cases[i].speed, 0, NULL);
		CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, &id) == TB_OK);
		o = find_write(&w.rec, 1, 0, 1, 0x10, 0);       /* TS5 lane adapter in-hop: the last hop of the Tx path */
		CHECK(o && ((o->d[0] >> 17) & 0xff) == cases[i].want);
		o = find_write(&w.rec, 0, 0, 3, 0x10, 0);       /* first hop: 7 */
		CHECK(o && ((o->d[0] >> 17) & 0xff) == 7);
		world_done(&w);
	}
}

/* router op 0x33: a per-hop credit on lane adapters of USB3 and AUX paths; not PCIe, not DP video */
static void test_alloc_request(void)
{
	struct world w;
	static const uint32_t bar[7] = { 1u | 6u << 16, 2u | 3u << 16, 3u | 9u << 16, 4u | 5u << 16, 5u | 4u << 16, 6u | 8u << 16, 0 };
	unsigned id;
	const struct op *o;

	world_init(&w, OBCM_LANE_SPEED_GEN3, 0, NULL);
	fabsim_set_bar(w.sim, w.ts5, bar);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, &id) == TB_OK);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_USB3, 1, 4, 20, &id) == TB_OK);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_DP, 1, 5, 11, &id) == TB_OK);
	CHECK(w.t->alloc[1].have && w.t->alloc[1].val[OBCM_BAR_ID_MAX_USB3] == 6 && w.t->alloc[1].val[OBCM_BAR_ID_MAX_PCIE] == 5);
	/* PCIe: unchanged (7 / 32) although "Max PCIe" is 5 */
	o = find_write(&w.rec, 1, 0, 1, 0x10, 0);
	CHECK(o && ((o->d[0] >> 17) & 0xff) == 32);
	/* USB3 Tx: TS5 lane in-hop (k = 1) gets 6, the host USB3 adapter (k = 0) keeps 2 */
	o = find_write(&w.rec, 1, 0, 1, 0x12, 0);
	CHECK(o && ((o->d[0] >> 17) & 0xff) == 6);
	o = find_write(&w.rec, 0, 0, 4, 0x10, 0);
	CHECK(o && ((o->d[0] >> 17) & 0xff) == 2);
	/* USB3 Rx: its lane hop is on the host router, which was not asked: 14 */
	o = find_write(&w.rec, 0, 0, 1, 0x12, 0);
	CHECK(o && ((o->d[0] >> 17) & 0xff) == 14);
	/* AUX Tx: TS5 lane in-hop gets "Min DP Aux" 3 instead of 1; DP video untouched (0) */
	o = find_write(&w.rec, 1, 0, 1, 0x16, 0);
	CHECK(o && ((o->d[0] >> 17) & 0xff) == 3);
	o = find_write(&w.rec, 1, 0, 1, 0x14, 0);
	CHECK(o && ((o->d[0] >> 17) & 0xff) == 0);
	CHECK(count_writes(&w.rec, 0, 0, -1) > 0);
	world_done(&w);

	/* boot-arg equivalent: no request, no override even if the router would answer */
	{
		struct obcm_tun_opts to;
		unsigned ops_before;

		memset(&to, 0, sizeof(to));
		to.no_alloc_request = 1;
		world_init(&w, OBCM_LANE_SPEED_GEN3, 0, &to);
		fabsim_set_bar(w.sim, w.ts5, bar);
		ops_before = w.sim->ops_done;
		CHECK(obcm_tun_open(w.t, OBCM_TUN_USB3, 1, 4, 20, &id) == TB_OK);
		CHECK(w.sim->ops_done == ops_before && !w.t->alloc[1].have);
		o = find_write(&w.rec, 1, 0, 1, 0x10, 0);       /* TS5 lane in-hop of the USB3 Tx path, link HopID 8 on a fresh fabric */
		CHECK(o && ((o->d[0] >> 17) & 0xff) == 14);
		world_done(&w);
	}
	/* default sim: op 0x33 not supported -> defaults, one attempt per router */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0, NULL);
	{
		unsigned ops0 = w.sim->ops_done;

		CHECK(obcm_tun_open(w.t, OBCM_TUN_USB3, 1, 4, 20, &id) == TB_OK);
		CHECK(w.t->alloc[1].tried && !w.t->alloc[1].have && w.sim->ops_done == ops0 + 1);
		CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, &id) == TB_OK);
		CHECK(w.sim->ops_done == ops0 + 1);
	}
	world_done(&w);
}

/* a lane hop that finds its range busy retries [2,2]; a path that cannot be allocated writes nothing and leaves no trace */
static void test_hopid_limits(void)
{
	struct world w;
	struct obcm_tun_opts o;
	unsigned id, before;

	memset(&o, 0, sizeof(o));
	o.dev_max_hopid = 8;                  /* GUESS value for the device adapters: range [8,8] */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0, &o);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, &id) == TB_OK);
	rec_reset(&w.rec);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_USB3, 1, 4, 20, &id) == TB_OK);
	/* USB3 Tx link: [8,8] is busy in both sets, the retry takes 2 (host out hop 2 / TS5 in hop 2, offset 4) */
	{
		const struct op *x = find_write(&w.rec, 0, 0, 4, 0x10, 0);
		const struct op *y = find_write(&w.rec, 1, 0, 1, 0x4, 0);

		CHECK(x && (x->d[0] & 0x7ff) == 2 && ((x->d[0] >> 11) & 0x3f) == 1);
		CHECK(y && (y->d[0] & 0x7ff) == 8 && ((y->d[0] >> 11) & 0x3f) == 20);
	}
	/* the DP video link finds [8,8] and [2,2] busy: NOHOP, no write, no HopID leaked */
	before = use_count(w.t);
	rec_reset(&w.rec);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_DP, 1, 5, 11, &id) == OBCM_TUN_ERR_NOHOP);
	CHECK(count_writes(&w.rec, 0, 0, -1) == 0 && use_count(w.t) == before);
	world_done(&w);

	/* a limited counter pool: with one counter per adapter the second path through the TS5 lane adapter fails */
	memset(&o, 0, sizeof(o));
	o.max_counters = 1;
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0, &o);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, &id) == TB_OK);
	before = use_count(w.t);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_USB3, 1, 4, 20, &id) == OBCM_TUN_ERR_NOCOUNTER);
	CHECK(use_count(w.t) == before);
	world_done(&w);
}

static void test_validation(void)
{
	struct world w;
	unsigned id = 77;

	world_init(&w, OBCM_LANE_SPEED_GEN3, 0, NULL);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 4, 9, &id) == OBCM_TUN_ERR_TOPO);   /* host adapter 4 is USB3 */
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 10, &id) == OBCM_TUN_ERR_TOPO);   /* TS5 adapter 10 is a PCIe down adapter */
	CHECK(obcm_tun_open(w.t, OBCM_TUN_DP, 1, 8, 11, &id) == OBCM_TUN_ERR_TOPO);    /* host DP-OUT 8 is disabled by the CM */
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 0, 3, 9, &id) == OBCM_TUN_ERR_TOPO);   /* the host is not a device router */
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 5, 3, 9, &id) == OBCM_TUN_ERR_TOPO);   /* unused router slot */
	CHECK(obcm_tun_open(w.t, 9, 1, 3, 9, &id) == TB_ERR_INVAL && obcm_tun_open(NULL, 1, 1, 3, 9, &id) == TB_ERR_INVAL);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, NULL) == TB_ERR_INVAL);
	CHECK(count_writes(&w.rec, 0, 0, -1) == 0 && use_count(w.t) == 0);
	/* one tunnel per end adapter */
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, &id) == TB_OK);
	rec_reset(&w.rec);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, &id) == OBCM_TUN_ERR_TOPO);
	CHECK(count_writes(&w.rec, 0, 0, -1) == 0);
	CHECK(obcm_tun_negotiate(w.t, 11) == TB_ERR_INVAL && obcm_tun_get(w.t, 99) == NULL);
	CHECK(obcm_tun_create(NULL, NULL) == NULL);
	obcm_tun_destroy(NULL);
	world_done(&w);
}

/* every failure leaves nothing behind: what was written is undone, the HopIDs are free */
static void test_failure_rollback(void)
{
	struct world w;
	unsigned id;

	/* PCIe: write 4 = the Tx hop of the host adapter (after the TS5 hop was written) is lost */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0, NULL);
	CHECK(obcm_tun_negotiate(w.t, 1) == TB_OK);
	rec_reset(&w.rec);
	w.rec.fail_at = 4;
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, &id) == TB_ERR_TIMEOUT);
	{
		static const struct gw undo[] = {
			{ 0x1, 3, 1, 0x0, 3, { 0, 0, 0 } },
			{ 0x0, 3, 3, 0x0, 3, { 0, 0, 0 } },
			{ 0x1, 0, 1, 0x10, 2, { 0x80404808, 0x01800301, 0 } },
			{ 0x0, 0, 3, 0x10, 2, { 0x800e0808, 0x03800301, 0 } },   /* the lost one (logged, not applied) */
			{ 0x1, 0, 1, 0x10, 2, { 0x00404808, 0x01800301, 0 } },   /* undo of the TS5 hop */
		};
		expect_writes(&w.rec, undo, NG(undo), __LINE__);
	}
	CHECK(use_count(w.t) == 0 && obcm_tun_get(w.t, 0) == NULL);
	CHECK((sim_hop(&w, w.ts5, 1, 8, 0) & 0x80000000u) == 0 && sim_hop(&w, w.host, 3, 8, 0) == 0);
	rec_reset(&w.rec);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, &id) == TB_OK && id == 0);   /* the slot and the numbers are free again */
	world_done(&w);

	/* DP video: the second NFC write (TS5 adapter 1) is lost: the first NFC credit (host adapter 5) is given back */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0, NULL);
	CHECK(obcm_tun_negotiate(w.t, 1) == TB_OK);
	rec_reset(&w.rec);
	w.rec.fail_at = 2;
	CHECK(obcm_tun_open(w.t, OBCM_TUN_DP, 1, 5, 11, &id) == TB_ERR_TIMEOUT);
	CHECK(w.sim->r[w.host].ad[5].cs[4] == 0 && w.sim->r[w.ts5].ad[1].cs[4] == 0 && use_count(w.t) == 0);
	CHECK(count_writes(&w.rec, 0, 0, 0) == 0);                        /* no hop was ever written */
	world_done(&w);

	/* a later path fails: the earlier path of the tunnel is undone too (PCIe Rx hop lost = write 8) */
	world_init(&w, OBCM_LANE_SPEED_GEN3, 0, NULL);
	CHECK(obcm_tun_negotiate(w.t, 1) == TB_OK);
	rec_reset(&w.rec);
	w.rec.fail_at = 8;
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, &id) == TB_ERR_TIMEOUT);
	CHECK((sim_hop(&w, w.host, 3, 8, 0) & 0x80000000u) == 0 && (sim_hop(&w, w.ts5, 1, 8, 0) & 0x80000000u) == 0);
	CHECK((sim_hop(&w, w.host, 1, 8, 0) & 0x80000000u) == 0 && use_count(w.t) == 0);
	world_done(&w);
}

/* the device goes away: nothing is sent to the dead routers, the host side hops are cleared, all state is freed */
static void test_router_lost(void)
{
	struct world w;
	unsigned a, b, c, i;
	uint8_t ev[16];
	size_t el;
	uint8_t pdf;
	struct obcm_plug p;

	world_init(&w, OBCM_LANE_SPEED_GEN3, 0, NULL);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, &a) == TB_OK);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_USB3, 1, 4, 20, &b) == TB_OK);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_DP, 1, 5, 11, &c) == TB_OK);
	CHECK(fabsim_unplug(w.sim, w.host, 1) == TB_OK);
	CHECK(fabsim_pop_event(w.sim, ev, sizeof(ev), &el, &pdf) == TB_OK && obcm_decode_plug(ev, el, &p) == TB_OK);
	CHECK(obcm_enum_plug(w.e, p.route, p.adapter, p.unplug) == TB_OK);
	CHECK(obcm_enum_find(w.e, 1) == NULL);
	rec_reset(&w.rec);
	CHECK(obcm_tun_router_lost(w.t, 1) == 3);
	CHECK(use_count(w.t) == 0 && obcm_tun_get(w.t, a) == NULL && obcm_tun_get(w.t, b) == NULL && obcm_tun_get(w.t, c) == NULL);
	/* only the host router is written: PCIe 2 + USB3 2 + DP 3 paths... one host hop per path = 2 + 2 + 3 hop writes, one NFC give-back */
	for (i = 0; i < w.rec.n; i++)
		CHECK(w.rec.log[i].lo == 0);
	CHECK(count_writes(&w.rec, 1, 0, 0) == 7 && count_writes(&w.rec, 1, 0, 1) == 1 && count_writes(&w.rec, 0, 0, -1) == 8);
	CHECK((sim_hop(&w, w.host, 3, 8, 0) & 0x80000000u) == 0 && (sim_hop(&w, w.host, 5, 9, 0) & 0x80000000u) == 0);
	CHECK(w.sim->r[w.host].ad[5].cs[4] == 0);
	CHECK(obcm_tun_router_lost(w.t, 1) == 0);
	world_done(&w);
}

/* depth 2: DP video to an XDR behind the TS5: three hops, a middle hop with the default NFC credits */
static void test_xdr_depth2(void)
{
	struct world w;
	unsigned id;

	world_init(&w, OBCM_LANE_SPEED_GEN3, 1, NULL);
	CHECK(w.e->nrt == 3 && obcm_enum_find(w.e, 0x301) != NULL);
	/* only the video path is golden here; the AUX paths follow and are checked for count and hop depth */
	CHECK(obcm_tun_open(w.t, OBCM_TUN_DP, 2, 5, 11, &id) == TB_OK);
	{
		static struct op ws[LOGMAX];
		unsigned nw = collect_writes(&w.rec, ws, LOGMAX), i, k;
		const unsigned want = NG(golden_xdr);

		/* video first (9 writes), then AUX Tx and AUX Rx with 3 hops each: 3 counter clears + 3 hops = 6 each */
		CHECK(nw == want + 12);   /* golden_xdr covers the router ops and the video path */
		for (i = 0; i < want && i < nw; i++) {
			int ok = ws[i].lo == golden_xdr[i].lo && ws[i].space == golden_xdr[i].space && ws[i].adp == golden_xdr[i].adp &&
				 ws[i].off == golden_xdr[i].off && ws[i].n == golden_xdr[i].n;

			for (k = 0; ok && k < golden_xdr[i].n; k++)
				ok = ws[i].d[k] == golden_xdr[i].d[k];
			if (!ok) {
				printf("FAIL xdr write %u: lo=%x sp=%u adp=%u off=%x d0=%08x\n", i, ws[i].lo, ws[i].space, ws[i].adp, ws[i].off, ws[i].d[0]);
				g_fail++;
			}
		}
	}
	{
		struct obcm_tunnel *tn = obcm_tun_get(w.t, id);

		CHECK(tn && tn->path[1].nhops == 3 && tn->path[2].nhops == 3);
		CHECK(tn && tn->path[2].hop[0].router == 2 && tn->path[2].hop[2].router == 0);      /* Rx runs XDR -> TS5 -> host */
		CHECK(tn && tn->dp_video_hop == 9 && tn->dp_aux_tx_hop == 8 && tn->dp_aux_rx_hop == 8);
	}
	CHECK(obcm_tun_close(w.t, id) == TB_OK && use_count(w.t) == 0);
	CHECK(w.sim->r[w.host].ad[5].cs[4] == 0 && w.sim->r[w.ts5].ad[1].cs[4] == 0 && w.sim->r[w.xdr].ad[1].cs[4] == 0);
	world_done(&w);
}

/* ADP_CS_1 bits 18:8 = counter sets of the adapter (HW tb5-w6d-4: the host DP IN 5 reads 0x00180109 = one set, and the counter clear of
 * its counter 1 got ERR_ADDR in tb5-w6d-2/3). A hop whose in adapter has no free set runs without a counter: no clear, no CTR_EN. */
static void test_counter_sets(void)
{
	struct world w;
	unsigned id;

	world_init(&w, OBCM_LANE_SPEED_GEN3, 0, NULL);
	w.sim->r[w.host].ad[5].cs[1] = (w.sim->r[w.host].ad[5].cs[1] & ~(0x7ffu << 8)) | 1u << 8;
	rec_reset(&w.rec);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_DP, 1, 5, 11, &id) == TB_OK);
	CHECK(find_write(&w.rec, 0, 3, 5, 0x0, 0) != NULL);              /* video: counter 0 of the host DP IN cleared */
	CHECK(find_write(&w.rec, 0, 3, 5, 0x3, 0) == NULL);              /* AUX TX: no counter 1 on a one-set adapter */
	CHECK((sim_hop(&w, w.host, 5, 9, 1) & OBCM_HOP_DW1_CTR_EN) != 0);
	CHECK((sim_hop(&w, w.host, 5, 8, 1) & (OBCM_HOP_DW1_CTR_EN | OBCM_HOP_DW1_CTR_MASK << OBCM_HOP_DW1_CTR_SHIFT)) == 0);
	CHECK(sim_hop(&w, w.host, 5, 8, 0) & OBCM_HOP_DW0_VALID);
	CHECK(obcm_tun_close(w.t, id) == TB_OK && use_count(w.t) == 0);
	/* after the close the counter is free again: a new DP tunnel takes counter 0 for its video hop */
	rec_reset(&w.rec);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_DP, 1, 5, 11, &id) == TB_OK);
	CHECK(find_write(&w.rec, 0, 3, 5, 0x0, 0) != NULL && find_write(&w.rec, 0, 3, 5, 0x3, 0) == NULL);
	CHECK(obcm_tun_close(w.t, id) == TB_OK && use_count(w.t) == 0);
	world_done(&w);
}

/* HW tb5-w7e-3: the TS5 PCIe up adapter 9 answers ERR_ADDR to the deactivation write of the Rx source hop (HopID 8) but takes it (readback
 * 000e0000 01800000, valid clear). The teardown reads the entry back: valid clear = done (counted), still valid = the error stands. */
static void test_deact_err_readback(void)
{
	struct world w;
	unsigned id;

	world_init(&w, OBCM_LANE_SPEED_GEN3, 0, NULL);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, &id) == TB_OK);
	CHECK(sim_hop(&w, w.ts5, 9, 8, 0) & OBCM_HOP_DW0_VALID);
	w.sim->r[w.ts5].ad[9].hop_deact_err = 1;
	CHECK(obcm_tun_close(w.t, id) == TB_OK && use_count(w.t) == 0);
	CHECK(!(sim_hop(&w, w.ts5, 9, 8, 0) & OBCM_HOP_DW0_VALID) && sim_hop(&w, w.host, 3, 8, 0) == 0x000e0000u);
	CHECK(w.t->deact_readback == 1);
	/* the write is refused and the entry stays valid: the close reports the error, the other hops are still torn down */
	w.sim->r[w.ts5].ad[9].hop_deact_err = 2;
	CHECK(obcm_tun_open(w.t, OBCM_TUN_PCIE, 1, 3, 9, &id) == TB_OK);
	CHECK(obcm_tun_close(w.t, id) == OBCM_ERR_DEVICE);
	CHECK((sim_hop(&w, w.ts5, 9, 8, 0) & OBCM_HOP_DW0_VALID) && !(sim_hop(&w, w.host, 3, 8, 0) & OBCM_HOP_DW0_VALID));
	CHECK(w.t->deact_readback == 1);
	world_done(&w);
}

/* the 8 slots are bounded and reported */
static void test_slots(void)
{
	struct world w;
	unsigned id, i;
	static const unsigned dpin[4] = { 5, 6, 9, 10 }, dpout[4] = { 11, 12, 11, 12 };

	world_init(&w, OBCM_LANE_SPEED_GEN3, 0, NULL);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_DP, 1, dpin[0], dpout[0], &id) == TB_OK);
	CHECK(obcm_tun_open(w.t, OBCM_TUN_DP, 1, dpin[1], dpout[1], &id) == TB_OK);
	/* a third DP would reuse a TS5 DP-OUT: refused (one tunnel per end adapter) */
	CHECK(obcm_tun_open(w.t, OBCM_TUN_DP, 1, dpin[2], dpout[0], &id) == OBCM_TUN_ERR_TOPO);
	for (i = 0; i < OBCM_TUN_MAX; i++)
		(void)obcm_tun_close(w.t, i);
	CHECK(use_count(w.t) == 0);
	world_done(&w);
}

/* Hierarchical links: PCIe / USB3 tunnels of a router below the dock run from the parent's mapped down adapter to the child's up adapter
 * (HW H0 capture: host 3 -> TS5 9, TS5 A -> XDR1 9), and the N-th USB4 port maps to the N-th down adapter. */
static void test_link_tunnels(void)
{
	struct world w;
	unsigned id0, id1, id2, id3;
	const struct obcm_tunnel *tn;

	world_init(&w, OBCM_LANE_SPEED_GEN3, 1, NULL);
	CHECK(w.e->nrt == 3);
	CHECK(obcm_tun_map_down(w.e, 0, 1, OBCM_TUN_PCIE) == 3 && obcm_tun_map_down(w.e, 0, 2, OBCM_TUN_PCIE) == 3);
	CHECK(obcm_tun_map_down(w.e, 0, 1, OBCM_TUN_USB3) == 4);
	CHECK(obcm_tun_map_down(w.e, 1, 3, OBCM_TUN_PCIE) == 10 && obcm_tun_map_down(w.e, 1, 4, OBCM_TUN_PCIE) == 10);   /* port 0 of the dock -> PCIe down 0xA */
	CHECK(obcm_tun_map_down(w.e, 1, 5, OBCM_TUN_PCIE) == 17 && obcm_tun_map_down(w.e, 1, 7, OBCM_TUN_PCIE) == 18);
	CHECK(obcm_tun_map_down(w.e, 1, 3, OBCM_TUN_USB3) == 21 && obcm_tun_map_down(w.e, 1, 7, OBCM_TUN_USB3) == 23);
	CHECK(obcm_tun_map_down(w.e, 1, 1, OBCM_TUN_PCIE) == 0);      /* the upstream pair is no downstream port */
	CHECK(obcm_tun_map_down(w.e, 1, 9, OBCM_TUN_PCIE) == 0);      /* not a lane adapter */
	CHECK(obcm_tun_map_down(w.e, 1, 3, OBCM_TUN_DP) == 0);
	/* host -> dock, then dock -> XDR */
	CHECK(obcm_tun_open_between(w.t, OBCM_TUN_PCIE, 0, 1, 3, 9, &id0) == TB_OK);
	CHECK(obcm_tun_open_between(w.t, OBCM_TUN_PCIE, 1, 2, 10, 9, &id1) == TB_OK);
	tn = obcm_tun_get(w.t, id1);
	CHECK(tn && tn->src_router == 1 && tn->dev_router == 2 && tn->npaths == 2);
	CHECK(tn && tn->path[0].nhops == 2 && tn->path[0].hop[0].router == 1 && tn->path[0].hop[0].in_adp == 10 && tn->path[0].hop[1].router == 2 &&
	      tn->path[0].hop[1].out_adp == 9);
	CHECK(tn && tn->path[1].nhops == 2 && tn->path[1].hop[0].router == 2 && tn->path[1].hop[0].in_adp == 9 && tn->path[1].hop[1].router == 1 &&
	      tn->path[1].hop[1].out_adp == 10);
	/* no write reaches the host router for the link tunnel's paths (the host has no hop of it) */
	CHECK(obcm_tun_open_between(w.t, OBCM_TUN_USB3, 0, 1, 4, 20, &id2) == TB_OK);
	CHECK(obcm_tun_open_between(w.t, OBCM_TUN_USB3, 1, 2, 21, 20, &id3) == TB_OK);
	/* the same source adapter twice, a source that is no ancestor, a source equal to the device, the wrong kind of adapter */
	CHECK(obcm_tun_open_between(w.t, OBCM_TUN_PCIE, 1, 2, 10, 9, &id0) == OBCM_TUN_ERR_TOPO);
	CHECK(obcm_tun_open_between(w.t, OBCM_TUN_PCIE, 2, 1, 10, 9, &id0) == OBCM_TUN_ERR_TOPO);
	CHECK(obcm_tun_open_between(w.t, OBCM_TUN_PCIE, 1, 1, 10, 9, &id0) == OBCM_TUN_ERR_TOPO);
	CHECK(obcm_tun_open_between(w.t, OBCM_TUN_PCIE, 1, 2, 21, 9, &id0) == OBCM_TUN_ERR_TOPO);
	CHECK(obcm_tun_close(w.t, id3) == TB_OK && obcm_tun_close(w.t, id1) == TB_OK);
	CHECK(obcm_tun_close(w.t, id2) == TB_OK && obcm_tun_close(w.t, 0) == TB_OK && use_count(w.t) == 0);
	world_done(&w);
}

int main(void)
{
	test_far_credits();
	test_golden_main();
	test_teardown();
	test_qne_hook();
	test_far_credit_by_link();
	test_alloc_request();
	test_hopid_limits();
	test_validation();
	test_failure_rollback();
	test_router_lost();
	test_xdr_depth2();
	test_slots();
	test_counter_sets();
	test_deact_err_readback();
	test_link_tunnels();
	if (g_fail) {
		printf("test_obcm_tunnel: %d failure(s)\n", g_fail);
		return 1;
	}
	printf("test_obcm_tunnel ok\n");
	return 0;
}
