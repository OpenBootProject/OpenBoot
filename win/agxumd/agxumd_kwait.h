// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_kwait.h - the completion wait of one submission (COMPLETION-IRQ.md section 7), portable (no Windows headers: the Windows side supplies the ops, the host tests a fake).
 *
 * The truth of completion stays the KMD's completion word (*word >= nsub, written before the KMD tells dxgkrnl DMA_COMPLETED). The kernel wait only replaces the spin that waited for it: after the
 * submission the UMD queues a signal of the context's monitored fence (value = the context's submission count; dxgkrnl signals it when the fence of that submission completed) and sleeps on it
 * (D3DKMTWaitForSynchronizationObjectFromCpu through the runtime's callback, with an event and a timeout, never an unbounded wait). A fence that does not fire although the word is already
 * there, a failing signal or wait, switch the kernel wait off for the process (the old spin takes over). */
#ifndef AGXUMD_KWAIT_H
#define AGXUMD_KWAIT_H

#include <stdint.h>

#define AGX_KWAIT_TIMEOUT_MS 2000u   /* one kernel wait; the spin below then keeps looking until the 10 s bound */
#define AGX_KWAIT_BROKEN_MAX 2u      /* kernel waits that timed out with the word already there, before the kernel wait is dropped */
#define AGX_KWAIT_FENCE_GRACE_MS 50u /* the fence passed but the word is not there: the KMD writes the word before DMA_COMPLETED, so only a short visibility grace, not the 10 s bound
                                      * (D3D11-SUBMIT-PRESENT.md: a removed device makes the runtime skip pfnSubmitCommandCb and dxgkrnl signal the fence; the job never reached agxkmd) */

#define AGX_KWAIT_SPIN_ROUNDS 2000u  /* plain reads of the word first: a few microseconds */
#define AGX_KWAIT_YIELD_ROUNDS 64u   /* then at most this many SwitchToThread calls (each returns at once on an idle core: a spin), then Sleep(1) only */

struct agx_kwait_ops {
    void *ctx;
    int (*signal)(void *ctx, uint64_t value);               /* queue the fence signal behind the submission; 0 = ok */
    int (*wait)(void *ctx, uint64_t value, uint32_t ms);    /* 1 = the fence reached value, 0 = timeout, < 0 = error */
    uint64_t (*now_ms)(void *ctx);
    void (*yield)(void *ctx);                               /* SwitchToThread */
    void (*sleep1)(void *ctx);                              /* Sleep(1) */
};

struct agx_kwait {
    int enabled;          /* 0 = the spin only (env / registry switch, no fence, or dropped after a failure) */
    unsigned broken;
    unsigned kernel_waits, kernel_hits, spin_rounds_total; /* counters for the log line */
};

/* returns 1 when *word reached nsub within the 10 s bound, else 0. fence_value is the value the signal carries (the context's submission count). *how: 0 spin only, 1 kernel wait satisfied it, 2 kernel wait
 * tried and the spin finished, 3 the fence was signalled but the word stayed below nsub through AGX_KWAIT_FENCE_GRACE_MS (dxgkrnl completed the submission without agxkmd: returns 0 at once) */
static inline int agx_kwait_complete(struct agx_kwait *w, const struct agx_kwait_ops *o, volatile const uint64_t *word, uint64_t nsub, uint64_t fence_value, int *how)
{
    uint64_t t0 = o->now_ms(o->ctx);
    uint64_t bound = 10000;
    unsigned spins = 0;

    *how = 0;
    if (*word >= nsub)
        return 1;
    if (w->enabled && o->signal != NULL && o->wait != NULL) {
        int r;

        if (o->signal(o->ctx, fence_value) != 0) {
            w->enabled = 0;
        } else {
            r = o->wait(o->ctx, fence_value, AGX_KWAIT_TIMEOUT_MS);
            w->kernel_waits++;
            *how = 2;
            if (r > 0) {
                w->kernel_hits++;
                if (*word >= nsub)
                    *how = 1;
                else {
                    bound = AGX_KWAIT_FENCE_GRACE_MS;
                    t0 = o->now_ms(o->ctx);
                }
            } else if (r < 0) {
                w->enabled = 0;
            } else if (*word >= nsub && ++w->broken >= AGX_KWAIT_BROKEN_MAX) {
                w->enabled = 0; /* the job is done and the fence never fired: dxgkrnl does not signal it for us */
            }
        }
    }
    while (*word < nsub) {
        if (++spins < AGX_KWAIT_SPIN_ROUNDS)
            continue;
        if (o->now_ms(o->ctx) - t0 >= bound)
            break;
        /* CPUBURN.md: SwitchToThread returns at once when no other thread is ready, so the old 100k yield rounds were a busy wait that kept a vCPU at 100% per waiting thread (028 chose them
         * because Sleep(1) sleeps a whole clock tick). A few yields for a job that is just finishing, then the thread blocks in 1 ms sleeps until the word or the bound */
        if (spins < AGX_KWAIT_SPIN_ROUNDS + AGX_KWAIT_YIELD_ROUNDS)
            o->yield(o->ctx);
        else
            o->sleep1(o->ctx);
    }
    w->spin_rounds_total += spins;
    if (*word < nsub && bound == AGX_KWAIT_FENCE_GRACE_MS)
        *how = 3;
    return *word >= nsub;
}

#endif
