/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_el2.c: see obtb_el2.h. Pure C99. */
#include "obtb_el2.h"

int64_t obtb_el2_call(struct obtb_el2 *e, unsigned op, unsigned arg, struct obtb_el2_res *r)
{
	uint64_t regs[4], t0 = 0, dt = 0, q = 0;

	regs[0] = e->fid ? e->fid : OBTB_EL2_FID_PWR;
	regs[1] = e->port;
	regs[2] = op;
	regs[3] = arg;
	if (e->quiet_begin && e->quiet_end)
		q = e->quiet_begin(e->ctx);
	if (e->now_ns)
		t0 = e->now_ns(e->ctx);
	e->hvc(e->ctx, regs);
	if (e->now_ns)
		dt = e->now_ns(e->ctx) - t0;
	if (e->quiet_begin && e->quiet_end)
		e->quiet_end(e->ctx, q);
	if (e->now_ns && dt > e->hvc_ns_max) {
		e->hvc_ns_max = dt;
		e->hvc_max_op = op;
		e->hvc_max_el2 = op != OBTB_EL2_OP_QUERY && (int64_t)regs[0] != OBTB_EL2_S_NOSYS ? regs[2] : 0;
	}
	e->calls++;
	if ((int64_t)regs[0] == OBTB_EL2_S_PENDING)
		e->pending++;
	if ((int64_t)regs[0] == OBTB_EL2_S_BUSY)
		e->busy++;
	if (op != OBTB_EL2_OP_QUERY && (int64_t)regs[0] != OBTB_EL2_S_NOSYS && regs[2] > e->el2_ticks_max)
		e->el2_ticks_max = regs[2];
	if (r) {
		r->st = (int64_t)regs[0];
		r->x1 = regs[1];
		r->x2 = regs[2];
		r->x3 = regs[3];
	}
	return (int64_t)regs[0];
}

enum obtb_el2_out obtb_el2_out_of(int64_t st)
{
	switch (st) {
	case OBTB_EL2_S_OK: return OBTB_EL2_OK;
	case OBTB_EL2_S_NOSYS: return OBTB_EL2_ABSENT;
	case OBTB_EL2_S_INVAL:
	case OBTB_EL2_S_PORT1:
	case OBTB_EL2_S_DENIED: return OBTB_EL2_BADARG;
	case OBTB_EL2_S_PRECOND: return OBTB_EL2_ORDER;
	case OBTB_EL2_S_BUSY: return OBTB_EL2_BUSY;
	case OBTB_EL2_S_PENDING:
	case OBTB_EL2_S_TIMEOUT: return OBTB_EL2_TIMEOUT;
	case OBTB_EL2_S_HW: return OBTB_EL2_HW;
	default: return OBTB_EL2_UNKNOWN;
	}
}

const char *obtb_el2_out_name(enum obtb_el2_out o)
{
	static const char *const n[] = {"ok", "absent", "abi", "badarg", "order", "busy", "timeout", "hw", "unknown"};

	return (unsigned)o < sizeof n / sizeof n[0] ? n[o] : "?";
}

enum obtb_el2_out obtb_el2_query(struct obtb_el2 *e, uint32_t need, struct obtb_el2_res *r)
{
	struct obtb_el2_res tmp;
	enum obtb_el2_out o;

	if (!r)
		r = &tmp;
	o = obtb_el2_until(e, OBTB_EL2_OP_QUERY, 0, OBTB_EL2_OP_QUERY, OBTB_EL2_PS_DEADLINE_US, r); /* QUERY never answers PENDING */
	if (o != OBTB_EL2_OK)
		return o;
	if (OBTB_EL2_ABI_MAJOR(r->x2) != 1u || ((uint32_t)r->x2 & need) != need)
		return OBTB_EL2_ABI;
	return OBTB_EL2_OK;
}

enum obtb_el2_out obtb_el2_until(struct obtb_el2 *e, unsigned op, unsigned arg, unsigned follow, uint32_t deadline_us, struct obtb_el2_res *r)
{
	struct obtb_el2_res tmp;
	uint64_t end;
	unsigned attempt = 0;
	int accepted = 0;
	int64_t st;

