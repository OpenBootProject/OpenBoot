/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: dp_seq.c
/* Host test of dp_seq.c with a fake MMIO. Goldens are written by hand from the observed behaviour of the reference system
 * (arithmetic cross-checked with a separate python one-liner, not with the code under
 * test). The central safety check: with the tunnel-use count at 0 every dpin / dpxbar entry point is refused
 * and the fake counts ZERO register accesses (macOS registersAccessible). */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "dp_seq.h"

#define XB 0x2ab24c000ull /* atc1 dpxbar, ADT */
#define DP 0x2a9e58000ull /* atc1 dpin1 */
#define DP0 0x2a9e50000ull

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
#define CHECKEQ(a, b) do { unsigned long long a_ = (a), b_ = (b); if (a_ != b_) { printf("FAIL line %d: %s = 0x%llx, want 0x%llx\n", __LINE__, #a, a_, b_); fails++; } } while (0)

#define MAXW 128
struct fake {
	uint64_t ra[64]; uint32_t rv[64]; int nr;
	uint64_t wa[MAXW]; uint32_t wv[MAXW]; int nw;
	int accesses, delays; uint32_t delay_sum;
	int ack_follow;  /* mirror 0x0c -> 0x10 */
	int flip4;       /* alternate reads of dpin 0x04 */
	uint64_t flip_base; int flip_n;
	uint32_t timeouts;
};
static int slot(struct fake *f, uint64_t a)
{
	int i;
	for (i = 0; i < f->nr; i++) if (f->ra[i] == a) return i;
	f->ra[f->nr] = a; f->rv[f->nr] = 0; return f->nr++;
}
static void setr(struct fake *f, uint64_t a, uint32_t v) { f->rv[slot(f, a)] = v; }
static uint32_t getr(struct fake *f, uint64_t a) { return f->rv[slot(f, a)]; }
static uint32_t f_read(void *c, uint64_t a)
{
	struct fake *f = c;
	f->accesses++;
	if (f->flip4 && a == f->flip_base + 4) return (uint32_t)(f->flip_n++ & 1) ? 3 : 1;
	return getr(f, a);
}
static void f_write(void *c, uint64_t a, uint32_t v)
{
	struct fake *f = c;
	f->accesses++;
	if (f->nw < MAXW) { f->wa[f->nw] = a; f->wv[f->nw] = v; f->nw++; }
	setr(f, a, v);
	if (f->ack_follow && (a & 0x3fff) == 0x0c) setr(f, a + 4, v & 1);
}
static int f_poll(void *c, uint64_t a, uint32_t m, uint32_t w, uint32_t t)
{
	struct fake *f = c;
	(void)t; f->accesses++;
	return (getr(f, a) & m) == w ? TB_OK : TB_ERR_TIMEOUT;
}
static void f_delay(void *c, uint32_t us) { struct fake *f = c; f->delays++; f->delay_sum += us; }
static struct tb_ops mkops(struct fake *f)
{
	struct tb_ops o;
	memset(&o, 0, sizeof o);
	o.ctx = f; o.read32 = f_read; o.write32 = f_write; o.poll32 = f_poll; o.delay_us = f_delay;
	return o;
}

struct hk { int n; int seq[8]; int opt; int fail_start, fail_open; };
static int h_start(void *c) { struct hk *h = c; h->seq[h->n++] = 1; return h->fail_start ? -7 : 0; }
static int h_open(void *c, unsigned o) { struct hk *h = c; h->seq[h->n++] = 2; h->opt = (int)o; return h->fail_open ? -8 : 0; }
static void h_stop(void *c) { struct hk *h = c; h->seq[h->n++] = 3; }
static void h_close(void *c) { struct hk *h = c; h->seq[h->n++] = 4; }

