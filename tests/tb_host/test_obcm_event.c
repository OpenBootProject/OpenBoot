/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: obcm_pkt.c obcm_enum.c obcm_tunnel.c obcm_event.c
// TB_TESTSRC: fabsim.c
/* test_obcm_event: libobcm hot-plug, power-down, sleep and stuck-link handling (obcm_event).
 *
 * ORACLES: the expected values do not come from obcm_event.c:
 *  - queue contents after a storm: derived by hand from the storm rules (replug storm ->
 *    at most [unplug, plug] per port); the bus cost of the storm is compared with the bus cost of ONE replug
 *    measured in a second, independent world (a frame count, not a value of the code under test);
 *  - power-down reasons 2 / 3 / 4, the DPR hold (PORT_CS_19 bit 0, 100 ms), the wake bits (0xf0000, or 0x70000 when
 *    PORT_CS_19 bit 4 is set), ROUTER_CS_5 mask 6, SLP then SLPR, are the values observed on the reference system (macOS);
 *    the expected register words are computed in this file from the sim's
 *    values with this file's own arithmetic;
 *  - request frames are parsed here with this file's own extraction, the fabric is fabsim (own CRC / parser).
 * The creation of tunnels and the topology (host + TS5 + XDR) are GUESS rows from fabsim.
 * Which unplug runs which hooks in which order follows the reference system (invalidate, then per-type handler, then HPD
 * events, then the ack); whether OS2 routers want the ack is UNKNOWN, so the ack is a hook counted here.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "obcm_event.h"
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
struct op { int w; uint32_t lo, space, adp, off, n, d0; };
#define LOGMAX 4096
struct rec {
	struct fabsim *sim;
	struct op log[LOGMAX];
	unsigned n, frames;
};

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static int rec_xfer(void *ctx, const uint8_t *req, size_t len, uint8_t pdf, uint8_t *resp, size_t cap,
		    size_t *rl, uint8_t *rp, uint32_t t)
{
	struct rec *r = ctx;

	r->frames++;
	if (r->n < LOGMAX && len >= 16) {
		struct op *o = &r->log[r->n++];
		uint32_t h = be32(req + 8);

		o->w = pdf == 2;
		o->lo = be32(req + 4);
		o->off = h & 0x1fff; o->n = (h >> 13) & 0x3f; o->adp = (h >> 19) & 0x3f; o->space = (h >> 25) & 3;
		o->d0 = pdf == 2 ? be32(req + 12) : 0;
	}
	return fabsim_xfer(r->sim, req, len, pdf, resp, cap, rl, rp, t);
}

/* ---- hook recorder ---- */
struct hk {
	unsigned ninv; uint64_t inv_route[8]; unsigned inv_adp[8];
	unsigned ntop; uint64_t top_route[16]; unsigned top_adp[16]; int top_unplug[16];
	unsigned npd; unsigned pd_reason[8]; int pd_rc;
	unsigned nack, nsleep, nwake;
	unsigned seq;                                  /* order: invalidate must come before topology */
	unsigned inv_seq[8], top_seq[16];
};

static void h_inv(void *c, uint64_t route, unsigned adp)
{
	struct hk *h = c;
	if (h->ninv < 8) { h->inv_route[h->ninv] = route; h->inv_adp[h->ninv] = adp; h->inv_seq[h->ninv] = h->seq; }
	h->ninv++; h->seq++;
}
static void h_top(void *c, uint64_t route, unsigned adp, int unplug)
{
	struct hk *h = c;
	if (h->ntop < 16) { h->top_route[h->ntop] = route; h->top_adp[h->ntop] = adp; h->top_unplug[h->ntop] = unplug; h->top_seq[h->ntop] = h->seq; }
	h->ntop++; h->seq++;
}
static int h_pd(void *c, unsigned reason)
{
	struct hk *h = c;
	if (h->npd < 8) h->pd_reason[h->npd] = reason;
	h->npd++;
	return h->pd_rc;
}
static void h_ack(void *c, uint64_t r, unsigned a, int u) { (void)r; (void)a; (void)u; ((struct hk *)c)->nack++; }
static void h_sleep(void *c) { ((struct hk *)c)->nsleep++; }
static void h_wake(void *c) { ((struct hk *)c)->nwake++; }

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
	struct obcm_ev *ev;
	struct obcm_host_static hs;
	struct hk hk;
	struct obcm_ev_hooks hooks;
	int host, ts5, xdr;
};

/* ADT acio1 static data, PROVEN */
static const uint32_t adt_portmap[11] = { 1, 1, 0x100101, 0x200101, 0xe0101, 0xe0101, 2, 0xe0102, 0xe0101, 0xe0101, 0x210101 };
static const uint32_t adt_defaults[11] = { 0x2d00b016, 0x2d00b016, 0x2d004008, 0x2d004008, 0x2d004809, 0x2d004809,
					   0x2d00580b, 0x2d004809, 0x2d004809, 0x2d004809, 0x2d00b817 };
