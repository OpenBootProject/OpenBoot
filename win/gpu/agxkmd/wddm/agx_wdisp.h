// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md stage 2A, the Windows side: agxkmd as a full display + render adapter on the POST (GOP) framebuffer, behind the registry switch DisplayMode (default 0 = render-only, as before).
 * One VidPN source (0), one integrated child / target (0) with the POST mode only (the VidPN code of dod/agx_dod.c, with real 60 Hz timing and an EDID), DxgkDdiSetVidPnSourceAddress latches the
 * primary, a system thread ticks a simulated vsync from a timer and reports DXGK_INTERRUPT_CRTC_VSYNC for it; since 048 a second, low-priority thread copies the newest shown primary into the POST
 * buffer with the CPU (linear rows, or the framebuffer-codec decode of a compressed target, core/agx_disp.c), paced to DisplayCopyHz (default 10) with frames skipped, never queued. Nothing here touches a display register, the display coprocessor or its IOMMU: the only stores are CPU pixel stores into
 * the buffer dxgkrnl reported, after agx_fb_mode_ok / agx_fb_pa_allowed accepted it (core/agx_fb.h). No EL2 change.
 * Plain C header with opaque kernel types where it can, like agx_wddm_aux.h; the structure is embedded in the adapter (wddm/agx_wddm.c). */
#ifndef AGX_WDISP_H
#define AGX_WDISP_H

#include <ntddk.h>
#include <dispmprt.h>

#include "agx_disp.h"
#include "agx_fb.h"
#include "agx_fflip.h"
#include "agx_scancap.h"

/* what the display part needs from the adapter glue */
struct agx_wdisp_ops {
    void *ctx;
    /* CPU pointer of [addr, addr + bytes) of segment seg (the GPU address form VidMm passes: segment offset, with or without the segment's GPU base), NULL outside segment 1's mapping */
    void *(*seg_ptr)(void *ctx, UINT seg, UINT64 addr, UINT64 bytes);
    /* the UMD's description of a KMD allocation handle (CreateAllocation's hAllocation): 0 when it has none (dxgkrnl's own allocation without private data) */
    _Bool (*alloc_desc)(void *ctx, HANDLE h, struct agx_m2_alloc *d, UINT64 *bytes);
    /* DISPLAY.md 12 (084), DisplayMode 3 only (may be NULL otherwise): segment 1's PA of [addr, + bytes) (0 = outside it); the CPU view of a segment-1 PA range (NULL outside);
     * the render submissions queued / completed so far (monotonic, any IRQL); the deferred invalidates run now (PASSIVE) */
    _Bool (*seg_pa)(void *ctx, UINT seg, UINT64 addr, UINT64 bytes, UINT64 *pa);
    void *(*pa_va)(void *ctx, UINT64 pa, UINT64 bytes);
    void (*render_fence)(void *ctx, UINT64 *queued, UINT64 *done);
    void (*settle)(void *ctx);
};

/* DISPLAY.md 12 (084): DisplayMode 3 = the full path with 2B flips of DWM's primaries (NULL to agx_wdisp_start = DisplayMode 1, 2A only) */
struct agx_wdisp_2b {
    unsigned hz;       /* DisplayHz (60 / 120 overrides PROBE's refresh, 0 = PROBE's) */
    unsigned fence;    /* DisplayFullFence, default 1: a flip waits for every render submission queued before its SetVidPnSourceAddress */
    unsigned clean;    /* DisplayFullClean, default 0: 1 = DC CIVAC over the whole primary before every SHOW (A/B against the cache hooks) */
    unsigned direct_flip; /* DisplayDirectFlip, default 1: DRIVERCAPS.SupportDirectFlip (PRIMARYLOSS.md) */
    unsigned mpo3;        /* MPO3.md: DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3 is in the table (every DisplayMode 3 start with DDI version >= 2.2; DisplayMpo3 is ignored since MPO3NULL) */
    unsigned mpo3_vsync;  /* MPO3.md: DisplayMpo3Vsync, default 1 */
    unsigned ext;         /* W3 B4: DisplayExt (default 1; effective only with DisplayMode 3 and CAP_DISPLAYS): 1 + 4 sources / children when the flip service has CAP_DISPLAYS (wddm/agx_wext.c) */
    unsigned ext_copy;    /* W3 B4: DisplayExtCopy (default 0): 1 = every frame of an external display is copied into its home buffer */
    unsigned ext_hz_max;  /* DisplayExtHzMax (default 60): refresh rates above it are not offered for the external displays */
};

