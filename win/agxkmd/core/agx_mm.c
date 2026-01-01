// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_mm.h"

#include <string.h>

/* [base, end) of each band (agx_mm.h: the kext gart records 8..11 [PROVEN] and the segment, driver policy [INFERRED]) */
static bool band_range(enum agx_mm_band b, uint64_t *base, uint64_t *end)
{
    uint64_t size;

    switch (b) {
    case AGX_MM_BAND_FW8:
        *base = AGX_MM_FW8_BASE;
        size = AGX_MM_FW8_SIZE;
        break;
    case AGX_MM_BAND_FW9:
        *base = AGX_MM_FW9_BASE;
        size = AGX_MM_FW9_SIZE;
        break;
    case AGX_MM_BAND_REGWIN:
        *base = AGX_MM_REGWIN_BASE;
        size = AGX_MM_REGWIN_SIZE;
        break;
    case AGX_MM_BAND_HOSTPTR:
        *base = AGX_MM_HOSTPTR_BASE;
        size = AGX_MM_HOSTPTR_SIZE;
        break;
    case AGX_MM_BAND_SEGMENT:
        *base = AGX_MM_SEGMENT_BASE;
        size = AGX_MM_SEGMENT_SIZE;
        break;
    default:
        *base = 0;
        *end = 0;
        return false;
    }
    *end = *base + size;
    return true;
}

/* agx_mm_map hands out VAs in FW8, FW9 and SEGMENT only: REGWIN is registered by whoever maps region 17, HOSTPTR is reserved (plan AU4-4) */
static bool band_allocatable(enum agx_mm_band b)
{
    return b == AGX_MM_BAND_FW8 || b == AGX_MM_BAND_FW9 || b == AGX_MM_BAND_SEGMENT;
}

/* [lo, hi) of the part of band b that agx_mm_map may hand out (A8-MM): FW8 and FW9 without the parts the fwinit and rtkit bump allocators use */
static bool alloc_range(enum agx_mm_band b, uint64_t *lo, uint64_t *hi)
{
    if (!band_range(b, lo, hi) || !band_allocatable(b))
        return false;
    if (b == AGX_MM_BAND_FW8)
        *lo = AGX_MM_FW8_MAP_BASE;
    else if (b == AGX_MM_BAND_FW9) {
        *lo = AGX_MM_FW9_MAP_BASE;
        *hi = AGX_MM_FW9_RTKIT_BASE;
    }
    return true;
}

uint64_t agx_mm_band_base(enum agx_mm_band b)
{
    uint64_t base, end;

    band_range(b, &base, &end);
    return base;
}

uint64_t agx_mm_band_end(enum agx_mm_band b)
{
    uint64_t base, end;

    band_range(b, &base, &end);
    return end;
}

/* [va, va + len) against [base, base + size), without overflow: a range that runs past 2^64 wraps and covers the top and the bottom */
static bool range_hits(uint64_t va, uint64_t len, uint64_t base, uint64_t size)
{
    uint64_t last = va + (len - 1), rlast = base + (size - 1);

    if (last < va) /* wrapped */
        return va <= rlast || last >= base;
    return va <= rlast && last >= base;
}

bool agx_mm_overlaps_reserved(uint64_t va, uint64_t len)
{
    if (!len)
        return false;
    return range_hits(va, len, AGX_MM_HOSTPTR_BASE, AGX_MM_HOSTPTR_SIZE) ||
           range_hits(va, len, AGX_MM_FWPRIV_BASE, AGX_MM_FWPRIV_SIZE);
}

agx_status agx_mm_init(struct agx_mm *mm, agx_os *os, struct agx_uat *uat)
{
    if (!mm || !os || !uat)
        return AGX_EINVAL;
    /* field stores after a memset, not a compound literal: the struct is about 5 KiB and a literal may be built on the kernel stack first
     * (T14 review I-3; agx_mm.c is compiled by cl for the first time in the T18 build) */
    memset(mm, 0, sizeof(*mm));
    mm->os = os;
    mm->uat = uat;
    return AGX_OK;
}

agx_status agx_mm_start(struct agx_mm *mm, agx_os *os, struct agx_uat *uat)
{
    if (!mm || !os || !uat)
        return AGX_EINVAL;
    if (uat->fw_live) {
        /* final-review-3 L-A: an earlier run of this adapter went live and StopDevice kept its buffers (D-11). The extents of the
         * FW and RTKit bands describe mappings the firmware may still read, so they are kept: clearing them would let a later
         * agx_mm_map hand out a VA over a live mapping. Only a table that was bound to this very os and uat can be kept. */
        if (mm->os != os || mm->uat != uat) {
            agx_log(os, "agx_mm: firmware live but the extent table is not bound to this adapter, not cleared (Ruling D-11)\n");
            return AGX_EPOLICY;
        }
        return AGX_OK;
    }
    return agx_mm_init(mm, os, uat);
}

