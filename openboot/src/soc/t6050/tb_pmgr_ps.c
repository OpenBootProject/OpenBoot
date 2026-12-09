/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tb_pmgr_ps.c: see tb_pmgr_ps.h for sources and the performance rules. Portable C99, no globals. */
#include <string.h>
#include "tb_pmgr_ps.h"
#include "tb_ps_word.h"

#define PMGR_MAX_DEPTH 8 /* closure recursion bound (our own guard against a cyclic table) */
#define PMGR_REFMAX 0xffu /* the reference system panics at 0xff refs; we refuse */

struct pmgr {
	const struct tb_ops *ops;
	struct pmgr_cfg cfg;
	uint8_t *run; /* run refcount per device */
	uint8_t *clk; /* clock-only refcount per device */
	uint8_t *lvl; /* level last requested */
	unsigned vdd_users; /* USB_AON domains currently above level 0 */
	unsigned nonfatal;
};

#define LOG(p, lvl_, ...) do { if ((p)->ops->log) (p)->ops->log((p)->ops->ctx, (lvl_), __VA_ARGS__); } while (0)

uint32_t pmgr_ps_next_word(uint32_t old, uint32_t want)
{
	return pmgr_ps_word_next(old, want); /* tb_ps_word.h: the busy-bit pattern is OR-ed in for want < 0xf */
}

static int find(const struct pmgr *p, uint16_t id)
{
	unsigned i;

	for (i = 0; i < p->cfg.ndevs; i++)
		if (p->cfg.devs[i].id == id)
			return (int)i;
	return -1;
}

int pmgr_create(const struct tb_ops *ops, const struct pmgr_cfg *cfg, struct pmgr **out)
{
	struct pmgr *p;
	unsigned i, j, k;
	size_t n;

	if (!ops || !cfg || !out || !cfg->devs || cfg->ndevs == 0 || !ops->alloc || !ops->read32 ||
	    !ops->write32 || !ops->poll32)
		return TB_ERR_INVAL;
	if (cfg->dynamic_vdd_cio && !ops->smc_write32)
		return TB_ERR_INVAL;
	for (i = 0; i < cfg->ndevs; i++) {
		const struct pmgr_dev *d = &cfg->devs[i];

		if (d->nparents > PMGR_MAX_PARENTS)
			return TB_ERR_INVAL;
		for (j = 0; j < i; j++)
			if (cfg->devs[j].id == d->id)
				return TB_ERR_INVAL;
		for (k = 0; k < d->nparents; k++) {
			int found = 0;

			for (j = 0; j < cfg->ndevs; j++)
				if (cfg->devs[j].id == d->parents[k])
					found = 1;
			if (!found || d->parents[k] == d->id)
				return TB_ERR_INVAL;
		}
	}
	p = ops->alloc(ops->ctx, sizeof(*p));
	if (!p)
		return TB_ERR_NOMEM;
	memset(p, 0, sizeof(*p));
	p->ops = ops;
	p->cfg = *cfg;
	n = cfg->ndevs;
	p->run = ops->alloc(ops->ctx, 3 * n);
	if (!p->run) {
		ops->free(ops->ctx, p);
		return TB_ERR_NOMEM;
	}
	memset(p->run, 0, 3 * n);
	p->clk = p->run + n;
	p->lvl = p->run + 2 * n;
	*out = p;
	return TB_OK;
}

void pmgr_destroy(struct pmgr *p)
{
	const struct tb_ops *ops;

	if (!p)
		return;
	ops = p->ops;
	ops->free(ops->ctx, p->run);
	ops->free(ops->ctx, p);
}

int pmgr_level(const struct pmgr *p, uint16_t id)
{
	int i = find(p, id);

	return i < 0 ? -1 : (int)p->lvl[i];
}

unsigned pmgr_nonfatal_timeouts(const struct pmgr *p) { return p->nonfatal; }

/* Non-fatal bounded wait: log and continue on a miss. */
static void wait_nonfatal(struct pmgr *p, uint64_t addr, uint32_t mask, uint32_t want)
{
	if (p->ops->poll32(p->ops->ctx, addr, mask, want, PMGR_PS_WAIT_US) != TB_OK) {
		p->nonfatal++;
		LOG(p, 1, "pmgr: PS %#llx did not reach %#x within %u us, continuing",
		    (unsigned long long)addr, (unsigned)want, (unsigned)PMGR_PS_WAIT_US);
	}
}

