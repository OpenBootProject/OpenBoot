/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: obcm_pkt.c obcm_enum.c obcm_policy.c cable_word.c hpm_decode.c
// TB_TESTSRC: fabsim.c
/* test_obcm_policy: libobcm link policy (obcm_policy): TMU mode 4, CLx, asymmetric transition, DP BW allocation, cable word.
 *
 * GOLDEN DATA: nothing below is produced by obcm_policy.c:
 *  - the write lists were derived by hand from the observed behaviour of the reference system (macOS) with the bit
 *    arithmetic written out in the comment above each list; values that depend on the sim's
 *    initial register state are computed in the test from the sim's own memory with its own shifts, never by the
 *    code under test;
 *  - the request frames are parsed here with this file's own bit extraction (not obcm_pkt.c) and the fabric is
 *    fabsim, which has its own CRC and parser.
 * The hardware behaviour that is NOT PROVEN is emulated by the recording transport and is labelled GUESS: START_ASYM
 * clears itself and the negotiated widths follow LANE_ADP_CS_1 bits 7:6 (x3 receive = width 8, x3 transmit = 4);
 * a DPTX request clears when the CM Ack is set. Topology rows (TS5 / XDR shapes, DP-IN base offset, CLx support
 * bits of the host) are GUESS until a hardware capture exists.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "obcm_policy.h"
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

/* ---- recording transport with the GUESS hardware emulation ---- */
struct op { int w; uint32_t hi, lo, space, adp, off, n; uint32_t d[17]; };
#define LOGMAX 4096
struct rec {
	struct fabsim *sim;
	struct op log[LOGMAX];
	unsigned n;
	int host, ts5;
	int asym_hang;          /* START_ASYM never clears */
	int width_stuck;        /* START_ASYM clears, the widths never change */
	int post_hang;          /* the TS5 never clears TMU_RTR_CS_24 after a time post */
	unsigned dp_adp, dp_base;
};

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

#define LCAP 8u
#define LCS1 9u
#define USB4CAP 0x10u
#define PCS18 0x22u
#define PCS19 0x23u
#define TMUCAP 0x30u
#define TMURTR 0x1bu     /* router TMU cap: after the router-op registers (CS_9..CS_26); GUESS placement */
#define HOSTTMU 0x20u    /* host router TMU cap; GUESS placement (hardware tb5dp-s1: 0x1b) */
/* host local time preset in its TMU_RTR_CS_1..3 (values chosen here; the 48-bit ns is CS_3[15:0]:CS_2:CS_1[31:16]) */
#define HT_CS1 0xa8e01234u
#define HT_CS2 0x000037c0u
#define HT_CS3 0x00000001u

static uint32_t *lcs1(struct fabsim *s, int r, unsigned a) { return &s->r[r].ad[a].cs[LCS1]; }

/* START_ASYM emulation: clear bit 24 of PORT_CS_19 and set the negotiated widths of both ends of the link from the
 * target bits 7:6 (0x80 -> 8, 0x40 -> 4, else 2). The pair is (ts5 adapter 1, host adapter 1). */
static void emulate(struct rec *r, const struct op *o)
{
	struct fabsim *s = r->sim;

	if (o->space == 1 && o->off == PCS19 && (o->d[0] & (1u << 24)) && (o->lo == 0 || o->lo == 1) && o->adp == 1) {
		int ri = o->lo == 0 ? r->host : r->ts5;

		if (r->asym_hang)
			return;
		s->r[ri].ad[1].cs[PCS19] &= ~(1u << 24);
		if (!r->width_stuck) {
			int k;

			for (k = 0; k < 2; k++) {
				int rr = k ? r->host : r->ts5;
				uint32_t v = *lcs1(s, rr, 1), t = (v >> 6) & 3;
				unsigned w = t == 2 ? 8 : t == 1 ? 4 : 2;

				*lcs1(s, rr, 1) = (v & ~0x3f00000u) | w << 20;
			}
		}
	}
	/* time post: the router clears TMU_RTR_CS_24 once CS_25 is written back to 0 (GUESS: the post completes at once) */
	if (o->space == 2 && o->lo == 1 && o->off == TMURTR + 0x19 && o->d[0] == 0 && !r->post_hang)
		s->r[r->ts5].cs[TMURTR + 0x18] = 0;
	/* DPTX request drops when the CM Ack is set (GUESS handshake) */
	if (o->space == 1 && o->adp == r->dp_adp && r->dp_adp && o->lo == 0 && o->off == r->dp_base + 2 && (o->d[0] & (1u << 10)))
		s->r[r->host].ad[r->dp_adp].cs[r->dp_base + 8] &= ~(1u << 31);
}

static int rec_xfer(void *ctx, const uint8_t *req, size_t len, uint8_t pdf, uint8_t *resp, size_t cap,
		    size_t *rl, uint8_t *rp, uint32_t t)
{
	struct rec *r = ctx;
	struct op o;
	int rc;

	memset(&o, 0, sizeof(o));
	if (len >= 16) {
		uint32_t h = be32(req + 8), i;

		o.w = pdf == 2;
		o.hi = be32(req); o.lo = be32(req + 4);
		o.off = h & 0x1fff; o.n = (h >> 13) & 0x3f; o.adp = (h >> 19) & 0x3f; o.space = (h >> 25) & 3;
		if (pdf == 2)
			for (i = 0; i < o.n && i < 17; i++)
				o.d[i] = be32(req + 12 + 4 * i);
		if (r->n < LOGMAX)
			r->log[r->n++] = o;
	}
	rc = fabsim_xfer(r->sim, req, len, pdf, resp, cap, rl, rp, t);
	if (rc == TB_OK && pdf == 2 && len >= 16)
		emulate(r, &o);
	return rc;
}

static void rec_reset(struct rec *r) { r->n = 0; }

/* ---- world ---- */
struct world {
	struct be be;
	struct tb_ops ops;
	struct fabsim *sim;
	struct rec rec;
	struct obcm_xport xp;
	struct obcm_cfg cfg;
	struct obcm_enum *e;
	struct obcm_policy *p;
	struct obcm_host_static hs;
	int host, ts5, xdr;
};

static const uint32_t adt_portmap[11] = { 1, 1, 0x100101, 0x200101, 0xe0101, 0xe0101, 2, 0xe0102, 0xe0101, 0xe0101, 0x210101 };
static const uint32_t adt_defaults[11] = { 0x2d00b016, 0x2d00b016, 0x2d004008, 0x2d004008, 0x2d004809, 0x2d004809,
					   0x2d00580b, 0x2d004809, 0x2d004809, 0x2d004809, 0x2d00b817 };
struct wopt {
	unsigned speed;          /* lane speed code: 8 Gen2, 4 Gen3, 2 Gen4 */
	int with_xdr;
	unsigned ts5_rev;        /* ROUTER_CS_1 bits 31:24 of the TS5 */
	int no_ts5_tmu;          /* TS5 without a router TMU capability */
	int no_host_tmu;         /* host router without a TMU capability */
	int post_hang;           /* the TS5 never completes a time post */
	int tmu_only;            /* obcm_policy_attach_tmu instead of obcm_policy_attach */
	int hold_clx;            /* policy CLx off during the enumeration (so a golden list sees only the explicit update) */
	int cable_asym;          /* tell the policy the cable is asymmetric before the enumeration */
	struct obcm_policy_opts po;
};

static void wopt_default(struct wopt *o, unsigned speed)
{
	memset(o, 0, sizeof(*o));
	o->speed = speed;
	o->ts5_rev = 0x85;
	obcm_policy_opts_default(&o->po);
}

/* Adapter decoration of every lane adapter (GUESS placement: lane cap at 8, USB4 port cap at 0x10, TMU cap at 0x30):
 * LANE_ADP_CS_0 bits 28:26 = 7 (all CLx supported), PORT_CS_18 bit 10 set / bit 9 clear / bit 23 set. */
static void decorate(struct fabsim *s, int r, unsigned a)
{
	struct fabsim_adapter *ad = &s->r[r].ad[a];

	ad->cs[LCAP] |= 7u << 26;
	ad->cs[USB4CAP] = 6u << 8 | TMUCAP;
	ad->cs[TMUCAP] = 3u << 8;
	ad->cs[PCS18] = 1u << 10 | 1u << 23;
}