static void test_pa_and_refusals(void)
{
	struct fake f; struct tb_ops o; struct hk h; struct tb_dpin_hooks hooks; struct tb_dpin d; struct tb_dpxbar x;
	memset(&f, 0, sizeof f); memset(&h, 0, sizeof h); o = mkops(&f);
	hooks.ctx = &h; hooks.start_using_tunnel = h_start; hooks.open_phy_tunnel = h_open;
	hooks.stop_using_tunnel = h_stop; hooks.close_phy_tunnel = h_close;
	/* PAs of the ADT list */
	CHECKEQ(tb_dp_dpxbar_pa(1), 0x2ab24c000ull); CHECKEQ(tb_dp_dpxbar_pa(2), 0x38324c000ull);
	CHECKEQ(tb_dp_dpin_pa(1, 0), 0x2a9e50000ull); CHECKEQ(tb_dp_dpin_pa(1, 3), 0x2a9e70000ull);
	CHECKEQ(tb_dp_dpin_pa(2, 1), 0x381e58000ull); CHECKEQ(tb_dp_dpin_pa(2, 2), 0x381e68000ull);
	/* atc0 (debug link) and atc3 (no ACIO / dpin): nothing can be created or addressed */
	CHECKEQ(tb_dp_dpxbar_pa(0), 0); CHECKEQ(tb_dp_dpin_pa(0, 0), 0); CHECKEQ(tb_dp_dpin_pa(3, 0), 0);
	CHECK(tb_dpin_init(&d, &o, &hooks, DP, 0, 1) == TB_ERR_INVAL);
	CHECK(tb_dpin_init(&d, &o, &hooks, DP, 3, 1) == TB_ERR_INVAL);
	CHECK(tb_dpin_init(&d, &o, &hooks, DP, 1, 4) == TB_ERR_INVAL);
	CHECK(tb_dpxbar_init(&x, &o, XB, 0) == TB_ERR_INVAL);
	CHECK(tb_dpxbar_init(&x, &o, XB, 3) == TB_ERR_INVAL);
	CHECK(tb_dpin_init(&d, &o, &hooks, DP, 1, 1) == TB_OK);
	CHECK(tb_dpxbar_init(&x, &o, XB, 1) == TB_OK);
	tb_dpxbar_pclk_ready(&x, 2, 1);

	/* THE refusal case: tunnel-use count == 0 -> every entry point refuses, zero MMIO access */
	CHECK(!tb_dpin_registers_accessible(&d));
	CHECK(tb_dpin_make_active(&d, 1) == TB_DP_ERR_NOTUNNEL);
	CHECK(tb_dpin_make_active(&d, 0) == TB_DP_ERR_NOTUNNEL);
	{ struct tb_dpin_event ev; CHECK(tb_dpin_irq(&d, &ev) == TB_DP_ERR_NOTUNNEL); }
	CHECK(tb_dpxbar_connect(&x, &d, 1, 1) == TB_DP_ERR_NOTUNNEL);
	CHECK(tb_dpxbar_bring_up(&x, &d, 1, 1, 0x1e) == TB_DP_ERR_NOTUNNEL);
	CHECK(tb_dpxbar_take_down(&x, &d, 1, 1) == TB_DP_ERR_NOTUNNEL);
	CHECK(tb_dpin_tunnel_release(&d) == TB_DP_ERR_BUSY);
	CHECKEQ(f.accesses, 0);
	CHECKEQ(h.n, 0);
	/* the same dpin with a count that came back to 0 refuses again */
	CHECK(tb_dpin_tunnel_acquire(&d) == TB_OK);
	CHECK(tb_dpin_tunnel_release(&d) == TB_OK);
	f.accesses = 0;
	CHECK(tb_dpin_make_active(&d, 1) == TB_DP_ERR_NOTUNNEL);
	CHECK(tb_dpxbar_connect(&x, &d, 1, 1) == TB_DP_ERR_NOTUNNEL);
	CHECKEQ(f.accesses, 0);
}

