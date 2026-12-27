/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obcm_event.c: see obcm_event.h. Derived from the observed behaviour of the reference system (macOS). */
#include <string.h>
#include "obcm_event.h"

#define LOG(ev, ...) do { const struct tb_ops *o_ = (ev)->e->cfg->ops; if (o_->log) o_->log(o_->ctx, 3, __VA_ARGS__); } while (0)

enum { K_PLUG = 1, K_UNPLUG = 2, K_NOTIFY_DIS = 3 };

static int rd(struct obcm_ev *ev, uint64_t route, unsigned space, unsigned adp, unsigned off, uint32_t *v)
{
	return obcm_cfg_read(ev->e->cfg, route, (uint8_t)space, (uint8_t)adp, (uint16_t)off, 1, v);
}

static int wr(struct obcm_ev *ev, uint64_t route, unsigned space, unsigned adp, unsigned off, uint32_t v)
{
	return obcm_cfg_write(ev->e->cfg, route, (uint8_t)space, (uint8_t)adp, (uint16_t)off, 1, &v);
}

static int is_lane(const struct obcm_adapter *a)
{
	return a->present && (a->type & OBCM_ADP_TYPE_MASK) == OBCM_ADP_LANE;
}

struct obcm_ev *obcm_ev_create(struct obcm_enum *e, struct obcm_tun *t, const struct obcm_ev_hooks *hooks,
			       const struct obcm_ev_opts *opt)
{
	const struct tb_ops *ops;
	struct obcm_ev *ev;

	if (!e || !e->cfg || !e->cfg->ops || !e->cfg->ops->alloc)
		return NULL;
	ops = e->cfg->ops;
	ev = ops->alloc(ops->ctx, sizeof(*ev));
	if (!ev)
		return NULL;
	memset(ev, 0, sizeof(*ev));
	ev->e = e;
	ev->t = t;
	if (hooks)
		ev->hk = *hooks;
	if (opt)
		ev->opt = *opt;
	if (!ev->opt.stuck_budget)
		ev->opt.stuck_budget = OBCM_STUCK_BUDGET_DEFAULT;
	return ev;
}

void obcm_ev_destroy(struct obcm_ev *ev)
{
	const struct tb_ops *ops;

	if (!ev)
		return;
	ops = ev->e->cfg->ops;
	ops->free(ops->ctx, ev);
}

/* ---- queue with the storm rules ---- */

static void q_remove(struct obcm_ev *ev, unsigned i)
{
	memmove(&ev->q[i], &ev->q[i + 1], (ev->qn - i - 1u) * sizeof(ev->q[0]));
	ev->qn--;
}

static int q_append(struct obcm_ev *ev, uint64_t route, unsigned adapter, unsigned kind)
{
	if (ev->qn >= OBCM_EV_QUEUE) {
		ev->overflowed = 1;
		ev->st.overflow++;
		return 0;
	}
	ev->q[ev->qn].route = route;
	ev->q[ev->qn].adapter = (uint8_t)adapter;
	ev->q[ev->qn].kind = (uint8_t)kind;
	ev->qn++;
	ev->st.posted++;
	return 1;
}

/* Storm rules (our design, INFERRED to be safe: an unplug makes the CM re-read the port from scratch, so whatever
 * happened to that port before it does not matter; a plug scans the port as it is now):
 *   unplug: every pending event of the port is dropped, then [unplug] is queued;
 *   plug:   merged into a pending plug that is the port's last event; otherwise queued after the unplug. */
static int post_item(struct obcm_ev *ev, uint64_t route, unsigned adapter, unsigned kind)
{
	unsigned i;
	int last = -1;

	if (ev->going_away || ev->down) {
		ev->st.ignored++;
		return 0;
	}
	if (kind != K_NOTIFY_DIS) {
		for (i = 0; i < ev->qn; i++)
			if (ev->q[i].kind != K_NOTIFY_DIS && ev->q[i].route == route && ev->q[i].adapter == adapter)
				last = (int)i;
		if (kind == K_PLUG && last >= 0 && ev->q[last].kind == K_PLUG) {
			ev->st.coalesced++;
			return 0;
		}
		if (kind == K_UNPLUG) {
			for (i = 0; i < ev->qn;) {
				if (ev->q[i].kind != K_NOTIFY_DIS && ev->q[i].route == route && ev->q[i].adapter == adapter) {
					q_remove(ev, i);
					ev->st.coalesced++;
				} else {
					i++;
				}
			}
		}
	}
	if (!q_append(ev, route, adapter, kind))
		return 0;
	return ev->running ? 0 : 1;
}