struct agx_wext; /* wddm/agx_wext.h */

typedef struct agx_wdisp {
    agx_os *log;
    const DXGKRNL_INTERFACE *dxgk; /* the adapter's copy (StartDevice) */
    struct agx_wdisp_ops ops;
    BOOLEAN on;                    /* this start reported one source and one child */
    volatile LONG sysdisp;         /* SystemDisplayEnable ran (bugcheck screen): the thread no longer writes */
    DXGK_DISPLAY_INFORMATION post; /* as acquired, returned unchanged by StopDeviceAndReleasePostDisplayOwnership */
    struct agx_fb_mode mode;       /* the POST mode after agx_fb_mode_ok */
    struct agx_disp_timing tim;
    UCHAR edid[AGX_EDID_BYTES];
    BOOLEAN edid_ok;
    UCHAR *fb;                     /* MmMapIoSpaceEx of the POST buffer, write-combined */
    SIZE_T fb_len;
    UCHAR *staging;                /* the decode buffer of a compressed primary (paged pool, the thread runs at PASSIVE_LEVEL), staging_len bytes; NULL = compressed flips are dropped */
    SIZE_T staging_len;
    volatile LONG visible;         /* SetVidPnSourceVisibility */
    volatile LONG vsync_on;        /* ControlInterrupt(DXGK_INTERRUPT_CRTC_VSYNC) */
    volatile LONG redraw;          /* copy the shown frame again at the next copy (visibility back, a Present into it) */
    volatile LONG blank;           /* 048: the source went dark: the copy thread fills the buffer black (no DDI writes the buffer) */
    /* the flip latch: a raw spin word taken at HIGH_LEVEL by both sides (SetVidPnSourceAddress may come at any IRQL) */
    volatile LONG latch;
    HANDLE pend_h;
    UINT pend_seg;
    LONGLONG pend_addr;
    LONG pend_valid;
    UINT64 pend_pid;               /* MPO3.md: the PresentId of the latched flip (0 from SetVidPnSourceAddress) */
    /* the vsync thread's view of the frame in the panel (CRTC_VSYNC reports shown_addr) */
    HANDLE shown_h;
    UINT shown_seg;
    LONGLONG shown_addr;
    UINT64 shown_pid;              /* MPO3.md: its PresentId (CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2) */
    volatile LONG64 t_vsync_us;    /* interrupt time of the last tick, in us (GetScanLine) */
    /* 048: the frame for the copy thread, a snapshot taken by the vsync thread when it takes a flip (the allocation is alive then: its flip is pending). The copy thread never opens a handle. */
    KSPIN_LOCK snap_lock;
    struct {
        HANDLE h;
        UINT seg;
        LONGLONG addr;
        struct agx_m2_alloc desc;
        UINT64 bytes;
        BOOLEAN desc_ok;
        LONG64 seq;                /* 0 = no frame yet */
    } snap;
    /* the vsync thread (16 ms timer: flips, CRTC_VSYNC, nothing heavy) */
    PKTHREAD thread;
    KEVENT stop_ev;                /* notification: both threads end on it */
    KTIMER timer;
    volatile LONG stop;
    /* 048: the copy thread (PASSIVE_LEVEL, below normal priority): at most pace.hz copies a second of the newest snapshot, frames in between skipped */
    PKTHREAD copy_thread;
    struct agx_disp_pace pace;     /* copy thread only (the stop line reads it after the thread ended) */
    LONG64 copied_seq;             /* copy thread only */
    /* counters for the log */
    volatile LONG64 n_latch, n_tick, n_copy, n_drop, n_vsync, n_present, n_skip;
    volatile LONG logged_drop, logged_copy, logged_present;
    LONG ck_tick, ck_copy;         /* crumbs of the first ticks / copies */
    BOOLEAN flushed_flip, flushed_copy;
    /* DISPLAY.md 8 (055): the panel-path probe, registry DisplayTestPattern / DisplayFbClean (default 0 = as before) */
    unsigned test_pattern;         /* 1: colour bars at display ON, kept until the first copied frame; 2: bars for the whole start, frames sampled but never copied */
    BOOLEAN fb_clean;              /* 1: every write into the POST buffer ends with a clean + invalidate of what was written and a DSB */
    BOOLEAN dst_inval_first;       /* NP-S1 review (set by the glue with LazyInval bit 0): a CPU blt (Present) also cleans + invalidates the destination rows BEFORE it writes them: a GPU-only destination
                                    * gets no invalidate after its jobs, so a stale clean line (from an earlier read / speculation) would be merged into a partly written line and written back over the GPU's pixels */
    volatile LONG pattern_held;    /* the bars are in the buffer: no black fill, and (pattern 2) no copy */
    struct agx_disp_sample post_before, post_bars; /* the POST sample before the bars (the firmware picture) and right after them */
    uint64_t t_pattern_us, next_check_us; /* copy thread: when the bars were painted, when they are read back next */
    LONG n_check;
    /* DISPLAY.md 12 (084), DisplayMode 3: 2B on the full path. The flip thread (agx_wdisp_ff_thread) replaces the 16 ms vsync thread: a high-resolution timer at the refresh
     * (the 075 drift-free grid) and the latch DPC wake it; it alone runs the flip machine (MAP at PASSIVE). The copy thread stays for the boot flips (2A). */
    BOOLEAN mode3;                 /* DisplayMode 3 asked (the start may still fall back to 2A: ff.live 0) */
    struct agx_wdisp_2b cfg2b;
    struct agx_fflip ff;           /* the flip thread's only (after the thread ended: stop's) */
    LONG64 pend_fence;             /* under the latch: render submissions queued when the flip was latched */
    PEX_TIMER tmr;
    ULONG timer_res;
    KEVENT tick_ev, wake_ev;       /* synchronization events: a grid tick, a latched flip (the DPC) */
    KDPC wake_dpc;
    volatile LONG tick_stop, tick_skips;
    LONGLONG t0_qpc, qpf;
    uint64_t tick_anchor, tick_k;
    volatile LONG vis_off, vis_on; /* SetVidPnSourceVisibility for the flip thread */
    BOOLEAN seg_keep;              /* a primary is still mapped by the monitor after the stop: segment 1 must not be freed */
    uint64_t t_start_us, t_health_us;
    uint64_t health_sig;
    LONG logged_route, logged_map;
    /* DISPLAY.md 19 (132): DisplayMode 3 scan-out guard and the present / flip logs.
     * Under the latch: a NULL SetVidPnSourceAddress (pend_null), the one guard request (g_req), and the window the flip thread published (what the panel scans or is about to). */
    LONG pend_null;
    LONGLONG pend_null_addr;
    UINT64 pend_null_pid;
    UINT pend_flags;
    LONG g_req;
    BOOLEAN g_destroy;             /* 140c: the request is a DestroyAllocation: the flip thread also drops every reference to g_h (agx_fflip_forget) */
    int g_kind;
    HANDLE g_h;
    UINT64 g_pa, g_bytes;
    const char *g_why;
    struct agx_fflip_win win;
    struct agx_scancap_src scan;   /* under the latch: the primary the panel shows (published with win by the flip thread; IOCTL_AGXSYS_GET_SCANOUT) */
    volatile LONG guard_on;        /* the flip thread runs: a guard request is answered */
    FAST_MUTEX guard_mx;           /* one requester at a time (PASSIVE) */
    KEVENT guard_ev;               /* notification: the request was answered (the panel left, or it scanned nothing of it) */
    BOOLEAN g_active;              /* flip thread: a leave of the guard is pending */
    uint64_t g_t0_us;
    volatile LONG blank_force;     /* the copy thread fills the boot framebuffer black once (a NULL flip) */
    volatile LONG64 n_latch_null, n_latch_over, n_guard, n_guard_hit, n_guard_late;
    LONG64 n_svsa_logged;          /* flip thread */
    HANDLE svsa_last_h;
    volatile LONG64 n_present_log; /* Present lines written */
    ULONG_PTR *bugdata;            /* 140c: nt!KiBugCheckData (code, p1..p4), read by SystemDisplayEnable at a bugcheck into the P-LOG (no kd needed) */
    volatile LONG bug_logged;
    volatile LONG infl_logged;     /* BSOD176: the in-flight DDI table went into the P-LOG at this bugcheck */
    uint64_t logged_late;          /* flip thread: fence-cap lines written */
    volatile LONG logged_forget;   /* flip thread: DestroyAllocation forget lines written */
    /* MPO3.md: SetVidPnSourceAddressWithMultiPlaneOverlay3 */
    volatile LONG64 n_mpo3, n_mpo3_null, n_mpo3_none, n_mpo3_refused; /* calls: plane 0 flipped / plane 0 off (NULL flip) / no plane 0 / refused */
    volatile LONG mpo3_seen;       /* a flip came through MPO3: the vsync is CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2 (cfg2b.mpo3_vsync) */
    volatile LONG logged_mpo3, logged_mpo3_ref;
    struct agx_wext *ext;          /* W3 B4: the external displays, NULL = DisplayExt 0 (every agx_wext_ call is behind a check of this pointer) */
} AGX_WDISP;

