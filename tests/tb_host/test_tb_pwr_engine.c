/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: tb_pwr_engine.c tb_pwr_table.c tb_acio_gates.c
/* tb_pwr_engine host test: the non-blocking settle engine against a fake PMGR whose PS words reach ACTUAL a set number of reads
 * after their write, and a fake clock that advances on every access (ticks = ns; read 750, write 1460: the P0 hardware costs,
 * 2026-12-06, monitor main core). The table is SYNTHETIC (ids, addresses and parent links invented; tb_pwr_table.c builds it).
 * The engine's hardware interface has a read, a write and a clock only: there is no poll, delay, SMC or log hook it could call. */
#include <stdio.h>
#include <string.h>
#include "tb_pwr_engine.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* ---- synthetic records: ATC1_* of port 2, parent AUSS (was-on here, the table refuses it off) ---- */
struct rec { uint16_t id; const char *name; uint8_t fl; uint16_t par[4]; };
static const struct rec R[] = {
	{10, "ATC1_USB_AON_V", 0x10, {0}}, {11, "ATC1_COMMON", 0, {0}}, {12, "ATC1_PHYMXWRAP", 0, {11}},
	{20, "ATC1_CIO", 0, {11}}, {21, "ATC1_CIO_PCIE", 0, {20}}, {22, "ATC1_CIO_USB", 0, {20}},
	{23, "AUSS", 0, {0}}, {24, "ATC1_CIO_AUSS", 0, {20, 23}}, {25, "ATC1_VIRT", 0x10, {0}},
	/* port 3 (ATC2_*), for the shared-parent tests: its CIO_AUSS hangs off the same AUSS */
	{40, "ATC2_USB_AON_V", 0x10, {0}}, {41, "ATC2_COMMON", 0, {0}}, {42, "ATC2_PHYMXWRAP", 0, {41}},
	{50, "ATC2_CIO", 0, {41}}, {51, "ATC2_CIO_PCIE", 0, {50}}, {52, "ATC2_CIO_USB", 0, {50}}, {54, "ATC2_CIO_AUSS", 0, {50, 23}},
};
#define NR (sizeof R / sizeof R[0])
static uint64_t ps_of(uint16_t id) { return 0x280600000ull + 8ull * id; }

/* ---- fake PMGR ---- */
#define NW 32
struct word { uint64_t pa; uint32_t v; int left; uint32_t on_run_set; int touched; };
static struct word W[NW];
static unsigned nw;
static uint64_t clk;
static unsigned nreads, nwrites;
static int settle_reads = 3, never = 0;
struct wlog { uint64_t pa; uint32_t v; };
static struct wlog L[256];
static unsigned nl;
static uint64_t max_after_deadline, cur_deadline;

static struct word *w_of(uint64_t pa) { unsigned i; for (i = 0; i < nw; i++) if (W[i].pa == pa) return &W[i]; return 0; }
static uint32_t act_of(uint32_t v) { return (v >> 4) & 0xf; }
static void note_late(void) { if (clk > cur_deadline && clk - cur_deadline > max_after_deadline) max_after_deadline = clk - cur_deadline; }

static uint32_t f_rd(void *c, uint64_t pa)
{
	struct word *w = w_of(pa); (void)c;
	note_late();
	clk += 750; nreads++;
	if (!w) { fprintf(stderr, "read of unmodelled %llx\n", (unsigned long long)pa); fails++; return 0; }
	w->touched = 1;
	if (w->left > 0 && --w->left == 0 && !never) {
		w->v = (w->v & ~0xf0u) | ((w->v & 0xf) << 4);
		if ((w->v & 0xf) == 0xf)
			w->v |= w->on_run_set;
	}
	return w->v;
}
static struct tbp_port T, T3;
static int two_ports; /* T3 is live too: the order rule is checked over both tables (a shared parent has children in each) */
static unsigned order_bad;
static int ix_in(const struct tbp_port *t, uint16_t id) { unsigned i; for (i = 0; i < t->ndev; i++) if (t->dev[i].id == id) return (int)i; return -1; }
/* the order rule, checked at every level write: up only when every parent with a PS word reads ACTUAL f, down only when every child
 * with a PS word reads ACTUAL 0 */
