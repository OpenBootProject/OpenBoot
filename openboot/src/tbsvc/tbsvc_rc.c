/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_rc.c: TB_RC handler (see tbsvc_rc.h). Pure: register access through the ops table, no wait, no print. */
#include "tbsvc_rc.h"
#include "tb_ps_word.h"

struct budget {
	struct tbsvc_rc *r;
	unsigned left;
};

static uint32_t b_rd(struct budget *b, uint64_t pa)
{
	b->left--;
	b->r->accesses++;
	return b->r->ops.rd(b->r->ops.ctx, pa);
}

static void b_wr(struct budget *b, uint64_t pa, uint32_t v)
{
	b->left--;
	b->r->accesses++;
	b->r->ops.wr(b->r->ops.ctx, pa, v);
}

static void pre_set(struct tbsvc *s, const struct tbsvc_rc *r, uint16_t set, uint16_t clear)
{
	s->state[r->cfg.port] = (uint16_t)((s->state[r->cfg.port] & ~clear) | set);
}

int tbrc_init(struct tbsvc_rc *r, const struct tbrc_ops *ops, const struct tbrc_cfg *cfg)
{
	unsigned i;

	r->ready = 0;
	if (!ops || !ops->rd || !ops->wr || !ops->now || !ops->tpu || !cfg)
		return TBSVC_E_INVAL;
	if (cfg->port < 2 || cfg->port > TBSVC_NPORTS)
		return TBSVC_E_INVAL; /* port 1 (apciec0, the debug link) never has a TB_RC root */
	if (!cfg->gate_ps || (cfg->gate_ps & 3) || !cfg->p0 || !cfg->i2a || cfg->npar > TBRC_MAX_PAR)
		return TBSVC_E_INVAL;
	for (i = 0; i < cfg->npar; i++)
		if (!cfg->par_ps[i] || (cfg->par_ps[i] & 3))
			return TBSVC_E_INVAL;
	if (cfg->pool_base > 0x200 || cfg->pool_count > 0x200 || cfg->pool_base + cfg->pool_count > 0x200 || !cfg->pool_count)
		return TBSVC_E_INVAL; /* a table value has 9 bits */
	if (!cfg->spi_count) {
		if (cfg->spi_base || cfg->pool_base + cfg->pool_count > 0x100)
			return TBSVC_E_INVAL; /* identity: the line is the table index, so it must be an index */
	} else if (cfg->spi_count != cfg->pool_count || cfg->spi_base > 0x100 || cfg->spi_base + cfg->spi_count > 0x100) {
		return TBSVC_E_INVAL;
	}
	if ((cfg->msi_lo & 0xf) || cfg->msi_hi > 0x3ff || !cfg->msi_lo)
		return TBSVC_E_INVAL;
	r->ops = *ops;
	r->cfg = *cfg;
	r->want = 0;
	r->phase = TBRC_P_IDLE;
	r->own = 0;
	r->gate_on = r->msi_on = 0;
	r->msi_ph = 0;
	r->msi_k = 0;
	r->t_write = 0;
	r->accesses = r->call_max = r->writes = 0;
	r->p0_ok = r->p0_refused = r->p0_last_off = 0;
	r->p0_last_rc = 0;
	r->ready = 1;
	return TBSVC_OK;
}

static uint32_t state_bits(const struct tbsvc_rc *r)
{
	return (r->gate_on ? TBRC_ST_GATE_ON : 0) | ((r->phase != TBRC_P_IDLE && r->phase != TBRC_P_DONE) ? TBRC_ST_GATE_BUSY : 0) | (r->msi_on ? TBRC_ST_MSI_ON : 0);
}

