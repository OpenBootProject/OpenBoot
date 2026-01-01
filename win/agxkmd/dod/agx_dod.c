// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxdod.sys: the display-only KMDOD of design step 0 (plan T12; design 6.6, 7 and 14 item 6; gap G-1). UNTESTED on hardware.
 *
 * What it does: takes the POST (boot) framebuffer over from Dxgkrnl with DxgkCbAcquirePostDisplayOwnership, reports exactly one source,
 * one target and one mode (the POST mode), and presents by CPU copies into that framebuffer (core/agx_fb.c). It binds to the DSP0 ACPI
 * node (ACPI\OBD0001, Ruling D-2); the GPU node is agxkmd's.
 *
 * What it never does: map or touch any display register, talk to the display coprocessor or its IOMMU, change the mode, or power
 * anything. The only stores are CPU pixel stores into the framebuffer Dxgkrnl reported, and only after agx_fb_mode_ok and
 * agx_fb_pa_allowed accepted it (the never-send list as an address rule, core/agx_fb.h; check_no_dcp.sh guards the source).
 *
 * Start is fail-closed (Ruling plan-1): a failed acquire, Width 0, a mode other than the POST geometry, or a range the address rule
 * refuses return STATUS_UNSUCCESSFUL before any mapping, mode change or pixel write, so BasicDisplay keeps the GOP and the
 * stale-modeset case (which needs a changed mode) cannot arise.
 *
 * Windows facts used here are the WDK headers (EWDK 10.0.28000: km/dispmprt.h, shared/d3dkmddi.h, shared/d3dkmdt.h) and the recon
 * tables RW K2-K14 and G-1 sections 2-3. The MS-PL KMDOD sample was read as a reference only; no code is copied from it. */
#include <ntddk.h>
#include <dispmprt.h>

#include "agx_fb.h"

#define AGXDOD_POOL_TAG 'dxgA'

/* KMDDOD_INITIALIZATION_DATA.Version: WDDM 1.2 (plan T12, RW K10). The WDK has no DXGKDDI_INTERFACE_VERSION_WDDM1_2 name; WDDM 1.2 is
 * DXGKDDI_INTERFACE_VERSION_WIN8 = 0x300E (shared/d3dukmdt.h:37). The headers are compiled at WDDM3_0 (build-dod.cmd, the same -D as
 * agxkmd and check_wdk_syntax.sh) so DxgkCbAcquirePostDisplayOwnership2 is visible; it is called only when the interface Dxgkrnl
 * hands over is large enough and new enough to carry it. Structures Dxgkrnl allocates are written only in their WDDM 1.2 fields. */
#define AGXDOD_DDI_VERSION DXGKDDI_INTERFACE_VERSION_WIN8

/* The one source, target and child this driver reports. The target id is our own: after boot the POST TargetId is
 * D3DDDI_ID_UNINITIALIZED (G-1 section 6, acquire page). */
#define AGXDOD_SOURCE_ID 0u
#define AGXDOD_TARGET_ID 0u

#ifdef AGXDOD_EMBEDDED
/* inside agxkmd.sys (wddm/agx_wdod.c, DISPLAY.md 8, 055): every line also goes to agxkmd's persistent crumb ring, flushed to \SystemRoot\Temp\agxkmd-crumbs.bin at the named steps */
#include "agx_crumb.h"
/* DISPLAY.md 8 (057): the panel identity of the full display path (wddm/agx_wdisp.c): the GOP's EDID ("OBT" 0x3456, 345x223 mm, one 60 Hz DTD) and its timing, from core/agx_disp.c.
 * agxdod.sys does not link core/agx_disp.c (its header pulls the UMD ABI), so the standalone build keeps the unspecified-frequency signal and no descriptor. */
#include "agx_disp.h"
/* DISPLAY.md 10 (068): display stage 2B on the display-only path: DisplayMode 2 flips two buffers of ours through the OpenBoot monitor's flip service (wddm/agx_wflip.h) */
#include "agx_wflip.h"
/* DISPLAY.md 10.15 (076): the hardware pointer drawn into the flip buffers (core/agx_dcur.h) */
#include "agx_dcur.h"
#include "agx_dmiss.h"
#define AGXDOD_PANEL 1
#define agxdod_log(...) (agx_crumb_dbgf("agxdod: " __VA_ARGS__), agx_crumb("dod: " __VA_ARGS__)) /* 090: DbgPrintEx through the LogLevel filter and rate limit of agxkmd */
#define agxdod_flush(why) agx_crumb_pcr_flush(why)
#else
#define agxdod_log(...) DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL, "agxdod: " __VA_ARGS__)
#define agxdod_flush(why) ((void)0)
#endif

#ifdef AGXDOD_PANEL
#define AGXDOD_NPACE 9u                  /* 083: the pace series */
#define AGXDOD_CP_MAX 3u                 /* 083: copy helper threads besides the worker */
#define AGXDOD_CP_SPLIT (2u * 1024u * 1024u) /* 083: a blit of at least this many bytes is split into bands */
#endif

typedef struct agxdod_adapter {
    PDEVICE_OBJECT pdo;
    DXGKRNL_INTERFACE dxgk;          /* copied at StartDevice, at most Size bytes */
    DXGK_DISPLAY_INFORMATION post;   /* as acquired, returned unchanged at release */
    struct agx_fb_mode mode;         /* the POST mode after agx_fb_mode_ok */
    uint8_t *fb;                     /* MmMapIoSpaceEx of [mode.pa, + pitch * height), write-combined */
    SIZE_T fb_len;
    BOOLEAN started;                 /* StartDevice succeeded and fb is mapped */
    BOOLEAN visible;                 /* source 0 visibility; FALSE after start (G-1 section 2, PnP start page) */
    ULONG presents, commits;         /* for the crumb lines of the first ones */
#ifdef AGXDOD_PANEL
    struct agx_disp_timing tim;      /* the EDID's 60 Hz timing of the POST geometry (agx_disp_timing) */
    uint8_t edid[AGX_EDID_BYTES];    /* agx_edid_build: the bytes the GOP handle publishes */
    BOOLEAN edid_ok;
    /* DISPLAY.md 10 (068): stage 2B and the asynchronous present */
    unsigned cfg_mode;               /* DisplayMode at load: 1 (2A, the 062 driver) or 2 (2A + flips) */
    BOOLEAN async;                   /* the worker copies, PresentDisplayOnly returns STATUS_PENDING (DisplayAsyncPresent 1, or DisplayMode 2) */
    BOOLEAN flip;                    /* 2B live: the panel scans buf[] and every frame is a flip; FALSE = copies into the POST buffer (2A) */
    BOOLEAN irq;                     /* the service pulses AGX_DFLIP_INTID at each event */
    BOOLEAN post_stale;              /* the POST buffer missed frames (they went to buf[]): the next 2A copy is whole */
    BOOLEAN timer_on;
    struct agx_dflip_probe probe;
    uint32_t hz;                     /* the refresh reported and timed: 60, or 120 when the monitor set the 120 Hz mode */
    uint32_t stride;                 /* of buf[] */
    struct agx_wflip_buf buf[AGX_DFLIP_NBUF_MAX];
    BOOLEAN mapped[AGX_DFLIP_NBUF_MAX];
    struct agx_dflip_ring ring;      /* 075: the flip buffers (damage per buffer, the scan hold) */
    uint32_t seq_want;               /* the last flip posted */
    volatile LONG seq_done;          /* the last finished one (ISR, timer or worker) */
    volatile LONG ev;                /* every event seen since the start (OR) */
    volatile LONG shown;             /* the slot on screen per the last STATUS */
    volatile LONG dpc_signal;        /* the ISR saw a change: the DPC sets done_ev */
    volatile LONG lat_open;          /* 1 while a flip's latency is not taken yet */
    LONG64 t_show_qpc;
    KEVENT done_ev;                  /* seq_done moved */
    FAST_MUTEX fmx;                  /* one frame at a time against visibility and stop */
    PKTHREAD wth;                    /* the present worker */
    KEVENT wake;
    volatile LONG stop;
    volatile LONG job_full;
    struct agxdod_job {
        PMDL mdl;
        const uint8_t *src;
        uint32_t pitch, n;
        BOOLEAN all;                 /* more changed rectangles than r[] holds: everything changed */
        struct agx_fb_rect r[AGX_DFLIP_RECTS];
        LONGLONG t_ddi_qpc;          /* 075: PresentDisplayOnly entry */
        BOOLEAN band;                /* 119 (DISPLAY.md 17): only the rows of r[] are locked and mapped; src outside them must not be read */
    } job;
    PEX_TIMER tmr;                   /* the vsync source: a high-resolution timer at the refresh period */
    volatile LONG vsync_on;          /* ControlInterrupt(DISPLAYONLY_VSYNC) */
    volatile LONG64 vsync_qpc;
    LONGLONG qpf;
    ULONG flips, flip_fails, copies, whole, vsyncs, frames;
    struct agx_dflip_lat lat;
    /* 072 (DISPLAY.md 10.11): the bounded present, the stall watchdog, the 2A target and the health counters */
    LONGLONG t0_qpc;                 /* the 2B start: every _us below counts from here */
    uint64_t t_show_us;              /* the SHOW of the flip in flight */
    uint8_t inflight_slot;           /* the slot that flip names (0, 1 or AGX_DFLIP_SLOT_BOOT) */
    uint8_t copy_slot;               /* where 2A copies go: AGX_DFLIP_SLOT_BOOT = the POST buffer, 0 / 1 = the buffer of ours the panel still scans */
    uint32_t budget_us;              /* agx_dflip_budget_us(hz) */
    volatile LONG st_state, st_err;  /* the last STATUS */
    volatile LONG n_isr, n_isr_claimed, n_dpc, n_poll, vsync_ctl;
    ULONG late, stalls, busy, boot_tries, max_wait_us;
    uint64_t t_health_us, t_boot_try_us;
    ULONG health_sig;
    BOOLEAN flush_req;               /* the worker flushes the crumb file (PASSIVE, outside fmx) */
    BOOLEAN ticker;                  /* agx_crumb_ticker_start ran for this start */
    uint8_t *sys_fb;                 /* the bugcheck screen's buffer (the POST buffer, or ours when the boot framebuffer did not come back) */
    uint32_t sys_pitch;
    /* 075 (DISPLAY.md 10.14): flip buffers, scan hold, latched flips, the drift-free vsync grid and the pacing histograms */
    uint32_t nbuf;                   /* buffers mapped (2..AGX_DFLIP_NBUF_MAX) */
    uint32_t hold_periods, hold_us;  /* the scan hold (agx_dflip_hold_us; DisplayFlipHold 0 = none, the 074 behaviour) */
    BOOLEAN latch;                   /* DisplayFlipLatch: a frame's flip is posted at the next vsync tick, not when its copy ends */
    volatile LONG64 t_done_qpc;      /* when a STATUS answer moved seq_done (ISR, tick or worker) */
    LONGLONG t_frame_qpc;            /* the PresentDisplayOnly entry of the frame in flight (0 = a boot framebuffer flip) */
    LONGLONG t_pending_qpc, t_copied_qpc; /* the same for the pending frame, and when its copy ended */
    volatile LONG tick_stop, tick_n;
    KEVENT tick_ev;                  /* set at every tick (the latch waits on it) */
    uint64_t tick_k, tick_anchor;    /* tick k is due at tick_anchor + k * 1e7 / hz (100 ns since t0_qpc) */
    ULONG tick_skips;
    LONGLONG t_vsync_prev_qpc, t_present_prev_qpc;
    ULONG timer_res;                 /* ExSetTimerResolution's answer (100 ns), 0 = not set */
    KSPIN_LOCK pace_lk;              /* the histograms (the tick at DISPATCH, the DDI, the worker) */
    struct agx_dflip_pace pv, pp, pd, pc, pw, pf, pl; /* vsync-vsync, present-present, present-flip done, copy, hold wait, wait for the flip in flight, latch wait */
    uint64_t t_pace_us;
    ULONG pace_lines;
    /* 076 (DISPLAY.md 10.15): the hardware pointer. The DDIs (PASSIVE) write the position under cur_lk and convert a shape into cur_next under cur_smx, then swap it with cur_live;
     * the worker copies cur_live into cur_draw when cur_gen moved and draws from cur_draw (agx_dcur_build, 078), at the tick when the pointer moved. */
    BOOLEAN hwcur;                   /* DXGK_DRIVERCAPS claims a pointer (DisplayHwCursor 1, the buffers allocated) */
    uint32_t vsync_phase;            /* DisplayVsyncPhase: the tick grid sits this percent of a period after dxgkrnl's vsync-count boundary (100 = the 075 anchor) */
    KSPIN_LOCK cur_lk;
    FAST_MUTEX cur_smx;
    struct agx_dcur_shape *cur_next, *cur_live, *cur_draw;
    struct agx_dcur_state *cst;      /* the pointer in the newest composite frame (worker, under fmx) */
    int32_t cur_x, cur_y;            /* under cur_lk */
    BOOLEAN cur_vis, cur_have;       /* under cur_lk: visible; a shape was accepted */
    ULONG cur_gen, cur_draw_gen;
    volatile LONG cur_dirty;         /* the position, visibility or shape changed since the last drawn frame */
    ULONG cur_moves, cur_shapes, cur_refused, cur_frames, cur_deferred, cur_w_frames; /* 078: deferred = a pointer frame not built (no shadow copy possible) */
    uint64_t cur_copy_max;
    volatile LONG cur_tick;          /* the tick saw cur_dirty: the worker draws a pointer frame (pointer frames leave on the tick grid) */
    ULONG cur_frames_paced;
    /* 077 (DISPLAY.md 10.16): one flip at the display at a time. A flip is in flight until displayed: EL2's latch gate (AGX_DFLIP_CAP_LATCH) moves seq_done only gate_us after
     * the DCP's reply; on older images the worker waits the gate out itself before the next SHOW. Frames that come meanwhile land in the one pending buffer. */
    BOOLEAN el2_latch;               /* EL2 applies the gate (op 6 answered) */
    uint32_t gate_pct, gate_us;      /* DisplayFlipGate, and the gate in us (0 = off, the 076 behaviour) */
    ULONG coalesced, cur_merged, gated, coalesced_paced, cur_merged_paced, gated_paced;
    ULONG depth_max;                 /* the most flips posted and not displayed at a SHOW, in the pace window (1 = no queue) */
    volatile LONG dcpq_max;          /* the most swaps committed and not displayed in a STATUS answer, in the pace window (EL2 latch: 0 or 1) */
    struct agx_dflip_pace pg;        /* the KMD-side gate wait */
    /* 079 (DISPLAY.md 10.18): the grid cadence and the drift measure. grid: flips leave only at ticks and EL2 counts the gate from the submit (period - margin). TIMES
     * (op 7) gives EL2's counters and the DCP's stamp of the last commit; each new commit is placed on our tick grid (the submit and the DCP stamp), per pace window. */
    BOOLEAN grid, grid_sub, times;   /* DisplayFlipCadence 1; EL2 took the submit anchor; op 7 answered */
    BOOLEAN gone;                    /* DisplayFlipGone 1 and EL2 took it: seq_done moves when the DCP's queue no longer holds the swap */
    uint32_t margin_us;
    uint32_t times_seq;              /* the committed seq of the last TIMES sample */
    struct agx_dflip_drift dr_sub, dr_dcp; /* the submits (EL2's take of SHOW) and the DCP's commit stamps against the grid, in the pace window */
    int64_t stamp_lag_max_ns, stamp_lag_sum_ns; /* EL2's take of the reply minus the DCP's stamp */
    ULONG times_bad;
    /* 078 (DISPLAY.md 10.17): the one authoritative desktop. Each present copies only its own rectangles from DWM's source into the shadow (the source is valid only there)
     * and gives them to every flip buffer's damage; every flip buffer, for a present or a pointer move, is brought up to date from the shadow (agx_dcur_build). */
    uint8_t *shadow;                 /* mode.width x mode.height, pitch spitch, cached nonpaged (worker, under fmx) */
    uint32_t spitch;
    uint32_t *scratch;               /* AGX_DCUR_PX words: the shadow's pixels under the pointer while it is drawn */
    BOOLEAN shadow_ok;               /* the shadow holds the desktop (a first present was copied whole) */
    volatile LONG shadow_lost;       /* presents whose rectangles never reached the shadow (invisible, or the synchronous fallback): the next present copies whole */
    LONG shadow_lost_seen;
    ULONG sh_whole, sh_whole_paced, present_sync, src_changes, src_changes_paced;
    const VOID *src_last;            /* the last present's pSource (diagnostics: does DWM alternate its source?) */
    uint64_t sh_copy_max;            /* the most pixels one buffer update copied from the shadow, in the pace window */
    /* 080 (DISPLAY.md 10.19): DisplayFlipCache, how the CPU's stores into a flip buffer reach the display's uncached DMA before the post (core/agx_dflip.h) */
    enum agx_dflip_cache fcache;
    ULONG fc_cleans, fc_cleans_paced; /* agxdod_buf_written calls that cleaned or fenced */
    uint64_t fc_clean_max;           /* the most bytes one clean covered, in the pace window */
    /* 083 (DISPLAY.md 10.20): the present never waits for the display. A present completes when its rectangles are in the shadow, or (a big one) straight in a free flip
     * buffer; a flip buffer is built from the shadow only when one is writable now, the post is a step at the tick; the worker sleeps on its wake, the flip's done event and the
     * next hold end, never inside a frame. Big copies are split over helper threads. */
    BOOLEAN frame_due;               /* the shadow holds a present that no flip buffer has yet */
    LONGLONG t_due_qpc;              /* that present's DDI entry */
    LONGLONG t_due_set_qpc;          /* when it became due (the hold series: due -> built) */
    LONGLONG t_pend_qpc;             /* when the pending frame was created (the latch series: created -> SHOW) */
    LONGLONG t_gate_qpc;             /* the KMD gate deferred the pending flip first at (0 = not deferred) */
    uint32_t pend_tick;              /* tick_n when the pending frame was created: with the latch it leaves at a later tick */
    volatile LONG kick;              /* a pending frame or a due one: the tick wakes the worker */
    uint64_t wake_at_us;             /* the worker wakes by this time (a hold or KMD gate end; 0 = only events) */
    struct agx_dcur_lag *lag;        /* the shadow's lag behind a direct present (nonpaged, with the shadow) */
    uint32_t direct_pct;             /* DisplayFlipDirect */
    ULONG sh_whole_last;
    ULONG n_direct, n_direct_nobuf, n_shadow, n_refresh, n_built, n_due_drop, cp_splits;
    ULONG n_direct_paced, n_direct_nobuf_paced, n_shadow_paced, n_refresh_paced, n_built_paced, n_due_drop_paced, cp_splits_paced;
    uint64_t cb_present, cus_present, cb_refresh, cus_refresh, cb_build, cus_build; /* bytes and us of the copies in the pace window */
    struct agx_dflip_pace pq, pb;    /* present entry -> its progress; a build's copy time */
    /* the copy helpers: each takes one band of the rows of a big blit (agx_fb_blit_band), the worker the first */
    struct agxdod_cp {
        struct agxdod_adapter *a;
        unsigned i;
        KEVENT go;
        PKTHREAD th;
    } cp[AGXDOD_CP_MAX];
    unsigned ncp;                    /* helper threads running (DisplayCopyThreads) */
    KEVENT cp_done;
    volatile LONG cp_left, cp_stop;
    struct {
        uint8_t *dst;
        const uint8_t *src;
        uint32_t dp, sp, w, h;
        const struct agx_fb_rect *r;
        unsigned n;
        int32_t e[AGXDOD_CP_MAX + 2];
    } cpj;
    struct agx_fb_blitter blitter;   /* agxdod_blit */
    /* 119 (DISPLAY.md 17): giving DWM the whole frame. rows: PresentDisplayOnly locks only the rows its rectangles cover (DisplayPresentRows); postready: a built frame
     * flips at once when the flip before is gone, not at the next tick (DisplayFlipPostReady, also under the 079 grid); dm: the per-second miss counters (DisplayMissLog) */
    BOOLEAN rows, postready, misslog;
    struct agx_dmiss dm;             /* under pace_lk */
    uint64_t t_dm_us;
    ULONG band_locks, band_refused, dm_lines;
    uint32_t dm_step_skip;           /* the tick only */
#endif
} AGXDOD_ADAPTER;

#ifdef AGXDOD_PANEL
/* DISPLAY.md 10 (068): the registry values of DriverEntry (wddm/agx_wddm.c), set before agx_wdod_driver_entry; the defaults are the 062 driver */
static struct {
    unsigned mode, async, hz, bufs, hold, latch, hwcur, phase, gate, cache, cadence, margin, gone;
    unsigned direct, cpthreads;
    unsigned rows, postready, misslog; /* 119 (DISPLAY.md 17) */
} g_dodcfg = {1u, 0u, 0u, 3u, AGX_DFLIP_HOLD_AUTO, 0u, 1u, 6u, 100u, 0u, 1u, AGX_DFLIP_MARGIN_DEFAULT, 0u, 50u, AGXDOD_CP_MAX, 1u, 1u, 1u};
void agx_wdod_config(unsigned display_mode, unsigned async_present, unsigned hz, unsigned flip_bufs, unsigned flip_hold, unsigned flip_latch);
void agx_wdod_config(unsigned display_mode, unsigned async_present, unsigned hz, unsigned flip_bufs, unsigned flip_hold, unsigned flip_latch)
{
    g_dodcfg.mode = display_mode == 2u ? 2u : 1u;
    g_dodcfg.async = async_present ? 1u : 0u;
    g_dodcfg.hz = hz;
    g_dodcfg.bufs = flip_bufs < 2u ? 2u : flip_bufs > AGX_DFLIP_NBUF_MAX ? AGX_DFLIP_NBUF_MAX : flip_bufs; /* 075 (DISPLAY.md 10.14) */
    g_dodcfg.hold = flip_hold > AGX_DFLIP_HOLD_AUTO ? AGX_DFLIP_HOLD_AUTO : flip_hold; /* 077: AGX_DFLIP_HOLD_AUTO */
    g_dodcfg.latch = flip_latch ? 1u : 0u;
}

/* 076 (DISPLAY.md 10.15): DisplayHwCursor and DisplayVsyncPhase, before agx_wdod_driver_entry */
void agx_wdod_config2(unsigned hw_cursor, unsigned vsync_phase);
void agx_wdod_config2(unsigned hw_cursor, unsigned vsync_phase)
{
    g_dodcfg.hwcur = hw_cursor ? 1u : 0u;
    g_dodcfg.phase = vsync_phase > 100u ? 100u : vsync_phase;
}

/* 077 (DISPLAY.md 10.16): DisplayFlipGate, before agx_wdod_driver_entry */
void agx_wdod_config3(unsigned flip_gate);
void agx_wdod_config3(unsigned flip_gate)
{
    g_dodcfg.gate = flip_gate > 300u ? 300u : flip_gate;
}

/* 080 (DISPLAY.md 10.19): DisplayFlipCache, before agx_wdod_driver_entry */
void agx_wdod_config4(unsigned flip_cache);
void agx_wdod_config4(unsigned flip_cache)
{
    g_dodcfg.cache = (unsigned)agx_dflip_cache_mode(flip_cache);
}

/* 079 (DISPLAY.md 10.18): DisplayFlipCadence, DisplayFlipMargin and DisplayFlipGone, before agx_wdod_driver_entry */
void agx_wdod_config5(unsigned flip_cadence, unsigned flip_margin, unsigned flip_gone);
void agx_wdod_config5(unsigned flip_cadence, unsigned flip_margin, unsigned flip_gone)
{
    g_dodcfg.gone = flip_gone ? 1u : 0u;
    g_dodcfg.cadence = flip_cadence ? 1u : 0u;
    g_dodcfg.margin = flip_margin > 4000u ? 4000u : flip_margin;
}

void agx_wdod_config6(unsigned flip_direct, unsigned copy_threads);
void agx_wdod_config6(unsigned flip_direct, unsigned copy_threads)
{
    g_dodcfg.direct = flip_direct > 100u ? 100u : flip_direct;
    g_dodcfg.cpthreads = copy_threads > AGXDOD_CP_MAX ? AGXDOD_CP_MAX : copy_threads;
}

/* 119 (DISPLAY.md 17): DisplayPresentRows, DisplayFlipPostReady, DisplayMissLog, before agx_wdod_driver_entry */
void agx_wdod_config8(unsigned present_rows, unsigned post_ready, unsigned miss_log);
void agx_wdod_config8(unsigned present_rows, unsigned post_ready, unsigned miss_log)
{
    g_dodcfg.rows = present_rows ? 1u : 0u;
    g_dodcfg.postready = post_ready ? 1u : 0u;
    g_dodcfg.misslog = miss_log ? 1u : 0u;
}
#endif

/* RECT and struct agx_fb_rect are the same four signed 32-bit edges in the same order (right/bottom exclusive), so DirtyRects pass
 * through as they are. */
C_ASSERT(sizeof(RECT) == sizeof(struct agx_fb_rect));
C_ASSERT(FIELD_OFFSET(RECT, left) == offsetof(struct agx_fb_rect, left));
C_ASSERT(FIELD_OFFSET(RECT, top) == offsetof(struct agx_fb_rect, top));
C_ASSERT(FIELD_OFFSET(RECT, right) == offsetof(struct agx_fb_rect, right));
C_ASSERT(FIELD_OFFSET(RECT, bottom) == offsetof(struct agx_fb_rect, bottom));

/* DISPLAY.md 8 (060): what the last VidPN DDI saw, for its exit crumb. dxgkrnl calls IsSupportedVidPn, EnumVidPnCofuncModality and CommitVidPn of one adapter under its
 * VidPN lock, so one record is enough; it is diagnostics only and nothing decides on it. */
static struct agxdod_seen {
    const char *why;               /* the reason of a refusal, or NULL */
    ULONG npaths;
    LONG sst, tst;                 /* the pinned-mode lookups (0, or STATUS_GRAPHICS_MODE_NOT_PINNED, or the failure) */
    ULONG sw, sh, sfmt, sstride, scb; /* the pinned source mode */
    ULONG tw, th, tvn, tvd;        /* the pinned target mode: active size and VSync */
    LONG offer_s, offer_t;         /* EnumCofunc: the source / target offer status (1 = not offered: pivot or pinned) */
} g_dodx;

static void agxdod_seen_reset(void)
{
    RtlZeroMemory(&g_dodx, sizeof(g_dodx));
    g_dodx.sst = g_dodx.tst = (LONG)STATUS_GRAPHICS_MODE_NOT_PINNED;
    g_dodx.offer_s = g_dodx.offer_t = 1;
}

