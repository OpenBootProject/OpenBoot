/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tb_pwr_engine.c: see tb_pwr_engine.h. Pure C99, no libc calls, no globals. */
#include "tb_pwr_engine.h"
#include "tb_ps_word.h"

#define ACT(v) (((v) >> 4) & 0xfu)

static uint8_t lvl_of(uint32_t v)
{
	return ACT(v) == 0xfu && (v & 0xfu) == 0xfu ? TBE_LVL_RUN : ACT(v) == 0 ? TBE_LVL_OFF : TBE_UNSETTLED;
}

int tbe_writable(const struct tbe *e, unsigned i)
{
	return i < TBP_MAXDEV && ((e->writable >> i) & 1u);
}

void tbe_init(struct tbe *e, const struct tbp_port *t)
{
	unsigned i;

	e->t = t;
	e->sh = 0;
	e->writable = 0;
	e->stuck = 0;
	e->acio_on = 0;
	e->ceiling_us = TBE_CEILING_US;
	e->writes = 0;
	for (i = 0; i < TBP_MAXDEV; i++) {
		struct tbe_dev *d = &e->d[i];
		const struct tbp_dev *td = &t->dev[i];

		d->req = TBE_LVL_OFF;
		d->tgt = TBE_LVL_OFF;
		d->own = 0;
		d->late = 0;
		d->last = 0;
		d->t_write = 0;
		d->settle_ticks = 0;
		d->max_settle = 0;
		d->writes = 0;
		d->bad = 0;
		d->rel = 0;
		d->settled = TBE_UNSETTLED;
		d->sub = TBE_S_IDLE;
		if (i >= t->ndev)
			continue;
		d->last = td->init_v;
		if (td->flags & TBP_F_WASON) {
			d->settled = TBE_LVL_RUN;
		} else if (!(td->flags & TBP_F_NOPS)) {
			d->settled = lvl_of(td->init_v);
			if (tbp_in_acio_closure(t, i) && !(td->flags & TBP_F_PHY)) /* the PHY gates are nobody's to write (plan 1) */
				e->writable |= 1u << i;
		}
		if (d->settled == TBE_LVL_OFF || d->settled == TBE_UNSETTLED)
			d->sub = TBE_S_DONE; /* at its (OFF) request already; a moving word waits for a request, it is not ours to finish */
	}
}

void tbe_share_init(struct tbe_share *sh)
{
	unsigned char *z = (unsigned char *)sh;
	unsigned i;

	for (i = 0; i < sizeof *sh; i++)
		z[i] = 0;
}

static int share_find(const struct tbe_share *sh, uint64_t ps)
{
	unsigned k;

	for (k = 0; k < sh->n; k++)
		if (sh->s[k].ps == ps)
			return (int)k;
	return -1;
}

int tbe_share_attach(struct tbe_share *sh, struct tbe *e)
{
	unsigned i, pass, nnew = 0;

	if (!sh || !e || !e->t)
		return -1;
	for (pass = 0; pass < 2; pass++) /* pass 0 checks the room, pass 1 registers: a refusal changes nothing */
		for (i = 0; i < e->t->ndev; i++) {
			const struct tbp_dev *td = &e->t->dev[i];
			int k;

			if (!(td->flags & TBP_F_SHARED) || !tbe_writable(e, i))
				continue;
			k = share_find(sh, td->ps);
			if (!pass) {
				if (k < 0 ? sh->n + ++nnew > TBE_NSHARE : sh->s[k].nh >= TBE_NHOLD)
					return -1;
				continue;
			}
			if (k < 0) {
				k = (int)sh->n++;
				sh->s[k].ps = td->ps;
				sh->s[k].el2_on = 0;
				sh->s[k].nh = 0;
			}
			sh->s[k].h[sh->s[k].nh] = e;
			sh->s[k].ix[sh->s[k].nh] = (uint8_t)i;
			sh->s[k].nh++;
		}
	e->sh = sh;
	return 0;
}

void tbe_request(struct tbe *e, int on)
{
	unsigned i;

	e->acio_on = on ? 1 : 0;
	e->stuck = 0;
	for (i = 0; i < e->t->ndev; i++)
		if (tbp_in_acio_closure(e->t, i)) {
			e->d[i].req = on ? TBE_LVL_RUN : TBE_LVL_OFF;
			e->d[i].bad = 0; /* a new request looks again */
		}
}

void tbe_note(struct tbe *e, unsigned i, uint32_t v)
{
	if (i >= e->t->ndev || tbe_writable(e, i) || (e->t->dev[i].flags & (TBP_F_WASON | TBP_F_NOPS)))
		return;
	e->d[i].last = v;
	e->d[i].settled = lvl_of(v);
}

