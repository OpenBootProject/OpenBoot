// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md 7 and 10 (068): display stage 2B, the pure part. agxkmd never talks to the display coprocessor: the OpenBoot monitor (EL2) owns that session and offers one
 * SMCCC vendor-hyp function, the flip service (openboot/src/dcp_flip.h, EL2_HVC_FID_DCP_FLIP). This file holds its ABI as the guest sees it, the argument encoding, the
 * reply decode, the two-buffer present plan of the display-only path and the self-test patterns. No OS call, no global, host-tested (tests/agxkmd_host/test_dflip.c).
 *
 * The service in one line per op (x1 = op, x2.. = arguments; x0 = 0 or a negative code; results in x1..x6):
 *   0 PROBE  -> caps, slots, INTID, width | height << 32, boot-framebuffer stride, version | refresh Hz << 16
 *   1 MAP    slot, PA, bytes (16 KiB aligned guest RAM, at most 32 MiB) -> the slot's IOVA
 *   2 UNMAP  slot (refused while the slot is on screen or in the flip in flight)
 *   3 SHOW   slot or 0xff (the boot framebuffer), width | height << 16 | format << 32, stride, 0, 0 (v1: the whole panel, linear BGRA8) -> sequence number
 *   4 STATUS bits to clear -> submitted seq, finished seq, state | error << 8, finish time (us, EL2 clock), slot on screen, events before the clear
 *   5 IRQ    1 = pulse the flip SPI (148) at every new event
 * Every image without the service answers NOT_SUPPORTED (-1), so the probe is safe on any monitor. */
#ifndef AGX_DFLIP_H
#define AGX_DFLIP_H

#include "agx.h"
#include "agx_fb.h"

#define AGX_DFLIP_FID 0xC6000007u /* EL2_HVC_FID_DCP_FLIP (openboot/src/el2_guest_cfg.h; ABI-NUMBERS.md hvc row) */
#define AGX_DFLIP_VERSION 1u
#define AGX_DFLIP_INTID 148u     /* the vGIC SPI of the flip events (edge, GPU0 _CRS last line, OB_DCP_FLIP FDs) */
#define AGX_DFLIP_SLOT_BOOT 0xffu /* the boot framebuffer (GOP), where the copy path draws */
#define AGX_DFLIP_FMT_BGRA 2u    /* B, G, R, A in memory: D3DDDIFMT_A8R8G8B8 / X8R8G8B8 */
#define AGX_DFLIP_PAGE 0x4000ull
#define AGX_DFLIP_MAX_BYTES (2048ull * AGX_DFLIP_PAGE) /* one leaf table per slot and DART */

enum {
    AGX_DFLIP_OP_PROBE = 0,
    AGX_DFLIP_OP_MAP = 1,
    AGX_DFLIP_OP_UNMAP = 2,
    AGX_DFLIP_OP_SHOW = 3,
    AGX_DFLIP_OP_STATUS = 4,
    AGX_DFLIP_OP_IRQ = 5,
    AGX_DFLIP_OP_GATE = 6, /* 077: x2 = the latch gate in us (0 off, ~0 the image's default) -> x1 the gate in effect; older images: INVALID. 079: x3 bit 0 = counted from the submit */
    AGX_DFLIP_OP_TIMES = 7, /* 079: -> x1 CNTPCT, x2 CNTVOFF, x3 the DCP's stamp of the last commit, x4 its take (CNTPCT), x5 its submit (CNTPCT), x6 CNTFRQ | committed seq << 32 */
};

#define AGX_DFLIP_E_NOT_SUPPORTED (-1)
#define AGX_DFLIP_E_INVALID (-2)
#define AGX_DFLIP_E_DENIED (-3)
#define AGX_DFLIP_E_BUSY (-4)
#define AGX_DFLIP_E_NO_SESSION (-5)
#define AGX_DFLIP_E_DART (-6)

