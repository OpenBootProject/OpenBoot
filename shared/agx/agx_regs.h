// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* MMIO windows and register offsets of the AGX G17X GPU (ADT arm-io/sgx, compatible gpu,t6050) as the
 * macOS kext uses them. Constants only. GFX/MMU offsets are relative to AGX_GFX_WIN_BASE, ASC offsets
 * to the ASC core base.
 *
 * Provenance per agx.h: every constant carries   observation <page>:<line> [PROVEN|INFERRED|UNRESOLVED]
 * with <page> relative to <kb>. Labels are the observed behaviour's own, never raised.
 * A register whose offset the observation leaves UNRESOLVED has no define here, only a note saying so. */
#ifndef AGX_REGS_H
#define AGX_REGS_H

#include <stdint.h>

/* ------------------------------------------------------------------------------------------------
 * Windows (ADT reg of arm-io/sgx; the kext maps them at probe, no register access in that step)
 * [PROVEN]
 * ---------------------------------------------------------------------------------------------- */
/* GPU register window, EDT range 0, mapped to accel+0x348 and accel+0x13218 (feature byte bit 0) */
#define AGX_GFX_WIN_BASE 0x2300000000ull
#define AGX_GFX_WIN_LEN  0x3fdc000ull
/* Fender direct window, EDT range 1, mapped to accel+0x13328 (feature byte bit 2); = GPU window + 0xd00000,
 * so every PIO region below lies in both; which window a path uses is per function */
#define AGX_GFX_FENDER_WIN_BASE 0x2300d00000ull
#define AGX_GFX_FENDER_WIN_LEN  0x177000ull

/* The host PIO region table AGFPIOGFXHALRelativeOffsetTableG17X (20 entries of type, GPU-window base,
 * size) is agx_fw_pio_regions[] in agx_fwinit.c; the GFX/MMU offsets below all fall inside its rows
 * ( [PROVEN table]). */

/* ------------------------------------------------------------------------------------------------
 * Chip identity (readChipInfo <kext address>), region 0x1f
 * ---------------------------------------------------------------------------------------------- */
/* byte 3 == 0x0b selects the G17X family, byte 2 the variant   observation index/registers.tsv:3919 [PROVEN] */
#define AGX_GFX_CHIP_INFO_0 0xd04000u
#define AGX_GFX_CHIP_INFO_0_FAMILY_SHIFT 24
#define AGX_GFX_CHIP_INFO_0_FAMILY_MASK  0xffu
#define AGX_GFX_CHIP_FAMILY_G17X 0x0bu
/* read on the indirect path, value discarded                   observation index/registers.tsv:3920 [PROVEN] */
#define AGX_GFX_CHIP_INFO_1 0xd04008u
/* GPU topology fields (field meaning INFERRED)                 observation index/registers.tsv:3921-3924 [PROVEN read] */
#define AGX_GFX_CHIP_INFO_2 0xd04010u
#define AGX_GFX_CHIP_INFO_3 0xd04014u
#define AGX_GFX_CHIP_INFO_4 0xd04018u
#define AGX_GFX_CHIP_INFO_5 0xd0401cu
/* 16-byte block read by readChipInfo through an IOMemoryDescriptor: u64 at +0 (config+0x10), u32 at +8
 * (config+0x18); base INFERRED to be the GPU window [PROVEN read] */
#define AGX_GFX_CHIP_CFG_BLOCK     0xe01500u
#define AGX_GFX_CHIP_CFG_BLOCK_LEN 16u

/* ------------------------------------------------------------------------------------------------
 * Fender power and GPC block
 * ---------------------------------------------------------------------------------------------- */
/* dynamic Fender gating; outside every PIO region (direct path). enable = AND 0xfffffff9 (clears bits 2:1),
 * disable = OR bit 2                                           observation index/registers.tsv:3925 [PROVEN] */
