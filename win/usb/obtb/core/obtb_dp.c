/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_dp: see obtb_dp.h. */
#include <string.h>
#include "obtb_dp.h"

#define LOG(m, ...) (m)->io->log((m)->io->ctx, __VA_ARGS__)

/* dword dw of the DP adapter capability: (v & ~clr) | set, written when clr or set is non-zero, then read back into *rb */
static int adp_rmw(struct obtb_cm *m, uint64_t route, unsigned adp, unsigned dw, uint32_t clr, uint32_t set, uint32_t *rb)
{
	unsigned cap = 0;
	uint32_t v = 0;
	int r = obtb_cm_find_cap(m, route, adp, OBTB_DP_CAPID, &cap);

	*rb = 0;
	if (r)
		return r;
	if (!cap)
		return TB_ERR_INVAL;
	if (clr || set) {
		if ((r = obcm_cfg_read(&m->cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, (uint16_t)(cap + dw), 1, &v)))
			return r;
		v = (v & ~clr) | set;
		if ((r = obcm_cfg_write(&m->cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, (uint16_t)(cap + dw), 1, &v)))
			return r;
	}
	return obcm_cfg_read(&m->cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, (uint16_t)(cap + dw), 1, rb);
}

static int adp_rd(struct obtb_cm *m, uint64_t route, unsigned adp, unsigned dw, uint32_t *v)
{
	return adp_rmw(m, route, adp, dw, 0, 0, v);
}

static int is_type(const struct obcm_router *r, unsigned a, uint32_t type)
{
	return a < OBCM_ENUM_MAX_ADAPTERS && a <= r->max_adapter && r->ad[a].present && (r->ad[a].type & OBCM_ADP_TYPE_MASK) == type;
}

unsigned obtb_dp_dpins(const struct obcm_router *host, uint8_t *adp, unsigned max)
{
	unsigned a, n = 0;

	for (a = 1; a < OBCM_ENUM_MAX_ADAPTERS && n < max; a++)
		if (is_type(host, a, OBCM_ADP_DP_IN))
			adp[n++] = (uint8_t)a;
	return n;
}

/* nearest first: depth, then route (the route string orders siblings by their parent adapter), then adapter */
static int out_before(const struct obcm_enum *e, const struct obtb_dp_out *x, const struct obtb_dp_out *y)
{
	unsigned dx = e->rt[x->idx].depth, dy = e->rt[y->idx].depth;

	if (dx != dy)
		return dx < dy;
	if (x->route != y->route)
		return x->route < y->route;
	return x->adp < y->adp;
}

unsigned obtb_dp_outs(const struct obcm_enum *e, struct obtb_dp_out *out, unsigned max)
{
	struct obtb_dp_out all[OBCM_ENUM_MAX_ROUTERS * 4];
	unsigned i, a, n = 0, k;

	for (i = 1; i < e->nrt && i < OBCM_ENUM_MAX_ROUTERS; i++) {
		const struct obcm_router *r = &e->rt[i];

		if (!r->used || r->is_host)
			continue;
		for (a = 1; a < OBCM_ENUM_MAX_ADAPTERS && n < sizeof all / sizeof all[0]; a++) {
			struct obtb_dp_out c;

			if (!is_type(r, a, OBCM_ADP_DP_OUT) || r->ad[a].disabled)
				continue;
			c.idx = i;
			c.adp = a;
			c.route = r->route;
			for (k = n; k > 0 && out_before(e, &c, &all[k - 1]); k--) /* insertion sort */
				all[k] = all[k - 1];
			all[k] = c;
			n++;
		}
	}
	if (n > max)
		n = max;
	for (k = 0; k < n; k++)
		out[k] = all[k];
	return n;
}

int obtb_dp_find(const struct obtb_dp *d, unsigned idx, unsigned adp)
{
	unsigned s;

	for (s = 0; s < OBTB_DP_MAX; s++)
		if (d->tun[s].used && d->tun[s].out_idx == idx && d->tun[s].out_adp == adp)
			return (int)s;
	return -1;
}

unsigned obtb_dp_count(const struct obtb_dp *d)
{
	unsigned s, n = 0;

	for (s = 0; s < OBTB_DP_MAX; s++)
		n += d->tun[s].used && d->tun[s].hpd;
	return n;
}

void obtb_dp_init(struct obtb_dp *d, struct obcm_tun *t)
{
	memset(d, 0, sizeof *d);
	d->t = t;
}

static int dpin_taken(const struct obtb_dp *d, unsigned a)
{
	unsigned s;

	for (s = 0; s < OBTB_DP_MAX; s++)
		if (d->tun[s].used && d->tun[s].dpin == a)
			return 1;
	return 0;
}

