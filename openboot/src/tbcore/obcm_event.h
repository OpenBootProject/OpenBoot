/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obcm_event.h: libobcm hot-plug, power-down, sleep and stuck-link handling.
 *
 * Sits on top of obcm_enum and obcm_tunnel. Turns plug / unplug packets and notifications into
 * model changes and tunnel teardown, requests a domain power-down where macOS does, puts the routers to sleep
 * and back, and recovers a downstream link that will not train.
 *
 * Evidence: observed behaviour of the reference system (macOS): the hot-plug step list and the completeness review
 * of its event handlers. Labels PROVEN / INFERRED / UNKNOWN.
 *
 * PERFORMANCE. Strictly event driven:
 *  - obcm_ev_post / obcm_ev_frame only append to a 16-entry queue (no I/O, no wait). The platform calls them
 *    from the ring-0 RX path and schedules obcm_ev_run on a work item when they return 1. An idle dock costs
 *    zero wake-ups: nothing in this module has a timer, a periodic scan or a poll outside one single step.
 *  - a storm of plug events on one port collapses to at most [unplug, plug] before any config I/O happens, so
 *    the bus work of a storm is the work of one replug.
 *  - the only waits are single bring-up / teardown steps, each bounded, each with the platform event that
 *    would replace it named: the 100 ms DPR hold (alternative event: none, a fixed hold time), the SLPR poll
 *    at sleep (alternative: none known). The platform delay must sleep, not spin.
 *  - the power-down request is the exit path: the platform turns the domain off (pmgr_ps) and later
 *    calls obcm_ev_domain_up when a cable needs it again.
 *  - memory: one context of about 2 KB (queue 16 x 16 bytes, stuck budgets 12 x 32 bytes), one allocation.
 *
 * Threading: the platform serialises post / frame / run / sleep / wake (one lock, one work item); run never
 * blocks the lock holder longer than one bounded step. A hook that posts new events during a run is fine: they
 * are queued and drained by the same run (a plug during a scan repeats the work, "rescan loop").
 * No globals. C99.
 */
#ifndef OBCM_EVENT_H
#define OBCM_EVENT_H

#include <stddef.h>
#include <stdint.h>
#include "obcm_enum.h"
#include "obcm_tunnel.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OBCM_EV_QUEUE 16u            /* our own sizing: two events (unplug, plug) for each of the ports of a TS5 */
#define OBCM_EV_BATCH 64u            /* events handled per run call before it returns with work pending (fairness) */

/* requestPowerDown reasons (PROVEN values and call sites, 
 * SwitchType7::handleNotifyEvent, SwitchType7::handlePlugEventPacket,
 * SwitchOS2::resetChild). Reason 1 and above 4 were not observed (UNKNOWN). */
enum obcm_pd_reason {
	OBCM_PD_NOTIFY_PLUG_DISABLED = 2,   /* notification 0xe from the host router */
	OBCM_PD_HOST_PRIMARY_UNPLUG = 3,    /* unplug of the host router's primary lane adapter */
	OBCM_PD_RESET_CHILD = 4             /* stuck downstream link of the host router */
};

/* Notification event code "plug event disabled" (LX name TB_CFG_ERROR_PLUG_EVENT_DIS) PROVEN. */
#define OBCM_NOTIF_PLUG_EVENT_DIS 0x0eu
/* Notification 0x26: macOS logs only, spec name UNKNOWN. Counted, never acted on. */
#define OBCM_NOTIF_UNKNOWN_26 0x26u

/* Sleep / wake enables (updateWakeEnables, lateSleepPhase3):
 * PORT_CS_19 bits 19:16 are the wake bits; mask 0xf0000 is written with 0xf0000, or 0x70000 when PORT_CS_19
 * bit 4 is already set; ROUTER_CS_5 mask 6 is set (wake on PCIe / USB3); then ROUTER_CS_5 bit 0 (SLP) and poll
 * ROUTER_CS_6 bit 0 (SLPR), 10000 polls x 0x14. The interval unit (microseconds here) is INFERRED. */
#define OBCM_PORT_CS19_WAKE_MASK 0xf0000u
#define OBCM_PORT_CS19_WAKE_ALL 0xf0000u
#define OBCM_PORT_CS19_WAKE_NO_B19 0x70000u
#define OBCM_CS5_WAKE_MASK 0x6u
#define OBCM_SLPR_POLL_TRIES 10000u
#define OBCM_SLPR_POLL_INTERVAL_US 20u
/* Downstream port reset: PORT_CS_19 bit 0 = 1, 100 ms, bit 0 = 0 (SwitchOS::resetChild,
 * PROVEN; the 100 ms is Apple's, not a spec value). */
