// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "fake_os.h"

/* The word at addr, inserting a zero one if absent. */
static uint32_t *word(fake_os *f, uint64_t addr)
{
    for (int i = 0; i < f->nregs; i++)
        if (f->regs[i].addr == addr)
            return &f->regs[i].value;
    if (f->nregs == FAKE_OS_MAX_REGS) {
        fprintf(stderr, "fake_os: more than %d registers\n", FAKE_OS_MAX_REGS);
        exit(2);
    }
    f->regs[f->nregs].addr = addr;
    f->regs[f->nregs].value = 0;
    return &f->regs[f->nregs++].value;
}

static void record(fake_os *f, uint64_t addr, uint64_t value, int width)
{
    if (f->nwrites == FAKE_OS_MAX_WRITES) {
        fprintf(stderr, "fake_os: more than %d writes\n", FAKE_OS_MAX_WRITES);
        exit(2);
    }
    f->writes[f->nwrites++] = (struct fake_os_write){.addr = addr, .value = value, .width = width};
}

void fake_os_set32(fake_os *f, uint64_t addr, uint32_t v)
{
    *word(f, addr) = v;
}

void fake_os_set64(fake_os *f, uint64_t addr, uint64_t v)
{
    *word(f, addr) = (uint32_t)v;
    *word(f, addr + 4) = (uint32_t)(v >> 32);
}

uint32_t fake_os_get32(fake_os *f, uint64_t addr)
{
    return *word(f, addr);
}

uint64_t fake_os_get64(fake_os *f, uint64_t addr)
{
    return *word(f, addr) | (uint64_t)*word(f, addr + 4) << 32;
}

void *fake_os_pa_to_va(fake_os *f, uint64_t pa, size_t bytes)
{
    for (unsigned i = 0; i < f->nblocks; i++) {
        uint64_t base = f->blocks[i].pa;

        if (pa >= base && pa - base <= f->blocks[i].bytes && bytes <= f->blocks[i].bytes - (pa - base))
            return (uint8_t *)f->blocks[i].va + (pa - base);
    }
    return NULL;
}

const struct fake_os_write *fake_os_writes(fake_os *f, size_t *n)
{
    *n = f->nwrites;
    return f->writes;
}

const struct fake_os_write *fake_os_last_write(fake_os *f)
{
    return f->nwrites ? &f->writes[f->nwrites - 1] : NULL;
}

static uint32_t rd32(agx_os *os, uint64_t addr)
{
    fake_os *f = (fake_os *)os;

    if (f->on_read)
        f->on_read(f, addr);
    return fake_os_get32(f, addr);
}

static void wr32(agx_os *os, uint64_t addr, uint32_t v)
{
    fake_os *f = (fake_os *)os;

    if (f->on_write)
        f->on_write(f, addr);
    fake_os_set32(f, addr, v);
    record(f, addr, v, 32);
}

static uint64_t rd64(agx_os *os, uint64_t addr)
{
    fake_os *f = (fake_os *)os;

    if (f->on_read)
        f->on_read(f, addr);
    return fake_os_get64(f, addr);
}

static void wr64(agx_os *os, uint64_t addr, uint64_t v)
{
    fake_os *f = (fake_os *)os;

    if (f->tx_guard[0] && (addr == f->tx_guard[0] || addr == f->tx_guard[1])) {
        if (!f->tx_held)
            f->unguarded_writes++;
        if (f->slow_guard_write && addr == f->tx_guard[0])
            usleep(20);
    }

    if (f->on_write)
        f->on_write(f, addr);
    fake_os_set64(f, addr, v);
    record(f, addr, v, 64);
}

static void *alloc_coherent(agx_os *os, size_t bytes, size_t align, uint64_t *out_pa)
{
    fake_os *f = (fake_os *)os;
    void *va;

    /* aligned_alloc wants the size to be a multiple of the alignment */
    bytes = (bytes + align - 1) / align * align;
    va = aligned_alloc(align, bytes);
    if (!va)
        return NULL;
    memset(va, f->dirty_allocs ? 0xa5 : 0, bytes); /* the agx_os contract says zeroed; dirty_allocs breaks it on purpose */
    f->live_allocs++;
    f->live_bytes += bytes;
    /* low_pa 1: the 42-bit, 16 KiB UAT leaf field; low_pa 2: 41 bits, so the PA also fits a shared-L2 table descriptor (L3 PA & 0x1fffffff000,
     * agx_uat_shl2_table_desc, plan AU4-4) */
    if (f->low_pa)
        *out_pa = (uint64_t)(uintptr_t)va & (f->low_pa == 2 ? 0x1ffffffc000ULL : 0x3ffffffc000ULL);
    else
        *out_pa = (uint64_t)(uintptr_t)va | FAKE_OS_PA_TAG;
    if (f->nblocks == FAKE_OS_MAX_BLOCKS) {
        fprintf(stderr, "fake_os: more than %d live coherent blocks\n", FAKE_OS_MAX_BLOCKS);
        exit(2);
    }
    f->blocks[f->nblocks].va = va;
    f->blocks[f->nblocks].pa = *out_pa;
    f->blocks[f->nblocks].bytes = bytes;
    f->blocks[f->nblocks].kept = 0;
    f->nblocks++;
    return va;
}