/* DISPLAY.md 8 (060): the exit crumb of a DDI, flushed to the crumb file: the first AGXDOD_EXIT_LOGS calls of each DDI and its first AGXDOD_FAIL_LOGS failures or refusals
 * (a mode enumeration can call a VidPN DDI hundreds of times; each flush writes two files). The 057/058 panel run had no crumb after `dod start`, so nothing said which
 * DDI stopped the commit. PASSIVE_LEVEL DDIs only (the flush itself checks). */
#define AGXDOD_EXIT_LOGS 8
#define AGXDOD_FAIL_LOGS 32
static BOOLEAN agxdod_due(volatile LONG *calls, volatile LONG *fails, BOOLEAN fail)
{
    LONG n = InterlockedIncrement(calls);

    if (fail)
        return InterlockedIncrement(fails) <= AGXDOD_FAIL_LOGS ? TRUE : FALSE;
    return n <= AGXDOD_EXIT_LOGS ? TRUE : FALSE;
}
/* the pinned modes the DDI saw, as a second line (a crumb record holds 143 characters) */
static void agxdod_log_seen(void)
{
    agxdod_log("  src st 0x%08x %ux%u fmt %u stride %u cb %u; tgt st 0x%08x %ux%u vsync %u/%u\n", (unsigned)g_dodx.sst, (unsigned)g_dodx.sw, (unsigned)g_dodx.sh,
               (unsigned)g_dodx.sfmt, (unsigned)g_dodx.sstride, (unsigned)g_dodx.scb, (unsigned)g_dodx.tst, (unsigned)g_dodx.tw, (unsigned)g_dodx.th, (unsigned)g_dodx.tvn,
               (unsigned)g_dodx.tvd);
}
#define AGXDOD_EXIT(why, fail, seen, ...)                                                                                                                     \
    do {                                                                                                                                                      \
        static volatile LONG calls_, fails_;                                                                                                                  \
        if (agxdod_due(&calls_, &fails_, (fail))) {                                                                                                           \
            agxdod_log(__VA_ARGS__);                                                                                                                          \
            if (seen)                                                                                                                                         \
                agxdod_log_seen();                                                                                                                            \
            agxdod_flush(why);                                                                                                                                \
        }                                                                                                                                                     \
    } while (0)

/* ---- helpers ------------------------------------------------------------------------------------------------------------ */

static void agxdod_unmap(AGXDOD_ADAPTER *a)
{
    if (a->fb) {
        MmUnmapIoSpace(a->fb, a->fb_len);
        a->fb = NULL;
        a->fb_len = 0;
    }
    a->started = FALSE;
    a->visible = FALSE;
}

#ifdef AGXDOD_PANEL
/* ---- DISPLAY.md 10 (068): stage 2B on the display-only path ---------------------------------------------------------------
 * dxgkrnl gives PresentDisplayOnly DWM's whole WARP-rendered primary (system memory) plus the rectangles that changed. With the flip service the frame goes into the back
 * one of two contiguous buffers of ours (core/agx_dflip.h plan: this frame's and the previous frame's rectangles), and one SHOW hypercall makes the panel scan it: the
 * scan-out switches at the DCP's commit, so a frame never tears and the cadence is the panel's, not the copy's. The present completes asynchronously
 * (STATUS_PENDING, then DXGK_INTERRUPT_DISPLAYONLY_PRESENT_PROGRESS), as soon as the frame is copied and the flip posted; the next frame waits for that flip to finish before it
 * writes the other buffer, which the panel scanned until then. VSync is DXGK_INTERRUPT_DISPLAYONLY_VSYNC from a high-resolution timer at the refresh period (the service has
 * no vsync in v1, VBLANK-SOURCE.md); the flip SPI 148 (GPU0 _CRS, OB_DCP_FLIP FDs) wakes the worker when a flip finished, the timer polls STATUS as the fallback.
 * Any refusal (PROBE, MAP, a SHOW error, a refused flip, DEAD, a flip not done in 100 ms) ends 2B for the start: the boot framebuffer goes back on screen and every later frame is a
 * copy into the POST buffer (2A), whole first. Nothing is freed while the IOMMU still maps it. */
#define AGXDOD_FLIP_WAIT_MS 100
#define AGXDOD_BOOT_WAIT_MS 200
#define AGXDOD_FLIP_LOGS 3
/* 072 (DISPLAY.md 10.11): the worker's idle wake in DisplayMode 2 (stall watchdog, 2A target, health line), and the boot framebuffer retries after a 2B end that left a buffer of ours on
 * screen (250 ms apart) */
#define AGXDOD_HOUSEKEEP_MS 100
#define AGXDOD_BOOT_TRIES 20

static LONGLONG agxdod_qpc(void)
{
    return KeQueryPerformanceCounter(NULL).QuadPart;
}

static uint64_t agxdod_us(const AGXDOD_ADAPTER *a, LONGLONG qpc)
{
    return a->qpf ? (uint64_t)qpc * 1000000ull / (uint64_t)a->qpf : 0;
}

/* 072: us since the 2B start (a difference, so the multiply above never overflows) */
static uint64_t agxdod_now_us(const AGXDOD_ADAPTER *a)
{
    return agxdod_us(a, agxdod_qpc() - a->t0_qpc);
}

/* 075: one value into a pacing histogram (any IRQL <= DISPATCH_LEVEL) */
static void agxdod_pace_add(AGXDOD_ADAPTER *a, struct agx_dflip_pace *p, LONGLONG d_qpc)
{
    KIRQL irql;

    if (d_qpc < 0)
        return;
    KeAcquireSpinLock(&a->pace_lk, &irql);
    agx_dflip_pace_add(p, agxdod_us(a, d_qpc));
    KeReleaseSpinLock(&a->pace_lk, irql);
}

/* 119 (DISPLAY.md 17): a coalesced frame by reason (worker, under fmx): the flip before still at the DCP, the tick latch, or anything else */
static void agxdod_dm_coalesce(AGXDOD_ADAPTER *a, BOOLEAN in_flight)
{
    KIRQL irql;
    enum agx_dmiss_why why = in_flight ? AGX_DMISS_COAL_INFLIGHT : (a->latch && (uint32_t)a->tick_n == a->pend_tick) ? AGX_DMISS_COAL_TICK : AGX_DMISS_COAL_OTHER;

    KeAcquireSpinLock(&a->pace_lk, &irql);
    agx_dmiss_coalesce(&a->dm, why);
    KeReleaseSpinLock(&a->pace_lk, irql);
}

struct agxdod_notify {
    AGXDOD_ADAPTER *a;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n;
};

static BOOLEAN agxdod_notify_thunk(PVOID ctx)
{
    struct agxdod_notify *x = (struct agxdod_notify *)ctx;

    x->a->dxgk.DxgkCbNotifyInterrupt(x->a->dxgk.DeviceHandle, &x->n);
    x->a->dxgk.DxgkCbQueueDpc(x->a->dxgk.DeviceHandle); /* as an ISR does; AgxDodDpcRoutine calls DxgkCbNotifyDpc */
    return TRUE;
}

/* IRQL <= DISPATCH_LEVEL: the notification at DIRQL under the interrupt lock (DxgkCbSynchronizeExecution, the agx_wdisp vsync pattern, DISPLAY.md 8 (048)).
 * dxgkrnl 28000 [re, 10.11]: DxgNotifyInterruptCB -> DXGDODPRESENT::NotifyInterrupt records type 5 per source (MapVidPnTargetToVidPnSource of DisplayOnlyVsync.VidPnTargetId) and
 * type 6 as two bits per source (ProgressId 0 COMPLETE, 1 FAILED); DxgkCbNotifyDpc -> ProcessDodNotifyDpc then signals the vblank and calls PresentDisplayOnlySetProgress, which sets
 * the event BLTQUEUE::PresentDisplayOnly waits on. */
static void agxdod_notify(AGXDOD_ADAPTER *a, DXGK_INTERRUPT_TYPE type, BOOLEAN failed)
{
    struct agxdod_notify x;
    BOOLEAN ret = FALSE;

    RtlZeroMemory(&x, sizeof x);
    x.a = a;
    x.n.InterruptType = type;
    if (type == DXGK_INTERRUPT_DISPLAYONLY_VSYNC) {
        x.n.DisplayOnlyVsync.VidPnTargetId = AGXDOD_TARGET_ID;
    } else {
        x.n.DisplayOnlyPresentProgress.VidPnSourceId = AGXDOD_SOURCE_ID;
        x.n.DisplayOnlyPresentProgress.ProgressId = failed ? DXGK_PRESENT_DISPLAYONLY_PROGRESS_ID_FAILED : DXGK_PRESENT_DISPLAYONLY_PROGRESS_ID_COMPLETE;
    }
    (void)a->dxgk.DxgkCbSynchronizeExecution(a->dxgk.DeviceHandle, agxdod_notify_thunk, &x, 0, &ret);
}

/* A STATUS answer into the adapter. signal: may set done_ev (IRQL <= DISPATCH_LEVEL); the ISR passes FALSE and the DPC sets it. TRUE when anything moved.
 * 072: seq_done only moves forward. The ISR, the refresh tick and the worker read STATUS concurrently and may store their answers out of order; an older answer no longer
 * moves seq_done back (which made a finished flip look in flight again) and does not overwrite shown or the state. */
static BOOLEAN agxdod_take(AGXDOD_ADAPTER *a, const struct agx_dflip_status *st, BOOLEAN signal)
{
    BOOLEAN moved = st->events ? TRUE : FALSE, current = FALSE;
    LONG old;

    for (;;) {
        old = a->seq_done;
        if (agx_dflip_seq_ge((uint32_t)old, st->seq_done)) {
            current = (uint32_t)old == st->seq_done ? TRUE : FALSE;
            break;
        }
        if (InterlockedCompareExchange(&a->seq_done, (LONG)st->seq_done, old) == old) {
            InterlockedExchange64(&a->t_done_qpc, agxdod_qpc()); /* 075: the scan hold counts from here */
            moved = TRUE;
            current = TRUE;
            break;
        }
    }
    if (st->events)
        InterlockedOr(&a->ev, (LONG)st->events);
    if (a->el2_latch && agx_dflip_seq_ge(st->committed, st->seq_done) && (LONG)(st->committed - st->seq_done) > a->dcpq_max)
        InterlockedExchange(&a->dcpq_max, (LONG)(st->committed - st->seq_done)); /* 077: diagnostics only, a lost race costs one sample */
    if (current) {
        InterlockedExchange(&a->shown, (LONG)st->shown);
        InterlockedExchange(&a->st_state, (LONG)st->state);
        InterlockedExchange(&a->st_err, (LONG)st->err);
    }
    if (agx_dflip_seq_ge(st->seq_done, a->seq_want) && InterlockedExchange(&a->lat_open, 0) == 1) /* the flip just finished: its latency, once */
        agx_dflip_lat_add(&a->lat, agxdod_us(a, agxdod_qpc() - a->t_show_qpc));
    if (moved && signal)
        KeSetEvent(&a->done_ev, IO_NO_INCREMENT, FALSE);
    return moved;
}

static BOOLEAN agxdod_poll(AGXDOD_ADAPTER *a, BOOLEAN signal)
{
    struct agx_dflip_status st;

    InterlockedIncrement(&a->n_poll);
    if (agx_wflip_status(&st) != 0)
        return FALSE;
    return agxdod_take(a, &st, signal);
}

static BOOLEAN agxdod_in_flight(const AGXDOD_ADAPTER *a)
{
    return agx_dflip_seq_ge((uint32_t)a->seq_done, a->seq_want) ? FALSE : TRUE;
}

/* PASSIVE / APC: wait until the flip posted last has finished (boot framebuffer, stop, visibility). FALSE on a refusal, DEAD, a stall or the timeout (*why set). */
static BOOLEAN agxdod_flip_wait(AGXDOD_ADAPTER *a, LONG ms, const char **why)
{
    uint64_t t0 = agxdod_now_us(a);
    LARGE_INTEGER tmo;

    tmo.QuadPart = -10000; /* 1 ms: the flip SPI and the refresh tick normally wake us first */
    if (agxdod_in_flight(a))
        (void)agxdod_poll(a, FALSE);
    for (;;) {
        uint64_t now = agxdod_now_us(a);
        enum agx_dflip_wait w = agx_dflip_wait_judge(a->seq_want, (uint32_t)a->seq_done, (uint32_t)a->ev, now, a->t_show_us, t0, 0, FALSE);

        if (w == AGX_DFLIP_WAIT_READY)
            return TRUE;
        if (w != AGX_DFLIP_WAIT_MORE) {
            *why = agx_dflip_wait_name(w);
            return FALSE;
        }
        if (now - t0 > (uint64_t)ms * 1000u) {
            *why = "a flip did not finish in time";
            return FALSE;
        }
        (void)KeWaitForSingleObject(&a->done_ev, Executive, KernelMode, FALSE, &tmo);
        (void)agxdod_poll(a, FALSE); /* the SPI may be absent (an FD without the _CRS line) or late: ask directly */
    }
}

/* 075: the worker's view of a finished flip (under fmx or with the worker stopped): the ring's front moves and the old front gets its scan hold, counted from when a STATUS
 * answer first showed the flip done. Also the present-to-done histogram of a frame's flip. */
static void agxdod_ring_sync(AGXDOD_ADAPTER *a)
{
    LONGLONG td;

    if (a->ring.inflight == AGX_DFLIP_NONE || agxdod_in_flight(a))
        return;
    td = a->t_done_qpc ? a->t_done_qpc : agxdod_qpc();
    if (a->t_frame_qpc)
        agxdod_pace_add(a, &a->pd, td - a->t_frame_qpc);
    if (a->misslog && a->t_done_qpc) {
        /* 119 (DISPLAY.md 17): the flip's done time on our tick grid (tick 0 = tick_anchor): the DCP's cadence against our 120.000 Hz */
        KIRQL irql;
        int64_t tns = agx_dflip_ticks_ns((int64_t)(td - a->t0_qpc), (uint64_t)a->qpf) - (int64_t)a->tick_anchor * 100;

        KeAcquireSpinLock(&a->pace_lk, &irql);
        agx_dmiss_gone(&a->dm, tns, a->hz);
        KeReleaseSpinLock(&a->pace_lk, irql);
    }
    a->t_frame_qpc = 0;
    agx_dflip_ring_done(&a->ring, agxdod_us(a, td - a->t0_qpc), a->hold_us);
}

static int64_t agxdod_show(AGXDOD_ADAPTER *a, uint8_t slot)
{
    uint64_t arg[5], r[6];
    int64_t x0;

    agx_dflip_show_args(slot, a->mode.width, a->mode.height, slot == AGX_DFLIP_SLOT_BOOT ? a->probe.stride : a->stride, arg);
    a->t_show_qpc = agxdod_qpc();
    x0 = agx_wflip_call(AGX_DFLIP_OP_SHOW, arg, r);
    if (x0 == 0) {
        a->t_show_us = agxdod_us(a, a->t_show_qpc - a->t0_qpc);
        a->inflight_slot = slot;
        a->seq_want = (uint32_t)r[0];
        if (a->seq_want - (uint32_t)a->seq_done > a->depth_max)
            a->depth_max = a->seq_want - (uint32_t)a->seq_done; /* 077: 1 = this flip alone; more would be a queue */
        InterlockedExchange(&a->lat_open, 1);
        agx_dflip_ring_posted(&a->ring, slot); /* 075 */
        a->t_frame_qpc = 0;
    } else if (x0 == AGX_DFLIP_E_BUSY) {
        a->busy++;
    }
    return x0;
}

/* 072: 2A after a 2B end that left a buffer of ours on screen goes into that buffer (DisplayMode 2 only; the adapter is zeroed, so copy_slot is checked with cfg_mode) */
static BOOLEAN agxdod_on_ours(const AGXDOD_ADAPTER *a)
{
    return a->cfg_mode == 2u && !a->flip && a->copy_slot < AGX_DFLIP_NBUF_MAX && a->mapped[a->copy_slot] ? TRUE : FALSE;
}

static void agxdod_target(const AGXDOD_ADAPTER *a, uint8_t **va, uint32_t *pitch)
{
    if (agxdod_on_ours(a)) {
        *va = a->buf[a->copy_slot].va;
        *pitch = a->stride;
    } else {
        *va = a->fb;
        *pitch = a->mode.pitch;
    }
}

/* 072: before the boot framebuffer goes back on screen after a 2B end, it gets what the panel shows now (the buffer of ours STATUS names), not the frame of the last 2A copy */
static void agxdod_carry(AGXDOD_ADAPTER *a)
{
    uint32_t s = (uint32_t)a->shown;
    struct agx_fb_rect whole;

    if (s >= AGX_DFLIP_NBUF_MAX || !a->mapped[s])
        return;
    whole.left = whole.top = 0;
    whole.right = (int32_t)a->mode.width;
    whole.bottom = (int32_t)a->mode.height;
    (void)agx_fb_blit(a->fb, a->mode.pitch, a->buf[s].va, a->stride, a->mode.width, a->mode.height, &whole, 1);
}

/* The boot framebuffer back on screen and waited for (stop, visibility off, a refusal). TRUE when it is shown. carry: copy the panel's picture into it first. */
static BOOLEAN agxdod_to_boot(AGXDOD_ADAPTER *a, BOOLEAN carry)
{
    const char *why = "-";
    int64_t x0;

    (void)agxdod_flip_wait(a, AGXDOD_FLIP_WAIT_MS, &why); /* one flip in flight at most */
    if ((uint32_t)a->shown == AGX_DFLIP_SLOT_BOOT && !agxdod_in_flight(a))
        return TRUE;
    if (carry)
        agxdod_carry(a);
    x0 = agxdod_show(a, AGX_DFLIP_SLOT_BOOT);
    if (x0 != 0) {
        agxdod_log("2B: SHOW boot framebuffer -> %lld (%s), shown 0x%x, state %ld err 0x%lx (after: %s)\n", (long long)x0, agx_dflip_err_name(x0), (unsigned)a->shown,
                   (long)a->st_state, (unsigned long)a->st_err, why);
        return FALSE;
    }
    (void)agxdod_flip_wait(a, AGXDOD_BOOT_WAIT_MS, &why);
    agxdod_ring_sync(a);
    agx_dflip_ring_invalidate(&a->ring); /* 075: the next frame of ours is copied whole */
    return (uint32_t)a->shown == AGX_DFLIP_SLOT_BOOT ? TRUE : FALSE;
}

/* End 2B for this start: the boot framebuffer on screen, every later frame a 2A copy (whole first). 072: when the boot framebuffer does not come back (a flip stuck in flight, a
 * dead service) the 2A copies go into the buffer of ours the panel still scans, so the desktop stays live instead of frozen, and the worker keeps trying the boot framebuffer. */
static void agxdod_flip_off(AGXDOD_ADAPTER *a, const char *why)
{
    BOOLEAN boot;

    if (!a->flip)
        return;
    boot = agxdod_to_boot(a, TRUE);
    a->flip = FALSE;
    a->post_stale = TRUE;
    agx_dflip_ring_invalidate(&a->ring);
    a->flip_fails++;
    (void)agxdod_poll(a, FALSE);
    a->copy_slot = boot ? (uint8_t)AGX_DFLIP_SLOT_BOOT : agx_dflip_copy_slot((uint32_t)a->shown);
    a->flush_req = TRUE;
    agxdod_log("2B off: %s; boot framebuffer %s (shown 0x%x, state %ld err 0x%lx, events 0x%x, seq want %u done %ld), %lu flips: 2A copies into %s from now on\n", why,
               boot ? "on screen" : "NOT confirmed", (unsigned)a->shown, (long)a->st_state, (unsigned long)a->st_err, (unsigned)a->ev, (unsigned)a->seq_want, (long)a->seq_done,
               (unsigned long)a->flips, agxdod_on_ours(a) ? "the buffer of ours on screen (boot framebuffer retried)" : "the boot framebuffer");
}

/* 076 (DISPLAY.md 10.15): the pointer for the frame being built (worker, under fmx): the shape into cur_draw when it changed, the position; NULL = nothing to draw. Clears cur_dirty:
 * the frame carries the newest state. */
static const struct agx_dcur_shape *agxdod_cur_take(AGXDOD_ADAPTER *a, int32_t *x, int32_t *y)
{
    KIRQL irql;
    BOOLEAN draw;

    InterlockedExchange(&a->cur_dirty, 0);
    KeAcquireSpinLock(&a->cur_lk, &irql);
    if (a->cur_draw_gen != a->cur_gen) {
        RtlCopyMemory(a->cur_draw, a->cur_live, sizeof *a->cur_draw);
        a->cur_draw_gen = a->cur_gen;
    }
    *x = a->cur_x;
    *y = a->cur_y;
    draw = a->cur_vis && a->cur_have;
    KeReleaseSpinLock(&a->cur_lk, irql);
    return draw ? a->cur_draw : NULL;
}

static void agxdod_bufs(const AGXDOD_ADAPTER *a, uint8_t **bv)
{
    unsigned i;

    for (i = 0; i < AGX_DFLIP_NBUF_MAX; i++)
        bv[i] = a->buf[i].va;
}

/* 080 (DISPLAY.md 10.19): the CPU wrote bb of flip buffer s (worker, under fmx; NULL = the whole buffer). dart-disp reads it uncached, so before the post:
 * DisplayFlipCache 1 (cached) cleans those rows to the point of coherency, 0 (write-combined) drains the write-combine buffers (KeMemoryBarrier, DSB SY), 2 leaves it to the
 * DSB SY inside the SHOW hypercall (078). */
static void agxdod_buf_written(AGXDOD_ADAPTER *a, uint8_t s, const struct agx_fb_rect *bb)
{
    uint64_t off = 0, len = 0;

    if (s >= AGX_DFLIP_NBUF_MAX || !a->buf[s].va || a->fcache == AGX_DFLIP_CACHE_OLD)
        return;
    if (a->fcache == AGX_DFLIP_CACHE_CLEAN) {
        if (bb == NULL)
            len = a->buf[s].bytes;
        else
            (void)agx_dflip_rows_span(bb, a->stride, a->mode.height, &off, &len);
        if (len > a->fc_clean_max)
            a->fc_clean_max = len;
    }
    agx_wflip_buf_clean(&a->buf[s], off, len);
    a->fc_cleans++;
}

/* 083 (DISPLAY.md 10.20): one blit, split into row bands over the copy helpers when it is big (the worker copies the first band itself and waits for the rest). Every caller
 * holds fmx, so one split blit runs at a time. A blit below AGXDOD_CP_SPLIT, or with no helpers, is agx_fb_blit. PASSIVE. */
static agx_status agxdod_blit(void *ctx, uint8_t *dst, uint32_t dp, const uint8_t *src, uint32_t sp, uint32_t w, uint32_t h, const struct agx_fb_rect *r, unsigned n)
{
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)ctx;
    agx_status ast;
    unsigned parts, i;

    if (!a->ncp || agx_fb_rects_bytes(r, n) < AGXDOD_CP_SPLIT || !agx_fb_rects_ok(r, n, w, h))
        return agx_fb_blit(dst, dp, src, sp, w, h, r, n);
    parts = agx_fb_bands(r, n, a->ncp + 1u, a->cpj.e);
    if (parts < 2u)
        return agx_fb_blit(dst, dp, src, sp, w, h, r, n);
    a->cpj.dst = dst;
    a->cpj.src = src;
    a->cpj.dp = dp;
    a->cpj.sp = sp;
    a->cpj.w = w;
    a->cpj.h = h;
    a->cpj.r = r;
    a->cpj.n = n;
    KeClearEvent(&a->cp_done);
    InterlockedExchange(&a->cp_left, (LONG)(parts - 1u));
    for (i = 1; i < parts; i++)
        KeSetEvent(&a->cp[i - 1u].go, IO_NO_INCREMENT, FALSE);
    ast = agx_fb_blit_band(dst, dp, src, sp, w, h, r, n, a->cpj.e[0], a->cpj.e[1]);
    (void)KeWaitForSingleObject(&a->cp_done, Executive, KernelMode, FALSE, NULL);
    a->cp_splits++;
    return ast;
}

