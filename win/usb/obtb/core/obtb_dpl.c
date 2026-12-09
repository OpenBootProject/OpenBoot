/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_dpl.c: see obtb_dpl.h. Pure C99. */
#include <string.h>
#include "obtb_dpl.h"

#define PS_ACT(v) (((v) >> 4) & 0xfu) /* ACTUAL nibble of a PS word (bits 4..7), as tbmon PS_ACT */

static int rate_ok(unsigned r)
{
	return r == 0 || r == 0x06 || r == 0x0a || r == 0x14 || r == 0x1e;
}

static void plog(const struct obtb_dpl *p, const char *fmt, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f, uint32_t g)
{
	if (p->ops->log)
		p->ops->log(p->ops->ctx, 0, fmt, a, b, c, d, e, f, g);
}

/* ---- the dpin hooks of dp_seq (the monitor's hk_*): start = HPD level, open / close = DP_CLK pclk 1 off ---- */
static int hk_start(void *ctx)
{
	struct obtb_dpl *p = ctx;

	return (p->ops->read32(p->ops->ctx, p->dpin.base + TB_DPIN_HPD_STATUS) & TB_DPIN_HPD_LEVEL) ? TB_OK : TB_DP_ERR_NOHPD;
}

static int clk_set(struct obtb_dpl *p, unsigned rate)
{
	uint64_t r[3] = { 0, 0, 0 };

	return p->cb->dpclk(p->cb->ctx, OBTB_DPL_CLK_SET, p->k + 1u, rate, r);
}

static int hk_open(void *ctx, unsigned option)
{
	struct obtb_dpl *p = ctx;

	(void)option;
	return clk_set(p, 0) ? TB_ERR_INVAL : TB_OK;
}

static void hk_stop(void *ctx)
{
	(void)ctx;
}

static void hk_close(void *ctx)
{
	struct obtb_dpl *p = ctx;

	(void)clk_set(p, 0);
	p->rate = 0;
	tb_dpxbar_pclk_ready(&p->xbar, p->k + 1u, 0);
}

/* ---- init and gates ---- */
int obtb_dpl_init(struct obtb_dpl *p, const struct tb_ops *ops, const struct obtb_dpl_cb *cb, unsigned port, unsigned k, unsigned ufp,
		  const uint64_t regs[OBTB_DPL_NREGS], int tunnel_ok)
{
	unsigned atc, i;
	int r;

	if (!p || !ops || !cb || !regs || !ops->read32 || !ops->write32 || !ops->poll32 || !ops->delay_us || !cb->dpclk || !cb->now_us)
		return TB_ERR_INVAL;
	if (port != 2 && port != 3)
		return TB_ERR_INVAL; /* port 1 = atc 0 is the debug link */
	if (k >= TB_DP_NDPIN || ufp >= TB_DP_NUFP)
		return TB_ERR_INVAL;
	atc = port - 1;
	if (regs[0] != tb_dp_dpxbar_pa(atc))
		return OBTB_DPL_E_ADDR;
	for (i = 0; i < TB_DP_NDPIN; i++)
		if (regs[1 + i] != tb_dp_dpin_pa(atc, i))
			return OBTB_DPL_E_ADDR;
	memset(p, 0, sizeof *p);
	p->ops = ops;
	p->cb = cb;
	p->port = port;
	p->k = k;
	p->ufp = ufp;
	p->hk.ctx = p;
	p->hk.start_using_tunnel = hk_start;
	p->hk.open_phy_tunnel = hk_open;
	p->hk.stop_using_tunnel = hk_stop;
	p->hk.close_phy_tunnel = hk_close;
	r = tb_dpin_init(&p->dpin, ops, &p->hk, regs[1 + k], atc, k);
	if (r)
		return r;
	r = tb_dpxbar_init(&p->xbar, ops, regs[0], atc);
	if (r)
		return r;
	p->tunnel_ok = tunnel_ok != 0;
	p->inited = 1;
	return 0;
}

int obtb_dpl_ps_gate(struct obtb_dpl *p)
{
	uint64_t r[3] = { 0, 0, 0 };

	p->atc_ps_ok = 0;
	if (!p->inited)
		return TB_ERR_INVAL;
	if (p->cb->dpclk(p->cb->ctx, OBTB_DPL_CLK_QUERY, 0, 0, r))
		return OBTB_DPL_E_CLK;
	p->ps = r[0];
	p->atc_ps_ok = 1;
	return 0;
}