#define AGX_DFLIP_CAP_SHOW 0x1u
#define AGX_DFLIP_CAP_VSYNC 0x2u
#define AGX_DFLIP_CAP_COMPRESSED 0x4u
#define AGX_DFLIP_CAP_IRQ 0x8u
#define AGX_DFLIP_CAP_GATE_SUB 0x80u /* 079: op 6 x3 bit 0 (the gate counts from the submit) */
#define AGX_DFLIP_CAP_TIMES 0x100u   /* 079: op 7 */
#define AGX_DFLIP_CAP_GONE 0x200u    /* 079: op 6 x3 bit 1 (EL2 finishes a swap when the DCP's op 0x13 poll says gone) */
#define AGX_DFLIP_CAP_LATCH 0x40u /* 077: EL2's latch gate is on: STATUS seq_done is the displayed seq (the swap the panel latched), x5 bits 32..63 the committed one */

#define AGX_DFLIP_EV_DONE 0x1u  /* the last flip was committed: its slot is on screen */
#define AGX_DFLIP_EV_FAIL 0x2u  /* the last flip was refused: the boot framebuffer is on screen */
#define AGX_DFLIP_EV_DEAD 0x4u  /* the service stopped for this boot */
#define AGX_DFLIP_EV_VSYNC 0x8u /* reserved for a real vsync source */
#define AGX_DFLIP_EV_ALL 0xfu

#define AGX_DFLIP_ST_IDLE 0u
#define AGX_DFLIP_ST_BUSY 1u
#define AGX_DFLIP_ST_DEAD 2u

/* the name of an x0 code, "ok" for 0 */
const char *agx_dflip_err_name(int64_t x0);

/* PROBE's answer, checked against the boot mode. */
struct agx_dflip_probe {
    uint32_t caps, slots, intid, w, h, stride, version, hz; /* hz: 0 = EL2 did not change the boot mode */
};
/* AGX_OK when x0 is 0, the version is 1, CAP_SHOW is set, the panel is w x h and there are at least 2 slots; else AGX_EINVAL with *why set. *p is filled either way. */
agx_status agx_dflip_probe_parse(int64_t x0, const uint64_t r[6], uint32_t w, uint32_t h, struct agx_dflip_probe *p, const char **why);
/* The refresh to report: the registry override when it is 60 or 120, else the probe's when it is 60 or 120, else 60. */
uint32_t agx_dflip_refresh(const struct agx_dflip_probe *p, uint32_t reg_hz);

/* x2..x6 of SHOW for a whole-panel linear BGRA8 surface */
void agx_dflip_show_args(uint8_t slot, uint32_t w, uint32_t h, uint32_t stride, uint64_t a[5]);
/* x2..x4 of MAP */
void agx_dflip_map_args(uint8_t slot, uint64_t pa, uint64_t bytes, uint64_t a[5]);
/* The mapped size of a w x h surface of this stride: stride x h rounded up to 16 KiB; 0 when the stride is not 64-aligned, is below w x 4 or the size is above 32 MiB. */
uint64_t agx_dflip_surface_bytes(uint32_t w, uint32_t h, uint32_t stride);
/* align(w x 4, 64) */
uint32_t agx_dflip_stride(uint32_t w);

struct agx_dflip_status {
    uint32_t seq_sub, seq_done, state, err;
    uint64_t t_done_us;
    uint32_t shown, events;
    uint32_t committed; /* 077: x5 bits 32..63, the last swap the DCP replied to (0 on older images) */
};
void agx_dflip_status_decode(const uint64_t r[6], struct agx_dflip_status *s);

