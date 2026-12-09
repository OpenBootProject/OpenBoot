/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tb_phy_cio_seq.h: ATC PHY CIO-mode (USB4 / Thunderbolt) bring-up and teardown sequence, table driven.
 * Source of every constant: observed behaviour of the reference system (macOS, the ATC PHY driver, CIO mode 2).
 * Names and values are facts, no code is copied.
 *
 * Performance: this is a one-shot bring-up / teardown step. It runs only on a plug / unplug /
 * restart event. Every wait is a bounded poll through ops->poll32 with an explicit timeout; there is no
 * steady-state activity and nothing is left running afterwards.
 */
#ifndef TBCORE_PHY_CIO_SEQ_H
#define TBCORE_PHY_CIO_SEQ_H

#include "../../tbcore/tbcore_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Register-row numbers of the ATC PHY (index into the 44-record array of the reference system's ATC PHY start routine). */
enum {
	TB_PHY_ROW_TOP = 2,      /* ACIOPHY_TOP_BLK; unreadable until powerup_rst is done */
	TB_PHY_ROW_UC_REGS = 3,  /* ACIO80PHY_UC_REGS_BLK */
	TB_PHY_ROW_CMN_DIG = 4,  /* AUS40CMN_DIG_BLK (USB3 mode: DPTX inline tunables) */
	TB_PHY_ROW_AUS40CMN = 5,
	TB_PHY_ROW_AUSPLL = 8,
	TB_PHY_ROW_CIO4PLL_TOP = 9,
	TB_PHY_ROW_CIO4PLL_CORE = 10,
	TB_PHY_ROW_LN0_RX_TOP = 16,
	TB_PHY_ROW_LN0_RX_EQ = 18,
	TB_PHY_ROW_LN0_TX_OF_RXCLK = 20,
	TB_PHY_ROW_LN0_TX_TOP = 21,
	TB_PHY_ROW_LN1_RX_TOP = 25,
	TB_PHY_ROW_LN1_RX_EQ = 27,
	TB_PHY_ROW_LN1_TX_OF_RXCLK = 29,
	TB_PHY_ROW_LN1_TX_TOP = 30,
	TB_PHY_ROW_AUX_TOP = 33, /* ACIOPHY_AUX_TOP */
	TB_PHY_ROW_BIST = 35,    /* ACIOPHY_BIST_BLK: the PIPE BIST override around the USB3 pipe switch */
	TB_PHY_ROW_MXWRAP = 38,  /* MXWRAP_BLK; unreadable until powerup_rst is done */
	TB_PHY_ROW_CFG = 39,     /* ATCPHY_CFG_BLK: power-down control, always readable */
	TB_PHY_ROW_FABRIC = 40,  /* ATC_FABRIC */
	TB_PHY_ROW_AXI2AF = 41,  /* ATC0AXI2AF */
	TB_PHY_ROW_AXI2AF_LIOA = 42,
	TB_PHY_ROW_COMMON_CFG = 43,  /* ATC_COMMON_CFG */
	TB_PHY_NROWS = 44        /* 44 records, stride 0x20 */
};

/* ADT tunable slots in the exact order macOS applies them: B1, B2, B3 of. */
enum tb_phy_tun_slot {
	/* B1 aciophy_apply_tunables */
	TB_TUN_AXI2AF = 0, TB_TUN_AXI2AF_WR_DIS, TB_TUN_AXI2AF_LOCK_LOCK, TB_TUN_ATC_FABRIC,
	TB_TUN_ATC_COMMON_CFG, TB_TUN_AXI2AF_LIOA, TB_TUN_LN0_RX_CFG_TX_OF_RXCLK, TB_TUN_LN1_RX_CFG_TX_OF_RXCLK,
	TB_TUN_LN0_RX_EQ_DFLT, TB_TUN_LN1_RX_EQ_DFLT,
	/* B2 aciophy_apply_cio_tunables */
	TB_TUN_AUS40CMN_SHM, TB_TUN_AUSPLL_CORE, TB_TUN_CIO4PLL_CORE,
	/* B3 aciophy_apply_cio80_tunables */
	TB_TUN_UC_REGS_CIO_DFLT, TB_TUN_LN0_RX_TOP_CIO_DFLT, TB_TUN_LN1_RX_TOP_CIO_DFLT,
	TB_TUN_LN0_RX_EQ_CIO_DFLT, TB_TUN_LN1_RX_EQ_CIO_DFLT,
	TB_TUN_COUNT
};

/* One ADT tunable property: n records of 12 bytes {w0, mask, value}.
 * The caller copies the property of THIS atc-phy node (values differ per instance). */
struct tb_phy_tunable {
	const uint32_t *rec; /* 3 words per record; NULL or n == 0 = property absent / empty */
	size_t n;
};

