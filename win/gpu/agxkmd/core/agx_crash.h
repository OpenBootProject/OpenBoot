/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* S12 of the driver-night refactor: the parse of the firmware's crash log (the RTKit crashlog buffer, ep 1), moved out of the EL2 monitor's crashlog_of
 * (openboot/src/agx_fwboot.c, which keeps the reads of the buffer and every printed line). Pure: bytes in, struct out; freestanding, no OS include, no
 * allocation; every read is bounded by the length the caller gives, so a truncated or garbage buffer gives a decoded-nothing result, never a read past the end.
 *
 * The layout is the one documented in agx_fwboot.c / agx_dvfs.h (M5, header version 0x303, hardware runs gpu-real-m1d, lq5-e2): 'CLHE' {u32 fourcc, version,
 * size, flags} + 16 zero bytes, then sections {u32 fourcc, pad, version, size}: 'Cstr' panic text, 'Cver' RTKit build, 'Crg8' the register file (from the
 * section start: x0 at +0x18 + 8n, lr +0x108, sp +0x110, pc +0x118, FAR +0x340, ESR +0x350, section size 0x360), 'Csts', 'Cmbx', 'Ccdp'. The monitor does
 * not walk the sections: it scans every 4 bytes from +0x20 for 'Crg8' with a nonzero pc (agx_crash_parse does the same, byte for byte). The GFX1 abort
 * decode that walks the sections is agx_dvfs_crash_decode (agx_dvfs.h). */
#ifndef AGX_CRASH_H
#define AGX_CRASH_H

#include <stdint.h>
#include <stddef.h>

#define AGX_CRASH_BYTES 0x8000u        /* the buffer the monitor reads (RTKit crashlog buffer, 32 KiB) */
#define AGX_CRASH_CLHE  0x434c4845u    /* 'CLHE' as the monitor reads it: the little-endian word at +0 */
#define AGX_CRASH_CRG8  0x43726738u    /* 'Crg8' */
#define AGX_CRASH_DUMP_MAX 0x800u      /* the monitor dumps at most this many bytes as words */
#define AGX_CRASH_TEXT_LINE 160u       /* longest printable run that is handed out in one piece */

enum agx_crash_kind {
    AGX_CRASH_NOHDR = 0, /* no 'CLHE' header: the buffer still holds its fill (no crash) or is garbage; first[] says what it holds */
    AGX_CRASH_HDR        /* a 'CLHE' header */
};

struct agx_crash {
    enum agx_crash_kind kind;
    uint32_t first[2];        /* the first two words of the buffer (0 when the buffer is shorter) */
    uint32_t version, size, flags; /* HDR: header fields; size as written by the firmware (not clamped) */
    uint32_t limit;           /* HDR: size clamped to the bytes given: the range the dump and the scans cover */
    uint32_t dump_end;        /* HDR: end of the word dump = min(limit, AGX_CRASH_DUMP_MAX) (the dump starts at 0 in steps of 32; a step may read up to 31 bytes past it) */
    _Bool crashed;            /* HDR: a 'Crg8' section with a nonzero pc was found: the firmware took an exception */
    uint32_t crg8_off;        /* offset of that section */
    uint64_t pc, lr, far_addr, x0, x4; /* far_addr, not far: `far` is a macro in the Windows headers */
    uint32_t esr;
};

/* the little-endian word at byte `off`; 0 when the word is not entirely inside the first n bytes */
uint32_t agx_crash_word(const uint8_t *p, size_t n, size_t off);

/* Parse n bytes at p (the monitor passes AGX_CRASH_BYTES). 1 = a 'CLHE' header (o->kind HDR), 0 = none (o->first filled). NULL p or n < 4: 0 with everything zero. */
int agx_crash_parse(const uint8_t *p, size_t n, struct agx_crash *o);

/* Every printable ASCII run of at least 4 characters in the first n bytes (also the ones cut at AGX_CRASH_TEXT_LINE characters), in order, each NUL-terminated,
 * handed to cb(ctx, run). Returns the number of runs. */
size_t agx_crash_text_runs(const uint8_t *p, size_t n, void (*cb)(void *ctx, const char *run), void *ctx);

#endif
