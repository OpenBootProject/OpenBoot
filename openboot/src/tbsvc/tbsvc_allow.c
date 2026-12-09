/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_allow.c: the pure allow-list checks (see tbsvc_allow.h). */
#include "tbsvc_allow.h"

static int overlaps(uint64_t a, uint64_t alen, uint64_t b, uint64_t blen)
{
	return a < b + blen && b < a + alen;
}

int tbsvc_port_check(uint64_t port)
{
	if (port == TBSVC_PORT_DEBUG)
		return TBSVC_E_PORT1;
	if (port < 2 || port > TBSVC_NPORTS)
		return TBSVC_E_INVAL;
	return TBSVC_OK;
}

int tbsvc_allow_check(const struct tbsvc_tabs *t, const uint16_t *state, unsigned who, uint64_t pa, uint64_t len,
		      unsigned acc, const struct tbsvc_win **hit)
{
	unsigned i;
	const struct tbsvc_win *inside = 0;
	int pre_bad = 0;

	if (hit)
		*hit = 0;
	if (len == 0 || pa + len < pa || !t || !state || (acc & ~(TBSVC_ACC_R | TBSVC_ACC_W)) || acc == 0)
		return TBSVC_E_INVAL;

	for (i = 0; i < t->nwin; i++) { /* (1) the debug link first, whatever else matches */
		const struct tbsvc_win *w = &t->win[i];
		if ((w->port == TBSVC_PORT_DEBUG || w->owner == TBSVC_OWN_DENY) && overlaps(pa, len, w->base, w->size))
			return TBSVC_E_PORT1;
	}
	for (i = 0; i < t->nsub; i++) { /* (2) never-accessed sub-ranges */
		const struct tbsvc_sub *s = &t->sub[i];
		if ((s->acc & acc) && overlaps(pa, len, s->base, s->size))
			return TBSVC_E_DENIED;
	}
	for (i = 0; i < t->nwin; i++) {
		const struct tbsvc_win *w = &t->win[i];
		uint16_t need, have;

		if (!overlaps(pa, len, w->base, w->size))
			continue;
		if (who == TBSVC_WHO_GUEST && w->owner == TBSVC_OWN_EL2) /* (4), also when only one of two overlapping rows is EL2's */
			return TBSVC_E_DENIED;
		if (pa >= w->base && pa + len <= w->base + w->size && !inside)
			inside = w;
		need = (acc & TBSVC_ACC_W) ? w->pre_w : w->pre_r;
		have = (w->port <= TBSVC_NPORTS) ? state[w->port] : 0;
		if (need & ~have)
			pre_bad = 1;
	}
	if (!inside) /* (3) default deny; a range that straddles two windows is not inside one */
		return TBSVC_E_NOWINDOW;
	if (hit)
		*hit = inside;
	return pre_bad ? TBSVC_E_PRECOND : TBSVC_OK;
}

int tbsvc_hpm_cmd_check(const struct tbsvc_tabs *t, unsigned port, uint32_t fourcc)
{
	unsigned i;
	int r = tbsvc_port_check(port);

	if (r != TBSVC_OK)
		return r;
	if (!t)
		return TBSVC_E_INVAL;
	for (i = 0; i < t->nhpm; i++) {
		const struct tbsvc_hpm4cc *h = &t->hpm[i];
		if (h->fourcc == fourcc && (h->port == 0 || h->port == port))
			return h->enabled ? TBSVC_OK : TBSVC_E_DENIED;
	}
	return TBSVC_E_DENIED;
}

const struct tbsvc_tabs *tbsvc_default_tabs(void)
{
	return &tbsvc_tabs_default;
}
