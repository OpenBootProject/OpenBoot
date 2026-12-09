/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* dp_seq.c: see dp_seq.h. C99, no globals (constant tables only). */
#include <string.h>
#include "dp_seq.h"


/* dfpShift[P] = {8, 0, 4, 12, 16}, table (PROVEN) */
static const uint8_t k_dfp_shift[5] = { 8, 0, 4, 12, 16 };
/* pclkForConnection table {1,1,2,3,4} for DFP port 0..4 (PROVEN) */
static const uint8_t k_pclk_for_dfp[5] = { 1, 1, 2, 3, 4 };
/* ATC window bases (INFERRED from the ADT PA list, see dp_seq.h) */
static const uint64_t k_atc_base[3] = { 0, 0x2a8000000ull, 0x380000000ull };
static const uint32_t k_dpin_off[TB_DP_NDPIN] = { 0x1e50000u, 0x1e58000u, 0x1e68000u, 0x1e70000u };
#define XBAR_OFF 0x324c000ull

uint64_t tb_dp_dpxbar_pa(unsigned atc)
{
	return (atc == 1 || atc == 2) ? k_atc_base[atc] + XBAR_OFF : 0;
}

uint64_t tb_dp_dpin_pa(unsigned atc, unsigned k)
{
	return ((atc == 1 || atc == 2) && k < TB_DP_NDPIN) ? k_atc_base[atc] + k_dpin_off[k] : 0;
}

unsigned tb_dp_pclk_for_dfp(unsigned p) { return p < 5 ? k_pclk_for_dfp[p] : 0xffu; }

int tb_dp_rate_is_uhbr(unsigned c) { return c == 0x81 || c == 0x82 || c == 0x84; }

static void rmw(const struct tb_ops *o, uint64_t base, uint32_t off, uint32_t mask, uint32_t val)
{
	o->write32(o->ctx, base + off, (o->read32(o->ctx, base + off) & ~mask) | (val & mask));
}

/* ------------------------------------------------------------------ dpin */
int tb_dpin_init(struct tb_dpin *d, const struct tb_ops *ops, const struct tb_dpin_hooks *h,
		 uint64_t base, unsigned atc, unsigned k)
{
	if (!d || !ops || !ops->read32 || !ops->write32 || !ops->poll32 || !h || !h->start_using_tunnel ||
	    !h->open_phy_tunnel || !h->stop_using_tunnel || !h->close_phy_tunnel)
		return TB_ERR_INVAL;
	if (atc != 1 && atc != 2) return TB_ERR_INVAL; /* atc0 = debug link; atc3 has no dpin */
	if (k >= TB_DP_NDPIN || !base) return TB_ERR_INVAL;
	memset(d, 0, sizeof *d);
	d->ops = ops; d->hooks = h; d->base = base; d->atc = (uint8_t)atc; d->k = (uint8_t)k;
	return TB_OK;
}

int tb_dpin_registers_accessible(const struct tb_dpin *d) { return d->tunnel_use != 0; }

int tb_dpin_tunnel_acquire(struct tb_dpin *d)
{
	const struct tb_ops *o = d->ops;
	int r;

	if (d->tunnel_use == 0xffffffffu) return TB_DP_ERR_BUSY;
	d->tunnel_use++; /* macOS increments first */
	if (d->tunnel_use > 1) return TB_OK;
	r = d->hooks->start_using_tunnel(d->hooks->ctx);
	if (r) goto fail;
	r = d->hooks->open_phy_tunnel(d->hooks->ctx, d->k ? 2u : 1u); /* option */
	if (r) { d->hooks->stop_using_tunnel(d->hooks->ctx); goto fail; }
	rmw(o, d->base, TB_DPIN_IRQ_ENABLE, 3, 3); /* "enabling ACIO_BRIDGES interrupts" */
	return TB_OK;
fail:
	d->tunnel_use--;
	return r;
}

int tb_dpin_tunnel_release(struct tb_dpin *d)
{
	if (d->tunnel_use == 0) return TB_DP_ERR_BUSY;
	if (d->tunnel_use == 1) {
		rmw(d->ops, d->base, TB_DPIN_IRQ_ENABLE, 3, 0); /* while the count still holds registers open */
		d->hooks->stop_using_tunnel(d->hooks->ctx);
		d->hooks->close_phy_tunnel(d->hooks->ctx);
		d->hpd = 0; d->active = 0;
	}
	d->tunnel_use--;
	return TB_OK;
}