static int set_ps_word(struct pmgr *p, const struct pmgr_dev *d, uint32_t want)
{
	const struct tb_ops *o = p->ops;
	uint32_t v = o->read32(o->ctx, d->ps_addr), w;
	int a;

	/* the PS word rule is pmgr_ps_step (tb_ps_word.h), phase by phase; this function adds the bounded waits between them.
	 * phase 0: nothing to write when TARGET == want, busy mask clear, auto flag clear (we never ask for auto). */
	a = pmgr_ps_step(v, want, PMGR_PS_PH_FRESH, &w);
	if (a == PMGR_PS_NONE)
		return TB_OK;
	if (a == PMGR_PS_UNTRUSTED) {
		/* bit 28 is legal only with TARGET == 0xf. macOS panics for TARGET != 0xf; EL2 / drivers must not do it (EL2 rule):
		 * refuse, word untrusted. */
		LOG(p, 0, "pmgr: PS %#llx = %#x: bit 28 with TARGET != f, word untrusted",
		    (unsigned long long)d->ps_addr, (unsigned)v);
		return TB_ERR_INVAL;
	}
	if (pmgr_ps_is_b28(v)) {
		o->write32(o->ctx, d->ps_addr, w);
		wait_nonfatal(p, d->ps_addr, PMGR_PS_ACTUAL_MASK, PMGR_PS_ACTUAL_MASK);
		/* re-read before the normal write: INFERRED says "continues the normal write") */
		v = o->read32(o->ctx, d->ps_addr);
		(void)pmgr_ps_step(v, want, PMGR_PS_PH_LEVEL, &w);
	}

	/* step 3 / 4. The power-gate retention handling for want < 0xf (_setPwrGateRetention*, 1a
	 * 2.3) is not modelled: UNKNOWN what it writes; not needed for the CIO domains. */
	o->write32(o->ctx, d->ps_addr, w);
	wait_nonfatal(p, d->ps_addr, PMGR_PS_ACTUAL_MASK, want << 4);

	if (want == PMGR_LEVEL_RUN) {
		/* step 5: bit 30 and bit 10 cleared with separate writes when set. */
		v = o->read32(o->ctx, d->ps_addr);
		if (pmgr_ps_step(v, want, PMGR_PS_PH_CLR30, &w) == PMGR_PS_WRITE) {
			o->write32(o->ctx, d->ps_addr, w);
			v = o->read32(o->ctx, d->ps_addr);
		}
		if (pmgr_ps_step(v, want, PMGR_PS_PH_CLR10, &w) == PMGR_PS_WRITE)
			o->write32(o->ctx, d->ps_addr, w);
	}
	return TB_OK;
}

int pmgr_set_ps_level(struct pmgr *p, uint16_t id, uint32_t want)
{
	int i = find(p, id);

	if (i < 0 || (want != PMGR_LEVEL_OFF && want != PMGR_LEVEL_CLOCK && want != PMGR_LEVEL_RUN))
		return TB_ERR_INVAL;
	if (p->cfg.devs[i].flags & PMGR_DEVF_NO_PS)
		return TB_ERR_INVAL;
	return set_ps_word(p, &p->cfg.devs[i], want);
}

static int vdd_cio(struct pmgr *p, int on)
{
	if (!p->cfg.dynamic_vdd_cio)
		return TB_OK;
	return p->ops->smc_write32(p->ops->ctx, PMGR_SMC_KEY_PMVC,
				   on ? PMGR_VDD_CIO_ON : PMGR_VDD_CIO_OFF);
}

/* Recompute and apply the level of device i (device-status recompute followed by the PS-level write). */
static int apply(struct pmgr *p, unsigned i)
{
	const struct pmgr_dev *d = &p->cfg.devs[i];
	uint32_t want;
	int r;

	if (d->flags & PMGR_DEVF_CRITICAL)
		want = PMGR_LEVEL_RUN; /* critical forces 0xf */
	else if (p->run[i])
		want = PMGR_LEVEL_RUN;
	else if (p->clk[i])
		want = PMGR_LEVEL_CLOCK;
	else
		want = PMGR_LEVEL_OFF;
	if (want == p->lvl[i])
		return TB_OK;

	/* VDD_CIO on BEFORE a USB_AON leaves off (ordering rule; macOS has no pre-on hook,
	 * we add it [REV]). */
	if (d->kind == PMGR_KIND_USB_AON && p->lvl[i] == PMGR_LEVEL_OFF) {
		if (p->vdd_users == 0) {
			r = vdd_cio(p, 1);
			if (r != TB_OK)
				return r;
		}
		p->vdd_users++;
	}
	if (!(d->flags & PMGR_DEVF_NO_PS)) {
		r = set_ps_word(p, d, want);
		if (r != TB_OK) {
			if (d->kind == PMGR_KIND_USB_AON && p->lvl[i] == PMGR_LEVEL_OFF) {
				p->vdd_users--;
				if (p->vdd_users == 0)
					(void)vdd_cio(p, 0);
			}
			return r;
		}
	}
	/* ... and off only AFTER the last USB_AON's PS write. */
	if (d->kind == PMGR_KIND_USB_AON && want == PMGR_LEVEL_OFF) {
		p->vdd_users--;
		if (p->vdd_users == 0)
			(void)vdd_cio(p, 0); /* a failed off only costs idle power; not fatal */
	}
	p->lvl[i] = (uint8_t)want;
	return TB_OK;
}

