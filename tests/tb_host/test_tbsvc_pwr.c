/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: tbsvc_pwr.c tbsvc.c tbsvc_allow.c tbsvc_allow_t6050.c tb_pwr_engine.c tb_pwr_table.c tb_acio_gates.c
/* tbsvc_pwr host test: the TB_PWR ABI core (plan sections 3 and 4) behind the real dispatcher, against a fake PMGR / reconfig /
 * GPIO and a fake clock that advances on every access (ticks = ns, read 750, write 1460: P0 hardware costs, 2026-12-06).
 * The PMGR table is SYNTHETIC (ids, PS addresses and parents invented). Hand-typed hardware values: reconfig port 2 write 0x4 /
 * busy 0x8 (PROVEN), LSTX boot word 0x0087600e, FUNC1 word 0x0087621e and its readback 0x0087621f (P0, bit 0 = pin level),
 * hold words (v & ~0x27f) | 0x203 / 0x202 (macOS off-leg). */
#include <stdio.h>
#include <string.h>
#include "tbsvc_pwr.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

#define RCFG 0x280620060ull
#define GPIO_BASE 0x29082000ull
#define LSTX_PA (GPIO_BASE + 4 * 0x4f)

struct rec { uint16_t id; const char *name; uint8_t fl; uint16_t par[4]; };
static struct rec R[] = { /* not const: the shared-parent test hangs ATC2_CIO_AUSS off AUSS too */
	{10, "ATC1_USB_AON_V", 0x10, {0}}, {11, "ATC1_COMMON", 0, {0}}, {12, "ATC1_PHYMXWRAP", 0, {11}},
	{20, "ATC1_CIO", 0, {11}}, {21, "ATC1_CIO_PCIE", 0, {11}}, {22, "ATC1_CIO_USB", 0, {11}},
	{23, "AUSS", 0, {0}}, {24, "ATC1_CIO_AUSS", 0, {23}},
	{40, "ATC2_USB_AON_V", 0x10, {0}}, {41, "ATC2_COMMON", 0, {0}}, {42, "ATC2_PHYMXWRAP", 0, {41}},
	{50, "ATC2_CIO", 0, {41}}, {51, "ATC2_CIO_PCIE", 0, {41}}, {52, "ATC2_CIO_USB", 0, {41}}, {54, "ATC2_CIO_AUSS", 0, {41}},
};
#define NR (sizeof R / sizeof R[0])
static uint64_t ps_of(uint16_t id) { return 0x280600000ull + 8ull * id; }

/* ---- fake hardware ---- */
#define NW 32
struct word { uint64_t pa; uint32_t v; int left; };
static struct word W[NW];
static unsigned nw;
static uint64_t clk;
static unsigned nacc, nwr;
static int settle_reads, rcfg_busy_reads, never, lock_held;
static unsigned rd_cost = 750;
static uint64_t slow_pa[3];     /* reads of these cost slow_cost (the 0x2883 block of tb5-p2f-1); 0 = none */
static unsigned slow_cost;
static uint32_t rcfg_v, gpio_v;
struct wlog { uint64_t pa; uint32_t v; };
static struct wlog L[256];
static unsigned nl;

static struct word *w_of(uint64_t pa) { unsigned i; for (i = 0; i < nw; i++) if (W[i].pa == pa) return &W[i]; return 0; }

static uint32_t f_rd(void *c, uint64_t pa)
{
	struct word *w;
	(void)c;
	clk += (pa && (pa == slow_pa[0] || pa == slow_pa[1] || pa == slow_pa[2])) ? slow_cost : rd_cost; nacc++;
	if (pa == RCFG) {
		if (rcfg_v & 0x8 && rcfg_busy_reads > 0 && --rcfg_busy_reads == 0)
			rcfg_v &= ~0x8u;
		if (rcfg_v & 0x20 && rcfg_busy_reads > 0 && --rcfg_busy_reads == 0)
			rcfg_v &= ~0x20u;
		return rcfg_v;
	}
	if (pa == GPIO_BASE + 4 * 0x50) { /* port 3's pin: only QUERY could reach it here, and QUERY no longer reads a pin */
		fprintf(stderr, "read of port 3's LSTX pin\n");
		fails++;
		return 0x0087600eu;
	}
	if (pa == LSTX_PA)
		return gpio_v | ((gpio_v & 0x270u) == 0x210u ? 1u : 0u); /* bit 0 reads the pin level: boot 0x0087600e, FUNC1 written 0x...21e reads 0x...21f (P0) */
	w = w_of(pa);
	if (!w) { fprintf(stderr, "read of unmodelled %llx\n", (unsigned long long)pa); fails++; return 0; }
	if (w->left > 0 && --w->left == 0 && !never)
		w->v = (w->v & ~0xf0u) | ((w->v & 0xf) << 4);
	return w->v;
}
static void f_wr(void *c, uint64_t pa, uint32_t v)
{
	struct word *w;
	(void)c;
	clk += 1460; nacc++; nwr++;
	if (nl < 256) { L[nl].pa = pa; L[nl].v = v; nl++; }
	if (pa == RCFG) {
		if (v & 0x4) rcfg_v |= 0x8; /* busy = trigger << 1 */
		if (v & 0x10) rcfg_v |= 0x20;
		return;
	}
	if (pa == LSTX_PA) { gpio_v = v; return; }
	w = w_of(pa);
	if (!w) { fprintf(stderr, "write to unmodelled %llx\n", (unsigned long long)pa); fails++; return; }
	if ((v & 0xf) != (w->v & 0xf)) { w->v = v; w->left = settle_reads; } else w->v = (v & ~0xf0u) | (w->v & 0xf0u);
}
static uint64_t f_now(void *c) { (void)c; clk += 1; return clk; }
static int f_try(void *c) { (void)c; if (lock_held) return 0; lock_held = 2; return 1; }
static void f_unlock(void *c) { (void)c; lock_held = 0; }
static const struct tbsvc_pwr_hw HW = {{0, f_rd, f_wr, f_now, 1000, 0}, f_try, f_unlock};
/* the EL2 glue's cost model (tbsvc_pwr_el2.c pw_cost): slow words and the LSTX pin TBPWR_ACCESS_SLOW_US, the rest TBPWR_ACCESS_FAST_US */
static uint32_t f_cost(void *c, uint64_t pa)
{
	(void)c;
	return (pa && (pa == slow_pa[0] || pa == slow_pa[1] || pa == slow_pa[2])) || pa == LSTX_PA ? TBPWR_ACCESS_SLOW_US * 1000u : TBPWR_ACCESS_FAST_US * 1000u;
}
static const struct tbsvc_pwr_hw HWC = {{0, f_rd, f_wr, f_now, 1000, f_cost}, f_try, f_unlock};
/* the forwarded-interrupt gate (tbsvc_irq_el2_gate): its state per port and the write count when it last went off */
static int gate_on[4], gate_calls;
static unsigned gate_off_nwr;
static void f_gate(void *c, unsigned port, int on)
{
	(void)c;
	gate_calls++;
	if (port < 4) {
		if (!on && gate_on[port]) /* the on -> off transition (tbsvc_irq_el2_gate acts on it once) */
			gate_off_nwr = nwr;
		gate_on[port] = on;
	}
}
static const struct tbsvc_pwr_hw HWG = {{0, f_rd, f_wr, f_now, 1000, 0}, f_try, f_unlock, f_gate};
static const struct tbsvc_pwr_hw *hw_use = &HW;

