/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obcm_tunnel.c: see obcm_tunnel.h. Order, ranges, credits and flags follow the observed behaviour of
 * the reference system (macOS); nothing is taken from Linux. */
#include <string.h>
#include "obcm_tunnel.h"

#define LOG(t, ...) do { const struct tb_ops *o_ = (t)->e->cfg->ops; if (o_->log) o_->log(o_->ctx, 3, __VA_ARGS__); } while (0)

#define NOCREDIT 0xffu   /* profile marker: destination credits come from the bandwidth tiers (PCIe) */

/* ---- per path type profile ---- (PROVEN: setter arguments of the PCIe, USB3 and DP
 * createPath; the abstract path slots are 0x150 priority,
 * 0x160 weight, 0x170 drop mask, 0x180 counter mask, 0x190 ingress FC mask, 0x1a0 egress FC mask, 0x1b0 / 0x1c0
 * shared buffer masks, 0x1e0 flags (8 = clear ISE), 0x140 initial credits, 0x3a8 / 0x3b8 end ranges).
 * The masks are tested against the hop position: in side 1 = source hop, 2 = other; out side 4 = last hop,
 * 2 = other (getPacketForPath). */
struct prof {
	uint8_t kind;
	uint8_t down;         /* source on the host side */
	uint8_t prio, weight;
	uint8_t ing_fc, eg_fc, ctr, drop, ing_sb, eg_sb;
	uint8_t clear_ise;    /* PCIe only: PCU sets slot 0x1e0 = 8; the USB3 / DP createPath do not */
	uint8_t cr_opt;       /* credit option bit 2: per-hop override from op 0x33 (USB3 and AUX, spec >= 0x20) */
	uint8_t bar_id;       /* op 0x33 parameter id used by the override */
	uint8_t init_def, init_src, init_dst;
	uint8_t nfc_def, nfc_src, nfc_dst;
	uint16_t lo, hi;      /* end HopID range, source and destination alike */
};

static const struct prof profs[8] = {
	[OBCM_PT_NONE] = { 0 },
	/* PCIe: priority 3, weight 1, counters 7, ingress FC 7, egress FC 3, credits 7 / 7 / tier */
	[OBCM_PT_PCIE_TX] = { OBCM_TUN_PCIE, 1, 3, 1, 7, 3, 7, 0, 0, 0, 1, 0, 0, 7, 7, NOCREDIT, 0, 0, 0, 8, 8 },
	[OBCM_PT_PCIE_RX] = { OBCM_TUN_PCIE, 0, 3, 1, 7, 3, 7, 0, 0, 0, 1, 0, 0, 7, 7, NOCREDIT, 0, 0, 0, 8, 8 },
	/* USB3: priority 3, weight 3, credits 14 / 2 / 14, option bit 2 -> "Max USB3" */
	[OBCM_PT_USB3_TX] = { OBCM_TUN_USB3, 1, 3, 3, 7, 3, 7, 0, 0, 0, 0, 1, OBCM_BAR_ID_MAX_USB3, 14, 2, 14, 0, 0, 0, 8, 8 },
	[OBCM_PT_USB3_RX] = { OBCM_TUN_USB3, 0, 3, 3, 7, 3, 7, 0, 0, 0, 0, 1, OBCM_BAR_ID_MAX_USB3, 14, 2, 14, 0, 0, 0, 8, 8 },
	/* DP video: priority 1, weight 1, FC off, counters 7, credits 0, NFC 14 / 5 / 14, range [9,9] */
	[OBCM_PT_DP_VIDEO] = { OBCM_TUN_DP, 1, 1, 1, 0, 0, 7, 0, 0, 0, 0, 0, 0, 0, 0, 0, 14, 5, 14, 9, 9 },
	/* DP AUX Tx: priority 2, weight 1, FC all (7 / 7), credits 2 / 2 / 1, option bit 2 -> "Min DP Aux", range [8,8] */
	[OBCM_PT_DP_AUX_TX] = { OBCM_TUN_DP, 1, 2, 1, 7, 7, 7, 0, 0, 0, 0, 1, OBCM_BAR_ID_MIN_DP_AUX, 2, 2, 1, 0, 0, 0, 8, 8 },
	/* DP AUX Rx: same, credits 2 / 7 / 1 */
	[OBCM_PT_DP_AUX_RX] = { OBCM_TUN_DP, 0, 2, 1, 7, 7, 7, 0, 0, 0, 0, 1, OBCM_BAR_ID_MIN_DP_AUX, 2, 7, 1, 0, 0, 0, 8, 8 },
};

/* Paths of each kind in creation order (INFERRED order, see the header). */
static const uint8_t kind_paths[4][OBCM_TUN_PATHS] = {
	{ 0, 0, 0 },
	{ OBCM_PT_PCIE_TX, OBCM_PT_PCIE_RX, 0 },
	{ OBCM_PT_USB3_TX, OBCM_PT_USB3_RX, 0 },
	{ OBCM_PT_DP_VIDEO, OBCM_PT_DP_AUX_TX, OBCM_PT_DP_AUX_RX },
};

