/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Q4 ray-tracing replay containers read from the carrier stick at run time (`agxfw kern 505..509`), pure part: the paths, CRC-32, the sidecar parse and the AGXRTQ01 parser that
 * turns a container into the struct agx_rp2 / agx_ktab_ent / agx_ktab_cfg the proven rp2 replay path consumes. No I/O here (the reads are the agx_rplfile_size / agx_rplfile_read hooks
 * of agx_rplfile.h, strong in agx_fwboot_hw.c). No captured byte lives in the source tree: openboot-windows-drivers/tools/agx3asm/gate25.py write_q4 writes the files, openboot-windows-drivers/tools/agx3asm/agxrtq-stage.sh puts them on
 * the stick:
 *     /agxreplay/<stem>.rtq   the container          /agxreplay/<stem>.crc   8 hex digits, the CRC-32 (zlib) of the .rtq, then anything
 *
 * AGXRTQ01 (little endian; offsets are file offsets; every field is bounds-checked before use):
 *   0x00 "AGXRTQ01"  0x08 u32 version = 1  0x0c u32 total_len (= the file size)  0x10 u32 crc32 of bytes 0x40..total_len  0x14 u32 scene (0 n17, 1 n64)  0x18 u32 variant (0 c0, 1 t1, 2 t2)
 *   0x1c u32 nsec  0x20 u32 structure API size  0x24 u32 structure offset in the replay image (carried page + 0x400)
 *   0x40 META (0x100 bytes): u32 launch[12] @0, grid[3] @0x30, local[3] @0x3c, w0bits @0x48, w1t @0x4c, w10x @0x50, st_len @0x54, code_len @0x58, nexp @0x5c, out_off @0x60, span @0x64,
 *        u64 tab_va @0x68, tail_lo @0x70, tail_hi @0x74, tpr_off @0x78, low_bytes @0x7c, big_bytes @0x80 (carried pages in the big buffer at replay image offsets AGX_KSM_BIG_OFF ..: structures
 *        that live in their own allocation in the capture and are built by us; 0 = none, a multiple of the page size, at most AGX_KSM_BIG_BYTES; Q5)
 *   0x140 nsec x {char tag[4], u32 off, u32 len, u32 count}: ST (state block) PRE (0x40) CODE CHNK {dst, len, data off} MAP {u64 page VA, u32 dst, 0} REL {kind, site, site2, 0, u64 src}
 *        LOW {u64 gpu, u32 bytes, u32 off} LCHK {dst, len, data off} UW {u64 index, u64 value} EXP (u32 words) DATA (the bytes CHNK / LCHK point into), each exactly once. */
#ifndef AGX_RTQFILE_H
#define AGX_RTQFILE_H

#include <stddef.h>
#include <stdint.h>
#include "agx_chan.h"

#define AGX_RTQ_MAX 0x200000u  /* the load buffer (EL2 pool): the containers are 1.61 .. 1.62 MB (low heaps 1.59 MB) */
#define AGX_RTQ_WORK 0x10000u  /* parse work area behind the file bytes: the struct agx_rtq and its arrays (about 8 KiB used) */
#define AGX_RTQ_HDR 0x40u
#define AGX_RTQ_MAXSEC 16u

struct agx_rtq {
    uint32_t scene, variant, api_size, as_off;
    struct agx_rp2 rp2;
    struct agx_ktab_cfg cfg;
    struct agx_ktab_ent ent;
};

uint32_t agx_rtq_crc32(uint32_t crc, const void *p, size_t n); /* zlib crc32: start with 0 */
int agx_rtq_parse_crc(const char *txt, size_t n, uint32_t *crc); /* first 8 hex digits; 0, or -1 */
int agx_rtq_path(const char *stem, const char *ext, char *out, size_t cap); /* "/agxreplay/<stem><ext>"; 0, or -1 when cap is too small */
/* Parse a container (buf, len) into work (AGX_RTQ_WORK bytes, 8-aligned): the result lives in work and points into buf, which must stay. name = ent.name. NULL on any defect, *why = a
 * short reason ("size", "magic", "version", "length", "crc", "sections", "meta", "bounds", "work"). The scene / variant check against the row is the caller's. */
struct agx_rtq *agx_rtq_open(const void *buf, size_t len, void *work, size_t worklen, const char *name, const char **why);

#endif