static int s_rec(void *c, uint16_t id, uint64_t *ps, uint8_t *fl, uint16_t par[4])
{
	unsigned i; (void)c;
	for (i = 0; i < NR; i++) if (R[i].id == id) { *ps = ps_of(id); *fl = R[i].fl; memcpy(par, R[i].par, 8); return 0; }
	return -1;
}
static int s_name(void *c, uint16_t id, char *b, unsigned cap)
{
	unsigned i; (void)c;
	for (i = 0; i < NR; i++) if (R[i].id == id) { snprintf(b, cap, "%s", R[i].name); return 0; }
	return -1;
}
static int s_rd(void *c, uint64_t pa, uint32_t *v) { struct word *w = w_of(pa); (void)c; if (!w) return -1; *v = w->v; return 0; }
static const struct tbp_src SRC = {0, s_rec, s_name, s_rd};

static uint32_t phy2[3] = {10, 11, 12}, acio2[4] = {24, 20, 21, 22};
static uint32_t phy3[3] = {40, 41, 42}, acio3[4] = {54, 50, 51, 52};
static struct tbp_port T2, T3;
static struct tbsvc_pwr PW;
static struct tbsvc S;

static void world(void)
{
	static const uint16_t ids[] = {11, 12, 20, 21, 22, 23, 24, 41, 42, 50, 51, 52, 54};
	struct tbp_in in;
	unsigned i;

	nw = 0; nl = 0; nacc = nwr = 0; never = 0; lock_held = 0; settle_reads = 3; rcfg_busy_reads = 3; clk = 1000000; rd_cost = 750;
	slow_pa[0] = slow_pa[1] = slow_pa[2] = 0; slow_cost = 750;
	rcfg_v = 0; gpio_v = 0x0087600eu;
	for (i = 0; i < NR; i++)
		if (R[i].id == 54)
			R[i].par[1] = 0;
	for (i = 0; i < sizeof ids / sizeof ids[0]; i++) {
		W[nw].pa = ps_of(ids[i]);
		W[nw].v = (ids[i] == 11 || ids[i] == 12 || ids[i] == 23 || ids[i] == 41 || ids[i] == 42) ? 0x3ff : 0x300;
		W[nw].left = 0;
		nw++;
	}
	memset(&in, 0, sizeof in);
	in.port = 2; in.phy_g = phy2; in.phy_n = 3; in.acio_g = acio2; in.acio_n = 4; in.acio_npower = 4;
	in.gpio_base = GPIO_BASE; in.gpio_size = 0x400; in.has_lstx = 1; in.lstx_pin = 0x4f;
	CHECK(tbp_build(&SRC, &in, &T2) == TBP_OK);
	in.port = 3; in.phy_g = phy3; in.acio_g = acio3; in.lstx_pin = 0x50;
	CHECK(tbp_build(&SRC, &in, &T3) == TBP_OK);
	tbsvc_pwr_init(&PW, hw_use, RCFG, &T2, &T3);
	tbsvc_init(&S, 0, tbsvc_default_tabs(), 0);
	CHECK(tbsvc_register(&S, TBSVC_CALL_PWR, tbsvc_pwr_handler, &PW) == TBSVC_OK);
	nacc = nwr = 0; nl = 0;
}

static uint64_t X1, X2, X3;
static int64_t call(uint64_t port, uint64_t op, uint64_t arg)
{
	uint64_t a[4] = {port, op, arg, 0}, r[4] = {0, 0, 0, 0};
	int64_t st = tbsvc_dispatch(&S, TBSVC_FID(TBSVC_CALL_PWR), a, r);
	X1 = r[1]; X2 = r[2]; X3 = r[3];
	CHECK((int64_t)r[0] == st);
	return st;
}
static int64_t until_ok(uint64_t port, uint64_t op, uint64_t arg, int max)
{
	int64_t st = call(port, op, arg);
	while (st == TBSVC_PENDING && max-- > 0)
		st = call(port, TBPWR_OP_SETTLE, 0);
	return st;
}
static int64_t edge_until(uint64_t port, int max)
{
	int64_t st = call(port, TBPWR_OP_EDGE, 0);
	while (st == TBSVC_PENDING && max-- > 0)
		st = call(port, TBPWR_OP_EDGE_STATUS, 0);
	return st;
}

static void t_dispatch_refusals(void)
{
	static const uint64_t bad[] = {1, 0, 4, 1ull << 32, (1ull << 32) | 2};
	unsigned i;

	world();
	for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
		int64_t st = call(bad[i], TBPWR_OP_QUERY, 0);
		CHECK(st == (bad[i] == 1 ? TBSVC_E_PORT1 : TBSVC_E_INVAL));
	}
	CHECK(nacc == 0 && PW.calls == 0);
	CHECK(call(2, TBPWR_NOPS, 0) == TBSVC_E_INVAL);
	CHECK(call(2, 1ull << 40, 0) == TBSVC_E_INVAL);
	CHECK(call(2, TBPWR_OP_QUERY, 1) == TBSVC_E_INVAL);
	CHECK(call(2, TBPWR_OP_ACIO, 2) == TBSVC_E_INVAL);
	CHECK(call(2, TBPWR_OP_ACIO, (1ull << 32) | 1) == TBSVC_E_INVAL);
	CHECK(call(2, TBPWR_OP_LSTX, 0) == TBSVC_E_INVAL && call(2, TBPWR_OP_LSTX, 4) == TBSVC_E_INVAL);
	CHECK(call(2, TBPWR_OP_RELEASE_PORT, 1) == TBSVC_E_INVAL);
	CHECK(call(2, TBPWR_OP_EDGE, 1) == TBSVC_E_INVAL && call(2, TBPWR_OP_SETTLE, 5) == TBSVC_E_INVAL);
	CHECK(nwr == 0);
}

