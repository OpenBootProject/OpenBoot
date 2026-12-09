/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_dart.c: TB_DART handler for the DART of a TB root (dart-apciec1 = port 2, dart-apciec2 = port 3; see tbsvc_dart.h). Pure: register access only through the ops table, one bounded
 * step list per call, no wait. */
#include "tbsvc_dart.h"

/* the state word is a plain field: no link to tbsvc.o, so the monitor image (no TB_SVC) can use this file */
static void pre_set(struct tbsvc *s, const struct tbsvc_dart *d, uint16_t set, uint16_t clear)
{
	s->state[d->cfg.port] = (uint16_t)((s->state[d->cfg.port] & ~clear) | set);
}

struct budget {
	struct tbsvc_dart *d;
	unsigned left;
};

static uint32_t b_rd(struct budget *b, uint32_t off)
{
	b->left--;
	b->d->accesses++;
	return b->d->ops.rd(b->d->ops.ctx, off);
}

static void b_wr(struct budget *b, uint32_t off, uint32_t v)
{
	b->left--;
	b->d->accesses++;
	b->d->ops.wr(b->d->ops.ctx, off, v);
}

int tbdart_sid_bound(const struct tbdart_cfg *c, unsigned sid)
{
	if (sid >= TBDART_NSID)
		return 0;
	if (sid == c->s_i2a)
		return 1;
	return (c->owned[sid / 32] >> (sid % 32)) & 1u;
}

void tbdart_bindable(const struct tbdart_cfg *c, uint32_t out[8])
{
	unsigned i;

	for (i = 0; i < 8; i++)
		out[i] = c->owned[i];
	out[0] &= ~1u;
	if (c->s_i2a < TBDART_NSID)
		out[c->s_i2a / 32] &= ~(1u << (c->s_i2a % 32));
}

int tbdart_init(struct tbsvc_dart *d, const struct tbdart_ops *ops, const struct tbdart_cfg *cfg)
{
	unsigned i, n = 0;

	d->ready = 0;
	if (!ops || !ops->rd || !ops->wr || !cfg)
		return TBSVC_E_INVAL;
	if (cfg->port < 2 || cfg->port > TBSVC_NPORTS)
		return TBSVC_E_INVAL; /* port 1 (dart-apciec0, the debug link) is never driven */
	if (!(cfg->ttbr_guest & 1u) || !(cfg->ttbr_door & 1u) || cfg->ttbr_guest == cfg->ttbr_door)
		return TBSVC_E_INVAL;
	if (cfg->s_i2a >= TBDART_NSID)
		return TBSVC_E_INVAL;
	if ((cfg->owned[cfg->s_i2a / 32] >> (cfg->s_i2a % 32)) & 1u) /* the doorbell stream never carries the guest table */
		return TBSVC_E_INVAL;
	for (i = 0; i < 8; i++)
		n += (unsigned)__builtin_popcount(cfg->owned[i]);
	if (!n)
		return TBSVC_E_INVAL;
	d->ops = *ops;
	d->cfg = *cfg;
	d->phase = TBDART_IDLE;
	d->sub = 0;
	d->cursor = 0;
	d->accesses = 0;
	d->call_max = 0;
	d->ready = 1;
	return TBSVC_OK;
}

static uint32_t want_ttbr(const struct tbdart_cfg *c, unsigned sid)
{
	return sid == c->s_i2a ? c->ttbr_door : c->ttbr_guest;
}

static void result(struct tbsvc_dart *d, struct tbsvc_res *res, uint32_t flags)
{
	res->r[0] = flags;
	res->r[1] = d->phase;
	res->r[2] = d->accesses;
}

/* one bound SID, step by step: 4 writes. Returns 0 when it ran out of budget in the middle (d->sub says where). */
static int bind_sid(struct budget *b, unsigned sid)
{
	struct tbsvc_dart *d = b->d;

	while (d->sub < 4) {
		if (!b->left)
			return 0;
		switch (d->sub) {
		case 0:
			b_wr(b, TBDART_OFF_TTBR + 4 * sid, want_ttbr(&d->cfg, sid));
			break;
		case 1:
			b_wr(b, TBDART_OFF_TCR + 4 * sid, TBDART_TCR_TABLE);
			break;
		case 2:
			b_wr(b, TBDART_OFF_ENSTREAM + 4 * (sid / 32), 1u << (sid % 32));
			break;
		default:
			b_wr(b, TBDART_OFF_TLBCMD, 0x100u | sid);
			break;
		}
		d->sub++;
	}
	d->sub = 0;
	return 1;
}