static void insert_at(struct agx_mm *mm, unsigned idx, const struct agx_mm_ext *e)
{
    for (unsigned i = mm->n; i > idx; i--)
        mm->ext[i] = mm->ext[i - 1];
    mm->ext[idx] = *e;
    mm->ext[idx].live = true; /* recorded by this image (an extent adopted from the descriptor is built without insert_at: live 0) */
    mm->n++;
}

/* the first gap of need bytes in the allocatable part of band b: *at and the insert index; AGX_ENOMEM (logged) when there is none or the table is full */
static agx_status find_gap(struct agx_mm *mm, enum agx_mm_band b, uint64_t need, uint64_t *at, unsigned *pidx)
{
    uint64_t base, end, cursor;
    unsigned idx = 0;

    if (!alloc_range(b, &base, &end))
        return AGX_EINVAL;
    if (mm->n >= AGX_MM_MAX_EXT) {
        agx_log(mm->os, "agx_mm: extent table full (%u)\n", mm->n);
        return AGX_ENOMEM;
    }
    /* first fit in [base, end), the part of the band no bump allocator reaches (alloc_range); the extents are sorted by va and never overlap, and
     * one that starts below base (a bump allocator's, or another band's) may still reach into it */
    cursor = base;
    for (unsigned i = 0; i < mm->n; i++) {
        const struct agx_mm_ext *x = &mm->ext[i];

        if (x->va < base) {
            if (x->va + x->len > cursor)
                cursor = x->va + x->len;
            idx = i + 1;
            continue;
        }
        if (x->va >= end || x->va - cursor >= need)
            break;
        cursor = x->va + x->len;
        idx = i + 1;
    }
    if (cursor >= end || end - cursor < need) {
        agx_log(mm->os, "agx_mm: band %u full (0x%llx bytes wanted)\n", (unsigned)b, (unsigned long long)need);
        return AGX_ENOMEM;
    }
    *at = cursor;
    *pidx = idx;
    return AGX_OK;
}

agx_status agx_mm_reserve(struct agx_mm *mm, enum agx_mm_band b, uint64_t len, uint32_t owner, uint64_t *va)
{
    uint64_t need, at;
    unsigned idx;
    struct agx_mm_ext e;
    agx_status st;

    if (!mm || !va || !band_allocatable(b) || !len || len > ~(AGX_UAT_PAGE - 1))
        return AGX_EINVAL;
    need = (len + AGX_UAT_PAGE - 1) & ~(AGX_UAT_PAGE - 1);
    st = find_gap(mm, b, need, &at, &idx);
    if (st != AGX_OK)
        return st;
    e = (struct agx_mm_ext){.va = at, .pa = 0, .len = need, .cls = AGX_UAT_CLASS_FWBUF_RW, .owner = owner, .band = b};
    insert_at(mm, idx, &e);
    *va = at;
    return AGX_OK;
}

agx_status agx_mm_reserve_at(struct agx_mm *mm, enum agx_mm_band b, uint64_t va, uint64_t len, uint32_t owner, bool *stale)
{
    uint64_t base, end, need;
    unsigned idx = 0;
    struct agx_mm_ext e;

    if (stale)
        *stale = false;
    if (!mm || !alloc_range(b, &base, &end) || !len || len > ~(AGX_UAT_PAGE - 1))
        return AGX_EINVAL;
    need = (len + AGX_UAT_PAGE - 1) & ~(AGX_UAT_PAGE - 1);
    if ((va & (AGX_UAT_PAGE - 1)) || va < base || va >= end || need > end - va)
        return AGX_EINVAL;
    while (idx < mm->n && mm->ext[idx].va < va)
        idx++;
    if ((idx > 0 && mm->ext[idx - 1].va + mm->ext[idx - 1].len > va) || (idx < mm->n && mm->ext[idx].va < va + need)) {
        if (stale && idx < mm->n && mm->ext[idx].va == va && !mm->ext[idx].live)
            *stale = true;
        return AGX_EAGAIN;
    }
    if (mm->n >= AGX_MM_MAX_EXT) {
        agx_log(mm->os, "agx_mm: extent table full (%u)\n", mm->n);
        return AGX_ENOMEM;
    }
    e = (struct agx_mm_ext){.va = va, .pa = 0, .len = need, .cls = AGX_UAT_CLASS_FWBUF_RW, .owner = owner, .band = b};
    insert_at(mm, idx, &e);
    return AGX_OK;
}

