/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_hpm_job.c: see tbsvc_hpm_job.h. */
#include <string.h>
#include "tbsvc_hpm_job.h"

static struct hpmj_port *jp(struct hpmj *j, unsigned port)
{
	return hpm_med_port_ok(port) ? &j->p[port - HPM_MED_PORT_FIRST] : NULL;
}

/* One register transfer asked by the mediator: answered from the record when this repeat has reached a transfer that finished earlier in the job
 * (the same register, direction and length, or it is a programming error), else begun (once) and HPM_MED_PENDING. */
static int xfer(struct hpmj *j, unsigned port, int write, uint8_t reg, const uint8_t *wbuf, uint8_t *rbuf, unsigned len)
{
	struct hpmj_port *p = jp(j, port);
	int r;

	if (!p || !len || len > sizeof p->cur.data)
		return TB_ERR_INVAL;
	if (p->cursor < p->n) {
		const struct hpmj_rec *e = &p->rec[p->cursor];

		if (e->reg != reg || e->write != (write ? 1u : 0u) || e->len != len)
			return TB_ERR_INVAL; /* the mediator's sequence changed between two repeats: not possible with a deterministic mediator */
		p->cursor++;
		if (!write && e->rc == TB_OK)
			memcpy(rbuf, e->data, len);
		return e->rc;
	}
	if (p->n >= HPMJ_STEPS)
		return TB_ERR_INVAL;
	if (!p->active) {
		r = j->x.begin(j->x.ctx, port, write, reg, wbuf, len);
		if (r != TB_OK)
			return r; /* refused: the mediator maps it to an error and the job ends */
		p->cur.reg = reg;
		p->cur.write = write ? 1u : 0u;
		p->cur.len = (uint8_t)len;
		p->cur.rc = 0;
		p->active = 1;
	}
	return HPM_MED_PENDING;
}

static int bus_rd(void *ctx, unsigned port, uint8_t reg, uint8_t *buf, unsigned len)
{
	return xfer((struct hpmj *)ctx, port, 0, reg, NULL, buf, len);
}

static int bus_wr(void *ctx, unsigned port, uint8_t reg, const uint8_t *buf, unsigned len)
{
	return xfer((struct hpmj *)ctx, port, 1, reg, buf, NULL, len);
}

void hpmj_init(struct hpmj *j, const struct hpmj_xfer *x)
{
	memset(j, 0, sizeof *j);
	j->x = *x;
	j->bus.ctx = j;
	j->bus.read_reg = bus_rd;
	j->bus.write_reg = bus_wr;
}

const struct hpm_med_bus *hpmj_bus(struct hpmj *j)
{
	return &j->bus;
}

void hpmj_abort(struct hpmj *j, unsigned port)
{
	struct hpmj_port *p = jp(j, port);

	if (p)
		memset(p, 0, sizeof *p);
}

unsigned hpmj_visits(const struct hpmj *j, unsigned port)
{
	return hpm_med_port_ok(port) ? j->p[port - HPM_MED_PORT_FIRST].visits : 0;
}

int hpmj_visit(struct hpmj *j, struct hpm_med *m, unsigned port, hpmj_fn fn)
{
	struct hpmj_port *p = jp(j, port);
	int r;

	if (!p)
		return HPM_MED_ERR_REFUSED;
	p->visits++;
	for (;;) {
		p->cursor = 0;
		r = fn(m, port);
		if (r != HPM_MED_PENDING) {
			hpmj_abort(j, port); /* done: the next visit is a new job */
			return r;
		}
		if (!p->active) { /* PENDING without a transfer under way: the mediator and the bus disagree; end the job instead of spinning */
			hpmj_abort(j, port);
			return HPM_MED_ERR_BUS;
		}
		r = j->x.step(j->x.ctx, port, p->cur.data);
		if (r > 0)
			return HPM_MED_PENDING; /* one action done, the transfer goes on */
		p->cur.rc = r < 0 ? r : TB_OK;
		p->rec[p->n++] = p->cur;
		p->active = 0;
		/* the transfer ended: repeat at once; the next transfer is begun and gets its first action in this visit too, then the visit ends */
	}
}