int obcm_ev_post(struct obcm_ev *ev, uint64_t route, unsigned adapter, int unplug)
{
	if (!ev)
		return TB_ERR_INVAL;
	return post_item(ev, route, adapter, unplug ? K_UNPLUG : K_PLUG);
}

int obcm_ev_frame(struct obcm_ev *ev, const uint8_t *buf, size_t len, uint8_t pdf)
{
	if (!ev || !buf)
		return TB_ERR_INVAL;
	if (pdf == OBCM_PDF_PLUG_EVENT) {
		struct obcm_plug p;
		int rc = obcm_decode_plug(buf, len, &p);

		if (rc)
			return rc;
		/* a router sets the CM bit (route bit 63) in the frames it sends to the CM (HW tb5-w6a-7: plug events carry it); the model's
		 * routes never do */
		return post_item(ev, p.route & ~OBCM_ROUTE_CM, p.adapter, p.unplug ? K_UNPLUG : K_PLUG);
	}
	if (pdf == OBCM_PDF_NOTIFICATION) {
		struct obcm_notif n;
		int rc = obcm_decode_notif(buf, len, &n);

		if (rc)
			return rc;
		if (n.event_code == OBCM_NOTIF_PLUG_EVENT_DIS)
			return post_item(ev, n.route & ~OBCM_ROUTE_CM, n.adapter, K_NOTIFY_DIS);
		ev->st.notif_other++;   /* 0x26 and the rest: log only */
		return 0;
	}
	return 0;
}

unsigned obcm_ev_pending(const struct obcm_ev *ev)
{
	return ev ? ev->qn : 0;
}

/* ---- power-down and drop helpers ---- */

static void drop_all_clients(struct obcm_ev *ev);

static int request_power_down(struct obcm_ev *ev, unsigned reason)
{
	int rc = TB_ERR_INVAL;

	if (ev->opt.no_powerdown)
		return TB_ERR_INVAL;
	if (ev->hk.power_down)
		rc = ev->hk.power_down(ev->hk.ctx, reason);
	if (rc) {
		ev->st.powerdown_failed++;
		LOG(ev, "obcm_event: power-down reason %u not taken (%d)", reason, rc);
		return rc;
	}
	ev->st.powerdowns++;
	/* From here the platform turns the domain off: nothing below the host router can be reached. */
	drop_all_clients(ev);
	ev->down = 1;
	ev->qn = 0;
	return TB_OK;
}

/* Apply one unplug of (router r, lane adapter a) to the model and the tunnels. */
static void apply_unplug(struct obcm_ev *ev, struct obcm_router *r, unsigned a)
{
	struct obcm_adapter *ad = &r->ad[a];
	unsigned child = ad->child;

	if (child && (r->is_host || a != r->upstream)) {
		ev->st.invalidated++;
		if (ev->hk.invalidate)
			ev->hk.invalidate(ev->hk.ctx, r->route, a);
	}
	(void)obcm_enum_plug(ev->e, r->route, (uint8_t)a, 1);
	if (child && ev->t)
		ev->st.tunnels_lost += obcm_tun_router_lost(ev->t, child - 1u);
}

static void drop_all_clients(struct obcm_ev *ev)
{
	struct obcm_enum *e = ev->e;
	unsigned i, a;

	for (i = 0; i < OBCM_ENUM_MAX_ROUTERS; i++) {
		struct obcm_router *r = &e->rt[i];

		if (!r->used || !r->is_host)
			continue;
		for (a = 1; a < OBCM_ENUM_MAX_ADAPTERS; a++)
			if (r->ad[a].child)
				apply_unplug(ev, r, a);
	}
}

/* ---- stuck link ---- */

