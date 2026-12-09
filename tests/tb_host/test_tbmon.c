// TB_SOURCES: tbmon.c tbsvc_allow_t6050.c tbsvc_allow.c hpm_mediator.c hpm_decode.c
/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* test_tbmon.c: host tests of the read-only monitor commands. Fake MMIO + fake SPMI register file; the expected TBV
 * lines are typed by hand from the check definitions in tbmon.h (H1 / H2 / H4a) and the register values below (never
 * produced by the code under test). Addresses are the ADT PMGR power-state records of the M5 Pro. */
#include <stdio.h>
#include <string.h>
#include "tbmon.h"
#include "hpm_decode.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
#define CHECK_STR(got, want) do { if (strcmp((got), (want))) { printf("FAIL line %d:\n got: %s\n want: %s\n", __LINE__, (got), (want)); fails++; } } while (0)

#define MAXM 64
struct fake {
	struct { uint64_t a; uint32_t v; } mem[MAXM];
	unsigned nmem;
	uint64_t fault_at;           /* 0 = none */
	uint64_t reads[256]; unsigned nreads;
	unsigned writes;
	uint8_t reg[4][256][0x40];   /* SPMI register file per port */
	int bad_reg;                 /* register that fails on every port; -1 none */
	unsigned hpm_reads[4];
	int link;                    /* link_alive result */
};

static void mem_set(struct fake *f, uint64_t a, uint32_t v) { f->mem[f->nmem].a = a; f->mem[f->nmem++].v = v; }

static int r_safe(void *c, uint64_t a, uint32_t *v)
{
	struct fake *f = c;
	unsigned i;
	if (f->nreads < 256) f->reads[f->nreads++] = a;
	if (f->fault_at == a) return 1;
	*v = 0;
	for (i = 0; i < f->nmem; i++) if (f->mem[i].a == a) *v = f->mem[i].v;
	return 0;
}
static uint32_t o_read(void *c, uint64_t a) { uint32_t v; r_safe(c, a, &v); return v; }
static void o_write(void *c, uint64_t a, uint32_t v) { (void)a; (void)v; ((struct fake *)c)->writes++; }
static int bus_read(void *c, unsigned port, uint8_t reg, uint8_t *buf, unsigned len)
{
	struct fake *f = c;
	f->hpm_reads[port]++;
	if (f->bad_reg == reg) return TB_ERR_TIMEOUT;
	memcpy(buf, f->reg[port][reg], len);
	return TB_OK;
}
static int bus_write(void *c, unsigned port, uint8_t reg, const uint8_t *buf, unsigned len)
{
	(void)port; (void)reg; (void)buf; (void)len; ((struct fake *)c)->writes++; return TB_OK;
}
static int link_alive(void *c) { return ((struct fake *)c)->link; }

static struct tb_ops ops;
static struct hpm_med_bus bus;
static struct tbmon_plat plat;
static void setup(struct fake *f)
{
	memset(f, 0, sizeof *f);
	f->bad_reg = -1; f->link = 1;
	memset(&ops, 0, sizeof ops);
	ops.ctx = f; ops.read32 = o_read; ops.write32 = o_write;
	bus.ctx = f; bus.read_reg = bus_read; bus.write_reg = bus_write;
	plat.ops = &ops; plat.read32_safe = r_safe; plat.ctx = f; plat.hpm = &bus; plat.med = 0; plat.link_alive = link_alive;
}

/* ATC0 (port 1) PS words and the debug-link registers: never read. */
static int touched_port1(const struct fake *f)
{
	static const uint64_t atc0[] = {0x280600208ULL, 0x280600280ULL, 0x280600288ULL, 0x280600338ULL, 0x280600340ULL,
					0x280600348ULL, 0x288300148ULL, 0x288300150ULL, 0x288300158ULL};
	unsigned i, j;
	for (i = 0; i < f->nreads; i++) for (j = 0; j < sizeof atc0 / sizeof atc0[0]; j++) if (f->reads[i] == atc0[j]) return 1;
	return f->hpm_reads[1] != 0;
}
static int was_read(const struct fake *f, uint64_t a) { unsigned i; for (i = 0; i < f->nreads; i++) if (f->reads[i] == a) return 1; return 0; }

