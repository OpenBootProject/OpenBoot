/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* acio_state.c: see acio_state.h for sources and the performance contract. */
#include <string.h>
#include "acio_state.h"

#define LOG(a, ...) do { if ((a)->cfg.ops->log) (a)->cfg.ops->log((a)->cfg.ops->ctx, 1, __VA_ARGS__); } while (0)

/* rc-window access guard spirit INFERRED window gating): only while a gate is held
 * and the M3 power-on ran. Returns TB_ERR_INVAL without touching the bus otherwise. */
static int rc_ok(const struct acio *a) { return a->held_mask != 0 && a->cpu_started; }

static int rc_read(struct acio *a, uint32_t off, uint32_t *v)
{
	if (!rc_ok(a)) return TB_ERR_INVAL;
	*v = a->cfg.ops->read32(a->cfg.ops->ctx, a->cfg.rc_base + off);
	return TB_OK;
}
static int rc_write(struct acio *a, uint32_t off, uint32_t v)
{
	if (!rc_ok(a)) return TB_ERR_INVAL;
	a->cfg.ops->write32(a->cfg.ops->ctx, a->cfg.rc_base + off, v);
	return TB_OK;
}

int acio_init(struct acio *a, const struct acio_cfg *cfg)
{
	unsigned i;
	if (!a || !cfg || !cfg->ops || !cfg->ops->read32 || !cfg->ops->write32 || !cfg->ops->poll32 ||
	    !cfg->ops->delay_us || !cfg->pmgr)
		return TB_ERR_INVAL;
	if (cfg->index != 1 && cfg->index != 2) return TB_ERR_INVAL; /* acio0 = debug link */
	if (cfg->ngates == 0 || cfg->ngates > ACIO_MAX_GATES) return TB_ERR_INVAL;
	if (cfg->release_after_up_mask >> cfg->ngates) return TB_ERR_INVAL;
	if (cfg->conn_type != 0 && cfg->conn_type != 2 && cfg->conn_type != 3 && cfg->conn_type != 4) return TB_ERR_INVAL;
	if (!cfg->hooks.phy_open || !cfg->hooks.phy_close || !cfg->hooks.cpu_start || !cfg->hooks.cpu_stop) return TB_ERR_INVAL;
	if (cfg->has_lstx && !cfg->hooks.lstx_set) return TB_ERR_INVAL;
	if (cfg->ntop_tunables && !cfg->top_tunables) return TB_ERR_INVAL;
	for (i = 0; i < cfg->ntop_tunables; i++) { /* validated up front so a bad record never aborts mid-write */
		const struct acio_tunable *t = &cfg->top_tunables[i];
		if (t->size != 4 || (t->off & 3u) || t->off >= ACIO_RC_SIZE || (t->mask >> 32) || (t->val >> 32))
			return TB_ERR_INVAL;
	}
	memset(a, 0, sizeof(*a));
	a->cfg = *cfg;
	if (a->cfg.conn_type == 0) a->cfg.conn_type = ACIO_CONN_TYPE_DEFAULT;
	if (a->cfg.fw_ready_timeout_us == 0) a->cfg.fw_ready_timeout_us = ACIO_FW_READY_TIMEOUT_US;
	a->hw = ACIO_HW_OFF;
	return TB_OK;
}

/* Teardown of whatever is held. Every step runs even after an error (resources must come back);
 * the first error is returned. Order "Off": enableDART(0) -> enableEmbeddedCPU(false)
 * [LSTX, CPU off, gates] -> setPhyState(0) -> settle. */