static void t_query(void)
{
	world();
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK);
	CHECK((X2 >> 48) == 1 && ((X2 >> 32) & 0xffff) == 0);
	CHECK((X2 & 0xffffffffu) == (TBPWR_CAP_ACIO | TBPWR_CAP_EDGE_P2 | TBPWR_CAP_LSTX | TBPWR_CAP_RELEASE));
	/* COMMON ff, PHYMXWRAP ff, CIO 00, PCIE 00, USB 00, CIO_AUSS 00, AUSS ff, spare ff */
	CHECK(X3 == 0xffff00000000ffffull);
	CHECK((X1 & TBPWR_ST_ACIO_MASK) == 0 && (X1 & TBPWR_ST_AVAIL) && (X1 & TBPWR_ST_PHY_ON) && !(X1 & TBPWR_ST_PENDING));
	CHECK(((X1 >> TBPWR_ST_LSTX_SHIFT) & 3) == TBPWR_LSTX_UNTOUCHED && ((X1 >> TBPWR_ST_WHY_SHIFT) & 0xff) == 0);
	CHECK(nwr == 0);
}

static void t_bringup_and_rules(void)
{
	/* PHY gate COMMON off when the table is built: ACIO on is refused and COMMON (a parent of the ACIO gates here) is never written */
	world();
	w_of(ps_of(11))->v = 0x300;
	{
		struct tbp_in in;
		memset(&in, 0, sizeof in);
		in.port = 2; in.phy_g = phy2; in.phy_n = 3; in.acio_g = acio2; in.acio_n = 4; in.acio_npower = 4;
		in.gpio_base = GPIO_BASE; in.gpio_size = 0x400; in.has_lstx = 1; in.lstx_pin = 0x4f;
		CHECK(tbp_build(&SRC, &in, &T2) == TBP_OK);
		tbsvc_pwr_init(&PW, &HW, RCFG, &T2, &T3);
	}
	nl = 0;
	CHECK(call(2, TBPWR_OP_ACIO, 1) == TBSVC_E_PRECOND && nl == 0 && !(X1 & TBPWR_ST_PHY_ON));
	CHECK(call(2, TBPWR_OP_ACIO, 0) == TBSVC_OK && nl == 0); /* nothing on: OFF of an OFF group is OK, nothing written */
	CHECK(until_ok(2, TBPWR_OP_SETTLE, 0, 5) == TBSVC_OK);
	for (unsigned k = 0; k < nl; k++)
		CHECK(L[k].pa != ps_of(11));
	CHECK(!tbe_writable(&PW.p[0].eng, (unsigned)PW.p[0].tab.phy[TBP_PHY_COMMON]));
	world();
	CHECK(call(2, TBPWR_OP_EDGE, 0) == TBSVC_E_PRECOND); /* before ACIO */
	CHECK(call(2, TBPWR_OP_LSTX, TBPWR_LSTX_FUNC1) == TBSVC_E_PRECOND); /* before the edge */
	CHECK(call(2, TBPWR_OP_LSTX, TBPWR_LSTX_HOLD_LOW) == TBSVC_E_PRECOND); /* HOLD without FUNC1 */
	CHECK(call(2, TBPWR_OP_ACIO, 1) == TBSVC_PENDING);
	CHECK(X2 > 0 && X2 <= 25000); /* x2 = EL2 ticks of the call */
	CHECK(call(2, TBPWR_OP_EDGE, 0) == TBSVC_E_PRECOND); /* ACIO not settled yet */
	CHECK(until_ok(2, TBPWR_OP_SETTLE, 0, 20) == TBSVC_OK);
	CHECK((X1 & TBPWR_ST_ACIO_MASK) == 2);
	CHECK(call(2, TBPWR_OP_ACIO, 1) == TBSVC_OK); /* idempotent */
	rcfg_busy_reads = 50; /* the edge outlasts the 5 us spin */
	nl = 0;
	CHECK(call(2, TBPWR_OP_EDGE, 0) == TBSVC_PENDING);
	CHECK(nl == 1 && L[0].pa == RCFG && L[0].v == 0x4);
	CHECK(X1 & TBPWR_ST_EDGE_WRITTEN && !(X1 & TBPWR_ST_EDGE_DONE));
	CHECK(call(2, TBPWR_OP_EDGE, 0) == TBSVC_E_PRECOND); /* a second edge in the epoch, even while pending */
	{
		unsigned before = nacc;
		CHECK(call(2, TBPWR_OP_EDGE_STATUS, 0) == TBSVC_PENDING);
		CHECK(nacc - before == 1); /* never spins: one read */
	}
	CHECK(edge_until(2, 100) == TBSVC_E_PRECOND); /* EDGE again is refused; the status completes it */
	{
		int k = 0; int64_t st;
		do st = call(2, TBPWR_OP_EDGE_STATUS, 0); while (st == TBSVC_PENDING && ++k < 100);
		CHECK(st == TBSVC_OK && (X1 & TBPWR_ST_EDGE_DONE));
	}
	CHECK(until_ok(2, TBPWR_OP_ACIO, 0, 50) == TBSVC_OK); /* off before FUNC1 is legal */
}