static void world_init(struct world *w, const struct wopt *o)
{
	unsigned a;
	struct obcm_policy_opts po = o->po;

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
		decorate(w->sim, w->host, a);
	}
	fabsim_set_dual(w->sim, w->host, 1, 2);
	if (!o->no_host_tmu) {
		fabsim_add_router_cap(w->sim, w->host, 3, HOSTTMU);
		w->sim->r[w->host].cs[HOSTTMU + 1] = HT_CS1;
		w->sim->r[w->host].cs[HOSTTMU + 2] = HT_CS2;
		w->sim->r[w->host].cs[HOSTTMU + 3] = HT_CS3;
	}
	w->ts5 = fabsim_preset_ts5(w->sim, w->host);
	for (a = 1; a <= 4; a++) {
		fabsim_add_lane_caps(w->sim, w->ts5, a, 2, 0xe);
		decorate(w->sim, w->ts5, a);
	}
	fabsim_set_dual(w->sim, w->ts5, 1, 2);
	fabsim_set_dual(w->sim, w->ts5, 3, 4);
	if (!o->no_ts5_tmu)
		fabsim_add_router_cap(w->sim, w->ts5, 3, TMURTR);
	w->sim->r[w->ts5].cs[1] |= o->ts5_rev << 24;
	fabsim_link_lanes(w->sim, w->host, 1, w->ts5, 1, o->speed);
	fabsim_link_lanes(w->sim, w->host, 2, w->ts5, 2, o->speed);
	w->xdr = -1;
	if (o->with_xdr) {
		w->xdr = fabsim_preset_xdr(w->sim, w->ts5, 3);
		fabsim_add_lane_caps(w->sim, w->xdr, 1, 2, 0xe);
		fabsim_add_lane_caps(w->sim, w->xdr, 2, 2, 0xe);
		decorate(w->sim, w->xdr, 1);
		decorate(w->sim, w->xdr, 2);
		fabsim_link_lanes(w->sim, w->ts5, 3, w->xdr, 1, o->speed);
	}
	if (o->speed == OBCM_LANE_SPEED_GEN4) {
		/* a Gen4 link trains two lanes by itself: the sim shows width 2 from the start (GUESS) */
		for (a = 1; a <= 2; a++) {
			*lcs1(w->sim, w->host, a) = (*lcs1(w->sim, w->host, a) & ~0x3f00000u) | 2u << 20;
			*lcs1(w->sim, w->ts5, a) = (*lcs1(w->sim, w->ts5, a) & ~0x3f00000u) | 2u << 20;
		}
	}
	w->rec.host = w->host;
	w->rec.ts5 = w->ts5;
	w->rec.post_hang = o->post_hang;
	w->xp.ctx = &w->rec;
	w->xp.xfer = rec_xfer;
	obcm_cfg_init(&w->cfg, &w->ops, &w->xp, 1000000);
	w->hs.vid = 0x05ac; w->hs.did = 0x2012; w->hs.spec_version = 0x40;
	w->hs.link_width_default = 0x00020100; w->hs.link_speed_default = 0x000e0e00;
	w->hs.nports = 11; w->hs.portmap = adt_portmap; w->hs.port_defaults = adt_defaults;
	w->hs.drom = adt_drom1; w->hs.drom_len = sizeof(adt_drom1);
	w->e = obcm_enum_create(&w->cfg, NULL);
	CHECK(w->e != NULL);
	if (o->hold_clx)
		po.no_clx = 1;
	w->p = obcm_policy_create(w->e, &po);
	CHECK(w->p != NULL);
	if (o->tmu_only)
		obcm_policy_attach_tmu(w->p);
	else
		obcm_policy_attach(w->p);
	if (o->cable_asym)
		w->p->cable_asym = 1;
}

static void world_run(struct world *w, const struct wopt *o)
{
	CHECK(obcm_enum_run(w->e, &w->hs) == TB_OK);
	if (o->hold_clx)
		w->p->opt.no_clx = o->po.no_clx;
	rec_reset(&w->rec);
	w->be.delays = 0; w->be.delay_us = 0;
}

static void world_done(struct world *w)
{
	CHECK(w->be.polls == 0);              /* the MMIO poll op is never used */
	obcm_policy_destroy(w->p);
	obcm_enum_destroy(w->e);
	fabsim_destroy(w->sim);
	CHECK(w->be.allocs == w->be.frees);
}

/* ---- golden comparison ---- */
struct gw { uint32_t lo; unsigned space, adp, off, n; uint32_t d[2]; };
#define NG(a) ((unsigned)(sizeof(a) / sizeof((a)[0])))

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
	unsigned nw = collect_writes(r, ws, LOGMAX), i, bad = 0;

	if (nw != ng) {
		printf("FAIL line %d: %u writes, expected %u\n", line, nw, ng);
		for (i = 0; i < nw; i++)
			printf("  got  lo=%x sp=%u adp=%u off=0x%x n=%u d0=%08x\n", ws[i].lo, ws[i].space, ws[i].adp, ws[i].off, ws[i].n, ws[i].d[0]);
		g_fail++;
		return;
	}
	for (i = 0; i < ng; i++) {
		int ok = ws[i].hi == 0 && ws[i].lo == g[i].lo && ws[i].space == g[i].space && ws[i].adp == g[i].adp &&
			 ws[i].off == g[i].off && ws[i].n == g[i].n && ws[i].d[0] == g[i].d[0];

		if (!ok) {
			printf("FAIL line %d: write %u differs: got lo=%x sp=%u adp=%u off=0x%x n=%u d0=%08x, want lo=%x sp=%u adp=%u off=0x%x n=%u d0=%08x\n",
			       line, i, ws[i].lo, ws[i].space, ws[i].adp, ws[i].off, ws[i].n, ws[i].d[0],
			       g[i].lo, g[i].space, g[i].adp, g[i].off, g[i].n, g[i].d[0]);
			bad++;
		}
	}
	if (bad)
		g_fail++;
}
#define EXPECT(w, tab) expect_writes(&(w)->rec, tab, NG(tab), __LINE__)
#define W1(lo, sp, adp, off, v) { (lo), (sp), (adp), (off), 1, { (v), 0 } }

static unsigned nwrites(const struct rec *r)
{
	unsigned i, k = 0;

	for (i = 0; i < r->n; i++)
		k += (unsigned)r->log[i].w;
	return k;
}

/* ================= TMU ================= */

/* Hand derivation (PROVEN numbers and order, IOThunderboltFamily of the M5 KDK: finishTMUSetup af5c004, enableTMU
 * afbcf4c, postLocalTime aef92f8). TS5 route lo = 1, host route lo = 0. TS5 router TMU cap at router dword 0x1b
 * (header 0x0300 = id 3 << 8, next 0), adapter TMU caps at 0x30 (header 0x0300), host router TMU cap at 0x20.
 *  1-2  Time Sync off: TMU_ADP_CS_6 (0x36) bit 1 set, DFP (host a1, route 0) then UFP (TS5 a1, route 1): 0 -> 0x2
 *  3-7  root time post: host time = CS_3[15:0] : CS_2 : CS_1[31:16] = 0x0001 : 0x000037c0 : 0xa8e0
 *       = 0x0001000037c0a8e0 ns -> CS_22 (0x1b + 0x16 = 0x31) = 0x37c0a8e0, CS_23 (0x32) = 0x00010000,
 *       CS_24 (0x33) = 1, CS_25 (0x34) = 0xffffffff, CS_25 = 0
 *  8    router CS_0  (0x1b): old 0x00000300, freq window 800 = 0x320 into bits 26:16 -> 0x03200300
 *  9    router CS_15 (0x2a): old 0, 0x208208
 *  10   router CS_18 (0x2d): old 0, delta 8 << 16 = 0x00080000
 *  11   DFP CS_8 (0x38): timeout 1875 = 0x753, threshold 0 -> 0x00000753
 *  12   DFP CS_9 (0x39): replenish n 0xde -> 0x000000de
 *  13-14 enhanced uni on the UFP: CS_9 = 16 << 16 | 0xff << 8 = 0x0010ff00; CS_8 = 0x00008000
 *  15-16 enhanced uni on the DFP: CS_9 = 0x0010ff00 over 0xde -> 0x0010ffde; CS_8 |= 0x8000 -> 0x00008753
 *  17-18 Time Sync on: CS_6 bit 1 cleared, UFP then DFP: 0x2 -> 0 */
static const struct gw golden_tmu[] = {
	W1(0, 1, 1, 0x36, 0x00000002u),
	W1(1, 1, 1, 0x36, 0x00000002u),
	W1(1, 2, 0, 0x31, 0x37c0a8e0u),
	W1(1, 2, 0, 0x32, 0x00010000u),
	W1(1, 2, 0, 0x33, 0x00000001u),
	W1(1, 2, 0, 0x34, 0xffffffffu),
	W1(1, 2, 0, 0x34, 0x00000000u),
	W1(1, 2, 0, 0x1b, 0x03200300u),
	W1(1, 2, 0, 0x2a, 0x00208208u),
	W1(1, 2, 0, 0x2d, 0x00080000u),
	W1(0, 1, 1, 0x38, 0x00000753u),
	W1(0, 1, 1, 0x39, 0x000000deu),
	W1(1, 1, 1, 0x39, 0x0010ff00u),
	W1(1, 1, 1, 0x38, 0x00008000u),
	W1(0, 1, 1, 0x39, 0x0010ffdeu),
	W1(0, 1, 1, 0x38, 0x00008753u),
	W1(1, 1, 1, 0x36, 0x00000000u),
	W1(0, 1, 1, 0x36, 0x00000000u),
};

