/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: dp_seq.c
// TB_TESTSRC: ../../win/usb/obtb/core/obtb_dpl.c
/* Host test of obtb_dpl (the DP link executor of obtb): over a fake MMIO and a fake DP_CLK, the register write log of every action equals the
 * write log of dp_seq driven directly in the monitor's order (tbmon_dp.c on_call); the gates, the refusals, and the dpxbar readiness wait
 * (no blind delay: a fake register that rises after N reads, one that never rises, a clock that does not advance). */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include "../../win/usb/obtb/core/obtb_dpl.h"
#include "../../win/usb/obtb/core/obtb_el2.h"
#include "../../openboot/src/dcpx/dcpx_proto.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
#define CHECKEQ(a, b) do { unsigned long long a_ = (unsigned long long)(a), b_ = (unsigned long long)(b); if (a_ != b_) { printf("FAIL line %d: %s = 0x%llx, want 0x%llx\n", __LINE__, #a, a_, b_); fails++; } } while (0)

/* atc2 (port 3) */
#define XB 0x38324c000ull
#define DP0 0x381e50000ull
#define DP1 0x381e58000ull
#define DP2 0x381e68000ull
#define DP3 0x381e70000ull

#define MAXW 256
struct fake {
	uint64_t ra[64]; uint32_t rv[64]; int nr;
	uint64_t wa[MAXW]; uint32_t wv[MAXW]; int nw;
	int accesses, delays, big_delay;
	int ack_follow;           /* mirror 0x0c -> 0x10 in the dpin windows */
	int rise_after;           /* reads of xbar 0x800 before bit `rise_bit` appears; < 0 = never */
	uint32_t rise_bit;
	int nread800;
	/* DP_CLK */
	int nclk; unsigned clk_op[32], clk_pclk[32], clk_rate[32];
	int clk_fail_op;          /* -1 none, else this op fails */
	uint64_t ps;              /* QUERY answer r[0] */
	/* clock */
	uint64_t now, step;
	/* log */
	char logs[16][200]; int nlogs;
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
	if (a == XB + 0x800) {
		f->nread800++;
		if (f->rise_after >= 0 && f->nread800 > f->rise_after) return getr(f, a) | f->rise_bit;
		return getr(f, a) & ~f->rise_bit;
	}
	return getr(f, a);
}
static void f_write(void *c, uint64_t a, uint32_t v)
{
	struct fake *f = c;
	f->accesses++;
	if (f->nw < MAXW) { f->wa[f->nw] = a; f->wv[f->nw] = v; f->nw++; }
	setr(f, a, v);
	if (f->ack_follow && (a & 0x3fff) == 0x0c && a >= DP0 && a < XB) setr(f, a + 4, v & 1);
}
static int f_poll(void *c, uint64_t a, uint32_t m, uint32_t w, uint32_t t)
{
	struct fake *f = c;
	(void)t; f->accesses++;
	return (getr(f, a) & m) == w ? TB_OK : TB_ERR_TIMEOUT;
}
static void f_delay(void *c, uint32_t us) { struct fake *f = c; f->delays++; if (us >= 5000) f->big_delay++; }
static void f_log(void *c, int lvl, const char *fmt, ...)
{
	struct fake *f = c;
	va_list ap;
	(void)lvl;
	if (f->nlogs >= 16) return;
	va_start(ap, fmt);
	vsnprintf(f->logs[f->nlogs++], sizeof f->logs[0], fmt, ap);
	va_end(ap);
}
static struct tb_ops mkops(struct fake *f)
{
	struct tb_ops o;
	memset(&o, 0, sizeof o);
	o.ctx = f; o.read32 = f_read; o.write32 = f_write; o.poll32 = f_poll; o.delay_us = f_delay; o.log = f_log;
	return o;
}
static int c_dpclk(void *c, unsigned op, unsigned pclk, unsigned rate, uint64_t r[3])
{
	struct fake *f = c;
	if (f->nclk < 32) { f->clk_op[f->nclk] = op; f->clk_pclk[f->nclk] = pclk; f->clk_rate[f->nclk] = rate; }
	f->nclk++;
	r[0] = r[1] = r[2] = 0;
	if (op == OBTB_DPL_CLK_QUERY) r[0] = f->ps;
	return f->clk_fail_op == (int)op ? 5 : 0;
}
static uint64_t c_now(void *c) { struct fake *f = c; uint64_t t = f->now; f->now += f->step; return t; }

