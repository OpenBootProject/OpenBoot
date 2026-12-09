/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obatc_rows: the "atc-phy-rows" _DSD buffer into PHY row addresses. */
// TB_SOURCES:
// TB_TESTSRC: ../../win/usb/obatc/core/obatc_rows.c
#include <stdio.h>
#include <string.h>
#include "../../win/usb/obatc/core/obatc_rows.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static void put64(uint8_t *p, uint64_t v) { int i; for (i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }

int main(void)
{
	uint8_t b[44 * 16];
	uint64_t pa[44];
	uint32_t len[44];
	unsigned i;

	for (i = 0; i < 44; i++) {
		put64(b + 16 * i, 0x2aaa90000ULL + 0x10000ULL * i);
		put64(b + 16 * i + 8, 0x4000);
	}
	CHECK(obatc_rows_parse(b, sizeof b, 44, pa, len, 44) == 0);
	CHECK(pa[0] == 0x2aaa90000ULL && len[0] == 0x4000 && pa[39] == 0x2aaa90000ULL + 0x270000ULL);
	CHECK(obatc_rows_parse(b, sizeof b, 45, pa, len, 44) == -1000); /* more than max */
	CHECK(obatc_rows_parse(b, sizeof b - 1, 44, pa, len, 44) == -1000); /* buffer short */
	CHECK(obatc_rows_parse(b, sizeof b, 0, pa, len, 44) == -1000);
	CHECK(obatc_rows_parse(NULL, 0, 1, pa, len, 44) == -1000);
	put64(b + 16 * 5 + 8, 0);
	CHECK(obatc_rows_parse(b, sizeof b, 44, pa, len, 44) == -6); /* zero length */
	put64(b + 16 * 5 + 8, 0x100000000ULL);
	CHECK(obatc_rows_parse(b, sizeof b, 44, pa, len, 44) == -6); /* over 4 GiB */
	put64(b + 16 * 5 + 8, 0x4000);
	put64(b + 16 * 7, 0xfffffffffffff000ULL);
	CHECK(obatc_rows_parse(b, sizeof b, 44, pa, len, 44) == -8); /* wraps */
	put64(b + 16 * 7, 0);
	CHECK(obatc_rows_parse(b, sizeof b, 44, pa, len, 44) == -8); /* address 0 */
	if (!fails)
		printf("test_obatc_rows: ok\n");
	return fails != 0;
}