/* ---- the display-only path's flip buffers (075, DISPLAY.md 10.14) ------------------------------------------------------------------------------------------------------------------
 * dxgkrnl hands PresentDisplayOnly the whole source surface (DWM's WARP-rendered primary) plus the rectangles that changed since the previous present (the moves' destinations and
 * the dirty rectangles; a move destination is copied from the source, which already holds the moved pixels, so moves need no order of their own). The panel scans one of our
 * buffers (the front); a frame is copied into another one and a flip makes it the front.
 *
 * Two rules keep the panel from showing old pixels:
 *  - damage per buffer: every buffer keeps the rectangles that changed since it was last written (every later frame's rectangles), so a buffer two or more frames old gets all
 *    of them, not only the current frame's. A buffer never written, or a list too long to keep, is copied whole.
 *  - the scan hold: the flip service reports a flip done at the DCP's reply to the swap's last command (0.4-1 ms after SHOW, at any phase of the refresh: 073 on hardware), but the panel scans
 *    the old front until the next vblank, up to one refresh period later. A buffer replaced by a flip is written only hold_us after that flip was seen done
 *    (agx_dflip_hold_us). 074 wrote the old front at once: the copy of frame N+1 showed inside frame N-1, then the vblank brought frame N, so the picture jumped back.
 * With three buffers the hold costs nothing at the refresh rate: the next frame goes into the buffer that left the screen a period earlier. */
#define AGX_DFLIP_RECTS 64u  /* rectangles of one present kept as a list (more: everything changed) */
#define AGX_DFLIP_NBUF_MAX 4u
#define AGX_DFLIP_DMG 64u    /* damage rectangles kept per buffer */
#define AGX_DFLIP_NONE 0xfeu /* no slot */
struct agx_dflip_ring {
    uint8_t nbuf;                         /* 2..AGX_DFLIP_NBUF_MAX buffers, slots 0..nbuf-1 */
    uint8_t front;                        /* the slot on screen after the last flip seen done (AGX_DFLIP_SLOT_BOOT at the start) */
    uint8_t inflight;                     /* the slot of the flip posted and not yet done, or AGX_DFLIP_NONE */
    uint8_t pending;                      /* a slot holding the newest frame, not flipped yet, or AGX_DFLIP_NONE */
    uint64_t free_us[AGX_DFLIP_NBUF_MAX]; /* the slot may be written from this time on (us, the caller's clock) */
    _Bool stale[AGX_DFLIP_NBUF_MAX];      /* copy the slot whole */
    uint32_t nd[AGX_DFLIP_NBUF_MAX];
    struct agx_fb_rect dmg[AGX_DFLIP_NBUF_MAX][AGX_DFLIP_DMG];
    struct agx_fb_rect ptr[AGX_DFLIP_NBUF_MAX]; /* 078: the pointer rectangle drawn into the slot at its last write (empty = none; agx_dcur_build) */
};
/* nbuf is clamped to 2..AGX_DFLIP_NBUF_MAX; every slot stale and free now */
void agx_dflip_ring_init(struct agx_dflip_ring *r, uint32_t nbuf);
/* every slot is copied whole next (the boot framebuffer was shown, a hidden source, a failed copy); the pending frame is dropped */
void agx_dflip_ring_invalidate(struct agx_dflip_ring *r);
/* the slot the next frame goes into: the pending one if any, else the slot that is neither the front nor in flight and is free first; AGX_DFLIP_NONE when there is none
 * (two buffers with a flip in flight) */
uint8_t agx_dflip_ring_pick(const struct agx_dflip_ring *r);
/* the rectangles to copy into slot for a frame whose changed rectangles are cur[0..n): the slot's damage plus cur, in out[0..cap); *all (and 0) when the slot is copied whole */
uint32_t agx_dflip_ring_plan(const struct agx_dflip_ring *r, uint8_t slot, const struct agx_fb_rect *cur, uint32_t n, _Bool cur_all, struct agx_fb_rect *out, uint32_t cap,
                             _Bool *all);
/* the frame (its own rectangles cur / n / cur_all, not what the plan copied) is in slot: its damage is cleared, every other slot gains cur, slot becomes pending
 * (unless it is the slot of the flip in flight: a late frame with two buffers shows at that flip) */