static void order_check1(const struct tbp_port *t, uint64_t pa, uint32_t v)
{
	int ix = ix_in(t, (uint16_t)((pa - 0x280600000ull) / 8));
	unsigned p, j;

	if (ix < 0)
		return;
	if ((v & 0xf) == 0xf) {
		for (p = 0; p < t->dev[ix].np; p++) {
			const struct tbp_dev *pd = &t->dev[t->dev[ix].par[p]];
			if (!(pd->flags & TBP_F_NOPS) && act_of(w_of(pd->ps)->v) != 0xf)
				order_bad++;
		}
	} else if ((v & 0xf) == 0) {
		for (j = 0; j < t->ndev; j++)
			for (p = 0; p < t->dev[j].np; p++)
				if (t->dev[j].par[p] == ix && !(t->dev[j].flags & TBP_F_NOPS) && act_of(w_of(t->dev[j].ps)->v) != 0)
					order_bad++;
	}
}
static void order_check(uint64_t pa, uint32_t v)
{
	order_check1(&T, pa, v);
	if (two_ports)
		order_check1(&T3, pa, v);
}
static void f_wr(void *c, uint64_t pa, uint32_t v)
{
	struct word *w = w_of(pa); (void)c;
	order_check(pa, v);
	note_late();
	clk += 1460; nwrites++;
	if (nl < 256) { L[nl].pa = pa; L[nl].v = v; nl++; }
	if (!w) { fprintf(stderr, "write to unmodelled %llx\n", (unsigned long long)pa); fails++; return; }
	w->touched = 1;
	if ((v & 0xf) != (w->v & 0xf) || (w->v & 0x10000000u)) { /* a level change: ACTUAL follows after settle_reads reads */
		w->v = v;
		w->left = settle_reads;
	} else {
		w->v = (v & ~0xf0u) | (w->v & 0xf0u);
	}
}
static uint64_t f_now(void *c) { (void)c; clk += 1; return clk; }
static const struct tbe_hw HW = {0, f_rd, f_wr, f_now, 1000};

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
static struct tbe E;

static void world(void)
{
	static const uint16_t ids[] = {11, 12, 20, 21, 22, 23, 24};
	struct tbp_in in;
	unsigned i;

	nw = 0; nl = 0; nreads = nwrites = 0; order_bad = 0; never = 0; settle_reads = 3; clk = 1000000; two_ports = 0;
	for (i = 0; i < sizeof ids / sizeof ids[0]; i++) {
		W[nw].pa = ps_of(ids[i]);
		W[nw].v = (ids[i] == 11 || ids[i] == 12 || ids[i] == 23) ? 0x3ff : 0x300;
		W[nw].left = 0; W[nw].on_run_set = 0; W[nw].touched = 0;
		nw++;
	}
	memset(&in, 0, sizeof in);
	in.port = 2; in.phy_g = phy2; in.phy_n = 3; in.acio_g = acio2; in.acio_n = 4; in.acio_npower = 4;
	in.gpio_base = 0x1000; in.gpio_size = 0x400; in.has_lstx = 1; in.lstx_pin = 0x4f;
	CHECK(tbp_build(&SRC, &in, &T) == TBP_OK);
	tbe_init(&E, &T);
	for (i = 0; i < nw; i++) W[i].touched = 0; /* the table build read every word once */
}

static int run(uint32_t spin, int *bad)
{
	cur_deadline = clk + 20000; /* 20 us budget */
	return tbe_run(&E, &HW, cur_deadline, spin, bad);
}
static int ix_of(uint16_t id) { return ix_in(&T, id); }
static uint32_t word(uint16_t id) { return w_of(ps_of(id))->v; }