static void test_tunnel_use(void)
{
	struct fake f; struct tb_ops o; struct hk h; struct tb_dpin_hooks hooks; struct tb_dpin d0, d1;
	memset(&f, 0, sizeof f); memset(&h, 0, sizeof h); o = mkops(&f);
	hooks.ctx = &h; hooks.start_using_tunnel = h_start; hooks.open_phy_tunnel = h_open;
	hooks.stop_using_tunnel = h_stop; hooks.close_phy_tunnel = h_close;
	CHECK(tb_dpin_init(&d0, &o, &hooks, DP0, 1, 0) == TB_OK);
	CHECK(tb_dpin_init(&d1, &o, &hooks, DP, 1, 1) == TB_OK);
	/* 0 -> 1: startUsingTunnel, openTunnel(option 1 for dpin0), IRQ enable 0x08 |= 3 */
	CHECK(tb_dpin_tunnel_acquire(&d0) == TB_OK);
	CHECKEQ(h.n, 2); CHECKEQ(h.seq[0], 1); CHECKEQ(h.seq[1], 2); CHECKEQ(h.opt, 1);
	CHECKEQ(getr(&f, DP0 + 8), 3);
	CHECK(tb_dpin_registers_accessible(&d0));
	/* 2nd reference: count only */
	CHECK(tb_dpin_tunnel_acquire(&d0) == TB_OK); CHECKEQ(h.n, 2); CHECKEQ(d0.tunnel_use, 2);
	CHECK(tb_dpin_tunnel_release(&d0) == TB_OK); CHECKEQ(h.n, 2); CHECKEQ(getr(&f, DP0 + 8), 3);
	/* last release: IRQ off, stop, close */
	CHECK(tb_dpin_tunnel_release(&d0) == TB_OK);
	CHECKEQ(h.n, 4); CHECKEQ(h.seq[2], 3); CHECKEQ(h.seq[3], 4); CHECKEQ(getr(&f, DP0 + 8), 0);
	CHECK(!tb_dpin_registers_accessible(&d0));
	/* dpin1..3 use option 2 */
	h.n = 0;
	CHECK(tb_dpin_tunnel_acquire(&d1) == TB_OK); CHECKEQ(h.opt, 2);
	CHECK(tb_dpin_tunnel_release(&d1) == TB_OK);
	/* failures roll back: start fails -> count 0, no MMIO; open fails -> stop called, count 0, no 0x08 write */
	memset(&h, 0, sizeof h); h.fail_start = 1; f.nw = 0;
	CHECK(tb_dpin_tunnel_acquire(&d1) == -7); CHECKEQ(d1.tunnel_use, 0); CHECKEQ(h.n, 1); CHECKEQ(f.nw, 0);
	memset(&h, 0, sizeof h); h.fail_open = 1;
	CHECK(tb_dpin_tunnel_acquire(&d1) == -8); CHECKEQ(d1.tunnel_use, 0);
	CHECKEQ(h.n, 3); CHECKEQ(h.seq[2], 3); CHECKEQ(f.nw, 0);
}

static void open_dpin(struct tb_dpin *d, struct tb_ops *o, struct tb_dpin_hooks *hk, struct hk *h, uint64_t base, unsigned k)
{
	hk->ctx = h; hk->start_using_tunnel = h_start; hk->open_phy_tunnel = h_open;
	hk->stop_using_tunnel = h_stop; hk->close_phy_tunnel = h_close;
	CHECK(tb_dpin_init(d, o, hk, base, 1, k) == TB_OK);
	CHECK(tb_dpin_tunnel_acquire(d) == TB_OK);
}