/* the same without a host TMU capability: no post (steps 3-7 absent), the rest unchanged */
static const struct gw golden_tmu_nohost[] = {
	W1(0, 1, 1, 0x36, 0x00000002u),
	W1(1, 1, 1, 0x36, 0x00000002u),
	W1(1, 2, 0, 0x1b, 0x03200300u),
	W1(1, 2, 0, 0x2a, 0x00208208u),
	W1(1, 2, 0, 0x2d, 0x00080000u),
	W1(0, 1, 1, 0x38, 0x00000753u),
	W1(0, 1, 1, 0x39, 0x000000deu),
	W1(1, 1, 1, 0x39, 0x0010ff00u),
	W1(1, 1, 1, 0x38, 0x00008000u),
	W1(0, 1, 1, 0x39, 0x0010ffdeu),
	W1(0, 1, 1, 0x38, 0x00008753u),
	W1(1, 1, 1, 0x36, 0x00000000u),
	W1(0, 1, 1, 0x36, 0x00000000u),
};

/* a post that never completes: Time Sync off on both ends, the post, then nothing (macOS: finishTMUSetup stops) */
static const struct gw golden_tmu_hang[] = {
	W1(0, 1, 1, 0x36, 0x00000002u),
	W1(1, 1, 1, 0x36, 0x00000002u),
	W1(1, 2, 0, 0x31, 0x37c0a8e0u),
	W1(1, 2, 0, 0x32, 0x00010000u),
	W1(1, 2, 0, 0x33, 0x00000001u),
	W1(1, 2, 0, 0x34, 0xffffffffu),
	W1(1, 2, 0, 0x34, 0x00000000u),
};

/* keep only the writes that hit TMU registers (TS5 router 0x1b / 0x2a / 0x2d / 0x31..0x34, adapter 0x36 / 0x38 / 0x39) */
static void keep_tmu(struct rec *r)
{
	unsigned i, k = 0;

	for (i = 0; i < r->n; i++) {
		const struct op *o = &r->log[i];

		if (o->w && ((o->space == 2 && o->lo == 1 && (o->off == 0x1b || o->off == 0x2a || o->off == 0x2d ||
							      (o->off >= 0x31 && o->off <= 0x34))) ||
			     (o->space == 1 && (o->off == 0x36 || o->off == 0x38 || o->off == 0x39))))
			r->log[k++] = *o;
	}
	r->n = k;
}

static void test_tmu_mode4(void)
{
	struct world w;
	struct wopt o;

	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	world_init(&w, &o);
	CHECK(obcm_enum_run(&*w.e, &w.hs) == TB_OK);
	CHECK(w.e->rt[0].tmu_cap == HOSTTMU);                    /* host TMU capability found by the enumeration */
	keep_tmu(&w.rec);
	EXPECT(&w, golden_tmu);
	CHECK(w.p->tmu_mode[1] == OBCM_TMU_MODE_ENH_UNI && obcm_policy_tmu_required_mode(w.p, 1) == 4);
	CHECK(w.p->tmu_post[1] == OBCM_TMU_POST_DONE && w.p->tmu_post_ns[1] == 0x0001000037c0a8e0ull);
	CHECK(w.e->lost == 0 && w.e->rt[1].configured && w.p->tmu_failed == 0);
	/* the hook ran before the configuration-valid write (macOS linkAll: finishTMUSetup, then finishConfigureRouter) */
	{
		unsigned i, tmu_at = 0, cv_at = 0;

		rec_reset(&w.rec);
		world_done(&w);
		world_init(&w, &o);
		CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
		for (i = 0; i < w.rec.n; i++) {
			const struct op *x = &w.rec.log[i];

			if (x->w && x->space == 2 && x->lo == 1 && x->off == 0x1b && !tmu_at)
				tmu_at = i + 1;
			if (x->w && x->space == 2 && x->lo == 1 && x->off == 5 && (x->d[0] & 0x80000000u) && !cv_at)
				cv_at = i + 1;
		}
		CHECK(tmu_at && cv_at && tmu_at < cv_at);
	}
	/* idempotent: current mode 4 (UFP EUDM set) = setTMUMode with the current mode, no write */
	rec_reset(&w.rec);
	CHECK(obcm_policy_tmu_setup(w.p, 1) == TB_OK);
	CHECK(nwrites(&w.rec) == 0);
	world_done(&w);

	/* no host TMU capability: the post is skipped, the rest is written */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.no_host_tmu = 1;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(w.e->rt[0].tmu_cap == 0);
	keep_tmu(&w.rec);
	EXPECT(&w, golden_tmu_nohost);
	CHECK(w.p->tmu_post[1] == OBCM_TMU_POST_NOHOST && w.p->tmu_mode[1] == OBCM_TMU_MODE_ENH_UNI);
	world_done(&w);

	/* post never completes, TMU-only hook (macOS linkAll semantics): setup stops after the post with Time Sync off on
	 * both ends, the router stays and is configured, the failure is counted; the poll is bounded */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.post_hang = 1;
	o.tmu_only = 1;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	keep_tmu(&w.rec);
	EXPECT(&w, golden_tmu_hang);
	CHECK(w.p->tmu_post[1] == OBCM_TMU_POST_TIMEOUT && w.p->tmu_failed == 1 && w.p->tmu_mode[1] == 0);
	CHECK(w.e->lost == 0 && w.e->rt[1].configured);
	CHECK(w.be.delays >= OBCM_TMU_POST_POLL_TRIES - 1 && w.be.delay_us <= 11000000ull);
	CHECK(w.sim->r[w.ts5].ad[1].cs[0x36] == 2 && w.sim->r[w.host].ad[1].cs[0x36] == 2);
	world_done(&w);

	/* the same hang with the full attach (old hook semantics): the router is dropped */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.post_hang = 1;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(w.e->lost == 1 && w.e->last_error == TB_ERR_TIMEOUT);
	world_done(&w);
}

/* Pure read-back check and time decode, with register values captured on hardware (run tb5dp-s1, M5 + TS5 Plus +
 * XDR, the old `tb tmu 2 on`: no Time Sync writes, no post). */
static void test_tmu_check(void)
{
	struct obcm_tmu_snap s;
	uint32_t frac = 7;

	/* r1 after `tb tmu 2 on`: rtr cs0 43200386 cs15 00208208 cs18 00000000, up a1 cs8 00008000 cs9 0010ff00,
	 * dfp a1 (host) cs8 00008753 cs9 0010ffde; CS_6: TS5 a1 (dword 0x10) 00100000, host a1 (dword 0x0f) 00000000 */
	memset(&s, 0, sizeof(s));
	s.rtr_cs0 = 0x43200386u; s.rtr_cs15 = 0x00208208u; s.rtr_cs18 = 0;
	s.up_cs6 = 0x00100000u; s.up_cs8 = 0x00008000u; s.up_cs9 = 0x0010ff00u;
	s.dn_cs6 = 0; s.dn_cs8 = 0x00008753u; s.dn_cs9 = 0x0010ffdeu;
	CHECK(obcm_policy_tmu_check(&s) == OBCM_TMUCHK_DELTA);           /* the one "differs in 1 fields" of the run */
	CHECK((obcm_policy_tmu_check(&s) & ~OBCM_TMUCHK_INFO) == 0);    /* not a failure */
	CHECK(obcm_policy_tmu_current_mode(s.up_cs8) == OBCM_TMU_MODE_ENH_UNI);
	/* Time Sync still disabled on one end is a failure */
	s.up_cs6 |= 2;
	CHECK(obcm_policy_tmu_check(&s) == (OBCM_TMUCHK_DELTA | OBCM_TMUCHK_UP_DTS));
	s.up_cs6 &= ~2u;
	s.dn_cs6 = 2;
	CHECK(obcm_policy_tmu_check(&s) == (OBCM_TMUCHK_DELTA | OBCM_TMUCHK_DN_DTS));
	/* r1 before `tb tmu 2 on`: adapter words all 0 */
	memset(&s, 0, sizeof(s));
	s.rtr_cs0 = 0x43200386u; s.rtr_cs15 = 0x00208208u;
	CHECK(obcm_policy_tmu_check(&s) == (OBCM_TMUCHK_DELTA | OBCM_TMUCHK_DN_REPL | OBCM_TMUCHK_DN_EUDM | OBCM_TMUCHK_DN_REPLN |
					    OBCM_TMUCHK_DN_TS | OBCM_TMUCHK_UP_EUDM | OBCM_TMUCHK_UP_TS));
	CHECK(obcm_policy_tmu_current_mode(0) == OBCM_TMU_MODE_OFF && obcm_policy_tmu_current_mode(0x753) == OBCM_TMU_MODE_OFF);
	/* TS5 router TMU CS_1..3 read at probe 21: a8e00000 000037c0 00000000 -> 0x37c0a8e0 ns (0.935 s after its link-up) */
	CHECK(obcm_policy_tmu_time_ns(0xa8e00000u, 0x000037c0u, 0, &frac) == 0x37c0a8e0ull && frac == 0);
	CHECK(obcm_policy_tmu_time_ns(0x14001234u, 0x00003ba4u, 0xabcd0002u, &frac) == 0x000200003ba41400ull && frac == 0x1234);
}