static void t_on_off(void)
{
	int r, calls = 0, bad;
	unsigned k;

	world();
	CHECK(tbe_acio_state(&E) == 0 && tbe_all_acio_off(&E) && !tbe_pending(&E));
	CHECK(!tbe_writable(&E, (unsigned)ix_of(11)) && !tbe_writable(&E, (unsigned)ix_of(23)) && !tbe_writable(&E, (unsigned)ix_of(12)));
	CHECK(tbe_writable(&E, (unsigned)ix_of(20)) && tbe_writable(&E, (unsigned)ix_of(24)));
	tbe_request(&E, 1);
	CHECK(tbe_acio_state(&E) == 1);
	/* first call: CIO is the only device whose parents are up; PCIE / USB / CIO_AUSS wait for it */
	r = run(5, &bad);
	CHECK(r == TBE_PENDING);
	CHECK(nl >= 1 && L[0].pa == ps_of(20) && L[0].v == 0x0000000fu);
	do {
		r = run(5, &bad);
		calls++;
	} while (r == TBE_PENDING && calls < 50);
	CHECK(r == TBE_OK && order_bad == 0);
	CHECK(tbe_acio_state(&E) == 2 && !tbe_pending(&E));
	CHECK((word(20) & 0xff) == 0xff && (word(21) & 0xff) == 0xff && (word(22) & 0xff) == 0xff && (word(24) & 0xff) == 0xff);
	for (k = 0; k < nl; k++) /* never a write to a was-on word */
		CHECK(L[k].pa != ps_of(11) && L[k].pa != ps_of(12) && L[k].pa != ps_of(23));
	/* off: children first, CIO last */
	nl = 0;
	tbe_request(&E, 0);
	CHECK(tbe_acio_state(&E) == 3);
	calls = 0;
	do {
		r = run(5, &bad);
		calls++;
	} while (r == TBE_PENDING && calls < 50);
	CHECK(r == TBE_OK && tbe_all_acio_off(&E) && tbe_acio_state(&E) == 0);
	CHECK(order_bad == 0);
	CHECK(nl == 4 && L[3].pa == ps_of(20) && L[3].v == 0x3f0u);
	for (k = 0; k < 3; k++)
		CHECK(L[k].pa != ps_of(20) && (L[k].v & 0xf) == 0 && (L[k].v & 0x300) == 0x300);
	CHECK(act_of(word(20)) == 0 && act_of(word(24)) == 0);
}

/* P0 hardware shape: settle in the spin of the call that wrote; idle calls with nothing written do not spin */
static void t_spin_only_after_write(void)
{
	int r, bad;
	unsigned before;

	world();
	settle_reads = 2;
	tbe_request(&E, 1);
	r = run(5, &bad);
	CHECK(r == TBE_PENDING || r == TBE_OK);
	while (run(5, &bad) == TBE_PENDING)
		;
	before = nreads;
	r = run(5, &bad); /* settled: no access at all */
	CHECK(r == TBE_OK && nreads == before);
	/* a device that is waiting but was not written in this call: one read per pass, no spin */
	tbe_request(&E, 0);
	never = 1;
	r = run(5, &bad); /* writes the three children: spins up to 5 us, they never settle */
	CHECK(r == TBE_PENDING);
	before = nreads;
	r = run(5, &bad); /* nothing written now: exactly one read per waiting device */
	CHECK(r == TBE_PENDING && nreads - before == 3);
	r = run(0, &bad);
	CHECK(r == TBE_PENDING && nreads - before == 6);
}

