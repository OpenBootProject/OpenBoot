/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See agx_ptxlat.h. */
#include "agx_ptxlat.h"

void agx_xl_init(struct agx_xl_ctx *c, struct agx_uat *uat, const struct agx_xl_seg *seg, unsigned nseg, _Bool addr_is_pfn)
{
    /* run5: GPU_RW (permission index 0xa), the class the replay path maps every staged page with; NORMAL = index 0 reads as "No Access" for the GPU requestors (agx_uat.h GPU_RW note) */
    *c = (struct agx_xl_ctx){.uat = uat, .seg = seg, .nseg = nseg, .addr_is_pfn = addr_is_pfn, .cls = AGX_UAT_CLASS_GPU_RW};
}

const char *agx_xl_why_str(enum agx_xl_why why)
{
    switch (why) {
    case AGX_XL_OK: return "ok";
    case AGX_XL_E_ARG: return "bad argument";
    case AGX_XL_E_SEGMENT: return "unknown segment or address outside it";
    case AGX_XL_E_ZERO: return "Zero entry (no UAT zero page class)";
    case AGX_XL_E_LARGE: return "LargePage entry at the leaf level";
    case AGX_XL_E_REPEAT: return "repeated valid entry";
    case AGX_XL_E_GPUVA: return "agx_gpuva_map refused";
    }
    return "?";
}

/* the real physical address (bytes) of an entry, or 0 with *ok = 0 */
static uint64_t entry_pa(const struct agx_xl_ctx *c, const struct agx_xl_pte *e, uint64_t bytes, _Bool *ok)
{
    uint64_t a = c->addr_is_pfn ? e->page_addr << 12 : e->page_addr;

    *ok = 1;
    if (e->segment == 0)
        return a;
    if (e->segment > c->nseg) {
        *ok = 0;
        return 0;
    }
    const struct agx_xl_seg *s = &c->seg[e->segment - 1];
    /* run4 (hardware, kd): dxgkrnl hands PageAddress of a segment entry as the OFFSET inside the segment (seen 0x70 = 0x70000), not as gpu_base + offset; an address that already contains the base is accepted too */
    if (a < s->gpu_base)
        a += s->gpu_base;
    if (a < s->gpu_base || a - s->gpu_base > s->size || bytes > s->size - (a - s->gpu_base)) {
        *ok = 0;
        return 0;
    }
    return s->pa_base + (a - s->gpu_base);
}

static void note_inv(struct agx_xl_res *r, uint64_t va, uint64_t bytes)
{
    if (r->inv_bytes == 0) {
        r->inv_va = va;
        r->inv_bytes = bytes;
        return;
    }
    uint64_t lo = va < r->inv_va ? va : r->inv_va, hi = va + bytes > r->inv_va + r->inv_bytes ? va + bytes : r->inv_va + r->inv_bytes;
    r->inv_va = lo;
    r->inv_bytes = hi - lo;
}

/* M2: map one run; with the alias on, a run inside the alias window is mapped at its low VA too, and recorded in the process's extent list (primary VA only) */
static agx_status map_run(struct agx_xl_ctx *c, uint64_t va, const struct agx_pfn_run *runs, unsigned nr, uint64_t pages, struct agx_xl_res *res)
{
    const uint64_t bytes = pages * 0x1000ull;
    agx_status st = agx_gpuva_map(c->uat, va, runs, nr, c->cls, &res->gpuva);

    if (st != AGX_OK && res->gpuva.why == AGX_GPUVA_E_MAPPED) {
        /* VidMm reuses a VA whose old allocation it never unmapped (M2-PREP 54): the new valid entries REPLACE the old ones.
         * Drop the old leaves (UAT, alias windows, extent list), invalidate, map again. */
        struct agx_gpuva_res un = {0};

        (void)agx_gpuva_unmap(c->uat, va, pages, &un);
        if (c->alias && agx_m2_in_alias(va, bytes)) {
            (void)agx_gpuva_unmap(c->uat, agx_m2_alias_to_low(va), pages, &un);
            (void)agx_gpuva_unmap(c->uat, agx_m2_alias_to_low(va) + AGX_M2_HW_ALIAS, pages, &un);
        }
        if (c->vm != NULL)
            (void)agx_vmap_remove(c->vm, va, bytes);
        note_inv(res, va, bytes);
        c->n_replace++;
        st = agx_gpuva_map(c->uat, va, runs, nr, c->cls, &res->gpuva);
    }
    if (st != AGX_OK)
        return st;
    if (c->alias && agx_m2_in_alias(va, bytes)) {
        st = agx_gpuva_map(c->uat, agx_m2_alias_to_low(va), runs, nr, c->cls, &res->gpuva);
        if (st != AGX_OK) {
            (void)agx_gpuva_unmap(c->uat, va, pages, NULL);
            return st;
        }
        st = agx_gpuva_map(c->uat, agx_m2_alias_to_low(va) + AGX_M2_HW_ALIAS, runs, nr, c->cls, &res->gpuva);
        if (st != AGX_OK) {
            (void)agx_gpuva_unmap(c->uat, agx_m2_alias_to_low(va), pages, NULL);
            (void)agx_gpuva_unmap(c->uat, va, pages, NULL);
            return st;
        }
        c->n_alias++;
    }
    if (c->vm != NULL) {
        uint64_t v = va;

        (void)agx_vmap_remove(c->vm, va, bytes); /* a stale extent under the new run must not make the add fail */

        for (unsigned i = 0; i < nr; i++) {
            (void)agx_vmap_add_f(c->vm, v, runs[i].pfn << 12, runs[i].pages * 0x1000ull, c->ext_nocpu);
            v += runs[i].pages * 0x1000ull;
        }
    }
    return AGX_OK;
}