	if (!r)
		r = &tmp;
	end = e->now100ns(e->ctx) + (uint64_t)deadline_us * 10u;
	st = obtb_el2_call(e, op, arg, r);
	for (;;) {
		if (st == OBTB_EL2_S_PENDING)
			accepted = 1;
		else if (st != OBTB_EL2_S_BUSY)
			return obtb_el2_out_of(st);
		if (e->now100ns(e->ctx) >= end)
			return st == OBTB_EL2_S_BUSY ? OBTB_EL2_BUSY : OBTB_EL2_TIMEOUT;
		e->wait_us(e->ctx, attempt < OBTB_EL2_STALLS ? OBTB_EL2_STALL_US : OBTB_EL2_SLEEP_US);
		attempt++;
		st = accepted ? obtb_el2_call(e, follow, 0, r) : obtb_el2_call(e, op, arg, r);
	}
}

enum obtb_el2_out obtb_el2_until_same(struct obtb_el2 *e, unsigned op, unsigned arg, uint32_t wait_us, uint32_t deadline_us, struct obtb_el2_res *r)
{
	struct obtb_el2_res tmp;
	uint64_t end;
	unsigned attempt = 0;
	int64_t st;

	if (!r)
		r = &tmp;
	end = e->now100ns(e->ctx) + (uint64_t)deadline_us * 10u;
	for (;;) {
		st = obtb_el2_call(e, op, arg, r);
		if (st != OBTB_EL2_S_PENDING && st != OBTB_EL2_S_BUSY)
			return obtb_el2_out_of(st);
		if (e->now100ns(e->ctx) >= end)
			return st == OBTB_EL2_S_BUSY ? OBTB_EL2_BUSY : OBTB_EL2_TIMEOUT;
		e->wait_us(e->ctx, wait_us ? wait_us : attempt < OBTB_EL2_STALLS ? OBTB_EL2_STALL_US : OBTB_EL2_SLEEP_US);
		attempt++;
	}
}

int64_t obtb_el2_dpx_call(struct obtb_el2 *e, unsigned op, unsigned display, uint64_t x2, uint64_t x3, struct obtb_el2_res *r)
{
	uint64_t regs[4];

	regs[0] = OBTB_EL2_FID_DCP_FLIP;
	regs[1] = (uint64_t)op | ((uint64_t)display << OBTB_EL2_DPX_DISPLAY_SHIFT);
	regs[2] = x2;
	regs[3] = x3;
	e->hvc(e->ctx, regs);
	e->calls++;
	if ((int64_t)regs[0] == OBTB_EL2_DPX_E_BUSY)
		e->busy++;
	if (r) {
		r->st = (int64_t)regs[0];
		r->x1 = regs[1];
		r->x2 = regs[2];
		r->x3 = regs[3];
	}
	return (int64_t)regs[0];
}

int obtb_el2_dpx_probe(struct obtb_el2 *e, unsigned d, uint64_t *x1, uint64_t *x2, uint64_t *x3)
{
	struct obtb_el2_res r;
	int64_t st = obtb_el2_dpx_call(e, OBTB_EL2_DPX_OP_PROBE, d, 0, 0, &r);

	if (x1)
		*x1 = r.x1;
	if (x2)
		*x2 = r.x2;
	if (x3)
		*x3 = r.x3;
	return (int)st;
}

int obtb_el2_dpx_free_pipes(struct obtb_el2 *e, unsigned *n)
{
	uint64_t caps, st2;
	unsigned d, state;
	int st;

	*n = 0;
	st = obtb_el2_dpx_probe(e, 0, &caps, 0, 0);
	if (st != OBTB_EL2_DPX_OK || !(caps & OBTB_EL2_DPX_CAP_DISPLAYS))
		return st;
	for (d = 1; d <= OBTB_EL2_DPX_NDISPLAYS; d++) {
		if (obtb_el2_dpx_probe(e, d, &caps, &st2, 0) != OBTB_EL2_DPX_OK)
			continue;
		state = (unsigned)(st2 & 0xffu);
		if (state >= OBTB_EL2_DPX_ST_ATTACHED && state <= OBTB_EL2_DPX_ST_MODESET && !(caps & OBTB_EL2_DPX_PROBE_BOUND))
			(*n)++;
	}
	return OBTB_EL2_DPX_OK;
}

