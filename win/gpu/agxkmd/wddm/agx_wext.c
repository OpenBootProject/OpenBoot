// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* W3 part B4: see agx_wext.h. UNTESTED on hardware.
 * The VidPN code is the display-0 code of agx_wdisp.c generalised to the paths s -> s for s in 0..4 (the source-0 functions of agx_wdisp.c stay as they are and are used as they are with DisplayExt 0;
 * with DisplayExt 1 the VidPN DDIs come here for every call, source 0 included, with the same rules for source 0: the POST mode). The flip thread of a source is agx_wdisp_ff_thread
 * reduced to what an external display needs: no 2A snapshot thread (a copy frame is drawn into the home buffer by the flip thread itself, once per flip taken), no bugcheck screen. */
#include <ntddk.h>
#include <dispmprt.h>
#include <ntstrsafe.h>

#include "agx_wext.h"
#include "agx_xdisp.h"
#include "agx_os_wdm.h"
#include "agx_crumb.h"
#include "agx_wflip.h"

#define WX_TAG 'xdgA'
#define WX_N AGX_XDISP_N
#define WX_PRIO 15
#define WX_IDLE_MS 100
#define WX_LOGS 16

struct wx_src {
    struct agx_wext *x;
    uint32_t d;                       /* display = source = target = child number, 1..4 */
    volatile LONG live;               /* the flip thread runs: the DDIs latch, the guard is answered */
    BOOLEAN reported;                 /* the child was reported connected to dxgkrnl (worker only) */
    uint32_t w, h, hz;                /* the mode of the running flip machine */
    struct agx_xdisp_hzlist hzl;      /* the refresh rates the sink's own list has for w x h (EL2 op MODES), read in wx_up; n = 0 until then (the SET rate alone is offered) */
    struct agx_disp_timing tim;       /* its nominal signal, for GetScanLine */
    uint8_t edid[AGX_XDISP_EDID_MAX];
    uint32_t edid_len;                /* the bytes of edid: 128 (synthetic) or the real one from the DCP without its tile block */
    BOOLEAN edid_ok;
    /* the flip latch: a raw spin word taken at HIGH_LEVEL by both sides (SetVidPnSourceAddress may come at any IRQL) */
    volatile LONG latch;
    HANDLE pend_h;
    UINT pend_seg;
    LONGLONG pend_addr;
    LONG pend_valid;
    UINT64 pend_pid;
    LONG64 pend_fence;
    UINT pend_flags;
    LONG pend_null;
    LONGLONG pend_null_addr;
    UINT64 pend_null_pid;
    LONG g_req;                       /* the one guard request, under the latch */
    BOOLEAN g_destroy;
    int g_kind;
    HANDLE g_h;
    UINT64 g_pa, g_bytes;
    const char *g_why;
    struct agx_fflip_win win;         /* under the latch: what the display scans or is about to */
    volatile LONG guard_on;
    FAST_MUTEX guard_mx;
    KEVENT guard_ev;
    BOOLEAN g_active;
    uint64_t g_t0_us;
    volatile LONG vis_off, vis_on, blank_force, mpo3_seen, stop, tick_stop;
    volatile LONG64 t_vsync_us;
    struct agx_dflip_pace pp;         /* PERF: SetVidPnSourceAddress to the next one (us), under the latch; measurement only */
    LONGLONG t_latch_qpc;
    LONGLONG shown_addr;              /* the flip thread's view of the frame on the display (CRTC_VSYNC reports it) */
    UINT64 shown_pid;
    struct agx_fflip ff;
    PEX_TIMER tmr;
    ULONG timer_res;
    KEVENT tick_ev, wake_ev, stop_ev;
    KDPC wake_dpc;
    PKTHREAD thread;
    LONGLONG t0_qpc, qpf;
    uint64_t tick_anchor, tick_k, t_start_us, t_health_us, health_sig;
    /* the home buffer (slot 7) */
    struct agx_wflip_buf home;
    BOOLEAN home_mapped;
    uint32_t home_stride;
    UCHAR *staging;                   /* the decode buffer of a compressed primary (paged), allocated at the first one */
    SIZE_T staging_len;
    volatile LONG64 n_latch, n_tick, n_vsync, n_copy, n_drop, n_guard, n_guard_hit, n_guard_late, n_mpo3, n_mpo3_null, n_mpo3_none, n_mpo3_refused;
    volatile LONG logged_drop, logged_copy, logged_route, logged_svsa;
};

struct agx_wext {
    AGX_WDISP *d;
    struct agx_xdisp xd;
    struct wx_src src[WX_N];
    unsigned copy_forced;             /* DisplayExtCopy */
    unsigned hz_max;                  /* DisplayExtHzMax: no refresh above it is offered */
    volatile LONG armed;              /* the ISR may take DISPLAY_EV */
    volatile LONG arm_done;
    volatile LONG stopping;
    volatile LONG ev_pending;         /* the displays to PROBE (bit d): set by the ISR and by the initial scan */
    volatile LONG64 n_isr, n_isr_claimed, n_dpc, n_probe;
    KEVENT work_ev, stop_ev;
    PKTHREAD worker;
};

/* ---- helpers --------------------------------------------------------------------------------------------------------------------------------------------------------------------- */

static uint64_t wx_now_us(void)
{
    return KeQueryInterruptTime() / 10u; /* 100 ns units */
}

static LONGLONG wx_qpc(void)
{
    return KeQueryPerformanceCounter(NULL).QuadPart;
}

static KIRQL wx_lock(struct wx_src *s)
{
    KIRQL old;

    KeRaiseIrql(HIGH_LEVEL, &old);
    while (InterlockedCompareExchange(&s->latch, 1, 0) != 0)
        YieldProcessor();
    return old;
}

static void wx_unlock(struct wx_src *s, KIRQL old)
{
    InterlockedExchange(&s->latch, 0);
    KeLowerIrql(old);
}

static struct wx_src *wx_src_of(struct agx_wext *x, uint32_t id)
{
    return (x != NULL && id >= 1u && id <= WX_N) ? &x->src[id - 1u] : NULL;
}

/* the flip service call of display d: x1 = op | d << 16 */
static int64_t wx_call(uint32_t d, uint32_t op, const uint64_t a[5], uint64_t r[6])
{
    return agx_wflip_call(agx_dflip_x1(op, d), a, r);
}

/* the EDID_CHUNK fetch of core/agx_xdisp.c over the flip service */
static int64_t wx_edid_call(void *ctx, uint32_t op, uint32_t d, const uint64_t a[5], uint64_t r[6])
{
    UNREFERENCED_PARAMETER(ctx);
    return wx_call(d, op, a, r);
}

static int64_t wx_ff_call(void *ctx, uint32_t op, const uint64_t a[5], uint64_t r[6])
{
    UNREFERENCED_PARAMETER(ctx);
    return agx_wflip_call(op, a, r); /* agx_fflip already put op | disp << 16 in op */
}

/* wait on an event for at most ms (a poll interval of a bounded wait, never a fixed pause): TRUE when the event was signalled */
static BOOLEAN wx_wait_ms(PKEVENT ev, LONG ms)
{
    LARGE_INTEGER to;

    to.QuadPart = -(LONGLONG)ms * 10000;
    return KeWaitForSingleObject(ev, Executive, KernelMode, FALSE, &to) == STATUS_WAIT_0 ? TRUE : FALSE;
}

/* ---- the home buffer ------------------------------------------------------------------------------------------------------------------------------------------------------------ */

/* MAP / UNMAP of one slot of display d, BUSY asked again with the same arguments until AGX_WEXT_MAP_CEIL_US (the stop event ends the wait early). x0 of the last answer. */
static int64_t wx_slot_call(struct agx_wext *x, uint32_t d, uint32_t op, const uint64_t a[5], uint64_t r[6], uint64_t *us, BOOLEAN stoppable)
{
    const uint64_t t0 = wx_now_us();
    int64_t x0;

    for (;;) {
        x0 = wx_call(d, op, a, r);
        if (x0 != AGX_DFLIP_E_BUSY)
            break;
        if (wx_now_us() - t0 > AGX_WEXT_MAP_CEIL_US)
            break;
        if (stoppable) {
            if (wx_wait_ms(&x->stop_ev, 1))
                break;
        } else {
            LARGE_INTEGER ms;

            ms.QuadPart = -10000; /* the poll interval of a wait that is bounded by AGX_WEXT_MAP_CEIL_US (EL2 has no completion event for a tick job) */
            (void)KeDelayExecutionThread(KernelMode, FALSE, &ms);
        }
    }
    if (us)
        *us = wx_now_us() - t0;
    return x0;
}

/* UNMAP slot 7, then free the buffer only when it returned OK; else the buffer stays (a DCP may scan it) */
static void wx_home_release(struct wx_src *s, const char *why)
{
    AGX_WDISP *d = s->x->d;
    uint64_t a[5] = {AGX_DFLIP_HOME_SLOT, 0, 0, 0, 0}, r[6], us = 0;
    int64_t x0;

    if (s->home.alloc == NULL)
        return;
    if (s->home_mapped) {
        x0 = wx_slot_call(s->x, s->d, AGX_DFLIP_OP_UNMAP, a, r, &us, FALSE);
        if (x0 != 0) {
            agx_log(d->log, "xdisp: d=%u home kept (EL2 may scan it): UNMAP 7 -> %lld (%s) after %llu us (%s)\n", s->d, (long long)x0, agx_dflip_err_name(x0), (unsigned long long)us, why);
            return;
        }
        s->home_mapped = FALSE;
    }
    agx_log(d->log, "xdisp: d=%u home freed (%s)\n", s->d, why);
    agx_wflip_buf_free(&s->home);
}

/* allocate (if needed) and MAP the home buffer of a display whose mode is w x h. TRUE: slot 7 is mapped. */
static BOOLEAN wx_home_map(struct wx_src *s, uint32_t w, uint32_t h)
{
    AGX_WDISP *d = s->x->d;
    uint32_t stride;
    uint64_t bytes, a[5], r[6], us = 0;
    int64_t x0;

    if (!agx_xdisp_home_geometry(w, h, &stride, &bytes)) {
        agx_log(d->log, "xdisp: d=%u no home geometry for %ux%u\n", s->d, w, h);
        return FALSE;
    }
    if (s->home.alloc != NULL && (s->home.bytes != bytes || s->home_stride != stride)) {
        wx_home_release(s, "geometry changed");
        if (s->home.alloc != NULL)
            return FALSE; /* still mapped: this display cannot take another mode now */
    }
    if (s->home.alloc == NULL) {
        NTSTATUS st = agx_wflip_buf_alloc(&s->home, bytes);

        if (!NT_SUCCESS(st)) {
            agx_log(d->log, "xdisp: d=%u home buffer: contiguous %llu bytes failed 0x%08x\n", s->d, (unsigned long long)bytes, (unsigned)st);
            return FALSE;
        }
        RtlZeroMemory(s->home.va, (SIZE_T)bytes); /* black */
        s->home_stride = stride;
    }
    agx_wflip_stores_done();
    if (s->home_mapped)
        return TRUE; /* kept from an earlier connect */
    a[0] = AGX_DFLIP_HOME_SLOT;
    a[1] = s->home.pa;
    a[2] = s->home.bytes;
    a[3] = stride;
    a[4] = 0;
    x0 = wx_slot_call(s->x, s->d, AGX_DFLIP_OP_MAP, a, r, &us, TRUE);
    if (x0 != 0) {
        agx_log(d->log, "xdisp: d=%u home MAP 7 pa 0x%llx bytes 0x%llx stride %u -> %lld (%s) after %llu us\n", s->d, (unsigned long long)s->home.pa, (unsigned long long)s->home.bytes, stride,
                (long long)x0, agx_dflip_err_name(x0), (unsigned long long)us);
        wx_home_release(s, "MAP failed");
        return FALSE;
    }
    s->home_mapped = TRUE;
    agx_log(d->log, "xdisp: d=%u home mapped pa 0x%llx bytes 0x%llx stride %u IOVA 0x%llx after %llu us\n", s->d, (unsigned long long)s->home.pa, (unsigned long long)s->home.bytes, stride,
            (unsigned long long)r[0], (unsigned long long)us);
    return TRUE;
}

