/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_m3seq against the message trace of the hardware runs tb5-deep-6..10 / tb5-h5-default (port 2). */
// TB_SOURCES:
// TB_TESTSRC: ../../win/usb/obtb/core/obtb_m3seq.c
#include <stdio.h>
#include "../../win/usb/obtb/core/obtb_m3seq.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static struct obtb_m3_tx tx[OBTB_M3_MAXTX];
static unsigned ntx;

static int feed(struct obtb_m3seq *s, uint64_t m0, uint8_t ep) { return obtb_m3seq_rx(s, m0, ep, tx, &ntx); }

static void proven_trace(void)
{
	struct obtb_m3seq s;

	obtb_m3seq_start(&s);
	CHECK(s.state == OBTB_M3_WAIT_HELLO);
	CHECK(feed(&s, 0x00100000000c000bULL, 0) == OBTB_M3_WAIT_EPMAP);
	CHECK(ntx == 1 && tx[0].m0 == 0x00200000000c000cULL && tx[0].ep == 0);
	CHECK(feed(&s, 0x0080000000000007ULL, 0) == OBTB_M3_WAIT_EPMAP);
	CHECK(ntx == 1 && tx[0].m0 == 0x0080000000000001ULL && tx[0].ep == 0);
	CHECK(feed(&s, 0x0088000100000001ULL, 0) == OBTB_M3_WAIT_BUFREQ);
	CHECK(ntx == 2 && tx[0].m0 == 0x0088000100000000ULL && tx[1].m0 == 0x0050000100000002ULL && tx[1].ep == 0);
	CHECK(obtb_m3seq_ep_announced(&s, 0) && obtb_m3seq_ep_announced(&s, 1) && obtb_m3seq_ep_announced(&s, 2) && obtb_m3seq_ep_announced(&s, 0x20));
	CHECK(!obtb_m3seq_ep_announced(&s, 3));
	CHECK(feed(&s, 0x0010400010009a00ULL, 1) == OBTB_M3_WAIT_IOP_PWR);
	CHECK(ntx == 1 && tx[0].m0 == 0x0010400000000000ULL && tx[0].ep == 1);
	CHECK(feed(&s, 0x0070000000000020ULL, 0) == OBTB_M3_WAIT_AP_PWR);
	CHECK(ntx == 1 && tx[0].m0 == 0x00b0000000000020ULL && tx[0].ep == 0 && s.iop_pwr == 0x20);
	CHECK(feed(&s, 0x0070000000000020ULL, 0) == OBTB_M3_WAIT_AP_PWR); /* a repeated IOP ack never brings a second AP power message */
	CHECK(ntx == 0);
	CHECK(feed(&s, 0x00b0000000000020ULL, 0) == OBTB_M3_READY);
	CHECK(ntx == 0 && s.ap_pwr == 0x20 && obtb_m3seq_done(&s) && s.fail == NULL);
	CHECK(feed(&s, 0x0070000000000020ULL, 0) == OBTB_M3_READY && ntx == 0);
	CHECK(feed(&s, 0x0010400000001234ULL, 1) == OBTB_M3_CRASHED); /* crashlog after ready */
}

