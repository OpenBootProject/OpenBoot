/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The native ANS path (docs: specs/2026-11-17-ans-native-design): the guest drives the real Apple ANS NVMe coprocessor itself. This header is the
 * contract between EL2 (which audits the GPT before the launch, publishes the info page below and releases the controller in the QUIESCE form), the
 * firmware driver and the Windows driver (win/storage/obans, OBANS_NATIVE). Register offsets are the ones openboot/src/nvme.c, asc.c, sart.c and rtkit.c use
 * and have run on Mac17,8. C99; fixed-width types from <stdint.h> unless ANSN_U8/U32/U64 are defined first. */
#ifndef ANS_NATIVE_H
#define ANS_NATIVE_H

#if !defined(ANSN_U8) || !defined(ANSN_U32) || !defined(ANSN_U64)
#include <stdint.h>
#endif
#ifndef ANSN_U8
#define ANSN_U8 uint8_t
#endif
#ifndef ANSN_U32
#define ANSN_U32 uint32_t
#endif
#ifndef ANSN_U64
#define ANSN_U64 uint64_t
#endif

/* ---- the info page: one read-only 4 KiB page EL2 fills before the launch; the guest never writes it ---- */
#define ANSN_INFO_IPA 0x1F001140000ull /* above the vANS window (0x1F001100000 + 0x40000) */
#define ANSN_MAGIC 0x4E534E41u         /* "ANSN" */
#define ANSN_VERSION 1u
#define ANSN_F_WRITE_ENABLED 1u /* a write build whose boot-time GPT audit accepted the window; clear: the drivers send no WRITE and no FLUSH */
#define ANSN_F_IRQ 2u           /* AIC 2338 is forwarded to the guest SPI of the ACPI node: the IO CQ may be created with IEN; clear: polled */

struct ansn_info { /* little endian */
    ANSN_U32 magic, version, flags, hw_tags;                  /* hw_tags: IO commands in flight, hardware tags ANSN_TAG_BASE .. ANSN_TAG_BASE + hw_tags - 1 */
    ANSN_U32 lba_bytes, mdts_bytes, sart_version, queue_entries; /* queue_entries: slots of each SQ, CQ and TCB array (ANSN_QUEUE_ENTRIES) */
    ANSN_U64 nsze, win_first, win_last;                       /* the write window in LBAs, inclusive; 0/0: none */
    ANSN_U64 gpt_bak_first, gpt_bak_last;
    ANSN_U64 asc_pa, nvme_pa, sart_pa; /* /arm-io/ans reg[0], reg[9]; /arm-io/sart-ans reg[0]: must equal the driver's resources */
    ANSN_U64 asc_dram_mask;            /* ORed into the address of an RTKit buffer reply (ADT asc-dram-mask of the IOP node) */
    ANSN_U8 nguid[16], eui64[8];
    ANSN_U64 win2_first, win2_last; /* a second write window (the OBLLLOG partition next to the Windows window), inclusive; 0/0: none. Zero in an image that publishes none */
};

