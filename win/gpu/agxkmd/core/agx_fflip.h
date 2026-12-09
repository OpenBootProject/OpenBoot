// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md 12 (084): display stage 2B on the full WDDM display path (DisplayMode 3), the pure part. DWM composes on our GPU (StartMode 1); dxgkrnl flips its primaries with
 * DxgkDdiSetVidPnSourceAddress; each flipped primary that the display coprocessor can scan as it is (linear BGRA8 / BGRX8, the whole panel, a 64-byte-aligned pitch, a 16 KiB
 * aligned physical range: every allocation of segment 1 is one contiguous block) is mapped once into one of the flip service's slots and shown by an EL2 SHOW, with no CPU copy.
 * Anything else (a compressed target, RGBA, another size, a refusal of the service) is a "boot" flip: the panel goes back to the boot framebuffer and the 2A copy thread draws
 * the frame there, exactly as DisplayMode 1 does.
 *
 * The machine keeps the 077-079 rules of the display-only path: one flip in flight (a SHOW leaves only when the flip before it is displayed: EL2's latch gate, the DCP's
 * "gone" with CAP_GONE), and every displayed address reported in order: a flip is reported to dxgkrnl (DXGK_INTERRUPT_CRTC_VSYNC.PhysicalAddress) at the first vsync tick after
 * it was seen displayed, and the next SHOW leaves only after that report, so dxgkrnl never gets a primary back while the panel may still scan it.
 * The frame's fence: a flip is posted only once every render submission queued before its SetVidPnSourceAddress has completed (a guard on top of dxgkrnl's own order).
 *
 * No OS call, no global: the glue (wddm/agx_wdisp.c) passes the flip service call and the cache hook in agx_fflip_ops; tests/agxkmd_host/test_fflip.c drives it with a fake
 * EL2 (a DCP that latches at its own vblank) and a fake dxgkrnl flip queue. */
#ifndef AGX_FFLIP_H
#define AGX_FFLIP_H

#include "agx.h"
#include "agx_dflip.h"
#include "agx_m2.h"

#define AGX_FFLIP_SLOTS 8u           /* the flip service's slots; all of them serve primaries on this path */
#define AGX_FFLIP_FENCE_MAX_US 100000u /* a flip whose fence has not come in this long is posted anyway (counted fence_late) */
#define AGX_FFLIP_MAP_BUSY_MAX_US 2000000u /* W3: a MAP answered BUSY (EL2 writes the leaves in its tick) is asked again; this long without an end it counts as refused (a failure bound, not a delay) */
#define AGX_FFLIP_BOOT_TRIES 20u     /* after the end of 2B: SHOW boot framebuffer retries while the panel is not confirmed there */

struct agx_fflip_ops {
    void *ctx;
    int64_t (*call)(void *ctx, uint32_t op, const uint64_t a[5], uint64_t r[6]); /* the flip service (agx_wflip_call) */
    /* before a SHOW of a primary of ours: why 1 = its first MAP (the whole range), 2 = every SHOW (DisplayFullClean 1). The glue settles the deferred invalidates and cleans. */
    void (*before_show)(void *ctx, uint64_t pa, uint64_t bytes, uint32_t why);
};

/* one flip as SetVidPnSourceAddress gave it, resolved by the glue on its thread (the allocation is alive: its flip is pending) */
struct agx_fflip_frame {
    void *h;                 /* hAllocation (the glue's AGX_ALLOC) */
    uint32_t seg;
    int64_t addr;            /* PrimaryAddress: what CRTC_VSYNC reports back */
    _Bool desc_ok;
    struct agx_m2_alloc desc;
    uint64_t bytes;          /* the allocation's size */
    _Bool pa_ok;
    uint64_t pa;             /* segment 1's PA of addr */
    uint64_t fence;          /* render submissions queued when it was latched */
    uint64_t pid;            /* MPO3.md: the PresentId of plane 0 (SetVidPnSourceAddressWithMultiPlaneOverlay3), 0 for SetVidPnSourceAddress: what CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2 reports back */
};

