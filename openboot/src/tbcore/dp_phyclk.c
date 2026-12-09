/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* dp_phyclk.c: see dp_phyclk.h. C99, no globals. */
#include "dp_phyclk.h"

unsigned tb_dp_pclk_src(unsigned rate)
{
	switch (rate) {
	case 0x06: return 10;
	case 0x0a: return 9;
	case 0x14: return 8;
	case 0x1e: return 7;
	default: return 0;
	}
}

uint64_t tb_dp_pclk_src_addr(const struct tb_pclk_cfg *c, unsigned pclk)
{
	if (!c || (c->atc != 1 && c->atc != 2) || pclk < 1 || pclk > 4)
		return 0;
	return c->clkgen + 0x48u + c->atc * 0x10u + (pclk - 1u) * 4u;
}

static int cfg_ok(const struct tb_ops *o, const struct tb_pclk_cfg *c, unsigned pclk)
{
	return o && o->read32 && o->write32 && o->poll32 && c && (c->atc == 1 || c->atc == 2) && c->clkgen && c->cfgblk && (pclk == 1 || pclk == 2);
}

static int gate_on(const struct tb_ops *o, const struct tb_pclk_cfg *c, unsigned pclk)
{
	return ((o->read32(o->ctx, c->ps_dp[pclk - 1]) >> 4) & 0xfu) == 0xfu;
}

/* the switch fields of pclk n (1..2 here; S15 1.4: SWITCHn select [3n-1:3n-3] = n on / 7 off, DPTX_OUT_CLKn_MODE b(11+n) = UHBR, enable and status
 * bit 1 + 7 (n - 1)) */
static uint32_t sel_mask(unsigned pclk) { return TB_PCLK_SEL1_MASK << (3u * (pclk - 1u)); }
static uint32_t uhbr_bit(unsigned pclk) { return TB_PCLK_UHBR1 << (pclk - 1u); }
static uint32_t en_bit(unsigned pclk) { return TB_PCLK_EN1 << (7u * (pclk - 1u)); }

/* the switch of pclk n: select, UHBR bit, enable, then the status */
static int sw(const struct tb_ops *o, const struct tb_pclk_cfg *c, unsigned pclk, int on)
{
	uint32_t v;

	v = o->read32(o->ctx, c->cfgblk + TB_PCLK_SEL);
	v = (v & ~(sel_mask(pclk) | uhbr_bit(pclk))) | ((on ? pclk : 7u) << (3u * (pclk - 1u)));
	o->write32(o->ctx, c->cfgblk + TB_PCLK_SEL, v);
	v = o->read32(o->ctx, c->cfgblk + TB_PCLK_EN);
	v = on ? (v | en_bit(pclk)) : (v & ~en_bit(pclk));
	o->write32(o->ctx, c->cfgblk + TB_PCLK_EN, v);
	if (o->poll32(o->ctx, c->cfgblk + TB_PCLK_STA, en_bit(pclk), on ? en_bit(pclk) : 0, TB_PCLK_SW_US) != TB_OK)
		return TB_PCLK_ERR_SW;
	return TB_OK;
}

int tb_dp_phyclk_set(const struct tb_ops *o, const struct tb_pclk_cfg *c, unsigned pclk, unsigned rate)
{
	unsigned src = tb_dp_pclk_src(rate);
	uint64_t a;
	uint32_t v;

	if (!cfg_ok(o, c, pclk))
		return TB_ERR_INVAL;
	if (rate && !src)
		return TB_PCLK_ERR_RATE;
	if (!gate_on(o, c, pclk))
		return TB_PCLK_ERR_GATE;
	if (!rate)
		return sw(o, c, pclk, 0);
	a = tb_dp_pclk_src_addr(c, pclk);
	v = o->read32(o->ctx, a);
	o->write32(o->ctx, a, (v & ~TB_PCLK_SRC_MASK) | (src << 24));
	if (o->poll32(o->ctx, a, TB_PCLK_SRC_BUSY, 0, TB_PCLK_SRC_US) != TB_OK)
		return TB_PCLK_ERR_SRC;
	return sw(o, c, pclk, 1);
}