#define AGX_GFX_FENDER_DYN_GATE             0xd06030u
#define AGX_GFX_FENDER_DYN_GATE_ENABLE_MASK 0xfffffff9u
#define AGX_GFX_FENDER_DYN_GATE_DISABLED    (1u << 2)
/* The word halWaitForFenderPowerGate polls = the GFX PMGR PS word; read through the GPU window base accel+0x348,
 * outside every PIO region   observation index/registers.tsv:3929 [PROVEN address and test].
 * Polarity: bits 7:4 are the ACTUAL level, 0 = OFF, 0xf = ON; the poll waits for 0 = the power-OFF wait
 *; the older "== 0 means ungated" gloss
 * is corrected at */
#define AGX_GFX_FENDER_PG_STATUS            0xe80110u
#define AGX_GFX_FENDER_PG_STATUS_ACTUAL_MASK 0xf0u
/* GPC performance state bits 3:0 (0 when the Fender is gated)  observation index/registers.tsv:3926 [PROVEN bits] */
#define AGX_GFX_GPC_PERF_STATE      0xe01000u
#define AGX_GFX_GPC_PERF_STATE_MASK 0xfu
/* GPC host interrupt enable: bit 0 = type 0 (sleep), bit 1 = type 1, bit 2 = type 2; RMW (OR) for t = 0..2,
 * enableGPCHostInterrupts(t >= 3) writes 0                     observation index/registers.tsv:3927 [PROVEN] */
#define AGX_GFX_GPC_HOST_IRQ_EN         0xe01010u
#define AGX_GFX_GPC_HOST_IRQ_EN_TYPE(t) (1u << (t))
/* GPC host interrupt status: read; nonzero value written back (W1C INFERRED)
 *                                                              observation index/registers.tsv:3928 [PROVEN access] */
#define AGX_GFX_GPC_HOST_IRQ_STATUS 0xe01014u

/* ------------------------------------------------------------------------------------------------
 * UAT / GPU MMU control block, region 0x1f (setupMMUConfig <kext address>). Write order and values
 * are the MMU module's business; only names, offsets and the constant values live here.
 * ---------------------------------------------------------------------------------------------- */
/* The UAT window is 0x2300d08000 = AGX_GFX_WIN_BASE + 0xd08000 (iBoot vendor function writes 0x2300d08008 first)
 * [PROVEN] */
/* read first: nonzero = the MMU is already owned (iBoot ran its enable path, 0xd08000 |= 1): the kext's whole config
 * block, 0xd08014/18 included, is skipped and so is ours (agx_uat_attach only adds a GPTBAT record and the 0xd08030
 * invalidate, D:2043-2045); written 1 last when zero
 *                                                             observation index/registers.tsv:3906 [PROVEN];
 *                                                             guard [PROVEN; which boots take which path INFERRED] */
#define AGX_MMU_UAT_MMU_ENABLE       0xd08000u
#define AGX_MMU_UAT_MMU_ENABLE_VALUE 1u
/* bits 9:0 = 0x3ff = context count - 1 for 1024 16-byte records (count INFERRED) observation index/registers.tsv:3917 [PROVEN value] */
#define AGX_MMU_UAT_CFG_J       0xd08004u
#define AGX_MMU_UAT_CFG_J_VALUE 0x3ffu
/* constant 1, meaning UNRESOLVED                              observation index/registers.tsv:3916 [PROVEN value] */
#define AGX_MMU_UAT_CFG_I       0xd08008u
#define AGX_MMU_UAT_CFG_I_VALUE 1u
/* constant 0 each                                             observation index/registers.tsv:3910-3915 [PROVEN] */
#define AGX_MMU_UAT_CFG_C 0xd0800cu
#define AGX_MMU_UAT_CFG_D 0xd08010u
#define AGX_MMU_UAT_CFG_E 0xd0801cu
#define AGX_MMU_UAT_CFG_F 0xd08020u
#define AGX_MMU_UAT_CFG_G 0xd08024u
#define AGX_MMU_UAT_CFG_H 0xd08028u
/* constant 0x80d8 each (two identical words, likely per-bank context config), meaning UNRESOLVED
 *                                                             observation index/registers.tsv:3908-3909 [PROVEN value] */
#define AGX_MMU_UAT_CFG_A        0xd08014u
#define AGX_MMU_UAT_CFG_B        0xd08018u
#define AGX_MMU_UAT_CFG_AB_VALUE 0x80d8u
/* what iBoot leaves in 0xd08014/18 (0x80d8 | 0x360000; the extra bits 21, 20, 18, 17 UNRESOLVED). Never written by the
 * driver: it is live exactly when the 0xd08000 guard is nonzero [PROVEN value; bits UNRESOLVED] */