static int unbind_sid(struct budget *b, unsigned sid)
{
	struct tbsvc_dart *d = b->d;

	while (d->sub < 4) {
		if (!b->left)
			return 0;
		switch (d->sub) {
		case 0:
			b_wr(b, TBDART_OFF_TCR + 4 * sid, TBDART_TCR_CLOSED);
			break;
		case 1:
			b_wr(b, TBDART_OFF_TTBR + 4 * sid, 0);
			break;
		case 2:
			b_wr(b, TBDART_OFF_DISSTREAM + 4 * (sid / 32), 1u << (sid % 32));
			break;
		default:
			b_wr(b, TBDART_OFF_TLBCMD, 0x100u | sid);
			break;
		}
		d->sub++;
	}
	d->sub = 0;
	return 1;
}

/* the install, resumable; returns TBSVC_PENDING / TBSVC_OK / TBSVC_E_HW */
static int do_install(struct tbsvc *s, struct tbsvc_dart *d, struct budget *b, struct tbsvc_res *res)
{
	const struct tbdart_cfg *c = &d->cfg;

	if (d->phase == TBDART_IDLE || d->phase == TBDART_FAILED) {
		if (b_rd(b, TBDART_OFF_PROTECT) & 1u)
			return TBSVC_E_HW; /* locked: nothing written */
		if ((b_rd(b, TBDART_OFF_PARAMS3) & 0xffffu) != TBDART_VERSION)
			return TBSVC_E_HW; /* not the layout this code was written for */
		d->phase = TBDART_SWEEP;
		d->cursor = 0;
		d->sub = 0;
	}
	if (d->phase == TBDART_SWEEP) {
		while (d->cursor < TBDART_NSID) {
			if (tbdart_sid_bound(c, d->cursor)) {
				d->cursor++;
				continue;
			}
			if (b->left < 2)
				return TBSVC_PENDING;
			b_wr(b, TBDART_OFF_TCR + 4 * (unsigned)d->cursor, TBDART_TCR_CLOSED);
			b_wr(b, TBDART_OFF_TTBR + 4 * (unsigned)d->cursor, 0);
			d->cursor++;
		}
		d->phase = TBDART_BIND;
		d->cursor = 0;
		d->sub = 0;
	}
	if (d->phase == TBDART_BIND) {
		while (d->cursor < TBDART_NSID) {
			if (!tbdart_sid_bound(c, d->cursor)) {
				d->cursor++;
				continue;
			}
			if (!bind_sid(b, d->cursor))
				return TBSVC_PENDING;
			d->cursor++;
		}
		d->phase = TBDART_AUDIT;
		d->cursor = 0;
		d->sub = 0;
	}
	if (d->phase == TBDART_AUDIT) {
		while (d->cursor < TBDART_NSID) {
			uint32_t tcr, ttbr;
			unsigned sid = d->cursor, ok;

			if (b->left < 2)
				return TBSVC_PENDING;
			tcr = b_rd(b, TBDART_OFF_TCR + 4 * sid);
			ttbr = b_rd(b, TBDART_OFF_TTBR + 4 * sid);
			if (tbdart_sid_bound(c, sid))
				ok = (tcr & 0xfu) == TBDART_TCR_TABLE && ttbr == want_ttbr(c, sid);
			else
				ok = (tcr & 0x7u) == TBDART_TCR_CLOSED && ttbr == 0;
			if (!ok) {
				d->phase = TBDART_FAILED;
				return TBSVC_E_HW;
			}
			d->cursor++;
		}
		d->phase = TBDART_UP;
		pre_set(s, d, TBSVC_PRE_DART_UP, 0);
	}
	(void)res;
	return TBSVC_OK;
}

