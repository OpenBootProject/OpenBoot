/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "obtb_m3seq.h"

#define TYPE_SHIFT 52u
#define EPMAP_LAST (1ull << 51)
#define BUF_PAGES_MASK (0xffull << 44)
#define BUF_ADDR_MASK 0x00000fffffffffffull

int obtb_mb_inbox_full(uint32_t a2i_ctrl) { return (a2i_ctrl & OBTB_MB_FULL) != 0; }
int obtb_mb_inbox_empty(uint32_t a2i_ctrl) { return (a2i_ctrl & OBTB_MB_EMPTY) != 0; }
int obtb_mb_outbox_empty(uint32_t i2a_ctrl) { return (i2a_ctrl & OBTB_MB_EMPTY) != 0; }
uint8_t obtb_mb_ep(uint64_t msg1) { return (uint8_t)(msg1 & 0xffu); }

unsigned obtb_rtk_type(uint64_t m0) { return (unsigned)((m0 >> TYPE_SHIFT) & 0xfu); }
uint64_t obtb_rtk_hello_ack(unsigned ver) { return ((uint64_t)OBTB_RTK_HELLO_ACK << TYPE_SHIFT) | ((uint64_t)ver << 16) | ver; }
uint64_t obtb_rtk_epmap_reply(unsigned base, int last)
{
	return ((uint64_t)OBTB_RTK_EPMAP << TYPE_SHIFT) | ((uint64_t)(base & 7u) << 32) | (last ? EPMAP_LAST : 1u);
}
uint64_t obtb_rtk_startep(unsigned ep) { return ((uint64_t)OBTB_RTK_STARTEP << TYPE_SHIFT) | ((uint64_t)(ep & 0xffu) << 32) | 2u; }
uint64_t obtb_rtk_buf_reply(uint64_t request, uint64_t addr) { return (1ull << TYPE_SHIFT) | (request & BUF_PAGES_MASK) | (addr & BUF_ADDR_MASK); }
uint64_t obtb_rtk_ap_power(unsigned state) { return ((uint64_t)OBTB_RTK_AP_PWR << TYPE_SHIFT) | (state & 0xffffu); }

void obtb_m3seq_start(struct obtb_m3seq *s)
{
	unsigned i;

	s->state = OBTB_M3_WAIT_HELLO;
	s->ver = 0;
	for (i = 0; i < 8; i++)
		s->epmap[i] = 0;
	s->ap_sent = 0;
	s->iop_pwr = s->ap_pwr = 0;
	s->bufreq = 0;
	s->fail = 0;
	s->rx = s->ignored = 0;
}

int obtb_m3seq_ep_announced(const struct obtb_m3seq *s, unsigned ep)
{
	return ep < 256u && ((s->epmap[ep >> 5] >> (ep & 31u)) & 1u);
}

static int fail(struct obtb_m3seq *s, const char *why)
{
	s->fail = why;
	s->state = OBTB_M3_FAILED;
	return s->state;
}

static void put(struct obtb_m3_tx *tx, unsigned *ntx, uint64_t m0, uint8_t ep)
{
	if (*ntx < OBTB_M3_MAXTX) {
		tx[*ntx].m0 = m0;
		tx[*ntx].ep = ep;
		(*ntx)++;
	}
}