unsigned obcm_tun_far_credits(unsigned bw)
{
	if (bw > 0x18f)
		return OBCM_PCIE_CR_T3;
	if (bw > 0xc7)
		return OBCM_PCIE_CR_T2;
	if (bw > 0x63)
		return OBCM_PCIE_CR_T1;
	return OBCM_PCIE_CR_T0;
}

/* ---- config helpers ---- */

static uint64_t route_of(const struct obcm_tun *t, unsigned router)
{
	return t->e->rt[router].route;
}

static int rd(struct obcm_tun *t, unsigned router, unsigned space, unsigned adp, unsigned off, unsigned n, uint32_t *v)
{
	return obcm_cfg_read(t->e->cfg, route_of(t, router), (uint8_t)space, (uint8_t)adp, (uint16_t)off, n, v);
}

static int wr(struct obcm_tun *t, unsigned router, unsigned space, unsigned adp, unsigned off, unsigned n,
	      const uint32_t *v)
{
	return obcm_cfg_write(t->e->cfg, route_of(t, router), (uint8_t)space, (uint8_t)adp, (uint16_t)off, n, v);
}

/* ---- create / destroy ---- */

struct obcm_tun *obcm_tun_create(struct obcm_enum *e, const struct obcm_tun_opts *opt)
{
	struct obcm_tun *t;

	if (!e || !e->cfg || !e->cfg->ops || !e->cfg->ops->alloc)
		return NULL;
	t = e->cfg->ops->alloc(e->cfg->ops->ctx, sizeof(*t));
	if (!t)
		return NULL;
	memset(t, 0, sizeof(*t));
	t->e = e;
	if (opt)
		t->opt = *opt;
	return t;
}

void obcm_tun_destroy(struct obcm_tun *t)
{
	if (t)
		t->e->cfg->ops->free(t->e->cfg->ops->ctx, t);
}

struct obcm_tunnel *obcm_tun_get(struct obcm_tun *t, unsigned id)
{
	if (!t || id >= OBCM_TUN_MAX || !t->tun[id].used)
		return NULL;
	return &t->tun[id];
}

/* ---- router op 0x33 ---- */

int obcm_tun_negotiate(struct obcm_tun *t, unsigned router)
{
	struct obcm_tun_alloc *a;
	uint32_t out[16];
	unsigned i;
	int rc;

	if (!t || router >= t->e->nrt || !t->e->rt[router].used)
		return TB_ERR_INVAL;
	a = &t->alloc[router];
	a->tried = 1;
	a->have = 0;
	for (i = 0; i < 8; i++)
		a->val[i] = OBCM_BAR_NONE;
	if (t->opt.no_alloc_request || t->e->rt[router].is_host)
		return TB_OK;
	memset(out, 0, sizeof(out));
	rc = obcm_router_op(t->e->cfg, route_of(t, router), OBCM_OP_BUFFER_ALLOC_REQUEST, 0, NULL, out, NULL);
	if (rc == OBCM_ERR_NOTSUP || rc == OBCM_ERR_OPSTATUS)
		return TB_OK;           /* UNKNOWN whether a TS5 / XDR answers; defaults apply */
	if (rc)
		return rc;
	for (i = 0; i < OBCM_BAR_DWORDS; i++) {
		unsigned id = out[i] & 0xffu;

		/* id 0 = Reserved; ids above 6 are not in the macOS table */
		if (id >= 1 && id <= OBCM_BAR_ID_MAX_USB_T2)
			a->val[id] = (uint16_t)(out[i] >> 16);
	}
	a->have = 1;
	return TB_OK;
}

/* ---- HopID / counter bookkeeping ---- */

struct slot { uint8_t router, adapter, dir; };

static unsigned port_max(const struct obcm_tun *t, unsigned router, unsigned adp, unsigned dir)
{
	const struct obcm_router *r = &t->e->rt[router];
	unsigned m = OBCM_HOP_ID_MAX;

	if (r->is_host && r->ad[adp].hop_defaults) {
		/* ADT port-defaults: A = max in HopID [10:0], B = max out HopID [21:11] (PROVEN) */
		m = dir ? (r->ad[adp].hop_defaults >> 11) & 0x7ffu : r->ad[adp].hop_defaults & 0x7ffu;
	} else if (!r->is_host && t->opt.dev_max_hopid) {
		m = t->opt.dev_max_hopid;
	}
	return m < OBCM_HOP_ID_MAX ? m : OBCM_HOP_ID_MAX;
}

static int hop_used(const struct obcm_tun *t, const struct slot *s, unsigned hop)
{
	unsigned i;

	for (i = 0; i < OBCM_TUN_USE_MAX; i++) {
		const struct obcm_tun_use *u = &t->use[i];

		if (u->used && u->hop == hop && u->router == s->router && u->adapter == s->adapter && u->dir == s->dir)
			return 1;
	}
	return 0;
}