#define AGX_MMU_UAT_CFG_AB_VALUE_IBOOT 0x3680d8u
/* bits 27:0 = (GPTBAT PA >> 14) & 0x0fffffff; GPTBAT = one zeroed 16 KiB page, 16-byte record per context
 *                                                             observation index/registers.tsv:3907, :3939 [PROVEN] */
#define AGX_MMU_UAT_TTBA_ROOT       0xd0802cu
#define AGX_MMU_UAT_TTBA_ROOT_SHIFT 14
#define AGX_MMU_UAT_TTBA_ROOT_MASK  0x0fffffffu
/* TTBA invalidate: (ctx << 8) | range flags, then read back; flag values UNRESOLVED (D:2017-2019); the only writer
 * (AGXSecureMonitor::invalidateGPUTTBACache) is called by setClientContextID with flags 0 (D:1982-1988), which is what
 * agx_uat_attach writes; no caller found for unmap
 *                                                             observation index/registers.tsv:3918, :3941 [PROVEN write], :1289 [UNRESOLVED flags] */
#define AGX_MMU_UAT_TLB_INVAL           0xd08030u
#define AGX_MMU_UAT_TLB_INVAL_CTX_SHIFT 8

/* MCW DS-ID block, region 0x24 (handleMCWInterrupt <kext address>) */
/* bit 1 = DS-ID clear completion; bit 1 clear with a nonzero value panics the kext
 *                                                             observation index/registers.tsv:3934 [PROVEN] */
#define AGX_MMU_MCW_IRQ_PEND            0xd40e10u
#define AGX_MMU_MCW_IRQ_PEND_DSID_CLEAR (1u << 1)
/* bits 15:8 = DS-ID of the completed clear (pool of 256)     observation index/registers.tsv:3935, :3943 [PROVEN] */
#define AGX_MMU_MCW_DSID_INFO       0xd40e14u
#define AGX_MMU_MCW_DSID_INFO_SHIFT 8
#define AGX_MMU_MCW_DSID_INFO_MASK  0xffu
#define AGX_MMU_MCW_DSID_COUNT      256u
/* acknowledge: write 0x200 to 0xd40400 + 4*dsid, then read back
 *                                                             observation index/registers.tsv:3936-3937 [PROVEN; row 3937 medium] */
#define AGX_MMU_MCW_DSID_ACK(dsid)  (0xd40400u + 4u * (dsid))
#define AGX_MMU_MCW_DSID_ACK_VALUE  0x200u

/* SAPT fault block, region 0x32 (handleSAPTInterrupt <kext address>), read-only in the kext */
/* bit 31 set = access violation                               observation index/registers.tsv:3930 [PROVEN] */
#define AGX_MMU_SAPT_ERR_STATUS_0           0xd24044u
#define AGX_MMU_SAPT_ERR_STATUS_0_VIOLATION (1u << 31)
/* decode fields ERR_STATUS / AXI_REQ / address+SID; exact bits UNRESOLVED
 *                                                             observation index/registers.tsv:3931-3933 [PROVEN read] */
/* names from the panic arguments of handleSAPTInterrupt: 0xd24048 = ERR_STATUS, 0xd24050 = AXI_REQ [PROVEN];
 * 0xd24054 is read but not printed by macOS (address/SID decode, layout UNRESOLVED). All four are read-only: no writer exists in the corpus
 * */
#define AGX_MMU_SAPT_FIELD_1 0xd24048u
#define AGX_MMU_SAPT_FIELD_2 0xd24050u
#define AGX_MMU_SAPT_FIELD_3 0xd24054u

/* ------------------------------------------------------------------------------------------------
 * GFX coprocessors (ADT gfx-asc / gfx1-asc, compatible iop,ascwrap-v6): reg[0] = ASC core + mailbox
 * block. The register map below is the ASCWrap v6 / RTBuddy one. observation pass 11 settles the binding: /arm-io/gfx-asc
 * reg[0] 0x2302600000/0x88000, reg[1] 0x2302050000/0x8, provider AppleASCWrapV6, mailbox at reg[0]+0x8000
 * (the observed behaviour:1008-1014 [PROVEN]; the older :802, :889 UNRESOLVED is superseded by :1022).
 * ---------------------------------------------------------------------------------------------- */