/* the first host DP-IN that no tunnel of ours uses and whose CS_0 shows neither VE nor AE */
static unsigned pick_dpin(struct obtb_cm *m, const struct obcm_enum *e, const struct obtb_dp *d)
{
	uint8_t in[OBCM_ENUM_MAX_ADAPTERS];
	unsigned n = obtb_dp_dpins(&e->rt[0], in, OBCM_ENUM_MAX_ADAPTERS), i;
	uint32_t c0;

	for (i = 0; i < n; i++) {
		if (dpin_taken(d, in[i]))
			continue;
		if (adp_rd(m, 0, in[i], 0, &c0))
			continue;
		if (c0 & (OBTB_DP_VE | OBTB_DP_AE)) {
			LOG(m, "obtb: dp: DP-IN a%u in use by someone else (cs0 %08x), skipped", in[i], (unsigned)c0);
			continue;
		}
		return in[i];
	}
	return 0;
}

static uint32_t tmo(const struct obtb_dp *d, unsigned k)
{
	return d->timeout_us[k] ? d->timeout_us[k] : (k ? OBTB_DP_HPD_US : OBTB_DP_CMHS_US);
}

/* CM handshake on the DP OUT and the capability exchange (both before the paths) */
static int cmhs(struct obtb_cm *m, struct obtb_dp *d, struct obtb_dp_tun *x)
{
	uint64_t end = m->io->now_us(m->io->ctx) + tmo(d, 0);
	uint32_t st = 0, rb = 0;
	int r = adp_rmw(m, x->out_route, x->out_adp, OBTB_DP_DW_STATUS, 0, OBTB_DP_UF | OBTB_DP_CMHS, &st);

	while (!r && (st & OBTB_DP_CMHS)) {
		if (m->io->now_us(m->io->ctx) >= end) {
			x->stage = "cmhs";
			LOG(m, "obtb: dp: CMHS stuck r%llx a%u status %08x", (unsigned long long)x->out_route, x->out_adp, (unsigned)st);
			return TB_ERR_TIMEOUT;
		}
		m->io->pause_us(m->io->ctx, OBTB_DP_POLL_US); /* poll interval of a bounded wait (ceiling `end`) */
		obtb_cm_drain(m);
		r = adp_rd(m, x->out_route, x->out_adp, OBTB_DP_DW_STATUS, &st);
	}
	if (r) {
		x->stage = "cmhs";
		return r;
	}
	r = adp_rd(m, 0, x->dpin, OBTB_DP_DW_LCAP, &x->in_lcap);
	if (!r)
		r = adp_rd(m, x->out_route, x->out_adp, OBTB_DP_DW_LCAP, &x->out_lcap);
	if (!r)
		r = adp_rmw(m, x->out_route, x->out_adp, OBTB_DP_DW_RCAP, 0xffffffffu, x->in_lcap, &rb);
	if (!r)
		r = adp_rmw(m, 0, x->dpin, OBTB_DP_DW_RCAP, 0xffffffffu, x->out_lcap, &rb);
	if (r) {
		x->stage = "caps";
		return r;
	}
	LOG(m, "obtb: dp: caps in a%u local %08x, out r%llx a%u local %08x, cmhs done", x->dpin, (unsigned)x->in_lcap, (unsigned long long)x->out_route,
	    x->out_adp, (unsigned)x->out_lcap);
	return 0;
}

/* HopIDs (host end as obcm_tunnel reports them; device end: video in at the last video hop, AUX Tx = the AUX Rx path's first hop, AUX Rx = the
 * AUX Tx path's last hop), then VE | AE on both: the monitor's en_tun_enable */
