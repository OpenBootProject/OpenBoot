/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: obcm_pkt.c obcm_enum.c obcm_policy.c obcm_tunnel.c obcm_event.c tb_nhi_layout.c cable_word.c hpm_decode.c
// TB_TESTSRC: ../../win/usb/obtb/core/obtb_ev.c ../../win/usb/obtb/core/obtb_cm.c ../../win/usb/obtb/core/obtb_ring0.c ../../win/usb/obtb/core/obtb_u3.c ../../win/usb/obtb/core/obtb_pcie.c ../../win/usb/obtb/core/obtb_dp.c
/* test_obtb_ev: the port state machine of the obtb event loop (EVENTS-PORTS plan B, core/obtb_ev.c) with fake HPM words and CM requests.
 * The hooks on a real chain are tested in test_obtb_cm.c (t_events). Words: 0x98800013 = the TS5 on port 2 (connected, flipped, USB2, USB4;
 * HW tb5-ev-w2 snapshot), 0x80000071 = port 3 with a USB-only partner (HW topo run), 0 = nothing. */
#include <stdio.h>
#include <string.h>
#include "../../win/usb/obtb/core/obtb_ev.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

#define W_TS5 0x98800013u
#define W_USB 0x80000071u
#define W_USB_FLIP 0x80000073u
#define W_USB2 0x80000011u   /* a partner without USB3 lanes */
#define W_UFP 0x800000f1u    /* a Thunderbolt dock right after the plug: R7, the machine is still the device */
#define W_USB_DP 0x80000573u /* a small USB-C dock: USB3 on one pair, DP on the other */
#define W_NONE 0u
#define W_TBT3 0x00010001u /* connected, R16 TBT3 */

static void t_classify(void)
{
	CHECK(obtb_ev_cable_of(W_TS5) == OBTB_EV_CABLE_CIO);
	CHECK(obtb_ev_cable_of(W_TBT3) == OBTB_EV_CABLE_CIO);
	CHECK(obtb_ev_cable_of(W_USB) == OBTB_EV_CABLE_USB3 && obtb_ev_cable_of(W_USB_DP) == OBTB_EV_CABLE_USB3);
	CHECK(obtb_ev_cable_of(W_USB2) == OBTB_EV_CABLE_OTHER && obtb_ev_cable_of(W_UFP) == OBTB_EV_CABLE_OTHER);
	CHECK(strcmp(obtb_ev_state_name(OBTB_EV_USB), "usb3") == 0 && strcmp(obtb_ev_cable_name(OBTB_EV_CABLE_USB3), "usb3") == 0);
	CHECK(obtb_ev_cable_of(W_NONE) == OBTB_EV_CABLE_NONE);
	CHECK(obtb_ev_cable_of(0x00800000u) == OBTB_EV_CABLE_NONE); /* USB4 bit without the connection bit: not connected */
	CHECK(strcmp(obtb_ev_state_name(OBTB_EV_WAIT_CABLE), "wait-cable") == 0 && strcmp(obtb_ev_cable_name(OBTB_EV_CABLE_CIO), "cio") == 0);
}

static void t_boot_cable(void)
{
	struct obtb_ev_sm sm;

	/* the dock at boot: bring-up at once, up */
	CHECK(obtb_ev_start(&sm, 1, W_TS5) == OBTB_EV_ACT_BRINGUP && sm.st == OBTB_EV_BRINGUP);
	CHECK(obtb_ev_bringup_done(&sm, 1) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_UP);
	/* a data status change of the same CIO cable while up: nothing (ring 0 carries the topology) */
	CHECK(obtb_ev_hpm(&sm, W_TS5) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_UP);
	/* the cable goes: teardown, then wait for a cable; no retry (the cable is gone) */
	CHECK(obtb_ev_hpm(&sm, W_NONE) == OBTB_EV_ACT_TEARDOWN && sm.st == OBTB_EV_TEARDOWN && sm.cable_gone);
	CHECK(obtb_ev_teardown_done(&sm) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_WAIT_CABLE);
	/* plugged again: bring-up */
	CHECK(obtb_ev_hpm(&sm, W_TS5) == OBTB_EV_ACT_BRINGUP && sm.n_bringup == 2);
	CHECK(obtb_ev_bringup_done(&sm, 1) == OBTB_EV_ACT_NONE && sm.n_up == 2);
	/* stop while up: the platform's teardown */
	CHECK(obtb_ev_stop(&sm) == OBTB_EV_ACT_TEARDOWN && sm.st == OBTB_EV_OFF);
	/* OFF ignores events */
	CHECK(obtb_ev_hpm(&sm, W_TS5) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_OFF);
}