/* First free value in [lo,hi] that is free in every slot. */
static int pick_hop(const struct obcm_tun *t, const struct slot *s, unsigned ns, unsigned lo, unsigned hi)
{
	unsigned h, k;

	for (h = lo; h <= hi; h++) {
		for (k = 0; k < ns; k++)
			if (hop_used(t, &s[k], h))
				break;
		if (k == ns)
			return (int)h;
	}
	return -1;
}

static int add_use(struct obcm_tun *t, const struct slot *s, unsigned hop, unsigned counter, unsigned owner)
{
	unsigned i;

	for (i = 0; i < OBCM_TUN_USE_MAX; i++) {
		struct obcm_tun_use *u = &t->use[i];

		if (!u->used) {
			u->used = 1; u->router = s->router; u->adapter = s->adapter; u->dir = s->dir;
			u->owner = (uint8_t)owner; u->hop = (uint16_t)hop; u->counter = (uint16_t)counter;
			return TB_OK;
		}
	}
	return OBCM_TUN_ERR_NOHOP;
}

static void release_owner(struct obcm_tun *t, unsigned owner)
{
	unsigned i;

	for (i = 0; i < OBCM_TUN_USE_MAX; i++)
		if (t->use[i].used && t->use[i].owner == owner)
			t->use[i].used = 0;
}

/* Counter sets of (router, adapter) from ADP_CS_1, read once; 0 = no limit known (also when the read fails). */
static unsigned adp_ctr_sets(struct obcm_tun *t, unsigned router, unsigned adp)
{
	uint16_t *c;
	uint32_t v;

	if (router >= OBCM_ENUM_MAX_ROUTERS || adp >= OBCM_ENUM_MAX_ADAPTERS)
		return 0;
	c = &t->ctr_sets[router][adp];
	if (!*c)
		*c = (uint16_t)(0x8000u | (rd(t, router, OBCM_SPACE_ADAPTER, adp, OBCM_ADP_CS_1, 1, &v) ? 0u :
					   (v >> OBCM_ADP_CS1_CTR_SHIFT) & OBCM_ADP_CS1_CTR_MASK));
	return *c & 0x7fffu;
}

/* First free counter id < limit at (router, adapter) among in-set records. -1 = none free under the option pool;
 * OBCM_NO_COUNTER = none free under the adapter's own counter sets (the hop runs without one). */
static int pick_counter(struct obcm_tun *t, unsigned router, unsigned adp)
{
	unsigned c, i, lim = t->opt.max_counters ? t->opt.max_counters : OBCM_HOP_DW1_CTR_MASK + 1u, hw = adp_ctr_sets(t, router, adp);
	int hw_bound = hw && hw < lim;

	if (hw_bound)
		lim = hw;

	for (c = 0; c < lim; c++) {
		for (i = 0; i < OBCM_TUN_USE_MAX; i++) {
			const struct obcm_tun_use *u = &t->use[i];

			if (u->used && u->dir == 0 && u->router == router && u->adapter == adp && u->counter == c)
				break;
		}
		if (i == OBCM_TUN_USE_MAX)
			return (int)c;
	}
	return hw_bound ? (int)OBCM_NO_COUNTER : -1;
}

/* Range for one hop of a path: lo 8 (1 only for the local NHI adapter, never a tunnel end here), hi
 * min(port max, 0x7ff); a port whose max HopID is <= 7 gets [2,2]. */
static void default_range(unsigned *lo, unsigned *hi, unsigned max)
{
	*lo = OBCM_HOP_ID_LO;
	*hi = max;
	if (max <= OBCM_PORT_NOMAX_HOP)
		*lo = *hi = OBCM_HOP_ID_FALLBACK;
}

/* Link hop: one value that is the out HopID at the sender and the in HopID at the receiver. INFERRED model: the
 * macOS hop sets are per port and per direction (PCU creates both paths on the same end adapters with the single
 * range [8,8], which only works with separate in / out sets); the link value is first-fit in the receiver's in
 * set and the sender's out set. */
static int alloc_link(struct obcm_tun *t, unsigned s_router, unsigned s_adp, unsigned r_router, unsigned r_adp,
		      unsigned owner, unsigned counter, int *hop)
{
	struct slot sl[2];
	unsigned lo, hi, m1, m2;
	int h;

	sl[0].router = (uint8_t)s_router; sl[0].adapter = (uint8_t)s_adp; sl[0].dir = 1;
	sl[1].router = (uint8_t)r_router; sl[1].adapter = (uint8_t)r_adp; sl[1].dir = 0;
	m1 = port_max(t, s_router, s_adp, 1);
	m2 = port_max(t, r_router, r_adp, 0);
	default_range(&lo, &hi, m1 < m2 ? m1 : m2);
	h = pick_hop(t, sl, 2, lo, hi);
	if (h < 0)
		h = pick_hop(t, sl, 2, OBCM_HOP_ID_FALLBACK, OBCM_HOP_ID_FALLBACK);   /* retry [2,2] */
	if (h < 0)
		return OBCM_TUN_ERR_NOHOP;
	if (add_use(t, &sl[0], (unsigned)h, 0xffffu, owner) || add_use(t, &sl[1], (unsigned)h, counter, owner))
		return OBCM_TUN_ERR_NOHOP;
	*hop = h;
	return TB_OK;
}

