/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: tbsvc_dpclk.c tbsvc.c tbsvc_allow.c tbsvc_allow_t6050.c dpclk_allow_t6050.c dp_phyclk.c
/* Host test of the DP_CLK call (TB_SVC call 7, tbsvc_dpclk.c) behind the real dispatcher, the real dpclk allow table and dp_phyclk.c, over a
 * fake MMIO and a fake clock. Addresses and words are typed by hand from the dpclk table and the W0 reads (ClkGenSOC atc2 dp0 0x280000068,
 * ATC2_COMMON_DP_0 0x2883000d8 = 0x2ff, atc-phy2 r39 0x383200000); the CFG_BLK switch semantics on atc2 are INFERRED from atc1. */
#include <stdio.h>
#include <string.h>
#include "tbsvc_dpclk.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
#define CHECKEQ(a, b) do { unsigned long long a_ = (unsigned long long)(a), b_ = (unsigned long long)(b); if (a_ != b_) { printf("FAIL line %d: %s = 0x%llx, want 0x%llx\n", __LINE__, #a, a_, b_); fails++; } } while (0)

#define CLK2 0x280000068ull   /* ClkGenSOC atc2 dp0 */
#define PS2 0x2883000d8ull    /* ATC2_COMMON_DP_0 */
#define CFG2 0x383200000ull   /* atc-phy2 r39 */
#define CLK1 0x280000058ull
#define PS1 0x2883000b8ull
#define CFG1 0x2ab200000ull

#define NA 16
static struct { uint64_t a; uint32_t v; } M[NA];
static unsigned nm;
static struct { uint64_t a; uint32_t v; } WL[64];
static unsigned nwl;
static unsigned nacc;
static uint64_t now;
static int stuck, bound_p3, lockheld, pwrheld;

static uint32_t *slot(uint64_t a)
{
	unsigned i;
	for (i = 0; i < nm; i++) if (M[i].a == a) return &M[i].v;
	M[nm].a = a; M[nm].v = 0;
	return &M[nm++].v;
}
static uint32_t f_rd(void *c, uint64_t a) { (void)c; nacc++; return *slot(a); }
static void f_wr(void *c, uint64_t a, uint32_t v)
{
	(void)c; nacc++;
	WL[nwl].a = a; WL[nwl++].v = v;
	*slot(a) = v;
	if (a == CLK2 || a == CLK1)
		*slot(a) = stuck ? (v | (1u << 30)) : (v & ~(1u << 30));
	if (a == CFG2 + 0x18 || a == CFG1 + 0x18) /* the status follows the enable */
		*slot(a + 4) = (*slot(a + 4) & ~2u) | (v & 2u);
}
static uint64_t f_now(void *c) { (void)c; return now; }
static int f_try(void *c, unsigned p) { (void)c; (void)p; return !lockheld; }
static void f_unl(void *c, unsigned p) { (void)c; (void)p; }
static int pwrtaken;
static int f_ptry(void *c) { (void)c; if (pwrheld || pwrtaken) return 0; pwrtaken = 1; return 1; }
static void f_punl(void *c) { (void)c; pwrtaken = 0; }
static int f_bound(void *c, unsigned p, unsigned k) { (void)c; return p == 3 && k == 0 && bound_p3; }

static const struct tbsvc_dpclk_hw HW = {0, f_rd, f_wr, f_now, f_try, f_unl, f_ptry, f_punl, f_bound};
static struct tbsvc S;
static struct tbsvc_dpclk D;

static void setup(void)
{
	struct tb_pclk_cfg c;
	nm = 0; nwl = 0; nacc = 0; now = 1000; stuck = 0; bound_p3 = 0; lockheld = 0; pwrheld = 0; pwrtaken = 0;
	tbsvc_init(&S, 0, tbsvc_default_tabs(), 0);
	tbsvc_dpclk_init(&D, &HW);
	tbsvc_register(&S, TBSVC_CALL_DPCLK, tbsvc_dpclk_handler, &D);
	tbsvc_dpclk_cfg(2, &c); tbsvc_dpclk_enable(&D, 2, &c);
	tbsvc_dpclk_cfg(3, &c); tbsvc_dpclk_enable(&D, 3, &c);
	tbsvc_state_set(&S, 3, TBSVC_PRE_ATC_PS, 0);
	*slot(PS2) = 0x2ff;
	*slot(CLK2) = 0x80100000u;
	*slot(CFG2 + 0x14) = 0xa5001001u;
	*slot(CFG2 + 0x18) = 0x0000000fu;
	*slot(CFG2 + 0x1c) = 0x0000000fu;
}

