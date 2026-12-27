// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* See agx_wddm_aux.h. Windows-only (EWDK), never run on the host. */
#include <ntddk.h>
#include <dispmprt.h> /* DXGKDDI_INTERFACE_VERSION */
#include <wdmsec.h>
#include <initguid.h> /* DEFINE_GUID of agxsys_ioctl.h is instantiated here, once */
#include <ntstrsafe.h>

#include "agx.h"
#include "agx_gpu.h"
#include "agx_gpudiag.h"
#include "agx_knob.h"
#include "agx_rndjob.h"
#include "agx_wddm_aux.h"
#include "agx_crumb.h"
#include "agx_regq.h"
#include "agx_logbuf.h" /* agx_log_is_error */
#include "agx_sdcheck.h"

#define AGX_AUX_TAG 'xuaA'
#define AGX_CTL_NT_NAME L"\\Device\\AgxKmdCtl"
#define AGX_CTL_DOS_NAME L"\\DosDevices\\AgxKmdCtl"

static WCHAR g_reg_path[256]; /* the service key, for the Parameters subkey and the breadcrumbs */

/* LogLevel (Parameters, REG_DWORD, read at DriverEntry): 0 (default) = DbgPrintEx only for lines that report a failure (agx_log_is_error: a zero counter such as "(0 failed)" is not one; kd over a
 * 115200 serial link made every frame ~6 s, M2-PREP 32/33, and the 088 display boot crawled at about a tenth of real time under the per-context unbind line); 1 = every line goes to DbgPrintEx;
 * 2 = every line and every sample of the hot paths (agx_log_hot) is written. Levels 0 and 1 pass at most AGX_AUX_DBG_BURST DbgPrintEx lines per AGX_AUX_DBG_WIN_MS window (090: a DbgPrint
 * with kd enabled stops every CPU for the serial packet, so no log line of any rate may reach it unbounded); the suppressed lines are counted (agx_aux_dbg_suppressed) and one summary line says
 * how many when the next window opens. The crumb ring, the xlog and the P-LOG mirror always get every line agx_log writes. */
volatile LONG g_agx_log_level;
#define AGX_AUX_DBG_WIN_MS 2000u
#define AGX_AUX_DBG_BURST 16
static volatile LONG64 g_dbg_win;      /* the window number (interrupt time / AGX_AUX_DBG_WIN_MS) the counters belong to */
static volatile LONG g_dbg_in_win;     /* DbgPrintEx lines let through in this window */
static volatile LONG g_dbg_cut_win;    /* suppressed in this window, for the summary line */
static volatile LONG64 g_dbg_cut_total;

unsigned long long agx_aux_dbg_suppressed(void)
{
    return (unsigned long long)InterlockedCompareExchange64(&g_dbg_cut_total, 0, 0);
}

/* any IRQL: interlocked counters only. Returns 1 when one more DbgPrintEx line fits the current window. */
static _Bool agx_aux_dbg_take(void)
{
    const LONG64 win = (LONG64)(KeQueryInterruptTime() / (10000ull * AGX_AUX_DBG_WIN_MS));
    const LONG64 was = InterlockedCompareExchange64(&g_dbg_win, 0, 0);

    if (g_agx_log_level >= 2)
        return 1;
    if (was != win && InterlockedCompareExchange64(&g_dbg_win, win, was) == was) {
        const LONG cut = InterlockedExchange(&g_dbg_cut_win, 0);

        InterlockedExchange(&g_dbg_in_win, 0);
        if (cut != 0)
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL, "agxkmd: %ld debug line(s) suppressed by the rate limit (%d per %u ms; LogLevel 2 = no limit)\n", (long)cut, AGX_AUX_DBG_BURST, AGX_AUX_DBG_WIN_MS);
    }
    if (InterlockedIncrement(&g_dbg_in_win) <= AGX_AUX_DBG_BURST)
        return 1;
    InterlockedIncrement(&g_dbg_cut_win);
    InterlockedIncrement64(&g_dbg_cut_total);
    return 0;
}

_Bool agx_aux_dbg_wanted(const char *text)
{
    if (g_agx_log_level == 0 && !agx_log_is_error(text))
        return 0;
    return agx_aux_dbg_take();
}

void agx_aux_set_regpath(const wchar_t *path, unsigned chars)
{
    unsigned n = chars < 255 ? chars : 255;
    WCHAR sub[300];
    static const struct agx_regq_dw dw[] = {{L"LogLevel", 0}};
    RTL_QUERY_REGISTRY_TABLE q[AGX_REGQ_SLOTS_NOSTR(dw)]; /* one value + terminator */
    ULONG lvl = 0;

    RtlZeroMemory(g_reg_path, sizeof g_reg_path);
    RtlCopyMemory(g_reg_path, path, (SIZE_T)n * sizeof(WCHAR));
    if (NT_SUCCESS(RtlStringCbPrintfW(sub, sizeof sub, L"%ws\\Parameters", g_reg_path))) {
        agx_regq_build(q, (unsigned)(sizeof q / sizeof q[0]), dw, AGX_REGQ_COUNT(dw), &lvl, NULL, NULL);
        if (NT_SUCCESS(RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, sub, q, NULL, NULL)))
            g_agx_log_level = (LONG)lvl;
    }
}

void agx_trace(const char *step, long status, _Bool fail)
{
    WCHAR wstep[64];
    WCHAR val[128];
    size_t i = 0;

    if (fail || agx_aux_dbg_take()) /* 090: a failed step always, the others within the rate limit */
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "agxkmd: %s: 0x%08lx%s\n", step, (unsigned long)status, fail ? " FAILED" : "");
    agx_crumb("T %s: 0x%08lx%s", step, (unsigned long)status, fail ? " FAILED" : ""); /* the hang-proof copy (readable from EL2) */
    if (g_reg_path[0] == 0 || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    for (; step[i] != 0 && i < 63; i++)
        wstep[i] = (WCHAR)(unsigned char)step[i];
    wstep[i] = 0;
    if (!NT_SUCCESS(RtlStringCbPrintfW(val, sizeof val, L"%ws status 0x%08lx", wstep, (unsigned long)status)))
        return;
    (void)RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, g_reg_path, L"LastStep", REG_SZ, val, (ULONG)((wcslen(val) + 1) * sizeof(WCHAR)));
    if (fail)
        (void)RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, g_reg_path, L"LastStartFail", REG_SZ, val, (ULONG)((wcslen(val) + 1) * sizeof(WCHAR)));
}

void agx_aux_note(const wchar_t *name, const char *text)
{
    WCHAR val[128];
    size_t i = 0;

    if (g_reg_path[0] == 0 || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    for (; text[i] != 0 && i < 126; i++)
        val[i] = (WCHAR)(unsigned char)text[i];
    val[i] = 0;
    (void)RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, g_reg_path, (PWSTR)name, REG_SZ, val, (ULONG)((i + 1) * sizeof(WCHAR)));
}

/* ---- parameters ---------------------------------------------------------------------------------------------------------------------- */

#define AGX_DEF_RENDER_BASE L"\\??\\C:\\agx\\render\\ub_tri0"

