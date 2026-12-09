/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbdp_allow_t6050.c: the allow-list of the monitor's DP video path (TB_DP_VIDEO=1 only: `tb dpx`, `tb dpx` steps of `tb off`) for the
 * MacBook Pro with M5 Pro (hand-maintained). Same format and the same pure checker as the EL2 service tables (tbsvc_allow.h); this
 * table is checked by the static accessors of tbmon_dp.c after a port-1 check against the default table (tbsvc_tabs_default).
 *
 * Rows (plan tb5-dp v2 section 2, amendment 2026-12-06): port 2 only (XDR A = atc1-dpin0 -> dcpext0 core 0), owner EL2.
 *  - PMGR PS words of DISPEXT0 / DISPEXT1 / ATC1_COMMON_DP_0..3: read only (no PS write anywhere in this path).
 *  - ClkGenSOC ATC1 DP0 source (0x58) and the ATC PHY 1 CFG_BLK DP clock switch (+0x14..+0x1f): the PCLK1 clock of SetLinkRate.
 *  - atc1-dpin0 and atc1-dpxbar: the dpin handshake and the crossbar connect / bring-up / take-down (dp_seq.c).
 *  - dcpext0 ASC: CPU_CONTROL read only, the mailbox (A2I send write only, I2A receive and control read only).
 *  - dart-dcpext0 / dart-dispext0: header, PROTECT, enable, TCR, TTBR, error words read only; only the TLB command is written (and, for dart-dispext0, TLB_START +0x98 / TLB_END +0xa0 of the W3 range flush).
 *    (iBoot locks both DARTs: their tables are reached in DRAM, as dcp_zc does, never through a register write.)
 *  - dispext0 dptx_cio_wrap: DCP-owned, read only.
 * Port-1 rows (OWN_DENY): the ATC0 words next to the new rows, so a slip of the ATC index is E_PORT1, not an access.
 * Everything not listed is refused (default deny): every PS write, every DART TCR / TTBR / enable / PROTECT write, the second DART
 * windows, dcpext0 reg[1], ClkGenSOC ATC2 / ATC3. Edit together with tests/tb_host/test_tbdp_allow.c, which pins every row.
 */
#include "tbdp_allow.h"

#define P2 2
#define EL2 TBSVC_OWN_EL2
#define ATC TBSVC_PRE_ATC_PS
#define TUN TBSVC_PRE_TUNNEL
#define DX TBSVC_PRE_DISPX0
#define RUN TBSVC_PRE_DCPX0_RUN

