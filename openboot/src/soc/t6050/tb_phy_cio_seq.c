/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tb_phy_cio_seq.c: see tb_phy_cio_seq.h. Table driven; each table row carries a step id. */
#include <string.h>
#include "tb_phy_cio_seq.h"

/* R39 (ATCPHY_CFG_BLK) offsets and bits. */
#define R39_CTRL      0x00u        /* POWER_DOWN_CONTROL_0 */
#define R39_STAT      0x04u        /* POWER_DOWN_CONTROL_1 */
#define R39_SPARE     0x08u        /* spare: bit0 CFG_S2R_FSM_EN */
#define R39_AHB_REQ   0x2cu        /* ACIO80PHY_AHB_CLK_REQ */
#define CTRL_SLEEP_SML 0x01u       /* bit0 ACIOPHY_SLEEP_B_SML_IN */
#define CTRL_SLEEP_BIG 0x02u       /* bit1 SLEEP_B_BIG_IN */
#define CTRL_CLAMP     0x04u       /* bit2 ACIOPHY_CLAMP_EN */
#define CTRL_AHB_RST_N 0x08u       /* bit3 ACIOPHY_AHB_RESET_N */
#define CTRL_PHY_RST_N 0x10u       /* bit4 ACIOPHY_RESET_N */
#define CTRL_MASK      0x1fu       /* bits 0-4 */
#define STAT_SML_ACK   0x001u      /* bit0 */
#define STAT_BIG_ACK   0x002u      /* bit1 */
#define STAT_AHB_ACK   0x100u      /* bit8 ACIO80PHY_AHB_CLK_ACK */
#define AHB_REQ_BIT    0x1u        /* bit0 */

/* Poll timeouts in microseconds. A1/A3/A7: "<= 1 ms"; D6: "<= 1 s". */
#define T_1MS   1000u
#define T_1S    1000000u

/* ACIOPHY_TOP_BLK (row 2) offsets. */
#define R2_CFG_CONFIGURATION 0x6cu /* ACIOPHY_CONFIGURATION */
#define R2_CFG0_XBAR         0x78u /* CFG0_XBAR, bits 4:0 protocol */
#define R2_CFG0_TOP          0x0cu
#define R2_CFG1_TOP          0x10u
#define R2_CFG_SLP_CTRL      0x120u
#define R2_UC_CTRL_REG       0x260u /* UC_TNBL_DONE in bit 10 */
#define UC_TNBL_DONE         0x400u
#define R38_IDLE_CTRL        0x40u /* MXWRAP_BLK_IDLE_CTRL bit0 */

enum kind { K_RMW, K_DELAY, K_POLL, K_MXWRAP_ON, K_MBI, K_POWERUP_DONE, K_TUN, K_FLIP_RMW, K_END };

struct step {
	const char *id;
	enum kind k;
	uint8_t row;
	uint16_t off;
	uint32_t clr, set;   /* RMW: new = (old & ~clr) | set */
	uint32_t delay_us;   /* after the RMW, or the delay itself */
	uint32_t mask, want, timeout_us; /* poll */
	uint8_t tun_from, tun_to;        /* K_TUN: slots [from, to) */
};

