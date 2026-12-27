// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Auxiliary parts of the WDDM glue that are not DDIs: the breadcrumbs in the service key, the registry parameters, the control device (private log / rerun channel for agxlog.exe) and the render job from files.
 * Windows-only, built with the EWDK. Plain C header: kernel objects are void * / opaque here so the host tests can include it. */
#ifndef AGX_WDDM_AUX_H
#define AGX_WDDM_AUX_H

#include "agx.h"
#include "agx_gpu.h"
#include "agx_secnext.h"
#include "agxsys_ioctl.h"

/* Registry parameters, HKLM\SYSTEM\CurrentControlSet\Services\agxkmd\Parameters (REG_DWORD unless said). Read at DriverEntry (DdiVersion, CtlDevice) and again at every AddDevice / StartDevice (the rest), so
 * everything but the first two changes with a remove + scan, and DdiVersion / CtlDevice with the driver unloaded and loaded again (remove-device, then scan: the last device going away unloads a demand-start driver).
 *   DdiVersion      DXGKDDI_INTERFACE_VERSION claimed to dxgkrnl (init.Version) and in the caps WDDMVersion. Default 0xE003 = WDDM2_9 (009: see agx_wddm_aux.c). Other values: 0xF003 (3_0), 0x10004 (3_1), 0x11007 (3_2 of build 26100),
 *                   0x11008 (3_2 of build 28000). The DRIVER_INITIALIZATION_DATA this driver passes is the 3_0 layout (compiled with DXGKDDI_INTERFACE_VERSION_WDDM3_0): a claim above 3_0 simply leaves the newer DDIs NULL.
 *   StartMode       1 (default) = the full start (decide BOOT / ATTACH, bring-up, first light, poll). 0 = stub start: the resources are taken and logged and StartDevice returns success WITHOUT touching the GPU (gate zero:
 *                   does dxgkrnl start the adapter at all). 2 = full start without the first-light jobs.
 *   HybridDiscrete  caps->HybridDiscrete, default 0 (1 was the INIT6A setting). ComputeOnly  caps->MiscCaps.ComputeOnly, default 0 (1 = MCDM shape).
 *   PagingSegmentId PagingBufferSegmentId of QUERYSEGMENT4, default 0 = system memory (m1e; ids are 1-based, an id naming a non-aperture segment fails VidMmInitDmaPool line 0x838). SegmentCount: 1 (default) or 0 (NbSegment 0, no segment reported).
 *   SegFlagsExtra   DXGK_SEGMENTFLAGS bits OR-ed into the one memory segment (default 0; test knob). 0x1000 = ReservedSysMem is removed with a log line: it bugchecks 0x10E (M2-PREP 56). Per start.
 *   SharedGpuOnly   swap2, read at StartDevice only and logged; since D3D11-PATH D.9 no longer a switch: AGX_ALLOC_FLAG_GPU_ONLY allocations (the UMD's retry for a shared target) are always CpuVisible 0.
 *   DisplayMode     DISPLAY.md stage 2A, default 0 = render-only (Basic Display keeps the panel), exactly as before. 1 = agxkmd is the display adapter: one source and one integrated child on the POST
 *                   framebuffer, flips copied into it, a simulated vsync. Read at DriverEntry (it decides the display DDIs of the table and GraphicsDrivers\DisableAutoAcpiPostDeivce: 0 with 1, 1 with 0) and
 *                   again at StartDevice (the display starts only when both say 1). 0 -> 1 or 1 -> 0 needs the image unloaded (remove-device, scan) or a reboot, like MemModel. Any value but 1 counts as 0.
 *                   2 = 2A + flips on the display-only path (DISPLAY.md 10). 3 = the full path (StartMode 1, DisplayOnly 0) with EL2 flips of DWM's linear primaries, 2A for the rest
 *                   (DISPLAY.md 12, 084); with StartMode 0 or DisplayOnly 1 a 3 loads the display-only table as 2. Values above 3 count as 0.
 *   DisplayFullFence / DisplayFullClean  DISPLAY.md 12 (084), DisplayMode 3 only: 1 (default) = a flip waits for the render submissions queued before it / 1 = DC CIVAC of the whole primary before every SHOW (default 0).
 *   DisplayDirectFlip  PRIMARYLOSS.md, DisplayMode 3 only, per start: 1 (default) = DXGK_DRIVERCAPS.SupportDirectFlip.  d3d12core keeps D3D12_HEAP_FLAG_ALLOW_DISPLAY (DDI heap flag PRIMARY) of a
 *                   non-cross-adapter heap only when KMTQAITYPE_DIRECTFLIP_SUPPORT says yes; 0 = the cap off as before 136 (DWM's primaries then reach the UMD as plain targets).
 *   DisplayMpo3     MPO3.md, DisplayMode 3 only, read at DriverEntry: 1 (default) = DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3 (one plane) in the table. dxgkrnl 28000 calls that slot with no NULL
 *                   check (ADAPTER_DISPLAY::DisableMPOPlanes from DxgkDestroyAllocationInternal: the 149 0x3B at pc 0), and once it is there every MMIO flip goes through it. 0 = IGNORED since MPO3NULL (the slot stays: a NULL slot bugchecks 0xD1 p3 8 at remove-device / shutdown / dwm restart, hazard 85); the value is only logged.
 *   DisplayMpo3Vsync  MPO3.md, per start: 1 (default) = once a flip came through MPO3, the vsync is DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2 (layer 0, its PresentId); 0 = CRTC_VSYNC with
 *                   the address as before (dxgmms2 completes only non-MPO flip entries by address).
 *   DisplayExt      W3 B4 (WIN-DP-IMPL.md), DisplayMode 3 only, per start: 1 = 1 + 4 sources / children (the external displays 1..4 of the flip service, wddm/agx_wext.c) when PROBE(0) has CAP_DISPLAYS;
 *                   0 = one source, one child, every code path as without it. Default 1 (TB5 default plan): the sources appear only when DisplayMode is 3 and the image has CAP_DISPLAYS, so a machine without them runs as with 0.  DisplayExtCopy: 1 = every frame of an external display goes through the CPU copy into its home buffer
 *                   (default 0 = zero copy when the primary qualifies); both need DisplayMode 3.
 *   DisplayCopyHz   DISPLAY.md 8 (048), DisplayMode 1 only, per start: the most copies a second of the shown frame into the POST buffer (default 10, 0 = default, clamped to 1..60). The simulated vsync stays at
 *                   60 Hz; frames in between are skipped, never queued. A copy above 100 ms drops the rate to 10 Hz for the rest of the start.
 *   DisplayTestPattern  DISPLAY.md 8 (055), DisplayMode 1 only, per start, default 0. 1 = at display ON the KMD paints eight colour bars into the POST buffer and keeps them until the first copied
 *                   frame (no black fill while they are held); 2 = the bars stay for the whole start (frames are sampled and logged, never copied). The POST sample before (the firmware picture) and after
 *                   the bars, and a read-back at 1 / 3 / 9 / 27 s, are logged. Proves the panel path (map, cache attribute, DCP scan-out of the GOP buffer) without any frame of Windows.
 *   DisplayFbClean  DISPLAY.md 8 (055), DisplayMode 1 only, per start, default 0. 1 = every write into the POST buffer (bars, fill, copy) ends with DC CIVAC over it and a DSB (rules out the cache attribute).
 *   DisplayOnly     DISPLAY.md 8 (055), read at DriverEntry only, default 0. 1 together with DisplayMode 1 = the image registers as a display-only driver (KMDOD, dod/agx_dod.c through wddm/agx_wdod.c):
 *                   no render node, no GPU, no UMD; DWM renders with WARP (the Basic Display path) and presents through DxgkDdiPresentDisplayOnly into the POST buffer. Any other combination: as before.
 *   FenceInOrder    DISPLAY.md 8 (055), per start, default 0. DisplayMode 1 always reports the empty (system / GDI context) submissions after the render submissions queued before them; 1 does the same
 *                   with DisplayMode 0 (render-only kept its old order by default).
 *   CtlDevice       1 (default) creates the control device \\.\AgxKmdCtl; 0 = no control device and no dispatch hook at all.
 *   HookMode        1 (default) = chain the control device's dispatch entries in front of dxgkrnl's (the M1 design), 0 = create the device but touch no MajorFunction entry (IRPs to it then fail, agxlog.exe cannot read).
 *   CrumbRangeMiB   REG_DWORD, default 0: the reserved range base in MiB (0x10b56c = 0x10b56c00000 in WinPE): the crumb page lives at +0x4000 of it (the P-LOG page position), which the monitor reads with `hwprobe agxlog` (fallback log PA). Test aid.
 *   RenderJob / RenderMs / RenderBase  the render container from files, as agxsys (defaults 0 / 10000 / \??\C:\agx\render\ub_tri0).
 *   LogKeep         records of the P-LOG kept for "agxkmd:" lines (default 48).
 *   LogLevel        read at DriverEntry, default 0: DbgPrintEx only for lines that report a failure, at most 16 lines per 2 s; 1 = every line, same limit; 2 = every line without a limit, and every
 *                   sample of the hot-path log (agx_log_hot: per context / process / allocation / submission / paging operation; levels 0 and 1 write the first 4 of a call site, then every 256th).
 *                   The crumb ring, the xlog and the P-LOG get every agx_log line at every level (090).
 * m1b (MEMORY-MODEL.md "Implementation m1b"):
 *   MemModel        0 (default) = physical addressing, no memory-management caps, as before. 1 = GpuMmu, 3 levels (the UAT's shape), one CpuVisible 64 KB-page local segment. 2 = GpuMmu, 2 levels (resizable root).
 *                   Switching between 0 and 1/2 needs the driver unloaded and loaded again (the GpuMmu DDIs are registered in DriverEntry only for 1 / 2); 1 <-> 2 is a remove + scan.
 *   MemSegMiB       size of the contiguous non-paged memory taken at StartDevice for segment 1 (MemModel 1 / 2), default 256, clamped 16 .. 4096; a failed request is halved down to 16 MiB.
 *   PtUpdateMode    GPUMMUCAPS.PageTableUpdateMode: 0 CPU_VIRTUAL, 1 GPU_VIRTUAL, 2 GPU_PHYSICAL (default).
 *   PtePfn          1 (default) = DXGK_PTE.PageAddress is a page frame number, 0 = a byte address (the header comment is ambiguous: the first run's log shows which).
 *   TlbiMode        how the GPU TLB of a user context is invalidated (TLB.md): 0 = os.tlbi_asid stays NULL (nothing can be parked), 1 = refused (the EL1 form does not reach the GPU; SECFIX1 F4),
 *                   2 (default) = the OpenBoot monitor runs it in the EL2&0 regime gate 7b proved (HVC 0xC6000006; no hook when the monitor lacks the call: fail closed), 3 = both (EL1 first as an extra step). Per start.
 *   TlbInvAll       TLB.md discriminator, default 0: 1 = the user context's whole TLB (by ASID, through TlbiMode's path) is invalidated before every user render / compute job, not only on unmap / remap;
 *                   2 = the context's GPTBAT record is cycled before every job (remove + TLBI, write + TLBI: the park / unpark step separate processes get).
 *   PerEngineTdr    M2R: 0 (default) = SupportPerEngineTDR 0: dxgkrnl's timeout recovery is DxgkDdiResetFromTimeout. 1 = SupportPerEngineTDR 1: DxgkDdiResetEngine runs the recovery first (an adapter reset
 *                   after a failed engine reset still calls ResetFromTimeout, which runs it too). Changing it needs the adapter started again (caps are read at StartDevice).
 *   TdrGuard        TDR-0x116.md: 1 (default) = the adapter-reset budget: after TdrLimitCount - 1 adapter resets within TdrLimitTime (dxgkrnl's GraphicsDrivers values, defaults 5 / 60 s) every request
 *                   completes without running until the oldest reset leaves the window (a hang loop never reaches dxgkrnl's bugcheck 0x116 p4 0xd); 0 = off. Per start.
 *   TdrInjectHang   M2R test hook, default 0: 1 = the first submission after StartDevice is not run and counts as a hung job (one shot per boot): dxgkrnl's preemption wait then times out and its TDR calls QueryEngineStatus /
 *                   ResetEngine / ResetFromTimeout against a healthy firmware (the level-2 recovery is hardware-proven, only the WDDM plumbing is being tested).
 *   MaxRenderCtx    simultaneous render SLOTS (one per process with GPU contexts, shared by that process's contexts), default 31, clamped 1 .. AGX_GPU_RCTX_SLOTS (31, CONTEXTS.md section 9): only 2 ever ran on hardware, so
 *                   everything above 2 is the experiment of CONTEXTS.md; set 2 to get the old limit back.
 *   PoolOverflow    1 (default) = a render slot's buffers bigger than a page come from Mm contiguous memory (Windows RAM) once the reserved pool is down to its table reserve (CONTEXTS.md section 9); such a slot is not
 *                   carried over an in-place replace (made again by the next instance). 0 = the reserved pool only (the old limit of about two slots). Per start.
 * Task Manager (TASKMGR.md):
 *   PerfData        1 (default) = QueryAdapterInfo types 24 / 25 / 26 (node perf data, adapter perf data, perf caps) are answered; dxgkrnl appends them to every node / adapter statistics query, so with 0 (the old
 *                   NOT_SUPPORTED) those queries fail as a whole. Per start.
 *   NodeEngine3D    1 (default) = the one node's DXGK_NODEMETADATA.EngineType is DXGK_ENGINE_TYPE_3D (Task Manager's "3D" engine, PDH engtype_3D), 0 = OTHER (the old value). Per start.
 *   TelemTempDeciC  GPU temperature in deci-Celsius reported in the adapter perf data, default 0 = take it from the SMC telemetry page (SmcTelem). A test value that overrides the page, to see the Task Manager
 *                   temperature field work, e.g. 450 = 45.0 C. Per start.
 *   SmcTelem        1 (default) = read the GPU temperature, the fan speed and the GPU power from the SMC telemetry page of an OpenBoot SMC_TELEM image (GPU0 `_DSM` function 3; core/agx_smct.h); 0 = never touch it.
 *                   An image or firmware without the window has no function 3: nothing is read. Per query.
 *   CompletionMode  0 = the submission thread polls the stamps in 1 ms CPU-stall rounds and the outbox is pulled by a 1 ms timer DPC (the proven path). 1 (default since INTEGRATION.md 029, M2-PREP 70 item 6) = interrupt driven (COMPLETION-IRQ.md): the
 *                   thread sleeps on the event the interrupt DPC sets, the DVFS guard reuses a recent proof, the poll timer is a slow backstop. Needs the gfx-asc outbox line in _CRS, else it stays 0. Per start.
 *   CompletionSliceUs  longest sleep of the waiter without a signal in mode 1 (a completion that raised no interrupt waits this long), default 2000. Per start.
 *   CompletionBackstopMs  poll timer period in mode 1 (catches a lost interrupt for the idle firmware requests), default 50. Per start.
 *   GpuPowerMaxMw   the power limit in mW that the GPU rail power is a percentage of (DXGK_ADAPTER_PERFDATA.Power in tenths of a percent), default 0 = unknown: the power field stays 0. Per start. */
