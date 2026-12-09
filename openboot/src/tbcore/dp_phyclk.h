/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* dp_phyclk.h: the PHY side of a DP tunnel's pixel clock k (macOS AppleTypeCPhy setLinkRate / initDPTunnel ->
 * aciophy_configure_dp_clks), over tb_ops. Pure: every register access goes through the ops (the TB_DP_VIDEO monitor binds them to
 * its allow-list accessors).
 *
 * Sequence per rate change of pclk 1 (pclk 1 and 2 are implemented: dpin k -> PCLK k+1, H0 capture "setLinkRate ... pclk 1/2"; 3 and 4 are refused):
 *   gate:     the ATCn_COMMON_DP_(k-1) PS word must read ACTUAL on (0xf); else refused before any write (it is never written here);
 *   source:   ClkGenSOC 0x280000048 + atc*0x10 + (k-1)*4: keep [31:28] and [23:0], [27:24] = src (0x06->10, 0x0a->9, 0x14->8,
 *             0x1e->7), then wait b30 == 0 (macOS waitReg32, 8 ms) (PROVEN, static S1a 5.5);
 *   switch:   ATC PHY CFG_BLK (ADT reg row 39) +0x14 [2:0] = 1 (on) / 7 (off), b12 = UHBR (0 for the four rates here); +0x18 b1 = on;
 *             wait +0x1c b1 == on (macOS 5 x 1 ms) (PROVEN, static S15 1.4.7). Only those bits change.
 *   rate 0:   the switch alone, off (no clock source write: macOS writes the source only for a nonzero rate).
 * The init of a tunnel (openTunnel -> initDPTunnel, all rates 0) is the rate-0 switch sequence.
 * UHBR rates (0x81, 0x82) are refused: their PHY pclk path is UNKNOWN (S1a Q8).
 */
#ifndef TBCORE_DP_PHYCLK_H
#define TBCORE_DP_PHYCLK_H

#include "tbcore_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
	TB_PCLK_ERR_GATE = -110, /* ATCn_COMMON_DP_(k-1) does not read ACTUAL on */
	TB_PCLK_ERR_RATE = -111, /* rate not one of 0, 0x06, 0x0a, 0x14, 0x1e */
	TB_PCLK_ERR_SRC = -112,  /* ClkGenSOC busy bit 30 did not clear */
	TB_PCLK_ERR_SW = -113    /* CFG_BLK +0x1c status did not follow */
};
#define TB_PCLK_PENDING 1 /* tb_dp_phyclk_step: the job needs another call */

#define TB_PCLK_SRC_BUSY (1u << 30)
#define TB_PCLK_SRC_MASK 0x0f000000u
#define TB_PCLK_SRC_US 8000u  /* macOS waitReg32 0x2ee00 ticks at 24 MHz */
#define TB_PCLK_SW_US 5000u   /* macOS 5 x 1 ms */
#define TB_PCLK_SEL 0x14u
#define TB_PCLK_EN 0x18u
#define TB_PCLK_STA 0x1cu
#define TB_PCLK_SEL1_MASK 0x7u
#define TB_PCLK_UHBR1 (1u << 12)
#define TB_PCLK_EN1 (1u << 1)

struct tb_pclk_cfg {
	unsigned atc;      /* 1 or 2 (atc0 is the debug link: refused) */
	uint64_t clkgen;   /* ClkGenSOC base, 0x280000000 */
	uint64_t cfgblk;   /* ATC PHY CFG_BLK (reg row 39) of that atc */
	uint64_t ps_dp[4]; /* the ATCn_COMMON_DP_0..3 PS words */
};

/* the ClkGenSOC source for a DPCD link-rate code, 0 for an unsupported one */
unsigned tb_dp_pclk_src(unsigned rate);
/* the ClkGenSOC word of pclk k (1..4) of the atc */
uint64_t tb_dp_pclk_src_addr(const struct tb_pclk_cfg *c, unsigned pclk);

/* the rate change of pclk (1 only). TB_OK or a TB_PCLK_ERR_* / TB_ERR_INVAL; nothing is written after a refusal or a timeout. */
int tb_dp_phyclk_set(const struct tb_ops *o, const struct tb_pclk_cfg *c, unsigned pclk, unsigned rate);
/* openTunnel's initDPTunnel for pclk (1 only): the switch off (rate 0) */
int tb_dp_phyclk_init_tunnel(const struct tb_ops *o, const struct tb_pclk_cfg *c, unsigned pclk);

/* The same sequence as a resumable job, for a caller that must not wait (an HVC, the EL2 tick): start does the gate check and the
 * source write, every step does one stage (at most 2 accesses, never poll32 / delay_us), the deadlines are checked against the
 * caller's clock (now_us, microseconds). The write log of start + steps equals that of tb_dp_phyclk_set. After an error or a
 * timeout nothing more is written. */
enum { TB_PCLK_J_SRC_WAIT = 0, TB_PCLK_J_SW_SEL, TB_PCLK_J_SW_EN, TB_PCLK_J_SW_WAIT, TB_PCLK_J_DONE };

struct tb_pclk_job {
	unsigned stage;
	unsigned pclk;
	unsigned rate;
	uint64_t deadline_us; /* of the current wait stage */
	int err;              /* TB_OK or the TB_PCLK_ERR_* / TB_ERR_INVAL that ended the job */
};

/* checks as tb_dp_phyclk_set; returns TB_PCLK_PENDING (job running) or an error (job DONE with err set, nothing written). <= 3 accesses. */
int tb_dp_phyclk_start(const struct tb_ops *o, const struct tb_pclk_cfg *c, struct tb_pclk_job *j, unsigned pclk, unsigned rate,
		       uint64_t now_us);
/* one stage: TB_PCLK_PENDING, TB_OK when DONE (also on later calls), or the error (repeated on later calls, no access). <= 2 accesses. */
int tb_dp_phyclk_step(const struct tb_ops *o, const struct tb_pclk_cfg *c, struct tb_pclk_job *j, uint64_t now_us);

#ifdef __cplusplus
}
#endif

#endif