static int64_t call(unsigned port, unsigned op, uint64_t x3, uint64_t r[4])
{
	uint64_t a[4] = {port, op, x3, 0};
	nacc = 0;
	return tbsvc_dispatch(&S, TBSVC_FID(TBSVC_CALL_DPCLK), a, r);
}

int main(void)
{
	uint64_t r[4];
	struct tb_pclk_cfg c;
	unsigned i, n;

	/* the table's addresses of a port, typed by hand */
	CHECK(tbsvc_dpclk_cfg(3, &c));
	CHECKEQ(c.atc, 2); CHECKEQ(c.clkgen, 0x280000000ull); CHECKEQ(c.cfgblk, CFG2);
	CHECKEQ(c.ps_dp[0], 0x2883000d8ull); CHECKEQ(c.ps_dp[1], 0x2883000e0ull); CHECKEQ(c.ps_dp[2], 0x2883000e8ull); CHECKEQ(c.ps_dp[3], 0x2883000f0ull);
	CHECK(tbsvc_dpclk_cfg(2, &c));
	CHECKEQ(c.atc, 1); CHECKEQ(c.cfgblk, CFG1); CHECKEQ(c.ps_dp[0], PS1); CHECKEQ(c.ps_dp[3], 0x2883000d0ull);
	CHECK(!tbsvc_dpclk_cfg(1, &c));
	CHECK(!tbsvc_dpclk_cfg(4, &c));

	/* QUERY port 3: the five words in the three results, read only */
	setup();
	CHECKEQ(call(3, TBSVC_DPCLK_QUERY, 0, r), TBSVC_OK);
	CHECKEQ(r[1], 0x2ffull | 0x80100000ull << 32);
	CHECKEQ(r[2], 0xa5001001ull | 0x0full << 32);
	CHECKEQ(r[3], 0x0full | 0ull << 32);
	CHECKEQ(nacc, 5); CHECKEQ(nwl, 0);
	/* QUERY needs the ATC power state; port 2 without it, and a port the init refused */
	CHECKEQ(call(2, TBSVC_DPCLK_QUERY, 0, r), TBSVC_E_PRECOND);
	CHECKEQ(nacc, 0);
	D.p[0].avail = 0;
	CHECKEQ(call(2, TBSVC_DPCLK_QUERY, 0, r), TBSVC_E_HW);
	CHECKEQ(nacc, 0);

	/* port 1 is refused by the dispatcher, the handler is not reached */
	setup();
	n = D.calls;
	CHECKEQ(call(1, TBSVC_DPCLK_QUERY, 0, r), TBSVC_E_PORT1);
	CHECKEQ(D.calls, n); CHECKEQ(nacc, 0);
	CHECKEQ(call(4, TBSVC_DPCLK_QUERY, 0, r), TBSVC_E_INVAL);
	CHECKEQ(D.calls, n);

	/* SET 0 then STATUS until OK writes exactly the atc-phy2 switch-off words; every call <= 3 accesses (STATUS <= 2) */
	setup();
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1 | 0 << 8, r), TBSVC_PENDING);
	CHECK(nacc <= 3);
	CHECKEQ(nwl, 0);
	for (i = 0, n = 0; i < 10; i++) {
		int64_t st = call(3, TBSVC_DPCLK_STATUS, 0, r);
		CHECK(nacc <= 2);
		if (st == TBSVC_OK) { n = 1; break; }
		CHECKEQ(st, TBSVC_PENDING);
	}
	CHECKEQ(n, 1);
	CHECKEQ(r[1], 0);
	CHECKEQ(nwl, 2);
	CHECKEQ(WL[0].a, CFG2 + 0x14); CHECKEQ(WL[0].v, 0xa5000007u);
	CHECKEQ(WL[1].a, CFG2 + 0x18); CHECKEQ(WL[1].v, 0x0du);
	CHECKEQ(call(3, TBSVC_DPCLK_STATUS, 0, r), TBSVC_OK); /* repeated, no access */
	CHECKEQ(nacc, 0);
	CHECKEQ(D.ok, 2); CHECKEQ(D.denied, 0); /* the finishing STATUS and the repeat */

	/* rate 0x14: E_PRECOND unbound, then bound: source write, switch on */
	setup();
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1 | 0x14 << 8, r), TBSVC_E_PRECOND);
	CHECKEQ(nacc, 0);
	bound_p3 = 1;
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1 | 0x14 << 8, r), TBSVC_PENDING);
	CHECK(nacc <= 3);
	CHECKEQ(nwl, 1);
	CHECKEQ(WL[0].a, CLK2); CHECKEQ(WL[0].v, 0x88100000u);
	for (i = 0, n = 0; i < 10; i++) {
		int64_t st = call(3, TBSVC_DPCLK_STATUS, 0, r);
		CHECK(nacc <= 2);
		if (st == TBSVC_OK) { n = 1; break; }
	}
	CHECKEQ(n, 1);
	CHECKEQ(r[1], 0x14);
	CHECKEQ(nwl, 3);
	CHECKEQ(WL[1].a, CFG2 + 0x14); CHECKEQ(WL[1].v, 0xa5000001u);
	CHECKEQ(WL[2].a, CFG2 + 0x18); CHECKEQ(WL[2].v, 0x0fu | 2u);

	/* pclk 3, rate 0x81 / 0x07, bits above 16: E_INVAL, nothing touched; bad op */
	setup();
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 3 | 0x14 << 8, r), TBSVC_E_INVAL);
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1 | 0x81 << 8, r), TBSVC_E_INVAL);
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1 | 0x07 << 8, r), TBSVC_E_INVAL);
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1 | 1ull << 16, r), TBSVC_E_INVAL);
	CHECKEQ(call(3, 3, 0, r), TBSVC_E_INVAL);
	CHECKEQ(nacc, 0); CHECKEQ(nwl, 0);
	CHECKEQ(call(3, TBSVC_DPCLK_STATUS, 0, r), TBSVC_E_PRECOND); /* no job yet */

	/* no ATC power state: E_PRECOND, no access (port 2 has none) */
	CHECKEQ(call(2, TBSVC_DPCLK_SET, 1, r), TBSVC_E_PRECOND);
	CHECKEQ(nacc, 0);

	/* PS gate not on: E_HW, no write */
	setup();
	*slot(PS2) = 0x20f;
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1, r), TBSVC_E_HW);
	CHECKEQ(nwl, 0);

	/* SET during a job: E_BUSY; after the job a new SET is accepted */
	setup();
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1, r), TBSVC_PENDING);
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1, r), TBSVC_E_BUSY);
	CHECKEQ(nacc, 0);
	for (i = 0; i < 10 && call(3, TBSVC_DPCLK_STATUS, 0, r) == TBSVC_PENDING; i++) ;
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1, r), TBSVC_PENDING);
	/* a held port lock: E_BUSY, nothing done */
	lockheld = 1;
	CHECKEQ(call(3, TBSVC_DPCLK_STATUS, 0, r), TBSVC_E_BUSY);
	CHECKEQ(nacc, 0);

	/* the TB_PWR lock held (a PWR call is changing the ATC power state): every op answers E_BUSY, no access, the port lock is given back, the
	 * PWR lock is not taken by the refused call; once free the same call goes through and both locks are released again */
	setup();
	pwrheld = 1;
	CHECKEQ(call(3, TBSVC_DPCLK_QUERY, 0, r), TBSVC_E_BUSY); CHECKEQ(nacc, 0);
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1, r), TBSVC_E_BUSY); CHECKEQ(nacc, 0); CHECKEQ(nwl, 0);
	CHECKEQ(call(3, TBSVC_DPCLK_STATUS, 0, r), TBSVC_E_BUSY); CHECKEQ(nacc, 0);
	CHECKEQ(D.busy, 3); CHECKEQ(pwrtaken, 0);
	pwrheld = 0;
	CHECKEQ(call(3, TBSVC_DPCLK_QUERY, 0, r), TBSVC_OK);
	CHECKEQ(pwrtaken, 0); /* released */
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1, r), TBSVC_PENDING);
	CHECKEQ(pwrtaken, 0);
	lockheld = 1; /* the port lock refused first: the PWR lock is not taken */
	CHECKEQ(call(3, TBSVC_DPCLK_STATUS, 0, r), TBSVC_E_BUSY);
	CHECKEQ(pwrtaken, 0);
	lockheld = 0;

	/* SET with rate 0 needs no tunnel (the guest sends it before the bind): accepted unbound, as documented in do_set */
	setup();
	bound_p3 = 0;
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1 | 0 << 8, r), TBSVC_PENDING);

	/* b30 stuck: E_TIMEOUT once the 8 ms ceiling passed on the caller's clock, no write after, repeated */
	setup();
	bound_p3 = 1; stuck = 1;
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1 | 0x14 << 8, r), TBSVC_PENDING);
	CHECKEQ(nwl, 1);
	now += 7999;
	CHECKEQ(call(3, TBSVC_DPCLK_STATUS, 0, r), TBSVC_PENDING);
	now += 1;
	CHECKEQ(call(3, TBSVC_DPCLK_STATUS, 0, r), TBSVC_E_TIMEOUT);
	CHECKEQ(nwl, 1);
	CHECKEQ(call(3, TBSVC_DPCLK_STATUS, 0, r), TBSVC_E_TIMEOUT);
	CHECKEQ(nacc, 0); CHECKEQ(nwl, 1); CHECKEQ(D.timeouts, 2);
	/* the next SET is accepted (the stuck word is what it is) */
	stuck = 0;
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1 | 0x14 << 8, r), TBSVC_PENDING);

	/* the switch status never follows: E_TIMEOUT after 5 ms */
	setup();
	*slot(CFG2 + 0x1c) = 0x0f;
	{
		int64_t st = 0;
		CHECKEQ(call(3, TBSVC_DPCLK_SET, 1, r), TBSVC_PENDING);
		*slot(CFG2 + 0x1c) = 0x0f; /* status 2 set, the write below clears the enable; keep the status stuck on */
		for (i = 0; i < 3; i++) { st = call(3, TBSVC_DPCLK_STATUS, 0, r); *slot(CFG2 + 0x1c) = 0x0f; }
		CHECKEQ(st, TBSVC_PENDING);
		now += 5000;
		st = call(3, TBSVC_DPCLK_STATUS, 0, r);
		CHECKEQ(st, TBSVC_E_TIMEOUT);
	}

	/* a cfg that points at atc-phy0 r39 (the debug link): every access is refused, no write, E_DENIED, the address kept */
	setup();
	c.atc = 2; c.clkgen = 0x280000000ull; c.cfgblk = 0x2a3200000ull;
	for (i = 0; i < 4; i++) c.ps_dp[i] = PS2 + 8 * i;
	tbsvc_dpclk_enable(&D, 3, &c);
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1, r), TBSVC_PENDING); /* the start reads only the PS word */
	nwl = 0;
	CHECKEQ(call(3, TBSVC_DPCLK_STATUS, 0, r), TBSVC_E_DENIED);
	CHECKEQ(nwl, 0); CHECKEQ(nacc, 0);
	CHECKEQ(D.denied, 1); CHECKEQ(D.last_denied_pa, 0x2a3200014ull);
	CHECKEQ(call(3, TBSVC_DPCLK_STATUS, 0, r), TBSVC_E_DENIED);
	CHECKEQ(call(3, TBSVC_DPCLK_QUERY, 0, r), TBSVC_E_DENIED);
	CHECKEQ(nwl, 0);
	/* a cfg whose PS words point at ATC0's (port 1): refused at the first read, E_DENIED, nothing accessed */
	setup();
	c.atc = 2; c.clkgen = 0x280000000ull; c.cfgblk = CFG2;
	for (i = 0; i < 4; i++) c.ps_dp[i] = 0x288300098ull + 8 * i;
	tbsvc_dpclk_enable(&D, 3, &c);
	CHECKEQ(call(3, TBSVC_DPCLK_SET, 1, r), TBSVC_E_DENIED);
	CHECKEQ(nacc, 0); CHECKEQ(nwl, 0); CHECKEQ(D.last_denied_pa, 0x288300098ull);

	/* port 2 (atc1) serves its own words */
	setup();
	tbsvc_state_set(&S, 2, TBSVC_PRE_ATC_PS, 0);
	*slot(PS1) = 0x2ff;
	CHECKEQ(call(2, TBSVC_DPCLK_SET, 1, r), TBSVC_PENDING);
	for (i = 0; i < 10 && call(2, TBSVC_DPCLK_STATUS, 0, r) == TBSVC_PENDING; i++) ;
	CHECKEQ(nwl, 2);
	CHECKEQ(WL[0].a, CFG1 + 0x14); CHECKEQ(WL[1].a, CFG1 + 0x18);

	if (fails) { printf("test_tbsvc_dpclk: %d FAILED\n", fails); return 1; }
	printf("test_tbsvc_dpclk: ok\n");
	return 0;
}
