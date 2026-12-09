/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: tb_pwr_table.c tb_acio_gates.c
/* tb_pwr_table host test: the per-port table of the EL2 TB power service on SYNTHETIC records. The ids, addresses and parent
 * links below are invented for the test (not hardware facts); the names follow the PMGR naming the table checks (ATC<n>_...,
 * AUSS). The d -> clock-gate remap with power-gates >= 4 (d4 -> 0, d -> d + 1) is tb_acio_gates.h's PROVEN rule. */
#include <stdio.h>
#include <string.h>
#include "tb_pwr_table.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

struct rec { uint16_t id; const char *name; uint8_t fl; uint16_t par[4]; uint32_t ps_v; };
#define NREC 32
static struct rec R[NREC];
static unsigned nrec;
static uint64_t fault_pa;

static void addrec(uint16_t id, const char *name, uint8_t fl, uint32_t v, uint16_t p0, uint16_t p1)
{
	R[nrec].id = id; R[nrec].name = name; R[nrec].fl = fl; R[nrec].ps_v = v;
	R[nrec].par[0] = p0; R[nrec].par[1] = p1; R[nrec].par[2] = 0; R[nrec].par[3] = 0;
	nrec++;
}
static struct rec *byid(uint16_t id) { unsigned i; for (i = 0; i < nrec; i++) if (R[i].id == id) return &R[i]; return 0; }
static uint64_t ps_of(uint16_t id) { return 0x280600000ull + 8ull * id; } /* synthetic */

static int s_rec(void *c, uint16_t id, uint64_t *ps, uint8_t *fl, uint16_t par[4])
{
	struct rec *r = byid(id); (void)c;
	if (!r) return -1;
	*ps = ps_of(id); *fl = r->fl; memcpy(par, r->par, sizeof r->par);
	return 0;
}
static int s_name(void *c, uint16_t id, char *buf, unsigned cap)
{
	struct rec *r = byid(id); (void)c;
	if (!r) return -1;
	snprintf(buf, cap, "%s", r->name);
	return 0;
}
static int s_rd(void *c, uint64_t pa, uint32_t *v)
{
	unsigned i; (void)c;
	if (pa == fault_pa) return -1;
	for (i = 0; i < nrec; i++) if (ps_of(R[i].id) == pa) { *v = R[i].ps_v; return 0; }
	return -1;
}
static const struct tbp_src SRC = {0, s_rec, s_name, s_rd};

/* synthetic world: port 2 = ATC1_*, port 3 = ATC2_*, port 1 = ATC0_* */
static uint32_t phy2[3] = {10, 11, 12}, acio2[4] = {24, 20, 21, 22}; /* acio order: [0] = d4 AUSS, [1] d0, [2] d1, [3] d2 */
static uint32_t phy3[3] = {40, 41, 42}, acio3[4] = {54, 50, 51, 52};
static uint32_t p1phy[3] = {1, 2, 3}, p1acio[4] = {5, 6, 7, 8};

static void world(uint32_t auss_v)
{
	nrec = 0; fault_pa = 0;
	addrec(10, "ATC1_USB_AON_V", 0x10, 0, 0, 0);
	addrec(11, "ATC1_COMMON", 0, 0x3ff, 0, 0);
	addrec(12, "ATC1_PHYMXWRAP", 0, 0x3ff, 11, 0);
	addrec(20, "ATC1_CIO", 0, 0x300, 11, 0);
	addrec(21, "ATC1_CIO_PCIE", 0, 0x300, 20, 0);
	addrec(22, "ATC1_CIO_USB", 0, 0x300, 20, 0);
	addrec(23, "AUSS", 0, auss_v, 0, 0);
	addrec(24, "ATC1_CIO_AUSS", 0, 0x300, 20, 23);
	addrec(40, "ATC2_USB_AON_V", 0x10, 0, 0, 0);
	addrec(41, "ATC2_COMMON", 0, 0x3ff, 0, 0);
	addrec(42, "ATC2_PHYMXWRAP", 0, 0x3ff, 41, 0);
	addrec(50, "ATC2_CIO", 0, 0x300, 41, 0);
	addrec(51, "ATC2_CIO_PCIE", 0, 0x300, 50, 0);
	addrec(52, "ATC2_CIO_USB", 0, 0x300, 50, 0);
	addrec(54, "ATC2_CIO_AUSS", 0, 0x300, 50, 0);
	addrec(2, "ATC0_COMMON", 0, 0x3ff, 0, 0);
}