/* Can the DCP scan this primary as it is? AGX_OK with *map_bytes (the bytes to map: stride x h rounded to 16 KiB), else AGX_EINVAL with *why. */
agx_status agx_fflip_eligible(const struct agx_fflip_frame *f, uint32_t w, uint32_t h, uint64_t *map_bytes, const char **why);

struct agx_fflip_slot {
    _Bool used;
    uint64_t pa, bytes, lru;
};

enum agx_fflip_route { AGX_FFLIP_ROUTE_NONE = 0, AGX_FFLIP_ROUTE_SLOT = 1, AGX_FFLIP_ROUTE_BOOT = 2 };

struct agx_fflip {
    struct agx_fflip_ops ops;
    uint32_t disp;           /* W3: 0 = the internal panel (v1), 1..4 = an external display: x1 = op | disp << 16 in every call */
    uint32_t w, h, hz, caps;
    _Bool live;              /* 2B is on for this start */
    _Bool el2_latch, gone;   /* EL2 gates the swap itself (CAP_LATCH: seq_done = displayed); with gone the DCP's queue decides */
    uint32_t gate_us;        /* the gate in effect (EL2's answer, or the KMD-side gate on an image without CAP_LATCH) */
    _Bool fence_on, clean_each;
    struct agx_fflip_slot slot[AGX_FFLIP_SLOTS];
    uint32_t nslots;
    uint64_t lru_clock;
    /* the pending flip (latched, not posted) */
    _Bool pend;
    struct agx_fflip_frame pf;
    uint8_t pf_route;
    uint64_t pf_map;         /* its map bytes (ROUTE_SLOT) */
    uint64_t pend_us;
    /* the flip in flight */
    _Bool infl, infl_done;
    uint32_t infl_seq;
    uint8_t infl_slot;       /* slot or AGX_DFLIP_SLOT_BOOT */
    struct agx_fflip_frame inf;
    uint64_t t_show_us, t_seen_us;
    /* what dxgkrnl was / will be told */
    _Bool shown_valid, unreported;
    int64_t shown_addr;
    uint64_t shown_pid;      /* MPO3.md: the PresentId of the frame of shown_addr */
    struct agx_fflip_frame shown_frame; /* the frame of shown_addr (a 2A copy of it when 2B ends with a primary on the panel) */
    uint64_t t_boot_us;      /* the last boot retry */
    uint8_t shown_slot;      /* the slot of the shown primary (AGX_DFLIP_SLOT_BOOT for a 2A frame or before the first flip) */
    uint8_t panel;           /* EL2's STATUS shown (the slot the panel scans) */
    uint32_t seq_done, ev;
    uint32_t boot_tries;
    _Bool boot_ok;           /* the panel is confirmed on the boot framebuffer after 2B ended */
    /* the end of 2B */
    const char *off_why;
    int64_t off_x0;
    uint32_t off_err;
    /* counters */
    /* W3: a MAP answered BUSY (display >= 1: a tick job at EL2) is asked again with the same arguments; nothing else is sent meanwhile except STATUS */
    _Bool map_wait;
    uint8_t mw_slot;
    uint64_t mw_pa, mw_bytes, mw_us;
    uint64_t n_map_busy, n_map_timeout;
    uint8_t hs_pending; /* show_home asked, not yet accepted by EL2 */
    uint64_t hs_t0, n_hs_fail;
    uint64_t n_frames, n_flips, n_done, n_boot, n_copy, n_maps, n_unmaps, n_evict, n_map_refused, n_coalesced, n_busy, n_fence_wait, n_fence_late, n_status;
    /* DISPLAY.md 19 (132): the scan-out guard. The panel leaves every primary of ours (SHOW of the boot framebuffer) when dxgkrnl unsets the source (a NULL flip) or when the
     * memory a slot scans is moved, evicted, destroyed or given to another allocation. Slots over that memory are stale: never reused, unmapped once off the panel. */
    _Bool leave;             /* the panel must reach the boot framebuffer before any other SHOW */
    const char *leave_why;
    uint64_t leave_us;
    _Bool null_report;       /* a NULL flip: report null_addr once the panel left */
    int64_t null_addr;
    uint64_t null_pid;
    _Bool stale[AGX_FFLIP_SLOTS];
    uint64_t n_null, n_leave, n_left, n_stale_unmaps, leave_max_us;
    struct agx_dflip_lat lat;  /* SHOW to seen displayed */
    struct agx_dflip_lat rep;  /* SetVidPnSourceAddress (taken) to reported */
};