static void t_budget(void)
{
	int r, bad, calls = 0;

	world();
	settle_reads = 1000000; /* never inside a call */
	tbe_request(&E, 1);
	max_after_deadline = 0;
	do {
		r = run(5, &bad);
		calls++;
	} while (r == TBE_PENDING && calls < 20);
	/* no call goes past its deadline by more than one access (a write, 1460 ticks, plus the clock reads) */
	CHECK(max_after_deadline <= 1460 + 10);
	/* tighter budget: 2 us -> at most one access per call after the deadline check */
	world();
	tbe_request(&E, 1);
	cur_deadline = clk + 2000;
	max_after_deadline = 0;
	r = tbe_run(&E, &HW, cur_deadline, 5, &bad);
	CHECK(r == TBE_PENDING && max_after_deadline <= 1460 + 10);
	/* a deadline in the past: no access */
	nreads = nwrites = 0;
	r = tbe_run(&E, &HW, clk, 5, &bad);
	CHECK(r == TBE_PENDING && nreads == 0 && nwrites == 0);
}

static void t_ceiling(void)
{
	int r, bad, calls = 0;

	world();
	never = 1;
	tbe_request(&E, 1);
	r = run(0, &bad);
	CHECK(r == TBE_PENDING);
	clk += 9000000; /* 9 ms later */
	r = run(0, &bad);
	CHECK(r == TBE_E_TIMEOUT);
	CHECK(E.acio_on == 1 && E.d[ix_of(20)].req == TBE_LVL_RUN); /* request kept */
	never = 0;
	w_of(ps_of(20))->left = 1;
	do {
		r = run(5, &bad);
		calls++;
	} while ((r == TBE_PENDING || r == TBE_E_TIMEOUT) && calls < 50);
	CHECK(r == TBE_OK && tbe_acio_state(&E) == 2);
}

static void t_bit28_and_clears(void)
{
	int r, bad, calls = 0;
	unsigned k, n30 = 0, n10 = 0, nb28 = 0;

	world();
	w_of(ps_of(22))->v = 0x1000000fu; /* bit 28, TARGET f, ACTUAL 0: the bit-28 path */
	w_of(ps_of(21))->on_run_set = 0x40000400u; /* reaching RUN sets bits 30 and 10: two separate clears */
	tbe_init(&E, &T);
	tbe_request(&E, 1);
	do {
		r = run(0, &bad); /* no spin: every sub-state is its own call */
		calls++;
	} while (r == TBE_PENDING && calls < 80);
	CHECK(r == TBE_OK);
	for (k = 0; k < nl; k++) {
		if (L[k].pa == ps_of(22) && L[k].v == 0x0000000fu && nb28 == 0)
			nb28++; /* v & 0xeffffcff */
		if (L[k].pa == ps_of(21) && L[k].v == 0x000004ffu)
			n30++;
		if (L[k].pa == ps_of(21) && L[k].v == 0x000000ffu)
			n10++;
	}
	CHECK(nb28 == 1 && n30 == 1 && n10 == 1);
	CHECK((word(21) & 0x40000400u) == 0 && (word(22) & 0xff) == 0xff);
	CHECK(calls > 6);
	/* untrusted word: bit 28 with TARGET 4 -> E_HW, never written */
	world();
	w_of(ps_of(20))->v = 0x10000044u;
	tbe_init(&E, &T);
	tbe_request(&E, 1);
	nl = 0;
	r = run(5, &bad);
	CHECK(r == TBE_E_HW && bad == ix_of(20) && nl == 0);
}

static void t_reversals(void)
{
	int r, bad, calls = 0;

	world();
	settle_reads = 4;
	tbe_request(&E, 1);
	r = run(0, &bad); /* CIO written, not settled */
	CHECK(r == TBE_PENDING);
	tbe_request(&E, 0); /* OFF before settle */
	do {
		r = run(5, &bad);
		calls++;
	} while (r == TBE_PENDING && calls < 50);
	CHECK(r == TBE_OK && tbe_all_acio_off(&E) && act_of(word(20)) == 0 && (word(20) & 0xf) == 0);
	CHECK((word(21) & 0xf) == 0 && (word(22) & 0xf) == 0); /* children never written */
	/* ON, settle part way, OFF, ON again before anything settles: ends ON */
	tbe_request(&E, 1);
	r = run(0, &bad);
	tbe_request(&E, 0);
	r = run(0, &bad);
	tbe_request(&E, 1);
	calls = 0;
	do {
		r = run(5, &bad);
		calls++;
	} while (r == TBE_PENDING && calls < 50);
	CHECK(r == TBE_OK && tbe_acio_state(&E) == 2 && order_bad == 0);
}

