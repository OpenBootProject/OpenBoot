// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx_os on the Windows kernel. Compiled with the EWDK (README.md), never run against hardware.
 *
 * Register access: READ_REGISTER_ULONG / WRITE_REGISTER_ULONG (+ULONG64) on windows mapped with
 * MmMapIoSpaceEx(PAGE_READWRITE | PAGE_NOCACHE); the core addresses registers by physical address,
 * the window table turns that into a VA.
 * Coherent memory: MmAllocateContiguousNodeMemory, physically contiguous, below 2^42 because the
 * UAT output address is 42 bits ( [PROVEN]).
 * Whether the GFX ASC and the GPU snoop the CPU caches on T6050 is not in the observation, so the memory is
 * allocated cached and dcache_clean really flushes (KeFlushIoBuffers over the block's MDL): correct
 * on both a coherent and a non-coherent SoC, slower on the former. */
#include <ntddk.h>
#include <ntstrsafe.h> /* RtlStringCbVPrintfA: the bounded kernel formatting routine of the log mirror */
#include <stdarg.h> /* va_list is used here; ntddk.h includes stdarg.h only under RUN_WPP */

#include <intrin.h>
#include "agx_os_wdm.h"
#include "agx_wddm_aux.h"
#include "agx_crumb.h"
#include "agx_poolrec.h"
#include "agx_flushspan.h"

/* ntoskrnl export (not in wdm.h): write back and invalidate the data cache lines of [BaseAddress, +Length) by VA. The reserved range has no MDL (no PFN entries), so KeFlushIoBuffers cannot be used on it. */
NTKERNELAPI VOID KeInvalidateRangeAllCaches(_In_ PVOID BaseAddress, _In_ ULONG Length);

/* ZEROFILL: clean a CPU-zeroed block to DRAM (dc civac by VA + DSB, in <= 1 GiB steps): the GPU, the UAT walker and the firmware read these blocks without the CPU's cache. */
static void agx_os_wdm_cmo(void *p, size_t bytes)
{
    PUCHAR q = (PUCHAR)p;

    while (bytes != 0) {
        const ULONG n = bytes > 0x40000000u ? 0x40000000u : (ULONG)bytes;

        KeInvalidateRangeAllCaches(q, n);
        q += n;
        bytes -= n;
    }
    KeMemoryBarrier();
}

/* UAT PTE output address: pa & 0x3ffffffc000, isPhysicalAddressValid rejects pa >= 2^42
 * ( [PROVEN]) */
#define AGX_OS_WDM_HIGHEST_PA ((1ULL << 42) - 1)

/* MmAllocateContiguousNodeMemory(PAGE_READWRITE) is cached memory; the free call must say so */
#define AGX_OS_WDM_CACHE_TYPE MmCached

static struct agx_os_wdm_window *agx_os_wdm_window_of(agx_os_wdm *w, uint64_t addr, size_t width)
{
    for (unsigned i = 0; i < w->nwindows; i++) {
        struct agx_os_wdm_window *win = &w->windows[i];
        if (addr >= win->pa && addr + width <= win->pa + win->len)
            return win;
    }
    InterlockedIncrement(&w->unmapped_access);
    agx_log(&w->os, "no mapped window for PA 0x%llx (width %u)\n", (unsigned long long)addr,
            (unsigned)width);
    return NULL;
}

static uint32_t agx_os_wdm_rd32(agx_os *os, uint64_t addr)
{
    agx_os_wdm *w = (agx_os_wdm *)os;
    struct agx_os_wdm_window *win = agx_os_wdm_window_of(w, addr, 4);
    if (!win)
        return 0xffffffffu;
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)win->va + (addr - win->pa)));
}

static void agx_os_wdm_wr32(agx_os *os, uint64_t addr, uint32_t v)
{
    agx_os_wdm *w = (agx_os_wdm *)os;
    struct agx_os_wdm_window *win = agx_os_wdm_window_of(w, addr, 4);
    if (!win)
        return;
    WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)win->va + (addr - win->pa)), v);
}

static uint64_t agx_os_wdm_rd64(agx_os *os, uint64_t addr)
{
    agx_os_wdm *w = (agx_os_wdm *)os;
    struct agx_os_wdm_window *win = agx_os_wdm_window_of(w, addr, 8);
    if (!win)
        return ~0ull;
    return READ_REGISTER_ULONG64((volatile ULONG64 *)((PUCHAR)win->va + (addr - win->pa)));
}

static void agx_os_wdm_wr64(agx_os *os, uint64_t addr, uint64_t v)
{
    agx_os_wdm *w = (agx_os_wdm *)os;
    struct agx_os_wdm_window *win = agx_os_wdm_window_of(w, addr, 8);
    if (!win)
        return;
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)((PUCHAR)win->va + (addr - win->pa)), v);
}

static struct agx_os_wdm_alloc *agx_os_wdm_alloc_of(agx_os_wdm *w, const void *va)
{
    for (unsigned i = 0; i < w->nallocs; i++) {
        struct agx_os_wdm_alloc *a = &w->allocs[i];
        if (va >= a->va && va < (const void *)((const uint8_t *)a->va + a->bytes))
            return a;
    }
    return NULL;
}

static void agx_os_wdm_release(struct agx_os_wdm_alloc *a)
{
    if (a->mdl)
        IoFreeMdl((PMDL)a->mdl);
    MmFreeContiguousMemorySpecifyCache(a->va_raw, a->bytes_raw, AGX_OS_WDM_CACHE_TYPE);
    RtlZeroMemory(a, sizeof(*a));
}

/* pool-001: take [bytes] at [align] from a freed extent (first fit); the extent's head before the aligned start and its tail stay free. (size_t)-1 = none fits. Under alloc_lock. */
static size_t agx_os_wdm_pool_take_free(agx_os_wdm *w, size_t bytes, size_t align)
{
    for (unsigned i = 0; i < w->pool_nfree; i++) {
        const size_t off = w->pool_free[i].off, len = w->pool_free[i].bytes;
        const size_t at = (off + align - 1) & ~(align - 1);

        if (at < off || at - off > len || bytes > len - (at - off))
            continue;
        {
            const size_t head = at - off, tail = len - head - bytes;

            if (head != 0 && tail != 0 && w->pool_nfree == AGX_OS_WDM_POOL_FREE_N)
                continue; /* no entry for the second piece: try another extent */
            if (head != 0) {
                w->pool_free[i].bytes = head;
                if (tail != 0) {
                    w->pool_free[w->pool_nfree].off = at + bytes;
                    w->pool_free[w->pool_nfree].bytes = tail;
                    w->pool_nfree++;
                }
            } else if (tail != 0) {
                w->pool_free[i].off = at + bytes;
                w->pool_free[i].bytes = tail;
            } else {
                w->pool_free[i] = w->pool_free[--w->pool_nfree];
            }
        }
        w->pool_recycled += bytes;
        return at;
    }
    return (size_t)-1;
}

/* pool-001: a freed pool block: the newest gives its space back to the bump pointer (and any free extent that then ends at the pointer follows it), any other one goes to the free list
 * (merged with a neighbour when it touches one). Under alloc_lock. */
static void agx_os_wdm_pool_put_free(agx_os_wdm *w, size_t off, size_t bytes)
{
    if (off + bytes == w->pool_used) {
        w->pool_used = off;
        for (unsigned again = 1; again;) {
            again = 0;
            for (unsigned i = 0; i < w->pool_nfree; i++)
                if (w->pool_free[i].off + w->pool_free[i].bytes == w->pool_used) {
                    w->pool_used = w->pool_free[i].off;
                    w->pool_free[i] = w->pool_free[--w->pool_nfree];
                    again = 1;
                    break;
                }
        }
        return;
    }
    for (unsigned i = 0; i < w->pool_nfree; i++) {
        if (w->pool_free[i].off + w->pool_free[i].bytes == off) {
            w->pool_free[i].bytes += bytes;
            return;
        }
        if (off + bytes == w->pool_free[i].off) {
            w->pool_free[i].off = off;
            w->pool_free[i].bytes += bytes;
            return;
        }
    }
    if (w->pool_nfree < AGX_OS_WDM_POOL_FREE_N) {
        w->pool_free[w->pool_nfree].off = off;
        w->pool_free[w->pool_nfree].bytes = bytes;
        w->pool_nfree++;
        return;
    }
    w->pool_leaked++; /* the list is full: the space is lost for this instance, as every freed block was before pool-001 */
}

