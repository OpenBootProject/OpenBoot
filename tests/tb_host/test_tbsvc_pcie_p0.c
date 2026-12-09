/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: tbsvc_pcie_p0.c
/* Host test of the apciec1 page-0 trap allowlist. Cases typed by hand from .private/tb5-el2/PAGE0-ALLOW.md, including the F4 monitor sequence. */
#include <stdio.h>
#include <string.h>
#include "tbsvc_pcie_p0.h"

static int fails;
#define EQ(a, b) do { long long a_ = (a), b_ = (b); if (a_ != b_) { printf("FAIL line %d: %s = %lld, want %lld\n", __LINE__, #a, a_, b_); fails++; } } while (0)

static struct tbp0_ctx C;
static int W(uint32_t off, uint32_t old, uint32_t v) { return tbp0_check(&C, off, 4, 1, old, v); }
static int R(uint32_t off) { return tbp0_check(&C, off, 4, 0, 0, 0); }

int main(void)
{
	memset(&C, 0, sizeof C);
	C.ntun = 2;
	C.tun[0] = (struct tbp0_tun){0x140, 0x1, 0x1};
	C.tun[1] = (struct tbp0_tun){0x2a0, 0x7e, 0xa};
	C.owned_sid[0] = (1u << 1) | (1u << 2); /* SIDs 1 and 2 */
	C.s_i2a = 7;
	EQ(tbp0_ctx_check(&C), 0);
	C.owned_sid[0] |= 1u << 7; /* a wrong context: check refuses it, and tbp0_check still refuses S_i2a */
	EQ(tbp0_ctx_check(&C), TBP0_E_CTX);
	C.pool_base = 0xa0; C.pool_count = 32;
	C.msi_lo = 0xfffff000; C.msi_hi = 0;

	/* context validation */
	{
		struct tbp0_ctx g = C, b;
		g.owned_sid[0] &= ~(1u << 7);
		EQ(tbp0_ctx_check(&g), 0);
		b = g; b.ntun = 5; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);
		b = g; b.tun[0].off = 0x124; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);
		b = g; b.tun[0].off = 0x168; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);
		b = g; b.tun[0].off = 0x830; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);
		b = g; b.tun[0].off = 0x3820; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);
		b = g; b.tun[0].off = 0x800; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);
		b = g; b.tun[0].off = 0x142; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);
		b = g; b.tun[0].off = 0x1c; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);   /* not a listed register */
		b = g; b.tun[0].off = 0x4000; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);
		b = g; b.tun[0].value = 0x2; b.tun[0].mask = 0x1; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);
		b = g; b.pool_base = 0xfffffff0u; b.pool_count = 0x20; EQ(tbp0_ctx_check(&b), TBP0_E_CTX); /* wrap */
		b = g; b.pool_base = 0xe0; b.pool_count = 0x40; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);
		b = g; b.msi_lo = 0xfffff008; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);
		b = g; b.msi_hi = 0x400; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);
		b = g; b.owned_sid[0] |= 1u; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);              /* SID 0 */
		b = g; b.owned_sid[7] |= 1u << (254 & 31); EQ(tbp0_ctx_check(&b), TBP0_E_CTX); /* SID 254 */
		b = g; b.owned_sid[7] |= 1u << (253 & 31); EQ(tbp0_ctx_check(&b), TBP0_E_CTX);
		b = g; b.owned_sid[7] |= 1u << (255 & 31); EQ(tbp0_ctx_check(&b), TBP0_E_CTX);
		b = g; b.s_i2a = 2; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);                          /* S_i2a also owned */
		EQ(tbp0_ctx_check(0), TBP0_E_CTX);
	}
	/* the generic MSI plan: table index window (the SPIs) differs from the value block (the root's lines) */
	{
		struct tbp0_ctx g = C, b, save;
		g.owned_sid[0] &= ~(1u << 7);
		g.pool_base = 0xe0; g.pool_count = 96; g.spi_base = 160; g.spi_count = 96;
		EQ(tbp0_ctx_check(&g), 0);
		save = C;
		C = g;
		EQ(W(0x3800 + 4 * 160, 0, 0x800000e0), 0);          /* first SPI -> first line of the block */
		EQ(W(0x3800 + 4 * 255, 0, 0x8000013f), 0);          /* last SPI -> last line (0x13f, above 255: nine bits) */
		EQ(W(0x3800 + 4 * 160, 0, 0x800000a0), TBP0_E_VALUE); /* a line below the block (the identity value of the old plan) */
		EQ(W(0x3800 + 4 * 160, 0, 0x80000140), TBP0_E_VALUE); /* one above */
		EQ(W(0x3800 + 4 * 160, 0, 0x000000e0), TBP0_E_VALUE); /* not valid */
		EQ(W(0x3800 + 4 * 159, 0, 0x800000e0), TBP0_E_RANGE); /* index below the frame (the GPU SPIs live there) */
		EQ(W(0x3800 + 4 * 100, 0, 0x800000e0), TBP0_E_RANGE);
		EQ(W(0x3800 + 4 * 160, 0, 0), 0);
		C = save;
		b = g; b.spi_count = 95; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);       /* window and block differ in size */
		b = g; b.spi_base = 161; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);       /* window past the 256-entry table */
		b = g; b.pool_base = 0x1a1; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);    /* block past 9 bits */
		b = g; b.spi_count = 0; EQ(tbp0_ctx_check(&b), TBP0_E_CTX);        /* identity with a block above the table */
	}
	/* F4 sequence in monitor order */
	EQ(W(0x814, 0, 1), 0); EQ(W(0x800, 0x00100100, 0x00100101), 0); EQ(W(0x800, 0x00100101, 0x00100001), 0);
	EQ(W(0x100, 0, 0xffffffff), 0); EQ(W(0x10c, 0, 0x80a8d000), 0); EQ(W(0x1088, 1, 0), 0); EQ(W(0x80, 0, 1), 0);
	EQ(W(0x140, 0, 1), 0); EQ(W(0x2a0, 0, 0xa), 0); EQ(W(0x2a0, 0x81, 0x8b), 0);
	EQ(W(0x82c, 0, 0x80010400), 0); EQ(W(0x830, 0, 0x80020300), 0);
	/* teardown */
	EQ(W(0x108, 0, 0x4000), 0); EQ(W(0x80, 1, 0), 0); EQ(W(0x814, 1, 0), 0); EQ(W(0x800, 0x00100001, 0x00100000), 0);
	EQ(W(0x1088, 0, 1), 0); EQ(W(0x1088, 1, 3), 0); EQ(W(0x1088, 3, 1), 0); EQ(W(0x82c, 0x80010400, 0), 0);

	/* refusals */
	EQ(W(0x82c, 0, 0x80fd0400), TBP0_E_VALUE); EQ(W(0x82c, 0, 0x80ff0400), TBP0_E_VALUE);
	EQ(W(0x82c, 0, 0x80fe0400), TBP0_E_VALUE); EQ(W(0x82c, 0, 0x80070400), TBP0_E_VALUE); /* S_i2a */
	EQ(W(0x82c, 0, 0x80000400), TBP0_E_VALUE); /* sid 0 */
	EQ(W(0x82c, 0, 0x80030400), TBP0_E_VALUE); /* foreign sid 3 */
	EQ(W(0x82c, 0, 0x00010400), TBP0_E_VALUE); /* no valid bit */
	EQ(W(0x82c, 0, 0x80010401), TBP0_E_VALUE); /* rid low bits */
	EQ(W(0x82c, 0, 0x80010404), TBP0_E_VALUE); /* function 4: refused, documented */
	EQ(W(0x828, 0, 0), TBP0_E_RO);             /* index 0 */
	EQ(W(0xc28, 0, 0), TBP0_E_RO);
	EQ(W(0x3800 + 4 * 0x9f, 0, 0x8000009f), TBP0_E_RANGE); EQ(W(0x3800 + 4 * 0xc0, 0, 0x800000c0), TBP0_E_RANGE);
	EQ(W(0x3800 + 4 * 0xa0, 0, 0x800000c0), TBP0_E_VALUE); EQ(W(0x3800 + 4 * 0xa0, 0, 0x000000a0), TBP0_E_VALUE);
	EQ(W(0x3800 + 4 * 0xa0, 0, 0x800000a0), 0); EQ(W(0x3800 + 4 * 0xbf, 0x800000bf, 0), 0);
	EQ(W(0x168, 0, 0x1000), TBP0_E_VALUE); EQ(W(0x168, 0, 0xfffff000), 0); EQ(W(0x16c, 0, 1), TBP0_E_VALUE);
	EQ(W(0x124, 0, 2), TBP0_E_VALUE); EQ(W(0x124, 0, 1), 0);
	EQ(W(0x140, 0, 3), TBP0_E_VALUE); EQ(W(0x140, 2, 3), 0); EQ(W(0x140, 2, 0x12), TBP0_E_VALUE);
	EQ(W(0x10c, 0, 1), TBP0_E_VALUE); EQ(W(0x80, 0, 2), TBP0_E_VALUE); EQ(W(0x1088, 0, 4), TBP0_E_VALUE);
	EQ(W(0x800, 0, 0x2), TBP0_E_VALUE); EQ(W(0x814, 0, 2), TBP0_E_VALUE);
	EQ(W(0x3000, 0, 0), TBP0_E_RO); EQ(W(0x8c, 0, 0x11), TBP0_E_RO); EQ(W(0x148, 0, ~0u), TBP0_E_RO);
	EQ(W(0x810, 0, 0x100), TBP0_E_RO); EQ(W(0x210, 0, 1), TBP0_E_RO); EQ(W(0x104, 0, 1), TBP0_E_RO);
	EQ(W(0x208, 0, 1), TBP0_E_RO); EQ(W(0x804, 0, 1), TBP0_E_RO); EQ(W(0x108c, 0, 1), TBP0_E_RO);
	EQ(W(0x4000, 0, 0), TBP0_E_RANGE);
	/* size and alignment */
	EQ(tbp0_check(&C, 0x80, 8, 1, 0, 1), TBP0_E_SIZE); EQ(tbp0_check(&C, 0x82, 4, 1, 0, 1), TBP0_E_SIZE);
	EQ(tbp0_check(&C, 0x80, 2, 0, 0, 0), TBP0_E_SIZE);
	/* reads */
	EQ(R(0x208), 0); EQ(R(0x804), 0); EQ(R(0x108c), 0); EQ(R(0x828), 0); EQ(R(0x3804), 0); EQ(R(0x240), 0);
	EQ(R(0x3000), TBP0_E_RANGE); EQ(R(0x1c), TBP0_E_RANGE); EQ(R(0x3c00), TBP0_E_RANGE); EQ(R(0x4000), TBP0_E_RANGE);
	/* the DART precondition: LTSSM enable, RID2SID, MSI registers; teardown values and unrelated registers do not wait */
	EQ(tbp0_needs_dart(0x80, 1), 1); EQ(tbp0_needs_dart(0x80, 0), 0); EQ(tbp0_needs_dart(0x828 + 4, 0x80010400u), 1); EQ(tbp0_needs_dart(0x828 + 4, 0), 0);
	EQ(tbp0_needs_dart(0x124, 1), 1); EQ(tbp0_needs_dart(0x124, 0), 0); EQ(tbp0_needs_dart(0x168, 0x1500040u), 1); EQ(tbp0_needs_dart(0x16c, 0), 0);
	EQ(tbp0_needs_dart(0x3800 + 4 * 0xa0, 0x800000a0u), 1); EQ(tbp0_needs_dart(0x3800 + 4 * 0xa0, 0), 0);
	EQ(tbp0_needs_dart(0x814, 1), 0); EQ(tbp0_needs_dart(0x800, 1), 0); EQ(tbp0_needs_dart(0x100, 0x80a8d000u), 0); EQ(tbp0_needs_dart(0x140, 1), 0);
	if (fails) { printf("test_tbsvc_pcie_p0: %d failures\n", fails); return 1; }
	printf("test_tbsvc_pcie_p0: all ok\n");
	return 0;
}