static void fresh(struct fake *f)
{
	memset(f, 0, sizeof *f);
	f->rise_after = 0; f->rise_bit = 1; f->clk_fail_op = -1; f->ps = 0x2ff; f->now = 1000; f->step = 50;
	f->ack_follow = 1;
	setr(f, DP0 + 0x00, 0x4);   /* HPD level high */
	setr(f, DP0 + 0x04, 0x3);   /* pending irq bits */
	setr(f, XB + 0x800, 0);
	setr(f, XB + 0x804, 0x154); setr(f, XB + 0x818, 0x154); setr(f, XB + 0x82c, 0x11110);
	setr(f, XB + 0x808, 0x808); setr(f, XB + 0x81c, 0x81c);
}

/* ---- the bound object ---- */
struct rig { struct fake f; struct tb_ops o; struct obtb_dpl_cb cb; struct obtb_dpl p; uint64_t regs[5]; };
static void rig_init(struct rig *r, unsigned ufp)
{
	fresh(&r->f);
	r->o = mkops(&r->f);
	r->cb.ctx = &r->f; r->cb.dpclk = c_dpclk; r->cb.now_us = c_now;
	r->regs[0] = XB; r->regs[1] = DP0; r->regs[2] = DP1; r->regs[3] = DP2; r->regs[4] = DP3;
	CHECK(obtb_dpl_init(&r->p, &r->o, &r->cb, 3, 0, ufp, r->regs, 1) == 0);
}

/* ---- the reference: dp_seq driven in the monitor's order (tbmon_dp.c) over its own fake ---- */
struct ref { struct fake f; struct tb_ops o; struct tb_dpin_hooks hk; struct tb_dpin dpin; struct tb_dpxbar xbar; unsigned ufp, rate; int up; };
static int rh_start(void *c) { struct ref *r = c; return (getr(&r->f, DP0) & 4) ? 0 : TB_DP_ERR_NOHPD; }
static int rh_open(void *c, unsigned o) { (void)c; (void)o; return 0; }
static void rh_stop(void *c) { (void)c; }
static void rh_close(void *c) { (void)c; }
static void ref_init(struct ref *r, unsigned ufp)
{
	fresh(&r->f);
	r->o = mkops(&r->f);
	r->hk.ctx = r; r->hk.start_using_tunnel = rh_start; r->hk.open_phy_tunnel = rh_open; r->hk.stop_using_tunnel = rh_stop; r->hk.close_phy_tunnel = rh_close;
	r->ufp = ufp; r->rate = 0; r->up = 0;
	CHECK(tb_dpin_init(&r->dpin, &r->o, &r->hk, DP0, 2, 0) == 0);
	CHECK(tb_dpxbar_init(&r->xbar, &r->o, XB, 2) == 0);
}
static void ref_s9(struct ref *r)
{
	uint32_t v04;
	CHECK(tb_dpin_tunnel_acquire(&r->dpin) == 0);
	v04 = getr(&r->f, DP0 + 4);
	(void)getr(&r->f, DP0);
	if (v04 && v04 != 0xffffffffu) r->o.write32(r->o.ctx, DP0 + 4, v04);
}
/* the monitor's on_call cases */
static void ref_call(struct ref *r, unsigned id, unsigned rate)
{
	int hw;
	switch (id) {
	case 0:
		hw = tb_dpin_tunnel_acquire(&r->dpin);
		if (!hw) hw = tb_dpxbar_connect(&r->xbar, &r->dpin, r->ufp, 0);
		if (!hw) hw = tb_dpin_make_active(&r->dpin, 1);
		break;
	case 1:
		hw = tb_dpin_make_active(&r->dpin, 0);
		if (r->up) { tb_dpxbar_take_down(&r->xbar, &r->dpin, r->ufp, 0); r->up = 0; }
		if (r->dpin.tunnel_use > 1) tb_dpin_tunnel_release(&r->dpin);
		break;
	case 5:
		if (r->up) { tb_dpxbar_take_down(&r->xbar, &r->dpin, r->ufp, 0); r->up = 0; }
		break;
	case 9:
		tb_dpxbar_pclk_ready(&r->xbar, 1, rate != 0);
		r->rate = rate;
		break;
	case 6:
		if (!r->rate) break;
		hw = tb_dpxbar_bring_up(&r->xbar, &r->dpin, r->ufp, 0, r->rate);
		if (!hw) { r->up = 1; hw = tb_dpin_make_active(&r->dpin, 1); }
		break;
	}
	(void)hw;
}

