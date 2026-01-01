// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host backend of dbg_hw.h and dbg_guard.h: a fake clock, and target addresses mapped onto host
 * buffers. */
#ifndef FAKE_MEM_H
#define FAKE_MEM_H

#include "types.h"

/* What dbg_guard_last_esr() returns: a data abort, translation fault. */
#define FAKE_MEM_FAULT_ESR 0x96000005ULL

/* The fake CNTPCT, 1000 ticks per ms. Each dbg_now() returns it, then adds fake_now_step (0: a still clock). */
extern u64 fake_now, fake_now_step;
/* How often dbg_park was called (the real one never returns) and with which slot. */
extern u32 fake_parks;
extern u64 fake_park_slot;
extern u64 fake_park_pad; /* dbg_park's second argument: 1 = the park pad (ABI 2) */
/* dbg_park_probe: what it returns (DBG_PARK_PROBE_RET = the pair ran, 0 = the fetch faulted), how often it ran and on which address. */
extern u64 fake_park_probe_ret;
extern u32 fake_park_probes;
extern u64 fake_park_probe_target;

/* Calls of dbg_mem_write (dbg_mmio_write goes through it) and dbg_wr32 so far; a test of a read-only path checks that it did not move. */
extern u64 fake_mem_writes;

/* Target [addr, addr + len) reads and writes host[0..len). */
void fake_mem_map(u64 addr, void *host, u64 len);
/* Guarded accesses to [addr, addr + len) fault, mapped or not. */
void fake_mem_fault(u64 addr, u64 len);
/* Guarded WRITES to [addr, addr + len) fault; reads still work (no clearing). */
void fake_mem_write_fault(u64 addr, u64 len);
/* dbg_rd32/dbg_wr32 in [addr, addr + len) call rd/wr with the offset instead of touching memory
 * (a register file with side effects). The guarded accesses do not see these windows. */
void fake_mem_mmio(u64 addr, u64 len, u32 (*rd)(u64 off), void (*wr)(u64 off, u32 v));
/* hook is called at the start of every guarded read (dbg_mem_read) with the address, the length and ctx, before any byte is
 * copied: a test changes the target memory there to model the writer racing the reader. NULL removes it. */
void fake_mem_read_hook(void (*hook)(u64 addr, u64 len, void *ctx), void *ctx);
/* What dbg_serror_pending() returns. */
void fake_mem_set_serror(bool on);
/* dbg_dc_civac, dbg_dc_cvac and dbg_ic_ivau each keep a log of their ranges (at most 256 between
 * clears): whether a call covered all of [p, p + n). */
void fake_mem_civac_clear(void);
bool fake_mem_civac_covers(const void *p, u64 n);
void fake_mem_cvac_clear(void);
bool fake_mem_cvac_covers(const void *p, u64 n);
void fake_mem_ivau_clear(void);
bool fake_mem_ivau_covers(const void *p, u64 n);

#endif
