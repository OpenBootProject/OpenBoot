/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Guarded access to target memory and MMIO: a fault returns DBG_EFAULT instead of crashing the
 * debug core. Backends: dbg_core.c (the debug core's own vectors), fake_mem.c (host tests) and
 * dbg_inline.c (DBG_INLINE, the main core's exc_guard).
 */

#ifndef DBG_GUARD_H
#define DBG_GUARD_H

#include "types.h"

#define DBG_OK      0
#define DBG_EFAULT  (-14)
#define DBG_ESERROR (-5)

int dbg_mem_read(u64 addr, void *dst, u32 len);
int dbg_mem_write(u64 addr, const void *src, u32 len);
/* width in bytes: 1, 2, 4 or 8, one access of exactly that width. */
int dbg_mmio_read(u64 addr, u32 width, u64 *val);
int dbg_mmio_write(u64 addr, u32 width, u64 val);
/* True from the first guarded access that saw ISR_EL1.A set; it cannot be cleared. */
bool dbg_serror_pending(void);
/* ESR_EL2 of the last guarded fault; 0 where the backend records none (DBG_INLINE). */
u64 dbg_guard_last_esr(void);

#endif