/* Part A: powerup_rst. Delays are IODelay in microseconds. */
static const struct step seq_a[] = {
	{ "A1", K_RMW, TB_PHY_ROW_CFG, R39_CTRL, 0, CTRL_SLEEP_SML, 1, 0, 0, 0, 0, 0 },
	{ "A1p", K_POLL, TB_PHY_ROW_CFG, R39_STAT, 0, 0, 0, STAT_SML_ACK, STAT_SML_ACK, T_1MS, 0, 0 },
	{ "A2", K_DELAY, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0 },
	{ "A3", K_RMW, TB_PHY_ROW_CFG, R39_CTRL, 0, CTRL_SLEEP_BIG, 1, 0, 0, 0, 0, 0 },
	{ "A3p", K_POLL, TB_PHY_ROW_CFG, R39_STAT, 0, 0, 0, STAT_BIG_ACK, STAT_BIG_ACK, T_1MS, 0, 0 },
	{ "A4", K_DELAY, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0 },
	{ "A5", K_RMW, TB_PHY_ROW_CFG, R39_CTRL, CTRL_CLAMP, 0, 1, 0, 0, 0, 0, 0 },
	{ "A6", K_MXWRAP_ON, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ "A7", K_RMW, TB_PHY_ROW_CFG, R39_AHB_REQ, AHB_REQ_BIT, 0, 0, 0, 0, 0, 0, 0 },
	{ "A7p", K_POLL, TB_PHY_ROW_CFG, R39_STAT, 0, 0, 0, STAT_AHB_ACK, 0, T_1MS, 0, 0 },
	{ "A8w", K_DELAY, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0 },
	{ "A8", K_RMW, TB_PHY_ROW_CFG, R39_CTRL, 0, CTRL_AHB_RST_N, 0, 0, 0, 0, 0, 0 },
	{ "A8d", K_POWERUP_DONE, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ "", K_END }
};

/* Part B: ADT tunables (B1-B3, rows other than 2 / 38), then the xbar. */
static const struct step seq_b_tun[] = {
	{ "B1", K_TUN, 0, 0, 0, 0, 0, 0, 0, 0, TB_TUN_AXI2AF, TB_TUN_AUS40CMN_SHM },
	{ "B2", K_TUN, 0, 0, 0, 0, 0, 0, 0, 0, TB_TUN_AUS40CMN_SHM, TB_TUN_UC_REGS_CIO_DFLT },
	{ "B3", K_TUN, 0, 0, 0, 0, 0, 0, 0, 0, TB_TUN_UC_REGS_CIO_DFLT, TB_TUN_COUNT },
	{ "", K_END }
};
static const struct step seq_b_xbar[] = {
	{ "B4", K_RMW, TB_PHY_ROW_TOP, R2_CFG_CONFIGURATION, 0xfcu /* ~0xffffff03: bits 7:2 both lane-mode fields = USB4 */, 0, 0, 0, 0, 0, 0, 0 },
	{ "B5", K_FLIP_RMW, TB_PHY_ROW_TOP, R2_CFG0_XBAR, 0x1fu /* ~0x1f: protocol field, bit0 = swapped */, 1, 0, 0, 0, 0, 0, 0 },
	{ "B6", K_RMW, TB_PHY_ROW_TOP, R2_CFG_CONFIGURATION, 0x3u, 0x2u /* bits 1:0 = 2, common tail */, 0, 0, 0, 0, 0, 0 },
	{ "C1", K_RMW, TB_PHY_ROW_TOP, R2_CFG0_TOP, 0x2au /* ~0xffffffd5: bits 1, 3, 5 */, 0, 1, 0, 0, 0, 0, 0 },
	{ "", K_END }
};

