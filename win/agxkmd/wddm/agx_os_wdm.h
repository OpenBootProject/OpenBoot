// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx_os for the Windows kernel: MMIO through MmMapIoSpaceEx'd windows, DMA memory from
 * MmAllocateContiguousNodeMemory, cache maintenance through KeFlushIoBuffers over a per-block MDL.
 * Compiled with the EWDK, never run against hardware. This header is plain C (kernel objects are void *) so only agx_os_wdm.c and
 * agx_wddm.c include WDK headers. */
#ifndef AGX_OS_WDM_H
#define AGX_OS_WDM_H

#include "agx.h"
#include "agx_logbuf.h"

#define AGX_OS_WDM_MAX_WINDOWS 8
#define AGX_OS_WDM_POOL_FREE_N 256
#define AGX_OS_WDM_TABLE_PAGE 0x4000u /* a UAT table page: never an overflow block */
#define AGX_OS_WDM_MAX_ALLOCS 1024 /* pool-001: 160 -> 1024, the Mm blocks of pool overflow (agx_os_wdm_set_overflow: about 7 per render slot) live here too; headroom: the store mirror adds five KSM buffers and UAT table pages.
                                   * AGX UNRESOLVED(contiguous-alloc): the first-light sequence (S13a) allocates the 32-block UMA ring pool (4 MiB blocks), the range-6 KSM / render buffers and the
                                   * UAT tables, each as one MmAllocateContiguousNodeMemory block; whether 160 entries and that much contiguous memory are enough on a running Windows is not known
                                   * (the EL2 monitor uses one 16 KiB-aligned pool with PA = VA); an allocation failure surfaces as the core's AGX_ENOMEM */

struct agx_os_wdm_window {
    uint64_t pa;
    uint64_t len;
    void *va; /* MmMapIoSpaceEx result */
};

struct agx_os_wdm_alloc {
    void *va_raw;     /* what Mm returned; freed with bytes_raw */
    size_t bytes_raw;
    void *va;         /* aligned start handed to the core */
    size_t bytes;
    void *mdl;        /* PMDL over va..va+bytes for KeFlushIoBuffers */
    int kept;         /* A9-L1: the core called agx_os.keep_coherent: agx_os_wdm_free_all leaves the block (a table walker may follow a descriptor to it) */
};

typedef struct agx_os_wdm {
    agx_os os; /* first, so an agx_os pointer casts back */
    struct agx_os_wdm_window windows[AGX_OS_WDM_MAX_WINDOWS];
    unsigned nwindows;
    volatile long unmapped_access; /* m1d: register accesses that found no mapped window (MmioMode 0 proves its claim with this staying 0) */
    struct agx_os_wdm_alloc allocs[AGX_OS_WDM_MAX_ALLOCS];
    unsigned nallocs;
    uintptr_t alloc_lock; /* KSPIN_LOCK over allocs/nallocs: the DPC (rtkit buffer requests) and PASSIVE callers allocate concurrently */
    uintptr_t tx_lock;    /* KSPIN_LOCK: the agx_os.tx_lock that serialises every writer of the ASC inbox (DPC replies, submit-path kicks, bring-up sends) */
    unsigned char tx_irql; /* the KIRQL KeAcquireSpinLock returned; only the lock holder reads or writes it */
    /* detach / attach: the hypervisor's reserved, physically contiguous range, mapped cached. Layout: +0 the descriptor page, +0x4000 the log page, +0x8000 the bump pool
     * every coherent block comes from while pool_on (nothing the firmware can reach is freed or moves). persist_va NULL = no range: the blocks are Mm contiguous allocations as before. */
    void *persist_va;
    uint64_t persist_pa;
    size_t persist_bytes;
    int pool_on;
    size_t pool_used, pool_high; /* offsets from persist + AGX_OS_WDM_POOL_OFF */
    unsigned pool_allocs, pool_leaked;
    /* pool-001: blocks freed back to the pool (not the newest one) are kept here and handed out again (first fit, the rest of an extent stays); lost at the detach (the next instance resumes above
     * the high-water mark), which costs nothing but the space */
    struct { size_t off, bytes; } pool_free[AGX_OS_WDM_POOL_FREE_N];
    unsigned pool_nfree;
    unsigned long long pool_recycled; /* bytes handed out again from freed blocks, for the log */
    unsigned long long pool_seeded;   /* STALL.md: bytes of an earlier instance's free list taken in at the attach */
    volatile long pool_full_n;        /* STALL.md: alloc_coherent calls refused because the pool is full (each one a UAT table page or a block the overflow did not take) */
    /* pool-001: overflow. With ovf_on a block bigger than one UAT page that would leave less than ovf_reserve of the pool comes from Mm contiguous memory (Windows RAM below the
     * memory-map top, as before the reserved range existed) and is kept for the boot (never freed: the firmware may name it after this driver is gone). Such a block is outside the
     * pool, so a parked slot that holds one is not carried over an in-place replace (agx_desc_capture_rctx says so); the next instance makes the slot again. */
    int ovf_on;
    uint32_t flush_exact;         /* BYSTANDER (registry / runtime knob FlushExact, default 0): 1 = a dcache hook flushes the asked range of an MDL block by VA, not the whole block (core/agx_flushspan.h) */
    volatile long flush_blk_calls, flush_exact_calls; /* BYSTANDER: hook calls that resolved to an MDL block (whole-block flush) / that took the exact path; for the PerfLedger line */
    volatile long long flush_blk_bytes;               /* BYSTANDER: bytes of whole blocks flushed through an MDL (each clean + invalidate pair counts twice) */
    size_t ovf_reserve;
    unsigned long long ovf_bytes;
    unsigned ovf_blocks, ovf_fail;
    struct agx_logbuf logbuf; /* H2-INIT6 P-LOG: the guest-RAM log mirror; logbuf.page NULL = not armed */
    uint64_t wake_ev[4];  /* a KEVENT (SynchronizationEvent, agx_os.wake_wait / wake_signal, CompletionMode 1); C_ASSERTed against sizeof(KEVENT) in agx_os_wdm.c */
    uintptr_t log_lock;       /* KSPIN_LOCK serializing agx_logbuf_append (log runs at <= DISPATCH_LEVEL, never at DIRQL) */
    unsigned tlbi_mode, tlbi_eff, tlbi_hvc_ver; /* TLB.md: TlbiMode asked, the mode in effect (2 / 3 fall back to 1 without the monitor call), the version the monitor answered (0 = none) */
    volatile long tlbi_n_el1, tlbi_n_el2, tlbi_n_fail; /* invalidates issued at EL1, done by the monitor, refused by the monitor */
} agx_os_wdm;