static void t_late_cable(void)
{
	struct obtb_ev_sm sm;

	/* nothing at start (port 3 on the bench): WAIT_CABLE, nothing requested */
	CHECK(obtb_ev_start(&sm, 1, W_NONE) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_WAIT_CABLE && sm.n_bringup == 0);
	/* a USB-only partner: stays waiting, counted */
	CHECK(obtb_ev_hpm(&sm, W_USB2) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_WAIT_CABLE && sm.n_other == 1);
	/* no word at all at start (no EL2 snapshot, no registry): waits too */
	CHECK(obtb_ev_start(&sm, 0, W_TS5) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_WAIT_CABLE);
	/* the dock arrives: bring-up; it fails: FAILED until the next HPM event */
	CHECK(obtb_ev_hpm(&sm, W_TS5) == OBTB_EV_ACT_BRINGUP);
	CHECK(obtb_ev_bringup_done(&sm, 0) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_FAILED && sm.n_fail == 1);
	CHECK(obtb_ev_power_down(&sm, OBCM_PD_HOST_PRIMARY_UNPLUG) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_FAILED);
	CHECK(obtb_ev_hpm(&sm, W_TS5) == OBTB_EV_ACT_BRINGUP && sm.st == OBTB_EV_BRINGUP);
	CHECK(obtb_ev_bringup_done(&sm, 1) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_UP);
	/* stop in WAIT_CABLE / FAILED: nothing to tear down */
	CHECK(obtb_ev_start(&sm, 1, W_NONE) == OBTB_EV_ACT_NONE && obtb_ev_stop(&sm) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_OFF);
}

/* two replugs in a row: the second one falls into the bring-up of the first, and one drain with a CIO word is all that is left of it */
static void t_moved(void)
{
	struct obtb_ev_sm sm;

	CHECK(obtb_ev_start(&sm, 1, W_TS5) == OBTB_EV_ACT_BRINGUP && obtb_ev_bringup_done(&sm, 1) == OBTB_EV_ACT_NONE);
	/* the first event of the worker may be the boot's own plug: not judged */
	CHECK(obtb_ev_hpm_plug(&sm, W_TS5, 1) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_UP);
	CHECK(obtb_ev_hpm_plug(&sm, W_NONE, 1) == OBTB_EV_ACT_TEARDOWN && obtb_ev_teardown_done(&sm) == OBTB_EV_ACT_NONE);
	CHECK(obtb_ev_hpm_plug(&sm, W_USB, 1) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_USB_SETTLE);
	CHECK(obtb_ev_hpm_plug(&sm, W_TS5, 0) == OBTB_EV_ACT_BRINGUP && obtb_ev_bringup_done(&sm, 1) == OBTB_EV_ACT_NONE);
	/* the data status events that follow a plug on the machine carry no plug bit: nothing */
	CHECK(obtb_ev_hpm_plug(&sm, W_TS5, 0) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_UP);
	/* out and in while the bring-up ran */
	CHECK(obtb_ev_hpm_plug(&sm, W_TS5, 1) == OBTB_EV_ACT_TEARDOWN && !sm.cable_gone && sm.n_moved == 1);
	CHECK(obtb_ev_teardown_done(&sm) == OBTB_EV_ACT_BRINGUP && obtb_ev_bringup_done(&sm, 1) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_UP);
	/* and it ends there */
	CHECK(obtb_ev_hpm_plug(&sm, W_TS5, 0) == OBTB_EV_ACT_NONE);
	/* the bring-up under the pulled cable failed: the word alone starts the next one */
	CHECK(obtb_ev_hpm_plug(&sm, W_NONE, 1) == OBTB_EV_ACT_TEARDOWN && obtb_ev_teardown_done(&sm) == OBTB_EV_ACT_NONE);
	CHECK(obtb_ev_hpm_plug(&sm, W_TS5, 1) == OBTB_EV_ACT_BRINGUP && obtb_ev_bringup_done(&sm, 0) == OBTB_EV_ACT_NONE);
	CHECK(obtb_ev_hpm_plug(&sm, W_TS5, 1) == OBTB_EV_ACT_BRINGUP);
}