int tb_dpin_make_active(struct tb_dpin *d, int active)
{
	const struct tb_ops *o = d->ops;
	uint32_t want = active ? 0u : 1u; /* DPTX_INACTIVE = !active */
	int r;

	if (!tb_dpin_registers_accessible(d)) return TB_DP_ERR_NOTUNNEL;
	if (active && !(o->read32(o->ctx, d->base + TB_DPIN_HPD_STATUS) & TB_DPIN_HPD_LEVEL))
		return TB_DP_ERR_NOHPD;
	rmw(o, d->base, TB_DPIN_INACTIVE, 1, want);
	r = o->poll32(o->ctx, d->base + TB_DPIN_INACTIVE_ACK, 1, want, TB_DPIN_ACK_TIMEOUT_US);
	if (r != TB_OK) {
		if (active && !(o->read32(o->ctx, d->base + TB_DPIN_HPD_STATUS) & TB_DPIN_HPD_LEVEL))
			return TB_DP_ERR_NOHPD;
		return TB_DP_ERR_NOACK;
	}
	d->active = (uint8_t)(active != 0);
	return TB_OK;
}

int tb_dpin_irq(struct tb_dpin *d, struct tb_dpin_event *ev)
{
	const struct tb_ops *o = d->ops;
	uint32_t s4a, s0 = 0, s4b = 0;
	int i, stable = 0;

	if (!tb_dpin_registers_accessible(d)) return TB_DP_ERR_NOTUNNEL;
	s4a = o->read32(o->ctx, d->base + TB_DPIN_IRQ_STATUS);
	for (i = 0; i < 8; i++) { /* macOS loops until two 0x04 reads agree; bounded here */
		s0 = o->read32(o->ctx, d->base + TB_DPIN_HPD_STATUS);
		s4b = o->read32(o->ctx, d->base + TB_DPIN_IRQ_STATUS);
		if (s4b == s4a) { stable = 1; break; }
		s4a = s4b;
	}
	if (!stable) return TB_ERR_TIMEOUT;
	o->write32(o->ctx, d->base + TB_DPIN_IRQ_STATUS, s4b); /* W1C by write-back */
	if (s4b & TB_DPIN_IRQ_LVLCHG)
		o->write32(o->ctx, d->base + TB_DPIN_HPD_STATUS, s0);
	if (ev) {
		memset(ev, 0, sizeof *ev);
		ev->hpd = (s0 & TB_DPIN_HPD_LEVEL) ? 1 : 0;
		ev->plug = (s0 & TB_DPIN_HPD_PLUG) ? 1 : 0;
		ev->unplug = (s0 & TB_DPIN_HPD_UNPLUG) ? 1 : 0;
		ev->lvlchg = (s4b & TB_DPIN_IRQ_LVLCHG) ? 1 : 0;
		ev->irq_hpd = (s4b & TB_DPIN_IRQ_IRQHPD) ? 1 : 0;
		ev->hpd_changed = ev->hpd != d->hpd; /* vs cached level */
	}
	d->hpd = (s0 & TB_DPIN_HPD_LEVEL) ? 1 : 0;
	return TB_OK;
}

/* ------------------------------------------------------------------ dpxbar */
int tb_dpxbar_init(struct tb_dpxbar *x, const struct tb_ops *ops, uint64_t base, unsigned atc)
{
	if (!x || !ops || !ops->read32 || !ops->write32 || !ops->delay_us || !base) return TB_ERR_INVAL;
	if (atc != 1 && atc != 2) return TB_ERR_INVAL;
	memset(x, 0, sizeof *x);
	x->ops = ops; x->base = base; x->atc = (uint8_t)atc;
	return TB_OK; /* no power / clock / tunable step exists */
}

void tb_dpxbar_pclk_ready(struct tb_dpxbar *x, unsigned pclk, int on)
{
	if (pclk < 1 || pclk > 4) return;
	if (on) x->pclk_ready |= (uint8_t)(1u << (pclk - 1)); else x->pclk_ready &= (uint8_t)~(1u << (pclk - 1));
}

unsigned tb_dpxbar_mux_select(unsigned n, unsigned p) { return n <= 3 ? (n << 1) | (p & 1) : n + 4; }

static int xbar_gate(const struct tb_dpxbar *x, const struct tb_dpin *d, unsigned n, unsigned p)
{
	if (!d || d->atc != x->atc) return TB_ERR_INVAL;
	if (n >= TB_DP_NUFP || p >= 2) return TB_ERR_INVAL;
	if (!tb_dpin_registers_accessible(d)) return TB_DP_ERR_NOTUNNEL;
	return TB_OK;
}

