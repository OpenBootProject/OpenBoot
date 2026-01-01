// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avdkmd: physical addresses and register constants (AVD.md T1, T3.1, T3.2). B = AVD base. */
#ifndef AVD_HW_H
#define AVD_HW_H
#include "avd_types.h"

#define AVD_B 0x2308000000ull
#define AVD_SPAN 0x1404000ull         /* B .. B+0x1404000 covers AXI2AF .. WRAPCTRL and dart-avd0 (0x2309020000) */
#define AVD_DKEY 0x2388090000ull
#define AVD_DKEY_SPAN 0x4000ull
#define AVD_DKEY_CFG (AVD_DKEY + 4)

#define PMGR_FAB1_SOC 0x23806001b0ull /* parent: gate 0x181 */
#define PMGR_AVD_SYS 0x23806001d8ull  /* gate 0x186 */
#define PMGR_PAGE 0x2380600000ull

#define PS_TARGET(v) ((v) & 0xfu)
#define PS_ACTUAL(v) (((v) >> 4) & 0xfu)
#define PS_ON_CLEAR 0x1000030fu       /* bits 28, 9, 8, 3:0 */

#define R_AXI2AF_UP0 (AVD_B + 0x0)
#define R_AXI2AF_DN0 (AVD_B + 0x30)
#define R_ADS_STATUS (AVD_B + 0x1002014)
#define R_ADS_RTC_LO (AVD_B + 0x1002044)
#define R_ADS_RTC_HI (AVD_B + 0x1002048)
#define R_MCW_CTL (AVD_B + 0x1004000)
#define R_PIODMA_CFG (AVD_B + 0x1070000)
#define R_PIODMA_PIORD_LO (AVD_B + 0x1070024)
#define R_PIODMA_PIORD_HI (AVD_B + 0x10700f0)
#define M3_CODE (AVD_B + 0x1080000)
#define M3_DATA (AVD_B + 0x1094000)
#define M3_SRAM_BYTES 0x12000u
#define M3_SRAM_WORDS (M3_SRAM_BYTES / 4)
#define M3_CMD_RING (AVD_B + 0x1096cf8)
#define M3_CFGDMA (AVD_B + 0x1097058)
#define R_MCPU_CTL (AVD_B + 0x10a8008)
#define R_INT_A (AVD_B + 0x10a8010)
#define R_INT_B (AVD_B + 0x10a8048)
#define R_INT_CLR (AVD_B + 0x10a804c)
#define R_INBOX0 (AVD_B + 0x10a8050)
#define R_INBOX0_DATA (AVD_B + 0x10a8054)
#define R_OUTBOX (AVD_B + 0x10a805c)
#define R_OUTBOX_DATA (AVD_B + 0x10a8064)
#define R_INBOX1 (AVD_B + 0x10a8068)
#define R_OTHER_MBOX_EN (AVD_B + 0x10a8074)
#define R_M3_READY (AVD_B + 0x10a8090)
#define R_HALT_AUX (AVD_B + 0x10a8098)
#define R_VERSION (AVD_B + 0x1100000)
#define R_WRAP_CGE (AVD_B + 0x1400018)
#define R_CFG_1CC (AVD_B + 0x11001cc)

/* dart-avd0 (t8110), B + 0x1020000 = 0x2309020000; SIDs 0 (avd0), 1 (piodma), 2 (adsbuf). 16 KiB granule, 3 levels of 11 bits on M5 (AVD.md A3). */
#define R_DART (AVD_B + 0x1020000)
#define DART_TLB_CMD 0x80u         /* BUSY bit 31, OP bits 10:8 (1 = flush SID), SID bits 7:0 */
#define DART_PROTECT 0x200u        /* bit 0: TTBR/TCR locked */
#define DART_ENABLE_STREAMS 0xc00u /* + 4 * (sid >> 5), write-1-to-set */
#define DART_DISABLE_STREAMS 0xc20u
#define DART_PARAMS 0x8u           /* bits 21:16 = input address size (OpenBoot usb1_controller: > 36 means a 3-level walk is possible) */
#define DART_TCR 0x1000u           /* + 4 * sid, bit 0 = translate enable, bit 3 = 3-level walk (OpenBoot dcp_probe T8110_TCR_3LVL); bit 3 clear = 2 levels */
#define DART_TCR_3LVL 0x8u
#define M3_LOG_IDX (M3_DATA + 0xe908) /* firmware trace index (M3 0x1000e908); the ring is the first 0x400 words of the data SRAM */
#define DART_TTBR 0x1400u          /* + 4 * sid, bit 0 valid, bits 29:2 = PA[41:14] */
#define DART_EXC 0x4000u           /* per-index exception bitmap */
#define DART_ERR_STATUS 0x8000u    /* + 0x40 * sid; +8 / +0xc = address lo / hi */
#define DART_NSID 3u

#define AVD_VERSION_EXPECT 0x00040020u
#define AVD_FW_SIZE 61432u
#define AVD_FW_SP 0x10012000u
#define AVD_FW_RESET 0x00000275u

#define AVD_ADS_MASK 0x3807f0u
#define AVD_CMD_DOORBELL_OFF 0x1096cf8u
/* M3 frame slots: CAvdApCommHibiscus ctor sets CAvdApComm+0xc60 = 6 (<kext address>); AVDDecodeOneFrame (<kext address>) wraps the sequence number
 * at that count, so only slots 0..5 (0x188c bytes each from 0x1097120) exist in M3 SRAM. The sequence must NOT run on to 63. */
#define AVD_M3_SLOTS 6u
static inline unsigned avd_seq_next(unsigned s) { return (s + 1u) % AVD_M3_SLOTS; }

#endif
