/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_irq.c: see tbsvc_irq.h. Pure. */
#include <stddef.h>
#include <stdio.h>
#include "tbsvc_irq.h"

unsigned tbirq_port_of_intid(uint32_t intid)
{
	if (intid < TBIRQ_BASE || intid >= TBIRQ_BASE + TBIRQ_STRIDE * TBIRQ_NPORTS)
		return 0;
	return 1u + (intid - TBIRQ_BASE) / TBIRQ_STRIDE;
}

static int in_list(const uint32_t *l, unsigned n, uint32_t v)
{
	unsigned i;

	for (i = 0; i < n; i++)
		if (l[i] == v)
			return 1;
	return 0;
}

/* the port's 30 vectors in INTID order */
static void port_vectors(const struct tbirq_port_in *p, uint32_t v[TBIRQ_NFWD])
{
	unsigned i;

	for (i = 0; i < TBIRQ_ACIO_N; i++)
		v[i] = p->acio[i];
	for (i = 0; i < TBIRQ_CPU_N; i++)
		v[TBIRQ_OFF_CPU + i] = p->cpu[i];
	v[TBIRQ_OFF_DART] = p->dart[0];
}

static int port_counts_ok(const struct tbirq_port_in *p)
{
	return p->n_acio == TBIRQ_ACIO_N && p->n_cpu == TBIRQ_CPU_N && p->n_dart == TBIRQ_DART_N;
}

int tbirq_plan_build(const struct tbirq_port_in in[TBIRQ_NPORTS], struct tbirq_plan *out)
{
	uint32_t p1[TBIRQ_NFWD], v[TBIRQ_NFWD];
	unsigned n1 = 0, i, k, port;

	if (!in || !out)
		return TBIRQ_E_ARG;
	for (i = 0; i < sizeof *out; i++)
		((uint8_t *)out)[i] = 0;
	/* port 1: the forbidden set is whatever its node lists, complete or not */
	if (in[0].present) {
		const struct tbirq_port_in *q = &in[0];

		for (i = 0; i < q->n_acio && i < TBIRQ_ACIO_N; i++)
			p1[n1++] = q->acio[i];
		for (i = 0; i < q->n_cpu && i < TBIRQ_CPU_N; i++)
			p1[n1++] = q->cpu[i];
		for (i = 0; i < q->n_dart && i < TBIRQ_DART_N; i++)
			p1[n1++] = q->dart[i];
	}
	for (port = 1; port <= TBIRQ_NPORTS; port++) {
		const struct tbirq_port_in *q = &in[port - 1];
		struct tbirq_port_out *o = &out->p[port - 1];
		unsigned first = out->nrows;

		o->port = (uint8_t)port;
		if (!q->present)
			continue;
		o->flags = TBIRQ_F_PRESENT;
		o->n_acio = q->n_acio;
		o->n_cpu = q->n_cpu;
		o->n_dart = q->n_dart;
		if (port == 1)
			continue; /* never enabled: the debug link (TEMPORARY policy; exit: the owner flips it when the debug link moves) */
		if (!q->enabled) {
			o->refused = TBIRQ_REFUSED_DISABLED;
			continue;
		}
		o->flags |= TBIRQ_F_ENABLED;
		if (q->pcie)
			o->flags |= TBIRQ_F_PCIE;
		if (!port_counts_ok(q)) {
			o->refused = TBIRQ_REFUSED_COUNT;
			continue;
		}
		port_vectors(q, v);
		for (i = 0; i < TBIRQ_NFWD && !o->refused; i++) {
			if (in_list(p1, n1, v[i]))
				o->refused = TBIRQ_REFUSED_PORT1;
			else if (in_list(v, i, v[i]))
				o->refused = TBIRQ_REFUSED_DUP;
			else
				for (k = 0; k < first; k++)
					if (out->row[k].vector == v[i])
						o->refused = TBIRQ_REFUSED_DUP;
		}
		if (o->refused)
			continue;
		o->intid_base = tbirq_base(port);
		o->flags |= TBIRQ_F_NHI_FWD;
		o->hpm_intid = o->intid_base + TBIRQ_OFF_HPM;
		if (q->hpm)
			o->flags |= TBIRQ_F_HPM_EV;
		if (q->dp) {
			o->flags |= TBIRQ_F_DP_EV;
			o->dp_intid = o->intid_base + TBIRQ_OFF_DP;
		}
		for (i = 0; i < TBIRQ_NFWD; i++) {
			struct tbirq_row *r = &out->row[out->nrows++];

			r->vector = v[i];
			r->intid = o->intid_base + i;
			r->port = (uint8_t)port;
			r->index = (uint8_t)i;
		}
	}
	return TBIRQ_OK;
}