/* ---- the flip thread of a source ------------------------------------------------------------------------------------------------------------------------------------------------ */

static void wx_before_show(void *ctx, uint64_t pa, uint64_t bytes, uint32_t why)
{
    struct wx_src *s = (struct wx_src *)ctx;
    AGX_WDISP *d = s->x->d;
    void *va;

    UNREFERENCED_PARAMETER(why);
    if (d->ops.settle)
        d->ops.settle(d->ops.ctx);
    va = d->ops.pa_va ? d->ops.pa_va(d->ops.ctx, pa, bytes) : NULL;
    if (va != NULL && bytes <= 0xffffffffull)
        KeInvalidateRangeAllCaches(va, (ULONG)bytes);
    KeMemoryBarrier();
}

static EXT_CALLBACK wx_tick;
static VOID wx_tick(PEX_TIMER Timer, PVOID Context)
{
    struct wx_src *s = (struct wx_src *)Context;
    uint64_t due, k;
    uint32_t skipped = 0;

    (void)KeSetEvent(&s->tick_ev, IO_NO_INCREMENT, FALSE);
    if (s->tick_stop)
        return;
    k = s->tick_k;
    due = agx_dflip_tick_next(agx_dflip_ticks_100ns((uint64_t)(wx_qpc() - s->t0_qpc), (uint64_t)s->qpf), s->tick_anchor, s->ff.hz, &k, &skipped);
    s->tick_k = k;
    (void)ExSetTimer(Timer, -(LONGLONG)due, 0, NULL);
}

static KDEFERRED_ROUTINE wx_wake_dpc;
static VOID wx_wake_dpc(PKDPC Dpc, PVOID Ctx, PVOID A1, PVOID A2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(A1);
    UNREFERENCED_PARAMETER(A2);
    (void)KeSetEvent(&((struct wx_src *)Ctx)->wake_ev, IO_NO_INCREMENT, FALSE);
}

/* the CRTC_VSYNC of this source, at DIRQL inside DxgkCbSynchronizeExecution: the target id is the source's (child n = target n = source n) */
static BOOLEAN wx_vsync_thunk(PVOID ctx)
{
    struct wx_src *s = (struct wx_src *)ctx;
    AGX_WDISP *d = s->x->d;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n;
    DXGK_MULTIPLANE_OVERLAY_VSYNC_INFO2 vi;

    RtlZeroMemory(&n, sizeof n);
    if (s->mpo3_seen && d->cfg2b.mpo3_vsync) {
        RtlZeroMemory(&vi, sizeof vi);
        vi.LayerIndex = 0;
        vi.PresentId = s->shown_pid;
        n.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2;
        n.CrtcVsyncWithMultiPlaneOverlay2.VidPnTargetId = s->d;
        n.CrtcVsyncWithMultiPlaneOverlay2.MultiPlaneOverlayVsyncInfoCount = 1;
        n.CrtcVsyncWithMultiPlaneOverlay2.pMultiPlaneOverlayVsyncInfo = &vi;
    } else {
        n.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
        n.CrtcVsync.VidPnTargetId = s->d;
        n.CrtcVsync.PhysicalAddress.QuadPart = s->shown_addr;
    }
    d->dxgk->DxgkCbNotifyInterrupt(d->dxgk->DeviceHandle, &n);
    d->dxgk->DxgkCbQueueDpc(d->dxgk->DeviceHandle);
    return TRUE;
}

static void wx_resolve(struct wx_src *s, HANDLE h, UINT seg, LONGLONG addr, LONG64 fence, struct agx_fflip_frame *f)
{
    AGX_WDISP *d = s->x->d;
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
    if (s->x->copy_forced)
        f->pa_ok = 0; /* DisplayExtCopy 1: no frame is scanned as it is: agx_fflip_eligible refuses it and the route is the home buffer */
}

static void wx_home_black(struct wx_src *s)
{
    if (s->home.va != NULL) {
        RtlZeroMemory(s->home.va, (SIZE_T)s->home.bytes);
        agx_wflip_stores_done();
    }
}

/* a boot-route frame into the home buffer (the display scans the home buffer: SHOW 0xff). Linear and compressed primaries as the 2A copy (core/agx_disp.c). */
static void wx_copy(struct wx_src *s, const struct agx_fflip_frame *f)
{
    AGX_WDISP *d = s->x->d;
    struct agx_disp_plan plan;
    const char *why = "";
    UCHAR *src;

    if (s->home.va == NULL || !f->desc_ok) {
        why = "no home buffer or no description of the allocation";
        goto drop;
    }
    if (agx_disp_plan_make(&plan, &f->desc, f->bytes, s->w, s->h, &why) != AGX_OK)
        goto drop;
    if (plan.how == AGX_DISP_COPY_DECODE && (s->staging == NULL || s->staging_len < plan.staging)) {
        if (s->staging == NULL) {
            s->staging_len = (SIZE_T)s->w * s->h * 4u;
            s->staging = (UCHAR *)ExAllocatePool2(POOL_FLAG_PAGED, s->staging_len, WX_TAG);
        }
        if (s->staging == NULL || s->staging_len < plan.staging) {
            s->staging_len = 0;
            why = "compressed primary and no staging buffer";
            goto drop;
        }
    }
    src = (UCHAR *)d->ops.seg_ptr(d->ops.ctx, f->seg, (UINT64)f->addr, plan.span);
    if (src == NULL) {
        why = "the address is not inside segment 1's CPU mapping";
        goto drop;
    }
    if (plan.span <= 0xffffffffull)
        KeInvalidateRangeAllCaches(src, (ULONG)plan.span); /* the GPU wrote DRAM; the segment mapping is cached */
    if (agx_disp_scanout(&plan, src, plan.span, s->home.va, s->home_stride, s->staging, s->staging_len, NULL) != AGX_OK) {
        why = "scan-out copy refused (decode or length)";
        goto drop;
    }
    agx_wflip_stores_done();
    InterlockedIncrement64(&s->n_copy);
    if (InterlockedIncrement(&s->logged_copy) <= 4)
        agx_log(d->log, "xdisp: d=%u copy: frame %p %ux%u fmt %u %s -> home (%ux%u copied)\n", s->d, f->h, plan.sw, plan.sh, f->desc.format,
                plan.how == AGX_DISP_COPY_DECODE ? "compressed, decoded" : "linear", plan.cw, plan.ch);
    return;
drop:
    InterlockedIncrement64(&s->n_drop);
    if (InterlockedIncrement(&s->logged_drop) <= WX_LOGS)
        agx_log(d->log, "xdisp: d=%u frame %p seg %u addr 0x%llx not copied: %s\n", s->d, f->h, f->seg, (unsigned long long)f->addr, why);
}

static void wx_publish(struct wx_src *s)
{
    struct agx_fflip_win w;
    KIRQL old;

    agx_fflip_window(&s->ff, &w);
    old = wx_lock(s);
    s->win = w;
    wx_unlock(s, old);
}