#define AGX_WDDM_MAX_RENDER_CTX_DEFAULT 31u /* pool-001: all slots (31), the pool no longer limits them (PoolOverflow) */
struct agx_params {
    unsigned long ddi_version, start_mode, hybrid_discrete, compute_only, paging_seg_id, segment_count, ctl_device, hook_mode, crumb_mib, render_job, render_ms, log_keep;
    unsigned long long crumb_pa;
    unsigned long mem_model, mem_seg_mib, tlbi_mode, max_render_ctx, pt_update_mode, pte_pfn; /* m1b, see below */
    unsigned long seg_flags_extra; /* M2 swapchain test knob: DXGK_SEGMENTFLAGS bits OR-ed into the one memory segment. 0x1000 (ReservedSysMem) is STRIPPED by agx_params_read: it bugchecked 0x10E (0x34, 0x11)
                                    * seconds after StartDevice (M2-PREP 56; PRESENT-PATH "Swapchain back buffer": VidMm treats such a segment as its own system-memory segment, VIDMM_RECYCLE_HEAP_PHYSICAL_VIEW::CopyPfnArray) */
    unsigned long shared_gpu_only; /* swap2: SharedGpuOnly, read at StartDevice only (agx_params_read_start), default 0, logged only. Since D3D11-PATH D.9 an allocation whose agx_alloc_priv says
                                    * AGX_ALLOC_FLAG_GPU_ONLY gets CpuVisible 0 (and, with AGX_ALLOC_FLAG_PREFILL, ExplicitResidencyNotification + the pre-fill at the first residency) for both values */
    unsigned long rec_pb_release; /* FWREC2.md Q1: RecPbRelease 1 (default) = before the recovery ack, S1+0x00 := S1+0x14 in every render instance's PB state so the firmware resumes the TA queues it paused; 0 = not done (agx-int-112 behaviour) */
    unsigned long rec_keep_queues; /* FWREC.md Q4 experiment: RecKeepQueues 1 = a completed level-2 recovery keeps the render queue registration (no record 0xf / doorbell words re-sent on next use), as the kext does; 0 (default) = re-register as before */
    unsigned long tdr_inject_hang; /* M2R test hook: 1 = the FIRST submission of the boot is not sent to the core and is treated as a hung job (once): drives dxgkrnl's whole TDR path with a healthy GPU */
    unsigned long tdr_guard; /* TDR-0x116.md: TdrGuard 1 (default) = the adapter-reset budget (core agx_tdrb): once one more TDR would leave dxgkrnl no spare in its TdrLimitCount / TdrLimitTime history, every
                              * request completes without running until the oldest reset leaves the window (no hang, no TDR, no bugcheck 0x116 p4 0xd); 0 = off (a deliberate hang series that SHOULD end in the bugcheck) */
    unsigned long tdr_limit_count, tdr_limit_time; /* TDR-0x116.md: dxgkrnl's TdrLimitCount / TdrLimitTime (HKLM\\...\\Control\\GraphicsDrivers, read only; 0 / absent = its defaults 5 / 60 s) */
    unsigned long per_engine_tdr; /* M2R: PerEngineTdr 0 (default) = adapter-wide TDR (DxgkDdiResetFromTimeout recovers), 1 = DXGK_DRIVERCAPS.SupportPerEngineTDR (DxgkDdiResetEngine recovers first) */
    unsigned long ctx_mode; /* m1c: CreateContext ContextInfo variants: bit0 DmaBufferPrivateDataSize 0, bit1 allocation / patch lists 0x1000 with patching required, bit2 DmaBufferSegmentSet 1 */
    unsigned long caps_mode; /* m1c: DRIVERCAPS variants: bit0 PreemptionAware + LowIrqlPreemptCommand off, bit1 MultiEngineAware off, bit2 PreemptionCaps = DMA-buffer boundary, bit3 NoDmaPatching */
    unsigned long paging_mode; /* m1d: 0 = BuildPagingBuffer only logs its full arguments (no memory touched, completion reported), 1 = as before; per start */
    unsigned long gpummu_ddis; /* 005: GpuMmuDdis, default 1 = the four GpuMmu DDIs are in the DriverEntry table whatever MemModel is, so MemModel changes with remove-device + scan (0 = only when MemModel was 1/2 at load, the old behaviour) */
    unsigned long wd_poll;     /* m1e debug scaffolding: 1 = CreateContext starts the wdpoll spin thread (reads dxgkrnl / dxgmms2 globals at hard-coded RVAs of 26100.9444 / 26300); default 0 (RVAs are build-specific) */
    unsigned long mmio_mode;   /* m1d: 0 = in StartMode 0 no GPU window is mapped, so no GPU register is accessible at all (blocked accesses are counted); 1 = windows mapped as before; per start */
    unsigned long perf_data, node_engine_3d, telem_temp_dc, smc_telem, gpu_power_max_mw; /* Task Manager: see the list above */
    unsigned long avd_node; /* AVD-WDDM.md B1: AvdNode, default 0 = never (R8: the trunk default is byte-identical); 1 = report node 1 (VIDEO_DECODE) when the B0 record and the firmware are present (the AVD install sets it) */
    unsigned long completion_mode, completion_slice_us, completion_backstop_ms; /* CompletionMode, see the list above */
    unsigned long smc_dump; /* 030 registry SmcDump: 1 = every 2 s one dump of the telemetry page's raw entries (key, milli) into the xlog, while perf queries arrive (GPU power key discovery) */
    unsigned long lat_log; /* 028 registry LatLog: 1 = one LAT line (QPC stage times) per submission into the xlog */
    unsigned long refuse_submit; /* 026 test hook RefuseSubmit: N = the Nth submission after StartDevice is refused before it runs (once per boot), reported COMPLETED + logged REFUSED; 0 = off */
    unsigned long icache_inv;      /* ICACHE.md registry IcacheInv: 1 (default) = devctl 0x33 (three types, each waited) before every user render / compute job; 2 (PERF.md section 6) = the three pushed, the last one waited; 0 = none */
    unsigned long kick_lat;        /* PERF.md section 9, registry KickLat: bit 0 = one LAT4 line per render job (with LatLog 1): kick -> TA start -> 3D end (KSM completion records) -> ISR -> DPC -> thread; 0 (default) = off */
    unsigned long fault_scan_off;  /* FAULTREC2, registry FaultScanOff: 1 = no bank scan for a user-context page fault in the render stamp wait (the plain read of FAULTREC stays); 0 (default) = scan */
    unsigned long fault_rec3_off;  /* FAULTREC3, registry FaultRec3Off: 1 = the compute and render stamp waits do not end on the firmware's own fault stop (REC_ST 1 after a type-4), and a lost compute job is neither attributed nor latched (the 3 s wait of package 201); 0 (default) = they do */
    unsigned long kick_spin_us;    /* PERF.md section 9, registry KickSpinUs: N (<= 2000) = poll the render stamps without sleeping for up to N us after the kick; 0 = off; default 400 (INTEGRATION.md 066) */
    unsigned long render_user_off; /* SECS0 (SECPLAN section 8), registry RenderUserOff: bit AGX_RB_x = render buffer x is not mapped in the user context of a slot (valid bits AGX_RND_USER_OFF_VALID); 0 (default) = today's masks */
    unsigned long ksm_user_off;    /* SECS0, registry KsmUserOff: bit AGX_KSM_B_x = KSM buffer x is not mapped in a user context (valid bits AGX_KSM_USER_OFF_VALID); 0 (default) = today's set */
    unsigned long uma_guard;       /* SECNEXT, registry UmaGuard (0..2): default 1 = check the UMA pool at every change of the submitting context and log (SECS6 mode 1; writes nothing); 2 = also repair (stays off until the tamper check T1); 0 = off (rollback). Out of range: the default */
    unsigned long rfault_attr;     /* SECNEXT, registry RFaultAttr (0..1): default 1 = a render fault-stop is attributed to a NAMED process that is not dwm.exe (FAULTREC kill path); 0 = off (rollback). Out of range: the default */
    unsigned long selfstop_rec;    /* KMDLATCH, registry SelfStopRec (0..1): default 1 = K1 / K2 of RE-ANSWER-DILIGENTLATCH.md 2b answer a firmware parked at REC_ST 1 (compute DONE + fault: inline recovery; every entry / the poll DPC: latch for the worker); 0 = off (rollback, today's behaviour) */
    unsigned long chain_passes;    /* CHAIN stage 1 (RE-ANSWER-PERFPIPE.md), registry ChainPasses (0..8, default 0 = off, byte-identical): slots per render instance for chained blobs (AGX_SUBMIT_FLAGS_CHAINOK); 0 / 1 = none. Out of range: 0 */
    unsigned long chain_rtm_cap;   /* RTMCAP, registry ChainRtmCap (KiB, 0..4096, default 0 = off, byte-identical): the RTM of an extra chain slot is min(the instance's, this) bytes. Out of range: 0 */
    unsigned long pb_tag;          /* CHAIN3 review, registry PbTag (any value, default 0 = auto: a fresh PB tag per new binding of a HW-buffer ID): non-zero = that fixed tag in every record 0xf (PbTag 1 = the pre-CHAIN3 bytes, rollback) */
    unsigned long chain_late;      /* DWMCHAIN, registry ChainLate (0..1, default 0 = off, byte-identical): 1 = an instance without chain slots (adopted at the attach, or made while ChainPasses was off) gets them when it is handed out again, RTM of the extra slots capped (ChainRtmCap, else 512 KiB). Out of range: 0 */
    unsigned long rtm_zero_pass;   /* RTMCAP, registry RtmZeroPass (0..1, default 1 = the RTM is zeroed before every pass, as before): 0 = not again for a pass of the same layout need while the slot's earlier passes ended cleanly */
    unsigned long flush_exact;     /* BYSTANDER, registry FlushExact (0 / 1): 1 = the WDM dcache hook flushes the asked range of an overflow / adopted MDL block, not the whole block (render instances in slot 2 and up paid 0.5 ms per job for it); 0 (default) = whole block, byte-identical */
    unsigned long chain_dep_ta;    /* CHAIN stage 0a (RE-ANSWER-PERFPIPE.md), registry ChainDepTa (0..2): 1 = the TA kick lists the previous 3D TS as a parent of type 1, 2 = of type 2; 0 (default) = off, byte-identical. Out of range: 0 */
    unsigned long kick_once;       /* PERF.md section 9, registry KickOnce: 1 = one mailbox wake word after both doorbells of a render job; 0 (default) = one per queue */
    /* PERF.md section 10 (core/agx_perfmon.h), every one 0 (default) = off: PerfLog 1 = a PERF10 line per job (state change / every 256th, capped) and the Task Manager perfdata
     * line on every state change; PerfCap 1..13 = cfg+0x9c at StartDevice; PerfTempC 60..110 = thermal back-off of that cap from the SMC GPU temperature; PerfFloor 1..13 = the init
     * floor (a fresh firmware start = a Windows boot only); PerfAfr 1..13 = G+0xd06160 AFR/CS state at StartDevice; PerfPin 1..13 = G+0xd4c004 core state at StartDevice (bench only) */
    unsigned long perf_log, perf_cap, perf_temp_c, perf_floor, perf_afr, perf_pin;
    /* PERF.md section 10.10 (054): PerfTrace 20..2000 = a sampler thread every PerfTrace ms writes PTRA (and every 5th sample PTRB) lines, PerfTraceN samples (default 500, max 4000) */
    unsigned long perf_trace, perf_trace_n;
    /* PERF.md section 10.10: PerfDemand 1..13 = GFX1 fixed requester-0 demand (cfg+0xb0, the firmware applies it; caps and PerfTempC still bound it), PerfUtilTgt 1..100 =
     * utilisation target of the PI controller (cfg+0xa8); written at StartDevice whenever they differ from the live cfg words (0 restores the controller / init target) */
    unsigned long perf_demand, perf_util_tgt;
    /* GPUFLOOR (RE-ANSWER-NATIVEPERF-Q3.md), every one 0 (default) = nothing written, byte-identical: PerfFloorRt 1..13 = cfg+0xec = f * 100 (the run-time requester-9 floor; runtime knob too);
     * FaIdleTol 1..90 / FaTimerUs 1..8000 / FaFixed 1..13 = the FA (wake ladder) override block in the role-1 region (runtime knobs too); IdleOffLive 1 = pwr_idle_off follows the live cfg+0x30 at BOOT / ATTACH */
    unsigned long perf_floor_rt, fa_idle_tol, fa_timer_us, fa_fixed, idle_off_live;
    /* PERF.md section 12.5: PerfFwUtil 1 = the kext's FwUtil perf-monitor tunables (fabric level 0..3 from the GPU idle counter) into cfg+0x9e8 at StartDevice (BOOT and ATTACH);
     * GFX1 runs the monitor only while the power-zone controller posts event 0x18 (PB+0x44a0 != 0), which ours does not: logged, inert until then. 0 (default) = not written */
    unsigned long perf_fwutil;
    /* PERF.md section 13 (0 = the 061 behaviour; INTEGRATION.md 066: BusyCache default 1, JobStamps default 0). BusyCache bit 0: the kept target invalidates (CacheScope bit 2) run at a BuildPagingBuffer only before a TRANSFER / FILL
     * (the operations that touch the memory with the CPU; a late clean + invalidate never loses data, so a page-table update or a residency notice does not need it); bit 1: the deferral also
     * with DisplayMode != 0 (the display copy thread cleans + invalidates the primary itself before it reads it, AgxDdiPresent settles first). JobStamps 1: the KSM completion stamps of every
     * render job (the LAT4 record, no line) go into a ring of AGX_JOBSTAMP_RING that the escape AGX_ESCAPE_JOBSTAMPS ('AGXJ') reads (gpubench --gpustamps) */
    unsigned long busy_cache, job_stamps;
    /* NP-S1 (registry LazyInval, default 0 = byte-identical behaviour): bit 0 = the target invalidate after a job is not run for an extent of a CpuVisible 0 allocation (agx_vmap_ext.nocpu): it
     * is owed (kept in a small list) and runs when the allocation is destroyed, or at a paging FILL / TRANSFER / residency notice that overlaps it; bit 1 = a paging FILL / TRANSFER / residency notice settles only the
     * kept (deferred) invalidates whose physical range it overlaps; bit 2 = the deferral (CacheScope bit 2) is allowed with DisplayMode != 0 (as BusyCache bit 1; every display reader invalidates its source itself) */
    unsigned long lazy_inval;
    /* NATIVE-PERF S0 (core/agx_perfledger.h), registry PerfLedger, also a runtime knob (agxlog -k PerfLedger=1): 0 (default) = off. 1 = the per-process KMD ledger lines (PL v1, every 10 s while a process submits
     * and at its DestroyProcess) and the "health gpu" line (real GPU busy % from the CQ stamps, the P-state, cache bytes per job); 2 = also the histograms (PLH). Turns KickLat bit 0 (the CQ stamps) on. Log-only. */
    unsigned long perf_ledger;
    unsigned long burst_floor, burst_hold_ms; /* BURSTFLOOR K3, registry BurstFloor 0..13 / BurstHoldMs 0..5000 (also runtime knobs): 0 (default) = no burst policy, nothing written */
    unsigned long gpu_busy_hint;   /* R29(b), registry GpuBusyHint (also a runtime knob): 0 (default) = no hypercall; 1 = the submission thread sends the GPU-busy hint of the OpenBoot monitor's memory floor (agx_gbh.h, HVC 0xC6000008; a monitor without MEMDVFS_GPU answers NOT_SUPPORTED at the probe: nothing is sent) */
    unsigned long uat_user_cached; /* CACHEMAP, registry UatUserCached (also a runtime knob): 0 (default) = UMD allocations map with UAT flags 0x308 (uncached); 1 = 0x300 (GPU-cacheable), for processes created after the change */
    unsigned long icache_skip;     /* PERF.md section 8, registry IcacheSkip: 1 = no devctl 0x33 before a render job flagged AGX_SUBMIT_FLAGS_CODE_SAME; 0 (default) = sent before every job */
    unsigned long rtm_zero_need;   /* PERF.md item 1, registry RtmZeroNeed: 1 (default since 029) = agx_rnd_prepare zeroes / cleans only the RTM part the job's layout uses (agx_dev.rtm_zero_need); 0 = the whole 4 MiB buffer */
    unsigned long cache_scope;     /* PERF.md item 2, registry CacheScope: bit 0 (default 1 since 029) = honour the compute blobs' cache hints; bit 1 (default 0, INTEGRATION.md 029) = honour the render blobs' range table (AGX_SUBMIT_FLAGS_RANGES); bit 2 (default 0, PERF.md section 8) = defer the target invalidate of a blob with AGX_SUBMIT_FLAGS_INVAL_DEFER to the settle escape; 0 = every extent in both phases (struct agx_gpu.cache_scope) */
    unsigned long uma_reserve_fixed; /* UMA registry UmaReserveFixed: 1 = regs 0xa5a8 / 0xa5a0 keep the constant MAX_COUNT 0x60 (old behaviour); 2..0x200 = forced MAX_COUNT (clamped 0x60..0x200; T4 = 0x200); 0 (default) = clamp(user-block word2 / 3, 0x60, 0x200) per job */
    unsigned long uma_bind;        /* UMABIND (the research notes Q4) registry UmaBind: 1 = the 3D / TA config records bind a real UMA pool state (+0x36 / +0x3e / +0x46) with a per-submit counter; 0 (default) = the stand-in as before */
    unsigned long uma_trace;       /* UMABIND registry UmaTrace: 1 = UMA descriptor slot 0 logged before and after every render job (rate limited); 0 (default) = off */
    unsigned long tlb_inv_all;     /* TLB.md registry TlbInvAll: 1 = invalidate the context's TLB before every user job (discriminator); 0 (default) = on unmap / remap / park only */
    unsigned long devctl_pwr_cookie; /* ICACHE.md registry DevctlPwrCookie: 1 (default) = bump the power-assert cookie cfg +0x1c99 for a power-asserted devctl (0x08, 0x33) as macOS does; 0 = the old behaviour */
    unsigned long display_mode; /* DISPLAY.md: DisplayMode, see the list above (0 = render-only, the default) */
    unsigned long display_copy_hz; /* DISPLAY.md 8 (048): DisplayCopyHz, see the list above (0 = the default 10) */
    unsigned long display_test_pattern; /* DISPLAY.md 8 (055): DisplayTestPattern, see the list above (0 = off, the default) */
    unsigned long display_fb_clean; /* DISPLAY.md 8 (055): DisplayFbClean (0 = off, the default) */
    unsigned long display_full_fence, display_full_clean; /* DISPLAY.md 12 (084), DisplayMode 3: DisplayFullFence (default 1), DisplayFullClean (default 0) */
    unsigned long display_direct_flip; /* PRIMARYLOSS.md, DisplayMode 3: DisplayDirectFlip (default 1) = DRIVERCAPS.SupportDirectFlip */
    unsigned long display_ext, display_ext_copy; /* W3 B4: DisplayExt (default 1), DisplayExtCopy (default 0), DisplayMode 3 only, per start */
    unsigned long display_ext_hz_max; /* DisplayExtHzMax (default 60): the highest refresh the external displays offer; 120 needs two pipes (MODE120-DIFF.md) and is not served yet */
    unsigned long display_mpo3, display_mpo3_vsync; /* MPO3.md, DisplayMode 3: DisplayMpo3 (default 1, read at DriverEntry), DisplayMpo3Vsync (default 1, per start) */
    unsigned long display_only; /* DISPLAY.md 8 (055): DisplayOnly (0 = off, the default) */
    unsigned long display_flip_test; /* DISPLAY.md 10 (068): DisplayFlipTest 1 = the G1 self-test at StartDevice, DisplayMode 0 only (0 = off, the default) */
    unsigned long display_async; /* DISPLAY.md 10 (068): DisplayAsyncPresent, display-only path: 1 = the worker copies, PresentDisplayOnly returns pending (DisplayMode 1: default 0 = the 062 synchronous copy; DisplayMode 2: always 1) */
    unsigned long display_hz; /* DISPLAY.md 10 (068): DisplayHz 60 or 120 overrides the refresh the flip service reports (0 = the service's, else 60) */
    unsigned long display_flip_bufs;  /* DISPLAY.md 10.14 (075): DisplayFlipBuffers 2..4, the flip buffers of DisplayMode 2 (default 3) */
    unsigned long display_flip_hold;  /* DISPLAY.md 10.14 (075): DisplayFlipHold 0..3 refresh periods a replaced buffer is not written; 4 = auto (077 default: 0 behind EL2's latch gate, else 1) */
    unsigned long display_flip_latch; /* DISPLAY.md 10.14 (075): DisplayFlipLatch 1 = flips leave at the next vsync tick, 0 = when the copy ends (074; the default since 076, DISPLAY.md 10.15) */
    unsigned long display_hw_cursor;  /* DISPLAY.md 10.15 (076): DisplayHwCursor 1 = DisplayMode 2 claims the pointer and draws it into the flip buffers at the tick (default), 0 = DWM draws it */
    unsigned long display_vsync_phase; /* DISPLAY.md 10.15 (076): DisplayVsyncPhase 0..99 = percent of a period after dxgkrnl's vsync-count boundary for the tick (default 6, DISPLAY.md 17; 076 was 25), 100 = the 075 anchor */
    unsigned long display_flip_gate;  /* DISPLAY.md 10.16 (077): DisplayFlipGate 0..300 = percent of a period from a flip's commit to "displayed" (default 100; 0 = off, the 076 behaviour) */
    unsigned long display_flip_cache; /* DISPLAY.md 10.19 (080): DisplayFlipCache 0 = write-combined + clean at allocation + DSB SY per build (default), 1 = cached + DC CIVAC per build, 2 = the 078 behaviour */
    unsigned long display_flip_cadence; /* DISPLAY.md 10.18 (079): DisplayFlipCadence 1 = flips only at the grid ticks with EL2's gate counted from the submit (default), 0 = the 077 rule */
    unsigned long display_flip_margin;  /* DISPLAY.md 10.18 (079): DisplayFlipMargin 0..4000 us: the submit gate is one period minus this (default 1500) */
    unsigned long display_flip_gone;    /* DISPLAY.md 10.18 (079): DisplayFlipGone 1 = EL2 finishes a flip when the DCP's queue no longer holds it (op 0x13), the timer is the fallback; 0 = the timer (default) */
    unsigned long display_flip_direct;  /* DISPLAY.md 10.20 (083): DisplayFlipDirect 0..100 = percent of the screen a present must cover to be copied straight into a flip buffer (default 50; 0 = off, every present through the shadow) */
    unsigned long display_copy_threads; /* DISPLAY.md 10.20 (083): DisplayCopyThreads 0..3 helper threads for copies of 2 MB and more (default 3) */
    unsigned long display_present_rows; /* DISPLAY.md 17 (119): DisplayPresentRows 1 = PresentDisplayOnly locks only the rows its rectangles span (default), 0 = the whole primary */
    unsigned long display_flip_post_ready; /* DISPLAY.md 17 (119): DisplayFlipPostReady 1 = a built frame flips once the flip before is gone (default), 0 = at the next tick (079 grid) */
    unsigned long display_miss_log;     /* DISPLAY.md 17 (119): DisplayMissLog 1 = the per-second "dm2 miss" lines while frames come (default), 0 = off */
    unsigned long fence_in_order; /* DISPLAY.md 8 (055): FenceInOrder (0 = off, the default; DisplayMode 1 always keeps the order) */
    unsigned long pool_overflow; /* CONTEXTS.md section 9 registry PoolOverflow: 1 (default) = a render slot's big buffers come from Windows RAM once the reserved pool runs short; 0 = the reserved pool only */
    unsigned long qai_mode; /* m1c: bit0 type 15 PHYSICALADAPTERCAPS, bit1 types 26 / 27, bit2 type 34 under MemModel 0; default 1 (m1e: 15 answered with the FDO handle) */
    wchar_t render_base_buf[200];
    unsigned short render_base_len; /* bytes, no terminator */
};

