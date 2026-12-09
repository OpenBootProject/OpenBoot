/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* test_tbsvc_rc.c: TB_RC (P2c step 3): the PCIe gate goes through the PS word rule one step per access, needs ACIO ON and RUN parents, a word that was already
 * at the level is not written, an untrusted word is never written, off needs the DART removed; the MSI side is programmed in the stated order only after
 * gate, DART and port enable, and clears; a port without its own root and bad ops are refused; no call exceeds the access budget. Two roots behind one
 * registration (tbrc_set: ports 2 and 3) keep their own registers and state words; port 1 never has a root. */
// TB_SOURCES: tbsvc.c tbsvc_allow.c tbsvc_rc.c tbsvc_allow_t6050.c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tbsvc_rc.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

#define GATE 0x280600298ULL
#define PAR0 0x280600210ULL
#define P0 0x2ac020000ULL
#define I2A 0x2ac028000ULL

struct hw {
	uint32_t gate, par0, status, lag, reads_since_write;
	struct { uint64_t pa; uint32_t v; } log[600];
	unsigned nlog, reads, writes;
	uint64_t t;
	uint32_t par_actual;
};

static uint32_t h_rd(void *c, uint64_t pa)
{
	struct hw *h = c;

	h->reads++;
	h->t += 1000;
	if (pa == GATE) {
		if (h->lag && h->reads_since_write++ >= h->lag) { /* ACTUAL follows TARGET after `lag` reads */
			h->gate = (h->gate & ~0xf0u) | ((h->gate & 0xfu) << 4);
		}
		return h->gate;
	}
	if (pa == PAR0)
		return h->par0;
	if (pa == P0 + TBRC_P0_STATUS)
		return h->status;
	return 0xdeadbeefu;
}

static void h_wr(void *c, uint64_t pa, uint32_t v)
{
	struct hw *h = c;

	h->writes++;
	h->log[h->nlog].pa = pa;
	h->log[h->nlog++].v = v;
	if (pa == GATE) {
		h->gate = v;
		h->reads_since_write = 0;
		if (!h->lag)
			h->gate = (h->gate & ~0xf0u) | ((h->gate & 0xfu) << 4);
	}
}

static uint64_t h_now(void *c)
{
	return ((struct hw *)c)->t;
}

static struct hw H;
static struct tbsvc s;
static struct tbsvc_rc R;
static uint64_t rr[4];

static int64_t call(unsigned port, unsigned op, unsigned arg)
{
	uint64_t a[4] = {port, op, arg, 0};

	return tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_RC), a, rr);
}

static void setup(void)
{
	struct tbrc_ops ops = {&H, h_rd, h_wr, h_now, 1};
	struct tbrc_cfg c;

	memset(&H, 0, sizeof H);
	H.gate = 0x300; /* off: TARGET 0, PG8 | CG9 */
	H.par0 = 0x3ff;
	H.status = 3;
	memset(&c, 0, sizeof c);
	c.port = 2;
	c.gate_ps = GATE;
	c.par_ps[0] = PAR0;
	c.npar = 1;
	c.p0 = P0;
	c.i2a = I2A;
	c.msi_lo = 0x01500040u;
	c.msi_hi = 0x1f0;
	c.pool_base = 0xa0;
	c.pool_count = 0x20;
	tbsvc_init(&s, 0, &tbsvc_tabs_default, 0);
	CHECK(tbrc_init(&R, &ops, &c) == TBSVC_OK);
	tbsvc_register(&s, TBSVC_CALL_RC, tbrc_handler, &R);
	s.state[2] = TBSVC_PRE_CIO_PS | TBSVC_PRE_ATC_PS;
}