int tb_dp_phyclk_init_tunnel(const struct tb_ops *o, const struct tb_pclk_cfg *c, unsigned pclk)
{
	return tb_dp_phyclk_set(o, c, pclk, 0);
}

static int job_fail(struct tb_pclk_job *j, int err)
{
	j->stage = TB_PCLK_J_DONE;
	j->err = err;
	return err;
}

int tb_dp_phyclk_start(const struct tb_ops *o, const struct tb_pclk_cfg *c, struct tb_pclk_job *j, unsigned pclk, unsigned rate,
		       uint64_t now_us)
{
	unsigned src = tb_dp_pclk_src(rate);
	uint64_t a;
	uint32_t v;

	if (!j)
		return TB_ERR_INVAL;
	j->pclk = pclk;
	j->rate = rate;
	j->deadline_us = 0;
	if (!cfg_ok(o, c, pclk))
		return job_fail(j, TB_ERR_INVAL);
	if (rate && !src)
		return job_fail(j, TB_PCLK_ERR_RATE);
	if (!gate_on(o, c, pclk))
		return job_fail(j, TB_PCLK_ERR_GATE);
	j->err = TB_OK;
	if (!rate) {
		j->stage = TB_PCLK_J_SW_SEL;
		return TB_PCLK_PENDING;
	}
	a = tb_dp_pclk_src_addr(c, pclk);
	v = o->read32(o->ctx, a);
	o->write32(o->ctx, a, (v & ~TB_PCLK_SRC_MASK) | (src << 24));
	j->stage = TB_PCLK_J_SRC_WAIT;
	j->deadline_us = now_us + TB_PCLK_SRC_US;
	return TB_PCLK_PENDING;
}

int tb_dp_phyclk_step(const struct tb_ops *o, const struct tb_pclk_cfg *c, struct tb_pclk_job *j, uint64_t now_us)
{
	int on;
	uint32_t v;

	if (!o || !o->read32 || !o->write32 || !c || !j)
		return TB_ERR_INVAL;
	on = j->rate != 0;
	switch (j->stage) {
	case TB_PCLK_J_SRC_WAIT:
		if (!(o->read32(o->ctx, tb_dp_pclk_src_addr(c, j->pclk)) & TB_PCLK_SRC_BUSY)) {
			j->stage = TB_PCLK_J_SW_SEL;
			return TB_PCLK_PENDING;
		}
		if (now_us >= j->deadline_us)
			return job_fail(j, TB_PCLK_ERR_SRC);
		return TB_PCLK_PENDING;
	case TB_PCLK_J_SW_SEL:
		v = o->read32(o->ctx, c->cfgblk + TB_PCLK_SEL);
		v = (v & ~(sel_mask(j->pclk) | uhbr_bit(j->pclk))) | ((on ? j->pclk : 7u) << (3u * (j->pclk - 1u)));
		o->write32(o->ctx, c->cfgblk + TB_PCLK_SEL, v);
		j->stage = TB_PCLK_J_SW_EN;
		return TB_PCLK_PENDING;
	case TB_PCLK_J_SW_EN:
		v = o->read32(o->ctx, c->cfgblk + TB_PCLK_EN);
		v = on ? (v | en_bit(j->pclk)) : (v & ~en_bit(j->pclk));
		o->write32(o->ctx, c->cfgblk + TB_PCLK_EN, v);
		j->stage = TB_PCLK_J_SW_WAIT;
		j->deadline_us = now_us + TB_PCLK_SW_US;
		return TB_PCLK_PENDING;
	case TB_PCLK_J_SW_WAIT:
		if ((o->read32(o->ctx, c->cfgblk + TB_PCLK_STA) & en_bit(j->pclk)) == (on ? en_bit(j->pclk) : 0)) {
			j->stage = TB_PCLK_J_DONE;
			return TB_OK;
		}
		if (now_us >= j->deadline_us)
			return job_fail(j, TB_PCLK_ERR_SW);
		return TB_PCLK_PENDING;
	default:
		return j->err;
	}
}