void agx_dflip_ring_written(struct agx_dflip_ring *r, uint8_t slot, const struct agx_fb_rect *cur, uint32_t n, _Bool cur_all);
/* 078 (DISPLAY.md 10.17): the shadow changed at cur (a present's rectangles): every slot gains them, the pending one included (cur_all, or a list too long: every slot stale) */
void agx_dflip_ring_damage(struct agx_dflip_ring *r, const struct agx_fb_rect *cur, uint32_t n, _Bool cur_all);
/* a flip to slot (or AGX_DFLIP_SLOT_BOOT) was posted */
void agx_dflip_ring_posted(struct agx_dflip_ring *r, uint8_t slot);
/* the flip in flight was seen done at t_us: its slot is the front, and the old front may be written from t_us + hold_us */
void agx_dflip_ring_done(struct agx_dflip_ring *r, uint64_t t_us, uint32_t hold_us);
/* the scan hold: periods refresh periods at hz (0 = 60) plus 500 us */
uint32_t agx_dflip_hold_us(uint32_t hz, uint32_t periods);

/* ---- one swap at the display at a time (077, DISPLAY.md 10.16) --------------------------------------------------------------------------------------------------------------------
 * The DCP's reply to a swap means "accepted", not "on the panel": it queues the swap and latches it at a later vblank. 076 posted the next flip as soon as the reply came (a DWM
 * frame and a pointer frame could both leave in one refresh), so the DCP's queue grew, the ring rewrote buffers the queue still named, and the panel showed older frames after
 * newer ones and kept playing them after the input stopped. The rule now: a flip is in flight until it is displayed, and the next one leaves only then. Everything that
 * comes meanwhile goes into the one pending buffer (the newest DWM frame with the newest pointer drawn in): superseded frames are dropped, never queued.
 * The gate: a flip counts as displayed gate_us after its commit (one period by default: the DCP latches a commit at the next vblank). EL2 images with AGX_DFLIP_CAP_LATCH
 * apply it themselves (seq_done moves only then); on older images the KMD waits it out after seeing the flip done. */
#define AGX_DFLIP_HOLD_AUTO 4u   /* DisplayFlipHold default: 0 periods behind EL2's latch gate (done = displayed), 1 period otherwise */
/* the gate for DisplayFlipGate percent (0..300) of one period at hz (0 = 60); 0 = no gate */
uint32_t agx_dflip_gate_us(uint32_t hz, uint32_t pct);
/* the hold periods to use: DisplayFlipHold 0..3 as set, AGX_DFLIP_HOLD_AUTO = 0 when EL2 latches (done is already the displayed time), else 1 */
uint32_t agx_dflip_hold_periods(uint32_t reg, _Bool el2_latch, uint32_t gate_us);
/* the KMD-side gate (images without AGX_DFLIP_CAP_LATCH): us still to wait before the next SHOW, done_us = when the last flip was seen done (0 = none yet) */
uint64_t agx_dflip_gate_left(uint64_t now_us, uint64_t done_us, uint32_t gate_us);

/* ---- the present never waits for the display (083, DISPLAY.md 10.20) ----------------------------------------------------------------------------------------------------------
 * 079 completed a present only after its frame was in a flip buffer: the worker waited out the scan hold of the buffer it picked, and the same thread then sat in the post's
 * tick and flip waits while the next present queued behind it. A completion later than one refresh period after the DDI call makes dxgkrnl's BLTQUEUE release DWM's next
 * present one VSYNC later: the 120/60 bimodal cadence. Now a present completes when its rectangles are in the shadow (or, whole, in a free flip buffer); a flip buffer is
 * built from the shadow only when one is writable NOW (never a sleep), else when its hold ends; the post is a non-blocking step at the tick. */
/* the slot the next build may write at now_us: ring_pick's choice when it is the pending slot or its hold is over; AGX_DFLIP_NONE otherwise, with *free_at_us = when it frees
 * (UINT64_MAX: no slot at all, two buffers with a flip in flight) */