int tb_dpxbar_connect(struct tb_dpxbar *x, const struct tb_dpin *d, unsigned n, unsigned p)
{
	const struct tb_ops *o = x->ops;
	uint32_t mux;
	int r = xbar_gate(x, d, n, p);

	if (r) return r;
	mux = tb_dpxbar_mux_select(n, p) & 0xf;
	/* table of: (register, shift) pairs per DFP port P = K+1 (DFP 0 = PHY is not ours) */
	switch (d->k + 1u) {
	case 1: rmw(o, x->base, TB_XBAR_MUX0, 0xfu << 12, mux << 12); rmw(o, x->base, TB_XBAR_MUX0, 0xfu << 0, mux << 0); break;
	case 2: rmw(o, x->base, TB_XBAR_MUX0, 0xfu << 16, mux << 16); rmw(o, x->base, TB_XBAR_MUX0, 0xfu << 4, mux << 4); break;
	case 3: rmw(o, x->base, TB_XBAR_MUX0, 0xfu << 28, mux << 28); rmw(o, x->base, TB_XBAR_MUX0, 0xfu << 24, mux << 24); break;
	case 4: rmw(o, x->base, TB_XBAR_MUX1, 0xfu << 4, mux << 4); rmw(o, x->base, TB_XBAR_MUX1, 0xfu << 0, mux << 0); break;
	default: return TB_ERR_INVAL; 
	}
	return TB_OK;
}

int tb_dpxbar_bring_up_nodelay(struct tb_dpxbar *x, const struct tb_dpin *d, unsigned n, unsigned p, unsigned rate)
{
	const struct tb_ops *o = x->ops;
	unsigned dfp, pclk, sel;
	uint32_t ufp_bit, dfp_bit;
	int r = xbar_gate(x, d, n, p);

	if (r) return r;
	dfp = d->k + 1u;
	pclk = tb_dp_pclk_for_dfp(dfp);
	if (pclk < 1 || pclk > 4) return TB_ERR_INVAL;
	if (!(x->pclk_ready & (1u << (pclk - 1)))) return TB_DP_ERR_NOPCLK;
	sel = 2 * (pclk - 1) + 1;
	ufp_bit = 1u << (2 * n + p);
	dfp_bit = 1u << k_dfp_shift[dfp];

	/* steps 2-3: release resets, check the status is clear (warn only) */
	rmw(o, x->base, TB_XBAR_RST_UFP_A, ufp_bit, 0);
	rmw(o, x->base, TB_XBAR_RST_UFP_B, ufp_bit, 0);
	rmw(o, x->base, TB_XBAR_RST_DFP, dfp_bit, 0);
	o->delay_us(o->ctx, 1);
	if (o->read32(o->ctx, x->base + TB_XBAR_STATUS_A) & ufp_bit) x->warnings++;
	if (o->read32(o->ctx, x->base + TB_XBAR_STATUS_B) & ufp_bit) x->warnings++;
	if (o->read32(o->ctx, x->base + TB_XBAR_STATUS_C) & dfp_bit) x->warnings++;
	/* steps 4-10 */
	rmw(o, x->base, TB_XBAR_UFP_B, ufp_bit, ufp_bit);
	rmw(o, x->base, TB_XBAR_PCLK_SEL_UFP, 7u << (3 * (2 * n + p)), sel << (3 * (2 * n + p)));
	rmw(o, x->base, TB_XBAR_PCLK_SEL_DFP, 7u << k_dfp_shift[dfp], sel << k_dfp_shift[dfp]);
	rmw(o, x->base, TB_XBAR_UHBR, 1u << (pclk - 1), tb_dp_rate_is_uhbr(rate) ? 1u << (pclk - 1) : 0);
	rmw(o, x->base, TB_XBAR_UFP_EN, ufp_bit, ufp_bit);
	rmw(o, x->base, TB_XBAR_PCLK_A(pclk), ufp_bit, ufp_bit);
	rmw(o, x->base, TB_XBAR_PCLK_B(pclk), dfp_bit, dfp_bit);
	rmw(o, x->base, TB_XBAR_DFP_EN, dfp_bit, dfp_bit);
	rmw(o, x->base, TB_XBAR_UFP_C, ufp_bit, ufp_bit);
	if (x->cycle_slip_wa) { /* step 11: off by default */
		rmw(o, x->base, TB_XBAR_PCLK_A(pclk), ufp_bit, 0);
		o->delay_us(o->ctx, 1);
		rmw(o, x->base, TB_XBAR_PCLK_A(pclk), ufp_bit, ufp_bit);
	}
	return TB_OK;
}