static int same_writes(const struct fake *a, const struct fake *b)
{
	int i;
	if (a->nw != b->nw) return 0;
	for (i = 0; i < a->nw; i++)
		if (a->wa[i] != b->wa[i] || a->wv[i] != b->wv[i]) return 0;
	return 1;
}
static void dump(const char *tag, const struct fake *f)
{
	int i;
	printf("%s: %d writes\n", tag, f->nw);
	for (i = 0; i < f->nw; i++) printf("  %llx = %08x\n", (unsigned long long)f->wa[i], f->wv[i]);
}

static void t_numbers(void)
{
	CHECK(OBTB_DPL_PC_ACTIVATE == DCPX_PC_ACTIVATE && OBTB_DPL_PC_DEACTIVATE == DCPX_PC_DEACTIVATE && OBTB_DPL_PC_WILL_CHANGE == DCPX_PC_WILL_CHANGE);
	CHECK(OBTB_DPL_PC_DID_CHANGE == DCPX_PC_DID_CHANGE && OBTB_DPL_PC_SET_RATE == DCPX_PC_SET_RATE);
	CHECK(OBTB_DPL_CLK_QUERY == OBTB_EL2_DPCLK_QUERY && OBTB_DPL_CLK_SET == OBTB_EL2_DPCLK_SET);
	CHECK(OBTB_DPL_READY_CEIL_US == 20000u && OBTB_DPL_XBAR_READY == TB_XBAR_STATUS_DOWN);
}

static void t_init(void)
{
	struct rig r;
	uint64_t regs[5];
	struct fake f; struct tb_ops o; struct obtb_dpl_cb cb; struct obtb_dpl p;

	fresh(&f); o = mkops(&f); cb.ctx = &f; cb.dpclk = c_dpclk; cb.now_us = c_now;
	regs[0] = XB; regs[1] = DP0; regs[2] = DP1; regs[3] = DP2; regs[4] = DP3;
	CHECK(obtb_dpl_init(&p, &o, &cb, 3, 0, 0, regs, 1) == 0);
	CHECK(obtb_dpl_init(&p, &o, &cb, 3, 3, 3, regs, 1) == 0);
	/* port 1 (atc 0 = debug link), 0, 4: refused; k / ufp out of range */
	CHECK(obtb_dpl_init(&p, &o, &cb, 1, 0, 0, regs, 1) != 0);
	CHECK(obtb_dpl_init(&p, &o, &cb, 0, 0, 0, regs, 1) != 0);
	CHECK(obtb_dpl_init(&p, &o, &cb, 4, 0, 0, regs, 1) != 0);
	CHECK(obtb_dpl_init(&p, &o, &cb, 3, 4, 0, regs, 1) != 0);
	CHECK(obtb_dpl_init(&p, &o, &cb, 3, 0, 4, regs, 1) != 0);
	/* port 2 = atc 1 with atc 2's addresses: refused; with its own: ok */
	CHECK(obtb_dpl_init(&p, &o, &cb, 2, 0, 0, regs, 1) == OBTB_DPL_E_ADDR);
	regs[0] = tb_dp_dpxbar_pa(1); regs[1] = tb_dp_dpin_pa(1, 0); regs[2] = tb_dp_dpin_pa(1, 1); regs[3] = tb_dp_dpin_pa(1, 2); regs[4] = tb_dp_dpin_pa(1, 3);
	CHECK(obtb_dpl_init(&p, &o, &cb, 2, 1, 1, regs, 1) == 0);
	CHECKEQ(regs[0], 0x2ab24c000ull);
	/* an address the table does not name (any of the five): refused, no access */
	regs[0] = XB; regs[1] = DP0; regs[2] = DP1; regs[3] = DP2; regs[4] = DP3;
	regs[0] += 0x4000; CHECK(obtb_dpl_init(&p, &o, &cb, 3, 0, 0, regs, 1) == OBTB_DPL_E_ADDR); regs[0] = XB;
	regs[3] = 0x381e68004ull; CHECK(obtb_dpl_init(&p, &o, &cb, 3, 0, 0, regs, 1) == OBTB_DPL_E_ADDR); regs[3] = DP2;
	regs[4] = 0; CHECK(obtb_dpl_init(&p, &o, &cb, 3, 0, 0, regs, 1) == OBTB_DPL_E_ADDR); regs[4] = DP3;
	CHECKEQ(f.accesses, 0);
	CHECK(f.nclk == 0);
	/* missing ops */
	o.delay_us = 0; CHECK(obtb_dpl_init(&p, &o, &cb, 3, 0, 0, regs, 1) != 0); o.delay_us = f_delay;
	cb.now_us = 0; CHECK(obtb_dpl_init(&p, &o, &cb, 3, 0, 0, regs, 1) != 0);
	(void)r;
}