#define AGX_ASC_GFX_BASE  0x2302600000ull /* [PROVEN]; asc-nodes.tsv:15 */
#define AGX_ASC_GFX_LEN   0x88000ull
/* reg index 1 of gfx-asc: the reset-vector block, 8 bytes at the start of its own window (the qword read by agx_asc_state_read /
 * agx_asc_start; bit 0 = image loaded by iBoot, see AGX_ASC_RVBAR_LOADED). The iBoot-preloaded path never writes it.
 * Provenance, split by claim:
 *  - ADT reg[1] base 0x2302050000 and length 0x8: [PROVEN registry].
 *  - RVBAR at offset 0 of reg[1]: [INFERRED-strong].
 *  - the bit-0 test by _mapFirmware: [PROVEN code].
 *  - the value on the iBoot path: [UNRESOLVED] (HWQ-A6). */
#define AGX_ASC_GFX_RVBAR_BASE 0x2302050000ull
#define AGX_ASC_GFX_RVBAR_LEN  0x8ull
/* gfx1-asc (second GFX coprocessor): core block reg[0] and reg[1], lengths from the maintainer's ADT printout
 * (ioreg-devicetree.txt:12356-12400, RU R-13 [PROVEN]); node [PROVEN node / INFERRED unused] */
#define AGX_ASC_GFX1_BASE 0x2302e00000ull
#define AGX_ASC_GFX1_LEN  0x88000ull
#define AGX_ASC_GFX1_REG1_BASE 0x2302850000ull
#define AGX_ASC_GFX1_REG1_LEN  0x60000ull /* ioreg-devicetree.txt:12356-12400 (IODeviceMemory 393216), RU R-13 [PROVEN] */
/* Sub-window offsets from AGX_GFX_WIN_BASE: plain arithmetic on the ADT bases above (design 5.1, RE section 1, RU R-13 [PROVEN]).
 * Code that holds only gfx_base reaches every block through these. */
#define AGX_OFF_FENDER         0xd00000u  /* AGX_GFX_FENDER_WIN_BASE, len AGX_GFX_FENDER_WIN_LEN */
#define AGX_OFF_ASC_GFX        0x2600000u /* AGX_ASC_GFX_BASE, len AGX_ASC_GFX_LEN */
#define AGX_OFF_ASC_GFX_RVBAR  0x2050000u /* AGX_ASC_GFX_RVBAR_BASE, len AGX_ASC_GFX_RVBAR_LEN; offset 0 INFERRED-strong (U18-a) */
#define AGX_OFF_ASC_GFX1       0x2e00000u /* AGX_ASC_GFX1_BASE, len AGX_ASC_GFX1_LEN */
#define AGX_OFF_ASC_GFX1_REG1  0x2850000u /* AGX_ASC_GFX1_REG1_BASE, len AGX_ASC_GFX1_REG1_LEN */
#define AGX_OFF_PMGR_GPX       0xe80000u  /* PMGR register island, same value as AGX_PMGR_PS_OFF_GPX */
_Static_assert(AGX_GFX_WIN_BASE + AGX_OFF_FENDER == AGX_GFX_FENDER_WIN_BASE, "AGX_OFF_FENDER");
_Static_assert(AGX_GFX_WIN_BASE + AGX_OFF_ASC_GFX == AGX_ASC_GFX_BASE, "AGX_OFF_ASC_GFX");
_Static_assert(AGX_GFX_WIN_BASE + AGX_OFF_ASC_GFX_RVBAR == AGX_ASC_GFX_RVBAR_BASE, "AGX_OFF_ASC_GFX_RVBAR");
_Static_assert(AGX_GFX_WIN_BASE + AGX_OFF_ASC_GFX1 == AGX_ASC_GFX1_BASE, "AGX_OFF_ASC_GFX1");
_Static_assert(AGX_GFX_WIN_BASE + AGX_OFF_ASC_GFX1_REG1 == AGX_ASC_GFX1_REG1_BASE, "AGX_OFF_ASC_GFX1_REG1");
/* offsets relative to the ASC core base (V6 maps it at this+0x100)
 * [PROVEN] */
