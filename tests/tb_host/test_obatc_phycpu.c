/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES:
// TB_TESTSRC: ../../win/usb/obatc/core/obatc_phycpu.c
/* obatc_phycpu: the PHY CPU RTKit cold boot against the monitor trace of tb5-w9f-6 (tb phyup 2, TBV PHYUP PASS eps=0x3): every rx
 * line gets exactly the tx lines the monitor sent, in order. Plus the timeout branch (IOP power asked once) and the bounds. */
#include <stdio.h>
#include "../../win/usb/obatc/core/obatc_phycpu.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

/* tb5-w9f-6 console 48.612 .. 48.676: rx m0 m1, then the tx (m0, m1) the monitor wrote */
struct step { uint64_t rx0, rx1; unsigned ntx; uint64_t tx[2][2]; };
static const struct step W9F6[] = {
	{0x00100000000c000cull, 0x0010010000000000ull, 1, {{0x00200000000c000cull, 0}}},
	{0x0080000000000003ull, 0x0010120000000000ull, 1, {{0x0080000000000001ull, 0}}},
	{0x0088000100000007ull, 0x0010230000000000ull, 2, {{0x0088000100000000ull, 0}, {0x0050000100000002ull, 0}}},
	{0x0010100010007df0ull, 0x0020350000000001ull, 1, {{0x0010100000000000ull, 1}}},
	{0x0070000000000020ull, 0x0010450000000000ull, 1, {{0x00b0000000000020ull, 0}}},
	{0x00b0000000000020ull, 0x0010560000000000ull, 0, {{0, 0}}},
};

int main(void)
{
	struct obatc_phycpu s;
	struct obatc_phycpu_tx tx[2];
	unsigned i, j, n;

	obatc_phycpu_start(&s);
	CHECK(obatc_phycpu_wait_us(&s) == 1000000u && obatc_phycpu_more(&s));
	for (i = 0; i < sizeof W9F6 / sizeof W9F6[0]; i++) {
		n = obatc_phycpu_rx(&s, W9F6[i].rx0, W9F6[i].rx1, tx);
		CHECK(n == W9F6[i].ntx);
		for (j = 0; j < n && j < 2; j++)
			CHECK(tx[j].m0 == W9F6[i].tx[j][0] && tx[j].m1 == W9F6[i].tx[j][1]);
	}
	CHECK(s.eps == 0x3 && s.sent_on && s.got_b && !obatc_phycpu_more(&s)); /* "eps=0x3 on=1 b=1" */
	/* the IOP power ack does not come by itself: after the endpoint map the wait is 200 ms, then type 6 0x20 once, then 1 s */
	obatc_phycpu_start(&s);
	(void)obatc_phycpu_rx(&s, W9F6[0].rx0, W9F6[0].rx1, tx);
	(void)obatc_phycpu_rx(&s, W9F6[1].rx0, W9F6[1].rx1, tx);
	CHECK(obatc_phycpu_timeout(&s, tx) == 0); /* before the last EPMAP: stop */
	(void)obatc_phycpu_rx(&s, W9F6[2].rx0, W9F6[2].rx1, tx);
	CHECK(obatc_phycpu_wait_us(&s) == 200000u);
	CHECK(obatc_phycpu_timeout(&s, tx) == 1 && tx[0].m0 == 0x0060000000000020ull && tx[0].m1 == 0);
	CHECK(obatc_phycpu_wait_us(&s) == 1000000u && obatc_phycpu_timeout(&s, tx) == 0);
	/* the IOP power ack after that: AP power ON still goes out once (sent_on), a second ack gets nothing */
	CHECK(obatc_phycpu_rx(&s, W9F6[4].rx0, W9F6[4].rx1, tx) == 1 && tx[0].m0 == 0x00b0000000000020ull);
	CHECK(obatc_phycpu_rx(&s, W9F6[4].rx0, W9F6[4].rx1, tx) == 0);
	/* bound: 32 messages */
	obatc_phycpu_start(&s);
	for (i = 0; i < 40 && obatc_phycpu_more(&s); i++)
		(void)obatc_phycpu_rx(&s, 0x0090000000000000ull, 0, tx); /* unknown type: no answer */
	CHECK(i == OBATC_PHYCPU_MAXMSG);
	/* the stop messages and acks of tb5-reen-16 (tb phystop 2 20100000 / 10) */
	obatc_phycpu_pd_msgs(tx);
	CHECK(tx[0].m0 == 0x0050002000000002ull && tx[0].m1 == 0 && tx[1].m0 == 0x0100000000000000ull && tx[1].m1 == 0x20);
	CHECK(obatc_phycpu_pd_ack(0x8000010000000001ull, 0x0010670000000020ull));
	CHECK(!obatc_phycpu_pd_ack(0x8000010000000001ull, 0x0010670000000021ull) && !obatc_phycpu_pd_ack(0x0000010000000001ull, 0x20));
	obatc_phycpu_quiesce_msg(tx);
	CHECK(tx[0].m0 == 0x0060000000000010ull && tx[0].m1 == 0);
	CHECK(obatc_phycpu_quiesce_ack(0x0070000000000010ull, 0x0010780000000000ull) && !obatc_phycpu_quiesce_ack(0x0070000000000020ull, 0));
	if (!fails)
		printf("test_obatc_phycpu: ok\n");
	return fails != 0;
}