/* before any dpin / dpxbar access or DP_CLK SET */
static int gate(const struct obtb_dpl *p)
{
	if (!p->inited)
		return TB_ERR_INVAL;
	if (!p->tunnel_ok)
		return OBTB_DPL_E_TUNNEL;
	if (!p->atc_ps_ok)
		return OBTB_DPL_E_PSGATE;
	return 0;
}

/* ---- S9 ---- */
int obtb_dpl_s9(struct obtb_dpl *p, struct obtb_dpl_s9 *s)
{
	const struct tb_ops *o;
	uint64_t r[3] = { 0, 0, 0 };
	uint32_t v04, v00;
	int g = gate(p), hw;

	if (s)
		memset(s, 0, sizeof *s);
	if (g)
		return g;
	if (p->acquired_s9)
		return OBTB_DPL_E_STATE;
	o = p->ops;
	hw = tb_dpin_tunnel_acquire(&p->dpin); /* NOHPD / the open hook's failure: nothing stays acquired */
	if (hw)
		return hw;
	p->acquired_s9 = 1;
	v04 = o->read32(o->ctx, p->dpin.base + TB_DPIN_IRQ_STATUS);
	v00 = o->read32(o->ctx, p->dpin.base + TB_DPIN_HPD_STATUS);
	if (v04 && v04 != 0xffffffffu)
		o->write32(o->ctx, p->dpin.base + TB_DPIN_IRQ_STATUS, v04); /* W1C by write-back, 0x04 only */
	if (s) {
		s->hpd00 = v00;
		s->irq04 = v04;
	}
	if (p->cb->dpclk(p->cb->ctx, OBTB_DPL_CLK_QUERY, 0, 0, r))
		hw = OBTB_DPL_E_CLK;
	else if (PS_ACT(r[0]) != 0xfu)
		hw = OBTB_DPL_E_PSOFF;
	if (s)
		s->ps = r[0];
	if (hw) {
		(void)tb_dpin_tunnel_release(&p->dpin);
		p->acquired_s9 = 0;
	}
	if (s)
		s->use = p->dpin.tunnel_use;
	return hw;
}

/* ---- the readiness wait (no blind delay) ---- */
static int xbar_wait_ready(struct obtb_dpl *p)
{
	const struct tb_ops *o = p->ops;
	uint64_t b = p->xbar.base, t0, t = 0;
	uint32_t bit = 1u << (2 * p->ufp), v = 0;
	unsigned i, ok = 0;

	t0 = p->cb->now_us(p->cb->ctx);
	for (i = 0; i < OBTB_DPL_READY_MAX_READS; i++) {
		v = o->read32(o->ctx, b + OBTB_DPL_XBAR_READY);
		t = p->cb->now_us(p->cb->ctx) - t0;
		if (v & bit) {
			ok = 1;
			break;
		}
		if (t >= OBTB_DPL_READY_CEIL_US)
			break;
	}
	p->ready_us = t > 0xffffffffu ? 0xffffffffu : (uint32_t)t;
	plog(p, ok ? "TBV DPXBAR READY us=%u 800=%08x 804=%08x 818=%08x 82c=%08x 808=%08x 81c=%08x"
		   : "TBV DPXBAR FAIL stage=ready us=%u 800=%08x 804=%08x 818=%08x 82c=%08x 808=%08x 81c=%08x",
	     p->ready_us, v, o->read32(o->ctx, b + TB_XBAR_STATUS_A), o->read32(o->ctx, b + TB_XBAR_STATUS_B),
	     o->read32(o->ctx, b + TB_XBAR_STATUS_C), o->read32(o->ctx, b + OBTB_DPL_XBAR_FIFO_RD1),
	     o->read32(o->ctx, b + OBTB_DPL_XBAR_STAT_OUT1));
	return ok;
}

/* ---- the actions ---- */
static int first(int a, int b)
{
	return a ? a : b;
}