static void t_lstx_and_release(void)
{
	world();
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK);
	rcfg_busy_reads = 2; /* inside the spin */
	CHECK(edge_until(2, 100) == TBSVC_OK && (X1 & TBPWR_ST_EDGE_DONE));
	CHECK(PW.p[0].edge_raw[0] == 0 && (PW.p[0].edge_raw[1] & 0x8) && PW.p[0].edge_raw[2] == 0);
	nl = 0;
	CHECK(call(2, TBPWR_OP_LSTX, TBPWR_LSTX_FUNC1) == TBSVC_OK);
	CHECK(nl == 1 && L[0].pa == LSTX_PA && L[0].v == 0x0087621eu);
	CHECK(((X1 >> TBPWR_ST_LSTX_SHIFT) & 3) == TBPWR_LSTX_FUNC1);
	CHECK(call(2, TBPWR_OP_LSTX, TBPWR_LSTX_FUNC1) == TBSVC_OK && nl == 1); /* already FUNC1: no write */
	CHECK(call(2, TBPWR_OP_ACIO, 0) == TBSVC_E_PRECOND); /* off while FUNC1 */
	nl = 0;
	CHECK(call(2, TBPWR_OP_LSTX, TBPWR_LSTX_HOLD_HIGH) == TBSVC_OK && nl == 1 && L[0].v == 0x00876203u);
	CHECK(call(2, TBPWR_OP_LSTX, TBPWR_LSTX_HOLD_LOW) == TBSVC_E_PRECOND); /* HOLD needs FUNC1 */
	/* the next on-leg: FUNC1 again (edge still done in this epoch), then RELEASE_PORT holds low and powers off */
	CHECK(call(2, TBPWR_OP_LSTX, TBPWR_LSTX_FUNC1) == TBSVC_OK);
	nl = 0;
	{
		int64_t st = call(2, TBPWR_OP_RELEASE_PORT, TBPWR_LSTX_HOLD_LOW);
		int k = 0;
		CHECK(st == TBSVC_PENDING || st == TBSVC_OK);
		CHECK(nl >= 1 && L[0].pa == LSTX_PA && L[0].v == 0x00876202u); /* hold first */
		while (st == TBSVC_PENDING && ++k < 20)
			st = call(2, TBPWR_OP_SETTLE, 0);
		CHECK(st == TBSVC_OK && (X1 & TBPWR_ST_ACIO_MASK) == 0);
		CHECK(!(X1 & TBPWR_ST_EDGE_WRITTEN) && !(X1 & TBPWR_ST_EDGE_DONE)); /* epoch over: all ACTUAL 0 */
		CHECK(((X1 >> TBPWR_ST_LSTX_SHIFT) & 3) == TBPWR_LSTX_HOLD_LOW);
	}
	/* lock bit and foreign pin function */
	world();
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK);
	rcfg_busy_reads = 1;
	CHECK(edge_until(2, 100) == TBSVC_OK);
	gpio_v |= 1u << 21;
	nl = 0;
	CHECK(call(2, TBPWR_OP_LSTX, TBPWR_LSTX_FUNC1) == TBSVC_E_HW && nl == 0);
	CHECK(((X1 >> TBPWR_ST_ERR_SHIFT) & 0xff) == 9);
	gpio_v &= ~(1u << 21);
	CHECK(call(2, TBPWR_OP_LSTX, TBPWR_LSTX_FUNC1) == TBSVC_OK);
	gpio_v = 0x0087600eu; /* someone else moved the pin */
	nl = 0;
	CHECK(call(2, TBPWR_OP_LSTX, TBPWR_LSTX_HOLD_HIGH) == TBSVC_E_HW && nl == 0);
}

static void t_epoch(void)
{
	int64_t st;
	int k = 0;

	world();
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK);
	rcfg_busy_reads = 1;
	CHECK(edge_until(2, 100) == TBSVC_OK);
	settle_reads = 50;
	CHECK(call(2, TBPWR_OP_ACIO, 0) == TBSVC_PENDING); /* off requested, not settled */
	CHECK(X1 & TBPWR_ST_EDGE_DONE);                    /* epoch kept until ACTUAL 0 */
	settle_reads = 3;
	st = call(2, TBPWR_OP_ACIO, 1); /* ON again before the off settled: no new epoch */
	while (st == TBSVC_PENDING && ++k < 100)
		st = call(2, TBPWR_OP_SETTLE, 0);
	CHECK(st == TBSVC_OK && (X1 & TBPWR_ST_EDGE_DONE));
	CHECK(call(2, TBPWR_OP_EDGE, 0) == TBSVC_E_PRECOND);
	CHECK(until_ok(2, TBPWR_OP_ACIO, 0, 100) == TBSVC_OK && !(X1 & (TBPWR_ST_EDGE_DONE | TBPWR_ST_EDGE_WRITTEN)));
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 100) == TBSVC_OK);
	rcfg_busy_reads = 2;
	CHECK(edge_until(2, 100) == TBSVC_OK); /* new epoch */
}

static void t_port3_edge(void)
{
	world();
	CHECK(until_ok(3, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK);
	nl = 0;
	CHECK(call(3, TBPWR_OP_EDGE, 0) == TBSVC_E_NOSYS && nl == 0);
	CHECK(call(3, TBPWR_OP_EDGE_STATUS, 0) == TBSVC_E_NOSYS);
	PW.edge_port3 = 1; /* the one switch */
	rcfg_busy_reads = 2;
	CHECK(edge_until(3, 100) == TBSVC_OK && nl == 1 && L[0].v == 0x10);
	CHECK(call(3, TBPWR_OP_QUERY, 0) == TBSVC_OK && (X2 & TBPWR_CAP_EDGE_P3));
	/* port 2 untouched by port 3's calls */
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK && (X1 & TBPWR_ST_ACIO_MASK) == 0);
}

static void t_busy_and_recheck(void)
{
	world();
	lock_held = 1;
	CHECK(call(2, TBPWR_OP_ACIO, 1) == TBSVC_E_BUSY && nacc == 0 && nl == 0 && PW.busy == 1);
	lock_held = 0;
	/* launch re-check: a was-on word (AUSS) no longer on at the first call -> port unavailable, nothing written */
	world();
	w_of(ps_of(23))->v = 0x300;
	CHECK(call(2, TBPWR_OP_ACIO, 1) == TBSVC_E_HW && nl == 0);
	CHECK(!(X1 & TBPWR_ST_AVAIL));
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK && !(X1 & TBPWR_ST_AVAIL) && X3 == 0xffffffffffffffffull);
	CHECK(call(2, TBPWR_OP_SETTLE, 0) == TBSVC_E_HW && nl == 0);
	CHECK(call(3, TBPWR_OP_QUERY, 0) == TBSVC_OK && (X1 & TBPWR_ST_AVAIL)); /* the other port is fine */
	/* a port refused at init */
	world();
	T3.why = TBP_W_FOREIGN;
	tbsvc_pwr_init(&PW, &HW, RCFG, &T2, &T3);
	nacc = 0;
	CHECK(call(3, TBPWR_OP_QUERY, 0) == TBSVC_OK && !(X1 & TBPWR_ST_AVAIL) && ((X1 >> TBPWR_ST_WHY_SHIFT) & 0xff) == TBP_W_FOREIGN);
	CHECK(nacc == 0);
	CHECK(call(3, TBPWR_OP_ACIO, 1) == TBSVC_E_HW && nl == 0);
}