uint8_t agx_dflip_ring_pick_now(const struct agx_dflip_ring *r, uint64_t now_us, uint64_t *free_at_us);
enum agx_dflip_post {
    AGX_DFLIP_POST_IDLE, /* nothing pending */
    AGX_DFLIP_POST_TICK, /* the latch: wait for the next tick after the frame became pending */
    AGX_DFLIP_POST_FLIP, /* the flip before is not displayed yet: wait for it (one flip at the display) */
    AGX_DFLIP_POST_NOW,
};
/* the post step's verdict. pend_tick = the tick count when the pending frame was created (a frame coalesced into it does not move it) */
enum agx_dflip_post agx_dflip_post_rule(_Bool pending, _Bool latch, uint32_t tick_n, uint32_t pend_tick, _Bool in_flight);
/* the scan hold of the grid cadence (DisplayFlipHold auto), from "done": with EL2's gone gate 500 us (gone = the DCP's swap-complete ran, the swap is on the panel and the
 * buffer before it is no longer scanned); with the timer gate from the submit (period - margin), the latch may still come up to one period plus the DCP's reply after the
 * submit: margin + 1500 us (reply <= 1 ms, plus 500 us), at most one period + 500 us */
uint32_t agx_dflip_hold_grid_us(uint32_t hz, _Bool gone, uint32_t margin_us);

/* ---- the flip in flight (072, DISPLAY.md 10.11) ------------------------------------------------------------------------------------------------------------------------------
 * The present completes when its frame is in a buffer of ours, never later than the frame budget plus one copy: dxgkrnl's DOD present waits (BLTQUEUE::PresentDisplayOnly) on
 * the progress notification and calls a missing one a TDR. Nothing waits for the flip SPI alone: the worker polls STATUS between waits, the refresh tick polls while a flip is in
 * flight, and a flip in flight for AGX_DFLIP_STALL_US ends 2B (2A copies, logged). */
#define AGX_DFLIP_STALL_US 500000u
enum agx_dflip_wait {
    AGX_DFLIP_WAIT_READY, /* the flip posted last finished: the back buffer may be written and flipped */
    AGX_DFLIP_WAIT_MORE,  /* in flight, inside the budget: wait (SPI, refresh tick, the next poll) */
    AGX_DFLIP_WAIT_LATE,  /* in flight, the budget spent: the frame stays pending (075), the present completes, its flip follows the one in flight */
    AGX_DFLIP_WAIT_STALL, /* in flight for AGX_DFLIP_STALL_US: 2B off */
    AGX_DFLIP_WAIT_FAIL,  /* finished as refused (EV_FAIL): the boot framebuffer is on screen, 2B off */
    AGX_DFLIP_WAIT_DEAD,  /* the service died: 2B off */
};
/* a is at or after b in the service's sequence space (32-bit, wraps) */
_Bool agx_dflip_seq_ge(uint32_t a, uint32_t b);
/* The verdict for a frame that started waiting at wait_us, the flip posted last at show_us (all us, one clock). ev: every event seen since the start (OR). late_ok: the flip in
 * flight names a buffer of ours (FALSE for the boot framebuffer: then the budget does not apply, only the stall). */
enum agx_dflip_wait agx_dflip_wait_judge(uint32_t seq_want, uint32_t seq_done, uint32_t ev, uint64_t now_us, uint64_t show_us, uint64_t wait_us, uint32_t budget_us, _Bool late_ok);
/* the frame budget: two refresh periods (hz 0 = 60), at most 34 ms */
uint32_t agx_dflip_budget_us(uint32_t hz);
const char *agx_dflip_wait_name(enum agx_dflip_wait w);
/* where a 2A copy goes: the buffer of ours the panel scans (STATUS shown 0 or 1: 2B ended and the boot framebuffer did not come back), else the boot framebuffer (POST) */
uint8_t agx_dflip_copy_slot(uint32_t shown);
/* the 2B health line: due when something changed and 1 s passed since the last one in the first 20 s after start_us, 10 s after that */
_Bool agx_dflip_health_due(uint64_t now_us, uint64_t start_us, uint64_t last_us, _Bool changed);

