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
#define W_NONE 0u
#define W_TBT3 0x00010001u /* connected, R16 TBT3 */

static void t_classify(void)
{
	CHECK(obtb_ev_cable_of(W_TS5) == OBTB_EV_CABLE_CIO);
	CHECK(obtb_ev_cable_of(W_TBT3) == OBTB_EV_CABLE_CIO);
	CHECK(obtb_ev_cable_of(W_USB) == OBTB_EV_CABLE_OTHER);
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
	CHECK(obtb_ev_hpm(&sm, W_USB) == OBTB_EV_ACT_NONE && sm.st == OBTB_EV_WAIT_CABLE && sm.n_other == 1);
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
	CHECK(obtb_ev_hpm(&sm, W_USB) == OBTB_EV_ACT_TEARDOWN && sm.cable_gone);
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

int main(void)
{
	t_dp_hooks();
	t_classify();
	t_boot_cable();
	t_late_cable();
	t_power_down();
	t_blocked();
	if (fails)
		printf("test_obtb_ev: %d failure(s)\n", fails);
	else
		printf("test_obtb_ev: ok\n");
	return fails != 0;
}