/* review fixes 2026-12-06 */
static void t_bad_words(void)
{
	int r, bad, calls = 0;
	unsigned k;

	/* down pass goes on past an untrusted word: the leaf CIO_USB turns untrusted while ON; its siblings still go down, its parent
	 * CIO stays (a child is not off), and E_HW comes once nothing else is pending */
	world();
	tbe_request(&E, 1);
	do r = run(5, &bad); while (r == TBE_PENDING && ++calls < 50);
	CHECK(r == TBE_OK);
	w_of(ps_of(22))->v = 0x10000044u; /* bit 28, TARGET 4 */
	tbe_request(&E, 0);
	nl = 0;
	calls = 0;
	settle_reads = 8; /* the siblings outlast the first call's spin */
	r = run(5, &bad);
	CHECK(r == TBE_PENDING && bad == ix_of(22)); /* OFF: PENDING before E_HW */
	do r = run(5, &bad); while (r == TBE_PENDING && ++calls < 50);
	CHECK(r == TBE_E_HW && bad == ix_of(22) && order_bad == 0);
	CHECK(act_of(word(21)) == 0 && act_of(word(24)) == 0); /* the siblings went down */
	CHECK((word(20) & 0xff) == 0xff); /* CIO kept: its child CIO_USB is not off */
	for (k = 0; k < nl; k++)
		CHECK(L[k].pa != ps_of(22) && L[k].pa != ps_of(20)); /* the untrusted word and its parent are never written */
	CHECK(!tbe_pending(&E) && tbe_bad(&E, 0));
	/* a new request looks again: the word is trusted now, the release completes */
	w_of(ps_of(22))->v = 0x3ff;
	tbe_request(&E, 0);
	calls = 0;
	do r = run(5, &bad); while (r == TBE_PENDING && ++calls < 50);
	CHECK(r == TBE_OK && tbe_all_acio_off(&E) && !tbe_bad(&E, 0));
	/* OFF never lowers a word EL2 never wrote. (a) No ON request at all: every word is at its init OFF, nothing is even read. */
	world();
	w_of(ps_of(20))->v = 0x3ff; /* CIO raised by someone else after init */
	tbe_request(&E, 0);
	nl = 0; nreads = 0;
	CHECK(run(5, &bad) == TBE_OK && nl == 0 && nreads == 0 && bad == -1);
	/* (b) ON written to CIO only, then OFF: the children EL2 never wrote are read, not written; one raised by someone else is marked
	 * bad and kept, CIO stays (its child is on), the call ends with E_HW instead of polling to the driver's deadline */
	world();
	settle_reads = 4;
	tbe_request(&E, 1);
	CHECK(run(0, &bad) == TBE_PENDING && nl == 1 && L[0].pa == ps_of(20));
	w_of(ps_of(21))->v = 0x3ff; /* CIO_PCIE raised by someone else */
	tbe_request(&E, 0);
	calls = 0;
	do r = run(5, &bad); while (r == TBE_PENDING && ++calls < 50);
	CHECK(r == TBE_E_HW && bad == ix_of(21) && calls < 50);
	for (k = 1; k < nl; k++)
		CHECK(L[k].pa != ps_of(21) && L[k].pa != ps_of(22) && L[k].pa != ps_of(24));
	CHECK((word(21) & 0xff) == 0xff && !tbe_all_acio_off(&E));
	/* a moving word at init is not pending until a request comes */
	world();
	w_of(ps_of(21))->v = 0x344;
	tbe_init(&E, &T);
	CHECK(!tbe_pending(&E));
	nreads = 0;
	CHECK(run(5, &bad) == TBE_OK && nreads == 0);
}

