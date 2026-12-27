/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: obcm_pkt.c obcm_enum.c obcm_policy.c obcm_tunnel.c obcm_event.c tb_nhi_layout.c cable_word.c hpm_decode.c
// TB_TESTSRC: fabsim.c ../../win/usb/obtb/core/obtb_cm.c ../../win/usb/obtb/core/obtb_ring0.c ../../win/usb/obtb/core/obtb_u3.c ../../win/usb/obtb/core/obtb_pcie.c ../../win/usb/obtb/core/obtb_ev.c ../../win/usb/obtb/core/obtb_dp.c
/* test_obtb_cm: the obtb connection manager (step ENUM) end to end over a fake NHI ring 0 whose far side is fabsim (host -> TS5 ->
 * XDR -> XDR, the observed chain). The fake parses the TX descriptors in the DMA page itself (address, length, pdf), hands the
 * frame to fabsim and writes the answers and queued events into the posted RX descriptors (done bit 21, length, pdf 15:12), as the
 * NHI does. Checks: H7 and H8 PASS with three device routers; ring indices go on from the router-0 read; a plug event is
 * acknowledged without the CM bit (HW tb5-w6a-7) and a notification gets its ack; the host CS_3 V / CM version write comes first
 * when V is clear; nothing is sent after a stuck TX. fabsim's router behaviour is GUESS (fabsim.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "fabsim.h"
#include "drom_vectors.inc"
#include "../../win/usb/obtb/core/obtb_cm.h"
#include "../../win/usb/obtb/core/obtb_ring0.h"
#include "../../win/usb/obtb/core/obtb_u3.h"
#include "../../win/usb/obtb/core/obtb_pcie.h"
#include "../../win/usb/obtb/core/obtb_dp.h"
#include "../../win/usb/obtb/core/obtb_ev.h"
#include "tb_nhi_layout.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static uint32_t ld32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void st32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* ---- tb_ops for obcm (allocation only) ---- */
static unsigned allocs, frees;
static uint32_t o_rd(void *c, uint64_t a) { (void)c; (void)a; return 0; }
static void o_wr(void *c, uint64_t a, uint32_t v) { (void)c; (void)a; (void)v; }
static int o_poll(void *c, uint64_t a, uint32_t m, uint32_t w, uint32_t t) { (void)c; (void)a; (void)m; (void)w; (void)t; return TB_ERR_TIMEOUT; }
static void o_delay(void *c, uint32_t us) { (void)c; (void)us; }
static void *o_alloc(void *c, size_t n) { (void)c; allocs++; return malloc(n); }
static void o_free(void *c, void *p) { (void)c; frees++; free(p); }

/* ---- fake NHI ring 0 ---- */
#define IOVA 0x10000000000ull
static uint8_t page[OBTB_R0_PAGE];
static struct fabsim *sim;
static unsigned tx_cons, rx_hw, tx_dead;
static uint64_t clk;
struct q { uint8_t f[256]; size_t n; unsigned pdf; };
static struct q pend[64];
static unsigned npend;
struct txrec { uint8_t f[256]; size_t n; unsigned pdf; };
static struct txrec txl[2048];
static unsigned ntx;
static unsigned rx_kicks, last_rx_index = 0xffff;
static char lines[400][200];
static unsigned nlines;

static void queue(const uint8_t *f, size_t n, unsigned pdf)
{
	if (npend < 64) {
		memcpy(pend[npend].f, f, n);
		pend[npend].n = n;
		pend[npend].pdf = pdf;
		npend++;
	}
}

/* fill posted RX descriptors with pending frames, in order */
static void deliver(void)
{
	uint8_t ev[64];
	size_t en;
	uint8_t ep;

	while (fabsim_pop_event(sim, ev, sizeof ev, &en, &ep) == TB_OK)
		queue(ev, en, ep);
	while (npend) {
		uint8_t *d = page + OBTB_R0_RXD + 16u * rx_hw;
		uint32_t w2 = ld32(d + 8);
		uint64_t b = (uint64_t)ld32(d) | (uint64_t)ld32(d + 4) << 32;

		if (!(w2 & OBTB_R0_D_POSTED) || (w2 & OBTB_R0_D_DONE))
			return;
		CHECK(b >= IOVA && b - IOVA + 256 <= OBTB_R0_PAGE);
		memcpy(page + (b - IOVA), pend[0].f, pend[0].n);
		st32(d + 8, (uint32_t)pend[0].n | pend[0].pdf << 12 | OBTB_R0_D_DONE);
		memmove(pend, pend + 1, sizeof pend[0] * (npend - 1));
		npend--;
		rx_hw = (rx_hw + 1) % OBTB_CM_NENT;
	}
}

static uint32_t n_rd(void *c, uint32_t off)
{
	(void)c;
	deliver();
	if (off == nhi_tx_desc(0) + NHI_DESC_INDEX)
		return tx_cons;
	return 0;
}

static void n_wr(void *c, uint32_t off, uint32_t v)
{
	(void)c;
	if (off == nhi_rx_desc(0) + NHI_DESC_INDEX) {
		rx_kicks++;
		last_rx_index = v;
		deliver();
		return;
	}
	if (off != nhi_tx_desc(0) + NHI_DESC_INDEX)
		return;
	if (tx_dead)
		return;
	while (tx_cons != (v >> 16)) {
		uint8_t *d = page + OBTB_R0_TXD + 16u * tx_cons;
		uint64_t b = (uint64_t)ld32(d) | (uint64_t)ld32(d + 4) << 32;
		uint32_t w2 = ld32(d + 8);
		size_t n = w2 & 0xfff, rl = 0;
		unsigned pdf = (w2 >> 12) & 0xf;
		uint8_t resp[256], rp = 0;

		CHECK(((w2 >> 16) & 0xf) == pdf && (w2 & OBTB_R0_D_POSTED));
		CHECK(b >= IOVA + OBTB_CM_TXB && b - IOVA + n <= OBTB_R0_PAGE);
		if (ntx < 2048) {
			memcpy(txl[ntx].f, page + (b - IOVA), n);
			txl[ntx].n = n;
			txl[ntx].pdf = pdf;
			ntx++;
		}
		if (fabsim_handle(sim, page + (b - IOVA), n, (uint8_t)pdf, resp, sizeof resp, &rl, &rp) == TB_OK && rl)
			queue(resp, rl, rp);
		tx_cons = (tx_cons + 1) % OBTB_CM_NENT;
	}
	deliver();
}

