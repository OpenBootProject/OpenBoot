/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_ev: see obtb_ev.h. */
#include <string.h>
#include "obtb_ev.h"
#include "hpm_decode.h"

#define LOG(m, ...) (m)->io->log((m)->io->ctx, __VA_ARGS__)

enum obtb_ev_cable obtb_ev_cable_of(uint32_t raw)
{
	uint32_t n = hpm_data_status_normalise(raw, 0);

	if (!hpm_plug_orientation(n))
		return OBTB_EV_CABLE_NONE;
	if (hpm_cio_present(n))
		return OBTB_EV_CABLE_CIO;
	return (n & HPM_N_USB3) && !(n & HPM_N_UFP) ? OBTB_EV_CABLE_USB3 : OBTB_EV_CABLE_OTHER;
}

const char *obtb_ev_state_name(enum obtb_ev_state s)
{
	static const char *const n[] = {"off", "wait-cable", "bringup", "up", "teardown", "failed", "teardown-blocked",
		"usb3-settle", "usb3-bringup", "usb3", "usb3-teardown"};

	return (unsigned)s < sizeof n / sizeof n[0] ? n[s] : "?";
}

const char *obtb_ev_cable_name(enum obtb_ev_cable c)
{
	return c == OBTB_EV_CABLE_CIO ? "cio" : c == OBTB_EV_CABLE_USB3 ? "usb3" : c == OBTB_EV_CABLE_OTHER ? "not-cio" : "none";
}

static enum obtb_ev_act go_bringup(struct obtb_ev_sm *sm)
{
	sm->st = OBTB_EV_BRINGUP;
	sm->n_bringup++;
	return OBTB_EV_ACT_BRINGUP;
}

static enum obtb_ev_act go_teardown(struct obtb_ev_sm *sm, int cable_gone)
{
	sm->st = OBTB_EV_TEARDOWN;
	sm->cable_gone = cable_gone ? 1u : 0u;
	sm->n_teardown++;
	return OBTB_EV_ACT_TEARDOWN;
}

/* nothing of this driver is on the port: what the newest word asks for */
static enum obtb_ev_act go_idle(struct obtb_ev_sm *sm)
{
	if (sm->cable == OBTB_EV_CABLE_CIO)
		return go_bringup(sm);
	sm->st = OBTB_EV_WAIT_CABLE;
	if (sm->cable == OBTB_EV_CABLE_USB3) {
		sm->st = OBTB_EV_USB_SETTLE;
		sm->n_settle++;
	}
	return OBTB_EV_ACT_NONE;
}

enum obtb_ev_act obtb_ev_start(struct obtb_ev_sm *sm, int have_word, uint32_t raw)
{
	memset(sm, 0, sizeof *sm);
	sm->retries = OBTB_EV_RETRIES;
	sm->word = raw;
	sm->cable = have_word ? obtb_ev_cable_of(raw) : OBTB_EV_CABLE_NONE;
	return go_idle(sm);
}

enum obtb_ev_act obtb_ev_hpm(struct obtb_ev_sm *sm, uint32_t raw)
{
	return obtb_ev_hpm_plug(sm, raw, 0);
}

enum obtb_ev_act obtb_ev_hpm_plug(struct obtb_ev_sm *sm, uint32_t raw, unsigned plugs)
{
	enum obtb_ev_cable c = obtb_ev_cable_of(raw);
	uint32_t was = sm->word;