int tbirq_plan_equal(const struct tbirq_plan *a, const struct tbirq_plan *b)
{
	unsigned i;

	if (a->nrows != b->nrows)
		return 0;
	for (i = 0; i < TBIRQ_NPORTS; i++) {
		const struct tbirq_port_out *x = &a->p[i], *y = &b->p[i];

		if (x->port != y->port || x->flags != y->flags || x->n_acio != y->n_acio || x->n_cpu != y->n_cpu || x->n_dart != y->n_dart ||
		    x->intid_base != y->intid_base || x->hpm_intid != y->hpm_intid || x->dp_intid != y->dp_intid)
			return 0;
	}
	for (i = 0; i < a->nrows; i++)
		if (a->row[i].vector != b->row[i].vector || a->row[i].intid != b->row[i].intid || a->row[i].port != b->row[i].port)
			return 0;
	return 1;
}

int tbirq_spmi_bit(uint32_t cell, struct tbirq_spmi_bit *out)
{
	uint32_t bank = cell >> 5;

	if (!out || bank >= TBIRQ_SPMI_BANKS)
		return -1;
	out->bank = (uint8_t)bank;
	out->enable_off = TBIRQ_SPMI_ENABLE + 4u * bank;
	out->status_off = TBIRQ_SPMI_STATUS + 4u * bank;
	out->mask = 1u << (cell & 31u);
	return 0;
}

int tbirq_spmi_foreign(const uint32_t en[TBIRQ_SPMI_BANKS], const struct tbirq_spmi_bit *own)
{
	unsigned b;

	for (b = 0; b < TBIRQ_SPMI_BANKS; b++) {
		uint32_t w = en[b];

		if (b == own->bank)
			w &= ~own->mask;
		if (w)
			return (int)b + 1;
	}
	return 0;
}

static uint8_t take(int n, unsigned max)
{
	return (uint8_t)(n < 0 ? 0 : (unsigned)n > max ? max + 1u : (unsigned)n); /* more than max: counted as max + 1, the plan refuses it */
}

void tbirq_fill(struct tbirq_port_in in[TBIRQ_NPORTS], tbirq_irqs_fn irqs, void *ctx)
{
	char path[48];
	uint32_t tmp[4];
	unsigned port, b;
	int n;

	for (port = 1; port <= TBIRQ_NPORTS; port++) {
		struct tbirq_port_in *p = &in[port - 1];

		for (b = 0; b < sizeof *p; b++)
			((uint8_t *)p)[b] = 0;
		snprintf(path, sizeof path, "/arm-io/acio%u", port - 1u);
		n = irqs(ctx, path, p->acio, TBIRQ_ACIO_N);
		if (n < 0)
			continue;
		p->present = 1;
		p->enabled = port != 1u;
		p->pcie = port == 2u || port == 3u; /* TB_RC / TB_DART per root since EVENTS-PORTS plan C: apciec1 = port 2, apciec2 = port 3 */
		p->n_acio = take(n, TBIRQ_ACIO_N);
		snprintf(path, sizeof path, "/arm-io/acio-cpu%u", port - 1u);
		p->n_cpu = take(irqs(ctx, path, p->cpu, TBIRQ_CPU_N), TBIRQ_CPU_N);
		snprintf(path, sizeof path, "/arm-io/dart-acio%u", port - 1u);
		p->n_dart = take(irqs(ctx, path, p->dart, TBIRQ_DART_N), TBIRQ_DART_N);
		for (b = 0; b < 4u && !p->hpm; b++) {
			snprintf(path, sizeof path, "/arm-io/nub-spmi-a%u/hpm%u", b, port - 1u);
			p->hpm = irqs(ctx, path, tmp, 4) > 0;
		}
	}
}

int tbirq_rate_note(struct tbirq_rate *r, uint64_t now, uint64_t win, uint32_t max)
{
	if (!r->n || now < r->t0 || now - r->t0 >= win) {
		r->t0 = now;
		r->n = 0;
	}
	if (r->n != 0xffffffffu)
		r->n++;
	return r->n > max;
}

void tbirq_rate_reset(struct tbirq_rate *r)
{
	r->n = 0;
}