/* C2 pwr_up_rxa(p) and C3 tx_rm_ovrd(p): lane 0 values, shifted left by p for lane p; each step IODelay 1. */
static const struct step seq_c_lane[] = {
	{ "C2a", K_RMW, TB_PHY_ROW_TOP, R2_CFG1_TOP, 0, 0x10, 1, 0, 0, 0, 0, 0 },
	{ "C2b", K_RMW, TB_PHY_ROW_TOP, R2_CFG1_TOP, 0, 0x40, 1, 0, 0, 0, 0, 0 },
	{ "C2c", K_RMW, TB_PHY_ROW_TOP, R2_CFG1_TOP, 0, 0x1, 1, 0, 0, 0, 0, 0 },
	{ "C2d", K_RMW, TB_PHY_ROW_TOP, R2_CFG1_TOP, 0, 0x4, 1, 0, 0, 0, 0, 0 },
	{ "C2e", K_RMW, TB_PHY_ROW_TOP, R2_CFG0_TOP, 0, 0x400, 1, 0, 0, 0, 0, 0 },
	{ "C2f", K_RMW, TB_PHY_ROW_TOP, R2_CFG0_TOP, 0, 0x1000, 1, 0, 0, 0, 0, 0 },
	{ "C2g", K_RMW, TB_PHY_ROW_TOP, R2_CFG0_TOP, 0, 0x40, 1, 0, 0, 0, 0, 0 },
	{ "C2h", K_RMW, TB_PHY_ROW_TOP, R2_CFG0_TOP, 0, 0x100, 1, 0, 0, 0, 0, 0 },
	{ "C2i", K_RMW, TB_PHY_ROW_TOP, R2_CFG0_TOP, 0x4000, 0, 1, 0, 0, 0, 0, 0 },
	{ "C2j", K_RMW, TB_PHY_ROW_TOP, R2_CFG0_TOP, 0, 0x10000, 1, 0, 0, 0, 0, 0 },
	{ "C3a", K_RMW, TB_PHY_ROW_TOP, R2_CFG_SLP_CTRL, 0x40, 0, 1, 0, 0, 0, 0, 0 },
	{ "C3b", K_RMW, TB_PHY_ROW_TOP, R2_CFG_SLP_CTRL, 0x4, 0, 1, 0, 0, 0, 0, 0 },
	{ "C3c", K_RMW, TB_PHY_ROW_TOP, R2_CFG_SLP_CTRL, 0x400, 0, 1, 0, 0, 0, 0, 0 },
	{ "", K_END }
};

/* Part C. */
static const struct step seq_d[] = {
	{ "D1a", K_DELAY, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0 },
	{ "D1b", K_DELAY, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0 },
	{ "D2", K_RMW, TB_PHY_ROW_MXWRAP, R38_IDLE_CTRL, 0, 1, 10, 0, 0, 0, 0, 0 },
	/* D3: the power-state call on the IOP nub resolves to a no-op, nothing to do. */
	{ "D4", K_MBI, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ "D5", K_DELAY, 0, 0, 0, 0, 5000, 0, 0, 0, 0, 0 },
	/* D6 alternative event: none, the PHY has no interrupt source; bring-up only. */
	{ "D6", K_POLL, TB_PHY_ROW_TOP, R2_UC_CTRL_REG, 0, 0, 0, UC_TNBL_DONE, UC_TNBL_DONE, T_1S, 0, 0 },
	{ "D7", K_RMW, TB_PHY_ROW_CFG, R39_CTRL, 0, CTRL_PHY_RST_N, 100, 0, 0, 0, 0, 0 },
	{ "", K_END }
};

/* E1 downspread disable, only with the boot-arg. */
static const struct step seq_e1[] = {
	{ "E1a", K_RMW, TB_PHY_ROW_CIO4PLL_TOP, 0xa0, 0x100, 0, 0, 0, 0, 0, 0, 0 },
	/* (v & 0xfffdffcf) | 0x20 -> clear 0x00020030, set 0x20 */
	{ "E1b", K_RMW, TB_PHY_ROW_CIO4PLL_CORE, 0xe0, 0x00020030, 0x20, 0, 0, 0, 0, 0, 0 },
	{ "", K_END }
};

/* ---- mode 4 (one USB3 lane, direct USB3): aciophy_phy_init(4, b) after powerup_rst. Constants: observed behaviour of the reference
 * system's ATC PHY driver in USB3 mode (apply_tunables mode-4 branch, apply_dptx_tunables, xbar_config, slpctrl_init, partC). ---- */