static void world_init(struct world *w, const struct obcm_ev_opts *eo)
{
	unsigned a;
	struct obcm_ev_opts o;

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
	for (a = 1; a <= 4; a++)
		fabsim_add_lane_caps(w->sim, w->ts5, a, 2, 0xe);
	fabsim_set_dual(w->sim, w->ts5, 1, 2);
	fabsim_set_dual(w->sim, w->ts5, 3, 4);
	fabsim_add_router_cap(w->sim, w->ts5, 3, 0x10);
	fabsim_link_lanes(w->sim, w->host, 1, w->ts5, 1, OBCM_LANE_SPEED_GEN3);
	fabsim_link_lanes(w->sim, w->host, 2, w->ts5, 2, OBCM_LANE_SPEED_GEN3);
	w->xdr = fabsim_preset_xdr(w->sim, w->ts5, 3);
	fabsim_add_lane_caps(w->sim, w->xdr, 1, 2, 0xe);
	fabsim_add_lane_caps(w->sim, w->xdr, 2, 2, 0xe);
	fabsim_link_lanes(w->sim, w->ts5, 3, w->xdr, 1, OBCM_LANE_SPEED_GEN3);
	w->xp.ctx = &w->rec;
	w->xp.xfer = rec_xfer;
	obcm_cfg_init(&w->cfg, &w->ops, &w->xp, 1000000);
	w->hs.vid = 0x05ac; w->hs.did = 0x2012; w->hs.spec_version = 0x40;
	w->hs.link_width_default = 0x00020100; w->hs.link_speed_default = 0x000e0e00;
	w->hs.nports = 11; w->hs.portmap = adt_portmap; w->hs.port_defaults = adt_defaults;
	w->hs.drom = adt_drom1; w->hs.drom_len = sizeof(adt_drom1);
	w->e = obcm_enum_create(&w->cfg, NULL);
	CHECK(w->e && obcm_enum_run(w->e, &w->hs) == TB_OK);
	w->t = obcm_tun_create(w->e, NULL);
	CHECK(w->t != NULL);
	w->hooks.ctx = &w->hk;
	w->hooks.invalidate = h_inv; w->hooks.topology = h_top; w->hooks.power_down = h_pd;
	w->hooks.plug_ack = h_ack; w->hooks.clients_sleep = h_sleep; w->hooks.clients_wake = h_wake;
	if (eo)
		o = *eo;
	else
		memset(&o, 0, sizeof(o));
	o.hs = &w->hs;
	w->ev = obcm_ev_create(w->e, w->t, &w->hooks, &o);
	CHECK(w->ev != NULL);
	w->rec.n = 0; w->rec.frames = 0;
	w->be.delays = 0; w->be.delay_us = 0;
}

static void world_done(struct world *w)
{
	obcm_ev_destroy(w->ev);
	obcm_tun_destroy(w->t);
	obcm_enum_destroy(w->e);
	fabsim_destroy(w->sim);
	CHECK(w->be.allocs == w->be.frees);
}

static unsigned use_count(const struct obcm_tun *t)
{
	unsigned i, k = 0;

	for (i = 0; i < OBCM_TUN_USE_MAX; i++)
		k += t->use[i].used;
	return k;
}

static unsigned tun_count(struct obcm_tun *t)
{
	unsigned i, k = 0;

	for (i = 0; i < OBCM_TUN_MAX; i++)
		k += obcm_tun_get(t, i) != NULL;
	return k;
}

static unsigned nwrites(const struct rec *r)
{
	unsigned i, k = 0;

	for (i = 0; i < r->n; i++)
		k += r->log[i].w;
	return k;
}

#define XDR_ROUTE 0x301u   /* route of the XDR behind TS5 adapter 3 (PROVEN by test_obcm_tunnel.c) */

/* open PCIe, USB3, DP (TS5) and DP (XDR) tunnels; returns the number opened */
static unsigned open_all(struct world *w)
{
	unsigned id, n = 0;

	n += obcm_tun_open(w->t, OBCM_TUN_PCIE, 1, 3, 9, &id) == TB_OK;
	n += obcm_tun_open(w->t, OBCM_TUN_USB3, 1, 4, 20, &id) == TB_OK;
	n += obcm_tun_open(w->t, OBCM_TUN_DP, 1, 6, 12, &id) == TB_OK;
	n += obcm_tun_open(w->t, OBCM_TUN_DP, 2, 5, 11, &id) == TB_OK;
	w->rec.n = 0; w->rec.frames = 0;
	return n;
}

/* ---- 1. storm rules, pure queue ---- */
static void test_queue_rules(void)
{
	struct world w;
	unsigned i;

	world_init(&w, NULL);
	/* 3 replug cycles on (TS5, adapter 3): [U P U P U P] -> [U P] (4 merged away) */
	for (i = 0; i < 3; i++) {
		CHECK(obcm_ev_post(w.ev, 1, 3, 1) >= 0);
		CHECK(obcm_ev_post(w.ev, 1, 3, 0) >= 0);
	}
	CHECK(obcm_ev_pending(w.ev) == 2 && w.ev->q[0].kind == 2 && w.ev->q[1].kind == 1);
	CHECK(w.ev->st.coalesced == 4 && w.ev->st.posted == 6);
	/* [P] then P P -> one P; [P U] -> [U]; [U U] -> [U] (fresh context each) */
	obcm_ev_destroy(w.ev);
	w.ev = obcm_ev_create(w.e, w.t, &w.hooks, NULL);
	CHECK(obcm_ev_post(w.ev, 1, 3, 0) == 1 && obcm_ev_post(w.ev, 1, 3, 0) == 0 && obcm_ev_post(w.ev, 1, 3, 0) == 0);
	CHECK(obcm_ev_pending(w.ev) == 1 && w.ev->st.coalesced == 2);
	CHECK(obcm_ev_post(w.ev, 1, 3, 1) == 1);
	CHECK(obcm_ev_pending(w.ev) == 1 && w.ev->q[0].kind == 2);
	CHECK(obcm_ev_post(w.ev, 1, 3, 1) == 1 && obcm_ev_pending(w.ev) == 1);
	/* two different ports stay independent and keep their order */
	CHECK(obcm_ev_post(w.ev, 0, 1, 1) == 1 && obcm_ev_pending(w.ev) == 2);
	CHECK(w.ev->q[0].route == 1 && w.ev->q[1].route == 0);
	/* posting only queues: no bus traffic, no delay, no poll */
	CHECK(w.rec.frames == 0 && w.be.delays == 0 && w.be.polls == 0);
	world_done(&w);
}

