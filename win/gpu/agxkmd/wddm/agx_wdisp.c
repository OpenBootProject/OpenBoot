// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md stage 2A: see agx_wdisp.h. UNTESTED on hardware.
 * The VidPN part is dod/agx_dod.c's (one source, one target, one mode: the POST mode), with a 60 Hz signal instead of "not specified" (a full adapter is paced by its vsync) and the source format
 * A8R8G8B8 (the D3D primaries; the POST buffer itself is X8R8G8B8, and the scan-out ignores alpha: docs-src/m5/hardware-results.md "dcp-zero-copy gate"). Windows facts are the WDK 10.0.28000 headers
 * (km/dispmprt.h, shared/d3dkmddi.h, shared/d3dkmdt.h) and the dxgkrnl reading of DISPLAY.md section 2. */
#include <ntddk.h>
#include <dispmprt.h>
#include <ntstrsafe.h>

#include "agx_wdisp.h"
#include "agx_os_wdm.h"
#include "agx_crumb.h"
#include "agx_wflip.h"
#include "agx_wext.h"
#include "../../agxumd/agx_submit_abi.h"

#define AGX_WDISP_TAG 'dxgA'
#define AGX_WDISP_SOURCE 0u
#define AGX_WDISP_TARGET 0u
#define AGX_WDISP_LOGS 16 /* rate limit of the per-flip log lines */

/* ---- small helpers ------------------------------------------------------------------------------------------------------------------------------------------------------------------ */

static uint64_t agx_wdisp_now_us(void)
{
    return KeQueryInterruptTime() / 10u; /* 100 ns units */
}

/* the flip latch: a raw spin word with the IRQL raised to HIGH_LEVEL, so a SetVidPnSourceAddress at DIRQL on the same CPU cannot preempt the holder */
static KIRQL agx_wdisp_lock(AGX_WDISP *d)
{
    KIRQL old;

    KeRaiseIrql(HIGH_LEVEL, &old);
    while (InterlockedCompareExchange(&d->latch, 1, 0) != 0)
        YieldProcessor();
    return old;
}

static void agx_wdisp_unlock(AGX_WDISP *d, KIRQL old)
{
    InterlockedExchange(&d->latch, 0);
    KeLowerIrql(old);
}

static BOOLEAN agx_wdisp_acquire2_offered(const DXGKRNL_INTERFACE *x)
{
    return x->Size >= RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DxgkCbAcquirePostDisplayOwnership2) && x->Version >= DXGKDDI_INTERFACE_VERSION_WDDM2_2 &&
           x->DxgkCbAcquirePostDisplayOwnership2 != NULL;
}

/* ---- the vsync thread and the copy thread (048) --------------------------------------------------------------------------------------------------------------------------------------- */
/* DISPLAY.md 8 (048): 047 froze the whole machine once its start passed the monitor arrival, with no crumb on disk. The design since then:
 *  - the vsync thread does only light work every 16 ms: it takes the latched flip, snapshots its description, and reports CRTC_VSYNC the WDK way (DxgkCbNotifyInterrupt at DIRQL inside
 *    DxgkCbSynchronizeExecution, the DPC queued from the same DIRQL callback, the adapter DPC calls DxgkCbNotifyDpc);
 *  - the copy thread (PASSIVE_LEVEL, priority AGX_WDISP_COPY_PRIO, below the normal 8) copies the newest snapshot at most DisplayCopyHz times a second (default 10), skips the frames in between and never
 *    queues them; a copy above 100 ms drops the rate to 10 Hz, and it never uses more than half of one core (agx_disp_pace);
 *  - no decode or copy runs in a DPC, under a spin lock or in a DDI; the copy thread is the only writer of the POST buffer besides the bugcheck screen (SystemDisplayWrite);
 *  - the crumb ring goes to disk after display ON (StartDevice), the first commit (agx_wddm.c), the first flip taken here and the first copy, and the first ticks / copies leave crumbs. */
#define AGX_WDISP_COPY_PRIO 6
#define AGX_WDISP_CK_FIRST 3 /* crumbs of the first vsync ticks and copies */

static BOOLEAN agx_wdisp_vsync_thunk(PVOID ctx)
{
    AGX_WDISP *d = (AGX_WDISP *)ctx;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n;

    DXGK_MULTIPLANE_OVERLAY_VSYNC_INFO2 vi;

    RtlZeroMemory(&n, sizeof n);
    if (d->mpo3_seen && d->cfg2b.mpo3_vsync) {
        /* MPO3.md: once dxgkrnl flips through SetVidPnSourceAddressWithMultiPlaneOverlay3, a flip entry made from an MPO present carries its PresentId per layer and dxgmms2 28000
         * (VidSchiIsExpectedVSyncCookie) completes it only from a CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2 cookie (layer mask + PresentId; the CRTC_VSYNC branch compares the address of
         * non-MPO entries only). The PresentId of the frame now in the panel: dxgkrnl completes that flip. */
        RtlZeroMemory(&vi, sizeof vi);
        vi.LayerIndex = 0;
        vi.PresentId = d->shown_pid;
        n.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2;
        n.CrtcVsyncWithMultiPlaneOverlay2.VidPnTargetId = AGX_WDISP_TARGET;
        n.CrtcVsyncWithMultiPlaneOverlay2.MultiPlaneOverlayVsyncInfoCount = 1;
        n.CrtcVsyncWithMultiPlaneOverlay2.pMultiPlaneOverlayVsyncInfo = &vi;
    } else {
        n.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
        n.CrtcVsync.VidPnTargetId = AGX_WDISP_TARGET;
        n.CrtcVsync.PhysicalAddress.QuadPart = d->shown_addr; /* the address SetVidPnSourceAddress gave for the frame now in the panel: dxgkrnl completes that flip */
    }
    d->dxgk->DxgkCbNotifyInterrupt(d->dxgk->DeviceHandle, &n);
    d->dxgk->DxgkCbQueueDpc(d->dxgk->DeviceHandle); /* as an ISR does: queued at DIRQL right after the notification; the adapter's DPC routine calls DxgkCbNotifyDpc */
    return TRUE;
}

/* DISPLAY.md 8 (055), DisplayFbClean 1: the POST buffer is mapped write-combined (Normal non-cacheable), so the stores reach DRAM without maintenance; this rules the cache attribute out on hardware:
 * DC CIVAC over what was written (KeInvalidateRangeAllCaches, ntoskrnl 28000: a dc civac loop, then dsb sy) */
static void agx_wdisp_fb_written(AGX_WDISP *d, SIZE_T bytes)
{
    if (!d->fb_clean || d->fb == NULL)
        return;
    if (bytes > d->fb_len)
        bytes = d->fb_len;
    KeInvalidateRangeAllCaches(d->fb, (ULONG)bytes);
    KeMemoryBarrier();
}

/* DISPLAY.md 8 (055): DisplayTestPattern, at display ON (StartDevice): the sample of the firmware picture, the bars, the sample of the bars */
static void agx_wdisp_paint_pattern(AGX_WDISP *d)
{
    agx_status ast;

    agx_disp_sample(d->fb, d->mode.pitch, d->mode.width, d->mode.height, &d->post_before);
    ast = agx_disp_bars(d->fb, d->mode.pitch, d->mode.width, d->mode.height);
    agx_wdisp_fb_written(d, d->fb_len);
    agx_disp_sample(d->fb, d->mode.pitch, d->mode.width, d->mode.height, &d->post_bars);
    d->t_pattern_us = agx_wdisp_now_us();
    d->next_check_us = d->t_pattern_us + 1000000u;
    InterlockedExchange(&d->pattern_held, ast == AGX_OK ? 1 : 0);
    agx_log(d->log, "agxkmd: display: test pattern %u (%s): colour bars %s; POST sample before: sum 0x%08lx nonzero %lu of %lu (the firmware picture), after: sum 0x%08lx nonzero %lu of %lu; fb clean %u\n",
            d->test_pattern, d->test_pattern == 2 ? "kept for the whole start, frames not copied" : "kept until the first copied frame", ast == AGX_OK ? "painted" : "REFUSED",
            (unsigned long)d->post_before.sum, (unsigned long)d->post_before.nonzero, (unsigned long)d->post_before.n, (unsigned long)d->post_bars.sum, (unsigned long)d->post_bars.nonzero,
            (unsigned long)d->post_bars.n, (unsigned)d->fb_clean);
}

/* copy thread, while the bars are held: read them back at 1, 3, 9 and 27 s; a change means another writer of the buffer (firmware, EL2, a stray copy) */
static void agx_wdisp_check_pattern(AGX_WDISP *d, uint64_t now)
{
    struct agx_disp_sample s;

    if (!d->pattern_held || d->n_check >= 4 || now < d->next_check_us)
        return;
    d->n_check++;
    d->next_check_us = d->t_pattern_us + (d->next_check_us - d->t_pattern_us) * 3u;
    agx_disp_sample(d->fb, d->mode.pitch, d->mode.width, d->mode.height, &s);
    agx_crumb("display: test pattern read back at %llu ms: sum 0x%08lx nonzero %lu (%s)", (unsigned long long)((now - d->t_pattern_us) / 1000u), (unsigned long)s.sum, (unsigned long)s.nonzero,
              s.sum == d->post_bars.sum && s.nonzero == d->post_bars.nonzero ? "intact" : "CHANGED: another writer");
    if (d->n_check == 1)
        agx_crumb_pcr_flush("display test pattern read back");
}

/* one copy of the snapshot into the POST buffer; PASSIVE_LEVEL, copy thread only */
static void agx_wdisp_copy(AGX_WDISP *d, HANDLE h, UINT seg, LONGLONG addr, const struct agx_m2_alloc *desc, UINT64 bytes, BOOLEAN desc_ok)
{
    struct agx_disp_plan plan;
    struct agx_fbc_stats st;
    struct agx_disp_sample ss;
    const char *why = "";
    UINT64 off = (UINT64)addr;
    UCHAR *src;
    agx_status ast;

    if (!desc_ok) {
        why = "no description of the allocation";
        goto drop;
    }
    if (agx_disp_plan_make(&plan, desc, bytes, d->mode.width, d->mode.height, &why) != AGX_OK)
        goto drop;
    if (plan.how == AGX_DISP_COPY_DECODE && (d->staging == NULL || d->staging_len < plan.staging)) {
        why = "compressed primary and no staging buffer";
        goto drop;
    }
    src = (UCHAR *)d->ops.seg_ptr(d->ops.ctx, seg, off, plan.span);
    if (src == NULL) {
        why = "the address is not inside segment 1's CPU mapping";
        goto drop;
    }
    if (plan.span <= 0xffffffffull)
        KeInvalidateRangeAllCaches(src, (ULONG)plan.span); /* the GPU wrote DRAM; the segment mapping is cached (agx_wddm_seg_alloc) */
    /* DISPLAY.md 8 (055): what the frame holds (a black panel with an all-zero primary means nobody drew, not a broken copy). Linear only: a compressed source is sampled after its decode, in the POST. */
    RtlZeroMemory(&ss, sizeof ss);
    if (plan.how == AGX_DISP_COPY_ROWS && d->logged_copy < AGX_WDISP_LOGS)
        agx_disp_sample(src, plan.src_pitch, plan.cw, plan.ch, &ss);
    if (d->test_pattern == 2 && d->pattern_held) {
        if (InterlockedIncrement(&d->logged_copy) <= AGX_WDISP_LOGS)
            agx_log(d->log, "agxkmd: display: frame %p seg %u addr 0x%llx %ux%u fmt %u not copied (DisplayTestPattern 2 keeps the bars); source sample sum 0x%08lx nonzero %lu of %lu\n", (void *)h, seg,
                    (unsigned long long)addr, plan.sw, plan.sh, desc->format, (unsigned long)ss.sum, (unsigned long)ss.nonzero, (unsigned long)ss.n);
        return;
    }
    ast = agx_disp_scanout(&plan, src, plan.span, d->fb, d->mode.pitch, d->staging, d->staging_len, &st);
    if (ast != AGX_OK) {
        why = "scan-out copy refused (decode or length)";
        goto drop;
    }
    agx_wdisp_fb_written(d, (SIZE_T)plan.ch * d->mode.pitch);
    if (InterlockedExchange(&d->pattern_held, 0))
        agx_crumb("display: test pattern replaced by the first copied frame (%ux%u)", plan.cw, plan.ch);
    InterlockedIncrement64(&d->n_copy);
    if (InterlockedIncrement(&d->logged_copy) <= AGX_WDISP_LOGS) {
        struct agx_disp_sample ps;

        agx_disp_sample(d->fb, d->mode.pitch, plan.cw, plan.ch, &ps);
        agx_log(d->log, "agxkmd: display: frame %p seg %u addr 0x%llx %ux%u fmt %u %s -> panel (%ux%u copied%s; records empty %u solid %u raw %u comp %u unknown %u); sample source sum 0x%08lx nonzero %lu "
                        "of %lu, POST sum 0x%08lx nonzero %lu of %lu\n", (void *)h, seg,
                (unsigned long long)addr, plan.sw, plan.sh, desc->format, plan.how == AGX_DISP_COPY_DECODE ? "compressed, decoded" : "linear", plan.cw, plan.ch, plan.swiz_rb ? ", R/B swizzled" : "",
                st.empty, st.solid, st.raw, st.comp, st.unknown, (unsigned long)ss.sum, (unsigned long)ss.nonzero, (unsigned long)ss.n, (unsigned long)ps.sum, (unsigned long)ps.nonzero,
                (unsigned long)ps.n);
    }
    return;
drop:
    InterlockedIncrement64(&d->n_drop);
    if (InterlockedIncrement(&d->logged_drop) <= AGX_WDISP_LOGS)
        agx_log(d->log, "agxkmd: display: frame %p seg %u addr 0x%llx not shown: %s\n", (void *)h, seg, (unsigned long long)addr, why);
}

/* the window and the shown primary, published under the latch for the guard's pre-check and IOCTL_AGXSYS_GET_SCANOUT (flip thread only) */
static void agx_wdisp_publish(AGX_WDISP *d)
{
    struct agx_fflip_win w;
    struct agx_scancap_src s;
    KIRQL old;

    agx_fflip_window(&d->ff, &w);
    agx_scancap_src_make(&d->ff, &s);
    old = agx_wdisp_lock(d);
    d->win = w;
    d->scan = s;
    agx_wdisp_unlock(d, old);
}