static void t_gates(void)
{
	struct rig r;
	uint64_t ans = 7;
	int hw = 0, i;
	unsigned ids[] = { 0, 1, 5, 6, 9 };

	/* DPTUN not passed: S9 refused, zero accesses and no DP_CLK call */
	rig_init(&r, 0);
	r.p.tunnel_ok = 0;
	CHECK(obtb_dpl_ps_gate(&r.p) == 0 && r.f.nclk == 1);
	r.f.nclk = 0;
	CHECK(obtb_dpl_s9(&r.p, 0) == OBTB_DPL_E_TUNNEL);
	for (i = 0; i < 5; i++) {
		CHECK(obtb_dpl_call(&r.p, ids[i], 0x1e, 0, &ans, &hw) == 1 && hw == OBTB_DPL_E_TUNNEL && ans == (ids[i] == 9 ? 0u : 0u));
	}
	CHECKEQ(r.f.accesses, 0); CHECK(r.f.nclk == 0);
	/* the DP_CLK QUERY gate not seen: no dpin / dpxbar access, no DP_CLK SET */
	rig_init(&r, 0);
	CHECK(obtb_dpl_s9(&r.p, 0) == OBTB_DPL_E_PSGATE);
	for (i = 0; i < 5; i++) {
		CHECK(obtb_dpl_call(&r.p, ids[i], 0x1e, 0, &ans, &hw) == 1 && hw == OBTB_DPL_E_PSGATE);
	}
	CHECKEQ(r.f.accesses, 0); CHECK(r.f.nclk == 0);
	/* a QUERY that fails leaves the gate shut */
	r.f.clk_fail_op = OBTB_DPL_CLK_QUERY;
	CHECK(obtb_dpl_ps_gate(&r.p) == OBTB_DPL_E_CLK && !r.p.atc_ps_ok);
	CHECK(obtb_dpl_s9(&r.p, 0) == OBTB_DPL_E_PSGATE && r.f.accesses == 0);
	/* with the gates open but no S9: an action that touches the registers is refused by dp_seq's tunnel gate: zero accesses */
	rig_init(&r, 0);
	CHECK(obtb_dpl_ps_gate(&r.p) == 0);
	CHECK(obtb_dpl_call(&r.p, OBTB_DPL_PC_ACTIVATE, 0, 0, &ans, &hw) == 1 && hw == OBTB_DPL_E_STATE);
	CHECK(obtb_dpl_call(&r.p, OBTB_DPL_PC_DEACTIVATE, 0, 0, &ans, &hw) == 1 && hw == TB_DP_ERR_NOTUNNEL);
	CHECK(obtb_dpl_call(&r.p, OBTB_DPL_PC_WILL_CHANGE, 0, 0, &ans, &hw) == 0);
	CHECK(obtb_dpl_call(&r.p, OBTB_DPL_PC_DID_CHANGE, 0, 0, &ans, &hw) == 0 && hw == 0); /* rate 0: nothing */
	CHECKEQ(r.f.accesses, 0);
	/* DidChange at a rate with no S9: refused, no access */
	CHECK(obtb_dpl_call(&r.p, OBTB_DPL_PC_SET_RATE, 0x1e, 0, &ans, &hw) == 0);
	r.f.accesses = 0;
	CHECK(obtb_dpl_call(&r.p, OBTB_DPL_PC_DID_CHANGE, 0, 0, &ans, &hw) == 1 && hw == OBTB_DPL_E_STATE && r.f.accesses == 0);
}