/* ---- 2. replug storm on a port with a child: bus cost = one replug ---- */
static unsigned one_replug_frames(unsigned *tun_lost)
{
	struct world w;
	unsigned frames;

	world_init(&w, NULL);
	CHECK(open_all(&w) == 4);
	CHECK(fabsim_unplug(w.sim, w.ts5, 3) == TB_OK);
	CHECK(obcm_ev_post(w.ev, 1, 3, 1) == 1);
	CHECK(fabsim_replug(w.sim, w.ts5, 3) == TB_OK);
	obcm_ev_post(w.ev, 1, 3, 0);
	CHECK(obcm_ev_run(w.ev) == 2);
	frames = w.rec.frames;
	*tun_lost = w.ev->st.tunnels_lost;
	world_done(&w);
	return frames;
}

static void test_replug_storm(void)
{
	struct world w;
	unsigned i, base_frames, base_lost, frames_before_idle;
	struct obcm_router *x;

	base_frames = one_replug_frames(&base_lost);
	CHECK(base_frames > 0 && base_lost == 1);

	world_init(&w, NULL);
	CHECK(open_all(&w) == 4 && tun_count(w.t) == 4);
	/* 25 cycles; the fabric ends plugged. Events are posted as they would arrive; nothing runs in between. */
	for (i = 0; i < 25; i++) {
		CHECK(fabsim_unplug(w.sim, w.ts5, 3) == TB_OK);
		obcm_ev_post(w.ev, 1, 3, 1);
		CHECK(fabsim_replug(w.sim, w.ts5, 3) == TB_OK);
		obcm_ev_post(w.ev, 1, 3, 0);
	}
	CHECK(obcm_ev_pending(w.ev) == 2 && w.ev->st.posted == 50);
	CHECK(w.ev->st.coalesced == 48);
	CHECK(w.rec.frames == 0);                       /* the storm cost no bus traffic at all */
	CHECK(obcm_ev_run(w.ev) == 2);
	CHECK(w.rec.frames == base_frames);             /* and the drain cost what one replug costs */
	CHECK(w.hk.ninv == 1 && w.hk.inv_route[0] == 1 && w.hk.inv_adp[0] == 3);
	CHECK(w.hk.ntop == 2 && w.hk.top_unplug[0] == 1 && w.hk.top_unplug[1] == 0 && w.hk.top_route[0] == 1 && w.hk.top_adp[1] == 3);
	CHECK(w.hk.inv_seq[0] < w.hk.top_seq[0]);      /* invalidate clients first, HPD events after */
	CHECK(w.hk.nack == 2 && w.hk.npd == 0);        /* a device router port never requests a power-down */
	CHECK(w.ev->st.tunnels_lost == 1 && tun_count(w.t) == 3);    /* only the DP tunnel to the XDR was lost */
	x = obcm_enum_find(w.e, XDR_ROUTE);
	CHECK(x != NULL && w.e->rt[1].ad[3].child != 0 && w.e->rt[1].ad[3].link_up);   /* rediscovered */
	/* the TS5 tunnels (PCIe, USB3, DP to the TS5) are intact in the sim: their host hop is still valid */
	CHECK(use_count(w.t) > 0);
	/* idle costs nothing */
	frames_before_idle = w.rec.frames;
	CHECK(obcm_ev_run(w.ev) == 0 && w.rec.frames == frames_before_idle && w.be.polls == 0);
	world_done(&w);
}