/* TLB.md: the OpenBoot monitor's GPU TLB invalidate (openboot/src/el2_guest_cfg.h EL2_HVC_FID_GPU_TLBI, ABI-NUMBERS.md hvc row; spelled without HVC_FID so the registry check sees one define).
 * op 0 = probe (x0 = the call's version, 1), op 1 = `tlbi aside1os` of x2 = ASID 0..63 in the EL2&0 regime (x0 = 0); NOT_SUPPORTED (-1) from a monitor without it, -2 for a bad argument. */
#define AGX_EL2_GPU_TLBI_FID 0xC6000006u
#define AGX_EL2_GPU_TLBI_OP_PROBE 0u
#define AGX_EL2_GPU_TLBI_OP_ASID  1u

#define AGX_OS_WDM_DESC_OFF 0x0000u /* the descriptor (struct agx_desc, 11000 bytes: one 16 KiB page) */
#define AGX_OS_WDM_LOG_OFF  0x4000u /* the P-LOG page */
#define AGX_OS_WDM_POOL_OFF 0x8000u /* the bump pool starts here */
#define AGX_OS_WDM_PERSIST_MIN (64ull << 20)

/* R29(b): the GPU-busy hint of the OpenBoot monitor's memory floor (core/agx_gbh.h; EL2_HVC_FID_GPU_BUSY, ABI-NUMBERS.md hvc row). One HVC: x0 back = the call's version for op 0, 0 for op 1 / 2,
 * (uint64_t)-1 = NOT_SUPPORTED (a monitor without MEMDVFS_GPU, or a binary built without the HVC routine). Any IRQL. */
uint64_t agx_os_wdm_gpu_busy_hvc(uint64_t op);

void agx_os_wdm_init(agx_os_wdm *w);
/* registry TlbiMode (TLB.md): 0 = os.tlbi_asid NULL (the core refuses what needs it), 1 = refused (EL1 does not reach the GPU), 2 = the monitor's HVC (no hook when the probe fails: fail closed),
 * 3 = both (EL1 is an extra step). Returns the mode in effect (0 = none). PASSIVE_LEVEL (the probe is one HVC). */
unsigned agx_os_wdm_set_tlbi_mode(agx_os_wdm *w, unsigned mode);
/* Map the reserved range (cached). AGX_OK or AGX_ENOMEM / AGX_EINVAL (misaligned, smaller than AGX_OS_WDM_PERSIST_MIN). Does NOT switch the allocator: agx_os_wdm_pool_enable does. */
agx_status agx_os_wdm_persist_map(agx_os_wdm *w, uint64_t pa, uint64_t bytes);
/* The allocator takes its blocks from the range from now on (the next alloc_coherent), starting at pool offset `used` with the high-water mark `high` (0, 0 = an empty pool: a boot; the values of
 * an adopted descriptor: an attach). Installs the adopt_coherent / coherent_pa hooks. */
