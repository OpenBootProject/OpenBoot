/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* dcpx_allow_t6050.c: the allow-list of the EL2 dcpext sessions (OB_DCPX=1) for the MacBook Pro with M5 Pro (hand-maintained). Same format
 * and same pure checker as the EL2 service tables (tbsvc_allow.h). Rows are OWN_EL2, one block of rows per dcpext instance N = 0..3
 * (dcpext0 is the one the monitor's DP video table also knows):
 *  - dcpextN ASC: CPU_CONTROL read only, the mailbox (A2I send write only, I2A receive and control read only).
 *  - dart-dcpextN (SIDs 23 and 24) and dart-dispextN (SIDs 0 and 16): header, PROTECT, enable, TCR, TTBR, error words read only; only the TLB
 *    command is written. (iBoot locks both DARTs: their tables are reached in DRAM, never through a register write.) The TCR / TTBR rows
 *    of dart-dcpextN cover SID 23 and SID 24, the two enabled SIDs. dart-dispextN: the enable word read 0x00010001 on hardware in W0 (SIDs 0 and 16),
 *    so the TCR / TTBR words of SID 16 (+0x1040 / +0x1440) are read only rows too (the hide plan walks every enabled SID). Offsets: TCR =
 *    0x1000 + 4 * sid, TTBR = 0x1400 + 4 * sid, as in openboot/src/usbpt_dart.h (USBPT_DART_OFF_TCR_BASE / _TTBR_BASE, hardware proven).
 * Addresses: the register bases of the four instances were read under OpenBoot (W0 table of the tb5-dp notes: PS, CPU_CONTROL RUN, PROTECT,
 * enable, TCR, TTBR) and are the ADT reg[0] of dcpextN, dart-dcpextN and dart-dispextN; dcpx_allow_adt_ok checks the ADT's values against
 * them at init, and a mismatch refuses that session. The offsets inside a block are dcpext0's, proven for instance 0 (tbdp_allow_t6050.c
 * rows 20-37) and read back on the other three; the SID 24 words follow the +4 per SID layout of the SID 23 words.
 *  - The SYS and FE PS words of DISPEXTn (PMGR, 0x280600000 + the offsets of the W0 table), read only: the read-only gate of the attach reads
 *    them before it touches anything of the block.
 *  - E1 (2026-12-08, read only): dart-dispextN header +0x0..+0xc, the exception bitmap +0x4000 (0x40 bytes, size chosen: not known) and the SID 16
 *    error block +0x8400 (16 words); the SID 0 block +0x8000 and TLB_CMD read-back were rows already. No write right.
 *  - W3 range flush (2026-12-08, the default flush of dart-dispext, confirmed on hardware): dart-dispextN TLB_START +0x98 and TLB_END +0xa0, one 32-bit word each, read and write; nothing else is added.
 * No PMGR write, no power row, no dispext-isoc row, no AIC row: nothing here powers or routes anything. Everything not listed is refused
 * (default deny). Edit together with tests/tb_host/test_dcpx_allow.c, which pins every row.
 */
#include "dcpx_allow.h"

#define P2 2
#define EL2 TBSVC_OWN_EL2

static const struct dcpx_allow_inst inst[DCPX_ALLOW_NINST] = {
	{0x2b2e00000ULL, 0x2b2340000ULL, 0x2b2300000ULL, 0x280600200ULL, 0x280600268ULL},
	{0x392e00000ULL, 0x392340000ULL, 0x392300000ULL, 0x280600230ULL, 0x2806002d0ULL},
	{0x302e00000ULL, 0x302340000ULL, 0x302300000ULL, 0x280600220ULL, 0x2806002a0ULL},
	{0x306e00000ULL, 0x306340000ULL, 0x306300000ULL, 0x280600228ULL, 0x2806002b8ULL},
};