/* ---- 3. unplug of a lane port with children ---- */
static void test_unplug_with_children(void)
{
	struct world w;
	unsigned i;

	/* 3a: TS5 adapter 3 (XDR below), no power-down for a device router */
	world_init(&w, NULL);
	CHECK(open_all(&w) == 4);
	CHECK(fabsim_unplug(w.sim, w.ts5, 3) == TB_OK);
	CHECK(obcm_ev_post(w.ev, 1, 3, 1) == 1 && obcm_ev_run(w.ev) == 1);
	CHECK(obcm_enum_find(w.e, XDR_ROUTE) == NULL && obcm_enum_find(w.e, 1) != NULL);
	CHECK(tun_count(w.t) == 3 && w.hk.ninv == 1 && w.hk.npd == 0);
	for (i = 0; i < w.rec.n; i++)
		CHECK(w.rec.log[i].lo != XDR_ROUTE);      /* nothing was sent to the dead XDR */
	world_done(&w);

	/* 3b: host primary lane, TS5 + XDR below, four tunnels */
	world_init(&w, NULL);
	CHECK(open_all(&w) == 4);
	CHECK(w.e->rt[0].ad[1].lane == 1 && w.e->rt[0].ad[1].child == 2);
	CHECK(fabsim_unplug(w.sim, w.host, 1) == TB_OK);
	CHECK(obcm_ev_post(w.ev, 0, 1, 1) == 1 && obcm_ev_run(w.ev) == 1);
	CHECK(w.hk.ninv == 1 && w.hk.inv_route[0] == 0 && w.hk.inv_adp[0] == 1);
	CHECK(obcm_enum_find(w.e, 1) == NULL && obcm_enum_find(w.e, XDR_ROUTE) == NULL && w.e->nrt >= 1);
	CHECK(tun_count(w.t) == 0 && use_count(w.t) == 0 && w.ev->st.tunnels_lost == 4);
	CHECK(w.hk.npd == 1 && w.hk.pd_reason[0] == OBCM_PD_HOST_PRIMARY_UNPLUG);
	for (i = 0; i < w.rec.n; i++)
		CHECK(w.rec.log[i].lo == 0);              /* only the host router is written */
	CHECK(w.ev->down == 1);
	/* the domain is down: later events are dropped, not queued */
	CHECK(obcm_ev_post(w.ev, 0, 1, 0) == 0 && obcm_ev_pending(w.ev) == 0 && w.ev->st.ignored == 1);
	CHECK(obcm_ev_run(w.ev) == 0);
	/* the platform powers it up again with the cable back: full enumeration */
	CHECK(fabsim_replug(w.sim, w.host, 1) == TB_OK);
	CHECK(obcm_ev_domain_up(w.ev) == TB_OK);
	CHECK(w.ev->down == 0 && w.ev->st.rescans == 1);
	CHECK(obcm_enum_find(w.e, 1) != NULL && obcm_enum_find(w.e, XDR_ROUTE) != NULL);
	world_done(&w);

	/* 3c: host primary lane replug storm: the first unplug powers the domain down, the rest is dropped */
	world_init(&w, NULL);
	CHECK(open_all(&w) == 4);
	for (i = 0; i < 10; i++) {
		fabsim_unplug(w.sim, w.host, 1);
		obcm_ev_post(w.ev, 0, 1, 1);
		fabsim_replug(w.sim, w.host, 1);
		obcm_ev_post(w.ev, 0, 1, 0);
	}
	CHECK(obcm_ev_pending(w.ev) == 2);
	CHECK(obcm_ev_run(w.ev) >= 1);
	CHECK(w.hk.npd == 1 && w.ev->down && obcm_ev_pending(w.ev) == 0);
	CHECK(tun_count(w.t) == 0);
	CHECK(obcm_ev_domain_up(w.ev) == TB_OK && obcm_enum_find(w.e, XDR_ROUTE) != NULL);
	world_done(&w);

	/* 3d: the platform refuses / lacks the power-down: the model still drops, the domain is not marked down */
	world_init(&w, NULL);
	w.hk.pd_rc = TB_ERR_INVAL;
	CHECK(open_all(&w) == 4);
	fabsim_unplug(w.sim, w.host, 1);
	obcm_ev_post(w.ev, 0, 1, 1);
	CHECK(obcm_ev_run(w.ev) == 1 && w.ev->down == 0 && w.ev->st.powerdown_failed == 1 && tun_count(w.t) == 0);
	world_done(&w);
	{
		struct obcm_ev_opts o;

		memset(&o, 0, sizeof(o));
		o.no_powerdown = 1;
		world_init(&w, &o);
		CHECK(open_all(&w) == 4);
		fabsim_unplug(w.sim, w.host, 1);
		obcm_ev_post(w.ev, 0, 1, 1);
		CHECK(obcm_ev_run(w.ev) == 1 && w.hk.npd == 0 && w.ev->down == 0 && tun_count(w.t) == 0);
		world_done(&w);
	}
}