static uint64_t n_now(void *c) { (void)c; clk += 1; deliver(); return clk; }
static void n_pause(void *c, uint32_t us) { (void)c; clk += us; deliver(); }
static void n_sync(void *c) { (void)c; }
static void n_log(void *c, const char *fmt, ...)
{
	va_list ap;

	(void)c;
	va_start(ap, fmt);
	if (nlines < 400)
		vsnprintf(lines[nlines++], 200, fmt, ap);
	va_end(ap);
}

static unsigned n_waits;
static void n_wait_rx(void *c, uint32_t us) { (void)c; n_waits++; clk += us < 5 ? us : 5; deliver(); }
static const struct obtb_cm_io IO = {0, n_rd, n_wr, n_now, n_pause, n_sync, n_log, 0};
static const struct obtb_cm_io IO_W = {0, n_rd, n_wr, n_now, n_pause, n_sync, n_log, n_wait_rx};
static const struct tb_ops OPS = {0, o_rd, o_wr, o_poll, o_delay, o_alloc, o_free, 0, 0};

static const uint32_t adt_portmap[11] = {1, 1, 0x100101, 0x200101, 0xe0101, 0xe0101, 2, 0xe0102, 0xe0101, 0xe0101, 0x210101};
static const uint32_t adt_defaults[11] = {0x2d00b016, 0x2d00b016, 0x2d004008, 0x2d004008, 0x2d004809, 0x2d004809,
					  0x2d00580b, 0x2d004809, 0x2d004809, 0x2d004809, 0x2d00b817};

/* the state the router-0 read leaves: request in TX slot 0 sent (producer 1), RX 0..3 posted, the reply in RX 0 */
static void world(int chain)
{
	unsigned a;
	int host, ts5, xdr, xdr2;

	memset(page, 0, sizeof page);
	tx_cons = 1; rx_hw = 1; tx_dead = 0; clk = 0; npend = 0; ntx = 0; rx_kicks = 0; nlines = 0; last_rx_index = 0xffff;
	CHECK(obtb_ring0_build(page, IOVA) > 0);
	st32(page + OBTB_R0_RXD + 8, 20u | 1u << 12 | OBTB_R0_D_DONE); /* RX 0 consumed by the read */
	sim = fabsim_create(&OPS);
	host = fabsim_preset_host(sim);
	for (a = 1; a <= 2; a++) {
		fabsim_add_lane_caps(sim, host, a, 2, 0xe);
		fabsim_lock_adapter(sim, host, a);
	}
	fabsim_set_dual(sim, host, 1, 2);
	if (!chain)
		return;
	ts5 = fabsim_preset_ts5(sim, host);
	for (a = 1; a <= 4; a++)
		fabsim_add_lane_caps(sim, ts5, a, 2, 0xe);
	fabsim_set_dual(sim, ts5, 1, 2);
	fabsim_set_dual(sim, ts5, 3, 4);
	fabsim_link_lanes(sim, host, 1, ts5, 1, 2);
	fabsim_link_lanes(sim, host, 2, ts5, 2, 2);
	xdr = fabsim_preset_xdr(sim, ts5, 3);
	fabsim_link_lanes(sim, ts5, 3, xdr, 1, 2);
	xdr2 = fabsim_preset_xdr(sim, xdr, 3);
	fabsim_link_lanes(sim, xdr, 3, xdr2, 1, 2);
}

static void host_static(struct obcm_host_static *hs)
{
	memset(hs, 0, sizeof *hs);
	hs->vid = 0x05ac; hs->did = 0x2012; hs->spec_version = 0x40;
	hs->link_width_default = 0x00020100; hs->link_speed_default = 0x000e0e00;
	hs->nports = 11; hs->portmap = adt_portmap; hs->port_defaults = adt_defaults;
	hs->drom = adt_drom1; hs->drom_len = sizeof adt_drom1;
}

static int has_line(const char *s)
{
	unsigned i;

	for (i = 0; i < nlines; i++)
		if (strstr(lines[i], s))
			return 1;
	return 0;
}

/* the USB3 tunnel of obtb_u3 on the enumerated chain: paths to route 0x1, both adapters enabled (device first), U0 wait bounded, close in reverse */
static void t_u3(struct obtb_cm *m, struct obcm_enum *e)
{
	struct obtb_u3 u;
	uint32_t cs4 = 0;
	uint64_t t0;
	int r;

	fabsim_add_adapter_cap(sim, 0, 4, 4, 0x20); /* USB3 adapters get an adapter capability (id 4): host a4, TS5 a20 */
	fabsim_add_adapter_cap(sim, 1, 20, 4, 0x20);
	/* the chain below the dock: dock a21 > XDR1 a20, XDR1 a21 > XDR2 a20 (USB3 down adapter of the first port pair is the first down adapter) */
	fabsim_add_adapter_cap(sim, 1, 21, 4, 0x20);
	fabsim_add_adapter_cap(sim, 2, 20, 4, 0x20);
	fabsim_add_adapter_cap(sim, 2, 21, 4, 0x20);
	fabsim_add_adapter_cap(sim, 3, 20, 4, 0x20);
	nlines = 0;
	r = obtb_u3_open(m, e, NULL, &u);
	CHECK(r == 0 && u.open && u.enabled && u.ha && u.da && u.nx == 2);
	CHECK(has_line("TBV U3TUN LINK PASS") && u.x[0].dev_idx == 2 && u.x[0].src_idx == 1 && u.x[0].ha == 21 && u.x[0].da == 20);
	CHECK(u.x[1].dev_idx == 3 && u.x[1].src_idx == 2 && u.x[1].ha == 21 && u.x[1].da == 20);
	CHECK(has_line("TBV U3TUN PASS"));
	CHECK(has_line("obtb: u3: enable d"));
	t0 = clk;
	r = obtb_u3_wait_u0(m, &u, 20000, &cs4); /* the fake never reaches U0: bounded */
	CHECK(r == TB_ERR_TIMEOUT && clk - t0 >= 20000 && clk - t0 < 40000);
	r = obtb_u3_close(m, &u);
	CHECK(r == 0 && !u.open && !u.enabled && !u.t && u.nx == 0);
	CHECK(has_line("obtb: u3 link r") && has_line("obtb: u3: disable h") && has_line("obtb: u3: paths closed r=0"));
}

