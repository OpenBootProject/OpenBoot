/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Milestone M2 (D3D12 triangle through WDDM): the pure parts of the kernel side, host-tested (tests/agxkmd_host/test_m2.c), no WDK types.
 *   1. the fixed-VA policy: the low window (the layout's first 32 MiB = root entry 0, which VidMm never maps) is reached through an ALIAS window, and the reservations CreateProcess makes;
 *   2. the validation of the UMD's private data (agx_alloc_priv, agx_ctx_priv: win/gpu/agxumd/agx_submit_abi.h);
 *   3. the list of extents a process has mapped (what the core's submit path may treat as "staged");
 *   4. the submission queue with its watchdog (who completes which SubmissionFenceId, and when a request is overdue).
 * Labels as in MEMORY-MODEL.md: [doc] Microsoft documentation, [reason] reasoning, [unv] not verified by anything that ran. */
#ifndef AGX_M2_H
#define AGX_M2_H

#include "agx.h"
#ifdef AGX_M2_ABI_LOCAL
#include "agx_submit_abi.h" /* the UMD harness build keeps the ABI header beside this file */
#else
#include "../../agxumd/agx_submit_abi.h"
#endif

/* ---- 1. fixed VAs ------------------------------------------------------------------------------------------------------------------------------------------------- */
/* [doc] "The first entry in the root page table (page table entry index 0) will always be initialized as invalid by the video memory manager" (DXGKCB_RESERVEGPUVIRTUALADDRESSRANGE).
 * With the three-level model (MEMORY-MODEL 9.1: leaf 13 bits x 4 KB = 32 MiB per leaf, 2048 leaves per level-1 table) root entry 0 covers GPU VA 0 .. 64 GiB, but VidMm hands out nothing below its first
 * usable root entry; [reason] the layout's low pools (VA 0 table, 0x18000 .., 0x340000 ..: all below 32 MiB) therefore cannot be mapped at their own VA by a UMD request. The UMD maps them at
 * va + AGX_M2_LOW_ALIAS_BASE instead (an ordinary explicit-BaseAddress mapping in a range the driver reserved with AllowUserModeMapping), and the translation layer (agx_xl_apply) writes the SAME physical pages at va
 * as well. The GPU, which reads the low VA, sees the UMD's memory; VidMm only ever knows the alias. */
#define AGX_M2_LOW_LIMIT      AGX_LOW_VA_LIMIT    /* 32 MiB: the part of the VA space served by the alias window (agx_submit_abi.h: shared with the UMD) */
#define AGX_M2_LOW_ALIAS_BASE AGX_LOW_VA_ALIAS_BASE /* 192 GiB: clear of the range-6 windows (0x6200000000 .. 0x8200000000 + 2 GiB) and of 2^40 */
/* run5 (hardware, MMU fault register after the first user-context job: Page Invalid, VA 0x1000018080, requestor 0xa7): the TA reads the stream at its VA + 2^36 as well. The replay path maps every staged segment
 * at dst and at dst + AGX_RND_PG_ALIAS (agx_render.c, knob RPL_ALIAS); the low window of a process (the alias window above) is therefore written at low + 2^36 too (the host test pins the equality with AGX_RND_PG_ALIAS) */
#define AGX_M2_HW_ALIAS 0x1000000000ull
#define AGX_M2_USC_BASE       (1ull << 40)        /* the shader heap and the render target of the layout live in the first 32 MiB from here */
#define AGX_M2_LEAF_COVER     0x2000000ull        /* [unv] one leaf page table's coverage in the m1b model: the reservation unit */
#define AGX_M2_USC_WINDOW     0x10000000ull       /* the 2^40 window: 32 MiB held the layout of a 64 x 64 .. 1920 x 1080 target; a 4096 x 4096 target (64 MiB) and the pools behind it need more (m2-020, MapGpuVirtualAddress E_FAIL) */

#define AGX_M2_MAX_RESV 6u
struct agx_m2_resv {
    uint64_t base, size;
    unsigned user_map;     /* DXGKARGCB_RESERVEGPUVIRTUALADDRESSRANGE.AllowUserModeMapping */
    const char *name;
};
/* The reservations made in DxgkDdiCreateProcess ([doc] "At this point the GPU virtual address space for the process is free"): user-mappable: the low alias window and the USC / target window;
 * driver-only: the three range-6 kernel windows (2 GiB each) and the KSM user window (32 MiB at 0x10040000000) (agx_gpuva_range_ok's list). Returns the count (AGX_M2_MAX_RESV). All bases and sizes are multiples of AGX_M2_LEAF_COVER. */
unsigned agx_m2_reservations(struct agx_m2_resv out[AGX_M2_MAX_RESV]);

/* [va, va + bytes) is inside the alias window / the alias of a low range: */
static inline _Bool agx_m2_in_alias(uint64_t va, uint64_t bytes)
{
    return bytes != 0 && va >= AGX_M2_LOW_ALIAS_BASE && va - AGX_M2_LOW_ALIAS_BASE < AGX_M2_LOW_LIMIT && bytes <= AGX_M2_LOW_LIMIT - (va - AGX_M2_LOW_ALIAS_BASE);
}
/* the low VA a UMD mapping at `alias_va` stands for (alias_va - AGX_M2_LOW_ALIAS_BASE); only for agx_m2_in_alias ranges */
static inline uint64_t agx_m2_alias_to_low(uint64_t alias_va)
{
    return alias_va - AGX_M2_LOW_ALIAS_BASE;
}
/* [va, va + bytes) is inside bank 0 and clear of the driver-only windows */
_Bool agx_m2_va_ok(uint64_t va, uint64_t bytes);

/* ---- 2. private data ----------------------------------------------------------------------------------------------------------------------------------------------- */
enum agx_m2_priv_why {
    AGX_M2P_OK = 0,
    AGX_M2P_NULL,        /* no block */
    AGX_M2P_SIZE,        /* the block is not exactly sizeof the struct */
    AGX_M2P_MAGIC,
    AGX_M2P_VERSION,
    AGX_M2P_KIND,        /* not BUFFER / TARGET (alloc), node != 0 (context) */
    AGX_M2P_FLAGS,       /* unknown flag bits, or FIXED_VA without fixed_va / fixed_va without FIXED_VA */
    AGX_M2P_LAYOUT,      /* layout not LINEAR / COMPRESSED, or COMPRESSED on a buffer */
    AGX_M2P_EXTENT,      /* size_bytes zero / above 2^36, or not a multiple of 64 KB for a fixed-VA allocation */
    AGX_M2P_TEXTURE,     /* a TARGET without width / height / format, or a BUFFER with them, or a pitch that cannot hold a row */
    AGX_M2P_FIXED_VA,    /* fixed_va not 64 KB aligned, or the range reaches bank 1 / a driver window / wraps */
    AGX_M2P_MBZ,         /* a must-be-zero field is not */
    AGX_M2P_USC,         /* usc_exec_base is not the one proven layout (AGX_UMD_USC_EXEC_BASE) */
    AGX_M2P_PREFILL,     /* GPU_ONLY with CPU_VISIBLE, PREFILL without GPU_ONLY / on anything but a compressed target, or a pre-fill that does not fit the allocation */
    AGX_M2P_COMPL        /* D3D11-PATH D.15: compl_va not 4 KB aligned, inside the low window, or the buffer would pass the 42-bit VA space */
};
const char *agx_m2_priv_why_str(enum agx_m2_priv_why why);

struct agx_m2_alloc {          /* what CreateAllocation takes from the private data */
    uint64_t size_bytes;       /* as requested (the KMD rounds up to 64 KB) */
    uint32_t kind, flags, layout, width, height, pitch_bytes, format;
    uint64_t fixed_va;         /* 0 unless FLAG_FIXED_VA */
    uint64_t prefill;          /* AGX_ALLOC_FLAG_PREFILL: AGX_PREFILL_PACK (agx_submit_abi.h), else 0 */
};
/* The pre-fill image of a GPU-only compressed target (AGX_ALLOC_FLAG_PREFILL): writes bytes [off, off + n) of it to dst (data plane 0, tag plane the tag byte, the rest 0). */
void agx_m2_prefill_apply(uint64_t prefill, uint64_t off, uint8_t *dst, uint64_t n);
/* D3D11-PATH D.9: what CreateAllocation answers for one checked agx_alloc_priv. A GPU-only request (the UMD's retry after VidMm refused a shared target as CpuVisible: dxgmms2 rule 0x33bb, a
 * swapchain back buffer, a D3D11On12 SHARED_NTHANDLE texture, DWM's redirection surfaces) is CpuVisible 0, and with a pre-fill also ExplicitResidencyNotification (the KMD writes the tag plane at its
 * first residency). Every other allocation stays CpuVisible. Since D.9 this does not depend on the SharedGpuOnly registry value (079d ran with 0 and every shared texture failed). */
struct agx_m2_alloc_ans { _Bool cpu_visible, gpu_only, explicit_residency, prefill_pending; };
void agx_m2_alloc_answer(const struct agx_m2_alloc *d, struct agx_m2_alloc_ans *ans);
/* Checks one agx_alloc_priv (exactly sizeof bytes: the UMD always sends the whole 56). AGX_OK or AGX_EINVAL with *why. out may be NULL. */
agx_status agx_m2_alloc_priv_check(const void *priv, size_t len, struct agx_m2_alloc *out, enum agx_m2_priv_why *why);

struct agx_m2_ctx { uint64_t usc_exec_base, compl_va; };
/* Checks one agx_ctx_priv (24 bytes): magic, version (AGX_SUBMIT_VERSION, as the UMD writes it), node 0, usc_exec_base == AGX_UMD_USC_EXEC_BASE, compl_va 0 or a usable buffer VA. */
agx_status agx_m2_ctx_priv_check(const void *priv, size_t len, struct agx_m2_ctx *out, enum agx_m2_priv_why *why);

/* ---- 3. what a process has mapped ------------------------------------------------------------------------------------------------------------------------------ */
/* agx-p1: a process has hundreds of allocations (real apps), so the table grows. AGX_VMAP_MAX entries are inline (a table without an allocator stays at that size, as before); with an allocator
 * (agx_vmap_init_grow) it doubles on demand up to AGX_VMAP_LIMIT entries. The table owns its heap array: never copy the struct, use agx_vmap_copy (copies only the n live entries). */
#define AGX_VMAP_MAX 128u
#define AGX_VMAP_LIMIT 65536u
/* NP-S1: nocpu = the extent belongs to a CpuVisible 0 (GPU-only) allocation: no CPU mapping can read it. Two extents merge only when their flags are equal, so a flagged extent never covers a CPU-visible neighbour. */
struct agx_vmap_ext { uint64_t va, pa, bytes; uint32_t nocpu, pad; };
struct agx_vmap_alloc {
    void *(*alloc)(void *ctx, size_t bytes);     /* zeroing not needed; NULL = no memory */
    void (*free)(void *ctx, void *p, size_t bytes);
    void *ctx;
};
struct agx_vmap {
    struct agx_vmap_ext *e;                /* inl or a heap array of cap entries; sorted by va, no two touching ones that continue each other in va AND pa */
    unsigned n, cap;
    uint64_t n_overflow;                   /* adds refused because the table was full (and could not grow) */
    const struct agx_vmap_alloc *al;       /* NULL: fixed at AGX_VMAP_MAX */
    struct agx_vmap_ext inl[AGX_VMAP_MAX];
};
void agx_vmap_init(struct agx_vmap *m);
void agx_vmap_init_grow(struct agx_vmap *m, const struct agx_vmap_alloc *al);
/* gives the heap array back (the table is empty and inline afterwards; the allocator stays) */
void agx_vmap_fini(struct agx_vmap *m);
/* dst = src (entries only; dst keeps its own allocator and grows when it must). AGX_ENOMEM when dst cannot hold src->n: dst is then empty. */
agx_status agx_vmap_copy(struct agx_vmap *dst, const struct agx_vmap *src);
/* record [va, va + bytes) -> pa (both 4 KB aligned): merges with a neighbour that continues it. AGX_ENOMEM when full (n_overflow++), AGX_EINVAL for an overlap with an existing extent or a bad range. */
agx_status agx_vmap_add(struct agx_vmap *m, uint64_t va, uint64_t pa, uint64_t bytes);
/* NP-S1: as agx_vmap_add with the extent's nocpu flag (0 / 1); extents merge only with a neighbour of the same flag */
agx_status agx_vmap_add_f(struct agx_vmap *m, uint64_t va, uint64_t pa, uint64_t bytes, uint32_t nocpu);
/* forget [va, va + bytes): extents are cut or split (a split needs a free slot: AGX_ENOMEM then, nothing changed). Ranges that are not recorded are ignored. */
agx_status agx_vmap_remove(struct agx_vmap *m, uint64_t va, uint64_t bytes);
/* [va, va + bytes) lies inside ONE recorded extent or the union of touching extents */
_Bool agx_vmap_covers(const struct agx_vmap *m, uint64_t va, uint64_t bytes);

/* ---- 4. the submission queue and its watchdog ------------------------------------------------------------------------------------------------------------------ */
/* D3D11-PATH D.13: dxgmms2 28000 VidSchiSendToExecutionQueue keeps up to 16 packets of a node in flight at the driver (the node ring at +0x5a8, index & 0xf); with 8 a DisplayMode 3 node (DWM
 * frames + the CDD's empty presents kept in fence order) could fill the queue, and a refused (STATUS_DEVICE_BUSY) DdiSubmitCommandVirtual marks the device in error (VidSchMarkDeviceAsError 0x13) */
#define AGX_SUBQ_MAX 16u
#define AGX_SUBQ_DXGK_NODE_DEPTH 16u /* the dxgmms2 node ring above; AGX_SUBQ_MAX must hold it */
enum agx_subq_state { AGX_SQ_FREE = 0, AGX_SQ_QUEUED, AGX_SQ_RUNNING, AGX_SQ_DONE };
enum agx_subq_report { AGX_SQR_NONE = 0, AGX_SQR_COMPLETED, AGX_SQR_FAULTED, AGX_SQR_ABORTED /* M2R: handled by the engine reset (DxgkDdiResetEngine / ResetFromTimeout): dxgkrnl is told through the DDI's result, not by an interrupt */ };
struct agx_subq_req {
    enum agx_subq_state state;
    uint32_t fence, node, engine;
    void *ctx;                   /* the DXGK context (opaque) */
    void *blob;                  /* the private data copy, owned by the glue */
    size_t len;
    uint64_t started_ms;         /* when it began to run */
    agx_status result;           /* of the core call */
    enum agx_subq_report reported; /* what dxgkrnl was told (exactly once) */
    _Bool hung;                  /* M2R: the core call returned 'no stamps' (the GPU is hung on it): the slot stays RUNNING and NOTHING is reported, dxgkrnl's own timeout detection decides (QueryEngineStatus, ResetEngine); the backstop watchdog reports it much later */
    uint64_t queued_ms;          /* D3D11-PATH D.30: when it was pushed (agx_subq_stamp; 0 = not stamped, never called stuck) */
};
struct agx_subq {
    struct agx_subq_req r[AGX_SUBQ_MAX];
    unsigned order[AGX_SUBQ_MAX];   /* FIFO of slot indices */
    unsigned n;                     /* entries in order[] */
    uint64_t n_queued, n_ok, n_failed, n_watchdog, n_late;
    uint32_t last_reported_fence;
    uint64_t n_hung, n_reset;      /* M2R: requests that hung, engine resets run */
    uint32_t last_aborted_fence;   /* M2R: what the last agx_subq_reset returned */
    /* 140c: render requests (a blob) pushed / released by ANY path (finished, watchdog, flush, preemption drop, engine reset). The DisplayMode 3 frame fence: a flip waits until out reaches
     * the in of its SetVidPnSourceAddress. Counted at the slot's release, so no abort path can leave a permanent gap (140b: 2 aborted at a reset = every flip held 100 ms). */
    uint64_t n_render_in, n_render_out;
};
void agx_subq_init(struct agx_subq *q);
/* the slot index, or -1 when full (the DDI answers STATUS_DEVICE_BUSY... [unv] what dxgkrnl does with a refusal: it is documented only as a failure) */
int agx_subq_push(struct agx_subq *q, uint32_t fence, uint32_t node, uint32_t engine, void *ctx, void *blob, size_t len);
/* the oldest QUEUED request becomes RUNNING (started_ms = now); -1 when none or one already runs (the core serialises submissions) */
int agx_subq_take(struct agx_subq *q, uint64_t now_ms);
/* the core call returned: how dxgkrnl is told. A request the watchdog already reported answers AGX_SQR_NONE (late result: counted, nothing reported twice). AGX_OK -> COMPLETED, anything else -> FAULTED. */
enum agx_subq_report agx_subq_finish(struct agx_subq *q, int idx, agx_status result);
/* REFUSE-FENCE-0x119.md: whether a finish / watchdog result is told to dxgkrnl; it is then always DXGK_INTERRUPT_DMA_COMPLETED. dxgmms2 28000 VidSchDdiNotifyInterruptWorker (rva 17828) bugchecks
 * 0x119 P1 0xD (P2 node, P3 engine, P4 the fence) on every DXGK_INTERRUPT_DMA_FAULTED, with no condition (run 150: fence 7 after a type-4 fault). So FAULTED (the core failed) is reported COMPLETED
 * in fence order like a success; NONE (a late result) is not reported again; ABORTED goes through the reset DDI's result. Pure. */
static inline _Bool agx_subq_report_completes(enum agx_subq_report rep)
{
    return rep == AGX_SQR_COMPLETED || rep == AGX_SQR_FAULTED;
}
/* a RUNNING request older than timeout_ms that was not reported: reported FAULTED now (the slot stays RUNNING until the core call returns or the queue is flushed). Returns its index or -1. */
int agx_subq_watchdog(struct agx_subq *q, uint64_t now_ms, uint64_t timeout_ms);
/* free a DONE slot after the glue has reported it and released its blob (a slot that held a blob counts n_render_out) */
void agx_subq_release(struct agx_subq *q, int idx);
/* every QUEUED request becomes DONE with reported FAULTED (reset / stop): fills out[] with the indices (up to AGX_SUBQ_MAX), returns the count */
unsigned agx_subq_flush(struct agx_subq *q, int out[AGX_SUBQ_MAX]);

/* M2R: the core call of request idx returned 'hung': keep the slot RUNNING, report nothing (the later results of dxgkrnl's TDR: agx_subq_reset). Not RUNNING or already reported: ignored (0). */
int agx_subq_mark_hung(struct agx_subq *q, int idx);
/* the hung request's fence / node / engine, or 0 when none is hung */
int agx_subq_hung_fence(const struct agx_subq *q, uint32_t *fence);
/* the engine reset: the hung request (or a running one) and every queued one become DONE with reported ABORTED, out[] gets their indices (the glue frees the blobs and releases the slots, and tells
 * dxgkrnl NOTHING: the scheduler resubmits what was aborted). Returns the count; *last_aborted = the fence of the hung / running request, else 0 (the caller then answers with the last completed fence). */
unsigned agx_subq_reset(struct agx_subq *q, int out[AGX_SUBQ_MAX], uint32_t *last_aborted);

/* a request is RUNNING (in the core, or hung) */
int agx_subq_running(const struct agx_subq *q);
/* PREEMPT-0x119.md: a DXGK_INTERRUPT_DMA_PREEMPTED may be reported only when this is 0: nothing RUNNING and no DONE slot (a finished request whose DMA_COMPLETED
 * may not have reached dxgkrnl yet; the submission thread releases its slot only after the report). dxgmms2 28000 takes every packet after LastCompletedFenceId out of
 * its node ring as preempted (VidSchiProcessIsrPreemptedPacket); a later DMA_COMPLETED of one of them walks an empty ring: bugcheck 0x119 P1 1 (P2 the fence, P3 the
 * node's last submitted fence, VidSchiProcessIsrCompletedPacket rva 21d60). Run 152 boot 1: P2 = P3 = 0x4d8. */
int agx_subq_preempt_blocked(const struct agx_subq *q);

/* ---- D3D11-PATH D.30: the queue state per context and the stuck-entry watchdog --------------------------------------------------------------------------------------- */
/* the push time of slot idx (the glue calls it under the queue lock right after agx_subq_push) */
void agx_subq_stamp(struct agx_subq *q, int idx, uint64_t now_ms);
/* what an entry waits on. CORE: it runs in the core (the core's own wait bounds it, AGX_WDDM_SUBMIT_MS). RUNNING: a QUEUED entry behind the request that runs (one at a time: the core serialises).
 * HUNG: behind a hung request (dxgkrnl's TDR owns the recovery). TDR_HOLD: an engine reset runs (the thread takes nothing). THREAD: nothing runs and no reset: only the submission thread can be at fault
 * (it was not woken, or it sleeps on its event): the one case the watchdog can safely unblock (it signals the thread's event; reporting a fence itself would break the fence order, 0x119). */
enum agx_subq_wait { AGX_SQW_NONE = 0, AGX_SQW_CORE, AGX_SQW_RUNNING, AGX_SQW_HUNG, AGX_SQW_TDR_HOLD, AGX_SQW_THREAD };
const char *agx_subq_wait_str(enum agx_subq_wait w);
/* the wait of slot idx; *on_fence = the fence it waits behind (the running / hung request), else 0 */
enum agx_subq_wait agx_subq_wait_of(const struct agx_subq *q, int idx, int tdr_hold, uint32_t *on_fence);
/* per DXGK context (the empty fence-order entries of the system / CDD contexts are contexts too): its entries, the oldest one and what that one waits on */
struct agx_subq_ctxstate {
    void *ctx;
    unsigned queued, running, empty;   /* empty = entries without a blob (DISPLAY.md 8, the fence order) */
    uint32_t oldest_fence;
    uint64_t oldest_age_ms;            /* now - queued_ms of its oldest entry (0 when not stamped) */
    enum agx_subq_wait wait;           /* of its oldest entry */
    uint32_t wait_fence;
};
/* fills out[] in queue order of the contexts' first entries; returns the number of contexts */
unsigned agx_subq_ctx_states(const struct agx_subq *q, uint64_t now_ms, int tdr_hold, struct agx_subq_ctxstate out[AGX_SUBQ_MAX]);
/* the oldest stamped entry older than limit_ms (QUEUED: since its push; RUNNING and not hung: since it started), or -1. *why / *on_fence as agx_subq_wait_of, *age_ms its age. */
int agx_subq_stuck(const struct agx_subq *q, uint64_t now_ms, uint64_t limit_ms, int tdr_hold, enum agx_subq_wait *why, uint32_t *on_fence, uint64_t *age_ms);
/* what the watchdog may do for a stuck entry: KICK = signal the submission thread (THREAD only); LOG = name it and leave it to the maintainer of the wait (the core's bound, dxgkrnl's TDR, the reset) */
enum agx_subq_unblock { AGX_SQU_LOG = 0, AGX_SQU_KICK };
enum agx_subq_unblock agx_subq_unblock_action(enum agx_subq_wait why);

/* ---- 5. D3D11-PATH D.13: the checks of DxgkDdiSubmitCommandVirtual and the completion word ---------------------------------------------------------------------------- */
/* Why a DdiSubmitCommandVirtual is refused before anything is queued. dxgmms2 28000 VidSchiSendToExecutionQueue: a failing DDI is VidSchMarkDeviceAsError(device, 0x13) plus the completion of the
 * packet's fence (VidSchiCompletePendingCommandInNodeHwQueue), or bugcheck 0x119 arg1 2 for a device with flag bits 0x19: the app's device is removed and its waits wake up, nothing runs. */
enum agx_scv_why { AGX_SCV_OK = 0, AGX_SCV_NO_CONTEXT, AGX_SCV_NO_PRIV, AGX_SCV_UMD_EMPTY, AGX_SCV_UMD_OVER_PRIV, AGX_SCV_UMD_OVER_MAX };
enum agx_scv_why agx_scv_check(int has_ctx, int has_priv, uint32_t umd_size, uint32_t priv_size, uint32_t max);
const char *agx_scv_why_str(enum agx_scv_why why);
/* 140b: a present / flip packet of an application context that carries no UMD work (a flip has no GPU work on this adapter: FlipOnVSyncMmIo, the scheduler calls SetVidPnSourceAddress)
 * is completed empty in fence order, not refused (a refusal marks the device in error 0x13). */
_Bool agx_scv_present_no_work(int present, int flip, uint32_t umd_size);
/* the completion word (AGX_COMPL_VA, 8 bytes) of a process: the physical address through the recorded extent that holds all 8 bytes; 0 = none does (the UMD has no completion buffer mapped) */
int agx_compl_locate(const struct agx_vmap *vm, uint64_t va, uint64_t *pa);
/* D3D11-PATH D.15: the value and the VA of the next completion word of a request of a context. A context with its own buffer (ctx_va != 0) counts in *ctx_n and is written at ctx_va; one without
 * (an old UMD) counts in the process's *proc_n and is written at AGX_COMPL_VA, as before 097. Both counters advance only through here. */
uint64_t agx_compl_next(uint64_t ctx_va, uint64_t *ctx_n, uint64_t *proc_n, uint64_t *va);
/* the 8 bytes at +AGX_COMPL_COOKIE_OFF of the page the KMD resolved are the UMD's cookie of that VA: the page is the one the UMD reads. A legacy word (ctx_va 0) has no cookie: always 1. */
int agx_compl_cookie_ok(uint64_t ctx_va, uint64_t cookie_read);

/* D3D11-PATH D.15: a small ring of the submission / completion events of its own (GPUDIAG prints it), so they are not pushed out of the crumb ring by the context churn of DWM. Writers take a sequence
 * number (an interlocked increment in the glue; any number of writers, a reader may see a record being written: diagnostics only). */
#define AGX_EVRING_N 32u
enum agx_ev_kind { AGX_EV_NONE = 0, AGX_EV_SCV, AGX_EV_SCV_EMPTY, AGX_EV_SCV_FAIL, AGX_EV_COMPL, AGX_EV_COMPL_MISS, AGX_EV_COMPL_COOKIE, AGX_EV_COMPL_REFUSED, AGX_EV_CTX, AGX_EV_FENCE, AGX_EV_STUCK /* D.30: va = age ms, pa = the fence it waits behind, val = enum agx_subq_wait, aux = enum agx_subq_unblock */ };
struct agx_evrec { uint64_t ms, ctx, va, pa, val; uint32_t seq, kind, fence, aux; };
struct agx_evring { struct agx_evrec r[AGX_EVRING_N]; };
void agx_evring_put(struct agx_evring *r, uint32_t seq, const struct agx_evrec *e); /* seq starts at 1 */
/* the k-th newest record (k = 0 newest) of a ring whose last taken sequence number is last_seq; NULL when there is none (fewer records, or overwritten since) */
const struct agx_evrec *agx_evring_newest(const struct agx_evring *r, uint32_t last_seq, unsigned k);
const char *agx_ev_kind_str(uint32_t kind);

/* ---- TDR-0x116.md: the adapter-reset budget --------------------------------------------------------------------------------------------------------------------------- *
 * dxgkrnl 28000 TdrIsRecoveryRequired (rva 14e280) bugchecks 0x116 with p4 0xd when TdrHistoryIsLimitExhausted(&g_TdrHistory) finds TdrLimitCount (default 5) adapter-level TDRs within
 * TdrLimitTime (default 60 s); that check runs BEFORE any reset DDI. TdrCompleteRecoveryContext (rva 14d670) records every TDR in that history except the per-engine reasons 6 (engine
 * timeout) and 0xc (engine page fault). Every hang on this driver so far ended in DxgkDdiResetFromTimeout (dxgkrnl escalates the per-engine reset), so each hang is a history entry; run 153b:
 * DWM's pass-9 hang came back with every respawn and the 6th TDR within 60 s was fatal. The budget counts the adapter resets (one per ResetFromTimeout) and, once the next one would leave no
 * spare, tells the glue to hold every request (completed without running) until the oldest reset leaves the window: nothing runs, nothing hangs, no further TDR comes from us.
 * Pure (the glue calls it under its queue lock with its ms clock). */
#define AGX_TDRB_MAX 64u
#define AGX_TDRB_MARGIN_MS 5000u /* our stamp is taken in ResetFromTimeout, after dxgkrnl's TDR time: the margin only makes the window longer than dxgkrnl's */
struct agx_tdrb {
    uint64_t t_ms[AGX_TDRB_MAX]; /* adapter resets, oldest at head */
    unsigned head, n;
    uint32_t limit_count;        /* dxgkrnl's TdrLimitCount (clamped 1 .. AGX_TDRB_MAX - 1) */
    uint64_t window_ms;          /* TdrLimitTime in ms + AGX_TDRB_MARGIN_MS */
    uint64_t n_resets;           /* noted so far */
};
/* limit_count / limit_time_s 0 = dxgkrnl's defaults (5, 60 s) */
void agx_tdrb_init(struct agx_tdrb *b, uint32_t limit_count, uint32_t limit_time_s);
/* one adapter reset (DxgkDdiResetFromTimeout) at now_ms */
void agx_tdrb_note(struct agx_tdrb *b, uint64_t now_ms);
/* adapter resets within the window at now_ms */
unsigned agx_tdrb_recent(const struct agx_tdrb *b, uint64_t now_ms);
/* resets allowed inside one window before the budget holds: limit_count - 1 (one spare for a TDR that is not a hang of a request, e.g. a flip-queue timeout), at least 1 */
unsigned agx_tdrb_allowed(const struct agx_tdrb *b);
/* 0 = a request may run (should it hang, the TDR that follows is survivable); else the ms until enough resets left the window */
uint64_t agx_tdrb_hold_ms(const struct agx_tdrb *b, uint64_t now_ms);

#endif
