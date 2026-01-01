/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The EL2 sampling profiler of guest PCs (`monitor prof`, OB_PROF=1 builds; design: the research notes section Q3). Shared by the main image
 * (EL2, the writer of the samples) and the debug core (the monitor, the reader and the control), so it holds only the layout and pure inline helpers.
 *
 * Off (the default, armed == 0): the tick runs at its 10 ms period and takes no sample; no exit path is touched at all.
 * Armed: every vCPU in `mask` re-arms its CNTHP tick at 1/hz with a few percent of random jitter, takes one sample per tick and still runs the 10 ms
 * service work only when its 10 ms deadline is due. A sample is kept when the guest was at EL0 (or at any EL with EL2_PROF_F_ALL_EL), and with
 * EL2_PROF_F_TTBR only when TTBR0_EL1's base matches ttbr_match. Nothing is written to the guest: the sample reads the trap frame, TTBR0/TCR, and with
 * EL2_PROF_F_INSN the instruction words around the PC through the guest's own stage 1 (AT S1E1R, PAR_EL1 put back).
 *
 * The ring: one block of ring_bytes in OpenBoot's heap below the guest's window (reserved by uefi_prepare, never guest RAM), records of `stride`
 * bytes. head counts the claimed slots; a claim at or past cap is an overrun, counted by head itself (overruns = head - cap). The ring is not a
 * circle: a run keeps its first cap samples, the dump of a stopped run is exactly what was kept.
 *
 * Hand-over between the debug core and the vCPUs (both cacheable, the debug core runs with the main image's tables):
 *   start (debug core, armed == 0 and busy == 0): stride, cap, hz, mask, flags, ttbr_match, the per-vCPU rows zeroed, head = 0, gen + 1, armed = 1.
 *   sample (vCPU): armed (acquire); busy + 1 (seq_cst); armed again: 0 -> busy - 1 and no sample; else claim head, write the record, busy - 1 (release).
 *   stop (debug core): armed = 0 (seq_cst), then wait for busy == 0: a vCPU that saw armed after its busy increment has finished its record.
 * A per-vCPU row is written by its own vCPU only (and zeroed by start while nothing samples); the reader tolerates a torn counter.
 */
#ifndef EL2_PROF_H
#define EL2_PROF_H

#include "types.h"

#define EL2_PROF_MAGIC      0x31464f5250324c45ULL /* "EL2PROF1" */
#define EL2_PROF_CPUS       32                    /* MAX_CPUS */
#define EL2_PROF_HZ_MIN     100
#define EL2_PROF_HZ_MAX     10000
#define EL2_PROF_HZ_DEFAULT 1000
#define EL2_PROF_REC_BASE   32 /* pc, lr, ttbr0, t, vcpu, el, flags */
#define EL2_PROF_REC_INSN   64 /* and the words at pc-8 .. pc+20 */
#define EL2_PROF_INSN_WORDS 8
#define EL2_PROF_INSN_FIRST 2 /* insn[2] is the word at pc */

/* struct el2_prof.flags */
#define EL2_PROF_F_ALL_EL 1u /* keep EL1 samples too (tagged by rec.el) */
#define EL2_PROF_F_INSN   2u /* 64-byte records with the instruction words */
#define EL2_PROF_F_TTBR   4u /* keep only samples whose TTBR0_EL1 base matches ttbr_match */

/* struct el2_prof_rec.flags */
#define EL2_PROF_RF_AARCH32 1u /* SPSR.M[4]: the guest was in AArch32 */
#define EL2_PROF_RF_INSN    2u /* insn[] was read (a word that did not translate is 0) */

#define EL2_PROF_TTBR_BADDR 0x0000fffffffffffeULL /* TTBR0_EL1 bits 47:1 */
#define EL2_PROF_TTBR_ASID(t) ((u32)((t) >> 48))

/* One sample. t is CNTPCT >> 8 (wraps after 12.7 h at 24 MHz; the host takes differences modulo 2^32). */
struct el2_prof_rec {
    u64 pc, lr, ttbr0;
    u32 t;
    u16 vcpu;
    u8 el, flags;
    u32 insn[EL2_PROF_INSN_WORDS];
};
_Static_assert(sizeof(struct el2_prof_rec) == EL2_PROF_REC_INSN, "record layout (tools/prof/prof.py reads it)");

/* Per vCPU, written by that vCPU's core while armed: ticks of the profiling tick, the EL they found, the ones kept, the ones the TTBR filter dropped,
 * and the guest's TCR_EL1 at the first kept sample (what `prof page` walks with). */
struct el2_prof_cpu {
    u64 ticks, el0, el1, kept, filtered, tcr;
};

struct el2_prof {
    u64 magic;
    u64 ring, ring_bytes; /* main core, at uefi_prepare */
    /* control: the debug core writes these while armed == 0 */
    u32 armed, gen;
    u32 hz, flags;
    u64 mask, ttbr_match;
    u32 stride, cap;
    /* the vCPUs */
    u64 head;
    u32 busy, pad;
    struct el2_prof_cpu cpu[EL2_PROF_CPUS];
};

/* The slot of claim number `idx`, or -1 for an overrun. */
static inline s64 el2_prof_slot(u64 idx, u32 cap)
{
    return idx < cap ? (s64)idx : -1;
}

/* Samples kept and lost by a run whose head is `head`. */
static inline u64 el2_prof_kept(u64 head, u32 cap)
{
    return head < cap ? head : cap;
}

static inline u64 el2_prof_overrun(u64 head, u32 cap)
{
    return head > cap ? head - cap : 0;
}

/* The records a ring of `bytes` holds at `stride`. */
static inline u32 el2_prof_cap(u64 bytes, u32 stride)
{
    u64 n = stride ? bytes / stride : 0;

    return n > 0xffffffffu ? 0xffffffffu : (u32)n;
}

/* xorshift32; a zero state is moved off zero */
static inline u32 el2_prof_rand(u32 *s)
{
    u32 x = *s ? *s : 0x9e3779b9u;

    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

/* One profiling period of `freq` counter ticks per second at `hz`, with jitter in [-period/16, +period/16]; r is a random word. Never below 1. */
static inline u64 el2_prof_period(u64 freq, u32 hz, u32 r)
{
    u64 p = freq / (hz ? hz : 1), j = p / 16;

    if (!p)
        return 1;
    return p - j + (j ? r % (2 * j + 1) : 0);
}

/*
 * The tick scheduling of a vCPU while profiling: the tick fired at cval, the counter reads now, the next profiling period is `period` and the 10 ms
 * service work is due at *due (0: not set). Returns true when the service work runs on this tick (and moves *due one service period on, drift-free
 * like the plain tick, or from cval when it fell behind); *next is the next deadline: cval + period, or now + period once the tick is late by more
 * than a period (missed ticks are skipped, never replayed as a burst).
 */
static inline bool el2_prof_schedule(u64 cval, u64 now, u64 period, u64 service, u64 *due, u64 *next)
{
    bool svc = !*due || cval >= *due;

    if (svc) {
        *due = *due ? *due + service : cval + service;
        if (*due <= cval)
            *due = cval + service;
    }
    *next = cval + period > now ? cval + period : now + period;
    return svc;
}

#ifndef DBG_HOST
struct el2_frame;
extern struct el2_prof el2_prof;
/* OB_PROF builds (el2_prof.c). Reserve (once, reused by a later prepare) the ring below the window and publish the block in the mailbox: 0 or -ENOMEM. */
int el2_prof_reserve(u64 win_base);
/* The tick hook: false when this tick only sampled (*next is the deadline to program and the service work is skipped); true when the service
 * work runs, with *next the deadline to program at its end. */
bool el2_prof_tick(u32 idx, const struct el2_frame *f, u64 cval, u64 now, u64 service, u64 *next);
#endif

#endif