/* one level change of the gate word, resumable: TBSVC_OK when done, TBSVC_PENDING, E_TIMEOUT or E_HW */
static int gate_run(struct tbsvc *s, struct tbsvc_rc *r, struct budget *b, unsigned want)
{
	const uint64_t ps = r->cfg.gate_ps;
	uint32_t v, w;
	int act;

	if (r->phase == TBRC_P_DONE && r->want == want)
		return TBSVC_OK;
	if (r->want != want || r->phase == TBRC_P_DONE) { /* a new level change */
		r->want = (uint8_t)want;
		r->phase = TBRC_P_IDLE;
		r->own = 0;
	}
	for (;;) {
		if (b->left < 3)
			return TBSVC_PENDING;
		v = b_rd(b, ps);
		switch (r->phase) {
		case TBRC_P_IDLE:
			act = pmgr_ps_step(v, want, PMGR_PS_PH_FRESH, &w);
			if (act == PMGR_PS_UNTRUSTED)
				return TBSVC_E_HW; /* never written */
			if (act == PMGR_PS_NONE) { /* TARGET already at want: the settle checks below decide */
				r->phase = TBRC_P_LEVEL;
				continue;
			}
			b_wr(b, ps, w);
			r->writes++;
			r->own = 1;
			r->t_write = r->ops.now(r->ops.ctx);
			r->phase = pmgr_ps_is_b28(v) ? TBRC_P_B28 : TBRC_P_LEVEL;
			continue;
		case TBRC_P_B28: /* wait ACTUAL f, then the level write */
			if (((v & PMGR_PS_W_ACTUAL) >> 4) != PMGR_PS_W_RUN)
				goto wait;
			r->phase = TBRC_P_LEVEL;
			(void)pmgr_ps_step(v, want, PMGR_PS_PH_LEVEL, &w);
			b_wr(b, ps, w);
			r->writes++;
			r->t_write = r->ops.now(r->ops.ctx);
			continue;
		case TBRC_P_LEVEL: /* wait ACTUAL == want */
			if (((v & PMGR_PS_W_ACTUAL) >> 4) != want)
				goto wait;
			r->phase = TBRC_P_CLR30;
			continue;
		case TBRC_P_CLR30:
			act = pmgr_ps_step(v, want, PMGR_PS_PH_CLR30, &w);
			if (act == PMGR_PS_WRITE && r->own) {
				b_wr(b, ps, w);
				r->writes++;
			}
			r->phase = TBRC_P_CLR10;
			continue;
		case TBRC_P_CLR10:
			act = pmgr_ps_step(v, want, PMGR_PS_PH_CLR10, &w);
			if (act == PMGR_PS_WRITE && r->own) {
				b_wr(b, ps, w);
				r->writes++;
			}
			r->phase = TBRC_P_DONE;
			r->gate_on = want == PMGR_PS_W_RUN;
			if (want == PMGR_PS_W_RUN)
				pre_set(s, r, TBSVC_PRE_RC_UP, 0);
			else
				pre_set(s, r, 0, TBSVC_PRE_RC_UP);
			return TBSVC_OK;
		default:
			return TBSVC_E_HW;
		}
	}
wait:
	if (r->t_write && r->ops.now(r->ops.ctx) - r->t_write > (uint64_t)TBRC_CEILING_US * r->ops.tpu)
		return TBSVC_E_TIMEOUT; /* the request is kept: the next call goes on polling */
	return TBSVC_PENDING;
}

static int parents_run(struct tbsvc_rc *r, struct budget *b)
{
	unsigned i;

	for (i = 0; i < r->cfg.npar; i++) {
		if (b->left < 2)
			return -1;
		if (((b_rd(b, r->cfg.par_ps[i]) & PMGR_PS_W_ACTUAL) >> 4) != PMGR_PS_W_RUN)
			return 0;
	}
	return 1;
}

/* MSI on / off, resumable: the table has pool_count entries (up to 96 per root), and one access takes about 0.7 us on the root's page, so a call writes at most
 * TBRC_MSI_CHUNK entries and answers PENDING until the table is complete (the driver's wait loop calls again; MSICFG is the last write of on, the first of off) */
static int op_msi(struct tbsvc *s, struct tbsvc_rc *r, struct budget *b, unsigned on)
{
	const struct tbrc_cfg *c = &r->cfg;
	const unsigned tbl = c->spi_count ? c->spi_base : c->pool_base; /* first table index */
	unsigned n;

	if (on) {
		if (!r->gate_on || r->phase != TBRC_P_DONE || r->want != PMGR_PS_W_RUN || !(s->state[r->cfg.port] & TBSVC_PRE_DART_UP))
			return TBSVC_E_PRECOND;
		if (r->msi_on)
			return TBSVC_OK;
		if (r->msi_ph == 2)
			return TBSVC_E_BUSY; /* an off is half done */
		if (r->msi_ph == 0) {
			if (!(b_rd(b, c->p0 + TBRC_P0_STATUS) & 1u))
				return TBSVC_E_PRECOND; /* the port is not enabled: the page does not take writes yet */
			b_wr(b, c->i2a + TBRC_I2A_ENABLE, 1);
			b_wr(b, c->p0 + TBRC_P0_MSIADDR, c->msi_lo);
			b_wr(b, c->p0 + TBRC_P0_MSIADDRH, c->msi_hi);
			r->msi_ph = 1;
			r->msi_k = 0;
		}
		for (n = 0; r->msi_k < c->pool_count && n < TBRC_MSI_CHUNK; n++, r->msi_k++)
			b_wr(b, c->p0 + TBRC_P0_TABLE + 4u * (tbl + r->msi_k), 0x80000000u | (c->pool_base + r->msi_k));
		if (r->msi_k < c->pool_count)
			return TBSVC_PENDING;
		b_wr(b, c->p0 + TBRC_P0_MSICFG, 1);
		r->msi_on = 1;
		r->msi_ph = 0;
		return TBSVC_OK;
	}
	if (!r->msi_on && !r->msi_ph)
		return TBSVC_OK;
	if (!r->gate_on)
		return TBSVC_E_PRECOND;
	if (r->msi_ph != 2) { /* start: the interrupts stop first, then the entries go (those a half-done on wrote are the first msi_k) */
		b_wr(b, c->p0 + TBRC_P0_MSICFG, 0);
		r->msi_on = 0;
		r->msi_k = r->msi_ph == 1 ? r->msi_k : c->pool_count;
		r->msi_ph = 2;
	}
	for (n = 0; r->msi_k && n < TBRC_MSI_CHUNK; n++) {
		r->msi_k--;
		b_wr(b, c->p0 + TBRC_P0_TABLE + 4u * (tbl + r->msi_k), 0);
	}
	if (r->msi_k)
		return TBSVC_PENDING;
	r->msi_ph = 0;
	return TBSVC_OK;
}