/* a USB3 partner without CIO: the USB dock whose network chip sits on the SuperSpeed lanes */
static void t_usb3(void)
{
	struct obtb_ev_sm sm;

	/* there at the start: nothing at once, the lanes come up after the settle time */
	CHECK(obtb_ev_start(&sm, 1, W_USB_DP) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_USB_SETTLE && sm.n_settle == 1);
	CHECK(obtb_ev_settled(&sm) == OBTB_EV_ACT_USB_UP && sm.st == OBTB_EV_USB_BRINGUP);
	CHECK(obtb_ev_usb_up_done(&sm, 1) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_USB && sm.n_usb_up == 1);
	/* HPD and other data status changes of the same cable: nothing; the first event of the worker is not judged by its plug bit */
	CHECK(obtb_ev_hpm_plug(&sm, W_USB_DP | 0x8000u, 1) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_USB);
	CHECK(obtb_ev_hpm_plug(&sm, W_USB_DP, 0) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_USB);
	CHECK(obtb_ev_power_down(&sm, 1) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_USB);
	CHECK(obtb_ev_kick(&sm) == OBTB_EV_ACT_NONE && obtb_ev_settled(&sm) == OBTB_EV_ACT_NONE);
	/* pulled: down, then waiting */
	CHECK(obtb_ev_hpm_plug(&sm, W_NONE, 1) == OBTB_EV_ACT_USB_DOWN && sm.st == OBTB_EV_USB_TEARDOWN);
	CHECK(obtb_ev_usb_down_done(&sm) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_WAIT_CABLE);
	/* back the other way round */
	CHECK(obtb_ev_hpm_plug(&sm, W_USB, 1) == OBTB_EV_ACT_NONE && obtb_ev_settled(&sm) == OBTB_EV_ACT_USB_UP);
	CHECK(obtb_ev_usb_up_done(&sm, 1) == OBTB_EV_ACT_NONE);
	/* turned over while the worker was busy, only the newest word is left: down and up with the new orientation */
	CHECK(obtb_ev_hpm_plug(&sm, W_USB_FLIP, 0) == OBTB_EV_ACT_USB_DOWN);
	CHECK(obtb_ev_usb_down_done(&sm) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_USB_SETTLE && obtb_ev_settled(&sm) == OBTB_EV_ACT_USB_UP);
	CHECK(obtb_ev_usb_up_done(&sm, 1) == OBTB_EV_ACT_NONE);
	/* out and in the same way: the plug bit says so */
	CHECK(obtb_ev_hpm_plug(&sm, W_USB_FLIP, 1) == OBTB_EV_ACT_USB_DOWN && obtb_ev_usb_down_done(&sm) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_USB_SETTLE);
	/* it failed: the next event tries again; the stop has nothing left to do for the state machine */
	CHECK(obtb_ev_settled(&sm) == OBTB_EV_ACT_USB_UP && obtb_ev_usb_up_done(&sm, 0) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_FAILED && sm.n_fail == 1);
	CHECK(obtb_ev_hpm(&sm, W_USB_FLIP) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_USB_SETTLE);
	CHECK(obtb_ev_settled(&sm) == OBTB_EV_ACT_USB_UP && obtb_ev_usb_up_done(&sm, 1) == OBTB_EV_ACT_NONE);
	CHECK(obtb_ev_stop(&sm) == OBTB_EV_ACT_USB_DOWN && sm.st == OBTB_EV_OFF);
}