static void test_pmgr(void)
{
	struct fake f; char o[1024]; int rc;
	/* no dock: ATC1_CIO gated 0x300, reconfig idle, hpm data 0 */
	setup(&f); mem_set(&f, 0x280600290ULL, 0x00000300);
	rc = tbmon_pmgr(&plat, o, sizeof o);
	CHECK(rc == TBMON_PASS);
	CHECK(strstr(o, "TBV H1 PASS ps_cio=0x300 reconfig=0x00000000 hpm_data=0x00000000 faults=0 link=alive\n") != 0);
	CHECK(strstr(o, "TBMON ps ATC1_CIO 0x280600290=0x00000300\n") != 0);
	CHECK(!touched_port1(&f) && f.writes == 0);
	CHECK(was_read(&f, 0x2806002e8ULL) && was_read(&f, 0x280620060ULL) && f.hpm_reads[2] == 1 && f.hpm_reads[3] == 1);
	/* dock on port 2: data word 0x00800001, ATC1_CIO on 0x3ff, reconfig busy bit 3 */
	setup(&f); mem_set(&f, 0x280600290ULL, 0x000003ff); mem_set(&f, 0x280620060ULL, 0x8);
	f.reg[2][0x5f][0] = 0x01; f.reg[2][0x5f][2] = 0x80; f.reg[3][0x5f][0] = 0x10; /* port 3 data 0x10 */
	rc = tbmon_pmgr(&plat, o, sizeof o);
	CHECK(rc == TBMON_PASS);
	CHECK(strstr(o, "TBV H1 PASS ps_cio=0x3ff reconfig=0x00000008 hpm_data=0x00800011 faults=0 link=alive\n") != 0);
	/* fault on the 2nd CIO word: the verdict names the address, nothing after it is read */
	setup(&f); f.fault_at = 0x280600298ULL;
	rc = tbmon_pmgr(&plat, o, sizeof o);
	CHECK(rc == TBMON_FAIL);
	CHECK(strstr(o, "TBV H1 FAIL fault=0x280600298\n") != 0 && !strstr(o, "TBV H1 PASS"));
	CHECK(!was_read(&f, 0x280620060ULL));
	/* fault on the reconfig register */
	setup(&f); f.fault_at = 0x280620060ULL;
	rc = tbmon_pmgr(&plat, o, sizeof o);
	CHECK(rc == TBMON_FAIL && strstr(o, "TBV H1 FAIL fault=0x280620060\n"));
	/* hpm bus error on port 3 */
	setup(&f); f.bad_reg = 0x5f;
	rc = tbmon_pmgr(&plat, o, sizeof o);
	CHECK(rc == TBMON_FAIL && strstr(o, "TBV H1 FAIL bus=hpm2\n"));
	/* link lost */
	setup(&f); f.link = 0;
	rc = tbmon_pmgr(&plat, o, sizeof o);
	CHECK(rc == TBMON_FAIL && strstr(o, "TBV H1 FAIL link=lost\n") && !strstr(o, "PASS"));
	/* no hpm transport, no link probe: keys say na, still a PASS */
	setup(&f); plat.hpm = 0; plat.link_alive = 0; plat.read32_safe = 0;
	mem_set(&f, 0x280600290ULL, 0x300);
	rc = tbmon_pmgr(&plat, o, sizeof o);
	CHECK(rc == TBMON_PASS && strstr(o, "TBV H1 PASS ps_cio=0x300 reconfig=0x00000000 hpm_data=na faults=0 link=na\n"));
	/* output buffer too small */
	setup(&f);
	rc = tbmon_pmgr(&plat, o, 20);
	CHECK(rc == TBMON_E_BUF && strlen(o) == 19);
}

