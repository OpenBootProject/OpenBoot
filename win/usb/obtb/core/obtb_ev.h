/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_ev: the event loop of one obtb device (EVENTS-PORTS plan B), the pure part. Host-tested by tests/tb_host/test_obtb_ev.c.
 *
 * 1. The port state machine: OFF -> WAIT_CABLE -> BRINGUP -> UP -> TEARDOWN -> WAIT_CABLE, plus FAILED and BLOCKED (a teardown the platform
 *    could not finish, e.g. the PCI eject was refused: everything stays installed, and the next event of any kind asks for the teardown again; a
 *    CIO word in BLOCKED means the cable came back: the full teardown runs, then a fresh bring-up). The platform (kmdf/obtb_events.c, one
 *    worker thread per device, waiting on events with no timeout) feeds it the start, every HPM event (the port controller's data status word),
 *    a power-down request of the connection manager, the result of a bring-up / teardown and the stop; each input returns the one action the
 *    worker runs next (none, bring-up, teardown). A cable that is not a CIO (TBT / USB4) partner, or no cable, keeps the port in WAIT_CABLE
 *    with nothing requested from EL2 (no ACIO power, no line unmasked). After a teardown that was not caused by the cable going away (ring-0
 *    primary unplug, power-down request) one bring-up is retried when the last known word still says connected (the HPM snapshot of a cable
 *    that never moved); the retry budget comes back with the next HPM event or a bring-up that ends up.
 * 2. The obcm_event hooks of the connection manager (invalidate, topology, power_down, plug_ack) acting on the USB3 and PCIe link tunnels of
 *    core/obtb_u3.c and core/obtb_pcie.c. They do no waiting; what needs the platform (a PCI rescan, the first tunnels of a late cable, the
 *    teardown of a power-down) is left in flags the worker reads after obcm_ev_run.
 * No globals, no allocation. C99. */
#ifndef OBTB_EV_H
#define OBTB_EV_H

#include <stdint.h>
#include "obcm_event.h"
#include "obtb_cm.h"
#include "obtb_u3.h"
#include "obtb_pcie.h"
#include "obtb_dp.h"

#ifdef __cplusplus
extern "C" {
#endif

enum obtb_ev_state { OBTB_EV_OFF = 0, OBTB_EV_WAIT_CABLE, OBTB_EV_BRINGUP, OBTB_EV_UP, OBTB_EV_TEARDOWN, OBTB_EV_FAILED, OBTB_EV_BLOCKED,
	/* the direct USB3 lanes of a partner without CIO */
	OBTB_EV_USB_SETTLE, OBTB_EV_USB_BRINGUP, OBTB_EV_USB, OBTB_EV_USB_TEARDOWN };
enum obtb_ev_act { OBTB_EV_ACT_NONE = 0, OBTB_EV_ACT_BRINGUP, OBTB_EV_ACT_TEARDOWN, OBTB_EV_ACT_USB_UP, OBTB_EV_ACT_USB_DOWN };
/* what an HPM data status word says about the port. USB3 = a partner with USB3 lanes, no CIO, and this machine the host */
enum obtb_ev_cable { OBTB_EV_CABLE_NONE = 0, OBTB_EV_CABLE_OTHER = 1, OBTB_EV_CABLE_CIO = 2, OBTB_EV_CABLE_USB3 = 3 };

/* The stop of a device joins its worker inside a PnP callback (D0ExitPreInterruptsDisabled), i.e. with the PnP lock held. A power IRP that waits for that lock
 * longer than 300 s bugchecks (0x9F type 4, args 4 and 0x12c), so every device's join is short and the sum over all devices stays far below it. A worker that does
 * not end within the bound is left running ("stuck", nothing torn down under it); the teardown is then the deferred one or none. */
#define OBTB_PNP_LOCK_LIMIT_MS 300000u
#define OBTB_EV_STOP_MS 25000u       /* join of one worker: > the longest step that does not watch the stop (a DP release, 2 x 6.5 s) */
#define OBTB_EV_MAX_DEVICES 4u       /* ports 2 and 3 today */
#define OBTB_EV_STOP_OTHER_MS 20000u /* the other bounded steps of a stop (HPM disable 3 s, DP finish, ACPI eject request) per stop, generous */

#define OBTB_EV_RETRIES 1u /* bring-ups tried again without a new HPM event (our own bound: no loop on a dead link) */

/* A Thunderbolt or USB4 dock reports USB3 first and CIO after it. The Type-C specification gives a partner 1000 ms for that (tUSB4Timeout, tAMETimeout):
 * the direct USB3 lanes come up only when no port event arrived for longer than this, so the CIO bring-up finds the PHY off. */
#define OBTB_EV_USB_SETTLE_MS 1200u

struct obtb_ev_sm {
	enum obtb_ev_state st;
	uint32_t word;         /* the last data status word (raw 0x5f) */
	enum obtb_ev_cable cable;
	unsigned retries;      /* bring-ups left without a new HPM event */
	unsigned cable_gone;   /* the teardown in progress was caused by the cable going away */
	unsigned n_bringup, n_up, n_fail, n_teardown, n_hpm, n_other, n_ignored, n_pd, n_blocked, n_moved;
	unsigned n_settle;     /* entries into USB_SETTLE: a new value starts the settle time again */
	unsigned n_usb_up;
};

/* raw HPM data status word -> none / CIO (TBT or USB4 transport) / direct USB3 / any other partner */
enum obtb_ev_cable obtb_ev_cable_of(uint32_t raw);
const char *obtb_ev_state_name(enum obtb_ev_state s);
const char *obtb_ev_cable_name(enum obtb_ev_cable c);

/* start of the worker: have_word = a data status word was available (EL2 live event or snapshot, or the registry override) */
enum obtb_ev_act obtb_ev_start(struct obtb_ev_sm *sm, int have_word, uint32_t raw);
/* one HPM event (the newest word of a SERVICE drain) */
enum obtb_ev_act obtb_ev_hpm(struct obtb_ev_sm *sm, uint32_t raw);
/* the same with the number of events of the drain that carried the port controller's plug bit. In UP a CIO word with a plug event behind it is a cable
 * that was out and in again while the worker was busy (a bring-up, a DP release): only the newest word is left of it, and what the bring-up built belongs to
 * the link before. The port goes down and comes up again. The first event of a worker is not judged: it can be older than the snapshot it started from. */
enum obtb_ev_act obtb_ev_hpm_plug(struct obtb_ev_sm *sm, uint32_t raw, unsigned plugs);
/* the connection manager asked for the domain to go down (obcm_event power_down hook, reason enum obcm_pd_reason) */
enum obtb_ev_act obtb_ev_power_down(struct obtb_ev_sm *sm, unsigned reason);
/* the bring-up the worker ran finished: ok != 0 = up */
enum obtb_ev_act obtb_ev_bringup_done(struct obtb_ev_sm *sm, int ok);
/* the teardown the worker ran finished; the answer may be another bring-up (retry, or a CIO cable reported meanwhile) */
enum obtb_ev_act obtb_ev_teardown_done(struct obtb_ev_sm *sm);
/* the teardown the worker ran could not finish (nothing was torn down): BLOCKED until the next event */
enum obtb_ev_act obtb_ev_teardown_blocked(struct obtb_ev_sm *sm);
/* no event for OBTB_EV_USB_SETTLE_MS in USB_SETTLE */
enum obtb_ev_act obtb_ev_settled(struct obtb_ev_sm *sm);
/* the USB3 bring-up the worker ran finished: ok != 0 = the lanes are on usb-drd */
enum obtb_ev_act obtb_ev_usb_up_done(struct obtb_ev_sm *sm, int ok);
/* the USB3 lanes are down again; the newest word decides what follows */
enum obtb_ev_act obtb_ev_usb_down_done(struct obtb_ev_sm *sm);
/* any event that is not an HPM word or a power-down request (ring 0, lab): in BLOCKED the teardown is asked for again, else nothing */
enum obtb_ev_act obtb_ev_kick(struct obtb_ev_sm *sm);
/* stop of the worker: UP, BLOCKED and USB need their teardown (the platform's own, D0Exit), everything else just stops */
enum obtb_ev_act obtb_ev_stop(struct obtb_ev_sm *sm);

/* ---- the PCI eject wait of a teardown (R-UNPLUG). The wake-ups are the ACPI eject notification of the node and the stop of the worker; the timeout is the
 * failure bound. A stop ends the wait at once: the removal that asked for it is a PnP action, and the eject (also a PnP action) cannot run until that removal
 * returns, so waiting on through it only burns the bound. The caller treats a stopped wait like an eject that did not happen: nothing is torn down, the
 * platform's own (deferred) teardown follows the stop. ---- */
enum obtb_ev_wake { OBTB_EV_WAKE_EJECT = 0, OBTB_EV_WAKE_STOP, OBTB_EV_WAKE_TIMEOUT };

struct obtb_ev_eject_io {
	void *ctx;
	uint32_t (*revealed)(void *ctx);                                     /* RCST: 0 = the bridge is hidden again (_EJ0 ran) */
	uint64_t (*now_us)(void *ctx);                                       /* a monotonic clock, for the bound only */
	enum obtb_ev_wake (*wait)(void *ctx, uint64_t timeout_us);           /* blocks on {eject notification, stop}, with the bound as timeout */
	int armed;                                                           /* the ACPI notification is registered; without it RCST is read once */
	void (*again)(void *ctx);                                            /* sends the eject request once more; NULL = one request only */
};

/* An eject request is answered once: a program that holds a handle on a device of the dock (seen: a mouse utility) refuses the removal of the whole bridge,
 * and Windows tells nobody. With the cable out the USB controller is found dead and its devices, the one with the handle too, go by surprise removal within a
 * second after that refusal, so the same request then passes. An eject nobody refuses takes up to 7 s with the cable out (the timeouts of the dead USB
 * controller); the refusal came after 5.6 s, the surprise removals after 6.2 s. A request sent while one is still running is queued by Windows for the same
 * device object, which is gone when its turn comes. */
#define OBTB_EV_EJECT_AGAIN_FIRST_US 7000000u
#define OBTB_EV_EJECT_AGAIN_US       2000000u

/* wait until RCST = 0, a stop, or now_us() >= end_us; returns the last RCST; *stopped = the stop ended the wait. RCST is read before the first wait and
 * after every wake. With io->again the request is repeated while the bridge stays revealed: first after OBTB_EV_EJECT_AGAIN_FIRST_US, then every
 * OBTB_EV_EJECT_AGAIN_US; end_us stays the bound. */
uint32_t obtb_ev_eject_wait(const struct obtb_ev_eject_io *io, uint64_t end_us, int *stopped);

/* ---- the obcm_event hooks ---- */
struct obtb_ev_topo;
/* After a run, before the worker does what the hooks left: with a power-down request nothing is built, scanned or rescanned under the dying port (the
 * teardown takes everything); what must still be released (dp_down) stays. Returns 1 when something was dropped. */
int obtb_ev_settle(struct obtb_ev_topo *t);
struct obtb_ev_topo {
	struct obtb_cm *m;
	struct obcm_enum *e;
	struct obtb_u3 *u3;     /* NULL = no USB3 tunnels in this build */
	struct obtb_pcie *pcie; /* NULL = no PCIe tunnels in this build */
	struct obtb_dp *dp;     /* NULL = no DP tunnels in this build */
	int tunnels;            /* the first tunnels exist (USB3 and/or PCIe): a plug only adds link tunnels */
	/* flags for the worker, cleared by it */
	int pci_changed;        /* a PCIe link tunnel went or came: the worker asks for a PCI rescan */
	int need_tunnels;       /* a plug arrived while there are no first tunnels (late cable, lab LabNoTunnels): the worker builds them */
	int need_dp_scan;       /* a router arrived (plug / topology) or a DP OUT got a sink, and dp is set: the worker runs obtb_dp_scan and binds the new tunnels */
	unsigned dp_down;       /* bit d = display d (1..4) whose DP tunnel the invalidate hook dropped: the worker sends DPX_TUNNEL down for it */
	unsigned pd_reason;     /* a power-down request (0 = none): the worker tears the port down */
	/* counters */
	unsigned n_inval, n_plug, n_unplug, n_acks, n_lost, n_added, n_pd, n_dp_out;
};

/* fill hk with the five hooks on ctx t (ctx = t) */
void obtb_ev_hooks(struct obcm_ev_hooks *hk, struct obtb_ev_topo *t);

#ifdef __cplusplus
}
#endif

#endif
