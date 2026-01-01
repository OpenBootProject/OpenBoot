// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* BURSTFLOOR (K3 of RE-ANSWER-NATIVEPERF-Q3 section 5; NP2-HW: the firmware's own DVFS leaves the GPU at P1 338 MHz, a requester-9 floor of P13 gives 1620 MHz within one tick and 3.4x
 * GPU time, but a constant PerfFloorRt is a hot idle). The burst policy: the floor is raised when a job is submitted and dropped to 0 once no job has been in flight for BurstHoldMs.
 *
 * Knobs (registry / runtime, default 0 = nothing happens, nothing is written, R8): BurstFloor 0..13 = the P-state written to cfg+0xec through the GPUFLOOR writer (agx_gpu_perf_floor_rt:
 * f * 100); BurstHoldMs 0..5000 (0 = AGX_BF_HOLD_DEF). A constant PerfFloorRt != 0 wins: the burst policy then does nothing.
 *
 * Cost model: the submission thread calls agx_bf_job_start() before every job with a blob. While the floor is raised and unchanged that is two loads and no write. The word is written once
 * per burst (RAISE) and once when the queue has been empty for the hold time (DROP), by the submission thread, which waits with a timeout (agx_bf_wait_ms) only while the floor is raised.
 * Pure, header only, integer math, no OS call: the glue (wddm/agx_wddm.c) does the write and the log, the host tests (tests/agxkmd_host/test_burstfloor.c) check the policy. */
#ifndef AGX_BURSTFLOOR_H
#define AGX_BURSTFLOOR_H

#include <stdint.h>

#define AGX_BF_HOLD_DEF 100u /* ms with no job in flight before the floor is dropped */
#define AGX_BF_HOLD_MIN 20u  /* a knob value below is raised to this (a shorter hold is a write per frame gap) */
#define AGX_BF_HOLD_MAX 5000u

enum agx_bf_act { AGX_BF_NONE = 0, AGX_BF_RAISE = 1, AGX_BF_DROP = 2 };

struct agx_bf {
    uint32_t raised;     /* cfg+0xec holds `floor` because of this policy */
    uint32_t floor;      /* the P-state written */
    uint32_t idle_valid; /* idle_ms below is the time the queue ran empty */
    uint64_t idle_ms;
    uint32_t n_raise, n_drop;
};

static inline uint32_t agx_bf_hold(uint32_t knob_ms)
{
    if (knob_ms == 0)
        return AGX_BF_HOLD_DEF;
    return knob_ms < AGX_BF_HOLD_MIN ? AGX_BF_HOLD_MIN : knob_ms > AGX_BF_HOLD_MAX ? AGX_BF_HOLD_MAX : knob_ms;
}

/* A job is about to run. floor = BurstFloor, const_floor = PerfFloorRt (a constant floor wins). RAISE = write floor now. */
static inline unsigned agx_bf_job_start(struct agx_bf *b, uint32_t floor, uint32_t const_floor)
{
    if (b->idle_valid)
        b->idle_valid = 0; /* the queue is not empty any more: the hold starts again at the next empty queue */
    if (floor == 0 || const_floor != 0)
        return AGX_BF_NONE;
    if (b->raised && b->floor == floor)
        return AGX_BF_NONE; /* already there: no write, no cost */
    b->raised = 1;
    b->floor = floor;
    b->n_raise++;
    return AGX_BF_RAISE;
}

/* The queue ran empty (the thread is about to wait). DROP = write 0 now: the hold has run out, or BurstFloor went back to 0, or a constant floor took over (then the glue must NOT write 0). */
static inline unsigned agx_bf_queue_empty(struct agx_bf *b, uint32_t floor, uint32_t hold_knob_ms, uint64_t now_ms)
{
    if (!b->raised)
        return AGX_BF_NONE;
    if (floor == 0 || floor != b->floor) {
        b->raised = 0;
        b->n_drop++;
        return AGX_BF_DROP;
    }
    if (!b->idle_valid) {
        b->idle_valid = 1;
        b->idle_ms = now_ms;
        return AGX_BF_NONE;
    }
    if (now_ms - b->idle_ms >= agx_bf_hold(hold_knob_ms)) {
        b->raised = 0;
        b->n_drop++;
        return AGX_BF_DROP;
    }
    return AGX_BF_NONE;
}

/* How long the thread may sleep with an empty queue: 0 = no timeout (nothing raised), else the ms left of the hold (at least 1). */
static inline uint32_t agx_bf_wait_ms(const struct agx_bf *b, uint32_t hold_knob_ms, uint64_t now_ms)
{
    uint32_t hold = agx_bf_hold(hold_knob_ms);
    uint64_t el;

    if (!b->raised)
        return 0;
    if (!b->idle_valid)
        return hold;
    el = now_ms - b->idle_ms;
    return el >= hold ? 1u : (uint32_t)(hold - el);
}

#endif
