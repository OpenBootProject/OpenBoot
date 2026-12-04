/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The measured install slot (installer plan, .2). A fixed region of
 * OBSLOT_REGION_SIZE bytes inside the boot object (fdpkg.h: package offset FDPKG_SLOT_OFF) that is all zero in the published object and is
 * filled on the user's machine; Apple's local object hash covers it (H3). The slot is data: this unit parses it and nothing else. Pure: no
 * I/O, no globals, no allocation.
 *
 * Layout (little endian, byte offsets from the start of the region; every field is read at its offset, never through a struct cast):
 *      0 magic "OBSLOT01"          8 u32 version = 1        12 u32 size          16 u32 flags = 0
 *     20 install_id[16]           36 vgid[16]               52 disk_guid[16]      68 nguid[16]       84 eui64[8]
 *     92 reserved u32 = 0         96 u64 nsze              104 u32 lba_bytes = 4096                 108 u32 mode
 *    112 u64 area_first          120 u64 area_last         128 u32 apple_count (<= 16)
 *    132 apple_entries[16][128] (verbatim GPT entries outside the area, table order; entries past apple_count are zero)
 *   2180 apple_sha256[32] (sha256 of the first apple_count entries, concatenated)
 *   2212 log_guid[16]           2228 reserved u32 = 0     2232 u64 log_first   2240 u64 log_last   (all zero unless mode == 2)
 *   2248 u32 tp_off  2252 u32 tp_size (<= OBSLOT_TP_MAX; 0 = none, then tp_off and tp_sha256 are zero)
 *   2256 tp_sha256[32]          2288 sealed_by[32] (NUL terminated)
 *   version 1: 2320 reserved, zero, up to OBSLOT_FIXED_SIZE
 *   version 2: 2320 u32 n1_size (0 = no pinned N1 firmware file)   2324 n1_sha256[32]   2356 esp_guid[16]   2372 reserved, zero, up to OBSLOT_FIXED_SIZE
 *              n1_size != 0 requires a nonzero n1_sha256 and a nonzero esp_guid; n1_size == 0 requires both zero (one source of truth, no flags).
 *              The parser accepts versions 1 and 2; a v1 slot reads as "no N1" (n1_size 0). Older parsers refuse v2 with slot-version.
 *   OBSLOT_FIXED_SIZE (0x4000) the area for blobs (the trackpad image at tp_off >= OBSLOT_FIXED_SIZE)
 *   size-32 trailer: sha256 of the `size` - 32 bytes before it. `size` is OBSLOT_FIXED_SIZE + 32 .. OBSLOT_REGION_SIZE; the region after `size` is zero.
 * mode: 0 readonly, 1 window, 2 window + log. A mode 0 slot is valid (it only records the install) and never opens a window. */

#ifndef OBSLOT_H
#define OBSLOT_H

#include "types.h"

#define OBSLOT_MAGIC       "OBSLOT01"
#define OBSLOT_VERSION     2u /* written by the installer; the parser also accepts OBSLOT_VERSION_V1 */
#define OBSLOT_VERSION_V1  1u
#define OBSLOT_REGION_SIZE 0x40000u /* fdpkg.h FDPKG_SLOT_SIZE */
#define OBSLOT_FIXED_SIZE  0x4000u
#define OBSLOT_TP_MAX      (OBSLOT_REGION_SIZE - OBSLOT_FIXED_SIZE)
#define OBSLOT_MAX_APPLE   16u
#define OBSLOT_ENTRY_SIZE  128u
#define OBSLOT_MODE_READONLY 0u
#define OBSLOT_MODE_WINDOW   1u
#define OBSLOT_MODE_LOG      2u

/* byte offsets of the layout above (the independent model tools/slot/obslot.py is written from the table, not from these) */
#define OBSLOT_OFF_VERSION  8u
#define OBSLOT_OFF_SIZE     12u
#define OBSLOT_OFF_FLAGS    16u
#define OBSLOT_OFF_INSTALL  20u
#define OBSLOT_OFF_VGID     36u
#define OBSLOT_OFF_DISK     52u
#define OBSLOT_OFF_NGUID    68u
#define OBSLOT_OFF_EUI64    84u
#define OBSLOT_OFF_RSV0     92u
#define OBSLOT_OFF_NSZE     96u
#define OBSLOT_OFF_LBA      104u
#define OBSLOT_OFF_MODE     108u
#define OBSLOT_OFF_AFIRST   112u
#define OBSLOT_OFF_ALAST    120u
#define OBSLOT_OFF_ACOUNT   128u
#define OBSLOT_OFF_ENTRIES  132u
#define OBSLOT_OFF_ASHA     2180u
#define OBSLOT_OFF_LOGGUID  2212u
#define OBSLOT_OFF_RSV1     2228u
#define OBSLOT_OFF_LOGFIRST 2232u
#define OBSLOT_OFF_LOGLAST  2240u
#define OBSLOT_OFF_TPOFF    2248u
#define OBSLOT_OFF_TPSIZE   2252u
#define OBSLOT_OFF_TPSHA    2256u
#define OBSLOT_OFF_SEALED   2288u
#define OBSLOT_OFF_RSV2     2320u /* version 1: start of the reserved zero area */
#define OBSLOT_OFF_N1SIZE   2320u /* version 2 */
#define OBSLOT_OFF_N1SHA    2324u
#define OBSLOT_OFF_ESPGUID  2356u
#define OBSLOT_OFF_RSV3     2372u /* version 2: start of the reserved zero area */

struct obslot_view {
    u32 version, size, flags;
    u8 install_id[16], vgid[16], disk_guid[16], nguid[16], eui64[8];
    u64 nsze;
    u32 lba_bytes, mode;
    u64 area_first, area_last;
    u32 apple_count;
    u8 apple_entries[OBSLOT_MAX_APPLE][OBSLOT_ENTRY_SIZE];
    u8 apple_sha256[32];
    u8 log_guid[16];
    u64 log_first, log_last;
    u32 tp_off, tp_size;
    u8 tp_sha256[32];
    const u8 *tp; /* the trackpad image inside the parsed buffer, NULL without one */
    u32 n1_size; /* version 2: size of the pinned N1 ftab file on the ESP, 0 = none (always 0 for a v1 slot) */
    u8 n1_sha256[32], esp_guid[16];
    char sealed_by[32];
    u8 sha256[32]; /* the trailer */
};

enum obslot_rc { OBSLOT_EMPTY, OBSLOT_OK, OBSLOT_BAD_MAGIC, OBSLOT_BAD_VERSION, OBSLOT_BAD_SIZE, OBSLOT_BAD_HASH, OBSLOT_BAD_FIELD };

/* p = the region, avail = bytes readable there. EMPTY: every byte of the first min(avail, OBSLOT_REGION_SIZE) is zero. Else, in this order: magic,
 * version, size (the declared size is OBSLOT_FIXED_SIZE + 32 .. OBSLOT_REGION_SIZE and lies within avail), trailer hash, then every field rule
 * above (BAD_FIELD). *out is written only on OBSLOT_OK. */
enum obslot_rc obslot_parse(const u8 *p, u64 avail, struct obslot_view *out);

/* "slot-empty slot-ok slot-magic slot-version slot-size slot-hash slot-field" */
const char *obslot_rc_name(enum obslot_rc rc);

#endif
