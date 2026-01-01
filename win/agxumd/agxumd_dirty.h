// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_dirty.h - INTEGRATION.md 029 (PERF.md item 3, render cache scope): the GPU memory of this process the CPU may have written since the last render submission.
 * Every CPU view of GPU memory in the UMD comes from agx_kmt_lock (the generators' pools, uploads, copies, the application's Map of a heap), so the kmt records each lock here: the allocation's range is
 * dirty from its lock until the next take, and stays dirty at every take while it is locked (a persistent Map). agx_dirty_take hands the ranges to the render blob's table (agx_submit_add_ranges) and
 * forgets what is no longer locked. Header-only: the Windows kmt and the fake share it. A table that overflowed refuses every take from then on (the blob then carries no table: the full clean). */
#ifndef AGXUMD_DIRTY_H
#define AGXUMD_DIRTY_H
#include <stdint.h>
#include <string.h>

#define AGX_DIRTY_MAX 256u

#define AGX_DEFER_MAX 16u

typedef struct agx_dirty {
    struct { uint64_t va, size; uint32_t locks; uint32_t dirty; } e[AGX_DIRTY_MAX];
    uint32_t n;
    int overflow;
    /* PERF.md section 8 (RenderDefer): GPU-written ranges whose invalidate the KMD keeps for the settle escape (AGX_SUBMIT_FLAGS_INVAL_DEFER); a CPU view that overlaps one settles first */
    struct { uint64_t va, size; } pend[AGX_DEFER_MAX];
    uint32_t npend;
    int settle_state;              /* 0 not probed, 1 the KMD knows the settle escape, -1 it does not */
    uint32_t settles;              /* settle escapes sent */
} agx_dirty;

/* PERF.md section 8: [va, va + size) overlaps a pending (deferred-invalidate) range */
static inline int agx_dirty_pend_hit(const agx_dirty *d, uint64_t va, uint64_t size)
{
    for (uint32_t i = 0; d && i < d->npend; i++)
        if (va < d->pend[i].va + d->pend[i].size && d->pend[i].va < va + size)
            return 1;
    return 0;
}

/* PERF.md section 8: a range the job will leave with its invalidate deferred; 0, or -1 (full: the caller does not defer) */
static inline int agx_dirty_pend_add(agx_dirty *d, uint64_t va, uint64_t size)
{
    uint32_t i;

    if (!d || !size)
        return -1;
    for (i = 0; i < d->npend; i++)
        if (d->pend[i].va == va && d->pend[i].size == size)
            return 0;
    if (d->npend == AGX_DEFER_MAX)
        return -1;
    d->pend[d->npend].va = va;
    d->pend[d->npend].size = size;
    d->npend++;
    return 0;
}

/* PERF.md section 8: some range the CPU holds locked now (a persistent Map) overlaps [va, va + size): its invalidate must not wait */
static inline int agx_dirty_locked_hit(const agx_dirty *d, uint64_t va, uint64_t size)
{
    for (uint32_t i = 0; d && i < d->n; i++)
        if (d->e[i].locks && va < d->e[i].va + d->e[i].size && d->e[i].va < va + size)
            return 1;
    return 0;
}

static inline int agx_dirty_find(const agx_dirty *d, uint64_t va, uint64_t size)
{
    for (uint32_t i = 0; i < d->n; i++)
        if (d->e[i].va == va && d->e[i].size == size)
            return (int)i;
    return -1;
}

static inline void agx_dirty_lock(agx_dirty *d, uint64_t va, uint64_t size)
{
    int i;

    if (!d || size == 0)
        return;
    i = agx_dirty_find(d, va, size);
    if (i < 0) {
        if (d->n == AGX_DIRTY_MAX) {
            d->overflow = 1;
            return;
        }
        i = (int)d->n++;
        d->e[i].va = va;
        d->e[i].size = size;
        d->e[i].locks = 0;
    }
    d->e[i].locks++;
    d->e[i].dirty = 1;
}