const struct tbsvc_win tbdp_win_tab[] = {
	/* 1-4 DISPEXT0 PS words */
	{0x280600200ULL, 0x4ULL, P2, EL2, 0, 0, "ps.dispext0.sys"},
	{0x280600268ULL, 0x4ULL, P2, EL2, 0, 0, "ps.dispext0.fe"},
	{0x280600270ULL, 0x4ULL, P2, EL2, 0, 0, "ps.dispext0.adma"},
	{0x280600278ULL, 0x4ULL, P2, EL2, 0, 0, "ps.dispext0.cpu"},
	/* 5-8 DISPEXT1 PS words (log only) */
	{0x280600230ULL, 0x4ULL, P2, EL2, 0, 0, "ps.dispext1.sys"},
	{0x2806002d0ULL, 0x4ULL, P2, EL2, 0, 0, "ps.dispext1.fe"},
	{0x2806002d8ULL, 0x4ULL, P2, EL2, 0, 0, "ps.dispext1.adma"},
	{0x2806002e0ULL, 0x4ULL, P2, EL2, 0, 0, "ps.dispext1.cpu"},
	/* 9-12 ATC1_COMMON_DP_0..3 PS words */
	{0x2883000b8ULL, 0x4ULL, P2, EL2, 0, 0, "ps.atc1.common_dp0"},
	{0x2883000c0ULL, 0x4ULL, P2, EL2, 0, 0, "ps.atc1.common_dp1"},
	{0x2883000c8ULL, 0x4ULL, P2, EL2, 0, 0, "ps.atc1.common_dp2"},
	{0x2883000d0ULL, 0x4ULL, P2, EL2, 0, 0, "ps.atc1.common_dp3"},
	/* 13-16 the PCLK1 clock */
	{0x280000058ULL, 0x4ULL, P2, EL2, ATC, ATC | TUN, "clkgen.atc1.dp0"},
	{0x28000005cULL, 0xcULL, P2, EL2, ATC, 0, "clkgen.atc1.dp1-3"},
	{0x2ab200014ULL, 0x8ULL, P2, EL2, ATC, ATC | TUN, "atc-phy1.r39.dpclk_ctl"},
	{0x2ab20001cULL, 0x4ULL, P2, EL2, ATC, 0, "atc-phy1.r39.dpclk_sta"},
	/* 17-19 dpin0 and the crossbar */
	{0x2a9e50000ULL, 0x14ULL, P2, EL2, TUN, TUN, "atc1-dpin0"},
	{0x2ab24c000ULL, 0x50ULL, P2, EL2, ATC, ATC | TUN, "atc1-dpxbar.ctl"},
	{0x2ab24c800ULL, 0x30ULL, P2, EL2, ATC, 0, "atc1-dpxbar.sta"},
	/* 20-23 dcpext0 ASC */
	{0x2b2e00044ULL, 0x4ULL, P2, EL2, DX, 0, "dcpext0.asc.cpu_control"},
	{0x2b2e08110ULL, 0x8ULL, P2, EL2, DX | RUN, 0, "dcpext0.asc.mbox_ctl"},
	{0x2b2e08800ULL, 0x10ULL, P2, EL2, 0, DX | RUN, "dcpext0.asc.a2i_send"},
	{0x2b2e08830ULL, 0x10ULL, P2, EL2, DX | RUN, 0, "dcpext0.asc.i2a_recv"},
	/* 24-30 dart-dcpext0 (SID 23) */
	{0x2b2340004ULL, 0x8ULL, P2, EL2, DX, 0, "dart-dcpext0.hdr"},
	{0x2b2340080ULL, 0x4ULL, P2, EL2, DX, DX, "dart-dcpext0.tlb_cmd"},
	{0x2b2340200ULL, 0xcULL, P2, EL2, DX, 0, "dart-dcpext0.lock"},
	{0x2b2340c00ULL, 0x4ULL, P2, EL2, DX, 0, "dart-dcpext0.en"},
	{0x2b234105cULL, 0x4ULL, P2, EL2, DX, 0, "dart-dcpext0.tcr23"},
	{0x2b234145cULL, 0x4ULL, P2, EL2, DX, 0, "dart-dcpext0.ttbr23"},
	{0x2b23485c0ULL, 0x40ULL, P2, EL2, DX, 0, "dart-dcpext0.err23"},
	/* 31-37 dart-dispext0 (SID 0) */
	{0x2b2300000ULL, 0x10ULL, P2, EL2, DX, 0, "dart-dispext0.hdr"}, /* E1: +0x0..+0xc */
	{0x2b2300080ULL, 0x4ULL, P2, EL2, DX, DX, "dart-dispext0.tlb_cmd"},
	{0x2b2300098ULL, 0x4ULL, P2, EL2, DX, DX, "dart-dispext0.tlb_start"},
	{0x2b23000a0ULL, 0x4ULL, P2, EL2, DX, DX, "dart-dispext0.tlb_end"},
	{0x2b2300200ULL, 0xcULL, P2, EL2, DX, 0, "dart-dispext0.lock"},
	{0x2b2300c00ULL, 0x4ULL, P2, EL2, DX, 0, "dart-dispext0.en"},
	{0x2b2301000ULL, 0x4ULL, P2, EL2, DX, 0, "dart-dispext0.tcr0"},
	{0x2b2301400ULL, 0x4ULL, P2, EL2, DX, 0, "dart-dispext0.ttbr0"},
	{0x2b2308000ULL, 0x40ULL, P2, EL2, DX, 0, "dart-dispext0.err0"},
	/* 38 */
	{0x2b2120000ULL, 0x20ULL, P2, EL2, DX, 0, "dispext0.dptx_cio_wrap"},
	/* 2026-12-08, owner decision: the dart8110 error registers of both DARTs, read only (ERROR 0x100, ERROR_MASK 0x104, ERROR_ADDR 0x170 / 0x174, stream words 0x1c0..0x1dc).
	 * Layout from the m1n1 dart8110 model (dbg_rsmdart.h); no write, no DIAG_LOCK, no other word of the block. */
	{0x2b2340100ULL, 0x8ULL, P2, EL2, DX, 0, "dart-dcpext0.err_reg"},
	{0x2b2340170ULL, 0x8ULL, P2, EL2, DX, 0, "dart-dcpext0.err_addr"},
	{0x2b23401c0ULL, 0x20ULL, P2, EL2, DX, 0, "dart-dcpext0.err_strm"},
	{0x2b2300100ULL, 0x8ULL, P2, EL2, DX, 0, "dart-dispext0.err_reg"},
	{0x2b2300170ULL, 0x8ULL, P2, EL2, DX, 0, "dart-dispext0.err_addr"},
	{0x2b23001c0ULL, 0x20ULL, P2, EL2, DX, 0, "dart-dispext0.err_strm"},
	/* 2026-12-08, E1 (read only): the exception bitmap +0x4000 (size 0x40 chosen: not known) and the SID 16 error block +0x8400 of dart-dispext0 */
	{0x2b2304000ULL, 0x40ULL, P2, EL2, DX, 0, "dart-dispext0.exc_bitmap"},
	{0x2b2308400ULL, 0x40ULL, P2, EL2, DX, 0, "dart-dispext0.err16"},
	/* D1-D6: port-1 (debug link, ATC0) words next to the rows above: hard deny */
	{0x280000048ULL, 0x10ULL, 1, TBSVC_OWN_DENY, 0, 0, "clkgen.atc0.dp0-3"},
	{0x280600208ULL, 0x4ULL, 1, TBSVC_OWN_DENY, 0, 0, "ps.atc0.common"},
	{0x280600280ULL, 0x10ULL, 1, TBSVC_OWN_DENY, 0, 0, "ps.atc0.cio_pcie"},
	{0x280600338ULL, 0x18ULL, 1, TBSVC_OWN_DENY, 0, 0, "ps.atc0.cio_sub"},
	{0x288300148ULL, 0x18ULL, 1, TBSVC_OWN_DENY, 0, 0, "ps.atc0.usb_aon_usb_phymx"},
	{0x288300098ULL, 0x20ULL, 1, TBSVC_OWN_DENY, 0, 0, "ps.atc0.common_dp0-3"},
};

