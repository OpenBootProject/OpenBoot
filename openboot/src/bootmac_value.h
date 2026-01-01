/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The value of boot-volume and alt-boot-volume (observation answer K50, docs/boot-macos.md), pure C:
 *   EF57347C-0000-AA11-AA11-00306543ECAC:<PART>:<VG>
 * PART is the GPT unique GUID of the APFS container with its first three fields byte swapped from
 * the GPT text form, which is the 16 on-disk bytes printed in order; VG is the APFS volume_group_id of
 * the target macOS. Both uppercase.
 * K51 (docs/boot-macos.md): the VG is apfs_volume_group_id of a volume superblock (APSB bytes 1008..1024),
 * reached through the container omap; apfs_read.c reads it, this file only prints and compares it.
 */

#ifndef BOOTMAC_VALUE_H
#define BOOTMAC_VALUE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BOOTMAC_GUID_TEXT  37  /* 36 characters and the NUL */
#define BOOTMAC_VALUE_TEXT 112 /* 36 + 1 + 36 + 1 + 36 + NUL, with room to spare */
#define BOOTMAC_ROLE_BOOT  "EF57347C-0000-AA11-AA11-00306543ECAC"

/* 16 bytes as uppercase XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX, in byte order. */
void bootmac_fmt_guid(const uint8_t b[16], char out[BOOTMAC_GUID_TEXT]);
/* The same GUID as the GPT text form (gdisk, diskutil), from the on-disk bytes: first three fields
 * byte swapped. The APFS partition type shows as 7C3457EF-0000-11AA-AA11-00306543ECAC. */
void bootmac_fmt_gpt_guid(const uint8_t raw[16], char out[BOOTMAC_GUID_TEXT]);

/* The inverse of bootmac_fmt_guid: XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX (either case) and nothing else into
 * 16 bytes in text order. false, with out untouched, for anything that is not exactly that. */
bool bootmac_guid_parse(const char *text, uint8_t out[16]);

/* ROLE:PART:VG for a GPT partition entry's unique GUID (on-disk bytes) and a volume group id. */
void bootmac_value(const uint8_t part_unique_raw[16], const uint8_t vg[16], char out[BOOTMAC_VALUE_TEXT]);

/* What a boot-volume text shares with a candidate (same bits as bootmac_value builds). Case does
 * not matter. A NULL cand_part or cand_vg is not compared and sets no bit. */
#define BOOTMAC_M_ROLE 1
#define BOOTMAC_M_PART 2
#define BOOTMAC_M_VG   4
unsigned bootmac_match(const char *bootvol, const char *cand_part, const char *cand_vg);

#endif