static void test_make_active_irq(void)
{
	struct fake f; struct tb_ops o; struct hk h; struct tb_dpin_hooks hk; struct tb_dpin d; struct tb_dpin_event ev;
	memset(&f, 0, sizeof f); memset(&h, 0, sizeof h); o = mkops(&f);
	open_dpin(&d, &o, &hk, &h, DP, 1);
	f.ack_follow = 1; f.nw = 0;
	/* HPD low: refuse activate without touching 0x0c */
	setr(&f, DP + 0x00, 0);
	CHECK(tb_dpin_make_active(&d, 1) == TB_DP_ERR_NOHPD); CHECKEQ(f.nw, 0);
	/* HPD high: 0x0c b0 = 0 (active), ACK follows */
	setr(&f, DP + 0x00, 4); setr(&f, DP + 0x0c, 1); setr(&f, DP + 0x10, 1);
	CHECK(tb_dpin_make_active(&d, 1) == TB_OK); CHECKEQ(getr(&f, DP + 0x0c), 0); CHECK(d.active);
	/* deactivate: 0x0c b0 = 1 */
	CHECK(tb_dpin_make_active(&d, 0) == TB_OK); CHECKEQ(getr(&f, DP + 0x0c), 1); CHECK(!d.active);
	/* no ACK: timeout */
	f.ack_follow = 0; setr(&f, DP + 0x10, 1);
	CHECK(tb_dpin_make_active(&d, 1) == TB_DP_ERR_NOACK);

	/* IRQ: level change + IRQ_HPD, HPD high, cached 0 -> changed */
	f.nw = 0; setr(&f, DP + 0x04, 3); setr(&f, DP + 0x00, 4);
	CHECK(tb_dpin_irq(&d, &ev) == TB_OK);
	CHECK(ev.hpd && ev.hpd_changed && ev.lvlchg && ev.irq_hpd && !ev.plug && !ev.unplug);
	CHECKEQ(f.nw, 2); CHECKEQ(f.wa[0], DP + 4); CHECKEQ(f.wv[0], 3); CHECKEQ(f.wa[1], DP + 0); CHECKEQ(f.wv[1], 4);
	/* same level again with IRQ_HPD only: no 0x00 write-back, hpd_changed 0 */
	f.nw = 0; setr(&f, DP + 0x04, 2);
	CHECK(tb_dpin_irq(&d, &ev) == TB_OK);
	CHECK(ev.hpd && !ev.hpd_changed && !ev.lvlchg && ev.irq_hpd); CHECKEQ(f.nw, 1); CHECKEQ(f.wa[0], DP + 4);
	/* unplug event: HPD low, plug/unplug bits */
	f.nw = 0; setr(&f, DP + 0x04, 1); setr(&f, DP + 0x00, 2);
	CHECK(tb_dpin_irq(&d, &ev) == TB_OK); CHECK(!ev.hpd && ev.hpd_changed && ev.unplug);
	/* never-stable 0x04: bounded, TIMEOUT */
	f.flip4 = 1; f.flip_base = DP;
	CHECK(tb_dpin_irq(&d, &ev) == TB_ERR_TIMEOUT);
}