/* ---- 4. frames and notifications ---- */
static void test_frames(void)
{
	struct world w;
	uint8_t buf[32], ev[16];
	size_t el;
	uint8_t pdf;
	struct obcm_notif n;
	struct obcm_plug p;

	world_init(&w, NULL);
	/* a plug event frame from the sim goes in through obcm_ev_frame */
	CHECK(fabsim_unplug(w.sim, w.ts5, 3) == TB_OK);
	CHECK(fabsim_pop_event(w.sim, ev, sizeof(ev), &el, &pdf) == TB_OK && pdf == 5);
	CHECK(obcm_ev_frame(w.ev, ev, el, pdf) == 1 && obcm_ev_pending(w.ev) == 1);
	CHECK(obcm_ev_run(w.ev) == 1 && w.hk.ntop == 1 && w.hk.top_unplug[0] == 1);
	/* a malformed frame is refused and queues nothing */
	ev[3] ^= 0x40;
	CHECK(obcm_ev_frame(w.ev, ev, el, pdf) < 0 && obcm_ev_pending(w.ev) == 0);
	CHECK(obcm_ev_frame(w.ev, ev, 4, pdf) < 0);
	/* notification 0xe on the host router -> power-down reason 2 */
	memset(&n, 0, sizeof(n));
	n.route = 0; n.event_code = 0x0e; n.adapter = 1; n.pg = 0;
	CHECK(obcm_encode_notif(buf, sizeof(buf), &n) > 0);
	CHECK(obcm_ev_frame(w.ev, buf, 16, 3) == 1);
	CHECK(w.hk.npd == 0);                            /* queued only: no decision in the RX path */
	CHECK(obcm_ev_run(w.ev) == 1 && w.hk.npd == 1 && w.hk.pd_reason[0] == OBCM_PD_NOTIFY_PLUG_DISABLED && w.ev->down);
	CHECK(w.ev->st.tunnels_lost == 0 && obcm_enum_find(w.e, XDR_ROUTE) == NULL);   /* model dropped with the domain */
	CHECK(fabsim_replug(w.sim, w.ts5, 3) == TB_OK);
	CHECK(obcm_ev_domain_up(w.ev) == TB_OK);
	/* 0xe on a device router: log only; 0x26 and others only counted; PG alone is not a plug event */
	n.route = 1; n.event_code = 0x0e;
	CHECK(obcm_encode_notif(buf, sizeof(buf), &n) > 0 && obcm_ev_frame(w.ev, buf, 16, 3) == 1);
	CHECK(obcm_ev_run(w.ev) == 1 && w.hk.npd == 1);
	n.event_code = 0x26;
	CHECK(obcm_encode_notif(buf, sizeof(buf), &n) > 0 && obcm_ev_frame(w.ev, buf, 16, 3) == 0);
	n.event_code = 0x01; n.pg = 3;
	CHECK(obcm_encode_notif(buf, sizeof(buf), &n) > 0 && obcm_ev_frame(w.ev, buf, 16, 3) == 0);
	CHECK(w.ev->st.notif_other == 2 && obcm_ev_pending(w.ev) == 0);
	/* a frame from a router carries the CM bit in its route (HW tb5-w6a-7): queued on the model's route, so it merges with a posted
	 * event of the same port (storm rules) and the hooks see the plain route */
	{
		unsigned c0 = w.ev->st.coalesced;

		p.route = 1 | OBCM_ROUTE_CM; p.adapter = 3; p.unplug = 0;
		CHECK(obcm_encode_plug(buf, sizeof(buf), &p) > 0 && obcm_ev_frame(w.ev, buf, 16, 5) == 1);
		CHECK(obcm_ev_post(w.ev, 1, 3, 0) == 0 && w.ev->st.coalesced == c0 + 1 && obcm_ev_pending(w.ev) == 1);
		CHECK(w.ev->q[0].route == 1);
		w.ev->qn = 0;
	}
	/* a notification for a router the model does not know is stale */
	n.route = 0x7; n.event_code = 0x0e; n.pg = 0;
	CHECK(obcm_encode_notif(buf, sizeof(buf), &n) > 0 && obcm_ev_frame(w.ev, buf, 16, 3) == 1);
	CHECK(obcm_ev_run(w.ev) == 1 && w.ev->st.stale == 1);
	/* a plug event for an unknown router / a non-lane adapter is stale, no ack */
	p.route = 0x7; p.adapter = 1; p.unplug = 0;
	CHECK(obcm_encode_plug(buf, sizeof(buf), &p) > 0 && obcm_ev_frame(w.ev, buf, 16, 5) == 1);
	p.route = 0; p.adapter = 3;
	CHECK(obcm_encode_plug(buf, sizeof(buf), &p) > 0 && obcm_ev_frame(w.ev, buf, 16, 5) == 1);
	{
		unsigned acks = w.hk.nack;

		CHECK(obcm_ev_run(w.ev) == 2 && w.ev->st.stale == 3 && w.hk.nack == acks);
	}
	/* other PDFs are none of our business */
	CHECK(obcm_ev_frame(w.ev, buf, 16, 1) == 0);
	/* no_powerdown option: the notification is queued and ignored */
	world_done(&w);
	{
		struct obcm_ev_opts o;

		memset(&o, 0, sizeof(o));
		o.no_powerdown = 1;
		world_init(&w, &o);
		n.route = 0; n.event_code = 0x0e; n.pg = 0;
		CHECK(obcm_encode_notif(buf, sizeof(buf), &n) > 0 && obcm_ev_frame(w.ev, buf, 16, 3) == 1);
		CHECK(obcm_ev_run(w.ev) == 1 && w.hk.npd == 0 && !w.ev->down && obcm_enum_find(w.e, 1) != NULL);
		world_done(&w);
	}
}

