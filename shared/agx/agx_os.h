// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* OS abstraction every core module uses. The core is freestanding C11 and touches hardware and
 * memory only through this vtable, so the same code links under the WDDM miniport (wddm/) and
 * the Linux host tests (openboot-windows-drivers/tests/agxkmd_host/fake_os.c).
 *
 * addr is a CPU physical / MMIO address; the OS layer owns the mapping. */
#ifndef AGX_OS_H
#define AGX_OS_H

#include <stddef.h>
#include <stdint.h>

/* Packed structs: GNU attribute under clang/gcc, pack pragma under MSVC cl (the EWDK build). Use as
 *   AGX_PACKED_BEGIN typedef struct AGX_PACKED name { ... } name; AGX_PACKED_END */
#if defined(_MSC_VER) && !defined(__clang__)
#define AGX_PACKED_BEGIN __pragma(pack(push, 1))
#define AGX_PACKED_END   __pragma(pack(pop))
#define AGX_PACKED
#else
#define AGX_PACKED_BEGIN
#define AGX_PACKED_END
#define AGX_PACKED __attribute__((packed))
#endif

typedef struct agx_os agx_os;

struct agx_os {
    uint32_t (*rd32)(agx_os *os, uint64_t addr);
    void (*wr32)(agx_os *os, uint64_t addr, uint32_t v);
    uint64_t (*rd64)(agx_os *os, uint64_t addr);
    void (*wr64)(agx_os *os, uint64_t addr, uint64_t v);
    /* bytes of zeroed, DMA-coherent memory aligned to align; *out_pa is the device-visible PA */
    void *(*alloc_coherent)(agx_os *os, size_t bytes, size_t align, uint64_t *out_pa);
    void (*free_coherent)(agx_os *os, void *va, size_t bytes);
    void (*dcache_clean)(agx_os *os, const void *va, size_t bytes);
    void (*udelay)(agx_os *os, uint32_t us);
    /* Run fn(ctx) with the interrupt routine excluded: the adapter's interrupt spinlock, on WDDM
     * DxgkCbSynchronizeExecution. Callable at PASSIVE_LEVEL and DISPATCH_LEVEL; fn runs at DIRQL, so it
     * touches registers and plain state only (no log, no allocation, no wait). The ISR itself already runs
     * under that lock and calls nothing here. Returns nonzero when fn ran, 0 when the lock could not be taken and fn was SKIPPED
     * (WDDM: DxgkCbSynchronizeExecution refused after the hand-off, see agx_wddm_sync_isr). A caller that needs fn's effect must
     * check it and must not read ctx as if fn had set it. */
    _Bool (*sync_isr)(agx_os *os, void (*fn)(void *ctx), void *ctx);
    /* Queue the DPC (DxgkCbQueueDpc). From the ISR, from inside a sync_isr callback, and from the DPC or the submit
     * path at DISPATCH_LEVEL: DxgkCbQueueDpc carries no IRQL restriction in dispmprt.h:1874. */
    void (*queue_dpc)(agx_os *os);
    /* The one lock that serialises every writer of the ASC inbox (DPC replies, submit-path kicks, bring-up sends).
     * Callable at PASSIVE_LEVEL and DISPATCH_LEVEL (WDDM: a KSPIN_LOCK, so the holder runs at DISPATCH_LEVEL). Held for
     * a handful of register accesses only: no udelay, log, allocation or sync_isr under it, never taken at DIRQL
     * (the ISR and sync_isr callbacks must not call it), not recursive. */
    void (*tx_lock)(agx_os *os);
    void (*tx_unlock)(agx_os *os);
    /* fmt is printed as is, so it ends with '\n' (the DbgPrint convention) */
    void (*log)(agx_os *os, const char *fmt, ...);
    /* OPTIONAL (may be NULL; A9-L1): the block at va (an alloc_coherent result, bytes long) must never be released by the OS layer's own
     * teardown (WDDM: agx_os_wdm_free_all, which runs before fw_live too), because a table walker may have followed a descriptor to it
     * (agx_uat.c slot2_map, "stored, then overwritten" in the shared L2). The core has already forgotten the block and never calls
     * free_coherent for it. A leak on purpose, per boot: AgxDdiRemoveDevice frees only the adapter pool block, and the contiguous
     * block (MmAllocateContiguousNodeMemory) is never freed while Windows runs (final-review-6 L-3). */
    void (*keep_coherent)(agx_os *os, void *va, size_t bytes);
    /* ---- S1 (driver-night refactor): hooks the EL2 monitor needed outside the vtable. All OPTIONAL (may be NULL); the inline wrappers below are
     * NULL-safe. Appended at the end, so an initializer that names its fields is unchanged. ---- */
    /* CPU pointer for [pa, pa + bytes) of memory the core did not allocate (iBoot's GPTBAT page, the handoff region, the shared L2 page);
     * NULL when it cannot be mapped. unmap_phys releases it and is the visibility point for the stores made through it (the kext's DMB). Same
     * contract as struct agx_bringup.map_phys / unmap_phys, which are folded into these hooks later. */
    void *(*map_phys)(agx_os *os, uint64_t pa, size_t bytes);
    void (*unmap_phys)(agx_os *os, void *va, size_t bytes);
    /* The device (or firmware) wrote [va, va + bytes): drop the CPU's cached copy before the core reads it. At EL2 dcache_clean is `dc civac`
     * (clean + invalidate) and this is the same routine; under WDM dcache_clean is also clean + invalidate (the core's read-back sites rely on it) and this is the
     * invalidate alone, agx_os_wdm_dcache_inval. */
    void (*dcache_inval)(agx_os *os, const void *va, size_t bytes);
    /* A free-running counter (CNTPCT_EL0 at EL2) and its frequency in Hz (never 0 when the hook exists). Used for timing statistics only. */
    uint64_t (*now_ticks)(agx_os *os);
    uint64_t (*tick_hz)(agx_os *os);
    /* The CPU TLB invalidate by ASID of a user GPU context: operand = ctx << 48, the operand of `tlbi aside1os` (#49, #50: the AP's TLB must be
     * invalidated after the SPTM-style install/remove of a user context's TTBAT record; 0xd08030 does nothing useful). Same type as
     * agx_uat_cpu_tlbi_fn, so the hook itself can be passed to agx_uat_ctx_install / _remove / _invalidate. */
    void (*tlbi_asid)(agx_os *os, uint64_t operand);
    /* OPTIONAL (may be NULL; CompletionMode 1, COMPLETION-IRQ.md): sleep the calling thread (PASSIVE_LEVEL only) until wake_signal(os) ran or `us` microseconds passed. Returns 1 when it
     * was signalled, 0 on timeout. The signal is level-latched (an auto-reset event): a signal that arrived before the wait makes the next wait return at once, a spurious return is harmless
     * (the caller re-reads what it waits for). wake_signal runs at <= DISPATCH_LEVEL (the DPC), never at DIRQL. Without the pair the waiter keeps its udelay loop. */
    uint32_t (*wake_wait)(agx_os *os, uint32_t us);
    void (*wake_signal)(agx_os *os);
    /* nonzero once a guarded MMIO access has faulted (EL2 monitor: the latch of agx_os_el2); NULL when there is no guard (a kernel fault is a bugcheck) */
    _Bool (*faulted)(agx_os *os);
    /* OPTIONAL (may be NULL; F9 of review 2): plain CPU-only memory for scratch that no device reads (zeroed): WDDM non-paged pool. The core's per-submission copy of the UMD blob
     * (agx_gpu_submit_render, up to 21 KB) must not come from alloc_coherent, which is contiguous DMA memory (fragmentation and a long hold on every submission). NULL: the
     * wrappers below fall back to alloc_coherent / free_coherent. PASSIVE_LEVEL only, like alloc_coherent. */
    void *(*alloc_pool)(agx_os *os, size_t bytes);
    void (*free_pool)(agx_os *os, void *va, size_t bytes);
    /* OPTIONAL (may be NULL): a free-running microsecond clock; the suspend / resume waits use it to bound a wait in real time (without it they count 10 us polling steps and words). */
    uint64_t (*now_us)(agx_os *os);
    /* OPTIONAL (detach / attach, the task notes): the CPU pointer of a block that an earlier driver instance got from alloc_coherent and that survived its
     * unload (the memory the firmware still references); NULL when [pa, pa + bytes) is not inside that surviving range. The WDDM glue maps the reserved range. */
    void *(*adopt_coherent)(agx_os *os, uint64_t pa, size_t bytes);
    /* OPTIONAL (SLOTPARK, P9HANG round 24): the CPU pointer of a block OUTSIDE the surviving range that an earlier driver instance of this boot got from OS memory and kept for the boot
     * (the WDDM pool overflow: the heap and the big buffers of render slots made once the pool was down to its table reserve); NULL when [pa, pa + bytes) is not such a mapped block.
     * The core takes it only for render-slot buffers whose mapping in context 0 (or the slot's user context) names that very PA. */
    void *(*adopt_kept)(agx_os *os, uint64_t pa, size_t bytes);
    /* OPTIONAL (SLOTPARK2, P9HANG round 27): the same block by the CPU address the instance that made it recorded: va when every page of [va, va + bytes) is mapped and translates to
     * the same page of [pa, pa + bytes), and the range is not the surviving one; NULL otherwise. The OS layer then treats it as its own kept block (cache maintenance works on it).
     * adopt_kept looks the block up from the PA alone, which never worked on the M5 (agx-int-173: every slot with an overflow block was refused at the stop). */
    void *(*adopt_kept_va)(agx_os *os, uint64_t va, uint64_t pa, size_t bytes);
    /* OPTIONAL: the device-visible PA of a CPU pointer that alloc_coherent / adopt_coherent returned; 0 when it is not one. */
    uint64_t (*coherent_pa)(agx_os *os, const void *va);
    /* OPTIONAL (may be NULL; PERF.md section 10): the ARM generic timer CNTVCT_EL0, 24 MHz on the M5, the timebase of the KSM completion stamps (LAT4 domain test) */
    uint64_t (*gtimer)(agx_os *os);
    /* OPTIONAL (POOLLEAK.md): how many bytes a block that is not a UAT table page may still take from the reserved pool without cutting into the reserve the table pages of every process live on;
     * NULL = no fixed pool (no limit). A caller that holds a block for the whole boot (a replay's staging buffer) asks first and refuses instead of starving CreateContext. */
    size_t (*pool_headroom)(agx_os *os);
    /* SECFIX1 F4: set by the tlbi_asid hook when an invalidate it was asked for did NOT reach the GPU (the monitor refused or failed). Callers that need the translations gone treat it as a failure. */
    volatile int tlbi_failed;
};