/* the PCIe tunnel of obtb_pcie (P2c): paths host a3 -> route 0x1 a9, host adapter enabled first, then the device adapter; close in the same order, paths closed */
static void t_pcie(struct obtb_cm *m, struct obcm_enum *e)
{
	struct obtb_pcie p;
	int r;

	fabsim_add_adapter_cap(sim, 0, 3, 4, 0x20); /* PCIe adapters get an adapter capability (id 4): host a3, TS5 a9 */
	fabsim_add_adapter_cap(sim, 1, 9, 4, 0x20);
	/* the chain below the dock: dock a10 > XDR1 a9, XDR1 a10 > XDR2 a9 (hierarchical links, HW H0 capture) */
	fabsim_add_adapter_cap(sim, 1, 10, 4, 0x20);
	fabsim_add_adapter_cap(sim, 2, 9, 4, 0x20);
	fabsim_add_adapter_cap(sim, 2, 10, 4, 0x20);
	fabsim_add_adapter_cap(sim, 3, 9, 4, 0x20);
	nlines = 0;
	r = obtb_pcie_open(m, e, NULL, &p);
	CHECK(r == 0 && p.open && p.enabled && p.ha == 3 && p.da == 9 && p.dev_route == 0x1 && p.nx == 2);
	CHECK(has_line("TBV PCIETUN LINK PASS") && p.x[0].dev_idx == 2 && p.x[0].ha == 10 && p.x[0].da == 9 && p.x[1].dev_idx == 3 && p.x[1].src_idx == 2 && p.x[1].ha == 10);
	CHECK(has_line("TBV PCIETUN PASS") && has_line("obtb: pcie: enable h3=") && has_line("obtb: pcie: path 0 type "));
	r = obtb_pcie_close(m, &p);
	CHECK(r == 0 && !p.open && !p.enabled && !p.t && p.nx == 0);
	CHECK(has_line("obtb: pcie link r") && has_line("obtb: pcie: disable h3=") && has_line("obtb: pcie: paths closed r=0"));
	/* closing again, and a topology without the adapters, are harmless */
	CHECK(obtb_pcie_close(m, &p) == 0);
	/* both tunnels of one enumeration on ONE model (the op 0x33 credit negotiation and the HopID allocation are per model): each closes, the model stays */
	{
		struct obtb_u3 u;
		struct obcm_tun_opts o;
		struct obcm_tun *t;

		fabsim_add_adapter_cap(sim, 0, 4, 4, 0x20);
		fabsim_add_adapter_cap(sim, 1, 20, 4, 0x20);
		memset(&o, 0, sizeof o);
		t = obcm_tun_create(e, &o);
		CHECK(t != NULL);
		r = obtb_pcie_open(m, e, t, &p);
		CHECK(r == 0 && p.t == t && !p.own_t);
		r = obtb_u3_open(m, e, t, &u);
		CHECK(r == 0 && u.t == t && !u.own_t && u.id != p.id);
		CHECK(obtb_u3_close(m, &u) == 0 && u.t == NULL);
		CHECK(obtb_pcie_close(m, &p) == 0 && p.t == NULL);
		obcm_tun_destroy(t);
	}
}

/* TB5 default plan: DpMaxTunnels defaults to 2 (both XDR of the dock); the scan limit is what the EL2 display service has free on top of what is bound, capped by
 * DpMaxTunnels and by the four pipes. With no dock / one XDR / one free pipe nothing more is asked for than exists. */
static void t_dp_limit(void)
{
	CHECK(OBTB_DP_MAX_TUNNELS_DEFAULT == 2u);
	CHECK(obtb_dp_limit(0, 4, OBTB_DP_MAX_TUNNELS_DEFAULT) == 2); /* two XDR: both tunnels, though four pipes are free */
	CHECK(obtb_dp_limit(0, 1, OBTB_DP_MAX_TUNNELS_DEFAULT) == 1); /* one free pipe: one tunnel */
	CHECK(obtb_dp_limit(0, 0, OBTB_DP_MAX_TUNNELS_DEFAULT) == 0); /* no pipe: nothing */
	CHECK(obtb_dp_limit(1, 3, OBTB_DP_MAX_TUNNELS_DEFAULT) == 2); /* one bound already: the limit counts it */
	CHECK(obtb_dp_limit(2, 2, OBTB_DP_MAX_TUNNELS_DEFAULT) == 2); /* both bound: the same limit, nothing new opens */
	CHECK(obtb_dp_limit(0, 4, 1) == 1);                           /* the old default, still reachable by the lab value */
	CHECK(obtb_dp_limit(0, 9, 99) == OBTB_DP_MAX);                /* never above the four pipes */
	CHECK(obtb_dp_limit(3, 9, 99) == OBTB_DP_MAX);
}

/* the DP tunnels of obtb_dp on the enumerated chain (plan WIN-DP 3): host DP-INs 5, 6, 9, 10; DP OUTs nearest first; a tunnel only to a DP OUT
 * that shows a sink; CMHS and the capability exchange before the paths; HPD at the DP-IN bounded, a missing HPD undoes the tunnel; a busy
 * DP-IN is skipped; a stuck CMHS opens no paths; the scan is idempotent and honours the limit; a lost router forgets its tunnel. */