static inline void agx_dirty_unlock(agx_dirty *d, uint64_t va, uint64_t size)
{
    int i = d ? agx_dirty_find(d, va, size) : -1;

    if (i >= 0 && d->e[i].locks)
        d->e[i].locks--;
}

/* the allocation is gone: its lock count no longer matters (a later allocation at the same VA starts clean in the table, its own lock marks it) */
static inline void agx_dirty_forget(agx_dirty *d, uint64_t va, uint64_t size)
{
    int i = d ? agx_dirty_find(d, va, size) : -1;

    if (i >= 0)
        d->e[i] = d->e[--d->n];
}

/* PERF.md section 7: ranges a take handed out that no submission cleaned after all (the submission failed before it reached the kernel): dirty again until the next take */
static inline void agx_dirty_readd(agx_dirty *d, uint64_t va, uint64_t size)
{
    int i;

    if (!d || size == 0)
        return;
    i = agx_dirty_find(d, va, size);
    if (i < 0) {
        if (d->n == AGX_DIRTY_MAX) {
            d->overflow = 1;
            return;
        }
        i = (int)d->n++;
        d->e[i].va = va;
        d->e[i].size = size;
        d->e[i].locks = 0;
    }
    d->e[i].dirty = 1;
}

/* the dirty and the locked ranges, sorted, touching / overlapping ones joined, then the closest neighbours joined until at most cap remain (a joined gap holds memory the clean covers needlessly, never
 * less than needed). Returns the count (more than cap: the ranges did not fit, the caller sends no table), or -1 after an overflow. Forgets the unlocked ranges; a locked one stays dirty (reported once more after its unlock). */
static inline int agx_dirty_take(agx_dirty *d, uint64_t *va, uint64_t *size, uint32_t cap)
{
    uint32_t n = 0, i, j;

    if (!d || d->overflow || cap == 0)
        return -1;
    for (i = 0; i < d->n; i++)
        if (d->e[i].dirty || d->e[i].locks) {
            uint64_t v = d->e[i].va, s = d->e[i].size;

            for (j = n; j > 0 && va[j - 1] > v; j--) {        /* insertion sort by va (n is small); va / size have room for d->n entries: the caller passes AGX_DIRTY_MAX */
                va[j] = va[j - 1];
                size[j] = size[j - 1];
            }
            va[j] = v;
            size[j] = s;
            n++;
        }
    for (i = 0, j = 0; i < n; i++) {                           /* join touching / overlapping */
        if (j && va[i] <= va[j - 1] + size[j - 1]) {
            const uint64_t e = va[i] + size[i];

            if (e > va[j - 1] + size[j - 1])
                size[j - 1] = e - va[j - 1];
            continue;
        }
        va[j] = va[i];
        size[j] = size[i];
        j++;
    }
    n = j;
    while (n > cap) {                                          /* join the pair with the smallest gap */
        uint32_t best = 0;

        for (i = 1; i + 1 < n; i++)
            if (va[i + 1] - (va[i] + size[i]) < va[best + 1] - (va[best] + size[best]))
                best = i;
        if (va[best + 1] + size[best + 1] - va[best] > 0xffffffffull)
            break;                                             /* a range of the table holds 32 bits of size: the caller sees n > cap and sends no table */
        size[best] = va[best + 1] + size[best + 1] - va[best];
        memmove(&va[best + 1], &va[best + 2], (n - best - 2) * sizeof va[0]);
        memmove(&size[best + 1], &size[best + 2], (n - best - 2) * sizeof size[0]);
        n--;
    }
    for (i = 0; i < n; i++)
        if (size[i] > 0xffffffffull)
            n = cap + 1;
    for (i = 0; i < d->n;) {
        if (!d->e[i].locks) {
            d->e[i] = d->e[--d->n];
            continue;
        }
        i++;                       /* still locked: the CPU may write it after this take as well, so it stays dirty until a take after its unlock */
    }
    return (int)n;
}
#endif
