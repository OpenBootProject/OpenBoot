/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The pure parts of `monitor prof` (dbg_mon.c): base64 for the dump lines, the software walk of a guest stage 1 for `prof page`, and how many
 * records fit in a reply. No globals, no MMIO; the walk reads only through the callback, which refuses anything outside DRAM. */
#ifndef DBG_PROF_CORE_H
#define DBG_PROF_CORE_H

#include "types.h"

/* Writes the base64 (RFC 4648, with padding) of in[0..n) and a NUL to out (4 * ceil(n / 3) + 1 bytes); returns the characters without the NUL. */
u32 dbg_b64_encode(const u8 *in, u32 n, char *out);

/* The result of dbg_prof_s1_walk */
enum {
    DBG_PROF_WALK_OK = 0,
    DBG_PROF_WALK_GRANULE = -1, /* TCR_EL1.TG0 is not 4 KiB (the only granule walked) */
    DBG_PROF_WALK_RANGE = -2,   /* the VA is outside TTBR0's range (T0SZ) */
    DBG_PROF_WALK_INVALID = -3, /* an invalid or reserved descriptor; *level says where */
    DBG_PROF_WALK_READ = -4,    /* the reader refused or faulted on a table word; *level says where */
};

/* Reads the 8-byte word at physical address pa; non-zero refuses (not DRAM, fault). */
typedef int (*dbg_prof_rd64)(void *ctx, u64 pa, u64 *v);

/* The guest's stage 1 for a TTBR0 VA (stage 2 is the identity, so the output is the physical address): ttbr0 as TTBR0_EL1 holds it (ASID and CnP
 * ignored), tcr the guest's TCR_EL1 (T0SZ, TG0 = 4 KiB). 4-level and shorter walks, 1 GiB and 2 MiB blocks. *pa is the address of va itself. */
int dbg_prof_s1_walk(u64 ttbr0, u64 tcr, u64 va, dbg_prof_rd64 rd, void *ctx, u64 *pa, int *level);

/* A dump line is "P <8 hex index> <base64 of up to EL2_PROF... records>\n": its length for k records of stride bytes. */
#define DBG_PROF_LINE_RECS 3
static inline u32 dbg_prof_line_len(u32 k, u32 stride)
{
    return 2 + 8 + 1 + 4 * ((k * stride + 2) / 3) + 1;
}

/* The most text one `prof dump` or `prof page` reply carries. The first hardware run (kc-prof1) sent a 64 KiB dump reply while the guest ran and native ch-0
 * went silent after 46 KB of it (console and monitor alike, until a VDM reboot); replies of the size `el2cpus` sends (about 10 KiB) were fine there. */
#define DBG_PROF_REPLY_MAX 12288u

/* The room a prof reply may use of `room` bytes left in the monitor's text buffer. */
static inline u32 dbg_prof_reply_room(u32 room)
{
    return room < DBG_PROF_REPLY_MAX ? room : DBG_PROF_REPLY_MAX;
}

/* How many records of `stride` fit in `room` bytes of reply text after `reserve` bytes for the header and the end line. */
u32 dbg_prof_dump_fit(u32 room, u32 reserve, u32 stride);

#endif