/* StartDevice, on the StartDevice thread (dxgkrnl answers DxgkCbAcquirePostDisplayOwnership only there and only for the POST device). Fail-closed:
 *   STATUS_SUCCESS, d->on = 0   not the POST device (Width 0) or no acquire callback: nothing mapped, render-only as before (0 sources);
 *   STATUS_SUCCESS, d->on = 1   POST mode acquired, checked, mapped, thread running: the caller reports 1 source and 1 child;
 *   an error                    the POST information was taken but cannot be used (mode not the POST geometry, address rule, map, thread): nothing is left mapped; the caller fails StartDevice so dxgkrnl
 *                               falls back to Basic Display (a POST device with 0 sources would end in Code 43, M1-PREP 15.1).
 * copy_hz = registry DisplayCopyHz (0 = AGX_DISP_COPY_DEFAULT_HZ, 10): the copy rate; the vsync stays at the mode's 60 Hz. */
/* test_pattern = registry DisplayTestPattern (0 none, 1 bars until the first frame, 2 bars for the whole start), fb_clean = registry DisplayFbClean (DISPLAY.md 8, 055). */
/* cfg2b (DISPLAY.md 12, 084): DisplayMode 3, NULL = DisplayMode 1. A flip service that refuses (no OB_DCP_FLIP image, caps 0, another panel) leaves the start on 2A, logged. */
NTSTATUS agx_wdisp_start(AGX_WDISP *d, const DXGKRNL_INTERFACE *dxgk, agx_os *log, const struct agx_wdisp_ops *ops, unsigned copy_hz, unsigned test_pattern, unsigned fb_clean,
                         const struct agx_wdisp_2b *cfg2b);