static void t_s9(void)
{
	struct rig r;
	struct obtb_dpl_s9 s;

	/* S9: acquire (0x08 |= 3), W1C 0x04 with the value read; DP_CLK: QUERY (gate), SET pclk 1 rate 0 (open hook), QUERY (pclk gate) */
	rig_init(&r, 0);
	CHECK(obtb_dpl_ps_gate(&r.p) == 0);
	CHECK(obtb_dpl_s9(&r.p, &s) == 0);
	CHECKEQ(r.f.nw, 2);
	CHECKEQ(r.f.wa[0], DP0 + 8); CHECKEQ(r.f.wv[0], 3);
	CHECKEQ(r.f.wa[1], DP0 + 4); CHECKEQ(r.f.wv[1], 3);
	CHECKEQ(s.hpd00, 4); CHECKEQ(s.irq04, 3); CHECKEQ(s.use, 1); CHECKEQ(s.ps, 0x2ff);
	CHECK(r.f.nclk == 3 && r.f.clk_op[0] == OBTB_DPL_CLK_QUERY && r.f.clk_op[1] == OBTB_DPL_CLK_SET && r.f.clk_pclk[1] == 1 && r.f.clk_rate[1] == 0 &&
	      r.f.clk_op[2] == OBTB_DPL_CLK_QUERY);
	CHECK(r.p.acquired_s9 && r.p.dpin.tunnel_use == 1);
	CHECK(obtb_dpl_s9(&r.p, 0) == OBTB_DPL_E_STATE); /* twice */
	/* nothing pending in 0x04: no W1C write */
	rig_init(&r, 0);
	setr(&r.f, DP0 + 4, 0);
	CHECK(obtb_dpl_ps_gate(&r.p) == 0 && obtb_dpl_s9(&r.p, &s) == 0);
	CHECKEQ(r.f.nw, 1); CHECKEQ(r.f.wa[0], DP0 + 8);
	/* HPD low: NOHPD, ZERO writes, no DP_CLK SET, nothing held */
	rig_init(&r, 0);
	setr(&r.f, DP0, 0);
	CHECK(obtb_dpl_ps_gate(&r.p) == 0);
	CHECK(obtb_dpl_s9(&r.p, &s) == TB_DP_ERR_NOHPD);
	CHECKEQ(r.f.nw, 0); CHECK(r.f.nclk == 1); CHECKEQ(r.p.dpin.tunnel_use, 0); CHECK(!r.p.acquired_s9);
	/* the open hook's DP_CLK SET fails: no write, nothing held */
	rig_init(&r, 0);
	CHECK(obtb_dpl_ps_gate(&r.p) == 0);
	r.f.clk_fail_op = OBTB_DPL_CLK_SET;
	CHECK(obtb_dpl_s9(&r.p, &s) != 0 && r.f.nw == 0 && r.p.dpin.tunnel_use == 0 && !r.p.acquired_s9);
	/* the pclk is not running (ACTUAL nibble != 0xf): refused and the acquire is undone (0x08 cleared) */
	rig_init(&r, 0);
	r.f.ps = 0x2cf;
	CHECK(obtb_dpl_ps_gate(&r.p) == 0);
	CHECK(obtb_dpl_s9(&r.p, &s) == OBTB_DPL_E_PSOFF);
	CHECKEQ(r.p.dpin.tunnel_use, 0); CHECK(!r.p.acquired_s9);
	CHECKEQ(r.f.wa[r.f.nw - 1], DP0 + 8); CHECKEQ(r.f.wv[r.f.nw - 1], 0);
	CHECKEQ(s.use, 0); CHECKEQ(s.ps, 0x2cf);
}

/* full sequence: obtb_dpl vs dp_seq in the monitor's order; returns the rig for further checks */
static void t_sequence_equal(unsigned ufp)
{
	struct rig r; struct ref f;
	uint64_t ans;
	int hw, i;
	/* Activate, SetLinkRate 0x1e, DidChange, WillChange, SetLinkRate 0, DidChange (rate 0), SetLinkRate 0x14, DidChange, Deactivate */
	struct { unsigned id; unsigned rate; } seq[] = { {0, 0}, {9, 0x1e}, {6, 0}, {5, 0}, {9, 0}, {6, 0}, {9, 0x14}, {6, 0}, {1, 0} };

	rig_init(&r, ufp);
	r.f.rise_bit = 1u << (2 * ufp);
	ref_init(&f, ufp);
	CHECK(obtb_dpl_ps_gate(&r.p) == 0 && obtb_dpl_s9(&r.p, 0) == 0);
	ref_s9(&f);
	for (i = 0; i < (int)(sizeof seq / sizeof seq[0]); i++) {
		CHECK(obtb_dpl_call(&r.p, seq[i].id, seq[i].rate, 0, &ans, &hw) == 0 && hw == 0);
		if (seq[i].id == 9) CHECKEQ(ans, seq[i].rate);
		ref_call(&f, seq[i].id, seq[i].rate);
		if (!same_writes(&r.f, &f.f)) {
			printf("write logs differ after step %d (id %u)\n", i, seq[i].id);
			dump("obtb_dpl", &r.f); dump("dp_seq", &f.f);
			fails++;
			return;
		}
		CHECKEQ(r.p.dpin.tunnel_use, f.dpin.tunnel_use);
		CHECKEQ(r.p.up, f.up);
	}
	CHECK(r.f.nw > 30); /* the sequence really wrote: the equal-empty case would pass vacuously */
	/* the DP_CLK SET calls: S9 open hook (rate 0), then 0x1e, 0, 0x14; the last release closes (rate 0) */
	CHECKEQ(r.p.dpin.tunnel_use, 1);
	CHECK(obtb_dpl_down(&r.p) == 0);
	CHECKEQ(r.p.dpin.tunnel_use, 0);
	CHECKEQ(r.f.wa[r.f.nw - 1], DP0 + 8); CHECKEQ(r.f.wv[r.f.nw - 1], 0);
	CHECK(r.f.nclk >= 7 && r.f.clk_rate[r.f.nclk - 1] == 0 && r.f.clk_op[r.f.nclk - 1] == OBTB_DPL_CLK_SET);
	/* the reference sat 5 ms in each bring-up; obtb_dpl never calls the delaying helper */
	CHECK(f.f.big_delay == 2);
	CHECK(r.f.big_delay == 0);
}