int tbe_bad(const struct tbe *e, int *ix)
{
	unsigned i;

	for (i = 0; i < e->t->ndev; i++)
		if (e->d[i].bad) {
			if (ix)
				*ix = (int)i;
			return 1;
		}
	if (ix)
		*ix = -1;
	return 0;
}

/* the level a device counts as being at, for its parents' and children's order checks */
static uint8_t eff(const struct tbe *e, unsigned i)
{
	const struct tbp_dev *td = &e->t->dev[i];

	if (td->flags & TBP_F_WASON)
		return TBE_LVL_RUN;
	if (td->flags & TBP_F_NOPS)
		return tbp_in_acio_closure(e->t, i) ? e->d[i].req : TBE_LVL_OFF;
	return e->d[i].settled;
}

static int parents_up(const struct tbe *e, unsigned i)
{
	unsigned k;

	for (k = 0; k < e->t->dev[i].np; k++)
		if (eff(e, e->t->dev[i].par[k]) != TBE_LVL_RUN)
			return 0;
	return 1;
}

static int children_down(const struct tbe *e, unsigned i)
{
	unsigned j, k;

	for (j = i + 1; j < e->t->ndev; j++) /* children come after their parents */
		for (k = 0; k < e->t->dev[j].np; k++)
			if (e->t->dev[j].par[k] == i && eff(e, j) != TBE_LVL_OFF)
				return 0;
	return 1;
}

/* the share entry of a shared device, NULL for any other device or without a share */
static struct tbe_share_ent *share_ent(const struct tbe *e, unsigned i)
{
	int k;

	if (!e->sh || !(e->t->dev[i].flags & TBP_F_SHARED))
		return 0;
	k = share_find(e->sh, e->t->dev[i].ps);
	return k < 0 ? 0 : &e->sh->s[k];
}

/* another port holds shared device i: its request for it is RUN and taken up, or one of its children of it is not settled off */
static int others_hold(const struct tbe *e, unsigned i)
{
	const struct tbe_share_ent *s = share_ent(e, i);
	unsigned k;

	for (k = 0; s && k < s->nh; k++) {
		const struct tbe *o = s->h[k];
		unsigned j = s->ix[k];

		if (o == e)
			continue;
		if ((o->d[j].req == TBE_LVL_RUN && o->d[j].tgt == TBE_LVL_RUN) || !children_down(o, j))
			return 1;
	}
	return 0;
}

/* EL2 raised device i: for a shared device any port's write towards RUN since it last settled off, else this engine's own writes */
static int el2_raised(const struct tbe *e, unsigned i)
{
	const struct tbe_share_ent *s = share_ent(e, i);

	return s ? s->el2_on : e->d[i].writes != 0;
}

static void settled_off(const struct tbe *e, unsigned i)
{
	struct tbe_share_ent *s = share_ent(e, i);

	if (s)
		s->el2_on = 0;
}

/* OFF request on a shared device another port still holds: no write, let go of it (not pending, settled unknown) */
static int let_go(struct tbe *e, unsigned i)
{
	struct tbe_dev *d = &e->d[i];

	if (d->tgt != TBE_LVL_OFF || !others_hold(e, i))
		return 0;
	d->sub = TBE_S_DONE;
	d->rel = 1;
	d->late = 0;
	d->settled = TBE_UNSETTLED;
	return 1;
}

struct run {
	struct tbe *e;
	const struct tbe_hw *hw;
	uint64_t deadline;
	int wrote, late, hw_bad, out_of_time;
};

/* deadline check before every register access: the access must fit before the deadline at its stated worst-case cost */
static int may(struct run *r, uint64_t pa)
{
	uint64_t need = r->hw->cost ? r->hw->cost(r->hw->ctx, pa) : 0;

	if (r->hw->now(r->hw->ctx) + need >= r->deadline) {
		r->out_of_time = 1;
		return 0;
	}
	return 1;
}

static void wr(struct run *r, unsigned i, uint32_t w)
{
	struct tbe_dev *d = &r->e->d[i];

	r->hw->wr(r->hw->ctx, r->e->t->dev[i].ps, w);
	if (d->tgt == TBE_LVL_RUN) {
		struct tbe_share_ent *s = share_ent(r->e, i);

		if (s)
			s->el2_on = 1;
	}
	d->t_write = r->hw->now(r->hw->ctx);
	d->own = 1;
	d->writes++;
	d->settled = TBE_UNSETTLED;
	r->e->writes++;
	r->wrote = 1;
}

static int past_ceiling(struct run *r, const struct tbe_dev *d)
{
	return r->hw->now(r->hw->ctx) - d->t_write > (uint64_t)r->e->ceiling_us * r->hw->tpu;
}