#define RO(b, s, n) {b, s, P2, TBSVC_ACC_W, n}

const struct tbsvc_sub tbdp_sub_tab[] = {
	RO(0x280600200ULL, 0x4ULL, "ro.ps.dispext0.sys"),
	RO(0x280600268ULL, 0x4ULL, "ro.ps.dispext0.fe"),
	RO(0x280600270ULL, 0x4ULL, "ro.ps.dispext0.adma"),
	RO(0x280600278ULL, 0x4ULL, "ro.ps.dispext0.cpu"),
	RO(0x280600230ULL, 0x4ULL, "ro.ps.dispext1.sys"),
	RO(0x2806002d0ULL, 0x4ULL, "ro.ps.dispext1.fe"),
	RO(0x2806002d8ULL, 0x4ULL, "ro.ps.dispext1.adma"),
	RO(0x2806002e0ULL, 0x4ULL, "ro.ps.dispext1.cpu"),
	RO(0x2883000b8ULL, 0x4ULL, "ro.ps.atc1.common_dp0"),
	RO(0x2883000c0ULL, 0x4ULL, "ro.ps.atc1.common_dp1"),
	RO(0x2883000c8ULL, 0x4ULL, "ro.ps.atc1.common_dp2"),
	RO(0x2883000d0ULL, 0x4ULL, "ro.ps.atc1.common_dp3"),
	RO(0x28000005cULL, 0xcULL, "ro.clkgen.atc1.dp1-3"),
	RO(0x2ab20001cULL, 0x4ULL, "ro.atc-phy1.r39.dpclk_sta"),
	RO(0x2ab24c800ULL, 0x30ULL, "ro.atc1-dpxbar.sta"),
	RO(0x2b2e00044ULL, 0x4ULL, "ro.dcpext0.asc.cpu_control"),
	RO(0x2b2e08110ULL, 0x8ULL, "ro.dcpext0.asc.mbox_ctl"),
	RO(0x2b2e08830ULL, 0x10ULL, "ro.dcpext0.asc.i2a_recv"),
	RO(0x2b2340004ULL, 0x8ULL, "ro.dart-dcpext0.hdr"),
	RO(0x2b2340200ULL, 0xcULL, "ro.dart-dcpext0.lock"),
	RO(0x2b2340c00ULL, 0x4ULL, "ro.dart-dcpext0.en"),
	RO(0x2b234105cULL, 0x4ULL, "ro.dart-dcpext0.tcr23"),
	RO(0x2b234145cULL, 0x4ULL, "ro.dart-dcpext0.ttbr23"),
	RO(0x2b23485c0ULL, 0x40ULL, "ro.dart-dcpext0.err23"),
	RO(0x2b2300000ULL, 0x10ULL, "ro.dart-dispext0.hdr"),
	RO(0x2b2300200ULL, 0xcULL, "ro.dart-dispext0.lock"),
	RO(0x2b2300c00ULL, 0x4ULL, "ro.dart-dispext0.en"),
	RO(0x2b2301000ULL, 0x4ULL, "ro.dart-dispext0.tcr0"),
	RO(0x2b2301400ULL, 0x4ULL, "ro.dart-dispext0.ttbr0"),
	RO(0x2b2308000ULL, 0x40ULL, "ro.dart-dispext0.err0"),
	RO(0x2b2120000ULL, 0x20ULL, "ro.dispext0.dptx_cio_wrap"),
	RO(0x2b2340100ULL, 0x8ULL, "ro.dart-dcpext0.err_reg"),
	RO(0x2b2340170ULL, 0x8ULL, "ro.dart-dcpext0.err_addr"),
	RO(0x2b23401c0ULL, 0x20ULL, "ro.dart-dcpext0.err_strm"),
	RO(0x2b2300100ULL, 0x8ULL, "ro.dart-dispext0.err_reg"),
	RO(0x2b2300170ULL, 0x8ULL, "ro.dart-dispext0.err_addr"),
	RO(0x2b23001c0ULL, 0x20ULL, "ro.dart-dispext0.err_strm"),
	RO(0x2b2304000ULL, 0x40ULL, "ro.dart-dispext0.exc_bitmap"),
	RO(0x2b2308400ULL, 0x40ULL, "ro.dart-dispext0.err16"),
	{0x2b2e08800ULL, 0x10ULL, P2, TBSVC_ACC_R, "wo.dcpext0.asc.a2i_send"},
	RO(0x2a9e50000ULL, 0x4ULL, "ro.atc1-dpin0.hpd"),
	RO(0x2a9e50010ULL, 0x4ULL, "ro.atc1-dpin0.ack"),
	RO(0x2ab24c040ULL, 0x4ULL, "ro.atc1-dpxbar.mux1"),
};