/* the order a Thunderbolt dock reports after a plug (HW replug runs): device role, USB3, then CIO. The USB3 lanes must not come up in between */
static void t_usb3_then_cio(void)
{
	struct obtb_ev_sm sm;

	CHECK(obtb_ev_start(&sm, 1, W_NONE) == OBTB_EV_ACT_NONE);
	CHECK(obtb_ev_hpm_plug(&sm, 0x800000e1u, 1) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_WAIT_CABLE);
	CHECK(obtb_ev_hpm_plug(&sm, W_UFP, 0) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_WAIT_CABLE);
	CHECK(obtb_ev_hpm_plug(&sm, W_USB, 0) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_USB_SETTLE && sm.n_settle == 1);
	CHECK(obtb_ev_hpm_plug(&sm, W_USB, 0) == OBTB_EV_ACT_NONE && sm.n_settle == 2); /* every event starts the time again */
	CHECK(obtb_ev_hpm_plug(&sm, 0x98800011u, 0) == OBTB_EV_ACT_BRINGUP && sm.st == OBTB_EV_BRINGUP);
	CHECK(obtb_ev_settled(&sm) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_BRINGUP);
	CHECK(obtb_ev_bringup_done(&sm, 1) == OBTB_EV_ACT_NONE);
	/* the Thunderbolt dock is replaced by a USB one while the worker was busy */
	CHECK(obtb_ev_hpm(&sm, W_USB) == OBTB_EV_ACT_TEARDOWN && obtb_ev_teardown_done(&sm) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_USB_SETTLE);
	CHECK(obtb_ev_settled(&sm) == OBTB_EV_ACT_USB_UP && obtb_ev_usb_up_done(&sm, 1) == OBTB_EV_ACT_NONE);
	/* a partner that enters USB4 later than the settle time: the direct lanes go first */
	CHECK(obtb_ev_hpm(&sm, 0x98800011u) == OBTB_EV_ACT_USB_DOWN && obtb_ev_usb_down_done(&sm) == OBTB_EV_ACT_BRINGUP && sm.st == OBTB_EV_BRINGUP);
	/* pulled while settling */
	CHECK(obtb_ev_start(&sm, 1, W_USB) == OBTB_EV_ACT_NONE && obtb_ev_hpm(&sm, W_NONE) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_WAIT_CABLE);
	CHECK(OBTB_EV_USB_SETTLE_MS > 1000u); /* tUSB4Timeout / tAMETimeout of the Type-C specification: 1000 ms */
}

static void t_power_down(void)
{
	struct obtb_ev_sm sm;

	/* ring-0 primary unplug while the port controller still reports the cable: teardown, ONE retry, then waiting */
	CHECK(obtb_ev_start(&sm, 1, W_TS5) == OBTB_EV_ACT_BRINGUP);
	CHECK(obtb_ev_bringup_done(&sm, 1) == OBTB_EV_ACT_NONE);
	CHECK(obtb_ev_power_down(&sm, OBCM_PD_HOST_PRIMARY_UNPLUG) == OBTB_EV_ACT_TEARDOWN && !sm.cable_gone && sm.n_pd == 1);
	CHECK(obtb_ev_teardown_done(&sm) == OBTB_EV_ACT_BRINGUP && sm.retries == 0);
	CHECK(obtb_ev_bringup_done(&sm, 0) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_FAILED);
	/* the retry budget came back with the successful bring-up only; a second power-down after a good bring-up retries again */
	CHECK(obtb_ev_hpm(&sm, W_TS5) == OBTB_EV_ACT_BRINGUP && sm.retries == OBTB_EV_RETRIES);
	CHECK(obtb_ev_bringup_done(&sm, 1) == OBTB_EV_ACT_NONE);
	CHECK(obtb_ev_power_down(&sm, OBCM_PD_RESET_CHILD) == OBTB_EV_ACT_TEARDOWN);
	CHECK(obtb_ev_teardown_done(&sm) == OBTB_EV_ACT_BRINGUP);
	CHECK(obtb_ev_bringup_done(&sm, 1) == OBTB_EV_ACT_NONE && sm.retries == OBTB_EV_RETRIES);
	/* storm: a second power-down while the teardown runs, and the HPM unplug racing the ring-0 one: the second is a no-op */
	CHECK(obtb_ev_power_down(&sm, OBCM_PD_HOST_PRIMARY_UNPLUG) == OBTB_EV_ACT_TEARDOWN);
	CHECK(obtb_ev_power_down(&sm, OBCM_PD_HOST_PRIMARY_UNPLUG) == OBTB_EV_ACT_NONE);
	CHECK(obtb_ev_hpm(&sm, W_NONE) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_TEARDOWN);
	/* ... and the cable state it brought decides: gone, so no retry */
	CHECK(obtb_ev_teardown_done(&sm) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_WAIT_CABLE);
	/* a result that does not belong to the state is ignored */
	CHECK(obtb_ev_bringup_done(&sm, 1) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_WAIT_CABLE);
	CHECK(obtb_ev_teardown_done(&sm) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_WAIT_CABLE);
}