	sm->n_hpm++;
	sm->word = raw;
	sm->cable = c;
	sm->retries = OBTB_EV_RETRIES; /* a new cable state: the retry budget comes back */
	if (c != OBTB_EV_CABLE_CIO)
		sm->n_other += c == OBTB_EV_CABLE_OTHER;
	switch (sm->st) {
	case OBTB_EV_FAILED:
		if (c != OBTB_EV_CABLE_CIO && c != OBTB_EV_CABLE_USB3)
			return OBTB_EV_ACT_NONE;
		return go_idle(sm);
	case OBTB_EV_WAIT_CABLE:
	case OBTB_EV_USB_SETTLE:
		return go_idle(sm);
	case OBTB_EV_USB:
		/* the same rule for the first event as in UP; a plug turned over needs the other lane pair, with or without a plug bit */
		if (c == OBTB_EV_CABLE_USB3 && !(plugs && sm->n_hpm > 1) && !((was ^ raw) & HPM_R_FLIPPED)) {
			sm->n_ignored++; /* a data status change of the same cable (HPD of a display beside it) */
			return OBTB_EV_ACT_NONE;
		}
		sm->st = OBTB_EV_USB_TEARDOWN;
		return OBTB_EV_ACT_USB_DOWN;
	case OBTB_EV_UP:
		if (c == OBTB_EV_CABLE_CIO && plugs && sm->n_hpm > 1) {
			sm->n_moved++;
			return go_teardown(sm, 0); /* teardown_done brings it up again: the word says CIO, the budget is fresh */
		}
		if (c == OBTB_EV_CABLE_CIO) {
			sm->n_ignored++; /* still a CIO partner (a data status change of the same cable): the ring-0 events carry the topology */
			return OBTB_EV_ACT_NONE;
		}
		return go_teardown(sm, 1);
	case OBTB_EV_BLOCKED:
		/* the cable went and came back (CIO) or is gone: either way the old state goes first; a CIO word brings the port up after it */
		return go_teardown(sm, c != OBTB_EV_CABLE_CIO);
	default:
		/* BRINGUP / TEARDOWN run on the worker itself, so an event cannot arrive in them; OFF ignores everything. The word is kept:
		 * teardown_done looks at it. */
		sm->n_ignored++;
		return OBTB_EV_ACT_NONE;
	}
}

enum obtb_ev_act obtb_ev_power_down(struct obtb_ev_sm *sm, unsigned reason)
{
	(void)reason;
	sm->n_pd++;
	if (sm->st == OBTB_EV_BLOCKED)
		return go_teardown(sm, (int)sm->cable_gone);
	if (sm->st != OBTB_EV_UP) {
		sm->n_ignored++;
		return OBTB_EV_ACT_NONE;
	}
	return go_teardown(sm, 0);
}

enum obtb_ev_act obtb_ev_bringup_done(struct obtb_ev_sm *sm, int ok)
{
	if (sm->st != OBTB_EV_BRINGUP)
		return OBTB_EV_ACT_NONE;
	if (ok) {
		sm->st = OBTB_EV_UP;
		sm->n_up++;
		sm->retries = OBTB_EV_RETRIES;
	} else {
		sm->st = OBTB_EV_FAILED; /* waits for the next HPM event (the bring-up undid itself) */
		sm->n_fail++;
	}
	return OBTB_EV_ACT_NONE;
}

enum obtb_ev_act obtb_ev_teardown_done(struct obtb_ev_sm *sm)
{
	if (sm->st != OBTB_EV_TEARDOWN)
		return OBTB_EV_ACT_NONE;
	if (sm->cable != OBTB_EV_CABLE_CIO)
		return go_idle(sm);
	sm->st = OBTB_EV_WAIT_CABLE;
	if (!sm->cable_gone && sm->retries) {
		sm->retries--; /* the link went down under a cable the port controller still reports: one more bring-up */
		return go_bringup(sm);
	}
	return OBTB_EV_ACT_NONE;
}

enum obtb_ev_act obtb_ev_settled(struct obtb_ev_sm *sm)
{
	if (sm->st != OBTB_EV_USB_SETTLE)
		return OBTB_EV_ACT_NONE;
	sm->st = OBTB_EV_USB_BRINGUP;
	return OBTB_EV_ACT_USB_UP;
}

