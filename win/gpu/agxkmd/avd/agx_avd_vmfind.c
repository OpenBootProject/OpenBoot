// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxkmd node 1 (AVD-WDDM.md B1 part 2): the extent lookup of the dart-avd0 mirror over a process's agx_vmap (what UPDATE_PAGE_TABLE mapped, core/agx_m2.h:
 * sorted by va, touching extents that continue each other in va and pa merged). Pure; the caller holds the adapter's mm_mutex. */
#include "agx_avd_mirror.h"
#include "../core/agx_m2.h"

int agx_avd_vmap_find(void *vm, uint64_t va, struct agx_avd_ext *o, uint64_t *next)
{
    const struct agx_vmap *m = vm;
    unsigned lo = 0, hi = m->n;
    while (lo < hi) { /* first extent with va > q */
        unsigned mid = lo + (hi - lo) / 2;
        if (m->e[mid].va <= va)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo > 0 && va - m->e[lo - 1].va < m->e[lo - 1].bytes) {
        o->va = m->e[lo - 1].va;
        o->pa = m->e[lo - 1].pa;
        o->bytes = m->e[lo - 1].bytes;
        return 1;
    }
    *next = lo < m->n ? m->e[lo].va : AGX_AVD_MT_NONE;
    return 0;
}