static void t_blocked(void)
{
	struct obtb_ev_sm sm;

	/* cable gone, the PCI eject fails (a device did not let go): BLOCKED, not UP; nothing is torn down (the platform keeps everything) */
	CHECK(obtb_ev_start(&sm, 1, W_TS5) == OBTB_EV_ACT_BRINGUP);
	CHECK(obtb_ev_bringup_done(&sm, 1) == OBTB_EV_ACT_NONE);
	CHECK(obtb_ev_hpm(&sm, W_NONE) == OBTB_EV_ACT_TEARDOWN && sm.cable_gone);
	CHECK(obtb_ev_teardown_blocked(&sm) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_BLOCKED && sm.n_blocked == 1);
	CHECK(strcmp(obtb_ev_state_name(OBTB_EV_BLOCKED), "teardown-blocked") == 0);
	/* any other event (ring 0, lab) asks for the teardown again, the cause kept */
	CHECK(obtb_ev_kick(&sm) == OBTB_EV_ACT_TEARDOWN && sm.st == OBTB_EV_TEARDOWN && sm.cable_gone);
	CHECK(obtb_ev_teardown_blocked(&sm) == OBTB_EV_ACT_NONE && sm.n_blocked == 2);
	/* a power-down request too */
	CHECK(obtb_ev_power_down(&sm, OBCM_PD_HOST_PRIMARY_UNPLUG) == OBTB_EV_ACT_TEARDOWN && sm.cable_gone);
	CHECK(obtb_ev_teardown_blocked(&sm) == OBTB_EV_ACT_NONE);
	/* the cable is back (a CIO word): full teardown, then a fresh bring-up (not "still CIO, ignored" as in UP) */
	CHECK(obtb_ev_hpm(&sm, W_TS5) == OBTB_EV_ACT_TEARDOWN && sm.st == OBTB_EV_TEARDOWN && !sm.cable_gone);
	CHECK(obtb_ev_teardown_done(&sm) == OBTB_EV_ACT_BRINGUP && sm.st == OBTB_EV_BRINGUP);
	CHECK(obtb_ev_bringup_done(&sm, 1) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_UP);
	/* kick outside BLOCKED does nothing; teardown_blocked outside TEARDOWN does nothing */
	CHECK(obtb_ev_kick(&sm) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_UP);
	CHECK(obtb_ev_teardown_blocked(&sm) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_UP);
	/* a non-CIO word while blocked: teardown with the cable gone, then waiting */
	CHECK(obtb_ev_hpm(&sm, W_NONE) == OBTB_EV_ACT_TEARDOWN);
	CHECK(obtb_ev_teardown_blocked(&sm) == OBTB_EV_ACT_NONE);
	CHECK(obtb_ev_hpm(&sm, W_USB2) == OBTB_EV_ACT_TEARDOWN && sm.cable_gone);
	CHECK(obtb_ev_teardown_done(&sm) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_WAIT_CABLE);
	/* stop while blocked: the platform's teardown (everything is still installed) */
	CHECK(obtb_ev_hpm(&sm, W_TS5) == OBTB_EV_ACT_BRINGUP);
	CHECK(obtb_ev_bringup_done(&sm, 1) == OBTB_EV_ACT_NONE);
	CHECK(obtb_ev_hpm(&sm, W_NONE) == OBTB_EV_ACT_TEARDOWN);
	CHECK(obtb_ev_teardown_blocked(&sm) == OBTB_EV_ACT_NONE);
	CHECK(obtb_ev_stop(&sm) == OBTB_EV_ACT_TEARDOWN && sm.st == OBTB_EV_OFF);
}

