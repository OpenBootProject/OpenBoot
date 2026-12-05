// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_kmt_fake.c - host fake of agxumd_kmt.h (see agxumd_kmt_fake.h). Tests only. */
#include <stdlib.h>
#include <string.h>
#include "agxumd_kmt_fake.h"
#include "agxumd_dirty.h"
#include "agxumd_lat3.h"

agx_lat3 g_agx_lat3 = { .on = -1 };   /* PERF.md section 7: defined with the kmt (every binary links one) */
#include "agx_submit_abi.h"
#include "agxumd_allocpriv.h"

#define MAX_ALLOCS 256

/* D3D11-PATH D.9: the memory of an allocation is shared by its creator and every kmt (device / "process") that opened it: refs counts them, the last free releases it.  priv = the agx_alloc_priv
 * the KMD got (what the runtime hands an opener).  Handles are unique over all fake kmts, like kernel handles of shared allocations. */
struct fake_mem { void *p; uint32_t refs; uint64_t bytes; };
struct fake_alloc { uint64_t handle; void *mem; uint64_t va; uint64_t size; uint32_t flags; int locked; uint32_t map_off; struct fake_mem *m; int opened; agx_alloc_priv priv;
                    int res; int resident; };   /* POOLFIX.md: an application allocation (a resource, AGX_ALLOC_KIND_TARGET, or opened): what agx_kmt_va_resource sees */

struct agx_kmt {
    struct fake_alloc allocs[MAX_ALLOCS];
    uint32_t live;
    uint64_t next_handle;
    uint64_t next_va;
    agx_fake_submit subs[AGX_FAKE_MAX_SUBMITS];
    uint32_t nsubs;
    uint64_t next_fence, completed;
    uint32_t nowaits, waits;               /* PERF.md section 6 */
    uint32_t sync_calls, sync_order; int sync_last_rel; void *sync_last_tok, *sync_last_ctx;   /* RIBBON-SYNC SYNCTOKEN */
    uint64_t last_wait;                    /* RIBBON-SYNC: the value of the last agx_kmt_wait_fence */
    uint32_t locks;                        /* PERF.md section 7: lock calls that reached the (fake) kernel */
    uint32_t nescape;
    uint32_t settle_escapes;               /* PERF.md section 8 */
    int settle_old;
    int fail_next_alloc;
    agx_dirty dirty;                        /* INTEGRATION.md 029 */
    int keep_on;                            /* PERF.md section 8: free_keep parks like the Windows kmt (agx_kmt_fake_keep) */
    struct { int used; agx_kmt_alloc a; } park[64];
    int vidmm_shared;                       /* D3D11-PATH D.9: agx_kmt_fake_vidmm_shared */
    uint32_t vidmm_refused;
    uint32_t resident_calls, paging_waits;  /* D3D11-UMD-NOTES.md N1.3: agx_kmt_make_resident / agx_kmt_wait_paging calls */
    agx_kmt *next_kmt;                      /* every open fake kmt (the opener finds the creator's allocation by its handle) */
};

static agx_kmt *g_kmts;
static uint64_t g_fake_handle = 0x100;

static void mem_unref(struct fake_mem *m)
{
    if (m && --m->refs == 0) {
        free(m->p);
        free(m);
    }
}

agx_kmt *agx_kmt_fake_open(void)
{
    agx_kmt *k = (agx_kmt *)calloc(1, sizeof *k);

    if (k) {
        k->next_handle = 0x100;
        k->next_va = AGX_FAKE_VA_BASE;
        k->next_fence = 1;
        k->next_kmt = g_kmts;
        g_kmts = k;
    }
    return k;
}

void agx_kmt_close(agx_kmt *k)
{
    if (!k)
        return;
    for (agx_kmt **pp = &g_kmts; *pp; pp = &(*pp)->next_kmt)
        if (*pp == k) {
            *pp = k->next_kmt;
            break;
        }
    for (int i = 0; i < MAX_ALLOCS; i++)
        if (k->allocs[i].handle)
            mem_unref(k->allocs[i].m);
    for (uint32_t i = 0; i < k->nsubs; i++)
        free(k->subs[i].priv);
    free(k);
}

static struct fake_alloc *find(agx_kmt *k, uint64_t handle)
{
    if (!handle)
        return NULL;
    for (int i = 0; i < MAX_ALLOCS; i++)
        if (k->allocs[i].handle == handle)
            return &k->allocs[i];
    return NULL;
}