static void test_hpm(void)
{
	struct fake f; char o[512]; int rc; struct hpm_med med;
	/* port 2: USB4 attach. Data word R0 | R23 | R27:25 = 3 -> 0x06800001; hand decode (10 s1.5, 1.7): CIO present (N16 from R23),
	 * generation 3 (N23), cable speed field N27:25 = 3 -> reported 3. Status raw 0x00000003, identity first bytes ac 05 12 20 -> 0x201205ac. */
	setup(&f);
	f.reg[2][0x5f][0] = 0x01; f.reg[2][0x5f][2] = 0x80; f.reg[2][0x5f][3] = 0x06;
	f.reg[2][0x1a][0] = 0x03;
	f.reg[2][0x49][0] = 0xac; f.reg[2][0x49][1] = 0x05; f.reg[2][0x49][2] = 0x12; f.reg[2][0x49][3] = 0x20;
	rc = tbmon_hpm(&plat, 2, o, sizeof o);
	CHECK(rc == TBMON_PASS);
	CHECK_STR(o, "TBV H2 PASS port=2 data=0x06800001 status=0x00000003 cio=1 gen=3 spd=3 plugcnt=na id49=0x201205ac r24=ok r59=ok\n");
	CHECK(f.writes == 0 && !touched_port1(&f) && f.hpm_reads[3] == 0);
	/* plug count from the mediator, probes absent */
	hpm_med_init(&med, &bus); med.port[0].plug_count = 3; med.port[1].plug_count = 7;
	plat.med = &med; f.bad_reg = 0x24;
	rc = tbmon_hpm(&plat, 3, o, sizeof o);
	CHECK(rc == TBMON_FAIL); /* port 3 has no data in this fake: cio=0 */
	CHECK_STR(o, "TBV H2 FAIL cio=0 data=0x00000000\n");
	f.reg[3][0x5f][2] = 0x80; f.reg[3][0x5f][0] = 0x01;
	rc = tbmon_hpm(&plat, 3, o, sizeof o);
	CHECK(rc == TBMON_PASS);
	CHECK_STR(o, "TBV H2 PASS port=3 data=0x00800001 status=0x00000000 cio=1 gen=3 spd=0 plugcnt=7 id49=0x00000000 r24=absent r59=ok\n");
	rc = tbmon_hpm(&plat, 2, o, sizeof o);
	CHECK(strstr(o, "plugcnt=3 ") != 0);
	/* 0x49 unreadable: id49=na, still a PASS */
	setup(&f); f.bad_reg = 0x49; f.reg[2][0x5f][0] = 0x01; f.reg[2][0x5f][2] = 0x80;
	rc = tbmon_hpm(&plat, 2, o, sizeof o);
	CHECK(rc == TBMON_PASS && strstr(o, " id49=na r24=ok r59=ok\n"));
	/* bus errors name the register */
	setup(&f); f.bad_reg = 0x1a;
	rc = tbmon_hpm(&plat, 2, o, sizeof o);
	CHECK(rc == TBMON_FAIL && !strcmp(o, "TBV H2 FAIL bus=0x1a\n"));
	setup(&f); f.bad_reg = 0x5f;
	rc = tbmon_hpm(&plat, 2, o, sizeof o);
	CHECK(rc == TBMON_FAIL && !strcmp(o, "TBV H2 FAIL bus=0x5f\n"));
	/* port 1: refused with a script-visible line, no transport access at all */
	setup(&f);
	rc = tbmon_hpm(&plat, 1, o, sizeof o);
	CHECK(rc == TBMON_E_PORT1 && !strcmp(o, "TBV H2 FAIL refused=port1\n"));
	CHECK(f.hpm_reads[0] + f.hpm_reads[1] + f.hpm_reads[2] + f.hpm_reads[3] == 0);
	/* port 0 / 4 / 99: argument error, no output, no access */
	setup(&f);
	CHECK(tbmon_hpm(&plat, 0, o, sizeof o) == TBMON_E_ARG && o[0] == 0);
	CHECK(tbmon_hpm(&plat, 4, o, sizeof o) == TBMON_E_ARG);
	CHECK(f.hpm_reads[2] + f.hpm_reads[3] == 0);
}