static unsigned long clampu(unsigned long v, unsigned long lo, unsigned long hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* TDR-0x116.md: dxgkrnl's own TDR limits (documented keys, "for driver development only"), read so the adapter-reset budget matches what TdrIsRecoveryRequired checks. Read only. */
static void agx_params_read_tdr_limits(struct agx_params *p)
{
    static const struct agx_regq_dw dw[] = {{L"TdrLimitCount", offsetof(struct agx_params, tdr_limit_count)}, {L"TdrLimitTime", offsetof(struct agx_params, tdr_limit_time)}};
    RTL_QUERY_REGISTRY_TABLE q[AGX_REGQ_SLOTS_NOSTR(dw)];

    p->tdr_limit_count = 0;
    p->tdr_limit_time = 0;
    agx_regq_build(q, (unsigned)(sizeof q / sizeof q[0]), dw, AGX_REGQ_COUNT(dw), p, NULL, NULL);
    (void)RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers", q, NULL, NULL);
}

void agx_params_read(struct agx_params *p, agx_os *os)
{
    WCHAR path[300];
    UNICODE_STRING base, dflt;
    NTSTATUS st = STATUS_OBJECT_NAME_NOT_FOUND;
    static const struct agx_regq_dw dw[] = {{L"DdiVersion", offsetof(struct agx_params, ddi_version)},
              {L"StartMode", offsetof(struct agx_params, start_mode)},
              {L"HybridDiscrete", offsetof(struct agx_params, hybrid_discrete)},
              {L"ComputeOnly", offsetof(struct agx_params, compute_only)},
              {L"PagingSegmentId", offsetof(struct agx_params, paging_seg_id)},
              {L"SegFlagsExtra", offsetof(struct agx_params, seg_flags_extra)},
              {L"SegmentCount", offsetof(struct agx_params, segment_count)},
              {L"CtlDevice", offsetof(struct agx_params, ctl_device)},
              {L"HookMode", offsetof(struct agx_params, hook_mode)},
              {L"CrumbRangeMiB", offsetof(struct agx_params, crumb_mib)},
              {L"RenderJob", offsetof(struct agx_params, render_job)},
              {L"RenderMs", offsetof(struct agx_params, render_ms)},
              {L"LogKeep", offsetof(struct agx_params, log_keep)},
              {L"MemModel", offsetof(struct agx_params, mem_model)},
              {L"MemSegMiB", offsetof(struct agx_params, mem_seg_mib)},
              {L"TlbiMode", offsetof(struct agx_params, tlbi_mode)},
              {L"MaxRenderCtx", offsetof(struct agx_params, max_render_ctx)},
              {L"PtUpdateMode", offsetof(struct agx_params, pt_update_mode)},
              {L"PtePfn", offsetof(struct agx_params, pte_pfn)},
              {L"PerEngineTdr", offsetof(struct agx_params, per_engine_tdr)},
              {L"TdrInjectHang", offsetof(struct agx_params, tdr_inject_hang)},
              {L"TdrGuard", offsetof(struct agx_params, tdr_guard)},
              {L"RecKeepQueues", offsetof(struct agx_params, rec_keep_queues)},
              {L"RecPbRelease", offsetof(struct agx_params, rec_pb_release)},
              {L"QaiMode", offsetof(struct agx_params, qai_mode)},
              {L"CtxMode", offsetof(struct agx_params, ctx_mode)},
              {L"CapsMode", offsetof(struct agx_params, caps_mode)},
              {L"PagingMode", offsetof(struct agx_params, paging_mode)},
              {L"MmioMode", offsetof(struct agx_params, mmio_mode)},
              {L"GpuMmuDdis", offsetof(struct agx_params, gpummu_ddis)},
              {L"WdPoll", offsetof(struct agx_params, wd_poll)},
              {L"PerfData", offsetof(struct agx_params, perf_data)},
              {L"NodeEngine3D", offsetof(struct agx_params, node_engine_3d)},
              {L"AvdNode", offsetof(struct agx_params, avd_node)},
              {L"TelemTempDeciC", offsetof(struct agx_params, telem_temp_dc)},
              {L"RefuseSubmit", offsetof(struct agx_params, refuse_submit)},
              {L"LatLog", offsetof(struct agx_params, lat_log)},
              {L"SmcDump", offsetof(struct agx_params, smc_dump)},
              {L"SmcTelem", offsetof(struct agx_params, smc_telem)},
              {L"CompletionMode", offsetof(struct agx_params, completion_mode)},
              {L"CompletionSliceUs", offsetof(struct agx_params, completion_slice_us)},
              {L"CompletionBackstopMs", offsetof(struct agx_params, completion_backstop_ms)},
              {L"GpuPowerMaxMw", offsetof(struct agx_params, gpu_power_max_mw)},
              {L"IcacheInv", offsetof(struct agx_params, icache_inv)},
              {L"IcacheSkip", offsetof(struct agx_params, icache_skip)},
              {L"KickLat", offsetof(struct agx_params, kick_lat)},
              {L"KickSpinUs", offsetof(struct agx_params, kick_spin_us)},
              {L"FaultScanOff", offsetof(struct agx_params, fault_scan_off)},
              {L"FaultRec3Off", offsetof(struct agx_params, fault_rec3_off)},
              {L"SelfStopRec", offsetof(struct agx_params, selfstop_rec)},
              {L"KickOnce", offsetof(struct agx_params, kick_once)},
              {L"FlushExact", offsetof(struct agx_params, flush_exact)},
              {L"ChainDepTa", offsetof(struct agx_params, chain_dep_ta)},
              {L"ChainPasses", offsetof(struct agx_params, chain_passes)},
              {L"ChainRtmCap", offsetof(struct agx_params, chain_rtm_cap)},
              {L"ChainLate", offsetof(struct agx_params, chain_late)},
              {L"PbTag", offsetof(struct agx_params, pb_tag)},
              {L"RtmZeroPass", offsetof(struct agx_params, rtm_zero_pass)},
              {L"RenderUserOff", offsetof(struct agx_params, render_user_off)},
              {L"KsmUserOff", offsetof(struct agx_params, ksm_user_off)},
              {L"UmaGuard", offsetof(struct agx_params, uma_guard)},
              {L"RFaultAttr", offsetof(struct agx_params, rfault_attr)},
              {L"BusyCache", offsetof(struct agx_params, busy_cache)},
              {L"JobStamps", offsetof(struct agx_params, job_stamps)},
              {L"LazyInval", offsetof(struct agx_params, lazy_inval)},
              {L"PerfLedger", offsetof(struct agx_params, perf_ledger)},
              {L"UatUserCached", offsetof(struct agx_params, uat_user_cached)},
              {L"BurstFloor", offsetof(struct agx_params, burst_floor)},
              {L"BurstHoldMs", offsetof(struct agx_params, burst_hold_ms)},
              {L"GpuBusyHint", offsetof(struct agx_params, gpu_busy_hint)},
              {L"PerfLog", offsetof(struct agx_params, perf_log)},
              {L"PerfCap", offsetof(struct agx_params, perf_cap)},
              {L"PerfTempC", offsetof(struct agx_params, perf_temp_c)},
              {L"PerfFloor", offsetof(struct agx_params, perf_floor)},
              {L"PerfAfr", offsetof(struct agx_params, perf_afr)},
              {L"PerfPin", offsetof(struct agx_params, perf_pin)},
              {L"PerfTrace", offsetof(struct agx_params, perf_trace)},
              {L"PerfTraceN", offsetof(struct agx_params, perf_trace_n)},
              {L"PerfDemand", offsetof(struct agx_params, perf_demand)},
              {L"PerfUtilTgt", offsetof(struct agx_params, perf_util_tgt)},
              {L"PerfFloorRt", offsetof(struct agx_params, perf_floor_rt)},
              {L"FaIdleTol", offsetof(struct agx_params, fa_idle_tol)},
              {L"FaTimerUs", offsetof(struct agx_params, fa_timer_us)},
              {L"FaFixed", offsetof(struct agx_params, fa_fixed)},
              {L"IdleOffLive", offsetof(struct agx_params, idle_off_live)},
              {L"PerfFwUtil", offsetof(struct agx_params, perf_fwutil)},
              {L"RtmZeroNeed", offsetof(struct agx_params, rtm_zero_need)},
              {L"CacheScope", offsetof(struct agx_params, cache_scope)},
              {L"DevctlPwrCookie", offsetof(struct agx_params, devctl_pwr_cookie)},
              {L"TlbInvAll", offsetof(struct agx_params, tlb_inv_all)},
              {L"UmaReserveFixed", offsetof(struct agx_params, uma_reserve_fixed)},
              {L"UmaBind", offsetof(struct agx_params, uma_bind)},
              {L"UmaTrace", offsetof(struct agx_params, uma_trace)},
              {L"PoolOverflow", offsetof(struct agx_params, pool_overflow)},
              {L"DisplayMode", offsetof(struct agx_params, display_mode)},
              {L"DisplayCopyHz", offsetof(struct agx_params, display_copy_hz)},
              {L"DisplayTestPattern", offsetof(struct agx_params, display_test_pattern)},
              {L"DisplayFbClean", offsetof(struct agx_params, display_fb_clean)},
              {L"DisplayOnly", offsetof(struct agx_params, display_only)},
              {L"DisplayFlipTest", offsetof(struct agx_params, display_flip_test)},
              {L"DisplayAsyncPresent", offsetof(struct agx_params, display_async)},
              {L"DisplayHz", offsetof(struct agx_params, display_hz)},
              {L"DisplayFlipBuffers", offsetof(struct agx_params, display_flip_bufs)},
              {L"DisplayFlipHold", offsetof(struct agx_params, display_flip_hold)},
              {L"DisplayFlipLatch", offsetof(struct agx_params, display_flip_latch)},
              {L"DisplayHwCursor", offsetof(struct agx_params, display_hw_cursor)},
              {L"DisplayVsyncPhase", offsetof(struct agx_params, display_vsync_phase)},
              {L"DisplayFlipGate", offsetof(struct agx_params, display_flip_gate)},
              {L"DisplayFlipCache", offsetof(struct agx_params, display_flip_cache)},
              {L"DisplayFlipCadence", offsetof(struct agx_params, display_flip_cadence)},
              {L"DisplayFlipMargin", offsetof(struct agx_params, display_flip_margin)},
              {L"DisplayFlipGone", offsetof(struct agx_params, display_flip_gone)},
              {L"DisplayFullFence", offsetof(struct agx_params, display_full_fence)},
              {L"DisplayFullClean", offsetof(struct agx_params, display_full_clean)},
              {L"DisplayDirectFlip", offsetof(struct agx_params, display_direct_flip)},
              {L"DisplayMpo3", offsetof(struct agx_params, display_mpo3)},
              {L"DisplayMpo3Vsync", offsetof(struct agx_params, display_mpo3_vsync)},
              {L"DisplayExt", offsetof(struct agx_params, display_ext)},
              {L"DisplayExtCopy", offsetof(struct agx_params, display_ext_copy)},
              {L"DisplayExtHzMax", offsetof(struct agx_params, display_ext_hz_max)},
              {L"DisplayFlipDirect", offsetof(struct agx_params, display_flip_direct)},
              {L"DisplayCopyThreads", offsetof(struct agx_params, display_copy_threads)},
              {L"DisplayPresentRows", offsetof(struct agx_params, display_present_rows)},
              {L"DisplayFlipPostReady", offsetof(struct agx_params, display_flip_post_ready)},
              {L"DisplayMissLog", offsetof(struct agx_params, display_miss_log)},
              {L"FenceInOrder", offsetof(struct agx_params, fence_in_order)}};
    RTL_QUERY_REGISTRY_TABLE q[AGX_REGQ_SLOTS(dw)]; /* sized from dw[]: values + RenderBase + terminator */

    /* 009: default 0xE003 (WDDM 2.9), not the compile-time 0xF003 (3.0). VIDMM_GLOBAL::CreateOneAllocation (dxgmms2 10.0.28000.3501, source line 0xeb2) fails every CpuVisible allocation of a driver that claims WDDM >= 3.0 (the
     * adapter's WDDM number >= 3000) unless one segment of the allocation's set is an aperture / ReservedSysMem segment (M2-PREP 28): pfnAllocateCb = E_INVALIDARG. Our one segment is a dedicated CpuVisible UMA segment. */
    p->ddi_version = 0xE003;
    p->start_mode = 1;
    p->hybrid_discrete = 0; /* WinPE crumbs: with 1 dxgkrnl stopped the adapter right after DRIVERCAPS (M1 hang hunt) */
    p->compute_only = 0;
    p->paging_seg_id = 0; /* m1e: 0 = paging buffer in system memory; a non-aperture segment fails VidMmInitDmaPool (line 0x838) */
    p->segment_count = 1;
    p->seg_flags_extra = 0;
    p->ctl_device = 1;
    p->hook_mode = 1;
    p->gpummu_ddis = 1;
    p->crumb_pa = 0;
    p->crumb_mib = 0;
    p->render_job = 0;
    p->render_ms = 10000;
    p->log_keep = 48;
    p->mem_model = 0;
    p->mem_seg_mib = 256;
    p->tlbi_mode = 2; /* TLB.md: the monitor's HVC (falls back to 1 = EL1 on a monitor without it); 0 loses a render slot per process (a context cannot be parked without the TLB invalidate) */
    p->max_render_ctx = AGX_WDDM_MAX_RENDER_CTX_DEFAULT;
    p->pool_overflow = 1;
    p->pt_update_mode = 2;
    p->pte_pfn = 1;
    p->per_engine_tdr = 0;
    p->tdr_inject_hang = 0;
    p->tdr_guard = 1;
    p->rec_keep_queues = 0;
    p->rec_pb_release = 1;
    p->qai_mode = 1; /* m1e: type 15 answered (with the FDO handle); types 26 / 27 (bit value 2) and 34 (4) stay off (7 made the M5 die hard in WinPE, M1-PREP 12.3) */
    p->ctx_mode = 0;
    p->caps_mode = 0;
    p->paging_mode = 1;
    p->mmio_mode = 1;
    p->wd_poll = 0; /* off by default: build-specific RVAs */
    p->perf_data = 1;
    p->node_engine_3d = 1;
    p->avd_node = 0;
    p->telem_temp_dc = 0;
    p->refuse_submit = 0;
    p->lat_log = 0;
    p->smc_telem = 1;
    p->gpu_power_max_mw = 0;
    p->completion_mode = 1; /* INTEGRATION.md 029: hardware-proven faster everywhere (M2-PREP 70 item 6); still needs the outbox interrupt in _CRS, else poll mode */
    p->completion_slice_us = 2000;
    p->completion_backstop_ms = 50;
    p->icache_inv = 2;   /* INTEGRATION.md 066: kept on hardware (M2-PREP 78); IcacheInv 1 = every devctl waited, 0 = off */
    p->icache_skip = 1; /* PERF.md section 8; INTEGRATION.md 066: kept (M2-PREP 83, with the UMD's CodeSame 1); 0 = off */
    p->kick_lat = 0;     /* PERF.md section 9 */
    p->kick_spin_us = 400; /* INTEGRATION.md 066: kept (M2-PREP 85); 0 = off */
    p->kick_once = 0;
    p->flush_exact = 1; /* DEF219: on (registry FlushExact 0 = the whole block, the old behaviour) */
    p->chain_dep_ta = 0; /* CHAIN stage 0a: off */
    p->chain_passes = 0; /* CHAIN stage 1: off */
    p->chain_rtm_cap = 0; /* RTMCAP: off */
    p->chain_late = 0; /* DWMCHAIN: off */
    p->pb_tag = 0; /* CHAIN3: auto (a fresh tag per new binding); 1 = the old constant */
    p->rtm_zero_pass = 1; /* RTMCAP: zero every pass, as before */
    p->render_user_off = AGX_RND_USER_OFF_DEFAULT; /* SECDEF: the hardware-proven sets (SECTRIALS on 199); a registry value (0 = the 199 masks) overrides */
    p->ksm_user_off = AGX_KSM_USER_OFF_DEFAULT;
    p->uma_guard = AGX_UMA_GUARD_DEFAULT;     /* SECNEXT: check and log; the registry (0 = rollback) overrides */
    p->rfault_attr = AGX_RFAULT_ATTR_DEFAULT; /* SECNEXT: named non-dwm processes only (rfa_ok); the registry (0 = rollback) overrides */
    p->selfstop_rec = 1; /* KMDLATCH: default ON; the registry SelfStopRec 0 = rollback */
    p->perf_log = p->perf_cap = p->perf_temp_c = p->perf_floor = p->perf_afr = p->perf_pin = 0; /* PERF.md section 10 */
    p->perf_temp_c = 95; /* INTEGRATION.md 066: kept (M2-PREP 86); PerfTempC 0 = no thermal back-off */
    p->perf_afr = 4;     /* INTEGRATION.md 066: kept (M2-PREP 86, compute +30-40 %); PerfAfr 0 = not written */
    p->perf_trace = 0;
    p->perf_trace_n = 500;
    p->perf_demand = p->perf_util_tgt = 0;
    p->perf_floor_rt = p->fa_idle_tol = p->fa_timer_us = p->fa_fixed = p->idle_off_live = 0; /* GPUFLOOR */
    p->perf_fwutil = 0; /* PERF.md section 12.5 */
    p->busy_cache = 1;  /* PERF.md section 13; INTEGRATION.md 066: bit 0 kept (M2-PREP 90); bit 1 (deferral with the display on) stays off; BusyCache 0 = the 061 behaviour */
    p->job_stamps = 0;
    p->lazy_inval = 7;  /* DEF219 (lead decision 2026-12-02, NP-M120 arm B: KMD per job 1194 -> 582 us, testufo 94 -> 109 fps): all three NP-S1 bits on; registry LazyInval 0 = the old behaviour */
    p->perf_ledger = 0; /* NATIVE-PERF S0 */
    p->uat_user_cached = 0; /* CACHEMAP: 0x308 unchanged */
    p->burst_floor = p->burst_hold_ms = 0; /* BURSTFLOOR: off */
    p->gpu_busy_hint = 0; /* R29(b): off, no hypercall */
    p->rtm_zero_need = 1; /* INTEGRATION.md 029: default on (M2-PREP 71 (c): no hash changed, ~1.0 ms per render frame); RtmZeroNeed 0 = the whole buffer */
    p->cache_scope = 7; /* INTEGRATION.md 029: bit 0 default on (M2-PREP 71 (d)); INTEGRATION.md 066: bit 1 render cache scope (M2-PREP 73) and bit 2 target invalidate deferral (M2-PREP 83, 90) kept; CacheScope 0 = every extent always */
    p->devctl_pwr_cookie = 1;
    p->tlb_inv_all = 0;
    p->display_mode = 0; /* DISPLAY.md: render-only unless the owner sets 1 */
    p->display_copy_hz = 0; /* DISPLAY.md 8 (048): 0 = agx_disp_pace's default, 10 Hz */
    p->display_test_pattern = 0; /* DISPLAY.md 8 (055): off */
    p->display_fb_clean = 0;
    p->display_only = 0;
    p->display_flip_test = p->display_async = p->display_hz = 0; /* DISPLAY.md 10 (068) */
    p->display_flip_bufs = 3;  /* DISPLAY.md 10.14 (075) */
    p->display_flip_hold = 4;    /* 077 (DISPLAY.md 10.16): auto */
    p->display_flip_latch = 0; /* DISPLAY.md 10.15 (076): dxgkrnl's BLTQUEUE already runs DWM's presents at our vsync, so the latch only added a period */
    p->display_hw_cursor = 1;    /* 076: the pointer drawn into the flip buffers at the tick (DisplayMode 2) */
    p->display_vsync_phase = 6; /* DISPLAY.md 17 (119): the tick 6 % (0.5 ms at 120 Hz) after dxgkrnl's vsync-count boundary; 076's 25 % left DWM a 2.4 ms window in which the count
                                 * was new and nothing was blitted yet */
    p->display_flip_gate = 100;  /* 077: a flip is displayed one period after its commit; the next one leaves only then */
    p->display_flip_cache = 0;   /* 080: write-combined flip buffers, cleaned at allocation, DSB SY after every build */
    p->display_flip_cadence = 1; /* 079 (DISPLAY.md 10.18): flips at the grid ticks, EL2's gate from the submit */
    p->display_flip_margin = 1500; /* 079: that gate ends this many us before one period */
    p->display_flip_gone = 0;      /* 079: 1 = a flip is displayed when EL2's op 0x13 poll says the DCP no longer holds it */
    p->display_full_fence = 1;     /* 084 (DISPLAY.md 12): DisplayMode 3 flips wait for the render submissions queued before them */
    p->display_full_clean = 0;     /* 084: 1 = DC CIVAC over the whole primary before every SHOW (A/B) */
    p->display_direct_flip = 1;    /* PRIMARYLOSS.md: SupportDirectFlip in DisplayMode 3 (d3d12core strips ALLOW_DISPLAY without it) */
    p->display_mpo3 = 1;           /* MPO3.md: DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3 in the DisplayMode 3 table (dxgkrnl calls it without a NULL check) */
    p->display_ext = 1;            /* W3 B4: DisplayExt 1 (default since the TB5 default plan) = the external displays, only with DisplayMode 3 and CAP_DISPLAYS; else one source */
    p->display_ext_copy = 0;       /* W3 B4: 1 = every external frame through the CPU copy */
    p->display_ext_hz_max = 60;    /* the 5K120 mode needs the two-pipe route (dcpext0+1), not built: only up to 60 Hz is offered unless this is raised */
    p->display_mpo3_vsync = 1;     /* MPO3.md: the vsync of an MPO3 flip as CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2 (layer 0, PresentId) */
    p->display_flip_direct = 50;   /* 083 (DISPLAY.md 10.20): a present covering >= 50 % of the screen goes straight into a flip buffer (one copy, the shadow follows lazily) */
    p->display_copy_threads = 3;   /* 083: helper threads that take bands of a big copy next to the worker (0 = the worker alone) */
    p->display_present_rows = 1;   /* 119 (DISPLAY.md 17): lock only the rows of DWM's source that the present's rectangles span */
    p->display_flip_post_ready = 1; /* 119: a built frame flips once the flip before is gone, not at the next tick */
    p->display_miss_log = 1;       /* 119: the per-second miss lines */
    p->fence_in_order = 0;
    RtlInitUnicodeString(&dflt, AGX_DEF_RENDER_BASE);
    RtlZeroMemory(p->render_base_buf, sizeof p->render_base_buf);
    RtlCopyMemory(p->render_base_buf, dflt.Buffer, dflt.Length);
    p->render_base_len = dflt.Length;
    base.Buffer = p->render_base_buf;
    base.Length = dflt.Length;
    base.MaximumLength = (USHORT)(sizeof p->render_base_buf - sizeof(WCHAR));
    if (g_reg_path[0] != 0 && NT_SUCCESS(RtlStringCbPrintfW(path, sizeof path, L"%ws\\Parameters", g_reg_path))) {
        agx_regq_build(q, (unsigned)(sizeof q / sizeof q[0]), dw, AGX_REGQ_COUNT(dw), p, L"RenderBase", &base);
        st = RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, path, q, NULL, NULL);
    }
    p->start_mode = clampu(p->start_mode, 0, 2);
    p->hybrid_discrete = p->hybrid_discrete ? 1 : 0;
    p->display_mode = p->display_mode <= 3 ? p->display_mode : 0; /* 1 turns the display on (2A copies), 2 = 2A + flips through the monitor (DISPLAY.md 10, 068), 3 = the full path with flips of DWM's
                                                                     * primaries (DISPLAY.md 12, 084); anything else is off */
    p->display_copy_hz = clampu(p->display_copy_hz, 0, 60);
    p->display_test_pattern = p->display_test_pattern <= 2 ? p->display_test_pattern : 0;
    p->display_fb_clean = p->display_fb_clean == 1 ? 1 : 0;
    p->display_only = p->display_only == 1 ? 1 : 0;
    p->display_flip_test = p->display_flip_test == 1 ? 1 : 0;
    p->display_async = p->display_async == 1 ? 1 : 0;
    p->display_hz = (p->display_hz == 60 || p->display_hz == 120) ? p->display_hz : 0;
    p->display_flip_bufs = clampu(p->display_flip_bufs, 2, 4);
    p->display_flip_hold = clampu(p->display_flip_hold, 0, 4);
    p->display_flip_latch = p->display_flip_latch ? 1 : 0;
    p->display_hw_cursor = p->display_hw_cursor ? 1 : 0;
    p->display_vsync_phase = clampu(p->display_vsync_phase, 0, 100);
    p->display_flip_gate = clampu(p->display_flip_gate, 0, 300);
    p->display_flip_cache = p->display_flip_cache <= 2 ? p->display_flip_cache : 0;
    p->display_flip_cadence = p->display_flip_cadence ? 1 : 0;
    p->display_flip_margin = clampu(p->display_flip_margin, 0, 4000);
    p->display_flip_gone = p->display_flip_gone ? 1 : 0;
    p->display_full_fence = p->display_full_fence ? 1 : 0;
    p->display_full_clean = p->display_full_clean ? 1 : 0;
    p->display_direct_flip = p->display_direct_flip ? 1 : 0;
    p->display_mpo3 = p->display_mpo3 ? 1 : 0;
    p->display_mpo3_vsync = p->display_mpo3_vsync ? 1 : 0;
    p->display_ext = p->display_ext ? 1 : 0;
    p->display_ext_copy = p->display_ext_copy ? 1 : 0;
    p->display_flip_direct = clampu(p->display_flip_direct, 0, 100);
    p->display_copy_threads = clampu(p->display_copy_threads, 0, 3);
    p->display_present_rows = p->display_present_rows ? 1 : 0;
    p->display_flip_post_ready = p->display_flip_post_ready ? 1 : 0;
    p->display_miss_log = p->display_miss_log ? 1 : 0;
    p->fence_in_order = p->fence_in_order == 1 ? 1 : 0;
    p->compute_only = p->compute_only ? 1 : 0;
    p->per_engine_tdr = p->per_engine_tdr ? 1 : 0;
    p->tdr_inject_hang = p->tdr_inject_hang ? 1 : 0;
    p->tdr_guard = p->tdr_guard ? 1 : 0;
    agx_params_read_tdr_limits(p);
    p->rec_keep_queues = p->rec_keep_queues ? 1 : 0;
    p->rec_pb_release = p->rec_pb_release ? 1 : 0;
    p->segment_count = p->segment_count ? 1 : 0;
    p->ctl_device = p->ctl_device ? 1 : 0;
    p->hook_mode = p->hook_mode ? 1 : 0;
    p->wd_poll = p->wd_poll ? 1 : 0;
    p->gpummu_ddis = p->gpummu_ddis ? 1 : 0;
    p->perf_data = p->perf_data ? 1 : 0;
    p->node_engine_3d = p->node_engine_3d ? 1 : 0;
    p->telem_temp_dc = clampu(p->telem_temp_dc, 0, 1500);
    p->smc_telem = p->smc_telem ? 1 : 0;
    p->gpu_power_max_mw = clampu(p->gpu_power_max_mw, 0, 1000000);
    p->completion_mode = p->completion_mode ? 1 : 0;
    p->icache_inv = clampu(p->icache_inv, 0, 2); /* PERF.md section 6: 2 = the last of the three devctls waited only */
    p->rtm_zero_need = p->rtm_zero_need ? 1 : 0;
    p->cache_scope &= 7u; /* PERF.md section 8: bit 2 = render invalidate deferral */
    p->icache_skip = p->icache_skip ? 1u : 0u;
    p->kick_lat &= 1u;
    p->kick_spin_us = clampu(p->kick_spin_us, 0, 2000);
    p->kick_once = p->kick_once ? 1u : 0u;
    p->flush_exact = p->flush_exact > 1 ? 0 : p->flush_exact;
    p->chain_dep_ta = p->chain_dep_ta > 2 ? 0 : p->chain_dep_ta;
    p->chain_passes = p->chain_passes > 8 ? 0 : p->chain_passes; /* == AGX_RND_CHAIN_SLOTS */
    p->chain_rtm_cap = p->chain_rtm_cap > 4096 ? 0 : p->chain_rtm_cap;
    p->chain_late = p->chain_late > 1 ? 0 : p->chain_late;
    p->rtm_zero_pass = p->rtm_zero_pass ? 1u : 0u;
    p->fault_scan_off = p->fault_scan_off ? 1u : 0u;
    p->fault_rec3_off = p->fault_rec3_off ? 1u : 0u;
    p->selfstop_rec = p->selfstop_rec ? 1u : 0u;
    if (os != NULL && (p->render_user_off & AGX_RND_USER_OFF_KEEP)) /* SECDEF: PML / PMB / RTM can never leave the user context */
        agx_log(os, "agxkmd: SECDEF: RenderUserOff 0x%lx asks to remove PML / PMB / RTM from the user contexts (0x%lx): refused, the GPU needs them there\n", p->render_user_off, p->render_user_off & AGX_RND_USER_OFF_KEEP);
    {
        const unsigned long ug = p->uma_guard, ra = p->rfault_attr;

        p->uma_guard = agx_secnext_knob(ug, 2ul, AGX_UMA_GUARD_DEFAULT); /* SECNEXT: out of range is refused: the default */
        p->rfault_attr = agx_secnext_knob(ra, 1ul, AGX_RFAULT_ATTR_DEFAULT);
        if (os != NULL && p->uma_guard != ug)
            agx_log(os, "agxkmd: SECNEXT: UmaGuard %lu is out of range (0..2): the default %u is used\n", ug, (unsigned)AGX_UMA_GUARD_DEFAULT);
        if (os != NULL && p->rfault_attr != ra)
            agx_log(os, "agxkmd: SECNEXT: RFaultAttr %lu is out of range (0..1): the default %u is used\n", ra, (unsigned)AGX_RFAULT_ATTR_DEFAULT);
    }
    p->render_user_off &= AGX_RND_USER_OFF_VALID; /* SECS0: bits outside the switchable sets are ignored */
    p->ksm_user_off &= AGX_KSM_USER_OFF_VALID;
    p->perf_log = p->perf_log ? 1u : 0u;
    p->perf_cap = clampu(p->perf_cap, 0, 13);
    p->perf_temp_c = p->perf_temp_c == 0 ? 0 : clampu(p->perf_temp_c, 60, 110);
    p->perf_floor = clampu(p->perf_floor, 0, 13);
    p->perf_afr = clampu(p->perf_afr, 0, 13);
    p->perf_pin = clampu(p->perf_pin, 0, 13);
    p->perf_trace = p->perf_trace == 0 ? 0 : clampu(p->perf_trace, 20, 2000);
    p->perf_trace_n = clampu(p->perf_trace_n, 1, 4000);
    p->perf_demand = clampu(p->perf_demand, 0, 13);
    p->perf_util_tgt = clampu(p->perf_util_tgt, 0, 100);
    p->perf_floor_rt = clampu(p->perf_floor_rt, 0, 13); /* GPUFLOOR */
    p->fa_idle_tol = clampu(p->fa_idle_tol, 0, 90);
    p->fa_timer_us = clampu(p->fa_timer_us, 0, 8000); /* the captured stage timers span 1000..8000 us (the fill clamps 1..999 up to 1000) */
    p->fa_fixed = clampu(p->fa_fixed, 0, 13);
    p->idle_off_live = p->idle_off_live ? 1 : 0;
    p->perf_fwutil = p->perf_fwutil ? 1 : 0;
    p->busy_cache &= 3u; /* PERF.md section 13: bit 0 paging settle only before a CPU transfer / fill, bit 1 deferral with the display on */
    p->job_stamps = p->job_stamps ? 1 : 0;
    p->lazy_inval &= 7u; /* NP-S1 */
    p->perf_ledger = clampu(p->perf_ledger, 0, 2); /* NATIVE-PERF S0 */
    p->uat_user_cached = clampu(p->uat_user_cached, 0, 1); /* CACHEMAP */
    p->burst_floor = clampu(p->burst_floor, 0, 13); /* BURSTFLOOR */
    p->burst_hold_ms = clampu(p->burst_hold_ms, 0, 5000);
    p->gpu_busy_hint = clampu(p->gpu_busy_hint, 0, 1); /* R29(b) */
    p->devctl_pwr_cookie = p->devctl_pwr_cookie ? 1 : 0;
    p->completion_slice_us = clampu(p->completion_slice_us, 200, 50000);
    p->completion_backstop_ms = clampu(p->completion_backstop_ms, 5, 1000);
    agx_crumb_wdpoll_enable((int)p->wd_poll);
    p->crumb_pa = (unsigned long long)p->crumb_mib << 20; /* a REG_QWORD cannot be read with RTL_QUERY_REGISTRY_DIRECT here (the first ULONG of the target is taken as a length), so the range base is in MiB */
    p->render_job = p->render_job ? 1 : 0;
    p->render_ms = clampu(p->render_ms, 100, 120000);
    p->log_keep = clampu(p->log_keep, 0, 72);
    p->mem_model = clampu(p->mem_model, 0, 2);
    p->mem_seg_mib = clampu(p->mem_seg_mib, 16, 4096);
    p->tlbi_mode = clampu(p->tlbi_mode, 0, 3);
    p->tlb_inv_all = clampu(p->tlb_inv_all, 0, 2);
    p->max_render_ctx = clampu(p->max_render_ctx, 1, AGX_GPU_RCTX_SLOTS);
    p->pool_overflow = p->pool_overflow ? 1 : 0;
    p->uma_reserve_fixed = clampu(p->uma_reserve_fixed, 0, 0x200);
    p->uma_bind = p->uma_bind ? 1 : 0;
    p->uma_trace = p->uma_trace ? 1 : 0;
    p->pt_update_mode = clampu(p->pt_update_mode, 0, 2);
    p->pte_pfn = p->pte_pfn ? 1 : 0;
    if (p->seg_flags_extra & 0x1000ul) { /* swap2: ReservedSysMem is VidMm's flag for its own system-memory segment; on our carve-out it bugchecked 0x10E (0x34, 0x11) after StartDevice (M2-PREP 56) */
        p->seg_flags_extra &= ~0x1000ul;
        if (os != NULL)
            agx_log(os, "agxkmd: SegFlagsExtra: ReservedSysMem (0x1000) removed, it bugchecks 0x10E on this segment (M2-PREP 56); using 0x%lx\n", p->seg_flags_extra);
    }
    if (base.Length == 0 || base.Length > base.MaximumLength) { /* an empty / broken string value: the default */
        RtlZeroMemory(p->render_base_buf, sizeof p->render_base_buf);
        RtlCopyMemory(p->render_base_buf, dflt.Buffer, dflt.Length);
        p->render_base_len = dflt.Length;
    } else {
        p->render_base_len = base.Length;
    }
    if (os != NULL) {
        base.Length = p->render_base_len;
        agx_log(os, "agxkmd: params (registry %s 0x%lx): ddi 0x%lx mode %lu hybrid %lu compute-only %lu paging seg %lu segments %lu ctl %lu hook %lu render job %lu %lu ms base %wZ\n", NT_SUCCESS(st) ? "ok" : "absent / partial",
                (unsigned long)st, p->ddi_version, p->start_mode, p->hybrid_discrete, p->compute_only, p->paging_seg_id, p->segment_count, p->ctl_device, p->hook_mode, p->render_job, p->render_ms, &base);
    }
}