int obtb_m3seq_rx(struct obtb_m3seq *s, uint64_t m0, uint8_t ep, struct obtb_m3_tx *tx, unsigned *ntx)
{
	unsigned ty = obtb_rtk_type(m0);

	*ntx = 0;
	s->rx++;
	if (s->state == OBTB_M3_IDLE || s->state == OBTB_M3_FAILED || s->state == OBTB_M3_CRASHED)
		return s->state;
	if (s->state == OBTB_M3_READY) {
		if (ep == OBTB_EP_CRASHLOG && ty == 1u) {
			s->state = OBTB_M3_CRASHED;
			return s->state;
		}
		s->ignored++;
		return s->state;
	}
	if (ep == OBTB_EP_CRASHLOG && s->state == OBTB_M3_WAIT_BUFREQ && ty == 1u) {
		s->bufreq = m0;
		put(tx, ntx, obtb_rtk_buf_reply(m0, 0), OBTB_EP_CRASHLOG); /* address 0: no crash buffer (accepted, HW tb5-deep-6..10) */
		s->state = OBTB_M3_WAIT_IOP_PWR;
		return s->state;
	}
	if (ep != OBTB_EP_MGMT) {
		s->ignored++;
		return s->state;
	}
	switch (s->state) {
	case OBTB_M3_WAIT_HELLO: {
		unsigned mn = (unsigned)(m0 & 0xffffu), mx = (unsigned)((m0 >> 16) & 0xffffu);
		unsigned want = mx < OBTB_RTK_VER_MAX ? mx : OBTB_RTK_VER_MAX;

		if (ty != OBTB_RTK_HELLO)
			return fail(s, "hello-type");
		if (mn > want || want < OBTB_RTK_VER_MIN)
			return fail(s, "hello-version");
		s->ver = want;
		put(tx, ntx, obtb_rtk_hello_ack(want), OBTB_EP_MGMT); /* the firmware takes the ack only with min == max, 11 or 12 */
		s->state = OBTB_M3_WAIT_EPMAP;
		return s->state;
	}
	case OBTB_M3_WAIT_EPMAP: {
		unsigned base = (unsigned)((m0 >> 32) & 7u);
		int last = (m0 & EPMAP_LAST) != 0;

		if (ty != OBTB_RTK_EPMAP)
			return fail(s, "epmap-type");
		s->epmap[base] |= (uint32_t)m0;
		put(tx, ntx, obtb_rtk_epmap_reply(base, last), OBTB_EP_MGMT);
		if (!last)
			return s->state;
		if (!obtb_m3seq_ep_announced(s, OBTB_EP_CRASHLOG))
			return fail(s, "crashlog-not-announced"); /* the proven path needs it; never seen absent */
		put(tx, ntx, obtb_rtk_startep(OBTB_EP_CRASHLOG), OBTB_EP_MGMT);
		s->state = OBTB_M3_WAIT_BUFREQ;
		return s->state;
	}
	case OBTB_M3_WAIT_IOP_PWR:
		if (ty != OBTB_RTK_IOP_PWR_ACK) {
			s->ignored++;
			return s->state;
		}
		s->iop_pwr = (uint32_t)(m0 & 0xffffu);
		if (!s->ap_sent) {
			s->ap_sent = 1;
			put(tx, ntx, obtb_rtk_ap_power(OBTB_RTK_PWR_ON), OBTB_EP_MGMT);
		}
		s->state = OBTB_M3_WAIT_AP_PWR;
		return s->state;
	case OBTB_M3_WAIT_AP_PWR:
		if (ty != OBTB_RTK_AP_PWR) {
			s->ignored++;
			return s->state;
		}
		s->ap_pwr = (uint32_t)(m0 & 0xffffu);
		s->state = OBTB_M3_READY;
		return s->state;
	default: /* WAIT_BUFREQ: management traffic before the buffer request is not expected; keep waiting */
		s->ignored++;
		return s->state;
	}
}

int obtb_m3seq_done(const struct obtb_m3seq *s)
{
	return s->state == OBTB_M3_READY || s->state == OBTB_M3_CRASHED || s->state == OBTB_M3_FAILED;
}

uint32_t obtb_m3seq_ceiling_us(int state)
{
	switch (state) {
	case OBTB_M3_WAIT_HELLO: return 100000u;   /* HELLO is already queued when the edge poll returns (~11 ms) */
	case OBTB_M3_WAIT_EPMAP: return 100000u;   /* per message */
	case OBTB_M3_WAIT_BUFREQ: return 500000u;
	case OBTB_M3_WAIT_IOP_PWR: return 1500000u;
	case OBTB_M3_WAIT_AP_PWR: return 1500000u;
	default: return 0;
	}
}

const char *obtb_m3seq_name(int state)
{
	static const char *const n[] = {"idle", "wait-hello", "wait-epmap", "wait-bufreq", "wait-iop-pwr", "wait-ap-pwr", "ready", "crashed", "failed"};

	return state >= 0 && state <= OBTB_M3_FAILED ? n[state] : "?";
}