static struct tbp_in IN(unsigned port)
{
	struct tbp_in in;
	memset(&in, 0, sizeof in);
	in.port = port;
	in.phy_g = port == 2 ? phy2 : phy3; in.phy_n = 3;
	in.acio_g = port == 2 ? acio2 : acio3; in.acio_n = 4; in.acio_npower = 4;
	in.p1_g[0] = p1phy; in.p1_n[0] = 3; in.p1_g[1] = p1acio; in.p1_n[1] = 4;
	in.gpio_base = 0x290820000ull; in.gpio_size = 0x400; /* synthetic */
	in.has_lstx = 1; in.lstx_pin = port == 2 ? 0x4f : 0x50;
	in.has_lstx0 = 1; in.lstx0_pin = 0x4e;
	return in;
}

static void t_ok(void)
{
	struct tbp_port t;
	struct tbp_in in = IN(2);
	unsigned i, k;

	world(0x3ff); /* AUSS on at init: was-on, allowed */
	CHECK(tbp_build(&SRC, &in, &t) == TBP_OK);
	CHECK(t.ndev == 8);
	for (i = 0; i < t.ndev; i++)
		for (k = 0; k < t.dev[i].np; k++)
			CHECK(t.dev[i].par[k] < i); /* parents first */
	CHECK(!strcmp(t.dev[t.phy[0]].name, "ATC1_USB_AON_V") && (t.dev[t.phy[0]].flags & TBP_F_NOPS));
	CHECK(!strcmp(t.dev[t.phy[1]].name, "ATC1_COMMON") && (t.dev[t.phy[1]].flags & TBP_F_WASON));
	CHECK(!strcmp(t.dev[t.phy[2]].name, "ATC1_PHYMXWRAP") && (t.dev[t.phy[2]].flags & TBP_F_WASON));
	CHECK(!strcmp(t.dev[t.acio[0]].name, "ATC1_CIO") && !(t.dev[t.acio[0]].flags & TBP_F_WASON));
	CHECK(!strcmp(t.dev[t.acio[1]].name, "ATC1_CIO_PCIE"));
	CHECK(!strcmp(t.dev[t.acio[2]].name, "ATC1_CIO_USB"));
	CHECK(!strcmp(t.dev[t.acio[3]].name, "ATC1_CIO_AUSS") && (t.dev[t.acio[3]].flags & TBP_F_ACIO));
	CHECK(t.dev[t.acio[0]].ps == ps_of(20) && t.dev[t.acio[0]].init_v == 0x300);
	CHECK(t.lstx_pa == 0x290820000ull + 4 * 0x4f);
	/* closure: COMMON and AUSS are parents of ACIO gates; PHYMXWRAP and USB_AON_V are not */
	CHECK(tbp_in_acio_closure(&t, (unsigned)t.phy[1]) && !tbp_in_acio_closure(&t, (unsigned)t.phy[2]) &&
	      !tbp_in_acio_closure(&t, (unsigned)t.phy[0]));
	for (i = 0; i < t.ndev; i++)
		if (!strcmp(t.dev[i].name, "AUSS"))
			CHECK(tbp_in_acio_closure(&t, i) && (t.dev[i].flags & TBP_F_WASON));
}