int tb_dpxbar_bring_up(struct tb_dpxbar *x, const struct tb_dpin *d, unsigned n, unsigned p, unsigned rate)
{
	const struct tb_ops *o = x->ops;
	int r = tb_dpxbar_bring_up_nodelay(x, d, n, p, rate);

	if (r) return r;
	o->delay_us(o->ctx, 5000); /* 5 ms settle in the bring-up sequence, step 12 (macOS IOSleep(5), a blind sleep) */
	return TB_OK;
}

int tb_dpxbar_take_down(struct tb_dpxbar *x, const struct tb_dpin *d, unsigned n, unsigned p)
{
	const struct tb_ops *o = x->ops;
	unsigned dfp, pclk, sel_shift = 3 * (2 * n + p);
	uint32_t ufp_bit, dfp_bit;
	int r = xbar_gate(x, d, n, p);

	if (r) return r;
	dfp = d->k + 1u;
	pclk = tb_dp_pclk_for_dfp(dfp);
	if (pclk < 1 || pclk > 4) return TB_ERR_INVAL;
	ufp_bit = 1u << (2 * n + p);
	dfp_bit = 1u << k_dfp_shift[dfp];

	rmw(o, x->base, TB_XBAR_UFP_C, ufp_bit, 0);
	rmw(o, x->base, TB_XBAR_UFP_EN, ufp_bit, 0);
	rmw(o, x->base, TB_XBAR_PCLK_A(pclk), ufp_bit, 0);
	rmw(o, x->base, TB_XBAR_PCLK_B(pclk), dfp_bit, 0);
	o->delay_us(o->ctx, 1);
	x->last_down_status = o->read32(o->ctx, x->base + TB_XBAR_STATUS_DOWN); /* warn-only in macOS; bits UNKNOWN */
	rmw(o, x->base, TB_XBAR_UFP_B, ufp_bit, 0);
	rmw(o, x->base, TB_XBAR_PCLK_SEL_UFP, 7u << sel_shift, 0);
	rmw(o, x->base, TB_XBAR_PCLK_SEL_DFP, 7u << k_dfp_shift[dfp], 0);
	rmw(o, x->base, TB_XBAR_RST_UFP_A, ufp_bit, ufp_bit);
	rmw(o, x->base, TB_XBAR_RST_UFP_B, ufp_bit, ufp_bit);
	rmw(o, x->base, TB_XBAR_RST_DFP, dfp_bit, dfp_bit);
	return TB_OK; /* 0x48 and 0x4c are left as they are */
}

/* ------------------------------------------------------------------ DCP words */
int tb_dp_connect_to_word(unsigned atc, unsigned k, unsigned die, uint64_t *out)
{
	uint32_t hi, lo;

	if (!out || (atc != 1 && atc != 2) || k >= TB_DP_NDPIN || die > 3) return TB_ERR_INVAL;
	lo = 1u | (1u << 8); /* role 1 = DFP_CIO, supportsHPD */
	hi = (k + 1u) | (atc << 4) | (die << 8) | (1u << 15);
	*out = ((uint64_t)hi << 32) | lo;
	return TB_OK;
}

int tb_dp_connect_to_decode(uint64_t w, unsigned *atc, unsigned *k, unsigned *die)
{
	uint32_t hi = (uint32_t)(w >> 32), lo = (uint32_t)w;
	unsigned port = hi & 0xf, a = (hi >> 4) & 0xf, dd = (hi >> 8) & 0xf;

	if ((lo & 0xff) != 1 || !(lo & 0x100) || !(hi & (1u << 15)) || port < 1 || port > 4 || (a != 1 && a != 2) || dd > 3)
		return TB_ERR_INVAL;
	if (atc) *atc = a;
	if (k) *k = port - 1;
	if (die) *die = dd;
	return TB_OK;
}

int tb_dp_hints_reply(uint8_t *msg, size_t len, const uint8_t *alloc, size_t alen, uint32_t status)
{
	if (!msg || len < TB_DP_HINTS_STATUS_OFF + 4 || alen > TB_DP_HINTS_ALLOC_MAX || (alen && !alloc)) return TB_ERR_INVAL;
	memset(msg + TB_DP_HINTS_ALLOC_OFF, 0, TB_DP_HINTS_ALLOC_MAX);
	if (alen) memcpy(msg + TB_DP_HINTS_ALLOC_OFF, alloc, alen);
	msg[TB_DP_HINTS_STATUS_OFF] = (uint8_t)status;
	msg[TB_DP_HINTS_STATUS_OFF + 1] = (uint8_t)(status >> 8);
	msg[TB_DP_HINTS_STATUS_OFF + 2] = (uint8_t)(status >> 16);
	msg[TB_DP_HINTS_STATUS_OFF + 3] = (uint8_t)(status >> 24);
	return TB_OK;
}

