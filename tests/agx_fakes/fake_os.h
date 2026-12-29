// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host agx_os: MMIO as a table of 32-bit words keyed by address with a write log, coherent memory
 * from aligned_alloc, a counted udelay and a log to stderr. */
#ifndef FAKE_OS_H
#define FAKE_OS_H

#include <pthread.h>
#include "agx_os.h"

#define FAKE_OS_MAX_REGS 2048 /* the render register-window read-out (clear-fix) reads ~600 */
#define FAKE_OS_MAX_WRITES 4096 /* DWMSEG.md: test_light ran out at 1024 with two more jobs; FWREC.md added five submits and two recoveries */
#define FAKE_OS_MAX_BLOCKS 2048 /* agx-p1: 31 render slots of 16 buffers each plus their table pages (test_light) */

/* the fake PA of a coherent block is its host VA with this bit set */
#define FAKE_OS_PA_TAG 0x8000000000000000ULL

struct fake_os_write {
    uint64_t addr, value;
    int width; /* 32 or 64 */
};

typedef struct fake_os {
    agx_os os; /* first, so an agx_os pointer casts back to the fake */
    struct { uint64_t addr; uint32_t value; } regs[FAKE_OS_MAX_REGS];
    int nregs;
    struct fake_os_write writes[FAKE_OS_MAX_WRITES];
    size_t nwrites;
    /* called with the address before every rd32/rd64; a test sets it to make a register change
     * under polling (fake_os_set32 from the hook) */
    void (*on_read)(struct fake_os *f, uint64_t addr);
    /* called with the address before every wr32/wr64 is applied and logged (a test reads host state at the moment of the write) */
    void (*on_write)(struct fake_os *f, uint64_t addr);
    /* called before every sync_isr callback runs, with the 1-based number of the call; a test uses it to make
     * the device change "just before the lock is taken" */
    void (*on_sync)(struct fake_os *f, unsigned n);
    unsigned syncs;        /* sync_isr calls (the interrupt lock was taken) */
    unsigned sync_refuse;  /* nonzero: sync_isr skips the callback and returns 0; checked after on_sync, so a hook may set it */
    unsigned sync_refused; /* sync_isr calls that were skipped */
    void (*last_sync_fn)(void *ctx); /* the callback of the latest sync_isr call, run or skipped */
    unsigned in_sync;      /* nonzero while a sync_isr callback runs (the ISR is excluded) */
    unsigned queued_dpcs;  /* queue_dpc calls */
    unsigned queued_dpcs_outside_sync; /* queue_dpc calls made while no sync_isr callback ran (an ISR would be the other legal place) */
    unsigned udelays;      /* udelay calls */
    uint64_t udelay_us;    /* microseconds asked for in total */
    unsigned live_allocs;  /* alloc_coherent blocks not yet freed */
    uint64_t live_bytes;   /* POOLLEAK.md: their bytes (as allocated, rounded to the alignment) */
    size_t pool_room;      /* POOLLEAK.md: what the pool_headroom hook answers; answered while pool_room_on is set (a tight pool); else (size_t)-1, no limit */
    int pool_room_on;
    /* the live coherent blocks, for fake_os_pa_to_va (a scripted firmware turns a PA it got from fake_uat_walk back into host memory) */
    struct { void *va; uint64_t pa; size_t bytes; int kept; } blocks[FAKE_OS_MAX_BLOCKS];
    unsigned nblocks;
    unsigned pool_allocs, pool_frees; /* alloc_pool / free_pool calls (F9: scratch that is not DMA memory) */
    unsigned keep_calls;   /* keep_coherent calls (A9-L1): blocks the core told the OS layer never to release */
    /* called by every udelay with the fake's counters already updated: time passes while the host waits, so a scripted device may run
     * here (a poll loop that only reads host memory has no other point at which the device could answer) */
    void (*on_udelay)(struct fake_os *f);
    /* called by every dcache_clean with its range (A8-SWITCH: a test checks that no clean falls on a map_phys view such as the shared L2) */
    void (*on_clean)(struct fake_os *f, const void *va, size_t bytes);
    unsigned cleans;       /* dcache_clean calls */
    unsigned invals;       /* dcache_inval calls (S1 hook) */
    unsigned tlbis;        /* tlbi_asid calls (S1 hook) */
    uint64_t last_tlbi;    /* the operand of the latest tlbi_asid call */
    unsigned map_phys_calls, unmap_phys_calls; /* S1 hooks */
    char last_log[1024];  /* the newest agx_log message, truncated */
    char log_hist[64][256]; /* the first 64 agx_log messages, oldest first, each truncated; nlog counts them all */
    unsigned nlog;
    int dirty_allocs;      /* alloc_coherent fills with 0xa5 instead of 0: a caller that needs zeros must write them */
    int low_pa;            /* nonzero: the PA of a coherent block is its host VA masked to the UAT's 42-bit, 16 KiB field (no tag bit), so agx_uat_map accepts it;
                            * 2: masked to 41 bits, so a page can also be linked into the shared L2 (agx_uat_shl2_table_desc refuses PAs >= 2^41) */
    /* the tx lock: a real (error-checking) mutex so a test may run senders on threads; a relock by the holder is counted
     * in tx_nested instead of deadlocking */
    pthread_mutex_t tx_mutex;
    unsigned tx_locks, tx_unlocks;
    unsigned tx_held;            /* nonzero while a sender holds the lock */
    unsigned tx_nested;          /* tx_lock called by the thread that already holds it */
    unsigned tx_nest_skip;
    unsigned udelays_under_tx_lock; /* udelay calls made while the tx lock was held */
    /* CompletionMode 1 (COMPLETION-IRQ.md): fake_os_enable_wake installs wake_wait / wake_signal and a running clock (now_ticks 0 otherwise). wake_wait runs on_udelay (the scripted device takes a step),
     * then returns 1 when a signal is pending (consumed) and advances the clock by 50 us, or returns 0 and advances it by the whole timeout. on_wake lets a test raise the signal the DPC would. */
    int clock_on;
    uint64_t clock_ticks;        /* 24 MHz */
    unsigned wake_waits, wake_signals, wake_hits;
    uint64_t wake_wait_us;       /* microseconds asked for by wake_wait in total */
    int wake_pending;
    void (*on_wake)(struct fake_os *f);
    uint64_t tx_guard[2];        /* writes to these addresses (the two INBOX data words) must happen under the tx lock; 0 = unused */
    unsigned unguarded_writes;   /* writes to tx_guard addresses without the tx lock */
    unsigned slow_guard_write;   /* nonzero: a write to tx_guard[0] sleeps ~20 us, so an unserialised second sender gets in between */
} fake_os;

void fake_os_init(fake_os *f);
void fake_os_enable_wake(fake_os *f);
/* forget registers, writes, hook and counters; keep the vtable */
void fake_os_reset(fake_os *f);
void fake_os_set32(fake_os *f, uint64_t addr, uint32_t v);
void fake_os_set64(fake_os *f, uint64_t addr, uint64_t v);
uint32_t fake_os_get32(fake_os *f, uint64_t addr);
uint64_t fake_os_get64(fake_os *f, uint64_t addr);
/* The host pointer of a fake PA inside a live coherent block (alloc_coherent), or NULL when pa lies in no block or the range [pa, pa + bytes)
 * leaves it. Works with and without low_pa. */
void *fake_os_pa_to_va(fake_os *f, uint64_t pa, size_t bytes);
/* What the glue's agx_os_wdm_free_all does (A9-L1): free every live coherent block that keep_coherent did not mark, leave the kept ones.
 * Returns the number of blocks freed. */
unsigned fake_os_free_unkept(fake_os *f);
/* the write log, oldest first */
const struct fake_os_write *fake_os_writes(fake_os *f, size_t *n);
/* the newest write, or NULL if there is none */
const struct fake_os_write *fake_os_last_write(fake_os *f);

#endif