static int dpr(struct obcm_ev *ev, struct obcm_router *r, unsigned a)
{
	const struct tb_ops *ops = ev->e->cfg->ops;
	unsigned off = r->ad[a].cap_usb4 + OBCM_PORTCAP_CS19;
	uint32_t v;
	int rc = rd(ev, r->route, OBCM_SPACE_ADAPTER, a, off, &v);

	if (rc)
		return rc;
	rc = wr(ev, r->route, OBCM_SPACE_ADAPTER, a, off, v | OBCM_PORT_CS19_DPR);
	if (rc)
		return rc;
	if (ops->delay_us)
		ops->delay_us(ops->ctx, ev->opt.dpr_hold_us ? ev->opt.dpr_hold_us : OBCM_DPR_HOLD_US);
	return wr(ev, r->route, OBCM_SPACE_ADAPTER, a, off, v & ~OBCM_PORT_CS19_DPR);
}

static int stuck_router(struct obcm_ev *ev, struct obcm_router *r, unsigned a)
{
	unsigned ri = (unsigned)(r - ev->e->rt);
	int rc;

	if (!r->is_host && r->v2) {
		/* No per-port reset is known for an OS2 device router, and a power-down of the domain would end every working tunnel (the picture of
		 * a display) for one empty port behind it. The port stays without a child; its next plug event scans it again. */
		ev->st.stuck_giveup++;
		LOG(ev, "obcm_event: port %u of route 0x%llx has no link after a plug event, left alone", a, (unsigned long long)r->route);
		return TB_ERR_TIMEOUT;
	}
	if (ev->stuck[ri][a] >= ev->opt.stuck_budget) {
		ev->st.stuck_giveup++;
		LOG(ev, "obcm_event: port %u of route 0x%llx stays stuck, giving up", a, (unsigned long long)r->route);
		return TB_ERR_TIMEOUT;
	}
	ev->stuck[ri][a]++;
	if (r->is_host)
		return request_power_down(ev, OBCM_PD_RESET_CHILD);   /* OS2: no per-port reset */
	if (!r->ad[a].cap_usb4)
		return TB_ERR_INVAL;
	rc = dpr(ev, r, a);
	if (!rc)
		ev->st.dprs++;
	return rc;
}

int obcm_ev_link_stuck(struct obcm_ev *ev, uint64_t route, unsigned adapter)
{
	struct obcm_router *r;

	if (!ev)
		return TB_ERR_INVAL;
	r = obcm_enum_find(ev->e, route);
	if (!r || adapter == 0 || adapter >= OBCM_ENUM_MAX_ADAPTERS || adapter > r->max_adapter || !is_lane(&r->ad[adapter]))
		return TB_ERR_INVAL;
	return stuck_router(ev, r, adapter);
}

/* ---- one event ---- */

static void process_plug(struct obcm_ev *ev, uint64_t route, unsigned a, int unplug)
{
	struct obcm_router *r = obcm_enum_find(ev->e, route);
	unsigned ri;

	if (ev->hk.dp_out && r && a && a < OBCM_ENUM_MAX_ADAPTERS && a <= r->max_adapter && r->ad[a].present &&
	    (r->ad[a].type & OBCM_ADP_TYPE_MASK) == OBCM_ADP_DP_OUT) {
		ev->hk.dp_out(ev->hk.ctx, route, a, unplug);
		return;
	}
	if (!r || a == 0 || a >= OBCM_ENUM_MAX_ADAPTERS || a > r->max_adapter || !is_lane(&r->ad[a])) {
		ev->st.stale++;
		return;
	}
	ri = (unsigned)(r - ev->e->rt);
	if (unplug) {
		int primary_host = r->is_host && r->ad[a].lane == 1;

		apply_unplug(ev, r, a);
		ev->stuck[ri][a] = 0;
		if (primary_host)
			(void)request_power_down(ev, OBCM_PD_HOST_PRIMARY_UNPLUG);
	} else {
		(void)obcm_enum_plug(ev->e, route, (uint8_t)a, 0);
		if (r->ad[a].child) {
			ev->stuck[ri][a] = 0;
		} else if (!r->ad[a].link_up && r->ad[a].lane == 1 && !r->ad[a].disabled &&
			   (r->is_host || a != r->upstream)) {
			(void)stuck_router(ev, r, a);   /* plugged but never trained */
		}
	}
	if (ev->hk.topology)
		ev->hk.topology(ev->hk.ctx, route, a, unplug);
	if (ev->hk.plug_ack) {
		ev->st.acks++;
		ev->hk.plug_ack(ev->hk.ctx, route, a, unplug);
	}
}