const struct tbsvc_tabs tbdp_tabs = {tbdp_win_tab, sizeof tbdp_win_tab / sizeof tbdp_win_tab[0], tbdp_sub_tab, sizeof tbdp_sub_tab / sizeof tbdp_sub_tab[0], 0, 0};

/* PS word: ACTUAL [7:4], TARGET [3:0] */
#define PS_ACTUAL(v) (((v) >> 4) & 0xfu)

int tbdp_dispx0_ok(uint32_t sys, uint32_t fe, uint32_t cpu)
{
	unsigned c = PS_ACTUAL(cpu);

	return PS_ACTUAL(sys) == 0xfu && PS_ACTUAL(fe) == 0xfu && (c == 0xfu || c == 0x4u); /* CPU 4 = auto-PM idle of a running DCP (H0 part 2) */
}

int tbdp_access_check(const uint16_t *state, uint64_t pa, uint64_t len, unsigned acc, const struct tbsvc_win **hit)
{
	int r;

	if (hit)
		*hit = 0;
	r = tbsvc_allow_check(&tbsvc_tabs_default, state, TBSVC_WHO_EL2, pa, len, acc, 0);
	if (r == TBSVC_E_PORT1 || r == TBSVC_E_INVAL) /* the default table's port-1 hard deny; its other results do not apply here */
		return r;
	return tbsvc_allow_check(&tbdp_tabs, state, TBSVC_WHO_EL2, pa, len, acc, hit);
}
