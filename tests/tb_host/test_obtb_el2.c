/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_el2: the driver side of TB_PWR: encoding, status mapping, ABI check, retry policy as deadlines, LSTX level choice; the op / status /
 * state numbers are checked against the EL2 header tbsvc_pwr.h (one ABI, two copies). */
// TB_SOURCES:
// TB_TESTSRC: ../../win/usb/obtb/core/obtb_el2.c ../../win/usb/obtb/core/obtb_seq.c
#include <stdio.h>
#include <string.h>
#include "../../win/usb/obtb/core/obtb_el2.h"
#include "../../win/usb/obtb/core/obtb_seq.h"
#include "tbsvc_pwr.h"
#include "tbsvc_hpm.h"
#include "tbsvc_dart.h"
#include "tbsvc_rc.h"
#include "tbsvc_dpclk.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

/* fake EL2: a script of statuses; records the calls */
static int64_t script[64];
static unsigned nscript, pos;
static uint64_t seen[64][4];
static unsigned nseen;
static uint64_t t100; /* interrupt time, 100 ns */
static unsigned nstall, nsleep;

static void (*hook)(uint64_t r[4]); /* a test's own answer, after the generic one */
static void f_hvc(void *c, uint64_t r[4])
{
	(void)c;
	if (nseen < 64)
		memcpy(seen[nseen++], r, sizeof seen[0]);
	t100 += 1; /* ~100 ns per hypercall */
	r[0] = (uint64_t)(pos < nscript ? script[pos] : 0);
	pos++;
	r[1] = 0x200; /* avail */
	r[2] = r[0] == 0 && seen[nseen - 1][2] == 0 ? ((uint64_t)1 << 48) | 0x1b : 1234 + pos;
	r[3] = 0;
	if (hook)
		hook(r);
}
static uint64_t f_now(void *c) { (void)c; return t100; }
static void f_wait(void *c, uint32_t us)
{
	(void)c;
	if (us <= 50) { nstall++; t100 += (uint64_t)us * 10; }
	else { nsleep++; t100 += 156250; } /* a 1 ms sleep lasts one 15.625 ms tick */
}
static struct obtb_el2 E;
static void reset(void)
{
	memset(&E, 0, sizeof E);
	E.hvc = f_hvc; E.now100ns = f_now; E.wait_us = f_wait; E.port = 2;
	hook = 0;
	nscript = pos = nseen = nstall = nsleep = 0; t100 = 1000000;
}

static void t_abi_numbers(void)
{
	CHECK(OBTB_EL2_FID_PWR == TBSVC_FID(TBSVC_CALL_PWR));
	CHECK(OBTB_EL2_OP_QUERY == TBPWR_OP_QUERY && OBTB_EL2_OP_ACIO == TBPWR_OP_ACIO && OBTB_EL2_OP_EDGE == TBPWR_OP_EDGE);
	CHECK(OBTB_EL2_OP_EDGE_STATUS == TBPWR_OP_EDGE_STATUS && OBTB_EL2_OP_LSTX == TBPWR_OP_LSTX && OBTB_EL2_OP_SETTLE == TBPWR_OP_SETTLE);
	CHECK(OBTB_EL2_OP_RELEASE_PORT == TBPWR_OP_RELEASE_PORT);
	CHECK(OBTB_EL2_LSTX_FUNC1 == TBPWR_LSTX_FUNC1 && OBTB_EL2_LSTX_HOLD_HIGH == TBPWR_LSTX_HOLD_HIGH && OBTB_EL2_LSTX_HOLD_LOW == TBPWR_LSTX_HOLD_LOW);
	CHECK(OBTB_EL2_S_PENDING == TBSVC_PENDING && OBTB_EL2_S_NOSYS == TBSVC_E_NOSYS && OBTB_EL2_S_INVAL == TBSVC_E_INVAL);
	CHECK(OBTB_EL2_S_PORT1 == TBSVC_E_PORT1 && OBTB_EL2_S_PRECOND == TBSVC_E_PRECOND && OBTB_EL2_S_BUSY == TBSVC_E_BUSY);
	CHECK(OBTB_EL2_S_TIMEOUT == TBSVC_E_TIMEOUT && OBTB_EL2_S_HW == TBSVC_E_HW && OBTB_EL2_S_DENIED == TBSVC_E_DENIED);
	CHECK(OBTB_EL2_ST_EDGE_WRITTEN == TBPWR_ST_EDGE_WRITTEN && OBTB_EL2_ST_EDGE_DONE == TBPWR_ST_EDGE_DONE);
	CHECK(OBTB_EL2_ST_PENDING == TBPWR_ST_PENDING && OBTB_EL2_ST_AVAIL == TBPWR_ST_AVAIL && OBTB_EL2_ST_PHY_ON == TBPWR_ST_PHY_ON);
	CHECK(OBTB_EL2_ST_LSTX((uint64_t)TBPWR_LSTX_HOLD_LOW << TBPWR_ST_LSTX_SHIFT) == 3);
	CHECK(OBTB_EL2_ST_ERR((uint64_t)9 << TBPWR_ST_ERR_SHIFT) == 9 && OBTB_EL2_ST_WHY((uint64_t)10 << TBPWR_ST_WHY_SHIFT) == 10);
	CHECK(OBTB_EL2_CAP_ACIO == TBPWR_CAP_ACIO && OBTB_EL2_CAP_EDGE_P2 == TBPWR_CAP_EDGE_P2 && OBTB_EL2_CAP_EDGE_P3 == TBPWR_CAP_EDGE_P3);
	CHECK(OBTB_EL2_CAP_LSTX == TBPWR_CAP_LSTX && OBTB_EL2_CAP_RELEASE == TBPWR_CAP_RELEASE);
	CHECK(OBTB_EL2_EDGE_DEADLINE_US == TBPWR_EDGE_CEIL_US);
}

