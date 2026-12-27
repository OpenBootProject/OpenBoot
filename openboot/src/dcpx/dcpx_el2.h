/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * dcpx_el2.h (OB_DCPX=1): the EL2 glue of the dcpext sessions under Windows. Four sessions (dcpext0..3), attached once before the launch
 * on the main core (read-only gate first), then served by the vCPU tick in no-wait mode (one session per visit, per-session try-locks,
 * never the flip lock), and answered to the guest through the display index of EL2_HVC_FID_DCP_FLIP (dcpx_svc_core.h). Every register
 * access goes through the allow table (src/soc/<soc>/dcpx_allow_*.c); W1 makes no link, no map for the guest and no mode set. W2c: with
 * OB_DCPX_AUTOMODE=1 the tick runs the mode machine of dcpx_svc_core.h (section 2c) once per LINKED edge.
 *
 * Launch: a session's DMA stays in this image's heap until reset. The latch of the other images is replaced here by the hide: the plan
 * (dcpx_el2_hide_prepare) lists the pools, every table page of both DARTs of every latched session and their register pages, and
 * el2_guest_launch_uefi takes all of it out of the guest's stage 2 (dcpx_hide.h) or parks before the first guest instruction.
 */
#ifndef DCPX_EL2_H
#define DCPX_EL2_H

#include "types.h"
#include "dcpx/dcpx.h"
#include "dcpx/dcpx_svc_core.h"

/* R-D5: the four 4 MiB attach pools, taken from the heap before the window check and the heap snapshot of uefi_prepare (as
 * el2_guest_s2_pool_reserve). 0, or -ENOMEM when a pool is not usable (the launch is refused). A pool kept from an earlier prepare is
 * checked against this window again. */
int dcpx_el2_reserve(u64 win_base, u64 win_size);

/* Once per boot, on the main core before the guest: per dcpext the read-only gate, then the attach (DCPX_F_NOWAIT). One console line each.
 * A second call does nothing. */
void dcpx_el2_attach_all(const struct dcpx_range *forbid, int nforbid); /* the list of dcpx_el2_hide_prepare, for a trial of the plan before anything is written */

/* Every vCPU's tick: serve at most one session, try-locked, a few messages. Prints nothing, never waits. Returns the ports (bit p, p = 2 / 3) whose DP line
 * is to be raised: a forwarded call was queued or the link stage of a FWD link changed on that port during this visit. This file never calls the vGIC (the
 * vGIC lock waits): el2_guest.c raises the line, and lowers it on the DPX_EV_ACK (dcpx_el2_dpev_ack). */
u32 dcpx_el2_tick(void);
/* W3 A4: bit 31 of the return = the guest-armed DISPLAY_EV mask went 0 -> non-zero in this visit: el2_guest.c pulses DCPF_INTID (an SPI edge). The bits 2 / 3
 * are the DP lines as before. */
#define DCPX_TICK_EV BIT(31)
/* Once, on the main core before the guest runs: bit p = port p has a DP event line (the TB record's DP_EV). The FWD flag of DPX_TUNNEL is accepted only for
 * such a port (else DCPF_E_INVALID). */
void dcpx_el2_set_dp_ports(u32 mask);
void dcpx_el2_dp_clear(void); /* the guest is gone (tbsvc_pwr_el2_park): the DP event words of both ports are dropped */
/* el2_guest.c counted one raise of the port's line */
void dcpx_el2_note_raised(unsigned port);
/* DPX_EV_ACK (display 0, op 11) after the glue lowered the port's line: lock-free, never DCPF_E_BUSY. out[0] = x1 = the display mask (bit d, d 1..4) of the
 * calls queued or link stages changed since the last ack of this port (taken and cleared by one exchange), out[1] = x2 = the queued forwarded calls on those
 * displays (informational). DCPF_E_INVALID for a port without a DP line. A push after the exchange sets the word again and the next tick raises again. */
s32 dcpx_el2_dpev_ack(unsigned port, u64 out[6]);