/* Mm gives page alignment only; the UAT wants 16 KiB pages, so over-allocate and round the PA up.
 * Contiguous memory keeps VA and PA offsets equal, so the VA moves by the same amount. kept: the block is never freed (pool overflow). */
static void *agx_os_wdm_mm_alloc(agx_os_wdm *w, size_t bytes, size_t align, uint64_t *out_pa, int kept)
{
    agx_os *os = &w->os;
    PHYSICAL_ADDRESS lowest, highest, boundary;
    struct agx_os_wdm_alloc *a, n;
    KIRQL irql;
    BOOLEAN full;
    size_t slack, raw;
    PVOID p;
    uint64_t pa_raw, pa;

    slack = align > PAGE_SIZE ? align - PAGE_SIZE : 0;
    raw = bytes + slack;
    lowest.QuadPart = 0;
    highest.QuadPart = AGX_OS_WDM_HIGHEST_PA;
    boundary.QuadPart = 0;
    p = MmAllocateContiguousNodeMemory(raw, lowest, highest, boundary, PAGE_READWRITE, MM_ANY_NODE_OK);
    if (!p)
        return NULL;
    RtlZeroMemory(p, raw);
    agx_os_wdm_cmo(p, raw); /* ZEROFILL: fresh Windows pages (last owner's data in DRAM) become zero in DRAM, not only in the cache */

    pa_raw = (uint64_t)MmGetPhysicalAddress(p).QuadPart;
    pa = align ? (pa_raw + align - 1) & ~((uint64_t)align - 1) : pa_raw;

    a = &n;
    a->va_raw = p;
    a->bytes_raw = raw;
    a->va = (PUCHAR)p + (pa - pa_raw);
    a->bytes = bytes;
    a->kept = kept;
    a->mdl = IoAllocateMdl(a->va, (ULONG)bytes, FALSE, FALSE, NULL);
    if (!a->mdl) {
        agx_os_wdm_release(a);
        return NULL;
    }
    MmBuildMdlForNonPagedPool((PMDL)a->mdl);
    /* Mm and the MDL above run unlocked; only the table slot is taken under the lock */
    KeAcquireSpinLock((PKSPIN_LOCK)&w->alloc_lock, &irql);
    full = w->nallocs == AGX_OS_WDM_MAX_ALLOCS;
    if (!full)
        w->allocs[w->nallocs++] = n;
    KeReleaseSpinLock((PKSPIN_LOCK)&w->alloc_lock, irql);
    if (full) {
        agx_log(os, "alloc_coherent: table full (%u blocks)\n", (unsigned)AGX_OS_WDM_MAX_ALLOCS);
        agx_os_wdm_release(&n);
        return NULL;
    }
    *out_pa = pa;
    return n.va;
}

static void *agx_os_wdm_alloc_coherent(agx_os *os, size_t bytes, size_t align, uint64_t *out_pa)
{
    agx_os_wdm *w = (agx_os_wdm *)os;
    KIRQL irql;

    if (bytes == 0 || (align & (align - 1)) != 0)
        return NULL;
    if (w->pool_on) { /* the reserved range: a bump allocator with a free list (pool-001), the monitor's agx_os_el2 model */
        size_t at, pool_bytes = w->persist_bytes - AGX_OS_WDM_POOL_OFF;
        uint8_t *base = (uint8_t *)w->persist_va + AGX_OS_WDM_POOL_OFF;
        BOOLEAN full, ovf = FALSE;
        void *v;

        if (align == 0)
            align = 1;
        KeAcquireSpinLock((PKSPIN_LOCK)&w->alloc_lock, &irql);
        at = agx_os_wdm_pool_take_free(w, bytes, align);
        full = FALSE;
        if (at == (size_t)-1) {
            at = (w->pool_used + align - 1) & ~(align - 1);
            full = at > pool_bytes || bytes > pool_bytes - at;
            /* overflow: a big block that would eat into the reserve of the table pages goes to Mm instead */
            if (w->ovf_on && bytes > AGX_OS_WDM_TABLE_PAGE && (full || pool_bytes - at - bytes < w->ovf_reserve))
                ovf = TRUE;
            else if (!full) {
                w->pool_used = at + bytes;
                if (w->pool_used > w->pool_high)
                    w->pool_high = w->pool_used;
            }
        }
        if (!full && !ovf)
            w->pool_allocs++;
        KeReleaseSpinLock((PKSPIN_LOCK)&w->alloc_lock, irql);
        if (ovf) {
            v = agx_os_wdm_mm_alloc(w, bytes, align, out_pa, 1);
            KeAcquireSpinLock((PKSPIN_LOCK)&w->alloc_lock, &irql);
            if (v != NULL) {
                w->ovf_bytes += bytes;
                w->ovf_blocks++;
            } else {
                w->ovf_fail++;
            }
            KeReleaseSpinLock((PKSPIN_LOCK)&w->alloc_lock, irql);
            if (v == NULL)
                agx_log(os, "alloc_coherent: pool overflow: no %llu contiguous bytes from Mm either (%u overflow blocks, %llu KiB so far)\n", (unsigned long long)bytes, w->ovf_blocks,
                        (unsigned long long)(w->ovf_bytes >> 10));
            return v;
        }
        if (full) {
            if (InterlockedIncrement(&w->pool_full_n) > 64) /* STALL.md: counted (GPUDIAG pool), logged for the first 64 */
                return NULL;
            agx_log(os, "alloc_coherent: the reserved pool is full (%llu bytes asked, used 0x%llx of 0x%llx)\n", (unsigned long long)bytes, (unsigned long long)w->pool_used, (unsigned long long)pool_bytes);
            return NULL;
        }
        RtlZeroMemory(base + at, bytes);
        agx_os_wdm_cmo(base + at, bytes); /* ZEROFILL: a recycled pool block is zero in DRAM before any consumer links it */
        *out_pa = w->persist_pa + AGX_OS_WDM_POOL_OFF + at;
        return base + at;
    }
    return agx_os_wdm_mm_alloc(w, bytes, align, out_pa, 0);
}

static void agx_os_wdm_free_coherent(agx_os *os, void *va, size_t bytes)
{
    agx_os_wdm *w = (agx_os_wdm *)os;
    struct agx_os_wdm_alloc *a, gone = {0};
    BOOLEAN found;
    KIRQL irql;

    if (w->pool_on) {
        const uint8_t *p = va, *base = (const uint8_t *)w->persist_va + AGX_OS_WDM_POOL_OFF;

        if (p == NULL)
            return;
        KeAcquireSpinLock((PKSPIN_LOCK)&w->alloc_lock, &irql);
        if (p >= base && (size_t)(p - base) < w->pool_used && bytes <= w->pool_used - (size_t)(p - base)) {
            agx_os_wdm_pool_put_free(w, (size_t)(p - base), bytes);
            KeReleaseSpinLock((PKSPIN_LOCK)&w->alloc_lock, irql);
            return;
        }
        a = agx_os_wdm_alloc_of(w, va);
        KeReleaseSpinLock((PKSPIN_LOCK)&w->alloc_lock, irql);
        if (a == NULL)
            agx_log(os, "free_coherent: %p is neither in the pool nor an overflow block\n", va);
        return; /* an overflow block is kept for the boot (the firmware may still name it) */
    }
    KeAcquireSpinLock((PKSPIN_LOCK)&w->alloc_lock, &irql);
    a = agx_os_wdm_alloc_of(w, va);
    found = a && a->va == va;
    if (found) {
        gone = *a;
        w->nallocs--;
        *a = w->allocs[w->nallocs];
        RtlZeroMemory(&w->allocs[w->nallocs], sizeof(*a));
    }
    KeReleaseSpinLock((PKSPIN_LOCK)&w->alloc_lock, irql);
    if (!found) {
        agx_log(os, "free_coherent: %p is not a live block\n", va);
        return;
    }
    if (gone.bytes != bytes)
        agx_log(os, "free_coherent: %p freed with %llu bytes, allocated %llu\n", va, (unsigned long long)bytes,
                (unsigned long long)gone.bytes);
    agx_os_wdm_release(&gone);
}

void agx_os_wdm_set_overflow(agx_os_wdm *w, int on, size_t reserve)
{
    KIRQL irql;

    KeAcquireSpinLock((PKSPIN_LOCK)&w->alloc_lock, &irql);
    w->ovf_on = on;
    w->ovf_reserve = reserve;
    KeReleaseSpinLock((PKSPIN_LOCK)&w->alloc_lock, irql);
}