static void test_xbar(void)
{
	struct fake f; struct tb_ops o; struct hk h; struct tb_dpin_hooks hk; struct tb_dpin d, d0, d3; struct tb_dpxbar x;
	int i;
	/* hand golden: bring-up write order, steps 2..10 */
	static const uint32_t want_off[] = { 0x04, 0x1c, 0x34, 0x08, 0x20, 0x38, 0x48, 0x00, 0x10, 0x28, 0x4c, 0x3c };
	memset(&f, 0, sizeof f); memset(&h, 0, sizeof h); o = mkops(&f);
	CHECKEQ(tb_dpxbar_mux_select(2, 1), 5); CHECKEQ(tb_dpxbar_mux_select(3, 0), 6); CHECKEQ(tb_dpxbar_mux_select(0, 0), 0);
	CHECKEQ(tb_dpxbar_mux_select(4, 0), 8); CHECKEQ(tb_dpxbar_mux_select(5, 1), 9);
	CHECKEQ(tb_dp_pclk_for_dfp(0), 1); CHECKEQ(tb_dp_pclk_for_dfp(1), 1); CHECKEQ(tb_dp_pclk_for_dfp(2), 2);
	CHECKEQ(tb_dp_pclk_for_dfp(3), 3); CHECKEQ(tb_dp_pclk_for_dfp(4), 4); CHECKEQ(tb_dp_pclk_for_dfp(5), 0xff);
	CHECK(tb_dp_rate_is_uhbr(0x81) && tb_dp_rate_is_uhbr(0x82) && !tb_dp_rate_is_uhbr(0x1e));

	CHECK(tb_dpxbar_init(&x, &o, XB, 1) == TB_OK);
	/* connect, dpin0 (P = 1) to dispext2 port 1: mux 5 -> 0x44 [15:12] and [3:0] -> 0x5005 */
	open_dpin(&d0, &o, &hk, &h, DP0, 0);
	f.nw = 0;
	CHECK(tb_dpxbar_connect(&x, &d0, 2, 1) == TB_OK);
	CHECKEQ(getr(&f, XB + 0x44), 0x5005); CHECKEQ(getr(&f, XB + 0x40), 0);
	/* dpin1 (P = 2) dispext3 port 0 mux 6: [19:16] and [7:4] -> + 0x60060 */
	open_dpin(&d, &o, &hk, &h, DP, 1);
	CHECK(tb_dpxbar_connect(&x, &d, 3, 0) == TB_OK);
	CHECKEQ(getr(&f, XB + 0x44), 0x5005 | 0x60060);
	/* dpin3 (P = 4) dispext1 port 1 mux 3: 0x40 [7:4] and [3:0] -> 0x33 */
	open_dpin(&d3, &o, &hk, &h, 0x2a9e70000ull, 3);
	CHECK(tb_dpxbar_connect(&x, &d3, 1, 1) == TB_OK);
	CHECKEQ(getr(&f, XB + 0x40), 0x33);
	/* bad UFP / mismatching atc */
	CHECK(tb_dpxbar_connect(&x, &d, 4, 0) == TB_ERR_INVAL);
	CHECK(tb_dpxbar_connect(&x, &d, 0, 2) == TB_ERR_INVAL);

	/* bring-up needs pclk ready */
	memset(&f, 0, sizeof f); setr(&f, XB + 0x04, 0xffffffffu); setr(&f, XB + 0x1c, 0xffffffffu); setr(&f, XB + 0x34, 0xffffffffu);
	f.accesses = 0;
	CHECK(tb_dpxbar_bring_up(&x, &d, 1, 1, 0x1e) == TB_DP_ERR_NOPCLK);
	CHECKEQ(f.accesses, 0);
	/* dpin1: P = 2, pclk 2, sel 3, dfp bit 1<<4 = 0x10; ufp (N=1,p=1) idx 3, bit 0x8, field shift 9 */
	tb_dpxbar_pclk_ready(&x, 2, 1);
	setr(&f, XB + 0x804, 0x8); /* status not clear -> warn only */
	f.nw = 0; f.delays = 0; f.delay_sum = 0;
	CHECK(tb_dpxbar_bring_up(&x, &d, 1, 1, 0x82) == TB_OK);
	CHECKEQ(f.nw, 12);
	for (i = 0; i < 12 && i < f.nw; i++) CHECKEQ(f.wa[i], XB + want_off[i]);
	CHECKEQ(getr(&f, XB + 0x04), 0xfffffff7u); CHECKEQ(getr(&f, XB + 0x1c), 0xfffffff7u); CHECKEQ(getr(&f, XB + 0x34), 0xffffffefu);
	CHECKEQ(getr(&f, XB + 0x08), 0x8); CHECKEQ(getr(&f, XB + 0x20), 3u << 9); CHECKEQ(getr(&f, XB + 0x38), 3u << 4);
	CHECKEQ(getr(&f, XB + 0x48), 1u << 1); /* UHBR20 -> bit (pclk-1) */
	CHECKEQ(getr(&f, XB + 0x00), 0x8); CHECKEQ(getr(&f, XB + 0x10), 0x8); CHECKEQ(getr(&f, XB + 0x28), 0x10);
	CHECKEQ(getr(&f, XB + 0x4c), 0x10); CHECKEQ(getr(&f, XB + 0x3c), 0x8);
	CHECKEQ(x.warnings, 1);
	CHECKEQ(f.delays, 2); CHECKEQ(f.delay_sum, 1 + 5000); /* 1 us delay, 5 ms sleep; cycle-slip WA off by default */
	/* cycle-slip WA on: extra clear / set of PCLK_A with a 1 us delay */
	x.cycle_slip_wa = 1; f.nw = 0; f.delays = 0;
	CHECK(tb_dpxbar_bring_up(&x, &d, 1, 1, 0x1e) == TB_OK);
	CHECKEQ(f.nw, 14); CHECKEQ(f.delays, 3); CHECKEQ(getr(&f, XB + 0x10), 0x8); CHECKEQ(getr(&f, XB + 0x48), 0);
	x.cycle_slip_wa = 0;
	/* take-down: reverse; resets asserted, 0x48 / 0x4c left */
	CHECK(tb_dpxbar_take_down(&x, &d, 1, 1) == TB_OK);
	CHECKEQ(getr(&f, XB + 0x3c), 0); CHECKEQ(getr(&f, XB + 0x00), 0); CHECKEQ(getr(&f, XB + 0x10), 0);
	CHECKEQ(getr(&f, XB + 0x28), 0); CHECKEQ(getr(&f, XB + 0x08), 0); CHECKEQ(getr(&f, XB + 0x20), 0);
	CHECKEQ(getr(&f, XB + 0x38), 0); CHECKEQ(getr(&f, XB + 0x04), 0xffffffffu); CHECKEQ(getr(&f, XB + 0x1c), 0xffffffffu);
	CHECKEQ(getr(&f, XB + 0x34), 0xffffffffu); CHECKEQ(getr(&f, XB + 0x4c), 0x10);
	/* after the PHY engine drops the pclk, take-down still works (no pclk gate); bring-up does not */
	tb_dpxbar_pclk_ready(&x, 2, 0);
	CHECK(tb_dpxbar_take_down(&x, &d, 1, 1) == TB_OK);
	CHECK(tb_dpxbar_bring_up(&x, &d, 1, 1, 0x1e) == TB_DP_ERR_NOPCLK);
	/* releasing the dpin tunnel closes the xbar again */
	CHECK(tb_dpin_tunnel_release(&d) == TB_OK);
	f.accesses = 0;
	CHECK(tb_dpxbar_take_down(&x, &d, 1, 1) == TB_DP_ERR_NOTUNNEL); CHECKEQ(f.accesses, 0);
}