static int enable(struct obtb_cm *m, struct obtb_dp *d, struct obtb_dp_tun *x)
{
	const struct obcm_tunnel *tn = obcm_tun_get(d->t, x->id);
	const struct obcm_path *v, *tx, *rx;
	uint32_t a = 0, b = 0, c = 0, dd = 0, dv, dtx, drx;
	int r;

	if (!tn || tn->npaths < 3)
		return TB_ERR_INVAL;
	v = &tn->path[0];
	tx = &tn->path[1];
	rx = &tn->path[2];
	if (!v->nhops || !tx->nhops || !rx->nhops)
		return TB_ERR_INVAL;
	dv = v->hop[v->nhops - 1].out_hop;
	dtx = rx->hop[0].in_hop;
	drx = tx->hop[tx->nhops - 1].out_hop;
	r = adp_rmw(m, 0, x->dpin, 0, OBTB_DP_VHOP_MASK, (uint32_t)tn->dp_video_hop << OBTB_DP_VHOP_SHIFT, &a);
	if (!r)
		r = adp_rmw(m, 0, x->dpin, 1, OBTB_DP_AUX_MASK, (uint32_t)tn->dp_aux_tx_hop | (uint32_t)tn->dp_aux_rx_hop << 11, &b);
	if (!r)
		r = adp_rmw(m, x->out_route, x->out_adp, 0, OBTB_DP_VHOP_MASK, dv << OBTB_DP_VHOP_SHIFT, &c);
	if (!r)
		r = adp_rmw(m, x->out_route, x->out_adp, 1, OBTB_DP_AUX_MASK, dtx | drx << 11, &dd);
	if (!r) {
		x->enabled = 1; /* from here the close clears VE | AE */
		r = adp_rmw(m, 0, x->dpin, 0, 0, OBTB_DP_VE | OBTB_DP_AE, &a);
		if (!r)
			r = adp_rmw(m, x->out_route, x->out_adp, 0, 0, OBTB_DP_VE | OBTB_DP_AE, &c);
	}
	LOG(m, "obtb: dp: enable h%u=%08x/%08x d%u=%08x/%08x r=%d", x->dpin, (unsigned)a, (unsigned)b, x->out_adp, (unsigned)c, (unsigned)dd, r);
	return r;
}

static int wait_hpd(struct obtb_cm *m, struct obtb_dp *d, struct obtb_dp_tun *x)
{
	uint64_t end = m->io->now_us(m->io->ctx) + tmo(d, 1);
	int r;

	for (;;) {
		obtb_cm_drain(m);
		r = adp_rd(m, 0, x->dpin, 2, &x->in_cs2);
		if (!r && (x->in_cs2 & OBTB_DP_HPD))
			return 0;
		if (m->io->now_us(m->io->ctx) >= end)
			return TB_ERR_TIMEOUT;
		m->io->pause_us(m->io->ctx, OBTB_DP_POLL_US); /* poll interval of a bounded wait (ceiling `end`) */
	}
}

int obtb_dp_close(struct obtb_cm *m, struct obtb_dp *d, unsigned slot)
{
	struct obtb_dp_tun *x;
	uint32_t a = 0, c = 0;
	int first = 0, r;

	if (slot >= OBTB_DP_MAX || !d->tun[slot].used)
		return TB_ERR_INVAL;
	x = &d->tun[slot];
	if (x->enabled) {
		r = adp_rmw(m, 0, x->dpin, 0, OBTB_DP_VE | OBTB_DP_AE, 0, &a);
		if (r && !first)
			first = r;
		r = adp_rmw(m, x->out_route, x->out_adp, 0, OBTB_DP_VE | OBTB_DP_AE, 0, &c);
		if (r && !first)
			first = r;
		x->enabled = 0;
	}
	if (x->open) {
		r = obcm_tun_close(d->t, x->id);
		if (r && !first)
			first = r;
		x->open = 0;
	}
	LOG(m, "obtb: dp: tunnel a%u > r%llx a%u closed h=%08x d=%08x r=%d", x->dpin, (unsigned long long)x->out_route, x->out_adp, (unsigned)a, (unsigned)c,
	    first);
	x->used = 0;
	x->hpd = 0;
	return first;
}

int obtb_dp_open(struct obtb_cm *m, struct obcm_enum *e, struct obtb_dp *d, unsigned idx, unsigned adp, unsigned *slot)
{
	struct obtb_dp_tun *x = NULL;
	unsigned s;
	int r;

	*slot = OBTB_DP_MAX;
	if (!d->t || !idx || idx >= e->nrt || idx >= OBCM_ENUM_MAX_ROUTERS || !e->rt[idx].used || !is_type(&e->rt[idx], adp, OBCM_ADP_DP_OUT))
		return TB_ERR_INVAL;
	if (obtb_dp_find(d, idx, adp) >= 0)
		return TB_ERR_INVAL;
	for (s = 0; s < OBTB_DP_MAX && !x; s++)
		if (!d->tun[s].used)
			x = &d->tun[s];
	if (!x) {
		LOG(m, "obtb: TBV DPTUN FAIL stage=slot r%llx a%u", (unsigned long long)e->rt[idx].route, adp);
		return OBCM_TUN_ERR_FULL;
	}
	*slot = (unsigned)(x - d->tun);
	memset(x, 0, sizeof *x);
	x->used = 1;
	x->out_idx = idx;
	x->out_adp = adp;
	x->out_route = e->rt[idx].route;
	x->dpin = pick_dpin(m, e, d);
	if (!x->dpin) {
		x->stage = "dpin";
		r = OBCM_TUN_ERR_FULL;
		goto fail;
	}
	{
		uint8_t in[OBCM_ENUM_MAX_ADAPTERS];
		unsigned n = obtb_dp_dpins(&e->rt[0], in, OBCM_ENUM_MAX_ADAPTERS), i;

		for (i = 0; i < n; i++)
			if (in[i] == x->dpin)
				x->k = i;
	}
	if ((r = cmhs(m, d, x)))
		goto fail;
	r = obcm_tun_open(d->t, OBCM_TUN_DP, idx, x->dpin, adp, &x->id);
	if (r) {
		x->stage = "paths";
		goto fail;
	}
	x->open = 1;
	if ((r = enable(m, d, x))) {
		x->stage = "enable";
		goto fail;
	}
	if ((r = wait_hpd(m, d, x))) {
		x->stage = "hpd";
		goto fail;
	}
	x->hpd = 1;
	(void)adp_rd(m, x->out_route, adp, 2, &x->out_cs2);
	LOG(m, "obtb: TBV DPTUN PASS id=%u in=a%x out=%llx:a%x hpd=1 in_cs2=%08x out_cs2=%08x", x->id, x->dpin, (unsigned long long)x->out_route, adp,
	    (unsigned)x->in_cs2, (unsigned)x->out_cs2);
	return 0;
fail:
	LOG(m, "obtb: TBV DPTUN FAIL stage=%s in=a%x out=%llx:a%x r=%d err=0x%08x", x->stage, x->dpin, (unsigned long long)x->out_route, adp, r,
	    (unsigned)m->cfg.last_error);
	{
		const char *stage = x->stage;

		(void)obtb_dp_close(m, d, *slot);
		x->stage = stage;
	}
	return r;
}