/* CIO reconfig for cluster n: wait busy bit 2n+1 == 0 (8 ms, non-fatal), plain write
 * of 1<<2n, wait busy bit back to 0 (10 s, fatal). Die 0 only (single die). */
static int cio_reconfig(struct pmgr *p, unsigned n)
{
	const struct tb_ops *o = p->ops;
	uint32_t s = 2u * n;

	wait_nonfatal(p, p->cfg.reconfig_reg, 2u << s, 0);
	o->write32(o->ctx, p->cfg.reconfig_reg, 1u << s);
	if (o->poll32(o->ctx, p->cfg.reconfig_reg, 2u << s, 0, PMGR_CIO_WAIT_US) != TB_OK) {
		LOG(p, 0, "pmgr: CIO cluster %u failed to come online", n);
		return TB_ERR_TIMEOUT;
	}
	return TB_OK;
}

static int dev_put(struct pmgr *p, uint16_t id, int mode, int depth);

static int dev_get(struct pmgr *p, uint16_t id, int mode, int depth)
{
	int ii = find(p, id);
	unsigned i, k, done = 0;
	uint8_t *cnt;
	int was_active, r = TB_OK;

	if (ii < 0 || depth > PMGR_MAX_DEPTH || (mode != PMGR_RUN && mode != PMGR_CLOCK))
		return TB_ERR_INVAL;
	i = (unsigned)ii;
	cnt = mode == PMGR_RUN ? &p->run[i] : &p->clk[i];
	if (*cnt == PMGR_REFMAX)
		return TB_ERR_INVAL;
	was_active = p->run[i] || p->clk[i];
	if (!was_active) {
		/* A device with any reference holds one RUN reference on each parent; parents come up
		 * first ("recurses into parents before it sets the device bit"). That a
		 * clock-only child needs its parents at RUN is INFERRED (conservative). */
		for (k = 0; k < p->cfg.devs[i].nparents; k++) {
			r = dev_get(p, p->cfg.devs[i].parents[k], PMGR_RUN, depth + 1);
			if (r != TB_OK)
				goto undo_parents;
			done++;
		}
	}
	(*cnt)++;
	r = apply(p, i);
	if (r == TB_OK && !was_active && (p->cfg.devs[i].flags & PMGR_DEVF_NO_PS) &&
	    p->cfg.reconfig_count && id >= p->cfg.reconfig_id_base &&
	    id < p->cfg.reconfig_id_base + p->cfg.reconfig_count)
		/* rising edge of CIOn_RECONFIG_V only (falling edges do nothing) */
		r = cio_reconfig(p, (unsigned)(id - p->cfg.reconfig_id_base));
	if (r != TB_OK) {
		(*cnt)--;
		(void)apply(p, i);
		goto undo_parents;
	}
	return TB_OK;
undo_parents:
	if (!was_active)
		while (done--)
			(void)dev_put(p, p->cfg.devs[i].parents[done], PMGR_RUN, depth + 1);
	return r;
}

static int dev_put(struct pmgr *p, uint16_t id, int mode, int depth)
{
	int ii = find(p, id);
	unsigned i, k;
	uint8_t *cnt;
	int r, r2 = TB_OK;

	if (ii < 0 || depth > PMGR_MAX_DEPTH || (mode != PMGR_RUN && mode != PMGR_CLOCK))
		return TB_ERR_INVAL;
	i = (unsigned)ii;
	cnt = mode == PMGR_RUN ? &p->run[i] : &p->clk[i];
	if (*cnt == 0)
		return TB_ERR_INVAL; /* underflow: macOS has no such path; refuse */
	(*cnt)--;
	r = apply(p, i); /* child first ... */
	if (!p->run[i] && !p->clk[i])
		for (k = p->cfg.devs[i].nparents; k-- > 0;) { /* ... then parents, reverse order */
			r2 = dev_put(p, p->cfg.devs[i].parents[k], PMGR_RUN, depth + 1);
			if (r == TB_OK)
				r = r2;
		}
	return r;
}

int pmgr_acquire(struct pmgr *p, uint16_t id, int mode)
{
	return p ? dev_get(p, id, mode, 0) : TB_ERR_INVAL;
}

int pmgr_release(struct pmgr *p, uint16_t id, int mode)
{
	return p ? dev_put(p, id, mode, 0) : TB_ERR_INVAL;
}
