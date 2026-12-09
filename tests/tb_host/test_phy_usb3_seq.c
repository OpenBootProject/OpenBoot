/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: tb_phy_cio_seq.c
/* Host test of tb_phy_usb3_up_after_rst (ATC PHY mode 4, one USB3 lane) with a fake MMIO. Expected values written by hand from the
 * reference driver's mode-4 path (private RE tb5-wave6/C-usb-ss.md section 3, P2..P5); not produced by the code under test. */
#include <stdio.h>
#include <string.h>
#include "tb_phy_cio_seq.h"

#define NR 44
#define RB(r) (0x380000000ull + (uint64_t)(r) * 0x10000ull) /* row r base: a fake layout, 64 KiB apart */
#define MAXEV 512

static struct {
	uint64_t a[256]; uint32_t v[256]; int n;
	uint64_t wa[MAXEV]; uint32_t wv[MAXEV]; int nw;
	int mbi, fw, no_uc;
} F;

static uint32_t *slot(uint64_t a)
{
	int i;
	for (i = 0; i < F.n; i++) if (F.a[i] == a) return &F.v[i];
	F.a[F.n] = a; F.v[F.n] = 0;
	return &F.v[F.n++];
}
static uint32_t f_read(void *c, uint64_t a)
{
	(void)c;
	if (a == RB(2) + 0x260) return F.fw && !F.no_uc ? 0x400u : 0;
	return *slot(a);
}
static void f_write(void *c, uint64_t a, uint32_t v)
{
	(void)c;
	if (F.nw < MAXEV) { F.wa[F.nw] = a; F.wv[F.nw] = v; F.nw++; }
	if (a == RB(38) + 0x40 && (v & 1)) F.fw = 1;
	*slot(a) = v;
}
static int f_poll(void *c, uint64_t a, uint32_t m, uint32_t w, uint32_t t) { (void)t; return (f_read(c, a) & m) == w ? TB_OK : TB_ERR_TIMEOUT; }
static void f_delay(void *c, uint32_t us) { (void)c; (void)us; }
static int h_mbi(void *c) { (void)c; F.mbi++; return TB_OK; }
static int h_mx(void *c, int on) { (void)c; (void)on; return TB_OK; }

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static const uint32_t t_com[] = { (4u << 27) | 0x08, 0x1, 0x1 };    /* ATC_COMMON_CFG (slot 4, row 43) +0x08 */
static const uint32_t t_aus[] = { (4u << 27) | 0x04, 0x7c, 0x54 };  /* AUS40CMN_SHM (row 5) */
static const uint32_t t_pll[] = { (4u << 27) | 0x30, 0x1f, 0xf };   /* AUSPLL_CORE (row 8) */
static const uint32_t t_cio[] = { (4u << 27) | 0x40, 0xff, 0x77 };  /* UC_REGS_CIO_DFLT (row 3): must NOT be applied in mode 4 */
static struct tb_ops ops;

static void setup(struct tb_phy_cio *p, int powered)
{
	struct tb_phy_cio_cfg c;
	unsigned r;

	memset(&F, 0, sizeof F);
	memset(&c, 0, sizeof c);
	ops.read32 = f_read; ops.write32 = f_write; ops.poll32 = f_poll; ops.delay_us = f_delay;
	c.ops = &ops;
	c.phy_index = 2;
	for (r = 0; r < NR; r++) { c.row_pa[r] = RB(r); c.row_len[r] = 0x4000; }
	c.tun[TB_TUN_ATC_COMMON_CFG].rec = t_com; c.tun[TB_TUN_ATC_COMMON_CFG].n = 1;
	c.tun[TB_TUN_AUS40CMN_SHM].rec = t_aus; c.tun[TB_TUN_AUS40CMN_SHM].n = 1;
	c.tun[TB_TUN_AUSPLL_CORE].rec = t_pll; c.tun[TB_TUN_AUSPLL_CORE].n = 1;
	c.tun[TB_TUN_UC_REGS_CIO_DFLT].rec = t_cio; c.tun[TB_TUN_UC_REGS_CIO_DFLT].n = 1;
	c.hooks.mbi_ready = h_mbi;
	c.hooks.mxwrap_power = h_mx;
	CHECK(tb_phy_cio_init(p, &c) == TB_OK);
	p->powerup_done = powered;
	*slot(RB(39)) = 0x0b;              /* after powerup_rst */
	*slot(RB(39) + 8) = 0x1802;        /* spare: USB_LN_SWAP set before */
	*slot(RB(2) + 0x6c) = 0xffffffffu;
	*slot(RB(2) + 0x78) = 0xffffffffu;
	*slot(RB(2) + 0x0c) = 0xffffffffu;
	*slot(RB(2) + 0x10) = 0xffffffffu;
	*slot(RB(2) + 0x120) = 0xffffffffu;
	*slot(RB(4)) = 0xffffffffu;
	*slot(RB(21) + 0xcc) = 0;
}
static int first_w(uint64_t a)
{
	int i;
	for (i = 0; i < F.nw; i++) if (F.wa[i] == a) return i;
	return -1;
}

