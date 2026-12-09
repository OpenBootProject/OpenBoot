/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obatc_u3: see obatc_u3.h. */
#include "obatc_u3.h"

#define PH(io, off) ((io)->rd((io)->ctx, OBATC_U3_ROW_PIPE, (off)))
#define PW(io, off, v) ((io)->wr((io)->ctx, OBATC_U3_ROW_PIPE, (off), (v)))

/* bit(s) `want` of the pipehandler register at off until it holds (set = 1) or the ceiling passes; 1 = held */
static int ph_wait(const struct obatc_u3_io *io, uint32_t off, uint32_t bit, int set, uint32_t us)
{
	uint64_t end = io->now_us(io->ctx) + us;

	for (;;) {
		if (!!(PH(io, off) & bit) == !!set)
			return 1;
		if (io->now_us(io->ctx) >= end)
			return !!(PH(io, off) & bit) == !!set;
		io->pause_us(io->ctx, 100); /* poll interval of a bounded wait */
	}
}

int obatc_u3_mux(const struct obatc_u3_io *io, unsigned mux, unsigned wait_ready, struct obatc_u3_res *res)
{
	struct obatc_u3_res z = {0};
	struct obatc_u3_res *r = res ? res : &z;
	uint64_t end;
	int lock_bad = 0;

	r->mux_before = PH(io, OBATC_U3_PH_MUX);
	r->aon = PH(io, OBATC_U3_PH_AON);
	r->ns = PH(io, OBATC_U3_PH_NS);
	r->locked = r->aon & 1u;
	r->ready = 0;
	r->ack = 0;
	PW(io, OBATC_U3_PH_VAL, PH(io, OBATC_U3_PH_VAL) & 0xfffffff1u); /* RXDETECT override values 0 */
	PW(io, OBATC_U3_PH_OVR, PH(io, OBATC_U3_PH_OVR) | 1u);          /* RXVALID override on */
	if (r->locked) {
		PW(io, OBATC_U3_PH_LOCK, PH(io, OBATC_U3_PH_LOCK) | 1u);
		if (!ph_wait(io, OBATC_U3_PH_ACK, 1u, 1, OBATC_U3_LOCK_US))
			lock_bad = 1;
		r->ack = PH(io, OBATC_U3_PH_ACK);
	}
	PW(io, OBATC_U3_PH_MUX, PH(io, OBATC_U3_PH_MUX) & ~0x70u); /* clock field off */
	io->pause_us(io->ctx, 5);                                   /* macOS IODelay(5) between the clock and the mode field */
	PW(io, OBATC_U3_PH_MUX, (PH(io, OBATC_U3_PH_MUX) & ~3u) | (mux & 3u));
	PW(io, OBATC_U3_PH_MUX, (PH(io, OBATC_U3_PH_MUX) & ~0x70u) | (mux & 0x70u));
	PW(io, OBATC_U3_PH_OVR, PH(io, OBATC_U3_PH_OVR) & ~1u);
	PW(io, OBATC_U3_PH_OVR, PH(io, OBATC_U3_PH_OVR) & ~4u);
	if (r->locked) {
		PW(io, OBATC_U3_PH_LOCK, PH(io, OBATC_U3_PH_LOCK) & ~1u);
		(void)ph_wait(io, OBATC_U3_PH_ACK, 1u, 0, OBATC_U3_LOCK_US);
	}
	r->mux_after = PH(io, OBATC_U3_PH_MUX);
	if (wait_ready) {
		end = io->now_us(io->ctx) + OBATC_U3_READY_US;
		for (;;) {
			r->cfg28 = io->rd(io->ctx, OBATC_U3_ROW_CFG, OBATC_U3_CFG_STATUS);
			if (r->cfg28 & OBATC_U3_READY) {
				r->ready = 1;
				break;
			}
			if (io->now_us(io->ctx) >= end)
				break;
			io->pause_us(io->ctx, 100); /* poll interval of a bounded wait */
		}
	} else {
		r->cfg28 = io->rd(io->ctx, OBATC_U3_ROW_CFG, OBATC_U3_CFG_STATUS);
	}
	if (wait_ready && !r->ready)
		return -1;
	return lock_bad ? -2 : 0;
}

int obatc_u3_wait_ccs(const struct obatc_u3_io *io, uint32_t us, uint32_t *portsc)
{
	uint32_t op = io->rd(io->ctx, OBATC_U3_ROW_XHCI, 0) & 0xffu, v;
	uint64_t end = io->now_us(io->ctx) + us;

	for (;;) {
		v = io->rd(io->ctx, OBATC_U3_ROW_XHCI, op + OBATC_U3_PORTSC_OFF);
		if (v & 1u) {
			*portsc = v;
			return 1;
		}
		if (io->now_us(io->ctx) >= end) {
			*portsc = v;
			return 0;
		}
		io->pause_us(io->ctx, 1000); /* poll interval of a bounded wait */
	}
}