static const struct step seq_u_tun[] = {
	{ "U1", K_TUN, 0, 0, 0, 0, 0, 0, 0, 0, TB_TUN_AXI2AF, TB_TUN_AUS40CMN_SHM },           /* common tables (the *_DFLT ones, not *_CIO_DFLT) */
	{ "U2", K_TUN, 0, 0, 0, 0, 0, 0, 0, 0, TB_TUN_AUS40CMN_SHM, TB_TUN_UC_REGS_CIO_DFLT }, /* apply_usb_tunables */
	{ "", K_END }
};
/* apply_dptx_tunables: nine RMWs written unconditionally, then the AUSPLL_CORE blob */
static const struct step seq_u_dptx[] = {
	{ "U3a", K_RMW, TB_PHY_ROW_CMN_DIG, 0x00, 0x3f0u, 0x1c0u, 0, 0, 0, 0, 0, 0 },
	{ "U3b", K_RMW, TB_PHY_ROW_CMN_DIG, 0x18, 0xf000u, 0x3000u, 0, 0, 0, 0, 0, 0 },
	{ "U3c", K_RMW, TB_PHY_ROW_CIO4PLL_TOP, 0x88, 0xffu, 0x27u, 0, 0, 0, 0, 0, 0 },
	{ "U3d", K_RMW, TB_PHY_ROW_AUX_TOP, 0x04, 0x38u, 0x8u, 0, 0, 0, 0, 0, 0 },
	{ "U3e", K_RMW, TB_PHY_ROW_CIO4PLL_CORE, 0xdc, 0x3ff0u, 0x1760u, 0, 0, 0, 0, 0, 0 },
	{ "U3f", K_RMW, TB_PHY_ROW_LN0_TX_TOP, 0xcc, 0x1f80000u, 0x380000u, 0, 0, 0, 0, 0, 0 },
	{ "U3g", K_RMW, TB_PHY_ROW_LN1_TX_TOP, 0xcc, 0x1f80000u, 0x380000u, 0, 0, 0, 0, 0, 0 },
	{ "U3h", K_RMW, TB_PHY_ROW_LN0_TX_OF_RXCLK, 0x90, 0x1f80000u, 0x380000u, 0, 0, 0, 0, 0, 0 },
	{ "U3i", K_RMW, TB_PHY_ROW_LN1_TX_OF_RXCLK, 0x90, 0x1f80000u, 0x380000u, 0, 0, 0, 0, 0, 0 },
	{ "U3j", K_TUN, 0, 0, 0, 0, 0, 0, 0, 0, TB_TUN_AUSPLL_CORE, TB_TUN_AUSPLL_CORE + 1 },
	{ "", K_END }
};
/* xbar_config(4, b): CONFIGURATION lane fields and the protocol field of CFG0_XBAR, then CONFIGURATION bits 1:0 = 2 */
static const struct step seq_u_xbar0[] = {
	{ "U4a", K_RMW, TB_PHY_ROW_TOP, R2_CFG_CONFIGURATION, 0x028000fcu /* ~0xfd7fff03 */, 0x44u, 0, 0, 0, 0, 0, 0 },
	{ "U4b", K_RMW, TB_PHY_ROW_TOP, R2_CFG0_XBAR, 0x1ffffu, 0x110u, 0, 0, 0, 0, 0, 0 },
	{ "U4c", K_RMW, TB_PHY_ROW_TOP, R2_CFG_CONFIGURATION, 0x3u, 0x2u, 0, 0, 0, 0, 0, 0 },
	{ "", K_END }
};
static const struct step seq_u_xbar1[] = {
	{ "U4a", K_RMW, TB_PHY_ROW_TOP, R2_CFG_CONFIGURATION, 0x014000fcu /* ~0xfebfff03 */, 0x28u, 0, 0, 0, 0, 0, 0 },
	{ "U4b", K_RMW, TB_PHY_ROW_TOP, R2_CFG0_XBAR, 0x1ffffu, 0x111u, 0, 0, 0, 0, 0, 0 },
	{ "U4c", K_RMW, TB_PHY_ROW_TOP, R2_CFG_CONFIGURATION, 0x3u, 0x2u, 0, 0, 0, 0, 0, 0 },
	{ "", K_END }
};
/* slpctrl_init mode 4: cmn_rm_ovrd, then txrx_rm_ovrd(p = flip) (lane 0 values, shifted left by p); each store IODelay 1 */
static const struct step seq_u_cmn[] = {
	{ "U5", K_RMW, TB_PHY_ROW_TOP, R2_CFG0_TOP, 0x2au, 0, 1, 0, 0, 0, 0, 0 },
	{ "", K_END }
};
static const struct step seq_u_txrx[] = {
	{ "U6a", K_RMW, TB_PHY_ROW_TOP, R2_CFG1_TOP, 0x4u, 0, 1, 0, 0, 0, 0, 0 },
	{ "U6b", K_RMW, TB_PHY_ROW_TOP, R2_CFG1_TOP, 0x40u, 0, 1, 0, 0, 0, 0, 0 },
	{ "U6c", K_RMW, TB_PHY_ROW_TOP, R2_CFG0_TOP, 0x10000u, 0, 1, 0, 0, 0, 0, 0 },
	{ "U6d", K_RMW, TB_PHY_ROW_TOP, R2_CFG0_TOP, 0x100u, 0, 1, 0, 0, 0, 0, 0 },
	{ "U6e", K_RMW, TB_PHY_ROW_TOP, R2_CFG0_TOP, 0x1000u, 0, 1, 0, 0, 0, 0, 0 },
	{ "U6f", K_RMW, TB_PHY_ROW_TOP, R2_CFG_SLP_CTRL, 0x40u, 0, 1, 0, 0, 0, 0, 0 },
	{ "U6g", K_RMW, TB_PHY_ROW_TOP, R2_CFG_SLP_CTRL, 0x4u, 0, 1, 0, 0, 0, 0, 0 },
	{ "U6h", K_RMW, TB_PHY_ROW_TOP, R2_CFG_SLP_CTRL, 0x400u, 0, 1, 0, 0, 0, 0, 0 },
	{ "", K_END }
};
/* partC head: USB_LN_SWAP (R39 spare bit 1) = flip; the two IODelay 10 that follow are D1a / D1b of seq_d */
static const struct step seq_u_swap0[] = {
	{ "U7", K_RMW, TB_PHY_ROW_CFG, R39_SPARE, 0x2u, 0, 0, 0, 0, 0, 0, 0 },
	{ "", K_END }
};
static const struct step seq_u_swap1[] = {
	{ "U7", K_RMW, TB_PHY_ROW_CFG, R39_SPARE, 0x2u, 0x2u, 0, 0, 0, 0, 0, 0 },
	{ "", K_END }
};