static void test_words(void)
{
	uint64_t w; unsigned a, k, d; uint8_t msg[0xe0]; uint8_t al[4] = { 1, 2, 3, 4 };
	/* hand: atc2 dpin3: high word = (3+1) | 2<<4 | 0<<8 | 1<<15 = 0x8024; low = role 1, HPD bit 0x100 */
	CHECK(tb_dp_connect_to_word(2, 3, 0, &w) == TB_OK); CHECKEQ(w, 0x0000802400000101ull);
	CHECK(tb_dp_connect_to_word(1, 0, 0, &w) == TB_OK); CHECKEQ(w, 0x0000801100000101ull);
	CHECK(tb_dp_connect_to_word(1, 0, 1, &w) == TB_OK); CHECKEQ(w, 0x0000811100000101ull);
	CHECK(tb_dp_connect_to_decode(0x0000802400000101ull, &a, &k, &d) == TB_OK); CHECKEQ(a, 2); CHECKEQ(k, 3); CHECKEQ(d, 0);
	CHECK(tb_dp_connect_to_word(0, 0, 0, &w) == TB_ERR_INVAL);
	CHECK(tb_dp_connect_to_word(3, 0, 0, &w) == TB_ERR_INVAL);
	CHECK(tb_dp_connect_to_word(1, 4, 0, &w) == TB_ERR_INVAL);
	CHECK(tb_dp_connect_to_word(1, 0, 4, &w) == TB_ERR_INVAL);
	CHECK(tb_dp_connect_to_decode(0x0000002400000101ull, &a, &k, &d) == TB_ERR_INVAL); /* not connected */
	CHECK(tb_dp_connect_to_decode(0x0000802400000002ull, &a, &k, &d) == TB_ERR_INVAL); /* role 2 refused (DCPFW 0x405ee0c) */

	memset(msg, 0xaa, sizeof msg);
	CHECK(tb_dp_hints_reply(msg, sizeof msg, al, 4, 0) == TB_OK);
	CHECKEQ(msg[0x40], 0xaa); CHECKEQ(msg[0xaf], 0xaa); /* body untouched */
	CHECKEQ(msg[0xb0], 1); CHECKEQ(msg[0xb3], 4); CHECKEQ(msg[0xb4], 0); CHECKEQ(msg[0xcf], 0);
	CHECKEQ(msg[0xd0], 0); CHECKEQ(msg[0xd3], 0); CHECKEQ(msg[0xd4], 0xaa);
	CHECK(tb_dp_hints_reply(msg, 0xd3, al, 4, 0) == TB_ERR_INVAL);
	CHECK(tb_dp_hints_reply(msg, sizeof msg, al, 0x21, 0) == TB_ERR_INVAL);
}

/* DPCD fake */
struct dpcd { uint8_t reg[0x100000 - 0xE0000 + 1]; unsigned status_after; unsigned polls; unsigned sleeps; unsigned writes31;
	uint8_t status_val; int ok_on_attempt; int attempt; uint8_t wrote_req[16]; };