agx_status agx_mm_map(struct agx_mm *mm, enum agx_mm_band b, uint64_t pa, uint64_t len, enum agx_uat_class cls, uint32_t owner, uint64_t *va)
{
    uint64_t base, end, need, cursor;
    unsigned idx = 0;
    struct agx_mm_ext e;
    agx_status st;

    if (!mm || !va || !alloc_range(b, &base, &end) || (unsigned)cls >= AGX_UAT_CLASS_COUNT || !len ||
        len > ~(AGX_UAT_PAGE - 1))
        return AGX_EINVAL;
    need = (len + AGX_UAT_PAGE - 1) & ~(AGX_UAT_PAGE - 1);
    st = find_gap(mm, b, need, &cursor, &idx);
    if (st != AGX_OK)
        return st;
    st = agx_uat_map(mm->uat, cursor, pa, need, cls);
    if (st != AGX_OK) {
        if (st == AGX_ENOMEM) {
            if (mm->uat->fw_live) {
                /* leaves of the part that was mapped cannot be cleared (Ruling D-11): the range stays taken */
                e = (struct agx_mm_ext){.va = cursor, .pa = pa, .len = need, .cls = cls, .owner = AGX_MM_OWNER_LEAKED, .band = b};
                insert_at(mm, idx, &e);
                agx_log(mm->os, "agx_mm: map of 0x%llx failed part way while the firmware is live; the range stays reserved (Ruling D-11)\n",
                        (unsigned long long)cursor);
            } else {
                (void)agx_uat_unmap(mm->uat, cursor, need); /* fw_live is clear: leaves of a part-way map go */
            }
        }
        return st;
    }
    e = (struct agx_mm_ext){.va = cursor, .pa = pa, .len = need, .cls = cls, .owner = owner, .band = b};
    insert_at(mm, idx, &e);
    *va = cursor;
    return AGX_OK;
}

agx_status agx_mm_register(struct agx_mm *mm, enum agx_mm_band b, uint64_t va, uint64_t pa, uint64_t len, enum agx_uat_class cls, uint32_t owner)
{
    uint64_t base, end;
    unsigned idx = 0;
    struct agx_mm_ext e;

    if (!mm || !band_range(b, &base, &end) || b == AGX_MM_BAND_HOSTPTR || (unsigned)cls >= AGX_UAT_CLASS_COUNT || !len ||
        ((va | pa | len) & (AGX_UAT_PAGE - 1)) || pa >> 42 || (pa + len - 1) >> 42 || va < base || va >= end || len > end - va)
        return AGX_EINVAL;
    /* the list is sorted by va and never overlaps: find the slot, then test the two neighbours */
    while (idx < mm->n && mm->ext[idx].va < va)
        idx++;
    if ((idx > 0 && mm->ext[idx - 1].va + mm->ext[idx - 1].len > va) || (idx < mm->n && mm->ext[idx].va < va + len)) {
        agx_log(mm->os, "agx_mm: register of 0x%llx+0x%llx overlaps a recorded extent\n", (unsigned long long)va, (unsigned long long)len);
        return AGX_EINVAL;
    }
    if (mm->n >= AGX_MM_MAX_EXT) {
        agx_log(mm->os, "agx_mm: extent table full (%u)\n", mm->n);
        return AGX_ENOMEM;
    }
    e = (struct agx_mm_ext){.va = va, .pa = pa, .len = len, .cls = cls, .owner = owner, .band = b};
    insert_at(mm, idx, &e);
    return AGX_OK;
}

static int find_start(const struct agx_mm *mm, uint64_t va)
{
    for (unsigned i = 0; i < mm->n; i++) {
        if (mm->ext[i].va == va)
            return (int)i;
    }
    return -1;
}

agx_status agx_mm_forget(struct agx_mm *mm, uint64_t va)
{
    int i;

    if (!mm || (i = find_start(mm, va)) < 0)
        return AGX_EINVAL;
    for (unsigned k = (unsigned)i; k + 1 < mm->n; k++)
        mm->ext[k] = mm->ext[k + 1];
    mm->n--;
    return AGX_OK;
}

agx_status agx_mm_leak(struct agx_mm *mm, uint64_t va)
{
    int i;

    if (!mm || (i = find_start(mm, va)) < 0)
        return AGX_EINVAL;
    mm->ext[i].owner = AGX_MM_OWNER_LEAKED;
    return AGX_OK;
}

agx_status agx_mm_unmap(struct agx_mm *mm, uint64_t va)
{
    unsigned i;
    agx_status st;

    if (!mm)
        return AGX_EINVAL;
    for (i = 0; i < mm->n; i++) {
        if (mm->ext[i].va == va)
            break;
    }
    if (i == mm->n)
        return AGX_EINVAL;
    st = agx_uat_unmap(mm->uat, mm->ext[i].va, mm->ext[i].len); /* refuses with AGX_EUNRESOLVED while fw_live (D-11) */
    if (st != AGX_OK)
        return st;
    for (; i + 1 < mm->n; i++)
        mm->ext[i] = mm->ext[i + 1];
    mm->n--;
    return AGX_OK;
}