/* the service key of DriverEntry's RegistryPath, remembered for the breadcrumbs and the parameters */
/* 026: 1 when a log line should also go to DbgPrintEx (LogLevel 1, or the line reports a failure); 090: and the DbgPrintEx rate limit has room (LogLevel 2 = no limit). Any IRQL. */
_Bool agx_aux_dbg_wanted(const char *text);
/* 090: DbgPrintEx lines the rate limit dropped since DriverEntry (the health line) */
unsigned long long agx_aux_dbg_suppressed(void);
/* 090: LogLevel 2 writes every sample of the hot-path log (core/agx_os.h agx_log_hot); the macro is expanded at the call site, so this redefinition holds for the glue files that include this header */
extern volatile long g_agx_log_level;
#undef AGX_LOG_HOT_ALL
#define AGX_LOG_HOT_ALL (g_agx_log_level >= 2)
void agx_aux_set_regpath(const wchar_t *path, unsigned chars);
/* inst-002 breadcrumb: DbgPrintEx + LastStep (REG_SZ "<step> status 0x........") and, when fail, LastStartFail, under the service key. PASSIVE_LEVEL only (silently only DbgPrintEx otherwise). */
void agx_trace(const char *step, long status, _Bool fail);
/* a named REG_SZ note under the service key (the crumb page status), PASSIVE_LEVEL only */
void agx_aux_note(const wchar_t *name, const char *text);
void agx_params_read(struct agx_params *p, agx_os *os /* may be NULL: no log line */);
/* swap2: the values read at StartDevice and nowhere else (not at DriverEntry / AddDevice): SharedGpuOnly. Logs the value (os != NULL). */
void agx_params_read_start(struct agx_params *p, agx_os *os);