/* Shutdown partB. assert = inverse of the de-assert in A1/A3/A5: clamp_en set, sleep_b / reset_n clear
 * (INFERRED from the polarity of A1-A8). Order AHB clock -> resets -> clamp/sleep. */
static const struct step seq_down_b[] = {
	{ "S2", K_RMW, TB_PHY_ROW_CFG, R39_AHB_REQ, 0, AHB_REQ_BIT, 0, 0, 0, 0, 0, 0 },
	{ "S2p", K_POLL, TB_PHY_ROW_CFG, R39_STAT, 0, 0, 0, STAT_AHB_ACK, STAT_AHB_ACK, T_1MS, 0, 0 },
	{ "S3", K_RMW, TB_PHY_ROW_CFG, R39_CTRL, CTRL_PHY_RST_N, 0, 1, 0, 0, 0, 0, 0 },
	{ "S4", K_RMW, TB_PHY_ROW_CFG, R39_CTRL, CTRL_AHB_RST_N, 0, 1, 0, 0, 0, 0, 0 },
	{ "S5a", K_RMW, TB_PHY_ROW_CFG, R39_CTRL, 0, CTRL_CLAMP, 1, 0, 0, 0, 0, 0 },
	{ "S5b", K_RMW, TB_PHY_ROW_CFG, R39_CTRL, CTRL_SLEEP_BIG, 0, 1, 0, 0, 0, 0, 0 },
	{ "S5c", K_RMW, TB_PHY_ROW_CFG, R39_CTRL, CTRL_SLEEP_SML, 0, 1, 0, 0, 0, 0, 0 },
	{ "S6", K_RMW, TB_PHY_ROW_CFG, R39_SPARE, 1, 0, 1, 0, 0, 0, 0, 0 },
	{ "", K_END }
};

#define SHUTDOWN_PARTA_SETTLE_US 200u /* IODelay 200 between partA and the MBI power-down */