/* first live allocation overlapping [va, va + size), or NULL */
static struct fake_alloc *overlap(agx_kmt *k, uint64_t va, uint64_t size)
{
    for (int i = 0; i < MAX_ALLOCS; i++)
        if (k->allocs[i].handle && va < k->allocs[i].va + k->allocs[i].size && k->allocs[i].va < va + size)
            return &k->allocs[i];
    return NULL;
}

static int alloc_common(agx_kmt *k, int fixed, uint64_t fixed_va, uint64_t size, uint32_t kind, uint32_t flags, agx_kmt_alloc *out)
{
    uint64_t rounded, va;
    struct fake_alloc *slot = NULL, *o;

    if (!k || !out || size == 0 || size > (1ull << 32))
        return AGX_KMT_E_ARG;
    if (fixed && (fixed_va & (AGX_GPU_PAGE_SIZE - 1)))
        return AGX_KMT_E_ARG;
    if (k->fail_next_alloc) {
        k->fail_next_alloc--;
        return AGX_KMT_E_NOMEM;
    }
    for (int i = 0; i < MAX_ALLOCS; i++)
        if (!k->allocs[i].handle) {
            slot = &k->allocs[i];
            break;
        }
    if (!slot)
        return AGX_KMT_E_NOMEM;
    /* every GPU allocation is a whole number of 64 KB pages (the VidMm segment's page size, AGX_VIDMM_PAGE): a fixed one is mapped widened outward to pages like agxumd_kmt_win.c does, the
     * pool starts map_off bytes in; the live ranges the overlap test sees are the mapped ones */
    rounded = (size + AGX_VIDMM_PAGE - 1) & ~(uint64_t)(AGX_VIDMM_PAGE - 1);
    if (fixed) {
        uint64_t b, e;

        if (fixed_va > UINT64_MAX - AGX_VIDMM_PAGE || size > UINT64_MAX - AGX_VIDMM_PAGE - fixed_va)
            return AGX_KMT_E_ARG;
        agx_vidmm_range(fixed_va, (size + AGX_GPU_PAGE_SIZE - 1) & ~(uint64_t)(AGX_GPU_PAGE_SIZE - 1), &b, &e);
        va = b;
        rounded = e - b;
        /* INTEGRATION.md 100: like agxumd_kmt_win.c keep_free_overlap, a fixed request (target or pool) first frees every parked allocation its range meets */
        for (unsigned i = 0; i < sizeof k->park / sizeof k->park[0]; i++)
            if (k->park[i].used) {
                struct fake_alloc *pf = find(k, k->park[i].a.handle);

                k->park[i].used = 0;
                if (pf && pf->va < va + rounded && va < pf->va + pf->size)
                    (void)agx_kmt_free(k, &k->park[i].a);
                else
                    k->park[i].used = 1;
            }
        if (overlap(k, va, rounded))
            return AGX_KMT_E_TAKEN;
    } else {
        va = k->next_va;                      /* the bump pointer skips what a fixed allocation holds */
        while ((o = overlap(k, va, rounded)) != NULL)
            va = o->va + o->size;
    }
    slot->m = (struct fake_mem *)calloc(1, sizeof *slot->m);
    slot->mem = slot->m ? calloc(1, (size_t)rounded) : NULL;
    if (!slot->mem) {
        free(slot->m);
        slot->m = NULL;
        return AGX_KMT_E_NOMEM;
    }
    slot->m->p = slot->mem;
    slot->m->refs = 1;
    slot->m->bytes = rounded;
    slot->opened = 0;
    slot->res = kind == AGX_ALLOC_KIND_TARGET;
    memset(&slot->priv, 0, sizeof slot->priv);
    slot->handle = g_fake_handle++;
    slot->va = va;
    slot->map_off = fixed ? (uint32_t)(fixed_va - va) : 0;
    slot->size = rounded;
    slot->flags = flags;
    slot->locked = 0;
    out->handle = slot->handle;
    out->gpu_va = fixed ? fixed_va : va;
    out->size = (size + AGX_GPU_PAGE_SIZE - 1) & ~(uint64_t)(AGX_GPU_PAGE_SIZE - 1);   /* the size the caller asked for in 16 KiB units; the mapping behind it is whole 64 KB pages */
    out->cpu = NULL;
    out->held = 0;
    out->wr_role = 0;
    out->wr_bytes = 0;
    out->map_off = fixed ? (uint32_t)(fixed_va - va) : 0;
    out->flags = flags;
    out->kind = kind;
    if (!fixed)
        k->next_va = va + rounded;
    k->live++;
    return AGX_KMT_OK;
}