static int do_remove(struct tbsvc *s, struct tbsvc_dart *d, struct budget *b)
{
	const struct tbdart_cfg *c = &d->cfg;

	if (d->phase != TBDART_UNBIND && d->phase != TBDART_UNBIND_AUDIT) {
		if (d->phase == TBDART_IDLE)
			return TBSVC_OK; /* nothing was installed */
		pre_set(s, d, 0, TBSVC_PRE_DART_UP);
		d->phase = TBDART_UNBIND;
		d->cursor = 0;
		d->sub = 0;
	}
	if (d->phase == TBDART_UNBIND) {
		while (d->cursor < TBDART_NSID) {
			if (!tbdart_sid_bound(c, d->cursor)) {
				d->cursor++;
				continue;
			}
			if (!unbind_sid(b, d->cursor))
				return TBSVC_PENDING;
			d->cursor++;
		}
		d->phase = TBDART_UNBIND_AUDIT;
		d->cursor = 0;
	}
	while (d->cursor < TBDART_NSID) { /* read the bound SIDs back */
		uint32_t tcr, ttbr;

		if (!tbdart_sid_bound(c, d->cursor)) {
			d->cursor++;
			continue;
		}
		if (b->left < 2)
			return TBSVC_PENDING;
		tcr = b_rd(b, TBDART_OFF_TCR + 4 * (unsigned)d->cursor);
		ttbr = b_rd(b, TBDART_OFF_TTBR + 4 * (unsigned)d->cursor);
		if ((tcr & 0x7u) != TBDART_TCR_CLOSED || ttbr != 0) {
			d->phase = TBDART_FAILED;
			return TBSVC_E_HW;
		}
		d->cursor++;
	}
	d->phase = TBDART_IDLE;
	return TBSVC_OK;
}

int tbdart_handler(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res)
{
	struct tbsvc_dart *d = hctx;
	struct budget b;
	uint32_t flags = 0;
	int st;

	if (!d || !d->ready)
		return TBSVC_E_NOSYS;
	if (req->port != d->cfg.port)
		return TBSVC_E_DENIED; /* another port's DART: nothing here touches it */
	b.d = d;
	b.left = TBDART_CALL_ACCESSES;
	switch (req->a[1]) {
	case TBDART_OP_QUERY:
		res->r[0] = TBDART_CAP_APCIEC1;
		res->r[1] = d->phase;
		res->r[2] = d->accesses;
		return TBSVC_OK;
	case TBDART_OP_STATUS:
		if (d->phase == TBDART_UP || d->phase == TBDART_IDLE)
			flags |= (b_rd(&b, TBDART_OFF_TLBCMD) & TBDART_TLB_BUSY) ? TBDART_F_FLUSH_PENDING : 0;
		if (d->phase == TBDART_UP)
			flags |= TBDART_F_AUDITED;
		result(d, res, flags);
		break;
	case TBDART_OP_INSTALL:
		if (d->phase == TBDART_UP) {
			result(d, res, TBDART_F_AUDITED);
			return TBSVC_OK;
		}
		if (d->phase == TBDART_UNBIND || d->phase == TBDART_UNBIND_AUDIT)
			return TBSVC_E_PRECOND; /* a REMOVE is running: finish it first */
		if (!d->cfg.isolated)
			return TBSVC_E_PRECOND; /* a guest that can write the DART makes the table worthless */
		st = do_install(s, d, &b, res);
		if (st == TBSVC_OK) {
			flags = TBDART_F_AUDITED | ((b.left && (b_rd(&b, TBDART_OFF_TLBCMD) & TBDART_TLB_BUSY)) ? TBDART_F_FLUSH_PENDING : 0);
			result(d, res, flags);
		} else {
			result(d, res, 0);
		}
		if (TBDART_CALL_ACCESSES - b.left > d->call_max)
			d->call_max = TBDART_CALL_ACCESSES - b.left;
		return st;
	case TBDART_OP_REMOVE:
		st = do_remove(s, d, &b);
		result(d, res, 0);
		if (TBDART_CALL_ACCESSES - b.left > d->call_max)
			d->call_max = TBDART_CALL_ACCESSES - b.left;
		return st;
	default:
		return TBSVC_E_INVAL;
	}
	if (TBDART_CALL_ACCESSES - b.left > d->call_max)
		d->call_max = TBDART_CALL_ACCESSES - b.left;
	return TBSVC_OK;
}

int tbdart_set_handler(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res)
{
	const struct tbdart_set *set = hctx;

	if (!set || req->port < 2 || req->port > TBSVC_NPORTS || !set->dart[req->port])
		return TBSVC_E_DENIED; /* a port whose root DART is not served: nothing is touched */
	return tbdart_handler(s, set->dart[req->port], req, res);
}
