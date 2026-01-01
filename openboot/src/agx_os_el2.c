/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See agx_os_el2.h. */
#include "agx_os_el2.h"
#include <string.h>

#define EL2_PAGE 0x4000u
#define LINE_MAX 512u

static struct agx_os_el2 *self(agx_os *os)
{
    return (struct agx_os_el2 *)os;
}

static void latch(struct agx_os_el2 *o, uint64_t pa, _Bool wr, int rc)
{
    if (o->fault)
        return;
    o->fault = 1;
    o->fault_wr = wr;
    o->fault_pa = pa;
    o->fault_rc = rc;
}

static uint64_t rd(agx_os *os, uint64_t addr, uint32_t width)
{
    struct agx_os_el2 *o = self(os);
    uint64_t v = 0;
    int rc;

    if (o->fault)
        return 0;
    rc = o->io->rd(o->io->ctx, addr, width, &v);
    if (rc) {
        latch(o, addr, 0, rc);
        return 0;
    }
    return v;
}

static void wr(agx_os *os, uint64_t addr, uint32_t width, uint64_t v)
{
    struct agx_os_el2 *o = self(os);
    int rc;

    if (o->fault)
        return;
    rc = o->io->wr(o->io->ctx, addr, width, v);
    if (rc)
        latch(o, addr, 1, rc);
}

static uint32_t el2_rd32(agx_os *os, uint64_t addr) { return (uint32_t)rd(os, addr, 4); }
static uint64_t el2_rd64(agx_os *os, uint64_t addr) { return rd(os, addr, 8); }
static void el2_wr32(agx_os *os, uint64_t addr, uint32_t v) { wr(os, addr, 4, v); }
static void el2_wr64(agx_os *os, uint64_t addr, uint64_t v) { wr(os, addr, 8, v); }

static void *el2_alloc(agx_os *os, size_t bytes, size_t align, uint64_t *out_pa)
{
    struct agx_os_el2 *o = self(os);
    size_t at;

    if (out_pa)
        *out_pa = 0;
    if (bytes == 0 || align == 0 || (align & (align - 1)) != 0 || align > EL2_PAGE * 64u)
        return NULL;
    at = (o->pool_used + align - 1) & ~(align - 1);
    if (at > o->pool_bytes || bytes > o->pool_bytes - at)
        return NULL;
    memset(o->pool + at, 0, bytes);
    o->pool_used = at + bytes;
    if (o->pool_used > o->pool_high)
        o->pool_high = o->pool_used;
    o->allocs++;
    if (out_pa)
        *out_pa = o->pool_pa + at;
    return o->pool + at;
}

static void el2_free(agx_os *os, void *va, size_t bytes)
{
    struct agx_os_el2 *o = self(os);
    uint8_t *p = va;

    if (p == NULL)
        return;
    if (p >= o->pool && (size_t)(p - o->pool) + bytes == o->pool_used)
        o->pool_used = (size_t)(p - o->pool); /* the newest block: its space is free again */
    else
        o->leaked_frees++;
}

size_t agx_os_el2_pool_mark(const struct agx_os_el2 *o) { return o->pool_used; }

int agx_os_el2_pool_rewind(struct agx_os_el2 *o, size_t mark)
{
    if (mark > o->pool_used)
        return -1;
    o->pool_used = mark; /* everything allocated after the mark is free again (the allocator is a bump pointer; alloc zeroes what it hands out) */
    return 0;
}

static void el2_clean(agx_os *os, const void *va, size_t bytes)
{
    (void)os;
    (void)va;
    (void)bytes;
#if defined(__aarch64__) && !defined(AGX_HOST_TEST)
    /* Round 2 (GPU recovery): the firmware's uncached view of the 0xe730 region never saw the host's state-2 acknowledgement while it sat dirty in the AP cache.
     * Clean and invalidate every line of the span to the point of coherency. */
    for (uintptr_t a = (uintptr_t)va & ~(uintptr_t)63; a < (uintptr_t)va + bytes; a += 64)
        __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

/* S1: the counter and the CPU TLBI by ASID, bodies moved from agx_fwboot.c (cnt_now, cnt_freq, cpu_tlbi_asid). Host tests (x86) see 0 ticks and 24 MHz. */
#ifdef AGX_HOST_TEST
uint64_t (*agx_test_cnt_hook)(void); /* host tests only: a scripted counter (NULL = the host counter is 0, as always). Merge of a feature branch (08876c5b): was in agx_fwboot.c cnt_now */
#endif
uint64_t agx_os_el2_cnt_now(void)
{
    uint64_t v;

#if defined(__aarch64__)
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(v));
#else /* x86 host tests */
#ifdef AGX_HOST_TEST
    v = agx_test_cnt_hook ? agx_test_cnt_hook() : 0;
#else
    v = 0;
#endif
#endif
    return v;
}

uint64_t agx_os_el2_cnt_freq(void)
{
    uint64_t v;

#if defined(__aarch64__)
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
#else /* x86 host tests */
    v = 0;
#endif
    return v ? v : 24000000ull;
}

static uint64_t el2_now_ticks(agx_os *os)
{
    (void)os;
    return agx_os_el2_cnt_now();
}

static uint64_t el2_tick_hz(agx_os *os)
{
    (void)os;
    return agx_os_el2_cnt_freq();
}