/* ---- the control device -------------------------------------------------------------------------------------------------------------- */
struct agx_ctl_ops {
    /* fill `out` (cap bytes, at least AGXSYS_LOG_BYTES) with the log page; returns an NTSTATUS value */
    long (*get_log)(void *ctx, void *out, unsigned long cap);
    long (*rerun)(void *ctx, struct agxsys_rerun_out *out);
    /* IOCTL_AGXSYS_GET_GPUSTATE: which 0 = the report now, 1 = the one saved at the last hang; text into out (cap bytes, at least AGX_DIAG_BYTES); *got = text bytes, *hang_n / *hang_fence = the saved report's counters */
    long (*gpustate)(void *ctx, unsigned long which, char *out, unsigned long cap, unsigned long *got, unsigned long *hang_n, unsigned long *hang_fence);
    /* IOCTL_AGXSYS_KNOB (FULLRESET.md Q5): fills io->value / old / status; returns an NTSTATUS value (success also for a refused knob: the reason is io->status) */
    long (*knob)(void *ctx, struct agxsys_knob_io *io);
    /* IOCTL_AGXSYS_GET_SCANOUT: the chunk of the shown primary from `offset` into dst (cap bytes) with the header filled in hdr (status says whether a frame is shown); *got = bytes copied; returns an NTSTATUS value */
    long (*scanout)(void *ctx, unsigned long offset, unsigned long want_seq, unsigned char *dst, unsigned long cap, struct agxsys_scanout_hdr *hdr, unsigned long *got);
    /* IOCTL_AGXSYS_GET_SNAP (SECS6): the chunk of the pool snapshot file from `offset` into dst (cap bytes), header in hdr (status says whether it could be taken); *got = bytes copied; returns an NTSTATUS value */
    long (*snap)(void *ctx, unsigned long offset, unsigned long want_seq, unsigned char *dst, unsigned long cap, struct agxsys_snap_out *hdr, unsigned long *got);
};
/* NOTE: GET_CRUMBS and GET_STATE are served by the control device itself (agx_wddm_aux.c), with no adapter bound */
/* 006: AddDevice (not DriverEntry): create the named, admin-only control device and its symbolic link. Fail-soft: a failure is traced and returns the status, the caller goes on without a control channel. */
long agx_ctl_create(void *driver_object);
/* DriverEntry, AFTER DxgkInitialize succeeded: chain the dispatch routines dxgkrnl installed (CREATE / CLOSE / CLEANUP / DEVICE_CONTROL) behind ours: our device is served here, every other device object goes
 * to dxgkrnl's routine. Called again from AddDevice and StartDevice: when dxgkrnl re-installed its own routine the hook is put back (logged). */