static agx_status unmap_run(struct agx_xl_ctx *c, uint64_t va, uint64_t pages4k, struct agx_xl_res *res)
{
    const uint64_t bytes = pages4k * 0x1000ull;
    agx_status st = agx_gpuva_unmap(c->uat, va, pages4k, &res->gpuva);

    if (st != AGX_OK)
        return st;
    if (c->alias && agx_m2_in_alias(va, bytes)) {
        st = agx_gpuva_unmap(c->uat, agx_m2_alias_to_low(va), pages4k, &res->gpuva);
        if (st == AGX_OK)
            st = agx_gpuva_unmap(c->uat, agx_m2_alias_to_low(va) + AGX_M2_HW_ALIAS, pages4k, &res->gpuva);
    }
    if (c->vm != NULL)
        (void)agx_vmap_remove(c->vm, va, bytes);
    return st;
}

/* 021 (PB update refused ... gpuva why 5 = AGX_GPUVA_E_LEN): VidMm invalidates in 4 KB entries (a 64 KB allocation = 16 of them, one update), the UAT leaf is 16 KiB: agx_gpuva_unmap refused every one
 * entry on its own (pages % 4).  Consecutive invalid entries are one run now.  SECFIX1 F5a: the run is widened to the whole 16 KiB leaves it touches (start rounded DOWN, end rounded UP), so no 4 KB
 * invalidation leaves a live translation of the leaf behind: the UAT cannot unmap at 4 KB, and a fault on a neighbour page that VidMm still considers valid is safe, a stale access to a page VidMm
 * gave away is not.  The pages unmapped beyond the invalidated ones are counted in n_unmap_part; the extent list loses the whole leaves too (a record naming a neighbour is refused). */
static agx_status unmap_inv_run(struct agx_xl_ctx *c, uint64_t va, uint64_t pages4k, struct agx_xl_res *res)
{
    const uint64_t leaf = AGX_GPUVA_LEAF_PAGES * 0x1000ull;
    const uint64_t lo = va & ~(leaf - 1), hi = (va + pages4k * 0x1000ull + leaf - 1) & ~(leaf - 1);
    agx_status st = unmap_run(c, lo, (hi - lo) >> 12, res);

    if (st == AGX_OK)
        c->n_unmap_part += ((hi - lo) >> 12) - pages4k;
    return st;
}

/* agx-int3 (the "PB update refused ... gpuva why 5 = E_LEN" of M2-PREP 70 / 70.1, one per process, in every scene: VidMm's own 4 KB entry at VA 0x6280010000 (UPDATE_PAGE_TABLE start=16 num=1), not the
 * texture shadow and not an application allocation): the map twin of unmap_inv_run.  A run of valid entries that does not start or end on a 16 KiB UAT leaf maps only its whole leaves (start rounded up, end
 * rounded down); the partial edges are counted in n_map_part pages and stay unmapped (the UAT cannot map at 4 KB), instead of refusing the update.  An allocation (64 KB multiples) is always whole leaves, so a
 * refusal of such a map is still a real error.  A leaf that is only partly covered by this run and completed by a later update is NOT joined (no pending record): VidMm sends allocations in one update. */