/* ---- path planning ---- */

static unsigned spec_version(const struct obcm_tun *t)
{
	return t->e->rt[0].cs4 >> 24;      /* host spec-version (ADT 0x40) */
}

/* Hardware bandwidth of the device router's upstream lane adapter in 100 Mb/s: per-lane (Gen4 400, Gen3 200, else
 * 100; PROVEN getPerLaneBandwidth) times the negotiated lane count (INFERRED: macOS publishes a
 * "Hardware Bandwidth" for the lane adapter; the width factor is not decoded). 0 = lookup failed. */
static int link_bandwidth(struct obcm_tun *t, unsigned dev, unsigned *bw)
{
	const struct obcm_router *r = &t->e->rt[dev];
	const struct obcm_adapter *a = &r->ad[r->upstream];
	uint32_t v;
	unsigned speed, width, per;
	int rc;

	*bw = 0;
	if (!a->cap_lane)
		return TB_OK;
	rc = rd(t, dev, OBCM_SPACE_ADAPTER, r->upstream, (unsigned)a->cap_lane + OBCM_LANE_CS_1, 1, &v);
	if (rc)
		return rc;
	speed = (v >> OBCM_LANE1_SPEED_SHIFT) & OBCM_LANE1_SPEED_MASK;
	width = (v >> OBCM_LANE1_WIDTH_SHIFT) & OBCM_LANE1_WIDTH_MASK;
	per = speed == OBCM_LANE_SPEED_GEN4 ? 400u : speed == OBCM_LANE_SPEED_GEN3 ? 200u : 100u;
	*bw = per * (width == OBCM_LANE_WIDTH_DUAL ? 2u : 1u);
	return TB_OK;
}

static int credits_for(struct obcm_tun *t, const struct prof *p, unsigned k, unsigned n, unsigned router,
		       unsigned in_adp, unsigned far_cr, unsigned *cr, unsigned *nfc)
{
	unsigned c = p->init_def;
	const struct obcm_router *r = &t->e->rt[router];

	*nfc = k == 0 ? p->nfc_src : k == n - 1 ? p->nfc_dst : p->nfc_def;
	if (k == 0)
		c = p->init_src;
	else if (k == n - 1)
		c = p->init_dst == NOCREDIT ? far_cr : p->init_dst;
	/* per-hop override from router op 0x33 on lane adapters (type 1) of paths with credit option bit 2 */
	if (p->cr_opt && spec_version(t) >= 0x20 && (r->ad[in_adp].type & OBCM_ADP_TYPE_MASK) == OBCM_ADP_LANE &&
	    t->alloc[router].have && t->alloc[router].val[p->bar_id] != OBCM_BAR_NONE) {
		unsigned v = t->alloc[router].val[p->bar_id];

		c = v > 0xffu ? 0xffu : v;
	}
	*cr = c;
	return TB_OK;
}

/* Build and allocate one path; routers c[0..n-1] host first. */
static int plan_path(struct obcm_tun *t, struct obcm_tunnel *tn, unsigned owner, struct obcm_path *path,
		     unsigned ptype, const uint8_t *c, unsigned n, unsigned far_cr)
{
	const struct prof *p = &profs[ptype];
	const struct obcm_router *rt = t->e->rt;
	unsigned k, src_adp, dst_adp;
	uint8_t r[OBCM_PATH_MAX_HOPS], in[OBCM_PATH_MAX_HOPS], out[OBCM_PATH_MAX_HOPS];
	int rc, h, ctr;
	unsigned in_hop[OBCM_PATH_MAX_HOPS], out_hop[OBCM_PATH_MAX_HOPS], counter[OBCM_PATH_MAX_HOPS];
	struct slot sl;

	memset(path, 0, sizeof(*path));
	path->type = (uint8_t)ptype;
	path->nhops = (uint8_t)n;
	src_adp = p->down ? tn->host_adp : tn->dev_adp;
	dst_adp = p->down ? tn->dev_adp : tn->host_adp;
	for (k = 0; k < n; k++) {
		r[k] = p->down ? c[k] : c[n - 1 - k];
		if (k == 0)
			in[k] = (uint8_t)src_adp;
		else
			in[k] = p->down ? rt[r[k]].upstream : rt[c[n - k]].parent_adapter;
		if (k == n - 1)
			out[k] = (uint8_t)dst_adp;
		else
			out[k] = p->down ? rt[c[k + 1]].parent_adapter : rt[r[k]].upstream;
	}
	/* destination first (PROVEN order: allocate walks the hop table from the last pair to the first, TBF
	 * IOThunderboltPath::allocate): the destination end, then each link, then the source end */
	{
		unsigned lo = p->lo, hi = p->hi, max = port_max(t, r[n - 1], out[n - 1], 1);

		/* end range: lo = max(default lo, range lo), hi = the range hi (the adapter max is exactly that for the host DP-IN / PCIe) */
		if (max < hi)
			hi = max;
		sl.router = r[n - 1]; sl.adapter = out[n - 1]; sl.dir = 1;
		h = pick_hop(t, &sl, 1, lo, hi);
		if (h < 0)
			return OBCM_TUN_ERR_NOHOP;
		if (add_use(t, &sl, (unsigned)h, 0xffffu, owner))
			return OBCM_TUN_ERR_NOHOP;
		out_hop[n - 1] = (unsigned)h;
	}
	for (k = n; k-- > 0;) {
		ctr = pick_counter(t, r[k], in[k]);
		if (ctr < 0)
			return OBCM_TUN_ERR_NOCOUNTER;
		counter[k] = (unsigned)ctr;
		if (k == 0) {
			unsigned lo = p->lo, hi = p->hi, max = port_max(t, r[0], in[0], 0);

			if (max < hi)
				hi = max;
			sl.router = r[0]; sl.adapter = in[0]; sl.dir = 0;
			h = pick_hop(t, &sl, 1, lo, hi);
			if (h < 0)
				return OBCM_TUN_ERR_NOHOP;
			if (add_use(t, &sl, (unsigned)h, (unsigned)ctr, owner))
				return OBCM_TUN_ERR_NOHOP;
			in_hop[0] = (unsigned)h;
		} else {
			rc = alloc_link(t, r[k - 1], out[k - 1], r[k], in[k], owner, (unsigned)ctr, &h);
			if (rc)
				return rc;
			in_hop[k] = (unsigned)h;
			out_hop[k - 1] = (unsigned)h;
		}
	}
	for (k = 0; k < n; k++) {
		unsigned cr, nfc;
		struct obcm_hop *hp = &path->hop[k];

		credits_for(t, p, k, n, r[k], in[k], far_cr, &cr, &nfc);
		hp->router = r[k]; hp->in_adp = in[k]; hp->out_adp = out[k];
		hp->in_hop = (uint16_t)in_hop[k]; hp->out_hop = (uint16_t)out_hop[k];
		hp->counter = (uint16_t)counter[k]; hp->credits = (uint8_t)cr; hp->nfc = (uint8_t)nfc;
	}
	return TB_OK;
}

