/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_dpclk.c: see tbsvc_dpclk.h. Pure. Every access of the job goes through a tb_ops shim that calls dpclk_access_check first; after
 * the first refusal of a call the shim refuses everything (sticky), so no write follows a refused read. */
#include "tbsvc_dpclk.h"
#include "dpclk_allow.h"

struct dc_call {
	struct tbsvc_dpclk *d;
	const uint16_t *state;
	unsigned n; /* accesses made */
	int denied;
	uint64_t pa;
};

static int dc_ok(struct dc_call *c, uint64_t pa, unsigned acc)
{
	if (c->denied)
		return 0;
	if (dpclk_access_check(c->state, pa, 4, acc, 0) != TBSVC_OK) {
		c->denied = 1;
		c->pa = pa;
		return 0;
	}
	c->n++;
	return 1;
}

static uint32_t dc_rd(void *ctx, uint64_t pa)
{
	struct dc_call *c = ctx;

	return dc_ok(c, pa, TBSVC_ACC_R) ? c->d->hw->rd(c->d->hw->ctx, pa) : 0;
}

static void dc_wr(void *ctx, uint64_t pa, uint32_t v)
{
	struct dc_call *c = ctx;

	if (dc_ok(c, pa, TBSVC_ACC_W))
		c->d->hw->wr(c->d->hw->ctx, pa, v);
}

/* dp_phyclk's cfg check wants a poll32 in the ops; the resumable job never calls it, and a call would only fail */
static int dc_poll(void *ctx, uint64_t pa, uint32_t mask, uint32_t want, uint32_t us)
{
	(void)ctx;
	(void)pa;
	(void)mask;
	(void)want;
	(void)us;
	return TB_ERR_TIMEOUT;
}

int tbsvc_dpclk_cfg(unsigned port, struct tb_pclk_cfg *cfg)
{
	unsigned i;

	if (port != 2 && port != 3)
		return 0;
	cfg->atc = port - 1;
	cfg->clkgen = 0x280000000ULL;
	cfg->cfgblk = port == 2 ? 0x2ab200000ULL : 0x383200000ULL;
	for (i = 0; i < 4; i++)
		cfg->ps_dp[i] = (port == 2 ? 0x2883000b8ULL : 0x2883000d8ULL) + 8u * i;
	return 1;
}

void tbsvc_dpclk_init(struct tbsvc_dpclk *d, const struct tbsvc_dpclk_hw *hw)
{
	unsigned i;
	char *p = (char *)d;

	for (i = 0; i < sizeof *d; i++)
		p[i] = 0;
	d->hw = hw;
}

void tbsvc_dpclk_enable(struct tbsvc_dpclk *d, unsigned port, const struct tb_pclk_cfg *cfg)
{
	if (port != 2 && port != 3)
		return;
	d->p[port - 2].cfg = *cfg;
	d->p[port - 2].avail = 1;
}

static int map_err(int e)
{
	switch (e) {
	case TB_PCLK_ERR_GATE:
		return TBSVC_E_HW;
	case TB_PCLK_ERR_SRC:
	case TB_PCLK_ERR_SW:
		return TBSVC_E_TIMEOUT;
	default:
		return TBSVC_E_INVAL; /* TB_PCLK_ERR_RATE, TB_ERR_INVAL */
	}
}

static int do_query(struct tbsvc_dpclk *d, struct tbsvc_dpclk_port *p, struct dc_call *c, struct tbsvc_res *res)
{
	const struct tb_ops o = {c, dc_rd, dc_wr, dc_poll, 0, 0, 0, 0, 0};
	uint64_t ps, clk, sel, en, sta;

	ps = o.read32(c, p->cfg.ps_dp[0]);
	clk = o.read32(c, tb_dp_pclk_src_addr(&p->cfg, 1));
	sel = o.read32(c, p->cfg.cfgblk + TB_PCLK_SEL);
	en = o.read32(c, p->cfg.cfgblk + TB_PCLK_EN);
	sta = o.read32(c, p->cfg.cfgblk + TB_PCLK_STA);
	(void)d;
	if (c->denied)
		return TBSVC_E_DENIED;
	res->r[0] = ps | clk << 32;
	res->r[1] = sel | en << 32;
	res->r[2] = sta | (uint64_t)(p->active ? 1u + p->job.stage : 0u) << 32;
	return TBSVC_OK;
}

static int finish_job(struct tbsvc_dpclk_port *p, int st)
{
	p->active = 0;
	p->have_final = 1;
	p->final = st;
	return st;
}

