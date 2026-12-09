/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: dcpx_allow_t6050.c tbsvc_allow.c tbsvc_allow_t6050.c
/* Host test of the allow-list of the EL2 dcpext sessions (dcpx_allow_t6050.c, OB_DCPX=1). The block bases of the four instances are typed
 * here from the ADT reg[0] of dcpextN / dart-dcpextN / dart-dispextN (H0 ioreg dump) and the offsets from the rows of the monitor's
 * table; none is read from the table under test. */
#include <stdio.h>
#include <string.h>
#include "dcpx_allow.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
#define CHECKEQ(a, b) do { long long a_ = (a), b_ = (b); if (a_ != b_) { printf("FAIL line %d: %s = %lld, want %lld\n", __LINE__, #a, a_, b_); fails++; } } while (0)

#define R TBSVC_ACC_R
#define W TBSVC_ACC_W

static const uint64_t asc[4] = {0x2b2e00000ULL, 0x392e00000ULL, 0x302e00000ULL, 0x306e00000ULL};
static const uint64_t dcp[4] = {0x2b2340000ULL, 0x392340000ULL, 0x302340000ULL, 0x306340000ULL};
static const uint64_t dsp[4] = {0x2b2300000ULL, 0x392300000ULL, 0x302300000ULL, 0x306300000ULL};
static const uint64_t ps_sys[4] = {0x280600200ULL, 0x280600230ULL, 0x280600220ULL, 0x280600228ULL};
static const uint64_t ps_fe[4] = {0x280600268ULL, 0x2806002d0ULL, 0x2806002a0ULL, 0x2806002b8ULL};

struct row { uint64_t off, size; int r_ok, w_ok; };
/* offsets inside the ASC block, the dart-dcpext block (SIDs 23 + 24) and the dart-dispext block (SIDs 0 and 16) */
static const struct row asc_rows[] = {{0x44, 4, 1, 0}, {0x8110, 8, 1, 0}, {0x8800, 0x10, 0, 1}, {0x8830, 0x10, 1, 0}};
static const struct row dcp_rows[] = {{0x4, 8, 1, 0}, {0x80, 4, 1, 1}, {0x200, 0xc, 1, 0}, {0xc00, 4, 1, 0},
				      {0x105c, 8, 1, 0}, {0x145c, 8, 1, 0}, {0x85c0, 0x40, 1, 0},
				      {0x100, 8, 1, 0}, {0x170, 8, 1, 0}, {0x1c0, 0x20, 1, 0}}; /* the last three: dart8110 error registers, read only (2026-12-08) */
static const struct row dsp_rows[] = {{0x0, 0x10, 1, 0}, /* E1 2026-12-08: +0x0..+0xc, read only (was +0x4, 8) */ {0x80, 4, 1, 1}, {0x98, 4, 1, 1}, {0xa0, 4, 1, 1}, /* W3 range flush 2026-12-08: TLB_START / TLB_END */ {0x200, 0xc, 1, 0}, {0xc00, 4, 1, 0},
				      {0x1000, 4, 1, 0}, {0x1040, 4, 1, 0}, {0x1400, 4, 1, 0}, {0x1440, 4, 1, 0}, {0x8000, 0x40, 1, 0},
				      {0x100, 8, 1, 0}, {0x170, 8, 1, 0}, {0x1c0, 0x20, 1, 0},
				      {0x4000, 0x40, 1, 0}, {0x8400, 0x40, 1, 0}}; /* E1 2026-12-08, read only: exception bitmap, SID 16 error block */

static int chk(uint64_t pa, uint64_t len, unsigned acc)
{
	return dcpx_access_check(pa, len, acc, NULL);
}

static void block(uint64_t base, const struct row *rows, unsigned n, unsigned inst, const char *what)
{
	unsigned i;

	for (i = 0; i < n; i++) {
		uint64_t a;

		for (a = base + rows[i].off; a < base + rows[i].off + rows[i].size; a += 4) {
			int rr = chk(a, 4, R), rw = chk(a, 4, W);

			if (rows[i].r_ok != (rr == TBSVC_OK) || rows[i].w_ok != (rw == TBSVC_OK)) {
				printf("FAIL dcpext%u %s row %u addr 0x%llx: r=%d w=%d\n", inst, what, i, (unsigned long long)a, rr, rw);
				fails++;
			}
			if (!rows[i].r_ok)
				CHECKEQ(rr, TBSVC_E_DENIED);
			if (!rows[i].w_ok)
				CHECKEQ(rw, TBSVC_E_DENIED);
		}
		/* the word before and after a row is no row (unless it is the next row: only checked where the table leaves a gap) */
		CHECKEQ(chk(base + rows[i].off, rows[i].size + 0x1000000, R) != TBSVC_OK, 1);
	}
}