long agx_ctl_hook(void *driver_object, _Bool *rehooked);
void agx_ctl_set_hook_mode(unsigned long m); /* DriverEntry, before agx_ctl_hook: 0 = never touch the driver object's MajorFunction table */
void agx_ctl_delete(void); /* after the last RemoveDevice (crumb file written first) and DxgkDdiUnload */
/* the running adapter binds its ops at the end of a successful start and unbinds first thing at a stop; unbind waits for an IOCTL in flight */
void agx_ctl_bind(void *ctx, const struct agx_ctl_ops *ops);
void agx_ctl_unbind(void *ctx);
/* the last log page of a stopped / failed instance (so agxlog can read it after Code 43): copy in, valid flag. page is AGXSYS_LOG_BYTES. */
void *agx_ctl_snapshot_buffer(void);
void agx_ctl_snapshot_valid(_Bool v);
_Bool agx_ctl_created(void);
_Bool agx_ctl_hooked(void);
/* DriverEntry: the build string and load time of this image, served by IOCTL_AGXSYS_GET_STATE (stale image detection) */
void agx_ctl_set_build(const char *build, unsigned long long load_time);
/* the xlog counters, for IOCTL_AGXSYS_GET_STATE */
void agx_xlog_counters(unsigned long *used, unsigned long *dropped);

/* m1b extended log (IOCTL_AGXSYS_GET_XLOG): every agx_log line in full, append-only, allocated in DriverEntry and kept until Unload. append is legal at <= DISPATCH_LEVEL. */
void agx_xlog_init(void);
void agx_xlog_append(const char *text, size_t len);
/* FWREC2.md Q3: opens the last AGXSYS_XLOG_HANG_RESERVE bytes of the extended log; called at the first GPU hang (before its report is logged) */
void agx_xlog_hang_open(void);

/* ---- the render job from files (the agxsys render job, same refusals and log text with the prefix "agxkmd:") --------------------------------------------- */
_Bool agx_aux_render_job(struct agx_gpu *g, agx_os *os, const struct agx_params *p);

#endif