void agx_params_read_start(struct agx_params *p, agx_os *os)
{
    WCHAR path[300];
    NTSTATUS st = STATUS_OBJECT_NAME_NOT_FOUND;
    static const struct agx_regq_dw dw[] = {{L"SharedGpuOnly", offsetof(struct agx_params, shared_gpu_only)}};
    RTL_QUERY_REGISTRY_TABLE q[AGX_REGQ_SLOTS_NOSTR(dw)];

    p->shared_gpu_only = 0;
    if (g_reg_path[0] != 0 && NT_SUCCESS(RtlStringCbPrintfW(path, sizeof path, L"%ws\\Parameters", g_reg_path))) {
        agx_regq_build(q, (unsigned)(sizeof q / sizeof q[0]), dw, AGX_REGQ_COUNT(dw), p, NULL, NULL);
        st = RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, path, q, NULL, NULL);
    }
    p->shared_gpu_only = p->shared_gpu_only ? 1 : 0;
    if (os != NULL)
        agx_log(os, "agxkmd: SharedGpuOnly %lu (registry %s 0x%lx): %s\n", p->shared_gpu_only, NT_SUCCESS(st) ? "ok" : "absent", (unsigned long)st,
                "no longer a switch (D3D11-PATH D.9): GPU-only allocations of the UMD (shared targets) are always reported CpuVisible 0");
}