#define OBCM_PORT_CS19_DPR (1u << 0)
#define OBCM_DPR_HOLD_US 100000u
/* Consecutive stuck-link recoveries tried on one port before giving up. OUR OWN GUARD (no macOS source): it keeps
 * a dead cable from looping through reset -> plug event -> reset. */
#define OBCM_STUCK_BUDGET_DEFAULT 2u

/* Optional platform hooks, all may be NULL. They run inside obcm_ev_run / sleep / wake. */
struct obcm_ev_hooks {
	void *ctx;
	/* Clients below (route, adapter) are invalidated before anything is torn down: macOS posts event
	 * 0x200000e "invalidate clients #n route port". The tunnel drivers stop using the paths. */
	void (*invalidate)(void *ctx, uint64_t route, unsigned adapter);
	/* After a plug / unplug event was applied to the model (macOS posts HPD events 0x2000001 and 0x200000c).
	 * This is where obtb creates tunnels for a new device. */
	void (*topology)(void *ctx, uint64_t route, unsigned adapter, int unplug);
	/* A plug / unplug event of a DP OUT adapter (its HPD changed; INFERRED from the USB4 specification, no captured frame). The model has no state
	 * for it and nothing is read or written; the platform looks for sinks again. NULL = counted as stale, as every other non-lane adapter. */
	void (*dp_out)(void *ctx, uint64_t route, unsigned adapter, int unplug);
	/* Domain power-down request (reason enum obcm_pd_reason). Returns TB_OK when the platform accepted it. The
	 * platform powers the TB domain off asynchronously and calls obcm_ev_domain_up later. */
	int (*power_down)(void *ctx, unsigned reason);
	/* HOT_PLUG_ACK: a config packet of type 7 carrying the port and an ack type, the field values
	 * and whether OS2 routers want it are UNKNOWN, so no frame is built here: the platform decides. */
	void (*plug_ack)(void *ctx, uint64_t route, unsigned adapter, int unplug);
	/* macOS Switch::lateSleep tells the tunnel drivers and XDomain links to sleep. */
	void (*clients_sleep)(void *ctx);
	void (*clients_wake)(void *ctx);
};

struct obcm_ev_opts {
	/* Static host data for a full rescan (queue overflow, domain up). NULL = those paths report TB_ERR_INVAL
	 * and the caller must run obcm_enum_run itself. The pointer must stay valid. */
	const struct obcm_host_static *hs;
	uint8_t no_powerdown;     /* macOS delegate flag (bit 2, owner UNKNOWN): never request a power-down */
	uint8_t stuck_budget;     /* 0 = OBCM_STUCK_BUDGET_DEFAULT */
	uint8_t sleep_host;       /* also write the host router's wake / sleep registers: UNKNOWN whether macOS does, default off */
	uint32_t dpr_hold_us;     /* 0 = OBCM_DPR_HOLD_US */
	uint32_t slpr_tries;      /* 0 = OBCM_SLPR_POLL_TRIES */
	uint32_t slpr_interval_us;/* 0 = OBCM_SLPR_POLL_INTERVAL_US */
};

struct obcm_ev_stats {
	unsigned posted;          /* events accepted by post / frame */
	unsigned coalesced;       /* events merged away by the storm rules */
	unsigned processed;       /* events applied by run */
	unsigned stale;           /* event for a router / adapter the model does not know (dropped, no ack) */
	unsigned ignored;         /* dropped while going away, or while the domain is down */
	unsigned overflow;        /* queue full: events lost, a full rescan follows */
	unsigned rescans;         /* full rescans (obcm_enum_run) */
	unsigned invalidated;     /* invalidate hook calls */
	unsigned tunnels_lost;    /* tunnels released because their router went away */
	unsigned powerdowns;      /* power-down requests accepted by the platform */
	unsigned powerdown_failed;/* requested, hook missing or refused */
	unsigned acks;
	unsigned dprs;           /* downstream port resets issued */
	unsigned stuck_giveup;   /* a port that stayed stuck after the whole budget */
	unsigned notif_other;    /* notifications other than 0xe (0x26 included) */
};

struct obcm_ev_item {
	uint64_t route;
	uint8_t adapter;
	uint8_t kind;             /* 1 plug, 2 unplug, 3 notification "plug event disabled" */
};

struct obcm_ev {
	struct obcm_enum *e;
	struct obcm_tun *t;       /* may be NULL (no tunnel layer) */
	struct obcm_ev_hooks hk;
	struct obcm_ev_opts opt;
	struct obcm_ev_item q[OBCM_EV_QUEUE];
	unsigned qn;
	uint8_t running;          /* inside obcm_ev_run */
	uint8_t going_away;       /* macOS flag (INFERRED meaning): plug events do nothing */
	uint8_t held;             /* the CM is resetting a router itself: events wait */
	uint8_t asleep;           /* events wait until wake (macOS defers while asleep, checkForCableStateChange) */
	uint8_t down;             /* a power-down was requested; events are dropped until obcm_ev_domain_up */
	uint8_t overflowed;
	uint8_t stuck[OBCM_ENUM_MAX_ROUTERS][OBCM_ENUM_MAX_ADAPTERS]; /* recoveries tried in a row per port */
	struct obcm_ev_stats st;
};

