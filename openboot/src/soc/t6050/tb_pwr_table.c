/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tb_pwr_table.c: see tb_pwr_table.h. Pure C99, no libc calls. */
#include "tb_pwr_table.h"
#include "tb_acio_gates.h"
#include "../../tbcore/tbcore_ops.h"

static int starts(const char *s, const char *p)
{
	while (*p)
		if (*s++ != *p++)
			return 0;
	return 1;
}

static int contains(const char *s, const char *w)
{
	for (; *s; s++)
		if (starts(s, w))
			return 1;
	return 0;
}

static int same(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

/* "ATC" + digit + "_" + suffix, or "AUSB" + digit + "_" */
static void mkname(char *buf, unsigned cap, const char *pre, unsigned n, const char *suf)
{
	unsigned k = 0;

	while (*pre && k + 1 < cap)
		buf[k++] = *pre++;
	if (k + 1 < cap)
		buf[k++] = (char)('0' + (n % 10u));
	if (k + 1 < cap)
		buf[k++] = '_';
	while (*suf && k + 1 < cap)
		buf[k++] = *suf++;
	buf[k] = 0;
}

static void copy_name(char *dst, const char *src)
{
	unsigned k = 0;

	while (src[k] && k + 1 < TBP_NAME) {
		dst[k] = src[k];
		k++;
	}
	dst[k] = 0;
}

static int find(const struct tbp_port *t, uint16_t id)
{
	unsigned i;

	for (i = 0; i < t->ndev; i++)
		if (t->dev[i].id == id)
			return (int)i;
	return -1;
}

static int refuse(struct tbp_port *t, int why, const char *dev)
{
	t->why = why;
	copy_name(t->why_dev, dev ? dev : "");
	return why;
}

/* Add `id` and its parents, parents first. Returns the index (>= 0) or -(why). */
static int add(const struct tbp_src *s, struct tbp_port *t, uint16_t id, unsigned depth)
{
	uint64_t ps = 0;
	uint8_t fl = 0;
	uint16_t par[4] = {0, 0, 0, 0};
	uint8_t pix[4];
	unsigned i, np = 0;
	int ix = find(t, id);
	struct tbp_dev *d;

	if (ix >= 0)
		return ix;
	if (depth > TBP_DEPTH)
		return -TBP_W_DEPTH;
	if (s->rec(s->ctx, id, &ps, &fl, par))
		return -TBP_W_REC;
	for (i = 0; i < 4; i++) {
		int r;

		if (!par[i] || par[i] == id)
			continue;
		r = add(s, t, par[i], depth + 1);
		if (r < 0)
			return r;
		pix[np++] = (uint8_t)r;
	}
	if (find(t, id) >= 0) /* a parent chain led back here: a cycle in the records */
		return -TBP_W_DEPTH;
	if (t->ndev >= TBP_MAXDEV)
		return -TBP_W_FULL;
	ix = (int)t->ndev++;
	d = &t->dev[ix];
	d->id = id;
	d->flags = 0;
	d->np = (uint8_t)np;
	for (i = 0; i < 4; i++)
		d->par[i] = i < np ? pix[i] : 0;
	d->ps = ps;
	d->init_v = 0;
	if (s->name(s->ctx, id, d->name, TBP_NAME))
		d->name[0] = 0;
	d->name[TBP_NAME - 1] = 0;
	if (fl & 0x10u) {
		d->flags |= TBP_F_NOPS;
	} else {
		uint32_t v;

		if (s->rd32(s->ctx, ps, &v))
			return -TBP_W_PSREAD;
		d->init_v = v;
		if ((v & 0xffu) == 0xffu)
			d->flags |= TBP_F_WASON;
	}
	return ix;
}

static int in_list(const uint32_t *g, unsigned n, uint16_t id)
{
	unsigned i;

	for (i = 0; g && i < n; i++)
		if (!(g[i] >> 28) && (uint16_t)g[i] == id)
			return 1;
	return 0;
}

int tbp_build(const struct tbp_src *src, const struct tbp_in *in, struct tbp_port *t)
{
	static const char *const phy_suf[3] = {"USB_AON_V", "COMMON", "PHYMXWRAP"};
	static const char *const acio_suf[4] = {"CIO", "CIO_PCIE", "CIO_USB", "CIO_AUSS"};
	static const unsigned dord[4] = {ACIO_D_CIO, ACIO_D_PCIE, ACIO_D_USB, ACIO_D_AUSS};
	char want[TBP_NAME], pa[TBP_NAME], pb[TBP_NAME];
	unsigned i, k, n;

	t->ndev = 0;
	t->why = TBP_OK;
	t->why_dev[0] = 0;
	t->lstx_pa = 0;
	for (k = 0; k < 3; k++)
		t->phy[k] = -1;
	for (k = 0; k < 4; k++)
		t->acio[k] = -1;
	t->port = in ? in->port : 0;
	if (!src || !in || !src->rec || !src->name || !src->rd32 || (in->port != 2 && in->port != 3))
		return refuse(t, TBP_W_ARG, 0);
	n = in->port - 1;
	if (!in->phy_g || in->phy_n < 3 || !in->acio_g || in->acio_npower < 4)
		return refuse(t, TBP_W_MAP, 0);
	for (k = 0; k < 3; k++) {
		int r;

		if (in->phy_g[k] >> 28)
			return refuse(t, TBP_W_MAP, 0);
		r = add(src, t, (uint16_t)in->phy_g[k], 0);
		if (r < 0)
			return refuse(t, -r, 0);
		mkname(want, sizeof want, "ATC", n, phy_suf[k]);
		if (!same(t->dev[r].name, want))
			return refuse(t, TBP_W_NAME, t->dev[r].name);
		t->phy[k] = (int8_t)r;
		t->dev[r].flags |= TBP_F_PHY;
	}
	for (k = 0; k < 4; k++) {
		uint32_t gid;
		int r;

		if (acio_d_gate_id(in->acio_g, in->acio_n, in->acio_npower, dord[k], &gid) != TB_OK || (gid >> 28))
			return refuse(t, TBP_W_MAP, 0);
		r = add(src, t, (uint16_t)gid, 0);
		if (r < 0)
			return refuse(t, -r, 0);
		mkname(want, sizeof want, "ATC", n, acio_suf[k]);
		if (!same(t->dev[r].name, want))
			return refuse(t, TBP_W_NAME, t->dev[r].name);
		t->acio[k] = (int8_t)r;
		t->dev[r].flags |= TBP_F_ACIO;
	}
	/* refusals over the whole closure, the debug link first */
	for (i = 0; i < t->ndev; i++) {
		const struct tbp_dev *d = &t->dev[i];

		for (k = 0; k < 3; k++)
			if (in_list(in->p1_g[k], in->p1_n[k], d->id))
				return refuse(t, TBP_W_PORT1, d->name);
		if (starts(d->name, "ATC0_") || starts(d->name, "AUSB0_"))
			return refuse(t, TBP_W_PORT1, d->name);
	}
	for (i = 0; i < t->ndev; i++) {
		const struct tbp_dev *d = &t->dev[i];

		if (!(d->flags & (TBP_F_NOPS | TBP_F_WASON)) && contains(d->name, "USB_AON"))
			return refuse(t, TBP_W_USBAON, d->name);
	}
	mkname(pa, sizeof pa, "ATC", n, "");
	mkname(pb, sizeof pb, "AUSB", n, "");
	for (i = 0; i < t->ndev; i++) {
		struct tbp_dev *d = &t->dev[i];

		if (!(d->flags & (TBP_F_NOPS | TBP_F_WASON)) && !starts(d->name, pa) && !starts(d->name, pb)) {
			/* owner decision 2026-12-06: AUSS, by its exact name and only as a parent in the ACIO closure, is TB-owned and shared
			 * (reference count over the ports, tb_pwr_engine.h); every other off foreign device still refuses the port */
			if (same(d->name, "AUSS") && !(d->flags & (TBP_F_PHY | TBP_F_ACIO)) && tbp_in_acio_closure(t, i)) {
				d->flags |= TBP_F_SHARED;
				continue;
			}
			return refuse(t, TBP_W_FOREIGN, d->name);
		}
	}
	/* EL2 takes only words that sit at 0x00 at init: an ACIO gate already on, or a word on its way somewhere, belongs to someone else */
	for (k = 0; k < 4; k++)
		if (t->dev[t->acio[k]].flags & TBP_F_WASON)
			return refuse(t, TBP_W_ACIO_ON, t->dev[t->acio[k]].name);
	for (i = 0; i < t->ndev; i++) {
		const struct tbp_dev *d = &t->dev[i];

		if (!(d->flags & (TBP_F_NOPS | TBP_F_WASON | TBP_F_PHY)) && tbp_in_acio_closure(t, i) && (d->init_v & 0xffu) != 0)
			return refuse(t, TBP_W_MOVING, d->name);
	}
	if (!in->has_lstx || in->gpio_size < 4)
		return refuse(t, TBP_W_LSTX, 0);
	{
		uint64_t off = 4ull * (in->lstx_pin & 0xffu);

		if (off > in->gpio_size - 4)
			return refuse(t, TBP_W_LSTX, 0);
		if (in->has_lstx0 && (in->lstx0_pin & 0xffu) == (in->lstx_pin & 0xffu))
			return refuse(t, TBP_W_LSTX, 0);
		t->lstx_pa = in->gpio_base + off;
	}
	return TBP_OK;
}

const char *tbp_why_name(int why)
{
	static const char *const n[TBP_NWHY] = {"ok", "arg", "pmgr-record", "ps-read", "table-full", "depth", "gate-map", "name-mismatch",
						"port1-device", "usb_aon-off", "foreign-off", "lstx-pin", "acio-on", "ps-moving"};

	return why >= 0 && why < (int)TBP_NWHY ? n[why] : "?";
}

int tbp_in_acio_closure(const struct tbp_port *t, unsigned i)
{
	uint32_t in = 0; /* bit per device: in the closure */
	unsigned k, j;

	if (i >= t->ndev)
		return 0;
	for (k = 0; k < 4; k++)
		if (t->acio[k] >= 0)
			in |= 1u << t->acio[k];
	for (j = t->ndev; j-- > 0;) /* children come after their parents: one reverse sweep reaches every ancestor */
		if (in & (1u << j))
			for (k = 0; k < t->dev[j].np; k++)
				in |= 1u << t->dev[j].par[k];
	return (int)((in >> i) & 1u);
}