/* ---- 5. stuck link ---- */
static void test_stuck(void)
{
	struct world w;
	struct obcm_router *r;
	unsigned off;
	uint32_t before;

	/* 5a: a v1-style router (no OS2 power cycle): Downstream Port Reset on the router's port, 100 ms hold */
	world_init(&w, NULL);
	r = obcm_enum_find(w.e, 1);
	CHECK(r != NULL && r->ad[3].cap_usb4 != 0);
	off = r->ad[3].cap_usb4 + 0x13u;
	r->v2 = 0;                                       /* force the non-OS2 branch */
	CHECK(fabsim_unplug(w.sim, w.ts5, 3) == TB_OK);   /* the XDR never trains (the link is gone) */
	before = w.sim->r[w.ts5].ad[3].cs[off];
	w.rec.n = 0;
	obcm_ev_post(w.ev, 1, 3, 1);
	CHECK(obcm_ev_run(w.ev) == 1);
	w.rec.n = 0; w.be.delays = 0; w.be.delay_us = 0;
	CHECK(obcm_ev_post(w.ev, 1, 3, 0) == 1 && obcm_ev_run(w.ev) == 1);
	CHECK(w.ev->st.dprs == 1 && w.hk.npd == 0);
	{
		unsigned i, k = 0;
		struct op ws[4];

		for (i = 0; i < w.rec.n && k < 4; i++)
			if (w.rec.log[i].w)
				ws[k++] = w.rec.log[i];
		CHECK(k == 2);
		CHECK(ws[0].lo == 1 && ws[0].space == 1 && ws[0].adp == 3 && ws[0].off == off && ws[0].d0 == (before | 1u));
		CHECK(ws[1].lo == 1 && ws[1].space == 1 && ws[1].adp == 3 && ws[1].off == off && ws[1].d0 == before);
	}
	CHECK(w.be.delay_us >= 100000u && w.be.delays >= 1);
	CHECK((w.sim->r[w.ts5].ad[3].cs[off] & 1u) == 0);
	/* budget: a second try is allowed, the third plug event is refused (our own guard) */
	CHECK(obcm_ev_post(w.ev, 1, 3, 0) == 1 && obcm_ev_run(w.ev) == 1 && w.ev->st.dprs == 2);
	CHECK(obcm_ev_post(w.ev, 1, 3, 0) == 1 && obcm_ev_run(w.ev) == 1 && w.ev->st.dprs == 2 && w.ev->st.stuck_giveup == 1);
	/* the explicit entry reports the spent budget and bad arguments */
	CHECK(obcm_ev_link_stuck(w.ev, 1, 3) == TB_ERR_TIMEOUT);
	CHECK(obcm_ev_link_stuck(w.ev, 0x7, 3) == TB_ERR_INVAL && obcm_ev_link_stuck(w.ev, 1, 9) == TB_ERR_INVAL && obcm_ev_link_stuck(NULL, 1, 3) == TB_ERR_INVAL);
	/* an unplug (a cable change) resets the budget */
	CHECK(fabsim_replug(w.sim, w.ts5, 3) == TB_OK);
	obcm_ev_post(w.ev, 1, 3, 1);
	CHECK(obcm_ev_run(w.ev) == 1 && w.ev->stuck[1][3] == 0);
	CHECK(obcm_ev_post(w.ev, 1, 3, 0) == 1 && obcm_ev_run(w.ev) == 1 && obcm_enum_find(w.e, XDR_ROUTE) != NULL && w.ev->stuck[1][3] == 0);
	world_done(&w);

	/* 5b: a USB4 v2 device router: nothing is reset, and an empty port behind it does not end the domain. The order of the events is the
	 * one of the display that was plugged in directly (2026-12-25): both lanes of its downstream port go, lane 1 comes back, lane 0 comes
	 * back without a link. The tunnels to the display stay. */
	world_init(&w, NULL);
	r = obcm_enum_find(w.e, 1);
	CHECK(r != NULL);
	r->v2 = 1;
	CHECK(open_all(&w) == 4);
	CHECK(fabsim_unplug(w.sim, w.ts5, 3) == TB_OK);
	obcm_ev_post(w.ev, 1, 3, 1);
	obcm_ev_post(w.ev, 1, 4, 1);
	obcm_ev_post(w.ev, 1, 4, 0);
	CHECK(obcm_ev_run(w.ev) == 3);
	{
		int left = tun_count(w.t);
		unsigned k;

		CHECK(left > 0); /* those that end at the first router */
		for (k = 0; k < 4; k++) {
			obcm_ev_post(w.ev, 1, 3, 0);
			CHECK(obcm_ev_run(w.ev) == 1);
		}
		CHECK(w.hk.npd == 0 && !w.ev->down && w.ev->st.dprs == 0 && w.ev->st.stuck_giveup == 4);
		CHECK((int)tun_count(w.t) == left && obcm_enum_find(w.e, 1) != NULL);
	}
	/* the port is not given up for good: a link that comes later is found */
	CHECK(fabsim_replug(w.sim, w.ts5, 3) == TB_OK);
	CHECK(obcm_ev_post(w.ev, 1, 3, 0) == 1 && obcm_ev_run(w.ev) == 1 && obcm_enum_find(w.e, XDR_ROUTE) != NULL);
	world_done(&w);

	/* 5c: the host router itself is OS2 too */
	world_init(&w, NULL);
	CHECK(obcm_ev_link_stuck(w.ev, 0, 1) == TB_OK && w.hk.npd == 1 && w.hk.pd_reason[0] == 4);
	world_done(&w);
}