static void plog(struct tb_phy_cio *p, int lvl, const char *id, const char *what)
{
	const struct tb_ops *o = p->cfg.ops;
	if (o->log)
		o->log(o->ctx, lvl, "tb_phy_cio: %s: %s", id, what);
}

static int row_ok(struct tb_phy_cio *p, unsigned row, const char *id)
{
	if (row >= TB_PHY_NROWS || p->cfg.row_pa[row] == 0) {
		p->fail_step = id;
		return TB_ERR_INVAL;
	}
	/* rows 2 and 38 are not touched before powerup_rst has completed. */
	if ((row == TB_PHY_ROW_TOP || row == TB_PHY_ROW_MXWRAP) && !p->powerup_done) {
		p->fail_step = id;
		plog(p, 0, id, "row 2/38 refused before powerup_rst");
		return TB_ERR_INVAL;
	}
	return TB_OK;
}

static int do_rmw(struct tb_phy_cio *p, const char *id, unsigned row, uint32_t off, uint32_t clr, uint32_t set)
{
	const struct tb_ops *o = p->cfg.ops;
	uint64_t a;
	uint32_t v;
	int r = row_ok(p, row, id);
	if (r) return r;
	a = p->cfg.row_pa[row] + off;
	v = o->read32(o->ctx, a);
	o->write32(o->ctx, a, (v & ~clr) | set);
	return TB_OK;
}

/* ADT tunable records: {w0, mask, value}; offset = sign_extend27(w0 & 0x07ffffff); skipped when w0>>27 == 31 or the
 * offset field is all ones; write only when the value changes. */
static int apply_tunable(struct tb_phy_cio *p, const char *id, unsigned row, const struct tb_phy_tunable *t)
{
	const struct tb_ops *o = p->cfg.ops;
	size_t i;
	int r;
	if (!t->rec || !t->n) return TB_OK;
	r = row_ok(p, row, id);
	if (r) return r;
	for (i = 0; i < t->n; i++) {
		uint32_t w0 = t->rec[3 * i], mask = t->rec[3 * i + 1], val = t->rec[3 * i + 2];
		uint32_t f = w0 & 0x07ffffffu, old;
		int32_t off;
		uint64_t a;
		if ((w0 >> 27) == 31u || f == 0x07ffffffu) continue;
		off = (int32_t)(f << 5) >> 5;
		if (off < 0 || (off & 3) || (uint32_t)off + 4u > p->cfg.row_len[row]) {
			p->fail_step = id;
			return TB_ERR_INVAL;
		}
		a = p->cfg.row_pa[row] + (uint32_t)off;
		old = o->read32(o->ctx, a);
		if (((old & ~mask) | val) != old)
			o->write32(o->ctx, a, (old & ~mask) | val);
	}
	return TB_OK;
}

static unsigned tun_row(unsigned s)
{
	static const uint8_t rows[TB_TUN_COUNT] = {
		TB_PHY_ROW_AXI2AF, TB_PHY_ROW_AXI2AF, TB_PHY_ROW_AXI2AF, TB_PHY_ROW_FABRIC,
		TB_PHY_ROW_COMMON_CFG, TB_PHY_ROW_AXI2AF_LIOA, TB_PHY_ROW_LN0_TX_OF_RXCLK, TB_PHY_ROW_LN1_TX_OF_RXCLK,
		TB_PHY_ROW_LN0_RX_EQ, TB_PHY_ROW_LN1_RX_EQ,
		TB_PHY_ROW_AUS40CMN, TB_PHY_ROW_AUSPLL, TB_PHY_ROW_CIO4PLL_CORE,
		TB_PHY_ROW_UC_REGS, TB_PHY_ROW_LN0_RX_TOP, TB_PHY_ROW_LN1_RX_TOP,
		TB_PHY_ROW_LN0_RX_EQ, TB_PHY_ROW_LN1_RX_EQ
	}; /* rows per slot from */
	return rows[s];
}