/* agx_os.keep_coherent (A9-L1): mark the block so agx_os_wdm_free_all skips it. The core already forgot the block and never frees it. */
static void agx_os_wdm_keep_coherent(agx_os *os, void *va, size_t bytes)
{
    agx_os_wdm *w = (agx_os_wdm *)os;
    struct agx_os_wdm_alloc *a;
    BOOLEAN found = FALSE;
    KIRQL irql;

    UNREFERENCED_PARAMETER(bytes);
    if (w->pool_on)
        return; /* nothing of the reserved range is ever freed by the glue */
    KeAcquireSpinLock((PKSPIN_LOCK)&w->alloc_lock, &irql);
    a = agx_os_wdm_alloc_of(w, va);
    if (a && a->va == va) {
        a->kept = 1;
        found = TRUE;
    }
    KeReleaseSpinLock((PKSPIN_LOCK)&w->alloc_lock, irql);
    if (!found)
        agx_log(os, "keep_coherent: %p is not a live block\n", va);
}

/* KeFlushIoBuffers works on an MDL, so the whole block that contains the range is flushed: coarser than asked, never less. With FlushExact 1 (BYSTANDER) an MDL block gets the
 * pool's treatment instead: the asked range clipped to the block, by VA (dc civac for CLEAN and for INVAL alike, as the persist_va path above always did).
 * AGX_OS_WDM_FLUSH_CLEAN = write back (ReadOperation = FALSE: the CPU wrote, the device will read); AGX_OS_WDM_FLUSH_INVAL = drop the CPU's copy (ReadOperation = TRUE: the
 * device wrote, the CPU will read). Both together, clean first, are the monitor's `dc civac`. */
#define AGX_OS_WDM_FLUSH_CLEAN 1u
#define AGX_OS_WDM_FLUSH_INVAL 2u

static void agx_os_wdm_flush(agx_os *os, const void *va, size_t bytes, unsigned what)
{
    agx_os_wdm *w = (agx_os_wdm *)os;
    struct agx_os_wdm_alloc *a;
    void *mdl = NULL;
    const void *blk_va = NULL;
    size_t blk_bytes = 0;
    KIRQL irql;

    if (w->persist_va != NULL && (const uint8_t *)va >= (const uint8_t *)w->persist_va && (const uint8_t *)va < (const uint8_t *)w->persist_va + w->persist_bytes) {
        const size_t room = (size_t)((const uint8_t *)w->persist_va + w->persist_bytes - (const uint8_t *)va);

        KeInvalidateRangeAllCaches((PVOID)va, (ULONG)(bytes < room ? bytes : room)); /* clean + invalidate by VA (dc civac): the same as the monitor's dcache_clean */
        KeMemoryBarrier();
        return;
    }
    KeAcquireSpinLock((PKSPIN_LOCK)&w->alloc_lock, &irql);
    a = agx_os_wdm_alloc_of(w, va);
    if (a) {
        mdl = a->mdl;
        blk_va = a->va;
        blk_bytes = a->bytes;
    }
    KeReleaseSpinLock((PKSPIN_LOCK)&w->alloc_lock, irql);
    if (!mdl) {
        agx_log(os, "dcache_%s: %p+%llu is not in a coherent block\n", what == AGX_OS_WDM_FLUSH_INVAL ? "inval" : "clean", va, (unsigned long long)bytes);
        return;
    }
    if (w->flush_exact) { /* BYSTANDER FlushExact: the asked range by VA (clean + invalidate, as the pool's path above), not the whole block through the MDL */
        const void *sv = NULL;
        size_t sb = 0;

        agx_flush_span(blk_va, blk_bytes, va, bytes, 1, &sv, &sb);
        InterlockedIncrement(&w->flush_exact_calls);
        if (sb != 0)
            KeInvalidateRangeAllCaches((PVOID)sv, (ULONG)sb);
        KeMemoryBarrier();
        return;
    }
    InterlockedIncrement(&w->flush_blk_calls);
    InterlockedAdd64(&w->flush_blk_bytes, (LONG64)blk_bytes * (what == (AGX_OS_WDM_FLUSH_CLEAN | AGX_OS_WDM_FLUSH_INVAL) ? 2 : 1));
    if (what & AGX_OS_WDM_FLUSH_CLEAN)
        KeFlushIoBuffers((PMDL)mdl, FALSE, TRUE);
    if (what & AGX_OS_WDM_FLUSH_INVAL)
        KeFlushIoBuffers((PMDL)mdl, TRUE, TRUE);
    KeMemoryBarrier();
}

/* The core's dcache_clean is written for the monitor's `dc civac` (clean AND invalidate): besides "the device will read what the CPU wrote" its callers rely on the call to drop
 * the CPU's copy before they read the same line again (agx_gpu_rec_sync: the e730 handshake words, agx_gpu_regs_ok: the power block, the fwring read pointer, the job output
 * buffers). A clean alone would leave a stale line, so the hook does both, clean first (F5 of the review). */
static void agx_os_wdm_dcache_clean(agx_os *os, const void *va, size_t bytes)
{
    agx_os_wdm_flush(os, va, bytes, AGX_OS_WDM_FLUSH_CLEAN | AGX_OS_WDM_FLUSH_INVAL);
}

/* The device wrote the block (a GPU job's output): drop the CPU's cached copy before it is read (ReadOperation = TRUE). Not part of the core's agx_os. */
void agx_os_wdm_dcache_inval(agx_os *os, const void *va, size_t bytes)
{
    agx_os_wdm_flush(os, va, bytes, AGX_OS_WDM_FLUSH_INVAL);
}

/* S1: the free-running counter and its frequency. KeQueryPerformanceCounter returns the counter and, through its argument, the frequency; on ARM64 it
 * is backed by the generic timer. Timing statistics only (render bench). */
static uint64_t agx_os_wdm_now_ticks(agx_os *os)
{
    UNREFERENCED_PARAMETER(os);
    return (uint64_t)KeQueryPerformanceCounter(NULL).QuadPart;
}

#ifndef ARM64_CNTVCT
#define ARM64_CNTVCT (((3 & 1) << 14) | ((3 & 7) << 11) | ((14 & 15) << 7) | ((0 & 15) << 3) | (2 & 7)) /* CNTVCT_EL0 = S3_3_C14_C0_2, MSVC ARM64_SYSREG encoding */
#endif
/* PERF.md section 10: CNTVCT_EL0 (24 MHz), the timebase of the KSM completion stamps; with EL2's CNTVOFF != 0 the LAT4 line prints the offset */
static uint64_t agx_os_wdm_gtimer(agx_os *os)
{
    UNREFERENCED_PARAMETER(os);
    return (uint64_t)_ReadStatusReg(ARM64_CNTVCT);
}

static uint64_t agx_os_wdm_tick_hz(agx_os *os)
{
    LARGE_INTEGER hz;

    UNREFERENCED_PARAMETER(os);
    (void)KeQueryPerformanceCounter(&hz);
    return (uint64_t)hz.QuadPart;
}

/* KeStallExecutionProcessor is documented for stalls of 50 us or less; longer waits are chunked.
 * Core waits are 10 us polls (Fender gate, mailbox) and mailbox timeouts; if the core grows ms-scale
 * waits at PASSIVE_LEVEL this is the place to switch to KeDelayExecutionThread. */
static void agx_os_wdm_udelay(agx_os *os, uint32_t us)
{
    UNREFERENCED_PARAMETER(os);
    while (us) {
        ULONG step = us > 50 ? 50 : us;
        KeStallExecutionProcessor(step);
        us -= step;
    }
}

/* CompletionMode 1 (COMPLETION-IRQ.md): the waiter sleeps on one auto-reset event that the interrupt DPC sets. PASSIVE_LEVEL only. The timeout is rounded up to the system timer resolution (15.6 ms
 * unless some process raised it): that only matters for a completion that raises no interrupt, which the test plan measures (wake counters, COMPLETION-IRQ.md section 7). */
C_ASSERT(sizeof(KEVENT) <= sizeof(((agx_os_wdm *)0)->wake_ev));