void agx_os_wdm_pool_enable(agx_os_wdm *w, size_t used, size_t high, unsigned allocs, unsigned leaked);
/* STALL.md: the free list as pool extents (core/agx_poolrec.h), under the allocator lock: copy out (at most cap; returns the count, *used / *high the bump pointer and the high-water mark) */
struct agx_poolrec_ext;
unsigned agx_os_wdm_pool_snapshot(agx_os_wdm *w, struct agx_poolrec_ext *out, unsigned cap, size_t *used, size_t *high);
/* STALL.md: hand extents an earlier instance freed back to the free list (an extent that ends at the bump pointer moves the pointer back); returns the bytes taken in */
unsigned long long agx_os_wdm_pool_seed(agx_os_wdm *w, const struct agx_poolrec_ext *e, unsigned n);
/* unmap the range (after the last log line); the memory itself stays */
void agx_os_wdm_persist_unmap(agx_os_wdm *w);
void *agx_os_wdm_persist_desc(agx_os_wdm *w);
/* bytes of the reserved pool that are still free (the bump pointer never goes back below a block that is not the newest); (size_t)-1 when the pool is not in use (Mm blocks, no fixed budget) */
size_t agx_os_wdm_pool_free(const agx_os_wdm *w);
/* POOLLEAK.md: the pool bytes a big block may take before the table reserve is cut into (agx_os.pool_headroom): free tail above the bump pointer minus AGX_OS_WDM_TABLE_RESERVE, 0 when below it */
size_t agx_os_wdm_pool_headroom(agx_os *os);
#define AGX_OS_WDM_TABLE_RESERVE (24ull << 20) /* the pool keeps this much for the UAT table pages (every slot, every process) and the descriptor's slot block */
/* STALL.md: what a UAT table page can still come from: the tail above the bump pointer plus the free list; *nfree the free extents. (size_t)-1 when the pool is not in use */
size_t agx_os_wdm_pool_avail(agx_os_wdm *w, unsigned *nfree);
/* pool-001: allow (on != 0) or forbid Mm blocks for big allocations once the pool is down to `reserve` bytes (the UAT table pages of every slot keep coming from the pool) */
void agx_os_wdm_set_overflow(agx_os_wdm *w, int on, size_t reserve);
/* write back and drop the CPU's copy of a mapped range (KeInvalidateRangeAllCaches: dc civac by VA), for descriptor reads and writes */
void agx_os_wdm_cache_sync(const void *va, size_t bytes);
/* map a register window; the core then reaches it through rd32/wr32 by physical address */
agx_status agx_os_wdm_map(agx_os_wdm *w, uint64_t pa, uint64_t len);
void agx_os_wdm_unmap_all(agx_os_wdm *w);
/* release coherent blocks the core did not free (the core has no teardown entry points yet), except the blocks it marked with
 * agx_os.keep_coherent (A9-L1: those stay allocated, a leak on purpose; their slots stay in the table) */
void agx_os_wdm_free_all(agx_os_wdm *w);
/* CPU access to a physical page the core did not allocate (iBoot's GPTBAT); agx_uat.map_phys/unmap_phys */
void agx_os_wdm_dcache_inval(agx_os *os, const void *va, size_t bytes); /* device wrote the coherent block: drop the CPU copy before reading */
void *agx_os_wdm_map_phys(agx_os *os, uint64_t pa, size_t bytes);
void agx_os_wdm_unmap_phys(agx_os *os, void *va, size_t bytes);
/* One REG_DWORD from the device's driver (software) key: IoOpenDeviceRegistryKey(pdo, PLUGPLAY_REGKEY_DRIVER, KEY_READ) and
 * ZwQueryValueKey. pdo is the PDEVICE_OBJECT DxgkDdiAddDevice received, name a PCWSTR, out a PULONG (plain-C spelling here).
 * *out = 0 first. AGX_OK with *out = 0 when the value is absent; AGX_OK with the value when it is a 4-byte REG_DWORD;
 * AGX_EINVAL for a NULL argument or a value of another type/size; AGX_EIO when the key cannot be opened or the query fails.
 * PASSIVE_LEVEL. */
agx_status agx_os_wdm_read_dword(void *pdo, const wchar_t *name, unsigned long *out);

/* H2-INIT6 P-LOG: arm/disarm the guest-RAM log mirror (core/agx_logbuf.h). Arm once per StartDevice, before the
 * bring-up ladder, on a 16 KiB coherent page the glue allocated; the ladder publishes the PA at handoff+0x10 and
 * agx_os_wdm_log mirrors every line after its vDbgPrintExWithPrefix. Disarm runs in agx_os_wdm_free_all before
 * the blocks are released, so a later log (the teardown lines) never touches a freed page. */
void agx_os_wdm_logbuf_arm(agx_os_wdm *w, void *page, uint64_t pa);
/* 140c: a bugcheck-time line (HIGH_LEVEL, the other processors frozen): DbgPrintEx + the P-LOG record without the log lock. os = the adapter's agx_os_wdm. */
void agx_os_wdm_log_panic(agx_os *os, const char *text);
void agx_os_wdm_logbuf_disarm(agx_os_wdm *w);
/* Copies the armed P-LOG page (AGX_LOGBUF_PAGE bytes; cap must be at least that) into dst under the log lock, so no append is half-way inside the copy and the page cannot be disarmed (and its range unmapped) meanwhile.
 * Returns the bytes copied, 0 when the mirror is not armed. <= DISPATCH_LEVEL. */
size_t agx_os_wdm_logbuf_copy(agx_os_wdm *w, void *dst, size_t cap);
/* the persistent log page: arm on it keeping the records of earlier instances (adopt != 0) or cleared; the early page's records are copied after them */
void agx_os_wdm_logbuf_arm_persist(agx_os_wdm *w, int adopt, const void *early_page);

#endif