/* Advance device i as far as this call allows. An untrusted word, or (OFF request) a word EL2 never wrote that is not at 0x00, marks
 * the device bad: no write, the pass goes on. */
static int step_dev(struct run *r, unsigned i)
{
	struct tbe *e = r->e;
	struct tbe_dev *d = &e->d[i];
	uint64_t pa = e->t->dev[i].ps;
	uint32_t v = 0, w;
	int have = 0, a;

	if (d->tgt != d->req) { /* a reversal: drive towards the latest request */
		d->tgt = d->req;
		d->sub = TBE_S_IDLE;
		d->late = 0;
		d->rel = 0;
	}
	for (;;) {
		switch (d->sub) {
		case TBE_S_DONE:
			d->settled = d->rel ? TBE_UNSETTLED : d->tgt;
			return 0;
		case TBE_S_IDLE:
			if (d->tgt == TBE_LVL_RUN ? !parents_up(e, i) : !children_down(e, i))
				return 0;
			if (let_go(e, i))
				return 0;
			if (!may(r, pa))
				return 0;
			v = r->hw->rd(r->hw->ctx, pa);
			d->last = v;
			if (d->tgt == TBE_LVL_OFF && !el2_raised(e, i)) { /* never raised by EL2: nothing of ours to lower */
				if ((v & 0xffu) == 0) {
					d->sub = TBE_S_DONE;
					continue;
				}
				d->settled = lvl_of(v);
				d->bad = 2;
				if (!r->hw_bad)
					r->hw_bad = (int)i + 1;
				return 0;
			}
			a = pmgr_ps_step(v, d->tgt, PMGR_PS_PH_FRESH, &w);
			if (a == PMGR_PS_UNTRUSTED) {
				d->settled = lvl_of(v);
				d->bad = 1;
				if (!r->hw_bad)
					r->hw_bad = (int)i + 1;
				return 0;
			}
			if (a == PMGR_PS_NONE) { /* TARGET already as wanted: wait for ACTUAL, or go on */
				if (ACT(v) == d->tgt) {
					have = 1;
					if (d->tgt == TBE_LVL_OFF)
						settled_off(e, i);
					d->sub = d->tgt == TBE_LVL_RUN ? TBE_S_CLR30 : TBE_S_DONE;
					continue;
				}
				d->t_write = r->hw->now(r->hw->ctx);
				d->sub = TBE_S_LEVEL;
				return 0;
			}
			if (!may(r, pa))
				return 0;
			d->sub = pmgr_ps_is_b28(v) ? TBE_S_B28 : TBE_S_LEVEL;
			d->late = 0;
			wr(r, i, w);
			return 0;
		case TBE_S_B28:
			if (let_go(e, i))
				return 0;
			if (!may(r, pa))
				return 0;
			v = r->hw->rd(r->hw->ctx, pa);
			d->last = v;
			if (ACT(v) != 0xfu) {
				if (past_ceiling(r, d))
					d->late = 1, r->late = 1;
				return 0;
			}
			(void)pmgr_ps_step(v, d->tgt, PMGR_PS_PH_LEVEL, &w);
			if (!may(r, pa))
				return 0;
			d->sub = TBE_S_LEVEL;
			d->late = 0;
			wr(r, i, w);
			return 0;
		case TBE_S_LEVEL:
			if (let_go(e, i))
				return 0;
			if (!may(r, pa))
				return 0;
			v = r->hw->rd(r->hw->ctx, pa);
			d->last = v;
			if (ACT(v) != d->tgt) {
				if (past_ceiling(r, d))
					d->late = 1, r->late = 1;
				return 0;
			}
			d->settle_ticks = (uint32_t)(r->hw->now(r->hw->ctx) - d->t_write);
			if (d->settle_ticks > d->max_settle)
				d->max_settle = d->settle_ticks;
			d->late = 0;
			have = 1;
			if (d->tgt == TBE_LVL_OFF)
				settled_off(e, i);
			d->sub = d->tgt == TBE_LVL_RUN ? TBE_S_CLR30 : TBE_S_DONE;
			continue;
		case TBE_S_CLR30:
		case TBE_S_CLR10:
			if (!have) {
				if (!may(r, pa))
					return 0;
				v = r->hw->rd(r->hw->ctx, pa);
				d->last = v;
				have = 1;
			}
			a = pmgr_ps_step(v, d->tgt, d->sub == TBE_S_CLR30 ? PMGR_PS_PH_CLR30 : PMGR_PS_PH_CLR10, &w);
			if (a == PMGR_PS_WRITE) {
				if (!may(r, pa))
					return 0;
				wr(r, i, w);
				have = 0; /* re-read before the next clear */
			}
			d->sub = d->sub == TBE_S_CLR30 ? TBE_S_CLR10 : TBE_S_DONE;
			continue;
		default:
			d->sub = TBE_S_IDLE;
			return 0;
		}
	}
}