static void t_encode_and_query(void)
{
	struct obtb_el2_res r;

	reset();
	script[nscript++] = 0;
	CHECK(obtb_el2_query(&E, OBTB_EL2_CAP_ACIO | OBTB_EL2_CAP_EDGE_P2 | OBTB_EL2_CAP_LSTX | OBTB_EL2_CAP_RELEASE, &r) == OBTB_EL2_OK);
	CHECK(seen[0][0] == 0xC6000100u && seen[0][1] == 2 && seen[0][2] == 0 && seen[0][3] == 0);
	CHECK(r.x1 & OBTB_EL2_ST_AVAIL);
	/* port 3 caps without EDGE_P3: the check fails when the driver needs it */
	reset();
	E.port = 3;
	script[nscript++] = 0;
	CHECK(obtb_el2_query(&E, OBTB_EL2_CAP_EDGE_P3, &r) == OBTB_EL2_ABI && seen[0][1] == 3);
	/* image without the service: -1 */
	reset();
	script[nscript++] = -1;
	CHECK(obtb_el2_query(&E, 0, &r) == OBTB_EL2_ABSENT);
	/* status mapping */
	CHECK(obtb_el2_out_of(-2) == OBTB_EL2_BADARG && obtb_el2_out_of(-3) == OBTB_EL2_BADARG && obtb_el2_out_of(-5) == OBTB_EL2_ORDER);
	CHECK(obtb_el2_out_of(-8) == OBTB_EL2_TIMEOUT && obtb_el2_out_of(-9) == OBTB_EL2_HW && obtb_el2_out_of(-6) == OBTB_EL2_UNKNOWN);
	CHECK(obtb_el2_out_of(1) == OBTB_EL2_TIMEOUT && obtb_el2_out_of(7) == OBTB_EL2_UNKNOWN);
	CHECK(!strcmp(obtb_el2_out_name(OBTB_EL2_HW), "hw") && !strcmp(obtb_el2_out_name((enum obtb_el2_out)99), "?"));
}

static void t_until(void)
{
	struct obtb_el2_res r;
	unsigned i;

	/* ACIO on: PENDING, PENDING, OK -> follow-up calls are SETTLE; 2 short stalls */
	reset();
	script[0] = 1; script[1] = 1; script[2] = 0; nscript = 3;
	CHECK(obtb_el2_until(&E, OBTB_EL2_OP_ACIO, 1, OBTB_EL2_OP_SETTLE, OBTB_EL2_PS_DEADLINE_US, &r) == OBTB_EL2_OK);
	CHECK(nseen == 3 && seen[0][2] == OBTB_EL2_OP_ACIO && seen[0][3] == 1 && seen[1][2] == OBTB_EL2_OP_SETTLE && seen[2][2] == OBTB_EL2_OP_SETTLE);
	CHECK(nstall == 2 && nsleep == 0 && E.pending == 2 && E.el2_ticks_max >= 1234);
	/* E_BUSY before acceptance repeats the op itself */
	reset();
	script[0] = -7; script[1] = -7; script[2] = 1; script[3] = 0; nscript = 4;
	CHECK(obtb_el2_until(&E, OBTB_EL2_OP_EDGE, 0, OBTB_EL2_OP_EDGE_STATUS, OBTB_EL2_EDGE_DEADLINE_US, &r) == OBTB_EL2_OK);
	CHECK(seen[1][2] == OBTB_EL2_OP_EDGE && seen[2][2] == OBTB_EL2_OP_EDGE && seen[3][2] == OBTB_EL2_OP_EDGE_STATUS && E.busy == 2);
	/* an error ends at once */
	reset();
	script[0] = 1; script[1] = -8; nscript = 2;
	CHECK(obtb_el2_until(&E, OBTB_EL2_OP_ACIO, 1, OBTB_EL2_OP_SETTLE, OBTB_EL2_PS_DEADLINE_US, &r) == OBTB_EL2_TIMEOUT && nseen == 2);
	reset();
	script[0] = -5; nscript = 1;
	CHECK(obtb_el2_until(&E, OBTB_EL2_OP_EDGE, 0, OBTB_EL2_OP_EDGE_STATUS, OBTB_EL2_EDGE_DEADLINE_US, &r) == OBTB_EL2_ORDER && nseen == 1);
	/* never settles: ends at the 50 ms deadline although every 1 ms sleep lasts 15.6 ms: 5 stalls, then sleeps; ~3-4 sleeps */
	reset();
	for (i = 0; i < 64; i++) script[i] = 1;
	nscript = 64;
	CHECK(obtb_el2_until(&E, OBTB_EL2_OP_ACIO, 1, OBTB_EL2_OP_SETTLE, OBTB_EL2_PS_DEADLINE_US, &r) == OBTB_EL2_TIMEOUT);
	CHECK(nstall == 5 && nsleep >= 3 && nsleep <= 4);
	CHECK(t100 - 1000000 >= 500000 && t100 - 1000000 < 500000 + 156250 + 1000);
	/* edge: 200 ms deadline */
	reset();
	for (i = 0; i < 64; i++) script[i] = 1;
	nscript = 64;
	CHECK(obtb_el2_until(&E, OBTB_EL2_OP_EDGE, 0, OBTB_EL2_OP_EDGE_STATUS, OBTB_EL2_EDGE_DEADLINE_US, &r) == OBTB_EL2_TIMEOUT);
	CHECK(t100 - 1000000 >= 2000000 && t100 - 1000000 < 2000000 + 156250 + 1000);
	/* busy for ever: E_BUSY outcome at the deadline */
	reset();
	for (i = 0; i < 64; i++) script[i] = -7;
	nscript = 64;
	CHECK(obtb_el2_until(&E, OBTB_EL2_OP_ACIO, 1, OBTB_EL2_OP_SETTLE, OBTB_EL2_PS_DEADLINE_US, &r) == OBTB_EL2_BUSY);
}