static void test_tmu_variants(void)
{
	struct world w;
	struct wopt o;

	/* parent not v2 (host spec 0x30), controller default mode 0: mode 0, no TMU write, the router lives */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.po.host_spec_version = 0x30;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	keep_tmu(&w.rec);
	CHECK(w.rec.n == 0 && w.p->tmu_mode[1] == 0 && obcm_policy_tmu_required_mode(w.p, 1) == 0 && w.e->lost == 0);
	world_done(&w);

	/* parent not v2, controller default 3 (bidirectional): not recovered, UNSUP counted, the router is dropped */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.po.host_spec_version = 0x30;
	o.po.tmu_default_mode = 3;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(w.p->tmu_unsup == 1 && w.e->lost == 1 && w.e->last_error == OBCM_POL_ERR_UNSUP);
	world_done(&w);

	/* tmu_disable flag only matters when the parent is not v2 */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.po.tmu_disable = 1;
	world_init(&w, &o);
	CHECK(obcm_policy_tmu_required_mode(w.p, 0) == 0);      /* host: no TMU */
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(obcm_policy_tmu_required_mode(w.p, 1) == 4);      /* v2 parent wins (macOS order) */
	world_done(&w);
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.po.tmu_disable = 1;
	o.po.host_spec_version = 0x30;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(obcm_policy_tmu_required_mode(w.p, 1) == 0);
	world_done(&w);

	/* a v1 router (CS_4 version 0x30) below a v2 parent: enhanced uni-directional TMU is a v2 feature, TMU stays off, no write, the router lives */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	world_init(&w, &o);
	w.sim->r[w.ts5].cs[4] = 0x30000000u;
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	keep_tmu(&w.rec);
	CHECK(!w.e->rt[1].v2 && obcm_policy_tmu_required_mode(w.p, 1) == 0 && w.p->tmu_mode[1] == 0 && w.e->lost == 0 && w.rec.n == 0);
	world_done(&w);

	/* no router TMU capability: TMU left off, counted, no write, the router stays */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.no_ts5_tmu = 1;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	keep_tmu(&w.rec);
	CHECK(w.rec.n == 0 && w.p->tmu_nocap == 1 && w.e->lost == 0 && w.p->tmu_mode[1] == 0);
	world_done(&w);
}

/* ================= CLx ================= */

#define CLXSET(old, s) (((old) & ~0x1c00u) | ((uint32_t)(s) << 10))

static void test_clx_gen3(void)
{
	struct world w;
	struct wopt o;
	uint32_t oh, ot, nt;

	/* Gen3, bonded, both ends support 7, controller 7, options 0 (Gen2/3 pruning leaves 7; cur 0 -> one call).
	 *  1. PMS: set bit 30 (0x40000000) on child1 = TS5 adapter 1 (route 1), cleared on parent1 = host adapter 1: it is
	 *     already clear, no write.
	 *  2. one set-link: parent1 (host adapter 1, route 0) then child1, bits 12:10 = 7 -> | 0x1c00. */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.hold_clx = 1;
	world_init(&w, &o);
	world_run(&w, &o);
	oh = *lcs1(w.sim, w.host, 1);
	ot = *lcs1(w.sim, w.ts5, 1);
	CHECK(((oh >> 20) & 0x3f) == 2 && ((ot >> 20) & 0x3f) == 2);       /* bonded */
	CHECK(obcm_policy_clx_update(w.p, 1) == TB_OK);
	nt = ot | 0x40000000u;
	{
		const struct gw g[] = {
			W1(1, 1, 1, LCS1, nt),
			W1(0, 1, 1, LCS1, oh | 0x1c00u),
			W1(1, 1, 1, LCS1, nt | 0x1c00u),
		};
		EXPECT(&w, g);
	}
	CHECK(w.p->clx_en[1] == 7 && w.p->clx_off[1] == 0);
	/* steady state: a second pass writes nothing */
	rec_reset(&w.rec);
	CHECK(obcm_policy_clx_update(w.p, 1) == TB_OK);
	CHECK(nwrites(&w.rec) == 0);
	/* enable = 0: allow false, result 0: parent then child cleared (cur 7, Gen3: one call) */
	rec_reset(&w.rec);
	CHECK(obcm_policy_clx_update(w.p, 0) == TB_OK);
	{
		const struct gw g[] = {
			W1(0, 1, 1, LCS1, oh & ~0x1c00u),
			W1(1, 1, 1, LCS1, nt & ~0x1c00u),
		};
		EXPECT(&w, g);
	}
	world_done(&w);
}

static void test_clx_default_on(void)
{
	struct world w;
	struct wopt o;

	/* the owner's constraint: CLx is ON after a plain enumeration with default options (done hook) */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(((*lcs1(w.sim, w.host, 1) >> 10) & 7) == 7 && ((*lcs1(w.sim, w.ts5, 1) >> 10) & 7) == 7);
	CHECK(w.p->clx_runs == 1);
	/* the opt-in off switch really turns it off */
	world_done(&w);
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.po.no_clx = 1;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(((*lcs1(w.sim, w.host, 1) >> 10) & 7) == 0 && w.p->clx_runs == 0);
	world_done(&w);
}

static void test_clx_gen4(void)
{
	struct world w;
	struct wopt o;
	uint32_t oh, ot, nt;

	/* Gen4 (speed code 2), TS5 revision 0x85: result 7 (CL0s present); cur 0 and CL0s newly needed -> first the
	 * link gets CL0s only (1 << 10 = 0x400), then the full set (7 << 10 = 0x1c00): PMS, then 2 x 2 writes. */
	wopt_default(&o, OBCM_LANE_SPEED_GEN4);
	o.hold_clx = 1;
	world_init(&w, &o);
	world_run(&w, &o);
	oh = *lcs1(w.sim, w.host, 1);
	ot = *lcs1(w.sim, w.ts5, 1);
	CHECK(obcm_policy_clx_update(w.p, 1) == TB_OK);
	nt = ot | 0x40000000u;
	{
		const struct gw g[] = {
			W1(1, 1, 1, LCS1, nt),
			W1(0, 1, 1, LCS1, CLXSET(oh, 1)),
			W1(1, 1, 1, LCS1, CLXSET(nt, 1)),
			W1(0, 1, 1, LCS1, CLXSET(oh, 7)),
			W1(1, 1, 1, LCS1, CLXSET(nt, 7)),
		};
		EXPECT(&w, g);
	}
	/* exit-time numbers: retimer count 0 -> 0x47 / 0x3b / 0x95 = 71 / 59 / 149, stored, nothing written for them */
	CHECK(w.p->clx_exit_us[1][0] == 71 && w.p->clx_exit_us[1][1] == 59 && w.p->clx_exit_us[1][2] == 149);
	/* with two retimers x = 20: 91 / 79 / 169 */
	w.p->retimers[1] = 2;
	rec_reset(&w.rec);
	CHECK(obcm_policy_clx_update(w.p, 1) == TB_OK);
	CHECK(nwrites(&w.rec) == 0);
	CHECK(w.p->clx_exit_us[1][0] == 91 && w.p->clx_exit_us[1][1] == 79 && w.p->clx_exit_us[1][2] == 169);
	world_done(&w);
}

static void test_clx_jhl9580(void)
{
	struct world w;
	struct wopt o;

	/* revision 0x84 < 0x85 at Gen4: JHL9580 rule -> supported 0 on the TS5 side -> result 0: only the PMS write */
	wopt_default(&o, OBCM_LANE_SPEED_GEN4);
	o.ts5_rev = 0x84;
	o.hold_clx = 1;
	world_init(&w, &o);
	world_run(&w, &o);
	CHECK(w.e->rt[1].jhl9580 == 1);
	CHECK(obcm_policy_clx_update(w.p, 1) == TB_OK);
	CHECK(nwrites(&w.rec) == 1 && (*lcs1(w.sim, w.ts5, 1) & 0x40000000u) && ((*lcs1(w.sim, w.ts5, 1) >> 10) & 7) == 0);
	CHECK(w.p->clx_en[1] == 0);
	world_done(&w);

	/* option bit 6 switches the rule off: CLx comes up */
	wopt_default(&o, OBCM_LANE_SPEED_GEN4);
	o.ts5_rev = 0x84;
	o.hold_clx = 1;
	o.po.clx_options = 1u << 6;
	world_init(&w, &o);
	world_run(&w, &o);
	CHECK(obcm_policy_clx_update(w.p, 1) == TB_OK);
	CHECK(w.p->clx_en[1] == 7);
	world_done(&w);

	/* the rule is Gen4 only: revision 0x84 at Gen3 keeps CLx */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.ts5_rev = 0x84;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(w.p->clx_en[1] == 7);
	world_done(&w);
}

