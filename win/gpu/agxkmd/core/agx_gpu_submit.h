/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* S4 of the second driver-night list: the core function the kernel driver's submit DDI calls with the private data of one WDDM submission (ABI v2, win/gpu/agxumd/agx_submit_abi.h),
 * and the EL2 monitor's `agxfw render 20` calls with the ABI blob of the loaded container. Freestanding, no OS include beyond agx_os.h.
 *
 * What it does, in order (every step that fails ends the submission; nothing is sent after a refusal):
 *   1. refuse when the device is not ready for render, or when a partial-render job latched the state (g->partial_latched, below);
 *   2. copy the blob into kernel memory and validate the COPY (agx_submit_validate: header, every record, every word of every user block: address words in the user half, must-be-zero words, values some captured scene has);
 *   3. per render record: knobs back to what they were before the context was staged (g->rnd.rpl.cfg_pre), the knobs derived from the record's inline user block exactly as the
 *      replay path does (agx_rpl_knobs_keep, the 3D mirror words through g->rnd.rpl.rec), the render target set; every range the record names (VDM stream, state, shaders, colour
 *      target) and every non-zero address word of the user block must lie in memory that is staged and mapped in the context (g->rnd.rpl); the render size, layers and samples of the user block
 *      must equal the record's target descriptor; the GROW knob must not ask for mode 2; the DVFS guard judges the kick;
 *   4. the job runs through agx_gpu_render_job (the tail agx_gpu_light_render also uses: stage C, the event-6 reply, the type-4 tail);
 *   5. afterwards S2+0x54 and S1+0x70 of the PM state buffer are read. S1+0x70 non-zero = partial renders happened; the FIRST TA job kicked after it would hang, in any context and on any
 *      queue, the one after it would run, and the hardware
 *      shows the level-1 recovery (agx_gpu_partial_recover, 1.9 ms) cures it (the task notes: X1 4 of 4 jobs, X1b 8 of 8, X1c; the task notes N5; an idle power-off does not,
 *      R1): it runs after the job, its success is checked, and only then the next pass or submission is accepted. The job returns success with res->partial_renders / res->recoveries.
 *      LATCHED instead (g->partial_latched = 1, one log line with AGX UNRESOLVED(partial-state), every later submission refused with AGX_EPOLICY): S2+0x54 non-zero with S1+0x70
 *      zero (the results never show that combination), an event 6 that ended without a block (no_block), and a recovery that did not complete (AGX_EIO).
 * GROW mode 2 (answer "not grown", the partial-render experiment) is never allowed on this path.
 *
 * AGX UNRESOLVED(residency): where the memory a record names comes from. The core maps a context per instance (the replay staging of agx_rnd_replay: the monitor's `render 11` / `render 9`, `render 23`);
 * the bound is the per-process address space: agx_wddm.c AgxDdiCreateContext binds the process to its slot's user context and every address of a record must lie in the process's extents (staged_range over p->vm, snapshot at submit), so no allocation outside the process's own mappings is reachable by a record word; what a job forms itself (pools, shaders, streams) is bounded by the context only (SECREV.md F1 / F2). Without a staged context the call returns AGX_EUNRESOLVED.
 * The DVFS guard takes about 2 ms (agx_udelay): PASSIVE_LEVEL only.
 *
 * One instance per submitter (U2 of the third driver-night list): agx_gpu_submit_render_ctx takes the submitter's instance (struct agx_gpu_rctx, agx_gpu.h; agx_gpu_rctx_create makes it:
 * its own user context, its own 16 buffers in a window of its own, its own queue pair and HW-buffer ID). The blob's segments are staged in THAT context (agx_rnd_replay maps them through
 * the instance's tables), every range / address-word check is made against them, the job runs on the instance's queues, a growth request is answered with the instance's knobs.
 * agx_gpu_submit_render = rc NULL = the device's own instance (context 0 unless the CTX knob says otherwise), as before.
 *
 * F1 after U2:
 *   NO LONGER reachable from a user context: the kick queues KQ_TA and KQ_3D of every instance (mapped in context 0 only: the firmware's kick state machine reads them through context 0).
 *   Another submitter's buffers are not reachable either: the user context of an instance holds only that instance's buffers (CTX0-MAP.md section 3); context 0, which maps all of them,
 *   is the firmware's.
 *   STILL mapped read-write in the submitter's user context, at the same address as in context 0, so a stream or shader of that context can make the GPU write them: the TA / 3D job
 *   records, the channel pages (CH_TA / CH_3D), the PM state PMS (S1..S4, the partial-render indicators among them), the PM page list PML, the heap PMB, the region headers RTM
 *   (+ the +/- 2^36 aliases of PMB, RTM, PML) and the context-store buffer CSW. A job that overwrites them can hang or fault its OWN queues and, through the device-wide recovery,
 *   disturb the other contexts' jobs; it cannot reach another instance's records, the kick queues, the compute buffers or the firmware's own memory through them.
 *   AGX UNRESOLVED(user-writable-kernel-pages): which of those buffers a render unit really needs through the user context is not established (CTX0-MAP.md section 5 items 2 and 3: the "both"
 *   set is a superset where the context a unit reads in is unknown), so the set cannot be narrowed yet; the next hardware fault names a buffer, or its absence from the user context
 *   proves it is not needed there.
 *
 * The partial-render recovery after a job is DEVICE-WIDE: agx_gpu_partial_recover runs the level-1 handshake (stop word + acknowledgement, 1.9 ms), which the reference documents as "job kill":
 * it stops the firmware and resets the GPU side for EVERY context, jobs in flight in other contexts are lost and user contexts and their tables survive [doc: the task notes,
 * reference.md:228-230; hardware: only single-instance runs (context 0) X1 / X1b / X1c / N5 and the monitor's user-context runs where no job of another context was in flight]. The core
 * serialises submissions per device and waits for each job, so no job of THIS driver is in flight in another context when it runs; a caller that keeps jobs of several contexts in
 * flight itself must not call it in between.
 * AGX UNRESOLVED(recovery-other-contexts): no results file covers (a) a recovery with another context's job in flight, (b) a partial-render job in one user context followed by the recovery and
 * then a job in ANOTHER user context. What hardware shows without a recovery: the FIRST TA job kicked after a job
 * with partial renders hangs wherever it runs (another user context: cp-1 C1, cp-4 C4, V0, V2, V6..V9; the same instance: V1; context 0: V3b), and the job after it runs (C3, V3b, V4e: the
 * context-0 job of C3 ran because it was the second job after A, not because of context 0). So the leftover is not bound to a context or queue, and the device-wide level-1 recovery is
 * the cure the single-instance runs prove; that it also cures it across user contexts was not tried (the monitor's multi tests, `render 20 <test>`, run without it on purpose). If it
 * does not, the next submission ends HUNG and latches (AGX_ETIMEDOUT), which is the safe side.
 *
 * K4 of the fourth driver-night list, the synchronous per-job path and the split the kernel driver needs (AGX UNRESOLVED(fence-completion), README "fence-completion"): agx_gpu_submit_render[_ctx] kicks pass i and
 * waits for it inside agx_gpu_render_job (agx_gpu_render_run: prepare, agx_rnd_kick, then the 1-ms wait loop that also drains the rings, serves the growth requests of THE swapped-in instance and reads the stamps), so a second
 * context's job can never be in flight while the core waits, and a Windows submit that blocks here will TDR. The smallest asynchronous split is: (1) agx_gpu_render_run cut at the end of its kick half into
 * agx_gpu_render_kick (prepare + kick, fills faults0 / stamps wanted, returns at once) and agx_gpu_render_collect (the wait loop and everything after it); agx_gpu_render_run = kick + collect, unchanged for every caller; (2) the
 * same cut in agx_gpu_render_job, and in submit_passes at the guard: pass i is checked, its knobs derived and kicked by a `kick` call that parks {instance, pass index, the validated copy of the blob, faults0, ev6 counter, value}
 * in a pending record (single pass: complete; several passes: the rest runs synchronously at collect); (3) collect(pending) runs the old tail for that instance (indicators, type-4 tail, latch, level-1 recovery); (4) while a
 * job is pending the growth requests of EVERY pending instance must be served wherever the core waits: agx_gpu_rctx_events routes them by HW-buffer ID (it exists, the monitor's test a uses it), so collect takes the array of pending
 * instances; (5) the device-wide level-1 recovery in collect(A) must not run while B is pending unless the caller accepts that B is killed (the monitor's `render 20` test a with bit 26 observes exactly that, K4). Not built: it
 * changes the wait loop every submission shares and needs a scripted firmware that completes two instances independently (tests/agx_el2_host mh_read has one for the monitor's test a); the kernel driver also needs the
 * stamp-to-SubmissionFenceId mapping (agx_compl) and the DPC / ISR completion path, which are the larger part.
 * What the checks DO bound (F11 of review 2): the blob that is validated is the blob that is used, every range the record names and every address word of the user block lies in
 * memory that is staged for the context, the target descriptor equals the sizes the user block asks for, and every other word of the block holds a value some captured scene has.
 * What they do NOT bound: what the job touches. The firmware and the GPU dereference addresses that are not in the block (32-bit forms inside the pass memory: ESL programs,
 * descriptors, the stream itself) and the context's page tables map more than the staged segments (the core's own buffers); nothing here walks the stream. AGX UNRESOLVED(job-extent). */
#ifndef AGX_GPU_SUBMIT_H
#define AGX_GPU_SUBMIT_H

#include "agx_gpu.h"
#include "agx_gpu_job.h"
#include "agx_m2.h"
#include "../../agxumd/agx_submit_abi.h"

enum agx_submit_why {
    AGX_SUBMIT_WHY_NONE,      /* every pass ran to its stamps */
    AGX_SUBMIT_WHY_NOT_READY, /* no ready device with KSM, dm ring and range-6 buffers */
    AGX_SUBMIT_WHY_LATCHED,   /* an earlier submission latched the partial-render state */
    AGX_SUBMIT_WHY_NOMEM,     /* no kernel memory for the copy */
    AGX_SUBMIT_WHY_BLOB,      /* the validator refused the copy: res->vstatus */
    AGX_SUBMIT_WHY_NO_CONTEXT,/* AGX UNRESOLVED(residency): nothing is staged */
    AGX_SUBMIT_WHY_QUEUES,    /* the TA / 3D queues could not be registered */
    AGX_SUBMIT_WHY_RANGE,     /* a range of the record is not in staged memory, or the target is not the staged render target / too small for its knobs */
    AGX_SUBMIT_WHY_GROW,      /* the GROW knob asks for a mode this path never allows */
    AGX_SUBMIT_WHY_GUARD,     /* the DVFS guard refused the kick (res->guard) */
    AGX_SUBMIT_WHY_SEND,      /* the kick was refused: res->job.send_st */
    AGX_SUBMIT_WHY_HUNG,      /* no stamps in time: latched (the GPU may still be busy with the job) */
    AGX_SUBMIT_WHY_PARTIAL,   /* the job left S2+0x54 set with S1+0x70 zero (not covered by the hardware results): latched (the job itself completed unless why is HUNG) */
    AGX_SUBMIT_WHY_NO_BLOCK,  /* an event 6 ended without a block: latched */
    AGX_SUBMIT_WHY_FAULT,     /* a firmware type-4 event arrived during the job: latched, AGX_EIO */
    AGX_SUBMIT_WHY_RECOVERY,  /* the recovery after a type-4 event did not complete (job.rec_after > 0): latched, AGX_EIO */
    AGX_SUBMIT_WHY_PARTIAL_REC,/* the level-1 recovery after a job with partial renders did not complete: latched, AGX_EIO (the job itself completed) */
    AGX_SUBMIT_WHY_TARGET,    /* the user block's render size / layers / samples differ from the record's target descriptor (F3 of review 2) */
    AGX_SUBMIT_WHY_STAGE,     /* M2: the process's mapped extents cannot be turned into a staged view (too many segments, or none) */
    AGX_SUBMIT_WHY_GROW_REFUSED /* a heap growth request was refused (no block left) and no partial render was counted (S1+0x70 0): growth refused, the target contents are invalid; AGX_EIO, latched. With a counted
                                 * partial render the recovery runs and the pass is RE-RUN with growth OFF (res.grow_rerun; why NONE when that run succeeds) */
};

struct agx_gpu_submit_res {
    agx_submit_status vstatus;   /* the validator's verdict on the copy (AGX_SUBMIT_OK once it passed; valid when why >= BLOB) */
    unsigned passes;             /* records in the blob (0 before validation) */
    unsigned passes_done;        /* records whose jobs completed */
    unsigned failed_pass;        /* the record that ended the submission (valid when why != NONE) */
    enum agx_submit_why why;
    struct agx_gpu_job_res job;  /* the last job */
    struct agx_gpu_verdict guard;/* the last DVFS verdict */
    _Bool latched_now;           /* THIS submission latched the partial-render state */
    _Bool user_fault;            /* FAULTREC: the job was killed by a GPU page fault attributed to the submitter's own user context (why FAULT, AGX_EIO, latch_fault): the glue kills that context alone */
    uint32_t s2_54, s1_70;       /* the indicators as read after the last job */
    uint32_t partial_renders;    /* sum of S1+0x70 over the passes of this submission that had partial renders; each was followed by a completed level-1 recovery */
    _Bool grow_refused;          /* a growth request of this submission was refused ("grown 0", the heap was used up): the picture of THAT run is wrong (hardware: the task notes, sets 343 / 79 / 319 / 353: a partial render with empty lists) */
    _Bool grow_rerun;            /* "rerun after refused growth": the run with the refused request completed, its partial render was recovered, and the pass ran ONCE more with growth OFF (GROW 0, TA_PMFLAG 0); that run is
                                  * the result (AGX_OK when it completed; hardware: the task notes Part A, the monitor's fallback re-run of the same job, 6 sets, every picture PASS) */
    _Bool grow_fallback_now;     /* this submission switched the instance to growth OFF for its re-run and its following submissions (struct agx_rnd.grow_fallback) */
    uint32_t steps_compute;      /* compute submissions: the 1-ms steps the stamp wait took */
    unsigned recoveries;         /* level-1 recoveries that completed in this submission ("partial renders: N, recovered" when non-zero) */
    /* PERF.md: the cache hook's two phases of a _proc submission (agx_now_ticks around each call; 0 = not called) and the bytes each was handed */
    uint64_t c0_k0, c0_k1, c1_k0, c1_k1;
    uint64_t c0_bytes, c1_bytes;
    _Bool scoped;                /* INTEGRATION.md 029: the phases followed the blob's range table (render: CacheScope bit 1; compute, PERF.md section 7: bit 0) */
    _Bool deferred;              /* PERF.md section 8: the invalidate after the job went to the hook as phase 2 (AGX_SUBMIT_FLAGS_INVAL_DEFER with CacheScope bit 2): the caller runs it later */
};
/* PERF.md item 2: the part of e[0..n) inside [va, va + size), clipped, into out[0..cap). Returns the count, or -1 when it does not fit cap */
int agx_vmap_clip(const struct agx_vmap_ext *e, unsigned n, uint64_t va, uint64_t size, struct agx_vmap_ext *out, unsigned cap);
/* DWMSEG.md: [va, va + bytes) is mapped in the process's own GPU tables as the translation layer wrote them (agx_ptxlat.c map_run): every extent at its VA, and an extent that lies wholly
 * in the low alias window also at its low VA (agx_m2_alias_to_low). Any number of extents and of VA-disjoint runs; the extents are sorted (binary search); here and not in agx_m2.c because the EL2 monitor links agx_gpu_submit.c alone. The submit paths check the
 * addresses of a job with this; nothing else about the VAs VidMm chose is required. */
_Bool agx_vmap_covers_gpu(const struct agx_vmap *m, uint64_t va, uint64_t bytes);

/* CHAIN stage 1 (RE-ANSWER-PERFPIPE.md section 2, registry / runtime knob ChainPasses, default 0): a process submission (agx_gpu_submit_render_proc) whose blob says AGX_SUBMIT_FLAGS_CHAINOK, has 2..n passes (n = the
 * instance's chain slots, struct agx_rnd.chain.n, allocated at the instance's creation) and meets the plain state (no replay stage, no growth fallback, no KEEP_SCENE, no slot still busy) runs
 * submit_passes_chained instead of the pass-at-a-time loop: (a) every pass is checked first (a refusal of pass k kicks nothing), (b) one DVFS guard, (c) each pass is prepared in its own slot
 * (agx_rnd_prepare_slot: own record pages, PM state, RTM, stream, HW-buffer ID, PB descriptor entry) and kicked at once, the TA kick listing the previous 3D (DEP_TA 1 / DEPT_TA 1), (d) ONE wait for the last pass's
 * 3D stamp, event 6 answered per slot, (e) every slot's S1+0x70 / S2+0x54 read, one REC_ST read, one type-4 tail. A fault, a hang, a type-4 / selfstop, a partial render (S1+0x70 != 0, S2+0x54 != 0) or a refused
 * growth in any pass ends the blob in the latch (AGX_EIO / AGX_ETIMEDOUT, why FAULT / HUNG / PARTIAL / GROW_REFUSED, failed_pass = the first pass whose 3D stamp was not reached, or the first slot with an
 * indicator): never a rerun with growth off, never a level-1 recovery inside the chain (the first TA after a partial render hangs without one and is already queued). A pass that cannot be prepared or kicked
 * after earlier ones went out ends the blob with why SEND after those completed (no latch). passes_done = passes whose 3D stamps were reached. A slot is prepared again only when its 3D stamp was seen or a
 * completed level-2 recovery ended every kick (agx_rnd_chain_idle). With ChainPasses 0 (or any condition above false) the flag is ignored: byte-identical to the serial path. */
/* blob / len = the private data (already in kernel memory; a second copy is made here so that the validated bytes are the bytes used). lim = the context's limits
 * (user_va_min / max, usc_exec_base, max_passes, max_total_size). ms = the wait per job (1-ms steps). The job numbers (stamps 0x5a5a1000 + 2n) continue g->rnd.job_n: a caller
 * that runs jobs by other paths in between (the monitor's rnd_n) keeps it ahead of them.
 * AGX_OK = every pass completed (also when the last one latched: res->latched_now); AGX_EINVAL = refused blob or a range / target that is not staged; AGX_EPOLICY = not ready,
 * latched, GROW mode, DVFS guard, or latched by an earlier pass of this submission; AGX_EUNRESOLVED = no staged context; AGX_ENOMEM; AGX_ETIMEDOUT = no stamps (latched); AGX_EIO = a type-4 event during the job, or a recovery that did not complete (latched; the job itself completed), or a heap growth request that was REFUSED with no partial render counted (res->grow_refused, why GROW_REFUSED: the job's picture is invalid; latched). A refused request WITH a counted partial render is
 * not an error by itself: recovery, then the pass runs once more with growth OFF (res->grow_rerun), and the submission's status is that run's (AGX_OK when it completed; a failing re-run ends with its own why);
 * else the send status. */
agx_status agx_gpu_submit_render(struct agx_gpu *g, const void *blob, size_t len, const agx_submit_limits *lim, uint32_t ms, struct agx_gpu_submit_res *res);
/* the same for the submitter's instance rc (agx_gpu_rctx_create made it and it is ready; rc NULL = agx_gpu_submit_render). A not ready instance is refused: AGX_EPOLICY, why NOT_READY.
 * The instance is swapped into g->rnd for the call (agx_gpu_rctx_enter / _leave): callers must not use g->rnd meanwhile. */
agx_status agx_gpu_submit_render_ctx(struct agx_gpu *g, struct agx_gpu_rctx *rc, const void *blob, size_t len, const agx_submit_limits *lim, uint32_t ms, struct agx_gpu_submit_res *res);


/* M2: the submission of a WDDM process. The memory the blob names is not a replay stage the core copied in: it is what dxgkrnl's paging buffers mapped into the process's tables
 * (core/agx_ptxlat.c recorded it in `vm`). That list is turned into the context's "staged" view for the duration of the call (extents translated back to the VAs the GPU reads:
 * the alias window's mappings count at their low VA), every check of the replay path (staged ranges, address words, render target size) is then made against it, and the staging is
 * dropped again. cache (may be NULL): called with phase 0 before the first kick with every staged extent (the CPU wrote them: clean), and with phase 1 after the job with every extent
 * (the GPU wrote the target: invalidate), or (PERF.md section 8, AGX_SUBMIT_FLAGS_INVAL_DEFER with CacheScope bit 2) with phase 2 = the same invalidate, which the glue may run later, before any CPU access
 * (it keeps the extents and runs them at the UMD's settle escape, a paging operation, an allocation's or the process's end). The extents are as recorded (VA, PA, bytes), the glue knows how to reach their memory.
 * [unv] never run: what the core's job path does for memory it did not stage itself (it only ever read the knobs and the VA checks in this repository, see test_m2) is a hardware question. */
typedef void (*agx_gpu_cache_fn)(void *ctx, const struct agx_vmap_ext *ext, unsigned n, int phase);
agx_status agx_gpu_submit_render_proc(struct agx_gpu *g, struct agx_gpu_rctx *rc, const struct agx_vmap *vm, agx_gpu_cache_fn cache, void *cache_ctx, const void *blob, size_t len, const agx_submit_limits *lim,
                                      uint32_t ms, struct agx_gpu_submit_res *res);

/* COMPUTE.md: the blob is one compute record (AGX_SUBMIT_FLAGS_COMPUTE); the job runs in the user context of rc (the process's mappings: vm as for agx_gpu_submit_render_proc). Refusals before anything
 * is sent: why NOT_READY / LATCHED / BLOB / NOMEM / STAGE / RANGE / GUARD; SEND; FAULT (AGX_EIO: a fault was counted, or the job was lost and the GPU recovered); HUNG (AGX_ETIMEDOUT). */
agx_status agx_gpu_submit_compute_proc(struct agx_gpu *g, struct agx_gpu_rctx *rc, const struct agx_vmap *vm, agx_gpu_cache_fn cache, void *cache_ctx, const void *blob, size_t len, const agx_submit_limits *lim,
                                       uint32_t ms, struct agx_gpu_submit_res *res);

/* M2R: TDR. The recovery of a hung job (dxgkrnl's DxgkDdiResetEngine / ResetFromTimeout): the level-2 handshake (agx_gpu_recover, the hang case of the compute path, hardware fact),
 * then every render instance (the device's own, and the live / parked ones of `pool`, may be NULL) is told its queue registration is gone, and the latch is cleared when THIS HANG alone set it
 * (g->latch_hung) or THIS FAULT alone set it (g->latch_fault, TDRDISP: a GPU fault / type-4 event of a job; the firmware's own recovery ran); a latch from another cause (an event 6 without a block,
 * S2+0x54 without S1+0x70) stays: those are not understood. Nothing is sent when the device is not ready or the SAPT latch is set.
 * The caller holds the submit gate (no core call in flight). [unv] on hardware: a render hang followed by level 2 (render page fault + recover + compute PASS is proven, #1123; a render hang + recover + render is not). */
enum agx_hang_why { AGX_HANG_NONE = 0, AGX_HANG_NOT_READY, AGX_HANG_SAPT, AGX_HANG_RECOVER_FAILED, AGX_HANG_FW_CRASHED /* SECRF F1: the firmware crashed in the ack (crash-log offer); no reset will come */ };
struct agx_gpu_hang_res {
    _Bool recovered, latch_cleared;
    enum agx_hang_why why;
    int rc;                  /* agx_gpu_recover's */
    uint32_t state_before;   /* the handshake state word when the recovery began */
    unsigned instances_reset;
};
void agx_gpu_hang_recover(struct agx_gpu *g, struct agx_gpu_rctx_pool *pool, struct agx_gpu_hang_res *res);

/* SECS2 (F3): the per-process cap. A process whose submissions latched the device AGX_LATCH_PROC_CAP times is refused (until its DestroyProcess) so one process cannot keep the
 * device latched; the latch itself stays device-wide. agx_latch_proc_note counts a submission result (res->latched_now) into *n; agx_latch_proc_refused is the gate before a submission. */
#define AGX_LATCH_PROC_CAP 3u
_Bool agx_latch_proc_refused(unsigned n);
void agx_latch_proc_note(unsigned *n, _Bool latched_now);
/* the latch kinds the WDDM worker clears with a level-2 recovery between requests (a hang latch is the TDR's) */
_Bool agx_gpu_latch_worker_owned(const struct agx_gpu *g);
/* ICACHE.md: devctl 0x33 for the three type values of user context ctx, each with the power-assert cookie and waited (agx_gpu_devctl_send); nothing when g->icache_inv_off */
void agx_gpu_icache_invalidate(struct agx_gpu *g, unsigned ctx);
/* PERF.md section 8: 1 when the render job of this blob skips the invalidate: IcacheSkip (g->icache_skip_same) and the blob says AGX_SUBMIT_FLAGS_CODE_SAME (a render blob) */
_Bool agx_gpu_icache_skip(const struct agx_gpu *g, const void *blob, size_t len);

#endif