static KSTART_ROUTINE agx_wdisp_thread;
static VOID agx_wdisp_thread(PVOID ctx)
{
    AGX_WDISP *d = (AGX_WDISP *)ctx;
    PVOID objs[2] = {&d->timer, &d->stop_ev};

    for (;;) {
        HANDLE h = NULL;
        UINT seg = 0;
        LONGLONG addr = 0;
        UINT64 pid = 0;
        LONG take = 0, tick;
        KIRQL old;
        NTSTATUS st = KeWaitForMultipleObjects(2, objs, WaitAny, Executive, KernelMode, FALSE, NULL, NULL);
        BOOLEAN notified = FALSE;

        if (st == STATUS_WAIT_1 || d->stop)
            break;
        InterlockedExchange64(&d->t_vsync_us, (LONG64)agx_wdisp_now_us());
        tick = (LONG)InterlockedIncrement64(&d->n_tick);
        old = agx_wdisp_lock(d);
        if (d->pend_valid) {
            h = d->pend_h;
            seg = d->pend_seg;
            addr = d->pend_addr;
            pid = d->pend_pid;
            d->pend_valid = 0;
            take = 1;
        }
        agx_wdisp_unlock(d, old);
        if (take) {
            struct agx_m2_alloc desc;
            UINT64 bytes = 0;
            BOOLEAN ok;
            KIRQL sirql;

            RtlZeroMemory(&desc, sizeof desc);
            ok = d->ops.alloc_desc(d->ops.ctx, h, &desc, &bytes) ? TRUE : FALSE; /* the flip is pending, so the allocation is alive now; the copy thread uses the copy */
            d->shown_h = h;
            d->shown_seg = seg;
            d->shown_addr = addr;
            d->shown_pid = pid;
            KeAcquireSpinLock(&d->snap_lock, &sirql);
            d->snap.h = h;
            d->snap.seg = seg;
            d->snap.addr = addr;
            d->snap.desc = desc;
            d->snap.bytes = bytes;
            d->snap.desc_ok = ok;
            d->snap.seq++;
            KeReleaseSpinLock(&d->snap_lock, sirql);
            if (!d->flushed_flip) {
                d->flushed_flip = TRUE;
                agx_log(d->log, "agxkmd: display: first flip taken at tick %ld: alloc %p seg %u addr 0x%llx desc %u (%ux%u fmt %u layout %u)\n", (long)tick, (void *)h, seg, (unsigned long long)addr, (unsigned)ok,
                          desc.width, desc.height, desc.format, desc.layout);
                agx_crumb_pcr_flush("display first flip");
            }
        }
        if (d->vsync_on && !d->sysdisp) {
            BOOLEAN ret = FALSE;

            if (NT_SUCCESS(d->dxgk->DxgkCbSynchronizeExecution(d->dxgk->DeviceHandle, agx_wdisp_vsync_thunk, d, 0, &ret))) {
                InterlockedIncrement64(&d->n_vsync);
                notified = TRUE;
            }
        }
        if (tick <= AGX_WDISP_CK_FIRST)
            agx_crumb("display: vsync tick %ld: flip taken %ld, vsync on %ld, notified %u, visible %ld", (long)tick, (long)take, (long)d->vsync_on, (unsigned)notified, (long)d->visible);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static KSTART_ROUTINE agx_wdisp_copy_thread;
static VOID agx_wdisp_copy_thread(PVOID ctx)
{
    AGX_WDISP *d = (AGX_WDISP *)ctx;

    KeSetPriorityThread(KeGetCurrentThread(), AGX_WDISP_COPY_PRIO);
    for (;;) {
        LARGE_INTEGER to;
        uint64_t now = agx_wdisp_now_us(), wait_us = d->pace.period_us;
        HANDLE h;
        UINT seg;
        LONGLONG addr;
        struct agx_m2_alloc desc;
        UINT64 bytes;
        BOOLEAN ok, want;
        LONG64 seq;
        KIRQL sirql;
        uint64_t t0, t1;
        LONG n;

        if (d->pace.next_ok_us > now && d->pace.next_ok_us - now > wait_us)
            wait_us = d->pace.next_ok_us - now;
        to.QuadPart = -(LONGLONG)wait_us * 10;
        if (KeWaitForSingleObject(&d->stop_ev, Executive, KernelMode, FALSE, &to) == STATUS_SUCCESS || d->stop)
            break;
        now = agx_wdisp_now_us();
        if (d->sysdisp)
            continue;
        agx_wdisp_check_pattern(d, now); /* 055: before the pacing, so the read-back times hold */
        if (!agx_disp_pace_due(&d->pace, now))
            continue;
        if (d->pattern_held && InterlockedExchange(&d->blank, 0)) {
            agx_crumb("display: source dark while the test pattern is held: the bars stay (no black fill)");
            continue;
        }
        if (InterlockedExchange(&d->blank_force, 0)) {
            /* DISPLAY.md 19 (132): a NULL flip: the boot framebuffer the panel now scans gets no stale frame */
            agx_fb_fill(d->fb, d->mode.pitch, d->mode.width, d->mode.height, 0);
            agx_wdisp_fb_written(d, d->fb_len);
            agx_crumb("display: NULL flip: boot framebuffer filled black");
            continue;
        }
        if (InterlockedExchange(&d->blank, 0) && !d->visible) {
            t0 = agx_wdisp_now_us();
            agx_fb_fill(d->fb, d->mode.pitch, d->mode.width, d->mode.height, 0);
            agx_wdisp_fb_written(d, d->fb_len);
            t1 = agx_wdisp_now_us();
            (void)agx_disp_pace_done(&d->pace, t0, t1);
            agx_crumb("display: source dark: buffer filled black in %llu us", (unsigned long long)(t1 - t0));
            continue;
        }
        if (!d->visible)
            continue;
        KeAcquireSpinLock(&d->snap_lock, &sirql);
        h = d->snap.h;
        seg = d->snap.seg;
        addr = d->snap.addr;
        desc = d->snap.desc;
        bytes = d->snap.bytes;
        ok = d->snap.desc_ok;
        seq = d->snap.seq;
        KeReleaseSpinLock(&d->snap_lock, sirql);
        want = InterlockedExchange(&d->redraw, 0) != 0; /* cleared either way: one copy serves a redraw and a new frame */
        want = seq != 0 && (seq != d->copied_seq || want);
        if (!want)
            continue;
        if (d->copied_seq != 0 && seq > d->copied_seq + 1)
            InterlockedAdd64(&d->n_skip, seq - d->copied_seq - 1); /* the frames shown in between were never copied: skipped, not queued */
        d->copied_seq = seq;
        t0 = agx_wdisp_now_us();
        agx_wdisp_copy(d, h, seg, addr, &desc, bytes, ok);
        t1 = agx_wdisp_now_us();
        if (agx_disp_pace_done(&d->pace, t0, t1))
            agx_log(d->log, "agxkmd: display: copy took %llu us (> %u): copy rate down to %u Hz for this start\n", (unsigned long long)(t1 - t0), AGX_DISP_COPY_SLOW_US, d->pace.hz);
        n = InterlockedIncrement(&d->ck_copy);
        if (n <= AGX_WDISP_CK_FIRST)
            agx_crumb("display: copy %ld: frame seq %lld alloc %p desc %u in %llu us, copied %lld dropped %lld skipped %lld, rate %u Hz", (long)n, (long long)seq, (void *)h, (unsigned)ok,
                      (unsigned long long)(t1 - t0), (long long)d->n_copy, (long long)d->n_drop, (long long)d->n_skip, d->pace.hz);
        if (!d->flushed_copy) {
            d->flushed_copy = TRUE;
            agx_crumb_pcr_flush("display first copy");
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- DISPLAY.md 12 (084): DisplayMode 3, 2B on the full path ------------------------------------------------------------------------------------------------------------------------------
 * dxgkrnl's flips of DWM's primaries go to the panel through EL2 SHOWs of the primaries themselves (core/agx_fflip.c decides; no CPU copy for a linear BGRA8 primary).
 * The flip thread (PASSIVE, priority 15) is woken by the grid tick (a one-shot high-resolution timer re-armed on anchor + k / hz, the 075 grid) and by the latch DPC
 * (SetVidPnSourceAddress queues it at any IRQL). At a tick it reports DXGK_INTERRUPT_CRTC_VSYNC with the address the machine says is displayed; between ticks it only
 * takes flips and posts them (MAP on the first flip of each primary, then SHOW). Boot flips (compressed primaries, refusals) go to the copy thread's snapshot (2A). */
#define AGX_WDISP_FF_PRIO 15
#define AGX_WDISP_FF_IDLE_MS 100

static LONGLONG agx_wdisp_qpc(void)
{
    return KeQueryPerformanceCounter(NULL).QuadPart;
}

static int64_t agx_wdisp_ff_call(void *ctx, uint32_t op, const uint64_t a[5], uint64_t r[6])
{
    UNREFERENCED_PARAMETER(ctx);
    return agx_wflip_call(op, a, r);
}

/* the cache hook before a SHOW (DISPLAY.md 12 section 3): the deferred invalidates first (PERF.md section 8 RenderDefer: none are kept while the display is on unless BusyCache
 * bit 1), then DC CIVAC by VA over the primary at its first MAP (no dirty line of a CPU writer stays behind the panel's uncached DMA) and, with DisplayFullClean 1, at every SHOW */
static void agx_wdisp_ff_before_show(void *ctx, uint64_t pa, uint64_t bytes, uint32_t why)
{
    AGX_WDISP *d = (AGX_WDISP *)ctx;
    void *va;

    UNREFERENCED_PARAMETER(why);
    if (d->ops.settle)
        d->ops.settle(d->ops.ctx);
    va = d->ops.pa_va ? d->ops.pa_va(d->ops.ctx, pa, bytes) : NULL;
    if (va != NULL && bytes <= 0xffffffffull)
        KeInvalidateRangeAllCaches(va, (ULONG)bytes);
    KeMemoryBarrier();
}

static EXT_CALLBACK agx_wdisp_ff_tick;
static VOID agx_wdisp_ff_tick(PEX_TIMER Timer, PVOID Context)
{
    AGX_WDISP *d = (AGX_WDISP *)Context;
    uint64_t due, k;
    uint32_t skipped = 0;

    (void)KeSetEvent(&d->tick_ev, IO_NO_INCREMENT, FALSE);
    if (d->tick_stop)
        return;
    k = d->tick_k;
    due = agx_dflip_tick_next(agx_dflip_ticks_100ns((uint64_t)(agx_wdisp_qpc() - d->t0_qpc), (uint64_t)d->qpf), d->tick_anchor, d->ff.hz, &k, &skipped);
    d->tick_k = k;
    if (skipped)
        InterlockedExchangeAdd(&d->tick_skips, (LONG)skipped);
    (void)ExSetTimer(Timer, -(LONGLONG)due, 0, NULL);
}

static KDEFERRED_ROUTINE agx_wdisp_ff_wake_dpc;
static VOID agx_wdisp_ff_wake_dpc(PKDPC Dpc, PVOID Ctx, PVOID A1, PVOID A2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(A1);
    UNREFERENCED_PARAMETER(A2);
    (void)KeSetEvent(&((AGX_WDISP *)Ctx)->wake_ev, IO_NO_INCREMENT, FALSE);
}

/* the latched flip as the machine needs it; PASSIVE, on the flip thread, while the flip is pending (the allocation is alive) */
static void agx_wdisp_ff_resolve(AGX_WDISP *d, HANDLE h, UINT seg, LONGLONG addr, LONG64 fence, struct agx_fflip_frame *f)
{
    UINT64 bytes = 0, pa = 0;

    RtlZeroMemory(f, sizeof *f);
    f->h = h;
    f->seg = seg;
    f->addr = addr;
    f->fence = (uint64_t)fence;
    f->desc_ok = d->ops.alloc_desc(d->ops.ctx, h, &f->desc, &bytes) ? 1 : 0;
    f->bytes = bytes;
    if (f->desc_ok && d->ops.seg_pa && bytes != 0)
        f->pa_ok = d->ops.seg_pa(d->ops.ctx, seg, (UINT64)addr, bytes, &pa) ? 1 : 0;
    f->pa = pa;
}

/* a boot flip: the copy thread copies it into the POST buffer (the 2A snapshot of 048) */
static void agx_wdisp_ff_snap(AGX_WDISP *d, const struct agx_fflip_frame *f)
{
    KIRQL sirql;

    KeAcquireSpinLock(&d->snap_lock, &sirql);
    d->snap.h = (HANDLE)f->h;
    d->snap.seg = f->seg;
    d->snap.addr = f->addr;
    d->snap.desc = f->desc;
    d->snap.bytes = f->bytes;
    d->snap.desc_ok = f->desc_ok ? TRUE : FALSE;
    d->snap.seq++;
    KeReleaseSpinLock(&d->snap_lock, sirql);
    InterlockedExchange(&d->redraw, 1);
}

static void agx_wdisp_ff_health(AGX_WDISP *d, uint64_t now)
{
    const struct agx_fflip *m = &d->ff;
    uint64_t sig = m->n_frames + m->n_done * 3u + m->n_copy * 7u + (m->live ? 0u : 1u) + m->n_leave * 11u + (uint64_t)d->n_latch * 13u + (uint64_t)d->n_present * 17u;

    if (!agx_dflip_health_due(now, d->t_start_us, d->t_health_us, sig != d->health_sig))
        return;
    d->health_sig = sig;
    d->t_health_us = now;
    agx_log(d->log, "agxkmd: 2B full (084): %s, frames %llu flips %llu done %llu boot %llu 2A %llu, maps %llu evict %llu refused %llu, coalesced %llu busy %llu fence wait %llu late %llu, panel 0x%x shown 0x%llx, "
              "lat n %u mean %llu max %u us, vsyncs %lld (%s), ticks %lld skipped %ld; latched %lld null %lld overwritten %lld, guard %lld hit %lld late %lld, leave %llu left %llu "
              "max %llu us, stale unmaps %llu, presents %lld\n",
              m->live ? "live" : "off", (unsigned long long)m->n_frames, (unsigned long long)m->n_flips, (unsigned long long)m->n_done, (unsigned long long)m->n_boot,
              (unsigned long long)m->n_copy, (unsigned long long)m->n_maps, (unsigned long long)m->n_evict, (unsigned long long)m->n_map_refused, (unsigned long long)m->n_coalesced,
              (unsigned long long)m->n_busy, (unsigned long long)m->n_fence_wait, (unsigned long long)m->n_fence_late, (unsigned)m->panel, (unsigned long long)m->shown_addr, m->lat.n,
              (unsigned long long)(m->lat.n ? m->lat.sum_us / m->lat.n : 0), m->lat.max_us, (long long)d->n_vsync, d->vsync_on ? "on" : "off", (long long)d->n_tick, (long)d->tick_skips,
              (long long)d->n_latch, (long long)d->n_latch_null, (long long)d->n_latch_over, (long long)d->n_guard, (long long)d->n_guard_hit, (long long)d->n_guard_late,
              (unsigned long long)m->n_leave, (unsigned long long)m->n_left, (unsigned long long)m->leave_max_us, (unsigned long long)m->n_stale_unmaps, (long long)d->n_present);
    if (d->cfg2b.mpo3) /* MPO3.md: a flip at DIRQL logs only to DbgPrint, so the counters are here */
        agx_log(d->log, "agxkmd: 2B full MPO3: flips %lld plane 0 off %lld no plane 0 %lld refused %lld, vsync %s (shown pid %llu)\n", (long long)d->n_mpo3, (long long)d->n_mpo3_null,
                (long long)d->n_mpo3_none, (long long)d->n_mpo3_refused, d->mpo3_seen && d->cfg2b.mpo3_vsync ? "CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2" : "CRTC_VSYNC",
                (unsigned long long)d->shown_pid);
}

static KSTART_ROUTINE agx_wdisp_ff_thread;
static VOID agx_wdisp_ff_thread(PVOID ctx)
{
    AGX_WDISP *d = (AGX_WDISP *)ctx;
    PVOID objs[3] = {&d->tick_ev, &d->wake_ev, &d->stop_ev};
    BOOLEAN repoll = FALSE;

    KeSetPriorityThread(KeGetCurrentThread(), AGX_WDISP_FF_PRIO);
    for (;;) {
        LARGE_INTEGER to;
        NTSTATUS st;
        BOOLEAN tick, take = FALSE, take_null = FALSE, g_take = FALSE, g_destroy = FALSE;
        LONGLONG null_addr = 0;
        UINT64 null_pid = 0, pid = 0;
        UINT lflags = 0;
        int g_kind = 0;
        HANDLE g_h = NULL;
        UINT64 g_pa = 0, g_bytes = 0;
        const char *g_why = "";
        HANDLE h = NULL;
        UINT seg = 0;
        LONGLONG addr = 0;
        LONG64 fence = 0;
        UINT64 q = 0, done = 0;
        uint64_t now;
        struct agx_fflip_out o;
        KIRQL old;

        to.QuadPart = -(LONGLONG)(repoll ? 1 : AGX_WDISP_FF_IDLE_MS) * 10000;
        st = KeWaitForMultipleObjects(3, objs, WaitAny, Executive, KernelMode, FALSE, &to, NULL);
        if (st == STATUS_WAIT_2 || d->stop)
            break;
        tick = st == STATUS_WAIT_0 ? TRUE : FALSE;
        now = agx_wdisp_now_us();
        if (tick) {
            InterlockedExchange64(&d->t_vsync_us, (LONG64)now);
            InterlockedIncrement64(&d->n_tick);
        }
        old = agx_wdisp_lock(d);
        if (d->pend_null) {
            take_null = TRUE;
            null_addr = d->pend_null_addr;
            null_pid = d->pend_null_pid;
            d->pend_null = 0;
        }
        if (d->pend_valid) {
            h = d->pend_h;
            seg = d->pend_seg;
            addr = d->pend_addr;
            fence = d->pend_fence;
            pid = d->pend_pid;
            d->pend_valid = 0;
            take = TRUE;
        }
        lflags = d->pend_flags;
        if (d->g_req && !d->g_active) {
            g_take = TRUE;
            g_kind = d->g_kind;
            g_h = d->g_h;
            g_pa = d->g_pa;
            g_bytes = d->g_bytes;
            g_why = d->g_why;
            g_destroy = d->g_destroy;
            d->g_req = 0;
        }
        agx_wdisp_unlock(d, old);
        if (d->sysdisp)
            continue;
        if (take_null) {
            KIRQL sirql;

            /* DISPLAY.md 19 (132): SetVidPnSourceAddress(NULL): no primary is to be scanned. The panel goes to the boot framebuffer, which the copy thread fills black once; the 2A
             * snapshot is dropped (its memory is no longer dxgkrnl's primary). Every one is logged: they are rare and they are the event the 127 photo points at. */
            agx_log(d->log, "agxkmd: display: SetVidPnSourceAddress NULL (addr 0x%llx flags 0x%x pid %llu, MPO3 plane 0 off %lld): panel 0x%x shown 0x%llx slot 0x%x in flight %u; the panel leaves the primary (boot framebuffer, black)\n",
                    (unsigned long long)null_addr, lflags, (unsigned long long)null_pid, (long long)d->n_mpo3_null, (unsigned)d->ff.panel, (unsigned long long)d->ff.shown_addr, (unsigned)d->ff.shown_slot, (unsigned)d->ff.infl);
            agx_fflip_null_pid(&d->ff, null_addr, null_pid, now);
            KeAcquireSpinLock(&d->snap_lock, &sirql);
            d->snap.desc_ok = FALSE;
            d->snap.h = NULL;
            KeReleaseSpinLock(&d->snap_lock, sirql);
            InterlockedExchange(&d->blank_force, 1);
        }
        if (take) {
            struct agx_fflip_frame f;
            enum agx_fflip_route r;

            agx_wdisp_ff_resolve(d, h, seg, addr, fence, &f);
            f.pid = pid;
            r = agx_fflip_frame_in(&d->ff, &f, now);
            /* DISPLAY.md 19 (132): every SetVidPnSourceAddress taken: the first 256 of the start, then every one of an allocation other than the last one logged */
            d->n_svsa_logged++;
            if (d->n_svsa_logged <= 256 || h != d->svsa_last_h) {
                const char *why2 = "";
                uint64_t mb2;

                if (r == AGX_FFLIP_ROUTE_BOOT)
                    (void)agx_fflip_eligible(&f, d->ff.w, d->ff.h, &mb2, &why2);
                agx_log(d->log, "agxkmd: display: SVSA #%lld alloc %p seg %u addr 0x%llx flags 0x%x pa 0x%llx (%u) desc %u %ux%u fmt %u layout %u pitch %u aflags 0x%x size 0x%llx fence %lld pid %llu -> %s%s%s"
                                "; latched %lld null %lld overwritten %lld\n",
                        (long long)d->n_svsa_logged, (void *)h, seg, (unsigned long long)addr, lflags, (unsigned long long)f.pa, (unsigned)f.pa_ok, (unsigned)f.desc_ok, f.desc.width, f.desc.height,
                        f.desc.format, f.desc.layout, f.desc.pitch_bytes, (unsigned)f.desc.flags, (unsigned long long)f.bytes, (long long)fence, (unsigned long long)pid,
                        r == AGX_FFLIP_ROUTE_SLOT ? "SHOW (zero copy)" : "boot framebuffer + 2A", *why2 ? ": " : "", why2, (long long)d->n_latch, (long long)d->n_latch_null,
                        (long long)d->n_latch_over);
                d->svsa_last_h = h;
            }
            if (r == AGX_FFLIP_ROUTE_BOOT && d->ff.live && InterlockedIncrement(&d->logged_route) <= 4) {
                const char *why = "";
                uint64_t mb;

                (void)agx_fflip_eligible(&f, d->ff.w, d->ff.h, &mb, &why);
                agx_log(d->log, "agxkmd: 2B full: flip of %p seg %u addr 0x%llx (%ux%u fmt %u layout %u pitch %u) not scanned as it is: %s; boot framebuffer + 2A copy\n", (void *)h, seg,
                          (unsigned long long)addr, f.desc.width, f.desc.height, f.desc.format, f.desc.layout, f.desc.pitch_bytes, why);
            }
            if (!d->flushed_flip) {
                d->flushed_flip = TRUE;
                agx_log(d->log, "agxkmd: display: first flip taken: alloc %p seg %u addr 0x%llx pa 0x%llx (%u) route %s\n", (void *)h, seg, (unsigned long long)addr, (unsigned long long)f.pa,
                          (unsigned)f.pa_ok, r == AGX_FFLIP_ROUTE_SLOT ? "SHOW (zero copy)" : "boot framebuffer (2A)");
                agx_crumb_pcr_flush("display first flip");
            }
        }
        if (InterlockedExchange(&d->vis_off, 0))
            (void)agx_fflip_to_boot(&d->ff, now); /* the black fill of the copy thread goes to the POST buffer, which the panel then scans */
        if (InterlockedExchange(&d->vis_on, 0) && d->ff.shown_valid && !d->ff.pend && !d->ff.leave && d->ff.shown_frame.h != NULL)
            (void)agx_fflip_frame_in(&d->ff, &d->ff.shown_frame, now); /* the shown primary again (no new flip comes for an unchanged desktop) */
        if (g_take) {
            struct agx_fflip_win w;
            BOOLEAN hit;

            agx_fflip_window(&d->ff, &w);
            hit = agx_fflip_win_hit(&w, g_kind, g_h, (uint64_t)g_pa, (uint64_t)g_bytes) ? TRUE : FALSE;
            if (hit)
                agx_fflip_leave(&d->ff, g_h, (uint64_t)g_pa, (uint64_t)g_bytes, g_why, now); /* by handle first: the panel's slot goes stale */
            if (g_destroy) {
                /* 140c: the allocation is freed right after this answer: no frame of the machine keeps it (the shown frame, the flip in flight, a pending flip of it -> boot flip) */
                agx_fflip_forget(&d->ff, g_h);
                if (InterlockedIncrement(&d->logged_forget) <= 16)
                    agx_log(d->log, "agxkmd: display: DestroyAllocation of %p: the flip machine dropped it (scanned %u, panel 0x%x shown 0x%llx in flight %u pending %u)\n", (void *)g_h,
                            (unsigned)hit, (unsigned)d->ff.panel, (unsigned long long)d->ff.shown_addr, (unsigned)d->ff.infl, (unsigned)d->ff.pend);
            }
            if (hit) {
                agx_log(d->log, "agxkmd: display: scan guard: %s (%s) alloc %p pa 0x%llx +0x%llx touches what the panel scans (panel 0x%x shown 0x%llx slot 0x%x in flight %u pending %u): "
                                "the panel leaves it (boot framebuffer)\n",
                        g_why, g_kind == AGX_FFLIP_GONE ? "memory leaves" : "memory reused", (void *)g_h, (unsigned long long)g_pa, (unsigned long long)g_bytes, (unsigned)d->ff.panel,
                        (unsigned long long)d->ff.shown_addr, (unsigned)d->ff.shown_slot, (unsigned)d->ff.infl, (unsigned)d->ff.pend);
                InterlockedIncrement64(&d->n_guard_hit);
                d->g_active = TRUE;
                d->g_t0_us = now;
            } else {
                agx_wdisp_publish(d); /* the destroyer frees the memory once released: GET_SCANOUT must not name it */
                (void)KeSetEvent(&d->guard_ev, IO_NO_INCREMENT, FALSE); /* scanned nothing of it (any more) */
            }
        }
        if (d->ops.render_fence)
            d->ops.render_fence(d->ops.ctx, &q, &done);
        {
            const uint64_t late0 = d->ff.n_fence_late;

            agx_fflip_run(&d->ff, now, d->cfg2b.fence ? done : ~0ull, &o);
            if (d->ff.n_fence_late != late0 && ++d->logged_late <= 4)
                agx_log(d->log, "agxkmd: 2B full: flip of 0x%llx posted at the fence cap (%u ms): render requests queued %llu, released %llu, frame fence %llu (a release that is never counted holds "
                                "every flip this long)\n", (unsigned long long)d->ff.inf.addr, (unsigned)(AGX_FFLIP_FENCE_MAX_US / 1000u), (unsigned long long)q, (unsigned long long)done,
                        (unsigned long long)d->ff.inf.fence);
        }
        if (d->g_active && agx_fflip_left(&d->ff)) {
            d->g_active = FALSE;
            agx_log(d->log, "agxkmd: display: scan guard: the panel left in %llu us (panel 0x%x, stale unmaps %llu)\n", (unsigned long long)(now - d->g_t0_us), (unsigned)d->ff.panel,
                    (unsigned long long)d->ff.n_stale_unmaps);
            agx_wdisp_publish(d);
            (void)KeSetEvent(&d->guard_ev, IO_NO_INCREMENT, FALSE);
        }
        agx_wdisp_publish(d);
        repoll = o.repoll ? TRUE : FALSE;
        if (o.mapped && InterlockedIncrement(&d->logged_map) <= 16)
            agx_log(d->log, "agxkmd: 2B full: MAP slot %u pa 0x%llx bytes 0x%llx -> %lld (%s)\n", (unsigned)o.map_slot, (unsigned long long)d->ff.pf.pa, (unsigned long long)d->ff.pf_map,
                      (long long)o.map_x0, agx_dflip_err_name(o.map_x0));
        if (o.went_off) {
            agx_log(d->log, "agxkmd: display: 2B full off: %s (x0 %lld %s, err 0x%x): flips go to the boot framebuffer (2A copies); boot framebuffer %s\n", d->ff.off_why,
                    (long long)d->ff.off_x0, agx_dflip_err_name(d->ff.off_x0), (unsigned)d->ff.off_err, d->ff.boot_ok ? "on the panel" : "NOT confirmed (retrying; if it stays, the panel is frozen on a primary: reboot)");
            agx_crumb_pcr_flush("display 2B full off");
        }
        if (o.copy)
            agx_wdisp_ff_snap(d, &o.copy_frame);
        if (tick) {
            if (o.report_valid) {
                d->shown_addr = o.report_addr;
                d->shown_pid = o.report_pid;
            }
            if (d->vsync_on) {
                BOOLEAN ret = FALSE;

                if (NT_SUCCESS(d->dxgk->DxgkCbSynchronizeExecution(d->dxgk->DeviceHandle, agx_wdisp_vsync_thunk, d, 0, &ret)))
                    InterlockedIncrement64(&d->n_vsync);
            }
            agx_fflip_reported(&d->ff, now); /* reported, or vsync interrupts are off and dxgkrnl waits for none */
            agx_wdisp_ff_health(d, now);
        }
    }
    InterlockedExchange(&d->guard_on, 0);
    (void)KeSetEvent(&d->guard_ev, IO_NO_INCREMENT, FALSE); /* a requester never waits on a thread that is gone */
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* StartDevice: PROBE, gate, the grid timer. FALSE = 2A for this start (logged). PASSIVE, before the threads. */
static BOOLEAN agx_wdisp_ff_start(AGX_WDISP *d)
{
    const struct agx_fflip_ops fo = {d, agx_wdisp_ff_call, agx_wdisp_ff_before_show};
    const char *why = "";
    LARGE_INTEGER f;
    uint64_t now100;

    if (d->ops.seg_pa == NULL || d->ops.pa_va == NULL) {
        agx_log(d->log, "agxkmd: display: DisplayMode 3: the adapter gives no segment PA: 2A copies\n");
        return FALSE;
    }
    if (agx_fflip_init(&d->ff, &fo, d->mode.width, d->mode.height, d->cfg2b.hz, 1, d->cfg2b.fence ? 1 : 0, d->cfg2b.clean ? 1 : 0, &why) != AGX_OK) {
        agx_log(d->log, "agxkmd: display: DisplayMode 3: no flip service (%s): 2A copies into the boot framebuffer (DisplayMode 1 behaviour)\n", why);
        return FALSE;
    }
    KeInitializeEvent(&d->tick_ev, SynchronizationEvent, FALSE);
    KeInitializeEvent(&d->wake_ev, SynchronizationEvent, FALSE);
    KeInitializeEvent(&d->guard_ev, NotificationEvent, FALSE);
    ExInitializeFastMutex(&d->guard_mx);
    KeInitializeDpc(&d->wake_dpc, agx_wdisp_ff_wake_dpc, d);
    d->timer_res = ExSetTimerResolution(10000, TRUE); /* the 1 ms re-polls are not rounded to 15.6 ms; released at stop */
    d->tmr = ExAllocateTimer(agx_wdisp_ff_tick, d, EX_TIMER_HIGH_RESOLUTION);
    if (d->tmr == NULL) {
        (void)ExSetTimerResolution(0, FALSE);
        d->timer_res = 0;
        (void)agx_fflip_to_boot(&d->ff, 0);
        d->ff.live = 0;
        agx_log(d->log, "agxkmd: display: DisplayMode 3: no high-resolution timer: 2A copies\n");
        return FALSE;
    }
    (void)KeQueryPerformanceCounter(&f);
    d->qpf = f.QuadPart;
    d->t0_qpc = agx_wdisp_qpc();
    now100 = agx_dflip_ticks_100ns((uint64_t)(agx_wdisp_qpc() - d->t0_qpc), (uint64_t)d->qpf);
    d->tick_anchor = now100 + agx_dflip_period_100ns(d->ff.hz);
    d->tick_k = 0;
    d->tick_stop = 0;
    agx_log(d->log, "agxkmd: display: DisplayMode 3 (084): 2B on the full path: PROBE caps 0x%x slots %u refresh %u Hz, gate %u us %s, fence %s (DisplayFullFence %u), clean %s "
                    "(DisplayFullClean %u), vsync grid one-shot at %u Hz, timer resolution %lu00 ns; linear BGRA8 primaries are shown as they are (zero copy), others go to the boot framebuffer (2A)\n",
            d->ff.caps, d->ff.nslots, d->ff.hz, d->ff.gate_us, d->ff.gone ? "(gone: the DCP's queue decides)" : d->ff.el2_latch ? "(EL2 latch from the commit)" : "(the KMD waits)",
            d->cfg2b.fence ? "on" : "off", d->cfg2b.fence, d->cfg2b.clean ? "every SHOW" : "at MAP", d->cfg2b.clean, d->ff.hz, (unsigned long)(d->timer_res / 100u));
    return TRUE;
}

/* stop: the thread and the timer have ended. The panel back on the boot framebuffer (polled up to 100 ms), then every slot unmapped; a slot the monitor keeps pins segment 1. */
static void agx_wdisp_ff_stop(AGX_WDISP *d)
{
    uint32_t kept;
    int i;

    if (d->tmr) {
        InterlockedExchange(&d->tick_stop, 1);
        (void)ExDeleteTimer(d->tmr, TRUE, TRUE, NULL);
        d->tmr = NULL;
    }
    if (d->timer_res) {
        (void)ExSetTimerResolution(0, FALSE);
        d->timer_res = 0;
    }
    if (d->ff.nslots == 0)
        return;
    for (i = 0; i < 100; i++) {
        LARGE_INTEGER ms;
        int64_t x0 = d->ff.live ? agx_fflip_to_boot(&d->ff, agx_wdisp_now_us()) : 0;

        (void)agx_fflip_poll(&d->ff);
        if (d->ff.panel == AGX_DFLIP_SLOT_BOOT && (!d->ff.infl || agx_dflip_seq_ge(d->ff.seq_done, d->ff.infl_seq)))
            break;
        if (x0 != 0 && x0 != AGX_DFLIP_E_BUSY)
            break;
        ms.QuadPart = -10000;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &ms);
    }
    kept = agx_fflip_unmap_all(&d->ff);
    if (kept)
        d->seg_keep = TRUE;
    agx_log(d->log, "agxkmd: display: 2B full stop: panel 0x%x, frames %llu flips %llu done %llu boot %llu 2A %llu maps %llu unmaps %llu evict %llu refused %llu; %u slot(s) still mapped%s\n",
            (unsigned)d->ff.panel, (unsigned long long)d->ff.n_frames, (unsigned long long)d->ff.n_flips, (unsigned long long)d->ff.n_done, (unsigned long long)d->ff.n_boot,
            (unsigned long long)d->ff.n_copy, (unsigned long long)d->ff.n_maps, (unsigned long long)d->ff.n_unmaps, (unsigned long long)d->ff.n_evict,
            (unsigned long long)d->ff.n_map_refused, kept, kept ? ": segment 1 is kept (never freed while the display coprocessor may read it)" : "");
    d->ff.live = 0;
    d->ff.nslots = 0;
}

/* ---- start / stop ------------------------------------------------------------------------------------------------------------------------------------------------------------------- */

static void agx_wdisp_unmap(AGX_WDISP *d)
{
    if (d->fb != NULL)
        MmUnmapIoSpace(d->fb, d->fb_len);
    d->fb = NULL;
    d->fb_len = 0;
    if (d->staging != NULL)
        ExFreePoolWithTag(d->staging, AGX_WDISP_TAG);
    d->staging = NULL;
    d->staging_len = 0;
}

static void agx_wdisp_join(PKTHREAD *t)
{
    if (*t != NULL) {
        (void)KeWaitForSingleObject(*t, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(*t);
        *t = NULL;
    }
}

static NTSTATUS agx_wdisp_spawn(AGX_WDISP *d, PKSTART_ROUTINE fn, PKTHREAD *out)
{
    HANDLE th = NULL;
    NTSTATUS st = PsCreateSystemThread(&th, THREAD_ALL_ACCESS, NULL, NULL, NULL, fn, d);

    *out = NULL;
    if (NT_SUCCESS(st))
        st = ObReferenceObjectByHandle(th, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)out, NULL);
    if (th != NULL)
        (void)ZwClose(th);
    if (!NT_SUCCESS(st))
        *out = NULL;
    return st;
}

void agx_wdisp_stop(AGX_WDISP *d, const char *via)
{
    BOOLEAN was = d->on || d->fb != NULL;

    d->on = FALSE; /* first: the DDIs answer render-only from here, nothing new is latched */
    if (d->ext)
        agx_wext_stop(d); /* W3 B4: the external displays first: SHOW home, UNMAP, threads */
    if (d->mode3 && InterlockedExchange(&d->guard_on, 0))
        (void)KeSetEvent(&d->guard_ev, IO_NO_INCREMENT, FALSE); /* DISPLAY.md 19: a waiting guard returns; ff_stop below puts the boot framebuffer on the panel anyway */
    if (d->thread != NULL || d->copy_thread != NULL) {
        InterlockedExchange(&d->stop, 1);
        (void)KeCancelTimer(&d->timer);
        (void)KeSetEvent(&d->stop_ev, IO_NO_INCREMENT, FALSE);
        agx_wdisp_join(&d->thread);
        agx_wdisp_join(&d->copy_thread); /* the only writer of the buffer: it has ended before the unmap */
    }
    if (d->mode3)
        agx_wdisp_ff_stop(d); /* 084: the panel back on the boot framebuffer and every primary unmapped before segment 1 can go */
    if (was)
        agx_log(d->log, "agxkmd: display: stopped (%s): latched %lld, ticks %lld, vsyncs %lld, copies %lld, dropped %lld, skipped %lld, presents %lld; copy rate %u Hz (asked %u), slow copies %u, "
                        "longest %llu us; the panel keeps the last frame\n", via, (long long)d->n_latch, (long long)d->n_tick, (long long)d->n_vsync, (long long)d->n_copy, (long long)d->n_drop,
                (long long)d->n_skip, (long long)d->n_present, d->pace.hz, d->pace.asked_hz, d->pace.slow, (unsigned long long)d->pace.max_us);
    agx_wdisp_unmap(d);
    d->vsync_on = 0;
    d->visible = 0;
}

NTSTATUS agx_wdisp_start(AGX_WDISP *d, const DXGKRNL_INTERFACE *dxgk, agx_os *log, const struct agx_wdisp_ops *ops, unsigned copy_hz, unsigned test_pattern, unsigned fb_clean,
                         const struct agx_wdisp_2b *cfg2b)
{
    BOOLEAN ff = FALSE;
    DXGK_DISPLAY_INFORMATION di;
    struct agx_fb_mode m;
    uint64_t len;
    NTSTATUS st;
    LARGE_INTEGER due;
    PHYSICAL_ADDRESS pa;

    RtlZeroMemory(d, sizeof *d);
    d->log = log;
    {
        UNICODE_STRING nm;

        RtlInitUnicodeString(&nm, L"KiBugCheckData"); /* an ntoskrnl export (data) */
        d->bugdata = (ULONG_PTR *)MmGetSystemRoutineAddress(&nm);
    }
    d->dxgk = dxgk;
    d->ops = *ops;
    d->test_pattern = test_pattern <= 2 ? test_pattern : 0;
    d->fb_clean = fb_clean == 1 ? TRUE : FALSE;
    KeInitializeEvent(&d->stop_ev, NotificationEvent, FALSE);
    KeInitializeTimerEx(&d->timer, SynchronizationTimer);
    KeInitializeSpinLock(&d->snap_lock);
    RtlZeroMemory(&di, sizeof di);
    if (agx_wdisp_acquire2_offered(dxgk)) {
        DXGK_DISPLAY_OWNERSHIP_FLAGS fl;

        fl.Value = 0;
        st = dxgk->DxgkCbAcquirePostDisplayOwnership2(dxgk->DeviceHandle, &di, &fl);
        agx_log(log, "agxkmd: display: acquire2 st 0x%08lx FrameBufferState %u\n", (unsigned long)st, (unsigned)fl.FrameBufferState);
    } else if (dxgk->Size >= RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DxgkCbAcquirePostDisplayOwnership) && dxgk->DxgkCbAcquirePostDisplayOwnership != NULL) {
        st = dxgk->DxgkCbAcquirePostDisplayOwnership(dxgk->DeviceHandle, &di);
        agx_log(log, "agxkmd: display: acquire st 0x%08lx (acquire2 not offered: interface size %lu version 0x%lx)\n", (unsigned long)st, (unsigned long)dxgk->Size, (unsigned long)dxgk->Version);
    } else {
        agx_log(log, "agxkmd: display: no POST acquire callback (interface size %lu): render-only\n", (unsigned long)dxgk->Size);
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(st) || di.Width == 0) {
        /* dxgkrnl DpiAcquirePostDisplayOwnership: Width 0 = this FDO is not the POST device (GraphicsDrivers\DisableAutoAcpiPostDeivce set, or another adapter won): Basic Display keeps the panel */
        agx_log(log, "agxkmd: display: not the POST device (st 0x%08lx, width %lu): render-only, Basic Display keeps the panel\n", (unsigned long)st, (unsigned long)di.Width);
        return STATUS_SUCCESS;
    }
    m.width = di.Width;
    m.height = di.Height;
    m.pitch = di.Pitch;
    m.fmt = (uint32_t)di.ColorFormat;
    m.pa = (uint64_t)di.PhysicAddress.QuadPart;
    len = (uint64_t)m.pitch * m.height;
    if (!agx_fb_mode_ok(&m) || !agx_fb_pa_allowed(&m, m.pa, len)) {
        agx_log(log, "agxkmd: display: POST %lux%lu pitch %lu fmt %lu pa 0x%llx refused (not the POST geometry / address rule): start fails, Basic Display fallback\n", (unsigned long)m.width,
                (unsigned long)m.height, (unsigned long)m.pitch, (unsigned long)m.fmt, (unsigned long long)m.pa);
        return STATUS_GRAPHICS_INVALID_DISPLAY_ADAPTER;
    }
    d->mode = m;
    if (cfg2b != NULL) {
        /* 084: DisplayMode 3. The flip service first: its refresh (120 with the pinned panel of the 079 image) is the mode's */
        d->mode3 = TRUE;
        d->cfg2b = *cfg2b;
        ff = agx_wdisp_ff_start(d);
    }
    if (agx_disp_timing(&d->tim, m.width, m.height, ff ? d->ff.hz : AGX_DISP_HZ) != AGX_OK) {
        if (d->mode3)
            agx_wdisp_ff_stop(d);
        return STATUS_GRAPHICS_INVALID_DISPLAY_ADAPTER;
    }
    agx_disp_pace_init(&d->pace, copy_hz, d->tim.hz);
    d->edid_ok = agx_edid_build(d->edid, m.width, m.height, AGX_DISP_PPI_MILLI) ? TRUE : FALSE;
    pa.QuadPart = (LONGLONG)m.pa;
    d->fb = (UCHAR *)MmMapIoSpaceEx(pa, (SIZE_T)len, PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (d->fb == NULL) {
        agx_log(log, "agxkmd: display: MmMapIoSpaceEx(0x%llx, 0x%llx) failed: start fails, Basic Display fallback\n", (unsigned long long)m.pa, (unsigned long long)len);
        if (d->mode3)
            agx_wdisp_ff_stop(d);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    d->fb_len = (SIZE_T)len;
    d->post = di;
    d->mode = m;
    d->staging_len = (SIZE_T)m.width * m.height * 4u;
    d->staging = (UCHAR *)ExAllocatePool2(POOL_FLAG_PAGED, d->staging_len, AGX_WDISP_TAG);
    if (d->staging == NULL) {
        d->staging_len = 0;
        agx_log(log, "agxkmd: display: no staging buffer (%llu bytes): compressed primaries are not shown, linear ones are\n", (unsigned long long)((uint64_t)m.width * m.height * 4u));
    }
    d->visible = 0; /* dxgkrnl turns the source on with SetVidPnSourceVisibility after the commit */
    if (d->test_pattern != 0)
        agx_wdisp_paint_pattern(d); /* 055: before the threads, so the copy thread sees pattern_held from its first wake-up */
    st = agx_wdisp_spawn(d, ff ? agx_wdisp_ff_thread : agx_wdisp_thread, &d->thread); /* 084: the flip thread replaces the 16 ms vsync thread */
    if (NT_SUCCESS(st))
        st = agx_wdisp_spawn(d, agx_wdisp_copy_thread, &d->copy_thread);
    if (!NT_SUCCESS(st)) {
        InterlockedExchange(&d->stop, 1);
        (void)KeSetEvent(&d->stop_ev, IO_NO_INCREMENT, FALSE);
        agx_wdisp_join(&d->thread);
        agx_wdisp_join(&d->copy_thread);
        if (d->mode3)
            agx_wdisp_ff_stop(d);
        agx_wdisp_unmap(d);
        agx_log(log, "agxkmd: display: vsync / copy thread not started 0x%08lx: start fails, Basic Display fallback\n", (unsigned long)st);
        return st;
    }
    if (ff) {
        InterlockedExchange(&d->guard_on, 1); /* DISPLAY.md 19: the flip thread answers scan guards from now on */
        d->t_start_us = agx_wdisp_now_us();
        (void)ExSetTimer(d->tmr, -(LONGLONG)agx_dflip_period_100ns(d->ff.hz), 0, NULL); /* 084: one-shot, re-armed on the grid by agx_wdisp_ff_tick */
    } else {
        due.QuadPart = -(LONGLONG)d->tim.period_us * 10;
        (void)KeSetTimerEx(&d->timer, due, (LONG)(d->tim.period_us / 1000u), NULL); /* ms period: 16 (the system clock resolution rounds it, about 15.6 ms) */
    }
    InterlockedExchange64(&d->t_vsync_us, (LONG64)agx_wdisp_now_us());
    d->on = TRUE;
    if (ff && cfg2b->ext)
        d->ext = agx_wext_start(d, cfg2b->ext_copy, cfg2b->ext_hz_max); /* W3 B4: DisplayExt 1 */
    agx_log(log, "agxkmd: display: ON: POST %lux%lu pitch %lu fmt %lu pa 0x%llx mapped, %lu Hz simulated vsync (timer %lu ms), copies at most %u Hz (DisplayCopyHz %u), EDID %s, staging %s; "
                 "one source, one integrated child\n",
            (unsigned long)m.width, (unsigned long)m.height, (unsigned long)m.pitch, (unsigned long)m.fmt, (unsigned long long)m.pa, (unsigned long)d->tim.hz,
            (unsigned long)(d->tim.period_us / 1000u), d->pace.hz, copy_hz, d->edid_ok ? "345x223 mm" : "none", d->staging ? "ok" : "none");
    return STATUS_SUCCESS;
}

/* ---- children ----------------------------------------------------------------------------------------------------------------------------------------------------------------------- */

NTSTATUS agx_wdisp_query_child_relations(AGX_WDISP *d, PDXGK_CHILD_DESCRIPTOR c, ULONG size)
{
    if (!d->on)
        return STATUS_SUCCESS; /* render-only: zero children */
    if (c == NULL || size < sizeof(*c))
        return STATUS_BUFFER_TOO_SMALL;
    c->ChildDeviceType = TypeVideoOutput;
    c->ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_INTERNAL; /* the built-in panel */
    c->ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
    c->ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
    c->ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected;
    c->AcpiUid = 0;
    c->ChildUid = AGX_WDISP_TARGET;
    if (d->ext)
        return agx_wext_query_child_relations(d, c, size); /* W3 B4: children 1..4 */
    return STATUS_SUCCESS;
}

NTSTATUS agx_wdisp_query_child_status(AGX_WDISP *d, PDXGK_CHILD_STATUS s)
{
    if (!d->on)
        return STATUS_NOT_IMPLEMENTED;
    if (d->ext && s != NULL && s->ChildUid != AGX_WDISP_TARGET)
        return agx_wext_query_child_status(d, s); /* W3 B4 */
    if (s == NULL || s->ChildUid != AGX_WDISP_TARGET)
        return STATUS_INVALID_PARAMETER;
    switch (s->Type) {
    case StatusConnection:
        s->HotPlug.Connected = TRUE;
        return STATUS_SUCCESS;
    case StatusRotation:
        s->Rotation.Angle = 0;
        return STATUS_SUCCESS;
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

/* the EDID of the GOP handle (core/agx_disp.c): one 128-byte block, no extension */
NTSTATUS agx_wdisp_query_device_descriptor(AGX_WDISP *d, ULONG child, PDXGK_DEVICE_DESCRIPTOR desc)
{
    ULONG n;

    if (!d->on)
        return STATUS_NOT_IMPLEMENTED;
    if (d->ext && child != AGX_WDISP_TARGET)
        return agx_wext_query_device_descriptor(d, child, desc); /* W3 B4 */
    if (desc == NULL || child != AGX_WDISP_TARGET)
        return STATUS_INVALID_PARAMETER;
    if (!d->edid_ok)
        return STATUS_MONITOR_NO_DESCRIPTOR;
    if (desc->DescriptorOffset >= AGX_EDID_BYTES)
        return STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
    n = AGX_EDID_BYTES - desc->DescriptorOffset;
    if (n > desc->DescriptorLength)
        n = desc->DescriptorLength;
    if (desc->DescriptorBuffer == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlCopyMemory(desc->DescriptorBuffer, d->edid + desc->DescriptorOffset, n);
    return STATUS_SUCCESS;
}

void agx_wdisp_drivercaps(const AGX_WDISP *d, DXGK_DRIVERCAPS *c)
{
    if (!d->on)
        return;
    c->MaxQueuedFlipOnVSync = 1;  /* one latched flip: the thread takes it at the next tick */
    c->FlipCaps.FlipOnVSyncMmIo = 1; /* SetVidPnSourceAddress latches, the vsync of the frame that took it reports the address */
    c->SupportNonVGA = 1;
    c->HybridDiscrete = 0;        /* this adapter has the output */
    c->MaxPointerWidth = 0;       /* no hardware cursor: dxgkrnl draws the software cursor */
    c->MaxPointerHeight = 0;
    /* PRIMARYLOSS.md: d3d12core CDevice::CreateTestResourceAndHeap_Worker (0x18008ec74..0x18008ed44) strips D3D12_HEAP_FLAG_ALLOW_DISPLAY from a heap that is not cross-adapter unless
     * KMTQAITYPE_ADAPTERTYPE.DisplaySupported and KMTQAITYPE_DIRECTFLIP_SUPPORT.Supported (CDevice+0x105c, set in LLOCompleteLayerConstruction 0x18002b050..0x18002b0b8).  dxgkrnl answers
     * that query from this cap (DXGADAPTER+0xbab, cleared when VidMmUseDirectFlip says no).  Without it DWM's fullscreen primaries reach the UMD without D3D12DDI_HEAP_FLAG_PRIMARY (134).
     * DisplayMode 3 only: the 2B flip thread shows any linear BGRA8 primary zero copy. */
    if (d->mode3 && d->cfg2b.direct_flip)
        c->SupportDirectFlip = 1;
    agx_log(d->log, "agxkmd: display: DRIVERCAPS SupportDirectFlip %u (DisplayMode 3 %u, DisplayDirectFlip %u: d3d12core keeps ALLOW_DISPLAY only with it, PRIMARYLOSS.md)\n", (unsigned)c->SupportDirectFlip,
            (unsigned)d->mode3, (unsigned)d->cfg2b.direct_flip);   /* dxgkrnl asks DRIVERCAPS a few times per start */
}

NTSTATUS agx_wdisp_control_interrupt(AGX_WDISP *d, DXGK_INTERRUPT_TYPE type, BOOLEAN enable)
{
    if (type == DXGK_INTERRUPT_CRTC_VSYNC || type == DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2) { /* MPO3.md: the same simulated vsync, whichever form it is reported in */
        if (!d->on)
            return STATUS_NOT_SUPPORTED;
        InterlockedExchange(&d->vsync_on, enable ? 1 : 0);
    }
    return STATUS_SUCCESS;
}

/* ---- standard allocations: dxgkrnl's shared primary, shadow and staging surfaces, as linear B G R X targets of segment 1 -------------------------------------------------------------- */

static uint32_t agx_wdisp_fmt(D3DDDIFORMAT f)
{
    switch (f) {
    case D3DDDIFMT_A8R8G8B8: return AGX_FMT_BGRA8_UNORM;
    case D3DDDIFMT_X8R8G8B8: return AGX_FMT_BGRX8_UNORM;
    case D3DDDIFMT_A8B8G8R8: return AGX_FMT_RGBA8_UNORM;
    default: return 0;
    }
}

NTSTATUS agx_wdisp_standard_alloc(AGX_WDISP *d, DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *a)
{
    agx_alloc_priv p;
    UINT w, h, flags = AGX_ALLOC_FLAG_CPU_VISIBLE;
    uint32_t fmt;

    if (!d->on)
        return STATUS_NOT_IMPLEMENTED; /* render-only: the old answer */
    switch (a->StandardAllocationType) {
    case D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE:
        w = a->pCreateSharedPrimarySurfaceData->Width;
        h = a->pCreateSharedPrimarySurfaceData->Height;
        fmt = agx_wdisp_fmt(a->pCreateSharedPrimarySurfaceData->Format);
        flags |= AGX_ALLOC_FLAG_PRIMARY;
        break;
    case D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE:
        w = a->pCreateShadowSurfaceData->Width;
        h = a->pCreateShadowSurfaceData->Height;
        fmt = agx_wdisp_fmt(a->pCreateShadowSurfaceData->Format);
        flags |= AGX_ALLOC_FLAG_PRIMARY; /* GDI's copy of the primary: dxgkrnl may flip to it too */
        a->pCreateShadowSurfaceData->Pitch = w * 4u;
        break;
    case D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE:
        w = a->pCreateStagingSurfaceData->Width;
        h = a->pCreateStagingSurfaceData->Height;
        fmt = AGX_FMT_BGRX8_UNORM;
        a->pCreateStagingSurfaceData->Pitch = w * 4u;
        break;
    default:
        return STATUS_NOT_SUPPORTED;
    }
    if (fmt == 0 || w == 0 || h == 0 || w > AGX_SUBMIT_MAX_DIM || h > AGX_SUBMIT_MAX_DIM)
        return STATUS_INVALID_PARAMETER;
    a->ResourcePrivateDriverDataSize = 0;
    a->AllocationPrivateDriverDataSize = sizeof p;
    if (a->pAllocationPrivateDriverData == NULL)
        return STATUS_SUCCESS; /* the size query */
    RtlZeroMemory(&p, sizeof p);
    p.size_bytes = ((uint64_t)w * 4u * h + 0xFFFFu) & ~(uint64_t)0xFFFFu;
    p.magic = AGX_ALLOC_MAGIC;
    p.version = AGX_PRIV_VERSION;
    p.kind = AGX_ALLOC_KIND_TARGET;
    p.flags = flags;
    p.layout = AGX_LAYOUT_LINEAR;
    p.width = w;
    p.height = h;
    p.pitch_bytes = w * 4u;
    p.format = fmt;
    RtlCopyMemory(a->pAllocationPrivateDriverData, &p, sizeof p);
    agx_log(d->log, "agxkmd: display: standard allocation type %d %ux%u fmt %u (flags 0x%x)\n", (int)a->StandardAllocationType, w, h, fmt, flags);
    return STATUS_SUCCESS;
}

/* GDI / kernel present (shadow or staging -> primary): CPU blit of the destination sub-rectangles from the same position of the source; both surfaces linear 32 bpp in segment 1.
 * 140b: a Flip (FlipOnVSyncMmIo) is a supported path: no DMA work (dxgkrnl passes no DMA buffer for an MMIO flip and its scheduler calls SetVidPnSourceAddress itself), the source checked.
 * The list is read through agx_disp_present_entry with the layout of the context (gpuva: DXGK_PRESENTALLOCATIONINFO, else DXGK_ALLOCATIONLIST): 140's 0x3B was the legacy stride on a
 * GPU-VA context's list, which made entry 2's "handle" the source's PhysicalAddress ~0 and open_desc read through it. */
C_ASSERT(sizeof(DXGK_ALLOCATIONLIST) == AGX_PRESENT_LIST_STRIDE && FIELD_OFFSET(DXGK_ALLOCATIONLIST, PhysicalAddress) == 0x10);
C_ASSERT(sizeof(DXGK_PRESENTALLOCATIONINFO) == AGX_PRESENT_INFO_STRIDE && FIELD_OFFSET(DXGK_PRESENTALLOCATIONINFO, AllocationVirtualAddress) == 8 &&
         FIELD_OFFSET(DXGK_PRESENTALLOCATIONINFO, PhysicalAddress) == 0x10 && FIELD_OFFSET(DXGK_PRESENTALLOCATIONINFO, SegmentId) == 0x18);
C_ASSERT(DXGK_PRESENT_SOURCE_INDEX == AGX_PRESENT_INDEX_SOURCE && DXGK_PRESENT_DESTINATION_INDEX == AGX_PRESENT_INDEX_DEST);

struct agx_wdisp_pres {
    struct agx_disp_present_ent s, t;  /* source, destination entries */
    struct agx_m2_alloc sd, dd;
    UINT64 sb, db;
    _Bool sok, dok;
};

static void agx_wdisp_pres_read(const DXGKARG_PRESENT *p, _Bool gpuva, _Bool (*open_desc)(HANDLE h, struct agx_m2_alloc *desc, UINT64 *bytes), struct agx_wdisp_pres *r)
{
    RtlZeroMemory(r, sizeof *r);
    agx_disp_present_entry(p->pAllocationList, gpuva, AGX_PRESENT_INDEX_SOURCE, &r->s);
    agx_disp_present_entry(p->pAllocationList, gpuva, AGX_PRESENT_INDEX_DEST, &r->t);
    if (!p->Flags.Flip && (!r->s.pa_known || !r->t.pa_known))
        return; /* BSOD176: a blt with no physical address in the list (every Blt of a GPU-VA context, WDDM 2.0 lists) is skipped by agx_disp_present_plan anyway: its handles are never read */
    r->sok = r->s.hdev != NULL && open_desc((HANDLE)r->s.hdev, &r->sd, &r->sb);
    r->dok = r->t.hdev != NULL && open_desc((HANDLE)r->t.hdev, &r->dd, &r->db);
}

/* DISPLAY.md 19 (132): one line per Present for the first 128 of the start, every failure up to 512, then one in 256; source and destination as the allocation list gives them */
static void agx_wdisp_present_log(AGX_WDISP *d, const DXGKARG_PRESENT *p, unsigned ctx_kind, _Bool gpuva, const struct agx_wdisp_pres *r, const char *why)
{
    static volatile LONG fails, flips;
    LONG64 n = d->n_present;

    if (!(n <= 128 || (why != NULL && InterlockedIncrement(&fails) <= 512) || (p->Flags.Flip && InterlockedIncrement(&flips) <= 16) || (n % 256) == 0))
        return;
    InterlockedIncrement64(&d->n_present_log);
    agx_log(d->log, "agxkmd: display: Present #%lld ctx kind %u%s flags 0x%x src %p seg %u addr 0x%llx va 0x%llx (%u: %ux%u fmt %u layout %u pitch %u aflags 0x%x size 0x%llx) -> dst %p seg %u "
                    "addr 0x%llx (%u: %ux%u fmt %u layout %u pitch %u aflags 0x%x) rect %ld,%ld-%ld,%ld subrects %u dma %p: %s%s\n",
            (long long)n, ctx_kind, gpuva ? " (GPU VA list)" : "", (unsigned)p->Flags.Value, r->s.hdev, r->s.seg, (unsigned long long)r->s.pa, (unsigned long long)r->s.va, (unsigned)r->sok,
            r->sd.width, r->sd.height, r->sd.format, r->sd.layout, r->sd.pitch_bytes, (unsigned)r->sd.flags, (unsigned long long)r->sb, r->t.hdev, r->t.seg, (unsigned long long)r->t.pa,
            (unsigned)r->dok, r->dd.width, r->dd.height, r->dd.format, r->dd.layout, r->dd.pitch_bytes, (unsigned)r->dd.flags, (long)p->DstRect.left, (long)p->DstRect.top,
            (long)p->DstRect.right, (long)p->DstRect.bottom, (unsigned)p->SubRectCnt, p->pDmaBuffer, why ? "not executed: " : p->Flags.Flip ? "flip (no DMA work, SVSA by the scheduler)" : "done",
            why ? why : "");
}

/* KBLT: the blt of a COMPRESSED source (layout AGX_LAYOUT_COMPRESSED: data plane + tag plane, parameters = the description's width / height / format) into a linear destination, same rules as the
 * linear blt (SrcRect == DstRect, sub-rects, no stretch). DxgkDdiPresent runs at PASSIVE_LEVEL (dispmprt.h: "IRQL: PASSIVE_LEVEL"), so the paged / non-paged pool and KeInvalidateRangeAllCaches are
 * valid. The decode is one 16-row band at a time into a scratch of sw * 64 bytes (NonPagedPoolNx, one allocation per present, at most AGX_DISP_BLT_BAND_MAX): no surface-sized temporary.
 * Returns AGX_OK with *why NULL when the copy was made, else *why says why nothing (or not all) was written. */
static agx_status agx_wdisp_present_compressed(AGX_WDISP *d, const DXGKARG_PRESENT *p, const struct agx_wdisp_pres *r, const char **why)
{
    struct agx_disp_blt b;
    struct agx_fbc_stats st;
    const struct agx_fb_rect *rs;
    const UCHAR *sp;
    UCHAR *dp, *band;
    UINT nr, y0, y1;
    agx_status ast;
    const char *pw = NULL;

    if (p->SrcRect.left != p->DstRect.left || p->SrcRect.top != p->DstRect.top || p->SrcRect.right != p->DstRect.right || p->SrcRect.bottom != p->DstRect.bottom) {
        *why = "stretch / move blt";
        return AGX_EINVAL;
    }
    if (agx_disp_blt_plan(&b, &r->sd, &r->dd, r->sb, &pw) != AGX_OK) {
        *why = pw;
        return AGX_EINVAL;
    }
    sp = (const UCHAR *)d->ops.seg_ptr(d->ops.ctx, r->s.seg, r->s.pa, b.span);
    dp = (UCHAR *)d->ops.seg_ptr(d->ops.ctx, r->t.seg, r->t.pa, (UINT64)r->dd.pitch_bytes * r->dd.height);
    if (sp == NULL || dp == NULL) {
        *why = "not resident in segment 1";
        return AGX_EINVAL;
    }
    rs = (p->SubRectCnt != 0 && p->pDstSubRects != NULL) ? (const struct agx_fb_rect *)p->pDstSubRects : (const struct agx_fb_rect *)&p->DstRect;
    nr = (p->SubRectCnt != 0 && p->pDstSubRects != NULL) ? p->SubRectCnt : 1;
    if (!agx_fb_rects_ok(rs, nr, b.cw, b.ch) || r->dd.pitch_bytes < b.cw * 4u) {
        *why = "rectangle outside the surfaces";
        return AGX_EINVAL;
    }
    y0 = b.ch;
    y1 = 0;
    for (UINT i = 0; i < nr; i++) {
        if ((UINT)rs[i].top < y0)
            y0 = (UINT)rs[i].top;
        if ((UINT)rs[i].bottom > y1)
            y1 = (UINT)rs[i].bottom;
    }
    band = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, (SIZE_T)b.band_bytes, AGX_WDISP_TAG);
    if (band == NULL) {
        *why = "no memory for the decode band";
        return AGX_ENOMEM;
    }
    /* the maintenance of the linear blt: the source is invalidated before the read (the GPU wrote it through DRAM; the tag plane and the rows of the tile rows touched lie anywhere in the surface, so
     * the whole compressed span), the destination rows cleaned after */
    KeInvalidateRangeAllCaches((PVOID)sp, (ULONG)b.span);
    if (d->dst_inval_first && y1 > y0) /* NP-S1 review: no stale line of a GPU-only destination may be merged into the partly written lines */
        KeInvalidateRangeAllCaches(dp + (SIZE_T)y0 * r->dd.pitch_bytes, (ULONG)((y1 - y0) * r->dd.pitch_bytes));
    ast = agx_disp_blt_decode(&b, sp, b.span, dp, r->dd.pitch_bytes, rs, nr, band, b.band_bytes, &st);
    ExFreePoolWithTag(band, AGX_WDISP_TAG);
    if (ast != AGX_OK) {
        *why = "the compressed source does not decode";
        return ast;
    }
    KeInvalidateRangeAllCaches(dp + (SIZE_T)y0 * r->dd.pitch_bytes, (ULONG)((y1 - y0) * r->dd.pitch_bytes));
    if (st.unknown != 0)
        agx_log(d->log, "agxkmd: display: Present #%lld compressed source: %u subtiles hold records the decoder does not know\n", (long long)d->n_present, (unsigned)st.unknown);
    return AGX_OK;
}

NTSTATUS agx_wdisp_present(AGX_WDISP *d, DXGKARG_PRESENT *p, unsigned ctx_kind, _Bool gpuva, _Bool (*open_desc)(HANDLE h, struct agx_m2_alloc *desc, UINT64 *bytes))
{
    struct agx_wdisp_pres r;
    UCHAR *sp = NULL, *dp = NULL;
    UINT w, h, nr, y0, y1;
    const struct agx_fb_rect *rs;
    agx_status ast = AGX_OK;
    const char *why = NULL;
    enum agx_disp_present_act act;

    if (!d->on)
        return STATUS_NOT_SUPPORTED;
    InterlockedIncrement64(&d->n_present);
    agx_wdisp_pres_read(p, gpuva, open_desc, &r);
    act = agx_disp_present_plan(p->Flags.Blt != 0, p->Flags.Flip != 0, p->pAllocationList != NULL, r.sok, r.sok && r.sd.kind == AGX_ALLOC_KIND_TARGET, r.dok, r.s.pa_known, r.t.pa_known, &why);
    if (act == AGX_PRESENT_ACT_REFUSE) {
        agx_wdisp_present_log(d, p, ctx_kind, gpuva, &r, why);
        return STATUS_INVALID_PARAMETER;
    }
    if (act != AGX_PRESENT_ACT_BLT)
        goto out; /* FLIP: nothing to write (pDmaBuffer is NULL for an MMIO flip); SKIP: the old answer */
    if (r.sd.layout == AGX_LAYOUT_COMPRESSED && r.dd.layout == AGX_LAYOUT_LINEAR && r.dd.pitch_bytes != 0) {
        ast = agx_wdisp_present_compressed(d, p, &r, &why); /* KBLT: an app's GPU-rendered backbuffer, decoded by the CPU into the linear destination */
        if (ast == AGX_OK && why == NULL)
            InterlockedExchange(&d->redraw, 1);
        goto out;
    }
    if (r.sd.layout != AGX_LAYOUT_LINEAR || r.dd.layout != AGX_LAYOUT_LINEAR || r.sd.pitch_bytes == 0 || r.dd.pitch_bytes == 0) {
        why = "not two linear surfaces";
        goto out;
    }
    if (p->SrcRect.left != p->DstRect.left || p->SrcRect.top != p->DstRect.top || p->SrcRect.right != p->DstRect.right || p->SrcRect.bottom != p->DstRect.bottom) {
        why = "stretch / move blt";
        goto out;
    }
    w = r.sd.width < r.dd.width ? r.sd.width : r.dd.width;
    h = r.sd.height < r.dd.height ? r.sd.height : r.dd.height;
    sp = (UCHAR *)d->ops.seg_ptr(d->ops.ctx, r.s.seg, r.s.pa, (UINT64)r.sd.pitch_bytes * r.sd.height);
    dp = (UCHAR *)d->ops.seg_ptr(d->ops.ctx, r.t.seg, r.t.pa, (UINT64)r.dd.pitch_bytes * r.dd.height);
    if (sp == NULL || dp == NULL) {
        why = "not resident in segment 1";
        goto out;
    }
    /* DISPLAY.md 8 (055), bug fix: the source was read through the KMD's cached view of segment 1 with no maintenance, while GDI / the CDD writes it through VidMm's own CPU mapping (and the GPU
     * through DRAM): stale lines could be copied. The rows the rectangles touch are invalidated in the source first and cleaned in the destination after (DC CIVAC); the copy thread's
     * maintenance of the primary came much later, and only for the shown one. */
    rs = (p->SubRectCnt != 0 && p->pDstSubRects != NULL) ? (const struct agx_fb_rect *)p->pDstSubRects : (const struct agx_fb_rect *)&p->DstRect;
    nr = (p->SubRectCnt != 0 && p->pDstSubRects != NULL) ? p->SubRectCnt : 1;
    y0 = h;
    y1 = 0;
    for (UINT i = 0; i < nr; i++) {
        UINT t = rs[i].top < 0 ? 0 : (UINT)rs[i].top, b = rs[i].bottom < 0 ? 0 : (UINT)rs[i].bottom;

        if (b > h)
            b = h;
        if (t < y0)
            y0 = t;
        if (b > y1)
            y1 = b;
    }
    if (y1 > y0)
        KeInvalidateRangeAllCaches(sp + (SIZE_T)y0 * r.sd.pitch_bytes, (ULONG)((y1 - y0) * r.sd.pitch_bytes));
    if (d->dst_inval_first && y1 > y0) /* NP-S1 review: no stale line of a GPU-only destination may be merged into the partly written lines */
        KeInvalidateRangeAllCaches(dp + (SIZE_T)y0 * r.dd.pitch_bytes, (ULONG)((y1 - y0) * r.dd.pitch_bytes));
    ast = agx_fb_blit(dp, r.dd.pitch_bytes, sp, r.sd.pitch_bytes, w, h, rs, nr);
    if (ast == AGX_OK && y1 > y0)
        KeInvalidateRangeAllCaches(dp + (SIZE_T)y0 * r.dd.pitch_bytes, (ULONG)((y1 - y0) * r.dd.pitch_bytes));
    if (ast != AGX_OK)
        why = "rectangle outside the surfaces";
    else
        InterlockedExchange(&d->redraw, 1); /* the destination may be the shown primary: copy it again at the next copy */
out:
    agx_wdisp_present_log(d, p, ctx_kind, gpuva, &r, why);
    return STATUS_SUCCESS; /* nothing is written to the DMA buffer either way: the copy, when made, is done; a flip needs none */
}

/* ---- VidPN: one source, one target, one mode (the POST mode), from dod/agx_dod.c ------------------------------------------------------------------------------------------------------------ */

static NTSTATUS agx_wdisp_vidpn(const AGX_WDISP *d, D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE **vif)
{
    if (d->dxgk->Size < RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DxgkCbQueryVidPnInterface) || d->dxgk->DxgkCbQueryVidPnInterface == NULL)
        return STATUS_INVALID_PARAMETER;
    return d->dxgk->DxgkCbQueryVidPnInterface(h, DXGK_VIDPN_INTERFACE_VERSION_V1, vif);
}

/* the path's pinned transformation (IsSupportedVidPn, EnumCofunc, CommitVidPn, UpdateActiveVidPnPresentPath): identity only, matching the support words of
 * agx_wdisp_path_support. With path-independent rotation D3DKMDT_VPPR_IDENTITY (1) is "identity, offset 0"; 5..16 carry an offset and are refused. Content
 * (graphics/video), gamma ramp and copy protection are neither checked nor written: we never write a path field except the two support words, so dxgkrnl's
 * own values pass through; agx_wdisp_update_path accepts a gamma ramp without applying it (no LUT, the panel keeps the POST ramp) and there is no SetTargetGamma. */
static BOOLEAN agx_wdisp_scaling_ok(D3DKMDT_VIDPN_PRESENT_PATH_SCALING s)
{
    return s == D3DKMDT_VPPS_IDENTITY || s == D3DKMDT_VPPS_UNPINNED || s == D3DKMDT_VPPS_NOTSPECIFIED || s == D3DKMDT_VPPS_UNINITIALIZED;
}

static BOOLEAN agx_wdisp_rotation_ok(D3DKMDT_VIDPN_PRESENT_PATH_ROTATION r)
{
    return r == D3DKMDT_VPPR_IDENTITY || r == D3DKMDT_VPPR_UNPINNED || r == D3DKMDT_VPPR_NOTSPECIFIED || r == D3DKMDT_VPPR_UNINITIALIZED;
}

static BOOLEAN agx_wdisp_path_ok(const D3DKMDT_VIDPN_PRESENT_PATH *p)
{
    return p->VidPnSourceId == AGX_WDISP_SOURCE && p->VidPnTargetId == AGX_WDISP_TARGET && agx_wdisp_scaling_ok(p->ContentTransformation.Scaling) &&
           agx_wdisp_rotation_ok(p->ContentTransformation.Rotation);
}

static BOOLEAN agx_wdisp_source_is_post(const AGX_WDISP *d, const D3DKMDT_VIDPN_SOURCE_MODE *m)
{
    const D3DKMDT_GRAPHICS_RENDERING_FORMAT *g = &m->Format.Graphics;

    return m->Type == D3DKMDT_RMT_GRAPHICS && g->PrimSurfSize.cx == d->mode.width && g->PrimSurfSize.cy == d->mode.height && g->VisibleRegionSize.cx == d->mode.width &&
           g->VisibleRegionSize.cy == d->mode.height && (g->PixelFormat == D3DDDIFMT_A8R8G8B8 || g->PixelFormat == D3DDDIFMT_X8R8G8B8);
}

static BOOLEAN agx_wdisp_target_is_post(const AGX_WDISP *d, const D3DKMDT_VIDPN_TARGET_MODE *m)
{
    return m->VideoSignalInfo.ActiveSize.cx == d->mode.width && m->VideoSignalInfo.ActiveSize.cy == d->mode.height;
}

/* source mode, the contract (dxgkrnl 28000 AddMode of the source mode set rva 35e5d0, _ValidateDdiGraphicsRenderingFormat 34050; a violation fails AddMode, not fatal):
 * Type GRAPHICS; PrimSurfSize and VisibleRegionSize both >= 100x100; Stride and PixelFormat non-zero; ColorBasis in 1..5 (SRGB 2); PixelValueAccessMode in 1..3
 * (DIRECT 1); a mode equal to one already in the set is refused. The mode comes from pfnCreateNewModeInfo, which sets the Id. */
static void agx_wdisp_fill_source(const AGX_WDISP *d, D3DKMDT_VIDPN_SOURCE_MODE *m)
{
    D3DKMDT_GRAPHICS_RENDERING_FORMAT *g = &m->Format.Graphics;

    m->Type = D3DKMDT_RMT_GRAPHICS;
    g->PrimSurfSize.cx = d->mode.width;
    g->PrimSurfSize.cy = d->mode.height;
    g->VisibleRegionSize = g->PrimSurfSize;
    g->Stride = d->mode.width * 4u; /* our primaries (the POST buffer's own pitch is the same for the POST geometry, AGX_FB_POST_PITCH) */
    g->PixelFormat = D3DDDIFMT_A8R8G8B8;
    g->ColorBasis = D3DKMDT_CB_SRGB;
    g->PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
}

/* the 60 Hz signal of the EDID's DTD (core/agx_disp.c): a full adapter is paced by it.
 * Target/monitor signal, the contract (dxgkrnl 28000 AddModeImpl of the target mode set rva 35f140, _ValidateDdiVideoSignalModeInfo 36628):
 *  - VSyncFreq >= 5 Hz with a non-zero denominator, HSyncFreq > 1 kHz, PixelRate within dxgkrnl's limits, ActiveSize and TotalSize >= 100 (failure: AddMode fails);
 *  - ScanLineOrdering in 1..3 written as the whole word, so AdditionalSignalInfo.VSyncFreqDivider stays 0: a non-zero divider is for Miracast/indirect outputs only
 *    and fails AddMode on a wired panel;
 *  - D3DKMDT_VIDPN_TARGET_MODE.MinimumVSyncFreq (WDDM 2.9 field) must stay {-1,-1} as pfnCreateNewModeInfo set it, because we use DXGK_VIDPN_INTERFACE_VERSION_V1:
 *    anything else through the V1 interface is fatal (0x113 P1 7, AddModeImpl 35f88c). Nothing here touches it;
 *  - Preference goes through the 2-bit field of the WireFormatAndPreference union; the V1 interface reads only those bits. */
static void agx_wdisp_fill_signal(const AGX_WDISP *d, D3DKMDT_VIDEO_SIGNAL_INFO *s)
{
    s->VideoStandard = D3DKMDT_VSS_OTHER;
    s->TotalSize.cx = d->tim.htotal;
    s->TotalSize.cy = d->tim.vtotal;
    s->ActiveSize.cx = d->tim.w;
    s->ActiveSize.cy = d->tim.h;
    s->VSyncFreq.Numerator = d->tim.hz;
    s->VSyncFreq.Denominator = 1;
    s->HSyncFreq.Numerator = d->tim.hsync_hz;
    s->HSyncFreq.Denominator = 1;
    s->PixelRate = (SIZE_T)d->tim.pixel_hz;
    s->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}

static NTSTATUS agx_wdisp_pinned_source(const AGX_WDISP *d, D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif, BOOLEAN *is_post)
{
    D3DKMDT_HVIDPNSOURCEMODESET set;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *sif;
    const D3DKMDT_VIDPN_SOURCE_MODE *pinned = NULL;
    NTSTATUS st;

    *is_post = FALSE;
    st = vif->pfnAcquireSourceModeSet(h, AGX_WDISP_SOURCE, &set, &sif);
    if (!NT_SUCCESS(st))
        return st;
    st = sif->pfnAcquirePinnedModeInfo(set, &pinned);
    if (NT_SUCCESS(st) && pinned) {
        *is_post = agx_wdisp_source_is_post(d, pinned);
        sif->pfnReleaseModeInfo(set, pinned);
        st = STATUS_SUCCESS;
    } else if (NT_SUCCESS(st) || st == STATUS_GRAPHICS_MODE_NOT_PINNED) {
        st = STATUS_GRAPHICS_MODE_NOT_PINNED;
    }
    vif->pfnReleaseSourceModeSet(h, set);
    return st;
}

static NTSTATUS agx_wdisp_pinned_target(const AGX_WDISP *d, D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif, BOOLEAN *is_post)
{
    D3DKMDT_HVIDPNTARGETMODESET set;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *tif;
    const D3DKMDT_VIDPN_TARGET_MODE *pinned = NULL;
    NTSTATUS st;

    *is_post = FALSE;
    st = vif->pfnAcquireTargetModeSet(h, AGX_WDISP_TARGET, &set, &tif);
    if (!NT_SUCCESS(st))
        return st;
    st = tif->pfnAcquirePinnedModeInfo(set, &pinned);
    if (NT_SUCCESS(st) && pinned) {
        *is_post = agx_wdisp_target_is_post(d, pinned);
        tif->pfnReleaseModeInfo(set, pinned);
        st = STATUS_SUCCESS;
    } else if (NT_SUCCESS(st) || st == STATUS_GRAPHICS_MODE_NOT_PINNED) {
        st = STATUS_GRAPHICS_MODE_NOT_PINNED;
    }
    vif->pfnReleaseTargetModeSet(h, set);
    return st;
}

static NTSTATUS agx_wdisp_paths_ok(D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif, BOOLEAN *ok, SIZE_T *npaths)
{
    D3DKMDT_HVIDPNTOPOLOGY top;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *tif;
    const D3DKMDT_VIDPN_PRESENT_PATH *p = NULL, *next = NULL;
    NTSTATUS st;

    *ok = TRUE;
    *npaths = 0;
    st = vif->pfnGetTopology(h, &top, &tif);
    if (!NT_SUCCESS(st))
        return st;
    st = tif->pfnGetNumPaths(top, npaths);
    if (!NT_SUCCESS(st) || *npaths == 0)
        return st;
    st = tif->pfnAcquireFirstPathInfo(top, &p);
    while (st == STATUS_SUCCESS && p) {
        if (!agx_wdisp_path_ok(p))
            *ok = FALSE;
        st = tif->pfnAcquireNextPathInfo(top, p, &next);
        tif->pfnReleasePathInfo(top, p);
        p = (st == STATUS_SUCCESS) ? next : NULL;
    }
    return (st == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET || st == STATUS_SUCCESS) ? STATUS_SUCCESS : st;
}

NTSTATUS agx_wdisp_is_supported_vidpn(AGX_WDISP *d, DXGKARG_ISSUPPORTEDVIDPN *a)
{
    const DXGK_VIDPN_INTERFACE *vif;
    BOOLEAN ok, post;
    SIZE_T npaths;
    NTSTATUS st;

    a->IsVidPnSupported = FALSE;
    if (a->hDesiredVidPn == 0) {
        a->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }
    if (!d->on)
        return STATUS_SUCCESS;
    if (d->ext)
        return agx_wext_is_supported_vidpn(d, a); /* W3 B4: paths s -> s, s in 0..4 */
    st = agx_wdisp_vidpn(d, a->hDesiredVidPn, &vif);
    if (!NT_SUCCESS(st))
        return st;
    st = agx_wdisp_paths_ok(a->hDesiredVidPn, vif, &ok, &npaths);
    if (!NT_SUCCESS(st) || !ok)
        return st;
    if (npaths == 0) {
        a->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }
    st = agx_wdisp_pinned_source(d, a->hDesiredVidPn, vif, &post);
    if (st == STATUS_SUCCESS && !post)
        return STATUS_SUCCESS;
    if (st != STATUS_SUCCESS && st != STATUS_GRAPHICS_MODE_NOT_PINNED)
        return st;
    st = agx_wdisp_pinned_target(d, a->hDesiredVidPn, vif, &post);
    if (st == STATUS_SUCCESS && !post)
        return STATUS_SUCCESS;
    if (st != STATUS_SUCCESS && st != STATUS_GRAPHICS_MODE_NOT_PINNED)
        return st;
    a->IsVidPnSupported = TRUE;
    return STATUS_SUCCESS;
}

/* EnumVidPnCofuncModality, the mode-set contract: a pinned mode set is never replaced (agx_wdisp_pinned_* returns SUCCESS for it and we keep it), the pivot's set
 * is never touched (agx_wdisp_enum_cofunc), we never pin a mode ourselves, and a new set is either assigned (dxgkrnl owns it then) or released on failure. */
static NTSTATUS agx_wdisp_offer_source(const AGX_WDISP *d, D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif)
{
    D3DKMDT_HVIDPNSOURCEMODESET set;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *sif;
    D3DKMDT_VIDPN_SOURCE_MODE *mode = NULL;
    BOOLEAN post;
    NTSTATUS st;

    st = agx_wdisp_pinned_source(d, h, vif, &post);
    if (st != STATUS_GRAPHICS_MODE_NOT_PINNED)
        return NT_SUCCESS(st) ? STATUS_SUCCESS : st;
    st = vif->pfnCreateNewSourceModeSet(h, AGX_WDISP_SOURCE, &set, &sif);
    if (!NT_SUCCESS(st))
        return st;
    st = sif->pfnCreateNewModeInfo(set, &mode);
    if (NT_SUCCESS(st)) {
        agx_wdisp_fill_source(d, mode);
        st = sif->pfnAddMode(set, mode);
        if (!NT_SUCCESS(st))
            sif->pfnReleaseModeInfo(set, mode);
    }
    if (NT_SUCCESS(st))
        st = vif->pfnAssignSourceModeSet(h, AGX_WDISP_SOURCE, set);
    if (!NT_SUCCESS(st))
        vif->pfnReleaseSourceModeSet(h, set);
    return st;
}

static NTSTATUS agx_wdisp_offer_target(const AGX_WDISP *d, D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif)
{
    D3DKMDT_HVIDPNTARGETMODESET set;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *tif;
    D3DKMDT_VIDPN_TARGET_MODE *mode = NULL;
    BOOLEAN post;
    NTSTATUS st;

    st = agx_wdisp_pinned_target(d, h, vif, &post);
    if (st != STATUS_GRAPHICS_MODE_NOT_PINNED)
        return NT_SUCCESS(st) ? STATUS_SUCCESS : st;
    st = vif->pfnCreateNewTargetModeSet(h, AGX_WDISP_TARGET, &set, &tif);
    if (!NT_SUCCESS(st))
        return st;
    st = tif->pfnCreateNewModeInfo(set, &mode);
    if (NT_SUCCESS(st)) {
        agx_wdisp_fill_signal(d, &mode->VideoSignalInfo);
        mode->Preference = D3DKMDT_MP_PREFERRED;
        st = tif->pfnAddMode(set, mode);
        if (!NT_SUCCESS(st))
            tif->pfnReleaseModeInfo(set, mode);
    }
    if (NT_SUCCESS(st))
        st = vif->pfnAssignTargetModeSet(h, AGX_WDISP_TARGET, set);
    if (!NT_SUCCESS(st))
        vif->pfnReleaseTargetModeSet(h, set);
    return st;
}

/* pfnUpdatePathSupportInfo, the contract (dxgkrnl 28000 UpdatePathSupportInfo rva 362600, SetScalingSupport 35ae8, SetRotationSupport 35988; DISPLAY.md 8, the 048 bugcheck):
 *  - ScalingSupport: only Identity. Not fatal either way: dxgkrnl itself forces Identity when both modes are pinned at one resolution and drops Custom/AspectRatioCenteredMax
 *    without the custom-scaling cap. Identity matches agx_wdisp_scaling_ok and our zeroed QueryVidPnHWCapability.
 *  - RotationSupport: Identity AND Offset0. A driver of DDI version >= 0x4003 (DXGKDDI_INTERFACE_VERSION_WDDM1_3_PATH_INDEPENDENT_ROTATION; we claim 0xE003) is a
 *    path-independent-rotation driver: the offset bits are then the driver's to set, and dxgkrnl, with test signing on, raises 0x113 VIDEO_DXGKRNL_FATAL_ERROR P1 0x1c
 *    (P2 the support word, P3 the case) when the primary clone path lacks Offset0 (P3 1: 048 passed 0x1 and died here), when it has Offset90/180/270 (P3 2), or when
 *    a non-primary clone path has no offset bit (P3 0). Our one path is the primary path, so 0x11 = Identity | Offset0 is the only valid "no rotation" word.
 *  - not called for a scaling or a rotation pivot (the pivot's own support is not the driver's to change); the struct is a copy: dxgkrnl reads only the ids and the two
 *    support words and ORs a flag into the caller's struct. */
static NTSTATUS agx_wdisp_path_support(D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif)
{
    D3DKMDT_HVIDPNTOPOLOGY top;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *tif;
    const D3DKMDT_VIDPN_PRESENT_PATH *p = NULL;
    D3DKMDT_VIDPN_PRESENT_PATH local;
    NTSTATUS st;

    st = vif->pfnGetTopology(h, &top, &tif);
    if (!NT_SUCCESS(st))
        return st;
    st = tif->pfnAcquirePathInfo(top, AGX_WDISP_SOURCE, AGX_WDISP_TARGET, &p);
    if (!NT_SUCCESS(st) || !p)
        return NT_SUCCESS(st) ? STATUS_SUCCESS : st;
    local = *p;
    tif->pfnReleasePathInfo(top, p);
    RtlZeroMemory(&local.ContentTransformation.ScalingSupport, sizeof(local.ContentTransformation.ScalingSupport));
    RtlZeroMemory(&local.ContentTransformation.RotationSupport, sizeof(local.ContentTransformation.RotationSupport));
    local.ContentTransformation.ScalingSupport.Identity = 1;
    local.ContentTransformation.RotationSupport.Identity = 1;
    local.ContentTransformation.RotationSupport.Offset0 = 1;
    return tif->pfnUpdatePathSupportInfo(top, &local);
}

NTSTATUS agx_wdisp_enum_cofunc(AGX_WDISP *d, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *a)
{
    const DXGK_VIDPN_INTERFACE *vif;
    D3DKMDT_HVIDPN h = a->hConstrainingVidPn;
    D3DKMDT_ENUMCOFUNCMODALITY_PIVOT_TYPE pt = a->EnumPivotType;
    BOOLEAN ok;
    SIZE_T npaths;
    NTSTATUS st;

    if (!d->on)
        return STATUS_GRAPHICS_INVALID_VIDPN;
    if (d->ext)
        return agx_wext_enum_cofunc(d, a); /* W3 B4 */
    st = agx_wdisp_vidpn(d, h, &vif);
    if (!NT_SUCCESS(st))
        return st;
    st = agx_wdisp_paths_ok(h, vif, &ok, &npaths);
    if (!NT_SUCCESS(st))
        return st;
    if (!ok)
        return STATUS_GRAPHICS_INVALID_VIDPN;
    if (npaths == 0)
        return STATUS_SUCCESS;
    if (!(pt == D3DKMDT_EPT_VIDPNSOURCE && a->EnumPivot.VidPnSourceId == AGX_WDISP_SOURCE)) {
        st = agx_wdisp_offer_source(d, h, vif);
        if (!NT_SUCCESS(st))
            return st;
    }
    if (!(pt == D3DKMDT_EPT_VIDPNTARGET && a->EnumPivot.VidPnTargetId == AGX_WDISP_TARGET)) {
        st = agx_wdisp_offer_target(d, h, vif);
        if (!NT_SUCCESS(st))
            return st;
    }
    if (pt != D3DKMDT_EPT_SCALING && pt != D3DKMDT_EPT_ROTATION)
        st = agx_wdisp_path_support(h, vif);
    return st;
}

/* visibility: bookkeeping; the copy thread fills the buffer black when the source goes dark and copies the shown frame again when it comes back */
NTSTATUS agx_wdisp_set_visibility(AGX_WDISP *d, const DXGKARG_SETVIDPNSOURCEVISIBILITY *a)
{
    if (d->ext && a->VidPnSourceId != AGX_WDISP_SOURCE) { /* W3 B4: sources 1..4; ID_ALL goes on to source 0 below */
        NTSTATUS xst = agx_wext_set_visibility(d, a);

        if (a->VidPnSourceId != D3DDDI_ID_ALL)
            return xst;
    }
    if (a->VidPnSourceId != AGX_WDISP_SOURCE && a->VidPnSourceId != D3DDDI_ID_ALL)
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    if (!d->on)
        return STATUS_SUCCESS;
    InterlockedExchange(&d->visible, a->Visible ? 1 : 0);
    if (!a->Visible)
        InterlockedExchange(&d->blank, 1); /* 048: the copy thread fills it black; no DDI writes the buffer */
    else
        InterlockedExchange(&d->redraw, 1);
    if (d->mode3 && d->tmr != NULL) { /* 084: the flip thread moves the panel (boot framebuffer while dark, the shown primary again after) */
        InterlockedExchange(a->Visible ? &d->vis_on : &d->vis_off, 1);
        (void)KeSetEvent(&d->wake_ev, IO_NO_INCREMENT, FALSE);
    }
    agx_log(d->log, "agxkmd: display: source visible %u\n", (unsigned)a->Visible);
    return STATUS_SUCCESS;
}

NTSTATUS agx_wdisp_commit_vidpn(AGX_WDISP *d, const DXGKARG_COMMITVIDPN *a)
{
    const DXGK_VIDPN_INTERFACE *vif;
    D3DKMDT_HVIDPNTOPOLOGY top;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *tif;
    SIZE_T nsrc = 0, npaths;
    BOOLEAN ok, post;
    NTSTATUS st;

    if (!d->on)
        return STATUS_GRAPHICS_INVALID_VIDPN;
    if (d->ext)
        return agx_wext_commit_vidpn(d, a); /* W3 B4 */
    if (a->AffectedVidPnSourceId != AGX_WDISP_SOURCE && a->AffectedVidPnSourceId != D3DDDI_ID_ALL)
        return STATUS_GRAPHICS_INVALID_VIDPN;
    st = agx_wdisp_vidpn(d, a->hFunctionalVidPn, &vif);
    if (!NT_SUCCESS(st))
        return st;
    st = agx_wdisp_paths_ok(a->hFunctionalVidPn, vif, &ok, &npaths);
    if (!NT_SUCCESS(st))
        return st;
    if (!ok)
        return STATUS_GRAPHICS_INVALID_VIDPN;
    st = vif->pfnGetTopology(a->hFunctionalVidPn, &top, &tif);
    if (!NT_SUCCESS(st))
        return st;
    st = tif->pfnGetNumPathsFromSource(top, AGX_WDISP_SOURCE, &nsrc);
    if (st == STATUS_GRAPHICS_SOURCE_NOT_IN_TOPOLOGY || (NT_SUCCESS(st) && nsrc == 0)) {
        agx_log(d->log, "agxkmd: display: commit: source 0 not in the topology (panel off)\n");
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(st))
        return st;
    st = agx_wdisp_pinned_source(d, a->hFunctionalVidPn, vif, &post);
    if (st != STATUS_SUCCESS || !post) {
        agx_log(d->log, "agxkmd: display: commit refused: the source mode is not the POST mode (st 0x%08lx)\n", (unsigned long)st);
        return STATUS_GRAPHICS_INVALID_VIDPN;
    }
    st = agx_wdisp_pinned_target(d, a->hFunctionalVidPn, vif, &post);
    if (st != STATUS_SUCCESS || !post) {
        agx_log(d->log, "agxkmd: display: commit refused: the target mode is not the POST mode (st 0x%08lx)\n", (unsigned long)st);
        return STATUS_GRAPHICS_INVALID_VIDPN;
    }
    agx_log(d->log, "agxkmd: display: commit: POST mode %ux%u, primary %p\n", d->mode.width, d->mode.height, a->hPrimaryAllocation);
    return STATUS_SUCCESS;
}

NTSTATUS agx_wdisp_update_path(AGX_WDISP *d, const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *a)
{
    if (d->ext)
        return agx_wext_update_path(d, a); /* W3 B4 */
    UNREFERENCED_PARAMETER(d);
    return agx_wdisp_path_ok(&a->VidPnPresentPathInfo) ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

/* monitor source mode: the signal rules of agx_wdisp_fill_signal; ColorBasis SRGB with 8 bits per colour channel; Origin DRIVER; a refused AddMode is not fatal */
NTSTATUS agx_wdisp_recommend_monitor_modes(AGX_WDISP *d, const DXGKARG_RECOMMENDMONITORMODES *a)
{
    const DXGK_MONITORSOURCEMODESET_INTERFACE *mif = a->pMonitorSourceModeSetInterface;
    D3DKMDT_MONITOR_SOURCE_MODE *m = NULL;
    NTSTATUS st;

    if (d->ext && a->VideoPresentTargetId != AGX_WDISP_TARGET)
        return agx_wext_recommend_monitor_modes(d, a); /* W3 B4 */
    if (!d->on || a->VideoPresentTargetId != AGX_WDISP_TARGET || mif == NULL)
        return STATUS_SUCCESS;
    st = mif->pfnCreateNewModeInfo(a->hMonitorSourceModeSet, &m);
    if (!NT_SUCCESS(st)) {
        agx_log(d->log, "agxkmd: display: RecommendMonitorModes: CreateNewModeInfo 0x%08lx, the EDID's mode stays\n", (unsigned long)st);
        return STATUS_SUCCESS;
    }
    agx_wdisp_fill_signal(d, &m->VideoSignalInfo);
    m->ColorBasis = D3DKMDT_CB_SRGB;
    m->ColorCoeffDynamicRanges.FirstChannel = 8;
    m->ColorCoeffDynamicRanges.SecondChannel = 8;
    m->ColorCoeffDynamicRanges.ThirdChannel = 8;
    m->ColorCoeffDynamicRanges.FourthChannel = 0;
    m->Origin = D3DKMDT_MCO_DRIVER;
    m->Preference = D3DKMDT_MP_PREFERRED;
    st = mif->pfnAddMode(a->hMonitorSourceModeSet, m);
    if (!NT_SUCCESS(st)) {
        mif->pfnReleaseModeInfo(a->hMonitorSourceModeSet, m);
        /* DISPLAY.md section 8: the EDID's DTD already put this mode in the set (dxgkrnl MonitorModes::ParseDescriptorModes), so a refused addition (already in the set, a second preferred mode, a signal
         * dxgkrnl rounds differently) loses nothing; failing the DDI could fail the monitor arrival and with it the whole adapter start */
        agx_log(d->log, "agxkmd: display: RecommendMonitorModes: AddMode 0x%08lx, the EDID's mode stays\n", (unsigned long)st);
        st = STATUS_SUCCESS;
    }
    return st;
}

NTSTATUS agx_wdisp_hw_capability(AGX_WDISP *d, DXGKARG_QUERYVIDPNHWCAPABILITY *a)
{
    UNREFERENCED_PARAMETER(d);
    if (d->ext && a->SourceId != AGX_WDISP_SOURCE)
        return agx_wext_hw_capability(d, a); /* W3 B4 */
    if (a->SourceId != AGX_WDISP_SOURCE || a->TargetId != AGX_WDISP_TARGET)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&a->VidPnHWCaps, sizeof(a->VidPnHWCaps)); /* no rotation, scaling, cloning or colour conversion */
    return STATUS_SUCCESS;
}

/* ---- flips ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------- */

/* any IRQL: only the latch is written; the copy happens on the thread at the next tick (FlipImmediate too: at most one period later). h NULL = the NULL flip.
 * SetVidPnSourceAddress and plane 0 of SetVidPnSourceAddressWithMultiPlaneOverlay3 (MPO3.md) both end here: the same latch, fence, guard and logs. */
static void agx_wdisp_latch(AGX_WDISP *d, HANDLE h, UINT seg, LONGLONG addr, UINT flags, UINT64 pid)
{
    KIRQL old;
    UINT64 q = 0, done = 0;

    if (d->mode3 && d->ops.render_fence)
        d->ops.render_fence(d->ops.ctx, &q, &done); /* 084: the frame's fence = every render submission queued before this flip */
    old = agx_wdisp_lock(d);
    if (d->pend_valid || d->pend_null)
        InterlockedIncrement64(&d->n_latch_over); /* the thread had not taken the one before: dxgkrnl's newest wins */
    if (h == NULL) {
        /* DISPLAY.md 19 (132): the source is unset. DisplayMode 3: the panel must leave the primary it scans (the flip thread SHOWs the boot framebuffer); the 2A thread only copies */
        d->pend_valid = 0;
        d->pend_null = d->mode3 ? 1 : 0;
        d->pend_null_addr = addr;
        d->pend_null_pid = pid;
    } else {
        d->pend_h = h;
        d->pend_seg = seg;
        d->pend_addr = addr;
        d->pend_pid = pid;
        d->pend_fence = (LONG64)q;
        d->pend_valid = 1;
    }
    d->pend_flags = flags;
    agx_wdisp_unlock(d, old);
    InterlockedIncrement64(&d->n_latch);
    if (h == NULL)
        InterlockedIncrement64(&d->n_latch_null);
    if (d->mode3 && d->tmr != NULL)
        (void)KeInsertQueueDpc(&d->wake_dpc, NULL, NULL); /* 084: the flip thread posts it now (any IRQL), not at the next tick */
}

NTSTATUS agx_wdisp_set_source_address(AGX_WDISP *d, const DXGKARG_SETVIDPNSOURCEADDRESS *a)
{
    if (d->ext && a->VidPnSourceId != AGX_WDISP_SOURCE)
        return agx_wext_set_source_address(d, a); /* W3 B4 */
    if (a->VidPnSourceId != AGX_WDISP_SOURCE)
        return STATUS_INVALID_PARAMETER;
    if (!d->on)
        return STATUS_NOT_SUPPORTED;
    agx_wdisp_latch(d, a->hAllocation, a->PrimarySegment, a->PrimaryAddress.QuadPart, a->Flags.Value, 0);
    return STATUS_SUCCESS;
}

/* MPO3.md: the planes as agx_disp_mpo3_pick reads them; at most AGX_WDISP_MPO3_MAX in one call (dxgkrnl sends MaxOverlayPlanes = 1) */
#define AGX_WDISP_MPO3_MAX 8u

NTSTATUS agx_wdisp_set_source_address_mpo3(AGX_WDISP *d, DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 *a)
{
    struct agx_mpo3_plane pl[AGX_WDISP_MPO3_MAX];
    const struct agx_mpo3_plane *pp[AGX_WDISP_MPO3_MAX];
    struct agx_mpo3_pick k;
    const char *why = "";
    UINT n;

    if (d->ext && a != NULL && a->VidPnSourceId != AGX_WDISP_SOURCE)
        return agx_wext_set_source_address_mpo3(d, a); /* W3 B4 */
    if (a == NULL || a->VidPnSourceId != AGX_WDISP_SOURCE)
        return STATUS_INVALID_PARAMETER;
    if (!d->on)
        return STATUS_NOT_SUPPORTED;
    a->OutputFlags.Value = 0; /* no PrePresent, no HW flip queue drain */
    n = a->PlaneCount;
    if (n > AGX_WDISP_MPO3_MAX || (n != 0 && a->ppPlanes == NULL)) {
        InterlockedIncrement64(&d->n_mpo3_refused);
        if (InterlockedIncrement(&d->logged_mpo3_ref) <= 16)
            agx_log(d->log, "agxkmd: display: MPO3 refused: %u planes (planes %p)\n", (unsigned)n, (void *)a->ppPlanes);
        return STATUS_INVALID_PARAMETER;
    }
    for (UINT i = 0; i < n; i++) {
        const DXGK_MULTIPLANE_OVERLAY_PLANE3 *q = a->ppPlanes[i];

        RtlZeroMemory(&pl[i], sizeof pl[i]);
        pp[i] = q != NULL ? &pl[i] : NULL;
        if (q == NULL)
            continue;
        pl[i].layer = q->LayerIndex;
        pl[i].enabled = q->InputFlags.Enabled ? 1 : 0;
        pl[i].pid = q->PresentId;
        pl[i].in_flags = q->InputFlags.Value;
        if (q->ContextCount != 0 && q->ppContextData != NULL && q->ppContextData[0] != NULL) {
            const DXGK_PRIMARYCONTEXTDATA *c = q->ppContextData[0];

            pl[i].h = c->hAllocation;
            pl[i].seg = c->SegmentId;
            pl[i].addr = c->SegmentAddress.QuadPart;
        }
    }
    if (agx_disp_mpo3_pick(pp, n, 1u, &k, &why) != AGX_OK) {
        InterlockedIncrement64(&d->n_mpo3_refused);
        if (InterlockedIncrement(&d->logged_mpo3_ref) <= 16)
            agx_log(d->log, "agxkmd: display: MPO3 refused: %s (%u planes, first layer %u enabled %u)\n", why, (unsigned)n, n && pp[0] ? (unsigned)pl[0].layer : 0u,
                    n && pp[0] ? (unsigned)pl[0].enabled : 0u);
        return STATUS_INVALID_PARAMETER;
    }
    if (k.kind != AGX_MPO3_NONE)
        a->ppPlanes[k.idx]->OutputFlags.Value = 0; /* not converted to immediate, no PostPresent, completed by the vsync */
    if (k.kind == AGX_MPO3_FLIP) {
        InterlockedExchange(&d->mpo3_seen, 1);
        InterlockedIncrement64(&d->n_mpo3);
        agx_wdisp_latch(d, (HANDLE)k.h, k.seg, k.addr, k.in_flags, k.pid);
    } else if (k.kind == AGX_MPO3_NULL) {
        InterlockedIncrement64(&d->n_mpo3_null);
        agx_wdisp_latch(d, NULL, 0, 0, k.in_flags, k.pid);
    } else
        InterlockedIncrement64(&d->n_mpo3_none);
    if (InterlockedIncrement(&d->logged_mpo3) <= 64) /* above DISPATCH_LEVEL (a flip in dxgmms2's DpSynchronizeExecution) this is DbgPrint only; the flip thread logs what it takes */
        agx_log(d->log, "agxkmd: display: MPO3 %s: planes %u plane0 alloc %p seg %u addr 0x%llx pid %llu in 0x%x duration %u; flips %lld null %lld none %lld refused %lld\n",
                k.kind == AGX_MPO3_FLIP ? "flip" : k.kind == AGX_MPO3_NULL ? "plane 0 off (NULL flip)" : "no plane 0", (unsigned)n, k.h, (unsigned)k.seg, (unsigned long long)k.addr,
                (unsigned long long)k.pid, (unsigned)k.in_flags, (unsigned)a->Duration, (long long)d->n_mpo3, (long long)d->n_mpo3_null, (long long)d->n_mpo3_none,
                (long long)d->n_mpo3_refused);
    return STATUS_SUCCESS;
}

BOOLEAN agx_wdisp_scan_active(const AGX_WDISP *d)
{
    if (d->ext && agx_wext_scan_active(d))
        return TRUE; /* W3 B4 */
    return d->mode3 && d->guard_on && (d->win.n != 0 || d->pend_valid) ? TRUE : FALSE;
}

/* DISPLAY.md 19 (132): see agx_wdisp.h. The pre-check reads the window the flip thread published (and the latched flip) under the latch; only a hit (or, for a destroy, a handle
 * the machine still holds) goes to the thread. 140c: the requester waits at <= APC_LEVEL (dxgkrnl may call DestroyAllocation inside a guarded region); only above that it posts
 * the request and returns. */
static BOOLEAN agx_wdisp_guard(AGX_WDISP *d, int kind, HANDLE h, UINT64 pa, UINT64 bytes, const char *why, BOOLEAN destroy)
{
    struct agx_fflip_win w;
    KIRQL old;
    BOOLEAN hit, known = FALSE, wait = KeGetCurrentIrql() <= APC_LEVEL ? TRUE : FALSE;
    LARGE_INTEGER to;
    uint64_t t0;
    NTSTATUS st;

    if (destroy && h != NULL) {
        KIRQL sirql;

        /* the 2A snapshot never names freed memory (the copy thread reads it lazily) */
        KeAcquireSpinLock(&d->snap_lock, &sirql);
        if (d->snap.h == h) {
            d->snap.h = NULL;
            d->snap.desc_ok = FALSE;
        }
        KeReleaseSpinLock(&d->snap_lock, sirql);
    }
    if (d->ext)
        (void)agx_wext_guard(d, kind, h, pa, bytes, why, destroy); /* W3 B4: the external displays leave it first */
    if (!d->mode3 || !d->guard_on)
        return FALSE;
    InterlockedIncrement64(&d->n_guard);
    old = agx_wdisp_lock(d);
    w = d->win;
    hit = agx_fflip_win_hit(&w, kind, h, (uint64_t)pa, (uint64_t)bytes) ? TRUE : FALSE;
    if (!hit && kind == AGX_FFLIP_GONE && h != NULL && d->pend_valid && d->pend_h == h)
        hit = TRUE; /* a latched flip of it the thread has not taken yet */
    if (destroy && h != NULL && agx_fflip_win_knows(&w, h))
        known = TRUE;
    agx_wdisp_unlock(d, old);
    if (!hit && !known)
        return FALSE;
    if (wait)
        ExAcquireFastMutex(&d->guard_mx);
    KeClearEvent(&d->guard_ev);
    old = agx_wdisp_lock(d);
    d->g_kind = kind;
    d->g_h = h;
    d->g_pa = pa;
    d->g_bytes = bytes;
    d->g_why = why;
    d->g_destroy = destroy;
    d->g_req = 1;
    agx_wdisp_unlock(d, old);
    if (!wait) {
        (void)KeInsertQueueDpc(&d->wake_dpc, NULL, NULL);
        return hit; /* above APC_LEVEL nobody waits: the thread acts at its next wake */
    }
    (void)KeSetEvent(&d->wake_ev, IO_NO_INCREMENT, FALSE);
    t0 = agx_wdisp_now_us();
    to.QuadPart = -(LONGLONG)AGX_WDISP_GUARD_MS * 10000;
    st = KeWaitForSingleObject(&d->guard_ev, Executive, KernelMode, FALSE, &to);
    if (st == STATUS_TIMEOUT) {
        InterlockedIncrement64(&d->n_guard_late);
        agx_log(d->log, "agxkmd: display: scan guard LATE: %s alloc %p pa 0x%llx +0x%llx: the panel did not leave within %u ms (panel 0x%x in flight %u live %u); the paging goes on\n", why, (void *)h,
                (unsigned long long)pa, (unsigned long long)bytes, AGX_WDISP_GUARD_MS, (unsigned)d->ff.panel, (unsigned)d->ff.infl, (unsigned)d->ff.live);
        agx_crumb_pcr_flush("display scan guard late");
    } else if (agx_wdisp_now_us() - t0 > 2000)
        agx_crumb("display: scan guard %s answered in %llu us", why, (unsigned long long)(agx_wdisp_now_us() - t0));
    ExReleaseFastMutex(&d->guard_mx);
    return hit;
}

BOOLEAN agx_wdisp_scan_guard(AGX_WDISP *d, int kind, HANDLE h, UINT64 pa, UINT64 bytes, const char *why)
{
    return agx_wdisp_guard(d, kind, h, pa, bytes, why, FALSE);
}

BOOLEAN agx_wdisp_scan_guard_destroy(AGX_WDISP *d, HANDLE h, const char *why)
{
    return agx_wdisp_guard(d, AGX_FFLIP_GONE, h, 0, 0, why, TRUE);
}

static const uint8_t *agx_wdisp_scan_view(void *ctx, uint64_t pa, uint64_t bytes)
{
    AGX_WDISP *d = (AGX_WDISP *)ctx;

    return (const uint8_t *)d->ops.pa_va(d->ops.ctx, pa, bytes);
}

ULONG agx_wdisp_scanout(AGX_WDISP *d, ULONG offset, ULONG want_seq, UCHAR *dst, ULONG cap, struct agx_scancap_src *src)
{
    KIRQL old;
    ULONG n = 0;

    RtlZeroMemory(src, sizeof *src);
    if (!d->mode3 || !d->guard_on || d->ops.pa_va == NULL) {
        src->status = AGX_SCAN_OFF;
        return 0;
    }
    ExAcquireFastMutex(&d->guard_mx); /* a DestroyAllocation / eviction of the shown frame waits for the copy (agx_wdisp_guard) */
    old = agx_wdisp_lock(d);
    *src = d->scan;
    agx_wdisp_unlock(d, old);
    if (src->status == AGX_SCAN_OK && src->total == 0)
        src->status = AGX_SCAN_NO_FRAME; /* before the flip thread's first publish */
    if (src->status == AGX_SCAN_OK && want_seq != 0 && want_seq != src->seq) {
        src->status = AGX_SCAN_CHANGED;
    } else if (src->status == AGX_SCAN_OK) {
        n = agx_scancap_chunk(src, offset, cap);
        if (n != 0) {
            const uint8_t *v = d->ops.pa_va(d->ops.ctx, src->pa, src->total);

            if (v == NULL) {
                src->status = AGX_SCAN_GONE;
                n = 0;
            } else {
                KeInvalidateRangeAllCaches((PVOID)(v + offset), n); /* the GPU wrote DRAM; the segment mapping is cached (as the 2A copy) */
                n = agx_scancap_read(src, offset, dst, n, agx_wdisp_scan_view, d); /* normal cached RAM both sides: never a Device mapping (hazard 37) */
            }
        }
    }
    ExReleaseFastMutex(&d->guard_mx);
    return n;
}

NTSTATUS agx_wdisp_get_scanline(AGX_WDISP *d, DXGKARG_GETSCANLINE *a)
{
    uint32_t line = 0;
    _Bool vb = 0;

    if (d->ext && a->VidPnTargetId != AGX_WDISP_TARGET)
        return agx_wext_get_scanline(d, a); /* W3 B4 */
    if (!d->on || a->VidPnTargetId != AGX_WDISP_TARGET)
        return STATUS_INVALID_PARAMETER;
    agx_disp_scanline(agx_wdisp_now_us(), (uint64_t)d->t_vsync_us, &d->tim, &line, &vb);
    a->ScanLine = line;
    a->InVerticalBlank = vb ? TRUE : FALSE;
    return STATUS_SUCCESS;
}

/* PnP stop with the POST hand-back: the thread stops, the buffer keeps the last frame (Basic Display draws over it), the POST information goes back exactly as acquired */
NTSTATUS agx_wdisp_release_post(AGX_WDISP *d, D3DDDI_VIDEO_PRESENT_TARGET_ID target, PDXGK_DISPLAY_INFORMATION info)
{
    DXGK_DISPLAY_INFORMATION post;

    if (!d->on || info == NULL || (target != AGX_WDISP_TARGET && target != D3DDDI_ID_UNINITIALIZED))
        return STATUS_NOT_SUPPORTED;
    post = d->post;
    agx_wdisp_stop(d, "release POST ownership");
    *info = post;
    return STATUS_SUCCESS;
}

/* 140c: the bugcheck code and parameters (nt!KiBugCheckData) as one P-LOG record, read after the death by `hwprobe agxlog` without kd. For 0xD1 / 0xA: p1 the address, p2 the IRQL,
 * p3 the access (0 read, 1 write, 8 execute), p4 the PC of the access; the image bases of agxkmd and dxgkrnl are in the same log (DriverEntry). HIGH_LEVEL, other CPUs frozen. */
EXTERN_C const UCHAR __ImageBase;
static void agx_wdisp_log_bugcheck(AGX_WDISP *d)
{
    char t[240];
    const ULONG_PTR *b = d->bugdata;

    if (b == NULL || InterlockedExchange(&d->bug_logged, 1) != 0)
        return;
    if (NT_SUCCESS(RtlStringCbPrintfA(t, sizeof t, "agxkmd: BUGCHECK 0x%I64x p1 0x%I64x p2 0x%I64x p3 0x%I64x p4 0x%I64x (agxkmd image %p; SystemDisplayEnable)", (ULONG64)b[0],
                                      (ULONG64)b[1], (ULONG64)b[2], (ULONG64)b[3], (ULONG64)b[4], (const void *)&__ImageBase)))
        agx_os_wdm_log_panic(d->log, t);
}

/* bugcheck display: the POST mode, no locks, no allocation; the thread stops writing from here */
NTSTATUS agx_wdisp_system_display_enable(AGX_WDISP *d, D3DDDI_VIDEO_PRESENT_TARGET_ID target, UINT *w, UINT *h, D3DDDIFORMAT *fmt)
{
    agx_wdisp_log_bugcheck(d);
    if (d->log != NULL && InterlockedExchange(&d->infl_logged, 1) == 0)
        agx_wddm_inflight_panic(d->log); /* BSOD176: which DDI of ours (if any) the faulting thread was in */
    if (!d->on || d->fb == NULL || target != AGX_WDISP_TARGET || !w || !h || !fmt)
        return STATUS_UNSUCCESSFUL;
    InterlockedExchange(&d->sysdisp, 1);
    if (d->mode3 && d->ff.live) {
        /* 084: the bugcheck screen is drawn into the POST buffer: the panel goes back to the boot framebuffer (one SHOW, up to 100 ms of STATUS polls; no lock, no wait object) */
        uint64_t arg[5], r[6];
        int i;

        agx_dflip_show_args(AGX_DFLIP_SLOT_BOOT, d->mode.width, d->mode.height, 0, arg);
        for (i = 0; i < 100; i++) {
            struct agx_dflip_status s;

            if (agx_wflip_call(AGX_DFLIP_OP_SHOW, arg, r) != AGX_DFLIP_E_BUSY)
                break;
            (void)agx_wflip_status(&s);
            KeStallExecutionProcessor(1000);
        }
        for (i = 0; i < 100; i++) {
            struct agx_dflip_status s;

            if (agx_wflip_status(&s) != 0 || s.shown == AGX_DFLIP_SLOT_BOOT)
                break;
            KeStallExecutionProcessor(1000);
        }
    }
    *w = d->mode.width;
    *h = d->mode.height;
    *fmt = (D3DDDIFORMAT)d->mode.fmt;
    return STATUS_SUCCESS;
}

void agx_wdisp_system_display_write(AGX_WDISP *d, PVOID src, UINT sw, UINT sh, UINT stride, UINT x, UINT y)
{
    struct agx_fb_rect r;
    uint32_t w, h;

    if (!d->on || d->fb == NULL || src == NULL || x >= d->mode.width || y >= d->mode.height)
        return;
    w = d->mode.width - x;
    h = d->mode.height - y;
    if (sw < w)
        w = sw;
    if (sh < h)
        h = sh;
    if (w == 0 || h == 0)
        return;
    r.left = 0;
    r.top = 0;
    r.right = (int32_t)w;
    r.bottom = (int32_t)h;
    (void)agx_fb_blit(d->fb + (SIZE_T)y * d->mode.pitch + (SIZE_T)x * 4u, d->mode.pitch, (const uint8_t *)src, stride, w, h, &r, 1);
}