/* the plug / topology hook: with a DP build (dp set) a plug asks for a DP scan, without one nothing is flagged; an unplug asks for nothing.
 * The hook only logs and sets flags (no HVC, no wait). The invalidate hook with DP tunnels is tested in test_obtb_cm.c (t_events). */
static void io_log(void *ctx, const char *fmt, ...) { (void)ctx; (void)fmt; }

static void t_dp_hooks(void)
{
	struct obtb_cm m;
	struct obtb_cm_io io;
	struct obcm_enum en;
	struct obtb_dp dp;
	struct obtb_ev_topo t;
	struct obcm_ev_hooks hk;

	memset(&m, 0, sizeof m);
	memset(&io, 0, sizeof io);
	memset(&en, 0, sizeof en);
	io.log = io_log;
	m.io = &io;
	memset(&dp, 0, sizeof dp);
	memset(&t, 0, sizeof t);
	t.m = &m; t.e = &en; t.tunnels = 1;
	obtb_ev_hooks(&hk, &t);
	hk.topology(hk.ctx, 0x1, 3, 0);
	CHECK(t.need_dp_scan == 0 && t.n_plug == 1); /* no DP build: nothing */
	t.dp = &dp;
	hk.topology(hk.ctx, 0x1, 3, 1);
	CHECK(t.need_dp_scan == 0 && t.n_unplug == 1); /* an unplug asks for no scan */
	hk.topology(hk.ctx, 0x1, 3, 0);
	CHECK(t.need_dp_scan == 1 && t.dp_down == 0 && t.n_plug == 2);
	t.need_dp_scan = 0; t.tunnels = 0;
	hk.topology(hk.ctx, 0x1, 3, 0); /* a late cable: both flags */
	CHECK(t.need_dp_scan == 1 && t.need_tunnels == 1);
}

/* sleep1 / drop2, 2026-12-25: the power-down request and the plug event behind it come out of one run: the tunnels were built again under the dying port */
static void t_settle(void)
{
	struct obtb_cm m;
	struct obtb_cm_io io;
	struct obcm_enum en;
	struct obtb_dp dp;
	struct obtb_ev_topo t;
	struct obcm_ev_hooks hk;

	memset(&m, 0, sizeof m);
	memset(&io, 0, sizeof io);
	memset(&en, 0, sizeof en);
	memset(&dp, 0, sizeof dp);
	memset(&t, 0, sizeof t);
	io.log = io_log;
	m.io = &io;
	t.m = &m; t.e = &en; t.dp = &dp;
	obtb_ev_hooks(&hk, &t);
	hk.topology(hk.ctx, 0, 1, 0);
	CHECK(obtb_ev_settle(&t) == 0 && t.need_tunnels && t.need_dp_scan); /* no request: the work stays */
	CHECK(hk.power_down(hk.ctx, OBCM_PD_RESET_CHILD) == 0);
	t.pci_changed = 1;
	t.dp_down = 2;
	CHECK(obtb_ev_settle(&t) == 1 && !t.need_tunnels && !t.need_dp_scan && !t.pci_changed);
	CHECK(t.dp_down == 2 && t.pd_reason == OBCM_PD_RESET_CHILD); /* the display's release and the teardown still run */
	CHECK(obtb_ev_settle(&t) == 0);
}

/* ---- R-UNPLUG: the PCI eject wait of the event teardown must end at once on a stop (a PnP removal that joins the worker is itself what keeps the eject,
 * a PnP action, from running). A scripted world: virtual clock, RCST, the eject notification that arrives at `eject_at` (0 = never), a stop at `stop_at` (0 = never). ---- */
struct ejw {
	uint64_t now, eject_at, stop_at;
	uint64_t held_until, took; /* a program refuses the removal until then; a request after that ejects `took` later */
	int armed, waits, asked;
	uint32_t rcst;
};

static uint32_t ejw_revealed(void *c)
{
	struct ejw *w = c;

	if (w->eject_at && w->now >= w->eject_at)
		w->rcst = 0;
	return w->rcst;
}

static uint64_t ejw_now(void *c) { return ((struct ejw *)c)->now; }