/* 083: a copy helper. It copies band i + 1 of the blit agxdod_blit posted (the same checks as the worker's band, so it writes only when the worker's band does). */
static VOID agxdod_cp_thread(PVOID ctx)
{
    struct agxdod_cp *c = (struct agxdod_cp *)ctx;
    AGXDOD_ADAPTER *a = c->a;

    (void)KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY - 1);
    for (;;) {
        (void)KeWaitForSingleObject(&c->go, Executive, KernelMode, FALSE, NULL);
        if (a->cp_stop)
            break;
        (void)agx_fb_blit_band(a->cpj.dst, a->cpj.dp, a->cpj.src, a->cpj.sp, a->cpj.w, a->cpj.h, a->cpj.r, a->cpj.n, a->cpj.e[c->i + 1u], a->cpj.e[c->i + 2u]);
        if (InterlockedDecrement(&a->cp_left) == 0)
            KeSetEvent(&a->cp_done, IO_NO_INCREMENT, FALSE);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* 083: the worker must wake by t_us (a hold end, the KMD gate's end) */
static void agxdod_wake_by(AGXDOD_ADAPTER *a, uint64_t t_us)
{
    if (t_us != UINT64_MAX && (a->wake_at_us == 0 || t_us < a->wake_at_us))
        a->wake_at_us = t_us;
}

/* 083: the shadow catches up with a direct present (worker, under fmx): its rectangles back from the flip buffer that holds them, once, before anything reads the shadow */
static void agxdod_lag_refresh(AGXDOD_ADAPTER *a)
{
    uint8_t *bv[AGX_DFLIP_NBUF_MAX];
    uint64_t px = 0;
    LONGLONG t0;

    if (!a->lag || !agx_dcur_lagging(a->lag))
        return;
    agxdod_bufs(a, bv);
    t0 = agxdod_qpc();
    if (agx_dcur_shadow_refresh(a->shadow, a->spitch, bv, a->stride, a->mode.width, a->mode.height, a->lag, &px, &a->blitter) != AGX_OK) {
        agx_dcur_lag_clear(a->lag);
        a->shadow_ok = FALSE; /* no desktop any more: the next present copies whole */
        agx_dflip_ring_invalidate(&a->ring);
        return;
    }
    a->n_refresh++;
    a->cb_refresh += px * 4u;
    a->cus_refresh += agxdod_us(a, agxdod_qpc() - t0);
}

/* 078 (DISPLAY.md 10.17): the present's rectangles into the shadow, and into every flip buffer's damage. The source is read only inside them; the first present, a present
 * after one that never reached the shadow, and a present that changed everything are copied whole. A bad rectangle: the whole source (best effort), as 077 copied whole.
 * 083: a shadow that lags behind a direct present catches up first (a whole copy replaces it). */
static void agxdod_shadow_take(AGXDOD_ADAPTER *a, const struct agxdod_job *j)
{
    struct agx_fb_rect whole;
    LONG lost = a->shadow_lost;
    _Bool all = (j->all || !a->shadow_ok || lost != a->shadow_lost_seen) ? 1 : 0;
    agx_status ast = AGX_EINVAL;

    whole.left = whole.top = 0;
    whole.right = (int32_t)a->mode.width;
    whole.bottom = (int32_t)a->mode.height;
    a->shadow_lost_seen = lost;
    if (j->band && (all || !a->shadow_ok)) {
        /* 119: only the rectangles' rows are mapped, but the shadow wants the whole source (it changed state after the DDI looked): take the rectangles if the shadow is
         * live, and make the next present copy whole (the DDI then locks it whole) */
        a->band_refused++;
        InterlockedIncrement(&a->shadow_lost);
        all = 0;
        if (!a->shadow_ok)
            return;
    }
    if (!all)
        agxdod_lag_refresh(a);
    if (!all && a->shadow_ok)
        ast = agx_fb_blit_with(&a->blitter, a->shadow, a->spitch, j->src, j->pitch, a->mode.width, a->mode.height, j->r, j->n);
    if (ast != AGX_OK && !j->band) {
        all = 1;
        ast = agx_fb_blit_with(&a->blitter, a->shadow, a->spitch, j->src, j->pitch, a->mode.width, a->mode.height, &whole, 1);
    }
    if (ast != AGX_OK) {
        a->shadow_ok = FALSE; /* nothing was written (agx_fb_blit checks first); no flip buffer is built until a present fills it */
        return;
    }
    if (a->lag)
        agx_dcur_lag_clear(a->lag); /* a whole copy, or the refresh above */
    if (all)
        a->sh_whole++;
    a->shadow_ok = TRUE;
    agx_dflip_ring_damage(&a->ring, j->r, j->n, all);
}

/* 083: the pending frame was just created in slot s (not coalesced into one): with the latch it leaves at a later tick than this one */
static void agxdod_pending_new(AGXDOD_ADAPTER *a, BOOLEAN created)
{
    if (!created)
        return;
    a->pend_tick = (uint32_t)a->tick_n;
    a->t_pend_qpc = agxdod_qpc();
}

/* 083: a present that covers DisplayFlipDirect percent of the screen, straight into a flip buffer that is writable now (one copy of DWM's source; the shadow lags until
 * something reads it). FALSE: not taken (too small, no writable buffer, a failure before any write): the shadow path follows. */
static BOOLEAN agxdod_direct(AGXDOD_ADAPTER *a, const struct agxdod_job *j, _Bool all)
{
    uint8_t *bv[AGX_DFLIP_NBUF_MAX];
    const struct agx_dcur_shape *cs = NULL;
    struct agx_fb_rect bb;
    int32_t cx = 0, cy = 0;
    uint64_t fs = 0, fsrc = 0;
    BOOLEAN created;
    LONGLONG tc;
    uint8_t s;

    if (!a->lag || !agx_dcur_direct_ok(a->lag, j->r, j->n, all, a->mode.width, a->mode.height, a->direct_pct))
        return FALSE;
    s = agx_dflip_ring_pick_now(&a->ring, agxdod_now_us(a), NULL);
    if (s >= a->nbuf) {
        a->n_direct_nobuf++;
        return FALSE;
    }
    if (s == a->ring.pending || a->frame_due) {
        a->coalesced++; /* 077: the pending frame (or a due one) is replaced, never queued */
        agxdod_dm_coalesce(a, agxdod_in_flight(a)); /* 119 */
    }
    created = a->ring.pending >= a->nbuf ? TRUE : FALSE;
    if (a->hwcur)
        cs = agxdod_cur_take(a, &cx, &cy);
    agxdod_bufs(a, bv);
    tc = agxdod_qpc();
    if (agx_dcur_build_direct(&a->ring, bv, a->stride, s, a->shadow, a->spitch, j->src, j->pitch, a->mode.width, a->mode.height, j->r, j->n, all, cs, cx, cy, a->scratch, a->lag,
                              &fs, &fsrc, &bb, &a->blitter) != AGX_OK) {
        if (a->hwcur)
            InterlockedExchange(&a->cur_dirty, 1);
        return FALSE;
    }
    agxdod_buf_written(a, s, &bb); /* 080 */
    a->cb_present += (fs + fsrc) * 4u;
    a->cus_present += agxdod_us(a, agxdod_qpc() - tc);
    a->n_direct++;
    if (all) {
        a->sh_whole++;
        a->whole++;
    }
    if (fs + fsrc > a->sh_copy_max)
        a->sh_copy_max = fs + fsrc;
    a->shadow_ok = TRUE;
    a->frame_due = FALSE;
    a->t_pending_qpc = j->t_ddi_qpc;
    agxdod_pending_new(a, created);
    return TRUE;
}

/* One present (the worker, under fmx). 2B (083): its rectangles into the shadow, or a big one straight into a free flip buffer, and nothing else: no wait for a buffer, a
 * tick or a flip, so the progress follows at once. The flip buffer of a shadow present is built by agxdod_frame_build after the progress. TRUE when the frame is in the
 * shadow or a buffer of ours or, in 2A, in the buffer on screen. */
static BOOLEAN agxdod_frame(AGXDOD_ADAPTER *a, const struct agxdod_job *j)
{
    struct agx_fb_rect whole;
    uint32_t pitch;
    uint8_t *dst;
    agx_status ast;
    LONGLONG tc;

    whole.left = whole.top = 0;
    whole.right = (int32_t)a->mode.width;
    whole.bottom = (int32_t)a->mode.height;
    a->frames++;
    if (a->flip) {
        LONG lost = a->shadow_lost;
        _Bool all = (j->all || !a->shadow_ok || lost != a->shadow_lost_seen) ? 1 : 0;

        agxdod_ring_sync(a);
        tc = agxdod_qpc();
        if (!(j->band && all) && agxdod_direct(a, j, all)) { /* 119: a whole direct copy needs the whole source; a row band goes to shadow_take, which refuses it */
            a->shadow_lost_seen = lost;
            agxdod_pace_add(a, &a->pc, agxdod_qpc() - tc);
            return TRUE;
        }
        tc = agxdod_qpc();
        agxdod_shadow_take(a, j); /* 078: the one authoritative desktop; a frame that then goes 2A still leaves its damage in every buffer */
        agxdod_pace_add(a, &a->pc, agxdod_qpc() - tc);
        a->cus_present += agxdod_us(a, agxdod_qpc() - tc);
        a->cb_present += a->sh_whole_last == a->sh_whole ? agx_fb_rects_bytes(j->r, j->n) : (uint64_t)a->spitch * a->mode.height;
        a->sh_whole_last = a->sh_whole;
        if (!a->shadow_ok) {
            agx_dflip_ring_invalidate(&a->ring); /* no shadow yet: every buffer is copied whole once it is filled */
            a->frame_due = FALSE;
            return FALSE;
        }
        a->n_shadow++;
        if (a->frame_due)
            a->n_due_drop++; /* the due frame before was never built: this one replaces it in the shadow */
        a->frame_due = TRUE;
        a->t_due_qpc = j->t_ddi_qpc;
        a->t_due_set_qpc = agxdod_qpc();
        return TRUE;
    }
    /* 2A: the POST buffer the boot framebuffer scan-out reads, or (072) the buffer of ours still on screen */
    agxdod_target(a, &dst, &pitch);
    if (j->band) {
        /* 119: a row band reached 2A (2B ended after the DDI): the rectangles only, the next present copies whole (post_stale); the pointer waits for it */
        ast = agx_fb_blit(dst, pitch, j->src, j->pitch, a->mode.width, a->mode.height, j->r, j->n);
        a->post_stale = TRUE;
        a->band_refused++;
        a->copies++;
        return ast == AGX_OK ? TRUE : FALSE;
    }
    if (a->post_stale || j->all) {
        ast = agx_fb_blit(dst, pitch, j->src, j->pitch, a->mode.width, a->mode.height, &whole, 1);
        a->post_stale = FALSE;
        a->whole++;
        if (a->hwcur)
            RtlZeroMemory(&a->cst->drawn, sizeof a->cst->drawn); /* 076: the whole copy erased the pointer */
    } else {
        ast = agx_fb_blit(dst, pitch, j->src, j->pitch, a->mode.width, a->mode.height, j->r, j->n);
    }
    if (a->hwcur && ast == AGX_OK) {
        /* 076: in place: DWM's pixels back where the old pointer was, then the pointer at its new place */
        int32_t cx = 0, cy = 0;
        const struct agx_dcur_shape *cs = agxdod_cur_take(a, &cx, &cy);
        struct agx_fb_rect bb = agx_dcur_frame_rect(a->cst, cs, cx, cy, a->mode.width, a->mode.height);

        if (!agx_dcur_empty(&bb))
            ast = agx_fb_blit(dst, pitch, j->src, j->pitch, a->mode.width, a->mode.height, &bb, 1);
        if (ast == AGX_OK)
            agx_dcur_put_over(dst, pitch, j->src, j->pitch, a->mode.width, a->mode.height, cs, cx, cy, a->cst);
    }
    if (agxdod_on_ours(a))
        agxdod_buf_written(a, a->copy_slot, NULL); /* 080: 2A into the buffer of ours the panel scans (072 fallback, rare): the whole buffer */
    a->copies++;
    return ast == AGX_OK ? TRUE : FALSE;
}

/* 083: the due present's flip buffer (worker, under fmx, after its progress): a buffer writable now (agx_dflip_ring_pick_now: never the front, the flip in flight, or a
 * buffer whose scan hold runs), brought up to date from the shadow with the newest pointer (agx_dcur_build, 078). No writable buffer: the frame stays due and the worker
 * wakes when the hold ends (or at the flip's done event). */
static void agxdod_frame_build(AGXDOD_ADAPTER *a)
{
    uint8_t *bv[AGX_DFLIP_NBUF_MAX];
    const struct agx_dcur_shape *cs = NULL;
    struct agx_fb_rect bb;
    int32_t cx = 0, cy = 0;
    uint64_t copied = 0, free_at = UINT64_MAX;
    _Bool all = 0;
    BOOLEAN created;
    LONGLONG tc;
    agx_status ast;
    uint8_t s;

    if (!a->flip || !a->frame_due || !a->shadow_ok)
        return;
    agxdod_ring_sync(a);
    s = agx_dflip_ring_pick_now(&a->ring, agxdod_now_us(a), &free_at);
    if (s >= a->nbuf) {
        agxdod_wake_by(a, free_at);
        return;
    }
    agxdod_lag_refresh(a);
    if (!a->shadow_ok)
        return;
    if (s == a->ring.pending) {
        a->coalesced++; /* 077: a newer DWM frame replaces the pending one, which never left: dropped, not queued */
        agxdod_dm_coalesce(a, agxdod_in_flight(a)); /* 119 */
    }
    created = a->ring.pending >= a->nbuf ? TRUE : FALSE;
    agxdod_pace_add(a, &a->pw, agxdod_qpc() - a->t_due_set_qpc); /* 083: due -> built (the wait for a writable buffer) */
    if (a->hwcur)
        cs = agxdod_cur_take(a, &cx, &cy);
    agxdod_bufs(a, bv);
    tc = agxdod_qpc();
    /* 078: the buffer from the shadow (every rectangle since its last write, the pointer it holds), then the newest pointer over the shadow's pixels */
    ast = agx_dcur_build_ex(&a->ring, bv, a->stride, s, a->shadow, a->spitch, a->mode.width, a->mode.height, cs, cx, cy, a->scratch, &copied, &all, &bb, &a->blitter);
    if (ast == AGX_OK)
        agxdod_buf_written(a, s, &bb); /* 080: the stores in DRAM before agxdod_post names the buffer */
    a->t_copied_qpc = agxdod_qpc();
    agxdod_pace_add(a, &a->pb, a->t_copied_qpc - tc);
    a->cb_build += copied * 4u;
    a->cus_build += agxdod_us(a, a->t_copied_qpc - tc);
    if (copied > a->sh_copy_max)
        a->sh_copy_max = copied;
    if (ast != AGX_OK) {
        agx_dflip_ring_invalidate(&a->ring);
        if (a->hwcur)
            InterlockedExchange(&a->cur_dirty, 1);
        return;
    }
    if (all)
        a->whole++;
    a->n_built++;
    a->frame_due = FALSE;
    a->t_pending_qpc = a->t_due_qpc;
    agxdod_pending_new(a, created);
}

/* 076 (DISPLAY.md 10.15): a pointer-only frame at the tick after the pointer moved (worker, under fmx, no DWM frame due). 2B (078): a buffer writable now (083: never a wait;
 * none = the frame stays due, cur_tick kept, and the worker wakes when the hold ends), or the pending one, brought up to date from the shadow with the pointer at its newest
 * place (agx_dcur_build, the same rule as a present's frame), then agxdod_post flips it like any frame. 2A: in place in the scanned buffer. */
static void agxdod_ptr_frame(AGXDOD_ADAPTER *a)
{
    uint8_t *bv[AGX_DFLIP_NBUF_MAX], *dst, t;
    const struct agx_dcur_shape *cs;
    int32_t cx = 0, cy = 0;
    uint64_t copied = 0, free_at = UINT64_MAX;
    uint32_t pitch;
    agx_status ast;
    BOOLEAN created;
    LONGLONG tc;

    if (!a->hwcur || !a->cur_tick)
        return;
    if (!a->cur_dirty || !a->visible) {
        InterlockedExchange(&a->cur_tick, 0);
        return;
    }
    if (a->flip) {
        if (!a->shadow_ok) {
            InterlockedExchange(&a->cur_tick, 0);
            return; /* no desktop yet: the first present draws the pointer */
        }
        agxdod_ring_sync(a);
        t = agx_dflip_ring_pick_now(&a->ring, agxdod_now_us(a), &free_at);
        if (t >= a->nbuf) {
            agxdod_wake_by(a, free_at); /* 083: cur_tick stays: built as soon as the buffer is writable */
            return;
        }
        InterlockedExchange(&a->cur_tick, 0);
        agxdod_lag_refresh(a);
        if (!a->shadow_ok)
            return;
        if (t == a->ring.pending)
            a->cur_merged++; /* 077: the pointer moves inside the pending frame (the newest position only) */
        created = a->ring.pending >= a->nbuf ? TRUE : FALSE;
        cs = agxdod_cur_take(a, &cx, &cy);
        agxdod_bufs(a, bv);
        tc = agxdod_qpc();
        {
            struct agx_fb_rect bb;

            ast = agx_dcur_build_ex(&a->ring, bv, a->stride, t, a->shadow, a->spitch, a->mode.width, a->mode.height, cs, cx, cy, a->scratch, &copied, NULL, &bb, &a->blitter);
            if (ast == AGX_OK)
                agxdod_buf_written(a, t, &bb); /* 080 */
        }
        a->cb_build += copied * 4u;
        a->cus_build += agxdod_us(a, agxdod_qpc() - tc);
        if (ast != AGX_OK) {
            a->cur_deferred++;
            InterlockedExchange(&a->cur_dirty, 1);
            return;
        }
        if (copied > a->cur_copy_max)
            a->cur_copy_max = copied;
        a->cur_frames++;
        if (created)
            a->t_pending_qpc = tc;
        agxdod_pending_new(a, created);
        return;
    }
    InterlockedExchange(&a->cur_tick, 0);
    if (a->post_stale) {
        InterlockedExchange(&a->cur_dirty, 1); /* the next DWM frame copies whole and draws the pointer */
        return;
    }
    agxdod_target(a, &dst, &pitch);
    cs = agxdod_cur_take(a, &cx, &cy);
    agx_dcur_move_in_place(dst, pitch, a->mode.width, a->mode.height, cs, cx, cy, a->cst);
    if (agxdod_on_ours(a))
        agxdod_buf_written(a, a->copy_slot, NULL); /* 080 */
    a->cur_w_frames++;
}

/* 079: EL2's counters and the DCP's stamp of the last commit (op 7), once per new commit: the submit and the stamp placed on our tick grid. The guest's QPC is taken right after
 * the call and stands for EL2's counter at that moment (the call takes a few us); EL2's times are moved over by their distance from it. The DCP's stamp is taken as a CNTPCT
 * time [INFERRED; the "dcp_flip: clock" line shows the offset]. */
static void agxdod_times(AGXDOD_ADAPTER *a)
{
    uint64_t arg[5] = {0, 0, 0, 0, 0}, r[6];
    uint64_t f;
    uint32_t seq;
    int64_t now_ns, sub_ns, dcp_ns, lag;
    LONGLONG q;

    if (agx_wflip_call(AGX_DFLIP_OP_TIMES, arg, r) != 0) {
        a->times = FALSE;
        return;
    }
    q = agxdod_qpc();
    f = r[5] & 0xffffffffu;
    seq = (uint32_t)(r[5] >> 32);
    if (!f || !r[2] || seq == a->times_seq)
        return;
    a->times_seq = seq;
    /* ns since the grid's tick 0 (tick_anchor, 100 ns since t0_qpc) */
    now_ns = agx_dflip_ticks_ns((int64_t)(q - a->t0_qpc), (uint64_t)a->qpf) - (int64_t)a->tick_anchor * 100;
    sub_ns = now_ns - agx_dflip_ticks_ns((int64_t)(r[0] - r[4]), f);
    dcp_ns = now_ns - agx_dflip_ticks_ns((int64_t)(r[0] - r[2]), f);
    lag = agx_dflip_ticks_ns((int64_t)(r[3] - r[2]), f);
    if (lag < 0 || lag > 1000000000ll) {
        a->times_bad++; /* not one clock, or a stale stamp */
        return;
    }
    agx_dflip_drift_add(&a->dr_sub, sub_ns, a->hz);
    agx_dflip_drift_add(&a->dr_dcp, dcp_ns, a->hz);
    a->stamp_lag_sum_ns += lag;
    if (lag > a->stamp_lag_max_ns)
        a->stamp_lag_max_ns = lag;
}

/* 075: the flip of the pending frame (the worker, under fmx). 083: a step, never a wait (agx_dflip_post_rule). DisplayFlipLatch / the grid: the frame leaves at a tick
 * after it became pending (the tick wakes the worker), so flips keep the tick's even cadence. Then the flip before must be displayed (one flip at the display, 077): the
 * done event or the tick's poll wakes the worker. A frame that arrives meanwhile replaces the pending one. */
static void agxdod_post(AGXDOD_ADAPTER *a)
{
    enum agx_dflip_wait w;
    enum agx_dflip_post pr;
    uint64_t now;
    int64_t x0;
    uint8_t s;

    if (!a->flip || a->ring.pending >= a->nbuf)
        return;
    if (agxdod_in_flight(a))
        (void)agxdod_poll(a, FALSE);
    pr = agx_dflip_post_rule(TRUE, (a->latch && a->tmr) ? 1 : 0, (uint32_t)a->tick_n, a->pend_tick, agxdod_in_flight(a) ? 1 : 0);
    if (pr == AGX_DFLIP_POST_TICK)
        return;
    now = agxdod_now_us(a);
    if (pr == AGX_DFLIP_POST_FLIP) {
        w = agx_dflip_wait_judge(a->seq_want, (uint32_t)a->seq_done, (uint32_t)a->ev, now, a->t_show_us, now, 0, FALSE);
        if (w == AGX_DFLIP_WAIT_STALL)
            a->stalls++;
        if (w == AGX_DFLIP_WAIT_MORE)
            return; /* the done event or the tick's poll wakes the worker */
        if (w != AGX_DFLIP_WAIT_READY) {
            agxdod_flip_off(a, agx_dflip_wait_name(w));
            return;
        }
    }
    if (a->ev & (AGX_DFLIP_EV_DEAD | AGX_DFLIP_EV_FAIL)) {
        w = agx_dflip_wait_judge(a->seq_want, (uint32_t)a->seq_done, (uint32_t)a->ev, now, a->t_show_us, now, 0, FALSE);
        if (w != AGX_DFLIP_WAIT_READY) {
            agxdod_flip_off(a, agx_dflip_wait_name(w));
            return;
        }
    }
    agxdod_ring_sync(a);
    s = a->ring.pending;
    if (s >= a->nbuf)
        return;
    if (!a->el2_latch && a->gate_us && a->t_done_qpc) {
        /* 077: an image without EL2's latch gate reports a flip done at the DCP's reply; the panel latches it at the next vblank, so the next flip waits the gate out (083: the
         * worker wakes at its end) */
        uint64_t left = agx_dflip_gate_left(now, agxdod_us(a, a->t_done_qpc - a->t0_qpc), a->gate_us);

        if (left) {
            if (!a->t_gate_qpc)
                a->t_gate_qpc = agxdod_qpc();
            agxdod_wake_by(a, now + left);
            return;
        }
        if (a->t_gate_qpc) {
            a->gated++;
            agxdod_pace_add(a, &a->pg, agxdod_qpc() - a->t_gate_qpc);
            a->t_gate_qpc = 0;
        }
    }
    if (a->times)
        agxdod_times(a); /* 079: the flip before this one is committed and displayed: its submit and DCP stamp */
    agxdod_pace_add(a, &a->pl, agxdod_qpc() - a->t_pend_qpc); /* 083: pending -> SHOW (the tick, the flip before) */
    x0 = agxdod_show(a, s);
    if (x0 == 0) {
        KIRQL irql;

        KeAcquireSpinLock(&a->pace_lk, &irql);
        agx_dmiss_post(&a->dm); /* 119 */
        KeReleaseSpinLock(&a->pace_lk, irql);
        a->t_frame_qpc = a->t_pending_qpc;
        if (++a->flips <= AGXDOD_FLIP_LOGS)
            agxdod_log("2B: flip %lu: buffer %u, seq %u, %u buffers, hold %u us, latch %u\n", (unsigned long)a->flips, (unsigned)s, (unsigned)a->seq_want, (unsigned)a->nbuf,
                       (unsigned)a->hold_us, (unsigned)a->latch);
        return;
    }
    if (x0 == AGX_DFLIP_E_BUSY) {
        /* READY was just seen, so only a flip posted elsewhere makes the service busy: the frame stays pending */
        if (a->busy <= AGXDOD_FLIP_LOGS)
            agxdod_log("2B: SHOW %u -> BUSY with no flip of ours in flight (seq want %u done %ld): frame %lu stays pending\n", (unsigned)s, (unsigned)a->seq_want,
                       (long)a->seq_done, (unsigned long)a->frames);
        return;
    }
    agxdod_log("2B: SHOW %u -> %lld (%s)\n", (unsigned)s, (long long)x0, agx_dflip_err_name(x0));
    agxdod_flip_off(a, "SHOW refused");
}

/* 075: the pacing lines every 5 s while frames come (DISPLAY.md 10.14): the histograms of the window, then reset */
static void agxdod_pace(AGXDOD_ADAPTER *a)
{
    /* 083: p2prog = present entry -> its progress; copy = the present's own copy (shadow or direct); build = a flip buffer from the shadow; hold = due -> built (the wait for a
     * writable buffer); latch = pending -> SHOW (the tick and the flip before) */
    static const char *const name[AGXDOD_NPACE] = {"vsync", "present", "p2prog", "p2done", "copy", "build", "hold", "latch", "gate"};
    struct agx_dflip_pace snap[AGXDOD_NPACE];
    struct agx_dflip_pace *src[AGXDOD_NPACE];
    uint64_t now = agxdod_now_us(a);
    ULONG skips;
    KIRQL irql;
    char line[160];
    unsigned i;

    if (now - a->t_pace_us < 5000000u)
        return;
    src[0] = &a->pv, src[1] = &a->pp, src[2] = &a->pq, src[3] = &a->pd, src[4] = &a->pc, src[5] = &a->pb, src[6] = &a->pw, src[7] = &a->pl, src[8] = &a->pg;
    KeAcquireSpinLock(&a->pace_lk, &irql);
    for (i = 0; i < AGXDOD_NPACE; i++) {
        snap[i] = *src[i];
        RtlZeroMemory(src[i], sizeof *src[i]);
    }
    skips = a->tick_skips;
    KeReleaseSpinLock(&a->pace_lk, irql);
    a->t_pace_us = now;
    if (snap[1].n == 0 && a->cur_frames + a->cur_w_frames == a->cur_frames_paced)
        return; /* no frame in the window (076: no pointer frame either) */
    a->pace_lines++;
    agxdod_log("pace %lu: %u Hz, %lu buffers, hold %lu us, latch %u, ticks skipped %lu, timer res %lu00 ns, flips %lu, late %lu, busy %lu\n", (unsigned long)a->pace_lines,
               (unsigned)a->hz, (unsigned long)a->nbuf, (unsigned long)a->hold_us, (unsigned)a->latch, (unsigned long)skips, (unsigned long)a->timer_res,
               (unsigned long)a->flips, (unsigned long)a->late, (unsigned long)a->busy);
    for (i = 0; i < AGXDOD_NPACE; i++) {
        if (i > 0 && snap[i].n == 0)
            continue;
        (void)agx_dflip_pace_line(line, (uint32_t)sizeof line, name[i], &snap[i]);
        agxdod_log("pace %lu %s\n", (unsigned long)a->pace_lines, line);
    }
    if (a->hwcur) {
        agxdod_log("pace %lu pointer: frames %lu (+%lu), 2A %lu, moves %lu, shapes %lu (refused %lu), not built %lu, copy max %llu px\n", (unsigned long)a->pace_lines,
                   (unsigned long)a->cur_frames, (unsigned long)(a->cur_frames + a->cur_w_frames - a->cur_frames_paced), (unsigned long)a->cur_w_frames,
                   (unsigned long)a->cur_moves, (unsigned long)a->cur_shapes, (unsigned long)a->cur_refused, (unsigned long)a->cur_deferred,
                   (unsigned long long)a->cur_copy_max);
        a->cur_frames_paced = a->cur_frames + a->cur_w_frames;
    }
    agxdod_log("pace %lu queue: latch %s, gate %lu us, depth max %lu, dcp held max %ld, coalesced %lu (+%lu), ptr merged %lu (+%lu), kmd gated %lu (+%lu)\n",
               (unsigned long)a->pace_lines, a->el2_latch ? "el2" : a->gate_us ? "kmd" : "off", (unsigned long)a->gate_us, (unsigned long)a->depth_max, (long)a->dcpq_max,
               (unsigned long)a->coalesced, (unsigned long)(a->coalesced - a->coalesced_paced), (unsigned long)a->cur_merged, (unsigned long)(a->cur_merged - a->cur_merged_paced),
               (unsigned long)a->gated, (unsigned long)(a->gated - a->gated_paced));
    if (a->times && a->dr_dcp.n) {
        /* 079: where the flips reach EL2 (sub) and the DCP (dcp, its stamp) on our tick grid. Locked: drift ~0 and no wraps. A beat of f Hz between the flips and the grid drifts
         * f x period per s. The panel's own vblank is not visible on this interface (DISPLAY.md 10.18): with the panel pinned at 120 Hz (dcp_zc fixed_rr) the residual is
         * the DCP clock against ours, which the EL2 clock line gives (drift ppb). */
        int64_t ds = agx_dflip_drift_ns_per_s(&a->dr_sub), dd = agx_dflip_drift_ns_per_s(&a->dr_dcp);
        uint32_t per = agx_dflip_gate_us(a->hz, 100u);

        agxdod_log("pace %lu grid (079): cadence %s, gate %lu us from the %s, commits %lu, sub phase mean %ld min %ld max %ld us drift %ld us/s wraps %lu, dcp phase mean %ld "
                   "min %ld max %ld us drift %ld us/s wraps %lu (beat %ld mHz), stamp lag mean %ld max %ld us, bad %lu\n",
                   (unsigned long)a->pace_lines, a->grid ? "grid" : "077", (unsigned long)a->gate_us, a->grid_sub ? "submit" : "commit", (unsigned long)a->dr_dcp.n,
                   (long)(a->dr_sub.ph_sum / (int64_t)(a->dr_sub.n ? a->dr_sub.n : 1) / 1000), (long)(a->dr_sub.ph_min / 1000), (long)(a->dr_sub.ph_max / 1000),
                   (long)(ds / 1000), (unsigned long)a->dr_sub.wraps, (long)(a->dr_dcp.ph_sum / (int64_t)a->dr_dcp.n / 1000), (long)(a->dr_dcp.ph_min / 1000),
                   (long)(a->dr_dcp.ph_max / 1000), (long)(dd / 1000), (unsigned long)a->dr_dcp.wraps, (long)(per ? dd / (int64_t)per : 0),
                   (long)(a->stamp_lag_sum_ns / (int64_t)a->dr_dcp.n / 1000), (long)(a->stamp_lag_max_ns / 1000), (unsigned long)a->times_bad);
        RtlZeroMemory(&a->dr_sub, sizeof a->dr_sub);
        RtlZeroMemory(&a->dr_dcp, sizeof a->dr_dcp);
        a->stamp_lag_sum_ns = a->stamp_lag_max_ns = 0;
    }
    /* 078: the shadow. src changes = presents whose pSource differed from the one before (DWM alternating its buffers: the 077 failure needs a source not valid outside its
     * rectangles); lost = presents that never reached the shadow (each makes the next present whole) */
    agxdod_log("pace %lu shadow: %s, whole %lu (+%lu), src changes %lu (+%lu), lost %ld, sync fallback %lu, buffer copy max %llu px\n", (unsigned long)a->pace_lines,
               a->shadow ? (a->shadow_ok ? "live" : "empty") : "none", (unsigned long)a->sh_whole, (unsigned long)(a->sh_whole - a->sh_whole_paced),
               (unsigned long)a->src_changes, (unsigned long)(a->src_changes - a->src_changes_paced), (long)a->shadow_lost, (unsigned long)a->present_sync,
               (unsigned long long)a->sh_copy_max);
    /* 083: where the copy time goes. present = the presents' own copies (direct into a flip buffer, or into the shadow), refresh = the shadow catching up with a direct
     * present (a read of a flip buffer), build = flip buffers from the shadow; MB/s over the time each took */
    agxdod_log("pace %lu copy (083): present %llu observation %llu us (%llu MB/s), direct %lu (+%lu) no buffer %lu (+%lu), shadow %lu (+%lu) dropped due %lu (+%lu); refresh %lu (+%lu) %llu observation "
               "%llu us (%llu MB/s); build %lu (+%lu) %llu observation %llu us (%llu MB/s); helpers %u, split %lu (+%lu)\n",
               (unsigned long)a->pace_lines, (unsigned long long)(a->cb_present >> 10), (unsigned long long)a->cus_present,
               (unsigned long long)(a->cus_present ? a->cb_present / a->cus_present : 0), (unsigned long)a->n_direct, (unsigned long)(a->n_direct - a->n_direct_paced),
               (unsigned long)a->n_direct_nobuf, (unsigned long)(a->n_direct_nobuf - a->n_direct_nobuf_paced), (unsigned long)a->n_shadow,
               (unsigned long)(a->n_shadow - a->n_shadow_paced), (unsigned long)a->n_due_drop, (unsigned long)(a->n_due_drop - a->n_due_drop_paced), (unsigned long)a->n_refresh,
               (unsigned long)(a->n_refresh - a->n_refresh_paced), (unsigned long long)(a->cb_refresh >> 10), (unsigned long long)a->cus_refresh,
               (unsigned long long)(a->cus_refresh ? a->cb_refresh / a->cus_refresh : 0), (unsigned long)a->n_built, (unsigned long)(a->n_built - a->n_built_paced),
               (unsigned long long)(a->cb_build >> 10), (unsigned long long)a->cus_build, (unsigned long long)(a->cus_build ? a->cb_build / a->cus_build : 0), a->ncp,
               (unsigned long)a->cp_splits, (unsigned long)(a->cp_splits - a->cp_splits_paced));
    a->n_direct_paced = a->n_direct;
    a->n_direct_nobuf_paced = a->n_direct_nobuf;
    a->n_shadow_paced = a->n_shadow;
    a->n_due_drop_paced = a->n_due_drop;
    a->n_refresh_paced = a->n_refresh;
    a->n_built_paced = a->n_built;
    a->cp_splits_paced = a->cp_splits;
    a->cb_present = a->cus_present = a->cb_refresh = a->cus_refresh = a->cb_build = a->cus_build = 0;
    /* 080: the flip cache rule's work in the window */
    agxdod_log("pace %lu flip cache: mode %u, cleans %lu (+%lu), clean max %llu bytes\n", (unsigned long)a->pace_lines, (unsigned)a->fcache, (unsigned long)a->fc_cleans,
               (unsigned long)(a->fc_cleans - a->fc_cleans_paced), (unsigned long long)a->fc_clean_max);
    a->fc_cleans_paced = a->fc_cleans;
    a->fc_clean_max = 0;
    a->sh_whole_paced = a->sh_whole;
    a->src_changes_paced = a->src_changes;
    a->sh_copy_max = 0;
    a->coalesced_paced = a->coalesced;
    a->cur_merged_paced = a->cur_merged;
    a->gated_paced = a->gated;
    a->depth_max = 0;
    InterlockedExchange(&a->dcpq_max, 0);
    a->flush_req = TRUE;
}

/* 119 (DISPLAY.md 17): the per-second miss line while frames come (worker, outside fmx, like agxdod_pace) */
static void agxdod_dm_line(AGXDOD_ADAPTER *a)
{
    struct agx_dmiss snap;
    uint64_t now = agxdod_now_us(a);
    KIRQL irql;
    char la[160], lb[160], lc[160];

    if (!a->misslog || now - a->t_dm_us < 1000000u)
        return;
    KeAcquireSpinLock(&a->pace_lk, &irql);
    snap = a->dm;
    agx_dmiss_reset(&a->dm);
    KeReleaseSpinLock(&a->pace_lk, irql);
    a->t_dm_us = now;
    if (!agx_dmiss_active(&snap))
        return;
    a->dm_lines++;
    (void)agx_dmiss_line_a(la, (uint32_t)sizeof la, &snap);
    (void)agx_dmiss_line_b(lb, (uint32_t)sizeof lb, &snap);
    (void)agx_dmiss_line_c(lc, (uint32_t)sizeof lc, &snap, a->hz);
    agxdod_log("dm2 miss %lu a: %s\n", (unsigned long)a->dm_lines, la);
    agxdod_log("dm2 miss %lu b: %s\n", (unsigned long)a->dm_lines, lb);
    agxdod_log("dm2 miss %lu c: %s; rows %lu/%lu\n", (unsigned long)a->dm_lines, lc, (unsigned long)a->band_locks, (unsigned long)a->band_refused);
}

/* 072: the worker between frames (under fmx, DisplayMode 2). With 2B live: the stall watchdog when no frame comes. After a 2B end with a buffer of ours on screen: follow the
 * slot STATUS reports, and bring the boot framebuffer back (carrying the panel's picture), AGXDOD_BOOT_TRIES times at most. */
static void agxdod_housekeep(AGXDOD_ADAPTER *a)
{
    uint64_t now = agxdod_now_us(a);
    uint8_t slot;
    int64_t x0;

    if (a->flip) {
        enum agx_dflip_wait w;

        if (!agxdod_in_flight(a) && !(a->ev & AGX_DFLIP_EV_DEAD))
            return;
        (void)agxdod_poll(a, FALSE);
        w = agx_dflip_wait_judge(a->seq_want, (uint32_t)a->seq_done, (uint32_t)a->ev, now, a->t_show_us, now, 0, FALSE);
        if (w == AGX_DFLIP_WAIT_STALL || w == AGX_DFLIP_WAIT_DEAD || w == AGX_DFLIP_WAIT_FAIL) {
            if (w == AGX_DFLIP_WAIT_STALL)
                a->stalls++;
            agxdod_log("2B watchdog: %s: seq want %u done %ld, in flight %llu us, state %ld err 0x%lx, SPI %ld (claimed %ld), DPC %ld, polls %ld\n", agx_dflip_wait_name(w),
                       (unsigned)a->seq_want, (long)a->seq_done, (unsigned long long)(now - a->t_show_us), (long)a->st_state, (unsigned long)a->st_err, (long)a->n_isr,
                       (long)a->n_isr_claimed, (long)a->n_dpc, (long)a->n_poll);
            agxdod_flip_off(a, agx_dflip_wait_name(w));
        }
        return;
    }
    if (!agxdod_on_ours(a))
        return;
    (void)agxdod_poll(a, FALSE);
    slot = agx_dflip_copy_slot((uint32_t)a->shown);
    if (slot != a->copy_slot) {
        a->copy_slot = slot;
        a->post_stale = TRUE;
        a->flush_req = TRUE;
        agxdod_log("2B off: the panel now scans %s (shown 0x%x): 2A copies follow, whole\n", slot < 2u ? "a buffer of ours" : "the boot framebuffer", (unsigned)a->shown);
        return;
    }
    if (a->st_state == AGX_DFLIP_ST_IDLE && !(a->ev & AGX_DFLIP_EV_DEAD) && a->boot_tries < AGXDOD_BOOT_TRIES && now - a->t_boot_try_us >= 250000u) {
        a->boot_tries++;
        a->t_boot_try_us = now;
        agxdod_carry(a);
        x0 = agxdod_show(a, AGX_DFLIP_SLOT_BOOT);
        agxdod_log("2B off: boot framebuffer try %lu -> %lld (%s)\n", (unsigned long)a->boot_tries, (long long)x0, agx_dflip_err_name(x0));
        a->flush_req = TRUE;
    }
}

/* 072: one line of counters, rate-limited (agx_dflip_health_due; forced at a 2B event). The crumb ticker writes it to the file within ~300 ms. */
static void agxdod_health(AGXDOD_ADAPTER *a, BOOLEAN force)
{
    uint64_t now = agxdod_now_us(a);
    ULONG sig = a->frames ^ (a->flips << 4) ^ (a->late << 8) ^ (a->copies << 12) ^ ((ULONG)a->n_isr << 16) ^ (a->vsyncs << 20) ^ ((ULONG)a->vsync_ctl << 30) ^
                (a->flip_fails << 31) ^ (ULONG)a->seq_done;

    if (!force && !agx_dflip_health_due(now, 0, a->t_health_us, sig != a->health_sig ? 1 : 0))
        return;
    a->health_sig = sig;
    a->t_health_us = now ? now : 1;
    agxdod_log("2B health: t %llu ms, %s, frames %lu (flips %lu, late %lu, 2A copies %lu into %s, whole %lu), max wait %lu us, SPI %ld (claimed %ld), DPC %ld, polls %ld, vsync %s "
               "(notified %lu), seq want %u done %ld, state %ld err 0x%lx shown 0x%lx events 0x%lx, busy %lu, stalls %lu, boot tries %lu, latency n %lu min %lu max %lu avg %llu us\n",
               (unsigned long long)(now / 1000u), a->flip ? "2B live" : "2B off", (unsigned long)a->frames, (unsigned long)a->flips, (unsigned long)a->late,
               (unsigned long)a->copies, agxdod_on_ours(a) ? "ours" : "POST", (unsigned long)a->whole, (unsigned long)a->max_wait_us, (long)a->n_isr, (long)a->n_isr_claimed,
               (long)a->n_dpc, (long)a->n_poll, a->vsync_ctl ? "on" : "off", (unsigned long)a->vsyncs, (unsigned)a->seq_want, (long)a->seq_done, (long)a->st_state,
               (unsigned long)a->st_err, (unsigned long)a->shown, (unsigned long)a->ev, (unsigned long)a->busy, (unsigned long)a->stalls, (unsigned long)a->boot_tries,
               (unsigned long)a->lat.n, (unsigned long)a->lat.min_us, (unsigned long)a->lat.max_us, (unsigned long long)(a->lat.n ? a->lat.sum_us / a->lat.n : 0));
}

static VOID agxdod_worker(PVOID ctx)
{
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)ctx;
    BOOLEAN ok;
    ULONG logged = 0;
    LARGE_INTEGER hk;
    PVOID ob[2];

    ob[0] = &a->wake;
    ob[1] = &a->done_ev;
    (void)KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY - 1); /* above normal work: a frame is on DWM's critical path */
    for (;;) {
        /* 072: DisplayMode 2 wakes every AGXDOD_HOUSEKEEP_MS without a frame too (the watchdog must run when dxgkrnl sends nothing); DisplayMode 1 waits as in 068.
         * 083: also at the flip's done event (the post waits for it) and at the next hold or KMD gate end (wake_at_us) */
        hk.QuadPart = -10000LL * AGXDOD_HOUSEKEEP_MS;
        if (a->cfg_mode == 2u && a->wake_at_us) {
            uint64_t now = agxdod_now_us(a);

            hk.QuadPart = a->wake_at_us > now ? -(LONGLONG)((a->wake_at_us - now) * 10u) : -1LL;
        }
        (void)KeWaitForMultipleObjects(2, ob, WaitAny, Executive, KernelMode, FALSE, a->cfg_mode == 2u ? &hk : NULL, NULL);
        if (a->job_full) {
            LONGLONG t_ddi = a->job.t_ddi_qpc;

            ExAcquireFastMutex(&a->fmx);
            ok = agxdod_frame(a, &a->job);
            ExReleaseFastMutex(&a->fmx);
            MmUnlockPages(a->job.mdl);
            IoFreeMdl(a->job.mdl);
            a->job.mdl = NULL;
            InterlockedExchange(&a->job_full, 0);
            agxdod_notify(a, DXGK_INTERRUPT_DISPLAYONLY_PRESENT_PROGRESS, ok ? FALSE : TRUE);
            agxdod_pace_add(a, &a->pq, agxdod_qpc() - t_ddi); /* 083: present entry -> its progress (DWM's next present waits for it) */
            if (a->misslog) {
                KIRQL irql;
                uint64_t pu = agxdod_us(a, agxdod_qpc() - t_ddi);

                KeAcquireSpinLock(&a->pace_lk, &irql);
                agx_dmiss_progress(&a->dm, pu); /* 119 */
                KeReleaseSpinLock(&a->pace_lk, irql);
            }
            if (logged < AGXDOD_FLIP_LOGS || !ok) {
                logged++;
                agxdod_flush(ok ? "dod async present" : "dod async present failed");
            }
        } else if (a->stop) {
            break;
        }
        if (a->cfg_mode == 2u) {
            ExAcquireFastMutex(&a->fmx);
            a->wake_at_us = 0;
            if (!a->job_full) {
                agxdod_frame_build(a); /* 083: the due present's flip buffer, after its progress, when a buffer is writable */
                if (!a->frame_due)
                    agxdod_ptr_frame(a); /* 076: the pointer moved and no DWM frame waits: a pointer-only frame */
            }
            agxdod_post(a); /* 075: the pending frame's flip, after its present completed (083: a step, never a wait) */
            agxdod_housekeep(a);
            InterlockedExchange(&a->kick, (a->flip && (a->ring.pending < a->nbuf || a->frame_due)) ? 1 : 0);
            ExReleaseFastMutex(&a->fmx);
            agxdod_pace(a);
            agxdod_dm_line(a); /* 119 */
            agxdod_health(a, a->flush_req);
            if (a->flush_req) {
                a->flush_req = FALSE;
                agxdod_flush("dod 2B event"); /* PASSIVE, outside fmx: the .txt and the .bin now */
            }
        }
        if (a->stop)
            break;
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* DISPATCH_LEVEL, every refresh period: the vsync (when dxgkrnl enabled it), the latch event and the STATUS poll of a flip in flight.
 * 075: a one-shot high-resolution timer re-armed here for the next target of a fixed grid (agx_dflip_tick_next): the period is exact on average and a late tick does not move
 * the next one. 074 ran a periodic timer, whose ticks, if the kernel re-arms a period from the late expiry, run slow by the mean lateness: a 120 Hz grid at about 116 Hz
 * beats against the panel's refresh. */
static VOID agxdod_tick(PEX_TIMER Timer, PVOID Context)
{
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)Context;
    LONGLONG now = agxdod_qpc();
    uint64_t due;
    uint32_t skipped = 0;

    InterlockedExchange64(&a->vsync_qpc, now);
    if (a->t_vsync_prev_qpc)
        agxdod_pace_add(a, &a->pv, now - a->t_vsync_prev_qpc);
    a->t_vsync_prev_qpc = now;
    if (a->vsync_on) {
        a->vsyncs++;
        agxdod_notify(a, DXGK_INTERRUPT_DISPLAYONLY_VSYNC, FALSE);
    }
    InterlockedIncrement(&a->tick_n);
    KeSetEvent(&a->tick_ev, IO_NO_INCREMENT, FALSE);
    if (a->kick)
        KeSetEvent(&a->wake, IO_NO_INCREMENT, FALSE); /* 083: a pending frame leaves at this tick */
    if (a->hwcur && a->cur_dirty) {
        InterlockedExchange(&a->cur_tick, 1); /* 076: a pointer frame on this tick */
        KeSetEvent(&a->wake, IO_NO_INCREMENT, FALSE);
    }
    if (a->flip && agxdod_in_flight(a))
        (void)agxdod_poll(a, TRUE);
    if (a->misslog) {
        /* 119 (DISPLAY.md 17): this tick against its grid target, and dxgkrnl's count at it (BLTQUEUE::QuantizeVSync), which must move by exactly one per tick */
        KIRQL irql;
        int64_t late = ((int64_t)agx_dflip_ticks_100ns((uint64_t)(now - a->t0_qpc), (uint64_t)a->qpf) - (int64_t)agx_dflip_tick_target(a->tick_anchor, a->hz, a->tick_k)) / 10;

        KeAcquireSpinLock(&a->pace_lk, &irql);
        agx_dmiss_tick(&a->dm, agx_dflip_vsync_count((uint64_t)now, (uint64_t)a->qpf, a->hz), 1u + a->dm_step_skip, late);
        KeReleaseSpinLock(&a->pace_lk, irql);
        a->dm_step_skip = 0;
    }
    if (a->tick_stop)
        return;
    due = agx_dflip_tick_next(agx_dflip_ticks_100ns((uint64_t)(agxdod_qpc() - a->t0_qpc), (uint64_t)a->qpf), a->tick_anchor, a->hz, &a->tick_k, &skipped);
    if (skipped)
        InterlockedExchangeAdd((volatile LONG *)&a->tick_skips, (LONG)skipped);
    a->dm_step_skip = skipped; /* 119: the next tick's count moves by 1 + the ticks passed over */
    (void)ExSetTimer(Timer, -(LONGLONG)due, 0, NULL);
}

static void agxdod_2b_unmap(AGXDOD_ADAPTER *a)
{
    uint64_t arg[5] = {0, 0, 0, 0, 0}, r[6];
    unsigned i;

    for (i = 0; i < AGX_DFLIP_NBUF_MAX; i++) {
        if (a->mapped[i]) {
            int64_t x0;

            arg[0] = i;
            x0 = agx_wflip_call(AGX_DFLIP_OP_UNMAP, arg, r);
            if (x0 == 0)
                a->mapped[i] = FALSE;
            else
                agxdod_log("2B: UNMAP %u -> %lld (%s): the buffer stays allocated (leaked on purpose)\n", i, (long long)x0, agx_dflip_err_name(x0));
        }
        if (!a->mapped[i])
            agx_wflip_buf_free(&a->buf[i]);
    }
}

/* 076: the pointer buffers; the DDIs see hwcur FALSE first (under cur_lk, and cur_smx for a shape in conversion) */
static void agxdod_cur_free(AGXDOD_ADAPTER *a)
{
    KIRQL irql;
    struct agx_dcur_shape *p[3];
    struct agx_dcur_state *c;
    unsigned i;

    if (!a->cur_next && !a->cur_live && !a->cur_draw && !a->cst)
        return;
    ExAcquireFastMutex(&a->cur_smx);
    KeAcquireSpinLock(&a->cur_lk, &irql);
    a->hwcur = FALSE;
    p[0] = a->cur_next, p[1] = a->cur_live, p[2] = a->cur_draw, c = a->cst;
    a->cur_next = a->cur_live = a->cur_draw = NULL;
    a->cst = NULL;
    KeReleaseSpinLock(&a->cur_lk, irql);
    ExReleaseFastMutex(&a->cur_smx);
    for (i = 0; i < 3; i++)
        if (p[i])
            ExFreePoolWithTag(p[i], AGXDOD_POOL_TAG);
    if (c)
        ExFreePoolWithTag(c, AGXDOD_POOL_TAG);
}

/* 078: the shadow, after the worker is gone */
static void agxdod_shadow_free(AGXDOD_ADAPTER *a)
{
    if (a->shadow)
        ExFreePoolWithTag(a->shadow, AGXDOD_POOL_TAG);
    if (a->scratch)
        ExFreePoolWithTag(a->scratch, AGXDOD_POOL_TAG);
    if (a->lag)
        ExFreePoolWithTag(a->lag, AGXDOD_POOL_TAG); /* 083 */
    a->shadow = NULL;
    a->scratch = NULL;
    a->lag = NULL;
    a->shadow_ok = FALSE;
}

/* StartDevice, after the POST map: the worker and the timer, then (DisplayMode 2) the flip service. A refusal leaves 2A (async copies) with the vsync timer. */
static void agxdod_2b_start(AGXDOD_ADAPTER *a)
{
    LARGE_INTEGER f;
    const char *why = "-";
    uint64_t arg[5], r[6], bytes;
    int64_t x0 = 0;
    HANDLE th;
    unsigned i;
    NTSTATUS st;

    (void)KeQueryPerformanceCounter(&f);
    a->qpf = f.QuadPart;
    a->t0_qpc = agxdod_qpc();
    a->cfg_mode = g_dodcfg.mode;
    a->async = (g_dodcfg.async || a->cfg_mode == 2u) ? TRUE : FALSE;
    a->hz = g_dodcfg.hz ? g_dodcfg.hz : AGX_DISP_HZ;
    KeInitializeEvent(&a->done_ev, SynchronizationEvent, FALSE);
    KeInitializeEvent(&a->wake, SynchronizationEvent, FALSE);
    ExInitializeFastMutex(&a->fmx);
    a->seq_want = 0;
    a->seq_done = 0;
    a->shown = AGX_DFLIP_SLOT_BOOT;
    a->inflight_slot = AGX_DFLIP_SLOT_BOOT;
    a->copy_slot = AGX_DFLIP_SLOT_BOOT;
    a->t_show_us = 0;
    a->sys_fb = a->fb;
    a->sys_pitch = a->mode.pitch;
    /* 075 (DISPLAY.md 10.14) */
    KeInitializeEvent(&a->tick_ev, SynchronizationEvent, FALSE);
    KeInitializeSpinLock(&a->pace_lk);
    a->t_done_qpc = 0;
    a->t_frame_qpc = a->t_pending_qpc = 0;
    a->tick_stop = 0;
    a->tick_skips = 0;
    a->t_vsync_prev_qpc = a->t_present_prev_qpc = 0;
    a->t_pace_us = 0;
    a->nbuf = g_dodcfg.bufs;
    a->latch = g_dodcfg.latch ? TRUE : FALSE;
    a->rows = g_dodcfg.rows ? TRUE : FALSE; /* 119 (DISPLAY.md 17) */
    a->postready = g_dodcfg.postready ? TRUE : FALSE;
    a->misslog = g_dodcfg.misslog ? TRUE : FALSE;
    agx_dmiss_init(&a->dm);
    a->t_dm_us = 0;
    a->band_locks = a->band_refused = a->dm_lines = 0;
    a->dm_step_skip = 0;
    a->el2_latch = FALSE; /* 077 */
    a->grid = a->grid_sub = a->times = a->gone = FALSE; /* 079 */
    a->times_seq = 0;
    RtlZeroMemory(&a->dr_sub, sizeof a->dr_sub);
    RtlZeroMemory(&a->dr_dcp, sizeof a->dr_dcp);
    a->stamp_lag_max_ns = a->stamp_lag_sum_ns = 0;
    a->times_bad = 0;
    a->gate_pct = g_dodcfg.gate;
    a->gate_us = 0;
    a->coalesced = a->cur_merged = a->gated = a->coalesced_paced = a->cur_merged_paced = a->gated_paced = a->depth_max = 0;
    a->dcpq_max = 0;
    agx_dflip_ring_init(&a->ring, a->nbuf);
    /* 076 (DISPLAY.md 10.15): the hardware pointer (DisplayMode 2 only); without its buffers the pointer stays DWM's (software) */
    a->vsync_phase = g_dodcfg.phase;
    KeInitializeSpinLock(&a->cur_lk);
    ExInitializeFastMutex(&a->cur_smx);
    a->cur_vis = a->cur_have = FALSE;
    a->cur_gen = a->cur_draw_gen = 0;
    a->cur_dirty = a->cur_tick = 0;
    a->shadow = NULL; /* 078: allocated with the flip buffers */
    a->scratch = NULL;
    a->spitch = a->mode.width * 4u;
    a->shadow_ok = FALSE;
    a->shadow_lost = a->shadow_lost_seen = 0;
    a->sh_whole = a->sh_whole_paced = a->present_sync = a->src_changes = a->src_changes_paced = 0;
    a->src_last = NULL;
    a->sh_copy_max = 0;
    /* 083 (DISPLAY.md 10.20) */
    a->lag = NULL;
    a->frame_due = FALSE;
    a->t_due_qpc = a->t_due_set_qpc = a->t_pend_qpc = a->t_gate_qpc = 0;
    a->pend_tick = 0;
    a->kick = 0;
    a->wake_at_us = 0;
    a->direct_pct = g_dodcfg.direct;
    a->sh_whole_last = 0;
    a->n_direct = a->n_direct_nobuf = a->n_shadow = a->n_refresh = a->n_built = a->n_due_drop = a->cp_splits = 0;
    a->n_direct_paced = a->n_direct_nobuf_paced = a->n_shadow_paced = a->n_refresh_paced = a->n_built_paced = a->n_due_drop_paced = a->cp_splits_paced = 0;
    a->cb_present = a->cus_present = a->cb_refresh = a->cus_refresh = a->cb_build = a->cus_build = 0;
    a->ncp = 0;
    a->cp_stop = 0;
    a->cp_left = 0;
    KeInitializeEvent(&a->cp_done, NotificationEvent, FALSE);
    a->blitter.blit = agxdod_blit;
    a->blitter.ctx = a;
    a->fcache = (enum agx_dflip_cache)g_dodcfg.cache; /* 080 */
    a->fc_cleans = a->fc_cleans_paced = 0;
    a->fc_clean_max = 0;
    if (a->cfg_mode == 2u && g_dodcfg.hwcur) {
        a->cur_next = (struct agx_dcur_shape *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(struct agx_dcur_shape), AGXDOD_POOL_TAG);
        a->cur_live = (struct agx_dcur_shape *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(struct agx_dcur_shape), AGXDOD_POOL_TAG);
        a->cur_draw = (struct agx_dcur_shape *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(struct agx_dcur_shape), AGXDOD_POOL_TAG);
        a->cst = (struct agx_dcur_state *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(struct agx_dcur_state), AGXDOD_POOL_TAG);
        a->hwcur = (a->cur_next && a->cur_live && a->cur_draw && a->cst) ? TRUE : FALSE;
        if (!a->hwcur)
            agxdod_cur_free(a);
    }
    if (a->cfg_mode == 2u) {
        if (agx_wflip_probe(a->mode.width, a->mode.height, &a->probe, &x0, &why) != AGX_OK) {
            agxdod_log("2B: no flip service: PROBE x0 %lld caps 0x%x version %u (%s): 2A copies\n", (long long)x0, a->probe.caps, a->probe.version, why);
        } else {
            a->hz = agx_dflip_refresh(&a->probe, g_dodcfg.hz);
            a->stride = agx_dflip_stride(a->mode.width);
            bytes = agx_dflip_surface_bytes(a->mode.width, a->mode.height, a->stride);
            agxdod_log("2B: PROBE caps 0x%x slots %u INTID %u panel %ux%u stride %u version %u refresh %u Hz (service %u)\n", a->probe.caps, a->probe.slots, a->probe.intid, a->probe.w,
                       a->probe.h, a->probe.stride, a->probe.version, a->hz, a->probe.hz);
            for (i = 0; i < g_dodcfg.bufs && bytes; i++) {
                st = agx_wflip_buf_alloc2(&a->buf[i], bytes, a->fcache == AGX_DFLIP_CACHE_CLEAN ? TRUE : FALSE); /* 080 */
                if (!NT_SUCCESS(st)) {
                    agxdod_log("2B: buffer %u: %llu contiguous bytes 0x%08x: %s\n", i, (unsigned long long)bytes, (unsigned)st, i < 2u ? "2A copies" : "fewer buffers (075)");
                    break;
                }
                RtlZeroMemory(a->buf[i].va, (SIZE_T)bytes);
                if (a->fcache == AGX_DFLIP_CACHE_OLD)
                    agx_wflip_stores_done();
                else
                    agx_wflip_buf_clean(&a->buf[i], 0, bytes); /* 080: dc civac over the whole buffer: the zeros in DRAM, no dirty line of a former cacheable owner left */
                agx_dflip_map_args((uint8_t)i, a->buf[i].pa, bytes, arg);
                x0 = agx_wflip_call(AGX_DFLIP_OP_MAP, arg, r);
                agxdod_log("2B: MAP %u pa 0x%llx bytes 0x%llx -> %lld (%s) IOVA 0x%llx\n", i, (unsigned long long)a->buf[i].pa, (unsigned long long)bytes, (long long)x0,
                           agx_dflip_err_name(x0), (unsigned long long)r[0]);
                if (x0 != 0)
                    break;
                a->mapped[i] = TRUE;
            }
            a->nbuf = 0; /* 075: the buffers mapped in a row from slot 0 (a third that failed leaves two) */
            while (a->nbuf < AGX_DFLIP_NBUF_MAX && a->mapped[a->nbuf])
                a->nbuf++;
            if (a->nbuf >= 2u) {
                /* 078: the shadow (the one authoritative desktop) and the pointer scratch; without them no flips (2A copies) */
                a->shadow = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, (SIZE_T)a->spitch * a->mode.height, AGXDOD_POOL_TAG);
                a->scratch = (uint32_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, AGX_DCUR_PX * sizeof(uint32_t), AGXDOD_POOL_TAG);
                a->lag = (struct agx_dcur_lag *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof *a->lag, AGXDOD_POOL_TAG); /* 083: without it no direct path */
                if (a->lag)
                    agx_dcur_lag_clear(a->lag);
                if (!a->shadow || !a->scratch) {
                    agxdod_log("2B: shadow %llu bytes not allocated: 2A copies (078)\n", (unsigned long long)a->spitch * a->mode.height);
                    agxdod_shadow_free(a);
                    a->nbuf = 0;
                }
            }
            if (a->nbuf >= 2u) {
                agx_dflip_ring_init(&a->ring, a->nbuf);
                if (a->probe.caps & AGX_DFLIP_CAP_IRQ) {
                    arg[0] = 1;
                    arg[1] = arg[2] = arg[3] = arg[4] = 0;
                    a->irq = agx_wflip_call(AGX_DFLIP_OP_IRQ, arg, r) == 0 ? TRUE : FALSE;
                }
                /* 077: the latch gate. EL2 with AGX_DFLIP_CAP_LATCH takes it (op 6; 0 turns EL2's default off); an older image leaves it to the worker. */
                a->gate_us = agx_dflip_gate_us(a->hz, a->gate_pct);
                /* 079: the grid cadence. Flips leave only at ticks (the latch); EL2 counts the gate from the submit, margin short of a period, so every tick may flip.
                 * An image without the submit anchor counts it from the commit: then the gate is shorter by 1 ms more (the reply time). */
                a->grid = g_dodcfg.cadence && a->gate_pct && (a->probe.caps & AGX_DFLIP_CAP_LATCH) ? TRUE : FALSE;
                a->margin_us = g_dodcfg.margin;
                if (a->grid) {
                    a->gate_us = agx_dflip_grid_gate_us(a->hz, (a->probe.caps & AGX_DFLIP_CAP_GATE_SUB) ? a->margin_us : a->margin_us + 1000u);
                    a->latch = TRUE;
                }
                if (a->postready)
                    a->latch = FALSE; /* 119 (DISPLAY.md 17): a built frame flips as soon as the flip before is gone; at the tick it waited up to a period and was coalesced
                                       * whenever the DCP's latch of the flip before ran past the next tick */
                if (a->probe.caps & AGX_DFLIP_CAP_LATCH) {
                    arg[0] = a->gate_us;
                    arg[1] = a->grid && (a->probe.caps & AGX_DFLIP_CAP_GATE_SUB) ? 1u : 0u;
                    if (g_dodcfg.gone && (a->probe.caps & AGX_DFLIP_CAP_GONE))
                        arg[1] |= 2u; /* 079: displayed when the DCP's queue no longer holds the swap (op 0x13) */
                    arg[2] = arg[3] = arg[4] = 0;
                    x0 = agx_wflip_call(AGX_DFLIP_OP_GATE, arg, r);
                    if (x0 == 0) {
                        a->gate_us = (uint32_t)r[0];
                        a->grid_sub = (r[0] >> 32) & 1u ? TRUE : FALSE;
                        a->gone = (r[0] >> 33) & 1u ? TRUE : FALSE;
                        a->el2_latch = a->gate_us ? TRUE : FALSE;
                    }
                    agxdod_log("2B: GATE %lu us from the %s -> %lld (%s), EL2 latch %s, gone gate %s\n", (unsigned long)a->gate_us, a->grid_sub ? "submit" : "commit",
                               (long long)x0, agx_dflip_err_name(x0), a->el2_latch ? "on" : "off", a->gone ? "on" : "off");
                }
                a->times = (a->probe.caps & AGX_DFLIP_CAP_TIMES) ? TRUE : FALSE;
                a->flip = TRUE;
            } else {
                agxdod_2b_unmap(a);
            }
        }
        (void)agx_disp_timing(&a->tim, a->mode.width, a->mode.height, a->hz); /* the monitor mode, the scan line and the target mode (071) run at the real refresh */
    }
    a->budget_us = agx_dflip_budget_us(a->hz);
    /* 077: DisplayFlipHold auto = 0 periods (500 us) behind EL2's latch, where "done" already is the displayed time; 1 period otherwise. An explicit 0 is no hold (074). */
    a->hold_periods = agx_dflip_hold_periods(g_dodcfg.hold, a->el2_latch && !a->grid ? 1 : 0, a->gate_us); /* 079: in the grid cadence "done" comes before the latch: 1 period */
    a->hold_us = g_dodcfg.hold == 0u ? 0u : agx_dflip_hold_us(a->hz, a->hold_periods);
    if (a->grid && a->el2_latch && g_dodcfg.hold == AGX_DFLIP_HOLD_AUTO)
        a->hold_us = agx_dflip_hold_grid_us(a->hz, a->gone, a->margin_us); /* 083: from "done" to the end of the old front's scan, not one period on top */
    if (a->async) {
        st = PsCreateSystemThread(&th, THREAD_ALL_ACCESS, NULL, NULL, NULL, agxdod_worker, a);
        if (NT_SUCCESS(st)) {
            (void)ObReferenceObjectByHandle(th, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&a->wth, NULL);
            ZwClose(th);
        }
        if (a->wth && a->flip) {
            /* 083: the copy helpers (DisplayCopyThreads); a helper that does not start leaves fewer */
            for (i = 0; i < g_dodcfg.cpthreads && i < AGXDOD_CP_MAX; i++) {
                struct agxdod_cp *c = &a->cp[a->ncp];

                c->a = a;
                c->i = a->ncp;
                c->th = NULL;
                KeInitializeEvent(&c->go, SynchronizationEvent, FALSE);
                if (!NT_SUCCESS(PsCreateSystemThread(&th, THREAD_ALL_ACCESS, NULL, NULL, NULL, agxdod_cp_thread, c)))
                    break;
                (void)ObReferenceObjectByHandle(th, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&c->th, NULL);
                ZwClose(th);
                if (!c->th)
                    break;
                a->ncp++;
            }
        }
        if (!a->wth) {
            agxdod_log("2B: no worker thread (0x%08x): synchronous copies, no flips\n", (unsigned)st);
            a->async = FALSE;
            if (a->flip) {
                (void)agxdod_to_boot(a, FALSE);
                a->flip = FALSE;
            }
            agxdod_2b_unmap(a);
        }
    }
    if (a->cfg_mode == 2u) {
        /* 075: the clock at 1 ms while DisplayMode 2 runs, so the worker's 1 ms waits, the hold wait and the latch timeout are not rounded to 15.6 ms (released at stop) */
        a->timer_res = ExSetTimerResolution(10000, TRUE);
        a->tmr = ExAllocateTimer(agxdod_tick, a, EX_TIMER_HIGH_RESOLUTION);
        if (a->tmr) {
            /* 075: one-shot, re-armed by agxdod_tick on the grid tick_anchor + k / hz */
            LONGLONG nq = agxdod_qpc();
            uint64_t now100 = agx_dflip_ticks_100ns((uint64_t)(nq - a->t0_qpc), (uint64_t)a->qpf);

            a->tick_k = 0;
            if (a->vsync_phase < 100u) {
                /* 076: tick 0 at the next point vsync_phase percent of a period after a boundary of dxgkrnl's count floor(QPC * hz / qpf) (BLTQUEUE::QuantizeVSync), so the
                 * count moves by exactly one at every tick, lateness included */
                a->tick_anchor = agx_dflip_tick_phase_anchor((uint64_t)nq, (uint64_t)a->t0_qpc, (uint64_t)a->qpf, a->hz, a->vsync_phase);
                (void)ExSetTimer(a->tmr, -(LONGLONG)(a->tick_anchor > now100 ? a->tick_anchor - now100 : 1u), 0, NULL);
            } else {
                a->tick_anchor = now100;
                (void)ExSetTimer(a->tmr, -(LONGLONG)agx_dflip_period_100ns(a->hz), 0, NULL);
            }
            a->timer_on = TRUE;
        }
    }
    agxdod_log("2B: DisplayMode %u: %s, present %s, vsync timer %s at %u Hz, flip SPI %s, target refresh %s, frame budget %u us, stall watchdog %u ms (072)\n", a->cfg_mode,
               a->flip ? "flips (buffers of ours)" : "copies into the POST buffer (2A)", a->async ? "asynchronous (worker)" : "synchronous (062)", a->tmr ? "on" : "off", a->hz,
               a->irq ? "on" : "off", a->cfg_mode == 2u ? "specified (071)" : "unspecified (062)", (unsigned)a->budget_us, (unsigned)(AGX_DFLIP_STALL_US / 1000u));
    if (a->cfg_mode == 2u)
        agxdod_log("2B pacing (075): %lu buffers (DisplayFlipBuffers %u), scan hold %lu us (DisplayFlipHold %u), latch %s (DisplayFlipLatch), vsync grid %u Hz one-shot, "
                   "timer resolution %lu00 ns, pace lines every 5 s\n", (unsigned long)a->nbuf, g_dodcfg.bufs, (unsigned long)a->hold_us, a->hold_periods,
                   a->latch ? "on" : "off", a->hz, (unsigned long)a->timer_res);
    if (a->cfg_mode == 2u)
        agxdod_log("2B pointer and phase (076): pointer %s (DisplayHwCursor %u, max %ux%u), vsync grid %s (DisplayVsyncPhase %u), anchor %llu00 ns, dxgkrnl count at the anchor %llu\n",
                   a->hwcur ? "hardware (drawn into the flip buffers at the tick)" : "software (DWM draws it)", g_dodcfg.hwcur, AGX_DCUR_MAX, AGX_DCUR_MAX,
                   a->vsync_phase < 100u ? "in phase with dxgkrnl's vsync count" : "anchored at the start (075)", a->vsync_phase, (unsigned long long)a->tick_anchor,
                   (unsigned long long)agx_dflip_vsync_count((uint64_t)a->t0_qpc + a->tick_anchor * (uint64_t)a->qpf / 10000000ull, (uint64_t)a->qpf, a->hz));
    if (a->cfg_mode == 2u) {
        agxdod_log("2B one flip at the display (077): latch %s (caps 0x%x), gate %lu us (DisplayFlipGate %u %%), scan hold %lu us (DisplayFlipHold %s%u)\n",
                   a->el2_latch ? "EL2" : a->gate_us ? "KMD" : "off", a->probe.caps, (unsigned long)a->gate_us, a->gate_pct, (unsigned long)a->hold_us,
                   g_dodcfg.hold == AGX_DFLIP_HOLD_AUTO ? "auto -> " : "", (unsigned)a->hold_periods);
        agxdod_log("2B grid cadence (079): %s (DisplayFlipCadence %u), gate %lu us from the %s (DisplayFlipMargin %u us), flips at the tick %s, TIMES %s, hold %lu periods, "
                   "gone gate %s (DisplayFlipGone %u)\n",
                   a->grid ? "on" : "off", g_dodcfg.cadence, (unsigned long)a->gate_us, a->grid_sub ? "submit" : "commit", a->margin_us, a->latch ? "on" : "off",
                   a->times ? "on" : "off", (unsigned long)a->hold_periods, a->gone ? "on" : "off", g_dodcfg.gone);
    }
    if (a->cfg_mode == 2u)
        agxdod_log("2B shadow (078): %s (%llu bytes): every flip buffer from the shadow, the present's rectangles only from DWM's source\n",
                   a->shadow ? "on" : "off", (unsigned long long)(a->shadow ? (uint64_t)a->spitch * a->mode.height : 0u));
    if (a->cfg_mode == 2u)
        agxdod_log("2B flip cache (080): DisplayFlipCache %u = %s; shadow cached, CPU only\n", (unsigned)a->fcache, agx_dflip_cache_name(a->fcache));
    if (a->cfg_mode == 2u)
        agxdod_log("2B present (083): complete at the shadow copy, flip buffers built when writable, post at the tick, no waits; direct %s (DisplayFlipDirect %u %%), copy helpers "
                   "%u (DisplayCopyThreads %u, split from %u observation), scan hold %lu us\n",
                   a->lag && a->direct_pct ? "on" : "off", a->direct_pct, a->ncp, g_dodcfg.cpthreads, AGXDOD_CP_SPLIT >> 10, (unsigned long)a->hold_us);
    if (a->cfg_mode == 2u)
        agxdod_log("2B whole frame (119): vsync %u %% of a period after dxgkrnl's boundary (DisplayVsyncPhase %u), source lock %s (DisplayPresentRows %u), flips %s "
                   "(DisplayFlipPostReady %u, latch %s), miss line %s (DisplayMissLog %u)\n", a->vsync_phase, g_dodcfg.phase,
                   a->rows ? "the rectangles' rows" : "the whole primary", g_dodcfg.rows, a->postready ? "when built and the flip before is gone" : "at the tick",
                   g_dodcfg.postready, a->latch ? "on" : "off", a->misslog ? "every second" : "off", g_dodcfg.misslog);
    if (a->cfg_mode == 2u) {
        agx_crumb_ticker_start(); /* 072: the ring to the .bin file about once a second while new lines come (the health line, a 2B end), as the full path does (007) */
        a->ticker = TRUE;
    }
}