static void edges(void)
{
	struct obtb_m3seq s;

	obtb_m3seq_start(&s);
	CHECK(feed(&s, 0x0010000000000000ULL | (10u << 16) | 10u, 0) == OBTB_M3_FAILED); /* only version 10 */
	CHECK(s.fail && ntx == 0);
	obtb_m3seq_start(&s);
	CHECK(feed(&s, 0x0010000000000000ULL | (13u << 16) | 11u, 0) == OBTB_M3_WAIT_EPMAP); /* 11..13 offered: ack 12 */
	CHECK(tx[0].m0 == obtb_rtk_hello_ack(12) && s.ver == 12);
	obtb_m3seq_start(&s);
	CHECK(feed(&s, 0x0010000000000000ULL | (11u << 16) | 11u, 0) == OBTB_M3_WAIT_EPMAP && tx[0].m0 == 0x00200000000b000bULL);
	obtb_m3seq_start(&s);
	CHECK(feed(&s, 0x0080000000000007ULL, 0) == OBTB_M3_FAILED); /* EPMAP before HELLO */
	obtb_m3seq_start(&s);
	CHECK(feed(&s, 0x00100000000c000bULL, 2) == OBTB_M3_WAIT_HELLO && s.ignored == 1); /* not management: ignored */
	feed(&s, 0x00100000000c000bULL, 0);
	CHECK(feed(&s, 0x0088000000000001ULL, 0) == OBTB_M3_FAILED); /* LAST with block 0 = ep 0 only: no crashlog */
	obtb_m3seq_start(&s);
	feed(&s, 0x00100000000c000bULL, 0);
	feed(&s, 0x0080000000000007ULL, 0);
	feed(&s, 0x0088000100000001ULL, 0);
	CHECK(feed(&s, 0x0070000000000020ULL, 0) == OBTB_M3_WAIT_BUFREQ && ntx == 0); /* no AP power before the buffer answer */
	CHECK(feed(&s, 0x0010400010009a00ULL, 2) == OBTB_M3_WAIT_BUFREQ && ntx == 0); /* syslog request: not started, ignored */
	CHECK(feed(&s, 0x0010400010009a00ULL, 1) == OBTB_M3_WAIT_IOP_PWR);
	CHECK(feed(&s, 0x00b0000000000020ULL, 0) == OBTB_M3_WAIT_IOP_PWR && ntx == 0); /* 0xb before 7: ignored */
	obtb_m3seq_start(&s);
	s.state = OBTB_M3_IDLE;
	CHECK(feed(&s, 0x00100000000c000bULL, 0) == OBTB_M3_IDLE && ntx == 0);
}

static void codec_and_mailbox(void)
{
	CHECK(obtb_rtk_type(0x0088000100000001ULL) == 8);
	CHECK(obtb_rtk_type(0x00b0000000000020ULL) == 0xb);
	CHECK(obtb_rtk_epmap_reply(0, 0) == 0x0080000000000001ULL);
	CHECK(obtb_rtk_epmap_reply(1, 1) == 0x0088000100000000ULL);
	CHECK(obtb_rtk_startep(1) == 0x0050000100000002ULL);
	CHECK(obtb_rtk_buf_reply(0x0010400010009a00ULL, 0) == 0x0010400000000000ULL);
	CHECK(obtb_rtk_buf_reply(0x0010400010009a00ULL, 0x123456789000ULL) == 0x0010423456789000ULL);
	CHECK(obtb_rtk_ap_power(0x20) == 0x00b0000000000020ULL);
	CHECK(obtb_mb_inbox_full(0x00010000u) && !obtb_mb_inbox_full(0x00020000u));
	CHECK(obtb_mb_inbox_empty(0x00020000u) && !obtb_mb_inbox_empty(0x00010000u));
	CHECK(obtb_mb_outbox_empty(0x00020001u) && !obtb_mb_outbox_empty(0x00000001u));
	CHECK(obtb_mb_ep(0x0000000000000101ULL) == 1);
	CHECK(OBTB_MB_A2I_MSG0 == 0x800 && OBTB_MB_A2I_MSG1 == 0x808 && OBTB_MB_I2A_MSG0 == 0x830 && OBTB_MB_I2A_MSG1 == 0x838);
	CHECK(obtb_m3seq_ceiling_us(OBTB_M3_WAIT_BUFREQ) == 500000u && obtb_m3seq_ceiling_us(OBTB_M3_WAIT_IOP_PWR) == 1500000u);
	CHECK(obtb_m3seq_ceiling_us(OBTB_M3_READY) == 0);
	CHECK(obtb_m3seq_name(OBTB_M3_READY)[0] == 'r' && obtb_m3seq_name(99)[0] == '?');
}

int main(void)
{
	proven_trace();
	edges();
	codec_and_mailbox();
	if (!fails)
		printf("test_obtb_m3seq: ok\n");
	return fails != 0;
}