static void process_notify(struct obcm_ev *ev, uint64_t route)
{
	struct obcm_router *r = obcm_enum_find(ev->e, route);

	if (!r) {
		ev->st.stale++;
		return;
	}
	if (r->is_host)
		(void)request_power_down(ev, OBCM_PD_NOTIFY_PLUG_DISABLED);
	else
		LOG(ev, "obcm_event: plug events disabled on route 0x%llx (log only)", (unsigned long long)route);
}

/* Full rescan: every tunnel is closed, the model is rebuilt. */
static int rescan_all(struct obcm_ev *ev)
{
	unsigned id;

	if (ev->t)
		for (id = 0; id < OBCM_TUN_MAX; id++)
			if (obcm_tun_get(ev->t, id)) {
				(void)obcm_tun_close(ev->t, id);
				ev->st.tunnels_lost++;
			}
	if (!ev->opt.hs)
		return TB_ERR_INVAL;
	ev->st.rescans++;
	memset(ev->stuck, 0, sizeof(ev->stuck));
	return obcm_enum_run(ev->e, ev->opt.hs);
}

int obcm_ev_run(struct obcm_ev *ev)
{
	unsigned n = 0;

	if (!ev)
		return TB_ERR_INVAL;
	if (ev->running)
		return 0;       /* a hook called us: the outer run drains what it posted */
	if (ev->going_away || ev->down) {
		ev->st.ignored += ev->qn;
		ev->qn = 0;
		return 0;
	}
	if (ev->held || ev->asleep)
		return 0;
	ev->running = 1;
	while (n < OBCM_EV_BATCH && !ev->down && !ev->going_away && !ev->held && !ev->asleep) {
		struct obcm_ev_item it;

		if (ev->overflowed) {
			ev->overflowed = 0;
			ev->qn = 0;
			(void)rescan_all(ev);   /* events were lost: the model is rebuilt from the fabric */
			n++;
			continue;
		}
		if (!ev->qn)
			break;
		it = ev->q[0];
		q_remove(ev, 0);
		if (it.kind == K_NOTIFY_DIS)
			process_notify(ev, it.route);
		else
			process_plug(ev, it.route, it.adapter, it.kind == K_UNPLUG);
		ev->st.processed++;
		n++;
	}
	ev->running = 0;
	return (int)n;
}

void obcm_ev_hold(struct obcm_ev *ev, int on)
{
	if (ev)
		ev->held = on ? 1 : 0;
}

void obcm_ev_going_away(struct obcm_ev *ev)
{
	if (!ev)
		return;
	ev->going_away = 1;
	ev->qn = 0;
}

/* ---- sleep / wake ---- */

static unsigned max_depth(const struct obcm_enum *e)
{
	unsigned i, d = 0;

	for (i = 0; i < OBCM_ENUM_MAX_ROUTERS; i++)
		if (e->rt[i].used && e->rt[i].depth > d)
			d = e->rt[i].depth;
	return d;
}

static int wake_enables(struct obcm_ev *ev, struct obcm_router *r)
{
	unsigned a;
	uint32_t v;
	int rc, first = TB_OK;

	for (a = 1; a <= r->max_adapter && a < OBCM_ENUM_MAX_ADAPTERS; a++) {
		struct obcm_adapter *ad = &r->ad[a];
		unsigned off;
		uint32_t want;

		if (!is_lane(ad) || !ad->link_up || !ad->cap_usb4)
			continue;
		off = ad->cap_usb4 + OBCM_PORTCAP_CS19;
		rc = rd(ev, r->route, OBCM_SPACE_ADAPTER, a, off, &v);
		if (!rc) {
			want = (v & OBCM_PORT_CS19_PID) ? OBCM_PORT_CS19_WAKE_NO_B19 : OBCM_PORT_CS19_WAKE_ALL;
			if (((v & ~OBCM_PORT_CS19_WAKE_MASK) | want) != v)
				rc = wr(ev, r->route, OBCM_SPACE_ADAPTER, a, off, (v & ~OBCM_PORT_CS19_WAKE_MASK) | want);
		}
		if (rc && !first)
			first = rc;
	}
	rc = rd(ev, r->route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_5, &v);
	if (!rc && ((v | OBCM_CS5_WAKE_MASK) != v))
		rc = wr(ev, r->route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_5, v | OBCM_CS5_WAKE_MASK);
	if (rc && !first)
		first = rc;
	return first;
}