static uint32_t agx_os_wdm_wake_wait(agx_os *os, uint32_t us)
{
    agx_os_wdm *w = (agx_os_wdm *)os;
    LARGE_INTEGER due;

    due.QuadPart = -(LONGLONG)us * 10;
    return KeWaitForSingleObject((PKEVENT)w->wake_ev, Executive, KernelMode, FALSE, &due) == STATUS_SUCCESS ? 1u : 0u;
}

static void agx_os_wdm_wake_signal(agx_os *os)
{
    agx_os_wdm *w = (agx_os_wdm *)os;

    (void)KeSetEvent((PKEVENT)w->wake_ev, IO_NO_INCREMENT, FALSE); /* legal at <= DISPATCH_LEVEL; not at DIRQL: the ISR queues the DPC and the DPC calls this */
}

/* The H2-INIT6 P-LOG mirror formatting: the core's agx_log formats use %ll (host-test vsnprintf idiom), which
 * the kernel routine RtlStringCbVPrintfA does not take; "%ll" becomes "%I64" in a bounded copy of the format
 * string ("%%" escapes are copied verbatim, so "%%ll" stays literal). A format longer than the copy buffer
 * (far longer than any agx_log call site) skips the mirror record for that line; the DbgPrint above already
 * happened and is the authoritative output. */
#define AGX_OS_WDM_MIRROR_FMT_CAP 512u

static NTSTATUS agx_os_wdm_mirror_text(char *dst, size_t dstcap, const char *fmt, va_list ap)
{
    char fmtbuf[AGX_OS_WDM_MIRROR_FMT_CAP];
    size_t fi = 0, fo = 0;

    while (fmt[fi] && fo < sizeof fmtbuf - 5) {
        if (fmt[fi] == '%' && fmt[fi + 1] == '%') {
            fmtbuf[fo++] = '%';
            fmtbuf[fo++] = '%';
            fi += 2;
            continue;
        }
        if (fmt[fi] == '%' && fmt[fi + 1] == 'l' && fmt[fi + 2] == 'l') {
            memcpy(fmtbuf + fo, "%I64", 4);
            fo += 4;
            fi += 3;
            continue;
        }
        fmtbuf[fo++] = fmt[fi++];
    }
    if (fmt[fi])
        return STATUS_INVALID_PARAMETER; /* the format does not fit the copy buffer: no mirror record */
    fmtbuf[fo] = 0;
    return RtlStringCbVPrintfA(dst, dstcap, fmtbuf, ap);
}

static void agx_os_wdm_log(agx_os *os, const char *fmt, ...)
{
    agx_os_wdm *w = (agx_os_wdm *)os;
    va_list ap;
    char text[400]; /* m1b: the full line (the P-LOG record truncates it to 183 bytes itself, the extended log keeps it) */
    size_t len = 0;
    NTSTATUS st;

    va_start(ap, fmt);
    st = agx_os_wdm_mirror_text(text, sizeof text, fmt, ap);
    va_end(ap);
    if (NT_SUCCESS(st) || st == STATUS_BUFFER_OVERFLOW) {
        if (agx_aux_dbg_wanted(text))
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL, "agxkmd: %s", text); /* 026: errors only unless LogLevel 1 */
    } else {
        va_start(ap, fmt);
        vDbgPrintExWithPrefix("agxkmd: ", DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL, fmt, ap);
        va_end(ap);
    }
    if (!NT_SUCCESS(st) && st != STATUS_BUFFER_OVERFLOW)
        return; /* the DbgPrint above is authoritative */
    if (KeGetCurrentIrql() > DISPATCH_LEVEL)
        return; /* DISPLAY.md 8 (048): above DISPATCH_LEVEL (an ISR, a DxgkCbSynchronizeExecution callback) the three spin locks below would lower the IRQL or spin on a lock this CPU already holds; DbgPrintEx only */
    if (!NT_SUCCESS(RtlStringCbLengthA(text, sizeof text, &len)))
        len = 0;
    while (len != 0 && text[len - 1] == '\n')
        len--; /* the extended log adds its own newline */
    agx_xlog_append(text, len);
    if (!(len >= 10 && RtlCompareMemory(text, "agxkmd-pb:", 10) == 10))
        agx_crumb_logline(text, len); /* the persistent ring (005) carries the adapter log too */
    /* the P-LOG mirror: the same line, bounded; "agxkmd-pb:" lines (the paging-buffer log beyond the first few of each type) stay out of the 80-record page */
    if (agx_logbuf_armed(&w->logbuf) && !(len >= 10 && RtlCompareMemory(text, "agxkmd-pb:", 10) == 10)) {
        KIRQL irql;

        KeAcquireSpinLock((PKSPIN_LOCK)&w->log_lock, &irql);
        agx_logbuf_append(&w->logbuf, text, len);
        KeReleaseSpinLock((PKSPIN_LOCK)&w->log_lock, irql);
    }
}

/* 140c: one line at a bugcheck (SystemDisplayEnable, HIGH_LEVEL, every other processor frozen): DbgPrintEx and the P-LOG record WITHOUT log_lock (a processor frozen while it held
 * the lock would deadlock this one; at worst its half-written record is overwritten). `hwprobe agxlog` reads the page after the death. */
void agx_os_wdm_log_panic(agx_os *os, const char *text)
{
    agx_os_wdm *w = (agx_os_wdm *)os;
    size_t len = 0;

    if (w == NULL || text == NULL || !NT_SUCCESS(RtlStringCbLengthA(text, 400, &len)))
        return;
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL, "%s\n", text);
    if (agx_logbuf_armed(&w->logbuf))
        (void)agx_logbuf_append(&w->logbuf, text, len);
}

/* The inbox-writer lock (agx_os.tx_lock). KeAcquireSpinLock raises PASSIVE_LEVEL callers to DISPATCH_LEVEL and is legal from
 * DISPATCH_LEVEL (the DPC, DxgkDdiSubmitCommand), so one lock serves both. The core holds it for a few register accesses
 * and never across a wait, a log or a DxgkCbSynchronizeExecution, and never takes it at DIRQL. */
static void agx_os_wdm_tx_lock(agx_os *os)
{
    agx_os_wdm *w = (agx_os_wdm *)os;
    KIRQL irql;

    KeAcquireSpinLock((PKSPIN_LOCK)&w->tx_lock, &irql);
    w->tx_irql = irql;
}

static void agx_os_wdm_tx_unlock(agx_os *os)
{
    agx_os_wdm *w = (agx_os_wdm *)os;

    KeReleaseSpinLock((PKSPIN_LOCK)&w->tx_lock, (KIRQL)w->tx_irql);
}

/* agx_os.alloc_pool / free_pool (F9 of review 2): non-paged pool, zeroed (ExAllocatePool2), for the per-submission copy of the UMD blob. The tag is the glue's ('Kagx' reversed as in agx_wddm.c). */
#define AGX_OS_WDM_POOL_TAG 'xgaK'

static void *agx_os_wdm_alloc_pool(agx_os *os, size_t bytes)
{
    UNREFERENCED_PARAMETER(os);
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes, AGX_OS_WDM_POOL_TAG);
}

static void agx_os_wdm_free_pool(agx_os *os, void *va, size_t bytes)
{
    UNREFERENCED_PARAMETER(os);
    UNREFERENCED_PARAMETER(bytes);
    if (va != NULL)
        ExFreePoolWithTag(va, AGX_OS_WDM_POOL_TAG);
}

/* The CPU TLB invalidate by ASID of a user GPU context (TLB.md). The GPU's UAT is a DVM participant: a broadcast `tlbi aside1os` with ctx << 48 drops the context's
 * translations in the GPU too [hw #49, #50: gate 7b at raw EL2, HCR_EL2.{E2H,TGE} = {1,1}, i.e. the EL2&0 regime]. macOS does the same through the SPTM (VA-range forms, dsb oshst before,
 * dsb osh(nxs) after: agx_uat.h agx_uat_tlbi_encode). TlbiMode (registry, agx_wddm_aux.h):
 *   1 = EL1 only: REFUSED since SECFIX1 F4 (the EL1 form does not reach the GPU, TLB.md section 6): the mode in effect is 0, os.tlbi_asid stays NULL, the glue fails closed.
 *   2 = EL2 (default): the OpenBoot monitor runs the instruction for us in the proven regime (HVC AGX_EL2_GPU_TLBI_FID, op 1, x2 = ctx; el2_guest.c guest_gpu_tlbi). A monitor without the call answers
 *       NOT_SUPPORTED at the probe: no hook (fail closed, logged at StartDevice), NOT a fall back to the EL1 form.
 *   3 = both (EL1 first as an extra step, then the HVC): the discriminator setting of TLB.md section 6; only the HVC counts as done.
 * Barriers: dsb oshst before (the page-table stores reach the walker of an outer-shareable observer), dsb osh after (completion of an OS-scope TLBI needs an OS-scope DSB; the ish pair of the
 * first version only guaranteed it inside the inner-shareable domain), isb. */
