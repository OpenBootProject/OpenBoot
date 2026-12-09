// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* WDDM display-miniport glue for the agxkmd core. Compiled, linked and test-signed with the EWDK
 * (tools/win/build-agxkmd.sh; see README.md for the last build result); never run against hardware.
 *
 * Driver model: a Display-class, render-only KMD with zero children. The DCP coprocessor owns
 * scanout; the iBoot framebuffer is served by the separate display-only driver agxdod (dod/), not by this one. A KMDOD cannot host the GPU
 * (its DDI table has no allocation / paging / submit / fence path
 * the project notes §1.3-1.4) and the MCDM compute-only model forbids Present and declares
 * ComputeOnly, so no D3D graphics adapter (same page §1.2). A render-only Display-class adapter is
 * implied legal by DXGK_DRIVERCAPS.HybridDiscrete ("have no display outputs") and
 * D3DKMT_ADAPTERTYPE.RenderSupported without DisplaySupported (web-wddm.md §1.1, §1.4; all
 * [WEB, unaudited]). Whether DWM composes on such an adapter is UNRESOLVED (web-wddm.md
 * Unresolved #7).
 *
 * Apple facts (windows, registers, decode tables) carry their observation provenance; the observation labels are kept.
 * M1 (render-only adapter in the installed Windows): StartDevice decides BOOT / ATTACH / REFUSE (wddm/agx_life.c, the port of agxsys's detach / attach: the reserved range of the _DSM pair 6, the descriptor in it,
 * the guard words), then runs the shared device start of the core (agx_gpu_light_start: agx_gpu_setup, agx_gpu_bringup = the ladder agx_bringup_run, agx_gpu_after_ready) with BOTH firmware roles and the inputs of the
 * hardware-proven agxsys start, or agx_life_attach for a running firmware; the registry parameter StartMode (agx_wddm_aux.h) selects a stub start (0: nothing of the GPU is touched), the full start (1, default) or the
 * full start without jobs (2). StopDevice / RemoveDevice / Unload are the DETACH (agx_life_detach): both roles quiesced, the descriptor sealed in the reserved range; the next start attaches. Every step of DriverEntry,
 * AddDevice, StartDevice and Stop leaves its NTSTATUS in LastStep / LastStartFail under the service key (agx_trace). After a full start a 1 ms timer DPC polls both outboxes (agx_gpu_poll_rtkit, poll mode, Ruling D-14;
 * AGX UNRESOLVED(interrupts): dxgkrnl's interrupt path never ran on hardware), drains the firmware->host rings of both roles (agx_gpu_drain_both) and completes a pending devctl request (agx_submit_poll).
 * DxgkDdiQueryCurrentFence returns the last completed DMA-buffer fence (agx_dmafence, A8-L6; 0 until the completion source is known), never the devctl fence. Before the ladder StartDevice evaluates GPU0's _DSM through
 * DxgkCbEvalAcpiMethod (core/agx_dsm.h, , gap G-4): the table S1-A's SsdtAgx.c builds from the type-18 OPENBOOT_EXT_AGX record publishes (the same 9-region, 144-byte function-1 buffer and the b954166a
 * UUID, pinned by test_ssdt_agx.c); its handoff row feeds agx_handoff_init / agx_handoff_verify, its gfx-shared-l2 row feeds the shared-l2 pre-check, its pair 6 is the reserved range, and every row is logged (HWQ-A16
 * evidence). Any failure means "absent" and the handoff/shared-l2 stops of the ladder fire. StartDevice also computes the S1-B Windows-owned-RAM bound (dev.winram_top, core/agx_winram.h) and refuses a start without it.
 * The private channel for agxlog.exe is a control device created in DriverEntry (wddm/agx_wddm_aux.c), not a DDI.
 * AIC 450 stays out of the wanted interrupt set: step 5 is hardware-gated. */
#include <ntddk.h>
#include <dispmprt.h>
#include <ntstrsafe.h>

#include "agx.h"
#include "agx_bringup.h"
#include "agx_chan.h"
#include "agx_dsm.h"
#include "agx_crumb.h"
#include "agx_fwinit.h"
#include "agx_fwring.h"
#include "agx_gpu.h"
#include "agx_gpu_light.h"
#include "agx_gpudiag.h"
#include "agx_churn.h"
#include "agx_gpu_submit.h"
#include "agx_gbh.h"
#include "agx_burstfloor.h"
#include "agx_secnext.h"
#include "agx_handoff.h"
#include "agx_irq.h"
#include "agx_knob.h"
#include "agx_life.h"
#include "agx_m2.h"
#include "agx_mm.h"
#include "agx_mmmodel.h"
#include "agx_ptxlat.h"
#include "agx_segdesc.h"
#include "agx_os_wdm.h"
#include "agx_perfdata.h"
#include "agx_perfledger.h"
#include "agx_smct.h"
#include "agx_regs.h"
#include "agx_rtkit.h"
#include "agx_xdisp.h"
#include "agx_submit.h"
#include "agx_uat.h"
#include "agx_wddm_aux.h"
#include "agx_wdisp.h"
#include "agx_wext.h"
#include "agx_wflip.h" /* DISPLAY.md 10 (068): the flip service, DisplayFlipTest */
#include "agx_wavd.h"  /* AVD-WDDM.md B1: node 1 = the AVD video decoder (glue in agx_wavd.c, core in avd/) */
/* AVD-WDDM.md B1 part 2: the mirror's memory services (defined next to the cache hook) */
static void agx_wddm_avd_mm_lock(void *ctx);
static void agx_wddm_avd_mm_unlock(void *ctx);
static void agx_wddm_avd_cmo(void *ctx, uint64_t pa, uint64_t bytes);
static BOOLEAN agx_wddm_avd_pa_write(void *ctx, uint64_t pa, const void *src, uint32_t n);

#ifdef AGX_INIT_PROBE
/* The dedicated H2-INIT binary (S1-B2) returns from StartDevice right after the resource take and never runs the normal
 * armed/RTKit body below: the resulting unreachable code, unreferenced normal-path helpers and unused StartDevice locals are
 * by design, so the /W4 /WX warnings about them are off for this compile only (the pragma is allowed in wddm/, build.cmd).
 * The normal build (without the define) keeps every warning. */
#pragma warning(disable : 4101 4189 4505 4702)
#endif

#define AGX_WDDM_POOL_TAG 'xgaK'
/* 090: the P-LOG records kept for good (DriverEntry .. first light); the rest of the 80 is a ring of the newest lines (core/agx_logbuf.h ring_head) */
#define AGX_WDDM_LOG_RING_HEAD 40u

/* Poll mode (Ruling D-14, design 6.5): period of the outbox poll timer in ms. A Windows choice, not an Apple fact; the effective
 * period is also bounded by the system clock resolution (KeSetTimerEx). */
#define AGX_WDDM_POLL_PERIOD_MS 1

/* The one linear memory segment reported to VidMm. Per-context GPU VA is 43 bits (
 * com.apple. [PROVEN]). The base and size are driver policy; the range must not
 * overlap the firmware's own VA map, which is UNRESOLVED (settled by the observed behaviour
 * §16-17, shared-region layout; see kb-agx-open-items.md U-GPU-1). */
#define AGX_WDDM_SEGMENT_GPUVA_BASE 0x1000000000ull
#define AGX_WDDM_SEGMENT_SIZE 0x40000000ull

/* 090: the counters of the health line: interlocked increments on the paths, read and differenced by the poll DPC every AGX_WDDM_HEALTH_MS (one emitter at a time, emit_busy). The 088 display boot crawled
 * (guest time at about a tenth of the wall clock) and no line said whether interrupts, DPCs, submissions, context churn, flips or 2A copies were running; this line says it. */
#define AGX_WDDM_HEALTH_MS 2000u      /* a line every 2 s while anything moves */
#define AGX_WDDM_HEALTH_IDLE_MS 30000u /* and one every 30 s when nothing does */
#define AGX_WDDM_HEALTH_NMSG 5u        /* interrupt message numbers 0..3, 4 = any other */
struct agx_wddm_health_snap {
    LONG irq[AGX_WDDM_HEALTH_NMSG], irq_outbox, irq_gpu, irq_unclaimed, dpc_n, poll_n, submit, ctx_create, ctx_destroy, bind, unbind, proc_create;
    LONG64 dpc_100ns, poll_100ns, cmo_bytes, latch, vsync, copy2a, flips2b, route2a, frames, dbg_cut;
};
struct agx_wddm_health {
    volatile LONG irq[AGX_WDDM_HEALTH_NMSG], irq_outbox, irq_gpu, irq_unclaimed, dpc_n, poll_n, submit, ctx_create, ctx_destroy, bind, unbind, proc_create;
    volatile LONG64 dpc_100ns, poll_100ns, cmo_bytes;
    volatile LONG dpc_max_100ns; /* the longest adapter DPC since the last line (racy max: a lost update only lowers it) */
    volatile LONG emit_busy;
    ULONGLONG t_last;            /* interrupt time of the last line (100 ns), emitter only */
    struct agx_wddm_health_snap prev;
};

typedef struct agx_adapter {
    struct agx_gpu g; /* first: the irq callback casts agx_dev * (the first member of g) back to the adapter. S13a: the device state of the shared core (core/agx_gpu.h, the same struct the EL2 monitor
                       * runs): dev, uat, rtkit, fw, chans, handoff, bu, mm, the firmware->host rings of BOTH roles (fwr, fwr1; bound by agx_gpu_after_ready, drained only by the poll DPC: single
                       * consumer), the devctl request and fence (sub), the KSM queues and the render context */
    agx_os_wdm os;
    struct agx_regions regions; /* the _DSM region table (plan T19), absent unless GPU0's _DSM returned a well-formed 144-byte buffer */
    struct agx_wavd *avd;       /* AVD-WDDM.md B1: node 1 (VIDEO_DECODE); NULL = not reported (no B0 record, no firmware, AvdNode 0) */
    struct agx_dmafence dmafence; /* the DMA-buffer fence DxgkDdiQueryCurrentFence reports (A8-L6); agx_compl is not wired (A10-COMPL refusals), so it stays 0 */
    ULONG poll_ms;              /* period of poll_timer: AGX_WDDM_POLL_PERIOD_MS, or CompletionBackstopMs in CompletionMode 1 */
    KTIMER poll_timer;          /* poll mode (Ruling D-14): periodic, AGX_WDDM_POLL_PERIOD_MS, queues poll_dpc */
    KDPC poll_dpc;              /* agx_wddm_poll_dpc, DISPATCH_LEVEL */
    volatile LONG poll_on;      /* the timer is set; StopDevice cancels it and flushes the DPCs before the teardown */
    volatile LONG poll_last_st; /* last agx_rtkit_poll status, so a failing poll logs on change and not every tick */
    volatile LONG poll_events;  /* firmware event words the poll DPC handled; a count for the log, the drain does not depend on it (T7 F4) */
    volatile LONG drain_busy;   /* DPC: one instance at a time runs the fwring drain and agx_submit_poll (a tick can overrun onto another CPU) */
    struct agx_gpu_rctx_pool rpool; /* K2: the render instances of the DXGK contexts (core/agx_gpu.h: at most AGX_GPU_RCTX_PROVEN simultaneous, released = parked and reused); guarded by submit_busy */
    KSPIN_LOCK ctx_lock;        /* contexts task: the list of live DXGK contexts and the per-process slot reference counts (short, no calls out) */
    struct agx_wddm_context *ctx_head; /* every live context with a render slot or a stub, newest first */
    volatile LONG rel_pending;  /* bit k: the slot k lost its last owner while the device gate was taken: released by the next gate holder (agx_wddm_gate_enter / _leave) */
    volatile LONG refuse_seen; /* 026 RefuseSubmit counter */
    volatile LONG test_inject; /* TDRDISP runtime knob TestInject (one shot): 1 = fake hang, 2 = fake fault latch */
    volatile LONG fault_recoveries; /* TDRDISP: level-2 recoveries run by the worker after a fault latch */
    volatile LONG user_fault_kills; /* FAULTREC: contexts killed for a GPU page fault attributed to them (their process is refused from then on, the device stays up) */
    /* D3D11-PATH D.13: what AgxDdiSubmitCommandVirtual saw. A failing return is a device removal by dxgkrnl (dxgmms2 VidSchiSendToExecutionQueue: VidSchMarkDeviceAsError 0x13 + the packet's fence
     * completed), which looks to the UMD like a satisfied fence wait with its completion word still 0. */
    volatile LONG scv_n;          /* every call */
    volatile LONG scv_queued;     /* render requests queued for the submission thread */
    volatile LONG scv_empty;      /* contexts without a render instance (system / GDI / stub): completed or kept in fence order */
    volatile LONG scv_orphan;     /* of those: an application context whose slot reference was dropped (its device or process went first) */
    volatile LONG scv_err;        /* returned a failure status */
    volatile LONG scv_err_why;    /* the last failure: enum agx_scv_why, or 100 + n for the later ones (101 thread, 102 pool, 103 queue full) */
    volatile LONG scv_err_st;     /* its NTSTATUS */
    volatile LONG compl_refused;  /* completion words written for a request that was refused before the core (it advances so the UMD does not wait 10 s) */
    volatile LONG compl_miss;     /* completion words that could not be written (no extent at the word's VA, or the page could not be mapped) */
    volatile LONG compl_cookie_bad; /* D3D11-PATH D.15: the resolved page did not hold the UMD's cookie of that VA: NOT written (it is not the page the UMD reads) */
    volatile LONG sq_stuck_n, sq_kick_n, sq_stuck_logged; /* D3D11-PATH D.30: queue entries named stuck (> AGX_WDDM_STUCK_MS, once per fence), thread kicks, stuck lines logged */
    volatile LONG sq_stuck_fence, sq_stuck_why;            /* the last one named, and why (enum agx_subq_wait) */
    volatile LONG compl_own;      /* words written for a context with its own buffer (agx_ctx_priv.compl_va) */
    volatile LONG compl_legacy;   /* words written at the process's AGX_COMPL_VA (an old UMD) */
    struct agx_evring evr;        /* D3D11-PATH D.15: the SCV / completion events, a ring of their own (GPUDIAG prints it): the crumb ring held only ~8 s of DWM's context churn in 095d */
    volatile LONG evr_seq;
    volatile LONG submit_busy;  /* AgxDdiSubmitCommandVirtual, AgxDdiCreateContext and AgxDdiDestroyContext run core code (agx_gpu_submit_render_ctx, the pool), whose wait loops poll the outboxes and drain the rings themselves: the DPC does nothing meanwhile */
    volatile LONG fwr_stop_logged; /* DPC: a stopped fwring ring has been logged once */
    volatile LONG fwr_consumed; /* ring entries the drain consumed, for the log at StopDevice */
    volatile LONG submit_err_logged; /* DPC: an agx_submit_poll status other than OK/EAGAIN has been logged once */
    volatile LONG sapt_logged;  /* DPC: the latched SAPT fault block has been logged once */
    struct agx_irq_logmemo irq_log; /* DPC: the last "irq sources" line written (FR3 L-5); cleared in StartDevice, plain stores, log-only */
    ULONG nirqs;
    ULONG irq_roles;           /* bit per enum agx_irq_line_role found in _CRS */
    volatile LONG pending_irq; /* ISR -> DPC: bit per enum agx_irq_src, AGX_WDDM_PENDING_ASC_OUTBOX above them */
    DXGKRNL_INTERFACE dxgk;
    PDEVICE_OBJECT pdo;
    /* M1: life cycle (core/agx_attach.c through wddm/agx_life.c), parameters, the control channel */
    struct agx_life life;      /* BOOT / ATTACH decision, descriptor, detach state */
    struct agx_params prm;     /* registry parameters of this start (agx_wddm_aux.h) */
    KMUTEX job_mutex;          /* held for a rerun and for a stop: a stop waits for the job, a rerun never waits (try-acquire, STATUS_DEVICE_BUSY) */
    volatile LONG rerun_busy;
    ULONG rerun_n;
    _Bool stub_start;          /* StartMode 0: nothing of the GPU was touched */
    /* m1b memory model (MEMORY-MODEL.md "Implementation m1b") */
    struct agx_mm_model mm;    /* the MemModel of this start (the effective one: see g_mm_registered) */
    struct agx_pblog pblog;    /* paging-buffer log counters */
    KMUTEX mm_mutex;           /* serialises the paging DDIs (BuildPagingBuffer, CreateProcess / DestroyProcess, allocations) */
    void *seg_raw;             /* MmAllocateContiguousMemorySpecifyCache result (segment 1's backing, freed at stop) */
    void *seg_va;              /* the 64 KB-aligned start inside it */
    uint64_t seg_pa, seg_bytes;
    struct agx_xl_seg xseg[1];
    unsigned nxseg;
    struct agx_wddm_process *sys_proc; /* the system (paging) process: the CPU-only software table */
    volatile LONG64 pb_cmo_bytes;
    volatile LONG pb_fill_n, pb_xfer_n, pb_vfill_n, pb_vxfer_n; /* ZEROFILL: paging operations executed (counted at the case) */
    volatile LONG pb_logged_only, pb_refused, fence_logged, alloc_logged, qai_logged, perf_logged, telem_logged;
    ULONGLONG smc_dump_t;
    /* Task Manager part 2 (TASKMGR.md): live CreateAllocation bytes / count of segment 1 as this driver sees them, to be read against VidMm's Dedicated Usage / Total Committed counters (logged by the adapter perf query) */
    volatile LONG64 alloc_live_bytes, alloc_live_logged;
    volatile LONG alloc_live_n, alloc_live_logs;
    /* M2: asynchronous submissions. SubmitCommandVirtual copies the UMD's blob into agx_subq and returns; one system thread runs the core's (blocking) submit and tells dxgkrnl; a timer DPC is the watchdog. */
    struct agx_subq sq;        /* guarded by sq_lock */
    KSPIN_LOCK sq_lock;
    KEVENT sq_event;           /* a request was queued / stop */
    KTIMER sq_timer;           /* watchdog tick */
    KDPC sq_dpc;
    PKTHREAD sq_thread;
    volatile LONG sq_state;    /* 0 = not started, 1 = starting, 2 = running */
    /* DISPLAY.md 8 (055): DMA_COMPLETED in fence order. fence_order (per start: DisplayMode 1, or FenceInOrder 1) queues an empty submission (system / GDI context) behind the render requests still
     * queued, running or being reported (sq_rep, under sq_lock) instead of completing it at once; the thread reports it after them (blob NULL = no GPU work). */
    BOOLEAN fence_order;
    LONG sq_rep;               /* guarded by sq_lock: the thread has finished a request and not yet told dxgkrnl */
    volatile LONG fence_queued_n, fence_queued_logged;
    volatile LONG sq_stop;
    volatile LONG sq_logged;
    volatile LONGLONG t_ddi;   /* 028: QPC at the SubmitCommandVirtual queue push (latency instrumentation) */
    volatile LONG lat_logged;
    struct agx_perfmon pm;     /* PERF.md section 10: the per-job perf read-out (PerfLog) and the thermal back-off (PerfTempC) */
    uint32_t perf_last_state;  /* the state of the last perfdata line (PerfLog: one line per change) */
    volatile LONG perf_change_logs;
    PKTHREAD ptr_thread;       /* PERF.md section 10.10: the PerfTrace sampler (NULL = not running) */
    KEVENT ptr_stop;
    volatile LONG ptr_jobs;    /* completed submissions (every one, counted before the PerfLog / PerfTempC test) */
    LONGLONG lat_enter, lat_ret, lat_thr, lat_rep0, lat_rep1;
    struct agx_gpu_job_res lat_job;
    uint64_t lat_c0k0, lat_c0k1, lat_c1k0, lat_c1k1, lat_c0b, lat_c1b; /* PERF.md: the cache hook's phases of the last submission (agx_gpu_submit_res c0_* / c1_*) */
    uint32_t lat_scoped, lat_recs; /* INTEGRATION.md 029: the phases followed the range table (render, CacheScope bit 1); compute records of the blob (ComputeBatch) */
    uint64_t lat_ick0, lat_ick1;   /* PERF.md section 8: the icache devctls of the last render job (agx_gpu ic_k0 / ic_k1, 0 = skipped) */
    uint32_t lat_deferred;         /* PERF.md section 8: its invalidate was deferred (AGX_SUBMIT_FLAGS_INVAL_DEFER) */
    /* NATIVE-PERF S0 (registry / runtime knob PerfLedger, core/agx_perfledger.h): the per-process ledger (pl, guarded by pl_lock: the sq thread adds, the poll DPC / DestroyProcess read and print), the
     * kick record of the job just run (pl_kl, taken under the submit gate; pl_kl_new = it is of THIS job: agx_kicklat jobs moved), lat_fresh (1 = the lat_* words above belong to the request in flight:
     * a refused request leaves the previous job's) and the previous health window's busy reading */
    struct agx_pl pl;
    KSPIN_LOCK pl_lock;
    struct agx_kicklat pl_kl;
    uint32_t pl_kl_jobs;
    BOOLEAN pl_kl_new;
    volatile LONG lat_fresh;
    struct agx_gbh gbh;            /* R29(b) (GpuBusyHint, core/agx_gbh.h): what the monitor was told; touched only by the submission thread (and StartDevice before it runs) */
    struct agx_bf bf;              /* BURSTFLOOR K3 (core/agx_burstfloor.h): the burst floor state; touched only by the submission thread (and StartDevice before it runs) */
    volatile LONG bf_reset;        /* BURSTFLOOR: a PerfFloorRt knob write / a recovery ran under the policy: the next job writes the burst floor again (the empty-queue drop is kept, GPUBURST-REVIEW) */
    LONG gbh_probe;                /* 0 = not probed, 1 = the monitor answered the probe, 2 = it did not (nothing is ever sent then) */
    ULONGLONG pl_t_emit;           /* interrupt time (100 ns) of the last ledger print, poll DPC only */
    uint64_t pl_busy_prev;         /* g.busy.ticks at the last health line */
    BOOLEAN pl_busy_ok;            /* pl_busy_prev is a baseline */
    BOOLEAN gf_floor_written;      /* GPUFLOOR: cfg+0xec was written non-zero (a knob back at 0 then writes the 0) */
    /* PERF.md section 8 (CacheScope bit 2): the invalidates the core handed over as phase 2, run at the UMD's settle escape, before a paging operation, an allocation's destruction and a
     * process's end (so every PA here is still the memory of the extent it was recorded for). Guarded by defer_lock; full = the extent is invalidated at once */
    KSPIN_LOCK defer_lock;
    struct agx_vmap_ext defer[32];
    unsigned defer_n;
    volatile LONG defer_settles, defer_runs, defer_full;
    /* NP-S1 (LazyInval bit 0): the invalidates NOT run after a job because the extent belongs to a CpuVisible 0 allocation (nobody maps it for the CPU). Kept one entry per extent (guarded by
     * defer_lock) so they can run when the memory may be reused: at the destruction of a GPU-only allocation, and at a paging FILL / TRANSFER / residency notice that overlaps them. A full list runs
     * the invalidate at once (the old behaviour). Counters: owed_skips = jobs' extents not invalidated, owed_runs = extents run later, owed_full = list full */
    struct agx_vmap_ext owed[32];
    unsigned owed_n;
    volatile LONG owed_skips, owed_runs, owed_full, defer_range_skips;
    volatile LONG scv_flip_empty;  /* 140b: present / flip packets without UMD work, completed empty (the first 8 logged) */
    volatile LONG defer_pb_skips;  /* PERF.md section 13 (BusyCache bit 0): BuildPagingBuffer calls that did not settle */
    /* M2R: TDR. tdr_hold: a reset runs, the thread takes no request. eng_hung: a core call returned 'no stamps' (QueryEngineStatus answers Responsive 0). preempt_*: a PreemptCommand waits for the engine to drain (sq_lock). */
    volatile LONG tdr_hold, eng_hung;
    /* firmware-side hang diagnostics (core/agx_gpudiag.h): the report taken at the last hang BEFORE the reset, kept for agxlog -g --hang (IOCTL_AGXSYS_GET_GPUSTATE which 1); diag_busy = a writer or a reader is in it */
    /* FWREC2.md Q3: a ring of AGX_DIAG_KEEP reports: slot 0 keeps report #1 (the firmware side before the FIRST reset) for the whole driver instance, slots 1.. the newest
     * others (report #n, n >= 2, in slot 1 + (n - 2) % (AGX_DIAG_KEEP - 1)); diag_len / diag_fence / diag_no per slot (diag_no 0 = empty) */
    char diag_hang[AGX_DIAG_KEEP][AGX_DIAG_BYTES];
    ULONG diag_len_k[AGX_DIAG_KEEP], diag_fence_k[AGX_DIAG_KEEP], diag_no[AGX_DIAG_KEEP];
    ULONG diag_n, diag_fence;
    volatile LONG diag_busy;
    struct agx_churn churn;     /* render-context churn telemetry (core/agx_churn.h), guarded by ctx_lock; printed by agxlog -g and, in a storm, once a second in the log */
    BOOLEAN preempt_pending;
    UINT preempt_fence, preempt_node, preempt_engine;
    volatile LONG tdr_resets, tdr_failed, tdr_inject_left;
    /* TDR-0x116.md: the adapter-reset budget (core agx_tdrb, under tdrb_lock): one entry per DxgkDdiResetFromTimeout; while it holds, agx_wddm_run_req completes every request without running */
    KSPIN_LOCK tdrb_lock;
    struct agx_tdrb tdrb;
    volatile LONG tdrb_held, tdrb_held_logged;
    uint64_t tdr_engine_ms; /* when the last DxgkDdiResetEngine returned (0 = never): the ResetFromTimeout line says how long after it dxgkrnl escalated */
    /* ICACHE.md section 3: 1 = the GPU is LOST (a recovery failed in ResetFromTimeout, or a SAPT fatal): no request reaches the core any more (each is completed at once without running, its completion
     * word advanced), CreateContext fails (the apps see DXGI_ERROR_DEVICE_REMOVED 0x887a0005), the reset DDIs return success so dxgkrnl never bugchecks 0x116 for us. Cleared only by a new driver instance. */
    volatile LONG gpu_lost, lost_dropped;
    volatile LONG esc_wait; /* SECFIX1 F9: the 'AGXW' waiter of an escape that names no process */
    volatile LONG tlbinv_logged; /* TLB.md: TlbInvAll log lines so far */
    /* STALL.md: submissions refused by the core (the job never reached the firmware; dxgkrnl was told COMPLETED, the UMD's completion word did not move when nothing was mapped) */
    volatile LONG refused_n, refused_stage_n, refused_last_fence, refused_last_why, ctx_pool_refused;
    volatile LONG ctx_gate_waited, ctx_gate_refused; /* TDRCTX.md: CreateContexts that waited for the submit gate / gave up after AGX_WDDM_CTX_GATE_MS */
    enum agx_submit_why last_why; /* TLB.md section 7: the why / new type-4 events of the request the submission thread just ran (only that thread writes and reads them) */
    agx_submit_status last_vstatus; /* KREJ: the validator's verdict of that request (res.vstatus) and the record it stopped at, for the REFUSED line */
    unsigned last_failed_pass;
    volatile LONG refused_vstatus_n[32]; /* KREJ: why-BLOB refusals by vstatus (GPUDIAG submit: blob_by_vstatus) */
    volatile LONG refused_last_vstatus;
    uint32_t last_new_faults;
    BOOLEAN last_user_fault; /* FAULTREC: the request just run was killed by an attributed GPU page fault */
    /* agx-p1: the extent tables of the processes grow from nonpaged pool (vmap_al); the submission thread stages from its own snapshot (sq_snap, copied under mm_mutex, only that thread uses it),
     * so a request no longer carries a whole table and the copy is n entries, not the table's size */
    struct agx_vmap_alloc vmap_al;
    struct agx_vmap sq_snap;
    AGX_WDISP disp; /* DISPLAY.md stage 2A: the source, the panel child, the flip latch and the vsync thread (wddm/agx_wdisp.c); disp.on = 0 is the render-only adapter of before */
    struct agx_wddm_health hl; /* 090: the counters of the periodic health line (agx_wddm_health_tick) */
} AGX_ADAPTER;

/* 140c: the render marks of the submission queue (DISPLAY.md 12.3 frame fence), lock-free: aligned 64-bit loads of counters only written under sq_lock */
static void agx_wddm_render_marks(AGX_ADAPTER *a, UINT64 *in, UINT64 *out)
{
    *in = (UINT64)ReadNoFence64((volatile LONG64 *)&a->sq.n_render_in);
    *out = (UINT64)ReadNoFence64((volatile LONG64 *)&a->sq.n_render_out);
}

static void *agx_wddm_vmap_alloc(void *ctx, size_t bytes)
{
    UNREFERENCED_PARAMETER(ctx);
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes, AGX_WDDM_POOL_TAG);
}

static void agx_wddm_vmap_free(void *ctx, void *p, size_t bytes)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(bytes);
    ExFreePoolWithTag(p, AGX_WDDM_POOL_TAG);
}

static PDRIVER_OBJECT g_drv;        /* DriverEntry's driver object, for the control-device hook */
static unsigned g_disp_registered; /* DISPLAY.md: DisplayMode was 1 at DriverEntry: the display DDIs are in the table and DisableAutoAcpiPostDeivce was written 0 (this adapter may be the POST device) */
static unsigned g_mm_registered; /* the MemModel DriverEntry saw: the GpuMmu DDIs are in the table only when it was 1 or 2 */
static unsigned g_mpo3_registered; /* MPO3.md: DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3 is in the table (every DisplayMode 3 start; DisplayMpo3 0 no longer removes it, MPO3NULL) */
static AGX_ADAPTER *volatile g_adapter; /* the one adapter (render-only, one ACPI node): DxgkDdiUnload stops it if a RemoveDevice never came */
#define AGXKMD_BUILD_TAG_DEFAULT "m1-001"
#ifndef AGXKMD_DRIVERVER
#define AGXKMD_DRIVERVER "unstamped"
#endif
#ifndef AGXKMD_BUILD_TAG
#define AGXKMD_BUILD_TAG AGXKMD_BUILD_TAG_DEFAULT
#endif

/* ISR -> DPC: the gfx-asc outbox line (AIC 2800) is up, the mailbox needs draining. Above the 8 sgx source bits. */
#define AGX_WDDM_PENDING_ASC_OUTBOX (1L << 8)

/* The interrupt roles the Windows driver wants in _CRS are AGX_IRQ_ROLES_WANTED (core/agx_irq.h): sgx 2463 MCW, 2465 SAPT; gfx-asc
 * 2800 outbox not empty. The RTBuddy-FW page's minimum plan (the observed behaviour:756 [INFERRED
 * plan]) also lists sgx 450 (idx 4, ring drain); it is left out: gives its only acknowledgement, the
 * ring read-index store (header+0x00 of each firmware->host ring header, DMB then a u32 store, [PROVEN at byte level]), but not which headers
 * form a role's ring set, their slot counts or the entry handling, and what asserts the line is UNRESOLVED (INFERRED: ring state), so an
 * enabled 450 that the ISR cannot identify or lower would storm (core/agx_irq.h has the full reasoning). The firmware event word on ep 0x20
 * already reaches the DPC through the 2800 mailbox path (agx_rtkit gfx_events). 2806 and 2448..2451 are not created on this Mac and
 * must not be listed (:743, :747).
 * gfx-asc 2797 (inbox empty) is NOT wanted and must NOT be in _CRS: every AIC line on T6050 is level-triggered and 2797 is
 * asserted for as long as the inbox is empty, i.e. permanently when idle; it has no host-writable device gate (INBOX0_CTRL
 * bit 0 is not one), so macOS keeps it masked at the AIC except while a sender is blocked (
 * [PROVEN]). This ISR never claims it, so a connected 2797 would storm the
 * CPU. The same holds for 2798, whose role is UNRESOLVED (:497-500), and 2799. The ACPI node is OpenBoot's job; the
 * requirement is in README.md ("Interrupt lines"). */
#define AGX_WDDM_IRQ_ROLES_WANTED AGX_IRQ_ROLES_WANTED

/* OUTBOX0_CTRL bit 0 policy (agx_dev.asc_outbox_late). 0 = macOS order, the bit is set by agx_asc_start before the RTKit
 * handshake ( [PROVEN]); the polled bring-up is the one thing the observation does not show working with the bit clear.
 * 1 = clear through bring-up and set at the hand-off. Residual of 0: from agx_asc_start until the hand-off the outbox line is
 * up whenever a firmware word is pending and the ISR answers FALSE; that is harmless only while the platform keeps AIC 2800
 * masked until dxgkrnl connects the interrupt, which is not something this driver can check (README, "Interrupt lines"). */
#define AGX_WDDM_OUTBOX_LATE 0

/* ---- resources ---------------------------------------------------------------------------- */

/* Two accepted _CRS forms.
 *  - One window (Ruling D-4, the form OpenBoot's GPU0 node lists): one memory descriptor of length AGX_GFX_WIN_LEN (0x3fdc000) at
 *    the GPU window. The gfx-asc core, its RVBAR block, the Fender window and the GFX PMGR words all lie inside it (agx_regs.h
 *    AGX_OFF_* and their _Static_asserts, plain arithmetic on the ADT bases [PROVEN]), so asc_base = gfx_base + AGX_OFF_ASC_GFX.
 *  - The older length-matched form (an earlier SSDT): GPU window, gfx-asc core 0x88000, Fender 0x177000 and RVBAR 0x8 as separate
 *    descriptors, told apart by length because their order in _CRS is not fixed. A separately listed gfx-asc window wins over the
 *    derived base. Every window is mapped; the core addresses registers by PA, the window table finds the mapping (lengths:
 *    agx_regs.h). */
static NTSTATUS agx_wddm_take_resources(AGX_ADAPTER *a, PCM_RESOURCE_LIST list)
{
    agx_os *os = &a->os.os;
    PCM_PARTIAL_RESOURCE_LIST prl;

    if (!list || list->Count == 0) {
        agx_log(os, "no translated resources: the ACPI node needs _CRS memory + interrupt\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    prl = &list->List[0].PartialResourceList;
    /* FR2-R1 fix1 (M-1): the interrupt index of this walk starts at 0 on every StartDevice, not where the last one ended */
    a->nirqs = 0;
    a->irq_roles = 0;
    for (ULONG i = 0; i < prl->Count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &prl->PartialDescriptors[i];
        switch (d->Type) {
        case CmResourceTypeMemory: {
            uint64_t pa = (uint64_t)d->u.Memory.Start.QuadPart;
            uint64_t len = d->u.Memory.Length;
            if (a->prm.mmio_mode == 0 && a->prm.start_mode == 0) {
                /* m1d: no window is mapped, so no GPU register can be read or written by anything in this start (every access finds no window and is counted, see StopDevice) */
                agx_crumb("take_resources: window pa 0x%llx len 0x%llx NOT mapped (MmioMode 0)", (unsigned long long)pa, (unsigned long long)len);
                agx_log(os, "window PA 0x%llx len 0x%llx: NOT mapped (MmioMode 0, StartMode 0)\n", (unsigned long long)pa, (unsigned long long)len);
            } else {
                agx_crumb("take_resources: map window pa 0x%llx len 0x%llx", (unsigned long long)pa, (unsigned long long)len);
                if (agx_os_wdm_map(&a->os, pa, len) != AGX_OK)
                    return STATUS_INSUFFICIENT_RESOURCES;
                agx_log(os, "window PA 0x%llx len 0x%llx\n", (unsigned long long)pa,
                        (unsigned long long)len);
            }
            if (len == AGX_GFX_WIN_LEN) {
                a->g.dev.gfx_base = pa;
                a->g.dev.gfx_len = len;
            } else if (len == AGX_ASC_GFX_LEN) {
                a->g.dev.asc_base = pa;
            } else if (len != AGX_GFX_FENDER_WIN_LEN && len != AGX_ASC_GFX_RVBAR_LEN) {
                agx_log(os, "unexpected window length 0x%llx, mapped but unused\n",
                        (unsigned long long)len);
            }
            break;
        }
        case CmResourceTypeInterrupt: {
            /* R-1: the role comes from the descriptor's index among the _CRS interrupts (0 outbox, 1 MCW, 2 SAPT: SsdtAgx.c emits the vGIC SPIs
             * 140 / 141 / 142 in that order and test_ssdt_agx.c pins it), not from the vector value: that is not an AIC number. The vector is
             * read as an AIC number only to refuse a line that must not be wired. That the order of _CRS survives in the translated list is
             * INFERRED; the log line below is what shows it (README, "Interrupt lines"). */
            enum agx_irq_line_role role = agx_irq_crs_classify(a->nirqs, (uint32_t)d->u.Interrupt.Vector);

            a->nirqs++;
            agx_log(os, "interrupt index %lu vector %lu level %lu role %d\n", a->nirqs - 1, d->u.Interrupt.Vector, d->u.Interrupt.Level, (int)role);
            if (role == AGX_IRQ_LINE_NOT_CREATED)
                agx_log(os, "vector %lu is masked on this Mac (has-kf / interrupts-valid); it should not be in _CRS\n",
                        d->u.Interrupt.Vector);
            else if (role == AGX_IRQ_LINE_ASC_INBOX_EMPTY)
                agx_log(os, "vector %lu (gfx-asc inbox empty) is a level line asserted whenever the inbox is idle and this ISR does "
                            "not claim it: it must not be in _CRS, expect an interrupt storm\n",
                        d->u.Interrupt.Vector);
            else if (role == AGX_IRQ_LINE_SGX_RING_DRAIN)
                agx_log(os, "vector %lu (sgx idx4 ring drain) has no status register or ack in the observation and this ISR cannot identify or "
                            "lower it: it must not be in _CRS, expect an interrupt storm if it asserts\n",
                        d->u.Interrupt.Vector);
            else if (role != AGX_IRQ_LINE_NONE)
                a->irq_roles |= 1u << role;
            break;
        }
        default:
            agx_log(os, "resource type %u ignored\n", d->Type);
            break;
        }
    }
    if (a->g.dev.gfx_base && !a->g.dev.asc_base) {
        /* one-window form (Ruling D-4): the gfx-asc core is a fixed sub-block of the GPU window */
        a->g.dev.asc_base = a->g.dev.gfx_base + AGX_OFF_ASC_GFX;
        agx_log(os, "one GPU window: gfx-asc at window + 0x%x = 0x%llx\n", (unsigned)AGX_OFF_ASC_GFX,
                (unsigned long long)a->g.dev.asc_base);
    }
    if (a->g.dev.gfx_base && a->g.dev.asc_base != a->g.dev.gfx_base + AGX_OFF_ASC_GFX) {
        /* a separately listed 0x88000 window that is not the gfx-asc core (gfx1-asc has the same length, agx_regs.h) would make the core
         * drive the role-1 coprocessor: refuse (T13 review L1) */
        agx_log(os, "gfx-asc window 0x%llx is not GPU window 0x%llx + 0x%x: wrong _CRS\n", (unsigned long long)a->g.dev.asc_base,
                (unsigned long long)a->g.dev.gfx_base, (unsigned)AGX_OFF_ASC_GFX);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (a->g.dev.gfx_base != AGX_GFX_WIN_BASE || a->g.dev.asc_base != AGX_ASC_GFX_BASE)
        agx_log(os, "windows differ from the observation (gfx 0x%llx asc 0x%llx)\n",
                (unsigned long long)a->g.dev.gfx_base, (unsigned long long)a->g.dev.asc_base);
    if (!a->g.dev.gfx_base) {
        agx_log(os, "GPU window (length 0x%llx) missing from _CRS\n", (unsigned long long)AGX_GFX_WIN_LEN);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    /* Three lines are wanted (AGX_WDDM_IRQ_ROLES_WANTED); one is enough to start because the mailbox is polled
     * during bring-up. How OpenBoot's vGIC/DSDT presents the lines is UNRESOLVED. */
    if (a->nirqs == 0) {
        agx_log(os, "no interrupt in _CRS\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if ((a->irq_roles & AGX_WDDM_IRQ_ROLES_WANTED) != AGX_WDDM_IRQ_ROLES_WANTED)
        agx_log(os, "interrupt roles found 0x%lx, wanted 0x%x (MCW, SAPT, ASC outbox)\n",
                a->irq_roles, AGX_WDDM_IRQ_ROLES_WANTED);
    return STATUS_SUCCESS;
}

/* ---- bring-up (core ladder) ---------------------------------------------------------------- */

/* Interrupts that reached the ISR before the firmware's ready word (agx_rtkit_isr_gate). The ISR touches nothing then, and
 * every AIC line is level-triggered ( [PROVEN]), so a line that stays asserted would starve a poller on the same
 * CPU; the count is the evidence for the maintainer (PASSIVE_LEVEL). With the macOS-order gate (AGX_WDDM_OUTBOX_LATE 0) the
 * outbox line can be the cause (it is up while a firmware word is pending); with the late gate only an sgx line can be, and
 * 2463/2465 cannot assert before ready . */
static void agx_wddm_log_early_irqs(AGX_ADAPTER *a, const char *where)
{
    uint32_t early = agx_rtkit_early_isr_count(&a->g.dev);

    if (early)
        agx_log(a->g.dev.os, "%u interrupt(s) arrived before the firmware was ready (%s); the ISR left them unclaimed\n",
                (unsigned)early, where);
}

#ifdef AGX_INIT_PROBE /* S13a: the normal build starts through agx_gpu_light_start (agx_gpu_setup + agx_gpu_bringup + agx_gpu_after_ready); only the dedicated init-probe binary still wires the ladder by hand */
/* The ladder's inputs (core/agx_bringup.h). The order, the chip decode (agx_chip_decode
 * [PROVEN]), the firmware VAs (slot-2 kext gart ranges 8/9, plan AU4-4), the ring table and the fw_live point (Ruling D-11) all
 * live in the core now; the glue supplies the structs, the CPU page-mapping hooks (iBoot's GPTBAT page for agx_uat_attach, the GFX
 * handoff region for agx_handoff_init / agx_handoff_verify) and AgxArmed. The handoff region comes from the _DSM region table
 * (agx_wddm_fetch_regions, run just before the ladder); absent (pa/size 0) the ladder now stops at "agx_handoff_init"
 * (AGX_EUNRESOLVED: a non-Apple boot must describe the region, RTB-FW:811). */
static void agx_wddm_bringup_inputs(AGX_ADAPTER *a, _Bool armed)
{
    struct agx_bringup *b = &a->g.bu;
    b->dev = &a->g.dev;
    b->uat = &a->g.uat;
    b->rtkit = &a->g.rtkit;
    b->fw = &a->g.fw;
    b->chans = &a->g.chans;
    b->handoff = &a->g.handoff;
    b->map_phys = agx_os_wdm_map_phys;
    b->unmap_phys = agx_os_wdm_unmap_phys;
    b->armed = armed;
    b->logbuf = agx_logbuf_armed(&a->os.logbuf) ? &a->os.logbuf : NULL; /* H2-INIT6 P-LOG, NULL when not armed */
    /* plan AU4-4: fw.params.va8_base / va9_base stay 0 (the gart record bases); fw.params.shl2_pa / shl2_size come from the _DSM table
     * (agx_wddm_fetch_regions); fw.params.shl2_write_ok is set by the init-probe start from its compiled-in consent (agx_wddm_init_probe_start) and
     * bu.rtkit_buf_flags stays 0: the init probe never starts the ASC (the owner switches of the pre-S13a start are gone) */
    a->g.dev.asc_outbox_late = AGX_WDDM_OUTBOX_LATE;
}
#endif /* AGX_INIT_PROBE */

/* StopDevice and a failed StartDevice. agx_bringup_teardown first: the outbox disarm (ISR and DPC quiet), agx_chan_fini, and the
 * firmware buffers unmapped and freed only while the firmware never went live; it never calls agx_power_off (Ruling D-6). Then the
 * glue's own resources:
 *  - coherent blocks (UAT tables, RTKit buffers, anything the core left): released only if uat.fw_live is clear. Once the ASC may
 *    have run, the firmware may still read them and no TLB invalidate is known to reach the GPU (K-02/K-03), so they are kept
 *    (Ruling D-11, a deliberate leak, per boot: RemoveDevice frees only the adapter pool block, never the contiguous block); a block the core marked with agx_os.keep_coherent (the L3 page of a
 *    shared-L2 entry that was overwritten after the driver's store, agx_uat.c slot2_map) is kept in either case, agx_os_wdm_free_all
 *    skips it (A9-L1);
 *  - register windows: unmapped only if the ISR is quiet, i.e. the outbox is not armed after the teardown (a disarm the interrupt
 *    lock refused leaves it armed; an ISR that is still connected reads the windows, and a leak beats a fault at DIRQL).
 * The poll timer must already be cancelled and its DPCs flushed (agx_wddm_poll_stop). PASSIVE_LEVEL. */
static void agx_wddm_tear_down(AGX_ADAPTER *a)
{
    agx_bringup_teardown(&a->g.bu);
    /* the disarm gives up after AGX_RTKIT_DISARM_WAIT_US with a DPC still inside the drain; every queued DPC (dxgkrnl's interrupt DPC
     * included) is flushed before a window can go (T13 review L3). PASSIVE_LEVEL. */
    KeFlushQueuedDpcs();
    agx_wddm_log_early_irqs(a, "at teardown");
    if (a->g.uat.fw_live)
        agx_log(&a->os.os, "teardown: firmware live, %u coherent block(s) kept (Ruling D-11)\n", a->os.nallocs);
    else
        agx_os_wdm_free_all(&a->os);
    if (agx_rtkit_rx_armed(&a->g.dev)) {
        agx_log(&a->os.os, "teardown: windows left mapped, the ISR could not be disarmed\n");
        return;
    }
    agx_os_wdm_unmap_all(&a->os);
    agx_os_wdm_persist_unmap(&a->os); /* the reserved range of a start that mapped it and then failed (no-op otherwise) */
}

/* ---- poll mode (Ruling D-14) ---------------------------------------------------------------- */

/* A ring the drain stopped (protocol error: write index out of range, type outside the ring's mask, malformed type-1): which one and how
 * far it got. DPC, DISPATCH_LEVEL, once per adapter. AIC 450 stays unwanted either way (agx_fwring_ready is false). */
static void agx_wddm_log_fwring_stop(AGX_ADAPTER *a)
{
    for (unsigned i = 0; i < AGX_FWR_COUNT; i++) {
        const struct agx_fwring *r = &a->g.fwr.ring[i];

        if (r->stopped)
            agx_log(&a->os.os, "fwring: ring %u stopped after %u entries, %u protocol error(s); not drained again until the next bind\n", i,
                    (unsigned)r->consumed, (unsigned)r->proto_err);
    }
}

/* Timer DPC, DISPATCH_LEVEL, every AGX_WDDM_POLL_PERIOD_MS once agx_bringup_run returned AGX_OK. agx_rtkit_poll takes the same path
 * as the ISR (agx_rtkit_isr_pull inside agx_os.sync_isr = DxgkCbSynchronizeExecution, legal at <= DISPATCH_LEVEL) and then the DPC
 * drain under the one-DPC claim, so this DPC, a second instance of it on another CPU and the interrupt DPC never both consume
 * (design 6.5: no new concurrency rule). A failing status is logged when it changes, not on every tick.
 * Then, unconditionally (T7 review F4: not triggered by the poll's own event count, which counts only what that call handled): the
 * firmware->host ring drain and the completion of a pending devctl request. agx_fwring has one consumer and agx_submit_poll must be the
 * only poller of a pending request (agx_submit.h), and a tick that overruns can start a second instance of this DPC on another CPU, so a
 * busy flag lets one instance at a time run both; the other skips them for this tick. */
/* 090: the health line (AGX_WDDM_HEALTH_MS): rates per second over the window since the last line, from the counters of struct agx_wddm_health and the display's own (AGX_WDISP). DISPATCH_LEVEL (the poll
 * DPC), one emitter at a time; two agx_log lines, each within the 183 bytes of a P-LOG record, and no word the quiet DbgPrint filter takes for a failure. */
static LONG agx_wddm_hl_rate(LONG64 d, ULONGLONG ms)
{
    return ms == 0 ? 0 : (LONG)(d * 1000 / (LONG64)ms);
}

/* D3D11-PATH D.30: the submission queue per DXGK context (what runs, what waits, on what, since when). Any IRQL <= DISPATCH (the poll DPC's health tick, the GPUDIAG escape). 0 before the thread
 * started (the lock is initialised there). */
static unsigned agx_wddm_queue_states(AGX_ADAPTER *a, struct agx_subq_ctxstate st[AGX_SUBQ_MAX], unsigned *entries)
{
    const uint64_t now = (uint64_t)(KeQueryInterruptTime() / 10000u);
    KIRQL irql;
    unsigned n;

    *entries = 0;
    if (a->sq_state != 2)
        return 0;
    KeAcquireSpinLock(&a->sq_lock, &irql);
    n = agx_subq_ctx_states(&a->sq, now, a->tdr_hold != 0, st);
    *entries = a->sq.n;
    KeReleaseSpinLock(&a->sq_lock, irql);
    return n;
}

/* D3D11-PATH D.30: with every health line. 107 read 'submits/s 0' (an integer rate, and it counts DdiSubmitCommandVirtual calls, not runs) as 'nothing runs': this line says what ran and what waits. */
static void agx_wddm_queue_log(AGX_ADAPTER *a)
{
    struct agx_subq_ctxstate st[AGX_SUBQ_MAX];
    unsigned entries = 0;
    const unsigned n = agx_wddm_queue_states(a, st, &entries);

    agx_log(&a->os.os, "agxkmd: queue: %u entr%s in %u context(s); pushed %lld ran %lld; stuck %ld (last fence %ld waits on %s) kicks %ld; tdr_hold %ld\n", entries, entries == 1 ? "y" : "ies", n,
            (long long)a->sq.n_render_in, (long long)a->sq.n_render_out, (long)a->sq_stuck_n, (long)a->sq_stuck_fence, agx_subq_wait_str((enum agx_subq_wait)a->sq_stuck_why), (long)a->sq_kick_n, (long)a->tdr_hold);
    for (unsigned k = 0; k < n && k < 8; k++)
        agx_log(&a->os.os, "agxkmd: queue ctx %p: queued %u running %u empty %u, oldest fence %u age %llu ms, waits on %s (fence %u)\n", st[k].ctx, st[k].queued, st[k].running, st[k].empty,
                st[k].oldest_fence, (unsigned long long)st[k].oldest_age_ms, agx_subq_wait_str(st[k].wait), st[k].wait_fence);
}

/* NATIVE-PERF S0 (core/agx_perfledger.h): the KMD perf ledger and the "health gpu" line. Everything here runs only with PerfLedger != 0 and only logs. */
#define AGX_WDDM_PL_MS 10000u /* a process's ledger lines are printed at most this often (and at its DestroyProcess) */

static int64_t agx_wddm_pl_us(LONGLONG from, LONGLONG to, LONGLONG hz)
{
    if (from <= 0 || to < from || hz <= 0)
        return AGX_PL_NA;
    return (int64_t)((to - from) * 1000000 / hz);
}

/* the lines of one process (a snapshot: no lock held); the histograms with PerfLedger 2 */
static void agx_wddm_pl_log_proc(AGX_ADAPTER *a, const struct agx_pl_proc *p)
{
    char b[400];

    if (agx_pl_fmt_head(p, b, sizeof b) != 0)
        agx_log(&a->os.os, "agxkmd: %s\n", b);
    for (unsigned w = 1; w <= 3; w++)
        if (agx_pl_fmt_stages(p, w, b, sizeof b) != 0)
            agx_log(&a->os.os, "agxkmd: %s\n", b);
    if (a->g.perf_ledger >= 2u)
        for (unsigned st = 0; st < AGX_PLS_N; st++)
            if (agx_pl_fmt_hist(p, st, b, sizeof b) != 0)
                agx_log(&a->os.os, "agxkmd: %s\n", b);
}

/* the poll DPC (inside the health tick, one emitter at a time): every process whose jobs moved, at most every AGX_WDDM_PL_MS */
static void agx_wddm_pl_emit(AGX_ADAPTER *a, ULONGLONG now)
{
    if (now - a->pl_t_emit < 10000ull * AGX_WDDM_PL_MS)
        return;
    a->pl_t_emit = now;
    for (unsigned i = 0; i < AGX_PL_PROCS; i++) {
        struct agx_pl_proc snap = {0};
        KIRQL irql;
        BOOLEAN due;

        KeAcquireSpinLock(&a->pl_lock, &irql);
        due = a->pl.p[i].used && a->pl.p[i].jobs != a->pl.p[i].emitted_jobs;
        if (due) {
            snap = a->pl.p[i];
            a->pl.p[i].emitted_jobs = a->pl.p[i].jobs;
        }
        KeReleaseSpinLock(&a->pl_lock, irql);
        if (due)
            agx_wddm_pl_log_proc(a, &snap);
    }
}

/* the "health gpu" line: the real GPU busy share of the window (the union of the TA / 3D stamp intervals of the passes, agx_kl_busy), the P-state right now, the cache maintenance per job */
static void agx_wddm_pl_health(AGX_ADAPTER *a, ULONGLONG ms, LONG64 d_cmo, LONG64 d_submit)
{
    uint32_t st = 0, mhz = 0;
    const uint64_t bt = a->g.busy.ticks;
    BOOLEAN have_st = FALSE;
    long pct = -1;

    if (a->pl_busy_ok && ms != 0 && bt >= a->pl_busy_prev) {
        const uint64_t d = (bt - a->pl_busy_prev) * 100u / ((uint64_t)ms * (AGX_KICKLAT_STAMP_HZ / 1000u));

        pct = d > 100u ? 100 : (long)d;
    }
    a->pl_busy_prev = bt;
    a->pl_busy_ok = TRUE;
    if (!a->stub_start && a->g.fw.res[AGX_FWRES_T1].va != NULL && agx_gpu_perf_state(&a->g, &st)) {
        have_st = TRUE;
        if (a->g.fw.params.perf_n != 0 && st < a->g.fw.params.perf_n && st < 16)
            mhz = a->g.fw.params.perf_mhz[st];
    }
    agx_log(&a->os.os, "agxkmd: health gpu: busy %ld%% (-1 = no baseline yet; stamp union %llu us total, %llu passes stamped), P-state %ld (%u MHz; -1 = not read), cmo %ld KiB per submit over %ld submits\n",
            pct, (unsigned long long)(bt / (AGX_KICKLAT_STAMP_HZ / 1000000u)), (unsigned long long)a->g.busy.jobs, have_st ? (long)st : -1l, (unsigned)mhz,
            d_submit > 0 ? (long)((d_cmo >> 10) / d_submit) : 0l, (long)d_submit);
    if (a->os.flush_blk_calls != 0 || a->os.flush_exact_calls != 0) /* BYSTANDER: what the dcache hook did for MDL (overflow / adopted) blocks since the load */
        agx_log(&a->os.os, "agxkmd: health flush: FlushExact %lu, hook calls on an MDL block: %ld whole-block (%lld MiB flushed through the MDL), %ld exact-range\n", (unsigned long)a->os.flush_exact, (long)a->os.flush_blk_calls,
                (long long)(a->os.flush_blk_bytes >> 20), (long)a->os.flush_exact_calls);
}

static void agx_wddm_health_tick(AGX_ADAPTER *a)
{
    struct agx_wddm_health *h = &a->hl;
    struct agx_wddm_health_snap c, *pv = &h->prev;
    const ULONGLONG now = KeQueryInterruptTime();
    ULONGLONG ms;
    LONG64 act;
    LONG dmax;

    if (h->t_last == 0) {
        if (InterlockedCompareExchange(&h->emit_busy, 1, 0) == 0) {
            h->t_last = now; /* the first window starts at the first poll */
            InterlockedExchange(&h->emit_busy, 0);
        }
        return;
    }
    if (now - h->t_last < 10000ull * AGX_WDDM_HEALTH_MS || InterlockedCompareExchange(&h->emit_busy, 1, 0) != 0)
        return;
    ms = (now - h->t_last) / 10000u;
    for (unsigned k = 0; k < AGX_WDDM_HEALTH_NMSG; k++)
        c.irq[k] = h->irq[k];
    c.irq_outbox = h->irq_outbox;
    c.irq_gpu = h->irq_gpu;
    c.irq_unclaimed = h->irq_unclaimed;
    c.dpc_n = h->dpc_n;
    c.poll_n = h->poll_n;
    c.submit = h->submit;
    c.ctx_create = h->ctx_create;
    c.ctx_destroy = h->ctx_destroy;
    c.bind = h->bind;
    c.unbind = h->unbind;
    c.proc_create = h->proc_create;
    c.dpc_100ns = h->dpc_100ns;
    c.poll_100ns = h->poll_100ns;
    c.cmo_bytes = h->cmo_bytes;
    c.latch = a->disp.on ? a->disp.n_latch : 0;
    c.vsync = a->disp.on ? a->disp.n_vsync : 0;
    c.copy2a = a->disp.on ? a->disp.n_copy : 0;
    c.flips2b = a->disp.on ? (LONG64)a->disp.ff.n_flips : 0; /* the flip thread's counters, read racily (64-bit loads) */
    c.route2a = a->disp.on ? (LONG64)a->disp.ff.n_copy : 0;
    c.frames = a->disp.on ? (LONG64)a->disp.ff.n_frames : 0;
    c.dbg_cut = (LONG64)agx_aux_dbg_suppressed();
    act = (LONG64)(c.irq_outbox - pv->irq_outbox) + (c.irq_gpu - pv->irq_gpu) + (c.submit - pv->submit) + (c.ctx_create - pv->ctx_create) + (c.unbind - pv->unbind) + (c.latch - pv->latch) +
          (c.copy2a - pv->copy2a) + (c.dbg_cut - pv->dbg_cut);
    if (act == 0 && ms < AGX_WDDM_HEALTH_IDLE_MS) {
        InterlockedExchange(&h->emit_busy, 0);
        return;
    }
    dmax = InterlockedExchange(&h->dpc_max_100ns, 0);
    agx_log(&a->os.os, "agxkmd: health %lu ms: irq/s msg %ld %ld %ld %ld +%ld, outbox %ld gpu %ld unclaimed %ld; dpc/s %ld busy %ld us/s max %ld us; poll/s %ld busy %ld us/s; cmo %ld MB/s; dbg cut %lld\n",
            (unsigned long)ms, agx_wddm_hl_rate(c.irq[0] - pv->irq[0], ms), agx_wddm_hl_rate(c.irq[1] - pv->irq[1], ms), agx_wddm_hl_rate(c.irq[2] - pv->irq[2], ms),
            agx_wddm_hl_rate(c.irq[3] - pv->irq[3], ms), agx_wddm_hl_rate(c.irq[4] - pv->irq[4], ms), agx_wddm_hl_rate(c.irq_outbox - pv->irq_outbox, ms), agx_wddm_hl_rate(c.irq_gpu - pv->irq_gpu, ms),
            agx_wddm_hl_rate(c.irq_unclaimed - pv->irq_unclaimed, ms), agx_wddm_hl_rate(c.dpc_n - pv->dpc_n, ms), agx_wddm_hl_rate((c.dpc_100ns - pv->dpc_100ns) / 10, ms), (long)(dmax / 10),
            agx_wddm_hl_rate(c.poll_n - pv->poll_n, ms), agx_wddm_hl_rate((c.poll_100ns - pv->poll_100ns) / 10, ms), agx_wddm_hl_rate((c.cmo_bytes - pv->cmo_bytes) >> 20, ms),
            (long long)(c.dbg_cut - pv->dbg_cut));
    agx_log(&a->os.os, "agxkmd: health: submits/s %ld (+%ld: scv %ld queued %ld empty %ld failed %ld), ctx/s +%ld -%ld, bind/s %ld unbind/s %ld, proc/s %ld; flips/s %ld vsync/s %ld 2B/s %ld 2A-route/s %ld 2A-copy/s %ld (frames %lld)\n",
            agx_wddm_hl_rate(c.submit - pv->submit, ms), (long)(c.submit - pv->submit), (long)a->scv_n, (long)a->scv_queued, (long)a->scv_empty, (long)a->scv_err,
            agx_wddm_hl_rate(c.ctx_create - pv->ctx_create, ms), agx_wddm_hl_rate(c.ctx_destroy - pv->ctx_destroy, ms),
            agx_wddm_hl_rate(c.bind - pv->bind, ms), agx_wddm_hl_rate(c.unbind - pv->unbind, ms), agx_wddm_hl_rate(c.proc_create - pv->proc_create, ms), agx_wddm_hl_rate(c.latch - pv->latch, ms),
            agx_wddm_hl_rate(c.vsync - pv->vsync, ms), agx_wddm_hl_rate(c.flips2b - pv->flips2b, ms), agx_wddm_hl_rate(c.route2a - pv->route2a, ms), agx_wddm_hl_rate(c.copy2a - pv->copy2a, ms),
            (long long)c.frames);
    agx_wddm_queue_log(a); /* D3D11-PATH D.30 */
    if (a->g.perf_ledger) { /* NATIVE-PERF S0 */
        agx_wddm_pl_health(a, ms, c.cmo_bytes - pv->cmo_bytes, (LONG64)(c.submit - pv->submit));
        agx_wddm_pl_emit(a, now);
    }
    if (a->g.s6.psnap != 0 && !a->submit_busy && InterlockedCompareExchange(&a->submit_busy, 1, 0) == 0) { /* SECS6 P-SNAP idle line: only while no job holds the gate; released without the pending-release poke (PASSIVE_LEVEL work), the next gate holder reaps */
        agx_gpu_s6_idle(&a->g);
        InterlockedExchange(&a->submit_busy, 0);
    }
    *pv = c;
    h->t_last = now;
    InterlockedExchange(&h->emit_busy, 0);
}

static KDEFERRED_ROUTINE agx_wddm_poll_dpc;

static VOID agx_wddm_poll_dpc(PKDPC Dpc, PVOID DeferredContext, PVOID SystemArgument1, PVOID SystemArgument2)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)DeferredContext;
    uint32_t events = 0;
    agx_status st;
    ULONG64 qpc;
    ULONGLONG t0;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);
    agx_wddm_health_tick(a); /* 090: before the busy check, so a long submission does not hide the line */
    if (a->submit_busy) /* a submission is running at PASSIVE_LEVEL and is the one consumer of the outboxes and rings until it returns */
        return;
    if (agx_gpu_selfstop_latch(&a->g, "poll DPC") && InterlockedCompareExchange(&a->sq_state, 2, 2) == 2) /* KMDLATCH K2: the gate is free, nothing recovers: a parked firmware (REC_ST 1, no host ack) is latched; the worker (woken here) recovers it between requests. KMDLATCH-REVIEW: sq_event is initialised only by agx_wddm_sq_start (first SubmitCommandVirtual) while this DPC runs from StartDevice: a KMD swapped in on a parked boot would KeSetEvent a never-initialised event. Before the thread exists the latch alone stays: the first request is refused and the worker recovers after it */
        (void)KeSetEvent(&a->sq_event, IO_NO_INCREMENT, FALSE);
    t0 = KeQueryInterruptTimePrecise(&qpc); /* 090: the health line's poll DPC time */
    st = agx_gpu_poll_rtkit(&a->g, &events); /* S13a: both roles' outboxes, the same call the EL2 monitor makes */
    if (events)
        InterlockedAdd(&a->poll_events, (LONG)events);
    if (InterlockedExchange(&a->poll_last_st, (LONG)st) != (LONG)st)
        agx_log(&a->os.os, "poll: status %d\n", (int)st);
    if (InterlockedCompareExchange(&a->drain_busy, 1, 0) == 0) {
        unsigned drained = agx_gpu_drain_both(&a->g); /* both roles' firmware->host rings (role 1 only when bound) */
        agx_status sst;

        if (drained)
            InterlockedAdd(&a->fwr_consumed, (LONG)drained);
        sst = agx_submit_poll(&a->g.dev, &a->g.sub); /* AGX_EAGAIN = still pending, AGX_OK = completed or nothing pending */
        if (sst != AGX_OK && sst != AGX_EAGAIN && InterlockedExchange(&a->submit_err_logged, 1) == 0)
            agx_log(&a->os.os, "poll: agx_submit_poll status %d\n", (int)sst);
        if (a->g.fwr.bound && !agx_fwring_ready(&a->g.fwr) && InterlockedExchange(&a->fwr_stop_logged, 1) == 0)
            agx_wddm_log_fwring_stop(a);
        InterlockedExchange(&a->drain_busy, 0);
    }
    InterlockedIncrement(&a->hl.poll_n);
    InterlockedAdd64(&a->hl.poll_100ns, (LONG64)(KeQueryInterruptTimePrecise(&qpc) - t0));
}

/* S1-B: the exclusive end of Windows-owned RAM, as the max end of MmGetPhysicalMemoryRanges (the
 * ranges Windows owns; the gfx-* carve-outs are EFI reserved (S1-A) and never appear here). 0 when
 * the query fails. The core (agx_winram.h) refuses any UAT table page, firmware buffer or dynamic
 * RTKit buffer at or above this bound, before the firmware pointer / ASC RUN. */
static uint64_t agx_wddm_winram_top(void)
{
    PHYSICAL_MEMORY_RANGE *ranges = MmGetPhysicalMemoryRanges();
    uint64_t top = 0;

    if (ranges != NULL) {
        for (PHYSICAL_MEMORY_RANGE *r = ranges; r->BaseAddress.QuadPart != 0 || r->NumberOfBytes.QuadPart != 0; r++) {
            uint64_t end = (uint64_t)r->BaseAddress.QuadPart + (uint64_t)r->NumberOfBytes.QuadPart;

            if (end > top)
                top = end;
        }
        ExFreePool(ranges);
    }
    return top;
}

/* After agx_bringup_run returned AGX_OK (the outbox belongs to the DPC side from the ready word on). PASSIVE_LEVEL. */
static void agx_wddm_poll_start(AGX_ADAPTER *a)
{
    LARGE_INTEGER due;

    due.QuadPart = -10000LL * (LONGLONG)a->poll_ms; /* relative, 100 ns units */
    InterlockedExchange(&a->poll_last_st, AGX_OK);
    InterlockedExchange(&a->poll_on, 1);
    KeSetTimerEx(&a->poll_timer, due, a->poll_ms, &a->poll_dpc);
    /* Heartbeat witness for the first S1-H2 run: the encoding is UNKNOWN (agx_rtkit.h), nothing is
     * counted yet. This one line per boot marks the capture gap explicitly; the unknown management
     * words the poll DPC logs on this run are the evidence the decoder is built from. */
    agx_log(&a->os.os, "agx: heartbeat unknown: no G17X management type identified yet; the 'agx rtkit: mgmt type' lines of this "
                      "run are the capture the decoder waits for (capture-gated TODO)\n");
}

/* First thing in StopDevice: KeCancelTimer stops new expirations, KeFlushQueuedDpcs waits for a poll DPC that is queued or running
 * on any CPU, so no agx_rtkit_poll runs once the teardown starts. PASSIVE_LEVEL (KeFlushQueuedDpcs). */
static void agx_wddm_poll_stop(AGX_ADAPTER *a)
{
    if (InterlockedExchange(&a->poll_on, 0) == 0)
        return;
    KeCancelTimer(&a->poll_timer);
    KeFlushQueuedDpcs();
    agx_log(&a->os.os, "poll stopped: %ld firmware event word(s) seen, %ld ring entr(ies) drained\n", (long)a->poll_events,
            (long)a->fwr_consumed);
}

/* ---- agx_os: interrupt lock and DPC --------------------------------------------------------- */

/* The interrupt spinlock as agx_os.sync_isr: DxgkCbSynchronizeExecution runs the callback at DIRQL with the ISR
 * excluded (IRQL <= DISPATCH_LEVEL to call, wdm DXGKCB_SYNCHRONIZE_EXECUTION in dispmprt.h). The core takes it for
 * every change of the outbox ownership state, see agx_rtkit.h (enum agx_rx_owner). The receive ring (agx_rtkit_isr_pull) is
 * correct only if the ISRs of all three lines and this call share ONE interrupt spin lock: IoConnectInterruptEx CONNECT_LINE_BASED
 * gives "a spin lock ... for the set of interrupts" (MS docs, IO_CONNECT_INTERRUPT_PARAMETERS); that dxgkrnl connects the lines that
 * way is UNVERIFIED (not in dispmprt.h). The spin lock is also what orders the ring stores between CPUs (acquire/release). */
struct agx_wddm_sync {
    void (*fn)(void *ctx);
    void *ctx;
};

static BOOLEAN agx_wddm_sync_thunk(PVOID Context)
{
    struct agx_wddm_sync *s = Context;

    s->fn(s->ctx);
    return TRUE;
}

/* agx_os.sync_isr. Returns nonzero when fn ran.
 *  - DxgkCbSynchronizeExecution succeeded: fn ran under the interrupt lock.
 *  - It failed and the hand-off has not happened yet (!agx_rtkit_rx_armed: rx_owner is AGX_RX_BRINGUP): fn is run unsynchronized.
 *    Until the hand-off the ISR returns FALSE before it reads any register or touches the ring, and the DPC is not queued, so no
 *    other context reads or writes what fn changes. The hand-off callback itself is excluded (agx_rtkit_sync_fn_arms): from its
 *    owner store on the ISR may run while it still enables the line and pulls the FIFO into the ring, so it is skipped and
 *    agx_rtkit_gfx_init returns AGX_EIO.
 *    UNVERIFIED: whether dxgkrnl has the interrupt connected while DxgkDdiStartDevice runs; if the call is refused because
 *    nothing is connected yet, no ISR can run at all.
 *  - It failed after the hand-off: the ISR and the DPC share the ring and the FIFO with fn, so running it unsynchronized would race.
 *    fn is skipped, the failure is logged and 0 is returned; the core callers check it (agx_rtkit_gfx_init, agx_rtkit_rx_disarm,
 *    agx_rtkit_dpc_drain). */
static _Bool agx_wddm_sync_isr(agx_os *os, void (*fn)(void *ctx), void *ctx)
{
    AGX_ADAPTER *a = CONTAINING_RECORD((agx_os_wdm *)os, AGX_ADAPTER, os);
    struct agx_wddm_sync s = {fn, ctx};
    BOOLEAN ret = FALSE;
    NTSTATUS st;

    agx_crumb_isr("cb:SyncExec", (unsigned long)(ULONG_PTR)fn, 0);
    st = a->dxgk.DxgkCbSynchronizeExecution(a->dxgk.DeviceHandle, agx_wddm_sync_thunk, &s, 0, &ret);
    agx_crumb_isr("cb:SyncExec->", (unsigned long)st, 0);
    if (NT_SUCCESS(st))
        return 1;
    if (!agx_rtkit_rx_armed(&a->g.dev) && !agx_rtkit_sync_fn_arms(fn)) {
        agx_log(os, "DxgkCbSynchronizeExecution failed 0x%lx before the hand-off, callback run unsynchronized\n", (unsigned long)st);
        fn(ctx);
        return 1;
    }
    agx_log(os, "DxgkCbSynchronizeExecution failed 0x%lx after the hand-off, callback skipped\n", (unsigned long)st);
    return 0;
}

/* only from the ISR or from inside agx_wddm_sync_isr: DxgkCbQueueDpc has no IRQL restriction in dispmprt.h */
static void agx_wddm_queue_dpc(agx_os *os)
{
    AGX_ADAPTER *a = CONTAINING_RECORD((agx_os_wdm *)os, AGX_ADAPTER, os);

    agx_crumb_isr("cb:QueueDpc", 0, 0);
    a->dxgk.DxgkCbQueueDpc(a->dxgk.DeviceHandle);
}

/* ---- PnP DDIs ----------------------------------------------------------------------------- */

static NTSTATUS AgxDdiAddDevice(IN_CONST_PDEVICE_OBJECT PhysicalDeviceObject,
                                OUT_PPVOID MiniportDeviceContext)
{
    AGX_ADAPTER *a;
    _Bool rehooked = 0;

    agx_trace("AddDevice enter", 0, 0);
    agx_crumb("AddDevice: PDO %p", (void *)PhysicalDeviceObject);
    a = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*a), AGX_WDDM_POOL_TAG);
    if (!a) {
        agx_trace("AddDevice alloc", STATUS_NO_MEMORY, 1);
        return STATUS_NO_MEMORY;
    }
    agx_os_wdm_init(&a->os);
    a->vmap_al.alloc = agx_wddm_vmap_alloc;
    a->vmap_al.free = agx_wddm_vmap_free;
    a->vmap_al.ctx = a;
    agx_vmap_init_grow(&a->sq_snap, &a->vmap_al);
    a->os.os.sync_isr = agx_wddm_sync_isr;
    a->os.os.queue_dpc = agx_wddm_queue_dpc;
    a->g.dev.os = &a->os.os;
    a->g.dev.uat = &a->g.uat;
    a->g.dev.rtkit = &a->g.rtkit;
    a->g.dev.fw = &a->g.fw;
    a->g.dev.chans = &a->g.chans;
    agx_gpu_rctx_pool_init(&a->rpool);
    a->g.pool_log = &a->rpool; /* SECRF D1: the RECPOOL lines of agx_gpu_recover (read only) */
    KeInitializeSpinLock(&a->ctx_lock);
    KeInitializeSpinLock(&a->tdrb_lock);
    agx_tdrb_init(&a->tdrb, 0, 0); /* StartDevice sets dxgkrnl's limits (agx_params_read) */
    agx_churn_init(&a->churn);
    a->pdo = PhysicalDeviceObject;
    KeInitializeTimer(&a->poll_timer); /* initialised here so StopDevice may cancel it whatever StartDevice reached */
    KeInitializeDpc(&a->poll_dpc, agx_wddm_poll_dpc, a);
    KeInitializeMutex(&a->job_mutex, 0);
    KeInitializeMutex(&a->mm_mutex, 0);
    agx_crumb("AddDevice: before params_read");
    agx_params_read(&a->prm, NULL);
    /* 006: the control device lives only while an adapter exists (created here, deleted after the last RemoveDevice): a device object owned by a PnP driver keeps the image loaded (no unload, no in-place replace) */
    if (a->prm.ctl_device && g_drv != NULL && !agx_ctl_created()) {
        NTSTATUS cst;

        agx_crumb("AddDevice: before agx_ctl_create");
        cst = (NTSTATUS)agx_ctl_create(g_drv);
        agx_trace("AddDevice control device create", cst, !NT_SUCCESS(cst));
    }
    a->life.snap = agx_ctl_snapshot_buffer();
    a->life.rpool = &a->rpool;
    if (g_drv != NULL && agx_ctl_created()) {
        agx_crumb("AddDevice: before agx_ctl_hook");
        (void)agx_ctl_hook(g_drv, &rehooked); /* dxgkrnl may have put its own entries back since DriverEntry */
        if (rehooked)
            agx_trace("AddDevice control hook re-installed (dxgkrnl had replaced it)", 0, 0);
    }
    g_adapter = a;
    *MiniportDeviceContext = a;
    agx_trace("AddDevice done", 0, 0);
    return STATUS_SUCCESS;
}

/* The _DSM evaluator for agx_dsm_fetch: the adapter's own ACPI node, DeviceUid DISPLAY_ADAPTER_HW_ID (video.h:950), PASSIVE_LEVEL
 * (dispmprt.h:1818-1829) [PROVEN, G-4 section 3]. The core zeroes `out` first; DxgkCbEvalAcpiMethod resets the input Signature itself. */
static int32_t agx_wddm_dsm_eval(void *ctx, uint8_t *in, uint32_t insz, uint8_t *out, uint32_t outsz)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)ctx;

    NTSTATUS st;

    agx_crumb("cb:EvalAcpiMethod in %lu out %lu", (unsigned long)insz, (unsigned long)outsz);
    st = a->dxgk.DxgkCbEvalAcpiMethod(a->dxgk.DeviceHandle, DISPLAY_ADAPTER_HW_ID, (PACPI_EVAL_INPUT_BUFFER_COMPLEX)in, insz, (PACPI_EVAL_OUTPUT_BUFFER)out, outsz);

    agx_crumb("DxgkCbEvalAcpiMethod -> 0x%08lx", (unsigned long)st);
    return (int32_t)st;
}

/* Plan T19 (gap G-4): the GFX DRAM region table from GPU0's _DSM, before agx_bringup_run. Absent on any failure, which only leaves the
 * handoff region undescribed: the builders then stop the ladder (a non-Apple boot must describe the region, RTB-FW:811). Read-only: an
 * ACPI evaluation, no register or memory access. The 4-argument form is tried first, then the 3-argument form (U-G4-1, U-G4-5
 * UNRESOLVED); both statuses are logged by the core (HWQ-A16 reads them). */
static void agx_wddm_fetch_regions(AGX_ADAPTER *a)
{
    agx_status st;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    a->g.handoff.pa = 0;
    a->g.handoff.size = 0;
    a->g.fw.params.shl2_pa = 0;
    a->g.fw.params.shl2_size = 0;
    st = agx_dsm_fetch(&a->os.os, agx_wddm_dsm_eval, a, &a->regions);
    if (st != AGX_OK || !a->regions.present) {
        agx_log(&a->os.os, "agx: dsm regions absent (%d), bring-up continues without the handoff region\n", (int)st);
        return;
    }
    a->g.handoff.pa = a->regions.base[AGX_RG_HANDOFF];
    a->g.handoff.size = a->regions.size[AGX_RG_HANDOFF];
    /* plan AU4-4: the shared L2 page (gfx-shared-l2-region-base) for the bring-up shared-l2 pre-check and the CPU view; only a PA, nothing is
     * mapped or written here */
    a->g.fw.params.shl2_pa = a->regions.base[AGX_RG_SHARED_L2];
    a->g.fw.params.shl2_size = a->regions.size[AGX_RG_SHARED_L2]; /* AU4-4 review L-2: the pre-check requires 0x4000 */
    agx_log(&a->os.os, "agx: dsm regions present, handoff pa 0x%llx size 0x%llx\n", (unsigned long long)a->g.handoff.pa,
            (unsigned long long)a->g.handoff.size);
}

#ifdef AGX_INIT_PROBE
/* The dedicated H2-INIT binary (compile-time AGX_INIT_PROBE=1; owner init-test consent 2026-11-16, S1-B2). This variant replaces the
 * whole AgxArmed/RTKit path: AgxArmed and the registry switches are NOT read (the binary itself is the consent, so there is no registry
 * or launcher bypass to create), StartDevice runs the bounded agx_bringup_init_probe sequence — TTBAT ctx-0 record + invalidate, one
 * shared-L2 link, the two handoff magic qwords, every write read back, ASC CPU_CONTROL 0 before and after — and never calls
 * agx_rtkit_init / agx_rtkit_boot / agx_asc_start. On success StartDevice returns with that state HELD (nothing torn down) so
 * the run's external EL2 readback (`hwprobe agxstat`, then `hwprobe agxmem`) witnesses it; StopDevice/unload tears it down and
 * agx_bringup_teardown returns the shared-L2 page to zero (AGX_INIT_PROBE build only; the normal build refuses StopDevice). GOP/render-only behavior is unchanged: no sources, no children, no poll
 * timer, no display takeover. The normal binary (built without the define) starts through the shared core (agx_gpu_light_start) and still requires the registry value
 * AgxArmed through the approved P-ARM route. */
static NTSTATUS agx_wddm_init_probe_start(AGX_ADAPTER *a, PULONG NumberOfVideoPresentSources, PULONG NumberOfChildren)
{
    agx_status st;

    a->g.dev.winram_top = agx_wddm_winram_top();
    agx_log(&a->os.os, "AGX_INIT_PROBE build: dedicated H2-INIT run (owner init-test consent 2026-11-16); AgxArmed and the registry "
                       "switches are not read by this binary\n");
    if (a->g.dev.winram_top == 0) {
        agx_log(&a->os.os, "agx: init probe refused: the Windows-owned-RAM bound is not available (S1-B)\n");
        agx_wddm_tear_down(a);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    agx_wddm_bringup_inputs(a, 0); /* not the armed ladder; the probe checks CPU_CONTROL itself */
    /* The maintainer's 2026-11-16 consent for this dedicated init binary covers exactly the one bounded shared-L2 link of
     * agx_bringup_init_probe, and only it: fw.params.shl2_write_ok is set here, from the define, instead of from the registry value
     * AgxHwqA25Shl2Write (which the normal binary no longer reads either since S13a: the value is a hardware-proven input of the core's start). */
    a->g.fw.params.shl2_write_ok = 1;
    agx_log(&a->os.os, "agx: init probe: shared-L2 write consent compiled in (AGX_INIT_PROBE, init-only sequence)\n");
    agx_wddm_fetch_regions(a);
    st = agx_bringup_init_probe(&a->g.bu);
    if (st != AGX_OK) {
        agx_log(&a->os.os, "agx: init probe stopped: %d (stop %s)\n", (int)st, a->g.bu.stop ? a->g.bu.stop : "?");
        /* the reverse ladder of a failed probe: the probe leaf (when the link happened), the shared-L2 descriptor and
         * the view all go (pre-live: the free-all releases the probe page and the UAT tables too); never agx_power_off */
        agx_wddm_tear_down(a);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    /* success: the state stays HELD — TTBAT ctx-0 record, the bounded shared-L2 link, the two handoff magic qwords —
     * so the run's external EL2 readback (`hwprobe agxstat`, then `hwprobe agxmem` in --health-extra) witnesses them
     * while the driver is loaded. Nothing is torn down here; the cleanup is StopDevice/unload:
     * AgxDdiStopDevice -> agx_wddm_tear_down -> agx_bringup_teardown returns the shared-L2 page to zero (read back and
     * logged), unmaps the view and releases the probe page with the pre-live free-all (AGX_INIT_PROBE build only; the normal build refuses StopDevice). */
    *NumberOfVideoPresentSources = 0;
    *NumberOfChildren = 0;
    return STATUS_SUCCESS;
}
#endif /* AGX_INIT_PROBE */

/* Milliseconds each first-light job may take (agx_gpu_wait steps); the monitor's own waits are 3000 ms for a job and a recovery step. */
#define AGX_WDDM_LIGHT_MS 3000

#define AGX_WDDM_STEP(a, text) agx_log(&(a)->os.os, "agxkmd: stop: step %u %s\n", (unsigned)++(a)->life.stop_step, (text))

/* The first-light jobs of the shared core at PASSIVE_LEVEL: compute kernel 240, then the render container from files (RenderJob 1) or the old "no source" line. Needs the queue setup done. Returns AGXSYS_RERUN_* bits
 * (agxsys_ioctl.h). PASSIVE_LEVEL, the poll DPC held off by the caller (submit_busy), as the core's wait loops poll the outboxes and drain the rings themselves. */
static ULONG agx_wddm_run_jobs(AGX_ADAPTER *a)
{
    struct agx_gpu_light_job job;
    struct agx_gpu_light_render rr;
    ULONG fl = 0;
    agx_status st;

    st = agx_gpu_light_compute(&a->g, AGX_GPU_LIGHT_KERNEL, AGX_WDDM_LIGHT_MS, &job);
    agx_log(&a->os.os, "agxkmd: first light: compute kernel %u status %d (outcome %d, %u of the checked words wrong, %u stray, %u ms)%s\n", (unsigned)AGX_GPU_LIGHT_KERNEL, (int)st, (int)job.outcome,
            (unsigned)job.bad, (unsigned)job.stray, (unsigned)job.steps, st == AGX_OK ? " PASS" : " FAIL");
    if (st == AGX_OK)
        fl |= AGXSYS_RERUN_COMPUTE_PASS;
    if (a->prm.render_job) {
        fl |= AGXSYS_RERUN_RENDER_RAN;
        if (agx_aux_render_job(&a->g, &a->os.os, &a->prm))
            fl |= AGXSYS_RERUN_RENDER_PASS;
        return fl;
    }
    st = agx_gpu_light_render(&a->g, NULL, 0, NULL, 0, 1, AGX_WDDM_LIGHT_MS, &rr);
    agx_log(&a->os.os, "agxkmd: first light: render status %d (%d = AGX UNRESOLVED(replay-source))\n", (int)st, (int)AGX_EUNRESOLVED);
    return fl;
}

/* The first-light sequence of core/agx_gpu_light.h: queue setup (only for a boot: an attach keeps the queue the firmware has registered), then the jobs. Every result is a log line; none stops StartDevice.
 * Returns 1 when the queue is there and compute kernel 240 passed: the firmware runs work. 0 = it does not (M2-PREP 49: a restart-device on the firmware a GPU LOST left wedged, kernel 240 status 7):
 * the caller starts the instance LOST (TLB.md section 7), so nothing is ever sent to that firmware and no request can be reported faulted. */
static _Bool agx_wddm_first_light(AGX_ADAPTER *a)
{
    agx_status st;

    if (a->life.attached) {
        st = a->g.dm_done ? AGX_OK : AGX_EPOLICY;
        agx_log(&a->os.os, "agxkmd: first light: queue setup kept from the earlier instance, status %d\n", (int)st);
    } else {
        st = agx_gpu_light_queue_setup(&a->g, AGX_WDDM_LIGHT_MS);
        agx_log(&a->os.os, "agxkmd: first light: queue setup status %d%s\n", (int)st, st == AGX_OK ? " (done)" : "");
    }
    if (st != AGX_OK)
        return 0;
    return (agx_wddm_run_jobs(a) & AGXSYS_RERUN_COMPUTE_PASS) != 0;
}

/* the last log page of this instance for the control device, taken while the mirror is still armed */
static void agx_wddm_snapshot(AGX_ADAPTER *a)
{
    void *snap = agx_ctl_snapshot_buffer();

    if (snap != NULL && agx_os_wdm_logbuf_copy(&a->os, snap, AGX_LOGBUF_PAGE) != 0)
        agx_ctl_snapshot_valid(1);
}

/* DISPLAY.md 8 (058): the full display path needs DWM to get a D3D11 device on this adapter, and d3d11.dll makes one (D3D11On12 over agxumd) only when the DX11 slot of the adapter's UserModeDriverName
 * is empty or "<>" (core/agx_disp.h agx_disp_dx11_on12). agxkmd-umd-4slot.inf names agxumd.dll there: D3D11CreateDevice is then DXGI_ERROR_UNSUPPORTED and dwmcore fails fast with 0x889800b0
 * every ~5 s. The value is read from the driver key (the one the INF's HKR writes and dxgkrnl's ADAPTER_RENDER::InitializeUserModeDriverNames reads); the start goes on either way, the crumb says
 * which INF the panel needs. PASSIVE_LEVEL, StartDevice only. */
static void agx_wddm_disp_umd_check(PDEVICE_OBJECT pdo)
{
    HANDLE h = NULL;
    NTSTATUS st;
    UNICODE_STRING name;
    ULONG got = 0, cap = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + 2048;
    KEY_VALUE_PARTIAL_INFORMATION *v;
    size_t off = 0, len = 0, n;
    char slot[64];
    size_t i;

    if (!pdo)
        return;
    st = IoOpenDeviceRegistryKey(pdo, PLUGPLAY_REGKEY_DRIVER, KEY_READ, &h);
    if (!NT_SUCCESS(st)) {
        agx_crumb("display: UserModeDriverName not checked (driver key 0x%08lx)", (unsigned long)st);
        return;
    }
    v = (KEY_VALUE_PARTIAL_INFORMATION *)ExAllocatePool2(POOL_FLAG_PAGED, cap, AGX_WDDM_POOL_TAG);
    if (!v) {
        ZwClose(h);
        return;
    }
    RtlInitUnicodeString(&name, L"UserModeDriverName");
    st = ZwQueryValueKey(h, &name, KeyValuePartialInformation, v, cap, &got);
    ZwClose(h);
    if (!NT_SUCCESS(st) || v->Type != REG_MULTI_SZ) {
        agx_crumb("display: UserModeDriverName not read (0x%08lx, type %lu): no DX11 name, D3D11On12 for DWM", (unsigned long)st, NT_SUCCESS(st) ? v->Type : 0ul);
        ExFreePoolWithTag(v, AGX_WDDM_POOL_TAG);
        return;
    }
    n = v->DataLength / sizeof(WCHAR);
    agx_disp_msz_slot((const uint16_t *)v->Data, n, AGX_UMD_SLOT_DX11, &off, &len);
    for (i = 0; i < len && i + 1 < sizeof(slot); i++) {
        WCHAR c = ((const WCHAR *)v->Data)[off + i];
        slot[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
    }
    slot[i] = 0;
    if (agx_disp_dx11_on12((const uint16_t *)v->Data, n))
        agx_crumb("display: DX11 UMD slot \"%s\": d3d11 falls back to D3D11On12, DWM can get a D3D11 device", slot);
    else
        agx_crumb("display: DX11 UMD slot \"%s\" names a file: D3D11CreateDevice on this adapter is DXGI_ERROR_UNSUPPORTED and dwmcore fails fast (0x889800b0); the panel needs the \"<>\" INF (agxkmd-umd.inf)", slot);
    if (agx_disp_dwm_fl_probe((const uint16_t *)v->Data, n))       /* D3D11-PATH.md "DWM" */
        agx_crumb("display: DX10 UMD slot names a file: dxgi's ID3D10Device1 probe can pass, DWM asks for FL 12_1..9_1 and reaches D3D11On12 at 11_0");
    else
        agx_crumb("display: DX10 UMD slot is \"<>\" or empty: dwmcore caps DWM at FL 10_0 (CheckInterfaceSupport(ID3D10Device1) fails), D3D11On12 is never tried and dwmcore fails fast (0x889800b0); the panel needs the DWM INF (agxkmd-umd.inf: agxumd.dll in the DX10 slot)");
    ExFreePoolWithTag(v, AGX_WDDM_POOL_TAG);
}

static NTSTATUS agx_wddm_start_fail(AGX_ADAPTER *a, const char *step, NTSTATUS status)
{
    agx_trace(step, status, 1);
    agx_wdisp_stop(&a->disp, step); /* nothing of the display stays mapped: dxgkrnl falls back to Basic Display */
    agx_wddm_snapshot(a);
    agx_wddm_tear_down(a);
    InterlockedExchange(&a->life.hw_up, 0);
    agx_crumb_pcr_flush(step);
    return status;
}

static void agx_wddm_sq_stop(AGX_ADAPTER *a); /* M2: the submission thread and watchdog (defined with the submit DDI) */

static void agx_wddm_ptr_stop(AGX_ADAPTER *a);  /* PERF.md section 10.10, defined beside the LAT lines */
static void agx_wddm_ptr_start(AGX_ADAPTER *a);

static void agx_wddm_gf_apply(AGX_ADAPTER *a, const char *why, int floor, int fa); /* GPUFLOOR, defined beside agx_wddm_perf_start */

/* StopDevice / RemoveDevice / Unload: detach when the device runs on the reserved range, else the old teardown (every block kept, the firmware stays live). Idempotent (hw_up). Holds the job mutex. */
static void agx_wddm_stop_hw_locked(AGX_ADAPTER *a, const char *via)
{
    a->life.stop_step = 0;
    agx_log(&a->os.os, "agxkmd: stop: begin (%s): hw_up %ld pers %d ready %d detached %d stub %d\n", via, (long)a->life.hw_up, (int)a->life.pers, (int)a->g.ready, (int)a->life.detached, (int)a->stub_start);
    if (InterlockedCompareExchange(&a->life.hw_up, 1, 1) == 0) {
        agx_log(&a->os.os, "agxkmd: stop: nothing to do (already stopped)\n");
        return;
    }
    agx_wddm_ptr_stop(a); /* PERF.md section 10.10: the sampler reads the power block and the GPU window */
    AGX_WDDM_STEP(a, "stop the poll timer");
    agx_wddm_poll_stop(a);
    if (a->gf_floor_written || a->g.fa_applied) { /* GPUFLOOR-REVIEW: the next KMD (an installed one without these knobs, after an hwtry swap back) attaches to this firmware: leave no floor and the default FA block */
        a->g.perf_floor_rt = a->g.fa_idle_tol = a->g.fa_timer_us = a->g.fa_fixed = 0;
        agx_wddm_gf_apply(a, "stop: back to the defaults", 1, 1);
    }
    if (!a->stub_start && a->life.pers && a->g.ready && !a->life.detached && agx_life_detach(&a->g, &a->os, &a->regions, &a->life, via)) {
        agx_trace("stop: DETACHED", 0, 0);
        return;
    }
    InterlockedExchange(&a->life.hw_up, 0);
    agx_wddm_snapshot(a);
    AGX_WDDM_STEP(a, "old teardown: tear down");
    agx_wddm_tear_down(a);
    agx_log(&a->os.os, "agxkmd: stop: old teardown done (no detach)\n");
    agx_trace("stop: old teardown", 0, 0);
}

static void agx_wddm_stop_hw(AGX_ADAPTER *a, const char *via)
{
    agx_wddm_sq_stop(a);
    (void)KeWaitForSingleObject(&a->job_mutex, Executive, KernelMode, FALSE, NULL);
    agx_wddm_stop_hw_locked(a, via);
    (void)KeReleaseMutex(&a->job_mutex, FALSE);
}

static BOOLEAN agx_wddm_gate_enter(AGX_ADAPTER *a);
static void agx_wddm_gate_leave(AGX_ADAPTER *a);

/* control device ops (agx_wddm_aux.c). The log page: the mirror while the adapter runs (the aux code serves the stop-time snapshot otherwise). */
static long agx_wddm_ctl_get_log(void *ctx, void *out, unsigned long cap)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)ctx;

    return agx_os_wdm_logbuf_copy(&a->os, out, cap) != 0 ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

/* IOCTL_AGXSYS_RERUN_FIRST_LIGHT, the agxsys rerun on the WDDM adapter: compute kernel 240 and the render job from the registry parameters of now. Never waits for another job (try-acquire). */
static long agx_wddm_ctl_rerun(void *ctx, struct agxsys_rerun_out *out)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)ctx;
    LARGE_INTEGER zero;
    struct agx_params now;
    uint64_t t0, t1;
    ULONG fl;
    NTSTATUS st;

    zero.QuadPart = 0;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (KeWaitForSingleObject(&a->job_mutex, Executive, KernelMode, FALSE, &zero) != STATUS_SUCCESS) {
        agx_log(&a->os.os, "agxkmd: rerun REFUSED: a job is in flight or the device is being stopped\n");
        return STATUS_DEVICE_BUSY;
    }
    if (InterlockedCompareExchange(&a->life.hw_up, 1, 1) == 0 || a->stub_start || !a->g.ready || a->life.detached || !a->g.dm_done) {
        agx_log(&a->os.os, "agxkmd: rerun REFUSED: not ready (hw_up %ld stub %d ready %d detached %d queue setup %d)\n", (long)a->life.hw_up, (int)a->stub_start, (int)a->g.ready, (int)a->life.detached, (int)a->g.dm_done);
        st = STATUS_DEVICE_NOT_READY;
        goto out;
    }
    if (agx_life_ring_inflight(&a->g, &a->os) || a->g.rnd.prepared) {
        agx_log(&a->os.os, "agxkmd: rerun REFUSED: a submission is in flight (ring entry or a prepared render job)\n");
        st = STATUS_DEVICE_BUSY;
        goto out;
    }
    if (!agx_wddm_gate_enter(a)) {
        st = STATUS_DEVICE_BUSY;
        goto out;
    }
    InterlockedExchange(&a->rerun_busy, 1);
    a->rerun_n++;
    agx_params_read(&now, NULL); /* RenderJob / RenderMs / RenderBase of now; everything else belongs to the start */
    a->prm.render_job = now.render_job;
    a->prm.render_ms = now.render_ms;
    RtlCopyMemory(a->prm.render_base_buf, now.render_base_buf, sizeof a->prm.render_base_buf);
    a->prm.render_base_len = now.render_base_len;
    agx_log(&a->os.os, "agxkmd: rerun %lu: begin (render job %lu)\n", a->rerun_n, a->prm.render_job);
    t0 = agx_life_now_us();
    KeFlushQueuedDpcs();
    fl = agx_wddm_run_jobs(a);
    t1 = agx_life_now_us();
    agx_wddm_gate_leave(a);
    agx_log(&a->os.os, "agxkmd: rerun %lu: done in %llu ms, compute %s, render %s\n", a->rerun_n, (unsigned long long)((t1 - t0) / 1000u), (fl & AGXSYS_RERUN_COMPUTE_PASS) ? "PASS" : "FAIL",
            !(fl & AGXSYS_RERUN_RENDER_RAN) ? "not requested" : (fl & AGXSYS_RERUN_RENDER_PASS) ? "PASS" : "no pass");
    out->version = 1;
    out->run = a->rerun_n;
    out->flags = fl;
    out->elapsed_ms = (ULONG)((t1 - t0) / 1000u);
    InterlockedExchange(&a->rerun_busy, 0);
    st = STATUS_SUCCESS;
out:
    (void)KeReleaseMutex(&a->job_mutex, FALSE);
    return st;
}

/* FWREC2.md Q3: the ring slot of hang report #no (no >= 1): #1 always slot 0, the others round the remaining slots */
static unsigned agx_diag_keep_slot(ULONG no)
{
    return no <= 1 ? 0u : 1u + (unsigned)((no - 2) % (AGX_DIAG_KEEP - 1));
}

/* 154b: a hang loop took 3 reports per cycle of about 11.5 KB each into the log and filled the 512 KiB extended log in the first cycles (663 lines dropped, the TDR guard lines lost). Only the first
 * AGX_DIAG_LOG_FULL reports go into the log line by line; later ones log the header line only (the saved buffers keep #1 and the newest ones for agxlog -g --hang N). */
#define AGX_DIAG_LOG_FULL 6u

/* The firmware-side GPU state report (core/agx_gpudiag.c). Read only. `slot` = the pool slot of the hung job's render instance (-1 unknown). The text goes into the adapter's saved-report buffer
 * (agxlog -g --hang, which 1) and, line by line, into the log (xlog / crumb ring: it survives a bugcheck that follows the TDR). PASSIVE_LEVEL only; one capture at a time (a second caller returns at once). */
static void agx_wddm_diag_capture(AGX_ADAPTER *a, const char *reason, UINT fence, int slot)
{
    struct agx_diag_opts o = {0};
    const char *p;
    size_t n;
    unsigned k;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || InterlockedCompareExchange(&a->diag_busy, 1, 0) != 0)
        return;
    o.reason = reason;
    o.fence = fence;
    o.hung_slot = slot;
    agx_xlog_hang_open(); /* FWREC2.md Q3: the extended log's reserve takes this report and what follows */
    k = agx_diag_keep_slot(a->diag_n + 1);
    n = agx_gpudiag_report(&a->g, &a->rpool, &o, a->diag_hang[k], sizeof a->diag_hang[k]);
    a->diag_n++;
    a->diag_len_k[k] = (ULONG)n;
    a->diag_fence_k[k] = fence;
    a->diag_no[k] = a->diag_n;
    a->diag_fence = fence;
    agx_log(&a->os.os, "agxkmd: GPUDIAG report #%lu (%s, fence %u, %u bytes) taken before any reset; agxlog -g --hang prints it, %s\n", a->diag_n, reason, fence, (unsigned)n,
            a->diag_n <= AGX_DIAG_LOG_FULL ? "the lines follow" : "its lines are not logged (report #7 and later)");
    for (p = a->diag_hang[k]; a->diag_n <= AGX_DIAG_LOG_FULL && *p != 0;) {
        char line[260];
        size_t li = 0;

        while (*p != 0 && *p != '\n') {
            if (li < sizeof line - 1)
                line[li++] = *p;
            p++;
        }
        if (*p == '\n')
            p++;
        line[li] = 0;
        agx_log(&a->os.os, "%s\n", line);
    }
    InterlockedExchange(&a->diag_busy, 0);
}

static uint64_t agx_wddm_now_ms(void);
static void agx_wddm_perf_start(AGX_ADAPTER *a); /* PERF.md section 10, defined beside the LAT lines */

/* the churn telemetry text (core/agx_churn.h), appended after the GPU report of agxlog -g */
static size_t agx_wddm_churn_text(AGX_ADAPTER *a, char *out, size_t cap)
{
    struct agx_dsink s;
    KIRQL irql;

    agx_dsink_init(&s, out, cap);
    KeAcquireSpinLock(&a->ctx_lock, &irql);
    agx_churn_report(&a->churn, &s, agx_wddm_now_ms());
    KeReleaseSpinLock(&a->ctx_lock, irql);
    return s.len;
}

/* STALL.md: the pool and the refused submissions, appended to agxlog -g */
static size_t agx_wddm_pool_text(AGX_ADAPTER *a, char *out, size_t cap)
{
    struct agx_dsink s;
    unsigned nf = 0;
    const size_t av = agx_os_wdm_pool_avail(&a->os, &nf);
    const size_t total = a->os.persist_bytes > AGX_OS_WDM_POOL_OFF ? a->os.persist_bytes - AGX_OS_WDM_POOL_OFF : 0;

    agx_dsink_init(&s, out, cap);
    agx_dsink_str(&s, "GPUDIAG pool: on ");
    agx_dsink_dec(&s, (uint64_t)a->os.pool_on);
    agx_dsink_str(&s, " used ");
    agx_dsink_hex(&s, a->os.pool_used, 0);
    agx_dsink_str(&s, " high ");
    agx_dsink_hex(&s, a->os.pool_high, 0);
    agx_dsink_str(&s, " of ");
    agx_dsink_hex(&s, total, 0);
    agx_dsink_str(&s, " start_high ");
    agx_dsink_hex(&s, a->life.pool_high_start, 0);
    agx_dsink_str(&s, " avail_kib ");
    agx_dsink_dec(&s, av == (size_t)-1 ? 0 : (uint64_t)(av >> 10));
    agx_dsink_str(&s, " free_ext ");
    agx_dsink_dec(&s, nf);
    agx_dsink_str(&s, " seeded_kib ");
    agx_dsink_dec(&s, a->os.pool_seeded >> 10);
    agx_dsink_str(&s, " recycled_kib ");
    agx_dsink_dec(&s, a->os.pool_recycled >> 10);
    agx_dsink_str(&s, " leaked_frees ");
    agx_dsink_dec(&s, a->os.pool_leaked);
    agx_dsink_str(&s, " full_refusals ");
    agx_dsink_dec(&s, (uint64_t)a->os.pool_full_n);
    agx_dsink_str(&s, " ovf_blocks ");
    agx_dsink_dec(&s, a->os.ovf_blocks);
    agx_dsink_str(&s, " ovf_mib ");
    agx_dsink_dec(&s, a->os.ovf_bytes >> 20);
    agx_dsink_str(&s, " ovf_fail ");
    agx_dsink_dec(&s, a->os.ovf_fail);
    agx_dsink_str(&s, " cycle ");
    agx_dsink_dec(&s, a->life.cycle);
    agx_dsink_str(&s, "\nGPUDIAG submit: refused ");
    agx_dsink_dec(&s, (uint64_t)a->refused_n);
    agx_dsink_str(&s, " refused_unmapped ");
    agx_dsink_dec(&s, (uint64_t)a->refused_stage_n);
    agx_dsink_str(&s, " last_refused_fence ");
    agx_dsink_dec(&s, (uint64_t)(ULONG)a->refused_last_fence);
    agx_dsink_str(&s, " last_refused_why ");
    agx_dsink_dec(&s, (uint64_t)(ULONG)a->refused_last_why);
    agx_dsink_str(&s, " ctx_refused_pool ");
    agx_dsink_dec(&s, (uint64_t)a->ctx_pool_refused);
    agx_dsink_str(&s, " ctx_gate_waited ");
    agx_dsink_dec(&s, (uint64_t)a->ctx_gate_waited);
    agx_dsink_str(&s, " ctx_gate_refused ");
    agx_dsink_dec(&s, (uint64_t)a->ctx_gate_refused);
    agx_dsink_str(&s, " tdr_resets ");
    agx_dsink_dec(&s, (uint64_t)a->tdr_resets);
    agx_dsink_str(&s, " fault_recoveries ");
    agx_dsink_dec(&s, (uint64_t)a->fault_recoveries);
    agx_dsink_str(&s, " user_fault_kills ");
    agx_dsink_dec(&s, (uint64_t)a->user_fault_kills);
    agx_dsink_str(&s, " fscan_scans "); /* FAULTREC3 L6 */
    agx_dsink_dec(&s, (uint64_t)a->g.fscan_scans);
    agx_dsink_str(&s, " fscan_hits ");
    agx_dsink_dec(&s, (uint64_t)a->g.fscan_hits);
    agx_dsink_str(&s, " cwait_fault_ends ");
    agx_dsink_dec(&s, (uint64_t)a->g.cwait_fault_ends);
    agx_dsink_str(&s, " cwait_last_t4_us ");
    agx_dsink_dec(&s, (uint64_t)a->g.cwait_last_t4_us);
    agx_dsink_str(&s, " cwait_last_end_us ");
    agx_dsink_dec(&s, (uint64_t)a->g.cwait_last_end_us);
    agx_dsink_str(&s, " psnap_lines "); /* SECS6 */
    agx_dsink_dec(&s, (uint64_t)a->g.s6.psnap_lines);
    agx_dsink_str(&s, " psnap_changes "); /* SECS6 */
    agx_dsink_dec(&s, (uint64_t)a->g.s6.psnap_changes);
    agx_dsink_str(&s, " psnap_gbad "); /* SECS6 */
    agx_dsink_dec(&s, (uint64_t)a->g.s6.psnap_gbad);
    agx_dsink_str(&s, " umag_checks "); /* SECS6 */
    agx_dsink_dec(&s, (uint64_t)a->g.s6.umag_checks);
    agx_dsink_str(&s, " umag_bad "); /* SECS6 */
    agx_dsink_dec(&s, (uint64_t)a->g.s6.umag_bad);
    agx_dsink_str(&s, " umag_repairs "); /* SECS6 */
    agx_dsink_dec(&s, (uint64_t)a->g.s6.umag_repairs);
    agx_dsink_str(&s, " umag_last_rule "); /* SECS6 */
    agx_dsink_dec(&s, (uint64_t)a->g.s6.umag_last_rule);
    agx_dsink_str(&s, " umag_us_last "); /* SECS6 */
    agx_dsink_dec(&s, (uint64_t)a->g.s6.umag_us_last);
    agx_dsink_str(&s, " umag_us_max "); /* SECS6 */
    agx_dsink_dec(&s, (uint64_t)a->g.s6.umag_us_max);
    agx_dsink_str(&s, " rfsattr_hits "); /* SECS6 */
    agx_dsink_dec(&s, (uint64_t)a->g.s6.rfsattr_hits);
    agx_dsink_str(&s, " gpu_lost ");
    agx_dsink_dec(&s, (uint64_t)a->gpu_lost);
    agx_dsink_str(&s, " eng_hung ");
    agx_dsink_dec(&s, (uint64_t)a->eng_hung);
    agx_dsink_str(&s, " last_refused_vstatus "); /* KREJ */
    agx_dsink_dec(&s, (uint64_t)(ULONG)a->refused_last_vstatus);
    agx_dsink_str(&s, " blob_by_vstatus");
    for (unsigned v = 0; v < 32u; v++)
        if (a->refused_vstatus_n[v] != 0) {
            agx_dsink_str(&s, " ");
            agx_dsink_dec(&s, v);
            agx_dsink_str(&s, ":");
            agx_dsink_dec(&s, (uint64_t)a->refused_vstatus_n[v]);
        }
    agx_dsink_str(&s, "\nGPUDIAG scv: calls "); /* D3D11-PATH D.13 */
    agx_dsink_dec(&s, (uint64_t)a->scv_n);
    agx_dsink_str(&s, " queued ");
    agx_dsink_dec(&s, (uint64_t)a->scv_queued);
    agx_dsink_str(&s, " empty ");
    agx_dsink_dec(&s, (uint64_t)a->scv_empty);
    agx_dsink_str(&s, " orphan ");
    agx_dsink_dec(&s, (uint64_t)a->scv_orphan);
    agx_dsink_str(&s, " failed ");
    agx_dsink_dec(&s, (uint64_t)a->scv_err);
    agx_dsink_str(&s, " last_fail_why ");
    agx_dsink_dec(&s, (uint64_t)(ULONG)a->scv_err_why);
    agx_dsink_str(&s, " last_fail_st ");
    agx_dsink_hex(&s, (uint64_t)(ULONG)a->scv_err_st, 8);
    agx_dsink_str(&s, " compl_refused ");
    agx_dsink_dec(&s, (uint64_t)a->compl_refused);
    agx_dsink_str(&s, " compl_miss ");
    agx_dsink_dec(&s, (uint64_t)a->compl_miss);
    agx_dsink_str(&s, " pb_refused ");
    agx_dsink_dec(&s, (uint64_t)a->pb_refused);
    agx_dsink_str(&s, " pb_cmo_bytes "); /* ZEROFILL: bytes cleaned by KMD CPU writes / reads of GPU-shared memory */
    agx_dsink_dec(&s, (uint64_t)a->pb_cmo_bytes);
    agx_dsink_str(&s, " pb_ops fill ");
    agx_dsink_dec(&s, (uint64_t)a->pb_fill_n);
    agx_dsink_str(&s, " transfer ");
    agx_dsink_dec(&s, (uint64_t)a->pb_xfer_n);
    agx_dsink_str(&s, " vfill ");
    agx_dsink_dec(&s, (uint64_t)a->pb_vfill_n);
    agx_dsink_str(&s, " vtransfer ");
    agx_dsink_dec(&s, (uint64_t)a->pb_vxfer_n);
    agx_dsink_str(&s, " compl_own "); /* D3D11-PATH D.15 */
    agx_dsink_dec(&s, (uint64_t)a->compl_own);
    agx_dsink_str(&s, " compl_legacy ");
    agx_dsink_dec(&s, (uint64_t)a->compl_legacy);
    agx_dsink_str(&s, " compl_cookie_bad ");
    agx_dsink_dec(&s, (uint64_t)a->compl_cookie_bad);
    agx_dsink_str(&s, "\n");
    {   /* D3D11-PATH D.30: the submission queue per context */
        struct agx_subq_ctxstate qs[AGX_SUBQ_MAX];
        unsigned entries = 0;
        const unsigned qn = agx_wddm_queue_states(a, qs, &entries);

        agx_dsink_str(&s, "GPUDIAG queue: entries ");
        agx_dsink_dec(&s, entries);
        agx_dsink_str(&s, " contexts ");
        agx_dsink_dec(&s, qn);
        agx_dsink_str(&s, " pushed ");
        agx_dsink_dec(&s, (uint64_t)a->sq.n_render_in);
        agx_dsink_str(&s, " ran ");
        agx_dsink_dec(&s, (uint64_t)a->sq.n_render_out);
        agx_dsink_str(&s, " stuck ");
        agx_dsink_dec(&s, (uint64_t)a->sq_stuck_n);
        agx_dsink_str(&s, " last_stuck_fence ");
        agx_dsink_dec(&s, (uint64_t)(ULONG)a->sq_stuck_fence);
        agx_dsink_str(&s, " last_stuck_wait ");
        agx_dsink_str(&s, agx_subq_wait_str((enum agx_subq_wait)a->sq_stuck_why));
        agx_dsink_str(&s, " kicks ");
        agx_dsink_dec(&s, (uint64_t)a->sq_kick_n);
        agx_dsink_str(&s, " tdr_hold ");
        agx_dsink_dec(&s, (uint64_t)a->tdr_hold);
        agx_dsink_str(&s, "\n");
        for (unsigned k = 0; k < qn; k++) {
            agx_dsink_str(&s, "GPUDIAG qctx ");
            agx_dsink_hex(&s, (uint64_t)(ULONG_PTR)qs[k].ctx, 0);
            agx_dsink_str(&s, " queued ");
            agx_dsink_dec(&s, qs[k].queued);
            agx_dsink_str(&s, " running ");
            agx_dsink_dec(&s, qs[k].running);
            agx_dsink_str(&s, " empty ");
            agx_dsink_dec(&s, qs[k].empty);
            agx_dsink_str(&s, " oldest_fence ");
            agx_dsink_dec(&s, qs[k].oldest_fence);
            agx_dsink_str(&s, " age_ms ");
            agx_dsink_dec(&s, qs[k].oldest_age_ms);
            agx_dsink_str(&s, " waits ");
            agx_dsink_str(&s, agx_subq_wait_str(qs[k].wait));
            agx_dsink_str(&s, " on_fence ");
            agx_dsink_dec(&s, qs[k].wait_fence);
            agx_dsink_str(&s, "\n");
        }
    }
    {   /* D3D11-PATH D.15: the newest SCV / completion events, newest first (ctx/compl: va = the word's VA, pa = the page written; scv: pa = the process; ctx: aux 0 ok, 1 not mapped, 2 bad cookie, 3 unmappable) */
        const uint32_t last = (uint32_t)a->evr_seq;

        for (unsigned k = 0; k < AGX_EVRING_N; k++) {
            const struct agx_evrec *e = agx_evring_newest(&a->evr, last, k);

            if (e == NULL)
                break;
            agx_dsink_str(&s, "GPUDIAG ev ");
            agx_dsink_dec(&s, e->seq);
            agx_dsink_str(&s, " ms ");
            agx_dsink_dec(&s, e->ms);
            agx_dsink_str(&s, " ");
            agx_dsink_str(&s, agx_ev_kind_str(e->kind));
            agx_dsink_str(&s, " fence ");
            agx_dsink_dec(&s, e->fence);
            agx_dsink_str(&s, " ctx ");
            agx_dsink_hex(&s, e->ctx, 0);
            agx_dsink_str(&s, " va ");
            agx_dsink_hex(&s, e->va, 0);
            agx_dsink_str(&s, " pa ");
            agx_dsink_hex(&s, e->pa, 0);
            agx_dsink_str(&s, " val ");
            agx_dsink_hex(&s, e->val, 0);
            agx_dsink_str(&s, " aux ");
            agx_dsink_dec(&s, e->aux);
            agx_dsink_str(&s, "\n");
        }
    }
    return s.len;
}

/* IOCTL_AGXSYS_GET_GPUSTATE */
static long agx_wddm_ctl_gpustate(void *ctx, unsigned long which, char *out, unsigned long cap, unsigned long *got, unsigned long *hang_n, unsigned long *hang_fence)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)ctx;
    struct agx_diag_opts o = {0};
    size_t n;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (cap < AGX_DIAG_BYTES)
        return STATUS_BUFFER_TOO_SMALL;
    *hang_n = a->diag_n;
    *hang_fence = a->diag_fence;
    if (InterlockedCompareExchange(&a->diag_busy, 1, 0) != 0)
        return STATUS_DEVICE_BUSY;
    if (which == 1 || which >= AGXSYS_GPUSTATE_HANG_NO) { /* FWREC2.md Q3: 1 = the newest report, AGXSYS_GPUSTATE_HANG_NO + n = report #n while the ring keeps it */
        const ULONG no = which == 1 ? a->diag_n : which - AGXSYS_GPUSTATE_HANG_NO;
        const unsigned k = no != 0 ? agx_diag_keep_slot(no) : 0;

        if (a->diag_n == 0 || no == 0 || a->diag_no[k] != no) {
            InterlockedExchange(&a->diag_busy, 0);
            return STATUS_NO_DATA_DETECTED;
        }
        RtlCopyMemory(out, a->diag_hang[k], a->diag_len_k[k]);
        out[a->diag_len_k[k]] = 0;
        *got = a->diag_len_k[k];
        *hang_fence = a->diag_fence_k[k];
    } else {
        if (InterlockedCompareExchange(&a->life.hw_up, 1, 1) == 0 || a->stub_start || a->life.detached) {
            InterlockedExchange(&a->diag_busy, 0);
            return STATUS_DEVICE_NOT_READY;
        }
        o.reason = "agxlog -g";
        o.hung_slot = -1;
        n = agx_gpudiag_report(&a->g, &a->rpool, &o, out, AGX_DIAG_BYTES);
        if (cap > n)
            n += agx_wddm_churn_text(a, out + n, cap - n); /* the churn lines follow while the output buffer has room */
        if (cap > n)
            n += agx_wddm_pool_text(a, out + n, cap - n);
        *got = (unsigned long)n;
    }
    InterlockedExchange(&a->diag_busy, 0);
    return STATUS_SUCCESS;
}

/* IOCTL_AGXSYS_KNOB (FULLRESET.md Q5, core/agx_knob.h): read or set one runtime knob of this adapter. Under the job mutex, so no job runs with half a change
 * (the waits are bounded by the job's own timeout; a hung job holds the mutex until its recovery, and the knob then waits behind it). The registry is not written. */
static long agx_wddm_ctl_knob(void *ctx, struct agxsys_knob_io *io)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)ctx;
    const int id = agx_knob_find(io->name, AGXSYS_KNOB_NAME);
    uint32_t refuse = (uint32_t)a->prm.refuse_submit;
    uint32_t inject = (uint32_t)a->test_inject, bank1 = 0;
    struct agx_knob_targets t;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (id < 0) {
        io->status = AGX_KNOB_UNKNOWN;
        return STATUS_SUCCESS;
    }
    if (io->op == 1 && agx_knob_check((unsigned)id, (uint32_t)io->value) != AGX_KNOB_OK) {
        io->status = AGX_KNOB_RANGE;
        return STATUS_SUCCESS;
    }
    t.uma_reserve_fixed = &a->g.uma_reserve_fixed;
    t.rec_pb_release = &a->g.rec_pb_release;
    t.rec_keep_queues = &a->g.rec_keep_queues;
    t.kick_spin_us = &a->g.kick_spin_us;
    t.kick_once = &a->g.kick_once;
    t.chain_dep_ta = &a->g.chain_dep_ta;
    t.flush_exact = &a->os.flush_exact;
    t.chain_passes = &a->g.chain_passes;
    t.chain_rtm_cap_kib = &a->g.chain_rtm_cap_kib;
    t.chain_late = &a->g.chain_late;
    t.rtm_zero_pass_off = &a->g.dev.rtm_zero_pass_off;
    t.chain_replay = &a->g.chain_replay;
    t.chain_rep_fault = &a->g.chain_rep_fault;
    t.perf_ledger = &a->g.perf_ledger;
    t.perf_floor_rt = &a->g.perf_floor_rt;
    t.fa_idle_tol = &a->g.fa_idle_tol;
    t.fa_timer_us = &a->g.fa_timer_us;
    t.fa_fixed = &a->g.fa_fixed;
    t.uat_user_cached = &a->g.uat_user_cached;
    t.burst_floor = &a->g.burst_floor;
    t.burst_hold_ms = &a->g.burst_hold_ms;
    t.gpu_busy_hint = &a->g.gpu_busy_hint;
    t.icache_inv_off = &a->g.icache_inv_off;
    t.icache_wait_last = &a->g.icache_wait_last;
    t.icache_skip_same = &a->g.icache_skip_same;
    t.rtm_zero_need = &a->g.dev.rtm_zero_need;
    t.cache_scope = &a->g.cache_scope;
    t.devctl_no_pwr_cookie = &a->g.devctl_no_pwr_cookie;
    t.refuse_submit = &refuse;
    t.test_inject = &inject;
    t.psnap = &a->g.s6.psnap;
    t.uma_guard = &a->g.s6.uma_guard;
    t.rfault_attr = &a->g.s6.rfault_attr;
    t.bank1_dump = &bank1;
    (void)KeWaitForSingleObject(&a->job_mutex, Executive, KernelMode, FALSE, NULL);
    if (InterlockedCompareExchange(&a->life.hw_up, 1, 1) == 0 || a->life.detached) {
        (void)KeReleaseMutex(&a->job_mutex, FALSE);
        io->status = AGX_KNOB_NOT_READY;
        return STATUS_SUCCESS;
    }
    io->old = agx_knob_read(&t, (unsigned)id);
    if (io->op == 1) {
        agx_knob_apply(&t, (unsigned)id, (uint32_t)io->value);
        if (id == AGX_KNOB_REFUSE_SUBMIT) {
            a->prm.refuse_submit = refuse;
            InterlockedExchange(&a->refuse_seen, 0); /* counted from the set */
        }
        if (id == AGX_KNOB_TEST_INJECT)
            InterlockedExchange(&a->test_inject, (LONG)inject);
        if (id == AGX_KNOB_PSNAP && io->value != 0) { /* SECS6: a fresh run of lines (the first 128 are all printed) */
            a->g.s6.psnap_n = 0;
            a->g.s6.last[0].valid = a->g.s6.last[1].valid = a->g.s6.last[2].valid = 0;
        }
        if (id == AGX_KNOB_PERF_LEDGER) { /* NATIVE-PERF S0: the CQ stamps follow the knob (KickLat's own bit 0 stays); a fresh busy baseline; the ledger starts empty on a switch on */
            a->g.kick_lat = (uint32_t)((a->prm.kick_lat & 1u) | (a->prm.job_stamps ? 2u : 0u) | (io->value ? 1u : 0u));
            a->prm.perf_ledger = io->value;
            a->g.dev.prep_split = io->value >= 2u ? 1u : 0u; /* BYSTANDER: PerfLedger 2 also logs PREPSPLIT lines (the steps of agx_rnd_prepare) */
            a->pl_busy_ok = FALSE;
            if (io->old == 0 && io->value != 0) {
                KIRQL pirql;

                KeAcquireSpinLock(&a->pl_lock, &pirql);
                agx_pl_init(&a->pl);
                KeReleaseSpinLock(&a->pl_lock, pirql);
                a->pl_t_emit = 0;
            }
        }
        if (id == AGX_KNOB_PERF_FLOOR_RT || id == AGX_KNOB_FA_IDLE_TOL || id == AGX_KNOB_FA_TIMER_US || id == AGX_KNOB_FA_FIXED) { /* GPUFLOOR: the job mutex is held, no job runs with half a change */
            a->prm.perf_floor_rt = a->g.perf_floor_rt;
            a->prm.fa_idle_tol = a->g.fa_idle_tol;
            a->prm.fa_timer_us = a->g.fa_timer_us;
            a->prm.fa_fixed = a->g.fa_fixed;
            agx_wddm_gf_apply(a, "knob", id == AGX_KNOB_PERF_FLOOR_RT, id != AGX_KNOB_PERF_FLOOR_RT);
            if (id == AGX_KNOB_PERF_FLOOR_RT)
                InterlockedExchange(&a->bf_reset, 1); /* BURSTFLOOR: cfg+0xec was written under the policy */
        }
        if (id == AGX_KNOB_UMA_GUARD)
            a->g.s6.umag_last = UINT32_MAX; /* the next job is checked whatever its context */
        if (id == AGX_KNOB_BANK1_DUMP && io->value != 0) /* SECNEXT: read only. The job mutex does not exclude DDI submits or context create / destroy (they hold the submit gate, and a failed
                                                           * slot-2 / leaf allocation frees a table page it had published): the dump also takes the gate, tried for up to 3 s like GET_SNAP (a try, so no lock-order wait) */
        {
            LARGE_INTEGER ms1;
            unsigned tries;

            ms1.QuadPart = -10000LL; /* 1 ms, relative */
            for (tries = 0; tries < 3000 && !agx_wddm_gate_enter(a); tries++)
                (void)KeDelayExecutionThread(KernelMode, FALSE, &ms1);
            if (tries < 3000) {
                agx_gpu_bank1_dump(&a->g, &a->rpool);
                agx_wddm_gate_leave(a);
            } else {
                agx_log(&a->os.os, "agxkmd: bank1: not dumped: the submit gate was not free for 3 s\n");
            }
            bank1 = 0;
        }
        /* the agx_params mirror: a StartDevice of this instance would read the registry again anyway; the mirror keeps the log lines that print prm honest */
        switch (id) {
        case AGX_KNOB_UMA_RESERVE_FIXED: a->prm.uma_reserve_fixed = io->value; break;
        case AGX_KNOB_REC_PB_RELEASE: a->prm.rec_pb_release = io->value; break;
        case AGX_KNOB_REC_KEEP_QUEUES: a->prm.rec_keep_queues = io->value; break;
        case AGX_KNOB_KICK_SPIN_US: a->prm.kick_spin_us = io->value; break;
        case AGX_KNOB_KICK_ONCE: a->prm.kick_once = io->value; break;
        case AGX_KNOB_FLUSH_EXACT: a->prm.flush_exact = io->value; break;
        case AGX_KNOB_CHAIN_DEP_TA: a->prm.chain_dep_ta = io->value; break;
        case AGX_KNOB_CHAIN_PASSES: a->prm.chain_passes = io->value; break;
        case AGX_KNOB_CHAIN_RTM_CAP: a->prm.chain_rtm_cap = io->value; break;
        case AGX_KNOB_CHAIN_LATE: a->prm.chain_late = io->value; break;
        case AGX_KNOB_RTM_ZERO_PASS: a->prm.rtm_zero_pass = io->value; break;
        case AGX_KNOB_ICACHE_INV: a->prm.icache_inv = io->value; break;
        case AGX_KNOB_ICACHE_SKIP: a->prm.icache_skip = io->value; break;
        case AGX_KNOB_RTM_ZERO_NEED: a->prm.rtm_zero_need = io->value; break;
        case AGX_KNOB_CACHE_SCOPE: a->prm.cache_scope = io->value; break;
        case AGX_KNOB_UAT_USER_CACHED: a->prm.uat_user_cached = io->value; break; /* CACHEMAP */
        case AGX_KNOB_BURST_FLOOR: a->prm.burst_floor = io->value; break; /* BURSTFLOOR: the submission thread reads g.burst_floor at the next job / idle; a set to 0 drops the floor there (within the hold time at most) */
        case AGX_KNOB_BURST_HOLD_MS: a->prm.burst_hold_ms = io->value; break;
        case AGX_KNOB_GPU_BUSY_HINT: a->prm.gpu_busy_hint = io->value; break; /* R29(b): the submission thread reads g.gpu_busy_hint at the next job; a set to 0 sends the IDLE there */
        case AGX_KNOB_DEVCTL_PWR_COOKIE: a->prm.devctl_pwr_cookie = io->value; break;
        default: break;
        }
        agx_log(&a->os.os, "agxkmd: knob %s %lu -> %lu (runtime, IOCTL_AGXSYS_KNOB; the registry is unchanged)\n", agx_knob_def((unsigned)id)->name, io->old, io->value);
    }
    io->value = agx_knob_read(&t, (unsigned)id);
    (void)KeReleaseMutex(&a->job_mutex, FALSE);
    io->status = AGX_KNOB_OK;
    return STATUS_SUCCESS;
}

/* IOCTL_AGXSYS_GET_SCANOUT (P9HANG.md Round 21c): the primary the panel shows, raw, a chunk per call (agx_wdisp_scanout); the status is in the header, never an error code */
static long agx_wddm_ctl_scanout(void *ctx, unsigned long offset, unsigned long want_seq, unsigned char *dst, unsigned long cap, struct agxsys_scanout_hdr *hdr, unsigned long *got)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)ctx;
    struct agx_scancap_src s;
    ULONG n;

    *got = 0;
    RtlZeroMemory(hdr, sizeof *hdr);
    if (!a->disp.on) {
        n = 0;
        RtlZeroMemory(&s, sizeof s);
        s.status = AGX_SCAN_OFF;
    } else {
        n = agx_wdisp_scanout(&a->disp, offset, want_seq, dst, cap, &s);
    }
    hdr->magic = AGXSYS_SCANOUT_MAGIC;
    hdr->version = 1;
    hdr->status = s.status;
    hdr->seq = s.seq;
    hdr->width = s.w;
    hdr->height = s.h;
    hdr->pitch = s.pitch;
    hdr->layout = s.compressed ? AGXSYS_SCANOUT_COMPRESSED : AGXSYS_SCANOUT_LINEAR;
    hdr->format = s.swiz_rb ? AGXSYS_SCANOUT_FMT_RGBA8 : AGXSYS_SCANOUT_FMT_BGRA8;
    hdr->route = s.boot_route ? AGXSYS_SCANOUT_ROUTE_BOOT : AGXSYS_SCANOUT_ROUTE_SLOT;
    hdr->total = s.total;
    hdr->offset = offset;
    hdr->got = n;
    hdr->data_bytes = s.data_bytes;
    hdr->tag_bytes = s.tag_bytes;
    hdr->pid = s.pid;
    hdr->addr = (ULONGLONG)s.addr;
    *got = n;
    return STATUS_SUCCESS;
}

/* IOCTL_AGXSYS_GET_SNAP (SECS6-DESIGN 1.2): a chunk of the pool snapshot file, taken under the submit gate (no job in flight), read only. The gate is tried for up to 3 s; the status is in the header. */
static long agx_wddm_ctl_snap(void *ctx, unsigned long offset, unsigned long want_seq, unsigned char *dst, unsigned long cap, struct agxsys_snap_out *hdr, unsigned long *got)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)ctx;
    LARGE_INTEGER ms1;
    unsigned tries;
    uint32_t total = 0, n = 0;

    *got = 0;
    RtlZeroMemory(hdr, sizeof *hdr);
    hdr->magic = AGXSYS_SNAP_MAGIC;
    hdr->version = 1;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    ms1.QuadPart = -10000LL; /* 1 ms, relative */
    for (tries = 0; tries < 3000 && !agx_wddm_gate_enter(a); tries++)
        (void)KeDelayExecutionThread(KernelMode, FALSE, &ms1);
    if (tries >= 3000) {
        hdr->status = AGXSYS_SNAP_BUSY;
        return STATUS_SUCCESS;
    }
    if (InterlockedCompareExchange(&a->life.hw_up, 1, 1) == 0 || a->life.detached) {
        agx_wddm_gate_leave(a);
        return STATUS_DEVICE_NOT_READY;
    }
    hdr->seq = (ULONG)a->scv_n + 1u; /* the jobs completed so far; +1 so that a chunk of a valid file never carries 0 */
    if (want_seq != 0 && want_seq != hdr->seq) {
        hdr->status = AGXSYS_SNAP_CHANGED;
        agx_wddm_gate_leave(a);
        return STATUS_SUCCESS;
    }
    n = agx_gpu_s6_snap_read(&a->g, (uint32_t)a->scv_n, (uint32_t)offset, dst, (uint32_t)cap, &total);
    agx_wddm_gate_leave(a);
    hdr->status = total == 0 ? AGXSYS_SNAP_NONE : AGXSYS_SNAP_OK;
    hdr->total = total;
    hdr->offset = (ULONG)offset;
    hdr->got = n;
    *got = n;
    return STATUS_SUCCESS;
}

static const struct agx_ctl_ops g_ctl_ops = {agx_wddm_ctl_get_log, agx_wddm_ctl_rerun, agx_wddm_ctl_gpustate, agx_wddm_ctl_knob, agx_wddm_ctl_scanout, agx_wddm_ctl_snap};

/* ---- m1b: the backing of segment 1 ------------------------------------------------------------------------------------------------------ */
/* MemModel 1 / 2: segment 1 is contiguous NON-PAGED Windows memory taken here (not the hypervisor's reserved range, which stays for the firmware-shared pool and the descriptor): MmAllocateContiguousMemorySpecifyCache,
 * cached, below 2^42 (the UAT's output field), 64 KB aligned inside the block, zeroed, freed at StopDevice. A failed request is halved down to 16 MiB. [unverified: that VidMm accepts OS-owned RAM as a CpuVisible
 * local segment; that a 256 MiB contiguous request succeeds late in a boot; the cache attribute VidMm's CPU view and the GPU need.] */
static void agx_wddm_cmo(AGX_ADAPTER *a, PVOID p, UINT64 len); /* ZEROFILL, defined with the paging helpers */

static void agx_wddm_seg_alloc(AGX_ADAPTER *a)
{
    uint64_t want = (uint64_t)a->prm.mem_seg_mib << 20;
    PHYSICAL_ADDRESS lo, hi, bound;

    lo.QuadPart = 0;
    hi.QuadPart = (1ll << 42) - 1;
    bound.QuadPart = 0;
    a->seg_raw = NULL;
    a->seg_va = NULL;
    a->seg_pa = a->seg_bytes = 0;
    a->nxseg = 0;
    for (; want >= (16ull << 20); want >>= 1) {
        void *raw = MmAllocateContiguousMemorySpecifyCache((SIZE_T)(want + AGX_MM_PAGE64), lo, hi, bound, MmCached);

        if (raw != NULL) {
            PHYSICAL_ADDRESS pa = MmGetPhysicalAddress(raw);
            const uint64_t pa64 = ((uint64_t)pa.QuadPart + (AGX_MM_PAGE64 - 1)) & ~(uint64_t)(AGX_MM_PAGE64 - 1);

            a->seg_raw = raw;
            a->seg_va = (UCHAR *)raw + (pa64 - (uint64_t)pa.QuadPart);
            a->seg_pa = pa64;
            a->seg_bytes = want;
            RtlZeroMemory(a->seg_va, (SIZE_T)want);
            agx_wddm_cmo(a, a->seg_va, want); /* ZEROFILL: the zeros reach DRAM, not only the cache (the block last held anything) */
            a->xseg[0] = (struct agx_xl_seg){AGX_MM_SEG_GPU_BASE, pa64, want};
            a->nxseg = 1;
            agx_log(&a->os.os, "agxkmd: segment 1 backing: %llu MiB contiguous at PA 0x%llx (requested %lu MiB)\n", (unsigned long long)(want >> 20), (unsigned long long)pa64, a->prm.mem_seg_mib);
            return;
        }
        agx_log(&a->os.os, "agxkmd: segment 1 backing: %llu MiB contiguous allocation failed, trying half\n", (unsigned long long)(want >> 20));
    }
    agx_log(&a->os.os, "agxkmd: segment 1 backing: NONE (no contiguous block >= 16 MiB): the segment is reported without memory, allocations are refused\n");
}

static void agx_wddm_seg_free(AGX_ADAPTER *a)
{
    if (a->seg_raw != NULL && a->disp.seg_keep) {
        /* DISPLAY.md 12 (084): the monitor still maps a primary of this segment (UNMAP refused at the display stop): the display coprocessor may read it, so it is never freed */
        agx_log(&a->os.os, "agxkmd: segment 1 (%llu MiB at PA 0x%llx) is NOT freed: a primary in it is still mapped for the display (leaked on purpose)\n", (unsigned long long)(a->seg_bytes >> 20),
                (unsigned long long)a->seg_pa);
        a->seg_raw = NULL;
        a->seg_va = NULL;
        a->seg_bytes = 0;
        a->nxseg = 0;
        return;
    }
    if (a->seg_raw != NULL)
        MmFreeContiguousMemory(a->seg_raw);
    a->seg_raw = NULL;
    a->seg_va = NULL;
    a->seg_bytes = 0;
    a->nxseg = 0;
}

/* DISPLAY.md stage 2A: the adapter side of wddm/agx_wdisp.c (defined with the allocation DDIs) */
static void *agx_wddm_disp_seg_ptr(void *ctx, UINT seg, UINT64 addr, UINT64 bytes);
static _Bool agx_wddm_disp_alloc_desc(void *ctx, HANDLE h, struct agx_m2_alloc *d, UINT64 *bytes);
static _Bool agx_wddm_disp_seg_pa(void *ctx, UINT seg, UINT64 addr, UINT64 bytes, UINT64 *pa);
struct agx_wddm_alloc;
static _Bool agx_wddm_disp_alloc(const struct agx_wddm_alloc *al);
static void *agx_wddm_disp_pa_va(void *ctx, UINT64 pa, UINT64 bytes);
static void agx_wddm_disp_render_fence(void *ctx, UINT64 *queued, UINT64 *done);
static void agx_wddm_disp_settle(void *ctx);

/* the source / child counts of a successful start: 1 / 1 with the display on, 0 / 0 render-only */
static void agx_wddm_disp_counts(const AGX_ADAPTER *a, PULONG sources, PULONG children)
{
    *sources = a->disp.on ? 1u + agx_wext_extra(&a->disp) : 0u;   /* W3 B4: + 4 with DisplayExt 1 */
    *children = a->disp.on ? 1u + agx_wext_extra(&a->disp) : 0u;
}

static NTSTATUS AgxDdiStartDevice(IN_CONST_PVOID MiniportDeviceContext, IN_PDXGK_START_INFO DxgkStartInfo,
                                  IN_PDXGKRNL_INTERFACE DxgkInterface,
                                  OUT_PULONG NumberOfVideoPresentSources, OUT_PULONG NumberOfChildren)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)MiniportDeviceContext;
    DXGK_DEVICE_INFO info;
    NTSTATUS status;
    uint64_t winram_top;
    struct agx_gpu_light_cfg cfg = {0};
    agx_status st;
    uint64_t t_start;
    _Bool rehooked = 0;

    UNREFERENCED_PARAMETER(DxgkStartInfo);
    agx_trace("StartDevice enter", 0, 0);
    /* agx_rtkit_boot and agx_rtkit_gfx_init block, the registry read needs PASSIVE_LEVEL too */
    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    *NumberOfVideoPresentSources = 0; /* render-only: no VidPn sources, no children; the display stays with Microsoft Basic Display. Set up front so every return path (even a failing one) says so. */
    *NumberOfChildren = 0;
    a->dxgk = *DxgkInterface;
    if (g_drv != NULL && agx_ctl_created()) {
        agx_crumb("StartDevice: before agx_ctl_hook");
        (void)agx_ctl_hook(g_drv, &rehooked);
        if (rehooked)
            agx_trace("StartDevice control hook re-installed (dxgkrnl had replaced it)", 0, 0);
    }
    RtlZeroMemory(&info, sizeof(info));
    agx_crumb("StartDevice: before DxgkCbGetDeviceInformation");
    status = a->dxgk.DxgkCbGetDeviceInformation(a->dxgk.DeviceHandle, &info);
    agx_crumb("DxgkCbGetDeviceInformation -> 0x%08lx", (unsigned long)status);
    if (!NT_SUCCESS(status)) {
        agx_trace("StartDevice DxgkCbGetDeviceInformation", status, 1);
        return status;
    }
    agx_trace("StartDevice device information", 0, 0);
    /* H2-INIT6 P-LOG: arm the guest-RAM log mirror before anything of this start logs, so the parameters and the resource list are in it (and the AGX_INIT_PROBE binary mirrors too). A 16 KiB coherent page; the
     * ladders publish its PA at handoff+0x10. Allocation failure means no mirror for this start: the run continues unchanged, the DbgPrint log is unaffected. */
    agx_crumb("StartDevice: before the log mirror alloc");
    {
        uint64_t logpa = 0;
        void *logpage = agx_alloc_coherent(&a->os.os, AGX_LOGBUF_PAGE, AGX_LOGBUF_PAGE, &logpa);

        if (logpage != NULL && logpa != 0)
            agx_os_wdm_logbuf_arm(&a->os, logpage, logpa);
        else {
            if (logpage != NULL)
                agx_free_coherent(&a->os.os, logpage, AGX_LOGBUF_PAGE);
            agx_log(&a->os.os, "agx: log mirror not armed (alloc_coherent failed): this start has no P-LOG\n");
        }
    }
    {
        KIRQL irql;

        KeAcquireSpinLock((PKSPIN_LOCK)&a->os.log_lock, &irql);
        agx_crumb_replay(&a->os.logbuf, 16); /* the DriverEntry / AddDevice lines ride in this instance's P-LOG too */
        KeReleaseSpinLock((PKSPIN_LOCK)&a->os.log_lock, irql);
    }
    agx_crumb("StartDevice: before params_read");
    agx_params_read(&a->prm, &a->os.os);
    agx_params_read_start(&a->prm, &a->os.os); /* swap2: SharedGpuOnly, StartDevice only */
    /* SECS0: the user-context mapping policy, before the attach adopts the parked slots (agx_life_attach reconciles them) and before any context is created */
    a->g.render_user_off = (uint32_t)a->prm.render_user_off;
    a->g.ksm_user_off = (uint32_t)a->prm.ksm_user_off;
    a->g.s6.uma_guard = (uint32_t)a->prm.uma_guard; /* SECNEXT: the defaults 1 / 1 (registry UmaGuard / RFaultAttr override; agxlog -k still sets them at run time) */
    a->g.s6.rfault_attr = (uint32_t)a->prm.rfault_attr;
    a->g.s6.umag_last = UINT32_MAX;
    agx_log(&a->os.os, "agxkmd: SECNEXT: effective UmaGuard %u (default %u), RFaultAttr %u (default %u, named non-dwm processes only)\n", (unsigned)a->g.s6.uma_guard, (unsigned)AGX_UMA_GUARD_DEFAULT,
            (unsigned)a->g.s6.rfault_attr, (unsigned)AGX_RFAULT_ATTR_DEFAULT);
    agx_log(&a->os.os, "agxkmd: SECDEF: effective RenderUserOff 0x%lx (render buffers kept out of the user contexts; default 0x%x, 0 = the 199 masks), KsmUserOff 0x%lx (KSM buffers kept out; default 0x%x); PML / PMB / RTM always stay\n", a->prm.render_user_off, (unsigned)AGX_RND_USER_OFF_DEFAULT, a->prm.ksm_user_off, (unsigned)AGX_KSM_USER_OFF_DEFAULT);
    {
        KIRQL tirql;
        uint64_t keep[AGX_TDRB_MAX];
        unsigned nk = 0;

        KeAcquireSpinLock(&a->tdrb_lock, &tirql); /* a restart keeps the resets already in dxgkrnl's history (its window does not restart with us) */
        for (unsigned i = 0; i < a->tdrb.n; i++)
            keep[nk++] = a->tdrb.t_ms[(a->tdrb.head + i) % AGX_TDRB_MAX];
        agx_tdrb_init(&a->tdrb, (uint32_t)a->prm.tdr_limit_count, (uint32_t)a->prm.tdr_limit_time);
        for (unsigned i = 0; i < nk; i++)
            agx_tdrb_note(&a->tdrb, keep[i]);
        KeReleaseSpinLock(&a->tdrb_lock, tirql);
        agx_log(&a->os.os, "agxkmd: TDR budget: TdrGuard %lu, dxgkrnl TdrLimitCount %lu TdrLimitTime %lu (0 = default) -> %u adapter reset(s) per %llu ms window before requests are held\n", a->prm.tdr_guard,
                a->prm.tdr_limit_count, a->prm.tdr_limit_time, agx_tdrb_allowed(&a->tdrb), (unsigned long long)a->tdrb.window_ms);
    }
    a->os.logbuf.keep = (unsigned)a->prm.log_keep; /* two firmwares log more than 80 lines: the tail is for this file's own verdict lines */
    a->os.logbuf.keep_prefix = "agxkmd:";
    a->os.logbuf.ring_head = AGX_WDDM_LOG_RING_HEAD; /* 090: the 088 display boot filled the 80 records before the first flip; the tail now rotates, the bring-up stays */
    /* m1b: the memory model, the TLBI mode and the render-context limit of this start (all registry values, re-read at every start) */
    if (a->prm.mem_model != 0 && g_mm_registered == 0) {
        agx_log(&a->os.os, "agxkmd: m1b: MemModel %lu asked but the driver was loaded with MemModel 0 (the GpuMmu DDIs are not in its table): staying at 0; unload (remove-device, scan) to change 0 <-> 1/2\n", a->prm.mem_model);
        a->prm.mem_model = 0;
    }
    (void)agx_mm_model_get((unsigned)a->prm.mem_model, &a->mm);
    agx_pblog_init(&a->pblog);
    {
        static const char *const tm[] = {"none", "EL1 tlbi aside1os", "EL2 monitor HVC", "EL1 + EL2"};
        const unsigned eff = agx_os_wdm_set_tlbi_mode(&a->os, (unsigned)a->prm.tlbi_mode);

        agx_log(&a->os.os, "agxkmd: TLB.md: TlbiMode %lu asked, %u in effect (%s; monitor GPU TLBI call version %u%s), TlbInvAll %lu (%s)\n", a->prm.tlbi_mode, eff, tm[eff & 3], a->os.tlbi_hvc_ver,
                a->prm.tlbi_mode >= 1 && eff == 0 ? ": NO usable GPU TLB invalidate (the monitor lacks the HVC or the mode is EL1 only): FAIL CLOSED, parks refuse, the first unmap that needs it marks the GPU LOST" : "", a->prm.tlb_inv_all,
                a->prm.tlb_inv_all == 2 ? "the user context's GPTBAT record is cycled (remove + TLBI, write + TLBI) before every job" :
                a->prm.tlb_inv_all ? "the user context's whole TLB is invalidated before every job" : "invalidate on unmap / remap only");
    }
    agx_log(&a->os.os, "agxkmd: m1b: MemModel %lu (%s, levels %u, va bits %u), PtUpdateMode %lu, PtePfn %lu, TlbiMode %lu, MaxRenderCtx %u (asked %lu), MemSegMiB %lu\n", a->prm.mem_model,
            a->mm.gpummu ? "GpuMmu" : "physical", a->mm.levels, a->mm.va_bits, a->prm.pt_update_mode, a->prm.pte_pfn, a->prm.tlbi_mode, agx_gpu_rctx_pool_set_limit(&a->rpool, (unsigned)a->prm.max_render_ctx),
            a->prm.max_render_ctx, a->prm.mem_seg_mib);
    agx_wddm_seg_alloc(a); /* m1e: the one memory segment of QAI 11 is backed for every MemModel */
    InterlockedExchange(&a->life.hw_up, 1);
    agx_crumb("StartDevice: before take_resources");
    status = agx_wddm_take_resources(a, info.TranslatedResourceList);
    if (!NT_SUCCESS(status))
        return agx_wddm_start_fail(a, "StartDevice resources", status);
    agx_trace("StartDevice resources", 0, 0);
    /* DISPLAY.md stage 2A: the display part is CPU-only (no GPU, no display register) and runs before the GPU start, so StartMode 0 can test it alone; it must run on this thread (dxgkrnl answers the POST
     * acquire only here). Not the POST device = render-only as before; a POST device whose buffer cannot be used fails the start (Basic Display fallback, a POST device with 0 sources is Code 43). */
    a->disp.on = FALSE;
    if (g_disp_registered && a->prm.display_mode) {
        const struct agx_wdisp_ops dops = {a, agx_wddm_disp_seg_ptr, agx_wddm_disp_alloc_desc, agx_wddm_disp_seg_pa, agx_wddm_disp_pa_va, agx_wddm_disp_render_fence, agx_wddm_disp_settle};
        const struct agx_wdisp_2b cfg2b = {(unsigned)a->prm.display_hz, (unsigned)a->prm.display_full_fence, (unsigned)a->prm.display_full_clean,
                                           (unsigned)a->prm.display_direct_flip, g_mpo3_registered, (unsigned)a->prm.display_mpo3_vsync, (unsigned)a->prm.display_ext, (unsigned)a->prm.display_ext_copy, (unsigned)a->prm.display_ext_hz_max}; /* DISPLAY.md 12 (084); PRIMARYLOSS.md; MPO3.md */

        agx_wddm_disp_umd_check(info.PhysicalDeviceObject); /* DISPLAY.md 8 (058) */
        status = agx_wdisp_start(&a->disp, &a->dxgk, &a->os.os, &dops, (unsigned)a->prm.display_copy_hz, (unsigned)a->prm.display_test_pattern, (unsigned)a->prm.display_fb_clean,
                                 a->prm.display_mode == 3 ? &cfg2b : NULL);
        if (!NT_SUCCESS(status))
            return agx_wddm_start_fail(a, "StartDevice display", status);
        a->disp.dst_inval_first = (a->prm.lazy_inval & 1u) ? TRUE : FALSE; /* NP-S1 review: the CPU blt's destination rows are invalidated before the write too (owed GPU-only targets) */
        if (a->disp.on)
            agx_crumb_pcr_flush("display ON"); /* DISPLAY.md 8 (048): the crumb ring on disk before anything of the display runs (047 hung with no flush at all) */
    } else if (g_disp_registered || a->prm.display_mode) {
        agx_log(&a->os.os, "agxkmd: display: DisplayMode %lu now, %u at load: render-only this start (a change needs the image unloaded: remove-device + scan, or a reboot)\n", a->prm.display_mode, g_disp_registered);
    }
    agx_trace(a->disp.on ? "StartDevice display ON" : "StartDevice display off", 0, 0);
    /* DISPLAY.md 10 (068): DisplayMode 2 flips only on the display-only path (agx_wdod.c, WARP DWM); this full start copies as DisplayMode 1 (2A) */
    if (a->disp.on && a->prm.display_mode == 2)
        agx_log(&a->os.os, "agxkmd: display: DisplayMode 2 on the full path: flips are display-only (068), this start copies (2A)\n");
    /* DISPLAY.md 7.6 / 10 (068), gate G1: DisplayFlipTest 1 with DisplayMode 0 (Basic Display keeps the panel): bars, checkerboard, boot framebuffer through the monitor, on a thread */
    if (a->prm.display_mode == 0 && a->prm.display_flip_test) {
        agx_log(&a->os.os, "agxkmd: display: DisplayFlipTest 1: the G1 self-test runs on its own thread (log lines \"flip test:\")\n");
        agx_wflip_selftest_start();
    }
#ifdef AGX_INIT_PROBE
    return agx_wddm_init_probe_start(a, NumberOfVideoPresentSources, NumberOfChildren);
#endif
    if (a->prm.start_mode == 0) {
        /* gate zero: dxgkrnl starts the adapter, the GPU is not touched (no register read, no firmware, no reserved range) */
        a->stub_start = 1;
        agx_log(&a->os.os, "agxkmd: start: STUB (StartMode 0): resources taken, the GPU is not touched\n");
        agx_crumb_note_slot("stub done");
        agx_trace("StartDevice stub done", 0, 0);
        agx_wddm_disp_counts(a, NumberOfVideoPresentSources, NumberOfChildren);
        return STATUS_SUCCESS;
    }
    a->stub_start = 0;
    agx_crumb_unpublish(); /* the ladders publish their own log page at handoff+0x10 and want the slot zero */
    RtlZeroMemory(&a->irq_log, sizeof(a->irq_log)); /* the first DPC of this start writes its line */
    RtlZeroMemory(&a->dmafence, sizeof(a->dmafence)); /* a new start has no fence in flight */
    a->fence_order = (a->disp.on || a->prm.fence_in_order) ? TRUE : FALSE; /* DISPLAY.md 8 (055) */
    a->fence_queued_n = a->fence_queued_logged = 0;
    agx_log(&a->os.os, "agxkmd: fence order of empty submissions: %s (DisplayMode %u at load, display %s, FenceInOrder %lu)\n", a->fence_order ? "kept (queued behind render requests)" : "completed at once (as before)",
            g_disp_registered, a->disp.on ? "on" : "off", a->prm.fence_in_order);
    /* S1-B: the Windows-owned-RAM bound the core checks every firmware-facing page against; without it the core checks would be off, which the invariant forbids */
    winram_top = agx_wddm_winram_top();
    agx_log(&a->os.os, "Windows-owned RAM top 0x%llx (%s)\n", (unsigned long long)winram_top, winram_top ? "MmGetPhysicalMemoryRanges" : "MmGetPhysicalMemoryRanges FAILED");
    if (winram_top == 0) {
        agx_log(&a->os.os, "agx: start refused: the Windows-owned-RAM bound is not available (S1-B)\n");
        return agx_wddm_start_fail(a, "StartDevice winram", STATUS_DEVICE_CONFIGURATION_ERROR);
    }
    if (agx_fwinit_magic_known(AGX_INIT_MAGIC_3514_60) != AGX_OK) {
        agx_log(&a->os.os, "agx: start refused: interface magic 0x%llx is not a known value\n", (unsigned long long)AGX_INIT_MAGIC_3514_60);
        return agx_wddm_start_fail(a, "StartDevice init magic", STATUS_DEVICE_CONFIGURATION_ERROR);
    }
    agx_crumb("StartDevice: before fetch_regions (_DSM)");
    agx_wddm_fetch_regions(a);
    agx_trace("StartDevice dsm regions", 0, 0);
    t_start = agx_life_now_us();
    /* the BOOT / ATTACH / REFUSE decision (wddm/agx_life.c, the port of agxsys's): the reserved range is pair 6 of the _DSM table */
    agx_crumb("StartDevice: before life_decide");
    st = agx_life_decide(&a->g, &a->os, &a->regions, &a->life, &winram_top, AGXKMD_BUILD_TAG);
    if (st != AGX_OK)
        return agx_wddm_start_fail(a, "StartDevice decide REFUSED", STATUS_DEVICE_CONFIGURATION_ERROR);
    agx_trace(a->life.attached ? "StartDevice decided ATTACH" : "StartDevice decided BOOT", 0, 0);
    /* S13a: the shared device start of the core with the inputs of the hardware-proven agxsys start (boot word 818941774, BOTH firmware roles, the M5 Pro constant power set, the driver's VA allocator for the KSM buffers) */
    cfg.gfx_base = a->g.dev.gfx_base;
    cfg.gfx_len = a->g.dev.gfx_len;
    cfg.asc_base = a->g.dev.asc_base;
    cfg.handoff_pa = a->g.handoff.pa;
    cfg.handoff_size = a->g.handoff.size;
    cfg.shl2_pa = a->g.fw.params.shl2_pa;
    cfg.shl2_size = a->g.fw.params.shl2_size;
    cfg.winram_top = winram_top;
    cfg.read_only = 0;
    agx_gpu_light_adt_m5pro(&cfg.adt); /* h-c3: with no ADT values the start loses the power fill / controller bits and a render job hangs */
    cfg.ksm_gen_valloc = 1; /* the proven agxsys placement (M3C-WIN2); a descriptor written by either driver says the same */
    cfg.perf_floor = (uint32_t)a->prm.perf_floor; /* PERF.md section 10: the init floor, a fresh firmware start only */
    cfg.logbuf = agx_logbuf_armed(&a->os.logbuf) ? &a->os.logbuf : NULL; /* H2-INIT6 P-LOG: the start publishes the page PA at handoff+0x10 */
    agx_crumb("StartDevice: before %s", a->life.attached ? "life_attach" : "gpu_light_start");
    if (a->life.attached) {
        st = agx_life_attach(&a->g, &a->os, &a->regions, &a->life, &cfg);
        if (st == AGX_OK) {
            a->life.cycle = a->life.desc->detach_count;
            agx_log(&a->os.os, "agxkmd: start: ATTACH done, cycle %u, boot word %llu, pool used 0x%llx high 0x%llx of 0x%llx, %llu us\n", (unsigned)a->life.desc->detach_count,
                    (unsigned long long)a->life.desc->boot_word, (unsigned long long)a->os.pool_used, (unsigned long long)a->os.pool_high, (unsigned long long)(a->os.persist_bytes - AGX_OS_WDM_POOL_OFF),
                    (unsigned long long)(agx_life_now_us() - t_start));
        } else {
            a->g.ready = 0;
        }
    } else {
        st = agx_gpu_light_start(&a->g, &a->os.os, &cfg);
        if (st == AGX_OK)
            agx_log(&a->os.os, "agxkmd: start: BOOT done, boot word %llu, %llu us\n", (unsigned long long)AGX_GPU_START_WORD, (unsigned long long)(agx_life_now_us() - t_start));
    }
    if (st != AGX_OK) {
        agx_log(&a->os.os, "agxkmd: start stopped at %s: status %d, reached %d\n", a->g.bu.stop ? a->g.bu.stop : "?", (int)st, (int)a->g.bu.reached);
        return agx_wddm_start_fail(a, a->life.attached ? "StartDevice ATTACH" : "StartDevice BOOT", st == AGX_ENOMEM ? STATUS_NO_MEMORY : st == AGX_EINVAL ? STATUS_INSUFFICIENT_RESOURCES : STATUS_DEVICE_CONFIGURATION_ERROR);
    }
    agx_trace(a->life.attached ? "StartDevice ATTACH done" : "StartDevice BOOT done", 0, 0);
    agx_wddm_log_early_irqs(a, "after bring-up");
    /* The rings of both roles were bound by the start, before the timer starts, so the DPC never sees a half-bound set. A failed bind is not a reason to stop the device. */
    if (!a->g.rings)
        agx_log(&a->os.os, "fwring: bind failed, the firmware rings are not drained\n");
    /* the first-light jobs run here at PASSIVE_LEVEL BEFORE the poll timer starts: agx_gpu_wait polls the outboxes and drains the rings itself, and the poll DPC must not be a second consumer meanwhile */
    if (a->prm.start_mode == 1) {
        if (!agx_wddm_first_light(a)) { /* TLB.md section 7: a firmware that does not run kernel 240 is not given user work: the instance starts LOST (apps get DEVICE_REMOVED, requests COMPLETED unrun, no 0x119) */
            InterlockedExchange(&a->gpu_lost, 1);
            agx_log(&a->os.os, "agxkmd: first light FAILED: the instance starts with the GPU marked LOST (no job is sent, CreateContext of an app fails, every request is reported COMPLETED); recovery = reboot\n");
        }
    } else
        agx_log(&a->os.os, "agxkmd: StartMode %lu: no first-light jobs\n", a->prm.start_mode);
    /* CompletionMode 1 (COMPLETION-IRQ.md): only with the gfx-asc outbox interrupt in _CRS, because the DPC that wakes the waiter and drains the firmware's requests runs from that line; the first-light jobs above ran in poll mode */
    a->poll_ms = AGX_WDDM_POLL_PERIOD_MS;
    a->g.icache_inv_off = a->prm.icache_inv ? 0 : 1;            /* ICACHE.md */
    a->g.icache_wait_last = a->prm.icache_inv == 2;             /* PERF.md section 6 */
    a->g.icache_skip_same = a->prm.icache_skip != 0;           /* PERF.md section 8 */
    a->g.kick_lat = (a->prm.kick_lat & 1u) | (a->prm.job_stamps ? 2u : 0u); /* PERF.md section 9; bit 1 = section 13 JobStamps */
    a->g.perf_ledger = (uint32_t)a->prm.perf_ledger; /* NATIVE-PERF S0: 0 = nothing below changes */
    a->g.perf_floor_rt = (uint32_t)a->prm.perf_floor_rt; /* GPUFLOOR: all 0 = nothing below changes */
    a->g.fa_idle_tol = (uint32_t)a->prm.fa_idle_tol;
    a->g.fa_timer_us = (uint32_t)a->prm.fa_timer_us;
    a->g.fa_fixed = (uint32_t)a->prm.fa_fixed;
    a->g.fa_applied = 0;
    a->g.idle_live = a->prm.idle_off_live != 0;
    a->g.uat_user_cached = (uint32_t)a->prm.uat_user_cached; /* CACHEMAP: 0 = flags 0x308 as always */
    a->g.gpu_busy_hint = (uint32_t)a->prm.gpu_busy_hint; /* R29(b): 0 = no hypercall is ever made */
    a->g.burst_floor = (uint32_t)a->prm.burst_floor; /* BURSTFLOOR: 0 = nothing is ever written */
    a->g.burst_hold_ms = (uint32_t)a->prm.burst_hold_ms;
    RtlZeroMemory(&a->bf, sizeof a->bf);
    a->bf_reset = 0;
    if (a->prm.burst_floor)
        agx_log(&a->os.os, "agxkmd: BURSTFLOOR: BurstFloor %lu (P%lu, cfg+0xec %lu while GPU jobs are submitted), dropped to 0 after %u ms without a job (BurstHoldMs %lu)%s\n", a->prm.burst_floor, a->prm.burst_floor,
                a->prm.burst_floor * 100ul, (unsigned)agx_bf_hold((uint32_t)a->prm.burst_hold_ms), a->prm.burst_hold_ms, a->prm.perf_floor_rt ? "; PerfFloorRt is set and wins: the burst policy does nothing" : "");
    RtlZeroMemory(&a->gbh, sizeof a->gbh);
    a->gbh_probe = 0;
    if (a->prm.gpu_busy_hint)
        agx_log(&a->os.os, "agxkmd: R29(b): GpuBusyHint 1 (the submission thread tells the OpenBoot monitor when GPU jobs are in flight; probed at the first job)\n");
    agx_log(&a->os.os, "agxkmd: CACHEMAP: UatUserCached %lu (UMD allocations of processes created from now on map with UAT flags %s; KMD cache maintenance unchanged)\n", a->prm.uat_user_cached, a->prm.uat_user_cached ? "0x300 (GPU-cacheable)" : "0x308 (uncached)");
    a->g.dev.prep_split = a->prm.perf_ledger >= 2 ? 1u : 0u; /* BYSTANDER */
    KeInitializeSpinLock(&a->pl_lock);
    agx_pl_init(&a->pl);
    a->pl_t_emit = 0;
    a->pl_busy_ok = FALSE;
    a->pl_kl_jobs = 0;
    a->pl_kl_new = FALSE;
    a->lat_fresh = 0;
    if (a->g.perf_ledger)
        a->g.kick_lat |= 1u; /* the CQ stamps of every render job (the LAT4 record; its line stays off without LatLog) */
    a->g.kick_spin_us = (uint32_t)a->prm.kick_spin_us;
    a->g.kick_once = a->prm.kick_once != 0;
    a->g.chain_dep_ta = (uint32_t)a->prm.chain_dep_ta; /* CHAIN stage 0a, 0..2 */
    a->os.flush_exact = (uint32_t)a->prm.flush_exact;   /* BYSTANDER: 0 = the whole block (default) */
    a->g.chain_passes = (uint32_t)a->prm.chain_passes; /* CHAIN stage 1, 0..8 */
    a->g.chain_rtm_cap_kib = (uint32_t)a->prm.chain_rtm_cap; /* RTMCAP, 0 = off */
    a->g.chain_late = (uint32_t)a->prm.chain_late;           /* DWMCHAIN, 0 = off */
    a->g.dev.pb_tag_fixed = (uint32_t)a->prm.pb_tag;         /* CHAIN3 review, 0 = auto (default), 1 = the pre-CHAIN3 constant (rollback) */
    a->g.dev.rtm_zero_pass_off = a->prm.rtm_zero_pass == 0;  /* RTMCAP, default 1 = zero every pass */
    a->g.fscan_off = a->prm.fault_scan_off != 0; /* FAULTREC2 */
    a->g.fr3_off = a->prm.fault_rec3_off != 0;   /* FAULTREC3 */
    a->g.selfstop_off = a->prm.selfstop_rec == 0; /* KMDLATCH: K1 / K2, default on */
    a->g.rec_keep_queues = a->prm.rec_keep_queues != 0; /* FWREC.md Q4 experiment */
    a->g.rec_pb_release = a->prm.rec_pb_release != 0; /* FWREC2.md Q1 */
    KeInitializeSpinLock(&a->defer_lock);
    a->defer_n = 0;
    a->g.dev.rtm_zero_need = a->prm.rtm_zero_need != 0;         /* PERF.md item 1 */
    a->g.uma_reserve_fixed = (uint32_t)a->prm.uma_reserve_fixed; /* UMA */
    a->g.uma_bind = a->prm.uma_bind != 0;                        /* UMABIND */
    a->g.uma_trace = a->prm.uma_trace != 0;
    a->g.cache_scope = a->prm.cache_scope & 7u;                  /* PERF.md item 2 (bit 0, compute hints) and item 3 (bit 1, render ranges, INTEGRATION.md 029) */
    a->g.devctl_no_pwr_cookie = a->prm.devctl_pwr_cookie ? 0 : 1;
    agx_log(&a->os.os, "agxkmd: IcacheInv %lu (devctl 0x33 before each user job), DevctlPwrCookie %lu (cfg +0x1c99 bumped for power-asserted devctls), RtmZeroNeed %lu (RTM zeroed: %s), CacheScope %lu (compute cache hints and range tables %s, render range tables %s)\n", a->prm.icache_inv, a->prm.devctl_pwr_cookie, a->prm.rtm_zero_need, a->prm.rtm_zero_need ? "the layout part only" : "the whole buffer", a->prm.cache_scope, (a->prm.cache_scope & 1u) ? "honoured" : "ignored", (a->prm.cache_scope & 2u) ? "honoured" : "ignored");
    agx_log(&a->os.os, "agxkmd: PERF.md section 8: IcacheSkip %lu (devctl 0x33 skipped for a CODE_SAME render job), target invalidate deferral (CacheScope bit 2) %s\n", a->prm.icache_skip, ((a->prm.cache_scope & 4u) && a->prm.display_mode == 0) ? "honoured" : "off");
    agx_log(&a->os.os, "agxkmd: PERF.md section 9: KickLat %lu (LAT4 line per render job with LatLog 1), KickSpinUs %lu (stamp poll after the kick, 0 = off), KickOnce %lu (one wake word per render job)\n", a->prm.kick_lat,
            a->prm.kick_spin_us, a->prm.kick_once);
    agx_log(&a->os.os, "agxkmd: PERF.md section 13: BusyCache %lu (bit 0 paging settle only before a CPU transfer / fill / residency, bit 1 target invalidate deferral with the display on%s), JobStamps %lu (ring of %u render job stamps for the 'AGXJ' escape)\n",
            a->prm.busy_cache, (a->prm.busy_cache & 2u) && !(a->prm.cache_scope & 4u) ? ": inert without CacheScope bit 2" : "", a->prm.job_stamps, (unsigned)AGX_JOBSTAMP_RING);
    agx_log(&a->os.os, "agxkmd: NP-S1: LazyInval %lu (bit 0 no invalidate after a job for extents of CpuVisible 0 allocations: owed until reuse: %s; bit 1 range-aware paging settle: %s; bit 2 target invalidate deferral with the display on: %s)\n", a->prm.lazy_inval,
            (a->prm.lazy_inval & 1u) ? "on" : "off", (a->prm.lazy_inval & 2u) ? "on" : "off", (a->prm.lazy_inval & 4u) ? "on" : "off");
    agx_wddm_perf_start(a); /* PERF.md section 10 */
    agx_wddm_ptr_start(a); /* PERF.md section 10.10 */
    a->g.compl_mode = 0;
    if (a->prm.completion_mode != 0) {
        if ((a->irq_roles & (1u << AGX_IRQ_LINE_ASC_OUTBOX)) != 0 && agx_can_wake_wait(&a->os.os)) {
            a->g.compl_mode = 1;
            a->g.compl_slice_us = (uint32_t)a->prm.completion_slice_us;
            a->poll_ms = (ULONG)a->prm.completion_backstop_ms;
        } else
            agx_log(&a->os.os, "agxkmd: CompletionMode 1 asked but the outbox interrupt is not in _CRS (roles 0x%lx): staying in poll mode\n", a->irq_roles);
    }
    agx_wddm_poll_start(a);
    /* AVD-WDDM.md B1: node 1 (the AVD video decoder) when the B0 record, the AVD _CRS resources and an allowlisted firmware are present; it never fails the start and AVD stays off until a job */
    agx_crumb("StartDevice: avd start (AvdNode %lu)", a->prm.avd_node);
    agx_wavd_start(&a->avd, &a->dxgk, &a->os.os, info.TranslatedResourceList, agx_wddm_dsm_eval, a, a->prm.avd_node);
    agx_crumb("StartDevice: avd start done, node 1 %s", a->avd ? "reported" : "not reported");
    if (a->avd != NULL) { /* AVD-WDDM.md B1 part 2: the mirror's memory services (mm_mutex, cache maintenance, a write through the process's mapping) */
        const struct agx_wavd_mm mm = {a, agx_wddm_avd_mm_lock, agx_wddm_avd_mm_unlock, agx_wddm_avd_cmo, agx_wddm_avd_pa_write};
        agx_wavd_set_mm(a->avd, &mm);
    }
    agx_ctl_bind(a, &g_ctl_ops);
    agx_log(&a->os.os, "agxkmd: ready, %s, poll timer running at %lu ms, %s\n", a->g.compl_mode ? "CompletionMode 1 (interrupt-driven wait, slow poll backstop)" : "poll mode", a->poll_ms, agx_ctl_created() ? "control device \\\\.\\AgxKmdCtl up" : "no control device");
    agx_trace("StartDevice done", 0, 0);
    agx_wddm_disp_counts(a, NumberOfVideoPresentSources, NumberOfChildren);
    return STATUS_SUCCESS;
}

/* DxgkDdiStopDevice: the detach (core/agx_attach.c through agx_life_detach): both roles quiesced, the descriptor sealed in the reserved range, the windows unmapped; the firmware keeps running quiesced and the next
 * StartDevice (this driver or a replacement) attaches to it. A device that never had a usable range (or a stub start) takes the old teardown that keeps every block. The DDI cannot refuse. The interrupt: dxgkrnl owns the
 * connected object and no documented rule says when it disconnects relative to this call, so the detach first disarms the outboxes, which turns the ISR into a no-op that touches no register (agx_rtkit_isr_gate). */
static NTSTATUS AgxDdiStopDevice(IN_CONST_PVOID MiniportDeviceContext)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)MiniportDeviceContext;

    agx_trace("StopDevice enter", 0, 0);
    agx_crumb("m1d at stop: windows mapped %u, register accesses without a window %ld, paging ops logged-only %ld, mmio_mode %lu paging_mode %lu start_mode %lu", a->os.nwindows, (long)a->os.unmapped_access,
              (long)a->pb_logged_only, a->prm.mmio_mode, a->prm.paging_mode, a->prm.start_mode);
    agx_ctl_unbind(a); /* waits for a control IOCTL in flight; from here the control device serves the log snapshot */
    agx_wavd_stop(&a->avd); /* AVD-WDDM.md B1: node 1's worker stopped, AVD powered off */
    agx_wdisp_stop(&a->disp, "StopDevice"); /* the vsync thread first: it reads segment 1 */
    agx_wflip_selftest_stop(); /* DISPLAY.md 10 (068): a running G1 self-test ends on the boot framebuffer first */
    agx_pblog_summary(&a->os.os, &a->pblog);
#ifdef AGX_INIT_PROBE
    agx_wddm_poll_stop(a);
    agx_wddm_tear_down(a);
    return STATUS_SUCCESS;
#else
    agx_wddm_stop_hw(a, "stop");
    agx_wddm_seg_free(a); /* VidMm is gone by StopDevice [reading, not verified]; the memory is returned to Windows */
    agx_trace("StopDevice done", 0, 0);
    return STATUS_SUCCESS;
#endif
}

/* The adapter block is freed here, so nothing may still run on it: the stop ran (idempotent), the poll timer is cancelled and its DPCs flushed (KeFlushQueuedDpcs). That dxgkrnl no longer delivers the interrupt to
 * the ISR by now is not documented; the ISR of a stopped adapter returns FALSE on its first test (rx disarmed) but still dereferences the block, which is why the block is flushed and only then freed. */
static NTSTATUS AgxDdiRemoveDevice(IN_CONST_PVOID MiniportDeviceContext)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)MiniportDeviceContext;

    agx_trace("RemoveDevice enter", 0, 0);
    agx_ctl_unbind(a);
    agx_wavd_stop(&a->avd); /* AVD-WDDM.md B1 (idempotent after StopDevice) */
    agx_wdisp_stop(&a->disp, "RemoveDevice");
    agx_wflip_selftest_stop();
#ifdef AGX_INIT_PROBE
    agx_wddm_poll_stop(a);
#else
    agx_wddm_stop_hw(a, "remove");
#endif
    KeFlushQueuedDpcs();
    agx_wddm_seg_free(a);
    if (g_adapter == a)
        g_adapter = NULL;
    agx_vmap_fini(&a->sq_snap); /* the submission thread is stopped (stop_hw) */
    ExFreePoolWithTag(a, AGX_WDDM_POOL_TAG);
    agx_trace("RemoveDevice done", 0, 0);
    return STATUS_SUCCESS;
}

static VOID AgxDdiResetDevice(IN_CONST_PVOID MiniportDeviceContext)
{
    agx_crumb("DDI ResetDevice");
    UNREFERENCED_PARAMETER(MiniportDeviceContext); /* TODO: bugcheck-time reset; nothing to put back yet */
}

/* DxgkDdiUnload: a stop that never came (RemoveDevice not called) is run here, then the control device goes. */
static VOID AgxDdiUnload(VOID)
{
    AGX_ADAPTER *a = g_adapter;

    agx_trace("Unload enter", 0, 0);
    agx_crumb_note_slot("unload");
    if (a != NULL) {
        agx_wddm_seg_free(a);
        agx_ctl_unbind(a);
#ifndef AGX_INIT_PROBE
        agx_wddm_stop_hw(a, "unload");
#endif
        g_adapter = NULL;
    }
    agx_ctl_delete();
    agx_trace("Unload done", 0, 0);
    agx_crumb_ticker_stop();
    agx_crumb_pcr_flush("Unload");
    agx_crumb_free();
}

static NTSTATUS AgxDdiSetPowerState(IN_CONST_PVOID MiniportDeviceContext, IN_ULONG DeviceUid,
                                    IN_DEVICE_POWER_STATE DevicePowerState, IN_POWER_ACTION ActionType)
{
    agx_crumb("DDI SetPowerState");
    AGX_ADAPTER *a = (AGX_ADAPTER *)MiniportDeviceContext;

    UNREFERENCED_PARAMETER(DeviceUid);
    agx_log(&a->os.os, "agxkmd: SetPowerState D%d action %d (success, nothing is done: no D3 handling yet; do not restart Windows with the firmware live)\n", (int)DevicePowerState - 1, (int)ActionType);
    return STATUS_SUCCESS; /* TODO: D0/D3 through agx_power_on/off or the quiesce of agx_rtkit_suspend; success so the D0 call at start passes */
}

/* ---- interrupts --------------------------------------------------------------------------- */

/* AIC 2465, SAPT access violation: fatal, with no acknowledgement and no in-band recovery ( [PROVEN]; macOS
 * panics). The WDDM-appropriate fatal path is the scheduler's fault notification, the one a KMD may raise from its ISR
 * (dispmprt.h DXGKCB_NOTIFY_INTERRUPT, DIRQL): DXGK_INTERRUPT_DMA_FAULTED with STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE, which makes dxgkrnl fail
 * the faulted work and the device; the reset it then asks for (DxgkDdiResetFromTimeout) cannot recover it (agx_gpu_hang_recover refuses SAPT), so the
 * adapter ends LOST (ICACHE.md: success returned, no 0x116, nothing runs any more), the analogue of macOS's panic. Nothing here writes a register, clears the source or continues: agx_irq_read_status latched the fault block
 * and stops claiming the line, agx_rtkit_send_kick refuses new work. FaultedFenceId 0 and node/engine 0: the driver tracks no submission
 * fence yet (DxgkDdiSubmitCommand is a stub) and has one engine, so the faulted fence is not known [UNRESOLVED]. Which dxgkrnl policy
 * follows (device removed vs TDR vs bugcheck 0x116) is not decided by the KMD and not documented in the headers read. */
static void agx_wddm_report_sapt_fatal(AGX_ADAPTER *a)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA notify;

    RtlZeroMemory(&notify, sizeof notify);
    notify.InterruptType = DXGK_INTERRUPT_DMA_FAULTED;
    notify.DmaFaulted.FaultedFenceId = 0;
    notify.DmaFaulted.Status = STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE;
    notify.DmaFaulted.NodeOrdinal = 0;
    notify.DmaFaulted.EngineOrdinal = 0;
    agx_crumb_isr("cb:NotifyIrq fault", (unsigned long)notify.InterruptType, 0);
    a->dxgk.DxgkCbNotifyInterrupt(a->dxgk.DeviceHandle, &notify);
}

static void agx_wddm_on_irq_event(agx_dev *dev, enum agx_irq_src src)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)dev;

    InterlockedOr(&a->pending_irq, 1L << (int)src);
    if (src == AGX_IRQ_SAPT)
        agx_wddm_report_sapt_fatal(a); /* once: the core claims the source only the first time */
}

/* DIRQL. Dismiss on the adapter, record the sources, queue the DPC (web-wddm.md §5).
 * TODO: completion of a submitted DMA buffer -> DxgkCbNotifyInterrupt(DXGK_INTERRUPT_DMA_COMPLETED)
 * before returning; which source carries it is UNRESOLVED (kb-agx-rings-power.md §1, idx 4 ring drain). */
static BOOLEAN agx_wddm_isr_gpu(IN_CONST_PVOID MiniportDeviceContext, IN_ULONG MessageNumber)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)MiniportDeviceContext;
    uint32_t status;
    BOOLEAN outbox;

    agx_crumb_isr("ISR in", (unsigned long)MessageNumber, 0);
    InterlockedIncrement(&a->hl.irq[MessageNumber < AGX_WDDM_HEALTH_NMSG - 1 ? MessageNumber : AGX_WDDM_HEALTH_NMSG - 1]); /* 090: the health line */
    /* Default-deny. Until the firmware's ready word has passed the outbox to the DPC, StartDevice is its only
     * consumer (agx_rtkit_gfx_init polls it) and the ISR claims, reads and acks nothing: no mailbox access, and no
     * GPU window access either, since the windows may not be mapped or the GFX domain not powered yet. Whether
     * dxgkrnl can deliver the interrupt before StartDevice returns is not documented in the headers this was
     * checked against, so the code does not depend on it. The same answer comes after the teardown's disarm, for as
     * long as dxgkrnl keeps the line connected (no power-off follows, Ruling D-6, so a live firmware keeps running): the
     * sgx lines are not expected to assert then (agx_irq.h, README "Interrupt lines"), and the count of such interrupts
     * is logged at teardown as the evidence. */
    if (!agx_rtkit_isr_gate(&a->g.dev)) { /* not armed: counts the early interrupt (rtkit.early_isr), reads nothing, never spins */
        agx_crumb_isr("ISR gate closed", (unsigned long)MessageNumber, 0);
        return FALSE;
    }
    /* gfx-asc outbox-not-empty (AIC 2800): a level line derived from the FIFO count, with no ack , so it stays
     * up until the FIFO is empty and a handler that only queued the DPC would be re-entered on this CPU forever (the DPC runs below
     * DIRQL). The ISR therefore pops the FIFO into the driver's receive ring itself (word1 then word0, the macOS order) and queues the
     * DPC, which consumes the ring and answers the firmware (agx_rtkit_handle needs DISPATCH_LEVEL: it allocates). On ring overflow the
     * core stops popping and clears the line's enable bit (OUTBOX0_CTRL bit 0, RMW), see agx_rtkit_isr_pull. Not claimed here: 2797
     * and 2798/2799, which must not be in _CRS (AGX_IRQ_ROLES_WANTED), and 450, which has no status. */
    if (a->g.kl.armed) /* PERF.md section 9 (KickLat): the interrupt times of the render job in flight */
        agx_kicklat_isr(&a->g.kl, (uint64_t)KeQueryPerformanceCounter(NULL).QuadPart);
    outbox = agx_rtkit_isr_pull(&a->g.dev) ? TRUE : FALSE; /* queues the DPC itself when it moved a word */
    if (outbox)
        InterlockedOr(&a->pending_irq, AGX_WDDM_PENDING_ASC_OUTBOX);
    status = agx_irq_read_status(&a->g.dev);
    if (!outbox && !status) {
        InterlockedIncrement(&a->hl.irq_unclaimed);
        return FALSE;
    }
    if (outbox)
        InterlockedIncrement(&a->hl.irq_outbox);
    if (status) {
        InterlockedIncrement(&a->hl.irq_gpu);
        agx_irq_dispatch(&a->g.dev, status, agx_wddm_on_irq_event); /* dispatch acks the sources itself */
        agx_crumb_isr("cb:QueueDpc isr", status, 0);
        a->dxgk.DxgkCbQueueDpc(a->dxgk.DeviceHandle);
    }
    return TRUE;
}

/* AVD-WDDM.md B1: every _CRS line shares this one line-based ISR, so node 1's half (the AVD outbox and dart-avd0 lines, agx_wavd_isr) is asked first and the
 * GPU half runs unchanged after it; the interrupt is ours when either claimed it */
static BOOLEAN AgxDdiInterruptRoutine(IN_CONST_PVOID MiniportDeviceContext, IN_ULONG MessageNumber)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)MiniportDeviceContext;
    const BOOLEAN avd = agx_wavd_isr(a->avd);
    const BOOLEAN gpu = agx_wddm_isr_gpu(MiniportDeviceContext, MessageNumber);
    const BOOLEAN ext = agx_wext_isr(&a->disp); /* W3 B4: a display event of the flip service (taken once armed; FALSE without DisplayExt) */

    if (ext)
        a->dxgk.DxgkCbQueueDpc(a->dxgk.DeviceHandle);
    if (!avd && !gpu && !ext)
        agx_wavd_isr_unclaimed(a->avd);
    return avd || gpu || ext;
}

/* DISPATCH_LEVEL. The ring the ISR filled is consumed here, not in the ISR: agx_rtkit_handle answers buffer
 * requests with agx_alloc_coherent, which cannot run at DIRQL. agx_rtkit_dpc_drain is the only ring consumer after
 * bring-up and lets one DPC at a time take entries (a DPC can be requeued while it runs); it never reads the mailbox. */
static VOID AgxDdiDpcRoutine(IN_CONST_PVOID MiniportDeviceContext)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)MiniportDeviceContext;
    LONG pending;
    ULONG64 qpc_dpc;
    const ULONGLONG t_dpc0 = KeQueryInterruptTimePrecise(&qpc_dpc); /* 090: the health line's DPC time */

    agx_crumb_isr("DPC in", 0, 0);
    pending = InterlockedExchange(&a->pending_irq, 0);
    uint32_t events = 0;
    /* DISPLAY.md 8 (048): a StartMode 0 start (and the bring-up before the firmware link) has no rtkit, and the drain answered EINVAL: with the display on, the vsync DPC 60 times a second logged
     * "mailbox drain: status" each time, which flooded the crumb ring and the debug print (over kd: the hazard list 4). No link, no drain. */
    if (a->g.dev.rtkit != NULL) {
        agx_status st = agx_rtkit_dpc_drain(&a->g.dev, &events);

        if (st != AGX_OK)
            agx_log(&a->os.os, "mailbox drain: status %d\n", (int)st);
    }
    /* a firmware event word on ep 0x20 is the kext's software signal of the ring-drain source (idx4, AIC 450);
     * RTBuddy-FW page :745-746 [PROVEN call shape] */
    if (events)
        pending |= 1L << AGX_IRQ_RING_DRAIN;
    if (a->g.dev.sapt_fatal && InterlockedExchange(&a->sapt_logged, 1) == 0) /* the fault block latched at DIRQL, logged once here */
        agx_log(&a->os.os, "SAPT access violation, fatal and reported to dxgkrnl: ERR_STATUS_0 0x%x (0xd24044), 0xd24048 0x%x, AXI_REQ 0xd24050 0x%x, "
                           "0xd24054 0x%x; no clear exists, the device is not acked and gets no more work\n",
                (unsigned)a->g.dev.sapt_fault.status, (unsigned)a->g.dev.sapt_fault.err_status, (unsigned)a->g.dev.sapt_fault.axi_req,
                (unsigned)a->g.dev.sapt_fault.info);
    /* final-review L-5: in poll mode this DPC runs once per outbox pull, so the line is written when the source set or the overflow
     * count changes (and the first time), with the number of identical runs it stands for, not on every run (core/agx_irq.h) */
    {
        uint32_t overflows = (uint32_t)agx_rtkit_rx_overflow_count(&a->g.dev), silent = 0;

        if (agx_irq_log_changed(&a->irq_log, (uint32_t)pending, overflows, &silent))
            agx_log(&a->os.os, "irq sources 0x%lx, ring overflows %u (%u identical run(s) since the previous line)\n", pending,
                    (unsigned)overflows, (unsigned)silent);
    }
    agx_crumb_isr("cb:NotifyDpc", (unsigned long)pending, 0);
    if (a->g.kl.armed) /* PERF.md section 9 (KickLat): the time the waiter is signalled */
        agx_kicklat_dpc(&a->g.kl, (uint64_t)KeQueryPerformanceCounter(NULL).QuadPart);
    agx_wake_signal(&a->os.os); /* CompletionMode 1: wake the submission thread that sleeps in agx_gpu_wait (a latched event: a signal nobody waits for costs one early re-read) */
    agx_wavd_dpc(a->avd); /* AVD-WDDM.md B1: wakes node 1's worker in its reply wait */
    agx_wext_dpc(&a->disp); /* W3 B4: wakes the display event worker (no-op without DisplayExt) */
    a->dxgk.DxgkCbNotifyDpc(a->dxgk.DeviceHandle);
    {
        const LONG64 dt = (LONG64)(KeQueryInterruptTimePrecise(&qpc_dpc) - t_dpc0);

        InterlockedIncrement(&a->hl.dpc_n);
        InterlockedAdd64(&a->hl.dpc_100ns, dt);
        if (dt > a->hl.dpc_max_100ns)
            InterlockedExchange(&a->hl.dpc_max_100ns, dt > 0x7fffffff ? 0x7fffffff : (LONG)dt);
    }
}

/* ---- children and adapter info ------------------------------------------------------------ */

static void agx_disp_ck(int slot, const char *name, NTSTATUS st); /* DISPLAY.md 8: rate-limited exit crumb of a frequent DDI (defined with the display DDIs) */

static NTSTATUS AgxDdiQueryChildRelations(IN_CONST_PVOID MiniportDeviceContext,
                                          INOUT_PDXGK_CHILD_DESCRIPTOR ChildRelations,
                                          IN_ULONG ChildRelationsSize)
{
    NTSTATUS st;

    agx_crumb("DDI QueryChildRelations");
    /* render-only: zero children (Basic Display keeps the panel); DISPLAY.md 2A with the display on: the one integrated panel */
    st = agx_wdisp_query_child_relations(&((AGX_ADAPTER *)MiniportDeviceContext)->disp, ChildRelations, ChildRelationsSize);
    agx_crumb("DDI QueryChildRelations -> 0x%08lx (display %u)", (unsigned long)st, (unsigned)((AGX_ADAPTER *)MiniportDeviceContext)->disp.on);
    return st;
}

static NTSTATUS AgxDdiQueryChildStatus(IN_CONST_PVOID MiniportDeviceContext,
                                       INOUT_PDXGK_CHILD_STATUS ChildStatus, IN_BOOLEAN NonDestructiveOnly)
{
    NTSTATUS st;

    agx_crumb("DDI QueryChildStatus");
    UNREFERENCED_PARAMETER(NonDestructiveOnly);
    st = agx_wdisp_query_child_status(&((AGX_ADAPTER *)MiniportDeviceContext)->disp, ChildStatus); /* NOT_IMPLEMENTED render-only (never called with zero children) */
    agx_disp_ck(4, "QueryChildStatus", st);
    return st;
}

static NTSTATUS AgxDdiQueryDeviceDescriptor(IN_CONST_PVOID MiniportDeviceContext, IN_ULONG ChildUid,
                                            INOUT_PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor)
{
    NTSTATUS st = agx_wdisp_query_device_descriptor(&((AGX_ADAPTER *)MiniportDeviceContext)->disp, ChildUid, DeviceDescriptor); /* the GOP's EDID; NOT_IMPLEMENTED render-only */

    agx_crumb("DDI QueryDeviceDescriptor child %lu offset %lu length %lu -> 0x%08lx", (unsigned long)ChildUid, DeviceDescriptor ? (unsigned long)DeviceDescriptor->DescriptorOffset : 0ul,
              DeviceDescriptor ? (unsigned long)DeviceDescriptor->DescriptorLength : 0ul, (unsigned long)st);
    return st;
}

/* The WDDM version enum value (DXGK_WDDMVERSION) that goes with the claimed interface version (DdiVersion). */
static DXGK_WDDMVERSION agx_wddm_caps_version(ULONG ddi)
{
    if (ddi >= 0x11007)
        return DXGKDDI_WDDMv3_2;
    if (ddi >= 0x10004)
        return DXGKDDI_WDDMv3_1;
    if (ddi >= 0xF003)
        return DXGKDDI_WDDMv3_0;
    if (ddi >= 0xE003)
        return DXGKDDI_WDDMv2_9;
    if (ddi >= 0xD001)
        return DXGKDDI_WDDMv2_8;
    return DXGKDDI_WDDMv2_7;
}

/* Every QueryAdapterInfo answer is built in a local struct and copied for min(OutputDataSize, sizeof): the DriverEntry layout is the 3_0 one while DdiVersion may claim another, and dxgkrnl's buffer is sized by the claimed
 * version, so a fixed `size < sizeof` refusal could turn a harmless difference into STATUS_BUFFER_TOO_SMALL. */
static NTSTATUS agx_wddm_qai_copy(void *dst, ULONG dstsize, const void *src, size_t srcsize)
{
    RtlZeroMemory(dst, dstsize);
    RtlCopyMemory(dst, src, dstsize < srcsize ? dstsize : srcsize);
    return STATUS_SUCCESS;
}

/* m1e: ONE source for "this adapter uses the GpuMmu model": DRIVERCAPS.MemoryManagementCaps.GpuMmuSupported (+0xa1c bit 6), the node record's GpuMmuSupported (GetNodeMetadata) and QAI 15
 * Flags.GpuMmuSupported must agree (dxgmms2 ADAPTER_RENDER::Initialize lines 0x53c / 0x541 reject a node that differs from the physical adapter). */
static UINT agx_wddm_gpummu_flag(const AGX_ADAPTER *a)
{
    return a->mm.gpummu ? 1u : 0u;
}

/* dxgkrnl's DXGK_NODEMETADATA record is 0x4a bytes (stride in ADAPTER_RENDER::Initialize); the header's structure is 76 with tail padding: write up to and including IoMmuSupported only */
#define AGX_NODEMETADATA_DXGKRNL_BYTES (offsetof(DXGK_NODEMETADATA, IoMmuSupported) + sizeof(BOOLEAN))
C_ASSERT(AGX_NODEMETADATA_DXGKRNL_BYTES == 0x4a);

static NTSTATUS agx_wddm_query_drivercaps(AGX_ADAPTER *a, DXGK_DRIVERCAPS *out, ULONG size)
{
    DXGK_DRIVERCAPS c;

    RtlZeroMemory(&c, sizeof(c));
    /* UAT output address is 42 bits ( [PROVEN]);
     * the load fails if this is below the highest system PA (web-wddm.md §2.3) */
    c.HighestAcceptableAddress.QuadPart = (1LL << 42) - 1;
    c.MaxAllocationListSlotId = 64;
    c.InterruptMessageNumber = 0; /* line-based GIC interrupt */
    c.SchedulingCaps.MultiEngineAware = 1;
    c.SchedulingCaps.PreemptionAware = 1;
    c.SchedulingCaps.LowIrqlPreemptCommand = 1;
    c.GpuEngineTopology.NbAsymetricProcessingNodes = agx_wavd_node_count(a->avd); /* AVD-WDDM.md B1: 2 with node 1 (VIDEO_DECODE), else 1 as before */
    /* render-only: no VidPn / flip / pointer / overlay / gamma caps (all zero), no GpuMmu / IoMmu (physical addressing: MemoryManagementCaps stay zero) */
    c.WDDMVersion = agx_wddm_caps_version(a->prm.ddi_version);
    c.SupportPerEngineTDR = a->prm.per_engine_tdr ? 1 : 0; /* M2R: registry PerEngineTdr (default 0); both paths run the same recovery (agx_wddm_engine_recover) */
    if (a->avd != NULL)
        c.SupportPerEngineTDR = 1; /* AVD-WDDM.md B1: a decode hang must reset node 1 only (ResetEngine), never the adapter (ResetFromTimeout resets the GPU too) */
    if (a->prm.caps_mode & 1u) {
        c.SchedulingCaps.PreemptionAware = 0;
        c.SchedulingCaps.LowIrqlPreemptCommand = 0;
    }
    if (a->prm.caps_mode & 2u)
        c.SchedulingCaps.MultiEngineAware = 0;
    if (a->prm.caps_mode & 4u) {
        c.PreemptionCaps.GraphicsPreemptionGranularity = D3DKMDT_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY;
        c.PreemptionCaps.ComputePreemptionGranularity = D3DKMDT_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY;
    }
    if (a->prm.caps_mode & 8u)
        c.SchedulingCaps.NoDmaPatching = 1;
    if (!a->prm.compute_only)
        c.FlipCaps.FlipOnVSyncMmIo = 1; /* 007: CreateRenderCore line 0x2e4: WDDM >= 2.0 and not ComputeOnly requires FlipCaps.FlipOnVSyncMmIo (read for the check only: a render-only adapter has no display core and flips nothing) */
    c.MiscCaps.ComputeOnly = a->prm.compute_only ? 1 : 0; /* default 0: a render adapter, not MCDM (the registry value ComputeOnly set to one selects the MCDM shape) */
    /* H2-INIT6A black-panel declaration (read-only investigation 2026-11-17, outcome of that run not found): HybridDiscrete = 1 ("no display outputs", the docs also ask for WDDM 1.3 and cross-adapter resources: not
     * claimed here); registry HybridDiscrete = 0 clears it for a hardware A/B */
    c.HybridDiscrete = a->prm.hybrid_discrete ? 1 : 0;
    if (agx_wddm_gpummu_flag(a)) { /* m1b MemModel 1 / 2: GPU virtual addressing, the GpuMmu model (MEMORY-MODEL.md section 6.2); no IoMmu, no aperture, no cross-adapter */
        c.MemoryManagementCaps.VirtualAddressingSupported = 1;
        c.MemoryManagementCaps.GpuMmuSupported = 1;
        c.MemoryManagementCaps.PagingNode = 0;
    }
    agx_wdisp_drivercaps(&a->disp, &c); /* DISPLAY.md 2A, display on only: MaxQueuedFlipOnVSync 1, SupportNonVGA, HybridDiscrete 0; nothing changes render-only */
    return agx_wddm_qai_copy(out, size, &c, sizeof(c));
}

/* One linear memory segment with Use64KBPages and no aperture segment: the UAT maps 16 KiB granules
 * only ( [PROVEN]; block descriptors UNRESOLVED, K-06), an
 * aperture is filled from MDLs of 4 KB host pages, and 64 KB allocations are four whole UAT entries
 * (web-wddm.md §4.6 option 1, §7 item 3 [WEB, unaudited]). The segment has no backing in M1 (no allocation DDI exists). */
static NTSTATUS agx_wddm_query_segment4(AGX_ADAPTER *a, DXGK_QUERYSEGMENTOUT4 *out, ULONG size)
{
    struct agx_segdesc sd;
    DXGK_SEGMENTDESCRIPTOR4 seg;
    SIZE_T stride;
    ULONG paging_id;
    unsigned chk;
    const int backed = a->seg_bytes != 0;
    const uint64_t bytes = backed ? a->seg_bytes : ((uint64_t)a->prm.mem_seg_mib << 20);

    if (size < sizeof(*out))
        return STATUS_BUFFER_TOO_SMALL;
    /* m1e (DXGKRNL-START.md section 9): ONE local memory segment, for every MemModel, in the shape dxgmms2's validator vendor function accepts (core/agx_segdesc.c mirrors every check).
     * PagingBufferSegmentId defaults to 0 = system memory: VidMmInitDmaPool (a5b20, WdLog line 0x838) refuses a DMA / paging segment set that names a non-aperture segment, so the paging buffer is NOT put in
     * this memory segment; with set 0 dxgmms2 takes a plain contiguous system allocation of PagingBufferSize (a4138). The registry PagingSegmentId can still point it at segment 1 (known to fail 0x838). */
    agx_segdesc_make(&sd, backed, AGX_MM_SEG_GPU_BASE, bytes, a->seg_pa);
    sd.flags |= (uint32_t)a->prm.seg_flags_extra; /* SegFlagsExtra: test knob, validated below like the default flags */
    paging_id = a->prm.paging_seg_id;
    out->NbSegment = a->prm.segment_count ? 1 : 0;
    out->PagingBufferSegmentId = paging_id;
    out->PagingBufferSize = 64 * 1024;
    out->PagingBufferPrivateDataSize = 0;
    /* dxgkrnl (vendor function) passes its record stride (0x68) in the second call and indexes its array with it: keep a nonzero incoming stride, write at most that many bytes of the element */
    stride = out->SegmentDescriptorStride != 0 ? out->SegmentDescriptorStride : sizeof(DXGK_SEGMENTDESCRIPTOR4);
    out->SegmentDescriptorStride = stride;
    agx_crumb("QAI segment4: out %p size %lu pSegmentDescriptor %p nb %lu stride %lu paging id %lu", out, (unsigned long)size, out->pSegmentDescriptor, (unsigned long)out->NbSegment, (unsigned long)stride, (unsigned long)paging_id);
    if (!out->pSegmentDescriptor || out->NbSegment == 0)
        return STATUS_SUCCESS; /* first call asks for the count only */
    RtlZeroMemory(&seg, sizeof(seg));
    seg.Flags.Value = sd.flags;
    seg.BaseAddress.QuadPart = (LONGLONG)sd.base;
    seg.Size = (SIZE_T)sd.size;
    seg.CommitLimit = (SIZE_T)sd.commit; /* documented for aperture segments only */
    seg.CpuTranslatedAddress.QuadPart = (LONGLONG)sd.cpu_pa; /* the CPU physical base: only meaningful when CpuVisible (backed) */
    seg.NumUEFIFrameBufferRanges = 0;
    RtlCopyMemory(out->pSegmentDescriptor, &seg, stride < sizeof(seg) ? stride : sizeof(seg));
    chk = agx_segdesc_validate(&sd, 1, paging_id);
    if (chk == 0 && paging_id != 0)
        chk = agx_segdesc_dmaset_check(&sd, 1, 1u << (paging_id - 1));
    agx_log(&a->os.os, "agxkmd: qai segment4: segment 1 base 0x%llx size 0x%llx flags 0x%x cpu pa 0x%llx%s, paging id %lu, self-check 0x%x\n", (unsigned long long)sd.base, (unsigned long long)sd.size, (unsigned)sd.flags,
            (unsigned long long)sd.cpu_pa, backed ? "" : " (NO backing)", (unsigned long)paging_id, chk);
    agx_crumb("QAI segment4 seg1 flags 0x%x size 0x%llx check 0x%x", (unsigned)sd.flags, (unsigned long long)sd.size, chk);
    return STATUS_SUCCESS;
}

/* m1b GpuMmu caps (QAI 13), per MEMORY-MODEL.md section 6.2. Every optional capability is off: ReadOnly / NoExecute / Zero-PTE / large page / dual PTE / explicit invalidation / cached page tables / sysmem 64 KB, because the UAT's
 * permission classes and zero page are unproven; PageTableUpdateRequireAddressSpaceIdle stays on (VidMm suspends the contexts around an update). */
static void agx_wddm_fill_gpummucaps(const AGX_ADAPTER *a, DXGK_GPUMMUCAPS *g)
{
    RtlZeroMemory(g, sizeof(*g));
    g->PageTableUpdateRequireAddressSpaceIdle = 1;
    g->PageTableUpdateMode = (DXGK_PAGETABLEUPDATEMODE)a->prm.pt_update_mode;
    g->VirtualAddressBitCount = a->mm.va_bits;
    g->LeafPageTableSizeFor64KPagesInBytes = a->mm.leaf64_bytes;
    g->PageTableLevelCount = a->mm.levels;
}

/* Task Manager telemetry (core/agx_perfdata.c, TASKMGR.md). dxgkrnl 10.0.28000.3501 calls these three QueryAdapterInfo types from DxgkQueryStatisticsInternal and fails the WHOLE node / physical-adapter statistics
 * query when one is refused (GetNodePerfData line 0x2ee6, GetAdapterPerfData 0x2f24): input = node | physical adapter << 16 (24, output 0x2c bytes), the adapter index (25: output 0x35 bytes, 26: 0x1c bytes).
 * The answers are cached by dxgkrnl for 450 ms. DXGK_ADAPTER_PERFDATA / DXGK_NODE_PERFDATA come out through the min(OutputDataSize, sizeof) copy (the node record is 48 bytes in the header, 44 in dxgkrnl). */
/* SMC telemetry (core/agx_smct.h): the page of an OpenBoot SMC_TELEM image, at the window GPU0 `_DSM` function 3 named (a->regions.telem_*). One short read-only uncached mapping per query (dxgkrnl caches the answers for 450 ms),
 * the words read with 4-byte loads (each one is a trap into EL2). Without the window (an older image or FD), with SmcTelem 0, above APC_LEVEL or when the mapping fails: the sample stays zero = not reported. */
static uint32_t agx_wddm_smct_rd(void *ctx, uint32_t off)
{
    return (uint32_t)READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)ctx + off));
}

static void agx_wddm_telem_sample(AGX_ADAPTER *a, struct agx_smct_sample *o)
{
    PHYSICAL_ADDRESS pa;
    PVOID p;

    RtlZeroMemory(o, sizeof(*o));
    if (!a->prm.smc_telem || !a->regions.telem_present || KeGetCurrentIrql() > APC_LEVEL)
        return;
    pa.QuadPart = (LONGLONG)a->regions.telem_base;
    p = MmMapIoSpaceEx(pa, AGX_SMCT_PAGE, PAGE_READONLY | PAGE_NOCACHE);
    if (p == NULL)
        return;
    (void)agx_smct_read(agx_wddm_smct_rd, p, o);
    if (a->prm.smc_dump) {
        ULONGLONG now = KeQueryInterruptTime(); /* 100 ns units */

        if (now - a->smc_dump_t >= 20000000ULL) { /* every 2 s: the 100 raw entries, 16 bytes each from +0x100: key, milli, stamp, flags (smc_telem.h) */
            uint32_t i;

            a->smc_dump_t = now;
            for (i = 0; i < 100u; i += 4) {
                uint32_t e[4][3], k;

                for (k = 0; k < 4; k++) {
                    e[k][0] = agx_wddm_smct_rd(p, 0x100u + (i + k) * 16u);
                    e[k][1] = agx_wddm_smct_rd(p, 0x100u + (i + k) * 16u + 4u);
                    e[k][2] = agx_wddm_smct_rd(p, 0x100u + (i + k) * 16u + 12u);
                }
                agx_log(&a->os.os, "agxkmd: SMCD %03u %08lx %ld %lx | %08lx %ld %lx | %08lx %ld %lx | %08lx %ld %lx\n", (unsigned)i, (unsigned long)e[0][0], (long)e[0][1], (unsigned long)e[0][2], (unsigned long)e[1][0],
                        (long)e[1][1], (unsigned long)e[1][2], (unsigned long)e[2][0], (long)e[2][1], (unsigned long)e[2][2], (unsigned long)e[3][0], (long)e[3][1], (unsigned long)e[3][2]);
            }
        }
    }
    MmUnmapIoSpace(p, AGX_SMCT_PAGE);
}

static void agx_wddm_perf_src(AGX_ADAPTER *a, struct agx_perf_src *s, uint32_t *tab)
{
    struct agx_smct_sample t;
    struct agx_gpu_adt_power m5;
    uint32_t i, st = 0;

    RtlZeroMemory(s, sizeof(*s));
    if (a->g.fw.params.perf_n != 0 && a->g.fw.params.perf_n <= 16) {
        s->n = a->g.fw.params.perf_n;
        for (i = 0; i < s->n; i++)
            tab[i] = a->g.fw.params.perf_mhz[i];
    } else { /* the table of the start word is not in the parameters: the M5 Pro constant the glue passes at the start (agx_gpu_light_adt_m5pro) */
        agx_gpu_light_adt_m5pro(&m5);
        s->n = m5.perf_n;
        for (i = 0; i < s->n; i++)
            tab[i] = m5.perf_mhz[i];
    }
    s->mhz = tab;
    if (!a->stub_start && a->g.fw.res[AGX_FWRES_T1].va != NULL && agx_gpu_perf_state(&a->g, &st)) {
        s->state = st;
        s->state_valid = 1;
    }
    agx_wddm_telem_sample(a, &t);
    s->temp_dc = a->prm.telem_temp_dc != 0 ? (uint32_t)a->prm.telem_temp_dc : t.gpu_temp_dc; /* the registry test value wins over the SMC */
    s->fan_rpm = t.fan_rpm;
    s->fan_max_rpm = t.fan_max_rpm;
    s->power_mw = t.gpu_power_mw;
    s->power_max_mw = (uint32_t)a->prm.gpu_power_max_mw;
    if (InterlockedIncrement(&a->telem_logged) <= 3 && a->regions.telem_present)
        agx_log(&a->os.os, "agxkmd: telemetry: ok %lu seq %lu flags 0x%lx mask 0x%lx gpu %lu dC cpu %lu dC fan %lu rpm (max %lu) gpu power %lu mW sys %lu mW\n", (unsigned long)t.ok, (unsigned long)t.seq, (unsigned long)t.flags,
                (unsigned long)t.mask, (unsigned long)t.gpu_temp_dc, (unsigned long)t.cpu_temp_dc, (unsigned long)t.fan_rpm, (unsigned long)t.fan_max_rpm, (unsigned long)t.gpu_power_mw, (unsigned long)t.sys_power_mw);
}

static NTSTATUS agx_wddm_query_perfdata(AGX_ADAPTER *a, DXGK_QUERYADAPTERINFOTYPE type, ULONG in0, void *out, ULONG size)
{
    struct agx_perf_src s;
    uint32_t tab[16];

    if (!a->prm.perf_data)
        return STATUS_NOT_SUPPORTED;
    if (out == NULL)
        return STATUS_INVALID_PARAMETER;
    if ((type == DXGKQAITYPE_NODEPERFDATA ? (in0 >> 16) : in0) != 0) /* one physical adapter */
        return STATUS_INVALID_PARAMETER;
    agx_wddm_perf_src(a, &s, tab);
    { /* Task Manager part 2: dxgkrnl re-queries this every ~450 ms while a PDH client runs; log what this driver thinks segment 1 holds whenever it changed (at most 24 lines), the numbers to compare with
       * `\GPU Adapter Memory(*)\Dedicated Usage / Shared Usage / Total Committed` and `\GPU Local Adapter Memory(*)\Local Usage` (VidMm's own accounting, nothing the driver reports) */
        const LONG64 live = a->alloc_live_bytes;

        if (live != a->alloc_live_logged && InterlockedIncrement(&a->alloc_live_logs) <= 24) {
            a->alloc_live_logged = live;
            agx_log(&a->os.os, "agxkmd: gpu memory: %ld live allocations, %llu bytes of segment 1 (size %llu, MemSegMiB %lu)\n", (long)a->alloc_live_n, (unsigned long long)live, (unsigned long long)a->seg_bytes,
                    (unsigned long)a->prm.mem_seg_mib);
        }
    }
    if (type == DXGKQAITYPE_NODEPERFDATA) {
        struct agx_perf_node n;
        DXGK_NODE_PERFDATA d;

        if ((in0 & 0xffffu) != 0) /* one node */
            return STATUS_INVALID_PARAMETER;
        agx_perf_node_fill(&s, &n);
        RtlZeroMemory(&d, sizeof(d));
        d.Frequency = n.freq_hz;
        d.MaxFrequency = n.max_freq_hz;
        d.MaxFrequencyOC = n.max_freq_oc_hz;
        d.Voltage = n.mv;
        d.VoltageMax = n.mv_max;
        d.VoltageMaxOC = n.mv_max_oc;
        d.MaxTransitionLatency = n.max_transition_latency;
        if (InterlockedIncrement(&a->perf_logged) <= 3 || (a->prm.perf_log && s.state != a->perf_last_state && InterlockedIncrement(&a->perf_change_logs) <= 64))
            agx_log(&a->os.os, "agxkmd: perfdata node: state %lu (valid %lu) -> %llu Hz (max %llu Hz)\n", (unsigned long)s.state, (unsigned long)s.state_valid, (unsigned long long)d.Frequency, (unsigned long long)d.MaxFrequency);
        a->perf_last_state = s.state;
        return agx_wddm_qai_copy(out, size, &d, sizeof(d));
    }
    if (type == DXGKQAITYPE_ADAPTERPERFDATA) {
        struct agx_perf_adapter p;
        DXGK_ADAPTER_PERFDATA d;

        agx_perf_adapter_fill(&s, &p);
        RtlZeroMemory(&d, sizeof(d));
        d.MemoryFrequency = p.mem_freq_hz;
        d.MaxMemoryFrequency = p.mem_max_freq_hz;
        d.MaxMemoryFrequencyOC = p.mem_max_freq_oc_hz;
        d.MemoryBandwidth = p.mem_bandwidth_bytes;
        d.PCIEBandwidth = p.pcie_bandwidth_bytes;
        d.FanRPM = p.fan_rpm;
        d.Power = p.power;
        d.Temperature = p.temperature_dc;
        d.PowerStateOverride = p.power_state_override;
        return agx_wddm_qai_copy(out, size, &d, sizeof(d));
    } else {
        struct agx_perf_caps c;
        DXGK_ADAPTER_PERFDATACAPS d;

        agx_perf_caps_fill(&s, &c);
        RtlZeroMemory(&d, sizeof(d));
        d.MaxMemoryBandwidth = c.max_mem_bandwidth;
        d.MaxPCIEBandwidth = c.max_pcie_bandwidth;
        d.MaxFanRPM = c.max_fan_rpm;
        d.TemperatureMax = c.temperature_max_dc;
        d.TemperatureWarning = c.temperature_warn_dc;
        return agx_wddm_qai_copy(out, size, &d, sizeof(d));
    }
}

/* Which types dxgkrnl asks is not known for this build (never run), so EVERY request is logged with its sizes ("agxkmd: qai type N in A out B -> status"); the answers:
 *   DRIVERCAPS            real (above)                          QUERYSEGMENT4   minimal: one segment, no backing
 *   WDDMDEVICECAPS (29)   real: DXGK_WDDMDEVICECAPS.WDDMVersion = the caps version (the header says the OS asks it after AddDevice and BEFORE StartDevice, WDDM 2.6+)
 *   DEVICE_TYPE_CAPS (28) real: integrated (Discrete 0, Detachable 0)
 *   HISTORYBUFFERPRECISION (10) minimal: zero precision (no GPU timestamp history)
 *   everything else       STATUS_NOT_SUPPORTED (segment 1/2/3, power components, GpuMmu caps, physical-adapter caps, display extension, GPU version, partitioning caps: features this adapter does not claim) */
static NTSTATUS AgxDdiQueryAdapterInfo(IN_CONST_HANDLE hAdapter,
                                       IN_CONST_PDXGKARG_QUERYADAPTERINFO pQueryAdapterInfo)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;
    NTSTATUS st;
    ULONG in0 = 0xffffffffu; /* first dword of the input, for the log (type 14: LevelIndex | PhysicalAdapterIndex << 16) */

    agx_crumb_hot("QAI enter type %d in %p/%lu out %p/%lu", (int)pQueryAdapterInfo->Type, pQueryAdapterInfo->pInputData, (unsigned long)pQueryAdapterInfo->InputDataSize, pQueryAdapterInfo->pOutputData,
              (unsigned long)pQueryAdapterInfo->OutputDataSize);
    if (pQueryAdapterInfo->pInputData != NULL && pQueryAdapterInfo->InputDataSize >= sizeof(ULONG))
        in0 = *(const ULONG *)pQueryAdapterInfo->pInputData;
    switch (pQueryAdapterInfo->Type) {
    case DXGKQAITYPE_DRIVERCAPS:
        st = agx_wddm_query_drivercaps(a, pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize);
        break;
    case DXGKQAITYPE_QUERYSEGMENT4:
        st = agx_wddm_query_segment4(a, pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize);
        break;
    case DXGKQAITYPE_WDDMDEVICECAPS: {
        DXGK_WDDMDEVICECAPS dc;

        dc.WDDMVersion = agx_wddm_caps_version(a->prm.ddi_version);
        st = agx_wddm_qai_copy(pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize, &dc, sizeof(dc));
        break;
    }
    case DXGKQAITYPE_DEVICE_TYPE_CAPS: {
        DXGK_DEVICE_TYPE_CAPS tc;

        RtlZeroMemory(&tc, sizeof(tc));
        st = agx_wddm_qai_copy(pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize, &tc, sizeof(tc));
        break;
    }
    case DXGKQAITYPE_HISTORYBUFFERPRECISION:
        st = agx_wddm_qai_copy(pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize, "", 0); /* zeroed */
        break;
    case DXGKQAITYPE_GPUMMUCAPS: /* 13 */
        if (!a->mm.gpummu) {
            st = STATUS_NOT_SUPPORTED;
        } else {
            DXGK_GPUMMUCAPS g;

            agx_wddm_fill_gpummucaps(a, &g);
            st = agx_wddm_qai_copy(pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize, &g, sizeof(g));
            agx_crumb_hot("QAI 13 answer: value 0x%x mode %d vabits %u leaf64 %u levels %u (out %lu, struct %lu)", (unsigned)g.Value, (int)g.PageTableUpdateMode, g.VirtualAddressBitCount, g.LeafPageTableSizeFor64KPagesInBytes, g.PageTableLevelCount,
                      (unsigned long)pQueryAdapterInfo->OutputDataSize, (unsigned long)sizeof(g));
            agx_log_hot(&a->os.os, "agxkmd: qai gpummucaps: value 0x%x mode %d vabits %u leaf64 %u levels %u\n", (unsigned)g.Value, (int)g.PageTableUpdateMode, g.VirtualAddressBitCount, g.LeafPageTableSizeFor64KPagesInBytes,
                    g.PageTableLevelCount);
        }
        break;
    case DXGKQAITYPE_PAGETABLELEVELDESC: /* 14 */
        if (!a->mm.gpummu) {
            st = STATUS_NOT_SUPPORTED;
        } else if ((in0 & 0xffffu) >= a->mm.levels) {
            st = STATUS_INVALID_PARAMETER; /* a level that does not exist: logged, in case dxgkrnl asks for the root of a 2-level model */
        } else {
            const struct agx_mm_level_desc *l = &a->mm.lv[in0 & 0xffffu];
            DXGK_PAGE_TABLE_LEVEL_DESC d;

            RtlZeroMemory(&d, sizeof(d));
            d.PageTableIndexBitCount = l->index_bits;
            d.PageTableSegmentId = l->segment_id;
            d.PagingProcessPageTableSegmentId = l->paging_segment_id;
            d.PageTableSizeInBytes = l->size_bytes;
            d.PageTableAlignmentInBytes = l->align_bytes;
            st = agx_wddm_qai_copy(pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize, &d, sizeof(d));
            agx_crumb_hot("QAI 14 answer: level %lu bits %u seg %u pseg %u size %u align %u (out %lu, struct %lu)", in0 & 0xffffu, d.PageTableIndexBitCount, d.PageTableSegmentId, d.PagingProcessPageTableSegmentId, d.PageTableSizeInBytes,
                      d.PageTableAlignmentInBytes, (unsigned long)pQueryAdapterInfo->OutputDataSize, (unsigned long)sizeof(d));
            agx_log_hot(&a->os.os, "agxkmd: qai leveldesc %lu: bits %u seg %u pseg %u size %u align %u\n", in0 & 0xffffu, d.PageTableIndexBitCount, d.PageTableSegmentId, d.PagingProcessPageTableSegmentId,
                    d.PageTableSizeInBytes, d.PageTableAlignmentInBytes);
        }
        break;
    case DXGKQAITYPE_PHYSICALADAPTERCAPS: /* 15: dxgkrnl asks it for every WDDM 2.0+ adapter (input DXGK_QUERYPHYSICALADAPTERCAPSIN: the physical adapter index); one adapter, one execution node that is also the paging node */
        if (!(a->prm.qai_mode & 1u)) {
            st = STATUS_NOT_SUPPORTED;
        } else {
            DXGK_PHYSICALADAPTERCAPS pc;

            if (in0 != 0) { /* one physical adapter */
                st = STATUS_INVALID_PARAMETER;
                break;
            }
            RtlZeroMemory(&pc, sizeof(pc));
            /* AVD.md "B2 fix": the node count dxgkrnl keeps per physical adapter (DXGADAPTER+0xc80 record, u16 [0]) comes from THIS answer, not from DRIVERCAPS.
             * DxgkCreateContextVirtualInternal (28000 rva 12f718, WdLog line 0x11e) refuses NodeOrdinal >= it before DxgkDdiCreateContext is called: with 1 here the
             * agx-int-129 node-1 contexts (agxvdec, the UMD's VIDEO_DECODE queue) failed although DRIVERCAPS said 2.  One source: agx_wavd_node_count. */
            pc.NumExecutionNodes = (WORD)agx_wavd_node_count(a->avd);
            pc.PagingNodeIndex = 0;
            /* m1e: dxgkrnl hands its array slot (DXGADAPTER+0xc28 + index * 0x158) as the output buffer and later calls DpiGetPnpRegistryKeyName on this handle (dxgmms2 70060): NULL = access violation at
             * dxgkrnl RVA 0x3345dc (DXGKRNL-START.md section 8). Its own default path stores the FDO, which is the DeviceHandle of DXGKRNL_INTERFACE. */
            pc.DxgkPhysicalAdapterHandle = (HANDLE)a->dxgk.DeviceHandle;
            pc.Flags.GpuMmuSupported = agx_wddm_gpummu_flag(a);
            st = agx_wddm_qai_copy(pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize, &pc, sizeof(pc)); /* writes min(OutputDataSize, sizeof) bytes only */
            agx_crumb("QAI 15 handle %p nodes %u flags 0x%x out %lu (struct %lu)", pc.DxgkPhysicalAdapterHandle, (unsigned)pc.NumExecutionNodes, (unsigned)pc.Flags.Value, (unsigned long)pQueryAdapterInfo->OutputDataSize, (unsigned long)sizeof(pc));
        }
        break;
    case DXGKQAITYPE_NUMPOWERCOMPONENTS: /* 6: only asked when DRIVERCAPS.SupportRuntimePowerManagement is set (InitializePowerManagement returns 0 at once otherwise); 0 components is accepted (line 0x1379) */
        {
            const UINT zero = 0;

            st = agx_wddm_qai_copy(pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize, &zero, sizeof(zero));
        }
        break;
    case DXGKQAITYPE_NODEPERFDATA: /* 24 */
    case DXGKQAITYPE_ADAPTERPERFDATA: /* 25 */
        st = agx_wddm_query_perfdata(a, pQueryAdapterInfo->Type, in0 == 0xffffffffu ? 0 : in0, pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize);
        break;
    case DXGKQAITYPE_ADAPTERPERFDATA_CAPS: /* 26: static perf-data caps, once per GPU (dxgkrnl asks at the adapter's initialisation; a failure there is only a level-3 log) */
        if (a->prm.perf_data) {
            st = agx_wddm_query_perfdata(a, pQueryAdapterInfo->Type, in0 == 0xffffffffu ? 0 : in0, pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize);
        } else if (!(a->prm.qai_mode & 2u)) {
            st = STATUS_NOT_SUPPORTED;
        } else {
            DXGK_ADAPTER_PERFDATACAPS pf;

            RtlZeroMemory(&pf, sizeof(pf));
            st = agx_wddm_qai_copy(pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize, &pf, sizeof(pf));
        }
        break;
    case DXGKQAITYPE_GPUVERSION: /* 27: BIOS version and architecture name (two WCHAR[32]) */
        if (!(a->prm.qai_mode & 2u)) {
            st = STATUS_NOT_SUPPORTED;
        } else {
            DXGK_GPUVERSION gv;
            static const WCHAR arch[] = L"Apple AGX G17";

            RtlZeroMemory(&gv, sizeof(gv));
            RtlCopyMemory(gv.GpuArchitecture, arch, sizeof(arch));
            st = agx_wddm_qai_copy(pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize, &gv, sizeof(gv));
        }
        break;
    case DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION: /* 16: ADAPTER_DISPLAY::CreateDisplayCore asks it of every display-capable adapter (wdline 0x11e2); a failure is tolerated (the 044 start went on to CreateProcess).
                                                    * With the display on: no secure display, no virtual modes, no HDR scan-out, no USB4 targets = all zero; render-only: NOT_SUPPORTED as before. */
        if (!a->disp.on) {
            st = STATUS_NOT_SUPPORTED;
        } else {
            DXGK_DISPLAY_DRIVERCAPS_EXTENSION x;

            x.Value = 0;
            st = agx_wddm_qai_copy(pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize, &x, sizeof(x));
        }
        break;
    case DXGKQAITYPE_QUERYCOLORIMETRYOVERRIDES: /* 19: DpiGetMonitorColorimetryOverride (dxgkrnl 28000 rva 0x1dd180): any failure zeroes the DXGK_COLORIMETRY and means "no driver override, take the EDID's"; a success is checked by
                                                 * DpiFdoValidateDxgkColorimetry. The panel's colorimetry comes from the EDID (sRGB chromaticity), so there is no override to give. */
    case DXGKQAITYPE_DISPLAYID_DESCRIPTOR: /* 20: DpiQueryDisplayIDDescriptor (rva 0x1de208) for MonitorDescriptorState::OnInitializePhysicalMonitor: only a STATUS_BUFFER_TOO_SMALL size answer starts a DisplayID read; any other
                                            * status = no DisplayID, the EDID of QueryDeviceDescriptor stays the descriptor. Ours is EDID only. */
        st = STATUS_NOT_SUPPORTED;
        break;
    case DXGKQAITYPE_64BITONLYCAPS: /* 47: in the header, in no documentation; the layout is unknown, so it stays NOT_SUPPORTED (a type unknown to older drivers: the OS has to tolerate it) */
        st = STATUS_NOT_SUPPORTED;
        break;
    case DXGKQAITYPE_PHYSICAL_MEMORY_CAPS: /* 34 */
        if (!a->mm.gpummu && !(a->prm.qai_mode & 4u)) {
            st = STATUS_NOT_SUPPORTED;
        } else {
            DXGK_PHYSICAL_MEMORY_CAPS pm;

            RtlZeroMemory(&pm, sizeof(pm));
            pm.HighestVisibleAddress.QuadPart = (1ll << 42) - 1; /* the UAT's output field is bits 41:14 */
            agx_crumb("QAI 34 answer: highest visible 0x%llx (out %lu, struct %lu)", (unsigned long long)pm.HighestVisibleAddress.QuadPart, (unsigned long)pQueryAdapterInfo->OutputDataSize, (unsigned long)sizeof(pm));
            st = agx_wddm_qai_copy(pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize, &pm, sizeof(pm));
        }
        break;
    case DXGKQAITYPE_PAGINGPROCESSGPUVASIZE: /* 48: Learn: size in megabytes; the output layout is in no header: answered as 1024 as many bytes as the buffer holds (unverified layout) */
        if (!a->mm.gpummu) {
            st = STATUS_NOT_SUPPORTED;
        } else {
            const UINT64 v = AGX_MM_PAGING_VA_BYTES >> 20; /* Learn: the size of the paging process GPU VA space in MEGABYTES */

            agx_crumb("QAI 48 answer: %llu MiB written as a UINT64 (out %lu)", (unsigned long long)v, (unsigned long)pQueryAdapterInfo->OutputDataSize);

            st = agx_wddm_qai_copy(pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize, &v, sizeof(v));
        }
        break;
    default:
        st = STATUS_NOT_SUPPORTED;
        break;
    }
    agx_crumb_hot("QAI %d in %lu out %lu -> 0x%08lx", (int)pQueryAdapterInfo->Type, (unsigned long)pQueryAdapterInfo->InputDataSize, (unsigned long)pQueryAdapterInfo->OutputDataSize, (unsigned long)st);
    agx_crumb_wdline("QAI exit");
    agx_log_hot(&a->os.os, "agxkmd: qai type %d in %lu out %lu in0 0x%lx -> 0x%08lx\n", (int)pQueryAdapterInfo->Type, (unsigned long)pQueryAdapterInfo->InputDataSize, (unsigned long)pQueryAdapterInfo->OutputDataSize, (unsigned long)in0, (unsigned long)st);
    return st;
}

/* ---- render path: stubs ------------------------------------------------------------------- */

/* K2 of the fourth driver-night list: DXGK device / context = the core's render instances. Everything here is thin over core functions that the host tests run (core/agx_gpu_render.c: agx_gpu_rctx_pool_*,
 * agx_gpu_rctx_create_policy / _destroy, agx_gpu_submit_render_ctx; tests/agx_el2_host test_fwboot.c). Windows-only code: built on the VM (/W4 /WX), not run.
 *  - One DXGK context = one render instance = one GPU user context (slot k = context id k + 1, queue pair 3 + 2k / 4 + 2k, HW-buffer ID k + 1; the pairing that ran on hardware).
 *  - The limit is explicit: AGX_GPU_RCTX_PROVEN = 2 simultaneous contexts (AGX UNRESOLVED(more-than-two-render-contexts)). CreateContext beyond it fails with STATUS_INSUFFICIENT_RESOURCES and the log line
 *    "agx: render contexts: the limit of 2 simultaneous contexts is reached ...". Memory per context: the driver policy's 48 MiB contiguous heap (AGX UNRESOLVED(contiguous-alloc)) plus the instance's buffers.
 *  - DestroyContext = agx_gpu_rctx_pool_release = PARK (K1): the slot's buffers and channels are kept, a later CreateContext reuses it. With no tlbi_asid hook (this glue: agx_os_wdm.c,
 *    AGX UNRESOLVED(tlbi_asid under Windows)) the park is refused by the core, the slot is lost for the boot and the DXGK context is still destroyed (the DDI must not fail it): a process that creates and destroys
 *    contexts uses up the two slots. Logged per destroy.
 *  - AGX UNRESOLVED(residency): nothing stages memory into the instance's user context yet (no allocation is mapped: DxgkDdiBuildPagingBuffer is a stub, win/gpu/agxkmd/GPUMMU-16K.md), so a submission of such a
 *    context ends AGX_EUNRESOLVED (no staged context) until that exists. The context lifecycle itself is complete.
 *  - Create / destroy / submit exclude each other and the poll DPC with submit_busy (they all poll the outboxes and drain the rings in the core's wait loops, PASSIVE_LEVEL); a caller that finds it taken gets
 *    STATUS_DEVICE_BUSY. A create waits for the gate first (TDRCTX.md: dxgkrnl turns a busy create into E_FAIL from pfnCreateContextVirtualCb, the app's queue / device creation fails). */
/* m1b: one GPU address space per DXGK process (DxgkDdiCreateProcess). User process: the real UAT, via agx_ptxlat (UPDATE_PAGE_TABLE entries -> 16 KiB leaves). It is the tables of the process's first
 * render context when one exists (bound at CreateContext, installed in the TTBAT by the core) and otherwise a private, uninstalled set made at the first update (agx_uat_ctx_init): translation is real, the GPU
 * sees it only for a bound context. System (paging) process: the CPU-only software table (agx_swpt), 4 KB entries, never the UAT. */
typedef struct agx_wddm_process {
    AGX_ADAPTER *a;
    _Bool system;
    ULONG flags;
    struct agx_xl_ctx xl;
    struct agx_uat priv_uat;
    _Bool priv_ok;
    unsigned long long compl_n; /* run5: requests of this process that finished (written to the UMD's completion word at AGX_COMPL_VA) */
    unsigned bound_ctx; /* the core user-context id whose tables xl.uat points at; 0 = the private set */
    struct agx_gpu_rctx *rc; /* contexts task: the render slot of the process (one per process: its mappings live in that slot's tables); NULL = none taken. Guarded by ctx_lock */
    unsigned char img_src; /* SECNEXT: where img came from: 0 none, 1 the CreateProcess arguments, 2 the image of the current process at CreateProcess, 3 the same at the first CreateDevice */
    ULONG pid; /* NATIVE-PERF S0: the process id at CreateProcess (the PerfLedger key with img) */
    char img[AGX_CHURN_NAME]; /* the image name from CreateProcess (last path component, ASCII), empty when dxgkrnl gave none: the churn telemetry's key */
    unsigned latches; /* SECS2 F3: submissions of this process that latched the device (agx_latch_proc_note); at AGX_LATCH_PROC_CAP its submissions are refused until DestroyProcess */
    volatile LONG esc_wait; /* SECFIX1 F9: 1 while one 'AGXW' escape of this process waits (one waiter per process) */
    unsigned nctx;      /* DXGK contexts of the process that share the slot; the slot goes back to the pool when the last one is destroyed */
    struct agx_swpt swpt;
    _Bool swpt_ok;
    struct agx_vmap vm; /* M2: what UPDATE_PAGE_TABLE mapped for this process (guarded by mm_mutex); the submit path stages its view of the context from it */
    void *avd; /* AVD-WDDM.md B1 part 2: the process's dart-avd0 mirror (agx_wavd.c), made by its first node-1 user context */
} AGX_PROCESS;

typedef struct agx_wddm_device {
    AGX_ADAPTER *a;
    AGX_PROCESS *proc; /* hKmdProcess of CreateDevice (NULL under MemModel 0) */
} AGX_DEVICE;

typedef struct agx_wddm_context {
    AGX_ADAPTER *a;
    struct agx_wddm_device *dev; /* the device it was made on, NULL once that is destroyed */
    struct agx_gpu_rctx *rc; /* a slot of a->rpool, shared by every context of the process; NULL for a system context (the paging process's: no render instance) */
    AGX_PROCESS *proc;
    struct agx_wddm_context *next; /* a->ctx_head */
    _Bool counted; /* holds one reference of proc->nctx (or, without a process, owns its slot alone) */
    uint64_t usc_exec_base; /* M2: from the UMD's agx_ctx_priv (validated) */
    uint64_t t_create_ms;   /* churn telemetry: when CreateContext made it */
    ULONG submits;          /* churn telemetry: jobs it submitted (agx_wddm_run_req) */
    _Bool churn;            /* counted in a->churn at create (a destroy counts only those) */
    _Bool stub; /* created under a StartMode 0 start: no GPU slot, nothing to release */
    UCHAR kind; /* D3D11-PATH D.13: AGX_CTXK_* (ExAllocatePool2 zeroes it: user) */
    _Bool gpuva; /* 140b: DXGK_CREATECONTEXTFLAGS.VirtualAddressing (dxgkrnl's DXGCONTEXT m_bUseGpuVa): DxgkDdiPresent's list is DXGK_PRESENTALLOCATIONINFO, not DXGK_ALLOCATIONLIST */
    uint64_t compl_va; /* D3D11-PATH D.15: the GPU VA of this context's own completion word buffer (agx_ctx_priv.compl_va); 0 = the process word at AGX_COMPL_VA (an old UMD) */
    uint64_t compl_n;  /* requests of this context that finished (its word's value) */
    uint64_t compl_pa; /* the page the word was last written through (for the logs) */
} AGX_CONTEXT;

/* the sq thread, after the job was reported: one record into the ledger of the submitting process. `fresh` words only (a refused request keeps the previous job's lat_*) */
static void agx_wddm_pl_feed(AGX_ADAPTER *a, const AGX_CONTEXT *c)
{
    LARGE_INTEGER hz;
    struct agx_pl_job j;
    struct agx_pl_proc *p;
    const struct agx_gpu_job_res *r = &a->lat_job;
    KIRQL irql;

    if (!a->g.perf_ledger || c == NULL || c->proc == NULL || InterlockedExchange(&a->lat_fresh, 0) == 0)
        return;
    (void)KeQueryPerformanceCounter(&hz);
    for (unsigned i = 0; i < AGX_PLS_N; i++)
        j.us[i] = AGX_PL_NA;
    j.us[AGX_PLS_DDI_THR] = agx_wddm_pl_us(a->t_ddi, a->lat_thr, hz.QuadPart);
    j.us[AGX_PLS_CACHE0] = agx_wddm_pl_us((LONGLONG)a->lat_c0k0, (LONGLONG)a->lat_c0k1, hz.QuadPart);
    j.us[AGX_PLS_PREPARE] = agx_wddm_pl_us((LONGLONG)r->kp, (LONGLONG)r->k0, hz.QuadPart);
    j.us[AGX_PLS_CACHE1] = agx_wddm_pl_us((LONGLONG)a->lat_c1k0, (LONGLONG)a->lat_c1k1, hz.QuadPart);
    j.us[AGX_PLS_REPORT] = agx_wddm_pl_us(a->lat_ret, a->lat_rep1, hz.QuadPart);
    j.us[AGX_PLS_TOTAL] = agx_wddm_pl_us(a->t_ddi, a->lat_rep1, hz.QuadPart);
    j.c0_bytes = a->lat_c0b;
    j.c1_bytes = a->lat_c1b;
    j.passes = a->lat_recs;
    j.pstate = 0xffffffffu;
    j.powered = 0xffffffffu;
    if (a->pl_kl_new) { /* the CQ stamps of this job (the last pass of a chain) */
        struct agx_kicklat_us o;

        agx_kicklat_split(&a->pl_kl, (uint64_t)hz.QuadPart, &o);
        j.us[AGX_PLS_KICK_TA] = o.kick_ta;
        j.us[AGX_PLS_TA] = o.ta;
        j.us[AGX_PLS_TA_3D] = o.ta_3d;
        j.us[AGX_PLS_D3] = o.d3;
        j.us[AGX_PLS_END_SEEN] = o.end_done;
        j.pstate = a->pl_kl.pstate1;
        j.powered = a->pl_kl.e71c1;
    }
    KeAcquireSpinLock(&a->pl_lock, &irql);
    p = agx_pl_slot(&a->pl, c->proc->pid, c->proc->img);
    agx_pl_job(p, &j);
    KeReleaseSpinLock(&a->pl_lock, irql);
}

/* DestroyProcess: the last (total) lines of the process, and its slot is free again */
static void agx_wddm_pl_proc_end(AGX_ADAPTER *a, const AGX_PROCESS *p)
{
    struct agx_pl_proc snap = {0}, *s;
    KIRQL irql;
    BOOLEAN have = FALSE;

    if (p == NULL || p->system)
        return;
    KeAcquireSpinLock(&a->pl_lock, &irql);
    s = agx_pl_find(&a->pl, p->pid, p->img);
    if (s != NULL) {
        snap = *s;
        RtlZeroMemory(s, sizeof *s);
        have = snap.jobs != 0;
    }
    KeReleaseSpinLock(&a->pl_lock, irql);
    if (have)
        agx_wddm_pl_log_proc(a, &snap);
}

#define AGX_CTXK_USER 0u   /* an application's render context: takes the process's slot */
#define AGX_CTXK_SYSTEM 1u /* dxgkrnl's paging context */
#define AGX_CTXK_GDI 2u    /* the CDD context */
#define AGX_CTXK_STUB 3u   /* StartMode 0 */
#define AGX_CTXK_PRESENT 4u /* KFIX.md: an application's non-VA context (the UMD's blt-present context, pfnCreateContextCb): no render instance, its DMA buffers hold no GPU work */
#define AGX_CTXK_AVD 5u    /* AVD-WDDM.md B1: a node-1 (video decode) context, agx_wavd.c */

typedef struct agx_wddm_alloc {
    UINT64 size;
    UINT kind; /* 0 = size defaulted (no UMD private data), 1 = the UMD's agx_alloc_priv, validated (d) */
    struct agx_m2_alloc d;
    _Bool gpu_only;       /* swap2: reported CpuVisible 0 (AGX_ALLOC_FLAG_GPU_ONLY; since D3D11-PATH D.9 whatever SharedGpuOnly says) */
    LONG prefill_state;   /* swap2: 0 none, 1 pending (written at the first Resident NOTIFY_RESIDENCY), 2 written, 3 refused (logged) */
    LONG desc_logged;     /* 140: DescribeAllocation logged its answer for this allocation: bit 0 a plain query, bit 1 one with Flags.CheckDisplayMode (SetDisplayMode's) */
} AGX_ALLOC;

/* M2: what DxgkDdiOpenAllocation returns as hDeviceSpecificAllocation: the description the UMD gave (dxgkrnl's hAllocation is its own handle, not our AGX_ALLOC) */
typedef struct agx_wddm_open {
    UINT64 size;
    UINT kind;
    struct agx_m2_alloc d;
} AGX_OPEN;

/* DISPLAY.md 2A callbacks of wddm/agx_wdisp.c. The addresses VidMm passes for segment 1 are taken like the residency path does: a segment offset, or an address that already has the segment's GPU base. */
static PVOID agx_wddm_seg_ptr(AGX_ADAPTER *a, UINT seg, UINT64 addr, UINT64 bytes);
static void *agx_wddm_disp_seg_ptr(void *ctx, UINT seg, UINT64 addr, UINT64 bytes)
{
    if (addr < AGX_MM_SEG_GPU_BASE)
        addr += AGX_MM_SEG_GPU_BASE;
    return agx_wddm_seg_ptr((AGX_ADAPTER *)ctx, seg, addr, bytes);
}

static _Bool agx_wddm_disp_alloc_desc(void *ctx, HANDLE h, struct agx_m2_alloc *d, UINT64 *bytes)
{
    const AGX_ALLOC *al = (const AGX_ALLOC *)h;

    UNREFERENCED_PARAMETER(ctx);
    if (al == NULL || al->kind != 1)
        return 0;
    *d = al->d;
    *bytes = al->size;
    return 1;
}

/* DISPLAY.md 12 (084): DisplayMode 3. Segment 1 is one contiguous block (agx_wddm_seg_alloc), so an allocation's PA is the block's PA plus its segment offset. */
static _Bool agx_wddm_disp_seg_pa(void *ctx, UINT seg, UINT64 addr, UINT64 bytes, UINT64 *pa)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)ctx;

    if (addr < AGX_MM_SEG_GPU_BASE)
        addr += AGX_MM_SEG_GPU_BASE;
    if (seg != AGX_MM_SEG_ID || a->seg_va == NULL || addr - AGX_MM_SEG_GPU_BASE + bytes > a->seg_bytes)
        return 0;
    *pa = a->seg_pa + (addr - AGX_MM_SEG_GPU_BASE);
    return 1;
}

static void *agx_wddm_disp_pa_va(void *ctx, UINT64 pa, UINT64 bytes)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)ctx;

    if (a->seg_va == NULL || pa < a->seg_pa || pa - a->seg_pa + bytes > a->seg_bytes)
        return NULL;
    return (UCHAR *)a->seg_va + (pa - a->seg_pa);
}

/* 140c: the frame fence = the queue's own render marks (core/agx_m2.c, counted at every slot release: finished, watchdog, flush, preemption drop, engine reset). 140b counted done only on two of
 * those paths: the 2 requests the boot's level-2 recovery aborted stayed "not done" for good, so every flip of the run waited out AGX_FFLIP_FENCE_MAX_US (93 flips in 10 s, late 89).
 * Any IRQL (SetVidPnSourceAddress may come at DIRQL): two aligned 64-bit loads, no lock; the writers hold sq_lock. */
static void agx_wddm_disp_render_fence(void *ctx, UINT64 *queued, UINT64 *done)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)ctx;

    agx_wddm_render_marks(a, queued, done);
}

static unsigned agx_wddm_defer_settle(AGX_ADAPTER *a);
static void agx_wddm_disp_settle(void *ctx)
{
    (void)agx_wddm_defer_settle((AGX_ADAPTER *)ctx);
}

/* the per-device handle of DxgkDdiPresent's allocation list (OpenAllocation's AGX_OPEN) */
static _Bool agx_wddm_disp_open_desc(HANDLE h, struct agx_m2_alloc *d, UINT64 *bytes)
{
    const AGX_OPEN *o = (const AGX_OPEN *)h;

    if (o == NULL || o->kind != 1)
        return 0;
    *d = o->d;
    *bytes = o->size;
    return 1;
}

#define AGX_WDDM_SLOT_MARGIN (16ull << 20) /* the instance's buffers besides the heap (RTM, queues, records, aliases) */
/* pool-001: with PoolOverflow the pool keeps AGX_WDDM_POOL_TABLE_RESERVE for the UAT table pages of every slot (and the slot block of the descriptor); a create is refused only below AGX_WDDM_POOL_TABLE_MIN */
#define AGX_WDDM_POOL_TABLE_RESERVE AGX_OS_WDM_TABLE_RESERVE
#define AGX_WDDM_POOL_TABLE_MIN (2ull << 20)
#define AGX_WDDM_SUBMIT_MS 3000 /* the wait of the core's create / submit loops */
#define AGX_WDDM_CTX_GATE_MS (AGX_WDDM_SUBMIT_MS + 500) /* TDRCTX.md: how long CreateContext waits for the gate (a core call in flight returns within AGX_WDDM_SUBMIT_MS) */
#define AGX_WDDM_DMA_BUFFER_BYTES 0x10000 /* AGX UNRESOLVED(dma-buffer-size): a value dxgkrnl accepts; nothing reads the DMA buffer, the work is in the UMD private data */

/* Slots whose last owner left while the gate was taken (agx_wddm_slot_release): parked by whoever holds the gate next. Gate held. */
static void agx_wddm_reap_pending(AGX_ADAPTER *a)
{
    LONG m = InterlockedExchange(&a->rel_pending, 0);

    for (unsigned k = 0; m != 0 && k < AGX_GPU_RCTX_SLOTS; k++)
        if (m & (1L << k)) {
            m &= ~(1L << k);
            (void)agx_gpu_rctx_pool_release(&a->g, &a->rpool, &a->rpool.rc[k]); /* DYING when its last job has not stamped: retried by the pool */
        }
}

static BOOLEAN agx_wddm_gate_enter(AGX_ADAPTER *a)
{
    if (InterlockedCompareExchange(&a->submit_busy, 1, 0) != 0)
        return FALSE;
    KeFlushQueuedDpcs();
    if (a->rel_pending != 0)
        agx_wddm_reap_pending(a);
    return TRUE;
}

/* a DestroyContext that found the gate taken set its bit after that holder's reap: whoever sees a bit and a free gate takes it for the release, so that the slot is not left LIVE until some later create */
static void agx_wddm_pending_poke(AGX_ADAPTER *a)
{
    while (a->rel_pending != 0 && InterlockedCompareExchange(&a->submit_busy, 1, 0) == 0) {
        agx_wddm_reap_pending(a);
        InterlockedExchange(&a->submit_busy, 0);
    }
}

static void agx_wddm_gate_leave(AGX_ADAPTER *a)
{
    InterlockedExchange(&a->submit_busy, 0);
    agx_wddm_pending_poke(a);
}

static void agx_wddm_proc_fill_name(AGX_ADAPTER *a, AGX_PROCESS *p, unsigned char src); /* SECNEXT: defined next to CreateProcess */

static NTSTATUS AgxDdiCreateDevice(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_CREATEDEVICE pCreateDevice)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;
    AGX_DEVICE *d = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*d), AGX_WDDM_POOL_TAG);

    if (d == NULL)
        return STATUS_NO_MEMORY;
    d->a = a;
    d->proc = (AGX_PROCESS *)pCreateDevice->hKmdProcess;
    agx_wddm_proc_fill_name(a, d->proc, 3); /* SECNEXT: the first device of the process runs in its own context [I] */
    if (a->mm.gpummu)
        agx_log_hot(&a->os.os, "agxkmd: CreateDevice: pasid %lu hKmdProcess %p flags 0x%lx\n", (unsigned long)pCreateDevice->Pasid, pCreateDevice->hKmdProcess, (unsigned long)pCreateDevice->Flags.Value);
    pCreateDevice->hDevice = d; /* the per-process GPU address space (a UAT context) is the context's, see AgxDdiCreateContext; nothing is allocated for the device itself */
    return STATUS_SUCCESS;
}

static void agx_wddm_mm_lock(AGX_ADAPTER *a);
static void agx_wddm_mm_unlock(AGX_ADAPTER *a);

/* ---- contexts task: the lifetime of a render slot ----
 * One render slot per PROCESS that has DXGK contexts, shared by all of them (the process's mappings live in that slot's tables, so a second context of a process could never submit anyway: "one render context
 * per process"; presentprobe's two devices took two slots and lost them). The slot is taken by the process's first CreateContext and goes back to the pool when its last context is destroyed, whichever of
 * DestroyContext / DestroyDevice / DestroyProcess / StopDevice gets there first. */

/* SECRF F1: the firmware crashed inside the ack of a recovery (agx_gpu_recover returned 2 on its crash-log offer; P205-SEC: crash-log offer in the ack's millisecond, the reset never came). No reset will
 * come and nothing may be sent to it: the GPU is marked LOST at once, the state ResetFromTimeout sets after its 3 s wait, so the core call returns now and dxgkrnl sees no TDR. */
static void agx_wddm_fw_crash_lost(AGX_ADAPTER *a, const char *where)
{
    if (a->g.fw_crashed && InterlockedExchange(&a->gpu_lost, 1) == 0)
        agx_log(&a->os.os, "agxkmd: %s: the firmware crashed after the recovery ack (crash-log offer): the GPU is marked LOST at once (no TDR), recovery = reboot\n", where);
}

/* SECFIX1 F4: the GPU TLB invalidate of a user context after translations were removed or replaced. It must reach the GPU: with no hook (the monitor lacks the HVC, TlbiMode 0 / 1) or a hook that
 * reported a failure the old translations may still be live, so the unmap / unbind / DestroyProcess is NOT reported as clean: the GPU is marked LOST (no job runs any more, no slot is handed on;
 * the parks refuse by themselves, agx_uat_ctx_invalidate returns AGX_EIO). Returns 1 when the invalidate reached the GPU. */
static _Bool agx_wddm_gpu_tlbi(AGX_ADAPTER *a, unsigned ctx, const char *what)
{
    if (agx_tlbi_asid(&a->os.os, agx_uat_tlbi_asid_operand(ctx)))
        return 1;
    if (InterlockedExchange(&a->gpu_lost, 1) == 0)
        agx_log(&a->os.os, "agxkmd: GPU TLB invalidate of context %u (%s) did not reach the GPU (%s): stale translations may be live, FAIL CLOSED: the GPU is marked LOST, recovery = reboot\n", ctx, what,
                a->os.os.tlbi_asid == NULL ? "no invalidate available: the monitor lacks the HVC" : "the monitor refused or failed it");
    return 0;
}

/* the process's tables are unbound from the slot's context before the slot is parked: the extents it mapped are removed from them (the next owner of the slot must find clean tables), the record of them
 * (p->vm) is kept, and the next context of the process replays it into its own slot's tables (AgxDdiCreateContext) */
static void agx_wddm_proc_unbind(AGX_ADAPTER *a, AGX_PROCESS *p, unsigned ctx)
{
    agx_wddm_mm_lock(a);
    if (!p->system && ctx != 0 && p->bound_ctx == ctx) {
        const unsigned left = p->vm.n;
        unsigned bad;

        bad = agx_xl_unbind(&p->xl); /* agx-p1: unmaps every recorded extent from the tables and keeps p->vm (no struct copy of a table that owns a heap array) */
        if (left != 0)
            (void)agx_wddm_gpu_tlbi(a, ctx, "unbind");
        p->xl.uat = p->priv_ok ? &p->priv_uat : NULL;
        p->bound_ctx = 0;
        InterlockedIncrement(&a->hl.unbind); /* 090 */
        agx_log_hot(&a->os.os, "agxkmd: process %p unbound from user context %u: %u extent(s) unmapped (%u failed), recorded for the next context\n", p, ctx, left, bad);
    }
    agx_wddm_mm_unlock(a);
}

/* the slot has no owner: parked now when the gate is free, else by the next gate holder (rel_pending). Never waits. */
static void agx_wddm_slot_release(AGX_ADAPTER *a, struct agx_gpu_rctx *rc, AGX_PROCESS *p)
{
    const unsigned slot = rc->slot;
    const unsigned ctx = rc->ctx;
    agx_status st;

    if (p != NULL)
        agx_wddm_proc_unbind(a, p, ctx);
    if (agx_wddm_gate_enter(a)) {
        st = agx_gpu_rctx_pool_release(&a->g, &a->rpool, rc);
        agx_wddm_gate_leave(a);
        agx_log_hot(&a->os.os, "agx: slot %u released: status %d (0 = parked for reuse, -EAGAIN = retried), live contexts %u, dying %u\n", slot, (int)st, (unsigned)agx_gpu_rctx_pool_live(&a->rpool),
                (unsigned)agx_gpu_rctx_pool_dying(&a->rpool));
        return;
    }
    InterlockedOr(&a->rel_pending, 1L << slot);
    agx_log_hot(&a->os.os, "agx: slot %u: the device is busy, the release is left to the next gate holder\n", slot);
    agx_wddm_pending_poke(a); /* a gate holder that left between the failed enter and the bit would not have seen it */
}

/* drop the reference of a counted context (p = the process it counted in, NULL = none) */
static void agx_wddm_ctx_drop(AGX_ADAPTER *a, AGX_CONTEXT *c, AGX_PROCESS *p)
{
    KIRQL irql;
    struct agx_gpu_rctx *rc = NULL;

    KeAcquireSpinLock(&a->ctx_lock, &irql);
    if (c->counted) {
        c->counted = 0;
        if (p != NULL && !p->system) {
            if (p->nctx != 0)
                p->nctx--;
            if (p->nctx == 0 && p->rc == c->rc) {
                rc = p->rc;
                p->rc = NULL;
            }
        } else {
            rc = c->rc; /* no process: the context owned its slot alone */
        }
    }
    c->rc = NULL;
    KeReleaseSpinLock(&a->ctx_lock, irql);
    if (rc != NULL)
        agx_wddm_slot_release(a, rc, p);
}

static void agx_wddm_ctx_link(AGX_ADAPTER *a, AGX_CONTEXT *c)
{
    KIRQL irql;

    KeAcquireSpinLock(&a->ctx_lock, &irql);
    c->next = a->ctx_head;
    a->ctx_head = c;
    KeReleaseSpinLock(&a->ctx_lock, irql);
}

static void agx_wddm_ctx_unlink(AGX_ADAPTER *a, AGX_CONTEXT *c)
{
    KIRQL irql;
    AGX_CONTEXT **pp;

    KeAcquireSpinLock(&a->ctx_lock, &irql);
    for (pp = &a->ctx_head; *pp != NULL; pp = &(*pp)->next)
        if (*pp == c) {
            *pp = c->next;
            break;
        }
    c->next = NULL;
    KeReleaseSpinLock(&a->ctx_lock, irql);
}

/* the first context still linked that satisfies dev == d (d != NULL) or proc == p, and was not yet detached from it; detached = its back pointer cleared. NULL = none left */
static AGX_CONTEXT *agx_wddm_ctx_detach_next(AGX_ADAPTER *a, AGX_DEVICE *d, AGX_PROCESS *p, AGX_PROCESS **procp)
{
    KIRQL irql;
    AGX_CONTEXT *c;

    KeAcquireSpinLock(&a->ctx_lock, &irql);
    for (c = a->ctx_head; c != NULL; c = c->next)
        if ((d != NULL && c->dev == d) || (p != NULL && c->proc == p))
            break;
    if (c != NULL) {
        /* clear every link that matched: clearing only one left a context that matched by the other link matching forever (the caller loops until none is left) and dropped twice */
        *procp = c->proc;
        if (d != NULL && c->dev == d)
            c->dev = NULL;
        if (p != NULL && c->proc == p)
            c->proc = NULL;
    }
    KeReleaseSpinLock(&a->ctx_lock, irql);
    return c;
}

/* a device or a process goes with contexts that dxgkrnl has not destroyed (a process that died with devices open, or a teardown that skips DestroyContext: the WinPE crumbs show CreateDevice,
 * CreateContext, DestroyDevice, no DestroyContext): their references are dropped here; the context memory stays until DestroyContext, if it ever comes. */
static void agx_wddm_ctx_orphans(AGX_ADAPTER *a, AGX_DEVICE *d, AGX_PROCESS *p)
{
    AGX_PROCESS *cp;
    AGX_CONTEXT *c;

    while ((c = agx_wddm_ctx_detach_next(a, d, p, &cp)) != NULL) {
        agx_log_hot(&a->os.os, "agx: %s destroyed with context %p still alive: its slot reference is dropped\n", d != NULL ? "device" : "process", c);
        agx_wddm_ctx_drop(a, c, cp);
    }
}

static NTSTATUS AgxDdiDestroyDevice(IN_CONST_HANDLE hDevice)
{
    AGX_DEVICE *d = (AGX_DEVICE *)hDevice;

    agx_wddm_ctx_orphans(d->a, d, NULL);
    ExFreePoolWithTag((PVOID)hDevice, AGX_WDDM_POOL_TAG);
    return STATUS_SUCCESS;
}

static NTSTATUS agx_wddm_ctx_status(agx_status st)
{
    switch (st) {
    case AGX_OK: return STATUS_SUCCESS;
    case AGX_EPOLICY: return STATUS_INSUFFICIENT_RESOURCES; /* the limit of simultaneous contexts, or the device not ready */
    case AGX_ENOMEM: return STATUS_NO_MEMORY;
    case AGX_ETIMEDOUT: return STATUS_IO_TIMEOUT;
    case AGX_EINVAL: return STATUS_INVALID_PARAMETER;
    default: return STATUS_UNSUCCESSFUL;
    }
}

/* the part of CreateContext that gives the context its render slot (non-system, GPU started) */
static NTSTATUS agx_wddm_ctx_slot(AGX_ADAPTER *a, AGX_CONTEXT *c)
{
    struct agx_gpu_rctx_res res;
    const struct agx_gpu_render_policy pol = agx_gpu_render_policy_driver();
    AGX_PROCESS *p = c->proc != NULL && !c->proc->system ? c->proc : NULL;
    struct agx_gpu_rctx *rc = NULL;
    uint64_t need;
    agx_status st;
    KIRQL irql;

    if (p != NULL) { /* the process already has its slot: share it */
        KeAcquireSpinLock(&a->ctx_lock, &irql);
        if (p->rc != NULL) {
            c->rc = p->rc;
            p->nctx++;
            c->counted = 1;
        }
        KeReleaseSpinLock(&a->ctx_lock, irql);
        if (c->counted) {
            agx_log_hot(&a->os.os, "agx: CreateContext: process %p shares its render slot (context %u), %u context(s)\n", p, c->rc->ctx, p->nctx);
            return STATUS_SUCCESS;
        }
    }
    {
        /* STALL.md: a reused (parked) slot needs no heap, so the check below passes with need 0; but every mapping of the process needs UAT table pages from the pool. With none left the
         * context would be made, every PB update refused, every submission refused before the firmware and the app would wait 10 s per submission for a completion word: refuse here. */
        unsigned nf = 0;
        const size_t av = agx_os_wdm_pool_avail(&a->os, &nf);

        if (av != (size_t)-1 && av < AGX_WDDM_POOL_TABLE_MIN) {
            if (InterlockedIncrement(&a->ctx_pool_refused) <= 8) {
                struct agx_gpu_pool_use u;

                agx_log(&a->os.os, "agx: CreateContext refused: the reserved pool is exhausted (%llu KiB available in %u free extent(s), %lu KiB needed for table pages); a reboot (cold BOOT) empties it (STALL.md)\n",
                        (unsigned long long)(av >> 10), nf, (unsigned long)(AGX_WDDM_POOL_TABLE_MIN >> 10));
                agx_gpu_rctx_pool_use(&a->g, &a->rpool, &u); /* POOLLEAK.md: the top consumers, in bytes per kind (rate-limited with the line above) */
                agx_log(&a->os.os, "agx: pool consumers: used 0x%llx high 0x%llx; render slots %u live %u parked %u other = %llu MiB; device instance %llu MiB; replay arena %llu KiB, own staging %llu KiB; "
                                   "overflow %u block(s) %llu MiB; recycled %llu KiB (POOLLEAK.md)\n",
                        (unsigned long long)a->os.pool_used, (unsigned long long)a->os.pool_high, u.live, u.parked, u.other, (unsigned long long)(u.slot_bytes >> 20), (unsigned long long)(u.dev_bytes >> 20),
                        (unsigned long long)(u.replay_arena >> 10), (unsigned long long)(u.replay_own >> 10), a->os.ovf_blocks, (unsigned long long)(a->os.ovf_bytes >> 20),
                        (unsigned long long)(a->os.pool_recycled >> 10));
            }
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    {
        /* TDRCTX.md: the gate is held by every core call (a render submission inside the core's wait, a destroy, a recovery). Refusing at once returned STATUS_DEVICE_BUSY, which dxgkrnl hands to
         * the UMD as E_FAIL from pfnCreateContextVirtualCb (118: dwm at 7312 ms before the hang and 19921 ms after it, other apps too; churn refused=13 with no log line). Wait like a submission
         * does (bounded, 1 ms steps: the gate has no event); a core call returns within AGX_WDDM_SUBMIT_MS. */
        ULONG tries;

        for (tries = 0; !agx_wddm_gate_enter(a); tries++) {
            LARGE_INTEGER d;

            if (tries > AGX_WDDM_CTX_GATE_MS) {
                if (InterlockedIncrement(&a->ctx_gate_refused) <= 8)
                    agx_log(&a->os.os, "agx: CreateContext refused: the device gate was not free for %lu ms (tdr hold %ld): STATUS_DEVICE_BUSY, the app sees E_FAIL\n", (unsigned long)tries, (long)a->tdr_hold);
                return STATUS_DEVICE_BUSY;
            }
            d.QuadPart = -10000; /* 1 ms */
            (void)KeDelayExecutionThread(KernelMode, FALSE, &d);
        }
        if (tries != 0)
            InterlockedIncrement(&a->ctx_gate_waited);
    }
    need = agx_gpu_rctx_pool_next_heap_bytes(&a->rpool, &pol);
    /* pool-001: with PoolOverflow the heap and the other big buffers of a new slot come from Windows RAM once the pool is down to its table reserve; only the table pages must fit */
    if (need != 0 && need != UINT64_MAX && agx_os_wdm_pool_free(&a->os) < (a->prm.pool_overflow ? AGX_WDDM_POOL_TABLE_MIN : need + AGX_WDDM_SLOT_MARGIN)) {
        agx_wddm_gate_leave(a);
        agx_log(&a->os.os, "agx: CreateContext refused: the next render slot needs %llu MiB of the reserved pool, %llu MiB are left (PoolOverflow %lu)\n",
                (unsigned long long)((a->prm.pool_overflow ? AGX_WDDM_POOL_TABLE_MIN : need + AGX_WDDM_SLOT_MARGIN) >> 20), (unsigned long long)(agx_os_wdm_pool_free(&a->os) >> 20), a->prm.pool_overflow);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (a->prm.pool_overflow)
        agx_os_wdm_set_overflow(&a->os, 1, AGX_WDDM_POOL_TABLE_RESERVE);
    st = agx_gpu_rctx_pool_acquire(&a->g, &a->rpool, NULL, AGX_WDDM_SUBMIT_MS, &pol, &rc, &res);
    agx_os_wdm_set_overflow(&a->os, 0, 0);
    agx_wddm_gate_leave(a);
    agx_log_hot(&a->os.os, "agx: CreateContext: status %d (ctx step %d, alloc %d, channels %d), live contexts %u, pool %llu MiB free, overflow %u block(s) %llu MiB, recycled %llu KiB\n", (int)st, (int)res.ctx_st,
            (int)res.alloc_st, (int)res.chan_st, (unsigned)agx_gpu_rctx_pool_live(&a->rpool), (unsigned long long)(agx_os_wdm_pool_free(&a->os) >> 20), a->os.ovf_blocks,
            (unsigned long long)(a->os.ovf_bytes >> 20), (unsigned long long)(a->os.pool_recycled >> 10));
    if (st != AGX_OK)
        return agx_wddm_ctx_status(st);
    KeAcquireSpinLock(&a->ctx_lock, &irql);
    if (p != NULL && p->rc != NULL) { /* two contexts of the process raced: the other one's slot wins, this one goes back */
        c->rc = p->rc;
        p->nctx++;
        c->counted = 1;
        KeReleaseSpinLock(&a->ctx_lock, irql);
        agx_wddm_slot_release(a, rc, NULL);
        return STATUS_SUCCESS;
    }
    c->rc = rc;
    c->counted = 1;
    if (p != NULL) {
        p->rc = rc;
        p->nctx = 1;
    }
    KeReleaseSpinLock(&a->ctx_lock, irql);
    return STATUS_SUCCESS;
}

static const char *agx_wddm_ctx_img(const AGX_PROCESS *p)
{
    return (p != NULL && p->img[0] != 0) ? p->img : ((p != NULL && p->system) ? "(system)" : "(unknown)");
}

/* a refused CreateContext (a failure the shell would retry) is counted under the process's name */
static void agx_wddm_churn_refused(AGX_ADAPTER *a, const AGX_DEVICE *d)
{
    KIRQL irql;

    KeAcquireSpinLock(&a->ctx_lock, &irql);
    agx_churn_refuse(&a->churn, agx_wddm_ctx_img(d->proc));
    KeReleaseSpinLock(&a->ctx_lock, irql);
}

/* the context exists: count it, and in a storm (AGX_CHURN_STORM creates in the last second) say so with the table, at most every AGX_CHURN_STORM_EVERY_MS */
static void agx_wddm_churn_created(AGX_ADAPTER *a, AGX_CONTEXT *c)
{
    KIRQL irql;
    uint64_t now = agx_wddm_now_ms();
    _Bool storm;
    char buf[1400];
    struct agx_dsink s;

    c->t_create_ms = now;
    c->churn = 1;
    KeAcquireSpinLock(&a->ctx_lock, &irql);
    agx_churn_create(&a->churn, agx_wddm_ctx_img(c->proc), now);
    storm = agx_churn_storm_due(&a->churn, now);
    if (storm) {
        agx_dsink_init(&s, buf, sizeof buf);
        agx_churn_report(&a->churn, &s, now);
    }
    KeReleaseSpinLock(&a->ctx_lock, irql);
    if (storm) {
        const char *p;

        agx_log(&a->os.os, "agxkmd: CONTEXT STORM: at least %u render contexts created in the last second (an app that makes and destroys its device in a loop; the table says who, how long a context lives and whether it ever submitted)\n", AGX_CHURN_STORM);
        for (p = buf; *p != 0;) {
            char line[200];
            size_t k = 0;

            while (*p != 0 && *p != '\n') {
                if (k < sizeof line - 1)
                    line[k++] = *p;
                p++;
            }
            if (*p == '\n')
                p++;
            line[k] = 0;
            agx_log(&a->os.os, "agxkmd: %s\n", line); /* 090: the prefix the P-LOG tail keeps */
        }
    }
}

static void agx_wddm_compl_probe(AGX_ADAPTER *a, AGX_CONTEXT *c);
static NTSTATUS AgxDdiCreateContext(IN_CONST_HANDLE hDevice, INOUT_PDXGKARG_CREATECONTEXT pCreateContext)
{
    AGX_DEVICE *d = (AGX_DEVICE *)hDevice;
    AGX_ADAPTER *a = d->a;
    AGX_CONTEXT *c;
    /* KFIX.md: dxgkrnl takes a kernel DMA buffer for every Blt Present (DXGCONTEXT::Present -> AcquireDmaBuffer) from the context's pool. For a GPU-VA context VidMm builds that pool lazily, and
     * dxgmms2 28000 AddDmaBufferToPool (rva bf5e8) can only give a VA pool's buffer a VIDMM_ALLOC from DmaBufferSegmentSet, which VidMmInitDmaPool (rva 7e640, WdLog 0x83b / 0x842) accepts only
     * as aperture segments: we have none, so set 0 leaves +0x38 NULL and 0xbfd34 faults (0x3B). A non-VA context gets its privileged pool from contiguous memory at create (the CDD path of 052),
     * so the UMD presents Blts on a context of its own made with pfnCreateContextCb. It runs no GPU work: no render instance, no slot, the GDI context's ContextInfo. */
    const _Bool present_ctx = agx_wddm_gpummu_flag(a) && !pCreateContext->Flags.SystemContext && !pCreateContext->Flags.GdiContext && !pCreateContext->Flags.VirtualAddressing; /* MemModel 0: every context is physical, none is this */

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    if (pCreateContext->Flags.GdiContext && pCreateContext->Flags.VirtualAddressing) {
        /* DISPLAY.md 8 (052): the CDD (GDI) context of a GPU-VA node gets a privileged DMA pool (DXGCONTEXT::EnsurePriviledgedDmaPool). dxgmms2's AddDmaBufferToPool (rva bf5e8) takes a VA pool's
         * buffer from DmaBufferSegmentSet, and VidMmInitDmaPool (rva 7e640, lines 0x83b / 0x842) accepts only aperture segments there; we have none, so with set 0 it maps a NULL allocation and
         * faults (050: 0x3B at AddDmaBufferToPool+0x74c). DriverEntry sets GraphicsDrivers\DisableGdiContextGpuVa so this context is not GPU-VA; if that did not take, refuse it by name. */
        agx_crumb("CreateContext refused: GDI context with VirtualAddressing (flags 0x%x)", (unsigned)pCreateContext->Flags.Value);
        agx_log(&a->os.os, "agxkmd: CreateContext refused: a GPU-VA GDI (CDD) context needs an aperture DMA segment, which this adapter has none of; GraphicsDrivers\\DisableGdiContextGpuVa did not take (flags 0x%x)\n",
                (unsigned)pCreateContext->Flags.Value);
        return STATUS_NOT_SUPPORTED;
    }
    c = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*c), AGX_WDDM_POOL_TAG);
    if (c == NULL)
        return STATUS_NO_MEMORY;
    c->gpuva = pCreateContext->Flags.VirtualAddressing != 0;
    if (pCreateContext->NodeOrdinal == AGX_AVD_NODE && a->avd != NULL) {
        /* AVD-WDDM.md B1: a node-1 (video decode) context, system or user: no render slot (the pool has 31), its own queue in agx_wavd.c */
        NTSTATUS ast = agx_wavd_ctx_create(a->avd, pCreateContext, (d != NULL && d->proc != NULL && !d->proc->system) ? &d->proc->avd : NULL,
                                           (d != NULL && d->proc != NULL && !d->proc->system) ? &d->proc->vm : NULL); /* B1 part 2: builds the process's mirror */

        if (!NT_SUCCESS(ast)) {
            ExFreePoolWithTag(c, AGX_WDDM_POOL_TAG);
            return ast;
        }
        c->a = a;
        c->dev = d;
        c->proc = d->proc;
        c->rc = NULL;
        c->kind = AGX_CTXK_AVD;
        pCreateContext->hContext = c;
        agx_wddm_ctx_link(a, c);
        return STATUS_SUCCESS;
    }
    if (a->stub_start) {
        /* StartMode 0: the GPU was not started, so there is no render-context slot to take. dxgkrnl creates a device + context of its own right after a successful start and a failing CreateContext
         * there ends in Code 43 (M1 hang hunt, WinPE crumbs: CreateDevice, CreateContext, DestroyDevice, StopDevice, no DestroyContext). The stub context owns nothing. */
        c->a = a;
        c->dev = d;
        c->rc = NULL;
        c->stub = 1;
        c->kind = AGX_CTXK_STUB;
        agx_crumb_hot("CreateContext: stub context");
        goto fill;
    }
    if (a->gpu_lost && !pCreateContext->Flags.SystemContext && !pCreateContext->Flags.GdiContext) { /* ICACHE.md: the app gets DXGI_ERROR_DEVICE_REMOVED; dxgkrnl's own (system) context is still made so the adapter stays up */
        ExFreePoolWithTag(c, AGX_WDDM_POOL_TAG);
        agx_log(&a->os.os, "agxkmd: CreateContext refused: the GPU is LOST (a recovery failed); restart the device or reboot\n");
        return STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE;
    }
    c->a = a;
    c->dev = d;
    c->proc = d->proc;
    agx_log_hot(&a->os.os, "agxkmd: CreateContext: node %u engine affinity %u flags 0x%lx (system %u gdi %u va %u) priv %u, process %p\n", pCreateContext->NodeOrdinal, pCreateContext->EngineAffinity,
            (unsigned long)pCreateContext->Flags.Value, pCreateContext->Flags.SystemContext, pCreateContext->Flags.GdiContext, pCreateContext->Flags.VirtualAddressing, pCreateContext->PrivateDriverDataSize, d->proc);
    c->usc_exec_base = AGX_UMD_USC_EXEC_BASE;
    if (!present_ctx && !pCreateContext->Flags.SystemContext && !pCreateContext->Flags.GdiContext && pCreateContext->PrivateDriverDataSize != 0) { /* M2: the UMD's agx_ctx_priv is checked; a context without private data keeps the layout's base (logged) */
        struct agx_m2_ctx cp;
        enum agx_m2_priv_why why;

        if (agx_m2_ctx_priv_check(pCreateContext->pPrivateDriverData, pCreateContext->PrivateDriverDataSize, &cp, &why) != AGX_OK) {
            agx_log(&a->os.os, "agxkmd: CreateContext refused: agx_ctx_priv (%u bytes): %s\n", pCreateContext->PrivateDriverDataSize, agx_m2_priv_why_str(why));
            agx_wddm_churn_refused(a, d);
            ExFreePoolWithTag(c, AGX_WDDM_POOL_TAG);
            return STATUS_INVALID_PARAMETER;
        }
        c->usc_exec_base = cp.usc_exec_base;
        c->compl_va = cp.compl_va;
        agx_wddm_compl_probe(a, c); /* D3D11-PATH D.15: where its word will go, said once per context (sampled): va -> pa and the UMD's cookie read back */
    } else if (!present_ctx && !pCreateContext->Flags.SystemContext && !pCreateContext->Flags.GdiContext) {
        agx_log_hot(&a->os.os, "agxkmd: CreateContext: no private data, the layout's shader window base is assumed\n");
    }
    if (pCreateContext->Flags.GdiContext && !pCreateContext->Flags.SystemContext) {
        /* DISPLAY.md 8 (052): the CDD context runs no GPU work in 2A (Present blts by the CPU, AgxDdiSubmitCommand completes its buffers at once): no render instance, like the system context */
        c->rc = NULL;
        c->kind = AGX_CTXK_GDI;
        agx_log_hot(&a->os.os, "agx: CreateContext: GDI (CDD) context, no render instance\n");
    } else if (pCreateContext->Flags.SystemContext) {
        /* m1b: the system (paging) context takes NO render instance: with the limit of two it would use half of the budget before the application's first context (MEMORY-MODEL.md section 5 item 5) */
        c->rc = NULL;
        c->kind = AGX_CTXK_SYSTEM;
        agx_log_hot(&a->os.os, "agx: CreateContext: system context, no render instance\n");
    } else if (present_ctx) {
        c->rc = NULL;
        c->kind = AGX_CTXK_PRESENT;
        agx_log_hot(&a->os.os, "agx: CreateContext: non-VA application (blt-present) context, no render instance\n");
    } else {
        NTSTATUS sst = agx_wddm_ctx_slot(a, c);

        if (sst != STATUS_SUCCESS) {
            agx_wddm_churn_refused(a, d);
            ExFreePoolWithTag(c, AGX_WDDM_POOL_TAG);
            return sst;
        }
        if (c->proc != NULL && !c->proc->system && c->proc->bound_ctx == 0) { /* the process's translation target becomes this context's tables (core user context id = rc->ctx) */
            c->proc->xl.uat = &a->g.uctx[c->rc->ctx - 1].uat;
            c->proc->bound_ctx = c->rc->ctx;
            if (c->proc->vm.n != 0) { /* M2: mappings made before the first context (the UMD's device-level allocations) go into the context's tables now */
                struct agx_gpuva_res gres = {0};
                agx_status rst;

                agx_wddm_mm_lock(a);
                rst = agx_vmap_replay(&c->proc->vm, c->proc->xl.uat, c->proc->xl.cls, &gres);
                agx_wddm_mm_unlock(a);
                agx_log_hot(&a->os.os, "agxkmd: process %p: %u recorded extent(s) replayed into the context's tables: status %d (gpuva why %d)\n", c->proc, c->proc->vm.n, (int)rst, (int)gres.why);
            }
            InterlockedIncrement(&a->hl.bind); /* 090 */
            agx_log_hot(&a->os.os, "agxkmd: process %p bound to user context %u%s\n", c->proc, c->rc->ctx, c->proc->priv_ok ? " (mappings made in its private tables before this are not carried over)" : "");
        }
    }
fill:
    pCreateContext->hContext = c;
    pCreateContext->ContextInfo.DmaBufferSize = AGX_WDDM_DMA_BUFFER_BYTES;
    pCreateContext->ContextInfo.DmaBufferSegmentSet = 0;
    pCreateContext->ContextInfo.DmaBufferPrivateDataSize = AGX_SUBMIT_PRIV_MAX; /* INTEGRATION.md 029: eight passes + a full range table */ /* AGX UNRESOLVED(umd-private-data-size): the UMD's blob rides in the private data */
    pCreateContext->ContextInfo.AllocationListSize = 0;
    pCreateContext->ContextInfo.PatchLocationListSize = 0;
    pCreateContext->ContextInfo.Caps.NoPatchingRequired = 1;
    pCreateContext->ContextInfo.Caps.DriverManagesResidency = 0;
    pCreateContext->ContextInfo.PagingCompanionNodeId = 0;
    if (a->prm.ctx_mode & 1u)
        pCreateContext->ContextInfo.DmaBufferPrivateDataSize = 0;
    if (a->prm.ctx_mode & 2u) {
        pCreateContext->ContextInfo.AllocationListSize = 0x1000;
        pCreateContext->ContextInfo.PatchLocationListSize = 0x1000;
        pCreateContext->ContextInfo.Caps.NoPatchingRequired = 0;
    }
    if (a->prm.ctx_mode & 4u)
        pCreateContext->ContextInfo.DmaBufferSegmentSet = 1;
    if (pCreateContext->Flags.GdiContext || (present_ctx && !c->stub)) {
        /* KFIX.md: the blt-present context takes the same answer (set 0 = the contiguous privileged pool; nonzero lists, else DXGCONTEXT::Initialize WdLog 0x4ed / 0x4ee).
         * DISPLAY.md 8 (052): a GDI context is not GPU-VA here (refused above otherwise): its DMA buffers come from the privileged pool in contiguous system memory (set 0, the only valid set
         * without an aperture segment), and dxgkrnl's DXGCONTEXT::Initialize forces the allocation list of a CDD context to 256 (WdLog 0x4a6) and flags a zero patch list for a non-VA context
         * (0x4ee): both are given as d3dkmddi.h's DXGK_ALLOCATION_LIST_SIZE_GDICONTEXT. NoPatchingRequired stays: the 2A Present writes nothing into the DMA buffer. */
        pCreateContext->ContextInfo.DmaBufferSegmentSet = 0;
        pCreateContext->ContextInfo.AllocationListSize = DXGK_ALLOCATION_LIST_SIZE_GDICONTEXT;
        pCreateContext->ContextInfo.PatchLocationListSize = DXGK_ALLOCATION_LIST_SIZE_GDICONTEXT;
    }
    agx_wddm_ctx_link(a, c);
    agx_wddm_churn_created(a, c);
    agx_crumb_hot("ctxinfo flags 0x%x mode %lu dma %u seg %u priv %u alloc %u patch %u", (unsigned)pCreateContext->Flags.Value, a->prm.ctx_mode, pCreateContext->ContextInfo.DmaBufferSize, pCreateContext->ContextInfo.DmaBufferSegmentSet, pCreateContext->ContextInfo.DmaBufferPrivateDataSize,
             pCreateContext->ContextInfo.AllocationListSize, pCreateContext->ContextInfo.PatchLocationListSize);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDdiDestroyContext(IN_CONST_HANDLE hContext)
{
    AGX_CONTEXT *c = (AGX_CONTEXT *)hContext;
    AGX_ADAPTER *a = c->a;
    KIRQL irql;
    AGX_PROCESS *p;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    KeAcquireSpinLock(&a->ctx_lock, &irql);
    p = c->proc;
    if (c->churn) {
        const uint64_t now = agx_wddm_now_ms();

        agx_churn_destroy(&a->churn, agx_wddm_ctx_img(p), now >= c->t_create_ms ? now - c->t_create_ms : 0, c->submits);
    }
    KeReleaseSpinLock(&a->ctx_lock, irql);
    agx_wddm_ctx_unlink(a, c);
    agx_wddm_ctx_drop(a, c, p); /* a stub / system context holds nothing (not counted); a device or process destroyed first already dropped it */
    ExFreePoolWithTag(c, AGX_WDDM_POOL_TAG);
    return STATUS_SUCCESS; /* the DDI does not fail a destroy; a slot that could not be released is retried (DYING) or, when the park fails, lost, see agx_gpu_rctx_pool_release */
}

/* m1b allocations (MemModel 1 / 2): every allocation is 64 KB aligned and sized, lives in segment 1 (SupportedWriteSegmentSet = SupportedReadSegmentSet = {1}, PreferredSegment 1, no eviction set) and is CpuVisible.
 * The UMD's private data format is not defined yet (no agxumd registration): a private block of at least 8 bytes is read as the byte size in its first 8 bytes (UINT64), anything else gets one 64 KB page and the log says so.
 * Every request is logged (size, alignment as received, flags, private-data size) for the first 64 of them. Under MemModel 0 the DDI stays NOT_IMPLEMENTED after the log line. */
/* PERF.md section 8: the kept target invalidates (defined with the cache hook below) */
static BOOLEAN agx_wddm_defer_add(AGX_ADAPTER *a, const struct agx_vmap_ext *e);
static unsigned agx_wddm_defer_settle(AGX_ADAPTER *a);
static unsigned agx_wddm_owed_settle(AGX_ADAPTER *a, uint64_t pa, uint64_t bytes); /* NP-S1 */
static unsigned agx_wddm_defer_settle_range(AGX_ADAPTER *a, BOOLEAN have, uint64_t pa, uint64_t bytes); /* NP-S1 */

static NTSTATUS AgxDdiCreateAllocation(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_CREATEALLOCATION pCreateAllocation)
{
    agx_crumb_hot("DDI CreateAllocation");
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;
    const _Bool log = InterlockedIncrement(&a->alloc_logged) <= 64;

    if (log)
        agx_log(&a->os.os, "agxkmd: CreateAllocation: n %u priv %u flags 0x%lx resource %p\n", pCreateAllocation->NumAllocations, pCreateAllocation->PrivateDriverDataSize, (unsigned long)pCreateAllocation->Flags.Value,
                pCreateAllocation->hResource);
    if (!a->mm.gpummu) {
        if (log)
            for (UINT i = 0; i < pCreateAllocation->NumAllocations; i++)
                agx_log(&a->os.os, "agxkmd: CreateAllocation[%u]: priv %u align-union 0x%x\n", i, pCreateAllocation->pAllocationInfo[i].PrivateDriverDataSize, (unsigned)pCreateAllocation->pAllocationInfo[i].Alignment);
        return STATUS_NOT_IMPLEMENTED;
    }
    if (a->seg_bytes == 0)
        return STATUS_INSUFFICIENT_RESOURCES; /* segment 1 has no backing */
    for (UINT i = 0; i < pCreateAllocation->NumAllocations; i++) {
        DXGK_ALLOCATIONINFO *ai = &pCreateAllocation->pAllocationInfo[i];
        UINT64 size = AGX_MM_PAGE64;
        UINT kind = 0;
        AGX_ALLOC *al;

        struct agx_m2_alloc ad = {0};

        if (ai->PrivateDriverDataSize != 0 || ai->pPrivateDriverData != NULL) { /* M2: the UMD's agx_alloc_priv (win/gpu/agxumd/agx_submit_abi.h): checked in full; an allocation with NO private data (dxgkrnl's own) gets one 64 KB page */
            enum agx_m2_priv_why why;

            if (agx_m2_alloc_priv_check(ai->pPrivateDriverData, ai->PrivateDriverDataSize, &ad, &why) != AGX_OK) {
                agx_log(&a->os.os, "agxkmd: CreateAllocation[%u] refused: agx_alloc_priv (%u bytes): %s\n", i, ai->PrivateDriverDataSize, agx_m2_priv_why_str(why));
                for (UINT j = 0; j < i; j++) {
                    ExFreePoolWithTag(pCreateAllocation->pAllocationInfo[j].hAllocation, AGX_WDDM_POOL_TAG);
                    pCreateAllocation->pAllocationInfo[j].hAllocation = NULL;
                }
                return STATUS_INVALID_PARAMETER;
            }
            size = ad.size_bytes;
            kind = 1;
        }
        size = (size + AGX_MM_PAGE64 - 1) & ~(UINT64)(AGX_MM_PAGE64 - 1);
        if (size == 0)
            size = AGX_MM_PAGE64;
        if (log)
            agx_log(&a->os.os, "agxkmd: CreateAllocation[%u]: priv %u (%s), align-union in 0x%x, size 0x%llx, hint bank %d\n", i, ai->PrivateDriverDataSize, kind ? "size from private data" : "size defaulted to 64 KB",
                    (unsigned)ai->Alignment, (unsigned long long)size, (int)ai->HintedBank.Value);
        if (size > a->seg_bytes) {
            agx_log(&a->os.os, "agxkmd: CreateAllocation[%u]: 0x%llx bytes do not fit segment 1 (0x%llx): refused\n", i, (unsigned long long)size, (unsigned long long)a->seg_bytes);
            for (UINT j = 0; j < i; j++) {
                ExFreePoolWithTag(pCreateAllocation->pAllocationInfo[j].hAllocation, AGX_WDDM_POOL_TAG);
                pCreateAllocation->pAllocationInfo[j].hAllocation = NULL;
            }
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        al = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*al), AGX_WDDM_POOL_TAG);
        if (al == NULL) {
            for (UINT j = 0; j < i; j++) {
                ExFreePoolWithTag(pCreateAllocation->pAllocationInfo[j].hAllocation, AGX_WDDM_POOL_TAG);
                pCreateAllocation->pAllocationInfo[j].hAllocation = NULL;
            }
            return STATUS_NO_MEMORY;
        }
        al->size = size;
        al->kind = kind;
        al->d = ad;
        ai->hAllocation = al;
        if (a->disp.on && agx_wddm_disp_alloc(al))
            agx_log(&a->os.os, "agxkmd: CreateAllocation[%u]: %p %ux%u fmt %u layout %u pitch %u aflags 0x%x (%s%s) size 0x%llx resource %p (display-relevant, DISPLAY.md 19)\n", i, (void *)al, ad.width, ad.height,
                    ad.format, ad.layout, ad.pitch_bytes, (unsigned)ad.flags, (ad.flags & AGX_ALLOC_FLAG_PRIMARY) ? "PRIMARY" : "not primary", (ad.flags & AGX_ALLOC_FLAG_GPU_ONLY) ? ", GPU-only" : "",
                    (unsigned long long)size, pCreateAllocation->hResource);
        ai->Alignment = AGX_MM_PAGE64; /* the union also holds MinimumPageSize / RecommendedPageSize (no Learn text: [unk]); the log above shows what dxgkrnl put there */
        ai->Size = (SIZE_T)size;
        ai->PitchAlignedSize = 0;
        ai->PreferredSegment.Value = 0;
        ai->PreferredSegment.SegmentId0 = AGX_MM_SEG_ID;
        ai->SupportedReadSegmentSet = AGX_MM_SEG_SET;
        ai->SupportedWriteSegmentSet = AGX_MM_SEG_SET;
        ai->EvictionSegmentSet = 0;
        ai->PhysicalAdapterIndex = 0;
        ai->FlagsWddm2.CpuVisible = 1;
        al->gpu_only = 0;
        al->prefill_state = 0;
        if (kind == 1 && (ad.flags & AGX_ALLOC_FLAG_GPU_ONLY) != 0) {
            /* swap2 (PRESENT-PATH "Swapchain back buffer"), D3D11-PATH D.9: the UMD's retry for an allocation VidMm refused as CpuVisible (a shared one: dxgmms2
             * VidMmVerifySupportedSegmentSetAndAdjustFlags line 0x33bb refuses shared + CpuVisible outside aperture / ReservedSysMem segments): a flip-model back buffer, a D3D11On12
             * SHARED_NTHANDLE texture, DWM's surfaces. CpuVisible 0 passes that rule; the UMD never locks it. The tag-plane pre-fill the UMD cannot write is done at the first residency
             * (ExplicitResidencyNotification -> NOTIFY_RESIDENCY with the segment offset). Always honoured since D.9 (agx_m2_alloc_answer): with SharedGpuOnly 0 every shared texture failed (079d). */
            struct agx_m2_alloc_ans ans;

            agx_m2_alloc_answer(&ad, &ans);
            ai->FlagsWddm2.CpuVisible = ans.cpu_visible ? 1 : 0;
            ai->FlagsWddm2.ExplicitResidencyNotification = ans.explicit_residency ? 1 : 0;
            al->gpu_only = ans.gpu_only;
            al->prefill_state = ans.prefill_pending ? 1 : 0;
            agx_log_hot(&a->os.os, "agxkmd: CreateAllocation[%u]: GPU-only request (%ux%u fmt %u layout %u size 0x%llx prefill 0x%llx): %s\n", i, ad.width, ad.height, ad.format, ad.layout,
                    (unsigned long long)size, (unsigned long long)ad.prefill, al->prefill_state ? "CpuVisible 0, pre-fill at first residency" : "CpuVisible 0");
        }
        ai->AllocationPriority = 0;
        agx_crumb_hot("CreateAllocation answer[%u]: size 0x%llx align 0x%llx pitchsize 0x%llx preferred seg 0x%x read set 0x%x write set 0x%x evict 0x%x flags 0x%x (cpuvisible %u) priority %u phys %u hAlloc %p", (unsigned)i,
                  (unsigned long long)ai->Size, (unsigned long long)ai->Alignment, (unsigned long long)ai->PitchAlignedSize, (unsigned)ai->PreferredSegment.Value, (unsigned)ai->SupportedReadSegmentSet,
                  (unsigned)ai->SupportedWriteSegmentSet, (unsigned)ai->EvictionSegmentSet, (unsigned)ai->FlagsWddm2.Value, (unsigned)ai->FlagsWddm2.CpuVisible, (unsigned)ai->AllocationPriority,
                  (unsigned)ai->PhysicalAdapterIndex, ai->hAllocation);
    }
    for (UINT i = 0; i < pCreateAllocation->NumAllocations; i++) { /* only a whole successful request counts (the failure paths above free what they made) */
        InterlockedAdd64(&a->alloc_live_bytes, (LONG64)((AGX_ALLOC *)pCreateAllocation->pAllocationInfo[i].hAllocation)->size);
        InterlockedIncrement(&a->alloc_live_n);
    }
    return STATUS_SUCCESS;
}

/* MPO3.md (149: the 0x3B came from a DestroyAllocation that disabled MPO planes): DisplayMode 3 only, which process destroys what. The first AGX_WDDM_DESTROY_CRUMBS calls of the start,
 * then every 256th; at most 4 allocations per call. PASSIVE_LEVEL (dxgkrnl's DestroyAllocation). The process is named by its id (PsGetProcessId, documented); the image name export is not linked on build-vm. */
#define AGX_WDDM_DESTROY_CRUMBS 64
static LONG g_destroy_ck;
static void agx_wddm_destroy_crumb(AGX_ADAPTER *a, const DXGKARG_DESTROYALLOCATION *d)
{
    LONG n;

    if (a->prm.display_mode != 3 || !a->disp.on)
        return;
    n = InterlockedIncrement(&g_destroy_ck);
    if (n > AGX_WDDM_DESTROY_CRUMBS && (n & 255) != 0)
        return;
    agx_crumb("DDI DestroyAllocation #%ld: process %lu, %u allocation(s), resource %p, flags 0x%x (DestroyResource %u), irql %u", (long)n,
              (unsigned long)(ULONG_PTR)PsGetProcessId(PsGetCurrentProcess()), d->NumAllocations, (void *)d->hResource, (unsigned)d->Flags.Value,
              (unsigned)d->Flags.DestroyResource, (unsigned)KeGetCurrentIrql());
    for (UINT i = 0; i < d->NumAllocations && i < 4; i++) {
        const AGX_ALLOC *al = (const AGX_ALLOC *)d->pAllocationList[i];

        if (al == NULL)
            continue;
        agx_crumb("DDI DestroyAllocation #%ld [%u]: %p size 0x%llx kind %u %ux%u fmt %u layout %u aflags 0x%x%s", (long)n, i, (const void *)al, (unsigned long long)al->size, al->kind,
                  al->d.width, al->d.height, al->d.format, al->d.layout, (unsigned)al->d.flags, agx_wddm_disp_alloc(al) ? " (display-relevant)" : "");
    }
}

static NTSTATUS AgxDdiDestroyAllocation(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_DESTROYALLOCATION pDestroyAllocation)
{
    agx_crumb_hot("DDI DestroyAllocation");
    agx_crumb_wdline("DestroyAllocation"); /* 009: the dxgmms2 / dxgkrnl line of the check that failed the create (rollback runs right after the failing log) */
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;

    agx_wddm_defer_settle(a); /* PERF.md section 8: the kept invalidates run while their memory is still the allocation's */
    agx_wddm_destroy_crumb(a, pDestroyAllocation);

    if (a->mm.gpummu)
        for (UINT i = 0; i < pDestroyAllocation->NumAllocations; i++)
            if (pDestroyAllocation->pAllocationList[i] != NULL) {
                const AGX_ALLOC *dal = (const AGX_ALLOC *)pDestroyAllocation->pAllocationList[i];

                if (a->disp.on && agx_wddm_disp_alloc(dal))
                    agx_log(&a->os.os, "agxkmd: DestroyAllocation: %p %ux%u fmt %u layout %u aflags 0x%x size 0x%llx (display-relevant) irql %u\n", (const void *)dal, dal->d.width, dal->d.height,
                            dal->d.format, dal->d.layout, (unsigned)dal->d.flags, (unsigned long long)dal->size, (unsigned)KeGetCurrentIrql()); /* 140c: before the guard (the alloc is alive) */
                if (a->disp.on)
                    (void)agx_wdisp_scan_guard_destroy(&a->disp, (HANDLE)dal, "DestroyAllocation"); /* DISPLAY.md 19 (132) + 140c: never free what the panel scans or the flip path holds */
                if (((const AGX_ALLOC *)pDestroyAllocation->pAllocationList[i])->gpu_only) {
                    (void)agx_wddm_owed_settle(a, 0, 0); /* NP-S1: a CpuVisible 0 allocation goes: every owed invalidate runs while its memory is still the allocation's (the memory can be handed on after this) */
                    agx_log_hot(&a->os.os, "agxkmd: DestroyAllocation: GPU-only allocation %p, pre-fill state %ld (0 none, 1 never resident, 2 written, 3 refused)\n", (const void *)pDestroyAllocation->pAllocationList[i],
                            (long)((const AGX_ALLOC *)pDestroyAllocation->pAllocationList[i])->prefill_state);
                }
                InterlockedAdd64(&a->alloc_live_bytes, -(LONG64)((const AGX_ALLOC *)pDestroyAllocation->pAllocationList[i])->size);
                InterlockedDecrement(&a->alloc_live_n);
                ExFreePoolWithTag((PVOID)pDestroyAllocation->pAllocationList[i], AGX_WDDM_POOL_TAG);
            }
    return a->mm.gpummu ? STATUS_SUCCESS : STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS AgxDdiDescribeAllocation(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_DESCRIBEALLOCATION pDescribeAllocation)
{
    agx_crumb("DDI DescribeAllocation hAlloc %p", (const void *)pDescribeAllocation->hAllocation);
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;
    const AGX_ALLOC *al = (const AGX_ALLOC *)pDescribeAllocation->hAllocation;

    if (!a->mm.gpummu || al == NULL)
        return STATUS_NOT_IMPLEMENTED;
    /* a linear buffer has no width / height / format: the size in bytes as the width, one row, no format (nothing of the render-only adapter is scanned out) */
    if (al->kind == 1 && al->d.kind == AGX_ALLOC_KIND_TARGET) { /* M2: a texture says what it is */
        struct agx_disp_describe o;

        /* the research notes Q3 (140): the committed source mode's refresh (DXGDEVICE::SetDisplayMode line 0x1bf7 refuses Denominator 0), single-sampled, attribute 0 as the mode's (line 0x1be2);
         * Rotation stays as dxgkrnl passed it (line 0x1bd6 accepts it untouched). The source mode is fixed (the POST geometry at tim.hz), so the commit's mode is d->tim. */
        agx_disp_describe_target(&o, &al->d, a->disp.on, a->disp.tim.hz);
        if (a->disp.on && (al->d.width != a->disp.mode.width || al->d.height != a->disp.mode.height)) {
            const uint32_t xhz = agx_wext_mode_hz(&a->disp, al->d.width, al->d.height);

            if (xhz != 0)
                o.rr_num = xhz; /* W3: an external source's surface is that display's mode (its own refresh), not the internal panel's 120 Hz */
        }
        pDescribeAllocation->Width = o.width;
        pDescribeAllocation->Height = o.height;
        pDescribeAllocation->Format = (D3DDDIFORMAT)o.fmt;
        pDescribeAllocation->MultisampleMethod.NumSamples = o.ms_count;
        pDescribeAllocation->MultisampleMethod.NumQualityLevels = o.ms_quality;
        pDescribeAllocation->RefreshRate.Numerator = o.rr_num;
        pDescribeAllocation->RefreshRate.Denominator = o.rr_den;
        pDescribeAllocation->PrivateDriverFormatAttribute = o.pdfa;
        if (a->disp.on && !(InterlockedOr((LONG volatile *)&al->desc_logged, pDescribeAllocation->Flags.CheckDisplayMode ? 2 : 1) & (pDescribeAllocation->Flags.CheckDisplayMode ? 2 : 1)))
            agx_log(&a->os.os, "agxkmd: DescribeAllocation: %p %ux%u fmt %u (D3DDDIFMT %u) aflags 0x%x refresh %u/%u ms %u/%u pdfa %u rotation %d (as passed) flags 0x%x\n", (const void *)al, o.width,
                    o.height, al->d.format, o.fmt, (unsigned)al->d.flags, o.rr_num, o.rr_den, o.ms_count, o.ms_quality, o.pdfa, (int)pDescribeAllocation->Rotation,
                    (unsigned)pDescribeAllocation->Flags.Value);
        return STATUS_SUCCESS;
    }
    pDescribeAllocation->Width = al->size > 0xffffffffull ? 0xffffffffu : (UINT)al->size;
    pDescribeAllocation->Height = 1;
    pDescribeAllocation->Format = D3DDDIFMT_UNKNOWN;
    pDescribeAllocation->PrivateDriverFormatAttribute = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDdiGetStandardAllocationDriverData(IN_CONST_HANDLE hAdapter,
                                                      INOUT_PDXGKARG_GETSTANDARDALLOCATIONDRIVERDATA pGetStandardAllocationDriverData)
{
    NTSTATUS st;

    agx_crumb("DDI GetStandardAllocationDriverData type %d", (int)pGetStandardAllocationDriverData->StandardAllocationType);
    /* DISPLAY.md 2A: the shared primary, shadow and staging surfaces as linear B G R X targets of segment 1; render-only: NOT_IMPLEMENTED as before */
    st = agx_wdisp_standard_alloc(&((AGX_ADAPTER *)hAdapter)->disp, pGetStandardAllocationDriverData);
    agx_crumb("DDI GetStandardAllocationDriverData -> 0x%08lx", (unsigned long)st);
    return st;
}

/* M2: DxgkDdiOpenAllocation is called for every allocation a device opens, including the creating device's own right after CreateAllocation (Flags.Create) [doc, reading: "Create: this allocation is
 * being created, if not set then allocation is being opened"]. dxgkrnl's hAllocation is its own per-device handle, so what the driver can know is the private data it hands back: the UMD's agx_alloc_priv
 * (checked again, a shared / opened resource comes from another process). The per-device handle is a small copy of the description (AGX_OPEN), freed by CloseAllocation. No private data: an empty
 * description (kind 0). The Pitch / SubresourceOffset outputs are not written (not shared-GDI). [unverified: that dxgkrnl accepts this for a render-only adapter's resource.] */
static NTSTATUS AgxDdiOpenAllocation(IN_CONST_HANDLE hDevice, IN_CONST_PDXGKARG_OPENALLOCATION pOpenAllocation)
{
    AGX_DEVICE *d = (AGX_DEVICE *)hDevice;
    AGX_ADAPTER *a = d != NULL ? d->a : NULL;
    UINT i;

    if (a == NULL || !a->mm.gpummu)
        return STATUS_NOT_IMPLEMENTED; /* MemModel 0: no allocation exists (CreateAllocation answers the same) */
    if (pOpenAllocation->NumAllocations != 0 && pOpenAllocation->pOpenAllocation == NULL)
        return STATUS_INVALID_PARAMETER;
    for (i = 0; i < pOpenAllocation->NumAllocations; i++) {
        DXGK_OPENALLOCATIONINFO *oi = &pOpenAllocation->pOpenAllocation[i];
        AGX_OPEN *o;

        oi->hDeviceSpecificAllocation = NULL;
        o = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*o), AGX_WDDM_POOL_TAG);
        if (o == NULL)
            goto fail_nomem;
        if (oi->PrivateDriverDataSize != 0 || oi->pPrivateDriverData != NULL) {
            enum agx_m2_priv_why why;

            if (agx_m2_alloc_priv_check(oi->pPrivateDriverData, oi->PrivateDriverDataSize, &o->d, &why) != AGX_OK) {
                agx_log(&a->os.os, "agxkmd: OpenAllocation[%u] refused: agx_alloc_priv (%u bytes): %s\n", i, oi->PrivateDriverDataSize, agx_m2_priv_why_str(why));
                ExFreePoolWithTag(o, AGX_WDDM_POOL_TAG);
                for (UINT j = 0; j < i; j++) {
                    ExFreePoolWithTag(pOpenAllocation->pOpenAllocation[j].hDeviceSpecificAllocation, AGX_WDDM_POOL_TAG);
                    pOpenAllocation->pOpenAllocation[j].hDeviceSpecificAllocation = NULL;
                }
                return STATUS_INVALID_PARAMETER;
            }
            o->kind = 1;
            o->size = o->d.size_bytes;
        } else {
            RtlZeroMemory(o, sizeof(*o));
        }
        oi->hDeviceSpecificAllocation = o;
        if (InterlockedIncrement(&a->alloc_logged) <= 64)
            agx_log(&a->os.os, "agxkmd: OpenAllocation[%u]: %s, kind %u size 0x%llx\n", i, pOpenAllocation->Flags.Create ? "create" : "open", o->d.kind, (unsigned long long)o->size);
    }
    return STATUS_SUCCESS; /* SubresourceOffset / Pitch (outputs for shared GDI allocations only) are not written: the argument is const in the header */
fail_nomem:
    for (UINT j = 0; j < i; j++) {
        ExFreePoolWithTag(pOpenAllocation->pOpenAllocation[j].hDeviceSpecificAllocation, AGX_WDDM_POOL_TAG);
        pOpenAllocation->pOpenAllocation[j].hDeviceSpecificAllocation = NULL;
    }
    return STATUS_NO_MEMORY;
}

static NTSTATUS AgxDdiCloseAllocation(IN_CONST_HANDLE hDevice, IN_CONST_PDXGKARG_CLOSEALLOCATION pCloseAllocation)
{
    AGX_DEVICE *d = (AGX_DEVICE *)hDevice;

    if (d == NULL || !d->a->mm.gpummu)
        return STATUS_NOT_IMPLEMENTED;
    for (UINT i = 0; i < pCloseAllocation->NumAllocations; i++)
        if (pCloseAllocation->pOpenHandleList != NULL && pCloseAllocation->pOpenHandleList[i] != NULL)
            ExFreePoolWithTag((PVOID)pCloseAllocation->pOpenHandleList[i], AGX_WDDM_POOL_TAG);
    return STATUS_SUCCESS;
}

/* ---- m1b GpuMmu DDIs: process, root page table, paging buffer ---------------------------------------------------------------------------------- */
/* What is real and what is minimal (MEMORY-MODEL.md "Implementation m1b" has the table): CreateProcess / DestroyProcess (real: the process object, the software table of the system process), GetRootPageTableSize
 * (real numbers of the chosen model), SetRootPageTable (logged, recorded nowhere: the OS tables are a placeholder), BuildPagingBuffer UPDATE_PAGE_TABLE (user process: real, through agx_ptxlat into the UAT; system process:
 * the software table), FLUSH_TLB (os.tlbi_asid for a bound context when TlbiMode 1), VIRTUAL_TRANSFER / VIRTUAL_FILL (real CPU copy / fill through the software table), TRANSFER / FILL in segment 1 (real, CPU), everything
 * else logged and answered with success. The operations are executed by the CPU, so nothing is written to the DMA buffer. Refusals of a translation are logged and counted but the DDI still returns success: failing a
 * paging operation would make VidMm give up before it showed what else it asks. [unverified: that dxgkrnl accepts a paging operation that wrote no command into the DMA buffer.] */
#define AGX_WDDM_PB_CHUNK 64u

static void agx_wddm_mm_lock(AGX_ADAPTER *a)
{
    (void)KeWaitForSingleObject(&a->mm_mutex, Executive, KernelMode, FALSE, NULL);
}

static void agx_wddm_mm_unlock(AGX_ADAPTER *a)
{
    (void)KeReleaseMutex(&a->mm_mutex, FALSE);
}

/* M2: the reservations of agx_m2_reservations() in the new process's GPU address space ([doc] DXGKCB_RESERVEGPUVIRTUALADDRESSRANGE: "At this point the GPU virtual address space for the process is free";
 * BaseAddress and SizeInBytes multiples of the leaf page table coverage, AllowUserModeMapping lets the UMD map into the range). A refusal is logged and does NOT fail the process: the UMD may still be
 * able to map at an explicit BaseAddress, and a failing CreateProcess would hide every later line. [unverified: the leaf coverage of 32 MiB (AGX_M2_LEAF_COVER) is the m1b model's; Alignment is the same value.] */
static void agx_wddm_reserve_ranges(AGX_ADAPTER *a, HANDLE hDxgkProcess)
{
    struct agx_m2_resv rv[AGX_M2_MAX_RESV];
    const unsigned n = agx_m2_reservations(rv);

    for (unsigned i = 0; i < n; i++) {
        DXGKARGCB_RESERVEGPUVIRTUALADDRESSRANGE ra;
        NTSTATUS st;

        RtlZeroMemory(&ra, sizeof ra);
        ra.hDxgkProcess = hDxgkProcess;
        ra.SizeInBytes = rv[i].size;
        ra.Alignment = (UINT)AGX_M2_LEAF_COVER;
        ra.BaseAddress = rv[i].base;
        ra.AllowUserModeMapping = rv[i].user_map ? 1 : 0;
        st = a->dxgk.DxgkCbReserveGpuVirtualAddressRange(a->dxgk.DeviceHandle, &ra);
        agx_log(&a->os.os, "agxkmd: reserve VA 0x%llx +0x%llx (%s, user-map %u): 0x%08lx, start 0x%llx\n", (unsigned long long)rv[i].base, (unsigned long long)rv[i].size, rv[i].name, rv[i].user_map,
                (unsigned long)st, (unsigned long long)ra.StartVirtualAddress);
    }
}

/* the last path component of the wide image name, ASCII only (anything else becomes '?'), into dst; empty for none */
static void agx_wddm_proc_name(char *dst, size_t cap, const WCHAR *name, UINT len)
{
    UINT i, start = 0;
    size_t k = 0;

    if (name == NULL || len == 0) {
        dst[0] = 0;
        return;
    }
    for (i = 0; i < len && name[i] != 0; i++)
        if (name[i] == L'\\' || name[i] == L'/')
            start = i + 1;
    for (i = start; i < len && name[i] != 0 && k + 1 < cap; i++)
        dst[k++] = (name[i] >= 0x20 && name[i] < 0x7f) ? (char)name[i] : '?';
    dst[k] = 0;
}

/* SECNEXT: dxgkrnl gives the KMD no process name (namelen 0 on all 2844 CreateProcess lines of ./scratch/h-artifacts/m2), so the dwm.exe exemption of FAULTREC2 never fired on hardware. The name of the current
 * process comes from SeLocateProcessImageName (documented, PASSIVE_LEVEL). CreateProcess may not run in the process's own context [unk]; CreateDevice does [I]: it fills again (or corrects the name
 * of CreateProcess) at the first device of the process. The System process and an empty answer are never kept. */
NTKERNELAPI NTSTATUS NTAPI SeLocateProcessImageName(_In_ PEPROCESS Process, _Outptr_ PUNICODE_STRING *pImageFileName);

static void agx_wddm_proc_fill_name(AGX_ADAPTER *a, AGX_PROCESS *p, unsigned char src)
{
    PUNICODE_STRING u = NULL;
    char nm[AGX_CHURN_NAME] = {0}; /* all of it is copied into p->img: nothing behind the NUL may be stack garbage */

    if (p == NULL || p->system || p->img_src == 1 || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (src == 2 && p->img_src != 0)
        return;
    if (src == 3 && p->img_src == 3)
        return;
    if (!NT_SUCCESS(SeLocateProcessImageName(PsGetCurrentProcess(), &u)) || u == NULL)
        return;
    if (u->Buffer != NULL)
        agx_wddm_proc_name(nm, sizeof nm, u->Buffer, (UINT)(u->Length / sizeof(WCHAR)));
    else
        nm[0] = 0;
    ExFreePool(u);
    if (!agx_secnext_name_useful(nm)) {
        agx_log_hot(&a->os.os, "agxkmd: SECNEXT: process %p: no usable image name at %s (\"%s\")\n", p, src == 2 ? "CreateProcess" : "CreateDevice", nm);
        return;
    }
    if (p->img[0] != 0 && strcmp(p->img, nm) != 0)
        agx_log(&a->os.os, "agxkmd: SECNEXT: process %p: the name %s from CreateProcess is replaced by %s (CreateDevice's context)\n", p, p->img, nm);
    RtlCopyMemory(p->img, nm, sizeof p->img);
    p->img[sizeof p->img - 1] = 0;
    p->img_src = src;
    agx_log(&a->os.os, "agxkmd: CreateProcess: %p name \"%s\" (from %s)\n", p, p->img, src == 2 ? "image" : "device");
}

static NTSTATUS AgxDdiCreateProcess(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_CREATEPROCESS pArgs)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;
    AGX_PROCESS *p = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*p), AGX_WDDM_POOL_TAG);

    InterlockedIncrement(&a->hl.proc_create); /* 090 */
    agx_crumb_hot("DDI CreateProcess hproc %p flags %lx npasid %u namelen %u", pArgs->hDxgkProcess, (unsigned long)pArgs->Flags.Value, pArgs->NumPasid, pArgs->ProcessNameLength);
    agx_log_hot(&a->os.os, "agxkmd: CreateProcess: hDxgkProcess %p flags 0x%lx (system %u gdi %u) npasid %u namelen %u\n", pArgs->hDxgkProcess, (unsigned long)pArgs->Flags.Value, pArgs->Flags.SystemProcess,
            pArgs->Flags.GdiProcess, pArgs->NumPasid, pArgs->ProcessNameLength);
    if (p == NULL)
        return STATUS_NO_MEMORY;
    p->a = a;
    p->flags = pArgs->Flags.Value;
    p->system = pArgs->Flags.SystemProcess ? 1 : 0;
    p->pid = (ULONG)(ULONG_PTR)PsGetProcessId(PsGetCurrentProcess()); /* NATIVE-PERF S0: the ledger key (CreateProcess runs in the creating process, as fill_name below relies on) */
    agx_wddm_proc_name(p->img, sizeof p->img, pArgs->pProcessName, pArgs->ProcessNameLength);
    p->img_src = p->img[0] != 0 ? 1 : 0;
    agx_wddm_proc_fill_name(a, p, 2); /* SECNEXT: dxgkrnl gave no name */
    agx_xl_init(&p->xl, NULL, a->xseg, a->nxseg, a->prm.pte_pfn ? 1 : 0);
    if (a->g.uat_user_cached) { /* CACHEMAP: the process keeps the class it was created with (a runtime set applies to later processes) */
        (void)agx_xl_set_user_cached(&p->xl, 1);
        /* CACHEMAP-REVIEW: name every process that got the cached class, so an A/B can tell which long-lived processes (explorer, TextInputHost: hazard 79) still hold it after the knob goes back to 0 */
        agx_log(&a->os.os, "agxkmd: CACHEMAP: process %p \"%s\" pid %lu system %u maps its allocations GPU_RW_CACHED (UAT flags 0x300)\n", p, p->img[0] ? p->img : "(no image name)", (unsigned long)p->pid, (unsigned)p->system);
    }
    agx_vmap_init_grow(&p->vm, &a->vmap_al); /* agx-p1: grows past AGX_VMAP_MAX (hundreds of allocations per process) */
    if (!p->system) {
        /* M2: the fixed VA layout (agx_m2.h): record what is mapped (the submit path stages its view from it) and mirror the low alias window into the layout's low VAs */
        p->xl.vm = &p->vm;
        p->xl.alias = 1;
        agx_wddm_reserve_ranges(a, pArgs->hDxgkProcess);
    }
    if (p->system) {
        agx_wddm_mm_lock(a);
        p->swpt_ok = agx_swpt_init(&p->swpt, &a->os.os, AGX_MM_PAGING_VA_BYTES, a->xseg, a->nxseg, a->prm.pte_pfn ? 1 : 0) == AGX_OK;
        a->sys_proc = p;
        agx_wddm_mm_unlock(a);
        agx_log(&a->os.os, "agxkmd: CreateProcess: system process %p, software table %s\n", p, p->swpt_ok ? "ready (1 GiB, 4 KB entries)" : "NOT allocated");
    }
    pArgs->hKmdProcess = p;
    agx_crumb_hot("CreateProcess done: kmd process %p system %u swpt %u", p, p->system, (unsigned)p->swpt_ok);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDdiDestroyProcess(IN_CONST_HANDLE hAdapter, IN_CONST_HANDLE hKmdProcess)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;
    AGX_PROCESS *p = (AGX_PROCESS *)hKmdProcess;

    if (p == NULL)
        return STATUS_SUCCESS;
    agx_wddm_defer_settle(a); /* PERF.md section 8 */
    if (a->g.perf_ledger) /* NATIVE-PERF S0: the process's total lines, its slot is free again */
        agx_wddm_pl_proc_end(a, p);
    agx_wddm_ctx_orphans(a, NULL, p); /* contexts dxgkrnl did not destroy before the process: their slot reference goes, the slot is parked, the tables are unbound */
    agx_wavd_proc_destroy(a->avd, &p->avd); /* AVD-WDDM.md B1 part 2: no node-1 job reads p->vm after this (mm_mutex taken inside) */
    agx_log_hot(&a->os.os, "agxkmd: DestroyProcess: %p system %u, updates %llu (map %llu unmap %llu refused %llu replaced %llu), user context %u; GPU TLB invalidates so far: el1 %ld, el2 %ld, refused %ld (TlbiMode %u in effect)\n", p,
            p->system, (unsigned long long)p->xl.n_upd, (unsigned long long)p->xl.n_map, (unsigned long long)p->xl.n_unmap, (unsigned long long)p->xl.n_refused, (unsigned long long)p->xl.n_replace, p->bound_ctx, (long)a->os.tlbi_n_el1,
            (long)a->os.tlbi_n_el2, (long)a->os.tlbi_n_fail, a->os.tlbi_eff);
    agx_wddm_mm_lock(a);
    if (!p->system && p->bound_ctx != 0) {
        const unsigned left = p->vm.n, bad = agx_xl_release(&p->xl);

        agx_log_hot(&a->os.os, "agxkmd: DestroyProcess: %u extent(s) still mapped in context %u's tables were unmapped (%u failed)\n", left, p->bound_ctx, bad);
        if (left != 0)
            (void)agx_wddm_gpu_tlbi(a, p->bound_ctx, "DestroyProcess");
    }
    if (p->swpt_ok)
        agx_swpt_free(&p->swpt);
    if (a->sys_proc == p)
        a->sys_proc = NULL;
    agx_wddm_mm_unlock(a);
    agx_wddm_mm_lock(a);
    if (p->vm.n_overflow != 0)
        agx_log_hot(&a->os.os, "agxkmd: DestroyProcess: %p: %llu extent add(s) were refused (table full at %u, limit %u)\n", p, (unsigned long long)p->vm.n_overflow, p->vm.cap, (unsigned)AGX_VMAP_LIMIT);
    agx_vmap_fini(&p->vm);
    if (p->priv_ok) { /* pool-002: the process's private tables (made by agx_wddm_proc_uat, never installed in the GPTBAT) are 4 table pages = 64 KiB of the reserved pool per process */
        unsigned freed = 0;

        p->xl.uat = NULL;
        p->priv_ok = 0;
        if (agx_uat_ctx_fini(&p->priv_uat, &freed) == AGX_OK)
            agx_log_hot(&a->os.os, "agxkmd: DestroyProcess: %p: %u private table page(s) given back to the pool\n", p, freed);
    }
    agx_wddm_mm_unlock(a);
    ExFreePoolWithTag(p, AGX_WDDM_POOL_TAG);
    return STATUS_SUCCESS;
}

static SIZE_T AgxDdiGetRootPageTableSize(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_GETROOTPAGETABLESIZE pArgs)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;
    const UINT in = pArgs->NumberOfPte;
    unsigned entries = 0;
    const unsigned bytes = agx_mm_root_size(&a->mm, in, &entries);

    agx_crumb_hot("DDI GetRootPageTableSize in %u phys %u", in, pArgs->PhysicalAdapterIndex);
    pArgs->NumberOfPte = entries;
    agx_crumb_hot("GetRootPageTableSize -> %u bytes, %u entries", bytes, entries);
    agx_log_hot(&a->os.os, "agxkmd: GetRootPageTableSize: NumberOfPte in %u phys %u -> %u entries, %u bytes\n", in, pArgs->PhysicalAdapterIndex, entries, bytes);
    return bytes;
}

static VOID AgxDdiSetRootPageTable(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SETROOTPAGETABLE pArgs)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;

    agx_crumb_hot("DDI SetRootPageTable ctx %p seg %u off %llx n %u", pArgs->hContext, pArgs->Address.SegmentId, (unsigned long long)pArgs->Address.SegmentOffset, pArgs->NumEntries);
    agx_log_hot(&a->os.os, "agxkmd: SetRootPageTable: hContext %p address seg %u off 0x%llx entries %u (recorded nowhere: the OS tables are a placeholder)\n", pArgs->hContext, pArgs->Address.SegmentId,
            (unsigned long long)pArgs->Address.SegmentOffset, pArgs->NumEntries);
}

/* the UAT a user process translates into: the bound context's, else a private set made now */
static _Bool agx_wddm_proc_uat(AGX_ADAPTER *a, AGX_PROCESS *p)
{
    if (p->xl.uat != NULL)
        return 1;
    if (!a->g.ready || a->g.uat.os == NULL)
        return 0; /* StartMode 0: the GPU's tables do not exist */
    if (agx_uat_ctx_init(&p->priv_uat, &a->g.uat, &a->os.os) != AGX_OK)
        return 0;
    p->priv_ok = 1;
    p->xl.uat = &p->priv_uat;
    agx_log_hot(&a->os.os, "agxkmd: process %p: private UAT set made (no context yet; not installed in the TTBAT)\n", p);
    return 1;
}

static void agx_wddm_pb_update(AGX_ADAPTER *a, AGX_PROCESS *p, const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *u)
{
    const DXGK_PTE *src = (u->Flags.Use64KBPages && u->pPageTableEntries64KB != NULL) ? u->pPageTableEntries64KB : u->pPageTableEntries;
    const unsigned long long esz = u->Flags.Use64KBPages ? 0x10000ull : 0x1000ull;
    struct agx_xl_pte tmp[AGX_WDDM_PB_CHUNK];
    unsigned done = 0;

    if (p == NULL || src == NULL || u->NumPageTableEntries == 0)
        return;
    if (!p->system && !agx_wddm_proc_uat(a, p)) {
        if (InterlockedIncrement(&a->pb_refused) <= 16)
            agx_log(&a->os.os, "agxkmd: PB update not applied: the process has no GPU tables (StartMode 0, or agx_uat_ctx_init failed)\n");
        return;
    }
    while (done < u->NumPageTableEntries) {
        const unsigned n = u->Flags.Repeat ? u->NumPageTableEntries : (u->NumPageTableEntries - done < AGX_WDDM_PB_CHUNK ? u->NumPageTableEntries - done : AGX_WDDM_PB_CHUNK);
        const unsigned conv = u->Flags.Repeat ? 1 : n;
        struct agx_xl_upd xu;
        struct agx_xl_res res = {0};
        agx_status st;

        for (unsigned i = 0; i < conv; i++)
            tmp[i] = (struct agx_xl_pte){.valid = (uint8_t)src[done + i].Valid, .zero = (uint8_t)src[done + i].Zero, .large_page = (uint8_t)src[done + i].LargePage,
                                         .segment = (uint8_t)src[done + i].Segment, .page_addr = src[done + i].PageAddress};
        xu = (struct agx_xl_upd){.level = u->PageTableLevel, .use64k = u->Flags.Use64KBPages ? 1 : 0, .repeat = u->Flags.Repeat ? 1 : 0, .first_pte_va = u->FirstPteVirtualAddress + done * esz, .num = n, .e = tmp};
        if (!p->system)
            p->xl.ext_nocpu = (a->prm.lazy_inval & 1u) && u->hAllocation != NULL && ((const AGX_ALLOC *)u->hAllocation)->gpu_only ? 1u : 0u; /* NP-S1: the extents of a CpuVisible 0 allocation (no CPU mapping reads them) */
        st = p->system ? (p->swpt_ok ? agx_swpt_update(&p->swpt, &xu) : AGX_ENOMEM) : agx_xl_apply(&p->xl, &xu, &res);
        if (!p->system)
            p->xl.ext_nocpu = 0;
        if (st != AGX_OK && InterlockedIncrement(&a->pb_refused) <= 16)
            agx_log(&a->os.os, "agxkmd: PB update refused (%s): status %d, %s, entry %u of the chunk at +%u, gpuva why %d\n", p->system ? "system process" : "user process", (int)st,
                    p->system ? "software table" : agx_xl_why_str(res.why), res.bad_entry, done, (int)res.gpuva.why);
        if (res.inv_bytes != 0 && p->bound_ctx != 0)
            (void)agx_wddm_gpu_tlbi(a, p->bound_ctx, "unmap / replace"); /* unmapped / replaced translations (fail closed) */
        if (p->avd != NULL && !p->system && u->PageTableLevel == 0) /* AVD-WDDM.md B1 part 2: dart-avd0's mirror follows the extents this chunk changed (mm_mutex held) */
            agx_wavd_proc_sync(a->avd, p->avd, u->FirstPteVirtualAddress + done * esz, (unsigned long long)n * esz);
        done += n;
    }
}

/* 007: a page of ordinary RAM that VidMm owns (system-memory allocations, the paging process's pages) is mapped with an MDL, NOT with MmMapIoSpaceEx. MmMapIoSpaceEx of RAM that Windows tracks in its PFN
 * database is the documented "do not map RAM" case (it can be refused, or on ARM64 build a second mapping with attributes the PFN does not have: a bugcheck or an unpredictable hang); an MDL of the PFN with
 * MDL_PAGES_LOCKED mapped through MmMapLockedPagesSpecifyCache(MmCached) is the supported way to get a kernel VA for a page the OS gave us. At most one page (the callers chunk at 4 KB boundaries). */
struct agx_pamap {
    union {
        MDL mdl;
        UCHAR raw[sizeof(MDL) + 2 * sizeof(PFN_NUMBER)];
    } m;
    PVOID va;
    _Bool mapped;
};

/* ZEROFILL: make a KMD CPU access through a cached alias agree with DRAM (dc civac by VA, then DSB). Before a read it drops a stale line; after a write the GPU, the display
 * and WC user views see the bytes. Paging operations are not per-frame work. There is deliberately no switch to turn this off: it closes a cross-process disclosure. */
static void agx_wddm_cmo(AGX_ADAPTER *a, PVOID p, UINT64 len)
{
    UCHAR *q = (UCHAR *)p;

    if (p == NULL || len == 0)
        return;
    InterlockedAdd64(&a->pb_cmo_bytes, (LONG64)len);
    while (len != 0) {
        const ULONG n = len > 0x40000000ull ? 0x40000000ul : (ULONG)len;

        KeInvalidateRangeAllCaches(q, n);
        q += n;
        len -= n;
    }
    KeMemoryBarrier();
}

static PVOID agx_wddm_pa_ptr(AGX_ADAPTER *a, uint64_t pa, size_t bytes, struct agx_pamap *pm)
{
    PFN_NUMBER *pfn;
    PVOID va;

    pm->mapped = 0;
    pm->va = NULL;
    if (a->seg_va != NULL && pa >= a->seg_pa && pa - a->seg_pa + bytes <= a->seg_bytes)
        return (UCHAR *)a->seg_va + (pa - a->seg_pa);
    if (bytes == 0 || (pa & 0xfff) + bytes > 0x1000) {
        agx_crumb("pa_ptr: refused pa %llx bytes %llu (crosses a page)", (unsigned long long)pa, (unsigned long long)bytes);
        return NULL;
    }
    RtlZeroMemory(pm, sizeof(*pm));
    MmInitializeMdl(&pm->m.mdl, (PVOID)(ULONG_PTR)(pa & 0xfff), bytes); /* StartVa 0, ByteOffset = offset in the page: the returned VA carries the offset */
    pfn = MmGetMdlPfnArray(&pm->m.mdl);
    pfn[0] = (PFN_NUMBER)(pa >> 12);
    pm->m.mdl.MdlFlags |= MDL_PAGES_LOCKED;
    va = MmMapLockedPagesSpecifyCache(&pm->m.mdl, KernelMode, MmCached, NULL, FALSE, NormalPagePriority | MdlMappingNoExecute);
    if (va == NULL) {
        agx_crumb("pa_ptr: MDL map of pa %llx failed", (unsigned long long)pa);
        return NULL;
    }
    pm->va = va;
    pm->mapped = 1;
    return va;
}

static void agx_wddm_pa_unmap(struct agx_pamap *pm)
{
    if (pm->mapped) {
        MmUnmapLockedPages(pm->va, &pm->m.mdl);
        pm->mapped = 0;
    }
}

/* CPU copy / fill through the system process's software table; returns the bytes done */
static UINT64 agx_wddm_virt_copy(AGX_ADAPTER *a, AGX_PROCESS *p, UINT64 sva, UINT64 dva, UINT64 size, _Bool fill, UINT pattern)
{
    UINT64 off = 0;
    unsigned nchunks = 0;

    while (off < size) {
        uint64_t spa = 0, dpa = 0;
        UINT64 n = size - off, pg;
        struct agx_pamap sm, dm;
        UCHAR *sp = NULL, *dp;

        sm.mapped = 0;
        dm.mapped = 0;
        pg = 0x1000 - ((dva + off) & 0xfff);
        if (pg < n)
            n = pg;
        if (!fill) {
            pg = 0x1000 - ((sva + off) & 0xfff);
            if (pg < n)
                n = pg;
            if (!agx_swpt_lookup(&p->swpt, sva + off, &spa))
                break;
        }
        if (!agx_swpt_lookup(&p->swpt, dva + off, &dpa))
            break;
        /* a copy chunk must not cross a page in the PHYSICAL page either: the software table is per 4 KB page, so n (<= the rest of both virtual pages) is within one physical page of each */
        dp = agx_wddm_pa_ptr(a, dpa, (size_t)n, &dm);
        if (dp == NULL)
            break;
        if (!fill) {
            sp = agx_wddm_pa_ptr(a, spa, (size_t)n, &sm);
            if (sp == NULL) {
                agx_wddm_pa_unmap(&dm);
                break;
            }
            agx_wddm_cmo(a, sp, n); /* ZEROFILL: drop a stale line of the source before the CPU reads it */
            RtlMoveMemory(dp, sp, (SIZE_T)n);
        } else {
            for (UINT64 i = 0; i < n; i++)
                dp[i] = (UCHAR)(pattern >> (8 * ((dva + off + i) & 3)));
        }
        agx_wddm_cmo(a, dp, n); /* ZEROFILL: the GPU, the display and WC views read DRAM; clean before the map goes */
        agx_wddm_pa_unmap(&sm);
        agx_wddm_pa_unmap(&dm);
        off += n;
        if (++nchunks <= 4)
            agx_crumb_hot("PB virt chunk %u: dva %llx dpa %llx n %llu%s", nchunks, (unsigned long long)(dva + off - n), (unsigned long long)dpa, (unsigned long long)n, fill ? " fill" : " copy");
    }
    return off;
}

static PVOID agx_wddm_seg_ptr(AGX_ADAPTER *a, UINT seg, UINT64 addr, UINT64 bytes)
{
    if (seg != AGX_MM_SEG_ID || a->seg_va == NULL || addr < AGX_MM_SEG_GPU_BASE || addr - AGX_MM_SEG_GPU_BASE + bytes > a->seg_bytes)
        return NULL;
    return (UCHAR *)a->seg_va + (addr - AGX_MM_SEG_GPU_BASE);
}

/* swap2: the first Resident notification of a GPU-only compressed target writes its pre-fill (zero data plane, the tag byte over the tag plane) through the segment's CPU mapping: the UMD cannot lock it.
 * Memory-segment allocations are one contiguous range (one PhysicalAddress per notification); the offset is taken relative to the segment like the PTE path does (an address that already contains the
 * segment's GPU base is accepted too). Once only: a later residency (a move) brings VidMm's copy of the content. */
static void agx_wddm_pb_notify_residency(AGX_ADAPTER *a, const DXGK_BUILDPAGINGBUFFER_NOTIFYRESIDENCY *n)
{
    AGX_ALLOC *al = (AGX_ALLOC *)n->hAllocation;
    UINT64 off = (UINT64)n->PhysicalAddress.SegmentOffset;
    UCHAR *p;

    if (al == NULL || !n->Resident || InterlockedCompareExchange(&al->prefill_state, 2, 1) != 1)
        return;
    if (off < AGX_MM_SEG_GPU_BASE)
        off += AGX_MM_SEG_GPU_BASE;
    p = agx_wddm_seg_ptr(a, n->PhysicalAddress.SegmentId, off, al->size);
    if (p == NULL) {
        InterlockedExchange(&al->prefill_state, 3);
        agx_log(&a->os.os, "agxkmd: pre-fill of GPU-only allocation %p refused: segment %u offset 0x%llx size 0x%llx is not inside segment 1's CPU mapping\n", (void *)al, n->PhysicalAddress.SegmentId,
                (unsigned long long)n->PhysicalAddress.SegmentOffset, (unsigned long long)al->size);
        return;
    }
    agx_m2_prefill_apply(al->d.prefill, 0, p, al->size);
    if (al->size <= 0xffffffffull)
        KeInvalidateRangeAllCaches(p, (ULONG)al->size); /* the segment mapping is cached (agx_wddm_seg_alloc): the GPU reads DRAM */
    agx_log_hot(&a->os.os, "agxkmd: pre-fill of GPU-only allocation %p written: segment offset 0x%llx, 0x%llx bytes, tag plane 0x%llx + 0x%llx = 0x%02x\n", (void *)al, (unsigned long long)n->PhysicalAddress.SegmentOffset,
            (unsigned long long)al->size, (unsigned long long)AGX_PREFILL_DATA_BYTES(al->d.prefill), (unsigned long long)AGX_PREFILL_TAG_BYTES(al->d.prefill), (unsigned)AGX_PREFILL_TAG(al->d.prefill));
}

/* DISPLAY.md 19 (132): is this allocation display-relevant for the uncapped paging lines (a primary, or a panel-sized surface)? */
static _Bool agx_wddm_disp_alloc(const struct agx_wddm_alloc *al)
{
    return al != NULL && al->kind == 1 && ((al->d.flags & AGX_ALLOC_FLAG_PRIMARY) != 0 || al->size >= 0x1d00000ull);
}

/* DISPLAY.md 19 (132), DisplayMode 3: before a paging operation touches memory, the panel must not scan it. Returns TRUE when the scan-out guard tripped. PASSIVE, outside the mm lock
 * (the guard waits for the flip thread). Covered: TRANSFER (the source leaves, the destination is reused), FILL (destination reused), VIRTUAL_TRANSFER of the allocation (it moves),
 * NOTIFY_RESIDENCY not resident (evicted), UPDATE_PAGE_TABLE entries that map segment-1 pages to another allocation (the range was given away). */
static BOOLEAN agx_wddm_pb_guard(AGX_ADAPTER *a, const DXGKARG_BUILDPAGINGBUFFER *pb)
{
    AGX_WDISP *d = &a->disp;
    BOOLEAN hit = FALSE;
    UINT64 pa;

    if (!agx_wdisp_scan_active(d))
        return FALSE;
    switch (pb->Operation) {
    case DXGK_OPERATION_TRANSFER:
        if (agx_wddm_disp_seg_pa(a, pb->Transfer.Source.SegmentId, (UINT64)pb->Transfer.Source.SegmentAddress.QuadPart, pb->Transfer.TransferSize, &pa))
            hit |= agx_wdisp_scan_guard(d, AGX_FFLIP_GONE, pb->Transfer.hAllocation, pa, pb->Transfer.TransferSize, "paging TRANSFER (source)");
        else
            hit |= agx_wdisp_scan_guard(d, AGX_FFLIP_GONE, pb->Transfer.hAllocation, 0, 0, "paging TRANSFER (into segment 1)");
        if (agx_wddm_disp_seg_pa(a, pb->Transfer.Destination.SegmentId, (UINT64)pb->Transfer.Destination.SegmentAddress.QuadPart, pb->Transfer.TransferSize, &pa))
            hit |= agx_wdisp_scan_guard(d, AGX_FFLIP_REUSE, pb->Transfer.hAllocation, pa, pb->Transfer.TransferSize, "paging TRANSFER (destination)");
        break;
    case DXGK_OPERATION_FILL:
        if (agx_wddm_disp_seg_pa(a, pb->Fill.Destination.SegmentId, (UINT64)pb->Fill.Destination.SegmentAddress.QuadPart, pb->Fill.FillSize, &pa))
            hit |= agx_wdisp_scan_guard(d, AGX_FFLIP_REUSE, pb->Fill.hAllocation, pa, pb->Fill.FillSize, "paging FILL");
        break;
    case DXGK_OPERATION_VIRTUAL_TRANSFER:
        hit |= agx_wdisp_scan_guard(d, AGX_FFLIP_GONE, pb->TransferVirtual.hAllocation, 0, 0, "paging VIRTUAL_TRANSFER");
        break;
    case DXGK_OPERATION_NOTIFY_RESIDENCY:
        if (!pb->NotifyResidency.Resident)
            hit |= agx_wdisp_scan_guard(d, AGX_FFLIP_GONE, pb->NotifyResidency.hAllocation, 0, 0, "residency: evicted");
        break;
    case DXGK_OPERATION_UPDATE_PAGE_TABLE: {
        const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *u = &pb->UpdatePageTable;
        const DXGK_PTE *e = (u->Flags.Use64KBPages && u->pPageTableEntries64KB != NULL) ? u->pPageTableEntries64KB : u->pPageTableEntries;
        const UINT64 esz = u->Flags.Use64KBPages ? 0x10000ull : 0x1000ull;
        const UINT n = u->Flags.Repeat ? 1u : u->NumPageTableEntries;
        UINT64 run0 = 0, runn = 0;

        if (u->PageTableLevel != 0 || e == NULL)
            break;
        /* the leaf entries that point into segment 1, merged into contiguous runs; each run is checked as "given to u->hAllocation" */
        for (UINT i = 0; i <= n; i++) {
            UINT64 off = 0;
            _Bool seg1 = i < n && e[i].Valid && e[i].Segment == AGX_MM_SEG_ID;

            if (seg1)
                off = a->prm.pte_pfn ? (UINT64)e[i].PageAddress << 12 : (UINT64)e[i].PageAddress; /* as agx_ptxlat entry_pa */
            if (seg1 && runn != 0 && off == run0 + runn) {
                runn += esz;
                continue;
            }
            if (runn != 0 && agx_wddm_disp_seg_pa(a, AGX_MM_SEG_ID, run0, runn, &pa))
                hit |= agx_wdisp_scan_guard(d, AGX_FFLIP_REUSE, u->hAllocation, pa, runn, "paging UPDATE_PAGE_TABLE (pages mapped for another allocation)");
            run0 = off;
            runn = seg1 ? esz : 0;
        }
        break;
    }
    default:
        break;
    }
    return hit;
}

/* NP-S1: the settle at the top of BuildPagingBuffer. LazyInval 0: the whole list, as before. Bit 1: a FILL / TRANSFER / residency notice with a known segment-1 range settles the kept invalidates that overlap it
 * (agx_wddm_defer_settle_range); bit 0: the owed invalidates (extents of CpuVisible 0 allocations) overlapping that range run, so memory that VidMm hands to another allocation holds no stale line a later CPU
 * map could read. Operations with no physical range (the virtual ones, a range outside segment 1) settle the whole list. */
static void agx_wddm_pb_settle(AGX_ADAPTER *a, const DXGKARG_BUILDPAGINGBUFFER *pb)
{
    uint64_t pa = 0, pa2 = 0;
    BOOLEAN have = FALSE, have2 = FALSE;
    uint64_t sz = 0;

    if (!(a->prm.lazy_inval & 3u)) {
        agx_wddm_defer_settle(a);
        return;
    }
    switch (pb->Operation) {
    case DXGK_OPERATION_FILL:
        sz = pb->Fill.FillSize;
        have = agx_wddm_disp_seg_pa(a, pb->Fill.Destination.SegmentId, (UINT64)pb->Fill.Destination.SegmentAddress.QuadPart, sz, &pa);
        break;
    case DXGK_OPERATION_TRANSFER:
        sz = pb->Transfer.TransferSize;
        have = agx_wddm_disp_seg_pa(a, pb->Transfer.Source.SegmentId, (UINT64)pb->Transfer.Source.SegmentAddress.QuadPart, sz, &pa);
        have2 = agx_wddm_disp_seg_pa(a, pb->Transfer.Destination.SegmentId, (UINT64)pb->Transfer.Destination.SegmentAddress.QuadPart, sz, &pa2);
        if (!have || !have2)
            have = have2 = FALSE; /* a leg outside segment 1: everything */
        break;
    case DXGK_OPERATION_NOTIFY_RESIDENCY: {
        const AGX_ALLOC *al = (const AGX_ALLOC *)pb->NotifyResidency.hAllocation;

        if (al != NULL) {
            sz = al->size;
            have = agx_wddm_disp_seg_pa(a, pb->NotifyResidency.PhysicalAddress.SegmentId, (UINT64)pb->NotifyResidency.PhysicalAddress.SegmentOffset, sz, &pa);
        }
        break;
    }
    default:
        break;
    }
    if (!have || sz == 0) {
        agx_wddm_defer_settle(a);
        (void)agx_wddm_owed_settle(a, 0, 0); /* no range: the owed ones too */
        return;
    }
    if (a->prm.lazy_inval & 2u) {
        (void)agx_wddm_defer_settle_range(a, TRUE, pa, sz);
        if (have2)
            (void)agx_wddm_defer_settle_range(a, TRUE, pa2, sz);
    } else {
        agx_wddm_defer_settle(a); /* bit 0 only: the kept list settles as before, the owed ones by range */
        (void)agx_wddm_owed_settle(a, pa, sz);
        if (have2)
            (void)agx_wddm_owed_settle(a, pa2, sz);
    }
}

static NTSTATUS AgxDdiBuildPagingBuffer(IN_CONST_HANDLE hAdapter, IN_PDXGKARG_BUILDPAGINGBUFFER pb)
{
    agx_crumb_hot("DDI BuildPagingBuffer op %d", (int)pb->Operation);
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;
    struct agx_pb_rec r;

    /* PERF.md section 8: the kept invalidates run before any mapping or memory change. Section 13 (BusyCache bit 0): only before the operations that read or write the memory with the CPU
     * (a late clean + invalidate never loses data, so a page-table update, a TLB flush or a copy of page-table entries does not need it; the residency notice may pre-fill a target) */
    if (!(a->prm.busy_cache & 1u) || pb->Operation == DXGK_OPERATION_TRANSFER || pb->Operation == DXGK_OPERATION_FILL || pb->Operation == DXGK_OPERATION_VIRTUAL_TRANSFER ||
        pb->Operation == DXGK_OPERATION_VIRTUAL_FILL || pb->Operation == DXGK_OPERATION_NOTIFY_RESIDENCY)
        agx_wddm_pb_settle(a, pb);
    else
        InterlockedIncrement(&a->defer_pb_skips);

    BOOLEAN disp_pb = a->disp.mode3 ? agx_wddm_pb_guard(a, pb) : FALSE; /* DISPLAY.md 19 (132): the scan-out guard, before any memory is touched */
    {
        HANDLE ph = NULL;

        switch (pb->Operation) {
        case DXGK_OPERATION_TRANSFER: ph = pb->Transfer.hAllocation; break;
        case DXGK_OPERATION_FILL: ph = pb->Fill.hAllocation; break;
        case DXGK_OPERATION_VIRTUAL_TRANSFER: ph = pb->TransferVirtual.hAllocation; break;
        case DXGK_OPERATION_VIRTUAL_FILL: ph = pb->FillVirtual.hAllocation; break;
        case DXGK_OPERATION_NOTIFY_RESIDENCY: ph = pb->NotifyResidency.hAllocation; break;
        case DXGK_OPERATION_UPDATE_PAGE_TABLE: ph = pb->UpdatePageTable.hAllocation; break;
        default: break;
        }
        if (a->disp.on && agx_wddm_disp_alloc((const AGX_ALLOC *)ph))
            disp_pb = TRUE;
        RtlZeroMemory(&r, sizeof(r));
        r.h = (void *)ph;
    }
    r.op = (unsigned)pb->Operation;
    r.multipass = pb->MultipassOffset;
    agx_wddm_mm_lock(a);
    switch (pb->Operation) {
    case DXGK_OPERATION_UPDATE_PAGE_TABLE: {
        const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *u = &pb->UpdatePageTable;
        AGX_PROCESS *p = (AGX_PROCESS *)u->hProcess;

        r.level = u->PageTableLevel;
        r.start_index = u->StartIndex;
        r.num = u->NumPageTableEntries;
        r.flags = *(const UINT *)&u->Flags;
        r.update_mode = (unsigned)u->UpdateMode;
        r.use64k = u->Flags.Use64KBPages ? 1 : 0;
        r.repeat = u->Flags.Repeat ? 1 : 0;
        r.initial = u->Flags.InitialUpdate ? 1 : 0;
        r.notify_evict = u->Flags.NotifyEviction ? 1 : 0;
        r.system_proc = p != NULL && p->system;
        r.first_pte_va = u->FirstPteVirtualAddress;
        r.table_addr = ((const UINT64 *)&u->PageTableAddress)[0];
        r.table_addr1 = ((const UINT64 *)&u->PageTableAddress)[1];
        r.have64 = u->pPageTableEntries64KB != NULL;
        {
            /* 007: with Flags.Repeat the source array holds ONE entry (NumPageTableEntries is the repeat count): the old e[N - 1] read ran off the array (N up to thousands) = a fault or garbage in the log.
             * Use64KBPages: the 64 KB array is the source (pPageTableEntries may be NULL or a different array). */
            const DXGK_PTE *e = (u->Flags.Use64KBPages && u->pPageTableEntries64KB != NULL) ? u->pPageTableEntries64KB : u->pPageTableEntries;

            if (e != NULL && u->NumPageTableEntries != 0) {
                const UINT last = u->Flags.Repeat ? 0 : u->NumPageTableEntries - 1;

                r.pte_flags0 = e[0].Flags;
                r.pte_addr0 = e[0].PageAddress;
                r.pte_flags_n = e[last].Flags;
                r.pte_addr_n = e[last].PageAddress;
            }
        }
        break;
    }
    case DXGK_OPERATION_FLUSH_TLB:
        r.addr_src = pb->FlushTlb.StartVirtualAddress;
        r.addr_dst = pb->FlushTlb.EndVirtualAddress;
        r.size = (uint64_t)(ULONG_PTR)pb->FlushTlb.hProcess;
        r.offset = pb->FlushTlb.RootPageTableAddress.SegmentOffset;
        r.seg_src = pb->FlushTlb.RootPageTableAddress.SegmentId;
        break;
    case DXGK_OPERATION_VIRTUAL_TRANSFER:
        r.addr_src = pb->TransferVirtual.SourceVirtualAddress;
        r.addr_dst = pb->TransferVirtual.DestinationVirtualAddress;
        r.size = pb->TransferVirtual.TransferSizeInBytes;
        r.offset = pb->TransferVirtual.AllocationOffsetInBytes;
        r.xflags = pb->TransferVirtual.Flags.Flags;
        r.seg_src = (unsigned)pb->TransferVirtual.TransferDirection;
        break;
    case DXGK_OPERATION_VIRTUAL_FILL:
        r.addr_dst = pb->FillVirtual.DestinationVirtualAddress;
        r.size = pb->FillVirtual.FillSizeInBytes;
        r.offset = pb->FillVirtual.AllocationOffsetInBytes;
        r.fill_pattern = pb->FillVirtual.FillPattern;
        break;
    case DXGK_OPERATION_TRANSFER:
        r.seg_src = pb->Transfer.Source.SegmentId;
        r.seg_dst = pb->Transfer.Destination.SegmentId;
        r.addr_src = pb->Transfer.Source.SegmentAddress.QuadPart;
        r.addr_dst = pb->Transfer.Destination.SegmentAddress.QuadPart;
        r.size = pb->Transfer.TransferSize;
        r.offset = pb->Transfer.TransferOffset;
        r.xflags = pb->Transfer.Flags.Value;
        break;
    case DXGK_OPERATION_FILL:
        r.seg_dst = pb->Fill.Destination.SegmentId;
        r.addr_dst = pb->Fill.Destination.SegmentAddress.QuadPart;
        r.size = pb->Fill.FillSize;
        r.fill_pattern = pb->Fill.FillPattern;
        break;
    case DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES:
        r.num = pb->CopyPageTableEntries.NumRanges;
        break;
    case DXGK_OPERATION_NOTIFY_RESIDENCY:
        r.seg_src = pb->NotifyResidency.PhysicalAddress.SegmentId;
        r.addr_src = pb->NotifyResidency.PhysicalAddress.SegmentOffset;
        r.xflags = pb->NotifyResidency.Resident;
        break;
    default: /* INIT_CONTEXT_RESOURCE, UPDATE_CONTEXT_ALLOCATION, DISCARD_CONTENT, aperture, fences, 3.2 operations: only the raw operation value is logged */
        break;
    }
    /* m1d: every operation's arguments in the crumb ring BEFORE anything is done with them (two lines: what is addressed, what is moved) */
    agx_crumb_hot("PB op %u lvl %u si %u n %u fl %x um %u proc %s mp %u va %llx", r.op, r.level, r.start_index, r.num, r.flags, r.update_mode, r.system_proc ? "sys" : "usr", r.multipass, (unsigned long long)r.first_pte_va);
    agx_crumb_hot("PB op %u tbl %llx/%llx e0 %x:%llx eN %x:%llx src %llx dst %llx sz %llx off %llx seg %u>%u xf %x fill %x", r.op, (unsigned long long)r.table_addr, (unsigned long long)r.table_addr1, (unsigned)r.pte_flags0,
              (unsigned long long)r.pte_addr0, (unsigned)r.pte_flags_n, (unsigned long long)r.pte_addr_n, (unsigned long long)r.addr_src, (unsigned long long)r.addr_dst, (unsigned long long)r.size, (unsigned long long)r.offset, r.seg_src,
              r.seg_dst, (unsigned)r.xflags, (unsigned)r.fill_pattern);
    if (disp_pb)
        agx_pblog_emit_disp(&a->os.os, &a->pblog, &r); /* DISPLAY.md 19 (132): never capped for primaries / panel-sized surfaces / guard hits */
    else
        (void)agx_pblog_emit(&a->os.os, &a->pblog, &r);
    if (a->prm.paging_mode == 0) {
        /* m1d PagingMode 0: arguments logged, no memory touched, completion reported (even under MemModel 0, where the line below would answer NOT_IMPLEMENTED) */
        InterlockedIncrement(&a->pb_logged_only);
        agx_wddm_mm_unlock(a);
        agx_crumb_hot("PB op %u: PagingMode 0, nothing done, SUCCESS", r.op);
        return STATUS_SUCCESS;
    }
    if (!a->mm.gpummu) {
        agx_wddm_mm_unlock(a);
        return STATUS_NOT_IMPLEMENTED; /* MemModel 0: no paging DDI claimed; the log above shows whether dxgkrnl calls it anyway */
    }
    switch (pb->Operation) {
    case DXGK_OPERATION_UPDATE_PAGE_TABLE:
        agx_wddm_pb_update(a, (AGX_PROCESS *)pb->UpdatePageTable.hProcess, &pb->UpdatePageTable);
        break;
    case DXGK_OPERATION_FLUSH_TLB: {
        AGX_PROCESS *p = (AGX_PROCESS *)pb->FlushTlb.hProcess;

        if (p != NULL && !p->system && p->bound_ctx != 0)
            (void)agx_wddm_gpu_tlbi(a, p->bound_ctx, "FLUSH_TLB");
        break;
    }
    case DXGK_OPERATION_VIRTUAL_TRANSFER:
    case DXGK_OPERATION_VIRTUAL_FILL: {
        AGX_PROCESS *sp = a->sys_proc;
        const _Bool fill = pb->Operation == DXGK_OPERATION_VIRTUAL_FILL;
        const UINT64 size = fill ? pb->FillVirtual.FillSizeInBytes : pb->TransferVirtual.TransferSizeInBytes;
        UINT64 got = 0;

        InterlockedIncrement(fill ? &a->pb_vfill_n : &a->pb_vxfer_n);
        if (sp != NULL && sp->swpt_ok)
            got = fill ? agx_wddm_virt_copy(a, sp, 0, pb->FillVirtual.DestinationVirtualAddress, size, 1, pb->FillVirtual.FillPattern)
                       : agx_wddm_virt_copy(a, sp, pb->TransferVirtual.SourceVirtualAddress, pb->TransferVirtual.DestinationVirtualAddress, size, 0, 0);
        if (got != size && InterlockedIncrement(&a->pb_refused) <= 16)
            agx_log(&a->os.os, "agxkmd: PB %s: only 0x%llx of 0x%llx bytes done (a VA is not in the paging process's software table%s)\n", fill ? "virtual fill" : "virtual transfer", (unsigned long long)got,
                    (unsigned long long)size, sp == NULL ? ": no system process" : "");
        break;
    }
    case DXGK_OPERATION_TRANSFER: {
        PVOID s = agx_wddm_seg_ptr(a, pb->Transfer.Source.SegmentId, pb->Transfer.Source.SegmentAddress.QuadPart, pb->Transfer.TransferSize);
        PVOID d = agx_wddm_seg_ptr(a, pb->Transfer.Destination.SegmentId, pb->Transfer.Destination.SegmentAddress.QuadPart, pb->Transfer.TransferSize);

        InterlockedIncrement(&a->pb_xfer_n);
        if (s != NULL && d != NULL) {
            agx_wddm_cmo(a, s, pb->Transfer.TransferSize); /* ZEROFILL: the source may hold a GPU / WC write the cache has not seen */
            RtlMoveMemory(d, s, pb->Transfer.TransferSize);
            agx_wddm_cmo(a, d, pb->Transfer.TransferSize); /* ZEROFILL: no later write-back of an older line over the destination, every engine sees the copy */
        }
        else if (InterlockedIncrement(&a->pb_refused) <= 16)
            agx_log(&a->os.os, "agxkmd: PB transfer not executed (only segment 1 to segment 1 is)\n");
        break;
    }
    case DXGK_OPERATION_NOTIFY_RESIDENCY:
        agx_wddm_pb_notify_residency(a, &pb->NotifyResidency);
        break;
    case DXGK_OPERATION_FILL: {
        UCHAR *d = agx_wddm_seg_ptr(a, pb->Fill.Destination.SegmentId, pb->Fill.Destination.SegmentAddress.QuadPart, pb->Fill.FillSize);

        InterlockedIncrement(&a->pb_fill_n);
        if (d != NULL) {
            for (SIZE_T i = 0; i < pb->Fill.FillSize; i++)
                d[i] = (UCHAR)(pb->Fill.FillPattern >> (8 * (i & 3)));
            agx_wddm_cmo(a, d, pb->Fill.FillSize); /* ZEROFILL (CORPUS-TRIAGE S): VidMm's zero-fill must reach DRAM, or the previous process's frame is read by the GPU / the display */
        } else if (InterlockedIncrement(&a->pb_refused) <= 16)
            agx_log(&a->os.os, "agxkmd: PB fill not executed (only segment 1 is)\n");
        break;
    }
    default:
        break;
    }
    agx_wddm_mm_unlock(a);
    agx_crumb_hot("PB op %u done SUCCESS (refused so far %ld)", r.op, (long)a->pb_refused);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDdiPatch(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_PATCH pPatch)
{
    const AGX_CONTEXT *c = pPatch != NULL ? (const AGX_CONTEXT *)pPatch->hContext : NULL;

    UNREFERENCED_PARAMETER(hAdapter);
    /* P178 (0x119 p1 = 3, "the driver failed upon patching the command buffer", after 225 blt presents of presentsmoke): VidMm patches the DMA buffers of a context
     * WITHOUT GPU VA (the CDD context, KFIX's blt-present context) when an allocation of the buffer moved. Those buffers carry no GPU work: Present does the blt with the CPU and writes
     * no command and no patch location (agx_wdisp_present), and SubmitCommand completes them at once. So there is nothing to patch, and success is the answer. A context with a render
     * instance is GPU-VA and is never patched: NOT_IMPLEMENTED stays its answer. */
    if (c != NULL && c->rc == NULL) {
        agx_crumb("DDI Patch ctx kind %u (no render instance): nothing to patch, dma %u bytes, %u patch locations", (unsigned)c->kind,
                  pPatch->DmaBufferSubmissionEndOffset - pPatch->DmaBufferSubmissionStartOffset, pPatch->PatchLocationListSubmissionLength);
        return STATUS_SUCCESS;
    }
    agx_crumb("DDI Patch");
    return STATUS_NOT_IMPLEMENTED; /* a GPU-VA context never reaches here */
}

static NTSTATUS AgxDdiRender(IN_CONST_HANDLE hContext, INOUT_PDXGKARG_RENDER pRender)
{
    agx_crumb("DDI Render");
    UNREFERENCED_PARAMETER(hContext);
    UNREFERENCED_PARAMETER(pRender);
    return STATUS_NOT_IMPLEMENTED; /* TODO: UMD command buffer -> DMA buffer */
}

/* 007: dxgkrnl's ADAPTER_RENDER::CreateRenderCore (rva 105978, WdLog line 0x21a "Not all the render relevant DDIs are NULL") requires DxgkDdiPresent (adapter+0x2e8) for every adapter that is NOT ComputeOnly:
 * only CheckMcdmDdiOverall (ComputeOnly) replaces a NULL Present by DefaultDdiPresent. Present is a GDI / kernel-mode-blt DDI that a render-only D3D12 adapter never gets (no GDI path, no display core);
 * answered NOT_SUPPORTED. */
static NTSTATUS AgxDdiPresent(IN_CONST_HANDLE hContext, INOUT_PDXGKARG_PRESENT pPresent)
{
    const AGX_CONTEXT *c = (const AGX_CONTEXT *)hContext;
    NTSTATUS st = STATUS_NOT_SUPPORTED;

    if (c != NULL && c->a != NULL)
        agx_wddm_defer_settle(c->a); /* PERF.md section 8: a blt reads surfaces with the CPU */
    if (c != NULL && c->a != NULL && c->a->disp.on) /* DISPLAY.md 2A: GDI / kernel blts between our surfaces, by the CPU */
        st = agx_wdisp_present(&c->a->disp, pPresent, (unsigned)c->kind, c->gpuva, agx_wddm_disp_open_desc);
    agx_disp_ck(5, "Present", st); /* DISPLAY.md 8: GDI presents come many a second; the first ones and every failure */
    return st;
}

static void agx_wddm_complete_empty(AGX_ADAPTER *a, UINT fence, UINT node, UINT engine, unsigned long long dma, UINT size, UINT flags, const char *kind);
static uint64_t agx_wddm_now_ms(void); /* D3D11-PATH D.30: the queue's clock (defined with the submission thread) */
static BOOLEAN agx_wddm_empty_in_order(AGX_ADAPTER *a, UINT fence, UINT node, UINT engine, HANDLE ctx, const char *kind);

static NTSTATUS AgxDdiSubmitCommand(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SUBMITCOMMAND pSubmitCommand)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;

    /* DISPLAY.md 8 (052): the one caller is the CDD (GDI) context, which is not GPU-VA on this adapter (DisableGdiContextGpuVa, DriverEntry): its DMA buffers hold no GPU work (the 2A blts are
     * done by the CPU in Present), so a context with no render instance is completed at once, like the system context's paging buffers in AgxDdiSubmitCommandVirtual. DISPATCH_LEVEL:
     * DxgkCbSynchronizeExecution is _IRQL_requires_max_(DISPATCH_LEVEL) (dispmprt.h). */
    if (pSubmitCommand != NULL && pSubmitCommand->hContext != NULL && ((AGX_CONTEXT *)pSubmitCommand->hContext)->kind == AGX_CTXK_AVD) /* AVD-WDDM.md B1: node 1's fences, never node 0's */
        return agx_wavd_submit(a->avd, pSubmitCommand->SubmissionFenceId, pSubmitCommand->NodeOrdinal, pSubmitCommand->EngineOrdinal, NULL, 0, NULL);
    if (pSubmitCommand != NULL && pSubmitCommand->hContext != NULL && ((AGX_CONTEXT *)pSubmitCommand->hContext)->rc == NULL) {
        if (agx_wddm_empty_in_order(a, pSubmitCommand->SubmissionFenceId, pSubmitCommand->NodeOrdinal, pSubmitCommand->EngineOrdinal, pSubmitCommand->hContext, "physical")) {
            agx_disp_ck(7, "SubmitCommand (no render instance, queued in fence order)", STATUS_SUCCESS);
            return STATUS_SUCCESS;
        }
        agx_wddm_complete_empty(a, pSubmitCommand->SubmissionFenceId, pSubmitCommand->NodeOrdinal, pSubmitCommand->EngineOrdinal, (unsigned long long)pSubmitCommand->DmaBufferPhysicalAddress.QuadPart,
                                pSubmitCommand->DmaBufferSize, (UINT)pSubmitCommand->Flags.Value, "physical");
        agx_disp_ck(7, "SubmitCommand (no render instance, completed)", STATUS_SUCCESS);
        return STATUS_SUCCESS;
    }
    agx_disp_ck(7, "SubmitCommand", STATUS_NOT_IMPLEMENTED);
    /* DXGKDDI_SUBMITCOMMAND is _IRQL_requires_(DISPATCH_LEVEL) (d3dkmddi.h): the core's job wait (agx_gpu_wait, the 2 ms DVFS guard) is PASSIVE_LEVEL code, so this physical entry cannot
     * run it. The submission path is AgxDdiSubmitCommandVirtual below. AGX UNRESOLVED(submit-ddi): which of the two dxgkrnl calls for this adapter (no GpuMmu caps are claimed). */
    return STATUS_NOT_IMPLEMENTED;
}

/* Limits of the context a submission runs in (the DXGK context's own instance, K2; the replay-staged context of agx_rnd_replay, AgxDdiCreateContext explains the residency gap): the user half is VA 0 .. 2^41 (the table at 0, the USC heap at 2^40, AGX_UMD_USC_EXEC_BASE).
 * AGX UNRESOLVED(residency): the bound is the per-process address space: agx_wddm.c AgxDdiCreateContext binds the process to its slot's user context and every address of a record must lie in the process's extents (staged_range over p->vm, snapshot at submit), so no allocation outside the process's own mappings is reachable by a record word; what a job forms itself (pools, shaders, streams) is bounded by the context only (SECREV.md F1 / F2); without a staged context agx_gpu_submit_render returns
 * AGX_EUNRESOLVED and logs it. */
#define AGX_WDDM_USER_VA_MIN 0ull
#define AGX_WDDM_USER_VA_MAX (1ull << 41)

/* DxgkDdiSubmitCommandVirtual: see "M2: real, asynchronous submission" below (the queue, the thread, the watchdog). The blocks here are the notification thunk (DIRQL, through DxgkCbSynchronizeExecution)
 * and the completion of an empty (system context) submission. */
struct agx_wddm_fence_req {
    AGX_ADAPTER *a;
    UINT id, node, engine;
    BOOLEAN preempted; /* M2R: DXGK_INTERRUPT_DMA_PREEMPTED: id = PreemptionFenceId, last = LastCompletedFenceId */
    UINT last;
};

static BOOLEAN agx_wddm_fence_thunk(PVOID Context)
{
    struct agx_wddm_fence_req *f = Context;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA notify;

    RtlZeroMemory(&notify, sizeof notify);
    if (f->preempted) {
        notify.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
        notify.DmaPreempted.PreemptionFenceId = f->id;
        notify.DmaPreempted.LastCompletedFenceId = f->last;
        notify.DmaPreempted.NodeOrdinal = f->node;
        notify.DmaPreempted.EngineOrdinal = f->engine;
    } else { /* REFUSE-FENCE-0x119.md: never DMA_FAULTED here (dxgmms2 28000 bugchecks 0x119 P1 0xD on every one) */
        notify.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
        notify.DmaCompleted.SubmissionFenceId = f->id;
        notify.DmaCompleted.NodeOrdinal = f->node;
        notify.DmaCompleted.EngineOrdinal = f->engine;
        agx_crumb_isr("cb:NotifyIrq dmadone", (unsigned long)f->id, 0);
    }
    f->a->dxgk.DxgkCbNotifyInterrupt(f->a->dxgk.DeviceHandle, &notify);
    agx_crumb_isr("cb:QueueDpc fence", 0, 0);
    f->a->dxgk.DxgkCbQueueDpc(f->a->dxgk.DeviceHandle);
    return TRUE;
}

/* m1b: a submission with no GPU work in it (the paging buffers of the system context: every paging operation was executed by the CPU in BuildPagingBuffer) is completed at once: the fence is recorded and
 * dxgkrnl is told DMA_COMPLETED through DxgkCbSynchronizeExecution (the notification is a DIRQL call). [unverified: that the notification is accepted while no interrupt of ours ever fired.] */
/* DISPLAY.md 8 (055), the fence order. dxgmms2 VidSchiVerifyDriverReportedFenceId (28000, rva 15b98) accepts a DMA_COMPLETED id only inside [last completed, last submitted] of the node and
 * otherwise bugchecks 0x119 with P1 1 (or, with a byte of its scheduler object set, marks the node faulted). Completing an empty submission (fence N) at once while a render request with fence
 * N - 1 is still in the submission thread makes N the last completed, and the thread's later report of N - 1 is then below it. Render-only rarely has both at once (paging is mostly done while the
 * GPU is idle); with the display on, the CDD's GDI presents (one empty physical submission each) run next to DWM's frames on the same node. TRUE = queued (the thread reports it). Any IRQL <= DISPATCH. */
static BOOLEAN agx_wddm_empty_in_order(AGX_ADAPTER *a, UINT fence, UINT node, UINT engine, HANDLE ctx, const char *kind)
{
    KIRQL irql;
    int idx = -1;
    BOOLEAN behind;
    LONG n;

    if (!a->fence_order)
        return FALSE;
    KeAcquireSpinLock(&a->sq_lock, &irql);
    behind = (a->sq.n != 0 || a->sq_rep != 0) ? TRUE : FALSE;
    if (behind)
        idx = agx_subq_push(&a->sq, fence, node, engine, ctx, NULL, 0);
    agx_subq_stamp(&a->sq, idx, agx_wddm_now_ms()); /* D3D11-PATH D.30: the stuck watchdog's clock */
    KeReleaseSpinLock(&a->sq_lock, irql);
    if (!behind)
        return FALSE;
    if (idx < 0) {
        agx_log(&a->os.os, "agxkmd: empty %s submission fence %u: the queue of %u requests is full: completed at once (out of fence order)\n", kind, fence, (unsigned)AGX_SUBQ_MAX);
        return FALSE;
    }
    (void)agx_dmafence_submit(&a->dmafence, fence);
    (void)KeSetEvent(&a->sq_event, IO_NO_INCREMENT, FALSE);
    n = InterlockedIncrement(&a->fence_queued_n);
    if (InterlockedIncrement(&a->fence_queued_logged) <= 8)
        agx_log(&a->os.os, "agxkmd: empty %s submission fence %u node %u: queued behind the render requests in flight (fence order, %ld so far)\n", kind, fence, node, (long)n);
    return TRUE;
}

static void agx_wddm_complete_empty(AGX_ADAPTER *a, UINT fence, UINT node, UINT engine, unsigned long long dma, UINT size, UINT flags, const char *kind)
{
    struct agx_wddm_fence_req f = {a, fence, node, engine, FALSE, 0};
    BOOLEAN ret = FALSE;
    NTSTATUS st;

    if (agx_dmafence_submit(&a->dmafence, f.id) == AGX_OK)
        (void)agx_dmafence_complete(&a->dmafence, f.id);
    agx_crumb_isr("cb:SyncExec fence", (unsigned long)f.id, 0);
    st = a->dxgk.DxgkCbSynchronizeExecution(a->dxgk.DeviceHandle, agx_wddm_fence_thunk, &f, 0, &ret);
    agx_crumb_isr("cb:SyncExec fence->", (unsigned long)st, 0);
    if (InterlockedIncrement(&a->fence_logged) <= 16)
        agx_log(&a->os.os, "agxkmd: empty %s submission fence %u node %u engine %u dma 0x%llx size %u flags 0x%x: completed through DxgkCbSynchronizeExecution -> 0x%08lx\n", kind, f.id, f.node, f.engine,
                dma, size, (unsigned)flags, (unsigned long)st);
}

/* ---- M2: real, asynchronous submission ------------------------------------------------------------------------------------------------------------------ */
/* Flow: SubmitCommandVirtual (PASSIVE, dxgkrnl's scheduler thread) copies the UMD's blob and the process's mapped-extent list into a request and returns STATUS_SUCCESS at once; ONE system thread
 * (agx_wddm_sq_thread) takes requests in order and runs the core's blocking submit (agx_gpu_submit_render_proc: validate, stage the process's memory as the context's view, TA + 3D jobs, wait for the
 * stamps: the core's 1 ms loop drains the rings and reads the stamps itself, so the SAME completion detection serves the interrupt mode and the 20 ms poll mode: the ISR / poll DPC never see the stamps;
 * [reasoning] agx_compl, the ISR-side stamp reader, still refuses by name). When the call returns the thread tells dxgkrnl exactly once: DMA_COMPLETED for SubmissionFenceId (DxgkCbNotifyInterrupt through
 * DxgkCbSynchronizeExecution, then DxgkCbQueueDpc, whose AgxDdiDpcRoutine calls DxgkCbNotifyDpc), or DMA_FAULTED with the status when the core refused or the job failed (a malformed blob, no stamps, a type-4
 * event). The watchdog (a 100 ms timer DPC) reports DMA_FAULTED for a request that has run longer than AGX_WDDM_WATCHDOG_MS (the core's own wait is AGX_WDDM_SUBMIT_MS: this only fires when the thread is stuck
 * somewhere the core's wait does not bound) and the late result is then dropped (agx_subq_finish). What dxgkrnl does next: it times the fence out itself (TDR, 2 s default [doc: "Timeout Detection and
 * Recovery" page, not re-read]) and calls DxgkDdiResetFromTimeout, which fails here: [doc] "returns STATUS_SUCCESS to indicate that the driver handled the call successfully; otherwise, the operating
 * system bug checks and causes a restart". A faulted fence is the cleaner outcome (the OS removes the device / context instead). */
/* M2R: the watchdog is a BACKSTOP now, not the fault source. A core call that returns 'no stamps' (hung) is NOT reported: dxgkrnl's own timeout detection (the preemption it asked for did not finish within
 * TdrDelay) calls QueryEngineStatus / ResetEngine / ResetFromTimeout, which recover the firmware and abort the request silently. Only when dxgkrnl never acts (TdrLevel 0, TdrDebugMode 1) does this fire,
 * and it must be longer than TdrDelay + the recovery (policy script: TdrDelay 10 s + TdrDdiDelay 30 s): 60 s [reason; the documented contract is in M2-PREP section 13]. */
#define AGX_WDDM_WATCHDOG_MS 60000
#define AGX_WDDM_RECOVER_GATE_MS (AGX_WDDM_SUBMIT_MS + 3000) /* how long a reset waits for the core call in flight to return */
#define AGX_WDDM_WATCHDOG_TICK_MS 100
/* D3D11-PATH D.30: a queue entry older than this is named (once per fence: why, on what, how long). Only an entry that nothing but the submission thread holds (nothing runs, no reset) is unblocked,
 * by signalling the thread's event: reporting a fence from here would break the fence order (0x119), a running request is bounded by the core's wait (AGX_WDDM_SUBMIT_MS) and a hung one is dxgkrnl's TDR. */
#define AGX_WDDM_STUCK_MS 2000

struct agx_wddm_subreq { /* one pool block: the blob, copied when it is queued (the process's extents are staged from a->sq_snap when the request runs) */
    UINT len;
    UCHAR blob[1];
};

static uint64_t agx_wddm_now_ms(void)
{
    return (uint64_t)(KeQueryInterruptTime() / 10000u);
}

static void agx_wddm_ev(AGX_ADAPTER *a, uint32_t kind, UINT fence, const void *ctx, uint64_t va, uint64_t pa, uint64_t val, uint32_t aux);
/* tell dxgkrnl DMA_COMPLETED for id. There is no fault form: dxgmms2 28000 VidSchDdiNotifyInterruptWorker bugchecks 0x119 P1 0xD (P2 node, P3 engine, P4 the fence) on EVERY
 * DXGK_INTERRUPT_DMA_FAULTED (REFUSE-FENCE-0x119.md; run 150: fence 7). Callable at <= DISPATCH_LEVEL (DxgkCbSynchronizeExecution). */
static void agx_wddm_report(AGX_ADAPTER *a, UINT id, UINT node, UINT engine)
{
    struct agx_wddm_fence_req f = {a, id, node, engine, FALSE, 0};
    BOOLEAN ret = FALSE;
    NTSTATUS st = a->dxgk.DxgkCbSynchronizeExecution(a->dxgk.DeviceHandle, agx_wddm_fence_thunk, &f, 0, &ret);

    agx_wddm_ev(a, AGX_EV_FENCE, id, NULL, 0, (uint64_t)(ULONG)st, 0, node);
    agx_crumb_hot("fence %u node %u reported COMPLETED -> 0x%08lx", id, node, (unsigned long)st); /* D3D11-PATH D.13 */
    if (InterlockedIncrement(&a->sq_logged) <= 32)
        agx_log(&a->os.os, "agxkmd: fence %u node %u engine %u reported COMPLETED through DxgkCbSynchronizeExecution -> 0x%08lx\n", id, node, engine, (unsigned long)st);
}

/* dcache maintenance for the segment-1 pages the process mapped: clean before the kick (the CPU wrote the stream, tables and shaders), invalidate after (the GPU wrote the target). The segment's kernel
 * mapping is cached memory (agx_wddm_seg_alloc); pages of segment 0 (system memory) are not touched. [unverified: coherency of the GPU's writes on this SoC, MEMORY-MODEL 6.4] */
static BOOLEAN agx_wddm_owed_add(AGX_ADAPTER *a, const struct agx_vmap_ext *e);
static void agx_wddm_cache_cb(void *ctx, const struct agx_vmap_ext *e, unsigned n, int phase)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)ctx;

    for (unsigned i = 0; i < n; i++) {
        if ((phase == 1 || phase == 2) && e[i].nocpu && (a->prm.lazy_inval & 1u) && agx_wddm_owed_add(a, &e[i])) /* NP-S1: no CPU mapping reads this extent; it is invalidated when its memory may be reused */
            continue;
        if (phase == 2 && agx_wddm_defer_add(a, &e[i])) /* PERF.md section 8: run at the settle */
            continue;
        InterlockedAdd64(&a->hl.cmo_bytes, (LONG64)e[i].bytes); /* 090: the health line's cache maintenance rate */
        if (a->seg_va == NULL || e[i].pa < a->seg_pa || e[i].pa - a->seg_pa + e[i].bytes > a->seg_bytes) {
            /* M2-PREP 43: an extent outside the segment window (system pages the UMD mapped, 0x10a30xxxxxx) got no maintenance and the GPU read stale DRAM (zeros) after the pages were reused: clean + invalidate each page through a cached alias (the D-cache is physically tagged) */
            uint64_t pa = e[i].pa, left = e[i].bytes;

            while (left != 0) {
                struct agx_pamap pm;
                uint64_t cn = 0x1000 - (pa & 0xfff);
                PVOID p;

                if (cn > left)
                    cn = left;
                p = agx_wddm_pa_ptr(a, pa, (size_t)cn, &pm);
                if (p != NULL) {
                    KeInvalidateRangeAllCaches(p, (ULONG)cn);
                    agx_wddm_pa_unmap(&pm);
                }
                pa += cn;
                left -= cn;
            }
            KeMemoryBarrier();
            continue;
        }
        /* run4 (hardware): the segment is not a block of the OS layer's allocation list, so agx_dcache_clean found no MDL ("not in a coherent block") and the GPU read stale DRAM: clean + invalidate by VA (dc civac) directly */
        KeInvalidateRangeAllCaches((UCHAR *)a->seg_va + (e[i].pa - a->seg_pa), (ULONG)e[i].bytes);
        KeMemoryBarrier();
    }
}

/* AVD-WDDM.md B1 part 2: node 1's memory services (agx_wavd.h struct agx_wavd_mm) */
static void agx_wddm_avd_mm_lock(void *ctx) { agx_wddm_mm_lock((AGX_ADAPTER *)ctx); }
static void agx_wddm_avd_mm_unlock(void *ctx) { agx_wddm_mm_unlock((AGX_ADAPTER *)ctx); }
static void agx_wddm_avd_cmo(void *ctx, uint64_t pa, uint64_t bytes)
{
    struct agx_vmap_ext e = {0}; /* nocpu must be 0: agx_wddm_cache_cb defers a nocpu extent (LazyInval bit 0), and this one is never deferred */

    e.va = 0;
    e.pa = pa;
    e.bytes = bytes;
    agx_wddm_cache_cb(ctx, &e, 1, 1); /* phase 1: now (never deferred) */
}
static BOOLEAN agx_wddm_avd_pa_write(void *ctx, uint64_t pa, const void *src, uint32_t n)
{
    struct agx_pamap pm;
    PVOID p;

    if (n == 0 || n > 64 || (pa & 0xfff) + n > 0x1000)
        return FALSE;
    p = agx_wddm_pa_ptr((AGX_ADAPTER *)ctx, pa, n, &pm);
    if (p == NULL)
        return FALSE;
    RtlCopyMemory(p, src, n);
    KeMemoryBarrier();
    KeInvalidateRangeAllCaches(p, n); /* clean to memory: the UMD may read it through an uncached view */
    KeMemoryBarrier();
    agx_wddm_pa_unmap(&pm);
    return TRUE;
}

/* PERF.md section 8: phase 2 of the cache hook = an invalidate that may wait: kept (one entry per extent, an equal one is not added twice) when CacheScope bit 2 holds and the adapter is render-only
 * (DisplayMode 0: no CPU read of a target by this driver). FALSE = not kept (switch off, or the list is full): the caller runs it now, like phase 1 */
static BOOLEAN agx_wddm_defer_add(AGX_ADAPTER *a, const struct agx_vmap_ext *e)
{
    KIRQL irql;
    BOOLEAN kept = FALSE;

    if (!(a->prm.cache_scope & 4u) || (a->prm.display_mode != 0 && !(a->prm.busy_cache & 2u) && !(a->prm.lazy_inval & 4u))) /* NP-S1 (LazyInval bit 2) = BusyCache bit 1; section 13 (BusyCache bit 1): the display copy cleans + invalidates the primary itself */
        return FALSE;
    KeAcquireSpinLock(&a->defer_lock, &irql);
    for (unsigned i = 0; i < a->defer_n && !kept; i++)
        kept = a->defer[i].pa == e->pa && a->defer[i].bytes == e->bytes && a->defer[i].va == e->va;
    if (!kept && a->defer_n < RTL_NUMBER_OF(a->defer)) {
        a->defer[a->defer_n++] = *e;
        kept = TRUE;
    }
    KeReleaseSpinLock(&a->defer_lock, irql);
    if (!kept)
        InterlockedIncrement(&a->defer_full);
    return kept;
}

static void agx_wddm_cache_cb(void *ctx, const struct agx_vmap_ext *e, unsigned n, int phase);

/* NP-S1: keep the invalidate of an extent of a CpuVisible 0 allocation as owed (LazyInval bit 0). TRUE = kept (or already kept): the caller skips it. FALSE = the list is full: the caller runs it now. */
static BOOLEAN agx_wddm_owed_add(AGX_ADAPTER *a, const struct agx_vmap_ext *e)
{
    KIRQL irql;
    BOOLEAN kept = FALSE;

    KeAcquireSpinLock(&a->defer_lock, &irql);
    for (unsigned i = 0; i < a->owed_n && !kept; i++)
        kept = a->owed[i].pa == e->pa && a->owed[i].bytes == e->bytes && a->owed[i].va == e->va;
    if (!kept && a->owed_n < RTL_NUMBER_OF(a->owed)) {
        a->owed[a->owed_n++] = *e;
        kept = TRUE;
    }
    KeReleaseSpinLock(&a->defer_lock, irql);
    if (kept)
        InterlockedIncrement(&a->owed_skips);
    else
        InterlockedIncrement(&a->owed_full);
    return kept;
}

/* NP-S1: run the owed invalidates that overlap the physical range [pa, pa + bytes) (bytes 0 = all of them). Entries run with nocpu cleared so the hook invalidates them (PASSIVE_LEVEL). Returns how many ran. */
static unsigned agx_wddm_owed_settle(AGX_ADAPTER *a, uint64_t pa, uint64_t bytes)
{
    struct agx_vmap_ext run[RTL_NUMBER_OF(((AGX_ADAPTER *)0)->owed)];
    unsigned n = 0;
    KIRQL irql;

    if (!(a->prm.lazy_inval & 1u))
        return 0;
    KeAcquireSpinLock(&a->defer_lock, &irql);
    for (unsigned i = 0; i < a->owed_n;) {
        const struct agx_vmap_ext *o = &a->owed[i];

        if (bytes == 0 || (o->pa < pa + bytes && pa < o->pa + o->bytes)) {
            run[n] = *o;
            run[n].nocpu = 0;
            n++;
            a->owed[i] = a->owed[--a->owed_n];
        } else {
            i++;
        }
    }
    KeReleaseSpinLock(&a->defer_lock, irql);
    if (n != 0) {
        agx_wddm_cache_cb(a, run, n, 1);
        InterlockedAdd(&a->owed_runs, (LONG)n);
    }
    return n;
}

/* PERF.md section 8: run every kept invalidate (PASSIVE_LEVEL). Returns how many extents ran. */
static unsigned agx_wddm_defer_settle(AGX_ADAPTER *a)
{
    struct agx_vmap_ext run[RTL_NUMBER_OF(((AGX_ADAPTER *)0)->defer)];
    unsigned n;
    KIRQL irql;

    InterlockedIncrement(&a->defer_settles);
    KeAcquireSpinLock(&a->defer_lock, &irql);
    n = a->defer_n;
    if (n != 0)
        RtlCopyMemory(run, a->defer, n * sizeof run[0]);
    a->defer_n = 0;
    KeReleaseSpinLock(&a->defer_lock, irql);
    if (n != 0) {
        agx_wddm_cache_cb(a, run, n, 1);
        InterlockedAdd(&a->defer_runs, (LONG)n);
    }
    return n;
}

/* NP-S1 (LazyInval bit 1): a paging FILL / TRANSFER / residency notice for the physical range [pa, pa + bytes) settles only the kept invalidates that overlap it (a FILL of a new 64 KB pool must not
 * invalidate the 31 MB primary: the kept target is not part of that operation and its settle comes with the CPU view or the display). The owed ones (LazyInval bit 0) overlapping it run as well.
 * Returns the number of extents run. With the bit clear, or no range, it is agx_wddm_defer_settle (+ nothing owed is touched). */
static unsigned agx_wddm_defer_settle_range(AGX_ADAPTER *a, BOOLEAN have, uint64_t pa, uint64_t bytes)
{
    struct agx_vmap_ext run[RTL_NUMBER_OF(((AGX_ADAPTER *)0)->defer)];
    unsigned n = 0;
    KIRQL irql;

    if (!(a->prm.lazy_inval & 2u) || !have || bytes == 0)
        return agx_wddm_defer_settle(a);
    InterlockedIncrement(&a->defer_settles);
    KeAcquireSpinLock(&a->defer_lock, &irql);
    for (unsigned i = 0; i < a->defer_n;) {
        const struct agx_vmap_ext *o = &a->defer[i];

        if (o->pa < pa + bytes && pa < o->pa + o->bytes) {
            run[n++] = *o;
            a->defer[i] = a->defer[--a->defer_n];
        } else {
            i++;
        }
    }
    KeReleaseSpinLock(&a->defer_lock, irql);
    if (n != 0) {
        agx_wddm_cache_cb(a, run, n, 1);
        InterlockedAdd(&a->defer_runs, (LONG)n);
    } else {
        InterlockedIncrement(&a->defer_range_skips);
    }
    n += agx_wddm_owed_settle(a, pa, bytes);
    return n;
}

/* D3D11-PATH D.15: one record into the SCV / completion ring (GPUDIAG prints the newest). Any thread, <= DISPATCH_LEVEL. */
static void agx_wddm_ev(AGX_ADAPTER *a, uint32_t kind, UINT fence, const void *ctx, uint64_t va, uint64_t pa, uint64_t val, uint32_t aux)
{
    struct agx_evrec e;

    e.ms = agx_wddm_now_ms();
    e.ctx = (uint64_t)(ULONG_PTR)ctx;
    e.va = va;
    e.pa = pa;
    e.val = val;
    e.seq = 0;
    e.kind = kind;
    e.fence = fence;
    e.aux = aux;
    agx_evring_put(&a->evr, (uint32_t)InterlockedIncrement(&a->evr_seq), &e);
}

/* D3D11-PATH D.15: the page of a completion word, mapped, with the caches of its first 16 bytes cleaned and invalidated so the cookie the UMD wrote through its own (possibly uncached) view is what is
 * read here, not a line this CPU fetched earlier through the cached kernel view. NULL when the page cannot be mapped. */
static volatile ULONGLONG *agx_wddm_compl_map(AGX_ADAPTER *a, uint64_t pa, struct agx_pamap *pm)
{
    volatile ULONGLONG *w = (volatile ULONGLONG *)agx_wddm_pa_ptr(a, pa, 16, pm);

    if (w != NULL) {
        KeMemoryBarrier();
        KeInvalidateRangeAllCaches((PVOID)w, 16);
        KeMemoryBarrier();
    }
    return w;
}

/* D3D11-PATH D.15: at CreateContext, where this context's word will go: its VA through the process's extents, the page, and the UMD's cookie read back from that page. Sampled (DWM makes ~25 contexts
 * a second); every outcome is also a ring record. A bad cookie here already says the KMD's view of the VA is not the UMD's buffer. */
static void agx_wddm_compl_probe(AGX_ADAPTER *a, AGX_CONTEXT *c)
{
    uint64_t pa = 0, ck = 0;
    int found = 0, mapped = 0;

    if (c->proc == NULL || c->proc->system || c->compl_va == 0) {
        agx_log_hot(&a->os.os, "agxkmd: CreateContext %p: no completion word buffer of its own (compl_va 0): the process word at AGX_COMPL_VA is used\n", (void *)c);
        return;
    }
    agx_wddm_mm_lock(a);
    found = agx_compl_locate(&c->proc->vm, c->compl_va, &pa);
    agx_wddm_mm_unlock(a);
    if (found) {
        struct agx_pamap pm;
        volatile ULONGLONG *w = agx_wddm_compl_map(a, pa, &pm);

        if (w != NULL) {
            mapped = 1;
            ck = w[AGX_COMPL_COOKIE_OFF / 8];
            agx_wddm_pa_unmap(&pm);
        }
    }
    agx_wddm_ev(a, AGX_EV_CTX, 0, c, c->compl_va, pa, ck, (uint32_t)(found ? (mapped ? (agx_compl_cookie_ok(c->compl_va, ck) ? 0 : 2) : 3) : 1));
    agx_log_hot(&a->os.os, "agxkmd: CreateContext %p process %p: completion word va 0x%llx -> pa 0x%llx, cookie 0x%llx (%s)\n", (void *)c, (void *)c->proc, (unsigned long long)c->compl_va,
                (unsigned long long)pa, (unsigned long long)ck, !found ? "NOT MAPPED yet" : !mapped ? "page not mappable" : agx_compl_cookie_ok(c->compl_va, ck) ? "ok: the UMD's page" : "BAD: not the UMD's page");
}

/* run5 / D3D11-PATH D.15: the completion word of a request of context c: the number of that context's requests that finished, at its own buffer's VA (compl_va), or, for a context without one (an
 * old UMD), the process's count at AGX_COMPL_VA as before 097. The page is found through the snapshot vm (the extents the job ran with); for an own buffer the UMD's cookie must be in it, else nothing
 * is written (a page the UMD does not read must never get the word: 095d). The PA written is logged next to the VA (the UMD logs the VA and its CPU view), and kept in the event ring. */
static void agx_wddm_compl_write(AGX_ADAPTER *a, AGX_CONTEXT *c, const struct agx_vmap *vm, UINT fence)
{
    AGX_PROCESS *p = c->proc;
    uint64_t pa = 0, va = 0, ck = 0, v;
    const char *why = "no extent holds the word's VA";

    v = agx_compl_next(c->compl_va, &c->compl_n, &p->compl_n, &va);
    if (agx_compl_locate(vm, va, &pa)) {
        struct agx_pamap pm;
        volatile ULONGLONG *w = agx_wddm_compl_map(a, pa, &pm);

        why = "its page could not be mapped";
        if (w != NULL) {
            ck = w[AGX_COMPL_COOKIE_OFF / 8];
            if (!agx_compl_cookie_ok(c->compl_va, ck)) {
                agx_wddm_pa_unmap(&pm);
                agx_wddm_ev(a, AGX_EV_COMPL_COOKIE, fence, c, va, pa, v, (uint32_t)ck);
                if (InterlockedIncrement(&a->compl_cookie_bad) <= 8)
                    agx_log(&a->os.os, "agxkmd: completion word %llu of context %p (fence %u) NOT written: va 0x%llx resolves to pa 0x%llx, whose cookie reads 0x%llx, not the UMD's 0x%llx: that is not "
                            "the page the UMD polls (D3D11-PATH D.15)\n", (unsigned long long)v, (void *)c, fence, (unsigned long long)va, (unsigned long long)pa, (unsigned long long)ck,
                            (unsigned long long)AGX_COMPL_COOKIE(va));
                agx_crumb("compl COOKIE fence %u ctx %p va %llx pa %llx read %llx n %llu", fence, c, (unsigned long long)va, (unsigned long long)pa, (unsigned long long)ck, (unsigned long long)v);
                return;
            }
            w[0] = v;
            KeMemoryBarrier();
            KeInvalidateRangeAllCaches((PVOID)w, 8); /* clean + invalidate: the word reaches memory, whatever attribute the UMD's view has */
            KeMemoryBarrier();
            agx_wddm_pa_unmap(&pm);
            c->compl_pa = pa;
            InterlockedIncrement(c->compl_va != 0 ? &a->compl_own : &a->compl_legacy);
            agx_wddm_ev(a, AGX_EV_COMPL, fence, c, va, pa, v, c->compl_va != 0 ? 1u : 0u);
            agx_crumb_hot("compl fence %u ctx %p va %llx pa %llx word %llu %s", fence, c, (unsigned long long)va, (unsigned long long)pa, (unsigned long long)v, c->compl_va != 0 ? "own" : "legacy");
            agx_log_hot(&a->os.os, "agxkmd: completion word of context %p (fence %u): %llu written at va 0x%llx = pa 0x%llx (%s)\n", (void *)c, fence, (unsigned long long)v, (unsigned long long)va,
                        (unsigned long long)pa, c->compl_va != 0 ? "its own buffer, cookie ok" : "the process word at AGX_COMPL_VA");
            return;
        }
    }
    /* D3D11-PATH D.13: the UMD did not map a completion buffer (or it is gone, or its page could not be mapped): its wait for this request ends only at its 10 s bound. Said, the first times. */
    agx_wddm_ev(a, AGX_EV_COMPL_MISS, fence, c, va, pa, v, vm->n);
    if (InterlockedIncrement(&a->compl_miss) <= 8)
        agx_log(&a->os.os, "agxkmd: completion word %llu of context %p (fence %u, va 0x%llx) NOT written: %s (%u extent(s) staged); the UMD waits 10 s for it\n", (unsigned long long)v, (void *)c, fence,
                (unsigned long long)va, why, vm->n);
    agx_crumb("compl miss: ctx %p fence %u va %llx n %llu pa %llx extents %u", c, fence, (unsigned long long)va, (unsigned long long)v, (unsigned long long)pa, vm->n);
}

/* D3D11-PATH D.13: a request refused before the core still finished as far as the UMD is concerned (dxgkrnl is told COMPLETED): its completion word advances, else the UMD waits 10 s and removes the
 * device. The submission thread only (a->sq_snap is its snapshot). */
static void agx_wddm_compl_refused(AGX_ADAPTER *a, AGX_CONTEXT *c, UINT fence, const char *why)
{
    AGX_PROCESS *p = c != NULL ? c->proc : NULL;

    if (p == NULL || p->system)
        return;
    agx_wddm_mm_lock(a);
    (void)agx_vmap_copy(&a->sq_snap, &p->vm);
    agx_wddm_mm_unlock(a);
    agx_wddm_compl_write(a, c, &a->sq_snap, fence);
    InterlockedIncrement(&a->compl_refused);
    agx_wddm_ev(a, AGX_EV_COMPL_REFUSED, fence, c, c->compl_va, c->compl_pa, c->compl_va != 0 ? c->compl_n : p->compl_n, 0);
    agx_crumb("compl refused (%s): ctx %p fence %u word %llu", why, c, fence, (unsigned long long)(c->compl_va != 0 ? c->compl_n : p->compl_n));
}

/* one request through the core; the status is the core's */
static agx_status agx_wddm_run_req(AGX_ADAPTER *a, AGX_CONTEXT *c, UINT fence, struct agx_wddm_subreq *rq, BOOLEAN *hung, BOOLEAN *refused)
{
    agx_submit_limits lim;
    struct agx_gpu_submit_res res;
    agx_status st, cst;
    ULONG tries;
    const char *path = "render"; /* FAULTREC3 L5: which core path ran the request (compute or render), named on the status line */

    *hung = FALSE;
    *refused = FALSE;
    a->last_why = AGX_SUBMIT_WHY_NONE;
    a->last_new_faults = 0;
    a->last_user_fault = FALSE;
    if (a->prm.tdr_inject_hang && InterlockedCompareExchange(&a->tdr_inject_left, 1, 0) == 0) { /* M2R test hook (registry TdrInjectHang): once per boot, the request is not run and counts as hung */
        agx_log(&a->os.os, "agxkmd: TdrInjectHang: this request is NOT run, it is treated as a hung job (one shot)\n");
        *hung = TRUE;
        return AGX_ETIMEDOUT;
    }
    { /* TDRDISP test hook (runtime knob TestInject, one shot): 3 / 4 = 1 / 2 on the next submission of a process that is not dwm.exe (dwm's own device is then not the guilty one) */
        LONG ti = a->test_inject;

        if (ti >= 3 && c != NULL && c->proc != NULL && _stricmp(c->proc->img, "dwm.exe") == 0)
            ti = 0;
        else if (ti != 0)
            ti = InterlockedExchange(&a->test_inject, 0);
        if (ti == 3 || ti == 4) {
            agx_log(&a->os.os, "agxkmd: TestInject %ld: fence %u of %s\n", (long)ti, fence, c != NULL && c->proc != NULL && c->proc->img[0] ? c->proc->img : "(no image name)");
            ti -= 2;
        }
    switch (ti) {
    case 1:
        agx_log(&a->os.os, "agxkmd: TestInject 1: fence %u is NOT run, it is treated as a hung job (dxgkrnl's TDR follows)\n", fence);
        *hung = TRUE;
        return AGX_ETIMEDOUT;
    case 2: /* the state a job's GPU fault leaves (agx_gpu_submit.c, the type-4 branch): the device latched by this fault alone */
        agx_log(&a->os.os, "agxkmd: TestInject 2: fence %u is NOT run, it ends as a GPU fault latch (latch_fault)\n", fence);
        a->g.partial_latched = 1;
        a->g.latch_hung = 0;
        a->g.latch_fault = 1;
        a->last_why = AGX_SUBMIT_WHY_FAULT;
        agx_wddm_compl_refused(a, c, fence, "TestInject fault");
        *refused = TRUE;
        return AGX_EIO;
    case 5: /* SECS2: a synthetic S2-only latch (latch_pm, the kind a GPU-written S2+0x54 leaves): the worker's level-2 recovery must clear it; counts against the process's cap */
        agx_log(&a->os.os, "agxkmd: TestInject 5: fence %u is NOT run, it ends as a partial-render latch (latch_pm)\n", fence);
        a->g.partial_latched = 1;
        a->g.latch_hung = 0;
        a->g.latch_fault = 0;
        a->g.latch_pm = 1;
        a->last_why = AGX_SUBMIT_WHY_PARTIAL;
        if (c != NULL && c->proc != NULL)
            agx_latch_proc_note(&c->proc->latches, 1);
        agx_wddm_compl_refused(a, c, fence, "TestInject latch");
        *refused = TRUE;
        return AGX_EIO;
    default:
        break;
    }
    }
    if (c != NULL && c->proc != NULL && agx_latch_proc_refused(c->proc->latches)) { /* SECS2 F3: this process latched the device AGX_LATCH_PROC_CAP times: its submissions are refused until DestroyProcess */
        agx_wddm_compl_refused(a, c, fence, "latch cap");
        if (InterlockedIncrement(&a->lost_dropped) <= 4)
            agx_log(&a->os.os, "agxkmd: SECS2: process %s latched the device %u times: its submissions are refused until it is destroyed\n", c->proc->img[0] ? c->proc->img : "(no image name)", c->proc->latches);
        *refused = TRUE;
        return AGX_EPOLICY;
    }
    if (a->prm.refuse_submit && (ULONG)InterlockedIncrement(&a->refuse_seen) == a->prm.refuse_submit) { /* 026 test hook: refuse the Nth submission of the boot */
        agx_log(&a->os.os, "agxkmd: RefuseSubmit: submission %lu is refused on purpose (one shot)\n", a->prm.refuse_submit);
        agx_wddm_compl_refused(a, c, fence, "RefuseSubmit");
        *refused = TRUE;
        return AGX_EINVAL;
    }
    if (a->gpu_lost) { /* ICACHE.md: fail fast, never touch the firmware again: reported COMPLETED (a DMA_FAULTED here bugchecked 0x119 before, M2-PREP 31), the UMD's completion word advanced */
        agx_wddm_compl_refused(a, c, fence, "GPU lost");
        if (InterlockedIncrement(&a->lost_dropped) <= 4)
            agx_log(&a->os.os, "agxkmd: GPU LOST: a request is completed without running (%ld so far); the device is removed for the apps (CreateContext fails)\n", (long)a->lost_dropped);
        *refused = TRUE;
        return AGX_EPOLICY;
    }
    if (a->prm.tdr_guard) { /* TDR-0x116.md: one more hang would leave dxgkrnl's TDR history no spare (the next one is bugcheck 0x116 p4 0xd): nothing runs until the window frees */
        KIRQL tirql;
        uint64_t hold;
        unsigned recent;

        KeAcquireSpinLock(&a->tdrb_lock, &tirql);
        hold = agx_tdrb_hold_ms(&a->tdrb, agx_wddm_now_ms());
        recent = agx_tdrb_recent(&a->tdrb, agx_wddm_now_ms());
        KeReleaseSpinLock(&a->tdrb_lock, tirql);
        if (hold != 0) {
            agx_wddm_compl_refused(a, c, fence, "TDR budget");
            InterlockedIncrement(&a->tdrb_held);
            if (InterlockedIncrement(&a->tdrb_held_logged) <= 4)
                agx_log(&a->os.os, "agxkmd: TDR budget: fence %u completed without running (%u adapter reset(s) in the window, %u allowed; %llu ms until one leaves it; %ld held so far)\n", fence, recent,
                        agx_tdrb_allowed(&a->tdrb), (unsigned long long)hold, (long)a->tdrb_held);
            *refused = TRUE;
            return AGX_EPOLICY;
        }
        if (a->tdrb_held_logged != 0) { /* the window freed: say so once, the next hold logs again */
            agx_log(&a->os.os, "agxkmd: TDR budget: requests run again (%u adapter reset(s) in the window, %ld held in total)\n", recent, (long)a->tdrb_held);
            InterlockedExchange(&a->tdrb_held_logged, 0);
        }
    }
    if (c->proc == NULL || c->proc->system || c->rc == NULL) {
        agx_log(&a->os.os, "agx: submit: the context has no process / render instance (process %p, render instance %p)\n", c->proc, c->rc);
        agx_wddm_compl_refused(a, c, fence, "no render instance");
        *refused = TRUE;
        return AGX_EINVAL;
    }
    if (c->rc->ctx != c->proc->bound_ctx) { /* the process's mappings are in the tables of its FIRST context (AgxDdiCreateContext): a second context of the same process has none */
        agx_log(&a->os.os, "agx: submit refused: the context's instance (%u) is not the one the process's mappings live in (%u): one render context per process in M2\n", c->rc->ctx, c->proc->bound_ctx);
        agx_wddm_compl_refused(a, c, fence, "not the bound context");
        *refused = TRUE;
        return AGX_EPOLICY;
    }
    c->submits++; /* churn telemetry: a context that submits at least once is not one whose device died at creation */
    agx_wddm_mm_lock(a);
    if (agx_vmap_copy(&a->sq_snap, &c->proc->vm) != AGX_OK) /* agx-p1: n entries into the thread's own snapshot; no memory for a bigger one: nothing staged, the core refuses (WHY_STAGE) */
        agx_log(&a->os.os, "agx: submit: no memory for the snapshot of %u extent(s): the request is refused\n", c->proc->vm.n);
    agx_wddm_mm_unlock(a);
    for (tries = 0; !agx_wddm_gate_enter(a); tries++) { /* a context create / destroy holds the gate: a bounded wait (ms), not a sleep for an event: there is no event for it */
        LARGE_INTEGER d;

        if (tries > 2000 && (a->tdr_hold == 0 || tries > 30000)) { /* M2R: a reset (TDR) holds the gate for seconds: its request waits, it is aborted by the reset or runs after it */
            agx_log(&a->os.os, "agx: submit refused: the device gate was not free for %lu ms (tdr hold %ld)\n", (unsigned long)tries, (long)a->tdr_hold);
            agx_wddm_compl_refused(a, c, fence, "gate busy");
            *refused = TRUE;
            return AGX_EPOLICY;
        }
        d.QuadPart = -10000; /* 1 ms */
        (void)KeDelayExecutionThread(KernelMode, FALSE, &d);
    }
    cst = AGX_OK;
    if (a->prm.tlb_inv_all && a->os.os.tlbi_asid != NULL) { /* TLB.md discriminator: the whole TLB of the job's context, through TlbiMode's path, after the paging of the request and before its kick */
        if (a->prm.tlb_inv_all == 2) /* (b2): the record cycle of park / unpark (remove + TLBI, write + TLBI): what separate processes get between them */
            cst = agx_gpu_ctx_cycle(&a->g, c->rc->ctx);
        else
            (void)agx_tlbi_asid(&a->os.os, agx_uat_tlbi_asid_operand(c->rc->ctx));
        if (InterlockedIncrement(&a->tlbinv_logged) <= 4 || cst != AGX_OK)
            agx_log(&a->os.os, "agxkmd: TlbInvAll %lu: context %u %s before the job, status %d (mode %u; so far el1 %ld, el2 %ld, refused %ld)\n", a->prm.tlb_inv_all, c->rc->ctx,
                    a->prm.tlb_inv_all == 2 ? "record cycled" : "TLB invalidated", (int)cst, a->os.tlbi_eff, (long)a->os.tlbi_n_el1, (long)a->os.tlbi_n_el2, (long)a->os.tlbi_n_fail);
    }
    lim.user_va_min = AGX_WDDM_USER_VA_MIN;
    lim.user_va_max = AGX_WDDM_USER_VA_MAX;
    lim.usc_exec_base = c->usc_exec_base;
    lim.max_passes = AGX_SUBMIT_MAX_PASSES;
    lim.max_total_size = AGX_SUBMIT_PRIV_MAX;
    lim.flags = 0; /* never AGX_SUBMIT_LIM_REPLAY on the DDI path */
    a->g.s6.rfa_ok = agx_secnext_rfa_ok(c->proc != NULL, c->proc != NULL ? c->proc->img : NULL, c->proc == NULL || _stricmp(c->proc->img, "dwm.exe") == 0); /* SECNEXT: RFaultAttr attributes only a named non-dwm process (an empty name = no kill) */
    a->g.user_fault_off = (c->proc == NULL || _stricmp(c->proc->img, "dwm.exe") == 0) ? 1 : 0; /* FAULTREC2: a fault ends the wait (and kills the process) only for a known process that is not dwm.exe; else today's path */
    a->lat_enter = KeQueryPerformanceCounter(NULL).QuadPart;
    if (cst != AGX_OK) { /* TlbInvAll 2: the record could not be written again: not run, a refusal below (COMPLETED, the completion word advances) */
        RtlZeroMemory(&res, sizeof res);
        res.why = AGX_SUBMIT_WHY_NOT_READY;
        st = AGX_EPOLICY;
        path = "none";
    } else if (rq->len >= sizeof(agx_submit_hdr) && (((const agx_submit_hdr *)rq->blob)->flags & AGX_SUBMIT_FLAGS_COMPUTE)) { /* COMPUTE.md: one compute launch, same refused / hung / faulted reporting below */
        path = "compute";
        st = agx_gpu_submit_compute_proc(&a->g, c->rc, &a->sq_snap, agx_wddm_cache_cb, a, rq->blob, rq->len, &lim, AGX_WDDM_SUBMIT_MS, &res);
    } else
        st = agx_gpu_submit_render_proc(&a->g, c->rc, &a->sq_snap, agx_wddm_cache_cb, a, rq->blob, rq->len, &lim, AGX_WDDM_SUBMIT_MS, &res);
    a->lat_ret = KeQueryPerformanceCounter(NULL).QuadPart;
    agx_wddm_fw_crash_lost(a, "submit"); /* SECRF F1 */
    if (c->proc != NULL)
        agx_latch_proc_note(&c->proc->latches, res.latched_now); /* SECS2 F3 */
    if (res.user_fault && c->proc != NULL) { /* FAULTREC: a GPU page fault attributed to this submitter's context (no type-4 event, no stamps): that process is refused from now on (the cap), the job is reported
                                              * like a fault (COMPLETED, below), the worker's level-2 recovery follows; no hang, no dxgkrnl TDR, other processes go on */
        c->proc->latches = AGX_LATCH_PROC_CAP;
        InterlockedIncrement(&a->user_fault_kills);
        agx_log(&a->os.os, "agxkmd: FAULTREC: process %s killed for a GPU page fault in its context (fence %u): its submissions are refused until it is destroyed; no TDR\n", c->proc->img[0] ? c->proc->img : "(no image name)", fence);
    }
    a->lat_job = res.job;
    a->lat_c0k0 = res.c0_k0;
    a->lat_c0k1 = res.c0_k1;
    a->lat_c1k0 = res.c1_k0;
    a->lat_c1k1 = res.c1_k1;
    a->lat_c0b = res.c0_bytes;
    a->lat_c1b = res.c1_bytes;
    a->lat_scoped = res.scoped;
    a->lat_recs = res.passes;
    a->lat_ick0 = a->g.ic_k0;
    a->lat_ick1 = a->g.ic_k1;
    a->lat_deferred = res.deferred;
    if (a->g.perf_ledger) { /* NATIVE-PERF S0: the kick record of THIS job, taken under the gate (the next job overwrites a->g.kl); lat_* above are this request's */
        a->pl_kl = a->g.kl;
        a->pl_kl_new = a->g.kl.jobs != a->pl_kl_jobs;
        a->pl_kl_jobs = a->g.kl.jobs;
        InterlockedExchange(&a->lat_fresh, 1);
    }
    agx_wddm_gate_leave(a);
    *hung = st == AGX_ETIMEDOUT && res.why == AGX_SUBMIT_WHY_HUNG;
    /* 026: a request the core refused BEFORE anything reached the GPU (validator, ranges, staging, no memory, not ready) is not a GPU fault: reporting it as DMA_FAULTED made dxgkrnl bugcheck 0x119 (arg1 0xD)
     * (M2-PREP 31). It is reported as completed (the job did not run, the completion word still advances so the UMD does not wait for its timeout) and logged as REFUSED. */
    if (st != AGX_OK && !*hung && (res.why == AGX_SUBMIT_WHY_NOT_READY || res.why == AGX_SUBMIT_WHY_NOMEM || res.why == AGX_SUBMIT_WHY_BLOB || res.why == AGX_SUBMIT_WHY_NO_CONTEXT ||
                                    res.why == AGX_SUBMIT_WHY_RANGE || res.why == AGX_SUBMIT_WHY_GROW || res.why == AGX_SUBMIT_WHY_TARGET || res.why == AGX_SUBMIT_WHY_STAGE))
        *refused = TRUE;
    if (!*hung)
        agx_wddm_compl_write(a, c, &a->sq_snap, fence);
    a->last_why = res.why;                 /* TLB.md section 7: what the report rule of agx_wddm_sq_thread looks at */
    a->last_vstatus = res.vstatus;
    a->last_failed_pass = res.failed_pass;
    a->last_new_faults = res.job.new_faults;
    a->last_user_fault = res.user_fault ? TRUE : FALSE;
    if (st == AGX_OK)
        agx_log_hot(&a->os.os, "agx: submit: status %d, why %d, %u of %u pass(es) done (%u extents staged)\n", (int)st, (int)res.why, res.passes_done, res.passes, a->sq_snap.n); /* 090: per submission */
    else
        agx_log(&a->os.os, "agx: submit: status %d, why %d, %u of %u pass(es) done (%u extents staged) path=%s\n", (int)st, (int)res.why, res.passes_done, res.passes, a->sq_snap.n, path); /* FAULTREC3 L5 */
    return st;
}

/* GPUFLOOR: write the run-time floor (floor != 0 or the knob is back at 0 after a write) and / or the FA block, then log the P-state and the requester-9 / FA words (K4). The caller holds the job mutex
 * (a knob) or is StartDevice. With every knob 0 and nothing written before, nothing is written and nothing is logged. */
static void agx_wddm_gf_apply(AGX_ADAPTER *a, const char *why, int floor, int fa)
{
    struct agx_gf_probe p;
    uint32_t b[2] = {0, 0}, w = 0xffffffffu;
    unsigned fst = 2;
    int wrote = 0;

    if (floor && (a->g.perf_floor_rt != 0 || a->gf_floor_written)) {
        w = agx_gpu_perf_floor_rt(&a->g, a->g.perf_floor_rt, b);
        a->gf_floor_written = a->g.perf_floor_rt != 0;
        wrote = 1;
    }
    if (fa) {
        fst = agx_gpu_fa_override(&a->g);
        wrote |= fst == 1;
    }
    if (!wrote)
        return;
    agx_log(&a->os.os, "agxkmd: GPUFLOOR (%s): PerfFloorRt %lu -> cfg+0xec %d (before: cfg+0xe8 %u +0xec %u); FA override IdleTol %lu TimerUs %lu Fixed %lu: %s\n", why, (unsigned long)a->g.perf_floor_rt,
            w == 0xffffffffu ? -1 : (int)w, (unsigned)b[0], (unsigned)b[1], (unsigned long)a->g.fa_idle_tol, (unsigned long)a->g.fa_timer_us, (unsigned long)a->g.fa_fixed,
            fst == 0 ? "NOT written (blocks not mapped)" : fst == 1 ? "region block written, reload word last" : "not asked");
    if (agx_gpu_floor_probe(&a->g, &p))
        agx_log(&a->os.os, "agxkmd: GPUFLOOR probe: PB+0x38 %u (P-state) PB+0x22cc %u +0x22d0 %u +0x22c4 %u +0x22b8 %u; req0 PB+0xbd4 %u +0xbd8 %u; FA en %u demand %u xfer %u c91 %u; cfg e8 %u ec %u 30 %u 9c %u; region 680 %u 6a0 %u (GFX1 reads the floor at its next requester-9 tick, the FA block at the next FA tick)\n",
                (unsigned)p.pb38, (unsigned)p.pb22cc, (unsigned)p.pb22d0, (unsigned)p.pb22c4, (unsigned)p.pb22b8, (unsigned)p.pb_bd4, (unsigned)p.pb_bd8, (unsigned)p.pb_fa_en, (unsigned)p.pb_fa_dem,
                (unsigned)p.pb_fa_xfer, (unsigned)p.pb_c91, (unsigned)p.cfg_e8, (unsigned)p.cfg_ec, (unsigned)p.cfg_30, (unsigned)p.cfg_9c, (unsigned)p.r680, (unsigned)p.r6a0);
}

/* BURSTFLOOR K3: act of core/agx_burstfloor.h at a job start / an empty queue. Only the submission thread calls it (the state is its own); the word goes through the GPUFLOOR writer. A constant
 * PerfFloorRt wins: a RAISE is never asked for then (job_start), a DROP must not write 0 over it. Logs the transitions with PerfLedger. */
static void agx_wddm_bf_do(AGX_ADAPTER *a, unsigned act, const char *why)
{
    uint32_t b[2] = {0, 0}, w;
    const uint32_t want = act == AGX_BF_RAISE ? a->bf.floor : 0;

    if (act == AGX_BF_NONE)
        return;
    if (act == AGX_BF_DROP && a->g.perf_floor_rt != 0)
        return; /* the constant floor owns cfg+0xec */
    w = agx_gpu_perf_floor_rt(&a->g, want, b);
    a->gf_floor_written = act == AGX_BF_RAISE || a->g.perf_floor_rt != 0;
    if (a->g.perf_ledger)
        agx_log(&a->os.os, "agxkmd: PL burst v1 t=%llu %s%s P%u cfg+0xec %u -> %d hold %u ms raises %u drops %u\n", (unsigned long long)agx_wddm_now_ms(), act == AGX_BF_RAISE ? "RAISE" : "DROP", why, (unsigned)want,
                (unsigned)b[1], w == 0xffffffffu ? -1 : (int)w, (unsigned)agx_bf_hold(a->g.burst_hold_ms), (unsigned)a->bf.n_raise, (unsigned)a->bf.n_drop);
}

/* before a job with a blob: nothing but loads while the floor is raised at the knob's level */
static void agx_wddm_bf_job(AGX_ADAPTER *a)
{
    if (a->bf_reset && InterlockedExchange(&a->bf_reset, 0) != 0)
        a->bf.raised = 0; /* a PerfFloorRt write / a recovery owned cfg+0xec in between: raise again if still wanted */
    agx_wddm_bf_do(a, agx_bf_job_start(&a->bf, a->g.burst_floor, a->g.perf_floor_rt), "");
}

/* the queue ran empty: drop after the hold. GPUBURST-REVIEW: bf_reset is NOT consumed here. Forgetting `raised` at an empty queue left cfg+0xec at the burst level with no drop ever coming
 * (a fault recovery runs between requests and does not touch cfg+0xec; a PerfFloorRt 0 write racing a RAISE): a hot idle until the next job, forever with BurstFloor 0. The drop below writes 0 (never
 * over a constant PerfFloorRt, agx_wddm_bf_do); the flag is left for the next job, which then raises again with a write */
static void agx_wddm_bf_idle(AGX_ADAPTER *a)
{
    agx_wddm_bf_do(a, agx_bf_queue_empty(&a->bf, a->g.burst_floor, a->g.burst_hold_ms, agx_wddm_now_ms()), "");
}

/* PERF.md section 10: the perf switches at StartDevice (BOOT and ATTACH). Every one 0 = nothing written. */
static void agx_wddm_perf_start(AGX_ADAPTER *a)
{
    uint32_t got = 0;
    agx_status st;

    RtlZeroMemory(&a->pm, sizeof a->pm);
    a->perf_last_state = 0xffffffffu;
    {
        uint32_t live30 = 0;
        _Bool mm = 0;

        if (agx_gpu_idle_live_sync(&a->g, &live30, &mm)) /* GPUFLOOR K8: IdleOffLive 1 */
            agx_log(&a->os.os, "agxkmd: GPUFLOOR IdleOffLive: live cfg+0x30 = %u, pwr_idle_off %u%s\n", (unsigned)live30, (unsigned)a->g.fw.params.pwr_idle_off,
                    mm ? " (DIFFERS from the boot word: the live word wins, G-window reads follow PB+0x38)" : " (agrees with the boot word)");
    }
    { /* GPUFLOOR-REVIEW: an ATTACH inherits cfg+0xec from the instance before (a dev KMD that set PerfFloorRt): a stale non-zero word is written back to the knob's value (0 = no floor).
       * The init image never writes cfg+0xec, so on a BOOT and after every KMD without the knob the word is 0 and nothing is written */
        const uint8_t *cfg = (const uint8_t *)a->g.fw.res[AGX_FWRES_CFG].va;

        a->gf_floor_written = FALSE;
        if (cfg != NULL) {
            agx_dcache_clean(a->g.dev.os, cfg + (AGX_DVFS_CFG_DL_XFER & ~63u), 64);
            a->gf_floor_written = agx_dvfs_get32(cfg, AGX_DVFS_CFG_DL_XFER) != 0;
        }
    }
    agx_wddm_gf_apply(a, "StartDevice", 1, 1);
    agx_log(&a->os.os, "agxkmd: PERF.md section 10: PerfLog %lu, PerfCap %lu, PerfTempC %lu, PerfFloor %lu (%s), PerfAfr %lu, PerfPin %lu, PerfFwUtil %lu\n", a->prm.perf_log, a->prm.perf_cap, a->prm.perf_temp_c,
            a->prm.perf_floor, a->prm.perf_floor == 0 ? "off" : a->life.attached ? "NOT applied: ATTACH to a live firmware, the floor is an init word (reboot Windows)" : "in the init image",
            a->prm.perf_afr, a->prm.perf_pin, a->prm.perf_fwutil);
    if (a->prm.perf_cap != 0) {
        a->pm.tcap = agx_gpu_perf_cap(&a->g, (uint32_t)a->prm.perf_cap);
        agx_log(&a->os.os, "agxkmd: PerfCap: cfg+0x9c = %u00 (state cap %u)\n", (unsigned)a->pm.tcap, (unsigned)a->pm.tcap);
    }
    if (a->prm.perf_afr != 0) {
        st = agx_gpu_perf_hw_set(&a->g, AGX_PERFMON_G_AFR, (uint32_t)a->prm.perf_afr, &got);
        agx_log(&a->os.os, "agxkmd: PerfAfr: G+0xd06160 = 0x%x: status %d, reads state %u\n", (unsigned)(a->prm.perf_afr | 0x10u), (int)st, (unsigned)got);
    }
    {
        uint32_t b[3] = {0, 0, 0};
        uint8_t *cfg = (uint8_t *)a->g.fw.res[AGX_FWRES_CFG].va;

        if (cfg != NULL && (a->prm.perf_demand != 0 || a->prm.perf_util_tgt != 0 || agx_dvfs_get32(cfg, 0xa8u) != 0 || agx_dvfs_get32(cfg, 0xb0u) != 0)) {
            _Bool ok = agx_gpu_perf_util_cfg(&a->g, (uint32_t)a->prm.perf_util_tgt, (uint32_t)a->prm.perf_demand, b);

            agx_log(&a->os.os, "agxkmd: PerfDemand %lu PerfUtilTgt %lu: %s (before: cfg+0xa8 %u cfg+0xb0 %u PB+0xbd8 %u; GFX1 reloads at its next tick)\n", a->prm.perf_demand, a->prm.perf_util_tgt,
                    ok ? "cfg+0xa8 / +0xb0 written, reload byte set" : "NOT written (blocks not mapped)", (unsigned)b[0], (unsigned)b[1], (unsigned)b[2]);
        }
    }
    if (a->prm.perf_fwutil != 0) {
        uint32_t b[8], pz = agx_gpu_perf_fwutil(&a->g, b);

        if (pz == 0xffffffffu)
            agx_log(&a->os.os, "agxkmd: PerfFwUtil: NOT written (blocks not mapped)\n");
        else
            agx_log(&a->os.os, "agxkmd: PerfFwUtil: cfg+0x9e8 = the kext tunables (before %08x %08x %08x %08x %08x %08x %08x %08x); PB+0x44a0 %u: %s\n", (unsigned)b[0], (unsigned)b[1],
                    (unsigned)b[2], (unsigned)b[3], (unsigned)b[4], (unsigned)b[5], (unsigned)b[6], (unsigned)b[7], (unsigned)pz,
                    pz ? "the power-zone controller posts event 0x18: the monitor runs" : "no power zones: GFX1 never posts event 0x18, the monitor stays dormant (PERF.md 12.5)");
    }
    if (a->prm.perf_pin != 0) {
        if (a->pm.tcap != 0) { /* PERF.md 12.6: let GFX1 take its own state under the new cap first, or its state change overwrites the pin (059 cap1pin13) */
            uint32_t s1 = 0, ms = agx_gpu_perf_settle(&a->g, a->pm.tcap, 200, &s1);

            agx_log(&a->os.os, "agxkmd: PerfPin: firmware state %u after %u ms under the cap %u%s\n", (unsigned)s1, (unsigned)ms, (unsigned)a->pm.tcap, s1 > a->pm.tcap ? " (NOT settled: the pin may be overwritten)" : "");
        }
        st = agx_gpu_perf_hw_set(&a->g, AGX_PERFMON_G_PSTATE, (uint32_t)a->prm.perf_pin, &got);
        agx_log(&a->os.os, "agxkmd: PerfPin: G+0xd4c004 = 0x%x: status %d, reads state %u (bench only: the firmware controller does not see it)\n", (unsigned)(a->prm.perf_pin | 0x10u), (int)st,
                (unsigned)got);
    }
}

/* PERF.md section 10.10 (054): PerfTrace. A system thread wakes every PerfTrace ms (KeWaitForSingleObject on the stop event with a timeout) and reads the power block, the config words, the four GPU
 * registers (only while PB+0x38 != 0) and the SMC telemetry page, then writes one PTRA line (every 5th sample also a PTRB line with the residency counters and the config words). Read only:
 * no write to the firmware's blocks or the GPU. Stops after PerfTraceN samples or at StopDevice (agx_wddm_ptr_stop, before the poll timer and the detach). */
static KSTART_ROUTINE agx_wddm_ptr_thread;
/* the lines go to a file (C:\gb\agxptr.txt, overwritten at each start), not to the extended log: the per-job log lines fill the 256 KiB log within seconds of load (054 first run: 11 samples) */
static void agx_wddm_ptr_put(HANDLE f, const char *fmt, ...)
{
    char line[640];
    size_t len = 0;
    IO_STATUS_BLOCK io;
    va_list ap;

    va_start(ap, fmt);
    (void)RtlStringCbVPrintfA(line, sizeof line, fmt, ap); /* a truncated line is still written */
    va_end(ap);
    if (f == NULL || !NT_SUCCESS(RtlStringCbLengthA(line, sizeof line, &len)) || len == 0)
        return;
    (void)ZwWriteFile(f, NULL, NULL, NULL, &io, line, (ULONG)len, NULL, NULL);
}

static VOID agx_wddm_ptr_thread(PVOID ctx)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)ctx;
    LARGE_INTEGER to;
    const uint64_t t0 = agx_wddm_now_ms();
    uint32_t n = 0;
    HANDLE f = NULL;
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK io;
    NTSTATUS st;

    RtlInitUnicodeString(&path, L"\\??\\C:\\gb\\agxptr.txt");
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwCreateFile(&f, FILE_APPEND_DATA | SYNCHRONIZE, &oa, &io, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(st))
        f = NULL;
    agx_log(&a->os.os, "agxkmd: PTR file C:\\gb\\agxptr.txt: status 0x%lx\n", (unsigned long)st);
    to.QuadPart = -(LONGLONG)a->prm.perf_trace * 10000;
    while (f != NULL && n < a->prm.perf_trace_n && KeWaitForSingleObject(&a->ptr_stop, Executive, KernelMode, FALSE, &to) == STATUS_TIMEOUT) {
        struct agx_ptr_sample p;
        struct agx_smct_sample t;
        const uint32_t *w = p.pb;

        if (!agx_gpu_perf_trace(&a->g, &p))
            break;
        agx_wddm_telem_sample(a, &t);
        agx_wddm_ptr_put(f, "PTRA %u %I64u %ld | hw %x %x %x %x | t %lu %lu fan %lu %lu mw %lu %lu | %x %x %x %x %x %x %x %x %x %x %x %x %x | %x %x %x %x | %x %x %x %x %x %x %x %x | %x %x %x %x %x %x %x\r\n",
                (unsigned)n, (unsigned long long)(agx_wddm_now_ms() - t0), (long)a->ptr_jobs, p.hw[0], p.hw[1], p.hw[2], p.hw[3], (unsigned long)t.gpu_temp_dc, (unsigned long)t.cpu_temp_dc,
                (unsigned long)t.fan_rpm, (unsigned long)t.fan_max_rpm, (unsigned long)t.gpu_power_mw, (unsigned long)t.sys_power_mw, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10],
                w[11], w[12], w[13], w[14], w[15], w[16], w[17], w[18], w[19], w[20], w[21], w[22], w[23], w[24], w[25], w[26], w[27], w[28], w[29], w[30], w[31]);
        agx_wddm_ptr_put(f, "PTRB %u | x %x %x %x | res %x %x %x %x %x %x %x %x %x %x %x %x %x %x | cfg %x %x %x %x %x\r\n", (unsigned)n, p.x[0], p.x[1], p.x[2], p.res[0], p.res[1], p.res[2], p.res[3], p.res[4],
                p.res[5], p.res[6], p.res[7], p.res[8], p.res[9], p.res[10], p.res[11], p.res[12], p.res[13], p.cfg[0], p.cfg[1], p.cfg[2], p.cfg[3], p.cfg[4]);
        n++;
    }
    agx_wddm_ptr_put(f, "PTR end: %u samples\r\n", (unsigned)n);
    if (f != NULL)
        (void)ZwClose(f);
    agx_log(&a->os.os, "agxkmd: PTR end: %u samples\n", (unsigned)n);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static void agx_wddm_ptr_start(AGX_ADAPTER *a)
{
    HANDLE th = NULL;
    NTSTATUS st;

    a->ptr_thread = NULL;
    if (a->prm.perf_trace == 0)
        return;
    KeInitializeEvent(&a->ptr_stop, NotificationEvent, FALSE);
    st = PsCreateSystemThread(&th, THREAD_ALL_ACCESS, NULL, NULL, NULL, agx_wddm_ptr_thread, a);
    if (NT_SUCCESS(st)) {
        st = ObReferenceObjectByHandle(th, SYNCHRONIZE, *PsThreadType, KernelMode, (PVOID *)&a->ptr_thread, NULL);
        if (!NT_SUCCESS(st))
            a->ptr_thread = NULL; /* the thread still runs; without a reference it cannot be joined: tell it to stop at once */
        (void)ZwClose(th);
    }
    if (a->ptr_thread == NULL && NT_SUCCESS(st) == FALSE)
        KeSetEvent(&a->ptr_stop, IO_NO_INCREMENT, FALSE);
    agx_log(&a->os.os, "agxkmd: PERF.md section 10.10: PerfTrace %lu ms x %lu samples: %s (status 0x%lx)\n", a->prm.perf_trace, a->prm.perf_trace_n, a->ptr_thread != NULL ? "sampler running" : "NOT started", (unsigned long)st);
}

static void agx_wddm_ptr_stop(AGX_ADAPTER *a)
{
    if (a->ptr_thread == NULL)
        return;
    KeSetEvent(&a->ptr_stop, IO_NO_INCREMENT, FALSE);
    (void)KeWaitForSingleObject(a->ptr_thread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(a->ptr_thread);
    a->ptr_thread = NULL;
}

/* PERF.md section 10: after each completed submission (sq thread, PASSIVE_LEVEL): the thermal back-off every 500 ms, and the read-out line */
static void agx_wddm_perf_job(AGX_ADAPTER *a, UINT fence)
{
    struct agx_perf_sample s;
    struct agx_smct_sample t;
    const uint32_t top = a->g.fw.params.pwr.max_state ? a->g.fw.params.pwr.max_state : 13u;
    uint32_t mhz = 0;
    int line;

    InterlockedIncrement(&a->ptr_jobs);
    if (!a->prm.perf_log && !a->prm.perf_temp_c)
        return;
    RtlZeroMemory(&t, sizeof t);
    if (a->prm.perf_temp_c != 0) {
        const uint64_t now = agx_wddm_now_ms();

        if (now >= a->pm.t_next_ms) {
            uint32_t c0 = a->pm.tcap ? a->pm.tcap : top, c1;

            a->pm.t_next_ms = now + AGX_PERFMON_TCAP_MS;
            agx_wddm_telem_sample(a, &t);
            c1 = agx_perfmon_tcap_step(c0, a->prm.perf_cap ? (uint32_t)a->prm.perf_cap : top, t.gpu_temp_dc, (uint32_t)a->prm.perf_temp_c);
            if (c1 != c0 || a->pm.tcap == 0) {
                a->pm.tcap = agx_gpu_perf_cap(&a->g, c1);
                if (c1 != c0)
                    agx_log(&a->os.os, "agxkmd: PerfTempC: gpu %lu dC (limit %lu C): cap %u -> %u\n", (unsigned long)t.gpu_temp_dc, a->prm.perf_temp_c, (unsigned)c0, (unsigned)a->pm.tcap);
            }
        }
    }
    if (!a->prm.perf_log || !agx_gpu_perf_sample(&a->g, &s, 1))
        return;
    line = agx_perfmon_add(&a->pm, &s);
    if (!line)
        return;
    if (t.gpu_temp_dc == 0)
        agx_wddm_telem_sample(a, &t);
    if (a->g.fw.params.perf_n != 0 && s.cur < a->g.fw.params.perf_n && s.cur < 16)
        mhz = a->g.fw.params.perf_mhz[s.cur];
    agx_log(&a->os.os, "agxkmd: PERF10 fence %u job %llu: state %u (%u MHz) hw %d afr %u hw %d | target %u limiter %u util in %u filt %u.%02u out %u.%02u | cap %u floor %u | gpu %lu dC %lu mW | jobs P1 %u P4-9 %u P10-12 %u P13 %u max %u\n",
            fence, (unsigned long long)a->pm.n, (unsigned)s.cur, (unsigned)mhz, s.hw_state == AGX_PERFMON_NA ? -1 : (int)s.hw_state, (unsigned)s.afr, s.hw_afr == AGX_PERFMON_NA ? -1 : (int)s.hw_afr,
            (unsigned)s.target, (unsigned)s.limiter, (unsigned)s.util_in, (unsigned)(s.util_filt_c / 100), (unsigned)(s.util_filt_c % 100), (unsigned)(s.util_out_c / 100), (unsigned)(s.util_out_c % 100),
            (unsigned)s.cap, (unsigned)s.floor, (unsigned long)t.gpu_temp_dc, (unsigned long)t.gpu_power_mw, (unsigned)a->pm.jobs[1],
            (unsigned)(a->pm.jobs[4] + a->pm.jobs[5] + a->pm.jobs[6] + a->pm.jobs[7] + a->pm.jobs[8] + a->pm.jobs[9]), (unsigned)(a->pm.jobs[10] + a->pm.jobs[11] + a->pm.jobs[12]),
            (unsigned)a->pm.jobs[13], (unsigned)a->pm.max_cur);
}

/* 028 latency instrumentation: one line per completed submission, microseconds from QPC (and the core's own ticks: the same counter, agx_os_wdm_now_ticks) */
static void agx_wddm_lat_log(AGX_ADAPTER *a, UINT fence)
{
    LARGE_INTEGER hz;
    LONGLONG f;
    const struct agx_gpu_job_res *j = &a->lat_job;

    (void)KeQueryPerformanceCounter(&hz);
    f = hz.QuadPart / 1000000;
    if (f == 0)
        f = 1;
    if (a->prm.lat_log == 0 || InterlockedIncrement(&a->lat_logged) > 400)
        return;
    if (a->g.compl_mode) {
        const struct agx_compl_stats *c = &a->g.cstat;

        agx_log(&a->os.os, "agxkmd: CMODE waits %u woken %u timeouts %u done-after-wake %u done-after-timeout %u guard skips %u spins %u\n", c->waits, c->woken, c->timeouts, c->done_after_wake,
                c->done_after_timeout, c->guard_skips, c->guard_spins);
    }
    agx_log(&a->os.os, "agxkmd: LAT fence %u us: ddi->thread %lld, thread->core %lld, core->kick %lld, kick->stamps %lld (%u ms loop), stamps->t4end %lld (%u ms t4), t4end->jobend %lld, jobend->ret %lld, ret->report %lld, report %lld, total %lld\n",
            fence, (a->lat_thr - a->t_ddi) / f, (a->lat_enter - a->lat_thr) / f, ((LONGLONG)j->k0 - a->lat_enter) / f, ((LONGLONG)j->k1 - (LONGLONG)j->k0) / f, (unsigned)j->steps, ((LONGLONG)j->k2 - (LONGLONG)j->k1) / f,
            (unsigned)j->t4_steps, ((LONGLONG)j->k3 - (LONGLONG)j->k2) / f, (a->lat_ret - (LONGLONG)j->k3) / f, (a->lat_rep0 - a->lat_ret) / f, (a->lat_rep1 - a->lat_rep0) / f, (a->lat_rep1 - a->t_ddi) / f);
    /* PERF.md: the stages inside core->kick and jobend->ret (render), and the cache phases of compute (whose k stamps are 0): us and KiB handed to the cache hook */
    agx_log(&a->os.os, "agxkmd: LAT2 fence %u us: enter->cache0 %lld, cache0 %lld (%llu KiB), cache0->prepare %lld, prepare %lld, cache1 %lld (%llu KiB), cache1->ret %lld, scoped %u, records %u, icache %lld, deferred %u, settles %ld runs %ld full %ld pbskip %ld, lazy owed %ld run %ld full %ld rangeskip %ld\n", fence,
            a->lat_c0k0 ? ((LONGLONG)a->lat_c0k0 - a->lat_enter) / f : -1, a->lat_c0k0 ? ((LONGLONG)a->lat_c0k1 - (LONGLONG)a->lat_c0k0) / f : -1, (unsigned long long)(a->lat_c0b >> 10),
            a->lat_c0k1 && j->kp ? ((LONGLONG)j->kp - (LONGLONG)a->lat_c0k1) / f : -1, j->kp ? ((LONGLONG)j->k0 - (LONGLONG)j->kp) / f : -1,
            a->lat_c1k0 ? ((LONGLONG)a->lat_c1k1 - (LONGLONG)a->lat_c1k0) / f : -1, (unsigned long long)(a->lat_c1b >> 10), a->lat_c1k1 ? (a->lat_ret - (LONGLONG)a->lat_c1k1) / f : -1, (unsigned)a->lat_scoped, (unsigned)a->lat_recs,
            a->lat_ick0 ? ((LONGLONG)a->lat_ick1 - (LONGLONG)a->lat_ick0) / f : -1, (unsigned)a->lat_deferred, (long)a->defer_settles, (long)a->defer_runs, (long)a->defer_full, (long)a->defer_pb_skips, (long)a->owed_skips, (long)a->owed_runs, (long)a->owed_full, (long)a->defer_range_skips);
    if (a->g.kick_lat & 1u) { /* PERF.md section 9: the kick -> stamps split of this job's render pass (the last one when a submission has several) */
        const struct agx_kicklat *k = &a->g.kl;
        struct agx_kicklat_us o;

        agx_kicklat_split(k, (uint64_t)hz.QuadPart, &o);
        agx_log(&a->os.os, "agxkmd: LAT4 fence %u us: kick %lld, kick->ta_start %lld, ta %lld, ta->3d %lld, 3d %lld, end->isr %lld, isr->dpc %lld, dpc->seen %lld, end->seen %lld, kick->seen %lld, "
                "domain %s (stamp off %lld), found %u, pstate %u->%u, e71c %u->%u, irqs %u, dpcs %u, spin %u hit %u, once %u, ts %llu/%llu q %u/%u, near %llx/%llx, gap %lld period %lld busy %lld\n",
                fence, o.kick, o.kick_ta, o.ta, o.ta_3d, o.d3, o.end_isr, o.isr_dpc, o.dpc_done, o.end_done, o.total, o.domain_ok ? "ok" : "MISMATCH", o.stamp_off, (unsigned)k->found,
                (unsigned)k->pstate0, (unsigned)k->pstate1, (unsigned)k->e71c0, (unsigned)k->e71c1, (unsigned)k->nisr, (unsigned)k->ndpc, (unsigned)k->spin_us, (unsigned)k->spin_hit,
                (unsigned)k->once, (unsigned long long)k->ts[0], (unsigned long long)k->ts[1], (unsigned)k->q[0], (unsigned)k->q[1], (unsigned long long)k->near_rec0[0],
                (unsigned long long)k->near_rec0[1], o.gap, o.period, o.busy_pct);
        if (!o.domain_ok || k->found != (k->which == 2 ? 3u : 1u))
            agx_log(&a->os.os, "agxkmd: LAT4 raw: kick0 %llx gt0 %llx tlast %llx tlast_now %llx ta %llx-%llx 3d %llx-%llx isr0 %llx dpc0 %llx done %llx\n", (unsigned long long)k->kick0, (unsigned long long)k->gt0,
                    (unsigned long long)k->tlast, (unsigned long long)k->tlast_now, (unsigned long long)k->start[0], (unsigned long long)k->end[0], (unsigned long long)k->start[1],
                    (unsigned long long)k->end[1], (unsigned long long)k->isr[0], (unsigned long long)k->dpc[0], (unsigned long long)k->done);
    }
    if (a->g.kick_spin_us)
        agx_log(&a->os.os, "agxkmd: KICKSPIN hits %u misses %u (window %u us)\n", (unsigned)a->g.kick_spin_hits, (unsigned)a->g.kick_spin_miss, (unsigned)a->g.kick_spin_us);
}

static void agx_wddm_preempt_try(AGX_ADAPTER *a); /* M2R, defined after the submit DDI */

/* DISPLAY.md 8 (055): an empty submission queued for the fence order has no blob */
static void agx_wddm_blob_free(void *blob)
{
    if (blob != NULL)
        ExFreePoolWithTag(blob, AGX_WDDM_POOL_TAG);
}
/* TDRDISP: a GPU fault latches the device (agx_gpu_submit.c, the type-4 branch; g->latch_fault) and the faulted request is reported COMPLETED, so no TDR comes and nothing ever
 * cleared that latch: every later submission of every process (dwm too) was refused until the next boot, and the panel froze. The worker runs the TDR's level-2 recovery itself, between
 * requests (the faulted one is reported, the next one is not taken yet): the same agx_gpu_hang_recover, without tdr_hold and without aborting the queue (dxgkrnl resubmits nothing here).
 * A recovery that does not complete keeps the latch for the boot, as before (latch_fault is dropped so it is not retried after every request). */
static void agx_wddm_fault_recover(AGX_ADAPTER *a)
{
    struct agx_gpu_hang_res hr;
    ULONG tries;

    if (a->gpu_lost)
        return;
    for (tries = 0; !agx_wddm_gate_enter(a); tries++) {
        LARGE_INTEGER d;

        if (tries > AGX_WDDM_RECOVER_GATE_MS) {
            agx_log(&a->os.os, "agxkmd: fault recovery: the submit gate was not free after %u ms: tried again after the next request\n", (unsigned)AGX_WDDM_RECOVER_GATE_MS);
            return;
        }
        d.QuadPart = -10000; /* 1 ms: a bounded wait, the gate has no event */
        (void)KeDelayExecutionThread(KernelMode, FALSE, &d);
    }
    if (agx_gpu_latch_worker_owned(&a->g)) { /* SECS2: latch_fault and latch_pm */
        InterlockedExchange(&a->bf_reset, 1); /* BURSTFLOOR: a recovery may rewrite cfg: the next job raises again if wanted */
        agx_gpu_hang_recover(&a->g, &a->rpool, &hr);
        agx_wddm_fw_crash_lost(a, "fault recovery");
        InterlockedIncrement(&a->fault_recoveries);
        if (!hr.recovered)
            a->g.latch_fault = a->g.latch_pm = 0; /* the firmware is not healthy: the latch stays for the boot */
        agx_log(&a->os.os, "agxkmd: fault recovery #%ld: level-2 recovery %s (why %d, rc %d), latch %s\n", (long)a->fault_recoveries, hr.recovered ? "COMPLETE" : "FAILED", (int)hr.why, hr.rc,
                hr.latch_cleared ? "cleared: submissions run again" : "KEPT for this boot");
    }
    agx_wddm_gate_leave(a);
}

/* R29(b): the GPU-busy hint, from the submission thread only. start = a job is about to run, else the queue ran empty. Does nothing while GpuBusyHint is 0 (and sends the IDLE once after a runtime
 * set to 0); the monitor is probed once, a monitor without the call is never asked again. */
static void agx_wddm_gbh(AGX_ADAPTER *a, BOOLEAN start)
{
    unsigned op;

    if (!a->g.gpu_busy_hint) {
        if (a->gbh.busy && a->gbh_probe == 1) {
            op = agx_gbh_queue_empty(&a->gbh);
            if (op != AGX_GBH_NONE)
                (void)agx_os_wdm_gpu_busy_hvc(op);
        }
        return;
    }
    if (a->gbh_probe == 0) {
        uint64_t v = agx_os_wdm_gpu_busy_hvc(AGX_EL2_GPU_BUSY_OP_PROBE);

        a->gbh_probe = agx_gbh_probe_ok(v) ? 1 : 2;
        agx_log(&a->os.os, "agxkmd: R29(b): GpuBusyHint: the monitor %s (probe x0 = 0x%llx)\n", a->gbh_probe == 1 ? "answers the GPU-busy call, hints are sent" : "has no GPU-busy call (an image without MEMDVFS_GPU): nothing is sent", (unsigned long long)v);
    }
    if (a->gbh_probe != 1)
        return;
    op = start ? agx_gbh_job_start(&a->gbh, agx_wddm_now_ms()) : agx_gbh_queue_empty(&a->gbh);
    if (op != AGX_GBH_NONE)
        (void)agx_os_wdm_gpu_busy_hvc(op);
}

static KSTART_ROUTINE agx_wddm_sq_thread;
static VOID agx_wddm_sq_thread(PVOID Context)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)Context;
    KIRQL irql;

    for (;;) {
        {
            LARGE_INTEGER bt;
            const uint32_t wms = a->bf.raised ? agx_bf_wait_ms(&a->bf, a->g.burst_hold_ms, agx_wddm_now_ms()) : 0; /* BURSTFLOOR: sleep with a timeout only while the floor is raised */

            bt.QuadPart = -(LONGLONG)wms * 10000;
            (void)KeWaitForSingleObject(&a->sq_event, Executive, KernelMode, FALSE, wms != 0 ? &bt : NULL);
        }
        if (a->sq_stop)
            break;
        for (;;) {
            int idx;
            struct agx_subq_req rq = {0};
            agx_status st;
            enum agx_subq_report rep;
            BOOLEAN hung = FALSE, refused = FALSE;

            KeAcquireSpinLock(&a->sq_lock, &irql);
            idx = a->tdr_hold ? -1 : agx_subq_take(&a->sq, agx_wddm_now_ms()); /* M2R: nothing is taken while a reset runs (it aborts what is queued) */
            if (idx >= 0)
                rq = a->sq.r[idx];
            KeReleaseSpinLock(&a->sq_lock, irql);
            if (idx < 0) {
                agx_wddm_gbh(a, FALSE); /* R29(b): nothing queued, the GPU is idle as far as this thread knows */
                if (a->bf.raised)
                    agx_wddm_bf_idle(a); /* BURSTFLOOR: drop the floor after the hold (a knob back at 0 drops it at the next wake) */
                if (agx_gpu_latch_worker_owned(&a->g)) /* KMDLATCH K2: the poll DPC latched a parked firmware while the queue was empty */
                    agx_wddm_fault_recover(a);
                break;
            }
            a->lat_thr = KeQueryPerformanceCounter(NULL).QuadPart;
            InterlockedExchange(&a->lat_fresh, 0); /* NATIVE-PERF S0: set again only by a request that ran */
            if (rq.blob == NULL)
                st = AGX_OK; /* 055: an empty (system / GDI context) submission kept in fence order: no GPU work, reported now that everything before it was */
            else {
                if (a->g.burst_floor != 0 || a->bf.raised)
                    agx_wddm_bf_job(a); /* BURSTFLOOR: one write per burst, loads only while raised */
                agx_wddm_gbh(a, TRUE); /* R29(b): a job is about to run (a refused one costs at most one hint, the queue-empty IDLE follows) */
                st = agx_wddm_run_req(a, (AGX_CONTEXT *)rq.ctx, rq.fence, (struct agx_wddm_subreq *)rq.blob, &hung, &refused);
            }
            if (refused) {
                InterlockedIncrement(&a->refused_n);
                InterlockedExchange(&a->refused_last_fence, (LONG)rq.fence);
                InterlockedExchange(&a->refused_last_why, (LONG)a->last_why);
                if (a->last_why == AGX_SUBMIT_WHY_BLOB) { /* KREJ: the validator's class, kept per instance (the core's own line is not in the P-LOG tail) */
                    InterlockedIncrement(&a->refused_vstatus_n[(unsigned)a->last_vstatus < 32u ? (unsigned)a->last_vstatus : 31u]);
                    InterlockedExchange(&a->refused_last_vstatus, (LONG)a->last_vstatus);
                }
                if (a->last_why == AGX_SUBMIT_WHY_STAGE && InterlockedIncrement(&a->refused_stage_n) <= 4) {
                    unsigned nf = 0;
                    const size_t av = agx_os_wdm_pool_avail(&a->os, &nf);

                    agx_log(&a->os.os, "agxkmd: STALL.md: fence %u refused before the firmware (the process has no staged GPU mapping): the UMD's completion word cannot advance, its wait times out (10 s) and the "
                            "device is removed; this is NOT a GPU hang (no HUNG, no recovery). Pool: %llu KiB available (%u free extent(s)), %ld table-page refusal(s) this instance\n", rq.fence,
                            av == (size_t)-1 ? 0ull : (unsigned long long)(av >> 10), nf, (long)a->os.pool_full_n);
                }
                agx_log(&a->os.os, "agxkmd: REFUSED fence %u node %u engine %u (core status %d, why %d, vstatus %d %s, pass %u): the job was not run; reported to dxgkrnl as COMPLETED (a DMA_FAULTED would bugcheck 0x119)\n",
                        rq.fence, rq.node, rq.engine, (int)st, (int)a->last_why, (int)a->last_vstatus, a->last_why == AGX_SUBMIT_WHY_BLOB ? agx_submit_status_str(a->last_vstatus) : "-", a->last_failed_pass); /* the core's own "agx: submit: pass N refused: ..." line is not kept in the P-LOG tail (keep_prefix "agxkmd:"): the why is named here */
                st = AGX_OK;
            }
            if (hung) { /* M2R: the GPU is hung on this request. NOT reported: dxgkrnl's timeout detection decides (the preemption it asked for never completes while this slot is RUNNING) */
                KeAcquireSpinLock(&a->sq_lock, &irql);
                (void)agx_subq_mark_hung(&a->sq, idx);
                KeReleaseSpinLock(&a->sq_lock, irql);
                InterlockedExchange(&a->eng_hung, 1);
                agx_wddm_diag_capture(a, "hang", rq.fence, ((AGX_CONTEXT *)rq.ctx)->rc != NULL ? (int)((AGX_CONTEXT *)rq.ctx)->rc->slot : -1); /* hazard 13: the firmware side BEFORE any reset */
                agx_log(&a->os.os, "agxkmd: HUNG: fence %u node %u engine %u got no stamps (core status %d): not reported, waiting for dxgkrnl's TDR (QueryEngineStatus -> ResetEngine / ResetFromTimeout); backstop %u ms\n", rq.fence, rq.node, rq.engine,
                        (int)st, (unsigned)AGX_WDDM_WATCHDOG_MS);
                break;
            }
            /* PREEMPT-0x119.md: the slot stays DONE (agx_subq_preempt_blocked) until dxgkrnl has the report. Run 152 released it here, before the report: a PreemptCommand in that
             * window saw nothing running, reported DMA_PREEMPTED with the previous LastCompletedFenceId, dxgmms2 took this finished packet out of its ring as preempted, and the
             * DMA_COMPLETED below found an empty ring: bugcheck 0x119 P1 1 P2 = P3 = 0x4d8 */
            KeAcquireSpinLock(&a->sq_lock, &irql);
            rep = agx_subq_finish(&a->sq, idx, st);
            a->sq_rep = 1; /* 055: an empty submission arriving now must wait for this report */
            KeReleaseSpinLock(&a->sq_lock, irql);
            if (agx_subq_report_completes(rep)) {
                /* REFUSE-FENCE-0x119.md: a failed request (FAULTED: a type-4 GPU fault, a latch, a send / guard failure, a recovery that did not complete) is reported COMPLETED in fence order like
                 * a success. The old TLB.md section 7 rule "DMA_FAULTED for a decoded type-4 fault" bugchecked run 150 (0x119 P1 0xD P4 7): dxgmms2 28000 bugchecks on every DMA_FAULTED. The app
                 * sees a wrong picture (its completion word advanced in agx_wddm_run_req); the latch refuses the next jobs until the recovery. */
                if (rep == AGX_SQR_FAULTED) {
                    agx_log(&a->os.os, "agxkmd: FAILED fence %u node %u engine %u (core status %d, why %d, new faults %u): reported to dxgkrnl as COMPLETED (a DMA_FAULTED bugchecks 0x119 0xD)\n", rq.fence,
                            rq.node, rq.engine, (int)st, (int)a->last_why, (unsigned)a->last_new_faults);
                    if (a->last_new_faults != 0 || a->last_user_fault) /* run 150 left no trace of fence 7's fault: the firmware side of a type-4 fault is kept like a hang's (hazard 13) */
                        agx_wddm_diag_capture(a, "fault", rq.fence, ((AGX_CONTEXT *)rq.ctx)->rc != NULL ? (int)((AGX_CONTEXT *)rq.ctx)->rc->slot : -1);
                }
                (void)agx_dmafence_complete(&a->dmafence, rq.fence);
                a->lat_rep0 = KeQueryPerformanceCounter(NULL).QuadPart;
                agx_wddm_report(a, rq.fence, rq.node, rq.engine);
                a->lat_rep1 = KeQueryPerformanceCounter(NULL).QuadPart;
                if (rep == AGX_SQR_COMPLETED) {
                    agx_wddm_lat_log(a, rq.fence);
                    agx_wddm_perf_job(a, rq.fence);
                    if (!refused)
                        agx_wddm_pl_feed(a, (const AGX_CONTEXT *)rq.ctx); /* NATIVE-PERF S0 */
                }
            } else {
                agx_log(&a->os.os, "agxkmd: fence %u: the result (status %d) came after the watchdog reported it: dropped\n", rq.fence, (int)st);
            }
            KeAcquireSpinLock(&a->sq_lock, &irql);
            agx_subq_release(&a->sq, idx); /* after the report (PREEMPT-0x119.md) */
            a->sq_rep = 0;
            KeReleaseSpinLock(&a->sq_lock, irql);
            agx_wddm_blob_free(rq.blob);
            if (agx_gpu_latch_worker_owned(&a->g))
                agx_wddm_fault_recover(a);
            agx_wddm_preempt_try(a); /* M2R: a PreemptCommand waits for the engine to drain */
        }
    }
    agx_wddm_gbh(a, FALSE); /* R29(b): the thread ends (StopDevice): the monitor is not left holding a BUSY */
    if (a->bf.raised) /* BURSTFLOOR: the thread ends: no floor is left behind (stop_hw_locked also writes 0 when gf_floor_written) */
        agx_wddm_bf_do(a, agx_bf_queue_empty(&a->bf, 0, a->g.burst_hold_ms, agx_wddm_now_ms()), " (thread end)");
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* D3D11-PATH D.30: the stuck-entry watchdog (the 100 ms tick, DISPATCH_LEVEL). The oldest entry older than AGX_WDDM_STUCK_MS is named once per fence (log, crumb, event ring) with what it waits on;
 * THREAD (nothing runs, no reset) is unblocked by signalling the thread on every tick while it lasts, everything else is left to its owner (agx_subq_unblock_action). */
static void agx_wddm_sq_stuck_check(AGX_ADAPTER *a)
{
    enum agx_subq_wait why = AGX_SQW_NONE;
    uint32_t on = 0, fence = 0;
    uint64_t age = 0;
    void *ctx = NULL;
    BOOLEAN empty = FALSE;
    enum agx_subq_unblock act;
    int idx;

    KeAcquireSpinLockAtDpcLevel(&a->sq_lock);
    idx = agx_subq_stuck(&a->sq, agx_wddm_now_ms(), AGX_WDDM_STUCK_MS, a->tdr_hold != 0, &why, &on, &age);
    if (idx >= 0) {
        fence = a->sq.r[idx].fence;
        ctx = a->sq.r[idx].ctx;
        empty = a->sq.r[idx].blob == NULL ? TRUE : FALSE;
    }
    KeReleaseSpinLockFromDpcLevel(&a->sq_lock);
    if (idx < 0)
        return;
    act = agx_subq_unblock_action(why);
    if (act == AGX_SQU_KICK) {
        InterlockedIncrement(&a->sq_kick_n);
        (void)KeSetEvent(&a->sq_event, IO_NO_INCREMENT, FALSE);
    }
    if (InterlockedExchange(&a->sq_stuck_fence, (LONG)fence) == (LONG)fence && a->sq_stuck_why == (LONG)why)
        return; /* named already */
    InterlockedExchange(&a->sq_stuck_why, (LONG)why);
    InterlockedIncrement(&a->sq_stuck_n);
    agx_wddm_ev(a, AGX_EV_STUCK, fence, ctx, age, on, (uint64_t)why, (uint32_t)act);
    agx_crumb("queue STUCK fence %u ctx %p %s age %llu ms waits %s fence %u: %s", fence, ctx, empty ? "empty" : "render", (unsigned long long)age, agx_subq_wait_str(why), on,
              act == AGX_SQU_KICK ? "kicked" : "left");
    if (InterlockedIncrement(&a->sq_stuck_logged) <= 32)
        agx_log(&a->os.os, "agxkmd: queue STUCK: fence %u (%s, ctx %p) has waited %llu ms (limit %u) on %s (fence %u): %s\n", fence, empty ? "an empty fence-order entry" : "a render request", ctx,
                (unsigned long long)age, (unsigned)AGX_WDDM_STUCK_MS, agx_subq_wait_str(why), on,
                act == AGX_SQU_KICK ? "nothing runs and no reset holds it: the submission thread is signalled (unblocked)"
                : why == AGX_SQW_CORE ? "it runs in the core, whose own wait bounds it (AGX_WDDM_SUBMIT_MS); left"
                : why == AGX_SQW_RUNNING ? "behind the running request (one at a time, fence order); left"
                : why == AGX_SQW_HUNG ? "behind a hung request: dxgkrnl's TDR recovers it; left"
                : "an engine reset runs; left");
}

static KDEFERRED_ROUTINE agx_wddm_sq_watchdog;
static VOID agx_wddm_sq_watchdog(PKDPC Dpc, PVOID DeferredContext, PVOID SystemArgument1, PVOID SystemArgument2)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)DeferredContext;
    int idx;
    struct agx_subq_req rq = {0};

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);
    KeAcquireSpinLockAtDpcLevel(&a->sq_lock);
    idx = agx_subq_watchdog(&a->sq, agx_wddm_now_ms(), AGX_WDDM_WATCHDOG_MS);
    if (idx >= 0)
        rq = a->sq.r[idx];
    KeReleaseSpinLockFromDpcLevel(&a->sq_lock);
    agx_wddm_sq_stuck_check(a); /* D3D11-PATH D.30 */
    if (idx >= 0) {
        /* TLB.md section 7: no decoded GPU fault, so never DMA_FAULTED: the GPU is marked LOST (a core call stuck this long means the firmware is gone) and the fence is reported COMPLETED */
        InterlockedExchange(&a->gpu_lost, 1);
        agx_log(&a->os.os, "agxkmd: WATCHDOG: fence %u has run for more than %u ms (the core's call has not returned): the GPU is marked LOST, the fence is reported COMPLETED\n", rq.fence, (unsigned)AGX_WDDM_WATCHDOG_MS);
        (void)agx_dmafence_complete(&a->dmafence, rq.fence);
        agx_wddm_report(a, rq.fence, rq.node, rq.engine);
        if (rq.hung) { /* M2R: the thread is not in the core for it: the slot ended here, free it (the blob is non-paged, DISPATCH_LEVEL is fine) */
            KeAcquireSpinLockAtDpcLevel(&a->sq_lock);
            agx_wddm_blob_free(a->sq.r[idx].blob);
            agx_subq_release(&a->sq, idx);
            KeReleaseSpinLockFromDpcLevel(&a->sq_lock);
        }
    }
}

static NTSTATUS agx_wddm_sq_start(AGX_ADAPTER *a)
{
    HANDLE h = NULL;
    NTSTATUS st;
    LARGE_INTEGER due;

    if (InterlockedCompareExchange(&a->sq_state, 1, 0) != 0) { /* running, or another caller is starting it */
        while (a->sq_state == 1)
            YieldProcessor();
        return a->sq_state == 2 ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
    }
    agx_subq_init(&a->sq);
    KeInitializeSpinLock(&a->sq_lock);
    KeInitializeEvent(&a->sq_event, SynchronizationEvent, FALSE);
    KeInitializeTimerEx(&a->sq_timer, NotificationTimer);
    KeInitializeDpc(&a->sq_dpc, agx_wddm_sq_watchdog, a);
    a->sq_stop = 0;
    st = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, agx_wddm_sq_thread, a);
    if (NT_SUCCESS(st))
        st = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&a->sq_thread, NULL);
    if (h != NULL)
        (void)ZwClose(h);
    if (!NT_SUCCESS(st)) {
        agx_log(&a->os.os, "agxkmd: submission thread not started: 0x%08lx\n", (unsigned long)st);
        InterlockedExchange(&a->sq_state, 0);
        return st;
    }
    due.QuadPart = -(LONGLONG)AGX_WDDM_WATCHDOG_TICK_MS * 10000;
    (void)KeSetTimerEx(&a->sq_timer, due, AGX_WDDM_WATCHDOG_TICK_MS, &a->sq_dpc);
    InterlockedExchange(&a->sq_state, 2);
    agx_log(&a->os.os, "agxkmd: submission thread + watchdog started (watchdog %u ms, core wait %u ms)\n", (unsigned)AGX_WDDM_WATCHDOG_MS, (unsigned)AGX_WDDM_SUBMIT_MS);
    return STATUS_SUCCESS;
}

/* StopDevice / RemoveDevice / Unload (first thing of agx_wddm_stop_hw): stop the watchdog, the thread, drop what is queued (nothing is reported: the device is going away). Idempotent. */
static void agx_wddm_sq_stop(AGX_ADAPTER *a)
{
    int out[AGX_SUBQ_MAX];
    unsigned n;
    KIRQL irql;

    if (InterlockedCompareExchange(&a->sq_state, 2, 2) != 2)
        return;
    (void)KeCancelTimer(&a->sq_timer);
    KeFlushQueuedDpcs();
    InterlockedExchange(&a->sq_stop, 1);
    (void)KeSetEvent(&a->sq_event, IO_NO_INCREMENT, FALSE);
    (void)KeWaitForSingleObject(a->sq_thread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(a->sq_thread);
    a->sq_thread = NULL;
    KeAcquireSpinLock(&a->sq_lock, &irql);
    n = agx_subq_flush(&a->sq, out);
    for (unsigned i = 0; i < n; i++) {
        agx_wddm_blob_free(a->sq.r[out[i]].blob);
        agx_subq_release(&a->sq, out[i]);
    }
    KeReleaseSpinLock(&a->sq_lock, irql);
    InterlockedExchange(&a->sq_state, 0);
    agx_log(&a->os.os, "agxkmd: submission thread stopped: queued %llu ok %llu failed %llu watchdog %llu late %llu, %u dropped\n", (unsigned long long)a->sq.n_queued, (unsigned long long)a->sq.n_ok,
            (unsigned long long)a->sq.n_failed, (unsigned long long)a->sq.n_watchdog, (unsigned long long)a->sq.n_late, n);
}

/* D3D11-PATH D.13: a failing DdiSubmitCommandVirtual. dxgmms2 28000 VidSchiSendToExecutionQueue (rva 26cf0): VidSchMarkDeviceAsError(device, 0x13) and the packet's fence completed
 * (VidSchiCompletePendingCommandInNodeHwQueue), or bugcheck 0x119 arg1 2 for a device with flag bits 0x19. To the UMD this is a satisfied fence wait with its completion word still 0, then
 * DXGI_ERROR_DEVICE_REMOVED: before 095 none of these returns said anything. Always logged (the first 16, then counted) and crumbed. */
static NTSTATUS agx_wddm_scv_fail(AGX_ADAPTER *a, IN_CONST_PDXGKARG_SUBMITCOMMANDVIRTUAL sc, LONG why, const char *what, NTSTATUS st)
{
    const LONG n = InterlockedIncrement(&a->scv_err);

    InterlockedExchange(&a->scv_err_why, why);
    InterlockedExchange(&a->scv_err_st, (LONG)st);
    agx_wddm_ev(a, AGX_EV_SCV_FAIL, sc->SubmissionFenceId, sc->hContext, 0, (uint64_t)(ULONG)st, (uint64_t)sc->DmaBufferUmdPrivateDataSize, (uint32_t)why);
    agx_crumb("SCV FAIL fence %u why %ld (%s) st 0x%08lx umd %u priv %u", sc->SubmissionFenceId, (long)why, what, (unsigned long)st, sc->DmaBufferUmdPrivateDataSize, sc->DmaBufferPrivateDataSize);
    if (n <= 16)
        agx_log(&a->os.os, "agxkmd: SubmitCommandVirtual fence %u node %u REFUSED (0x%08lx): %s (umd private %u, private %u, max %u, ctx %p): dxgkrnl marks the device in error (0x13) and completes the "
                "fence, the UMD's completion word stays (D3D11-PATH D.13); %ld so far\n", sc->SubmissionFenceId, sc->NodeOrdinal, (unsigned long)st, what, sc->DmaBufferUmdPrivateDataSize,
                sc->DmaBufferPrivateDataSize, (unsigned)AGX_SUBMIT_PRIV_MAX, (void *)sc->hContext, (long)n);
    return st;
}

static NTSTATUS AgxDdiSubmitCommandVirtual(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SUBMITCOMMANDVIRTUAL pSubmitCommand)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;
    struct agx_wddm_subreq *rq;
    NTSTATUS st;
    KIRQL irql;
    int idx;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    InterlockedIncrement(&a->hl.submit); /* 090: the health line (every submission, the empty ones too) */
    InterlockedIncrement(&a->scv_n);
    {   /* D3D11-PATH D.13: every call leaves a crumb with what dxgkrnl handed over (sampled per kind; the first ones of a boot always) */
        const AGX_CONTEXT *cc = (const AGX_CONTEXT *)pSubmitCommand->hContext;

        agx_wddm_ev(a, cc != NULL && cc->rc != NULL ? AGX_EV_SCV : AGX_EV_SCV_EMPTY, pSubmitCommand->SubmissionFenceId, cc, cc != NULL ? cc->compl_va : 0, (uint64_t)(ULONG_PTR)(cc != NULL ? cc->proc : NULL),
                    pSubmitCommand->DmaBufferUmdPrivateDataSize, cc != NULL ? (uint32_t)cc->kind : 99u); /* D3D11-PATH D.15: the ring of its own (pa field = the process) */
        if (cc != NULL && cc->rc != NULL)
            agx_crumb_hot("SCV fence %u node %u eng %u ctx %p proc %p umd %u priv %u dma %llx+%u flags 0x%x", pSubmitCommand->SubmissionFenceId, pSubmitCommand->NodeOrdinal, pSubmitCommand->EngineOrdinal,
                          (void *)cc, (void *)cc->proc, pSubmitCommand->DmaBufferUmdPrivateDataSize, pSubmitCommand->DmaBufferPrivateDataSize, (unsigned long long)pSubmitCommand->DmaBufferVirtualAddress,
                          pSubmitCommand->DmaBufferSize, (unsigned)pSubmitCommand->Flags.Value);
        else
            agx_crumb_hot("SCV empty fence %u node %u ctx %p kind %u flags 0x%x", pSubmitCommand->SubmissionFenceId, pSubmitCommand->NodeOrdinal, (void *)cc, cc != NULL ? (unsigned)cc->kind : 99u,
                          (unsigned)pSubmitCommand->Flags.Value);
    }
    if (pSubmitCommand->hContext != NULL && ((AGX_CONTEXT *)pSubmitCommand->hContext)->kind == AGX_CTXK_AVD) /* AVD-WDDM.md B1: node 1 has its own queue and fences */
        return agx_wavd_submit(a->avd, pSubmitCommand->SubmissionFenceId, pSubmitCommand->NodeOrdinal, pSubmitCommand->EngineOrdinal, pSubmitCommand->pDmaBufferPrivateData,
                               pSubmitCommand->DmaBufferUmdPrivateDataSize,
                               ((AGX_CONTEXT *)pSubmitCommand->hContext)->proc != NULL ? ((AGX_CONTEXT *)pSubmitCommand->hContext)->proc->avd : NULL); /* B1 part 2: the process's mirror */
    if (pSubmitCommand->hContext != NULL && ((AGX_CONTEXT *)pSubmitCommand->hContext)->rc == NULL) { /* the system context's (paging) buffer: no GPU work */
        const AGX_CONTEXT *cc = (const AGX_CONTEXT *)pSubmitCommand->hContext;

        InterlockedIncrement(&a->scv_empty);
        if (cc->kind == AGX_CTXK_USER && InterlockedIncrement(&a->scv_orphan) <= 8) /* its device or process was destroyed first (agx_wddm_ctx_orphans): nothing runs, the UMD's completion word stays */
            agx_log(&a->os.os, "agxkmd: SubmitCommandVirtual fence %u: an application context %p without its render slot (device or process destroyed first): completed empty, nothing runs\n",
                    pSubmitCommand->SubmissionFenceId, (void *)cc);
        if (agx_wddm_empty_in_order(a, pSubmitCommand->SubmissionFenceId, pSubmitCommand->NodeOrdinal, pSubmitCommand->EngineOrdinal, pSubmitCommand->hContext, "virtual"))
            return STATUS_SUCCESS;
        agx_wddm_complete_empty(a, pSubmitCommand->SubmissionFenceId, pSubmitCommand->NodeOrdinal, pSubmitCommand->EngineOrdinal, (unsigned long long)pSubmitCommand->DmaBufferVirtualAddress,
                                pSubmitCommand->DmaBufferSize, (UINT)pSubmitCommand->Flags.Value, "virtual");
        return STATUS_SUCCESS;
    }
    if (pSubmitCommand->hContext != NULL && agx_scv_present_no_work(pSubmitCommand->Flags.Present, pSubmitCommand->Flags.Flip || pSubmitCommand->Flags.FlipWithNoWait, pSubmitCommand->DmaBufferUmdPrivateDataSize)) {
        /* 140b: a present / flip packet without UMD work (an MMIO flip: SetVidPnSourceAddress comes from the scheduler): nothing runs on the GPU */
        if (InterlockedIncrement(&a->scv_flip_empty) <= 8)
            agx_log(&a->os.os, "agxkmd: SubmitCommandVirtual fence %u ctx %p flags 0x%x: a present / flip packet without UMD work: completed empty in fence order\n", pSubmitCommand->SubmissionFenceId,
                    (void *)pSubmitCommand->hContext, (unsigned)pSubmitCommand->Flags.Value);
        if (agx_wddm_empty_in_order(a, pSubmitCommand->SubmissionFenceId, pSubmitCommand->NodeOrdinal, pSubmitCommand->EngineOrdinal, pSubmitCommand->hContext, "virtual"))
            return STATUS_SUCCESS;
        agx_wddm_complete_empty(a, pSubmitCommand->SubmissionFenceId, pSubmitCommand->NodeOrdinal, pSubmitCommand->EngineOrdinal, (unsigned long long)pSubmitCommand->DmaBufferVirtualAddress,
                                pSubmitCommand->DmaBufferSize, (UINT)pSubmitCommand->Flags.Value, "virtual");
        return STATUS_SUCCESS;
    }
    {
        const enum agx_scv_why why = agx_scv_check(pSubmitCommand->hContext != NULL, pSubmitCommand->pDmaBufferPrivateData != NULL, pSubmitCommand->DmaBufferUmdPrivateDataSize,
                                                   pSubmitCommand->DmaBufferPrivateDataSize, AGX_SUBMIT_PRIV_MAX);

        if (why != AGX_SCV_OK)
            return agx_wddm_scv_fail(a, pSubmitCommand, (LONG)why, agx_scv_why_str(why), STATUS_INVALID_PARAMETER);
    }
    st = agx_wddm_sq_start(a);
    if (!NT_SUCCESS(st))
        return agx_wddm_scv_fail(a, pSubmitCommand, 101, "the submission thread did not start", st);
    rq = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*rq) + pSubmitCommand->DmaBufferUmdPrivateDataSize, AGX_WDDM_POOL_TAG);
    if (rq == NULL)
        return agx_wddm_scv_fail(a, pSubmitCommand, 102, "no pool for the request", STATUS_NO_MEMORY);
    rq->len = pSubmitCommand->DmaBufferUmdPrivateDataSize;
    RtlCopyMemory(rq->blob, pSubmitCommand->pDmaBufferPrivateData, rq->len); /* the private data dxgkrnl owns is valid for this call only */
    KeAcquireSpinLock(&a->sq_lock, &irql);
    idx = agx_subq_push(&a->sq, pSubmitCommand->SubmissionFenceId, pSubmitCommand->NodeOrdinal, pSubmitCommand->EngineOrdinal, pSubmitCommand->hContext, rq, rq->len);
    agx_subq_stamp(&a->sq, idx, agx_wddm_now_ms()); /* D3D11-PATH D.30: the stuck watchdog's clock */
    KeReleaseSpinLock(&a->sq_lock, irql);
    if (idx < 0) {
        ExFreePoolWithTag(rq, AGX_WDDM_POOL_TAG);
        return agx_wddm_scv_fail(a, pSubmitCommand, 103, "the request queue is full", STATUS_DEVICE_BUSY);
    }
    InterlockedIncrement(&a->scv_queued);
    a->t_ddi = KeQueryPerformanceCounter(NULL).QuadPart;
    (void)agx_dmafence_submit(&a->dmafence, pSubmitCommand->SubmissionFenceId); /* a refusal (id order) only means QueryCurrentFence cannot advance for it: logged by the completion */
    (void)KeSetEvent(&a->sq_event, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

/* ---- M2R: preemption and TDR ----------------------------------------------------------------------------------------------------------------------------- */
/* [doc] DxgkDdiPreemptCommand (DISPATCH_LEVEL): returning an error = bugcheck 0x119 (parameter 1 = 2): the old NOT_IMPLEMENTED stub made the FIRST preemption request of dxgkrnl fatal, i.e. before any TDR
 * could act. The core cannot preempt a running job (its wait is a blocking call), so the contract is kept this way: when no request is RUNNING (idle, or all completed) the queued ones are dropped (dxgkrnl
 * resubmits what was not completed) and DMA_PREEMPTED{PreemptionFenceId, LastCompletedFenceId} is reported at once; when one is RUNNING, or finished but its DMA_COMPLETED not yet given to dxgkrnl (a DONE slot: PREEMPT-0x119.md), the request is remembered and reported by the thread after that one
 * completed (agx_wddm_preempt_try). A request that never completes (hung) never lets the preemption finish: [doc] "the preempt operation has a wait timeout, which is the actual TDR timeout" (TdrDelay), so
 * dxgkrnl's timeout detection starts exactly then (QueryEngineStatus, ResetEngine / ResetFromTimeout). [unv] on hardware. */
static void agx_wddm_preempt_notify(AGX_ADAPTER *a, UINT fence, UINT node, UINT engine)
{
    struct agx_wddm_fence_req f = {a, fence, node, engine, TRUE, agx_dmafence_current(&a->dmafence)};
    BOOLEAN ret = FALSE;
    NTSTATUS st = a->dxgk.DxgkCbSynchronizeExecution(a->dxgk.DeviceHandle, agx_wddm_fence_thunk, &f, 0, &ret);

    agx_log(&a->os.os, "agxkmd: preemption fence %u node %u engine %u reported DMA_PREEMPTED (last completed %u) -> 0x%08lx\n", fence, node, engine, f.last, (unsigned long)st);
}

/* the pending preemption, when nothing is RUNNING: drop what is queued (silently: dxgkrnl resubmits it) and report it. Any IRQL <= DISPATCH_LEVEL; the queue exists only once a submission started it. */
static void agx_wddm_preempt_try(AGX_ADAPTER *a)
{
    int out[AGX_SUBQ_MAX];
    unsigned n = 0;
    KIRQL irql;
    BOOLEAN go = FALSE;
    UINT fence = 0, node = 0, engine = 0;

    if (InterlockedCompareExchange(&a->sq_state, 2, 2) != 2)
        return;
    KeAcquireSpinLock(&a->sq_lock, &irql);
    if (a->preempt_pending && !agx_subq_preempt_blocked(&a->sq)) { /* PREEMPT-0x119.md: no request running AND every finished one reported */
        go = TRUE;
        fence = a->preempt_fence;
        node = a->preempt_node;
        engine = a->preempt_engine;
        a->preempt_pending = FALSE;
        n = agx_subq_flush(&a->sq, out);
        for (unsigned i = 0; i < n; i++) {
            agx_wddm_blob_free(a->sq.r[out[i]].blob);
            agx_subq_release(&a->sq, out[i]);
        }
    }
    KeReleaseSpinLock(&a->sq_lock, irql);
    if (go) {
        if (n != 0)
            agx_log(&a->os.os, "agxkmd: preemption: %u queued request(s) dropped, dxgkrnl resubmits them\n", n);
        agx_wddm_preempt_notify(a, fence, node, engine);
    }
}

static NTSTATUS AgxDdiPreemptCommand(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_PREEMPTCOMMAND pPreemptCommand)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;
    KIRQL irql;
    BOOLEAN busy = FALSE;

    agx_crumb("DDI PreemptCommand fence %u node %u engine %u (thread state %ld, last completed %u)", pPreemptCommand->PreemptionFenceId, pPreemptCommand->NodeOrdinal, pPreemptCommand->EngineOrdinal,
              (long)a->sq_state, agx_dmafence_current(&a->dmafence)); /* D3D11-PATH D.13 */
    if (pPreemptCommand->NodeOrdinal == AGX_AVD_NODE && a->avd != NULL) { /* AVD-WDDM.md B1: the queued decode jobs are dropped, the one in the M3 finishes */
        agx_wavd_preempt(a->avd, pPreemptCommand->PreemptionFenceId, pPreemptCommand->NodeOrdinal, pPreemptCommand->EngineOrdinal);
        return STATUS_SUCCESS;
    }
    if (InterlockedCompareExchange(&a->sq_state, 2, 2) != 2) { /* nothing was ever submitted to the GPU: idle */
        agx_wddm_preempt_notify(a, pPreemptCommand->PreemptionFenceId, pPreemptCommand->NodeOrdinal, pPreemptCommand->EngineOrdinal);
        return STATUS_SUCCESS;
    }
    KeAcquireSpinLock(&a->sq_lock, &irql);
    a->preempt_pending = TRUE;
    a->preempt_fence = pPreemptCommand->PreemptionFenceId;
    a->preempt_node = pPreemptCommand->NodeOrdinal;
    a->preempt_engine = pPreemptCommand->EngineOrdinal;
    busy = agx_subq_preempt_blocked(&a->sq) ? TRUE : FALSE;
    KeReleaseSpinLock(&a->sq_lock, irql);
    if (busy)
        agx_log(&a->os.os, "agxkmd: PreemptCommand fence %u: a request is running or its completion is being reported, the preemption completes after it (never, when it is hung: dxgkrnl's TDR then acts)\n", pPreemptCommand->PreemptionFenceId);
    agx_wddm_preempt_try(a);
    return STATUS_SUCCESS;
}

/* step (4) of the recovery: abort silently the hung request and everything queued behind it (sq_lock); *last_aborted = the hung request's fence when there was one. Returns how many. */
static unsigned agx_wddm_abort_queue(AGX_ADAPTER *a, UINT *last_aborted)
{
    int out[AGX_SUBQ_MAX];
    uint32_t ab = 0;
    unsigned n;
    KIRQL irql;

    KeAcquireSpinLock(&a->sq_lock, &irql);
    n = agx_subq_reset(&a->sq, out, &ab);
    for (unsigned i = 0; i < n; i++) {
        agx_wddm_blob_free(a->sq.r[out[i]].blob);
        agx_subq_release(&a->sq, out[i]);
    }
    a->preempt_pending = FALSE; /* the scheduler abandons its preemption request with the reset */
    KeReleaseSpinLock(&a->sq_lock, irql);
    if (ab != 0)
        *last_aborted = ab;
    return n;
}

/* The recovery shared by DxgkDdiResetEngine and DxgkDdiResetFromTimeout (PASSIVE_LEVEL). Steps: (1) tell the thread to take nothing; (2) take the submit gate (a core call in flight returns within the core's wait: at most
 * AGX_WDDM_RECOVER_GATE_MS); (3) when a request is hung (or `force`): the core's level-2 recovery (agx_gpu_hang_recover: the firmware keeps running, nothing is rebooted, every render instance re-registers its
 * queues on next use, the context tables / mappings are host state and stay); (4) abort silently the hung request and everything queued behind it (dxgkrnl resubmits render packets with new fence ids [doc]);
 * (5) *last_aborted = the fence of the hung request, else the last completed fence (the documented special case). STATUS_SUCCESS only when the firmware is healthy (recovered, or nothing was wrong).
 * On failure nothing is aborted: dxgkrnl escalates (ResetEngine -> ResetFromTimeout -> bugcheck). */
static NTSTATUS agx_wddm_engine_recover(AGX_ADAPTER *a, const char *who, BOOLEAN force, UINT *last_aborted)
{
    struct agx_gpu_hang_res hr;
    uint32_t hung_fence = 0;
    BOOLEAN hung = FALSE, started;
    KIRQL irql;
    unsigned n = 0;
    ULONG tries;
    UINT fence_done;

    *last_aborted = fence_done = agx_dmafence_current(&a->dmafence);
    started = InterlockedCompareExchange(&a->sq_state, 2, 2) == 2;
    agx_log(&a->os.os, "agxkmd: %s: entered (gate %s, forced %d, last completed %u)\n", who, a->submit_busy ? "held by a core call" : "free", (int)force, fence_done); /* FAULTREC3 L3: the moment dxgkrnl acted, before the gate spin (the line below the spin is printed only after the core call returned, so that moment was only inferred) */
    if (started) {
        KeAcquireSpinLock(&a->sq_lock, &irql);
        a->tdr_hold = 1;
        hung = agx_subq_hung_fence(&a->sq, &hung_fence) ? TRUE : FALSE;
        KeReleaseSpinLock(&a->sq_lock, irql);
    }
    for (tries = 0; !agx_wddm_gate_enter(a); tries++) {
        LARGE_INTEGER d;

        if (tries > AGX_WDDM_RECOVER_GATE_MS) {
            InterlockedIncrement(&a->tdr_failed);
            if (force) { /* ICACHE.md: ResetFromTimeout must not fail (0x116): LOST, the queued requests aborted (the one still in the core is not touched: agx_subq_reset skips a running one that is not
                          * hung; it comes back after the core's own wait and every later one completes at once in agx_wddm_run_req) */
                InterlockedExchange(&a->gpu_lost, 1);
                if (started)
                    n = agx_wddm_abort_queue(a, last_aborted);
                InterlockedExchange(&a->tdr_hold, 0);
                agx_log(&a->os.os, "agxkmd: %s: the submit gate was not free after %u ms (a core call is still in flight): the GPU is marked LOST, %u request(s) aborted, success returned\n", who,
                        (unsigned)AGX_WDDM_RECOVER_GATE_MS, n);
                return STATUS_SUCCESS;
            }
            InterlockedExchange(&a->tdr_hold, 0);
            agx_log(&a->os.os, "agxkmd: %s: the submit gate was not free after %u ms (a core call is still in flight): failing\n", who, (unsigned)AGX_WDDM_RECOVER_GATE_MS);
            return STATUS_TIMEOUT;
        }
        d.QuadPart = -10000; /* 1 ms: a bounded wait, the gate has no event */
        (void)KeDelayExecutionThread(KernelMode, FALSE, &d);
    }
    if (started) { /* the thread may have marked the request hung while we waited for the gate */
        KeAcquireSpinLock(&a->sq_lock, &irql);
        hung = agx_subq_hung_fence(&a->sq, &hung_fence) ? TRUE : FALSE;
        KeReleaseSpinLock(&a->sq_lock, irql);
    }
    agx_log(&a->os.os, "agxkmd: %s: hung %s (fence %u), forced %d, last completed %u, queued %llu ok %llu failed %llu watchdog %llu hung %llu\n", who, hung ? "yes" : "no", hung_fence, (int)force, fence_done,
            (unsigned long long)a->sq.n_queued, (unsigned long long)a->sq.n_ok, (unsigned long long)a->sq.n_failed, (unsigned long long)a->sq.n_watchdog, (unsigned long long)a->sq.n_hung);
    if (a->gpu_lost) { /* ICACHE.md: nothing is sent to a lost firmware; the queue is aborted below and the DDI succeeds */
        agx_log(&a->os.os, "agxkmd: %s: the GPU is LOST: no recovery attempted, the queue is aborted, success returned\n", who);
    } else if (hung || force || a->eng_hung) {
        agx_wddm_diag_capture(a, who, hung_fence, -1); /* again just before the reset: the firmware may have moved since the capture at the hang (dxgkrnl waits a TDR timeout first) */
        agx_gpu_hang_recover(&a->g, &a->rpool, &hr);
        agx_wddm_fw_crash_lost(a, who);
        if (!hr.recovered) {
            InterlockedIncrement(&a->tdr_failed);
            if (!force) { /* ResetEngine: fail, dxgkrnl escalates to ResetFromTimeout (documented), which ends here with force and marks the GPU lost */
                agx_wddm_gate_leave(a);
                InterlockedExchange(&a->tdr_hold, 0);
                agx_log(&a->os.os, "agxkmd: %s: the firmware did NOT recover (why %d, rc %d, state before %u): returning failure, dxgkrnl escalates to the adapter reset\n", who, (int)hr.why, hr.rc, (unsigned)hr.state_before);
                return hr.why == AGX_HANG_SAPT ? STATUS_UNSUCCESSFUL : STATUS_DEVICE_HARDWARE_ERROR;
            }
            /* ResetFromTimeout: a failure here is TdrBugcheckOnTimeout (dxgkrnl TdrResetFromTimeout, DXGADAPTER::Reset < 0 -> bugcheck 0x116). Degrade instead: GPU LOST, queue aborted, success. */
            InterlockedExchange(&a->gpu_lost, 1);
            agx_log(&a->os.os, "agxkmd: %s: the firmware did NOT recover (why %d, rc %d, state before %u): the GPU is marked LOST (no further GPU work, CreateContext fails), success returned to avoid bugcheck 0x116\n", who,
                    (int)hr.why, hr.rc, (unsigned)hr.state_before);
        }
    }
    if (started)
        n = agx_wddm_abort_queue(a, last_aborted);
    InterlockedExchange(&a->eng_hung, 0);
    InterlockedIncrement(&a->tdr_resets);
    agx_wddm_gate_leave(a);
    InterlockedExchange(&a->tdr_hold, 0);
    if (started)
        (void)KeSetEvent(&a->sq_event, IO_NO_INCREMENT, FALSE); /* a request that was RUNNING (not hung) is still the thread's */
    agx_log(&a->os.os, "agxkmd: %s: recovered, %u request(s) aborted without a report, last aborted fence %u (%s), reset #%ld%s\n", who, n, (unsigned)*last_aborted, *last_aborted != fence_done ? "the hung request" : "the last completed fence", (long)a->tdr_resets,
            a->gpu_lost ? ", GPU LOST" : "");
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDdiResetFromTimeout(IN_CONST_HANDLE hAdapter)
{
    agx_crumb("DDI ResetFromTimeout");
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;
    UINT ab = 0;
    NTSTATUS st;
    uint32_t sub, comp;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    { /* TDR-0x116.md: dxgkrnl recorded this TDR in g_TdrHistory before calling us (TdrIsRecoveryRequired, then TdrCompleteRecoveryContext): count it, whatever the recovery does */
        KIRQL tirql;
        const uint64_t now = agx_wddm_now_ms();
        unsigned recent;
        uint64_t hold;

        KeAcquireSpinLock(&a->tdrb_lock, &tirql);
        agx_tdrb_note(&a->tdrb, now);
        recent = agx_tdrb_recent(&a->tdrb, now);
        hold = agx_tdrb_hold_ms(&a->tdrb, now);
        KeReleaseSpinLock(&a->tdrb_lock, tirql);
        agx_log(&a->os.os, "agxkmd: ResetFromTimeout: adapter reset %u in the last %llu ms (dxgkrnl TdrLimitCount %u: at that many the next TDR is bugcheck 0x116 p4 0xd); %s%llu ms after the last ResetEngine; requests %s\n",
                recent, (unsigned long long)a->tdrb.window_ms, (unsigned)a->tdrb.limit_count, a->tdr_engine_ms != 0 ? "" : "no ResetEngine before, ", a->tdr_engine_ms != 0 ? (unsigned long long)(now - a->tdr_engine_ms) : 0ull,
                !a->prm.tdr_guard ? "not held (TdrGuard 0)" : hold != 0 ? "HELD (TDR budget) until the window frees" : "run");
        a->tdr_engine_ms = 0;
    }
    /* adapter-wide reset (also the escalation of a failed engine reset): [doc] dxgkrnl purges every allocation afterwards, the driver must reset the GPU and stop touching memory. The recovery runs whether or not a
     * request is known to be hung (dxgkrnl says something is: forced; level 2 on an idle firmware is hardware-proven harmless, recover x3 + kern PASS, #20) */
    st = agx_wddm_engine_recover(a, "ResetFromTimeout", TRUE, &ab);
    agx_wavd_reset_all(a->avd); /* AVD-WDDM.md B1: node 1's fences advanced to its last submitted, AVD powered off */
    if (!NT_SUCCESS(st))
        return st;
    sub = a->dmafence.submitted;
    comp = a->dmafence.completed;
    if (sub != comp) /* [doc] adapter-wide reset: the last completed fence of every node is advanced to the last submitted one */
        (void)agx_dmafence_complete(&a->dmafence, sub);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDdiRestartFromTimeout(IN_CONST_HANDLE hAdapter)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;

    /* [doc] "can begin to access the GPU again; most drivers need no action; return STATUS_SUCCESS". Everything was done in ResetFromTimeout (the firmware is healthy, nothing is held). The thread is woken in case a request
     * was waiting for the reset. */
    InterlockedExchange(&a->tdr_hold, 0);
    if (InterlockedCompareExchange(&a->sq_state, 2, 2) == 2)
        (void)KeSetEvent(&a->sq_event, IO_NO_INCREMENT, FALSE);
    agx_log(&a->os.os, "agxkmd: RestartFromTimeout: resets %ld failed %ld\n", (long)a->tdr_resets, (long)a->tdr_failed);
    return STATUS_SUCCESS;
}

/* The last completed DMA-buffer SubmissionFenceId (agx_dmafence is 32-bit like the DDI's CurrentFence; A8-L6, final-review L-6).
 * It is NOT the devctl fence of agx_submit, which counts firmware requests and is internal to the StartDevice probe. The completion source of
 * DataMaster work (event type-1 stamps to fence ids, G-3 U1/U2, design U-4) is agx_compl, whose UNRESOLVED links refuse by name (stamp-word,
 * stamp-index, stamp-desc; A10-COMPL); the glue does not call it and nothing completes a fence yet, so this reads 0. */
static NTSTATUS AgxDdiQueryCurrentFence(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_QUERYCURRENTFENCE pCurrentFence)
{
    agx_crumb_hot("DDI QueryCurrentFence");
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;

    pCurrentFence->CurrentFence = (ULONG)agx_dmafence_current(&a->dmafence);
    if (pCurrentFence->NodeOrdinal == AGX_AVD_NODE && a->avd != NULL)
        pCurrentFence->CurrentFence = agx_wavd_current_fence(a->avd); /* AVD-WDDM.md B1: node 1's own sequence */
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDdiCollectDbgInfo(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_COLLECTDBGINFO pCollectDbgInfo)
{
    agx_crumb("DDI CollectDbgInfo");
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pCollectDbgInfo);
    return STATUS_NOT_IMPLEMENTED; /* the firmware crash log and ring tails are read by agx_gpudiag (agx_wddm_diag_capture at a hang, agxlog -g); mapping them into dxgkrnl's DbgInfo buffers is not done */
}

static NTSTATUS AgxDdiEscape(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_ESCAPE pEscape)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;
    UINT32 *w = (UINT32 *)pEscape->pPrivateDriverData;

    agx_crumb_hot("DDI Escape");
    {   /* AVD-WDDM.md B1: the node-1 self-test escape ('AVDE' at w[0], admin only; agxavd.exe) */
        NTSTATUS ast;

        if (agx_wavd_escape(a->avd, pEscape, &ast))
            return ast;
    }
    /* PERF.md section 8: the settle escape: the kept target invalidates run now (the UMD is about to touch GPU-written memory with the CPU). in: w[0] = AGX_ESCAPE_SETTLE; out: w[2] = extents run, w[3] = 1 */
    if (w != NULL && pEscape->PrivateDriverDataSize >= 16 && w[0] == AGX_ESCAPE_SETTLE) {
        w[2] = agx_wddm_defer_settle(a);
        w[3] = 1;
        return STATUS_SUCCESS;
    }
    /* PERF.md section 13 (JobStamps 1): the stamps of the last render jobs. in: w[0] = AGX_ESCAPE_JOBSTAMPS, w[4] | w[5] << 32 = the first seq wanted (all ones: none, only the count);
     * out: w[1] = records, w[2] = sizeof(struct agx_jobstamp), w[3] = 1 (0: JobStamps off), w[4] | w[5] << 32 = jobs so far, records from byte 32 */
    if (w != NULL && pEscape->PrivateDriverDataSize >= 32 && w[0] == AGX_ESCAPE_JOBSTAMPS) {
        const uint64_t from = (uint64_t)w[4] | (uint64_t)w[5] << 32;
        const unsigned cap = (unsigned)((pEscape->PrivateDriverDataSize - 32) / sizeof(struct agx_jobstamp));
        uint64_t total = 0;
        unsigned got = 0;

        /* SECFIX1 F9: only the stamps of the caller's own process (its bound user context), through a per-call buffer. No process / no context = none. */
        if (a->g.kick_lat & 2u) {
            const AGX_DEVICE *d = (const AGX_DEVICE *)pEscape->hDevice;
            const unsigned ctx = (d != NULL && d->proc != NULL && !d->proc->system) ? d->proc->bound_ctx : 0;
            const unsigned want = cap < AGX_JOBSTAMP_RING ? cap : AGX_JOBSTAMP_RING;
            struct agx_jobstamp *tmp = (ctx != 0 && want != 0) ? (struct agx_jobstamp *)ExAllocatePool2(POOL_FLAG_NON_PAGED, (SIZE_T)want * sizeof *tmp, AGX_WDDM_POOL_TAG) : NULL;

            if (tmp != NULL) {
                got = agx_jobstamp_read_owner(&a->g.js, from, tmp, want, &total, ctx);
                if (from == ~0ull)
                    got = 0;
                RtlCopyMemory((UCHAR *)w + 32, tmp, (SIZE_T)got * sizeof tmp[0]);
                ExFreePoolWithTag(tmp, AGX_WDDM_POOL_TAG);
            } else {
                total = a->g.js.n;
            }
        }
        w[1] = got;
        w[2] = (UINT32)sizeof(struct agx_jobstamp);
        w[3] = (a->g.kick_lat & 2u) ? 1u : 0u;
        w[4] = (UINT32)total;
        w[5] = (UINT32)(total >> 32);
        return STATUS_SUCCESS;
    }
    /* run5: the one escape there is: "wait until the submission queue is idle" (the UMD's CPU readback of a target needs the job's result: SubmitCommand returns long before the GPU is done).
     * in: w[0] = 'AGXW', w[1] = timeout ms (default / cap 10000); out: w[2] = 1 idle, 0 timed out (a hung request stays queued until dxgkrnl's TDR aborts it) */
    if (w != NULL && pEscape->PrivateDriverDataSize >= 16 && w[0] == 0x57584741u) {
        ULONG ms = w[1] != 0 && w[1] < 10000 ? w[1] : 10000, t;
        UINT32 idle = 0;
        const AGX_DEVICE *wd = (const AGX_DEVICE *)pEscape->hDevice;
        volatile LONG *slot = (wd != NULL && wd->proc != NULL) ? &wd->proc->esc_wait : &a->esc_wait;

        /* SECFIX1 F9: one waiter at a time per process (the escape is callable by any process and spins the CPU for up to 10 s) */
        if (InterlockedCompareExchange(slot, 1, 0) != 0)
            return STATUS_DEVICE_BUSY;
        for (t = 0; t <= ms; t++) {
            KIRQL irql;
            unsigned n;
            LARGE_INTEGER d;

            KeAcquireSpinLock(&a->sq_lock, &irql);
            n = a->sq.n;
            KeReleaseSpinLock(&a->sq_lock, irql);
            if (n == 0) {
                idle = 1;
                break;
            }
            d.QuadPart = -10000; /* 1 ms */
            (void)KeDelayExecutionThread(KernelMode, FALSE, &d);
        }
        InterlockedExchange(slot, 0);
        w[2] = idle;
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_IMPLEMENTED;
}

/* ---- dxgkrnl required-DDI slots (S1-H2-INIT4, 2026-11-16) -----------------------------------
 *
 * dxgkrnl's render-adapter required-DDI validator (vendor function; static analysis
 * ./scratch/out/dxgkrnl-sites.c:267-757, each missing slot named by a WdLog
 * "DxgkDdiXxx is required" line) rejects DriverEntry with 0xC0000059 when any required slot is
 * NULL; the INIT3 run (gpu-s1-h2-init3: Problem 37 / 0xC0000059, DriverEntry never reached
 * StartDevice) proved agxkmd-init fails it. The fills below are that validator's named required
 * list (CalibrateGpuClock 0x4e, FormatHistoryBuffer 0x59, GetNodeMetadata 0x5a,
 * QueryDependentEngineGroup 0x60, QueryEngineStatus 0x62, ResetEngine 0x65, SetStablePowerState
 * 0x69, SetVirtualMachineData 0x6a, CancelCommand 0xb9 conditional) plus the next gates of the same
 * init chain (vendor function's required set, sites.c:14-30: ControlInterrupt; dxgkrnl keys the
 * effective WDDM version off RenderKm's presence, /tmp/kernel-dxgkrnl.asm:0x1400f62d8-0x1400f62fc -
 * a NULL RenderKm downgrades the adapter to WDDM 1.0 and re-opens the WDDM 1.x DDI gates).
 *
 * Oracle: the inbox render-only BasicRender.sys on the same 26100 boot.wim fills every one of
 * these and loads (/tmp/kernel-basicrender.asm): QueryDependentEngineGroup 0x140003810 writes only
 * DependentNodeOrdinalMask = 1 << NodeOrdinal and returns success; CalibrateGpuClock 0x140004c00
 * stores one KeQueryPerformanceCounter read as both counters plus its frequency and returns
 * success; SetStablePowerState 0x140001750 is a bare ret; ControlInterrupt, DispatchIoRequest,
 * NotifyAcpiEvent and RenderKm all point at the shared success stub 0x140003560
 * (mov w0,#0; ret). Where that exact behavior is safe it is mirrored and the BasicRender address
 * is cited; everywhere else the body is a bounded STATUS_NOT_IMPLEMENTED with zero side effects -
 * no engine reset, no virtualization, no stable-power enforcement, no command processing, no MMIO,
 * no waits. Engine/metadata answers never claim a capability the driver does not have. */

static NTSTATUS AgxDdiCalibrateGpuClock(IN_CONST_HANDLE hAdapter, IN UINT32 NodeOrdinal, IN UINT32 EngineOrdinal,
                                        OUT_PDXGKARG_CALIBRATEGPUCLOCK pClockCalibration)
{
    agx_crumb("DDI CalibrateGpuClock");
    LARGE_INTEGER counter;
    LARGE_INTEGER frequency;

    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(NodeOrdinal);
    UNREFERENCED_PARAMETER(EngineOrdinal);
    /* BasicRender 0x140004c00, mirrored exactly: one QPC read backs both counters. The AGX
     * timestamp-counter domain is not mapped yet, so no GPU-native clock is claimed. */
    counter = KeQueryPerformanceCounter(&frequency);
    pClockCalibration->GpuClockCounter = (ULONGLONG)counter.QuadPart;
    pClockCalibration->CpuClockCounter = (ULONGLONG)counter.QuadPart;
    pClockCalibration->GpuFrequency = (ULONGLONG)frequency.QuadPart;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDdiFormatHistoryBuffer(IN_CONST_HANDLE hContext, IN DXGKARG_FORMATHISTORYBUFFER* pFormatData)
{
    agx_crumb("DDI FormatHistoryBuffer");
    UNREFERENCED_PARAMETER(hContext);
    UNREFERENCED_PARAMETER(pFormatData);
    return STATUS_NOT_IMPLEMENTED; /* TODO: no GPU timestamp-history source (agx_compl stamps, A10-COMPL); nothing is written */
}

static NTSTATUS AgxDdiGetNodeMetadata(IN_CONST_HANDLE hAdapter, UINT NodeOrdinalAndAdapterIndex,
                                      OUT_PDXGKARG_GETNODEMETADATA pGetNodeMetadata)
{
    agx_crumb("DDI GetNodeMetadata");
    static const WCHAR name[] = L"Apple AGX 3D";
    DXGK_NODEMETADATA md;
    size_t i;

    if (agx_wavd_node_metadata(((AGX_ADAPTER *)hAdapter)->avd, NodeOrdinalAndAdapterIndex & 0xffffu, agx_wddm_gpummu_flag((AGX_ADAPTER *)hAdapter) ? TRUE : FALSE, &md)) {
        agx_crumb("DDI GetNodeMetadata node %u (AVD VIDEO_DECODE)", (unsigned)(NodeOrdinalAndAdapterIndex & 0xffffu));
        RtlCopyMemory(pGetNodeMetadata, &md, AGX_NODEMETADATA_DXGKRNL_BYTES); /* AVD-WDDM.md B1: node 1 = VIDEO_DECODE "Apple AVD" (same 0x4a-byte rule) */
        return STATUS_SUCCESS;
    }
    /* BasicRender (0x140002830) zeroes the struct and fills EngineType + FriendlyName only. We
     * advertise no working engine: EngineType OTHER, Flags 0 (no context scheduling, no ring-buffer
     * fence release, no user-mode submission), IoMmuSupported FALSE. m1e: dxgkrnl's node record has a stride of 0x4a (74) bytes (ADAPTER_RENDER::Initialize 108468, `array + index * 0x4a`),
     * sizeof(DXGK_NODEMETADATA) is 76: only the first 74 bytes (up to and including IoMmuSupported) are written. GpuMmuSupported is the same flag as DRIVERCAPS and QAI 15. */
    RtlZeroMemory(&md, sizeof(md));
    /* Task Manager / PDH "GPU Engine": the engine name in pid_..._engtype_<X> and the graph list come from this type (dxgmms2: 3D -> "3D", OTHER -> "Other"). The one node runs the TA + 3D jobs of render and compute alike. */
    md.EngineType = ((AGX_ADAPTER *)hAdapter)->prm.node_engine_3d ? DXGK_ENGINE_TYPE_3D : DXGK_ENGINE_TYPE_OTHER;
    md.GpuMmuSupported = agx_wddm_gpummu_flag((AGX_ADAPTER *)hAdapter) ? TRUE : FALSE;
    md.IoMmuSupported = FALSE;
    for (i = 0; i < DXGK_MAX_METADATA_NAME_LENGTH; i++) {
        md.FriendlyName[i] = name[i];
        if (name[i] == L'\0')
            break;
    }
    RtlCopyMemory(pGetNodeMetadata, &md, AGX_NODEMETADATA_DXGKRNL_BYTES);
    agx_crumb("DDI GetNodeMetadata -> 0x0 (node %u)", (unsigned)NodeOrdinalAndAdapterIndex);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDdiQueryDependentEngineGroup(IN_CONST_HANDLE hAdapter,
                                                INOUT_DXGKARG_QUERYDEPENDENTENGINEGROUP pQueryDependentEngineGroup)
{
    agx_crumb("DDI QueryDependentEngineGroup");
    UNREFERENCED_PARAMETER(hAdapter);
    /* BasicRender 0x140003810, mirrored exactly: an engine reset touches only its own node, no
     * dependent-group claim beyond self. */
    pQueryDependentEngineGroup->DependentNodeOrdinalMask = 1ull << pQueryDependentEngineGroup->NodeOrdinal;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDdiQueryEngineStatus(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_QUERYENGINESTATUS pQueryEngineStatus)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;

    /* [doc] "should always succeed". Truthful: Responsive = 0 exactly when a core call returned 'no stamps' for a request (the thread marked it hung) or the device latched a hang; a request that is
     * still inside the core's wait has made no progress we could measure, and it is not known to be hung: Responsive 1. */
    pQueryEngineStatus->EngineStatus.Value = 0;
    if (pQueryEngineStatus->NodeOrdinal == AGX_AVD_NODE && a->avd != NULL) { /* AVD-WDDM.md B1: node 1 answers for itself */
        pQueryEngineStatus->EngineStatus.Responsive = agx_wavd_engine_status(a->avd) ? 1 : 0;
        agx_log(&a->os.os, "agxkmd: QueryEngineStatus node 1 (AVD): Responsive %u\n", (unsigned)pQueryEngineStatus->EngineStatus.Responsive);
        return STATUS_SUCCESS;
    }
    pQueryEngineStatus->EngineStatus.Responsive = (a->gpu_lost || (a->eng_hung == 0 && !(a->g.partial_latched && a->g.latch_hung))) ? 1 : 0; /* ICACHE.md: a LOST GPU runs nothing, so it never hangs again */
    agx_log(&a->os.os, "agxkmd: QueryEngineStatus node %u engine %u: Responsive %u\n", pQueryEngineStatus->NodeOrdinal, pQueryEngineStatus->EngineOrdinal, (unsigned)pQueryEngineStatus->EngineStatus.Responsive);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDdiResetEngine(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_RESETENGINE pResetEngine)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)hAdapter;
    UINT ab = 0;
    NTSTATUS st;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    if (pResetEngine->NodeOrdinal == AGX_AVD_NODE && pResetEngine->EngineOrdinal == 0 && a->avd != NULL) /* AVD-WDDM.md B1: node 1 alone; the GPU (node 0) is not touched */
        return agx_wavd_reset_engine(a->avd, &pResetEngine->LastAbortedFenceId);
    if (pResetEngine->NodeOrdinal != 0 || pResetEngine->EngineOrdinal != 0) /* node 0, one engine (node 1 above) */
        return STATUS_INVALID_PARAMETER;
    /* [doc] returns only when the reset is complete, nothing remains in the hardware queue, and the node accepts packets again; LastAbortedFenceId must lie in [last completed, last submitted] or dxgkrnl
     * bugchecks 0x119 (parameter 1 = 0xA). A failure makes dxgkrnl fall back to the adapter-wide reset (ResetFromTimeout), which runs the same recovery. */
    st = agx_wddm_engine_recover(a, "ResetEngine", FALSE, &ab);
    if (NT_SUCCESS(st))
        pResetEngine->LastAbortedFenceId = ab;
    a->tdr_engine_ms = agx_wddm_now_ms(); /* TDR-0x116.md: a ResetFromTimeout right after this one = dxgkrnl escalated (VidSchiResetEngine returned FALSE) */
    return st;
}

static VOID AgxDdiSetStablePowerState(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SETSTABLEPOWERSTATE pArgs)
{
    agx_crumb("DDI SetStablePowerState");
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArgs);
    /* BasicRender 0x140001750 is a bare ret on this exact boot.wim: it enforces nothing and dxgkrnl
     * accepts that. The VOID DDI takes no status; no P-state is touched, so the honest no-op is
     * complete silence (BasicRender's bare ret leaves no defined status because there is none). */
}

static NTSTATUS AgxDdiSetVirtualMachineData(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SETVIRTUALMACHINEDATA Args)
{
    agx_crumb("DDI SetVirtualMachineData");
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(Args);
    return STATUS_NOT_IMPLEMENTED; /* TODO: no virtualization support; no GPU partitioning is claimed */
}

static NTSTATUS AgxDdiCancelCommand(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_CANCELCOMMAND pCancelCommand)
{
    agx_crumb("DDI CancelCommand");
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pCancelCommand);
    return STATUS_NOT_IMPLEMENTED; /* TODO: no submission path to cancel; dxgkrnl keeps its timeout fallback */
}

static NTSTATUS AgxDdiControlInterrupt(IN_CONST_HANDLE hAdapter, IN_CONST_DXGK_INTERRUPT_TYPE InterruptType,
                                       IN_BOOLEAN EnableInterrupt)
{
    if (InterruptType == DXGK_INTERRUPT_CRTC_VSYNC) { /* DISPLAY.md 2A: the simulated vsync of the panel (NOT_SUPPORTED render-only); dxgkrnl toggles it often: the first ones and every failure */
        NTSTATUS st = agx_wdisp_control_interrupt(&((AGX_ADAPTER *)hAdapter)->disp, InterruptType, EnableInterrupt);

        agx_disp_ck(6, EnableInterrupt ? "ControlInterrupt vsync on" : "ControlInterrupt vsync off", st);
        return st;
    }
    agx_crumb_hot("DDI ControlInterrupt");
    /* BasicRender points its slot at the success stub 0x140003560 on this exact boot.wim: it
     * enables nothing and dxgkrnl accepts that. Enabling the AGX irq through this DDI needs the
     * DXGK_INTERRUPT_TYPE -> AIC irq mapping decided (InterruptRoutine/DpcRoutine stay dormant
     * until then), so the truthful bounded answer is the same no-op. */
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDdiDispatchIoRequest(IN_CONST_HANDLE hAdapter, IN_ULONG VidPnSourceId,
                                        IN_PVIDEO_REQUEST_PACKET VideoRequestPacket)
{
    agx_crumb("DDI DispatchIoRequest");
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(VidPnSourceId);
    UNREFERENCED_PARAMETER(VideoRequestPacket);
    /* BasicRender's shared success stub 0x140003560, mirrored: no request type this driver
     * generates is dispatched, and the packet is left untouched. */
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDdiNotifyAcpiEvent(IN_CONST_HANDLE MiniportDeviceContext, IN_DXGK_EVENT_TYPE EventType,
                                      IN_ULONG Event, IN_PVOID Argument, OUT_PULONG AcpiFlags)
{
    agx_crumb("DDI NotifyAcpiEvent");
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(EventType);
    UNREFERENCED_PARAMETER(Event);
    UNREFERENCED_PARAMETER(Argument);
    UNREFERENCED_PARAMETER(AcpiFlags);
    /* BasicRender's shared success stub 0x140003560, mirrored: no ACPI display event source is
     * claimed and AcpiFlags is left as the caller passed it, exactly like BasicRender. */
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDdiRenderKm(IN_CONST_HANDLE hContext, INOUT_PDXGKARG_RENDER pRenderKmArgs)
{
    agx_crumb("DDI RenderKm");
    UNREFERENCED_PARAMETER(hContext);
    UNREFERENCED_PARAMETER(pRenderKmArgs);
    /* Present so dxgkrnl keeps the claimed WDDM3_2 effective version (a NULL RenderKm downgrades the
     * adapter to WDDM 1.0, /tmp/kernel-dxgkrnl.asm:0x1400f62d8-0x1400f62fc). Unlike BasicRender's
     * success stub 0x140003560, nothing is processed and STATUS_SUCCESS is NOT returned: no
     * submission capability is claimed. */
    return STATUS_NOT_IMPLEMENTED; /* TODO: UMD command-buffer parse */
}

/* ---- DISPLAY.md stage 2A: the display DDIs (in the table only when DisplayMode was 1 at DriverEntry; wddm/agx_wdisp.c does the work) ------------------------------------------------- */

/* DISPLAY.md section 8: every display DDI leaves an exit crumb (the first start died after the monitor arrival with no DDI in the log). The per-frame ones (SetVidPnSourceAddress, GetScanLine, pointer, the
 * vsync ControlInterrupt) log their first AGX_DISP_CRUMBS calls and every failure only; agx_crumb itself skips above DISPATCH_LEVEL. */
#define AGX_DISP_CRUMBS 8
static LONG g_disp_ck[9]; /* 0 SetVidPnSourceAddress, 1 GetScanLine, 2/3 pointer, 8 SetVidPnSourceAddressWithMultiPlaneOverlay3 (MPO3.md), 4 QueryChildStatus, 5 Present, 6 ControlInterrupt(vsync), 7 SubmitCommand (physical, the CDD's) */
static void agx_disp_ck(int slot, const char *name, NTSTATUS st)
{
    if (!NT_SUCCESS(st) || InterlockedIncrement(&g_disp_ck[slot]) <= AGX_DISP_CRUMBS)
        agx_crumb("DDI %s -> 0x%08lx", name, (unsigned long)st);
}

static NTSTATUS AgxDdiIsSupportedVidPn(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_ISSUPPORTEDVIDPN pIsSupportedVidPn)
{
    NTSTATUS st = agx_wdisp_is_supported_vidpn(&((AGX_ADAPTER *)hAdapter)->disp, pIsSupportedVidPn);

    agx_crumb_hot("DDI IsSupportedVidPn vidpn %p -> 0x%08lx supported %u", (void *)pIsSupportedVidPn->hDesiredVidPn, (unsigned long)st, (unsigned)pIsSupportedVidPn->IsVidPnSupported);
    return st;
}

/* dxgkrnl builds the functional VidPN itself through EnumVidPnCofuncModality (agx_dod.c's answer) */
static NTSTATUS AgxDdiRecommendFunctionalVidPn(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_RECOMMENDFUNCTIONALVIDPN_CONST pRecommendFunctionalVidPn)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pRecommendFunctionalVidPn);
    agx_crumb("DDI RecommendFunctionalVidPn -> NO_RECOMMENDED_FUNCTIONAL_VIDPN");
    return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
}

static NTSTATUS AgxDdiEnumVidPnCofuncModality(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_ENUMVIDPNCOFUNCMODALITY_CONST pEnumCofuncModality)
{
    NTSTATUS st = agx_wdisp_enum_cofunc(&((AGX_ADAPTER *)hAdapter)->disp, pEnumCofuncModality);

    agx_crumb_hot("DDI EnumVidPnCofuncModality pivot %d -> 0x%08lx", (int)pEnumCofuncModality->EnumPivotType, (unsigned long)st);
    return st;
}

static NTSTATUS AgxDdiSetVidPnSourceAddress(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SETVIDPNSOURCEADDRESS pSetVidPnSourceAddress)
{
    NTSTATUS st = agx_wdisp_set_source_address(&((AGX_ADAPTER *)hAdapter)->disp, pSetVidPnSourceAddress);

    agx_disp_ck(0, "SetVidPnSourceAddress", st);
    agx_crumb_hot("SetVidPnSourceAddress src %u seg %u addr %llx flags 0x%x -> 0x%08lx", pSetVidPnSourceAddress->VidPnSourceId, pSetVidPnSourceAddress->PrimarySegment,
                  (unsigned long long)pSetVidPnSourceAddress->PrimaryAddress.QuadPart, (unsigned)pSetVidPnSourceAddress->Flags.Value, (unsigned long)st); /* D3D11-PATH D.13 */
    return st;
}

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_2)
/* MPO3.md: dxgkrnl 28000 calls this slot without a NULL check (ADAPTER_DISPLAY_DdiSetVidPnSourceAddressWithMultiPlaneOverlay3+0x138, `blr x15` = DDI table +0x408, from
 * ADAPTER_DISPLAY::DisableMPOPlanes <- DxgkDestroyAllocationInternal and SetVidPnSourceVisibility / SetTimingsFromVidPn, and ADAPTER_DISPLAY::PresentCddPrimary), and once it is
 * registered every flip of dxgmms2's flip queue goes through it (VIDSCH_GLOBAL+0xa4). One plane, the SetVidPnSourceAddress path for plane 0. Any IRQL up to DIRQL. */
static NTSTATUS AgxDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(IN_CONST_HANDLE hAdapter, IN_OUT_PDXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 pArgs)
{
    NTSTATUS st = agx_wdisp_set_source_address_mpo3(&((AGX_ADAPTER *)hAdapter)->disp, pArgs);

    agx_disp_ck(8, "SetVidPnSourceAddressWithMultiPlaneOverlay3", st);
    agx_crumb_hot("SetVidPnSourceAddressWithMultiPlaneOverlay3 src %u planes %u in 0x%x -> 0x%08lx", pArgs->VidPnSourceId, pArgs->PlaneCount, (unsigned)pArgs->InputFlags.Value, (unsigned long)st);
    return st;
}
#endif

static NTSTATUS AgxDdiSetVidPnSourceVisibility(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SETVIDPNSOURCEVISIBILITY pSetVidPnSourceVisibility)
{
    NTSTATUS st = agx_wdisp_set_visibility(&((AGX_ADAPTER *)hAdapter)->disp, pSetVidPnSourceVisibility);

    agx_crumb("DDI SetVidPnSourceVisibility source %u visible %u -> 0x%08lx", (unsigned)pSetVidPnSourceVisibility->VidPnSourceId, (unsigned)pSetVidPnSourceVisibility->Visible, (unsigned long)st);
    return st;
}

static LONG g_disp_commit_flushed;
static NTSTATUS AgxDdiCommitVidPn(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_COMMITVIDPN_CONST pCommitVidPn)
{
    NTSTATUS st = agx_wdisp_commit_vidpn(&((AGX_ADAPTER *)hAdapter)->disp, pCommitVidPn);

    agx_crumb("DDI CommitVidPn source %u primary %p -> 0x%08lx", (unsigned)pCommitVidPn->AffectedVidPnSourceId, (void *)pCommitVidPn->hPrimaryAllocation, (unsigned long)st);
    if (NT_SUCCESS(st) && InterlockedCompareExchange(&g_disp_commit_flushed, 1, 0) == 0)
        agx_crumb_pcr_flush("display first commit"); /* DISPLAY.md 8 (048): PASSIVE_LEVEL DDI */
    return st;
}

static NTSTATUS AgxDdiUpdateActiveVidPnPresentPath(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_UPDATEACTIVEVIDPNPRESENTPATH_CONST pUpdateActiveVidPnPresentPath)
{
    NTSTATUS st = agx_wdisp_update_path(&((AGX_ADAPTER *)hAdapter)->disp, pUpdateActiveVidPnPresentPath);

    agx_crumb("DDI UpdateActiveVidPnPresentPath -> 0x%08lx", (unsigned long)st);
    return st;
}

static NTSTATUS AgxDdiRecommendMonitorModes(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_RECOMMENDMONITORMODES_CONST pRecommendMonitorModes)
{
    NTSTATUS st = agx_wdisp_recommend_monitor_modes(&((AGX_ADAPTER *)hAdapter)->disp, pRecommendMonitorModes);

    agx_crumb("DDI RecommendMonitorModes target %u -> 0x%08lx", (unsigned)pRecommendMonitorModes->VideoPresentTargetId, (unsigned long)st);
    return st;
}

static NTSTATUS AgxDdiQueryVidPnHWCapability(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_QUERYVIDPNHWCAPABILITY pVidPnHWCaps)
{
    NTSTATUS st = agx_wdisp_hw_capability(&((AGX_ADAPTER *)hAdapter)->disp, pVidPnHWCaps);

    agx_crumb("DDI QueryVidPnHWCapability -> 0x%08lx", (unsigned long)st);
    return st;
}

/* DISPLAY.md 8 (047): dxgkrnl 28000 DXGMONITOR::_UpdateLinkInfo (rva 0x203538) runs at every physical monitor arrival, after
 * RecommendMonitorModes. For a child that has no integrated-display descriptor (QAI 23; ours is a plain video output) it asks
 * KernelDriver::UpdateMonitorLinkInfo, whose default stub for a NULL slot returns STATUS_NOT_SUPPORTED (rva 0x108920); for a
 * driver of WDDM 2.4 or later (internal version >= 0x960) that status fails _InitializeMonitorWithDriver, the monitor creation,
 * and so DpiFdoCreateRelatedObjects (event 549, 0xC00000BB). Zero capabilities and zero DitheringSupport pass every check there:
 * no stereo / wide or high colour space / dynamic format bits, no dithering preference. */
static NTSTATUS AgxDdiUpdateMonitorLinkInfo(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_UPDATEMONITORLINKINFO pArg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    pArg->MonitorLinkInfo.Capabilities.Value = 0;
    RtlZeroMemory(&pArg->MonitorLinkInfo.DitheringSupport, sizeof(pArg->MonitorLinkInfo.DitheringSupport));
    agx_crumb_wdline("UpdateMonitorLinkInfo");
    agx_crumb("DDI UpdateMonitorLinkInfo target %u hints 0x%x -> caps 0x0, 0x00000000", (unsigned)pArg->VideoPresentTargetId,
              (unsigned)pArg->MonitorLinkInfo.UsageHints.Value);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDdiGetScanLine(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_GETSCANLINE pGetScanLine)
{
    NTSTATUS st = agx_wdisp_get_scanline(&((AGX_ADAPTER *)hAdapter)->disp, pGetScanLine);

    agx_disp_ck(1, "GetScanLine", st);
    return st;
}

/* no hardware cursor (MaxPointerWidth 0): hiding is a no-op, showing one is refused (dxgkrnl draws the software cursor) */
static NTSTATUS AgxDdiSetPointerPosition(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SETPOINTERPOSITION pSetPointerPosition)
{
    NTSTATUS st = pSetPointerPosition->Flags.Visible ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(hAdapter);
    agx_disp_ck(2, "SetPointerPosition", st);
    return st;
}

static NTSTATUS AgxDdiSetPointerShape(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SETPOINTERSHAPE pSetPointerShape)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pSetPointerShape);
    agx_disp_ck(3, "SetPointerShape", STATUS_NOT_SUPPORTED);
    return STATUS_NOT_SUPPORTED;
}

/* PnP stop with the POST hand-back: the display part gives the POST information back unchanged, then the whole StopDevice runs (idempotent if dxgkrnl calls StopDevice as well) */
static NTSTATUS AgxDdiStopDeviceAndReleasePostDisplayOwnership(PVOID MiniportDeviceContext, D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId, PDXGK_DISPLAY_INFORMATION DisplayInfo)
{
    AGX_ADAPTER *a = (AGX_ADAPTER *)MiniportDeviceContext;
    NTSTATUS st = agx_wdisp_release_post(&a->disp, TargetId, DisplayInfo);

    agx_trace("StopDeviceAndReleasePostDisplayOwnership", st, !NT_SUCCESS(st));
    if (DisplayInfo != NULL)
        agx_crumb("DDI StopDeviceAndReleasePostDisplayOwnership target %u -> 0x%08lx: %lux%lu pitch %lu fmt %lu pa 0x%llx target %u acpi %u", (unsigned)TargetId, (unsigned long)st, (unsigned long)DisplayInfo->Width,
                  (unsigned long)DisplayInfo->Height, (unsigned long)DisplayInfo->Pitch, (unsigned long)DisplayInfo->ColorFormat, (unsigned long long)DisplayInfo->PhysicAddress.QuadPart, (unsigned)DisplayInfo->TargetId,
                  (unsigned)DisplayInfo->AcpiId);
    if (NT_SUCCESS(st))
        (void)AgxDdiStopDevice(MiniportDeviceContext);
    return st;
}

static NTSTATUS AgxDdiSystemDisplayEnable(PVOID MiniportDeviceContext, D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId, PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags, UINT *Width, UINT *Height,
                                          D3DDDIFORMAT *ColorFormat)
{
    NTSTATUS st;

    UNREFERENCED_PARAMETER(Flags);
    agx_crumb("DDI SystemDisplayEnable target %u", (unsigned)TargetId); /* a bugcheck calls it at HIGH_LEVEL, where agx_crumb is silent; only a lower-IRQL call (dump, hibernation) leaves a line */
    st = agx_wdisp_system_display_enable(&((AGX_ADAPTER *)MiniportDeviceContext)->disp, TargetId, Width, Height, ColorFormat);
    agx_crumb_isr("SysDispEnable", (unsigned long)st, (unsigned long)TargetId); /* any IRQL: the page tail the monitor reads */
    return st;
}

static VOID AgxDdiSystemDisplayWrite(PVOID MiniportDeviceContext, PVOID Source, UINT SourceWidth, UINT SourceHeight, UINT SourceStride, UINT PositionX, UINT PositionY)
{
    agx_wdisp_system_display_write(&((AGX_ADAPTER *)MiniportDeviceContext)->disp, Source, SourceWidth, SourceHeight, SourceStride, PositionX, PositionY);
}

/* ---- entry -------------------------------------------------------------------------------- */

DRIVER_INITIALIZE DriverEntry; /* the WDK typedef: signature check and code-analysis role type */

/* BSOD176 (P9HANG round 29): the DDIs in flight, by thread. WINERUN1's 0x3B (SYSTEM_SERVICE_EXCEPTION, an access violation inside a system call) left no dump and no kd, and the
 * crumb ring stopped ~0.1 s before it, so nothing named the DDI that faulted. Each wrapped DDI takes a slot (the thread, its name, one argument word, the entry time) and frees it at exit;
 * SystemDisplayEnable (the bugcheck, HIGH_LEVEL, other CPUs frozen) writes every slot still taken into the P-LOG, the bugcheck thread's own marked, read after the death by
 * `hwprobe agxlog`. Interlocked only: legal at any IRQL, no lock, no allocation (SVSA / MPO3 run at DIRQL). A full table only loses the record. */
#define AGX_INFL_N 64u
static struct agx_infl { PVOID volatile t; const char *volatile ddi; volatile ULONG64 a0, t0; } g_infl[AGX_INFL_N];

static unsigned agx_infl_enter(const char *ddi, ULONG64 a0)
{
    PVOID t = (PVOID)KeGetCurrentThread();
    const unsigned h = (unsigned)(((ULONG_PTR)t >> 6) * 2654435761u) % AGX_INFL_N;

    for (unsigned k = 0; k < AGX_INFL_N; k++) {
        const unsigned i = (h + k) % AGX_INFL_N;

        if (InterlockedCompareExchangePointer(&g_infl[i].t, t, NULL) == NULL) {
            g_infl[i].a0 = a0;
            g_infl[i].t0 = KeQueryInterruptTime();
            g_infl[i].ddi = ddi;
            return i;
        }
    }
    return AGX_INFL_N;
}

static void agx_infl_leave(unsigned i)
{
    if (i >= AGX_INFL_N)
        return;
    g_infl[i].ddi = NULL;
    (void)InterlockedExchangePointer(&g_infl[i].t, NULL);
}

/* called by agx_wdisp_system_display_enable at a bugcheck (agx_wdisp.h) */
void agx_wddm_inflight_panic(agx_os *log)
{
    const PVOID me = (PVOID)KeGetCurrentThread();
    const ULONG64 now = KeQueryInterruptTime();
    unsigned n = 0;
    char t[200];

    for (unsigned i = 0; i < AGX_INFL_N; i++) {
        const PVOID th = g_infl[i].t;
        const char *ddi = g_infl[i].ddi;

        if (th == NULL || ddi == NULL)
            continue;
        n++;
        if (NT_SUCCESS(RtlStringCbPrintfA(t, sizeof t, "agxkmd: BUGCHECK in flight: %s thread %p%s arg 0x%I64x for %I64u us", ddi, th, th == me ? " (the bugcheck thread)" : "",
                                          (ULONG64)g_infl[i].a0, (now - (ULONG64)g_infl[i].t0) / 10u)))
            agx_os_wdm_log_panic(log, t);
    }
    if (NT_SUCCESS(RtlStringCbPrintfA(t, sizeof t, "agxkmd: BUGCHECK in flight: %u DDI(s) of agxkmd (bugcheck thread %p)", n, me)))
        agx_os_wdm_log_panic(log, t);
}

#define AGX_INFL_WRAP2(name, T1, T2, a0)                                  \
    static NTSTATUS AgxIf_##name(T1 x1, T2 x2)                            \
    {                                                                     \
        const unsigned s_ = agx_infl_enter(#name, (ULONG64)(a0));         \
        const NTSTATUS st_ = AgxDdi##name(x1, x2);                        \
                                                                          \
        agx_infl_leave(s_);                                               \
        return st_;                                                       \
    }
AGX_INFL_WRAP2(Present, IN_CONST_HANDLE, INOUT_PDXGKARG_PRESENT, x2 != NULL ? x2->Flags.Value : 0)
AGX_INFL_WRAP2(Escape, IN_CONST_HANDLE, IN_CONST_PDXGKARG_ESCAPE, x2 != NULL ? x2->PrivateDriverDataSize : 0)
AGX_INFL_WRAP2(DestroyAllocation, IN_CONST_HANDLE, IN_CONST_PDXGKARG_DESTROYALLOCATION, x2 != NULL ? x2->NumAllocations : 0)
AGX_INFL_WRAP2(DescribeAllocation, IN_CONST_HANDLE, INOUT_PDXGKARG_DESCRIBEALLOCATION, x2 != NULL ? (ULONG_PTR)x2->hAllocation : 0)
AGX_INFL_WRAP2(GetStandardAllocationDriverData, IN_CONST_HANDLE, INOUT_PDXGKARG_GETSTANDARDALLOCATIONDRIVERDATA, x2 != NULL ? x2->StandardAllocationType : 0)
AGX_INFL_WRAP2(OpenAllocation, IN_CONST_HANDLE, IN_CONST_PDXGKARG_OPENALLOCATION, x2 != NULL ? x2->NumAllocations : 0)
AGX_INFL_WRAP2(CloseAllocation, IN_CONST_HANDLE, IN_CONST_PDXGKARG_CLOSEALLOCATION, x2 != NULL ? x2->NumAllocations : 0)
AGX_INFL_WRAP2(QueryAdapterInfo, IN_CONST_HANDLE, IN_CONST_PDXGKARG_QUERYADAPTERINFO, x2 != NULL ? x2->Type : 0)
AGX_INFL_WRAP2(BuildPagingBuffer, IN_CONST_HANDLE, IN_PDXGKARG_BUILDPAGINGBUFFER, x2 != NULL ? x2->Operation : 0)
AGX_INFL_WRAP2(SubmitCommandVirtual, IN_CONST_HANDLE, IN_CONST_PDXGKARG_SUBMITCOMMANDVIRTUAL, x2 != NULL ? x2->SubmissionFenceId : 0)
AGX_INFL_WRAP2(PreemptCommand, IN_CONST_HANDLE, IN_CONST_PDXGKARG_PREEMPTCOMMAND, x2 != NULL ? x2->PreemptionFenceId : 0)
AGX_INFL_WRAP2(SetVidPnSourceAddress, IN_CONST_HANDLE, IN_CONST_PDXGKARG_SETVIDPNSOURCEADDRESS, x2 != NULL ? x2->Flags.Value : 0)
AGX_INFL_WRAP2(SetVidPnSourceAddressWithMultiPlaneOverlay3, IN_CONST_HANDLE, IN_OUT_PDXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3, x2 != NULL ? x2->PlaneCount : 0)
AGX_INFL_WRAP2(GetScanLine, IN_CONST_HANDLE, INOUT_PDXGKARG_GETSCANLINE, 0)

/* status crumbs: every DDI of the dxgkrnl trail logs its NTSTATUS at exit */
static NTSTATUS AgxCk_CreateDevice(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_CREATEDEVICE pCreateDevice)
{
    NTSTATUS st = AgxDdiCreateDevice(hAdapter, pCreateDevice);

    agx_crumb_wdline("CreateDevice");
    if (st != 0) /* 090: per device / context / allocation / process: a failure always, a success sampled */
        agx_crumb("DDI CreateDevice -> 0x%08lx", (unsigned long)st);
    else
        agx_crumb_hot("DDI CreateDevice -> 0x%08lx", (unsigned long)st);
    return st;
}

static NTSTATUS AgxCk_DestroyDevice(IN_CONST_HANDLE hDevice)
{
    NTSTATUS st = AgxDdiDestroyDevice(hDevice);

    agx_crumb_wdline("DestroyDevice");
    if (st != 0) /* 090: per device / context / allocation / process: a failure always, a success sampled */
        agx_crumb("DDI DestroyDevice -> 0x%08lx", (unsigned long)st);
    else
        agx_crumb_hot("DDI DestroyDevice -> 0x%08lx", (unsigned long)st);
    return st;
}

static NTSTATUS AgxCk_CreateContext(IN_CONST_HANDLE hDevice, INOUT_PDXGKARG_CREATECONTEXT pCreateContext)
{
    NTSTATUS st;

    InterlockedIncrement(&((AGX_DEVICE *)hDevice)->a->hl.ctx_create); /* 090: the health line */
    st = AgxDdiCreateContext(hDevice, pCreateContext);

    agx_crumb_wdline("CreateContext");
    agx_crumb_wdpoll_start();
    if (st != 0) /* 090: per device / context / allocation / process: a failure always, a success sampled */
        agx_crumb("DDI CreateContext -> 0x%08lx", (unsigned long)st);
    else
        agx_crumb_hot("DDI CreateContext -> 0x%08lx", (unsigned long)st);
    return st;
}

static NTSTATUS AgxCk_DestroyContext(IN_CONST_HANDLE hContext)
{
    NTSTATUS st;

    InterlockedIncrement(&((AGX_CONTEXT *)hContext)->a->hl.ctx_destroy); /* 090: the health line (before the destroy frees the context) */
    st = AgxDdiDestroyContext(hContext);

    agx_crumb_wdpoll_stop();
    agx_crumb_wdline("DestroyContext");
    if (st != 0) /* 090: per device / context / allocation / process: a failure always, a success sampled */
        agx_crumb("DDI DestroyContext -> 0x%08lx", (unsigned long)st);
    else
        agx_crumb_hot("DDI DestroyContext -> 0x%08lx", (unsigned long)st);
    return st;
}

static NTSTATUS AgxCk_StopDevice(IN_CONST_PVOID MiniportDeviceContext)
{
    NTSTATUS st;

    agx_crumb_wdpoll_stop();
    agx_crumb_ticker_stop();
    st = AgxDdiStopDevice(MiniportDeviceContext);
    agx_crumb_wdline("StopDevice");
    agx_crumb("DDI StopDevice -> 0x%08lx", (unsigned long)st);
    agx_crumb_pcr_flush("StopDevice");
    return st;
}

static NTSTATUS AgxCk_RemoveDevice(IN_CONST_PVOID MiniportDeviceContext)
{
    NTSTATUS st;

    agx_crumb_wdpoll_stop();
    agx_crumb_ticker_stop();
    agx_crumb_wdline("RemoveDevice");
    st = AgxDdiRemoveDevice(MiniportDeviceContext);
    agx_crumb("DDI RemoveDevice -> 0x%08lx", (unsigned long)st);
    agx_crumb_pcr_flush("RemoveDevice");
    agx_ctl_delete(); /* 006: only now, after the crumb file is written: the one adapter is gone, nothing may keep the image loaded (device object, link, snapshot) */
    return st;
}

static NTSTATUS AgxCk_AddDevice(IN_CONST_PDEVICE_OBJECT PhysicalDeviceObject, OUT_PPVOID MiniportDeviceContext)
{
    NTSTATUS st;

    agx_crumb_wdline("AddDevice");
    st = AgxDdiAddDevice(PhysicalDeviceObject, MiniportDeviceContext);
    agx_crumb("DDI AddDevice -> 0x%08lx", (unsigned long)st);
    return st;
}

/* The start is what dxgkrnl judges right after it returns (post-start checks, Code 43): the wdpoll thread (registry WdPoll 1) is running from here, the exit status and both line globals are in the ring, and the ring goes to
 * the file when the start failed. */
static NTSTATUS AgxCk_StartDevice(IN_CONST_PVOID MiniportDeviceContext, IN_PDXGK_START_INFO DxgkStartInfo, IN_PDXGKRNL_INTERFACE DxgkInterface, OUT_PULONG NumberOfVideoPresentSources, OUT_PULONG NumberOfChildren)
{
    NTSTATUS st;

    agx_crumb_wdline("StartDevice enter");
    agx_crumb_ticker_start(); /* 007: raw ring to the .bin file every ~1 s until stop (trail of a hang) */
    agx_crumb_wdpoll_start();
    st = AgxDdiStartDevice(MiniportDeviceContext, DxgkStartInfo, DxgkInterface, NumberOfVideoPresentSources, NumberOfChildren);
    agx_crumb_wdline("StartDevice exit");
    agx_crumb("DDI StartDevice -> 0x%08lx", (unsigned long)st);
    if (!NT_SUCCESS(st))
        agx_crumb_pcr_flush("StartDevice failed");
    return st;
}

static NTSTATUS AgxCk_CreateAllocation(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_CREATEALLOCATION pCreateAllocation)
{
    const unsigned s_ = agx_infl_enter("CreateAllocation", pCreateAllocation != NULL ? pCreateAllocation->NumAllocations : 0);
    NTSTATUS st = AgxDdiCreateAllocation(hAdapter, pCreateAllocation);

    agx_infl_leave(s_);

    if (st != 0) /* 090: per device / context / allocation / process: a failure always, a success sampled */
        agx_crumb("DDI CreateAllocation -> 0x%08lx", (unsigned long)st);
    else
        agx_crumb_hot("DDI CreateAllocation -> 0x%08lx", (unsigned long)st);
    agx_crumb_wdline("CreateAllocation exit");
    return st;
}

static NTSTATUS AgxCk_CreateProcess(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_CREATEPROCESS pArgs)
{
    NTSTATUS st = AgxDdiCreateProcess(hAdapter, pArgs);

    if (st != 0) /* 090: per device / context / allocation / process: a failure always, a success sampled */
        agx_crumb("DDI CreateProcess -> 0x%08lx", (unsigned long)st);
    else
        agx_crumb_hot("DDI CreateProcess -> 0x%08lx", (unsigned long)st);
    return st;
}

NTSTATUS agx_wdod_driver_entry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath); /* wddm/agx_wdod.c (DISPLAY.md 8, 055) */
void agx_wdod_config(unsigned display_mode, unsigned async_present, unsigned hz, unsigned flip_bufs, unsigned flip_hold, unsigned flip_latch); /* wddm/agx_wdod.c (DISPLAY.md 10, 068): before agx_wdod_driver_entry */
void agx_wdod_config2(unsigned hw_cursor, unsigned vsync_phase); /* DISPLAY.md 10.15 (076) */
void agx_wdod_config3(unsigned flip_gate);                    /* DISPLAY.md 10.16 (077) */
void agx_wdod_config4(unsigned flip_cache);                   /* DISPLAY.md 10.19 (080) */
void agx_wdod_config5(unsigned flip_cadence, unsigned flip_margin, unsigned flip_gone); /* DISPLAY.md 10.18 (079) */
void agx_wdod_config6(unsigned flip_direct, unsigned copy_threads); /* DISPLAY.md 10.20 (083) */
void agx_wdod_config8(unsigned present_rows, unsigned post_ready, unsigned miss_log); /* DISPLAY.md 17 (119) */

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    DRIVER_INITIALIZATION_DATA init;
    struct agx_params prm;
    NTSTATUS st;

    if (!DriverObject || !RegistryPath)
        return STATUS_INVALID_PARAMETER;
    agx_aux_set_regpath(RegistryPath->Buffer, RegistryPath->Length / sizeof(WCHAR));
    agx_params_read(&prm, NULL); /* DdiVersion, CtlDevice, HookMode and CrumbHandoffPa are read here; the rest at every start */
    agx_crumb_init(prm.crumb_pa); /* the hang-proof breadcrumb page, before any other step */
    agx_crumb("DriverEntry image base %p size %lu entry %p", DriverObject->DriverStart, (unsigned long)DriverObject->DriverSize, (void *)DriverEntry);
    {
        LARGE_INTEGER now;
        char bld[64];

        KeQuerySystemTime(&now);
        RtlStringCbPrintfA(bld, sizeof bld, "%s %s %s %s", AGXKMD_BUILD_TAG, AGXKMD_DRIVERVER, __DATE__, __TIME__);
        agx_ctl_set_build(bld, (unsigned long long)now.QuadPart);
        agx_crumb("DriverEntry BUILD %s, loaded at system time 0x%llx", bld, (unsigned long long)now.QuadPart);
        agx_crumb_wdline("DriverEntry"); /* locates dxgkrnl / dxgmms2 (the line globals) once, here */
    }
    agx_crumb("DriverEntry params: ddi 0x%lx mode %lu ctl %lu hook %lu", prm.ddi_version, prm.start_mode, prm.ctl_device, prm.hook_mode);
    /* 149: dxgkrnl / dxgmms2 28000 break into the kernel debugger (DbgPrintEx + brk #0xf000) on a failed DWM submission (NtGdiDdDDISubmitCommand, unless g_DwmRenderDebugMode), a device put in
     * error (VidSchiMarkDeviceAsError) and more, gated only by KdRefreshDebuggerNotPresent() == FALSE. With the debugger enabled and nobody attached that is SYSTEM_SERVICE_EXCEPTION 0x3B
     * p1 0x80000003 (p2 = the EXCEPTION_RECORD, p3 = the CONTEXT: nt!KiSystemServiceHandler 28000) and a KD freeze: the 148 DisplayMode 3 death. Said at every load. */
    agx_crumb("DriverEntry: kernel debugger enabled %u, not present %u%s", (unsigned)KD_DEBUGGER_ENABLED, (unsigned)KD_DEBUGGER_NOT_PRESENT,
              KD_DEBUGGER_ENABLED && prm.display_mode == 3 ? ": WARNING DM3: a failed DWM submit = 0x3B BRK (bcdedit /debug off)" : "");
    agx_trace("DriverEntry enter", 0, 0);
    agx_ctl_set_hook_mode(prm.hook_mode);
    agx_xlog_init();
    g_drv = DriverObject;
    RtlZeroMemory(&init, sizeof(init));
    /* the DDI interface version claimed to dxgkrnl: registry DdiVersion, default DXGKDDI_INTERFACE_VERSION (this build's WDDM3_0 = 0xF003); the structure below is the layout of that compile-time version */
    init.Version = (ULONG)prm.ddi_version;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "agxkmd: DriverEntry: claiming DDI version 0x%lx (compiled 0x%lx)\n", (unsigned long)init.Version, (unsigned long)DXGKDDI_INTERFACE_VERSION);

    init.DxgkDdiAddDevice = AgxCk_AddDevice;
    init.DxgkDdiStartDevice = AgxCk_StartDevice;
    init.DxgkDdiStopDevice = AgxCk_StopDevice;
    init.DxgkDdiRemoveDevice = AgxCk_RemoveDevice;
    init.DxgkDdiResetDevice = AgxDdiResetDevice;
    init.DxgkDdiUnload = AgxDdiUnload;
    init.DxgkDdiSetPowerState = AgxDdiSetPowerState;
    init.DxgkDdiInterruptRoutine = AgxDdiInterruptRoutine;
    init.DxgkDdiDpcRoutine = AgxDdiDpcRoutine;
    init.DxgkDdiQueryChildRelations = AgxDdiQueryChildRelations;
    init.DxgkDdiQueryChildStatus = AgxDdiQueryChildStatus;
    init.DxgkDdiQueryDeviceDescriptor = AgxDdiQueryDeviceDescriptor;
    init.DxgkDdiQueryAdapterInfo = AgxIf_QueryAdapterInfo;
    init.DxgkDdiCreateDevice = AgxCk_CreateDevice;
    init.DxgkDdiDestroyDevice = AgxCk_DestroyDevice;
    init.DxgkDdiCreateContext = AgxCk_CreateContext;
    init.DxgkDdiDestroyContext = AgxCk_DestroyContext;
    init.DxgkDdiCreateAllocation = AgxCk_CreateAllocation;
    init.DxgkDdiDestroyAllocation = AgxIf_DestroyAllocation;
    init.DxgkDdiDescribeAllocation = AgxIf_DescribeAllocation;
    init.DxgkDdiGetStandardAllocationDriverData = AgxIf_GetStandardAllocationDriverData;
    init.DxgkDdiOpenAllocation = AgxIf_OpenAllocation;
    init.DxgkDdiCloseAllocation = AgxIf_CloseAllocation;
    init.DxgkDdiBuildPagingBuffer = AgxIf_BuildPagingBuffer;
    init.DxgkDdiPatch = AgxDdiPatch;
    init.DxgkDdiRender = AgxDdiRender;
    init.DxgkDdiSubmitCommand = AgxDdiSubmitCommand;
    init.DxgkDdiSubmitCommandVirtual = AgxIf_SubmitCommandVirtual;
    /* 005: the GpuMmu DDIs are in the table whatever MemModel is (GpuMmuDdis, default 1): which model runs is decided per start by MemModel and by the caps QueryAdapterInfo claims, so remove-device + reg add + scan switches it
     * without unloading the image. [unverified on hardware: that dxgkrnl leaves the DDIs alone while DRIVERCAPS says physical addressing; its start path calls CreateProcess only for GpuMmu adapters (DXGKRNL-START.md, FinalizeInitialization).
     * GpuMmuDdis 0 restores the old per-load behaviour.] */
    g_mm_registered = (prm.mem_model != 0 || prm.gpummu_ddis) ? 1u : 0u;
    if (g_mm_registered) {
        init.DxgkDdiCreateProcess = AgxCk_CreateProcess;
        init.DxgkDdiDestroyProcess = AgxDdiDestroyProcess;
        init.DxgkDdiGetRootPageTableSize = AgxDdiGetRootPageTableSize;
        init.DxgkDdiSetRootPageTable = AgxDdiSetRootPageTable;
    }
    init.DxgkDdiPreemptCommand = AgxIf_PreemptCommand;
    init.DxgkDdiResetFromTimeout = AgxDdiResetFromTimeout;
    init.DxgkDdiRestartFromTimeout = AgxDdiRestartFromTimeout;
    init.DxgkDdiQueryCurrentFence = AgxDdiQueryCurrentFence;
    init.DxgkDdiCollectDbgInfo = AgxDdiCollectDbgInfo;
    init.DxgkDdiEscape = AgxIf_Escape;
    /* dxgkrnl required-DDI slots (S1-H2-INIT4): the vendor function validator returns 0xC0000059 when
     * any of these is NULL (S1-INIT3-DDI-RECON.md); the bodies above state each contract. */
    init.DxgkDdiCalibrateGpuClock = AgxDdiCalibrateGpuClock;
    init.DxgkDdiFormatHistoryBuffer = AgxDdiFormatHistoryBuffer;
    init.DxgkDdiGetNodeMetadata = AgxDdiGetNodeMetadata;
    init.DxgkDdiQueryDependentEngineGroup = AgxDdiQueryDependentEngineGroup;
    init.DxgkDdiQueryEngineStatus = AgxDdiQueryEngineStatus;
    init.DxgkDdiResetEngine = AgxDdiResetEngine;
    init.DxgkDdiSetStablePowerState = AgxDdiSetStablePowerState;
    init.DxgkDdiSetVirtualMachineData = AgxDdiSetVirtualMachineData;
    init.DxgkDdiCancelCommand = AgxDdiCancelCommand;
    init.DxgkDdiControlInterrupt = AgxDdiControlInterrupt;
    init.DxgkDdiPresent = AgxIf_Present; /* 007: required by CreateRenderCore when not ComputeOnly */
    init.DxgkDdiDispatchIoRequest = AgxDdiDispatchIoRequest;
    init.DxgkDdiNotifyAcpiEvent = AgxDdiNotifyAcpiEvent;
    init.DxgkDdiRenderKm = AgxDdiRenderKm;
    /* DISPLAY.md stage 2A: the display DDIs only when DisplayMode is 1 at load; DisplayMode 0 leaves the table exactly as the render-only driver had it */
    g_disp_registered = prm.display_mode ? 1u : 0u;
    if (g_disp_registered) {
        init.DxgkDdiIsSupportedVidPn = AgxDdiIsSupportedVidPn;
        init.DxgkDdiRecommendFunctionalVidPn = AgxDdiRecommendFunctionalVidPn;
        init.DxgkDdiEnumVidPnCofuncModality = AgxDdiEnumVidPnCofuncModality;
        init.DxgkDdiSetVidPnSourceAddress = AgxIf_SetVidPnSourceAddress;
        init.DxgkDdiSetVidPnSourceVisibility = AgxDdiSetVidPnSourceVisibility;
        init.DxgkDdiCommitVidPn = AgxDdiCommitVidPn;
        init.DxgkDdiUpdateActiveVidPnPresentPath = AgxDdiUpdateActiveVidPnPresentPath;
        init.DxgkDdiRecommendMonitorModes = AgxDdiRecommendMonitorModes;
        init.DxgkDdiQueryVidPnHWCapability = AgxDdiQueryVidPnHWCapability;
        init.DxgkDdiUpdateMonitorLinkInfo = AgxDdiUpdateMonitorLinkInfo; /* 047: required at monitor arrival for WDDM >= 2.4 (DISPLAY.md 8) */
        init.DxgkDdiGetScanLine = AgxIf_GetScanLine;
        init.DxgkDdiSetPointerPosition = AgxDdiSetPointerPosition;
        init.DxgkDdiSetPointerShape = AgxDdiSetPointerShape;
        init.DxgkDdiStopDeviceAndReleasePostDisplayOwnership = AgxDdiStopDeviceAndReleasePostDisplayOwnership;
        init.DxgkDdiSystemDisplayEnable = AgxDdiSystemDisplayEnable;
        init.DxgkDdiSystemDisplayWrite = AgxDdiSystemDisplayWrite;
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_2)
        /* MPO3.md: DisplayMode 3 only (the full path; DisplayMode 1 keeps the 2A table, 2 the display-only one). dxgkrnl reads the slot only for a claim of WDDM 2.2 or newer
         * (DXGADAPTER::ReadConfig: adapter+0xcb9 = slot && WDDMVersion >= 0x2200). CheckMultiPlaneOverlaySupport3, GetMultiPlaneOverlayCaps, GetPostCompositionCaps stay NULL: every
         * caller gates them (DXGADAPTER::SupportCheckMultiPlaneOverlaySupport3 / SupportGetMultiPlaneOverlayCaps / SupportGetPostCompositionCaps), and without them dxgkrnl answers
         * MaxPlanes 1, no RGB / YUV overlay planes, stretch 1.0 (ADAPTER_DISPLAY::GetMultiPlaneOverlayCaps): no MPO is offered. */
        /* MPO3NULL: registered in every DisplayMode 3 start, whatever DisplayMpo3 says. ADAPTER_DISPLAY::DisableMPOPlanes calls the slot with no NULL check (DestroyAllocation, SetVidPnSourceVisibility, remove-device, shutdown):
         * with DisplayMpo3 0 the slot was NULL and those paths bugchecked 0xD1 p1 0 p2 0xb p3 8 (hazard 85). DisplayMpo3 0 is now only logged (the knob no longer removes the slot). */
        g_mpo3_registered = (prm.display_mode == 3 && prm.ddi_version >= DXGKDDI_INTERFACE_VERSION_WDDM2_2) ? 1u : 0u;
        if (g_mpo3_registered)
            init.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3 = AgxIf_SetVidPnSourceAddressWithMultiPlaneOverlay3;
#endif
    }
    agx_crumb("DriverEntry: DisplayMode %lu: display DDIs %s", prm.display_mode, g_disp_registered ? "registered" : "not registered (render-only)");
    agx_crumb("DriverEntry: SetVidPnSourceAddressWithMultiPlaneOverlay3 %s (DisplayMpo3 %lu, DDI version 0x%lx)", g_mpo3_registered ? (prm.display_mpo3 ? "registered (one plane)" : "registered (one plane; DisplayMpo3 0 ignored: a NULL slot bugchecks 0xD1 at teardown)") : "not registered",
              prm.display_mpo3, prm.ddi_version);
    agx_trace("DriverEntry DDI table filled", 0, 0);

    /* 006: no control device here any more (AddDevice creates it, the last RemoveDevice deletes it): a DriverEntry-created device object pinned the image after remove-device (sc stop 1052, no in-place replace) */
    /* dxgkrnl marks every ACPI-bus adapter as the POST device (DpiFdoDetectPostDevice) and then rejects our render-only adapter at StartAdapter (M1-PREP 15.1, Code 43). This value (Microsoft's own spelling, "Deivce") turns the auto-detection off; dxgkrnl reads it per adapter start, which is after DriverEntry. It cannot be an INF AddReg (HKLM is not isolated, infverif /w refuses it). Non-fatal. */
    {
        UNICODE_STRING key, val;
        OBJECT_ATTRIBUTES oa;
        HANDLE h = NULL;
        ULONG one = g_disp_registered ? 0u : 1u, disp = 0; /* DISPLAY.md 2A: 0 with DisplayMode 1 (the display adapter must be the POST device), 1 otherwise (render-only, as before) */
        ULONG disp_gdi = g_disp_registered ? 1u : 0u; /* DISPLAY.md 8 (052): DisableGdiContextGpuVa, 1 with DisplayMode 1 */
        NTSTATUS pst;
        RtlInitUnicodeString(&key, L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers");
        RtlInitUnicodeString(&val, L"DisableAutoAcpiPostDeivce");
        InitializeObjectAttributes(&oa, &key, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        pst = ZwCreateKey(&h, KEY_SET_VALUE, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, &disp);
        if (NT_SUCCESS(pst)) {
            /* DISPLAY.md 8 (052): with the display on, the CDD's GDI context must not be GPU-VA. dxgkrnl's DXGADAPTER::ReadConfig (rva 100b60, called from DXGADAPTER::Initialize, i.e. per adapter
             * start, after DriverEntry) reads GraphicsDrivers\DisableGdiContextGpuVa into adapter+0xcb0, and SESSION_ADAPTER::CreateCddDevice passes "VA" = NodeSupportsGpuVa(node 0) && !that.
             * There is no driver cap for it. A VA GDI context needs an aperture DMA segment (AgxDdiCreateContext); a non-VA one gets contiguous DMA buffers, completed by AgxDdiSubmitCommand.
             * 0 with DisplayMode 0 (dxgkrnl's default; no CDD runs on a render-only adapter). Written before DisableAutoAcpiPostDeivce so that value's status is the one logged last, as before. */
            UNICODE_STRING gval;
            NTSTATUS gst;

            RtlInitUnicodeString(&gval, L"DisableGdiContextGpuVa");
            gst = ZwSetValueKey(h, &gval, 0, REG_DWORD, &disp_gdi, sizeof(disp_gdi));
            agx_crumb("DriverEntry: DisableGdiContextGpuVa=%lu status 0x%08lx%s", disp_gdi, (unsigned long)gst, NT_SUCCESS(gst) ? "" : " FAILED (the CDD context will be refused)");
            pst = ZwSetValueKey(h, &val, 0, REG_DWORD, &one, sizeof(one));
            ZwClose(h);
        }
        agx_crumb("DriverEntry: DisableAutoAcpiPostDeivce=%lu status 0x%08lx%s", one, (unsigned long)pst, NT_SUCCESS(pst) ? "" : " FAILED (non-fatal)");
        agx_trace("DriverEntry POST-device value", pst, !NT_SUCCESS(pst));
    }
    /* DISPLAY.md 8 (055): DisplayOnly 1 with DisplayMode 1 = the display-only driver of wddm/agx_wdod.c (dod/agx_dod.c): no render node, DWM on WARP. The full table above is not registered.
     * DISPLAY.md 8 (058): StartMode 0 with DisplayMode 1 takes the same table. dwmcore composes on a D3D11 device of the adapter that owns the output (CD3DDevice::CreateD3D11Device) and fails fast
     * with 0x889800b0 after 61 frames without one; a display + render adapter whose GPU is not started can give it none, while dxgkrnl pairs a display-only adapter with WARP for the UMD query
     * (DxgkpGetPairingAdapters), the path that showed the desktop in 055. */
    if (g_disp_registered && (prm.display_only || prm.start_mode == 0)) {
        if (!prm.display_only)
            agx_crumb("DriverEntry: DisplayMode 1 with StartMode 0: the GPU is not started, so DWM could get no D3D11 device on a render adapter (dwmcore fail-fast 0x889800b0): display-only");
        agx_crumb("DriverEntry: DisplayOnly 1: registering as a display-only driver (KMDOD): no render node, no GPU, no UMD; DWM renders with WARP");
        if (prm.display_mode == 3)
            agx_crumb("DriverEntry: DisplayMode 3 needs StartMode 1 and DisplayOnly 0 (DWM on our GPU): this load takes the display-only table as DisplayMode 2 (084)");
        agx_wdod_config(prm.display_mode == 3 ? 2u : (unsigned)prm.display_mode, (unsigned)prm.display_async, (unsigned)prm.display_hz, (unsigned)prm.display_flip_bufs, (unsigned)prm.display_flip_hold,
                        (unsigned)prm.display_flip_latch); /* DISPLAY.md 10 (068); 10.14 (075) */
        agx_wdod_config2((unsigned)prm.display_hw_cursor, (unsigned)prm.display_vsync_phase); /* DISPLAY.md 10.15 (076) */
        agx_wdod_config3((unsigned)prm.display_flip_gate); /* DISPLAY.md 10.16 (077) */
        agx_wdod_config4((unsigned)prm.display_flip_cache); /* DISPLAY.md 10.19 (080) */
        agx_wdod_config5((unsigned)prm.display_flip_cadence, (unsigned)prm.display_flip_margin, (unsigned)prm.display_flip_gone); /* DISPLAY.md 10.18 (079) */
        agx_wdod_config6((unsigned)prm.display_flip_direct, (unsigned)prm.display_copy_threads); /* DISPLAY.md 10.20 (083) */
        agx_wdod_config8((unsigned)prm.display_present_rows, (unsigned)prm.display_flip_post_ready, (unsigned)prm.display_miss_log); /* DISPLAY.md 17 (119) */
        st = agx_wdod_driver_entry(DriverObject, RegistryPath);
        agx_crumb("DriverEntry: DxgkInitializeDisplayOnlyDriver -> 0x%08lx", (unsigned long)st);
        agx_crumb_pcr_flush("DriverEntry display-only");
        return st;
    }
    agx_crumb("DriverEntry: before DxgkInitialize");
    st = DxgkInitialize(DriverObject, RegistryPath, &init);
    agx_trace("DriverEntry DxgkInitialize", st, !NT_SUCCESS(st));
    if (!NT_SUCCESS(st))
        return st;
    agx_crumb("DriverEntry: GpuMmu DDIs %s, MemModel %lu", g_mm_registered ? "registered" : "NOT registered", prm.mem_model);
    agx_trace("DriverEntry done", 0, 0);
    return STATUS_SUCCESS;
}