static enum obtb_ev_wake ejw_wait(void *c, uint64_t timeout_us)
{
	struct ejw *w = c;
	uint64_t t_stop = w->stop_at && w->stop_at > w->now ? w->stop_at - w->now : (w->stop_at ? 0 : UINT64_MAX);
	uint64_t t_ej = w->eject_at && w->eject_at > w->now ? w->eject_at - w->now : (w->eject_at ? 0 : UINT64_MAX);

	w->waits++;
	if (t_stop <= timeout_us && t_stop <= t_ej) {
		w->now += t_stop;
		return OBTB_EV_WAKE_STOP;
	}
	if (t_ej <= timeout_us) {
		w->now += t_ej;
		return OBTB_EV_WAKE_EJECT;
	}
	w->now += timeout_us;
	return OBTB_EV_WAKE_TIMEOUT;
}

static uint32_t ejw_run(struct ejw *w, uint64_t ceiling, int *stopped)
{
	struct obtb_ev_eject_io io = {w, ejw_revealed, ejw_now, ejw_wait, w->armed, NULL};

	return obtb_ev_eject_wait(&io, w->now + ceiling, stopped);
}

static void ejw_again(void *ctx)
{
	struct ejw *w = (struct ejw *)ctx;

	w->asked++;
	if (w->now >= w->held_until && !w->eject_at)
		w->eject_at = w->now + w->took;
}

static uint32_t ejw_run_again(struct ejw *w, uint64_t ceiling, int *stopped)
{
	struct obtb_ev_eject_io io = {w, ejw_revealed, ejw_now, ejw_wait, w->armed, ejw_again};

	return obtb_ev_eject_wait(&io, w->now + ceiling, stopped);
}

/* 2026-12-27, dock unplugged: a mouse utility refused the removal after 5.6 s, its device went by surprise removal at 6.2 s, and the worker sat out the 30 s
 * bound before it served the cable that was back long ago */
static void t_eject_again(void)
{
	struct ejw w;
	int stopped;

	memset(&w, 0, sizeof w); w.armed = 1; w.rcst = 1; w.held_until = 6200000u; w.took = 300000u;
	CHECK(ejw_run_again(&w, 30000000u, &stopped) == 0 && !stopped && w.asked == 1 && w.now == 7300000u);
	/* the handle is closed later: every further request is 2 s after the last one */
	memset(&w, 0, sizeof w); w.armed = 1; w.rcst = 1; w.held_until = 10000000u; w.took = 300000u;
	CHECK(ejw_run_again(&w, 30000000u, &stopped) == 0 && w.asked == 3 && w.now == 11300000u);
	/* nobody refuses: one request, as before */
	memset(&w, 0, sizeof w); w.armed = 1; w.rcst = 1; w.eject_at = 6800000u;
	CHECK(ejw_run_again(&w, 30000000u, &stopped) == 0 && w.asked == 0 && w.now == 6800000u);
	/* never let go: the bound holds, nothing is torn down */
	memset(&w, 0, sizeof w); w.armed = 1; w.rcst = 1; w.held_until = UINT64_MAX;
	CHECK(ejw_run_again(&w, 30000000u, &stopped) == 1 && !stopped && w.now == 30000000u && w.asked == 12);
	/* a stop between two requests ends it at once */
	memset(&w, 0, sizeof w); w.armed = 1; w.rcst = 1; w.held_until = UINT64_MAX; w.stop_at = 8000000u;
	CHECK(ejw_run_again(&w, 30000000u, &stopped) == 1 && stopped && w.now == 8000000u);
	/* a bound shorter than the first repeat, and no notification registered: one request */
	memset(&w, 0, sizeof w); w.armed = 1; w.rcst = 1;
	CHECK(ejw_run_again(&w, 2000000u, &stopped) == 1 && w.asked == 0 && w.now == 2000000u);
	memset(&w, 0, sizeof w); w.rcst = 1;
	CHECK(ejw_run_again(&w, 30000000u, &stopped) == 1 && w.asked == 0 && w.waits == 0);
}