/* `t` may be NULL, `hooks` may be NULL. One allocation through the ops of e->cfg. */
struct obcm_ev *obcm_ev_create(struct obcm_enum *e, struct obcm_tun *t, const struct obcm_ev_hooks *hooks,
			       const struct obcm_ev_opts *opt);
void obcm_ev_destroy(struct obcm_ev *ev);

/* Queue one plug event (unplug != 0 = unplug). No I/O. Returns 1 when obcm_ev_run should be scheduled,
 * 0 when nothing new needs running (merged, dropped, or a run is already draining). */
int obcm_ev_post(struct obcm_ev *ev, uint64_t route, unsigned adapter, int unplug);

/* Queue from a received control-ring frame (RX path, decode only, no I/O; the CM bit 63 of the frame's route is dropped): PDF 5 plug event; PDF 3 notification
 * with event code 0xe (queued, acted on only for the host router); other notifications are counted. A
 * notification's PG field is NOT treated as a plug event (INFERRED: it flags errors caused by a hot plug,
 * names it only). Returns 1 / 0 as obcm_ev_post, negative on a malformed frame (counted nowhere, dropped). */
int obcm_ev_frame(struct obcm_ev *ev, const uint8_t *buf, size_t len, uint8_t pdf);

/* Drain the queue. Per plug event:
 *  unplug of a lane adapter with a child (not the upstream adapter): invalidate hook, model + tunnels dropped
 *    (obcm_enum_plug then obcm_tun_router_lost: nothing is sent to the dead routers, the hops of surviving
 *    routers are cleared best effort); host router primary lane: power-down reason 3 exit path);
 *  plug: obcm_enum_plug; a port that still has no link afterwards goes to stuck-link recovery;
 *  then the topology hook and the plug_ack hook.
 * Returns the number of events processed, negative only when the context is unusable. Events are processed
 * in queue order; at most OBCM_EV_BATCH per call, obcm_ev_pending says whether more wait. */
int obcm_ev_run(struct obcm_ev *ev);
unsigned obcm_ev_pending(const struct obcm_ev *ev);

/* Stuck downstream link (a port that was plugged but never trained, or any caller's own decision):
 * the host router -> power-down reason 4 (OS2 resetChild); a USB4 v2 device router -> nothing is reset and nothing is torn down
 * (OUR OWN RULE: the rest of the domain works; counted in stuck_giveup, TB_ERR_TIMEOUT); otherwise Downstream Port Reset on the router's port (PORT_CS_19 bit 0 for 100 ms). Bounded by the per-port
 * budget. TB_OK when a recovery was started, TB_ERR_TIMEOUT when the budget is spent, TB_ERR_INVAL for an unknown
 * port. The new link shows up as a plug event; nothing waits for it here. */
int obcm_ev_link_stuck(struct obcm_ev *ev, uint64_t route, unsigned adapter);

/* While held, events queue but nothing runs (the CM resets a router itself, macOS flag role). */
void obcm_ev_hold(struct obcm_ev *ev, int on);
/* Shutdown of the CM: from now on events are dropped (macOS "going away"). */
void obcm_ev_going_away(struct obcm_ev *ev);

/* Sleep: drain the queue, clients_sleep hook, wake enables on every connected lane adapter and ROUTER_CS_5
 * wake bits of every device router, then SLP and a bounded SLPR poll, deepest routers first (order INFERRED).
 * Host router registers only with opt.sleep_host. Returns the first error (all routers are still tried).
 * While asleep, events queue. */
int obcm_ev_sleep(struct obcm_ev *ev);
/* Wake: clients_wake hook, then every lane adapter with a child is checked once (LANE_ADP_CS_1 state): state 0
 * or an unreadable port becomes an unplug event, state 1 (training) is left for its own plug event, then the
 * queue is drained. macOS instead re-runs poweredStart plus a rescan; here the platform owns the
 * controller power and the model is kept (INFERRED design choice, routers return with V set). SLP is not
 * cleared explicitly (UNKNOWN whether macOS does). */
int obcm_ev_wake(struct obcm_ev *ev);

/* The platform powered the domain up again after a power-down (or after a controller reset): the model and all
 * tunnels are dropped and obcm_enum_run runs again with opt.hs. Clears the "down" state first. */
int obcm_ev_domain_up(struct obcm_ev *ev);

#ifdef __cplusplus
}
#endif

#endif /* OBCM_EVENT_H */