static void test_fwpeek(void)
{
	struct fake f; char o[256]; int rc;
	/* port 2 on, idle, preloaded firmware word */
	setup(&f); mem_set(&f, 0x280600290ULL, 0x3ff); mem_set(&f, 0x2a9000000ULL, 0x12345678);
	rc = tbmon_fwpeek(&plat, 2, o, sizeof o);
	CHECK(rc == TBMON_PASS);
	CHECK_STR(o, "TBV H4a PASS ps=0x3ff reconfig=idle fw_present=1 txt0=0x12345678\n");
	CHECK(f.writes == 0 && was_read(&f, 0x2a9000000ULL) && !was_read(&f, 0x2a9080000ULL));
	/* busy bit 3 of 0x280620060 (port 2 = CIO1: bit 2*1+1) */
	setup(&f); mem_set(&f, 0x280600290ULL, 0x3ff); mem_set(&f, 0x280620060ULL, 0x8); mem_set(&f, 0x2a9000000ULL, 0xffffffff);
	rc = tbmon_fwpeek(&plat, 2, o, sizeof o);
	CHECK(rc == TBMON_PASS && !strcmp(o, "TBV H4a PASS ps=0x3ff reconfig=busy fw_present=0 txt0=0xffffffff\n"));
	/* bit 5 is port 3's: port 2 stays idle */
	setup(&f); mem_set(&f, 0x280600290ULL, 0x3ff); mem_set(&f, 0x280620060ULL, 0x20); mem_set(&f, 0x2a9000000ULL, 0x1);
	rc = tbmon_fwpeek(&plat, 2, o, sizeof o);
	CHECK(strstr(o, "reconfig=idle") != 0);
	/* PS off: stage=ps and the firmware window is NOT read */
	setup(&f); mem_set(&f, 0x280600290ULL, 0x300); mem_set(&f, 0x2a9000000ULL, 0x12345678);
	rc = tbmon_fwpeek(&plat, 2, o, sizeof o);
	CHECK(rc == TBMON_FAIL && !strcmp(o, "TBV H4a FAIL stage=ps ps=0x300\n"));
	CHECK(!was_read(&f, 0x2a9000000ULL));
	/* firmware word zero: fw_present=0 */
	setup(&f); mem_set(&f, 0x280600290ULL, 0x3ff);
	rc = tbmon_fwpeek(&plat, 2, o, sizeof o);
	CHECK(rc == TBMON_PASS && strstr(o, "fw_present=0 txt0=0x00000000\n"));
	/* fault in the firmware window */
	setup(&f); mem_set(&f, 0x280600290ULL, 0x3ff); f.fault_at = 0x2a9000000ULL;
	rc = tbmon_fwpeek(&plat, 2, o, sizeof o);
	CHECK(rc == TBMON_FAIL && !strcmp(o, "TBV H4a FAIL fault=0x2a9000000\n"));
	/* port 3: ATC2_CIO word, acio2 segment, busy bit 5 */
	setup(&f); mem_set(&f, 0x2806002e8ULL, 0x2ff); mem_set(&f, 0x280620060ULL, 0x20); mem_set(&f, 0x381000000ULL, 0xdeadbeef);
	rc = tbmon_fwpeek(&plat, 3, o, sizeof o);
	CHECK(rc == TBMON_PASS && !strcmp(o, "TBV H4a PASS ps=0x2ff reconfig=busy fw_present=1 txt0=0xdeadbeef\n"));
	/* port 1: refused, nothing read; port 7: argument error */
	setup(&f);
	rc = tbmon_fwpeek(&plat, 1, o, sizeof o);
	CHECK(rc == TBMON_E_PORT1 && !strcmp(o, "TBV H4a FAIL refused=port1\n") && f.nreads == 0);
	CHECK(tbmon_fwpeek(&plat, 7, o, sizeof o) == TBMON_E_ARG && f.nreads == 0);
}

static void test_run(void)
{
	struct fake f; char o[1024];
	setup(&f); mem_set(&f, 0x280600290ULL, 0x300);
	CHECK(tbmon_run(&plat, "pmgr", o, sizeof o) == TBMON_PASS && strstr(o, "TBV H1 PASS"));
	CHECK(tbmon_run(&plat, "  pmgr", o, sizeof o) == TBMON_PASS);
	f.reg[2][0x5f][0] = 1; f.reg[2][0x5f][2] = 0x80;
	CHECK(tbmon_run(&plat, "hpm 2", o, sizeof o) == TBMON_PASS && strstr(o, "TBV H2 PASS port=2 "));
	CHECK(tbmon_run(&plat, "hpm\t2 ", o, sizeof o) == TBMON_PASS);
	CHECK(tbmon_run(&plat, "hpm 1", o, sizeof o) == TBMON_E_PORT1);
	mem_set(&f, 0x2806002e8ULL, 0x3ff); mem_set(&f, 0x381000000ULL, 5);
	CHECK(tbmon_run(&plat, "fwpeek 3", o, sizeof o) == TBMON_PASS && strstr(o, "TBV H4a PASS ps=0x3ff"));
	CHECK(tbmon_run(&plat, "fwpeek", o, sizeof o) == TBMON_E_ARG);
	CHECK(tbmon_run(&plat, "hpm x", o, sizeof o) == TBMON_E_ARG);
	CHECK(tbmon_run(&plat, "hpm 2 3", o, sizeof o) == TBMON_E_ARG);
	CHECK(tbmon_run(&plat, "hpm 123", o, sizeof o) == TBMON_E_ARG);
	CHECK(tbmon_run(&plat, "pmgrx", o, sizeof o) == TBMON_E_ARG);
	CHECK(tbmon_run(&plat, "wr32 0x0 1", o, sizeof o) == TBMON_E_ARG); /* no write command exists */
	CHECK(tbmon_run(&plat, "", o, sizeof o) == TBMON_E_ARG);
	CHECK(f.writes == 0);
}