/* ---- the control device -------------------------------------------------------------------------------------------------------------- */

/* How a miniport of dxgkrnl exposes a private channel (reading, not verified on this build): dxgkrnl owns the PnP / power / create dispatch of the driver's FDOs, so a user-mode channel through the adapter's own
 * device interface does not exist; DxgkDdiEscape needs a D3DKMT caller (a UMD or a program linked against gdi32, and an adapter that D3DKMTOpenAdapter can open, which needs the UMD registration this M1 package does not have).
 * What is left is a separate control device object: IoCreateDeviceSecure in AddDevice, deleted after the last RemoveDevice (006; a device object kept from DriverEntry pinned the image: named, FILE_DEVICE_SECURE_OPEN, SDDL SYSTEM + Administrators), a symbolic link \DosDevices\AgxKmdCtl, and the driver's
 * IRP_MJ_CREATE / CLOSE / CLEANUP / DEVICE_CONTROL entries chained behind ours after DxgkInitialize (which installs dxgkrnl's own). That dxgkrnl leaves a replaced entry alone, and forwards IRPs of foreign device
 * objects to it unchanged, is the one thing this relies on and nothing in the headers says; agx_ctl_hook re-checks it at every AddDevice / StartDevice and logs "rehooked". */
static PDEVICE_OBJECT g_ctl;
static _Bool g_ctl_link;
static PDRIVER_DISPATCH g_orig[IRP_MJ_MAXIMUM_FUNCTION + 1];
static KMUTEX g_ctl_mutex; /* held for the duration of an IOCTL, and by bind / unbind: unbind (a stop) waits for an IOCTL in flight */
static _Bool g_ctl_mutex_init;
static void *g_ctx;
static const struct agx_ctl_ops *g_ops;
static void *g_snap; /* AGXSYS_LOG_BYTES */
static _Bool g_snap_valid;

