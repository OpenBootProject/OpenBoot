/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* vANS: the register window EL2 shows a guest in place of the Apple ANS NVMe coprocessor (EL2 mediator, EDK2, the Windows driver obans).
 * C99. Fixed-width types come from <stdint.h> for each of VANS_U8, VANS_U32 and VANS_U64 the includer did not define first (each name is independent). */
#ifndef VANS_REGS_H
#define VANS_REGS_H

#if !defined(VANS_U8) || !defined(VANS_U32) || !defined(VANS_U64)
#include <stdint.h>
#endif
#ifndef VANS_U8
#define VANS_U8 uint8_t
#endif
#ifndef VANS_U32
#define VANS_U32 uint32_t
#endif
#ifndef VANS_U64
#define VANS_U64 uint64_t
#endif

#define VANS_IPA_BASE 0x1F001100000ull
#define VANS_SIZE 0x40000u
#define VANS_SPI_INTID 97u /* level: high while INTMS is clear and the admin CQ, or the IO CQ created with IEN, holds entries the guest has not consumed */

#define VANS_CAP 0x0000u /* 64-bit: MQES=VANS_GUEST_TAGS-1, CQR=1, TO=0x28 (20 s), DSTRD=0, CSS=NVM, MPSMIN=MPSMAX=0 */
#define VANS_VS 0x0008u  /* 0x00010400 */
#define VANS_INTMS 0x000Cu /* write bit 0 = mask the one interrupt (SPI 97); read = the mask. Cleared by a controller reset */
#define VANS_INTMC 0x0010u /* write bit 0 = unmask; the line rises again if a CQ is waiting */
#define VANS_CC 0x0014u
#define VANS_CSTS 0x001Cu /* RDY bit 0, CFS bit 1, SHST bits 3:2 */
#define VANS_AQA 0x0024u
#define VANS_ASQ 0x0028u /* 64-bit, may be written as two dwords low first; latched at CC.EN 0->1 */
#define VANS_ACQ 0x0030u
#define VANS_DB_ACQ 0x1004u  /* admin CQ head */
#define VANS_DB_IOCQ 0x100Cu /* IO CQ head */
#define VANS_BOOT_STATUS 0x1300u /* reads 0xde71ce55 */
#define VANS_BOOT_STATUS_OK 0xde71ce55u
#define VANS_LINEAR_ASQ_DB 0x2490Cu  /* write = admin tag (0..VANS_ADMIN_DEPTH-1) */
#define VANS_LINEAR_IOSQ_DB 0x24910u /* write = IO slot (0..VANS_GUEST_TAGS-1: the guest depth) */
#define VANS_GSTAT_BOUNCE 0x3E000u   /* ours, guest-written u32: obans bounce count */
#define VANS_GSTAT_DXE_WREF 0x3E004u /* ours, guest-written u32: firmware refused WriteBlocks count */
#define VANS_GSTAT_PAUSE 0x3E008u    /* ours, guest-written u32: obans adapter pause count */
#define VANS_GSTAT_RESUME 0x3E00Cu   /* ours, guest-written u32: obans adapter resume count */
#define VANS_GSTAT_WDOG 0x3E010u     /* ours, guest-written u32: obans watchdog tick finds (completions the interrupt did not deliver) */
#define VANS_ORPHAN_MASK 0x3E100u    /* ours, read-only u32: bit h = hardware slot h is still owned by an orphaned command; guest writes are ignored */
#define VANS_INFO 0x3F000u           /* ours, read-only page */
#define VANS_INFO_MAGIC 0x534E4156u  /* "VANS" */
#define VANS_INFO_VERSION 3u /* 3: the orphan mask register exists; the driver refuses a mediator without it, an absent register reads 0 and would release held tags early */
#define VANS_GUEST_TAGS 28u /* the guest depth D: guest IO slots 0..27, MQES 27, info.tags; the hardware has VANS_HW_TAGS, so a hardware tag rests H - D = 4 completions */
#define VANS_HW_TAGS 32u    /* hardware tags 2..33 (VANS_HW_TAG_BASE + 0..31): a guest slot takes the least recently freed one, see nvme_med_io.c */
#define VANS_ADMIN_DEPTH 2u
#define VANS_HW_TAG_BASE 2u /* hardware tags are VANS_HW_TAG_BASE + 0..VANS_HW_TAGS-1; tag 0 EL2, tag 1 reserved. A guest slot is not tied to one of them. */
#define VANS_INFO_WRITE_ENABLED 1u
#define VANS_INFO_GPT_FORWARD 2u /* set only in a validate-policy build: the guest may send writes that touch the GPT */
#define VANS_INFO_REHEARSAL 4u   /* set only in a rehearsal build: the window is the whole disk and every write goes to a RAM overlay */

struct vans_info { /* little endian, at VANS_INFO */
    VANS_U32 magic, version, flags, tags;
    VANS_U32 lba_bytes, mdts_bytes, admin_depth, reserved0;
    VANS_U64 nsze, win_first, win_last;
    VANS_U8 nguid[16], eui64[8];
    VANS_U64 gpt_bak_first, gpt_bak_last; /* backup entry array first LBA and backup header LBA; information only */
};

#endif