static void free_coherent(agx_os *os, void *va, size_t bytes)
{
    fake_os *f = (fake_os *)os;

    if (va)
        f->live_allocs--;
    for (unsigned i = 0; va && i < f->nblocks; i++)
        if (f->blocks[i].va == va) {
            f->live_bytes -= f->blocks[i].bytes;
            f->blocks[i] = f->blocks[--f->nblocks];
            break;
        }
    free(va);
}

static void *alloc_pool(agx_os *os, size_t bytes)
{
    fake_os *f = (fake_os *)os;

    f->pool_allocs++;
    return calloc(1, bytes ? bytes : 1);
}

static void free_pool(agx_os *os, void *va, size_t bytes)
{
    fake_os *f = (fake_os *)os;

    (void)bytes;
    if (va)
        f->pool_frees++;
    free(va);
}

static void keep_coherent(agx_os *os, void *va, size_t bytes)
{
    fake_os *f = (fake_os *)os;

    (void)bytes;
    f->keep_calls++;
    for (unsigned i = 0; va && i < f->nblocks; i++)
        if (f->blocks[i].va == va)
            f->blocks[i].kept = 1;
}

unsigned fake_os_free_unkept(fake_os *f)
{
    unsigned freed = 0;

    for (unsigned i = 0; i < f->nblocks;) {
        if (f->blocks[i].kept) {
            i++;
            continue;
        }
        free(f->blocks[i].va);
        f->live_bytes -= f->blocks[i].bytes;
        f->blocks[i] = f->blocks[--f->nblocks];
        f->live_allocs--;
        freed++;
    }
    return freed;
}

static size_t pool_headroom(agx_os *os)
{
    const fake_os *f = (const fake_os *)os;

    return f->pool_room_on ? f->pool_room : (size_t)-1;
}

static void dcache_clean(agx_os *os, const void *va, size_t bytes)
{
    fake_os *f = (fake_os *)os;

    f->cleans++;
    if (f->on_clean)
        f->on_clean(f, va, bytes);
}

/* S1 hooks: map_phys hands out the host memory of a live fake block (a scripted firmware's view), NULL for any other PA; the counter is a fixed
 * 0 at 24 MHz (what the EL2 host sees on x86); a TLBI and an invalidate only count; nothing here ever faults. */
static void *map_phys(agx_os *os, uint64_t pa, size_t bytes)
{
    fake_os *f = (fake_os *)os;

    f->map_phys_calls++;
    return fake_os_pa_to_va(f, pa, bytes);
}

static void unmap_phys(agx_os *os, void *va, size_t bytes)
{
    fake_os *f = (fake_os *)os;

    (void)va;
    (void)bytes;
    f->unmap_phys_calls++;
}

static void dcache_inval(agx_os *os, const void *va, size_t bytes)
{
    fake_os *f = (fake_os *)os;

    (void)va;
    (void)bytes;
    f->invals++;
}

static uint64_t now_ticks(agx_os *os) { fake_os *f = (fake_os *)os; return f->clock_on ? f->clock_ticks : 0; }
static uint64_t tick_hz(agx_os *os) { (void)os; return 24000000ull; }

static void tlbi_asid(agx_os *os, uint64_t operand)
{
    fake_os *f = (fake_os *)os;

    f->tlbis++;
    f->last_tlbi = operand;
}

static _Bool faulted(agx_os *os) { (void)os; return 0; }

static void udelay(agx_os *os, uint32_t us)
{
    fake_os *f = (fake_os *)os;

    f->udelays++;
    f->udelay_us += us;
    if (f->clock_on)
        f->clock_ticks += (uint64_t)us * 24u;
    if (f->tx_held)
        f->udelays_under_tx_lock++;
    if (f->on_udelay)
        f->on_udelay(f);
}