/* Platform hooks for the pieces that are not MMIO of this block. NULL = step skipped (and logged). */
struct tb_phy_cio_hooks {
	void *ctx;
	/* A6 / teardown step 1: PMGR ATC1_PHYMXWRAP on/off via the atc-phy device power-state call (7|5, idx 2). */
	int (*mxwrap_power)(void *ctx, int on);
	/* D4: wait for the CIO80 PHY RTKit endpoint (the CIO80 PHY MBI). macOS waits up to 60 s;
	 * the owner of this hook must be event driven (endpoint-appeared notification), not a poll. */
	int (*mbi_ready)(void *ctx);
	/* Shutdown step 3: MBI.sendPowerDown. */
	void (*mbi_power_down)(void *ctx);
	/* Shutdown partA: tx/rx powerdown and cmn_shutdown on row 2. Registers UNKNOWN,
	 * so it is a hook until they are decoded. Called only when row 2 is accessible. */
	int (*shutdown_parta)(void *ctx);
	/* Optional trace: called with the id of each step just before it runs (NULL = off). Diagnostic only. */
	void (*step)(void *ctx, const char *id);
};

struct tb_phy_cio_cfg {
	const struct tb_ops *ops;
	unsigned phy_index;              /* atc-phy N; 1 = port 2, 2 = port 3. 0 is the debug link, 3 is not CIO */
	uint64_t row_pa[TB_PHY_NROWS];   /* PA of each row (ADT reg ranges); only the rows used need a value */
	uint32_t row_len[TB_PHY_NROWS];  /* length of each row, bounds check of tunable records */
	struct tb_phy_tunable tun[TB_TUN_COUNT];
	struct tb_phy_cio_hooks hooks;
	int downspread_disable;          /* boot-arg atc-cio-downspread-disable */
};

enum tb_phy_cio_state {
	TB_PHY_OFF = 0,     /* R39+0 low bits == 0x04: clamp on, sleeps and resets asserted (our own teardown end state) */
	TB_PHY_UP = 1,      /* R39+0 low bits == 0x1b and R39+4 bits 0,1 set: init ran through D7 */
	TB_PHY_PARTIAL = 2  /* anything else: treated as an aborted bring-up or unknown state */
};

struct tb_phy_cio {
	struct tb_phy_cio_cfg cfg;
	int powerup_done; /* row 2 / 38 may be touched only after A8 */
	int fw_started;
	const char *fail_step; /* id of the step that failed last, or NULL */
};

int tb_phy_cio_init(struct tb_phy_cio *p, const struct tb_phy_cio_cfg *cfg);

/* Decide the state from R39 +0x0 and +0x4 ONLY (always readable). */
enum tb_phy_cio_state tb_phy_cio_probe(struct tb_phy_cio *p);

/* powerup_rst only: steps A1..A8 (R39 and the PHYMXWRAP hook; rows 2 / 38 become accessible at the end). tb_phy_cio_up starts with it. */
int tb_phy_cio_powerup_rst(struct tb_phy_cio *p);

/* aciophy_phy_init(mode 2, flip): steps A1..D7 (+E1). flip = (orientation == 2). */
int tb_phy_cio_up(struct tb_phy_cio *p, int flip);

/* The part of tb_phy_cio_up after powerup_rst: B1..D7 (+E1). Refused (row 2 / 38 untouched) unless powerup_rst completed on p. */
int tb_phy_cio_up_after_rst(struct tb_phy_cio *p, int flip);

/* aciophy_phy_init(mode 4, flip) after powerup_rst: one USB3 lane on the ATC PHY, the other pair free (direct USB3, no CIO).
 * B1 common tunables, the USB tunables (AUS40CMN_SHM, AUSPLL_CORE, CIO4PLL_CORE), the DPTX inline tunables and the AUSPLL_CORE blob again,
 * the mode-4 crossbar, cmn_rm_ovrd, txrx_rm_ovrd(flip), USB_LN_SWAP = flip, then the CIO part C (MXWRAP idle, PHY CPU hook, UC_TNBL_DONE,
 * PHY reset release). Refused (row 2 / 38 untouched) unless powerup_rst completed on p. Undone by tb_phy_cio_down_partb. */
int tb_phy_usb3_up_after_rst(struct tb_phy_cio *p, int flip);

/* shutdown_partB only: R39 and PMGR only, never row 2 / 38; safe from any partial state. */
int tb_phy_cio_down_partb(struct tb_phy_cio *p);

/* aciophy_phy_shutdown: partA (hook) -> 200 us -> MBI power-down -> partB. */
int tb_phy_cio_down(struct tb_phy_cio *p);

/* Restart decision: OFF -> up; PARTIAL -> partB then up; UP -> full down then up. */
int tb_phy_cio_restart(struct tb_phy_cio *p, int flip);

#ifdef __cplusplus
}
#endif

#endif /* TBCORE_PHY_CIO_SEQ_H */