/* ------------------------------------------------------------------ BW arithmetic */
unsigned tb_dp_bw_granularity_mbps(unsigned v)
{
	switch (v & 3) { case 0: return 250; case 1: return 500; case 2: return 1000; default: return 0; }
}

uint64_t tb_dp_lane_rate_bps(unsigned c)
{
	switch (c) {
	case 0: return 0;
	case 0x81: return 10000000000ull;
	case 0x82: return 20000000000ull;
	case 0x84: return 13500000000ull;
	case 0x15: return 5688000000ull;
	case 0x1d: return 7992000000ull;
	default: return (uint64_t)(c & 0x7f) * 270000000ull;
	}
}

uint64_t tb_dp_link_bw_bps(unsigned c, unsigned lanes, int dp2)
{
	uint64_t r = tb_dp_lane_rate_bps(c);

	if (dp2) return (uint64_t)lanes * r * 0x17f000ull / 0x18c063ull;
	return r / 10 * lanes * 8;
}

uint64_t tb_dp_tunnel_bw_bps(uint64_t video, unsigned c, unsigned lanes, int dp2)
{
	uint64_t link = tb_dp_link_bw_bps(c, lanes, dp2), ratio, t;

	if (!video || !link || !lanes) return 0;
	ratio = (video * 65536ull + link / 2) / link;
	if (!ratio) return 0;
	t = video * (0x40000ull / lanes + 64 * ratio) / (64 * ratio);
	return t * 100 / 98;
}

unsigned tb_dp_bw_units(uint64_t tunnel_bps, unsigned gran_mbps)
{
	uint64_t g = (uint64_t)gran_mbps * 1000000ull;

	if (!g) return 0;
	return (unsigned)(((tunnel_bps + g - 1) / g) & 0xff); /* byte truncation */
}

int tb_dp_bw_request(const struct tb_dpcd_ops *d, uint64_t tunnel_bps, unsigned gdpcd, struct tb_dp_bw_result *res)
{
	unsigned gran = tb_dp_bw_granularity_mbps(gdpcd), units, attempt, poll;
	uint8_t est, req, st, alloc;
	struct tb_dp_bw_result z;

	if (!d || !d->read || !d->write || !d->sleep || !gran) return TB_ERR_INVAL;
	memset(&z, 0, sizeof z);
	z.granularity_mbps = gran;
	units = tb_dp_bw_units(tunnel_bps, gran);
	z.units_wanted = units;
	for (attempt = 0; attempt <= TB_DP_BW_RETRIES; attempt++) {
		z.attempts = attempt + 1;
		if (d->read(d->ctx, TB_DPCD_TUN_ESTIMATED, &est, 1)) return TB_ERR_INVAL;
		req = (uint8_t)(units < est ? units : est);
		if (d->write(d->ctx, TB_DPCD_TUN_REQUEST, &req, 1)) return TB_ERR_INVAL;
		z.units_requested = req;
		for (poll = 0; poll < TB_DP_BW_STATUS_POLLS; poll++) {
			if (d->read(d->ctx, TB_DPCD_TUN_STATUS, &st, 1)) return TB_ERR_INVAL;
			if (st) {
				if (d->write(d->ctx, TB_DPCD_TUN_STATUS, &st, 1)) return TB_ERR_INVAL; /* W1C */
				break;
			}
			d->sleep(d->ctx, TB_DP_BW_POLL_SLEEP);
		}
		if (poll < TB_DP_BW_STATUS_POLLS && (st & 2)) {
			z.units_allocated = req;
			z.allocated_bps = (uint64_t)gran * 1000000ull * req;
			if (res) *res = z;
			return TB_OK;
		}
		/* b0 (failed) or no status after 500 polls: retry */
	}
	if (d->read(d->ctx, TB_DPCD_TUN_ALLOCATED, &alloc, 1)) return TB_ERR_INVAL;
	z.units_allocated = alloc;
	z.allocated_bps = (uint64_t)gran * 1000000ull * alloc;
	if (res) *res = z;
	return alloc ? TB_OK : TB_DP_ERR_BWFAIL;
}

int tb_dp_link_mode_wanted(unsigned req, unsigned thr, int hw_below_max)
{
	return (req > thr && hw_below_max) ? TB_LINK_ASYM : TB_LINK_SYM;
}