/* Every stop path, idempotent: the worker (it finishes a pending frame), the timer, the boot framebuffer back, IRQ off, UNMAP, free. */
static void agxdod_2b_stop(AGXDOD_ADAPTER *a)
{
    uint64_t arg[5] = {0, 0, 0, 0, 0}, r[6];

    if (a->wth) {
        InterlockedExchange(&a->stop, 1);
        KeSetEvent(&a->wake, IO_NO_INCREMENT, FALSE);
        (void)KeWaitForSingleObject(a->wth, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(a->wth);
        a->wth = NULL;
    }
    {
        /* 083: the copy helpers, after the worker (the only one that posts to them) */
        unsigned n = a->ncp, i;

        a->ncp = 0;
        InterlockedExchange(&a->cp_stop, 1);
        for (i = 0; i < n; i++) {
            KeSetEvent(&a->cp[i].go, IO_NO_INCREMENT, FALSE);
            (void)KeWaitForSingleObject(a->cp[i].th, Executive, KernelMode, FALSE, NULL);
            ObDereferenceObject(a->cp[i].th);
            a->cp[i].th = NULL;
        }
        InterlockedExchange(&a->cp_stop, 0);
    }
    if (a->tmr) {
        InterlockedExchange(&a->tick_stop, 1); /* 075: a running tick does not re-arm */
        (void)ExDeleteTimer(a->tmr, TRUE, TRUE, NULL); /* cancel and wait for a running callback */
        a->tmr = NULL;
        a->timer_on = FALSE;
    }
    if (a->timer_res) {
        (void)ExSetTimerResolution(0, FALSE);
        a->timer_res = 0;
    }
    if (a->flip || agxdod_on_ours(a)) {
        BOOLEAN was = a->flip, boot = agxdod_to_boot(a, FALSE);

        a->flip = FALSE;
        a->copy_slot = AGX_DFLIP_SLOT_BOOT;
        agxdod_log("2B stop (%s): boot framebuffer %s; %lu frames, %lu flips, %lu late, %lu copies, %lu whole, %lu stalls, latency n %lu min %lu max %lu avg %llu us, "
                   "hist %lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu\n",
                   was ? "2B live" : "2A into a buffer of ours", boot ? "on screen" : "NOT confirmed", (unsigned long)a->frames, (unsigned long)a->flips, (unsigned long)a->late,
                   (unsigned long)a->copies, (unsigned long)a->whole, (unsigned long)a->stalls, (unsigned long)a->lat.n, (unsigned long)a->lat.min_us, (unsigned long)a->lat.max_us,
                   (unsigned long long)(a->lat.n ? a->lat.sum_us / a->lat.n : 0), (unsigned long)a->lat.hist[0], (unsigned long)a->lat.hist[1], (unsigned long)a->lat.hist[2],
                   (unsigned long)a->lat.hist[3], (unsigned long)a->lat.hist[4], (unsigned long)a->lat.hist[5], (unsigned long)a->lat.hist[6], (unsigned long)a->lat.hist[7]);
    }
    if (a->irq) {
        (void)agx_wflip_call(AGX_DFLIP_OP_IRQ, arg, r);
        a->irq = FALSE;
    }
    agxdod_2b_unmap(a);
    agxdod_cur_free(a); /* 076: the worker and the tick are gone */
    agxdod_shadow_free(a); /* 078 */
    a->async = FALSE;
    if (a->ticker) {
        agx_crumb_ticker_stop();
        a->ticker = FALSE;
    }
    a->sys_fb = a->fb;
    a->sys_pitch = a->mode.pitch;
    InterlockedExchange(&a->stop, 0);
}
#endif

static BOOLEAN agxdod_acquire2_offered(const DXGKRNL_INTERFACE *dxgk)
{
    return dxgk->Size >= RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DxgkCbAcquirePostDisplayOwnership2) &&
           dxgk->Version >= DXGKDDI_INTERFACE_VERSION_WDDM2_2 && dxgk->DxgkCbAcquirePostDisplayOwnership2 != NULL;
}