/* `tb hpm <port> <reg> [len]` and `tb ps`: raw allow-listed reads; port 1 refused before any bus access. */
static void test_raw(void)
{
	struct fake f;
	char out[1024];
	int i;

	setup(&f);
	f.reg[2][0x1a][0] = 0xde; f.reg[2][0x1a][1] = 0xad; f.reg[2][0x1a][2] = 0x01; f.reg[2][0x1a][3] = 0x0f; f.reg[2][0x1a][4] = 0x7e;
	CHECK(tbmon_run(&plat, "hpm 2 0x1a 5", out, sizeof out) == TBMON_PASS);
	CHECK_STR(out, "tb hpm: port=2 reg=0x1a len=5 data=dead010f7e\n");
	CHECK(tbmon_run(&plat, "hpm 2 0x1a", out, sizeof out) == TBMON_PASS); /* default length of 0x1a is 5 */
	CHECK_STR(out, "tb hpm: port=2 reg=0x1a len=5 data=dead010f7e\n");
	f.reg[3][0x14][10] = 0x80;
	CHECK(tbmon_run(&plat, "hpm 3 0x14", out, sizeof out) == TBMON_PASS);
	CHECK_STR(out, "tb hpm: port=3 reg=0x14 len=11 data=0000000000000000000080\n");
	CHECK(tbmon_run(&plat, "hpm 3 0x28 4", out, sizeof out) == TBMON_PASS);
	CHECK(tbmon_run(&plat, "hpm\t2  0x49  64", out, sizeof out) == TBMON_PASS);
	CHECK(f.writes == 0);
	/* port 1: refused with a clear line before the bus is touched */
	setup(&f);
	CHECK(tbmon_run(&plat, "hpm 1 0x1a 4", out, sizeof out) == TBMON_E_PORT1);
	CHECK_STR(out, "tb hpm: refused port=1 (the debug link; only port 2 or 3)\n");
	CHECK(f.hpm_reads[1] == 0 && f.hpm_reads[2] == 0 && f.hpm_reads[3] == 0 && f.nreads == 0);
	/* not on the list, bad port, bad length, bad syntax: nothing is read */
	CHECK(tbmon_run(&plat, "hpm 2 0x18 4", out, sizeof out) == TBMON_E_ARG); /* 0x18 is the event-clear register: never allowed */
	CHECK_STR(out, "tb hpm: port=2 reg=0x18 len=4 error=reg-not-allowed\n");
	CHECK(tbmon_run(&plat, "hpm 2 0x16 4", out, sizeof out) == TBMON_E_ARG);
	CHECK(tbmon_run(&plat, "hpm 4 0x1a 4", out, sizeof out) == TBMON_E_ARG);
	CHECK(tbmon_run(&plat, "hpm 2 0x1a 65", out, sizeof out) == TBMON_E_ARG);
	CHECK_STR(out, "tb hpm: port=2 reg=0x1a len=65 error=len-over-64\n");
	CHECK(tbmon_run(&plat, "hpm 2 0x1a 4 9", out, sizeof out) == TBMON_E_ARG);
	CHECK(tbmon_run(&plat, "hpm 2 0x1a 0", out, sizeof out) == TBMON_E_ARG);
	CHECK(tbmon_run(&plat, "hpm 2 zz", out, sizeof out) == TBMON_E_ARG);
	CHECK(tbmon_run(&plat, "hpm 2 26", out, sizeof out) == TBMON_E_ARG); /* a bare number is not a register */
	CHECK(tbmon_run(&plat, "hpm 2 0x11a 4", out, sizeof out) == TBMON_E_ARG);
	CHECK(f.hpm_reads[2] == 0 && f.hpm_reads[3] == 0);
	/* every allow-listed register is reachable on port 2, and a bus error is a line, not a crash */
	{
		static const unsigned regs[] = {0x03, 0x14, 0x1a, 0x24, 0x28, 0x48, 0x49, 0x59, 0x5e, 0x5f};
		char cmd[32];
		for (i = 0; i < 10; i++) {
			snprintf(cmd, sizeof cmd, "hpm 2 0x%02x", regs[i]);
			CHECK(tbmon_run(&plat, cmd, out, sizeof out) == TBMON_PASS);
		}
	}
	f.bad_reg = 0x59;
	CHECK(tbmon_run(&plat, "hpm 2 0x59 4", out, sizeof out) == TBMON_FAIL);
	CHECK_STR(out, "tb hpm: port=2 reg=0x59 len=4 error=bus\n");
	/* tb ps: the H1a list in order, then the reconfig register; a fault stops with a FAIL line */
	setup(&f);
	mem_set(&f, 0x280600290ULL, 0x300);
	mem_set(&f, 0x280620060ULL, 0);
	CHECK(tbmon_run(&plat, "ps", out, sizeof out) == TBMON_PASS);
	CHECK(strstr(out, "tb ps: ATC1_CIO 0x280600290=0x00000300\n") != NULL);
	CHECK(strstr(out, "tb ps: ATC2_PHYMXWRAP 0x288300188=0x00000000\n") != NULL);
	CHECK(strstr(out, "tb ps: CIO_RECONFIG 0x280620060=0x00000000\n") != NULL);
	CHECK(!touched_port1(&f) && f.writes == 0);
	setup(&f);
	f.fault_at = 0x2806002e8ULL;
	CHECK(tbmon_run(&plat, "ps", out, sizeof out) == TBMON_FAIL);
	CHECK(strstr(out, "tb ps: FAIL fault=0x2806002e8\n") != NULL);
}