/* bit 4 RUN (start ORs 0x10, the last device write of start); halt clears bit 4, re-reads, clears bit 5
 * (bit 5 meaning UNRESOLVED) [PROVEN bits] */
#define AGX_ASC_CPU_CONTROL          0x44
#define AGX_ASC_CPU_CONTROL_RUN      (1u << 4)
#define AGX_ASC_CPU_CONTROL_BIT5     (1u << 5)
/* never read by the kext; boot-ROM codes 0x6a/0x6c/0x6d UNRESOLVED
 * [PROVEN negative] */
#define AGX_ASC_CPU_STATUS 0x48u
/* bits 1:0 nonzero = idle (INFERRED), polled on stop         */
#define AGX_ASC_IDLE_STATUS           0x8000u
#define AGX_ASC_IDLE_STATUS_IDLE_MASK 0x3u
/* NMI "timer path" trigger, the provider doorbell (AppleA7IOP::ringDoorbell -> _generateNMI): write 0x10 to
 * TRIGGER_0 then 1 to TRIGGER_1. Not a mailbox doorbell; never write casually.
 * [PROVEN writes; meaning INFERRED] */
#define AGX_ASC_NMI_TRIGGER_0       0x1004u
#define AGX_ASC_NMI_TRIGGER_0_VALUE 0x10u
#define AGX_ASC_NMI_TRIGGER_1       0x1014u
#define AGX_ASC_NMI_TRIGGER_1_VALUE 1u
/* AP->IOP control: bit 16 FULL, bit 17 EMPTY (send gate); bit 0 meaning INFERRED
 * [PROVEN] */
#define AGX_ASC_INBOX0_CTRL          0x8110
#define AGX_ASC_INBOX0_CTRL_FULL     (1u << 16)
#define AGX_ASC_INBOX0_CTRL_EMPTY    (1u << 17)
/* IOP->AP control: bit 17 EMPTY; bits 23:20 nonzero = pending ("count" INFERRED; == 1 ends a batch, name
 * INFERRED); bit 0 = the hardware enable of the outbox-not-empty line to the host AIC (AIC 2800): AppleASCWrapV6::_enableOutbox
 * is a read-modify-write `(old & ~1) | on`, called with 1 from startCPUWithOptions (before the RTKit handshake) and with 0 from
 * stopCPU and its helper (before the AIC source is disabled) -- the only writer of 0x8114 in the macOS and m1n1 corpora, so it
 * writes back every status bit as read: mirror it (read, replace bit 0, write back; never a constant mask). Bit 18 (OVERFLOW)
 * write-1-to-clear-ness is UNRESOLVED. INBOX0_CTRL bit 0 is NOT a host gate (V6 never writes it; AIC 2797 is controlled only by
 * the AIC mask), so this driver never writes 0x8110.
 *                             ) [PROVEN bit 0 enable + RMW]; the observed behaviour:78 */
#define AGX_ASC_OUTBOX0_CTRL            0x8114
#define AGX_ASC_OUTBOX0_CTRL_ENABLE     (1u << 0)
#define AGX_ASC_OUTBOX0_CTRL_EMPTY      (1u << 17)
#define AGX_ASC_OUTBOX0_CTRL_PENDING    0x00f00000u
#define AGX_ASC_OUTBOX0_CTRL_END_MARKER 0x00100000u
/* one 16-byte message = two u64: write DATA0 (bytes 0..7) then DATA1 (bytes 8..15)
 * [PROVEN] */
#define AGX_ASC_INBOX0_DATA0         0x8800
#define AGX_ASC_INBOX0_DATA1         0x8808
/* macOS reads DATA1 first, then DATA0 (DATA1 -> bytes 8..15, DATA0 -> bytes 0..7); m1n1 order is a observation conflict
 * [PROVEN macOS order] */
#define AGX_ASC_OUTBOX0_DATA0        0x8830
#define AGX_ASC_OUTBOX0_DATA1        0x8838