int obtb_el2_dpx_tunnel(struct obtb_el2 *e, unsigned port, unsigned k, int up, unsigned display, unsigned flags, uint64_t cookie, unsigned *d, unsigned *stage, uint64_t *word)
{
	struct obtb_el2_res r;
	uint64_t end, x2;
	unsigned attempt = 0;
	int64_t st;

	x2 = ((uint64_t)(port & 0xffu) << OBTB_EL2_DPX_TUN_PORT_SHIFT) | ((uint64_t)(k & 0xffu) << OBTB_EL2_DPX_TUN_K_SHIFT) |
	     ((uint64_t)(up ? 1u : 0u) << OBTB_EL2_DPX_TUN_DIR_SHIFT) | ((uint64_t)(flags & 0xffu) << OBTB_EL2_DPX_TUN_FLAGS_SHIFT);
	end = e->now100ns(e->ctx) + (uint64_t)OBTB_EL2_DPX_DEADLINE_US * 10u;
	for (;;) {
		st = obtb_el2_dpx_call(e, OBTB_EL2_DPX_OP_TUNNEL, display, x2, cookie, &r);
		if (st != OBTB_EL2_DPX_E_BUSY || e->now100ns(e->ctx) >= end)
			break;
		e->wait_us(e->ctx, attempt < OBTB_EL2_STALLS ? OBTB_EL2_STALL_US : OBTB_EL2_SLEEP_US);
		attempt++;
	}
	if (st == OBTB_EL2_DPX_OK) {
		if (d)
			*d = (unsigned)r.x1;
		if (stage)
			*stage = (unsigned)r.x2;
		if (word)
			*word = r.x3;
	}
	return (int)st;
}

int obtb_el2_dpx_ev_ack(struct obtb_el2 *e, unsigned port, unsigned *mask, unsigned *queued)
{
	struct obtb_el2_res r;
	int64_t st = obtb_el2_dpx_call(e, OBTB_EL2_DPX_OP_EV_ACK, 0, port & 0xffu, 0, &r);

	if (st == OBTB_EL2_DPX_OK) {
		if (mask)
			*mask = (unsigned)r.x1;
		if (queued)
			*queued = (unsigned)r.x2;
	}
	return (int)st;
}

int obtb_el2_dpx_get(struct obtb_el2 *e, unsigned d, unsigned *tag, unsigned *id, uint64_t *value, uint64_t *drive)
{
	struct obtb_el2_res r;
	int64_t st = obtb_el2_dpx_call(e, OBTB_EL2_DPX_OP_CALL_GET, d, 0, 0, &r);

	if (st != OBTB_EL2_DPX_OK)
		return (int)st;
	if (!(r.x1 & OBTB_EL2_DPX_GET_VALID))
		return 0;
	if (tag)
		*tag = (unsigned)(r.x1 & OBTB_EL2_DPX_GET_TAG_MASK);
	if (id)
		*id = (unsigned)((r.x1 >> OBTB_EL2_DPX_GET_ID_SHIFT) & OBTB_EL2_DPX_GET_ID_MASK);
	if (value)
		*value = r.x2;
	if (drive)
		*drive = r.x3;
	return 1;
}

int obtb_el2_dpx_reply(struct obtb_el2 *e, unsigned d, unsigned tag, unsigned rc, uint64_t value)
{
	return (int)obtb_el2_dpx_call(e, OBTB_EL2_DPX_OP_REPLY, d, (uint64_t)(tag & 0xffffu) | ((uint64_t)(rc & 0xffffu) << OBTB_EL2_DPX_REPLY_RC_SHIFT), value, 0);
}