static inline uint32_t agx_rd32(agx_os *os, uint64_t addr) { return os->rd32(os, addr); }
static inline void agx_wr32(agx_os *os, uint64_t addr, uint32_t v) { os->wr32(os, addr, v); }
static inline uint64_t agx_rd64(agx_os *os, uint64_t addr) { return os->rd64(os, addr); }
static inline void agx_wr64(agx_os *os, uint64_t addr, uint64_t v) { os->wr64(os, addr, v); }
static inline void *agx_alloc_coherent(agx_os *os, size_t bytes, size_t align, uint64_t *out_pa)
{
    return os->alloc_coherent(os, bytes, align, out_pa);
}
static inline void agx_free_coherent(agx_os *os, void *va, size_t bytes) { os->free_coherent(os, va, bytes); }
/* A9-L1: a no-op when the OS layer has no keep_coherent; the core never frees such a block either way */
static inline void agx_keep_coherent(agx_os *os, void *va, size_t bytes)
{
    if (os->keep_coherent)
        os->keep_coherent(os, va, bytes);
}
/* F9: scratch the device never sees. Falls back to coherent memory (16-byte aligned) when the OS layer has no pool hooks (the EL2 monitor). */
static inline void *agx_alloc_scratch(agx_os *os, size_t bytes)
{
    uint64_t pa;

    return os->alloc_pool ? os->alloc_pool(os, bytes) : os->alloc_coherent(os, bytes, 16, &pa);
}
static inline void agx_free_scratch(agx_os *os, void *va, size_t bytes)
{
    if (os->free_pool)
        os->free_pool(os, va, bytes);
    else
        os->free_coherent(os, va, bytes);
}
static inline void agx_dcache_clean(agx_os *os, const void *va, size_t bytes) { os->dcache_clean(os, va, bytes); }
/* S1 wrappers. NULL hook: map_phys -> NULL, unmap_phys / dcache_inval nothing, now_ticks / tick_hz -> 0, tlbi_asid -> 0 (not done), faulted -> 0 */
static inline void *agx_map_phys(agx_os *os, uint64_t pa, size_t bytes) { return os->map_phys ? os->map_phys(os, pa, bytes) : NULL; }
static inline void agx_unmap_phys(agx_os *os, void *va, size_t bytes)
{
    if (os->unmap_phys)
        os->unmap_phys(os, va, bytes);
}
static inline void agx_dcache_inval(agx_os *os, const void *va, size_t bytes)
{
    if (os->dcache_inval)
        os->dcache_inval(os, va, bytes);
}
static inline uint64_t agx_now_ticks(agx_os *os) { return os->now_ticks ? os->now_ticks(os) : 0; }
static inline uint64_t agx_tick_hz(agx_os *os) { return os->tick_hz ? os->tick_hz(os) : 0; }
/* POOLLEAK.md: SIZE_MAX when the OS layer has no fixed pool */
static inline size_t agx_pool_headroom(agx_os *os) { return os->pool_headroom ? os->pool_headroom(os) : (size_t)-1; }
static inline uint64_t agx_gtimer(agx_os *os) { return os->gtimer ? os->gtimer(os) : 0; }
static inline _Bool agx_tlbi_asid(agx_os *os, uint64_t operand)
{
    if (!os->tlbi_asid)
        return 0;
    os->tlbi_asid(os, operand);
    return !os->tlbi_failed;
}
static inline _Bool agx_faulted(agx_os *os) { return os->faulted ? os->faulted(os) : 0; }
static inline void agx_udelay(agx_os *os, uint32_t us) { os->udelay(os, us); }
static inline _Bool agx_can_wake_wait(const agx_os *os) { return os->wake_wait != NULL && os->wake_signal != NULL; }
static inline uint32_t agx_wake_wait(agx_os *os, uint32_t us) { return os->wake_wait ? os->wake_wait(os, us) : 0; }
static inline void agx_wake_signal(agx_os *os)
{
    if (os->wake_signal)
        os->wake_signal(os);
}
static inline _Bool agx_sync_isr(agx_os *os, void (*fn)(void *ctx), void *ctx) { return os->sync_isr(os, fn, ctx); }
static inline void agx_queue_dpc(agx_os *os) { os->queue_dpc(os); }
static inline void agx_tx_lock(agx_os *os) { os->tx_lock(os); }
static inline void agx_tx_unlock(agx_os *os) { os->tx_unlock(os); }
/* a macro: C cannot forward a variadic call through an inline function */
#define agx_log(os, ...) ((os)->log((os), __VA_ARGS__))