/* ---- hop packets ---- */

/* DW0 / DW1 of one hop table entry (host byte order; the transport puts them on the wire big-endian). `valid`
 * clear builds the deactivation write. (PROVEN, getPacketForPath). */
static void hop_packet(const struct obcm_tun *t, const struct obcm_path *path, unsigned k, int valid, uint32_t dw[2])
{
	const struct prof *p = &profs[path->type];
	const struct obcm_hop *h = &path->hop[k];
	unsigned in_pos = k == 0 ? 1u : 2u, out_pos = k == path->nhops - 1u ? 4u : 2u;
	uint32_t d0 = 0, d1 = 0;
	const struct obcm_router *r = &t->e->rt[h->router];

	if (valid)
		d0 |= OBCM_HOP_DW0_VALID;
	if (t->opt.pmps && (r->ad[h->in_adp].type & OBCM_ADP_TYPE_MASK) == OBCM_ADP_LANE && r->v2)
		d0 |= OBCM_HOP_DW0_PMPS;
	d0 |= ((uint32_t)h->credits & OBCM_HOP_DW0_CREDITS_MASK) << OBCM_HOP_DW0_CREDITS_SHIFT;
	/* clear ISE: on the deactivation write of the source hop the next HopID / out adapter stay zero */
	if (!(k == 0 && !valid && p->clear_ise))
		d0 |= ((uint32_t)h->out_hop & OBCM_HOP_DW0_NEXT_MASK) |
		      ((uint32_t)(h->out_adp & OBCM_HOP_DW0_OUT_MASK) << OBCM_HOP_DW0_OUT_SHIFT);
	d1 |= p->weight & OBCM_HOP_DW1_WEIGHT_MASK;
	d1 |= (uint32_t)(p->prio & OBCM_HOP_DW1_PRIO_MASK) << OBCM_HOP_DW1_PRIO_SHIFT;
	if (h->counter != OBCM_NO_COUNTER)
		d1 |= ((uint32_t)h->counter & OBCM_HOP_DW1_CTR_MASK) << OBCM_HOP_DW1_CTR_SHIFT;
	if (p->eg_sb & out_pos)
		d1 |= OBCM_HOP_DW1_EG_SB;
	if (p->eg_fc & out_pos)
		d1 |= OBCM_HOP_DW1_EG_FC;
	if (p->ing_fc & in_pos)
		d1 |= OBCM_HOP_DW1_ING_FC;
	if (p->ing_sb & in_pos)
		d1 |= OBCM_HOP_DW1_ING_SB;
	if ((p->ctr & (in_pos | out_pos)) && h->counter != OBCM_NO_COUNTER)
		d1 |= OBCM_HOP_DW1_CTR_EN;
	if (p->drop & in_pos)
		d1 |= OBCM_HOP_DW1_DROP;
	dw[0] = d0;
	dw[1] = d1;
}