static void test_clx_pruning_and_options(void)
{
	struct world w;
	struct wopt o;
	unsigned st;

	/* Gen4: CL1 / CL2 need CL0s. Remove CL0s support on the TS5 lane (LANE_ADP_CS_0 bits 28:26 = 6): common 6 -> result 0 */
	wopt_default(&o, OBCM_LANE_SPEED_GEN4);
	world_init(&w, &o);
	w.sim->r[w.ts5].ad[1].cs[LCAP] = (w.sim->r[w.ts5].ad[1].cs[LCAP] & ~(7u << 26)) | 6u << 26;
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(w.p->clx_en[1] == 0);
	CHECK(obcm_policy_clx_supported(w.p, 1, 1, &st) == TB_OK && st == 6);
	world_done(&w);

	/* Gen3: CL1 without CL0s is pruned (6 -> 0 by the two rules); with option bit 4 the unpruned 6 is used */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	world_init(&w, &o);
	w.sim->r[w.ts5].ad[1].cs[LCAP] = (w.sim->r[w.ts5].ad[1].cs[LCAP] & ~(7u << 26)) | 6u << 26;
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(w.p->clx_en[1] == 0);
	world_done(&w);
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.po.clx_options = 1u << 4;
	world_init(&w, &o);
	w.sim->r[w.ts5].ad[1].cs[LCAP] = (w.sim->r[w.ts5].ad[1].cs[LCAP] & ~(7u << 26)) | 6u << 26;
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(w.p->clx_en[1] == 6);
	world_done(&w);

	/* Gen3: CL2 without CL1 (support 5 = CL0s + CL2): (5 & 3) = 1 not pruned; (5 & 6) = 4 -> clears bits 2:1 -> 1 */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	world_init(&w, &o);
	w.sim->r[w.ts5].ad[1].cs[LCAP] = (w.sim->r[w.ts5].ad[1].cs[LCAP] & ~(7u << 26)) | 5u << 26;
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(w.p->clx_en[1] == 1);
	world_done(&w);

	/* Gen2: the host (ACIO delegate) hook drops CL0s and, without option bit 4, CL1 / CL2: host support 0 -> result 0 */
	wopt_default(&o, OBCM_LANE_SPEED_GEN2);
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(w.p->clx_en[1] == 0);
	CHECK(obcm_policy_clx_supported(w.p, 0, 1, &st) == TB_OK && st == 0);
	world_done(&w);
	/* with bit 4 the host keeps 6, the TS5 7 -> common 6; Gen2 pruning is skipped by bit 4 -> 6 */
	wopt_default(&o, OBCM_LANE_SPEED_GEN2);
	o.po.clx_options = 1u << 4;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(w.p->clx_en[1] == 6);
	world_done(&w);

	/* force-all (bit 0) returns the controller value 7 even if the ports support less */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.po.clx_options = 1u << 0;
	world_init(&w, &o);
	w.sim->r[w.ts5].ad[1].cs[LCAP] &= ~(7u << 26);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(w.p->clx_en[1] == 7);
	world_done(&w);

	/* controller supported = 0 -> result 0 */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.po.clx_supported = 0;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(w.p->clx_en[1] == 0 && ((*lcs1(w.sim, w.host, 1) >> 10) & 7) == 0);
	world_done(&w);

	/* port support bits: PORT_CS_18 bits 10:9 = 0x600 (both) -> 0; missing bit 23 on a v2 port -> 0 */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	world_init(&w, &o);
	w.sim->r[w.ts5].ad[1].cs[PCS18] = 0x600u | 1u << 23;
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(w.p->clx_en[1] == 0);
	world_done(&w);
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	world_init(&w, &o);
	w.sim->r[w.ts5].ad[1].cs[PCS18] = 1u << 10;
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(w.p->clx_en[1] == 0);
	world_done(&w);
}

static void test_clx_objection(void)
{
	struct world w;
	struct wopt o;

	/* SW objection CL1 (2): both ports lose CL1: 7 & ~2 = 5 each, common 5; Gen3 pruning: (5 & 6) == 4 -> 5 & ~6 = 1 */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.hold_clx = 1;
	world_init(&w, &o);
	world_run(&w, &o);
	obcm_policy_set_objection(w.p, 1, OBCM_CLX_CL1);
	CHECK(obcm_policy_clx_update(w.p, 1) == TB_OK);
	CHECK(w.p->fsw_obj == 2 && w.p->clx_en[1] == 1);
	obcm_policy_set_objection(w.p, 1, 0);
	CHECK(obcm_policy_clx_update(w.p, 1) == TB_OK);
	CHECK(w.p->clx_en[1] == 7);
	world_done(&w);
}

static void test_clx_single_lane_and_gate(void)
{
	struct world w;
	struct wopt o;

	/* TS5 -> XDR link is single-lane (no DROM roles): CLx refused on it, TS5 link gets 7 */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.with_xdr = 1;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(w.e->nrt == 3 && w.p->clx_en[1] == 7);
	CHECK(w.p->clx_off[2] == 1 && w.p->clx_en[2] == 0 && ((*lcs1(w.sim, w.xdr, 1) >> 10) & 7) == 0);
	/* now pretend the XDR link is two lanes wide (sim poke): the parent link has CLx, so the child link gets 7 */
	*lcs1(w.sim, w.xdr, 1) = (*lcs1(w.sim, w.xdr, 1) & ~0x3f00000u) | 2u << 20;
	CHECK(obcm_policy_clx_update(w.p, 1) == TB_OK);
	CHECK(w.p->clx_off[2] == 0 && w.p->clx_en[2] == 7);
	/* parent first: with the TS5 upstream link at CLx 0 (support removed) the XDR link must get 0 although it could do 7 */
	w.sim->r[w.ts5].ad[1].cs[PCS18] = 0;
	CHECK(obcm_policy_clx_update(w.p, 1) == TB_OK);
	CHECK(w.p->clx_en[1] == 0 && w.p->clx_en[2] == 0 && w.p->clx_off[2] == 1);
	CHECK(((*lcs1(w.sim, w.xdr, 1) >> 10) & 7) == 0);
	world_done(&w);
}

static void test_clx_asym_option(void)
{
	struct world w;
	struct wopt o;

	/* Type7 rule: a link whose last negotiated width is 4 or 8 loses CLx only with option bit 5 */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.po.clx_options = 1u << 5;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(w.p->clx_en[1] == 7);
	w.e->rt[1].ad[1].last_width = 8;
	CHECK(obcm_policy_clx_update(w.p, 1) == TB_OK);
	CHECK(w.p->clx_en[1] == 0);
	world_done(&w);
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	w.e->rt[1].ad[1].last_width = 8;
	CHECK(obcm_policy_clx_update(w.p, 1) == TB_OK);
	CHECK(w.p->clx_en[1] == 7);
	world_done(&w);
}

/* ================= asymmetric link ================= */

static struct cable_state asym_cable(void)
{
	struct cable_state cs;

	memset(&cs, 0, sizeof(cs));
	cs.connected = 1; cs.cable_speed = 3; cs.cio_generation = 3; cs.asymmetric = 1;
	return cs;
}

