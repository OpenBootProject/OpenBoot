/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "obatc_phycpu.h"

void obatc_phycpu_start(struct obatc_phycpu *s)
{
	s->eps = 0;
	s->sent_on = s->sent_iop = s->epmap_done = s->got_b = 0;
	s->k = 0;
}

uint32_t obatc_phycpu_wait_us(const struct obatc_phycpu *s) { return s->epmap_done && !s->sent_iop ? 200000u : 1000000u; }

int obatc_phycpu_more(const struct obatc_phycpu *s) { return !s->got_b && s->k < OBATC_PHYCPU_MAXMSG; }

static unsigned put(struct obatc_phycpu_tx *tx, unsigned n, uint64_t m0, uint64_t m1)
{
	tx[n].m0 = m0;
	tx[n].m1 = m1;
	return n + 1;
}

unsigned obatc_phycpu_rx(struct obatc_phycpu *s, uint64_t m0, uint64_t m1, struct obatc_phycpu_tx *tx)
{
	unsigned ty = (unsigned)(m0 >> 52) & 0xffu, ep = (unsigned)(m1 & 0xffu), n = 0;

	s->k++;
	if (ep == 0 && ty == 1) { /* HELLO: min <= v = min(max, 12) */
		unsigned mn = (unsigned)(m0 & 0xffffu), mx = (unsigned)((m0 >> 16) & 0xffffu), v = mx > 12 ? 12 : mx;

		if (v < mn)
			v = mn;
		n = put(tx, n, (2ull << 52) | ((uint64_t)v << 16) | v, 0);
	} else if (ep == 0 && ty == 8) { /* EPMAP */
		unsigned base = (unsigned)((m0 >> 32) & 7u), last = (m0 >> 51) & 1u ? 1u : 0u;

		if (base == 0)
			s->eps |= (uint32_t)m0;
		n = put(tx, n, (8ull << 52) | (m0 & ((1ull << 51) | (7ull << 32))) | (last ? 0u : 1u), 0);
		if (last) {
			s->epmap_done = 1;
			if (s->eps & 2u) /* crashlog announced: start it; its buffer request is answered with address 0 */
				n = put(tx, n, (5ull << 52) | (1ull << 32) | 2u, 0);
		}
	} else if (ep == 1 && ty == 1) {
		n = put(tx, n, m0 & 0xfffff00000000000ull, 1);
	} else if (ep == 0 && ty == 7 && !s->sent_on) {
		n = put(tx, n, (0xbull << 52) | 0x20u, 0);
		s->sent_on = s->sent_iop = 1;
	} else if (ep == 0 && ty == 0xb) {
		s->got_b = 1;
	}
	return n;
}

unsigned obatc_phycpu_timeout(struct obatc_phycpu *s, struct obatc_phycpu_tx *tx)
{
	if (s->epmap_done && !s->sent_iop) { /* no IOP power ack on its own: ask for it (IOP power state 0x20) */
		s->sent_iop = 1;
		return put(tx, 0, (6ull << 52) | 0x20u, 0);
	}
	return 0;
}

void obatc_phycpu_pd_msgs(struct obatc_phycpu_tx *tx)
{
	tx[0].m0 = (5ull << 52) | ((uint64_t)OBATC_PHYCPU_PD_EP << 32) | 2u; /* STARTEP */
	tx[0].m1 = 0;
	tx[1].m0 = 0x0100000000000000ull; /* power down */
	tx[1].m1 = OBATC_PHYCPU_PD_EP;
}

/* top byte 0x80, bits 47:40 = 1, bits 39:32 = 0, on the CIO80 endpoint */
int obatc_phycpu_pd_ack(uint64_t m0, uint64_t m1)
{
	return (m1 & 0xffu) == OBATC_PHYCPU_PD_EP && (m0 >> 56) == 0x80u && ((m0 >> 40) & 0xffu) == 1u && ((m0 >> 32) & 0xffu) == 0u;
}

void obatc_phycpu_quiesce_msg(struct obatc_phycpu_tx *tx)
{
	tx->m0 = (6ull << 52) | 0x10u;
	tx->m1 = 0;
}

int obatc_phycpu_quiesce_ack(uint64_t m0, uint64_t m1)
{
	return (m1 & 0xffu) == 0 && ((m0 >> 52) & 0xffu) == 7u && (m0 & 0xffffu) == 0x10u;
}