/* NFC credits: compare-swap on ADP_CS_4 of the in adapter (as the reference system does): first try compare 0 / new = nfc, on a mismatch retry with the old
 * value / new = old + nfc. The compare-swap is emulated by a read, a check and a write here (no such control
 * packet in our transport; INFERRED that macOS does the same through the controller). Total buffers check: host
 * adapters carry it in the port-defaults C field (PROVEN); device adapters: not known, no check. */
static int nfc_add(struct obcm_tun *t, struct obcm_hop *h)
{
	uint32_t v;
	const struct obcm_router *r = &t->e->rt[h->router];
	unsigned total = r->is_host ? (r->ad[h->in_adp].hop_defaults >> 22) & 0x3ffu : 0;
	int rc;

	rc = rd(t, h->router, OBCM_SPACE_ADAPTER, h->in_adp, OBCM_ADP_NFC_DW, 1, &v);
	if (rc)
		return rc;
	if (total && ((v + h->nfc) & OBCM_ADP_NFC_MASK) > total)
		return OBCM_TUN_ERR_BUFFERS;
	v += h->nfc;
	rc = wr(t, h->router, OBCM_SPACE_ADAPTER, h->in_adp, OBCM_ADP_NFC_DW, 1, &v);
	if (!rc)
		h->nfc_done = 1;
	return rc;
}

/* new = old - nfc when nfc <= old & 0xfffff, else unchanged (PROVEN, beginNextNFCDeactivation) */
static int nfc_sub(struct obcm_tun *t, struct obcm_hop *h)
{
	uint32_t v;
	int rc = rd(t, h->router, OBCM_SPACE_ADAPTER, h->in_adp, OBCM_ADP_NFC_DW, 1, &v);

	if (rc)
		return rc;
	if (h->nfc <= (v & OBCM_ADP_NFC_MASK))
		v -= h->nfc;
	rc = wr(t, h->router, OBCM_SPACE_ADAPTER, h->in_adp, OBCM_ADP_NFC_DW, 1, &v);
	if (!rc)
		h->nfc_done = 0;
	return rc;
}

/* ---- activation / deactivation ---- */

/* Teardown of one path. `reach` = skip routers that are gone (best effort mode). Errors are remembered, the walk
 * goes on (macOS carries on to NFC after a hop failure). */
static int teardown_path(struct obcm_tun *t, struct obcm_path *path, int best_effort)
{
	unsigned k;
	int rc, first = TB_OK;
	const struct tb_ops *ops = t->e->cfg->ops;

	for (k = path->nhops; k-- > 0;) {
		struct obcm_hop *h = &path->hop[k];
		uint32_t dw[2];

		if (!h->wr || (best_effort && !t->e->rt[h->router].used))
			continue;
		hop_packet(t, path, k, 0, dw);
		rc = wr(t, h->router, OBCM_SPACE_PATH, h->in_adp, (unsigned)h->in_hop << 1, OBCM_HOP_DW, dw);
		if (rc == OBCM_ERR_DEVICE) {
			/* HW tb5-w7e-3: the TS5 (JHL9580) PCIe up adapter answers ERR_ADDR to the clear-ISE write of the Rx source hop
			 * (macOS sends the same words) and still takes it: the readback shows the valid bit clear. The entry is read
			 * back; valid clear counts as done, anything else keeps the error. */
			uint32_t back[OBCM_HOP_DW];

			if (rd(t, h->router, OBCM_SPACE_PATH, h->in_adp, (unsigned)h->in_hop << 1, OBCM_HOP_DW, back) == TB_OK &&
			    !(back[0] & OBCM_HOP_DW0_VALID)) {
				t->deact_readback++;
				rc = TB_OK;
			}
		}
		if (rc) {
			if (!first)
				first = rc;
			continue;
		}
		h->wr = 0;
		if (t->opt.qne_poll) {
			rc = t->opt.qne_poll(t->opt.qne_ctx, route_of(t, h->router), h->in_adp);
			if (rc && !first)
				first = rc;
		}
	}
	for (k = 0; k < path->nhops; k++) {
		struct obcm_hop *h = &path->hop[k];

		if (!h->nfc_done || (best_effort && !t->e->rt[h->router].used))
			continue;
		rc = nfc_sub(t, h);
		if (rc && !first)
			first = rc;
		if (ops->delay_us)
			ops->delay_us(ops->ctx, t->opt.nfc_pause_us ? t->opt.nfc_pause_us : OBCM_NFC_DEACT_PAUSE_US);
	}
	path->active = 0;
	return first;
}

