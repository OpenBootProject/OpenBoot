/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef FDPKG_H
#define FDPKG_H

#include "types.h"

/* The boot object is openboot.bin (span OB_IMAGE_SPAN) followed by this package: a 16 KiB header, the 256 KiB measured install slot (obslot.h) and
 * the 8 MiB EDK2 FD, always OB_OBJECT_SIZE bytes. The header sits at _payload_start. Pure units: no I/O. tools/obpack.py writes the same layout.
 * Package v2 (layout 3, installer .2) carries the slot; a v1 package (layout 2: header, FD) still parses, without a slot. */
#define FDPKG_MAGIC    "OBFDPKG1"
#define FDPKG_VERSION  2u
#define FDPKG_VERSION_1 1u /* layout 2: no slot; still parsed (sideload transition), never written */
#define FDPKG_HDR_SIZE 0x4000u
#define FDPKG_FD_SIZE  0x800000u
#define FDPKG_HAS_FD   1u
#define FDPKG_HAS_SLOT 2u         /* v2: the slot at package offset FDPKG_SLOT_OFF, FDPKG_SLOT_SIZE bytes; the FD follows it */
#define FDPKG_SLOT_OFF 0x4000u
#define FDPKG_SLOT_SIZE 0x40000u
#define FDPKG_PKG_SIZE    (FDPKG_HDR_SIZE + FDPKG_SLOT_SIZE + FDPKG_FD_SIZE) /* a v2 package: 0x844000 */
#define FDPKG_PKG_SIZE_V1 (FDPKG_HDR_SIZE + FDPKG_FD_SIZE)                   /* a v1 package: 0x804000 */
/* Layout 3 (2026-12-03, measured slot): object 0x2844000 (layout 2: 0x2804000, layout 1: 0x1604000); span unchanged. openboot-raw.ld _image_span. */
#define OB_IMAGE_SPAN  0x2000000u
#define OB_OBJECT_SIZE 0x2844000u /* OB_IMAGE_SPAN + FDPKG_PKG_SIZE (fdpkg.c asserts it) */
#define OB_OBJECT_SIZE_L2 0x2804000u /* the layout-2 raw object: one release of sideload transition (sl_image_plan, hw-run) */
/* The kernel-collection object (tools/tso-kc/openboot-nobx-kc.ld KC_OBJECT_SIZE, KC_PAYLOAD_OFF): the same package at a fixed offset inside it, ending at its __LINKEDIT
 * page. A package says which object it was packed into (object_size), one of the two. Layout 3: 0x3000000 / 0x27b8000 (layout 2: 0x27f8000, layout 1: 0xef8000). */
#define OB_KC_OBJECT_SIZE 0x3000000u
#define OB_KC_PAYLOAD_OFF 0x27b8000u /* OB_KC_OBJECT_SIZE - the __LINKEDIT page - the package (fdpkg.c asserts it) */
/* The larger of the two objects: what the sideload window must hold (SL_WINDOW_MIN) and what check_image_layout.sh's slide limit counts. */
#define OB_MAX_OBJECT_SIZE (OB_KC_OBJECT_SIZE > OB_OBJECT_SIZE ? OB_KC_OBJECT_SIZE : OB_OBJECT_SIZE)

struct fdpkg_hdr { /* little endian; on disk: these 124 bytes (sizeof 128 with the tail padding), then zeros to FDPKG_HDR_SIZE. A v1 header has its CRC at offset 112 (slot_off holds it) and slot_off, slot_size, hdr_crc32 are not v1 fields */
    u8 magic[8];
    u32 version, hdr_size, flags, fd_size;
    u64 fd_base;
    u32 fv_off, fv_size, fd_crc32, object_size;
    char payload_tag[32], fd_tag[32];
    u32 slot_off, slot_size; /* FDPKG_HAS_SLOT: FDPKG_SLOT_OFF, FDPKG_SLOT_SIZE; else 0, 0 */
    u32 hdr_crc32;           /* IEEE CRC32 of the 120 bytes before it (v1: of the 112 bytes before offset 112); never covers the slot or the FD */
};

enum fdpkg_rc { FDPKG_OK, FDPKG_ABSENT, FDPKG_NO_FD, FDPKG_BAD_HDR, FDPKG_BAD_CRC };

u32 fdpkg_crc32(const u8 *p, u64 n); /* zlib.crc32 */
/* p = _payload_start, avail = bytes readable there. ABSENT: no magic. NO_FD: valid header without FDPKG_HAS_FD. */
enum fdpkg_rc fdpkg_check_hdr(const void *p, u64 avail, u64 want_fd_base, const struct fdpkg_hdr **out);
/* The FD base the header names (device-config phase 0, A5: stage 1's default FD base comes from the package it carries). The same header
 * checks as fdpkg_check_hdr - magic, header CRC, version and sizes, a non-zero base - except that the base is not compared to anything;
 * *base is written only on FDPKG_OK. */
enum fdpkg_rc fdpkg_peek_fd_base(const void *p, u64 avail, u64 *base);
enum fdpkg_rc fdpkg_check_fd(const struct fdpkg_hdr *h, const u8 *fd); /* OK or BAD_CRC */
/* Offset of the FD behind the package start of a header fdpkg_check_hdr accepted: hdr_size, plus the slot when the package has one. */
u32 fdpkg_fd_off(const struct fdpkg_hdr *h);
/* The package's slot region (OBSLOT_REGION_SIZE bytes behind the header, obslot.h), or NULL for a package without one. */
const u8 *fdpkg_slot(const struct fdpkg_hdr *h);
/* Bytes the whole package occupies for this header (hdr_size + slot + fd_size). */
u64 fdpkg_pkg_size(const struct fdpkg_hdr *h);

#endif