int tbrc_event_pool(uint32_t ev, uint32_t irqs_per_die, uint32_t pool_base, uint32_t pool_count, uint32_t *idx)
{
	uint32_t die = ev >> 24, type = (ev >> 16) & 0xffu, num = ev & 0xffffu;
	uint64_t vec, lo = (uint64_t)TBRC_AIC_VEC0 + pool_base;

	if (type != TBRC_EV_TYPE_HW || !irqs_per_die || num >= irqs_per_die || !pool_count)
		return 0;
	vec = (uint64_t)die * irqs_per_die + num;
	if (vec < lo || vec - lo >= pool_count)
		return 0;
	*idx = pool_base + (uint32_t)(vec - lo);
	return 1;
}

int tbrc_event_spi(uint32_t ev, uint32_t irqs_per_die, uint32_t pool_base, uint32_t pool_count, uint32_t spi_base, uint32_t *spi)
{
	uint32_t line;

	if (!tbrc_event_pool(ev, irqs_per_die, pool_base, pool_count, &line))
		return 0;
	*spi = spi_base + (line - pool_base);
	return 1;
}

int tbrc_msi_plan(uint32_t frame_base, uint32_t frame_count, uint32_t lowest, uint32_t host_lines, uint32_t floor, unsigned ord, unsigned nroots, uint32_t *blk)
{
	uint64_t b;

	if (!frame_count || !nroots || ord >= nroots || host_lines > 0x200 || frame_base < 144 || (uint64_t)frame_base + frame_count > 0x100)
		return -1; /* the table has 256 entries; 140..143 are the GPU's */
	if (lowest < floor)
		return -1; /* the blocks would overlap the lines of a non-TB host (the Wi-Fi host) on the same table */
	b = (uint64_t)lowest + (uint64_t)ord * frame_count;
	if (b + frame_count > host_lines)
		return -1;
	*blk = (uint32_t)b;
	return 0;
}

int tbrc_handler(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res)
{
	struct tbsvc_rc *r = hctx;
	struct budget b;
	unsigned op = (unsigned)req->a[1], arg = (unsigned)req->a[2];
	int st, pr;

	if (!r || !r->ready)
		return TBSVC_E_NOSYS;
	if (req->port != r->cfg.port)
		return TBSVC_E_DENIED;
	if (req->a[2] > 1 && op != TBRC_OP_QUERY && op != TBRC_OP_P0STAT)
		return TBSVC_E_INVAL;
	b.r = r;
	b.left = TBRC_CALL_ACCESSES;
	switch (op) {
	case TBRC_OP_QUERY:
		res->r[0] = state_bits(r);
		res->r[1] = TBRC_CAP_PCIE | TBRC_CAP_MSI;
		res->r[2] = r->accesses;
		return TBSVC_OK;
	case TBRC_OP_P0STAT:
		res->r[0] = r->p0_ok;
		res->r[1] = r->p0_refused;
		res->r[2] = ((uint64_t)r->p0_last_off << 32) | (uint32_t)(-r->p0_last_rc);
		return TBSVC_OK;
	case TBRC_OP_PCIE:
		if (arg) {
			if (r->no_isolation)
				return TBSVC_E_PRECOND; /* page 0 is still guest-mapped: the trap is bypassed */
			if (!(s->state[r->cfg.port] & TBSVC_PRE_CIO_PS))
				return TBSVC_E_PRECOND; /* ACIO is not ON */
			if (r->phase != TBRC_P_DONE || r->want != PMGR_PS_W_RUN) {
				pr = parents_run(r, &b);
				if (pr < 0)
					return TBSVC_E_BUSY;
				if (!pr)
					return TBSVC_E_PRECOND;
			}
			st = gate_run(s, r, &b, PMGR_PS_W_RUN);
		} else {
			if ((s->state[r->cfg.port] & TBSVC_PRE_DART_UP) || r->msi_on || r->msi_ph)
				return TBSVC_E_PRECOND; /* TB_DART REMOVE and MSI clear first */
			st = gate_run(s, r, &b, 0);
		}
		break;
	case TBRC_OP_MSI:
		st = op_msi(s, r, &b, arg);
		break;
	default:
		return TBSVC_E_INVAL;
	}
	if (TBRC_CALL_ACCESSES - b.left > r->call_max)
		r->call_max = TBRC_CALL_ACCESSES - b.left;
	res->r[0] = state_bits(r);
	res->r[1] = r->accesses;
	res->r[2] = r->writes;
	return st;
}

int tbrc_set_handler(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res)
{
	const struct tbrc_set *set = hctx;

	if (!set || req->port < 2 || req->port > TBSVC_NPORTS || !set->root[req->port])
		return TBSVC_E_DENIED; /* a port whose root has no TB_RC: nothing is touched */
	return tbrc_handler(s, set->root[req->port], req, res);
}
