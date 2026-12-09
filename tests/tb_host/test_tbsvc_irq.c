/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* test_tbsvc_irq.c: the Thunderbolt interrupt plan (EVENTS-PORTS plan A.2/A.5): blocks 576 / 640, port 1 never forwarded and its lines refused
 * elsewhere, counts and duplicates refused per port, the HPM line +30, the record flags, plan equality, the SPMI bank arithmetic and the
 * foreign-enable check. The vectors are the M5 Pro ADT's (the aic-irq lists of TbAcpi.asl). */
// TB_SOURCES: tbsvc_irq.c
#include <stdio.h>
#include <string.h>
#include "tbsvc_irq.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static void fill(struct tbirq_port_in *p, uint32_t rx0, uint32_t tx0, uint32_t par, const uint32_t cpu[4], uint32_t dart)
{
	unsigned i;

	memset(p, 0, sizeof *p);
	p->present = 1;
	p->enabled = 1;
	p->n_acio = 25;
	p->n_cpu = 4;
	p->n_dart = 1;
	for (i = 0; i < 12; i++) {
		p->acio[i] = rx0 + i;
		p->acio[12 + i] = tx0 + i;
	}
	p->acio[24] = par;
	memcpy(p->cpu, cpu, sizeof p->cpu);
	p->dart[0] = dart;
}

static void m5(struct tbirq_port_in in[3])
{
	static const uint32_t c0[4] = {0x346, 0x345, 0x348, 0x347}, c1[4] = {0x350, 0x34f, 0x352, 0x351}, c2[4] = {0x35a, 0x359, 0x35c, 0x35b};

	fill(&in[0], 0x637, 0x62b, 0x648, c0, 0x646);
	fill(&in[1], 0x657, 0x64b, 0x668, c1, 0x666);
	fill(&in[2], 0x677, 0x66b, 0x688, c2, 0x686);
	in[1].hpm = in[2].hpm = 1;
	in[1].pcie = 1;
}

/* tbirq_fill's accessor: every node exists with its expected count */
static int fake_irqs(void *ctx, const char *path, uint32_t *out, unsigned max)
{
	int n = strstr(path, "acio-cpu") ? 4 : strstr(path, "dart-acio") ? 1 : strstr(path, "acio") ? 25 : 1;
	unsigned i;

	(void)ctx;
	for (i = 0; i < (unsigned)n && i < max; i++)
		out[i] = 0x100u + i;
	return n;
}