/* a PHY gate (not writable) read off at init and on later: tbe_note lets its children come up */
static void t_note(void)
{
	int r, bad, calls = 0;

	world();
	w_of(ps_of(11))->v = 0x300; /* COMMON off when the engine starts */
	{
		struct tbp_in in;
		memset(&in, 0, sizeof in);
		in.port = 2; in.phy_g = phy2; in.phy_n = 3; in.acio_g = acio2; in.acio_n = 4; in.acio_npower = 4;
		in.gpio_base = 0x1000; in.gpio_size = 0x400; in.has_lstx = 1; in.lstx_pin = 0x4f;
		CHECK(tbp_build(&SRC, &in, &T) == TBP_OK);
		tbe_init(&E, &T);
	}
	w_of(ps_of(11))->v = 0x3ff; /* someone else powered the PHY */
	tbe_request(&E, 1);
	CHECK(run(5, &bad) == TBE_PENDING && nl == 0); /* the engine still sees COMMON off */
	tbe_note(&E, (unsigned)ix_of(11), word(11));
	do r = run(5, &bad); while (r == TBE_PENDING && ++calls < 50);
	CHECK(r == TBE_OK && tbe_acio_state(&E) == 2);
	tbe_note(&E, (unsigned)ix_of(20), 0); /* no effect on a writable device */
	CHECK(E.d[ix_of(20)].settled == TBE_LVL_RUN);
}


/* owner decision 2026-12-06: AUSS (off at init) is a TB-owned shared parent with a reference count over the ports. EL2 raises it
 * when a port's ACIO ON needs it and lowers it only when EL2 raised it and no port still holds it (its request is ON, or one of its
 * children of AUSS is not settled off). */
static uint32_t phy3[3] = {40, 41, 42}, acio3[4] = {54, 50, 51, 52};
static struct tbe E3;
static struct tbe_share SH;

static void world2(void)
{
	static const uint16_t ids[] = {11, 12, 20, 21, 22, 23, 24, 41, 42, 50, 51, 52, 54};
	struct tbp_in in;
	unsigned i;

	nw = 0; nl = 0; nreads = nwrites = 0; order_bad = 0; never = 0; settle_reads = 3; clk = 1000000;
	for (i = 0; i < sizeof ids / sizeof ids[0]; i++) {
		W[nw].pa = ps_of(ids[i]);
		W[nw].v = (ids[i] == 11 || ids[i] == 12 || ids[i] == 41 || ids[i] == 42) ? 0x3ff : 0x300; /* AUSS off (P0) */
		W[nw].left = 0; W[nw].on_run_set = 0; W[nw].touched = 0;
		nw++;
	}
	memset(&in, 0, sizeof in);
	in.port = 2; in.phy_g = phy2; in.phy_n = 3; in.acio_g = acio2; in.acio_n = 4; in.acio_npower = 4;
	in.gpio_base = 0x1000; in.gpio_size = 0x400; in.has_lstx = 1; in.lstx_pin = 0x4f;
	CHECK(tbp_build(&SRC, &in, &T) == TBP_OK);
	in.port = 3; in.phy_g = phy3; in.acio_g = acio3; in.lstx_pin = 0x50;
	CHECK(tbp_build(&SRC, &in, &T3) == TBP_OK);
	two_ports = 1;
	tbe_init(&E, &T);
	tbe_init(&E3, &T3);
	tbe_share_init(&SH);
	CHECK(tbe_share_attach(&SH, &E) == 0 && tbe_share_attach(&SH, &E3) == 0);
	CHECK(SH.n == 1 && SH.s[0].ps == ps_of(23) && SH.s[0].nh == 2 && !SH.s[0].el2_on);
}