static int run(struct tb_phy_cio *p, const struct step *t, int flip, unsigned lane)
{
	const struct tb_ops *o = p->cfg.ops;
	const struct tb_phy_cio_hooks *h = &p->cfg.hooks;
	int r;
	for (; t->k != K_END; t++) {
		r = TB_OK;
		if (h->step) h->step(h->ctx, t->id);
		switch (t->k) {
		case K_RMW:
		case K_FLIP_RMW:
			r = do_rmw(p, t->id, t->row, t->off, t->clr << lane,
				   (t->k == K_FLIP_RMW ? (flip ? 1u : 0u) : t->set) << lane);
			if (!r && t->delay_us) o->delay_us(o->ctx, t->delay_us);
			break;
		case K_DELAY:
			o->delay_us(o->ctx, t->delay_us);
			break;
		case K_POLL:
			r = row_ok(p, t->row, t->id);
			if (!r) r = o->poll32(o->ctx, p->cfg.row_pa[t->row] + t->off, t->mask, t->want, t->timeout_us);
			if (r) plog(p, 0, t->id, "poll timeout");
			break;
		case K_MXWRAP_ON:
			if (h->mxwrap_power) r = h->mxwrap_power(h->ctx, 1); else plog(p, 1, t->id, "no mxwrap hook");
			break;
		case K_MBI:
			if (h->mbi_ready) r = h->mbi_ready(h->ctx); else plog(p, 1, t->id, "no mbi hook");
			break;
		case K_POWERUP_DONE:
			p->powerup_done = 1;
			break;
		case K_TUN: {
			unsigned s;
			for (s = t->tun_from; s < t->tun_to && !r; s++)
				r = apply_tunable(p, t->id, tun_row(s), &p->cfg.tun[s]);
			break;
		}
		default:
			r = TB_ERR_INVAL;
		}
		if (r) {
			if (!p->fail_step) p->fail_step = t->id;
			return r;
		}
	}
	return TB_OK;
}

int tb_phy_cio_init(struct tb_phy_cio *p, const struct tb_phy_cio_cfg *cfg)
{
	if (!p || !cfg || !cfg->ops || !cfg->ops->read32 || !cfg->ops->write32 || !cfg->ops->poll32 || !cfg->ops->delay_us)
		return TB_ERR_INVAL;
	/* phy 0 is the debug link (port 1); phy 3 is a fixed non-CIO port. */
	if (cfg->phy_index == 0 || cfg->phy_index > 2) return TB_ERR_INVAL;
	if (!cfg->row_pa[TB_PHY_ROW_CFG]) return TB_ERR_INVAL;
	memset(p, 0, sizeof *p);
	p->cfg = *cfg;
	return TB_OK;
}

enum tb_phy_cio_state tb_phy_cio_probe(struct tb_phy_cio *p)
{
	const struct tb_ops *o = p->cfg.ops;
	uint64_t b = p->cfg.row_pa[TB_PHY_ROW_CFG];
	uint32_t c = o->read32(o->ctx, b + R39_CTRL) & CTRL_MASK; /* only R39 +0x0 and +0x4 are read */
	uint32_t s = o->read32(o->ctx, b + R39_STAT);
	if (c == CTRL_CLAMP) return TB_PHY_OFF;
	if (c == (CTRL_MASK & ~CTRL_CLAMP) && (s & (STAT_SML_ACK | STAT_BIG_ACK)) == (STAT_SML_ACK | STAT_BIG_ACK))
		return TB_PHY_UP;
	return TB_PHY_PARTIAL;
}

int tb_phy_cio_powerup_rst(struct tb_phy_cio *p)
{
	p->fail_step = NULL;
	p->powerup_done = 0;
	p->fw_started = 0;
	return run(p, seq_a, 0, 0);
}

int tb_phy_cio_up(struct tb_phy_cio *p, int flip)
{
	int r;
	if ((r = tb_phy_cio_powerup_rst(p))) return r;
	return tb_phy_cio_up_after_rst(p, flip);
}