static int busy(const struct tbe *e, unsigned i)
{
	return tbe_writable(e, i) && !((e->stuck >> i) & 1u) && (e->d[i].sub != TBE_S_DONE || e->d[i].tgt != e->d[i].req);
}

/* not started on its request yet: its next step is the order check */
static int waiting(const struct tbe_dev *d)
{
	return d->tgt != d->req || d->sub == TBE_S_IDLE;
}

/* e->stuck from the bad marks: up, a device whose parent is stuck below RUN; down, a device whose child is stuck above OFF */
static void stuck_update(struct tbe *e)
{
	const struct tbp_port *t = e->t;
	unsigned n = t->ndev, i, j, k;
	uint32_t m = 0;

	for (i = 0; i < n; i++)
		if (e->d[i].bad)
			m |= 1u << i;
	if (m) {
		for (i = 0; i < n; i++) { /* parents first */
			if (((m >> i) & 1u) || !tbe_writable(e, i) || e->d[i].req != TBE_LVL_RUN || !waiting(&e->d[i]))
				continue;
			for (k = 0; k < t->dev[i].np; k++)
				if (((m >> t->dev[i].par[k]) & 1u) && eff(e, t->dev[i].par[k]) != TBE_LVL_RUN)
					m |= 1u << i;
		}
		for (i = n; i-- > 0;) { /* children first */
			if (((m >> i) & 1u) || !tbe_writable(e, i) || e->d[i].req != TBE_LVL_OFF || !waiting(&e->d[i]))
				continue;
			for (j = i + 1; j < n; j++)
				for (k = 0; k < t->dev[j].np; k++)
					if (t->dev[j].par[k] == i && ((m >> j) & 1u) && eff(e, j) != TBE_LVL_OFF)
						m |= 1u << i;
		}
	}
	e->stuck = m;
}

static void pass(struct run *r)
{
	struct tbe *e = r->e;
	unsigned i, n = e->t->ndev;

	for (i = 0; i < n; i++) /* power-up, parents first */
		if (busy(e, i) && e->d[i].req == TBE_LVL_RUN)
			(void)step_dev(r, i);
	for (i = n; i-- > 0;) /* power-down, children first */
		if (busy(e, i) && e->d[i].req == TBE_LVL_OFF)
			(void)step_dev(r, i);
	if (r->hw_bad || e->stuck)
		stuck_update(e);
}

int tbe_pending(const struct tbe *e)
{
	unsigned i;

	for (i = 0; i < e->t->ndev; i++)
		if (busy(e, i))
			return 1;
	return 0;
}

int tbe_run(struct tbe *e, const struct tbe_hw *hw, uint64_t deadline, uint32_t spin_us, int *bad)
{
	struct run r = {e, hw, deadline, 0, 0, 0, 0};
	unsigned i;
	int any_bad, ix;

	for (i = 0; i < TBP_MAXDEV; i++)
		e->d[i].own = 0;
	pass(&r);
	if (spin_us && r.wrote && tbe_pending(e)) { /* spin only after this call's own write, at most spin_us */
		uint64_t end = hw->now(hw->ctx) + (uint64_t)spin_us * hw->tpu;

		if (end > deadline)
			end = deadline;
		r.deadline = end;
		while (tbe_pending(e) && hw->now(hw->ctx) < end)
			pass(&r);
		r.deadline = deadline;
	}
	any_bad = tbe_bad(e, &ix);
	if (bad)
		*bad = ix;
	for (i = 0; i < e->t->ndev; i++)
		if (busy(e, i) && e->d[i].late)
			return TBE_E_TIMEOUT;
	if (any_bad && e->acio_on)
		return TBE_E_HW; /* ON: the closure cannot come up past an untrusted word */
	if (tbe_pending(e))
		return TBE_PENDING;
	return any_bad ? TBE_E_HW : TBE_OK;
}

int tbe_all_acio_off(const struct tbe *e)
{
	unsigned k;

	for (k = 0; k < 4; k++)
		if (e->t->acio[k] < 0 || eff(e, (unsigned)e->t->acio[k]) != TBE_LVL_OFF)
			return 0;
	return 1;
}

int tbe_acio_state(const struct tbe *e)
{
	unsigned k, on = 0;

	if (tbe_all_acio_off(e))
		return e->acio_on ? 1 : 0;
	for (k = 0; k < 4; k++)
		if (e->t->acio[k] >= 0 && eff(e, (unsigned)e->t->acio[k]) == TBE_LVL_RUN && !busy(e, (unsigned)e->t->acio[k]))
			on++;
	if (on == 4)
		return 2;
	return e->acio_on ? 1 : 3;
}
