/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_pcie: see obtb_pcie.h. */
#include <string.h>
#include "obtb_pcie.h"

#define LOG(m, ...) (m)->io->log((m)->io->ctx, __VA_ARGS__)

static unsigned adp_of(const struct obcm_router *r, uint32_t type)
{
	unsigned a;

	for (a = 1; a <= r->max_adapter && a < OBCM_ENUM_MAX_ADAPTERS; a++)
		if (r->ad[a].present && (r->ad[a].type & OBCM_ADP_TYPE_MASK) == type)
			return a;
	return 0;
}

/* dword 0 of the adapter capability: (v & ~clr) | set, written when clr or set is non-zero, then read back into *rb */
static int adp_rmw(struct obtb_cm *m, uint64_t route, unsigned adp, uint32_t clr, uint32_t set, uint32_t *rb)
{
	unsigned cap = 0;
	uint32_t v = 0;
	int r = obtb_cm_find_cap(m, route, adp, OBTB_PCIE_CAPID_ADAP, &cap);

	*rb = 0;
	if (r)
		return r;
	if (!cap)
		return TB_ERR_INVAL;
	if (clr || set) {
		if ((r = obcm_cfg_read(&m->cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, (uint16_t)cap, 1, &v)))
			return r;
		v = (v & ~clr) | set;
		if ((r = obcm_cfg_write(&m->cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, (uint16_t)cap, 1, &v)))
			return r;
	}
	return obcm_cfg_read(&m->cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, (uint16_t)cap, 1, rb);
}

/* the router attached to the host's lane pair: the first used router whose parent is the host */
static unsigned first_dev(const struct obcm_enum *e)
{
	unsigned i;

	for (i = 1; i < e->nrt && i < OBCM_ENUM_MAX_ROUTERS; i++)
		if (e->rt[i].used && e->rt[i].parent == 0)
			return i;
	return 0;
}

/* tunnel of one link: src_idx is the parent of dev_idx; the source adapter is the parent's down adapter mapped from the lane adapter of that link */
static int link_adapters(const struct obcm_enum *e, unsigned src, unsigned dev, unsigned *ha, unsigned *da)
{
	*ha = obcm_tun_map_down(e, src, e->rt[dev].parent_adapter, OBCM_TUN_PCIE);
	if (!*ha && src == 0)
		*ha = adp_of(&e->rt[0], OBCM_ADP_PCIE_DOWN);     /* a host with one pair: its only PCIe down adapter */
	*da = adp_of(&e->rt[dev], OBCM_ADP_PCIE_UP);
	return *ha && *da ? 0 : TB_ERR_INVAL;
}

static int xlink_open(struct obtb_cm *m, struct obcm_enum *e, struct obcm_tun *t, struct obtb_pcie_link *l, unsigned dev)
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
		LOG(m, "obtb: pcie link r%llx: no PCIe adapter pair (ha=%u da=%u), no tunnel", (unsigned long long)l->dev_route, l->ha, l->da);
		return TB_ERR_INVAL;
	}
	r1 = obcm_tun_open_between(t, OBCM_TUN_PCIE, src, dev, l->ha, l->da, &l->id);
	if (r1) {
		LOG(m, "obtb: TBV PCIETUN LINK FAIL r%llx stage=paths r=%d err=0x%08x", (unsigned long long)l->dev_route, r1, (unsigned)m->cfg.last_error);
		return r1;
	}
	l->open = 1;
	r1 = adp_rmw(m, l->src_route, l->ha, 0, OBTB_PCIE_PE, &a);
	r2 = r1 ? r1 : adp_rmw(m, l->dev_route, l->da, 0, OBTB_PCIE_PE, &b);
	if (r1 || r2) {
		LOG(m, "obtb: TBV PCIETUN LINK FAIL r%llx stage=enable r=%d", (unsigned long long)l->dev_route, r1 ? r1 : r2);
		return r1 ? r1 : r2;
	}
	l->enabled = 1;
	LOG(m, "obtb: TBV PCIETUN LINK PASS id=%u r%llx a%u > r%llx a%u", l->id, (unsigned long long)l->src_route, l->ha, (unsigned long long)l->dev_route, l->da);
	return 0;
}