#define DPC 0x20u
static void t_dp(struct obtb_cm *m, struct obcm_enum *e)
{
	static const unsigned dpin[4] = {5, 6, 9, 10}, outs[3] = {11, 12, 19};
	struct obtb_dp_out c[16];
	struct obcm_tun_opts o;
	struct obcm_tun *t;
	struct obtb_dp d;
	uint8_t in[8];
	unsigned i, r, n, slot, dd = 0;
	uint64_t t0;

	for (i = 0; i < 4; i++)
		fabsim_add_dp_cap(sim, 0, dpin[i], DPC);
	for (r = 1; r <= 3; r++)
		for (i = 0; i < 3; i++)
			fabsim_add_dp_cap(sim, (int)r, outs[i], DPC);
	sim->r[0].ad[5].cs[DPC + 4] = 0x12345678u;  /* host DP-IN local caps */
	sim->r[2].ad[11].cs[DPC + 4] = 0x0abcdef0u; /* XDR1 DP OUT local caps */
	sim->r[2].ad[11].cs[DPC + 2] = OBTB_DP_HPD; /* sinks behind XDR1 a11 and XDR2 a11, none behind the dock */
	sim->r[3].ad[11].cs[DPC + 2] = OBTB_DP_HPD;
	sim->r[0].ad[5].cs[DPC + 2] = OBTB_DP_HPD;  /* HPD at DP-IN 5 only, for now */

	n = obtb_dp_dpins(&e->rt[0], in, 8);
	CHECK(n == 4 && in[0] == 5 && in[1] == 6 && in[2] == 9 && in[3] == 10);
	n = obtb_dp_outs(e, c, 16);
	CHECK(n == 9 && c[0].idx == 1 && c[0].adp == 11 && c[2].adp == 19 && c[3].idx == 2 && c[3].adp == 11 && c[3].route == 0x301 &&
	      c[6].idx == 3 && c[6].route == 0x30301);
	CHECK(obtb_dp_outs(e, c, 2) == 2 && c[1].idx == 1 && c[1].adp == 12);

	memset(&o, 0, sizeof o);
	t = obcm_tun_create(e, &o);
	CHECK(t != NULL);
	obtb_dp_init(&d, t);
	d.timeout_us[0] = d.timeout_us[1] = 20000;
	nlines = 0;
	t0 = clk;
	CHECK(obtb_dp_scan(m, e, &d, 4) == 1);
	CHECK(clk - t0 >= 20000 && clk - t0 < 60000); /* the missing HPD at DP-IN 6 waited for its ceiling, once */
	CHECK(has_line("TBV DPTUN PASS id=") && has_line("in=a5 out=301:ab hpd=1"));
	CHECK(has_line("TBV DPTUN FAIL stage=hpd in=a6 out=30301:ab"));
	CHECK(obtb_dp_count(&d) == 1 && obtb_dp_find(&d, 2, 11) == 0 && obtb_dp_find(&d, 3, 11) < 0);
	CHECK(sim->r[2].ad[11].cs[DPC + 5] == 0x12345678u && sim->r[0].ad[5].cs[DPC + 5] == 0x0abcdef0u); /* OUT remote = IN local and back */
	CHECK((sim->r[0].ad[5].cs[DPC] & (OBTB_DP_VE | OBTB_DP_AE)) == (OBTB_DP_VE | OBTB_DP_AE));
	CHECK((sim->r[2].ad[11].cs[DPC] & (OBTB_DP_VE | OBTB_DP_AE)) == (OBTB_DP_VE | OBTB_DP_AE));
	CHECK(((sim->r[0].ad[5].cs[DPC] >> 16) & 0x7ffu) == t->tun[d.tun[0].id].dp_video_hop && t->tun[d.tun[0].id].dp_video_hop >= 8);
	CHECK((sim->r[0].ad[6].cs[DPC] & (OBTB_DP_VE | OBTB_DP_AE)) == 0 && (sim->r[3].ad[11].cs[DPC] & (OBTB_DP_VE | OBTB_DP_AE)) == 0);
	CHECK(!d.tun[1].used && d.tun[1].stage && !strcmp(d.tun[1].stage, "hpd"));

	sim->r[0].ad[6].cs[DPC + 2] = OBTB_DP_HPD;  /* the second XDR's HPD arrives: the next event's scan opens it on DP-IN 6 */
	nlines = 0;
	CHECK(obtb_dp_scan(m, e, &d, 4) == 1 && obtb_dp_count(&d) == 2 && has_line("in=a6 out=30301:ab hpd=1"));
	CHECK(obtb_dp_scan(m, e, &d, 4) == 0 && obtb_dp_count(&d) == 2); /* idempotent */

	/* a router lost below XDR1: XDR2's tunnel forgotten, its DP-IN off; the paths go with obcm_tun_router_lost */
	slot = (unsigned)obtb_dp_find(&d, 3, 11);
	n = d.tun[slot].id;
	CHECK(d.tun[(unsigned)obtb_dp_find(&d, 2, 11)].k == 0 && d.tun[slot].k == 1 && d.tun[slot].dpin == 6); /* k = position in the dpins order (a5, a6) */
	CHECK(d.tun[slot].display == 0);
	d.tun[slot].display = 2; /* the worker bound XDR2 to display 2 */
	CHECK(obtb_dp_drop_below(m, e, &d, 3, &dd) == 1 && dd == (1u << 2));
	CHECK(obtb_dp_drop_below(m, e, &d, 3, &dd) == 0 && dd == 0); /* nothing left below: the mask is cleared */
	CHECK(obtb_dp_drop_below(m, e, &d, 3, NULL) == 0); /* NULL mask accepted */
	CHECK(obtb_dp_count(&d) == 1 && obtb_dp_find(&d, 3, 11) < 0);
	CHECK((sim->r[0].ad[6].cs[DPC] & (OBTB_DP_VE | OBTB_DP_AE)) == 0);
	CHECK(obcm_tun_router_lost(t, 3) >= 1 && !t->tun[n].used);

	/* limit: one display pipe left busy elsewhere -> nothing more opens */
	CHECK(obtb_dp_scan(m, e, &d, 1) == 0);
	/* close XDR1; DP-IN 5 in use by someone else (VE) -> skipped, XDR1 gets DP-IN 6 */
	CHECK(obtb_dp_close(m, &d, (unsigned)obtb_dp_find(&d, 2, 11)) == 0 && obtb_dp_count(&d) == 0);
	CHECK((sim->r[0].ad[5].cs[DPC] & (OBTB_DP_VE | OBTB_DP_AE)) == 0 && (sim->r[2].ad[11].cs[DPC] & (OBTB_DP_VE | OBTB_DP_AE)) == 0);
	sim->r[0].ad[5].cs[DPC] |= OBTB_DP_VE;
	nlines = 0;
	CHECK(obtb_dp_open(m, e, &d, 2, 11, &slot) == 0 && d.tun[slot].dpin == 6 && has_line("DP-IN a5 in use by someone else"));
	CHECK(obtb_dp_open(m, e, &d, 2, 11, &slot) == TB_ERR_INVAL); /* one tunnel per DP OUT */
	CHECK(obtb_dp_close(m, &d, (unsigned)obtb_dp_find(&d, 2, 11)) == 0);
	sim->r[0].ad[5].cs[DPC] &= ~OBTB_DP_VE;

	/* an unbound tunnel (display 0) is dropped and reports no display */
	CHECK(obtb_dp_open(m, e, &d, 2, 11, &slot) == 0 && d.tun[slot].dpin == 5 && d.tun[slot].k == 0 && d.tun[slot].display == 0);
	CHECK(obtb_dp_drop_below(m, e, &d, 2, &dd) == 1 && dd == 0 && obtb_dp_find(&d, 2, 11) < 0);
	CHECK(obcm_tun_router_lost(t, 2) >= 1);

	/* CMHS never completes: bounded, no paths opened, nothing left enabled */
	sim->r[2].ad[11].cmhs_hang = 1;
	nlines = 0;
	t0 = clk;
	CHECK(obtb_dp_open(m, e, &d, 2, 11, &slot) == TB_ERR_TIMEOUT && !d.tun[slot].used && !strcmp(d.tun[slot].stage, "cmhs"));
	CHECK(clk - t0 >= 20000 && clk - t0 < 40000 && has_line("TBV DPTUN FAIL stage=cmhs"));
	for (i = 0; i < OBCM_TUN_MAX; i++)
		CHECK(!t->tun[i].used);
	sim->r[2].ad[11].cmhs_hang = 0;
	/* not a DP OUT / no such router */
	CHECK(obtb_dp_open(m, e, &d, 2, 9, &slot) == TB_ERR_INVAL && obtb_dp_open(m, e, &d, 0, 5, &slot) == TB_ERR_INVAL);
	obcm_tun_destroy(t);
}