static int teardown(struct acio *a)
{
	const struct acio_cfg *c = &a->cfg;
	int first = TB_OK, r, i;
	int was_on = a->phy_open || a->cpu_started || a->held_mask || a->dart_on;

	if (a->dart_on) {
		if (c->hooks.dart_install) {
			r = c->hooks.dart_install(c->hooks.ctx, 0);
			if (r && !first) first = r;
		}
		a->dart_on = 0;
	}
	if (a->cpu_started) {
		if (c->has_lstx) { /* restore LSTX from the control word: low if no cable or the word is 2, else high (1b Teardown) */
			uint32_t v = 0;
			if (rc_read(a, ACIO_RC_M3_CTRL, &v) == TB_OK)
				c->hooks.lstx_set(c->hooks.ctx, (!a->cur.connected || v == ACIO_CTRL_START) ? ACIO_LSTX_LOW : ACIO_LSTX_HIGH);
		}
		c->hooks.cpu_stop(c->hooks.ctx); /* a CPU-control write is NOT part of it (_runCPU(false) is empty) */
		a->cpu_started = 0;
	}
	for (i = (int)c->ngates - 1; i >= 0; i--) {
		if (!(a->held_mask & (1u << i))) continue;
		r = pmgr_release(c->pmgr, c->gate_ids[i], PMGR_RUN);
		if (r && !first) first = r;
		a->held_mask &= ~(1u << i);
	}
	if (a->phy_open) {
		c->hooks.phy_close(c->hooks.ctx);
		a->phy_open = 0;
	}
	if (was_on) c->ops->delay_us(c->ops->ctx, ACIO_OFF_SETTLE_US);
	a->hw = ACIO_HW_OFF;
	return first;
}

static int fail(struct acio *a, const char *step, int r)
{
	a->fail_step = step;
	a->nfails++;
	LOG(a, "acio%u: bring-up failed at %s (%d)", a->cfg.index, step, r);
	(void)teardown(a);
	return r;
}

int acio_hw_on(struct acio *a)
{
	const struct acio_cfg *c = &a->cfg;
	unsigned i;
	int r;
	uint32_t ctrl;

	if (a->hw == ACIO_HW_ON) return TB_OK;
	a->fail_step = NULL;

	r = c->hooks.phy_open(c->hooks.ctx); /* 1. PHY first */
	if (r) return fail(a, "phy_open", r);
	a->phy_open = 1;

	for (i = 0; i < c->ngates; i++) { /* 2.1 gates */
		r = pmgr_acquire(c->pmgr, c->gate_ids[i], PMGR_RUN);
		if (r) return fail(a, "gate", r);
		a->held_mask |= 1u << i;
	}

	r = c->hooks.cpu_start(c->hooks.ctx); /* 2.2 */
	if (r) return fail(a, "cpu_start", r);
	a->cpu_started = 1;

	if (c->conn_type < 3) c->ops->delay_us(c->ops->ctx, ACIO_CONN_DELAY_US); /* 2.3 debug path only */

	if (c->has_lstx) { /* 2.4: control word, then the GPIO (order; interleave with "default" UNKNOWN) */
		ctrl = ACIO_CTRL_START | (a->cur.connected ? ACIO_CTRL_LSTX : 0);
		r = rc_write(a, ACIO_RC_M3_CTRL, ctrl);
		if (r) return fail(a, "ctrl", r);
		c->hooks.lstx_set(c->hooks.ctx, a->cur.connected ? ACIO_LSTX_HIGH : ACIO_LSTX_LOW);
	}

	if (!rc_ok(a)) return fail(a, "fw_ready", TB_ERR_INVAL);
	r = c->ops->poll32(c->ops->ctx, c->rc_base + ACIO_RC_FW_STATE, ACIO_FW_STATE_MASK, ACIO_FW_STATE_READY,
			   c->fw_ready_timeout_us); /* 2.5 bounded bring-up wait */
	if (r) return fail(a, "fw_ready", r);

	for (i = 0; i < c->ntop_tunables; i++) { /* 2.6 top_tunables only */
		const struct acio_tunable *t = &c->top_tunables[i];
		uint32_t v;
		r = rc_read(a, t->off, &v);
		if (!r) r = rc_write(a, t->off, (v & ~(uint32_t)t->mask) | ((uint32_t)t->val & (uint32_t)t->mask));
		if (r) return fail(a, "tunables", r);
	}

	for (i = 0; i < c->ngates; i++) { /* 3. per-tunnel domains off until a client asks */
		if (!(c->release_after_up_mask & (1u << i))) continue;
		r = pmgr_release(c->pmgr, c->gate_ids[i], PMGR_RUN);
		a->held_mask &= ~(1u << i);
		if (r) return fail(a, "gate_release", r);
	}

	if (c->hooks.dart_install) { /* 4. DART after M3 up */
		r = c->hooks.dart_install(c->hooks.ctx, 1);
		if (r) return fail(a, "dart", r);
		a->dart_on = 1;
	}
	a->hw = ACIO_HW_ON;
	a->nstarts++;
	return TB_OK;
}