#define AGX_ARM64_TLBI_ASIDE1OS 0x40a
static void agx_os_wdm_tlbi_el1(uint64_t operand)
{
    __dsb(_ARM64_BARRIER_OSHST);
    __sys(AGX_ARM64_TLBI_ASIDE1OS, (__int64)operand);
    __dsb(_ARM64_BARRIER_OSH);
    __isb(_ARM64_BARRIER_SY);
}

#ifdef AGX_HVC_ASM
void AgxHvcRegs(ULONG64 Regs[4]); /* agx_hvc_msvc.asm */
#endif

/* x0 back from the monitor, or (uint64_t)-1 = NOT_SUPPORTED (also when this binary was built without the HVC routine) */
static uint64_t agx_os_wdm_gpu_tlbi_hvc(uint64_t op, uint64_t asid)
{
#ifdef AGX_HVC_ASM
    ULONG64 r[4] = {AGX_EL2_GPU_TLBI_FID, op, asid, 0};

    __dsb(_ARM64_BARRIER_OSHST); /* the monitor runs dsb oshst itself; this one orders our table stores before the trap on any implementation */
    AgxHvcRegs(r);
    return r[0];
#else
    UNREFERENCED_PARAMETER(op);
    UNREFERENCED_PARAMETER(asid);
    return (uint64_t)-1;
#endif
}

/* R29(b): the GPU-busy hint, one HVC (core/agx_gbh.h). No barrier needed: it carries no memory the monitor reads. */
uint64_t agx_os_wdm_gpu_busy_hvc(uint64_t op)
{
#ifdef AGX_HVC_ASM
    ULONG64 r[4] = {0xC6000008u /* AGX_EL2_GPU_BUSY_FID, core/agx_gbh.h */, op, 0, 0};

    AgxHvcRegs(r);
    return r[0];
#else
    UNREFERENCED_PARAMETER(op);
    return (uint64_t)-1;
#endif
}

static void agx_os_wdm_tlbi_asid_hook(agx_os *os, uint64_t operand)
{
    agx_os_wdm *w = (agx_os_wdm *)os;

    /* SECFIX1 F4: the EL1 form (mode 3) is an extra step only; it never counts as done (TLB.md section 6: it does not reach the GPU). Only the monitor's answer 0 does. */
    if (w->tlbi_eff == 3) {
        agx_os_wdm_tlbi_el1(operand);
        InterlockedIncrement(&w->tlbi_n_el1);
    }
    if (agx_os_wdm_gpu_tlbi_hvc(AGX_EL2_GPU_TLBI_OP_ASID, operand >> 48) == 0) {
        InterlockedIncrement(&w->tlbi_n_el2);
    } else { /* the probe passed, so the monitor refused the argument (an ASID above 63) or the call failed: fail closed, the callers see os.tlbi_failed */
        InterlockedIncrement(&w->tlbi_n_fail);
        w->os.tlbi_failed = 1;
        agx_log(os, "agxkmd: GPU TLB invalidate by the monitor FAILED (operand 0x%llx): fail closed, the translations may be live\n", (unsigned long long)operand);
    }
}

/* SECFIX1 F4: fail closed. The hook exists only when the monitor's HVC answered the probe. A monitor without it (or TlbiMode 0 / 1) leaves os.tlbi_asid NULL: the park refuses (the ORPHAN path) and the
 * glue marks the GPU LOST at the first unmap that needs the invalidate. Returns the mode in effect: 0 = none (no usable invalidate), 2 / 3 = the monitor's HVC (3 adds the EL1 form first). */
unsigned agx_os_wdm_set_tlbi_mode(agx_os_wdm *w, unsigned mode)
{
    uint64_t v = 0;

    w->tlbi_mode = mode;
    w->tlbi_eff = 0;
    w->tlbi_hvc_ver = 0;
    w->os.tlbi_failed = 0;
    if (mode >= 2) {
        v = agx_os_wdm_gpu_tlbi_hvc(AGX_EL2_GPU_TLBI_OP_PROBE, 0);
        if (v != 0 && v != (uint64_t)-1 && v < 0x100) { /* the call's version (1); anything else = no such call */
            w->tlbi_hvc_ver = (unsigned)v;
            w->tlbi_eff = mode;
        }
    }
    w->os.tlbi_asid = w->tlbi_eff ? agx_os_wdm_tlbi_asid_hook : NULL;
    return w->tlbi_eff;
}

void agx_os_wdm_init(agx_os_wdm *w)
{
    RtlZeroMemory(w, sizeof(*w));
    KeInitializeSpinLock((PKSPIN_LOCK)&w->alloc_lock);
    KeInitializeSpinLock((PKSPIN_LOCK)&w->tx_lock);
    KeInitializeSpinLock((PKSPIN_LOCK)&w->log_lock);
    KeInitializeEvent((PKEVENT)w->wake_ev, SynchronizationEvent, FALSE);
    w->os.rd32 = agx_os_wdm_rd32;
    w->os.wr32 = agx_os_wdm_wr32;
    w->os.rd64 = agx_os_wdm_rd64;
    w->os.wr64 = agx_os_wdm_wr64;
    w->os.alloc_coherent = agx_os_wdm_alloc_coherent;
    w->os.free_coherent = agx_os_wdm_free_coherent;
    w->os.keep_coherent = agx_os_wdm_keep_coherent;
    w->os.dcache_clean = agx_os_wdm_dcache_clean;
    w->os.udelay = agx_os_wdm_udelay;
    w->os.wake_wait = agx_os_wdm_wake_wait;
    w->os.wake_signal = agx_os_wdm_wake_signal;
    w->os.tx_lock = agx_os_wdm_tx_lock;
    w->os.tx_unlock = agx_os_wdm_tx_unlock;
    w->os.log = agx_os_wdm_log;
    /* S1 hooks */
    w->os.map_phys = agx_os_wdm_map_phys;
    w->os.unmap_phys = agx_os_wdm_unmap_phys;
    w->os.dcache_inval = agx_os_wdm_dcache_inval;
    w->os.now_ticks = agx_os_wdm_now_ticks;
    w->os.tick_hz = agx_os_wdm_tick_hz;
    w->os.gtimer = agx_os_wdm_gtimer;
    w->os.pool_headroom = agx_os_wdm_pool_headroom;
    /* AGX UNRESOLVED(tlbi_asid under Windows): the CPU TLB invalidate by ASID of a user GPU context (#49, #50) is a privileged `sys #0, c8, c1, #2`
     * (tlbi aside1os) that must run at the exception level that owns the guest stage-1 / the ASIDs. Whether a Windows kernel driver may issue it
     * itself or has to ask the EL2 shim under the OpenBoot monitor (gate 7 tails, inference only) is not settled, so the hook stays NULL: a caller
     * that needs it (agx_uat_ctx_install / _remove / _invalidate with AGX_UAT_INV_CPU) is refused by the core (agx_uat_ctx_invalidate returns AGX_EINVAL) instead of getting a silent no-op. */
    w->os.tlbi_asid = NULL; /* TlbiMode 1..3 set it (agx_os_wdm_set_tlbi_mode) from the registry value at StartDevice */
    /* AGX UNRESOLVED(fault guard under Windows): a faulting MMIO access in the kernel is an SError / bugcheck, there is no latch to read, so
     * `faulted` stays NULL (agx_faulted() then says 0). The caller must not touch the GPU window while the GPU may be off (ref section 9.1 item 20). */
    w->os.faulted = NULL;
    w->os.alloc_pool = agx_os_wdm_alloc_pool;
    w->os.free_pool = agx_os_wdm_free_pool;
}