static BOOLEAN agxdod_scaling_ok(D3DKMDT_VIDPN_PRESENT_PATH_SCALING s)
{
    return s == D3DKMDT_VPPS_IDENTITY || s == D3DKMDT_VPPS_UNPINNED || s == D3DKMDT_VPPS_NOTSPECIFIED ||
           s == D3DKMDT_VPPS_UNINITIALIZED;
}

static BOOLEAN agxdod_rotation_ok(D3DKMDT_VIDPN_PRESENT_PATH_ROTATION r)
{
    return r == D3DKMDT_VPPR_IDENTITY || r == D3DKMDT_VPPR_UNPINNED || r == D3DKMDT_VPPR_NOTSPECIFIED ||
           r == D3DKMDT_VPPR_UNINITIALIZED;
}

static BOOLEAN agxdod_path_ok(const D3DKMDT_VIDPN_PRESENT_PATH *p)
{
    return p->VidPnSourceId == AGXDOD_SOURCE_ID && p->VidPnTargetId == AGXDOD_TARGET_ID &&
           agxdod_scaling_ok(p->ContentTransformation.Scaling) && agxdod_rotation_ok(p->ContentTransformation.Rotation);
}

/* DISPLAY.md 8 (060): the pinned source mode is the POST geometry in either 32 bpp layout, A8R8G8B8 or X8R8G8B8 (the same bytes in memory; the POST buffer ignores the top byte),
 * as agx_wdisp_source_is_post accepts it. 057/058 compared PixelFormat with the POST record's 22 (X8R8G8B8) and the Stride exactly. The CCD database (GraphicsDrivers\Configuration,
 * keyed by the monitor's EDID id; dxgkrnl 28000 CCD_STORE::TOPOLOGY_SET_DESCRIPTOR::_ReadPath persists PrimSurfSize, Stride, PixelFormat, ColorBasis, VideoStandard and the signal)
 * holds the OBT3456 panel's mode from the full path's boots (050/052/057-hw): A8R8G8B8, SRGB. With the EDID the DOD's monitor became that OBT3456 monitor, CCD pinned the stored
 * A8R8G8B8 mode, and IsSupportedVidPn refused every VidPN: no commit, no visibility, no present (the frozen boot picture). 055 had no EDID, so its default monitor had no stored mode. */
static BOOLEAN agxdod_fmt_ok(D3DDDIFORMAT f)
{
    return f == D3DDDIFMT_A8R8G8B8 || f == D3DDDIFMT_X8R8G8B8;
}

static BOOLEAN agxdod_source_mode_is_post(const AGXDOD_ADAPTER *a, const D3DKMDT_VIDPN_SOURCE_MODE *m)
{
    const D3DKMDT_GRAPHICS_RENDERING_FORMAT *g = &m->Format.Graphics;

    g_dodx.sw = (ULONG)g->PrimSurfSize.cx;
    g_dodx.sh = (ULONG)g->PrimSurfSize.cy;
    g_dodx.sfmt = (ULONG)g->PixelFormat;
    g_dodx.sstride = (ULONG)g->Stride;
    g_dodx.scb = (ULONG)g->ColorBasis;
    return m->Type == D3DKMDT_RMT_GRAPHICS && g->PrimSurfSize.cx == a->mode.width && g->PrimSurfSize.cy == a->mode.height &&
           g->VisibleRegionSize.cx == a->mode.width && g->VisibleRegionSize.cy == a->mode.height && agxdod_fmt_ok(g->PixelFormat);
}

static BOOLEAN agxdod_target_mode_is_post(const AGXDOD_ADAPTER *a, const D3DKMDT_VIDPN_TARGET_MODE *m)
{
    g_dodx.tw = (ULONG)m->VideoSignalInfo.ActiveSize.cx;
    g_dodx.th = (ULONG)m->VideoSignalInfo.ActiveSize.cy;
    g_dodx.tvn = (ULONG)m->VideoSignalInfo.VSyncFreq.Numerator;
    g_dodx.tvd = (ULONG)m->VideoSignalInfo.VSyncFreq.Denominator;
    return m->VideoSignalInfo.ActiveSize.cx == a->mode.width && m->VideoSignalInfo.ActiveSize.cy == a->mode.height;
}