/* P2c: TB_DART / TB_RC ids and ops against the EL2 headers, and the resumable-call helper */
static void t_dart_rc(void)
{
	struct obtb_el2_res r;
	unsigned i;

	CHECK(OBTB_EL2_FID_DART == TBSVC_FID(TBSVC_CALL_DART) && OBTB_EL2_FID_RC == TBSVC_FID(TBSVC_CALL_RC));
	CHECK(OBTB_EL2_DART_QUERY == TBDART_OP_QUERY && OBTB_EL2_DART_INSTALL == TBDART_OP_INSTALL && OBTB_EL2_DART_REMOVE == TBDART_OP_REMOVE);
	CHECK(OBTB_EL2_DART_STATUS == TBDART_OP_STATUS);
	CHECK(OBTB_EL2_RC_QUERY == TBRC_OP_QUERY && OBTB_EL2_RC_PCIE == TBRC_OP_PCIE && OBTB_EL2_RC_MSI == TBRC_OP_MSI && OBTB_EL2_RC_P0STAT == TBRC_OP_P0STAT);
	/* the fid of the instance goes out in x0; the PWR default stays */
	reset();
	E.fid = OBTB_EL2_FID_DART;
	script[0] = 0; nscript = 1;
	CHECK(obtb_el2_call(&E, OBTB_EL2_DART_INSTALL, 0, &r) == 0 && seen[0][0] == OBTB_EL2_FID_DART && seen[0][1] == 2 && seen[0][2] == 1);
	reset();
	script[0] = 0; nscript = 1;
	obtb_el2_call(&E, OBTB_EL2_OP_QUERY, 0, &r);
	CHECK(seen[0][0] == OBTB_EL2_FID_PWR);
	/* PENDING x3 then OK: the same op and arg every time, 10 us stalls only, no sleep */
	reset();
	E.fid = OBTB_EL2_FID_DART;
	script[0] = 1; script[1] = 1; script[2] = 1; script[3] = 0; nscript = 4;
	CHECK(obtb_el2_until_same(&E, OBTB_EL2_DART_INSTALL, 0, 10, 100000, &r) == OBTB_EL2_OK);
	CHECK(nseen == 4 && nstall == 3 && nsleep == 0);
	for (i = 0; i < 4; i++)
		CHECK(seen[i][0] == OBTB_EL2_FID_DART && seen[i][2] == OBTB_EL2_DART_INSTALL && seen[i][3] == 0);
	/* the RC gate: arg kept, PWR wait policy (5 stalls then sleeps) */
	reset();
	E.fid = OBTB_EL2_FID_RC;
	for (i = 0; i < 7; i++) script[i] = 1;
	script[7] = 0; nscript = 8;
	CHECK(obtb_el2_until_same(&E, OBTB_EL2_RC_PCIE, 1, 0, OBTB_EL2_PS_DEADLINE_US, &r) == OBTB_EL2_OK);
	CHECK(nseen == 8 && nstall == 5 && nsleep == 2 && seen[7][2] == OBTB_EL2_RC_PCIE && seen[7][3] == 1);
	/* an error ends at once; never finishing ends at the deadline; E_BUSY alone ends BUSY */
	reset();
	E.fid = OBTB_EL2_FID_RC;
	script[0] = 1; script[1] = -5; nscript = 2;
	CHECK(obtb_el2_until_same(&E, OBTB_EL2_RC_MSI, 1, 0, 50000, &r) == OBTB_EL2_ORDER && nseen == 2);
	reset();
	for (i = 0; i < 64; i++) script[i] = 1;
	nscript = 64;
	CHECK(obtb_el2_until_same(&E, OBTB_EL2_RC_PCIE, 1, 0, 50000, &r) == OBTB_EL2_TIMEOUT);
	reset();
	for (i = 0; i < 64; i++) script[i] = -7;
	nscript = 64;
	CHECK(obtb_el2_until_same(&E, OBTB_EL2_RC_PCIE, 1, 0, 50000, &r) == OBTB_EL2_BUSY);
}