/* StopDevice / RemoveDevice / a failed start / StopDeviceAndReleasePostDisplayOwnership: the thread stopped, the buffer unmapped, the staging freed. The pixels stay as they are. Idempotent. PASSIVE_LEVEL. */
void agx_wdisp_stop(AGX_WDISP *d, const char *via);

/* the DDIs the adapter forwards while d->on (each answers as render-only when d->on is 0) */
NTSTATUS agx_wdisp_query_child_relations(AGX_WDISP *d, PDXGK_CHILD_DESCRIPTOR c, ULONG size);
NTSTATUS agx_wdisp_query_child_status(AGX_WDISP *d, PDXGK_CHILD_STATUS s);
NTSTATUS agx_wdisp_query_device_descriptor(AGX_WDISP *d, ULONG child, PDXGK_DEVICE_DESCRIPTOR desc);
void agx_wdisp_drivercaps(const AGX_WDISP *d, DXGK_DRIVERCAPS *c);
NTSTATUS agx_wdisp_control_interrupt(AGX_WDISP *d, DXGK_INTERRUPT_TYPE type, BOOLEAN enable);
NTSTATUS agx_wdisp_standard_alloc(AGX_WDISP *d, DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *a);
/* a GDI / kernel present between two of our allocations: a CPU blit of the sub-rectangles (same position in source and destination), nothing written to the DMA buffer */
NTSTATUS agx_wdisp_present(AGX_WDISP *d, DXGKARG_PRESENT *p, unsigned ctx_kind, _Bool gpuva, _Bool (*open_desc)(HANDLE h, struct agx_m2_alloc *desc, UINT64 *bytes));