static int activate_path(struct obcm_tun *t, struct obcm_path *path)
{
	static const uint32_t zero[OBCM_COUNTER_DW] = { 0, 0, 0 };
	unsigned k;
	int rc;

	/* 1. NFC credits, first hop to last (PROVEN: startNFCActivation steps the index up by 2) */
	for (k = 0; k < path->nhops; k++) {
		if (!path->hop[k].nfc)
			continue;       /* INFERRED: a zero NFC compare-swap changes nothing, so it is not sent */
		rc = nfc_add(t, &path->hop[k]);
		if (rc)
			return rc;
	}
	/* 2. counter clear, last hop to first (PROVEN: startCounterClearWrites, step -2) */
	for (k = path->nhops; k-- > 0;) {
		struct obcm_hop *h = &path->hop[k];

		if (h->counter == OBCM_NO_COUNTER)
			continue;
		rc = wr(t, h->router, OBCM_SPACE_COUNTER, h->in_adp, (unsigned)h->counter * OBCM_COUNTER_DW,
			OBCM_COUNTER_DW, zero);
		if (rc)
			return rc;
	}
	/* 3. hops, last to first (PROVEN: startHopActivationWrites index count-1, step -2) */
	for (k = path->nhops; k-- > 0;) {
		struct obcm_hop *h = &path->hop[k];
		uint32_t dw[2];

		hop_packet(t, path, k, 1, dw);
		rc = wr(t, h->router, OBCM_SPACE_PATH, h->in_adp, (unsigned)h->in_hop << 1, OBCM_HOP_DW, dw);
		if (rc)
			return rc;
		h->wr = 1;
	}
	path->active = 1;
	return TB_OK;
}

/* ---- open / close ---- */

static int adp_ok(const struct obcm_router *r, unsigned a, uint32_t type)
{
	return a >= 1 && a <= r->max_adapter && r->ad[a].present && !r->ad[a].disabled &&
	       (r->ad[a].type & OBCM_ADP_TYPE_MASK) == type;
}

int obcm_tun_open(struct obcm_tun *t, unsigned kind, unsigned dev_router, unsigned host_adp, unsigned dev_adp,
		  unsigned *id)
{
	return obcm_tun_open_between(t, kind, 0, dev_router, host_adp, dev_adp, id);
}

unsigned obcm_tun_map_down(const struct obcm_enum *e, unsigned router, unsigned lane_adp, unsigned kind)
{
	const struct obcm_router *r;
	unsigned a, idx = 0, want, type, k;

	if (!e || router >= e->nrt || !e->rt[router].used || lane_adp == 0 || lane_adp >= OBCM_ENUM_MAX_ADAPTERS)
		return 0;
	r = &e->rt[router];
	type = kind == OBCM_TUN_PCIE ? OBCM_ADP_PCIE_DOWN : kind == OBCM_TUN_USB3 ? OBCM_ADP_USB3_DOWN : 0;
	if (!type)
		return 0;
	/* normalise to the lane 0 adapter of the pair */
	if (r->ad[lane_adp].dual && r->ad[lane_adp].dual < lane_adp)
		lane_adp = r->ad[lane_adp].dual;
	for (a = 1; a <= r->max_adapter && a < OBCM_ENUM_MAX_ADAPTERS; a++) {
		const struct obcm_adapter *ad = &r->ad[a];

		if (!ad->present || (ad->type & OBCM_ADP_TYPE_MASK) != OBCM_ADP_LANE)
			continue;
		if (a == r->upstream || (r->upstream < OBCM_ENUM_MAX_ADAPTERS && a == r->ad[r->upstream].dual && r->ad[r->upstream].dual))
			continue;
		if (ad->dual && ad->dual < a)
			continue;               /* lane 1 adapter of a pair */
		if (a == lane_adp)
			break;
		idx++;
	}
	if (a > r->max_adapter || a >= OBCM_ENUM_MAX_ADAPTERS)
		return 0;
	want = idx;
	for (k = 1; k <= r->max_adapter && k < OBCM_ENUM_MAX_ADAPTERS; k++)
		if (r->ad[k].present && !r->ad[k].disabled && (r->ad[k].type & OBCM_ADP_TYPE_MASK) == type) {
			if (want == 0)
				return k;
			want--;
		}
	return 0;
}