int acio_hw_off(struct acio *a)
{
	int r = teardown(a);
	a->nstops++;
	return r;
}

static int same_fail(const struct acio *a)
{
	return a->fail_latched && a->des.connected && a->des.plug_count == a->fail_for.plug_count &&
	       a->des.force_teardown == a->fail_for.force_teardown;
}

/* One pass of checkForCableStateChange. Sets a->reeval after an off that
 * must be followed by a re-evaluation. Returns the error of a power transition or TB_OK. */
static int step(struct acio *a)
{
	int r;
	if (a->asleep) { /* deferred while asleep */
		a->asleep_deferred = 1;
		return TB_OK;
	}
	if (!a->des.connected) a->fail_latched = 0; /* an unplug re-arms a failed port */

	if (a->hw == ACIO_HW_OFF) {
		a->powerdown_req = 0;
		if (!a->des.connected) { a->cur = a->des; return TB_OK; }
		if (same_fail(a)) return TB_OK; /* failed for this very cable state: wait for a different event */
		if (a->enum_busy) { a->busy_deferred = 1; return TB_OK; } /* wait for the enumerator */
		a->busy_deferred = 0;
		a->cur = a->des; /* off + connected -> power on */
		r = acio_hw_on(a);
		if (r) { a->fail_latched = 1; a->fail_for = a->des; }
		else if (a->waking) a->cfg.ops->delay_us(a->cfg.ops->ctx, ACIO_WAKE_SETTLE_US);
		return r;
	}
	/* hw ON */
	if (!a->des.connected) { /* on + unplug -> off */
		a->cur = a->des; /* setIsConnected(false) first: LSTX restore sees "no cable" */
		return acio_hw_off(a);
	}
	if (a->powerdown_req || a->des.force_teardown != a->cur.force_teardown ||
	    a->des.plug_count != a->cur.plug_count) { /* full off, then re-evaluate (= on again); not deferred by busy */
		a->powerdown_req = 0;
		a->cur.connected = 0; /* marked unplugged before the off, as macOS does */
		a->reeval = 1;
		return acio_hw_off(a);
	}
	return TB_OK; /* same count, nothing to do (busy or not) */
}

static int evaluate(struct acio *a)
{
	int rc = TB_OK, r;
	if (a->in_change) { a->reeval = 1; return TB_OK; } /* change in progress: the running loop picks it up */
	a->in_change = 1;
	do {
		a->reeval = 0;
		r = step(a);
		if (r && rc == TB_OK) rc = r;
	} while (a->reeval);
	a->in_change = 0;
	return rc;
}

int acio_cable_event(struct acio *a, const struct acio_cable *desired)
{
	if (!a || !desired) return TB_ERR_INVAL;
	a->des = *desired;
	if (a->des.connected != 0) a->des.connected = 1;
	if (a->asleep) { a->asleep_deferred = 1; return TB_OK; }
	return evaluate(a);
}

int acio_set_enum_busy(struct acio *a, int busy)
{
	if (!a) return TB_ERR_INVAL;
	a->enum_busy = busy != 0;
	if (a->enum_busy) return TB_OK;
	return a->busy_deferred ? evaluate(a) : TB_OK;
}

int acio_request_powerdown(struct acio *a)
{
	if (!a) return TB_ERR_INVAL;
	a->powerdown_req = 1;
	return evaluate(a);
}

int acio_sleep(struct acio *a)
{
	if (!a) return TB_ERR_INVAL;
	a->asleep = 1; /* a connected ACIO keeps its state across sleep (lateSleep, LSTX held) */
	return TB_OK;
}

int acio_wake(struct acio *a, int from_hibernate)
{
	int rc = TB_OK, r;
	if (!a) return TB_ERR_INVAL;
	a->asleep = 0;
	a->asleep_deferred = 0;
	a->waking = 1;
	if (from_hibernate && a->hw == ACIO_HW_ON) { /* PHY off, then re-evaluate ("wake") */
		rc = acio_hw_off(a);
		a->cur.connected = 0;
	}
	r = evaluate(a);
	a->waking = 0;
	return rc ? rc : r;
}