/* Guest status words: 32 u32 slots at this offset of the info page. A guest write is not stored in the page; EL2 logs "ans-native: gstat <slot> <value>" to its
 * RAM log (the driver has no other way to say why it did not start). An image with ANS_GSTAT_SUM=1 keeps the running counts and logs them once a minute, "ans-native: gstat sum <slot>=<value> ..." (openboot/src/ans_gstat.h). Slots of the Windows driver: 0 start rc, 1 rtk.why | messages received << 8,
 * 2 RTKit pool bytes used, 3 TCB_STAT not 0 count, 4 crash (0xC0000000 | why), 5 stop rc (written once more by a start that failed in an admin step, since 1.0.0.13: step << 24 | why << 16 | NVMe status, step 1 Create IO CQ, 2 Create IO SQ, 3 Identify, 4 namespace size differs from the audited one; why 1 the completion carried that status, 2 TCB_STAT did not go idle, 3 the CID was not 0, 4 no completion within the wait, 5 RTKit stopped answering, 6 nsze mismatch), 6 the StorPort perf flags taken (bit 31: the set call failed, bit 30: the query failed), 7 WRITEs refused
 * by the LBA window so far (written when the count passes 0, 1, 2, 4, ...).
 * Slots ANSN_GSTAT_CNT.. are running counts, each written when it has changed and the adapter has been idle for two ticks: 8 completions found by the
 * interrupt, 9 by the completion DPC's further looks, 10 by a submit, 11 by the tick (the interrupt did not bring them); 12 interrupts that found
 * completions, 13 interrupts that found none; 14 completions collected on a processor other than the one that rang their doorbell; 15 requests answered BUSY by the core; 16 WRITE commands sent, 17 requests that went through the bounce buffer; 18 (since 1.0.0.14; CNTVCT frequency, a constant, before) high-water marks since the start: commands in flight (bits 15:0) | WRITEs in flight (bits 31:16), counted from the doorbell to the CQ entry; 19..30 (since 1.0.0.7 the counts are re-numbered: 19 loops that ended by their cap, 20 commands failed by TCB_STAT, then the time sums from 21 on, see the OB_C_* enum of obans_storport.c, which is the list; over the boot diagnostics 22..30 once running) time sums in CNTVCT ticks/8 and counts, see the OB_C_P_* list in obans_storport.c: 19 StartIo lock wait, 20 StartIo lock hold, 21 StartIo total, 22 DPC lock wait, 23 DPC lock hold, 24 DPC StorPortNotification, 25 DPC runs, 26 SRBs the DPC completed, 27 interrupt routine, 28 READ doorbell-to-collect, 29 WRITE/FLUSH doorbell-to-collect, 30 commands in flight at each doorbell (summed);
 * 22 HwFindAdapter progress (stage << 24 | value: 3 ranges mapped, 4 info read (value = magic), 5 before the uncached extension, 6 done), 23 its failure
 * 24: 1 when passive initialisation started, 25 AddDevice entered (0xD0000001), 26 HwFindAdapter entered (0xF1000000 | ranges), 27 an early failure (0xF2000000 range i short, 0xF3000000 range i not mapped), 28 StorPortInitialize status (0xA0000000 | status), 29 AddDevice called (0xA1000000), 30 its status (0xA2000000 | status), 31 DriverEntry under the native firmware (the ANSN SSDT key exists; since 1.0.0.14 also the dump of a crashed coprocessor: after slot 4 = 0xC0000000 | why the word ANSN_GSTAT_CRASH_MARK | n, then the first n (at most ANSN_CRASH_DUMP_WORDS) u32 of the crashlog buffer, one write each, in order: decode the log lines of slot 31 after the marker, little endian, the text of the firmware's panic is in them). (code << 24 | value: 0x14 info magic/version, 0x15 resources differ from the audited ones, 0x16 tags, 0x17 no uncached extension, 0x18 not contiguous). */
#define ANSN_GSTAT 0xF00u
#define ANSN_GSTAT_SLOTS 32u
#define ANSN_GSTAT_CNT 8u

#define ANSN_QUEUE_ENTRIES 256u /* the most SQ slots, CQ slots and TCBs per queue (the driver's arrays); the hardware tag is the SQ slot and the TCB index */
#define ANSN_QUEUE_BASE 64u     /* the depth up to 62 tags, and what an EL2 image of 2026-11-18 publishes in queue_entries */
#define ANSN_QUEUE_MACOS 254u   /* the depth above 62 tags, whatever the tag count: macOS' min(CAP.MQES + 1, GetMaxPendingCommands() + 1) = 254 on all four queues (never 256, never tags + 1); cut to CAP.MQES + 1 when CAP says less */
#define ANSN_TAG_BASE 1u       /* IO hardware tags start here: admin commands use tag 0 alone (one at a time, polled) */
#define ANSN_MAX_HW_TAGS 252u /* IO hardware tags 1..252 of the 254-entry queues: macOS' AppleANS3CGv2Controller uses indices 0..252 only (the SPTM takes the TCB count 0xFD from the ADT nvme-queue-entries and panics on an index at or above it), so tag 253 is never sent (1.0.0.13 sent it at Tags=253, and the ANS firmware crashed on the first burst deeper than 128). Linux apple-nvme: 64 with 0 and 1 for the admin queue */
#define ANSN_CRASH_DUMP_WORDS 64u  /* a crashed coprocessor's crashlog buffer: this many u32 (256 bytes) are written to gstat slot 31 (ANSN_GSTAT_CRASH_SLOT) */
#define ANSN_GSTAT_CRASH_SLOT 31u
#define ANSN_GSTAT_CRASH_MARK 0xC4A50000u /* first word of that dump: this | the number of words that follow */
#define ANSN_DEFAULT_TAGS 62u /* the driver's count when Parameters\Tags is not set: the 64-entry queues */
#define ANSN_ALIGN 0x4000u     /* queues, TCB arrays and RTKit buffers are 16 KiB aligned, as nvme.c and rtkit.c allocate them */

/* ---- register regions ---- */
enum ansn_region { ANSN_R_NVME = 0, ANSN_R_ASC = 1, ANSN_R_SART = 2 };

