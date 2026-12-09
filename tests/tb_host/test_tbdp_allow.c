/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: tbdp_allow_t6050.c tbsvc_allow.c tbsvc_allow_t6050.c
/* Host test of the DP video allow-list (tbdp_allow_t6050.c, plan tb5-dp v2 section 2 + amendment 2026-12-06). Every row is typed again
 * here by hand from the plan's tables, not read from the table under test. */
#include <stdio.h>
#include <string.h>
#include "tbdp_allow.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
#define CHECKEQ(a, b) do { long long a_ = (a), b_ = (b); if (a_ != b_) { printf("FAIL line %d: %s = %lld, want %lld\n", __LINE__, #a, a_, b_); fails++; } } while (0)

#define R TBSVC_ACC_R
#define W TBSVC_ACC_W
#define ALL 0xffffu

struct row { uint64_t base, size; int r_ok, w_ok; uint16_t pre_r, pre_w; };
#define ATC TBSVC_PRE_ATC_PS
#define TUN TBSVC_PRE_TUNNEL
#define DX TBSVC_PRE_DISPX0
#define RUN TBSVC_PRE_DCPX0_RUN

/* plan 2.2 rows 1-38: base, size, R allowed, W allowed (after the 2.4 subs), pre r / w */
static const struct row rows[] = {
	{0x280600200, 4, 1, 0, 0, 0}, {0x280600268, 4, 1, 0, 0, 0}, {0x280600270, 4, 1, 0, 0, 0}, {0x280600278, 4, 1, 0, 0, 0},
	{0x280600230, 4, 1, 0, 0, 0}, {0x2806002d0, 4, 1, 0, 0, 0}, {0x2806002d8, 4, 1, 0, 0, 0}, {0x2806002e0, 4, 1, 0, 0, 0},
	{0x2883000b8, 4, 1, 0, 0, 0}, {0x2883000c0, 4, 1, 0, 0, 0}, {0x2883000c8, 4, 1, 0, 0, 0}, {0x2883000d0, 4, 1, 0, 0, 0},
	{0x280000058, 4, 1, 1, ATC, ATC | TUN},
	{0x28000005c, 0xc, 1, 0, ATC, 0},
	{0x2ab200014, 8, 1, 1, ATC, ATC | TUN},
	{0x2ab20001c, 4, 1, 0, ATC, 0},
	{0x2a9e50004, 0xc, 1, 1, TUN, TUN}, /* dpin0 0x04..0x0f writable; 0x00 and 0x10 below */
	{0x2ab24c000, 0x40, 1, 1, ATC, ATC | TUN}, /* dpxbar ctl without 0x40 */
	{0x2ab24c044, 0xc, 1, 1, ATC, ATC | TUN},
	{0x2ab24c800, 0x30, 1, 0, ATC, 0},
	{0x2b2e00044, 4, 1, 0, DX, 0},
	{0x2b2e08110, 8, 1, 0, DX | RUN, 0},
	{0x2b2e08800, 0x10, 0, 1, 0, DX | RUN},
	{0x2b2e08830, 0x10, 1, 0, DX | RUN, 0},
	{0x2b2340004, 8, 1, 0, DX, 0},
	{0x2b2340080, 4, 1, 1, DX, DX},
	{0x2b2340200, 0xc, 1, 0, DX, 0},
	{0x2b2340c00, 4, 1, 0, DX, 0},
	{0x2b234105c, 4, 1, 0, DX, 0},
	{0x2b234145c, 4, 1, 0, DX, 0},
	{0x2b23485c0, 0x40, 1, 0, DX, 0},
	{0x2b2300000, 0x10, 1, 0, DX, 0}, /* E1 2026-12-08: the whole ID / version / parameter block +0x0..+0xc, read only */
	{0x2b2300080, 4, 1, 1, DX, DX},
	{0x2b2300098, 4, 1, 1, DX, DX}, /* W3 range flush 2026-12-08: TLB_START */
	{0x2b23000a0, 4, 1, 1, DX, DX}, /* TLB_END */
	{0x2b2300200, 0xc, 1, 0, DX, 0},
	{0x2b2300c00, 4, 1, 0, DX, 0},
	{0x2b2301000, 4, 1, 0, DX, 0},
	{0x2b2301400, 4, 1, 0, DX, 0},
	{0x2b2308000, 0x40, 1, 0, DX, 0},
	{0x2b2120000, 0x20, 1, 0, DX, 0},
	/* 2026-12-08 owner decision: the dart8110 error registers of both DARTs, read only (ERROR / ERROR_MASK, ERROR_ADDR lo / hi, stream words) */
	{0x2b2340100, 8, 1, 0, DX, 0}, {0x2b2340170, 8, 1, 0, DX, 0}, {0x2b23401c0, 0x20, 1, 0, DX, 0},
	{0x2b2300100, 8, 1, 0, DX, 0}, {0x2b2300170, 8, 1, 0, DX, 0}, {0x2b23001c0, 0x20, 1, 0, DX, 0},
	/* E1 (2026-12-08, read only): dart-dispext0 exception bitmap +0x4000 (0x40 bytes) and the SID 16 error block +0x8400 (16 words) */
	{0x2b2304000, 0x40, 1, 0, DX, 0}, {0x2b2308400, 0x40, 1, 0, DX, 0},
};