static void t_refused_rates(void)
{
	struct rig r;
	uint64_t ans = 0;
	int hw = 0;

	rig_init(&r, 0);
	CHECK(obtb_dpl_ps_gate(&r.p) == 0 && obtb_dpl_s9(&r.p, 0) == 0);
	r.f.nclk = 0;
	CHECK(obtb_dpl_call(&r.p, OBTB_DPL_PC_SET_RATE, 0x81, 0, &ans, &hw) == 1 && hw == OBTB_DPL_E_RATE && ans == 0x81);
	CHECK(obtb_dpl_call(&r.p, OBTB_DPL_PC_SET_RATE, 0x0b, 0, &ans, &hw) == 1 && hw == OBTB_DPL_E_RATE);
	CHECK(obtb_dpl_call(&r.p, OBTB_DPL_PC_SET_RATE, 0x1e00, 0, &ans, &hw) == 0 && ans == 0); /* only the low byte is the rate: 0 */
	CHECKEQ(r.f.nclk, 1); /* only the last one, rate 0, reached DP_CLK */
	r.f.nclk = 0;
	CHECK(obtb_dpl_call(&r.p, OBTB_DPL_PC_SET_RATE, 0x1e, 0, &ans, &hw) == 0 && r.f.nclk == 1 && r.f.clk_rate[0] == 0x1e && r.p.rate == 0x1e);
	/* a DP_CLK SET that fails: rc 1, the rate is not taken */
	r.f.clk_fail_op = OBTB_DPL_CLK_SET;
	CHECK(obtb_dpl_call(&r.p, OBTB_DPL_PC_SET_RATE, 0x14, 0, &ans, &hw) == 1 && hw == OBTB_DPL_E_CLK && r.p.rate == 0x1e);
	/* an id EL2 never forwards */
	CHECK(obtb_dpl_call(&r.p, 3, 0, 0, &ans, &hw) == 1 && hw == OBTB_DPL_E_ID);
	CHECK(obtb_dpl_call(&r.p, 8, 0, 0, &ans, &hw) == 1 && hw == OBTB_DPL_E_ID);
}