NTSTATUS agx_wdisp_is_supported_vidpn(AGX_WDISP *d, DXGKARG_ISSUPPORTEDVIDPN *a);
NTSTATUS agx_wdisp_enum_cofunc(AGX_WDISP *d, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *a);
NTSTATUS agx_wdisp_set_visibility(AGX_WDISP *d, const DXGKARG_SETVIDPNSOURCEVISIBILITY *a);
NTSTATUS agx_wdisp_commit_vidpn(AGX_WDISP *d, const DXGKARG_COMMITVIDPN *a);
NTSTATUS agx_wdisp_update_path(AGX_WDISP *d, const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *a);
NTSTATUS agx_wdisp_recommend_monitor_modes(AGX_WDISP *d, const DXGKARG_RECOMMENDMONITORMODES *a);
NTSTATUS agx_wdisp_hw_capability(AGX_WDISP *d, DXGKARG_QUERYVIDPNHWCAPABILITY *a);
NTSTATUS agx_wdisp_set_source_address(AGX_WDISP *d, const DXGKARG_SETVIDPNSOURCEADDRESS *a);
/* MPO3.md: one plane (core/agx_disp.h agx_disp_mpo3_pick): plane 0 with an allocation latches exactly as SetVidPnSourceAddress, plane 0 off is the NULL flip, an enabled other plane is
 * STATUS_INVALID_PARAMETER (nothing latched). Output flags stay 0 (no PrePresent, no PostPresent, no conversion to immediate). Any IRQL. */
NTSTATUS agx_wdisp_set_source_address_mpo3(AGX_WDISP *d, DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 *a);
/* DISPLAY.md 19 (132), DisplayMode 3: memory is leaving allocation h / range [pa, + bytes) of segment 1 (kind AGX_FFLIP_GONE: moved, evicted, destroyed), or the range is being given to h
 * (AGX_FFLIP_REUSE). When the panel scans or is about to scan it, the flip thread puts the boot framebuffer on the panel first; at PASSIVE_LEVEL the caller waits for that
 * (at most AGX_WDISP_GUARD_MS, logged when late). A cheap no-op when nothing of ours is scanned. pa 0 / bytes 0 = no range. Returns TRUE when the guard tripped. */
#define AGX_WDISP_GUARD_MS 100
/* IOCTL_AGXSYS_GET_SCANOUT, PASSIVE_LEVEL: *src = the shown frame (status OFF without 2B); the chunk of it from `offset` that fits cap bytes is copied into dst (from segment 1's cached CPU view after a cache
 * invalidate), want_seq != 0 and not the frame's seq -> src->status CHANGED with no bytes. The scan guard's mutex is held while it copies (the shown frame's memory cannot be freed or moved under it).
 * Returns the bytes copied. */
ULONG agx_wdisp_scanout(AGX_WDISP *d, ULONG offset, ULONG want_seq, UCHAR *dst, ULONG cap, struct agx_scancap_src *src);
BOOLEAN agx_wdisp_scan_guard(AGX_WDISP *d, int kind, HANDLE h, UINT64 pa, UINT64 bytes, const char *why);
/* 140c: DestroyAllocation of h: the guard above (GONE by handle) and, before the memory is freed, every reference of the display path to h is dropped: the latched flip is taken
 * first (the caller waits for the flip thread at <= APC_LEVEL), the flip machine forgets h (agx_fflip_forget), the 2A snapshot of it is dropped. Returns TRUE when the panel had to leave. */
BOOLEAN agx_wdisp_scan_guard_destroy(AGX_WDISP *d, HANDLE h, const char *why);
/* cheap, racy: is any primary of ours on the panel or about to be (the published window is not empty) */
BOOLEAN agx_wdisp_scan_active(const AGX_WDISP *d);
NTSTATUS agx_wdisp_get_scanline(AGX_WDISP *d, DXGKARG_GETSCANLINE *a);
NTSTATUS agx_wdisp_release_post(AGX_WDISP *d, D3DDDI_VIDEO_PRESENT_TARGET_ID target, PDXGK_DISPLAY_INFORMATION info);
void agx_wddm_inflight_panic(agx_os *log); /* BSOD176: agx_wddm.c, the DDIs still in flight at a bugcheck into the P-LOG */
NTSTATUS agx_wdisp_system_display_enable(AGX_WDISP *d, D3DDDI_VIDEO_PRESENT_TARGET_ID target, UINT *w, UINT *h, D3DDDIFORMAT *fmt);
void agx_wdisp_system_display_write(AGX_WDISP *d, PVOID src, UINT sw, UINT sh, UINT stride, UINT x, UINT y);

#endif