static void t_chain(void)
{
	struct obtb_cm m;
	struct obcm_host_static hs;
	struct obcm_enum *e = NULL;
	struct obtb_cm_res res;
	uint8_t f[16];
	struct obcm_plug p;
	struct obcm_notif q;
	unsigned i, acks = 0, nacks = 0, first_write = 0xffff, cs1_write = 0xffff;
	int n;

	world(1);
	host_static(&hs);
	/* a plug event with the CM bit and a notification (0x21) arrive before the enumeration starts (HW tb5-w9f-6 did both) */
	p.route = 0 | OBCM_ROUTE_CM; p.adapter = 5; p.unplug = 0;
	n = obcm_encode_plug(f, sizeof f, &p);
	CHECK(n > 0);
	queue(f, (size_t)n, OBCM_PDF_PLUG_EVENT);
	memset(&q, 0, sizeof q);
	q.route = 0; q.event_code = 0x21; q.adapter = 1;
	n = obcm_encode_notif(f, sizeof f, &q);
	CHECK(n > 0);
	queue(f, (size_t)n, OBCM_PDF_NOTIFICATION);
	obtb_cm_init(&m, &IO, &OPS, page, IOVA, 0x00010001u);
	/* indices go on from the router-0 read: TX producer 1, RX tail 1, descriptors 4..7 posted, RX doorbell = 0 */
	CHECK(m.tx == 1 && m.rx_tail == 1 && m.rx_head == 0 && rx_kicks == 1 && last_rx_index == 0);
	for (i = 4; i < 8; i++)
		CHECK(ld32(page + OBTB_R0_RXD + 16 * i) == (uint32_t)(IOVA + OBTB_R0_RXB + 256 * i));
	CHECK(obtb_cm_enum(&m, &hs, 0, 0, &e, &res) == 0);
	CHECK(res.h7 && res.h8 && res.devs == 3 && res.stage == NULL && e);
	CHECK(res.vid == 0x8087 && res.did == 0x5786);
	CHECK(has_line("TBV H7 PASS route=0x1 vid=8087 did=5786; TBV H8 PASS routers=3 "));
	CHECK(has_line("cable word not written"));
	/* acks: the plug ack (pdf 3) has route bit 63 clear; the notification ack (pdf 4) is the 12-byte route header */
	for (i = 0; i < ntx; i++) {
		if (txl[i].pdf == OBCM_PDF_NOTIFICATION) {
			CHECK(txl[i].n >= 12 && !(be32(txl[i].f) & 0x80000000u) && txl[i].f[11] == 7);
			acks++;
		}
		if (txl[i].pdf == OBCM_PDF_ERROR_ACK) {
			CHECK(txl[i].n == 12 && be32(txl[i].f + 8) == obcm_crc32c(txl[i].f, 8));
			nacks++;
		}
		if (txl[i].pdf == OBCM_PDF_WRITE && first_write == 0xffff)
			first_write = i;
		if (txl[i].pdf == OBCM_PDF_WRITE && cs1_write == 0xffff && (be32(txl[i].f + 8) & 0x1fff) == OBCM_ROUTER_CS_1 &&
		    ((be32(txl[i].f + 8) >> 25) & 3) == OBCM_SPACE_ROUTER && be32(txl[i].f + 4) == 0)
			cs1_write = i;
	}
	CHECK(acks == 1 && nacks == 1 && m.nplug >= 1 && m.nnotif == 1);
	/* the host configure (CS_1..4 with CS_3 V, CM version 0x20) is the first write, 4 dwords */
	CHECK(first_write == cs1_write && ((be32(txl[cs1_write].f + 8) >> 13) & 0x3f) == 4);
	CHECK(be32(txl[cs1_write].f + 12 + 8) & OBCM_CS3_VALID);
	CHECK(((be32(txl[cs1_write].f + 12 + 12) >> 8) & 0xff) == 0x20);
	CHECK(has_line("TMU inside the enumeration (before CV, macOS order): on"));
	CHECK(has_line("enum: tmu host_cap "));
	t_u3(&m, e);
	t_pcie(&m, e);
	t_dp_limit();
	t_dp(&m, e);
	obtb_cm_release(&m, e);
	fabsim_destroy(sim);
	CHECK(allocs == frees);
}