static void t_eject_wait(void)
{
	struct ejw w;
	int stopped;
	struct obtb_ev_sm sm;

	/* already ejected: no wait at all */
	memset(&w, 0, sizeof w); w.armed = 1; w.rcst = 0;
	CHECK(ejw_run(&w, 30000000u, &stopped) == 0 && !stopped && w.waits == 0);
	/* the notification arrives: the wait ends there, not at the ceiling */
	memset(&w, 0, sizeof w); w.armed = 1; w.rcst = 1; w.eject_at = 2000000u;
	CHECK(ejw_run(&w, 30000000u, &stopped) == 0 && !stopped && w.now == 2000000u);
	/* the eject never runs (it is queued behind the removal that joins us) and a stop arrives: end at the stop, not at the 30 s ceiling */
	memset(&w, 0, sizeof w); w.armed = 1; w.rcst = 1; w.stop_at = 10u;
	CHECK(ejw_run(&w, 30000000u, &stopped) == 1 && stopped && w.now == 10u);
	/* a stop that is already requested: no blocking wait beyond the first look */
	memset(&w, 0, sizeof w); w.armed = 1; w.rcst = 1; w.stop_at = 1; w.now = 5;
	CHECK(ejw_run(&w, 30000000u, &stopped) == 1 && stopped && w.now == 5u);
	/* the eject and the stop race: the last look wins, the device is gone */
	memset(&w, 0, sizeof w); w.armed = 1; w.rcst = 1; w.stop_at = 100; w.eject_at = 100;
	CHECK(ejw_run(&w, 30000000u, &stopped) == 0);
	/* neither: the failure bound */
	memset(&w, 0, sizeof w); w.armed = 1; w.rcst = 1;
	CHECK(ejw_run(&w, 30000000u, &stopped) == 1 && !stopped && w.now == 30000000u);
	/* no ACPI notification: one look only */
	memset(&w, 0, sizeof w); w.armed = 0; w.rcst = 1;
	CHECK(ejw_run(&w, 30000000u, &stopped) == 1 && !stopped && w.waits == 0);
	/* the whole removal: a teardown waiting for the eject is stopped -> BLOCKED (nothing torn down), the stop then asks for the platform's own (deferred)
	 * teardown, and the machine is off */
	CHECK(obtb_ev_start(&sm, 1, W_TS5) == OBTB_EV_ACT_BRINGUP && obtb_ev_bringup_done(&sm, 1) == OBTB_EV_ACT_NONE);
	CHECK(obtb_ev_hpm(&sm, W_NONE) == OBTB_EV_ACT_TEARDOWN);
	CHECK(obtb_ev_teardown_blocked(&sm) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_BLOCKED);
	CHECK(obtb_ev_stop(&sm) == OBTB_EV_ACT_TEARDOWN && sm.st == OBTB_EV_OFF);
}

/* 0x9F DRIVER_POWER_STATE_FAILURE type 4 (args 4, 0x12c): a power IRP waited 300 s for the PnP lock. The removal / stop of every obtb device joins its worker in a PnP
 * callback, so the sum of the join bounds of the devices (ports 2 and 3 today, up to OBTB_EV_MAX_DEVICES) plus the other bounded steps of a stop must stay far under
 * that limit, whatever the worker is doing. */
static void t_pnp_budget(void)
{
	CHECK(OBTB_PNP_LOCK_LIMIT_MS == 300000u);
	CHECK(OBTB_EV_STOP_MS * OBTB_EV_MAX_DEVICES + OBTB_EV_STOP_OTHER_MS <= OBTB_PNP_LOCK_LIMIT_MS / 2);
	CHECK(OBTB_EV_STOP_MS >= 15000u); /* longer than the longest stop-unaware worker step (a DP release, 2 x 6.5 s) */
}

int main(void)
{
	t_dp_hooks();
	t_settle();
	t_classify();
	t_usb3();
	t_usb3_then_cio();
	t_boot_cable();
	t_late_cable();
	t_moved();
	t_power_down();
	t_blocked();
	t_eject_wait();
	t_eject_again();
	t_pnp_budget();
	if (fails)
		printf("test_obtb_ev: %d failure(s)\n", fails);
	else
		printf("test_obtb_ev: ok\n");
	return fails != 0;
}