static void t_lstx_levels(void)
{
	CHECK(obtb_el2_hold_for(3) == OBTB_EL2_LSTX_HOLD_HIGH);
	CHECK(obtb_el2_hold_for(2) == OBTB_EL2_LSTX_HOLD_LOW);
	CHECK(obtb_el2_hold_for(0x10000002u) == OBTB_EL2_LSTX_HOLD_LOW);
	CHECK(obtb_el2_m3ctrl_for(OBTB_EL2_LSTX_HOLD_LOW) == 2 && obtb_el2_m3ctrl_for(OBTB_EL2_LSTX_HOLD_HIGH) == 3 && obtb_el2_m3ctrl_for(0) == 3);
	CHECK(obtb_el2_stale_hold(OBTB_EL2_LSTX_HOLD_HIGH) == OBTB_EL2_LSTX_HOLD_HIGH && obtb_el2_stale_hold(OBTB_EL2_LSTX_FUNC1) == OBTB_EL2_LSTX_HOLD_LOW);
	CHECK(obtb_el2_stale_hold(0) == OBTB_EL2_LSTX_HOLD_LOW);
}

/* review fixes 2026-12-06 */
static uint64_t tns;
static uint64_t f_ns(void *c) { (void)c; tns += 3000; return tns; } /* 3 us between the two reads around a call */
/* the quiet window (the glue masks the guest's interrupts): an event log checks that both clock reads and the hypercall are inside it */
static char ev[64];
static unsigned nev, quiet;
static void f_hvc_ev(void *c, uint64_t r[4]) { if (nev < 63) ev[nev++] = quiet ? 'H' : 'h'; f_hvc(c, r); }
static uint64_t f_ns_ev(void *c) { if (nev < 63) ev[nev++] = quiet ? 'T' : 't'; return f_ns(c); }
static uint64_t f_qb(void *c) { (void)c; quiet = 1; if (nev < 63) ev[nev++] = '['; return 0x5a; }
static uint64_t f_ns_slow(void *c) { (void)c; tns += 6000; return tns; }
static void f_qe(void *c, uint64_t saved) { (void)c; if (nev < 63) ev[nev++] = saved == 0x5a ? ']' : '?'; quiet = 0; }
static unsigned nrc;
static uint32_t rc0c_v;
static uint32_t f_rc(void *c) { (void)c; nrc++; return rc0c_v; }

static void t_review(void)
{
	struct obtb_el2_res r;
	struct obtb_seq s;
	int steps[4];
	unsigned hold, n, i, owed;

	/* QUERY retries E_BUSY (one lock for every driver) and then checks the ABI */
	reset();
	script[0] = -7; script[1] = -7; script[2] = 0; nscript = 3;
	CHECK(obtb_el2_query(&E, OBTB_EL2_CAP_ACIO, &r) == OBTB_EL2_OK && nseen == 3 && E.busy == 2 && nstall == 2);
	for (i = 0; i < 3; i++)
		CHECK(seen[i][2] == OBTB_EL2_OP_QUERY);
	reset();
	for (i = 0; i < 64; i++) script[i] = -7;
	nscript = 64;
	CHECK(obtb_el2_query(&E, 0, &r) == OBTB_EL2_BUSY);
	CHECK(t100 - 1000000 >= 500000 && t100 - 1000000 < 500000 + 156250 + 1000); /* ends at the 50 ms deadline */
	/* the whole hypercall is timed when the glue has a fine clock; absent clock: nothing measured */
	reset();
	tns = 0;
	E.now_ns = f_ns;
	script[0] = 0; nscript = 1;
	(void)obtb_el2_call(&E, OBTB_EL2_OP_SETTLE, 0, &r);
	CHECK(E.hvc_ns_max == 3000);
	reset();
	script[0] = 0; nscript = 1;
	(void)obtb_el2_call(&E, OBTB_EL2_OP_SETTLE, 0, &r);
	CHECK(E.hvc_ns_max == 0);
	/* P2a follow-up: the timed window runs with the guest's interrupts masked (quiet_begin / quiet_end, the saved state handed back),
	 * so an interrupt or a preemption between the two clock reads no longer counts as EL2 time; the slowest call keeps its op and EL2
	 * ticks */
	reset();
	tns = 0; nev = 0; quiet = 0;
	E.hvc = f_hvc_ev; E.now_ns = f_ns_ev; E.quiet_begin = f_qb; E.quiet_end = f_qe;
	script[0] = 0; script[1] = 1; nscript = 2;
	(void)obtb_el2_call(&E, OBTB_EL2_OP_QUERY, 0, &r);
	(void)obtb_el2_call(&E, OBTB_EL2_OP_EDGE, 0, &r);
	ev[nev] = 0;
	CHECK(strcmp(ev, "[THT][THT]") == 0 && !quiet);
	CHECK(E.hvc_ns_max == 3000 && E.hvc_max_op == OBTB_EL2_OP_QUERY && E.hvc_max_el2 == 0); /* QUERY: x2 is caps, no EL2 ticks */
	script[2] = 0; nscript = 3;
	tns = 0;
	E.now_ns = f_ns_slow; /* a slower call (6 us): op and EL2 ticks of that call */
	(void)obtb_el2_call(&E, OBTB_EL2_OP_SETTLE, 0, &r);
	CHECK(E.hvc_ns_max == 6000 && E.hvc_max_op == OBTB_EL2_OP_SETTLE && E.hvc_max_el2 == r.x2);
	/* without the hooks the call is timed as before (no masking) */
	reset();
	tns = 0; nev = 0;
	E.hvc = f_hvc_ev; E.now_ns = f_ns_ev;
	script[0] = 0; nscript = 1;
	(void)obtb_el2_call(&E, OBTB_EL2_OP_SETTLE, 0, &r);
	ev[nev] = 0;
	CHECK(strcmp(ev, "tht") == 0 && E.hvc_ns_max == 3000);
	/* teardown of a domains step that failed at its QUERY: DOMAINS is owed by the sequence, but no release and no rc read */
	obtb_seq_init(&s);
	obtb_seq_result(&s, 0);  /* phy */
	obtb_seq_result(&s, -1); /* domains failed (QUERY: absent service, refused port, E_BUSY past the deadline) */
	n = obtb_seq_teardown(&s, steps, 4);
	for (owed = 0, i = 0; i < n; i++)
		owed |= steps[i] == OBTB_STEP_DOMAINS;
	CHECK(owed);
	nrc = 0;
	CHECK(obtb_el2_release_plan(0, (s.done >> OBTB_STEP_LSTX) & 1u, f_rc, 0, &hold) == 0 && nrc == 0 && hold == OBTB_EL2_LSTX_HOLD_LOW);
	/* ACIO requested, the edge failed: release, HOLD_LOW, rc+0x0c not read (ACIO may be half way) */
	nrc = 0;
	CHECK(obtb_el2_release_plan(1, 0, f_rc, 0, &hold) == 1 && nrc == 0 && hold == OBTB_EL2_LSTX_HOLD_LOW);
	/* after the LSTX step: rc+0x0c picks the level (3 -> high, 2 -> low) */
	nrc = 0; rc0c_v = 3;
	CHECK(obtb_el2_release_plan(1, 1, f_rc, 0, &hold) == 1 && nrc == 1 && hold == OBTB_EL2_LSTX_HOLD_HIGH);
	rc0c_v = 2;
	CHECK(obtb_el2_release_plan(1, 1, f_rc, 0, &hold) == 1 && nrc == 2 && hold == OBTB_EL2_LSTX_HOLD_LOW);
	/* a release answer that means nothing is held: no service, or E_HW on an unavailable port; E_HW on an available port is a failure */
	CHECK(obtb_el2_nothing_held(OBTB_EL2_ABSENT, 2));
	CHECK(obtb_el2_nothing_held(OBTB_EL2_HW, (uint64_t)11 << 24));
	CHECK(!obtb_el2_nothing_held(OBTB_EL2_HW, OBTB_EL2_ST_AVAIL | 2));
	CHECK(!obtb_el2_nothing_held(OBTB_EL2_TIMEOUT, 0) && !obtb_el2_nothing_held(OBTB_EL2_OK, 0));
}