/* ------------------------------------------------------------------------------------------------
 * PMGR. The kext has no 0x267/0x268 immediate and reads no clock-gates/power-gates property: the platform
 * power layer drives the gates. observation pass 11 names them: 0x268 = GFX_SGX (dev 616), 0x267 = GFX_BUSY (dev 615),
 * neither has its own PS word; see AGX_PMGR_DEV_* below.
 * [PROVEN ids]
 * ---------------------------------------------------------------------------------------------- */
#define AGX_PMGR_GATE_ID_0 0x268u
#define AGX_PMGR_GATE_ID_1 0x267u
/* clock and power gate of each GFX coprocessor [PROVEN]; asc-nodes.tsv:15, :16 */
#define AGX_PMGR_ASC_GFX_GATE  614u
#define AGX_PMGR_ASC_GFX1_GATE 657u

/* ------------------------------------------------------------------------------------------------
 * PMGR GFX power tree (observation pass 11, the observed behaviour section 19.2; parent chain and power-up
 * order pass 13). Gate id == PMGR device id. GFX (362) has two parents, AFR (360) and
 * GPX (359); all three PS words sit in one PMGR island, ps-groups map 51 base
 * 0x2300e80000, 8-byte stride (GPX +0x00, AFR +0x100, GFX +0x110 [PROVEN addresses]).
 * The children GFX_ASC / GFX_BUSY / GFX_SGX have no PS word and follow GFX,
 * so nothing is ever written for them (no own PS word PROVEN; the 0x268 clock-gate call is the parent recursion, 26.2).
 * ---------------------------------------------------------------------------------------------- */
#define AGX_PMGR_DEV_GPX      359u /* GFX parent 2 (high16 of w1), PS word PA 0x2300e80000 [PROVEN] */
#define AGX_PMGR_DEV_AFR      360u /* GFX parent 1 (low16 of w1), PS word PA 0x2300e80100 [PROVEN] */
#define AGX_PMGR_DEV_GFX      362u /* GFX, PS word PA 0x2300e80110 [PROVEN] */
#define AGX_PMGR_DEV_GFX_ASC  614u /* ADT gate 0x266 on gfx-asc, parent 362 [PROVEN id; no own PS word INFERRED] */
#define AGX_PMGR_DEV_GFX_BUSY 615u /* ADT gate 0x267 on sgx, no parent [PROVEN id; no own PS word PROVEN by the ADT record flag bit 4 (:2416 ff)] */
#define AGX_PMGR_DEV_GFX_SGX  616u /* ADT gate 0x268 on sgx, parent 362 [PROVEN id; no own PS word PROVEN by the ADT record flag bit 4; ps_ref 0 = the 0x280600000 MCPU0_0 placeholder, never accessed] */
/* PS words as offsets in the GPU window (window base 0x2300000000 + the PA's 0xe8xxxx part)
 * [PROVEN addresses] */
#define AGX_PMGR_PS_OFF_GPX 0xe80000u
#define AGX_PMGR_PS_OFF_AFR 0xe80100u
#define AGX_PMGR_PS_OFF_GFX AGX_GFX_FENDER_PG_STATUS
/* the GFX PS word as a physical address = GPU window + AGX_PMGR_PS_OFF_GFX (ps_map 51 base 0x2300e80000 + 0x110)
 * [PROVEN] */
#define AGX_PMGR_GFX_PS_PA 0x2300e80110ull