static int xlink_close(struct obtb_cm *m, struct obcm_tun *t, struct obtb_pcie_link *l)
{
	uint32_t a = 0, b = 0;
	int first = 0, r;

	if (l->enabled) {
		r = adp_rmw(m, l->dev_route, l->da, OBTB_PCIE_PE, 0, &b);
		if (r && !first)
			first = r;
		r = adp_rmw(m, l->src_route, l->ha, OBTB_PCIE_PE, 0, &a);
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
	LOG(m, "obtb: pcie link r%llx closed r=%d", (unsigned long long)l->dev_route, first);
	return first;
}

int obtb_pcie_open(struct obtb_cm *m, struct obcm_enum *e, struct obcm_tun *shared, struct obtb_pcie *p)
{
	struct obcm_tun_opts o;
	struct obcm_router *dr;
	uint32_t a = 0, b = 0;
	int r1, r2;
	unsigned i, k;

	memset(p, 0, sizeof *p);
	p->dev_idx = first_dev(e);
	dr = p->dev_idx ? &e->rt[p->dev_idx] : NULL;
	p->dev_route = dr ? dr->route : 0;
	if (dr)
		(void)link_adapters(e, 0, p->dev_idx, &p->ha, &p->da);
	if (!dr || !p->ha || !p->da) {
		LOG(m, "obtb: TBV PCIETUN FAIL stage=topo dev=%d ha=%u da=%u", dr ? (int)p->dev_idx : -1, p->ha, p->da);
		return TB_ERR_INVAL;
	}
	memset(&o, 0, sizeof o);
	p->own_t = shared == NULL;
	p->t = shared ? shared : obcm_tun_create(e, &o);
	if (!p->t) {
		LOG(m, "obtb: TBV PCIETUN FAIL stage=alloc");
		return TB_ERR_NOMEM;
	}
	r1 = obcm_tun_open(p->t, OBCM_TUN_PCIE, p->dev_idx, p->ha, p->da, &p->id);
	if (r1) {
		LOG(m, "obtb: TBV PCIETUN FAIL stage=paths r=%d err=0x%08x", r1, (unsigned)m->cfg.last_error);
		return r1;
	}
	p->open = 1;
	{
		const struct obcm_tunnel *tn = obcm_tun_get(p->t, p->id);

		for (i = 0; i < tn->npaths; i++)
			for (k = 0; k < tn->path[i].nhops; k++) {
				const struct obcm_hop *h = &tn->path[i].hop[k];

				LOG(m, "obtb: pcie: path %u type %u hop %u: r%llx a%u/%u > a%u/%u credits %u nfc %u", i, tn->path[i].type, k, (unsigned long long)e->rt[h->router].route,
				    h->in_adp, h->in_hop, h->out_adp, h->out_hop, h->credits, h->nfc);
			}
	}
	/* host adapter first, then the device adapter (tb tun 2 1) */
	r1 = adp_rmw(m, 0, p->ha, 0, OBTB_PCIE_PE, &a);
	r2 = r1 ? r1 : adp_rmw(m, p->dev_route, p->da, 0, OBTB_PCIE_PE, &b);
	LOG(m, "obtb: pcie: enable h%u=%08x r%d d%u=%08x r%d", p->ha, (unsigned)a, r1, p->da, (unsigned)b, r1 ? -1 : r2);
	if (r1 || r2) {
		LOG(m, "obtb: TBV PCIETUN FAIL stage=enable r=%d", r1 ? r1 : r2);
		return r1 ? r1 : r2;
	}
	p->enabled = 1;
	LOG(m, "obtb: TBV PCIETUN PASS id=%u host a%u r%llx a%u", p->id, p->ha, (unsigned long long)p->dev_route, p->da);
	/* every router deeper in the chain: its own link tunnel, parents first (discovery order); a failing link is undone and does not fail the rest */
	for (i = 1; i < e->nrt && i < OBCM_ENUM_MAX_ROUTERS && p->nx < OBTB_PCIE_XLINKS; i++) {
		struct obtb_pcie_link *l = &p->x[p->nx];

		if (!e->rt[i].used || e->rt[i].is_host || i == p->dev_idx || e->rt[i].parent == 0 || !adp_of(&e->rt[i], OBCM_ADP_PCIE_UP))
			continue;
		if (xlink_open(m, e, p->t, l, i))
			(void)xlink_close(m, p->t, l);
		else
			p->nx++;
	}
	return 0;
}

int obtb_pcie_close(struct obtb_cm *m, struct obtb_pcie *p)
{
	uint32_t a = 0, b = 0;
	int first = 0, r;

	while (p->nx) {
		r = xlink_close(m, p->t, &p->x[--p->nx]);
		if (r && !first)
			first = r;
	}
	if (p->enabled) {
		r = adp_rmw(m, 0, p->ha, OBTB_PCIE_PE, 0, &a);
		if (r && !first)
			first = r;
		r = adp_rmw(m, p->dev_route, p->da, OBTB_PCIE_PE, 0, &b);
		if (r && !first)
			first = r;
		LOG(m, "obtb: pcie: disable h%u=%08x d%u=%08x r=%d", p->ha, (unsigned)a, p->da, (unsigned)b, first);
		p->enabled = 0;
	}
	if (p->t) {
		if (p->open) {
			r = obcm_tun_close(p->t, p->id);
			if (r && !first)
				first = r;
			LOG(m, "obtb: pcie: paths closed r=%d", r);
			p->open = 0;
		}
		if (p->own_t)
			obcm_tun_destroy(p->t);
		p->t = NULL;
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

unsigned obtb_pcie_drop_below(struct obtb_cm *m, const struct obcm_enum *e, struct obtb_pcie *p, unsigned root)
{
	unsigned i, k = 0, n = 0;
	uint32_t v = 0;

	if (!root || root >= OBCM_ENUM_MAX_ROUTERS)
		return 0;
	for (i = 0; i < p->nx; i++) {
		struct obtb_pcie_link *l = &p->x[i];

		if (!below(e, l->dev_idx, root)) {
			if (k != i)
				p->x[k] = *l;
			k++;
			continue;
		}
		/* the source router survives when it is not itself below root: its down adapter is disabled (best effort, the link is dead) */
		if (l->enabled && !below(e, l->src_idx, root))
			(void)adp_rmw(m, l->src_route, l->ha, OBTB_PCIE_PE, 0, &v);
		LOG(m, "obtb: pcie link r%llx lost (id %u forgotten, its paths go with the router)", (unsigned long long)l->dev_route, l->id);
		n++;
	}
	p->nx = k;
	if ((p->open || p->enabled) && p->dev_idx && below(e, p->dev_idx, root)) {
		LOG(m, "obtb: pcie: first tunnel to r%llx lost (id %u forgotten)", (unsigned long long)p->dev_route, p->id);
		p->open = p->enabled = 0;
		n++;
	}
	return n;
}

int obtb_pcie_sync(struct obtb_cm *m, struct obcm_enum *e, struct obtb_pcie *p)
{
	unsigned i, j, n = 0;

	if (!p->t || !p->enabled)
		return TB_ERR_INVAL;
	for (i = 1; i < e->nrt && i < OBCM_ENUM_MAX_ROUTERS && p->nx < OBTB_PCIE_XLINKS; i++) {
		struct obtb_pcie_link *l = &p->x[p->nx];
		int have = 0;

		if (!e->rt[i].used || e->rt[i].is_host || i == p->dev_idx || e->rt[i].parent == 0 || !adp_of(&e->rt[i], OBCM_ADP_PCIE_UP))
			continue;
		for (j = 0; j < p->nx && !have; j++)
			have = p->x[j].dev_idx == i && p->x[j].dev_route == e->rt[i].route;
		if (have)
			continue;
		if (xlink_open(m, e, p->t, l, i))
			(void)xlink_close(m, p->t, l);
		else {
			p->nx++;
			n++;
		}
	}
	return (int)n;
}