/* ---- latency, period, patterns ------------------------------------------------------------------------------------------------------------------------------------------------ */
#define AGX_DFLIP_LAT_BUCKETS 8u /* < 2, 4, 8, 16, 33, 66, 133 ms, and above */
struct agx_dflip_lat {
    uint32_t n, max_us, min_us;
    uint64_t sum_us;
    uint32_t hist[AGX_DFLIP_LAT_BUCKETS];
};
void agx_dflip_lat_add(struct agx_dflip_lat *l, uint64_t us);
/* the vsync period in 100 ns units (a high-resolution timer's unit): round(1e7 / hz); 0 for hz 0 */
uint32_t agx_dflip_period_100ns(uint32_t hz);
/* G1's second picture: 64-px black and white squares, BGRX, the padding left alone. AGX_EINVAL for a NULL buffer, a pitch below w x 4 or a cell of 0. */
agx_status agx_dflip_checker(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h, uint32_t cell);

/* ---- pacing (075, DISPLAY.md 10.14) -------------------------------------------------------------------------------------------------------------------------------------------
 * The vsync tick is a one-shot high-resolution timer re-armed at every tick for the absolute target anchor + k * 1e7 / hz (100 ns units): no period rounding, no drift; a target
 * already past is skipped and counted. */
uint64_t agx_dflip_tick_target(uint64_t anchor, uint32_t hz, uint64_t k);
/* advance *k to the first target after now; returns that target minus now (>= 1); *skipped += the targets passed over. hz 0 = 60. */
uint64_t agx_dflip_tick_next(uint64_t now, uint64_t anchor, uint32_t hz, uint64_t *k, uint32_t *skipped);
/* a counter difference d at frequency f, in 100 ns units, without overflow at any uptime (0 for f 0) */
uint64_t agx_dflip_ticks_100ns(uint64_t d, uint64_t f);
/* 076 (DISPLAY.md 10.15): the tick grid in phase with dxgkrnl's display-only vsync count. BLTQUEUE::QuantizeVSync (dxgkrnl 28000 rva 0x3cf90) counts vsyncs as
 * floor(QPC * num / (qpf * den)) of the mode's refresh at every DISPLAYONLY_VSYNC, so a tick that lands near a multiple of qpf / hz counts 0 or 2 by its jitter.
 * Returns the first tick anchor (100 ns since t0_qpc) at or after now_qpc that lies phase_pct percent (0..99) of a period after a boundary of that grid. hz 0 counts as 60. */
uint64_t agx_dflip_tick_phase_anchor(uint64_t now_qpc, uint64_t t0_qpc, uint64_t qpf, uint32_t hz, uint32_t phase_pct);
/* The count dxgkrnl computes for a refresh of hz / 1. */
uint64_t agx_dflip_vsync_count(uint64_t qpc, uint64_t qpf, uint32_t hz);

/* interval histograms of the pacing lines; the edges (us) sit around 120 Hz (8333) and 60 Hz (16667) */
#define AGX_DFLIP_PACE_BUCKETS 14u
struct agx_dflip_pace {
    uint32_t n, min_us, max_us;
    uint64_t sum_us;
    uint32_t b[AGX_DFLIP_PACE_BUCKETS];
};
extern const uint32_t agx_dflip_pace_edge_us[AGX_DFLIP_PACE_BUCKETS - 1];
void agx_dflip_pace_add(struct agx_dflip_pace *p, uint64_t us);
/* "<name> n N mean M min A max X h b0/b1/.../b13" (us; bucket i counts values below edge i, the last one the rest) into out (NUL-terminated, cut at cap); returns the length.
 * Short enough for one crumb record (AGX_LOGBUF_TEXT) with the prefix. */