/* The POST mode as a source mode. Fields follow the WDDM 1.2 layout of D3DKMDT_VIDPN_SOURCE_MODE. DISPLAY.md 8 (060): offered as A8R8G8B8 and as X8R8G8B8, both SRGB, so the
 * first is field for field the full path's mode (agx_wdisp_fill_source, the one the CCD database stored for OBT3456) and the second the POST record's own format. Stride is the POST
 * pitch, which agx_fb_mode_ok fixed at width * 4 (the full path's stride). */
static void agxdod_fill_source_mode(const AGXDOD_ADAPTER *a, D3DKMDT_VIDPN_SOURCE_MODE *m, D3DDDIFORMAT fmt)
{
    D3DKMDT_GRAPHICS_RENDERING_FORMAT *g = &m->Format.Graphics;

    m->Type = D3DKMDT_RMT_GRAPHICS;
    g->PrimSurfSize.cx = a->mode.width;
    g->PrimSurfSize.cy = a->mode.height;
    g->VisibleRegionSize = g->PrimSurfSize;
    g->Stride = a->mode.pitch;
    g->PixelFormat = fmt;
    g->ColorBasis = D3DKMDT_CB_SRGB;
    g->PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
}

/* The video signal of the POST mode in the monitor modes (the target modes take agxdod_fill_target_signal, 062). Inside agxkmd (DISPLAY.md 8, 057) it is the EDID's DTD, exactly agx_wdisp_fill_signal: TotalSize = active + the EDID blanking, VSync 60/1, HSync vtotal * 60,
 * PixelRate htotal * vtotal * 60 (the DTD's pixel clock), progressive as the whole word (VSyncFreqDivider 0). Without it Windows shows the unspecified VSync as 1 Hz (055 on hardware,
 * Win32_VideoController 3456x2234 at 1 Hz). The standalone agxdod.sys knows no timing, so every frequency there is D3DKMDT_FREQUENCY_NOTSPECIFIED. */
static void agxdod_fill_signal(const AGXDOD_ADAPTER *a, D3DKMDT_VIDEO_SIGNAL_INFO *s)
{
    s->VideoStandard = D3DKMDT_VSS_OTHER;
#ifdef AGXDOD_PANEL
    s->TotalSize.cx = a->tim.htotal;
    s->TotalSize.cy = a->tim.vtotal;
    s->ActiveSize.cx = a->tim.w;
    s->ActiveSize.cy = a->tim.h;
    s->VSyncFreq.Numerator = a->tim.hz;
    s->VSyncFreq.Denominator = 1;
    s->HSyncFreq.Numerator = a->tim.hsync_hz;
    s->HSyncFreq.Denominator = 1;
    s->PixelRate = (SIZE_T)a->tim.pixel_hz;
    s->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
#else
    s->TotalSize.cx = a->mode.width;
    s->TotalSize.cy = a->mode.height;
    s->ActiveSize = s->TotalSize;
    s->VSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    s->VSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    s->HSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    s->HSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    s->PixelRate = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    s->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
#endif
}

/* The target mode's signal (DISPLAY.md 8, 062): every frequency unspecified, TotalSize = ActiveSize, as the BDD/KMDOD sample and 055 (which committed).
 * dxgkrnl 28000 DXGK_VIDPNTARGETMODESET_INTERFACE_V1_IMPL::AddModeImpl (rva 0x35f140) refuses a specified VSync in a target mode with
 * STATUS_GRAPHICS_INVALID_FREQUENCY (0xC01E030A, breadcrumb 0x5f3) unless the adapter has flag bit 8 of +0x1bc or a non-null +0x2b8: the full WDDM path has
 * them, a display-only adapter does not (060 on hardware: EnumCofunc -> 0xc01e030a, tgt offer 0xc01e030a). The 60 Hz EDID timing stays in the monitor modes. */
static void agxdod_fill_target_signal(const AGXDOD_ADAPTER *a, D3DKMDT_VIDEO_SIGNAL_INFO *s)
{
    s->VideoStandard = D3DKMDT_VSS_OTHER;
    s->TotalSize.cx = a->mode.width;
    s->TotalSize.cy = a->mode.height;
    s->ActiveSize = s->TotalSize;
    s->VSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    s->VSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    s->HSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    s->HSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    s->PixelRate = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    s->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}

#ifdef AGXDOD_PANEL
/* DISPLAY.md 10 (071): the target signal follows the DDI table, because dxgkrnl's rule does. DXGADAPTER+0x2b8 is the driver's DxgkDdiControlInterrupt (DdiControlInterrupt,
 * rva 0x234e88, calls through it; +0x1bc bit 8 = indirect display), and AddModeImpl (rva 0x35f140) checks it both ways: with ControlInterrupt a target mode with an unspecified
 * VSync fails with INVALID_FREQUENCY (breadcrumb 0x5d2, unless the static VIDPN_MGR::_bAllowUnspecifiedVSync), without it a specified VSync fails (0x5f3, the 060/062 case).
 * DisplayMode 2 registers ControlInterrupt (DriverEntry, the same predicate), so its target mode carries the timing the panel runs (agxdod_fill_signal, a->tim at a->hz,
 * VSyncFreqDivider 0); DisplayMode 1 keeps the 062 unspecified signal. 068 on hardware with DisplayMode 2 and the unspecified signal: EnumCofunc tgt 0xc01e030a, no commit. */
static void agxdod_target_refresh(const AGXDOD_ADAPTER *a, D3DKMDT_VIDEO_SIGNAL_INFO *s)
{
    if (g_dodcfg.mode == 2u)
        agxdod_fill_signal(a, s);
}
#endif

/* ---- PnP ---------------------------------------------------------------------------------------------------------------- */

static NTSTATUS AgxDodAddDevice(IN_CONST_PDEVICE_OBJECT PhysicalDeviceObject, OUT_PPVOID MiniportDeviceContext)
{
    AGXDOD_ADAPTER *a;

    if (!PhysicalDeviceObject || !MiniportDeviceContext)
        return STATUS_INVALID_PARAMETER;
    a = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*a), AGXDOD_POOL_TAG); /* zeroed */
    if (!a)
        return STATUS_NO_MEMORY;
    a->pdo = PhysicalDeviceObject;
    *MiniportDeviceContext = a;
    return STATUS_SUCCESS;
}

/* Fail-closed POST acquire (plan T12, Ruling plan-1). Every refusal returns before any mapping, mode change or pixel write. */
static NTSTATUS AgxDodStartDevice(IN_CONST_PVOID MiniportDeviceContext, IN_PDXGK_START_INFO DxgkStartInfo,
                                  IN_PDXGKRNL_INTERFACE DxgkInterface, OUT_PULONG NumberOfVideoPresentSources,
                                  OUT_PULONG NumberOfChildren)
{
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)MiniportDeviceContext;
    DXGK_DISPLAY_INFORMATION di;
    struct agx_fb_mode m;
    uint64_t len;
    ULONG n;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(DxgkStartInfo);
    if (!a || !DxgkInterface || !NumberOfVideoPresentSources || !NumberOfChildren)
        return STATUS_INVALID_PARAMETER;
    agxdod_unmap(a);
    RtlZeroMemory(&a->dxgk, sizeof(a->dxgk));
    n = DxgkInterface->Size < sizeof(a->dxgk) ? DxgkInterface->Size : (ULONG)sizeof(a->dxgk);
    RtlCopyMemory(&a->dxgk, DxgkInterface, n);
    a->dxgk.Size = n;

    RtlZeroMemory(&di, sizeof(di));
    if (agxdod_acquire2_offered(&a->dxgk)) {
        DXGK_DISPLAY_OWNERSHIP_FLAGS flags;

        flags.Value = 0;
        st = a->dxgk.DxgkCbAcquirePostDisplayOwnership2(a->dxgk.DeviceHandle, &di, &flags);
        agxdod_log("acquire2 st=0x%08x FrameBufferState %u\n", (unsigned)st, (unsigned)flags.FrameBufferState);
    } else if (a->dxgk.Size >= RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DxgkCbAcquirePostDisplayOwnership) &&
               a->dxgk.DxgkCbAcquirePostDisplayOwnership) {
        st = a->dxgk.DxgkCbAcquirePostDisplayOwnership(a->dxgk.DeviceHandle, &di);
        agxdod_log("acquire st=0x%08x (acquire2 not offered: interface size %u version 0x%x)\n", (unsigned)st,
                   (unsigned)a->dxgk.Size, (unsigned)a->dxgk.Version);
    } else {
        agxdod_log("post refused: no acquire callback (interface size %u)\n", (unsigned)a->dxgk.Size);
        return STATUS_UNSUCCESSFUL;
    }
    if (!NT_SUCCESS(st)) {
        agxdod_log("post refused: acquire failed st=0x%08x\n", (unsigned)st);
        return STATUS_UNSUCCESSFUL;
    }
    if (di.Width == 0) {
        agxdod_log("post width 0\n");
        return STATUS_UNSUCCESSFUL;
    }
    m.width = di.Width;
    m.height = di.Height;
    m.pitch = di.Pitch;
    m.fmt = (uint32_t)di.ColorFormat;
    m.pa = (uint64_t)di.PhysicAddress.QuadPart;
    if (!agx_fb_mode_ok(&m)) {
        agxdod_log("post refused: mode %ux%u pitch %u fmt %u pa 0x%llx is not the POST geometry\n", m.width, m.height, m.pitch,
                   m.fmt, (unsigned long long)m.pa);
        return STATUS_UNSUCCESSFUL;
    }
    len = (uint64_t)m.pitch * m.height;
    if (!agx_fb_pa_allowed(&m, m.pa, len)) {
        agxdod_log("post refused: range pa 0x%llx len 0x%llx fails the address rule\n", (unsigned long long)m.pa,
                   (unsigned long long)len);
        return STATUS_UNSUCCESSFUL;
    }

#ifdef AGXDOD_PANEL
    if (agx_disp_timing(&a->tim, m.width, m.height, AGX_DISP_HZ) != AGX_OK) {
        agxdod_log("post refused: no %u Hz timing for %ux%u\n", AGX_DISP_HZ, m.width, m.height);
        return STATUS_UNSUCCESSFUL;
    }
    a->edid_ok = agx_edid_build(a->edid, m.width, m.height, AGX_DISP_PPI_MILLI) ? TRUE : FALSE;
#endif
    a->fb = MmMapIoSpaceEx(di.PhysicAddress, (SIZE_T)len, PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (!a->fb) {
        agxdod_log("post refused: MmMapIoSpaceEx(0x%llx, 0x%llx) failed\n", (unsigned long long)m.pa, (unsigned long long)len);
        return STATUS_UNSUCCESSFUL;
    }
    a->fb_len = (SIZE_T)len;
    a->post = di;
    a->mode = m;
    a->visible = FALSE;
    a->started = TRUE;
    *NumberOfVideoPresentSources = 1;
    *NumberOfChildren = 1;
    agxdod_log("post %ux%u pitch %u fmt %u pa 0x%llx ok\n", m.width, m.height, m.pitch, m.fmt, (unsigned long long)m.pa);
#ifdef AGXDOD_PANEL
    agxdod_log("panel: internal child, %u Hz (total %ux%u, pixel clock %llu Hz), EDID %s\n", a->tim.hz, a->tim.htotal, a->tim.vtotal, (unsigned long long)a->tim.pixel_hz,
               a->edid_ok ? "OBT3456 345x223 mm" : "none");
    if (g_dodcfg.mode == 2u || g_dodcfg.async)
        agxdod_2b_start(a); /* DISPLAY.md 10 (068) */
#endif
    agxdod_flush("dod start");
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDodStopDevice(IN_CONST_PVOID MiniportDeviceContext)
{
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)MiniportDeviceContext;

    if (a) {
#ifdef AGXDOD_PANEL
        agxdod_2b_stop(a); /* DISPLAY.md 10 (068): the boot framebuffer back on screen first */
#endif
        agxdod_unmap(a); /* no hardware to stop: the framebuffer stays as it is for the next owner */
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDodRemoveDevice(IN_CONST_PVOID MiniportDeviceContext)
{
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)MiniportDeviceContext;

    if (a) {
#ifdef AGXDOD_PANEL
        agxdod_2b_stop(a);
#endif
        agxdod_unmap(a);
        ExFreePoolWithTag(a, AGXDOD_POOL_TAG);
    }
    return STATUS_SUCCESS;
}

static VOID AgxDodResetDevice(IN_CONST_PVOID MiniportDeviceContext)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext); /* no hardware state to reset */
}

static VOID AgxDodUnload(VOID)
{
}

static NTSTATUS AgxDodDispatchIoRequest(IN_CONST_PVOID MiniportDeviceContext, IN_ULONG VidPnSourceId,
                                        IN_PVIDEO_REQUEST_PACKET VideoRequestPacket)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(VidPnSourceId);
    UNREFERENCED_PARAMETER(VideoRequestPacket);
    return STATUS_NOT_SUPPORTED;
}

/* No VSync in DisplayMode 1 (no ControlInterrupt, no GetScanLine, RW K3), so nothing interrupts for this driver there. DISPLAY.md 10 (068), DisplayMode 2 with the flip
 * service: the flip SPI (148, edge, the last GPU0 _CRS line) means "a flip finished"; the ISR reads STATUS (one hypercall, clears what it read) and queues the DPC, which
 * wakes the worker. Every other line of the node is not ours here: FALSE without a read. */
static BOOLEAN AgxDodInterruptRoutine(IN_CONST_PVOID MiniportDeviceContext, IN_ULONG MessageNumber)
{
#ifdef AGXDOD_PANEL
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)MiniportDeviceContext;
    struct agx_dflip_status st;

    UNREFERENCED_PARAMETER(MessageNumber);
    if (!a || !a->flip || !a->irq)
        return FALSE;
    InterlockedIncrement(&a->n_isr); /* 072: the health line's SPI count */
    if (agx_wflip_status(&st) != 0 || !agxdod_take(a, &st, FALSE))
        return FALSE;
    InterlockedIncrement(&a->n_isr_claimed);
    InterlockedExchange(&a->dpc_signal, 1);
    a->dxgk.DxgkCbQueueDpc(a->dxgk.DeviceHandle);
    return TRUE;
#else
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(MessageNumber);
    return FALSE;
#endif
}

static VOID AgxDodDpcRoutine(IN_CONST_PVOID MiniportDeviceContext)
{
#ifdef AGXDOD_PANEL
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)MiniportDeviceContext;

    if (!a)
        return;
    InterlockedIncrement(&a->n_dpc);
    if (InterlockedExchange(&a->dpc_signal, 0))
        KeSetEvent(&a->done_ev, IO_NO_INCREMENT, FALSE);
    if (a->cfg_mode == 2u || a->async)
        a->dxgk.DxgkCbNotifyDpc(a->dxgk.DeviceHandle); /* after every DxgkCbNotifyInterrupt (vsync, present progress) */
#else
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
#endif
}

#ifdef AGXDOD_PANEL
/* DISPLAY.md 10 (068), DisplayMode 2 only: the display-only vsync from the timer (agxdod_tick) */
static NTSTATUS AgxDodControlInterrupt(IN_CONST_HANDLE hAdapter, IN_CONST_DXGK_INTERRUPT_TYPE InterruptType, IN_BOOLEAN EnableInterrupt)
{
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)hAdapter;
    static volatile LONG logs;

    if (!a)
        return STATUS_INVALID_PARAMETER;
    if (InterlockedIncrement(&logs) <= 4)
        agxdod_log("ControlInterrupt: type %u enable %u (timer %s)\n", (unsigned)InterruptType, (unsigned)EnableInterrupt, a->tmr ? "on" : "off");
    if (InterruptType != DXGK_INTERRUPT_DISPLAYONLY_VSYNC)
        return STATUS_NOT_IMPLEMENTED;
    /* dxgkrnl 28000 [re, 10.11]: with ControlInterrupt registered the BLTQUEUE uses its HW vsync source: StartHwVSync calls this with enable 1 and arms a TDR timer
     * (TdrDodVSyncDelay) that every DISPLAYONLY_VSYNC re-arms (BLTQUEUE_HW_VSYNC_SOURCE::ResetTdrTimer); a timer that runs out switches to the emulated source and raises a DOD TDR. */
    InterlockedExchange(&a->vsync_on, EnableInterrupt ? 1 : 0);
    InterlockedExchange(&a->vsync_ctl, EnableInterrupt ? 1 : 0);
    a->flush_req = TRUE; /* 072: the worker writes the crumb file within AGXDOD_HOUSEKEEP_MS (no file write here: dxgkrnl holds its vsync push lock) */
    return STATUS_SUCCESS;
}

/* DisplayMode 2 only: the simulated scan line from the last timer tick, at the refresh the timer runs (agx_disp_scanline, the full path's) */
static NTSTATUS AgxDodGetScanLine(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_GETSCANLINE pGetScanLine)
{
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)hAdapter;
    uint32_t line = 0;
    _Bool vb = 0;

    if (!a || !pGetScanLine || pGetScanLine->VidPnTargetId != AGXDOD_TARGET_ID)
        return STATUS_INVALID_PARAMETER;
    agx_disp_scanline(agxdod_us(a, agxdod_qpc()), agxdod_us(a, a->vsync_qpc), &a->tim, &line, &vb);
    pGetScanLine->ScanLine = line;
    pGetScanLine->InVerticalBlank = vb ? TRUE : FALSE;
    return STATUS_SUCCESS;
}
#endif

/* No hardware access in any power state (plan T12: SetPowerState touches nothing; the never-send list forbids every display power
 * message). The framebuffer contents are left as they are. */
static NTSTATUS AgxDodSetPowerState(IN_CONST_PVOID MiniportDeviceContext, IN_ULONG DeviceUid,
                                    IN_DEVICE_POWER_STATE DevicePowerState, IN_POWER_ACTION ActionType)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(DeviceUid);
    UNREFERENCED_PARAMETER(DevicePowerState);
    UNREFERENCED_PARAMETER(ActionType);
    return STATUS_SUCCESS;
}

/* ---- children ----------------------------------------------------------------------------------------------------------- */

static NTSTATUS AgxDodQueryChildRelations(IN_CONST_PVOID MiniportDeviceContext, PDXGK_CHILD_DESCRIPTOR ChildRelations,
                                          ULONG ChildRelationsSize)
{
    DXGK_CHILD_DESCRIPTOR *c = ChildRelations;

    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    if (!c || ChildRelationsSize < sizeof(*c))
        return STATUS_BUFFER_TOO_SMALL;
    c->ChildDeviceType = TypeVideoOutput;
#ifdef AGXDOD_PANEL
    /* inside agxkmd the child is the built-in panel, as agx_wdisp_query_child_relations reports it: INTERNAL makes it the integrated display (DPI from the EDID size, no "Generic Monitor").
     * TypeVideoOutput, not TypeIntegratedDisplay: the full path's child is the same and its monitor arrived with our EDID on hardware (052) */
    c->ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_INTERNAL;
#else
    /* The POST information says nothing about the connector, so OTHER, not INTERNAL. */
    c->ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_OTHER;
#endif
    c->ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
    c->ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
    c->ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected; /* the boot panel: no hot-plug source in this driver */
    c->AcpiUid = 0;
    c->ChildUid = AGXDOD_TARGET_ID;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDodQueryChildStatus(IN_CONST_PVOID MiniportDeviceContext, INOUT_PDXGK_CHILD_STATUS ChildStatus,
                                       IN_BOOLEAN NonDestructiveOnly)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(NonDestructiveOnly);
    if (!ChildStatus || ChildStatus->ChildUid != AGXDOD_TARGET_ID)
        return STATUS_INVALID_PARAMETER;
    switch (ChildStatus->Type) {
    case StatusConnection:
        ChildStatus->HotPlug.Connected = TRUE;
        return STATUS_SUCCESS;
    case StatusRotation:
        ChildStatus->Rotation.Angle = 0;
        return STATUS_SUCCESS;
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

/* Inside agxkmd: the GOP's EDID, the same 128 bytes and the same paging as agx_wdisp_query_device_descriptor (one block, no extension). The standalone agxdod.sys has no EDID source:
 * the monitor's one mode comes from RecommendMonitorModes. */
static NTSTATUS AgxDodQueryDeviceDescriptor(IN_CONST_PVOID MiniportDeviceContext, IN_ULONG ChildUid,
                                            INOUT_PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor)
{
#ifdef AGXDOD_PANEL
    const AGXDOD_ADAPTER *a = (const AGXDOD_ADAPTER *)MiniportDeviceContext;
    ULONG n;

    if (!a || !DeviceDescriptor || ChildUid != AGXDOD_TARGET_ID)
        return STATUS_INVALID_PARAMETER;
    if (!a->started || !a->edid_ok)
        return STATUS_MONITOR_NO_DESCRIPTOR;
    if (DeviceDescriptor->DescriptorOffset >= AGX_EDID_BYTES)
        return STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
    n = AGX_EDID_BYTES - DeviceDescriptor->DescriptorOffset;
    if (n > DeviceDescriptor->DescriptorLength)
        n = DeviceDescriptor->DescriptorLength;
    if (!DeviceDescriptor->DescriptorBuffer)
        return STATUS_INVALID_PARAMETER;
    RtlCopyMemory(DeviceDescriptor->DescriptorBuffer, a->edid + DeviceDescriptor->DescriptorOffset, n);
    return STATUS_SUCCESS;
#else
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(ChildUid);
    UNREFERENCED_PARAMETER(DeviceDescriptor);
    return STATUS_MONITOR_NO_DESCRIPTOR;
#endif
}

/* ---- adapter info and pointer ------------------------------------------------------------------------------------------- */

/* DRIVERCAPS: WDDMVersion 1.2 and SupportNonVGA (RW K10); HighestAcceptableAddress all ones (no device DMA, the sample's value,
 * RW K10 source bdd.cxx:286-297); everything else zero. The structure grows with the DDI version and Dxgkrnl sizes it for the
 * declared one, so the size check covers only the fields written here. */
static NTSTATUS agxdod_query_drivercaps(DXGK_DRIVERCAPS *caps, UINT size)
{
    if (!caps || size < RTL_SIZEOF_THROUGH_FIELD(DXGK_DRIVERCAPS, SupportNonVGA))
        return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(caps, size < sizeof(*caps) ? size : sizeof(*caps));
    caps->HighestAcceptableAddress.QuadPart = -1;
    caps->WDDMVersion = DXGKDDI_WDDMv1_2;
    caps->SupportNonVGA = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDodQueryAdapterInfo(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_QUERYADAPTERINFO pQueryAdapterInfo)
{
    NTSTATUS st;

    if (!pQueryAdapterInfo)
        return STATUS_INVALID_PARAMETER;
    if (pQueryAdapterInfo->Type == DXGKQAITYPE_DRIVERCAPS) {
        st = agxdod_query_drivercaps((DXGK_DRIVERCAPS *)pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize);
#ifdef AGXDOD_PANEL
        /* 076 (DISPLAY.md 10.15): the pointer is ours in DisplayMode 2 (DisplayHwCursor 1): DWM stops drawing it into its frames, and SetPointerPosition moves it at the tick */
        if (NT_SUCCESS(st) && hAdapter && ((const AGXDOD_ADAPTER *)hAdapter)->hwcur &&
            pQueryAdapterInfo->OutputDataSize >= RTL_SIZEOF_THROUGH_FIELD(DXGK_DRIVERCAPS, PointerCaps)) {
            DXGK_DRIVERCAPS *caps = (DXGK_DRIVERCAPS *)pQueryAdapterInfo->pOutputData;

            caps->MaxPointerWidth = AGX_DCUR_MAX;
            caps->MaxPointerHeight = AGX_DCUR_MAX;
            caps->PointerCaps.Value = 0;
            caps->PointerCaps.Monochrome = 1;
            caps->PointerCaps.Color = 1;
            caps->PointerCaps.MaskedColor = 1;
            agxdod_log("DRIVERCAPS: hardware pointer %ux%u, monochrome + color + masked color (076)\n", AGX_DCUR_MAX, AGX_DCUR_MAX);
        }
#else
        UNREFERENCED_PARAMETER(hAdapter);
#endif
        return st;
    }
    return STATUS_NOT_SUPPORTED;
}

/* Without the 076 pointer (MaxPointerWidth 0): hiding it is a no-op, showing one is not supported. With it (DisplayMode 2, DisplayHwCursor 1, PASSIVE_LEVEL per d3dkmddi.h):
 * X / Y are the pointer's top-left pixel; the worker draws it at the next tick (agxdod_ptr_frame). */
static NTSTATUS AgxDodSetPointerPosition(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SETPOINTERPOSITION pSetPointerPosition)
{
#ifdef AGXDOD_PANEL
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)hAdapter;
    KIRQL irql;
    BOOLEAN ours = FALSE;
#endif

    if (!pSetPointerPosition)
        return STATUS_INVALID_PARAMETER;
#ifdef AGXDOD_PANEL
    if (a && a->hwcur) {
        if (pSetPointerPosition->VidPnSourceId != AGXDOD_SOURCE_ID)
            return STATUS_INVALID_PARAMETER;
        KeAcquireSpinLock(&a->cur_lk, &irql);
        if (a->hwcur) {
            ours = TRUE;
            if (pSetPointerPosition->Flags.Visible) {
                a->cur_x = pSetPointerPosition->X;
                a->cur_y = pSetPointerPosition->Y;
            }
            a->cur_vis = pSetPointerPosition->Flags.Visible ? TRUE : FALSE;
            a->cur_moves++;
        }
        KeReleaseSpinLock(&a->cur_lk, irql);
        if (ours) {
            InterlockedExchange(&a->cur_dirty, 1);
            return STATUS_SUCCESS;
        }
    }
#else
    UNREFERENCED_PARAMETER(hAdapter);
#endif
    return pSetPointerPosition->Flags.Visible ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS;
}

static NTSTATUS AgxDodSetPointerShape(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SETPOINTERSHAPE pSetPointerShape)
{
#ifdef AGXDOD_PANEL
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)hAdapter;
    const DXGKARG_SETPOINTERSHAPE *p = pSetPointerShape;
    struct agx_dcur_shape *t;
    agx_status ast = AGX_EINVAL;
    KIRQL irql;

    if (!a || !p || !a->hwcur)
        return STATUS_NOT_SUPPORTED;
    if (p->VidPnSourceId != AGXDOD_SOURCE_ID)
        return STATUS_INVALID_PARAMETER;
    ExAcquireFastMutex(&a->cur_smx);
    if (a->hwcur && a->cur_next) {
        __try {
            ast = agx_dcur_convert(p->Flags.Value, p->Width, p->Height, p->Pitch, (const uint8_t *)p->pPixels, p->XHot, p->YHot, a->cur_next);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ast = AGX_EINVAL;
        }
    }
    KeAcquireSpinLock(&a->cur_lk, &irql);
    if (ast == AGX_OK && a->hwcur) {
        t = a->cur_live;
        a->cur_live = a->cur_next;
        a->cur_next = t;
        a->cur_gen++;
        a->cur_have = TRUE;
        a->cur_shapes++;
    } else {
        a->cur_have = FALSE; /* refused: the system draws this shape itself, so ours must not show */
        a->cur_refused++;
    }
    KeReleaseSpinLock(&a->cur_lk, irql);
    ExReleaseFastMutex(&a->cur_smx);
    InterlockedExchange(&a->cur_dirty, 1);
    if (a->cur_refused <= 4u && ast != AGX_OK)
        agxdod_log("SetPointerShape: flags 0x%x %ux%u pitch %u refused (076: the system draws it)\n", (unsigned)p->Flags.Value, (unsigned)p->Width, (unsigned)p->Height,
                   (unsigned)p->Pitch);
    return ast == AGX_OK ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
#else
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pSetPointerShape);
    return STATUS_NOT_SUPPORTED;
#endif
}