/* NVMe BAR (reg[9]) */
#define ANSN_CAP 0x00u /* low dword: MQES in bits 15:0 */
#define ANSN_CC 0x14u
#define ANSN_CC_EN 1u
#define ANSN_CC_SHN_MASK (3u << 14)
#define ANSN_CC_SHN_NORMAL (1u << 14)
#define ANSN_CSTS 0x1Cu
#define ANSN_CSTS_RDY 1u
#define ANSN_CSTS_SHST_MASK (3u << 2)
#define ANSN_CSTS_SHST_DONE (2u << 2)
#define ANSN_INTMS 0x0Cu /* interrupt mask set (bit 0), INTMC clear: the pin-based mask the macOS driver brackets its work loop with */
#define ANSN_INTMC 0x10u
#define ANSN_AQA 0x24u
#define ANSN_ASQ 0x28u
#define ANSN_ACQ 0x30u
#define ANSN_DB_ACQ 0x1004u
#define ANSN_DB_IOCQ 0x100Cu
#define ANSN_IOQ_CMDS 0x1200u
#define ANSN_IOQ_CQES 0x1208u
#define ANSN_MAX_PEND_CMDS 0x1210u
#define ANSN_BOOT_STATUS 0x1300u
#define ANSN_BOOT_STATUS_OK 0xde71ce55u
#define ANSN_LINEAR_SQ_CTRL 0x24908u
#define ANSN_LINEAR_SQ_EN 1u
#define ANSN_DB_LINEAR_ASQ 0x2490Cu
#define ANSN_DB_LINEAR_IOSQ 0x24910u
#define ANSN_NVMMU_NUM 0x28100u
#define ANSN_NVMMU_NUM_VALUE 0x3Fu /* SPTM writes this constant at every queue depth (it is not the TCB count - 1: qe 129 wrote 0x80, bits 5:0 zero, and the first admin command failed) */
#define ANSN_NVMMU_ASQ_BASE 0x28108u
#define ANSN_NVMMU_IOSQ_BASE 0x28110u
#define ANSN_NVMMU_TCB_INVAL 0x28118u
#define ANSN_NVMMU_TCB_STAT 0x28120u

#define ANSN_TCB_BYTES 128u /* opcode 0 @0, dma_flags @1, slot_id @2, len (CDW12) @4, prp1 @0x18, prp2 @0x20; the rest zero */
#define ANSN_TCB_DMA_FROM_DEVICE 1u
#define ANSN_TCB_DMA_TO_DEVICE 2u

/* ASC (reg[0]); the mailbox is at +0x8000 */
#define ANSN_ASC_CPU_CONTROL 0x44u
#define ANSN_ASC_CPU_RUN 0x10u
#define ANSN_ASC_A2I_CONTROL 0x8110u
#define ANSN_ASC_A2I_SEND0 0x8800u
#define ANSN_ASC_A2I_SEND1 0x8808u
#define ANSN_ASC_I2A_CONTROL 0x8114u
#define ANSN_ASC_I2A_RECV0 0x8830u
#define ANSN_ASC_I2A_RECV1 0x8838u
#define ANSN_ASC_MBOX_FULL (1u << 16)
#define ANSN_ASC_MBOX_EMPTY (1u << 17)

/* SART v4 (16 entries, 4 KiB granularity) */
#define ANSN_SART_ENTRIES 16u
#define ANSN_SART4_CONFIG(i) (0x00u + 4u * (i))
#define ANSN_SART4_PADDR(i) (0x60u + 4u * (i))
#define ANSN_SART4_SIZE(i) (0xC0u + 4u * (i))
#define ANSN_SART4_FLAGS_ALLOW 0xFFu

/* RTKit management protocol (rtkit.c) */
#define ANSN_EP_MGMT 0u
#define ANSN_EP_CRASHLOG 1u
#define ANSN_EP_SYSLOG 2u
#define ANSN_EP_DEBUG 3u
#define ANSN_EP_IOREPORT 4u
#define ANSN_EP_OSLOG 8u
#define ANSN_MSG_TYPE(m) ((ANSN_U32)(((m) >> 52) & 0xFF))
#define ANSN_MSG_TYPE_PREP(t) ((ANSN_U64)(t) << 52)
#define ANSN_MGMT_HELLO 1u
#define ANSN_MGMT_HELLO_ACK 2u
#define ANSN_MGMT_START_EP 5u
#define ANSN_MGMT_IOP_PWR 6u
#define ANSN_MGMT_IOP_PWR_ACK 7u
#define ANSN_MGMT_EPMAP 8u
#define ANSN_MGMT_AP_PWR 0xBu
#define ANSN_PWR_SLEEP 0x01u
#define ANSN_PWR_QUIESCED 0x10u
#define ANSN_PWR_ON 0x20u
#define ANSN_PWR_INIT 0x220u
#define ANSN_RTKIT_MIN_VER 11u
#define ANSN_RTKIT_MAX_VER 12u
#define ANSN_MSG_BUFFER_REQUEST 1u
#define ANSN_MSG_SYSLOG_LOG 5u
#define ANSN_MSG_SYSLOG_INIT 8u

#endif