static void t_foreign_off(void)
{
	struct tbp_port t;
	struct tbp_in in = IN(2);

	unsigned i, nshared;

	/* owner decision 2026-12-06: AUSS off at init (hardware P0) is the one allowed shared parent: accepted and marked shared */
	world(0x300);
	CHECK(tbp_build(&SRC, &in, &t) == TBP_OK);
	for (i = 0, nshared = 0; i < t.ndev; i++)
		if (t.dev[i].flags & TBP_F_SHARED) {
			nshared++;
			CHECK(!strcmp(t.dev[i].name, "AUSS") && !(t.dev[i].flags & TBP_F_WASON) && tbp_in_acio_closure(&t, i));
		}
	CHECK(nshared == 1);
	/* AUSS on at init: was-on and read-only as before, not shared */
	world(0x3ff);
	CHECK(tbp_build(&SRC, &in, &t) == TBP_OK);
	for (i = 0; i < t.ndev; i++)
		CHECK(!(t.dev[i].flags & TBP_F_SHARED));
	/* the allow is by the exact name: any other foreign parent off at init is still refused */
	world(0x300);
	byid(23)->name = "AUSS0";
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_FOREIGN && !strcmp(t.why_dev, "AUSS0"));
	CHECK(!strcmp(tbp_why_name(t.why), "foreign-off"));
	world(0x300);
	byid(23)->name = "XAUSS";
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_FOREIGN && !strcmp(t.why_dev, "XAUSS"));
	world(0x3ff);
	addrec(30, "SIO_X", 0, 0x300, 0, 0); /* a second foreign parent, off */
	byid(21)->par[1] = 30;
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_FOREIGN && !strcmp(t.why_dev, "SIO_X"));
	world(0x300);
	addrec(30, "SIO_X", 0, 0x300, 0, 0); /* AUSS allowed, the other one still refused */
	byid(21)->par[1] = 30;
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_FOREIGN && !strcmp(t.why_dev, "SIO_X"));
	/* an off foreign parent of AUSS is refused (AUSS's own parents get no allow) */
	world(0x300);
	addrec(31, "SIO_Y", 0, 0x300, 0, 0);
	byid(23)->par[0] = 31;
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_FOREIGN && !strcmp(t.why_dev, "SIO_Y"));
	/* AUSS outside the ACIO closure (a parent of PHYMXWRAP only, which the engine never writes): no allow */
	world(0x300);
	byid(24)->par[1] = 0;
	byid(12)->par[1] = 23;
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_FOREIGN && !strcmp(t.why_dev, "AUSS"));
	/* AUSS moving at init: refused as any writable word */
	world(0x30f);
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_MOVING && !strcmp(t.why_dev, "AUSS"));
}

static void t_per_port(void)
{
	struct tbp_port t2, t3;
	struct tbp_in in2 = IN(2), in3 = IN(3);

	world(0x3ff);
	byid(50)->par[1] = 2; /* port 3's CIO has a port-1 parent */
	CHECK(tbp_build(&SRC, &in3, &t3) == TBP_W_PORT1 && !strcmp(t3.why_dev, "ATC0_COMMON"));
	CHECK(tbp_build(&SRC, &in2, &t2) == TBP_OK); /* port 2 untouched by port 3's refusal */
	byid(50)->par[1] = 0;
	CHECK(tbp_build(&SRC, &in3, &t3) == TBP_OK && t3.lstx_pa == 0x290820000ull + 4 * 0x50);
	/* a port-1 gate id in the closure (by id, whatever its name) */
	addrec(5, "XYZ", 0, 0x3ff, 0, 0);
	byid(21)->par[1] = 5;
	CHECK(tbp_build(&SRC, &in2, &t2) == TBP_W_PORT1 && !strcmp(t2.why_dev, "XYZ"));
}

static void t_usb_aon(void)
{
	struct tbp_port t;
	struct tbp_in in = IN(2);

	world(0x3ff);
	addrec(13, "ATC1_USB_AON", 0, 0x300, 0, 0);
	byid(20)->par[1] = 13;
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_USBAON && !strcmp(t.why_dev, "ATC1_USB_AON"));
	byid(13)->ps_v = 0x3ff; /* on at init: fine */
	CHECK(tbp_build(&SRC, &in, &t) == TBP_OK);
}

static void t_map_name(void)
{
	struct tbp_port t;
	struct tbp_in in = IN(2);
	uint32_t bad[4] = {24, 21, 20, 22};

	world(0x3ff);
	in.acio_npower = 3;
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_MAP);
	in = IN(2);
	in.acio_g = bad; /* d0 picks CIO_PCIE */
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_NAME && !strcmp(t.why_dev, "ATC1_CIO_PCIE"));
	in = IN(2);
	in.phy_n = 2;
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_MAP);
	in = IN(2);
	bad[0] = 0x10000018u; bad[1] = 20; bad[2] = 21; bad[3] = 22; /* d4 gate with a die field */
	in.acio_g = bad;
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_MAP);
	in = IN(2);
	in.port = 1;
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_ARG);
	in.port = 4;
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_ARG);
}

