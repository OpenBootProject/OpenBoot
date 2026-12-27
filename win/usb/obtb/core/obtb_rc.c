/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_rc: see obtb_rc.h. */
#include <string.h>
#include "obtb_rc.h"
#include "obtb_el2.h"

#define LOG(rc, ...) (rc)->io->log((rc)->io->ctx, __VA_ARGS__)
#define P0R(rc, o) (rc)->io->p0_rd((rc)->io->ctx, (o))
#define P0W(rc, o, v) (rc)->io->p0_wr((rc)->io->ctx, (o), (v))

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

int obtb_rc_parse_tunables(const uint8_t *b, uint32_t len, struct obtb_rc_rec *out, unsigned max, unsigned *n)
{
	unsigned i, cnt;

	*n = 0;
	if (len % 24u)
		return OBTB_RC_E_ARG;
	cnt = len / 24u;
	if (cnt > max)
		return OBTB_RC_E_ARG;
	for (i = 0; i < cnt; i++) {
		const uint8_t *r = b + 24u * i;

		if (le32(r + 4) != 4 || le32(r + 12) || le32(r + 20) || (le32(r) & 3u))
			return OBTB_RC_E_ARG;
		out[i].off = le32(r);
		out[i].mask = le32(r + 8);
		out[i].value = le32(r + 16);
	}
	*n = cnt;
	return 0;
}

void obtb_rc_init(struct obtb_rc *rc, const struct obtb_rc_io *io)
{
	memset(rc, 0, sizeof *rc);
	rc->io = io;
}

int obtb_rc_renew(struct obtb_rc *rc, const struct obtb_rc_io *io)
{
	if (rc->gate || rc->dart || rc->port || rc->msi)
		return OBTB_RC_E_STATE;
	obtb_rc_init(rc, io);
	return 0;
}

/* poll until (rd() & mask) == want, ceiling us; returns the elapsed time or -1 */
static int64_t wait_bits(struct obtb_rc *rc, uint32_t (*rd)(struct obtb_rc *, uint32_t), uint32_t off, uint32_t mask, uint32_t want, uint32_t us)
{
	uint64_t t0 = rc->io->now_us(rc->io->ctx), t;

	for (;;) {
		if ((rd(rc, off) & mask) == want)
			return (int64_t)(rc->io->now_us(rc->io->ctx) - t0);
		t = rc->io->now_us(rc->io->ctx);
		if (t - t0 >= us)
			return -1;
		rc->io->pause_us(rc->io->ctx, OBTB_RC_POLL_US); /* poll interval of a bounded wait (ceiling us) */
	}
}

static uint32_t rd_p0(struct obtb_rc *rc, uint32_t off) { return P0R(rc, off); }

static int fail(struct obtb_rc *rc, int code, const char *stage)
{
	if (!rc->port) { /* before the first page-0 access the block may be unclocked or untrapped: no register dump */
		LOG(rc, "obtb: TBV RC FAIL stage=%s code=%d", stage, code);
		return code;
	}
	LOG(rc, "obtb: TBV RC FAIL stage=%s code=%d p0 804=%08x 100=%08x 208=%08x 80=%08x", stage, code, (unsigned)P0R(rc, OBTB_RC_P0_STATUS),
	    (unsigned)P0R(rc, OBTB_RC_P0_INTSTAT), (unsigned)P0R(rc, OBTB_RC_P0_LINKSTS), (unsigned)P0R(rc, OBTB_RC_P0_LTSSM));
	return code;
}