static void t_budget(void)
{
	unsigned k, before;
	int64_t st;

	world();
	settle_reads = 100000;
	for (k = 0; k < 10; k++) {
		st = call(2, k ? TBPWR_OP_SETTLE : TBPWR_OP_ACIO, k ? 0 : 1);
		CHECK(st == TBSVC_PENDING);
		CHECK(X2 <= TBPWR_CALL_BUDGET_US * 1000u + 1460 + 20); /* no cost model: budget + one access */
	}
	for (k = 0; k < TBPWR_NOPS; k++)
		CHECK(PW.max_ticks[k] <= TBPWR_CALL_BUDGET_US * 1000u + 1460 + 20);
	before = nacc;
	CHECK(call(2, TBPWR_OP_SETTLE, 0) == TBSVC_PENDING);
	CHECK(nacc - before == 4); /* SETTLE: one read per pending item (the four ACIO words, all written in the first call here) */
	/* ceiling: past 8 ms the engine answers E_TIMEOUT and keeps the request */
	clk += 9000000;
	CHECK(call(2, TBPWR_OP_SETTLE, 0) == TBSVC_E_TIMEOUT && PW.p[0].eng.acio_on == 1);
	/* edge ceiling 200 ms */
	world();
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK);
	rcfg_busy_reads = 1000000;
	CHECK(call(2, TBPWR_OP_EDGE, 0) == TBSVC_PENDING);
	clk += 199000000;
	CHECK(call(2, TBPWR_OP_EDGE_STATUS, 0) == TBSVC_PENDING);
	clk += 2000000;
	CHECK(call(2, TBPWR_OP_EDGE_STATUS, 0) == TBSVC_E_TIMEOUT);
	/* reconfig busy before the write: E_BUSY, nothing written */
	world();
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK);
	rcfg_v = 0x8; rcfg_busy_reads = 0;
	nl = 0;
	CHECK(call(2, TBPWR_OP_EDGE, 0) == TBSVC_E_BUSY && nl == 0 && !(X1 & TBPWR_ST_EDGE_WRITTEN));
}

static void t_park(void)
{
	unsigned k, first_ps = 999, hold = 999;

	world();
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK);
	rcfg_busy_reads = 1;
	CHECK(edge_until(2, 100) == TBSVC_OK);
	CHECK(call(2, TBPWR_OP_LSTX, TBPWR_LSTX_FUNC1) == TBSVC_OK);
	lock_held = 1;
	nl = 0;
	CHECK(tbsvc_pwr_park_all(&PW, 50000) == -1 && nl == 0);
	lock_held = 0;
	CHECK(tbsvc_pwr_park_all(&PW, 50000) == 0);
	for (k = 0; k < nl; k++) {
		if (L[k].pa == LSTX_PA && hold == 999)
			hold = k;
		if (L[k].pa != LSTX_PA && first_ps == 999)
			first_ps = k;
	}
	CHECK(hold == 0 && L[0].v == 0x00876202u && first_ps == 1);
	CHECK(L[nl - 1].pa == ps_of(23) || L[nl - 1].pa == ps_of(20) || L[nl - 1].pa == ps_of(21) || L[nl - 1].pa == ps_of(22) || L[nl - 1].pa == ps_of(24));
	/* children first: CIO_AUSS (child of AUSS, was-on) and the others are leaves of COMMON here; all four end at ACTUAL 0 */
	CHECK(((w_of(ps_of(20))->v >> 4) & 0xf) == 0 && ((w_of(ps_of(24))->v >> 4) & 0xf) == 0);
	for (k = 0; k < nl; k++)
		CHECK(L[k].pa != ps_of(11) && L[k].pa != ps_of(12) && L[k].pa != ps_of(23)); /* was-on never written */
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK && (X1 & TBPWR_ST_ACIO_MASK) == 0);
}

static void t_snapshot(void)
{
	static struct tbsvc_pwr snap;

	world();
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK);
	CHECK(tbsvc_pwr_snapshot(&PW, &snap) == 0);
	CHECK(snap.calls == PW.calls && snap.p[0].eng.t == &snap.p[0].tab && tbe_acio_state(&snap.p[0].eng) == 2);
	PW.seq |= 1; /* a call in progress for ever */
	CHECK(tbsvc_pwr_snapshot(&PW, &snap) == -1);
	PW.seq++;
	CHECK(PW.ring_n == PW.calls && PW.ring[(PW.ring_n - 1) % TBPWR_NTRACE].op == TBPWR_OP_SETTLE);
}

