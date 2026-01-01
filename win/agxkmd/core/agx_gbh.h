// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GPU-busy hint of the memory floor (R29(b), maintainer 2026-12-02; EL2 side: openboot/src/memdvfs.h MEMDVFS_GPU_*, hypercall EL2_HVC_FID_GPU_BUSY 0xC6000008, ABI-NUMBERS.md hvc row).
 *
 * The OpenBoot monitor keeps the memory / fabric floor of the PMC (CLPC word 0x286704000) from the vCPUs it sees running. A GPU job that runs while every vCPU sleeps in a completion wait
 * (CompletionMode 1) or while the submitting thread sits on an M core is invisible to it. This KMD tells it: BUSY when the submission thread starts a job, refreshed at most every
 * AGX_GBH_REFRESH_MS while it goes on, IDLE when the queue ran empty. EL2 holds the busy floor while the hint holds, releases it 100-200 ms after IDLE, and ignores a BUSY that is not
 * refreshed for 2 s (a dead KMD cannot pin the floor).
 *
 * Opt-in: registry / runtime knob GpuBusyHint, default 0 = no hypercall is ever made and nothing else in the KMD changes. Pure, header only (no OS call): the glue (agx_wddm.c) sends the op. */
#ifndef AGX_GBH_H
#define AGX_GBH_H

#include <stdint.h>

#define AGX_EL2_GPU_BUSY_FID 0xC6000008u /* openboot/src/el2_guest_cfg.h EL2_HVC_FID_GPU_BUSY */
#define AGX_EL2_GPU_BUSY_OP_PROBE 0u     /* x0 = the call's version (1); NOT_SUPPORTED (-1) from a monitor without MEMDVFS_GPU */
#define AGX_EL2_GPU_BUSY_OP_BUSY 1u
#define AGX_EL2_GPU_BUSY_OP_IDLE 2u
#define AGX_GBH_REFRESH_MS 500u /* well under the monitor's 2000 ms staleness */

enum agx_gbh_send { AGX_GBH_NONE = 0, AGX_GBH_SEND_BUSY = AGX_EL2_GPU_BUSY_OP_BUSY, AGX_GBH_SEND_IDLE = AGX_EL2_GPU_BUSY_OP_IDLE };

struct agx_gbh {
    uint32_t busy;    /* the monitor believes BUSY */
    uint64_t last_ms; /* when the last BUSY was sent */
    uint32_t n_busy, n_idle;
};

/* A job is about to run: send BUSY when the monitor does not hold one, or when the last one is AGX_GBH_REFRESH_MS old. */
static inline unsigned agx_gbh_job_start(struct agx_gbh *g, uint64_t now_ms)
{
    if (g->busy && now_ms - g->last_ms < AGX_GBH_REFRESH_MS)
        return AGX_GBH_NONE;
    g->busy = 1;
    g->last_ms = now_ms;
    g->n_busy++;
    return AGX_GBH_SEND_BUSY;
}

/* The submission queue ran empty (or the thread ends): send IDLE once after a BUSY. */
static inline unsigned agx_gbh_queue_empty(struct agx_gbh *g)
{
    if (!g->busy)
        return AGX_GBH_NONE;
    g->busy = 0;
    g->n_idle++;
    return AGX_GBH_SEND_IDLE;
}

/* The probe answer: a usable monitor answers the version (1..0xff); NOT_SUPPORTED (-1), 0 or anything else means no such call. */
static inline int agx_gbh_probe_ok(uint64_t x0)
{
    return x0 != 0 && x0 != (uint64_t)-1 && x0 < 0x100;
}

#endif
