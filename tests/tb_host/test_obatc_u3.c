/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES:
// TB_TESTSRC: ../../win/usb/obatc/core/obatc_u3.c
/* test_obatc_u3: the PIPE mux sequence of obatc_u3 against a fake register file: write order (overrides, lock, clock off, mode, clock,
 * overrides off, lock release, ready), the lock handshake only with AON bit 0, 0x22 -> 0x21 ending, NON_SELECTED_OVERRIDE (+0x20) and
 * the xHCI row never written (PORTSC is never written), a ready timeout and a missing lock ack are reported, every wait is bounded. */
#include <stdio.h>
#include <string.h>
#include "../../win/usb/obatc/core/obatc_u3.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static uint32_t reg[OBATC_U3_NROWS][0x1000 / 4];
static uint64_t clk;
static struct { unsigned row; uint32_t off, v; } wl[64];
static unsigned nw;
static int ack_follows, ready_after_mux, ready_set;

static uint32_t rd(void *c, unsigned row, uint32_t off)
{
	(void)c;
	if (row == OBATC_U3_ROW_PIPE && off == OBATC_U3_PH_ACK && ack_follows)
		return (reg[row][OBATC_U3_PH_LOCK / 4] & 1u);
	if (row == OBATC_U3_ROW_CFG && off == OBATC_U3_CFG_STATUS && ready_after_mux && (reg[OBATC_U3_ROW_PIPE][OBATC_U3_PH_MUX / 4] & 0x73u) == 0x21u)
		return reg[row][off / 4] | OBATC_U3_READY;
	return reg[row][off / 4];
}

static void wr(void *c, unsigned row, uint32_t off, uint32_t v)
{
	(void)c;
	if (nw < 64) {
		wl[nw].row = row;
		wl[nw].off = off;
		wl[nw].v = v;
		nw++;
	}
	reg[row][off / 4] = v;
}

static uint64_t now(void *c) { (void)c; return clk; }
static void pause_us(void *c, uint32_t us) { (void)c; clk += us; }

static const struct obatc_u3_io io = {NULL, rd, wr, now, pause_us};

static void reset(uint32_t aon)
{
	memset(reg, 0, sizeof reg);
	nw = 0;
	clk = 0;
	ack_follows = ready_after_mux = 1;
	ready_set = 0;
	reg[OBATC_U3_ROW_PIPE][OBATC_U3_PH_MUX / 4] = 0x22;
	reg[OBATC_U3_ROW_PIPE][OBATC_U3_PH_VAL / 4] = 0x16;
	reg[OBATC_U3_ROW_PIPE][OBATC_U3_PH_AON / 4] = aon;
	reg[OBATC_U3_ROW_PIPE][OBATC_U3_PH_NS / 4] = 0x9332;
	reg[OBATC_U3_ROW_XHCI][0] = 0x01000040; /* CAPLENGTH 0x40 */
}

static int never_written(unsigned row, uint32_t off, int whole_row)
{
	unsigned i;

	for (i = 0; i < nw; i++)
		if (wl[i].row == row && (whole_row || wl[i].off == off))
			return 0;
	return 1;
}

int main(void)
{
	struct obatc_u3_res r;
	uint32_t ps = 0;
	unsigned i, mux_writes = 0, lock_set = 0, lock_clr = 0, first_mux = 99;

	/* tunnel mux with the controller running (AON bit 0) */
	reset(1);
	CHECK(obatc_u3_mux(&io, OBATC_U3_MUX_TUNNEL, 1, &r) == 0);
	CHECK(r.mux_before == 0x22 && r.mux_after == 0x21 && r.ready && r.locked && (r.ack & 1));
	CHECK(reg[OBATC_U3_ROW_PIPE][OBATC_U3_PH_MUX / 4] == 0x21);
	CHECK(reg[OBATC_U3_ROW_PIPE][OBATC_U3_PH_VAL / 4] == 0x10);
	CHECK(never_written(OBATC_U3_ROW_PIPE, OBATC_U3_PH_NS, 0));
	CHECK(never_written(OBATC_U3_ROW_XHCI, 0, 1));
	CHECK(never_written(OBATC_U3_ROW_CFG, 0, 1));
	for (i = 0; i < nw; i++) {
		if (wl[i].off == OBATC_U3_PH_LOCK)
			{ if (wl[i].v & 1)
				lock_set++;
			else
				lock_clr++;
		}
		if (wl[i].off == OBATC_U3_PH_MUX) {
			if (first_mux == 99)
				first_mux = i;
			mux_writes++;
		}
	}
	CHECK(lock_set == 1 && lock_clr == 1 && mux_writes == 3);
	/* the lock request comes before the first mux write; the first mux write turns the clock field off (value 0x02) */
	CHECK(first_mux > 0 && wl[first_mux].v == 0x02);
	for (i = 0; i < first_mux; i++)
		CHECK(wl[i].off != OBATC_U3_PH_MUX);
	CHECK(wl[first_mux + 1].v == 0x01 && wl[first_mux + 2].v == 0x21);

	/* controller not running (AON bit 0 clear): no lock handshake */
	reset(0);
	CHECK(obatc_u3_mux(&io, OBATC_U3_MUX_TUNNEL, 1, &r) == 0 && !r.locked);
	CHECK(never_written(OBATC_U3_ROW_PIPE, OBATC_U3_PH_LOCK, 0));

	/* ready never comes: -1 after the 100 ms ceiling, everything was written */
	reset(1);
	ready_after_mux = 0;
	CHECK(obatc_u3_mux(&io, OBATC_U3_MUX_TUNNEL, 1, &r) == -1 && !r.ready);
	CHECK(clk >= OBATC_U3_READY_US && clk < OBATC_U3_READY_US + 20000);
	CHECK(reg[OBATC_U3_ROW_PIPE][OBATC_U3_PH_MUX / 4] == 0x21);

	/* no lock ack: the sequence continues, -2 is reported within the ceiling */
	reset(1);
	ack_follows = 0;
	CHECK(obatc_u3_mux(&io, OBATC_U3_MUX_TUNNEL, 1, &r) == -2 && r.ready);
	CHECK(reg[OBATC_U3_ROW_PIPE][OBATC_U3_PH_MUX / 4] == 0x21);

	/* mux back: the saved value, no ready wait */
	reset(1);
	reg[OBATC_U3_ROW_PIPE][OBATC_U3_PH_MUX / 4] = 0x21;
	ready_after_mux = 0;
	CHECK(obatc_u3_mux(&io, 0x22, 0, &r) == 0 && r.mux_after == 0x22);

	/* PORTSC: read only, CCS wait bounded */
	reset(1);
	reg[OBATC_U3_ROW_XHCI][(0x40 + OBATC_U3_PORTSC_OFF) / 4] = 0x21603;
	CHECK(obatc_u3_wait_ccs(&io, 2000000, &ps) == 1 && ps == 0x21603);
	reg[OBATC_U3_ROW_XHCI][(0x40 + OBATC_U3_PORTSC_OFF) / 4] = 0x2a0;
	CHECK(obatc_u3_wait_ccs(&io, 5000, &ps) == 0 && ps == 0x2a0 && clk >= 5000 && clk < 8000);
	CHECK(never_written(OBATC_U3_ROW_XHCI, 0, 1));

	if (fails) {
		printf("test_obatc_u3: %d failure(s)\n", fails);
		return 1;
	}
	printf("test_obatc_u3: ok\n");
	return 0;
}