/* E4: AIC events of the pool map to the guest SPI of the same number; nothing outside the pool does */
static void t_event_pool(void)
{
	uint32_t k = 99;
	const uint32_t IPD = 0x400; /* irqs per die: AIC vector 0x720 + 160 = 1984 is die 1, number 960 */

	CHECK(tbrc_event_pool((1u << 24) | (1u << 16) | (1984 - 1024), IPD, 160, 32, &k) == 1 && k == 160);
	CHECK(tbrc_event_pool((1u << 24) | (1u << 16) | (2015 - 1024), IPD, 160, 32, &k) == 1 && k == 191);
	CHECK(tbrc_event_pool((1u << 24) | (1u << 16) | (1983 - 1024), IPD, 160, 32, &k) == 0);   /* just below */
	CHECK(tbrc_event_pool((1u << 24) | (1u << 16) | (2016 - 1024), IPD, 160, 32, &k) == 0);   /* just above */
	CHECK(tbrc_event_pool((1u << 24) | (2u << 16) | (1984 - 1024), IPD, 160, 32, &k) == 0);   /* not a hardware event */
	CHECK(tbrc_event_pool((0u << 24) | (1u << 16) | (1984 - 1024), IPD, 160, 32, &k) == 0);   /* die 0, number 960: vector 960 */
	CHECK(tbrc_event_pool((1u << 24) | (1u << 16) | 0x500, IPD, 160, 32, &k) == 0);           /* number >= irqs per die */
	CHECK(tbrc_event_pool((1u << 24) | (1u << 16) | (1984 - 1024), 0, 160, 32, &k) == 0);     /* no AIC geometry */
	CHECK(tbrc_event_pool((1u << 24) | (1u << 16) | (1984 - 1024), IPD, 160, 0, &k) == 0);    /* empty pool */
	CHECK(tbrc_event_pool((1u << 16) | (0x720 + 160), 0x1000, 160, 32, &k) == 1 && k == 160);   /* one die */
	CHECK(tbrc_event_pool((1u << 16) | (0x720 + 191), 0x1000, 160, 32, &k) == 1 && k == 191);
	CHECK(tbrc_event_pool((1u << 16) | (0x720 + 192), 0x1000, 160, 32, &k) == 0);               /* apciec2's pool starts at 0xC0 */
	CHECK(tbrc_event_pool((1u << 16) | (0x720 + 0x100), 0x1000, 160, 32, &k) == 0);
	CHECK(tbrc_event_pool(0xffffffffu, 0x1000, 160, 32, &k) == 0);
}

/* the generic MSI plan: one frame, a block of lines per root, SPI = frame base + line - block */
static void t_msi_plan(void)
{
	const uint32_t IPD = 0x400;
	uint32_t blk = 0, k = 0;

	/* the M5 Pro: three roots with pools from 0x80, #msi-vectors 0x200, frame 160 + 96: apciec0 0x80, apciec1 0xe0, apciec2 0x140 */
	CHECK(tbrc_msi_plan(160, 96, 0x80, 0x200, 0x80, 0, 3, &blk) == 0 && blk == 0x80);
	CHECK(tbrc_msi_plan(160, 96, 0x80, 0x200, 0x80, 1, 3, &blk) == 0 && blk == 0xe0);
	CHECK(tbrc_msi_plan(160, 96, 0x80, 0x200, 0x80, 2, 3, &blk) == 0 && blk == 0x140 && blk + 96 <= 0x200);
	CHECK(tbrc_msi_plan(160, 96, 0x80, 0x200, 0x80, 3, 3, &blk) == -1);          /* ordinal out of range */
	CHECK(tbrc_msi_plan(160, 96, 0x80, 0x200, 0x80, 0, 0, &blk) == -1);          /* no root */
	CHECK(tbrc_msi_plan(160, 97, 0x80, 0x200, 0x80, 0, 1, &blk) == -1);          /* frame past table index 255 */
	CHECK(tbrc_msi_plan(160, 0, 0x80, 0x200, 0x80, 0, 1, &blk) == -1);
	CHECK(tbrc_msi_plan(140, 32, 0x80, 0x200, 0x80, 0, 1, &blk) == -1);          /* over the GPU SPIs 140..143 */
	CHECK(tbrc_msi_plan(160, 96, 0x80, 0x1a0, 0x80, 2, 3, &blk) == 0);           /* exactly fits */
	CHECK(tbrc_msi_plan(160, 96, 0x80, 0x19f, 0x80, 2, 3, &blk) == -1);          /* one line short */
	CHECK(tbrc_msi_plan(160, 96, 0x80, 0x400, 0x80, 0, 1, &blk) == -1);          /* a table value has 9 bits */
	CHECK(tbrc_msi_plan(160, 96, 0x80, 0x200, 0x90, 0, 3, &blk) == -1);     /* TB pools start inside a non-TB host's lines */
	CHECK(tbrc_msi_plan(160, 32, 0x80, 0x200, 0x80, 1, 3, &blk) == 0 && blk == 0xa0); /* the old frame: the ADT's own pool of apciec1 */
	/* events: line l of apciec1's block (0xe0 + j) is SPI 160 + j; neighbours' lines are not ours */
	CHECK(tbrc_event_spi((1u << 16) | (0x720 + 0xe0), 0x1000, 0xe0, 96, 160, &k) == 1 && k == 160);
	CHECK(tbrc_event_spi((1u << 16) | (0x720 + 0xe0 + 95), 0x1000, 0xe0, 96, 160, &k) == 1 && k == 255);
	CHECK(tbrc_event_spi((1u << 24) | (1u << 16) | (0x720 + 0xe0 + 96 - 1024), IPD, 0xe0, 96, 160, &k) == 0);
	CHECK(tbrc_event_spi((1u << 24) | (1u << 16) | (0x720 + 0xdf - 1024), IPD, 0xe0, 96, 160, &k) == 0);
	CHECK(tbrc_event_spi((1u << 16) | (0x720 + 0x17f), 0x1000, 0x140, 96, 160, &k) == 1 && k == 160 + 0x17f - 0x140);
}