agx_status agx_os_wdm_map(agx_os_wdm *w, uint64_t pa, uint64_t len)
{
    PHYSICAL_ADDRESS base;
    struct agx_os_wdm_window *win;

    if (w->nwindows == AGX_OS_WDM_MAX_WINDOWS)
        return AGX_ENOMEM;
    base.QuadPart = (LONGLONG)pa;
    win = &w->windows[w->nwindows];
    win->va = MmMapIoSpaceEx(base, (SIZE_T)len, PAGE_READWRITE | PAGE_NOCACHE);
    if (!win->va) {
        agx_log(&w->os, "MmMapIoSpaceEx(0x%llx, 0x%llx) failed\n", (unsigned long long)pa,
                (unsigned long long)len);
        return AGX_ENOMEM;
    }
    win->pa = pa;
    win->len = len;
    w->nwindows++;
    return AGX_OK;
}

/* CPU access to iBoot's GPTBAT page for agx_uat_attach (agx_uat.map_phys), to the GFX handoff region for agx_handoff_init /
 * agx_handoff_verify, and (plan AU4-4)
 * to the shared L2 page (gfx-shared-l2-region-base) that bring-up maps as the slot-2 table view. `dcache_clean` only knows coherent blocks,
 * so the mapping is uncached and agx_os_wdm_unmap_phys carries the barrier; on the shared-L2 view the core uses only aligned 64-bit loads,
 * stores and a DSB, never a compare-and-swap or a clean (A8-SWITCH, final-review-4 L-1). The cache attribute and the barrier strength are glue decisions, the observation has
 * none (the kext uses a default descriptor mapping and a DMB); KeMemoryBarrier semantics are [WEB, unaudited].
 * MAPPING-ATTRIBUTE WARNING (a Windows integration fact, not an Apple one): if this PA is RAM that Windows also maps cacheable, an
 * uncached MmMapIoSpaceEx mapping of it is a mismatched-attribute alias (architecturally unpredictable on ARM64), and if Windows may
 * reuse the page, writing the record corrupts it and the GPU's table walk reads a page that is no longer the table. Whether the hand-off
 * memory map reserves this page is NOT checkable from here (the driver is given no memory map; it is OpenBoot's to reserve the PA
 * (0xd0802c & 0x0fffffff) << 14), so the call logs the PA every time: a boot log that shows it lets the maintainer check it against the
 * hand-off map. The shared L2 page and the handoff region are iBoot gfx-* regions that OpenBoot reserves (agx_reserve, regions 0..7 of
 * OPENBOOT_EXT_AGX; gfx-shared-l2 is region 2), so for them the warning is met once that reserve is wired into the image. */
void *agx_os_wdm_map_phys(agx_os *os, uint64_t pa, size_t bytes)
{
    PHYSICAL_ADDRESS base;

    agx_log_hot(os, "map_phys: physical PA 0x%llx, 0x%llx bytes (iBoot's GPTBAT page, the GFX handoff region, or the shared L2 page), mapped uncached; not checked against the "
                "hand-off memory map (must be reserved there, else this is a mismatched-attribute alias of RAM)\n",
            (unsigned long long)pa, (unsigned long long)bytes);
    base.QuadPart = (LONGLONG)pa;
    return MmMapIoSpaceEx(base, (SIZE_T)bytes, PAGE_READWRITE | PAGE_NOCACHE);
}

/* the record stores must be visible before the caller's 0xd08030 write (the kext's DMB) */
void agx_os_wdm_unmap_phys(agx_os *os, void *va, size_t bytes)
{
    (void)os;
    KeMemoryBarrier();
    MmUnmapIoSpace(va, (SIZE_T)bytes);
}

/* Registry read for StartDevice (AgxArmed). Not an agx_os method: the core never reads the registry, the glue passes the value in.
 * Logs through no agx_os (no adapter at hand): the caller logs the result. */
agx_status agx_os_wdm_read_dword(void *pdo, const wchar_t *name, unsigned long *out)
{
    union {
        KEY_VALUE_PARTIAL_INFORMATION info;
        UCHAR raw[FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(ULONG)];
    } buf;
    UNICODE_STRING vn;
    HANDLE key = NULL;
    ULONG got = 0;
    NTSTATUS st;

    if (!out)
        return AGX_EINVAL;
    *out = 0;
    if (!pdo || !name)
        return AGX_EINVAL;
    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    st = IoOpenDeviceRegistryKey((PDEVICE_OBJECT)pdo, PLUGPLAY_REGKEY_DRIVER, KEY_READ, &key);
    if (!NT_SUCCESS(st))
        return AGX_EIO;
    RtlInitUnicodeString(&vn, name);
    RtlZeroMemory(&buf, sizeof(buf));
    st = ZwQueryValueKey(key, &vn, KeyValuePartialInformation, &buf, sizeof(buf), &got);
    ZwClose(key);
    if (st == STATUS_OBJECT_NAME_NOT_FOUND)
        return AGX_OK; /* absent = 0 */
    if (st == STATUS_BUFFER_OVERFLOW || st == STATUS_BUFFER_TOO_SMALL)
        return AGX_EINVAL; /* longer than a DWORD: not a REG_DWORD */
    if (!NT_SUCCESS(st))
        return AGX_EIO;
    if (buf.info.Type != REG_DWORD || buf.info.DataLength != sizeof(ULONG))
        return AGX_EINVAL;
    RtlCopyMemory(out, buf.info.Data, sizeof(ULONG));
    return AGX_OK;
}

void agx_os_wdm_unmap_all(agx_os_wdm *w)
{
    while (w->nwindows) {
        struct agx_os_wdm_window *win = &w->windows[--w->nwindows];
        MmUnmapIoSpace(win->va, (SIZE_T)win->len);
        RtlZeroMemory(win, sizeof(*win));
    }
}

void agx_os_wdm_logbuf_arm(agx_os_wdm *w, void *page, uint64_t pa)
{
    /* agx_logbuf_init releases lb->page last, so an agx_log racing this (a DPC line) either sees the armed
     * whole page or the not-armed state; appends hold log_lock around the struct */
    agx_logbuf_init(&w->logbuf, page, pa);
    KeMemoryBarrier();
}

void agx_os_wdm_logbuf_disarm(agx_os_wdm *w)
{
    KIRQL irql;

    KeAcquireSpinLock((PKSPIN_LOCK)&w->log_lock, &irql);
    w->logbuf.page = NULL;
    w->logbuf.pa = 0;
    KeReleaseSpinLock((PKSPIN_LOCK)&w->log_lock, irql);
}

size_t agx_os_wdm_logbuf_copy(agx_os_wdm *w, void *dst, size_t cap)
{
    KIRQL irql;
    size_t n = 0;

    if (cap < AGX_LOGBUF_PAGE)
        return 0;
    KeAcquireSpinLock((PKSPIN_LOCK)&w->log_lock, &irql);
    if (agx_logbuf_armed(&w->logbuf)) {
        RtlCopyMemory(dst, w->logbuf.page, AGX_LOGBUF_PAGE);
        n = AGX_LOGBUF_PAGE;
    }
    KeReleaseSpinLock((PKSPIN_LOCK)&w->log_lock, irql);
    return n;
}

void agx_os_wdm_free_all(agx_os_wdm *w)
{
    unsigned i = 0, kept = 0;
    KIRQL irql;

    /* H2-INIT6 P-LOG: disarm before any block goes, so a teardown log after this cannot append to a freed page */
    KeAcquireSpinLock((PKSPIN_LOCK)&w->log_lock, &irql);
    w->logbuf.page = NULL;
    w->logbuf.pa = 0;
    KeReleaseSpinLock((PKSPIN_LOCK)&w->log_lock, irql);
    if (w->pool_on)
        return; /* the reserved range survives the driver: nothing to release */
    if (w->nallocs)
        agx_log(&w->os, "%u coherent blocks still live at teardown; releasing\n", w->nallocs);
    while (i < w->nallocs) {
        if (w->allocs[i].kept) { /* A9-L1: the core marked it; a table walker may still follow a descriptor to it */
            kept++;
            i++;
            continue;
        }
        agx_os_wdm_release(&w->allocs[i]);
        w->allocs[i] = w->allocs[--w->nallocs]; /* a kept block moved here is looked at next */
        RtlZeroMemory(&w->allocs[w->nallocs], sizeof(w->allocs[0]));
    }
    if (kept)
        agx_log(&w->os, "%u coherent block(s) kept at teardown (keep_coherent, a table walker may still reach them)\n", kept);
}


/* ---- detach / attach: the reserved range ---- */

void agx_os_wdm_cache_sync(const void *va, size_t bytes)
{
    KeInvalidateRangeAllCaches((PVOID)va, (ULONG)bytes);
    KeMemoryBarrier();
}