static void t_no_device(void)
{
	struct obtb_cm m;
	struct obcm_host_static hs;
	struct obcm_enum *e = (struct obcm_enum *)1;
	struct obtb_cm_res res;
	uint64_t t0;

	/* nothing behind the host: the link wait ends at its ceiling, route 0x1 does not answer -> H7 FAIL stage=device-read, no context */
	world(0);
	host_static(&hs);
	obtb_cm_init(&m, &IO, &OPS, page, IOVA, 0x00010001u);
	t0 = clk;
	CHECK(obtb_cm_enum(&m, &hs, 0, 0, &e, &res) != 0);
	CHECK(!res.h7 && !res.h8 && e == NULL && res.stage && strcmp(res.stage, "device-read") == 0);
	CHECK(clk - t0 >= OBTB_CM_LINK_US && clk - t0 < OBTB_CM_LINK_US + 2000000u);
	CHECK(has_line("TBV H7 FAIL stage=device-read"));
	fabsim_destroy(sim);
}

static void t_stuck(void)
{
	struct obtb_cm m;
	struct obcm_host_static hs;
	struct obcm_enum *e = NULL;
	struct obtb_cm_res res;
	unsigned before;

	/* a TX that never completes: bounded (100 ms), latched, nothing more is sent */
	world(1);
	host_static(&hs);
	obtb_cm_init(&m, &IO, &OPS, page, IOVA, 0x00010001u);
	tx_dead = 1;
	CHECK(obtb_cm_enum(&m, &hs, 0, 0, &e, &res) != 0 && !res.h7 && e == NULL && m.stuck);
	CHECK(has_line("tx stuck") && strcmp(res.stage, "host-read") == 0);
	before = ntx;
	CHECK(obtb_cm_tx(&m, page, 16, 1) == TB_ERR_TIMEOUT && ntx == before);
	fabsim_destroy(sim);
}

/* EVENTS-PORTS plan B: hot-plug through the obcm_event hooks of core/obtb_ev.c on the enumerated chain with both tunnel kinds on one model.
 * An XDR1 unplug at the dock (fabsim: TS5 adapter 3) arrives as a plug event frame on ring 0, goes through obtb_cm's side() into obcm_event,
 * whose run forgets the link tunnels of XDR1 and XDR2 (no config I/O to them) and drops the routers; the replug brings the routers back and the
 * topology hook opens their link tunnels again. A host primary-lane unplug asks for a power-down (the worker's teardown). The transaction RX wait
 * goes through io->wait_rx when the platform gives one. */