static void test_asym_up_down(void)
{
	struct world w;
	struct wopt o;
	struct cable_state cs = asym_cable();
	uint32_t oh, ot, ph, pt, p19t, p19h;
	int wrote = 9;

	/* Gen4 TS5 (rev 0x85), CLx up (7). The cable word is disabled: the hook only records the cable asymmetric flag. */
	wopt_default(&o, OBCM_LANE_SPEED_GEN4);
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(obcm_policy_cable_update(w.p, &cs, &wrote) == TB_OK && wrote == 0 && w.p->cable_asym == 1);
	CHECK(obcm_policy_asym_capable(w.p, 1) == 1);
	CHECK(w.p->clx_en[1] == 7);
	{
		uint32_t mx, hw = obcm_policy_hw_bw(w.p, 1, &mx);

		CHECK(hw == 80000 && mx == 120000);           /* Gen4 40 Gb/s x 2 lanes; x3 possible */
	}
	/* at the threshold (45000 = 450 x 100 Mb/s) nothing happens, strictly above does */
	rec_reset(&w.rec);
	CHECK(obcm_policy_bw_change(w.p, 1, 0, 45000) == TB_OK);
	CHECK(nwrites(&w.rec) == 0 && w.p->asym_mode[1] == 0 && w.p->req_ufp[1] == 45000);
	oh = *lcs1(w.sim, w.host, 1);
	ot = *lcs1(w.sim, w.ts5, 1);
	p19t = w.sim->r[w.ts5].ad[1].cs[PCS19];       /* PORT_CS_19 keeps its other bits (PC bit 3, Gen4 recovery bit 31) */
	p19h = w.sim->r[w.host].ad[1].cs[PCS19];
	CHECK(oh & 0x1c00u && ot & 0x1c00u && (p19t & 0x01000000u) == 0);
	/* sym -> asym mode 2 (host -> device x3 = the display direction), golden list from (hand derivation):
	 *  step 0 CLx objection 7: Gen4, cur 7 has CL0s, result 0 lacks it -> first CL0s only (bits 12:10 = 1), then 0:
	 *         host a1 (route 0) | TS5 a1 (route 1) for each value
	 *  steps 2: CL0 polls (reads only)
	 *  step 3 DFP = host adapter 1: LANE_ADP_CS_1 bits 7:6 = 0x40 (mode 2 -> TX)
	 *  step 4 UFP = TS5 adapter 1: bits 7:6 = 0x80
	 *  step 5 START_ASYM (bit 24 = 0x01000000) on the UFP (mode 2): PORT_CS_19 = USB4 cap 0x10 + 0x13 = 0x23 of TS5 adapter 1
	 *  after the transition the objection is lifted: CLx 7 again with the Gen4 order (CL0s first, then 7).
	 * The sim widths after START_ASYM (GUESS emulation): UFP 8, DFP 4. */
	rec_reset(&w.rec);
	CHECK(obcm_policy_bw_change(w.p, 1, 0, 1000) == TB_OK);
	CHECK(w.p->asym_mode[1] == OBCM_ASYM_TX3 && w.p->asym_done == 1 && w.p->busy == 0);
	pt = *lcs1(w.sim, w.ts5, 1);
	ph = *lcs1(w.sim, w.host, 1);
	{
		uint32_t h0 = CLXSET(oh, 0), t0 = CLXSET(ot, 0);
		uint32_t hA = (h0 & ~0xc0u) | 0x40u, tA = (t0 & ~0xc0u) | 0x80u;
		const struct gw g[] = {
			W1(0, 1, 1, LCS1, CLXSET(oh, 1)),
			W1(1, 1, 1, LCS1, CLXSET(ot, 1)),
			W1(0, 1, 1, LCS1, h0),
			W1(1, 1, 1, LCS1, t0),
			W1(0, 1, 1, LCS1, hA),
			W1(1, 1, 1, LCS1, tA),
			W1(1, 1, 1, PCS19, p19t | 0x01000000u),
			W1(0, 1, 1, LCS1, CLXSET(hA, 1)),
			W1(1, 1, 1, LCS1, CLXSET(tA, 1)),
			W1(0, 1, 1, LCS1, CLXSET(hA, 7)),
			W1(1, 1, 1, LCS1, CLXSET(tA, 7)),
		};
		/* the width bits are read-only in the sim: the written value keeps the sim's current width field, so the
		 * golden values carry the widths the emulation set (UFP 8, DFP 4) in bits 25:20 */
		struct gw gg[NG(g)];
		unsigned i;

		memcpy(gg, g, sizeof(g));
		for (i = 4; i < NG(g); i++) {
			uint32_t wd = (gg[i].lo == 1) ? 8u : 4u;

			if (i == 6)
				continue;
			gg[i].d[0] = (gg[i].d[0] & ~0x3f00000u) | wd << 20;
		}
		/* write 5 / 6 (the bits 7:6 writes) happen before the sim changes the widths: they carry the old widths (2) */
		gg[4].d[0] = (gg[4].d[0] & ~0x3f00000u) | (oh & 0x3f00000u);
		gg[5].d[0] = (gg[5].d[0] & ~0x3f00000u) | (ot & 0x3f00000u);
		EXPECT(&w, gg);
	}
	CHECK(((pt >> 20) & 0x3f) == 8 && ((ph >> 20) & 0x3f) == 4 && ((pt >> 6) & 3) == 2 && ((ph >> 6) & 3) == 1);
	CHECK(w.e->rt[1].ad[1].last_width == 8 && w.e->rt[0].ad[1].last_width == 4);
	CHECK(w.p->clx_en[1] == 7);                      /* CLx is back after the transition (option bit 5 clear) */
	CHECK(w.p->sw_obj[1] == 0 && w.p->sw_obj[0] == 0 && w.be.delays == 0);   /* the sim answered at once: no waiting */
	{
		uint32_t mx, hw = obcm_policy_hw_bw(w.p, 1, &mx);

		CHECK(hw == 120000 && mx == 120000);
	}
	/* already asymmetric and still above: nothing */
	rec_reset(&w.rec);
	CHECK(obcm_policy_bw_change(w.p, 1, 0, 100) == TB_OK);
	CHECK(nwrites(&w.rec) == 0 && w.p->asym_mode[1] == OBCM_ASYM_TX3);
	/* asym -> sym: required <= threshold. Hand list: objection (CLx 7 -> 1 -> 0, 4 writes), DFP bits 7:6 = 0
	 * (host a1), UFP bits 7:6 = 0 (TS5 a1), START_ASYM on the DFP (current mode is 2, not 1): host a1 PORT_CS_19 = 0x01000000,
	 * then CLx back (1, then 7: 4 writes). */
	rec_reset(&w.rec);
	CHECK(obcm_policy_bw_change(w.p, 1, 0, -1000 - 100 - 45000) == TB_OK);
	CHECK(w.p->asym_mode[1] == OBCM_ASYM_SYM && w.p->req_ufp[1] == 0);
	CHECK(nwrites(&w.rec) == 11);
	{
		struct op ws[16];
		unsigned n = collect_writes(&w.rec, ws, 16);

		CHECK(n == 11);
		/* writes 4 and 5 (index 4, 5) clear bits 7:6; write index 6 is START_ASYM on the host adapter (route 0) */
		CHECK(ws[4].lo == 0 && ws[4].adp == 1 && ws[4].off == LCS1 && (ws[4].d[0] & 0xc0u) == 0);
		CHECK(ws[5].lo == 1 && ws[5].adp == 1 && ws[5].off == LCS1 && (ws[5].d[0] & 0xc0u) == 0);
		CHECK(ws[6].lo == 0 && ws[6].space == 1 && ws[6].adp == 1 && ws[6].off == PCS19 && ws[6].d[0] == (p19h | 0x01000000u));
		CHECK(((ws[0].d[0] >> 10) & 7) == 1 && ((ws[2].d[0] >> 10) & 7) == 0);
	}
	CHECK(((*lcs1(w.sim, w.ts5, 1) >> 20) & 0x3f) == 2 && ((*lcs1(w.sim, w.host, 1) >> 20) & 0x3f) == 2);
	CHECK(w.e->rt[1].ad[1].last_width == 2 && w.p->clx_en[1] == 7);
	world_done(&w);
}

static void test_asym_gates(void)
{
	struct world w;
	struct wopt o;
	struct cable_state cs = asym_cable();

	/* cable not asymmetric: nothing happens, bandwidth counted */
	wopt_default(&o, OBCM_LANE_SPEED_GEN4);
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	rec_reset(&w.rec);
	CHECK(obcm_policy_bw_change(w.p, 1, 0, 60000) == TB_OK);
	CHECK(nwrites(&w.rec) == 0 && w.p->asym_mode[1] == 0 && w.p->req_ufp[1] == 60000);
	CHECK(obcm_policy_asym_set(w.p, 1, OBCM_ASYM_TX3) == OBCM_POL_ERR_UNSUP);
	/* the opposite direction (DFP counter) picks mode 1 when the cable allows */
	CHECK(obcm_policy_cable_update(w.p, &cs, NULL) == TB_OK);
	CHECK(obcm_policy_bw_change(w.p, 1, 0, -60000) == TB_OK);
	CHECK(obcm_policy_bw_change(w.p, 1, 1, 50000) == TB_OK);
	CHECK(w.p->asym_mode[1] == OBCM_ASYM_RX3);
	CHECK(((*lcs1(w.sim, w.ts5, 1) >> 20) & 0x3f) == 4 && ((*lcs1(w.sim, w.host, 1) >> 20) & 0x3f) == 8);
	/* release below the threshold: back to symmetric; START_ASYM on the UFP now (current mode 1) */
	rec_reset(&w.rec);
	CHECK(obcm_policy_bw_change(w.p, 1, 1, -50000) == TB_OK);
	CHECK(w.p->asym_mode[1] == 0);
	{
		struct op ws[16];
		unsigned n = collect_writes(&w.rec, ws, 16);

		CHECK(n == 11 && ws[6].lo == 1 && ws[6].adp == 1 && ws[6].off == PCS19 && (ws[6].d[0] & 0x01000000u));
	}
	/* the policy off switch */
	world_done(&w);
	wopt_default(&o, OBCM_LANE_SPEED_GEN4);
	o.po.no_asym = 1;
	o.cable_asym = 1;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	rec_reset(&w.rec);
	CHECK(obcm_policy_bw_change(w.p, 1, 0, 90000) == TB_OK && nwrites(&w.rec) == 0);
	world_done(&w);
	/* a custom threshold */
	wopt_default(&o, OBCM_LANE_SPEED_GEN4);
	o.po.asym_threshold_100mbps = 100;
	o.cable_asym = 1;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(obcm_policy_bw_change(w.p, 1, 0, 10001) == TB_OK && w.p->asym_mode[1] == OBCM_ASYM_TX3);
	world_done(&w);
}