/* ---- 6. hold, going away, overflow ---- */
static void test_state_and_overflow(void)
{
	struct world w;
	unsigned i;

	world_init(&w, NULL);
	fabsim_unplug(w.sim, w.ts5, 3);
	obcm_ev_hold(w.ev, 1);
	CHECK(obcm_ev_post(w.ev, 1, 3, 1) == 1);
	CHECK(obcm_ev_run(w.ev) == 0 && obcm_ev_pending(w.ev) == 1 && w.rec.frames == 0);
	obcm_ev_hold(w.ev, 0);
	CHECK(obcm_ev_run(w.ev) == 1 && obcm_ev_pending(w.ev) == 0 && obcm_enum_find(w.e, XDR_ROUTE) == NULL);
	obcm_ev_post(w.ev, 1, 3, 0);
	obcm_ev_going_away(w.ev);
	CHECK(obcm_ev_pending(w.ev) == 0 && obcm_ev_post(w.ev, 1, 3, 0) == 0 && obcm_ev_run(w.ev) == 0);
	CHECK(w.ev->st.ignored == 1 && w.rec.frames == 0);
	world_done(&w);

	/* overflow: 17 different ports -> the 17th event is lost -> full rescan of the fabric instead of trusting the queue */
	world_init(&w, NULL);
	CHECK(open_all(&w) == 4);
	fabsim_unplug(w.sim, w.ts5, 3);                  /* a change whose event is among the lost ones */
	for (i = 0; i < OBCM_EV_QUEUE; i++)
		CHECK(obcm_ev_post(w.ev, 0x100u + i, 1, 0) >= 0);
	CHECK(obcm_ev_pending(w.ev) == OBCM_EV_QUEUE && w.ev->overflowed == 0);
	obcm_ev_post(w.ev, 0x200, 1, 0);
	CHECK(w.ev->overflowed == 1 && w.ev->st.overflow == 1);
	CHECK(obcm_ev_run(w.ev) >= 1);
	CHECK(w.ev->st.rescans == 1 && tun_count(w.t) == 0 && obcm_ev_pending(w.ev) == 0);
	CHECK(obcm_enum_find(w.e, 1) != NULL && obcm_enum_find(w.e, XDR_ROUTE) == NULL);   /* rebuilt from what is really there */
	world_done(&w);

	/* without static data the rescan is refused (the caller must run the enumeration) */
	world_init(&w, NULL);
	w.ev->opt.hs = NULL;
	CHECK(obcm_ev_domain_up(w.ev) == TB_ERR_INVAL);
	CHECK(obcm_ev_post(NULL, 0, 1, 0) < 0 && obcm_ev_run(NULL) < 0 && obcm_ev_create(NULL, NULL, NULL, NULL) == NULL);
	world_done(&w);
}

/* ---- 7. sleep and wake ---- */

/* The expected writes are derived from what the SIM says (links, PORT_CS_19, ROUTER_CS_5), with this file's own
 * arithmetic of the macOS rule: wake bits 19:16 = 0xf, or 0x7 when PORT_CS_19 bit 4 is set, on every
 * lane adapter that carries a link; ROUTER_CS_5 | 6; then ROUTER_CS_5 | 1, deepest router first. */
#define CS19(a) (0x10u + 0x13u)

static void add_wake(const struct world *w, int r, uint64_t route, struct op *out, unsigned *n)
{
	const struct fabsim_router *fr = &w->sim->r[r];
	unsigned a;

	for (a = 1; a <= fr->max_adapter; a++) {
		const struct fabsim_adapter *ad = &fr->ad[a];
		uint32_t v, want;

		if (ad->type != 1 || ad->peer_router < 0 || !ad->lane_cap)
			continue;
		v = ad->cs[CS19(a)];
		want = (v & 0x10u) ? 0x70000u : 0xf0000u;
		if (((v & ~0xf0000u) | want) == v)
			continue;
		out[*n].lo = (uint32_t)route; out[*n].space = 1; out[*n].adp = a; out[*n].off = CS19(a);
		out[*n].d0 = (v & ~0xf0000u) | want; out[*n].n = 1; out[*n].w = 1;
		(*n)++;
	}
	out[*n].lo = (uint32_t)route; out[*n].space = 2; out[*n].adp = 0; out[*n].off = 5;
	out[*n].d0 = fr->cs[5] | 6u; out[*n].n = 1; out[*n].w = 1;
	(*n)++;
}

static void add_slp(const struct world *w, int r, uint64_t route, struct op *out, unsigned *n)
{
	out[*n].lo = (uint32_t)route; out[*n].space = 2; out[*n].adp = 0; out[*n].off = 5;
	out[*n].d0 = (w->sim->r[r].cs[5] | 6u) | 1u; out[*n].n = 1; out[*n].w = 1;
	(*n)++;
}