int main(void)
{
	struct tbirq_port_in in[3];
	struct tbirq_plan pl, pl2;
	struct tbirq_spmi_bit b;
	uint32_t en[TBIRQ_SPMI_BANKS];
	unsigned i, n2 = 0, n3 = 0;

	CHECK(tbirq_base(2) == 576 && tbirq_base(3) == 640);
	CHECK(tbirq_port_of_intid(511) == 0 && tbirq_port_of_intid(512) == 1 && tbirq_port_of_intid(576) == 2 && tbirq_port_of_intid(639) == 2 &&
	      tbirq_port_of_intid(640) == 3 && tbirq_port_of_intid(703) == 3 && tbirq_port_of_intid(704) == 0);
	CHECK(tbirq_plan_build(NULL, &pl) == TBIRQ_E_ARG);

	m5(in);
	in[0].enabled = 1; /* a policy bit of port 1 is ignored */
	CHECK(tbirq_plan_build(in, &pl) == TBIRQ_OK);
	CHECK(pl.p[0].port == 1 && pl.p[0].flags == TBIRQ_F_PRESENT && pl.p[0].intid_base == 0 && pl.p[0].hpm_intid == 0);
	CHECK(pl.p[1].flags == (TBIRQ_F_PRESENT | TBIRQ_F_ENABLED | TBIRQ_F_NHI_FWD | TBIRQ_F_HPM_EV | TBIRQ_F_PCIE));
	CHECK(pl.p[2].flags == (TBIRQ_F_PRESENT | TBIRQ_F_ENABLED | TBIRQ_F_NHI_FWD | TBIRQ_F_HPM_EV));
	CHECK(pl.p[1].intid_base == 576 && pl.p[1].hpm_intid == 606 && pl.p[2].intid_base == 640 && pl.p[2].hpm_intid == 670);
	CHECK(pl.p[1].n_acio == 25 && pl.p[1].n_cpu == 4 && pl.p[1].n_dart == 1);
	CHECK(pl.nrows == 60);
	for (i = 0; i < pl.nrows; i++) {
		const struct tbirq_row *r = &pl.row[i];

		CHECK(r->port == 2 || r->port == 3);
		CHECK(r->intid == tbirq_base(r->port) + r->index && r->index < TBIRQ_NFWD);
		CHECK(r->vector < 0x637 || r->vector > 0x648); /* no port-1 acio line */
		CHECK(r->vector != 0x646 && (r->vector < 0x345 || r->vector > 0x348));
		if (r->port == 2)
			n2++;
		else
			n3++;
	}
	CHECK(n2 == 30 && n3 == 30);
	/* RX ring 0 of port 2 = AIC 0x657 -> 576, TX0 0x64b -> 588, parity 0x668 -> 600, acio-cpu1 first 0x350 -> 601, dart-acio1 0x666 -> 605 */
	CHECK(pl.row[0].vector == 0x657 && pl.row[0].intid == 576);
	CHECK(pl.row[12].vector == 0x64b && pl.row[12].intid == 588);
	CHECK(pl.row[24].vector == 0x668 && pl.row[24].intid == 600);
	CHECK(pl.row[25].vector == 0x350 && pl.row[25].intid == 601);
	CHECK(pl.row[29].vector == 0x666 && pl.row[29].intid == 605);
	CHECK(pl.row[30].vector == 0x677 && pl.row[30].intid == 640);

	/* equality: the same input gives an equal plan; one changed vector does not */
	CHECK(tbirq_plan_build(in, &pl2) == TBIRQ_OK && tbirq_plan_equal(&pl, &pl2));
	in[2].dart[0] = 0x687;
	CHECK(tbirq_plan_build(in, &pl2) == TBIRQ_OK && !tbirq_plan_equal(&pl, &pl2));

	/* a port-1 line in port 3's list: port 3 refused, port 2 unchanged */
	m5(in);
	in[2].acio[5] = 0x63c;
	CHECK(tbirq_plan_build(in, &pl) == TBIRQ_OK);
	CHECK(pl.p[2].refused == TBIRQ_REFUSED_PORT1 && !(pl.p[2].flags & TBIRQ_F_NHI_FWD) && pl.p[2].intid_base == 0 && pl.nrows == 30);
	CHECK(pl.p[1].flags & TBIRQ_F_NHI_FWD);

	/* a short list, a duplicate inside a port, a duplicate across ports */
	m5(in);
	in[1].n_cpu = 3;
	CHECK(tbirq_plan_build(in, &pl) == TBIRQ_OK && pl.p[1].refused == TBIRQ_REFUSED_COUNT && pl.nrows == 30 && pl.row[0].port == 3);
	m5(in);
	in[1].cpu[2] = in[1].cpu[0];
	CHECK(tbirq_plan_build(in, &pl) == TBIRQ_OK && pl.p[1].refused == TBIRQ_REFUSED_DUP);
	m5(in);
	in[2].dart[0] = 0x666;
	CHECK(tbirq_plan_build(in, &pl) == TBIRQ_OK && pl.p[1].refused == 0 && pl.p[2].refused == TBIRQ_REFUSED_DUP);

	/* policy off, node missing, no HPM path */
	m5(in);
	in[2].enabled = 0;
	in[1].hpm = 0;
	memset(&in[0], 0, sizeof in[0]);
	CHECK(tbirq_plan_build(in, &pl) == TBIRQ_OK);
	CHECK(pl.p[0].flags == 0 && pl.p[2].flags == TBIRQ_F_PRESENT && pl.p[2].refused == TBIRQ_REFUSED_DISABLED);
	CHECK(pl.p[1].flags == (TBIRQ_F_PRESENT | TBIRQ_F_ENABLED | TBIRQ_F_NHI_FWD | TBIRQ_F_PCIE) && pl.p[1].hpm_intid == 606);

	/* the DP event line (+40): off by default (dp_intid 0, flags as before), on for ports 2 and 3 with NHI_FWD, never port 1 */
	m5(in);
	CHECK(tbirq_plan_build(in, &pl) == TBIRQ_OK);
	CHECK(pl.p[0].dp_intid == 0 && pl.p[1].dp_intid == 0 && pl.p[2].dp_intid == 0);
	CHECK(!(pl.p[1].flags & TBIRQ_F_DP_EV) && !(pl.p[2].flags & TBIRQ_F_DP_EV));
	CHECK(pl.p[1].flags == (TBIRQ_F_PRESENT | TBIRQ_F_ENABLED | TBIRQ_F_NHI_FWD | TBIRQ_F_HPM_EV | TBIRQ_F_PCIE));
	CHECK(pl.p[1].intid_base == 576 && pl.p[1].hpm_intid == 606 && pl.p[2].intid_base == 640 && pl.p[2].hpm_intid == 670);
	CHECK(tbirq_plan_build(in, &pl2) == TBIRQ_OK && tbirq_plan_equal(&pl, &pl2));
	in[1].dp = in[2].dp = 1;
	CHECK(tbirq_plan_build(in, &pl2) == TBIRQ_OK);
	CHECK(pl2.p[1].dp_intid == 616 && pl2.p[2].dp_intid == 680 && TBIRQ_F_DP_EV == 0x20u);
	CHECK(pl2.p[1].flags == (pl.p[1].flags | TBIRQ_F_DP_EV) && pl2.p[2].flags == (pl.p[2].flags | TBIRQ_F_DP_EV));
	CHECK(pl2.p[1].hpm_intid == 606 && pl2.nrows == 60 && !tbirq_plan_equal(&pl, &pl2)); /* only dp_intid and the flag differ */
	CHECK(tbirq_plan_build(in, &pl) == TBIRQ_OK && tbirq_plan_equal(&pl, &pl2));
	{
		struct tbirq_plan pl3 = pl2;

		pl3.p[1].dp_intid = 0; /* the same flags, only dp_intid differs */
		CHECK(!tbirq_plan_equal(&pl3, &pl2));
		pl3 = pl2;
		pl3.p[2].dp_intid = 0;
		CHECK(!tbirq_plan_equal(&pl3, &pl2));
	}
	/* port 1 never: even with dp set on its input */
	in[0].dp = 1;
	CHECK(tbirq_plan_build(in, &pl) == TBIRQ_OK && pl.p[0].dp_intid == 0 && pl.p[0].flags == TBIRQ_F_PRESENT);
	/* a port without NHI_FWD (a refused list, or disabled) gets no DP line */
	in[1].n_cpu = 3;
	in[2].enabled = 0;
	CHECK(tbirq_plan_build(in, &pl) == TBIRQ_OK);
	CHECK(pl.p[1].refused == TBIRQ_REFUSED_COUNT && pl.p[1].dp_intid == 0 && !(pl.p[1].flags & TBIRQ_F_DP_EV));
	CHECK(pl.p[2].refused == TBIRQ_REFUSED_DISABLED && pl.p[2].dp_intid == 0 && !(pl.p[2].flags & TBIRQ_F_DP_EV));
	/* tbirq_fill leaves the policy bit 0; tbirq_dp_policy sets it only in an OB_DCPX build (this test is built without) */
	tbirq_fill(in, fake_irqs, NULL);
	CHECK(!in[0].dp && !in[1].dp && !in[2].dp);
	tbirq_dp_policy(in);
#ifdef OB_DCPX
	CHECK(!in[0].dp && in[1].dp && in[2].dp);
#else
	CHECK(!in[0].dp && !in[1].dp && !in[2].dp);
#endif

	/* sentinels */
	CHECK(TBIRQ_SENT(2, 0) == 0x0B7B0200u && TBIRQ_SENT(3, 30) == 0x0B7B031Eu && TBIRQ_SENT(2, 36) == 0x0B7B0224u);
	CHECK(TBIRQ_SENT_EN(2) == 0x0B7BE002u && TBIRQ_SENT_HPM(3) == 0x0B7BF003u);

	/* SPMI controller words: hpm1 cell 0x25 = bank 1 bit 5, hpm2 cell 0x0b = bank 0 bit 11 */
	CHECK(tbirq_spmi_bit(0x25, &b) == 0 && b.bank == 1 && b.enable_off == 0x404 && b.status_off == 0x604 && b.mask == 0x20);
	CHECK(tbirq_spmi_bit(0x0b, &b) == 0 && b.bank == 0 && b.enable_off == 0x400 && b.status_off == 0x600 && b.mask == 0x800);
	CHECK(tbirq_spmi_bit(288, &b) == -1 && tbirq_spmi_bit(287, &b) == 0 && b.bank == 8 && b.mask == 0x80000000u);
	memset(en, 0, sizeof en);
	tbirq_spmi_bit(0x25, &b);
	CHECK(tbirq_spmi_foreign(en, &b) == 0);
	en[1] = 0x20;
	CHECK(tbirq_spmi_foreign(en, &b) == 0);
	en[1] = 0x80000020u; /* hpm5's event bit in the same word */
	CHECK(tbirq_spmi_foreign(en, &b) == 2);
	en[1] = 0x20;
	en[0] = 0x800; /* hpm0 (port 1) bank 0 bit 11 */
	CHECK(tbirq_spmi_foreign(en, &b) == 1);

	/* the PCIe service flag: TB_RC / TB_DART per root (port 2 apciec1, port 3 apciec2), never port 1 */
	tbirq_fill(in, fake_irqs, NULL);
	CHECK(in[0].present && !in[0].enabled && !in[0].pcie);
	CHECK(in[1].present && in[1].enabled && in[1].pcie && in[2].present && in[2].enabled && in[2].pcie);

	/* the rate window: max events per window pass, the next one trips; a new window starts after win ticks; reset reopens; a clock that
	 * goes back opens a new window (never a stuck trip) */
	{
		struct tbirq_rate r = {0, 0};
		unsigned k, trips = 0;

		for (k = 0; k < 64; k++)
			trips += (unsigned)tbirq_rate_note(&r, 1000 + k, 100, 64);
		CHECK(trips == 0 && r.n == 64 && r.t0 == 1000);
		CHECK(tbirq_rate_note(&r, 1064, 100, 64) == 1 && tbirq_rate_note(&r, 1099, 100, 64) == 1);
		CHECK(tbirq_rate_note(&r, 1100, 100, 64) == 0 && r.t0 == 1100 && r.n == 1);
		for (k = 0; k < 70; k++)
			(void)tbirq_rate_note(&r, 1100, 100, 64);
		CHECK(tbirq_rate_note(&r, 1101, 100, 64) == 1);
		tbirq_rate_reset(&r);
		CHECK(tbirq_rate_note(&r, 1102, 100, 64) == 0 && r.n == 1 && r.t0 == 1102);
		CHECK(tbirq_rate_note(&r, 50, 100, 64) == 0 && r.t0 == 50 && r.n == 1);
		CHECK(tbirq_rate_note(&r, 60, 100, 0) == 1); /* max 0: every event trips */
	}

	if (fails) {
		printf("test_tbsvc_irq: %d failure(s)\n", fails);
		return 1;
	}
	printf("test_tbsvc_irq: ok\n");
	return 0;
}