int agx_kmt_knob(const char *env, const char *reg, int dflt)
{
    const char *v = env ? getenv(env) : NULL;

    (void)reg;
    return v && v[0] ? atoi(v) : dflt;
}

static int mark_res(agx_kmt *k, int rc, void *rt_resource, const agx_kmt_alloc *out)
{
    struct fake_alloc *f;

    if (rc == AGX_KMT_OK && rt_resource && (f = find(k, out->handle)) != NULL)
        f->res = 1;
    return rc;
}

int agx_kmt_alloc_buffer(agx_kmt *k, uint64_t size, uint32_t kind, uint32_t flags, void *rt_resource, agx_kmt_alloc *out)
{
    return mark_res(k, alloc_common(k, 0, 0, size, kind, flags, out), rt_resource, out);
}

int agx_kmt_alloc_buffer_at(agx_kmt *k, uint64_t gpu_va, uint64_t size, uint32_t kind, uint32_t flags, void *rt_resource, agx_kmt_alloc *out)
{
    if (k && out && k->keep_on)                 /* PERF.md section 8: a parked allocation of the same VA / size / kind / flags comes back with its kept view (agxumd_kmt_win.c free_keep) */
        for (unsigned i = 0; i < sizeof k->park / sizeof k->park[0]; i++)
            if (k->park[i].used && k->park[i].a.gpu_va == gpu_va && k->park[i].a.size == size && k->park[i].a.kind == kind && k->park[i].a.flags == flags) {
                k->park[i].used = 0;
                *out = k->park[i].a;
                return AGX_KMT_OK;
            }
    return mark_res(k, alloc_common(k, 1, gpu_va, size, kind, flags, out), rt_resource, out);
}

void agx_kmt_fake_keep(agx_kmt *k, int on) { if (k) k->keep_on = on; }

/* D3D11-PATH D.9: the opener (another fake kmt = another device or process, or the same one) maps the creator's allocation, found by its handle over every open fake kmt: the same memory at a
 * VA of this kmt's own address space.  An unknown handle, or a size beyond the creator's, is AGX_KMT_E_ARG.  A GPU-only creator stays GPU-only for the opener (the lock refuses it). */
int agx_kmt_open_alloc(agx_kmt *k, uint64_t kmt_handle, uint64_t size, uint32_t kind, uint32_t flags, agx_kmt_alloc *out)
{
    struct fake_alloc *src = NULL, *slot = NULL, *o;
    uint64_t rounded, va;

    if (!k || !out || !kmt_handle || size == 0)
        return AGX_KMT_E_ARG;
    for (agx_kmt *c = g_kmts; c && !src; c = c->next_kmt)
        for (int i = 0; i < MAX_ALLOCS && !src; i++)
            if (c->allocs[i].handle == kmt_handle && !c->allocs[i].opened)
                src = &c->allocs[i];
    if (!src)
        return AGX_KMT_E_ARG;
    rounded = (size + AGX_VIDMM_PAGE - 1) & ~(uint64_t)(AGX_VIDMM_PAGE - 1);
    if (rounded > src->m->bytes)
        return AGX_KMT_E_ARG;
    if (src->m && !(src->flags & AGX_KMT_ALLOC_CPU_VISIBLE))
        flags = (flags & ~AGX_KMT_ALLOC_CPU_VISIBLE) | AGX_KMT_ALLOC_GPU_ONLY;
    for (int i = 0; i < MAX_ALLOCS; i++)
        if (!k->allocs[i].handle) {
            slot = &k->allocs[i];
            break;
        }
    if (!slot)
        return AGX_KMT_E_NOMEM;
    va = k->next_va;
    while ((o = overlap(k, va, rounded)) != NULL)
        va = o->va + o->size;
    k->next_va = va + rounded;
    src->m->refs++;
    slot->m = src->m;
    slot->mem = src->m->p;
    slot->handle = kmt_handle;
    slot->opened = 1;
    slot->res = 1;
    slot->priv = src->priv;
    slot->va = va;
    slot->size = rounded;
    slot->map_off = 0;
    slot->flags = flags;
    slot->locked = 0;
    k->live++;
    memset(out, 0, sizeof *out);
    out->handle = kmt_handle;
    out->gpu_va = va;
    out->size = (size + AGX_GPU_PAGE_SIZE - 1) & ~(uint64_t)(AGX_GPU_PAGE_SIZE - 1);
    out->flags = flags;
    out->kind = kind;
    return AGX_KMT_OK;
}