static KSTART_ROUTINE wx_flip_thread;
static VOID wx_flip_thread(PVOID ctx)
{
    struct wx_src *s = (struct wx_src *)ctx;
    AGX_WDISP *d = s->x->d;
    PVOID objs[3] = {&s->tick_ev, &s->wake_ev, &s->stop_ev};
    BOOLEAN repoll = FALSE;

    KeSetPriorityThread(KeGetCurrentThread(), WX_PRIO);
    for (;;) {
        LARGE_INTEGER to;
        NTSTATUS st;
        BOOLEAN tick, take = FALSE, take_null = FALSE, g_take = FALSE, g_destroy = FALSE, black = FALSE;
        LONGLONG null_addr = 0, addr = 0;
        UINT64 null_pid = 0, pid = 0, g_pa = 0, g_bytes = 0, q = 0, done = 0;
        UINT lflags = 0, seg = 0;
        int g_kind = 0;
        HANDLE g_h = NULL, h = NULL;
        const char *g_why = "";
        LONG64 fence = 0;
        uint64_t now;
        struct agx_fflip_out o;
        KIRQL old;

        to.QuadPart = -(LONGLONG)(repoll ? 1 : WX_IDLE_MS) * 10000;
        st = KeWaitForMultipleObjects(3, objs, WaitAny, Executive, KernelMode, FALSE, &to, NULL);
        if (st == STATUS_WAIT_2 || s->stop)
            break;
        tick = st == STATUS_WAIT_0 ? TRUE : FALSE;
        now = wx_now_us();
        if (tick) {
            InterlockedExchange64(&s->t_vsync_us, (LONG64)now);
            InterlockedIncrement64(&s->n_tick);
        }
        old = wx_lock(s);
        if (s->pend_null) {
            take_null = TRUE;
            null_addr = s->pend_null_addr;
            null_pid = s->pend_null_pid;
            s->pend_null = 0;
        }
        if (s->pend_valid) {
            h = s->pend_h;
            seg = s->pend_seg;
            addr = s->pend_addr;
            fence = s->pend_fence;
            pid = s->pend_pid;
            s->pend_valid = 0;
            take = TRUE;
        }
        lflags = s->pend_flags;
        if (s->g_req && !s->g_active) {
            g_take = TRUE;
            g_kind = s->g_kind;
            g_h = s->g_h;
            g_pa = s->g_pa;
            g_bytes = s->g_bytes;
            g_why = s->g_why;
            g_destroy = s->g_destroy;
            s->g_req = 0;
        }
        wx_unlock(s, old);
        if (take_null) {
            agx_log(d->log, "xdisp: d=%u SetVidPnSourceAddress NULL (addr 0x%llx pid %llu): the display leaves the primary (home, black)\n", s->d, (unsigned long long)null_addr,
                    (unsigned long long)null_pid);
            agx_fflip_null_pid(&s->ff, null_addr, null_pid, now);
            InterlockedExchange(&s->blank_force, 1);
        }
        if (take) {
            struct agx_fflip_frame f;
            enum agx_fflip_route r;

            wx_resolve(s, h, seg, addr, fence, &f);
            f.pid = pid;
            r = agx_fflip_frame_in(&s->ff, &f, now);
            if (InterlockedIncrement(&s->logged_svsa) <= 8) {
                const char *why2 = "";
                uint64_t mb2;

                if (r == AGX_FFLIP_ROUTE_BOOT)
                    (void)agx_fflip_eligible(&f, s->ff.w, s->ff.h, &mb2, &why2);
                agx_log(d->log, "xdisp: d=%u SVSA alloc %p seg %u addr 0x%llx flags 0x%x pa 0x%llx (%u) %ux%u fmt %u layout %u pitch %u -> %s%s%s\n", s->d, h, seg, (unsigned long long)addr, lflags,
                        (unsigned long long)f.pa, (unsigned)f.pa_ok, f.desc.width, f.desc.height, f.desc.format, f.desc.layout, f.desc.pitch_bytes,
                        r == AGX_FFLIP_ROUTE_SLOT ? "route slot (zero copy)" : "route copy (home buffer)", *why2 ? ": " : "", why2);
            }
        }
        if (InterlockedExchange(&s->vis_off, 0)) {
            (void)agx_fflip_to_boot(&s->ff, now);
            black = TRUE; /* the source went dark: the home buffer the display now scans is filled black */
        }
        if (InterlockedExchange(&s->vis_on, 0) && s->ff.shown_valid && !s->ff.pend && !s->ff.leave && s->ff.shown_frame.h != NULL)
            (void)agx_fflip_frame_in(&s->ff, &s->ff.shown_frame, now);
        if (g_take) {
            struct agx_fflip_win w;
            BOOLEAN hit;

            agx_fflip_window(&s->ff, &w);
            hit = agx_fflip_win_hit(&w, g_kind, g_h, (uint64_t)g_pa, (uint64_t)g_bytes) ? TRUE : FALSE;
            if (hit)
                agx_fflip_leave(&s->ff, g_h, (uint64_t)g_pa, (uint64_t)g_bytes, g_why, now);
            if (g_destroy)
                agx_fflip_forget(&s->ff, g_h);
            if (hit) {
                agx_log(d->log, "xdisp: d=%u scan guard: %s alloc %p pa 0x%llx +0x%llx touches what the display scans: it leaves it (home)\n", s->d, g_why, g_h, (unsigned long long)g_pa,
                        (unsigned long long)g_bytes);
                InterlockedIncrement64(&s->n_guard_hit);
                s->g_active = TRUE;
                s->g_t0_us = now;
            } else {
                wx_publish(s);
                (void)KeSetEvent(&s->guard_ev, IO_NO_INCREMENT, FALSE);
            }
        }
        if (d->ops.render_fence)
            d->ops.render_fence(d->ops.ctx, &q, &done);
        agx_fflip_run(&s->ff, now, d->cfg2b.fence ? done : ~0ull, &o);
        if (s->g_active && agx_fflip_left(&s->ff)) {
            s->g_active = FALSE;
            agx_log(d->log, "xdisp: d=%u scan guard: the display left in %llu us\n", s->d, (unsigned long long)(now - s->g_t0_us));
            wx_publish(s);
            (void)KeSetEvent(&s->guard_ev, IO_NO_INCREMENT, FALSE);
        }
        wx_publish(s);
        repoll = o.repoll ? TRUE : FALSE;
        if (o.went_off)
            agx_log(d->log, "xdisp: d=%u 2B off: %s (x0 %lld %s, err 0x%x): flips go to the home buffer\n", s->d, s->ff.off_why, (long long)s->ff.off_x0, agx_dflip_err_name(s->ff.off_x0),
                    (unsigned)s->ff.off_err);
        if (o.copy)
            wx_copy(s, &o.copy_frame);
        if (InterlockedExchange(&s->blank_force, 0))
            black = TRUE;
        if (black)
            wx_home_black(s);
        if (tick) {
            if (o.report_valid) {
                s->shown_addr = o.report_addr;
                s->shown_pid = o.report_pid;
            }
            if (d->vsync_on) {
                BOOLEAN ret = FALSE;

                if (NT_SUCCESS(d->dxgk->DxgkCbSynchronizeExecution(d->dxgk->DeviceHandle, wx_vsync_thunk, s, 0, &ret)))
                    InterlockedIncrement64(&s->n_vsync);
            }
            agx_fflip_reported(&s->ff, now);
            {
                const struct agx_fflip *m = &s->ff;
                uint64_t sig = m->n_frames + m->n_done * 3u + m->n_copy * 7u + (m->live ? 0u : 1u) + m->n_leave * 11u;

                if (agx_dflip_health_due(now, s->t_start_us, s->t_health_us, sig != s->health_sig)) {
                    s->health_sig = sig;
                    s->t_health_us = now;
                    {
                        struct agx_dflip_pace pp;
                        char ln[160];
                        KIRQL o2 = wx_lock(s);

                        pp = s->pp;
                        wx_unlock(s, o2);
                        (void)agx_dflip_pace_line(ln, sizeof ln, "present-present", &pp);
                        agx_log(d->log, "xdisp: d=%u PERF flip: %s%s (x0 %lld err 0x%x), SHOW->displayed n %u mean %llu max %u us, latch->reported n %u mean %llu max %u us; %s\n", s->d, m->live ? "live" : "OFF: ", m->live ? "" : (m->off_why ? m->off_why : "?"), (long long)m->off_x0, (unsigned)m->off_err, m->lat.n,
                                (unsigned long long)(m->lat.n ? m->lat.sum_us / m->lat.n : 0), m->lat.max_us, m->rep.n, (unsigned long long)(m->rep.n ? m->rep.sum_us / m->rep.n : 0), m->rep.max_us, ln);
                    }
                    agx_log(d->log, "xdisp: d=%u 2B %s: frames %llu flips %llu done %llu home %llu copies %llu maps %llu busy %llu map-busy %llu refused %llu, panel 0x%x, vsyncs %lld, ticks %lld, guard %lld hit %lld late %lld\n",
                            s->d, m->live ? "live" : "off", (unsigned long long)m->n_frames, (unsigned long long)m->n_flips, (unsigned long long)m->n_done, (unsigned long long)m->n_boot,
                            (unsigned long long)s->n_copy, (unsigned long long)m->n_maps, (unsigned long long)m->n_busy, (unsigned long long)m->n_map_busy, (unsigned long long)m->n_map_refused,
                            (unsigned)m->panel, (long long)s->n_vsync, (long long)s->n_tick, (long long)s->n_guard, (long long)s->n_guard_hit, (long long)s->n_guard_late);
                }
            }
        }
    }
    InterlockedExchange(&s->guard_on, 0);
    (void)KeSetEvent(&s->guard_ev, IO_NO_INCREMENT, FALSE); /* a requester never waits on a thread that is gone */
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* the thread, timer and events of a source whose flip machine is initialised. FALSE = nothing left running. */
static BOOLEAN wx_thread_start(struct wx_src *s)
{
    LARGE_INTEGER f;
    HANDLE th;
    NTSTATUS st;
    uint64_t now100;

    KeInitializeEvent(&s->tick_ev, SynchronizationEvent, FALSE);
    KeInitializeEvent(&s->wake_ev, SynchronizationEvent, FALSE);
    KeInitializeEvent(&s->stop_ev, NotificationEvent, FALSE);
    KeInitializeEvent(&s->guard_ev, NotificationEvent, FALSE);
    ExInitializeFastMutex(&s->guard_mx);
    KeInitializeDpc(&s->wake_dpc, wx_wake_dpc, s);
    s->stop = 0;
    s->tick_stop = 0;
    s->timer_res = ExSetTimerResolution(10000, TRUE);
    s->tmr = ExAllocateTimer(wx_tick, s, EX_TIMER_HIGH_RESOLUTION);
    if (s->tmr == NULL) {
        (void)ExSetTimerResolution(0, FALSE);
        s->timer_res = 0;
        return FALSE;
    }
    (void)KeQueryPerformanceCounter(&f);
    s->qpf = f.QuadPart;
    s->t0_qpc = wx_qpc();
    now100 = agx_dflip_ticks_100ns((uint64_t)(wx_qpc() - s->t0_qpc), (uint64_t)s->qpf);
    s->tick_anchor = now100 + agx_dflip_period_100ns(s->ff.hz);
    s->tick_k = 0;
    st = PsCreateSystemThread(&th, THREAD_ALL_ACCESS, NULL, NULL, NULL, wx_flip_thread, s);
    if (!NT_SUCCESS(st)) {
        s->tick_stop = 1;
        (void)ExDeleteTimer(s->tmr, TRUE, TRUE, NULL);
        s->tmr = NULL;
        (void)ExSetTimerResolution(0, FALSE);
        s->timer_res = 0;
        return FALSE;
    }
    (void)ObReferenceObjectByHandle(th, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&s->thread, NULL);
    ZwClose(th);
    s->t_start_us = wx_now_us();
    InterlockedExchange(&s->guard_on, 1);
    InterlockedExchange64(&s->t_vsync_us, (LONG64)s->t_start_us);
    (void)ExSetTimer(s->tmr, -(LONGLONG)agx_dflip_period_100ns(s->ff.hz), 0, NULL);
    return TRUE;
}

/* end the thread (bounded), the timer and the resolution. A thread that does not end is left (and logged): its source stays allocated. */
static void wx_thread_stop(struct wx_src *s)
{
    AGX_WDISP *d = s->x->d;

    if (s->tmr) {
        InterlockedExchange(&s->tick_stop, 1);
        (void)ExDeleteTimer(s->tmr, TRUE, TRUE, NULL);
        s->tmr = NULL;
    }
    if (s->timer_res) {
        (void)ExSetTimerResolution(0, FALSE);
        s->timer_res = 0;
    }
    if (s->thread) {
        LARGE_INTEGER to;

        InterlockedExchange(&s->stop, 1);
        (void)KeSetEvent(&s->stop_ev, IO_NO_INCREMENT, FALSE);
        to.QuadPart = -(LONGLONG)AGX_WEXT_THREAD_JOIN_MS * 10000;
        if (KeWaitForSingleObject(s->thread, Executive, KernelMode, FALSE, &to) == STATUS_TIMEOUT) {
            agx_log(d->log, "xdisp: d=%u flip thread did not end in %u ms: left running\n", s->d, AGX_WEXT_THREAD_JOIN_MS);
            return;
        }
        ObDereferenceObject(s->thread);
        s->thread = NULL;
    }
    InterlockedExchange(&s->guard_on, 0);
}

/* the flip machine of a source ends: the display back on home (bounded), every slot unmapped; a slot the service keeps pins segment 1 */
static void wx_fflip_end(struct wx_src *s)
{
    AGX_WDISP *d = s->x->d;
    uint32_t kept;
    int i;

    if (s->ff.nslots == 0)
        return;
    for (i = 0; i < AGX_WEXT_STOP_MS; i++) {
        LARGE_INTEGER ms;
        int64_t x0 = s->ff.live ? agx_fflip_to_boot(&s->ff, wx_now_us()) : 0;

        (void)agx_fflip_poll(&s->ff);
        if (s->ff.panel == AGX_DFLIP_SLOT_BOOT && (!s->ff.infl || agx_dflip_seq_ge(s->ff.seq_done, s->ff.infl_seq)))
            break;
        if (x0 != 0 && x0 != AGX_DFLIP_E_BUSY)
            break; /* a display that is gone answers at once: nothing to wait for */
        ms.QuadPart = -10000;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &ms); /* poll interval inside the AGX_WEXT_STOP_MS failure bound, as agx_wdisp_ff_stop */
    }
    kept = agx_fflip_unmap_all(&s->ff);
    if (kept)
        d->seg_keep = TRUE;
    agx_log(d->log, "xdisp: d=%u 2B stop: panel 0x%x, frames %llu flips %llu done %llu home %llu copies %llu maps %llu unmaps %llu; %u slot(s) still mapped%s\n", s->d, (unsigned)s->ff.panel,
            (unsigned long long)s->ff.n_frames, (unsigned long long)s->ff.n_flips, (unsigned long long)s->ff.n_done, (unsigned long long)s->ff.n_boot, (unsigned long long)s->n_copy,
            (unsigned long long)s->ff.n_maps, (unsigned long long)s->ff.n_unmaps, kept, kept ? ": segment 1 is kept (never freed while a display coprocessor may read it)" : "");
    s->ff.live = 0;
    s->ff.nslots = 0;
}