static uint32_t wake_wait(agx_os *os, uint32_t us)
{
    fake_os *f = (fake_os *)os;

    f->wake_waits++;
    f->wake_wait_us += us;
    if (f->on_udelay)
        f->on_udelay(f); /* the device runs while the waiter sleeps */
    if (f->on_wake)
        f->on_wake(f);
    if (f->wake_pending) {
        f->wake_pending = 0;
        f->wake_hits++;
        f->clock_ticks += 50u * 24u;
        return 1;
    }
    f->clock_ticks += (uint64_t)us * 24u;
    return 0;
}

static void wake_signal(agx_os *os)
{
    fake_os *f = (fake_os *)os;

    f->wake_signals++;
    f->wake_pending = 1;
}

void fake_os_enable_wake(fake_os *f)
{
    f->os.wake_wait = wake_wait;
    f->os.wake_signal = wake_signal;
    f->clock_on = 1;
}

static void tx_lock(agx_os *os)
{
    fake_os *f = (fake_os *)os;

    if (pthread_mutex_lock(&f->tx_mutex) == EDEADLK) {
        f->tx_nested++;
        f->tx_nest_skip++;
        return;
    }
    f->tx_held++;
    f->tx_locks++;
}

static void tx_unlock(agx_os *os)
{
    fake_os *f = (fake_os *)os;

    if (f->tx_nest_skip) {
        f->tx_nest_skip--;
        return;
    }
    f->tx_held--;
    f->tx_unlocks++;
    pthread_mutex_unlock(&f->tx_mutex);
}

static _Bool sync_isr(agx_os *os, void (*fn)(void *ctx), void *ctx)
{
    fake_os *f = (fake_os *)os;

    f->syncs++;
    f->last_sync_fn = fn;
    if (f->on_sync)
        f->on_sync(f, f->syncs);
    if (f->sync_refuse) { /* the lock cannot be taken: fn is skipped, as agx_wddm_sync_isr does after the hand-off */
        f->sync_refused++;
        return 0;
    }
    f->in_sync++;
    fn(ctx);
    f->in_sync--;
    return 1;
}

static void queue_dpc(agx_os *os)
{
    fake_os *f = (fake_os *)os;

    f->queued_dpcs++;
    if (!f->in_sync)
        f->queued_dpcs_outside_sync++;
}

static void log_stderr(agx_os *os, const char *fmt, ...)
{
    fake_os *f = (fake_os *)os;
    va_list ap, ap2;

    va_start(ap, fmt);
    va_copy(ap2, ap);
    vsnprintf(f->last_log, sizeof f->last_log, fmt, ap2); /* the newest message, for a test that checks what a stop says */
    if (f->nlog < 64)
        snprintf(f->log_hist[f->nlog], sizeof f->log_hist[0], "%s", f->last_log);
    f->nlog++;
    va_end(ap2);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static void init_tx_mutex(fake_os *f)
{
    pthread_mutexattr_t a;

    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_ERRORCHECK);
    pthread_mutex_init(&f->tx_mutex, &a);
    pthread_mutexattr_destroy(&a);
}

void fake_os_init(fake_os *f)
{
    memset(f, 0, sizeof *f);
    init_tx_mutex(f);
    f->os = (agx_os){
        .rd32 = rd32,
        .wr32 = wr32,
        .rd64 = rd64,
        .wr64 = wr64,
        .alloc_coherent = alloc_coherent,
        .free_coherent = free_coherent,
        .dcache_clean = dcache_clean,
        .udelay = udelay,
        .sync_isr = sync_isr,
        .queue_dpc = queue_dpc,
        .tx_lock = tx_lock,
        .tx_unlock = tx_unlock,
        .log = log_stderr,
        .keep_coherent = keep_coherent,
        .map_phys = map_phys,
        .unmap_phys = unmap_phys,
        .dcache_inval = dcache_inval,
        .now_ticks = now_ticks,
        .tick_hz = tick_hz,
        .tlbi_asid = tlbi_asid,
        .faulted = faulted,
        .alloc_pool = alloc_pool,
        .pool_headroom = pool_headroom,
        .free_pool = free_pool,
    };
}

void fake_os_reset(fake_os *f)
{
    agx_os os = f->os;

    memset(f, 0, sizeof *f);
    f->os = os;
    init_tx_mutex(f);
}