static agx_status map_run_trim(struct agx_xl_ctx *c, uint64_t va, const struct agx_pfn_run *runs, unsigned nr, uint64_t pages, struct agx_xl_res *res)
{
    const uint64_t leaf = AGX_GPUVA_LEAF_PAGES * 0x1000ull;
    const uint64_t lo = (va + leaf - 1) & ~(leaf - 1), hi = (va + pages * 0x1000ull) & ~(leaf - 1);
    struct agx_pfn_run cut[AGX_XL_RUN_MAX];
    uint64_t skip, keep, left;
    unsigned n = 0;

    if (lo == va && hi == va + pages * 0x1000ull)
        return map_run(c, va, runs, nr, pages, res);
    if (hi <= lo) {
        c->n_map_part += pages;
        return AGX_OK;
    }
    skip = (lo - va) >> 12;
    keep = (hi - lo) >> 12;
    left = keep;
    for (unsigned i = 0; i < nr && left != 0; i++) {
        uint64_t pfn = runs[i].pfn, np = runs[i].pages;

        if (skip >= np) {
            skip -= np;
            continue;
        }
        pfn += skip;
        np -= skip;
        skip = 0;
        if (np > left)
            np = left;
        cut[n++] = (struct agx_pfn_run){pfn, np};
        left -= np;
    }
    c->n_map_part += pages - keep;
    return map_run(c, lo, cut, n, keep, res);
}

agx_status agx_xl_apply(struct agx_xl_ctx *c, const struct agx_xl_upd *u, struct agx_xl_res *res)
{
    struct agx_xl_res local;
    struct agx_pfn_run runs[AGX_XL_RUN_MAX];
    const uint64_t esz = u->use64k ? 0x10000ull : 0x1000ull;
    unsigned nr = 0, i, first = 0; /* first: the entry index at which runs[0] starts */
    uint64_t run_va = 0, run_pages = 0;
    uint64_t inv_va = 0, inv_pages = 0; /* the open run of invalid entries (021) */
    agx_status pend_st = AGX_OK; /* the first refusal of the update (F5b) */
    enum agx_xl_why pend_why = 0;
    unsigned pend_idx = 0;

    if (res == NULL)
        res = &local;
    *res = (struct agx_xl_res){0};
    c->n_upd++;
    if (u->level != 0 && u->num != 0) { /* the upper levels of the model are not applied; a VA of 0 is legal there (the root) */
        c->n_upd_upper++;
        return AGX_OK;
    }
    if (c->uat == NULL || u->e == NULL || u->num == 0 || u->first_pte_va == 0) {
        res->why = AGX_XL_E_ARG;
        c->n_refused++;
        return AGX_EINVAL;
    }
    /* SECFIX1 F5b: a refused entry no longer ends the update: its later INVALID entries are still applied (an unmap must not be skipped because a neighbour entry was refused), the later valid
     * entries are not mapped, and the first refusal is what the update returns. */
#define DEFER(w, idx, st) do { if (pend_st == AGX_OK) { pend_why = (w); pend_idx = (idx); pend_st = (st); } nr = 0; run_pages = 0; } while (0)
#define FLUSH_INV() do { \
        if (inv_pages != 0) { \
            if (unmap_inv_run(c, inv_va, inv_pages, res) != AGX_OK) \
                DEFER(AGX_XL_E_GPUVA, i, AGX_EINVAL); \
            else \
                note_inv(res, inv_va, inv_pages * 0x1000ull); \
            inv_pages = 0; \
        } \
    } while (0)
