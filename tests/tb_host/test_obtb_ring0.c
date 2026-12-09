/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_ring0: ring-0 start writes, page layout, reply decode (the reply bytes of hardware run tb5-deep-8..10) and the DART
 * identity entries, all against the values the monitor wrote in the passing runs. */
// TB_SOURCES: tb_nhi_layout.c obcm_pkt.c
// TB_TESTSRC: ../../win/usb/obtb/core/obtb_ring0.c
#include <stdio.h>
#include <string.h>
#include "../../win/usb/obtb/core/obtb_ring0.h"
#include "obcm_pkt.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static uint8_t page[OBTB_R0_PAGE];

static uint32_t le(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void be(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static void plan(void)
{
	struct obtb_reg_write w[16], s;
	unsigned n, i;
	const uint64_t iova = 0x10012344000ULL;

	CHECK(obtb_ring0_tx_ctrl() == 0xC0000000u);
	CHECK(obtb_ring0_rx_ctrl() == 0xC0000000u);
	CHECK(obtb_ring0_start_plan(iova, w, 12) == 0);
	n = obtb_ring0_start_plan(iova, w, 16);
	CHECK(n == 13);
	CHECK(w[0].off == 0x80000 && w[0].val == 0x12344100u); /* RX desc base, low */
	CHECK(w[1].off == 0x80004 && w[1].val == 0x100u);
	CHECK(w[2].off == 0x80008 && w[2].val == 0);
	CHECK(w[3].off == 0x8000c && w[3].val == (8u | (256u << 16)));
	CHECK(w[4].off == 0x80014 && w[4].val == 0xffffffffu); /* PDF masks */
	CHECK(w[5].off == 0x80010 && w[5].val == 0xC0000000u); /* RX ctrl: ENABLE | raw */
	CHECK(w[6].off == 0x80008 && w[6].val == OBTB_R0_NRX);
	CHECK(w[7].off == 0x10000 && w[7].val == 0x12344000u); /* TX after RX */
	CHECK(w[8].off == 0x10004 && w[8].val == 0x100u);
	CHECK(w[9].off == 0x10008 && w[9].val == 0);
	CHECK(w[10].off == 0x1000c && w[10].val == 8u);
	CHECK(w[11].off == 0x10014 && w[11].val == 2u); /* shared buffer of ring 0 */
	CHECK(w[12].off == 0x10010 && w[12].val == 0xC0000000u);
	s = obtb_ring0_send();
	CHECK(s.off == 0x10008 && s.val == 0x00010000u);
	n = obtb_ring0_clear_plan(w, 16);
	CHECK(n == 6);
	for (i = 0; i < n; i++)
		CHECK(w[i].val == 0);
	CHECK(w[0].off == 0x10000 && w[2].off == 0x1000c && w[3].off == 0x80000 && w[5].off == 0x8000c);
	CHECK(obtb_ring0_clear_plan(w, 5) == 0);
}

static void build_and_decode(void)
{
	const uint64_t iova = 0x10012344000ULL;
	struct obcm_hdr h;
	uint16_t vid = 0, did = 0;
	unsigned len = 0, i;
	int n;
	/* reply of tb5-deep-8..10: 16 bytes printed as big-endian words, then the CRC (len 20) */
	static const uint32_t hw[4] = {0x80000000u, 0x00000000u, 0x04382000u, 0x201205acu};

	memset(page, 0, sizeof page);
	n = obtb_ring0_build(page, iova);
	CHECK(n == 16);
	CHECK(obcm_decode_read_req(page + OBTB_R0_TXB, (size_t)n, &h) == 0);
	CHECK(h.route == 0 && h.space == OBCM_SPACE_ROUTER && h.offset == 0 && h.ndw == 1);
	CHECK(le(page + OBTB_R0_TXD) == 0x12344200u && le(page + OBTB_R0_TXD + 4) == 0x100u);
	CHECK(le(page + OBTB_R0_TXD + 8) == 0x00c11010u); /* 16 | EOF 1 | SOF 1 | POSTED | INTERRUPT */
	for (i = 0; i < OBTB_R0_NRX; i++) {
		CHECK(le(page + OBTB_R0_RXD + 16 * i) == 0x12344400u + 256u * i);
		CHECK(le(page + OBTB_R0_RXD + 16 * i + 8) == 0x00c00000u);
	}
	CHECK(!obtb_ring0_rx_done(0x00c00000u, &len));
	CHECK(obtb_ring0_rx_done(0x00e00014u, &len) && len == 20);
	CHECK(obtb_ring0_rx_done(0x00e00fffu, &len) && len == OBTB_R0_FRAME);
	CHECK(obtb_ring0_tx_done(0x00010001u) && !obtb_ring0_tx_done(0x00010000u));
	for (i = 0; i < 4; i++)
		be(page + OBTB_R0_RXB + 4 * i, hw[i]);
	be(page + OBTB_R0_RXB + 16, obcm_crc32c(page + OBTB_R0_RXB, 16));
	CHECK(obtb_ring0_decode(page, 20, &vid, &did) == 0);
	CHECK(vid == 0x05ac && did == 0x2012);
	page[OBTB_R0_RXB + 15] ^= 1;
	CHECK(obtb_ring0_decode(page, 20, &vid, &did) == OBCM_ERR_CRC);
}

static void dart(void)
{
	static uint64_t t0[2048], t1[2048], t2[2048];
	const uint64_t iova = 0x10012344000ULL, l1 = 0x10000008000ULL, l2 = 0x1000000c000ULL;

	CHECK(obtb_dart_ttbr(0x10000004000ULL) == (uint32_t)(((0x10000004000ULL >> 14) << 2) | 1));
	CHECK(obtb_dart_table_pte(l1) == (((l1 >> 4) & 0x3ffffffc00ULL) | 1));
	CHECK(obtb_dart_leaf_pte(iova) == ((0xfffULL << 40) | ((iova >> 4) & 0x3ffffffc00ULL) | 1));
	CHECK(obtb_dart_index(iova, 0) == ((iova >> 36) & 0x7ff) && obtb_dart_index(iova, 1) == ((iova >> 25) & 0x7ff) && obtb_dart_index(iova, 2) == ((iova >> 14) & 0x7ff));
	CHECK(obtb_dart_ok(iova, 0x10000004000ULL, l1, l2));
	CHECK(!obtb_dart_ok(0x812344000ULL, 0x10000004000ULL, l1, l2));   /* below 1 TiB */
	CHECK(!obtb_dart_ok(0x40000000000ULL, 0x10000004000ULL, l1, l2)); /* 4 TiB */
	CHECK(!obtb_dart_ok(iova + 0x1000, 0x10000004000ULL, l1, l2));    /* not 16 KiB aligned */
	CHECK(!obtb_dart_ok(iova, 0x100000000000ULL, l1, l2));             /* table at 16 TiB */
	obtb_dart_fill(t0, t1, t2, l1, l2, iova);
	CHECK(t0[obtb_dart_index(iova, 0)] == obtb_dart_table_pte(l1));
	CHECK(t1[obtb_dart_index(iova, 1)] == obtb_dart_table_pte(l2));
	CHECK(t2[obtb_dart_index(iova, 2)] == obtb_dart_leaf_pte(iova));
}

int main(void)
{
	plan();
	build_and_decode();
	dart();
	if (!fails)
		printf("test_obtb_ring0: ok\n");
	return fails != 0;
}