/* ---- connect / disconnect (the worker) -------------------------------------------------------------------------------------------------------------------------------------- */

static void wx_indicate(struct wx_src *s, BOOLEAN connected)
{
    AGX_WDISP *d = s->x->d;
    DXGK_CHILD_STATUS cs;
    NTSTATUS st;

    if (s->reported == connected)
        return;
    RtlZeroMemory(&cs, sizeof cs);
    cs.Type = StatusConnection;
    cs.ChildUid = s->d;
    cs.HotPlug.Connected = connected;
    st = d->dxgk->DxgkCbIndicateChildStatus(d->dxgk->DeviceHandle, &cs);
    agx_log(d->log, "xdisp: d=%u child %s -> 0x%08lx\n", s->d, connected ? "connected" : "disconnected", (unsigned long)st);
    s->reported = connected;
}

/* the display is usable: home mapped, flip machine, thread. Idempotent. */
static void wx_up(struct wx_src *s, const struct agx_xdisp_child *c)
{
    AGX_WDISP *d = s->x->d;
    const struct agx_fflip_ops fo = {s, wx_ff_call, wx_before_show};
    const char *why = "";

    if (s->live || !c->mode_offered)
        return;
    s->w = c->w;
    s->h = c->h;
    s->hz = c->hz;
    /* the real EDID of the sink (read by the DCP, served by EL2 only in a lab image: OB_DCPX_EDID) without its tile block; else, or when it does not build, the synthetic one block */
    {
        uint8_t real[AGX_XDISP_EDID_MAX];
        uint32_t rl = 0, bl = 0;

        s->edid_len = 0;
        if (agx_xdisp_edid_fetch(wx_edid_call, NULL, s->d, real, &rl) && agx_xdisp_edid_from_real(real, rl, s->d, s->edid, &bl)) {
            s->edid_len = bl;
            agx_log(d->log, "xdisp: d=%u EDID: the sink's own, %lu block(s) from %lu read\n", s->d, (unsigned long)(bl / 128u), (unsigned long)(rl / 128u));
        } else if (agx_xdisp_edid(s->edid, s->d, c->w, c->h, c->hz)) {
            s->edid_len = AGX_XDISP_EDID_BYTES;
            agx_log(d->log, "xdisp: d=%u EDID: synthetic, 1 block (no usable real EDID)\n", s->d);
        }
        s->edid_ok = s->edid_len != 0 ? TRUE : FALSE;
    }
    (void)agx_xdisp_timing(&s->tim, c->w, c->h, c->hz);
    if (agx_xdisp_hz_fetch(wx_edid_call, NULL, s->d, c->w, c->h, c->hz, &s->hzl)) {
        uint32_t k, n = 0;

        for (k = 0; k < s->hzl.n; k++) /* DisplayExtHzMax: 120 needs two pipes, not served yet; the SET rate always stays */
            if (s->hzl.hz[k] <= s->x->hz_max || s->hzl.hz[k] == c->hz)
                s->hzl.hz[n++] = s->hzl.hz[k];
        s->hzl.n = n;
        agx_log(d->log, "xdisp: d=%u refresh rates offered for %ux%u (the sink's list, whole Hz): n=%u %u %u %u %u\n", s->d, c->w, c->h, s->hzl.n, s->hzl.hz[0], s->hzl.hz[1], s->hzl.hz[2],
                s->hzl.hz[3]);
    }
    if (!wx_home_map(s, s->w, s->h))
        return;
    wx_home_black(s);
    if (agx_fflip_init_disp(&s->ff, &fo, s->d, s->w, s->h, 0, 0, d->cfg2b.fence ? 1 : 0, 0, &why) != AGX_OK) {
        agx_log(d->log, "xdisp: d=%u no flip machine (%s): the display stays without a mode\n", s->d, why);
        return;
    }
    if (!wx_thread_start(s)) {
        agx_log(d->log, "xdisp: d=%u flip thread / timer not started\n", s->d);
        (void)agx_fflip_to_boot(&s->ff, wx_now_us());
        s->ff.live = 0;
        return;
    }
    if (s->x->copy_forced) /* no frame is ever scanned as it is, so no swap would show the home buffer the copies fill */
        agx_log(d->log, "xdisp: d=%u show home -> 0x%llx\n", s->d, (unsigned long long)agx_fflip_show_home(&s->ff, wx_now_us()));
    InterlockedExchange(&s->live, 1);
    agx_log(d->log, "xdisp: d=%u route %s: %ux%u at %u Hz, gate %u us, DisplayExtCopy %u\n", s->d, s->x->copy_forced ? "copy" : "slot (zero copy) or copy", s->w, s->h, s->ff.hz, s->ff.gate_us, s->x->copy_forced);
}

/* the display is gone or its mode changed: stop flipping, SHOW home, UNMAP 0..6, UNMAP 7 only if allowed */
static void wx_down(struct wx_src *s, const char *why)
{
    if (!s->live && s->thread == NULL && s->ff.nslots == 0 && s->home.alloc == NULL)
        return;
    InterlockedExchange(&s->live, 0);
    wx_thread_stop(s);
    if (s->thread != NULL)
        return; /* a thread that did not end still uses the machine: nothing more is touched */
    wx_fflip_end(s);
    if (s->staging != NULL) {
        ExFreePoolWithTag(s->staging, WX_TAG);
        s->staging = NULL;
        s->staging_len = 0;
    }
    wx_home_release(s, why);
}

static void wx_act(struct agx_wext *x, uint32_t dsp, const struct agx_xdisp_act *act)
{
    AGX_WDISP *d = x->d;
    struct wx_src *s = wx_src_of(x, dsp);
    const struct agx_xdisp_child *c = agx_xdisp_child(&x->xd, dsp);
    char line[160];

    if (s == NULL || c == NULL)
        return;
    if (agx_xdisp_log_line(act, line, sizeof line))
        agx_log(d->log, "%s\n", line);
    if (act->disconnect || (act->mode_changed && s->live)) {
        wx_down(s, act->disconnect ? "disconnect" : "mode changed");
        if (!c->connected || !c->mode_offered)
            wx_indicate(s, FALSE);
    }
    if (c->connected && c->mode_offered) {
        wx_up(s, c);
        if (s->live)
            wx_indicate(s, TRUE);
    }
    if (act->set_mode) {
        uint64_t a[5], r[6];
        struct agx_xdisp_act a2;
        int64_t x0;
        _Bool started = 0;
        uint64_t now = wx_now_us();

        agx_dflip_set_mode_args(act->set_w, act->set_h, act->set_hz, a);
        x0 = wx_call(dsp, AGX_DFLIP_OP_SET_MODE, a, r);
        (void)agx_dflip_set_mode_decode(x0, r, &started);
        agx_xdisp_set_mode_result(&x->xd, dsp, x0, started, now, &a2);
        if (agx_xdisp_log_line(&a2, line, sizeof line))
            agx_log(d->log, "%s\n", line);
        agx_log(d->log, "xdisp: d=%u SET_MODE %ux%u@%u -> %lld (%s) started %u\n", dsp, act->set_w, act->set_h, act->set_hz, (long long)x0, agx_dflip_err_name(x0), (unsigned)started);
    }
}

/* PROBE(d) and what follows from it */
static void wx_probe(struct agx_wext *x, uint32_t dsp)
{
    uint64_t r[6];
    struct agx_dflip_xprobe p;
    struct agx_xdisp_act act;
    int64_t x0 = wx_call(dsp, AGX_DFLIP_OP_PROBE, NULL, r);
    _Bool have = agx_dflip_xprobe_decode(x0, r, &p) == AGX_OK;

    InterlockedIncrement64(&x->n_probe);
    agx_xdisp_update(&x->xd, dsp, have ? &p : NULL, wx_now_us(), &act);
    wx_act(x, dsp, &act);
}

/* the displays whose SET_MODE wait has no end yet: the shortest time left to the ceiling, in ms (0 = none waits) */
static LONG wx_set_wait_ms(struct agx_wext *x, ULONG *mask)
{
    uint64_t now = wx_now_us(), best = ~0ull;
    uint32_t i;

    *mask = 0;
    for (i = 1; i <= WX_N; i++) {
        const struct agx_xdisp_child *c = agx_xdisp_child(&x->xd, i);
        uint64_t end;

        if (c == NULL || !c->set_pending)
            continue;
        end = c->set_us + AGX_XDISP_SET_CEIL_US;
        *mask |= 1u << i;
        if (end < best)
            best = end;
    }
    if (*mask == 0)
        return 0;
    return best <= now ? 1 : (LONG)((best - now) / 1000u + 1u);
}

