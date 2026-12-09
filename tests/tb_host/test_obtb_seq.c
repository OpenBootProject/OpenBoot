/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_seq: bring-up order, failure latch, teardown set; tunable records; firmware-ready test; port guard. */
// TB_SOURCES:
// TB_TESTSRC: ../../win/usb/obtb/core/obtb_seq.c
#include <stdio.h>
#include <string.h>
#include "../../win/usb/obtb/core/obtb_seq.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static void seq(void)
{
	struct obtb_seq s;
	int st[8], i;
	unsigned n;
	/* LSTX after READ: the proven H5 run had none, the proven H7 run set it after H5 PASS (the macOS position is INFERRED, unused) */
	/* PHYUP after DOMAINS and ENUM after LSTX: the order of the monitor run tb5-w9f-6 (tb h3k, h4a, phyup, m3fast, ring0, lstx, enum) */
	static const int order[] = {OBTB_STEP_PHY, OBTB_STEP_DOMAINS, OBTB_STEP_PHYUP, OBTB_STEP_EDGE, OBTB_STEP_RTKIT, OBTB_STEP_M3CTRL,
				    OBTB_STEP_FWREADY, OBTB_STEP_TUNABLES, OBTB_STEP_DART, OBTB_STEP_RING0, OBTB_STEP_READ, OBTB_STEP_LSTX,
				    OBTB_STEP_ENUM};

	/* the table: port 1 present and disabled by policy, ports 2 and 3 with the PCIe services of their own roots; roots apciec0/1/2 */
	CHECK(obtb_port_lookup(1) && !obtb_port_lookup(1)->enabled && obtb_port_lookup(1)->root == 0);
	CHECK(obtb_port_lookup(2) && obtb_port_lookup(2)->enabled && obtb_port_lookup(2)->pcie && obtb_port_lookup(2)->root == 1);
	CHECK(obtb_port_lookup(3) && obtb_port_lookup(3)->enabled && obtb_port_lookup(3)->pcie && obtb_port_lookup(3)->root == 2);
	CHECK(!obtb_port_lookup(1)->pcie);
	CHECK(!obtb_port_lookup(0) && !obtb_port_lookup(4));
	CHECK(!obtb_port_ok(1) && obtb_port_ok(2) && obtb_port_ok(3) && !obtb_port_ok(0) && !obtb_port_ok(4));
	/* the port mask: default 2 and 3; /DOBTB_PORTS=0x4 (the P2a build) refuses port 3; port 1 never, whatever the mask */
	CHECK(OBTB_PORTS == 0xcu);
	CHECK(obtb_port_ok_mask(2, 0x4) && !obtb_port_ok_mask(3, 0x4) && !obtb_port_ok_mask(1, 0x4));
	CHECK(!obtb_port_ok_mask(2, 0x8) && obtb_port_ok_mask(3, 0x8));
	CHECK(!obtb_port_ok_mask(1, 0xffffffffu) && !obtb_port_ok_mask(0, 0xffffffffu) && !obtb_port_ok_mask(4, 0xffffffffu));
	CHECK(!obtb_port_ok_mask(2, 0) && !obtb_port_ok_mask(3, 0));
	CHECK(obtb_port_ok_mask(2, OBTB_PORTS) && obtb_port_ok_mask(3, OBTB_PORTS));
	obtb_seq_init(&s);
	CHECK(obtb_seq_teardown(&s, st, 8) == 0);
	for (i = 0; i < 13; i++) {
		CHECK(obtb_seq_next(&s) == order[i]);
		obtb_seq_result(&s, 0);
	}
	CHECK(obtb_seq_next(&s) == OBTB_STEP_UP && s.fail_step == -1);
	CHECK(obtb_seq_result(&s, -5) == OBTB_STEP_UP); /* nothing after up */
	n = obtb_seq_teardown(&s, st, 8);
	CHECK(n == 4 && st[0] == OBTB_STEP_RING0 && st[1] == OBTB_STEP_DART && st[2] == OBTB_STEP_DOMAINS && st[3] == OBTB_STEP_PHY);

	obtb_seq_init(&s);
	obtb_seq_result(&s, 0); /* phy */
	obtb_seq_result(&s, 0); /* domains */
	obtb_seq_result(&s, 0); /* phyup */
	CHECK(obtb_seq_result(&s, -7) == OBTB_STEP_FAILED);
	CHECK(s.fail_step == OBTB_STEP_EDGE && s.fail_code == -7);
	CHECK(obtb_seq_result(&s, 0) == OBTB_STEP_FAILED); /* latched */
	n = obtb_seq_teardown(&s, st, 8);
	CHECK(n == 2 && st[0] == OBTB_STEP_DOMAINS && st[1] == OBTB_STEP_PHY);

	obtb_seq_init(&s);
	for (i = 0; i < 9; i++)
		obtb_seq_result(&s, 0); /* through DART */
	CHECK(obtb_seq_next(&s) == OBTB_STEP_RING0);
	obtb_seq_result(&s, -1);   /* ring0 failed half way: its registers are undone too */
	n = obtb_seq_teardown(&s, st, 8);
	CHECK(n == 4 && st[0] == OBTB_STEP_RING0 && st[1] == OBTB_STEP_DART);
	CHECK(obtb_seq_teardown(&s, st, 1) == 1 && st[0] == OBTB_STEP_RING0);

	obtb_seq_init(&s);
	obtb_seq_result(&s, -2); /* phy failed: obatc undoes its own half state, nothing here */
	CHECK(obtb_seq_teardown(&s, st, 8) == 0);
	CHECK(strcmp(obtb_seq_name(OBTB_STEP_RTKIT), "rtkit") == 0 && strcmp(obtb_seq_name(99), "?") == 0);
	CHECK(strcmp(obtb_seq_name(OBTB_STEP_LSTX), "lstx") == 0 && strcmp(obtb_seq_name(OBTB_STEP_FWREADY), "fwready") == 0);

	/* domains failed (E_TIMEOUT / PENDING past the deadline: EL2 keeps the ACIO request, part of the closure may be on):
	 * RELEASE_PORT is owed, then the PHY */
	obtb_seq_init(&s);
	obtb_seq_result(&s, 0); /* phy */
	CHECK(obtb_seq_result(&s, -8) == OBTB_STEP_FAILED && s.fail_step == OBTB_STEP_DOMAINS);
	n = obtb_seq_teardown(&s, st, 8);
	CHECK(n == 2 && st[0] == OBTB_STEP_DOMAINS && st[1] == OBTB_STEP_PHY);

	/* LSTX failed after READ: rings and DART streams come down, then the release (hold, then ACIO off, which also covers LSTX), then the
	 * PHY; nothing of RTKit is undone here */
	obtb_seq_init(&s);
	for (i = 0; i < 11; i++)
		obtb_seq_result(&s, 0); /* through READ */
	CHECK(obtb_seq_next(&s) == OBTB_STEP_LSTX && !((s.done >> OBTB_STEP_LSTX) & 1u));
	obtb_seq_result(&s, -9);
	CHECK(s.fail_step == OBTB_STEP_LSTX);
	n = obtb_seq_teardown(&s, st, 8);
	CHECK(n == 4 && st[0] == OBTB_STEP_RING0 && st[1] == OBTB_STEP_DART && st[2] == OBTB_STEP_DOMAINS && st[3] == OBTB_STEP_PHY);
	/* no step before READ depends on LSTX: every step up to READ runs with the LSTX bit clear */
	obtb_seq_init(&s);
	while (obtb_seq_next(&s) != OBTB_STEP_LSTX) {
		CHECK(obtb_seq_next(&s) < OBTB_STEP_UP && !((s.done >> OBTB_STEP_LSTX) & 1u));
		obtb_seq_result(&s, 0);
	}
	CHECK((s.done >> OBTB_STEP_READ) & 1u);
	/* PHYUP failed: the PHY close (part B) covers it, and the domains are released */
	obtb_seq_init(&s);
	obtb_seq_result(&s, 0);
	obtb_seq_result(&s, 0);
	CHECK(obtb_seq_next(&s) == OBTB_STEP_PHYUP);
	CHECK(obtb_seq_result(&s, -3) == OBTB_STEP_FAILED && s.fail_step == OBTB_STEP_PHYUP);
	n = obtb_seq_teardown(&s, st, 8);
	CHECK(n == 2 && st[0] == OBTB_STEP_DOMAINS && st[1] == OBTB_STEP_PHY);
	/* ENUM failed: everything that came up is released, as for LSTX */
	obtb_seq_init(&s);
	while (obtb_seq_next(&s) != OBTB_STEP_ENUM)
		obtb_seq_result(&s, 0);
	obtb_seq_result(&s, -4);
	CHECK(s.fail_step == OBTB_STEP_ENUM);
	n = obtb_seq_teardown(&s, st, 8);
	CHECK(n == 4 && st[0] == OBTB_STEP_RING0 && st[3] == OBTB_STEP_PHY);
	CHECK(strcmp(obtb_seq_name(OBTB_STEP_PHYUP), "phyup") == 0 && strcmp(obtb_seq_name(OBTB_STEP_ENUM), "enum") == 0);
	CHECK(strcmp(obtb_seq_name(OBTB_STEP_FAILED), "failed") == 0);
}