/* PS (power-state) word, 32-bit [PROVEN from static analysis] */
#define AGX_PMGR_PS_TARGET_MASK  0x0000000fu /* bits 3:0 target level, 0 off ... 0xf on  .md:57 [PROVEN] */
#define AGX_PMGR_PS_ACTUAL_SHIFT 4u          /* bits 7:4 actual level, read-only          .md:58 [PROVEN] */
#define AGX_PMGR_PS_ACTUAL_MASK  0x000000f0u /*                                           .md:58 [PROVEN] */
#define AGX_PMGR_PS_RETENTION    0x00000300u /* bits 9:8 retention / sleep request, ORed in when target < 0xf  .md:59, :156, :158 [PROVEN] */
#define AGX_PMGR_PS_AUTO_PM      0x10000000u /* bit 28 auto power management           .md:61 [PROVEN] */
#define AGX_PMGR_PS_BUSY_MASK    0x40000400u /* bits 30 and 10, busy/transition flags (meanings INFERRED)      .md:62 [PROVEN mask, INFERRED meaning] */
#define AGX_PMGR_PS_WRITE_KEEP   0xfffffcf0u /* new = (old & KEEP) | target: clears 3:0 and 9:8               .md:63, :155 [PROVEN] */
#define AGX_PMGR_PS_LEVEL_ON     0xfu        /*                                           .md:57, :152 [PROVEN] */
#define AGX_PMGR_PS_LEVEL_OFF    0x0u        /*                                           .md:57, :152 [PROVEN] */
/* iBoot's PS-write helper passes 0x4000f (target 0xf + bit 18 = 0x40000) for AFR and GFX ( [PROVEN]);
 * what bit 18 does is UNRESOLVED and the observed behaviour's driver rule for power-up is (old & 0xfffffcf0) | 0xf
 *, so this driver does not set bit 18. A word iBoot left at 0x400ff already reads as on. */
/* bits 19:16 = the auto-min level field (_setPSAutoMinLevel <kext address> writes `old & 0xfff00000 | old & 0xfcff | field << 16`;
 * iBoot's 0x4000f = auto-min 4). Every PS write of this driver keeps the field as read: AGX_PMGR_PS_WRITE_KEEP and AGX_PMGR_PS_CLEAR_AUTO_PM
 * both carry bits 19:16. Whether macOS clears it for the GFX group (gate this+0x1c08 == 2) is UNRESOLVED.
 *                                                   VR2 Q5, unknowns-verdict-r2.md:41, :160-161 [PROVEN field; macOS GFX-group value UNRESOLVED] */
#define AGX_PMGR_PS_AUTO_MIN_SHIFT 16u
#define AGX_PMGR_PS_AUTO_MIN_MASK  0x000f0000u
/* WRITE A of _setPSLevel when bit 28 is set and the old target field is 0xf: PS := old & 0xeffffcff (clears bit 28 and bits 9:8), then
 * the actual == 0xf wait, then WRITE B = (A & 0xfffffcf0) | 0xf and the same wait. Bit 28 set with an old target field other than 0xf
 * branches to the "Unexpected PS state" panic block (cmp w28,#0xf; b.ne <kext address>).
 *                                                   VR2 Q5, asm <kext address>-0x4e650, 0x4e6dc; recon-unk-Q5.md:32-37 [PROVEN] */
#define AGX_PMGR_PS_CLEAR_AUTO_PM  0xeffffcffu
/* ApplePMGR::waitReg32 <kext address> polls with no delay until mach_absolute_time() >= t0 + 0x2ee00 and then reads once more
 * (silent return on a timeout); 0x2ee00 ticks at the 24 MHz timebase (ioreg timebase-frequency 0x016e3600) = 8.0 ms. The bound is
 * time, not iterations.                             VR2 Q5, unknowns-verdict-r2.md:41, :147-150 [PROVEN] */
#define AGX_PMGR_PS_WAIT_US        8000u
/* this driver's poll step: the 10 us IODelay the AGX kext uses when it polls this very word (
 * :1426 [PROVEN for the AGX kext's own poll]); ApplePMGR itself polls without a delay, so the step is driver policy [INFERRED harmless] */
#define AGX_PMGR_PS_POLL_US        10u
/* the wait's poll count before its last read: the 8 ms deadline counted as the sum of the poll step's udelays (driver policy; the
 * kext measures mach time, an udelay lasts at least what it asks for, so the driver never gives up earlier than the kext) */
#define AGX_PMGR_PS_WAIT_BOUND     (AGX_PMGR_PS_WAIT_US / AGX_PMGR_PS_POLL_US)

/* ------------------------------------------------------------------------------------------------
 * Bounds: arithmetic on the PROVEN values above, checked at every compile.
 * ---------------------------------------------------------------------------------------------- */
