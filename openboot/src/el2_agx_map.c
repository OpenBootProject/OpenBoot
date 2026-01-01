/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "el2_agx_map.h"
#include <string.h>
#include "adt.h"
#include "el2_stage2.h"

static bool overlaps(u64 b1, u64 s1, u64 b2, u64 s2)
{
    return b1 < b2 + s2 && b2 < b1 + s1;
}

const char *el2_agx_map_err(int rc)
{
    switch (rc) {
    case EL2_AGX_MAP_OK:
        return "ok";
    case EL2_AGX_MAP_INVAL:
        return "bad range";
    case EL2_AGX_MAP_RANGE:
        return "outside the DRAM window";
    case EL2_AGX_MAP_BLOCK:
        return "TZ or denied carve-out";
    case EL2_AGX_MAP_BUSY:
        return "partial overlap, del first";
    case EL2_AGX_MAP_FULL:
        return "allow list full";
    default:
        return "?";
    }
}

int el2_agx_map_add(struct el2_agx_map *m, u64 base, u64 size, const struct agx_range *blockers, u32 nblockers,
                    const struct tz_deny *deny, u32 ndeny)
{
    u64 end;

    if (!m || !size || (base | size) & (EL2_AGX_MAP_PAGE - 1) || base + size < base)
        return EL2_AGX_MAP_INVAL;
    if (base < EL2_S2_DRAM_BASE || base + size > EL2_S2_DRAM_END)
        return EL2_AGX_MAP_RANGE;
    end = base + size;
    for (u32 i = 0; i < nblockers; i++)
        if (blockers[i].size && overlaps(base, size, blockers[i].base, blockers[i].size))
            return EL2_AGX_MAP_BLOCK;
    for (u32 i = 0; i < ndeny; i++)
        if (!deny[i].allowed && overlaps(base, size, deny[i].base, deny[i].size) &&
            !(deny[i].base >= base && deny[i].base + deny[i].size <= end))
            return EL2_AGX_MAP_BLOCK; /* a deny-set entry may be claimed only whole */
    for (u32 i = 0; i < m->n; i++) {
        if (m->e[i].base == base && m->e[i].size == size)
            return EL2_AGX_MAP_OK; /* idempotent: nothing written */
        if (overlaps(base, size, m->e[i].base, m->e[i].size))
            return EL2_AGX_MAP_BUSY;
    }
    if (m->n >= EL2_AGX_MAP_MAX)
        return EL2_AGX_MAP_FULL;
    m->e[m->n].base = base;
    m->e[m->n].size = size;
    m->n++;
    return EL2_AGX_MAP_OK;
}

int el2_agx_map_del(struct el2_agx_map *m, u64 base, u64 size)
{
    if (!m)
        return EL2_AGX_MAP_INVAL;
    for (u32 i = 0; i < m->n; i++)
        if (m->e[i].base == base && m->e[i].size == size) {
            m->e[i] = m->e[--m->n]; /* order is not part of the contract */
            return EL2_AGX_MAP_OK;
        }
    return EL2_AGX_MAP_INVAL; /* not an exact live entry: nothing revoked */
}

bool el2_agx_map_covers(const struct el2_agx_map *m, u64 base, u64 size)
{
    u64 end;

    if (!m || !size || base + size < base)
        return false;
    end = base + size;
    while (base < end) {
        u64 next = end;
        bool hit = false;

        for (u32 i = 0; i < m->n; i++)
            if (base >= m->e[i].base && base - m->e[i].base < m->e[i].size) {
                u64 e_end = m->e[i].base + m->e[i].size;

                hit = true;
                if (e_end < next)
                    next = e_end;
            }
        if (!hit)
            return false;
        base = next;
    }
    return true;
}

u32 el2_agx_blockers(const struct tz_region *tz, u32 ntz, u64 top, struct agx_range *out, u32 max)
{
    u32 n = 0;

    if (!out)
        return 0;
    for (u32 i = 0; i < ntz && n < max; i++) {
        u64 bb, bs;

        if (tz[i].status != TZ_OK)
            continue;
        out[n].base = tz[i].base;
        out[n].size = tz[i].size;
        out[n].name = "tz";
        n++;
        if (n < max && tz_band(tz[i].base, top, &bb, &bs)) {
            out[n].base = bb;
            out[n].size = bs;
            out[n].name = "tz band";
            n++;
        }
    }
    return n;
}

/* The same 8 {base,size} pairs the reservation planner, the handoff producer and the launch read
 * (uefi_launch.c, edk2_handoff.c produce_agx; enum agx_region order, PROVEN names); AGX_GUEST adds gfx1-data-shared-ro as the ninth (gap 12). */
static const char *const agx_rsv_prop[AGX_RSV_MAX_REGIONS][2] = {
    { "gfx-handoff-base",          "gfx-handoff-size"          },
    { "gfx-shared-region-base",    "gfx-shared-region-size"    },
    { "gfx-shared-l2-region-base", "gfx-shared-l2-region-size" },
    { "gpu-region-base",           "gpu-region-size"           },
    { "gfx-data-base",             "gfx-data-size"             },
    { "gfx-data-shared-ro-base",   "gfx-data-shared-ro-size"   },
    { "gfx-data-shared-rw-base",   "gfx-data-shared-rw-size"   },
    { "gfx1-data-base",            "gfx1-data-size"            },
    { "gfx1-data-shared-ro-base",  "gfx1-data-shared-ro-size"  },
};