static int enter_sleep(struct obcm_ev *ev, struct obcm_router *r)
{
	const struct tb_ops *ops = ev->e->cfg->ops;
	uint32_t v, tries = ev->opt.slpr_tries ? ev->opt.slpr_tries : OBCM_SLPR_POLL_TRIES;
	uint32_t us = ev->opt.slpr_interval_us ? ev->opt.slpr_interval_us : OBCM_SLPR_POLL_INTERVAL_US;
	int rc = rd(ev, r->route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_5, &v);

	if (rc)
		return rc;
	rc = wr(ev, r->route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_5, v | OBCM_CS5_SLP);
	if (rc)
		return rc;
	while (tries--) {
		rc = rd(ev, r->route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_6, &v);
		if (rc)
			return rc;
		if (v & OBCM_CS6_SLPR)
			return TB_OK;
		if (tries && ops->delay_us)
			ops->delay_us(ops->ctx, us);
	}
	return TB_ERR_TIMEOUT;
}

int obcm_ev_sleep(struct obcm_ev *ev)
{
	struct obcm_enum *e;
	unsigned i, d, top;
	int rc, first = TB_OK;

	if (!ev)
		return TB_ERR_INVAL;
	if (ev->asleep)
		return TB_OK;
	(void)obcm_ev_run(ev);              /* settle what is already queued */
	e = ev->e;
	if (ev->hk.clients_sleep)
		ev->hk.clients_sleep(ev->hk.ctx);
	top = max_depth(e);
	for (i = 0; i < OBCM_ENUM_MAX_ROUTERS; i++) {
		if (!e->rt[i].used || (e->rt[i].is_host && !ev->opt.sleep_host))
			continue;
		rc = wake_enables(ev, &e->rt[i]);
		if (rc && !first)
			first = rc;
	}
	for (d = top + 1u; d-- > 0;)       /* deepest first: INFERRED, a child sleeps before its parent link goes quiet */
		for (i = 0; i < OBCM_ENUM_MAX_ROUTERS; i++) {
			if (!e->rt[i].used || e->rt[i].depth != d || (e->rt[i].is_host && !ev->opt.sleep_host))
				continue;
			rc = enter_sleep(ev, &e->rt[i]);
			if (rc && !first)
				first = rc;
		}
	ev->asleep = 1;
	return first;
}

int obcm_ev_wake(struct obcm_ev *ev)
{
	struct obcm_enum *e;
	unsigned d, i, a;
	uint32_t v;

	if (!ev)
		return TB_ERR_INVAL;
	if (!ev->asleep)
		return TB_OK;
	ev->asleep = 0;
	e = ev->e;
	if (ev->hk.clients_wake)
		ev->hk.clients_wake(ev->hk.ctx);
	for (d = 0; d <= OBCM_ROUTE_MAX_DEPTH; d++)    /* top down: a dead parent link removes the children without reads */
		for (i = 0; i < OBCM_ENUM_MAX_ROUTERS; i++) {
			struct obcm_router *r = &e->rt[i];

			if (!r->used || r->depth != d)
				continue;
			for (a = 1; a <= r->max_adapter && a < OBCM_ENUM_MAX_ADAPTERS; a++) {
				struct obcm_adapter *ad = &r->ad[a];
				int rc;

				if (!ad->child || !ad->cap_lane)
					continue;
				rc = rd(ev, r->route, OBCM_SPACE_ADAPTER, a, ad->cap_lane + OBCM_LANE_CS_1, &v);
				if (rc || ((v >> OBCM_LANE1_STATE_SHIFT) & OBCM_LANE1_STATE_MASK) == 0) {
					apply_unplug(ev, r, a);   /* the model is changed here; the hooks are told by the queue below */
					(void)post_item(ev, r->route, a, K_UNPLUG);
					ev->st.coalesced += 0;
				}
			}
		}
	return obcm_ev_run(ev);
}

int obcm_ev_domain_up(struct obcm_ev *ev)
{
	if (!ev)
		return TB_ERR_INVAL;
	ev->down = 0;
	ev->qn = 0;
	ev->overflowed = 0;
	return rescan_all(ev);
}