static void put32(uint8_t *p, uint32_t v) { int i; for (i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }

static void tunables(void)
{
	uint8_t b[72];
	struct obtb_tun t;

	memset(b, 0, sizeof b);
	put32(b, 0x0); put32(b + 4, 4); put64(b + 8, 0xfff0); put64(b + 16, 0x4020);       /* first record of top_tunables */
	put32(b + 24, 0x3ffc); put32(b + 28, 4); put64(b + 32, 0xff); put64(b + 40, 0x12);
	put32(b + 48, 0x10); put32(b + 52, 4); put64(b + 56, 0xffffffffULL); put64(b + 64, 0);
	CHECK(obtb_tun_count(72) == 3 && obtb_tun_count(70) == 0 && obtb_tun_count(0) == 0);
	CHECK(obtb_tun_get(b, 72, 0, &t) == 0 && t.off == 0 && t.size == 4 && t.mask == 0xfff0 && t.val == 0x4020);
	CHECK(obtb_tun_get(b, 72, 3, &t) == -1);
	CHECK(obtb_tun_check(b, 72, 0, 0x4000) == 0);
	CHECK(obtb_tun_check(b, 72, 4, 0x4000) == -2);   /* 4 + 0x3ffc + 4 runs past the row */
	CHECK(obtb_tun_check(b, 72, 0, 0x3fff) == -2);
	CHECK(obtb_tun_check(b, 72, 0, 2) == -1);
	CHECK(obtb_tun_check(b, 70, 0, 0x4000) == -1);
	put32(b + 52, 8);
	CHECK(obtb_tun_check(b, 72, 0, 0x4000) == -3);   /* size 8 refused */
	CHECK(obtb_tun_word(0xabcd1234u, 0xfff0, 0x4020) == 0xabcd4024u);
	CHECK(obtb_tun_word(0xffffffffu, 0xff, 0x12) == 0xffffff12u);
	CHECK(OBTB_NTUN == 10 && strcmp(obtb_tun_order[0].prop, "top_tunables") == 0 && obtb_tun_order[0].row == 1);
	CHECK(obtb_tun_order[9].row == 0 && obtb_tun_order[9].base == 0x4000 && obtb_tun_order[3].base == 0xe8000);
	CHECK(obtb_fw_ready(0x01000000u) && obtb_fw_ready(0x81000000u) && !obtb_fw_ready(0x02000000u) && !obtb_fw_ready(0));
}

int main(void)
{
	seq();
	tunables();
	if (!fails)
		printf("test_obtb_seq: ok\n");
	return fails != 0;
}