int agx_kmt_close_opened(agx_kmt *k, agx_kmt_alloc *a)
{
    if (!k || !a || !a->handle)
        return AGX_KMT_E_ARG;
    for (int i = 0; i < MAX_ALLOCS; i++)          /* the opened mapping, not the creator's slot of the same handle in this kmt */
        if (k->allocs[i].handle == a->handle && k->allocs[i].opened && k->allocs[i].va == a->gpu_va) {
            agx_dirty_forget(&k->dirty, a->gpu_va, a->size);
            mem_unref(k->allocs[i].m);
            memset(&k->allocs[i], 0, sizeof k->allocs[i]);
            a->handle = 0;
            a->cpu = NULL;
            a->held = 0;
            k->live--;
            return AGX_KMT_OK;
        }
    return AGX_KMT_E_ARG;
}

static agx_kmt_alloc_req g_last_req;

int agx_kmt_alloc_ex(agx_kmt *k, const agx_kmt_alloc_req *req, agx_kmt_alloc *out)
{
    agx_alloc_priv p;
    uint64_t mb = 0, me = 0;
    int rc;

    if (!req)
        return AGX_KMT_E_ARG;
    g_last_req = *req;
    if (k && k->vidmm_shared && req->rt_resource && req->kind == AGX_ALLOC_KIND_TARGET && (req->flags & AGX_KMT_ALLOC_CPU_VISIBLE)) {
        k->vidmm_refused++;                 /* dxgmms2 VidMmVerifySupportedSegmentSetAndAdjustFlags line 0x33bb: shared + CpuVisible in a segment that is no aperture */
        return AGX_KMT_E_DENIED;
    }
    rc = alloc_common(k, req->fixed, req->gpu_va, req->size, req->kind, req->flags, out);
    if (rc == AGX_KMT_OK) {
        struct fake_alloc *f = find(k, out->handle);

        if (req->rt_resource)
            f->res = 1;
        if (req->fixed)
            agx_vidmm_range(req->gpu_va, (req->size + AGX_GPU_PAGE_SIZE - 1) & ~(uint64_t)(AGX_GPU_PAGE_SIZE - 1), &mb, &me);
        else
            me = (req->size + AGX_VIDMM_PAGE - 1) & ~(uint64_t)(AGX_VIDMM_PAGE - 1);
        if (agx_alloc_priv_build(&p, req, req->fixed, mb, me - mb) != 0) {
            (void)agx_kmt_free(k, out);
            return AGX_KMT_E_ARG;
        }
        if (p.kind == AGX_ALLOC_KIND_TARGET && p.format != AGX_FMT_D32_FLOAT && agx_fmt_bpp(p.format) == 0) {   /* the KMD's rule (agx_m2_alloc_priv_check: bad texture description -> E_INVALIDARG) */
            (void)agx_kmt_free(k, out);
            return AGX_KMT_E_DENIED;
        }
        f->priv = p;
        if ((req->flags & AGX_KMT_ALLOC_GPU_ONLY) && (p.flags & AGX_ALLOC_FLAG_PREFILL)) {   /* what the KMD writes at the first residency (agx_m2_prefill_apply) */
            const uint64_t t0 = AGX_PREFILL_DATA_BYTES(p.prefill), t1 = t0 + AGX_PREFILL_TAG_BYTES(p.prefill);

            if (t1 <= f->size - f->map_off)
                memset((uint8_t *)f->mem + f->map_off + t0, AGX_PREFILL_TAG(p.prefill), (size_t)(t1 - t0));
        }
    }
    return rc;
}

int agx_kmt_va_taken(agx_kmt *k, uint64_t gpu_va, uint64_t size)
{
    uint64_t b, e;

    if (!k || !size || (gpu_va & (AGX_GPU_PAGE_SIZE - 1)) || gpu_va > UINT64_MAX - AGX_VIDMM_PAGE || size > UINT64_MAX - AGX_VIDMM_PAGE - gpu_va)
        return 0;
    agx_vidmm_range(gpu_va, (size + AGX_GPU_PAGE_SIZE - 1) & ~(uint64_t)(AGX_GPU_PAGE_SIZE - 1), &b, &e);
    return overlap(k, b, e - b) != NULL;
}

int agx_kmt_va_resource(agx_kmt *k, uint64_t gpu_va, uint64_t size)
{
    uint64_t b, e;

    if (!k || !size || (gpu_va & (AGX_GPU_PAGE_SIZE - 1)) || gpu_va > UINT64_MAX - AGX_VIDMM_PAGE || size > UINT64_MAX - AGX_VIDMM_PAGE - gpu_va)
        return 0;
    agx_vidmm_range(gpu_va, (size + AGX_GPU_PAGE_SIZE - 1) & ~(uint64_t)(AGX_GPU_PAGE_SIZE - 1), &b, &e);
    for (int i = 0; i < MAX_ALLOCS; i++)
        if (k->allocs[i].handle && k->allocs[i].res && b < k->allocs[i].va + k->allocs[i].size && k->allocs[i].va < e)
            return 1;
    return 0;
}