int main(void)
{
	unsigned n, i;
	uint64_t a;

	/* 4 instances x (4 ASC + 7 + 9) rows + 8 PS words; the subs: every row but the three that are written (a2i_send, two TLB commands) has a write sub, a2i_send a read sub */
	CHECKEQ(dcpx_tabs.nwin, 128); /* 88 + 4 instances x 2 DARTs x 3 error-register rows + 4 x 2 E1 rows + 4 x 2 range-flush rows (dart-dispext only) */
	CHECKEQ(dcpx_tabs.nsub, 4 * (17 + 1 + 6 + 2) + 8);
	CHECKEQ(dcpx_tabs.nhpm, 0);
	for (i = 0; i < dcpx_tabs.nwin; i++)
		CHECK(dcpx_win_tab[i].owner == TBSVC_OWN_EL2 && dcpx_win_tab[i].pre_r == 0 && dcpx_win_tab[i].pre_w == 0);

	for (n = 0; n < 4; n++) {
		const struct dcpx_allow_inst *in = dcpx_allow_inst(n);

		CHECK(in != NULL);
		CHECKEQ(in->asc, asc[n]);
		CHECKEQ(in->dart_dcp, dcp[n]);
		CHECKEQ(in->dart_disp, dsp[n]);
		CHECKEQ(in->ps_sys, ps_sys[n]);
		CHECKEQ(in->ps_fe, ps_fe[n]);
		CHECKEQ(chk(in->ps_sys, 4, R), TBSVC_OK);
		CHECKEQ(chk(in->ps_fe, 4, R), TBSVC_OK);
		CHECK(dcpx_allow_adt_ok(n, asc[n], dcp[n], dsp[n]));
		/* an ADT that says otherwise refuses the session: each base alone wrong, a base of another instance, zero */
		CHECK(!dcpx_allow_adt_ok(n, asc[n] + 0x4000, dcp[n], dsp[n]));
		CHECK(!dcpx_allow_adt_ok(n, asc[n], dcp[n] + 0x4000, dsp[n]));
		CHECK(!dcpx_allow_adt_ok(n, asc[n], dcp[n], dsp[n] + 0x4000));
		CHECK(!dcpx_allow_adt_ok(n, asc[(n + 1) % 4], dcp[n], dsp[n]));
		CHECK(!dcpx_allow_adt_ok(n, 0, 0, 0));
		block(asc[n], asc_rows, sizeof asc_rows / sizeof asc_rows[0], n, "asc");
		block(dcp[n], dcp_rows, sizeof dcp_rows / sizeof dcp_rows[0], n, "dart-dcp");
		block(dsp[n], dsp_rows, sizeof dsp_rows / sizeof dsp_rows[0], n, "dart-disp");

		/* what has no row: CPU_CONTROL writes, the second DART windows, reg[1] of the ASC, other SIDs, the ASC beside the rows */
		CHECKEQ(chk(asc[n] + 0x44, 4, W), TBSVC_E_DENIED);
		CHECKEQ(chk(asc[n] + 0x48, 4, R), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(asc[n] + 0x8118, 8, R), TBSVC_E_NOWINDOW);          /* beside mbox_ctl */
		CHECKEQ(chk(asc[n] + 0x8810, 8, W), TBSVC_E_NOWINDOW);          /* past a2i_send */
		CHECKEQ(chk(asc[n] + 0x8800, 8, R), TBSVC_E_DENIED);            /* the send register is never read */
		CHECKEQ(chk(asc[n] + 0x8838, 8, W), TBSVC_E_DENIED);            /* the receive register is never written */
		CHECKEQ(chk(dcp[n] + 0x1064, 4, R), TBSVC_E_NOWINDOW);          /* TCR25 */
		CHECKEQ(chk(dcp[n] + 0x1464, 4, R), TBSVC_E_NOWINDOW);          /* TTBR25 */
		CHECKEQ(chk(dcp[n] + 0x1058, 4, R), TBSVC_E_NOWINDOW);          /* TCR22 */
		CHECKEQ(chk(dcp[n] + 0x4000, 4, R), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dsp[n] + 0x1004, 4, R), TBSVC_E_NOWINDOW);          /* TCR1 */
		CHECKEQ(chk(dsp[n] + 0x14000, 4, R), TBSVC_E_NOWINDOW);         /* second window */
		/* every DART TCR / TTBR / enable / PROTECT write refused */
		CHECKEQ(chk(dcp[n] + 0x105c, 4, W), TBSVC_E_DENIED);
		CHECKEQ(chk(dcp[n] + 0x1460, 4, W), TBSVC_E_DENIED);
		CHECKEQ(chk(dcp[n] + 0xc00, 4, W), TBSVC_E_DENIED);
		CHECKEQ(chk(dcp[n] + 0x200, 4, W), TBSVC_E_DENIED);
		CHECKEQ(chk(dsp[n] + 0x1000, 4, W), TBSVC_E_DENIED);
		CHECKEQ(chk(dsp[n] + 0x1400, 4, W), TBSVC_E_DENIED);
		CHECKEQ(chk(dsp[n] + 0x1040, 4, W), TBSVC_E_DENIED);   /* SID 16 TCR: read only */
		CHECKEQ(chk(dsp[n] + 0x1440, 4, W), TBSVC_E_DENIED);   /* SID 16 TTBR: read only */
		CHECKEQ(chk(dsp[n] + 0x1040, 4, R), TBSVC_OK);
		CHECKEQ(chk(dsp[n] + 0x1440, 4, R), TBSVC_OK);
		CHECKEQ(chk(dsp[n] + 0x1044, 4, R), TBSVC_E_NOWINDOW); /* SID 17: no row */
		CHECKEQ(chk(dsp[n] + 0x1444, 4, R), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dsp[n] + 0xc00, 4, W), TBSVC_E_DENIED);
		CHECKEQ(chk(dsp[n] + 0x200, 4, W), TBSVC_E_DENIED);
		/* W3 range flush: TLB_START +0x98 and TLB_END +0xa0 of dart-dispext, one 32-bit word each; neighbours and wider accesses have no row; dart-dcpext has none */
		CHECKEQ(chk(dsp[n] + 0x98, 4, W), TBSVC_OK);
		CHECKEQ(chk(dsp[n] + 0xa0, 4, W), TBSVC_OK);
		CHECKEQ(chk(dsp[n] + 0x98, 4, R), TBSVC_OK);
		CHECKEQ(chk(dsp[n] + 0xa0, 4, R), TBSVC_OK);
		CHECKEQ(chk(dsp[n] + 0x90, 4, W), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dsp[n] + 0x9c, 4, W), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dsp[n] + 0xa4, 4, W), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dsp[n] + 0xa8, 4, W), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dsp[n] + 0x98, 8, W), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dsp[n] + 0x98, 0x10, W), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dcp[n] + 0x98, 4, W), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dcp[n] + 0xa0, 4, W), TBSVC_E_NOWINDOW);
		/* E1: +0x0..+0xc, the exception bitmap and the SID 16 block are read only; their neighbours have no row */
		CHECKEQ(chk(dsp[n] + 0x0, 0x10, R), TBSVC_OK);
		CHECKEQ(chk(dsp[n] + 0x0, 4, W), TBSVC_E_DENIED);
		CHECKEQ(chk(dsp[n] + 0xc, 4, W), TBSVC_E_DENIED);
		CHECKEQ(chk(dsp[n] + 0x10, 4, R), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dsp[n] + 0x4000, 0x40, R), TBSVC_OK);
		CHECKEQ(chk(dsp[n] + 0x4000, 4, W), TBSVC_E_DENIED);
		CHECKEQ(chk(dsp[n] + 0x403c, 4, W), TBSVC_E_DENIED);
		CHECKEQ(chk(dsp[n] + 0x3ffc, 4, R), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dsp[n] + 0x4040, 4, R), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dsp[n] + 0x8400, 0x40, R), TBSVC_OK);
		CHECKEQ(chk(dsp[n] + 0x8400, 4, W), TBSVC_E_DENIED);
		CHECKEQ(chk(dsp[n] + 0x843c, 4, W), TBSVC_E_DENIED);
		CHECKEQ(chk(dsp[n] + 0x83fc, 4, R), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dsp[n] + 0x8440, 4, R), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dsp[n] + 0x8040, 4, R), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dsp[n] + 0x80, 4, R), TBSVC_OK); /* TLB_CMD read-back (a row since W3) */
		/* the TLB command is the only DART write */
		CHECKEQ(chk(dcp[n] + 0x80, 4, W), TBSVC_OK);
		CHECKEQ(chk(dsp[n] + 0x80, 4, W), TBSVC_OK);
		/* row-crossing ranges */
		CHECKEQ(chk(asc[n] + 0x8110, 0x10, R), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dcp[n] + 0x1058, 8, R), TBSVC_E_NOWINDOW);
		CHECKEQ(chk(dcp[n] + 0x1460, 8, R), TBSVC_E_NOWINDOW);
		/* one instance's block is no other's */
		CHECKEQ(chk(asc[n] + 0x1000000, 4, R), TBSVC_E_NOWINDOW);
	}
	CHECK(dcpx_allow_inst(4) == NULL);
	CHECK(!dcpx_allow_adt_ok(4, asc[0], dcp[0], dsp[0]));

	/* the PS words of DISPEXT0..3 (SYS, FE): read only, typed from the W0 table */
	{
		static const uint64_t ps[8] = {0x280600200ULL, 0x280600268ULL, 0x280600230ULL, 0x2806002d0ULL, 0x280600220ULL, 0x2806002a0ULL, 0x280600228ULL, 0x2806002b8ULL};

		for (i = 0; i < 8; i++) {
			CHECKEQ(chk(ps[i], 4, R), TBSVC_OK);
			CHECKEQ(chk(ps[i], 4, W), TBSVC_E_DENIED);
			CHECKEQ(chk(ps[i] + 4, 4, R), TBSVC_E_NOWINDOW);
			CHECKEQ(chk(ps[i] - 4, 4, R), TBSVC_E_NOWINDOW);
		}
		CHECKEQ(chk(0x280600270ULL, 4, R), TBSVC_E_NOWINDOW); /* ADMA word: not read */
		CHECKEQ(chk(0x280600278ULL, 4, R), TBSVC_E_NOWINDOW); /* CPU word */
	}
	/* no row of this table outside the four instances' blocks and the PS words, and no PMGR / power / AIC / clock word */
	for (i = 0; i < dcpx_tabs.nwin; i++) {
		const struct tbsvc_win *w = &dcpx_win_tab[i];
		unsigned in_blk = 0;

		for (n = 0; n < 4; n++)
			in_blk |= (w->base >= asc[n] && w->base + w->size <= asc[n] + 0x10000) || (w->base >= dcp[n] && w->base + w->size <= dcp[n] + 0x10000) ||
				  (w->base >= dsp[n] && w->base + w->size <= dsp[n] + 0x10000);
		CHECK(in_blk || (w->base >= 0x280600200ULL && w->base + w->size <= 0x2806002dcULL));
	}
	CHECKEQ(chk(0x280600208ULL, 4, W), TBSVC_E_NOWINDOW);  /* a PMGR word beside the PS rows */
	CHECKEQ(chk(0x2b2120000ULL, 4, R), TBSVC_E_NOWINDOW);  /* dispext0 dptx_cio_wrap */
	CHECKEQ(chk(0x280000058ULL, 4, W), TBSVC_E_NOWINDOW);  /* ClkGenSOC */
	CHECKEQ(chk(0x2a9e50000ULL, 4, R), TBSVC_E_NOWINDOW);  /* atc1-dpin0 */
	CHECKEQ(chk(0x2ab24c044ULL, 4, W), TBSVC_E_NOWINDOW);  /* dpxbar */
	/* the default table's port-1 hard deny is checked first: acio-cpu0 and apciec0 stay E_PORT1 */
	CHECKEQ(chk(0x2a4068000ULL, 4, W), TBSVC_E_PORT1);
	CHECKEQ(chk(0x2a1108000ULL, 4, W), TBSVC_E_PORT1);
	/* malformed */
	CHECKEQ(chk(asc[0] + 0x44, 0, R), TBSVC_E_INVAL);
	CHECKEQ(chk(~0ULL - 1, 8, R), TBSVC_E_INVAL);
	CHECKEQ(dcpx_access_check(asc[0] + 0x44, 4, 0, NULL), TBSVC_E_INVAL);
	/* the sweep: no word of dcpext0..3's 64 KiB neighbourhoods that is neither a row nor refused */
	for (n = 0; n < 4; n++)
		for (a = asc[n]; a < asc[n] + 0x10000; a += 4) {
			int ok = chk(a, 4, R) == TBSVC_OK || chk(a, 4, W) == TBSVC_OK;
			int row = 0;
			unsigned k;

			for (k = 0; k < sizeof asc_rows / sizeof asc_rows[0]; k++)
				row |= a >= asc[n] + asc_rows[k].off && a < asc[n] + asc_rows[k].off + asc_rows[k].size;
			CHECKEQ(ok, row);
		}

	if (fails) {
		printf("test_dcpx_allow: %d FAILED\n", fails);
		return 1;
	}
	printf("test_dcpx_allow: ok (120 rows)\n");
	return 0;
}