/* ---- VidPN: one source, one target, one mode (the POST mode); no mode change ever reaches hardware ------------------------ */

static NTSTATUS agxdod_vidpn(const AGXDOD_ADAPTER *a, D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE **vif)
{
    if (a->dxgk.Size < RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DxgkCbQueryVidPnInterface) || !a->dxgk.DxgkCbQueryVidPnInterface)
        return STATUS_INVALID_PARAMETER;
    return a->dxgk.DxgkCbQueryVidPnInterface(h, DXGK_VIDPN_INTERFACE_VERSION_V1, vif);
}

/* Pinned source mode of source 0: STATUS_SUCCESS with *is_post set, or STATUS_GRAPHICS_MODE_NOT_PINNED when none is pinned. */
static NTSTATUS agxdod_pinned_source_is_post(const AGXDOD_ADAPTER *a, D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif,
                                             BOOLEAN *is_post)
{
    D3DKMDT_HVIDPNSOURCEMODESET set;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *sif;
    const D3DKMDT_VIDPN_SOURCE_MODE *pinned = NULL;
    NTSTATUS st;

    *is_post = FALSE;
    st = vif->pfnAcquireSourceModeSet(h, AGXDOD_SOURCE_ID, &set, &sif);
    if (!NT_SUCCESS(st))
        return st;
    st = sif->pfnAcquirePinnedModeInfo(set, &pinned);
    if (NT_SUCCESS(st) && pinned) {
        *is_post = agxdod_source_mode_is_post(a, pinned);
        sif->pfnReleaseModeInfo(set, pinned);
        st = STATUS_SUCCESS;
    } else if (NT_SUCCESS(st) || st == STATUS_GRAPHICS_MODE_NOT_PINNED) {
        st = STATUS_GRAPHICS_MODE_NOT_PINNED;
    }
    vif->pfnReleaseSourceModeSet(h, set);
    g_dodx.sst = (LONG)st;
    return st;
}

static NTSTATUS agxdod_pinned_target_is_post(const AGXDOD_ADAPTER *a, D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif,
                                             BOOLEAN *is_post)
{
    D3DKMDT_HVIDPNTARGETMODESET set;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *tif;
    const D3DKMDT_VIDPN_TARGET_MODE *pinned = NULL;
    NTSTATUS st;

    *is_post = FALSE;
    st = vif->pfnAcquireTargetModeSet(h, AGXDOD_TARGET_ID, &set, &tif);
    if (!NT_SUCCESS(st))
        return st;
    st = tif->pfnAcquirePinnedModeInfo(set, &pinned);
    if (NT_SUCCESS(st) && pinned) {
        *is_post = agxdod_target_mode_is_post(a, pinned);
        tif->pfnReleaseModeInfo(set, pinned);
        st = STATUS_SUCCESS;
    } else if (NT_SUCCESS(st) || st == STATUS_GRAPHICS_MODE_NOT_PINNED) {
        st = STATUS_GRAPHICS_MODE_NOT_PINNED;
    }
    vif->pfnReleaseTargetModeSet(h, set);
    g_dodx.tst = (LONG)st;
    return st;
}

/* Every path is 0 -> 0 with identity (or not yet chosen) scaling and rotation. *npaths gets the path count. */
static NTSTATUS agxdod_paths_ok(D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif, BOOLEAN *ok, SIZE_T *npaths)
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
    g_dodx.npaths = (ULONG)*npaths;
    st = tif->pfnAcquireFirstPathInfo(top, &p);
    while (st == STATUS_SUCCESS && p) {
        if (!agxdod_path_ok(p)) {
            *ok = FALSE;
            g_dodx.why = "a path that is not 0 -> 0 identity";
        }
        st = tif->pfnAcquireNextPathInfo(top, p, &next);
        tif->pfnReleasePathInfo(top, p);
        p = (st == STATUS_SUCCESS) ? next : NULL;
    }
    return (st == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET || st == STATUS_SUCCESS) ? STATUS_SUCCESS : st;
}

static NTSTATUS AgxDodIsSupportedVidPn(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_ISSUPPORTEDVIDPN pIsSupportedVidPn)
{
    const AGXDOD_ADAPTER *a = (const AGXDOD_ADAPTER *)hAdapter;
    const DXGK_VIDPN_INTERFACE *vif;
    BOOLEAN ok, post;
    SIZE_T npaths;
    NTSTATUS st;

    if (!a || !pIsSupportedVidPn)
        return STATUS_INVALID_PARAMETER;
    pIsSupportedVidPn->IsVidPnSupported = FALSE;
    if (pIsSupportedVidPn->hDesiredVidPn == 0) {
        pIsSupportedVidPn->IsVidPnSupported = TRUE; /* the empty VidPN: nothing to show */
        return STATUS_SUCCESS;
    }
    st = agxdod_vidpn(a, pIsSupportedVidPn->hDesiredVidPn, &vif);
    if (!NT_SUCCESS(st))
        return st;
    st = agxdod_paths_ok(pIsSupportedVidPn->hDesiredVidPn, vif, &ok, &npaths);
    if (!NT_SUCCESS(st))
        return st;
    if (!ok)
        return STATUS_SUCCESS;
    if (npaths == 0) {
        pIsSupportedVidPn->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }
    st = agxdod_pinned_source_is_post(a, pIsSupportedVidPn->hDesiredVidPn, vif, &post);
    if (st == STATUS_SUCCESS && !post) {
        g_dodx.why = "pinned source mode is not the POST mode";
        return STATUS_SUCCESS;
    }
    if (st != STATUS_SUCCESS && st != STATUS_GRAPHICS_MODE_NOT_PINNED)
        return st;
    st = agxdod_pinned_target_is_post(a, pIsSupportedVidPn->hDesiredVidPn, vif, &post);
    if (st == STATUS_SUCCESS && !post) {
        g_dodx.why = "pinned target mode is not the POST mode";
        return STATUS_SUCCESS;
    }
    if (st != STATUS_SUCCESS && st != STATUS_GRAPHICS_MODE_NOT_PINNED)
        return st;
    pIsSupportedVidPn->IsVidPnSupported = TRUE;
    return STATUS_SUCCESS;
}

/* Dxgkrnl builds the functional VidPN itself through EnumVidPnCofuncModality. */
static NTSTATUS AgxDodRecommendFunctionalVidPn(IN_CONST_HANDLE hAdapter,
                                               IN_CONST_PDXGKARG_RECOMMENDFUNCTIONALVIDPN_CONST pRecommendFunctionalVidPn)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pRecommendFunctionalVidPn);
    return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
}

/* Source 0 has no pinned mode: give it a new mode set holding only the POST mode. A pinned set is left alone. */
static NTSTATUS agxdod_offer_source_mode(const AGXDOD_ADAPTER *a, D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif)
{
    D3DKMDT_HVIDPNSOURCEMODESET set;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *sif;
    D3DKMDT_VIDPN_SOURCE_MODE *mode = NULL;
    BOOLEAN post;
    NTSTATUS st;

    st = agxdod_pinned_source_is_post(a, h, vif, &post);
    if (st != STATUS_GRAPHICS_MODE_NOT_PINNED)
        return NT_SUCCESS(st) ? STATUS_SUCCESS : st;
    st = vif->pfnCreateNewSourceModeSet(h, AGXDOD_SOURCE_ID, &set, &sif);
    if (!NT_SUCCESS(st))
        return st;
    st = sif->pfnCreateNewModeInfo(set, &mode);
    if (NT_SUCCESS(st)) {
        agxdod_fill_source_mode(a, mode, D3DDDIFMT_A8R8G8B8);
        st = sif->pfnAddMode(set, mode);
        if (!NT_SUCCESS(st))
            sif->pfnReleaseModeInfo(set, mode);
    }
    if (NT_SUCCESS(st)) {
        NTSTATUS st2;

        /* the second layout is optional: a refusal keeps the A8R8G8B8 mode */
        mode = NULL;
        st2 = sif->pfnCreateNewModeInfo(set, &mode);
        if (NT_SUCCESS(st2)) {
            agxdod_fill_source_mode(a, mode, D3DDDIFMT_X8R8G8B8);
            st2 = sif->pfnAddMode(set, mode);
            if (!NT_SUCCESS(st2))
                sif->pfnReleaseModeInfo(set, mode);
        }
        if (!NT_SUCCESS(st2))
            AGXDOD_EXIT("dod source mode x8", TRUE, FALSE, "EnumCofunc: X8R8G8B8 source mode refused 0x%08x, A8R8G8B8 only\n", (unsigned)st2);
    }
    if (NT_SUCCESS(st))
        st = vif->pfnAssignSourceModeSet(h, AGXDOD_SOURCE_ID, set);
    if (!NT_SUCCESS(st))
        vif->pfnReleaseSourceModeSet(h, set);
    return st;
}

static NTSTATUS agxdod_offer_target_mode(const AGXDOD_ADAPTER *a, D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif)
{
    D3DKMDT_HVIDPNTARGETMODESET set;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *tif;
    D3DKMDT_VIDPN_TARGET_MODE *mode = NULL;
    BOOLEAN post;
    NTSTATUS st;

    st = agxdod_pinned_target_is_post(a, h, vif, &post);
    if (st != STATUS_GRAPHICS_MODE_NOT_PINNED)
        return NT_SUCCESS(st) ? STATUS_SUCCESS : st;
    st = vif->pfnCreateNewTargetModeSet(h, AGXDOD_TARGET_ID, &set, &tif);
    if (!NT_SUCCESS(st))
        return st;
    st = tif->pfnCreateNewModeInfo(set, &mode);
    if (NT_SUCCESS(st)) {
        agxdod_fill_target_signal(a, &mode->VideoSignalInfo);
#ifdef AGXDOD_PANEL
        agxdod_target_refresh(a, &mode->VideoSignalInfo); /* 071: DisplayMode 2 (ControlInterrupt registered) */
#endif
        mode->Preference = D3DKMDT_MP_PREFERRED;
        st = tif->pfnAddMode(set, mode);
        if (!NT_SUCCESS(st))
            tif->pfnReleaseModeInfo(set, mode);
    }
    if (NT_SUCCESS(st))
        st = vif->pfnAssignTargetModeSet(h, AGXDOD_TARGET_ID, set);
    if (!NT_SUCCESS(st))
        vif->pfnReleaseTargetModeSet(h, set);
    return st;
}

/* Identity-only scaling and rotation support on the 0 -> 0 path, unless the path's scaling or rotation is the pivot. */
static NTSTATUS agxdod_path_support(D3DKMDT_HVIDPN h, const DXGK_VIDPN_INTERFACE *vif)
{
    D3DKMDT_HVIDPNTOPOLOGY top;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *tif;
    const D3DKMDT_VIDPN_PRESENT_PATH *p = NULL;
    D3DKMDT_VIDPN_PRESENT_PATH local;
    NTSTATUS st;

    st = vif->pfnGetTopology(h, &top, &tif);
    if (!NT_SUCCESS(st))
        return st;
    st = tif->pfnAcquirePathInfo(top, AGXDOD_SOURCE_ID, AGXDOD_TARGET_ID, &p);
    if (!NT_SUCCESS(st) || !p)
        return NT_SUCCESS(st) ? STATUS_SUCCESS : st;
    local = *p;
    tif->pfnReleasePathInfo(top, p);
    RtlZeroMemory(&local.ContentTransformation.ScalingSupport, sizeof(local.ContentTransformation.ScalingSupport));
    RtlZeroMemory(&local.ContentTransformation.RotationSupport, sizeof(local.ContentTransformation.RotationSupport));
    local.ContentTransformation.ScalingSupport.Identity = 1;
    local.ContentTransformation.RotationSupport.Identity = 1;
    local.ContentTransformation.RotationSupport.Offset0 = 1; /* 0x11, see agx_wdisp_path_support: required for path-independent rotation, ORed in by dxgkrnl otherwise */
    return tif->pfnUpdatePathSupportInfo(top, &local);
}

static NTSTATUS AgxDodEnumVidPnCofuncModality(IN_CONST_HANDLE hAdapter,
                                              IN_CONST_PDXGKARG_ENUMVIDPNCOFUNCMODALITY_CONST pEnumCofuncModality)
{
    const AGXDOD_ADAPTER *a = (const AGXDOD_ADAPTER *)hAdapter;
    const DXGK_VIDPN_INTERFACE *vif;
    D3DKMDT_HVIDPN h;
    D3DKMDT_ENUMCOFUNCMODALITY_PIVOT_TYPE pt;
    BOOLEAN ok;
    SIZE_T npaths;
    NTSTATUS st;

    if (!a || !pEnumCofuncModality)
        return STATUS_INVALID_PARAMETER;
    h = pEnumCofuncModality->hConstrainingVidPn;
    pt = pEnumCofuncModality->EnumPivotType;
    st = agxdod_vidpn(a, h, &vif);
    if (!NT_SUCCESS(st))
        return st;
    st = agxdod_paths_ok(h, vif, &ok, &npaths);
    if (!NT_SUCCESS(st))
        return st;
    if (!ok)
        return STATUS_GRAPHICS_INVALID_VIDPN;
    if (npaths == 0)
        return STATUS_SUCCESS;
    if (!(pt == D3DKMDT_EPT_VIDPNSOURCE && pEnumCofuncModality->EnumPivot.VidPnSourceId == AGXDOD_SOURCE_ID)) {
        st = agxdod_offer_source_mode(a, h, vif);
        g_dodx.offer_s = (LONG)st;
        if (!NT_SUCCESS(st))
            return st;
    }
    if (!(pt == D3DKMDT_EPT_VIDPNTARGET && pEnumCofuncModality->EnumPivot.VidPnTargetId == AGXDOD_TARGET_ID)) {
        st = agxdod_offer_target_mode(a, h, vif);
        g_dodx.offer_t = (LONG)st;
        if (!NT_SUCCESS(st))
            return st;
    }
    if (pt != D3DKMDT_EPT_SCALING && pt != D3DKMDT_EPT_ROTATION)
        st = agxdod_path_support(h, vif);
    return st;
}

/* Visibility is bookkeeping plus a CPU black fill when the source goes dark; no hardware is involved. */
static NTSTATUS AgxDodSetVidPnSourceVisibility(IN_CONST_HANDLE hAdapter,
                                               IN_CONST_PDXGKARG_SETVIDPNSOURCEVISIBILITY pSetVidPnSourceVisibility)
{
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)hAdapter;

    if (!a || !pSetVidPnSourceVisibility)
        return STATUS_INVALID_PARAMETER;
    if (pSetVidPnSourceVisibility->VidPnSourceId != AGXDOD_SOURCE_ID &&
        pSetVidPnSourceVisibility->VidPnSourceId != D3DDDI_ID_ALL)
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    if (!a->started)
        return STATUS_SUCCESS;
#ifdef AGXDOD_PANEL
    if ((a->flip || agxdod_on_ours(a)) && a->visible && !pSetVidPnSourceVisibility->Visible) {
        /* DISPLAY.md 10 (068): dark = the boot framebuffer (filled black below) back on screen; the next visible frame is copied whole into a buffer of ours and flipped.
         * 072: after a 2B end that left a buffer of ours on screen, the same attempt; if it fails the black fill goes into that buffer (agxdod_target). */
        ExAcquireFastMutex(&a->fmx);
        if (a->flip) {
            if (!agxdod_to_boot(a, FALSE))
                agxdod_flip_off(a, "the boot framebuffer did not come back at visibility off");
            agx_dflip_ring_invalidate(&a->ring);
        } else if (agxdod_to_boot(a, FALSE)) {
            a->copy_slot = AGX_DFLIP_SLOT_BOOT;
            a->post_stale = TRUE;
        }
        ExReleaseFastMutex(&a->fmx);
    }
    if (a->visible && !pSetVidPnSourceVisibility->Visible) {
        uint8_t *dst;
        uint32_t pitch;

        agxdod_target(a, &dst, &pitch);
        agx_fb_fill(dst, pitch, a->mode.width, a->mode.height, 0);
    }
#else
    if (a->visible && !pSetVidPnSourceVisibility->Visible)
        agx_fb_fill(a->fb, a->mode.pitch, a->mode.width, a->mode.height, 0);
#endif
    a->visible = pSetVidPnSourceVisibility->Visible ? TRUE : FALSE;
    return STATUS_SUCCESS;
}

/* Accepts only the POST mode on 0 -> 0, or no path at all on source 0; nothing is programmed either way. */
static NTSTATUS AgxDodCommitVidPn(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_COMMITVIDPN_CONST pCommitVidPn)
{
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)hAdapter;
    const DXGK_VIDPN_INTERFACE *vif;
    D3DKMDT_HVIDPNTOPOLOGY top;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *tif;
    SIZE_T nsrc = 0, npaths;
    BOOLEAN ok, post;
    NTSTATUS st;

    if (!a || !pCommitVidPn)
        return STATUS_INVALID_PARAMETER;
    if (pCommitVidPn->AffectedVidPnSourceId != AGXDOD_SOURCE_ID && pCommitVidPn->AffectedVidPnSourceId != D3DDDI_ID_ALL) {
        g_dodx.why = "affected source is not 0";
        return STATUS_GRAPHICS_INVALID_VIDPN;
    }
    st = agxdod_vidpn(a, pCommitVidPn->hFunctionalVidPn, &vif);
    if (!NT_SUCCESS(st))
        return st;
    st = agxdod_paths_ok(pCommitVidPn->hFunctionalVidPn, vif, &ok, &npaths);
    if (!NT_SUCCESS(st))
        return st;
    if (!ok)
        return STATUS_GRAPHICS_INVALID_VIDPN;
    st = vif->pfnGetTopology(pCommitVidPn->hFunctionalVidPn, &top, &tif);
    if (!NT_SUCCESS(st))
        return st;
    st = tif->pfnGetNumPathsFromSource(top, AGXDOD_SOURCE_ID, &nsrc);
    if (st == STATUS_GRAPHICS_SOURCE_NOT_IN_TOPOLOGY || (NT_SUCCESS(st) && nsrc == 0)) {
        g_dodx.why = "source 0 not in the topology (panel off)";
        return STATUS_SUCCESS; /* source 0 is not used: nothing to show, nothing changes */
    }
    if (!NT_SUCCESS(st))
        return st;
    st = agxdod_pinned_source_is_post(a, pCommitVidPn->hFunctionalVidPn, vif, &post);
    if (st != STATUS_SUCCESS || !post) {
        agxdod_log("commit refused: source mode is not the POST mode (st=0x%08x)\n", (unsigned)st);
        return STATUS_GRAPHICS_INVALID_VIDPN;
    }
    st = agxdod_pinned_target_is_post(a, pCommitVidPn->hFunctionalVidPn, vif, &post);
    if (st != STATUS_SUCCESS || !post) {
        agxdod_log("commit refused: target mode is not the POST mode (st=0x%08x)\n", (unsigned)st);
        return STATUS_GRAPHICS_INVALID_VIDPN;
    }
    if (++a->commits == 1) {
        agxdod_log("commit: POST mode %ux%u\n", a->mode.width, a->mode.height);
        agxdod_flush("dod first commit");
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxDodUpdateActiveVidPnPresentPath(IN_CONST_HANDLE hAdapter,
                                                   IN_CONST_PDXGKARG_UPDATEACTIVEVIDPNPRESENTPATH_CONST pUpdateActiveVidPnPresentPath)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pUpdateActiveVidPnPresentPath)
        return STATUS_INVALID_PARAMETER;
    return agxdod_path_ok(&pUpdateActiveVidPnPresentPath->VidPnPresentPathInfo) ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

/* The monitor gets the POST mode as its preferred (and only driver-added) mode. */
static NTSTATUS AgxDodRecommendMonitorModes(IN_CONST_HANDLE hAdapter,
                                            IN_CONST_PDXGKARG_RECOMMENDMONITORMODES_CONST pRecommendMonitorModes)
{
    const AGXDOD_ADAPTER *a = (const AGXDOD_ADAPTER *)hAdapter;
    const DXGK_MONITORSOURCEMODESET_INTERFACE *mif;
    D3DKMDT_MONITOR_SOURCE_MODE *m = NULL;
    NTSTATUS st;

    if (!a || !pRecommendMonitorModes || !pRecommendMonitorModes->pMonitorSourceModeSetInterface)
        return STATUS_INVALID_PARAMETER;
    if (pRecommendMonitorModes->VideoPresentTargetId != AGXDOD_TARGET_ID || !a->started)
        return STATUS_SUCCESS;
    mif = pRecommendMonitorModes->pMonitorSourceModeSetInterface;
    st = mif->pfnCreateNewModeInfo(pRecommendMonitorModes->hMonitorSourceModeSet, &m);
    if (!NT_SUCCESS(st))
        return st;
    agxdod_fill_signal(a, &m->VideoSignalInfo);
    m->ColorBasis = D3DKMDT_CB_SRGB;
    m->ColorCoeffDynamicRanges.FirstChannel = 8;
    m->ColorCoeffDynamicRanges.SecondChannel = 8;
    m->ColorCoeffDynamicRanges.ThirdChannel = 8;
    m->ColorCoeffDynamicRanges.FourthChannel = 0;
    m->Origin = D3DKMDT_MCO_DRIVER;
    m->Preference = D3DKMDT_MP_PREFERRED;
    st = mif->pfnAddMode(pRecommendMonitorModes->hMonitorSourceModeSet, m);
    if (!NT_SUCCESS(st)) {
        mif->pfnReleaseModeInfo(pRecommendMonitorModes->hMonitorSourceModeSet, m);
#ifdef AGXDOD_PANEL
        /* the EDID's DTD already put this mode in the set (as on the full path, agx_wdisp_recommend_monitor_modes): a refused addition loses nothing */
        agxdod_log("RecommendMonitorModes: AddMode 0x%08x, the EDID's mode stays\n", (unsigned)st);
        st = STATUS_SUCCESS;
#else
        if (st == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET)
            st = STATUS_SUCCESS;
#endif
    }
    return st;
}

/* No rotation, scaling, cloning or colour conversion in the driver. */
static NTSTATUS AgxDodQueryVidPnHWCapability(IN_CONST_HANDLE i_hAdapter, INOUT_PDXGKARG_QUERYVIDPNHWCAPABILITY io_pVidPnHWCaps)
{
    UNREFERENCED_PARAMETER(i_hAdapter);
    if (!io_pVidPnHWCaps)
        return STATUS_INVALID_PARAMETER;
    if (io_pVidPnHWCaps->SourceId != AGXDOD_SOURCE_ID || io_pVidPnHWCaps->TargetId != AGXDOD_TARGET_ID)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&io_pVidPnHWCaps->VidPnHWCaps, sizeof(io_pVidPnHWCaps->VidPnHWCaps));
    return STATUS_SUCCESS;
}

/* ---- present ------------------------------------------------------------------------------------------------------------ */

/* Synchronous CPU present, 32 bpp, no rotation. The source surface is never dereferenced directly: it is locked and mapped through
 * an MDL first (Ruling T12-fix1-1: the KMDOD sample does this, blthw.cxx:321-349, UserMode probe when the address is at or below
 * MM_USER_PROBE_ADDRESS; whether Dxgkrnl passes a user VA here on this OS is UNRESOLVED, so the driver handles both). Then each
 * MoveRect's DestRect is copied from the source surface (one agx_fb_blit per move), then the DirtyRects. Ruling T12-fix1-2: this
 * deviates from the plan text "agx_fb_move for MoveRects". An in-place move is right only if the framebuffer equals the last
 * presented frame, and it does not (hidden presents are dropped, going dark fills black, start holds the GOP image); the sample
 * copies move destinations from the source image, blthw.cxx:516-523. agx_fb_move stays in core, host-tested, unused here.
 * Each call checks its rectangle before it writes. A hidden source takes no pixels. */
static NTSTATUS AgxDodPresentDisplayOnly(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_PRESENT_DISPLAYONLY pPresentDisplayOnly)
{
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)hAdapter;
    const DXGKARG_PRESENT_DISPLAYONLY *p = pPresentDisplayOnly;
    agx_status ast = AGX_OK;
    NTSTATUS st = STATUS_SUCCESS;
    PMDL mdl;
    const uint8_t *src;
    SIZE_T srclen;
    KPROCESSOR_MODE mode;
    ULONG i;
#ifdef AGXDOD_PANEL
    LONGLONG t_in = agxdod_qpc(); /* 075: the present histograms count from the DDI entry (the source lock included) */
    BOOLEAN band = FALSE;          /* 119 */
    uint32_t band_y0 = 0;
#endif

    if (!a || !p)
        return STATUS_INVALID_PARAMETER;
    if (!a->started || p->VidPnSourceId != AGXDOD_SOURCE_ID)
        return STATUS_INVALID_PARAMETER;
    if (p->BytesPerPixel != 4 || p->Flags.Rotate || p->Pitch <= 0)
        return STATUS_NOT_SUPPORTED;
    if ((p->NumMoves && !p->pMoves) || (p->NumDirtyRects && !p->pDirtyRect) || ((p->NumMoves || p->NumDirtyRects) && !p->pSource))
        return STATUS_INVALID_PARAMETER;
    if (!a->visible || (!p->NumMoves && !p->NumDirtyRects)) {
#ifdef AGXDOD_PANEL
        if (!a->visible && (p->NumMoves || p->NumDirtyRects))
            InterlockedIncrement(&a->shadow_lost); /* 078: these rectangles never reach the shadow: the next present copies whole */
#endif
        return STATUS_SUCCESS;
    }
    a->presents++; /* copied presents; the exit crumb (AgxDodDdiPresentDisplayOnly) counts every call */

    srclen = (SIZE_T)p->Pitch * a->mode.height;
    if (srclen > 0xFFFFFFFFu)
        return STATUS_INVALID_PARAMETER;