/* plan 2.3 D1-D6 */
static const uint64_t deny[][2] = {
	{0x280000048, 0x10}, {0x280600208, 4}, {0x280600280, 0x10}, {0x280600338, 0x18}, {0x288300148, 0x18}, {0x288300098, 0x20},
};

static uint16_t st[TBSVC_NPORTS + 1];

static int chk(uint64_t pa, uint64_t len, unsigned acc)
{
	return tbdp_access_check(st, pa, len, acc, NULL);
}

int main(void)
{
	unsigned i, n_sub_w = 0, n_sub_r = 0;

	/* the counts of the plan: 38 allow + 6 port-1 deny rows, 35 subs (31 + 1 + 2 + 1); plus 6 read-only DART error rows and their 6 subs (2026-12-08) */
	CHECKEQ(tbdp_tabs.nwin, 54);
	CHECKEQ(tbdp_tabs.nsub, 43);
	CHECKEQ(tbdp_tabs.nhpm, 0);
	for (i = 0; i < tbdp_tabs.nsub; i++) {
		if (tbdp_sub_tab[i].acc == W)
			n_sub_w++;
		if (tbdp_sub_tab[i].acc == R)
			n_sub_r++;
		CHECKEQ(tbdp_sub_tab[i].port, 2);
	}
	CHECKEQ(n_sub_w, 42);
	CHECKEQ(n_sub_r, 1);
	for (i = 0; i < tbdp_tabs.nwin; i++) {
		const struct tbsvc_win *w = &tbdp_win_tab[i];

		CHECK((w->port == 2 && w->owner == TBSVC_OWN_EL2) || (w->port == 1 && w->owner == TBSVC_OWN_DENY));
	}

	/* every row, every 4-byte word in it, with all state bits; then with each needed bit missing */
	for (i = 0; i < sizeof rows / sizeof rows[0]; i++) {
		const struct row *r = &rows[i];
		uint64_t a;

		st[2] = ALL;
		for (a = r->base; a < r->base + r->size; a += 4) {
			int rr = chk(a, 4, R), rw = chk(a, 4, W);

			if (r->r_ok != (rr == TBSVC_OK) || r->w_ok != (rw == TBSVC_OK)) {
				printf("FAIL row %u addr 0x%llx: r=%d w=%d\n", i, (unsigned long long)a, rr, rw);
				fails++;
			}
			if (!r->r_ok)
				CHECKEQ(rr, TBSVC_E_DENIED);
			if (!r->w_ok)
				CHECKEQ(rw, TBSVC_E_DENIED);
		}
		if (r->r_ok && r->pre_r) {
			st[2] = (uint16_t)(ALL & ~r->pre_r);
			CHECKEQ(chk(r->base, 4, R), TBSVC_E_PRECOND);
		}
		if (r->w_ok && r->pre_w) {
			unsigned b;

			for (b = 0; b < 16; b++) {
				if (!(r->pre_w & (1u << b)))
					continue;
				st[2] = (uint16_t)(ALL & ~(1u << b));
				CHECKEQ(chk(r->base, 4, W), TBSVC_E_PRECOND);
			}
		}
		st[2] = 0; /* a port-3 state does not count for a port-2 row */
		st[3] = ALL;
		if (r->r_ok && r->pre_r)
			CHECKEQ(chk(r->base, 4, R), TBSVC_E_PRECOND);
		st[3] = 0;
	}
	st[2] = ALL;

	/* write-protected words named by the plan */
	CHECKEQ(chk(0x2a9e50000, 4, W), TBSVC_E_DENIED); /* dpin HPD */
	CHECKEQ(chk(0x2a9e50010, 4, W), TBSVC_E_DENIED); /* dpin ack */
	CHECKEQ(chk(0x2a9e50000, 4, R), TBSVC_OK);
	CHECKEQ(chk(0x2a9e50010, 4, R), TBSVC_OK);
	CHECKEQ(chk(0x2ab24c040, 4, W), TBSVC_E_DENIED); /* dpxbar MUX1 */
	CHECKEQ(chk(0x2ab24c040, 4, R), TBSVC_OK);
	CHECKEQ(chk(0x2ab24c044, 4, W), TBSVC_OK); /* MUX0, connect */
	CHECKEQ(chk(0x2b2e00044, 4, W), TBSVC_E_DENIED); /* CPU_CONTROL */
	CHECKEQ(chk(0x2b2e08800, 8, R), TBSVC_E_DENIED);
	CHECKEQ(chk(0x2b2e08800, 8, W), TBSVC_OK);
	CHECKEQ(chk(0x2b2e08808, 8, W), TBSVC_OK);
	CHECKEQ(chk(0x2b2e08830, 8, R), TBSVC_OK);
	CHECKEQ(chk(0x2b2e08838, 8, R), TBSVC_OK);

	/* every DART TCR / TTBR / enable / PROTECT write refused; the other SIDs and the second windows have no row */
	CHECKEQ(chk(0x2b234105c, 4, W), TBSVC_E_DENIED);
	CHECKEQ(chk(0x2b234145c, 4, W), TBSVC_E_DENIED);
	CHECKEQ(chk(0x2b2340c00, 4, W), TBSVC_E_DENIED);
	CHECKEQ(chk(0x2b2340200, 4, W), TBSVC_E_DENIED);
	CHECKEQ(chk(0x2b2301000, 4, W), TBSVC_E_DENIED);
	CHECKEQ(chk(0x2b2301400, 4, W), TBSVC_E_DENIED);
	CHECKEQ(chk(0x2b2300c00, 4, W), TBSVC_E_DENIED);
	CHECKEQ(chk(0x2b2300200, 4, W), TBSVC_E_DENIED);
	/* the DART error registers: read only; every word writes refused, the neighbours have no row, no range reaches out */
	{
		static const uint64_t eb[] = {0x2b2340000, 0x2b2300000};
		unsigned k;

		for (k = 0; k < 2; k++) {
			CHECKEQ(chk(eb[k] + 0x100, 8, R), TBSVC_OK); /* ERROR, ERROR_MASK */
			CHECKEQ(chk(eb[k] + 0x170, 8, R), TBSVC_OK); /* ERROR_ADDR lo / hi */
			CHECKEQ(chk(eb[k] + 0x1c0, 0x20, R), TBSVC_OK);
			CHECKEQ(chk(eb[k] + 0x100, 4, W), TBSVC_E_DENIED);
			CHECKEQ(chk(eb[k] + 0x104, 4, W), TBSVC_E_DENIED);
			CHECKEQ(chk(eb[k] + 0x170, 4, W), TBSVC_E_DENIED);
			CHECKEQ(chk(eb[k] + 0x174, 4, W), TBSVC_E_DENIED);
			CHECKEQ(chk(eb[k] + 0x1c0, 4, W), TBSVC_E_DENIED);
			CHECKEQ(chk(eb[k] + 0x1dc, 4, W), TBSVC_E_DENIED);
			CHECKEQ(chk(eb[k] + 0x108, 4, R), TBSVC_E_NOWINDOW);
			CHECKEQ(chk(eb[k] + 0x178, 4, R), TBSVC_E_NOWINDOW);
			CHECKEQ(chk(eb[k] + 0x1e0, 4, R), TBSVC_E_NOWINDOW);
			CHECKEQ(chk(eb[k] + 0x16c, 4, R), TBSVC_E_NOWINDOW);
			CHECKEQ(chk(eb[k] + 0x1bc, 4, R), TBSVC_E_NOWINDOW);
			CHECKEQ(chk(eb[k] + 0x210, 4, R), TBSVC_E_NOWINDOW); /* DIAG_LOCK is not asked for */
			CHECKEQ(chk(eb[k] + 0x104, 8, R), TBSVC_E_NOWINDOW); /* ERROR_MASK into the gap */
			CHECKEQ(chk(eb[k] + 0x1dc, 8, R), TBSVC_E_NOWINDOW); /* last stream word into the next */
		}
	}
	/* W3 range flush: +0x98 / +0xa0 of dart-dispext0 are 32-bit read/write words; neighbours, wider accesses and dart-dcpext0 have no row */
	CHECKEQ(chk(0x2b2300098, 4, W), TBSVC_OK);
	CHECKEQ(chk(0x2b23000a0, 4, W), TBSVC_OK);
	CHECKEQ(chk(0x2b2300098, 4, R), TBSVC_OK);
	CHECKEQ(chk(0x2b23000a0, 4, R), TBSVC_OK);
	CHECKEQ(chk(0x2b2300090, 4, W), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x2b230009c, 4, W), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x2b23000a4, 4, W), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x2b23000a8, 4, W), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x2b2300098, 8, W), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x2b2340098, 4, W), TBSVC_E_NOWINDOW);
	/* E1: the read-only rows of dart-dispext0 (+0x0..+0xc, bitmap +0x4000, SID 16 block +0x8400): reads pass, every write is refused, neighbours have no row */
	CHECKEQ(chk(0x2b2300000, 0x10, R), TBSVC_OK);
	CHECKEQ(chk(0x2b2300000, 4, W), TBSVC_E_DENIED);
	CHECKEQ(chk(0x2b230000c, 4, W), TBSVC_E_DENIED);
	CHECKEQ(chk(0x2b2300010, 4, R), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x2b2300000, 0x14, R), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x2b2304000, 0x40, R), TBSVC_OK);
	CHECKEQ(chk(0x2b2304000, 4, W), TBSVC_E_DENIED);
	CHECKEQ(chk(0x2b230403c, 4, W), TBSVC_E_DENIED);
	CHECKEQ(chk(0x2b2303ffc, 4, R), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x2b2304040, 4, R), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x2b2304000, 0x44, R), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x2b2308400, 0x40, R), TBSVC_OK);
	CHECKEQ(chk(0x2b2308400, 4, W), TBSVC_E_DENIED);
	CHECKEQ(chk(0x2b230843c, 4, W), TBSVC_E_DENIED);
	CHECKEQ(chk(0x2b23083fc, 4, R), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x2b2308440, 4, R), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x2b2308040, 4, R), TBSVC_E_NOWINDOW); /* between SID 0 and SID 16 */
	CHECKEQ(chk(0x2b2341060, 4, R), TBSVC_E_NOWINDOW); /* TCR24 */
	CHECKEQ(chk(0x2b2341460, 4, W), TBSVC_E_NOWINDOW); /* TTBR24 */
	CHECKEQ(chk(0x2b2314000, 4, R), TBSVC_E_NOWINDOW); /* dart-dispext0 second window */
	CHECKEQ(chk(0x2803f0000, 4, R), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x2b2850000, 4, R), TBSVC_E_NOWINDOW); /* dcpext0 reg[1] */
	CHECKEQ(chk(0x2b2e00048, 4, R), TBSVC_E_NOWINDOW); /* ASC beside CPU_CONTROL */
	/* ClkGenSOC ATC2 / ATC3 and past ATC1 */
	CHECKEQ(chk(0x280000068, 4, R), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x280000068, 4, W), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x280000078, 4, W), TBSVC_E_NOWINDOW);
	/* PS writes of the gates and of GLOBAL_AUX_HPD_0's neighbourhood: refused */
	CHECKEQ(chk(0x2883000b8, 4, W), TBSVC_E_DENIED);
	CHECKEQ(chk(0x280600200, 4, W), TBSVC_E_DENIED);
	/* CFG_BLK below +0x14 (the PHY driver's) and the clock words above +0x1f: no row */
	CHECKEQ(chk(0x2ab200010, 4, W), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x2ab200020, 4, R), TBSVC_E_NOWINDOW);

	/* row-crossing ranges */
	CHECKEQ(chk(0x2ab200018, 8, R), TBSVC_E_NOWINDOW); /* dpclk_ctl into dpclk_sta */
	CHECKEQ(chk(0x2b2e08118, 8, R), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x2ab24c04c, 8, R), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x280000054, 8, R), TBSVC_E_PORT1); /* touches D1 */

	/* port-1 rows D1-D6, every word and a range reaching into each from outside */
	for (i = 0; i < sizeof deny / sizeof deny[0]; i++) {
		uint64_t a;

		for (a = deny[i][0]; a < deny[i][0] + deny[i][1]; a += 4) {
			CHECKEQ(chk(a, 4, R), TBSVC_E_PORT1);
			CHECKEQ(chk(a, 4, W), TBSVC_E_PORT1);
		}
		CHECKEQ(chk(deny[i][0] - 4, 8, R), TBSVC_E_PORT1);
		CHECKEQ(chk(deny[i][0] + deny[i][1] - 4, 8, R), TBSVC_E_PORT1);
	}
	/* step 1: a default-table port-1 row this table does not list (acio-cpu0, apciec0) */
	CHECKEQ(chk(0x2a1108000, 4, R), TBSVC_E_PORT1);
	CHECKEQ(chk(0x2a4068000, 4, W), TBSVC_E_PORT1);
	/* and a default-table port-2 guest row is not an allow here */
	CHECKEQ(chk(0x2a9108000, 4, R), TBSVC_E_NOWINDOW);
	CHECKEQ(chk(0x2a9e50000, 0, R), TBSVC_E_INVAL);

	/* mailbox before DCPX0_RUN */
	st[2] = TBSVC_PRE_DISPX0;
	CHECKEQ(chk(0x2b2e08110, 4, R), TBSVC_E_PRECOND);
	CHECKEQ(chk(0x2b2e08800, 8, W), TBSVC_E_PRECOND);
	CHECKEQ(chk(0x2b2e00044, 4, R), TBSVC_OK);
	st[2] = 0;
	CHECKEQ(chk(0x2b2e00044, 4, R), TBSVC_E_PRECOND);
	CHECKEQ(chk(0x280600278, 4, R), TBSVC_OK); /* the gate words need nothing */

	/* the DISPX0 rule: H0 values pass (CPU ACTUAL 4 = auto-PM idle), off / transitional values do not */
	CHECK(tbdp_dispx0_ok(0xff, 0xff, 0x1404024f));
	CHECK(tbdp_dispx0_ok(0xff, 0xff, 0xff));
	CHECK(tbdp_dispx0_ok(0x123456ff, 0x0000fff0, 0x40));
	CHECK(!tbdp_dispx0_ok(0xff, 0xff, 0x0f));
	CHECK(!tbdp_dispx0_ok(0xff, 0xff, 0x3f));
	CHECK(!tbdp_dispx0_ok(0xff, 0xff, 0x5f));
	CHECK(!tbdp_dispx0_ok(0x0f, 0xff, 0xff));
	CHECK(!tbdp_dispx0_ok(0xff, 0x4f, 0xff)); /* 4 is accepted for CPU only */
	CHECK(!tbdp_dispx0_ok(0x4f, 0xff, 0xff));

	if (fails)
		printf("test_tbdp_allow: %d failures\n", fails);
	return fails != 0;
}