static void t_ready_wait(void)
{
	struct rig r;
	uint64_t ans;
	int hw, i;
	char want[200];
	struct rig u; /* untouched copy source for the failure case */

	/* the bit rises after 3 reads: READY us = 3 reads * 50 us, the six words logged, make_active follows */
	rig_init(&r, 0);
	CHECK(obtb_dpl_ps_gate(&r.p) == 0 && obtb_dpl_s9(&r.p, 0) == 0);
	CHECK(obtb_dpl_call(&r.p, 0, 0, 0, &ans, &hw) == 0);
	CHECK(obtb_dpl_call(&r.p, 9, 0x1e, 0, &ans, &hw) == 0);
	r.f.rise_after = 2; r.f.nread800 = 0; r.f.nlogs = 0;
	CHECK(obtb_dpl_call(&r.p, 6, 0, 0, &ans, &hw) == 0 && hw == 0 && r.p.up);
	CHECKEQ(r.f.nread800, 3);
	CHECKEQ(r.p.ready_us, 150);
	CHECK(r.f.nlogs == 1);
	snprintf(want, sizeof want, "TBV DPXBAR READY us=%u 800=%08x 804=%08x 818=%08x 82c=%08x 808=%08x 81c=%08x", 150u, 1u, 0x154u, 0x154u, 0x11110u, 0x808u, 0x81cu);
	CHECK(!strcmp(r.f.logs[0], want));
	if (strcmp(r.f.logs[0], want)) printf("got:  %s\nwant: %s\n", r.f.logs[0], want);
	CHECK(r.f.big_delay == 0);

	/* a different ufp waits on ITS bit: ufp 2 = bit 4; bit 0 alone never completes */
	rig_init(&r, 2);
	CHECK(obtb_dpl_ps_gate(&r.p) == 0 && obtb_dpl_s9(&r.p, 0) == 0);
	CHECK(obtb_dpl_call(&r.p, 0, 0, 0, &ans, &hw) == 0 && obtb_dpl_call(&r.p, 9, 0x1e, 0, &ans, &hw) == 0);
	r.f.rise_bit = 1; /* the wrong bit rises */
	CHECK(obtb_dpl_call(&r.p, 6, 0, 0, &ans, &hw) == 1 && hw == OBTB_DPL_E_READY);
	rig_init(&r, 2);
	CHECK(obtb_dpl_ps_gate(&r.p) == 0 && obtb_dpl_s9(&r.p, 0) == 0);
	CHECK(obtb_dpl_call(&r.p, 0, 0, 0, &ans, &hw) == 0 && obtb_dpl_call(&r.p, 9, 0x1e, 0, &ans, &hw) == 0);
	r.f.rise_bit = 1u << 4;
	CHECK(obtb_dpl_call(&r.p, 6, 0, 0, &ans, &hw) == 0 && r.p.up);

	/* never rises: fails at the 20 ms ceiling (400 reads at 50 us), the bring-up is undone (take-down writes), up stays 0, no make_active,
	 * a FAIL line with the same words */
	rig_init(&r, 0);
	CHECK(obtb_dpl_ps_gate(&r.p) == 0 && obtb_dpl_s9(&r.p, 0) == 0);
	CHECK(obtb_dpl_call(&r.p, 0, 0, 0, &ans, &hw) == 0 && obtb_dpl_call(&r.p, 9, 0x1e, 0, &ans, &hw) == 0);
	r.f.rise_after = -1; r.f.nread800 = 0; r.f.nlogs = 0;
	{
		int w0 = r.f.nw;
		struct ref f;
		CHECK(obtb_dpl_call(&r.p, 6, 0, 0, &ans, &hw) == 1 && hw == OBTB_DPL_E_READY && !r.p.up);
		CHECKEQ(r.f.nread800, 400 + 1); /* 400 reads of the wait (20 ms at 50 us) + the one the take-down makes */
		CHECKEQ(r.p.ready_us, 20000);
		snprintf(want, sizeof want, "TBV DPXBAR FAIL stage=ready us=%u 800=%08x 804=%08x 818=%08x 82c=%08x 808=%08x 81c=%08x", 20000u, 0u, 0x154u, 0x154u, 0x11110u, 0x808u, 0x81cu);
		CHECK(r.f.nlogs == 1 && !strcmp(r.f.logs[0], want));
		/* writes of this call == bring-up writes then take-down writes of dp_seq, and no write of dpin 0x0c */
		ref_init(&f, 0);
		ref_s9(&f); ref_call(&f, 0, 0); ref_call(&f, 9, 0x1e);
			f.f.nw = 0;
		CHECK(tb_dpxbar_bring_up_nodelay(&f.xbar, &f.dpin, 0, 0, 0x1e) == 0);
		CHECK(tb_dpxbar_take_down(&f.xbar, &f.dpin, 0, 0) == 0);
		CHECKEQ(r.f.nw - w0, f.f.nw);
		for (i = 0; i < f.f.nw && w0 + i < r.f.nw; i++)
			CHECK(r.f.wa[w0 + i] == f.f.wa[i] && r.f.wv[w0 + i] == f.f.wv[i]);
		for (i = w0; i < r.f.nw; i++)
			CHECK(r.f.wa[i] != DP0 + 0x0c);
	}
	CHECK(r.f.big_delay == 0);
	/* after the failure the link can be torn down and the DCP's next WillChange does nothing */
	CHECK(obtb_dpl_call(&r.p, 5, 0, 0, &ans, &hw) == 0);
	CHECK(obtb_dpl_down(&r.p) == 0 && r.p.dpin.tunnel_use == 0);

	/* a clock that does not advance: the read bound ends the wait */
	rig_init(&r, 0);
	CHECK(obtb_dpl_ps_gate(&r.p) == 0 && obtb_dpl_s9(&r.p, 0) == 0);
	CHECK(obtb_dpl_call(&r.p, 0, 0, 0, &ans, &hw) == 0 && obtb_dpl_call(&r.p, 9, 0x1e, 0, &ans, &hw) == 0);
	r.f.rise_after = -1; r.f.nread800 = 0; r.f.step = 0;
	CHECK(obtb_dpl_call(&r.p, 6, 0, 0, &ans, &hw) == 1 && hw == OBTB_DPL_E_READY);
	CHECKEQ(r.f.nread800, OBTB_DPL_READY_MAX_READS + 1); /* the bound, + the take-down's read */
	(void)u;
}

