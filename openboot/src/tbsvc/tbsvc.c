/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc.c: dispatcher of the EL2 TB service (see tbsvc.h). Pure: no MMIO, no timer, no wait, no global. */
#include "tbsvc.h"

void tbsvc_init(struct tbsvc *s, const struct tb_ops *ops, const struct tbsvc_tabs *tabs, const struct tbsvc_plat *plat)
{
	unsigned i;

	s->ops = ops;
	s->tabs = tabs;
	s->plat.ctx = plat ? plat->ctx : 0;
	s->plat.lock = plat ? plat->lock : 0;
	s->plat.unlock = plat ? plat->unlock : 0;
	for (i = 0; i < TBSVC_NCALLS; i++) {
		s->handler[i] = 0;
		s->hctx[i] = 0;
		s->count[i] = 0;
	}
	for (i = 0; i <= TBSVC_NPORTS; i++)
		s->state[i] = 0;
	s->refused = 0;
	s->refused_port1 = 0;
}

int tbsvc_register(struct tbsvc *s, enum tbsvc_call call, tbsvc_handler_fn h, void *hctx)
{
	if ((unsigned)call >= TBSVC_NCALLS)
		return TBSVC_E_INVAL;
	s->handler[call] = h;
	s->hctx[call] = hctx;
	return TBSVC_OK;
}

void tbsvc_state_set(struct tbsvc *s, unsigned port, uint16_t set, uint16_t clear)
{
	if (port < 2 || port > TBSVC_NPORTS)
		return;
	s->state[port] = (uint16_t)((s->state[port] & ~clear) | set);
}

uint16_t tbsvc_state_get(const struct tbsvc *s, unsigned port)
{
	return (port >= 1 && port <= TBSVC_NPORTS) ? s->state[port] : 0;
}

int tbsvc_access_check(const struct tbsvc *s, unsigned who, uint64_t pa, uint64_t len, unsigned acc,
		       const struct tbsvc_win **hit)
{
	return tbsvc_allow_check(s->tabs, s->state, who, pa, len, acc, hit);
}

static int64_t finish(int status, uint64_t r[4], const struct tbsvc_res *res)
{
	r[0] = (uint64_t)(int64_t)status;
	r[1] = res ? res->r[0] : 0;
	r[2] = res ? res->r[1] : 0;
	r[3] = res ? res->r[2] : 0;
	return status;
}

int64_t tbsvc_dispatch(struct tbsvc *s, uint64_t fid, const uint64_t a[4], uint64_t r[4])
{
	struct tbsvc_req req;
	struct tbsvc_res res = {{0, 0, 0}};
	unsigned call, i;
	int st;

	if (!tbsvc_fid_is_ours(fid)) {
		s->refused++;
		return finish(TBSVC_E_NOSYS, r, 0);
	}
	call = (unsigned)(fid - TBSVC_FID_BASE);
	req.call = call;
	req.port = 0;
	for (i = 0; i < 4; i++)
		req.a[i] = a[i];

	if (call != TBSVC_CALL_MON) { /* the debug link is refused here, before any handler or table is consulted */
		st = tbsvc_port_check(a[0]);
		if (st != TBSVC_OK) {
			s->refused++;
			if (st == TBSVC_E_PORT1)
				s->refused_port1++;
			return finish(st, r, 0);
		}
		req.port = (uint32_t)a[0];
	}
	if (call == TBSVC_CALL_HPM_CMD) { /* 4CC allow-list; the payload is the handler's to validate */
		st = tbsvc_hpm_cmd_check(s->tabs, req.port, (uint32_t)a[1]);
		if (st != TBSVC_OK || a[1] >> 32) {
			s->refused++;
			return finish(st != TBSVC_OK ? st : TBSVC_E_INVAL, r, 0);
		}
	}
	if (!s->handler[call]) {
		s->refused++;
		return finish(TBSVC_E_NOSYS, r, 0);
	}
	if (s->plat.lock)
		s->plat.lock(s->plat.ctx);
	s->count[call]++;
	st = s->handler[call](s, s->hctx[call], &req, &res);
	if (s->plat.unlock)
		s->plat.unlock(s->plat.ctx);
	return finish(st, r, &res);
}