static void t_events(void)
{
	struct obtb_cm m;
	struct obcm_host_static hs;
	struct obcm_enum *e = NULL;
	struct obtb_cm_res res;
	struct obcm_tun_opts o;
	struct obcm_tun *t;
	struct obtb_u3 u;
	struct obtb_pcie p;
	struct obtb_ev_topo tp;
	struct obcm_ev_hooks hk;
	struct obcm_ev *ev;
	unsigned frames;
	int r;

	world(1);
	host_static(&hs);
	n_waits = 0;
	obtb_cm_init(&m, &IO_W, &OPS, page, IOVA, 0x00010001u);
	CHECK(obtb_cm_enum(&m, &hs, 0, 0, &e, &res) == 0 && e);
	fabsim_add_adapter_cap(sim, 0, 4, 4, 0x20);
	fabsim_add_adapter_cap(sim, 1, 20, 4, 0x20);
	fabsim_add_adapter_cap(sim, 1, 21, 4, 0x20);
	fabsim_add_adapter_cap(sim, 2, 20, 4, 0x20);
	fabsim_add_adapter_cap(sim, 2, 21, 4, 0x20);
	fabsim_add_adapter_cap(sim, 3, 20, 4, 0x20);
	fabsim_add_adapter_cap(sim, 0, 3, 4, 0x20);
	fabsim_add_adapter_cap(sim, 1, 9, 4, 0x20);
	fabsim_add_adapter_cap(sim, 1, 10, 4, 0x20);
	fabsim_add_adapter_cap(sim, 2, 9, 4, 0x20);
	fabsim_add_adapter_cap(sim, 2, 10, 4, 0x20);
	fabsim_add_adapter_cap(sim, 3, 9, 4, 0x20);
	memset(&o, 0, sizeof o);
	t = obcm_tun_create(e, &o);
	CHECK(t != NULL);
	CHECK(obtb_u3_open(&m, e, t, &u) == 0 && u.nx == 2);
	CHECK(obtb_pcie_open(&m, e, t, &p) == 0 && p.nx == 2);
	memset(&tp, 0, sizeof tp);
	tp.m = &m; tp.e = e; tp.u3 = &u; tp.pcie = &p; tp.tunnels = 1;
	obtb_ev_hooks(&hk, &tp);
	ev = obcm_ev_create(e, t, &hk, NULL);
	CHECK(ev != NULL);
	m.ev = ev;
	/* sync on a complete model opens nothing */
	CHECK(obtb_u3_sync(&m, e, &u) == 0 && obtb_pcie_sync(&m, e, &p) == 0);
	/* unplug of XDR1 at the dock */
	CHECK(fabsim_unplug(sim, 1, 3) == TB_OK);
	frames = m.ev_frames;
	deliver(); /* the fake NHI writes the event frame into a posted RX descriptor */
	obtb_cm_drain(&m);
	CHECK(m.ev_frames > frames && obcm_ev_pending(ev) >= 1);
	nlines = 0;
	r = obcm_ev_run(ev);
	CHECK(r >= 1 && tp.n_inval == 1 && tp.n_unplug >= 1);
	CHECK(u.nx == 0 && p.nx == 0 && u.enabled && p.enabled && tp.n_lost == 4 && tp.pci_changed && tp.tunnels);
	CHECK(obcm_enum_find(e, 0x301) == NULL && obcm_enum_find(e, 0x30301) == NULL && obcm_enum_find(e, 0x1) != NULL);
	CHECK(has_line("obtb: ev: invalidate r1 a3 -> r301: 4 tunnel(s) forgotten") && has_line("u3 link r30301 lost"));
	CHECK(ev->st.tunnels_lost == 4); /* obcm_tun_router_lost released the four link tunnels' paths */
	/* replug: plug event -> the routers come back -> the topology hook opens both kinds of link tunnels again */
	tp.pci_changed = 0;
	CHECK(fabsim_replug(sim, 1, 3) == TB_OK);
	deliver();
	obtb_cm_drain(&m);
	CHECK(obcm_ev_pending(ev) >= 1);
	nlines = 0;
	r = obcm_ev_run(ev);
	CHECK(r >= 1 && tp.n_plug >= 1);
	CHECK(obcm_enum_find(e, 0x301) != NULL && obcm_enum_find(e, 0x30301) != NULL);
	CHECK(u.nx == 2 && p.nx == 2 && tp.n_added == 4 && tp.pci_changed);
	CHECK(u.x[0].dev_route == 0x301 && u.x[1].dev_route == 0x30301 && p.x[0].dev_route == 0x301 && p.x[1].dev_route == 0x30301);
	CHECK(has_line("TBV U3TUN LINK PASS") && has_line("TBV PCIETUN LINK PASS") && has_line("usb3 links +2, pcie links +2"));
	/* the invalidate hook with DP tunnels (hand-made slots: only out_idx / display matter to the drop): the bound one below XDR1 is reported by its
	 * display, the unbound one reports none, the one elsewhere stays; the hook makes no HVC and no wait */
	{
		struct obtb_ev_topo t3;
		struct obcm_ev_hooks h3;
		struct obtb_dp dpm;
		struct obcm_router *x1 = obcm_enum_find(e, 0x301), *x2 = obcm_enum_find(e, 0x30301);

		CHECK(x1 && x2);
		obtb_dp_init(&dpm, t);
		dpm.tun[0].used = 1; dpm.tun[0].out_idx = (unsigned)(x1 - e->rt); dpm.tun[0].out_adp = 11; dpm.tun[0].display = 3;
		dpm.tun[1].used = 1; dpm.tun[1].out_idx = (unsigned)(x2 - e->rt); dpm.tun[1].out_adp = 11; dpm.tun[1].display = 0;
		memset(&t3, 0, sizeof t3);
		t3.m = &m; t3.e = e; t3.dp = &dpm;
		obtb_ev_hooks(&h3, &t3);
		h3.invalidate(h3.ctx, 1, 3);
		CHECK(t3.dp_down == (1u << 3) && t3.n_lost == 2 && !dpm.tun[0].used && !dpm.tun[1].used);
		/* without dp nothing is reported */
		dpm.tun[0].used = 1; dpm.tun[0].out_idx = (unsigned)(x1 - e->rt); dpm.tun[0].display = 3;
		t3.dp = NULL; t3.dp_down = 0;
		h3.invalidate(h3.ctx, 1, 3);
		CHECK(t3.dp_down == 0 && dpm.tun[0].used);
	}
	/* host primary lane unplug: the first tunnels are forgotten too and a power-down is requested (reason 3) */
	CHECK(fabsim_unplug(sim, 0, 1) == TB_OK);
	deliver();
	obtb_cm_drain(&m);
	r = obcm_ev_run(ev);
	CHECK(tp.pd_reason == OBCM_PD_HOST_PRIMARY_UNPLUG && ev->down && !u.enabled && !p.enabled && !tp.tunnels && u.nx == 0 && p.nx == 0);
	/* a plug with no first tunnels: the worker is told to build them */
	{
		struct obtb_ev_topo t2 = tp;
		struct obcm_ev_hooks h2;

		t2.tunnels = 0; t2.need_tunnels = 0;
		obtb_ev_hooks(&h2, &t2);
		h2.topology(h2.ctx, 0, 1, 0);
		CHECK(t2.need_tunnels == 1);
	}
	/* a transaction without an answer waits through io->wait_rx (the RX0 interrupt), bounded by the transaction ceiling */
	{
		uint8_t rq[12] = {0}, rs[64], rp = 0;
		size_t rl = 0;
		uint64_t t0 = clk;

		n_waits = 0;
		m.stuck = 0;
		CHECK(obtb_cm_xfer(&m, rq, sizeof rq, 9, rs, sizeof rs, &rl, &rp, 1000) == TB_ERR_TIMEOUT && n_waits > 0 && clk - t0 >= 1000);
	}
	m.ev = NULL;
	obcm_ev_destroy(ev);
	CHECK(obtb_u3_close(&m, &u) == 0 && obtb_pcie_close(&m, &p) == 0);
	obcm_tun_destroy(t);
	obtb_cm_release(&m, e);
	fabsim_destroy(sim);
}

/* A Studio Display XDR plugged into the laptop with no dock: ONE device router (the display's own, route 0x1). The words and the expected log lines
 * are those of the recorded run of 2026-12-25 on port 3 (data status 0x98800011, router 8087:5786 up=1 max=23), where the bring-up was undone because
 * H8 wanted the dock's three routers. All three tunnels end on that router: PCIe a3 > a9, USB3 a4 > a20, DP a5 > a11, two hops each, no link tunnels. */
