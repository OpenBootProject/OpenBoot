/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_hpm.c: TB_HPM_GET handler (see tbsvc_hpm.h). Pure: register copies only. */
#include "tbsvc_hpm.h"

void tbsvc_hpm_set(struct tbsvc_hpm *h, unsigned port, int ok, const uint8_t w[5])
{
	unsigned i;
	struct tbsvc_hpm_snap *p;

	if (port < 2 || port > 3)
		return;
	p = &h->p[port - 2];
	p->valid = 0;
	for (i = 0; i < 5; i++)
		p->w[i] = (ok && w) ? w[i] : 0;
	p->valid = ok ? 1 : 0;
}

void tbsvc_hpm_pack(const struct hpm_med_event *e, struct tbsvc_res *res)
{
	res->r[0] = TBSVC_HPM_F_LIVE | ((uint64_t)e->int_raw[0] << TBSVC_HPM_INT_SHIFT) |
		    ((uint64_t)e->int_raw[1] << (TBSVC_HPM_INT_SHIFT + 8)) | ((uint64_t)e->int_raw[2] << (TBSVC_HPM_INT_SHIFT + 16)) |
		    ((uint64_t)(e->plug_count & 0xffffu) << TBSVC_HPM_PLUG_SHIFT);
	res->r[1] = e->seq;
	res->r[2] = e->data_raw;
}

int tbsvc_hpm_handler(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res)
{
	const struct tbsvc_hpm *h = hctx;
	const struct tbsvc_hpm_snap *p;

	(void)s;
	if (!h || req->port < 2 || req->port > 3)
		return TBSVC_E_INVAL;
	if (h->live && h->live->med && hpm_med_pending(h->live->med, req->port)) {
		struct hpm_med_event e;

		if (hpm_med_get(h->live->med, req->port, &e) == TB_OK) {
			tbsvc_hpm_pack(&e, res);
			return TBSVC_OK;
		}
	}
	p = &h->p[req->port - 2];
	if (!p->valid)
		return TBSVC_E_NODATA;
	res->r[0] = TBSVC_HPM_F_SNAPSHOT | TBSVC_HPM_F_STALE_POSSIBLE | ((uint64_t)p->w[4] << TBSVC_HPM_BYTE4_SHIFT);
	res->r[1] = 0;
	res->r[2] = (uint64_t)p->w[0] | ((uint64_t)p->w[1] << 8) | ((uint64_t)p->w[2] << 16) | ((uint64_t)p->w[3] << 24);
	return TBSVC_OK;
}

int tbsvc_hpm_ack_handler(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res)
{
	const struct tbsvc_hpm *h = hctx;
	uint64_t op = req->a[1], arg = req->a[2];
	int r;

	(void)s;
	if (!h || req->port < 2 || req->port > 3 || op >= TBHPM_NOPS)
		return TBSVC_E_INVAL;
	if (!h->live || !h->live->med || !h->live->op)
		return TBSVC_E_NOSYS;
	if (op == TBHPM_OP_ACK) {
		if (arg > 0xffffffffull)
			return TBSVC_E_INVAL;
		r = hpm_med_ack(h->live->med, req->port, (uint32_t)arg);
		res->r[0] = hpm_med_pending(h->live->med, req->port);
		return r == TB_OK ? TBSVC_OK : TBSVC_E_INVAL;
	}
	if (op != TBHPM_OP_SERVICE && op != TBHPM_OP_LOWER && op != TBHPM_OP_STAT && arg != 0)
		return TBSVC_E_INVAL;
	return h->live->op(h->live->ctx, req->port, (unsigned)op, arg, res);
}