static uint8_t *dr(struct dpcd *d, uint32_t a) { return &d->reg[a - 0xE0000]; }
static int d_read(void *c, uint32_t a, uint8_t *b, size_t n)
{
	struct dpcd *d = c; (void)n;
	if (a == TB_DPCD_TUN_STATUS) {
		if (d->polls++ < d->status_after) { *b = 0; return 0; }
		*b = d->status_val; return 0;
	}
	*b = *dr(d, a); return 0;
}
static int d_write(void *c, uint32_t a, const uint8_t *b, size_t n)
{
	struct dpcd *d = c; (void)n;
	if (a == TB_DPCD_TUN_REQUEST) {
		if (d->writes31 < 16) d->wrote_req[d->writes31] = b[0];
		d->writes31++; d->polls = 0; d->attempt++;
		d->status_val = (d->ok_on_attempt && d->attempt >= d->ok_on_attempt) ? 2 : 1;
	}
	if (a == TB_DPCD_TUN_STATUS) *dr(d, a) = 0;
	return 0;
}
static void d_sleep(void *c, unsigned u) { struct dpcd *d = c; (void)u; d->sleeps++; }

static void test_bw(void)
{
	struct dpcd d; struct tb_dpcd_ops ops; struct tb_dp_bw_result r; uint64_t t;
	ops.ctx = &d; ops.read = d_read; ops.write = d_write; ops.sleep = d_sleep;
	/* hand arithmetic: HBR3 (0x1e = 8.1 Gb/s/lane) x4, 8b/10b: link = 8.1G/10*4*8 = 25.92 Gb/s */
	CHECKEQ(tb_dp_lane_rate_bps(0x1e), 8100000000ull); CHECKEQ(tb_dp_lane_rate_bps(0x06), 1620000000ull);
	CHECKEQ(tb_dp_lane_rate_bps(0x14), 5400000000ull); CHECKEQ(tb_dp_lane_rate_bps(0x81), 10000000000ull);
	CHECKEQ(tb_dp_lane_rate_bps(0x84), 13500000000ull); CHECKEQ(tb_dp_lane_rate_bps(0x15), 5688000000ull);
	CHECKEQ(tb_dp_link_bw_bps(0x1e, 4, 0), 25920000000ull);
	/* DP2: 4 * 10e9 * 0x17f000 / 0x18c063 = 38684507571 (python, outside the code) */
	CHECKEQ(tb_dp_link_bw_bps(0x81, 4, 1), 38684507571ull);
	/* video = half the link: ratio = 32768 exactly; tunnel = v*(65536 + 64*32768)/(64*32768) = v*1.03125 = 13.365e9;
	 * *100/98 = 13,637,755,102 */
	t = tb_dp_tunnel_bw_bps(12960000000ull, 0x1e, 4, 0);
	CHECKEQ(t, 13637755102ull);
	CHECKEQ(tb_dp_tunnel_bw_bps(0, 0x1e, 4, 0), 0);
	CHECKEQ(tb_dp_bw_granularity_mbps(0), 250); CHECKEQ(tb_dp_bw_granularity_mbps(1), 500);
	CHECKEQ(tb_dp_bw_granularity_mbps(2), 1000); CHECKEQ(tb_dp_bw_granularity_mbps(3), 0);
	CHECKEQ(tb_dp_bw_granularity_mbps(0x7d), 500); /* & 3 */
	CHECKEQ(tb_dp_bw_units(t, 500), 28); CHECKEQ(tb_dp_bw_units(t, 250), 55); CHECKEQ(tb_dp_bw_units(t, 1000), 14);
	CHECKEQ(tb_dp_bw_units(1000, 0), 0);
	CHECKEQ(tb_dp_bw_units(300ull * 250000000ull, 250), 300 & 0xff); /* byte truncation */

	/* granularity 3 = invalid: refused */
	memset(&d, 0, sizeof d);
	CHECK(tb_dp_bw_request(&ops, t, 3, &r) == TB_ERR_INVAL); CHECKEQ(d.writes31, 0);
	/* success on the first attempt: estimate 40 >= 28 -> request 28, status b1 after 3 empty polls */
	memset(&d, 0, sizeof d); *dr(&d, TB_DPCD_TUN_ESTIMATED) = 40; d.status_after = 3; d.ok_on_attempt = 1;
	CHECK(tb_dp_bw_request(&ops, t, 1, &r) == TB_OK);
	CHECKEQ(r.units_requested, 28); CHECKEQ(r.units_allocated, 28); CHECKEQ(r.attempts, 1); CHECKEQ(r.allocated_bps, 14000000000ull);
	CHECKEQ(d.sleeps, 3);
	/* estimate below the wish: request = estimate */
	memset(&d, 0, sizeof d); *dr(&d, TB_DPCD_TUN_ESTIMATED) = 20; d.ok_on_attempt = 1;
	CHECK(tb_dp_bw_request(&ops, t, 1, &r) == TB_OK); CHECKEQ(d.wrote_req[0], 20); CHECKEQ(r.allocated_bps, 10000000000ull);
	/* failed twice (b0), then ok */
	memset(&d, 0, sizeof d); *dr(&d, TB_DPCD_TUN_ESTIMATED) = 40; d.ok_on_attempt = 3;
	CHECK(tb_dp_bw_request(&ops, t, 1, &r) == TB_OK); CHECKEQ(r.attempts, 3); CHECKEQ(d.writes31, 3);
	/* always failing, 0xE0024 = 0: BWFAIL after 11 attempts (1 + 10 retries, INFERRED reading of "<= 10 retries") */
	memset(&d, 0, sizeof d); *dr(&d, TB_DPCD_TUN_ESTIMATED) = 40;
	CHECK(tb_dp_bw_request(&ops, t, 1, &r) == TB_DP_ERR_BWFAIL); CHECKEQ(r.attempts, 11); CHECKEQ(r.units_allocated, 0);
	/* exhausted but the adapter reports 9 allocated: OK with 9 */
	memset(&d, 0, sizeof d); *dr(&d, TB_DPCD_TUN_ESTIMATED) = 40; *dr(&d, TB_DPCD_TUN_ALLOCATED) = 9;
	CHECK(tb_dp_bw_request(&ops, t, 1, &r) == TB_OK); CHECKEQ(r.units_allocated, 9); CHECKEQ(r.allocated_bps, 4500000000ull);
	/* status never set: 500 polls per attempt, bounded */
	memset(&d, 0, sizeof d); *dr(&d, TB_DPCD_TUN_ESTIMATED) = 40; d.status_after = 1000000;
	CHECK(tb_dp_bw_request(&ops, t, 1, &r) == TB_DP_ERR_BWFAIL); CHECKEQ(d.sleeps, 11u * 500u);
}

