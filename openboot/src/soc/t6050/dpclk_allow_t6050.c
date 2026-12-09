/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* dpclk_allow_t6050.c: the allow-list of the EL2 DP_CLK call (TB_SVC call 7, DP pixel clock 1 of ATC1 / ATC2) for the MacBook Pro with M5
 * Pro (hand-maintained). Same format and same pure checker as the other EL2 tables (tbsvc_allow.h). Owner approval 2026-12-07: these rows
 * are ADDITIVE OWN_EL2 rows; port 1 / ATC0 stay hard-denied; no row of the default table or of the monitor's tbdp table is touched.
 * They are EL2's own check, not a stage-2 barrier (no code checks guest accesses against the default table at run time).
 *
 * Evidence per row (ports: 2 = atc1, 3 = atc2). The atc1 rows are copies of the proven monitor rows of tbdp_allow_t6050.c (rows of the
 * ClkGenSOC / ATC1_COMMON_DP / atc-phy1 CFG_BLK words, used by tbcore/dp_phyclk.c under `tb dpx`). The atc2 rows are the same layout at the
 * atc2 addresses: ClkGenSOC = atc1 + 0x10, ATC2_COMMON_DP = atc1 + 0x20 (PMGR), atc-phy2 r39 = 0x383200000 (ADT, default table row
 * "atc-phy2.r39"). W0 read them on hardware (read only): ClkGenSOC atc2 dp0..3 = 0x80100000 each, ATC2_COMMON_DP_0..3 ACTUAL 0xf. The CFG_BLK
 * switch semantics (+0x14 / +0x18 control, +0x1c status) on atc2 are INFERRED from atc1 and never run on atc2.
 *  - ps.atcN.common_dp0..3 (PMGR words, 4 B each): read only; the DP clock gate read before any write (precondition TBSVC_PRE_ATC_PS).
 *  - clkgen.atcN.dp0 and dp1 (4 B each): the DP0 / DP1 source words, read and written (rate select, then poll b30 in the resumable job; pclk 2 =
 *    dp1, W5, source word at base + (pclk-1)*4 as macOS); dp2..3 read only.
 *  - atcphyN.r39: +0x14..+0x1b control (8 B, read / write), +0x1c status (4 B, read only).
 * Port-1 rows (OWN_DENY, copies of the tbdp D-rows): ClkGenSOC ATC0 dp0..3 and ATC0_COMMON_DP_0..3, so a slip of the ATC index is E_PORT1.
 * atc-phy0 r39 (0x2a3200000) is denied by the default table. Everything not listed is refused (default deny).
 * Edit together with tests/tb_host/test_tbsvc.c, which pins every row.
 */
#include "dpclk_allow.h"

#define EL2 TBSVC_OWN_EL2
#define ATC TBSVC_PRE_ATC_PS