static void t_hpm_get(void)
{
	uint32_t w = 0, b4 = 0, fl = 0;
	int64_t st = 0;

	CHECK(OBTB_EL2_FID_HPM_GET == TBSVC_FID(TBSVC_CALL_HPM_GET) && OBTB_EL2_S_NODATA == TBSVC_E_NODATA);
	reset();
	script[nscript++] = 0;
	/* f_hvc answers x1 = 0x200, x3 = 0: no word; a real answer comes from the script below */
	CHECK(obtb_el2_hpm_get(&E, &w, &b4, &fl, &st) == 1 && st == 0 && seen[0][0] == 0xC6000101u && seen[0][1] == 2 && E.calls == 1);
	reset();
	script[nscript++] = OBTB_EL2_S_NODATA;
	CHECK(obtb_el2_hpm_get(&E, &w, 0, 0, &st) == 0 && st == OBTB_EL2_S_NODATA);
	reset();
	script[nscript++] = OBTB_EL2_S_NOSYS;
	CHECK(obtb_el2_hpm_get(&E, &w, 0, 0, 0) == 0);
	CHECK(nstall == 0 && nsleep == 0 && nseen == 1); /* no retry, no wait */
}

/* ---- W2: DPX and DP_CLK ---- */
static uint64_t probe_x1[5], probe_x2[5];
static void h_probe(uint64_t r[4])
{
	unsigned d = (unsigned)(seen[nseen - 1][1] >> 16) & 0xff;

	if (r[0] != 0 || (seen[nseen - 1][1] & 0xffff) != 0 || d > 4)
		return;
	r[1] = probe_x1[d];
	r[2] = probe_x2[d];
	r[3] = 0;
}

static void t_dpx_numbers(void)
{
	CHECK(OBTB_EL2_FID_DCP_FLIP == 0xC6000007u && OBTB_EL2_FID_DPCLK == 0xC6000107u && OBTB_EL2_FID_DPCLK == TBSVC_FID(TBSVC_CALL_DPCLK));
	CHECK(OBTB_EL2_DPCLK_QUERY == TBSVC_DPCLK_QUERY && OBTB_EL2_DPCLK_SET == TBSVC_DPCLK_SET && OBTB_EL2_DPCLK_STATUS == TBSVC_DPCLK_STATUS);
	CHECK(OBTB_EL2_DPX_OP_TUNNEL == 8 && OBTB_EL2_DPX_OP_CALL_GET == 9 && OBTB_EL2_DPX_OP_REPLY == 10 && OBTB_EL2_DPX_E_NO_PIPE == -7);
	/* the EL2 side (dcpx_svc_core.h) is compared by tests/dbg_host/check_ob_dcpx.sh part E */
}