const struct tbsvc_win dcpx_win_tab[] = {
	/* DISPEXT0..3 SYS and FE PS words */
	{0x280600200ULL, 0x4ULL, P2, EL2, 0, 0, "ps.dispext0.sys"},
	{0x280600268ULL, 0x4ULL, P2, EL2, 0, 0, "ps.dispext0.fe"},
	{0x280600230ULL, 0x4ULL, P2, EL2, 0, 0, "ps.dispext1.sys"},
	{0x2806002d0ULL, 0x4ULL, P2, EL2, 0, 0, "ps.dispext1.fe"},
	{0x280600220ULL, 0x4ULL, P2, EL2, 0, 0, "ps.dispext2.sys"},
	{0x2806002a0ULL, 0x4ULL, P2, EL2, 0, 0, "ps.dispext2.fe"},
	{0x280600228ULL, 0x4ULL, P2, EL2, 0, 0, "ps.dispext3.sys"},
	{0x2806002b8ULL, 0x4ULL, P2, EL2, 0, 0, "ps.dispext3.fe"},
	/* dcpext0 */
	{0x2b2e00044ULL, 0x4ULL, P2, EL2, 0, 0, "dcpext0.asc.cpu_control"},
	{0x2b2e08110ULL, 0x8ULL, P2, EL2, 0, 0, "dcpext0.asc.mbox_ctl"},
	{0x2b2e08800ULL, 0x10ULL, P2, EL2, 0, 0, "dcpext0.asc.a2i_send"},
	{0x2b2e08830ULL, 0x10ULL, P2, EL2, 0, 0, "dcpext0.asc.i2a_recv"},
	{0x2b2340004ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext0.hdr"},
	{0x2b2340080ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dcpext0.tlb_cmd"},
	{0x2b2340200ULL, 0xcULL, P2, EL2, 0, 0, "dart-dcpext0.lock"},
	{0x2b2340c00ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dcpext0.en"},
	{0x2b234105cULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext0.tcr23_24"},
	{0x2b234145cULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext0.ttbr23_24"},
	{0x2b23485c0ULL, 0x40ULL, P2, EL2, 0, 0, "dart-dcpext0.err23"},
	{0x2b2340100ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext0.err_reg"},
	{0x2b2340170ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext0.err_addr"},
	{0x2b23401c0ULL, 0x20ULL, P2, EL2, 0, 0, "dart-dcpext0.err_strm"},
	{0x2b2300000ULL, 0x10ULL, P2, EL2, 0, 0, "dart-dispext0.hdr"},
	{0x2b2300080ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext0.tlb_cmd"},
	{0x2b2300098ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext0.tlb_start"},
	{0x2b23000a0ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext0.tlb_end"},
	{0x2b2300200ULL, 0xcULL, P2, EL2, 0, 0, "dart-dispext0.lock"},
	{0x2b2300c00ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext0.en"},
	{0x2b2301000ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext0.tcr0"},
	{0x2b2301040ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext0.tcr16"},
	{0x2b2301400ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext0.ttbr0"},
	{0x2b2301440ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext0.ttbr16"},
	{0x2b2308000ULL, 0x40ULL, P2, EL2, 0, 0, "dart-dispext0.err0"},
	{0x2b2304000ULL, 0x40ULL, P2, EL2, 0, 0, "dart-dispext0.exc_bitmap"},
	{0x2b2308400ULL, 0x40ULL, P2, EL2, 0, 0, "dart-dispext0.err16"},
	{0x2b2300100ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dispext0.err_reg"},
	{0x2b2300170ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dispext0.err_addr"},
	{0x2b23001c0ULL, 0x20ULL, P2, EL2, 0, 0, "dart-dispext0.err_strm"},
	/* dcpext1 */
	{0x392e00044ULL, 0x4ULL, P2, EL2, 0, 0, "dcpext1.asc.cpu_control"},
	{0x392e08110ULL, 0x8ULL, P2, EL2, 0, 0, "dcpext1.asc.mbox_ctl"},
	{0x392e08800ULL, 0x10ULL, P2, EL2, 0, 0, "dcpext1.asc.a2i_send"},
	{0x392e08830ULL, 0x10ULL, P2, EL2, 0, 0, "dcpext1.asc.i2a_recv"},
	{0x392340004ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext1.hdr"},
	{0x392340080ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dcpext1.tlb_cmd"},
	{0x392340200ULL, 0xcULL, P2, EL2, 0, 0, "dart-dcpext1.lock"},
	{0x392340c00ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dcpext1.en"},
	{0x39234105cULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext1.tcr23_24"},
	{0x39234145cULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext1.ttbr23_24"},
	{0x3923485c0ULL, 0x40ULL, P2, EL2, 0, 0, "dart-dcpext1.err23"},
	{0x392340100ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext1.err_reg"},
	{0x392340170ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext1.err_addr"},
	{0x3923401c0ULL, 0x20ULL, P2, EL2, 0, 0, "dart-dcpext1.err_strm"},
	{0x392300000ULL, 0x10ULL, P2, EL2, 0, 0, "dart-dispext1.hdr"},
	{0x392300080ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext1.tlb_cmd"},
	{0x392300098ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext1.tlb_start"},
	{0x3923000a0ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext1.tlb_end"},
	{0x392300200ULL, 0xcULL, P2, EL2, 0, 0, "dart-dispext1.lock"},
	{0x392300c00ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext1.en"},
	{0x392301000ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext1.tcr0"},
	{0x392301040ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext1.tcr16"},
	{0x392301400ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext1.ttbr0"},
	{0x392301440ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext1.ttbr16"},
	{0x392308000ULL, 0x40ULL, P2, EL2, 0, 0, "dart-dispext1.err0"},
	{0x392304000ULL, 0x40ULL, P2, EL2, 0, 0, "dart-dispext1.exc_bitmap"},
	{0x392308400ULL, 0x40ULL, P2, EL2, 0, 0, "dart-dispext1.err16"},
	{0x392300100ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dispext1.err_reg"},
	{0x392300170ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dispext1.err_addr"},
	{0x3923001c0ULL, 0x20ULL, P2, EL2, 0, 0, "dart-dispext1.err_strm"},
	/* dcpext2 */
	{0x302e00044ULL, 0x4ULL, P2, EL2, 0, 0, "dcpext2.asc.cpu_control"},
	{0x302e08110ULL, 0x8ULL, P2, EL2, 0, 0, "dcpext2.asc.mbox_ctl"},
	{0x302e08800ULL, 0x10ULL, P2, EL2, 0, 0, "dcpext2.asc.a2i_send"},
	{0x302e08830ULL, 0x10ULL, P2, EL2, 0, 0, "dcpext2.asc.i2a_recv"},
	{0x302340004ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext2.hdr"},
	{0x302340080ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dcpext2.tlb_cmd"},
	{0x302340200ULL, 0xcULL, P2, EL2, 0, 0, "dart-dcpext2.lock"},
	{0x302340c00ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dcpext2.en"},
	{0x30234105cULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext2.tcr23_24"},
	{0x30234145cULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext2.ttbr23_24"},
	{0x3023485c0ULL, 0x40ULL, P2, EL2, 0, 0, "dart-dcpext2.err23"},
	{0x302340100ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext2.err_reg"},
	{0x302340170ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext2.err_addr"},
	{0x3023401c0ULL, 0x20ULL, P2, EL2, 0, 0, "dart-dcpext2.err_strm"},
	{0x302300000ULL, 0x10ULL, P2, EL2, 0, 0, "dart-dispext2.hdr"},
	{0x302300080ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext2.tlb_cmd"},
	{0x302300098ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext2.tlb_start"},
	{0x3023000a0ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext2.tlb_end"},
	{0x302300200ULL, 0xcULL, P2, EL2, 0, 0, "dart-dispext2.lock"},
	{0x302300c00ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext2.en"},
	{0x302301000ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext2.tcr0"},
	{0x302301040ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext2.tcr16"},
	{0x302301400ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext2.ttbr0"},
	{0x302301440ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext2.ttbr16"},
	{0x302308000ULL, 0x40ULL, P2, EL2, 0, 0, "dart-dispext2.err0"},
	{0x302304000ULL, 0x40ULL, P2, EL2, 0, 0, "dart-dispext2.exc_bitmap"},
	{0x302308400ULL, 0x40ULL, P2, EL2, 0, 0, "dart-dispext2.err16"},
	{0x302300100ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dispext2.err_reg"},
	{0x302300170ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dispext2.err_addr"},
	{0x3023001c0ULL, 0x20ULL, P2, EL2, 0, 0, "dart-dispext2.err_strm"},
	/* dcpext3 */
	{0x306e00044ULL, 0x4ULL, P2, EL2, 0, 0, "dcpext3.asc.cpu_control"},
	{0x306e08110ULL, 0x8ULL, P2, EL2, 0, 0, "dcpext3.asc.mbox_ctl"},
	{0x306e08800ULL, 0x10ULL, P2, EL2, 0, 0, "dcpext3.asc.a2i_send"},
	{0x306e08830ULL, 0x10ULL, P2, EL2, 0, 0, "dcpext3.asc.i2a_recv"},
	{0x306340004ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext3.hdr"},
	{0x306340080ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dcpext3.tlb_cmd"},
	{0x306340200ULL, 0xcULL, P2, EL2, 0, 0, "dart-dcpext3.lock"},
	{0x306340c00ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dcpext3.en"},
	{0x30634105cULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext3.tcr23_24"},
	{0x30634145cULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext3.ttbr23_24"},
	{0x3063485c0ULL, 0x40ULL, P2, EL2, 0, 0, "dart-dcpext3.err23"},
	{0x306340100ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext3.err_reg"},
	{0x306340170ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dcpext3.err_addr"},
	{0x3063401c0ULL, 0x20ULL, P2, EL2, 0, 0, "dart-dcpext3.err_strm"},
	{0x306300000ULL, 0x10ULL, P2, EL2, 0, 0, "dart-dispext3.hdr"},
	{0x306300080ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext3.tlb_cmd"},
	{0x306300098ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext3.tlb_start"},
	{0x3063000a0ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext3.tlb_end"},
	{0x306300200ULL, 0xcULL, P2, EL2, 0, 0, "dart-dispext3.lock"},
	{0x306300c00ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext3.en"},
	{0x306301000ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext3.tcr0"},
	{0x306301040ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext3.tcr16"},
	{0x306301400ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext3.ttbr0"},
	{0x306301440ULL, 0x4ULL, P2, EL2, 0, 0, "dart-dispext3.ttbr16"},
	{0x306308000ULL, 0x40ULL, P2, EL2, 0, 0, "dart-dispext3.err0"},
	{0x306304000ULL, 0x40ULL, P2, EL2, 0, 0, "dart-dispext3.exc_bitmap"},
	{0x306308400ULL, 0x40ULL, P2, EL2, 0, 0, "dart-dispext3.err16"},
	{0x306300100ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dispext3.err_reg"},
	{0x306300170ULL, 0x8ULL, P2, EL2, 0, 0, "dart-dispext3.err_addr"},
	{0x3063001c0ULL, 0x20ULL, P2, EL2, 0, 0, "dart-dispext3.err_strm"},
};

/* the access that is never made: a write to a read-only row, a read of the send register */
const struct tbsvc_sub dcpx_sub_tab[] = {
	{0x280600200ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.ps.dispext0.sys"},
	{0x280600268ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.ps.dispext0.fe"},
	{0x280600230ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.ps.dispext1.sys"},
	{0x2806002d0ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.ps.dispext1.fe"},
	{0x280600220ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.ps.dispext2.sys"},
	{0x2806002a0ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.ps.dispext2.fe"},
	{0x280600228ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.ps.dispext3.sys"},
	{0x2806002b8ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.ps.dispext3.fe"},
	{0x2b2e00044ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dcpext0.asc.cpu_control"},
	{0x2b2e08110ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dcpext0.asc.mbox_ctl"},
	{0x2b2e08800ULL, 0x10ULL, P2, TBSVC_ACC_R, "wo.dcpext0.asc.a2i_send"},
	{0x2b2e08830ULL, 0x10ULL, P2, TBSVC_ACC_W, "ro.dcpext0.asc.i2a_recv"},
	{0x2b2340004ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext0.hdr"},
	{0x2b2340200ULL, 0xcULL, P2, TBSVC_ACC_W, "ro.dart-dcpext0.lock"},
	{0x2b2340c00ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext0.en"},
	{0x2b234105cULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext0.tcr23_24"},
	{0x2b234145cULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext0.ttbr23_24"},
	{0x2b23485c0ULL, 0x40ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext0.err23"},
	{0x2b2340100ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext0.err_reg"},
	{0x2b2340170ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext0.err_addr"},
	{0x2b23401c0ULL, 0x20ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext0.err_strm"},
	{0x2b2300000ULL, 0x10ULL, P2, TBSVC_ACC_W, "ro.dart-dispext0.hdr"},
	{0x2b2300200ULL, 0xcULL, P2, TBSVC_ACC_W, "ro.dart-dispext0.lock"},
	{0x2b2300c00ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext0.en"},
	{0x2b2301000ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext0.tcr0"},
	{0x2b2301040ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext0.tcr16"},
	{0x2b2301400ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext0.ttbr0"},
	{0x2b2301440ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext0.ttbr16"},
	{0x2b2308000ULL, 0x40ULL, P2, TBSVC_ACC_W, "ro.dart-dispext0.err0"},
	{0x2b2304000ULL, 0x40ULL, P2, TBSVC_ACC_W, "ro.dart-dispext0.exc_bitmap"},
	{0x2b2308400ULL, 0x40ULL, P2, TBSVC_ACC_W, "ro.dart-dispext0.err16"},
	{0x2b2300100ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dispext0.err_reg"},
	{0x2b2300170ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dispext0.err_addr"},
	{0x2b23001c0ULL, 0x20ULL, P2, TBSVC_ACC_W, "ro.dart-dispext0.err_strm"},
	{0x392e00044ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dcpext1.asc.cpu_control"},
	{0x392e08110ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dcpext1.asc.mbox_ctl"},
	{0x392e08800ULL, 0x10ULL, P2, TBSVC_ACC_R, "wo.dcpext1.asc.a2i_send"},
	{0x392e08830ULL, 0x10ULL, P2, TBSVC_ACC_W, "ro.dcpext1.asc.i2a_recv"},
	{0x392340004ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext1.hdr"},
	{0x392340200ULL, 0xcULL, P2, TBSVC_ACC_W, "ro.dart-dcpext1.lock"},
	{0x392340c00ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext1.en"},
	{0x39234105cULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext1.tcr23_24"},
	{0x39234145cULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext1.ttbr23_24"},
	{0x3923485c0ULL, 0x40ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext1.err23"},
	{0x392340100ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext1.err_reg"},
	{0x392340170ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext1.err_addr"},
	{0x3923401c0ULL, 0x20ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext1.err_strm"},
	{0x392300000ULL, 0x10ULL, P2, TBSVC_ACC_W, "ro.dart-dispext1.hdr"},
	{0x392300200ULL, 0xcULL, P2, TBSVC_ACC_W, "ro.dart-dispext1.lock"},
	{0x392300c00ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext1.en"},
	{0x392301000ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext1.tcr0"},
	{0x392301040ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext1.tcr16"},
	{0x392301400ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext1.ttbr0"},
	{0x392301440ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext1.ttbr16"},
	{0x392308000ULL, 0x40ULL, P2, TBSVC_ACC_W, "ro.dart-dispext1.err0"},
	{0x392304000ULL, 0x40ULL, P2, TBSVC_ACC_W, "ro.dart-dispext1.exc_bitmap"},
	{0x392308400ULL, 0x40ULL, P2, TBSVC_ACC_W, "ro.dart-dispext1.err16"},
	{0x392300100ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dispext1.err_reg"},
	{0x392300170ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dispext1.err_addr"},
	{0x3923001c0ULL, 0x20ULL, P2, TBSVC_ACC_W, "ro.dart-dispext1.err_strm"},
	{0x302e00044ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dcpext2.asc.cpu_control"},
	{0x302e08110ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dcpext2.asc.mbox_ctl"},
	{0x302e08800ULL, 0x10ULL, P2, TBSVC_ACC_R, "wo.dcpext2.asc.a2i_send"},
	{0x302e08830ULL, 0x10ULL, P2, TBSVC_ACC_W, "ro.dcpext2.asc.i2a_recv"},
	{0x302340004ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext2.hdr"},
	{0x302340200ULL, 0xcULL, P2, TBSVC_ACC_W, "ro.dart-dcpext2.lock"},
	{0x302340c00ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext2.en"},
	{0x30234105cULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext2.tcr23_24"},
	{0x30234145cULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext2.ttbr23_24"},
	{0x3023485c0ULL, 0x40ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext2.err23"},
	{0x302340100ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext2.err_reg"},
	{0x302340170ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext2.err_addr"},
	{0x3023401c0ULL, 0x20ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext2.err_strm"},
	{0x302300000ULL, 0x10ULL, P2, TBSVC_ACC_W, "ro.dart-dispext2.hdr"},
	{0x302300200ULL, 0xcULL, P2, TBSVC_ACC_W, "ro.dart-dispext2.lock"},
	{0x302300c00ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext2.en"},
	{0x302301000ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext2.tcr0"},
	{0x302301040ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext2.tcr16"},
	{0x302301400ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext2.ttbr0"},
	{0x302301440ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext2.ttbr16"},
	{0x302308000ULL, 0x40ULL, P2, TBSVC_ACC_W, "ro.dart-dispext2.err0"},
	{0x302304000ULL, 0x40ULL, P2, TBSVC_ACC_W, "ro.dart-dispext2.exc_bitmap"},
	{0x302308400ULL, 0x40ULL, P2, TBSVC_ACC_W, "ro.dart-dispext2.err16"},
	{0x302300100ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dispext2.err_reg"},
	{0x302300170ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dispext2.err_addr"},
	{0x3023001c0ULL, 0x20ULL, P2, TBSVC_ACC_W, "ro.dart-dispext2.err_strm"},
	{0x306e00044ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dcpext3.asc.cpu_control"},
	{0x306e08110ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dcpext3.asc.mbox_ctl"},
	{0x306e08800ULL, 0x10ULL, P2, TBSVC_ACC_R, "wo.dcpext3.asc.a2i_send"},
	{0x306e08830ULL, 0x10ULL, P2, TBSVC_ACC_W, "ro.dcpext3.asc.i2a_recv"},
	{0x306340004ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext3.hdr"},
	{0x306340200ULL, 0xcULL, P2, TBSVC_ACC_W, "ro.dart-dcpext3.lock"},
	{0x306340c00ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext3.en"},
	{0x30634105cULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext3.tcr23_24"},
	{0x30634145cULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext3.ttbr23_24"},
	{0x3063485c0ULL, 0x40ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext3.err23"},
	{0x306340100ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext3.err_reg"},
	{0x306340170ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext3.err_addr"},
	{0x3063401c0ULL, 0x20ULL, P2, TBSVC_ACC_W, "ro.dart-dcpext3.err_strm"},
	{0x306300000ULL, 0x10ULL, P2, TBSVC_ACC_W, "ro.dart-dispext3.hdr"},
	{0x306300200ULL, 0xcULL, P2, TBSVC_ACC_W, "ro.dart-dispext3.lock"},
	{0x306300c00ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext3.en"},
	{0x306301000ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext3.tcr0"},
	{0x306301040ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext3.tcr16"},
	{0x306301400ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext3.ttbr0"},
	{0x306301440ULL, 0x4ULL, P2, TBSVC_ACC_W, "ro.dart-dispext3.ttbr16"},
	{0x306308000ULL, 0x40ULL, P2, TBSVC_ACC_W, "ro.dart-dispext3.err0"},
	{0x306304000ULL, 0x40ULL, P2, TBSVC_ACC_W, "ro.dart-dispext3.exc_bitmap"},
	{0x306308400ULL, 0x40ULL, P2, TBSVC_ACC_W, "ro.dart-dispext3.err16"},
	{0x306300100ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dispext3.err_reg"},
	{0x306300170ULL, 0x8ULL, P2, TBSVC_ACC_W, "ro.dart-dispext3.err_addr"},
	{0x3063001c0ULL, 0x20ULL, P2, TBSVC_ACC_W, "ro.dart-dispext3.err_strm"},
};

const struct tbsvc_tabs dcpx_tabs = {dcpx_win_tab, sizeof dcpx_win_tab / sizeof dcpx_win_tab[0], dcpx_sub_tab, sizeof dcpx_sub_tab / sizeof dcpx_sub_tab[0], 0, 0};

const struct dcpx_allow_inst *dcpx_allow_inst(unsigned n)
{
	return n < DCPX_ALLOW_NINST ? &inst[n] : 0;
}

int dcpx_allow_adt_ok(unsigned n, uint64_t asc, uint64_t dart_dcp, uint64_t dart_disp)
{
	const struct dcpx_allow_inst *i = dcpx_allow_inst(n);

	return i && i->asc == asc && i->dart_dcp == dart_dcp && i->dart_disp == dart_disp;
}

int dcpx_access_check(uint64_t pa, uint64_t len, unsigned acc, const struct tbsvc_win **hit)
{
	static const uint16_t state[TBSVC_NPORTS + 1]; /* no precondition bit is used: all zero */
	int r;

	if (hit)
		*hit = 0;
	r = tbsvc_allow_check(&tbsvc_tabs_default, state, TBSVC_WHO_EL2, pa, len, acc, 0);
	if (r == TBSVC_E_PORT1 || r == TBSVC_E_INVAL) /* the default table's port-1 hard deny; its other results do not apply here */
		return r;
	return tbsvc_allow_check(&dcpx_tabs, state, TBSVC_WHO_EL2, pa, len, acc, hit);
}
