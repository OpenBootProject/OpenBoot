/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Display stage 2B (OB_DCP_FLIP=1, needs DCP_ZC=1): agxkmd flips its own primaries on the panel through EL2. The DCP keeps the
 * endpoint-0x23 session dcp_zc opened before the launch; EL2 maps a guest primary into dart-dcp SID 23 and dart-disp0 SID 0 at a
 * slot IOVA and runs the proven swap (swap_begin, swap_set_layer v13_3, swap_end) as an asynchronous state machine: the hypercall
 * only posts the first command, every reply is taken by a non-blocking poll (each vCPU's CNTHP tick and every call of the
 * hypercall), the next command is posted from there, and the end of a swap raises one edge on DCPF_INTID.
 * Design: DISPLAY.md section 7.
 *
 * This header is the pure part (dcp_flip_core.c): argument checks, the slot table and the swap state machine. No MMIO, no
 * globals, no print. The hardware half is in dcp_zc.c (OB_DCP_FLIP), the hypercall entry in el2_guest.c.
 *
 * The hypercall EL2_HVC_FID_DCP_FLIP (el2_guest_cfg.h; ABI-NUMBERS.md hvc row): x1 = op, x2.. = arguments, x0 = DCPF_OK or a
 * negative DCPF_E_* back, results in x1..x6.
 *   op 0 PROBE   -> x1 caps (DCPF_CAP_*), x2 slots, x3 INTID, x4 panel width | height << 32, x5 GOP stride,
 *                x6 version | refresh << 16 (the Hz of the mode EL2 set at boot: 120 after an accepted DCP_ZC_MODE120 set_mode;
 *                0 = EL2 did not change the mode, the panel runs its boot mode, which the guest takes as 60)
 *   op 1 MAP     x2 slot, x3 PA (16 KiB aligned guest RAM), x4 size in bytes -> x1 IOVA
 *   op 2 UNMAP   x2 slot (refused while the slot is on screen or in the swap in flight)
 *   op 3 SWAP    x2 slot (DCPF_SLOT_GOP = the boot framebuffer), x3 width | height << 16 | format << 32, x4 stride,
 *                x5 src rect, x6 dst rect (each x | y << 16 | w << 32 | h << 48; 0 = the whole panel) -> x1 the swap's sequence number
 *   op 4 STATUS  x2 the event bits to clear -> x1 last submitted seq, x2 last finished seq, x3 state | last error << 8,
 *                x4 finish time of the last swap (us, EL2 counter), x5 slot on screen, x6 event bits before the clear
 *   op 5 IRQ     x2 1 = raise DCPF_INTID at every new event, 0 = no interrupt
 *   op 6 GATE    x2 = the latch gate in us (077, DISPLAY.md 10.16; 0 = off, ~0 = this image's default of one refresh period, at most
 *                DCPF_GATE_MAX_US) -> x1 the gate in effect. Old images answer DCPF_E_INVALID.
 *                079 (DCPF_CAP_GATE_SUB): x3 bit 0 = the gate counts from the swap's submit (the SWAP call), not from the DCP's reply;
 *                x1 bit 32 answers the anchor in effect. Older images ignore x3 (the gate then counts from the commit).
 *                x3 bit 1 = the gone gate: a swap is displayed when the DCP's op 0x13 poll says its id left the DCP's queue (the timer
 *                is then the fallback, DCPF_GONE_MAX_US); x1 bit 33 answers it. The polls themselves run whenever the image measures them.
 *   op 7 TIMES   (079, DCPF_CAP_TIMES) -> x1 CNTPCT now, x2 CNTVOFF_EL2 (the guest's virtual counter is CNTPCT - x2), x3 the DCP's
 *                stamp (AFKEP tag) of the reply that committed the last swap, x4 CNTPCT when EL2 took that reply, x5 CNTPCT at that
 *                swap's submit, x6 CNTFRQ | the committed seq << 32. Counters in ticks. A 0 stamp: no commit yet.
 *   op 18 BRIGHTNESS (OB_PANEL_BRIGHTNESS=1, DCPF_CAP_BRIGHTNESS) x2 = the internal panel's brightness in 1/100 nit, DCPF_BL_MIN_CNITS ..
 *                DCPF_BL_MAX_CNITS (else DCPF_E_INVALID and nothing changes: refused, not clamped), or DCPF_BL_QUERY (~0) = only answer; x3 must be 0.
 *                -> x1 the last value the DCP accepted (1/100 nit, 0 = none in this boot), x2 the DCP's own brightness property as last read back
 *                (1/100 nit; valid with flag DCPF_BL_F_READ), x3 the value still to be sent (0 = none) | DCPF_BL_F_* << 32, x4 the last retcode
 *                (0 = accepted) | commands sent << 32, x5 minimum | maximum << 32, x6 refusals | lost replies << 32.
 *                The call only notes the value; the tick sends it (struct dcpf_bl below). 16 and 17 belong to another service, 8..15 to dcpx.
 * The DCP's stamp (079). Every entry the DCP writes on endpoint 0x23 carries a u64 tag in its AFKEP header; on HW it grows like a
 * 24 MHz clock (probe 2e) [INFERRED: the DCP's mach time, the SoC timer CNTPCT also counts]. It is the time the DCP wrote the reply,
 * not a vblank: the iBoot interface has no latch event (DISPLAY.md 10.16, 10.18). EL2 keeps the intervals between the stamps of
 * consecutive commits and the offset (EL2's counter at the take - the stamp): the cadence the DCP saw, and whether its clock is ours.
 * The latch gate (077). The DCP's reply to swap_end only says "accepted": the DCP queues the swap and latches it at a later vblank
 * (IOMFB: the 0xc reply is "accepted", completion comes as an async SwapComplete callback, back-to-back submits are allowed; the
 * iBoot interface has no such callback: DISPLAY.md 10.16). Swaps sent faster than the refresh pile up in that queue, and a guest
 * that reuses a buffer the queue still names shows an older frame after a newer one (the 076 "replayed motion"). So a swap is
 * finished only gate_us after its commit: until then the service stays busy (SWAP gets DCPF_E_BUSY), seq_done does not move and no
 * event is raised. Commits are then at least one period apart, at most one lands in each vblank interval, and the queue holds at
 * most the one swap that the next vblank latches. STATUS x2 (seq_done) is the displayed seq: the swap the panel latched (on the
 * assumption that the DCP latches a commit at the first vblank after it; no vblank source exists to check it). STATUS x5 bits
 * 32..63 carry the committed seq (the DCP's reply), so committed - displayed is the swaps the DCP may still hold (0 or 1).
 * v1 limits: format DCPF_FMT_BGRA only, plane 0 only, linear (addr_format 1), the surface is the whole panel and both rects are
 * the whole panel (no scaling, no offset). One swap in flight (DXGK MaxQueuedFlipOnVSync 1): a second SWAP gets DCPF_E_BUSY.
 *
 * Failure rule: a swap the DCP refuses at any step is not left open. The machine re-points layer 0 at the boot framebuffer and
 * ends the swap (recovery R1, for an open transaction), and if that is refused too, runs a whole swap to it (R2). The swap
 * finishes as failed (DCPF_EV_SWAP_FAIL) with the panel on the boot framebuffer, which is where the 2A copy path draws. Only a
 * refusal inside R2, a step without a reply within DCPF_STEP_TIMEOUT_US, a transport failure or an IOP crash ends the service
 * for the boot (DCPF_ST_DEAD, DCPF_EV_DEAD): then nothing more is sent, and the panel keeps the last committed surface.
 */

#ifndef DCP_FLIP_H
#define DCP_FLIP_H

#include "types.h"

#define DCPF_VERSION 1
#define DCPF_SLOTS 8
#define DCPF_SLOT_GOP 0xffu
#define DCPF_IOVA_BASE 0x10020000000ull /* above dcp_zc's GOP window 0x10010000000..0x10020000000 */
#define DCPF_SLOT_SPAN (64ull << 20)    /* two leaf tables of 2048 pages per slot and DART (W3 5K: 5120x2880 BGRA is 56.25 MiB; was one table, 32 MiB) */
#define DCPF_PAGE 0x4000ull
#define DCPF_MAX_PAGES 4096u
#define DCPF_INTID 148u                     /* the vGIC SPI of the flip events (edge); ABI-NUMBERS.md, informational INTID list */
#define DCPF_STEP_TIMEOUT_US 200000u        /* one command's reply; HW replies came in 2-5 ms (gate R3, probe 2g) */
#define DCPF_FMT_BGRA 2u                    /* dcp_zc_proto.h DCPZC_FMT_BGRA: B, G, R, A in memory */

enum {
    DCPF_OP_PROBE = 0,
    DCPF_OP_MAP = 1,
    DCPF_OP_UNMAP = 2,
    DCPF_OP_SWAP = 3,
    DCPF_OP_STATUS = 4,
    DCPF_OP_IRQ = 5,
    DCPF_OP_GATE = 6,
    DCPF_OP_TIMES = 7,
    DCPF_OP_BRIGHTNESS = 18,
};
#define DCPF_GATE_MAX_US 50000u /* op 6 refuses more: a gate beyond 3 periods at 60 Hz is a mistake */
#define DCPF_GATE_DEFAULT ~0ull

#define DCPF_OK 0
#define DCPF_E_NOT_SUPPORTED (-1) /* PSCI_RET_NOT_SUPPORTED: no OB_DCP_FLIP in this image */
#define DCPF_E_INVALID (-2)       /* bad op or argument */
#define DCPF_E_DENIED (-3)        /* the range is not guest RAM */
#define DCPF_E_BUSY (-4)          /* a swap is in flight, or the slot is in use */
#define DCPF_E_NO_SESSION (-5)    /* no live endpoint-0x23 session, or the service is dead */
#define DCPF_E_DART (-6)          /* the slot IOVA is not free, or a DART map / flush failed */

#define DCPF_CAP_SWAP BIT(0)       /* the session is live: SWAP may be called */
#define DCPF_CAP_VSYNC BIT(1)      /* a real vsync source raises DCPF_EV_VSYNC (never in v1) */
#define DCPF_CAP_COMPRESSED BIT(2) /* addr_format 3 surfaces (never in v1) */
#define DCPF_CAP_IRQ BIT(3)        /* DCPF_INTID is raised when IRQ is on */
#define DCPF_CAP_PIPE BIT(4)       /* OB_DCP_FLIP_FAST: a swap's three commands are posted together (2B.2); off again after a refusal */
#define DCPF_CAP_DCPIRQ BIT(5)     /* OB_DCP_FLIP_FAST: the DCP's mailbox interrupt runs the reply poll (2B.3), not only the tick */
#define DCPF_CAP_LATCH BIT(6)      /* 077: the latch gate is on: seq_done is the displayed seq, x5 bits 32..63 the committed one */
#define DCPF_CAP_GATE_SUB BIT(7)   /* 079: op 6 takes x3 bit 0 (the gate counts from the swap's submit, not its commit) */
#define DCPF_CAP_TIMES BIT(8)      /* 079: op 7 TIMES answers the counters and the DCP's stamp of the last commit */
#define DCPF_CAP_GONE BIT(9)       /* 079: op 6 x3 bit 1 (the gone gate: op 0x13 polls of the DCP's queue) */

#define DCPF_CAP_BRIGHTNESS BIT(12) /* op 18 sets the internal panel's brightness (bit 10 is DCPF_CAP_DISPLAYS, 11 is taken by the page service) */

/* STATUS x3 bits above the state and last_err (bits 0..39): what the fast path is doing now (OB_DCP_FLIP_FAST images) */
#define DCPF_ST_F_PIPE (1ull << 48)   /* pipelined posting on */
#define DCPF_ST_F_DCPIRQ (1ull << 49) /* the DCP mailbox interrupt is armed */
#define DCPF_ST_WHY_SHIFT 40          /* bits 40..47: the transport reason of the last fault or resync (dcp_zc.c BAD_*), 0 none */
#define DCPF_ST_F_LATCH (1ull << 50)  /* 077: the last swap is committed and waits out its latch gate (the service is busy) */
#define DCPF_ST_F_GATE_SUB (1ull << 51) /* 079: the gate counts from the submit */
#define DCPF_ST_F_GONE (1ull << 52)     /* 079: swaps finish on the DCP's "gone" (op 0x13) */

#define DCPF_EV_SWAP_DONE BIT(0) /* the last swap was committed: the slot it named is on screen */
#define DCPF_EV_SWAP_FAIL BIT(1) /* the last swap was refused; the boot framebuffer is on screen */
#define DCPF_EV_DEAD BIT(2)      /* the service stopped for this boot */
#define DCPF_EV_VSYNC BIT(3)     /* reserved for a real vsync source */

/* the step of a swap; the phase says whose swap it is */
enum dcpf_step { DCPF_STEP_NONE, DCPF_STEP_BEGIN, DCPF_STEP_LAYER, DCPF_STEP_END };
enum dcpf_phase { DCPF_PH_SWAP, DCPF_PH_R1, DCPF_PH_R2 };
enum dcpf_state { DCPF_ST_IDLE, DCPF_ST_BUSY, DCPF_ST_DEAD };

/* What the caller must post next: nothing, or one command (the layer of the swap in flight, or the boot framebuffer's) */
enum dcpf_act { DCPF_ACT_NONE, DCPF_ACT_BEGIN, DCPF_ACT_LAYER, DCPF_ACT_END };

/* last_err: the failing step and phase, and the retcode's low 16 bits (0xffff for a timeout, 0xfffe transport, 0xfffd crash) */
#define DCPF_ERR(phase, step, code) (((u32)(phase) << 28) | ((u32)(step) << 24) | ((u32)(code) & 0xffffu))
#define DCPF_CODE_TIMEOUT 0xffffu
#define DCPF_CODE_TRANSPORT 0xfffeu
#define DCPF_CODE_CRASH 0xfffdu

struct dcpf_rect {
    u32 x, y, w, h;
};

struct dcpf_layer {
    u64 iova;
    u32 width, height, stride, fmt;
    struct dcpf_rect src, dst;
};

struct dcpf_slot {
    u64 pa, size;
    bool mapped;
};

/* 080 (DCP_SWAP_TS, DISPLAY.md 16). ts1 of the swap record: the present time in the DCP's system clock (swap+0x390). Only "non-zero"
 * matters for the frame length; a value in the DCP's past is never a "future" swap, so nothing waits. */
#define DCPF_TS1_VALUE 120ull
#define DCPF_GG_BUCKETS 8u
#define DCPF_GG_IDLE_US 100000u
extern const u32 dcpf_gg_edges[DCPF_GG_BUCKETS - 1]; /* us: 4200, 7300, 9300, 12500, 15700, 17700, 34000 */

struct dcpf {
    enum dcpf_state st;
    enum dcpf_phase phase;
    enum dcpf_step step;
    u32 scr_w, scr_h;
    struct dcpf_layer gop;  /* the boot framebuffer, mapped by dcp_zc for the whole boot */
    struct dcpf_layer want; /* the swap in flight */
    u8 want_slot, shown;    /* slot numbers; DCPF_SLOT_GOP for the boot framebuffer */
    struct dcpf_slot slot[DCPF_SLOTS];
    u32 seq_submitted, seq_done, swap_id;
    u32 last_err;
    u64 t_step, t_done; /* us */
    u32 events;
    bool irq_on, raise; /* raise: a swap finished or the service died since the last dcpf_take_raise */
    u32 n_ok, n_fail, n_recovered;
    bool bl; /* PROBE x1: DCPF_CAP_BRIGHTNESS (an OB_PANEL_BRIGHTNESS image; dcp_zc sets it after dcpf_init) */
    u32 hz; /* PROBE x6 bits 16..31: the refresh EL2 set at boot (0 = not changed); dcp_zc sets it after dcpf_init */
    /* the fast path (OB_DCP_FLIP_FAST, DISPLAY.md 10.8): a pipelined swap posts begin, set_layer and end without waiting */
    bool fast;            /* new swaps are pipelined; cleared for the boot by a refusal inside a pipelined swap */
    bool piped;           /* the swap in flight is pipelined */
    u8 p_posted, p_limit; /* commands of the pipelined swap posted so far, and how many may be (3, or fewer after a refusal) */
    u8 p_mask;            /* bit i: the reply to command i (0 begin, 1 set_layer, 2 end) came */
    u32 p_err;            /* the first refusal of the pipelined swap, DCPF_ERR form; 0 = none */
    u32 n_piped;          /* pipelined swaps that committed */
    bool dcpirq;          /* the caller armed the DCP mailbox interrupt (STATUS / PROBE report only) */
    u8 why;               /* STATUS x3 bits 40..47: dcp_zc's reason of the last transport fault or resync */
    u32 n_resync;         /* swaps recovered after a lost transport (dcpf_resync) */
    u64 t_sub;            /* us: the submit of the swap in flight (or the last one) */
    u32 rep_us[3];        /* us from the submit to the reply of begin, set_layer, end of the swap's own phase (0 = none yet) */
    /* the latch gate (077, op 6): a committed (or recovered) swap finishes only gate_us after its commit */
    u32 gate_us;          /* 0 = off: the swap finishes at its commit (073) */
    bool latching;        /* committed, waiting out the gate; st stays BUSY */
    u64 t_latch;          /* us: when the gate ends */
    u32 l_ev;             /* the event the swap finishes with */
    u8 prev_shown;        /* the slot the panel may still scan while latching (UNMAP refuses it) */
    u32 seq_commit;       /* the last swap the DCP replied to (committed or recovered) */
    u64 t_commit;         /* us: that reply */
    u32 n_latch;          /* swaps that went through the gate */
    u64 late_sum;         /* us the polls ended gates after t_latch, summed, and the largest */
    u32 late_max;
    bool gate_sub;        /* 079: t_latch = t_sub + gate_us (the guest paces swaps on its own grid), else t_commit + gate_us */
    /* 079: the DCP's own answer to "is this swap still held" (op 0x13 dcp_swap_wait_set, poll form). While a swap
     * latches, EL2 asks every DCPF_WAIT_EVERY_US whether its swap id is still current or pending at the DCP. wait_on: ask (measure); gone_gate: the swap is finished
     * (displayed seq, the raise) when the DCP says gone, not when the timer ends; then t_latch is only the fallback (DCPF_GONE_MAX_US after the commit). */
    bool wait_on, gone_gate;
    bool wait_posted, gone;  /* the poll command is at the DCP; the DCP said gone for this swap */
    u64 t_wait_next;
    u32 n_gone, n_held_end, n_gone_to, n_wait_err, wait_err_rc, gone_max, n_wait;
    u32 gone_hist[8];        /* commit -> gone, us, at dcpf_clk_edges */
    u64 gone_sum;
    u32 last_id, id_gaps;    /* swap ids from swap_begin: gaps mean the DCP made swaps of its own */
    u64 t_commit_ticks;   /* 079: CNTPCT of the take of the last commit (dcp_zc fills it with the stamp) */
    /* 080: swap timestamps (DCP_SWAP_TS, DISPLAY.md 16). ts_on: dcp_zc posts op 0x11 {ts_val} inside every pipelined swap. Counts
     * are for the boot; untimed = commits that went without one (chained or recovery swaps, or a refused op 0x11). */
    bool ts_on;
    u64 ts_val;
    u32 n_ts_sent, n_ts_ok, n_ts_err, ts_err_rc, n_untimed;
    /* 080: gone-to-gone, the interval between two consecutive "gone" answers of op 0x13, us, at
     * dcpf_gg_edges; a window the caller prints and clears (dcpf_gg_reset). Gaps of DCPF_GG_IDLE_US or more count as idle only. */
    u64 t_gone_prev;
    u32 gg_hist[DCPF_GG_BUCKETS];
    u32 gg_n, gg_min, gg_max, gg_idle;
    u64 gg_sum;
};

/* The machine at the launch: idle, the boot framebuffer on screen. gop_iova / stride / w / h are dcp_zc's run. */
void dcpf_init(struct dcpf *f, u64 gop_iova, u32 w, u32 h, u32 stride);

/* The slot's IOVA (the same in both DARTs) */
u64 dcpf_slot_iova(u32 slot);

/* MAP's checks: slot < DCPF_SLOTS and not mapped, pa and size 16 KiB aligned, 0 < size <= DCPF_MAX_PAGES pages, no wrap.
 * DCPF_OK with *iova and *pages set, else DCPF_E_INVALID / DCPF_E_BUSY (slot already mapped). The guest-RAM check is the caller's. */
int dcpf_map_check(const struct dcpf *f, u64 slot, u64 pa, u64 size, u64 *iova, u32 *pages);
void dcpf_map_done(struct dcpf *f, u32 slot, u64 pa, u64 size);

/* UNMAP's checks: a mapped slot that is neither on screen nor named by the swap in flight. DCPF_OK, DCPF_E_INVALID, DCPF_E_BUSY. */
int dcpf_unmap_check(const struct dcpf *f, u64 slot);
void dcpf_unmap_done(struct dcpf *f, u32 slot);

/* SWAP's argument decode (op 3) into *l and *slot: DCPF_OK or DCPF_E_INVALID (v1 limits in the header comment). */
int dcpf_swap_decode(const struct dcpf *f, u64 x2, u64 x3, u64 x4, u64 x5, u64 x6, struct dcpf_layer *l, u8 *slot);

/* Starts a decoded swap: DCPF_OK and *act = DCPF_ACT_BEGIN, or DCPF_E_BUSY / DCPF_E_NO_SESSION with nothing changed. *seq is
 * the swap's sequence number. */
int dcpf_submit(struct dcpf *f, const struct dcpf_layer *l, u8 slot, u64 now_us, u32 *seq, enum dcpf_act *act);

/* The layer the next DCPF_ACT_LAYER must carry: the swap's, or the boot framebuffer's in a recovery */
const struct dcpf_layer *dcpf_act_layer(const struct dcpf *f);

/* The reply to the command posted last (rc = its retcode; swap_id is read only for a swap_begin reply). Returns what to post next. */
enum dcpf_act dcpf_reply(struct dcpf *f, u32 rc, u32 swap_id, u64 now_us);

/* The transport lost the swap in flight but the DCP is alive (a bad RX ring state that the caller dropped, or a step without its
 * reply): its pending commands are forgotten and the swap goes the refusal's way with code (DCPF_CODE_TRANSPORT / _TIMEOUT): R1,
 * R2, then DEAD. Pipelining is off for the boot afterwards. Nothing in flight: nothing changes. Returns what to post next. */
enum dcpf_act dcpf_resync(struct dcpf *f, u32 code, u64 now_us);

/* op 6: the latch gate in us (0 off); DCPF_OK or DCPF_E_INVALID above DCPF_GATE_MAX_US. A gate running now keeps its end. */
int dcpf_set_gate(struct dcpf *f, u32 us);
/* 079: the gate's anchor: true = the submit, false = the commit (077). A gate running now keeps its end. */
void dcpf_set_gate_sub(struct dcpf *f, bool sub);
/* 079: op 0x13 polls. wait: ask while a swap latches; gone: finish it on the DCP's "gone" (implies wait). */
#define DCPF_WAIT_EVERY_US 1000u
#define DCPF_GONE_MAX_US 50000u           /* gone gate: a swap the DCP never reports gone finishes this long after its commit (counted) */
#define DCPF_WAIT_FLAGS 0x80000001u       /* poll (bit 31), mode 1: is the id current or pending */
#define DCPF_WAIT_HELD 0x80000006u        /* still held */
void dcpf_set_wait(struct dcpf *f, bool wait, bool gone_gate);
/* true when the caller should post op 0x13 for f->swap_id now; then it calls dcpf_wait_posted */
bool dcpf_wait_due(const struct dcpf *f, u64 now_us);
void dcpf_wait_posted(struct dcpf *f, u64 now_us);
/* the op 0x13 reply's retcode: 0 = gone; DCPF_WAIT_HELD or the dispatcher's refusal 0xe00002bc = held (asked again later); anything else stops the
 * polls for this swap (counted, the code kept). true when this reply finished the swap (gone gate). */
bool dcpf_wait_reply(struct dcpf *f, u32 rc, u64 now_us);
/* a swap id from swap_begin (gaps counted) */
void dcpf_note_id(struct dcpf *f, u32 id);
/* the op 0x13 reply never came: no more polls for the boot (the timer gates alone) */
void dcpf_wait_lost(struct dcpf *f);
/* the line without a newline; snprintf's return */
int dcpf_wait_fmt(char *buf, u32 cap, const struct dcpf *f);
/* 080: the reply to a swap's op 0x11 (0 = taken); a refusal is counted and the swap goes on untimed */
void dcpf_ts_reply(struct dcpf *f, u32 rc);
/* 080: the per-second line (no newline; snprintf's return) and the window clear (the gone-to-gone histogram; boot counts stay) */
int dcpf_ts_fmt(char *buf, u32 cap, const struct dcpf *f);
void dcpf_gg_reset(struct dcpf *f);
/* one refresh period in us for the hz EL2 set (0 = the boot mode, taken as 60) */
u32 dcpf_period_us(u32 hz);
/* Every poll: a swap whose gate has ended finishes now (seq_done, events, raise). true when this call finished one. */
bool dcpf_latch_poll(struct dcpf *f, u64 now_us);

/* The caller could not post (*act) or the IOP crashed (crash): the service is dead. */
void dcpf_fault(struct dcpf *f, bool crash);

/* A step without its reply after DCPF_STEP_TIMEOUT_US is a dead service; true when this call made it so. */
bool dcpf_timeout(struct dcpf *f, u64 now_us);

/* STATUS (op 4): fills out[0..5] = x1..x6, then clears the event bits in clear. */
void dcpf_status(struct dcpf *f, u64 clear, u64 out[6]);

/* PROBE (op 0): out[0..5] = x1..x6. live: the endpoint-0x23 session passed dcp_zc's checks. */
void dcpf_probe(const struct dcpf *f, bool live, u64 out[6]);

/* True when IRQ is on and a swap finished (or the service died) since the last call: the caller raises one edge on DCPF_INTID.
 * An event while IRQ is off is not raised later. */
bool dcpf_take_raise(struct dcpf *f);

/*
 * The fast path (OB_DCP_FLIP_FAST=1, DISPLAY.md 10.8; 7.4 variants 2B.2 and 2B.3). None of the three commands needs the reply of
 * the one before it (set_layer and swap_end carry no swap id), so a pipelined swap posts all three back to back on the one
 * channel, and each reply is matched by its command's index. The swap commits when all three replies came with retcode 0.
 * A refusal anywhere stops the posting; once every posted command has its reply, the swap goes to recovery R1 exactly as a
 * chained swap does (section 7.5: R1, then R2, then DEAD), and pipelining is off for the rest of the boot (the firmware may not
 * take queued commands: gate B2). dcpf_submit is unchanged: with f->fast set it starts a pipelined swap (*act is still
 * DCPF_ACT_BEGIN), and the caller then posts with dcpf_pipe_next / dcpf_pipe_posted instead of the chained act.
 */
#define DCPF_PIPE_N 3

void dcpf_set_fast(struct dcpf *f, bool on);
/* the swap in flight is pipelined: replies go to dcpf_pipe_reply, not dcpf_reply */
bool dcpf_piped(const struct dcpf *f);
/* the next command of the pipelined swap to post (BEGIN, LAYER, END in that order), or NONE */
enum dcpf_act dcpf_pipe_next(const struct dcpf *f);
/* the caller posted the command dcpf_pipe_next named; returns its index (0..2) */
u32 dcpf_pipe_posted(struct dcpf *f);
/* the reply to command idx of the pipelined swap (a duplicate or an unknown index is ignored). Returns the chained command to post
 * next (the R1 layer once a refused swap has all its replies), else NONE. */
enum dcpf_act dcpf_pipe_reply(struct dcpf *f, u32 idx, u32 rc, u64 now_us);

/*
 * The DCP mailbox interrupt (2B.3). The DCP ASC's `interrupts` follow the ASCWrap-v6 order: index 2 is outbox-not-empty (the ADT
 * position is the rule that holds on HW for gfx-asc 2800).
 * On the M5 Pro /arm-io/dcp lists 1044, 1043, 1046, 1045, 1048, 1047, 1050, 1049, so the line is AIC 1046 [ADT; INFERRED, HW gate].
 * It is level (every AIC vector of this SoC is) and the IACK read masks it; EL2 consumes it (never forwarded) and unmasks it again after
 * its poll found the mailbox empty.
 */
#define DCPF_I2A_IRQ_INDEX 2u
#define DCPF_IRQ_STORM_WINDOW_US 10000u
#define DCPF_IRQ_STORM_MAX 200u /* more takes than this in one window: the interrupt is disarmed for the boot, the tick polls on */

/* the vector of the DCP's outbox-not-empty line from its ADT `interrupts` cells, 0 when the list is too short or the value is no
 * plausible AIC vector (below max_irq x 4 dies) */
u32 dcpf_i2a_vector(const u32 *irqs, u32 n, u32 max_vector);
/* the AIC event word's vector (die x irqs_per_die + number) for a hardware event, else ~0 (an IPI or no event) */
u32 dcpf_aic_event_vector(u32 event, u32 irqs_per_die);

struct dcpf_storm {
    u64 t0;
    u32 n;
};
/* one take at now_us; true when the window holds more than DCPF_IRQ_STORM_MAX takes */
bool dcpf_storm_take(struct dcpf_storm *s, u64 now_us);

/*
 * The brightness of the internal panel (op 18, OB_PANEL_BRIGHTNESS). The DCP's own command: op 0x14 on endpoint 0x23 with {u32 1, u32 nits << 16}, which
 * iBoot sends at every boot. Read in the DCP firmware of this machine (1317.60.10): the value becomes the pipeline's brightness property and goes, in one
 * step without a ramp, to the backlight service, which converts it to a LED code and clamps a code outside the calibrated range; 0 is not clamped, it turns the LEDs
 * off. So EL2 has its own bounds and never sends a value outside them; the raw current properties (0x1a, 0x1b) are never used.
 *
 * The request is only noted by the hypercall, the newest wins. One command is sent when all of this holds: the flip machine is idle or its swap is
 * already with the DCP (never between swap_begin and the reply of swap_end), no brightness command is unanswered, and DCPF_BL_GAP_US passed since the last one (one
 * tick period: every vCPU ticks, so a count per tick would not bound the rate). It has a reply slot of its own, so a swap never waits for it.
 * A settled value (no command for DCPF_BL_SETTLE_US) is read back once from the DCP (property 0x14), so a moving slider costs its sets only. A command without its reply ends the brightness for the boot, never the flips.
 */
#define DCPF_BL_MIN_CNITS 200u   /* 2 nits */
#define DCPF_BL_MAX_CNITS 40000u /* 400 nits: macOS's cap of this panel in normal use (BLNitsCap) */
#define DCPF_BL_QUERY ~0ull
#define DCPF_BL_GAP_US 10000u
#define DCPF_BL_SETTLE_US 100000u
#define DCPF_BL_TIMEOUT_US 200000u
#define DCPF_BL_F_PENDING 1u  /* a value waits, or its reply is still out */
#define DCPF_BL_F_READ 2u     /* x2 is a value the DCP answered */
#define DCPF_BL_F_REFUSED 4u  /* the last value was refused by the DCP (x4 the retcode) */
#define DCPF_BL_F_OFF 8u      /* a reply never came: no more brightness commands in this boot */

enum dcpf_bl_act { DCPF_BL_NONE, DCPF_BL_SET, DCPF_BL_GET };
struct dcpf_bl {
    u32 want;             /* 1/100 nit still to be sent, 0 = nothing */
    u32 sent;             /* the value of the command that is out */
    u32 done;             /* the last value the DCP accepted */
    u32 read;             /* the property as read back, 1/100 nit */
    bool read_ok, read_due;
    enum dcpf_bl_act out; /* the command without its reply */
    bool off, any;        /* any: a command was sent before (t_post holds) */
    bool refused;
    u64 t_post;
    u32 rc, n_sent, n_refused, n_lost;
};
/* op 18: DCPF_OK or DCPF_E_INVALID (bounds) / DCPF_E_NO_SESSION (off). out[0..5] = x1..x6, also filled on DCPF_E_NO_SESSION. */
int dcpf_bl_call(struct dcpf_bl *b, u64 x2, u64 x3, u64 out[6]);
/* what to post now (the rules above), DCPF_BL_NONE most of the time; the caller posts it and calls dcpf_bl_posted, or tries again later */
enum dcpf_bl_act dcpf_bl_due(const struct dcpf_bl *b, const struct dcpf *f, u64 now_us);
/* op 0x14's body {1, nits << 16} of the wanted value: 0, or -1 with the body untouched when it is outside the bounds (nothing may be sent then) */
int dcpf_bl_body(const struct dcpf_bl *b, u32 body[2]);
void dcpf_bl_posted(struct dcpf_bl *b, enum dcpf_bl_act act, u64 now_us);
/* the reply to the command that is out; val: the property's 16.16 value of a DCPF_BL_GET, have: the reply held it */
void dcpf_bl_reply(struct dcpf_bl *b, u32 rc, u32 val, bool have);
/* the caller dropped the ring's entries (flip_resync): the command that is out may have lost its reply and is sent again */
void dcpf_bl_forget(struct dcpf_bl *b);
/* true once when the reply did not come within DCPF_BL_TIMEOUT_US: off for the boot */
bool dcpf_bl_timeout(struct dcpf_bl *b, u64 now_us);

/*
 * The per-swap measure (DISPLAY.md 10.12; dcp_zc.c fills it under flip_lock, the tick prints it). The 070 run's DisplayFlipTest
 * latencies (13-16 ms) were set by the KMD's own STATUS poll: KeDelayExecutionThread(1 ms) sleeps to the next Windows clock tick
 * (15.6 ms), so the test cannot see a latency below one tick. EL2 measures each swap itself, from dcpf_submit to the commit, on
 * its own counter: per swap the reply time of each command, the polls by source while it was in flight, the mailbox IRQ takes,
 * the poll that finished it, and STATUS x3 (bits 48 pipe, 49 DCP IRQ armed). The first DCPF_MEAS_LINES swaps get one line each.
 */
enum dcpf_src { DCPF_SRC_HVC, DCPF_SRC_TICK, DCPF_SRC_IRQ, DCPF_SRC_N };
#define DCPF_MEAS_RING 8u
#define DCPF_MEAS_LINES 32u
#define DCPF_LAT_BUCKETS 5u /* < 2 ms, < 4 ms, < 8.333 ms (one 120 Hz frame), < 16.667 ms, more */

struct dcpf_swap_rec {
    u32 seq, lat_us;          /* lat_us: submit to commit (0 for a swap that ended the service) */
    u32 rep_us[DCPF_PIPE_N];  /* dcpf rep_us at the finish */
    u32 polls[DCPF_SRC_N];    /* polls that ran while the swap was in flight */
    u32 takes, parked;        /* mailbox IRQ takes that ran a poll / that found the service busy (the holder polled) */
    u64 x3;                   /* STATUS x3 at the finish */
    u8 src;                   /* the poll that finished it */
    bool ok, piped;
};

struct dcpf_meas {
    struct dcpf_swap_rec cur;
    bool open;
    u32 ok0;
    struct dcpf_swap_rec ring[DCPF_MEAS_RING];
    u32 head, tail, dropped;
    u32 n, hist[DCPF_LAT_BUCKETS], by_src[DCPF_SRC_N], lat_max;
    u64 lat_sum, takes, parked;
    /* 077: endpoint-0x23 entries that were not the posted command's reply (dcp_zc.c afk_entry): reports other than the announce, replies
     * that matched no command, entries of another class; the last one's class, type and channel. A swap-complete or vsync message on
     * this endpoint would show up here. */
    u32 uns_report, uns_reply, uns_other;
    u8 uns_cls, uns_type, uns_ch;
};

/*
 * 079: the DCP's clock against ours. One sample per commit: the DCP's stamp of the reply that committed it (tag, DCP ticks) and
 * EL2's counter when it took that reply (rx, CNTPCT ticks); freq = CNTFRQ. dt = the stamp interval between consecutive commits in
 * us (the swap cadence as the DCP saw it), bucketed at DCPF_CLK_EDGES; off = rx - tag in us (signed: small and positive with one
 * clock, the poll's lateness on top). A stamp of 0 or one not above the last is counted as bad and starts the intervals again.
 */
#define DCPF_CLK_BUCKETS 8u
extern const u32 dcpf_clk_edges[DCPF_CLK_BUCKETS - 1]; /* us: 4000, 7333, 8000, 8667, 9333, 15667, 17000 */

struct dcpf_clk {
    u64 last_tag;
    u32 n, bad, dt_n;
    u64 dt_sum;
    u32 dt_min, dt_max, hist[DCPF_CLK_BUCKETS];
    s64 off_sum, off_min, off_max;
    u64 first_tag, first_rx, last_rx; /* the stamp and take of the first sample: the long-run drift of the two clocks */
};
void dcpf_clk_commit(struct dcpf_clk *c, u64 tag, u64 rx, u64 freq);
/* us of DCP ticks at freq (no overflow for any u64) */
u64 dcpf_ticks_us(u64 ticks, u64 freq);
/* the line without a newline; snprintf's return. Also the drift: (rx - tag) of the last sample minus the first's, per second of rx */
int dcpf_clk_fmt(char *buf, u32 cap, const struct dcpf_clk *c, u64 freq);

/* after a successful dcpf_submit */
void dcpf_meas_submit(struct dcpf_meas *m, const struct dcpf *f);
/* one poll by src (counted only while a swap is in flight) */
void dcpf_meas_poll(struct dcpf_meas *m, enum dcpf_src src);
/* IRQ takes: ran = takes that polled, parked = takes that found the service busy */
void dcpf_meas_take(struct dcpf_meas *m, u32 ran, u32 parked);
/* after a poll by src: true when it finished the swap in flight (committed, recovered or dead); the record goes to the ring for
 * the first DCPF_MEAS_LINES swaps, the totals always */
bool dcpf_meas_after(struct dcpf_meas *m, const struct dcpf *f, enum dcpf_src src);
bool dcpf_meas_pop(struct dcpf_meas *m, struct dcpf_swap_rec *r);
u32 dcpf_lat_bucket(u32 us);
/* the line without a newline; snprintf's return */
int dcpf_meas_fmt(char *buf, u32 cap, const struct dcpf_swap_rec *r);
int dcpf_meas_sum_fmt(char *buf, u32 cap, const struct dcpf_meas *m, const struct dcpf *f, bool armed);

/*
 * Probe V1 (OB_DCP_VBLANK_PROBE=1, DISPLAY.md 10.8): which disp0 AIC line is vblank. Read-only: EL2 samples the
 * AIC HW_STATE words that hold disp0's vectors 980..990 and 1000 and the DCP's 1043..1050 in a tight loop and counts, per vector,
 * the rising edges, the samples it was high, and the time between rises. A line whose mean period is the refresh period is the
 * vblank candidate.
 */
#define DCPV1_WORDS 3u    /* HW_STATE words 30, 31, 32: vectors 960..1055 */
#define DCPV1_FIRST_WORD 30u
#define DCPV1_NVEC 20u    /* disp0 980..990 and 1000, the DCP ASC 1043..1050 */

struct dcpv1_vec {
    u32 vector;
    u32 rises, falls;
    u64 high; /* samples the line was 1 */
    u64 t_first, t_last; /* us of the first and the last rise */
    u32 dt_min, dt_max;  /* us between consecutive rises */
    bool was, seen;
};

struct dcpv1 {
    struct dcpv1_vec v[DCPV1_NVEC];
    u64 samples, t_start, t_end;
    u32 first[DCPV1_WORDS]; /* the words' first sample */
};

/* the probed vectors, in report order */
extern const u32 dcpv1_vectors[DCPV1_NVEC];

void dcpv1_init(struct dcpv1 *p);
/* one sample of HW_STATE words 30..32 at now_us */
void dcpv1_feed(struct dcpv1 *p, const u32 w[DCPV1_WORDS], u64 now_us);
/* the mean time between rises in us (0 with fewer than two rises) */
u32 dcpv1_period_us(const struct dcpv1_vec *v);
/* the refresh this vector's period matches within 2 % (120 or 60), else 0 */
u32 dcpv1_match_hz(const struct dcpv1_vec *v);

#endif
