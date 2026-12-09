/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_dsd: buffer and integer properties out of a _DSD evaluation result, V1 and V2 argument headers. */
// TB_SOURCES:
// TB_TESTSRC: ../../win/usb/obtb/core/obtb_dsd.c
#include <stdio.h>
#include <string.h>
#include "../../win/usb/obtb/core/obtb_dsd.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static uint8_t b[768];
static unsigned n, hdr;

static void w16(unsigned at, unsigned v) { b[at] = (uint8_t)v; b[at + 1] = (uint8_t)(v >> 8); }
static void w32(unsigned at, uint32_t v) { w16(at, v & 0xffff); w16(at + 2, v >> 16); }

/* one argument: type, payload; returns its offset */
static unsigned arg(unsigned type, const void *data, unsigned len)
{
	unsigned at = n, pad = len < 4 ? 4 : len;

	w16(at, type);
	if (hdr == 8) { w16(at + 2, 0); w32(at + 4, len); } else w16(at + 2, len);
	if (data)
		memcpy(b + at + hdr, data, len);
	n = at + hdr + pad;
	return at;
}

static void close_pkg(unsigned at)
{
	unsigned len = n - at - hdr;

	if (hdr == 8) w32(at + 4, len); else w16(at + 2, len);
}

static void build(unsigned h)
{
	static const uint8_t uuid[16] = {0x14, 0xd8, 0xff, 0xda};
	static const uint8_t rows[32] = {0x00, 0x00, 0xa9, 0xaa, 0x02, 0, 0, 0, 0x00, 0x40};
	uint32_t four = 4, pm[3] = {1, 0x100101, 0xe0102};
	unsigned outer, p1, p2, p3, pv, i;

	memset(b, 0, sizeof b);
	hdr = h;
	n = 12;
	arg(2, uuid, 16);
	outer = arg(3, NULL, 0);
	n = outer + hdr;
	p1 = arg(3, NULL, 0); n = p1 + hdr;
	arg(1, "port-number", 12);
	arg(0, &four, 4);
	close_pkg(p1);
	p2 = arg(3, NULL, 0); n = p2 + hdr;
	arg(1, "atc-phy-rows", 13);
	arg(2, rows, 32);
	close_pkg(p2);
	p3 = arg(3, NULL, 0); n = p3 + hdr; /* "portmap": a package of integers */
	arg(1, "portmap", 8);
	pv = arg(3, NULL, 0); n = pv + hdr;
	for (i = 0; i < 3; i++)
		arg(0, &pm[i], 4);
	close_pkg(pv);
	close_pkg(p3);
	close_pkg(outer);
	w32(0, h == 8 ? OBTB_ACPI_OUT_SIG_V2 : OBTB_ACPI_OUT_SIG);
	w32(4, n);
	w32(8, 2);
}

static void one(unsigned h)
{
	const uint8_t *p = NULL;
	uint32_t len = 0;
	uint64_t v = 0;
	uint32_t pv[4] = {0};
	unsigned k = 0;

	build(h);
	CHECK(obtb_dsd_ints(b, n, "portmap", pv, 4, &k) == 0 && k == 3 && pv[0] == 1 && pv[1] == 0x100101 && pv[2] == 0xe0102);
	CHECK(obtb_dsd_ints(b, n, "portmap", pv, 2, &k) == -1);      /* more elements than room */
	CHECK(obtb_dsd_ints(b, n, "port-number", pv, 4, &k) == -1);  /* an integer, not a package */
	CHECK(obtb_dsd_ints(b, n, "atc-phy-rows", pv, 4, &k) == -1); /* a buffer */
	CHECK(obtb_dsd_int(b, n, "port-number", &v) == 0 && v == 4);
	CHECK(obtb_dsd_buf(b, n, "atc-phy-rows", &p, &len) == 0 && len == 32 && p[2] == 0xa9 && p[9] == 0x40);
	CHECK(obtb_dsd_buf(b, n, "port-number", &p, &len) == -1); /* an integer, not a buffer */
	CHECK(obtb_dsd_int(b, n, "atc-phy-rows", &v) == -1);
	CHECK(obtb_dsd_buf(b, n, "missing", &p, &len) == -1);
	CHECK(obtb_dsd_buf(b, n, "atc-phy-row", &p, &len) == -1); /* prefix is not a match */
	CHECK(obtb_dsd_buf(b, n - 8, "atc-phy-rows", &p, &len) == -1); /* truncated */
	w32(0, 0x12345678u);
	CHECK(obtb_dsd_int(b, n, "port-number", &v) == -1);
	CHECK(obtb_dsd_int(b, 8, "port-number", &v) == -1);
}

int main(void)
{
	one(4);
	one(8);
	if (!fails)
		printf("test_obtb_dsd: ok\n");
	return fails != 0;
}