int obcm_tun_open_between(struct obcm_tun *t, unsigned kind, unsigned src_router, unsigned dev_router, unsigned host_adp,
			  unsigned dev_adp, unsigned *id)
{
	struct obcm_enum *e;
	struct obcm_tunnel *tn;
	uint8_t chain[OBCM_PATH_MAX_HOPS], tmp[OBCM_PATH_MAX_HOPS];
	unsigned slot, n = 0, i, q, hosttype, devtype, far_cr = OBCM_PCIE_CR_T0;
	int rc;

	if (!t || !id || kind < OBCM_TUN_PCIE || kind > OBCM_TUN_DP)
		return TB_ERR_INVAL;
	e = t->e;
	if (dev_router == 0 || dev_router >= e->nrt || !e->rt[dev_router].used)
		return OBCM_TUN_ERR_TOPO;
	hosttype = kind == OBCM_TUN_PCIE ? OBCM_ADP_PCIE_DOWN : kind == OBCM_TUN_USB3 ? OBCM_ADP_USB3_DOWN : OBCM_ADP_DP_IN;
	devtype = kind == OBCM_TUN_PCIE ? OBCM_ADP_PCIE_UP : kind == OBCM_TUN_USB3 ? OBCM_ADP_USB3_UP : OBCM_ADP_DP_OUT;
	if (src_router >= e->nrt || !e->rt[src_router].used || src_router == dev_router ||
	    !adp_ok(&e->rt[src_router], host_adp, hosttype) || !adp_ok(&e->rt[dev_router], dev_adp, devtype))
		return OBCM_TUN_ERR_TOPO;
	/* chain device router -> source router through the parent links */
	for (q = dev_router; ; q = e->rt[q].parent) {
		if (n >= OBCM_PATH_MAX_HOPS || !e->rt[q].used)
			return OBCM_TUN_ERR_TOPO;
		tmp[n++] = (uint8_t)q;
		if (q == src_router)
			break;
		if (q == 0)
			return OBCM_TUN_ERR_TOPO;       /* src_router is not an ancestor */
	}
	for (i = 0; i < n; i++)
		chain[i] = tmp[n - 1 - i];
	for (slot = 0; slot < OBCM_TUN_MAX && t->tun[slot].used; slot++)
		;
	if (slot == OBCM_TUN_MAX)
		return OBCM_TUN_ERR_FULL;
	/* one end adapter carries one tunnel (a single in HopID per direction, ranges are single values) */
	for (i = 0; i < OBCM_TUN_MAX; i++)
		if (t->tun[i].used && ((t->tun[i].dev_router == dev_router && t->tun[i].dev_adp == dev_adp) ||
				       (t->tun[i].src_router == src_router && t->tun[i].host_adp == host_adp)))
			return OBCM_TUN_ERR_TOPO;

	/* op 0x33 once per device router on the path (credit override input); the host router is not asked */
	for (i = 0; i < n; i++) {
		if (e->rt[chain[i]].is_host)
			continue;
		if (!t->alloc[chain[i]].tried) {
			rc = obcm_tun_negotiate(t, chain[i]);
			if (rc)
				return rc;
		}
	}
	if (kind == OBCM_TUN_PCIE) {
		unsigned bw;

		rc = link_bandwidth(t, dev_router, &bw);
		if (rc)
			return rc;
		far_cr = bw ? obcm_tun_far_credits(bw) : OBCM_PCIE_CR_T0;   /* 7 also when the lookup fails (PROVEN) */
	}

	tn = &t->tun[slot];
	memset(tn, 0, sizeof(*tn));
	tn->kind = (uint8_t)kind;
	tn->src_router = (uint8_t)src_router;
	tn->dev_router = (uint8_t)dev_router;
	tn->host_adp = (uint8_t)host_adp;
	tn->dev_adp = (uint8_t)dev_adp;
	for (i = 0; i < OBCM_TUN_PATHS && kind_paths[kind][i]; i++) {
		rc = plan_path(t, tn, slot + 1u, &tn->path[i], kind_paths[kind][i], chain, n, far_cr);
		if (rc)
			goto fail;
		tn->npaths = (uint8_t)(i + 1);
	}
	tn->used = 1;
	for (i = 0; i < tn->npaths; i++) {
		rc = activate_path(t, &tn->path[i]);
		if (rc) {
			unsigned j;

			t->last_error = rc;
			for (j = i + 1; j-- > 0;)
				teardown_path(t, &tn->path[j], 1);
			goto fail;
		}
	}
	if (kind == OBCM_TUN_DP) {
		tn->dp_video_hop = tn->path[0].hop[0].in_hop;
		tn->dp_aux_tx_hop = tn->path[1].hop[0].in_hop;
		tn->dp_aux_rx_hop = tn->path[2].hop[tn->path[2].nhops - 1].out_hop;
	}
	tn->active = 1;
	*id = slot;
	return TB_OK;
fail:
	release_owner(t, slot + 1u);
	memset(tn, 0, sizeof(*tn));
	t->last_error = rc;
	return rc;
}

int obcm_tun_close(struct obcm_tun *t, unsigned id)
{
	struct obcm_tunnel *tn = obcm_tun_get(t, id);
	unsigned i;
	int rc, first = TB_OK;

	if (!tn)
		return TB_ERR_INVAL;
	for (i = tn->npaths; i-- > 0;) {
		rc = teardown_path(t, &tn->path[i], 0);
		if (rc && !first)
			first = rc;
	}
	release_owner(t, id + 1u);
	memset(tn, 0, sizeof(*tn));
	return first;
}

unsigned obcm_tun_router_lost(struct obcm_tun *t, unsigned router)
{
	unsigned id, cnt = 0, i, k;

	if (!t)
		return 0;
	for (id = 0; id < OBCM_TUN_MAX; id++) {
		struct obcm_tunnel *tn = &t->tun[id];
		int hit = 0;

		if (!tn->used)
			continue;
		for (i = 0; i < tn->npaths && !hit; i++)
			for (k = 0; k < tn->path[i].nhops; k++) {
				unsigned r = tn->path[i].hop[k].router;

				if (r == router || !t->e->rt[r].used) {
					hit = 1;
					break;
				}
			}
		if (!hit)
			continue;
		for (i = tn->npaths; i-- > 0;)
			teardown_path(t, &tn->path[i], 1);
		release_owner(t, id + 1u);
		memset(tn, 0, sizeof(*tn));
		cnt++;
	}
	return cnt;
}