enum obtb_el2_out obtb_el2_dpclk(struct obtb_el2 *e, unsigned port, unsigned op, unsigned pclk, unsigned rate, uint64_t r[3])
{
	struct obtb_el2 c = *e; /* own fid and port; the TB_PWR EL2-tick statistics of e are not mixed with this service's x2 */
	struct obtb_el2_res res;
	enum obtb_el2_out o;
	unsigned arg = op == OBTB_EL2_DPCLK_SET ? (pclk & OBTB_EL2_DPCLK_PCLK_MASK) | (rate << OBTB_EL2_DPCLK_RATE_SHIFT) : 0;

	c.fid = OBTB_EL2_FID_DPCLK;
	c.port = port;
	/* a PENDING SET is followed by STATUS (arg 0); QUERY and STATUS repeat themselves */
	o = obtb_el2_until(&c, op, arg, op == OBTB_EL2_DPCLK_SET ? OBTB_EL2_DPCLK_STATUS : op, OBTB_EL2_DPCLK_DEADLINE_US, &res);
	e->calls = c.calls;
	e->pending = c.pending;
	e->busy = c.busy;
	if (r) {
		r[0] = res.x1;
		r[1] = res.x2;
		r[2] = res.x3;
	}
	return o;
}

unsigned obtb_el2_hold_for(uint32_t rc0c)
{
	return (rc0c & 3u) != 2u ? OBTB_EL2_LSTX_HOLD_HIGH : OBTB_EL2_LSTX_HOLD_LOW;
}

uint32_t obtb_el2_m3ctrl_for(unsigned lstx_state)
{
	return lstx_state == OBTB_EL2_LSTX_HOLD_LOW ? 2u : 3u;
}

unsigned obtb_el2_stale_hold(unsigned lstx_state)
{
	return lstx_state == OBTB_EL2_LSTX_HOLD_HIGH || lstx_state == OBTB_EL2_LSTX_HOLD_LOW ? lstx_state : OBTB_EL2_LSTX_HOLD_LOW;
}

int obtb_el2_release_plan(int acio_requested, int lstx_done, uint32_t (*rd_rc0c)(void *ctx), void *ctx, unsigned *hold)
{
	*hold = OBTB_EL2_LSTX_HOLD_LOW;
	if (!acio_requested)
		return 0;
	if (lstx_done && rd_rc0c)
		*hold = obtb_el2_hold_for(rd_rc0c(ctx));
	return 1;
}

int obtb_el2_nothing_held(enum obtb_el2_out o, uint64_t x1)
{
	return o == OBTB_EL2_ABSENT || (o == OBTB_EL2_HW && !(x1 & OBTB_EL2_ST_AVAIL));
}

int obtb_el2_hpm_get(struct obtb_el2 *e, uint32_t *word0, uint32_t *byte4, uint32_t *flags, int64_t *st)
{
	uint64_t regs[4];

	regs[0] = OBTB_EL2_FID_HPM_GET;
	regs[1] = e->port;
	regs[2] = 0;
	regs[3] = 0;
	e->hvc(e->ctx, regs);
	e->calls++;
	if (st)
		*st = (int64_t)regs[0];
	if ((int64_t)regs[0] != OBTB_EL2_S_OK)
		return 0;
	if (flags)
		*flags = (uint32_t)(regs[1] & 0xff);
	if (byte4)
		*byte4 = (uint32_t)((regs[1] >> 8) & 0xff);
	if (word0)
		*word0 = (uint32_t)regs[3];
	return 1;
}

int obtb_hpm_want_registry(int el2_ok)
{
	return !el2_ok;
}

enum obtb_hpm_src obtb_hpm_select(int el2_ok, int connected, int reg_ok)
{
	if (el2_ok)
		return connected ? OBTB_HPM_EL2 : OBTB_HPM_NOT_CONNECTED;
	return reg_ok ? OBTB_HPM_REGISTRY : OBTB_HPM_NONE;
}
