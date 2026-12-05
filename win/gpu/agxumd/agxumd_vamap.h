// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_vamap.h - D3D11-PATH D.9: the GPU VA ranges this device's resources are mapped at (application heaps and opened shared allocations), so that a fixed-VA request over a live one is
 * refused by the UMD itself.  VidMm does NOT refuse it: on the M5 (079d) pfnMapGpuVirtualAddressCb with a BaseAddress inside a live mapping of another allocation returned E_PENDING and remapped
 * the range, so the second render target of a scene (the DWM compose offscreen target) and the first one shared VA 0x10000080000, and the generator then saw a pass sampling "its own render target".
 * agxumd_kmt.h promised AGX_KMT_E_FAIL for such a request (the fake kmt always did); the Windows kmt now keeps that promise through this table.  Header-only: the Windows kmt and the host tests use it.
 * Ranges are whole 64 KB pages (agx_vidmm_range) as VidMm maps them. */
#ifndef AGXUMD_VAMAP_H
#define AGXUMD_VAMAP_H
#include <stdint.h>
#include <string.h>

#define AGX_VAMAP_MAX 512u

typedef struct agx_vamap {
    struct { uint64_t handle, base, end; } e[AGX_VAMAP_MAX];
    uint32_t n;
    uint32_t overflow;             /* adds that found the table full (the range is then not guarded: logged by the caller) */
} agx_vamap;

/* the live entry whose range meets [base, end), or -1 */
static inline int agx_vamap_hit(const agx_vamap *m, uint64_t base, uint64_t end)
{
    for (uint32_t i = 0; m && i < m->n; i++)
        if (base < m->e[i].end && m->e[i].base < end)
            return (int)i;
    return -1;
}

/* the entry of allocation `handle`, or -1 */
static inline int agx_vamap_hit_handle(const agx_vamap *m, uint64_t handle)
{
    for (uint32_t i = 0; m && handle && i < m->n; i++)
        if (m->e[i].handle == handle)
            return (int)i;
    return -1;
}

/* records [base, end) of allocation `handle`; 0, or -1 when the table is full */
static inline int agx_vamap_add(agx_vamap *m, uint64_t handle, uint64_t base, uint64_t end)
{
    if (!m || !handle || end <= base)
        return -1;
    if (m->n == AGX_VAMAP_MAX) {
        m->overflow++;
        return -1;
    }
    m->e[m->n].handle = handle;
    m->e[m->n].base = base;
    m->e[m->n].end = end;
    m->n++;
    return 0;
}

/* forgets every range of `handle`; the number removed */
static inline uint32_t agx_vamap_del(agx_vamap *m, uint64_t handle)
{
    uint32_t i = 0, k = 0;

    if (!m || !handle)
        return 0;
    while (i < m->n)
        if (m->e[i].handle == handle) {
            m->e[i] = m->e[m->n - 1];
            m->n--;
            k++;
        } else {
            i++;
        }
    return k;
}

#endif
