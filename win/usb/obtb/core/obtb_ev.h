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

enum obtb_ev_state { OBTB_EV_OFF = 0, OBTB_EV_WAIT_CABLE, OBTB_EV_BRINGUP, OBTB_EV_UP, OBTB_EV_TEARDOWN, OBTB_EV_FAILED, OBTB_EV_BLOCKED };
enum obtb_ev_act { OBTB_EV_ACT_NONE = 0, OBTB_EV_ACT_BRINGUP, OBTB_EV_ACT_TEARDOWN };
/* what an HPM data status word says about the port */
enum obtb_ev_cable { OBTB_EV_CABLE_NONE = 0, OBTB_EV_CABLE_OTHER = 1, OBTB_EV_CABLE_CIO = 2 };

#define OBTB_EV_RETRIES 1u /* bring-ups tried again without a new HPM event (our own bound: no loop on a dead link) */

struct obtb_ev_sm {
	enum obtb_ev_state st;
	uint32_t word;         /* the last data status word (raw 0x5f) */
	enum obtb_ev_cable cable;
	unsigned retries;      /* bring-ups left without a new HPM event */
	unsigned cable_gone;   /* the teardown in progress was caused by the cable going away */
	unsigned n_bringup, n_up, n_fail, n_teardown, n_hpm, n_other, n_ignored, n_pd, n_blocked;
};

/* raw HPM data status word -> none / not a CIO partner / CIO (TBT or USB4 transport) */
enum obtb_ev_cable obtb_ev_cable_of(uint32_t raw);
const char *obtb_ev_state_name(enum obtb_ev_state s);
const char *obtb_ev_cable_name(enum obtb_ev_cable c);

/* start of the worker: have_word = a data status word was available (EL2 live event or snapshot, or the registry override) */
enum obtb_ev_act obtb_ev_start(struct obtb_ev_sm *sm, int have_word, uint32_t raw);
/* one HPM event (the newest word of a SERVICE drain) */
enum obtb_ev_act obtb_ev_hpm(struct obtb_ev_sm *sm, uint32_t raw);
/* the connection manager asked for the domain to go down (obcm_event power_down hook, reason enum obcm_pd_reason) */
enum obtb_ev_act obtb_ev_power_down(struct obtb_ev_sm *sm, unsigned reason);
/* the bring-up the worker ran finished: ok != 0 = up */
enum obtb_ev_act obtb_ev_bringup_done(struct obtb_ev_sm *sm, int ok);
/* the teardown the worker ran finished; the answer may be another bring-up (retry, or a CIO cable reported meanwhile) */
enum obtb_ev_act obtb_ev_teardown_done(struct obtb_ev_sm *sm);
/* the teardown the worker ran could not finish (nothing was torn down): BLOCKED until the next event */
enum obtb_ev_act obtb_ev_teardown_blocked(struct obtb_ev_sm *sm);
/* any event that is not an HPM word or a power-down request (ring 0, lab): in BLOCKED the teardown is asked for again, else nothing */
enum obtb_ev_act obtb_ev_kick(struct obtb_ev_sm *sm);
/* stop of the worker: UP and BLOCKED need the teardown (the platform's own, D0Exit), everything else just stops */
enum obtb_ev_act obtb_ev_stop(struct obtb_ev_sm *sm);

/* ---- the obcm_event hooks ---- */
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
	int need_dp_scan;       /* a router arrived (plug / topology) and dp is set: the worker runs obtb_dp_scan and binds the new tunnels */
	unsigned dp_down;       /* bit d = display d (1..4) whose DP tunnel the invalidate hook dropped: the worker sends DPX_TUNNEL down for it */
	unsigned pd_reason;     /* a power-down request (0 = none): the worker tears the port down */
	/* counters */
	unsigned n_inval, n_plug, n_unplug, n_acks, n_lost, n_added, n_pd;
};

/* fill hk with the four hooks on ctx t (ctx = t) */
void obtb_ev_hooks(struct obcm_ev_hooks *hk, struct obtb_ev_topo *t);

#ifdef __cplusplus
}
#endif

#endif
