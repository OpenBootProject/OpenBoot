/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_u3: see obtb_u3.h. */
#include <string.h>
#include "obtb_u3.h"

#define LOG(m, ...) (m)->io->log((m)->io->ctx, __VA_ARGS__)

static unsigned adp_of(const struct obcm_router *r, uint32_t type)
{
	unsigned a;

	for (a = 1; a <= r->max_adapter && a < OBCM_ENUM_MAX_ADAPTERS; a++)
		if (r->ad[a].present && (r->ad[a].type & OBCM_ADP_TYPE_MASK) == type)
			return a;
	return 0;
}

/* dword dw of the adapter capability: (v & ~clr) | set, written when clr or set is non-zero, then read back into *rb */
static int adp_rmw(struct obtb_cm *m, uint64_t route, unsigned adp, unsigned dw, uint32_t clr, uint32_t set, uint32_t *rb)
{
	unsigned cap = 0;
	uint32_t v = 0;
	int r = obtb_cm_find_cap(m, route, adp, OBTB_U3_CAPID_ADAP, &cap);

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

static void log_paths(struct obtb_cm *m, struct obcm_enum *e, const struct obcm_tunnel *tn)
{
	unsigned i, k;

	for (i = 0; i < tn->npaths; i++) {
		const struct obcm_path *p = &tn->path[i];

		for (k = 0; k < p->nhops; k++) {
			const struct obcm_hop *h = &p->hop[k];

			LOG(m, "obtb: u3: path %u type %u hop %u: r%llx a%u/%u > a%u/%u credits %u nfc %u", i, p->type, k, (unsigned long long)e->rt[h->router].route,
			    h->in_adp, h->in_hop, h->out_adp, h->out_hop, h->credits, h->nfc);
		}
	}
}

static unsigned first_dev(const struct obcm_enum *e)
{
	unsigned i;

	for (i = 1; i < e->nrt && i < OBCM_ENUM_MAX_ROUTERS; i++)
		if (e->rt[i].used && e->rt[i].parent == 0)
			return i;
	return 0;
}

static int link_adapters(const struct obcm_enum *e, unsigned src, unsigned dev, unsigned *ha, unsigned *da)
{
	*ha = obcm_tun_map_down(e, src, e->rt[dev].parent_adapter, OBCM_TUN_USB3);
	if (!*ha && src == 0)
		*ha = adp_of(&e->rt[0], OBCM_ADP_USB3_DOWN);     /* a host with one pair: its only USB3 down adapter */
	*da = adp_of(&e->rt[dev], OBCM_ADP_USB3_UP);
	return *ha && *da ? 0 : TB_ERR_INVAL;
}

static int xlink_open(struct obtb_cm *m, struct obcm_enum *e, struct obcm_tun *t, struct obtb_u3_link *l, unsigned dev)
{
	unsigned src = e->rt[dev].parent;
	uint32_t a = 0, b = 0;
	int r1, r2;

	memset(l, 0, sizeof *l);
	l->src_idx = src;
	l->dev_idx = dev;
	l->src_route = e->rt[src].route;
	l->dev_route = e->rt[dev].route;
	if (link_adapters(e, src, dev, &l->ha, &l->da)) {
		LOG(m, "obtb: u3 link r%llx: no USB3 adapter pair (ha=%u da=%u), no tunnel", (unsigned long long)l->dev_route, l->ha, l->da);
		return TB_ERR_INVAL;
	}
	r1 = obcm_tun_open_between(t, OBCM_TUN_USB3, src, dev, l->ha, l->da, &l->id);
	if (r1) {
		LOG(m, "obtb: TBV U3TUN LINK FAIL r%llx stage=paths r=%d err=0x%08x", (unsigned long long)l->dev_route, r1, (unsigned)m->cfg.last_error);
		return r1;
	}
	l->open = 1;
	/* the device (up) adapter first, then the source (down) adapter, as for the first link */
	r2 = adp_rmw(m, l->dev_route, l->da, 0, 0, OBTB_U3_PE | OBTB_U3_V, &b);
	r1 = r2 ? r2 : adp_rmw(m, l->src_route, l->ha, 0, 0, OBTB_U3_PE | OBTB_U3_V, &a);
	if (r1 || r2) {
		LOG(m, "obtb: TBV U3TUN LINK FAIL r%llx stage=enable r=%d", (unsigned long long)l->dev_route, r1 ? r1 : r2);
		return r1 ? r1 : r2;
	}
	l->enabled = 1;
	LOG(m, "obtb: TBV U3TUN LINK PASS id=%u r%llx a%u > r%llx a%u", l->id, (unsigned long long)l->src_route, l->ha, (unsigned long long)l->dev_route, l->da);
	return 0;
}

static int xlink_close(struct obtb_cm *m, struct obcm_tun *t, struct obtb_u3_link *l)
{
	uint32_t a = 0, b = 0;
	int first = 0, r;

	if (l->enabled) {
		r = adp_rmw(m, l->src_route, l->ha, 0, OBTB_U3_PE | OBTB_U3_V, 0, &a);
		if (r && !first)
			first = r;
		r = adp_rmw(m, l->dev_route, l->da, 0, OBTB_U3_PE | OBTB_U3_V, 0, &b);
		if (r && !first)
			first = r;
		l->enabled = 0;
	}
	if (l->open) {
		r = obcm_tun_close(t, l->id);
		if (r && !first)
			first = r;
		l->open = 0;
	}
	LOG(m, "obtb: u3 link r%llx closed r=%d", (unsigned long long)l->dev_route, first);
	return first;
}

int obtb_u3_open(struct obtb_cm *m, struct obcm_enum *e, struct obcm_tun *shared, struct obtb_u3 *u)
{
	struct obcm_tun_opts o;
	struct obcm_router *dr;
	uint32_t a = 0, b = 0;
	int r1, r2;

	memset(u, 0, sizeof *u);
	u->dev_idx = first_dev(e);
	dr = u->dev_idx ? &e->rt[u->dev_idx] : NULL;
	u->dev_route = dr ? dr->route : 0;
	if (dr)
		(void)link_adapters(e, 0, u->dev_idx, &u->ha, &u->da);
	if (!dr || !u->ha || !u->da) {
		LOG(m, "obtb: TBV U3TUN FAIL stage=topo dev=%d ha=%u da=%u", dr ? (int)u->dev_idx : -1, u->ha, u->da);
		return TB_ERR_INVAL;
	}
	memset(&o, 0, sizeof o);
	u->own_t = shared == NULL;
	u->t = shared ? shared : obcm_tun_create(e, &o);
	if (!u->t) {
		LOG(m, "obtb: TBV U3TUN FAIL stage=alloc");
		return TB_ERR_NOMEM;
	}
	r1 = obcm_tun_open(u->t, OBCM_TUN_USB3, u->dev_idx, u->ha, u->da, &u->id);
	if (r1) {
		LOG(m, "obtb: TBV U3TUN FAIL stage=paths r=%d err=0x%08x", r1, (unsigned)m->cfg.last_error);
		return r1;
	}
	u->open = 1;
	log_paths(m, e, obcm_tun_get(u->t, u->id));
	/* the device (up) adapter first, then the host (down) adapter */
	r2 = adp_rmw(m, u->dev_route, u->da, 0, 0, OBTB_U3_PE | OBTB_U3_V, &b);
	r1 = r2 ? r2 : adp_rmw(m, 0, u->ha, 0, 0, OBTB_U3_PE | OBTB_U3_V, &a);
	LOG(m, "obtb: u3: enable d%u=%08x r%d h%u=%08x r%d", u->da, (unsigned)b, r2, u->ha, (unsigned)a, r2 ? -1 : r1);
	if (r1) {
		LOG(m, "obtb: TBV U3TUN FAIL stage=enable r=%d", r1);
		return r1;
	}
	u->enabled = 1;
	LOG(m, "obtb: TBV U3TUN PASS id=%u host a%u r%llx a%u", u->id, u->ha, (unsigned long long)u->dev_route, u->da);
	/* every router deeper in the chain: its own link tunnel, parents first; a failing link is undone and does not fail the rest */
	{
		unsigned i;

		for (i = 1; i < e->nrt && i < OBCM_ENUM_MAX_ROUTERS && u->nx < OBTB_U3_XLINKS; i++) {
			struct obtb_u3_link *l = &u->x[u->nx];

			if (!e->rt[i].used || e->rt[i].is_host || i == u->dev_idx || e->rt[i].parent == 0 || !adp_of(&e->rt[i], OBCM_ADP_USB3_UP))
				continue;
			if (xlink_open(m, e, u->t, l, i))
				(void)xlink_close(m, u->t, l);
			else
				u->nx++;
		}
	}
	return 0;
}

int obtb_u3_wait_u0(struct obtb_cm *m, struct obtb_u3 *u, uint32_t us, uint32_t *cs4)
{
	uint64_t end = m->io->now_us(m->io->ctx) + us;
	int r;

	*cs4 = 0;
	for (;;) {
		obtb_cm_drain(m);
		r = adp_rmw(m, 0, u->ha, 4, 0, 0, cs4);
		if (!r && (*cs4 & OBTB_U3_CS4_U0_MASK) == OBTB_U3_CS4_U0)
			return 0;
		if (m->io->now_us(m->io->ctx) >= end)
			return TB_ERR_TIMEOUT;
		m->io->pause_us(m->io->ctx, 1000); /* poll interval of a bounded wait (ceiling `end`) */
	}
}

int obtb_u3_close(struct obtb_cm *m, struct obtb_u3 *u)
{
	uint32_t a = 0, b = 0;
	int first = 0, r;

	while (u->nx) {
		r = xlink_close(m, u->t, &u->x[--u->nx]);
		if (r && !first)
			first = r;
	}
	if (u->enabled) {
		r = adp_rmw(m, 0, u->ha, 0, OBTB_U3_PE | OBTB_U3_V, 0, &a);
		if (r && !first)
			first = r;
		r = adp_rmw(m, u->dev_route, u->da, 0, OBTB_U3_PE | OBTB_U3_V, 0, &b);
		if (r && !first)
			first = r;
		LOG(m, "obtb: u3: disable h%u=%08x d%u=%08x r=%d", u->ha, (unsigned)a, u->da, (unsigned)b, first);
		u->enabled = 0;
	}
	if (u->t) {
		if (u->open) {
			r = obcm_tun_close(u->t, u->id);
			if (r && !first)
				first = r;
			LOG(m, "obtb: u3: paths closed r=%d", r);
			u->open = 0;
		}
		if (u->own_t)
			obcm_tun_destroy(u->t);
		u->t = NULL;
	}
	return first;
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

unsigned obtb_u3_drop_below(struct obtb_cm *m, const struct obcm_enum *e, struct obtb_u3 *u, unsigned root)
{
	unsigned i, k = 0, n = 0;
	uint32_t v = 0;

	if (!root || root >= OBCM_ENUM_MAX_ROUTERS)
		return 0;
	for (i = 0; i < u->nx; i++) {
		struct obtb_u3_link *l = &u->x[i];

		if (!below(e, l->dev_idx, root)) {
			if (k != i)
				u->x[k] = *l;
			k++;
			continue;
		}
		/* the source router survives when it is not itself below root: its down adapter is disabled (best effort, the link is dead) */
		if (l->enabled && !below(e, l->src_idx, root))
			(void)adp_rmw(m, l->src_route, l->ha, 0, OBTB_U3_PE | OBTB_U3_V, 0, &v);
		LOG(m, "obtb: u3 link r%llx lost (id %u forgotten, its paths go with the router)", (unsigned long long)l->dev_route, l->id);
		n++;
	}
	u->nx = k;
	if ((u->open || u->enabled) && u->dev_idx && below(e, u->dev_idx, root)) {
		LOG(m, "obtb: u3: first tunnel to r%llx lost (id %u forgotten)", (unsigned long long)u->dev_route, u->id);
		u->open = u->enabled = 0;
		n++;
	}
	return n;
}

int obtb_u3_sync(struct obtb_cm *m, struct obcm_enum *e, struct obtb_u3 *u)
{
	unsigned i, j, n = 0;

	if (!u->t || !u->enabled)
		return TB_ERR_INVAL;
	for (i = 1; i < e->nrt && i < OBCM_ENUM_MAX_ROUTERS && u->nx < OBTB_U3_XLINKS; i++) {
		struct obtb_u3_link *l = &u->x[u->nx];
		int have = 0;

		if (!e->rt[i].used || e->rt[i].is_host || i == u->dev_idx || e->rt[i].parent == 0 || !adp_of(&e->rt[i], OBCM_ADP_USB3_UP))
			continue;
		for (j = 0; j < u->nx && !have; j++)
			have = u->x[j].dev_idx == i && u->x[j].dev_route == e->rt[i].route;
		if (have)
			continue;
		if (xlink_open(m, e, u->t, l, i))
			(void)xlink_close(m, u->t, l);
		else {
			u->nx++;
			n++;
		}
	}
	return (int)n;
}