#define FLUSH_RUNS() do { \
        if (nr != 0) { \
            agx_status st_ = map_run_trim(c, run_va, runs, nr, run_pages, res); \
            if (st_ != AGX_OK) \
                DEFER(AGX_XL_E_GPUVA, first, st_); \
            else \
                c->n_map++; \
            nr = 0; \
            run_pages = 0; \
        } \
    } while (0)

    for (i = 0; i < u->num; i++) {
        const struct agx_xl_pte *e = &u->e[u->repeat ? 0 : i];
        const uint64_t va = u->first_pte_va + (uint64_t)i * esz;

        if (u->use64k)
            c->n_ent64++;
        else
            c->n_ent4k++;
        if (e->valid && e->large_page) {
            c->n_large++;
            DEFER(AGX_XL_E_LARGE, i, AGX_EINVAL);
            continue;
        }
        if (e->valid && !e->zero) {
            _Bool ok;
            uint64_t pa;

            FLUSH_INV();
            if (pend_st != AGX_OK) /* refused earlier in this update: nothing more is mapped */
                continue;
            if (u->repeat && u->num > 1) {
                DEFER(AGX_XL_E_REPEAT, i, AGX_EINVAL);
                continue;
            }
            pa = entry_pa(c, e, esz, &ok);
            if (!ok) {
                DEFER(AGX_XL_E_SEGMENT, i, AGX_EINVAL);
                continue;
            }
            /* extend the open run when this entry continues it in VA and in physical memory */
            if (nr != 0 && va == run_va + run_pages * 0x1000ull) {
                struct agx_pfn_run *l = &runs[nr - 1];

                if (pa >> 12 == l->pfn + l->pages) {
                    l->pages += esz >> 12;
                    run_pages += esz >> 12;
                    continue;
                }
                if (nr < AGX_XL_RUN_MAX) {
                    runs[nr++] = (struct agx_pfn_run){pa >> 12, esz >> 12};
                    run_pages += esz >> 12;
                    continue;
                }
            }
            FLUSH_RUNS();
            first = i;
            run_va = va;
            run_pages = esz >> 12;
            runs[nr++] = (struct agx_pfn_run){pa >> 12, esz >> 12};
        } else {
            FLUSH_RUNS();
            if (e->zero) {
                c->n_zero++;
                res->why = AGX_XL_E_ZERO; /* remembered, the update goes on as an invalid entry */
            }
            if (inv_pages != 0 && va != inv_va + inv_pages * 0x1000ull)
                FLUSH_INV();
            if (inv_pages == 0)
                inv_va = va;
            inv_pages += esz >> 12;
            c->n_unmap++;
        }
    }
    FLUSH_RUNS();
    FLUSH_INV();
    if (pend_st != AGX_OK) {
        res->why = pend_why;
        res->bad_entry = pend_idx;
        c->n_refused++;
        return pend_st;
    }
    return AGX_OK;
#undef FLUSH_INV
#undef FLUSH_RUNS
#undef DEFER
}

agx_status agx_vmap_replay(const struct agx_vmap *m, struct agx_uat *uat, enum agx_uat_class cls, struct agx_gpuva_res *res)
{
    for (unsigned i = 0; i < m->n; i++) {
        const struct agx_pfn_run run = {m->e[i].pa >> 12, m->e[i].bytes >> 12};
        agx_status st = agx_gpuva_map(uat, m->e[i].va, &run, 1, cls, res);

        if (st != AGX_OK)
            return st;
        if (agx_m2_in_alias(m->e[i].va, m->e[i].bytes)) {
            st = agx_gpuva_map(uat, agx_m2_alias_to_low(m->e[i].va), &run, 1, cls, res);
            if (st != AGX_OK)
                return st;
            st = agx_gpuva_map(uat, agx_m2_alias_to_low(m->e[i].va) + AGX_M2_HW_ALIAS, &run, 1, cls, res);
            if (st != AGX_OK)
                return st;
        }
    }
    return AGX_OK;
}

/* run5: the process is gone: whatever VidMm left mapped (the extents still in the process's list: its target and heaps are not always unmapped before DestroyProcess) is removed from the context's tables, so that the next
 * process of the parked context maps the same fixed VAs without "va already mapped" (the second d3d12tri of a boot lost its target extent that way). Returns the number of extents that could not be unmapped. */
unsigned agx_xl_release(struct agx_xl_ctx *c)
{
    unsigned bad = 0;

    if (c == NULL || c->uat == NULL || c->vm == NULL)
        return 0;
    while (c->vm->n != 0) {
        const struct agx_vmap_ext x = c->vm->e[c->vm->n - 1];
        struct agx_xl_res res = {0};

        if (unmap_run(c, x.va, x.bytes >> 12, &res) != AGX_OK) {
            bad++;
            (void)agx_vmap_remove(c->vm, x.va, x.bytes);
        }
    }
    return bad;
}

unsigned agx_xl_unbind(struct agx_xl_ctx *c)
{
    struct agx_vmap *vm;
    unsigned bad = 0;

    if (c == NULL || c->uat == NULL || c->vm == NULL)
        return 0;
    vm = c->vm;
    c->vm = NULL; /* unmap_run must not edit the record */
    for (unsigned i = 0; i < vm->n; i++) {
        struct agx_xl_res res = {0};

        if (unmap_run(c, vm->e[i].va, vm->e[i].bytes >> 12, &res) != AGX_OK)
            bad++;
    }
    c->vm = vm;
    return bad;
}

enum agx_uat_class agx_xl_set_user_cached(struct agx_xl_ctx *c, _Bool cached)
{
    c->cls = cached ? AGX_UAT_CLASS_GPU_RW_CACHED : AGX_UAT_CLASS_GPU_RW;
    return c->cls;
}