int tb_phy_cio_up_after_rst(struct tb_phy_cio *p, int flip)
{
	int r;
	if (!p->powerup_done) {
		p->fail_step = "B0";
		return TB_ERR_INVAL;
	}
	p->fail_step = NULL;
	if ((r = run(p, seq_b_tun, flip, 0))) return r;
	if ((r = run(p, seq_b_xbar, flip, 0))) return r;
	if ((r = run(p, seq_c_lane, flip, 0))) return r; /* C2, C3 lane 0 */
	if ((r = run(p, seq_c_lane, flip, 1))) return r; /* C4: lane 1 */
	if ((r = run(p, seq_d, flip, 0))) return r;
	p->fw_started = 1;
	if (p->cfg.downspread_disable && (r = run(p, seq_e1, flip, 0))) return r;
	return TB_OK;
}

int tb_phy_usb3_up_after_rst(struct tb_phy_cio *p, int flip)
{
	int r;
	if (!p->powerup_done) {
		p->fail_step = "U0";
		return TB_ERR_INVAL;
	}
	p->fail_step = NULL;
	if ((r = run(p, seq_u_tun, flip, 0))) return r;
	if ((r = run(p, seq_u_dptx, flip, 0))) return r;
	if ((r = run(p, flip ? seq_u_xbar1 : seq_u_xbar0, flip, 0))) return r;
	if ((r = run(p, seq_u_cmn, flip, 0))) return r;
	if ((r = run(p, seq_u_txrx, flip, flip ? 1u : 0u))) return r;
	if ((r = run(p, flip ? seq_u_swap1 : seq_u_swap0, flip, 0))) return r;
	if ((r = run(p, seq_d, flip, 0))) return r; /* D1a..D7: the CIO part C (no BIST, no downspread: extra = 0) */
	p->fw_started = 1;
	return TB_OK;
}

int tb_phy_cio_down_partb(struct tb_phy_cio *p)
{
	const struct tb_phy_cio_hooks *h = &p->cfg.hooks;
	int first = TB_OK, r;
	const char *first_id = NULL;
	const struct step *t;
	p->fail_step = NULL;
	if (h->mxwrap_power) first = h->mxwrap_power(h->ctx, 0); /* step 1: PHYMXWRAP off */
	if (first) first_id = "S1";
	/* A timeout in one step does not stop the rest: the resets and the clamp must still be asserted
	 * (macOS continues after a poll timeout, INFERRED). The first error is reported. */
	for (t = seq_down_b; t->k != K_END; t++) {
		struct step one[2];
		one[0] = *t;
		memset(&one[1], 0, sizeof one[1]);
		one[1].k = K_END;
		r = run(p, one, 0, 0);
		if (r && !first) { first = r; first_id = t->id; }
		p->fail_step = NULL;
	}
	p->powerup_done = 0;
	p->fw_started = 0;
	p->fail_step = first_id;
	return first;
}

int tb_phy_cio_down(struct tb_phy_cio *p)
{
	const struct tb_ops *o = p->cfg.ops;
	const struct tb_phy_cio_hooks *h = &p->cfg.hooks;
	int ra = TB_OK, rb;
	if (p->powerup_done && h->shutdown_parta) ra = h->shutdown_parta(h->ctx); /* partA, row 2 accessible only */
	o->delay_us(o->ctx, SHUTDOWN_PARTA_SETTLE_US);
	if (h->mbi_power_down) h->mbi_power_down(h->ctx);
	rb = tb_phy_cio_down_partb(p);
	return ra ? ra : rb;
}

int tb_phy_cio_restart(struct tb_phy_cio *p, int flip)
{
	int r;
	switch (tb_phy_cio_probe(p)) {
	case TB_PHY_OFF:
		break;
	case TB_PHY_UP:
		/* powerup_rst completed in the register state: row 2 is readable, so the full shutdown is allowed. */
		p->powerup_done = 1;
		(void)tb_phy_cio_down(p);
		break;
	default:
		/* Unknown or partial: rows 2 / 38 stay untouched; partB only. */
		p->powerup_done = 0;
		(void)tb_phy_cio_down_partb(p);
		break;
	}
	r = tb_phy_cio_up(p, flip);
	return r;
}