agx_status agx_os_wdm_persist_map(agx_os_wdm *w, uint64_t pa, uint64_t bytes)
{
    PHYSICAL_ADDRESS base;

    if (w->persist_va != NULL)
        return AGX_EINVAL;
    if (bytes < AGX_OS_WDM_PERSIST_MIN || (pa & 0x3fffu) != 0 || (bytes & 0x3fffu) != 0 || bytes > 0xf0000000ull)
        return AGX_EINVAL;
    base.QuadPart = (LONGLONG)pa;
    w->persist_va = MmMapIoSpaceEx(base, (SIZE_T)bytes, PAGE_READWRITE); /* no cache flag: write-back cacheable, as the monitor's pool */
    if (w->persist_va == NULL) {
        /* r1: this failed for a range that Windows still lists as RAM. Log what Windows says about the range, then try the other cache types so that the run says which one the memory manager takes. */
        PPHYSICAL_MEMORY_RANGE ranges = MmGetPhysicalMemoryRanges();

        agx_log(&w->os, "agxsys: MmMapIoSpaceEx(0x%llx, 0x%llx, PAGE_READWRITE) failed: the reserved range is not mapped as cached\n", (unsigned long long)pa, (unsigned long long)bytes);
        if (ranges != NULL) {
            unsigned n = 0, hit = 0;
            char line[160];
            size_t len = 0;

            for (PPHYSICAL_MEMORY_RANGE r = ranges; r->BaseAddress.QuadPart != 0 || r->NumberOfBytes.QuadPart != 0; r++) {
                const uint64_t rb = (uint64_t)r->BaseAddress.QuadPart, re = rb + (uint64_t)r->NumberOfBytes.QuadPart;

                n++;
                if (re > pa && rb < pa + bytes)
                    hit++;
                if (re + (1ull << 30) > pa && rb < pa + bytes + (1ull << 30) && len + 40 < sizeof line) {
                    if (NT_SUCCESS(RtlStringCbPrintfA(line + len, sizeof line - len, " [0x%I64x,0x%I64x)", (unsigned long long)rb, (unsigned long long)re))) {
                        size_t l2 = 0;

                        if (NT_SUCCESS(RtlStringCbLengthA(line, sizeof line, &l2)))
                            len = l2;
                    }
                }
            }
            line[len < sizeof line ? len : sizeof line - 1] = 0;
            agx_log(&w->os, "agxsys: Windows physical memory ranges: %u, %u of them overlap the reserved range, the ones within 1 GiB of it:%s\n", n, hit, len ? line : " none");
            ExFreePool(ranges);
        }
        w->persist_va = MmMapIoSpaceEx(base, (SIZE_T)bytes, PAGE_READWRITE | PAGE_WRITECOMBINE);
        agx_log(&w->os, "agxsys: MmMapIoSpaceEx PAGE_READWRITE|PAGE_WRITECOMBINE: %s\n", w->persist_va ? "mapped" : "failed");
        if (w->persist_va == NULL) {
            w->persist_va = MmMapIoSpaceEx(base, (SIZE_T)bytes, PAGE_READWRITE | PAGE_NOCACHE);
            agx_log(&w->os, "agxsys: MmMapIoSpaceEx PAGE_READWRITE|PAGE_NOCACHE: %s\n", w->persist_va ? "mapped" : "failed");
        }
        if (w->persist_va == NULL)
            return AGX_ENOMEM;
    }
    w->persist_pa = pa;
    w->persist_bytes = (size_t)bytes;
    return AGX_OK;
}

size_t agx_os_wdm_pool_free(const agx_os_wdm *w)
{
    size_t total;

    if (!w->pool_on || w->persist_bytes <= AGX_OS_WDM_POOL_OFF)
        return (size_t)-1;
    total = w->persist_bytes - AGX_OS_WDM_POOL_OFF;
    return w->pool_used >= total ? 0 : total - w->pool_used; /* the free list (pool-001) is not counted: its extents are scattered, a big block may not fit any */
}

size_t agx_os_wdm_pool_headroom(agx_os *os)
{
    const size_t f = agx_os_wdm_pool_free((const agx_os_wdm *)os);

    if (f == (size_t)-1)
        return (size_t)-1;
    return f > AGX_OS_WDM_TABLE_RESERVE ? f - AGX_OS_WDM_TABLE_RESERVE : 0;
}

size_t agx_os_wdm_pool_avail(agx_os_wdm *w, unsigned *nfree)
{
    KIRQL irql;
    size_t s = agx_os_wdm_pool_free(w);

    if (nfree != NULL)
        *nfree = 0;
    if (s == (size_t)-1)
        return s;
    KeAcquireSpinLock((PKSPIN_LOCK)&w->alloc_lock, &irql);
    for (unsigned i = 0; i < w->pool_nfree; i++)
        s += w->pool_free[i].bytes;
    if (nfree != NULL)
        *nfree = w->pool_nfree;
    KeReleaseSpinLock((PKSPIN_LOCK)&w->alloc_lock, irql);
    return s;
}

void *agx_os_wdm_persist_desc(agx_os_wdm *w)
{
    return w->persist_va;
}

static void *agx_os_wdm_adopt_coherent(agx_os *os, uint64_t pa, size_t bytes)
{
    agx_os_wdm *w = (agx_os_wdm *)os;
    const uint64_t first = w->persist_pa + AGX_OS_WDM_POOL_OFF;

    if (!w->pool_on || pa < first || pa - first > w->pool_used || bytes > w->pool_used - (size_t)(pa - first))
        return NULL;
    return (uint8_t *)w->persist_va + AGX_OS_WDM_POOL_OFF + (size_t)(pa - first);
}

/* agx_os.adopt_kept (SLOTPARK, P9HANG round 24): a pool-overflow block of an earlier instance of this boot. agx_os_wdm_mm_alloc took it from MmAllocateContiguousNodeMemory (cached,
 * nonpaged system VA) with kept = 1, and in pool mode nothing frees it (free_coherent keeps overflow blocks, free_all returns at once): the allocation and its system mapping outlive the
 * driver image. Its VA comes back from MmGetVirtualForPhysical and is taken only when every page maps back to the same PA (MmIsAddressValid + MmGetPhysicalAddress); the reserved range is
 * adopt_coherent's, never this. The core asks only for slot buffers whose GPU mapping names the PA. AGX UNRESOLVED(adopt-kept-on-hardware): MmGetVirtualForPhysical on the M5's
 * contiguous blocks has not run; a NULL here leaves today's behaviour (the slot is dropped and quarantined). */
static void *agx_os_wdm_adopt_kept(agx_os *os, uint64_t pa, size_t bytes)
{
    agx_os_wdm *w = (agx_os_wdm *)os;
    PHYSICAL_ADDRESS p;
    uint8_t *va;

    if (!w->pool_on || pa == 0 || bytes == 0 || (pa & (PAGE_SIZE - 1)) != 0 || pa + bytes < pa)
        return NULL;
    if (pa < w->persist_pa + w->persist_bytes && pa + bytes > w->persist_pa)
        return NULL;
    p.QuadPart = (LONGLONG)pa;
    va = (uint8_t *)MmGetVirtualForPhysical(p);
    if (va == NULL)
        return NULL;
    for (size_t off = 0; off < bytes; off += PAGE_SIZE)
        if (!MmIsAddressValid(va + off) || (uint64_t)MmGetPhysicalAddress(va + off).QuadPart != pa + off)
            return NULL;
    return va;
}

/* agx_os.adopt_kept_va (SLOTPARK2, P9HANG round 27): a kept pool-overflow block by the CPU address the instance that made it recorded in the slot record. The block is never freed
 * in pool mode, so its system mapping outlives that driver image; the address is taken only when every page is valid and translates to the same PA (MmGetPhysicalAddress walks the
 * page tables, so this holds for any mapping, unlike MmGetVirtualForPhysical, which adopt_kept relies on and which refused every overflow block on the M5, agx-int-173).
 * A block this instance does not know yet is entered in its table with an MDL of its own: dcache_clean / inval work on it, the next stop finds it, nothing ever frees it. */