static void t_dpx_encode(void)
{
	struct obtb_el2_res r;
	unsigned d = 99, stage = 99;
	uint64_t word = 0;

	/* PROBE(2): x1 = 0 | 2 << 16 */
	reset();
	script[nscript++] = 0;
	CHECK(obtb_el2_dpx_call(&E, OBTB_EL2_DPX_OP_PROBE, 2, 0, 0, &r) == 0);
	CHECK(seen[0][0] == 0xC6000007u && seen[0][1] == 0x20000u && seen[0][2] == 0 && seen[0][3] == 0 && E.calls == 1);
	/* tunnel up, display 0, port 2, k 0: x2 = 2 | 1 << 16, x3 = cookie */
	reset();
	script[nscript++] = 0;
	CHECK(obtb_el2_dpx_tunnel(&E, 2, 0, 1, 0, 0, 0x0000000000030201ull, &d, &stage, &word) == 0);
	CHECK(seen[0][0] == 0xC6000007u && seen[0][1] == 8 && seen[0][2] == 0x10002u && seen[0][3] == 0x30201u);
	CHECK(d == 0x200 && stage == 1235 && word == 0); /* f_hvc: x1 0x200, x2 1234 + pos */
	/* down, display 3, port 3, k 1: x2 = 3 | 1 << 8 | 0 << 16, x1 = 8 | 3 << 16 */
	reset();
	script[nscript++] = 0;
	CHECK(obtb_el2_dpx_tunnel(&E, 3, 1, 0, 3, 0, 0, 0, 0, 0) == 0);
	CHECK(seen[0][1] == 0x30008u && seen[0][2] == 0x103u && seen[0][3] == 0);
	/* the answer is not touched on an error */
	reset();
	d = 77;
	script[nscript++] = OBTB_EL2_DPX_E_NO_PIPE;
	CHECK(obtb_el2_dpx_tunnel(&E, 2, 0, 1, 0, 0, 0, &d, &stage, &word) == OBTB_EL2_DPX_E_NO_PIPE && d == 77 && nseen == 1 && nstall == 0);
	/* no service: -1 at once, no retry */
	reset();
	script[nscript++] = -1;
	CHECK(obtb_el2_dpx_tunnel(&E, 2, 0, 1, 0, 0, 0, &d, &stage, &word) == -1 && nseen == 1);
}

static void t_dpx_busy(void)
{
	unsigned i;

	/* E_BUSY (-4) twice, then OK: three calls, two stalls, same arguments each time */
	reset();
	script[0] = -4; script[1] = -4; script[2] = 0; nscript = 3;
	CHECK(obtb_el2_dpx_tunnel(&E, 2, 0, 1, 1, 0, 7, 0, 0, 0) == 0 && nseen == 3 && nstall == 2 && nsleep == 0 && E.busy == 2);
	CHECK(!memcmp(seen[0], seen[1], sizeof seen[0]) && !memcmp(seen[1], seen[2], sizeof seen[0]));
	/* stalls, then sleeps, and the 50 ms deadline ends it with BUSY: a 1 ms sleep lasts 15.625 ms here, so 4 sleeps pass 50 ms */
	reset();
	for (i = 0; i < 64; i++)
		script[i] = -4;
	nscript = 64;
	CHECK(obtb_el2_dpx_tunnel(&E, 2, 0, 1, 0, 0, 0, 0, 0, 0) == OBTB_EL2_DPX_E_BUSY);
	CHECK(nstall == OBTB_EL2_STALLS && nsleep >= 3 && nsleep <= 4 && nseen == nstall + nsleep + 1);
	CHECK(t100 - 1000000 >= (uint64_t)OBTB_EL2_DPX_DEADLINE_US * 10 && t100 - 1000000 < (uint64_t)OBTB_EL2_DPX_DEADLINE_US * 10 + 200000);
}

static void h_get(uint64_t r[4]) { r[1] = (5u) | (6u << 16) | (1u << 31); r[2] = 0x1e; r[3] = 0xd0d1; }
static void h_get_empty(uint64_t r[4]) { r[1] = 0; r[2] = 77; r[3] = 78; }
static void h_ack(uint64_t r[4]) { r[1] = 0x5; r[2] = 3; r[3] = 9; }