int obtb_dp_scan(struct obtb_cm *m, struct obcm_enum *e, struct obtb_dp *d, unsigned limit)
{
	struct obtb_dp_out c[16];
	unsigned n = obtb_dp_outs(e, c, 16), i, s;
	unsigned looked = 0, sinks = 0;
	int opened = 0;

	if (limit > OBTB_DP_MAX)
		limit = OBTB_DP_MAX;
	for (i = 0; i < n; i++) {
		uint32_t cs2 = 0;
		unsigned used = 0;

		for (s = 0; s < OBTB_DP_MAX; s++)
			used += d->tun[s].used != 0;
		if (used >= limit)
			break;
		if (obtb_dp_find(d, c[i].idx, c[i].adp) >= 0)
			continue;
		looked++;
		if (adp_rd(m, c[i].route, c[i].adp, 2, &cs2) || !(cs2 & OBTB_DP_HPD))
			continue; /* no sink behind this DP OUT (or no DP capability) */
		sinks++;
		if (!obtb_dp_open(m, e, d, c[i].idx, c[i].adp, &s))
			opened++;
	}
	LOG(m, "obtb: dp: scan outs=%u without-tunnel=%u sinks=%u opened=%d", n, looked, sinks, opened);
	return opened;
}

/* idx is root or below root (parent chain; the host ends it) */
static int below(const struct obcm_enum *e, unsigned idx, unsigned root)
{
	unsigned k;

	for (k = 0; k < OBCM_ENUM_MAX_ROUTERS && idx < OBCM_ENUM_MAX_ROUTERS; k++) {
		if (idx == root)
			return 1;
		if (idx == 0)
			return 0;
		idx = e->rt[idx].parent;
	}
	return 0;
}

unsigned obtb_dp_drop_below(struct obtb_cm *m, const struct obcm_enum *e, struct obtb_dp *d, unsigned root, unsigned *dropped_displays)
{
	unsigned s, n = 0;
	uint32_t v = 0;

	if (dropped_displays)
		*dropped_displays = 0;
	if (!root || root >= OBCM_ENUM_MAX_ROUTERS)
		return 0;
	for (s = 0; s < OBTB_DP_MAX; s++) {
		struct obtb_dp_tun *x = &d->tun[s];

		if (!x->used || !below(e, x->out_idx, root))
			continue;
		if (x->enabled)
			(void)adp_rmw(m, 0, x->dpin, 0, OBTB_DP_VE | OBTB_DP_AE, 0, &v); /* the host survives: its DP-IN off, best effort */
		LOG(m, "obtb: dp: tunnel a%u > r%llx a%u lost (id %u forgotten, its paths go with the router)", x->dpin, (unsigned long long)x->out_route,
		    x->out_adp, x->id);
		if (dropped_displays && x->display && x->display <= OBTB_DP_MAX)
			*dropped_displays |= 1u << x->display;
		memset(x, 0, sizeof *x);
		n++;
	}
	return n;
}

unsigned obtb_dp_limit(unsigned used, unsigned free_pipes, unsigned max)
{
	unsigned limit = used + free_pipes;

	if (limit > max)
		limit = max;
	if (limit > OBTB_DP_MAX)
		limit = OBTB_DP_MAX;
	return limit;
}