/* The guest's call with display 1..4: DCPF_OK or DCPF_E_*; a = the guest's x2..x6, out = x1..x6; guest_ram is the stage 2 check of MAP (dcp_flip_guest_ram).
 * PROBE / IRQ / TIMES read the session without its lock; MAP / UNMAP / SHOW / STATUS / GATE and the DPX ops (8 and up) take the session's try-lock
 * (DCPF_E_BUSY, counted dpx_busy, when it is held) and never touch MMIO, print or wait (a MAP queues its job, a SHOW submits: the tick does the rest;
 * a SET_MODE only records the request, the tick starts the machine). */
s32 dcpx_el2_ext(const struct dcpx_req *r, const u64 a[5], bool (*guest_ram)(u64 pa, u64 len), u64 out[6]);
/* DPX_TUNNEL up with display 0 (route SVC): EL2 picks the session. Try-locks all four sessions (DCPF_E_BUSY when one is held), no MMIO, print or wait. */
s32 dcpx_el2_svc(const struct dcpx_req *r, u64 x2, u64 x3, u64 out[6]);
/* A DPX tunnel is bound on (port, DP-IN k): a lock-free read of the published words, for DP_CLK. */
bool dcpx_el2_dpx_bound(unsigned port, unsigned k);

#ifdef OB_DCPX_LAB_GOP
/* W3 A5 (lab only): before the guest runs, the zero-copy GOP (guest RAM) the lab path maps as home of display 1: its base, width, height and stride, and the
 * stage 2 check of MAP (dcp_flip_guest_ram of el2_guest.c). Without both the lab path refuses with a ring line. */
void dcpx_el2_lab_gop_set(u64 pa, u32 w, u32 h, u32 stride);
void dcpx_el2_lab_gop_ram(bool (*guest_ram)(u64 pa, u64 len));
#endif

/* The hide plan of this launch (R-D2, R-D4): per session the reserved pool; of a latched session also every enabled SID of both DARTs walked in
 * full (the TTBR words through the allow table: a SID whose TTBR it does not list makes the session incomplete and the plan refuses), the register
 * pages of dcpextN, dart-dcpextN and dart-dispextN (ADT reg[0]) and the carveout map as the reserved ranges. forbid = the guest's window and EL2's
 * own ranges. Main core, before the launch, any number of times (a later call replaces the plan). 0 when the plan is ok and holds every session latched
 * now; -1 else, with one console line saying why. verbose prints the plan's counters. */
int dcpx_el2_hide_prepare(const struct dcpx_range *forbid, u32 nforbid, bool verbose);
/* the plan of the last successful dcpx_el2_hide_prepare, NULL when none (or the last one failed) */
const struct dcpx_hide_plan *dcpx_el2_hide_get(void);
/* bit i: session i is latched now (z.latched), the launch condition of R-D4 */
u32 dcpx_el2_latched_mask(void);

/* the pools reserved, for the launch (a hide plan holds the same ranges) */
u32 dcpx_el2_pool_count(void);
bool dcpx_el2_pool(unsigned n, u64 *base, u64 *size);