static void test_asym_failures(void)
{
	struct world w;
	struct wopt o;

	/* START_ASYM never clears: the transition FAILS (macOS would go on), the mode stays
	 * symmetric, the objection is lifted again, CLx is back, the wait is bounded (200 polls x 10 ms) */
	wopt_default(&o, OBCM_LANE_SPEED_GEN4);
	o.cable_asym = 1;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	w.rec.asym_hang = 1;
	w.be.delays = 0; w.be.delay_us = 0;
	CHECK(obcm_policy_bw_change(w.p, 1, 0, 50000) == TB_ERR_TIMEOUT);
	CHECK(w.p->asym_mode[1] == 0 && w.p->busy == 0 && w.p->sw_obj[1] == 0 && w.p->fsw_obj == 0 && w.p->clx_en[1] == 7);
	CHECK(w.be.delays == 199 && w.be.delay_us == 199u * 10000u);
	world_done(&w);

	/* widths do not change: OBCM_POL_ERR_WIDTH after the bounded width poll */
	wopt_default(&o, OBCM_LANE_SPEED_GEN4);
	o.cable_asym = 1;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	w.rec.width_stuck = 1;
	CHECK(obcm_policy_bw_change(w.p, 1, 0, 50000) == OBCM_POL_ERR_WIDTH);
	CHECK(w.p->asym_mode[1] == 0 && w.p->busy == 0);
	world_done(&w);

	/* a link that is not in CL0 (state 3 = CL1 forced in the sim, objection cannot clear it): the CL0 poll times out
	 * (1000 us x 200) before any width register is written */
	wopt_default(&o, OBCM_LANE_SPEED_GEN4);
	o.cable_asym = 1;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	*lcs1(w.sim, w.ts5, 1) = (*lcs1(w.sim, w.ts5, 1) & ~(0xfu << 26)) | 3u << 26;
	{
		uint32_t before = *lcs1(w.sim, w.host, 1) & 0xc0u;

		w.be.delays = 0; w.be.delay_us = 0;
		CHECK(obcm_policy_bw_change(w.p, 1, 0, 50000) == TB_ERR_TIMEOUT);
		CHECK((*lcs1(w.sim, w.host, 1) & 0xc0u) == before && (*lcs1(w.sim, w.ts5, 1) & 0xc0u) == 0);
		CHECK(w.be.delays == 199 && w.be.delay_us == 199u * 1000u);
	}
	world_done(&w);

	/* with option bit 5 the link ends asymmetric with CLx 0 */
	wopt_default(&o, OBCM_LANE_SPEED_GEN4);
	o.cable_asym = 1;
	o.po.clx_options = 1u << 5;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(obcm_policy_bw_change(w.p, 1, 0, 50000) == TB_OK);
	CHECK(w.p->asym_mode[1] == OBCM_ASYM_TX3 && w.p->clx_en[1] == 0);
	world_done(&w);

	/* bad arguments */
	wopt_default(&o, OBCM_LANE_SPEED_GEN4);
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	CHECK(obcm_policy_asym_set(w.p, 0, 2) == TB_ERR_INVAL && obcm_policy_asym_set(w.p, 1, 3) == TB_ERR_INVAL);
	CHECK(obcm_policy_bw_change(w.p, 0, 0, 1) == TB_ERR_INVAL && obcm_policy_bw_change(w.p, 9, 0, 1) == TB_ERR_INVAL);
	world_done(&w);
}

/* ================= cable word ================= */

static void test_cable_word(void)
{
	struct world w;
	struct wopt o;
	struct cable_state cs = asym_cable();
	int wrote;
	unsigned i, bad = 0;

	/* VSE (id 5, vsec 0) on the host router at router dword 0x20; word index 0x21. Word, hand derivation:
	 * connected 1, speed 3 -> bit 4 (0x10), cio generation 3 is not in {1,2}, asymmetric -> bit 12 (0x1000) = 0x1011 */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.po.cable_word_enable = 1;
	world_init(&w, &o);
	fabsim_add_router_cap(w.sim, w.host, 5, 0x20);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	rec_reset(&w.rec);
	wrote = 0;
	CHECK(obcm_policy_cable_update(w.p, &cs, &wrote) == TB_OK && wrote == 1);
	{
		const struct gw g[] = { W1(0, 2, 0, 0x21, 0x1011u) };

		EXPECT(&w, g);
	}
	CHECK(w.e->rt[0].vse_cap == 0x20);
	/* same word again: read-back equal, no write */
	rec_reset(&w.rec);
	CHECK(obcm_policy_cable_update(w.p, &cs, &wrote) == TB_OK && wrote == 0 && nwrites(&w.rec) == 0);
	/* unplug: word 0 */
	{
		struct cable_state un;

		memset(&un, 0, sizeof(un));
		CHECK(obcm_policy_cable_update(w.p, &un, &wrote) == TB_OK && wrote == 1 && w.p->cable_asym == 0);
		CHECK(w.sim->r[w.host].cs[0x21] == 0);
	}
	/* VSE + 0x15 (0x35) is never written, over the whole life of the world */
	for (i = 0; i < w.rec.n; i++)
		if (w.rec.log[i].w && w.rec.log[i].space == 2 && w.rec.log[i].off == 0x35)
			bad++;
	CHECK(bad == 0);
	world_done(&w);

	/* cfg bit 12 skips the write; the asymmetric flag is still recorded */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.po.cable_word_enable = 1;
	o.po.cable_cfg = CW_CFG_SKIP_WRITE;
	world_init(&w, &o);
	fabsim_add_router_cap(w.sim, w.host, 5, 0x20);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	rec_reset(&w.rec);
	CHECK(obcm_policy_cable_update(w.p, &cs, &wrote) == TB_OK && wrote == 0 && nwrites(&w.rec) == 0 && w.p->cable_asym == 1);
	world_done(&w);

	/* disabled (the default): no access to the router at all */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	world_init(&w, &o);
	fabsim_add_router_cap(w.sim, w.host, 5, 0x20);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	rec_reset(&w.rec);
	CHECK(obcm_policy_cable_update(w.p, &cs, &wrote) == TB_OK && wrote == 0 && w.rec.n == 0 && w.p->cable_asym == 1);
	world_done(&w);

	/* enabled but the host has no VSE: nothing written */
	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.po.cable_word_enable = 1;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	rec_reset(&w.rec);
	CHECK(obcm_policy_cable_update(w.p, &cs, &wrote) == TB_OK && wrote == 0 && nwrites(&w.rec) == 0);
	world_done(&w);
}

/* ================= DP bandwidth allocation ================= */

#define DPB 0x20u     /* GUESS: DP block base inside the DP-IN adapter space (UNKNOWN) */
#define DPA 5u        /* host adapter 5 = DP-IN (ADT portmap 0xe0101) */

static struct obcm_dpbw_params dp_params(struct world *w)
{
	struct obcm_dpbw_params par;

	(void)w;
	memset(&par, 0, sizeof(par));
	par.router = 0; par.adapter = DPA; par.dev_router = 1; par.base = DPB;
	par.cm_id = 3; par.gran_code = 2; par.max_rate = 3; par.max_lanes = 4; par.avail_mbps = 40000;
	return par;
}

static void dp_world(struct world *w, struct wopt *o)
{
	wopt_default(o, OBCM_LANE_SPEED_GEN4);
	o->cable_asym = 1;
	world_init(w, o);
	CHECK(obcm_enum_run(w->e, &w->hs) == TB_OK);
	w->rec.dp_adp = DPA;
	w->rec.dp_base = DPB;
	w->sim->r[w->host].ad[DPA].cs[DPB + 4] = 1u << 28;
	w->sim->r[w->host].ad[DPA].cs[DPB + 5] = 1u << 28;
	w->sim->r[w->host].ad[DPA].cs[DPB + 2] = 0x400;          /* a stale CM Ack */
	w->sim->r[w->host].ad[DPA].cs[DPB + 6] = 0x05000000u;    /* stale allocated BW */
	rec_reset(&w->rec);
}