static void test_sleep_wake(void)
{
	struct world w;
	struct op exp[32], ws[32];
	unsigned ne = 0, i, k;

	world_init(&w, NULL);
	CHECK(open_all(&w) == 4);
	w.sim->r[w.ts5].ad[3].cs[CS19(3)] = 0x10;      /* PID already set on one port: wake bit 19 must stay clear */
	add_wake(&w, w.ts5, 1, exp, &ne);
	add_wake(&w, w.xdr, XDR_ROUTE, exp, &ne);
	add_slp(&w, w.xdr, XDR_ROUTE, exp, &ne);       /* deepest first (INFERRED order) */
	add_slp(&w, w.ts5, 1, exp, &ne);
	CHECK(ne >= 6);

	CHECK(obcm_ev_sleep(w.ev) == TB_OK);
	CHECK(w.hk.nsleep == 1 && w.ev->asleep);
	for (i = 0, k = 0; i < w.rec.n; i++)
		if (w.rec.log[i].w && k < 32)
			ws[k++] = w.rec.log[i];
	CHECK(k == ne);
	for (i = 0; i < k && i < ne; i++) {
		int ok = ws[i].lo == exp[i].lo && ws[i].space == exp[i].space && ws[i].adp == exp[i].adp && ws[i].off == exp[i].off && ws[i].d0 == exp[i].d0;

		if (!ok) {
			printf("FAIL sleep write %u: lo=%x sp=%u adp=%u off=%x d0=%08x want lo=%x sp=%u adp=%u off=%x d0=%08x\n", i,
			       ws[i].lo, ws[i].space, ws[i].adp, ws[i].off, ws[i].d0, exp[i].lo, exp[i].space, exp[i].adp, exp[i].off, exp[i].d0);
			g_fail++;
		}
	}
	CHECK(w.sim->r[w.ts5].ad[3].cs[CS19(3)] == (0x10u | 0x70000u));     /* bit 4 set: 0x70000 */
	CHECK(((w.sim->r[w.ts5].ad[1].cs[CS19(1)] >> 16) & 0xfu) == ((w.sim->r[w.ts5].ad[1].cs[CS19(1)] & 0x10u) ? 7u : 0xfu));
	CHECK(w.be.polls == 0 && w.be.delays == 0);      /* SLPR shows at once in the sim: no wait at all */
	for (i = 0; i < w.rec.n; i++)
		CHECK(w.rec.log[i].lo != 0);                 /* the host router was left alone (sleep_host off) */
	/* a second sleep is a no-op */
	k = w.rec.n;
	CHECK(obcm_ev_sleep(w.ev) == TB_OK && w.rec.n == k && w.hk.nsleep == 1);
	/* events queue while asleep */
	fabsim_unplug(w.sim, w.ts5, 3);
	CHECK(obcm_ev_post(w.ev, 1, 3, 1) == 1 && obcm_ev_run(w.ev) == 0 && obcm_ev_pending(w.ev) == 1);
	/* wake: the dead link under the TS5 is found by one read of each link with a child; the synthetic unplug
	 * merges with the queued one; nothing is written */
	w.rec.n = 0; w.rec.frames = 0;
	CHECK(obcm_ev_wake(w.ev) >= 1);
	CHECK(w.hk.nwake == 1 && !w.ev->asleep && obcm_ev_pending(w.ev) == 0);
	CHECK(obcm_enum_find(w.e, XDR_ROUTE) == NULL && tun_count(w.t) == 3 && w.hk.ninv == 1);
	/* the first two frames are the link-state reads (host adapter 1 alive, TS5 adapter 3 dead); the writes after them are
	 * the best-effort hop clears of the lost DP tunnel on the routers that are still there */
	CHECK(w.rec.n >= 2 && !w.rec.log[0].w && w.rec.log[0].lo == 0 && w.rec.log[0].adp == 1 && w.rec.log[0].space == 1);
	CHECK(!w.rec.log[1].w && w.rec.log[1].lo == 1 && w.rec.log[1].adp == 3 && w.rec.log[1].space == 1);
	for (i = 2; i < w.rec.n; i++)
		CHECK(w.rec.log[i].lo != XDR_ROUTE);
	CHECK(w.hk.ntop == 1 && w.hk.top_unplug[0] == 1);
	/* a wake with every link alive: one read per link with a child, nothing lost */
	CHECK(obcm_ev_sleep(w.ev) == TB_OK);
	w.rec.n = 0; w.rec.frames = 0;
	k = w.hk.ninv;
	CHECK(obcm_ev_wake(w.ev) == 0 && w.hk.ninv == k && tun_count(w.t) == 3);
	CHECK(w.rec.frames == 1 && nwrites(&w.rec) == 0);   /* only host adapter 1 has a child now */
	CHECK(obcm_ev_wake(w.ev) == TB_OK && w.hk.nwake == 2);   /* waking while awake does nothing */
	world_done(&w);

	/* SLPR never shows on the XDR: the poll is bounded, the error is reported, the TS5 still goes to sleep */
	{
		struct obcm_ev_opts o;

		memset(&o, 0, sizeof(o));
		o.slpr_tries = 5; o.slpr_interval_us = 20;
		world_init(&w, &o);
		w.sim->r[w.xdr].slp_hang = 1;
		CHECK(obcm_ev_sleep(w.ev) == TB_ERR_TIMEOUT);
		CHECK(w.be.delays == 4 && w.be.delay_us == 80);           /* tries - 1 gaps, then give up */
		CHECK((w.sim->r[w.ts5].cs[5] & 1u) == 1u && (w.sim->r[w.xdr].cs[5] & 1u) == 1u && w.ev->asleep);
		CHECK(w.be.polls == 0);
		world_done(&w);
	}
	/* sleep_host: the host router's own registers are written too */
	{
		struct obcm_ev_opts o;

		memset(&o, 0, sizeof(o));
		o.sleep_host = 1;
		world_init(&w, &o);
		CHECK(obcm_ev_sleep(w.ev) == TB_OK);
		{
			int host_cs5 = 0;

			for (i = 0; i < w.rec.n; i++)
				host_cs5 += w.rec.log[i].w && w.rec.log[i].lo == 0 && w.rec.log[i].space == 2 && w.rec.log[i].off == 5;
			CHECK(host_cs5 == 2);                         /* wake mask, then SLP */
		}
		world_done(&w);
	}
}

int main(void)
{
	test_queue_rules();
	test_replug_storm();
	test_unplug_with_children();
	test_frames();
	test_stuck();
	test_state_and_overflow();
	test_sleep_wake();
	if (g_fail) {
		printf("test_obcm_event: %d failure(s)\n", g_fail);
		return 1;
	}
	printf("test_obcm_event ok\n");
	return 0;
}