/* tbrc_set: apciec1 (port 2) and apciec2 (port 3) behind one TB_RC; each call reaches only its own root's registers and state word */
static void t_two_roots(void)
{
	static struct hw H3;
	static struct tbsvc_rc R3;
	struct tbrc_set set;
	struct tbrc_cfg c;
	int64_t r;
	unsigned n;

	setup();
	memset(&H3, 0, sizeof H3);
	H3.gate = 0x300;
	H3.par0 = 0x3ff;
	H3.status = 3;
	c = R.cfg;
	c.port = 3;
	c.pool_base = 0xc0;
	CHECK(tbrc_init(&R3, &(struct tbrc_ops){&H3, h_rd, h_wr, h_now, 1}, &c) == TBSVC_OK);
	memset(&set, 0, sizeof set);
	set.root[2] = &R;
	set.root[3] = &R3;
	tbsvc_register(&s, TBSVC_CALL_RC, tbrc_set_handler, &set);
	/* port 3: ACIO of port 3 is off (only port 2's is on): refused, no access on either root */
	CHECK(call(3, TBRC_OP_PCIE, 1) == TBSVC_E_PRECOND && H3.writes == 0 && H.writes == 0 && H.reads == 0);
	s.state[3] = TBSVC_PRE_CIO_PS | TBSVC_PRE_ATC_PS;
	r = call(3, TBRC_OP_PCIE, 1);
	for (n = 0; r == TBSVC_PENDING && n < 50; n++)
		r = call(3, TBRC_OP_PCIE, 1);
	CHECK(r == TBSVC_OK && R3.gate_on && !R.gate_on);
	CHECK((s.state[3] & TBSVC_PRE_RC_UP) && !(s.state[2] & TBSVC_PRE_RC_UP));
	CHECK(H3.writes > 0 && H.writes == 0 && H.reads == 0);
	/* port 2 on its own registers */
	r = call(2, TBRC_OP_PCIE, 1);
	for (n = 0; r == TBSVC_PENDING && n < 50; n++)
		r = call(2, TBRC_OP_PCIE, 1);
	CHECK(r == TBSVC_OK && R.gate_on && (s.state[2] & TBSVC_PRE_RC_UP));
	/* QUERY answers per root */
	CHECK(call(3, TBRC_OP_QUERY, 0) == TBSVC_OK && (rr[1] & TBRC_ST_GATE_ON));
	/* port 3 off leaves port 2 on */
	r = call(3, TBRC_OP_PCIE, 0);
	for (n = 0; r == TBSVC_PENDING && n < 50; n++)
		r = call(3, TBRC_OP_PCIE, 0);
	CHECK(r == TBSVC_OK && !R3.gate_on && R.gate_on && !(s.state[3] & TBSVC_PRE_RC_UP) && (s.state[2] & TBSVC_PRE_RC_UP));
	/* MSI on port 3 needs port 3's DART bit, not port 2's */
	s.state[2] |= TBSVC_PRE_DART_UP;
	r = call(3, TBRC_OP_PCIE, 1);
	for (n = 0; r == TBSVC_PENDING && n < 50; n++)
		r = call(3, TBRC_OP_PCIE, 1);
	CHECK(r == TBSVC_OK && call(3, TBRC_OP_MSI, 1) == TBSVC_E_PRECOND && !R3.msi_on);
	/* a port with no root in the set, port 1 */
	set.root[3] = NULL;
	n = H3.reads + H3.writes;
	CHECK(call(3, TBRC_OP_QUERY, 0) == TBSVC_E_DENIED && H3.reads + H3.writes == n);
	CHECK(call(1, TBRC_OP_QUERY, 0) == TBSVC_E_PORT1);
	/* a root's own handler refuses the other port */
	tbsvc_register(&s, TBSVC_CALL_RC, tbrc_handler, &R3);
	CHECK(call(2, TBRC_OP_QUERY, 0) == TBSVC_E_DENIED);
	/* the port of a root: 2 or 3 only */
	c.port = 1;
	CHECK(tbrc_init(&R3, &(struct tbrc_ops){&H3, h_rd, h_wr, h_now, 1}, &c) == TBSVC_E_INVAL);
	c.port = 4;
	CHECK(tbrc_init(&R3, &(struct tbrc_ops){&H3, h_rd, h_wr, h_now, 1}, &c) == TBSVC_E_INVAL);
	c.port = 0;
	CHECK(tbrc_init(&R3, &(struct tbrc_ops){&H3, h_rd, h_wr, h_now, 1}, &c) == TBSVC_E_INVAL);
}