void agx_kmt_fake_vidmm_shared(agx_kmt *k, int on) { if (k) k->vidmm_shared = on; }
uint32_t agx_kmt_fake_vidmm_refused(const agx_kmt *k) { return k ? k->vidmm_refused : 0; }

int agx_kmt_fake_alloc_priv(uint64_t handle, agx_alloc_priv *out)
{
    for (agx_kmt *c = g_kmts; c; c = c->next_kmt)
        for (int i = 0; i < MAX_ALLOCS; i++)
            if (c->allocs[i].handle == handle && !c->allocs[i].opened) {
                if (c->allocs[i].priv.magic != AGX_ALLOC_MAGIC)
                    return -1;              /* made by agx_kmt_alloc_buffer[_at]: no private data recorded */
                *out = c->allocs[i].priv;
                return 0;
            }
    return -1;
}

void *agx_kmt_fake_mem(agx_kmt *k, uint64_t handle)
{
    struct fake_alloc *f = k ? find(k, handle) : NULL;

    return f ? (uint8_t *)f->mem + f->map_off : NULL;
}

/* CAPIMPL5 (tests): the VA of the first occurrence of pat in a live allocation (4-byte steps), 0 = none */
uint64_t agx_kmt_fake_find(agx_kmt *k, const void *pat, size_t len)
{
    uint32_t i;

    for (i = 0; k && pat && len && i < MAX_ALLOCS; i++)
        if (k->allocs[i].handle && k->allocs[i].mem && k->allocs[i].size >= len) {
            const uint8_t *m = (const uint8_t *)k->allocs[i].mem;        /* mem holds [va, va + size) (map_off is the handle's own VA inside it) */
            uint64_t o;

            for (o = 0; o + len <= k->allocs[i].size; o += 4)
                if (!memcmp(m + o, pat, len))
                    return k->allocs[i].va + o;
        }
    return 0;
}

/* CAPIMPL5 (tests): the CPU bytes behind [va, va + len) of one live allocation, or NULL */
void *agx_kmt_fake_mem_at(agx_kmt *k, uint64_t va, uint64_t len)
{
    uint32_t i;

    for (i = 0; k && i < MAX_ALLOCS; i++)
        if (k->allocs[i].handle && k->allocs[i].mem && va >= k->allocs[i].va && va + len <= k->allocs[i].va + k->allocs[i].size)
            return (uint8_t *)k->allocs[i].mem + (va - k->allocs[i].va);
    return NULL;
}

const agx_kmt_alloc_req *agx_kmt_fake_last_req(void)
{
    return &g_last_req;
}

int agx_kmt_free(agx_kmt *k, agx_kmt_alloc *a)
{
    struct fake_alloc *f;

    if (!k || !a || !(f = find(k, a->handle)))
        return AGX_KMT_E_ARG;
    (void)agx_kmt_defer_settle(k, a->gpu_va, a->size);   /* PERF.md section 8 */
    agx_dirty_forget(&k->dirty, a->gpu_va, a->size);
    mem_unref(f->m);
    memset(f, 0, sizeof *f);
    a->handle = 0;
    a->cpu = NULL;
    a->held = 0;
    k->live--;
    return AGX_KMT_OK;
}

int agx_kmt_free_keep(agx_kmt *k, agx_kmt_alloc *a)
{
    if (k && a && k->keep_on && find(k, a->handle))
        for (unsigned i = 0; i < sizeof k->park / sizeof k->park[0]; i++)
            if (!k->park[i].used) {
                k->park[i].used = 1;
                k->park[i].a = *a;
                if (!a->held)
                    k->park[i].a.cpu = NULL;
                a->handle = 0;
                a->cpu = NULL;
                a->held = 0;
                return AGX_KMT_OK;
            }
    return agx_kmt_free(k, a);
}