#ifdef AGXDOD_PANEL
    /* 119 (DISPLAY.md 17): the worker reads DWM's source only inside the rectangles when the shadow is live and none of them is bad (agxdod_shadow_take, agxdod_direct):
     * lock and map only the rows they span instead of the whole 31 MB primary. The DDI runs on dxgkrnl's BLTQUEUE worker at our vsync, and DWM's next frame waits for it
     * and for our progress. Anything that may need the whole source (2A, a first or lost present, more rectangles than r[] holds, a bad one) locks it whole, as before. */
    band = FALSE;
    if (a->rows && a->async && a->wth && a->flip && a->shadow_ok && a->shadow_lost == a->shadow_lost_seen && p->NumMoves + p->NumDirtyRects <= AGX_DFLIP_RECTS) {
        struct agx_fb_rect br[AGX_DFLIP_RECTS];
        uint32_t nb = 0, y0 = 0, y1 = 0;

        for (i = 0; i < p->NumMoves; i++)
            br[nb++] = *(const struct agx_fb_rect *)&p->pMoves[i].DestRect;
        for (i = 0; i < p->NumDirtyRects; i++)
            br[nb++] = *(const struct agx_fb_rect *)&p->pDirtyRect[i];
        if (agx_dmiss_band(br, nb, a->mode.width, a->mode.height, &y0, &y1) && (y1 - y0) < a->mode.height) {
            band = TRUE;
            band_y0 = y0;
            srclen = (SIZE_T)p->Pitch * (y1 - y0);
        }
    }
    mdl = IoAllocateMdl(band ? (PVOID)((ULONG_PTR)p->pSource + (ULONG_PTR)band_y0 * (ULONG_PTR)p->Pitch) : p->pSource, (ULONG)srclen, FALSE, FALSE, NULL);
#else
    mdl = IoAllocateMdl(p->pSource, (ULONG)srclen, FALSE, FALSE, NULL);
#endif
    if (!mdl)
        return STATUS_INSUFFICIENT_RESOURCES;
    mode = ((ULONG_PTR)p->pSource <= MM_USER_PROBE_ADDRESS) ? UserMode : KernelMode;
    __try {
        MmProbeAndLockPages(mdl, mode, IoReadAccess);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        st = GetExceptionCode();
    }
    if (!NT_SUCCESS(st)) {
        IoFreeMdl(mdl);
        return st;
    }
    src = (const uint8_t *)MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
    if (!src) {
        MmUnlockPages(mdl);
        IoFreeMdl(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
#ifdef AGXDOD_PANEL
    if (band) {
        src = (const uint8_t *)((ULONG_PTR)src - (ULONG_PTR)band_y0 * (ULONG_PTR)p->Pitch); /* the surface's row 0, never dereferenced outside [y0, y1) */
        a->band_locks++;
    }
#endif

#ifdef AGXDOD_PANEL
    /* DISPLAY.md 10 (068): the worker copies (and flips) the frame; dxgkrnl sends no other present before the progress notification, so one job slot is enough.
     * The worker unlocks and frees the MDL. */
    if (a->async && a->wth && InterlockedCompareExchange(&a->job_full, 1, 0) == 0) {
        if (a->t_present_prev_qpc)
            agxdod_pace_add(a, &a->pp, t_in - a->t_present_prev_qpc); /* 075 */
        a->t_present_prev_qpc = t_in;
        a->job.t_ddi_qpc = t_in;
        {
            const VOID *sva = (const VOID *)((ULONG_PTR)MmGetMdlVirtualAddress(mdl) - (band ? (ULONG_PTR)band_y0 * (ULONG_PTR)p->Pitch : 0)); /* 119: a row band's MDL starts inside */

            if (sva != a->src_last) {
                a->src_changes++; /* 078: diagnostics only (the source's address, never dereferenced) */
                a->src_last = sva;
            }
        }
        a->job.mdl = mdl;
        a->job.src = src;
        a->job.band = band;
        a->job.pitch = (uint32_t)p->Pitch;
        a->job.n = 0;
        a->job.all = (p->NumMoves + p->NumDirtyRects > AGX_DFLIP_RECTS) ? TRUE : FALSE;
        for (i = 0; !a->job.all && i < p->NumMoves; i++)
            a->job.r[a->job.n++] = *(const struct agx_fb_rect *)&p->pMoves[i].DestRect;
        for (i = 0; !a->job.all && i < p->NumDirtyRects; i++)
            a->job.r[a->job.n++] = *(const struct agx_fb_rect *)&p->pDirtyRect[i];
        KeSetEvent(&a->wake, IO_NO_INCREMENT, FALSE);
        if (a->misslog) {
            KIRQL irql;
            LONGLONG tq = agxdod_qpc(), tv = a->vsync_qpc;

            KeAcquireSpinLock(&a->pace_lk, &irql);
            agx_dmiss_present(&a->dm, tv && t_in > tv ? agxdod_us(a, t_in - tv) : 0, agxdod_us(a, tq - t_in)); /* 119: arrival after our tick, the DDI's own time */
            KeReleaseSpinLock(&a->pace_lk, irql);
        }
        return STATUS_PENDING;
    }
    if (band) {
        /* 119: no worker slot after all: the synchronous copy below reads the rectangles only, from the row band */
        a->band_refused++;
    }
    if (a->async && a->wth) {
        /* 078: a present while the job slot is full (dxgkrnl promises none): it goes to the POST buffer below and never reaches the shadow, so the next present copies whole */
        InterlockedIncrement(&a->shadow_lost);
        a->present_sync++;
    }
#endif
    for (i = 0; i < p->NumMoves && ast == AGX_OK; i++)
        ast = agx_fb_blit(a->fb, a->mode.pitch, src, (uint32_t)p->Pitch, a->mode.width, a->mode.height,
                          (const struct agx_fb_rect *)&p->pMoves[i].DestRect, 1);
    if (ast == AGX_OK && p->NumDirtyRects)
        ast = agx_fb_blit(a->fb, a->mode.pitch, src, (uint32_t)p->Pitch, a->mode.width, a->mode.height,
                          (const struct agx_fb_rect *)p->pDirtyRect, p->NumDirtyRects);

    MmUnlockPages(mdl);
    IoFreeMdl(mdl);
    return ast == AGX_OK ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

/* PnP stop of the POST device: black by CPU stores (RW M5), then the POST information exactly as acquired. No power or display
 * message of any kind (never-send list). The mapping is dropped here; a following StopDevice finds nothing left to do. */
static NTSTATUS AgxDodStopDeviceAndReleasePostDisplayOwnership(PVOID MiniportDeviceContext, D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
                                                               PDXGK_DISPLAY_INFORMATION DisplayInfo)
{
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)MiniportDeviceContext;

    if (!a || !DisplayInfo)
        return STATUS_INVALID_PARAMETER;
    if (!a->started || TargetId != AGXDOD_TARGET_ID)
        return STATUS_NOT_SUPPORTED;
#ifdef AGXDOD_PANEL
    agxdod_2b_stop(a); /* DISPLAY.md 10 (068): the boot framebuffer back on screen, our buffers unmapped */
#endif
    agx_fb_fill(a->fb, a->mode.pitch, a->mode.width, a->mode.height, 0);
    *DisplayInfo = a->post;
    agxdod_unmap(a);
    return STATUS_SUCCESS;
}

/* Bugcheck display: the POST mode, no locks, no allocation. */
static NTSTATUS AgxDodSystemDisplayEnable(PVOID MiniportDeviceContext, D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
                                          PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags, UINT *Width, UINT *Height,
                                          D3DDDIFORMAT *ColorFormat)
{
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)MiniportDeviceContext;

    UNREFERENCED_PARAMETER(Flags);
    if (!a || !a->started || TargetId != AGXDOD_TARGET_ID || !Width || !Height || !ColorFormat)
        return STATUS_UNSUCCESSFUL;
#ifdef AGXDOD_PANEL
    if (a->flip || agxdod_on_ours(a)) {
        /* DISPLAY.md 10 (068): the bugcheck screen is drawn into the POST buffer, so the boot framebuffer goes back on screen: one SHOW, then STATUS for up to 100 ms
         * (no lock, no wait object; the monitor's own tick finishes the flip). 072: if a buffer of ours is still on screen after that, the screen is drawn there. */
        uint64_t arg[5], r[6];
        struct agx_dflip_status st;
        unsigned i;

        RtlZeroMemory(&st, sizeof st);
        st.shown = AGX_DFLIP_SLOT_BOOT;
        a->flip = FALSE;
        agx_dflip_show_args(AGX_DFLIP_SLOT_BOOT, a->mode.width, a->mode.height, a->probe.stride, arg);
        for (i = 0; i < 100; i++) {
            if (agx_wflip_call(AGX_DFLIP_OP_SHOW, arg, r) != AGX_DFLIP_E_BUSY)
                break;
            KeStallExecutionProcessor(1000);
        }
        for (i = 0; i < 100; i++) {
            if (agx_wflip_status(&st) != 0 || (st.shown == AGX_DFLIP_SLOT_BOOT && st.state != AGX_DFLIP_ST_BUSY))
                break;
            KeStallExecutionProcessor(1000);
        }
        if (st.shown < AGX_DFLIP_NBUF_MAX && a->mapped[st.shown]) {
            a->sys_fb = a->buf[st.shown].va;
            a->sys_pitch = a->stride;
        }
    }
#endif
    *Width = a->mode.width;
    *Height = a->mode.height;
    *ColorFormat = (D3DDDIFORMAT)a->mode.fmt;
    return STATUS_SUCCESS;
}

/* Bugcheck display: one 32 bpp block at (PositionX, PositionY), clipped to the surface, through agx_fb_blit. */
static VOID AgxDodSystemDisplayWrite(PVOID MiniportDeviceContext, PVOID Source, UINT SourceWidth, UINT SourceHeight,
                                     UINT SourceStride, UINT PositionX, UINT PositionY)
{
    AGXDOD_ADAPTER *a = (AGXDOD_ADAPTER *)MiniportDeviceContext;
    struct agx_fb_rect r;
    uint32_t w, h;

    if (!a || !a->started || !Source || PositionX >= a->mode.width || PositionY >= a->mode.height)
        return;
    w = a->mode.width - PositionX;
    h = a->mode.height - PositionY;
    if (SourceWidth < w)
        w = SourceWidth;
    if (SourceHeight < h)
        h = SourceHeight;
    if (w == 0 || h == 0)
        return;
    r.left = 0;
    r.top = 0;
    r.right = (int32_t)w;
    r.bottom = (int32_t)h;
#ifdef AGXDOD_PANEL
    if (a->sys_fb && a->sys_fb != a->fb) { /* 072: a buffer of ours stayed on screen (AgxDodSystemDisplayEnable) */
        (void)agx_fb_blit(a->sys_fb + (SIZE_T)PositionY * a->sys_pitch + (SIZE_T)PositionX * 4u, a->sys_pitch, (const uint8_t *)Source, SourceStride, w, h, &r, 1);
        return;
    }
#endif
    (void)agx_fb_blit(a->fb + (SIZE_T)PositionY * a->mode.pitch + (SIZE_T)PositionX * 4u, a->mode.pitch, (const uint8_t *)Source,
                      SourceStride, w, h, &r, 1);
}

/* ---- DDI exits (DISPLAY.md 8, 060) -------------------------------------------------------------------------------------- */

/* Each wrapper runs the DDI above unchanged and leaves one crumb with its status and key arguments, flushed to the crumb file (AGXDOD_EXIT: first 8 calls, first 32 failures;
 * PresentDisplayOnly: first 5 calls, every 300th, first 16 failures). There is no control device in a display-only start, so the flushed file is the only trail. */

static NTSTATUS AgxDodDdiQueryChildStatus(IN_CONST_PVOID MiniportDeviceContext, INOUT_PDXGK_CHILD_STATUS ChildStatus, IN_BOOLEAN NonDestructiveOnly)
{
    NTSTATUS st = AgxDodQueryChildStatus(MiniportDeviceContext, ChildStatus, NonDestructiveOnly);

    AGXDOD_EXIT("dod child status", !NT_SUCCESS(st) && st != STATUS_NOT_SUPPORTED, FALSE, "QueryChildStatus: child %u type %u connected %u -> 0x%08x\n",
                ChildStatus ? (unsigned)ChildStatus->ChildUid : 0xffffffffu, ChildStatus ? (unsigned)ChildStatus->Type : 0u,
                (ChildStatus && ChildStatus->Type == StatusConnection) ? (unsigned)ChildStatus->HotPlug.Connected : 0u, (unsigned)st);
    return st;
}

static NTSTATUS AgxDodDdiQueryDeviceDescriptor(IN_CONST_PVOID MiniportDeviceContext, IN_ULONG ChildUid, INOUT_PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor)
{
    NTSTATUS st = AgxDodQueryDeviceDescriptor(MiniportDeviceContext, ChildUid, DeviceDescriptor);

    AGXDOD_EXIT("dod descriptor", !NT_SUCCESS(st) && st != STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA, FALSE, "QueryDeviceDescriptor: child %u offset %u length %u -> 0x%08x\n", (unsigned)ChildUid,
                DeviceDescriptor ? (unsigned)DeviceDescriptor->DescriptorOffset : 0u, DeviceDescriptor ? (unsigned)DeviceDescriptor->DescriptorLength : 0u, (unsigned)st);
    return st;
}

static NTSTATUS AgxDodDdiIsSupportedVidPn(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_ISSUPPORTEDVIDPN pIsSupportedVidPn)
{
    NTSTATUS st;
    BOOLEAN yes;

    agxdod_seen_reset();
    st = AgxDodIsSupportedVidPn(hAdapter, pIsSupportedVidPn);
    yes = (pIsSupportedVidPn && pIsSupportedVidPn->IsVidPnSupported) ? TRUE : FALSE;
    AGXDOD_EXIT("dod issupported", !NT_SUCCESS(st) || !yes, TRUE, "IsSupportedVidPn: vidpn %llx paths %u -> 0x%08x supported %u (%s)\n",
                pIsSupportedVidPn ? (unsigned long long)(ULONG_PTR)pIsSupportedVidPn->hDesiredVidPn : 0ull, (unsigned)g_dodx.npaths, (unsigned)st, (unsigned)yes,
                g_dodx.why ? g_dodx.why : "-");
    return st;
}

static NTSTATUS AgxDodDdiRecommendFunctionalVidPn(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_RECOMMENDFUNCTIONALVIDPN_CONST pRecommendFunctionalVidPn)
{
    NTSTATUS st = AgxDodRecommendFunctionalVidPn(hAdapter, pRecommendFunctionalVidPn);

    AGXDOD_EXIT("dod recommend vidpn", FALSE, FALSE, "RecommendFunctionalVidPn -> 0x%08x (dxgkrnl builds it through EnumCofunc)\n", (unsigned)st);
    return st;
}

static NTSTATUS AgxDodDdiEnumVidPnCofuncModality(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_ENUMVIDPNCOFUNCMODALITY_CONST pEnumCofuncModality)
{
    NTSTATUS st;

    agxdod_seen_reset();
    st = AgxDodEnumVidPnCofuncModality(hAdapter, pEnumCofuncModality);
    AGXDOD_EXIT("dod cofunc", !NT_SUCCESS(st), TRUE, "EnumCofunc: vidpn %llx pivot %u id %u paths %u -> 0x%08x (%s) offer src 0x%08x tgt 0x%08x\n",
                pEnumCofuncModality ? (unsigned long long)(ULONG_PTR)pEnumCofuncModality->hConstrainingVidPn : 0ull, pEnumCofuncModality ? (unsigned)pEnumCofuncModality->EnumPivotType : 0u,
                pEnumCofuncModality ? (unsigned)pEnumCofuncModality->EnumPivot.VidPnSourceId : 0u, (unsigned)g_dodx.npaths, (unsigned)st, g_dodx.why ? g_dodx.why : "-",
                (unsigned)g_dodx.offer_s, (unsigned)g_dodx.offer_t);
    return st;
}

static NTSTATUS AgxDodDdiSetVidPnSourceVisibility(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SETVIDPNSOURCEVISIBILITY pSetVidPnSourceVisibility)
{
    NTSTATUS st = AgxDodSetVidPnSourceVisibility(hAdapter, pSetVidPnSourceVisibility);

    AGXDOD_EXIT("dod visibility", !NT_SUCCESS(st), FALSE, "SetVidPnSourceVisibility: source %u, source visible %u -> 0x%08x\n",
                pSetVidPnSourceVisibility ? (unsigned)pSetVidPnSourceVisibility->VidPnSourceId : 0xffffffffu,
                pSetVidPnSourceVisibility ? (unsigned)pSetVidPnSourceVisibility->Visible : 0u, (unsigned)st);
    return st;
}

static NTSTATUS AgxDodDdiCommitVidPn(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_COMMITVIDPN_CONST pCommitVidPn)
{
    NTSTATUS st;

    agxdod_seen_reset();
    st = AgxDodCommitVidPn(hAdapter, pCommitVidPn);
    AGXDOD_EXIT("dod commit", !NT_SUCCESS(st), TRUE, "CommitVidPn: vidpn %llx affected source %u paths %u -> 0x%08x (%s)\n",
                pCommitVidPn ? (unsigned long long)(ULONG_PTR)pCommitVidPn->hFunctionalVidPn : 0ull, pCommitVidPn ? (unsigned)pCommitVidPn->AffectedVidPnSourceId : 0xffffffffu,
                (unsigned)g_dodx.npaths, (unsigned)st, g_dodx.why ? g_dodx.why : "-");
    return st;
}

/* After our addition: the monitor's whole source mode set (the EDID's DTD modes, dxgkrnl's own, ours), at most 6 lines, on the first two calls. */
static void agxdod_dump_monitor_modes(const DXGKARG_RECOMMENDMONITORMODES *r)
{
    const DXGK_MONITORSOURCEMODESET_INTERFACE *mif = r->pMonitorSourceModeSetInterface;
    const D3DKMDT_MONITOR_SOURCE_MODE *m = NULL, *next = NULL;
    SIZE_T n = 0;
    NTSTATUS st;
    ULONG i = 0;

    st = mif->pfnGetNumModes(r->hMonitorSourceModeSet, &n);
    agxdod_log("RecommendMonitorModes: target %u, monitor set has %u mode(s) (0x%08x)\n", (unsigned)r->VideoPresentTargetId, (unsigned)n, (unsigned)st);
    if (!NT_SUCCESS(st) || n == 0)
        return;
    st = mif->pfnAcquireFirstModeInfo(r->hMonitorSourceModeSet, &m);
    while (st == STATUS_SUCCESS && m) {
        if (i++ < 6)
            agxdod_log("  mode %u: %ux%u total %ux%u vsync %u/%u pixel %llu origin %u pref %u cb %u\n", (unsigned)m->Id, (unsigned)m->VideoSignalInfo.ActiveSize.cx,
                       (unsigned)m->VideoSignalInfo.ActiveSize.cy, (unsigned)m->VideoSignalInfo.TotalSize.cx, (unsigned)m->VideoSignalInfo.TotalSize.cy,
                       (unsigned)m->VideoSignalInfo.VSyncFreq.Numerator, (unsigned)m->VideoSignalInfo.VSyncFreq.Denominator, (unsigned long long)m->VideoSignalInfo.PixelRate,
                       (unsigned)m->Origin, (unsigned)m->Preference, (unsigned)m->ColorBasis);
        st = mif->pfnAcquireNextModeInfo(r->hMonitorSourceModeSet, m, &next);
        (void)mif->pfnReleaseModeInfo(r->hMonitorSourceModeSet, m);
        m = (st == STATUS_SUCCESS) ? next : NULL;
    }
}

static NTSTATUS AgxDodDdiRecommendMonitorModes(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_RECOMMENDMONITORMODES_CONST pRecommendMonitorModes)
{
    static volatile LONG dumps;
    NTSTATUS st = AgxDodRecommendMonitorModes(hAdapter, pRecommendMonitorModes);

    if (pRecommendMonitorModes && pRecommendMonitorModes->pMonitorSourceModeSetInterface && InterlockedIncrement(&dumps) <= 2)
        agxdod_dump_monitor_modes(pRecommendMonitorModes);
    AGXDOD_EXIT("dod monitor modes", !NT_SUCCESS(st), FALSE, "RecommendMonitorModes: target %u -> 0x%08x\n",
                pRecommendMonitorModes ? (unsigned)pRecommendMonitorModes->VideoPresentTargetId : 0xffffffffu, (unsigned)st);
    return st;
}

static NTSTATUS AgxDodDdiPresentDisplayOnly(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_PRESENT_DISPLAYONLY pPresentDisplayOnly)
{
    static volatile LONG calls, fails;
    const AGXDOD_ADAPTER *a = (const AGXDOD_ADAPTER *)hAdapter;
    const DXGKARG_PRESENT_DISPLAYONLY *p = pPresentDisplayOnly;
    NTSTATUS st = AgxDodPresentDisplayOnly(hAdapter, pPresentDisplayOnly);
    LONG n = InterlockedIncrement(&calls);
    BOOLEAN due = NT_SUCCESS(st) ? (n <= 5 || n % 300 == 0) : (InterlockedIncrement(&fails) <= 16);

    if (due) {
        const RECT *r = (p && p->NumDirtyRects && p->pDirtyRect) ? &p->pDirtyRect[0] : NULL;

        agxdod_log("present %u: %u move(s), %u dirty rect(s), pitch %d, rect %d,%d-%d,%d, %s -> 0x%08x copied %u\n", (unsigned)n, p ? (unsigned)p->NumMoves : 0u,
                   p ? (unsigned)p->NumDirtyRects : 0u, p ? (int)p->Pitch : 0, r ? (int)r->left : 0, r ? (int)r->top : 0, r ? (int)r->right : 0, r ? (int)r->bottom : 0,
                   !a ? "no adapter" : !a->visible ? "hidden" : (p && !p->NumMoves && !p->NumDirtyRects) ? "empty" : "shown", (unsigned)st, a ? (unsigned)a->presents : 0u);
        /* 068 (owner, 062 fullscreen video froze): no synchronous crumb-file flush on the present path except the first 5 presents and failures; the every-300th line stays in the ring only */
        if (n <= 5 || !NT_SUCCESS(st))
            agxdod_flush(n == 1 ? "dod first present" : "dod present");
    }
    return st;
}

/* ---- entry -------------------------------------------------------------------------------------------------------------- */

DRIVER_INITIALIZE DriverEntry;

/* Exactly the 28 DDIs of RW K3; no ControlInterrupt and no GetScanLine (no VSync), no ExchangePreStartInfo (not in
 * KMDDOD_INITIALIZATION_DATA, G-1 section 3). */
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    KMDDOD_INITIALIZATION_DATA init;

    if (!DriverObject || !RegistryPath)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&init, sizeof(init));
    init.Version = AGXDOD_DDI_VERSION;

    init.DxgkDdiAddDevice = AgxDodAddDevice;
    init.DxgkDdiStartDevice = AgxDodStartDevice;
    init.DxgkDdiStopDevice = AgxDodStopDevice;
    init.DxgkDdiResetDevice = AgxDodResetDevice;
    init.DxgkDdiRemoveDevice = AgxDodRemoveDevice;
    init.DxgkDdiDispatchIoRequest = AgxDodDispatchIoRequest;
    init.DxgkDdiInterruptRoutine = AgxDodInterruptRoutine;
    init.DxgkDdiDpcRoutine = AgxDodDpcRoutine;
    init.DxgkDdiQueryChildRelations = AgxDodQueryChildRelations;
    init.DxgkDdiQueryChildStatus = AgxDodDdiQueryChildStatus;
    init.DxgkDdiQueryDeviceDescriptor = AgxDodDdiQueryDeviceDescriptor;
    init.DxgkDdiSetPowerState = AgxDodSetPowerState;
    init.DxgkDdiUnload = AgxDodUnload;
    init.DxgkDdiQueryAdapterInfo = AgxDodQueryAdapterInfo;
    init.DxgkDdiSetPointerPosition = AgxDodSetPointerPosition;
    init.DxgkDdiSetPointerShape = AgxDodSetPointerShape;
    init.DxgkDdiIsSupportedVidPn = AgxDodDdiIsSupportedVidPn;
    init.DxgkDdiRecommendFunctionalVidPn = AgxDodDdiRecommendFunctionalVidPn;
    init.DxgkDdiEnumVidPnCofuncModality = AgxDodDdiEnumVidPnCofuncModality;
    init.DxgkDdiSetVidPnSourceVisibility = AgxDodDdiSetVidPnSourceVisibility;
    init.DxgkDdiCommitVidPn = AgxDodDdiCommitVidPn;
    init.DxgkDdiUpdateActiveVidPnPresentPath = AgxDodUpdateActiveVidPnPresentPath;
    init.DxgkDdiRecommendMonitorModes = AgxDodDdiRecommendMonitorModes;
    init.DxgkDdiQueryVidPnHWCapability = AgxDodQueryVidPnHWCapability;
    init.DxgkDdiPresentDisplayOnly = AgxDodDdiPresentDisplayOnly;
    init.DxgkDdiStopDeviceAndReleasePostDisplayOwnership = AgxDodStopDeviceAndReleasePostDisplayOwnership;
    init.DxgkDdiSystemDisplayEnable = AgxDodSystemDisplayEnable;
    init.DxgkDdiSystemDisplayWrite = AgxDodSystemDisplayWrite;
#ifdef AGXDOD_PANEL
    /* DISPLAY.md 10 (068): DisplayMode 2 only, a VSync-capable display-only adapter (the timer's DXGK_INTERRUPT_DISPLAYONLY_VSYNC and its scan line). DisplayMode 1 keeps the 062 table.
     * The same predicate makes the target mode specified (agxdod_target_refresh, 071): dxgkrnl refuses an unspecified target VSync once ControlInterrupt is registered. */
    if (g_dodcfg.mode == 2u) {
        init.DxgkDdiControlInterrupt = AgxDodControlInterrupt;
        init.DxgkDdiGetScanLine = AgxDodGetScanLine;
    }
    agxdod_log("DriverEntry: DisplayMode %u, DisplayAsyncPresent %u, DisplayHz %u: %s\n", g_dodcfg.mode, g_dodcfg.async, g_dodcfg.hz,
               g_dodcfg.mode == 2u ? "ControlInterrupt + GetScanLine registered, target modes carry the refresh (2B, 071)" : "the 062 table");
#endif

    return DxgkInitializeDisplayOnlyDriver(DriverObject, RegistryPath, &init);
}
