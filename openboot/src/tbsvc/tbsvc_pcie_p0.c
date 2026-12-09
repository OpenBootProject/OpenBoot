/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Pure allowlist of the apciec1 page-0 trap. Rules and evidence: .private/tb5-el2/PAGE0-ALLOW.md (kext register list, ADT, monitor sequence). */
#include "tbsvc_pcie_p0.h"

#define INT_UNMASK_OK 0x80a8d000u

static int in(uint32_t o, uint32_t lo, uint32_t hi) { return o >= lo && o <= hi; }

/* registers of the block the guest may read: the kext's valid list, page 0 only */
static int listed(uint32_t o)
{
	switch (o) {
	case 0x4: case 0x8: case 0xc: case 0x10: case 0x14: case 0x18: case 0x20: case 0x24: case 0x28:
	case 0x80: case 0x84: case 0x8c: case 0x100: case 0x104: case 0x108: case 0x10c: case 0x110: case 0x124:
	case 0x130: case 0x13c: case 0x140: case 0x144: case 0x148: case 0x14c: case 0x150: case 0x168: case 0x16c:
	case 0x208: case 0x210: case 0x21c: case 0x240: case 0x244: case 0x2a0: case 0x2a4: case 0x2a8: case 0x300:
		return 1;
	}
	return in(o, 0x284, 0x29c) || in(o, 0x800, 0x1094) || in(o, 0x10b8, 0x10c8) || in(o, 0x3800, 0x3bfc);
}

static int owned(const struct tbp0_ctx *c, uint32_t sid)
{
	return sid < 256 && ((c->owned_sid[sid >> 5] >> (sid & 31)) & 1);
}

/* offsets whose rule is fixed by this file: a tunable must not replace them */
static int fixed_off(uint32_t o)
{
	switch (o) {
	case 0x80: case 0x100: case 0x108: case 0x10c: case 0x124: case 0x168: case 0x16c: case 0x800: case 0x814: case 0x1088:
		return 1;
	}
	return in(o, 0x828, 0xc24) || in(o, 0x3800, 0x3bfc);
}

int tbp0_ctx_check(const struct tbp0_ctx *c)
{
	unsigned i;
	uint32_t s;

	if (!c || c->ntun > TBP0_MAX_TUN)
		return TBP0_E_CTX;
	for (i = 0; i < c->ntun; i++) {
		const struct tbp0_tun *t = &c->tun[i];
		if ((t->off & 3) || t->off >= TBP0_PAGE_SIZE || !listed(t->off) || fixed_off(t->off) || (t->value & ~t->mask))
			return TBP0_E_CTX;
	}
	/* the block: values of 9 bits; the index window: inside the 256-entry table; no wrap (compare in 64 bit) */
	if (c->pool_base > 0x200 || c->pool_count > 0x200 || (uint64_t)c->pool_base + c->pool_count > 0x200)
		return TBP0_E_CTX;
	if (c->spi_count) {
		if (c->spi_count != c->pool_count || c->spi_base > 0x100 || (uint64_t)c->spi_base + c->spi_count > 0x100)
			return TBP0_E_CTX;
	} else if (c->spi_base || (uint64_t)c->pool_base + c->pool_count > 0x100) {
		return TBP0_E_CTX;
	}
	if ((c->msi_lo & 0xf) || c->msi_hi > 0x3ff)
		return TBP0_E_CTX;
	/* SIDs that are never guest-bindable must not be marked owned */
	if (owned(c, 0) || owned(c, c->s_i2a))
		return TBP0_E_CTX;
	for (s = 253; s < 256; s++)
		if (owned(c, s))
			return TBP0_E_CTX;
	return TBP0_OK;
}

int tbp0_check(const struct tbp0_ctx *c, uint32_t off, uint32_t size, int is_write, uint32_t old, uint32_t v)
{
	unsigned i;

	if (size != 4 || (off & 3))
		return TBP0_E_SIZE;
	if (off >= TBP0_PAGE_SIZE)
		return TBP0_E_RANGE;
	if (!is_write)
		return listed(off) ? TBP0_OK : TBP0_E_RANGE;
	/* ADT tunables: only the masked bits change, to exactly the ADT value */
	for (i = 0; i < c->ntun && i < TBP0_MAX_TUN; i++)
		if (c->tun[i].off == off)
			return ((v & ~c->tun[i].mask) == (old & ~c->tun[i].mask) && (v & c->tun[i].mask) == c->tun[i].value) ? TBP0_OK : TBP0_E_VALUE;
	switch (off) {
	case 0x80: return ((v ^ old) & ~1u) ? TBP0_E_VALUE : TBP0_OK;
	case 0x100: case 0x108: return TBP0_OK;
	case 0x10c: return (v & ~INT_UNMASK_OK) ? TBP0_E_VALUE : TBP0_OK;
	case 0x124: return v <= 1 ? TBP0_OK : TBP0_E_VALUE;
	case 0x168: return v == c->msi_lo ? TBP0_OK : TBP0_E_VALUE;
	case 0x16c: return v == c->msi_hi ? TBP0_OK : TBP0_E_VALUE;
	case 0x800: return ((v ^ old) & ~0x101u) ? TBP0_E_VALUE : TBP0_OK;
	case 0x814: return ((v ^ old) & ~1u) ? TBP0_E_VALUE : TBP0_OK;
	case 0x1088: return ((v ^ old) & ~3u) ? TBP0_E_VALUE : TBP0_OK;
	}
	if (in(off, 0x3800, 0x3bfc)) { /* MSI table entry k */
		uint32_t k = (off - 0x3800) >> 2, p;
		uint32_t ib = c->spi_count ? c->spi_base : c->pool_base;
		if (k < ib || k >= ib + c->pool_count)
			return TBP0_E_RANGE;
		if (v == 0)
			return TBP0_OK;
		p = v & 0x7fffffffu;
		return ((v & 0x80000000u) && p >= c->pool_base && p < c->pool_base + c->pool_count) ? TBP0_OK : TBP0_E_VALUE;
	}
	if (in(off, 0x82c, 0xc24)) { /* RID2SID entry i >= 1 */
		uint32_t sid;
		if (v == 0)
			return TBP0_OK;
		sid = (v >> 16) & 0xff;
		/* v & 7: the low bits of the RID are required zero, so this also refuses RIDs with function 1-7 (multi-function devices get no entry and land on SID 0); kept until M2a settles the low bits */
		if (!(v & 0x80000000u) || (v & 0x7f000000u) || (v & 7u))
			return TBP0_E_VALUE;
		if (sid == 0 || sid >= 253 || sid == c->s_i2a || !owned(c, sid))
			return TBP0_E_VALUE;
		return TBP0_OK;
	}
	return TBP0_E_RO; /* everything else: RO or denied */
}

int tbp0_needs_dart(uint32_t off, uint32_t v)
{
	if (off == 0x80)
		return (v & 1u) != 0;
	if (off == 0x124 || off == 0x168 || off == 0x16c)
		return v != 0;
	if (in(off, 0x828, 0xc24) || in(off, 0x3800, 0x3bfc))
		return v != 0;
	return 0;
}