/* review fixes 2026-12-06 */
static void t_review_fixes(void)
{
	unsigned before, k;
	int64_t st;

	/* EDGE never spins: one read, one write, PENDING even when the busy bit would clear at the next read */
	world();
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK);
	rcfg_busy_reads = 1;
	before = nacc;
	CHECK(call(2, TBPWR_OP_EDGE, 0) == TBSVC_PENDING && nacc - before == 2);
	CHECK(call(2, TBPWR_OP_EDGE_STATUS, 0) == TBSVC_OK && (PW.p[0].edge_raw[1] & 0x8) == 0 && PW.p[0].edge_reads == 1);
	/* ACIO on never spins: a word that would settle at its next read is left for SETTLE */
	world();
	settle_reads = 1;
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK); /* the launch re-check out of the way */
	before = nacc;
	CHECK(call(2, TBPWR_OP_ACIO, 1) == TBSVC_PENDING);
	CHECK(nacc - before == 2 + 4 + 4); /* PHY 2 reads; the four ACIO words (parents was-on here): one read + one write each, no re-read */
	/* QUERY reads only the two PHY gates (P2a follow-up: the ACIO / closure bytes are the engine's last read, the LSTX pin is not read);
	 * the first call adds the launch re-check's was-on words (COMMON, PHYMXWRAP, AUSS here) and reuses the two PHY words it read */
	world();
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK && nacc == 3 && PW.p[0].rechecked && (X1 & TBPWR_ST_PHY_ON));
	CHECK(X3 == 0xffff00000000ffffull);
	before = nacc;
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK && nacc - before == 2 && (X1 & TBPWR_ST_PHY_ON));
	CHECK(X3 == 0xffff00000000ffffull);
	{ /* the QUERY trace entry: raw = reads, slowest read (ticks), its address (low 32 bits) */
		const struct tbsvc_pwr_trace *tr = &PW.ring[(PW.ring_n - 1) % TBPWR_NTRACE];

		CHECK(tr->op == TBPWR_OP_QUERY && tr->raw[0] == 2 && tr->raw[1] >= 750 && tr->raw[1] < 760);
		CHECK(tr->raw[2] == (uint32_t)ps_of(11) || tr->raw[2] == (uint32_t)ps_of(12));
	}
	/* the first QUERY of the boot fits the budget at P2a's read costs: was E_BUSY (re-check 4 + summary 7 + pin 1 reads, tb5-p2a-own-1 t0) */
	world();
	rd_cost = 5000;
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK && nacc == 3 && PW.p[0].rechecked);
	CHECK(PW.max_ticks[TBPWR_OP_QUERY] <= 3 * 5000 + 20);
	/* QUERY and the launch re-check keep the budget: slow reads -> E_BUSY, no write, the re-check stays owed */
	world();
	rd_cost = 15000;
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_E_BUSY && nwr == 0 && !PW.p[0].rechecked && PW.p[0].avail);
	CHECK(PW.max_ticks[TBPWR_OP_QUERY] <= TBPWR_CALL_BUDGET_US * 1000u + 15000 + 20);
	rd_cost = 7000;
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK && PW.p[0].rechecked); /* re-check 3 reads, PHY words reused: fits */
	rd_cost = 750;
	/* the summary's ACIO bytes follow the engine: after ACIO on they read RUN without a QUERY read of them */
	world();
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK);
	before = nacc;
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK && nacc - before == 2 && X3 == 0xffffffffffffffffull);
	CHECK(until_ok(2, TBPWR_OP_ACIO, 0, 20) == TBSVC_OK);
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK && X3 == 0xffff00000000ffffull);
	/* a PHY gate is still read live: COMMON dropping is seen by the next QUERY (PHY_ON clear, its byte) */
	w_of(ps_of(11))->v = 0x300;
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK && !(X1 & TBPWR_ST_PHY_ON) && (X3 & 0xff) == 0x00);
	w_of(ps_of(11))->v = 0x3ff;
	/* LSTX FUNC1 is refused while ACIO falls: ACIO off PENDING, then FUNC1 -> E_PRECOND, no write */
	world();
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK);
	rcfg_busy_reads = 1;
	CHECK(edge_until(2, 100) == TBSVC_OK);
	settle_reads = 50;
	CHECK(call(2, TBPWR_OP_ACIO, 0) == TBSVC_PENDING && (X1 & TBPWR_ST_EDGE_DONE));
	nl = 0;
	CHECK(call(2, TBPWR_OP_LSTX, TBPWR_LSTX_FUNC1) == TBSVC_E_PRECOND && nl == 0);
	/* the same after a RELEASE_PORT that is still PENDING */
	world();
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK);
	rcfg_busy_reads = 1;
	CHECK(edge_until(2, 100) == TBSVC_OK);
	settle_reads = 50;
	CHECK(call(2, TBPWR_OP_RELEASE_PORT, TBPWR_LSTX_HOLD_LOW) == TBSVC_PENDING);
	nl = 0;
	CHECK(call(2, TBPWR_OP_LSTX, TBPWR_LSTX_FUNC1) == TBSVC_E_PRECOND && nl == 0);
	/* RELEASE_PORT answers OK only with every ACIO word at ACTUAL 0: an ACIO word turned untrusted stays, the call ends E_HW */
	world();
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK);
	w_of(ps_of(22))->v = 0x10000044u;
	nl = 0;
	st = until_ok(2, TBPWR_OP_RELEASE_PORT, TBPWR_LSTX_HOLD_LOW, 50);
	CHECK(st == TBSVC_E_HW && (X1 & TBPWR_ST_ACIO_MASK) != 0 && !(X1 & TBPWR_ST_PENDING));
	for (k = 0; k < nl; k++)
		CHECK(L[k].pa != ps_of(22));
	/* a PHY gate off at init and on later: ACIO on comes up (the engine's view follows the PHY check's read) */
	world();
	w_of(ps_of(11))->v = 0x300;
	{
		struct tbp_in in;
		memset(&in, 0, sizeof in);
		in.port = 2; in.phy_g = phy2; in.phy_n = 3; in.acio_g = acio2; in.acio_n = 4; in.acio_npower = 4;
		in.gpio_base = GPIO_BASE; in.gpio_size = 0x400; in.has_lstx = 1; in.lstx_pin = 0x4f;
		CHECK(tbp_build(&SRC, &in, &T2) == TBP_OK);
		tbsvc_pwr_init(&PW, &HW, RCFG, &T2, &T3);
	}
	CHECK(call(2, TBPWR_OP_ACIO, 1) == TBSVC_E_PRECOND);
	w_of(ps_of(11))->v = 0x3ff;
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK && (X1 & TBPWR_ST_ACIO_MASK) == 2);
	for (k = 0; k < nl; k++)
		CHECK(L[k].pa != ps_of(11));
	/* park leaves a port that was never used alone: no access at all */
	world();
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK && call(3, TBPWR_OP_QUERY, 0) == TBSVC_OK);
	nacc = 0; nl = 0;
	before = PW.ring_n;
	CHECK(tbsvc_pwr_park_all(&PW, 50000) == 0 && nacc == 0 && nl == 0 && PW.ring_n == before);
	/* a used port is parked and leaves one trace entry; the unused port 3 is not touched */
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK);
	before = PW.ring_n;
	nl = 0;
	CHECK(tbsvc_pwr_park_all(&PW, 50000) == 0);
	CHECK(PW.ring_n == before + 1 && PW.ring[before % TBPWR_NTRACE].op == TBPWR_TRACE_PARK && PW.ring[before % TBPWR_NTRACE].port == 2);
	CHECK(PW.ring[before % TBPWR_NTRACE].st == 0 && PW.ring[before % TBPWR_NTRACE].writes == 4 && (PW.seq & 1) == 0);
	for (k = 0; k < nl; k++)
		CHECK(L[k].pa != ps_of(50) && L[k].pa != ps_of(51) && L[k].pa != ps_of(52) && L[k].pa != ps_of(54));
}


