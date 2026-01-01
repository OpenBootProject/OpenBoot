// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx_rndbench.h: the pure parts of `agxfw render 19 <N>` (render pass timing, agx_fwboot.c rnd_bench): the stamp poll with an injected clock, the
 * statistics (min / median / max) and the tick -> microsecond split. No log output, no hardware access, no printf: host-testable (tests/agx_el2_host). */
#ifndef AGX_RNDBENCH_H
#define AGX_RNDBENCH_H

#include <stddef.h>
#include <stdint.h>

#define AGX_RB_DEFAULT 8u /* repeats when the argument is 0 */
#define AGX_RB_MAXREP 64u

/* The repeat count of `render 19 <arg>`: 0 -> AGX_RB_DEFAULT, above AGX_RB_MAXREP -> AGX_RB_MAXREP. *clamped is set when the argument was cut. */
unsigned agx_rb_count(uint64_t arg, int *clamped);

/* ticks -> nanoseconds at freq Hz, exact for any tick count that fits (no 64-bit overflow before 2^64 / 1e9 seconds are exceeded in the quotient part) */
uint64_t agx_rb_ticks_to_ns(uint64_t ticks, uint64_t freq);
/* ns -> whole microseconds and the three decimals (printed with "%llu.%03u") */
void agx_rb_us_split(uint64_t ns, uint64_t *whole, unsigned *frac3);

struct agx_rb_stat {
    unsigned n;                /* values counted */
    uint64_t min, med, max;    /* med: the middle value, for even n the mean of the two middle values (rounded down); all 0 when n == 0 */
};
/* min / median / max of v[0..n) (v is not modified; n <= AGX_RB_MAXREP, more are ignored) */
void agx_rb_stat_calc(const uint64_t *v, unsigned n, struct agx_rb_stat *out);

/* The clock the poll reads, with a context (the hardware one is cntpct_el0, the tests use a scripted one that also plays the GPU) */
typedef uint64_t (*agx_rb_clock_fn)(void *ctx);

struct agx_rb_poll {
    uint64_t t_ta, t_3d;   /* clock ticks from t0 to the first poll that saw the TA / 3D stamp (valid when the *_seen flag is set) */
    uint8_t ta_seen, d3_seen, timed_out, order_bad; /* order_bad: the 3D stamp was seen while the TA stamp was not (the 3D depends on the TA: should not happen) */
    uint64_t polls;        /* clock reads in the loop (accumulated over resumed calls) */
    uint8_t ev;            /* agx_rb_poll_ev only: the call returned because the event ring's write index word differed from evseen (not finished, not timed out) */
    uint32_t ev_wr;        /* the write index value that was seen */
};
void agx_rb_poll_init(struct agx_rb_poll *out);

/* Busy-poll the two stamp words (stamp[qta] == want_ta, stamp[q3d] == want_3d) until both are seen, the clock passes t0 + timeout_ticks or max_polls reads were made.
 * The loop reads the clock BEFORE the stamps, so a recorded time is at most one loop pass too late and never too early. No logging, no sleeping, no other memory access. */
void agx_rb_poll_stamps(const volatile uint32_t *stamp, unsigned qta, unsigned q3d, uint32_t want_ta, uint32_t want_3d, agx_rb_clock_fn clk, void *ctx, uint64_t t0,
                        uint64_t timeout_ticks, uint64_t max_polls, struct agx_rb_poll *out);


/* The same poll with a watch on one extra word (the firmware event ring's write index): after the stamp and time-out checks of each pass it loads *evwr once and, if
 * it differs from evseen, returns with ev = 1, ev_wr = the value read. The caller services whatever that means and calls again with the SAME `out` (init once with
 * agx_rb_poll_init; flags, times and the poll count carry over) and the same t0. evwr == NULL is exactly agx_rb_poll_stamps. Fast path cost of the watch with no
 * event: one 32-bit load + compare per loop pass (one memory read, in the ring header line, which the firmware writes only when it posts an entry). */
void agx_rb_poll_ev(const volatile uint32_t *stamp, unsigned qta, unsigned q3d, uint32_t want_ta, uint32_t want_3d, agx_rb_clock_fn clk, void *ctx, uint64_t t0,
                    uint64_t timeout_ticks, uint64_t max_polls, const volatile uint32_t *evwr, uint32_t evseen, struct agx_rb_poll *out);

/* Per repeat accounting of the heap-growth requests serviced inside the timed interval (all in clock ticks relative to the kick t0). */
struct agx_rb_grow {
    unsigned n;            /* requests serviced */
    uint64_t t_first;      /* kick -> the poll pass that saw the first request (valid when n > 0) */
    uint64_t svc_total;    /* sum of the service times (clock read right before and right after each service) */
    uint64_t svc_at_ta;    /* svc_total when the TA stamp was first seen (service spent before the TA stamp) */
    uint64_t svc_at_3d;    /* svc_total when the 3D stamp was seen */
};
void agx_rb_grow_init(struct agx_rb_grow *g);
/* k requests seen at t_seen (ticks from t0), serviced together from svc0 to svc1 (absolute clock values; a reversed pair counts 0) */
void agx_rb_grow_add(struct agx_rb_grow *g, uint64_t t_seen, unsigned k, uint64_t svc0, uint64_t svc1);
/* the poll returned with the stamps' flags in p: remember the service total at the first sight of each stamp */
void agx_rb_grow_note_stamps(struct agx_rb_grow *g, const struct agx_rb_poll *p, _Bool *ta_noted, _Bool *d3_noted);