enum obtb_ev_act obtb_ev_usb_up_done(struct obtb_ev_sm *sm, int ok)
{
	if (sm->st != OBTB_EV_USB_BRINGUP)
		return OBTB_EV_ACT_NONE;
	sm->st = ok ? OBTB_EV_USB : OBTB_EV_FAILED;
	if (ok)
		sm->n_usb_up++;
	else
		sm->n_fail++;
	return OBTB_EV_ACT_NONE;
}

enum obtb_ev_act obtb_ev_usb_down_done(struct obtb_ev_sm *sm)
{
	return sm->st == OBTB_EV_USB_TEARDOWN ? go_idle(sm) : OBTB_EV_ACT_NONE;
}

enum obtb_ev_act obtb_ev_teardown_blocked(struct obtb_ev_sm *sm)
{
	if (sm->st != OBTB_EV_TEARDOWN)
		return OBTB_EV_ACT_NONE;
	sm->st = OBTB_EV_BLOCKED;
	sm->n_blocked++;
	return OBTB_EV_ACT_NONE;
}

enum obtb_ev_act obtb_ev_kick(struct obtb_ev_sm *sm)
{
	if (sm->st != OBTB_EV_BLOCKED)
		return OBTB_EV_ACT_NONE;
	sm->n_teardown++;
	sm->st = OBTB_EV_TEARDOWN; /* cable_gone kept: the cause of the first attempt */
	return OBTB_EV_ACT_TEARDOWN;
}

enum obtb_ev_act obtb_ev_stop(struct obtb_ev_sm *sm)
{
	enum obtb_ev_state was = sm->st;

	sm->st = OBTB_EV_OFF;
	if (was == OBTB_EV_USB)
		return OBTB_EV_ACT_USB_DOWN;
	return was == OBTB_EV_UP || was == OBTB_EV_BLOCKED ? OBTB_EV_ACT_TEARDOWN : OBTB_EV_ACT_NONE;
}

uint32_t obtb_ev_eject_wait(const struct obtb_ev_eject_io *io, uint64_t end_us, int *stopped)
{
	uint64_t next = io->again ? io->now_us(io->ctx) + OBTB_EV_EJECT_AGAIN_FIRST_US : UINT64_MAX;
	uint32_t v;

	*stopped = 0;
	while ((v = io->revealed(io->ctx)) != 0 && io->armed) {
		uint64_t now = io->now_us(io->ctx);
		enum obtb_ev_wake w;

		if (now >= end_us)
			break;
		if (now >= next) {
			io->again(io->ctx);
			next = now + OBTB_EV_EJECT_AGAIN_US;
		}
		w = io->wait(io->ctx, (next < end_us ? next : end_us) - now);
		if (w == OBTB_EV_WAKE_STOP) {
			*stopped = 1;
			break;
		}
		if (w == OBTB_EV_WAKE_TIMEOUT && next >= end_us)
			break;
	}
	if (v != 0)
		v = io->revealed(io->ctx); /* the last look: the notification, the stop or the bound may have raced it */
	return v;
}

int obtb_ev_settle(struct obtb_ev_topo *t)
{
	int n;

	if (!t->pd_reason)
		return 0;
	n = t->need_tunnels || t->need_dp_scan || t->pci_changed;
	t->need_tunnels = t->need_dp_scan = t->pci_changed = 0;
	return n;
}

/* ---- hooks ---- */

static void h_invalidate(void *ctx, uint64_t route, unsigned adapter)
{
	struct obtb_ev_topo *t = (struct obtb_ev_topo *)ctx;
	struct obcm_router *r = obcm_enum_find(t->e, route);
	unsigned child, n = 0;

	t->n_inval++;
	if (!r || adapter >= OBCM_ENUM_MAX_ADAPTERS || !r->ad[adapter].child)
		return;
	child = (unsigned)r->ad[adapter].child - 1u;
	if (t->u3)
		n += obtb_u3_drop_below(t->m, t->e, t->u3, child);
	if (t->pcie) {
		unsigned k = obtb_pcie_drop_below(t->m, t->e, t->pcie, child);

		if (k)
			t->pci_changed = 1;
		n += k;
	}
	if (t->dp) {
		unsigned dd = 0;

		n += obtb_dp_drop_below(t->m, t->e, t->dp, child, &dd);
		t->dp_down |= dd;
	}
	t->n_lost += n;
	if (!(t->u3 && t->u3->enabled) && !(t->pcie && t->pcie->enabled))
		t->tunnels = 0; /* the first tunnels went too: the next plug builds them all */
	LOG(t->m, "obtb: ev: invalidate r%llx a%u -> r%llx: %u tunnel(s) forgotten", (unsigned long long)route, adapter,
	    (unsigned long long)t->e->rt[child].route, n);
}