int agx_kmt_lock(agx_kmt *k, agx_kmt_alloc *a, void **cpu)
{
    struct fake_alloc *f;

    if (!k || !a || !cpu || !(f = find(k, a->handle)))
        return AGX_KMT_E_ARG;
    if (!(f->flags & AGX_KMT_ALLOC_CPU_VISIBLE) || f->locked)
        return AGX_KMT_E_FAIL;
    (void)agx_kmt_defer_settle(k, a->gpu_va, a->size);   /* PERF.md section 8: before the CPU view */
    f->locked = 1;
    k->locks++;
    agx_dirty_lock(&k->dirty, a->gpu_va, a->size);
    a->cpu = (uint8_t *)f->mem + f->map_off;
    *cpu = a->cpu;
    return AGX_KMT_OK;
}

int agx_kmt_lock_held(agx_kmt *k, agx_kmt_alloc *a, void **cpu)
{
    int rc;

    if (!k || !a || !cpu)
        return AGX_KMT_E_ARG;
    if (a->held && a->cpu && find(k, a->handle)) {
        *cpu = a->cpu;
        return AGX_KMT_OK;
    }
    rc = agx_kmt_lock(k, a, cpu);
    if (rc != AGX_KMT_OK)
        return rc;
    find(k, a->handle)->locked = 0;   /* the fake models the kept view as its own (nested) lock: the harness may still lock the allocation to read it */
    a->held = 1;
    agx_dirty_unlock(&k->dirty, a->gpu_va, a->size);
    return AGX_KMT_OK;
}

int agx_kmt_unlock(agx_kmt *k, agx_kmt_alloc *a)
{
    struct fake_alloc *f;

    if (!k || !a || !(f = find(k, a->handle)) || !f->locked)
        return AGX_KMT_E_ARG;
    f->locked = 0;
    agx_dirty_unlock(&k->dirty, a->gpu_va, a->size);
    a->cpu = NULL;
    return AGX_KMT_OK;
}

void agx_kmt_note_written(agx_kmt *k, uint64_t va, uint64_t len)
{
    if (!k || !len)
        return;
    agx_dirty_lock(&k->dirty, va, len);
    agx_dirty_unlock(&k->dirty, va, len);
}

int agx_kmt_dirty_take(agx_kmt *k, uint64_t *va, uint64_t *size, uint32_t cap)
{
    return k ? agx_dirty_take(&k->dirty, va, size, cap) : -1;
}

void agx_kmt_dirty_readd(agx_kmt *k, uint64_t va, uint64_t size)
{
    if (k)
        agx_dirty_readd(&k->dirty, va, size);
}

struct agx_kmt_ctx { uint64_t usc_exec_base; int live; };

int agx_kmt_make_resident(agx_kmt *k, void *rt_paging_queue, const uint64_t *handles, uint32_t count, uint64_t *paging_fence)
{
    (void)rt_paging_queue;
    if (!k || (count && !handles) || !paging_fence)
        return AGX_KMT_E_ARG;
    for (uint32_t i = 0; i < count; i++)
        if (!find(k, handles[i]))
            return AGX_KMT_E_ARG;
    for (uint32_t i = 0; i < count; i++)
        find(k, handles[i])->resident = 1;
    k->resident_calls++;
    *paging_fence = 0;
    return AGX_KMT_OK;
}

int agx_kmt_wait_paging(agx_kmt *k, uint64_t paging_fence)
{
    (void)paging_fence;
    if (!k)
        return AGX_KMT_E_ARG;
    k->paging_waits++;
    return AGX_KMT_OK;
}

uint32_t agx_kmt_fake_resident_calls(const agx_kmt *k) { return k ? k->resident_calls : 0; }
uint32_t agx_kmt_fake_paging_waits(const agx_kmt *k) { return k ? k->paging_waits : 0; }
int agx_kmt_fake_is_resident(agx_kmt *k, uint64_t handle) { struct fake_alloc *a = k ? find(k, handle) : NULL; return a && a->resident; }

int agx_kmt_evict(agx_kmt *k, const uint64_t *handles, uint32_t count)
{
    if (!k || (count && !handles))
        return AGX_KMT_E_ARG;
    for (uint32_t i = 0; i < count; i++)
        if (!find(k, handles[i]))
            return AGX_KMT_E_ARG;
    return AGX_KMT_OK;
}

int agx_kmt_ctx_create(agx_kmt *k, void *rt_queue, uint64_t usc_exec_base, agx_kmt_ctx **out)
{
    agx_kmt_ctx *c;

    (void)rt_queue;
    if (!k || !out || (usc_exec_base & 0xFFFFFFFFull))
        return AGX_KMT_E_ARG;
    c = (agx_kmt_ctx *)calloc(1, sizeof *c);
    if (!c)
        return AGX_KMT_E_NOMEM;
    c->usc_exec_base = usc_exec_base;
    c->live = 1;
    *out = c;
    return AGX_KMT_OK;
}