static void t_ack_and_down(void)
{
	struct rig r;
	uint64_t ans;
	int hw;

	/* the dpin ACK never follows (the poll times out at dp_seq's bounded ceiling): Activate fails with NOACK, rc 1; the connect already wrote */
	rig_init(&r, 0);
	r.f.ack_follow = 0;
	setr(&r.f, DP0 + 0x10, 1); /* the ACK stays "inactive" (1), "active" wants 0 */
	CHECK(obtb_dpl_ps_gate(&r.p) == 0 && obtb_dpl_s9(&r.p, 0) == 0);
	CHECK(obtb_dpl_call(&r.p, 0, 0, 0, &ans, &hw) == 1 && hw == TB_DP_ERR_NOACK);
	CHECKEQ(r.p.dpin.tunnel_use, 2);
	CHECK(obtb_dpl_call(&r.p, 0, 0, 0, &ans, &hw) == 1 && hw == OBTB_DPL_E_STATE); /* a second Activate is refused */
	/* down after the partial Activate releases every use: the use count is 0 and 0x08 is cleared by the last release */
	CHECK(obtb_dpl_down(&r.p) == 0);
	CHECKEQ(r.p.dpin.tunnel_use, 0);
	CHECK(!r.p.acquired_s9 && !r.p.act_use);
	CHECKEQ(r.f.wa[r.f.nw - 1], DP0 + 8); CHECKEQ(r.f.wv[r.f.nw - 1], 0);
	CHECK(r.f.clk_op[r.f.nclk - 1] == OBTB_DPL_CLK_SET && r.f.clk_rate[r.f.nclk - 1] == 0);
	CHECK(obtb_dpl_down(&r.p) == 0); /* repeat: safe */

	/* HPD dropped before Activate: NOHPD, rc 1 */
	rig_init(&r, 0);
	CHECK(obtb_dpl_ps_gate(&r.p) == 0 && obtb_dpl_s9(&r.p, 0) == 0);
	setr(&r.f, DP0, 0);
	CHECK(obtb_dpl_call(&r.p, 0, 0, 0, &ans, &hw) == 1 && hw == TB_DP_ERR_NOHPD);
	CHECK(obtb_dpl_down(&r.p) == 0 && r.p.dpin.tunnel_use == 0);

	/* down of a live link: make inactive, take down, release, DP_CLK rate 0 */
	rig_init(&r, 0);
	CHECK(obtb_dpl_ps_gate(&r.p) == 0 && obtb_dpl_s9(&r.p, 0) == 0);
	CHECK(obtb_dpl_call(&r.p, 0, 0, 0, &ans, &hw) == 0 && obtb_dpl_call(&r.p, 9, 0x1e, 0, &ans, &hw) == 0 && obtb_dpl_call(&r.p, 6, 0, 0, &ans, &hw) == 0);
	CHECK(r.p.up && r.p.dpin.active);
	CHECK(obtb_dpl_down(&r.p) == 0);
	CHECK(!r.p.up && r.p.dpin.tunnel_use == 0 && r.p.rate == 0 && !r.p.xbar.pclk_ready);
	CHECK(r.f.clk_op[r.f.nclk - 1] == OBTB_DPL_CLK_SET && r.f.clk_rate[r.f.nclk - 1] == 0);
	/* a rate set with no S9 is dropped by down as well */
	rig_init(&r, 0);
	CHECK(obtb_dpl_ps_gate(&r.p) == 0);
	CHECK(obtb_dpl_call(&r.p, 9, 0x6, 0, &ans, &hw) == 0 && r.p.rate == 6);
	r.f.nclk = 0;
	CHECK(obtb_dpl_down(&r.p) == 0 && r.p.rate == 0 && r.f.nclk == 1 && r.f.clk_rate[0] == 0 && r.f.accesses == 0);
}

int main(void)
{
	t_numbers();
	t_init();
	t_gates();
	t_s9();
	t_sequence_equal(0);
	t_sequence_equal(1);
	t_refused_rates();
	t_ready_wait();
	t_ack_and_down();
	if (fails) { printf("test_obtb_dpl: %d FAILED\n", fails); return 1; }
	printf("test_obtb_dpl: ok\n");
	return 0;
}
