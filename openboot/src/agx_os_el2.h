/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The EL2 host of the AGX driver core (win/gpu/agxkmd/core): an agx_os over five callbacks, so the armed bring-up ladder the Windows
 * driver runs can run from the OpenBoot monitor before any guest (AGX_FWBOOT=1, `agxfw`; design
 *  Pure: no MMIO, no globals, no libc beyond memset; the hardware
 * glue is agx_fwboot_hw.c, the host tests supply their own callbacks (tests/agx_el2_host/test_fwboot.c).
 *
 * Shim reason: none at run time. This is a bring-up host for code whose shipped home is the Windows driver; exit path: the image is
 * built without AGX_FWBOOT once the Windows host reaches the ready word.
 *
 * What it provides to the core:
 *  - rd/wr: through io->rd / io->wr. The first access that fails latches `fault` (address, direction, callback code); every later
 *    read returns 0 and every later write is dropped, so a ladder that keeps going after a fault touches nothing more.
 *  - alloc_coherent: a bump allocator over one caller-supplied pool (zeroed, power-of-two alignment); the newest block can be freed,
 *    any other free is counted and leaked. The device-visible PA is pool_pa + offset.
 *  - udelay: waits on io->now_us; once the step's time budget is spent it returns at once and latches budget_out, so the core's
 *    polling loops (which count polls, not time) end quickly instead of holding the core for their 10-20 s worst case.
 *  - log: formatted with io->vfmt into a linear text buffer; when it is full, later lines are counted and dropped; io->line (optional)
 *    gets every line as it is written (the console).
 *  - sync_isr runs the callback inline (one caller, no interrupt), queue_dpc and the tx lock only count. */
#ifndef AGX_OS_EL2_H
#define AGX_OS_EL2_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include "agx_os.h"

struct agx_el2_io {
    void *ctx;
    /* one access of exactly width bytes (4 or 8); 0 = done, nonzero = fault or SError (the code is kept in agx_os_el2.fault_rc) */
    int (*rd)(void *ctx, uint64_t pa, uint32_t width, uint64_t *val);
    int (*wr)(void *ctx, uint64_t pa, uint32_t width, uint64_t val);
    uint64_t (*now_us)(void *ctx);
    /* CPU pointer for [pa, pa + bytes) of memory the core did not allocate (the carve-outs), NULL when EL2 cannot read it */
    void *(*map_phys)(void *ctx, uint64_t pa, size_t bytes);
    int (*vfmt)(char *buf, size_t size, const char *fmt, va_list ap);
    void (*line)(void *ctx, const char *text); /* optional */
};

struct agx_os_el2 {
    agx_os os; /* first: an agx_os pointer casts back */
    const struct agx_el2_io *io;
    uint8_t *pool;
    uint64_t pool_pa;
    size_t pool_bytes, pool_used, pool_high;
    unsigned allocs, leaked_frees;
    uint64_t deadline_us; /* 0 = no budget */
    _Bool budget_out;
    _Bool fault, fault_wr;
    uint64_t fault_pa;
    int fault_rc;
    char *log;
    size_t log_cap, log_len;
    unsigned log_lines, log_dropped;
    _Bool log_mute;       /* `agxfw render 19` service mode: lines are not written, only counted in log_muted (not in log_lines) */
    unsigned log_muted;
    uint64_t (*log_clk)(void); /* NULL = off; when set, el2_log adds the clock ticks spent in io->line (the console write) to log_ticks: the time cost of log output inside a measured window (agx_fwboot.c rnd_rec_partial) */
    uint64_t log_ticks;
    unsigned dpcs;
};

/* pool must be 16 KiB aligned at both pool and pool_pa; log may be NULL (lines then go to io->line only). Returns 0, or -1 for a NULL
 * or incomplete io, a NULL or misaligned pool. */
int agx_os_el2_init(struct agx_os_el2 *o, const struct agx_el2_io *io, void *pool, uint64_t pool_pa, size_t pool_bytes, char *log,
                    size_t log_cap);
/* Task E (`agxfw stop`): the bump pointer, the allocation and leaked-free counters back to zero. pool_high keeps its maximum (a restart cycle that
 * allocates the same way leaves it unchanged). Nothing is zeroed here: every allocation zeroes its own block. Only after the firmware that could
 * reach the pool is stopped. */
void agx_os_el2_pool_reset(struct agx_os_el2 *o);
/* the step may spend us microseconds from now inside udelay; 0 removes the budget. Clears budget_out. */
/* LIFO release for a group of allocations: mark before, rewind to it after (nothing allocated since may still be in use; -1 when mark is above the bump pointer) */
size_t agx_os_el2_pool_mark(const struct agx_os_el2 *o);
int agx_os_el2_pool_rewind(struct agx_os_el2 *o, size_t mark);
void agx_os_el2_budget(struct agx_os_el2 *o, uint64_t us);
/* the CPU counter (cntpct_el0 / cntfrq_el0; x86 host tests: 0 ticks, or agx_test_cnt_hook, at 24 MHz): the bodies of the agx_os now_ticks / tick_hz hooks, callable without an agx_os
 * (the monitor's cnt_now / cnt_freq, the log clock of el2_log) */
uint64_t agx_os_el2_cnt_now(void);
uint64_t agx_os_el2_cnt_freq(void);
/* struct agx_bringup.map_phys / unmap_phys */
void *agx_os_el2_map_phys(agx_os *os, uint64_t pa, size_t bytes);
void agx_os_el2_unmap_phys(agx_os *os, void *va, size_t bytes);
/* the CPU pointer of a pool PA range, NULL when it is not inside the used part of the pool */
void *agx_os_el2_pool_va(const struct agx_os_el2 *o, uint64_t pa, size_t bytes);

#endif