void agx_kmt_ctx_destroy(agx_kmt *k, agx_kmt_ctx *c)
{
    (void)k;
    free(c);
}

int agx_kmt_submit(agx_kmt *k, agx_kmt_ctx *c, const agx_kmt_submit_args *args, uint64_t *fence_value)
{
    agx_fake_submit *s;

    if (!k || !c || !args || !fence_value || (args->priv_size && !args->priv))
        return AGX_KMT_E_ARG;
    if (k->nsubs == AGX_FAKE_MAX_SUBMITS)
        return AGX_KMT_E_NOMEM;
    s = &k->subs[k->nsubs];
    s->priv = NULL;
    if (args->priv_size) {
        s->priv = (uint8_t *)malloc(args->priv_size);
        if (!s->priv)
            return AGX_KMT_E_NOMEM;
        memcpy(s->priv, args->priv, args->priv_size);
    }
    s->dma_va = args->dma_va;
    s->dma_length = args->dma_length;
    s->priv_size = args->priv_size;
    s->fence_value = k->next_fence++;
    *fence_value = s->fence_value;
    k->nsubs++;
    agx_lat3_submit(0, 0, 0);   /* PERF.md section 7: counted only (the fake has no clock) */
    return AGX_KMT_OK;
}

int agx_kmt_ctx_create_node(agx_kmt *k, void *rt_queue, uint32_t node, uint64_t usc_exec_base, agx_kmt_ctx **out)
{
    (void)node;
    return agx_kmt_ctx_create(k, rt_queue, usc_exec_base, out);
}

int agx_kmt_submit_raw(agx_kmt *k, agx_kmt_ctx *c, const agx_kmt_submit_args *args)
{
    uint64_t fence = 0;

    return agx_kmt_submit(k, c, args, &fence);
}

int agx_kmt_submit_nowait(agx_kmt *k, agx_kmt_ctx *c, const agx_kmt_submit_args *args, uint64_t *fence_value)
{
    int rc = agx_kmt_submit(k, c, args, fence_value);

    if (rc == AGX_KMT_OK)
        k->nowaits++;
    return rc;
}

int agx_kmt_wait_fence(agx_kmt *k, uint64_t fence_value)
{
    if (!k)
        return AGX_KMT_E_ARG;
    k->waits++;
    k->last_wait = fence_value;
    if (k->completed < fence_value)
        k->completed = fence_value;
    return AGX_KMT_OK;
}

uint32_t agx_kmt_fake_nowaits(const agx_kmt *k) { return k->nowaits; }
uint32_t agx_kmt_fake_waits(const agx_kmt *k) { return k->waits; }
uint64_t agx_kmt_fake_last_wait(const agx_kmt *k) { return k->last_wait; }

int agx_kmt_escape(agx_kmt *k, const void *in, uint32_t in_size, void *out, uint32_t out_size)
{
    if (!k)
        return AGX_KMT_E_ARG;
    k->nescape++;
    if (out && in && out_size)
        memcpy(out, in, in_size < out_size ? in_size : out_size);   /* the fake echoes */
    if (in && in_size >= 16 && out && out_size >= 16 && ((const uint32_t *)in)[0] == AGX_ESCAPE_SETTLE) {   /* PERF.md section 8: the 045 KMD's settle (unless the test made it an old one) */
        if (k->settle_old)
            return AGX_KMT_E_FAIL;
        ((uint32_t *)out)[3] = 1;
        k->settle_escapes++;
    }
    return AGX_KMT_OK;
}
#define agx_kmt_defer_log(k, line) ((void)(k), (void)(line))

/* ---- PERF.md section 8: pending (deferred) target invalidates ---- */
int agx_kmt_defer_ready(agx_kmt *k)
{
    if (!k)
        return 0;
    if (k->dirty.settle_state == 0) {
        uint32_t w[4] = { AGX_ESCAPE_SETTLE, 0, 0, 0 }, o[4] = { 0, 0, 0, 0 };

        k->dirty.settle_state = agx_kmt_escape(k, w, sizeof w, o, sizeof o) == AGX_KMT_OK && o[3] == 1 ? 1 : -1;
    }
    return k->dirty.settle_state == 1;
}

int agx_kmt_defer_add(agx_kmt *k, uint64_t va, uint64_t size)
{
    return k ? agx_dirty_pend_add(&k->dirty, va, size) : -1;
}

int agx_kmt_defer_locked(agx_kmt *k, uint64_t va, uint64_t size)
{
    return k ? agx_dirty_locked_hit(&k->dirty, va, size) : 0;
}