/* owner decision 2026-12-06: AUSS off at init is a TB-owned shared parent with a reference count over ports 2 and 3 (both
 * CIO_AUSS gates hang off it here, as on the machine: P1 tables tb5-pwr-p1b) */
static void world_shared(void)
{
	struct tbp_in in;
	unsigned i;

	world();
	for (i = 0; i < NR; i++)
		if (R[i].id == 54)
			R[i].par[1] = 23;
	w_of(ps_of(23))->v = 0x300;
	memset(&in, 0, sizeof in);
	in.port = 2; in.phy_g = phy2; in.phy_n = 3; in.acio_g = acio2; in.acio_n = 4; in.acio_npower = 4;
	in.gpio_base = GPIO_BASE; in.gpio_size = 0x400; in.has_lstx = 1; in.lstx_pin = 0x4f;
	CHECK(tbp_build(&SRC, &in, &T2) == TBP_OK);
	in.port = 3; in.phy_g = phy3; in.acio_g = acio3; in.lstx_pin = 0x50;
	CHECK(tbp_build(&SRC, &in, &T3) == TBP_OK);
	tbsvc_pwr_init(&PW, &HW, RCFG, &T2, &T3);
	tbsvc_init(&S, 0, tbsvc_default_tabs(), 0);
	CHECK(tbsvc_register(&S, TBSVC_CALL_PWR, tbsvc_pwr_handler, &PW) == TBSVC_OK);
	CHECK(PW.p[0].avail && PW.p[1].avail && PW.share.n == 1 && PW.share.s[0].nh == 2);
	nacc = nwr = 0; nl = 0;
}
static unsigned auss_writes(unsigned from, unsigned lvl)
{
	unsigned k, n = 0;

	for (k = from; k < nl; k++)
		if (L[k].pa == ps_of(23) && (L[k].v & 0xf) == lvl)
			n++;
	return n;
}
static int w_on(uint16_t id) { return (w_of(ps_of(id))->v & 0xff) == 0xff; }
static int w_off(uint16_t id) { return (w_of(ps_of(id))->v & 0xff) == 0x00; }

static void t_shared_auss(void)
{
	unsigned mark, k, i54 = 999, iauss = 999;

	world_shared();
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK && (X1 & TBPWR_ST_AVAIL) && ((X1 >> TBPWR_ST_WHY_SHIFT) & 0xff) == 0);
	CHECK(call(3, TBPWR_OP_QUERY, 0) == TBSVC_OK && (X1 & TBPWR_ST_AVAIL));
	/* port 2 ON raises AUSS; port 3 ON finds it on and writes nothing to it */
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 30) == TBSVC_OK && w_on(23) && w_on(24));
	CHECK(auss_writes(0, 0xf) == 1);
	mark = nl;
	CHECK(until_ok(3, TBPWR_OP_ACIO, 1, 30) == TBSVC_OK && w_on(54));
	CHECK(auss_writes(mark, 0xf) == 0 && auss_writes(mark, 0) == 0);
	/* port 2 releases (one holder goes): its four ACIO words go to 0, AUSS stays on for port 3, OK (not E_HW) */
	mark = nl;
	CHECK(until_ok(2, TBPWR_OP_RELEASE_PORT, TBPWR_LSTX_HOLD_LOW, 30) == TBSVC_OK && (X1 & TBPWR_ST_ACIO_MASK) == 0);
	CHECK(w_off(20) && w_off(21) && w_off(22) && w_off(24) && w_on(23) && w_on(54));
	CHECK(auss_writes(mark, 0) == 0 && auss_writes(mark, 0xf) == 0);
	CHECK(call(3, TBPWR_OP_QUERY, 0) == TBSVC_OK && (X1 & TBPWR_ST_ACIO_MASK) == 2); /* port 3 untouched */
	/* port 3 releases, the last holder: AUSS goes off after ATC2_CIO_AUSS */
	mark = nl;
	CHECK(until_ok(3, TBPWR_OP_ACIO, 0, 30) == TBSVC_OK && w_off(54) && w_off(23));
	CHECK(auss_writes(mark, 0) == 1);
	for (k = mark; k < nl; k++) {
		if (L[k].pa == ps_of(54) && i54 == 999)
			i54 = k;
		if (L[k].pa == ps_of(23) && iauss == 999)
			iauss = k;
	}
	CHECK(i54 < iauss);
	/* park with both ports holding: everything off, AUSS once and last of its children */
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 30) == TBSVC_OK);
	CHECK(until_ok(3, TBPWR_OP_ACIO, 1, 30) == TBSVC_OK);
	mark = nl;
	CHECK(tbsvc_pwr_park_all(&PW, 50000) == 0);
	CHECK(w_off(20) && w_off(24) && w_off(50) && w_off(54) && w_off(23));
	CHECK(auss_writes(mark, 0) == 1);
	/* an ON request not yet taken up (the call's budget ran out before the engine stepped AUSS) holds nothing: the other port's park
	 * lowers AUSS */
	world_shared();
	CHECK(until_ok(3, TBPWR_OP_ACIO, 1, 30) == TBSVC_OK && w_on(23));
	tbe_request(&PW.p[0].eng, 1); /* as an ACIO on call whose budget ran out before its first write */
	CHECK(PW.p[0].eng.writes == 0);
	CHECK(tbsvc_pwr_park_all(&PW, 50000) == 0 && w_off(23) && w_off(54));
	/* the snapshot's engines point at the snapshot's share entry */
	{
		static struct tbsvc_pwr snap;

		world_shared();
		CHECK(tbsvc_pwr_snapshot(&PW, &snap) == 0);
		CHECK(snap.p[0].eng.sh == &snap.share && snap.p[1].eng.sh == &snap.share);
		CHECK(snap.share.s[0].h[0] == &snap.p[0].eng && snap.share.s[0].h[1] == &snap.p[1].eng);
	}
	/* a refused port 3 holds nothing: port 2 alone raises and lowers AUSS */
	world_shared();
	{
		struct tbp_port t3bad = T3;

		t3bad.why = TBP_W_LSTX;
		tbsvc_pwr_init(&PW, &HW, RCFG, &T2, &t3bad);
		CHECK(PW.p[0].avail && !PW.p[1].avail && PW.share.s[0].nh == 1);
		CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 30) == TBSVC_OK && w_on(23));
		CHECK(until_ok(2, TBPWR_OP_ACIO, 0, 30) == TBSVC_OK && w_off(23));
	}
}