int main(void)
{
	struct tbrc_ops ops = {&H, h_rd, h_wr, h_now, 1};
	struct tbrc_cfg c;
	unsigned i, n;
	int64_t r;

	CHECK(TBSVC_FID(TBSVC_CALL_RC) == 0xC6000105u);
	t_event_pool();
	t_msi_plan();
	t_two_roots();
	/* init refusals */
	memset(&c, 0, sizeof c);
	CHECK(tbrc_init(&R, &ops, &c) == TBSVC_E_INVAL);
	setup();
	c = R.cfg;
	c.pool_count = 0x61 + 0x100;
	CHECK(tbrc_init(&R, &ops, &c) == TBSVC_E_INVAL);
	c = R.cfg;
	c.pool_count = 0x20;
	c.msi_lo = 0x1500041u;
	CHECK(tbrc_init(&R, &ops, &c) == TBSVC_E_INVAL);

	/* gate on needs ACIO ON */
	setup();
	s.state[2] = TBSVC_PRE_ATC_PS;
	CHECK(call(2, TBRC_OP_PCIE, 1) == TBSVC_E_PRECOND && H.writes == 0);
	/* isolation failed at launch: the gate stays off even with ACIO ON */
	setup();
	s.state[2] = TBSVC_PRE_CIO_PS;
	R.no_isolation = 1;
	CHECK(call(2, TBRC_OP_PCIE, 1) == TBSVC_E_PRECOND && H.writes == 0);
	R.no_isolation = 0;
	/* a parent that is not RUN */
	setup();
	H.par0 = 0x300;
	CHECK(call(2, TBRC_OP_PCIE, 1) == TBSVC_E_PRECOND && H.writes == 0);
	/* on, with the ACTUAL lagging two reads: one write, PENDING, then OK */
	setup();
	H.lag = 2;
	r = call(2, TBRC_OP_PCIE, 1);
	CHECK(r == TBSVC_PENDING);
	CHECK(H.writes == 1 && H.log[0].pa == GATE && H.log[0].v == 0x0f);
	for (n = 0; r == TBSVC_PENDING && n < 10; n++)
		r = call(2, TBRC_OP_PCIE, 1);
	CHECK(r == TBSVC_OK && H.writes == 1);
	CHECK(rr[1] & TBRC_ST_GATE_ON);
	CHECK(s.state[2] & TBSVC_PRE_RC_UP);
	CHECK(call(2, TBRC_OP_PCIE, 1) == TBSVC_OK && H.writes == 1); /* idempotent */
	/* MSI before the DART: refused, nothing written */
	{
		unsigned w0 = H.writes;

		CHECK(call(2, TBRC_OP_MSI, 1) == TBSVC_E_PRECOND && H.writes == w0);
	}
	s.state[2] |= TBSVC_PRE_DART_UP;
	/* the port not enabled: refused */
	H.status = 0;
	{
		unsigned w0 = H.writes;

		CHECK(call(2, TBRC_OP_MSI, 1) == TBSVC_E_PRECOND && H.writes == w0);
	}
	H.status = 1;
	{
		unsigned l0 = H.nlog, reads0, calls = 0, nl;
		int64_t m;

		do { /* resumable: at most TBRC_MSI_CHUNK entries per call, PENDING in between */
			nl = H.nlog;
			reads0 = H.reads;
			m = call(2, TBRC_OP_MSI, 1);
			calls++;
			CHECK(H.reads - reads0 + (H.nlog - nl) <= TBRC_CALL_ACCESSES && H.nlog - nl <= 3 + TBRC_MSI_CHUNK + 1);
			CHECK(!(m == TBSVC_PENDING && (rr[0] & TBRC_ST_MSI_ON)));
		} while (m == TBSVC_PENDING && calls < 10);
		CHECK(m == TBSVC_OK && calls == 2);
		CHECK(H.nlog - l0 == 1 + 2 + 32 + 1);
		CHECK(H.log[l0].pa == I2A + 0x80 && H.log[l0].v == 1);
		CHECK(H.log[l0 + 1].pa == P0 + 0x168 && H.log[l0 + 1].v == 0x01500040u);
		CHECK(H.log[l0 + 2].pa == P0 + 0x16c && H.log[l0 + 2].v == 0x1f0);
		for (i = 0; i < 32; i++)
			CHECK(H.log[l0 + 3 + i].pa == P0 + 0x3800 + 4 * (0xa0 + i) && H.log[l0 + 3 + i].v == (0x80000000u | (0xa0 + i)));
		CHECK(H.log[l0 + 35].pa == P0 + 0x124 && H.log[l0 + 35].v == 1);
		CHECK(call(2, TBRC_OP_MSI, 1) == TBSVC_OK && H.nlog == l0 + 36); /* idempotent */
	}
	CHECK(call(2, TBRC_OP_QUERY, 0) == TBSVC_OK && (rr[1] & TBRC_ST_MSI_ON));
	/* off refused with the MSI side on and with the DART up */
	CHECK(call(2, TBRC_OP_PCIE, 0) == TBSVC_E_PRECOND);
	{
		unsigned l0 = H.nlog, calls = 0;
		int64_t m;

		do {
			m = call(2, TBRC_OP_MSI, 0);
			calls++;
		} while (m == TBSVC_PENDING && calls < 10);
		CHECK(m == TBSVC_OK && calls == 2);
		CHECK(H.log[l0].pa == P0 + 0x124 && H.log[l0].v == 0);
		for (i = 0; i < 32; i++)
			CHECK(H.log[l0 + 1 + i].v == 0);
		CHECK(H.nlog == l0 + 33);
	}
	CHECK(call(2, TBRC_OP_PCIE, 0) == TBSVC_E_PRECOND); /* DART still up */
	s.state[2] &= (uint16_t)~TBSVC_PRE_DART_UP;
	H.lag = 0;
	{
		unsigned w0 = H.writes;

		CHECK(call(2, TBRC_OP_PCIE, 0) == TBSVC_OK);
		CHECK(H.writes == w0 + 1 && H.log[H.nlog - 1].pa == GATE && (H.log[H.nlog - 1].v & 0xf) == 0);
		CHECK(!(s.state[2] & TBSVC_PRE_RC_UP));
	}
	/* the generic plan: frame 160 + 96 on a block at 0xe0: table index = SPI, value = line; off stops half way too */
	setup();
	{
		struct tbrc_cfg g = R.cfg;
		unsigned l0, calls = 0;
		int64_t m;

		g.pool_base = 0xe0; g.pool_count = 96; g.spi_base = 160; g.spi_count = 96;
		CHECK(tbrc_init(&R, &(struct tbrc_ops){&H, h_rd, h_wr, h_now, 1}, &g) == TBSVC_OK);
		tbsvc_register(&s, TBSVC_CALL_RC, tbrc_handler, &R);
		s.state[2] = TBSVC_PRE_CIO_PS | TBSVC_PRE_ATC_PS;
		H.lag = 0;
		CHECK(call(2, TBRC_OP_PCIE, 1) == TBSVC_OK);
		s.state[2] |= TBSVC_PRE_DART_UP;
		H.status = 1;
		l0 = H.nlog;
		do {
			m = call(2, TBRC_OP_MSI, 1);
			calls++;
		} while (m == TBSVC_PENDING && calls < 20);
		CHECK(m == TBSVC_OK && calls == 6 && H.nlog - l0 == 3 + 96 + 1);
		for (i = 0; i < 96; i++)
			CHECK(H.log[l0 + 3 + i].pa == P0 + 0x3800 + 4 * (160 + i) && H.log[l0 + 3 + i].v == (0x80000000u | (0xe0 + i)));
		CHECK(H.log[l0 + 99].pa == P0 + 0x124 && H.log[l0 + 99].v == 1);
		/* off: MSICFG first, then every entry cleared once, from the top */
		l0 = H.nlog;
		calls = 0;
		do {
			m = call(2, TBRC_OP_MSI, 0);
			calls++;
		} while (m == TBSVC_PENDING && calls < 20);
		CHECK(m == TBSVC_OK && calls == 6 && H.nlog - l0 == 1 + 96);
		CHECK(H.log[l0].pa == P0 + 0x124 && H.log[l0].v == 0);
		for (i = 0; i < 96; i++)
			CHECK(H.log[l0 + 1 + i].pa == P0 + 0x3800 + 4 * (255 - i) && H.log[l0 + 1 + i].v == 0);
		/* on, interrupted by an off after one chunk: only the entries written are cleared, MSICFG is never set */
		l0 = H.nlog;
		CHECK(call(2, TBRC_OP_MSI, 1) == TBSVC_PENDING);
		CHECK(call(2, TBRC_OP_PCIE, 0) == TBSVC_E_PRECOND); /* the gate stays up while the table is half written */
		calls = 0;
		do {
			m = call(2, TBRC_OP_MSI, 0);
			calls++;
		} while (m == TBSVC_PENDING && calls < 20);
		CHECK(m == TBSVC_OK && calls == 1);
		CHECK(H.nlog - l0 == (3 + 16) + (1 + 16));
		for (i = l0; i < H.nlog; i++)
			CHECK(H.log[i].pa != P0 + 0x124 || H.log[i].v == 0);
	}
	/* a word that already reads ON: no write at all */
	setup();
	H.gate = 0x3ff;
	CHECK(call(2, TBRC_OP_PCIE, 1) == TBSVC_OK && H.writes == 0);
	/* an untrusted word (bit 28, TARGET != f) is never written */
	setup();
	H.gate = 0x10000300;
	CHECK(call(2, TBRC_OP_PCIE, 1) == TBSVC_E_HW && H.writes == 0);
	/* timeout keeps the request: ACTUAL never arrives */
	setup();
	H.lag = 1000000;
	r = call(2, TBRC_OP_PCIE, 1);
	for (n = 0; r == TBSVC_PENDING && n < 20000; n++)
		r = call(2, TBRC_OP_PCIE, 1);
	CHECK(r == TBSVC_E_TIMEOUT && H.writes == 1);
	/* port 3, bad op, bad arg */
	setup();
	CHECK(call(3, TBRC_OP_PCIE, 1) == TBSVC_E_DENIED && H.reads == 0 && H.writes == 0);
	CHECK(call(1, TBRC_OP_PCIE, 1) == TBSVC_E_PORT1);
	CHECK(call(2, 9, 0) == TBSVC_E_INVAL);
	CHECK(call(2, TBRC_OP_PCIE, 2) == TBSVC_E_INVAL);
	if (fails)
		return 1;
	printf("test_tbsvc_rc: ok\n");
	return 0;
}