/* 090: the sampled log of a hot path (per context, per process, per allocation, per submission, per paging operation): the first AGX_LOG_HOT_FIRST lines of a call site, then every
 * AGX_LOG_HOT_EVERY-th. 088 on hardware: the context unbind line ran about 10 times a second with DWM on the GPU and its DbgPrint over kd stalled the guest. The counter is per call site and
 * not atomic (a lost increment only moves the sample). AGX_LOG_HOT_ALL may be redefined by the host glue (the WDM glue: LogLevel 2 = every line). */
#define AGX_LOG_HOT_FIRST 4u
#define AGX_LOG_HOT_EVERY 256u
#ifndef AGX_LOG_HOT_ALL
#define AGX_LOG_HOT_ALL 0
#endif
static inline _Bool agx_log_hot_pass(unsigned *n)
{
    const unsigned v = ++*n;

    return v <= AGX_LOG_HOT_FIRST || v % AGX_LOG_HOT_EVERY == 0;
}
#define agx_log_hot(os, ...)                                          \
    do {                                                              \
        static unsigned agx_hot_n_;                                   \
        if (AGX_LOG_HOT_ALL || agx_log_hot_pass(&agx_hot_n_))         \
            agx_log((os), __VA_ARGS__);                               \
    } while (0)

#endif