int obtb_rc_up(struct obtb_rc *rc)
{
	const struct obtb_rc_io *io = rc->io;
	unsigned i;
	int64_t t;
	uint64_t t_link;
	uint32_t id = 0;
	uint64_t t_id0;

	if (rc->gate || rc->dart || rc->port || rc->msi)
		return OBTB_RC_E_STATE;
	if (io->el2_rc(io->ctx, OBTB_EL2_RC_PCIE, 1)) /* the EL2 call logs its status */
		return fail(rc, OBTB_RC_E_GATE, "gate");
	rc->gate = 1;
	if (io->el2_dart(io->ctx, OBTB_EL2_DART_INSTALL))
		return fail(rc, OBTB_RC_E_DART, "dart");
	rc->dart = 1;
	/* page 0: the ADT tunables, then PERST off, port enable */
	rc->port = 1; /* from the first page-0 write on, down owes the port sequence */
	for (i = 0; i < rc->ncfg; i++)
		P0W(rc, rc->cfg[i].off, (P0R(rc, rc->cfg[i].off) & ~rc->cfg[i].mask) | rc->cfg[i].value);
	P0W(rc, OBTB_RC_P0_PERST, P0R(rc, OBTB_RC_P0_PERST) | 1u);
	P0W(rc, OBTB_RC_P0_PORTEN, P0R(rc, OBTB_RC_P0_PORTEN) | 1u);
	if (wait_bits(rc, rd_p0, OBTB_RC_P0_STATUS, 1u, 1u, OBTB_RC_PORT_US) < 0)
		return fail(rc, OBTB_RC_E_PORT, "port-enable");
	P0W(rc, OBTB_RC_P0_PORTEN, P0R(rc, OBTB_RC_P0_PORTEN) & ~0x100u);
	/* root port config space */
	for (i = 0; i < rc->nrp; i++)
		io->rp_wr(io->ctx, rc->rp[i].off, (io->rp_rd(io->ctx, rc->rp[i].off) & ~rc->rp[i].mask) | rc->rp[i].value);
	P0W(rc, OBTB_RC_P0_INTSTAT, OBTB_RC_INT_VAL);
	P0W(rc, OBTB_RC_P0_INTMASK_CLR, OBTB_RC_INT_VAL);
	io->rp_wr(io->ctx, OBTB_RC_RP_BUSNUM, OBTB_RC_RP_BUSES);
	P0W(rc, OBTB_RC_P0_RESET_A, 0);
	if (wait_bits(rc, rd_p0, OBTB_RC_P0_RESET_B, 1u, 0u, OBTB_RC_PORT_US) < 0)
		return fail(rc, OBTB_RC_E_RESET, "reset-release");
	P0W(rc, OBTB_RC_P0_LTSSM, P0R(rc, OBTB_RC_P0_LTSSM) | 1u);
	t_link = io->now_us(io->ctx);
	for (;;) {
		if ((P0R(rc, OBTB_RC_P0_INTSTAT) & OBTB_RC_INT_LINK) || (P0R(rc, OBTB_RC_P0_LINKSTS) & 1u))
			break;
		if (io->now_us(io->ctx) - t_link >= OBTB_RC_LINK_US)
			return fail(rc, OBTB_RC_E_LINK, "link");
		io->pause_us(io->ctx, OBTB_RC_POLL_US); /* poll interval of a bounded wait (ceiling OBTB_RC_LINK_US) */
	}
	rc->link_us = (uint32_t)(io->now_us(io->ctx) - t_link);
	if (io->el2_rc(io->ctx, OBTB_EL2_RC_MSI, 1))
		return fail(rc, OBTB_RC_E_MSI, "msi");
	rc->msi = 1;
	t_id0 = io->now_us(io->ctx);
	for (;;) {
		id = io->cfg_id(io->ctx, 1, 0);
		if (id != 0xffffffffu && id != 0xffff0001u && (id & 0xffffu) != 0x0001u)
			break;
		if (io->now_us(io->ctx) - t_id0 >= OBTB_RC_ID_US)
			return fail(rc, OBTB_RC_E_ID, "bus1");
		io->pause_us(io->ctx, 1000); /* poll interval of a bounded wait (ceiling OBTB_RC_ID_US) */
	}
	rc->id_us = (uint32_t)(io->now_us(io->ctx) - t_id0);
	rc->id10 = id;
	t = (int64_t)rc->link_us;
	LOG(rc, "obtb: TBV RC PASS link_us=%ld 1:0:0=%04x:%04x id_us=%u 0:0:0=%08x", (long)t, (unsigned)(id & 0xffff), (unsigned)(id >> 16), rc->id_us,
	    (unsigned)io->rp_rd(io->ctx, 0));
	return 0;
}

int obtb_rc_down(struct obtb_rc *rc)
{
	const struct obtb_rc_io *io = rc->io;
	int first = 0, r;

	if (rc->msi) {
		r = io->el2_rc(io->ctx, OBTB_EL2_RC_MSI, 0);
		if (r && !first)
			first = r;
		rc->msi = 0;
	}
	if (rc->port) { /* the `tb off` root port sequence (kext disablePortHardware order, without its polls) */
		P0W(rc, OBTB_RC_P0_INTSTAT_CLR, 0x4000u);
		P0W(rc, OBTB_RC_P0_LTSSM, P0R(rc, OBTB_RC_P0_LTSSM) & ~1u);
		P0W(rc, OBTB_RC_P0_INTSTAT_CLR, 0xffffffffu);
		P0W(rc, OBTB_RC_P0_INTSTAT, 0xffffffffu);
		P0W(rc, OBTB_RC_P0_RESET_A, P0R(rc, OBTB_RC_P0_RESET_A) | 1u);
		P0W(rc, OBTB_RC_P0_PERST, P0R(rc, OBTB_RC_P0_PERST) & ~1u);
		P0W(rc, OBTB_RC_P0_PORTEN, P0R(rc, OBTB_RC_P0_PORTEN) & ~1u);
		rc->port = 0;
	}
	if (rc->dart) {
		r = io->el2_dart(io->ctx, OBTB_EL2_DART_REMOVE);
		if (r && !first)
			first = r;
		rc->dart = 0;
	}
	if (rc->gate) {
		r = io->el2_rc(io->ctx, OBTB_EL2_RC_PCIE, 0);
		if (r && !first)
			first = r;
		rc->gate = 0;
	}
	LOG(rc, "obtb: TBV RC DOWN r=%d", first);
	return first;
}