static DRIVER_DISPATCH agx_ctl_dispatch_create;
static DRIVER_DISPATCH agx_ctl_dispatch_ioctl;
static const UCHAR k_hooked[] = {IRP_MJ_CREATE, IRP_MJ_CLOSE, IRP_MJ_CLEANUP, IRP_MJ_DEVICE_CONTROL};

_Bool agx_ctl_created(void)
{
    return g_ctl != NULL;
}

static _Bool g_hooked_ok;
static char g_build[64];
static unsigned long long g_load_time;

void agx_ctl_set_build(const char *build, unsigned long long load_time)
{
    RtlStringCbCopyA(g_build, sizeof g_build, build);
    g_load_time = load_time;
}

_Bool agx_ctl_hooked(void)
{
    return g_hooked_ok;
}

void *agx_ctl_snapshot_buffer(void)
{
    return g_snap;
}

void agx_ctl_snapshot_valid(_Bool v)
{
    g_snap_valid = v;
}

long agx_ctl_create(void *driver_object)
{
    UNICODE_STRING name, link, sddl;
    NTSTATUS st;

    if (g_ctl != NULL)
        return STATUS_SUCCESS;
    if (!g_ctl_mutex_init) {
        KeInitializeMutex(&g_ctl_mutex, 0);
        g_ctl_mutex_init = 1;
    }
    agx_crumb("ctl_create: before snapshot alloc");
    if (g_snap == NULL)
        g_snap = ExAllocatePool2(POOL_FLAG_NON_PAGED, AGXSYS_LOG_BYTES, AGX_AUX_TAG); /* NULL = no snapshot, the log is then readable only while the adapter runs */
    RtlInitUnicodeString(&name, AGX_CTL_NT_NAME);
    RtlInitUnicodeString(&link, AGX_CTL_DOS_NAME);
    RtlInitUnicodeString(&sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)"); /* = SDDL_DEVOBJ_SYS_ALL_ADM_ALL */
    agx_crumb("ctl_create: before IoCreateDeviceSecure");
    st = IoCreateDeviceSecure((PDRIVER_OBJECT)driver_object, 0, &name, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &sddl, &GUID_DEVCLASS_AGXSYS_CONTROL, &g_ctl);
    if (!NT_SUCCESS(st)) {
        g_ctl = NULL;
        return st;
    }
    agx_crumb("ctl_create: before IoCreateSymbolicLink");
    st = IoCreateSymbolicLink(&link, &name);
    if (!NT_SUCCESS(st)) {
        IoDeleteDevice(g_ctl);
        g_ctl = NULL;
        return st;
    }
    g_ctl_link = 1;
    g_ctl->Flags |= DO_BUFFERED_IO;
    g_ctl->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static unsigned long g_hook_mode = 1; /* Parameters\HookMode, set by agx_ctl_set_hook_mode before the first hook */

void agx_ctl_set_hook_mode(unsigned long m)
{
    g_hook_mode = m;
}

long agx_ctl_hook(void *driver_object, _Bool *rehooked)
{
    PDRIVER_OBJECT drv = (PDRIVER_OBJECT)driver_object;

    if (rehooked != NULL)
        *rehooked = 0;
    if (g_ctl == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (g_hook_mode == 0)
        return STATUS_SUCCESS; /* HookMode 0: the device exists, no MajorFunction entry of the driver object is touched */
    for (unsigned i = 0; i < sizeof k_hooked; i++) {
        const UCHAR mj = k_hooked[i];
        PDRIVER_DISPATCH ours = mj == IRP_MJ_DEVICE_CONTROL ? agx_ctl_dispatch_ioctl : agx_ctl_dispatch_create;

        if (drv->MajorFunction[mj] == ours)
            continue;
        agx_crumb("ctl_hook: mj %u old %p -> ours", (unsigned)mj, (void *)drv->MajorFunction[mj]);
        if (g_orig[mj] != NULL && rehooked != NULL)
            *rehooked = 1;
        g_orig[mj] = drv->MajorFunction[mj];
        drv->MajorFunction[mj] = ours;
    }
    g_hooked_ok = 1;
    return STATUS_SUCCESS;
}

void agx_ctl_delete(void)
{
    UNICODE_STRING link;

    if (g_ctl_mutex_init)
        (void)KeWaitForSingleObject(&g_ctl_mutex, Executive, KernelMode, FALSE, NULL); /* an IOCTL in flight finishes first */
    if (g_ctl_link) {
        RtlInitUnicodeString(&link, AGX_CTL_DOS_NAME);
        (void)IoDeleteSymbolicLink(&link);
        g_ctl_link = 0;
    }
    if (g_ctl != NULL) {
        IoDeleteDevice(g_ctl);
        g_ctl = NULL;
    }
    if (g_snap != NULL) {
        ExFreePoolWithTag(g_snap, AGX_AUX_TAG);
        g_snap = NULL;
        g_snap_valid = 0;
    }
    if (g_ctl_mutex_init)
        (void)KeReleaseMutex(&g_ctl_mutex, FALSE);
}

void agx_ctl_bind(void *ctx, const struct agx_ctl_ops *ops)
{
    if (!g_ctl_mutex_init)
        return;
    (void)KeWaitForSingleObject(&g_ctl_mutex, Executive, KernelMode, FALSE, NULL);
    g_ctx = ctx;
    g_ops = ops;
    (void)KeReleaseMutex(&g_ctl_mutex, FALSE);
}

void agx_ctl_unbind(void *ctx)
{
    if (!g_ctl_mutex_init)
        return;
    (void)KeWaitForSingleObject(&g_ctl_mutex, Executive, KernelMode, FALSE, NULL);
    if (g_ctx == ctx) {
        g_ctx = NULL;
        g_ops = NULL;
    }
    (void)KeReleaseMutex(&g_ctl_mutex, FALSE);
}

/* ---- m1b extended log ------------------------------------------------------------------------------------------------------------------- */
static KSPIN_LOCK g_xlog_lock;
static char *g_xlog;
static ULONG g_xlog_used, g_xlog_drop;
static volatile LONG g_xlog_hang; /* FWREC2.md Q3: 1 once the first GPU hang was seen: the reserve at the end of the log is open */

void agx_xlog_hang_open(void)
{
    InterlockedExchange(&g_xlog_hang, 1);
}

void agx_xlog_init(void)
{
    if (g_xlog != NULL)
        return;
    KeInitializeSpinLock(&g_xlog_lock);
    g_xlog = ExAllocatePool2(POOL_FLAG_NON_PAGED, AGXSYS_XLOG_BYTES, AGX_AUX_TAG); /* NULL = no extended log, the P-LOG page is unaffected */
}

void agx_xlog_append(const char *text, size_t len)
{
    KIRQL irql;

    char stamp[32];
    size_t sl;

    if (g_xlog == NULL)
        return;
    /* TOOLSKIP: every extended-log line starts with its time since boot ("[ 12.345] ", core agx_log_stamp), so a hang or a stall can be dated; the P-LOG page and the DbgPrint line stay as they were (prefix contracts) */
    sl = agx_log_stamp(stamp, sizeof stamp, (uint64_t)(KeQueryInterruptTime() / 10000u));
    KeAcquireSpinLock(&g_xlog_lock, &irql);
    if (sl + len + 1 > (g_xlog_hang ? AGXSYS_XLOG_BYTES : AGXSYS_XLOG_BYTES - AGXSYS_XLOG_HANG_RESERVE) - g_xlog_used) { /* until the first hang the reserve stays free (FWREC2.md Q3) */
        g_xlog_drop++;
    } else {
        RtlCopyMemory(g_xlog + g_xlog_used, stamp, sl);
        RtlCopyMemory(g_xlog + g_xlog_used + sl, text, len);
        g_xlog[g_xlog_used + sl + len] = '\n';
        g_xlog_used += (ULONG)(sl + len) + 1;
    }
    KeReleaseSpinLock(&g_xlog_lock, irql);
}

void agx_xlog_counters(unsigned long *used, unsigned long *dropped)
{
    *used = g_xlog_used;
    *dropped = g_xlog_drop;
}

static NTSTATUS agx_xlog_read(void *buf, ULONG inlen, ULONG outlen, ULONG_PTR *info)
{
    struct agxsys_xlog_out *o = buf;
    ULONG off = 0, avail, got;
    KIRQL irql;

    if (g_xlog == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (inlen >= sizeof(struct agxsys_xlog_in))
        off = ((struct agxsys_xlog_in *)buf)->offset;
    if (outlen < sizeof *o + 1)
        return STATUS_BUFFER_TOO_SMALL;
    KeAcquireSpinLock(&g_xlog_lock, &irql);
    avail = off < g_xlog_used ? g_xlog_used - off : 0;
    got = avail < outlen - sizeof *o ? avail : outlen - (ULONG)sizeof *o;
    o->used = g_xlog_used;
    o->dropped = g_xlog_drop;
    o->offset = off;
    o->got = got;
    if (got != 0)
        RtlCopyMemory((char *)buf + sizeof *o, g_xlog + off, got);
    KeReleaseSpinLock(&g_xlog_lock, irql);
    *info = sizeof *o + got;
    return STATUS_SUCCESS;
}

static NTSTATUS agx_ctl_finish(PIRP Irp, NTSTATUS st, ULONG_PTR info)
{
    Irp->IoStatus.Status = st;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

static NTSTATUS agx_ctl_forward(PDEVICE_OBJECT DeviceObject, PIRP Irp, UCHAR mj)
{
    if (g_orig[mj] != NULL)
        return g_orig[mj](DeviceObject, Irp);
    return agx_ctl_finish(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
}

static NTSTATUS agx_ctl_dispatch_create(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);

    if (DeviceObject != g_ctl)
        return agx_ctl_forward(DeviceObject, Irp, sp->MajorFunction);
    return agx_ctl_finish(Irp, STATUS_SUCCESS, 0);
}

static NTSTATUS agx_ctl_dispatch_ioctl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    void *buf = Irp->AssociatedIrp.SystemBuffer;
    const ULONG outlen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    NTSTATUS st;
    ULONG_PTR info = 0;

    if (DeviceObject != g_ctl)
        return agx_ctl_forward(DeviceObject, Irp, IRP_MJ_DEVICE_CONTROL);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return agx_ctl_finish(Irp, STATUS_INVALID_DEVICE_STATE, 0);
    (void)KeWaitForSingleObject(&g_ctl_mutex, Executive, KernelMode, FALSE, NULL);
    switch (sp->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_AGXSYS_GET_LOG:
        if (buf == NULL || outlen < AGXSYS_LOG_BYTES) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else if (g_ops != NULL && g_ops->get_log != NULL && (st = g_ops->get_log(g_ctx, buf, outlen)) == STATUS_SUCCESS) {
            info = AGXSYS_LOG_BYTES;
        } else if (g_snap != NULL && g_snap_valid) { /* no running adapter (stopped, detached, failed start): the last page of the instance that ran */
            RtlCopyMemory(buf, g_snap, AGXSYS_LOG_BYTES);
            info = AGXSYS_LOG_BYTES;
            st = STATUS_SUCCESS;
        } else {
            st = STATUS_DEVICE_NOT_READY;
        }
        break;
    case IOCTL_AGXSYS_GET_XLOG:
        if (buf == NULL)
            st = STATUS_INVALID_PARAMETER;
        else
            st = agx_xlog_read(buf, sp->Parameters.DeviceIoControl.InputBufferLength, outlen, &info);
        break;
    case IOCTL_AGXSYS_GET_CRUMBS: { /* the persistent ring: no adapter needed, works after a failed start and after a stop */
        struct agxsys_crumb_out *o = (struct agxsys_crumb_out *)buf;
        struct agx_crumb_info ci;
        ULONG from = 0;
        size_t n;

        if (buf == NULL || outlen < sizeof *o + 256) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        if (sp->Parameters.DeviceIoControl.InputBufferLength >= sizeof(struct agxsys_crumb_in))
            from = ((struct agxsys_crumb_in *)buf)->from_seq;
        n = agx_crumb_ring_read(from, (char *)buf + sizeof *o, outlen - sizeof *o, &ci);
        RtlZeroMemory(o, sizeof *o);
        o->version = 1;
        o->next_seq = ci.next_seq;
        o->oldest_seq = ci.oldest_seq;
        o->inst = ci.inst;
        o->nslots = ci.nslots;
        o->got = (ULONG)n;
        o->next_from = ci.next_from;
        o->flags = (ci.armed ? AGXSYS_ST_RING_ARMED : 0) | (ci.from_file ? AGXSYS_ST_RING_FROM_FILE : 0);
        info = sizeof *o + n;
        st = ci.armed ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
        break;
    }
    case IOCTL_AGXSYS_GET_STATE: {
        struct agxsys_state_out *o = (struct agxsys_state_out *)buf;
        struct agx_crumb_info ci;
        unsigned long xu, xd;

        if (buf == NULL || outlen < sizeof *o) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        agx_crumb_info(&ci);
        agx_xlog_counters(&xu, &xd);
        RtlZeroMemory(o, sizeof *o);
        o->version = 1;
        o->flags = (g_ops != NULL ? AGXSYS_ST_ADAPTER_BOUND : 0) | (g_snap_valid ? AGXSYS_ST_SNAP_VALID : 0) | (ci.armed ? AGXSYS_ST_RING_ARMED : 0) | (ci.from_file ? AGXSYS_ST_RING_FROM_FILE : 0) |
                   (ci.wdpoll ? AGXSYS_ST_WDPOLL : 0) | (ci.wd_modules ? AGXSYS_ST_WD_MODULES : 0) | (ci.legacy_page ? AGXSYS_ST_LEGACY_PAGE : 0) | (g_hooked_ok ? AGXSYS_ST_HOOKED : 0);
        o->next_seq = ci.next_seq;
        o->oldest_seq = ci.oldest_seq;
        o->inst = ci.inst;
        o->nslots = ci.nslots;
        o->flushes = ci.flushes;
        o->load_status = ci.load_status;
        o->bin_status = ci.bin_status;
        o->txt_status = ci.txt_status;
        o->xlog_used = xu;
        o->xlog_dropped = xd;
        o->load_time = g_load_time;
        RtlCopyMemory(o->build, g_build, sizeof o->build);
        info = sizeof *o;
        st = STATUS_SUCCESS;
        break;
    }
    case IOCTL_AGXSYS_GET_GPUSTATE: {
        struct agxsys_gpustate_out *o = (struct agxsys_gpustate_out *)buf;
        unsigned long got = 0, hn = 0, hf = 0, which = 0;

        if (buf == NULL || outlen < sizeof *o + AGX_DIAG_BYTES) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        if (sp->Parameters.DeviceIoControl.InputBufferLength >= sizeof(struct agxsys_gpustate_in))
            which = ((struct agxsys_gpustate_in *)buf)->which;
        if (g_ops == NULL || g_ops->gpustate == NULL) {
            st = STATUS_DEVICE_NOT_READY;
            break;
        }
        st = g_ops->gpustate(g_ctx, which, (char *)buf + sizeof *o, outlen - (ULONG)sizeof *o, &got, &hn, &hf);
        if (NT_SUCCESS(st)) {
            o->version = 1;
            o->which = which;
            o->got = got;
            o->hang_n = hn;
            o->hang_fence = hf;
            o->reserved = 0;
            info = sizeof *o + got;
        }
        break;
    }
    case IOCTL_AGXSYS_KNOB: { /* FULLRESET.md Q5: one runtime knob of the bound adapter */
        struct agxsys_knob_io *io = (struct agxsys_knob_io *)buf;

        if (buf == NULL || sp->Parameters.DeviceIoControl.InputBufferLength < sizeof *io || outlen < sizeof *io) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        io->name[AGXSYS_KNOB_NAME - 1] = 0;
        io->old = 0;
        if (io->version != 1 || io->op > 1) {
            io->status = AGX_KNOB_BAD_REQUEST;
        } else if (g_ops == NULL || g_ops->knob == NULL) {
            io->status = AGX_KNOB_NOT_READY;
        } else {
            st = g_ops->knob(g_ctx, io);
            if (!NT_SUCCESS(st))
                break;
        }
        st = STATUS_SUCCESS;
        info = sizeof *io;
        break;
    }
    case IOCTL_AGXSYS_GET_SCANOUT: { /* METHOD_OUT_DIRECT: input buffered (struct agxsys_scanout_in), output = the MDL's system mapping: header, then the raw bytes */
        struct agxsys_scanout_in in = {0, 0};
        struct agxsys_scanout_hdr *o;
        unsigned long got = 0;

        if (outlen < sizeof *o || Irp->MdlAddress == NULL) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        if (g_ops == NULL || g_ops->scanout == NULL) {
            st = STATUS_DEVICE_NOT_READY;
            break;
        }
        if (sp->Parameters.DeviceIoControl.InputBufferLength >= sizeof in && buf != NULL)
            in = *(struct agxsys_scanout_in *)buf;
        o = (struct agxsys_scanout_hdr *)MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);
        if (o == NULL) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        st = g_ops->scanout(g_ctx, in.offset, in.want_seq, (unsigned char *)(o + 1), outlen - (ULONG)sizeof *o, o, &got);
        if (NT_SUCCESS(st))
            info = sizeof *o + got;
        break;
    }
    case IOCTL_AGXSYS_GET_SNAP: { /* SECS6: METHOD_OUT_DIRECT, like GET_SCANOUT: input buffered (struct agxsys_snap_in), output = the MDL's system mapping: header, then the file bytes */
        struct agxsys_snap_in in = {0, 0};
        struct agxsys_snap_out *o;
        unsigned long got = 0;

        if (outlen < sizeof *o || Irp->MdlAddress == NULL) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        if (g_ops == NULL || g_ops->snap == NULL) {
            st = STATUS_DEVICE_NOT_READY;
            break;
        }
        if (sp->Parameters.DeviceIoControl.InputBufferLength >= sizeof in && buf != NULL)
            in = *(struct agxsys_snap_in *)buf;
        o = (struct agxsys_snap_out *)MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);
        if (o == NULL) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        st = g_ops->snap(g_ctx, in.offset, in.want_seq, (unsigned char *)(o + 1), outlen - (ULONG)sizeof *o, o, &got);
        if (NT_SUCCESS(st))
            info = sizeof *o + got;
        break;
    }
    case IOCTL_AGXSYS_RERUN_FIRST_LIGHT:
        if (buf == NULL || outlen < sizeof(struct agxsys_rerun_out)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else if (g_ops == NULL || g_ops->rerun == NULL) {
            st = STATUS_DEVICE_NOT_READY;
        } else {
            st = g_ops->rerun(g_ctx, (struct agxsys_rerun_out *)buf);
            if (NT_SUCCESS(st))
                info = sizeof(struct agxsys_rerun_out);
        }
        break;
    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
    (void)KeReleaseMutex(&g_ctl_mutex, FALSE);
    return agx_ctl_finish(Irp, st, info);
}

/* ---- the render job from files ------------------------------------------------------------------------------------------------------- */

/* ntifs.h declares it; this file includes only ntddk.h (ntoskrnl exports it) */
NTSYSAPI NTSTATUS NTAPI ZwQuerySecurityObject(_In_ HANDLE Handle, _In_ SECURITY_INFORMATION SecurityInformation, _Out_writes_bytes_to_opt_(Length, *LengthNeeded) PSECURITY_DESCRIPTOR SecurityDescriptor,
                                              _In_ ULONG Length, _Out_ PULONG LengthNeeded);

/* SECFIX1 F6: the replay files drive a context-0 job, so they may come only from SYSTEM / Administrators-only places. Opens `path` as itself (a reparse point is not followed), refuses a reparse point and
 * a security descriptor that agx_sd_admin_only refuses (owner SYSTEM / Administrators, no other principal with a write-like right). `dir` = open it as a directory. Logs the reason. */
static NTSTATUS aux_open_admin_only(PUNICODE_STRING us, ULONG opts, ACCESS_MASK access, ULONG share, HANDLE *out, agx_os *os)
{
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    FILE_BASIC_INFORMATION fbi;
    HANDLE h = NULL;
    NTSTATUS st;
    ULONG cap = 1024, need = 0;
    PVOID sd = NULL;
    const char *why = NULL;
    int tries;

    *out = NULL;
    InitializeObjectAttributes(&oa, us, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ZwCreateFile(&h, access | READ_CONTROL | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, share, FILE_OPEN,
                      opts | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT, NULL, 0);
    if (!NT_SUCCESS(st))
        return st;
    st = ZwQueryInformationFile(h, &iosb, &fbi, sizeof fbi, FileBasicInformation);
    if (NT_SUCCESS(st) && (fbi.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        agx_log(os, "agxkmd: render job REFUSED: %wZ is a reparse point\n", us);
        st = STATUS_ACCESS_DENIED;
    }
    for (tries = 0; NT_SUCCESS(st) && tries < 3; tries++) {
        sd = ExAllocatePool2(POOL_FLAG_PAGED, cap, AGX_AUX_TAG);
        if (sd == NULL) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        need = 0;
        st = ZwQuerySecurityObject(h, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, sd, cap, &need);
        if (st == STATUS_BUFFER_TOO_SMALL && need > cap && need <= 65536) {
            ExFreePoolWithTag(sd, AGX_AUX_TAG);
            sd = NULL;
            cap = need;
            st = STATUS_SUCCESS;
            continue;
        }
        break;
    }
    if (NT_SUCCESS(st) && sd != NULL && !agx_sd_admin_only((const uint8_t *)sd, need != 0 && need <= cap ? need : cap, &why)) {
        agx_log(os, "agxkmd: render job REFUSED: %wZ is not admin-only (%s); the replay files must be owned by SYSTEM / Administrators with no other writer (icacls ... /inheritance:r /grant SYSTEM:(OI)(CI)F Administrators:(OI)(CI)F)\n", us, why ? why : "?");
        st = STATUS_ACCESS_DENIED;
    }
    if (sd != NULL)
        ExFreePoolWithTag(sd, AGX_AUX_TAG);
    if (!NT_SUCCESS(st)) {
        ZwClose(h);
        return st;
    }
    *out = h;
    return STATUS_SUCCESS;
}

static NTSTATUS aux_read_file(agx_os *os, const UNICODE_STRING *base, PCWSTR ext, ULONG max, PVOID *out, SIZE_T *len)
{
    WCHAR path[300];
    UNICODE_STRING us;
    IO_STATUS_BLOCK iosb;
    FILE_STANDARD_INFORMATION fsi;
    HANDLE h = NULL;
    PVOID buf;
    NTSTATUS st;

    *out = NULL;
    *len = 0;
    st = RtlStringCbPrintfW(path, sizeof path, L"%wZ%ws", base, ext);
    if (!NT_SUCCESS(st))
        return st;
    RtlInitUnicodeString(&us, path);
    st = aux_open_admin_only(&us, FILE_NON_DIRECTORY_FILE, GENERIC_READ, FILE_SHARE_READ, &h, os); /* SECFIX1 F6: the file itself is admin-only too */
    if (!NT_SUCCESS(st))
        return st;
    st = ZwQueryInformationFile(h, &iosb, &fsi, sizeof fsi, FileStandardInformation);
    if (NT_SUCCESS(st) && (fsi.EndOfFile.QuadPart <= 0 || fsi.EndOfFile.QuadPart > (LONGLONG)max))
        st = STATUS_FILE_INVALID;
    if (NT_SUCCESS(st)) {
        SIZE_T n = (SIZE_T)fsi.EndOfFile.QuadPart;

        buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, n + 8, AGX_AUX_TAG);
        if (buf == NULL) {
            st = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            st = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, (ULONG)n, NULL, NULL);
            if (NT_SUCCESS(st) && iosb.Information != n)
                st = STATUS_END_OF_FILE;
            if (NT_SUCCESS(st)) {
                *out = buf;
                *len = n;
            } else {
                ExFreePoolWithTag(buf, AGX_AUX_TAG);
            }
        }
    }
    ZwClose(h);
    return st;
}

_Bool agx_aux_render_job(struct agx_gpu *g, agx_os *os, const struct agx_params *p)
{
    static const WCHAR *const ext[5] = {L".rpl", L".crc", L".exp", L".rgba", L".mask"};
    UNICODE_STRING base;
    PVOID buf[5] = {NULL, NULL, NULL, NULL, NULL};
    SIZE_T len[5] = {0, 0, 0, 0, 0};
    struct agx_rj_files fl;
    struct agx_rj_res res;
    agx_status st;
    NTSTATUS ns = STATUS_SUCCESS;
    unsigned i;
    _Bool pass = 0;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    base.Buffer = (PWSTR)p->render_base_buf;
    base.Length = p->render_base_len;
    base.MaximumLength = (USHORT)sizeof p->render_base_buf;
    RtlZeroMemory(&fl, sizeof fl);
    { /* SECFIX1 F6: the directory of the base must be admin-only before any file of it is read */
        UNICODE_STRING dir = base;
        HANDLE dh = NULL;
        USHORT n = dir.Length / sizeof(WCHAR);

        while (n != 0 && dir.Buffer[n - 1] != L'\\')
            n--;
        if (n <= 1) {
            agx_log(os, "agxkmd: render job REFUSED: the base %wZ has no directory part\n", &base);
            goto out;
        }
        dir.Length = (USHORT)((n - 1) * sizeof(WCHAR));
        ns = aux_open_admin_only(&dir, FILE_DIRECTORY_FILE, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &dh, os);
        if (!NT_SUCCESS(ns)) {
            agx_log(os, "agxkmd: render job NOT RUN: the directory of %wZ is not usable as an admin-only source: 0x%lx\n", &base, (unsigned long)ns);
            goto out;
        }
        ZwClose(dh);
    }
    for (i = 0; i < 5; i++) {
        ns = aux_read_file(os, &base, ext[i], AGX_RJ_MAX_FILE, &buf[i], &len[i]);
        if (!NT_SUCCESS(ns) && i != 4) {
            agx_log(os, "agxkmd: render job NOT RUN: %wZ%ws could not be read: 0x%lx\n", &base, ext[i], (unsigned long)ns);
            goto out;
        }
        if (!NT_SUCCESS(ns)) {
            buf[4] = NULL;
            len[4] = 0;
            agx_log(os, "agxkmd: render job: no mask file (0x%lx): every pixel must be exact\n", (unsigned long)ns);
        }
    }
    if (agx_rj_parse_crc((const char *)buf[1], len[1], &fl.crc) != AGX_OK) {
        agx_log(os, "agxkmd: render job NOT RUN: the .crc file is not 8 hex digits\n");
        goto out;
    }
    fl.have_crc = 1;
    fl.rpl = buf[0];
    fl.rpl_len = len[0];
    fl.exp = buf[2];
    fl.exp_len = len[2];
    fl.rgba = buf[3];
    fl.rgba_len = len[3];
    fl.mask = buf[4];
    fl.mask_len = len[4];
    st = agx_rj_run(g, &fl, p->render_ms, &res);
    if (res.stage == AGX_RJ_DONE) {
        pass = res.v.pass ? 1 : 0;
        agx_log(os, "agxkmd: render job %s: pixels %ux%u exact %u (%u differ) edge %u (%u differ) approx %u (%u beyond), %u of %u pass(es), %u ms, partial renders %u, recoveries %u%s\n", res.v.pass ? "PASS" : "FAIL",
                (unsigned)res.v.w, (unsigned)res.v.h, (unsigned)res.v.n[0], (unsigned)res.v.bad[0], (unsigned)res.v.n[1], (unsigned)res.v.bad[1], (unsigned)res.v.n[2], (unsigned)res.v.bad[2], res.sub.passes_done,
                res.sub.passes, (unsigned)res.sub.job.steps, (unsigned)res.sub.partial_renders, res.sub.recoveries, g->partial_latched ? ", LATCHED" : "");
    } else {
        agx_log(os, "agxkmd: render job FAILED: stage %d status %d (%s)%s, submission why %d, %u of %u pass(es)%s\n", (int)res.stage, (int)st, res.why ? res.why : "-",
                res.stage == AGX_RJ_CHECK ? " [files refused, nothing was staged or sent]" : "", (int)res.sub.why, res.sub.passes_done, res.sub.passes, g->partial_latched ? ", LATCHED: no further render job this boot" : "");
    }
out:
    for (i = 0; i < 5; i++)
        if (buf[i] != NULL)
            ExFreePoolWithTag(buf[i], AGX_AUX_TAG);
    return pass;
}