static void test_dpbw(void)
{
	struct world w;
	struct wopt o;
	struct obcm_dpbw_params par;
	unsigned id = 99;
	uint32_t *cs2, *cs8;

	/* open: hand derivation (field positions), initial CS_2 = 0x400:
	 *  CM_ID 3 << 16 | CMMS 1 << 20 = 0x130000        -> 0x00130400
	 *  NRD rate 3 << 7 = 0x180, lanes 4 = 0x4          -> 0x00130584
	 *  granularity 2 << 11 = 0x1000, estimated 40000 Mb/s / 1000 = 40 -> 40 << 24 = 0x28000000 -> 0x28131584
	 *  DP_STATUS allocated cleared: 0x05000000 -> 0
	 *  CM Ack cleared: -> 0x28131184 */
	dp_world(&w, &o);
	par = dp_params(&w);
	CHECK(obcm_policy_dpbw_open(w.p, &par, &id) == TB_OK && id == 0);
	{
		const struct gw g[] = {
			W1(0, 1, DPA, DPB + 2, 0x00130400u),
			W1(0, 1, DPA, DPB + 2, 0x00130584u),
			W1(0, 1, DPA, DPB + 2, 0x28131584u),
			W1(0, 1, DPA, DPB + 6, 0x00000000u),
			W1(0, 1, DPA, DPB + 2, 0x28131184u),
		};
		EXPECT(&w, g);
	}
	cs2 = &w.sim->r[w.host].ad[DPA].cs[DPB + 2];
	cs8 = &w.sim->r[w.host].ad[DPA].cs[DPB + 8];
	CHECK(w.p->dp[0].est_units == 40);

	/* spurious call: nothing pending */
	rec_reset(&w.rec);
	CHECK(obcm_policy_dpbw_service(w.p, id) == TB_OK && nwrites(&w.rec) == 0);

	/* DPTX requests 12 units: fits. writes: DP_STATUS = 12 << 24 = 0x0c000000, CM Ack set 0x28131584, (sim drops DR),
	 * CM Ack cleared 0x28131184 */
	*cs8 = 1u << 31 | 12u;
	rec_reset(&w.rec);
	CHECK(obcm_policy_dpbw_service(w.p, id) == TB_OK);
	{
		const struct gw g[] = {
			W1(0, 1, DPA, DPB + 6, 0x0c000000u),
			W1(0, 1, DPA, DPB + 2, 0x28131584u),
			W1(0, 1, DPA, DPB + 2, 0x28131184u),
		};
		EXPECT(&w, g);
	}
	CHECK(*cs2 == 0x28131184u && !(*cs8 & (1u << 31)));
	CHECK(w.p->dp[0].granted == 1 && w.p->dp[0].alloc_units == 12 && w.p->req_ufp[1] == 12000 && w.p->asym_mode[1] == 0);

	/* 60 units > estimated 40: refused, acknowledged without a DP_STATUS write; counters untouched */
	*cs8 = 1u << 31 | 60u;
	rec_reset(&w.rec);
	CHECK(obcm_policy_dpbw_service(w.p, id) == TB_OK);
	{
		const struct gw g[] = {
			W1(0, 1, DPA, DPB + 2, 0x28131584u),
			W1(0, 1, DPA, DPB + 2, 0x28131184u),
		};
		EXPECT(&w, g);
	}
	CHECK(w.p->dp[0].denied == 1 && w.p->dp[0].alloc_units == 12 && w.p->req_ufp[1] == 12000);

	/* stale CM Ack present at request time: cleared first (the macOS "already set" workaround) */
	*cs2 |= 0x400;
	*cs8 = 1u << 31 | 12u;
	rec_reset(&w.rec);
	CHECK(obcm_policy_dpbw_service(w.p, id) == TB_OK);
	CHECK(w.p->dp[0].workaround == 1 && nwrites(&w.rec) == 3);
	{
		struct op ws[8];

		collect_writes(&w.rec, ws, 8);
		CHECK(ws[0].off == DPB + 2 && ws[0].d[0] == 0x28131184u);        /* the clear comes first */
	}
	CHECK(w.p->req_ufp[1] == 12000);       /* same value again: no change */

	/* a bigger estimate (link got faster): 300000 Mb/s clamps to 255 units, written with the granularity */
	rec_reset(&w.rec);
	CHECK(obcm_policy_dpbw_estimate(w.p, id, 300000) == TB_OK);
	{
		const struct gw g[] = { W1(0, 1, DPA, DPB + 2, 0xff131184u) };

		EXPECT(&w, g);
	}
	/* 46 units: total 46000 Mb/s > 45000 -> the asymmetric transition follows the grant */
	*cs8 = 1u << 31 | 46u;
	CHECK(obcm_policy_dpbw_service(w.p, id) == TB_OK);
	CHECK(w.p->req_ufp[1] == 46000 && w.p->asym_mode[1] == OBCM_ASYM_TX3);
	/* release: units 0 -> DP_STATUS 0, counter 0, back to symmetric */
	*cs8 = 1u << 31 | 0u;
	CHECK(obcm_policy_dpbw_service(w.p, id) == TB_OK);
	CHECK(w.p->req_ufp[1] == 0 && w.p->asym_mode[1] == 0);
	/* close with an allocation outstanding gives it back */
	*cs8 = 1u << 31 | 10u;
	CHECK(obcm_policy_dpbw_service(w.p, id) == TB_OK && w.p->req_ufp[1] == 10000);
	CHECK(obcm_policy_dpbw_close(w.p, id) == TB_OK && w.p->req_ufp[1] == 0 && !w.p->dp[0].used);
	CHECK(obcm_policy_dpbw_service(w.p, id) == TB_ERR_INVAL);
	world_done(&w);

	/* the DPTX never drops its request: bounded wait, the CM Ack is still cleared, the call fails */
	dp_world(&w, &o);
	par = dp_params(&w);
	CHECK(obcm_policy_dpbw_open(w.p, &par, &id) == TB_OK);
	w.rec.dp_adp = 0;                          /* the emulation does not clear DR */
	w.sim->r[w.host].ad[DPA].cs[DPB + 8] = 1u << 31 | 5u;
	w.be.delays = 0;
	CHECK(obcm_policy_dpbw_service(w.p, id) == TB_ERR_TIMEOUT);
	CHECK(w.be.delays == OBCM_DPBW_ACK_POLL_TRIES - 1 && !(w.sim->r[w.host].ad[DPA].cs[DPB + 2] & 0x400));
	world_done(&w);

	/* caps without BW mode: nothing written, UNSUP */
	dp_world(&w, &o);
	par = dp_params(&w);
	w.sim->r[w.host].ad[DPA].cs[DPB + 5] = 0;
	CHECK(obcm_policy_dpbw_open(w.p, &par, &id) == OBCM_POL_ERR_UNSUP && nwrites(&w.rec) == 0);
	w.sim->r[w.host].ad[DPA].cs[DPB + 5] = 1u << 28;
	w.sim->r[w.host].ad[DPA].cs[DPB + 4] = 0;
	CHECK(obcm_policy_dpbw_open(w.p, &par, &id) == OBCM_POL_ERR_UNSUP && nwrites(&w.rec) == 0);
	/* bad parameters */
	w.sim->r[w.host].ad[DPA].cs[DPB + 4] = 1u << 28;
	par.gran_code = 3;
	CHECK(obcm_policy_dpbw_open(w.p, &par, &id) == TB_ERR_INVAL);
	par = dp_params(&w);
	par.dev_router = 0;
	CHECK(obcm_policy_dpbw_open(w.p, &par, &id) == TB_ERR_INVAL);
	world_done(&w);
}

/* ================= lifetime and steady state ================= */

static void test_steady_state(void)
{
	struct world w;
	struct wopt o;
	unsigned frames;

	wopt_default(&o, OBCM_LANE_SPEED_GEN3);
	o.with_xdr = 1;
	world_init(&w, &o);
	CHECK(obcm_enum_run(w.e, &w.hs) == TB_OK);
	frames = w.sim->frames;
	/* nothing is pending: the module has no timer, thread or callback of its own; the only way to run is a call.
	 * A second CLx pass after the enumeration changes nothing and writes nothing. */
	rec_reset(&w.rec);
	CHECK(obcm_policy_clx_update(w.p, 1) == TB_OK && nwrites(&w.rec) == 0);
	CHECK(w.sim->frames > frames);        /* the pass reads (registers), it does not write */
	/* hot unplug of the TS5 runs the done hook: no write to a gone router */
	CHECK(obcm_enum_plug(w.e, 0, 1, 1) == TB_OK);
	CHECK(w.e->rt[1].used == 0);
	rec_reset(&w.rec);
	CHECK(obcm_policy_clx_update(w.p, 1) == TB_OK && w.rec.n == 0);
	CHECK(obcm_policy_tmu_setup(w.p, 1) == TB_ERR_INVAL);
	world_done(&w);
}

int main(void)
{
	test_tmu_mode4();
	test_tmu_variants();
	test_tmu_check();
	test_clx_gen3();
	test_clx_default_on();
	test_clx_gen4();
	test_clx_jhl9580();
	test_clx_pruning_and_options();
	test_clx_objection();
	test_clx_single_lane_and_gate();
	test_clx_asym_option();
	test_asym_up_down();
	test_asym_gates();
	test_asym_failures();
	test_cable_word();
	test_dpbw();
	test_steady_state();
	if (g_fail) {
		printf("test_obcm_policy: %d FAILED\n", g_fail);
		return 1;
	}
	printf("test_obcm_policy ok\n");
	return 0;
}
