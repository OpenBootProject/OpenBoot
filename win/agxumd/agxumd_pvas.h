// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_pvas.h - P9HANG round 19: the GPU VA ranges of EVERY device of this process (the process VA set).
 *
 * The GPU VA space is per process: dwm runs two or three D3D11 devices, each with its own agx_kmt, and the generator's layout puts every device's pools at the same fixed VAs (the low window alias,
 * USC / CONST / ETAB at 2^40, RT_VA, the pools behind the targets flush below the swapchain window).  The per-device tables (rmap, pmap, keep) never saw the other device, and VidMm maps a fixed
 * BaseAddress over a live mapping without an error (D3D11-PATH D.9): run 167 had device B's 384x384 target at 0x10000080000 over device A's live primary there (the hole it left at its free = the
 * why-7 refusals, "target 10000080000+1e08000 MISSING") and device B's 1024x1024 GPU-only target over device A's primary 19 at 0x10009000000.
 *
 * The rule this table enforces for a fixed request of owner o over [base, end):
 *   - another owner's resource (an application allocation, an opened one, or any allocation at a VA VidMm chose): TAKEN (the caller has its fallbacks: the swapchain window, a VidMm VA, POOLFIX);
 *   - another owner's internal fixed pool that is PARKED (its pass is done, it sits in the maintainer's keep cache): EVICT (freed first, as keep_free_overlap does for the maintainer's own);
 *   - another owner's internal fixed pool that is LIVE (a placed pass): BUSY for a pool request (the caller asks the owner to release its finished pass and asks again), TAKEN for a resource.
 * Own entries are left to the maintainer's existing tables.  Header-only: the Windows kmt and the host test use it.  Ranges are whole 64 KB pages, the low window at its alias. */
#ifndef AGXUMD_PVAS_H
#define AGXUMD_PVAS_H
#include <stdint.h>

#define AGX_PVAS_MAX 2048u

enum { AGX_PVAS_RES = 1, AGX_PVAS_POOL = 2 };
enum { AGX_PVAS_FREE = 0, AGX_PVAS_EVICT = 1, AGX_PVAS_BUSY = 2, AGX_PVAS_TAKEN = 3 };

typedef struct agx_pvas {
    struct { const void *owner; uint64_t handle, base, end; uint8_t kind, parked; } e[AGX_PVAS_MAX];
    uint32_t n;
    uint32_t overflow;
} agx_pvas;

static inline int agx_pvas_add(agx_pvas *p, const void *owner, uint64_t handle, uint64_t base, uint64_t end, int kind)
{
    if (!p || !handle || end <= base)
        return -1;
    if (p->n == AGX_PVAS_MAX) {
        p->overflow++;
        return -1;
    }
    p->e[p->n].owner = owner;
    p->e[p->n].handle = handle;
    p->e[p->n].base = base;
    p->e[p->n].end = end;
    p->e[p->n].kind = (uint8_t)kind;
    p->e[p->n].parked = 0;
    p->n++;
    return 0;
}

static inline void agx_pvas_del(agx_pvas *p, const void *owner, uint64_t handle)
{
    uint32_t i = 0;

    while (p && handle && i < p->n)
        if (p->e[i].owner == owner && p->e[i].handle == handle)
            p->e[i] = p->e[--p->n];
        else
            i++;
}

static inline void agx_pvas_park(agx_pvas *p, const void *owner, uint64_t handle, int parked)
{
    for (uint32_t i = 0; p && i < p->n; i++)
        if (p->e[i].owner == owner && p->e[i].handle == handle)
            p->e[i].parked = (uint8_t)(parked != 0);
}

/* the verdict for a fixed request of `owner` over [base, end); *hit = the index of the deciding entry (the first EVICT / BUSY / TAKEN one, TAKEN winning), -1 for FREE */
static inline int agx_pvas_verdict(const agx_pvas *p, const void *owner, uint64_t base, uint64_t end, int is_pool, int *hit)
{
    int v = AGX_PVAS_FREE, h = -1;

    for (uint32_t i = 0; p && i < p->n; i++) {
        int w;

        if (p->e[i].owner == owner || !(base < p->e[i].end && p->e[i].base < end))
            continue;
        if (p->e[i].kind == AGX_PVAS_RES)
            w = AGX_PVAS_TAKEN;
        else if (p->e[i].parked)
            w = AGX_PVAS_EVICT;
        else
            w = is_pool ? AGX_PVAS_BUSY : AGX_PVAS_TAKEN;
        if (w > v) {
            v = w;
            h = (int)i;
        }
    }
    if (hit)
        *hit = h;
    return v;
}

/* another owner's RESOURCE meets [base, end) (agx_kmt_va_taken / va_resource: the layout-VA, swapchain-window and POOLFIX tests) */
static inline int agx_pvas_other_res(const agx_pvas *p, const void *owner, uint64_t base, uint64_t end)
{
    for (uint32_t i = 0; p && i < p->n; i++)
        if (p->e[i].owner != owner && p->e[i].kind == AGX_PVAS_RES && base < p->e[i].end && p->e[i].base < end)
            return 1;
    return 0;
}

#endif