static int phy_rd_fake(void *c, unsigned port, unsigned row, uint32_t off, uint32_t *v)
{
	(void)c; (void)port;
	if (row == 39) { *v = off == 0 ? 0x1b : 3; return 0; }
	if (row == 2) { *v = off == 0x6c ? 0x48 : 0; return 0; }
	return -1;
}

static void test_dpalt(void)
{
	struct fake f; char o[512];
	/* DP alt: data R0 | R8 | R10 | R15 = 0x8501 -> dp=1 pin=1 hpd=1; PHY down (no hook) */
	setup(&f); plat.phy_rd = 0;
	f.reg[2][0x5f][0] = 0x01; f.reg[2][0x5f][1] = 0x85;
	CHECK(tbmon_run(&plat, "dpalt 2", o, sizeof o) == TBMON_PASS);
	CHECK(strstr(o, "TBV DPALT PASS port=2 status=0x00000000 data=0x00008501 dp=1 sink=0 pin=1 hpd=1 irq=0 cio=0 usb3=0 flip=0 dpsid=000000000000000000 ps_dp=0x000,0x000,0x000,0x000 phy=na lane=na proto=na\n"));
	CHECK(!touched_port1(&f) && f.writes == 0 && f.hpm_reads[3] == 0);
	CHECK(was_read(&f, 0x2883000b8ULL) && was_read(&f, 0x2883000d0ULL));
	/* both ports, PHY up: lane mode and protocol are read */
	setup(&f); plat.phy_rd = phy_rd_fake;
	CHECK(tbmon_run(&plat, "dpalt", o, sizeof o) == TBMON_PASS);
	CHECK(strstr(o, "port=2 ") && strstr(o, "port=3 ") && strstr(o, "phy=up lane=0x00000048 proto=0x00000000\n"));
	CHECK(was_read(&f, 0x2883000d8ULL) && f.hpm_reads[1] == 0);
	plat.phy_rd = 0;
	CHECK(tbmon_run(&plat, "dpalt 1", o, sizeof o) == TBMON_E_PORT1);
	CHECK(tbmon_run(&plat, "dpalt 4", o, sizeof o) == TBMON_E_ARG);
	CHECK(tbmon_run(&plat, "dpalt x", o, sizeof o) == TBMON_E_ARG);
	setup(&f); f.bad_reg = 0x5f;
	CHECK(tbmon_run(&plat, "dpalt 3", o, sizeof o) == TBMON_FAIL && strstr(o, "TBV DPALT FAIL port=3 bus=hpm"));
}

int main(void)
{
	test_pmgr();
	test_hpm();
	test_fwpeek();
	test_run();
	test_raw();
	test_dpalt();
	if (fails) { printf("test_tbmon: %d FAILED\n", fails); return 1; }
	printf("test_tbmon: ok\n");
	return 0;
}