static void t_dpx_w2b(void)
{
	unsigned d = 99, stage = 99, mask = 99, queued = 99, tag = 99, id = 99;
	uint64_t word = 0, value = 0, drive = 0;

	/* tunnel flags: FWD = bit 24 of x2, flags 0 is the W2 encoding */
	reset();
	script[nscript++] = 0;
	CHECK(obtb_el2_dpx_tunnel(&E, 3, 1, 1, 0, OBTB_EL2_DPX_TUN_FLAG_FWD, 0x77, &d, &stage, &word) == 0);
	CHECK(seen[0][1] == 8 && seen[0][2] == (3u | (1u << 8) | (1u << 16) | (1u << 24)) && seen[0][3] == 0x77);
	CHECK(OBTB_EL2_DPX_TUN_FLAGS_SHIFT == 24 && OBTB_EL2_DPX_TUN_FLAG_FWD == 1);
	/* EV_ACK: op 11, display 0, x2 = port; x1 mask, x2 queued; no retry on an error */
	reset();
	hook = h_ack;
	script[nscript++] = 0;
	CHECK(obtb_el2_dpx_ev_ack(&E, 3, &mask, &queued) == 0 && mask == 5 && queued == 3);
	CHECK(nseen == 1 && seen[0][0] == 0xC6000007u && seen[0][1] == 11 && seen[0][2] == 3 && seen[0][3] == 0 && E.calls == 1);
	reset();
	mask = 99; queued = 99;
	script[nscript++] = OBTB_EL2_DPX_E_INVALID;
	CHECK(obtb_el2_dpx_ev_ack(&E, 2, &mask, &queued) == OBTB_EL2_DPX_E_INVALID && mask == 99 && queued == 99 && nseen == 1 && nstall == 0 && nsleep == 0);
	reset();
	script[nscript++] = 0;
	CHECK(obtb_el2_dpx_ev_ack(&E, 2, 0, 0) == 0 && seen[0][2] == 2);
	/* CALL_GET: op 9, display d; x1 = tag | id << 16 | 1 << 31 */
	reset();
	hook = h_get;
	script[nscript++] = 0;
	CHECK(obtb_el2_dpx_get(&E, 2, &tag, &id, &value, &drive) == 1 && tag == 5 && id == 6 && value == 0x1e && drive == 0xd0d1);
	CHECK(nseen == 1 && seen[0][1] == (9u | (2u << 16)) && seen[0][2] == 0 && seen[0][3] == 0);
	reset();
	hook = h_get_empty;
	tag = 99; value = 99;
	script[nscript++] = 0;
	CHECK(obtb_el2_dpx_get(&E, 1, &tag, &id, &value, &drive) == 0 && tag == 99 && value == 99);
	reset();
	script[nscript++] = -5;
	CHECK(obtb_el2_dpx_get(&E, 1, &tag, &id, &value, &drive) == -5 && nseen == 1);
	/* REPLY: op 10, display d, x2 = tag | rc << 16, x3 = value */
	reset();
	script[nscript++] = 0;
	CHECK(obtb_el2_dpx_reply(&E, 3, 0x0a, 1, 0x1e) == 0);
	CHECK(seen[0][0] == 0xC6000007u && seen[0][1] == (10u | (3u << 16)) && seen[0][2] == (0x0au | (1u << 16)) && seen[0][3] == 0x1e);
	reset();
	script[nscript++] = OBTB_EL2_DPX_E_INVALID;
	CHECK(obtb_el2_dpx_reply(&E, 1, 0xffff, 0, 0) == OBTB_EL2_DPX_E_INVALID && seen[0][2] == 0xffffu && nseen == 1);
}

static void t_dpx_free_pipes(void)
{
	unsigned n = 99;
	unsigned i;

	/* PROBE(0) without the displays cap: 0, and no PROBE(1..4) is sent */
	reset();
	hook = h_probe;
	memset(probe_x1, 0, sizeof probe_x1); memset(probe_x2, 0, sizeof probe_x2);
	probe_x1[0] = 0x3ff; /* bit 10 clear */
	script[nscript++] = 0;
	CHECK(obtb_el2_dpx_free_pipes(&E, &n) == 0 && n == 0 && nseen == 1);
	/* no service: -1, n 0 */
	reset();
	n = 99;
	script[nscript++] = -1;
	CHECK(obtb_el2_dpx_free_pipes(&E, &n) == -1 && n == 0 && nseen == 1);
	/* sessions: 1 attached free, 2 attached + bound, 3 dead, 4 modeset free; 3 also ATTACHING (state 1) is not counted */
	reset();
	hook = h_probe;
	for (i = 0; i < 64; i++)
		script[i] = 0;
	nscript = 64;
	probe_x1[0] = 1u << 10;
	probe_x1[1] = 1; probe_x2[1] = OBTB_EL2_DPX_ST_ATTACHED;
	probe_x1[2] = 1 | OBTB_EL2_DPX_PROBE_BOUND | (3u << 8); probe_x2[2] = OBTB_EL2_DPX_ST_LINKED;
	probe_x1[3] = 8; probe_x2[3] = OBTB_EL2_DPX_ST_DEAD;
	probe_x1[4] = 7; probe_x2[4] = OBTB_EL2_DPX_ST_MODESET | (5u << 8);
	CHECK(obtb_el2_dpx_free_pipes(&E, &n) == 0 && n == 2 && nseen == 5);
	CHECK(seen[1][1] == (0u | 1u << 16) && seen[4][1] == (0u | 4u << 16) && seen[0][1] == 0);
	probe_x2[3] = 1; /* ATTACHING */
	probe_x2[1] = 0; /* ABSENT */
	CHECK(obtb_el2_dpx_free_pipes(&E, &n) == 0 && n == 1);
	/* probe words come back through obtb_el2_dpx_probe */
	{
		uint64_t a = 0, b = 0, c = 5;

		reset();
		hook = h_probe;
		script[nscript++] = 0;
		probe_x1[2] = 0x11; probe_x2[2] = 0x22;
		CHECK(obtb_el2_dpx_probe(&E, 2, &a, &b, &c) == 0 && a == 0x11 && b == 0x22 && c == 0 && seen[0][1] == 0x20000u);
	}
}