int agx_kmt_defer_settle(agx_kmt *k, uint64_t va, uint64_t size)
{
    uint32_t w[4] = { AGX_ESCAPE_SETTLE, 0, 0, 0 }, o[4] = { 0, 0, 0, 0 };

    if (!k || !k->dirty.npend || !agx_dirty_pend_hit(&k->dirty, va, size))
        return 0;
    k->dirty.settles++;
    if (agx_kmt_escape(k, w, sizeof w, o, sizeof o) != AGX_KMT_OK || o[3] != 1) {
        agx_kmt_defer_log(k, "kmt: the settle escape FAILED: GPU-written targets may be read stale (RenderDefer)");
        return -1;
    }
    k->dirty.npend = 0;
    return 0;
}

uint32_t agx_kmt_fake_settles(const agx_kmt *k) { return k ? k->settle_escapes : 0; }
uint32_t agx_kmt_fake_pending(const agx_kmt *k) { return k ? k->dirty.npend : 0; }
void agx_kmt_fake_old_kmd(agx_kmt *k) { if (k) k->settle_old = 1; }

uint64_t agx_kmt_completed_fence(agx_kmt *k) { return k ? k->completed : 0; }
uint32_t agx_kmt_fake_submit_count(const agx_kmt *k) { return k->nsubs; }
void agx_kmt_fake_reset_submits(agx_kmt *k)
{
    for (uint32_t i = 0; k && i < k->nsubs; i++) {
        free(k->subs[i].priv);
        k->subs[i].priv = NULL;
    }
    if (k)
        k->nsubs = 0;
}
const agx_fake_submit *agx_kmt_fake_submit_at(const agx_kmt *k, uint32_t i) { return i < k->nsubs ? &k->subs[i] : NULL; }
uint32_t agx_kmt_fake_live_allocs(const agx_kmt *k) { return k->live; }
uint32_t agx_kmt_fake_escape_count(const agx_kmt *k) { return k->nescape; }
void agx_kmt_fake_fail_next_alloc(agx_kmt *k) { k->fail_next_alloc++; }
void agx_kmt_fake_clear_fail_alloc(agx_kmt *k) { k->fail_next_alloc = 0; }
void agx_kmt_fake_set_completed(agx_kmt *k, uint64_t v) { k->completed = v; }

void agx_dump_note(const char *fmt, ...) { (void)fmt; }
int agx_dump_on(void) { return 0; }
void agx_dump_note_reset(void) {}

void *agx_kmt_ctx_os_handle(const agx_kmt_ctx *c)
{
    return (void *)c;
}

/* KFIX.md: the fake has no OS contexts; a non-NULL token stands for the blt-present context */
void *agx_kmt_present_ctx(agx_kmt *k)
{
    return k ? (void *)&k->live : NULL;
}

/* RIBBON-SYNC SYNCTOKEN: the fake records the calls (count, last token, last ctx, last direction) */
int agx_kmt_sync_token(agx_kmt *k, void *ctx_os_handle, void *token, int release)
{
    if (!k)
        return AGX_KMT_E_ARG;
    k->sync_calls++; k->sync_last_tok = token; k->sync_last_ctx = ctx_os_handle; k->sync_last_rel = release;
    k->sync_order = k->nsubs;   /* the number of submissions the token call followed */
    return AGX_KMT_OK;
}
uint32_t agx_kmt_fake_sync_calls(const agx_kmt *k) { return k->sync_calls; }
void *agx_kmt_fake_sync_token(const agx_kmt *k) { return k->sync_last_tok; }
void *agx_kmt_fake_sync_ctx(const agx_kmt *k) { return k->sync_last_ctx; }
int agx_kmt_fake_sync_release(const agx_kmt *k) { return k->sync_last_rel; }
uint32_t agx_kmt_fake_sync_after_subs(const agx_kmt *k) { return k->sync_order; }

uint32_t agx_kmt_fake_locks(const agx_kmt *k) { return k ? k->locks : 0; }

/* P9HANG round 19: the process pass lock and the release hook of the Windows kmt; the fake has one device per test */
void agx_kmt_proc_lock(void) {}
void agx_kmt_proc_unlock(void) {}
void agx_kmt_set_release_hook(agx_kmt *k, void (*fn)(void *), void *user) { (void)k; (void)fn; (void)user; }

unsigned agx_kmt_cpu_now(void) { return 0; }
void agx_kmt_home_cpu(unsigned cpu0) { (void)cpu0; }
