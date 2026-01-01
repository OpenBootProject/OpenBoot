/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* `monitor hwprobe pmp` (HWPROBE=1 builds), plan 2026-11-15-pmp-m5a.md, stage M5A of the PMP start design
 * the read-only resolver of the preloaded T6050
 * PMP image at the OpenBoot hold, before any start write. It answers, with reads only: the ASC CPU_STATUS word,
 * the first image header bytes and the CRC32 of the whole 1 MiB SRAM region (a sanity/provenance comparison for
 * the offline SHA256 against Apple's matching image, not a cryptographic claim), the candidate bootargs span at
 * +0x22c/+0x230 and the tags inside it (at most 64 tags, at most 16 payload bytes per tag), and the dart-pmp0
 * register witnesses (TCR/TTBR/PROTECT/ENABLE_STREAMS). No DART init, no PMP start, no write call of any kind:
 * the only accesses are the two read callbacks. A fault or a pending SError stops all later reads and names the
 * exact phase and address; there is no retry. */

#ifndef DBG_PMP_M5A_H
#define DBG_PMP_M5A_H

#include "types.h"

#include "dbg/dbg_hwprobe.h"

/* The fixed experiment addresses and limits (plan Global Constraints; the AOP +0x22c/+0x230 span layout is a
 * hypothesis this probe validates, it is not assumed). */
#define DBG_PMP_M5A_SRAM_PA 0x284500000ULL
#define DBG_PMP_M5A_SRAM_SIZE 0x100000u
#define DBG_PMP_M5A_CPU_STATUS_PA 0x284e00048ULL
#define DBG_PMP_M5A_SPAN_OFF_PA (DBG_PMP_M5A_SRAM_PA + 0x22cULL)
#define DBG_PMP_M5A_SPAN_SIZE_PA (DBG_PMP_M5A_SRAM_PA + 0x230ULL)
#define DBG_PMP_M5A_DART_BASE_PA 0x2841a0000ULL
#define DBG_PMP_M5A_DART_TCR_PA (DBG_PMP_M5A_DART_BASE_PA + 0x1000ULL)
#define DBG_PMP_M5A_DART_TTBR_PA (DBG_PMP_M5A_DART_BASE_PA + 0x1400ULL)
#define DBG_PMP_M5A_DART_PROTECT_PA (DBG_PMP_M5A_DART_BASE_PA + 0x200ULL)
#define DBG_PMP_M5A_DART_ENABLE_STREAMS_PA (DBG_PMP_M5A_DART_BASE_PA + 0xc00ULL)
/* The first header bytes printed for the offline container identification. */
#define DBG_PMP_M5A_HEAD_BYTES 64u
/* The image is CRC-chunked through the same buffer the tag walk double-buffers, so the buffer is the larger. */
#define DBG_PMP_M5A_CRC_CHUNK 1024u
#define DBG_PMP_M5A_TAG_CHUNK 512u
#define DBG_PMP_M5A_MAX_TAGS 64u
/* Payload bytes printed per tag; the size field is always reported whole. */
#define DBG_PMP_M5A_TAG_PRINT 16u

/* A bounded coherent read of target memory (the PMP SRAM window), like the monitor binding's dbg_mem_read: 0 when
 * dst[0..len) is filled, 1 on a fault, 2 when an SError is pending after the read (no retry either way). */
typedef int (*dbg_pmp_m5a_coh)(void *ctx, u64 pa, void *dst, u32 len);

/* First line `hwprobe pmp: read-only resolver, no start, no writes`. Then, in order: `hwprobe pmp cpustatus
 * 0x284e00048 = 0x<v>`; `hwprobe pmp head 0x284500000 = <64 bytes hex>`; `hwprobe pmp crc32 = 0x<v>` (the CRC32
 * of the whole 1 MiB region, chained over the CRC-chunk reads); `hwprobe pmp span off=0x<o> size=0x<s> ok`, or
 * `... refuse` when the span is not 4-aligned, runs past the region, wraps, is smaller than one tag or larger than
 * the region (the blob is not read); `hwprobe pmp tag[<i>] key=<4 chars> size=<n> payload=0x<hex, at most 16
 * bytes>` for every valid tag, a truncated header, a payload past the span end or a non-printable key ends the walk
 * with `hwprobe pmp tags refuse off=0x<o> reason=trunc|overflow|key`, and a 64th valid tag ends it with
 * `hwprobe pmp tags stop: max 64`; then the four `hwprobe pmp dart <name> 0x<pa> = 0x<v>` witness lines. A fault
 * or SError in any phase ends everything later with `hwprobe pmp <phase> 0x<pa> fault[ esr=0x<esr>]` or
 * `... serror` (esr where the read reports one): cpustatus, head, crc32, span, tag, dart — the dart words already
 * read stay on lines of their own. rd or coh NULL: `hwprobe pmp: no reader` and nothing is read. Writes at most
 * cap bytes with a NUL; a cut text still ends in a newline. Returns the length. */
size_t dbg_pmp_m5a_format(dbg_hwprobe_rd rd, dbg_pmp_m5a_coh coh, void *ctx, char *buf, size_t cap);

#endif