static int act_activate(struct obtb_dpl *p)
{
	int hw;

	if (!p->acquired_s9 || p->act_use)
		return OBTB_DPL_E_STATE;
	hw = tb_dpin_tunnel_acquire(&p->dpin);
	if (hw)
		return hw;
	p->act_use = 1;
	hw = tb_dpxbar_connect(&p->xbar, &p->dpin, p->ufp, 0);
	if (!hw)
		hw = tb_dpin_make_active(&p->dpin, 1);
	return hw;
}

static int act_deactivate(struct obtb_dpl *p)
{
	int hw = tb_dpin_make_active(&p->dpin, 0);

	if (p->up) {
		int h2 = tb_dpxbar_take_down(&p->xbar, &p->dpin, p->ufp, 0);

		p->up = 0;
		hw = first(hw, h2);
	}
	if (p->dpin.tunnel_use > 1) {
		int h3 = tb_dpin_tunnel_release(&p->dpin);

		if (!h3)
			p->act_use = 0;
		hw = first(hw, h3);
	}
	return hw;
}

static int act_will_change(struct obtb_dpl *p)
{
	int hw = 0;

	if (p->up) {
		hw = tb_dpxbar_take_down(&p->xbar, &p->dpin, p->ufp, 0);
		p->up = 0;
	}
	return hw;
}

static int act_set_rate(struct obtb_dpl *p, unsigned r)
{
	if (clk_set(p, r))
		return OBTB_DPL_E_CLK;
	tb_dpxbar_pclk_ready(&p->xbar, p->k + 1u, r != 0);
	p->rate = r;
	return 0;
}

static int act_did_change(struct obtb_dpl *p)
{
	int hw;

	if (!p->rate)
		return 0; /* the link went down: no pixel clock, nothing to bring up */
	if (!p->acquired_s9)
		return OBTB_DPL_E_STATE;
	hw = tb_dpxbar_bring_up_nodelay(&p->xbar, &p->dpin, p->ufp, 0, p->rate);
	if (hw)
		return hw;
	if (!xbar_wait_ready(p)) {
		(void)tb_dpxbar_take_down(&p->xbar, &p->dpin, p->ufp, 0); /* undo the bring-up */
		return OBTB_DPL_E_READY;
	}
	p->up = 1;
	return tb_dpin_make_active(&p->dpin, 1);
}

int obtb_dpl_call(struct obtb_dpl *p, unsigned id, uint64_t value, uint64_t drive, uint64_t *answer, int *hwout)
{
	int hw;
	unsigned r = (unsigned)(value & 0xffu);

	(void)drive;
	if (answer)
		*answer = 0;
	if (hwout)
		*hwout = 0;
	hw = gate(p);
	if (!hw) {
		switch (id) {
		case OBTB_DPL_PC_ACTIVATE: hw = act_activate(p); break;
		case OBTB_DPL_PC_DEACTIVATE: hw = act_deactivate(p); break;
		case OBTB_DPL_PC_WILL_CHANGE: hw = act_will_change(p); break;
		case OBTB_DPL_PC_DID_CHANGE: hw = act_did_change(p); break;
		case OBTB_DPL_PC_SET_RATE:
			if (answer)
				*answer = r;
			hw = rate_ok(r) ? act_set_rate(p, r) : OBTB_DPL_E_RATE;
			break;
		default: hw = OBTB_DPL_E_ID; break;
		}
	}
	if (hwout)
		*hwout = hw;
	return hw ? 1 : 0;
}

int obtb_dpl_down(struct obtb_dpl *p)
{
	int hw = 0;

	if (!p->inited)
		return 0;
	if (p->dpin.tunnel_use) {
		if (p->dpin.active)
			hw = first(hw, tb_dpin_make_active(&p->dpin, 0));
		if (p->up) {
			hw = first(hw, tb_dpxbar_take_down(&p->xbar, &p->dpin, p->ufp, 0));
			p->up = 0;
		}
		while (p->dpin.tunnel_use) {
			int h = tb_dpin_tunnel_release(&p->dpin);

			if (h) {
				hw = first(hw, h);
				break;
			}
		}
	}
	p->acquired_s9 = 0;
	p->act_use = 0;
	if (p->rate && !gate(p)) { /* the last release already set rate 0; this covers a rate set without an acquire */
		if (clk_set(p, 0))
			hw = first(hw, OBTB_DPL_E_CLK);
		p->rate = 0;
		tb_dpxbar_pclk_ready(&p->xbar, p->k + 1u, 0);
	}
	return hw;
}