/* PROBE (version 1, CAP_SHOW, the panel w x h), the refresh (reg_hz 60 / 120 overrides, else the probe's, else 60), IRQ off (the ticks poll), then the gate:
 * gone (CAP_GONE) when gone_reg, else EL2's latch one period from the commit (CAP_LATCH), else the KMD waits one period after done. AGX_OK = 2B live; else *why and 2A only. */
agx_status agx_fflip_init(struct agx_fflip *m, const struct agx_fflip_ops *ops, uint32_t w, uint32_t h, uint32_t reg_hz, _Bool gone_reg, _Bool fence_on, _Bool clean_each,
                          const char **why);
/* W3: the same for external display disp (1..4; 0 = agx_fflip_init). PROBE(disp) must show LINKED, the mode SET to w x h, FLIP and HOME (the home surface MAPped as slot 7 before any
 * SHOW): else AGX_EINVAL with *why. Slots 0..6 serve primaries; the boot route is the home slot (SHOW 0xff = EL2's home), where the copy thread draws. IRQ is not called (INVALID on a
 * dcpext), GATE is the latch gate at the mode's refresh (no GONE on a dcpext). ops->call receives x1 already encoded (op | disp << 16); the glue puts it in x1 as it is. */
agx_status agx_fflip_init_disp(struct agx_fflip *m, const struct agx_fflip_ops *ops, uint32_t disp, uint32_t w, uint32_t h, uint32_t reg_hz, _Bool gone_reg, _Bool fence_on,
                               _Bool clean_each, const char **why);
/* a newly latched flip (the newest wins: a pending one it replaces is counted coalesced). Returns its route. */
enum agx_fflip_route agx_fflip_frame_in(struct agx_fflip *m, const struct agx_fflip_frame *f, uint64_t now_us);

struct agx_fflip_out {
    _Bool copy;              /* a boot flip was posted or became current: the glue hands *copy_frame to the 2A copy thread */
    struct agx_fflip_frame copy_frame;
    _Bool report_valid;      /* the address to report at this vsync (shown_valid) */
    int64_t report_addr;
    uint64_t report_pid;     /* MPO3.md: the PresentId of that frame */
    _Bool repoll;            /* something waits on time (the fence, a BUSY, a KMD gate, the 2A boot retries): wake again in about 1 ms */
    _Bool went_off;          /* 2B ended in this call: off_why / off_x0 / off_err say why */
    _Bool mapped;            /* a MAP ran (log line) */
    uint8_t map_slot;
    int64_t map_x0;
};
/* One wake of the flip thread (PASSIVE: MAP may run): STATUS while something is in flight, completion, the stall watchdog, the post of the pending flip, the boot retries. */
void agx_fflip_run(struct agx_fflip *m, uint64_t now_us, uint64_t fence_done, struct agx_fflip_out *o);
/* At every vsync tick, after agx_fflip_run: the shown flip counts as reported (dxgkrnl was told, or vsync interrupts are off); the next SHOW may leave. */
void agx_fflip_reported(struct agx_fflip *m, uint64_t now_us);
/* Visibility off, release, stop, bugcheck: ask for the boot framebuffer now (a SHOW 0xff if nothing is in flight, else at the next run). Returns the x0 of a SHOW made. */
int64_t agx_fflip_to_boot(struct agx_fflip *m, uint64_t now_us);
/* An external display after its start: one SHOW of the home (boot) slot even though the start assumes the panel scans it. EL2 sets the mode but does not swap, so a display that never
 * gets a primary through the slot route (DisplayExtCopy 1: every frame is copied into the home buffer) would otherwise never show it. The SHOW is retried at every tick while EL2 answers BUSY or NO_SESSION (its flip core opens at the tick after the home map) and given up after 5 s (n_hs_fail). Nothing when 2B is off. */