static int do_set(struct tbsvc_dpclk *d, struct tbsvc_dpclk_port *p, struct dc_call *c, unsigned port, uint64_t arg)
{
	const struct tb_ops o = {c, dc_rd, dc_wr, dc_poll, 0, 0, 0, 0, 0};
	unsigned pclk = (unsigned)(arg & 0xffu), rate = (unsigned)((arg >> 8) & 0xffu);
	int r;

	if (arg >> 16 || pclk < 1 || pclk > 2 || (rate && !tb_dp_pclk_src(rate)))
		return TBSVC_E_INVAL;
	if (p->active)
		return TBSVC_E_BUSY;
	if (!(c->state[port] & TBSVC_PRE_ATC_PS))
		return TBSVC_E_PRECOND;
	/* Rate 0 (switch off only) needs no tunnel on purpose: the guest sends it before the tunnel is bound (macOS order openTunnel -> initDPTunnel ->
	 * connectTo) and after it is gone. It writes only the CFG_BLK switch words, with the ATC power state held; a non-zero rate also needs a live tunnel. */
	if (rate && !d->hw->bound(d->hw->ctx, port, pclk - 1u))
		return TBSVC_E_PRECOND;
	p->have_final = 0;
	p->rate = rate;
	r = tb_dp_phyclk_start(&o, &p->cfg, &p->job, pclk, rate, d->hw->now_us(d->hw->ctx));
	if (c->denied)
		return finish_job(p, TBSVC_E_DENIED);
	if (r == TB_PCLK_PENDING) {
		p->active = 1;
		return TBSVC_PENDING;
	}
	p->have_final = 0; /* refused before any write: nothing to report later */
	return map_err(r);
}

static int do_status(struct tbsvc_dpclk *d, struct tbsvc_dpclk_port *p, struct dc_call *c, struct tbsvc_res *res)
{
	const struct tb_ops o = {c, dc_rd, dc_wr, dc_poll, 0, 0, 0, 0, 0};
	int r;

	if (!p->active) {
		if (!p->have_final)
			return TBSVC_E_PRECOND; /* no job since init or since a refused SET */
		res->r[0] = p->rate;
		return p->final;
	}
	r = tb_dp_phyclk_step(&o, &p->cfg, &p->job, d->hw->now_us(d->hw->ctx));
	if (c->denied)
		return finish_job(p, TBSVC_E_DENIED);
	if (r == TB_PCLK_PENDING)
		return TBSVC_PENDING;
	res->r[0] = p->rate;
	return finish_job(p, r == TB_OK ? TBSVC_OK : map_err(r));
}

int tbsvc_dpclk_handler(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res)
{
	struct tbsvc_dpclk *d = hctx;
	struct tbsvc_dpclk_port *p;
	struct dc_call c;
	unsigned port = req->port;
	int st;

	/* the counters are diagnostics: atomic adds, so vCPUs do not tear them; last_denied_pa is a best-effort last value */
	__atomic_fetch_add(&d->calls, 1, __ATOMIC_RELAXED);
	if ((port != 2 && port != 3) || req->a[1] > TBSVC_DPCLK_STATUS) {
		__atomic_fetch_add(&d->err, 1, __ATOMIC_RELAXED);
		return TBSVC_E_INVAL;
	}
	p = &d->p[port - 2];
	if (!p->avail) {
		__atomic_fetch_add(&d->err, 1, __ATOMIC_RELAXED);
		return TBSVC_E_HW;
	}
	/* Both locks, port first: TB_PWR changes the ATC power state under its own lock, and the state checked below must hold until the last access.
	 * Neither is ever waited for (trylocks), so the order cannot deadlock. */
	if (!d->hw->trylock(d->hw->ctx, port)) {
		__atomic_fetch_add(&d->busy, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&d->err, 1, __ATOMIC_RELAXED);
		return TBSVC_E_BUSY;
	}
	if (!d->hw->pwr_trylock(d->hw->ctx)) {
		d->hw->unlock(d->hw->ctx, port);
		__atomic_fetch_add(&d->busy, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&d->err, 1, __ATOMIC_RELAXED);
		return TBSVC_E_BUSY;
	}
	c.d = d;
	c.state = s->state;
	c.n = 0;
	c.denied = 0;
	c.pa = 0;
	switch (req->a[1]) {
	case TBSVC_DPCLK_QUERY:
		st = (s->state[port] & TBSVC_PRE_ATC_PS) ? do_query(d, p, &c, res) : TBSVC_E_PRECOND;
		break;
	case TBSVC_DPCLK_SET:
		st = do_set(d, p, &c, port, req->a[2]);
		break;
	default:
		st = do_status(d, p, &c, res);
		break;
	}
	d->hw->pwr_unlock(d->hw->ctx);
	d->hw->unlock(d->hw->ctx, port);
	if (c.denied) {
		__atomic_fetch_add(&d->denied, 1, __ATOMIC_RELAXED);
		d->last_denied_pa = c.pa;
	}
	if (st == TBSVC_PENDING)
		__atomic_fetch_add(&d->pending, 1, __ATOMIC_RELAXED);
	else if (st == TBSVC_OK)
		__atomic_fetch_add(&d->ok, 1, __ATOMIC_RELAXED);
	else
		__atomic_fetch_add(&d->err, 1, __ATOMIC_RELAXED);
	if (st == TBSVC_E_TIMEOUT)
		__atomic_fetch_add(&d->timeouts, 1, __ATOMIC_RELAXED);
	return st;
}