/* P2a follow-up review (finding 1): the owner's 25 us per hypercall by construction. With the EL2 glue's cost model every access starts
 * only while now + its worst-case cost < deadline, so no call passes the budget (the guest adds up to ~8 us, tb5-p2f-1); RELEASE_PORT
 * does not spin; the launch re-check goes on across calls instead of starting again. Read costs from tb5-p2f-1: PHYMXWRAP 8.8 us
 * cold, the rest 0.75 us here. */
static void t_cost_bound(void)
{
	const uint32_t cap = TBPWR_CALL_BUDGET_US * 1000u + 20; /* + the fake clock's few ticks after the last access */
	unsigned k, before;
	int64_t st = 0;

	hw_use = &HWC;
	CHECK(TBPWR_CALL_BUDGET_US + 8u <= 25u && TBPWR_ACCESS_SLOW_US < TBPWR_CALL_BUDGET_US);
	/* a long ON: every call ends within the budget, not budget + one access */
	world();
	slow_pa[0] = ps_of(12); slow_cost = 8800;
	settle_reads = 100000;
	for (k = 0; k < 10; k++) {
		st = call(2, k ? TBPWR_OP_SETTLE : TBPWR_OP_ACIO, k ? 0 : 1);
		CHECK(st == TBSVC_PENDING || st == TBSVC_E_BUSY);
	}
	for (k = 0; k < TBPWR_NOPS; k++)
		CHECK(PW.max_ticks[k] <= cap);
	/* a whole bring-up and release with the slow word: every op inside the budget */
	world();
	slow_pa[0] = ps_of(12); slow_cost = 8800;
	for (k = 0; k < 4 && (st = call(2, TBPWR_OP_QUERY, 0)) == TBSVC_E_BUSY; k++)
		;
	CHECK(st == TBSVC_OK);
	for (k = 0; k < 4 && (st = until_ok(2, TBPWR_OP_ACIO, 1, 30)) == TBSVC_E_BUSY; k++)
		;
	CHECK(st == TBSVC_OK);
	rcfg_busy_reads = 2;
	CHECK(edge_until(2, 100) == TBSVC_OK);
	CHECK(call(2, TBPWR_OP_LSTX, TBPWR_LSTX_FUNC1) == TBSVC_OK);
	/* RELEASE_PORT: no spin. A word that would settle at its next read is left for SETTLE: PENDING, not a 5 us spin */
	settle_reads = 1;
	before = nacc;
	st = call(2, TBPWR_OP_RELEASE_PORT, TBPWR_LSTX_HOLD_HIGH);
	CHECK(st == TBSVC_PENDING);
	CHECK(nacc - before <= 2 + 2 * 5); /* LSTX read + write; at most one read + one write per ACIO-closure word, no re-read */
	CHECK(until_ok(2, TBPWR_OP_SETTLE, 0, 30) == TBSVC_OK && (X1 & TBPWR_ST_ACIO_MASK) == 0);
	for (k = 0; k < TBPWR_NOPS; k++)
		CHECK(PW.max_ticks[k] <= cap);
	/* the launch re-check goes on across calls: COMMON, PHYMXWRAP and AUSS all slow (8.8 us read, 9 us stated) fit one per call; no word
	 * is read twice by the re-check */
	world();
	slow_pa[0] = ps_of(11); slow_pa[1] = ps_of(12); slow_pa[2] = ps_of(23); slow_cost = 8800;
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_E_BUSY && nacc == 1 && !PW.p[0].rechecked);
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_E_BUSY && nacc == 2 && !PW.p[0].rechecked);
	st = call(2, TBPWR_OP_QUERY, 0); /* AUSS, then the summary needs COMMON again: out of budget */
	CHECK(PW.p[0].rechecked && nacc == 3 && st == TBSVC_E_BUSY);
	slow_pa[0] = 0; /* COMMON warm (tb5-p2f-1: about 1.4 us in the steady QUERY) */
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK && (X1 & TBPWR_ST_PHY_ON));
	CHECK(PW.max_ticks[TBPWR_OP_QUERY] <= cap);
	/* tb5-p2f-1 costs (PHYMXWRAP 8.8 cold, the others 0.75): the first QUERY answers in one call */
	world();
	slow_pa[0] = ps_of(12); slow_cost = 8800;
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK && PW.p[0].rechecked);
	CHECK(PW.max_ticks[TBPWR_OP_QUERY] <= cap);
	hw_use = &HW;
}

/* EVENTS-PORTS A.3: the port's forwarded lines may be unmasked only while ACIO is fully on; an OFF / RELEASE closes the gate before its first write */
static void t_irq_gate(void)
{
	unsigned before;

	hw_use = &HWG;
	world();
	gate_calls = 0;
	CHECK(call(2, TBPWR_OP_QUERY, 0) == TBSVC_OK && gate_calls == 1 && gate_on[2] == 0);
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK && gate_on[2] == 1 && gate_on[3] == 0);
	before = nwr;
	gate_off_nwr = ~0u;
	CHECK(until_ok(2, TBPWR_OP_ACIO, 0, 100) == TBSVC_OK && gate_on[2] == 0 && gate_off_nwr == before);
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK && gate_on[2] == 1);
	before = nwr;
	gate_off_nwr = ~0u;
	(void)call(2, TBPWR_OP_ACIO, 0);
	CHECK(gate_off_nwr == before); /* closed before the OFF wrote anything */
	(void)until_ok(2, TBPWR_OP_ACIO, 0, 100);
	CHECK(until_ok(2, TBPWR_OP_ACIO, 1, 20) == TBSVC_OK && gate_on[2] == 1);
	before = nwr;
	gate_off_nwr = ~0u;
	CHECK(tbsvc_pwr_park_all(&PW, 1000) >= 0 && gate_on[2] == 0 && gate_on[3] == 0 && gate_off_nwr == before);
	hw_use = &HW;
}

int main(void)
{
	t_dispatch_refusals();
	t_query();
	t_bringup_and_rules();
	t_lstx_and_release();
	t_epoch();
	t_port3_edge();
	t_busy_and_recheck();
	t_budget();
	t_park();
	t_snapshot();
	t_review_fixes();
	t_shared_auss();
	t_cost_bound();
	t_irq_gate();
	if (fails)
		printf("test_tbsvc_pwr: %d failures\n", fails);
	else
		printf("test_tbsvc_pwr: ok\n");
	return fails != 0;
}