/* ---- speed-experiment extension (SPEED.md section 5): option fields, service-mode poll, idle time ---- */
/* The argument of `agxfw render 19 <val>` (one 64-bit value):
 *   bits  7:0  N, repeats (0 = 8, above 64 = 64: as before)
 *   bits 15:8  gap in ms (0..255): the GPU idles for prepare + gap (G1: the wait is after the prepare step, before the pre-kick read-out and the kick)
 *   bit  16    keep mode: repeats 1.. do not rewrite the render target / pre-pass image (the picture is then not judged)
 *   bit  17    service mode: the host service of `rnd_run` runs inside the timed interval (quietly, no 1 ms sleeps)
 *   bit  18    idle-off variant: devctl 0x0a (the firmware's idle power-off) is NOT sent: the reference (section 3.5) gives the opcode and the purpose but no payload / flag layout. The
 *              series header says so (verdict lines "NOT SENT") and prints what the boot word set; the series itself runs unchanged (boot-word route: boot with / without 0x200000)
 *   bit  19    warm-up job: before every timed repeat one full TA + 3D pass of the same staged set (its own prepare, the host service quietly while it runs) brings the GPU up and is
 *              waited for outside the interval; the timed repeat's prepare (target not rewritten, as keep mode) follows, then gap, read-out, clock, kick. A G2 placement of the gap does not exist
 *   bit  20    dynamic Fender gating disabled for the series (S2d; maintainer's approval 2026-11-22 for this one word): before the first repeat GPU window +0xd06030 |= bit 2 (the
 *              power-off path's existing disable step), after the last repeat (also when the series ends early) the word read before is written back; refused with nothing
 *              written when the GPU window is not readable or the GPU is parked off
 *   bits 63:21 reserved, must be 0
 * A value that is only N (0..255, as every earlier use) has gap 0 and no flags: unchanged behaviour. */
#define AGX_RB_OPT_KEEP (1u << 16)
#define AGX_RB_OPT_SVC (1u << 17)
#define AGX_RB_OPT_IDLEOFF (1u << 18)
#define AGX_RB_OPT_WARM (1u << 19)
#define AGX_RB_OPT_FENDER (1u << 20)
struct agx_rb_opt {
    unsigned n;       /* repeats after the clamp */
    int clamped;      /* the N field was above AGX_RB_MAXREP */
    unsigned gap_ms;  /* 0..255 */
    _Bool keep, svc, idleoff, warm, fender;
    _Bool bad;        /* reserved bits set: the command refuses */
};
void agx_rb_opt_decode(uint64_t arg, struct agx_rb_opt *o);

/* The idle time the GPU saw before a kick: previous repeat's 3D stamp (t0_prev + t3d_prev, clock ticks) to this kick (t0). Returns 0 and leaves *out alone when the
 * previous repeat has no 3D stamp or the clock went backwards; 1 and sets *out otherwise. */
int agx_rb_idle_ticks(_Bool prev_3d_seen, uint64_t t0_prev, uint64_t t3d_prev, uint64_t t0, uint64_t *out);

/* Service-mode accounting of one repeat (clock ticks): passes of the service callback, passes that did work, time spent in the callback, the total at the first sight of each stamp */
struct agx_rb_svc {
    unsigned passes, worked;
    uint64_t total, at_ta, at_3d;
};
/* One service pass: returns the amount of work done (0 = nothing) */
typedef unsigned (*agx_rb_svc_fn)(void *ctx);

/* The stamp poll of agx_rb_poll_stamps, but every pass that does not finish the series runs svc(svc_ctx) (the clock is read before and after it: that is the time booked as
 * service). Order per pass: clock, stamp checks, finish / timeout checks, service. There is no sleep. `out` is initialised by the caller (agx_rb_poll_init), `acct` is zeroed here. */
void agx_rb_poll_svc(const volatile uint32_t *stamp, unsigned qta, unsigned q3d, uint32_t want_ta, uint32_t want_3d, agx_rb_clock_fn clk, void *ctx, uint64_t t0,
                     uint64_t timeout_ticks, uint64_t max_polls, agx_rb_svc_fn svc, void *svc_ctx, struct agx_rb_svc *acct, struct agx_rb_poll *out);

/* Little-endian value of n (1..8) bytes at p (the firmware time words are read as bytes: the record pages are not guaranteed aligned for the words' offsets) */
uint64_t agx_rb_le(const uint8_t *p, unsigned n);

#endif