/* ---- read-only views for the monitor `dcpx` ---- */
struct dcpx_el2_stat {
    u32 state;             /* DCPX_ST_* */
    int gate;              /* DCPX_GATE_*, -1 not run */
    int attach_rc;         /* dcpx_info.attach_rc */
    u32 attach_ms;
    u32 step;
    bool dead, crashed;
    u32 msgs, syslog_lines;
    struct dcpx_svc_cnt cnt;
    struct dcpx_link link;       /* a copy, read without the lock (a torn word at worst) */
    u32 fwd_q, fwd_replied, fwd_timeout, fwd_stale;
    bool fwd_on;
    u32 fwd_dropped;
    u64 rt_last_us, rt_max_us;   /* push -> REPLY */
    u64 fin_last_us, fin_max_us; /* push -> the answer sent to the DCP */
    struct dcpx_lstate ls;       /* a copy, read without the lock */
    u32 defer_busy;              /* dcpx_info.defer_busy */
    u32 txq_deferred, txq_late, txq_refused, txq_pending;
    u32 txq_merged, txq_stalls, rx_held, unanswered, revived; /* dcpx_txq.h, struct dcpx_info */
    u32 ring_total;
    u32 u5_vec;            /* the inferred I2A line (AIC hwirq), 0 = not sampled */
    u32 u5_samples, u5_hi_with_msg, u5_lo_with_msg, u5_hi_empty;
    u64 pool;
    /* W2c: the mode machine (a copy, read without the lock) and the times since the bind, in ms; 0 = has not happened since the bind */
    struct dcpx_mode_m mm;
    u32 n_timings, n_colors; /* entries of the kept GET_TIMING / GET_COLOR lists */
    u8 crashlog[1536];       /* W3: the first bytes of the crashlog buffer the crashed DCP wrote (0 = none) */
    u32 crashlog_len;
    u64 crashlog_pa, crashlog_buflen;
    bool crashed_seen;
    const u8 *tm;            /* W3 native mode: the kept GET_TIMING list itself (monitor dump of every entry); valid while the session lives */
    u32 tm_len;
    u32 t_link_ms;           /* the link reached LINKED */
    u32 t_mode_ms;           /* SET_MODE answered rc 0 */
    u32 t_rate0_ms;          /* the last forwarded SetLinkRate 0 was answered rc 0 */
    /* W3 A4: the display's flip (read without the lock) */
    u8 slot_win;             /* bit 0 / 1: the slot IOVA window is free in dart-dcpext / dart-dispext */
    bool xf_open, xf_home;
    u32 xf_maps, xf_unmaps, xf_job_fail, xf_ok, xf_fail, xf_recov, xf_busy, xf_lat_max_us, xf_lat_avg_us;
    struct dcpx_latch latch; /* OB_DCPX_LATCH: a copy */
    u32 xf_id, xf_id_gaps, xf_held_end;
    u32 irq_takes, irq_parked, kicks; /* OB_DCPX_IRQ: events taken, of those with the session lock held elsewhere, visits behind a SHOW */
    bool irq_armed, irq_storm;
};
void dcpx_el2_stat(unsigned n, struct dcpx_el2_stat *st);
void el2_dcpx_raise(u32 ports); /* el2_guest.c: raises what dcpx_el2_tick and the two functions below return */
#ifdef OB_DCPX_IRQ
/* OB_DCPX_IRQ: the mailbox interrupt of the external displays' DCPs (their I2A not-empty lines, U5: on hardware high in every one of 463592 visits that found a message, never low), consumed by EL2.
 * Without it a reply is taken by the next of the cores' 10 ms ticks, and a SHOW is three commands: 4.8 ms on average from the call to the commit (2026-12-26) where the internal DCP needs 0.6 to 0.8.
 * A line is unmasked only while the display's flip core is open, by the visit that left the mailbox empty; the AIC masks it when the event is read. The ticks go on as before. */
/* an AIC event read by the image's AIC reader: false = not ours. true: taken, *ports as dcpx_el2_tick returns them */
bool dcpx_el2_irq_event(u32 event, u32 *ports);
bool dcpx_el2_irq_armed(void);  /* a line is unmasked: the AIC reader has to read */
/* behind the guest's SHOW: one visit of this session, so that the first command leaves now. Returns as dcpx_el2_tick */
u32 dcpx_el2_kick(unsigned sess);
/* the monitor's switch, until the next boot */
void dcpx_el2_irq_set(bool on);
bool dcpx_el2_irq_get(void);
#endif
#ifdef OB_DCPX_LATCH
/* the two switches of the latch poll, for every external display until the next boot: DCPX_LM_OFF / ASK / DONE. Taken by the next visit without a swap latching. */
void dcpx_el2_latch_set(u32 mode);
u32 dcpx_el2_latch_get(void);
#endif
void dcpx_el2_crashlog_at(u32 off); /* the window of the crashlog buffer the next snapshot copies */

struct dcpx_el2_glob {
    struct dcpx_sched sched;
    u32 sched_busy;        /* visits skipped because another vCPU held the scheduler */
    u32 dpx_busy;          /* DPX ops answered DCPF_E_BUSY because a session lock was held */
    u32 refused;           /* accesses the allow table refused */
    u64 refused_pa;        /* the last one */
    u64 flip_hold_ns;      /* the longest flip_lock hold (R-D7) */
    u32 dpev_raised[2], dpev_acked[2]; /* the DP event line of port 2 / 3: raises (el2_guest.c) and acks */
};
void dcpx_el2_glob(struct dcpx_el2_glob *g);

/* the last kept log line of a session (0 = oldest kept), NULL past the end */
const char *dcpx_el2_ring_line(unsigned n, u32 i);

#endif