static void h_topology(void *ctx, uint64_t route, unsigned adapter, int unplug)
{
	struct obtb_ev_topo *t = (struct obtb_ev_topo *)ctx;
	int a = 0, b = 0;

	if (unplug) {
		t->n_unplug++;
		LOG(t->m, "obtb: ev: unplug r%llx a%u applied (routers=%u)", (unsigned long long)route, adapter, t->e->nrt);
		return;
	}
	t->n_plug++;
	if (t->dp)
		t->need_dp_scan = 1; /* the worker scans for DP OUTs that show a sink (no HVC, no wait here) */
	if (!t->tunnels) {
		t->need_tunnels = 1; /* no first tunnels: the worker builds every tunnel after the run */
		LOG(t->m, "obtb: ev: plug r%llx a%u: no first tunnels, the worker builds them", (unsigned long long)route, adapter);
		return;
	}
	if (t->u3 && t->u3->enabled)
		a = obtb_u3_sync(t->m, t->e, t->u3);
	if (t->pcie && t->pcie->enabled)
		b = obtb_pcie_sync(t->m, t->e, t->pcie);
	if (b > 0)
		t->pci_changed = 1;
	t->n_added += (unsigned)(a > 0 ? a : 0) + (unsigned)(b > 0 ? b : 0);
	LOG(t->m, "obtb: ev: plug r%llx a%u: usb3 links +%d, pcie links +%d", (unsigned long long)route, adapter, a, b);
}

/* HPD of a DP OUT changed: a display that woke after the bring-up scan gets its tunnel now. A lost HPD tears nothing down (a sleeping panel drops it;
 * the router's own unplug ends the tunnel). */
static void h_dp_out(void *ctx, uint64_t route, unsigned adapter, int unplug)
{
	struct obtb_ev_topo *t = (struct obtb_ev_topo *)ctx;

	t->n_dp_out++;
	if (t->dp && !unplug)
		t->need_dp_scan = 1;
	LOG(t->m, "obtb: ev: dp-out r%llx a%u %s", (unsigned long long)route, adapter, unplug ? "hpd gone" : "hpd");
}

static int h_power_down(void *ctx, unsigned reason)
{
	struct obtb_ev_topo *t = (struct obtb_ev_topo *)ctx;

	t->n_pd++;
	t->pd_reason = reason ? reason : 1u;
	LOG(t->m, "obtb: ev: power-down request reason %u: the worker tears the port down", reason);
	return TB_OK;
}

static void h_plug_ack(void *ctx, uint64_t route, unsigned adapter, int unplug)
{
	struct obtb_ev_topo *t = (struct obtb_ev_topo *)ctx;

	(void)route;
	(void)adapter;
	(void)unplug;
	t->n_acks++; /* the transport already acknowledged the plug event without the CM bit (obtb_cm ack_plug, HW tb5-w6a-7) */
}

void obtb_ev_hooks(struct obcm_ev_hooks *hk, struct obtb_ev_topo *t)
{
	memset(hk, 0, sizeof *hk);
	hk->ctx = t;
	hk->invalidate = h_invalidate;
	hk->topology = h_topology;
	hk->dp_out = h_dp_out;
	hk->power_down = h_power_down;
	hk->plug_ack = h_plug_ack;
}