static KSTART_ROUTINE wx_worker;
static VOID wx_worker(PVOID ctx)
{
    struct agx_wext *x = (struct agx_wext *)ctx;
    PVOID objs[2] = {&x->work_ev, &x->stop_ev};

    for (;;) {
        LARGE_INTEGER to, *pto = NULL;
        ULONG waiting = 0, mask;
        LONG ms = wx_set_wait_ms(x, &waiting);
        NTSTATUS st;
        uint32_t i;

        if (ms) {
            to.QuadPart = -(LONGLONG)ms * 10000;
            pto = &to;
        }
        st = KeWaitForMultipleObjects(2, objs, WaitAny, Executive, KernelMode, FALSE, pto, NULL);
        if (st == STATUS_WAIT_1 || x->stopping)
            break;
        mask = (ULONG)InterlockedExchange(&x->ev_pending, 0);
        if (st == STATUS_TIMEOUT)
            mask |= waiting; /* the SET_MODE ceiling: update again so it sees the time */
        for (i = 1; i <= WX_N && !x->stopping; i++)
            if (mask & (1u << i))
                wx_probe(x, i);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- start / stop / the interrupt ----------------------------------------------------------------------------------------------------------------------------------------------- */

struct agx_wext *agx_wext_start(AGX_WDISP *d, unsigned copy_forced, unsigned hz_max)
{
    struct agx_wext *x;
    HANDLE th;
    NTSTATUS st;
    unsigned i;

    if (!d->mode3 || !d->ff.live) {
        agx_log(d->log, "xdisp: DisplayExt 1 but no 2B full path (DisplayMode 3 %u, flip service live %u): one source, one child\n", (unsigned)d->mode3, (unsigned)d->ff.live);
        return NULL;
    }
    if (!(d->ff.caps & AGX_DFLIP_CAP_DISPLAYS)) {
        agx_log(d->log, "xdisp: DisplayExt 1 but PROBE(0) caps 0x%x has no CAP_DISPLAYS: the image has no external displays, one source, one child\n", d->ff.caps);
        return NULL;
    }
    x = (struct agx_wext *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof *x, WX_TAG);
    if (x == NULL) {
        agx_log(d->log, "xdisp: no memory for the external displays: one source, one child\n");
        return NULL;
    }
    x->d = d;
    x->copy_forced = copy_forced ? 1u : 0u;
    x->hz_max = hz_max;
    agx_xdisp_init(&x->xd);
    for (i = 0; i < WX_N; i++) {
        x->src[i].x = x;
        x->src[i].d = i + 1u;
    }
    KeInitializeEvent(&x->work_ev, SynchronizationEvent, FALSE);
    KeInitializeEvent(&x->stop_ev, NotificationEvent, FALSE);
    st = PsCreateSystemThread(&th, THREAD_ALL_ACCESS, NULL, NULL, NULL, wx_worker, x);
    if (!NT_SUCCESS(st)) {
        agx_log(d->log, "xdisp: worker thread failed 0x%08x: one source, one child\n", (unsigned)st);
        ExFreePoolWithTag(x, WX_TAG);
        return NULL;
    }
    (void)ObReferenceObjectByHandle(th, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&x->worker, NULL);
    ZwClose(th);
    agx_log(d->log, "xdisp: DisplayExt on: 1 + %u sources / children (CAP_DISPLAYS, caps 0x%x), DisplayExtCopy %u; the display events are armed at the first QueryChildRelations\n", WX_N, d->ff.caps,
            x->copy_forced);
    return x;
}

ULONG agx_wext_extra(const AGX_WDISP *d)
{
    return d->ext != NULL ? WX_N : 0u;
}

/* arm DISPLAY_EV and read every display once (what happened before the arm is in the mask or in PROBE) */
static void wx_arm(struct agx_wext *x)
{
    AGX_WDISP *d = x->d;
    uint64_t a[5], r[6];
    uint32_t mask = 0;
    _Bool armed = 0;
    int64_t x0;

    agx_dflip_ev_args(1, a);
    x0 = wx_call(0, AGX_DFLIP_OP_DISPLAY_EV, a, r);
    (void)agx_dflip_ev_decode(x0, r, &mask, &armed);
    agx_log(d->log, "xdisp: DISPLAY_EV arm -> %lld (%s) mask 0x%x armed %u: initial scan of displays 1..%u\n", (long long)x0, agx_dflip_err_name(x0), (unsigned)mask, (unsigned)armed, WX_N);
    if (x0 == 0)
        InterlockedExchange(&x->armed, 1);
    InterlockedOr(&x->ev_pending, (LONG)(mask | 0x1eu)); /* the mask taken here and all four displays once */
    (void)KeSetEvent(&x->work_ev, IO_NO_INCREMENT, FALSE);
}

static BOOLEAN wx_detach_thunk(PVOID ctx)
{
    AGX_WDISP *d = (AGX_WDISP *)ctx;

    d->ext = NULL;
    return TRUE;
}

void agx_wext_stop(AGX_WDISP *d)
{
    struct agx_wext *x = d->ext;
    BOOLEAN leak = FALSE, ret = FALSE;
    uint32_t i;
    LARGE_INTEGER to;

    if (x == NULL)
        return;
    InterlockedExchange(&x->stopping, 1);
    if (InterlockedExchange(&x->armed, 0)) {
        uint64_t a[5], r[6];

        agx_dflip_ev_args(0, a);
        (void)wx_call(0, AGX_DFLIP_OP_DISPLAY_EV, a, r); /* disarm: EL2 pulses no more */
    }
    /* no ISR or DPC reaches the state after this: the pointer is cleared at DIRQL under the interrupt lock, then the queued DPCs are flushed */
    if (d->dxgk == NULL || d->dxgk->DxgkCbSynchronizeExecution == NULL || !NT_SUCCESS(d->dxgk->DxgkCbSynchronizeExecution(d->dxgk->DeviceHandle, wx_detach_thunk, d, 0, &ret))) {
        d->ext = NULL;
        KeMemoryBarrier();
        leak = TRUE; /* the ISR may still be inside: the state is not freed (logged) */
    }
    KeFlushQueuedDpcs();
    (void)KeSetEvent(&x->stop_ev, IO_NO_INCREMENT, FALSE);
    if (x->worker) {
        to.QuadPart = -(LONGLONG)AGX_WEXT_THREAD_JOIN_MS * 10000;
        if (KeWaitForSingleObject(x->worker, Executive, KernelMode, FALSE, &to) == STATUS_TIMEOUT) {
            agx_log(d->log, "xdisp: worker thread did not end in %u ms: its state is not freed\n", AGX_WEXT_THREAD_JOIN_MS);
            leak = TRUE;
        } else {
            ObDereferenceObject(x->worker);
            x->worker = NULL;
        }
    }
    for (i = 0; i < WX_N; i++)
        wx_down(&x->src[i], "stop");
    agx_log(d->log, "xdisp: stopped: ISR %lld claimed %lld DPC %lld probes %lld%s\n", (long long)x->n_isr, (long long)x->n_isr_claimed, (long long)x->n_dpc, (long long)x->n_probe,
            leak ? "; state kept (something may still use it)" : "");
    for (i = 0; i < WX_N; i++)
        if (x->src[i].thread != NULL || x->src[i].home.alloc != NULL)
            leak = TRUE; /* a thread that did not end, or a home buffer the service may still scan */
    if (!leak)
        ExFreePoolWithTag(x, WX_TAG);
}

BOOLEAN agx_wext_isr(AGX_WDISP *d)
{
    struct agx_wext *x = d->ext;
    uint64_t a[5], r[6];
    uint32_t mask = 0;
    _Bool armed = 0;
    int64_t x0;

    if (x == NULL || !x->armed)
        return FALSE;
    agx_dflip_ev_args(1, a);
    x0 = wx_call(0, AGX_DFLIP_OP_DISPLAY_EV, a, r); /* one trap; takes and clears the mask */
    InterlockedIncrement64(&x->n_isr);
    if (agx_dflip_ev_decode(x0, r, &mask, &armed) != AGX_OK || mask == 0)
        return FALSE;
    InterlockedOr(&x->ev_pending, (LONG)agx_xdisp_ev_probe_mask(mask));
    InterlockedIncrement64(&x->n_isr_claimed);
    return TRUE;
}

void agx_wext_dpc(AGX_WDISP *d)
{
    struct agx_wext *x = d->ext;

    if (x == NULL)
        return;
    InterlockedIncrement64(&x->n_dpc);
    if (x->ev_pending)
        (void)KeSetEvent(&x->work_ev, IO_NO_INCREMENT, FALSE);
}

/* ---- children --------------------------------------------------------------------------------------------------------------------------------------------------------------- */

NTSTATUS agx_wext_query_child_relations(AGX_WDISP *d, PDXGK_CHILD_DESCRIPTOR c, ULONG size)
{
    struct agx_wext *x = d->ext;
    uint32_t i;

    if (x == NULL || !d->on)
        return STATUS_SUCCESS;
    if (c == NULL || size < sizeof(*c) * (WX_N + 2u)) /* children 0..4 and the terminator */
        return STATUS_BUFFER_TOO_SMALL;
    for (i = 1; i <= WX_N; i++) {
        RtlZeroMemory(&c[i], sizeof c[i]);
        c[i].ChildDeviceType = TypeVideoOutput;
        c[i].ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_DISPLAYPORT_EXTERNAL;
        c[i].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
        c[i].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
        c[i].ChildCapabilities.HpdAwareness = HpdAwarenessInterruptible;
        c[i].AcpiUid = 0;
        c[i].ChildUid = i;
    }
    RtlZeroMemory(&c[WX_N + 1u], sizeof c[0]);
    if (InterlockedCompareExchange(&x->arm_done, 1, 0) == 0)
        wx_arm(x);
    return STATUS_SUCCESS;
}

NTSTATUS agx_wext_query_child_status(AGX_WDISP *d, PDXGK_CHILD_STATUS s)
{
    struct wx_src *src = d->ext ? wx_src_of(d->ext, s ? s->ChildUid : 0u) : NULL;
    const struct agx_xdisp_child *c;

    if (src == NULL || !d->on)
        return STATUS_INVALID_PARAMETER;
    c = agx_xdisp_child(&src->x->xd, src->d);
    switch (s->Type) {
    case StatusConnection:
        s->HotPlug.Connected = (c != NULL && c->connected && c->mode_offered) ? TRUE : FALSE;
        return STATUS_SUCCESS;
    case StatusRotation:
        s->Rotation.Angle = 0;
        return STATUS_SUCCESS;
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

NTSTATUS agx_wext_query_device_descriptor(AGX_WDISP *d, ULONG child, PDXGK_DEVICE_DESCRIPTOR desc)
{
    struct wx_src *s = d->ext ? wx_src_of(d->ext, child) : NULL;
    ULONG n;

    if (s == NULL || !d->on || desc == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!s->edid_ok)
        return STATUS_MONITOR_NO_DESCRIPTOR;
    if (desc->DescriptorOffset >= s->edid_len)
        return STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
    n = s->edid_len - desc->DescriptorOffset;
    if (n > desc->DescriptorLength)
        n = desc->DescriptorLength;
    if (desc->DescriptorBuffer == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlCopyMemory(desc->DescriptorBuffer, s->edid + desc->DescriptorOffset, n);
    return STATUS_SUCCESS;
}

/* ---- the VidPN: paths s -> s for s in 0..4 ------------------------------------------------------------------------------------------------------------------------------------ */

#define WX_NSRC (WX_N + 1u)

static NTSTATUS wx_vidpn(const AGX_WDISP *d, D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE **vif)
{
    if (d->dxgk->Size < RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DxgkCbQueryVidPnInterface) || d->dxgk->DxgkCbQueryVidPnInterface == NULL)
        return STATUS_INVALID_PARAMETER;
    return d->dxgk->DxgkCbQueryVidPnInterface(h, DXGK_VIDPN_INTERFACE_VERSION_V1, vif);
}

static BOOLEAN wx_scaling_ok(D3DKMDT_VIDPN_PRESENT_PATH_SCALING s)
{
    return s == D3DKMDT_VPPS_IDENTITY || s == D3DKMDT_VPPS_UNPINNED || s == D3DKMDT_VPPS_NOTSPECIFIED || s == D3DKMDT_VPPS_UNINITIALIZED;
}

static BOOLEAN wx_rotation_ok(D3DKMDT_VIDPN_PRESENT_PATH_ROTATION r)
{
    return r == D3DKMDT_VPPR_IDENTITY || r == D3DKMDT_VPPR_UNPINNED || r == D3DKMDT_VPPR_NOTSPECIFIED || r == D3DKMDT_VPPR_UNINITIALIZED;
}

/* the path rule: source == target, source 0 (the internal panel) or a connected external display with its offered mode, identity transformation */
static BOOLEAN wx_path_ok(const struct agx_wext *x, const D3DKMDT_VIDPN_PRESENT_PATH *p)
{
    const UINT s = p->VidPnSourceId;

    if (s != p->VidPnTargetId || s > WX_N)
        return FALSE;
    if (s != 0 && agx_xdisp_path_check(&x->xd, s, s) != AGX_XDISP_PATH_OK)
        return FALSE;
    return wx_scaling_ok(p->ContentTransformation.Scaling) && wx_rotation_ok(p->ContentTransformation.Rotation);
}

static void wx_dims(const AGX_WDISP *d, uint32_t id, uint32_t *w, uint32_t *h)
{
    if (id == 0) {
        *w = d->mode.width;
        *h = d->mode.height;
    } else {
        const struct agx_xdisp_child *c = d->ext ? agx_xdisp_child(&d->ext->xd, id) : NULL; /* the monitor's mode (the SET one), 0 while there is none */

        *w = c ? c->w : 0;
        *h = c ? c->h : 0;
    }
}

/* the sources of the paths in the topology (bit s); *ok = every path is acceptable */
static NTSTATUS wx_paths(AGX_WDISP *d, D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif, ULONG *mask, BOOLEAN *ok)
{
    D3DKMDT_HVIDPNTOPOLOGY top;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *tif;
    const D3DKMDT_VIDPN_PRESENT_PATH *p = NULL, *next = NULL;
    SIZE_T n = 0;
    NTSTATUS st;

    *mask = 0;
    *ok = TRUE;
    st = vif->pfnGetTopology(h, &top, &tif);
    if (!NT_SUCCESS(st))
        return st;
    st = tif->pfnGetNumPaths(top, &n);
    if (!NT_SUCCESS(st) || n == 0)
        return st;
    st = tif->pfnAcquireFirstPathInfo(top, &p);
    while (st == STATUS_SUCCESS && p) {
        if (!wx_path_ok(d->ext, p)) {
            agx_log(d->log, "xdisp: vidpn path source %u -> target %u refused (check %d scaling %d rotation %d)\n", (unsigned)p->VidPnSourceId, (unsigned)p->VidPnTargetId,
                    (p->VidPnSourceId == p->VidPnTargetId && p->VidPnSourceId != 0 && p->VidPnSourceId <= WX_N) ? (int)agx_xdisp_path_check(&d->ext->xd, p->VidPnSourceId, p->VidPnSourceId) : -1,
                    (int)p->ContentTransformation.Scaling, (int)p->ContentTransformation.Rotation);
            *ok = FALSE;
        } else
            *mask |= 1u << p->VidPnSourceId;
        st = tif->pfnAcquireNextPathInfo(top, p, &next);
        tif->pfnReleasePathInfo(top, p);
        p = (st == STATUS_SUCCESS) ? next : NULL;
    }
    return (st == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET || st == STATUS_SUCCESS) ? STATUS_SUCCESS : st;
}

/* the pinned source mode of source id: *match = it is the mode of that source (dims, A8R8G8B8 / X8R8G8B8); NOT_PINNED when none is pinned */
static NTSTATUS wx_pinned_source(AGX_WDISP *d, D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif, UINT id, BOOLEAN *match)
{
    D3DKMDT_HVIDPNSOURCEMODESET set;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *sif;
    const D3DKMDT_VIDPN_SOURCE_MODE *pinned = NULL;
    uint32_t w, hh;
    NTSTATUS st;

    *match = FALSE;
    wx_dims(d, id, &w, &hh);
    st = vif->pfnAcquireSourceModeSet(h, id, &set, &sif);
    if (!NT_SUCCESS(st))
        return st;
    st = sif->pfnAcquirePinnedModeInfo(set, &pinned);
    if (NT_SUCCESS(st) && pinned) {
        const D3DKMDT_GRAPHICS_RENDERING_FORMAT *g = &pinned->Format.Graphics;

        *match = pinned->Type == D3DKMDT_RMT_GRAPHICS && g->PrimSurfSize.cx == w && g->PrimSurfSize.cy == hh && g->VisibleRegionSize.cx == w && g->VisibleRegionSize.cy == hh &&
                 (g->PixelFormat == D3DDDIFMT_A8R8G8B8 || g->PixelFormat == D3DDDIFMT_X8R8G8B8);
        sif->pfnReleaseModeInfo(set, pinned);
        st = STATUS_SUCCESS;
    } else if (NT_SUCCESS(st) || st == STATUS_GRAPHICS_MODE_NOT_PINNED) {
        st = STATUS_GRAPHICS_MODE_NOT_PINNED;
    }
    vif->pfnReleaseSourceModeSet(h, set);
    return st;
}

/* the refresh a target mode of source id may have: the rates of the sink's list for the SET size (hzl), or the SET rate when the list was not read; a target of the internal panel: any */
static BOOLEAN wx_hz_ok(const AGX_WDISP *d, UINT id, uint32_t hz)
{
    const struct agx_xdisp_child *c;
    const struct wx_src *s;

    if (id == 0)
        return TRUE;
    c = d->ext ? agx_xdisp_child(&d->ext->xd, id) : NULL;
    s = d->ext ? &d->ext->src[id - 1u] : NULL;
    if (c == NULL || s == NULL || hz == 0)
        return FALSE;
    return (hz == c->hz || agx_xdisp_hz_listed(&s->hzl, hz)) ? TRUE : FALSE;
}

/* *match: the pinned target mode has the size of the source and a refresh wx_hz_ok accepts; *hz_out (may be NULL): its refresh in whole Hz (0 when none is pinned, or for the internal panel) */
static NTSTATUS wx_pinned_target(AGX_WDISP *d, D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif, UINT id, BOOLEAN *match, uint32_t *hz_out)
{
    D3DKMDT_HVIDPNTARGETMODESET set;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *tif;
    const D3DKMDT_VIDPN_TARGET_MODE *pinned = NULL;
    uint32_t w, hh;
    NTSTATUS st;

    *match = FALSE;
    if (hz_out)
        *hz_out = 0;
    wx_dims(d, id, &w, &hh);
    st = vif->pfnAcquireTargetModeSet(h, id, &set, &tif);
    if (!NT_SUCCESS(st))
        return st;
    st = tif->pfnAcquirePinnedModeInfo(set, &pinned);
    if (NT_SUCCESS(st) && pinned) {
        uint32_t hz = id == 0 ? 0 : agx_xdisp_hz_of_ratio(pinned->VideoSignalInfo.VSyncFreq.Numerator, pinned->VideoSignalInfo.VSyncFreq.Denominator);

        *match = pinned->VideoSignalInfo.ActiveSize.cx == w && pinned->VideoSignalInfo.ActiveSize.cy == hh && wx_hz_ok(d, id, hz);
        if (hz_out)
            *hz_out = hz;
        tif->pfnReleaseModeInfo(set, pinned);
        st = STATUS_SUCCESS;
    } else if (NT_SUCCESS(st) || st == STATUS_GRAPHICS_MODE_NOT_PINNED) {
        st = STATUS_GRAPHICS_MODE_NOT_PINNED;
    }
    vif->pfnReleaseTargetModeSet(h, set);
    return st;
}

/* hz: the refresh of an external display's signal (0 = the SET mode's) */
static void wx_fill_signal_hz(const AGX_WDISP *d, UINT id, uint32_t hz, D3DKMDT_VIDEO_SIGNAL_INFO *s)
{
    s->VideoStandard = D3DKMDT_VSS_OTHER;
    s->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
    s->VSyncFreq.Denominator = 1;
    s->HSyncFreq.Denominator = 1;
    if (id == 0) {
        s->TotalSize.cx = d->tim.htotal;
        s->TotalSize.cy = d->tim.vtotal;
        s->ActiveSize.cx = d->tim.w;
        s->ActiveSize.cy = d->tim.h;
        s->VSyncFreq.Numerator = d->tim.hz;
        s->HSyncFreq.Numerator = d->tim.hsync_hz;
        s->PixelRate = (SIZE_T)d->tim.pixel_hz;
    } else {
        const struct agx_xdisp_child *c = d->ext ? agx_xdisp_child(&d->ext->xd, id) : NULL;
        struct agx_disp_timing t;

        if (c && agx_xdisp_timing(&t, c->w, c->h, hz ? hz : c->hz)) {
            s->TotalSize.cx = t.htotal;
            s->TotalSize.cy = t.vtotal;
            s->ActiveSize.cx = t.w;
            s->ActiveSize.cy = t.h;
            s->VSyncFreq.Numerator = t.hz;
            s->HSyncFreq.Numerator = t.hsync_hz;
            s->PixelRate = (SIZE_T)t.pixel_hz;
        }
    }
}

static void wx_fill_signal(const AGX_WDISP *d, UINT id, D3DKMDT_VIDEO_SIGNAL_INFO *s)
{
    wx_fill_signal_hz(d, id, 0, s);
}

/* the mode sets of one source / target, as agx_wdisp_offer_source / _target: a pinned set is kept, a new one is assigned (dxgkrnl owns it then) or released on failure */
static NTSTATUS wx_offer_source(AGX_WDISP *d, D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif, UINT id)
{
    D3DKMDT_HVIDPNSOURCEMODESET set;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *sif;
    D3DKMDT_VIDPN_SOURCE_MODE *mode = NULL;
    BOOLEAN match;
    uint32_t w, hh;
    NTSTATUS st = wx_pinned_source(d, h, vif, id, &match);

    if (st != STATUS_GRAPHICS_MODE_NOT_PINNED)
        return NT_SUCCESS(st) ? STATUS_SUCCESS : st;
    st = vif->pfnCreateNewSourceModeSet(h, id, &set, &sif);
    if (!NT_SUCCESS(st))
        return st;
    st = sif->pfnCreateNewModeInfo(set, &mode);
    if (NT_SUCCESS(st)) {
        D3DKMDT_GRAPHICS_RENDERING_FORMAT *g = &mode->Format.Graphics;

        wx_dims(d, id, &w, &hh);
        mode->Type = D3DKMDT_RMT_GRAPHICS;
        g->PrimSurfSize.cx = w;
        g->PrimSurfSize.cy = hh;
        g->VisibleRegionSize = g->PrimSurfSize;
        g->Stride = w * 4u;
        g->PixelFormat = D3DDDIFMT_A8R8G8B8;
        g->ColorBasis = D3DKMDT_CB_SRGB;
        g->PixelValueAccessMode = D3DKMDT_PVAM_DIRECT; /* 0 is rejected: 0xC01E033F INVALID_PIXELVALUEACCESSMODE (agx_wdisp_fill_source sets it too) */
        st = sif->pfnAddMode(set, mode);
        if (!NT_SUCCESS(st))
            sif->pfnReleaseModeInfo(set, mode);
    }
    if (NT_SUCCESS(st))
        st = vif->pfnAssignSourceModeSet(h, id, set);
    if (!NT_SUCCESS(st))
        vif->pfnReleaseSourceModeSet(h, set);
    return st;
}

static NTSTATUS wx_offer_target(AGX_WDISP *d, D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif, UINT id)
{
    D3DKMDT_HVIDPNTARGETMODESET set;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *tif;
    D3DKMDT_VIDPN_TARGET_MODE *mode = NULL;
    BOOLEAN match;
    NTSTATUS st = wx_pinned_target(d, h, vif, id, &match, NULL);
    const struct wx_src *src = (id != 0 && d->ext) ? &d->ext->src[id - 1u] : NULL;
    const struct agx_xdisp_child *c = (id != 0 && d->ext) ? agx_xdisp_child(&d->ext->xd, id) : NULL;
    uint32_t k;

    if (st != STATUS_GRAPHICS_MODE_NOT_PINNED)
        return NT_SUCCESS(st) ? STATUS_SUCCESS : st;
    st = vif->pfnCreateNewTargetModeSet(h, id, &set, &tif);
    if (!NT_SUCCESS(st))
        return st;
    st = tif->pfnCreateNewModeInfo(set, &mode);
    if (NT_SUCCESS(st)) {
        wx_fill_signal(d, id, &mode->VideoSignalInfo);
        mode->Preference = D3DKMDT_MP_PREFERRED;
        st = tif->pfnAddMode(set, mode);
        if (!NT_SUCCESS(st))
            tif->pfnReleaseModeInfo(set, mode);
    }
    /* the other refresh rates of the sink's list for this size (MODE120): the SET mode above stays the preferred one; a mode that cannot be added is left out, the set stays valid */
    for (k = 0; NT_SUCCESS(st) && src != NULL && c != NULL && k < src->hzl.n; k++) {
        D3DKMDT_VIDPN_TARGET_MODE *m2 = NULL;

        if (src->hzl.hz[k] == c->hz || !NT_SUCCESS(tif->pfnCreateNewModeInfo(set, &m2)))
            continue;
        wx_fill_signal_hz(d, id, src->hzl.hz[k], &m2->VideoSignalInfo);
        m2->Preference = D3DKMDT_MP_NOTPREFERRED;
        if (!NT_SUCCESS(tif->pfnAddMode(set, m2)))
            tif->pfnReleaseModeInfo(set, m2);
    }
    if (NT_SUCCESS(st))
        st = vif->pfnAssignTargetModeSet(h, id, set);
    if (!NT_SUCCESS(st))
        vif->pfnReleaseTargetModeSet(h, set);
    return st;
}

/* the path's support words (agx_wdisp_path_support): identity scaling, identity + offset 0 rotation */
static NTSTATUS wx_path_support(D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif, UINT id)
{
    D3DKMDT_HVIDPNTOPOLOGY top;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *tif;
    const D3DKMDT_VIDPN_PRESENT_PATH *p = NULL;
    D3DKMDT_VIDPN_PRESENT_PATH local;
    NTSTATUS st;

    st = vif->pfnGetTopology(h, &top, &tif);
    if (!NT_SUCCESS(st))
        return st;
    st = tif->pfnAcquirePathInfo(top, id, id, &p);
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

/* The commit pinned a refresh other than the SET one (the user chose it in Advanced display): ask EL2 for that mode (SET_MODE w x h @ hz, picked from the DCP's list by the mode machine), once.
 * 0 = nothing to ask or asked and started / already set; -1 = EL2 refused (the commit then fails and Windows keeps the old mode). The new mode arrives as a mode_gen change in a PROBE
 * (DISPLAY_EV): the worker takes the flip machine down and up for it (wx_act). UNKNOWN until a hardware run: whether the DCP takes a mode change while swaps flow (BUSY then). */
static int wx_hz_request(AGX_WDISP *d, UINT s, uint32_t hz)
{
    struct agx_xdisp_act act;
    uint64_t a[5], r[6];
    int64_t x0;
    _Bool started = 0;

    if (hz == 0 || !agx_xdisp_hz_request(&d->ext->xd, s, hz, &act))
        return 0;
    agx_dflip_set_mode_args(act.set_w, act.set_h, act.set_hz, a);
    x0 = wx_call(s, AGX_DFLIP_OP_SET_MODE, a, r);
    (void)agx_dflip_set_mode_decode(x0, r, &started);
    agx_log(d->log, "xdisp: d=%u commit asks %ux%u@%u -> %lld (%s) started %u\n", s, act.set_w, act.set_h, act.set_hz, (long long)x0, agx_dflip_err_name(x0), (unsigned)started);
    return x0 == 0 ? 0 : -1;
}

static NTSTATUS agx_wext_is_supported_vidpn_impl(AGX_WDISP *d, DXGKARG_ISSUPPORTEDVIDPN *a)
{
    const DXGK_VIDPN_INTERFACE *vif;
    ULONG mask;
    BOOLEAN ok, match;
    NTSTATUS st;
    UINT s;

    a->IsVidPnSupported = FALSE;
    if (a->hDesiredVidPn == 0) {
        a->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }
    if (!d->on || d->ext == NULL)
        return STATUS_SUCCESS;
    st = wx_vidpn(d, a->hDesiredVidPn, &vif);
    if (!NT_SUCCESS(st))
        return st;
    st = wx_paths(d, a->hDesiredVidPn, vif, &mask, &ok);
    if (!NT_SUCCESS(st) || !ok)
        return st;
    for (s = 0; s < WX_NSRC; s++) {
        if (!(mask & (1u << s)))
            continue;
        st = wx_pinned_source(d, a->hDesiredVidPn, vif, s, &match);
        if (st == STATUS_SUCCESS && !match)
            return STATUS_SUCCESS;
        if (st != STATUS_SUCCESS && st != STATUS_GRAPHICS_MODE_NOT_PINNED)
            return st;
        st = wx_pinned_target(d, a->hDesiredVidPn, vif, s, &match, NULL);
        if (st == STATUS_SUCCESS && !match)
            return STATUS_SUCCESS;
        if (st != STATUS_SUCCESS && st != STATUS_GRAPHICS_MODE_NOT_PINNED)
            return st;
    }
    a->IsVidPnSupported = TRUE;
    return STATUS_SUCCESS;
}

/* W5 diagnostics: every refusal of a VidPN DDI is one line (a SetDisplayConfig that dxgkrnl fails with 31 left no trace otherwise) */
NTSTATUS agx_wext_is_supported_vidpn(AGX_WDISP *d, DXGKARG_ISSUPPORTEDVIDPN *a)
{
    NTSTATUS st = agx_wext_is_supported_vidpn_impl(d, a);

    if (!NT_SUCCESS(st) || !a->IsVidPnSupported)
        agx_log(d->log, "xdisp: agx_wext_is_supported_vidpn -> 0x%08lx supported %u\n", (unsigned long)st, (unsigned)a->IsVidPnSupported);
    return st;
}

static NTSTATUS agx_wext_enum_cofunc_impl(AGX_WDISP *d, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *a)
{
    const DXGK_VIDPN_INTERFACE *vif;
    D3DKMDT_HVIDPN h = a->hConstrainingVidPn;
    D3DKMDT_ENUMCOFUNCMODALITY_PIVOT_TYPE pt = a->EnumPivotType;
    ULONG mask;
    BOOLEAN ok;
    NTSTATUS st;
    UINT s;

    if (!d->on || d->ext == NULL)
        return STATUS_GRAPHICS_INVALID_VIDPN;
    st = wx_vidpn(d, h, &vif);
    if (!NT_SUCCESS(st))
        return st;
    st = wx_paths(d, h, vif, &mask, &ok);
    if (!NT_SUCCESS(st))
        return st;
    if (!ok)
        return STATUS_GRAPHICS_INVALID_VIDPN;
    if (mask == 0)
        return STATUS_SUCCESS;
    for (s = 0; s < WX_NSRC; s++) {
        if (!(mask & (1u << s)))
            continue;
        if (!(pt == D3DKMDT_EPT_VIDPNSOURCE && a->EnumPivot.VidPnSourceId == s)) {
            st = wx_offer_source(d, h, vif, s);
            if (!NT_SUCCESS(st))
                return st;
        }
        if (!(pt == D3DKMDT_EPT_VIDPNTARGET && a->EnumPivot.VidPnTargetId == s)) {
            st = wx_offer_target(d, h, vif, s);
            if (!NT_SUCCESS(st))
                return st;
        }
        if (pt != D3DKMDT_EPT_SCALING && pt != D3DKMDT_EPT_ROTATION) {
            st = wx_path_support(h, vif, s);
            if (!NT_SUCCESS(st))
                return st;
        }
    }
    return STATUS_SUCCESS;
}

/* W5 diagnostics: every refusal of a VidPN DDI is one line (a SetDisplayConfig that dxgkrnl fails with 31 left no trace otherwise) */
NTSTATUS agx_wext_enum_cofunc(AGX_WDISP *d, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *a)
{
    NTSTATUS st = agx_wext_enum_cofunc_impl(d, a);

    if (!NT_SUCCESS(st))
        agx_log(d->log, "xdisp: agx_wext_enum_cofunc -> 0x%08lx\n", (unsigned long)st);
    return st;
}

static NTSTATUS agx_wext_commit_vidpn_impl(AGX_WDISP *d, const DXGKARG_COMMITVIDPN *a)
{
    const DXGK_VIDPN_INTERFACE *vif;
    ULONG mask;
    BOOLEAN ok, match;
    NTSTATUS st;
    UINT s;
    uint32_t hz = 0;

    if (!d->on || d->ext == NULL)
        return STATUS_GRAPHICS_INVALID_VIDPN;
    if (a->AffectedVidPnSourceId != D3DDDI_ID_ALL && a->AffectedVidPnSourceId > WX_N)
        return STATUS_GRAPHICS_INVALID_VIDPN;
    st = wx_vidpn(d, a->hFunctionalVidPn, &vif);
    if (!NT_SUCCESS(st))
        return st;
    st = wx_paths(d, a->hFunctionalVidPn, vif, &mask, &ok);
    if (!NT_SUCCESS(st))
        return st;
    if (!ok)
        return STATUS_GRAPHICS_INVALID_VIDPN;
    for (s = 0; s < WX_NSRC; s++) {
        if (!(mask & (1u << s)))
            continue;
        st = wx_pinned_source(d, a->hFunctionalVidPn, vif, s, &match);
        if (st != STATUS_SUCCESS || !match) {
            agx_log(d->log, "xdisp: commit refused: source %u mode is not its mode (st 0x%08lx)\n", s, (unsigned long)st);
            return STATUS_GRAPHICS_INVALID_VIDPN;
        }
        st = wx_pinned_target(d, a->hFunctionalVidPn, vif, s, &match, &hz);
        if (st != STATUS_SUCCESS || !match) {
            agx_log(d->log, "xdisp: commit refused: target %u mode is not its mode (st 0x%08lx)\n", s, (unsigned long)st);
            return STATUS_GRAPHICS_INVALID_VIDPN;
        }
        if (s != 0 && wx_hz_request(d, s, hz) != 0)
            return STATUS_GRAPHICS_INVALID_VIDPN;
    }
    agx_log(d->log, "xdisp: commit: sources 0x%lx (affected %u)\n", (unsigned long)mask, (unsigned)a->AffectedVidPnSourceId);
    return STATUS_SUCCESS;
}

/* W5 diagnostics: every refusal of a VidPN DDI is one line (a SetDisplayConfig that dxgkrnl fails with 31 left no trace otherwise) */
NTSTATUS agx_wext_commit_vidpn(AGX_WDISP *d, const DXGKARG_COMMITVIDPN *a)
{
    NTSTATUS st = agx_wext_commit_vidpn_impl(d, a);

    if (!NT_SUCCESS(st))
        agx_log(d->log, "xdisp: agx_wext_commit_vidpn -> 0x%08lx\n", (unsigned long)st);
    return st;
}

NTSTATUS agx_wext_update_path(AGX_WDISP *d, const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *a)
{
    return (d->ext != NULL && wx_path_ok(d->ext, &a->VidPnPresentPathInfo)) ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

NTSTATUS agx_wext_recommend_monitor_modes(AGX_WDISP *d, const DXGKARG_RECOMMENDMONITORMODES *a)
{
    const DXGK_MONITORSOURCEMODESET_INTERFACE *mif = a->pMonitorSourceModeSetInterface;
    D3DKMDT_MONITOR_SOURCE_MODE *m = NULL;
    NTSTATUS st;

    if (!d->on || d->ext == NULL || mif == NULL || a->VideoPresentTargetId < 1u || a->VideoPresentTargetId > WX_N)
        return STATUS_SUCCESS;
    st = mif->pfnCreateNewModeInfo(a->hMonitorSourceModeSet, &m);
    if (!NT_SUCCESS(st))
        return STATUS_SUCCESS;
    wx_fill_signal(d, a->VideoPresentTargetId, &m->VideoSignalInfo);
    m->ColorBasis = D3DKMDT_CB_SRGB;
    m->ColorCoeffDynamicRanges.FirstChannel = 8;
    m->ColorCoeffDynamicRanges.SecondChannel = 8;
    m->ColorCoeffDynamicRanges.ThirdChannel = 8;
    m->ColorCoeffDynamicRanges.FourthChannel = 0;
    m->Origin = D3DKMDT_MCO_DRIVER;
    m->Preference = D3DKMDT_MP_PREFERRED;
    st = mif->pfnAddMode(a->hMonitorSourceModeSet, m);
    if (!NT_SUCCESS(st))
        mif->pfnReleaseModeInfo(a->hMonitorSourceModeSet, m); /* the EDID's DTD already put the mode in the set: nothing is lost */
    /* the other refresh rates of the sink's own list for this size (MODE120): the monitor's mode set is what dxgkrnl intersects the target modes with, and it
     * only builds modes from the base DTDs; a 120 Hz target mode the driver offers would be pruned without this. The SET mode above stays the preferred one. */
    {
        const struct wx_src *src = &d->ext->src[a->VideoPresentTargetId - 1u];
        uint32_t k;

        for (k = 0; k < src->hzl.n; k++) {
            D3DKMDT_MONITOR_SOURCE_MODE *m2 = NULL;

            if (!NT_SUCCESS(mif->pfnCreateNewModeInfo(a->hMonitorSourceModeSet, &m2)))
                continue;
            wx_fill_signal_hz(d, a->VideoPresentTargetId, src->hzl.hz[k], &m2->VideoSignalInfo);
            m2->ColorBasis = D3DKMDT_CB_SRGB;
            m2->ColorCoeffDynamicRanges.FirstChannel = 8;
            m2->ColorCoeffDynamicRanges.SecondChannel = 8;
            m2->ColorCoeffDynamicRanges.ThirdChannel = 8;
            m2->ColorCoeffDynamicRanges.FourthChannel = 0;
            m2->Origin = D3DKMDT_MCO_DRIVER;
            m2->Preference = D3DKMDT_MP_NOTPREFERRED;
            if (!NT_SUCCESS(mif->pfnAddMode(a->hMonitorSourceModeSet, m2)))
                mif->pfnReleaseModeInfo(a->hMonitorSourceModeSet, m2); /* already in the set (the SET rate): nothing is lost */
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS agx_wext_hw_capability(AGX_WDISP *d, DXGKARG_QUERYVIDPNHWCAPABILITY *a)
{
    if (d->ext == NULL || a->SourceId != a->TargetId || a->SourceId < 1u || a->SourceId > WX_N)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&a->VidPnHWCaps, sizeof(a->VidPnHWCaps));
    return STATUS_SUCCESS;
}

/* ---- visibility, flips, scan line, guard ------------------------------------------------------------------------------------------------------------------------------------ */

static void wx_set_vis(struct wx_src *s, BOOLEAN visible)
{
    if (!s->live)
        return;
    InterlockedExchange(visible ? &s->vis_on : &s->vis_off, 1);
    (void)KeSetEvent(&s->wake_ev, IO_NO_INCREMENT, FALSE);
}

NTSTATUS agx_wext_set_visibility(AGX_WDISP *d, const DXGKARG_SETVIDPNSOURCEVISIBILITY *a)
{
    struct agx_wext *x = d->ext;
    uint32_t i;

    if (x == NULL || !d->on)
        return STATUS_SUCCESS;
    if (a->VidPnSourceId == D3DDDI_ID_ALL) {
        for (i = 1; i <= WX_N; i++)
            wx_set_vis(&x->src[i - 1u], a->Visible ? TRUE : FALSE);
        return STATUS_SUCCESS;
    }
    if (a->VidPnSourceId < 1u || a->VidPnSourceId > WX_N)
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    wx_set_vis(&x->src[a->VidPnSourceId - 1u], a->Visible ? TRUE : FALSE);
    agx_log(d->log, "xdisp: d=%u source visible %u\n", (unsigned)a->VidPnSourceId, (unsigned)a->Visible);
    return STATUS_SUCCESS;
}

/* any IRQL: only the latch is written; the flip thread of the source takes it. h NULL = the NULL flip. */
static void wx_latch(struct wx_src *s, HANDLE h, UINT seg, LONGLONG addr, UINT flags, UINT64 pid)
{
    AGX_WDISP *d = s->x->d;
    KIRQL old;
    UINT64 q = 0, done = 0;

    if (d->ops.render_fence)
        d->ops.render_fence(d->ops.ctx, &q, &done);
    old = wx_lock(s);
    {
        LONGLONG q0 = wx_qpc();

        if (s->t_latch_qpc && s->qpf > 0 && q0 > s->t_latch_qpc)
            agx_dflip_pace_add(&s->pp, (uint64_t)(q0 - s->t_latch_qpc) * 1000000ull / (uint64_t)s->qpf);
        s->t_latch_qpc = q0;
    }
    if (h == NULL) {
        s->pend_valid = 0;
        s->pend_null = 1;
        s->pend_null_addr = addr;
        s->pend_null_pid = pid;
    } else {
        s->pend_h = h;
        s->pend_seg = seg;
        s->pend_addr = addr;
        s->pend_pid = pid;
        s->pend_fence = (LONG64)q;
        s->pend_valid = 1;
    }
    s->pend_flags = flags;
    wx_unlock(s, old);
    InterlockedIncrement64(&s->n_latch);
    (void)KeInsertQueueDpc(&s->wake_dpc, NULL, NULL);
}

NTSTATUS agx_wext_set_source_address(AGX_WDISP *d, const DXGKARG_SETVIDPNSOURCEADDRESS *a)
{
    struct wx_src *s = d->ext ? wx_src_of(d->ext, a->VidPnSourceId) : NULL;

    if (s == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!d->on || !s->live)
        return STATUS_NOT_SUPPORTED;
    wx_latch(s, a->hAllocation, a->PrimarySegment, a->PrimaryAddress.QuadPart, a->Flags.Value, 0);
    return STATUS_SUCCESS;
}

#define WX_MPO3_MAX 8u

NTSTATUS agx_wext_set_source_address_mpo3(AGX_WDISP *d, DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 *a)
{
    struct wx_src *s = d->ext ? wx_src_of(d->ext, a->VidPnSourceId) : NULL;
    struct agx_mpo3_plane pl[WX_MPO3_MAX];
    const struct agx_mpo3_plane *pp[WX_MPO3_MAX];
    struct agx_mpo3_pick k;
    const char *why = "";
    UINT n, i;

    if (s == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!d->on || !s->live)
        return STATUS_NOT_SUPPORTED;
    a->OutputFlags.Value = 0;
    n = a->PlaneCount;
    if (n > WX_MPO3_MAX || (n != 0 && a->ppPlanes == NULL)) {
        InterlockedIncrement64(&s->n_mpo3_refused);
        return STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < n; i++) {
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
        InterlockedIncrement64(&s->n_mpo3_refused);
        return STATUS_INVALID_PARAMETER;
    }
    if (k.kind != AGX_MPO3_NONE)
        a->ppPlanes[k.idx]->OutputFlags.Value = 0;
    if (k.kind == AGX_MPO3_FLIP) {
        InterlockedExchange(&s->mpo3_seen, 1);
        InterlockedIncrement64(&s->n_mpo3);
        wx_latch(s, (HANDLE)k.h, k.seg, k.addr, k.in_flags, k.pid);
    } else if (k.kind == AGX_MPO3_NULL) {
        InterlockedIncrement64(&s->n_mpo3_null);
        wx_latch(s, NULL, 0, 0, k.in_flags, k.pid);
    } else
        InterlockedIncrement64(&s->n_mpo3_none);
    return STATUS_SUCCESS;
}

/* the refresh of the connected external display whose mode is w x h (the surface of a primary made for that source), 0 when none: DescribeAllocation answers with the source's mode */
uint32_t agx_wext_mode_hz(AGX_WDISP *d, uint32_t w, uint32_t h)
{
    uint32_t i;

    if (d == NULL || d->ext == NULL)
        return 0;
    for (i = 1; i <= WX_N; i++) {
        const struct agx_xdisp_child *c = agx_xdisp_child(&d->ext->xd, i);

        if (c != NULL && c->connected && c->mode_offered && c->w == w && c->h == h)
            return c->hz;
    }
    return 0;
}

NTSTATUS agx_wext_get_scanline(AGX_WDISP *d, DXGKARG_GETSCANLINE *a)
{
    struct wx_src *s = d->ext ? wx_src_of(d->ext, a->VidPnTargetId) : NULL;
    uint32_t line = 0;
    _Bool vb = 0;

    if (s == NULL || !d->on || !s->live)
        return STATUS_INVALID_PARAMETER;
    agx_disp_scanline(wx_now_us(), (uint64_t)s->t_vsync_us, &s->tim, &line, &vb);
    a->ScanLine = line;
    a->InVerticalBlank = vb ? TRUE : FALSE;
    return STATUS_SUCCESS;
}

BOOLEAN agx_wext_scan_active(const AGX_WDISP *d)
{
    const struct agx_wext *x = d->ext;
    uint32_t i;

    if (x == NULL)
        return FALSE;
    for (i = 0; i < WX_N; i++)
        if (x->src[i].live && x->src[i].guard_on && (x->src[i].win.n != 0 || x->src[i].pend_valid))
            return TRUE;
    return FALSE;
}

/* the guard of one source (agx_wdisp_guard): a pre-check under the latch, only a hit (or a handle the machine holds, for a destroy) goes to the flip thread; the requester waits at <= APC_LEVEL */
static BOOLEAN wx_guard(struct wx_src *s, int kind, HANDLE h, UINT64 pa, UINT64 bytes, const char *why, BOOLEAN destroy)
{
    AGX_WDISP *d = s->x->d;
    struct agx_fflip_win w;
    KIRQL old;
    BOOLEAN hit, known = FALSE, wait = KeGetCurrentIrql() <= APC_LEVEL ? TRUE : FALSE;
    LARGE_INTEGER to;
    NTSTATUS st;

    if (!s->live || !s->guard_on)
        return FALSE;
    InterlockedIncrement64(&s->n_guard);
    old = wx_lock(s);
    w = s->win;
    hit = agx_fflip_win_hit(&w, kind, h, pa, bytes) ? TRUE : FALSE;
    if (!hit && kind == AGX_FFLIP_GONE && h != NULL && s->pend_valid && s->pend_h == h)
        hit = TRUE;
    if (destroy && h != NULL && agx_fflip_win_knows(&w, h))
        known = TRUE;
    wx_unlock(s, old);
    if (!hit && !known)
        return FALSE;
    if (wait)
        ExAcquireFastMutex(&s->guard_mx);
    KeClearEvent(&s->guard_ev);
    old = wx_lock(s);
    s->g_kind = kind;
    s->g_h = h;
    s->g_pa = pa;
    s->g_bytes = bytes;
    s->g_why = why;
    s->g_destroy = destroy;
    s->g_req = 1;
    wx_unlock(s, old);
    if (!wait) {
        (void)KeInsertQueueDpc(&s->wake_dpc, NULL, NULL);
        return hit;
    }
    (void)KeSetEvent(&s->wake_ev, IO_NO_INCREMENT, FALSE);
    to.QuadPart = -(LONGLONG)AGX_WDISP_GUARD_MS * 10000;
    st = KeWaitForSingleObject(&s->guard_ev, Executive, KernelMode, FALSE, &to);
    if (st == STATUS_TIMEOUT) {
        InterlockedIncrement64(&s->n_guard_late);
        agx_log(d->log, "xdisp: d=%u scan guard LATE: %s alloc %p pa 0x%llx +0x%llx: the display did not leave within %u ms; the paging goes on\n", s->d, why, h, (unsigned long long)pa,
                (unsigned long long)bytes, AGX_WDISP_GUARD_MS);
    }
    ExReleaseFastMutex(&s->guard_mx);
    return hit;
}

BOOLEAN agx_wext_guard(AGX_WDISP *d, int kind, HANDLE h, UINT64 pa, UINT64 bytes, const char *why, BOOLEAN destroy)
{
    struct agx_wext *x = d->ext;
    BOOLEAN hit = FALSE;
    uint32_t i;

    if (x == NULL)
        return FALSE;
    for (i = 0; i < WX_N; i++)
        hit |= wx_guard(&x->src[i], kind, h, pa, bytes, why, destroy);
    return hit;
}