static void test_asym(void)
{
	/* 0x1c2 = 450 x 100 Mb/s = 45 Gb/s; two 5K120 DSC-less DP = 46.6 Gb/s on one port */
	CHECKEQ(TB_DP_ASYM_THRESHOLD_100MBPS, 450);
	CHECKEQ(tb_dp_link_mode_wanted(466, TB_DP_ASYM_THRESHOLD_100MBPS, 1), TB_LINK_ASYM);
	CHECKEQ(tb_dp_link_mode_wanted(451, TB_DP_ASYM_THRESHOLD_100MBPS, 1), TB_LINK_ASYM);
	CHECKEQ(tb_dp_link_mode_wanted(450, TB_DP_ASYM_THRESHOLD_100MBPS, 1), TB_LINK_SYM);
	CHECKEQ(tb_dp_link_mode_wanted(466, TB_DP_ASYM_THRESHOLD_100MBPS, 0), TB_LINK_SYM);
	CHECKEQ(tb_dp_link_mode_wanted(0, TB_DP_ASYM_THRESHOLD_100MBPS, 1), TB_LINK_SYM);
}

int main(void)
{
	test_pa_and_refusals();
	test_tunnel_use();
	test_make_active_irq();
	test_xbar();
	test_words();
	test_bw();
	test_asym();
	if (fails) { printf("test_dp_seq: %d failures\n", fails); return 1; }
	puts("test_dp_seq ok");
	return 0;
}