int main(void)
{
	struct tb_phy_cio p;

	/* refused before powerup_rst: nothing written */
	setup(&p, 0);
	CHECK(tb_phy_usb3_up_after_rst(&p, 0) == TB_ERR_INVAL);
	CHECK(F.nw == 0 && p.fail_step && !strcmp(p.fail_step, "U0"));

	/* flip 0 */
	setup(&p, 1);
	CHECK(tb_phy_usb3_up_after_rst(&p, 0) == TB_OK);
	CHECK(F.mbi == 1 && p.fw_started == 1);
	CHECK(*slot(RB(43) + 0x08) == 1u);                 /* common tunable */
	CHECK(*slot(RB(5) + 0x04) == 0x54u);               /* usb tunable AUS40CMN_SHM */
	CHECK(*slot(RB(8) + 0x30) == 0xfu);                /* AUSPLL_CORE */
	CHECK(*slot(RB(3) + 0x40) == 0);                   /* CIO80 tunable not applied */
	CHECK(*slot(RB(4)) == ((0xffffffffu & ~0x3f0u) | 0x1c0u));
	CHECK(*slot(RB(4) + 0x18) == 0x3000u);
	CHECK(*slot(RB(9) + 0x88) == 0x27u && *slot(RB(33) + 0x04) == 0x8u && *slot(RB(10) + 0xdc) == 0x1760u);
	CHECK(*slot(RB(21) + 0xcc) == 0x380000u && *slot(RB(30) + 0xcc) == 0x380000u && *slot(RB(20) + 0x90) == 0x380000u && *slot(RB(29) + 0x90) == 0x380000u);
	CHECK(*slot(RB(2) + 0x6c) == ((((0xffffffffu & 0xfd7fff03u) | 0x44u) & ~3u) | 2u));
	CHECK(*slot(RB(2) + 0x78) == 0xfffe0110u);
	CHECK(*slot(RB(2) + 0x0c) == (0xffffffffu & ~0x2au & ~0x10000u & ~0x100u & ~0x1000u));
	CHECK(*slot(RB(2) + 0x10) == (0xffffffffu & ~0x44u));
	CHECK(*slot(RB(2) + 0x120) == (0xffffffffu & ~0x444u));
	CHECK(*slot(RB(39) + 8) == 0x1800u);               /* USB_LN_SWAP = 0 */
	CHECK(*slot(RB(38) + 0x40) == 1u);
	CHECK(*slot(RB(39)) == 0x1bu);                     /* PHY reset released last */
	CHECK(first_w(RB(39)) == F.nw - 1);
	CHECK(first_w(RB(8) + 0x30) < first_w(RB(4)));     /* usb tunables before the DPTX RMWs */
	CHECK(first_w(RB(29) + 0x90) < first_w(RB(2) + 0x6c) && first_w(RB(2) + 0x6c) < first_w(RB(2) + 0x0c));
	CHECK(first_w(RB(2) + 0x120) < first_w(RB(39) + 8) && first_w(RB(39) + 8) < first_w(RB(38) + 0x40));

	/* flip 1: the other crossbar values, the lane-1 overrides, USB_LN_SWAP = 1 */
	setup(&p, 1);
	CHECK(tb_phy_usb3_up_after_rst(&p, 1) == TB_OK);
	CHECK(*slot(RB(2) + 0x6c) == ((((0xffffffffu & 0xfebfff03u) | 0x28u) & ~3u) | 2u));
	CHECK(*slot(RB(2) + 0x78) == 0xfffe0111u);
	CHECK(*slot(RB(2) + 0x0c) == (0xffffffffu & ~0x2au & ~0x20000u & ~0x200u & ~0x2000u));
	CHECK(*slot(RB(2) + 0x10) == (0xffffffffu & ~0x88u));
	CHECK(*slot(RB(2) + 0x120) == (0xffffffffu & ~0x888u));
	CHECK(*slot(RB(39) + 8) == 0x1802u);

	/* UC_TNBL_DONE never sets: fails at D6, the PHY reset is not released */
	setup(&p, 1);
	F.no_uc = 1;
	CHECK(tb_phy_usb3_up_after_rst(&p, 0) != TB_OK);
	CHECK(p.fail_step && !strcmp(p.fail_step, "D6") && *slot(RB(39)) == 0x0bu);

	if (fails) { printf("test_phy_usb3_seq: %d failure(s)\n", fails); return 1; }
	printf("test_phy_usb3_seq: ok\n");
	return 0;
}