static void el2_tlbi_asid(agx_os *os, uint64_t operand)
{
    (void)os;
#if defined(__aarch64__) && !defined(AGX_HOST_TEST)
    __asm__ volatile("dsb ishst\n\tsys #0, c8, c1, #2, %0\n\tdsb ish\n\tisb" : : "r"(operand) : "memory");
#else
    (void)operand;
#endif
}

static _Bool el2_faulted(agx_os *os) { return self(os)->fault; }

static void el2_udelay(agx_os *os, uint32_t us)
{
    struct agx_os_el2 *o = self(os);
    uint64_t now = o->io->now_us(o->io->ctx), end = now + us;

    if (o->deadline_us != 0 && now >= o->deadline_us) {
        o->budget_out = 1;
        return;
    }
    while (o->io->now_us(o->io->ctx) < end)
        ;
}

static _Bool el2_sync_isr(agx_os *os, void (*fn)(void *ctx), void *ctx)
{
    (void)os;
    fn(ctx);
    return 1;
}

static void el2_queue_dpc(agx_os *os) { self(os)->dpcs++; }
static void el2_lock(agx_os *os) { (void)os; }

static void el2_log(agx_os *os, const char *fmt, ...)
{
    struct agx_os_el2 *o = self(os);
    char line[LINE_MAX];
    va_list ap;
    int n;
    size_t len;

    if (o->log_mute) {
        o->log_muted++;
        return;
    }
    va_start(ap, fmt);
    n = o->io->vfmt(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    len = (size_t)n < sizeof line ? (size_t)n : sizeof line - 1;
    line[len] = 0;
    if (o->io->line) {
        const uint64_t t0 = o->log_clk ? o->log_clk() : 0;

        o->io->line(o->io->ctx, line);
        if (o->log_clk)
            o->log_ticks += o->log_clk() - t0;
    }
    o->log_lines++;
    if (o->log == NULL || o->log_cap - o->log_len < len + 1) {
        o->log_dropped++;
        return;
    }
    memcpy(o->log + o->log_len, line, len);
    o->log_len += len;
    o->log[o->log_len] = 0;
}

int agx_os_el2_init(struct agx_os_el2 *o, const struct agx_el2_io *io, void *pool, uint64_t pool_pa, size_t pool_bytes, char *log,
                    size_t log_cap)
{
    if (o == NULL || io == NULL || !io->rd || !io->wr || !io->now_us || !io->map_phys || !io->vfmt || pool == NULL ||
        ((uintptr_t)pool & (EL2_PAGE - 1)) != 0 || (pool_pa & (EL2_PAGE - 1)) != 0 || (log != NULL && log_cap == 0))
        return -1;
    memset(o, 0, sizeof *o);
    o->io = io;
    o->pool = pool;
    o->pool_pa = pool_pa;
    o->pool_bytes = pool_bytes;
    o->log = log;
    o->log_cap = log ? log_cap : 0;
    if (log)
        log[0] = 0;
    o->os.rd32 = el2_rd32;
    o->os.wr32 = el2_wr32;
    o->os.rd64 = el2_rd64;
    o->os.wr64 = el2_wr64;
    o->os.alloc_coherent = el2_alloc;
    o->os.free_coherent = el2_free;
    o->os.dcache_clean = el2_clean;
    o->os.udelay = el2_udelay;
    o->os.sync_isr = el2_sync_isr;
    o->os.queue_dpc = el2_queue_dpc;
    o->os.tx_lock = el2_lock;
    o->os.tx_unlock = el2_lock;
    o->os.log = el2_log;
    o->os.keep_coherent = NULL;
    o->os.map_phys = agx_os_el2_map_phys;
    o->os.unmap_phys = agx_os_el2_unmap_phys;
    o->os.dcache_inval = el2_clean; /* dc civac cleans and invalidates: the same routine */
    o->os.now_ticks = el2_now_ticks;
    o->os.tick_hz = el2_tick_hz;
    o->os.tlbi_asid = el2_tlbi_asid;
    o->os.faulted = el2_faulted;
    o->os.alloc_pool = NULL; /* no pool: agx_alloc_scratch falls back to the monitor's bump allocator */
    o->os.free_pool = NULL;
    return 0;
}

void agx_os_el2_pool_reset(struct agx_os_el2 *o)
{
    o->pool_used = 0;
    o->allocs = 0;
    o->leaked_frees = 0;
}

void agx_os_el2_budget(struct agx_os_el2 *o, uint64_t us)
{
    o->deadline_us = us ? o->io->now_us(o->io->ctx) + us : 0;
    o->budget_out = 0;
}

void *agx_os_el2_map_phys(agx_os *os, uint64_t pa, size_t bytes)
{
    struct agx_os_el2 *o = self(os);

    return o->io->map_phys(o->io->ctx, pa, bytes);
}

void agx_os_el2_unmap_phys(agx_os *os, void *va, size_t bytes)
{
    (void)os;
    (void)va;
    (void)bytes;
}

void *agx_os_el2_pool_va(const struct agx_os_el2 *o, uint64_t pa, size_t bytes)
{
    if (pa < o->pool_pa || pa - o->pool_pa > o->pool_used || bytes > o->pool_used - (pa - o->pool_pa))
        return NULL;
    return o->pool + (pa - o->pool_pa);
}