static void t_lstx(void)
{
	struct tbp_port t;
	struct tbp_in in = IN(2);

	world(0x3ff);
	in.lstx_pin = 0x100; /* & 0xff = 0: inside */
	CHECK(tbp_build(&SRC, &in, &t) == TBP_OK && t.lstx_pa == 0x290820000ull);
	in.gpio_size = 4 * 0x4f; /* pin word just outside */
	in.lstx_pin = 0x4f;
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_LSTX);
	in.gpio_size = 4 * 0x4f + 4; /* just inside */
	CHECK(tbp_build(&SRC, &in, &t) == TBP_OK);
	in.lstx0_pin = 0x14f; /* the same pin word as acio0's */
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_LSTX);
	in = IN(2);
	in.has_lstx = 0;
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_LSTX);
	in = IN(2);
	in.has_lstx0 = 0;
	in.lstx_pin = 0x4e;
	CHECK(tbp_build(&SRC, &in, &t) == TBP_OK);
}

static void t_errors(void)
{
	struct tbp_port t;
	struct tbp_in in = IN(2);
	unsigned i;

	world(0x3ff);
	fault_pa = ps_of(21);
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_PSREAD);
	world(0x3ff);
	byid(21)->par[0] = 99; /* missing record */
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_REC);
	world(0x3ff);
	for (i = 0; i < 8; i++) /* a parent chain of 8 */
		addrec((uint16_t)(100 + i), "ATC1_X", 0, 0x3ff, i ? (uint16_t)(100 + i - 1) : 0, 0);
	byid(23)->par[0] = 107;
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_DEPTH);
	world(0x3ff);
	byid(11)->par[0] = 20; /* cycle COMMON <- CIO <- COMMON */
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_DEPTH);
	world(0x3ff);
	for (i = 0; i < 10; i++) /* 10 extra on parents: 18 > 16 */
		addrec((uint16_t)(200 + i), "ATC1_Y", 0, 0x3ff, 0, 0);
	byid(21)->par[1] = 200; byid(22)->par[1] = 201; byid(24)->par[2] = 202; byid(12)->par[1] = 203;
	byid(23)->par[0] = 204; byid(23)->par[1] = 205; byid(20)->par[1] = 206; byid(200)->par[0] = 207;
	byid(201)->par[0] = 208; byid(202)->par[0] = 209;
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_FULL);
	CHECK(tbp_build(0, &in, &t) == TBP_W_ARG);
	CHECK(!strcmp(tbp_why_name(99), "?"));
}

/* review fixes 2026-12-06: EL2 takes only closure words at 0x00 at init */
static void t_acio_on_and_moving(void)
{
	struct tbp_port t;
	struct tbp_in in = IN(2);

	world(0x3ff);
	byid(21)->ps_v = 0x3ff; /* CIO_PCIE already on: EL2 did not raise it */
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_ACIO_ON && !strcmp(t.why_dev, "ATC1_CIO_PCIE"));
	CHECK(!strcmp(tbp_why_name(TBP_W_ACIO_ON), "acio-on"));
	world(0x3ff);
	byid(22)->ps_v = 0x30f; /* TARGET f, ACTUAL 0: someone is raising it */
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_MOVING && !strcmp(t.why_dev, "ATC1_CIO_USB"));
	CHECK(!strcmp(tbp_why_name(TBP_W_MOVING), "ps-moving"));
	world(0x3ff);
	byid(20)->ps_v = 0x344; /* an intermediate level */
	CHECK(tbp_build(&SRC, &in, &t) == TBP_W_MOVING && !strcmp(t.why_dev, "ATC1_CIO"));
	world(0x3ff);
	byid(12)->ps_v = 0x30f; /* PHYMXWRAP (a PHY gate, outside the closure here) moving: not EL2's word, no refusal */
	CHECK(tbp_build(&SRC, &in, &t) == TBP_OK);
	world(0x3ff);
	byid(20)->ps_v = 0x10000300u; /* bit 28 with the low byte 0x00: at 0x00, accepted */
	CHECK(tbp_build(&SRC, &in, &t) == TBP_OK);
}

int main(void)
{
	t_ok();
	t_foreign_off();
	t_acio_on_and_moving();
	t_per_port();
	t_usb_aon();
	t_map_name();
	t_lstx();
	t_errors();
	if (fails)
		printf("test_tb_pwr_table: %d failures\n", fails);
	else
		printf("test_tb_pwr_table: ok\n");
	return fails != 0;
}
