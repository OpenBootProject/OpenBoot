/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The debug core's MMIO, counter, barrier and cache operations. Debug-core files reach the
 * hardware only through these, so they build on the host with DBG_HOST, where fake_mem.c
 * supplies them (fake_now, 1000 ticks per ms).
 */

#ifndef DBG_HW_H
#define DBG_HW_H

#include "types.h"

#ifdef DBG_HOST

u64 dbg_now(void);
u64 dbg_ticks_per_ms(void);
u32 dbg_rd32(u64 a);
void dbg_wr32(u64 a, u32 v);
void dbg_dmb(void);
void dbg_dsb(void);
void dbg_dc_civac(const void *p, u64 n);
void dbg_dc_cvac(const void *p, u64 n);
void dbg_ic_ivau(const void *p, u64 n);
/* n bytes of ordinary DRAM at target address a (the host build writes the mapped fake memory; 0, or a negative DBG_E*) */
int dbg_ram_write(u64 a, const void *p, u32 n);

#else

#include "string.h"

#include "memory.h"
#include "utils.h"

static inline u64 dbg_now(void)
{
    return mrs(CNTPCT_EL0);
}

static inline u64 dbg_ticks_per_ms(void)
{
    return mrs(CNTFRQ_EL0) / 1000;
}

static inline u32 dbg_rd32(u64 a)
{
    return read32(a);
}

static inline void dbg_wr32(u64 a, u32 v)
{
    write32(a, v);
}

static inline void dbg_dmb(void)
{
    sysop("dmb sy");
}

static inline void dbg_dsb(void)
{
    sysop("dsb sy");
}

static inline void dbg_dc_civac(const void *p, u64 n)
{
    dc_civac_range((void *)p, n);
}

static inline void dbg_dc_cvac(const void *p, u64 n)
{
    dc_cvac_range((void *)p, n);
}

static inline void dbg_ic_ivau(const void *p, u64 n)
{
    ic_ivau_range((void *)p, n);
}

/* A plain copy into DRAM the caller has checked to be a block the main core owns (the sideload window): no guard per access, which
 * is what the 16 KiB PAWs of the download path need. The debug core runs on the main core's page tables, so every heap block is
 * mapped read-write for it. The caller cleans the range to the point of coherency before anything else reads or executes it. */
static inline int dbg_ram_write(u64 a, const void *p, u32 n)
{
    memcpy((void *)a, p, n);
    return 0;
}

#endif

#endif
