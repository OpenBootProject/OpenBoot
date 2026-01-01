/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* AGX GFX DRAM reservation planner (agx_reserve.h). Pure: no memory functions at all. */

#include "agx_reserve.h"

static bool wraps(const struct agx_range *r)
{
    return r->base + r->size < r->base;
}

static bool overlaps(const struct agx_range *a, const struct agx_range *b)
{
    return a->base < b->base + b->size && b->base < a->base + a->size; /* both checked non-wrapping by the caller */
}

static const char *nm(const char *s, const char *fallback)
{
    return s ? s : fallback;
}

static int fail(struct agx_rsv_plan *p, int err, const char *region, const char *owner)
{
    p->n = 0;
    for (u32 i = 0; i < AGX_RSV_MAX_REGIONS; i++)
        p->out[i] = (struct agx_range){ 0, 0, 0 };
    p->bad_region = region;
    p->bad_owner = owner;
    p->err = err;
    return err;
}

int agx_plan_reserve(const struct agx_range regions[AGX_RSV_DRAM_REGIONS], const struct agx_range *busy, u32 nbusy,
                     struct agx_rsv_plan *p)
{
    return agx_plan_reserve_n(regions, AGX_RSV_DRAM_REGIONS, busy, nbusy, p);
}

int agx_plan_reserve_n(const struct agx_range *regions, u32 nregions, const struct agx_range *busy, u32 nbusy, struct agx_rsv_plan *p)
{
    if (!p)
        return AGX_RSV_RANGE;
    p->n = 0;
    p->bad_region = p->bad_owner = 0;
    p->err = AGX_RSV_OK;
    if (!regions || (nbusy && !busy) || nregions > AGX_RSV_MAX_REGIONS)
        return fail(p, AGX_RSV_RANGE, 0, 0);

    for (u32 j = 0; j < nbusy; j++)
        if (busy[j].size && wraps(&busy[j]))
            return fail(p, AGX_RSV_RANGE, 0, nm(busy[j].name, "?"));

    for (u32 i = 0; i < nregions; i++) {
        const struct agx_range *r = &regions[i];
        if (!r->size)
            continue;
        const char *rn = nm(r->name, "?");
        if ((r->base & (AGX_RSV_PAGE - 1)) || (r->size & (AGX_RSV_PAGE - 1)))
            return fail(p, AGX_RSV_ALIGN, rn, 0);
        if (wraps(r))
            return fail(p, AGX_RSV_RANGE, rn, 0);
        for (u32 j = 0; j < nbusy; j++)
            if (busy[j].size && overlaps(r, &busy[j]))
                return fail(p, AGX_RSV_OVERLAP, rn, nm(busy[j].name, "?"));
        /* against the earlier present regions; the later ones meet this one in their own pass. A later region with a bad
         * alignment or a wrap is reported on its own turn. */
        for (u32 k = 0; k < i; k++)
            if (regions[k].size && overlaps(r, &regions[k]))
                return fail(p, AGX_RSV_OVERLAP, rn, nm(regions[k].name, "?"));
        p->out[p->n] = *r;
        p->out[p->n].name = rn;
        p->n++;
    }
    return AGX_RSV_OK;
}

struct sbuf {
    char *b;
    u32 cap, n;
};

static void put(struct sbuf *s, const char *t)
{
    for (; *t; t++)
        if (s->n + 1 < s->cap)
            s->b[s->n++] = *t;
}

u32 agx_rsv_describe(const struct agx_rsv_plan *p, char *buf, u32 cap)
{
    if (!buf || !cap)
        return 0;
    buf[0] = 0;
    if (!p || p->err == AGX_RSV_OK)
        return 0;
    struct sbuf s = { buf, cap, 0 };
    if (p->err == AGX_RSV_RANGE && !p->bad_region) {
        put(&s, "agx: busy ");
        put(&s, nm(p->bad_owner, "?"));
        put(&s, " wraps");
    } else {
        put(&s, "agx: region ");
        put(&s, nm(p->bad_region, "?"));
        if (p->err == AGX_RSV_OVERLAP) {
            put(&s, " overlaps ");
            put(&s, nm(p->bad_owner, "?"));
        } else if (p->err == AGX_RSV_ALIGN) {
            put(&s, " misaligned");
        } else {
            put(&s, " wraps");
        }
    }
    buf[s.n] = 0;
    return s.n;
}

int agx_pool_check(u64 base, u64 size, const struct agx_range *others, u32 n, const char **owner)
{
    const struct agx_range pool = { base, size, "pool" };

    *owner = "pool";
    if (size == 0)
        return AGX_POOL_OK;
    if (wraps(&pool))
        return AGX_POOL_WRAP;
    for (u32 i = 0; i < n; i++) {
        *owner = nm(others[i].name, "?");
        if (others[i].size == 0)
            continue;
        if (wraps(&others[i]))
            return AGX_POOL_WRAP;
        if (overlaps(&pool, &others[i]))
            return AGX_POOL_OVERLAP;
    }
    *owner = "pool";
    return AGX_POOL_OK;
}