const char *el2_agx_region_prop(u32 i, bool size)
{
    return i < EL2_AGX_NREGIONS ? agx_rsv_prop[i][size ? 1 : 0] : NULL;
}

int el2_agx_regions_adt(const void *adt, struct agx_range out[EL2_AGX_NREGIONS], u32 *n)
{
    int sgx;

    if (!n)
        return EL2_AGX_MAP_INVAL;
    *n = 0;
    if (!adt || !out)
        return EL2_AGX_MAP_INVAL;
    sgx = adt_path_offset(adt, "/arm-io/sgx");
    if (sgx < 0)
        return EL2_AGX_MAP_OK;
    for (u32 i = 0; i < EL2_AGX_NREGIONS; i++) {
        u32 lb = 0, ls = 0;
        const u8 *pb = adt_getprop(adt, sgx, agx_rsv_prop[i][0], &lb);
        const u8 *ps = adt_getprop(adt, sgx, agx_rsv_prop[i][1], &ls);
        u64 base = 0, size = 0;
        bool have_base = pb && lb == sizeof base;
        bool have_size = ps && ls == sizeof size;

        if (have_base != have_size)
            return EL2_AGX_MAP_INVAL;
        if (!have_base)
            continue;
        memcpy(&base, pb, sizeof base);
        memcpy(&size, ps, sizeof size);
        if (!size)
            continue;
        out[*n].base = base;
        out[*n].size = size;
        out[*n].name = agx_rsv_prop[i][0];
        (*n)++;
    }
    return EL2_AGX_MAP_OK;
}

u32 el2_agx_carve_list(const struct tz_deny *deny, u32 ndeny, struct agx_range *out, u32 max)
{
    u32 n = 0;

    if (!deny || !out)
        return 0;
    for (u32 i = 0; i < ndeny && n < max; i++) {
        if (deny[i].allowed && memcmp(deny[i].why, "gpu allow", sizeof "gpu allow"))
            continue;
        out[n].base = deny[i].base;
        out[n].size = deny[i].size;
        out[n].name = deny[i].allowed ? "gpu allow" : "carve-out";
        n++;
    }
    return n;
}

int el2_agx_map_fill_adt(struct el2_agx_map *m, const void *adt, const struct agx_range *blockers, u32 nblockers,
                         const struct tz_deny *deny, u32 ndeny, u32 *nreg)
{
    int sgx, rc = EL2_AGX_MAP_OK;
    u32 n = 0;

    if (!m || !nreg)
        return EL2_AGX_MAP_INVAL;
    *nreg = 0;
    m->n = 0;
    if (!adt)
        return EL2_AGX_MAP_INVAL;
    sgx = adt_path_offset(adt, "/arm-io/sgx");
    if (sgx < 0)
        return EL2_AGX_MAP_OK; /* no GPU node: empty allow list, nothing kept */
    for (u32 i = 0; i < EL2_AGX_NREGIONS; i++) {
        u32 lb = 0, ls = 0;
        const u8 *pb = adt_getprop(adt, sgx, agx_rsv_prop[i][0], &lb);
        const u8 *ps = adt_getprop(adt, sgx, agx_rsv_prop[i][1], &ls);
        u64 base = 0, size = 0;
        bool have_base = pb && lb == sizeof base;
        bool have_size = ps && ls == sizeof size;

        if (have_base != have_size)
            return EL2_AGX_MAP_INVAL; /* half a pair is an ADT shape error */
        if (!have_base)
            continue; /* absent region */
        memcpy(&base, pb, sizeof base);
        memcpy(&size, ps, sizeof size);
        if (!base && !size)
            continue;
        rc = el2_agx_map_add(m, base, size, blockers, nblockers, deny, ndeny);
        if (rc != EL2_AGX_MAP_OK)
            return rc; /* the region is not registered; the caller names the failure */
        n++;
    }
    *nreg = n;
    return EL2_AGX_MAP_OK;
}

u32 el2_agx_map_keep(struct tz_deny *deny, u32 ndeny, const struct el2_agx_map *m)
{
    u32 kept = 0;

    if (!deny || !m)
        return 0;
    for (u32 i = 0; i < ndeny; i++) {
        if (deny[i].allowed)
            continue;
        for (u32 k = 0; k < m->n; k++)
            if (overlaps(deny[i].base, deny[i].size, m->e[k].base, m->e[k].size)) {
                if (!el2_agx_map_covers(m, deny[i].base, deny[i].size))
                    break; /* a partial claim keeps nothing (add() refuses it; defence in depth) */
                deny[i].allowed = true;
                memcpy(deny[i].why, "gpu allow", sizeof "gpu allow");
                kept++;
                break;
            }
    }
    return kept;
}