static int run_e(struct tbe *e, uint32_t spin)
{
	int bad;

	cur_deadline = clk + 20000;
	return tbe_run(e, &HW, cur_deadline, spin, &bad);
}
static int until(struct tbe *e)
{
	int r, calls = 0;

	do r = run_e(e, 5); while (r == TBE_PENDING && ++calls < 80);
	return r;
}
/* writes to `id` in the log from index `from`: n_on level-RUN writes, n_off level-OFF writes */
static void wcount(uint16_t id, unsigned from, unsigned *n_on, unsigned *n_off)
{
	unsigned k;

	*n_on = *n_off = 0;
	for (k = from; k < nl; k++)
		if (L[k].pa == ps_of(id)) {
			if ((L[k].v & 0xf) == 0xf)
				(*n_on)++;
			else if ((L[k].v & 0xf) == 0)
				(*n_off)++;
		}
}
static int on(uint16_t id) { return (word(id) & 0xff) == 0xff; }
static int off(uint16_t id) { return act_of(word(id)) == 0 && (word(id) & 0xf) == 0; }

static void t_shared(void)
{
	unsigned a, b, mark;
	int ia, ia3;

	world2();
	ia = ix_of(23);
	ia3 = ix_in(&T3, 23);
	CHECK(ia >= 0 && ia3 >= 0 && (T.dev[ia].flags & TBP_F_SHARED) && (T3.dev[ia3].flags & TBP_F_SHARED));
	CHECK(tbe_writable(&E, (unsigned)ia) && tbe_writable(&E3, (unsigned)ia3));
	/* (1) port 2 ON raises AUSS (one level write), port 3 ON does not write it again */
	tbe_request(&E, 1);
	CHECK(until(&E) == TBE_OK && tbe_acio_state(&E) == 2 && on(23) && on(24));
	wcount(23, 0, &a, &b);
	CHECK(a == 1 && b == 0 && SH.s[0].el2_on);
	mark = nl;
	tbe_request(&E3, 1);
	CHECK(until(&E3) == TBE_OK && tbe_acio_state(&E3) == 2 && on(54));
	wcount(23, mark, &a, &b);
	CHECK(a == 0 && b == 0);
	/* (2) port 2 releases: its ACIO words go to 0, AUSS stays on (port 3 holds it), no write to AUSS */
	mark = nl;
	tbe_request(&E, 0);
	CHECK(until(&E) == TBE_OK && tbe_all_acio_off(&E) && !tbe_pending(&E));
	CHECK(off(20) && off(21) && off(22) && off(24) && on(23) && on(54));
	wcount(23, mark, &a, &b);
	CHECK(a == 0 && b == 0 && SH.s[0].el2_on && !tbe_bad(&E, 0));
	/* (3) port 3 releases, last holder: AUSS goes off (EL2 raised it, port 2 wrote it, port 3 lowers it), after its child */
	mark = nl;
	tbe_request(&E3, 0);
	CHECK(until(&E3) == TBE_OK && tbe_all_acio_off(&E3));
	CHECK(off(54) && off(23));
	wcount(23, mark, &a, &b);
	CHECK(a == 0 && b == 1 && !SH.s[0].el2_on);
	CHECK(order_bad == 0);
	/* (4) the other order: port 3 releases first, port 2 (the writer) is last and lowers it */
	tbe_request(&E, 1);
	CHECK(until(&E) == TBE_OK);
	tbe_request(&E3, 1);
	CHECK(until(&E3) == TBE_OK);
	mark = nl;
	tbe_request(&E3, 0);
	CHECK(until(&E3) == TBE_OK && on(23));
	wcount(23, mark, &a, &b);
	CHECK(a == 0 && b == 0);
	tbe_request(&E, 0);
	CHECK(until(&E) == TBE_OK && off(23) && off(24));
	wcount(23, mark, &a, &b);
	CHECK(a == 0 && b == 1 && order_bad == 0);
	/* (5) a falling child of the other port still holds: both ON, port 3 OFF with its words slow, port 2 OFF meanwhile does not
	 * lower AUSS under port 3's CIO_AUSS; port 3 lowers AUSS itself once its child is off */
	tbe_request(&E, 1);
	CHECK(until(&E) == TBE_OK);
	tbe_request(&E3, 1);
	CHECK(until(&E3) == TBE_OK);
	settle_reads = 50;
	tbe_request(&E3, 0);
	CHECK(run_e(&E3, 0) == TBE_PENDING); /* port 3's leaves written off, not settled */
	CHECK(!off(54));
	mark = nl;
	settle_reads = 2;
	tbe_request(&E, 0);
	CHECK(until(&E) == TBE_OK && off(24) && on(23));
	wcount(23, mark, &a, &b);
	CHECK(a == 0 && b == 0);
	w_of(ps_of(54))->left = 1;
	w_of(ps_of(51))->left = 1;
	w_of(ps_of(52))->left = 1;
	CHECK(until(&E3) == TBE_OK && off(54) && off(50) && off(23));
	CHECK(order_bad == 0 && !SH.s[0].el2_on);
	/* (6) a reversal across ports: port 3 (last holder) is lowering AUSS when port 2 asks ON: port 2 raises it again, port 3 lets go
	 * of it (no timeout, no write), AUSS ends on */
	tbe_request(&E3, 1);
	CHECK(until(&E3) == TBE_OK && on(23));
	settle_reads = 3;
	tbe_request(&E3, 0);
	{
		int r, calls = 0;
		unsigned before;

		do { /* until port 3 has written AUSS off and not yet seen it settle */
			before = nl;
			r = run_e(&E3, 0);
			wcount(23, before, &a, &b);
		} while (!b && r == TBE_PENDING && ++calls < 40);
		CHECK(b == 1 && r == TBE_PENDING && !off(23));
	}
	mark = nl;
	tbe_request(&E, 1);
	CHECK(until(&E) == TBE_OK && on(23) && on(24));
	wcount(23, mark, &a, &b);
	CHECK(a == 1 && SH.s[0].el2_on);
	mark = nl;
	CHECK(until(&E3) == TBE_OK && tbe_all_acio_off(&E3) && on(23) && !tbe_pending(&E3)); /* not polling AUSS to the ceiling */
	wcount(23, mark, &a, &b);
	CHECK(a == 0 && b == 0);
	CHECK(order_bad == 0);
	tbe_request(&E, 0);
	CHECK(until(&E) == TBE_OK && off(23));
	/* (7) AUSS raised by someone else after init (not EL2): ON writes nothing to it, OFF never lowers it (E_HW, word kept) */
	world2();
	w_of(ps_of(23))->v = 0x3ff;
	tbe_request(&E, 1);
	CHECK(until(&E) == TBE_OK && on(24));
	wcount(23, 0, &a, &b);
	CHECK(a == 0 && b == 0 && !SH.s[0].el2_on);
	tbe_request(&E, 0);
	CHECK(until(&E) == TBE_E_HW && off(24) && on(23));
	wcount(23, 0, &a, &b);
	CHECK(a == 0 && b == 0);
	/* (8) an engine with no share attached keeps the single-holder behaviour (it raised it, it lowers it) */
	world2();
	tbe_init(&E, &T);
	tbe_request(&E, 1);
	CHECK(until(&E) == TBE_OK && on(23));
	tbe_request(&E, 0);
	CHECK(until(&E) == TBE_OK && off(23));
	/* (9) attach limit: a third holder is refused and leaves the entry as it was */
	world2();
	{
		struct tbe extra;

		tbe_init(&extra, &T);
		CHECK(tbe_share_attach(&SH, &extra) == -1);
		CHECK(SH.s[0].nh == 2);
	}
}

int main(void)
{
	t_on_off();
	t_spin_only_after_write();
	t_budget();
	t_ceiling();
	t_bit28_and_clears();
	t_reversals();
	t_bad_words();
	t_note();
	t_shared();
	if (fails)
		printf("test_tb_pwr_engine: %d failures\n", fails);
	else
		printf("test_tb_pwr_engine: ok\n");
	return fails != 0;
}