uint32_t agx_dflip_pace_line(char *out, uint32_t cap, const char *name, const struct agx_dflip_pace *p);

/* ---- 080 (DISPLAY.md 10.19): how CPU stores into the flip buffers reach the display's DMA (DisplayFlipCache) --------------------------------------------------------------
 * dart-disp reads the buffers uncached (no snoop), so a store still in a CPU cache or a write-combine buffer when the swap is posted shows the panel older pixels.
 * 0 (default) = write-combined (Normal non-cacheable at stage 1; EL2's stage 2 passes it through) + the whole buffer cleaned and invalidated by VA once after allocation (no dirty
 *               line of a former cacheable owner can be written back over our pixels later) + KeMemoryBarrier and DSB SY after every build, before the post;
 * 1           = cached (write-back) + DC CIVAC over the rows a build wrote (agx_dflip_rows_span) + DSB SY, before the post;
 * 2           = the 078 behaviour: write-combined, no clean at allocation, only the DSB SY inside every hypercall. */
enum agx_dflip_cache { AGX_DFLIP_CACHE_WC = 0, AGX_DFLIP_CACHE_CLEAN = 1, AGX_DFLIP_CACHE_OLD = 2 };
/* the registry value as a mode (anything above 2 = 0) */
enum agx_dflip_cache agx_dflip_cache_mode(uint32_t reg);
const char *agx_dflip_cache_name(enum agx_dflip_cache m);
/* the bytes of a surface (stride bytes a row, h rows) that hold the rows of r, clipped to [0, h): [*off, *off + *len), whole rows. FALSE (0, 0) when r covers no row. */
_Bool agx_dflip_rows_span(const struct agx_fb_rect *r, uint32_t stride, uint32_t h, uint64_t *off, uint64_t *len);
/* ---- the grid cadence (079, DISPLAY.md 10.18) --------------------------------------------------------------------------------------------------------------------------------
 * 077's gate counted one period from the DCP's reply, so the next flip could leave only period + reply time (+ the poll) after the last: at most ~108-114 flips/s against
 * DWM's 120 Hz grid, a frame coalesced every few ticks, a beat between the flips and the grid. 079 (DisplayFlipCadence 1) posts flips only at grid ticks (the latch) and asks
 * EL2 to count the gate from the submit, margin us short of one period, so every tick can flip and the swaps reach the DCP at the grid's own cadence. */
#define AGX_DFLIP_MARGIN_DEFAULT 1500u
/* the gate for the grid cadence: one period at hz (0 = 60) minus margin_us, never below half a period */
uint32_t agx_dflip_grid_gate_us(uint32_t hz, uint32_t margin_us);
/* the phase (ns, 0 .. 1e9/hz) of a time t_ns (ns since the grid's tick 0, may be negative) on the hz grid */
int64_t agx_dflip_grid_phase_ns(int64_t t_ns, uint32_t hz);
/* a series of times against the grid, unwrapped: the mean / min / max phase, the wraps, and the drift (ns of phase per s): 0 when the series is locked to the grid; a beat of
 * f Hz drifts f * period per s */
struct agx_dflip_drift {
    uint32_t n, wraps;
    int64_t ph_first, ph_last, ph_raw, ph_min, ph_max, ph_sum; /* ns; ph_last unwrapped */
    int64_t t_first, t_last;                                   /* ns */
    int64_t st, sp, stt, stp;                                  /* least squares: t in ms since t_first, unwrapped phase in us since ph_first */
};
void agx_dflip_drift_add(struct agx_dflip_drift *d, int64_t t_ns, uint32_t hz);
int64_t agx_dflip_drift_ns_per_s(const struct agx_dflip_drift *d);
/* counter ticks d at frequency f in ns, without overflow at any uptime (0 for f 0) */
int64_t agx_dflip_ticks_ns(int64_t d, uint64_t f);

#endif