const struct tbsvc_win dpclk_win_tab[] = {
	/* port 2 = atc1 */
	{0x2883000b8ULL, 0x4ULL, 2, EL2, ATC, ATC, "ps.atc1.common_dp0"},
	{0x2883000c0ULL, 0x4ULL, 2, EL2, ATC, ATC, "ps.atc1.common_dp1"},
	{0x2883000c8ULL, 0x4ULL, 2, EL2, ATC, ATC, "ps.atc1.common_dp2"},
	{0x2883000d0ULL, 0x4ULL, 2, EL2, ATC, ATC, "ps.atc1.common_dp3"},
	{0x280000058ULL, 0x4ULL, 2, EL2, ATC, ATC, "clkgen.atc1.dp0"},
	{0x28000005cULL, 0xcULL, 2, EL2, ATC, ATC, "clkgen.atc1.dp1-3"},
	{0x2ab200014ULL, 0x8ULL, 2, EL2, ATC, ATC, "atc-phy1.r39.dpclk_ctl"},
	{0x2ab20001cULL, 0x4ULL, 2, EL2, ATC, ATC, "atc-phy1.r39.dpclk_sta"},
	/* port 3 = atc2 */
	{0x2883000d8ULL, 0x4ULL, 3, EL2, ATC, ATC, "ps.atc2.common_dp0"},
	{0x2883000e0ULL, 0x4ULL, 3, EL2, ATC, ATC, "ps.atc2.common_dp1"},
	{0x2883000e8ULL, 0x4ULL, 3, EL2, ATC, ATC, "ps.atc2.common_dp2"},
	{0x2883000f0ULL, 0x4ULL, 3, EL2, ATC, ATC, "ps.atc2.common_dp3"},
	{0x280000068ULL, 0x4ULL, 3, EL2, ATC, ATC, "clkgen.atc2.dp0"},
	{0x28000006cULL, 0xcULL, 3, EL2, ATC, ATC, "clkgen.atc2.dp1-3"},
	{0x383200014ULL, 0x8ULL, 3, EL2, ATC, ATC, "atc-phy2.r39.dpclk_ctl"},
	{0x38320001cULL, 0x4ULL, 3, EL2, ATC, ATC, "atc-phy2.r39.dpclk_sta"},
	/* port 1 (ATC0): hard deny, copies of the tbdp D-rows */
	{0x280000048ULL, 0x10ULL, 1, TBSVC_OWN_DENY, 0, 0, "clkgen.atc0.dp0-3"},
	{0x288300098ULL, 0x20ULL, 1, TBSVC_OWN_DENY, 0, 0, "ps.atc0.common_dp0-3"},
};

#define RO(b, s, p, n) {b, s, p, TBSVC_ACC_W, n}

/* read-only rows: a write is never made */
const struct tbsvc_sub dpclk_sub_tab[] = {
	RO(0x2883000b8ULL, 0x4ULL, 2, "ro.ps.atc1.common_dp0"),
	RO(0x2883000c0ULL, 0x4ULL, 2, "ro.ps.atc1.common_dp1"),
	RO(0x2883000c8ULL, 0x4ULL, 2, "ro.ps.atc1.common_dp2"),
	RO(0x2883000d0ULL, 0x4ULL, 2, "ro.ps.atc1.common_dp3"),
	RO(0x280000060ULL, 0x8ULL, 2, "ro.clkgen.atc1.dp2-3"),
	RO(0x2ab20001cULL, 0x4ULL, 2, "ro.atc-phy1.r39.dpclk_sta"),
	RO(0x2883000d8ULL, 0x4ULL, 3, "ro.ps.atc2.common_dp0"),
	RO(0x2883000e0ULL, 0x4ULL, 3, "ro.ps.atc2.common_dp1"),
	RO(0x2883000e8ULL, 0x4ULL, 3, "ro.ps.atc2.common_dp2"),
	RO(0x2883000f0ULL, 0x4ULL, 3, "ro.ps.atc2.common_dp3"),
	RO(0x280000070ULL, 0x8ULL, 3, "ro.clkgen.atc2.dp2-3"),
	RO(0x38320001cULL, 0x4ULL, 3, "ro.atc-phy2.r39.dpclk_sta"),
};

const struct tbsvc_tabs dpclk_tabs = {dpclk_win_tab, sizeof dpclk_win_tab / sizeof dpclk_win_tab[0], dpclk_sub_tab,
				      sizeof dpclk_sub_tab / sizeof dpclk_sub_tab[0], 0, 0};

int dpclk_access_check(const uint16_t *state, uint64_t pa, uint64_t len, unsigned acc, const struct tbsvc_win **hit)
{
	int r;

	if (hit)
		*hit = 0;
	r = tbsvc_allow_check(&tbsvc_tabs_default, state, TBSVC_WHO_EL2, pa, len, acc, 0);
	if (r == TBSVC_E_PORT1 || r == TBSVC_E_INVAL) /* the default table's port-1 hard deny; its other results do not apply here */
		return r;
	return tbsvc_allow_check(&dpclk_tabs, state, TBSVC_WHO_EL2, pa, len, acc, hit);
}