int64_t agx_fflip_show_home(struct agx_fflip *m, uint64_t now_us);
/* Stop: UNMAP every slot (the panel must be on the boot framebuffer: call agx_fflip_to_boot and wait first). Returns the slots that stay mapped (UNMAP refused): their memory
 * must not be freed. */
uint32_t agx_fflip_unmap_all(struct agx_fflip *m);
/* DISPLAY.md 19 (132), the scan-out guard (pure; the glue calls it on the flip thread only).
 * What the panel scans or is about to scan: up to 4 entries {h, pa, bytes} (the panel's slot with the shown allocation, the flip in flight, the pending slot flip). */
#define AGX_FFLIP_WIN 4u
struct agx_fflip_win {
    uint32_t n;
    const void *h[AGX_FFLIP_WIN];
    uint64_t pa[AGX_FFLIP_WIN], bytes[AGX_FFLIP_WIN];
    /* 140c: every allocation handle the machine still holds (the shown frame, the flip in flight, the pending flip), scanned or not: a DestroyAllocation of one goes to the flip
     * thread (agx_fflip_forget) before its memory is freed */
    uint32_t nk;
    const void *known[3];
};
void agx_fflip_window(const struct agx_fflip *m, struct agx_fflip_win *w);
/* kind AGX_FFLIP_GONE: allocation h (when non-NULL) or the range [pa, pa + bytes) is leaving its memory (moved, evicted, destroyed): a hit when an entry has h or overlaps the range.
 * kind AGX_FFLIP_REUSE: the range is being given to (mapped for, written as) allocation h: a hit when it overlaps an entry of ANOTHER allocation. */
enum { AGX_FFLIP_GONE = 0, AGX_FFLIP_REUSE = 1 };
_Bool agx_fflip_win_hit(const struct agx_fflip_win *w, int kind, const void *h, uint64_t pa, uint64_t bytes);
/* the panel leaves the primaries of ours: a pending slot flip that touches the memory becomes a boot flip, the slots over it go stale, the shown frame can no longer be shown again;
 * agx_fflip_run then SHOWs the boot framebuffer as soon as nothing is in flight and posts nothing else before it is displayed. */
void agx_fflip_leave(struct agx_fflip *m, const void *h, uint64_t pa, uint64_t bytes, const char *why, uint64_t now_us);
/* SetVidPnSourceAddress with hAllocation NULL: the pending flip is dropped, the panel leaves (the shown slot goes stale), and addr is the address reported once it left */
void agx_fflip_null(struct agx_fflip *m, int64_t addr, uint64_t now_us);
/* MPO3.md: the same, from a disabled plane 0 of SetVidPnSourceAddressWithMultiPlaneOverlay3: pid is the PresentId reported with addr once the panel left */
void agx_fflip_null_pid(struct agx_fflip *m, int64_t addr, uint64_t pid, uint64_t now_us);
/* 140c: h is in w->known */
_Bool agx_fflip_win_knows(const struct agx_fflip_win *w, const void *h);
/* 140c: allocation h is destroyed (DestroyAllocation, after agx_fflip_leave when it was scanned): the machine keeps no reference to it. The shown frame can never be shown again
 * (Visibility 1 re-shows nothing), the frame in flight keeps only its address (the report dxgkrnl waits for), a pending flip of h becomes a boot flip without a description
 * (the panel goes to the boot framebuffer, the 2A copy draws nothing from the freed memory, the address is still reported). NULL: nothing. */
void agx_fflip_forget(struct agx_fflip *m, const void *h);
/* no leave is pending (the panel is on the boot framebuffer, or 2B is off and nothing more can be done) */
_Bool agx_fflip_left(const struct agx_fflip *m);

/* STATUS once (the glue's bugcheck and stop waits): the panel and seq_done are updated; returns x0 */
int64_t agx_fflip_poll(struct agx_fflip *m);

#endif