static void t_dpclk(void)
{
	uint64_t r[3] = {0, 0, 0};

	/* QUERY port 2: x1 = 2, x2 = 0, x3 = 0 */
	reset();
	script[nscript++] = 0;
	CHECK(obtb_el2_dpclk(&E, 2, OBTB_EL2_DPCLK_QUERY, 0, 0, r) == OBTB_EL2_OK);
	CHECK(seen[0][0] == 0xC6000107u && seen[0][1] == 2 && seen[0][2] == 0 && seen[0][3] == 0 && nseen == 1);
	CHECK(r[0] == 0x200 && r[1] == (((uint64_t)1 << 48) | 0x1b)); /* f_hvc's QUERY answer: x2 = caps */
	/* SET port 3, pclk 1, rate 0x14: x3 = 1 | 0x14 << 8; PENDING, then STATUS (x2 = 2, x3 = 0) until OK */
	reset();
	E.port = 2; /* the instance's own port is left alone */
	script[0] = 1; script[1] = 1; script[2] = 0; nscript = 3;
	CHECK(obtb_el2_dpclk(&E, 3, OBTB_EL2_DPCLK_SET, 1, 0x14, r) == OBTB_EL2_OK);
	CHECK(seen[0][0] == 0xC6000107u && seen[0][1] == 3 && seen[0][2] == 1 && seen[0][3] == 0x1401u);
	CHECK(seen[1][1] == 3 && seen[1][2] == 2 && seen[1][3] == 0 && seen[2][2] == 2 && nseen == 3 && nstall == 2);
	CHECK(E.port == 2 && E.fid == 0 && E.calls == 3 && E.pending == 2);
	/* the TB_PWR tick statistics are not touched by this service */
	CHECK(E.el2_ticks_max == 0 && E.hvc_ns_max == 0);
	/* E_BUSY before the job started repeats the SET */
	reset();
	script[0] = -7; script[1] = 1; script[2] = 0; nscript = 3;
	CHECK(obtb_el2_dpclk(&E, 2, OBTB_EL2_DPCLK_SET, 1, 6, r) == OBTB_EL2_OK && seen[1][2] == 1 && seen[1][3] == 0x601u && seen[2][2] == 2);
	/* PENDING forever: the 30 ms deadline ends it with TIMEOUT (a sleep is 15.625 ms here) */
	reset();
	{
		unsigned i;

		for (i = 0; i < 64; i++)
			script[i] = 1;
		nscript = 64;
	}
	CHECK(obtb_el2_dpclk(&E, 2, OBTB_EL2_DPCLK_SET, 1, 0x0a, r) == OBTB_EL2_TIMEOUT);
	CHECK(nseen >= 7 && nseen <= 12 && nsleep >= 1 && nsleep <= 3 && seen[nseen - 1][2] == 2);
	CHECK(t100 - 1000000 >= (uint64_t)OBTB_EL2_DPCLK_DEADLINE_US * 10 && t100 - 1000000 < (uint64_t)OBTB_EL2_DPCLK_DEADLINE_US * 10 + 200000);
	/* STATUS alone repeats while PENDING */
	reset();
	script[0] = 1; script[1] = 0; nscript = 2;
	CHECK(obtb_el2_dpclk(&E, 2, OBTB_EL2_DPCLK_STATUS, 5, 5, 0) == OBTB_EL2_OK && seen[0][2] == 2 && seen[0][3] == 0 && seen[1][2] == 2);
	/* errors map: E_PRECOND (-5) -> ORDER, E_DENIED (-4) -> BADARG, E_HW -> HW; no service -> ABSENT */
	reset(); script[0] = -5; nscript = 1;
	CHECK(obtb_el2_dpclk(&E, 2, OBTB_EL2_DPCLK_SET, 1, 6, r) == OBTB_EL2_ORDER && nseen == 1);
	reset(); script[0] = -9; nscript = 1;
	CHECK(obtb_el2_dpclk(&E, 2, OBTB_EL2_DPCLK_QUERY, 0, 0, r) == OBTB_EL2_HW);
	reset(); script[0] = -1; nscript = 1;
	CHECK(obtb_el2_dpclk(&E, 2, OBTB_EL2_DPCLK_QUERY, 0, 0, r) == OBTB_EL2_ABSENT && nseen == 1);
}

static void t_hpm_select(void)
{
	CHECK(obtb_hpm_want_registry(1) == 0 && obtb_hpm_want_registry(0) == 1);
	CHECK(obtb_hpm_select(1, 1, 1) == OBTB_HPM_EL2); /* a stale registry value never wins over the EL2 word */
	CHECK(obtb_hpm_select(1, 0, 1) == OBTB_HPM_NOT_CONNECTED);
	CHECK(obtb_hpm_select(0, 0, 1) == OBTB_HPM_REGISTRY);
	CHECK(obtb_hpm_select(0, 0, 0) == OBTB_HPM_NONE);
}

int main(void)
{
	t_hpm_select();
	t_hpm_get();
	t_abi_numbers();
	t_encode_and_query();
	t_until();
	t_dart_rc();
	t_lstx_levels();
	t_review();
	t_dpx_numbers();
	t_dpx_encode();
	t_dpx_busy();
	t_dpx_free_pipes();
	t_dpx_w2b();
	t_dpclk();
	if (fails)
		printf("test_obtb_el2: %d failures\n", fails);
	else
		printf("test_obtb_el2: ok\n");
	return fails != 0;
}