static void t_direct(void)
{
	struct obtb_cm m;
	struct obcm_host_static hs;
	struct obcm_enum *e = NULL;
	struct obtb_cm_res res;
	struct obcm_tun_opts o;
	struct obcm_tun *t;
	struct obtb_u3 u;
	struct obtb_pcie p;
	struct obtb_dp d;
	struct obtb_ev_topo tp;
	struct obcm_ev_hooks hk;
	struct obcm_ev *ev;
	struct obcm_plug pl;
	uint8_t f[16];
	unsigned i, a, stale;
	int host = 0, xdr, n;

	world(0);
	xdr = fabsim_preset_xdr(sim, host, 1);
	CHECK(xdr == 1);
	fabsim_link_lanes(sim, host, 1, xdr, 1, 2);
	fabsim_link_lanes(sim, host, 2, xdr, 2, 2);
	host_static(&hs);
	obtb_cm_init(&m, &IO_W, &OPS, page, IOVA, 0x00010001u);
	CHECK(obtb_cm_enum(&m, &hs, 1, 0x98800011u, &e, &res) == 0);
	CHECK(e && res.h7 && res.h8 && res.devs == 1 && res.stage == NULL && !strcmp(res.ids, " 1=8087:5786"));
	CHECK(has_line("TBV H7 PASS route=0x1 vid=8087 did=5786; TBV H8 PASS routers=1 1=8087:5786 r=0"));
	CHECK(has_line("router 1 route=0x1 depth=1 vid=8087 did=5786 up=1 max=23 v2=1 drom=1") && has_line("configured=1"));
	CHECK(has_line("router 1 adapters pcie-up=9 usb3-up=20 dp-out=11,12,19"));
	/* a router that did not reach the configured state is no topology */
	CHECK(obtb_cm_topo_ok(e) == 1);
	e->rt[1].configured = 0;
	CHECK(obtb_cm_topo_ok(e) == 0);
	e->rt[1].configured = 1;

	fabsim_add_adapter_cap(sim, 0, 3, 4, 0x20);
	fabsim_add_adapter_cap(sim, 0, 4, 4, 0x20);
	fabsim_add_adapter_cap(sim, 1, 9, 4, 0x20);
	fabsim_add_adapter_cap(sim, 1, 20, 4, 0x20);
	for (a = 5; a <= 6; a++)
		fabsim_add_dp_cap(sim, 0, a, DPC);
	fabsim_add_dp_cap(sim, 1, 11, DPC);
	fabsim_add_dp_cap(sim, 1, 12, DPC);
	fabsim_add_dp_cap(sim, 1, 19, DPC);
	memset(&o, 0, sizeof o);
	t = obcm_tun_create(e, &o);
	CHECK(t != NULL);
	/* the driver's order: USB3, DP, PCIe, on one model */
	CHECK(obtb_u3_open(&m, e, t, &u) == 0 && u.ha == 4 && u.da == 20 && u.dev_route == 0x1 && u.nx == 0);
	obtb_dp_init(&d, t);
	d.timeout_us[0] = d.timeout_us[1] = 20000;
	nlines = 0;
	CHECK(obtb_dp_scan(&m, e, &d, 2) == 0 && has_line("obtb: dp: scan outs=3 without-tunnel=3 sinks=0 opened=0")); /* the panel is still asleep */
	CHECK(obtb_pcie_open(&m, e, t, &p) == 0 && p.ha == 3 && p.da == 9 && p.dev_route == 0x1 && p.nx == 0);

	memset(&tp, 0, sizeof tp);
	tp.m = &m; tp.e = e; tp.u3 = &u; tp.pcie = &p; tp.dp = &d; tp.tunnels = 1;
	obtb_ev_hooks(&hk, &tp);
	ev = obcm_ev_create(e, t, &hk, NULL);
	CHECK(ev != NULL);
	m.ev = ev;
	/* the panel wakes: its HPD comes as a plug event of the DP OUT adapter, not of a lane */
	sim->r[1].ad[11].cs[DPC + 2] = OBTB_DP_HPD;
	sim->r[0].ad[5].cs[DPC + 2] = OBTB_DP_HPD;
	pl.route = 1 | OBCM_ROUTE_CM; pl.adapter = 11; pl.unplug = 0;
	n = obcm_encode_plug(f, sizeof f, &pl);
	CHECK(n > 0);
	queue(f, (size_t)n, OBCM_PDF_PLUG_EVENT);
	deliver();
	obtb_cm_drain(&m);
	stale = ev->st.stale;
	CHECK(obcm_ev_run(ev) == 1 && tp.need_dp_scan == 1 && tp.n_dp_out == 1 && tp.n_plug == 0 && !tp.pd_reason && ev->st.stale == stale);
	CHECK(obtb_dp_scan(&m, e, &d, 2) == 1 && has_line("in=a5 out=1:ab hpd=1") && obtb_dp_count(&d) == 1);
	CHECK(d.tun[0].k == 0 && d.tun[0].dpin == 5 && d.tun[0].out_route == 0x1 && d.tun[0].out_adp == 11);
	for (i = 0; i < 3; i++) { /* video, AUX Tx, AUX Rx: host and display only */
		const struct obcm_path *pp = &t->tun[d.tun[0].id].path[i];

		CHECK(pp->nhops == 2 && pp->hop[0].router + pp->hop[1].router == 1 && pp->hop[0].out_adp == 1 && pp->hop[1].in_adp == 1);
	}
	CHECK(t->tun[d.tun[0].id].path[0].hop[0].nfc == 5 && t->tun[d.tun[0].id].path[0].hop[1].nfc == 14); /* source and last hop credits, no middle hop */
	CHECK(obtb_dp_scan(&m, e, &d, 2) == 0 && obtb_dp_count(&d) == 1); /* the second look after the arming opens nothing twice */
	/* HPD gone (a sleeping panel): no scan, no teardown; another non-lane adapter stays a stale event */
	tp.need_dp_scan = 0;
	CHECK(obcm_ev_post(ev, 1, 11, 1) == 1 && obcm_ev_run(ev) == 1 && !tp.need_dp_scan && obtb_dp_count(&d) == 1);
	CHECK(obcm_ev_post(ev, 1, 20, 0) == 1 && obcm_ev_run(ev) == 1 && ev->st.stale == stale + 1 && tp.n_dp_out == 2);

	/* the cable is pulled: every tunnel forgotten, the bound display reported, the port's teardown asked for */
	d.tun[0].display = 1;
	CHECK(fabsim_unplug(sim, 0, 1) == TB_OK);
	deliver();
	obtb_cm_drain(&m);
	CHECK(obcm_ev_run(ev) >= 1 && tp.pd_reason == OBCM_PD_HOST_PRIMARY_UNPLUG && tp.dp_down == (1u << 1));
	CHECK(!u.enabled && !p.enabled && obtb_dp_count(&d) == 0 && tp.n_lost == 3 && !tp.tunnels);
	m.ev = NULL;
	obcm_ev_destroy(ev);
	CHECK(obtb_u3_close(&m, &u) == 0 && obtb_pcie_close(&m, &p) == 0);
	obcm_tun_destroy(t);
	obtb_cm_release(&m, e);
	fabsim_destroy(sim);
	CHECK(allocs == frees);
}

int main(void)
{
	t_chain();
	t_direct();
	t_events();
	t_no_device();
	t_stuck();
	if (fails)
		printf("test_obtb_cm: %d failures\n", fails);
	else
		printf("test_obtb_cm: ok\n");
	return fails != 0;
}