static void *agx_os_wdm_adopt_kept_va(agx_os *os, uint64_t va64, uint64_t pa, size_t bytes)
{
    agx_os_wdm *w = (agx_os_wdm *)os;
    uint8_t *va = (uint8_t *)(uintptr_t)va64;
    struct agx_os_wdm_alloc n = {0}, *a;
    BOOLEAN full, known;
    KIRQL irql;

    if (!w->pool_on || va == NULL || pa == 0 || bytes == 0 || bytes > MAXULONG || ((va64 | pa) & (PAGE_SIZE - 1)) != 0 || pa + bytes < pa || va64 + bytes < va64)
        return NULL;
    if (pa < w->persist_pa + w->persist_bytes && pa + bytes > w->persist_pa)
        return NULL;
    if (va < (uint8_t *)MmSystemRangeStart)
        return NULL;
    for (size_t off = 0; off < bytes; off += PAGE_SIZE)
        if (!MmIsAddressValid(va + off) || (uint64_t)MmGetPhysicalAddress(va + off).QuadPart != pa + off)
            return NULL;
    KeAcquireSpinLock((PKSPIN_LOCK)&w->alloc_lock, &irql);
    a = agx_os_wdm_alloc_of(w, va);
    known = a != NULL && a->kept && (size_t)(va - (uint8_t *)a->va) <= a->bytes && bytes <= a->bytes - (size_t)(va - (uint8_t *)a->va);
    KeReleaseSpinLock((PKSPIN_LOCK)&w->alloc_lock, irql);
    if (known)
        return va;
    if (a != NULL)
        return NULL; /* overlaps a block of this instance that is not that kept block */
    n.va_raw = va;
    n.bytes_raw = bytes;
    n.va = va;
    n.bytes = bytes;
    n.kept = 1;
    n.mdl = IoAllocateMdl(va, (ULONG)bytes, FALSE, FALSE, NULL);
    if (n.mdl == NULL)
        return NULL;
    MmBuildMdlForNonPagedPool((PMDL)n.mdl);
    KeAcquireSpinLock((PKSPIN_LOCK)&w->alloc_lock, &irql);
    full = w->nallocs == AGX_OS_WDM_MAX_ALLOCS;
    if (!full)
        w->allocs[w->nallocs++] = n;
    KeReleaseSpinLock((PKSPIN_LOCK)&w->alloc_lock, irql);
    if (full) {
        IoFreeMdl((PMDL)n.mdl);
        agx_log(os, "adopt_kept_va: table full (%u blocks): the kept block at pa 0x%llx is not adopted\n", (unsigned)AGX_OS_WDM_MAX_ALLOCS, (unsigned long long)pa);
        return NULL;
    }
    return va;
}

static uint64_t agx_os_wdm_coherent_pa(agx_os *os, const void *va)
{
    agx_os_wdm *w = (agx_os_wdm *)os;
    const uint8_t *p = va, *base;

    if (!w->pool_on)
        return 0;
    base = (const uint8_t *)w->persist_va + AGX_OS_WDM_POOL_OFF;
    if (p < base || (size_t)(p - base) >= w->pool_used)
        return 0;
    return w->persist_pa + AGX_OS_WDM_POOL_OFF + (uint64_t)(p - base);
}

void agx_os_wdm_pool_enable(agx_os_wdm *w, size_t used, size_t high, unsigned allocs, unsigned leaked)
{
    w->pool_used = high > used ? high : used; /* the bump pointer continues above everything the firmware may reference */
    w->pool_high = w->pool_used;
    w->pool_allocs = allocs;
    w->pool_leaked = leaked;
    w->pool_nfree = 0; /* the extents an earlier instance freed come back through agx_os_wdm_pool_seed (STALL.md: the record behind the descriptor), else they stay below the resume point, unused */
    w->pool_seeded = 0;
    w->pool_full_n = 0;
    w->os.adopt_coherent = agx_os_wdm_adopt_coherent;
    w->os.adopt_kept = agx_os_wdm_adopt_kept;
    w->os.adopt_kept_va = agx_os_wdm_adopt_kept_va;
    w->os.coherent_pa = agx_os_wdm_coherent_pa;
    KeMemoryBarrier();
    w->pool_on = 1;
}

unsigned agx_os_wdm_pool_snapshot(agx_os_wdm *w, struct agx_poolrec_ext *out, unsigned cap, size_t *used, size_t *high)
{
    KIRQL irql;
    unsigned n = 0;

    KeAcquireSpinLock((PKSPIN_LOCK)&w->alloc_lock, &irql);
    for (unsigned i = 0; i < w->pool_nfree && n < cap; i++) {
        out[n].off = w->pool_free[i].off;
        out[n].bytes = w->pool_free[i].bytes;
        n++;
    }
    *used = w->pool_used;
    *high = w->pool_high;
    KeReleaseSpinLock((PKSPIN_LOCK)&w->alloc_lock, irql);
    return n;
}

unsigned long long agx_os_wdm_pool_seed(agx_os_wdm *w, const struct agx_poolrec_ext *e, unsigned n)
{
    KIRQL irql;
    unsigned long long got = 0;
    const size_t pool_bytes = w->persist_bytes > AGX_OS_WDM_POOL_OFF ? w->persist_bytes - AGX_OS_WDM_POOL_OFF : 0;

    KeAcquireSpinLock((PKSPIN_LOCK)&w->alloc_lock, &irql);
    for (unsigned i = 0; i < n; i++) {
        const unsigned leaked = w->pool_leaked;

        if (e[i].bytes == 0 || e[i].off + e[i].bytes > w->pool_used || e[i].off + e[i].bytes > pool_bytes)
            continue; /* only below the resume point: nothing above it is anybody's */
        agx_os_wdm_pool_put_free(w, (size_t)e[i].off, (size_t)e[i].bytes);
        if (w->pool_leaked == leaked)
            got += e[i].bytes;
        else
            w->pool_leaked = leaked; /* the list was full: the extent stays unused, as before; not a leak of this instance */
    }
    w->pool_seeded += got;
    KeReleaseSpinLock((PKSPIN_LOCK)&w->alloc_lock, irql);
    return got;
}

void agx_os_wdm_persist_unmap(agx_os_wdm *w)
{
    KIRQL irql;

    if (w->persist_va == NULL)
        return;
    /* Bugcheck 0xD1 in agx_logbuf_append (a failed StartDevice ATTACH, then RemoveDevice logging): the P-LOG page lives in this range (agx_os_wdm_logbuf_arm_persist). The teardown of a firmware-live
     * device skips agx_os_wdm_free_all (the one place that disarmed the log), so the page pointer outlived the mapping. The log is disarmed here, under the lock the appends hold, before the unmap. */
    KeAcquireSpinLock((PKSPIN_LOCK)&w->log_lock, &irql);
    if ((const uint8_t *)w->logbuf.page >= (const uint8_t *)w->persist_va && (const uint8_t *)w->logbuf.page < (const uint8_t *)w->persist_va + w->persist_bytes) {
        w->logbuf.page = NULL;
        w->logbuf.pa = 0;
    }
    w->pool_on = 0;
    KeReleaseSpinLock((PKSPIN_LOCK)&w->log_lock, irql);
    MmUnmapIoSpace(w->persist_va, w->persist_bytes);
    w->persist_va = NULL;
    w->persist_bytes = 0;
}

void agx_os_wdm_logbuf_arm_persist(agx_os_wdm *w, int adopt, const void *early_page)
{
    uint8_t *page = (uint8_t *)w->persist_va + AGX_OS_WDM_LOG_OFF;
    const uint64_t pa = w->persist_pa + AGX_OS_WDM_LOG_OFF;
    struct agx_logbuf nb;
    KIRQL irql;

    agx_os_wdm_cache_sync(page, AGX_LOGBUF_PAGE);
    if (adopt) {
        if (agx_logbuf_adopt(&nb, page, pa))
            (void)agx_logbuf_trim(&nb, "agxsys:", 24); /* the earlier instances' verdict lines, bounded: three cycles must not fill the 80 records with the first one's bring-up */
    } else
        agx_logbuf_init(&nb, page, pa);
    if (early_page != NULL)
        (void)agx_logbuf_copy_records(&nb, early_page);
    nb.keep = w->logbuf.keep;
    nb.keep_prefix = w->logbuf.keep_prefix;
    nb.ring_head = w->logbuf.ring_head; /* 090 */
    KeAcquireSpinLock((PKSPIN_LOCK)&w->log_lock, &irql);
    w->logbuf = nb; /* appends hold log_lock: they see the old or the new page, never half of one */
    KeReleaseSpinLock((PKSPIN_LOCK)&w->log_lock, irql);
    KeMemoryBarrier();
}