_Static_assert(AGX_GFX_FENDER_WIN_BASE == AGX_GFX_WIN_BASE + 0xd00000ull, "Fender window = GPU window + 0xd00000");
_Static_assert(0xd00000ull + AGX_GFX_FENDER_WIN_LEN <= AGX_GFX_WIN_LEN, "Fender window inside the GPU window");

/* the two Fender control words sit outside every PIO region: DYN_GATE inside the Fender direct window,
 * PG_STATUS past its end, hence read through the GPU window base (registers.tsv:3929) */
_Static_assert(AGX_GFX_FENDER_DYN_GATE >= 0xd00000u &&
               AGX_GFX_FENDER_DYN_GATE + 4u <= 0xd00000u + AGX_GFX_FENDER_WIN_LEN, "FENDER_DYN_GATE in the Fender window");
_Static_assert(AGX_GFX_FENDER_PG_STATUS >= 0xd00000u + AGX_GFX_FENDER_WIN_LEN &&
               AGX_GFX_FENDER_PG_STATUS + 4u <= AGX_GFX_WIN_LEN, "FENDER_PG_STATUS past the Fender window, in the GPU window");

_Static_assert(AGX_ASC_OUTBOX0_DATA1 + 8u <= AGX_ASC_GFX_LEN && AGX_ASC_INBOX0_DATA1 + 8u <= AGX_ASC_GFX_LEN &&
               AGX_ASC_IDLE_STATUS + 4u <= AGX_ASC_GFX_LEN, "ASC mailbox block in the ASC core window");

/* the GFX PS word and the Fender poll word are the same address; the gate ids 0x268/0x267/0x266 are the PMGR device ids */
_Static_assert(AGX_GFX_WIN_BASE + AGX_GFX_FENDER_PG_STATUS == AGX_PMGR_GFX_PS_PA, "GFX PS word = GPU window + PG_STATUS");
_Static_assert(AGX_PMGR_DEV_GFX_SGX == AGX_PMGR_GATE_ID_0 && AGX_PMGR_DEV_GFX_BUSY == AGX_PMGR_GATE_ID_1 &&
               AGX_PMGR_DEV_GFX_ASC == AGX_PMGR_ASC_GFX_GATE, "PMGR device ids = ADT gate ids");
_Static_assert(AGX_PMGR_PS_WRITE_KEEP == ~(AGX_PMGR_PS_TARGET_MASK | AGX_PMGR_PS_RETENTION), "PS write keep mask clears 3:0 and 9:8");
_Static_assert(AGX_PMGR_PS_ACTUAL_MASK == AGX_PMGR_PS_TARGET_MASK << AGX_PMGR_PS_ACTUAL_SHIFT, "PS actual field = target field << 4");
_Static_assert(AGX_PMGR_PS_AUTO_MIN_MASK == 0xfu << AGX_PMGR_PS_AUTO_MIN_SHIFT, "auto-min level = bits 19:16");
_Static_assert((AGX_PMGR_PS_WRITE_KEEP & AGX_PMGR_PS_AUTO_MIN_MASK) == AGX_PMGR_PS_AUTO_MIN_MASK &&
               (AGX_PMGR_PS_CLEAR_AUTO_PM & AGX_PMGR_PS_AUTO_MIN_MASK) == AGX_PMGR_PS_AUTO_MIN_MASK, "every PS write keeps bits 19:16");
_Static_assert(AGX_PMGR_PS_CLEAR_AUTO_PM == ~(AGX_PMGR_PS_AUTO_PM | AGX_PMGR_PS_RETENTION), "WRITE A clears bit 28 and bits 9:8 only");
_Static_assert(AGX_GFX_FENDER_PG_STATUS_ACTUAL_MASK == AGX_PMGR_PS_ACTUAL_MASK, "Fender poll mask = PS actual field");
_Static_assert(AGX_GFX_WIN_BASE + AGX_PMGR_PS_OFF_GPX == 0x2300e80000ull && AGX_GFX_WIN_BASE + AGX_PMGR_PS_OFF_AFR == 0x2300e80100ull &&
               AGX_PMGR_PS_OFF_GFX + 4u <= AGX_GFX_WIN_LEN, "GPX / AFR PS words = GPU window + offset, all inside the window");

#endif
